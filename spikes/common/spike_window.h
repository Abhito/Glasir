// SPDX-License-Identifier: MIT
// A borderless window over the whole monitor an adapter drives first, into
// the foreground without sending input; pacing to a clock.
#pragma once
#include "spike_common.h"

namespace spike {

inline bool g_quit = false;
inline const char *g_quit_reason = "";

inline LRESULT CALLBACK spike_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE) g_quit = true, g_quit_reason = "Esc pressed";
        return 0;
    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN:
        g_quit = true, g_quit_reason = "mouse click";
        return 0;
    case WM_CLOSE:
        g_quit = true, g_quit_reason = "WM_CLOSE";
        return 0;
    case WM_SETCURSOR:
        SetCursor(nullptr);
        return TRUE;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// Borrow the foreground thread's input state for the call: no keystroke is sent.
inline bool take_foreground(HWND hwnd) {
    const HWND fg = GetForegroundWindow();
    const DWORD fg_thread = fg ? GetWindowThreadProcessId(fg, nullptr) : 0, me = GetCurrentThreadId();
    if (fg_thread && fg_thread != me) AttachThreadInput(me, fg_thread, TRUE);
    BringWindowToTop(hwnd);
    SetForegroundWindow(hwnd);
    SetFocus(hwnd);
    if (fg_thread && fg_thread != me) AttachThreadInput(me, fg_thread, FALSE);
    return GetForegroundWindow() == hwnd;
}

inline void pump_messages() {
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

inline void wait_until(double t_ms) {
    // One timer per thread: two threads setting one timer leave one of them waiting for ever.
    thread_local HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    const double left = t_ms - now_ms();
    if (left > 1.5) {
        LARGE_INTEGER due;
        due.QuadPart = -LONGLONG((left - 1.0) * 10000.0);
        SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
        WaitForSingleObject(timer, INFINITE);
    }
    while (now_ms() < t_ms) YieldProcessor();
}

struct MonitorWindow {
    HWND hwnd = nullptr;
    RECT mon{};
    UINT w = 0, h = 0;
    bool windows_hdr = false, front = false;
    RECT full{}, picture{};  // the whole client area, and the centred 16:9 rectangle

    void create(IDXGIAdapter1 *adapter, const wchar_t *title) {
        ComPtr<IDXGIOutput> output;
        adapter->EnumOutputs(0, &output);
        ComPtr<IDXGIOutput6> output6;
        DXGI_OUTPUT_DESC1 od{};
        if (output && SUCCEEDED(output.As(&output6))) output6->GetDesc1(&od);
        mon = od.DesktopCoordinates;
        w = UINT(mon.right - mon.left);
        h = UINT(mon.bottom - mon.top);
        windows_hdr = od.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
        WNDCLASSW wc{};
        wc.lpfnWndProc = spike_wnd_proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"GlasirSpikeWindow";
        wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        RegisterClassW(&wc);
        hwnd = CreateWindowExW(0, wc.lpszClassName, title, WS_POPUP, mon.left, mon.top, int(w), int(h), nullptr, nullptr,
                               wc.hInstance, nullptr);
        ShowWindow(hwnd, SW_SHOW);
        front = take_foreground(hwnd);
        UINT rw = w, rh = w * 9 / 16;
        if (rh > h) rh = h, rw = h * 16 / 9;
        full = RECT{0, 0, LONG(w), LONG(h)};
        picture = RECT{LONG((w - rw) / 2), LONG((h - rh) / 2), LONG((w + rw) / 2), LONG((h + rh) / 2)};
    }
    bool in_front() const { return GetForegroundWindow() == hwnd; }
};

// HDR10 metadata for a BT.2020 / 1000-nit signal.
inline DXGI_HDR_METADATA_HDR10 hdr10_metadata() {
    DXGI_HDR_METADATA_HDR10 md{};
    md.RedPrimary[0] = 35400; md.RedPrimary[1] = 14600;
    md.GreenPrimary[0] = 8500; md.GreenPrimary[1] = 39850;
    md.BluePrimary[0] = 6550; md.BluePrimary[1] = 2300;
    md.WhitePoint[0] = 15635; md.WhitePoint[1] = 16450;
    md.MaxMasteringLuminance = 1000 * 10000;
    md.MinMasteringLuminance = 1;
    md.MaxContentLightLevel = 1000;
    md.MaxFrameAverageLightLevel = 400;
    return md;
}

// Flip-model swap chain settings shared by the D3D12 and D3D11 presenters: whether tearing is allowed,
// and HDR10 when Windows HDR is on.
template <typename SwapChain>
bool set_hdr10(SwapChain *sc, bool windows_hdr) {
    if (windows_hdr) {
        UINT support = 0;
        sc->CheckColorSpaceSupport(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, &support);
        if (support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) {
            sc->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
            DXGI_HDR_METADATA_HDR10 md = hdr10_metadata();
            sc->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof(md), &md);
            return true;
        }
    }
    sc->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    return false;
}

inline bool tearing_supported() {
    ComPtr<IDXGIFactory5> f;
    BOOL t = FALSE;
    if (SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&f)))) f->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &t, sizeof(t));
    return t != FALSE;
}

}  // namespace spike
