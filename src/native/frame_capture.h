// SPDX-License-Identifier: MIT
// F9's frames in the native engine: five real frames in a row as they reach
// the screen and the frames made in between them, saved as the classic
// engine's add-on saves them - Captures\<date-time>\f01.png .. f05.png and
// between_f01_f02.png, ... (with 3x and 4x, between_f01_f02_1.png .. _3) -
// so that the bug report gets pictures of them (frame_preview.h) and
// fg_eval reads the folder like one of its clips.
//
// - Nothing is made or copied until a capture is armed (F9, IPC, or
//   GLASIR_FRAMEGEN_CAPTURE_AFTER): playing costs no memory and no GPU time.
// - Armed, the render thread copies the picture's rectangle of each back
//   buffer (drawn, before the menu, toasts and HUD go over it; no black bars)
//   into a readback buffer (system memory) made for that frame, from the next
//   real frame of a new frame from the source on.
// - Once the fifth real frame is drawn, a thread of its own waits on the GPU
//   for the copies, converts them and writes the PNG files: never the render
//   thread. Anything that breaks the run (a new size, SDR <-> HDR, a setting
//   that makes the picture again) ends it with the frames it has; a still
//   picture (no new frame for 2 s) gives the frame shown as f01.
// - HDR10 output (PQ, BT.2020): 16-bit RGBA; SDR: 8-bit. A 16-bit capture
//   always means PQ, as the eval tools and frame_preview.h read it.
#pragma once
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <atomic>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace glasir::native {

class FrameCapture {
public:
    static constexpr int kReals = 5;
    static constexpr double kStillAfter = 2.0;  // s without a real frame: the picture shown is f01
    static constexpr double kGiveUpAfter = 4.0; // s with nothing at all: no frames

    // What a drawn frame is.
    enum class Role { Real, Between, Still };

    struct Result {
        std::wstring folder;  // Captures\<date-time>, empty if none was saved
        std::string why;      // why not, or what cut it short (words)
        int reals = 0, betweens = 0;
    };

    FrameCapture() = default;
    FrameCapture(const FrameCapture &) = delete;
    FrameCapture &operator=(const FrameCapture &) = delete;
    ~FrameCapture() { shutdown(); }

    // ------------------------------------------------ render thread
    // Arms a capture into captures_dir\<date-time>. False if one is still
    // being taken or written (take() then gives that as its result).
    bool arm(const std::wstring &captures_dir, double now);
    bool active() const { return active_; }
    // Before a frame is drawn: the readback buffer to copy its picture
    // rectangle (w x h, R10G10B10A2, rows pitch bytes apart) into, or null
    // when this frame is not one to keep. index: 1 .. m - 1 for a frame in
    // between of m.
    ID3D12Resource *want(ID3D12Device *device, Role role, int index, int m, UINT w, UINT h, bool hdr, UINT &pitch);
    // After that frame's draw: submitted (ok), done once fence reaches value.
    void drawn(bool ok, ID3D12Fence *fence, UINT64 value);
    // Every turn of the render loop: a capture that waits too long ends.
    // True while it asks for the picture shown to be drawn again (a still
    // picture: its frame is f01).
    bool tick(double now);
    // The run is broken (why: words): the frames taken so far are written.
    void cut(const std::string &why);
    // The end: a capture under way is dropped, the writer waited for.
    void shutdown();

    // ------------------------------------------------ any thread
    // A finished capture's result, once.
    bool take(Result &out);

private:
    struct Shot {
        std::string name;
        Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
    };
    struct Job {
        std::vector<Shot> shots;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> retired;  // dropped shots kept alive until fence_value
        UINT width = 0, height = 0, pitch = 0;
        bool hdr = false;
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        UINT64 fence_value = 0;
        std::wstring folder;  // without the -2, -3 a taken name gets
        int reals = 0, betweens = 0;
        std::string cut;  // what ended it before kReals
    };
    struct Deferred {
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        UINT64 value = 0;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> buffers;
    };

    void finish(const std::string &why);
    void fail(const std::string &why);
    static Result write(Job &job);
    void reset();
    void reap_deferred();

    // The render thread's.
    bool active_ = false;
    double armed_at_ = 0;
    std::wstring folder_;
    std::vector<Shot> shots_;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> retired_;
    std::optional<Shot> pending_;  // made for the frame being drawn
    bool pending_real_ = false;
    UINT w_ = 0, h_ = 0, pitch_ = 0;
    bool hdr_ = false;
    int reals_ = 0, betweens_ = 0;
    bool still_ = false;  // asked for the picture shown again
    Microsoft::WRL::ComPtr<ID3D12Fence> fence_;
    UINT64 fence_value_ = 0;

    // The writer.
    std::thread writer_;
    std::mutex m_;
    bool writing_ = false;
    std::optional<Result> done_;
    std::vector<Deferred> deferred_;  // readback buffers still in flight after a timeout or cancel
    std::atomic<bool> has_deferred_{false};
};

}  // namespace glasir::native
