// SPDX-License-Identifier: MIT
#include "launcher.h"

#include <windows.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <format>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

#include "audio_endpoint.h"
#include "components.h"
#include "devices.h"
#include "display_hdr.h"
#include "glasir_version.h"
#include "gpu.h"
#include "log.h"
#include "settings.h"
#include "ui_style.h"
#include "ui_widgets.h"
#include "update.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

using Microsoft::WRL::ComPtr;

namespace glasir {
namespace {

// ---------------------------------------------------------------- what the PC has

struct Found {
    std::vector<CaptureDevice> devices;
    std::vector<std::wstring> directshow_only;
    std::vector<AudioInput> audio;
    GpuInfo gpu;
};

// Looked up on a thread of its own: opening every card to read its modes
// takes a moment, and the window should be there at once.
class Survey {
public:
    void start() {
        thread_ = std::thread([this] {
            const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            Found f;
            f.devices = list_devices();
            for (const auto &name : list_directshow_devices()) {
                bool known = false;
                for (const auto &d : f.devices) known = known || names_match(d.name, name);
                if (!known) f.directshow_only.push_back(name);
            }
            f.audio = list_audio_inputs();
            f.gpu = display_gpu();
            if (SUCCEEDED(com)) CoUninitialize();
            std::lock_guard lock(m_);
            found_ = std::move(f);
            done_ = true;
        });
    }
    ~Survey() {
        if (thread_.joinable()) thread_.join();
    }
    bool done() const { return done_; }
    const Found &found() const { return found_; }  // once done

private:
    std::thread thread_;
    std::mutex m_;
    std::atomic<bool> done_{false};
    Found found_;
};

// ---------------------------------------------------------------- the choices

struct Choice {
    bool native = true;   // [engine] backend: Glasir's own Direct3D 12 engine, else mpv (classic)
    std::wstring device;  // "" = automatic
    UINT32 width = 0, height = 0;
    double fps = 0;
    bool hdr_auto = false;  // SDR or HDR as the signal turns out to be (hdr then says nothing)
    bool hdr = false;
    bool rtx_hdr = false;   // Picture = HDR on an NVIDIA RTX GPU: an SDR signal through RTX Video HDR
    bool dlss5 = true;
    bool framegen = true;
    bool fast = false;
    bool nvidia = false;     // NVIDIA Video Frame Generation makes the frames in between
    int nvidia_quality = 1;  // 0 low, 1 medium, 2 high, 3 auto
    int multiplier = 2;      // frames shown for each of the game's: 2, 3 or 4
    bool audio = true;
    std::wstring audio_device;
    bool audio_auto_delay = false;
    bool borderless = true;
    bool fullscreen = false;  // mpv's own full screen (borderless is then true)
    bool skip_bars = false;
    bool hud = false;
    bool show = true;
    Settings::Scaling scaling = Settings::Scaling::Mpv;
    int scaling_quality = 1;  // scaling = nvidia: its model, 0 low .. 3 ultra
    int scale_to = 0;         // the height the scaler makes the picture; 0: its place on the screen
    int sharpen = 0;          // FSR 1's sharpening pass on the picture as shown: 0 off, 1 low, 2 medium, 3 high
    int supersample_lines = 0;  // the size Supersample last had in this window (not saved): for switching it on again
    int low_latency = 0;      // NVIDIA Reflex's low latency mode: 0 off, 1 on, 2 on with boost
    UINT32 shown_height = 0;  // the mode the window shows (automatic resolved), for the scaling note
};

struct ModeItem {
    UINT32 width, height;
    double fps;
};

std::string utf8(const std::wstring &s) { return narrow(s); }

// 60 and 59.94 are different modes on most cards, so only a rate within a
// hundredth of a whole number (144.001) is shown as that number.
std::string fps_text(double fps) {
    const double r = std::round(fps);
    return std::abs(fps - r) < 0.01 ? std::format("{:.0f}", r) : std::format("{:.2f}", fps);
}

std::string mode_text(UINT32 w, UINT32 h, double fps) { return std::format("{} x {}  \xC2\xB7  {} fps", w, h, fps_text(fps)); }

// The device's modes Glasir can read in this picture mode, largest first.
std::vector<ModeItem> modes_for(const CaptureDevice *d, bool hdr) {
    std::vector<ModeItem> out;
    if (!d) return out;
    for (const auto &m : d->modes) {
        if (!m.supported || (m.format == PixelFormat::P010) != hdr) continue;
        bool dup = false;
        for (const auto &o : out) dup = dup || (o.width == m.width && o.height == m.height && std::abs(o.fps - m.fps) < 0.01);
        if (!dup) out.push_back({m.width, m.height, m.fps});
    }
    std::sort(out.begin(), out.end(), [](const ModeItem &a, const ModeItem &b) {
        if (a.width * a.height != b.width * b.height) return a.width * a.height > b.width * b.height;
        return a.fps > b.fps;
    });
    return out;
}

// Whether the card also offers this mode in HDR (10-bit, P010).
bool has_hdr(const CaptureDevice *d, UINT32 w, UINT32 h, double fps) {
    if (!d) return false;
    for (const auto &m : d->modes)
        if (m.supported && m.format == PixelFormat::P010 && m.width == w && m.height == h && std::abs(m.fps - fps) < 0.01)
            return true;
    return false;
}

// A list item with "HDR" at its right end when hdr is set.
bool mode_item(const std::string &label, bool on, bool hdr) {
    const float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
    const bool clicked = ImGui::Selectable(label.c_str(), on);
    if (hdr) {
        const char *tag = "HDR";
        ImGui::SameLine(right - ImGui::CalcTextSize(tag).x - ImGui::GetStyle().ItemSpacing.x);
        ImGui::TextColored(ImGui::GetStyleColorVec4(on || ImGui::IsItemHovered() ? ImGuiCol_Text : ImGuiCol_TextDisabled), "%s", tag);
    }
    return clicked;
}

// ---------------------------------------------------------------- the window

struct Window {
    HWND hwnd = nullptr;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGISwapChain> swapchain;
    ComPtr<ID3D11RenderTargetView> rtv;
    UINT resize_w = 0, resize_h = 0;
    float dpi_scale = 1;
    bool closed = false;
};
Window *g_window = nullptr;

void make_target(Window &w) {
    ComPtr<ID3D11Texture2D> back;
    w.swapchain->GetBuffer(0, IID_PPV_ARGS(&back));
    w.device->CreateRenderTargetView(back.Get(), nullptr, &w.rtv);
}

LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (ImGui_ImplWin32_WndProcHandler(hwnd, msg, wparam, lparam)) return 1;
    Window *w = g_window;
    switch (msg) {
    case WM_SIZE:
        if (w && wparam != SIZE_MINIMIZED) {
            w->resize_w = LOWORD(lparam);
            w->resize_h = HIWORD(lparam);
        }
        return 0;
    case WM_DPICHANGED:
        if (w) {
            w->dpi_scale = HIWORD(wparam) / 96.0f;
            const RECT *r = reinterpret_cast<RECT *>(lparam);
            SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }
        return 0;
    case WM_SYSCOMMAND:
        if ((wparam & 0xFFF0) == SC_KEYMENU) return 0;  // no Alt menu
        break;
    case WM_CLOSE:
        if (w) w->closed = true;
        return 0;
    case WM_DESTROY:
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

bool open_window(Window &w) {
    WNDCLASSEXW wc{sizeof(wc)};
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = window_proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(wc.hInstance, MAKEINTRESOURCEW(1));
    wc.lpszClassName = L"GlasirLauncher";
    RegisterClassExW(&wc);

    // Sized for the monitor the mouse is on, in its DPI.
    POINT cursor{};
    GetCursorPos(&cursor);
    HMONITOR monitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(monitor, &mi);
    UINT dpi = 96;
    if (HWND desktop = GetDesktopWindow()) dpi = GetDpiForWindow(desktop);
    using GetDpiForMonitorFn = HRESULT(WINAPI *)(HMONITOR, int, UINT *, UINT *);
    if (HMODULE shcore = LoadLibraryW(L"shcore.dll")) {
        if (auto fn = reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(shcore, "GetDpiForMonitor"))) {
            UINT x = 96, y = 96;
            if (SUCCEEDED(fn(monitor, 0, &x, &y))) dpi = x;
        }
    }
    w.dpi_scale = dpi / 96.0f;
    const int width = int(560 * w.dpi_scale), height = int(760 * w.dpi_scale);
    const RECT &work = mi.rcWork;
    const int x = work.left + (work.right - work.left - width) / 2;
    const int y = work.top + std::max(0L, (work.bottom - work.top - height) / 2);
    w.hwnd = CreateWindowExW(0, wc.lpszClassName, L"Glasir", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                             x, y, width, height, nullptr, nullptr, wc.hInstance, nullptr);
    if (!w.hwnd) return false;
    const BOOL dark = TRUE;  // a dark title bar to match
    DwmSetWindowAttribute(w.hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));

    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = w.hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 2,
                                               D3D11_SDK_VERSION, &sd, &w.swapchain, &w.device, nullptr, &w.context);
    if (hr == DXGI_ERROR_UNSUPPORTED)  // no GPU driver: the software one will do for a window
        hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &sd,
                                           &w.swapchain, &w.device, nullptr, &w.context);
    if (FAILED(hr)) {
        log(L"launcher: no Direct3D 11 ({})", hresult_text(hr));
        DestroyWindow(w.hwnd);
        return false;
    }
    make_target(w);
    ShowWindow(w.hwnd, SW_SHOWDEFAULT);
    UpdateWindow(w.hwnd);
    SetForegroundWindow(w.hwnd);
    return true;
}

// ---------------------------------------------------------------- drawing
//
// The window in the look of ui_style.h, with ui_widgets.h's controls: what a
// player sets for a session at the top (the card, DLSS 5, frame generation),
// Play under it, and what is set once (scaling, sound, the window, the
// downloads) behind "More options". What a line is for is in its tooltip; a
// note stays on screen only where it says something to do.

void dim(const std::string &text) { ui::note(text.c_str()); }

// Where a line's control starts, after its label.
float column() { return ImGui::GetFontSize() * 6.0f; }

// A label in the left column and the widget's start.
void row(const char *label) {
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    ImGui::SameLine(column());
    ImGui::SetNextItemWidth(-1);
}

// "Save a bug report", on a thread of its own (it takes a second or two).
struct BugReport {
    enum State { Idle, Saving, Saved, Failed };
    std::atomic<int> state{Idle};
    std::wstring error;  // Failed (set before state)
    std::thread thread;
    ~BugReport() {
        if (thread.joinable()) thread.join();
    }
    void start(const std::function<bool(std::wstring &, std::wstring &)> &save) {
        if (state == Saving) return;
        if (thread.joinable()) thread.join();
        state = Saving;
        thread = std::thread([this, save] {
            std::wstring zip, e;
            if (save(zip, e)) {
                // Explorer shows it, chosen, ready to be dragged into a message.
                const std::wstring select = L"/select,\"" + zip + L"\"";
                ShellExecuteW(nullptr, L"open", L"explorer.exe", select.c_str(), nullptr, SW_SHOWNORMAL);
                state = Saved;
            } else {
                error = e;
                state = Failed;
            }
        });
    }
};

// Video super resolution is the GPU's: on another GPU a saved VSR becomes
// FSR 1 - once the GPU is known (the first frames are drawn before it is
// found). On every frame, whether the scaling line is shown or not.
void keep_scaling_possible(Choice &c, const Found *f) {
    if (!f || !f->gpu.found) return;
    const std::wstring vsr = vsr_kind(f->gpu);
    if (c.scaling == Settings::Scaling::Vsr && vsr == L"none") c.scaling = Settings::Scaling::Fsr;
    if (c.scaling == Settings::Scaling::Nvidia && vsr != L"nvidia") c.scaling = Settings::Scaling::Fsr;  // NVIDIA RTX only
}

// Where NVIDIA keeps the settings a program cannot set for itself (RTX Video
// Super Resolution's quality): the NVIDIA app, or else the NVIDIA Control
// Panel (a Store app, opened by its name in the shell's Apps folder).
void open_nvidia_settings() {
    wchar_t programs[MAX_PATH] = {};
    GetEnvironmentVariableW(L"ProgramW6432", programs, MAX_PATH);
    const std::wstring app = std::wstring(programs) + L"\\NVIDIA Corporation\\NVIDIA app\\CEF\\NVIDIA App.exe";
    if (GetFileAttributesW(app.c_str()) != INVALID_FILE_ATTRIBUTES) {
        ShellExecuteW(nullptr, L"open", app.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        return;
    }
    ShellExecuteW(nullptr, L"open",
                  L"shell:AppsFolder\\NVIDIACorp.NVIDIAControlPanel_56jybvy8sckqj!NVIDIACorp.NVIDIAControlPanel", nullptr,
                  nullptr, SW_SHOWNORMAL);
}

// How a capture smaller than the screen is scaled up. sr_installed: NVIDIA's
// Video Super Resolution is downloaded. True when its download was asked for.
bool scaling_row(Choice &c, const Found *f, bool sr_installed) {
    const auto classic_only = [&c](Settings::Scaling v) {
        return c.native && (v == Settings::Scaling::Cnn || v == Settings::Scaling::Anime4k);
    };
    bool download = false;
    const std::wstring vsr = f ? vsr_kind(f->gpu) : L"none";
    const char *vsr_label = vsr == L"intel" ? "Intel Video Super Resolution" : "NVIDIA RTX Video Super Resolution";
    struct Option {
        Settings::Scaling value;
        const char *label;
    };
    const Option options[] = {
        {Settings::Scaling::Mpv, "mpv (Lanczos)"},
        {Settings::Scaling::Fsr, "AMD FSR 1 (sharper)"},
        {Settings::Scaling::Vsr, vsr_label},
        {Settings::Scaling::Nvidia, "NVIDIA Super Resolution (quality levels, keeps G-SYNC)"},
        {Settings::Scaling::Cnn, "ArtCNN (neural, the most detail)"},
        {Settings::Scaling::Anime4k, "Anime4K (cel-shaded and drawn styles)"},
    };
    // Apart from the scaling: FSR 1's sharpening pass on the picture as it is shown.
    const int sharpen = ui::choice(
        "Sharpen", {"Off", "Low", "Medium", "High"}, c.sharpen, column(),
        "Sharpens the picture as it is shown, whatever its size, for next to no GPU time. DLSS 5 keeps most of "
        "it.\nHigh also brings up a game's grain. FSR 1 has sharpening of its own: this adds to it. With NVIDIA "
        "Super Resolution it sharpens the capture, before NVIDIA's model scales it.");
    if (sharpen >= 0) c.sharpen = sharpen;
    // What the scaling has to do as things are: the capture against its place on this screen (16:9), and
    // the size Supersample names.
    const int screen_w = GetSystemMetrics(SM_CXSCREEN), screen_h = GetSystemMetrics(SM_CYSCREEN);
    const int place_h = std::min(screen_h, screen_w * 9 / 16);  // a 16:9 picture's place on this screen
    const int capture_h = int(c.shown_height);                  // 0: not known
    row("Scaling");
    const char *current = options[0].label;
    for (const Option &o : options)
        if (o.value == c.scaling) current = o.label;
    if (ui::begin_combo("##scaling", current)) {
        for (const Option &o : options) {
            const bool off = (o.value == Settings::Scaling::Vsr && vsr == L"none") ||
                             (o.value == Settings::Scaling::Nvidia && vsr != L"nvidia") || classic_only(o.value);
            if (off) ImGui::BeginDisabled();
            if (ImGui::Selectable(o.label, o.value == c.scaling)) c.scaling = o.value;
            if (off) ImGui::EndDisabled();
        }
        ImGui::EndCombo();
    }
    ui::tooltip("How a capture smaller than the screen is scaled up, before DLSS 5. Video super resolution uses the "
                "GPU's video engine (FSR 1 where it cannot run); ArtCNN and Anime4K take more GPU time, which DLSS 5 "
                "and frame generation also need.\nNVIDIA Super Resolution (an RTX GPU) is NVIDIA's again, run by "
                "Glasir itself: with its models for clean pictures such as a console's, a choice among them, and "
                "G-SYNC.");
    // Nothing for it to scale up: say so, or the choice looks as if it did something.
    if (classic_only(c.scaling))
        dim("Not in the native engine: FSR 1 scales instead. Pick another Scaling, or the classic engine (Engine, "
            "below).");
    else if (capture_h && capture_h >= place_h && !(c.scale_to > capture_h && c.scaling != Settings::Scaling::Mpv))
        dim(capture_h > place_h ? "Not used now: the capture is larger than the screen, and is scaled down to it."
                                : "Not used now: the capture already fills the screen.");
    else if (capture_h && capture_h < place_h && c.scale_to && c.scale_to <= capture_h &&
             c.scaling != Settings::Scaling::Mpv)
        dim("Not used now: the capture is as large as Supersample's size, so mpv's own scaler takes it to the screen.");
    // NVIDIA's has quality levels, and they are the driver's: a program can
    // only ask for the super resolution, not say how strong (mpv's filter,
    // like every program's, passes "on"). So: where to set it.
    if (c.scaling == Settings::Scaling::Vsr && vsr == L"nvidia") {
        dim("Its quality (1 to 4, or Auto) is set in the NVIDIA app, for every program: System, Video, Super "
            "resolution. Glasir cannot set it. G-SYNC does not run while it does (the driver's doing).");
        if (ImGui::SmallButton("Open the NVIDIA app")) open_nvidia_settings();
    }
    // Glasir's own run of NVIDIA's super resolution: its model is chosen here.
    if (c.scaling == Settings::Scaling::Nvidia) {
        ImGui::PushID("scaling");
        const int q = ui::choice("Quality", {"Low", "Medium", "High", "Ultra"}, c.scaling_quality, column(),
                                 "NVIDIA's quality level. A higher one is a larger model and takes more GPU time, which DLSS 5 "
                                 "and frame generation also need: Low or Medium beside them, High or Ultra without.");
        ImGui::PopID();
        if (q >= 0) c.scaling_quality = q;
        if (!sr_installed) {
            dim("NVIDIA's Video Super Resolution is not downloaded yet (NVIDIA's package, about 440 MB). Until it is, "
                "FSR 1 scales.");
            ImGui::PushID("scaling");
            if (ImGui::Button("Download it")) download = true;
            ImGui::PopID();
        } else if (capture_h > place_h && c.scale_to > capture_h) {
            // The add-on only gets the picture at the screen's size: FSR 1 makes Supersample's size in mpv.
            dim("Not used now: the capture is larger than the screen, so FSR 1 makes Supersample's size.");
        }
    }
    // Supersample (glasir.ini video.scale_to): the scaling makes a size of its
    // own, from which mpv's scaler goes to the screen (Glasir's add-on, for
    // NVIDIA Super Resolution) - down from a larger one. One switch to have
    // it or not; its size only while it is on.
    static constexpr int kLines[] = {1440, 2160, 4320};
    if (c.scale_to) c.supersample_lines = c.scale_to;
    bool supersample = c.scale_to > 0;
    if (ui::toggle("Supersample", &supersample,
                   "Has the scaling make a size of its own first (Scale to), from which the picture goes to the "
                   "screen: larger than the screen, it is scaled down to it, for smoother edges and more GPU time. "
                   "Off: the picture is scaled to the screen and no further.")) {
        // The size it had before, or the first one taller than the screen and the capture.
        int lines = c.supersample_lines;
        for (int i = 0; lines <= 0 && i < 3; ++i)
            if (kLines[i] > std::max(screen_h, capture_h) || i == 2) lines = kLines[i];
        c.scale_to = supersample ? lines : 0;
    }
    if (c.scale_to) {
        int at = -1;  // a height from glasir.ini that is none of these: none is lit
        for (int i = 0; i < 3; ++i)
            if (kLines[i] == c.scale_to) at = i;
        const int to = ui::choice("Scale to", {"1440p", "4K", "8K"}, at, column(),
                                  "The size the picture is scaled up to before it goes to the screen. A scaling makes "
                                  "it at most four times larger.");
        if (to >= 0) c.scale_to = kLines[to];
        if (c.scaling == Settings::Scaling::Mpv)
            dim("Not used now: mpv's own scaling goes straight to the screen. Pick another Scaling.");
        else if (capture_h && capture_h >= c.scale_to)
            dim("Not used now: the capture is as large as this size.");
    }
    return download;
}

struct Screen {
    Choice c;
    const Choice original;
    const Found *found = nullptr;
    bool dlss5_installed = false;  // the classic engine's DLSS 5 (add-ons and runtime)
    bool dlss5_runtime = false;    // the native engine's: nvngx_dlssnr.dll and nvngx_dlss.dll
    bool classic_installed = false;  // mpv and ReShade
    bool dlss5_forced = false;  // glasir.ini: [dlss5] enabled = on (try on any GPU)
    bool vfg_installed = false;  // NVIDIA Video Frame Generation is downloaded
    bool sr_installed = false;   // and NVIDIA's Video Super Resolution (the same download)
    std::string versions;  // "mpv 20261031  ·  ReShade 6.8.0  ·  DLSS 5 10.8.0", "" if none
    bool other_versions = false;  // not the ones this Glasir was tested with: Update installs those
    const LauncherExtras *extras = nullptr;
    Release release;  // the newer Glasir, once the update check found one
    BugReport *bug = nullptr;
    float content_height = 0;  // what the window needs, in pixels
    bool more = false;         // "More options" is open
    DisplayHdrState windows_hdr = DisplayHdrState::Unknown;
    LauncherAction action = LauncherAction::Quit;
    bool finished = false;
};

void draw(Screen &s) {
    const ImGuiIO &io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::Begin("launcher", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);

    ImGui::PushFont(ui::bold_font(), ImGui::GetStyle().FontSizeBase * 1.8f);
    ImGui::PushStyleColor(ImGuiCol_Text, ui::kGold);
    ImGui::TextUnformatted("Glasir");
    ImGui::PopStyleColor();
    ImGui::PopFont();
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    dim(std::string("  ") + GLASIR_VERSION);
    dim("Modern PC graphics for your console, through a capture card.");

    Choice &c = s.c;
    const Found *f = s.found;
    ui::section("CAPTURE");
    ui::begin_card("capture");
    if (!f) {
        dim("Looking for capture cards...");
    } else {
        ModeRequest request;
        request.hdr = c.hdr && !c.hdr_auto;
        request.max_auto_height = UINT32(GetSystemMetrics(SM_CYSCREEN));
        const CaptureDevice *automatic = choose_device(f->devices, L"", request);
        if (!automatic && c.hdr_auto) {
            // A card whose only modes are 10-bit (main.cpp does the same).
            ModeRequest ten_bit = request;
            ten_bit.hdr = true;
            automatic = choose_device(f->devices, L"", ten_bit);
        }
        const CaptureDevice *device = c.device.empty() ? automatic : nullptr;
        for (const auto &d : f->devices)
            if (!c.device.empty() && names_match(d.name, c.device)) device = &d;
        // Automatic watches the signal in the card's 10-bit mode, if it has one.
        bool ten_bit_modes = false;
        if (device)
            for (const auto &m : device->modes) ten_bit_modes = ten_bit_modes || (m.supported && m.format == PixelFormat::P010);
        const bool ten_bit = c.hdr_auto ? ten_bit_modes : c.hdr;
        request.hdr = ten_bit;
        bool directshow = false;
        for (const auto &n : f->directshow_only) directshow = directshow || (!c.device.empty() && names_match(n, c.device));

        row("Card");
        const std::string auto_label =
            automatic ? "Automatic (" + utf8(automatic->name) + ")" : std::string("Automatic (none found yet)");
        const std::string current = c.device.empty() ? auto_label : utf8(c.device) + (directshow ? "  (DirectShow)" : "");
        if (ui::begin_combo("##card", current.c_str())) {
            if (ImGui::Selectable(auto_label.c_str(), c.device.empty())) c.device.clear();
            // Items are told apart by their place, not their text: two cards
            // can share a name, and ImGui warns about matching IDs.
            int id = 0;
            for (const auto &d : f->devices) {
                ImGui::PushID(id++);
                if (ImGui::Selectable(utf8(d.name).c_str(), names_match(d.name, c.device))) c.device = d.name;
                ImGui::PopID();
            }
            for (const auto &n : f->directshow_only) {
                ImGui::PushID(id++);
                if (ImGui::Selectable((utf8(n) + "  (DirectShow)").c_str(), names_match(n, c.device))) c.device = n;
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
        if (directshow) dim("This card works only through DirectShow: no dedup, so no frame generation.");
        if (f->devices.empty() && f->directshow_only.empty()) dim("No capture card found. Plug it in and start Glasir again.");

        const int picture = ui::choice(
            "Picture", {"Automatic", "SDR", "HDR"}, c.hdr_auto ? 0 : c.hdr ? 2 : 1, column(),
            "Automatic: SDR or HDR as the console sends it. Glasir tells from the picture, in the card's 10-bit modes, "
            "and follows it while you play.\nSDR also offers the card's 8-bit modes, which are often larger or faster.\n"
            "HDR lists only the card's HDR (10-bit) modes and keeps the screen in HDR. With an NVIDIA RTX GPU an SDR "
            "signal is then turned into HDR (More options).");
        if (picture == 0) c.hdr_auto = true;
        else if (picture > 0) c.hdr_auto = false, c.hdr = picture == 2;
        if (c.hdr_auto && device && !ten_bit_modes) dim("This card has no 10-bit mode: SDR.");
        if (!c.hdr_auto && c.hdr && s.windows_hdr == DisplayHdrState::Off) {
            ui::warn("Windows HDR is off on this display. Turn on Use HDR in Windows Display settings.");
            if (ImGui::SmallButton("Display settings"))
                ShellExecuteW(nullptr, L"open", L"ms-settings:display", nullptr, nullptr, SW_SHOWNORMAL);
        }

        const auto modes = modes_for(device, ten_bit);
        bool mode_ok = c.width == 0;
        for (const auto &m : modes)
            mode_ok = mode_ok || (m.width == c.width && m.height == c.height && std::abs(m.fps - c.fps) < 0.01);
        if (!mode_ok && device) c.width = c.height = 0, c.fps = 0;  // not offered here: back to automatic
        request.width = request.height = 0;
        request.fps = 0;
        const auto picked = device ? choose_mode(device->modes, request) : std::nullopt;
        const std::string auto_mode =
            picked ? "Automatic (" + mode_text(picked->width, picked->height, picked->fps) + ")" : std::string("Automatic");
        c.shown_height = c.width ? c.height : (picked ? picked->height : 0);
        row("Mode");
        const std::string mode_label = c.width ? mode_text(c.width, c.height, c.fps) : auto_mode;
        if (ui::begin_combo("##mode", mode_label.c_str())) {
            const bool auto_hdr = !ten_bit && picked && has_hdr(device, picked->width, picked->height, picked->fps);
            if (mode_item(auto_mode, c.width == 0, auto_hdr)) c.width = c.height = 0, c.fps = 0;
            int id = 0;
            for (const auto &m : modes) {
                const bool on = m.width == c.width && m.height == c.height && std::abs(m.fps - c.fps) < 0.01;
                ImGui::PushID(id++);
                if (mode_item(mode_text(m.width, m.height, m.fps), on, !ten_bit && has_hdr(device, m.width, m.height, m.fps))) {
                    c.width = m.width;
                    c.height = m.height;
                    c.fps = m.fps;
                }
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
        if (device && modes.empty()) dim(ten_bit ? "This card has no HDR mode Glasir can read." : "This card has no mode Glasir can read; mpv opens it through DirectShow.");
    }
    ui::end_card();

    ui::section("ENHANCEMENTS");
    ui::begin_card("enhancements");
    const bool nr_gpu = f && dlss5_gpu(f->gpu);
    const bool forced = s.dlss5_forced;
    const bool nr_installed = c.native ? s.dlss5_runtime : s.dlss5_installed;
    const bool nr_ready = nr_installed && (nr_gpu || forced);
    if (!nr_ready) ImGui::BeginDisabled();
    bool dlss5 = c.dlss5 && nr_ready;
    if (ui::toggle("DLSS 5 neural rendering", &dlss5)) c.dlss5 = dlss5;
    if (!nr_ready) ImGui::EndDisabled();
    if (f && !nr_gpu && !forced)
        dim("Needs an NVIDIA RTX 30, 40 or 50 series GPU" +
            (f->gpu.found ? " (this PC: " + utf8(f->gpu.name) + ")." : std::string(".")));
    else if (f && !nr_installed) {
        dim("Not downloaded yet (about 250 MB).");
        if (ImGui::Button("Download DLSS 5")) {
            s.action = LauncherAction::Setup;
            s.finished = true;
        }
    }
    ui::toggle("Frame generation", &c.framegen,
               "Draws a frame between each two of the game's, so 30 fps looks like 60 and 60 like 120, when the "
               "display can show it. The game reacts no faster.");
    if (c.framegen) {
        const int rate = ui::choice("Rate", {"2x", "3x", "4x"}, c.multiplier - 2, column(),
                                    "How many frames are shown for each of the game's: 2x makes 30 fps look like 60, "
                                    "3x like 90, 4x like 120. Where the display or the GPU cannot keep up with that "
                                    "many, the highest that holds steady is shown; the menu (Tab) says when.");
        if (rate >= 0) c.multiplier = rate + 2;
        // NVIDIA's frame generation in place of Glasir's own, where the GPU runs it.
        const bool nvidia_gpu = f && vfg_gpu(f->gpu);
        if (nvidia_gpu) {
            const int by = ui::choice("Made by", {"Glasir", "NVIDIA"}, c.nvidia ? 1 : 0, column(),
                                      "Glasir: its own frame generation, on any GPU.\nNVIDIA: NVIDIA Video Frame "
                                      "Generation, on an RTX 40 or 50 series GPU. A separate download, under NVIDIA's "
                                      "licences; Glasir's own makes the frames where it cannot run.");
            if (by >= 0) c.nvidia = by == 1;
        }
        if (nvidia_gpu && c.nvidia && !s.vfg_installed) {
            dim("NVIDIA Video Frame Generation is not downloaded yet (about 440 MB). Until it is, Glasir's own makes "
                "the frames.");
            if (ImGui::Button("Download it")) {
                s.action = LauncherAction::SetupVfg;
                s.finished = true;
            }
        } else if (nvidia_gpu && c.nvidia) {
            ImGui::PushID("nvidia");
            const int q = ui::choice("Quality", {"Low", "Medium", "High", "Auto"}, c.nvidia_quality, column(),
                                     "NVIDIA's model. A larger one is cleaner and takes more GPU time, which adds "
                                     "delay. High is for 30 fps games with DLSS 5 off: with DLSS 5 on, Medium "
                                     "gives more even frames.\nAuto picks the largest that keeps up with the game, "
                                     "and picks again when the load changes.");
            ImGui::PopID();
            if (q >= 0) c.nvidia_quality = q;
            if (c.nvidia_quality == 2 && dlss5) dim("With DLSS 5 on, Medium gives more even frames.");
        } else {
            const int q = ui::choice("Quality", {"High", "Fast"}, c.fast ? 1 : 0, column(),
                                     "Fast takes about half the GPU time and is a little less clean.");
            if (q >= 0) c.fast = q == 1;
        }
    }
    ui::end_card();
    keep_scaling_possible(c, f);

    ImGui::Dummy(ImVec2(0, ImGui::GetStyle().ItemSpacing.y * 0.5f));
    const float button_h = ImGui::GetFrameHeight() * 1.7f;
    ImGui::PushStyleColor(ImGuiCol_Button, ui::kGold);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ui::kGoldBright);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.75f, 0.58f, 0.18f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, ui::kOnGold);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, ImGui::GetStyle().FrameRounding * 1.5f);
    ImGui::PushFont(ui::bold_font(), ImGui::GetStyle().FontSizeBase * 1.15f);
    if (ImGui::Button("Play", ImVec2(-1, button_h))) {
        s.action = LauncherAction::Play;
        s.finished = true;
    }
    ImGui::PopFont();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(4);
    dim(!c.native && !s.classic_installed
            ? "mpv and ReShade are downloaded when you press Play. While playing, Tab opens the menu."
            : "While playing, Tab opens the menu.");

    // What asks for a decision stays in sight: other versions installed, a newer Glasir.
    if (!s.versions.empty() && s.other_versions) {
        ui::warn("This Glasir was tested with other versions of the programs it runs on.");
        if (ImGui::SmallButton("Update")) {
            s.action = LauncherAction::Setup;
            s.finished = true;
        }
    }
    if (s.extras && s.extras->update && s.extras->update->state() == UpdateCheck::State::Available) {
        if (s.release.tag.empty()) s.release = s.extras->update->release();
        ImGui::AlignTextToFramePadding();
        ImGui::PushStyleColor(ImGuiCol_Text, ui::kGold);
        ImGui::TextUnformatted(("Glasir " + narrow(version_text(s.release.version)) + " is out.").c_str());
        ImGui::PopStyleColor();
        ImGui::SameLine();
        if (ImGui::SmallButton("Update Glasir")) {
            s.action = LauncherAction::SelfUpdate;
            s.finished = true;
        }
        if (!s.release.page.empty()) {
            ImGui::SameLine();
            if (ImGui::SmallButton("What's new"))
                ShellExecuteW(nullptr, L"open", s.release.page.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
    }

    // What is set once, each group under its name: sharpness and scaling, how the picture is shown,
    // the sound; then the downloads and a bug report.
    if (ui::disclosure("More options", &s.more)) {
        ui::begin_card("more");
        // What shows the picture: Glasir's own engine, or mpv with ReShade (Glasir up to 0.4).
        row("Engine");
        if (ui::begin_combo("##engine", c.native ? "Native (Direct3D 12)" : "Classic (mpv)")) {
            if (ImGui::Selectable("Native (Direct3D 12)", c.native)) c.native = true;
            if (ImGui::Selectable("Classic (mpv)", !c.native)) c.native = false;
            ImGui::EndCombo();
        }
        ui::tooltip("Native: Glasir shows the picture itself, with DLSS 5, frame generation and the scalings, and "
                    "keeps G-SYNC on with the GPU's super resolution and RTX HDR. Needs no other program.\nClassic: "
                    "through mpv with ReShade's add-ons, as Glasir up to 0.4 did: ArtCNN and Anime4K scaling, and "
                    "capture cards offered through DirectShow only.");
        if (!c.native && !s.classic_installed) dim("mpv and ReShade are downloaded when you press Play.");
        ui::divider();
        ui::section("SHARPNESS AND SCALING");
        if (scaling_row(c, f, s.sr_installed)) {
            s.action = LauncherAction::SetupVfg;  // one package: frame generation and super resolution
            s.finished = true;
        }
        ui::divider();
        ui::section("DISPLAY");
        const int shown = ui::choice("Show as", {"Full screen", "Borderless", "Window"}, c.fullscreen ? 0 : c.borderless ? 1 : 2,
                                     column(),
                                     c.native ? "Full screen: the screen is Glasir's alone.\nBorderless: a window without a "
                                                "frame that fills the screen."
                                              : "Full screen: mpv's own, as f or a double-click switches it.\nBorderless: a "
                                                "window without a frame that fills the screen.");
        if (shown == 0) c.borderless = c.fullscreen = true;
        else if (shown == 1) c.borderless = true, c.fullscreen = false;
        else if (shown == 2) c.borderless = c.fullscreen = false;
        // The native engine draws the bars itself and keeps the whole screen (independent flip): not needed there.
        if (c.borderless && !c.fullscreen && !c.native)
            ui::toggle("Skip the black bars", &c.skip_bars,
                       "For a picture of another shape than the screen (16:9 on an ultrawide): DLSS 5 and frame "
                       "generation work on the picture only, a lighter load. On some PCs Windows then composes the "
                       "window: G-SYNC cannot follow it and frame generation falls short of double. The menu (Tab) "
                       "says when.");
        ui::toggle("Status HUD", &c.hud,
                   "Shows a small status strip (SDR/HDR, fps, G-SYNC) in the top-left corner. F7 toggles it while "
                   "playing.");
        // NVIDIA RTX Video HDR, in the GPU's video processor (as its super resolution).
        if (!c.hdr_auto && c.hdr && f && std::wstring(vsr_kind(f->gpu)) == L"nvidia")
            ui::toggle("RTX HDR for SDR", &c.rtx_hdr,
                       "With Picture set to HDR: when the console sends SDR, NVIDIA RTX Video HDR turns it into HDR "
                       "and the screen stays in HDR. Glasir tells SDR from HDR by the picture. HDR must be on in "
                       "Windows. Off: everything is shown as HDR.");
        // NVIDIA Reflex, which the frame generation add-on asks the driver for.
        if (f && f->gpu.vendor == kVendorNvidia) {
            const int latency = ui::choice(
                "NVIDIA Reflex", {"Off", "On", "Boost"}, c.low_latency, column(),
                "NVIDIA Reflex's low latency mode for the picture. With frame generation on a GPU that has time to "
                "spare, frames reach the screen a few milliseconds sooner and more evenly. Where DLSS 5 keeps the "
                "GPU busy, or without frame generation, it changes little.\nBoost also keeps the GPU at full clock "
                "speed: more power and heat.");
            if (latency >= 0) c.low_latency = latency;
        }
        ui::divider();
        ui::section("SOUND");
        ui::toggle("Play the card's sound", &c.audio);
        if (c.audio && f) {
            row("Input");
            const std::string own = "The card's own (automatic)";
            const std::string current = c.audio_device.empty() ? own : utf8(c.audio_device);
            if (ui::begin_combo("##audio", current.c_str())) {
                if (ImGui::Selectable(own.c_str(), c.audio_device.empty())) c.audio_device.clear();
                int id = 0;
                for (const auto &a : f->audio) {
                    ImGui::PushID(id++);
                    if (ImGui::Selectable(utf8(a.name).c_str(), a.name == c.audio_device)) c.audio_device = a.name;
                    ImGui::PopID();
                }
                ImGui::EndCombo();
            }
        }
        if (c.audio) {
            ui::toggle("Follow frame generation", &c.audio_auto_delay,
                       "Automatically adds frame generation's pacing delay on top of the audio delay (in the Tab menu "
                       "or glasir.ini) while it is running, and smoothly removes it when it is off. Set your base "
                       "delay with frame generation off so it is not counted twice.");
            if (c.audio_auto_delay && !c.framegen) dim("Not used now: frame generation is off.");
        }
        ui::divider();
        ui::toggle("Open this window when Glasir starts", &c.show);
        if (!c.show) dim("Glasir then plays at once. Hold Shift while starting it to see this window.");
        ui::end_card();

        if (!s.versions.empty()) {
            ImGui::AlignTextToFramePadding();
            dim(s.versions);
            ImGui::SameLine();
            if (ImGui::SmallButton("Download again")) {
                s.action = LauncherAction::Setup;
                s.finished = true;
            }
        }
        if (s.extras && s.extras->bug_report && s.bug) {
            const int state = s.bug->state.load();
            ImGui::AlignTextToFramePadding();
            if (state == BugReport::Saving) {
                dim("Saving a bug report...");
            } else {
                if (ImGui::SmallButton("Save a bug report")) s.bug->start(s.extras->bug_report);
                ImGui::SameLine();
                if (state == BugReport::Saved)
                    dim("Saved in \"Bug reports\" (logs, settings and the PC; no user name).");
                else if (state == BugReport::Failed)
                    dim("Could not save it: " + narrow(s.bug->error));
                else
                    dim("F9 while playing adds pictures of the frames on screen.");
            }
        }
    }
    s.content_height = ImGui::GetCursorPosY() + ImGui::GetStyle().WindowPadding.y;
    ImGui::End();
}

// What changed goes into glasir.ini; what did not stays as the user wrote it.
void save(const std::wstring &path, const Choice &c, const Choice &o, bool nr_gpu) {
    std::vector<SettingValue> v;
    auto num = [](double d) { return d == std::floor(d) ? std::format(L"{:.0f}", d) : std::format(L"{:.3f}", d); };
    if (c.native != o.native)
        v.push_back({L"engine", L"backend", engine_name(c.native ? Settings::Engine::Native : Settings::Engine::Classic)});
    if (c.device != o.device) v.push_back({L"capture", L"device", c.device});
    if (c.width != o.width || c.height != o.height || c.fps != o.fps) {
        v.push_back({L"capture", L"width", std::to_wstring(c.width)});
        v.push_back({L"capture", L"height", std::to_wstring(c.height)});
        v.push_back({L"capture", L"fps", num(c.fps)});
    }
    if (c.hdr_auto != o.hdr_auto || (!c.hdr_auto && c.hdr != o.hdr))
        v.push_back({L"video", L"mode", c.hdr_auto ? L"auto" : c.hdr ? L"hdr" : L"sdr"});
    if (c.rtx_hdr != o.rtx_hdr) v.push_back({L"video", L"rtx_hdr", c.rtx_hdr ? L"1" : L"0"});
    if (c.dlss5 != o.dlss5) v.push_back({L"dlss5", L"enabled", c.dlss5 ? (nr_gpu ? L"auto" : L"on") : L"off"});
    if (c.framegen != o.framegen) v.push_back({L"framegen", L"enabled", c.framegen ? L"1" : L"0"});
    if (c.fast != o.fast) v.push_back({L"framegen", L"quality", c.fast ? L"fast" : L"high"});
    if (c.multiplier != o.multiplier) v.push_back({L"framegen", L"multiplier", std::to_wstring(c.multiplier)});
    if (c.nvidia != o.nvidia) v.push_back({L"framegen", L"method", c.nvidia ? L"nvidia" : L"glasir"});
    if (c.nvidia_quality != o.nvidia_quality)
        v.push_back({L"framegen", L"nvidia_quality", nvidia_quality_name(c.nvidia_quality)});
    if (c.audio != o.audio) v.push_back({L"audio", L"enabled", c.audio ? L"1" : L"0"});
    if (c.audio_device != o.audio_device) v.push_back({L"audio", L"device", c.audio_device});
    if (c.audio_auto_delay != o.audio_auto_delay)
        v.push_back({L"audio", L"auto_delay", c.audio_auto_delay ? L"1" : L"0"});
    if (c.borderless != o.borderless || c.fullscreen != o.fullscreen)
        v.push_back({L"window", L"mode", c.fullscreen ? L"fullscreen" : c.borderless ? L"borderless" : L"windowed"});
    if (c.skip_bars != o.skip_bars) v.push_back({L"window", L"skip_black_bars", c.skip_bars ? L"1" : L"0"});
    if (c.hud != o.hud) v.push_back({L"window", L"hud", c.hud ? L"1" : L"0"});
    if (c.show != o.show) v.push_back({L"launcher", L"show", c.show ? L"1" : L"0"});
    if (c.scaling != o.scaling) v.push_back({L"video", L"scaling", scaling_name(c.scaling)});
    if (c.scaling_quality != o.scaling_quality)
        v.push_back({L"video", L"scaling_quality", scaling_quality_name(c.scaling_quality)});
    if (c.scale_to != o.scale_to) v.push_back({L"video", L"scale_to", scale_to_name(c.scale_to)});
    if (c.sharpen != o.sharpen) v.push_back({L"video", L"sharpen", sharpen_name(c.sharpen)});
    if (c.low_latency != o.low_latency) v.push_back({L"video", L"low_latency", low_latency_name(c.low_latency)});
    if (v.empty()) return;
    save_settings(path, v);
    log(L"launcher: {} setting(s) saved to {}", v.size(), path);
}

// What engine\components.ini says is installed, in a line.
std::string versions_line(const std::wstring &engine_dir) {
    const std::wstring ini = engine_dir + L"\\components.ini";
    auto get = [&](const wchar_t *section, const wchar_t *key) {
        wchar_t value[128] = {};
        GetPrivateProfileStringW(section, key, L"", value, 128, ini.c_str());
        return std::wstring(value);
    };
    std::wstring line;
    auto add = [&](const std::wstring &part) { line += (line.empty() ? L"" : L"  \u00B7  ") + part; };
    std::wstring mpv = get(L"mpv", L"version");
    if (!mpv.empty()) add(L"mpv " + mpv.substr(0, mpv.find(L"-git")));
    if (const std::wstring r = get(L"reshade", L"version"); !r.empty()) add(L"ReShade " + r);
    std::wstring renodx = get(L"dlss5", L"renodx");
    if (!renodx.empty()) add(L"DLSS 5 " + renodx.substr(renodx.find_last_of(L'-') + 1));
    // The native engine's DLSS 5 alone: the runtime's version.
    else if (std::wstring nr = get(L"dlss5", L"dlssnr"); !nr.empty())
        add(L"DLSS 5 " + nr.substr(nr.find_last_of(L'-') + 1));
    return narrow(line);
}

Choice from(const Settings &s) {
    Choice c;
    c.native = s.engine == Settings::Engine::Native;
    c.device = s.device;
    c.width = s.width;
    c.height = s.height;
    c.fps = s.fps;
    c.hdr_auto = s.hdr_auto;
    c.hdr = s.hdr;
    c.rtx_hdr = s.rtx_hdr;
    c.dlss5 = s.dlss5 != Settings::Dlss5::Off;
    c.framegen = s.framegen;
    c.fast = s.framegen_fast;
    c.nvidia = s.framegen_nvidia;
    c.nvidia_quality = s.nvidia_quality;
    c.multiplier = s.framegen_multiplier;
    c.audio = s.audio;
    c.audio_device = s.audio_device;
    c.audio_auto_delay = s.audio_auto_delay;
    c.borderless = s.borderless;
    c.fullscreen = s.fullscreen;
    c.skip_bars = s.skip_black_bars;
    c.hud = s.hud;
    c.show = s.show_launcher;
    c.scaling = s.scaling;
    c.scaling_quality = s.scaling_quality;
    c.scale_to = s.scale_to;
    c.sharpen = s.sharpen;
    c.low_latency = s.low_latency;
    return c;
}

std::string windows_font(const char *file) {
    char dir[MAX_PATH] = {};
    GetWindowsDirectoryA(dir, MAX_PATH);
    const std::string path = std::string(dir) + "\\Fonts\\" + file;
    return GetFileAttributesA(path.c_str()) == INVALID_FILE_ATTRIBUTES ? std::string() : path;
}

}  // namespace

LauncherAction run_launcher(const std::wstring &settings_path, const std::wstring &engine_dir,
                            const LauncherExtras &extras) {
    BugReport bug;  // joined last, after the window is gone
    Settings settings;
    std::wstring error;
    if (!load_settings(settings_path, settings, error)) log(L"launcher: {}", error);  // shown again on Play

    Window w;
    g_window = &w;
    if (!open_window(w)) {
        g_window = nullptr;
        return LauncherAction::Play;  // no window: play as before
    }
    Survey survey;
    survey.start();

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
#ifdef NDEBUG
    io.ConfigDebugHighlightIdConflicts = false;  // a developer's warning, not for players
#endif
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    const std::string font = windows_font("segoeui.ttf");
    if (font.empty() || !io.Fonts->AddFontFromFileTTF(font.c_str())) io.Fonts->AddFontDefault();
    const std::string bold = windows_font("seguisb.ttf");
    if (!bold.empty()) io.Fonts->AddFontFromFileTTF(bold.c_str());
    ImGui_ImplWin32_Init(w.hwnd);
    ImGui_ImplDX11_Init(w.device.Get(), w.context.Get());

    Screen screen{from(settings), from(settings)};
    screen.dlss5_installed = component_installed(engine_dir, Component::Dlss5);
    screen.dlss5_runtime = component_installed(engine_dir, Component::Dlss5Runtime);
    screen.classic_installed =
        component_installed(engine_dir, Component::Mpv) && component_installed(engine_dir, Component::ReShade);
    screen.dlss5_forced = settings.dlss5 == Settings::Dlss5::On;
    screen.vfg_installed = component_installed(engine_dir, Component::Vfg);
    screen.sr_installed = nvidia_sr_installed(engine_dir);
    screen.versions = versions_line(engine_dir);
    for (Component c : {Component::Mpv, Component::ReShade, Component::Dlss5, Component::Dlss5Runtime, Component::Vfg})
        screen.other_versions = screen.other_versions || (component_installed(engine_dir, c) && !component_as_tested(engine_dir, c));
    screen.extras = &extras;
    screen.bug = &bug;
    float style_scale = 0;
    ULONGLONG hdr_checked = 0;

    while (!screen.finished && !w.closed) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (w.closed) break;
        if (IsIconic(w.hwnd)) {
            Sleep(30);
            continue;
        }
        if (w.resize_w && w.resize_h) {
            w.rtv.Reset();
            w.swapchain->ResizeBuffers(0, w.resize_w, w.resize_h, DXGI_FORMAT_UNKNOWN, 0);
            w.resize_w = w.resize_h = 0;
            make_target(w);
        }
        if (style_scale != w.dpi_scale) {
            ui::apply_style(w.dpi_scale * 0.9f, 1.0f);
            style_scale = w.dpi_scale;
        }
        if (survey.done() && !screen.found) screen.found = &survey.found();
        const ULONGLONG tick = GetTickCount64();
        if (!hdr_checked || tick - hdr_checked >= 2000) {
            hdr_checked = tick;
            screen.windows_hdr = window_hdr_state(w.hwnd);
        }

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        draw(screen);
        ImGui::Render();
        // The window takes the height its contents need (up to the screen's).
        RECT client{};
        GetClientRect(w.hwnd, &client);
        const int want = int(std::ceil(screen.content_height));
        if (want > 0 && std::abs(want - int(client.bottom)) > 2) {
            RECT r{0, 0, client.right, want};
            const UINT dpi = GetDpiForWindow(w.hwnd);
            AdjustWindowRectExForDpi(&r, DWORD(GetWindowLongPtrW(w.hwnd, GWL_STYLE)), FALSE, 0, dpi);
            MONITORINFO mi{sizeof(mi)};
            GetMonitorInfoW(MonitorFromWindow(w.hwnd, MONITOR_DEFAULTTONEAREST), &mi);
            RECT now{};
            GetWindowRect(w.hwnd, &now);
            const int height = std::min(int(r.bottom - r.top), int(mi.rcWork.bottom - mi.rcWork.top));
            const int top = std::max(mi.rcWork.top, std::min(now.top, mi.rcWork.bottom - height));
            SetWindowPos(w.hwnd, nullptr, now.left, top, r.right - r.left, height, SWP_NOZORDER | SWP_NOACTIVATE);
        }
        const float clear[4] = {0.06f, 0.06f, 0.07f, 1.0f};
        ID3D11RenderTargetView *target = w.rtv.Get();
        w.context->OMSetRenderTargets(1, &target, nullptr);
        w.context->ClearRenderTargetView(target, clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        w.swapchain->Present(1, 0);
    }

    // Kept for Play, and before setup (the window comes back after it).
    if (screen.finished) save(settings_path, screen.c, screen.original, screen.found && dlss5_gpu(screen.found->gpu));
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    w.rtv.Reset();
    w.swapchain.Reset();
    w.context.Reset();
    w.device.Reset();
    DestroyWindow(w.hwnd);
    g_window = nullptr;
    return screen.finished ? screen.action : LauncherAction::Quit;
}

}  // namespace glasir
