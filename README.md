<p align="center"><img src="docs/banner.jpg" alt="Viking: Battle for Asgard Recompiled, native PC port" width="100%"></p>

<h1 align="center">Viking: Battle for Asgard Recompiled</h1>

<p align="center">A native Windows port of <b>Viking: Battle for Asgard</b> (Xbox 360), built from your own disc.</p>

<p align="center">
  <a href="https://github.com/zonehammer/VickingsBFA-Recomp/releases/latest"><img src="https://img.shields.io/github/v/release/zonehammer/VickingsBFA-Recomp?label=release&color=2f7f9f" alt="Latest release"></a>
  <a href="https://github.com/zonehammer/VickingsBFA-Recomp/actions/workflows/windows.yml"><img src="https://img.shields.io/github/actions/workflow/status/zonehammer/VickingsBFA-Recomp/windows.yml?branch=main&label=build" alt="Build status"></a>
  <img src="https://img.shields.io/badge/Windows-10%20%7C%2011-3c3c40" alt="Windows 10 and 11">
  <a href="LICENSE"><img src="https://img.shields.io/badge/licence-MIT-8a929c" alt="MIT licence"></a>
</p>

<p align="center">
  <a href="https://github.com/zonehammer/VickingsBFA-Recomp/releases/latest"><b>Download</b></a> ·
  <a href="#screenshots">Screenshots</a> ·
  <a href="#features">Features</a> ·
  <a href="#installing-windows-1011-64-bit">Installing</a> ·
  <a href="https://github.com/zonehammer/VickingsBFA-Recomp/issues">Report a problem</a>
</p>

<p align="center">
  <a href="https://ko-fi.com/zonehammer"><img src="docs/ko-fi.svg" alt="Brought back a favourite? These ports are free. If you're having fun, buy me a coffee and help fuel the next one: ko-fi.com/zonehammer" width="100%"></a>
</p>

> [!IMPORTANT]
> **This repository contains no game data.** You need your own copy of Viking: Battle for Asgard
> for Xbox 360. Setup extracts your disc and builds the game on your PC.

## Screenshots

The launcher:

| | |
|:---:|:---:|
| <img src="docs/screenshots/launcher-general.jpg" alt="Launcher, General page"> | <img src="docs/screenshots/launcher-display.jpg" alt="Launcher, Display page"> |
| <img src="docs/screenshots/launcher-performance.jpg" alt="Launcher, Performance page"> | <img src="docs/screenshots/launcher-controls.jpg" alt="Launcher, Controls page"> |

The F1 menu over the running game, and the first island:

| | |
|:---:|:---:|
| <img src="docs/screenshots/f1-menu.jpg" alt="The F1 menu over the game"> | <img src="docs/screenshots/gameplay.jpg" alt="Running towards a rune stone on the first island"> |

## Features

| | |
|---|---|
| **Frame rate** | 30 (the game's own), 40, 60, 120 and up to your monitor's rate, at the right game speed |
| **Resolution** | 720p, 1440p or 4K |
| **Field of view** | 60 to 110 degrees (the game's own is 86), changes straight away |
| **V-Sync and pacing** | Each frame is shown for the same number of screen refreshes when the frame rate divides evenly into your monitor's |
| **Handheld preset** | One button: 720p with upscaling at an even 40 FPS |
| **Mouse aim** | The mouse turns the camera directly, not through a pretend stick; play with WASD or your own key bindings |
| **Button prompts** | A B X Y, PlayStation or keyboard / mouse in the game's own menus, map and speech bubbles; they follow what you are using, or you pick |
| **Picture** | FXAA and SMAA, AMD FSR and CAS, NVIDIA NIS, 16x texture filtering, brightness, contrast, gamma, colour and screen filters |
| **Controls** | Controllers with adjustable stick dead zones, vibration, and a controller test |
| **Cheats** | God mode, one-hit kills, infinite rage, infinite throwing weapons and endless gold, all off unless you turn them on |
| **Launcher and F1 menu** | In the game's own style; both work with a controller (Back + Start opens the F1 menu) |
| **Saves** | Backed up when you start the game |
| **Languages** | English, German, French, Spanish and Italian |

## Status

**Early.** It starts, plays, loads and saves, and the start of the first island runs at the right speed
from 30 to 360 FPS. Nobody has played it from start to finish yet, so please
[report](https://github.com/zonehammer/VickingsBFA-Recomp/issues) what you find.

Not tested yet: the later islands and the big battles, fighting and jumping at high frame rates, lip-sync in the
cutscenes, handheld PCs and Linux.

## What's new

**0.1.0** is the first release: everything in the Features table above.

## Installing (Windows 10/11, 64-bit)

You need your own Viking: Battle for Asgard disc image, or the folder of an already extracted disc, and about 12 GB of free space
(the extracted disc takes 5 GB of it), besides the disc image itself.

1. Download **VBFASetup.exe** from the
   [latest release](https://github.com/zonehammer/VickingsBFA-Recomp/releases/latest).
2. Run it, choose your disc image (or extracted folder) and a folder to install to, and press
   **Install**. It downloads the build tools it needs (Git, CMake, Ninja, Clang, Python),
   gets this source code, extracts your disc and builds the game on your PC. The first build
   takes a while (10-30 minutes).
3. Start **Viking: Battle for Asgard Recompiled** from the desktop shortcut: the launcher has the settings,
   then press **Play**. In game, F1 (or Back + Start on a controller) opens the settings overlay.

The launcher's **Check for updates** / **Update now** gets and builds new releases; your
saves and settings stay.

## Building by hand

1. Install [Python 3](https://www.python.org/downloads/) (tick "Add python.exe to PATH"),
   [Git for Windows](https://git-scm.com), CMake and Ninja (`pip install cmake ninja`) and
   the latest **llvm-mingw** release (`llvm-mingw-<date>-ucrt-x86_64.zip` from
   [github.com/mstorsjo/llvm-mingw/releases](https://github.com/mstorsjo/llvm-mingw/releases)),
   unzipped with its `bin` folder on your `PATH`.
2. Build:

   ```bat
   git clone --recursive https://github.com/zonehammer/VickingsBFA-Recomp.git
   cd VickingsBFA-Recomp
   python tools\build.py --iso "D:\path\to\Viking.iso"
   ```

   This extracts the disc into `game\extracted`, recompiles `default.xex` into
   `generated\ppc` and builds everything.
3. Run `build\runtime\VBFALauncher.exe` (settings, then Play) or
   `build\runtime\VBFARecomp.exe`. Problems: include `vbfa.log` (next to the exe).

## How it works

The game is made native by **static recompilation**: its PowerPC code is translated to C++ and compiled
for x64, then run on a small runtime that plays the part of the console.

1. `tools/prepare_game.py` extracts the disc into `game/extracted/`.
2. A patched XenonRecomp translates `default.xex` into C++ files in `generated/ppc/`,
   guided by `config/VBFA_config.toml` and `config/VBFA_switch_tables.toml`.
3. `runtime/` provides what the console did: guest memory, threads and synchronisation,
   files, input, achievements and the kernel/XAM functions.
4. The GPU commands the game submits run through Xenia's command processor and shader
   translator; the game's own sound mix is played with XAudio2.

## Credits

- [XenonRecomp](https://github.com/hedge-dev/XenonRecomp) (hedge-dev): the recompiler.
- [Xenia Canary](https://github.com/xenia-canary/xenia-canary): the resolve readback /
  downscale and the reference for host occlusion queries.
- [FNC Reborn](https://github.com/whompay/FNCReborn): fixes carried over from Fight Night
  (vector multiply-add rounding, EDRAM ranges).
- [Xenia](https://github.com/xenia-project/xenia): GPU and audio emulation, and the
  reference for the console's behaviour.
- [SDL2](https://www.libsdl.org/), [Dear ImGui](https://github.com/ocornut/imgui),
  [FFmpeg](https://ffmpeg.org/), [NVIDIA Image Scaling](https://github.com/NVIDIAGameWorks/NVIDIAImageScaling).

It is built on the runtime, launcher and tools of the earlier recomps:
[Quantum Theory](https://github.com/zonehammer/QuantumTheory-Recomp),
[Dynasty Warriors: Gundam 3](https://github.com/zonehammer/DWGundam3-Recomp),
[Lost Planet 2](https://github.com/zonehammer/LostPlanet2-Recomp),
[Stranglehold](https://github.com/zonehammer/Stranglehold-recomp),
[Fracture](https://github.com/zonehammer/Fracture-recomp),
[Dark Sector](https://github.com/zonehammer/darksector-recomp),
[Fight Night Champion](https://github.com/zonehammer/fightnight-recomp),
[Conan](https://github.com/zonehammer/conan-recomp) and
[WET](https://github.com/zonehammer/wet-recomp).

## Legal

The project's own code is released under the [MIT licence](LICENSE); the third-party projects keep their own
licences. It contains no game code or assets, and the icon, launcher background and banner aren't taken from the
game's files. It is intended for people who own a legitimate copy of Viking: Battle for Asgard. It is not
affiliated with or endorsed by SEGA or The Creative Assembly. Viking: Battle for Asgard is a trademark of its
respective owner.
