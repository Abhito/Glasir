// SPDX-License-Identifier: MIT
// The native engine's scaling (IUpscaler, seams.h), in Direct3D 12
// (scale.hlsl): the picture to its rectangle on the screen, as the classic
// engine's glasir_scaling.lua has mpv do it.
//
//   Lanczos   Lanczos 3, separable, up or down (mpv's dscale=lanczos: a
//             picture larger than its place is averaged, not aliased).
//             glasir.ini video.scaling = mpv.
//   FSR 1     AMD FSR 1's EASU where the picture is made larger, Lanczos
//             where it is made smaller. video.scaling = fsr; the modes the
//             native engine does not have yet (vsr, nvidia, cnn, anime4k)
//             fall back to it.
//   Supersample (video.scale_to = a height, FSR 1 only, as in the classic
//             engine): EASU to that size first (at most four times the
//             capture's height), then Lanczos down to the rectangle.
//   Sharpen   (video.sharpen = low, medium, high): FSR 1's RCAS at the
//             rectangle's size, whatever scaled it, 2, 1 and 0.5 stops under
//             RCAS's most (glasir_scaling.lua's).
//
// A picture already its rectangle's size, without Sharpen, goes by untouched.
#pragma once
#include "d3d12_util.h"
#include "seams.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

namespace glasir::native {

using Microsoft::WRL::ComPtr;

enum class ScaleMode { Lanczos, Fsr };

struct ScalerConfig {
    ScaleMode mode = ScaleMode::Lanczos;
    int target_lines = 0;  // Supersample's height; 0 = the rectangle
    int sharpen = 0;       // 0 off, 1 low, 2 medium, 3 high
    bool operator==(const ScalerConfig &o) const {
        return mode == o.mode && target_lines == o.target_lines && sharpen == o.sharpen;
    }
};

// RCAS's strength for a Sharpen level (exp2(-stops)); 0 for off.
inline float sharpen_strength(int level) {
    static const float kStops[] = {2.0f, 1.0f, 0.5f};
    if (level <= 0) return 0.0f;
    const float stops = kStops[std::min(level, 3) - 1];
    return std::exp2(-stops);
}

// What the scaling does for a picture of src at a rectangle of dst: the
// sizes of its steps (header only for the tests).
struct ScalePlan {
    UINT easu_w = 0, easu_h = 0;  // EASU's output (0: no EASU)
    bool lanczos = false;         // Lanczos to the rectangle after it
    bool rcas = false;
    bool supersample = false;     // EASU made Supersample's size
    bool nothing() const { return !easu_w && !lanczos && !rcas; }
};
inline ScalePlan plan_scale(const ScalerConfig &c, UINT src_w, UINT src_h, UINT dst_w, UINT dst_h) {
    ScalePlan p;
    if (!src_w || !src_h || !dst_w || !dst_h) return p;
    UINT w = src_w, h = src_h;
    if (c.mode == ScaleMode::Fsr && c.target_lines > 0) {
        const UINT th = UINT(std::min<long long>(c.target_lines, 4LL * src_h));
        const UINT tw = UINT((unsigned long long)th * src_w / src_h);
        if (th > src_h && (tw != dst_w || th != dst_h)) {
            p.easu_w = w = tw;
            p.easu_h = h = th;
            p.supersample = true;
        }
    }
    if (w != dst_w || h != dst_h) {
        if (c.mode == ScaleMode::Fsr && !p.easu_w && dst_w > w && dst_h > h) {
            p.easu_w = dst_w;
            p.easu_h = dst_h;
        } else {
            p.lanczos = true;
        }
    }
    p.rcas = c.sharpen > 0;
    return p;
}

class D3D12Scaler final : public IUpscaler {
public:
    const char *name() const override { return config_.mode == ScaleMode::Fsr ? "fsr1" : "lanczos"; }
    bool active() const override { return true; }
    bool init(ID3D12Device *device, std::string &why) override;
    FrameDesc record(const StageFrame &f) override;
    void release() override;
    // The end: the pipelines, heaps and the device go too (init() makes them again).
    void shutdown() override;

    void configure(const ScalerConfig &c) { config_ = c; }
    const ScalerConfig &config() const { return config_; }
    // What the last picture went through, for the menu's first line:
    // "FSR 1 to 3840x2160, Lanczos down", "Lanczos", "" (nothing).
    const std::string &way() const { return way_; }

private:
    struct Target {
        ComPtr<ID3D12Resource> tex;
        UINT w = 0, h = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        UINT rtv = 0;  // its slot in rtv_heap_
    };
    bool ensure(Target &t, UINT w, UINT h, DXGI_FORMAT format, Gpu &gpu);
    FrameDesc pass(Gpu &gpu, ID3D12PipelineState *pso, const FrameDesc &in, Target &out, const float constants[8]);
    FrameDesc lanczos(Gpu &gpu, const FrameDesc &in, UINT w, UINT h);

    ScalerConfig config_;
    ComPtr<ID3D12Device> device_;
    ComPtr<ID3D12RootSignature> rs_;
    ComPtr<ID3D12PipelineState> lanczos_mid_pso_, lanczos_pso_, easu_pso_, rcas_pso_;
    ComPtr<ID3D12DescriptorHeap> srv_heap_, rtv_heap_;
    UINT srv_size_ = 0, rtv_size_ = 0, srv_next_ = 0;
    Target mid_, easu_, lanczos_, rcas_;
    std::vector<std::pair<ComPtr<ID3D12Resource>, UINT64>> retired_;  // freed once the GPU is past them
    std::string way_;
};

}  // namespace glasir::native
