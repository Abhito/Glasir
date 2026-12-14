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
#include "native_dlss5_decode_cs.h"
#include "native_dlss5_down_cs.h"
#include "native_dlss5_encode_cs.h"
#include "native_dlss5_luma_cs.h"
#include "native_dlss5_motion_cs.h"
#include "native_dlss5_search_cs.h"

namespace glasir::native {
namespace {

constexpr DXGI_FORMAT kPictureFormat = DXGI_FORMAT_R10G10B10A2_UNORM;
constexpr DXGI_FORMAT kLumaFormat = DXGI_FORMAT_R16_FLOAT;
constexpr DXGI_FORMAT kVectorFormat = DXGI_FORMAT_R16G16_FLOAT;
constexpr D3D12_RESOURCE_STATES kSrv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr D3D12_RESOURCE_STATES kUav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
constexpr UINT kDescriptorsPerDispatch = 5;  // t0-t3, u0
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
    intensity_ = std::clamp(t.intensity, 0.0f, 1.0f);
    white_nits_ = std::clamp(t.white_nits, 80.0f, 10000.0f);
    const UINT preset = UINT(std::clamp(t.preset, 0, 1));
    if (preset != preset_) {
        preset_ = preset;
        failed_w_ = failed_h_ = 0;  // another preset may start where this one could not
    }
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
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, 0},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0}};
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
        !pso(g_native_dlss5_decode_cs, sizeof(g_native_dlss5_decode_cs), decode_pso_) ||
        !pso(g_native_dlss5_luma_cs, sizeof(g_native_dlss5_luma_cs), luma_pso_) ||
        !pso(g_native_dlss5_down_cs, sizeof(g_native_dlss5_down_cs), down_pso_) ||
        !pso(g_native_dlss5_search_cs, sizeof(g_native_dlss5_search_cs), search_pso_) ||
        !pso(g_native_dlss5_motion_cs, sizeof(g_native_dlss5_motion_cs), motion_pso_)) {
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
    return ok_ = true;
}

void Dlss5Stage::release_feature() {
    if (!feature_) return;
    DWORD code = 0;
    const ngx::Result r = guarded_release(feature_, &code);
    if (ngx::failed(r) || code) log(L"native: DLSS 5's feature could not be released ({})", widen(ngx_text(r, code)));
    feature_ = nullptr;
}

void Dlss5Stage::release() {
    release_feature();
    out_.reset();
    proxy_.reset();
    neural_.reset();
    mvec_.reset();
    for (auto &set : luma_)
        for (auto &t : set) t.reset();
    for (auto &t : vectors_) t.reset();
    timer_.release();
    mv_readback_.Reset();
    mv_fence_ = 0;
    have_previous_ = false;
    w_ = h_ = 0;
    failed_w_ = failed_h_ = 0;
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
    decode_pso_.Reset();
    luma_pso_.Reset();
    down_pso_.Reset();
    search_pso_.Reset();
    motion_pso_.Reset();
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

bool Dlss5Stage::make(Gpu &gpu, UINT w, UINT h, Encoding e, std::string &why) {
    gpu.flush();  // what it replaces may still be in use
    release();
    bool ok = texture(out_, w, h, kPictureFormat, kReadState) && texture(mvec_, w, h, kVectorFormat, kSrv);
    if (ok && e == Encoding::Pq)
        ok = texture(proxy_, w, h, kPictureFormat, kSrv) && texture(neural_, w, h, kPictureFormat, kUav);
    UINT lw = w, lh = h;
    for (int i = 0; ok && i < kLevels; ++i) {
        lw = std::max(1u, (lw + 1) / 2);
        lh = std::max(1u, (lh + 1) / 2);
        ok = texture(luma_[0][i], lw, lh, kLumaFormat, kSrv) && texture(luma_[1][i], lw, lh, kLumaFormat, kSrv) &&
             texture(vectors_[i], lw, lh, kVectorFormat, kSrv);
    }
    if (!ok) {
        why = "textures could not be made";
        release();
        return false;
    }
    if (!timer_.ready() && !timer_.init(device_.Get(), gpu.direct_queue()))
        log(L"native: DLSS 5's GPU time cannot be measured here");
    // The feature: created at this size, recorded on the direct queue's list.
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
    params_.Set("DLSSNR.Hint.Render.Preset", preset_);
    params_.Set("PerfQualityValue", 0);
    params_.Set("DLSS.Feature.Create.Flags", 0);
    const double t0 = now_seconds();
    DWORD code = 0;
    const ngx::Result r = guarded_create(gpu.list(), &params_, &feature_, &code);
    gpu.flush();
    if (ngx::failed(r) || code || !feature_) {
        why = "DLSS 5 could not start at this size (" + ngx_text(r, code) + ")";
        feature_ = nullptr;
        release();
        return false;
    }
    w_ = w;
    h_ = h;
    encoding_ = e;
    made_preset_ = preset_;
    reset_ = true;
    log(L"native: DLSS 5 at {}x{} ({}, preset {}), started in {:.0f} ms", w, h, widen(input_way()), preset_,
        (now_seconds() - t0) * 1000);
    return true;
}

void Dlss5Stage::dispatch(ID3D12GraphicsCommandList *l, ID3D12PipelineState *pso, ID3D12Resource *const srv[4],
                          ID3D12Resource *uav, const Constants &c, UINT group) {
    const UINT base = heap_next_ * kDescriptorsPerDispatch;
    heap_next_ = (heap_next_ + 1) % kDispatchRing;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap_->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = heap_->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += SIZE_T(base) * heap_size_;
    gpu.ptr += UINT64(base) * heap_size_;
    for (UINT i = 0; i < 4; ++i) {
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        v.Format = srv[i] ? srv[i]->GetDesc().Format : kPictureFormat;
        D3D12_CPU_DESCRIPTOR_HANDLE at{cpu.ptr + SIZE_T(i) * heap_size_};
        device_->CreateShaderResourceView(srv[i], &v, at);
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
    u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    u.Format = uav->GetDesc().Format;
    device_->CreateUnorderedAccessView(uav, nullptr, &u, D3D12_CPU_DESCRIPTOR_HANDLE{cpu.ptr + SIZE_T(4) * heap_size_});
    ID3D12DescriptorHeap *heaps[] = {heap_.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(rs_.Get());
    l->SetPipelineState(pso);
    l->SetComputeRoot32BitConstants(0, sizeof(Constants) / 4, &c, 0);
    l->SetComputeRootDescriptorTable(1, gpu);
    l->SetComputeRootDescriptorTable(2, D3D12_GPU_DESCRIPTOR_HANDLE{gpu.ptr + UINT64(4) * heap_size_});
    l->Dispatch(groups(c.size[0], group), groups(c.size[1], group), 1);
}

// This frame's luma pyramid, and the vectors from it to the frame before's
// (zero when there is none, or the history starts again).
void Dlss5Stage::motion(ID3D12GraphicsCommandList *l, const FrameDesc &source, bool pq_source, bool reset) {
    Texture *cur = luma_[cur_], *prev = luma_[cur_ ^ 1];
    Constants c{};
    c.white_nits = white_nits_;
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

FrameDesc Dlss5Stage::record(const StageFrame &f) {
    if (!active() || !f.input) return f.input;
    Gpu &gpu = *f.gpu;
    if (f.input.width != w_ || f.input.height != h_ || f.input.encoding != encoding_ || !feature_ ||
        made_preset_ != preset_) {
        if (f.input.width == failed_w_ && f.input.height == failed_h_) return f.input;
        std::string why;
        if (!make(gpu, f.input.width, f.input.height, f.input.encoding, why)) {
            log(L"native: {}; the picture goes by DLSS 5", widen(why));
            failure_ = why;
            failed_w_ = f.input.width;
            failed_h_ = f.input.height;
            return f.input;
        }
        failure_.clear();  // a size it failed at before no longer matters
    }
    const bool pq = encoding_ == Encoding::Pq;
    const bool reset = reset_ || !f.enhancer_follows;
    reset_ = false;
    ID3D12GraphicsCommandList *l = gpu.list();
    const bool timed = timer_.begin(gpu);
    if (timed) timer_.stamp(l, 0);

    // HDR10: the proxy the model is given (and the motion is measured on).
    if (pq) {
        to(l, proxy_, kUav);
        ID3D12Resource *srv[4] = {f.input.resource, nullptr, nullptr, nullptr};
        Constants c{};
        c.size[0] = w_;
        c.size[1] = h_;
        c.mode = 1;
        c.white_nits = white_nits_;
        dispatch(l, encode_pso_.Get(), srv, proxy_.r.Get(), c, 16);
        to(l, proxy_, kSrv);
    }
    FrameDesc color = f.input;
    if (pq) {
        color.resource = proxy_.r.Get();
        color.encoding = Encoding::Sdr;
    }
    motion(l, color, false, reset);
    if (timed) timer_.stamp(l, 1);

    // The evaluate. f.input is in kReadState, which includes what the runtime reads it in.
    Texture &target = pq ? neural_ : out_;
    to(l, target, kUav);
    params_.Reset();
    params_.Set("DLSSNR.Color", color.resource);
    params_.Set("DLSSNR.Output", target.r.Get());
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
    params_.Set("DLSSNR.Intensity", intensity_);
    params_.Set("DLSSNR.DepthInverted", 0);
    DWORD code = 0;
    const ngx::Result r = guarded_evaluate(l, feature_, &params_, &code);
    if (ngx::failed(r) || code) {
        // Recorded nothing usable: the picture goes by. Three in a row and it stops.
        if (failures_++ < 3) log(L"native: DLSS 5's evaluate failed ({})", widen(ngx_text(r, code)));
        if (failures_ >= 3) {
            broken_ = true;
            failure_ = "DLSS 5 stopped: its evaluate failed (" + ngx_text(r, code) + ")";
            log(L"native: {}", widen(failure_));
        }
        to(l, target, pq ? kUav : kReadState);
        timer_.end(gpu);
        return f.input;
    }
    failures_ = 0;
    ++evaluates_;
    if (reset) ++resets_;
    if (timed) timer_.stamp(l, 2);

    // HDR10: back from the proxy, the highlights the shoulder took given back.
    if (pq) {
        to(l, neural_, kSrv);
        to(l, out_, kUav);
        ID3D12Resource *srv[4] = {f.input.resource, proxy_.r.Get(), neural_.r.Get(), nullptr};
        Constants c{};
        c.size[0] = w_;
        c.size[1] = h_;
        c.mode = 1;
        c.white_nits = white_nits_;
        dispatch(l, decode_pso_.Get(), srv, out_.r.Get(), c, 16);
        to(l, neural_, kUav);
    }
    to(l, out_, kReadState);
    if (timed) {
        timer_.stamp(l, 3);
        timer_.end(gpu);
    }
    FrameDesc d;
    d.resource = out_.r.Get();
    d.width = w_;
    d.height = h_;
    d.format = kPictureFormat;
    d.encoding = encoding_;
    return d;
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
