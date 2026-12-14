// SPDX-License-Identifier: MIT
// Frame generation's clock in the native engine, header only so the tests can
// check it without a GPU: how long the source's frames last, how many frames
// are shown for each (what the display and the GPU hold), and when each goes
// out.
//
// For each new frame from the source (frame n, the pair n-1, n kept), with m
// frames shown for each and the source's interval I:
//
//   frame in between 1 (t = 1/m)        goes out at start
//   frame in between k (t = k/m)        goes out at start + (k - 1) I/m
//   frame n itself                      goes out at start + (m - 1) I/m
//
// start is when frame n came, plus the GPU time of the picture's stages
// (scaling, DLSS 5: the frame in between needs their result) and of a frame
// in between (it is made before it can go out), so the frames keep even
// steps and the real frame its place one step after the last frame in
// between. Frame n is shown (m-1)/m of an interval late, plus the stages'
// time: what frame generation costs in latency, as in the classic engine's
// add-on.
#pragma once
#include <algorithm>
#include <cmath>

namespace glasir::native {

// The source's interval: the median of the last frames' (a frame that came
// after a pause does not count, and says the pair is broken).
class IntervalMeter {
public:
    static constexpr int kRecent = 15;
    static constexpr double kPause = 0.25;  // s: longer between two new frames is a pause (dedup on a still picture)

    void reset() {
        last_ = -1;
        count_ = 0;
        interval_ = 0;
    }
    // A new frame at t (seconds). False: it came after a pause (or is the
    // first): nothing to interpolate toward from the frame before.
    bool push(double t) {
        const double gap = last_ < 0 ? -1 : t - last_;
        last_ = t;
        if (gap <= 0 || gap > kPause) return false;
        recent_[count_ % kRecent] = gap;
        ++count_;
        const int n = std::min(count_, kRecent);
        double sorted[kRecent];
        std::copy(recent_, recent_ + n, sorted);
        std::nth_element(sorted, sorted + n / 2, sorted + n);
        interval_ = sorted[n / 2];
        // A frame much later than the source's rate (a dropped frame or a
        // hitch): its pair is two frames apart; interpolating it would show
        // the hitch slowed down. Shown as it comes.
        return gap <= 2.5 * interval_;
    }
    double interval() const { return count_ >= 2 ? interval_ : 0; }
    double last() const { return last_; }

private:
    double recent_[kRecent] = {};
    double last_ = -1;
    int count_ = 0;
    double interval_ = 0;
};

// The largest multiplier up to wanted whose frames a second (wanted /
// interval) the display shows: at most its refresh rate (2 % slack for a
// source a little faster than nominal). 1: none.
inline int display_fit(int wanted, double interval, double refresh_hz) {
    if (interval <= 0) return 1;
    if (refresh_hz <= 0) return std::max(1, wanted);  // not known: as asked
    for (int m = std::max(1, wanted); m > 1; --m)
        if (m / interval <= refresh_hz * 1.02) return m;
    return 1;
}

// Whether the GPU keeps up at m: each frame in between (gen_seconds) fits
// a step of the interval, and the stages run once for each frame from the
// source (stage_seconds) with the m - 1 frames in between fit the interval
// (budget: the share of it they may take).
inline bool gpu_fits(int m, double interval, double gen_seconds, double stage_seconds = 0, double budget = 0.8) {
    if (m <= 1) return true;
    if (gen_seconds > 0 && gen_seconds > budget * interval / m) return false;
    return stage_seconds + (m - 1) * std::max(0.0, gen_seconds) <= budget * interval;
}

// When the first frame in between of a new frame can go out: once the
// stages and that frame in between are made.
inline double schedule_start(double now, double stage_seconds, double gen_seconds) {
    return now + std::max(0.0, stage_seconds) + std::max(0.0, gen_seconds);
}

// When sub-frame k (0 .. m-1; m-1 is the real frame) goes out.
inline double sub_frame_time(double start, double interval, int m, int k) {
    return start + k * (interval / std::max(1, m));
}

// The phase of sub-frame k (0 .. m-2 are frames in between): (k+1)/m.
inline float sub_frame_phase(int k, int m) { return float(k + 1) / float(std::max(1, m)); }

// Chooses how many frames are shown for each of the source's, and says why
// when it is fewer than asked. The GPU's time for a frame in between is
// measured while frames are made; when it does not fit even 2x, frame
// generation pauses for a few seconds and then tries again.
class FrameGenGovernor {
public:
    static constexpr int kRecent = 9;
    static constexpr double kRetry = 5.0;  // s

    enum class Why { None, Rate, Display, Gpu };

    void reset() {
        count_ = 0;
        stage_count_ = 0;
        paused_until_ = -1;
    }
    void add_gen_time(double seconds) {
        if (seconds <= 0) return;
        recent_[count_ % kRecent] = seconds;
        ++count_;
    }
    double gen_time() const { return median(recent_, count_); }
    // The GPU time of the picture's stages for one frame from the source.
    void add_stage_time(double seconds) {
        if (seconds < 0) return;
        stage_recent_[stage_count_ % kRecent] = seconds;
        ++stage_count_;
    }
    double stage_time() const { return median(stage_recent_, stage_count_); }
    // The stages changed (DLSS 5 on or off, the order, the size): measured again.
    void forget_stage_time() { stage_count_ = 0; }
    // The generator changed (another of NVIDIA's models): its time is measured again.
    void forget_gen_time() { count_ = 0; }
    // lighter_first: the generator can take a lighter model of its own
    // (NVIDIA's, quality auto): where the GPU does not keep up, the rate the
    // display allows is kept and why says Gpu (the generator steps down), no
    // pause, as the add-on takes a smaller model before fewer frames; where
    // the display allowed fewer than wanted, why still says Display (that is
    // what holds the rate) and gpu_short says the generator steps down too.
    int choose(int wanted, double interval, double refresh_hz, double now, Why &why, bool lighter_first = false,
               bool *gpu_short = nullptr) {
        why = Why::None;
        if (gpu_short) *gpu_short = false;
        if (wanted <= 1) return 1;
        if (interval <= 0) {
            why = Why::Rate;
            return 1;
        }
        if (paused_until_ > now) {
            why = Why::Gpu;
            if (gpu_short) *gpu_short = true;
            return 1;
        }
        if (paused_until_ >= 0) {  // the pause is over: measure again
            paused_until_ = -1;
            count_ = 0;
        }
        int m = display_fit(wanted, interval, refresh_hz);
        if (m < wanted) why = Why::Display;
        if (m <= 1) return 1;
        const double g = gen_time(), st = stage_time();
        if (lighter_first && !gpu_fits(m, interval, g, st)) {
            if (gpu_short) *gpu_short = true;
            if (why == Why::None) why = Why::Gpu;
            return m;
        }
        while (m > 1 && !gpu_fits(m, interval, g, st)) {
            --m;
            why = Why::Gpu;
            if (gpu_short) *gpu_short = true;
        }
        if (m <= 1) paused_until_ = now + kRetry;
        return m;
    }

private:
    static double median(const double *values, int count) {
        const int n = std::min(count, kRecent);
        if (n < 3) return 0;
        double sorted[kRecent];
        std::copy(values, values + n, sorted);
        std::nth_element(sorted, sorted + n / 2, sorted + n);
        return sorted[n / 2];
    }
    double recent_[kRecent] = {};
    int count_ = 0;
    double stage_recent_[kRecent] = {};
    int stage_count_ = 0;
    double paused_until_ = -1;
};

}  // namespace glasir::native
