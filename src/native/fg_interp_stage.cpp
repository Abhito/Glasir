// SPDX-License-Identifier: MIT
#include "fg_interp_stage.h"

#include <algorithm>

#include "d3d12_util.h"
#include "fg_interp.h"    // src/framegen (MPL-2.0), used as it is
#include "fg_vfg.h"       // src/framegen (MPL-2.0), used as it is
#include "fg_vfg_auto.h"  // src/framegen (MPL-2.0), used as it is
#include "island_scaler.h"  // nvidia_runtime_folder
#include "log.h"
#include "native_util.h"

namespace glasir::native {
namespace {
constexpr UINT64 kNvidiaQuiet = 120;  // frames in between without NVIDIA's filter before nvidia_ran() is false
const char *mode_name(int m) {
    static const char *const kNames[] = {"low", "medium", "high"};
    return kNames[std::clamp(m, 0, 2)];
}
}  // namespace

FgInterpStage::FgInterpStage()
    : interp_(std::make_unique<fg::Interpolator>()), vfg_(std::make_unique<fg::Vfg>()), pick_(std::make_unique<fg::VfgAuto>()) {}

FgInterpStage::~FgInterpStage() { shutdown(); }

void FgInterpStage::shutdown() {
    release();
    island_.destroy();
    ok_ = false;
    vfg_installed_ = false;
}

bool FgInterpStage::init(ID3D12Device *device, std::string &why) {
    ok_ = island_.create(device, why);
    failure_ = ok_ ? std::string() : why;
    nvidia_gpu_ = ok_ && d3d12::adapter_vendor(device) == 0x10DE;
    if (nvidia_gpu_) {
        vfg_folder_ = nvidia_runtime_folder();
        vfg_installed_ = fg::Vfg::runtime_present(vfg_folder_);
    }
    return ok_;
}

void FgInterpStage::release() {
    vfg_->release();  // its DLLs and CUDA stay for the next create (fg_nvfx.h)
    vfg_failed_ = vfg_use_failed_ = false;
    vfg_busy_ = -1;
    vfg_drew_ = false;
    interp_->release();
    for (auto &v : views_) v.Reset();
    for (auto &t : targets_) t.Reset();
    for (auto &p : pictures_) p.reset();
    for (auto &o : outputs_) o.reset();
    out_state_[0] = out_state_[1] = D3D12_RESOURCE_STATE_COMMON;
    w_ = h_ = 0;
    failed_w_ = failed_h_ = 0;
    kept_ = 0;
    if (island_.context()) island_.context()->ClearState();
}

void FgInterpStage::set_fast(bool fast) {
    fast_ = fast;
    apply_quality();
}

void FgInterpStage::apply_quality() {
    // As the add-on (glasir_framegen.cpp): quality = fast compares the 2x2
    // cells around each pixel, on the pixel alone.
    interp_->warp_ring = fast_ ? 2 : 3;
    interp_->warp_taps = fast_ ? 1 : 5;
    interp_->soft_temp = fast_ ? 0.02f : 0.04f;
    // EdgeRules, StillHud on and HistorySearch off: fg_interp.h's own defaults.
}

bool FgInterpStage::take_gen_time(double &seconds) {
    if (vfg_time_n_ > 0) {
        seconds = vfg_times_[--vfg_time_n_];
        return true;
    }
    return island_.ready() && island_.take_time(seconds);
}

void FgInterpStage::set_nvidia(bool on) {
    if (on == nvidia_) return;
    nvidia_ = on;
    model_changed_ = true;
    vfg_why_.clear();
    vfg_failed_ = false;
    if (!on) vfg_->release();
}

const std::string &FgInterpStage::vfg_why() const {
    static const std::string kNotNvidia = "it needs an NVIDIA RTX 40 or 50 series GPU";
    static const std::string kMissing = "NVIDIA Video Frame Generation is not downloaded (Glasir's window offers it)";
    if (nvidia_ && ok_ && !vfg_installed_) return nvidia_gpu_ ? kMissing : kNotNvidia;
    return vfg_why_;
}

void FgInterpStage::set_vfg_quality(int quality) {
    const bool pick = quality >= 3;
    const int mode = pick ? vfg_mode_ : std::clamp(quality, 0, 2);
    if (pick == vfg_auto_ && mode == vfg_mode_) return;
    vfg_auto_ = pick;
    vfg_mode_ = mode;
    model_changed_ = true;
    pick_->reset(fg::VfgMode(mode));
    vfg_busy_ = -1;
    vfg_use_failed_ = false;
    std::string error;
    // One that cannot be had this way is made anew at the next frame in between.
    if (vfg_->ready() && !vfg_->use(fg::VfgMode(mode), pick, error)) vfg_->release();
    vfg_failed_ = false;
}

bool FgInterpStage::vfg_running() const { return nvidia_ && vfg_->ready() && vfg_drew_; }

bool FgInterpStage::vfg_lighter() const { return vfg_auto_ && vfg_running() && pick_->has_smaller(); }

int FgInterpStage::vfg_mode_now() const { return vfg_->ready() ? int(vfg_->mode()) : vfg_mode_; }

// nvidia_quality = auto: pick_ has chosen another model. Its filter is made
// the first time (a moment's stop) and kept. The line says why in words,
// never a timing (NVIDIA's licence).
bool FgInterpStage::take_vfg_mode(const char *why) {
    const fg::VfgMode want = pick_->mode();
    std::string error;
    if (vfg_->ready() && !vfg_->use(want, true, error)) {
        pick_->failed(vfg_->mode());
        if (!vfg_use_failed_)
            log(L"native: NVIDIA Video Frame Generation, quality auto: another model could not be made ({}); it stays at {}",
                widen(error), widen(mode_name(int(vfg_->mode()))));
        vfg_use_failed_ = true;
        return false;
    }
    vfg_mode_ = int(want);
    vfg_busy_ = -1;
    model_changed_ = true;
    log(L"native: NVIDIA Video Frame Generation, quality auto: {} now ({})", widen(mode_name(vfg_mode_)), widen(why));
    return true;
}

void FgInterpStage::vfg_frame(double now, double interval, int m, bool strained, bool neural) {
    if (!vfg_auto_ || !vfg_running() || interval <= 0) {
        vfg_busy_ = -1;
        return;
    }
    // What a pair takes is for one number of frames in between: another starts over.
    if (m > 1 && m != vfg_pick_frames_) {
        if (vfg_pick_frames_ > 0) {
            pick_->reset(fg::VfgMode(vfg_mode_));
            vfg_busy_ = -1;
        }
        vfg_pick_frames_ = m;
    }
    if (pick_->frame(now, interval, vfg_busy_, strained, neural))
        take_vfg_mode(pick_->why() == fg::VfgAuto::Why::room ? "there is time to spare"
                                                             : "the frames in between were not keeping up");
    vfg_busy_ = -1;
}

// method = nvidia: NVIDIA's filter for this size, made at the first frame in
// between that needs it (its model takes a moment to load). False:
// fg_interp makes the frame; why is logged once for each size.
bool FgInterpStage::use_vfg() {
    if (!nvidia_ || !vfg_installed_) return false;
    if (vfg_->ready() && vfg_->width() == w_ && vfg_->height() == h_) return true;
    if (vfg_failed_ && vfg_failed_w_ == w_ && vfg_failed_h_ == h_) return false;
    std::string error;
    bool ten_bit = false;
    if (!sdk_started_) {
        sdk_started_ = true;
        if (on_sdk_start_) on_sdk_start_();
    }
    if (!fg::Vfg::takes(format_, ten_bit)) {
        error = "it does not take this picture format";
    } else if (vfg_->create(island_.device(), w_, h_, ten_bit, vfg_folder_, fg::VfgMode(vfg_mode_), true, error)) {
        vfg_failed_ = false;
        vfg_why_.clear();
        pick_->reset(fg::VfgMode(vfg_mode_));  // what a model takes is another matter at another size
        vfg_busy_ = -1;
        vfg_pick_frames_ = 0;
        model_changed_ = true;
        log(L"native: NVIDIA Video Frame Generation {} makes the frames in between (quality {}{}, {}x{}, {}-bit)",
            widen(vfg_->version()), vfg_auto_ ? L"auto, to begin with " : L"", widen(mode_name(vfg_mode_)), w_, h_,
            ten_bit ? 10 : 8);
        return true;
    }
    vfg_failed_ = true;
    vfg_failed_w_ = w_;
    vfg_failed_h_ = h_;
    vfg_why_ = error;
    log(L"native: NVIDIA Video Frame Generation did not start ({}); Glasir's own frame generation makes the frames",
        widen(error));
    return false;
}

bool FgInterpStage::make(UINT w, UINT h, DXGI_FORMAT format) {
    release();
    std::string error;
    bool ok = true;
    for (int i = 0; ok && i < 2; ++i) {
        ok = island_.share(w, h, format, pictures_[i], error) && island_.share(w, h, format, outputs_[i], error);
        if (ok) ok = SUCCEEDED(island_.device()->CreateShaderResourceView(pictures_[i].t11.Get(), nullptr, &views_[i]));
        if (ok) ok = SUCCEEDED(island_.device()->CreateRenderTargetView(outputs_[i].t11.Get(), nullptr, &targets_[i]));
    }
    if (ok) ok = interp_->create(island_.device(), w, h, error);
    if (!ok) {
        log(L"native: frame generation could not start at {}x{} ({}); frames are shown as they come", w, h,
            widen(error));
        release();
        failed_w_ = w;
        failed_h_ = h;
        return false;
    }
    apply_quality();
    w_ = w;
    h_ = h;
    format_ = format;
    log(L"native: frame generation (fg_interp on the Direct3D 11 island) at {}x{}", w, h);
    return true;
}

FrameDesc FgInterpStage::record(const StageFrame &f) {
    if (!active() || !f.input) return f.input;
    if (f.input.width != w_ || f.input.height != h_ || f.input.format != format_) {
        if (f.input.width == failed_w_ && f.input.height == failed_h_) return f.input;
        // The textures it replaces may be in use: everything before is let finish.
        f.gpu->flush();
        if (!make(f.input.width, f.input.height, f.input.format)) return f.input;
    }
    encoding_ = f.input.encoding;
    capture_time_ = f.capture_time;
    ID3D12GraphicsCommandList *l = f.gpu->list();
    const int slot = kept_ == 0 ? newest_ : newest_ ^ 1;
    ID3D12Resource *dst = pictures_[slot].r12.Get();
    d3d12::barrier(l, f.input.resource, kReadState, D3D12_RESOURCE_STATE_COPY_SOURCE);
    d3d12::barrier(l, dst, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    l->CopyResource(dst, f.input.resource);
    d3d12::barrier(l, dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    d3d12::barrier(l, f.input.resource, D3D12_RESOURCE_STATE_COPY_SOURCE, kReadState);
    newest_ = slot;
    kept_ = std::min(kept_ + 1, 2);
    return f.input;
}

bool FgInterpStage::generate(Gpu &gpu, float t, int index, int multiplier, FrameDesc &out) {
    if (!ready()) return false;
    const int k = out_next_;
    out_next_ ^= 1;
    ID3D12Resource *target = outputs_[k].r12.Get();
    if (out_state_[k] != D3D12_RESOURCE_STATE_COMMON) {
        d3d12::barrier(gpu.list(), target, out_state_[k], D3D12_RESOURCE_STATE_COMMON);
        out_state_[k] = D3D12_RESOURCE_STATE_COMMON;
    }
    gpu.submit();  // everything the island reads or overwrites is in the queue before the hand-over
    const UINT64 go = island_.hand_over(gpu.direct_queue());
    island_.island_wait(go);
    fg::DrawOptions o;
    o.method = fg::Method::motion;
    o.t = t;
    o.index = index;
    o.multiplier = multiplier;
    o.same_pair = index > 1;
    ++generated_;
    if (generated_ - last_nvidia_ > kNvidiaQuiet) nvidia_ran_ = false;
    bool drawn = false;
    vfg_drew_ = false;
    if (use_vfg()) {
        std::string error;
        const double before = now_seconds();
        if (vfg_->draw(island_.context(), views_[newest_ ^ 1].Get(), views_[newest_].Get(), targets_[k].Get(), o, error)) {
            drawn = vfg_drew_ = nvidia_ran_ = true;
            last_nvidia_ = generated_;
            // For pacing.h and nvidia_quality = auto: the call returns when the filter is done. Never
            // logged or reported (NVIDIA's licence).
            const double after = now_seconds();
            if (vfg_time_n_ < 8) vfg_times_[vfg_time_n_++] = after - before;
            if (index <= 1)
                vfg_busy_ = capture_time_ > 0 ? std::max(0.0, after - capture_time_) : after - before;
            else if (vfg_busy_ >= 0)
                vfg_busy_ += after - before;
        } else {
            // The target is as it was: fg_interp draws this one and the ones after. The filter is
            // not made again at this size; another size, model or method tries it again (use_vfg).
            vfg_->release();
            vfg_failed_ = true;
            vfg_failed_w_ = w_;
            vfg_failed_h_ = h_;
            vfg_why_ = error;
            log(L"native: NVIDIA Video Frame Generation failed ({}); Glasir's own frame generation from here on",
                widen(error));
        }
    }
    if (!drawn) {
        island_.time_begin();
        interp_->draw(island_.context(), views_[newest_ ^ 1].Get(), views_[newest_].Get(), targets_[k].Get(), o);
        island_.time_end();
    }
    const UINT64 done = island_.island_done();
    gpu.wait(island_.from_fence(), done);
    d3d12::barrier(gpu.list(), target, D3D12_RESOURCE_STATE_COMMON, kReadState);
    out_state_[k] = kReadState;
    out.resource = target;
    out.width = w_;
    out.height = h_;
    out.format = format_;
    out.encoding = encoding_;
    out.shared = outputs_[k].handle;
    return true;
}

}  // namespace glasir::native
