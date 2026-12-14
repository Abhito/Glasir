// SPDX-License-Identifier: MIT
// NVIDIA's scaling and RTX Video HDR in the native engine (IUpscaler,
// seams.h), on a Direct3D 11 island of their own (d3d11_island.h): nothing
// of it runs on the presenter's device, so G-SYNC stays.
//
//   video.scaling = vsr     NVIDIA RTX Video Super Resolution: the GPU's video
//                           processor (ID3D11VideoProcessor) with NVIDIA's
//                           stream extension, as mpv's d3d11vpp sets it. The
//                           driver takes its quality level from its own setting
//                           (the NVIDIA app: System, Video).
//   video.scaling = nvidia  NVIDIA Super Resolution: the Video Effects SDK's
//                           VideoSuperRes (src/framegen/fg_sr.h, unchanged),
//                           with its model (video.scaling_quality), from
//                           engine\nvidia-vfg (or GLASIR_VFG_RUNTIME). Where
//                           its size and the rectangle's differ (Supersample,
//                           or more than the four times it scales),
//                           src/framegen/fg_resample.h (Catmull-Rom) takes it
//                           to the rectangle, as the add-on does.
//   video.rtx_hdr           NVIDIA RTX Video HDR (the video processor's True
//                           HDR extension): SDR frames in, HDR10 (PQ, BT.2020)
//                           out, in the same pass as VSR when both run.
//
// Where it runs: in the scaling's place in the order (seams.h), before the
// D3D12 scaler (scaler_d3d12.h), which then takes a Supersample size down to
// the rectangle (Lanczos) and sharpens (RCAS). Where it cannot run (not an
// NVIDIA GPU, not downloaded, a capture as large as its place) the D3D12
// scaler scales as with FSR 1, and the menu says so.
//
// The video processor runs on the picture as it is (R10G10B10A2): RTX VSR
// and True HDR both take it (checked on an RTX 5070 Ti, 2026-12-13: VSR
// sharpens edges, True HDR maps SDR into PQ). True HDR answers on its own
// interface (Chromium's and mpv's), not on VSR's.
//
// Per frame: the picture is copied on the Direct3D 12 queue into a shared
// texture, the island waits on the fence, the video processor and/or the
// SDK's effect write a shared output, and the Direct3D 12 queue waits for the
// island's fence. NVIDIA SR returns when its picture is done (fg_sr.h): the
// render thread waits that long.
//
// NVIDIA's licences keep results of its software (speed, quality,
// comparisons) out of what is given to others: nothing here logs a timing.
#pragma once
#include "d3d11_island.h"
#include "seams.h"

#include <d3d11_1.h>

#include <algorithm>
#include <functional>
#include <memory>
#include <string>

namespace fg {
class Sr;
class Resample;
}  // namespace fg

namespace glasir::native {

enum class IslandMode { None, Vsr, Sr };

struct IslandConfig {
    IslandMode mode = IslandMode::None;
    int sr_level = 1;       // NVIDIA SR's model: 0 low, 1 medium, 2 high, 3 ultra
    int target_lines = 0;   // Supersample's height; 0: the rectangle
    bool rtx_hdr = false;   // SDR frames through RTX Video HDR
    bool operator==(const IslandConfig &o) const {
        return mode == o.mode && sr_level == o.sr_level && target_lines == o.target_lines && rtx_hdr == o.rtx_hdr;
    }
};

// What the stage does for a picture of in_w x in_h at a rectangle of
// rect_w x rect_h (header only for the tests).
struct IslandPlan {
    bool hdr = false;            // RTX Video HDR (the video processor)
    bool vsr = false;            // the video processor scales, with RTX VSR
    bool sr = false;             // NVIDIA SR after it
    UINT vp_w = 0, vp_h = 0;     // the video processor's output (the input's size without VSR)
    UINT sr_w = 0, sr_h = 0;     // NVIDIA SR's output
    bool resample = false;       // SR's picture to the rectangle by fg_resample.h
    UINT out_w = 0, out_h = 0;   // the stage's output
    bool nothing() const { return !hdr && !vsr && !sr; }
    bool processor() const { return hdr || vsr; }
};

// The size a scaling makes for Supersample (target lines, at most `most`
// times the input's height and 16384 wide), even; or the rectangle.
inline void island_target(int target, UINT in_w, UINT in_h, UINT rect_w, UINT rect_h, double most, UINT &w, UINT &h) {
    w = rect_w;
    h = rect_h;
    if (target <= 0 || UINT(target) <= in_h) return;
    const double limit = std::min({double(target) / in_h, most, 16384.0 / in_w});
    h = UINT(in_h * limit / 2) * 2;
    w = UINT(in_w * (double(h) / in_h) / 2 + 0.5) * 2;
}

inline IslandPlan plan_island(const IslandConfig &c, bool processor_ok, bool sr_ok, UINT in_w, UINT in_h, bool in_sdr,
                              UINT rect_w, UINT rect_h) {
    IslandPlan p;
    if (!in_w || !in_h || !rect_w || !rect_h) return p;
    p.hdr = c.rtx_hdr && processor_ok && in_sdr;
    p.vp_w = p.out_w = in_w;
    p.vp_h = p.out_h = in_h;
    if (c.mode == IslandMode::Vsr && processor_ok) {
        UINT w = 0, h = 0;
        island_target(c.target_lines, in_w, in_h, rect_w, rect_h, 4.0, w, h);
        if (h > in_h * 1.001) {  // only ever made larger: smaller, the D3D12 scaler takes it down
            p.vsr = true;
            p.vp_w = p.out_w = w;
            p.vp_h = p.out_h = h;
        }
    } else if (c.mode == IslandMode::Sr && sr_ok) {
        UINT w = 0, h = 0;
        island_target(c.target_lines, in_w, in_h, rect_w, rect_h, 4.0, w, h);
        if (c.target_lines <= 0 && (w > in_w * 4 || h > in_h * 4)) {  // the effect goes to four times
            w = in_w * 4;
            h = in_h * 4;
        }
        if (h > in_h * 1.001) {
            p.sr = true;
            p.sr_w = w;
            p.sr_h = h;
            p.resample = w != rect_w || h != rect_h;
            p.out_w = p.resample ? rect_w : w;
            p.out_h = p.resample ? rect_h : h;
        }
    }
    return p;
}

class IslandScaler final : public IUpscaler {
public:
    IslandScaler();
    ~IslandScaler() override;
    IslandScaler(const IslandScaler &) = delete;
    IslandScaler &operator=(const IslandScaler &) = delete;

    const char *name() const override { return "island"; }
    // Something asked for that can run here (else the frame goes by).
    bool active() const override;
    // The island; whether the GPU has the video processor's extensions (an
    // NVIDIA GPU) and NVIDIA SR is downloaded. Cheap: the SDK is loaded at
    // its first picture.
    bool init(ID3D12Device *device, std::string &why) override;
    FrameDesc record(const StageFrame &f) override;
    void release() override;
    void shutdown() override;

    void configure(const IslandConfig &c);
    const IslandConfig &config() const { return config_; }
    // Called once, just before the SDK first starts NVIDIA's NGX (the
    // renderer keeps the presenter's device then: renderer.cpp, "kept").
    void on_sdk_start(std::function<void()> f) { on_sdk_start_ = std::move(f); }

    // What it did to the last picture, for the menu's first line ("" nothing).
    const std::string &way() const { return way_; }
    // Whether the last picture was scaled here, and by RTX Video HDR.
    bool scaled() const { return scaled_; }
    bool hdr_ran() const { return hdr_ran_; }
    // Whether each can run here; why not (words).
    bool processor_ok() const { return processor_ok_ && !processor_failed_; }
    bool sr_ok() const { return sr_installed_ && !sr_failed_w_; }
    const std::string &processor_why() const { return processor_why_; }
    const std::string &sr_why() const { return sr_why_; }
    // NVIDIA's software ran on a picture lately (the renderer then keeps its
    // stage timings out of the log and IPC: NVIDIA's licences).
    bool nvidia_ran() const { return nvidia_ran_; }
    // A picture the island had nothing to do with (not active): nvidia_ran()
    // goes false after as many such pictures as after ones it passed on.
    void idle();

private:
    bool make_processor(UINT in_w, UINT in_h, UINT out_w, UINT out_h, Encoding in, bool hdr, bool vsr);
    void release_processor();
    bool run_processor(ID3D11Texture2D *source, ID3D11Texture2D *target, ID3D11VideoProcessorOutputView *view);
    bool island_texture(UINT w, UINT h, ComPtr<ID3D11Texture2D> &t, ComPtr<ID3D11ShaderResourceView> &srv,
                        ComPtr<ID3D11RenderTargetView> &rtv);

    IslandConfig config_;
    D3D11Island island_;
    bool island_ok_ = false;
    std::function<void()> on_sdk_start_;
    bool sdk_started_ = false;

    // Shared with the presenter: the picture in, the stage's output.
    D3D11Island::Shared in_, out_;
    ComPtr<ID3D11ShaderResourceView> in_srv_;
    ComPtr<ID3D11RenderTargetView> out_rtv_;
    D3D12_RESOURCE_STATES out_state_ = D3D12_RESOURCE_STATE_COMMON;
    // Island-only: the video processor's output when NVIDIA SR follows it,
    // and NVIDIA SR's when fg_resample takes it to the rectangle.
    ComPtr<ID3D11Texture2D> mid_, made_;
    ComPtr<ID3D11ShaderResourceView> mid_srv_, made_srv_;
    ComPtr<ID3D11RenderTargetView> mid_rtv_, made_rtv_;
    UINT mid_w_ = 0, mid_h_ = 0, made_w_ = 0, made_h_ = 0;

    // The video processor, made for one pair of sizes and one way.
    ComPtr<ID3D11VideoDevice> vdev_;
    ComPtr<ID3D11VideoContext1> vctx_;
    ComPtr<ID3D11VideoProcessorEnumerator> vp_enum_;
    ComPtr<ID3D11VideoProcessor> vp_;
    ComPtr<ID3D11VideoProcessorInputView> vp_in_;
    ComPtr<ID3D11VideoProcessorOutputView> vp_out_;
    ID3D11Texture2D *vp_out_target_ = nullptr;  // what vp_out_ views
    struct ProcessorKey {
        UINT in_w = 0, in_h = 0, out_w = 0, out_h = 0;
        Encoding in = Encoding::Sdr;
        bool hdr = false, vsr = false;
        bool operator==(const ProcessorKey &o) const {
            return in_w == o.in_w && in_h == o.in_h && out_w == o.out_w && out_h == o.out_h && in == o.in &&
                   hdr == o.hdr && vsr == o.vsr;
        }
    } vp_key_;
    UINT vp_frame_ = 0;
    bool processor_ok_ = false, processor_failed_ = false;
    std::string processor_why_;
    std::string processor_init_why_;  // why it cannot run at all (init): what configure() goes back to

    std::unique_ptr<fg::Sr> sr_;
    std::unique_ptr<fg::Resample> resample_;
    std::wstring sr_folder_;
    bool sr_installed_ = false;
    UINT sr_failed_w_ = 0, sr_failed_h_ = 0;  // a size it could not be made at
    std::string sr_why_;
    int sr_level_set_ = -1;

    std::string way_;
    bool scaled_ = false, hdr_ran_ = false, nvidia_ran_ = false;
    UINT64 last_nvidia_ = 0, frames_ = 0;
};

// Where NVIDIA's Video Effects SDK is (NVIDIA SR, NVIDIA Video Frame
// Generation): GLASIR_VFG_RUNTIME, else engine\nvidia-vfg beside Glasir.exe.
std::wstring nvidia_runtime_folder();

}  // namespace glasir::native
