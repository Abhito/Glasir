// SPDX-License-Identifier: MIT
#include "dlss5_stage.h"

#include <dxgi1_4.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <format>
#include <vector>

#include "log.h"
#include "native_util.h"
// fxc output (CMakeLists.txt): dlss5.hlsl.
#include "native_dlss5_down_cs.h"
#include "native_dlss5_encode_cs.h"
#include "native_dlss5_luma_cs.h"
#include "native_dlss5_meter_cs.h"
#include "native_dlss5_motion_cs.h"
#include "native_dlss5_resolve_cs.h"
#include "native_dlss5_search_cs.h"
#include "native_dlss5_still_cs.h"

namespace glasir::native {
namespace {

constexpr DXGI_FORMAT kPictureFormat = DXGI_FORMAT_R10G10B10A2_UNORM;
constexpr DXGI_FORMAT kLumaFormat = DXGI_FORMAT_R16_FLOAT;
constexpr DXGI_FORMAT kVectorFormat = DXGI_FORMAT_R16G16_FLOAT;
constexpr DXGI_FORMAT kStillFormat = DXGI_FORMAT_R16_FLOAT;
constexpr DXGI_FORMAT kExposureFormat = DXGI_FORMAT_R32G32B32A32_FLOAT;
constexpr DXGI_FORMAT kHistoryFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;  // the change (signed) and the source's luma
constexpr double kExposureReadSeconds = 0.25;  // HDR white Auto: how often the governor's state is read back
constexpr double kStillSeconds = 1.0;  // UI correction: how long a part is still before it counts as still
constexpr D3D12_RESOURCE_STATES kSrv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr D3D12_RESOURCE_STATES kUav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
constexpr UINT kSrvs = 7, kUavs = 2;          // t0-t6, u0-u1
constexpr UINT kDescriptorsPerDispatch = kSrvs + kUavs;
constexpr UINT kDispatchRing = 512;          // a ring: more than the dispatches of the frames in flight

// The runtime and the relay: loaded once in the process and never unloaded
// (NGX keeps state of its own until the process ends).
struct Runtime {
    bool loaded = false;
    std::string failure;
    ngx::InitExtFn init = nullptr;
    ngx::CreateFn create = nullptr;
    ngx::EvaluateFn evaluate = nullptr;
    ngx::ReleaseFn release = nullptr;
    ngx::ShutdownFn shutdown = nullptr;
    ngx::RelayInitFn relay_init = nullptr;
    ngx::RelayCreateFn relay_create = nullptr;
    ngx::RelayEvaluateFn relay_evaluate = nullptr;
    ngx::RelayReleaseFn relay_release = nullptr;
    ngx::RelayShutdownFn relay_shutdown = nullptr;
    std::wstring data_path;
};
Runtime g_runtime;

std::wstring engine_dir() {
    wchar_t exe[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (!n || n >= MAX_PATH) return {};
    return (std::filesystem::path(exe).parent_path() / L"engine").wstring();
}

bool load_runtime(std::string &why) {
    if (g_runtime.loaded) return true;
    if (!g_runtime.failure.empty()) {
        why = g_runtime.failure;
        return false;
    }
    const std::wstring engine = engine_dir();
    const std::wstring dll = engine + L"\\nvngx_dlssnr.dll", relay = engine + L"\\ngxhost\\nvngx.dll";
    auto fail = [&](std::string text) {
        g_runtime.failure = std::move(text);
        why = g_runtime.failure;
        return false;
    };
    if (GetFileAttributesW(dll.c_str()) == INVALID_FILE_ATTRIBUTES)
        return fail("DLSS 5 is not downloaded (nvngx_dlssnr.dll is not in engine; Glasir.exe --setup offers it)");
    if (GetFileAttributesW(relay.c_str()) == INVALID_FILE_ATTRIBUTES)
        return fail("engine\\ngxhost\\nvngx.dll, Glasir's own, is missing (install Glasir again)");
    const HMODULE m = LoadLibraryExW(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!m) return fail(std::format("nvngx_dlssnr.dll did not load (error {})", GetLastError()));
    const HMODULE r = LoadLibraryExW(relay.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!r) return fail(std::format("engine\\ngxhost\\nvngx.dll did not load (error {})", GetLastError()));
    Runtime &t = g_runtime;
    t.init = reinterpret_cast<ngx::InitExtFn>(GetProcAddress(m, "NVSDK_NGX_D3D12_Init_Ext"));
    t.create = reinterpret_cast<ngx::CreateFn>(GetProcAddress(m, "NVSDK_NGX_D3D12_CreateFeature"));
    t.evaluate = reinterpret_cast<ngx::EvaluateFn>(GetProcAddress(m, "NVSDK_NGX_D3D12_EvaluateFeature"));
    t.release = reinterpret_cast<ngx::ReleaseFn>(GetProcAddress(m, "NVSDK_NGX_D3D12_ReleaseFeature"));
    t.shutdown = reinterpret_cast<ngx::ShutdownFn>(GetProcAddress(m, "NVSDK_NGX_D3D12_Shutdown1"));
    t.relay_init = reinterpret_cast<ngx::RelayInitFn>(GetProcAddress(r, "RelayInitExt"));
    t.relay_create = reinterpret_cast<ngx::RelayCreateFn>(GetProcAddress(r, "RelayCreate"));
    t.relay_evaluate = reinterpret_cast<ngx::RelayEvaluateFn>(GetProcAddress(r, "RelayEvaluate"));
    t.relay_release = reinterpret_cast<ngx::RelayReleaseFn>(GetProcAddress(r, "RelayRelease"));
    t.relay_shutdown = reinterpret_cast<ngx::RelayShutdownFn>(GetProcAddress(r, "RelayShutdown"));
    if (!t.init || !t.create || !t.evaluate || !t.release)
        return fail("nvngx_dlssnr.dll lacks the calls Glasir makes (another version?)");
    if (!t.relay_init || !t.relay_create || !t.relay_evaluate || !t.relay_release || !t.relay_shutdown)
        return fail("engine\\ngxhost\\nvngx.dll is not Glasir's relay");
    // NGX writes its logs and caches under the data path: a folder of Glasir's.
    t.data_path = engine + L"\\ngx\\";
    std::error_code ec;
    std::filesystem::create_directories(t.data_path, ec);
    t.loaded = true;
    return true;
}

// The runtime's calls, guarded: a fault inside NVIDIA's DLL is a failure, not a crash.
ngx::Result guarded_init(ID3D12Device *d, DWORD *code) {
    __try {
        return g_runtime.relay_init(g_runtime.init, ngx::kRuntimeAppId, g_runtime.data_path.c_str(), d,
                                    ngx::kVersionApi, nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *code = GetExceptionCode();
        return ngx::kRaised;
    }
}
ngx::Result guarded_create(ID3D12GraphicsCommandList *l, ngx::Parameter *p, ngx::Handle **h, DWORD *code) {
    __try {
        return g_runtime.relay_create(g_runtime.create, l, ngx::kFeatureNeuralRendering, p, h);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *code = GetExceptionCode();
        return ngx::kRaised;
    }
}
ngx::Result guarded_evaluate(ID3D12GraphicsCommandList *l, const ngx::Handle *h, const ngx::Parameter *p, DWORD *code) {
    __try {
        return g_runtime.relay_evaluate(g_runtime.evaluate, l, h, p);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *code = GetExceptionCode();
        return ngx::kRaised;
    }
}
ngx::Result guarded_release(ngx::Handle *h, DWORD *code) {
    __try {
        return g_runtime.relay_release(g_runtime.release, h);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *code = GetExceptionCode();
        return ngx::kRaised;
    }
}
ngx::Result guarded_shutdown(ID3D12Device *d, DWORD *code) {
    __try {
        return g_runtime.shutdown ? g_runtime.relay_shutdown(g_runtime.shutdown, d) : ngx::kSuccess;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *code = GetExceptionCode();
        return ngx::kRaised;
    }
}

std::string ngx_text(ngx::Result r, DWORD code) {
    return code ? std::format("an exception 0x{:08X} inside NVIDIA's DLL", code)
                : std::format("0x{:08X} {}", r, ngx::result_name(r));
}

UINT groups(UINT n, UINT g) { return (n + g - 1) / g; }

}  // namespace

Dlss5Stage::~Dlss5Stage() { shutdown(); }

void Dlss5Stage::set_tuning(const Dlss5Tuning &t) {
    Dlss5Tuning n = t;
    n.intensity = std::clamp(t.intensity, 0.0f, 1.0f);
    n.white_nits = t.white_nits <= 0 ? 0.0f : std::clamp(t.white_nits, 80.0f, 10000.0f);  // 0: Auto
    n.preset = std::clamp(t.preset, 0, 1);
    n.style = std::clamp(t.style, 0, 2);
    n.local_tone = std::clamp(t.local_tone, 0.0f, 1.0f);
    n.structure = std::clamp(t.structure, 0.0f, 1.0f);
    n.skin = std::clamp(t.skin, 0.0f, 1.0f);
    n.color = std::clamp(t.color, 0.0f, 1.0f);
    n.passes = std::clamp(t.passes, 1, Dlss5Tuning::kMaxPasses);
    n.scale = std::clamp(t.scale, 50, 100);
    n.stability = std::clamp(t.stability, 0.0f, 1.0f);
    // Another preset or size may start where this one could not.
    if (UINT(n.preset) != preset_ || n.scale != tuning_.scale) failed_w_ = failed_h_ = 0;
    if (UINT(n.preset) != preset_ || n.scale != tuning_.scale || n.passes != tuning_.passes) passes_failed_ = 0;
    if (n.ui_correction && !tuning_.ui_correction) still_valid_ = false;  // it starts again from nothing
    if (n.white_nits <= 0 && tuning_.white_nits > 0) exposure_valid_ = false;  // Auto again: the governor snaps
    preset_ = UINT(n.preset);
    tuning_ = n;
}

bool Dlss5Stage::init(ID3D12Device *device, std::string &why) {
    failure_.clear();
    broken_ = false;
    // An NVIDIA GPU (the RTX generation is the setting's: [dlss5] enabled = auto).
    {
        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGIAdapter1> adapter;
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) &&
            SUCCEEDED(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))) &&
            SUCCEEDED(adapter->GetDesc1(&desc)) && desc.VendorId != 0x10DE) {
            why = failure_ = "DLSS 5 needs an NVIDIA RTX 30, 40 or 50 series GPU";
            return ok_ = false;
        }
    }
    if (!load_runtime(why)) {
        failure_ = why;
        return ok_ = false;
    }
    device_ = device;
    if (!runtime_started_) {
        const double t0 = now_seconds();
        DWORD code = 0;
        const ngx::Result r = guarded_init(device, &code);
        if (ngx::failed(r) || code) {
            why = failure_ = "DLSS 5's runtime did not start (" + ngx_text(r, code) + ")";
            return ok_ = false;
        }
        runtime_started_ = true;
        log(L"native: DLSS 5's runtime started on the device in {:.0f} ms (nvngx_dlssnr.dll through engine\\ngxhost\\nvngx.dll)",
            (now_seconds() - t0) * 1000);
    }

    // The compute passes.
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kSrvs, 0, 0, 0},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, kUavs, 0, 0, 0}};
    D3D12_ROOT_PARAMETER params[3]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.Num32BitValues = sizeof(Constants) / 4;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable = {1, &ranges[0]};
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable = {1, &ranges[1]};
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    const D3D12_ROOT_SIGNATURE_DESC rd{3, params, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    if (!d3d12::root_signature(device, rd, rs_, why)) {
        failure_ = why;
        return ok_ = false;
    }
    auto pso = [&](const void *cs, size_t size, ComPtr<ID3D12PipelineState> &out) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = rs_.Get();
        pd.CS = {cs, size};
        return SUCCEEDED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&out)));
    };
    if (!pso(g_native_dlss5_encode_cs, sizeof(g_native_dlss5_encode_cs), encode_pso_) ||
        !pso(g_native_dlss5_resolve_cs, sizeof(g_native_dlss5_resolve_cs), resolve_pso_) ||
        !pso(g_native_dlss5_still_cs, sizeof(g_native_dlss5_still_cs), still_pso_) ||
        !pso(g_native_dlss5_luma_cs, sizeof(g_native_dlss5_luma_cs), luma_pso_) ||
        !pso(g_native_dlss5_down_cs, sizeof(g_native_dlss5_down_cs), down_pso_) ||
        !pso(g_native_dlss5_search_cs, sizeof(g_native_dlss5_search_cs), search_pso_) ||
        !pso(g_native_dlss5_motion_cs, sizeof(g_native_dlss5_motion_cs), motion_pso_) ||
        !pso(g_native_dlss5_meter_cs, sizeof(g_native_dlss5_meter_cs), meter_pso_)) {
        why = failure_ = "the DLSS 5 stage's compute pipelines could not be made";
        return ok_ = false;
    }
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kDescriptorsPerDispatch * kDispatchRing,
                                  D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap_)))) {
        why = failure_ = "the DLSS 5 stage's descriptor heap could not be made";
        return ok_ = false;
    }
    heap_size_ = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    wchar_t v[4]{};
    mv_log_ = GetEnvironmentVariableW(L"GLASIR_DLSS5_MV_LOG", v, 4) && v[0] == L'1';
    v[0] = 0;
    black_guard_ = !(GetEnvironmentVariableW(L"GLASIR_DLSS5_BLACK_GUARD", v, 4) && v[0] == L'0');
    if (!black_guard_) log(L"native: DLSS 5's black guard is off (GLASIR_DLSS5_BLACK_GUARD=0)");
    return ok_ = true;
}

void Dlss5Stage::release_features(int from) {
    for (int i = Dlss5Tuning::kMaxPasses - 1; i >= from; --i) {
        if (!features_[i]) continue;
        DWORD code = 0;
        const ngx::Result r = guarded_release(features_[i], &code);
        if (ngx::failed(r) || code)
            log(L"native: DLSS 5's feature {} could not be released ({})", i + 1, widen(ngx_text(r, code)));
        features_[i] = nullptr;
    }
    passes_made_ = std::min(passes_made_, from);
}

void Dlss5Stage::release() {
    release_features(0);
    out_.reset();
    input_.reset();
    for (auto &t : neural_) t.reset();
    mvec_.reset();
    for (auto &set : luma_)
        for (auto &t : set) t.reset();
    for (auto &t : vectors_) t.reset();
    for (auto &t : still_) t.reset();
    still_valid_ = false;
    for (auto &t : exposure_) t.reset();
    exposure_valid_ = false;
    exposure_time_ = 0;
    for (auto &t : history_) t.reset();
    history_valid_ = false;
    exposure_readback_.Reset();
    exposure_fence_ = 0;
    white_now_ = key_now_ = white_logged_ = 0;
    timer_.release();
    mv_readback_.Reset();
    mv_fence_ = 0;
    have_previous_ = false;
    w_ = h_ = out_w_ = out_h_ = 0;
    failed_w_ = failed_h_ = 0;
    passes_failed_ = 0;
    reset_ = true;
}

void Dlss5Stage::shutdown() {
    release();
    if (runtime_started_ && device_) {
        DWORD code = 0;
        const ngx::Result r = guarded_shutdown(device_.Get(), &code);
        if (ngx::failed(r) || code) log(L"native: DLSS 5's runtime did not shut down cleanly ({})", widen(ngx_text(r, code)));
        else log(L"native: DLSS 5's runtime shut down ({} evaluates, {} history resets)", evaluates_, resets_);
        runtime_started_ = false;
    }
    encode_pso_.Reset();
    resolve_pso_.Reset();
    still_pso_.Reset();
    luma_pso_.Reset();
    down_pso_.Reset();
    search_pso_.Reset();
    motion_pso_.Reset();
    meter_pso_.Reset();
    rs_.Reset();
    heap_.Reset();
    device_.Reset();
    ok_ = false;
}

bool Dlss5Stage::texture(Texture &t, UINT w, UINT h, DXGI_FORMAT f, D3D12_RESOURCE_STATES state) {
    t.reset();
    const D3D12_HEAP_PROPERTIES hp = d3d12::heap(D3D12_HEAP_TYPE_DEFAULT);
    const D3D12_RESOURCE_DESC d = d3d12::texture_desc(w, h, f, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    if (FAILED(device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&t.r))))
        return false;
    t.state = state;
    t.w = w;
    t.h = h;
    t.format = f;
    return true;
}

void Dlss5Stage::to(ID3D12GraphicsCommandList *l, Texture &t, D3D12_RESOURCE_STATES state) {
    if (!t.r || t.state == state) return;
    d3d12::barrier(l, t.r.Get(), t.state, state);
    t.state = state;
}

// Everything at a new size or encoding: the textures (the output at the
// picture's size, the rest at the model's), then the first feature.
bool Dlss5Stage::make(Gpu &gpu, UINT out_w, UINT out_h, UINT w, UINT h, Encoding e, std::string &why) {
    gpu.flush();  // what it replaces may still be in use
    release();
    bool ok = texture(out_, out_w, out_h, kPictureFormat, kReadState) && texture(mvec_, w, h, kVectorFormat, kSrv) &&
              texture(input_, w, h, kPictureFormat, kSrv) && texture(neural_[0], w, h, kPictureFormat, kUav) &&
              texture(neural_[1], w, h, kPictureFormat, kUav) &&
              texture(history_[0], out_w, out_h, kHistoryFormat, kSrv) &&
              texture(history_[1], out_w, out_h, kHistoryFormat, kSrv);
    UINT lw = w, lh = h;
    for (int i = 0; ok && i < kLevels; ++i) {
        lw = std::max(1u, (lw + 1) / 2);
        lh = std::max(1u, (lh + 1) / 2);
        ok = texture(luma_[0][i], lw, lh, kLumaFormat, kSrv) && texture(luma_[1][i], lw, lh, kLumaFormat, kSrv) &&
             texture(vectors_[i], lw, lh, kVectorFormat, kSrv);
        if (ok && i == 0)
            ok = texture(still_[0], lw, lh, kStillFormat, kSrv) && texture(still_[1], lw, lh, kStillFormat, kSrv);
    }
    if (ok && e == Encoding::Pq)
        ok = texture(exposure_[0], 1, 1, kExposureFormat, kSrv) && texture(exposure_[1], 1, 1, kExposureFormat, kSrv);
    if (!ok) {
        why = "textures could not be made";
        release();
        return false;
    }
    if (!timer_.ready() && !timer_.init(device_.Get(), gpu.direct_queue()))
        log(L"native: DLSS 5's GPU time cannot be measured here");
    w_ = w;
    h_ = h;
    out_w_ = out_w;
    out_h_ = out_h;
    encoding_ = e;
    made_preset_ = preset_;
    const double t0 = now_seconds();
    if (!make_feature(gpu, 0, why)) {
        release();
        return false;
    }
    reset_ = true;
    if (w == out_w && h == out_h)
        log(L"native: DLSS 5 at {}x{} ({}, preset {}), started in {:.0f} ms", w, h, widen(input_way()), preset_,
            (now_seconds() - t0) * 1000);
    else
        log(L"native: DLSS 5 at {}x{} for a {}x{} picture ({} %; {}, preset {}), started in {:.0f} ms", w, h, out_w,
            out_h, tuning_.scale, widen(input_way()), preset_, (now_seconds() - t0) * 1000);
    return true;
}

// One stack pass's feature, at the model's size, recorded on the direct queue's list.
bool Dlss5Stage::make_feature(Gpu &gpu, int pass, std::string &why) {
    const UINT w = w_, h = h_;
    params_.Reset();
    params_.Set("CreationNodeMask", 1u);
    params_.Set("VisibilityNodeMask", 1u);
    params_.Set("Width", w);
    params_.Set("Height", h);
    params_.Set("OutWidth", w);
    params_.Set("OutHeight", h);
    params_.Set("DLSSNR.Width", w);
    params_.Set("DLSSNR.Height", h);
    params_.Set("DLSSNR.InputWidth", w);
    params_.Set("DLSSNR.InputHeight", h);
    params_.Set("DLSSNR.OutputWidth", w);
    params_.Set("DLSSNR.OutputHeight", h);
    params_.Set("DLSSNR.Output.Width", w);
    params_.Set("DLSSNR.Output.Height", h);
    params_.Set("DLSSNR.Upscaling", 0u);
    params_.Set("DLSSNR.Scale", 1.0f);
    params_.Set("DLSSNR.ScalingRatio", 1.0f);
    params_.Set("DLSSNR.Hint.Render.Preset", made_preset_);
    params_.Set("PerfQualityValue", 0);
    params_.Set("DLSS.Feature.Create.Flags", 0);
    DWORD code = 0;
    ngx::Handle *handle = nullptr;
    const ngx::Result r = guarded_create(gpu.list(), &params_, &handle, &code);
    gpu.flush();
    if (ngx::failed(r) || code || !handle) {
        why = pass == 0 ? "DLSS 5 could not start at this size (" + ngx_text(r, code) + ")"
                        : std::format("DLSS 5's stack pass {} could not start ({})", pass + 1, ngx_text(r, code));
        return false;
    }
    features_[pass] = handle;
    feature_reset_[pass] = true;
    passes_made_ = std::max(passes_made_, pass + 1);
    return true;
}

void Dlss5Stage::dispatch(ID3D12GraphicsCommandList *l, ID3D12PipelineState *pso, ID3D12Resource *const srv[4],
                          ID3D12Resource *uav, const Constants &c, UINT group, const Extra &extra) {
    const UINT base = heap_next_ * kDescriptorsPerDispatch;
    heap_next_ = (heap_next_ + 1) % kDispatchRing;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap_->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = heap_->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += SIZE_T(base) * heap_size_;
    gpu.ptr += UINT64(base) * heap_size_;
    for (UINT i = 0; i < kSrvs; ++i) {
        ID3D12Resource *r = i < 4 ? srv[i] : i == 4 ? extra.t4 : i == 5 ? extra.t5 : extra.t6;
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        v.Format = r ? r->GetDesc().Format : kPictureFormat;
        D3D12_CPU_DESCRIPTOR_HANDLE at{cpu.ptr + SIZE_T(i) * heap_size_};
        device_->CreateShaderResourceView(r, &v, at);
    }
    for (UINT i = 0; i < kUavs; ++i) {
        ID3D12Resource *r = i == 0 ? uav : extra.u1;
        D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
        u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        u.Format = r ? r->GetDesc().Format : kPictureFormat;
        device_->CreateUnorderedAccessView(r, nullptr, &u,
                                           D3D12_CPU_DESCRIPTOR_HANDLE{cpu.ptr + SIZE_T(kSrvs + i) * heap_size_});
    }
    ID3D12DescriptorHeap *heaps[] = {heap_.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(rs_.Get());
    l->SetPipelineState(pso);
    l->SetComputeRoot32BitConstants(0, sizeof(Constants) / 4, &c, 0);
    l->SetComputeRootDescriptorTable(1, gpu);
    l->SetComputeRootDescriptorTable(2, D3D12_GPU_DESCRIPTOR_HANDLE{gpu.ptr + UINT64(kSrvs) * heap_size_});
    l->Dispatch(groups(c.size[0], group), groups(c.size[1], group), 1);
}

// This frame's luma pyramid, and the vectors from it to the frame before's
// (zero when there is none, or the history starts again).
// still: UI correction's stillness follows (CSStill), by still_gain.
void Dlss5Stage::motion(ID3D12GraphicsCommandList *l, const FrameDesc &source, bool pq_source, bool reset, bool still,
                        float still_gain) {
    Texture *cur = luma_[cur_], *prev = luma_[cur_ ^ 1];
    Constants c{};
    c.white_nits = tuning_.white_nits > 0 ? tuning_.white_nits : Dlss5Tuning::kDefaultWhiteNits;
    // Level 0 (half size) from the picture, then each from the one before.
    to(l, cur[0], kUav);
    {
        ID3D12Resource *srv[4] = {source.resource, nullptr, nullptr, nullptr};
        c.size[0] = cur[0].w;
        c.size[1] = cur[0].h;
        c.src[0] = source.width;
        c.src[1] = source.height;
        c.mode = pq_source ? 1u : 0u;
        dispatch(l, luma_pso_.Get(), srv, cur[0].r.Get(), c, 16);
    }
    to(l, cur[0], kSrv);
    for (int i = 1; i < kLevels; ++i) {
        to(l, cur[i], kUav);
        ID3D12Resource *srv[4] = {cur[i - 1].r.Get(), nullptr, nullptr, nullptr};
        c.size[0] = cur[i].w;
        c.size[1] = cur[i].h;
        c.mode = 0;
        dispatch(l, down_pso_.Get(), srv, cur[i].r.Get(), c, 16);
        to(l, cur[i], kSrv);
    }
    const bool search = !reset && have_previous_;
    if (search) {
        // Coarse to fine: +-4 at a sixteenth (+-64 pixels of the picture), then
        // +-2, +-1, +-1 around the vector from the level below.
        static constexpr UINT kRadius[kLevels] = {1, 1, 2, 4};
        static constexpr UINT kWindow[kLevels] = {1, 2, 2, 2};
        for (int i = kLevels - 1; i >= 0; --i) {
            to(l, vectors_[i], kUav);
            ID3D12Resource *srv[4] = {cur[i].r.Get(), prev[i].r.Get(),
                                      i + 1 < kLevels ? vectors_[i + 1].r.Get() : nullptr, nullptr};
            c.size[0] = cur[i].w;
            c.size[1] = cur[i].h;
            c.radius = kRadius[i];
            c.window = kWindow[i];
            c.lambda = 0.004f;
            c.has_prediction = i + 1 < kLevels ? 1u : 0u;
            c.mode = i == 0 ? 1u : 0u;  // the finest: a fraction of a pixel too
            dispatch(l, search_pso_.Get(), srv, vectors_[i].r.Get(), c, 8);
            to(l, vectors_[i], kSrv);
        }
    }
    // UI correction: how long each part has been still (from nothing after a reset).
    if (still) {
        Texture &was = still_[still_cur_], &now = still_[still_cur_ ^ 1];
        to(l, now, kUav);
        ID3D12Resource *srv[4] = {cur[0].r.Get(), prev[0].r.Get(), vectors_[0].r.Get(), was.r.Get()};
        Constants k{};
        k.size[0] = now.w;
        k.size[1] = now.h;
        k.mode = search && still_valid_ ? 0u : 1u;
        k.gain = still_gain;
        dispatch(l, still_pso_.Get(), srv, now.r.Get(), k, 16);
        to(l, now, kSrv);
        still_cur_ ^= 1;
        still_valid_ = true;
    }
    // DLSSNR.MVec at the picture's size, in its pixels (zero without a search).
    to(l, mvec_, kUav);
    {
        ID3D12Resource *srv[4] = {vectors_[0].r.Get(), nullptr, nullptr, nullptr};
        c.size[0] = mvec_.w;
        c.size[1] = mvec_.h;
        c.scale = search ? float(mvec_.w) / float(vectors_[0].w) : 0.0f;
        dispatch(l, motion_pso_.Get(), srv, mvec_.r.Get(), c, 16);
    }
    to(l, mvec_, kSrv);
    // GLASIR_DLSS5_MV_LOG: this frame's half-size vectors, read back later.
    if (mv_log_ && search && !mv_fence_ && now_seconds() - mv_last_ >= 2.0) {
        const D3D12_RESOURCE_DESC d = vectors_[0].r->GetDesc();
        UINT64 bytes = 0;
        device_->GetCopyableFootprints(&d, 0, 1, 0, &mv_fp_, nullptr, nullptr, &bytes);
        if (!mv_readback_) {
            const D3D12_HEAP_PROPERTIES hp = d3d12::heap(D3D12_HEAP_TYPE_READBACK);
            D3D12_RESOURCE_DESC b{};
            b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            b.Width = bytes;
            b.Height = b.DepthOrArraySize = b.MipLevels = 1;
            b.SampleDesc.Count = 1;
            b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&mv_readback_));
        }
        if (mv_readback_) {
            to(l, vectors_[0], D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_TEXTURE_COPY_LOCATION dst{mv_readback_.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            dst.PlacedFootprint = mv_fp_;
            D3D12_TEXTURE_COPY_LOCATION src{vectors_[0].r.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            src.SubresourceIndex = 0;
            l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            to(l, vectors_[0], kSrv);
            mv_fence_ = 1;  // the fence value is known once submitted: take_motion asks for the next one
            mv_last_ = now_seconds();
        }
    }
    cur_ ^= 1;
    have_previous_ = true;
}

void Dlss5Stage::evaluate_params(ID3D12Resource *color, ID3D12Resource *output, bool reset) {
    params_.Reset();
    params_.Set("DLSSNR.Color", color);
    params_.Set("DLSSNR.Output", output);
    params_.Set("DLSSNR.MVec", mvec_.r.Get());
    params_.Set("Width", w_);
    params_.Set("Height", h_);
    params_.Set("OutWidth", w_);
    params_.Set("OutHeight", h_);
    for (const char *k : {"DLSSNR.ColorSubrectBaseX", "DLSSNR.ColorSubrectBaseY", "DLSSNR.MVecSubrectBaseX",
                          "DLSSNR.MVecSubrectBaseY", "DLSSNR.OutputSubrectBaseX", "DLSSNR.OutputSubrectBaseY"})
        params_.Set(k, 0u);
    params_.Set("DLSSNR.ColorSubrectWidth", w_);
    params_.Set("DLSSNR.ColorSubrectHeight", h_);
    params_.Set("DLSSNR.MVecSubrectWidth", w_);
    params_.Set("DLSSNR.MVecSubrectHeight", h_);
    params_.Set("DLSSNR.OutputSubrectWidth", w_);
    params_.Set("DLSSNR.OutputSubrectHeight", h_);
    params_.Set("DLSSNR.MVecScaleX", 1.0f);
    params_.Set("DLSSNR.MVecScaleY", 1.0f);
    params_.Set("DLSSNR.Enabled", 1u);
    params_.Set("DLSSNR.Reset", reset ? 1u : 0u);
    params_.Set("DLSSNR.Intensity", tuning_.intensity);
    params_.Set("DLSSNR.DepthInverted", 0);
    // The look (each changes what the model makes; the runtime starts its history again when one changes).
    float structure = 1, skin = 1;
    dlss5_skin_steering(tuning_, structure, skin);
    params_.Set("DLSSNR.Style", UINT(tuning_.style));
    params_.Set("DLSSNR.LocalToneStrength", tuning_.local_tone);
    params_.Set("DLSSNR.LocalStructureStrength", structure);
    params_.Set("DLSSNR.SkinStructureStrength", skin);
    params_.Set("DLSSNR.UseAutoMask", tuning_.character_mask ? 1 : 0);
}

FrameDesc Dlss5Stage::record(const StageFrame &f) {
    if (!active() || !f.input) return f.input;
    Gpu &gpu = *f.gpu;
    UINT ww = 0, wh = 0;
    dlss5_working_size(f.input.width, f.input.height, tuning_.scale, ww, wh);
    if (f.input.width != out_w_ || f.input.height != out_h_ || ww != w_ || wh != h_ ||
        f.input.encoding != encoding_ || !features_[0] || made_preset_ != preset_) {
        if (f.input.width == failed_w_ && f.input.height == failed_h_) return f.input;
        std::string why;
        if (!make(gpu, f.input.width, f.input.height, ww, wh, f.input.encoding, why)) {
            log(L"native: {}; the picture goes by DLSS 5", widen(why));
            failure_ = why;
            failed_w_ = f.input.width;
            failed_h_ = f.input.height;
            return f.input;
        }
        failure_.clear();  // a size it failed at before no longer matters
    }
    // Stack passes: the features asked for (fewer: the rest let go).
    const int want = std::clamp(tuning_.passes, 1, Dlss5Tuning::kMaxPasses);
    if (passes_made_ > want) {
        gpu.flush();
        release_features(want);
        passes_failed_ = 0;
    }
    if (want != passes_failed_) {
        for (int i = passes_made_; i < want; ++i) {
            std::string why;
            if (!make_feature(gpu, i, why)) {
                log(L"native: {}; {} pass(es) run", widen(why), passes_made_);
                passes_failed_ = want;
                break;
            }
        }
    }
    const int passes = passes_made_;
    const bool pq = encoding_ == Encoding::Pq;
    const bool scaled = w_ != out_w_ || h_ != out_h_;
    const bool governed = pq && tuning_.white_nits <= 0;  // HDR white Auto
    const float white = governed ? Dlss5Tuning::kDefaultWhiteNits : tuning_.white_nits;
    ID3D12Resource *exposure = nullptr;
    const bool hard_reset = reset_;
    const bool reset = reset_ || !f.enhancer_follows;
    // The same frame made again for a setting (a slider moved): the stillness
    // is the frame's and stays as it was; only a new picture or a real reset
    // (sizes, encoding, a cut) brings it up or starts it again.
    const bool rerun = !f.enhancer_follows && !reset_ && still_valid_;
    // Temporal stability's history: each frame reads the newest (the frame
    // before's, along the motion vectors) and writes the other, which becomes
    // the newest. The same frame made again for a setting reads none (the
    // picture is exactly what the setting gives, however it is dragged) and
    // its change becomes the history: a still or paused picture's next
    // frames do not bring back what the setting was before (Strength 0 is
    // the original again at once). A reset starts it again.
    const bool same_frame = !f.enhancer_follows && !reset_;
    if (reset_) history_valid_ = false;
    const bool stabilize = tuning_.stability > 0 && history_valid_ && !same_frame;
    reset_ = false;
    // A part still for about a second counts as still, whatever the frame
    // rate (keepalives of a still picture included): the gain is the time
    // since the stillness was last brought up, a second's worth being 1.
    float still_gain = 1.0f / 30.0f;  // the first frame: as at 30 fps
    if (f.capture_time > 0 && still_time_ > 0 && f.capture_time > still_time_)
        still_gain = float(std::min(f.capture_time - still_time_, 0.25) / kStillSeconds);
    const bool still = tuning_.ui_correction && !rerun;
    if (still) still_time_ = f.capture_time;
    if (governed) take_exposure(gpu);
    ID3D12GraphicsCommandList *l = gpu.list();
    const bool timed = timer_.begin(gpu);
    if (timed) timer_.stamp(l, 0);
    if (governed) {
        meter(gpu, l, f.input, hard_reset || !exposure_valid_, f.capture_time);
        exposure = exposure_[exposure_cur_].r.Get();
    }

    // What the model is given: the picture as it is (SDR at 100 %), or made
    // for it (HDR10's proxy, a smaller picture); the motion is measured on it.
    FrameDesc color = f.input;
    if (pq || scaled) {
        to(l, input_, kUav);
        ID3D12Resource *srv[4] = {f.input.resource, nullptr, nullptr, nullptr};
        Constants c{};
        c.size[0] = w_;
        c.size[1] = h_;
        c.src[0] = out_w_;
        c.src[1] = out_h_;
        c.mode = pq ? 1u : 0u;
        c.white_nits = white;
        c.auto_white = governed ? 1u : 0u;
        dispatch(l, encode_pso_.Get(), srv, input_.r.Get(), c, 16, {.t4 = exposure});
        to(l, input_, kSrv);
        color.resource = input_.r.Get();
        color.width = w_;
        color.height = h_;
        color.encoding = Encoding::Sdr;
    }
    motion(l, color, false, reset, still, still_gain);
    if (timed) timer_.stamp(l, 1);

    // The evaluates: pass k reads pass k - 1's picture. f.input is in
    // kReadState, which includes what the runtime reads it in.
    ID3D12Resource *in = color.resource;
    Texture *made = nullptr;
    for (int k = 0; k < passes; ++k) {
        Texture &target = neural_[k & 1];
        to(l, target, kUav);
        const bool pass_reset = reset || feature_reset_[k];
        feature_reset_[k] = false;
        evaluate_params(in, target.r.Get(), pass_reset);
        DWORD code = 0;
        const ngx::Result r = guarded_evaluate(l, features_[k], &params_, &code);
        if (ngx::failed(r) || code) {
            // Recorded nothing usable: the picture goes by. Three in a row and it stops.
            if (failures_++ < 3) log(L"native: DLSS 5's evaluate failed ({})", widen(ngx_text(r, code)));
            if (failures_ >= 3) {
                broken_ = true;
                failure_ = "DLSS 5 stopped: its evaluate failed (" + ngx_text(r, code) + ")";
                log(L"native: {}", widen(failure_));
            }
            to(l, target, kUav);
            timer_.end(gpu);
            return f.input;
        }
        if (k == 0) {
            ++evaluates_;
            if (pass_reset) ++resets_;
        }
        to(l, target, kSrv);
        in = target.r.Get();
        made = &target;
    }
    failures_ = 0;
    if (timed) timer_.stamp(l, 2);

    // The resolve: the model's change at the picture's size, the look, its
    // history, the black guard, back from the proxy.
    {
        Texture &was = history_[history_cur_], &now = history_[history_cur_ ^ 1];
        to(l, out_, kUav);
        to(l, was, kSrv);
        to(l, now, kUav);
        ID3D12Resource *srv[4] = {f.input.resource, color.resource, made->r.Get(),
                                  tuning_.ui_correction ? still_[still_cur_].r.Get() : nullptr};
        Constants c{};
        c.size[0] = out_w_;
        c.size[1] = out_h_;
        c.src[0] = w_;
        c.src[1] = h_;
        c.mode = pq ? 1u : 0u;
        c.white_nits = white;
        c.auto_white = governed ? 1u : 0u;
        c.color = tuning_.color;
        c.ui = tuning_.ui_correction ? 1u : 0u;
        c.black_guard = black_guard_ ? 1.0f : 0.0f;
        c.stability = stabilize ? tuning_.stability : 0.0f;
        dispatch(l, resolve_pso_.Get(), srv, out_.r.Get(), c, 16,
                 {.t4 = exposure, .t5 = mvec_.r.Get(), .t6 = was.r.Get(), .u1 = now.r.Get()});
        to(l, now, kSrv);
        history_cur_ ^= 1;
        history_valid_ = true;
    }
    for (Texture &t : neural_) to(l, t, kUav);
    to(l, out_, kReadState);
    if (timed) {
        timer_.stamp(l, 3);
        timer_.end(gpu);
    }
    FrameDesc d;
    d.resource = out_.r.Get();
    d.width = out_w_;
    d.height = out_h_;
    d.format = kPictureFormat;
    d.encoding = encoding_;
    return d;
}

// HDR white Auto: the governor's new state from this frame and the one
// before's (CSMeter); every kExposureReadSeconds a copy of it to read back.
void Dlss5Stage::meter(Gpu &gpu, ID3D12GraphicsCommandList *l, const FrameDesc &picture, bool snap,
                       double capture_time) {
    Texture &was = exposure_[exposure_cur_], &now = exposure_[exposure_cur_ ^ 1];
    // The time since the governor was last brought up (0 for the same picture
    // again: a keepalive or a setting's frame moves nothing).
    double dt = 1.0 / 60.0;
    if (capture_time > 0 && exposure_time_ > 0) dt = std::clamp(capture_time - exposure_time_, 0.0, 0.1);
    if (capture_time > 0) exposure_time_ = capture_time;
    to(l, now, kUav);
    ID3D12Resource *srv[4] = {picture.resource, was.r.Get(), nullptr, nullptr};
    Constants c{};
    c.size[0] = c.size[1] = 1;  // one group
    c.mode = snap ? 1u : 0u;
    c.white_nits = Dlss5Tuning::kDefaultWhiteNits;
    c.lambda = Dlss5Tuning::kAutoLeastNits;
    c.scale = Dlss5Tuning::kAutoDarkKeyNits;
    c.color = Dlss5Tuning::kAutoFollow;
    c.gain = float(dt);
    dispatch(l, meter_pso_.Get(), srv, now.r.Get(), c, 16);
    exposure_cur_ ^= 1;
    exposure_valid_ = true;
    const double t = now_seconds();
    if (!exposure_fence_ && t - exposure_asked_ >= kExposureReadSeconds) {
        const D3D12_RESOURCE_DESC d = now.r->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT64 bytes = 0;
        device_->GetCopyableFootprints(&d, 0, 1, 0, &fp, nullptr, nullptr, &bytes);
        if (!exposure_readback_) {
            const D3D12_HEAP_PROPERTIES hp = d3d12::heap(D3D12_HEAP_TYPE_READBACK);
            D3D12_RESOURCE_DESC b{};
            b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            b.Width = bytes;
            b.Height = b.DepthOrArraySize = b.MipLevels = 1;
            b.SampleDesc.Count = 1;
            b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (FAILED(device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COPY_DEST,
                                                        nullptr, IID_PPV_ARGS(&exposure_readback_))))
                exposure_readback_.Reset();
        }
        if (exposure_readback_) {
            to(l, now, D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_TEXTURE_COPY_LOCATION dst{exposure_readback_.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            dst.PlacedFootprint = fp;
            D3D12_TEXTURE_COPY_LOCATION src{now.r.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            src.SubresourceIndex = 0;
            l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            exposure_fence_ = gpu.next_fence_value();
            exposure_asked_ = t;
        }
    }
    to(l, now, kSrv);
}

void Dlss5Stage::take_exposure(Gpu &gpu) {
    if (!exposure_readback_ || !exposure_fence_ || gpu.fence()->GetCompletedValue() < exposure_fence_) return;
    exposure_fence_ = 0;
    void *p = nullptr;
    const D3D12_RANGE range{0, sizeof(float) * 4};
    if (FAILED(exposure_readback_->Map(0, &range, &p))) return;
    float v[4];
    std::memcpy(v, p, sizeof(v));
    const D3D12_RANGE none{0, 0};
    exposure_readback_->Unmap(0, &none);
    if (!(v[0] > 0)) return;  // not brought up yet
    white_now_ = std::exp2(v[0]);
    key_now_ = std::exp2(v[2]);
    // The log: when the white has moved half a stop, or at a cut, at most every 2 s.
    const double t = now_seconds();
    const bool moved = white_logged_ <= 0 || std::abs(std::log2(white_now_ / white_logged_)) >= 0.5f;
    if ((moved || v[3] != cuts_) && t - exposure_logged_time_ >= 2.0) {
        log(L"native: DLSS 5's HDR white (Auto) now {:.0f} nits (the scene's key {:.2f} nits{})", white_now_, key_now_,
            v[3] != cuts_ ? std::format(L"; {:.0f} cut(s) so far", v[3]) : std::wstring());
        white_logged_ = white_now_;
        exposure_logged_time_ = t;
        cuts_ = v[3];
    }
}

float Dlss5Stage::white_now() const {
    if (encoding_ != Encoding::Pq) return 0.0f;
    return tuning_.white_nits > 0 ? tuning_.white_nits : white_now_;
}

bool Dlss5Stage::take_motion(Gpu &gpu, float &x, float &y) {
    if (!mv_readback_ || !mv_fence_) return false;
    if (mv_fence_ == 1) {  // recorded in the list now open: done once its submission is
        mv_fence_ = gpu.next_fence_value();
        return false;
    }
    if (gpu.fence()->GetCompletedValue() < mv_fence_) return false;
    mv_fence_ = 0;
    void *p = nullptr;
    if (FAILED(mv_readback_->Map(0, nullptr, &p))) return false;
    std::vector<float> xs, ys;
    const UINT w = mv_fp_.Footprint.Width, h = mv_fp_.Footprint.Height;
    auto half = [](uint16_t v) {
        const uint32_t sign = uint32_t(v & 0x8000) << 16, e = (v >> 10) & 0x1F, m = v & 0x3FF;
        const uint32_t bits = e == 0 ? sign : sign | ((e - 15 + 127) << 23) | (m << 13);
        float f;
        std::memcpy(&f, &bits, 4);
        return f;
    };
    // Away from the edges (an eighth on each side).
    for (UINT yy = h / 8; yy < h - h / 8; yy += 2)
        for (UINT xx = w / 8; xx < w - w / 8; xx += 2) {
            const uint16_t *t = reinterpret_cast<const uint16_t *>(static_cast<const BYTE *>(p) + mv_fp_.Offset +
                                                                   size_t(yy) * mv_fp_.Footprint.RowPitch) + xx * 2;
            xs.push_back(half(t[0]));
            ys.push_back(half(t[1]));
        }
    const D3D12_RANGE none{0, 0};
    mv_readback_->Unmap(0, &none);
    if (xs.empty()) return false;
    std::nth_element(xs.begin(), xs.begin() + xs.size() / 2, xs.end());
    std::nth_element(ys.begin(), ys.begin() + ys.size() / 2, ys.end());
    const float scale = float(mvec_.w) / float(vectors_[0].w);  // half size to output pixels
    x = xs[xs.size() / 2] * scale;
    y = ys[ys.size() / 2] * scale;
    return true;
}

bool Dlss5Stage::take_times(Gpu &gpu, Times &out) {
    std::array<double, 4> s{};
    UINT used = 0;
    if (!timer_.take(gpu, s, used) || used < 4) return false;
    out.motion = s[1] * 1000;
    out.evaluate = (s[2] - s[1]) * 1000;
    out.decode = (s[3] - s[2]) * 1000;
    out.total = s[3] * 1000;
    return true;
}

}  // namespace glasir::native
