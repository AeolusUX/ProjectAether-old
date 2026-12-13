<p align="center">
  <img src="assets/project-aether.png" alt="Project Aether logo" width="720">
</p>

# Project Aether

A native ARM64 port of *God of War: Chains of Olympus* (PSP) for the R36S handheld. It runs the game as a recompiled native program instead of through a PSP emulator, and draws with OpenGL ES on the Mali-G31.

> **Not an official PortMaster port.** Project Aether is independent. It is not affiliated with, endorsed by, or distributed through PortMaster. It uses PortMaster's launcher conventions and controller mapping (`control.txt`) to start from the handheld's **Ports** menu. Please report problems in [this repository's issue tracker](../../issues).

## Status

**Playable, still in development.** The game starts from the Ports menu and runs through the menus, the opening movie and the first fights, with sound and controls. Later levels have not been tested.

The port installs from your own ISO: the first launch builds the game on the handheld, which takes about 5 minutes. It contains no game files or game code. There is no download yet, so you need to [build the package](#building) yourself.

| Tested with | |
|---|---|
| Handheld | R36S (RK3326, Mali-G31) |
| System | dArkOS4Clone, on both the 4.4 and the 5.10 kernel |
| Game | Chains of Olympus, US version (`UCUS98653`) |

### Speed

The same recorded session on each kernel, one run each, measured on 2026-12-13, before the steady frame rate in heavy fights was added:

| | 4.4 kernel | 5.10 kernel |
|---|---|---|
| Opening movie | 29.5 fps | 29.5 fps |
| Gameplay after the movie | 23.2 fps | 24.9 fps |

The game itself runs at about 97 to 100% of its normal speed. When a scene is too heavy, the picture updates less often instead of the game slowing down. Heavy fights are held at a steady 20 fps. In the recorded session on the 4.4 kernel, dips to 15 fps went from 13% of the heavy frames to 0.6%. This has not been measured on the 5.10 kernel.

### What works

- Transform, skinning and lighting on the graphics chip
- Drawing spread over several CPU threads
- Compiled shaders saved between launches, so only the first run pauses to build them
- Installing from an ISO on the first launch, with a progress screen
- Sound that stretches instead of crackling when a scene runs slow
- An on-screen frame rate and game speed display

### Known limits

- Heavy fights run at 20 fps.
- The first-launch install has only been tested on one handheld, with the 4.4 kernel.
- Cloth on characters can occasionally flicker.
- Saving and loading work in a test that triggers the game's own save, but have not been checked at a real save point.

## Controls

The launcher uses PortMaster's controller mapping. Hold **Select + Start** for 2 seconds to quit.

## Installing

1. Copy `Aether Chains of Olympus.sh` and the `aether-coo` folder from the package into the handheld's `ports` folder.
2. Put your own *Chains of Olympus* ISO (US version, `UCUS98653`) in `ports/aether-coo/gamedata`. CSO files do not work.
3. Plug in the charger and start the game from the **Ports** menu. The first launch takes about 5 minutes. If it is stopped, it continues the next time.

## Building

You need a PC with Docker, a gow-psp-recomp checkout and the prebuilt upstream libraries. The libraries are not in this repository.

1. Build the runtime as described in [docker/arm64-build](docker/arm64-build/README.md). That build also makes a development binary, which needs the game code generated from your own copy of the game.
2. Run `port/package.sh` in an ARM64 `debian:trixie-slim` container to make the port folder. The folders it expects are listed at the top of the script. It also needs an ARM64 build of upstream's `gow_disc` in `/work/tools-in`.

`port/ui/make-logo.ps1` draws the first-launch logo with a game's name under it.

## What is in this repository

| Folder | Contents |
|---|---|
| `port/` | The installable port: first-launch setup, its screen, the launcher and the packaging script |
| `runtime/gles/` | The OpenGL ES renderer and the modified runtime |
| `docker/arm64-build/` | The ARM64 build for a PC |
| `scripts/stage5/` | The development launcher, and the replay, speed and comparison tools |
| `scripts/stage4/` | Checks for the runtime on its own |
| `scripts/stage3/` | Disc image preparation |
| `scripts/stage2/` | The first graphics and framebuffer probes |
| `scripts/probe-r36s.sh` | Records the handheld's hardware, firmware and runtime environment |

Some code names, file names and settings still start with `bifrost`, the project's earlier name.

Game images, extracted files, generated game code, saves and device logs are kept outside this repository.

## Credits

Project Aether builds on [gow-psp-recomp v1.6.0](https://github.com/DrummingBird1/gow-psp-recomp/tree/0eef207548ad1c4c537d79dd8ad0e6de3b6d280b). This project adds the OpenGL ES renderer, changes to the runtime for the R36S, an ARM64 build that runs on a PC, the first-launch install, and the Ports launcher.

The first-launch screen uses the [Russo One](https://fonts.google.com/specimen/Russo+One) font by Jovanny Lemonad (SIL Open Font License, see [port/ui/RussoOne-OFL.txt](port/ui/RussoOne-OFL.txt)) and [stb_truetype](https://github.com/nothings/stb) by Sean Barrett (public domain).

## License

The runtime in `runtime/gles/` includes modified files from gow-psp-recomp, licensed GPL-3.0-or-later. See [runtime/gles/LICENSE](runtime/gles/LICENSE) and [its README](runtime/gles/README.md).

*God of War* belongs to Sony Interactive Entertainment. This project is not affiliated with Sony, and it includes no game files.
