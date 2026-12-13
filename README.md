<p align="center">
  <img src="assets/project-aether.png" alt="Project Aether logo" width="720">
</p>

# Project Aether

A native ARM64 port of *God of War: Chains of Olympus* (PSP) for the R36S handheld. It runs the game as a recompiled native program instead of through a PSP emulator, and draws with OpenGL ES on the Mali-G31.

> **Not an official PortMaster port.** Project Aether is independent. It is not affiliated with, endorsed by, or distributed through PortMaster. It uses PortMaster's launcher conventions and controller mapping (`control.txt`) to start from the handheld's **Ports** menu. Please report problems in [this repository's issue tracker](../../issues).

## Status

**Playable, still in development.** The game starts from the Ports menu and runs through the menus, the opening movie and the first fights, with sound and controls. Later levels have not been tested.

There is no ready-to-install package yet. The game binary contains code generated from the game itself, so it is not distributed here, and the launcher scripts still use fixed paths from the development handheld.

| Tested with | |
|---|---|
| Handheld | R36S (RK3326, Mali-G31) |
| System | dArkOS4Clone, on both the 4.4 and the 5.10 kernel |
| Game | Chains of Olympus, US version (`UCUS98653`) |

### Speed

The same recorded session on each kernel, one run each, measured on 2026-12-13:

| | 4.4 kernel | 5.10 kernel |
|---|---|---|
| Opening movie | 29.5 fps | 29.5 fps |
| Gameplay after the movie | 23.2 fps | 24.9 fps |

The game itself runs at about 97 to 100% of its normal speed. When a scene is too heavy, the picture updates less often instead of the game slowing down. The heaviest fights are the slowest part, at about 18 fps when last measured (2026-12-12). The goal is a steady 30 fps.

### What works

- Transform, skinning and lighting on the graphics chip
- Drawing spread over several CPU threads
- Compiled shaders saved between launches, so only the first run pauses to build them
- Sound that stretches instead of crackling when a scene runs slow
- An on-screen frame rate and game speed display

### Known limits

- Heavy fights run below 30 fps. Preparing the drawing on the CPU is the bottleneck.
- Cloth on characters can occasionally flicker.
- Saving and loading work in a test that triggers the game's own save, but have not been checked at a real save point.

## Controls

The launcher uses PortMaster's controller mapping. Hold **Select + Start** for 2 seconds to quit.

## Building

You need your own copy of the game. The build also needs the game code generated from it with gow-psp-recomp, and the prebuilt upstream libraries. None of these are in this repository.

1. Prepare the disc image with `scripts/stage3/prepare-coo-iso.sh`, which uses an already-built upstream `gow_disc`. `scripts/stage3/prepare-coo-disc.py` converts the tested CSO dump to ISO first, if you need it.
2. Build the ARM64 binary on a PC with Docker, as described in [docker/arm64-build](docker/arm64-build/README.md).
3. Copy the binary to the handheld and adapt the paths in `scripts/stage5/launcher/`.

## What is in this repository

| Folder | Contents |
|---|---|
| `runtime/gles/` | The OpenGL ES renderer and the modified runtime |
| `docker/arm64-build/` | The ARM64 build for a PC |
| `scripts/stage5/` | The Ports launcher, and the replay, speed and comparison tools |
| `scripts/stage4/` | Checks for the runtime on its own |
| `scripts/stage3/` | Disc image preparation |
| `scripts/stage2/` | The first graphics and framebuffer probes |
| `scripts/probe-r36s.sh` | Records the handheld's hardware, firmware and runtime environment |

Some code names, file names and settings still start with `bifrost`, the project's earlier name.

Game images, extracted files, generated game code, saves and device logs are kept outside this repository.

## Credits

Project Aether builds on [gow-psp-recomp v1.6.0](https://github.com/DrummingBird1/gow-psp-recomp/tree/0eef207548ad1c4c537d79dd8ad0e6de3b6d280b). This project adds the OpenGL ES renderer, changes to the runtime for the R36S, an ARM64 build that runs on a PC, and the Ports launcher.

## License

The runtime in `runtime/gles/` includes modified files from gow-psp-recomp, licensed GPL-3.0-or-later. See [runtime/gles/LICENSE](runtime/gles/LICENSE) and [its README](runtime/gles/README.md).

*God of War* belongs to Sony Interactive Entertainment. This project is not affiliated with Sony, and it includes no game files.
