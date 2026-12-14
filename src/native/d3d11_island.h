// SPDX-License-Identifier: MIT
// The Direct3D 11 island beside the native engine's Direct3D 12 presenter
// (docs/NATIVE-PHASE0.md, C: zero-copy, +0.22 ms a round trip): a Direct3D 11
// device on the same GPU, for the code that is Direct3D 11 for now:
// fg_interp.h's frame generation and NVIDIA Video Frame Generation
// (fg_interp_stage.h), NVIDIA Super Resolution and the GPU's video
// processor (island_scaler.h). Each stage has an island of its own. Work
// on an island never touches the presenter's device: the driver keeps
// G-SYNC for the presenter while the video processor runs RTX VSR here
// (docs/NATIVE-PHASE0.md, C).
//
// Textures are made on the Direct3D 12 device with D3D12_HEAP_FLAG_SHARED
// and opened on the island by NT handle (OpenSharedResource1). Two fences,
// made on Direct3D 12 with D3D12_FENCE_FLAG_SHARED and opened with
// OpenSharedFence, carry the order across, each signalled from one side
// only: "to" by the Direct3D 12 queue when the island may read, "from" by
// the island when its work is done. A shared texture is in
// D3D12_RESOURCE_STATE_COMMON whenever the island touches it.
//
// Everything here runs on the render thread (the island's immediate
// context has no other user).
#pragma once
#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <string>

namespace glasir::native {

using Microsoft::WRL::ComPtr;

class D3D11Island {
public:
    struct Shared {
        ComPtr<ID3D12Resource> r12;
        ComPtr<ID3D11Texture2D> t11;
        HANDLE handle = nullptr;
        UINT w = 0, h = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        void reset() {
            r12.Reset();
            t11.Reset();
            if (handle) CloseHandle(handle);
            handle = nullptr;
            w = h = 0;
        }
    };

    D3D11Island() = default;
    D3D11Island(const D3D11Island &) = delete;
    D3D11Island &operator=(const D3D11Island &) = delete;
    ~D3D11Island() { destroy(); }

    // A Direct3D 11 device on device12's GPU and the two fences.
    bool create(ID3D12Device *device12, std::string &error);
    void destroy();
    bool ready() const { return device_ != nullptr; }

    // A texture made on Direct3D 12 (in COMMON, render target allowed) and
    // its Direct3D 11 side.
    bool share(UINT w, UINT h, DXGI_FORMAT format, Shared &out, std::string &error);

    // The Direct3D 12 queue lets the island go on (after everything it
    // was given before this call); returns the value.
    UINT64 hand_over(ID3D12CommandQueue *queue);
    // The island waits (on the GPU) for that value, does its work, and
    // signals "from"; returns the value the Direct3D 12 side waits for.
    void island_wait(UINT64 value);
    UINT64 island_done();

    ID3D11Device *device() const { return device_.Get(); }
    ID3D11DeviceContext *context() const { return context_.Get(); }
    ID3D12Device *device12() const { return device12_.Get(); }
    ID3D12Fence *from_fence() const { return from12_.Get(); }

    // GPU time on the island, by timestamp queries read a few frames later
    // (never waiting): time_begin()/time_end() around the work; take_time()
    // gives each result once, in seconds, when it is in.
    void time_begin();
    void time_end();
    bool take_time(double &seconds);

private:
    ComPtr<ID3D12Device> device12_;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11Device1> device1_;
    ComPtr<ID3D11Device5> device5_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11DeviceContext4> context4_;
    ComPtr<ID3D12Fence> to12_, from12_;
    ComPtr<ID3D11Fence> to11_, from11_;
    UINT64 to_value_ = 0, from_value_ = 0;

    static constexpr int kQueries = 4;
    struct Timing {
        ComPtr<ID3D11Query> disjoint, begin, end;
        bool pending = false;
    };
    Timing timings_[kQueries];
    int timing_next_ = 0;
    bool timing_open_ = false;
};

}  // namespace glasir::native
