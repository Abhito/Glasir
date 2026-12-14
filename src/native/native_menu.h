// SPDX-License-Identifier: MIT
// The native engine's in-game menu (Tab), toasts and corner HUD (F7), in
// Dear ImGui with the same look as the classic engine's
// (src/overlay/menu.cpp: src/common/ui_style.h and ui_widgets.h, the same
// cards, lines and wording). The classic menu talks to mpv and ReShade; this
// one shows the native engine's state and returns what was changed, which
// the engine applies and keeps in glasir.ini.
//
// What the native engine does not have (ArtCNN, Anime4K), and NVIDIA's parts
// where they cannot run, are in the menu, falling back, with a note saying so.
#pragma once
#include <windows.h>

#include <optional>
#include <string>

namespace glasir::native {

struct MenuModel {
    int video_w = 0, video_h = 0;  // the capture
    int place_w = 0, place_h = 0;  // its rectangle on the screen
    bool hdr = false;              // shown as HDR now
    int picture = 0;               // glasir.ini video.mode: 0 auto, 1 sdr, 2 hdr
    bool live = false;             // a 10-bit capture: Picture switches without starting again
    bool hdr_available = false;    // the card has an HDR mode
    bool windows_hdr_off = false;  // HDR is shown, and Windows HDR is off on this display
    bool output_hdr = false;       // the swap chain is HDR10
    double fps = 0;                // new frames a second from the source
    double shown_fps = 0;          // frames presented a second
    int gsync = -1;                // as the NVIDIA driver has it: 1 on, 0 off, -1 not known
    bool fullscreen = false, borderless = true;
    bool audio = false;            // the card's sound plays (or is starting)
    int volume = 100, boost = 100, delay = 0;
    bool mute = false;
    bool hud = false;
    // The picture's stages.
    int scaling = 0;               // glasir.ini video.scaling (native::Scaling): 0 mpv (Lanczos), 1 fsr, 2 vsr, 5 nvidia
    int scaling_quality = 1;       // NVIDIA SR's: 0 low .. 3 ultra
    bool nvidia_gpu = false;       // NVIDIA's parts are offered
    bool vsr_ok = false, sr_ok = false;  // RTX VSR, NVIDIA SR can run (once asked for)
    std::string vsr_why, sr_why;   // why not (words)
    int sharpen = 0;               // 0 off .. 3 high
    int scale_to = 0;              // Supersample's height, 0 off
    bool enhance_first = false;
    std::string scaling_way;       // what the scaling did to the last picture ("" nothing)
    bool dlss5 = false;            // switched on
    std::string dlss5_state;       // on, unavailable, off
    std::string dlss5_why;         // why unavailable (words)
    int dlss5_intensity = 100;     // %
    int dlss5_preset = 0;          // 0 default, 1 the other model
    int dlss5_white = 515;         // HDR10: the nits that become the model's white
    bool framegen = false;         // switched on
    bool framegen_available = true;
    std::string framegen_state;    // on, paused, unavailable, off
    std::string framegen_why;      // why paused or unavailable (words)
    int multiplier = 2, framegen_now = 1;
    bool framegen_nvidia = false;  // made by NVIDIA Video Frame Generation
    bool vfg_offered = false;      // it is downloaded, on an NVIDIA GPU
    std::string vfg_state;         // off, starting, on, unavailable
    std::string vfg_why;
    int nvidia_quality = 3;        // 0 low, 1 medium, 2 high, 3 auto
    int vfg_mode = 1;              // the model now (auto's pick)
    bool rtx_hdr = false;          // RTX HDR for SDR (the setting)
    bool rtx_now = false;          // an SDR signal goes through RTX Video HDR now
    std::string rtx_state, rtx_why;  // on, off, unavailable; why (words)
    bool reflex = false;           // NVIDIA Reflex is offered (the driver has it)
    int low_latency = 0;           // 0 off, 1 on, 2 boost
};

// What the user changed in the menu this frame.
struct MenuChanges {
    std::optional<int> volume, boost, delay;
    std::optional<bool> mute, hud;
    std::optional<int> show_as;  // 0 full screen, 1 borderless, 2 window
    std::optional<int> picture;  // 0 auto, 1 sdr, 2 hdr
    std::optional<int> scaling;  // native::Scaling
    std::optional<int> scaling_quality, nvidia_quality, low_latency;
    std::optional<bool> rtx_hdr, framegen_nvidia;
    std::optional<int> sharpen;
    std::optional<int> scale_to;  // 0 off, else a height
    std::optional<bool> enhance_first, framegen, dlss5;
    std::optional<int> dlss5_intensity, dlss5_preset, dlss5_white;
    std::optional<int> multiplier;
    bool close = false, quit = false;
};

// The theme, at this scale (1 at 1080 lines).
void apply_style(float scale);

// The menu's two top lines.
std::string picture_line(const MenuModel &m);
std::string status_line(const MenuModel &m);

// Draws the menu (between NewFrame and Render). opened: its first frame.
void draw_menu(const MenuModel &m, MenuChanges &changes, float scale, bool opened);

// A toast at the top of the picture; alpha fades it out.
void draw_toast(const std::string &text, float alpha, float scale);

// The corner HUD; returns its rectangle (for the dimmer HDR pass).
RECT draw_hud(const std::string &text, float scale, UINT width, UINT height);

}  // namespace glasir::native
