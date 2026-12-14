// SPDX-License-Identifier: MIT
// Spike A: DLSS 5 neural rendering (NGX feature 18, nvngx_dlssnr.dll) hosted
// directly in a Direct3D 12 program of our own: no ReShade, no game, no hook,
// and (since phase 3) no NVIDIA SDK: src/native/ngx_abi.h declares what is
// called, and the parameter block is Glasir's own (no NGX core).
//
//   spike_ngx.exe [--engine DIR] [--size WxH] [--frames N] [--adapter NAME]
//                 [--seq DIR] [--relay PATH|none] [--format rgba8|rgb10a2|rgba16f]
//                 [--save DIR] [--preset N] [--intensity X]
//                 [--create NAME=V]... [--eval NAME=V]... [--color-size WxH]
//
// The contract (RenoDX-DLSS5's dlssnr.hpp, MIT, and dlss5mgr's ScreenNative):
// nvngx_dlssnr.dll's own exports, called from a module named nvngx.dll
// (ngxhost\nvngx.dll, src/native/ngx_relay.cpp): Init_Ext(app id, data path,
// device, version, null), CreateFeature(list, 18, parameters) with the
// DLSSNR.* create keys, EvaluateFeature per frame with DLSSNR.Color (shader
// resource), DLSSNR.Output (unordered access), DLSSNR.MVec (R16G16_FLOAT,
// zero here) and their subrects, ReleaseFeature, Shutdown1.
//
// --format: what Color and Output are (the phase 3 probe: whether the
// runtime takes a 10-bit or a half-float picture, or RGBA8 only).
// --preset: DLSSNR.Hint.Render.Preset at create (which the runtime takes);
// --intensity: DLSSNR.Intensity at each evaluate (0..1; whether it is honoured).
// --create / --eval: any other number among the create's or each evaluate's
// parameters (the probe of what the runtime's strings name: DLSSNR.Style,
// LocalToneStrength, ScalingRatio, ...); --color-size: Color and MVec at
// another size than Output (with their subrects).
//
// Prints the runtime's answers, the median GPU time of the evaluate, whether
// the output is a real picture that differs from the input, and exits 0 only
// when all of that held.
#include "spike_common.h"

#include <filesystem>

#include "ngx_abi.h"

using namespace spike;
namespace ngx = glasir::ngx;

namespace {

struct Relay {
    ngx::RelayInitFn init = nullptr;
    ngx::RelayCreateFn create = nullptr;
    ngx::RelayEvaluateFn evaluate = nullptr;
    ngx::RelayReleaseFn release = nullptr;
    ngx::RelayShutdownFn shutdown = nullptr;
    bool load(const std::wstring &path) {
        const HMODULE m = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!m) return false;
        init = reinterpret_cast<ngx::RelayInitFn>(GetProcAddress(m, "RelayInitExt"));
        create = reinterpret_cast<ngx::RelayCreateFn>(GetProcAddress(m, "RelayCreate"));
        evaluate = reinterpret_cast<ngx::RelayEvaluateFn>(GetProcAddress(m, "RelayEvaluate"));
        release = reinterpret_cast<ngx::RelayReleaseFn>(GetProcAddress(m, "RelayRelease"));
        shutdown = reinterpret_cast<ngx::RelayShutdownFn>(GetProcAddress(m, "RelayShutdown"));
        return init && create && evaluate && release && shutdown;
    }
};

struct Runtime {
    ngx::InitExtFn init = nullptr;
    ngx::CreateFn create = nullptr;
    ngx::EvaluateFn evaluate = nullptr;
    ngx::ReleaseFn release = nullptr;
    ngx::ShutdownFn shutdown = nullptr;
    Relay relay;
    bool relayed = false;

    ngx::Result call_init(unsigned long long app, const wchar_t *path, ID3D12Device *d) {
        return relayed ? relay.init(init, app, path, d, ngx::kVersionApi, nullptr)
                       : init(app, path, d, ngx::kVersionApi, nullptr);
    }
    ngx::Result call_release(ngx::Handle *h) { return relayed ? relay.release(release, h) : release(h); }
    ngx::Result call_shutdown(ID3D12Device *d) {
        return !shutdown ? ngx::kSuccess : relayed ? relay.shutdown(shutdown, d) : shutdown(d);
    }
} g_rt;

// The runtime's calls, guarded: a fault inside NVIDIA's DLL is reported, not fatal.
ngx::Result guarded_create(ID3D12GraphicsCommandList *l, ngx::Parameter *p, ngx::Handle **h, DWORD *code) {
    __try {
        return g_rt.relayed ? g_rt.relay.create(g_rt.create, l, ngx::kFeatureNeuralRendering, p, h)
                            : g_rt.create(l, ngx::kFeatureNeuralRendering, p, h);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *code = GetExceptionCode();
        return ngx::kRaised;
    }
}
ngx::Result guarded_evaluate(ID3D12GraphicsCommandList *l, ngx::Handle *h, ngx::Parameter *p, DWORD *code) {
    __try {
        return g_rt.relayed ? g_rt.relay.evaluate(g_rt.evaluate, l, h, p) : g_rt.evaluate(l, h, p, nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *code = GetExceptionCode();
        return ngx::kRaised;
    }
}

struct Extra {
    std::string name;
    double value = 0;
};
std::vector<Extra> g_create_extra, g_eval_extra;
bool parse_extra(const std::wstring &a, std::vector<Extra> &out) {
    const size_t eq = a.find(L'=');
    if (eq == std::wstring::npos) return false;
    out.push_back({narrow(a.substr(0, eq)), _wtof(a.substr(eq + 1).c_str())});
    return true;
}

void set_create(ngx::Parameter *p, UINT w, UINT h, unsigned preset) {
    p->Reset();
    p->Set("CreationNodeMask", 1u);
    p->Set("VisibilityNodeMask", 1u);
    p->Set("Width", w);
    p->Set("Height", h);
    p->Set("OutWidth", w);
    p->Set("OutHeight", h);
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
    p->Set("DLSSNR.Hint.Render.Preset", preset);
    p->Set("PerfQualityValue", 0);
    p->Set("DLSS.Feature.Create.Flags", 0);
    for (const Extra &e : g_create_extra) p->Set(e.name.c_str(), e.value);
}

void set_evaluate(ngx::Parameter *p, ID3D12Resource *color, ID3D12Resource *output, ID3D12Resource *motion, UINT w,
                  UINT h, UINT cw, UINT ch, bool reset, float intensity) {
    p->Reset();
    p->Set("DLSSNR.Color", color);
    p->Set("DLSSNR.Output", output);
    p->Set("DLSSNR.MVec", motion);
    p->Set("Width", w);
    p->Set("Height", h);
    p->Set("OutWidth", w);
    p->Set("OutHeight", h);
    for (const char *k : {"DLSSNR.ColorSubrectBaseX", "DLSSNR.ColorSubrectBaseY", "DLSSNR.MVecSubrectBaseX",
                          "DLSSNR.MVecSubrectBaseY", "DLSSNR.OutputSubrectBaseX", "DLSSNR.OutputSubrectBaseY"})
        p->Set(k, 0u);
    p->Set("DLSSNR.ColorSubrectWidth", cw);
    p->Set("DLSSNR.ColorSubrectHeight", ch);
    p->Set("DLSSNR.MVecSubrectWidth", cw);
    p->Set("DLSSNR.MVecSubrectHeight", ch);
    p->Set("DLSSNR.OutputSubrectWidth", w);
    p->Set("DLSSNR.OutputSubrectHeight", h);
    p->Set("DLSSNR.MVecScaleX", 1.0f);
    p->Set("DLSSNR.MVecScaleY", 1.0f);
    p->Set("DLSSNR.Enabled", 1u);
    p->Set("DLSSNR.Reset", reset ? 1u : 0u);
    p->Set("DLSSNR.Intensity", intensity);
    p->Set("DLSSNR.DepthInverted", 0);
    for (const Extra &e : g_eval_extra) p->Set(e.name.c_str(), e.value);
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

std::vector<BYTE> resize(const std::vector<BYTE> &src, UINT sw, UINT sh, UINT w, UINT h) {
    if (sw == w && sh == h) return src;
    std::vector<BYTE> out(size_t(w) * h * 4);
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x)
            memcpy(&out[(size_t(y) * w + x) * 4], &src[(size_t(y * sh / h) * sw + x * sw / w) * 4], 4);
    return out;
}

uint16_t to_half(float f) {
    uint32_t x;
    memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000;
    int e = int((x >> 23) & 0xFF) - 127 + 15;
    uint32_t m = x & 0x7FFFFF;
    if (e <= 0) return uint16_t(sign);
    if (e >= 31) return uint16_t(sign | 0x7C00);
    return uint16_t(sign | (e << 10) | ((m + 0x1000) >> 13));
}
float from_half(uint16_t h) {
    const uint32_t sign = uint32_t(h & 0x8000) << 16;
    const int e = (h >> 10) & 0x1F;
    const uint32_t m = h & 0x3FF;
    uint32_t x = 0;
    if (e == 0) x = sign;
    else if (e == 31) x = sign | 0x7F800000 | (m << 13);
    else x = sign | uint32_t(e - 15 + 127) << 23 | (m << 13);
    float f;
    memcpy(&f, &x, 4);
    return f;
}

enum class Fmt { Rgba8, Rgb10a2, Rgba16f };
DXGI_FORMAT dxgi(Fmt f) {
    return f == Fmt::Rgba8 ? DXGI_FORMAT_R8G8B8A8_UNORM
           : f == Fmt::Rgb10a2 ? DXGI_FORMAT_R10G10B10A2_UNORM
                               : DXGI_FORMAT_R16G16B16A16_FLOAT;
}
UINT bpp(Fmt f) { return f == Fmt::Rgba16f ? 8 : 4; }

// RGBA8 pixels in the probe's format, and back.
std::vector<BYTE> encode(const std::vector<BYTE> &rgba, Fmt f) {
    if (f == Fmt::Rgba8) return rgba;
    const size_t n = rgba.size() / 4;
    std::vector<BYTE> out(n * bpp(f));
    for (size_t i = 0; i < n; ++i) {
        const BYTE *p = &rgba[i * 4];
        if (f == Fmt::Rgb10a2) {
            const uint32_t v = uint32_t(p[0] * 1023 / 255) | uint32_t(p[1] * 1023 / 255) << 10 |
                               uint32_t(p[2] * 1023 / 255) << 20 | 3u << 30;
            memcpy(&out[i * 4], &v, 4);
        } else {
            uint16_t h[4] = {to_half(p[0] / 255.0f), to_half(p[1] / 255.0f), to_half(p[2] / 255.0f), to_half(1.0f)};
            memcpy(&out[i * 8], h, 8);
        }
    }
    return out;
}
std::vector<BYTE> decode(const std::vector<BYTE> &px, Fmt f, size_t n) {
    if (f == Fmt::Rgba8) return px;
    std::vector<BYTE> out(n * 4);
    for (size_t i = 0; i < n; ++i) {
        BYTE *o = &out[i * 4];
        if (f == Fmt::Rgb10a2) {
            uint32_t v;
            memcpy(&v, &px[i * 4], 4);
            for (int c = 0; c < 3; ++c) o[c] = BYTE(((v >> (10 * c)) & 1023) * 255 / 1023);
        } else {
            uint16_t h[4];
            memcpy(h, &px[i * 8], 8);
            for (int c = 0; c < 3; ++c) o[c] = BYTE(std::clamp(from_half(h[c]), 0.0f, 1.0f) * 255.0f + 0.5f);
        }
        o[3] = 255;
    }
    return out;
}

}  // namespace

int wmain(int argc, wchar_t **argv) {
    std::wstring engine = L"C:\\Users\\Abhinav\\Documents\\dlss5\\Glasir\\out\\Glasir\\engine";
    std::wstring seq = L"C:\\Users\\Abhinav\\Documents\\dlss5\\mpv_video\\MPV-SW-Capture\\framegen-addon\\eval\\seq\\pan_1440";
    std::wstring adapter_name = L"5070", save_dir;
    UINT w = 2560, h = 1440, cw = 0, ch = 0;
    int frames = 300;
    Fmt fmt = Fmt::Rgba8;
    unsigned preset = 0;
    float intensity = 1.0f;
    std::wstring relay_path;  // default: ngxhost\nvngx.dll beside the exe; "none" calls the runtime from the exe
    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        if (a == L"--engine" && i + 1 < argc) engine = argv[++i];
        else if (a == L"--seq" && i + 1 < argc) seq = argv[++i];
        else if (a == L"--adapter" && i + 1 < argc) adapter_name = argv[++i];
        else if (a == L"--size" && i + 1 < argc) swscanf_s(argv[++i], L"%ux%u", &w, &h);
        else if (a == L"--frames" && i + 1 < argc) frames = std::max(20, _wtoi(argv[++i]));
        else if (a == L"--save" && i + 1 < argc) save_dir = argv[++i];
        else if (a == L"--relay" && i + 1 < argc) relay_path = argv[++i];
        else if (a == L"--preset" && i + 1 < argc) preset = unsigned(_wtoi(argv[++i]));
        else if (a == L"--intensity" && i + 1 < argc) intensity = float(_wtof(argv[++i]));
        else if (a == L"--create" && i + 1 < argc && parse_extra(argv[i + 1], g_create_extra)) ++i;
        else if (a == L"--eval" && i + 1 < argc && parse_extra(argv[i + 1], g_eval_extra)) ++i;
        else if (a == L"--color-size" && i + 1 < argc) swscanf_s(argv[++i], L"%ux%u", &cw, &ch);
        else if (a == L"--format" && i + 1 < argc) {
            const std::wstring f = argv[++i];
            fmt = f == L"rgb10a2" ? Fmt::Rgb10a2 : f == L"rgba16f" ? Fmt::Rgba16f : Fmt::Rgba8;
        } else {
            fwprintf(stderr, L"usage: spike_ngx.exe [--engine DIR] [--size WxH] [--frames N] [--adapter NAME] [--seq DIR] "
                             L"[--relay PATH|none] [--format rgba8|rgb10a2|rgba16f] [--save DIR] [--preset N] [--intensity X] "
                             L"[--create NAME=V]... [--eval NAME=V]... [--color-size WxH]\n");
            return 2;
        }
    }
    if (!cw || !ch) {
        cw = w;
        ch = h;
    }
    const char *fmt_name = fmt == Fmt::Rgba8 ? "RGBA8" : fmt == Fmt::Rgb10a2 ? "R10G10B10A2" : "RGBA16F";

    std::wstring gpu;
    ComPtr<IDXGIAdapter1> adapter = find_adapter(adapter_name, &gpu);
    if (!adapter) return fprintf(stderr, "no GPU\n"), 1;
    Dx12 dx;
    dx.open(adapter.Get());
    printf("GPU: %s, picture %ux%u %s, %d frames, preset %u, intensity %.2f, no NGX core, no SDK\n", narrow(gpu).c_str(),
           w, h, fmt_name, frames, preset, intensity);
    if (cw != w || ch != h) printf("Color and MVec at %ux%u\n", cw, ch);
    for (const Extra &e : g_create_extra) printf("create: %s = %g\n", e.name.c_str(), e.value);
    for (const Extra &e : g_eval_extra) printf("evaluate: %s = %g\n", e.name.c_str(), e.value);

    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    const std::wstring data_dir = std::wstring(temp) + L"glasir_spike_ngx\\";
    std::filesystem::create_directories(data_dir);

    const std::wstring dll = engine + L"\\nvngx_dlssnr.dll";
    const HMODULE nr = LoadLibraryExW(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!nr) return printf("nvngx_dlssnr.dll did not load (%lu)\n", GetLastError()), 12;
    g_rt.init = reinterpret_cast<ngx::InitExtFn>(GetProcAddress(nr, "NVSDK_NGX_D3D12_Init_Ext"));
    g_rt.create = reinterpret_cast<ngx::CreateFn>(GetProcAddress(nr, "NVSDK_NGX_D3D12_CreateFeature"));
    g_rt.evaluate = reinterpret_cast<ngx::EvaluateFn>(GetProcAddress(nr, "NVSDK_NGX_D3D12_EvaluateFeature"));
    g_rt.release = reinterpret_cast<ngx::ReleaseFn>(GetProcAddress(nr, "NVSDK_NGX_D3D12_ReleaseFeature"));
    g_rt.shutdown = reinterpret_cast<ngx::ShutdownFn>(GetProcAddress(nr, "NVSDK_NGX_D3D12_Shutdown1"));
    if (!g_rt.init || !g_rt.create || !g_rt.evaluate || !g_rt.release) return printf("nvngx_dlssnr.dll lacks an export\n"), 13;
    if (relay_path.empty()) {
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        relay_path = std::filesystem::path(exe).parent_path() / L"ngxhost" / L"nvngx.dll";
    }
    if (relay_path != L"none") {
        if (!g_rt.relay.load(relay_path)) return printf("no relay at %s\n", narrow(relay_path).c_str()), 16;
        g_rt.relayed = true;
        printf("calls into nvngx_dlssnr.dll come from %s\n", narrow(relay_path).c_str());
    } else {
        printf("calls into nvngx_dlssnr.dll come from this exe\n");
    }
    double t0 = now_ms();
    ngx::Result r = g_rt.call_init(ngx::kRuntimeAppId, data_dir.c_str(), dx.device.Get());
    printf("Init_Ext: 0x%08X %s (%.0f ms)\n", r, ngx::result_name(r), now_ms() - t0);
    if (ngx::failed(r)) return 14;

    std::vector<std::vector<BYTE>> clip;
    for (int n = 1; n <= 32; ++n) {
        wchar_t name[32];
        swprintf_s(name, L"\\f%02d.png", n);
        std::vector<BYTE> px;
        UINT iw = 0, ih = 0;
        if (!load_image(seq + name, px, iw, ih)) break;
        clip.push_back(resize(px, iw, ih, w, h));
    }
    if (clip.empty()) {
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
        color[i] = dx.texture(cw, ch, dxgi(fmt), D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        const std::vector<BYTE> px = encode(resize(clip[i], w, h, cw, ch), fmt);
        dx.upload(color[i].Get(), 0, px.data(), cw * bpp(fmt), ch, keep);
        dx.barrier(color[i].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    ComPtr<ID3D12Resource> output = dx.texture(w, h, dxgi(fmt), D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ComPtr<ID3D12Resource> motion = dx.texture(cw, ch, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_NONE,
                                               D3D12_RESOURCE_STATE_COPY_DEST);
    {
        std::vector<uint32_t> zero(size_t(cw) * ch, 0);
        dx.upload(motion.Get(), 0, zero.data(), cw * 4, ch, keep);
        dx.barrier(motion.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    dx.submit_wait_reset();
    keep.clear();

    ngx::Parameters params;
    set_create(&params, w, h, preset);
    ngx::Handle *feature = nullptr;
    DWORD fault = 0;
    t0 = now_ms();
    r = guarded_create(dx.list.Get(), &params, &feature, &fault);
    dx.submit_wait_reset();
    printf("feature 18 create at %ux%u: 0x%08X %s%s (%.0f ms)\n", w, h, r, ngx::result_name(r),
           fault ? " - an exception inside NVIDIA's DLL" : "", now_ms() - t0);
    if (fault) printf("  exception 0x%08lX\n", fault);
    if (ngx::failed(r) || !feature) return 15;

    Times gpu_ms, wall_ms;
    int failures = 0;
    for (int f = 0; f < frames; ++f) {
        ID3D12Resource *in = color[f % color.size()].Get();
        set_evaluate(&params, in, output.Get(), motion.Get(), w, h, cw, ch, f == 0, intensity);
        const double start = now_ms();
        dx.stamp(0);
        DWORD code = 0;
        const ngx::Result e = guarded_evaluate(dx.list.Get(), feature, &params, &code);
        dx.stamp(1);
        dx.resolve(2);
        dx.submit_wait_reset();
        const double wall = now_ms() - start;
        if (ngx::failed(e) || code) {
            if (failures++ < 3) printf("evaluate %d: 0x%08X %s exception 0x%08lX\n", f, e, ngx::result_name(e), code);
            continue;
        }
        if (f >= 10) {
            gpu_ms.add(dx.between(0, 1));
            wall_ms.add(wall);
        }
    }
    printf("evaluates: %d of %d succeeded\n", frames - failures, frames);
    gpu_ms.print("GPU time of one evaluate (timestamps)");
    wall_ms.print("wall clock, record + submit + wait");

    const size_t last = size_t(frames - 1) % color.size();
    const size_t n = size_t(w) * h;
    const std::vector<BYTE> out_px = decode(dx.readback(output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, bpp(fmt)), fmt, n);
    const std::vector<BYTE> in_px = decode(encode(clip[last], fmt), fmt, n);
    double mean_out = 0, mean_in = 0, mean_abs = 0;
    size_t identical = 0;
    for (size_t i = 0; i < n; ++i) {
        const BYTE *o = &out_px[i * 4], *s = &in_px[i * 4];
        mean_out += (o[0] + o[1] + o[2]) / 3.0;
        mean_in += (s[0] + s[1] + s[2]) / 3.0;
        mean_abs += (std::abs(o[0] - s[0]) + std::abs(o[1] - s[1]) + std::abs(o[2] - s[2])) / 3.0;
        if (o[0] == s[0] && o[1] == s[1] && o[2] == s[2]) ++identical;
    }
    mean_out /= double(n);
    mean_in /= double(n);
    mean_abs /= double(n);
    const double identical_share = double(identical) / double(n);
    printf("output (%s): mean level %.1f / 255 (input %.1f), mean |output - input| %.2f, identical pixels %.1f %%\n",
           fmt_name, mean_out, mean_in, mean_abs, identical_share * 100);
    const bool picture_ok = mean_out > 8 && mean_abs > 0.25 && identical_share < 0.9 && std::abs(mean_out - mean_in) < 25;
    if (!save_dir.empty()) {
        std::filesystem::create_directories(save_dir);
        save_png(save_dir + L"\\ngx_input.png", in_px.data(), w, h);
        save_png(save_dir + L"\\ngx_output.png", out_px.data(), w, h);
        printf("saved ngx_input.png and ngx_output.png to %s\n", narrow(save_dir).c_str());
    }

    t0 = now_ms();
    const ngx::Result rr = g_rt.call_release(feature);
    dx.flush();
    const ngx::Result sr = g_rt.call_shutdown(dx.device.Get());
    printf("shutdown: release 0x%08X, runtime shutdown 0x%08X (%.0f ms)\n", rr, sr, now_ms() - t0);
    const bool ok = failures == 0 && picture_ok && !gpu_ms.v.empty();
    printf("RESULT: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 20;
}
