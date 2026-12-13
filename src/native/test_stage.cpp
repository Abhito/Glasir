// SPDX-License-Identifier: MIT
#include "test_stage.h"

#include <algorithm>

namespace glasir::native {

bool TestEnhancer::init(ID3D12Device *device, std::string &why) {
    device_ = device;
    D3D12_DESCRIPTOR_HEAP_DESC d{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    if (FAILED(device->CreateDescriptorHeap(&d, IID_PPV_ARGS(&rtv_heap_)))) {
        why = "descriptor heap";
        return false;
    }
    return true;
}

void TestEnhancer::release() {
    out_.Reset();
    retired_.clear();
    w_ = h_ = 0;
}

void TestEnhancer::shutdown() {
    release();
    rtv_heap_.Reset();
    device_.Reset();
}

FrameDesc TestEnhancer::record(const StageFrame &f) {
    if (!f.input) return f.input;
    Gpu &gpu = *f.gpu;
    const UINT64 done = gpu.fence()->GetCompletedValue();
    std::erase_if(retired_, [&](const auto &r) { return r.second <= done; });
    if (!out_ || w_ != f.input.width || h_ != f.input.height || format_ != f.input.format) {
        if (out_) retired_.emplace_back(std::move(out_), gpu.next_fence_value());
        if (FAILED(d3d12::render_target(device_.Get(), f.input.width, f.input.height, f.input.format, kReadState, out_)))
            return f.input;
        w_ = f.input.width;
        h_ = f.input.height;
        format_ = f.input.format;
        device_->CreateRenderTargetView(out_.Get(), nullptr, rtv_heap_->GetCPUDescriptorHandleForHeapStart());
    }
    ID3D12GraphicsCommandList *l = gpu.list();
    d3d12::barrier(l, f.input.resource, kReadState, D3D12_RESOURCE_STATE_COPY_SOURCE);
    d3d12::barrier(l, out_.Get(), kReadState, D3D12_RESOURCE_STATE_COPY_DEST);
    l->CopyResource(out_.Get(), f.input.resource);
    d3d12::barrier(l, f.input.resource, D3D12_RESOURCE_STATE_COPY_SOURCE, kReadState);
    d3d12::barrier(l, out_.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const LONG side = LONG(std::max(2u, h_ / 8));
    const RECT square{0, 0, side, side};
    // Pure green in either encoding (gamma or PQ): 0, 1, 0.
    const float green[4] = {0.0f, 1.0f, 0.0f, 1.0f};
    l->ClearRenderTargetView(rtv_heap_->GetCPUDescriptorHandleForHeapStart(), green, 1, &square);
    d3d12::barrier(l, out_.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, kReadState);
    in_w_ = f.input.width;
    in_h_ = f.input.height;
    ++runs_;
    FrameDesc d = f.input;
    d.resource = out_.Get();
    d.shared = nullptr;
    return d;
}

}  // namespace glasir::native
