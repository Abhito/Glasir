// SPDX-License-Identifier: MPL-2.0
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
// Copyright (c) 2026 Abhito
// fg_ngx_fg.h - frame generation made for games, run on video: NVIDIA DLSS
// Frame Generation, and Apex Neural Rendering's frame generation (ANR FG),
// which takes DLSS Frame Generation's place and calls.
//
// Both are an nvngx_dlssg.dll that makes the frames between the picture it
// was last given and the one it is given now. Two ways to reach one:
//
//   Nvidia    NVIDIA's, through the driver's NGX core (_nvngx.dll, in the
//             folder HKLM\SOFTWARE\NVIDIA Corporation\Global\NGXCore
//             FullPath names), which loads the newest DLSS Frame Generation
//             it has: from NGX's own download cache
//             (ProgramData\NVIDIA\NGX\models\dlssg, kept up to date by the
//             driver) or the driver's folder - nothing of NVIDIA's comes with
//             Glasir. The core exports the SDK's NGX_SNIPPET_BUILD functions:
//             NVSDK_NGX_D3D12_Init(app id, data path, device, version); the
//             five-argument form with NVSDK_NGX_FeatureCommonInfo is the SDK's
//             static library's, and given to the core it reads the feature
//             info's address as the version (OutOfDate, or not, by chance).
//             RTX 40 and 50 (the core says: FrameGeneration.Available).
//   Provider  A DLL with NGX's Direct3D 12 functions of its own (ANR FG),
//             called directly with a parameter map of ours, as Apex's own
//             replay tool does (record/replay/README.md in its repository):
//             NVSDK_NGX_D3D12_Init_Ext, PopulateParameters_Impl,
//             CreateFeature, EvaluateFeature, ReleaseFeature, Shutdown1.
//
// The names and values are NVIDIA's (the DLSS SDK's nvsdk_ngx_defs_dlssg.h
// and nvsdk_ngx_helpers_dlssg_d3d.h), written out here so that no SDK header
// or library is needed to build; the parameter interface is ngx_abi.h's.
//
// Video has no depth, motion vectors or camera: both find the motion
// themselves, so they get a depth and a motion texture of zeros, identity
// matrices and a plain perspective. The picture is given as the backbuffer
// and as the HUD-less colour (ANR FG interpolates the HUD-less colour).
// States, as NVIDIA's DLSS Frame Generation guide wants them: every input
// (the picture, depth, motion) NON_PIXEL_SHADER_RESOURCE, the output
// UNORDERED_ACCESS. Motion vectors are in pixels from the picture to the one
// before it (DLSSG.MvecScale 1: "already in the correct units", the guide).
//
// Each picture is given once for each frame in between (index 1 to count),
// the first of a run too, with reset on that one (its outputs mean nothing).
#pragma once
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <string>

#include "ngx_abi.h"

namespace fg {

enum class NgxFgKind { Nvidia, Provider };

class NgxFrameGen {
public:
    static constexpr int kFeatureFrameGeneration = 11;  // NVSDK_NGX_Feature_FrameGeneration

    ~NgxFrameGen() { stop(); }

    // Loads and starts it on device. where: Provider, the provider's DLL
    // (Nvidia: not used).
    // data_dir: where NGX may write its logs (made if missing).
    bool start(ID3D12Device *device, NgxFgKind kind, const std::wstring &where, const std::wstring &data_dir,
               std::string &error) {
        stop();
        device_ = device;
        kind_ = kind;
        CreateDirectoryW(data_dir.c_str(), nullptr);
        using namespace glasir::ngx;
        if (kind == NgxFgKind::Nvidia) {
            wchar_t core[MAX_PATH] = {};
            DWORD bytes = sizeof(core);
            if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore", L"FullPath",
                             RRF_RT_REG_SZ, nullptr, core, &bytes) != ERROR_SUCCESS)
                return fail(error, "NVIDIA's driver has no NGX (no NGXCore key)");
            lib_ = LoadLibraryExW((std::wstring(core) + L"\\_nvngx.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            if (!lib_) return fail(error, "the driver's _nvngx.dll did not load");
            if (!bind()) return fail(error, "the driver's NGX lacks a function");
            const auto init = reinterpret_cast<CoreInitFn>(GetProcAddress(lib_, "NVSDK_NGX_D3D12_Init"));
            const auto caps = reinterpret_cast<GetParamsFn>(GetProcAddress(lib_, "NVSDK_NGX_D3D12_GetCapabilityParameters"));
            destroy_params_ = reinterpret_cast<DestroyParamsFn>(GetProcAddress(lib_, "NVSDK_NGX_D3D12_DestroyParameters"));
            shutdown_ = reinterpret_cast<ShutdownPlainFn>(GetProcAddress(lib_, "NVSDK_NGX_D3D12_Shutdown"));
            if (!init || !caps) return fail(error, "the driver's NGX lacks NVSDK_NGX_D3D12_Init");
            const Result r = init(kAppId, data_dir.c_str(), device, kVersionApi);
            if (failed(r)) return fail(error, std::string("NGX did not start: ") + result_name(r));
            started_ = true;
            Parameter *p = nullptr;
            if (failed(caps(&p)) || !p) return fail(error, "NGX has no capability parameters");
            params_ = p;
            unsigned available = 0, max = 1;
            p->Get("FrameGeneration.Available", &available);
            if (!available) return fail(error, "DLSS Frame Generation is not available on this GPU or driver");
            if (!failed(p->Get("DLSSG.MultiFrameCountMax", &max))) max_count_ = int(max ? max : 1);
        } else {
            lib_ = LoadLibraryExW(where.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            if (!lib_) return fail(error, "the frame generation DLL did not load");
            if (!bind()) return fail(error, "the frame generation DLL lacks a function");
            const auto init = reinterpret_cast<InitExtFn>(GetProcAddress(lib_, "NVSDK_NGX_D3D12_Init_Ext"));
            const auto populate = reinterpret_cast<PopulateFn>(GetProcAddress(lib_, "NVSDK_NGX_D3D12_PopulateParameters_Impl"));
            shutdown1_ = reinterpret_cast<ShutdownFn>(GetProcAddress(lib_, "NVSDK_NGX_D3D12_Shutdown1"));
            if (!init) return fail(error, "the frame generation DLL lacks NVSDK_NGX_D3D12_Init_Ext");
            const Result r = init(kAppId, data_dir.c_str(), device, kVersionApi, &own_);
            if (failed(r)) return fail(error, std::string("it did not start: ") + result_name(r));
            started_ = true;
            if (populate) populate(&own_);
            params_ = &own_;
            unsigned max = 1;
            if (!failed(own_.Get("DLSSG.MultiFrameCountMax", &max))) max_count_ = int(max ? max : 1);
        }
        return true;
    }

    // Frames it can make between two pictures (1: 2x only).
    int max_count() const { return max_count_; }
    bool started() const { return started_; }
    bool ready() const { return handle_ != nullptr; }
    UINT width() const { return width_; }
    UINT height() const { return height_; }
    DXGI_FORMAT format() const { return format_; }
    // The motion vectors it is given (R16G16_FLOAT, pixels from the picture
    // to the one before it; zeros unless written), in NON_PIXEL_SHADER_RESOURCE
    // between evaluates: a writer moves it to COPY_DEST and back.
    ID3D12Resource *motion() const { return motion_.Get(); }

    // Makes the feature for pictures of this size and format (recorded into
    // list, which must run before the first evaluate), and the zero depth and
    // motion it is given.
    bool create(ID3D12GraphicsCommandList *list, UINT width, UINT height, DXGI_FORMAT format, std::string &error) {
        release();
        if (!started_) return fail(error, "not started");
        using namespace glasir::ngx;
        depth_ = texture(width, height, DXGI_FORMAT_R32_FLOAT);
        motion_ = texture(width, height, DXGI_FORMAT_R16G16_FLOAT);
        if (!depth_ || !motion_) return fail(error, "no depth or motion texture");
        params_->Set("CreationNodeMask", 1u);
        params_->Set("VisibilityNodeMask", 1u);
        params_->Set("Width", width);
        params_->Set("Height", height);
        params_->Set("DLSSG.BackbufferFormat", unsigned(format));
        params_->Set("DLSSG.InternalWidth", width);
        params_->Set("DLSSG.InternalHeight", height);
        params_->Set("DLSSG.DynamicResolution", 0u);
        const Result r = create_(list, kFeatureFrameGeneration, params_, &handle_);
        if (failed(r)) {
            handle_ = nullptr;
            return fail(error, std::string("frame generation was not made: ") + result_name(r));
        }
        width_ = width, height_ = height, format_ = format;
        return true;
    }

    // Gives it picture (NON_PIXEL_SHADER_RESOURCE) for the frame in between
    // number index of count, drawn into out (UNORDERED_ACCESS, the picture's
    // size and format). reset: the first picture of a run (or after a cut).
    bool evaluate(ID3D12GraphicsCommandList *list, ID3D12Resource *picture, ID3D12Resource *out, int count, int index,
                  bool reset, bool hdr, std::string &error) {
        using namespace glasir::ngx;
        if (!handle_) return fail(error, "not made");
        static float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        Parameter *p = params_;
        p->Set("DLSSG.Backbuffer", picture);
        p->Set("DLSSG.HUDLess", picture);
        p->Set("DLSSG.Depth", depth_.Get());
        p->Set("DLSSG.MVecs", motion_.Get());
        p->Set("DLSSG.OutputInterpolated", out);
        p->Set("DLSSG.MultiFrameCount", unsigned(count));
        p->Set("DLSSG.MultiFrameIndex", unsigned(index));
        p->Set("DLSSG.Reset", reset ? 1u : 0u);
        p->Set("DLSSG.ColorBuffersHDR", hdr ? 1u : 0u);
        p->Set("DLSSG.DepthInverted", 0u);
        p->Set("DLSSG.CameraMotionIncluded", 1u);
        p->Set("DLSSG.NotRenderingGameFrames", 0u);
        p->Set("DLSSG.MenuDetectionEnabled", 0u);
        p->Set("DLSSG.MvecScaleX", 1.0f);
        p->Set("DLSSG.MvecScaleY", 1.0f);
        p->Set("DLSSG.JitterOffsetX", 0.0f);
        p->Set("DLSSG.JitterOffsetY", 0.0f);
        p->Set("DLSSG.CameraNear", 0.1f);
        p->Set("DLSSG.CameraFar", 1000.0f);
        p->Set("DLSSG.CameraFOV", 1.0f);
        p->Set("DLSSG.CameraAspectRatio", float(width_) / float(height_ ? height_ : 1));
        for (const char *m : {"DLSSG.CameraViewToClip", "DLSSG.ClipToCameraView", "DLSSG.ClipToLensClip",
                              "DLSSG.ClipToPrevClip", "DLSSG.PrevClipToClip"})
            p->Set(m, static_cast<void *>(identity));
        const Result r = evaluate_(list, handle_, p, nullptr);
        if (failed(r)) return fail(error, std::string("evaluate: ") + result_name(r));
        return true;
    }

    // The feature (after the GPU is done with it).
    void release() {
        if (handle_ && release_) release_(handle_);
        handle_ = nullptr;
        depth_.Reset();
        motion_.Reset();
        width_ = height_ = 0;
    }

    // Everything (after the GPU is done with it).
    void stop() {
        release();
        if (kind_ == NgxFgKind::Nvidia && params_ && destroy_params_) destroy_params_(params_);
        params_ = nullptr;
        if (started_) {
            if (kind_ == NgxFgKind::Nvidia && shutdown_) shutdown_();
            if (kind_ == NgxFgKind::Provider && shutdown1_) shutdown1_(device_);
        }
        started_ = false;
        own_.Reset();
        if (lib_) FreeLibrary(lib_);
        lib_ = nullptr;
        device_ = nullptr;
        max_count_ = 1;
    }

private:
    // Glasir's own id ("GLAS" in ASCII), registered with nobody: NGX applies
    // its rules for unknown applications.
    static constexpr unsigned long long kAppId = 0x474C4153ULL;

    // The core's own NVSDK_NGX_D3D12_Init (the SDK's NGX_SNIPPET_BUILD form).
    using CoreInitFn = glasir::ngx::Result(__cdecl *)(unsigned long long, const wchar_t *, ID3D12Device *, unsigned);
    using GetParamsFn = glasir::ngx::Result(__cdecl *)(glasir::ngx::Parameter **);
    using DestroyParamsFn = glasir::ngx::Result(__cdecl *)(glasir::ngx::Parameter *);
    using PopulateFn = glasir::ngx::Result(__cdecl *)(glasir::ngx::Parameter *);
    using ShutdownPlainFn = glasir::ngx::Result(__cdecl *)();

    bool bind() {
        create_ = reinterpret_cast<glasir::ngx::CreateFn>(GetProcAddress(lib_, "NVSDK_NGX_D3D12_CreateFeature"));
        evaluate_ = reinterpret_cast<glasir::ngx::EvaluateFn>(GetProcAddress(lib_, "NVSDK_NGX_D3D12_EvaluateFeature"));
        release_ = reinterpret_cast<glasir::ngx::ReleaseFn>(GetProcAddress(lib_, "NVSDK_NGX_D3D12_ReleaseFeature"));
        return create_ && evaluate_ && release_;
    }

    bool fail(std::string &error, std::string why) {
        error = std::move(why);
        return false;
    }

    Microsoft::WRL::ComPtr<ID3D12Resource> texture(UINT w, UINT h, DXGI_FORMAT format) {
        D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w;
        d.Height = h;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = format;
        d.SampleDesc.Count = 1;
        Microsoft::WRL::ComPtr<ID3D12Resource> r;
        // Committed resources start as zeros.
        if (FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d,
                                                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                                    nullptr, IID_PPV_ARGS(&r))))
            return nullptr;
        return r;
    }

    NgxFgKind kind_ = NgxFgKind::Nvidia;
    HMODULE lib_ = nullptr;
    ID3D12Device *device_ = nullptr;
    bool started_ = false;
    int max_count_ = 1;
    glasir::ngx::Parameters own_;
    glasir::ngx::Parameter *params_ = nullptr;
    glasir::ngx::Handle *handle_ = nullptr;
    glasir::ngx::CreateFn create_ = nullptr;
    glasir::ngx::EvaluateFn evaluate_ = nullptr;
    glasir::ngx::ReleaseFn release_ = nullptr;
    glasir::ngx::ShutdownFn shutdown1_ = nullptr;
    ShutdownPlainFn shutdown_ = nullptr;
    DestroyParamsFn destroy_params_ = nullptr;
    Microsoft::WRL::ComPtr<ID3D12Resource> depth_, motion_;
    UINT width_ = 0, height_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
};

}  // namespace fg
