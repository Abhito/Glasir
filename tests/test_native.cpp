// SPDX-License-Identifier: MIT
// The native engine's rules that need no GPU (src/native/native_util.h):
// where the picture goes in the window, what each key does, the audio
// messages' "+N"/"-N"/"N"; the stages' order (seams.h), what the FrameSlot
// says about a frame it hands over, whether a frame follows the one before,
// frame generation's clock with the stages' GPU time (pacing.h),
// the scaler's steps and sharpeners (scaler_d3d12.h), NVIDIA's scaling and RTX Video HDR's
// plan (island_scaler.h), Picture with RTX HDR for SDR, the glasir.ini words
// of Reflex, NVIDIA's models and the scaling; and glasir.ini's engine.backend
// and video.enhance_before_upscale; [dlss5]'s keys, the model's working size
// at a resolution scale and the skin steering (dlss5_stage.h).
#include <windows.h>

#include <cmath>
#include <cstdio>
#include <string>

#include "dlss5_stage.h"
#include "frame_slot.h"
#include "island_scaler.h"
#include "native_menu.h"
#include "native_util.h"
#include "pacing.h"
#include "scaler_d3d12.h"
#include "seams.h"
#include "settings.h"

using namespace glasir;
using namespace glasir::native;

namespace {

int g_failures = 0;

void expect(bool ok, const char *what) {
    std::printf("%-62s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) ++g_failures;
}

bool rect_is(const RECT &r, LONG l, LONG t, LONG rr, LONG b) {
    return r.left == l && r.top == t && r.right == rr && r.bottom == b;
}

bool close_to(double a, double b, double eps = 1e-9) { return std::fabs(a - b) <= eps; }

void stage_tests() {
    const auto up_first = stage_order(false), enhance_first = stage_order(true);
    expect(up_first[0] == StageKind::Upscale && up_first[1] == StageKind::Enhance,
           "default order: upscale, then enhance");
    expect(enhance_first[0] == StageKind::Enhance && enhance_first[1] == StageKind::Upscale,
           "enhance_before_upscale: enhance, then upscale");
    expect(std::string(stage_order_name(false)) == "upscale,enhance,framegen", "order name, default");
    expect(std::string(stage_order_name(true)) == "enhance,upscale,framegen", "order name, enhance first");
}

void frame_slot_tests() {
    FrameSlot slot(4);
    const BYTE a[4] = {1, 2, 3, 4}, b[4] = {5, 6, 7, 8};
    FrameSlot::TakeInfo info;
    slot.publish(a, 4, true);
    const std::vector<BYTE> *f = slot.take(0, &info);
    expect(f && (*f)[0] == 1 && info.is_new_frame && info.stamp > 0, "FrameSlot: a new frame says so, stamped");
    const LONG64 first_stamp = info.stamp;
    slot.publish(a, 4, false);
    f = slot.take(0, &info);
    expect(f && !info.is_new_frame && info.stamp >= first_stamp, "FrameSlot: a keepalive says it is one");
    slot.publish(b, 4, true);
    slot.publish(a, 4, false);  // must not push the new frame out
    f = slot.take(0, &info);
    expect(f && (*f)[0] == 5 && info.is_new_frame, "FrameSlot: a keepalive never displaces a new frame");
    expect(slot.take(0, &info) == nullptr, "FrameSlot: nothing more to take");
    slot.publish(a, 4, true);
    expect(slot.take(0) != nullptr, "FrameSlot: take() without TakeInfo (classic) still works");
}

void pacing_tests() {
    IntervalMeter meter;
    expect(!meter.push(0.0), "meter: the first frame has no pair");
    bool follows = true;
    for (int i = 1; i <= 10; ++i) follows = meter.push(i / 30.0) && follows;
    expect(follows && close_to(meter.interval(), 1.0 / 30.0, 1e-6), "meter: 30 fps measures 1/30 s, frames follow");
    expect(!meter.push(10 / 30.0 + 0.5), "meter: a frame after a 0.5 s pause has no pair");
    meter.reset();
    for (int i = 0; i <= 10; ++i) meter.push(i / 60.0);
    expect(!meter.push(10 / 60.0 + 3.0 / 60.0), "meter: a frame three intervals late (a hitch) is shown as it comes");
    expect(close_to(meter.interval(), 1.0 / 60.0, 1e-6), "meter: the median ignores one hitch");

    expect(display_fit(2, 1.0 / 30, 120) == 2, "display: 2x of 30 fps fits 120 Hz");
    expect(display_fit(4, 1.0 / 30, 120) == 4, "display: 4x of 30 fps fits 120 Hz");
    expect(display_fit(4, 1.0 / 60, 120) == 2, "display: 4x of 60 fps is 2x on 120 Hz");
    expect(display_fit(2, 1.0 / 60, 60) == 1, "display: 60 fps on 60 Hz: none");
    expect(display_fit(2, 1.0 / 60.5, 60) == 1, "display: 60.5 fps x2 does not fit 60 Hz");
    expect(display_fit(2, 1.0 / 30.2, 60) == 2, "display: 30.2 fps x2 fits 60 Hz (2 % slack)");
    expect(display_fit(3, 1.0 / 30, 0) == 3, "display: refresh not known: as asked");

    expect(gpu_fits(2, 1.0 / 30, 0.005), "gpu: 5 ms fits a 16.7 ms step");
    expect(!gpu_fits(2, 1.0 / 60, 0.008), "gpu: 8 ms does not fit 80 % of an 8.3 ms step");
    expect(gpu_fits(2, 1.0 / 60, 0), "gpu: not measured yet: fits");

    const double I = 1.0 / 30;
    expect(close_to(sub_frame_time(10, I, 2, 0), 10) && close_to(sub_frame_time(10, I, 2, 1), 10 + I / 2),
           "2x: in between at start, the real frame half an interval later");
    expect(close_to(sub_frame_time(10, I, 4, 3), 10 + 3 * I / 4), "4x: the real frame 3/4 of an interval later");
    expect(sub_frame_phase(0, 2) == 0.5f, "2x: the frame in between at t = 1/2");
    expect(sub_frame_phase(0, 3) == 1.0f / 3 && sub_frame_phase(1, 3) == 2.0f / 3, "3x: t = 1/3, 2/3");
    expect(sub_frame_phase(2, 4) == 0.75f, "4x: the third in between at t = 3/4");

    using Why = FrameGenGovernor::Why;
    FrameGenGovernor gov;
    Why why;
    expect(gov.choose(2, 0, 120, 0, why) == 1 && why == Why::Rate, "governor: no rate yet: none, says why");
    expect(gov.choose(2, I, 120, 0, why) == 2 && why == Why::None, "governor: 2x of 30 fps on 120 Hz");
    expect(gov.choose(4, 1.0 / 60, 120, 0, why) == 2 && why == Why::Display, "governor: 4x of 60 on 120 Hz: 2x, the display");
    for (int i = 0; i < 9; ++i) gov.add_gen_time(0.010);
    expect(close_to(gov.gen_time(), 0.010), "governor: the median GPU time");
    expect(gov.choose(4, I, 120, 1, why) == 2 && why == Why::Gpu, "governor: 10 ms a frame: 4x falls to 2x, the GPU");
    for (int i = 0; i < 9; ++i) gov.add_gen_time(0.030);
    expect(gov.choose(2, I, 120, 2, why) == 1 && why == Why::Gpu, "governor: 30 ms a frame: paused");
    expect(gov.choose(2, I, 120, 4, why) == 1 && why == Why::Gpu, "governor: still paused 2 s later");
    expect(gov.choose(2, I, 120, 7.5, why) == 2, "governor: tries again after 5 s (measures anew)");
    FrameGenGovernor lighter;
    for (int i = 0; i < 9; ++i) lighter.add_gen_time(0.030);
    expect(lighter.choose(2, I, 120, 0, why, true) == 2 && why == Why::Gpu,
           "governor: a generator with a lighter model keeps 2x and is told the GPU is behind");
    {
        FrameGenGovernor shown;
        for (int i = 0; i < 9; ++i) shown.add_gen_time(0.030);
        bool short_of_gpu = false;
        expect(shown.choose(4, 1.0 / 60, 120, 0, why, true, &short_of_gpu) == 2 && why == Why::Display && short_of_gpu,
               "governor: a lighter model held by the display: the display is the reason, the GPU short too");
    }
    expect(lighter.choose(2, I, 120, 0.1, why, false) == 1 && why == Why::Gpu, "governor: ... without one, it pauses");
    lighter.forget_gen_time();
    expect(close_to(lighter.gen_time(), 0), "governor: forget_gen_time (another model) measures again");

    // The stages' GPU time (DLSS 5's above all) counts: they run once for each
    // frame from the source, the frames in between m - 1 times.
    expect(gpu_fits(2, I, 0.003, 0.020), "gpu: stages 20 ms + 3 ms in between fit 80 % of 33 ms");
    expect(!gpu_fits(2, I, 0.003, 0.025), "gpu: stages 25 ms + 3 ms in between do not");
    expect(gpu_fits(2, 1.0 / 60, 0.001, 0.003), "gpu: DLSS 5 at 3 ms + 1 ms fits 60 fps x2");
    expect(!gpu_fits(4, 1.0 / 60, 0.001, 0.012), "gpu: 12 ms stages + 3 x 1 ms do not fit 60 fps x4");
    expect(gpu_fits(3, 1.0 / 60, 0.001, 0.010), "gpu: 10 ms stages + 2 x 1 ms fit 60 fps x3");
    expect(close_to(schedule_start(10, 0.003, 0.001), 10.004), "schedule: starts once the stages and one in between are made");
    expect(close_to(schedule_start(10, -1, 0), 10), "schedule: no negative times");

    FrameGenGovernor staged;
    for (int i = 0; i < 9; ++i) staged.add_gen_time(0.001);
    expect(staged.choose(4, 1.0 / 30, 120, 0, why) == 4, "governor: 1 ms in between, no stage time: 4x");
    for (int i = 0; i < 2; ++i) staged.add_stage_time(0.030);
    expect(close_to(staged.stage_time(), 0) && staged.choose(4, 1.0 / 30, 120, 0, why) == 4,
           "governor: stage time counts from three measurements");
    for (int i = 0; i < 7; ++i) staged.add_stage_time(0.020);
    expect(close_to(staged.stage_time(), 0.020), "governor: the stages' median GPU time");
    expect(staged.choose(4, 1.0 / 30, 120, 0, why) == 4 && why == Why::None,
           "governor: 20 ms stages + 3 x 1 ms fit 4x of 30 fps");
    for (int i = 0; i < 9; ++i) staged.add_stage_time(0.025);
    expect(staged.choose(4, 1.0 / 30, 120, 0, why) == 2 && why == Why::Gpu,
           "governor: 25 ms stages: 4x falls to 2x, the GPU");
    for (int i = 0; i < 9; ++i) staged.add_stage_time(0.030);
    expect(staged.choose(2, 1.0 / 30, 120, 1, why) == 1 && why == Why::Gpu, "governor: 30 ms stages: paused");
    staged.forget_stage_time();
    expect(close_to(staged.stage_time(), 0), "governor: forget_stage_time (DLSS 5 off, a new size) measures again");

    // StageFrame::follows (seams.h, "Time").
    IntervalMeter m2;
    bool first = stage_follows(true, true, m2.push(0.0));
    bool steady = true;
    for (int i = 1; i <= 5; ++i) steady = stage_follows(true, true, m2.push(i / 30.0)) && steady;
    const bool after_pause = stage_follows(true, true, m2.push(5 / 30.0 + 1.0));
    expect(!first && steady && !after_pause, "follows: not the first frame, then each at the rate, not after a pause");
    expect(stage_follows(true, false, false), "follows: a keepalive (the same picture) follows");
    expect(!stage_follows(false, false, true), "follows: the same frame made again for a setting does not");
}

struct CountingStage : IStage {
    int released = 0, forgotten = 0;
    const char *name() const override { return "counting"; }
    bool active() const override { return true; }
    FrameDesc record(const StageFrame &f) override { return f.input; }
    void release() override { ++released; }
    void forget() override { ++forgotten; }
};

void stage_interface_tests() {
    CountingStage stage;
    IStage &s = stage;
    s.forget();
    s.shutdown();
    expect(stage.forgotten == 1 && stage.released == 1, "IStage: forget() is the stage's; shutdown() releases by default");
}

void scale_tests() {
    ScalerConfig lanczos, fsr;
    fsr.mode = ScaleMode::Fsr;
    ScalePlan p = plan_scale(lanczos, 1920, 1080, 1920, 1080);
    expect(p.nothing(), "scale: the rectangle's size, no Sharpen: untouched");
    p = plan_scale(lanczos, 1920, 1080, 2560, 1440);
    expect(p.lanczos && !p.easu_w, "scale: Lanczos up");
    p = plan_scale(fsr, 1920, 1080, 2560, 1440);
    expect(p.easu_w == 2560 && p.easu_h == 1440 && !p.lanczos, "scale: FSR 1 up is EASU to the rectangle");
    p = plan_scale(fsr, 3840, 2160, 2560, 1440);
    expect(!p.easu_w && p.lanczos, "scale: FSR 1 down is Lanczos");
    fsr.target_lines = 2160;
    p = plan_scale(fsr, 1920, 1080, 2560, 1440);
    expect(p.supersample && p.easu_w == 3840 && p.easu_h == 2160 && p.lanczos, "scale: Supersample 4K: EASU, Lanczos down");
    fsr.target_lines = 4320;
    p = plan_scale(fsr, 640, 360, 1280, 720);
    expect(p.easu_h == 1440, "scale: Supersample is at most 4x the capture");
    fsr.target_lines = 1440;
    p = plan_scale(fsr, 2560, 1440, 3440, 1440);
    expect(!p.supersample && p.lanczos, "scale: Supersample no larger than the capture: not used");
    lanczos.target_lines = 2160;
    p = plan_scale(lanczos, 1920, 1080, 2560, 1440);
    expect(!p.supersample && !p.easu_w, "scale: Supersample is FSR 1's only");
    lanczos.sharpen = 2;
    p = plan_scale(lanczos, 1920, 1080, 1920, 1080);
    expect(p.sharpen_passes == 1 && !p.lanczos, "scale: Sharpen alone at the same size");
    expect(sharpen_strength(0) == 0 && close_to(sharpen_strength(1), 0.25, 1e-6) && close_to(sharpen_strength(2), 0.5, 1e-6) &&
               close_to(sharpen_strength(3), std::exp2(-0.5), 1e-6),
           "scale: Sharpen's strengths (2, 1, 0.5 stops)");
}

void sharpen_method_tests() {
    static const char *const kWords[] = {"rcas", "nis", "adaptive", "luma", "finesharp"};
    bool words = true;
    for (int i = 0; i < 5; ++i)
        words = words && std::string(sharpen_method_word(i)) == kWords[i] && sharpen_method_from(kWords[i]) == i &&
                sharpen_method_from(std::string(1, char('0' + i))) == i;
    expect(words, "sharpen_method: rcas, nis, adaptive, luma, finesharp (and 0-4) both ways");
    expect(sharpen_method_from("NIS") == 1 && sharpen_method_from("FineSharp") == 4 && sharpen_method_from("Luma") == 3,
           "sharpen_method: any case");
    expect(sharpen_method_from("cas") == -1 && sharpen_method_from("") == -1 && sharpen_method_from("5") == -1 &&
               sharpen_method_from("lumas") == -1 && sharpen_method_from("bilateral") == -1,
           "sharpen_method: unknown words");
    expect(std::string(sharpen_method_word(-1)) == "rcas" && std::string(sharpen_method_word(9)) == "finesharp",
           "sharpen_method_word: out of range clamped");

    ScalerConfig a, b;
    expect(a == b && a.sharpen_method == SharpenMethod::Rcas, "ScalerConfig: RCAS by default");
    b.sharpen_method = SharpenMethod::Nis;
    expect(!(a == b), "ScalerConfig: another sharpener is another configuration");
    a.sharpen_method = SharpenMethod::Nis;
    expect(a == b, "ScalerConfig: the same sharpener, equal");

    // The passes at the rectangle's size, for each sharpener, and none while off.
    ScalerConfig c;
    bool passes = true, off = true;
    for (int m = 0; m < 5; ++m) {
        c.sharpen_method = SharpenMethod(m);
        c.sharpen = 0;
        off = off && plan_scale(c, 1920, 1080, 1920, 1080).nothing();
        c.sharpen = 2;
        const ScalePlan p = plan_scale(c, 1920, 1080, 1920, 1080);
        const int want = (m == int(SharpenMethod::Adaptive) || m == int(SharpenMethod::FineSharp)) ? 2 : 1;
        passes = passes && p.sharpen_passes == want && !p.lanczos && !p.easu_w && !p.nothing();
    }
    expect(off, "scale: Sharpen off is untouched whatever the sharpener");
    expect(passes, "scale: RCAS, NIS, Luma Bilateral one pass; Adaptive, FineSharp two");
    c.mode = ScaleMode::Fsr;
    c.sharpen_method = SharpenMethod::FineSharp;
    c.sharpen = 3;
    const ScalePlan up = plan_scale(c, 1280, 720, 2560, 1440);
    expect(up.easu_w == 2560 && up.sharpen_passes == 2, "scale: FSR 1 up, then FineSharp's two passes");

    // The strengths: 0 while off; for each sharpener, Low < Medium < High;
    // RCAS's are sharpen_strength's.
    bool rising = true;
    for (int m = 0; m < 5; ++m) {
        const SharpenMethod sm = SharpenMethod(m);
        rising = rising && sharpen_amount(sm, 0) == 0.0f && sharpen_amount(sm, 1) > 0.0f &&
                 sharpen_amount(sm, 1) < sharpen_amount(sm, 2) && sharpen_amount(sm, 2) < sharpen_amount(sm, 3) &&
                 sharpen_amount(sm, 9) == sharpen_amount(sm, 3);
    }
    expect(rising, "sharpen_amount: off 0, then Low < Medium < High for each sharpener");
    expect(sharpen_amount(SharpenMethod::Rcas, 1) == sharpen_strength(1) &&
               sharpen_amount(SharpenMethod::Rcas, 3) == sharpen_strength(3),
           "sharpen_amount: RCAS's are its strengths");
}

}  // namespace

void island_tests() {
    UINT w = 0, h = 0;
    island_target(0, 1920, 1080, 2560, 1440, 4.0, w, h);
    expect(w == 2560 && h == 1440, "island_target: no Supersample is the rectangle");
    island_target(2160, 1920, 1080, 2560, 1440, 4.0, w, h);
    expect(w == 3840 && h == 2160, "island_target: 4K from 1080p");
    island_target(4320, 1280, 720, 2560, 1440, 4.0, w, h);
    expect(w == 5120 && h == 2880, "island_target: at most four times");
    island_target(1080, 1920, 1080, 2560, 1440, 4.0, w, h);
    expect(w == 2560 && h == 1440, "island_target: a target no larger than the capture is the rectangle");

    IslandConfig c;
    c.rtx_hdr = true;
    IslandPlan p = plan_island(c, true, true, 1920, 1080, true, 2560, 1440);
    expect(p.hdr && !p.vsr && !p.sr && p.out_w == 1920 && p.out_h == 1080, "plan: RTX Video HDR alone keeps the size");
    p = plan_island(c, true, true, 1920, 1080, false, 2560, 1440);
    expect(p.nothing(), "plan: RTX Video HDR leaves HDR frames alone");
    p = plan_island(c, false, true, 1920, 1080, true, 2560, 1440);
    expect(p.nothing(), "plan: no video processor, no RTX Video HDR");

    c = IslandConfig{};
    c.mode = IslandMode::Vsr;
    p = plan_island(c, true, true, 1920, 1080, true, 2560, 1440);
    expect(p.vsr && !p.hdr && p.processor() && p.out_w == 2560 && p.out_h == 1440, "plan: VSR to the rectangle");
    p = plan_island(c, true, true, 2560, 1440, true, 2560, 1440);
    expect(p.nothing(), "plan: VSR does nothing for a capture that fills the rectangle");
    p = plan_island(c, true, true, 3840, 2160, true, 2560, 1440);
    expect(p.nothing(), "plan: VSR never scales down");
    p = plan_island(c, false, true, 1920, 1080, true, 2560, 1440);
    expect(p.nothing(), "plan: VSR without the video processor falls back");
    c.target_lines = 2160;
    p = plan_island(c, true, true, 1920, 1080, true, 2560, 1440);
    expect(p.vsr && p.out_w == 3840 && p.out_h == 2160, "plan: VSR makes Supersample's size");
    c.rtx_hdr = true;
    p = plan_island(c, true, true, 1920, 1080, true, 2560, 1440);
    expect(p.vsr && p.hdr && p.vp_w == 3840, "plan: VSR and RTX Video HDR in one pass");

    c = IslandConfig{};
    c.mode = IslandMode::Sr;
    p = plan_island(c, true, true, 1920, 1080, true, 2560, 1440);
    expect(p.sr && !p.processor() && p.sr_w == 2560 && p.sr_h == 1440 && !p.resample && p.out_w == 2560,
           "plan: NVIDIA SR to the rectangle");
    p = plan_island(c, true, true, 1280, 720, true, 7680, 4320);
    expect(p.sr && p.sr_w == 5120 && p.sr_h == 2880 && p.resample && p.out_w == 7680 && p.out_h == 4320,
           "plan: NVIDIA SR four times, then resampled to the rectangle");
    p = plan_island(c, true, false, 1920, 1080, true, 2560, 1440);
    expect(p.nothing(), "plan: NVIDIA SR not there falls back");
    c.target_lines = 4320;
    p = plan_island(c, true, true, 1920, 1080, true, 2560, 1440);
    expect(p.sr && p.sr_w == 7680 && p.sr_h == 4320 && p.resample && p.out_w == 2560 && p.out_h == 1440,
           "plan: NVIDIA SR at Supersample's size, then down to the rectangle");
    c.target_lines = 0;
    c.rtx_hdr = true;
    p = plan_island(c, true, true, 1920, 1080, true, 2560, 1440);
    expect(p.sr && p.hdr && !p.vsr && p.vp_w == 1920 && p.vp_h == 1080, "plan: RTX Video HDR, then NVIDIA SR");
    expect(plan_island(c, true, true, 0, 0, true, 2560, 1440).nothing(), "plan: no picture, nothing");
}

void picture_tests() {
    // choose_picture(picture: 0 auto 1 sdr 2 hdr, live, signal: 1 hdr 0 sdr -1 unknown, shown_hdr, rtx, nvidia)
    PictureChoice c = choose_picture(0, true, 1, false, false, true);
    expect(c.frames_hdr && !c.rtx_hdr, "picture auto follows an HDR signal");
    c = choose_picture(0, true, 0, true, true, true);
    expect(!c.frames_hdr && !c.rtx_hdr, "picture auto follows an SDR signal (no RTX HDR)");
    c = choose_picture(0, true, -1, true, false, false);
    expect(c.frames_hdr, "picture auto keeps what it shows while the signal is not known");
    c = choose_picture(2, true, 0, false, false, true);
    expect(c.frames_hdr && !c.rtx_hdr, "picture HDR without RTX HDR: everything as HDR");
    c = choose_picture(2, true, 0, false, true, true);
    expect(!c.frames_hdr && c.rtx_hdr, "picture HDR with RTX HDR: an SDR signal through RTX Video HDR");
    c = choose_picture(2, true, 1, false, true, true);
    expect(c.frames_hdr && !c.rtx_hdr, "picture HDR with RTX HDR: an HDR signal as HDR");
    c = choose_picture(2, true, 0, false, true, false);
    expect(c.frames_hdr && !c.rtx_hdr, "picture HDR with RTX HDR on another GPU: everything as HDR");
    c = choose_picture(1, true, 1, true, true, true);
    expect(!c.frames_hdr && !c.rtx_hdr, "picture SDR is SDR");
    c = choose_picture(2, false, 1, true, true, true);
    expect(!c.frames_hdr && !c.rtx_hdr, "an 8-bit capture is SDR frames");

    expect(low_latency_from("boost") == 2 && low_latency_from("on") == 1 && low_latency_from("off") == 0 &&
               low_latency_from("fast") == -1,
           "video.low_latency words");
    expect(std::string(low_latency_word(2)) == "boost" && std::string(low_latency_word(0)) == "off",
           "low_latency_word");
    expect(nvidia_quality_from("auto") == 3 && nvidia_quality_from("low") == 0 && nvidia_quality_from("ultra") == -1,
           "framegen.nvidia_quality words");
    expect(std::string(nvidia_quality_word(3)) == "auto", "nvidia_quality_word");
    expect(scaling_quality_from("ultra") == 3 && scaling_quality_from("auto") == -1, "video.scaling_quality words");
    expect(scaling_from("nvidia") == 5 && scaling_from("vsr") == 2 && scaling_from("lanczos") == 0 &&
               scaling_from("xbr") == -1,
           "video.scaling words");
    expect(std::string(scaling_word(5)) == "nvidia" && std::string(scaling_word(1)) == "fsr", "scaling_word");
    expect(enhancer_follows(true) && !enhancer_follows(false),
           "the enhancer's history goes on over a pause, not over a setting rerun");
}

int main() {
    stage_tests();
    frame_slot_tests();
    pacing_tests();
    stage_interface_tests();
    scale_tests();
    sharpen_method_tests();
    island_tests();
    picture_tests();

    // 16:9 on an ultrawide: bars left and right (the owner's 3440x1440).
    expect(rect_is(fit_picture(3440, 1440, 2560, 1440), 440, 0, 3000, 1440), "2560x1440 on 3440x1440: x 440-3000");
    expect(rect_is(fit_picture(2560, 1440, 1920, 1080), 0, 0, 2560, 1440), "1920x1080 on 2560x1440 fills it");
    expect(rect_is(fit_picture(1920, 1200, 1920, 1080), 0, 60, 1920, 1140), "16:9 on 16:10: bars top and bottom");
    expect(rect_is(fit_picture(1280, 720, 3840, 2160), 0, 0, 1280, 720), "a larger capture is scaled down to fit");
    expect(rect_is(fit_picture(0, 0, 1280, 720), 0, 0, 0, 0), "no client area: an empty rectangle");

    expect(action_for_key('F', false) == Action::Fullscreen, "f: full screen");
    expect(action_for_key(VK_UP, false) == Action::VolumeUp, "Up: volume");
    expect(action_for_key(VK_UP, true) == Action::BoostUp, "Ctrl+Up: boost");
    expect(action_for_key(VK_DOWN, true) == Action::BoostDown, "Ctrl+Down: boost");
    expect(action_for_key('R', true) == Action::AudioRestart, "Ctrl+r: audio restart");
    expect(action_for_key('R', false) == Action::None, "r alone: nothing");
    expect(action_for_key(VK_OEM_4, false) == Action::DelayDown, "[: delay down");
    expect(action_for_key(VK_OEM_6, false) == Action::DelayUp, "]: delay up");
    expect(action_for_key(VK_ESCAPE, false) == Action::Quit, "Esc: quit (the menu closes first)");
    expect(action_for_key(VK_TAB, false) == Action::Menu, "Tab: menu");
    expect(action_for_key(VK_F7, false) == Action::Hud, "F7: HUD");
    expect(action_for_name("Ctrl+UP") == Action::BoostUp, "IPC keypress Ctrl+UP");
    expect(action_for_name("TAB") == Action::Menu, "IPC keypress TAB");
    expect(action_for_name("s") == Action::Screenshot, "IPC keypress s");
    expect(action_for_name("nonsense") == Action::None, "IPC keypress of an unknown key");

    expect(adjust(100, "+25") == 125, "adjust +25");
    expect(adjust(100, "-25") == 75, "adjust -25");
    expect(adjust(100, "40") == 40, "adjust 40");
    expect(adjust(100, "") == 100, "adjust nothing");
    expect(adjust(100, "x") == 100, "adjust garbage");

    Settings s;
    std::wstring error;
    expect(s.engine == Settings::Engine::Native, "engine.backend defaults to native");
    expect(std::string(default_settings_text()).find("\n[engine]\n") != std::string::npos &&
               std::string(default_settings_text()).find("\nbackend = native\n") != std::string::npos,
           "the default glasir.ini: [engine] backend = native");
    expect(apply_override(s, L"engine.backend=native", error) && s.engine == Settings::Engine::Native,
           "engine.backend=native");
    expect(apply_override(s, L"engine.backend=classic", error) && s.engine == Settings::Engine::Classic,
           "engine.backend=classic");
    expect(!apply_override(s, L"engine.backend=vulkan", error), "engine.backend=vulkan is refused");
    expect(std::wstring(engine_name(Settings::Engine::Native)) == L"native", "engine_name(native)");
    expect(!s.enhance_before_upscale, "video.enhance_before_upscale defaults to 0");
    expect(apply_override(s, L"video.enhance_before_upscale=1", error) && s.enhance_before_upscale,
           "video.enhance_before_upscale=1");
    expect(!apply_override(s, L"video.enhance_before_upscale=maybe", error), "video.enhance_before_upscale=maybe is refused");
    // [dlss5] (native engine): defaults as before (the model's own look), not in the default file.
    {
        Settings d;
        expect(d.dlss5_intensity == 100 && d.dlss5_preset == 0 && d.dlss5_white_nits == 0,
               "dlss5 tuning defaults: 100 %, preset default, HDR white auto");
        expect(d.dlss5_style == 0 && d.dlss5_local_tone == 100 && d.dlss5_structure == 100 && d.dlss5_skin == 45 &&
                   d.dlss5_color == 100 && !d.dlss5_character_mask && d.dlss5_skin_independent &&
                   !d.dlss5_ui_correction && d.dlss5_passes == 1 && d.dlss5_scale == 100,
               "dlss5 look defaults: style default, tone/structure/color 1.00, skin 0.45, mask off, independent skin, "
               "UI correction off, 1 pass, 100 %");
        const std::string text = default_settings_text();
        for (const char *key : {"intensity", "hdr_white_nits", "preset", "style", "local_tone", "structure", "skin",
                                "character_mask", "ui_correction", "passes", "resolution_scale", "stability"})
            expect(text.find(std::string("\n") + key + " =") == std::string::npos,
                   (std::string("dlss5.") + key + " is not in the default glasir.ini").c_str());
        expect(apply_override(d, L"dlss5.intensity=40", error) && d.dlss5_intensity == 40, "dlss5.intensity=40");
        expect(apply_override(d, L"dlss5.intensity=75%", error) && d.dlss5_intensity == 75, "dlss5.intensity=75%");
        expect(apply_override(d, L"dlss5.intensity=0", error) && d.dlss5_intensity == 0, "dlss5.intensity=0");
        expect(!apply_override(d, L"dlss5.intensity=101", error) && d.dlss5_intensity == 0,
               "dlss5.intensity=101 is refused");
        expect(apply_override(d, L"dlss5.preset=1", error) && d.dlss5_preset == 1, "dlss5.preset=1");
        expect(apply_override(d, L"dlss5.preset=Default", error) && d.dlss5_preset == 0, "dlss5.preset=Default");
        expect(!apply_override(d, L"dlss5.preset=2", error) && d.dlss5_preset == 0,
               "dlss5.preset=2 is refused (the runtime gives preset 0's picture)");
        expect(std::wstring(dlss5_preset_name(1)) == L"1" && std::wstring(dlss5_preset_name(0)) == L"default",
               "dlss5_preset_name");
        expect(apply_override(d, L"dlss5.hdr_white_nits=300", error) && d.dlss5_white_nits == 300,
               "dlss5.hdr_white_nits=300");
        expect(!apply_override(d, L"dlss5.hdr_white_nits=100", error) && !apply_override(d, L"dlss5.hdr_white_nits=2000", error) &&
                   d.dlss5_white_nits == 300,
               "dlss5.hdr_white_nits out of 203-1000 is refused");
        expect(apply_override(d, L"dlss5.hdr_white_nits=Auto", error) && d.dlss5_white_nits == 0, "dlss5.hdr_white_nits=auto");
        // The look.
        expect(apply_override(d, L"dlss5.style=natural", error) && d.dlss5_style == 1, "dlss5.style=natural");
        expect(apply_override(d, L"dlss5.style=2", error) && d.dlss5_style == 2, "dlss5.style=2");
        expect(!apply_override(d, L"dlss5.style=3", error) && d.dlss5_style == 2, "dlss5.style=3 is refused (2's picture)");
        for (int st = 0; st < 3; ++st) {
            Settings back;
            const std::wstring a = std::wstring(L"dlss5.style=") + dlss5_style_name(st);
            expect(apply_override(back, a, error) && back.dlss5_style == st, "dlss5_style_name reads back");
        }
        expect(apply_override(d, L"dlss5.local_tone=0.30", error) && d.dlss5_local_tone == 30, "dlss5.local_tone=0.30");
        expect(apply_override(d, L"dlss5.structure=0.7", error) && d.dlss5_structure == 70, "dlss5.structure=0.7");
        expect(apply_override(d, L"dlss5.skin=45%", error) && d.dlss5_skin == 45, "dlss5.skin=45%");
        expect(apply_override(d, L"dlss5.color=1", error) && d.dlss5_color == 100, "dlss5.color=1 (1.00)");
        expect(apply_override(d, L"dlss5.color=0", error) && d.dlss5_color == 0, "dlss5.color=0");
        expect(!apply_override(d, L"dlss5.local_tone=30", error) && !apply_override(d, L"dlss5.structure=1.5", error) &&
                   !apply_override(d, L"dlss5.skin=-0.1", error) && d.dlss5_local_tone == 30 && d.dlss5_structure == 70,
               "dlss5 look values out of 0.00-1.00 are refused");
        expect(apply_override(d, L"dlss5.character_mask=1", error) && d.dlss5_character_mask, "dlss5.character_mask=1");
        expect(apply_override(d, L"dlss5.skin_independent=0", error) && !d.dlss5_skin_independent,
               "dlss5.skin_independent=0");
        expect(apply_override(d, L"dlss5.ui_correction=on", error) && d.dlss5_ui_correction, "dlss5.ui_correction=on");
        expect(!apply_override(d, L"dlss5.ui_correction=maybe", error), "dlss5.ui_correction=maybe is refused");
        // Temporal stability: 0.70 by default, 0.00-1.00 like the look's sliders.
        expect(Settings{}.dlss5_stability == 70, "dlss5.stability defaults to 0.70");
        expect(apply_override(d, L"dlss5.stability=0", error) && d.dlss5_stability == 0, "dlss5.stability=0");
        expect(apply_override(d, L"dlss5.stability=1", error) && d.dlss5_stability == 100, "dlss5.stability=1 (1.00)");
        expect(apply_override(d, L"dlss5.stability=0.35", error) && d.dlss5_stability == 35, "dlss5.stability=0.35");
        expect(!apply_override(d, L"dlss5.stability=70", error) && !apply_override(d, L"dlss5.stability=-0.1", error) &&
                   d.dlss5_stability == 35,
               "dlss5.stability out of 0.00-1.00 is refused");
        expect(apply_override(d, L"dlss5.passes=2", error) && d.dlss5_passes == 2, "dlss5.passes=2");
        expect(!apply_override(d, L"dlss5.passes=5", error) && !apply_override(d, L"dlss5.passes=0", error) &&
                   d.dlss5_passes == 2,
               "dlss5.passes out of 1-4 is refused");
        // The resolution scale: % or its presets.
        expect(apply_override(d, L"dlss5.resolution_scale=75", error) && d.dlss5_scale == 75, "dlss5.resolution_scale=75");
        expect(apply_override(d, L"dlss5.resolution_scale=60%", error) && d.dlss5_scale == 60, "dlss5.resolution_scale=60%");
        expect(apply_override(d, L"dlss5.resolution_scale=Quality", error) && d.dlss5_scale == kDlss5ScaleQuality,
               "dlss5.resolution_scale=quality is 67");
        expect(apply_override(d, L"dlss5.resolution_scale=balanced", error) && d.dlss5_scale == kDlss5ScaleBalanced,
               "dlss5.resolution_scale=balanced is 58");
        expect(apply_override(d, L"dlss5.resolution_scale=performance", error) && d.dlss5_scale == kDlss5ScalePerformance,
               "dlss5.resolution_scale=performance is 50");
        expect(apply_override(d, L"dlss5.resolution_scale=full", error) && d.dlss5_scale == kDlss5ScaleFull,
               "dlss5.resolution_scale=full is 100");
        expect(!apply_override(d, L"dlss5.resolution_scale=49", error) && !apply_override(d, L"dlss5.resolution_scale=101", error) &&
                   d.dlss5_scale == 100,
               "dlss5.resolution_scale out of 50-100 is refused");

        Dlss5Tuning t;
        expect(t.intensity == 1.0f && t.preset == 0 && t.white_nits == 0.0f && t.style == 0 && t.local_tone == 1.0f &&
                   t.structure == 1.0f && t.color == 1.0f && !t.ui_correction && t.passes == 1 && t.scale == 100 &&
                   t.stability == 0.70f && t == Dlss5Tuning{},
               "Dlss5Tuning defaults are the stage's before tuning");
        t.white_nits = 300;
        expect(!(t == Dlss5Tuning{}), "Dlss5Tuning: another white point differs");
        t = Dlss5Tuning{};
        t.passes = 2;
        expect(!(t == Dlss5Tuning{}), "Dlss5Tuning: another pass count differs");
        t = Dlss5Tuning{};
        t.stability = 0.0f;
        expect(!(t == Dlss5Tuning{}), "Dlss5Tuning: another stability differs");
        expect(Dlss5Settings{}.stability == 70 && Dlss5Settings{}.stability == Settings{}.dlss5_stability &&
                   Dlss5Tuning{}.stability == float(Dlss5Settings{}.stability) / 100.0f,
               "Temporal stability's default is the same in the menu, glasir.ini and the stage");

        // HDR white Auto: 203 nits for a normal or bright scene, lower for a
        // darker one (0.7 stops a stop of key under 20 nits), never under 64.
        auto close_to = [](float a, float b) { return std::abs(a - b) <= 0.01f * b; };
        expect(Dlss5Tuning::kDefaultWhiteNits == 203.0f, "HDR white Auto: 203 nits");
        expect(dlss5_auto_white(20.0f) == 203.0f && dlss5_auto_white(80.0f) == 203.0f &&
                   dlss5_auto_white(5000.0f) == 203.0f,
               "HDR white Auto: 203 nits for a key of 20 nits and up");
        expect(close_to(dlss5_auto_white(10.0f), 203.0f * std::exp2(-0.7f)), "HDR white Auto: a stop darker, 0.7 stops lower");
        expect(close_to(dlss5_auto_white(5.0f), 203.0f * std::exp2(-1.4f)), "HDR white Auto: a key of 5 nits gives ~77");
        expect(dlss5_auto_white(1.0f) == 64.0f && dlss5_auto_white(0.0f) == 64.0f,
               "HDR white Auto: never under 64 nits");
        float last = 1e9f;
        bool falls = true;
        for (float key = 100.0f; key > 0.05f; key *= 0.8f) {
            const float w = dlss5_auto_white(key);
            falls = falls && w <= last && w >= 64.0f && w <= 203.0f;
            last = w;
        }
        expect(falls, "HDR white Auto: falls with the key, between 64 and 203 nits");

        // The model's working size: even below 100 %, the picture's at 100 %.
        auto size_is = [](UINT w, UINT h, int scale, UINT ew, UINT eh) {
            UINT ow = 0, oh = 0;
            dlss5_working_size(w, h, scale, ow, oh);
            return ow == ew && oh == eh;
        };
        expect(size_is(2560, 1440, 100, 2560, 1440), "working size: 100 % is the picture's");
        expect(size_is(2560, 1440, 50, 1280, 720), "working size: 50 % of 2560x1440 is 1280x720");
        expect(size_is(2560, 1440, 67, 1714, 964), "working size: 67 % of 2560x1440 is 1714x964 (even)");
        expect(size_is(2560, 1440, 58, 1484, 834), "working size: 58 % of 2560x1440 is 1484x834 (even)");
        expect(size_is(1920, 1080, 67, 1286, 724), "working size: 67 % of 1920x1080 is 1286x724");
        expect(size_is(1281, 721, 100, 1281, 721), "working size: an odd picture at 100 % stays odd");
        expect(size_is(1281, 721, 50, 640, 360), "working size: 50 % of 1281x721 is 640x360 (even)");
        expect(size_is(2560, 1440, 20, 1280, 720) && size_is(2560, 1440, 140, 2560, 1440),
               "working size: the scale is held to 50-100 %");
        bool even = true;
        for (int sc = 50; sc < 100; ++sc) {
            UINT ow = 0, oh = 0;
            dlss5_working_size(3440, 1440, sc, ow, oh);
            even = even && ow % 2 == 0 && oh % 2 == 0 && ow <= 3440 && oh <= 1440 && int(ow) >= 3440 * sc / 100 - 2;
        }
        expect(even, "working size: always even and within 2 pixels below the scale, 50-99 %");

        // What the runtime is sent for skin (RenoDX's SentSkinSteering).
        Dlss5Tuning k;
        k.structure = 0.6f;
        k.skin = 0.3f;
        float st = 0, sk = 0;
        dlss5_skin_steering(k, st, sk);
        expect(st == 0.6f && sk == 0.3f, "skin steering: independent skin keeps its own value");
        k.skin_independent = false;
        dlss5_skin_steering(k, st, sk);
        expect(st == 0.6f && sk == 0.6f, "skin steering: skin follows structure when not independent");
    }
    Settings peeked;
    expect(peek_settings(L"C:\\nonexistent-glasir-dir\\glasir.ini", {L"engine.backend=classic", L"bad"}, peeked) &&
               peeked.engine == Settings::Engine::Classic && GetFileAttributesW(L"C:\\nonexistent-glasir-dir") ==
                                                                INVALID_FILE_ATTRIBUTES,
           "peek_settings: a missing file is not written, overrides apply");

    std::printf("%s\n", g_failures ? "FAILED" : "all ok");
    return g_failures ? 1 : 0;
}
