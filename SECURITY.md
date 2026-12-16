# Security

## Reporting a problem

Please report security problems **privately**, through GitHub's
[private vulnerability reporting](https://github.com/Abhito/Glasir/security/advisories/new),
not in a public issue. Say what an attacker could do, what they need for it
(another process on the PC, a network position, a file they can write) and
how to reproduce it.

Glasir has one maintainer: you'll get an answer as soon as possible, and a
fix goes out in a new release. Only the latest release gets fixes.

## What matters most

Glasir runs as the user, downloads programs and updates itself. A problem
that crosses one of these lines is a real finding:

- **Downloads.** Setup installs the versions pinned in
  `src/app/components.json` and checks each against its SHA-256 (when a
  pinned download is gone from its site, setup takes the newest version
  instead). A way to make Glasir run or install something it should not
  is in scope.
- **Updates.** The update check installs a release zip only when it matches
  the SHA-256 GitHub publishes for it (`src/app/update.cpp`). A way around
  that is in scope.
- **The IPC pipe** (`\\.\pipe\glasir`). A way for another user, or a
  program without the user's rights, to drive Glasir through it is in
  scope.
- **Bug reports.** They are meant to hold no personal data beyond the
  PC's hardware and settings (the Windows user name is replaced by
  `%USERPROFILE%`). Something private ending up in one is in scope.

## Not in scope

- Problems in mpv, ReShade, ffmpeg, or NVIDIA's software themselves:
  please report them to those projects. Tell us too if Glasir should pin
  a fixed version.
- A program already running as the same Windows user doing what that user
  can do anyway (changing Glasir's files or settings, for example).
