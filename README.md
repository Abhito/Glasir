# Glasir

**Your console, with PC graphics.**

[![Latest release](https://img.shields.io/github/v/release/Abhito/Glasir?label=download)](https://github.com/Abhito/Glasir/releases/latest)
[![Downloads](https://img.shields.io/github/downloads/Abhito/Glasir/total)](https://github.com/Abhito/Glasir/releases)
![Windows 11](https://img.shields.io/badge/Windows-11-0078D4)
[![Licence: MIT](https://img.shields.io/badge/licence-MIT-green)](LICENSE)

Plug your PS5, Xbox Series or Switch 2 into a capture card and play it on
your Windows PC, with frame generation, DLSS 5 and AI upscaling applied live.
No calibration and no tweaking: pick your card and press **Play**.

**[⬇ Download Glasir](https://github.com/Abhito/Glasir/releases/latest)**
for Windows 11 · [How to install](#-installing)

> Made for console-only games, like **GTA VI** at launch on PS5 and Xbox
> Series, or **The Legend of Zelda: Ocarina of Time** on Switch 2: play them
> on your PC screen, smoother and sharper than the capture card shows them.

---

## ✨ Features

- **Its own Direct3D 12 engine.** Glasir shows the picture itself: DLSS 5
  run directly, frame generation, the scalings and a tabbed in-game menu,
  with no other program to install (only DLSS 5's runtime, on an RTX GPU).
  The window covers the whole screen and Windows flips it straight to the
  display (Independent Flip), black bars included, at no extra GPU cost, and
  G-SYNC stays on with RTX Video Super Resolution and RTX Video HDR. The
  classic engine, mpv with ReShade's add-ons, is still there (see
  [Engines](#engines)).
- **30 fps games, smooth at 60.** Motion-compensated frame generation
  (30 → 60, 60 → 120 fps) on any GPU: NVIDIA, AMD or Intel. On an RTX 40 or
  50 series GPU, NVIDIA Video Frame Generation can make the frames instead,
  with a Quality that Glasir can pick for you as the load changes (Auto).
- **HDR that looks right from the start.** Glasir tells from the picture
  whether the console sends SDR or HDR and follows it while you play, with
  nothing to calibrate. On an NVIDIA RTX GPU the screen can stay in HDR, with
  SDR games turned into HDR by RTX Video HDR.
- **DLSS 5 neural rendering** on NVIDIA RTX 30, 40 and 50 series GPUs.
- **Sharper than the card sends it.** A 1080p capture scaled up to your
  screen by a neural network, not just stretched, or scaled beyond your
  screen's size and back down for smoother edges (see [Scaling](#scaling)).
- **Even frame pacing.** VRR / G-SYNC / FreeSync support, and repeated
  frames from the card are dropped, so a 30 fps game is shown at an even
  30 fps.
- **Low-latency sound** from the card (WASAPI), with boost and a lip-sync
  delay.
- **NVIDIA Reflex** low latency mode on NVIDIA GPUs, as a choice (see
  [NVIDIA Reflex](#nvidia-reflex)).
- **An in-game menu** (`Tab`), drawn after DLSS 5 and frame generation, so
  it stays sharp and quick: Quick, DLSS 5 (its tuning: strength, style,
  structure, colour, UI correction and more), Frame gen & scaling, and
  Display & sound.
- **Screenshots** (`s`) of the picture on screen, in HDR too (`.jxr`).
- **One-click updates**, and **bug reports** with one key (`F9`).

> [!NOTE]
> Frame generation makes motion smoother. It does not make the game react
> faster: the console still runs at its own rate, and the generated frames
> add a few milliseconds.
>
> It doubles the frame rate (2x). **3x and 4x** ("Rate", under Frame
> generation) are provided as is and are not recommended: every generated
> frame takes GPU time and adds delay, and more of what you see is made up.
> They are included for players who want the choice. When the display cannot
> show that many frames, or the GPU cannot finish them in time (DLSS 5 takes
> most of it), the highest multiple that holds steady is shown and the menu
> says so in red.

---

## 📋 Requirements

| | |
|---|---|
| **System** | Windows 11, 64-bit |
| **Capture card** | Any card Windows' own video capture can open gets every feature. Other cards run in a basic mode (no frame generation, no dropping of repeated frames), and Glasir tells you when that happens. |
| **GPU** | Any DirectX 12 GPU for frame generation and upscaling. NVIDIA RTX or Intel for video super resolution. NVIDIA RTX 30, 40 or 50 series for DLSS 5 (it takes more GPU time on the older ones). NVIDIA RTX 40 or 50 series for NVIDIA Video Frame Generation, and NVIDIA RTX for NVIDIA Super Resolution: one optional download. |
| **Screen** | A VRR screen (G-SYNC or FreeSync) is best for frame pacing, but not needed. |

We can't promise that every capture card works.

### Tested with

| | |
|---|---|
| **Consoles** | PS5 and Switch 2, in SDR and HDR |
| **Capture cards** | AVerMedia Live Gamer Ultra 2.1 (SDR and HDR)<br>StreamLine Mini+ GC311G2 (1080p60, SDR only: it has no 10-bit mode) |
| **GPU** | NVIDIA GeForce RTX 5070 Ti |
| **Screen** | 3440x1440 at 165 Hz, G-SYNC, HDR |

Not yet tested: AMD and Intel GPUs, other capture cards, other screens.
Reports from other setups are welcome (see
[Something wrong?](#-something-wrong)).

---

## 📦 Installing

1. **[Download the latest Glasir](https://github.com/Abhito/Glasir/releases/latest)**
   (`Glasir-x.y.z.zip`, under "Assets").
2. **Unzip it** into a folder you can write to, for example
   `C:\Games\Glasir`. Not Program Files: Glasir keeps its settings, logs
   and screenshots in its own folder.
3. **Start `Glasir.exe`.** The first time, on an NVIDIA RTX 30, 40 or 50
   series GPU, it offers to download DLSS 5's runtime from where its authors
   publish it (details below). Nothing else is needed.
4. **Pick your capture card and press Play.**

To remove Glasir, delete its folder.

<details>
<summary>What Glasir downloads on first start</summary>

- DLSS 5, on an NVIDIA RTX 30, 40 or 50 series GPU: NVIDIA's neural
  rendering from [RHI's mirror](https://github.com/RankFTW/rhi-repo) and
  [NVIDIA DLSS](https://github.com/NVIDIA/DLSS) (about 250 MB). If you say
  no, Glasir plays without it, and its window still offers it.

The classic engine (Engine: Classic, on the window's System page) also needs, and
downloads when you press Play:

- [mpv](https://github.com/zhongfly/mpv-winbuild)
- [ReShade](https://reshade.me) with add-on support
- DLSS 5's add-ons for it: DLSS5-Feeder and RenoDX-DLSS5

Only if you ask for it (Frame generation, "Made by: NVIDIA", or Scaling,
"NVIDIA Super Resolution"; then "Download it"), and after you accept
NVIDIA's licences: NVIDIA Video Frame Generation and NVIDIA's Video Super
Resolution, which come in one package from
[NVIDIA's package index](https://pypi.nvidia.com/nvidia-vfx/) (about
440 MB).

Each Glasir downloads the versions it was tested with, so a new release of
one of them does not reach you before a Glasir tested with it does. Every
download is checked against the SHA-256 recorded for that version, and
NVIDIA's DLL against NVIDIA's signature as well. If a tested version is no
longer offered (mpv's builds are kept about a month), the newest takes its
place. `engine\components.ini` says what is installed. After a Glasir
update, its window says when it was tested with other versions; **Update**
there (or `Glasir.exe --setup`) installs them.

</details>

### Updating

When a newer Glasir is out, its window says so under **Play**:

- **Update Glasir** downloads it from
  [Glasir's releases](https://github.com/Abhito/Glasir/releases), checks it
  against the SHA-256 GitHub publishes for it, installs it and starts the
  new version.
- **What's new** opens the release's page.

Your settings (`glasir.ini`), screenshots, logs and downloaded programs stay
as they are. If anything goes wrong on the way, the version you have stays
as it was.

Glasir asks GitHub only when its window opens; `[update] check = 0` in
`glasir.ini` turns that off. `Glasir.exe --update` looks and installs from a
command line.

---

## 🎮 Using it

`Glasir.exe` opens its window first: pick the capture card and its mode,
DLSS 5 and frame generation, then press **Play** (or Enter). What is set once
is on the window's other pages: **Graphics** (DLSS 5, frame generation,
scaling and sharpening, NVIDIA Reflex), **Display & Sound** (the window mode,
the screen the picture opens on, the sound) and **System** (the engine, the
GPU, downloading the programs again, a bug report). The screen and the GPU
are the native engine's (`[display] monitor` and `gpu`); with more than one
screen, the list says each one's size, rate, HDR and the VRR range its own
data gives.

- Switch off "Open this window when Glasir starts" (on the System page) to
  play at once. Hold
  **Shift** while starting Glasir to see the window again, or start it with
  `Glasir.exe --play` to skip it.
- Everything is kept in `glasir.ini`, and every key is explained in the
  file. What you change while playing (volume, boost, audio delay, the menu)
  is saved there too.
- The card's own audio input is found automatically. DLSS 5 turns itself on
  with an NVIDIA RTX 30, 40 or 50 series GPU (`[dlss5] enabled = auto`).

### Engines

**Engine**, on the window's System page (`[engine] backend`), says what shows the
picture:

- **Native (Direct3D 12)**, the default: Glasir's own engine. DLSS 5 is run
  by Glasir itself, with its tuning in the menu's DLSS 5 tab; frame
  generation (Glasir's own or NVIDIA's), Lanczos, FSR 1, VSR and NVIDIA
  Super Resolution, Sharpen, Supersample, RTX HDR for SDR and NVIDIA Reflex
  all work. The window covers the whole screen, black bars included, and
  Windows flips it straight to the display (Independent Flip) with G-SYNC,
  also while RTX Video Super Resolution or RTX Video HDR run. Needs no mpv
  or ReShade.
- **Classic (mpv)**: mpv with ReShade's add-ons, as Glasir up to 0.4 showed
  the picture. It has ArtCNN and Anime4K scaling, and plays capture cards
  that Windows' own video capture cannot open (DirectShow only). mpv and
  ReShade are downloaded the first time you press Play with it.

`Glasir.exe --engine classic` (or `native`) picks one for a single start. A
card offered through DirectShow only is played by the classic engine when
mpv is there; otherwise Glasir says how to switch.

### SDR and HDR

**Picture** in Glasir's window, and in the menu, has three choices:

- **Automatic** (the default): Glasir captures in the card's 10-bit mode and
  tells from the picture whether the console sends SDR or HDR. When that
  changes (HDR switched on in the console, a game that switches it), the
  picture changes with it while you play: about a second after an SDR
  picture shows up, about five after an HDR one. Nothing starts again; a
  line at the top says what happened. It starts the way it found the signal
  last time. A card without a 10-bit mode plays SDR.
- **SDR** or **HDR**: you say it. SDR also offers the card's 8-bit modes,
  which are often larger or faster (4K at 60 fps where 10-bit stops at
  1440p). Use these if Automatic gets a game wrong: a console set to a peak
  of 5000 nits or more can read as SDR in very bright scenes, and a grey,
  dim SDR scene without any white can read as HDR.

HDR needs HDR on in Windows (Settings, Display) too.

**RTX HDR for SDR** (NVIDIA RTX GPUs; on the window's Graphics page and in the menu
once Picture is HDR; off unless you switch it on): with Picture set to HDR
the screen stays in HDR, and when the console sends SDR, NVIDIA RTX Video
HDR turns it into HDR. Glasir then tells SDR from HDR by the picture as
Automatic does. Off, everything is shown as HDR, whatever the picture looks
like: leave it off for a console whose HDR Automatic takes for SDR.
Automatic does not use it: there SDR is shown as SDR.

The menu's Picture choices take effect at once when the card is captured in
10-bit (Automatic or HDR at the start). After a start in SDR with an 8-bit
mode, a change starts the picture again, as the card has to be opened in
another mode.

### Keys

| Key | What it does |
|---|---|
| `Tab` | The menu: DLSS 5, frame generation, scaling, sound, full screen, SDR / HDR / automatic (`Esc` or `Tab` closes it) |
| `f`, double-click | Full screen on / off |
| `Up` / `Down`, mouse wheel | Volume |
| `m` | Mute |
| `Ctrl+Up` / `Ctrl+Down` | Audio boost (up to 400 %) |
| `[` / `]` | Audio delay -/+ 10 ms (lip sync) |
| `Ctrl+r` | Restart the sound (after changing the output device) |
| `F6` | DLSS 5 on / off (this session) |
| `F7` | Status HUD on / off (SDR/HDR, fps, G-SYNC in the top-left corner) |
| `F8` | Frame generation on / off (this session) |
| `F9` | Save a bug report, with the frames on screen |
| `s` | Screenshot |
| `Home` | ReShade's overlay (classic engine) |
| `q`, `Esc` | Quit (`Esc` closes the menu first when it is open) |

While the menu is open, the keyboard and mouse go to it. What the keys
change is shown at the top of the picture, drawn like the menu: sharp, and
without lag.

### Window modes

The menu's **Show as** switches at once and keeps the choice:

- **Borderless**: a window without a frame that fills the screen (the
  default).
- **Full screen**: what `f` or a double-click switches (with the classic
  engine, mpv's own). Leaving it goes back to the borderless window.
- **Window**: a normal window.

Neither full screen is exclusive, but Windows flips both straight to the
display (Independent Flip), which is as fast.

On a screen of another shape than the picture (a 16:9 console on an
ultrawide) the picture is as large as fits, with black bars beside it. The
native engine draws the bars itself: DLSS 5 and frame generation work on
the picture alone while the window keeps the whole screen (Independent
Flip, G-SYNC), so there is nothing to set.

With the classic engine DLSS 5 works on the bars too (on 3440x1440, about
9.7 ms a frame instead of 5.5 for the picture alone). **Skip the black
bars** in Glasir's window (classic engine; `[window] skip_black_bars = 1`)
makes the window the picture's size, so DLSS 5 and frame generation skip
the bars. It is off by default: on some PCs Windows then composes the
window, and frame generation falls short of double (see
[Troubleshooting](docs/TROUBLESHOOTING.md)).

### Scaling

A capture smaller than its place on the screen (1080p on a 1440p screen) is
scaled up before DLSS 5. Pick how under "Scaling", in Glasir's window or
the menu (it switches at once):

| Scaling | GPU | What it's like |
|---|---|---|
| mpv's own (Lanczos) | any | Plain, the lightest |
| **AMD FSR 1** | any | Sharper edges |
| **Video super resolution** (VSR) | NVIDIA RTX, Intel | The GPU's video engine; FSR 1 where it cannot run |
| **NVIDIA Super Resolution** | NVIDIA RTX | NVIDIA's super resolution run by Glasir itself: a Quality you pick here, and G-SYNC stays. An optional download (below); FSR 1 where it cannot run |
| **ArtCNN** | any | A small neural network that rebuilds fine detail; the sharpest, for some more GPU time. Classic engine (FSR 1 in the native one) |
| **Anime4K** | any | Made for drawn and cel-shaded styles (can look painted on realistic games); the most GPU time. Classic engine (FSR 1 in the native one) |

A capture mode of the screen's height (2560x1440 on a 1440p screen) needs no
scaling at all.

A capture larger than the screen is scaled down to it, and that is the one
way to a picture with more real detail than the screen's own size gives:
thin lines that a 1440p capture breaks up come out whole. Where your card
has a 4K mode at the game's frame rate (many have 4K HDR at 30 fps only,
which suits a 30 fps game), set the console to 4K and pick that mode.
Glasir scales down with Lanczos, which keeps that detail; very hard edges
(small HUD text on black) can show a faint fringe from it.

**Sharpen** (above Scaling; `[video] sharpen`): Off (the default), Low,
Medium or High. It sharpens the picture as it is shown, whatever scaled it
or nothing did, on any GPU and for next to no GPU time; DLSS 5 keeps most
of it. It is FSR 1's sharpening pass: with FSR 1 as the scaling, which has
that pass already, it adds to it. With NVIDIA Super Resolution it sharpens
the capture, before NVIDIA's model scales it. High also brings up a game's
grain.

In the menu these are under the picture's "Sharpness and scaling"; the
window, SDR or HDR and NVIDIA Reflex are under "Display".

NVIDIA's video super resolution has quality levels, 1 to 4 and Auto. They
are the driver's setting, the same for every program, and Glasir cannot set
them: choose the level in the NVIDIA app (System, Video, Super resolution)
or the NVIDIA Control Panel (Adjust video image settings). Glasir's window
has a button that opens the app when VSR is chosen.

> [!NOTE]
> **With the classic engine, G-SYNC does not run while NVIDIA's video super
> resolution does**: the NVIDIA driver turns it off for a program that uses
> RTX VSR in its own Direct3D 11 device, as mpv does. For G-SYNC there, pick
> another scaling (NVIDIA Super Resolution keeps it). Switching away from
> VSR in the menu starts the picture again (a second or two), which is what
> brings G-SYNC back. The native engine runs VSR beside its own device and
> keeps G-SYNC.

**NVIDIA Super Resolution** (`[video] scaling = nvidia`) is NVIDIA's Video
Super Resolution from its Video Effects SDK, run by Glasir's add-on in
place of the driver's. What that changes:

- **Quality** (beside Scaling; `[video] scaling_quality`): Low, Medium (the
  default), High or Ultra, NVIDIA's four models for a clean picture such as
  a console's. The menu switches them while you play. A higher one is a
  larger model and takes more GPU time, which DLSS 5 and frame generation
  also need: if frame generation falls short of double or starts pausing,
  pick a lower Quality or FSR 1. With DLSS 5 on a 60 fps game there is
  little GPU time left for it.
- **G-SYNC stays**, as it runs outside the GPU's video engine.
- **It is a download of NVIDIA's**, the same one as NVIDIA Video Frame
  Generation: Glasir's window offers it ("Download it") and shows NVIDIA's
  licences first. Until it is there, FSR 1 scales.
- **Supersample** (below) works with it as with the other scalings:
  NVIDIA's model makes the picture that size, and Glasir takes it to the
  screen from there. It makes the picture up to four times larger.
- It needs an NVIDIA RTX GPU (and ReShade with the classic engine, where
  Glasir's add-on in mpv runs it), and works in SDR and HDR.

**Supersample** (under Scaling; `[video] scale_to`) is a switch, off by
default: the picture is scaled to its place on your screen and no further.
Switched on, the scaling makes a size of its own first, picked beside it
under **Scale to**:

- **1440p, 4K or 8K**, whatever your screen's size. Larger than the screen
  (4K on a 1440p screen), the picture is scaled up to that size and then
  down to the screen, which smooths edges, for more GPU time. Smaller than
  the screen, a plain scaler does the rest of the way up, for less GPU
  time. No scaling makes the picture more than four times larger: 8K is
  reached from a 1080p capture or a larger one, and costs a great deal of
  GPU time.

Glasir's window and the menu say "Not used" under it where it does nothing:
with mpv's own scaling, and where the capture is already as large as the
size picked. It adds no detail the capture does not have: for that, capture
larger than the screen (above).

It makes the most difference with FSR 1 (cleaner edges, less ringing around
text), a little with VSR, and next to none with ArtCNN and Anime4K, which
work at twice the capture's size as it is. With NVIDIA Super Resolution
NVIDIA's model makes the larger size, and Glasir takes it down to the
screen. mpv's own scaling goes to the screen in one step and does not use
it. DLSS 5 and frame generation work on the picture at
the screen's size either way. `glasir.ini` also takes any other even height
from 480 to 4320 lines (`screen` is the switch off). The menu's top line
says the picture's way to the screen in order, e.g. `2560x1440 → 3840x2160
(NVIDIA SR) → 2560x1440 · Sharpen Medium`.

### NVIDIA Video Frame Generation's quality

With "Made by: NVIDIA" (an RTX 40 or 50 series GPU, NVIDIA's download),
**Quality** picks NVIDIA's model: Low, Medium (the default), High, or
**Auto** (`[framegen] nvidia_quality = auto`). A larger model is cleaner and
takes more GPU time.

Auto picks for you: the largest model that keeps up with the game, chosen
again while you play when the load changes, e.g. a 30 fps game after a
60 fps one, or DLSS 5 switched on. The menu shows which it is using
("Auto: High"). What to expect from it:

- It goes to a smaller model within about a second when frames stop keeping
  up, and to a larger one after some seconds with time to spare.
- The first change to a model stops the picture for a fraction of a second
  while it loads, and frame generation picks up again about a second later.
  After that the models stay in video memory, and changing between them
  costs nothing. Choosing Low, Medium or High yourself frees the others.
- With DLSS 5 on it mostly stays at Medium or below: High behind the DLSS 5
  pass would leave uneven frames.
- Where not even Low keeps up (DLSS 5 on a 60 fps game), frame generation
  pauses as it does without Auto.

### NVIDIA Reflex

On an NVIDIA GPU, **NVIDIA Reflex** (on the window's Graphics page; "Reflex" under
the picture's Display in the menu; `[video] low_latency`) asks the driver for
its low latency mode: Off (the default), On, or Boost (On, with the GPU kept
at full clock speed: more power and heat).

What it did on the PC Glasir is tested with, with a test picture in a
window (not yet with a console and a card):

- **Frame generation without DLSS 5**: frames reached the screen 2 to 5 ms
  sooner, and each generated and real frame stayed on screen equally long
  (8.3 and 8.3 ms at 120 fps, where it was 5.3 and 11.3 ms without it).
- **DLSS 5, with or without frame generation**: no difference worth the
  name. DLSS 5 keeps the GPU busy, and there is no waiting left to cut.
- **Neither**: no difference.

Boost did no better than On. With the classic engine it needs ReShade (it is
Glasir's add-on in mpv that asks the driver); it does nothing on other GPUs.

### Screenshots

`s` saves the picture as it is on screen to `Screenshots\`: after scaling
and DLSS 5, without the menu, the messages or the black bars.

- **SDR**: a PNG.
- **HDR**: a `.jxr` (Windows' own HDR picture format; Photos shows it in
  HDR) and a PNG made SDR for sharing.

Without ReShade, `s` saves the card's picture as it comes in.

### Tuning DLSS 5

DLSS 5 starts with the model's own settings. With the native engine, the
menu's **DLSS 5** tab tunes it while you play: strength, the model (preset)
and its style, local tone, structure, colour strength, the character mask
and skin, UI correction (keeps a still HUD sharp), stack passes and the
resolution scale. What you set is kept in `glasir.ini` (`[dlss5]`).

With the classic engine, open ReShade's overlay (`Home`): RenoDX-DLSS5 is on
the Add-ons tab, DLSS5_Feed on the Home tab (untick "Performance Mode" to
edit it). Your changes stay in `engine\ReShade.ini` and
`engine\ReShadePreset.ini`; Glasir only switches DLSS 5 on or off there.

---

## 🩺 Something wrong?

**[Troubleshooting](docs/TROUBLESHOOTING.md)** covers the usual questions:
frame generation not doubling, VRR, HDR, the black bars.

To report a problem:

1. Press **`F9`** while it is happening. Glasir saves a zip in
   `Bug reports\` with the logs, the settings, what is installed, your PC's
   GPUs, drivers and screens, and (with frame generation on) pictures of the
   frames on screen at that moment. It is a few MB.
2. [Open an issue on GitHub](https://github.com/Abhito/Glasir/issues), say
   what you saw, and attach the zip.

The frames themselves are saved too, in `Captures\` (about 100 MB each
time, never sent anywhere). Keep the folder the report names until the issue
is closed, in case they are asked for; delete the others whenever you like.

**Save a bug report** in Glasir's window (on its System page), or `Glasir.exe --bug-report`,
saves one without frames. Paths in it have your user folder replaced by
`%USERPROFILE%`, so your Windows user name is not in it.

Logs are in `logs\` (`glasir.log`, `audio.log`); the native engine logs
there too. With the classic engine, ReShade, frame generation and DLSS 5
log to `engine\ReShade.log` (and `engine\dlss5-feed.log`).

---

## 🛠 Building

Needs Visual Studio 2026 (or 2022) with the "Desktop development with C++"
workload, and CMake 3.25 or newer.

```
build.cmd                # Visual Studio 2026
build.cmd vs2022         # Visual Studio 2022
build.cmd package        # ... and the release zip, out\Glasir-x.y.z.zip
```

This configures, builds, runs the tests and puts the portable app folder in
`out\Glasir`. Third-party programs are not in the repo:

```
out\Glasir\Glasir.exe --setup --no-dialogs   # DLSS 5's runtime (RTX 30/40/50) into out\Glasir\engine
out\Glasir\Glasir.exe --setup --no-dialogs --components mpv,reshade,dlss5   # the classic engine's
out\Glasir\Glasir.exe --list                 # the capture cards and their modes
```

`--components` picks what to download: `mpv`, `reshade`, `dlss5` (the
classic engine's DLSS 5: the add-ons and the runtime), `dlss5-runtime` (the
native engine's: the runtime alone) and `vfg`.
Setup installs the versions in `src/app/components.json` (built into
`Glasir.exe`); `--setup --newest` takes the newest of each instead.

Testing without a capture card (needs ffmpeg and Python):

```
python tools\native_smoke.py                 # the native engine: every check (a few minutes)
python tools\smoke_raw.py                    # the classic engine: NV12, a 30 fps game captured at 60
python tools\smoke_raw.py --format p010 --hdr
python tools\picture_check.py                # SDR, HDR and back while playing (--mode hdr: RTX HDR for SDR)
python tools\probe.py --set video.mode=hdr   # with a real card, in a small window
```

<details>
<summary>Making a release</summary>

To move to newer versions of mpv, ReShade or DLSS 5's parts first: run
`Glasir.exe --setup --newest` on a copy of the app folder, play with them
(SDR and HDR, DLSS 5, frame generation), then
`python tools\pin_components.py --engine COPY\engine` writes them into
`src/app/components.json`.

`build.cmd package` makes `out\Glasir-x.y.z.zip` (the version is set in the
root `CMakeLists.txt`). Publish it as an asset of a GitHub release tagged
`vx.y.z`; the update check finds the newest release's `Glasir-x.y.z.zip`
and GitHub's SHA-256 for it. `Glasir.exe --update-from Glasir-x.y.z.zip`
installs a zip from disk (to try one before publishing).

</details>

---

## 📄 Licence

- Glasir is under the [MIT licence](LICENSE).
- The frame generation code is under the [Mozilla Public License 2.0](LICENSES/MPL-2.0.txt):
  you can use it in any project, including closed-source ones, but changes
  to those files must stay public.
- Each source file says which one applies in its first line
  (`SPDX-License-Identifier:`).
- Third-party components and their licences:
  [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).

## 🙏 Credits

Glasir is based on [MPV-SW-Capture](https://github.com/TyRaS-SW/MPV-SW-Capture)
by TyRaS-SW (MIT). Its WASAPI audio plugin is by
[z-er](https://github.com/z-er/MPV-SW-Capture) (MIT). DLSS 5 support uses
[DLSS5-Feeder](https://github.com/jlrouzies-fr/DLSS5-Feeder) by jlrouzies-fr
and RenoDX-DLSS5. Built on [mpv](https://mpv.io) and
[ReShade](https://reshade.me) by crosire.

## 🏷 Trademarks

Glasir is not affiliated with or endorsed by NVIDIA, AMD, Intel, Sony,
Nintendo, Microsoft, Rockstar Games, Take-Two Interactive, or the authors of
the projects above. DLSS, G-SYNC and RTX are trademarks of NVIDIA
Corporation; Grand Theft Auto and GTA are trademarks of Take-Two
Interactive; The Legend of Zelda is a trademark of Nintendo; other names
belong to their owners.
