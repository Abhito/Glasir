// SPDX-License-Identifier: MIT
// A stage for the tests only (GLASIR_NATIVE_TEST_STAGE=1; never on
// otherwise): an enhancer that copies the picture and paints a green square
// into its top-left corner, an eighth of its height, and counts its runs. It
// proves the seam: that the stage runs once for each new frame (never for a
// redraw of the menu), in the order asked, at the size its place in that
// order gives it (tools/native_smoke.py, "seam").
#pragma once
#include "d3d12_util.h"
#include "seams.h"

#include <atomic>
#include <utility>
#include <vector>

namespace glasir::native {

using Microsoft::WRL::ComPtr;

class TestEnhancer final : public IEnhancer {
public:
    const char *name() const override { return "test"; }
    bool active() const override { return true; }
    bool init(ID3D12Device *device, std::string &why) override;
    FrameDesc record(const StageFrame &f) override;
    void release() override;
    void shutdown() override;

    UINT64 runs() const { return runs_.load(); }
    UINT input_width() const { return in_w_.load(); }
    UINT input_height() const { return in_h_.load(); }

private:
    ComPtr<ID3D12Device> device_;
    ComPtr<ID3D12DescriptorHeap> rtv_heap_;
    ComPtr<ID3D12Resource> out_;
    UINT w_ = 0, h_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
    std::vector<std::pair<ComPtr<ID3D12Resource>, UINT64>> retired_;
    std::atomic<UINT64> runs_{0};
    std::atomic<UINT> in_w_{0}, in_h_{0};
};

}  // namespace glasir::native
