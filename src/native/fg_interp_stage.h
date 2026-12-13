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
//
// [framegen] method = nvidia: NVIDIA Video Frame Generation (src/framegen/
// fg_vfg.h, unchanged) draws the frames in between from the same two shared
// textures, on the same island, with its model (nvidia_quality: low, medium,
// high, or auto: fg_vfg_auto.h's rules, unchanged). Its DLLs are loaded from
// engine\nvidia-vfg (or GLASIR_VFG_RUNTIME) at the first frame in between;
// where they are missing, the GPU is not an RTX 40 or 50, or it fails,
// fg_interp makes the frames and failure says why. Its draw returns when the
// filter is done: that wall time is frame generation's time for pacing.h,
// never logged (NVIDIA's licence keeps its timings out of what users send).
#pragma once
#include "d3d11_island.h"
#include "seams.h"

#include <algorithm>
#include <functional>
#include <memory>
#include <string>

namespace fg {
class Interpolator;
class Vfg;
class VfgAuto;
}  // namespace fg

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
    // The time one frame in between took, each result once: the island's
    // GPU time for fg_interp, the draw's wall time for NVIDIA's (pacing.h only).
    bool take_gen_time(double &seconds);

    // NVIDIA Video Frame Generation (method = nvidia) or fg_interp.
    void set_nvidia(bool on);
    bool nvidia() const { return nvidia_; }
    // 0 low, 1 medium, 2 high, 3 auto.
    void set_vfg_quality(int quality);
    // Once for each new frame from the source while generating: auto's rules
    // (fg_vfg_auto.h), from how the pair before went. strained: this one is
    // left without frames in between because the screen or the GPU is behind;
    // m: frames shown for it; neural: DLSS 5 ran on it.
    void vfg_frame(double now, double interval, int m, bool strained, bool neural);
    // Its DLLs are there (engine\nvidia-vfg), on an NVIDIA GPU.
    bool vfg_offered() const { return vfg_installed_; }
    // It made the last frame in between.
    bool vfg_running() const;
    // The model in use now (0 low, 1 medium, 2 high).
    int vfg_mode_now() const;
    // Why it is not used though chosen (words; empty: it is, or not chosen).
    const std::string &vfg_why() const;
    // NVIDIA's software made a frame lately (the renderer keeps timings out of the log and IPC).
    bool nvidia_ran() const { return nvidia_ran_; }
    // auto can still take a smaller model (pacing.h's lighter_first).
    bool vfg_lighter() const;
    // Another model (or generator) since the last call: its time is measured anew.
    bool take_model_changed() {
        const bool c = model_changed_;
        model_changed_ = false;
        return c;
    }
    // Called once, just before NVIDIA's SDK first starts (renderer.cpp, "kept").
    void on_sdk_start(std::function<void()> f) { on_sdk_start_ = std::move(f); }

private:
    bool make(UINT w, UINT h, DXGI_FORMAT format);
    void apply_quality();
    bool use_vfg();
    bool take_vfg_mode(const char *why);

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
    double capture_time_ = 0;  // the newest picture's (QPC seconds)

    // NVIDIA Video Frame Generation.
    std::unique_ptr<fg::Vfg> vfg_;
    std::unique_ptr<fg::VfgAuto> pick_;
    std::wstring vfg_folder_;
    bool nvidia_ = false, nvidia_gpu_ = false, vfg_installed_ = false, vfg_auto_ = false, vfg_drew_ = false;
    int vfg_mode_ = 1;  // the model asked for (auto: where it starts)
    bool vfg_failed_ = false, vfg_use_failed_ = false, sdk_started_ = false;
    UINT vfg_failed_w_ = 0, vfg_failed_h_ = 0;
    std::string vfg_why_;
    double vfg_busy_ = -1;  // the pair before: from its picture's capture until its frames were drawn (s)
    int vfg_pick_frames_ = 0;
    double vfg_times_[8] = {};
    int vfg_time_n_ = 0;
    bool nvidia_ran_ = false, model_changed_ = false;
    UINT64 generated_ = 0, last_nvidia_ = 0;
    std::function<void()> on_sdk_start_;
};

}  // namespace glasir::native
