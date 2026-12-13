// SPDX-License-Identifier: MIT
// The native engine's thread of its own (native.h): the window and its
// messages, the presenter, the menu, the keys, the IPC commands, the sound.
// A second thread moves frames from the FrameSlot into the presenter's upload
// ring; the capture thread is Glasir.exe's.
#include "native.h"

#include <share.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <deque>
#include <format>
#include <mutex>
#include <thread>
#include <vector>

#include <imgui.h>
#include <imgui_impl_dx12.h>
#include <imgui_impl_win32.h>

#include "audio_core.h"
#include "audio_engine.h"
#include "display_hdr.h"
#include "ini_edit.h"
#include "ipc_server.h"
#include "log.h"
#include "native_menu.h"
#include "native_util.h"
#include "nv_low_latency.h"
#include "presenter.h"
#include "screenshot.h"
#include "seams.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);

namespace glasir::native {
namespace {

constexpr wchar_t kWindowClass[] = L"GlasirNative";
constexpr double kToastFade = 0.25;  // seconds a toast takes to fade out
constexpr float kPaperNits = 203.0f; // BT.2408's reference white: the menu, and SDR in HDR

double now_seconds() {
    static LARGE_INTEGER freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) / double(freq.QuadPart);
}

std::string windows_font(const char *file) {
    char dir[MAX_PATH];
    const UINT n = GetWindowsDirectoryA(dir, MAX_PATH);
    if (!n || n >= MAX_PATH) return {};
    const std::string path = std::string(dir) + "\\Fonts\\" + file;
    return GetFileAttributesA(path.c_str()) == INVALID_FILE_ATTRIBUTES ? std::string() : path;
}

// logs\audio.log, as glasir_audio.dll writes it for the classic engine.
class AudioLog {
public:
    void open(const std::wstring &path) {
        std::lock_guard<std::mutex> lock(m_);
        if (!path.empty()) file_ = _wfsopen(path.c_str(), L"w", _SH_DENYNO);  // shared: a bug report reads it
    }
    void close() {
        std::lock_guard<std::mutex> lock(m_);
        if (file_) fclose(file_);
        file_ = nullptr;
    }
    void line(const std::string &text) {
        SYSTEMTIME t;
        GetLocalTime(&t);
        std::lock_guard<std::mutex> lock(m_);
        if (!file_) return;
        fprintf(file_, "%02u:%02u:%02u.%03u %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, text.c_str());
        fflush(file_);
    }

private:
    std::mutex m_;
    FILE *file_ = nullptr;
};
AudioLog g_audio_log;

// What the IPC thread may read: copied from the engine's thread.
struct Status {
    UINT64 new_frames = 0, presented = 0, dropped = 0;
    int width = 0, height = 0;
    std::string pixelformat;
    bool hdr = false, output_hdr = false, full_range = false;
    std::string picture = "auto", window = "borderless", colorspace, windows_hdr = "unknown", adapter;
    bool fullscreen = false, tearing = false;
    int volume = 100, boost = 100, delay = 0;
    bool mute = false;
    std::string audio_status = "off";
    std::string audio_stats;
    bool menu = false, hud = false;
    UINT64 menu_frames = 0, hud_frames = 0, toasts = 0;
    std::string toast;
    UINT swap_chains = 0, windows = 0;
    int gsync = -1;
    UINT64 screenshots = 0;
    std::vector<std::string> screenshot_files;
    std::string screenshot_error;
    HWND hwnd = nullptr;
    int client_w = 0, client_h = 0;
    RECT picture_rect{};
    double fps = 0;
};

class Engine {
public:
    Engine(const Config &c, Result &r) : c_(c), r_(r), audio_([](const std::string &t) { g_audio_log.line(t); }) {}
    int run(std::wstring &error);

private:
    // ------------------------------------------------ window
    static LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT on_message(UINT msg, WPARAM wp, LPARAM lp);
    bool create_window(std::wstring &error);
    void place_window();
    void set_mode(bool fullscreen, bool borderless);

    // ------------------------------------------------ what happens
    void act(Action a);
    void toast(const std::string &text, double seconds = 1.5);
    void set_volume(int v, bool say);
    void set_mute(bool m, bool say);
    void set_boost(int b, bool say);
    void set_delay(int d, bool say);
    void update_gain() { audio_.gain = audio::output_gain(volume_, boost_, mute_); }
    void set_picture(Picture p, bool save);
    void follow_picture();
    void screenshot();
    void poll_screenshot();
    void bug_report();
    void run_commands();
    void command(const std::vector<std::string> &w);
    void save(const char *section, const char *key, const std::string &value);
    void open_menu(bool open);
    void render();
    MenuModel model() const;
    void publish();
    std::optional<std::string> property(const std::string &name);
    void periodic();

    const Config &c_;
    Result &r_;
    HWND hwnd_ = nullptr;
    UINT windows_made_ = 0;
    Presenter presenter_;
    PassThroughEnhancer enhancer_;
    PassThroughUpscaler upscaler_;
    PassThroughFrameGenerator framegen_;
    IpcServer ipc_;
    audio::Engine audio_;
    NvLowLatency nv_;
    bool nv_ok_ = false;

    // The frame thread.
    std::thread frames_;
    std::atomic<bool> stop_frames_{false};

    // State, on the engine's thread.
    bool quit_ = false;
    bool fullscreen_ = false, borderless_ = true;
    bool restore_borderless_ = true;  // what leaving full screen goes back to
    RECT windowed_rect_{};  // where the window was, to go back to
    bool resize_pending_ = false;
    UINT pending_w_ = 0, pending_h_ = 0;
    Picture picture_ = Picture::Auto;
    bool shown_hdr_ = false;
    bool picture_by_menu_ = false;
    DisplayHdrState windows_hdr_ = DisplayHdrState::Unknown;
    int volume_ = 100, boost_ = 100, delay_ = 0;
    bool mute_ = false;
    bool hud_ = false;
    bool menu_open_ = false, menu_opened_ = false;
    std::string toast_text_;
    double toast_until_ = 0;
    UINT64 toasts_ = 0, menu_frames_ = 0, hud_frames_ = 0;
    bool screenshot_asked_ = false;
    std::thread shot_thread_;
    std::atomic<bool> shot_saving_{false};
    std::mutex shot_m_;
    std::optional<std::pair<bool, std::string>> shot_done_;  // ok, text: from the saving thread
    std::vector<std::string> shot_files_;
    std::string shot_error_;
    UINT64 shots_ = 0;
    std::thread report_thread_;
    std::atomic<bool> report_running_{false};
    std::mutex report_m_;
    std::optional<std::string> report_done_;
    int gsync_ = -1;
    double last_periodic_ = 0, last_hdr_check_ = 0, fps_since_ = 0, audio_notice_at_ = 0;
    UINT64 fps_frames_ = 0, new_frames_ = 0;
    double fps_ = 0;
    std::string audio_status_ = "off";
    double last_mouse_move_ = 0;
    POINT last_mouse_{-1, -1};
    bool cursor_hidden_ = false;
    RECT picture_rect_{};

    // IPC: commands for the engine's thread, and what it reads.
    std::mutex cmd_m_;
    std::deque<std::vector<std::string>> commands_;
    HANDLE command_event_ = nullptr;
    mutable std::mutex status_m_;
    Status status_;
};

// ---------------------------------------------------------------- window

LRESULT CALLBACK Engine::window_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto *cs = reinterpret_cast<CREATESTRUCTW *>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
    }
    auto *self = reinterpret_cast<Engine *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!self || !self->hwnd_) return DefWindowProcW(hwnd, msg, wp, lp);
    return self->on_message(msg, wp, lp);
}

LRESULT Engine::on_message(UINT msg, WPARAM wp, LPARAM lp) {
    const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool repeat = (lp & (1 << 30)) != 0;
    switch (msg) {
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        if (msg == WM_SYSKEYDOWN && wp == VK_RETURN) {  // Alt+Enter, as games do
            if (!repeat) act(Action::Fullscreen);
            return 0;
        }
        if (menu_open_) {
            if ((wp == VK_TAB || wp == VK_ESCAPE) && !repeat) {
                open_menu(false);
                return 0;
            }
            if (wp == VK_F7 && !repeat) {
                act(Action::Hud);
                return 0;
            }
            break;  // the menu's (Dear ImGui's)
        }
        {
            const Action a = action_for_key(UINT(wp), ctrl);
            const bool repeats = a == Action::VolumeUp || a == Action::VolumeDown || a == Action::BoostUp ||
                                 a == Action::BoostDown || a == Action::DelayUp || a == Action::DelayDown;
            if (a != Action::None) {
                if (!repeat || repeats) act(a);
                return 0;
            }
        }
        if (msg == WM_SYSKEYDOWN) break;  // Alt+F4 and the like
        return 0;
    case WM_LBUTTONDBLCLK:
        if (!menu_open_) {
            act(Action::Fullscreen);
            return 0;
        }
        break;
    case WM_MOUSEWHEEL:
        if (!menu_open_) {
            act(GET_WHEEL_DELTA_WPARAM(wp) > 0 ? Action::VolumeUp : Action::VolumeDown);
            return 0;
        }
        break;
    case WM_MOUSEMOVE: {
        const POINT p{short(LOWORD(lp)), short(HIWORD(lp))};
        if (p.x != last_mouse_.x || p.y != last_mouse_.y) {
            last_mouse_ = p;
            last_mouse_move_ = now_seconds();
            if (cursor_hidden_) {
                cursor_hidden_ = false;
                SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            }
        }
        break;
    }
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT && cursor_hidden_ && !menu_open_) {
            SetCursor(nullptr);
            return TRUE;
        }
        break;
    case WM_SIZE:
        if (wp != SIZE_MINIMIZED) {
            resize_pending_ = true;
            pending_w_ = LOWORD(lp);
            pending_h_ = HIWORD(lp);
        }
        return 0;
    case WM_DISPLAYCHANGE:
    case WM_MOVE:
        last_hdr_check_ = 0;  // which monitor, and its HDR, may have changed
        if (msg == WM_DISPLAYCHANGE && (fullscreen_ || borderless_)) place_window();
        break;
    case WM_ERASEBKGND:
        return 1;
    case WM_CLOSE:
        quit_ = true;
        return 0;
    default:
        break;
    }
    if (menu_open_ && ImGui::GetCurrentContext() && ImGui_ImplWin32_WndProcHandler(hwnd_, msg, wp, lp)) return TRUE;
    return DefWindowProcW(hwnd_, msg, wp, lp);
}

bool Engine::create_window(std::wstring &error) {
    WNDCLASSEXW wc{sizeof(wc)};
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = window_proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    wc.lpszClassName = kWindowClass;
    RegisterClassExW(&wc);  // already registered by an earlier start: fine
    // The window starts small and hidden: place_window() gives it its mode.
    hwnd_ = CreateWindowExW(0, kWindowClass, L"Glasir", WS_POPUP, 0, 0, 640, 360, nullptr, nullptr,
                            wc.hInstance, this);
    if (!hwnd_) {
        error = std::format(L"could not make the window (error {})", GetLastError());
        return false;
    }
    SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    ++windows_made_;
    fullscreen_ = c_.window == WindowMode::Fullscreen;
    borderless_ = c_.window != WindowMode::Windowed;
    restore_borderless_ = borderless_;
    place_window();
    ShowWindow(hwnd_, SW_SHOW);
    SetForegroundWindow(hwnd_);
    return true;
}

// The window in its mode: full screen and borderless over the whole monitor
// it is on, black bars included; a window with a frame around the picture's
// size (as large as fits nine tenths of the work area).
void Engine::place_window() {
    HMONITOR monitor = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTOPRIMARY);
    if (windows_made_ == 1 && !IsWindowVisible(hwnd_)) monitor = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(monitor, &mi);
    if (fullscreen_ || borderless_) {
        SetWindowLongPtrW(hwnd_, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        const RECT &m = mi.rcMonitor;
        SetWindowPos(hwnd_, HWND_TOP, m.left, m.top, m.right - m.left, m.bottom - m.top,
                     SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
        return;
    }
    const DWORD style = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
    SetWindowLongPtrW(hwnd_, GWL_STYLE, style);
    RECT r = windowed_rect_;
    if (r.right <= r.left) {
        const RECT &work = mi.rcWork;
        const UINT ww = UINT((work.right - work.left) * 9 / 10), wh = UINT((work.bottom - work.top) * 9 / 10);
        const RECT fit = fit_picture(ww, wh, c_.layout.width, c_.layout.height);
        LONG cw = fit.right - fit.left, ch = fit.bottom - fit.top;
        if (c_.layout.width <= ww && c_.layout.height <= wh) cw = LONG(c_.layout.width), ch = LONG(c_.layout.height);
        r = RECT{0, 0, cw, ch};
        AdjustWindowRectExForDpi(&r, style, FALSE, 0, GetDpiForWindow(hwnd_));
        const LONG w = r.right - r.left, h = r.bottom - r.top;
        const LONG x = work.left + ((work.right - work.left) - w) / 2, y = work.top + ((work.bottom - work.top) - h) / 2;
        r = RECT{x, y, x + w, y + h};
    }
    SetWindowPos(hwnd_, HWND_NOTOPMOST, r.left, r.top, r.right - r.left, r.bottom - r.top,
                 SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
}

void Engine::set_mode(bool fullscreen, bool borderless) {
    if (fullscreen == fullscreen_ && borderless == borderless_) return;
    if (!fullscreen_ && !borderless_) GetWindowRect(hwnd_, &windowed_rect_);  // leaving the window: kept
    fullscreen_ = fullscreen;
    borderless_ = borderless;
    place_window();
    log(L"native: shown as {}", fullscreen_ ? L"full screen" : borderless_ ? L"borderless" : L"a window");
}

// ---------------------------------------------------------------- actions

void Engine::toast(const std::string &text, double seconds) {
    toast_text_ = text;
    toast_until_ = now_seconds() + seconds;
    ++toasts_;
}

void Engine::save(const char *section, const char *key, const std::string &value) {
    if (c_.settings_path.empty()) return;
    if (!ini_save_values(c_.settings_path, {{section, key, value}}))
        log(L"native: could not save {}.{} to glasir.ini", widen(section), widen(key));
}

void Engine::set_volume(int v, bool say) {
    volume_ = std::clamp(v, 0, 100);
    update_gain();
    if (say) toast(std::format("Volume: {}%", volume_));
}

void Engine::set_mute(bool m, bool say) {
    mute_ = m;
    update_gain();
    if (say) toast(mute_ ? "Mute" : "Sound on");
}

void Engine::set_boost(int b, bool say) {
    boost_ = std::clamp(b, 100, 400);
    update_gain();
    g_audio_log.line(std::format("audio boost {}%", boost_));
    if (say) toast(std::format("Audio boost: {}%", boost_));
}

void Engine::set_delay(int d, bool say) {
    delay_ = std::clamp(d, 0, audio::kMaxDelayMs);
    audio_.delay_ms = delay_;
    g_audio_log.line(std::format("audio delay {} ms", delay_));
    if (say) toast(std::format("Audio delay: {} ms", delay_));
}

void Engine::open_menu(bool open) {
    if (open == menu_open_) return;
    menu_open_ = open;
    menu_opened_ = open;
    if (open) {
        ImGui::GetIO().ClearInputKeys();
        if (cursor_hidden_) {
            cursor_hidden_ = false;
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
        }
    } else {
        ImGui::GetIO().ClearEventsQueue();
        ImGui::GetIO().ClearInputKeys();
    }
    log(L"Glasir menu: {}{}", open ? L"open" : L"closed",
        open ? L"" : std::format(L" (drawn on {} frames)", menu_frames_));
}

void Engine::act(Action a) {
    switch (a) {
    case Action::Fullscreen:
        // As mpv's f: full screen, and back to what it came from.
        if (fullscreen_) {
            set_mode(false, restore_borderless_);
        } else {
            restore_borderless_ = borderless_;
            set_mode(true, true);
        }
        break;
    case Action::Screenshot: screenshot(); break;
    case Action::Quit: quit_ = true; break;
    case Action::VolumeUp: set_volume(volume_ + 5, true); break;
    case Action::VolumeDown: set_volume(volume_ - 5, true); break;
    case Action::Mute: set_mute(!mute_, true); break;
    case Action::BoostUp: set_boost(boost_ + 25, true); break;
    case Action::BoostDown: set_boost(boost_ - 25, true); break;
    case Action::DelayUp: set_delay(delay_ + 10, true); break;
    case Action::DelayDown: set_delay(delay_ - 10, true); break;
    case Action::AudioRestart:
        if (!c_.audio_device.empty()) {
            toast("Audio: restarting");
            audio_.start(narrow(c_.audio_device), c_.audio_min_period);
        }
        break;
    case Action::Menu: open_menu(!menu_open_); break;
    case Action::Hud:
        hud_ = !hud_;
        save("window", "hud", hud_ ? "1" : "0");
        toast(hud_ ? "HUD on" : "HUD off", 1.0);
        break;
    case Action::Dlss5: toast("DLSS 5 is not in the native engine yet", 2.5); break;
    case Action::FrameGen: toast("Frame generation is not in the native engine yet", 2.5); break;
    case Action::BugReport: bug_report(); break;
    case Action::None: break;
    }
}

// ---------------------------------------------------------------- picture

// What the frames are shown as: a 10-bit capture as the mode says (Automatic:
// as the signal turns out to be), anything else SDR. Switched between two
// presents: the shader's colour maths, the swap chain's colour space and its
// HDR10 metadata; the window and the swap chain stay.
void Engine::follow_picture() {
    bool want = false;
    if (c_.live) {
        if (picture_ == Picture::Auto) {
            want = shown_hdr_;
            if (c_.signal) {
                const Signal found = c_.signal->found.load();
                if (found != Signal::Unknown) {
                    want = found == Signal::Hdr;
                    r_.found_hdr = want;
                }
            }
        } else {
            want = picture_ == Picture::Hdr;
        }
    }
    const DisplayHdrState state = window_hdr_state(hwnd_);
    const bool display_changed = state != windows_hdr_;
    if (want == shown_hdr_ && !display_changed) return;
    windows_hdr_ = state;
    if (want != shown_hdr_) {
        if (!picture_by_menu_)
            toast(want ? "HDR signal: showing HDR" : "SDR signal: showing SDR", 4.0);
        log(L"picture: {} now ({})", want ? L"HDR" : L"SDR",
            picture_by_menu_ ? L"the menu" : want ? L"the signal is HDR" : L"the signal is SDR");
    }
    picture_by_menu_ = false;
    shown_hdr_ = want;
    const bool out = presenter_.set_output(want, c_.hdr_peak_nits);
    log(L"native: swap chain {} ({}){}", out ? L"HDR10" : L"SDR", presenter_.color_space_name(),
        want && !out ? L": HDR is tone-mapped, Windows HDR is off on this display" : L"");
}

void Engine::set_picture(Picture p, bool keep) {
    if (keep) save("video", "mode", p == Picture::Auto ? "auto" : p == Picture::Hdr ? "hdr" : "sdr");
    if (!c_.live) {
        // An 8-bit capture: the card has to be opened in another mode.
        if (p != picture_) {
            log(L"picture: starting again for another mode of the card");
            r_.restart = true;
            quit_ = true;
        }
        return;
    }
    picture_ = p;
    picture_by_menu_ = true;
    follow_picture();
    picture_by_menu_ = false;
}

// ---------------------------------------------------------------- screenshot

void Engine::screenshot() {
    if (screenshot_asked_ || presenter_.readback_busy() || shot_saving_) {
        toast("Screenshot: still saving the last one");
        return;
    }
    screenshot_asked_ = true;
}

void Engine::poll_screenshot() {
    Readback rb;
    if (presenter_.take_readback(rb)) {
        overlay::shot::Frame f;
        f.width = rb.width;
        f.height = rb.height;
        f.format = DXGI_FORMAT_R10G10B10A2_UNORM;
        f.encoding = rb.hdr ? overlay::Encoding::Pq : overlay::Encoding::Sdr;
        f.pixels = std::move(rb.pixels);
        SYSTEMTIME t;
        GetLocalTime(&t);
        const std::wstring stem = std::format(L"Glasir_{:04}-{:02}-{:02}_{:02}{:02}{:02}", t.wYear, t.wMonth, t.wDay,
                                              t.wHour, t.wMinute, t.wSecond);
        if (shot_thread_.joinable()) shot_thread_.join();
        shot_saving_ = true;
        shot_thread_ = std::thread([this, f = std::move(f), stem] {
            CreateDirectoryW(c_.screenshot_dir.c_str(), nullptr);
            std::vector<std::wstring> files;
            std::string error;
            const bool ok = overlay::shot::save(f, c_.screenshot_dir, stem, files, error);
            std::string text;
            for (const auto &file : files) text += (text.empty() ? "" : "|") + narrow(file);
            std::lock_guard<std::mutex> lock(shot_m_);
            shot_done_ = std::make_pair(ok, ok ? text : error);
            shot_saving_ = false;
        });
    }
    std::optional<std::pair<bool, std::string>> done;
    {
        std::lock_guard<std::mutex> lock(shot_m_);
        done.swap(shot_done_);
    }
    if (!done) return;
    if (done->first) {
        ++shots_;
        shot_files_.clear();
        shot_error_.clear();
        for (size_t at = 0; at <= done->second.size();) {
            const size_t bar = std::min(done->second.find('|', at), done->second.size());
            if (bar > at) shot_files_.push_back(done->second.substr(at, bar - at));
            at = bar + 1;
        }
        log(L"Glasir screenshot: saved {}", widen(done->second));
        toast("Screenshot saved");
    } else {
        shot_error_ = done->second;
        log(L"Glasir screenshot: failed: {}", widen(done->second));
        toast("Screenshot failed, see logs\\glasir.log");
    }
}

// ---------------------------------------------------------------- bug report

void Engine::bug_report() {
    if (!c_.bug_report) return;
    if (report_running_) {
        toast("Bug report: still saving the last one");
        return;
    }
    if (report_thread_.joinable()) report_thread_.join();
    report_running_ = true;
    toast("Saving a bug report...", 2.0);
    report_thread_ = std::thread([this] {
        const std::wstring text = c_.bug_report();
        std::lock_guard<std::mutex> lock(report_m_);
        report_done_ = narrow(text);
        report_running_ = false;
    });
}

// ---------------------------------------------------------------- IPC

void Engine::run_commands() {
    std::deque<std::vector<std::string>> todo;
    {
        std::lock_guard<std::mutex> lock(cmd_m_);
        todo.swap(commands_);
    }
    for (const auto &w : todo) command(w);
}

void Engine::command(const std::vector<std::string> &w) {
    auto arg = [&](size_t i) { return i < w.size() ? w[i] : std::string(); };
    auto yes = [](const std::string &v) { return v == "yes" || v == "1" || v == "true" || v == "on"; };
    const std::string &what = w[0];
    if (what == "quit" || what == "quit-watch-later" || what == "stop") {
        quit_ = true;
    } else if (what == "keypress" || what == "keydown") {
        act(action_for_name(arg(1)));
    } else if (what == "screenshot") {
        screenshot();
    } else if (what == "set_property" || what == "set") {
        const std::string name = arg(1), value = arg(2);
        if (name == "volume") set_volume(int(std::lround(std::atof(value.c_str()))), false);
        else if (name == "mute") set_mute(yes(value), false);
        else if (name == "fullscreen") yes(value) ? act(fullscreen_ ? Action::None : Action::Fullscreen)
                                                  : act(fullscreen_ ? Action::Fullscreen : Action::None);
        else if (name == "geometry") {
            // WxH: the window's client size (mpv's geometry, as the tools use it).
            int gw = 0, gh = 0;
            if (sscanf_s(value.c_str(), "%dx%d", &gw, &gh) == 2 && gw > 0 && gh > 0) {
                set_mode(false, false);
                RECT r{0, 0, gw, gh};
                AdjustWindowRectExForDpi(&r, DWORD(GetWindowLongPtrW(hwnd_, GWL_STYLE)), FALSE, 0, GetDpiForWindow(hwnd_));
                SetWindowPos(hwnd_, nullptr, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER);
            }
        }
    } else if (what == "add" && arg(1) == "volume") {
        set_volume(volume_ + int(std::lround(std::atof(arg(2).c_str()))), false);
    } else if (what == "cycle" && arg(1) == "mute") {
        set_mute(!mute_, true);
    } else if (what == "cycle" && arg(1) == "fullscreen") {
        act(Action::Fullscreen);
    } else if (what == "script-message" || what == "script-message-to") {
        const size_t at = what == "script-message" ? 1 : 2;
        const std::string m = arg(at), a = arg(at + 1);
        if (m == "glasir-window") {
            if (a == "fullscreen") set_mode(true, true);
            else if (a == "borderless") set_mode(false, true);
            else if (a == "windowed") set_mode(false, false);
            else if (a == "again") place_window();
        } else if (m == "glasir-signal" || m == "glasir-picture") {
            // glasir-signal: the picture as said, not kept (tests); glasir-picture: as the menu's Picture.
            const Picture p = a == "hdr" ? Picture::Hdr : a == "sdr" ? Picture::Sdr : Picture::Auto;
            set_picture(p, m == "glasir-picture");
        } else if (m == "glasir-toast") {
            const double ms = std::atof(arg(at + 2).c_str());
            toast(a, ms > 0 ? std::max(0.5, ms / 1000.0) : 1.5);
        } else if (m == "glasir-screenshot") {
            screenshot();
        } else if (m == "glasir-menu") {
            open_menu(a == "toggle" ? !menu_open_ : a != "close");
        } else if (m == "glasir-hud") {
            const bool on = a == "toggle" ? !hud_ : yes(a);
            if (on != hud_) act(Action::Hud);
        } else if (m == "glasir-audio-delay") {
            set_delay(adjust(delay_, a), arg(at + 2) != "quiet");
        } else if (m == "glasir-audio-boost") {
            set_boost(adjust(boost_, a), arg(at + 2) != "quiet");
        } else if (m == "glasir-audio-restart") {
            act(Action::AudioRestart);
        }
    }
}

// What the tools ask (on the IPC thread): from the last copy of the state.
std::optional<std::string> Engine::property(const std::string &name) {
    Status s;
    {
        std::lock_guard<std::mutex> lock(status_m_);
        s = status_;
    }
    auto str = [](const std::string &v) { return json_string(v); };
    auto num = [](double v) { return std::format("{}", v); };
    auto flag = [](bool v) { return std::string(v ? "true" : "false"); };
    const std::string gamma = s.hdr ? "pq" : "bt.1886";
    const std::string matrix = s.hdr ? "bt.2020-ncl" : "bt.709";
    const std::string levels = s.full_range ? "full" : "limited";
    const std::string primaries = s.hdr ? "bt.2020" : "bt.709";
    if (name == "pid") return num(GetCurrentProcessId());
    if (name == "estimated-frame-number") return num(double(s.new_frames));
    if (name == "frame-drop-count") return num(double(s.dropped));
    if (name == "estimated-display-fps" || name == "estimated-vf-fps") return num(s.fps);
    if (name == "video-params")
        return std::format("{{\"w\":{},\"h\":{},\"pixelformat\":{},\"colormatrix\":{},\"colorlevels\":{},\"gamma\":{},"
                           "\"primaries\":{}}}",
                           s.width, s.height, str(s.pixelformat), str(matrix), str(levels), str(gamma), str(primaries));
    if (name == "video-out-params")
        return std::format("{{\"w\":{},\"h\":{},\"colormatrix\":{},\"colorlevels\":{},\"gamma\":{},\"primaries\":{}}}",
                           s.width, s.height, str(matrix), str(levels), str(gamma), str(primaries));
    if (name == "video-out-params/gamma") return str(gamma);
    if (name == "video-out-params/primaries") return str(primaries);
    if (name == "target-colorspace-hint") return flag(s.output_hdr);
    if (name == "volume") return num(s.volume);
    if (name == "mute") return flag(s.mute);
    if (name == "fullscreen") return flag(s.fullscreen);
    if (name == "window-id") return num(double(reinterpret_cast<UINT_PTR>(s.hwnd)));
    if (name == "osd-dimensions")
        return std::format("{{\"w\":{},\"h\":{},\"ml\":{},\"mt\":{},\"mr\":{},\"mb\":{}}}", s.client_w, s.client_h,
                           s.picture_rect.left, s.picture_rect.top, s.client_w - s.picture_rect.right,
                           s.client_h - s.picture_rect.bottom);
    if (name == "vf") return std::string("[]");
    const std::string user = "user-data/glasir/";
    if (name.rfind(user, 0) != 0) return std::nullopt;
    const std::string key = name.substr(user.size());
    if (key == "engine") return str("native");
    if (key == "signal") return str(s.hdr ? "hdr" : "sdr");
    if (key == "picture") return str(s.picture);
    if (key == "output") return str(s.output_hdr ? "hdr10" : "sdr");
    if (key == "colorspace") return str(s.colorspace);
    if (key == "swapchains") return num(s.swap_chains);
    if (key == "windows") return num(s.windows);
    if (key == "presented") return num(double(s.presented));
    if (key == "fps") return num(s.fps);
    if (key == "menu") return str(s.menu ? "open" : "closed");
    if (key == "menu-frames") return num(double(s.menu_frames));
    if (key == "hud") return str(s.hud ? "1" : "0");
    if (key == "hud-frames") return num(double(s.hud_frames));
    if (key == "toast") return str(s.toast);
    if (key == "toasts") return num(double(s.toasts));
    if (key == "window") return str(s.window);
    if (key == "screenshots") return num(double(s.screenshots));
    if (key == "screenshot") {
        std::string out = "[";
        for (size_t i = 0; i < s.screenshot_files.size(); ++i) out += (i ? "," : "") + str(s.screenshot_files[i]);
        return out + "]";
    }
    if (key == "screenshot-error") return str(s.screenshot_error);
    if (key == "gsync") return num(s.gsync);
    if (key == "tearing") return flag(s.tearing);
    if (key == "adapter") return str(s.adapter);
    if (key == "windows-hdr") return str(s.windows_hdr);
    if (key == "audio-status") return str(s.audio_status);
    if (key == "audio-stats") return str(s.audio_stats);
    if (key == "audio-boost") return str(std::to_string(s.boost));
    if (key == "audio-delay") return str(std::to_string(s.delay));
    if (key == "audio-auto-delay") return str("0");
    if (key == "enhancer") return str(enhancer_.name());
    if (key == "upscaler") return str(upscaler_.name());
    if (key == "framegen") return str(framegen_.name());
    return std::nullopt;
}

void Engine::publish() {
    RECT client{};
    GetClientRect(hwnd_, &client);
    UINT64 slot_published = 0, slot_dropped = 0;
    if (c_.slot) c_.slot->counts(slot_published, slot_dropped);
    std::lock_guard<std::mutex> lock(status_m_);
    Status &s = status_;
    s.new_frames = new_frames_;
    s.presented = presenter_.presented();
    s.dropped = slot_dropped + presenter_.dropped_uploads();
    s.width = int(c_.layout.width);
    s.height = int(c_.layout.height);
    s.pixelformat = narrow(mpv_format_name(c_.layout.format));
    s.hdr = shown_hdr_;
    s.output_hdr = presenter_.output_hdr();
    s.full_range = c_.sdr_full_range && !shown_hdr_;
    s.picture = picture_ == Picture::Auto ? "auto" : picture_ == Picture::Hdr ? "hdr" : "sdr";
    s.window = fullscreen_ ? "fullscreen" : borderless_ ? "borderless" : "windowed";
    s.fullscreen = fullscreen_;
    s.colorspace = narrow(presenter_.color_space_name());
    s.windows_hdr = display_hdr_name(windows_hdr_);
    s.adapter = narrow(presenter_.adapter_name());
    s.tearing = presenter_.tearing();
    s.volume = volume_;
    s.boost = boost_;
    s.delay = delay_;
    s.mute = mute_;
    s.audio_status = audio_status_;
    s.audio_stats = c_.audio_device.empty()
                        ? std::string()
                        : std::format("queue={:.1f}ms underruns={} dropped={}", audio_.queue_ms.load(),
                                      audio_.underruns.load(), audio_.dropped.load());
    s.menu = menu_open_;
    s.hud = hud_;
    s.menu_frames = menu_frames_;
    s.hud_frames = hud_frames_;
    s.toasts = toasts_;
    s.toast = toast_text_;
    s.swap_chains = presenter_.swap_chains_created();
    s.windows = windows_made_;
    s.gsync = gsync_;
    s.screenshots = shots_;
    s.screenshot_files = shot_files_;
    s.screenshot_error = shot_error_;
    s.hwnd = hwnd_;
    s.client_w = client.right;
    s.client_h = client.bottom;
    s.picture_rect = picture_rect_;
    s.fps = fps_;
}

// ---------------------------------------------------------------- frame

MenuModel Engine::model() const {
    MenuModel m;
    m.video_w = int(c_.layout.width);
    m.video_h = int(c_.layout.height);
    m.place_w = picture_rect_.right - picture_rect_.left;
    m.place_h = picture_rect_.bottom - picture_rect_.top;
    m.hdr = shown_hdr_;
    m.picture = int(picture_);
    m.live = c_.live;
    m.hdr_available = c_.hdr_available;
    m.output_hdr = presenter_.output_hdr();
    m.windows_hdr_off = shown_hdr_ && !m.output_hdr;
    m.fps = fps_;
    m.gsync = gsync_;
    m.fullscreen = fullscreen_;
    m.borderless = borderless_;
    m.audio = !c_.audio_device.empty() && audio_status_.rfind("error", 0) != 0;
    m.volume = volume_;
    m.boost = boost_;
    m.delay = delay_;
    m.mute = mute_;
    m.hud = hud_;
    return m;
}

void Engine::render() {
    if (resize_pending_) {
        resize_pending_ = false;
        presenter_.resize(pending_w_, pending_h_);
    }
    picture_rect_ = fit_picture(presenter_.width(), presenter_.height(), c_.layout.width, c_.layout.height);
    const double now = now_seconds();
    const bool toast_on = now < toast_until_;
    const bool hud_on = hud_ && !menu_open_;
    const float scale = std::max(0.5f, presenter_.height() / 1080.0f);
    MenuChanges changes;
    bool ui_drawn = false;

    Presenter::Frame f;
    f.picture = picture_rect_;
    f.source_hdr = shown_hdr_;
    f.full_range = c_.sdr_full_range && !shown_hdr_;
    f.paper_white = kPaperNits;
    f.screenshot = screenshot_asked_;
    if (menu_open_ || toast_on || hud_on) {
        f.overlay = [&](int pass, RECT &scissor) -> ImDrawData * {
            if (pass == 0 && !(menu_open_ || toast_on)) return nullptr;
            if (pass == 1 && !hud_on) return nullptr;
            ImGui_ImplDX12_NewFrame();
            ImGui_ImplWin32_NewFrame();
            static float styled = 0;
            if (styled != scale) {
                apply_style(scale);
                styled = scale;
            }
            ImGui::NewFrame();
            if (pass == 0) {
                if (menu_open_) {
                    draw_menu(model(), changes, scale, menu_opened_);
                    menu_opened_ = false;
                    ++menu_frames_;
                }
                if (toast_on) {
                    const float alpha = float(std::clamp((toast_until_ - now) / kToastFade, 0.0, 1.0));
                    draw_toast(toast_text_, alpha, scale);
                }
            } else {
                scissor = draw_hud(status_line(model()), scale, presenter_.width(), presenter_.height());
                ++hud_frames_;
            }
            ImGui::Render();
            ui_drawn = true;
            return ImGui::GetDrawData();
        };
    }
    bool new_frame = false;
    const HRESULT hr = presenter_.render(f, new_frame);
    if (f.screenshot) screenshot_asked_ = false;
    if (FAILED(hr)) {
        static HRESULT logged = S_OK;
        if (hr != logged) log(L"native: present failed ({})", hresult_text(hr));
        logged = hr;
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
            log(L"native: the GPU was lost (removed {}): closing",
                hresult_text(presenter_.device() ? presenter_.device()->GetDeviceRemovedReason() : hr));
            quit_ = true;
        }
    }
    if (new_frame) {
        ++new_frames_;
        ++fps_frames_;
    }
    (void)ui_drawn;

    // What the menu changed, applied after its frame.
    if (changes.volume) set_volume(*changes.volume, false);
    if (changes.mute) set_mute(*changes.mute, false);
    if (changes.boost) set_boost(*changes.boost, false);
    if (changes.delay) set_delay(*changes.delay, false);
    if (changes.hud) {
        hud_ = *changes.hud;
        save("window", "hud", hud_ ? "1" : "0");
    }
    if (changes.show_as) {
        static const char *const kModes[] = {"fullscreen", "borderless", "windowed"};
        const int a = *changes.show_as;
        if (a == 0) {
            restore_borderless_ = true;
            set_mode(true, true);
        } else {
            set_mode(false, a == 1);
        }
        save("window", "mode", kModes[a]);
    }
    if (changes.picture) set_picture(Picture(*changes.picture), true);
    if (changes.close) open_menu(false);
    if (changes.quit) quit_ = true;
}

void Engine::periodic() {
    const double now = now_seconds();
    // The signal's verdict at once (an atomic), Windows HDR's state (a query
    // of the display) every 2 s.
    bool signal_moved = false;
    if (c_.live && c_.signal && picture_ == Picture::Auto) {
        const Signal found = c_.signal->found.load();
        signal_moved = found != Signal::Unknown && (found == Signal::Hdr) != shown_hdr_;
    }
    if (signal_moved || now - last_hdr_check_ >= 2.0) {
        last_hdr_check_ = now;
        follow_picture();  // also when Windows HDR was switched (Win+Alt+B)
    }
    if (now - fps_since_ >= 1.0) {
        fps_ = fps_since_ > 0 ? fps_frames_ / (now - fps_since_) : 0;
        fps_frames_ = 0;
        fps_since_ = now;
    }
    if (now - last_periodic_ >= 0.5) {
        last_periodic_ = now;
        if (nv_ok_) {
            NvLowLatency::Status st;
            const int g = nv_.status(presenter_.device(), st) ? (st.vrr ? 1 : 0) : -1;
            if (g != gsync_ && g >= 0) log(L"native: G-SYNC {} for the window", g ? L"on" : L"off");
            gsync_ = g;
        }
        const std::string status = c_.audio_device.empty() ? "off" : audio_.status();
        if (status != audio_status_) {
            if (status.rfind("error:", 0) == 0) toast("Audio " + status, 8.0);
            audio_status_ = status;
        }
        if (audio_notice_at_ > 0 && now >= audio_notice_at_) {
            audio_notice_at_ = 0;
            toast("No sound: the capture card's audio input was not found. Set [audio] device in glasir.ini.", 8.0);
        }
        std::optional<std::string> report;
        {
            std::lock_guard<std::mutex> lock(report_m_);
            report.swap(report_done_);
        }
        if (report) toast(*report, 4.0);
    }
    // The cursor goes after a second without moving, over the picture shown full screen.
    const bool hide = !menu_open_ && (fullscreen_ || borderless_) && now - last_mouse_move_ > 1.0 &&
                      GetForegroundWindow() == hwnd_;
    if (hide && !cursor_hidden_) {
        POINT p;
        RECT r;
        GetCursorPos(&p);
        GetWindowRect(hwnd_, &r);
        if (PtInRect(&r, p)) {
            cursor_hidden_ = true;
            SetCursor(nullptr);
        }
    }
}

int Engine::run(std::wstring &error) {
    if (!c_.slot) {
        error = L"no source";
        return 1;
    }
    picture_ = c_.picture;
    shown_hdr_ = c_.live && c_.start_hdr;
    volume_ = std::clamp(c_.volume, 0, 100);
    boost_ = std::clamp(c_.boost, 100, 400);
    delay_ = std::clamp(c_.audio_delay_ms, 0, audio::kMaxDelayMs);
    hud_ = c_.hud;
    if (!create_window(error)) return 1;
    std::wstring why;
    if (!presenter_.init(hwnd_, c_.layout, why)) {
        error = L"The native engine could not start Direct3D 12: " + why + L". Set engine.backend = classic.";
        DestroyWindow(hwnd_);
        return 1;
    }
    windows_hdr_ = window_hdr_state(hwnd_);
    const bool out = presenter_.set_output(shown_hdr_, c_.hdr_peak_nits);
    log(L"native: picture {} {}x{} @ {:.3f} from \"{}\", shown as {}; swap chain {} ({}); Windows HDR {}",
        format_name(c_.layout.format), c_.layout.width, c_.layout.height, c_.fps, c_.source_name,
        shown_hdr_ ? L"HDR" : L"SDR", out ? L"HDR10" : L"SDR", presenter_.color_space_name(),
        widen(display_hdr_name(windows_hdr_)));
    log(L"native: stages: enhancer {}, upscaler {}, frame generation {} (phase 1: none of them changes the picture)",
        widen(enhancer_.name()), widen(upscaler_.name()), widen(framegen_.name()));
    nv_ok_ = nv_.load();

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    const std::string font = windows_font("segoeui.ttf");
    if (font.empty() || !io.Fonts->AddFontFromFileTTF(font.c_str())) io.Fonts->AddFontDefault();
    const std::string bold = windows_font("seguisb.ttf");
    if (!bold.empty()) io.Fonts->AddFontFromFileTTF(bold.c_str());
    ImGui_ImplWin32_Init(hwnd_);
    if (!presenter_.imgui_init()) log(L"native: the menu's renderer could not start: no menu or toasts");

    // Sound.
    g_audio_log.open(c_.audio_log);
    audio_.delay_ms = delay_;
    update_gain();
    if (c_.audio_device.empty()) {
        g_audio_log.line("audio off (no device)");
        if (c_.audio_missing) audio_notice_at_ = now_seconds() + 4.0;
    } else {
        audio_.start(narrow(c_.audio_device), c_.audio_min_period);
    }

    // IPC.
    command_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    publish();
    IpcHandler handler;
    handler.get_property = [this](const std::string &name) { return property(name); };
    handler.command = [this](const std::vector<std::string> &w) {
        static const char *const kKnown[] = {"quit", "quit-watch-later", "stop", "keypress", "keydown", "screenshot",
                                             "set_property", "set", "add", "cycle", "script-message",
                                             "script-message-to"};
        if (std::none_of(std::begin(kKnown), std::end(kKnown), [&](const char *k) { return w[0] == k; })) return false;
        {
            std::lock_guard<std::mutex> lock(cmd_m_);
            commands_.push_back(w);
        }
        SetEvent(command_event_);
        return true;
    };
    if (!c_.ipc_pipe.empty()) ipc_.start(c_.ipc_pipe, std::move(handler));

    // Frames: the FrameSlot into the upload ring.
    frames_ = std::thread([this] {
        while (!stop_frames_) {
            const std::vector<BYTE> *frame = c_.slot->take(100);
            if (!frame) {
                if (c_.slot->stopped()) return;
                continue;
            }
            presenter_.write_frame(frame->data(), frame->size());
        }
    });

    // The loop: a frame, a message, an IPC command, or another Glasir.
    double last_present = 0;
    bool source_ended = false;
    while (!quit_) {
        HANDLE handles[] = {presenter_.frame_event(), command_event_, c_.quit_event};
        const DWORD count = c_.quit_event ? 3 : 2;
        const double now = now_seconds();
        const bool animating = menu_open_ || now < toast_until_ + 0.05 || screenshot_asked_;
        const DWORD timeout = animating ? 8 : 100;
        const DWORD w = MsgWaitForMultipleObjectsEx(count, handles, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) quit_ = true;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (c_.quit_event && WaitForSingleObject(c_.quit_event, 0) == WAIT_OBJECT_0) {
            log(L"another Glasir started: closing");
            r_.quit_by_other = true;
            break;
        }
        run_commands();
        if (quit_) break;
        if (c_.slot->stopped() && !source_ended) {
            source_ended = true;
            log(L"native: the source ended");
            quit_ = true;
            break;
        }
        periodic();
        poll_screenshot();
        // Present on a new frame; while the menu, a toast or a screenshot is
        // on, at least every 16 ms (a still picture with dedup sends nothing);
        // the HUD's numbers twice a second; otherwise nothing changes.
        const bool frame = w == WAIT_OBJECT_0;
        const double since = now_seconds() - last_present;
        if (frame || resize_pending_ || (animating && since >= 0.016) || (hud_ && since >= 0.5) || last_present == 0) {
            render();
            last_present = now_seconds();
        }
        publish();
    }

    // Closing: frames, IPC, sound, the menu's renderer, the presenter, the window.
    stop_frames_ = true;
    if (frames_.joinable()) frames_.join();
    ipc_.stop();
    audio_.halt();
    g_audio_log.line(std::format("audio closed: {} underruns, {} samples dropped", audio_.underruns.load(),
                                 audio_.dropped.load()));
    g_audio_log.close();
    if (shot_thread_.joinable()) shot_thread_.join();
    if (report_thread_.joinable()) report_thread_.join();
    poll_screenshot();
    presenter_.imgui_shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    r_.presented = presenter_.presented();
    r_.new_frames = new_frames_;
    log(L"native: {} frames presented, {} new frames shown, {} swap chain(s), {} window(s), {} dropped on upload",
        presenter_.presented(), new_frames_, presenter_.swap_chains_created(), windows_made_,
        presenter_.dropped_uploads());
    presenter_.shutdown();
    if (command_event_) CloseHandle(command_event_);
    command_event_ = nullptr;
    HWND hwnd = hwnd_;
    hwnd_ = nullptr;
    DestroyWindow(hwnd);

    // What was changed while playing is kept for next time (mute is not: a
    // muted start would be a surprise), as the classic engine keeps it.
    std::vector<IniValue> values;
    if (volume_ != c_.volume) values.push_back({"audio", "volume", std::to_string(volume_)});
    if (boost_ != c_.boost) values.push_back({"audio", "boost", std::to_string(boost_)});
    if (delay_ != c_.audio_delay_ms) values.push_back({"audio", "delay_ms", std::to_string(delay_)});
    for (const auto &v : values)
        log(L"keeping audio.{} = {} in {}", widen(v.key), widen(v.value), c_.settings_path);
    if (!values.empty() && !c_.settings_path.empty()) ini_save_values(c_.settings_path, values);
    return 0;
}

}  // namespace

int run(const Config &config, Result &result, std::wstring &error) {
    Engine engine(config, result);
    return engine.run(error);
}

}  // namespace glasir::native
