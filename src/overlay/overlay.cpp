// SPDX-License-Identifier: MIT
#include "overlay.h"

#include <windows.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <string>

#include <imgui.h>
#include <imgui_impl_dx11.h>

#include "compositor.h"
#include "ini_edit.h"
#include "menu.h"
#include "mpv_client.h"
#include "screenshot.h"

using Microsoft::WRL::ComPtr;

namespace glasir::overlay {
namespace {

constexpr UINT kOpenKey = VK_TAB;
constexpr UINT kHudKey = VK_F7;
constexpr float kPaperNits = 203.0f;     // BT.2408's reference white, for the menu in HDR
constexpr float kHudPaperNits = 110.0f;  // dimmer for a persistent corner HUD on OLED in HDR
constexpr double kToastFade = 0.25;      // seconds a toast takes to fade out

struct Overlay {
    Host host;
    ID3D11Device *device = nullptr;  // mpv's, not held: release() comes before it goes
    ComPtr<ID3D11DeviceContext> context;
    ImGuiContext *imgui = nullptr;
    bool backend = false;
    Compositor compositor;
    MpvClient mpv;
    bool failed = false;
    std::atomic<bool> open{false};
    // mpv's effect runtime at this ReShade frame, while the menu is open
    // (for draw_again, on the same thread before the next frame).
    reshade::api::effect_runtime *runtime = nullptr;
    Encoding encoding = Encoding::Sdr;
    std::atomic<reshade::api::color_space> color_space{reshade::api::color_space::unknown};
    LARGE_INTEGER last{};
    UINT style_height = 0;
    std::wstring settings_path;
    bool source_hdr = false;
    int picture = 1;        // glasir.ini's video.mode as mpv started: 0 auto, 1 sdr, 2 hdr
    bool picture_live = false;
    int rtx_hdr = -1;       // video.rtx_hdr as mpv started; -1: not offered (no NVIDIA RTX GPU)
    bool hdr_available = true;
    bool borderless = true;
    bool hud = false;
    bool hud_dirty = true;
    std::string hud_cached_text;
    UINT hud_cached_w = 0, hud_cached_h = 0;
    D3D11_RECT hud_rect{};
    double hud_checked = -100;
    int fg_delay_sent = -1;  // last glasir-audio-fg-delay sent to mpv (-1: resend on connect)
    // Frames the menu was drawn on since it opened: mpv's presents, and the
    // real frames frame generation presents itself.
    unsigned on_mpv = 0, on_real = 0;
    bool mpv_started = false;
    // Whether the menu was open before this add-on was loaded has been looked
    // at (on_reshade_present).
    bool reopen_checked = false;
    // The picture's place when the add-on scaled it itself (set_scaled_picture).
    bool scaled = false;
    D3D11_BOX scaled_box{};
    ScalerHost scaler;
    double closed_at = -100;  // when the menu last closed (its own changes still arrive then)
    // The toast showing (render thread), and toasts from this add-on.
    std::string toast_text;
    double toast_start = 0, toast_until = 0;
    unsigned mpv_toast_seen = 0;
    std::mutex local_m;
    std::string local_text;
    double local_seconds = 1.5;
    unsigned local_serial = 0, local_seen = 0;
    // Screenshots: the one being read back, and the requests seen.
    shot::Grabber shots;
    unsigned shots_seen = 0;
};

Overlay g;

double now_seconds() {
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    return double(now.QuadPart) / double(freq.QuadPart);
}

double seconds_since(LARGE_INTEGER &last) {
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    const double dt = last.QuadPart ? double(now.QuadPart - last.QuadPart) / double(freq.QuadPart) : 1.0 / 60.0;
    last = now;
    return dt > 0 ? dt : 1.0 / 60.0;
}

std::string windows_font(const char *file) {
    char dir[MAX_PATH] = {};
    GetWindowsDirectoryA(dir, MAX_PATH);
    const std::string path = std::string(dir) + "\\Fonts\\" + file;
    return GetFileAttributesA(path.c_str()) == INVALID_FILE_ATTRIBUTES ? std::string() : path;
}

bool init(ID3D11Device *device) {
    g.device = device;
    device->GetImmediateContext(&g.context);
    if (!g.compositor.init(device)) return false;
    IMGUI_CHECKVERSION();
    g.imgui = ImGui::CreateContext();
    ImGui::SetCurrentContext(g.imgui);
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;  // nothing written into mpv's folder
    io.LogFilename = nullptr;
#ifdef NDEBUG
    io.ConfigDebugHighlightIdConflicts = false;  // a developer's warning, not for players
#endif
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    // Segoe UI, which every Windows has (not shipped with Glasir).
    const std::string font = windows_font("segoeui.ttf");
    if (font.empty() || !io.Fonts->AddFontFromFileTTF(font.c_str())) io.Fonts->AddFontDefault();
    const std::string bold = windows_font("seguisb.ttf");
    if (!bold.empty()) io.Fonts->AddFontFromFileTTF(bold.c_str());
    g.backend = ImGui_ImplDX11_Init(device, g.context.Get());
    if (!g.backend) return false;

    wchar_t path[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"GLASIR_SETTINGS", path, MAX_PATH) > 0) g.settings_path = path;
    wchar_t mode[8] = {};
    g.source_hdr = GetEnvironmentVariableW(L"GLASIR_VIDEO_MODE", mode, 8) > 0 && _wcsicmp(mode, L"hdr") == 0;
    wchar_t picture[8] = {};
    if (GetEnvironmentVariableW(L"GLASIR_PICTURE", picture, 8) > 0)
        g.picture = _wcsicmp(picture, L"auto") == 0 ? 0 : _wcsicmp(picture, L"hdr") == 0 ? 2 : 1;
    else
        g.picture = g.source_hdr ? 2 : 1;
    wchar_t live[4] = {};
    g.picture_live = GetEnvironmentVariableW(L"GLASIR_PICTURE_LIVE", live, 4) > 0 && wcscmp(live, L"1") == 0;
    wchar_t rtx_hdr[8] = {};
    if (GetEnvironmentVariableW(L"GLASIR_RTX_HDR", rtx_hdr, 8) > 0 && _wcsicmp(rtx_hdr, L"none") != 0)
        g.rtx_hdr = _wcsicmp(rtx_hdr, L"on") == 0 ? 1 : 0;
    // Unset (mpv started some other way): offered, as before.
    wchar_t hdr_available[4] = {};
    g.hdr_available = GetEnvironmentVariableW(L"GLASIR_HDR_AVAILABLE", hdr_available, 4) == 0 ||
                      wcscmp(hdr_available, L"0") != 0;
    wchar_t window_mode[16] = {};
    g.borderless = GetEnvironmentVariableW(L"GLASIR_WINDOW_MODE", window_mode, 16) == 0 ||
                   _wcsicmp(window_mode, L"windowed") != 0;
    wchar_t hud[4] = {};
    g.hud = GetEnvironmentVariableW(L"GLASIR_HUD", hud, 4) > 0 && wcscmp(hud, L"1") == 0;
    g.hud_dirty = true;
    g.fg_delay_sent = -1;
    reshade::log::message(reshade::log::level::info, "Glasir menu: ready");
    return true;
}

Encoding encoding_of(reshade::api::color_space cs) {
    switch (cs) {
    case reshade::api::color_space::hdr10_st2084: return Encoding::Pq;
    case reshade::api::color_space::extended_srgb_linear: return Encoding::ScRgb;
    default: return Encoding::Sdr;
    }
}

// Keys and the mouse, from ReShade's input (it sees them even while it keeps
// them from mpv).
void feed_input(reshade::api::effect_runtime *runtime, UINT width, UINT height, bool take_wheel) {
    ImGuiIO &io = ImGui::GetIO();
    static const std::pair<UINT, ImGuiKey> keys[] = {
        {VK_UP, ImGuiKey_UpArrow},     {VK_DOWN, ImGuiKey_DownArrow}, {VK_LEFT, ImGuiKey_LeftArrow},
        {VK_RIGHT, ImGuiKey_RightArrow}, {VK_RETURN, ImGuiKey_Enter}, {VK_SPACE, ImGuiKey_Space},
        {VK_HOME, ImGuiKey_Home},      {VK_END, ImGuiKey_End},
    };
    for (const auto &[vk, key] : keys) io.AddKeyEvent(key, runtime->is_key_down(vk));

    uint32_t x = 0, y = 0;
    int16_t wheel = 0;
    // In the window's client area (ReShade converts it, whatever its comment
    // says), scaled in case the back buffer is not the window's size.
    runtime->get_mouse_cursor_position(&x, &y, &wheel);
    RECT client{};
    const HWND hwnd = static_cast<HWND>(runtime->get_hwnd());
    if (hwnd && GetClientRect(hwnd, &client) && client.right > 0 && client.bottom > 0)
        io.AddMousePosEvent(float(x) * width / client.right, float(y) * height / client.bottom);
    else
        io.AddMousePosEvent(float(x), float(y));
    for (int b = 0; b < 3; ++b) io.AddMouseButtonEvent(b == 0 ? 0 : b == 2 ? 1 : 2, runtime->is_mouse_button_down(b));
    if (wheel && take_wheel) io.AddMouseWheelEvent(0, std::abs(wheel) >= WHEEL_DELTA ? float(wheel) / WHEEL_DELTA : float(wheel));
}

void set_open(bool open) {
    if (open == g.open) return;
    g.open = open;
    if (open) {
        reshade::log::message(reshade::log::level::info, "Glasir menu: open");
    } else {
        char text[128];
        snprintf(text, sizeof(text), "Glasir menu: closed; it was drawn on %u frames mpv presented, %u real frames",
                 g.on_mpv, g.on_real);
        reshade::log::message(reshade::log::level::info, text);
    }
    g.on_mpv = g.on_real = 0;
    if (!open) g.closed_at = now_seconds();
    // mpv hides the cursor when the mouse rests; the menu needs it.
    g.mpv.command({"set", "cursor-autohide", open ? "no" : "100"});  // Glasir starts mpv with 100
    g.mpv.command({"set", "user-data/glasir/menu", open ? "open" : "closed"});  // for an add-on loaded anew
    if (open) g.last.QuadPart = 0;
}

MenuFrame make_frame(reshade::api::effect_runtime *runtime, float scale) {
    MenuFrame frame;
    frame.runtime = runtime;
    frame.host = &g.host;
    frame.mpv = &g.mpv;
    frame.encoding = g.encoding;
    frame.settings_path = g.settings_path;
    frame.source_hdr = g.source_hdr;
    frame.picture = g.picture;
    frame.picture_live = g.picture_live;
    frame.rtx_hdr = g.rtx_hdr;
    frame.hdr_available = g.hdr_available;
    frame.borderless = g.borderless;
    frame.hud = &g.hud;
    frame.scale = scale;
    return frame;
}

// Builds the menu/toast/HUD for now and draws it on back_buffer. wheel: take
// the mouse wheel (once per ReShade frame: it is the movement since ReShade's
// last).
void build_and_draw(ID3D11DeviceContext *context, ID3D11Texture2D *back_buffer, bool wheel) {
    reshade::api::effect_runtime *runtime = g.runtime;
    D3D11_TEXTURE2D_DESC bb{};
    back_buffer->GetDesc(&bb);
    g.encoding = encoding_of(g.color_space.load());
    const float scale = std::max(0.5f, bb.Height / 1080.0f);
    const double now = now_seconds();
    const bool toast_on = now < g.toast_until;
    const bool hud_only = !g.open && !toast_on && g.hud;

    if (hud_only) {
        const bool have_cache = !g.hud_dirty && bb.Width == g.hud_cached_w && bb.Height == g.hud_cached_h &&
                                g.hud_rect.right > g.hud_rect.left && g.hud_rect.bottom > g.hud_rect.top;
        // Reuse the cached texture without locking mpv state or building ImGui
        // between 0.25 s checks (including every draw_again present).
        if (have_cache && now - g.hud_checked < 0.25) {
            StateBackup backup(context);
            g.compositor.composite(context, back_buffer, g.encoding, kHudPaperNits, &g.hud_rect);
            return;
        }
        g.hud_checked = now;
        const MenuFrame frame = make_frame(runtime, scale);
        const std::string text = hud_text(frame, g.mpv.state());
        if (text.empty()) {
            g.hud_dirty = true;
            return;
        }
        if (have_cache && text == g.hud_cached_text) {
            StateBackup backup(context);
            g.compositor.composite(context, back_buffer, g.encoding, kHudPaperNits, &g.hud_rect);
            return;
        }
        g.last.QuadPart = 0;  // avoid a multi-second DeltaTime after reusing the cache
        ImGui::SetCurrentContext(g.imgui);
        ImGuiIO &io = ImGui::GetIO();
        io.DisplaySize = ImVec2(float(bb.Width), float(bb.Height));
        io.DeltaTime = float(seconds_since(g.last));
        if (bb.Height != g.style_height) {
            apply_style(scale);
            g.style_height = bb.Height;
        }
        ImGui_ImplDX11_NewFrame();
        ImGui::NewFrame();
        g.hud_rect = draw_hud(text, scale, bb.Width, bb.Height);
        ImGui::Render();

        StateBackup backup(context);
        ID3D11RenderTargetView *target = g.compositor.begin_menu(context, bb.Width, bb.Height);
        if (target) {
            context->OMSetRenderTargets(1, &target, nullptr);
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
            if (g.compositor.composite(context, back_buffer, g.encoding, kHudPaperNits, &g.hud_rect)) {
                g.hud_cached_text = text;
                g.hud_cached_w = bb.Width;
                g.hud_cached_h = bb.Height;
                g.hud_dirty = false;
            }
        }
        return;
    }

    if (!g.hud_dirty) g.last.QuadPart = 0;
    g.hud_dirty = true;
    ImGui::SetCurrentContext(g.imgui);
    ImGuiIO &io = ImGui::GetIO();
    io.DisplaySize = ImVec2(float(bb.Width), float(bb.Height));
    io.DeltaTime = float(seconds_since(g.last));
    if (bb.Height != g.style_height) {
        apply_style(scale);
        g.style_height = bb.Height;
    }
    if (g.open) feed_input(runtime, bb.Width, bb.Height, wheel);  // a toast alone takes no input

    ImGui_ImplDX11_NewFrame();
    ImGui::NewFrame();
    bool keep = true;
    const bool hud_before = g.hud;
    const MenuFrame frame = make_frame(runtime, scale);
    if (g.open) keep = draw_menu(frame);
    if (g.hud != hud_before) SetEnvironmentVariableW(L"GLASIR_HUD", g.hud ? L"1" : L"0");
    if (toast_on) {
        const float alpha = float(std::clamp((g.toast_until - now) / kToastFade, 0.0, 1.0));
        draw_toast(g.toast_text, alpha, scale);
    }
    ImGui::Render();

    StateBackup backup(context);
    ID3D11RenderTargetView *target = g.compositor.begin_menu(context, bb.Width, bb.Height);
    static bool reported = false;
    if (target) {
        context->OMSetRenderTargets(1, &target, nullptr);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        if (!g.compositor.composite(context, back_buffer, g.encoding, kPaperNits) && !reported) {
            reported = true;
            reshade::log::message(reshade::log::level::warning, "Glasir menu: could not draw on this back buffer");
        }
        // When a toast shows alongside the HUD, draw the HUD in its own pass at
        // kHudPaperNits so its brightness stays steady in HDR.
        if (!g.open && g.hud) {
            const std::string text = hud_text(frame, g.mpv.state());
            if (!text.empty()) {
                ImGui_ImplDX11_NewFrame();
                ImGui::NewFrame();
                const D3D11_RECT rect = draw_hud(text, scale, bb.Width, bb.Height);
                ImGui::Render();
                target = g.compositor.begin_menu(context, bb.Width, bb.Height);
                if (target) {
                    context->OMSetRenderTargets(1, &target, nullptr);
                    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
                    g.compositor.composite(context, back_buffer, g.encoding, kHudPaperNits, &rect);
                }
            }
        }
    } else if (!reported) {
        reported = true;
        reshade::log::message(reshade::log::level::warning, "Glasir menu: could not make its texture");
    }
    if (!keep) set_open(false);
}

void show_toast(const std::string &text, double seconds, double now) {
    g.toast_text = text;
    g.toast_start = now;
    g.toast_until = now + seconds + kToastFade;
}

// New toasts from mpv and from this add-on. Changes of volume or mute while
// the menu is open (or just closed) are the menu's own: it shows them.
void poll_toasts(double now) {
    const Toast t = g.mpv.toast();
    if (t.serial != g.mpv_toast_seen) {
        g.mpv_toast_seen = t.serial;
        if (!(t.from_property && (g.open || now - g.closed_at < 0.6))) show_toast(t.text, t.seconds, now);
    }
    std::lock_guard lock(g.local_m);
    if (g.local_serial != g.local_seen) {
        g.local_seen = g.local_serial;
        show_toast(g.local_text, g.local_seconds, now);
    }
}

bool toast_showing() { return now_seconds() < g.toast_until; }

void shot_done(bool ok, const std::string &text) {
    reshade::log::message(ok ? reshade::log::level::info : reshade::log::level::error,
                          ("Glasir screenshot: " + std::string(ok ? "saved " : "failed: ") + text).c_str());
    toast(ok ? "Screenshot saved" : "Screenshot failed, see ReShade.log");
}

// The picture's part of a width x height back buffer: without mpv's black
// bars (osd-dimensions, scaled if the window is not the back buffer's size).
D3D11_BOX picture_box(const MpvState::Osd &osd, UINT width, UINT height) {
    D3D11_BOX box{0, 0, 0, width, height, 1};
    if (osd.w <= 0 || osd.h <= 0) return box;
    const double sx = double(width) / osd.w, sy = double(height) / osd.h;
    const auto at = [](double v, UINT limit) { return UINT(std::clamp(std::lround(v), 0L, long(limit))); };
    D3D11_BOX picture{at(osd.ml * sx, width), at(osd.mt * sy, height), 0, at(width - osd.mr * sx, width),
                      at(height - osd.mb * sy, height), 1};
    if (picture.right - picture.left < 16 || picture.bottom - picture.top < 16 || picture.right <= picture.left ||
        picture.bottom <= picture.top)
        return box;  // margins that make no sense: the whole frame
    return picture;
}

}  // namespace

void set_host(const Host &host) { g.host = host; }

D3D11_BOX mpv_picture_box(UINT width, UINT height) { return picture_box(g.mpv.state().osd, width, height); }

D3D11_BOX picture_box(UINT width, UINT height) {
    if (g.scaled && g.scaled_box.right <= width && g.scaled_box.bottom <= height) return g.scaled_box;
    return mpv_picture_box(width, height);
}

void set_scaled_picture(const D3D11_BOX *box) {
    g.scaled = box != nullptr;
    if (box) g.scaled_box = *box;
}

Shown shown() {
    Shown s;
    if (!g.mpv_started) return s;
    const MpvState state = g.mpv.state();
    s.connected = state.connected;
    s.scaling = state.scaling;
    s.unscaled = state.sr == "on";
    s.video_w = state.width;
    s.video_h = state.height;
    s.target = std::max(state.target, 0);
    return s;
}

void set_scaler_host(const ScalerHost &host) { g.scaler = host; }

const ScalerHost &scaler_host() { return g.scaler; }

void toast(const std::string &text, double seconds) {
    std::lock_guard lock(g.local_m);
    g.local_text = text;
    g.local_seconds = seconds;
    ++g.local_serial;
}

void note_color_space(reshade::api::color_space color_space) { g.color_space = color_space; }

bool menu_open() { return g.open; }

bool mpv_connected() { return g.mpv_started && g.mpv.state().connected; }

void mpv_command(const std::vector<std::string> &words) { g.mpv.command(words); }

void before_frame_generation(reshade::api::effect_runtime *runtime) {
    reshade::api::device *api_device = runtime->get_device();
    if (api_device->get_api() != reshade::api::device_api::d3d11) return;
    auto *device = reinterpret_cast<ID3D11Device *>(api_device->get_native());
    auto *swapchain = reinterpret_cast<IDXGISwapChain *>(runtime->get_native());
    if (!device || !swapchain || !g.device || device != g.device) return;  // the menu's device is mpv's
    g.shots.tick(g.context.Get(), shot_done);
    const unsigned asked = g.mpv.screenshot_requests();
    if (asked == g.shots_seen) return;
    g.shots_seen = asked;
    if (g.shots.busy()) {
        toast("Screenshot: still saving the last one");
        return;
    }
    ComPtr<ID3D11Texture2D> back_buffer;
    if (FAILED(swapchain->GetBuffer(0, IID_PPV_ARGS(&back_buffer)))) return;
    D3D11_TEXTURE2D_DESC bb{};
    back_buffer->GetDesc(&bb);
    std::string error;
    if (!g.shots.grab(device, g.context.Get(), back_buffer.Get(), encoding_of(g.color_space.load()),
                      picture_box(bb.Width, bb.Height), error))
        shot_done(false, error);
}

void on_reshade_present(reshade::api::effect_runtime *runtime) {
    g.runtime = nullptr;
    reshade::api::device *api_device = runtime->get_device();
    if (g.failed || api_device->get_api() != reshade::api::device_api::d3d11) return;
    auto *device = reinterpret_cast<ID3D11Device *>(api_device->get_native());
    auto *swapchain = reinterpret_cast<IDXGISwapChain *>(runtime->get_native());
    if (!device || !swapchain) return;
    if (g.device && device != g.device) return;  // another device's swap chain
    static bool seen = false;
    if (!seen) {
        seen = true;
        reshade::log::message(reshade::log::level::info, "Glasir menu: Tab opens it");
    }

    // mpv's line (for the toasts) and the drawing are set up at once, not on
    // the first key: building the font then would be a hitch in the game.
    if (!g.mpv_started) {
        g.mpv_started = true;
        const std::string &p = g.host.mpv_pipe;
        g.mpv.start(L"\\\\.\\pipe\\" + std::wstring(p.begin(), p.end()));
    }
    if (!g.device && !init(device)) {
        g.failed = true;
        reshade::log::message(reshade::log::level::error, "Glasir menu: could not start; it stays off");
        return;
    }

    // Tell glasir_audio.dll frame generation's nominal pacing delay whenever it
    // changes (and once on connect/reconnect); the plugin decides whether to
    // apply it (audio.auto_delay).
    if (g.mpv.connected()) {
        const int fg_ms = g.host.added_delay_ms ? g.host.added_delay_ms() : 0;
        if (fg_ms != g.fg_delay_sent) {
            g.fg_delay_sent = fg_ms;
            g.mpv.command({"script-message", "glasir-audio-fg-delay", std::to_string(fg_ms)});
        }
    } else {
        g.fg_delay_sent = -1;
    }

    // When mpv makes its output anew while playing (glasir_scaling.lua), the
    // menu that was open goes with the old device (release(); ReShade may
    // load the add-on anew as well). mpv keeps whether it was open
    // (set_open), and it opens again here.
    if (!g.reopen_checked) {
        const MpvState state = g.mpv.state();
        if (state.menu_known) {
            g.reopen_checked = true;
            if (state.menu == "open") set_open(true);
        }
    }
    if (runtime->is_key_pressed(kOpenKey) || (g.open && runtime->is_key_pressed(VK_ESCAPE))) set_open(!g.open);
    if (runtime->is_key_pressed(kHudKey)) {
        g.hud = !g.hud;
        g.hud_dirty = true;
        SetEnvironmentVariableW(L"GLASIR_HUD", g.hud ? L"1" : L"0");
        if (!g.settings_path.empty()) ini_save_values(g.settings_path, {{"window", "hud", g.hud ? "1" : "0"}});
        toast(g.hud ? "HUD on" : "HUD off", 1.0);
    }
    poll_toasts(now_seconds());
    if (!g.open && !toast_showing() && !g.hud) return;
    if (g.open) runtime->block_input_next_frame();
    ComPtr<ID3D11Texture2D> back_buffer;
    if (FAILED(swapchain->GetBuffer(0, IID_PPV_ARGS(&back_buffer)))) return;
    g.runtime = runtime;
    build_and_draw(g.context.Get(), back_buffer.Get(), true);
    if (g.open) ++g.on_mpv;
}

void draw_again(ID3D11DeviceContext *context, ID3D11Texture2D *back_buffer) {
    // Built again rather than drawn again: the menu then answers at the rate
    // frames reach the screen, not at mpv's.
    if ((!g.open && !toast_showing() && !g.hud) || !g.runtime || !g.imgui) return;
    build_and_draw(context, back_buffer, false);
    if (g.open) ++g.on_real;
}

void release() {
    g.shots.release();
    g.mpv.stop();
    g.mpv_started = false;
    g.toast_until = 0;
    g.hud_dirty = true;
    g.hud_cached_text.clear();
    g.hud_cached_w = g.hud_cached_h = 0;
    g.fg_delay_sent = -1;
    if (g.backend) {
        ImGui::SetCurrentContext(g.imgui);
        ImGui_ImplDX11_Shutdown();
        g.backend = false;
    }
    if (g.imgui) ImGui::DestroyContext(g.imgui);
    g.imgui = nullptr;
    g.compositor.release();
    g.context.Reset();
    g.device = nullptr;
    g.runtime = nullptr;
    g.scaled = false;
    g.open = false;
    g.reopen_checked = false;  // on the next device: was the menu open (mpv knows)?
    g.style_height = 0;
}

}  // namespace glasir::overlay
