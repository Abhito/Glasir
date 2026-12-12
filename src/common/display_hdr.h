// SPDX-License-Identifier: MIT
// Whether Windows HDR is on for the monitor a window is on. Uses Windows 11's
// GET_ADVANCED_COLOR_INFO_2 when available so Auto Color Management (ACM) on
// SDR does not read as HDR, with GET_ADVANCED_COLOR_INFO as a fallback.
#pragma once
#include <windows.h>

#include <cwchar>
#include <vector>

namespace glasir {

enum class DisplayHdrState {
    Unknown,      // remote desktop, query failed, or monitor not matched
    Unsupported,  // the display does not support HDR
    Off,          // HDR is supported on this display, and turned off in Windows
    On,           // HDR is active on this display
};

namespace detail {

constexpr DISPLAYCONFIG_DEVICE_INFO_TYPE kGetAdvancedColorInfo2 =
    static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(15);
constexpr UINT32 kAdvancedColorModeHdr = 2;
constexpr UINT32 kFlagLimitedByPolicy = 1u << 3;
constexpr UINT32 kFlagHdrSupported = 1u << 4;
constexpr UINT32 kFlagHdrUserEnabled = 1u << 5;

struct AdvancedColorInfo2 {
    DISPLAYCONFIG_DEVICE_INFO_HEADER header;
    UINT32 flags;
    DISPLAYCONFIG_COLOR_ENCODING color_encoding;
    UINT32 bits_per_color_channel;
    UINT32 active_color_mode;
};
static_assert(sizeof(AdvancedColorInfo2) == sizeof(DISPLAYCONFIG_DEVICE_INFO_HEADER) + 16);
#if defined(NTDDI_WIN11_GA) && (NTDDI_VERSION >= NTDDI_WIN11_GA)
static_assert(sizeof(AdvancedColorInfo2) == sizeof(DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO_2));
#endif

inline DisplayHdrState query_target_hdr(LUID adapter_id, UINT32 target_id) {
    AdvancedColorInfo2 info2{};
    info2.header.type = kGetAdvancedColorInfo2;
    info2.header.size = sizeof(info2);
    info2.header.adapterId = adapter_id;
    info2.header.id = target_id;
    if (DisplayConfigGetDeviceInfo(&info2.header) == ERROR_SUCCESS) {
        if (info2.active_color_mode == kAdvancedColorModeHdr) return DisplayHdrState::On;
        if (!(info2.flags & kFlagHdrSupported)) return DisplayHdrState::Unsupported;
        // User already enabled HDR, but OS policy (e.g. battery saver) holds it back.
        if ((info2.flags & kFlagHdrUserEnabled) && (info2.flags & kFlagLimitedByPolicy))
            return DisplayHdrState::Unknown;
        return DisplayHdrState::Off;
    }

    DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO info{};
    info.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
    info.header.size = sizeof(info);
    info.header.adapterId = adapter_id;
    info.header.id = target_id;
    if (DisplayConfigGetDeviceInfo(&info.header) != ERROR_SUCCESS) return DisplayHdrState::Unknown;
    if (!info.advancedColorSupported) return DisplayHdrState::Unsupported;
    // On older Windows without _2, wideColorEnforced / advancedColorForceDisabled
    // distinguish WCG/ACM or forced-off from active HDR.
    const bool hdr_on = info.advancedColorEnabled && !info.wideColorEnforced && !info.advancedColorForceDisabled;
    return hdr_on ? DisplayHdrState::On : DisplayHdrState::Off;
}

}  // namespace detail

inline DisplayHdrState display_hdr_state(HMONITOR monitor) {
    if (!monitor) return DisplayHdrState::Unknown;
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(monitor, &mi) || !mi.szDevice[0]) return DisplayHdrState::Unknown;

    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    LONG rc = ERROR_INSUFFICIENT_BUFFER;
    for (int attempt = 0; attempt < 4 && rc == ERROR_INSUFFICIENT_BUFFER; ++attempt) {
        UINT32 path_count = 0, mode_count = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) != ERROR_SUCCESS)
            return DisplayHdrState::Unknown;
        paths.resize(path_count);
        modes.resize(mode_count);
        rc = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count, modes.data(), nullptr);
        if (rc == ERROR_SUCCESS) paths.resize(path_count);
    }
    if (rc != ERROR_SUCCESS) return DisplayHdrState::Unknown;

    // A cloned display has several targets for one source; On wins over Off,
    // Off wins over Unsupported.
    DisplayHdrState best = DisplayHdrState::Unknown;
    for (const auto &path : paths) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME src{};
        src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        src.header.size = sizeof(src);
        src.header.adapterId = path.sourceInfo.adapterId;
        src.header.id = path.sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&src.header) != ERROR_SUCCESS) continue;
        if (_wcsicmp(src.viewGdiDeviceName, mi.szDevice) != 0) continue;

        const DisplayHdrState st = detail::query_target_hdr(path.targetInfo.adapterId, path.targetInfo.id);
        if (st == DisplayHdrState::On) return DisplayHdrState::On;
        if (st == DisplayHdrState::Off) best = DisplayHdrState::Off;
        else if (st == DisplayHdrState::Unsupported && best == DisplayHdrState::Unknown)
            best = DisplayHdrState::Unsupported;
    }
    return best;
}

inline DisplayHdrState window_hdr_state(HWND hwnd) {
    if (!hwnd) return DisplayHdrState::Unknown;
    return display_hdr_state(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST));
}

inline const char *display_hdr_name(DisplayHdrState state) {
    switch (state) {
    case DisplayHdrState::On: return "on";
    case DisplayHdrState::Off: return "off";
    case DisplayHdrState::Unsupported: return "unsupported";
    default: return "unknown";
    }
}

}  // namespace glasir
