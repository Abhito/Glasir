// SPDX-License-Identifier: MIT
#include "renderer.h"

#include <avrt.h>

#include <algorithm>
#include <cmath>
#include <format>

#include "log.h"
#include "native_util.h"

namespace glasir::native {

// ---------------------------------------------------------------- overlay

OverlayFrame::~OverlayFrame() {
    for (ImDrawList *l : lists_) IM_DELETE(l);
}

void OverlayFrame::copy(int pass, const ImDrawData *src) {
    if (!src || pass < 0 || pass > 1) return;
    ImDrawData &d = data_[pass];
    d.Clear();
    d.Valid = src->Valid;
    d.TotalIdxCount = src->TotalIdxCount;
    d.TotalVtxCount = src->TotalVtxCount;
    d.DisplayPos = src->DisplayPos;
    d.DisplaySize = src->DisplaySize;
    d.FramebufferScale = src->FramebufferScale;
    d.OwnerViewport = src->OwnerViewport;
    d.Textures = src->Textures;  // Dear ImGui's own list: read under its lock
    for (ImDrawList *l : src->CmdLists) {
        ImDrawList *c = l->CloneOutput();
        lists_.push_back(c);
        d.CmdLists.push_back(c);
    }
    d.CmdListsCount = d.CmdLists.Size;
    has_[pass] = true;
}

// ---------------------------------------------------------------- the window's thread

Renderer::Renderer(Presenter &presenter, const FrameLayout &layout, bool test_stage)
    : presenter_(presenter), layout_(layout), test_stage_(test_stage) {}

void Renderer::start(const RenderSettings &s, std::mutex &imgui_m) {
    imgui_m_ = &imgui_m;
    {
        std::lock_guard<std::mutex> lock(m_);
        wanted_ = s;
        settings_changed_ = true;
    }
    wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer_) timer_ = CreateWaitableTimerW(nullptr, FALSE, nullptr);

    std::string why;
    scaler_ok_ = scaler_.init(presenter_.device(), why);
    if (!scaler_ok_) log(L"native: the scaling could not start ({}): the picture is scaled bilinearly", widen(why));
    if (test_stage_) {
        test_ok_ = test_.init(presenter_.device(), why);
        log(L"native: the test stage is on (GLASIR_NATIVE_TEST_STAGE): {}", test_ok_ ? L"an enhancer that marks the picture" : widen(why));
    }
    enhancer_ = test_ok_ ? static_cast<IEnhancer *>(&test_) : &passthrough_;
    stop_ = false;
    thread_ = std::thread([this] { run(); });
}

void Renderer::stop() {
    if (!thread_.joinable()) return;
    stop_ = true;
    wake();
    thread_.join();
    if (presenter_.drawn()) presenter_.present();
    presenter_.wait_idle();
    scaler_.release();
    test_.release();
    framegen_.release();
    if (wake_) CloseHandle(wake_);
    if (timer_) CloseHandle(timer_);
    wake_ = timer_ = nullptr;
}

void Renderer::update(const RenderSettings &s) {
    {
        std::lock_guard<std::mutex> lock(m_);
        wanted_ = s;
        settings_changed_ = true;
    }
    wake();
}

void Renderer::resize(UINT w, UINT h) {
    {
        std::lock_guard<std::mutex> lock(m_);
        resize_w_ = w;
        resize_h_ = h;
        resize_asked_ = true;
    }
    wake();
}

bool Renderer::take_screenshot(Readback &out, std::string &error) {
    std::lock_guard<std::mutex> lock(m_);
    if (!shot_done_) return false;
    shot_done_ = false;
    error = shot_error_;
    shot_error_.clear();
    if (shot_) out = std::move(*shot_);
    shot_.reset();
    return true;
}

RenderStatus Renderer::status() {
    std::lock_guard<std::mutex> lock(m_);
    return status_;
}

// ---------------------------------------------------------------- the render thread

RECT Renderer::picture_rect() const {
    return fit_picture(presenter_.width(), presenter_.height(), layout_.width, layout_.height);
}

void Renderer::apply_settings(double now) {
    RenderSettings w;
    bool changed = false, resized = false;
    UINT rw = 0, rh = 0;
    {
        std::lock_guard<std::mutex> lock(m_);
        if (!settings_changed_ && !resize_asked_) return;
        changed = settings_changed_;
        resized = resize_asked_;
        settings_changed_ = resize_asked_ = false;
        if (changed) w = wanted_;
        rw = resize_w_;
        rh = resize_h_;
    }
    (void)now;
    auto release_stages = [&] {
        // Everything made for the old sizes or encoding goes; the GPU first lets go of it.
        if (presenter_.drawn()) presenter_.present();
        presenter_.wait_idle();
        scaler_.release();
        test_.release();
        framegen_.release();
        schedule_.active = false;
        rerun_ = true;
    };
    if (resized && rw > 0 && rh > 0) {
        const RECT before = picture_rect();
        presenter_.resize(rw, rh);
        const RECT after = picture_rect();
        if (after.right - after.left != before.right - before.left ||
            after.bottom - after.top != before.bottom - before.top)
            release_stages();
        redraw_ = true;
    }
    if (!changed) return;
    const RenderSettings old = s_;
    const bool first = output_check_ == ~0ull;
    s_ = std::move(w);
    if (s_.overlay_generation != old.overlay_generation || first) redraw_ = true;
    const bool encoding = first || s_.source_hdr != old.source_hdr || s_.full_range != old.full_range;
    if (encoding || s_.output_check != output_check_ || s_.peak_nits != old.peak_nits) {
        const bool was = presenter_.output_hdr();
        const bool out = presenter_.set_output(s_.source_hdr, s_.peak_nits);
        if (first || out != was || s_.source_hdr != old.source_hdr)
            log(L"native: swap chain {} ({}){}", out ? L"HDR10" : L"SDR", presenter_.color_space_name(),
                s_.source_hdr && !out ? L": HDR is tone-mapped, Windows HDR is off on this display" : L"");
        output_check_ = s_.output_check;
        redraw_ = true;
    }
    if (encoding && !first) release_stages();  // SDR <-> HDR: the stages start again in the new encoding
    if (first || !(s_.scaler == old.scaler) || s_.enhance_first != old.enhance_first) {
        scaler_.configure(s_.scaler);
        rerun_ = true;
        framegen_.forget();
        if (!first)
            log(L"native: scaling {}, Supersample {}, Sharpen {}; order {}", widen(scaler_.name()),
                s_.scaler.target_lines > 0 ? std::to_wstring(s_.scaler.target_lines) : std::wstring(L"off"),
                s_.scaler.sharpen, widen(stage_order_name(s_.enhance_first)));
    }
    if (s_.framegen && !fg_tried_) {
        fg_tried_ = true;
        std::string why;
        fg_ok_ = framegen_.init(presenter_.device(), why);
        if (!fg_ok_) log(L"native: frame generation cannot run here ({})", widen(why));
    }
    if (s_.framegen != old.framegen || first) {
        schedule_.active = false;
        governor_.reset();
        if (!first) log(L"native: frame generation {}", s_.framegen ? L"on" : L"off");
    }
    framegen_.set_enabled(s_.framegen && fg_ok_);
    if (s_.multiplier != old.multiplier) governor_.reset();
    framegen_.set_multiplier(s_.multiplier);
    if (first || s_.framegen_fast != old.framegen_fast) framegen_.set_fast(s_.framegen_fast);
}

void Renderer::periodic(double now) {
    if (now - last_periodic_ >= 0.5) {
        last_periodic_ = now;
        if (nv_ok_) {
            NvLowLatency::Status st;
            const int g = nv_.status(presenter_.device(), st) ? (st.vrr ? 1 : 0) : -1;
            if (g != gsync_ && g >= 0) log(L"native: G-SYNC {} for the window", g ? L"on" : L"off");
            gsync_ = g;
        }
        presenter_.set_vrr(gsync_ == 1);
    }
    if (now - last_refresh_ >= 2.0) {
        last_refresh_ = now;
        refresh_hz_ = presenter_.refresh_hz();
    }
    double g = 0;
    while (framegen_.take_gen_time(g)) governor_.add_gen_time(g);
    Readback rb;
    if (presenter_.take_readback(rb)) {
        std::lock_guard<std::mutex> lock(m_);
        shot_ = std::move(rb);
        shot_error_.clear();
        shot_done_ = true;
        screenshot_pending_ = false;
    } else if (screenshot_pending_ && !presenter_.readback_busy()) {
        // Recorded, never run (a list that could not be closed).
        std::lock_guard<std::mutex> lock(m_);
        shot_error_ = "the picture could not be read back";
        shot_done_ = true;
        screenshot_pending_ = false;
    }
    if (now - fps_since_ >= 1.0) {
        if (fps_since_ > 0) {
            real_fps_ = fps_new_ / (now - fps_since_);
            shown_fps_ = (presenter_.presented() - shown_before_) / (now - fps_since_);
        }
        fps_new_ = 0;
        shown_before_ = presenter_.presented();
        fps_since_ = now;
    }
}

void Renderer::publish(double now) {
    if (now - last_publish_ < 0.05) return;
    last_publish_ = now;
    RenderStatus st;
    st.new_frames = frame_index_;
    st.keepalives = keepalives_;
    st.presented = presenter_.presented();
    st.generated = generated_;
    st.stage_runs = runs_;
    st.real_fps = real_fps_;
    st.shown_fps = shown_fps_;
    st.output_hdr = presenter_.output_hdr();
    st.colorspace = narrow(presenter_.color_space_name());
    st.swap_chains = presenter_.swap_chains_created();
    st.width = presenter_.width();
    st.height = presenter_.height();
    st.picture = picture_rect();
    st.gsync = gsync_;
    st.tearing_now = presenter_.presents_tearing();
    st.refresh_hz = refresh_hz_;
    st.upscaler = scaler_ok_ ? scaler_.name() : "bilinear";
    st.scaling_way = scaler_.way();
    st.order = stage_order_name(s_.enhance_first);
    if (!s_.framegen) {
        st.framegen = "off";
    } else if (!fg_ok_) {
        st.framegen = "unavailable";
        st.framegen_why = framegen_.failure();
    } else {
        using Why = FrameGenGovernor::Why;
        st.framegen = m_now_ > 1 ? "on" : why_ == Why::None ? "on" : "paused";
        st.framegen_now = m_now_;
        switch (why_) {
        case Why::Rate: st.framegen_why = "waiting for the source's frame rate"; break;
        case Why::Display:
            st.framegen_why = std::format("the display shows at most {:.0f} frames a second", refresh_hz_);
            break;
        case Why::Gpu: st.framegen_why = "the GPU cannot keep up"; break;
        case Why::None: break;
        }
    }
    st.test_runs = test_.runs();
    st.test_w = test_.input_width();
    st.test_h = test_.input_height();
    st.dropped_uploads = presenter_.dropped_uploads();
    if (present_times_.size() >= 3 && now - present_times_.back() < 0.5) {
        const size_t n = present_times_.size() - 1;
        double sum = 0, sq = 0, longest = 0;
        for (size_t i = 0; i < n; ++i) {
            const double d = (present_times_[i + 1] - present_times_[i]) * 1000.0;
            sum += d;
            sq += d * d;
            longest = std::max(longest, d);
        }
        st.interval_mean = sum / double(n);
        st.interval_sd = std::sqrt(std::max(0.0, sq / double(n) - st.interval_mean * st.interval_mean));
        st.interval_max = longest;
    }
    st.device_lost = device_lost_;
    st.present_error = present_error_;
    std::lock_guard<std::mutex> lock(m_);
    status_ = std::move(st);
}

// Converts the newest upload and runs the stages in their order; keeps the result.
bool Renderer::process(Presenter::Upload &upload) {
    const FrameDesc source = presenter_.convert({s_.source_hdr, s_.full_range}, upload);
    if (!source) return false;
    const bool fresh = upload.taken && upload.is_new_frame;
    if (fresh) {
        ++frame_index_;
        ++fps_new_;
    } else if (upload.taken) {
        ++keepalives_;
    }
    const RECT rect = picture_rect();
    StageFrame f;
    f.gpu = &presenter_;
    f.input = source;
    f.out_width = UINT(rect.right - rect.left);
    f.out_height = UINT(rect.bottom - rect.top);
    f.frame = frame_index_;
    f.is_new_frame = fresh;
    f.capture_time = upload.stamp ? qpc_seconds(upload.stamp) : now_seconds();
    for (const StageKind kind : stage_order(s_.enhance_first)) {
        IStage *stage = kind == StageKind::Upscale ? (scaler_ok_ ? static_cast<IStage *>(&scaler_) : nullptr)
                                                   : static_cast<IStage *>(enhancer_);
        if (stage && stage->active()) f.input = stage->record(f);
    }
    // Frame generation keeps new pictures; a picture made again for a
    // setting starts its pairs again; a keepalive is not one of them.
    if (framegen_.active()) {
        if (!upload.taken) framegen_.forget();
        if (fresh || !upload.taken) framegen_.record(f);
    }
    ++runs_;
    picture_ = f.input;
    return true;
}

bool Renderer::draw(const FrameDesc &picture) {
    if (s_.overlay && s_.overlay_generation != overlay_drawn_) {
        presenter_.render_overlay(s_.overlay->data(0), s_.overlay->data(1), *imgui_m_);
        overlay_drawn_ = s_.overlay_generation;
    }
    presenter_.wait_swap_chain(100);
    Presenter::Draw d;
    d.picture = picture;
    d.rect = picture_rect();
    d.paper_white = s_.paper_white;
    d.overlay = s_.overlay && s_.overlay->data(0);
    d.hud = s_.overlay && s_.overlay->data(1);
    if (d.hud) d.hud_rect = s_.overlay->hud_rect;
    if (screenshot_asked_.exchange(false)) {
        if (picture && !presenter_.readback_busy()) {
            d.screenshot = true;
            screenshot_pending_ = true;
        } else {
            std::lock_guard<std::mutex> lock(m_);
            shot_error_ = picture ? "still saving the last one" : "nothing is shown yet";
            shot_done_ = true;
        }
    }
    redraw_ = false;
    return presenter_.draw(d);
}

void Renderer::present_now() {
    const HRESULT hr = presenter_.present();
    if (SUCCEEDED(hr)) {
        const double now = now_seconds();
        present_times_.push_back(now);
        const auto old = std::find_if(present_times_.begin(), present_times_.end(), [&](double t) { return t >= now - 1.0; });
        present_times_.erase(present_times_.begin(), old);
        return;
    }
    const std::string text = narrow(hresult_text(hr));
    if (text != present_error_) log(L"native: present failed ({})", widen(text));
    present_error_ = text;
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        log(L"native: the GPU was lost (removed {}): closing", hresult_text(presenter_.device()->GetDeviceRemovedReason()));
        device_lost_ = true;
    }
}

void Renderer::start_schedule(double now, double interval, int m) {
    // The frames in between need the GPU's time before the first can go
    // out: the real frame keeps its place one step after the last of them.
    schedule_.active = true;
    schedule_.start = now + governor_.gen_time();
    schedule_.interval = interval;
    schedule_.m = m;
    schedule_.next = 0;
}

bool Renderer::prepare_next(double now) {
    const int k = schedule_.next++;
    if (schedule_.next >= schedule_.m) schedule_.active = false;
    const double due = sub_frame_time(schedule_.start, schedule_.interval, schedule_.m, k);
    if (k < schedule_.m - 1) {
        FrameDesc between;
        if (!framegen_.generate(presenter_, sub_frame_phase(k, schedule_.m), k + 1, schedule_.m, between)) {
            schedule_.active = false;
            prepared_due_ = now;
            return draw(picture_);
        }
        ++generated_;
        prepared_due_ = k == 0 ? now : due;  // the first goes out at once: it is on screen once the GPU has made it
        return draw(between);
    }
    prepared_due_ = due;
    return draw(picture_);
}

// Waits until t (seconds; the timer, then a short spin), or until a new frame
// or a word from the window's thread. idle: no time to wait for (100 ms at most).
void Renderer::wait_until(double t, bool idle) {
    HANDLE handles[3] = {presenter_.frame_event(), wake_, timer_};
    if (idle) {
        WaitForMultipleObjects(2, handles, FALSE, 100);
        return;
    }
    double left = t - now_seconds();
    if (left > 0.0015) {
        LARGE_INTEGER due;
        due.QuadPart = -LONGLONG((left - 0.001) * 1e7);  // relative, 100 ns units
        SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE);
        const DWORD w = WaitForMultipleObjects(3, handles, FALSE, DWORD(left * 1000) + 5);
        if (w == WAIT_OBJECT_0 || w == WAIT_OBJECT_0 + 1) {
            CancelWaitableTimer(timer_);
            if (w == WAIT_OBJECT_0) SetEvent(handles[0]);  // seen again at the top of the loop
            return;
        }
    }
    while (now_seconds() < t) YieldProcessor();
}

void Renderer::run() {
    SetThreadDescription(GetCurrentThread(), L"Glasir render");
    DWORD task = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Games", &task);
    nv_ok_ = nv_.load();
    while (!stop_) {
        double now = now_seconds();
        apply_settings(now);
        periodic(now);
        publish(now);
        if (device_lost_) {
            WaitForSingleObject(wake_, 100);
            continue;
        }

        // A keepalive (dedup's repeat of a still picture) is the picture
        // already kept: nothing runs again, nothing is drawn for it.
        Presenter::Upload skipped;
        if (!rerun_ && picture_ && presenter_.skip_keepalive(skipped)) ++keepalives_;

        // A drawn frame goes out at its time; a new frame from the source
        // ends a schedule early (the frame drawn goes out now).
        const bool pending = presenter_.frame_pending();
        if (presenter_.drawn()) {
            if (pending || rerun_) {
                schedule_.active = false;
                present_now();
            } else if (now >= prepared_due_ - 0.0002) {
                present_now();
            } else {
                wait_until(prepared_due_, false);
                continue;
            }
            now = now_seconds();
        }

        if (pending || rerun_) {
            rerun_ = false;
            schedule_.active = false;
            Presenter::Upload upload;
            if (process(upload)) {
                const bool fresh = upload.taken && upload.is_new_frame;
                int m = 1;
                bool follows = false;
                if (fresh) {
                    follows = meter_.push(upload.stamp ? qpc_seconds(upload.stamp) : now);
                    if (framegen_.active())
                        m = governor_.choose(framegen_.multiplier(), meter_.interval(), refresh_hz_, now, why_);
                    m_now_ = m;
                }
                if (fresh && m > 1 && follows && framegen_.ready()) {
                    start_schedule(now, meter_.interval(), m);
                    prepare_next(now);
                } else {
                    prepared_due_ = now;
                    draw(picture_);
                }
            }
            continue;
        }
        if (schedule_.active) {
            prepare_next(now);
            continue;
        }
        if (redraw_ || screenshot_asked_) {
            prepared_due_ = now;
            draw(picture_);
            continue;
        }
        wait_until(0, true);
    }
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
}

}  // namespace glasir::native
