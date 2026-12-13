// SPDX-License-Identifier: MIT
// Direct3D 12 pieces Spikes B and C share: the YUV source (frames uploaded
// from system memory each frame, as a capture card's arrive), the pipeline
// that converts and places it in the picture's rectangle, and a compute
// load that stands in for DLSS 5's GPU time.
#pragma once
#include "spike_yuv.h"

namespace spike {

inline ComPtr<ID3D12RootSignature> make_root_signature(ID3D12Device *device, const D3D12_ROOT_SIGNATURE_DESC &desc) {
    ComPtr<ID3DBlob> blob, errors;
    if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors))) {
        fprintf(stderr, "root signature: %s\n", errors ? static_cast<const char *>(errors->GetBufferPointer()) : "?");
        exit(3);
    }
    ComPtr<ID3D12RootSignature> rs;
    SPIKE_CHECK(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rs)));
    return rs;
}

// Frames of one YUV kind, all of them in one upload buffer; each frame is
// copied from there into the GPU texture (the PCIe copy a capture costs).
struct YuvSource {
    Yuv kind = Yuv::P010;
    UINT w = 0, h = 0, frames = 0;
    ComPtr<ID3D12Resource> texture, upload;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp[2]{};
    UINT64 frame_bytes = 0;
    ComPtr<ID3D12DescriptorHeap> srv_heap;  // shader-visible: Y, UV

    void create(Dx12 &dx, Yuv k, UINT width, UINT height, UINT count) {
        kind = k;
        w = width;
        h = height;
        frames = count;
        const DXGI_FORMAT fmt = kind == Yuv::P010 ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
        texture = dx.texture(w, h, fmt, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        const D3D12_RESOURCE_DESC d = texture->GetDesc();
        UINT rows[2];
        UINT64 row_bytes[2];
        dx.device->GetCopyableFootprints(&d, 0, 2, 0, fp, rows, row_bytes, &frame_bytes);
        frame_bytes = (frame_bytes + 511) & ~UINT64(511);
        upload = dx.buffer(frame_bytes * frames, D3D12_HEAP_TYPE_UPLOAD);
        BYTE *p = nullptr;
        upload->Map(0, nullptr, reinterpret_cast<void **>(&p));
        for (UINT n = 0; n < frames; ++n) {
            const YuvFrame f = make_yuv_frame(kind, w, h, int(n));
            BYTE *base = p + n * frame_bytes;
            for (UINT y = 0; y < rows[0]; ++y)
                memcpy(base + fp[0].Offset + size_t(y) * fp[0].Footprint.RowPitch, f.y.data() + size_t(y) * f.y_row, f.y_row);
            for (UINT y = 0; y < rows[1]; ++y)
                memcpy(base + fp[1].Offset + size_t(y) * fp[1].Footprint.RowPitch, f.uv.data() + size_t(y) * f.uv_row,
                       f.uv_row);
        }
        upload->Unmap(0, nullptr);

        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = 2;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        SPIKE_CHECK(dx.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&srv_heap)));
        const UINT inc = dx.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = srv_heap->GetCPUDescriptorHandleForHeapStart();
        for (UINT plane = 0; plane < 2; ++plane) {
            D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sd.Texture2D.MipLevels = 1;
            sd.Texture2D.PlaneSlice = plane;
            sd.Format = kind == Yuv::P010 ? (plane ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R16_UNORM)
                                          : (plane ? DXGI_FORMAT_R8G8_UNORM : DXGI_FORMAT_R8_UNORM);
            dx.device->CreateShaderResourceView(texture.Get(), &sd, cpu);
            cpu.ptr += inc;
        }
    }

    // Record: frame n into the texture, left as a pixel shader resource.
    void record_upload(ID3D12GraphicsCommandList *list, UINT n, bool first_use) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = texture.Get();
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        if (!first_use) {
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            list->ResourceBarrier(1, &b);
        }
        for (UINT plane = 0; plane < 2; ++plane) {
            D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
            dst.pResource = texture.Get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst.SubresourceIndex = plane;
            src.pResource = upload.Get();
            src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint = fp[plane];
            src.PlacedFootprint.Offset += (n % frames) * frame_bytes;
            list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        list->ResourceBarrier(1, &b);
    }
};

// YUV -> the output's colours, drawn into a rectangle of a render target.
struct Converter {
    ComPtr<ID3D12RootSignature> rs;
    ComPtr<ID3D12PipelineState> pso;

    void create(ID3D12Device *device, DXGI_FORMAT target) {
        D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0};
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
        const ComPtr<ID3DBlob> vs = compile(kConvertHlsl, "vs_main", "vs_5_0"), ps = compile(kConvertHlsl, "ps_main", "ps_5_0");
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
    }

    // Clear the whole target to black, draw the source into `rect`.
    void record(ID3D12GraphicsCommandList *list, YuvSource &src, D3D12_CPU_DESCRIPTOR_HANDLE rtv, const RECT &target_size,
                const RECT &rect, bool hdr_out, float paper_white = 203.f) {
        const float black[4] = {0, 0, 0, 1};
        list->ClearRenderTargetView(rtv, black, 0, nullptr);
        list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        D3D12_VIEWPORT vp{float(rect.left), float(rect.top), float(rect.right - rect.left), float(rect.bottom - rect.top), 0, 1};
        list->RSSetViewports(1, &vp);
        list->RSSetScissorRects(1, &target_size);
        list->SetGraphicsRootSignature(rs.Get());
        list->SetPipelineState(pso.Get());
        ID3D12DescriptorHeap *heaps[] = {src.srv_heap.Get()};
        list->SetDescriptorHeaps(1, heaps);
        UINT c[4] = {src.kind == Yuv::P010 ? 1u : 0u, hdr_out ? 1u : 0u, 0, 0};
        memcpy(&c[2], &paper_white, 4);
        list->SetGraphicsRoot32BitConstants(0, 4, c, 0);
        list->SetGraphicsRootDescriptorTable(1, src.srv_heap->GetGPUDescriptorHandleForHeapStart());
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->DrawInstanced(3, 1, 0, 0);
    }
};

// The stand-in for DLSS 5: `chunks` dispatches of ALU work.
struct Load {
    ComPtr<ID3D12RootSignature> rs;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12Resource> sink;
    UINT iterations = 256;
    UINT groups = 2560 * 1440 / 64;

    void create(Dx12 &dx) {
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.Num32BitValues = 4;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        D3D12_ROOT_SIGNATURE_DESC rd{2, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        rs = make_root_signature(dx.device.Get(), rd);
        const ComPtr<ID3DBlob> cs = compile(kLoadHlsl, "cs_main", "cs_5_0");
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = rs.Get();
        pd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
        SPIKE_CHECK(dx.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso)));
        sink = dx.buffer(4096, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    }
    void record(ID3D12GraphicsCommandList *list, UINT chunks, UINT seed = 0) {
        list->SetComputeRootSignature(rs.Get());
        list->SetPipelineState(pso.Get());
        list->SetComputeRootUnorderedAccessView(1, sink->GetGPUVirtualAddress());
        for (UINT i = 0; i < chunks; ++i) {
            const UINT c[4] = {iterations, seed + i, 0, 0};
            list->SetComputeRoot32BitConstants(0, 4, c, 0);
            list->Dispatch(groups, 1, 1);
        }
    }
    // Set `iterations` so `chunks` dispatches take `chunk_ms` each, `chunks * chunk_ms` in all, of GPU time on this context.
    void calibrate(Dx12 &dx, double chunk_ms, UINT chunks = 1) {
        const double want = chunk_ms * chunks;
        for (int round = 0; round < 8; ++round) {
            Times t;
            for (int i = 0; i < 5; ++i) {
                dx.stamp(0);
                record(dx.list.Get(), chunks);
                dx.stamp(1);
                dx.resolve(2);
                dx.submit_wait_reset();
                t.add(dx.between(0, 1));
            }
            const double ms = t.median();
            if (ms <= 0) break;
            if (std::abs(ms - want) < want * 0.04) break;
            iterations = std::max(8u, UINT(double(iterations) * want / ms));
        }
    }
};

}  // namespace spike
