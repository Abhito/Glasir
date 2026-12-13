// SPDX-License-Identifier: MIT
// Spike C: the temporary Direct3D 11 island ("E11": fg_interp, fg_nvfx,
// the driver's VSR) feeding the Direct3D 12 presenter ("P").
//
//   spike_interop.exe --bench [--frames N] [--adapter NAME]
//   spike_interop.exe --vsr-gsync [--presenter d3d12|d3d11] [--phase-seconds N]
//   spike_interop.exe --vsr-check   (whether VSR changes the picture; no window)
//
// --bench (no window): P and E11 are two devices on one GPU sharing two
// 2560x1440 R10G10B10A2 textures by NT handle (created on P with
// D3D12_HEAP_FLAG_SHARED, opened with OpenSharedResource1) and one fence
// (D3D12_FENCE_FLAG_SHARED, opened with OpenSharedFence). Each frame: P
// uploads and converts a P010 frame into "in" and signals; E11 waits on
// the GPU, makes "out" from "in" (a copy, or a full-screen draw), signals;
// P waits on the GPU and copies "out" into its 3440x1440 target. Compared
// with the same frame done on P alone: wall clock (submit to done) and GPU
// time (P's timestamps, start of the first list to end of the last). The
// last frame's "out" is read back and compared with "in": the data really
// crossed with no copy through the CPU.
//
// --vsr-gsync: P presents over the whole monitor (as spike_presenter does)
// what E11 makes with the video processor from a 1920x1080 NV12 source,
// scaled to 2560x1440, NVIDIA's RTX Video Super Resolution off, on, off
// (--phase-seconds each). Each second it prints whether NVIDIA's driver runs
// G-SYNC for the presenting device. --presenter d3d11 is the control: E11
// itself presents (mpv's arrangement, where VSR is known to stop G-SYNC).
// VSR's speed is not measured here (NVIDIA's licence terms: see CLAUDE.md).
#include "spike_gpu.h"
#include "spike_present12.h"

#include <d3d11_4.h>

#include "nv_low_latency.h"

using namespace spike;

namespace {

// SDR R'G'B' (BT.709) out of a texture, as is or into HDR10.
const char *kBlitHlsl = R"(
Texture2D<float4> src : register(t0);
SamplerState linear_clamp : register(s0);
cbuffer Constants : register(b0) { uint hdr_out; float paper_white; uint2 pad; };
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V vs_main(uint id : SV_VertexID) {
    V o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float4 ps_main(V i) : SV_Target {
    float3 c = saturate(src.Sample(linear_clamp, i.uv).rgb);
    if (hdr_out == 0) return float4(c, 1);
    float3 l = mul(float3x3(0.6274, 0.3293, 0.0433, 0.0691, 0.9195, 0.0114, 0.0164, 0.0880, 0.8956), pow(c, 2.4));
    float3 p = pow(saturate(l * paper_white / 10000.0), 0.1593017578125);
    return float4(pow((0.8359375 + 18.8515625 * p) / (1 + 18.6875 * p), 78.84375), 1);
}
)";

const GUID kNvidiaPpeInterface = {0xd43ce1b3, 0x1f4b, 0x48ac, {0xba, 0xee, 0xc3, 0xc2, 0x53, 0x75, 0xe6, 0xf7}};

struct E11 {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11Device1> device1;
    ComPtr<ID3D11Device5> device5;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11DeviceContext4> ctx4;
    void open(IDXGIAdapter1 *adapter) {
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_11_1};
        SPIKE_CHECK(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                      D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 2,
                                      D3D11_SDK_VERSION, &device, nullptr, &ctx));
        SPIKE_CHECK(device.As(&device1));
        SPIKE_CHECK(device.As(&device5));
        SPIKE_CHECK(ctx.As(&ctx4));
    }
};

// A texture made on P, shared by NT handle, and E11's view of it.
struct Shared {
    ComPtr<ID3D12Resource> r12;
    ComPtr<ID3D11Texture2D> t11;
    void create(Dx12 &p, E11 &e, UINT w, UINT h, DXGI_FORMAT f) {
        r12 = p.texture(w, h, f, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON, D3D12_HEAP_FLAG_SHARED);
        HANDLE handle = nullptr;
        SPIKE_CHECK(p.device->CreateSharedHandle(r12.Get(), nullptr, GENERIC_ALL, nullptr, &handle));
        SPIKE_CHECK(e.device1->OpenSharedResource1(handle, IID_PPV_ARGS(&t11)));
        CloseHandle(handle);
    }
};

struct SharedFence {
    ComPtr<ID3D12Fence> f12;
    ComPtr<ID3D11Fence> f11;
    void create(Dx12 &p, E11 &e) {
        SPIKE_CHECK(p.device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&f12)));
        HANDLE handle = nullptr;
        SPIKE_CHECK(p.device->CreateSharedHandle(f12.Get(), nullptr, GENERIC_ALL, nullptr, &handle));
        SPIKE_CHECK(e.device5->OpenSharedFence(handle, IID_PPV_ARGS(&f11)));
        CloseHandle(handle);
    }
};

// The blit on P: a shader-visible heap with one SRV per source texture.
struct Blit12 {
    ComPtr<ID3D12RootSignature> rs;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12DescriptorHeap> heap;
    UINT inc = 0;
    void create(ID3D12Device *device, DXGI_FORMAT target, const std::vector<ID3D12Resource *> &sources) {
        D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.Num32BitValues = 4;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 1;
        params[1].DescriptorTable.pDescriptorRanges = &range;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC rd{2, params, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        rs = make_root_signature(device, rd);
        const ComPtr<ID3DBlob> vs = compile(kBlitHlsl, "vs_main", "vs_5_0"), ps = compile(kBlitHlsl, "ps_main", "ps_5_0");
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = rs.Get();
        pd.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        pd.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pd.SampleMask = UINT_MAX;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1;
        pd.RTVFormats[0] = target;
        pd.SampleDesc.Count = 1;
        SPIKE_CHECK(device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)));
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, UINT(sources.size()),
                                      D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        SPIKE_CHECK(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)));
        inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();
        for (ID3D12Resource *r : sources) {
            device->CreateShaderResourceView(r, nullptr, cpu);
            cpu.ptr += inc;
        }
    }
    void record(ID3D12GraphicsCommandList *list, UINT source, D3D12_CPU_DESCRIPTOR_HANDLE rtv, const RECT &full,
                const RECT &rect, bool hdr) {
        const float black[4] = {0, 0, 0, 1};
        list->ClearRenderTargetView(rtv, black, 0, nullptr);
        list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        D3D12_VIEWPORT vp{float(rect.left), float(rect.top), float(rect.right - rect.left), float(rect.bottom - rect.top), 0, 1};
        list->RSSetViewports(1, &vp);
        list->RSSetScissorRects(1, &full);
        list->SetGraphicsRootSignature(rs.Get());
        list->SetPipelineState(pso.Get());
        ID3D12DescriptorHeap *heaps[] = {heap.Get()};
        list->SetDescriptorHeaps(1, heaps);
        const float pw = 203.f;
        UINT c[4] = {hdr ? 1u : 0u, 0, 0, 0};
        memcpy(&c[1], &pw, 4);
        list->SetGraphicsRoot32BitConstants(0, 4, c, 0);
        D3D12_GPU_DESCRIPTOR_HANDLE gpu = heap->GetGPUDescriptorHandleForHeapStart();
        gpu.ptr += UINT64(source) * inc;
        list->SetGraphicsRootDescriptorTable(1, gpu);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->DrawInstanced(3, 1, 0, 0);
    }
};

// The same blit on E11.
struct Blit11 {
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11Buffer> cb;
    ComPtr<ID3D11SamplerState> sampler;
    void create(ID3D11Device *d) {
        const ComPtr<ID3DBlob> v = compile(kBlitHlsl, "vs_main", "vs_5_0"), p = compile(kBlitHlsl, "ps_main", "ps_5_0");
        SPIKE_CHECK(d->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &vs));
        SPIKE_CHECK(d->CreatePixelShader(p->GetBufferPointer(), p->GetBufferSize(), nullptr, &ps));
        D3D11_BUFFER_DESC bd{16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        SPIKE_CHECK(d->CreateBuffer(&bd, nullptr, &cb));
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        SPIKE_CHECK(d->CreateSamplerState(&sd, &sampler));
    }
    void draw(ID3D11DeviceContext *c, ID3D11ShaderResourceView *srv, ID3D11RenderTargetView *rtv, const RECT &rect, bool hdr,
              bool clear = true) {
        const float black[4] = {0, 0, 0, 1};
        if (clear) c->ClearRenderTargetView(rtv, black);
        const float pw = 203.f;
        UINT k[4] = {hdr ? 1u : 0u, 0, 0, 0};
        memcpy(&k[1], &pw, 4);
        c->UpdateSubresource(cb.Get(), 0, nullptr, k, 0, 0);
        D3D11_VIEWPORT vp{float(rect.left), float(rect.top), float(rect.right - rect.left), float(rect.bottom - rect.top), 0, 1};
        c->RSSetViewports(1, &vp);
        c->OMSetRenderTargets(1, &rtv, nullptr);
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        c->IASetInputLayout(nullptr);
        c->VSSetShader(vs.Get(), nullptr, 0);
        c->PSSetShader(ps.Get(), nullptr, 0);
        c->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
        c->PSSetSamplers(0, 1, sampler.GetAddressOf());
        c->PSSetShaderResources(0, 1, &srv);
        c->Draw(3, 0);
        ID3D11ShaderResourceView *none = nullptr;
        c->PSSetShaderResources(0, 1, &none);
    }
};

// ---------------------------------------------------------------------------------------------
int bench(IDXGIAdapter1 *adapter, const std::wstring &gpu, int frames) {
    Dx12 p;
    p.open(adapter);
    E11 e;
    e.open(adapter);
    const UINT w = 2560, h = 1440;
    const DXGI_FORMAT fmt = DXGI_FORMAT_R10G10B10A2_UNORM;
    Shared in, out;
    in.create(p, e, w, h, fmt);
    out.create(p, e, w, h, fmt);
    SharedFence fence;
    fence.create(p, e);

    YuvSource src;
    src.create(p, Yuv::P010, w, h, 8);
    src.record_upload(p.list.Get(), 0, true);
    Converter conv;
    conv.create(p.device.Get(), fmt);
    ComPtr<ID3D12Resource> target = p.texture(3440, 1440, fmt, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
    ComPtr<ID3D12DescriptorHeap> rtv_heap;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    SPIKE_CHECK(p.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtv_heap)));
    const D3D12_CPU_DESCRIPTOR_HANDLE in_rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
    p.device->CreateRenderTargetView(in.r12.Get(), nullptr, in_rtv);
    p.submit_wait_reset();

    // E11's draw variant: out = in through a pixel shader (what fg_interp-style work looks like).
    Blit11 blit11;
    blit11.create(e.device.Get());
    ComPtr<ID3D11ShaderResourceView> in_srv11;
    ComPtr<ID3D11RenderTargetView> out_rtv11;
    SPIKE_CHECK(e.device->CreateShaderResourceView(in.t11.Get(), nullptr, &in_srv11));
    SPIKE_CHECK(e.device->CreateRenderTargetView(out.t11.Get(), nullptr, &out_rtv11));

    const RECT full_in{0, 0, LONG(w), LONG(h)};
    auto produce_in = [&](int i) {  // P: upload + convert into "in" (left in COMMON for the other device)
        src.record_upload(p.list.Get(), UINT(i), false);
        p.barrier(in.r12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
        conv.record(p.list.Get(), src, in_rtv, full_in, full_in, true);
        p.barrier(in.r12.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
    };
    auto consume_out = [&] {  // P: "out" into the 3440x1440 target's picture rectangle
        p.barrier(target.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        p.barrier(out.r12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION dst{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}}, s{out.r12.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        dst.SubresourceIndex = s.SubresourceIndex = 0;
        p.list->CopyTextureRegion(&dst, 440, 0, 0, &s, nullptr);
        p.barrier(out.r12.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        p.barrier(target.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    };

    struct Run {
        Times wall, gpu;
    };
    UINT64 fv = 0;

    ComPtr<ID3D12CommandAllocator> alloc2;
    SPIKE_CHECK(p.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc2)));
    // 0: P alone (out = copy of in, on P). 1: through E11, copy. 2: through E11, draw. The frame's second
    // list (after P's GPU wait) is recorded on a second allocator: the first one's list may still be queued.
    auto run2 = [&](int mode) {
        Run r;
        for (int i = 0; i < frames + 10; ++i) {
            const double t = now_ms();
            p.stamp(0);
            produce_in(i);
            if (mode == 0) {
                p.barrier(in.r12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
                p.barrier(out.r12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                p.list->CopyResource(out.r12.Get(), in.r12.Get());
                p.barrier(out.r12.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
                p.barrier(in.r12.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
            } else {
                SPIKE_CHECK(p.list->Close());
                ID3D12CommandList *lists[] = {p.list.Get()};
                p.queue->ExecuteCommandLists(1, lists);
                p.queue->Signal(fence.f12.Get(), ++fv);  // "in" is ready
                const UINT64 ready = fv, done = ++fv;
                e.ctx4->Wait(fence.f11.Get(), ready);
                if (mode == 1) e.ctx->CopyResource(out.t11.Get(), in.t11.Get());
                else blit11.draw(e.ctx.Get(), in_srv11.Get(), out_rtv11.Get(), full_in, false, false);
                e.ctx4->Signal(fence.f11.Get(), done);  // "out" is ready
                e.ctx->Flush();
                p.queue->Wait(fence.f12.Get(), done);
                SPIKE_CHECK(alloc2->Reset());  // the second list of the frame, on its own allocator
                SPIKE_CHECK(p.list->Reset(alloc2.Get(), nullptr));
            }
            consume_out();
            p.stamp(1);
            p.resolve(2);
            p.wait(p.submit());
            SPIKE_CHECK(p.alloc->Reset());
            SPIKE_CHECK(p.list->Reset(p.alloc.Get(), nullptr));
            if (i >= 10) {
                r.wall.add(now_ms() - t);
                r.gpu.add(p.between(0, 1));
            }
        }
        return r;
    };

    printf("GPU %s: P (D3D12) and E11 (D3D11) on it, shared %ux%u R10G10B10A2 textures and fence by NT handle, %d frames\n",
           narrow(gpu).c_str(), w, h, frames);
    const Run alone = run2(0), copy = run2(1), draw = run2(2);
    printf("  %-58s %8s %8s %8s\n", "frame: P upload+convert -> out -> P target (ms)", "wall", "wall p90", "GPU");
    auto row = [](const char *what, const Run &r) {
        printf("  %-58s %8.3f %8.3f %8.3f\n", what, r.wall.median(), r.wall.at(0.9), r.gpu.median());
    };
    row("P alone (out = copy on P)", alone);
    row("through E11: wait, copy, signal; P waits", copy);
    row("through E11: wait, full-screen draw, signal; P waits", draw);
    printf("  round trip overhead vs P alone (copy): wall %+.3f ms, GPU %+.3f ms\n", copy.wall.median() - alone.wall.median(),
           copy.gpu.median() - alone.gpu.median());

    // The last frame through E11's copy, checked: out must equal in, read on P.
    run2(1);
    const std::vector<BYTE> a = p.readback(in.r12.Get(), D3D12_RESOURCE_STATE_COMMON, 4);
    const std::vector<BYTE> b = p.readback(out.r12.Get(), D3D12_RESOURCE_STATE_COMMON, 4);
    size_t nonzero = 0;
    for (size_t i = 0; i < a.size(); i += 4) nonzero += (a[i] | a[i + 1] | a[i + 2]) != 0;
    const bool same = a == b && nonzero > a.size() / 8;
    printf("  check: E11's copy of the shared texture equals P's picture byte for byte: %s (%.0f %% of pixels non-black)\n",
           same ? "yes" : "NO", 100.0 * double(nonzero) / double(a.size() / 4));
    printf("RESULT: %s\n", same ? "PASS" : "FAIL");
    return same ? 0 : 20;
}

// ---------------------------------------------------------------------------------------------
// VSR on E11 while P (or, as the control, E11) presents.

struct Vsr {
    ComPtr<ID3D11VideoDevice> vdev;
    ComPtr<ID3D11VideoContext1> vctx;
    ComPtr<ID3D11VideoProcessorEnumerator> en;
    ComPtr<ID3D11VideoProcessor> vp;
    std::vector<ComPtr<ID3D11Texture2D>> frames;
    std::vector<ComPtr<ID3D11VideoProcessorInputView>> inputs;
    UINT ow = 0, oh = 0;
    bool output_r10 = false;

    void create(E11 &e, UINT iw, UINT ih, UINT w, UINT h) {
        ow = w;
        oh = h;
        SPIKE_CHECK(e.device.As(&vdev));
        ComPtr<ID3D11VideoContext> vc;
        SPIKE_CHECK(e.ctx.As(&vc));
        SPIKE_CHECK(vc.As(&vctx));
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
        cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        cd.InputWidth = iw;
        cd.InputHeight = ih;
        cd.OutputWidth = w;
        cd.OutputHeight = h;
        cd.InputFrameRate = {60, 1};
        cd.OutputFrameRate = {60, 1};
        cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        SPIKE_CHECK(vdev->CreateVideoProcessorEnumerator(&cd, &en));
        UINT flags = 0;
        en->CheckVideoProcessorFormat(DXGI_FORMAT_R10G10B10A2_UNORM, &flags);
        output_r10 = (flags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT) != 0;
        SPIKE_CHECK(vdev->CreateVideoProcessor(en.Get(), 0, &vp));
        for (int n = 0; n < 8; ++n) {
            const YuvFrame f = make_yuv_frame(Yuv::Nv12, iw, ih, n * 2);
            std::vector<uint8_t> both(f.y);
            both.insert(both.end(), f.uv.begin(), f.uv.end());
            D3D11_TEXTURE2D_DESC td{iw, ih, 1, 1, DXGI_FORMAT_NV12, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0};
            D3D11_SUBRESOURCE_DATA sd{both.data(), iw, 0};
            ComPtr<ID3D11Texture2D> t;
            SPIKE_CHECK(e.device->CreateTexture2D(&td, &sd, &t));
            D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
            ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
            ComPtr<ID3D11VideoProcessorInputView> iv;
            SPIKE_CHECK(vdev->CreateVideoProcessorInputView(t.Get(), en.Get(), &ivd, &iv));
            frames.push_back(t);
            inputs.push_back(iv);
        }
        const RECT src{0, 0, LONG(iw), LONG(ih)}, dst{0, 0, LONG(w), LONG(h)};
        vctx->VideoProcessorSetStreamFrameFormat(vp.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        vctx->VideoProcessorSetStreamSourceRect(vp.Get(), 0, TRUE, &src);
        vctx->VideoProcessorSetStreamDestRect(vp.Get(), 0, TRUE, &dst);
        vctx->VideoProcessorSetOutputTargetRect(vp.Get(), TRUE, &dst);
        vctx->VideoProcessorSetStreamAutoProcessingMode(vp.Get(), 0, FALSE);
        vctx->VideoProcessorSetStreamColorSpace1(vp.Get(), 0, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
        vctx->VideoProcessorSetOutputColorSpace1(vp.Get(), DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    }
    // NVIDIA's extension, as mpv's d3d11vpp scaling=nvidia sets it. Returns the HRESULT.
    HRESULT set_vsr(bool on) {
        struct {
            UINT version, method, enable;
        } ext = {0x1, 0x2, on ? 1u : 0u};
        return vctx->VideoProcessorSetStreamExtension(vp.Get(), 0, &kNvidiaPpeInterface, sizeof(ext), &ext);
    }
    ComPtr<ID3D11VideoProcessorOutputView> output_view(ID3D11Texture2D *t) {
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC od{};
        od.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11VideoProcessorOutputView> ov;
        SPIKE_CHECK(vdev->CreateVideoProcessorOutputView(t, en.Get(), &od, &ov));
        return ov;
    }
    void blt(ID3D11VideoProcessorOutputView *ov, UINT n) {
        D3D11_VIDEO_PROCESSOR_STREAM st{};
        st.Enable = TRUE;
        st.pInputSurface = inputs[n % inputs.size()].Get();
        SPIKE_CHECK(vctx->VideoProcessorBlt(vp.Get(), ov, n, 1, &st));
    }
};

// Mean |a - b| over 8-bit or 10-bit RGB read back from E11.
double mean_diff11(E11 &e, ID3D11Texture2D *a, ID3D11Texture2D *b) {
    D3D11_TEXTURE2D_DESC d;
    a->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.MiscFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> sa, sb;
    e.device->CreateTexture2D(&d, nullptr, &sa);
    e.device->CreateTexture2D(&d, nullptr, &sb);
    e.ctx->CopyResource(sa.Get(), a);
    e.ctx->CopyResource(sb.Get(), b);
    D3D11_MAPPED_SUBRESOURCE ma{}, mb{};
    e.ctx->Map(sa.Get(), 0, D3D11_MAP_READ, 0, &ma);
    e.ctx->Map(sb.Get(), 0, D3D11_MAP_READ, 0, &mb);
    const bool r10 = d.Format == DXGI_FORMAT_R10G10B10A2_UNORM;
    double sum = 0;
    for (UINT y = 0; y < d.Height; ++y) {
        const uint32_t *pa = reinterpret_cast<const uint32_t *>(static_cast<BYTE *>(ma.pData) + size_t(y) * ma.RowPitch);
        const uint32_t *pb = reinterpret_cast<const uint32_t *>(static_cast<BYTE *>(mb.pData) + size_t(y) * mb.RowPitch);
        for (UINT x = 0; x < d.Width; ++x)
            for (int c = 0; c < 3; ++c) {
                const int sh = r10 ? c * 10 : c * 8, mask = r10 ? 1023 : 255;
                sum += std::abs(int((pa[x] >> sh) & mask) - int((pb[x] >> sh) & mask)) * (r10 ? 255.0 / 1023 : 1.0);
            }
    }
    e.ctx->Unmap(sa.Get(), 0);
    e.ctx->Unmap(sb.Get(), 0);
    return sum / (double(d.Width) * d.Height * 3);
}

int vsr_gsync(IDXGIAdapter1 *adapter, const std::wstring &gpu, bool control_d3d11, double phase_s, bool check_only) {
    E11 e;
    e.open(adapter);
    const UINT w = 2560, h = 1440;
    Vsr vsr;
    vsr.create(e, 1920, 1080, w, h);
    const DXGI_FORMAT out_fmt = vsr.output_r10 ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;

    // Is VSR doing anything? One frame with it off and on, compared (E11-local textures). Not before the control:
    // once VSR has run on a device the driver gives that device no G-SYNC again, which is what the control is to show.
    if (!control_d3d11 || check_only) {
        D3D11_TEXTURE2D_DESC td{w, h, 1, 1, out_fmt, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0};
        ComPtr<ID3D11Texture2D> off, on;
        e.device->CreateTexture2D(&td, nullptr, &off);
        e.device->CreateTexture2D(&td, nullptr, &on);
        const HRESULT h0 = vsr.set_vsr(false);
        for (int i = 0; i < 3; ++i) vsr.blt(vsr.output_view(off.Get()).Get(), 3);
        const HRESULT h1 = vsr.set_vsr(true);
        for (int i = 0; i < 3; ++i) vsr.blt(vsr.output_view(on.Get()).Get(), 3);  // a few, in case it starts late
        vsr.set_vsr(false);
        const double diff = mean_diff11(e, off.Get(), on.Get());
        ComPtr<ID3D11Texture2D> black;
        e.device->CreateTexture2D(&td, nullptr, &black);
        printf("mean level: VSR off %.1f, VSR on %.1f (of 255)\n", mean_diff11(e, off.Get(), black.Get()),
               mean_diff11(e, on.Get(), black.Get()));
        printf("VSR extension calls: off 0x%08lX, on 0x%08lX; picture with VSR on vs off: mean |diff| %.2f / 255 -> %s\n",
               static_cast<unsigned long>(h0), static_cast<unsigned long>(h1), diff,
               diff > 0.3 ? "VSR is active" : "VSR made NO difference (off in the NVIDIA app, or not engaged)");
        if (check_only) return diff > 0.3 ? 0 : 20;
    }

    MonitorWindow win;
    win.create(adapter, L"Glasir spike interop");
    glasir::NvLowLatency nv;
    const bool nv_ok = nv.load();
    const RECT &rect = win.picture;

    // P (D3D12) presenting, or the control: E11 presenting.
    Dx12 p;
    Presenter12 pr;
    Shared out[2];
    SharedFence ready, consumed;  // E11 -> P: frame made; P -> E11: slot read
    Blit12 blit12;
    ComPtr<ID3D11VideoProcessorOutputView> out_view[2];
    ComPtr<IDXGISwapChain2> sc11;
    HANDLE waitable11 = nullptr;
    ComPtr<ID3D11Texture2D> local_out;
    ComPtr<ID3D11ShaderResourceView> local_srv;
    ComPtr<ID3D11VideoProcessorOutputView> local_view;
    Blit11 blit11;
    bool hdr = false, tearing = tearing_supported();
    IUnknown *presenting = nullptr;
    if (!control_d3d11) {
        p.open(adapter);
        pr.create(p, win, true);
        hdr = pr.hdr;
        for (auto &o : out) o.create(p, e, w, h, out_fmt);
        ready.create(p, e);
        consumed.create(p, e);
        blit12.create(p.device.Get(), pr.format, {out[0].r12.Get(), out[1].r12.Get()});
        for (int i = 0; i < 2; ++i) out_view[i] = vsr.output_view(out[i].t11.Get());
        p.submit_wait_reset();
        p.list->Close();
        presenting = p.device.Get();
    } else {
        ComPtr<IDXGIFactory2> factory;
        SPIKE_CHECK(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)));
        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = win.w;
        sd.Height = win.h;
        sd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 3;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT | (tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
        ComPtr<IDXGISwapChain1> sc1;
        SPIKE_CHECK(factory->CreateSwapChainForHwnd(e.device.Get(), win.hwnd, &sd, nullptr, nullptr, &sc1));
        SPIKE_CHECK(sc1.As(&sc11));
        sc11->SetMaximumFrameLatency(1);
        waitable11 = sc11->GetFrameLatencyWaitableObject();
        ComPtr<IDXGISwapChain4> sc4;
        sc1.As(&sc4);
        hdr = set_hdr10(sc4.Get(), win.windows_hdr);
        D3D11_TEXTURE2D_DESC td{w, h, 1, 1, out_fmt, {1, 0}, D3D11_USAGE_DEFAULT,
                                D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
        SPIKE_CHECK(e.device->CreateTexture2D(&td, nullptr, &local_out));
        SPIKE_CHECK(e.device->CreateShaderResourceView(local_out.Get(), nullptr, &local_srv));
        local_view = vsr.output_view(local_out.Get());
        blit11.create(e.device.Get());
        presenting = e.device.Get();
    }
    printf("GPU %s; presenter: %s; monitor %ux%u, swap chain %s, tearing %s; VSR 1920x1080 NV12 -> %ux%u %s, "
           "picture at (%ld,%ld); in front at start: %s; pid %lu\n",
           narrow(gpu).c_str(), control_d3d11 ? "E11 itself (D3D11, the control)" : "P (D3D12), VSR on E11 (D3D11)", win.w,
           win.h, hdr ? "HDR10" : "SDR", tearing ? "allowed" : "no", w, h, vsr.output_r10 ? "R10G10B10A2" : "B8G8R8A8",
           rect.left, rect.top, win.front ? "yes" : "NO", GetCurrentProcessId());
    fflush(stdout);

    const char *phase_names[3] = {"VSR off", "VSR ON ", "VSR off"};
    int vrr_on[3] = {}, vrr_known[3] = {}, front[3] = {}, seconds[3] = {};
    const double start = now_ms();
    double next = start, last_report = start;
    int phase = -1;
    UINT64 fv = 0;
    for (UINT f = 0; !g_quit; ++f) {
        const double t = now_ms() - start;
        const int ph = int(t / (phase_s * 1000));
        if (ph >= 3) break;
        if (ph != phase) {
            phase = ph;
            // The first phase leaves NVIDIA's extension untouched: even a call that says "off" may mark the device.
            const HRESULT hr = phase == 0 ? S_OK : vsr.set_vsr(phase == 1);
            printf("-- t=%4.1fs %s (extension 0x%08lX)\n", t / 1000, phase_names[phase], static_cast<unsigned long>(hr));
        }
        pump_messages();
        if (!control_d3d11) {
            pr.begin(p);
            wait_until(next);
            next += 1000.0 / 60;
            if (next < now_ms()) next = now_ms();
            const UINT slot = f % 2;
            if (f >= 2) e.ctx4->Wait(consumed.f11.Get(), f - 1);  // P has read this slot's frame f-2
            vsr.blt(out_view[slot].Get(), f);
            e.ctx4->Signal(ready.f11.Get(), ++fv);
            e.ctx->Flush();
            p.queue->Wait(ready.f12.Get(), fv);
            pr.to_target(p);
            p.barrier(out[slot].r12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            blit12.record(p.list.Get(), slot, pr.rtv[pr.index], win.full, rect, hdr);
            p.barrier(out[slot].r12.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
            if (FAILED(pr.end(p, false))) break;
            p.queue->Signal(consumed.f12.Get(), UINT64(f) + 1);
        } else {
            WaitForSingleObjectEx(waitable11, 1000, TRUE);
            wait_until(next);
            next += 1000.0 / 60;
            if (next < now_ms()) next = now_ms();
            vsr.blt(local_view.Get(), f);
            ComPtr<ID3D11Texture2D> bb;
            sc11->GetBuffer(0, IID_PPV_ARGS(&bb));
            ComPtr<ID3D11RenderTargetView> rtv;
            e.device->CreateRenderTargetView(bb.Get(), nullptr, &rtv);
            blit11.draw(e.ctx.Get(), local_srv.Get(), rtv.Get(), rect, hdr);
            if (FAILED(sc11->Present(0, tearing ? DXGI_PRESENT_ALLOW_TEARING : 0))) break;
        }
        if (now_ms() - last_report >= 1000) {
            last_report = now_ms();
            glasir::NvLowLatency::Status s;
            const bool known = nv_ok && nv.status(presenting, s);
            const bool in_front = win.in_front();
            ++seconds[phase];
            front[phase] += in_front;
            if (known) {
                ++vrr_known[phase];
                vrr_on[phase] += s.vrr;
            }
            printf("  t=%4.1fs %s  in front %s  driver for the presenting device: %s\n", (now_ms() - start) / 1000,
                   phase_names[phase], in_front ? "yes" : "NO",
                   known ? (std::string("G-SYNC ") + (s.vrr ? "on" : "off") + ", independent flip " + (s.direct_flip ? "yes" : "no")).c_str()
                         : "(no status)");
            fflush(stdout);
        }
    }
    if (!control_d3d11) p.flush();
    e.ctx->Flush();
    for (int i = 0; i < 3; ++i)
        printf("%s: G-SYNC on %d of %d seconds (in front %d of %d)\n", phase_names[i], vrr_on[i], vrr_known[i], front[i], seconds[i]);
    if (g_quit) printf("stopped early: %s\n", g_quit_reason);
    DestroyWindow(win.hwnd);
    return 0;
}

}  // namespace

int wmain(int argc, wchar_t **argv) {
    std::wstring adapter_name = L"5070";
    int frames = 300;
    double phase_s = 6;
    bool vsr_mode = false, control = false, check_only = false;
    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        if (a == L"--bench") vsr_mode = false;
        else if (a == L"--vsr-gsync") vsr_mode = true;
        else if (a == L"--vsr-check") vsr_mode = check_only = true;  // only whether VSR changes the picture: no window
        else if (a == L"--presenter" && i + 1 < argc) control = std::wstring(argv[++i]) == L"d3d11";
        else if (a == L"--phase-seconds" && i + 1 < argc) phase_s = std::max(2.0, _wtof(argv[++i]));
        else if (a == L"--frames" && i + 1 < argc) frames = std::max(50, _wtoi(argv[++i]));
        else if (a == L"--adapter" && i + 1 < argc) adapter_name = argv[++i];
        else {
            fwprintf(stderr, L"usage: spike_interop.exe --bench [--frames N] | --vsr-gsync [--presenter d3d12|d3d11] "
                             L"[--phase-seconds N]  [--adapter NAME]\n");
            return 2;
        }
    }
    std::wstring gpu;
    ComPtr<IDXGIAdapter1> adapter = find_adapter(adapter_name, &gpu);
    if (!adapter) return 1;
    return vsr_mode ? vsr_gsync(adapter.Get(), gpu, control, phase_s, check_only) : bench(adapter.Get(), gpu, frames);
}
