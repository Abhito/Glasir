// SPDX-License-Identifier: MIT
#include "d3d11_island.h"

#include <cstdio>

#include "d3d12_util.h"

namespace glasir::native {
namespace {

std::string hr_text(const char *what, HRESULT hr) {
    char text[96];
    std::snprintf(text, sizeof(text), "%s (0x%08lX)", what, static_cast<unsigned long>(hr));
    return text;
}

}  // namespace

bool D3D11Island::create(ID3D12Device *device12, std::string &error) {
    destroy();
    device12_ = device12;
    // The adapter Direct3D 12 runs on, by its LUID.
    ComPtr<IDXGIFactory4> factory;
    HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
    ComPtr<IDXGIAdapter1> adapter;
    if (SUCCEEDED(hr)) hr = factory->EnumAdapterByLuid(device12->GetAdapterLuid(), IID_PPV_ARGS(&adapter));
    if (FAILED(hr)) {
        error = hr_text("the GPU was not found for Direct3D 11", hr);
        return false;
    }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_11_1,
                                        D3D_FEATURE_LEVEL_11_0};
    // With the video processor (the island's scaling: RTX VSR, RTX Video
    // HDR) where the driver has one; without it where it does not.
    hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                           D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, levels,
                           UINT(std::size(levels)), D3D11_SDK_VERSION, &device_, nullptr, &context_);
    if (FAILED(hr))
        hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                               levels, UINT(std::size(levels)), D3D11_SDK_VERSION, &device_, nullptr, &context_);
    if (SUCCEEDED(hr)) hr = device_.As(&device1_);
    if (SUCCEEDED(hr)) hr = device_.As(&device5_);
    if (SUCCEEDED(hr)) hr = context_.As(&context4_);
    if (FAILED(hr)) {
        error = hr_text("Direct3D 11.4 could not start", hr);
        destroy();
        return false;
    }
    auto fence = [&](ComPtr<ID3D12Fence> &f12, ComPtr<ID3D11Fence> &f11) {
        HRESULT r = device12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&f12));
        HANDLE handle = nullptr;
        if (SUCCEEDED(r)) r = device12->CreateSharedHandle(f12.Get(), nullptr, GENERIC_ALL, nullptr, &handle);
        if (SUCCEEDED(r)) r = device5_->OpenSharedFence(handle, IID_PPV_ARGS(&f11));
        if (handle) CloseHandle(handle);
        return r;
    };
    hr = fence(to12_, to11_);
    if (SUCCEEDED(hr)) hr = fence(from12_, from11_);
    if (FAILED(hr)) {
        error = hr_text("the shared fences could not be made", hr);
        destroy();
        return false;
    }
    for (Timing &t : timings_) {
        D3D11_QUERY_DESC qd{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
        device_->CreateQuery(&qd, &t.disjoint);
        qd.Query = D3D11_QUERY_TIMESTAMP;
        device_->CreateQuery(&qd, &t.begin);
        device_->CreateQuery(&qd, &t.end);
    }
    return true;
}

void D3D11Island::destroy() {
    if (context_) {
        context_->ClearState();
        context_->Flush();
    }
    for (Timing &t : timings_) t = Timing{};
    timing_open_ = false;
    to11_.Reset();
    from11_.Reset();
    to12_.Reset();
    from12_.Reset();
    context4_.Reset();
    context_.Reset();
    device5_.Reset();
    device1_.Reset();
    device_.Reset();
    device12_.Reset();
    to_value_ = from_value_ = 0;
}

bool D3D11Island::share(UINT w, UINT h, DXGI_FORMAT format, Shared &out, std::string &error) {
    out.reset();
    HRESULT hr = d3d12::render_target(device12_.Get(), w, h, format, D3D12_RESOURCE_STATE_COMMON, out.r12,
                                      D3D12_HEAP_FLAG_SHARED);
    if (SUCCEEDED(hr)) hr = device12_->CreateSharedHandle(out.r12.Get(), nullptr, GENERIC_ALL, nullptr, &out.handle);
    if (SUCCEEDED(hr)) hr = device1_->OpenSharedResource1(out.handle, IID_PPV_ARGS(&out.t11));
    if (FAILED(hr)) {
        error = hr_text("a shared texture could not be made", hr);
        out.reset();
        return false;
    }
    out.w = w;
    out.h = h;
    out.format = format;
    return true;
}

UINT64 D3D11Island::hand_over(ID3D12CommandQueue *queue) {
    queue->Signal(to12_.Get(), ++to_value_);
    return to_value_;
}

void D3D11Island::island_wait(UINT64 value) { context4_->Wait(to11_.Get(), value); }

UINT64 D3D11Island::island_done() {
    context4_->Signal(from11_.Get(), ++from_value_);
    context_->Flush();
    return from_value_;
}

void D3D11Island::time_begin() {
    Timing &t = timings_[timing_next_];
    if (t.pending || !t.disjoint) return;  // its last result not read yet: this frame goes untimed
    context_->Begin(t.disjoint.Get());
    context_->End(t.begin.Get());
    timing_open_ = true;
}

void D3D11Island::time_end() {
    if (!timing_open_) return;
    Timing &t = timings_[timing_next_];
    context_->End(t.end.Get());
    context_->End(t.disjoint.Get());
    t.pending = true;
    timing_open_ = false;
    timing_next_ = (timing_next_ + 1) % kQueries;
}

bool D3D11Island::take_time(double &seconds) {
    // The oldest first: timing_next_ is the next to be used, so the oldest.
    for (int i = 0; i < kQueries; ++i) {
        Timing &t = timings_[(timing_next_ + i) % kQueries];
        if (!t.pending) continue;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
        UINT64 a = 0, b = 0;
        if (context_->GetData(t.disjoint.Get(), &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
            context_->GetData(t.begin.Get(), &a, sizeof(a), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
            context_->GetData(t.end.Get(), &b, sizeof(b), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
            return false;  // not in yet (the later ones neither)
        t.pending = false;
        if (dj.Disjoint || !dj.Frequency || b <= a) continue;
        seconds = double(b - a) / double(dj.Frequency);
        return true;
    }
    return false;
}

}  // namespace glasir::native
