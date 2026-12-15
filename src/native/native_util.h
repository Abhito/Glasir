// SPDX-License-Identifier: MIT
// The native engine's small rules, header only so the tests can check them
// without a GPU: where the picture goes in the window, and what each key
// (the keyboard's, or mpv's name for one sent over IPC) does.
#pragma once
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <string_view>

namespace glasir::native {

// QPC ticks in seconds, and now.
inline double qpc_seconds(LONG64 ticks) {
    static const double freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return double(f.QuadPart);
    }();
    return double(ticks) / freq;
}
inline double now_seconds() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return qpc_seconds(t.QuadPart);
}

// The picture's rectangle in a client area: as large as fits with its own
// shape, centred; the rest is black bars.
inline RECT fit_picture(UINT client_w, UINT client_h, UINT picture_w, UINT picture_h) {
    if (!client_w || !client_h || !picture_w || !picture_h) return RECT{0, 0, LONG(client_w), LONG(client_h)};
    const double scale = std::min(double(client_w) / picture_w, double(client_h) / picture_h);
    const LONG w = std::clamp(LONG(std::lround(picture_w * scale)), 1L, LONG(client_w));
    const LONG h = std::clamp(LONG(std::lround(picture_h * scale)), 1L, LONG(client_h));
    const LONG x = (LONG(client_w) - w) / 2, y = (LONG(client_h) - h) / 2;
    return RECT{x, y, x + w, y + h};
}

// What the keys do while playing, as input.conf has them for mpv.
enum class Action {
    None,
    Fullscreen,    // f, a double-click
    Screenshot,    // s
    Quit,          // q, Esc (Esc closes the menu while it is open)
    VolumeUp,      // Up, the wheel
    VolumeDown,    // Down, the wheel
    Mute,          // m
    BoostUp,       // Ctrl+Up
    BoostDown,     // Ctrl+Down
    DelayUp,       // ]
    DelayDown,     // [
    AudioRestart,  // Ctrl+r
    Menu,          // Tab
    Hud,           // F7
    Dlss5,         // F6
    FrameGen,      // F8
    BugReport,     // F9
};

inline Action action_for_key(UINT vk, bool ctrl) {
    switch (vk) {
    case 'F': return ctrl ? Action::None : Action::Fullscreen;
    case 'S': return ctrl ? Action::None : Action::Screenshot;
    case 'Q': return ctrl ? Action::None : Action::Quit;
    case VK_ESCAPE: return Action::Quit;
    case VK_UP: return ctrl ? Action::BoostUp : Action::VolumeUp;
    case VK_DOWN: return ctrl ? Action::BoostDown : Action::VolumeDown;
    case 'M': return ctrl ? Action::None : Action::Mute;
    case VK_OEM_6: return Action::DelayUp;    // ]
    case VK_OEM_4: return Action::DelayDown;  // [
    case 'R': return ctrl ? Action::AudioRestart : Action::None;
    case VK_TAB: return Action::Menu;
    case VK_F6: return Action::Dlss5;
    case VK_F7: return Action::Hud;
    case VK_F8: return Action::FrameGen;
    case VK_F9: return Action::BugReport;
    default: return Action::None;
    }
}

// mpv's names for keys (IPC "keypress KEY"), as the tools send them.
inline Action action_for_name(std::string_view key) {
    struct Name {
        std::string_view name;
        Action action;
    };
    static constexpr Name kNames[] = {
        {"f", Action::Fullscreen},     {"F", Action::Fullscreen},        {"MBTN_LEFT_DBL", Action::Fullscreen},
        {"s", Action::Screenshot},     {"S", Action::Screenshot},        {"q", Action::Quit},
        {"Q", Action::Quit},           {"ESC", Action::Quit},            {"UP", Action::VolumeUp},
        {"WHEEL_UP", Action::VolumeUp}, {"DOWN", Action::VolumeDown},    {"WHEEL_DOWN", Action::VolumeDown},
        {"m", Action::Mute},           {"M", Action::Mute},              {"Ctrl+UP", Action::BoostUp},
        {"Ctrl+DOWN", Action::BoostDown}, {"]", Action::DelayUp},        {"[", Action::DelayDown},
        {"Ctrl+r", Action::AudioRestart}, {"TAB", Action::Menu},         {"F6", Action::Dlss5},
        {"F7", Action::Hud},           {"F8", Action::FrameGen},         {"F9", Action::BugReport},
    };
    for (const Name &n : kNames)
        if (n.name == key) return n.action;
    return Action::None;
}

// "+10", "-10" or "40" applied to value (the audio plugin's script messages).
inline int adjust(int value, std::string_view arg) {
    if (arg.empty()) return value;
    const bool relative = arg.front() == '+' || arg.front() == '-';
    int n = 0;
    bool negative = false;
    size_t i = 0;
    if (relative) {
        negative = arg.front() == '-';
        i = 1;
    }
    bool any = false;
    for (; i < arg.size() && arg[i] >= '0' && arg[i] <= '9'; ++i) {
        n = n * 10 + (arg[i] - '0');
        any = true;
        if (n > 100000) break;
    }
    if (!any) return value;
    if (negative) n = -n;
    return relative ? value + n : n;
}

// What a 10-bit capture's frames are shown as (glasir.ini video.mode and
// video.rtx_hdr, as the classic engine has them): Automatic follows the
// signal; HDR shows HDR10 whatever the signal, except with "RTX HDR for SDR"
// on an NVIDIA GPU, where an SDR signal stays SDR frames and goes through
// RTX Video HDR on an HDR10 swap chain; SDR is SDR. signal: 1 HDR, 0 SDR,
// -1 not known yet (then as shown so far).
struct PictureChoice {
    bool frames_hdr = false;  // the frames are HDR10 (PQ)
    bool rtx_hdr = false;     // SDR frames through RTX Video HDR, shown in HDR10
};
inline PictureChoice choose_picture(int picture /* 0 auto, 1 sdr, 2 hdr */, bool live, int signal, bool shown_hdr,
                                    bool rtx_setting, bool nvidia) {
    PictureChoice c;
    if (!live) return c;
    const bool known_hdr = signal < 0 ? shown_hdr : signal == 1;
    if (picture == 0) {
        c.frames_hdr = known_hdr;
    } else if (picture == 2) {
        if (rtx_setting && nvidia) {
            c.frames_hdr = known_hdr;
            c.rtx_hdr = !known_hdr;
        } else {
            c.frames_hdr = true;
        }
    }
    return c;
}

// glasir.ini's names: video.low_latency (NVIDIA Reflex: 0 off, 1 on, 2 boost),
// framegen.nvidia_quality (0 low, 1 medium, 2 high, 3 auto), video.scaling_quality
// (0 low .. 3 ultra). Unknown names give -1.
inline const char *low_latency_word(int mode) { return mode >= 2 ? "boost" : mode == 1 ? "on" : "off"; }
inline int low_latency_from(std::string_view word) {
    if (word == "off" || word == "0") return 0;
    if (word == "on" || word == "1") return 1;
    if (word == "boost" || word == "2") return 2;
    return -1;
}
inline const char *nvidia_quality_word(int q) {
    static const char *const kNames[] = {"low", "medium", "high", "auto"};
    return kNames[std::clamp(q, 0, 3)];
}
inline int nvidia_quality_from(std::string_view word) {
    static const char *const kNames[] = {"low", "medium", "high", "auto"};
    for (int i = 0; i < 4; ++i)
        if (word == kNames[i]) return i;
    return -1;
}
// glasir.ini video.scaling (native::Scaling's order): mpv (Lanczos), fsr,
// vsr, cnn, anime4k, nvidia ("lanczos" is taken for mpv).
inline const char *scaling_word(int s) {
    static const char *const kNames[] = {"mpv", "fsr", "vsr", "cnn", "anime4k", "nvidia"};
    return kNames[std::clamp(s, 0, 5)];
}
inline int scaling_from(std::string_view word) {
    static const char *const kNames[] = {"mpv", "fsr", "vsr", "cnn", "anime4k", "nvidia"};
    if (word == "lanczos") return 0;
    for (int i = 0; i < 6; ++i)
        if (word == kNames[i]) return i;
    return -1;
}
// glasir.ini video.sharpen_method (native::SharpenMethod's order): rcas, nis,
// adaptive, luma, finesharp; from any case, or 0-4 (IPC).
inline const char *sharpen_method_word(int m) {
    static const char *const kNames[] = {"rcas", "nis", "adaptive", "luma", "finesharp"};
    return kNames[std::clamp(m, 0, 4)];
}
inline int sharpen_method_from(std::string_view word) {
    static const char *const kNames[] = {"rcas", "nis", "adaptive", "luma", "finesharp"};
    if (word.size() == 1 && word[0] >= '0' && word[0] <= '4') return word[0] - '0';
    for (int i = 0; i < 5; ++i) {
        const std::string_view name = kNames[i];
        bool same = name.size() == word.size();
        for (size_t j = 0; same && j < name.size(); ++j)
            same = (word[j] >= 'A' && word[j] <= 'Z' ? char(word[j] - 'A' + 'a') : word[j]) == name[j];
        if (same) return i;
    }
    return -1;
}
inline const char *scaling_quality_word(int q) {
    static const char *const kNames[] = {"low", "medium", "high", "ultra"};
    return kNames[std::clamp(q, 0, 3)];
}
inline int scaling_quality_from(std::string_view word) {
    static const char *const kNames[] = {"low", "medium", "high", "ultra"};
    for (int i = 0; i < 4; ++i)
        if (word == kNames[i]) return i;
    return -1;
}

}  // namespace glasir::native
