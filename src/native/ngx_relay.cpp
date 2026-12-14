// SPDX-License-Identifier: MIT
// Glasir's NGX relay: a DLL whose file is named nvngx.dll (installed as
// engine\ngxhost\nvngx.dll) that makes Glasir's calls into DLSS 5's runtime,
// nvngx_dlssnr.dll (dlss5_stage.cpp loads both).
//
// Why: the runtime's Direct3D 12 entry points answer PlatformError
// (0xBAD00002) unless the module they are called from is a file named
// nvngx.dll (docs/NATIVE-PHASE0.md, A). Calling from a module that really has
// that name needs no patching of anything. It lives in a folder of its own:
// NGX's loader also looks for its core under that name beside the exe.
//
// Each export calls the function it is given and keeps the result after
// the call, so that the compiler cannot make the call a jump: the return
// address the runtime looks at must be in here.
#include <windows.h>
#include <d3d12.h>

#include "ngx_abi.h"

using namespace glasir::ngx;

namespace {
volatile Result g_last = kSuccess;
}

extern "C" {

__declspec(dllexport) __declspec(noinline) Result RelayInitExt(InitExtFn f, unsigned long long app,
                                                               const wchar_t *path, ID3D12Device *device,
                                                               unsigned version, const Parameter *p) {
    const Result r = f(app, path, device, version, p);
    g_last = r;
    return r;
}

__declspec(dllexport) __declspec(noinline) Result RelayCreate(CreateFn f, ID3D12GraphicsCommandList *l, int feature,
                                                              Parameter *p, Handle **h) {
    const Result r = f(l, feature, p, h);
    g_last = r;
    return r;
}

__declspec(dllexport) __declspec(noinline) Result RelayEvaluate(EvaluateFn f, ID3D12GraphicsCommandList *l,
                                                                const Handle *h, const Parameter *p) {
    const Result r = f(l, h, p, nullptr);
    g_last = r;
    return r;
}

__declspec(dllexport) __declspec(noinline) Result RelayRelease(ReleaseFn f, Handle *h) {
    const Result r = f(h);
    g_last = r;
    return r;
}

__declspec(dllexport) __declspec(noinline) Result RelayShutdown(ShutdownFn f, ID3D12Device *d) {
    const Result r = f(d);
    g_last = r;
    return r;
}

}  // extern "C"
