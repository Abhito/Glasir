// SPDX-License-Identifier: MIT
// Spike A: DLSS 5 neural rendering (NGX feature 18, nvngx_dlssnr.dll) hosted
// directly in a Direct3D 12 program of our own: no ReShade, no game, no hook.
//
//   spike_ngx.exe [--engine DIR] [--size WxH] [--frames N] [--adapter NAME]
//                 [--seq DIR] [--via-core] [--ngx-log] [--save DIR]
//
// The contract (what was found in RenoDX-DLSS5's dlssnr.hpp, MIT, and
// dlss5mgr's ScreenNative lf_network.inl / lf_pipeline.inl):
//   1. NGX's core on the device: NVSDK_NGX_D3D12_Init (app id 0x1000000),
//      else NVSDK_NGX_D3D12_Init_with_ProjectID; a parameter block from it.
//   2. nvngx_dlssnr.dll loaded by path; its own exports ("the signed
//      snippet"): NVSDK_NGX_D3D12_Init_Ext(app id, data path, device,
//      version, core parameters), then CreateFeature(list,
//      NVSDK_NGX_Feature_Reserved18, parameters) with the DLSSNR.* create
//      keys, EvaluateFeature per frame with DLSSNR.Color / Output / MVec and
//      their subrects, ReleaseFeature, Shutdown1.
//      --via-core creates and evaluates through the core's exports instead.
//   3. Colour: RGBA8 (shader resource), output: RGBA8 with UAV (unordered
//      access), motion: R16G16_FLOAT (zero here: a still camera for the
//      model, the frames themselves still change).
//
// Prints NGX's answers, the median GPU time of the evaluate (timestamps
// around it in the same list), whether the output is a real picture that
// differs from the input, and exits 0 only when all of that held.
#include "spike_common.h"

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers.h>

#include <filesystem>

using namespace spike;

namespace {

using InitExtFn = NVSDK_NGX_Result(NVSDK_CONV *)(unsigned long long, const wchar_t *, ID3D12Device *, NVSDK_NGX_Version,
                                                 const NVSDK_NGX_Parameter *);
using CreateFn = NVSDK_NGX_Result(NVSDK_CONV *)(ID3D12GraphicsCommandList *, NVSDK_NGX_Feature, NVSDK_NGX_Parameter *,
                                                NVSDK_NGX_Handle **);
using EvaluateFn = NVSDK_NGX_Result(NVSDK_CONV *)(ID3D12GraphicsCommandList *, const NVSDK_NGX_Handle *,
                                                  const NVSDK_NGX_Parameter *, PFN_NVSDK_NGX_ProgressCallback);
using ReleaseFn = NVSDK_NGX_Result(NVSDK_CONV *)(NVSDK_NGX_Handle *);
using ShutdownFn = NVSDK_NGX_Result(NVSDK_CONV *)(ID3D12Device *);

// The relay (ngx_relay.cpp, a DLL named nvngx.dll): the runtime's calls made from inside it.
struct Relay {
    NVSDK_NGX_Result(NVSDK_CONV *init)(InitExtFn, unsigned long long, const wchar_t *, ID3D12Device *, NVSDK_NGX_Version,
                                       const NVSDK_NGX_Parameter *) = nullptr;
    NVSDK_NGX_Result(NVSDK_CONV *create)(CreateFn, ID3D12GraphicsCommandList *, NVSDK_NGX_Feature, NVSDK_NGX_Parameter *,
                                         NVSDK_NGX_Handle **) = nullptr;
    NVSDK_NGX_Result(NVSDK_CONV *evaluate)(EvaluateFn, ID3D12GraphicsCommandList *, const NVSDK_NGX_Handle *,
                                           const NVSDK_NGX_Parameter *) = nullptr;
    NVSDK_NGX_Result(NVSDK_CONV *release)(ReleaseFn, NVSDK_NGX_Handle *) = nullptr;
    NVSDK_NGX_Result(NVSDK_CONV *shutdown)(ShutdownFn, ID3D12Device *) = nullptr;
    InitExtFn real_init = nullptr;
    CreateFn real_create = nullptr;
    EvaluateFn real_evaluate = nullptr;
    ReleaseFn real_release = nullptr;
    ShutdownFn real_shutdown = nullptr;
    bool load(const std::wstring &path) {
        const HMODULE m = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!m) return false;
        init = reinterpret_cast<decltype(init)>(GetProcAddress(m, "RelayInitExt"));
        create = reinterpret_cast<decltype(create)>(GetProcAddress(m, "RelayCreate"));
        evaluate = reinterpret_cast<decltype(evaluate)>(GetProcAddress(m, "RelayEvaluate"));
        release = reinterpret_cast<decltype(release)>(GetProcAddress(m, "RelayRelease"));
        shutdown = reinterpret_cast<decltype(shutdown)>(GetProcAddress(m, "RelayShutdown"));
        return init && create && evaluate && release && shutdown;
    }
} g_relay;
NVSDK_NGX_Result NVSDK_CONV relayed_init(unsigned long long a, const wchar_t *p, ID3D12Device *d, NVSDK_NGX_Version v,
                                         const NVSDK_NGX_Parameter *q) {
    return g_relay.init(g_relay.real_init, a, p, d, v, q);
}
NVSDK_NGX_Result NVSDK_CONV relayed_create(ID3D12GraphicsCommandList *l, NVSDK_NGX_Feature f, NVSDK_NGX_Parameter *p,
                                           NVSDK_NGX_Handle **h) {
    return g_relay.create(g_relay.real_create, l, f, p, h);
}
NVSDK_NGX_Result NVSDK_CONV relayed_evaluate(ID3D12GraphicsCommandList *l, const NVSDK_NGX_Handle *h,
                                             const NVSDK_NGX_Parameter *p, PFN_NVSDK_NGX_ProgressCallback) {
    return g_relay.evaluate(g_relay.real_evaluate, l, h, p);
}
NVSDK_NGX_Result NVSDK_CONV relayed_release(NVSDK_NGX_Handle *h) { return g_relay.release(g_relay.real_release, h); }
NVSDK_NGX_Result NVSDK_CONV relayed_shutdown(ID3D12Device *d) { return g_relay.shutdown(g_relay.real_shutdown, d); }

unsigned long long g_snippet_app_id = 0x876232cULL;  // RenoDX-DLSS5's kDirectApplicationId
constexpr unsigned long long kAppId = 0x1000000ULL;  // the NGX core's (ScreenNative)
constexpr const char *kProjectId = "a0f57b54-1daf-4934-90ae-c4035c19df04";  // ScreenNative's fallback

bool g_ngx_log = false;
void NVSDK_CONV ngx_log(const char *message, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature) {
    if (g_ngx_log) fprintf(stderr, "[ngx] %s", message);
}

const char *result_name(NVSDK_NGX_Result r) {
    switch (unsigned(r)) {
    case 0x1: return "Success";
    case 0xBAD00000: return "Fail";
    case 0xBAD00001: return "FeatureNotSupported";
    case 0xBAD00002: return "PlatformError";
    case 0xBAD00003: return "FeatureAlreadyExists";
    case 0xBAD00004: return "FeatureNotFound";
    case 0xBAD00005: return "InvalidParameter";
    case 0xBAD00007: return "NotInitialized";
    case 0xBAD00008: return "UnsupportedInputFormat";
    case 0xBAD00009: return "RWFlagMissing";
    case 0xBAD0000A: return "MissingInput";
    case 0xBAD0000B: return "UnableToInitializeFeature";
    case 0xBAD0000C: return "OutOfDate";
    case 0xBAD0000D: return "OutOfGPUMemory";
    case 0xBAD0000E: return "UnsupportedFormat";
    case 0xBAD0000F: return "UnableToWriteToAppDataPath";
    case 0xBAD00010: return "UnsupportedParameter";
    case 0xBAD00011: return "Denied";
    case 0xBAD00012: return "NotImplemented";
    case 0x7FFFFFFF: return "(raised an exception)";
    default: return "?";
    }
}

// The runtime's calls, guarded: a fault inside NVIDIA's DLL is reported, not fatal.
NVSDK_NGX_Result guarded_create(CreateFn f, ID3D12GraphicsCommandList *l, NVSDK_NGX_Parameter *p, NVSDK_NGX_Handle **h,
                                DWORD *code) {
    __try {
        return f(l, NVSDK_NGX_Feature_Reserved18, p, h);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *code = GetExceptionCode();
        return NVSDK_NGX_Result(0x7FFFFFFF);
    }
}
NVSDK_NGX_Result guarded_evaluate(EvaluateFn f, ID3D12GraphicsCommandList *l, NVSDK_NGX_Handle *h, NVSDK_NGX_Parameter *p,
                                  DWORD *code) {
    __try {
        return f(l, h, p, nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *code = GetExceptionCode();
        return NVSDK_NGX_Result(0x7FFFFFFF);
    }
}

void set_create(NVSDK_NGX_Parameter *p, UINT w, UINT h) {
    p->Reset();
    p->Set(NVSDK_NGX_Parameter_CreationNodeMask, 1u);
    p->Set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
    p->Set(NVSDK_NGX_Parameter_Width, w);
    p->Set(NVSDK_NGX_Parameter_Height, h);
    p->Set(NVSDK_NGX_Parameter_OutWidth, w);
    p->Set(NVSDK_NGX_Parameter_OutHeight, h);
    p->Set("DLSSNR.Width", w);
    p->Set("DLSSNR.Height", h);
    p->Set("DLSSNR.InputWidth", w);
    p->Set("DLSSNR.InputHeight", h);
    p->Set("DLSSNR.OutputWidth", w);
    p->Set("DLSSNR.OutputHeight", h);
    p->Set("DLSSNR.Output.Width", w);
    p->Set("DLSSNR.Output.Height", h);
    p->Set("DLSSNR.Upscaling", 0u);
    p->Set("DLSSNR.Scale", 1.0f);
    p->Set("DLSSNR.ScalingRatio", 1.0f);
    p->Set("DLSSNR.Hint.Render.Preset", 0u);
    p->Set(NVSDK_NGX_Parameter_PerfQualityValue, 0);
    p->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, 0);
}

void set_evaluate(NVSDK_NGX_Parameter *p, ID3D12Resource *color, ID3D12Resource *output, ID3D12Resource *motion, UINT w,
                  UINT h, bool reset) {
    p->Reset();
    p->Set("DLSSNR.Color", color);
    p->Set("DLSSNR.Output", output);
    p->Set("DLSSNR.MVec", motion);
    p->Set(NVSDK_NGX_Parameter_Width, w);
    p->Set(NVSDK_NGX_Parameter_Height, h);
    p->Set(NVSDK_NGX_Parameter_OutWidth, w);
    p->Set(NVSDK_NGX_Parameter_OutHeight, h);
    for (const char *k : {"DLSSNR.ColorSubrectBaseX", "DLSSNR.ColorSubrectBaseY", "DLSSNR.MVecSubrectBaseX",
                          "DLSSNR.MVecSubrectBaseY", "DLSSNR.OutputSubrectBaseX", "DLSSNR.OutputSubrectBaseY"})
        p->Set(k, 0u);
    p->Set("DLSSNR.ColorSubrectWidth", w);
    p->Set("DLSSNR.ColorSubrectHeight", h);
    p->Set("DLSSNR.MVecSubrectWidth", w);
    p->Set("DLSSNR.MVecSubrectHeight", h);
    p->Set("DLSSNR.OutputSubrectWidth", w);
    p->Set("DLSSNR.OutputSubrectHeight", h);
    p->Set("DLSSNR.MVecScaleX", 1.0f);
    p->Set("DLSSNR.MVecScaleY", 1.0f);
    p->Set("DLSSNR.Enabled", 1u);
    p->Set("DLSSNR.Reset", reset ? 1u : 0u);
    p->Set("DLSSNR.Intensity", 1.0f);
    p->Set("DLSSNR.DepthInverted", 0);
}

bool save_png(const std::wstring &path, const BYTE *rgba, UINT w, UINT h) {
    ComPtr<IWICImagingFactory> f;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) return false;
    ComPtr<IWICStream> s;
    f->CreateStream(&s);
    if (FAILED(s->InitializeFromFilename(path.c_str(), GENERIC_WRITE))) return false;
    ComPtr<IWICBitmapEncoder> enc;
    f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc);
    enc->Initialize(s.Get(), WICBitmapEncoderNoCache);
    ComPtr<IWICBitmapFrameEncode> fr;
    enc->CreateNewFrame(&fr, nullptr);
    fr->Initialize(nullptr);
    fr->SetSize(w, h);
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppRGBA;
    fr->SetPixelFormat(&fmt);
    fr->WritePixels(h, w * 4, w * h * 4, const_cast<BYTE *>(rgba));
    fr->Commit();
    return SUCCEEDED(enc->Commit());
}

// Nearest-neighbour resize, for a size other than the clips' 2560x1440.
std::vector<BYTE> resize(const std::vector<BYTE> &src, UINT sw, UINT sh, UINT w, UINT h) {
    if (sw == w && sh == h) return src;
    std::vector<BYTE> out(size_t(w) * h * 4);
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x)
            memcpy(&out[(size_t(y) * w + x) * 4], &src[(size_t(y * sh / h) * sw + x * sw / w) * 4], 4);
    return out;
}

}  // namespace

int wmain(int argc, wchar_t **argv) {
    std::wstring engine = L"C:\\Users\\Abhinav\\Documents\\dlss5\\Glasir\\out\\Glasir\\engine";
    std::wstring seq = L"C:\\Users\\Abhinav\\Documents\\dlss5\\mpv_video\\MPV-SW-Capture\\framegen-addon\\eval\\seq\\pan_1440";
    std::wstring adapter_name = L"5070", save_dir;
    UINT w = 2560, h = 1440;
    int frames = 300;
    bool via_core = false, snippet_params = false, data_is_engine = false;
    std::wstring relay_path;  // default: ngxhost\\nvngx.dll beside the exe; "none" calls the runtime from the exe
    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        if (a == L"--engine" && i + 1 < argc) engine = argv[++i];
        else if (a == L"--seq" && i + 1 < argc) seq = argv[++i];
        else if (a == L"--adapter" && i + 1 < argc) adapter_name = argv[++i];
        else if (a == L"--size" && i + 1 < argc) swscanf_s(argv[++i], L"%ux%u", &w, &h);
        else if (a == L"--frames" && i + 1 < argc) frames = std::max(20, _wtoi(argv[++i]));
        else if (a == L"--save" && i + 1 < argc) save_dir = argv[++i];
        else if (a == L"--via-core") via_core = true;
        else if (a == L"--relay" && i + 1 < argc) relay_path = argv[++i];
        else if (a == L"--snippet-params") snippet_params = true;
        else if (a == L"--data-in-engine") data_is_engine = true;  // only with an --engine copy: NGX writes there
        else if (a == L"--app-id" && i + 1 < argc) g_snippet_app_id = wcstoull(argv[++i], nullptr, 16);
        else if (a == L"--ngx-log") g_ngx_log = true;
        else {
            fwprintf(stderr, L"usage: spike_ngx.exe [--engine DIR] [--size WxH] [--frames N] [--adapter NAME] [--seq DIR] "
                             L"[--via-core] [--relay PATH|none] [--snippet-params] [--app-id HEX] [--ngx-log] [--save DIR]\n");
            return 2;
        }
    }

    std::wstring gpu;
    ComPtr<IDXGIAdapter1> adapter = find_adapter(adapter_name, &gpu);
    if (!adapter) return fprintf(stderr, "no GPU\n"), 1;
    Dx12 dx;
    dx.open(adapter.Get());
    printf("GPU: %s, picture %ux%u, %d frames, %s\n", narrow(gpu).c_str(), w, h, frames,
           via_core ? "through the NGX core" : "through nvngx_dlssnr.dll's own exports");

    // NGX writes its logs and kernel cache under the data path: a folder of ours, never the engine folder.
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    std::wstring data_dir = std::wstring(temp) + L"glasir_spike_ngx\\";
    if (data_is_engine) data_dir = engine + L"\\";
    std::filesystem::create_directories(data_dir);

    static const wchar_t *paths[1];
    paths[0] = engine.c_str();
    NVSDK_NGX_FeatureCommonInfo common{};
    common.PathListInfo.Path = paths;
    common.PathListInfo.Length = 1;
    common.LoggingInfo.LoggingCallback = ngx_log;
    common.LoggingInfo.MinimumLoggingLevel = g_ngx_log ? NVSDK_NGX_LOGGING_LEVEL_VERBOSE : NVSDK_NGX_LOGGING_LEVEL_OFF;
    common.LoggingInfo.DisableOtherLoggingSinks = true;

    double t0 = now_ms();
    NVSDK_NGX_Result r = NVSDK_NGX_D3D12_Init(kAppId, data_dir.c_str(), dx.device.Get(), &common, NVSDK_NGX_Version_API);
    printf("NGX core init (app id 0x%llX): 0x%08X %s (%.0f ms)\n", kAppId, unsigned(r), result_name(r), now_ms() - t0);
    if (NVSDK_NGX_FAILED(r)) {
        r = NVSDK_NGX_D3D12_Init_with_ProjectID(kProjectId, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0", data_dir.c_str(),
                                                dx.device.Get(), &common, NVSDK_NGX_Version_API);
        printf("NGX core init (project id): 0x%08X %s\n", unsigned(r), result_name(r));
        if (NVSDK_NGX_FAILED(r)) return 10;
    }
    NVSDK_NGX_Parameter *params = nullptr;
    r = NVSDK_NGX_D3D12_AllocateParameters(&params);
    if (NVSDK_NGX_FAILED(r) || !params) return printf("AllocateParameters: 0x%08X\n", unsigned(r)), 11;

    // What the driver says feature 18 needs here.
    {
        NVSDK_NGX_FeatureDiscoveryInfo di{};
        di.SDKVersion = NVSDK_NGX_Version_API;
        di.FeatureID = NVSDK_NGX_Feature_Reserved18;
        di.Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Project_Id;
        di.Identifier.v.ProjectDesc.ProjectId = kProjectId;
        di.Identifier.v.ProjectDesc.EngineType = NVSDK_NGX_ENGINE_TYPE_CUSTOM;
        di.Identifier.v.ProjectDesc.EngineVersion = "1.0";
        di.ApplicationDataPath = data_dir.c_str();
        di.FeatureInfo = &common;
        NVSDK_NGX_FeatureRequirement req{};
        ComPtr<IDXGIAdapter> a0;
        adapter.As(&a0);
        const NVSDK_NGX_Result q = NVSDK_NGX_D3D12_GetFeatureRequirements(a0.Get(), &di, &req);
        printf("feature 18 requirements: 0x%08X %s, supported=0x%X, min arch 0x%X, min OS %s\n", unsigned(q), result_name(q),
               unsigned(req.FeatureSupported), unsigned(req.MinHWArchitecture), req.MinOSVersion);
    }

    CreateFn create = nullptr;
    EvaluateFn evaluate = nullptr;
    ReleaseFn release = nullptr;
    ShutdownFn snippet_shutdown = nullptr;
    HMODULE nr = nullptr;
    if (via_core) {
        create = reinterpret_cast<CreateFn>(static_cast<NVSDK_NGX_Result(NVSDK_CONV *)(
                                                ID3D12GraphicsCommandList *, NVSDK_NGX_Feature, NVSDK_NGX_Parameter *,
                                                NVSDK_NGX_Handle **)>(&NVSDK_NGX_D3D12_CreateFeature));
        evaluate = reinterpret_cast<EvaluateFn>(&NVSDK_NGX_D3D12_EvaluateFeature);
        release = &NVSDK_NGX_D3D12_ReleaseFeature;
    } else {
        const std::wstring dll = engine + L"\\nvngx_dlssnr.dll";
        nr = LoadLibraryExW(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!nr) return printf("nvngx_dlssnr.dll did not load (%lu)\n", GetLastError()), 12;
        auto init_ext = reinterpret_cast<InitExtFn>(GetProcAddress(nr, "NVSDK_NGX_D3D12_Init_Ext"));
        create = reinterpret_cast<CreateFn>(GetProcAddress(nr, "NVSDK_NGX_D3D12_CreateFeature"));
        evaluate = reinterpret_cast<EvaluateFn>(GetProcAddress(nr, "NVSDK_NGX_D3D12_EvaluateFeature"));
        release = reinterpret_cast<ReleaseFn>(GetProcAddress(nr, "NVSDK_NGX_D3D12_ReleaseFeature"));
        snippet_shutdown = reinterpret_cast<ShutdownFn>(GetProcAddress(nr, "NVSDK_NGX_D3D12_Shutdown1"));
        if (!init_ext || !create || !evaluate || !release) return printf("nvngx_dlssnr.dll lacks an export\n"), 13;
        if (relay_path.empty()) {
            wchar_t exe[MAX_PATH];
            GetModuleFileNameW(nullptr, exe, MAX_PATH);
            relay_path = std::filesystem::path(exe).parent_path() / L"ngxhost" / L"nvngx.dll";
        }
        if (relay_path != L"none") {
            if (!g_relay.load(relay_path)) return printf("no relay at %s\n", narrow(relay_path).c_str()), 16;
            g_relay.real_init = init_ext;
            g_relay.real_create = create;
            g_relay.real_evaluate = evaluate;
            g_relay.real_release = release;
            g_relay.real_shutdown = snippet_shutdown;
            init_ext = relayed_init;
            create = relayed_create;
            evaluate = relayed_evaluate;
            release = relayed_release;
            if (snippet_shutdown) snippet_shutdown = relayed_shutdown;
            printf("calls into nvngx_dlssnr.dll come from %s\n", narrow(relay_path).c_str());
        } else {
            printf("calls into nvngx_dlssnr.dll come from this exe\n");
        }
        t0 = now_ms();
        r = init_ext(g_snippet_app_id, data_dir.c_str(), dx.device.Get(), NVSDK_NGX_Version_API, snippet_params ? params : nullptr);
        printf("nvngx_dlssnr.dll Init_Ext (app id 0x%llX, %s): 0x%08X %s (%.0f ms)\n", g_snippet_app_id,
               snippet_params ? "core parameters" : "no parameters", unsigned(r), result_name(r), now_ms() - t0);
        if (NVSDK_NGX_FAILED(r)) return 14;
    }

    // Textures: one colour texture per clip frame (uploaded once), output, motion.
    std::vector<std::vector<BYTE>> clip;
    for (int n = 1; n <= 32; ++n) {
        wchar_t name[32];
        swprintf_s(name, L"\\f%02d.png", n);
        std::vector<BYTE> px;
        UINT iw = 0, ih = 0;
        if (!load_image(seq + name, px, iw, ih)) break;
        clip.push_back(resize(px, iw, ih, w, h));
    }
    if (clip.empty()) {  // a moving pattern instead
        for (int n = 0; n < 8; ++n) {
            std::vector<BYTE> px(size_t(w) * h * 4);
            for (UINT y = 0; y < h; ++y)
                for (UINT x = 0; x < w; ++x) {
                    BYTE *p = &px[(size_t(y) * w + x) * 4];
                    const double u = double(x) - n * 12.0;
                    p[0] = BYTE(127 + 120 * std::sin(u * 0.013) * std::cos(y * 0.017));
                    p[1] = BYTE(127 + 120 * std::sin((u + y) * 0.05));
                    p[2] = ((int(u) / 64 + int(y) / 64) & 1) ? 180 : 70;
                    p[3] = 255;
                }
            clip.push_back(std::move(px));
        }
        printf("frames: a generated moving pattern (no PNGs in %s)\n", narrow(seq).c_str());
    } else {
        printf("frames: %zu PNGs from %s\n", clip.size(), narrow(seq).c_str());
    }
    std::vector<ComPtr<ID3D12Resource>> color(clip.size()), keep;
    for (size_t i = 0; i < clip.size(); ++i) {
        color[i] = dx.texture(w, h, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        dx.upload(color[i].Get(), 0, clip[i].data(), w * 4, h, keep);
        dx.barrier(color[i].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    ComPtr<ID3D12Resource> output = dx.texture(w, h, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ComPtr<ID3D12Resource> motion = dx.texture(w, h, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_NONE,
                                               D3D12_RESOURCE_STATE_COPY_DEST);
    {
        std::vector<uint32_t> zero(size_t(w) * h, 0);
        dx.upload(motion.Get(), 0, zero.data(), w * 4, h, keep);
        dx.barrier(motion.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    dx.submit_wait_reset();
    keep.clear();

    // Create.
    set_create(params, w, h);
    NVSDK_NGX_Handle *feature = nullptr;
    DWORD fault = 0;
    t0 = now_ms();
    r = guarded_create(create, dx.list.Get(), params, &feature, &fault);
    dx.submit_wait_reset();
    printf("feature 18 create at %ux%u: 0x%08X %s%s (%.0f ms)\n", w, h, unsigned(r), result_name(r),
           fault ? " - an exception inside NVIDIA's DLL" : "", now_ms() - t0);
    if (fault) printf("  exception 0x%08lX\n", fault);
    if (NVSDK_NGX_FAILED(r) || !feature) return 15;

    // Evaluate N frames: one list a frame, timestamps around the evaluate, waited on (no overlap between frames).
    Times gpu_ms, wall_ms;
    int failures = 0;
    for (int f = 0; f < frames; ++f) {
        ID3D12Resource *in = color[f % color.size()].Get();
        set_evaluate(params, in, output.Get(), motion.Get(), w, h, f == 0);
        const double start = now_ms();
        dx.stamp(0);
        DWORD code = 0;
        const NVSDK_NGX_Result e = guarded_evaluate(evaluate, dx.list.Get(), feature, params, &code);
        dx.stamp(1);
        dx.resolve(2);
        dx.submit_wait_reset();
        const double wall = now_ms() - start;
        if (NVSDK_NGX_FAILED(e) || code) {
            if (failures++ < 3) printf("evaluate %d: 0x%08X %s exception 0x%08lX\n", f, unsigned(e), result_name(e), code);
            continue;
        }
        if (f >= 10) {  // the first ones load and warm up
            gpu_ms.add(dx.between(0, 1));
            wall_ms.add(wall);
        }
    }
    printf("evaluates: %d of %d succeeded\n", frames - failures, frames);
    gpu_ms.print("GPU time of one evaluate (timestamps)");
    wall_ms.print("wall clock, record + submit + wait");

    // Is the output a picture, and not the input passed through?
    const size_t last = size_t(frames - 1) % color.size();
    const std::vector<BYTE> out_px = dx.readback(output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 4);
    const std::vector<BYTE> &in_px = clip[last];
    double mean_out = 0, mean_abs = 0;
    size_t identical = 0, n = size_t(w) * h;
    for (size_t i = 0; i < n; ++i) {
        const BYTE *o = &out_px[i * 4], *s = &in_px[i * 4];
        mean_out += (o[0] + o[1] + o[2]) / 3.0;
        mean_abs += (std::abs(o[0] - s[0]) + std::abs(o[1] - s[1]) + std::abs(o[2] - s[2])) / 3.0;
        if (o[0] == s[0] && o[1] == s[1] && o[2] == s[2]) ++identical;
    }
    mean_out /= double(n);
    mean_abs /= double(n);
    const double identical_share = double(identical) / double(n);
    printf("output: mean level %.1f / 255, mean |output - input| %.2f, identical pixels %.1f %%\n", mean_out, mean_abs,
           identical_share * 100);
    const bool picture_ok = mean_out > 8 && mean_abs > 0.25 && identical_share < 0.9;
    if (!save_dir.empty()) {
        std::filesystem::create_directories(save_dir);
        save_png(save_dir + L"\\ngx_input.png", in_px.data(), w, h);
        save_png(save_dir + L"\\ngx_output.png", out_px.data(), w, h);
        printf("saved ngx_input.png and ngx_output.png to %s\n", narrow(save_dir).c_str());
    }

    // Shutdown, in reverse.
    t0 = now_ms();
    const NVSDK_NGX_Result rr = release(feature);
    dx.flush();
    NVSDK_NGX_Result sr = NVSDK_NGX_Result_Success;
    if (snippet_shutdown) sr = snippet_shutdown(dx.device.Get());
    NVSDK_NGX_D3D12_DestroyParameters(params);
    const NVSDK_NGX_Result cr = NVSDK_NGX_D3D12_Shutdown1(dx.device.Get());
    printf("shutdown: release 0x%08X, snippet shutdown 0x%08X, core shutdown 0x%08X (%.0f ms)\n", unsigned(rr),
           unsigned(sr), unsigned(cr), now_ms() - t0);
    const bool ok = failures == 0 && picture_ok && !gpu_ms.v.empty();
    printf("RESULT: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 20;
}
