// SPDX-License-Identifier: MIT
// GPU time on the Direct3D 12 direct queue: timestamps written into a ring
// of query slots (kStamps a frame), resolved into a readback buffer, read
// once the queue's fence is past them (never waited on). The renderer times
// its stages with it (what frame generation's schedule counts in), the DLSS 5
// stage its passes.
#pragma once
#include "d3d12_util.h"
#include "seams.h"

#include <array>
#include <cstring>

namespace glasir::native {

using Microsoft::WRL::ComPtr;

template <UINT kStamps>
class GpuTimer {
public:
    static constexpr UINT kFrames = 16;

    // False: nothing is kept (ready() stays false), and nothing is timed.
    bool init(ID3D12Device *device, ID3D12CommandQueue *queue) {
        release();
        if (!make(device, queue)) {
            release();
            return false;
        }
        return true;
    }
    void release() {
        heap_.Reset();
        readback_.Reset();
        frequency_ = 0;
        for (auto &f : frames_) f = Frame{};
        open_ = -1;
    }
    bool ready() const { return heap_ != nullptr; }

private:
    bool make(ID3D12Device *device, ID3D12CommandQueue *queue) {
        D3D12_QUERY_HEAP_DESC qd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kStamps * kFrames, 0};
        if (FAILED(device->CreateQueryHeap(&qd, IID_PPV_ARGS(&heap_)))) return false;
        const D3D12_HEAP_PROPERTIES hp = d3d12::heap(D3D12_HEAP_TYPE_READBACK);
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = sizeof(UINT64) * kStamps * kFrames;
        d.Height = 1;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST,
                                                   nullptr, IID_PPV_ARGS(&readback_))))
            return false;
        UINT64 f = 0;
        if (FAILED(queue->GetTimestampFrequency(&f)) || !f) return false;
        frequency_ = double(f);
        return true;
    }

public:
    // A new frame's stamps; false when the ring is full (its oldest frame not yet read).
    bool begin(Gpu &gpu) {
        open_ = -1;
        if (!heap_) return false;
        Frame &f = frames_[next_];
        if (f.pending) {
            if (gpu.fence()->GetCompletedValue() < f.fence) return false;
            f.pending = false;  // never read: dropped
        }
        f = Frame{};
        open_ = int(next_);
        next_ = (next_ + 1) % kFrames;
        return true;
    }
    // Stamp i (0 .. kStamps-1) of the open frame, on list.
    void stamp(ID3D12GraphicsCommandList *list, UINT i) {
        if (open_ < 0 || i >= kStamps) return;
        list->EndQuery(heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(open_) * kStamps + i);
        frames_[open_].used = std::max(frames_[open_].used, i + 1);
    }
    // Ends the open frame: resolved on list, read once the fence reaches the
    // value of the next submission.
    void end(Gpu &gpu) {
        if (open_ < 0) return;
        Frame &f = frames_[open_];
        if (f.used) {
            gpu.list()->ResolveQueryData(heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(open_) * kStamps, f.used,
                                         readback_.Get(), sizeof(UINT64) * UINT(open_) * kStamps);
            f.fence = gpu.next_fence_value();
            f.pending = true;
        }
        open_ = -1;
    }
    // The oldest finished frame's stamps, in seconds from its first; false if none.
    bool take(Gpu &gpu, std::array<double, kStamps> &seconds, UINT &used) {
        if (!heap_) return false;
        const UINT64 done = gpu.fence()->GetCompletedValue();
        for (UINT k = 0; k < kFrames; ++k) {
            Frame &f = frames_[(next_ + k) % kFrames];
            if (!f.pending || done < f.fence) continue;
            f.pending = false;
            const UINT index = (next_ + k) % kFrames;
            const D3D12_RANGE range{sizeof(UINT64) * index * kStamps, sizeof(UINT64) * (index + 1) * kStamps};
            void *p = nullptr;
            if (FAILED(readback_->Map(0, &range, &p))) return false;
            UINT64 t[kStamps];
            std::memcpy(t, static_cast<BYTE *>(p) + range.Begin, sizeof(t));
            const D3D12_RANGE none{0, 0};
            readback_->Unmap(0, &none);
            used = f.used;
            for (UINT i = 0; i < kStamps; ++i)
                seconds[i] = i < f.used && t[i] >= t[0] ? double(t[i] - t[0]) / frequency_ : 0.0;
            return true;
        }
        return false;
    }

private:
    struct Frame {
        UINT64 fence = 0;
        UINT used = 0;
        bool pending = false;
    };
    ComPtr<ID3D12QueryHeap> heap_;
    ComPtr<ID3D12Resource> readback_;
    double frequency_ = 0;
    std::array<Frame, kFrames> frames_{};
    UINT next_ = 0;
    int open_ = -1;
};

}  // namespace glasir::native
