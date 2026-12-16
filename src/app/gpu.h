// SPDX-License-Identifier: MIT
// Which GPU drives the display mpv opens on, for the NVIDIA-only features.
#pragma once
#include <windows.h>

#include <string>

namespace glasir {

struct GpuInfo {
    std::wstring name;  // e.g. "NVIDIA GeForce RTX 5070 Ti"
    unsigned vendor = 0;
    bool found = false;
    LUID luid{};  // DXGI's adapter LUID (display.h's list_gpus; display_gpu() too)
};

constexpr unsigned kVendorNvidia = 0x10DE;
constexpr unsigned kVendorIntel = 0x8086;

// The adapter with the primary monitor (mpv's window opens there), or else
// the first hardware adapter.
GpuInfo display_gpu();

// DLSS 5 neural rendering runs on RTX 30, 40 and 50 series GPUs (NVIDIA's
// nvngx_dlssnr.dll 310.9.16 and newer; 310.8 ran on RTX 50 only).
bool dlss5_gpu(const GpuInfo &gpu);

// NVIDIA Video Frame Generation runs on RTX 40 and 50 series GPUs (the Video
// Effects SDK's filter; the add-on asks CUDA and has the last word).
bool vfg_gpu(const GpuInfo &gpu);

// The video super resolution the GPU's video processor may have, as mpv's
// d3d11vpp scaling-mode names it: "nvidia" (RTX), "intel", or "none". The
// driver has the last word: glasir_scaling.lua falls back to FSR 1 if it
// turns it down.
const wchar_t *vsr_kind(const GpuInfo &gpu);

}  // namespace glasir
