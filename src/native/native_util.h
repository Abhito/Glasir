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
    Dlss5,         // F6 (not in the native engine yet)
    FrameGen,      // F8 (not in the native engine yet)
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

}  // namespace glasir::native
