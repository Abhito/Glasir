// SPDX-License-Identifier: MIT
#include "gpu.h"

#include <windows.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <regex>

using Microsoft::WRL::ComPtr;

namespace glasir {

GpuInfo display_gpu() {
    GpuInfo first, primary;
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return {};
    const HMONITOR monitor = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(adapter->GetDesc1(&desc)) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) continue;
        GpuInfo info{desc.Description, desc.VendorId, true, desc.AdapterLuid};
        if (!first.found) first = info;
        ComPtr<IDXGIOutput> output;
        for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; ++o) {
            DXGI_OUTPUT_DESC out{};
            if (SUCCEEDED(output->GetDesc(&out)) && out.Monitor == monitor) primary = info;
        }
    }
    return primary.found ? primary : first;
}

bool dlss5_gpu(const GpuInfo &gpu) {
    if (gpu.vendor != kVendorNvidia) return false;
    // GeForce RTX 3050 ... 5090, desktop and laptop, and the workstation
    // cards of the same generations (RTX A4000, RTX 4000 Ada Generation,
    // RTX PRO 6000 Blackwell).
    static const std::wregex nr(L"RTX\\s*[345]0[5-9]0|RTX\\s*A\\d{3,4}\\b|\\bAda\\b|Blackwell", std::regex::icase);
    return std::regex_search(gpu.name, nr);
}

bool vfg_gpu(const GpuInfo &gpu) {
    if (gpu.vendor != kVendorNvidia) return false;
    // GeForce RTX 4050 ... 5090, desktop and laptop, and the workstation
    // cards of those generations (RTX 4000 Ada Generation, RTX PRO 6000
    // Blackwell).
    static const std::wregex vfg(L"RTX\\s*[45]0[5-9]0|\\bAda\\b|Blackwell", std::regex::icase);
    return std::regex_search(gpu.name, vfg);
}

const wchar_t *vsr_kind(const GpuInfo &gpu) {
    if (gpu.vendor == kVendorNvidia && gpu.name.find(L"RTX") != std::wstring::npos) return L"nvidia";
    if (gpu.vendor == kVendorIntel) return L"intel";
    return L"none";
}

}  // namespace glasir
