// SPDX-License-Identifier: MIT
// Frame generation in the native engine (IFrameGenerator, seams.h): the
// classic engine's own generator, src/framegen/fg_interp.h, unchanged, on
// the Direct3D 11 island (d3d11_island.h), with the add-on's defaults (edge
// rules and StillHud on, HistorySearch off; quality = fast as the add-on
// has it).
//
// Each new picture (after scaling and DLSS 5, at the rectangle's size) is
// copied on the Direct3D 12 queue into one of two shared textures; a frame
// in between is drawn by fg::Interpolator from the two into one of two
// shared outputs, the queues ordered by the island's fences. The renderer
// (renderer.h) decides when, and how many (pacing.h).
#pragma once
#include "d3d11_island.h"
#include "seams.h"

#include <algorithm>
#include <memory>
#include <string>

namespace fg {
class Interpolator;
}

namespace glasir::native {

class FgInterpStage final : public IFrameGenerator {
public:
    FgInterpStage();
    ~FgInterpStage() override;

    const char *name() const override { return "fg_interp"; }
    bool active() const override { return enabled_ && ok_; }
    bool init(ID3D12Device *device, std::string &why) override;
    FrameDesc record(const StageFrame &f) override;
    void release() override;
    void shutdown() override;
    int multiplier() const override { return multiplier_; }
    bool ready() const override { return active() && kept_ >= 2; }
    bool generate(Gpu &gpu, float t, int index, int multiplier, FrameDesc &out) override;
    void forget() override { kept_ = 0; }

    void set_enabled(bool on) {
        if (on != enabled_) kept_ = 0;
        enabled_ = on;
    }
    bool enabled() const { return enabled_; }
    void set_multiplier(int m) { multiplier_ = std::clamp(m, 2, 4); }
    void set_fast(bool fast);
    // Why it cannot run here (empty: it can).
    const std::string &failure() const { return failure_; }
    // The island's GPU time for one frame in between, each result once.
    bool take_gen_time(double &seconds) { return island_.ready() && island_.take_time(seconds); }

private:
    bool make(UINT w, UINT h, DXGI_FORMAT format);
    void apply_quality();

    D3D11Island island_;
    std::unique_ptr<fg::Interpolator> interp_;
    D3D11Island::Shared pictures_[2], outputs_[2];
    ComPtr<ID3D11ShaderResourceView> views_[2];
    ComPtr<ID3D11RenderTargetView> targets_[2];
    D3D12_RESOURCE_STATES out_state_[2]{D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON};
    UINT w_ = 0, h_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
    UINT failed_w_ = 0, failed_h_ = 0;
    Encoding encoding_ = Encoding::Sdr;
    int newest_ = 0;  // pictures_[newest_] is the newest picture
    int kept_ = 0;
    int out_next_ = 0;
    bool enabled_ = true, ok_ = false, fast_ = false;
    int multiplier_ = 2;
    std::string failure_;
};

}  // namespace glasir::native
