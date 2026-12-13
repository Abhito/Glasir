// SPDX-License-Identifier: MIT
#include "scaler_d3d12.h"

#include <format>

// fxc output (CMakeLists.txt): scale.hlsl.
#include "native_easu_ps.h"
#include "native_lanczos_ps.h"
#include "native_rcas_ps.h"
#include "native_scale_vs.h"

namespace glasir::native {
namespace {

constexpr DXGI_FORMAT kOutFormat = DXGI_FORMAT_R10G10B10A2_UNORM;
constexpr DXGI_FORMAT kMidFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;  // across, before down: ringing kept
constexpr UINT kViews = 32;  // a ring: more than the passes of the frames in flight

}  // namespace

bool D3D12Scaler::init(ID3D12Device *device, std::string &why) {
    device_ = device;
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.Num32BitValues = 8;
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
    const D3D12_ROOT_SIGNATURE_DESC rd{2, params, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    if (!d3d12::root_signature(device, rd, rs_, why)) return false;
    auto pso = [&](const void *ps, size_t size, DXGI_FORMAT f, ComPtr<ID3D12PipelineState> &out) {
        return d3d12::fullscreen_pso(device, rs_.Get(), g_native_scale_vs, sizeof(g_native_scale_vs), ps, size, f, out,
                                     why);
    };
    if (!pso(g_native_lanczos_ps, sizeof(g_native_lanczos_ps), kMidFormat, lanczos_mid_pso_) ||
        !pso(g_native_lanczos_ps, sizeof(g_native_lanczos_ps), kOutFormat, lanczos_pso_) ||
        !pso(g_native_easu_ps, sizeof(g_native_easu_ps), kOutFormat, easu_pso_) ||
        !pso(g_native_rcas_ps, sizeof(g_native_rcas_ps), kOutFormat, rcas_pso_))
        return false;
    D3D12_DESCRIPTOR_HEAP_DESC sd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kViews,
                                  D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    D3D12_DESCRIPTOR_HEAP_DESC rtd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    if (FAILED(device->CreateDescriptorHeap(&sd, IID_PPV_ARGS(&srv_heap_))) ||
        FAILED(device->CreateDescriptorHeap(&rtd, IID_PPV_ARGS(&rtv_heap_)))) {
        why = "descriptor heaps";
        return false;
    }
    srv_size_ = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    rtv_size_ = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    mid_.rtv = 0;
    easu_.rtv = 1;
    lanczos_.rtv = 2;
    rcas_.rtv = 3;
    return true;
}

void D3D12Scaler::release() {
    for (Target *t : {&mid_, &easu_, &lanczos_, &rcas_}) {
        t->tex.Reset();
        t->w = t->h = 0;
    }
    retired_.clear();  // the renderer waits for the GPU before a release
    way_.clear();
}

void D3D12Scaler::shutdown() {
    release();
    lanczos_mid_pso_.Reset();
    lanczos_pso_.Reset();
    easu_pso_.Reset();
    rcas_pso_.Reset();
    rs_.Reset();
    srv_heap_.Reset();
    rtv_heap_.Reset();
    device_.Reset();
    srv_next_ = 0;
}

bool D3D12Scaler::ensure(Target &t, UINT w, UINT h, DXGI_FORMAT format, Gpu &gpu) {
    if (t.tex && t.w == w && t.h == h && t.format == format) return true;
    // The texture it replaces may still be read by frames in flight.
    if (t.tex) retired_.emplace_back(std::move(t.tex), gpu.next_fence_value());
    t.tex.Reset();
    if (FAILED(d3d12::render_target(device_.Get(), w, h, format, kReadState, t.tex))) {
        t.w = t.h = 0;
        return false;
    }
    t.w = w;
    t.h = h;
    t.format = format;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_heap_->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += SIZE_T(t.rtv) * rtv_size_;
    device_->CreateRenderTargetView(t.tex.Get(), nullptr, rtv);
    return true;
}

FrameDesc D3D12Scaler::pass(Gpu &gpu, ID3D12PipelineState *pso, const FrameDesc &in, Target &out,
                            const float constants[8]) {
    ID3D12GraphicsCommandList *l = gpu.list();
    ID3D12DescriptorHeap *heaps[] = {srv_heap_.Get()};
    l->SetDescriptorHeaps(1, heaps);
    const UINT view = srv_next_;
    srv_next_ = (srv_next_ + 1) % kViews;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = srv_heap_->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu_view = srv_heap_->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += SIZE_T(view) * srv_size_;
    gpu_view.ptr += UINT64(view) * srv_size_;
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    v.Texture2D.MipLevels = 1;
    v.Format = in.format;
    device_->CreateShaderResourceView(in.resource, &v, cpu);

    d3d12::barrier(l, out.tex.Get(), kReadState, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_heap_->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += SIZE_T(out.rtv) * rtv_size_;
    l->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    const D3D12_VIEWPORT vp{0, 0, float(out.w), float(out.h), 0, 1};
    const RECT all{0, 0, LONG(out.w), LONG(out.h)};
    l->RSSetViewports(1, &vp);
    l->RSSetScissorRects(1, &all);
    l->SetGraphicsRootSignature(rs_.Get());
    l->SetPipelineState(pso);
    l->SetGraphicsRoot32BitConstants(0, 8, constants, 0);
    l->SetGraphicsRootDescriptorTable(1, gpu_view);
    l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    l->DrawInstanced(3, 1, 0, 0);
    d3d12::barrier(l, out.tex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, kReadState);
    FrameDesc d;
    d.resource = out.tex.Get();
    d.width = out.w;
    d.height = out.h;
    d.format = out.format;
    d.encoding = in.encoding;
    return d;
}

FrameDesc D3D12Scaler::lanczos(Gpu &gpu, const FrameDesc &in, UINT w, UINT h) {
    if (!ensure(mid_, w, in.height, kMidFormat, gpu) || !ensure(lanczos_, w, h, kOutFormat, gpu)) return in;
    const float across[8] = {float(in.width), float(in.height), float(w), float(in.height),
                             1.0f, 0.0f, float(in.width) / float(w), 0.0f};
    const FrameDesc m = pass(gpu, lanczos_mid_pso_.Get(), in, mid_, across);
    const float down[8] = {float(w), float(in.height), float(w), float(h), 0.0f, 1.0f, float(in.height) / float(h), 0.0f};
    return pass(gpu, lanczos_pso_.Get(), m, lanczos_, down);
}

FrameDesc D3D12Scaler::record(const StageFrame &f) {
    Gpu &gpu = *f.gpu;
    const UINT64 done = gpu.fence()->GetCompletedValue();
    std::erase_if(retired_, [&](const auto &r) { return r.second <= done; });
    const ScalePlan plan = plan_scale(config_, f.input.width, f.input.height, f.out_width, f.out_height);
    way_.clear();
    if (plan.nothing() || !f.input) return f.input;
    FrameDesc cur = f.input;
    if (plan.easu_w) {
        if (ensure(easu_, plan.easu_w, plan.easu_h, kOutFormat, gpu)) {
            const float k[8] = {float(cur.width), float(cur.height), float(plan.easu_w), float(plan.easu_h), 0, 0, 0, 0};
            cur = pass(gpu, easu_pso_.Get(), cur, easu_, k);
            way_ = plan.supersample ? std::format("FSR 1 to {}x{}", plan.easu_w, plan.easu_h) : "FSR 1";
        }
    }
    if (plan.lanczos || cur.width != f.out_width || cur.height != f.out_height) {
        const bool down = cur.width > f.out_width;
        cur = lanczos(gpu, cur, f.out_width, f.out_height);
        way_ += way_.empty() ? (down ? "Lanczos (down)" : "Lanczos") : ", Lanczos down";
    }
    if (plan.rcas && ensure(rcas_, cur.width, cur.height, kOutFormat, gpu)) {
        const float k[8] = {float(cur.width), float(cur.height), float(cur.width), float(cur.height),
                            0, 0, 0, sharpen_strength(config_.sharpen)};
        cur = pass(gpu, rcas_pso_.Get(), cur, rcas_, k);
    }
    return cur;
}

}  // namespace glasir::native
