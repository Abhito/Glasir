# Contributing to Glasir

Thanks for helping. Glasir has one maintainer, so these rules keep each
change easy to review and the licensing clean.

## Ways to help

- **Report a bug.** Use the [bug form](https://github.com/Abhito/Glasir/issues/new/choose)
  and attach the zip that **`F9`** saves while the problem is on screen. It
  has the logs, settings, GPU and drivers, and pictures of the frames.
- **Fix a bug.** A small fix for an obvious bug can go straight to a pull
  request. For a larger one, link the issue that shows the bug.
- **Suggest a feature.** Use the [feature form](https://github.com/Abhito/Glasir/issues/new/choose).
- **Build a feature.** Open an issue first and wait for a yes on the design
  before you write the code. Each setting has a place in the launcher, the
  menu and the picture's pipeline, and agreeing where it goes saves you
  rework. A pull request for a feature nobody discussed may be closed.
- **Check an open issue.** If a bug no longer happens on the latest release,
  say so and give the version.

## Rules for a pull request

### One problem per pull request

Fix one problem, with everything that fix needs (code, tests, docs).
Cleanups, refactors and a second fix go in their own pull requests.

### Show that it works

Say what the problem was, what you changed and how you checked it. "Tests
pass" alone is not evidence.

- Say what you tested on: the GPU, and the capture card and console if you
  have them, or "no capture card" (the tools below test without one).
  Say which engine (native or classic) and what you could not check.
- Changes to the picture or the UI need before and after screenshots.
  Add a short video when the change is about motion or timing. Upload
  them to the pull request; never commit them.
- If an AI agent wrote some of the code, name the model and the tool you
  used at the end of the description.

### Fit the project

- **AMD and Intel GPUs too.** Glasir must run on any DirectX 12 GPU.
  NVIDIA-only features are optional, found at run time, and something else
  runs where they cannot.
- **New features go into the native engine** (`src/native`), the default.
  The classic engine (mpv + ReShade) gets fixes.
- **New picture features are off by default.** A setting gets one control
  in the launcher and the menu (`src/common/ui_widgets.h`), not a row of
  radio buttons or a paragraph. An explanation goes in its tooltip.
- 3x and 4x frame generation are provided as is and never the default.

### Keep it mergeable

Keep your branch up to date with `main` while it is reviewed. A pull
request that follows these rules can still be closed: review time is
limited.

## NVIDIA's results stay private

NVIDIA's licence for some of the software Glasir can download (Video
Frame Generation, and the super resolution of its Video Effects SDK) does
not allow publishing benchmark, comparison or performance results of it.
To keep it simple: **never put scores, frame times or comparisons of any
of NVIDIA's features** (those, DLSS 5, RTX VSR, RTX HDR) in issues, pull
requests, commit messages, code comments or logs. Results of Glasir's own
frame generation (`fg_interp`) and scaling are fine.

## What the maintainer tests

Some checks need things you won't have:

- **Frame generation** changes are scored with `fg_eval` on two sets of game
  captures that stay outside the repo (the game it was tuned on, and games
  it wasn't). See [docs/FRAMEGEN-LEARNINGS.md](docs/FRAMEGEN-LEARNINGS.md)
  before changing it.
- **Capture, pacing, HDR detection and G-SYNC** are tried with a real
  capture card and console.

You only need the build and the tools below. The maintainer runs the rest
and says what was found in the pull request.

## Building and testing

See [README.md](README.md#-building). Run `build.cmd` before sending a
change; it builds everything and runs the tests in `tests/`. Then test
without a capture card (needs ffmpeg and Python):

```
python tools\native_smoke.py               # the native engine: every check (a few minutes)
python tools\native_smoke.py play hdr      # ... or only some of them (listed in its docstring)
python tools\smoke_raw.py                  # the classic engine
```

Each opens a small window for a few seconds. On an NVIDIA GPU, some of
`native_smoke.py`'s checks (vsr, rtx, nvsr, vfg, nvidia_dlss5) print
results of NVIDIA's features: say whether they passed, but leave their
output out of the pull request (see above).

GitHub also builds every pull request and runs the unit tests on it
(`.github/workflows/build.yml`); a pull request whose build fails is not
reviewed until it passes. A first-time contributor's run waits for the
maintainer to start it.

## Licences

- Everything is **MIT**, except the frame generation code in
  `src/framegen/`, which is **MPL-2.0**.
- Every source file starts with its licence tag, in the file's comment style:

  ```cpp
  // SPDX-License-Identifier: MIT
  ```
  ```cpp
  // SPDX-License-Identifier: MPL-2.0
  ```

- Changes to MPL-2.0 files stay MPL-2.0. Don't move frame generation code
  into MIT files to get around that, and don't copy code from other
  projects unless its licence allows it; say where it came from.
  Vendored code is listed in `third_party/README.md` with its hash.

## Sign your commits (DCO)

By contributing you certify the [Developer Certificate of Origin](https://developercertificate.org/):
that you wrote the change or have the right to submit it under the
project's licences. Add a sign-off line to every commit:

```
git commit -s -m "Describe the change"
```

which adds `Signed-off-by: Your Name <you@example.com>`.

## What doesn't go in the repo

- Third-party binaries (mpv, ffmpeg, ReShade, DLSS and other NVIDIA DLLs,
  add-ons). The app downloads them on the user's PC
  (`src/app/components.cpp`).
- Game footage or screenshots. Evaluation tools read captures from a local
  folder outside the repo; screenshots for a pull request are uploaded to it.
- Third-party source with an unclear licence.

## Layout

```
src/capture/    finding cards, reading frames, dedup, SDR/HDR detection     MIT
src/app/        Glasir.exe: launcher, settings, setup, updates, bug reports,
                the capture thread, starting mpv (classic engine)           MIT
src/native/     the native engine: Direct3D 12 presenter, scaling, DLSS 5,
                the menu, its IPC server                                    MIT
src/common/     shared code: UI style and widgets, INI, JSON, Reflex        MIT
src/overlay/    the classic engine's in-game menu (in the add-on)           MIT
src/audio/      WASAPI audio                                                MIT
src/framegen/   frame generation: shaders, the ReShade add-on, fg_eval      MPL-2.0
tools/          smoke tests and checks (Python)                             MIT
third_party/    vendored headers with their licences                        (see there)
tests/          unit tests, run by build.cmd                                MIT
docs/           plan, troubleshooting, frame generation notes               MIT
```

## Security

Report security problems privately, not in an issue: see
[SECURITY.md](SECURITY.md).
