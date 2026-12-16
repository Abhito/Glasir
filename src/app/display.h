// SPDX-License-Identifier: MIT
// The screens and GPUs of this PC, and glasir.ini's [display] monitor and
// gpu: which screen the native engine opens on and which GPU draws it (the
// classic engine opens on the primary screen, as before).
//
// Screens come from DXGI's outputs (where each is on the desktop, the GPU it
// is connected to, whether Windows has HDR on for it) and Windows' display
// configuration (QueryDisplayConfig: the name Windows' settings show, the
// refresh rate, and the monitor's device, whose EDID Windows keeps in the
// registry).
//
// What a monitor says about variable refresh is read from its EDID's CTA-861
// extension (parse_edid_vrr): AMD's FreeSync data block (IEEE OUI 00-00-1A)
// and the HDMI Forum's VRR range (HF-VSDB, OUI C4-5D-D8, or the HF-SCDB).
// That is what the screen can do, never whether the driver has VRR on for it
// (only NVIDIA's driver says that, while playing: the menu's G-SYNC). A
// DisplayPort Adaptive-Sync screen with neither block shows nothing: its
// EDID's range limits alone are no proof (plain screens have them too).
#pragma once
#include <windows.h>

#include <string>
#include <vector>

#include "gpu.h"

namespace glasir {

struct EdidVrr {
    bool freesync = false;  // AMD's FreeSync block, with its range
    int freesync_min = 0, freesync_max = 0;
    bool hdmi = false;      // the HDMI Forum's VRR range
    int hdmi_min = 0, hdmi_max = 0;  // hdmi_max 0: up to the screen's highest rate
};
// Any size; blocks that are not there or not CTA-861 are skipped.
EdidVrr parse_edid_vrr(const unsigned char *edid, size_t size);
// "VRR 48-165 Hz", "VRR from 40 Hz", or "" when the EDID says nothing.
std::string vrr_text(const EdidVrr &v);

struct Monitor {
    std::wstring name;      // as Windows' settings show it ("AW3423DWF"); "Screen N" when it has none
    std::wstring gdi_name;  // \\.\DISPLAY1
    RECT rect{};            // on the desktop
    bool primary = false;
    double refresh_hz = 0;
    bool hdr_on = false;    // Windows has HDR on for it
    LUID adapter{};         // the GPU it is connected to
    EdidVrr vrr;
};
// The screens Windows shows the desktop on, left to right.
std::vector<Monitor> list_monitors();
// The hardware GPUs, as DXGI lists them (luid set, found = true).
std::vector<GpuInfo> list_gpus();

// glasir.ini's names for them: the name, with " (2)", " (3)" after the second
// and later of the same name (in the lists' order).
std::vector<std::wstring> monitor_labels(const std::vector<Monitor> &monitors);
std::vector<std::wstring> gpu_labels(const std::vector<GpuInfo> &gpus);
// "AW3423DWF  -  3440 x 1440, 165 Hz, HDR, VRR 48-165 Hz" (UTF-8), for the launcher.
std::string monitor_summary(const Monitor &m, const std::wstring &label);

// What [display] monitor and gpu come to on this PC (the native engine's).
struct DisplayPick {
    // The screen the picture opens on: the one named, else the primary.
    int monitor = -1;  // index in the list, -1: none found (no screen listed)
    bool monitor_missing = false;  // a screen was named that is not connected now
    // The GPU that draws it: the one named, else the one the screen is
    // connected to (presenting from another copies every frame across).
    GpuInfo gpu;       // found = false: none known (the presenter picks as before)
    bool gpu_named = false;    // the setting chose it
    bool gpu_screens = false;  // it is the screen's own (list_monitors' adapter)
    bool gpu_missing = false;  // a GPU was named that is not there now
};
DisplayPick pick_display(const std::vector<Monitor> &monitors, const std::vector<GpuInfo> &gpus,
                         const std::wstring &monitor_setting, const std::wstring &gpu_setting);
// The same on the lists as they are now.
DisplayPick pick_display(const std::wstring &monitor_setting, const std::wstring &gpu_setting);

// True for the settings' words for the defaults: "primary" / "auto" or nothing.
bool is_primary_monitor(const std::wstring &setting);
bool is_auto_gpu(const std::wstring &setting);

}  // namespace glasir
