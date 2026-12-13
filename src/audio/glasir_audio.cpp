// SPDX-License-Identifier: MIT
// glasir_audio.dll: the capture card's sound, played by mpv's process with
// low latency. An mpv C plugin: mpv loads it from portable_config\scripts.
//
// It captures the card's audio endpoint and plays it on the default output
// device with WASAPI in shared mode, on its own thread, independently of the
// video. The output stream belongs to mpv's process, so apps that capture an
// app's sound (Discord, OBS) see Glasir. Volume and mute follow mpv's
// properties; boost and the audio delay come from glasir.ini and the keys.
//
// Based on native-audio/msc_audio.cpp of the WASAPI audio plugin by z-er
// (Josh S) for MPV-SW-Capture, https://github.com/z-er/MPV-SW-Capture,
// MIT licence, Copyright (c) 2026 TyRaS-SW. Modified for Glasir: audio delay,
// boost to 400 %, endpoint chosen by Glasir, capture period option, log file.
//
// Options (script-opts, set by Glasir.exe):
//   glasir_audio-device      endpoint ID or exact name; empty = no audio
//   glasir_audio-delay       ms the sound is held back (0-1000)
//   glasir_audio-auto_delay  1: add frame generation's pacing delay on top of delay
//   glasir_audio-boost       percent (100-400)
//   glasir_audio-period      minimum (lowest latency) or default (steadier)
//   glasir_audio-log         log file
//   glasir_audio-missing     1: the card's audio input was not found (shown)
// Script messages: glasir-audio-delay +N|-N|N, glasir-audio-auto-delay 1|0,
// glasir-audio-fg-delay N, glasir-audio-boost +N|-N|N, glasir-audio-restart.
//
// The WASAPI stream itself is audio_engine.h, shared with the native engine.

#define MPV_CPLUGIN_DYNAMIC_SYM  // mpv fills in its API when it loads the plugin
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <format>
#include <mutex>
#include <share.h>
#include <string>

#include <mpv/client.h>

#include "audio_core.h"
#include "audio_engine.h"

namespace {

using namespace glasir::audio;

// ---------------------------------------------------------------- log

std::mutex g_log_mutex;
FILE *g_log = nullptr;

void log(const std::string &text) {
    SYSTEMTIME t;
    GetLocalTime(&t);
    std::lock_guard<std::mutex> lock(g_log_mutex);
    if (!g_log) return;
    fprintf(g_log, "%02u:%02u:%02u.%03u %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, text.c_str());
    fflush(g_log);
}

std::wstring widen(const std::string &s) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(size_t(n > 0 ? n - 1 : 0), L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
    return w;
}

// ---------------------------------------------------------------- mpv side

std::string script_opt(mpv_handle *mpv, const char *key) {
    mpv_node node;
    std::string out;
    if (mpv_get_property(mpv, "script-opts", MPV_FORMAT_NODE, &node) < 0) return out;
    if (node.format == MPV_FORMAT_NODE_MAP)
        for (int i = 0; i < node.u.list->num; ++i)
            if (!strcmp(node.u.list->keys[i], key) && node.u.list->values[i].format == MPV_FORMAT_STRING)
                out = node.u.list->values[i].u.string;
    mpv_free_node_contents(&node);
    return out;
}

int to_int(const std::string &s, int fallback) {
    try {
        return s.empty() ? fallback : std::stoi(s);
    } catch (...) {
        return fallback;
    }
}

// "+10", "-10" or "40" applied to value.
int adjust(int value, const char *arg) {
    if (!arg || !*arg) return value;
    const int n = to_int(arg, 0);
    return (arg[0] == '+' || arg[0] == '-') ? value + n : n;
}

// A message over the picture: Glasir's overlay shows it (after DLSS 5 and
// frame generation), not mpv's OSD.
void show(mpv_handle *mpv, const std::string &text, int ms = 1500) {
    const std::string duration = std::to_string(ms);
    const char *cmd[] = {"script-message", "glasir-toast", text.c_str(), duration.c_str(), nullptr};
    mpv_command_async(mpv, 0, cmd);
}

void publish(mpv_handle *mpv, const char *key, const std::string &value) {
    mpv_set_property_string(mpv, key, value.c_str());
}

}  // namespace

extern "C" MPV_EXPORT int mpv_open_cplugin(mpv_handle *mpv) {
    const std::string log_path = script_opt(mpv, "glasir_audio-log");
    // Shared, so a bug report can read it while playing.
    if (!log_path.empty()) g_log = _wfsopen(widen(log_path).c_str(), L"w", _SH_DENYNO);
    const std::string device = script_opt(mpv, "glasir_audio-device");
    const bool minimum_period = script_opt(mpv, "glasir_audio-period") != "default";
    int delay = std::clamp(to_int(script_opt(mpv, "glasir_audio-delay"), 0), 0, kMaxDelayMs);
    bool auto_delay = script_opt(mpv, "glasir_audio-auto_delay") == "1";
    int fg_delay = 0;
    int boost = std::clamp(to_int(script_opt(mpv, "glasir_audio-boost"), 100), 100, 400);

    Engine engine([](const std::string &text) { log(text); });
    double volume = 100;
    bool muted = false;
    auto update_gain = [&] { engine.gain = output_gain(volume, boost, muted); };
    auto update_auto_delay = [&] {
        const int applied = auto_delay ? fg_delay : 0;
        engine.auto_delay_ms = applied;
        publish(mpv, "user-data/glasir/audio-auto-delay", auto_delay ? "1" : "0");
        publish(mpv, "user-data/glasir/audio-fg-delay", std::to_string(applied));
    };
    engine.delay_ms = delay;
    update_gain();
    ULONGLONG missing_notice = 0;  // when to say the card's audio input was not found
    publish(mpv, "user-data/glasir/audio-delay", std::to_string(delay));
    publish(mpv, "user-data/glasir/audio-boost", std::to_string(boost));
    update_auto_delay();
    if (device.empty()) {
        log("audio off (no device)");
        publish(mpv, "user-data/glasir/audio-status", "off");
        // Said a moment later: the overlay that shows it connects once
        // the picture is up.
        if (script_opt(mpv, "glasir_audio-missing") == "1") missing_notice = GetTickCount64() + 4000;
    } else {
        engine.start(device, minimum_period);
    }

    mpv_observe_property(mpv, 1, "volume", MPV_FORMAT_DOUBLE);
    mpv_observe_property(mpv, 2, "mute", MPV_FORMAT_FLAG);
    std::string last_status;
    ULONGLONG published = 0;
    for (;;) {
        mpv_event *event = mpv_wait_event(mpv, 0.25);
        if (event->event_id == MPV_EVENT_SHUTDOWN) break;
        if (missing_notice && GetTickCount64() >= missing_notice) {
            missing_notice = 0;
            show(mpv, "No sound: the capture card's audio input was not found. Set [audio] device in glasir.ini.",
                 8000);
        }
        if (event->event_id == MPV_EVENT_PROPERTY_CHANGE) {
            auto *property = static_cast<mpv_event_property *>(event->data);
            if (property->data) {
                if (event->reply_userdata == 1) volume = *static_cast<double *>(property->data);
                if (event->reply_userdata == 2) muted = *static_cast<int *>(property->data) != 0;
            }
            update_gain();
        }
        if (event->event_id == MPV_EVENT_CLIENT_MESSAGE) {
            auto *message = static_cast<mpv_event_client_message *>(event->data);
            const char *what = message->num_args > 0 ? message->args[0] : "";
            const char *arg = message->num_args > 1 ? message->args[1] : nullptr;
            // "quiet": from the in-game menu, which shows the value itself.
            const bool quiet = message->num_args > 2 && !strcmp(message->args[2], "quiet");
            if (!strcmp(what, "glasir-audio-delay")) {
                delay = std::clamp(adjust(delay, arg), 0, kMaxDelayMs);
                engine.delay_ms = delay;
                publish(mpv, "user-data/glasir/audio-delay", std::to_string(delay));
                if (!quiet) show(mpv, std::format("Audio delay: {} ms", delay));
                log(std::format("audio delay {} ms", delay));
            } else if (!strcmp(what, "glasir-audio-auto-delay")) {
                auto_delay = arg && (!strcmp(arg, "1") || !strcmp(arg, "on") || !strcmp(arg, "yes"));
                update_auto_delay();
                log(std::format("audio auto delay {}", auto_delay ? "on" : "off"));
            } else if (!strcmp(what, "glasir-audio-fg-delay")) {
                const int next = std::clamp(to_int(arg ? arg : "0", 0), 0, 100);
                if (next != fg_delay) {
                    fg_delay = next;
                    update_auto_delay();
                }
            } else if (!strcmp(what, "glasir-audio-boost")) {
                boost = std::clamp(adjust(boost, arg), 100, 400);
                update_gain();
                publish(mpv, "user-data/glasir/audio-boost", std::to_string(boost));
                if (!quiet) show(mpv, std::format("Audio boost: {}%", boost));
                log(std::format("audio boost {}%", boost));
            } else if (!strcmp(what, "glasir-audio-restart") && !device.empty()) {
                show(mpv, "Audio: restarting");
                engine.start(device, minimum_period);
            }
        }
        if (GetTickCount64() - published >= 500) {
            published = GetTickCount64();
            const std::string status = device.empty() ? "off" : engine.status();
            if (status != last_status) {
                publish(mpv, "user-data/glasir/audio-status", status);
                if (status.rfind("error:", 0) == 0) show(mpv, "Audio " + status, 8000);
                last_status = status;
            }
            publish(mpv, "user-data/glasir/audio-stats",
                    std::format("queue={:.1f}ms underruns={} dropped={} gain={:.3f}", engine.queue_ms.load(),
                                engine.underruns.load(), engine.dropped.load(), engine.gain.load()));
        }
    }
    engine.halt();
    log(std::format("audio closed: {} underruns, {} samples dropped", engine.underruns.load(), engine.dropped.load()));
    if (g_log) fclose(g_log);
    g_log = nullptr;
    return 0;
}
