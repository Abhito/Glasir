// SPDX-License-Identifier: MIT
// src/app/display.h without a screen: the EDID's VRR blocks, the names
// glasir.ini uses for screens and GPUs, and what [display] monitor and gpu
// come to; glasir.ini's [display] keys.
#include <windows.h>

#include <cstdio>
#include <string>
#include <vector>

#include "display.h"
#include "settings.h"

using namespace glasir;

namespace {

int g_failures = 0;

void expect(bool ok, const char *what) {
    std::printf("%-62s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) ++g_failures;
}

// A base block and one CTA-861 extension holding these data blocks.
std::vector<unsigned char> edid_with(const std::vector<std::vector<unsigned char>> &blocks) {
    std::vector<unsigned char> e(256, 0);
    const unsigned char header[8] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
    std::copy(header, header + 8, e.begin());
    e[126] = 1;
    unsigned char *x = e.data() + 128;
    x[0] = 0x02;
    x[1] = 0x03;
    size_t p = 4;
    for (const auto &b : blocks) {
        std::copy(b.begin(), b.end(), x + p);
        p += b.size();
    }
    x[2] = static_cast<unsigned char>(p);
    return e;
}

LUID luid(DWORD n) { return LUID{n, 0}; }

Monitor monitor(const wchar_t *name, const wchar_t *gdi, LONG left, bool primary, DWORD adapter) {
    Monitor m;
    m.name = name;
    m.gdi_name = gdi;
    m.rect = RECT{left, 0, left + 1920, 1080};
    m.primary = primary;
    m.adapter = luid(adapter);
    return m;
}

GpuInfo gpu(const wchar_t *name, DWORD id) {
    GpuInfo g{name, 0x10DE, true};
    g.luid = luid(id);
    return g;
}

}  // namespace

int main() {
    // An AW3423DWF's AMD block, as its EDID has it: version 3, 48 to 165 Hz.
    {
        const auto e = edid_with({{0x72, 0x1a, 0x00, 0x00, 0x03, 0x03, 0x30, 0xa5, 0x00, 0x84, 0x8a, 0x02, 0x4f,
                                   0x03, 0xa5, 0x00, 0x00, 0x00, 0x00}});
        const EdidVrr v = parse_edid_vrr(e.data(), e.size());
        expect(v.freesync && v.freesync_min == 48 && v.freesync_max == 165, "FreeSync block: 48-165 Hz");
        expect(vrr_text(v) == "VRR 48-165 Hz", "  as text");
    }
    // The HDMI Forum's VSDB with VRRmin 48 and VRRmax 120 (bytes 9 and 10,
    // as edid-decode and Linux's drm_edid.c read them).
    {
        const auto e = edid_with({{0x6a, 0xd8, 0x5d, 0xc4, 0x01, 0x78, 0x80, 0x03, 0x00, 0x30, 0x78}});
        const EdidVrr v = parse_edid_vrr(e.data(), e.size());
        expect(v.hdmi && v.hdmi_min == 48 && v.hdmi_max == 120 && !v.freesync, "HDMI Forum VSDB: 48-120 Hz");
    }
    // ... with the DSC bytes after it: the range stays where it was.
    {
        const auto e = edid_with({{0x6d, 0xd8, 0x5d, 0xc4, 0x01, 0x78, 0x80, 0x03, 0x00, 0x30, 0x78, 0x8f, 0x21, 0x00}});
        const EdidVrr v = parse_edid_vrr(e.data(), e.size());
        expect(v.hdmi && v.hdmi_min == 48 && v.hdmi_max == 120, "HDMI Forum VSDB with DSC: 48-120 Hz");
    }
    // VRRmax over 255 (its two high bits in the byte with VRRmin), in the HF-SCDB.
    {
        const auto e = edid_with({{0xea, 0x79, 0x00, 0x00, 0x01, 0x78, 0x80, 0x03, 0x00, 0x54, 0x2c}});
        const EdidVrr v = parse_edid_vrr(e.data(), e.size());
        expect(v.hdmi && v.hdmi_min == 20 && v.hdmi_max == 300, "HF-SCDB: 20-300 Hz");
    }
    // VRRmax 0: up to the screen's top rate.
    {
        const auto e = edid_with({{0x6a, 0xd8, 0x5d, 0xc4, 0x01, 0x78, 0x80, 0x03, 0x00, 0x28, 0x00}});
        expect(vrr_text(parse_edid_vrr(e.data(), e.size())) == "VRR from 40 Hz", "HDMI VRR without a top: from 40 Hz");
    }
    // A VSDB too short for the range (a virtual display's), an HDMI 1.4 VSDB, nothing.
    {
        const auto e = edid_with({{0x69, 0xd8, 0x5d, 0xc4, 0x01, 0x78, 0x80, 0x03, 0x00, 0x30},
                                  {0x6d, 0x03, 0x0c, 0x00, 0x10, 0x00, 0x38, 0x78, 0x20, 0x00, 0x60, 0x01, 0x02, 0x03}});
        const EdidVrr v = parse_edid_vrr(e.data(), e.size());
        expect(!v.hdmi && !v.freesync && vrr_text(v).empty(), "short HF-VSDB, HDMI 1.4 VSDB: no VRR");
        expect(vrr_text(parse_edid_vrr(e.data(), 128)).empty(), "base block only: no VRR");
        expect(vrr_text(parse_edid_vrr(nullptr, 0)).empty(), "no EDID: no VRR");
    }
    // A data block running past the end of the collection is not read.
    {
        auto e = edid_with({{0x72, 0x1a, 0x00, 0x00, 0x03, 0x03, 0x30, 0xa5}});
        e[128 + 2] = 4 + 5;
        expect(!parse_edid_vrr(e.data(), e.size()).freesync, "a block past the collection's end: skipped");
    }

    // Names: the second of the same name gets (2).
    const std::vector<Monitor> monitors = {monitor(L"XB253Q", L"\\\\.\\DISPLAY2", -1920, false, 2),
                                           monitor(L"AW3423DWF", L"\\\\.\\DISPLAY1", 0, true, 1),
                                           monitor(L"XB253Q", L"\\\\.\\DISPLAY3", 3440, false, 2)};
    const auto labels = monitor_labels(monitors);
    expect(labels[0] == L"XB253Q" && labels[1] == L"AW3423DWF" && labels[2] == L"XB253Q (2)", "screen labels with (2)");
    const std::vector<GpuInfo> gpus = {gpu(L"NVIDIA GeForce RTX 5070 Ti", 1), gpu(L"NVIDIA GeForce RTX 4070 SUPER", 2)};

    {
        const DisplayPick p = pick_display(monitors, gpus, L"primary", L"auto");
        expect(p.monitor == 1 && !p.monitor_missing, "primary: the primary screen");
        expect(p.gpu.name == L"NVIDIA GeForce RTX 5070 Ti" && !p.gpu_named, "auto: the screen's GPU");
        expect(p.gpu_screens, "auto: given to the presenter as the screen's");
    }
    {
        const DisplayPick p = pick_display(monitors, gpus, L" xb253q (2) ", L"");
        expect(p.monitor == 2 && p.gpu.name == L"NVIDIA GeForce RTX 4070 SUPER", "a named screen, case and spaces aside");
    }
    {
        const DisplayPick p = pick_display(monitors, gpus, L"LG OLED", L"NVIDIA GeForce RTX 4070 SUPER");
        expect(p.monitor == 1 && p.monitor_missing, "a screen not connected: the primary, said");
        expect(p.gpu_named && !p.gpu_screens && p.gpu.luid.LowPart == 2, "a named GPU over the screen's");
    }
    {
        const DisplayPick p = pick_display(monitors, gpus, L"primary", L"Radeon RX 9070");
        expect(p.gpu_missing && !p.gpu_named && p.gpu.luid.LowPart == 1, "a GPU not there: the screen's, said");
    }
    {
        const DisplayPick p = pick_display({}, {}, L"primary", L"auto");
        expect(p.monitor == -1 && !p.gpu.found, "no screens or GPUs: nothing picked");
    }
    {
        // A screen on a GPU not in the list (one that cannot render): the first
        // GPU is named, but the presenter is left to find the screen's.
        const DisplayPick p = pick_display({monitor(L"Virtual", L"\\\\.\\DISPLAY9", 0, true, 7)}, gpus, L"primary", L"auto");
        expect(p.gpu.luid.LowPart == 1 && !p.gpu_screens, "a screen's GPU not listed: not given to the presenter");
    }

    // glasir.ini's [display].
    {
        Settings s;
        std::wstring error;
        expect(s.monitor == L"primary" && s.gpu == L"auto", "[display] defaults");
        expect(apply_override(s, L"display.monitor=XB253Q (2)", error) && s.monitor == L"XB253Q (2)", "display.monitor");
        expect(apply_override(s, L"display.gpu=NVIDIA GeForce RTX 4070 SUPER", error) &&
                   s.gpu == L"NVIDIA GeForce RTX 4070 SUPER",
               "display.gpu");
        expect(apply_override(s, L"display.monitor=", error) && s.monitor == L"primary", "display.monitor empty: primary");
        // A label as the launcher saves it comes back whole from the file
        // (glasir.ini cuts " #" and " ;" off as comments).
        wchar_t dir[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, dir);
        const std::wstring path = std::wstring(dir) + L"glasir_test_display.ini";
        FILE *f = nullptr;
        if (_wfopen_s(&f, path.c_str(), L"wb") == 0 && f) {
            std::string label;
            for (wchar_t c : labels[2]) label += static_cast<char>(c);  // ASCII
            const std::string text = "[display]\r\nmonitor = " + label + "\r\ngpu = auto ; a note\r\n";
            std::fwrite(text.data(), 1, text.size(), f);
            std::fclose(f);
        }
        Settings loaded;
        expect(load_settings(path, loaded, error) && loaded.monitor == labels[2] && loaded.gpu == L"auto",
               "a (2) label read back from glasir.ini");
        DeleteFileW(path.c_str());
        expect(std::string(default_settings_text()).find("[display]\n") != std::string::npos ||
                   std::string(default_settings_text()).find("[display]\r\n") != std::string::npos,
               "the default file has [display]");
    }

    std::printf("\n%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
