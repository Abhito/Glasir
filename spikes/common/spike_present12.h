// SPDX-License-Identifier: MIT
// The Direct3D 12 presenter's swap chain: flip model (FLIP_DISCARD, three
// buffers), frame latency waitable object with SetMaximumFrameLatency(1),
// ALLOW_TEARING with sync interval 0 (or interval 1 with --vsync),
// R10G10B10A2 in HDR10 when Windows HDR is on; one command allocator per
// buffer.
#pragma once
#include "spike_window.h"

namespace spike {

struct Presenter12 {
    static constexpr UINT kBuffers = 3;
    ComPtr<IDXGISwapChain4> sc;
    HANDLE waitable = nullptr;
    bool hdr = false, tearing = false;
    DXGI_FORMAT format = DXGI_FORMAT_R10G10B10A2_UNORM;
    ComPtr<ID3D12DescriptorHeap> rtv_heap;
    ComPtr<ID3D12Resource> back[kBuffers];
    D3D12_CPU_DESCRIPTOR_HANDLE rtv[kBuffers]{};
    ComPtr<ID3D12CommandAllocator> allocs[kBuffers];
    UINT64 fence_at[kBuffers]{};
    UINT index = 0;

    void create(Dx12 &dx, const MonitorWindow &win, bool allow_hdr) {
        ComPtr<IDXGIFactory5> factory;
        SPIKE_CHECK(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)));
        tearing = tearing_supported();
        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = win.w;
        sd.Height = win.h;
        sd.Format = format;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = kBuffers;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT | (tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
        ComPtr<IDXGISwapChain1> sc1;
        SPIKE_CHECK(factory->CreateSwapChainForHwnd(dx.queue.Get(), win.hwnd, &sd, nullptr, nullptr, &sc1));
        factory->MakeWindowAssociation(win.hwnd, DXGI_MWA_NO_ALT_ENTER);
        SPIKE_CHECK(sc1.As(&sc));
        SPIKE_CHECK(sc->SetMaximumFrameLatency(1));
        waitable = sc->GetFrameLatencyWaitableObject();
        hdr = set_hdr10(sc.Get(), allow_hdr && win.windows_hdr);
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kBuffers, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        SPIKE_CHECK(dx.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtv_heap)));
        const UINT inc = dx.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        for (UINT i = 0; i < kBuffers; ++i) {
            SPIKE_CHECK(sc->GetBuffer(i, IID_PPV_ARGS(&back[i])));
            rtv[i] = rtv_heap->GetCPUDescriptorHandleForHeapStart();
            rtv[i].ptr += i * inc;
            dx.device->CreateRenderTargetView(back[i].Get(), nullptr, rtv[i]);
            SPIKE_CHECK(dx.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocs[i])));
        }
    }

    // Wait for the swap chain, then open dx.list on this buffer's allocator; the buffer is a render target.
    void begin(Dx12 &dx) {
        WaitForSingleObjectEx(waitable, 1000, TRUE);
        index = sc->GetCurrentBackBufferIndex();
        dx.wait(fence_at[index]);
        SPIKE_CHECK(allocs[index]->Reset());
        SPIKE_CHECK(dx.list->Reset(allocs[index].Get(), nullptr));
    }
    void to_target(Dx12 &dx) { dx.barrier(back[index].Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET); }
    // Close, execute, present, signal. Returns Present's result.
    HRESULT end(Dx12 &dx, bool vsync) {
        dx.barrier(back[index].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
        SPIKE_CHECK(dx.list->Close());
        ID3D12CommandList *lists[] = {dx.list.Get()};
        dx.queue->ExecuteCommandLists(1, lists);
        const HRESULT hr = vsync ? sc->Present(1, 0) : sc->Present(0, tearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
        dx.queue->Signal(dx.fence.Get(), ++dx.value);
        fence_at[index] = dx.value;
        return hr;
    }
};

}  // namespace spike
