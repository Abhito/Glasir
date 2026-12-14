// SPDX-License-Identifier: MIT
// DLSS 5 in the native engine (IEnhancer, seams.h): NVIDIA's neural
// rendering (nvngx_dlssnr.dll, NGX feature 18) run by Glasir itself on the
// presenter's Direct3D 12 device, without ReShade, the Feeder or RenoDX.
//
// - The runtime: engine\nvngx_dlssnr.dll (setup's DLSS 5 download), loaded
//   when DLSS 5 is first switched on, and called through Glasir's relay,
//   engine\ngxhost\nvngx.dll (ngx_relay.cpp: the runtime only answers calls
//   from a module of that name). No NVIDIA SDK: ngx_abi.h, and a parameter
//   block of Glasir's own. Missing, on another GPU, or refused: the stage
//   does not run and says why (the menu and glasir.log); the picture goes by.
// - Each new frame, on the direct queue: motion vectors (dlss5.hlsl: a luma
//   pyramid and block matching against the frame before, coarse to fine),
//   then the evaluate (DLSSNR.Color, .MVec, .Output), at the size the
//   picture has at this point of the order (the screen's rectangle after
//   scaling, or the capture's before it: [video] enhance_before_upscale).
// - SDR: the picture (R10G10B10A2, display-referred) is the model's input
//   as it is, and its output the stage's (the runtime takes R10G10B10A2,
//   RGBA16F and RGBA8 alike: spike_ngx --format, 2026-12-13). HDR10 (PQ):
//   the model is trained on display-referred pictures, so the picture goes
//   through a proxy (CSEncode) and back (CSDecode): see dlss5.hlsl.
// - DLSSNR.Reset (the model's history starts again) on the first frame, a
//   new size or encoding, the picture made again for a setting
//   (StageFrame::enhancer_follows: not after a pause of the source),
//   forget(), and switching it on. The feature itself is made again only
//   for a new size or encoding: a window resized with DLSS 5 before the
//   scaling keeps it.
// - GPU time: timestamps around the motion vectors, the evaluate and the
//   decode (gpu_timer.h), for the log, the HUD and IPC.
// - Tuning (Dlss5Tuning: glasir.ini [dlss5] intensity, preset,
//   hdr_white_nits; the menu, IPC): DLSSNR.Intensity goes with every
//   evaluate (the runtime blends: 0 gives the picture back unchanged, 1 is
//   the model's own), the white point with every encode and decode; neither
//   makes anything again. DLSSNR.Hint.Render.Preset is the feature's own:
//   another one makes it again (and its history starts again). On driver
//   621.40 / the runtime setup downloads, presets 0 and 1 are two models;
//   2 to 255 are taken and give preset 0's picture to the byte (spike_ngx
//   --preset, 2026-12-13), so only 0 and 1 are offered.
#pragma once
#include "d3d12_util.h"
#include "gpu_timer.h"
#include "ngx_abi.h"
#include "seams.h"

#include <array>
#include <string>

namespace glasir::native {

using Microsoft::WRL::ComPtr;

// DLSS 5's settings a player tunes (glasir.ini [dlss5]); the defaults are what it did before they existed.
struct Dlss5Tuning {
    static constexpr float kDefaultWhiteNits = 515.0f;  // RenoDX-DLSS5's legacy codec: 203 x 2.5375 (515.1)
    float intensity = 1.0f;                  // DLSSNR.Intensity, 0..1
    int preset = 0;                          // DLSSNR.Hint.Render.Preset: 0 default, 1 the other model
    float white_nits = kDefaultWhiteNits;    // HDR10: the nits that become the proxy's 1.0 (dlss5.hlsl)
    bool operator==(const Dlss5Tuning &o) const {
        return intensity == o.intensity && preset == o.preset && white_nits == o.white_nits;
    }
};

class Dlss5Stage final : public IEnhancer {
public:
    Dlss5Stage() = default;
    Dlss5Stage(const Dlss5Stage &) = delete;
    Dlss5Stage &operator=(const Dlss5Stage &) = delete;
    ~Dlss5Stage() override;

    const char *name() const override { return "dlss5"; }
    bool active() const override { return enabled_ && ok_ && !broken_; }
    // Loads the runtime and starts it on device (once; again after shutdown()).
    bool init(ID3D12Device *device, std::string &why) override;
    FrameDesc record(const StageFrame &f) override;
    void release() override;
    void forget() override { reset_ = true; }
    void shutdown() override;

    void set_enabled(bool on) {
        if (on != enabled_) reset_ = true;
        enabled_ = on;
    }
    bool enabled() const { return enabled_; }
    // Intensity and the white point from the next frame; another preset makes the feature again there.
    void set_tuning(const Dlss5Tuning &t);
    // The preset the feature was made with; -1 while there is none.
    int preset_now() const { return feature_ ? int(made_preset_) : -1; }
    // Runs: the runtime started, it has not stopped, and the feature could be
    // made at the size it is given now (a size it failed at is not tried again
    // until the size changes; failure() says why).
    bool ok() const { return ok_ && !broken_ && failed_w_ == 0; }
    // Why it cannot run (empty: it can).
    const std::string &failure() const { return failure_; }

    // GPU times of one frame (ms), each frame's once: motion vectors, the
    // evaluate, the decode (HDR), all of it.
    struct Times {
        double motion = 0, evaluate = 0, decode = 0, total = 0;
    };
    bool take_times(Gpu &gpu, Times &out);
    UINT64 evaluates() const { return evaluates_; }
    // GLASIR_DLSS5_MV_LOG=1: the median motion vector of a frame every 2 s
    // (output pixels, x and y), read back without waiting; false if none new.
    bool take_motion(Gpu &gpu, float &x, float &y);
    UINT64 resets() const { return resets_; }
    UINT width() const { return w_; }
    UINT height() const { return h_; }
    // How the picture goes to the model: "R10G10B10A2" (SDR) or "PQ proxy" (HDR10).
    const char *input_way() const { return encoding_ == Encoding::Pq ? "PQ proxy" : "R10G10B10A2"; }

private:
    struct Texture {
        ComPtr<ID3D12Resource> r;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
        UINT w = 0, h = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        void reset() { *this = Texture{}; }
    };
    static constexpr int kLevels = 4;  // half, quarter, eighth, sixteenth

    bool make(Gpu &gpu, UINT w, UINT h, Encoding e, std::string &why);
    bool texture(Texture &t, UINT w, UINT h, DXGI_FORMAT f, D3D12_RESOURCE_STATES state);
    void to(ID3D12GraphicsCommandList *l, Texture &t, D3D12_RESOURCE_STATES state);
    struct Constants {
        UINT size[2]{}, src[2]{};
        UINT mode = 0;
        float white_nits = 0;
        UINT radius = 0, window = 0;
        float lambda = 0;
        UINT has_prediction = 0;
        float scale = 0;
        UINT pad0 = 0;
        float pad1[4]{};
    };
    static_assert(sizeof(Constants) == 64);
    // One dispatch: t0-t3 (null where absent), u0, constants; groups of g x g.
    void dispatch(ID3D12GraphicsCommandList *l, ID3D12PipelineState *pso, ID3D12Resource *const srv[4],
                  ID3D12Resource *uav, const Constants &c, UINT group);
    void motion(ID3D12GraphicsCommandList *l, const FrameDesc &luma_source, bool pq_source, bool reset);
    void release_feature();

    ComPtr<ID3D12Device> device_;
    ComPtr<ID3D12RootSignature> rs_;
    ComPtr<ID3D12PipelineState> encode_pso_, decode_pso_, luma_pso_, down_pso_, search_pso_, motion_pso_;
    ComPtr<ID3D12DescriptorHeap> heap_;
    UINT heap_size_ = 0, heap_next_ = 0;
    GpuTimer<4> timer_;
    ngx::Parameters params_;
    ngx::Handle *feature_ = nullptr;
    bool runtime_started_ = false;
    bool mv_log_ = false;
    ComPtr<ID3D12Resource> mv_readback_;
    UINT64 mv_fence_ = 0;
    double mv_last_ = 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT mv_fp_{};

    Texture out_, proxy_, neural_, mvec_;
    Texture luma_[2][kLevels], vectors_[kLevels];
    int cur_ = 0;               // luma_[cur_] is this frame's pyramid
    bool have_previous_ = false;
    UINT w_ = 0, h_ = 0;
    UINT failed_w_ = 0, failed_h_ = 0;
    Encoding encoding_ = Encoding::Sdr;
    float intensity_ = 1.0f, white_nits_ = Dlss5Tuning::kDefaultWhiteNits;
    UINT preset_ = 0, made_preset_ = 0;
    bool enabled_ = false, ok_ = false, broken_ = false, reset_ = true;
    UINT64 evaluates_ = 0, resets_ = 0, failures_ = 0;
    std::string failure_;
};

}  // namespace glasir::native
