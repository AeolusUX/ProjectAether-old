#!/bin/bash
# Project Bifrost: builds the R36S game binary inside bifrost-arm64-build (see Dockerfile).
#   /work/in    inputs copied from the handheld (scripts/stage5/pull-build-inputs.sh): upstream
#               runtime, bundle libraries, the game's generated code (never committed), libSDL3
#   /work/repo  this repository (runtime/gles sources)
#   /work/out   objects and the binary (native-best)
# Only changed sources are recompiled.
set -euo pipefail
CC=aarch64-linux-gnu-gcc
R=/work/in/.local/share/project-bifrost
S=$R/coo-first-boot.bdG6Ku
G=/work/repo/runtime/gles
O=/work/out
mkdir -p $O/gen $O/rt
JOBS=${JOBS:-$(nproc)}

# the game's generated code, with the guest memory helpers force-inlined (inl-include)
GEN_F="-std=c11 -O2 -mcpu=cortex-a35 -fno-strict-aliasing -ffp-contract=off -I $S/inl-include -I $S/generated"
export CC GEN_F O S
ls $S/generated/*.c | xargs -P "$JOBS" -I{} sh -c '
  b=$(basename {} .c); o=$O/gen/$b.o
  if [ ! -f "$o" ] || [ {} -nt "$o" ]; then $CC $GEN_F -c {} -o "$o.tmp" && mv "$o.tmp" "$o" && echo "compiled $b"; fi'

# the R36S runtime files of this repository
F="-std=c11 -O3 -mcpu=cortex-a35 -fno-strict-aliasing -pthread -DGOW_HAVE_SDL ${EXTRA_CFLAGS:-} -I $G -I $R/ge-rebuild.CeQYHJ/include -I $R/ge-rebuild.CeQYHJ/source/runtime"
#
# PGO=gen builds with instrumentation (objects in out/pgo, binary out/native-gen): run it on the
# handheld with GCOV_PREFIX set, copy the .gcda files to out/pgo, and the next normal build uses them.
# The upstream files named here are rebuilt for the Cortex-A35 too; the rest comes from the bundle.
PGO=${PGO:-}
U=$R/ge-rebuild.CeQYHJ/source/runtime
D=$O/rt; OUT=$O/native-best
if [ "$PGO" = gen ]; then D=$O/pgo; OUT=$O/native-gen; mkdir -p $D; fi
for src in rt_gpu_gles gl_proxy bifrost_timeline rt_audio-r36s rt_stretch rt_gesoft-r36s rt_hle-r36s rt_thread-r36s bifrost_prof rt_ge rt_vfpu rt_sas rt_mpeg-r36s rt_frames-r36s bifrost_runinfo rt_host; do
    o=$D/$src.o; c=$G/$src.c; [ -f "$c" ] || c=$U/$src.c
    P=
    case $src in rt_gpu_gles|gl_proxy|rt_gesoft-r36s|rt_ge|rt_vfpu|rt_sas|rt_mpeg-r36s)
        if [ "$PGO" = gen ]; then P="-fprofile-generate -fprofile-update=atomic"
        elif [ -f $O/pgo/$src.gcda ]; then P="-fprofile-use=$O/pgo/$src.gcda -fprofile-partial-training -Wno-missing-profile -Wno-coverage-mismatch"; fi;;
    esac
    if [ ! -f "$o" ] || [ "$c" -nt "$o" ] || [ -n "$(find $G -name '*.h' -newer "$o" -o -name '*.inc' -newer "$o")" ] || { [ "$PGO" != gen ] && [ $O/pgo/$src.gcda -nt "$o" ]; }; then
        rm -f "$o"
        if ! $CC $F $P -c "$c" -o "$o" 2> "$D/$src.err"; then cat "$D/$src.err"; echo "FAILED: $src" >&2; exit 1; fi
        grep -E "warning: implicit" "$D/$src.err" || true
        echo "compiled $src${P:+ (profile)}"
    fi
done

# link: the generated objects, this repository's runtime, the prebuilt audio object,
# and the upstream bundle libraries
set -- $O/gen/*.o $D/rt_host.o $D/rt_gpu_gles.o $D/gl_proxy.o $D/bifrost_timeline.o $D/bifrost_prof.o $D/rt_audio-r36s.o $D/rt_stretch.o \
       $D/rt_hle-r36s.o $D/rt_gesoft-r36s.o $D/rt_thread-r36s.o $D/rt_ge.o $D/rt_vfpu.o $D/rt_sas.o $D/rt_mpeg-r36s.o $D/rt_frames-r36s.o $D/bifrost_runinfo.o
while IFS= read -r item; do case "$item" in lib/lib*.a) set -- "$@" "$R/ge-rebuild.CeQYHJ/bundle/$item";; *) set -- "$@" "$item";; esac; done \
    < $R/ge-rebuild.CeQYHJ/bundle/link-inputs.txt
mkdir -p $O/sdl && cp -u /work/in/usr/lib/aarch64-linux-gnu/libSDL3.so.0.4.16 $O/sdl/
# into a temporary file: a failed link keeps the binary there was, and fails the build
TMP=$OUT.new.$$
trap 'rm -f "$TMP"' EXIT
if ! $CC $([ "$PGO" = gen ] && echo -fprofile-generate) -o "$TMP" "$@" ${EXTRA_LINK:-} -L $O/sdl -l:libSDL3.so.0.4.16 -lGLESv2 -l:libstdc++.so.6 -ldl -lm -pthread 2> "$D/link.err"; then
    cat "$D/link.err" >&2
    echo "FAILED: link ($OUT was not replaced)" >&2
    exit 1
fi
grep -v "dynsym local" "$D/link.err" >&2 || true  # only known warnings there
mv -f "$TMP" "$OUT"
ls -la "$OUT"
sha256sum "$OUT"
