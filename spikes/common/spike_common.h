// SPDX-License-Identifier: MIT
// What the Phase 0 spikes share: clocks and medians, picking the GPU, a
// small Direct3D 12 context (one queue, one list, a fence, timestamps),
// textures, uploads and read-backs, HLSL compiled at run time, PNGs.
// Spike code: kept short, not hardened.
#pragma once
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace spike {

using Microsoft::WRL::ComPtr;

inline double now_ms() {
    static const double to_ms = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return 1000.0 / double(f.QuadPart);
    }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) * to_ms;
}

#define SPIKE_CHECK(expr)                                                                       \
    do {                                                                                        \
        const HRESULT hr_ = (expr);                                                             \
        if (FAILED(hr_)) {                                                                      \
            fprintf(stderr, "FAILED 0x%08lX: %s (%s:%d)\n", (unsigned long)hr_, #expr, __FILE__, \
                    __LINE__);                                                                  \
            exit(3);                                                                            \
        }                                                                                       \
    } while (0)

struct Times {
    std::vector<double> v;
    void add(double ms) { v.push_back(ms); }
    double at(double share) const {
        if (v.empty()) return 0;
        std::vector<double> s = v;
        std::sort(s.begin(), s.end());
        return s[std::min(s.size() - 1, size_t(share * double(s.size())))];
    }
    double median() const { return at(0.5); }
    void print(const char *what) const {
        printf("  %-60s median %7.3f ms  p10 %7.3f  p90 %7.3f  (n=%zu)\n", what, at(0.5), at(0.1), at(0.9), v.size());
    }
};

// The GPU whose name contains `part` ("5070"), else the first hardware one.
inline ComPtr<IDXGIAdapter1> find_adapter(const std::wstring &part, std::wstring *name = nullptr) {
    ComPtr<IDXGIFactory1> factory;
    CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    ComPtr<IDXGIAdapter1> a, first;
    for (UINT n = 0; factory && factory->EnumAdapters1(n, &a) == S_OK; ++n, a.Reset()) {
        DXGI_ADAPTER_DESC1 d{};
        a->GetDesc1(&d);
        if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
        if (!first) first = a;
        if (!part.empty() && std::wstring(d.Description).find(part) != std::wstring::npos) {
            if (name) *name = d.Description;
            return a;
        }
    }
    if (first && name) {
        DXGI_ADAPTER_DESC1 d{};
        first->GetDesc1(&d);
        *name = d.Description;
    }
    return first;
}

inline std::string narrow(const std::wstring &w) {
    std::string s;
    for (wchar_t c : w) s += c < 128 ? char(c) : '?';
    return s;
}

// One device, one queue of the given type, one command list, a fence and a
// timestamp heap.
struct Dx12 {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    HANDLE event = nullptr;
    UINT64 value = 0;
    ComPtr<ID3D12QueryHeap> timestamps;
    ComPtr<ID3D12Resource> timestamp_readback;
    UINT64 ts_freq = 1;
    static constexpr UINT kTimestamps = 64;

    void open(IDXGIAdapter1 *adapter, D3D12_COMMAND_LIST_TYPE type = D3D12_COMMAND_LIST_TYPE_DIRECT,
              ID3D12Device *share_device = nullptr) {
        if (share_device) {
            device = share_device;
        } else {
            SPIKE_CHECK(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)));
        }
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = type;
        SPIKE_CHECK(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)));
        SPIKE_CHECK(device->CreateCommandAllocator(type, IID_PPV_ARGS(&alloc)));
        SPIKE_CHECK(device->CreateCommandList(0, type, alloc.Get(), nullptr, IID_PPV_ARGS(&list)));
        SPIKE_CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        D3D12_QUERY_HEAP_DESC hd{};
        hd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        hd.Count = kTimestamps;
        SPIKE_CHECK(device->CreateQueryHeap(&hd, IID_PPV_ARGS(&timestamps)));
        timestamp_readback = buffer(kTimestamps * 8, D3D12_HEAP_TYPE_READBACK);
        queue->GetTimestampFrequency(&ts_freq);
    }

    ComPtr<ID3D12Resource> buffer(UINT64 bytes, D3D12_HEAP_TYPE heap,
                                  D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = heap;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = bytes;
        d.Height = d.DepthOrArraySize = d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        d.Flags = flags;
        const D3D12_RESOURCE_STATES state = heap == D3D12_HEAP_TYPE_UPLOAD     ? D3D12_RESOURCE_STATE_GENERIC_READ
                                            : heap == D3D12_HEAP_TYPE_READBACK ? D3D12_RESOURCE_STATE_COPY_DEST
                                                                               : D3D12_RESOURCE_STATE_COMMON;
        ComPtr<ID3D12Resource> r;
        SPIKE_CHECK(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r)));
        return r;
    }

    ComPtr<ID3D12Resource> texture(UINT w, UINT h, DXGI_FORMAT f, D3D12_RESOURCE_FLAGS flags,
                                   D3D12_RESOURCE_STATES state, D3D12_HEAP_FLAGS heap_flags = D3D12_HEAP_FLAG_NONE) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w;
        d.Height = h;
        d.DepthOrArraySize = d.MipLevels = 1;
        d.Format = f;
        d.SampleDesc.Count = 1;
        d.Flags = flags;
        ComPtr<ID3D12Resource> r;
        SPIKE_CHECK(device->CreateCommittedResource(&hp, heap_flags, &d, state, nullptr, IID_PPV_ARGS(&r)));
        return r;
    }

    // Close, execute, signal; returns the value signalled.
    UINT64 submit() {
        SPIKE_CHECK(list->Close());
        ID3D12CommandList *lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        SPIKE_CHECK(queue->Signal(fence.Get(), ++value));
        return value;
    }
    void wait(UINT64 v) {
        if (fence->GetCompletedValue() >= v) return;
        fence->SetEventOnCompletion(v, event);
        WaitForSingleObject(event, INFINITE);
    }
    void flush() { wait(value); }
    // After a submit has finished: ready to record again.
    void reset() {
        SPIKE_CHECK(alloc->Reset());
        SPIKE_CHECK(list->Reset(alloc.Get(), nullptr));
    }
    void submit_wait_reset() {
        wait(submit());
        reset();
    }
    void stamp(UINT i) { list->EndQuery(timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, i); }
    void resolve(UINT count) { list->ResolveQueryData(timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, count, timestamp_readback.Get(), 0); }
    // ms between timestamps a and b of the last resolved batch.
    double between(UINT a, UINT b) {
        UINT64 *p = nullptr;
        D3D12_RANGE range{0, kTimestamps * 8};
        timestamp_readback->Map(0, &range, reinterpret_cast<void **>(&p));
        const double ms = double(p[b] - p[a]) * 1000.0 / double(ts_freq);
        D3D12_RANGE none{0, 0};
        timestamp_readback->Unmap(0, &none);
        return ms;
    }
    void barrier(ID3D12Resource *r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        if (before == after) return;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = r;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = before;
        b.Transition.StateAfter = after;
        list->ResourceBarrier(1, &b);
    }

    // Rows of `bytes_per_pixel` * w into plane `plane` of `tex` (COPY_DEST), via an upload buffer kept alive in `keep`.
    void upload(ID3D12Resource *tex, UINT plane, const void *data, UINT row_bytes, UINT rows,
                std::vector<ComPtr<ID3D12Resource>> &keep) {
        const D3D12_RESOURCE_DESC d = tex->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT num_rows = 0;
        UINT64 row_size = 0, total = 0;
        device->GetCopyableFootprints(&d, plane, 1, 0, &fp, &num_rows, &row_size, &total);
        ComPtr<ID3D12Resource> up = buffer(total, D3D12_HEAP_TYPE_UPLOAD);
        BYTE *p = nullptr;
        up->Map(0, nullptr, reinterpret_cast<void **>(&p));
        for (UINT y = 0; y < std::min(rows, num_rows); ++y)
            memcpy(p + fp.Offset + size_t(y) * fp.Footprint.RowPitch, static_cast<const BYTE *>(data) + size_t(y) * row_bytes,
                   std::min<size_t>(row_bytes, size_t(row_size)));
        up->Unmap(0, nullptr);
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        dst.pResource = tex;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = plane;
        src.pResource = up.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint = fp;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        keep.push_back(up);
    }

    // A whole single-plane texture (in state `state`) back to the CPU, tightly packed.
    std::vector<BYTE> readback(ID3D12Resource *tex, D3D12_RESOURCE_STATES state, UINT bytes_per_pixel) {
        const D3D12_RESOURCE_DESC d = tex->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT rows = 0;
        UINT64 row_size = 0, total = 0;
        device->GetCopyableFootprints(&d, 0, 1, 0, &fp, &rows, &row_size, &total);
        ComPtr<ID3D12Resource> rb = buffer(total, D3D12_HEAP_TYPE_READBACK);
        barrier(tex, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        src.pResource = tex;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.pResource = rb.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = fp;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        barrier(tex, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
        submit_wait_reset();
        std::vector<BYTE> out(size_t(d.Width) * d.Height * bytes_per_pixel);
        BYTE *p = nullptr;
        rb->Map(0, nullptr, reinterpret_cast<void **>(&p));
        for (UINT y = 0; y < d.Height; ++y)
            memcpy(out.data() + size_t(y) * d.Width * bytes_per_pixel, p + size_t(y) * fp.Footprint.RowPitch,
                   size_t(d.Width) * bytes_per_pixel);
        rb->Unmap(0, nullptr);
        return out;
    }
};

inline ComPtr<ID3DBlob> compile(const char *source, const char *entry, const char *target) {
    ComPtr<ID3DBlob> code, errors;
    const HRESULT hr = D3DCompile(source, strlen(source), nullptr, nullptr, nullptr, entry, target,
                                  D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
    if (FAILED(hr)) {
        fprintf(stderr, "shader %s: %s\n", entry, errors ? static_cast<const char *>(errors->GetBufferPointer()) : "?");
        exit(3);
    }
    return code;
}

// A PNG (or anything WIC reads) as 8-bit RGBA.
inline bool load_image(const std::wstring &path, std::vector<BYTE> &rgba, UINT &w, UINT &h) {
    static bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) || true;
    (void)com;
    ComPtr<IWICImagingFactory> f;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) return false;
    ComPtr<IWICBitmapDecoder> dec;
    if (FAILED(f->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec))) return false;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(dec->GetFrame(0, &frame))) return false;
    ComPtr<IWICFormatConverter> conv;
    f->CreateFormatConverter(&conv);
    if (FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0,
                                WICBitmapPaletteTypeCustom)))
        return false;
    conv->GetSize(&w, &h);
    rgba.resize(size_t(w) * h * 4);
    return SUCCEEDED(conv->CopyPixels(nullptr, w * 4, UINT(rgba.size()), rgba.data()));
}

}  // namespace spike
