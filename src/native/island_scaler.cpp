// SPDX-License-Identifier: MIT
#include "island_scaler.h"

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <format>

#include "d3d12_util.h"
#include "fg_resample.h"  // src/framegen (MPL-2.0), used as it is
#include "fg_sr.h"        // src/framegen (MPL-2.0), used as it is
#include "log.h"
#include "native_util.h"

namespace glasir::native {
namespace {

constexpr DXGI_FORMAT kFormat = DXGI_FORMAT_R10G10B10A2_UNORM;
// NVIDIA's interfaces for the video processor's stream extensions, as mpv's
// d3d11vpp and Chromium set them: RTX Video Super Resolution ({version 1,
// method 2, enable}) and RTX Video HDR ({version 4, method 3, enable bit}).
const GUID kNvidiaPpe = {0xd43ce1b3, 0x1f4b, 0x48ac, {0xba, 0xee, 0xc3, 0xc2, 0x53, 0x75, 0xe6, 0xf7}};
const GUID kNvidiaTrueHdr = {0xfdd62bb4, 0x620b, 0x4fd7, {0x9a, 0xb3, 0x1e, 0x59, 0xd0, 0xd5, 0x44, 0xb3}};
constexpr UINT64 kNvidiaQuiet = 120;  // pictures without NVIDIA's software before nvidia_ran() is false

std::string hr_text(const char *what, HRESULT hr) {
    char text[128];
    std::snprintf(text, sizeof(text), "%s (0x%08lX)", what, static_cast<unsigned long>(hr));
    return text;
}

const char *level_name(int level) {
    static const char *const kNames[] = {"low", "medium", "high", "ultra"};
    return kNames[std::clamp(level, 0, 3)];
}

}  // namespace

std::wstring nvidia_runtime_folder() {
    wchar_t text[MAX_PATH];
    const DWORD n = GetEnvironmentVariableW(L"GLASIR_VFG_RUNTIME", text, MAX_PATH);
    if (n > 0 && n < MAX_PATH) return text;
    wchar_t exe[MAX_PATH];
    const DWORD m = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (!m || m >= MAX_PATH) return {};
    return (std::filesystem::path(exe).parent_path() / L"engine" / L"nvidia-vfg").wstring();
}

IslandScaler::IslandScaler() : sr_(std::make_unique<fg::Sr>()), resample_(std::make_unique<fg::Resample>()) {}

IslandScaler::~IslandScaler() { shutdown(); }

bool IslandScaler::active() const {
    if (!island_ok_) return false;
    return (config_.rtx_hdr && processor_ok_) || (config_.mode == IslandMode::Vsr && processor_ok_) ||
           (config_.mode == IslandMode::Sr && sr_installed_);
}

bool IslandScaler::init(ID3D12Device *device, std::string &why) {
    island_ok_ = island_.create(device, why);
    if (!island_ok_) {
        processor_why_ = sr_why_ = why;
        return false;
    }
    const UINT vendor = d3d12::adapter_vendor(device);
    ComPtr<ID3D11VideoContext> vc;
    if (vendor != 0x10DE) {
        processor_why_ = "RTX VSR and RTX Video HDR need an NVIDIA RTX GPU";
    } else if (FAILED(island_.device()->QueryInterface(IID_PPV_ARGS(&vdev_))) ||
               FAILED(island_.context()->QueryInterface(IID_PPV_ARGS(&vc))) || FAILED(vc.As(&vctx_))) {
        processor_why_ = "the GPU's video processor is not offered here";
        vdev_.Reset();
        vctx_.Reset();
    } else {
        processor_ok_ = true;
    }
    processor_init_why_ = processor_why_;
    sr_folder_ = nvidia_runtime_folder();
    sr_installed_ = vendor == 0x10DE && fg::Sr::runtime_present(sr_folder_);
    if (vendor != 0x10DE)
        sr_why_ = "NVIDIA Super Resolution needs an NVIDIA RTX GPU";
    else if (!sr_installed_)
        sr_why_ = "NVIDIA Super Resolution is not downloaded (Glasir's window offers it, with NVIDIA Video Frame "
                  "Generation)";
    return true;
}

void IslandScaler::configure(const IslandConfig &c) {
    if (!(c == config_)) {  // what failed is tried again, and why it failed is no longer said
        processor_failed_ = false;
        processor_why_ = processor_init_why_;
        sr_failed_w_ = sr_failed_h_ = 0;
    }
    config_ = c;
}

void IslandScaler::release_processor() {
    vp_in_.Reset();
    vp_out_.Reset();
    vp_out_target_ = nullptr;
    vp_.Reset();
    vp_enum_.Reset();
    vp_key_ = ProcessorKey{};
}

void IslandScaler::release() {
    release_processor();
    in_srv_.Reset();
    out_rtv_.Reset();
    in_.reset();
    out_.reset();
    out_state_ = D3D12_RESOURCE_STATE_COMMON;
    mid_.Reset();
    mid_srv_.Reset();
    mid_rtv_.Reset();
    made_.Reset();
    made_srv_.Reset();
    made_rtv_.Reset();
    mid_w_ = mid_h_ = made_w_ = made_h_ = 0;
    resample_->let_go();
    // NVIDIA SR's effect stays (its model loaded): the next size reuses it (fg_sr.h).
    way_.clear();
    scaled_ = hdr_ran_ = false;
    if (island_.context()) island_.context()->ClearState();
}

void IslandScaler::shutdown() {
    release();
    if (sr_) sr_->release();
    if (resample_) resample_->release();
    vctx_.Reset();
    vdev_.Reset();
    island_.destroy();
    island_ok_ = processor_ok_ = processor_failed_ = false;
    sr_installed_ = false;
    sr_failed_w_ = sr_failed_h_ = 0;
    sr_level_set_ = -1;
    nvidia_ran_ = false;
}

bool IslandScaler::island_texture(UINT w, UINT h, ComPtr<ID3D11Texture2D> &t, ComPtr<ID3D11ShaderResourceView> &srv,
                                  ComPtr<ID3D11RenderTargetView> &rtv) {
    t.Reset();
    srv.Reset();
    rtv.Reset();
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = d.ArraySize = 1;
    d.Format = kFormat;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    ID3D11Device *dev = island_.device();
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &t)) || FAILED(dev->CreateShaderResourceView(t.Get(), nullptr, &srv)) ||
        FAILED(dev->CreateRenderTargetView(t.Get(), nullptr, &rtv))) {
        t.Reset();
        srv.Reset();
        rtv.Reset();
        return false;
    }
    return true;
}

bool IslandScaler::make_processor(UINT in_w, UINT in_h, UINT out_w, UINT out_h, Encoding in, bool hdr, bool vsr) {
    const ProcessorKey key{in_w, in_h, out_w, out_h, in, hdr, vsr};
    if (vp_ && key == vp_key_) return true;
    release_processor();
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
    cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    cd.InputWidth = in_w;
    cd.InputHeight = in_h;
    cd.OutputWidth = out_w;
    cd.OutputHeight = out_h;
    cd.InputFrameRate = {60, 1};
    cd.OutputFrameRate = {60, 1};
    cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    HRESULT hr = vdev_->CreateVideoProcessorEnumerator(&cd, &vp_enum_);
    UINT support = 0;
    if (SUCCEEDED(hr)) hr = vp_enum_->CheckVideoProcessorFormat(kFormat, &support);
    if (SUCCEEDED(hr) && !((support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT) &&
                           (support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT)))
        hr = E_NOTIMPL;
    if (SUCCEEDED(hr)) hr = vdev_->CreateVideoProcessor(vp_enum_.Get(), 0, &vp_);
    if (FAILED(hr)) {
        processor_why_ = hr_text("the GPU's video processor could not be made for 10-bit RGB", hr);
        release_processor();
        return false;
    }
    const RECT src{0, 0, LONG(in_w), LONG(in_h)}, dst{0, 0, LONG(out_w), LONG(out_h)};
    vctx_->VideoProcessorSetStreamFrameFormat(vp_.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    vctx_->VideoProcessorSetStreamSourceRect(vp_.Get(), 0, TRUE, &src);
    vctx_->VideoProcessorSetStreamDestRect(vp_.Get(), 0, TRUE, &dst);
    vctx_->VideoProcessorSetOutputTargetRect(vp_.Get(), TRUE, &dst);
    vctx_->VideoProcessorSetStreamAutoProcessingMode(vp_.Get(), 0, FALSE);
    const DXGI_COLOR_SPACE_TYPE sdr = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    const DXGI_COLOR_SPACE_TYPE pq = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
    vctx_->VideoProcessorSetStreamColorSpace1(vp_.Get(), 0, in == Encoding::Pq ? pq : sdr);
    vctx_->VideoProcessorSetOutputColorSpace1(vp_.Get(), hdr || in == Encoding::Pq ? pq : sdr);
    // Both extensions said every time: on, or off (a processor made anew starts with neither).
    struct {
        UINT version, method, enable;
    } vsr_ext = {0x1, 0x2, vsr ? 1u : 0u};
    struct {
        UINT version, method;
        UINT enable : 1;
        UINT reserved : 31;
    } hdr_ext = {0x4, 0x3, hdr ? 1u : 0u, 0};
    hr = vctx_->VideoProcessorSetStreamExtension(vp_.Get(), 0, &kNvidiaPpe, sizeof(vsr_ext), &vsr_ext);
    if (FAILED(hr) && vsr) {
        processor_why_ = hr_text("the NVIDIA driver did not take RTX Video Super Resolution", hr);
        release_processor();
        return false;
    }
    hr = vctx_->VideoProcessorSetStreamExtension(vp_.Get(), 0, &kNvidiaTrueHdr, sizeof(hdr_ext), &hdr_ext);
    if (FAILED(hr) && hdr) {
        processor_why_ = hr_text("the NVIDIA driver did not take RTX Video HDR", hr);
        release_processor();
        return false;
    }
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
    ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    hr = vdev_->CreateVideoProcessorInputView(in_.t11.Get(), vp_enum_.Get(), &ivd, &vp_in_);
    if (FAILED(hr)) {
        processor_why_ = hr_text("the video processor cannot read the picture", hr);
        release_processor();
        return false;
    }
    vp_key_ = key;
    log(L"native: the GPU's video processor on the island: {}x{} to {}x{}{}{}", in_w, in_h, out_w, out_h,
        vsr ? L", RTX Video Super Resolution" : L"", hdr ? L", RTX Video HDR (SDR to HDR10)" : L"");
    return true;
}

bool IslandScaler::run_processor(ID3D11Texture2D *source, ID3D11Texture2D *target, ID3D11VideoProcessorOutputView *) {
    (void)source;  // vp_in_ views it
    if (vp_out_target_ != target || !vp_out_) {
        vp_out_.Reset();
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC od{};
        od.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        const HRESULT hr = vdev_->CreateVideoProcessorOutputView(target, vp_enum_.Get(), &od, &vp_out_);
        if (FAILED(hr)) {
            processor_why_ = hr_text("the video processor cannot write the picture", hr);
            return false;
        }
        vp_out_target_ = target;
    }
    D3D11_VIDEO_PROCESSOR_STREAM st{};
    st.Enable = TRUE;
    st.InputFrameOrField = vp_frame_;
    st.pInputSurface = vp_in_.Get();
    const HRESULT hr = vctx_->VideoProcessorBlt(vp_.Get(), vp_out_.Get(), vp_frame_++, 1, &st);
    if (FAILED(hr)) {
        processor_why_ = hr_text("the video processor failed", hr);
        return false;
    }
    return true;
}

void IslandScaler::idle() {
    ++frames_;
    if (frames_ - last_nvidia_ > kNvidiaQuiet) nvidia_ran_ = false;
}

FrameDesc IslandScaler::record(const StageFrame &f) {
    scaled_ = hdr_ran_ = false;
    way_.clear();
    ++frames_;
    if (frames_ - last_nvidia_ > kNvidiaQuiet) nvidia_ran_ = false;
    if (!island_ok_ || !f.input || f.input.format != kFormat) return f.input;
    const bool sr_here = sr_installed_ && !(sr_failed_w_ == f.input.width && sr_failed_h_ == f.input.height);
    const IslandPlan p = plan_island(config_, processor_ok_ && !processor_failed_, sr_here, f.input.width,
                                     f.input.height, f.input.encoding == Encoding::Sdr, f.out_width, f.out_height);
    if (p.nothing()) return f.input;
    Gpu &gpu = *f.gpu;
    std::string error;

    // The shared textures: the textures they replace may be in use (everything before is let finish).
    if (in_.w != f.input.width || in_.h != f.input.height) {
        gpu.flush();
        release_processor();
        in_srv_.Reset();
        if (!island_.share(f.input.width, f.input.height, kFormat, in_, error) ||
            FAILED(island_.device()->CreateShaderResourceView(in_.t11.Get(), nullptr, &in_srv_))) {
            log(L"native: the island's scaling has no texture for the picture ({})", widen(error));
            in_.reset();
            return f.input;
        }
    }
    if (out_.w != p.out_w || out_.h != p.out_h) {
        gpu.flush();
        vp_out_.Reset();
        vp_out_target_ = nullptr;
        out_rtv_.Reset();
        out_state_ = D3D12_RESOURCE_STATE_COMMON;
        if (!island_.share(p.out_w, p.out_h, kFormat, out_, error) ||
            FAILED(island_.device()->CreateRenderTargetView(out_.t11.Get(), nullptr, &out_rtv_))) {
            log(L"native: the island's scaling has no texture for its picture ({})", widen(error));
            out_.reset();
            return f.input;
        }
    }

    // The video processor (RTX VSR, RTX Video HDR).
    ID3D11Texture2D *vp_target = out_.t11.Get();
    if (p.processor()) {
        if (p.sr) {
            if ((mid_w_ != p.vp_w || mid_h_ != p.vp_h) && island_texture(p.vp_w, p.vp_h, mid_, mid_srv_, mid_rtv_)) {
                mid_w_ = p.vp_w;
                mid_h_ = p.vp_h;
            }
            vp_target = mid_.Get();
        }
        if (!vp_target ||
            !make_processor(f.input.width, f.input.height, p.vp_w, p.vp_h, f.input.encoding, p.hdr, p.vsr)) {
            processor_failed_ = true;
            log(L"native: {}; RTX VSR and RTX Video HDR stay off", widen(processor_why_));
            return f.input;
        }
    }

    // NVIDIA SR (fg_sr.h): made, or given buffers of the new sizes, before the frame is handed over.
    if (p.sr) {
        const UINT src_w = p.vp_w, src_h = p.vp_h;
        if (!sr_->ready() || sr_->in_width() != src_w || sr_->in_height() != src_h || sr_->out_width() != p.sr_w ||
            sr_->out_height() != p.sr_h) {
            if (!sdk_started_) {
                sdk_started_ = true;
                if (on_sdk_start_) on_sdk_start_();
            }
            if (!sr_->create(island_.device(), src_w, src_h, p.sr_w, p.sr_h, true, sr_folder_,
                             fg::SrLevel(int(fg::SrLevel::low) + std::clamp(config_.sr_level, 0, 3)), error)) {
                sr_why_ = error;
                sr_failed_w_ = f.input.width;
                sr_failed_h_ = f.input.height;
                log(L"native: NVIDIA Super Resolution cannot scale the picture ({}); FSR 1 does", widen(error));
                return f.input;
            }
            sr_level_set_ = config_.sr_level;
            sr_why_.clear();
            sr_failed_w_ = sr_failed_h_ = 0;
            log(L"native: NVIDIA Video Super Resolution {}: the {}x{} picture is made {}x{}{} (quality {}, 10-bit)",
                widen(sr_->version()), src_w, src_h, p.sr_w, p.sr_h,
                p.resample ? std::format(L", then {}x{} for its place", p.out_w, p.out_h) : std::wstring(),
                widen(level_name(config_.sr_level)));
        } else if (sr_level_set_ != config_.sr_level) {
            sr_->set_level(fg::SrLevel(int(fg::SrLevel::low) + std::clamp(config_.sr_level, 0, 3)));
            sr_level_set_ = config_.sr_level;
            log(L"native: NVIDIA Super Resolution quality {}", widen(level_name(config_.sr_level)));
        }
        if (p.resample) {
            if ((made_w_ != p.sr_w || made_h_ != p.sr_h) && island_texture(p.sr_w, p.sr_h, made_, made_srv_, made_rtv_)) {
                made_w_ = p.sr_w;
                made_h_ = p.sr_h;
            }
            if ((!resample_->ready() && !resample_->create(island_.device(), error)) || !made_ ||
                !resample_->prepare(p.out_w, p.sr_h)) {
                log(L"native: NVIDIA Super Resolution has no texture for taking its picture to its place");
                sr_failed_w_ = f.input.width;
                sr_failed_h_ = f.input.height;
                return f.input;
            }
        }
    }

    // On the Direct3D 12 queue: the picture into the shared texture, then the island goes on.
    ID3D12GraphicsCommandList *l = gpu.list();
    d3d12::barrier(l, f.input.resource, kReadState, D3D12_RESOURCE_STATE_COPY_SOURCE);
    d3d12::barrier(l, in_.r12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    l->CopyResource(in_.r12.Get(), f.input.resource);
    d3d12::barrier(l, in_.r12.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    d3d12::barrier(l, f.input.resource, D3D12_RESOURCE_STATE_COPY_SOURCE, kReadState);
    if (out_state_ != D3D12_RESOURCE_STATE_COMMON) {
        d3d12::barrier(l, out_.r12.Get(), out_state_, D3D12_RESOURCE_STATE_COMMON);
        out_state_ = D3D12_RESOURCE_STATE_COMMON;
    }
    gpu.submit();
    island_.island_wait(island_.hand_over(gpu.direct_queue()));

    ID3D11DeviceContext *ctx = island_.context();
    bool ok = true;
    if (p.processor()) {
        ok = run_processor(in_.t11.Get(), vp_target, nullptr);
        if (!ok) {
            processor_failed_ = true;
            log(L"native: {}; RTX VSR and RTX Video HDR stay off", widen(processor_why_));
        }
    }
    if (ok && p.sr) {
        ID3D11ShaderResourceView *source = p.processor() ? mid_srv_.Get() : in_srv_.Get();
        ID3D11RenderTargetView *target = p.resample ? made_rtv_.Get() : out_rtv_.Get();
        ok = sr_->draw(ctx, source, target, 0, 0, error);
        if (ok && p.resample)
            ok = resample_->draw(ctx, made_srv_.Get(), p.sr_w, p.sr_h, out_rtv_.Get(), 0, 0, p.out_w, p.out_h);
        if (!ok) {
            sr_why_ = error.empty() ? "no texture for taking its picture to its place" : error;
            sr_failed_w_ = f.input.width;
            sr_failed_h_ = f.input.height;
            sr_->release();
            log(L"native: NVIDIA Super Resolution failed ({}); FSR 1 scales instead", widen(sr_why_));
        }
    }
    ctx->ClearState();
    gpu.wait(island_.from_fence(), island_.island_done());
    if (!ok) return f.input;  // the output was not made: the D3D12 scaler takes the picture as it came

    d3d12::barrier(gpu.list(), out_.r12.Get(), D3D12_RESOURCE_STATE_COMMON, kReadState);
    out_state_ = kReadState;
    scaled_ = p.vsr || p.sr;
    hdr_ran_ = p.hdr;
    nvidia_ran_ = true;
    last_nvidia_ = frames_;
    if (p.hdr) way_ = "RTX Video HDR";
    if (p.vsr) way_ += std::format("{}RTX VSR to {}x{}", way_.empty() ? "" : ", ", p.out_w, p.out_h);
    if (p.sr)
        way_ += std::format("{}NVIDIA SR {} to {}x{}{}", way_.empty() ? "" : ", ", level_name(config_.sr_level), p.sr_w,
                            p.sr_h, p.resample ? ", Catmull-Rom to its place" : "");
    FrameDesc d;
    d.resource = out_.r12.Get();
    d.width = p.out_w;
    d.height = p.out_h;
    d.format = kFormat;
    d.encoding = p.hdr ? Encoding::Pq : f.input.encoding;
    d.shared = out_.handle;
    return d;
}

}  // namespace glasir::native
