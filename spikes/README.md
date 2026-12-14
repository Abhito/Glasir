# Phase 0 spikes: the native renderer's D3D12 spine

Three throw-away programs that answer whether Glasir can drop mpv + ReShade
for a Direct3D 12 presenter of its own ("P"), with DLSS 5 hosted directly
and the existing Direct3D 11 code (fg_interp, fg_nvfx, the driver's VSR)
kept for now as an island ("E11") beside it. Nothing here is part of
Glasir.exe, the add-ons or the zip: `spikes/` is a CMake project of its own
that the root CMakeLists.txt never sees.

Measured 2026-12-12 on the owner's PC: RTX 5070 Ti (driver 621.40), the
3440x1440 165 Hz G-SYNC monitor with Windows HDR on. The PC was in use
(browser video, a Godot game, Wallpaper Engine, NVIDIA Broadcast), so GPU
times carry about a millisecond of noise; the queue benchmark was run
four times and its tails differ from run to run. No capture card was used:
the sources are test patterns and the prototype's clips.

## Build

```
cmake -S spikes -B build/spikes -G "Visual Studio 18 2026" -A x64
cmake --build build/spikes --config Release
```

Since the native engine's DLSS 5 (2026-12-13) spike_ngx needs no NVIDIA SDK:
it uses Glasir's own declarations (`src/native/ngx_abi.h`), its own
parameter block instead of NGX's core, and the engine's relay
(`src/native/ngx_relay.cpp`). The measurements below were made with the
SDK's core and library, as it was on 2026-12-12.

## A. DLSS 5 neural rendering hosted directly (`spike_ngx`)

`spike_ngx.exe [--size WxH] [--frames N] [--engine DIR] [--seq DIR] [--format rgba8|rgb10a2|rgba16f] [--save DIR] [--preset N] [--intensity X]`

Starts NGX's core on its own D3D12 device, loads `nvngx_dlssnr.dll` from
`out\Glasir\engine` (read only; NGX's own files go to
`%TEMP%\glasir_spike_ngx`), creates NGX feature 18 and evaluates it on the
prototype's `pan_1440` clip, timing each evaluate with GPU timestamps.

**Verdict: works.** 300 of 300 evaluates, the output a re-rendered picture
(mean |out - in| 5.9 of 255, 0.1 % of pixels unchanged; looked at), every
shutdown call `Success`, exit code 0.

| picture | evaluate, GPU median (p10-p90) |
|---|---|
| 2560x1440 | 3.83 ms (3.63-4.34); a second run 4.05 |
| 3440x1440 | 5.45 ms (4.99-6.25) |

(In the ReShade pipeline the learnings give ~5.5 / ~9.7 ms for these sizes:
that includes the Feeder's motion estimation and its copies. The spike's
motion vectors are zero.)

The contract, as found in RenoDX-DLSS5 (`dlssnr.hpp`, MIT) and dlss5mgr's
ScreenNative (`lf_network.inl`):

1. `NVSDK_NGX_D3D12_Init` (app id `0x1000000`) for the core, and a
   parameter block from it.
2. `nvngx_dlssnr.dll`'s **own** exports, not the core's:
   `NVSDK_NGX_D3D12_Init_Ext(0x876232C, data path, device, version, nullptr)`,
   then `CreateFeature(list, NVSDK_NGX_Feature_Reserved18, params)` with
   `DLSSNR.Width/Height/InputWidth/.../ScalingRatio/Hint.Render.Preset`, and
   each frame `EvaluateFeature` with `DLSSNR.Color` (RGBA8, shader resource),
   `DLSSNR.Output` (RGBA8, unordered access), `DLSSNR.MVec` (R16G16_FLOAT),
   their subrects, `DLSSNR.Reset`, `Enabled`, `Intensity`.

What stood in the way, and what got past it:

- **Through the core** (`--via-core`): `CreateFeature` answers
  `0xBAD0000B UnableToInitializeFeature`. Driver 621.40's core knows the
  `dlssnr` feature name but never looks for a snippet for it.
- **The DLL's own `Init_Ext` from spike_ngx.exe**: `0xBAD00002
  PlatformError`, at once, whatever the app id, data path or parameters.
  The runtime asks `GetModuleFileNameW` for the module it is called from
  and wants `nvngx.dll`. RenoDX patches the runtime's import of
  `GetModuleFileNameW` to say so; ScreenNative names its executable
  `nvngx.dll`.
- **What works without patching anything**: a small relay DLL whose file
  is named `nvngx.dll` (now `src/native/ngx_relay.cpp`, built into
  `ngxhost\nvngx.dll`, in a folder of its own since NGX's loader also looks
  for its core under that name beside the exe) makes the five calls. The
  same calls from the exe itself fail (`--relay none`).
- **No core at all** (2026-12-13): `Init_Ext` with a null parameter block
  and an owned one for `CreateFeature` / `EvaluateFeature` (a class with
  NGX's parameter interface, `ngx_abi.h`; its virtual functions' order
  checked against NVIDIA's header in a scratch build) works the same.
- **What the runtime takes** (`--format`, 2560x1440, 120 frames, the same
  clip): `DLSSNR.Color` and `DLSSNR.Output` as RGBA8, R10G10B10A2 or
  RGBA16F all evaluate (median 3.63, 3.80 and 4.00 ms; the outputs differ
  from RGBA8's by a mean of 0.78 and 0.51 of 255). The native engine gives
  it its R10G10B10A2 picture as it is for SDR, and an sRGB proxy of HDR10
  (`src/native/dlss5.hlsl`).
- **Presets and intensity** (`--preset`, `--intensity`, 2026-12-13, RTX 5070
  Ti, driver 621.40, 2560x1440, 40 frames of the clip): `CreateFeature`
  takes any `DLSSNR.Hint.Render.Preset` (0-10, 15, 16, 255 tried). Preset 1
  is another model (its first create 1.1 s against 0.2 s; mean |out - in|
  6.40 of 255 against 5.94, the same output from run to run); 2 and up give
  preset 0's output to the byte. `DLSSNR.Intensity` blends: 0 gives the
  input back to the byte, 0.25 / 0.5 / 1 change it by 1.45 / 2.96 / 5.94.
  The native engine offers presets 0 and 1 and the intensity
  (`[dlss5] preset`, `intensity`; dlss5_stage.h).
- **The look's parameters** (`--eval NAME=V`, `--create NAME=V`,
  `--color-size WxH`; 2026-12-13, the same card, driver and clip, 40
  frames, mean |out - stock out| of 255; names from RenoDX-DLSS5's
  `dlssnr.hpp`). Each frame's `EvaluateFeature` takes:
  - `DLSSNR.Style`: 0, 1 and 2 are three looks (1: 9.68, 2: 5.24; RenoDX
    calls them Default, Natural, Cinematic); 3, 4 and 9 give 2's output.
    Set at `CreateFeature` it changes nothing.
  - `DLSSNR.LocalToneStrength` (stock 1): 0 gives 4.13, 0.5 2.30, 2 3.07.
  - `DLSSNR.LocalStructureStrength` (stock 1): 0 gives 2.96, 2 5.15.
  - `DLSSNR.UseAutoMask` = 1: 0.95. `DLSSNR.SkinStructureStrength` acts
    only with the mask on (stock behaves as 1).
  - Nothing at all, to the byte, at create or evaluate, with or without the
    mask, also on a clip with a HUD: `DLSSNR.UICorrection`,
    `DLSSNR.MaskBlendMode`, `DLSSNR.ScalingRatio`, `PerfQualityValue`.
    RenoDX's own `ScalingRatio` callback answers 1 whatever is asked.
  - Preset 1 costs about 1.75 times preset 0's GPU time.
  - A smaller `Color` (evaluate at 2560x1440 3.58 ms, 1716x966 2.03,
    1484x836 1.74, 1280x720 1.51): the runtime has no scaling of its own,
    so the native engine's resolution scale (50-100 %) evaluates a smaller
    copy and adds the model's change back at full size, upsampled guided by
    the full picture (`CSResolve` in `src/native/dlss5.hlsl`).
  The engine's colour strength, UI correction (keeps the source's own
  pixels at sharp edges that stay still: a HUD) and stacked passes (one
  feature per pass) are its own, in that shader and dlss5_stage.cpp, since
  the runtime has none that works.

## B. The D3D12 presenter (`spike_presenter`)

`spike_presenter.exe [--format p010|nv12] [--seconds N] [--fps F] [--load-ms X]`
and `--bench-queues [--load-ms X] [--load-chunks N]`

A borderless window over the whole monitor; flip-model swap chain
(FLIP_DISCARD, 3 buffers, frame latency waitable with
`SetMaximumFrameLatency(1)`, `ALLOW_TEARING`, sync interval 0),
R10G10B10A2 in HDR10 (`RGB_FULL_G2084_NONE_P2020`, HDR10 metadata). A
2560x1440 P010 (BT.2020 PQ) or NV12 (BT.709) source is uploaded from system
memory each frame at 60 fps, converted in HLSL and drawn into the centred
16:9 rectangle (440, 0); the bars are black and cost nothing else.
`tools/presentmon_run.py` runs it under PresentMon (filters by its process
id, waits until the PC's user has been idle 20 s since it takes the screen).

**Verdict: works, and beats the mpv path on latency.** In front for every
second of both runs; NVIDIA's driver (`NvAPI_D3D_GetSleepStatus`) and
PresentMon agree:

| run (8 s each) | present mode | G-SYNC (driver) | present -> screen, median (p10-p90) | on-screen interval |
|---|---|---|---|---|
| P010 -> HDR10 | Hardware Composed: Independent Flip, 418 of 418 | on 7 of 7 s | 1.24 ms (0.36-3.12) | 16.67 ms, sd 1.31 |
| NV12 -> HDR10, plus 4 ms of compute (DLSS 5's size, A) | the same, 419 of 419 | on 7 of 7 s | 4.39 ms (4.27-4.84) | 16.66 ms, sd 0.58 |

Sync interval 0 with tearing allowed throughout, no drops. For
comparison, mpv present -> screen in FRAMEGEN-LEARNINGS.md section 6 is
5.7-6.7 ms with frame generation off; with a DLSS-sized load the presenter
adds ~0.4 ms to the load itself. A first, 2-second run (stopped early, most
likely by the owner) stayed Composed: promotion to independent flip took
longer than that once.

**Two queues on one device vs two devices** (`--bench-queues`): the
presenter's frame (P010 upload + convert into 3440x1440) every 8.33 ms while
9 ms of compute (the stand-in for DLSS 5) runs elsewhere. Submit-to-done of
the presenter's frame, the cleanest of four runs (alone: 0.23 ms):

| load in 16 dispatches, back to back | median | p90 | p99 |
|---|---|---|---|
| same device, compute queue | 1.40 | 2.01 | 4.19 |
| same device, 2nd direct queue | 1.53 | 2.76 | 7.70 |
| same device, presenter queue HIGH priority | 0.82-1.18 | 2.5-2.7 | 12.5-12.9 |
| second device on the same GPU | 0.99 | 2.50 | 10.80 |
| second device, presenter queue HIGH priority | 1.20 | 2.52 | 7.11 |

Paced at 60 Hz (DLSS 5 at 60 fps): medians 0.3-1.0 ms, p99 3.7-9.4 ms.
Run to run the p99s move by several ms in every row (the PC's other work),
so **no arrangement is measurably better**: a second device buys nothing
over a second queue, nor costs anything. With the load as **one** 9 ms
dispatch, the presenter waits ~3.7-4.0 ms at median in every arrangement:
the GPU did not stop a running dispatch for the other queue or device. What
decides the presenter's wait is how long DLSS 5's longest kernel runs, not
where it is submitted. A compute-queue load overlaps the presenter's draw
(its GPU span grows from 0.05 to ~1 ms) without changing its latency.

## C. D3D12 <-> D3D11 interop and VSR's G-SYNC (`spike_interop`)

`spike_interop.exe --bench`, `--vsr-check`, `--vsr-gsync [--presenter d3d12|d3d11]`

Two 2560x1440 R10G10B10A2 textures created on P with
`D3D12_HEAP_FLAG_SHARED`, opened on E11 with `OpenSharedResource1`; one
fence created with `D3D12_FENCE_FLAG_SHARED`, opened with
`OpenSharedFence`. P converts a P010 frame into "in" and signals; E11 waits
on the GPU, copies or draws "in" into "out", signals; P waits on the GPU and
copies "out" into its 3440x1440 target.

**Verdict: works, zero-copy.** 300 frames, two runs:

| frame | wall median | GPU (P's timestamps) |
|---|---|---|
| P alone | 0.19 ms | 0.086 ms |
| through E11 (copy or full-screen draw) | 0.41-0.42 ms | 0.31 ms |
| **round trip overhead** | **+0.22 ms** | **+0.22 ms** |

The last frame's "out" read back on P equals "in" byte for byte.

**VSR's G-SYNC, isolated: confirmed.** P presents over the whole monitor
what E11's video processor makes from a 1920x1080 NV12 source scaled to
2560x1440, NVIDIA's RTX VSR (the stream extension mpv's
`d3d11vpp=scale=nvidia` sets) off, on, off, 4 s each. `--vsr-check` shows
VSR changes the picture (it is engaged). With P presenting, the driver
reported G-SYNC on for P's device in all 11 seconds, before, during and
after VSR; PresentMon: Hardware Composed: Independent Flip, sync interval 0,
tearing allowed, no drops, in all three phases. The E11 device had also
run VSR before the window opened.

The control, E11 presenting itself (mpv's arrangement), never had G-SYNC
(0 of 11 s in three runs), even in a run where neither VSR nor NVIDIA's
extension had been touched before the VSR phase: on this driver a D3D11
device that runs the video processor at all got no G-SYNC here. Which call
starts it was not narrowed down further (each run takes the owner's screen).
VSR's speed is not recorded here (NVIDIA's licence terms, CLAUDE.md).

## What it means for the renderer

- DLSS 5 can be hosted by Glasir itself on a D3D12 device, without
  ReShade, the Feeder or RenoDX, provided the calls come from a module
  named `nvngx.dll`. That is a dependency on how the community runtime
  checks its caller (the official path through the core does not work on
  621.40), and should be treated as fragile: re-check with every new
  `nvngx_dlssnr.dll` and driver.
- P's swap chain gets independent flip and G-SYNC over the whole monitor
  with the picture boxed in the middle, and present -> screen falls from
  5.7-6.7 ms (mpv) to ~1.2 ms plus whatever runs in the frame.
- The D3D11 island costs ~0.2 ms a frame to cross and keeps VSR's G-SYNC
  problem off P's device: VSR on E11 no longer needs mpv's "new output"
  workaround.
- Two queues on one device are enough; a second device is not needed for
  scheduling. The presenter's worst wait is set by DLSS 5's kernel lengths.

Not tested: a capture card, SDR desktop mode, an RTX 30/40 for any of it
(the 4070 SUPER was left alone), 120 Hz output with frame generation, real
DLSS 5 as the load in `--bench-queues` (a compute stand-in was used), the
exit of a process with DLSS 5 and NVIDIA's VSR SDK both running.
