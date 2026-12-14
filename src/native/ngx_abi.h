// SPDX-License-Identifier: MIT
// The few parts of NVIDIA NGX's C/C++ binary interface Glasir uses to run
// DLSS 5's neural rendering (nvngx_dlssnr.dll, NGX feature 18), declared
// here so that Glasir builds with no NVIDIA SDK headers or libraries; the
// runtime is found and bound when it runs (dlss5_stage.cpp), never linked.
// Written from what the runtime's exports take, as RenoDX-DLSS5 (MIT) and
// the phase 0 spike found them (docs/NATIVE-PHASE0.md, A); the parameter
// interface's virtual functions are declared in the order NGX's own is
// (MSVC builds the same table from the same order), checked in a scratch
// build against NVIDIA's header
// (each overload called through NVIDIA's type reached the same one here).
// Re-check when a function is added.
//
// The calls (the signed runtime's own exports, not NGX's core in the driver):
//   NVSDK_NGX_D3D12_Init_Ext(app id, data path, device, version, parameters)
//   NVSDK_NGX_D3D12_CreateFeature(list, feature, parameters, &handle)
//   NVSDK_NGX_D3D12_EvaluateFeature(list, handle, parameters, progress)
//   NVSDK_NGX_D3D12_ReleaseFeature(handle)
//   NVSDK_NGX_D3D12_Shutdown1(device)
// They answer PlatformError unless the module they are called from is a
// file named nvngx.dll: Glasir's relay (ngx_relay.cpp) makes them.
#pragma once
#include <windows.h>
#include <d3d12.h>

#include <map>
#include <new>
#include <string>
#include <type_traits>

struct ID3D11Resource;

namespace glasir::ngx {

// NVSDK_NGX_Result: 1 is success, 0xBAD000xx a failure.
using Result = unsigned int;
constexpr Result kSuccess = 0x1;
constexpr Result kFail = 0xBAD00000;
constexpr Result kInvalidParameter = 0xBAD00005;
constexpr Result kMissingInput = 0xBAD0000A;
constexpr Result kRaised = 0x7FFFFFFF;  // Glasir's own: the call raised an exception
inline bool failed(Result r) { return (r & 0xFFF00000u) == 0xBAD00000u || r == kRaised; }
inline const char *result_name(Result r) {
    switch (r) {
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
    case kRaised: return "raised an exception";
    default: return "unknown";
    }
}

constexpr unsigned kVersionApi = 0x15;            // NGX's API version 1.5
constexpr int kFeatureNeuralRendering = 18;       // NVSDK_NGX_Feature_Reserved18: DLSS 5's neural rendering
constexpr unsigned long long kRuntimeAppId = 0x876232CULL;  // what the signed runtime takes (RenoDX-DLSS5's)

struct Handle;  // opaque: made by CreateFeature, given back to ReleaseFeature

// NVSDK_NGX_Parameter: a block of named values the runtime reads (and writes).
struct Parameter {
    virtual void Set(const char *name, unsigned long long value) = 0;
    virtual void Set(const char *name, float value) = 0;
    virtual void Set(const char *name, double value) = 0;
    virtual void Set(const char *name, unsigned int value) = 0;
    virtual void Set(const char *name, int value) = 0;
    virtual void Set(const char *name, ID3D11Resource *value) = 0;
    virtual void Set(const char *name, ID3D12Resource *value) = 0;
    virtual void Set(const char *name, void *value) = 0;

    virtual Result Get(const char *name, unsigned long long *value) const = 0;
    virtual Result Get(const char *name, float *value) const = 0;
    virtual Result Get(const char *name, double *value) const = 0;
    virtual Result Get(const char *name, unsigned int *value) const = 0;
    virtual Result Get(const char *name, int *value) const = 0;
    virtual Result Get(const char *name, ID3D11Resource **value) const = 0;
    virtual Result Get(const char *name, ID3D12Resource **value) const = 0;
    virtual Result Get(const char *name, void **value) const = 0;

    virtual void Reset() = 0;
};

// The runtime's exports (NVSDK_CONV is __cdecl; on x64 the one convention).
using InitExtFn = Result(__cdecl *)(unsigned long long app_id, const wchar_t *data_path, ID3D12Device *device,
                                    unsigned version, const Parameter *parameters);
using CreateFn = Result(__cdecl *)(ID3D12GraphicsCommandList *list, int feature, Parameter *parameters,
                                   Handle **handle);
using EvaluateFn = Result(__cdecl *)(ID3D12GraphicsCommandList *list, const Handle *handle,
                                     const Parameter *parameters, void *progress);
using ReleaseFn = Result(__cdecl *)(Handle *handle);
using ShutdownFn = Result(__cdecl *)(ID3D12Device *device);

// The relay's exports (ngx_relay.cpp): each makes one of the calls above.
using RelayInitFn = Result(__cdecl *)(InitExtFn, unsigned long long, const wchar_t *, ID3D12Device *, unsigned,
                                      const Parameter *);
using RelayCreateFn = Result(__cdecl *)(CreateFn, ID3D12GraphicsCommandList *, int, Parameter *, Handle **);
using RelayEvaluateFn = Result(__cdecl *)(EvaluateFn, ID3D12GraphicsCommandList *, const Handle *,
                                          const Parameter *);
using RelayReleaseFn = Result(__cdecl *)(ReleaseFn, Handle *);
using RelayShutdownFn = Result(__cdecl *)(ShutdownFn, ID3D12Device *);

// A parameter block of Glasir's own (the signed runtime exports no
// allocator; NGX's core, which has one, is not needed for it). Numbers are
// kept once and read back as any number type, pointers as any pointer; a
// name never set answers MissingInput.
class Parameters final : public Parameter {
public:
    void Set(const char *name, unsigned long long value) override { store(name, value); }
    void Set(const char *name, float value) override { store(name, value); }
    void Set(const char *name, double value) override { store(name, value); }
    void Set(const char *name, unsigned int value) override { store(name, value); }
    void Set(const char *name, int value) override { store(name, value); }
    void Set(const char *name, ID3D11Resource *value) override { store(name, value); }
    void Set(const char *name, ID3D12Resource *value) override { store(name, value); }
    void Set(const char *name, void *value) override { store(name, value); }

    Result Get(const char *name, unsigned long long *value) const override { return load(name, value); }
    Result Get(const char *name, float *value) const override { return load(name, value); }
    Result Get(const char *name, double *value) const override { return load(name, value); }
    Result Get(const char *name, unsigned int *value) const override { return load(name, value); }
    Result Get(const char *name, int *value) const override { return load(name, value); }
    Result Get(const char *name, ID3D11Resource **value) const override { return load(name, value); }
    Result Get(const char *name, ID3D12Resource **value) const override { return load(name, value); }
    Result Get(const char *name, void **value) const override { return load(name, value); }

    void Reset() override { entries_.clear(); }

private:
    struct Entry {
        double number = 0;
        void *pointer = nullptr;
        bool has_number = false, has_pointer = false;
    };
    template <typename T>
    void store(const char *name, T value) {
        if (!name) return;
        Entry &e = entries_[name];
        if constexpr (std::is_pointer_v<T>) {
            e.pointer = value;
            e.has_pointer = true;
        } else {
            e.number = static_cast<double>(value);
            e.has_number = true;
        }
    }
    template <typename T>
    Result load(const char *name, T *out) const {
        if (!name || !out) return kInvalidParameter;
        const auto it = entries_.find(name);
        if (it == entries_.end()) return kMissingInput;
        if constexpr (std::is_pointer_v<T>) {
            if (!it->second.has_pointer) return kMissingInput;
            *out = static_cast<T>(it->second.pointer);
        } else {
            if (!it->second.has_number) return kMissingInput;
            *out = static_cast<T>(it->second.number);
        }
        return kSuccess;
    }
    std::map<std::string, Entry, std::less<>> entries_;
};

}  // namespace glasir::ngx
