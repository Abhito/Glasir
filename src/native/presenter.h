// SPDX-License-Identifier: MIT
// The native engine's Direct3D 12 presenter (the design measured in
// spikes/README.md, B):
//
// - one device, on the GPU the window's monitor is connected to, with two
//   queues: present (direct) and enhance (compute; for phase 2 and 3, idle
//   now);
// - a flip-model swap chain: FLIP_DISCARD, three buffers, R10G10B10A2, the
//   frame latency waitable object with SetMaximumFrameLatency(1), and
//   ALLOW_TEARING with sync interval 0 where the system allows tearing
//   (G-SYNC / VRR); interval 1 where it does not;
// - SDR (RGB_FULL_G22_NONE_P709) or HDR10 (RGB_FULL_G2084_NONE_P2020, with
//   HDR10 metadata) on the same swap chain, switched between presents;
// - an upload ring of three persistently mapped buffers: the frame thread
//   copies each new frame from the FrameSlot into a free one, the render
//   thread copies the newest into the picture's textures (the PCIe copy a
//   capture costs) and converts it into the back buffer (present.hlsl);
// - the overlay: Dear ImGui (imgui_impl_dx12) drawn into RGBA8 textures,
//   put onto the back buffer in its encoding by src/overlay/composite.hlsl,
//   as the classic engine's menu is;
// - the screenshot: the picture's rectangle copied into a readback buffer
//   before the overlay, read once the GPU is done (never waiting on it).
#pragma once
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "capture.h"

struct ImDrawData;

namespace glasir::native {

using Microsoft::WRL::ComPtr;

// A picture read back for the screenshot: R10G10B10A2, tightly packed.
struct Readback {
    UINT width = 0, height = 0;
    bool hdr = false;  // PQ BT.2020 (else SDR gamma BT.709)
    std::vector<BYTE> pixels;
};

class Presenter {
public:
    static constexpr UINT kBuffers = 3;
    static constexpr UINT kUploadSlots = 3;

    Presenter() = default;
    Presenter(const Presenter &) = delete;
    Presenter &operator=(const Presenter &) = delete;
    ~Presenter() { shutdown(); }

    // Creates the device, the queues, the swap chain for hwnd's client
    // area, and the picture's textures for this layout.
    bool init(HWND hwnd, const FrameLayout &layout, std::wstring &error);
    void shutdown();

    // ------------------------------------------------ frame thread
    // Copies a tightly packed frame into a free upload buffer; the render
    // thread takes the newest. False if no buffer came free in time (the
    // frame is dropped). Sets the frame event.
    bool write_frame(const BYTE *data, size_t bytes);
    HANDLE frame_event() const { return frame_event_; }

    // ------------------------------------------------ render thread
    // The swap chain at the window's new client size (no new swap chain).
    bool resize(UINT width, UINT height);
    UINT width() const { return width_; }
    UINT height() const { return height_; }

    // SDR or HDR10 output. hdr10 is a wish: false if the display cannot show
    // it (Windows HDR off), and then the picture pass tone-maps.
    bool set_output(bool hdr10, int peak_nits);
    bool output_hdr() const { return output_hdr_; }
    const wchar_t *color_space_name() const;

    struct Frame {
        RECT picture{};             // the picture's rectangle in the back buffer
        bool source_hdr = false;    // HDR10 frames (else SDR)
        bool full_range = false;    // SDR full range
        float paper_white = 203.0f; // nits
        // The overlay, built when it is drawn (Dear ImGui's draw data lasts
        // until its next frame): pass 0 the menu and toasts, at paper_white;
        // pass 1 the corner HUD, dimmer in HDR, clipped to scissor. Null: nothing.
        std::function<ImDrawData *(int pass, RECT &scissor)> overlay;
        bool screenshot = false;    // read the picture back for a screenshot
    };
    // Waits for the swap chain, takes the newest uploaded frame if there is
    // one, draws, presents. new_frame: a new frame from the source was shown.
    HRESULT render(const Frame &f, bool &new_frame);

    // A screenshot's pixels, once the GPU has made them (else false).
    bool take_readback(Readback &out);
    bool readback_busy() const { return readback_.Get() != nullptr; }

    // Dear ImGui's renderer on this device (after init, before shutdown).
    bool imgui_init();
    void imgui_shutdown();

    ID3D12Device *device() const { return device_.Get(); }
    ID3D12CommandQueue *present_queue() const { return present_queue_.Get(); }
    ID3D12CommandQueue *enhance_queue() const { return enhance_queue_.Get(); }
    std::wstring adapter_name() const { return adapter_name_; }
    bool tearing() const { return tearing_; }
    UINT64 presented() const { return presented_; }
    UINT swap_chains_created() const { return swap_chains_created_; }
    UINT64 dropped_uploads() const { return dropped_uploads_.load(); }

private:
    struct UploadSlot {
        ComPtr<ID3D12Resource> buffer;
        BYTE *mapped = nullptr;
        UINT64 fence = 0;      // done with once the fence reaches this
        bool writing = false;  // the frame thread is copying into it
    };

    bool create_swap_chain(HWND hwnd, std::wstring &error);
    bool create_targets();
    void release_targets();
    bool create_pipelines(std::wstring &error);
    bool create_source(std::wstring &error);
    bool create_ui_textures();
    void wait_idle();
    void record_upload(UINT slot);
    void record_picture(const Frame &f, D3D12_CPU_DESCRIPTOR_HANDLE rtv);
    void record_screenshot(const Frame &f);
    void record_ui(ImDrawData *data, UINT index, float paper, const RECT *scissor, D3D12_CPU_DESCRIPTOR_HANDLE rtv);
    void barrier(ID3D12Resource *r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after);

    HWND hwnd_ = nullptr;
    FrameLayout layout_;
    std::wstring adapter_name_;
    ComPtr<IDXGIFactory6> factory_;
    ComPtr<IDXGIAdapter1> adapter_;
    ComPtr<ID3D12Device> device_;
    ComPtr<ID3D12CommandQueue> present_queue_, enhance_queue_;
    ComPtr<ID3D12GraphicsCommandList> list_;
    ComPtr<ID3D12CommandAllocator> allocators_[kBuffers];
    UINT64 allocator_fence_[kBuffers]{};
    ComPtr<ID3D12Fence> fence_;
    UINT64 fence_value_ = 0;
    HANDLE fence_event_ = nullptr;

    ComPtr<IDXGISwapChain4> swap_chain_;
    HANDLE waitable_ = nullptr;
    bool tearing_ = false;
    UINT width_ = 0, height_ = 0;
    ComPtr<ID3D12Resource> back_[kBuffers];
    ComPtr<ID3D12DescriptorHeap> rtv_heap_;  // back buffers, then the two UI textures
    UINT rtv_size_ = 0;
    bool output_hdr_ = false;
    UINT swap_chains_created_ = 0;
    UINT64 presented_ = 0;

    // Shader-visible: 0-1 the picture's planes, 2-3 the UI textures, then Dear ImGui's.
    ComPtr<ID3D12DescriptorHeap> srv_heap_;
    UINT srv_size_ = 0;
    std::vector<int> imgui_free_;  // free descriptor indices for Dear ImGui
    bool imgui_ready_ = false;

    ComPtr<ID3D12RootSignature> picture_rs_, composite_rs_;
    ComPtr<ID3D12PipelineState> picture_pso_, composite_pso_;

    // The picture's textures (planar: Y and CbCr; packed: one) and the upload ring.
    ComPtr<ID3D12Resource> planes_[2];
    UINT plane_count_ = 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint_[2]{};
    UINT footprint_rows_[2]{};
    UINT64 upload_bytes_ = 0;
    bool planes_written_ = false;  // in PIXEL_SHADER_RESOURCE once copied into
    UploadSlot slots_[kUploadSlots];
    std::mutex ring_mutex_;
    int pending_ = -1;  // newest written slot the render thread has not taken
    HANDLE frame_event_ = nullptr;
    std::atomic<UINT64> dropped_uploads_{0};

    ComPtr<ID3D12Resource> ui_[2];  // RGBA8: menu and toasts, the HUD
    UINT ui_w_ = 0, ui_h_ = 0;

    ComPtr<ID3D12Resource> readback_;
    UINT64 readback_fence_ = 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT readback_fp_{};
    UINT readback_w_ = 0, readback_h_ = 0;
    bool readback_hdr_ = false;
};

}  // namespace glasir::native
