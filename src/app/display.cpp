// SPDX-License-Identifier: MIT
#include "display.h"

#include <winternl.h>  // NTSTATUS, for d3dkmthk.h
#include <d3dkmthk.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <cwctype>
#include <format>

#include "display_hdr.h"
#include "log.h"

using Microsoft::WRL::ComPtr;

namespace glasir {

// ---------------------------------------------------------------- EDID

EdidVrr parse_edid_vrr(const unsigned char *edid, size_t size) {
    EdidVrr v;
    if (!edid) return v;
    // Extension blocks follow the 128-byte base block, 128 bytes each.
    for (size_t at = 128; at + 128 <= size; at += 128) {
        const unsigned char *e = edid + at;
        if (e[0] != 0x02) continue;  // not a CTA-861 extension
        // Byte 2: where the detailed timings start; the data blocks are from
        // byte 4 up to there (0: none; 4: none).
        const size_t end = std::min<size_t>(e[2], 127);
        size_t p = 4;
        while (p < end) {
            const unsigned char *b = e + p;
            const unsigned tag = b[0] >> 5, len = b[0] & 31;
            if (p + 1 + len > end) break;
            if (tag == 3 && len >= 3) {  // vendor-specific: a 24-bit IEEE OUI, least significant byte first
                const unsigned oui = b[1] | b[2] << 8 | b[3] << 16;
                if (oui == 0x00001A && len >= 7) {  // AMD: version, then the refresh range in bytes 6 and 7
                    if (b[6] > 0 && b[7] > b[6]) v.freesync = true, v.freesync_min = b[6], v.freesync_max = b[7];
                }
                // HDMI Forum VSDB: after the OUI, version, max TMDS rate, SCDC
                // flags, FRL rate, gaming flags (b[4] to b[8]); then VRRmin
                // (6 bits, with VRRmax's top two bits) and VRRmax's low byte.
                if (oui == 0xC45DD8 && len >= 10) {
                    const int lo = b[9] & 0x3F, hi = (b[9] & 0xC0) << 2 | b[10];
                    if (lo > 0) v.hdmi = true, v.hdmi_min = lo, v.hdmi_max = hi;
                }
            }
            // The HDMI Forum's sink capability block (extended tag 0x79): its
            // payload after two reserved bytes is laid out as the VSDB's after
            // the OUI, so the VRR range is at the same place.
            if (tag == 7 && len >= 10 && b[1] == 0x79 && !v.hdmi) {
                const int lo = b[9] & 0x3F, hi = (b[9] & 0xC0) << 2 | b[10];
                if (lo > 0) v.hdmi = true, v.hdmi_min = lo, v.hdmi_max = hi;
            }
            p += 1 + len;
        }
    }
    return v;
}

std::string vrr_text(const EdidVrr &v) {
    if (v.freesync) return std::format("VRR {}-{} Hz", v.freesync_min, v.freesync_max);
    if (v.hdmi && v.hdmi_max > v.hdmi_min) return std::format("VRR {}-{} Hz", v.hdmi_min, v.hdmi_max);
    if (v.hdmi) return std::format("VRR from {} Hz", v.hdmi_min);
    return {};
}

namespace {

// "\\?\DISPLAY#DELA212#5&2be7e048&1&UID4357#{e6f07b5f-...}": the monitor's
// key under HKLM\SYSTEM\CurrentControlSet\Enum, where Windows keeps its EDID.
std::vector<unsigned char> read_edid(const std::wstring &device_path) {
    std::vector<std::wstring> parts;
    size_t from = device_path.rfind(L'\\') == std::wstring::npos ? 0 : device_path.rfind(L'\\') + 1;
    for (size_t hash; (hash = device_path.find(L'#', from)) != std::wstring::npos; from = hash + 1)
        parts.push_back(device_path.substr(from, hash - from));
    if (parts.size() < 3) return {};
    const std::wstring key =
        L"SYSTEM\\CurrentControlSet\\Enum\\" + parts[0] + L"\\" + parts[1] + L"\\" + parts[2] + L"\\Device Parameters";
    DWORD bytes = 0;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key.c_str(), L"EDID", RRF_RT_REG_BINARY, nullptr, nullptr, &bytes) !=
            ERROR_SUCCESS ||
        bytes == 0 || bytes > 32768)
        return {};
    std::vector<unsigned char> edid(bytes);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key.c_str(), L"EDID", RRF_RT_REG_BINARY, nullptr, edid.data(), &bytes) !=
        ERROR_SUCCESS)
        return {};
    edid.resize(bytes);
    return edid;
}

struct PathInfo {
    std::wstring name, device_path;
    double refresh_hz = 0;
    LUID adapter{};
    UINT32 target = 0;
};

// The active display paths, by GDI name (\\.\DISPLAY1).
std::vector<std::pair<std::wstring, PathInfo>> display_paths() {
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    bool queried = false;  // the screens changed four times while asked: none
    for (int tries = 0; tries < 4; ++tries) {
        UINT32 np = 0, nm = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) != ERROR_SUCCESS) return {};
        paths.resize(np);
        modes.resize(nm);
        const LONG r = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.data(), &nm, modes.data(), nullptr);
        if (r == ERROR_INSUFFICIENT_BUFFER) continue;
        if (r != ERROR_SUCCESS) return {};
        paths.resize(np);
        queried = true;
        break;
    }
    if (!queried) return {};
    std::vector<std::pair<std::wstring, PathInfo>> out;
    for (const auto &path : paths) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source.header.size = sizeof(source);
        source.header.adapterId = path.sourceInfo.adapterId;
        source.header.id = path.sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS) continue;
        DISPLAYCONFIG_TARGET_DEVICE_NAME target{};
        target.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        target.header.size = sizeof(target);
        target.header.adapterId = path.targetInfo.adapterId;
        target.header.id = path.targetInfo.id;
        PathInfo info;
        if (DisplayConfigGetDeviceInfo(&target.header) == ERROR_SUCCESS) {
            info.name = target.monitorFriendlyDeviceName;
            info.device_path = target.monitorDevicePath;
        }
        const auto &rate = path.targetInfo.refreshRate;
        if (rate.Denominator) info.refresh_hz = double(rate.Numerator) / rate.Denominator;
        info.adapter = path.targetInfo.adapterId;
        info.target = path.targetInfo.id;
        out.emplace_back(source.viewGdiDeviceName, std::move(info));
    }
    return out;
}

bool same_luid(const LUID &a, const LUID &b) { return a.LowPart == b.LowPart && a.HighPart == b.HighPart; }

// False for an adapter the kernel says draws nothing: a virtual display
// driver's (an indirect display device), which DXGI lists under the name of
// the GPU that renders for it (seen 2026-12-15: a second "RTX 5070 Ti").
bool renders(const LUID &luid) {
    D3DKMT_OPENADAPTERFROMLUID open{};
    open.AdapterLuid = luid;
    if (D3DKMTOpenAdapterFromLuid(&open) != 0) return true;  // not known: listed
    D3DKMT_ADAPTERTYPE type{};
    D3DKMT_QUERYADAPTERINFO q{};
    q.hAdapter = open.hAdapter;
    q.Type = KMTQAITYPE_ADAPTERTYPE;
    q.pPrivateDriverData = &type;
    q.PrivateDriverDataSize = sizeof(type);
    const bool known = D3DKMTQueryAdapterInfo(&q) == 0;
    D3DKMT_CLOSEADAPTER close{open.hAdapter};
    D3DKMTCloseAdapter(&close);
    return !known || type.RenderSupported;
}

std::wstring lower(std::wstring s) {
    for (auto &c : s) c = wchar_t(std::towlower(c));
    return s;
}

std::wstring trimmed(const std::wstring &s) {
    const size_t a = s.find_first_not_of(L" \t"), b = s.find_last_not_of(L" \t");
    return a == std::wstring::npos ? std::wstring() : s.substr(a, b - a + 1);
}

std::vector<std::wstring> labels_for(const std::vector<std::wstring> &names) {
    std::vector<std::wstring> out;
    for (size_t i = 0; i < names.size(); ++i) {
        int same = 1;
        for (size_t j = 0; j < i; ++j) same += lower(names[j]) == lower(names[i]);
        // "(2)", not "#2": glasir.ini takes " #" for the start of a comment.
        out.push_back(same == 1 ? names[i] : std::format(L"{} ({})", names[i], same));
    }
    return out;
}

int find_label(const std::vector<std::wstring> &labels, const std::wstring &setting) {
    const std::wstring want = lower(trimmed(setting));
    for (size_t i = 0; i < labels.size(); ++i)
        if (lower(trimmed(labels[i])) == want) return int(i);  // glasir.ini's reader trims the value
    return -1;
}

}  // namespace

// ---------------------------------------------------------------- the lists

std::vector<Monitor> list_monitors() {
    std::vector<Monitor> out;
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return out;
    const auto paths = display_paths();
    // The screen's GPU as the native presenter finds it (presenter.cpp): the
    // first GPU in high-performance order that lists the screen and can
    // render. Where two list it (a laptop's two GPUs), the log and DLSS 5's
    // choice then name the GPU that draws.
    ComPtr<IDXGIFactory6> by_preference;
    factory.As(&by_preference);
    std::vector<bool> owner_renders;
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0;; ++i) {
        adapter.Reset();
        const HRESULT found =
            by_preference ? by_preference->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                                      IID_PPV_ARGS(&adapter))
                          : factory->EnumAdapters1(i, &adapter);
        if (found == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 ad{};
        if (FAILED(found) || FAILED(adapter->GetDesc1(&ad))) continue;
        const bool can_render = !(ad.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && renders(ad.AdapterLuid);
        ComPtr<IDXGIOutput> output;
        for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; ++o) {
            DXGI_OUTPUT_DESC od{};
            if (FAILED(output->GetDesc(&od)) || !od.AttachedToDesktop) continue;
            size_t seen = out.size();
            for (size_t k = 0; k < out.size(); ++k)
                if (out[k].gdi_name == od.DeviceName) seen = k;
            if (seen < out.size()) {
                // Listed before by a GPU that cannot render: this one draws it.
                if (!owner_renders[seen] && can_render) out[seen].adapter = ad.AdapterLuid, owner_renders[seen] = true;
                continue;
            }
            Monitor m;
            m.gdi_name = od.DeviceName;
            m.rect = od.DesktopCoordinates;
            m.adapter = ad.AdapterLuid;
            owner_renders.push_back(can_render);
            MONITORINFO mi{sizeof(mi)};
            m.primary = GetMonitorInfoW(od.Monitor, &mi) && (mi.dwFlags & MONITORINFOF_PRIMARY);
            for (const auto &[gdi, p] : paths) {
                if (gdi != m.gdi_name) continue;
                m.name = p.name;
                m.refresh_hz = p.refresh_hz;
                m.hdr_on = detail::query_target_hdr(p.adapter, p.target) == DisplayHdrState::On;
                const auto edid = read_edid(p.device_path);
                m.vrr = parse_edid_vrr(edid.data(), edid.size());
                break;
            }
            out.push_back(std::move(m));
        }
    }
    std::stable_sort(out.begin(), out.end(), [](const Monitor &a, const Monitor &b) {
        return a.rect.left != b.rect.left ? a.rect.left < b.rect.left : a.rect.top < b.rect.top;
    });
    for (size_t i = 0; i < out.size(); ++i)
        if (out[i].name.empty()) out[i].name = std::format(L"Screen {}", i + 1);
    return out;
}

std::vector<GpuInfo> list_gpus() {
    std::vector<GpuInfo> out;
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return out;
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 d{};
        if (FAILED(adapter->GetDesc1(&d)) || (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) || !renders(d.AdapterLuid)) continue;
        GpuInfo g{d.Description, d.VendorId, true};
        g.luid = d.AdapterLuid;
        out.push_back(std::move(g));
    }
    return out;
}

std::vector<std::wstring> monitor_labels(const std::vector<Monitor> &monitors) {
    std::vector<std::wstring> names;
    for (const auto &m : monitors) names.push_back(m.name);
    return labels_for(names);
}

std::vector<std::wstring> gpu_labels(const std::vector<GpuInfo> &gpus) {
    std::vector<std::wstring> names;
    for (const auto &g : gpus) names.push_back(g.name);
    return labels_for(names);
}

std::string monitor_summary(const Monitor &m, const std::wstring &label) {
    std::string s = narrow(label) + std::format("  -  {} x {}", m.rect.right - m.rect.left, m.rect.bottom - m.rect.top);
    if (m.refresh_hz > 0) s += std::format(", {:.0f} Hz", m.refresh_hz);
    if (m.hdr_on) s += ", HDR";
    const std::string vrr = vrr_text(m.vrr);
    if (!vrr.empty()) s += ", " + vrr;
    return s;
}

bool is_primary_monitor(const std::wstring &setting) {
    const std::wstring s = lower(trimmed(setting));
    return s.empty() || s == L"primary";
}

bool is_auto_gpu(const std::wstring &setting) {
    const std::wstring s = lower(trimmed(setting));
    return s.empty() || s == L"auto";
}

DisplayPick pick_display(const std::vector<Monitor> &monitors, const std::vector<GpuInfo> &gpus,
                         const std::wstring &monitor_setting, const std::wstring &gpu_setting) {
    DisplayPick p;
    if (!is_primary_monitor(monitor_setting)) {
        p.monitor = find_label(monitor_labels(monitors), monitor_setting);
        p.monitor_missing = p.monitor < 0;
    }
    if (p.monitor < 0)
        for (size_t i = 0; i < monitors.size(); ++i)
            if (monitors[i].primary) p.monitor = int(i);
    if (p.monitor < 0 && !monitors.empty()) p.monitor = 0;

    if (!is_auto_gpu(gpu_setting)) {
        const int g = find_label(gpu_labels(gpus), gpu_setting);
        if (g >= 0) p.gpu = gpus[size_t(g)], p.gpu_named = true;
        else p.gpu_missing = true;
    }
    if (!p.gpu.found && p.monitor >= 0)
        for (const auto &g : gpus)
            if (same_luid(g.luid, monitors[size_t(p.monitor)].adapter)) p.gpu = g, p.gpu_screens = true;
    if (!p.gpu.found && !gpus.empty()) p.gpu = gpus.front();
    return p;
}

DisplayPick pick_display(const std::wstring &monitor_setting, const std::wstring &gpu_setting) {
    return pick_display(list_monitors(), list_gpus(), monitor_setting, gpu_setting);
}

}  // namespace glasir
