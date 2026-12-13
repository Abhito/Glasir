// SPDX-License-Identifier: MIT
// Small Direct3D 12 helpers the native engine's stages share.
#pragma once
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <string>

namespace glasir::native::d3d12 {

using Microsoft::WRL::ComPtr;

inline D3D12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE type) {
    D3D12_HEAP_PROPERTIES h{};
    h.Type = type;
    return h;
}

inline D3D12_RESOURCE_DESC texture_desc(UINT w, UINT h, DXGI_FORMAT f,
                                        D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = f;
    d.SampleDesc.Count = 1;
    d.Flags = flags;
    return d;
}

// A render target texture, made in state (with a clear value of black).
inline HRESULT render_target(ID3D12Device *device, UINT w, UINT h, DXGI_FORMAT f, D3D12_RESOURCE_STATES state,
                             ComPtr<ID3D12Resource> &out, D3D12_HEAP_FLAGS heap_flags = D3D12_HEAP_FLAG_NONE) {
    const D3D12_HEAP_PROPERTIES hp = heap(D3D12_HEAP_TYPE_DEFAULT);
    const D3D12_RESOURCE_DESC d = texture_desc(w, h, f, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    D3D12_CLEAR_VALUE clear{};
    clear.Format = f;
    clear.Color[3] = 1.0f;
    return device->CreateCommittedResource(&hp, heap_flags, &d, state, &clear, IID_PPV_ARGS(&out));
}

inline void barrier(ID3D12GraphicsCommandList *l, ID3D12Resource *r, D3D12_RESOURCE_STATES before,
                    D3D12_RESOURCE_STATES after) {
    if (before == after) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    l->ResourceBarrier(1, &b);
}

inline bool root_signature(ID3D12Device *device, const D3D12_ROOT_SIGNATURE_DESC &desc,
                           ComPtr<ID3D12RootSignature> &out, std::string &error) {
    ComPtr<ID3DBlob> blob, errors;
    HRESULT hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors);
    if (SUCCEEDED(hr))
        hr = device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&out));
    if (FAILED(hr)) {
        char text[64];
        sprintf_s(text, "root signature: 0x%08lX", static_cast<unsigned long>(hr));
        error = text;
        if (errors) error += std::string(": ") + static_cast<const char *>(errors->GetBufferPointer());
        return false;
    }
    return true;
}

// A pipeline drawing one triangle over a render target of this format, no blending.
inline bool fullscreen_pso(ID3D12Device *device, ID3D12RootSignature *rs, const void *vs, size_t vs_size,
                           const void *ps, size_t ps_size, DXGI_FORMAT target, ComPtr<ID3D12PipelineState> &out,
                           std::string &error) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = rs;
    pd.VS = {vs, vs_size};
    pd.PS = {ps, ps_size};
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = target;
    pd.SampleDesc.Count = 1;
    const HRESULT hr = device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&out));
    if (FAILED(hr)) {
        char text[64];
        sprintf_s(text, "pipeline: 0x%08lX", static_cast<unsigned long>(hr));
        error = text;
        return false;
    }
    return true;
}

// The PCI vendor of the device's GPU (0x10DE NVIDIA, 0x1002 AMD, 0x8086 Intel); 0 if not known.
inline UINT adapter_vendor(ID3D12Device *device) {
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1 desc{};
    if (!device || FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) ||
        FAILED(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))) ||
        FAILED(adapter->GetDesc1(&desc)))
        return 0;
    return desc.VendorId;
}

}  // namespace glasir::native::d3d12
