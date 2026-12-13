// SPDX-License-Identifier: MIT
// Where later work plugs into the native engine's frame, without changing
// the presenter around it:
//
//   capture frame -> picture (RGB, the source's size)
//                 -> IEnhancer       (DLSS 5 through NGX: phase 3)
//                 -> IUpscaler       (FSR 1, RCAS, NVIDIA SR...: phase 2)
//                 -> IFrameGenerator (fg_interp, NVIDIA VFG: phase 2)
//                 -> back buffer, overlay, present
//
// In phase 1 every stage is a PassThrough: the presenter converts the
// capture straight into the back buffer's picture rectangle, and asks each
// stage only whether it wants a frame of its own (it never does). A stage
// that does gets the device, the present queue's command list and the
// enhance queue (a compute queue of the same device, for work that may
// overlap the present: spikes/README.md, B), records its work there and
// says which texture holds the result. Textures change hands in
// D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE.
#pragma once
#include <d3d12.h>

namespace glasir::native {

// What a stage sees of the frame it works on.
struct StageFrame {
    ID3D12Device *device = nullptr;
    ID3D12GraphicsCommandList *list = nullptr;  // the present queue's, open
    ID3D12CommandQueue *enhance_queue = nullptr;
    ID3D12Resource *input = nullptr;            // the picture so far (may be null in phase 1)
    UINT width = 0, height = 0;                 // its size
    UINT out_width = 0, out_height = 0;         // the picture's rectangle on the screen
    bool hdr = false;                           // HDR10 (BT.2020 PQ) or SDR (BT.709 gamma)
    UINT64 frame = 0;                           // new frames from the source so far
};

class IStage {
public:
    virtual ~IStage() = default;
    virtual const char *name() const = 0;
    // Whether this stage changes the picture now (false: the frame goes by).
    virtual bool active() const = 0;
    // Records the stage's work for f; returns the texture with the result, or
    // f.input when it did nothing.
    virtual ID3D12Resource *record(const StageFrame &f) = 0;
    // The device or the sizes change: let go of what was made for them.
    virtual void release() {}
};

// DLSS 5 and the like: the source's size in, the same size out.
class IEnhancer : public IStage {};

// Scaling to the picture's rectangle (or to a size of its own, then down).
class IUpscaler : public IStage {};

// Frames in between: asked once per presented frame whether there is one.
class IFrameGenerator : public IStage {
public:
    // How many frames are shown for each of the source's (1: none generated).
    virtual int multiplier() const = 0;
};

// Phase 1's stages: nothing happens to the picture.
class PassThroughEnhancer final : public IEnhancer {
public:
    const char *name() const override { return "none"; }
    bool active() const override { return false; }
    ID3D12Resource *record(const StageFrame &f) override { return f.input; }
};

class PassThroughUpscaler final : public IUpscaler {
public:
    const char *name() const override { return "bilinear"; }  // the picture pass samples bilinearly
    bool active() const override { return false; }
    ID3D12Resource *record(const StageFrame &f) override { return f.input; }
};

class PassThroughFrameGenerator final : public IFrameGenerator {
public:
    const char *name() const override { return "off"; }
    bool active() const override { return false; }
    ID3D12Resource *record(const StageFrame &f) override { return f.input; }
    int multiplier() const override { return 1; }
};

}  // namespace glasir::native
