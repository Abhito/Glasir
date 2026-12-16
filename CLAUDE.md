# Glasir - notes for coding agents

- What and why: see `docs/PLAN.md` (v1 scope, components, licences, porting
  order). Read it before adding features.
- Ported (v1 complete, not yet released) from the owner's working prototype in
  `C:\Users\Abhinav\Documents\dlss5\mpv_video\MPV-SW-Capture` (MSC +
  frame gen + capture + DLSS 5). That folder is the owner's daily app: read
  from it, never modify it.
- Build and test: `build.cmd` (CMake presets, VS 2026; `build.cmd vs2022`).
  Output: `out\Glasir`. `out\Glasir\Glasir.exe --setup --no-dialogs` downloads
  what the engine in glasir.ini needs into `out\Glasir\engine`: for the
  native engine (the default) DLSS 5's runtime alone (`dlss5-runtime`:
  nvngx_dlssnr.dll, nvngx_dlss.dll, on an RTX 30/40/50); the classic tools
  need `--components mpv,reshade,dlss5`.
  `build.cmd package` also makes the release zip in `out\`.
  Only the owner's PC has a capture card; say what was and wasn't tested
  with real hardware.
- Two engines (`[engine] backend = native | classic`, `--engine`; launcher:
  "Engine" on its System page). native, the default since 2026-12-13, is
  `src/native` (native.h describes it; its phase 0 findings are in
  docs/NATIVE-PHASE0.md): Glasir's own Direct3D 12 presenter, DLSS 5 hosted
  directly (its tuning in the menu's DLSS 5 tab, `[dlss5]`), fg_interp or
  NVIDIA VFG, scaling, NVIDIA's VSR / SR and RTX Video HDR on a D3D11 island
  (G-SYNC kept), a tabbed menu, the whole monitor with independent flip (no
  skip_black_bars), no mpv or ReShade. classic is mpv + ReShade's add-ons:
  ArtCNN / Anime4K, and DirectShow-only cards (a native start falls back to
  classic for one when mpv is there). Most notes below on mpv, ReShade, the
  add-on, ReShade.ini and `script-message` are the classic engine's; the
  native engine answers many of the same `script-message`s over its own IPC
  server (src/native/ipc_server.h, engine.cpp).
  First start: classic asks for mpv and ReShade; native offers DLSS 5's
  runtime once (`[setup] dlss5_declined` in engine\components.ini when
  turned down; the launcher's Download DLSS 5 stays).
- End-to-end without a card, native engine: `python tools/native_smoke.py
  [check ...]` (ffmpeg test patterns -> `Glasir.exe --engine native
  --input-raw -`, driven and checked over IPC and PrintWindow; the checks
  are listed in its docstring: play, hdr, switch, overlay, colours, seam,
  order, scaling, framegen, fg_overlay, heap, dlss5..., menu_look, reflex,
  vsr, rtx, nvsr, vfg, nvidia_dlss5; all of them take a few minutes, each
  opens a 1280x720 window for seconds). Its NVIDIA checks' output stays in
  chat (NVIDIA's licences, below).
- End-to-end without a card, classic engine (the tools below pass
  `--engine classic`): `python tools/smoke_raw.py [--format p010 --hdr]`
  (ffmpeg test pattern -> `Glasir.exe --input-raw -` -> mpv, checked over
  IPC). Scaling modes: `python tools/scaling_check.py [--format p010 --hdr]
  [--window 2560x1440 --size 1920x1080]` (switches each mode, checks the
  shaders / VSR filter, prints mpv's GPU time per pass). Screenshots (`s`,
  src/overlay/screenshot.h): `python tools/screenshot_check.py [--hdr]`
  (removes its files from `out\Glasir\Screenshots`, the owner's folder);
  the HDR tone mapping on game frames: `shot_convert.exe
  Captures\<when>\f01.png OUT` (build\vs\src\overlay\Release), compare with
  libplacebo. With the card, in a small window: `python tools/probe.py [--set ...]`;
  `--grab N` saves N decoded frames (HDR tone-mapped) to `%TEMP%\glasir_grabs\`
  so you can look at them (downscale before viewing: 2560x1440 PNGs).
  Both open a window for a few seconds. Glasir allows one instance; its IPC
  pipe is `\\.\pipe\glasir`.
- Frame generation: read docs/FRAMEGEN-LEARNINGS.md first (what was tried,
  dead ends, how to judge changes: across all captures, never one).
- 3x and 4x frame generation (`Multiplier`, glasir.ini `[framegen]
  multiplier`, "Rate" in the launcher and the menu) are provided as is, not
  recommended and never the default: say so wherever the docs describe them
  (README, glasir.ini's comments, src/framegen/README.md). Not in the "Rate"
  tooltips: the owner had it taken out of them (11-17).
  `fg_eval --multiplier 3|4` scores them on clips made with `STEPS=3|4
  make_sequences.sh` (FG_SEQ, FG_SRC: folders outside the repo).
- Frame generation (`src/framegen`, MPL-2.0, design in its README.md): after a
  change to the shaders or `fg_interp.h`, compare `fg_eval.exe` scores before
  and after (clips/captures stay outside the repo: in
  `C:\Users\Abhinav\Documents\dlss5\glasir-data\`, `eval-seq` and
  `framegen-captures`, copies of the prototype's, and
  `framegen-captures-games`). `framegen-captures` is all one game, the one
  the generator was tuned on; `framegen-captures-games` (38 captures, GTA 6
  and four others, its README.md has the baseline) is games it was not
  tuned for: judge every change on both, and say what it does on each (the
  owner's wish, 2026-12-15).
  The prototype's captures are 3440 wide with the picture at x = 440-3000:
  `--picture 440 0 3000 1440` scores what the add-on draws there
  (`PictureOnly`). `fg_eval`'s defaults are the add-on's (edge rules, HUD
  hold); `--set edge_cost -1 --set edge_explains 1 --set hud_detail 0` is
  without them.
  WarpPS is so large that code added to it costs time even when never run
  (1.4 ms a frame once): put new work in a pass of its own, and time
  `fg_eval --profile` against the build before with the new thing off, the
  builds in turn. `eval\hud_score.py` scores a HUD over moving scenery. A
  few frames differ between two runs of the same build (the layer passes):
  run twice before calling a frame changed.
  Its switches (`PictureOnly`, `EdgeRules`, `StillHud`: on by default;
  `HistorySearch`: a test, off) are in ReShade.ini only while one differs
  from its default (`switch_setting`), so a default can still be changed
  later: never write them at start as the other keys are.
  They are also checkboxes on ReShade's Add-ons page
  (`reshade_ui.cpp`, README.md there). To drive ReShade's overlay in a test
  without focus: post Home to mpv's window, then arrow keys, Enter (into an
  add-on's box), Space, Esc; Tab also opens Glasir's menu. Its mouse follows
  the real cursor whatever is posted. It opens on the page it was closed on:
  `Selected=0x1BEC192E` in ReShade.ini's `[OVERLAY] Docking` is Add-ons.
  `GLASIR_FRAMEGEN_CAPTURE_AFTER=<s>` makes the add-on save frames to
  `out\Glasir\Captures` (16-bit PQ for HDR: tone-map before viewing).
- "Scale to" (`[video] scale_to`: screen, or a height in lines; in the
  launcher and the menu a "Supersample" switch, off = screen, with "Scale
  to" 1440p / 4K / 8K under it while on: the owner wanted it easy to turn
  off, 2026-11-20): glasir_scaling.lua scales to that size and mpv's own scaler goes
  from there to the window (down from a larger one: supersampling). mpv's
  shaders can only size their output by the window (`OUTPUT`), so for a
  target the script writes a copy of each with the numbers in its `//!` lines
  (`engine\portable_config\shaders\sized_<w>x<h>_<name>`, removed at the next
  start; mpv keeps a shader by its path, so the size is in the name). The
  vendored shaders stay unmodified. It happens in mpv: DLSS 5 and frame
  generation still work at the window's size. Test with
  `python tools/scaling_check.py --target 2160 --size 1920x1080 --window
  2560x1440 [--format p010 --hdr]`.
- "Sharpen" (`[video] sharpen = off | low | medium | high`, off by default;
  launcher and menu): FSR 1's RCAS alone on mpv's output
  (`shaders\glasir_rcas.glsl`, the `OUTPUT` hook), put in mpv's list by
  glasir_scaling.lua with its strength (`glsl-shader-opts`
  `glasir_sharpen`, in stops under RCAS's most; `script-message
  glasir-sharpen <0-3>`). It runs before DLSS 5, which keeps most of it;
  with `scaling = nvidia` it sharpens the small picture before NVIDIA's
  model. mpv scales down with Lanczos (`dscale` in mpv.conf): its default,
  Hermite, made a 4K capture softer than a 1440p one. Both were measured
  on the card on 2026-11-20 (a capture larger than the screen is the only
  way to more real detail; up and back down adds none);
  `tools/scaling_check.py` checks both at the end of every run.
- NVIDIA Reflex (`[video] low_latency = off | on | boost`, off by default;
  `LowLatency` in the add-on, `src/common/nv_low_latency.h`, its section in
  src/framegen/README.md with what was measured): the calls are found in the
  driver's own nvapi64.dll at run time, never linked or shipped; the header's
  structures were checked against NVIDIA's nvapi.h with static_asserts in a
  scratch build (do that again when one is added). `GLASIR_LATENCY_LOG=1`
  logs the driver's timings with the mode off too. Compare runs only in one
  VRR state (it follows the window's focus), in turn, more than one pair,
  with a steady source (`raw_pace`) and PresentMon; the tools' `--set
  video.low_latency=on` switches it.
- G-SYNC and NVIDIA's super resolution (found 2026-11-19, "G-SYNC and RTX
  Video Super Resolution" in src/framegen/README.md): the driver runs no
  G-SYNC on a Direct3D device RTX VSR runs on, nor after, until mpv has a
  new device. Leaving VSR, glasir_scaling.lua makes mpv's output anew (a
  change of `d3d11-warp`; only where the add-on has seen G-SYNC run:
  `GsyncSeen` in ReShade.ini, `user-data/glasir/gsync` in mpv). Anything
  that makes mpv's output anew gives mpv a new window (backdrop.cpp finds
  it) and takes the foreground away unless mpv's process gave itself leave
  first (`keep_foreground` in the add-on); ReShade then loads the other
  add-ons anew while ours stays loaded, and everything of ours made on the
  device must be let go with the swap chain (`on_destroy_swapchain`: by
  `destroy_device` the add-on no longer knows the device as mpv's).
  To see whether G-SYNC runs: the menu's second line, "G-SYNC on/off for mpv's
  window" in ReShade.log, or PresentMon (sync interval 0 and tearing
  allowed). It needs mpv's window in front and covering the screen, so the
  test takes the owner's screen for half a minute: keep such runs few, and
  look at what was in front before believing a result.
- NVIDIA Super Resolution (`[video] scaling = nvidia`, `scaling_quality`;
  `SrQuality` and `Upscale` in the add-on, `src/framegen/fg_sr.h`, its
  section in src/framegen/README.md): NVIDIA's Video Super Resolution from
  the Video Effects SDK, run by the add-on at mpv's present on a picture mpv
  draws unscaled (`video-unscaled`, `user-data/glasir/sr`); FSR 1 until the
  add-on says `glasir-sr ready`, and where it cannot run. Its two DLLs come
  with NVIDIA Video Frame Generation's download (below; the same rules: on a
  copy of the app folder, never in the repo or the zip) and
  `fg_nvfx.h` is what the two share: after a change there, check both
  (`fg_eval --methods repeat,vfg` gives the scores it gave before;
  `eval\sr_eval.py --exe sr_eval.exe` gives the SDK's own bytes). Test with
  `python tools/scaling_check.py --nvidia [--target 2160] [--format p010
  --hdr]`. "Scale to" with it: the effect makes that size and
  `fg_resample.h` (`resample.hlsl`) takes it to the window; `sr_eval
  --resample WxH` runs that pass alone, to check against the same sums in
  numpy after a change. NVIDIA's licence covers it as it does frame
  generation: no scores or timings of it anywhere but in chat with the
  owner. It shares NVIDIA's NGX with DLSS 5, and 0.4.0 crashed mpv at exit
  where both had run (NGX releases DLSS 5's Direct3D 12 device once too
  often when the SDK started NGX first): `KeptDevices` in the add-on holds
  two references on such devices, never given back. After a change near
  either, run with both on and look at mpv's end: "mpv exited (code 0)" in
  logs\glasir.log (the tools fail on anything else) and no new `[crash]`
  in `engine\RenoDX-DLSS5-crash.log`. A crash at exit shows nowhere else:
  the picture is already closed and Glasir's own exit code is 0.
- NVIDIA Video Frame Generation (`Method=vfg`, `src/framegen/fg_vfg.h`, its
  section in src/framegen/README.md): an opt-in generator on RTX 40/50,
  glasir.ini `[framegen] method = nvidia`, `nvidia_quality`. Its DLLs are
  NVIDIA's and never go into the repo or the zip: setup downloads them to
  `engine\nvidia-vfg` only after NVIDIA's licences are accepted (the
  launcher's dialog, or `--setup --components vfg --no-dialogs
  --accept-nvidia-licence`, on a copy of the app folder).
  `GLASIR_VFG_RUNTIME=<folder>` uses DLLs from elsewhere. Test with
  `fg_eval --methods repeat,vfg` (must give `eval\vfg_eval.py`'s scores) and
  `tools/smoke_raw.py` on a copy whose ReShade.ini says `Method=vfg`
  (`--window 2560x1440` for a larger window); `GLASIR_VFG_PROFILE=1` logs
  the calling thread's time per frame. `nvidia_quality = auto`
  (`VfgQuality=auto`, `fg_vfg_auto.h`, its part of src/framegen/README.md)
  is the add-on's own choice of model by load, NVIDIA's filter having none:
  its rules are tested in `tests/test_vfg_auto.cpp` with made-up costs, and
  in the app with a source whose rate of new frames changes (ReShade.log:
  "VfgQuality=auto: ... now"). Its log lines give reasons in words, never
  timings. NVIDIA's licence (Software License
  Agreement 8.9) forbids giving benchmark, comparison or performance results
  of its software to others: never put this method's scores or timings in
  the repo, commit messages, issues, pull requests or logs users send in.
  Tell the owner in chat only.
- Glasir.exe opens its launcher window unless `--no-dialogs`, `--play` or
  `--input-raw` is given; the tools pass `--no-dialogs`. The in-game menu
  (Tab) logs "Glasir menu: ..." to `engine\ReShade.log`, with how many frames
  it was drawn on when closed. To look at a window without bringing it to the
  front (the owner may be using the PC), capture it with `PrintWindow`
  (flag 3) rather than copying the screen; sending keys needs the window in
  front, so check `GetForegroundWindow()` first.
  The launcher can be driven without focus by posting WM_KEYDOWN/WM_KEYUP
  (ImGui keyboard navigation: arrows, Space); posted mouse clicks are not
  reliable, as Windows sends WM_MOUSELEAVE when the real cursor is elsewhere.
  Find a window to post to by its class and its title (the launcher:
  `GlasirLauncher`; setup's dialogs: `#32770` titled "Glasir setup"): other
  programs keep hidden windows of the plain dialog class, and a search by
  class alone finds theirs. A dialog left open is on the owner's screen and
  may get clicked: close it (WM_COMMAND with IDCANCEL) as soon as it is seen.
- The look of the launcher and the menu (`src/common/ui_style.h`,
  `ui_widgets.h`: cards, switches, rows of choices, sliders, "More
  options"; redesigned 2026-11-17 because the owner found them dated and
  cluttered). Keep them short: what is changed for a session is in sight
  (card, mode, SDR/HDR, DLSS 5, frame generation, volume), what is set once
  goes on the launcher's other pages and behind named groups in the
  menu's cards (the picture's "Sharpness and scaling" and "Display", the
  sound's "More"). The launcher (redesigned 2026-12-15) is a fixed-size
  window, 780 x 540 at 96 DPI: a rail with four pages (Play: the card,
  DLSS 5, frame generation; Graphics; Display & Sound; System) and what the
  PC has, the page (scrolled only where it is longer), and a bar along the
  bottom with what Play will run and Play (Enter plays, unless the
  keyboard's ring is on an item). An explanation goes into a tooltip
  (`ui::tooltip`, also shown for the keyboard's item), and a note stays on
  screen only where it says something to do - or that the setting above it
  does nothing as things are ("Not used now: ...": the owner could not tell
  what was active, 2026-11-20). The menu's two top lines say what happens
  to the picture: its way to the screen in order (sizes, what scales it,
  Sharpen), then SDR or HDR, the rate and G-SYNC. A new setting gets one of
  the controls there, not a row of radio buttons or a paragraph, and a
  place in those lines if it changes the picture. Before posting
  Space or Enter in a test, capture the window and look where the keyboard's
  ring is: on the launcher's Play it starts playing from the card. The menu
  and the launcher save what is switched to out\Glasir\glasir.ini, which
  is the owner's: copy it just before such a test and put that copy back
  right after, never an older one (the owner may have changed settings
  since: an older copy undid three of them on 2026-11-20).
- mpv's window (`src/app/backdrop.cpp`, Glasir's own thread): borderless
  full screen covers the whole monitor, black bars included, by default.
  `[window] skip_black_bars = 1` (launcher: "Skip the black bars") sizes
  mpv's top-level window to the picture with a black window of Glasir's
  behind it. A window smaller than the monitor (that, or a child window,
  `--wid`) keeps independent flip only while Windows gives it an overlay
  plane (MPO); on the owner's PC that stopped after a reboot (11-01, cause
  not found), it was composed and frame gen fell to ~100 of 120 fps, so it
  is off by default. The menu's "Show as" posts `script-message
  glasir-window borderless|windowed`; Glasir sets mpv's `border` over IPC and
  places the window (test it over IPC the same way). Its third choice, "Full
  screen", is mpv's own `fullscreen` (`f`, double-click; `window.mode =
  fullscreen`); leaving it, `glasir_window.lua` posts `glasir-window again`
  and Glasir puts the borderless window back (the picture's size with
  skip_black_bars). Neither is exclusive full screen (`d3d11-exclusive-fs`
  is off). Check presentation
  changes with PresentMon (`glasir-data\presentmon`, beside the repo's
  folder: `C:\Users\Abhinav\Documents\dlss5\glasir-data\presentmon`).
- Downloaded programs are pinned (`src/app/components.h`): setup installs
  the versions in `src/app/components.json`, built into Glasir.exe, each
  checked against its SHA-256. A pinned download
  that is gone (HTTP 404; zhongfly keeps mpv builds about a month) falls
  back to the newest. `--setup --newest` takes the newest of everything;
  `python tools/pin_components.py --engine DIR` writes components.json from
  that folder's components.ini. `GLASIR_COMPONENTS=<file>` uses another
  components.json without building. Test setup on a copy of the app folder
  (e.g. `cmake --install build\vs --config Release --prefix build\x\Glasir`),
  not on out\Glasir. Judge a new DLSS 5 part by RenoDX's last
  `NR-VERDICT` in engine\ReShade.log (`state=ENGAGED`, its eval ratio), the
  Feeder's `effects:` and `600 frames` lines in dlss5-feed.log and frame
  generation's `real + generated fps` lines, on the card and with
  `tools/screenshot_check.py --dlss5` (SDR and `--hdr`). Run each test twice:
  ReShade compiles a changed shader once per picture size and SDR/HDR
  (DLSS5-Feeder 2.0 with its built-in motion vectors: ~17 s, twice, and the first one
  stops the picture), so a
  first short run can end before DLSS 5 engages.
- SDR or HDR (`video.mode = auto`, the default; `src/capture/signal_kind.h`):
  told from the 10-bit capture's top luma and chroma. `GLASIR_SIGNAL_LOG=1`
  logs what it measures every 2 s ("signal:" lines in glasir.log). Its
  limits come from measured signals (the header lists them): change them
  only with new measurements from a real console in both modes. The tools
  pass `video.mode` themselves (and `video.rtx_hdr=0` with `--hdr`: their
  test pattern looks like SDR).
- A 10-bit capture is switched between SDR and HDR while playing, never by
  starting mpv again (`picture_commands` in `src/app/mpv_launch.cpp`, the
  loop in `main.cpp`'s `run`): the labelled tag filter `@glasir-colour` is
  replaced, `script-message glasir-signal hdr|sdr|rtx` tells
  `glasir_scaling.lua` (its filters depend on the tags), and
  `target-colorspace-hint yes|no` switches mpv's swap chain. Never set
  `d3d11-output-csp` while playing: mpv builds its output again, ReShade and
  all (about 9 s). The menu's Picture sends `script-message glasir-picture
  auto|sdr|hdr`; only an 8-bit capture (`GLASIR_PICTURE_LIVE=0`) still quits
  mpv with code 42 to have the card opened in another mode. `video.rtx_hdr`
  ("RTX HDR for SDR", NVIDIA RTX, Picture = HDR; off by default, because
  Picture = HDR is the way out when Automatic misreads): the signal is watched
  there too and SDR goes through mpv's `d3d11vpp=nvidia-true-hdr`, in the
  same filter as VSR when both run; off, everything is HDR whatever the
  picture looks like. Test with `python tools/picture_check.py [--mode hdr]
  [--no-rtx-hdr] [--menu]` (a P010 pattern that looks like SDR, then HDR,
  then SDR; about half a minute in a window), with DLSS 5 on too
  (`--set dlss5.enabled=on --each 25`).
- Updates and bug reports (`src/app/update.cpp`, `bug_report.cpp`): the repo
  is public and releases are real (v0.1.0 first); publishing one is the
  owner's call, and so is its version number. GitHub Actions (since
  2026-12-16, README's "Making a release"): `build.yml` builds and
  unit-tests every pull request and push to main (no GPU there); a tag
  `vX.Y.Z` on main makes a draft release (`release.yml`), never a
  published one; `pins.yml` checks `components.json`'s downloads every
  Monday (`tools/check_pins.py`). Test with `GLASIR_UPDATE_TEST_RELEASE=<release.json>` (GitHub's
  answer from a file), `GLASIR_UPDATE_REPO=owner/name`,
  `Glasir.exe --update-from out\Glasir-x.y.z.zip`, or an older-version build
  running `--update` against GitHub, always on a copy of the app folder
  (never on out\Glasir while the owner uses it). F9 can be posted to mpv's
  window (class `mpv`) without focus; reports go to `Bug reports\`. The zip
  holds JPEG pictures of the F9 frames (`src/app/frame_preview.h`, under
  GitHub's 25 MB for an attachment); the frames themselves stay in
  `Captures\`. The native engine saves them itself
  (`src/native/frame_capture.h`: readback buffers only while armed, PNGs
  written off the render thread); test with `python tools/native_smoke.py
  bug_report`.
- Do not build in a folder under `%TEMP%`: MSBuild does not track headers
  there, so a changed `glasir_version.h` is not recompiled (the exe keeps the
  old version). Use a worktree elsewhere, e.g. next to the repo.
- `main` has a ruleset (no force pushes or deletion; others need a pull
  request); the repository admin bypasses it.
- Driving mpv in tests: mpv ignores key messages posted from another
  process (ReShade's input does see them: F9, Tab); use IPC `keypress KEY` to
  run mpv's own bindings. To see the picture with the overlay (toasts, menu),
  capture mpv's window with `PrintWindow` flag 3 (it may be covered); never
  copy the screen, which shows whatever the owner has open.
- Git Bash heredocs collapse `\\` to `\` (e.g. `\\.\pipe\...`): write
  scripts with the Write tool, not `cat <<EOF`.
- Licences: MIT everywhere except `src/framegen/` (MPL-2.0). Every source
  file starts with `SPDX-License-Identifier:`. Never commit third-party
  binaries, game captures, or third-party code with unclear licences
  (`third_party/README.md` lists what is vendored, with hashes).
- The product name and version are set only in the root `CMakeLists.txt`;
  code uses `glasir_version.h`.
- Must work on AMD/Intel GPUs too; NVIDIA-only features are optional and
  detected at runtime.
