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
//   RGBA16F and RGBA8 alike: docs/NATIVE-PHASE0.md, A, 2026-12-13). HDR10 (PQ):
//   the model is trained on display-referred pictures, so the picture goes
//   through a proxy (CSEncode) and back (CSResolve): see dlss5.hlsl.
// - HDR white (HDR10): the nits that become the proxy's white. Set (203 to
//   1000), it is that. Auto: 203 nits (HDR's diffuse white, as RenoDX-DLSS5's
//   NRDiffuseWhiteNits has it) with an exposure governor on the GPU
//   (CSMeter): darker scenes get a lower white, down to 64 nits, so the
//   model sees them at the levels it is trained on; slowly (about 0.02
//   stops a frame at 60 fps), at once on a cut or a reset. The proxy's
//   encode and decode read the same white, so the picture's light is the
//   console's whatever it is. dlss5_auto_white() is its rule, in nits.
// - DLSSNR.Reset (the model's history starts again) on the first frame, a
//   new size or encoding, the picture made again for a setting
//   (StageFrame::enhancer_follows: not after a pause of the source),
//   forget(), and switching it on. The feature itself is made again only
//   for a new size or encoding: a window resized with DLSS 5 before the
//   scaling keeps it.
// - GPU time: timestamps around the motion vectors, the evaluate and the
//   decode (gpu_timer.h), for the log, the HUD and IPC.
// - Tuning (Dlss5Tuning: glasir.ini [dlss5], the menu, IPC). What the
//   runtime is given with every evaluate (docs/NATIVE-PHASE0.md, A; RTX 5070 Ti,
//   driver 621.40, the runtime setup downloads, 2026-12-13; the names as
//   RenoDX-DLSS5's dlssnr.hpp sends them): DLSSNR.Intensity (Strength: 0
//   gives the picture back to the byte), DLSSNR.Style (0 Default, 1
//   Natural, 2 Cinematic: three looks; 3 and up are 2's), LocalToneStrength
//   and LocalStructureStrength (1 is the model's own, lower is less),
//   UseAutoMask (Character mask: the runtime finds people) and
//   SkinStructureStrength (read only with the mask on). Not sent, because
//   they changed nothing here: UICorrection and MaskBlendMode (with and
//   without the mask, on a HUD clip), ScalingRatio and PerfQualityValue.
//   DLSSNR.Hint.Render.Preset is the feature's own: presets 0 and 1 are
//   two models, 2 to 255 give preset 0's picture to the byte; another one
//   makes the features again. None of the rest makes anything again.
// - What Glasir does around the model (CSResolve, dlss5.hlsl): Color
//   strength scales the model's change of colour (its luma change kept);
//   UI correction gives back the original where the picture has been
//   still for about a second and has sharp edges (a HUD); a resolution
//   scale under 100 % runs the model on the picture made smaller (its
//   motion vectors too) and brings its change back to full size, guided
//   by the full picture's edges (RenoDX's "Classic" way: the change is
//   upsampled, not the picture). Stack passes: 1-4 evaluates a frame, each
//   with a feature (and history) of its own, the next fed the one before's
//   picture (RenoDX's stacking).
// - The black guard (CSResolve, SDR and HDR10): what the model lifts near
//   black, where it made true blacks a grey haze, is taken back
//   (GLASIR_DLSS5_BLACK_GUARD=0 leaves it, to compare). So the resolve,
//   one pass over the picture, always runs.
// - Motion vectors in flat parts of the picture (dark shadows): zero where
//   the capture's noise is all a block has, not a new random one each frame.
// - Temporal stability (CSResolve, SDR and HDR10; Dlss5Tuning::stability):
//   the model's change flickers in dark scenes from frame to frame on a
//   still picture (the runtime's own: RenoDX's shows the same), so part of
//   the change's history (history_, the picture's size) is kept, followed
//   along the motion vectors, where the game's picture has not changed there
//   (dlss5.hlsl, Stabilize). It starts again with the model's history (a
//   reset); the same frame made again for a setting reads none (the picture
//   is what the setting gives) and its change becomes the history.
#pragma once
#include "d3d12_util.h"
#include "gpu_timer.h"
#include "ngx_abi.h"
#include "seams.h"

#include <array>
#include <cmath>
#include <string>

namespace glasir::native {

using Microsoft::WRL::ComPtr;

// DLSS 5's settings a player tunes (glasir.ini [dlss5]); the defaults are
// what it did before they existed (the model's own look).
struct Dlss5Tuning {
    static constexpr float kDefaultWhiteNits = 203.0f;  // HDR white Auto: HDR's diffuse white, in a normal scene
    static constexpr float kAutoLeastNits = 64.0f;      // ... and the least in a dark one
    static constexpr float kAutoDarkKeyNits = 20.0f;    // a scene's key (log-average) below this is dark
    static constexpr float kAutoFollow = 0.7f;          // stops of white lower for each stop of key darker
    static constexpr int kMaxPasses = 4;
    float intensity = 1.0f;          // Strength: DLSSNR.Intensity, 0..1
    int preset = 0;                  // DLSSNR.Hint.Render.Preset: 0 default, 1 the other model
    int style = 0;                   // DLSSNR.Style: 0 default, 1 natural, 2 cinematic
    float local_tone = 1.0f;         // DLSSNR.LocalToneStrength, 0..1
    float structure = 1.0f;          // DLSSNR.LocalStructureStrength, 0..1
    float skin = 0.45f;              // DLSSNR.SkinStructureStrength, 0..1 (with the Character mask)
    bool character_mask = false;     // DLSSNR.UseAutoMask
    bool skin_independent = true;    // skin keeps its own value; off: it follows structure
    float color = 1.0f;              // Glasir's: how much of the model's change of colour is kept
    bool ui_correction = false;      // Glasir's: still, sharp-edged parts (a HUD) keep the original
    int passes = 1;                  // stack passes, 1..4
    int scale = 100;                 // resolution scale, 50..100 %
    float white_nits = 0;            // HDR10: the nits that become the proxy's 1.0 (dlss5.hlsl); 0 Auto
    float stability = 0.70f;         // Glasir's: how much of the model's change's history is kept, 0..1
    bool operator==(const Dlss5Tuning &) const = default;
};

// HDR white Auto's white (nits) for a scene's key (the log-average of its
// light, nits): CSMeter's rule (AutoTarget), once the key has settled.
inline float dlss5_auto_white(float key_nits) {
    using T = Dlss5Tuning;
    const float key = key_nits > 1e-6f ? key_nits : 1e-6f;
    float stops = T::kAutoFollow * std::log2(T::kAutoDarkKeyNits / key);
    const float most = std::log2(T::kDefaultWhiteNits / T::kAutoLeastNits);
    stops = stops < 0 ? 0 : stops > most ? most : stops;
    return T::kDefaultWhiteNits * std::exp2(-stops);
}

// The resolution scale's presets (%), as RenoDX and DLSS name them.
constexpr int kDlss5ScaleFull = 100, kDlss5ScaleQuality = 67, kDlss5ScaleBalanced = 58,
              kDlss5ScalePerformance = 50;

// The size the model works at for a picture of w x h at scale % (50..100):
// even numbers below 100 % (the half-size pyramid and the 2x2 taps line up),
// the picture's own at 100 %.
inline void dlss5_working_size(UINT w, UINT h, int scale, UINT &out_w, UINT &out_h) {
    scale = scale < 50 ? 50 : scale > 100 ? 100 : scale;
    if (scale >= 100) {
        out_w = w;
        out_h = h;
        return;
    }
    auto even = [scale](UINT v) {
        const UINT r = UINT((unsigned long long)v * UINT(scale) * 2 / 100 + 1) / 2;  // rounded
        const UINT e = r & ~1u;
        return e < 2 ? 2u : e;
    };
    out_w = even(w) > w ? w : even(w);
    out_h = even(h) > h ? h : even(h);
}

// What the runtime is sent for skin: with the Character mask and Independent
// skin, structure at most 1 and skin as set (RenoDX's SentSkinSteering);
// without Independent skin, skin follows structure.
inline void dlss5_skin_steering(const Dlss5Tuning &t, float &structure, float &skin) {
    structure = t.structure;
    skin = t.skin_independent ? t.skin : t.structure;
    if (t.character_mask && t.skin_independent && structure > 1.0f) structure = 1.0f;
}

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
    // From the next frame; another preset or resolution scale makes the features again there.
    void set_tuning(const Dlss5Tuning &t);
    // The preset the features were made with; -1 while there are none.
    int preset_now() const { return features_[0] ? int(made_preset_) : -1; }
    // Evaluates a frame now (stack passes made).
    int passes_now() const { return passes_made_; }
    // Runs: the runtime started, it has not stopped, and the feature could be
    // made at the size it is given now (a size it failed at is not tried again
    // until the size changes; failure() says why).
    bool ok() const { return ok_ && !broken_ && failed_w_ == 0; }
    // Why it cannot run (empty: it can).
    const std::string &failure() const { return failure_; }

    // GPU times of one frame (ms), each frame's once: the input made (HDR's
    // proxy, a smaller picture) and the motion vectors, the evaluates, the
    // resolve (HDR, Color, UI correction, a resolution scale), all of it.
    struct Times {
        double motion = 0, evaluate = 0, decode = 0, total = 0;
    };
    bool take_times(Gpu &gpu, Times &out);
    UINT64 evaluates() const { return evaluates_; }
    // GLASIR_DLSS5_MV_LOG=1: the median motion vector of a frame every 2 s
    // (output pixels, x and y), read back without waiting; false if none new.
    bool take_motion(Gpu &gpu, float &x, float &y);
    UINT64 resets() const { return resets_; }
    // The size the model works at, and the picture's.
    UINT width() const { return w_; }
    UINT height() const { return h_; }
    UINT out_width() const { return out_w_; }
    UINT out_height() const { return out_h_; }
    // How the picture goes to the model: "R10G10B10A2" (SDR) or "PQ proxy" (HDR10).
    const char *input_way() const { return encoding_ == Encoding::Pq ? "PQ proxy" : "R10G10B10A2"; }
    // HDR10: the white the proxy has now (nits; Auto: the governor's, read
    // back a few times a second; 0 before the first), and the scene's key
    // (nits; Auto only). SDR: 0.
    float white_now() const;
    float key_now() const { return encoding_ == Encoding::Pq && tuning_.white_nits <= 0 ? key_now_ : 0.0f; }

private:
    struct Texture {
        ComPtr<ID3D12Resource> r;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
        UINT w = 0, h = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        void reset() { *this = Texture{}; }
    };
    static constexpr int kLevels = 4;  // half, quarter, eighth, sixteenth

    bool make(Gpu &gpu, UINT out_w, UINT out_h, UINT w, UINT h, Encoding e, std::string &why);
    bool make_feature(Gpu &gpu, int pass, std::string &why);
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
        UINT ui = 0;            // CSResolve: UI correction
        float color = 1.0f;     // CSResolve: Color strength
        float gain = 0;         // CSStill: what a still frame adds; CSMeter: seconds since the frame before
        UINT auto_white = 0;    // CSEncode/CSResolve: the white is the governor's (t4)
        float black_guard = 0;  // CSResolve: how much of the model's lift near black is taken back
        float stability = 0;    // CSResolve: how much of the change's history is kept (0: none read)
    };
    static_assert(sizeof(Constants) == 68);
    // One dispatch: t0-t3 (null where absent), u0, constants; groups of g x g.
    // t4: the exposure governor's state (CSEncode, CSResolve with Auto);
    // t5, t6, u1: CSResolve's motion vectors and the change's history.
    struct Extra {
        ID3D12Resource *t4 = nullptr, *t5 = nullptr, *t6 = nullptr, *u1 = nullptr;
    };
    void dispatch(ID3D12GraphicsCommandList *l, ID3D12PipelineState *pso, ID3D12Resource *const srv[4],
                  ID3D12Resource *uav, const Constants &c, UINT group, const Extra &extra = {});
    // HDR white Auto: the governor brought up to this frame (CSMeter; snap: at once).
    void meter(Gpu &gpu, ID3D12GraphicsCommandList *l, const FrameDesc &picture, bool snap, double capture_time);
    // The governor's state read back (never waited on): white_now_, key_now_.
    void take_exposure(Gpu &gpu);
    // still: UI correction's stillness is brought up to this frame, a still
    // part gaining still_gain (0 to 1: 1 is fully still).
    void motion(ID3D12GraphicsCommandList *l, const FrameDesc &luma_source, bool pq_source, bool reset, bool still,
                float still_gain);
    void evaluate_params(ID3D12Resource *color, ID3D12Resource *output, bool reset);
    void release_features(int from);

    ComPtr<ID3D12Device> device_;
    ComPtr<ID3D12RootSignature> rs_;
    ComPtr<ID3D12PipelineState> encode_pso_, resolve_pso_, luma_pso_, down_pso_, search_pso_, motion_pso_, still_pso_,
        meter_pso_;
    ComPtr<ID3D12DescriptorHeap> heap_;
    UINT heap_size_ = 0, heap_next_ = 0;
    GpuTimer<4> timer_;
    ngx::Parameters params_;
    std::array<ngx::Handle *, Dlss5Tuning::kMaxPasses> features_{};
    std::array<bool, Dlss5Tuning::kMaxPasses> feature_reset_{};
    int passes_made_ = 0;
    int passes_failed_ = 0;  // stack pass count that failed to start (not retried until changed)
    bool runtime_started_ = false;
    bool mv_log_ = false;
    ComPtr<ID3D12Resource> mv_readback_;
    UINT64 mv_fence_ = 0;
    double mv_last_ = 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT mv_fp_{};

    Texture out_, input_, neural_[2], mvec_;
    Texture luma_[2][kLevels], vectors_[kLevels], still_[2];
    // HDR white Auto: the governor's state (1 x 1), exposure_[exposure_cur_] the newest.
    Texture exposure_[2];
    // Temporal stability: the change's history (the picture's size),
    // history_[history_cur_] the newest; valid once a frame has written it.
    Texture history_[2];
    int history_cur_ = 0;
    bool history_valid_ = false;
    int exposure_cur_ = 0;
    bool exposure_valid_ = false;
    double exposure_time_ = 0;  // capture time of the frame the governor was last brought up to
    ComPtr<ID3D12Resource> exposure_readback_;
    UINT64 exposure_fence_ = 0;  // the copy into it is done once the fence is here (0: none pending)
    double exposure_asked_ = 0, exposure_logged_time_ = 0;
    float white_now_ = 0, key_now_ = 0, white_logged_ = 0;
    float cuts_ = 0;
    bool black_guard_ = true;  // GLASIR_DLSS5_BLACK_GUARD=0: off
    int cur_ = 0;               // luma_[cur_] is this frame's pyramid
    int still_cur_ = 0;         // still_[still_cur_] is the newest
    bool still_valid_ = false;
    double still_time_ = 0;     // capture time of the frame the stillness was last brought up to
    bool have_previous_ = false;
    UINT w_ = 0, h_ = 0, out_w_ = 0, out_h_ = 0;
    UINT failed_w_ = 0, failed_h_ = 0;
    Encoding encoding_ = Encoding::Sdr;
    Dlss5Tuning tuning_;
    UINT preset_ = 0, made_preset_ = 0;
    bool enabled_ = false, ok_ = false, broken_ = false, reset_ = true;
    UINT64 evaluates_ = 0, resets_ = 0, failures_ = 0;
    std::string failure_;
};

}  // namespace glasir::native
