Glasir - modern PC graphics for game consoles
https://github.com/Abhito/Glasir

GETTING STARTED

1. Unzip this folder somewhere you can write to, for example
   C:\Games\Glasir. Not "Program Files": Glasir keeps its settings, logs
   and screenshots in its own folder.
2. Plug in your capture card and turn the console on.
3. Start Glasir.exe, pick your card and what you want in its window, and
   press Play. Glasir shows the picture with its own engine; the first
   time, on an NVIDIA RTX 30, 40 or 50 series GPU, it offers to download
   DLSS 5's runtime. The classic engine (mpv with ReShade, "Engine" on
   the System page) downloads mpv and ReShade the first time it plays.
   On an RTX 40 or 50 its window also offers NVIDIA Video Frame Generation
   ("Made by: NVIDIA" under Frame generation), a separate download under
   NVIDIA's licences.
   They come straight from their authors' sites, in the versions this
   Glasir was tested with; THIRD-PARTY-NOTICES.md lists them and their
   licences.
4. While playing, Tab opens the menu. SDR or HDR is found by itself
   ("Picture: Automatic") and followed while you play; the menu and
   Glasir's window can also say which. With an NVIDIA RTX GPU and
   "Picture: HDR", SDR games are turned into HDR (RTX Video HDR).

Settings are in glasir.ini (written on the first start, every setting
explained). Volume, boost and audio delay you change while playing are kept
there, and so is what you change in the menu (Tab).

KEYS

  Tab                      the menu (Esc or Tab closes it): DLSS 5, frame
                           generation, scaling, sound, full screen, SDR,
                           HDR or automatic
  double-click, f          full screen
  Up / Down, mouse wheel   volume
  m                        mute
  Ctrl+Up / Ctrl+Down      audio boost (up to 400 %)
  [ / ]                    audio delay -/+ 10 ms (lip sync)
  Ctrl+r                   restart the sound
  F6                       DLSS 5 on/off
  F8                       frame generation on/off
                           (its "Rate" 3x and 4x are provided as is and are
                           not recommended: more delay and GPU load)
  F9                       save a bug report, with the frames on screen
  s                        screenshot (in Screenshots\)
  q, Esc                   quit (Esc closes the menu first if it is open)
  Home                     ReShade's overlay (classic engine)

DLSS 5 starts with the model's own settings. To tune it, open the menu's
DLSS 5 tab (Tab): what you set is kept in glasir.ini. With the classic
engine, ReShade's overlay (Home) tunes it instead: RenoDX-DLSS5's settings
are on the Add-ons tab, DLSS5_Feed's on the Home tab (untick "Performance
Mode" there to edit them), kept in engine\ReShade.ini and
engine\ReShadePreset.ini.

UPDATING

When a newer Glasir is out, its window says so under Play: "Update Glasir"
installs it (your settings stay). [update] check = 0 in glasir.ini stops
Glasir from asking GitHub.

  Update (in the window)   downloads what Glasir runs on (DLSS 5's runtime;
                           mpv and ReShade for the classic engine) in the
                           versions this Glasir was tested with (it says
                           when yours are others)
  Glasir.exe --setup       the same, from a command line
  Glasir.exe --update      installs the newest Glasir

REPORTING A PROBLEM

Press F9 while it happens: a zip with the logs, settings, your GPUs and
screens (and pictures of the frames on screen, with frame generation on) is
saved in Bug reports\. It is a few MB and your Windows user name is left out.
Attach it to an issue at https://github.com/Abhito/Glasir/issues and say what
you saw. The frames themselves are saved in Captures\ (about 100 MB each
time): keep the folder the report names in case they are asked for, and
delete the others whenever you like.

To remove Glasir, delete its folder.

Logs: logs\glasir.log, logs\audio.log; engine\ReShade.log for the classic
engine.
