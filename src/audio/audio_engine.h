// SPDX-License-Identifier: MIT
// The capture card's sound, played with low latency: captures the card's
// audio endpoint and plays it on the default output device with WASAPI in
// shared mode, on a thread of its own, independently of the video.
//
// Shared by glasir_audio.dll (the classic engine: an mpv C plugin, so the
// sound belongs to mpv's process) and the native engine (src/native: the
// sound belongs to Glasir.exe). Whoever hosts it sets the gain, the delays,
// and where its log lines go.
//
// Based on native-audio/msc_audio.cpp of the WASAPI audio plugin by z-er
// (Josh S) for MPV-SW-Capture, https://github.com/z-er/MPV-SW-Capture,
// MIT licence, Copyright (c) 2026 TyRaS-SW. Modified for Glasir: audio delay,
// boost to 400 %, endpoint chosen by Glasir, capture period option, log file.
#pragma once
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace glasir::audio {

constexpr int kMaxDelayMs = 1000;

class Engine {
public:
    // log: where status changes and the stream's details go (any thread).
    explicit Engine(std::function<void(const std::string &)> log = {});
    ~Engine();
    Engine(const Engine &) = delete;
    Engine &operator=(const Engine &) = delete;

    // output_gain(volume, boost, muted) of audio_core.h.
    std::atomic<double> gain{1.0};
    // ms the sound is held back (0-1000).
    std::atomic<int> delay_ms{0};
    // Frame generation's nominal pacing delay, added on top of delay_ms and
    // slewed smoothly (AutoDelaySlew).
    std::atomic<int> auto_delay_ms{0};
    std::atomic<uint64_t> underruns{0}, dropped{0};
    std::atomic<double> queue_ms{0};

    // (Re)starts the stream from the capture endpoint device (an endpoint ID
    // or its exact name) to the default output. minimum_period: the
    // shortest shared-mode period the audio engine allows.
    void start(const std::string &device, bool minimum_period);
    // Stops the stream and waits for its thread.
    void halt();
    // "idle", "starting", "running", "stopped" or "error: ...".
    std::string status();

private:
    void set_status(std::string s);
    void run(const std::string &device, bool minimum_period);
    void log(const std::string &text);

    std::function<void(const std::string &)> log_;
    HANDLE stop_ = nullptr;  // manual reset
    std::thread thread_;
    std::mutex mutex_;
    std::string status_ = "idle";
};

}  // namespace glasir::audio
