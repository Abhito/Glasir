// SPDX-License-Identifier: MIT
// The menu's line to mpv (its IPC pipe), on a thread of its own: mpv's render
// thread, where the menu is drawn, never waits on the pipe. It follows the
// properties the menu shows and sends the commands the menu gives.
#pragma once
#include <windows.h>

#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace glasir::overlay {

struct MpvState {
    bool connected = false;
    double volume = -1;  // -1: not known yet
    bool mute = false;
    bool fullscreen = false;
    int boost = -1;       // the audio plugin's (user-data/glasir/audio-boost), -1: no plugin
    int delay = -1;       // ms, base manual delay (user-data/glasir/audio-delay)
    int auto_delay = -1;  // 1 on, 0 off, -1 unknown (user-data/glasir/audio-auto-delay)
    int fg_delay = 0;     // ms currently added for frame generation (user-data/glasir/audio-fg-delay)
    // Windows HDR on mpv's monitor (user-data/glasir/windows-hdr): on, off, unsupported, unknown.
    std::string windows_hdr;
    int width = 0, height = 0;  // the video's size
    std::string scaling;        // glasir_scaling.lua's mode (user-data/glasir/scaling): mpv, fsr, vsr, cnn, anime4k
    int target = -1;            // the height it scales to (user-data/glasir/target): 0 the screen; -1: not known
    int sharpen = -1;           // its Sharpen (user-data/glasir/sharpen): 0 off, 1 low, 2 medium, 3 high; -1: not known
    // The menu as the add-on last said it was (user-data/glasir/menu: open or
    // closed; "" if never said), once mpv has answered (menu_known): what an
    // add-on loaded anew goes by.
    std::string menu;
    bool menu_known = false;
    // glasir_scaling.lua has mpv draw the picture as large as it comes, for
    // the add-on to make it larger (user-data/glasir/sr: on or off).
    std::string sr;
    // What glasir_scaling.lua has in place to make the picture larger
    // (user-data/glasir/scaled): the size and the mode, "3840x2160 fsr"; "":
    // nothing of its own (mpv's scaler, the add-on, or no need).
    std::string scaled;
    // What the frames are shown as since Glasir last switched it while
    // playing (user-data/glasir/signal: hdr or sdr); "": as mpv started.
    std::string signal;
    // glasir_scaling.lua's RTX Video HDR (user-data/glasir/rtx-hdr): on (it
    // runs), off, or unavailable (asked for, and it could not start).
    std::string rtx_hdr;
    // osd-dimensions: the window's size and the black bars around the video
    // (margins left, top, right, bottom); w = 0 until known.
    struct Osd {
        int w = 0, h = 0, ml = 0, mt = 0, mr = 0, mb = 0;
    } osd;
};

// A short message to show over the picture (a toast): from a key mpv
// handled (volume, mute) or one sent with "script-message glasir-toast
// <text> [ms]". serial grows with each; 0: none yet.
struct Toast {
    std::string text;
    double seconds = 1.5;
    bool from_property = false;  // a value changed (also by the menu itself)
    unsigned serial = 0;
};

class MpvClient {
public:
    MpvClient() = default;
    MpvClient(const MpvClient &) = delete;
    MpvClient &operator=(const MpvClient &) = delete;
    ~MpvClient() { stop(); }

    void start(const std::wstring &pipe);
    void stop();
    bool connected() const { return connected_.load(std::memory_order_acquire); }
    MpvState state() const;
    // Queues {"command":[words...]}; sent in order.
    void command(const std::vector<std::string> &words);
    Toast toast() const;
    // How many times "script-message glasir-screenshot" (the s key) came.
    unsigned screenshot_requests() const;

private:
    void run();
    void on_line(const std::string &line);

    std::wstring pipe_;
    std::thread thread_;
    HANDLE wake_ = nullptr;  // a command is queued, or stop
    bool stopping_ = false;  // under m_
    mutable std::mutex m_;
    std::atomic<bool> connected_{false};
    MpvState state_;
    Toast toast_;
    unsigned screenshots_ = 0;
    bool seen_volume_ = false, seen_mute_ = false;  // since connecting: the first values are no change
    std::vector<std::string> queue_;  // JSON lines
};

// One JSON string, quoted and escaped.
std::string json_quote(const std::string &s);

}  // namespace glasir::overlay
