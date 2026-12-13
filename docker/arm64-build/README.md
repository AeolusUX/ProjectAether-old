# R36S cross-build (Debian trixie arm64)

Builds the native Chains of Olympus binary for the R36S on a PC in about a minute (the same
full rebuild takes about 45 minutes on the handheld). The image is Debian 13 trixie, the same
release as dArkOS4Clone, so glibc (2.41) and the GLES dispatch library match the device.

## Inputs (not in this repository)

`bifrost-build/in` next to this repository holds what the build needs from the handheld: the
upstream runtime and bundle libraries, the game's generated code (made from your own copy of the
game, so it is never committed), the prebuilt upstream libraries, and `libSDL3.so.0.4.16`.
They were copied from `~/.local/share/project-bifrost` on the device with tar over SSH.

## Build

```sh
docker build -t bifrost-arm64-build docker/arm64-build
docker run --rm -v <bifrost-build>/in:/work/in -v <this repo>:/work/repo -v <bifrost-build>/out:/work/out \
    bifrost-arm64-build bash /work/repo/docker/arm64-build/build.sh
```

The binary is `out/native-best`. Copy it to the device's `live-gles.7nhfzf` folder; the Ports
launcher (`scripts/stage5/launcher`) runs `native-best` there. Only changed sources are recompiled.

If compiling or linking fails, `build.sh` prints the error and exits 1, and an existing
`out/native-best` is left as it was: the link goes to a temporary file that replaces the output only
when it succeeded. `EXTRA_CFLAGS=-DPX_CHECK_PRODUCER` builds a binary that reports GL calls recorded
by more than one thread.

## Measured runs on the handheld

- `scripts/stage5/replay-run.sh TAG BINARY INPUT [END_FRAME]`: one replay with the caller's BIFROST settings.
- `scripts/stage5/port-run.sh TAG END_FRAME GAME_ARGS...`: the same through the Ports launcher.
- `scripts/stage5/compare-runs.py phases CSV`: startup, movie, gameplay and stalls reported apart.
- `scripts/stage5/compare-runs.py compare FROM TO CSV...`: refuses runs whose input or game state differs
  (record them with `BIFROST_FLIP_VBLANKS=2`; automatic pacing changes the game state between runs).
