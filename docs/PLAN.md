# Project plan (v1)

Name: Glasir.
Decisions made 2026-10-31. This file is the reference for what v1 is and is not.

Status (2026-11-01): all eight porting steps below are done; v1 is complete
and not yet released.

Status (2026-12-13): the native engine (below, "Native engine") is the
default; mpv + ReShade stay as the classic engine.

## Goal

Let people play modern consoles (PS5, Switch 2, Xbox Series, ...) through a
capture card on a Windows PC with modern graphics enhancements: DLSS 5,
frame generation, upscaling, HDR, VRR, with as little latency as possible.

Base: MPV-SW-Capture by TyRaS-SW (MIT). New repo, ported piece by piece, with
credit. MPV-SW-Capture stays the owner's daily app until this one replaces it.

## Platform

- Windows 11 only (for now).
- Engine: Glasir's own Direct3D 12 engine (`src/native`, the default since
  2026-12-13: `[engine] backend = native`); mpv + ReShade add-ons as the
  classic engine (`backend = classic`, `--engine classic`), for ArtCNN /
  Anime4K and cards offered through DirectShow only.
- One GPU, the screen's or the one `[display] gpu` names (native engine,
  2026-12-15; `[display] monitor` picks the screen). Second-GPU offload (frame gen / depth on another GPU) is a later add-on.
  *(Frame generation on a second GPU was measured 2026-11-17 and not built:
  docs/FRAMEGEN-LEARNINGS.md, section 8.1.)*
- All GPU vendors: frame generation, VRR pacing, dedup and upscaling must work
  on AMD and Intel too. NVIDIA-only features turn on only when detected:
  - DLSS 5: NVIDIA RTX 30, 40 and 50 series. NVIDIA's nvngx_dlssnr.dll 310.9.16
    runs on them all (310.8 needed an RTX 50; RHI's mirror labels its builds
    by GPU). RTX 20: `[dlss5] enabled = on` tries it. RTX Encore
    (SilyNoMeta/rtx-encore, closed source) was looked at and not needed.
  - RTX Video Super Resolution, in the GPU's video engine (`scaling = vsr`)
    and through NVIDIA's Video Effects SDK (`scaling = nvidia`, an opt-in
    download, 2026-11-19).
  - NVIDIA Video Frame Generation in place of our own generator: RTX 40 and
    50 series, an opt-in download (done 2026-11-17, `Method=vfg`; not yet
    tried with a card or full screen with VRR). Our own stays the default and
    the fall-back everywhere. *(2026-11-19: `nvidia_quality = auto`: the
    add-on picks the model, the largest that keeps up, and picks again as
    the load changes - NVIDIA's filter has no such setting. Tried with a
    test pattern, not yet with a card.)*
- Capture cards: best effort, no guarantees. Goal: any card MPV-SW-Capture
  works with. Our Media Foundation capture (dedup, frame gen) first, with
  mpv's DirectShow input as a fallback; the app says which features the
  fallback loses.

## v1 features

Keep / build:

- Capture: card, resolution and fps picker.
- Audio: low-latency WASAPI (z-er's msc_audio, built from source), volume,
  mute, audio boost, audio delay (lip-sync with DLSS 5 / frame gen latency),
  volume sidebar inside the new menu.
- SDR and HDR from one launcher (switch in the menu / per-console presets;
  restarts the pipeline). Auto-detecting HDR from the picture is a later experiment.
  *(done 2026-11-14: `video.mode = auto`, the default; src/capture/signal_kind.h.
  Tested with one console and the Live Gamer Ultra 2.1 in both directions,
  on one dark scene; other consoles, cards and bright scenes are not.
  2026-11-17: a 10-bit capture is switched while playing, over mpv's IPC
  (the colour tags and target-colorspace-hint), without starting mpv again;
  with Picture = HDR on NVIDIA RTX an SDR signal goes through RTX Video HDR
  (`video.rtx_hdr`). Tested with a test pattern, not yet with a console.)*
- Dedup, frame generation x2 with VRR hold pacing, low-latency "send repeats"
  switch (frame gen off). *(x3 and x4 added 2026-11-17 as a choice: provided
  as is, not recommended, never the default)*
- DLSS 5 with neural rendering on/off.
- Upscaling: mpv's built-in scaling + FSR1 (any GPU); RTX VSR on NVIDIA.
  DLSS / FSR upscaling later, enabled by compatibility. *(done: [video]
  scaling = mpv | fsr | vsr, glasir_scaling.lua + Glasir's own FSR 1 port;
  launcher and menu)* *(done: Intel VSR (d3d11vpp scaling-mode=intel), and
  cnn (ArtCNN C4F16 + FSR 1) and anime4k (Anime4K v4 mode A), vendored MIT
  shaders. Temporal upscalers (DLSS SR, FSR 2/3, XeSS) are left out: a
  capture has no camera jitter, depth or engine motion vectors, so they
  would add ghosting and no detail)* *(2026-11-19: "Scale to", `[video]
  scale_to`: the scaler's output is a size of its own, 1440p, 4K or 8K
  (5K until 2026-11-20) whatever the screen's, and mpv's scaler goes from there to the window:
  down from a larger one (supersampling). In mpv, before DLSS 5 and frame
  generation, which still work at the window's size: a picture larger than
  the window after them would need a renderer of our own. Tested with a
  test pattern and three game frames, SDR and HDR; not yet with a card)*
  *(2026-11-19: `scaling = nvidia`, "NVIDIA Super Resolution": NVIDIA's
  Video Super Resolution through its Video Effects SDK, run by the frame
  generation add-on on mpv's frame before DLSS 5 (src/framegen/README.md).
  What the driver's VSR does not give: a quality of our own choosing
  (`scaling_quality`), the models for clean pictures, and G-SYNC. The same
  download as NVIDIA Video Frame Generation. Tested with a test pattern,
  SDR and HDR; not yet with a card. "Scale to" works with it: the effect
  makes that size and a pass of the add-on's takes it to the window)*
  *(2026-11-20, measured on the owner's card with a 1440p and a 4K HDR
  capture of one scene: scaling a picture up and back down adds no detail
  the capture does not have, so "Scale to" is under a Supersample switch,
  off by default; a 4K capture scaled down does show more, once the scaling
  down is sharp, so mpv's `dscale` is Lanczos now and the add-on's own pass
  Catmull-Rom; and `[video] sharpen = off | low | medium | high`, FSR 1's
  RCAS alone on mpv's output (glasir_rcas.glsl), for a sharper picture at
  any size. DLSS as an upscaler stays out: the DLSS 5 feeder already runs
  it at 100 % with no jitter to gain from)*
- NVIDIA Reflex's low latency mode on NVIDIA GPUs *(2026-11-19: `[video]
  low_latency = off | on | boost`, off by default; the frame generation
  add-on asks the driver, through its own nvapi64.dll. Measured with a test
  pattern in a window, src/framegen/README.md: a clear gain with frame
  generation while the GPU has time to spare, none with DLSS 5 on. Not yet
  tried with a card, full screen, 30 fps, 3x and 4x, or NVIDIA Video Frame
  Generation)*
- Screenshots; window / full-screen controls (the menu switches at once:
  full screen (mpv's own, f / double-click), borderless, window).
  Borderless covers the whole screen, black bars included, unless
  `window.skip_black_bars` (off by default: a boxed window loses independent
  flip where Windows gives it no overlay plane, see FRAMEGEN-LEARNINGS.md).
- Our own update check with one-click self-update (GitHub releases).
- Hidden "save bug report" (the F9 frame-gen captures + capture viewer).

UI:

- A separate launcher window (normal Windows app, not touched by ReShade) for
  card, preset, SDR/HDR and feature choices.
- A small in-game menu drawn by our add-on AFTER DLSS 5 and frame generation,
  on every presented frame, so it stays responsive (the old mpv OSD menu goes
  through DLSS 5 and frame gen and lags).
- One settings file; the app writes ReShade.ini / mpv.conf / input.conf /
  dlss5-feed.cfg from it.
- English only for v1, with all UI text in one place for later translations.

Dropped: CRT / retro shaders, shapes, bezels, NSO crops, rotation, mirror,
old FSR1/NVScaler shader presets of MSC, TyRaS's version check, recording
(users record the window with OBS), FFplay audio mode, LumeniteFX (its Kernel
gave DLSS5_Feed its motion vectors up to 0.1.3; DLSS5-Feeder 2.0 makes its own) and its extras
beyond what DLSS5_Feed needs.

## Native engine

Phase 0 (three spikes, measured 2026-12-12, docs/NATIVE-PHASE0.md: DLSS 5
hosted directly through a relay named `nvngx.dll`, a D3D12 presenter with
independent flip and G-SYNC over the whole monitor, a zero-copy D3D11
island for the driver's VSR and NVIDIA's SDK); built in phases 1-3 and made
the default 2026-12-13 (`src/native/native.h` describes it).

- What it does: the capture's frames come through the same capture thread
  and FrameSlot; a Direct3D 12 presenter draws them into their rectangle
  with black bars of its own (the window keeps the whole monitor, so no
  `skip_black_bars`), a render thread runs the stages (scaling: Lanczos,
  FSR 1, RCAS, Supersample; NVIDIA's VSR / SR and RTX Video HDR on the D3D11
  island, G-SYNC kept; DLSS 5 through Glasir's own NGX calls; fg_interp or
  NVIDIA Video Frame Generation; NVIDIA Reflex), and the menu (tabs: Quick,
  DLSS 5 with its tuning, Frame gen & scaling, Display & sound), toasts,
  HUD and screenshots are its own. An IPC server on Glasir's pipe answers
  enough of mpv's protocol for the tools (`tools/native_smoke.py`).
- What it needs: DLSS 5's runtime only (`nvngx_dlssnr.dll`,
  `nvngx_dlss.dll`: setup's `dlss5-runtime`, offered on the first start on
  an RTX 30, 40 or 50); no mpv, ReShade, DLSS5-Feeder or RenoDX.
- Classic only: ArtCNN and Anime4K (FSR 1 in the native engine), and cards
  offered through DirectShow only (played by the classic engine when mpv is
  there, else Glasir says how to switch).

## Third-party components

Nothing third-party that is restricted goes into the repo or our release zip.
Glasir's setup (in Glasir.exe) fetches on the user's PC, each in the version
that Glasir was tested with (`src/app/components.json`, since 2026-11-14;
before, the newest of each). The native engine needs only DLSS 5's runtime
(nvngx_dlssnr.dll and nvngx_dlss.dll); the rest is the classic engine's:

| Component | Source |
|---|---|
| mpv (GPLv3 build) | zhongfly/mpv-winbuild releases |
| ReShade (add-on build) | reshade.me |
| DLSS5-Feeder (MIT) | jlrouzies-fr/DLSS5-Feeder releases |
| RenoDX-DLSS5, nvngx_dlssnr.dll | RankFTW/rhi-repo releases (RHI's mirror) |
| nvngx_dlss.dll | NVIDIA/DLSS releases |
| NVIDIA Video Frame Generation and Video Super Resolution (one package; only on request, after NVIDIA's licences are accepted) | pypi.nvidia.com/nvidia-vfx |

Shipped with notices: our code, MSC scripts we keep (MIT, TyRaS-SW),
msc_audio (MIT, z-er), FSR1 / NIS / Adaptive Sharpen / KrigBilateral (LGPL,
own file) shaders, ReShade API headers (BSD-3), ReShade.fxh (CC0).

## Licences

- MIT for the project (`LICENSE`, `LICENSES/MIT.txt`), copyright Abhito.
- MPL-2.0 for the frame-generation files (`LICENSES/MPL-2.0.txt`): flow.hlsl,
  blend.hlsl, fg_interp.h, msc_framegen.cpp (incl. VRR hold pacing), eval tools.
  The shared link header (msc_framegen_link.h) is MIT. No Exhibit B.
- Every source file starts with an `SPDX-License-Identifier:` line.
- Contributors sign off commits (DCO).

## Repo and builds

- In: source, build scripts, eval tools, docs (README + docs/ or wiki).
- Out: game captures (copyrighted; eval points at a local folder), downloaded
  binaries.
- Local git -> private GitHub repo once named -> public later.
- Builds on the owner's PC first, GitHub Actions later. Real-card testing is
  only possible on the owner's PC.

## Porting order

Each step tested against the real capture card before the next:

1. Repo skeleton, build scripts, licences/notices. *(done)*
2. Capture (msc_hdr_capture: MF NV12/P010, dedup) + mpv launch, SDR and HDR,
   DirectShow fallback. *(done: Glasir.exe replaces the two .bat launchers;
   also YUY2/UYVY cards, automatic card and mode choice, glasir.ini)*
3. Audio (msc_audio from z-er's source) + boost + delay. *(done: glasir_audio.dll,
   based on z-er's public source; finds the card's audio input by itself)*
4. Frame generation add-on + VRR hold + send-repeats. *(done: src/framegen, MPL-2.0;
   same shaders and scores as the prototype; VRR measurement tools not ported yet)*
5. DLSS 5 (Feeder + RenoDX-DLSS5) wiring. *(done: download, [dlss5]
   auto/on/off with RTX 30/40/50 detection; nvngx_dlss.dll from NVIDIA's own SDK works)*
6. Installer (component downloads) + settings file. *(done: Glasir.exe is its own
   installer: release zip, first start asks and downloads mpv, ReShade and DLSS 5
   (`--setup` to update); volume, boost and delay changed while playing are kept
   in glasir.ini. mpv's options go on its command line from glasir.ini; mpv.conf
   and input.conf are Glasir's own files. F6/F8 stay session toggles; DLSS 5
   tuning in the ReShade overlay stays in ReShade.ini, starting from its
   authors' defaults)*
7. Launcher + in-game menu (after-effects overlay prototype first). *(done: the menu
   (src/overlay, Dear ImGui) is drawn by the frame generation add-on on every
   presented frame, after DLSS 5 and frame generation, and built again for each;
   it saves to glasir.ini, switches SDR/HDR by restarting the picture (mpv exit
   code 42; since 2026-11-17 only where the card has to be opened in another
   mode, else while playing). The launcher is Glasir.exe's own window (Dear ImGui on D3D11),
   [launcher] show / Shift / --play. The key-press OSD texts (volume,
   boost, F8...) go through mpv's OSD, so through DLSS 5 and frame generation;
   they could move into the overlay)* *(done: toasts drawn by the overlay;
   input.conf uses no-osd, everything else sends script-message glasir-toast)*
8. Update check / self-update, bug-report capture, docs. *(done: update
   check in the launcher + `--update`, self-update from the release zip with
   SHA-256 and rollback; F9 / launcher / `--bug-report` save a zip with logs,
   settings, system and JPEG pictures of the F9 frames (the frames stay in
   Captures); README sections + docs/TROUBLESHOOTING.md)*
