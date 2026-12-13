// SPDX-License-Identifier: MIT
// Spike A's relay: a DLL whose file is named nvngx.dll that makes the calls
// into nvngx_dlssnr.dll for spike_ngx.exe.
//
// Why: the runtime's D3D12 entry points answer PlatformError (0xBAD00002)
// unless GetModuleFileNameW of the module they are called from says
// "nvngx.dll" (RenoDX-DLSS5 patches the runtime's import of
// GetModuleFileNameW to say so; dlss5mgr's ScreenNative names its own
// executable nvngx.dll). Calling from a module that really has that name
// needs neither. Each call stores its result after the call so the
// compiler cannot turn it into a jump: the return address must be in here.
#include <windows.h>
#include <d3d12.h>

#include <nvsdk_ngx.h>

namespace {
volatile NVSDK_NGX_Result g_last = NVSDK_NGX_Result_Success;
}

using InitExtFn = NVSDK_NGX_Result(NVSDK_CONV *)(unsigned long long, const wchar_t *, ID3D12Device *, NVSDK_NGX_Version,
                                                 const NVSDK_NGX_Parameter *);
using CreateFn = NVSDK_NGX_Result(NVSDK_CONV *)(ID3D12GraphicsCommandList *, NVSDK_NGX_Feature, NVSDK_NGX_Parameter *,
                                                NVSDK_NGX_Handle **);
using EvaluateFn = NVSDK_NGX_Result(NVSDK_CONV *)(ID3D12GraphicsCommandList *, const NVSDK_NGX_Handle *,
                                                  const NVSDK_NGX_Parameter *, PFN_NVSDK_NGX_ProgressCallback);
using ReleaseFn = NVSDK_NGX_Result(NVSDK_CONV *)(NVSDK_NGX_Handle *);
using ShutdownFn = NVSDK_NGX_Result(NVSDK_CONV *)(ID3D12Device *);

extern "C" {

__declspec(dllexport) __declspec(noinline) NVSDK_NGX_Result RelayInitExt(InitExtFn f, unsigned long long app,
                                                                         const wchar_t *path, ID3D12Device *device,
                                                                         NVSDK_NGX_Version v,
                                                                         const NVSDK_NGX_Parameter *p) {
    const NVSDK_NGX_Result r = f(app, path, device, v, p);
    g_last = r;
    return r;
}

__declspec(dllexport) __declspec(noinline) NVSDK_NGX_Result RelayCreate(CreateFn f, ID3D12GraphicsCommandList *l,
                                                                        NVSDK_NGX_Feature id, NVSDK_NGX_Parameter *p,
                                                                        NVSDK_NGX_Handle **h) {
    const NVSDK_NGX_Result r = f(l, id, p, h);
    g_last = r;
    return r;
}

__declspec(dllexport) __declspec(noinline) NVSDK_NGX_Result RelayEvaluate(EvaluateFn f, ID3D12GraphicsCommandList *l,
                                                                          const NVSDK_NGX_Handle *h,
                                                                          const NVSDK_NGX_Parameter *p) {
    const NVSDK_NGX_Result r = f(l, h, p, nullptr);
    g_last = r;
    return r;
}

__declspec(dllexport) __declspec(noinline) NVSDK_NGX_Result RelayRelease(ReleaseFn f, NVSDK_NGX_Handle *h) {
    const NVSDK_NGX_Result r = f(h);
    g_last = r;
    return r;
}

__declspec(dllexport) __declspec(noinline) NVSDK_NGX_Result RelayShutdown(ShutdownFn f, ID3D12Device *d) {
    const NVSDK_NGX_Result r = f(d);
    g_last = r;
    return r;
}

}  // extern "C"
