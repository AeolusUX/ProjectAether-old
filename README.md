<p align="center">
  <img src="assets/project-bifrost.png" alt="Project Bifrost logo" width="720">
</p>

# Project Bifrost

An experimental native ARM64 handheld port of the God of War PSP recompilation for the R36S running dArkOS. The first target is the US ISO of Chains of Olympus (`UCUS98653`).

>**Not an official PortMaster port.** Project Bifrost is independent. It is not affiliated with, endorsed by, or distributed through PortMaster. It uses PortMaster's launcher conventions and controller mapping via >`control.txt` to start from the handheld's **Ports** menu. Please report Project Bifrost problems in [this repository's issue tracker](https://github.com/AeolusUX/ProjectBifrost/issues).

The project uses the pinned [gow-psp-recomp v1.6.0 source](https://github.com/DrummingBird1/gow-psp-recomp/tree/0eef207548ad1c4c537d79dd8ad0e6de3b6d280b). On the tested dArkOS4Clone build, the Mali-G31 passed GLES 3.2 presentation and framebuffer tests. The ARM64 disc tool built on the handheld and validated the ISO. The game runtime is still in development.

- `scripts/probe-r36s.sh` records the hardware, firmware and runtime environment.
- `scripts/stage2/` contains the Ports graphics and framebuffer probes.
- `scripts/stage3/prepare-coo-iso.sh` uses an already-built upstream `gow_disc` to prepare a local input from the player's ISO.
- `scripts/stage3/prepare-coo-disc.py` is a separate helper for converting the tested CSO dump to ISO.
- `runtime/gles/` contains the OpenGL ES renderer and the modified runtime for the R36S.
- `docker/arm64-build/` builds the game binary on a PC. The generated game code it needs is not included.
- `scripts/stage5/` contains the Ports launcher and the replay and comparison tools.

Game images, extracted files, locally generated code, and device logs are kept outside this repository.
