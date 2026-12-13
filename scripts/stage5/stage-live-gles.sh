#!/bin/bash
# Build Chains of Olympus with the GLES hardware renderer (runtime/gles/rt_gpu_gles.c) on the
# already-provisioned test R36S, check it headlessly, and point the test launcher at a run that
# replays the recorded menu input twice: GLES only (speed), then GLES and software together
# (frame comparisons). Usage: stage-live-gles.sh RT_GPU_GLES_C
set -eu
umask 077
export LC_ALL=C

backend_source=$1
root="$HOME/.local/share/project-bifrost"
stage="$root/coo-first-boot.bdG6Ku"
prior="$root/ge-rebuild.CeQYHJ"
source="$prior/source"
bundle="$prior/bundle"
sdl_include="$prior/include"
input="$stage/menu-source.1mdWBU/replay-input.txt"
trace="$stage/title-trace.fWEtBf"
launcher="/roms/ports/Bifrost Chains of Olympus Test.sh"
iso=/roms/ports/gow-psp-stage3/cache/chains-of-olympus.iso
test "$(git -C "$source" rev-parse HEAD)" = 0eef207548ad1c4c537d79dd8ad0e6de3b6d280b
test -r "$input" && test -r "$trace/rt_hle.o" && test -r "$trace/rt_gesoft.o"
set -- "$stage"/visible-link.*
test "$#" -eq 1 && test -r "$1/rt_audio.o"
visible=$1

work=$(mktemp -d "$stage/live-gles.XXXXXX")
printf 'build_dir=%s\n' "$work"
cp -- "$backend_source" "$work/rt_gpu_gles.c"
python3 - "$source/runtime/rt_host.c" "$work/rt_host.c" <<'PY'
from pathlib import Path
import sys

src, out = map(Path, sys.argv[1:])
text = src.read_text()
edits = [
    ('#include "rt_gpu.h"\n', '#include "rt_gpu.h"\nvoid rt_gpu_gles_prepare_window(void);\n'),
    ('    g_win = SDL_CreateWindow("God of War (PSP native port)", win_w, DISP_H * scale, SDL_WINDOW_RESIZABLE);',
     '    if (g_o.gpu) rt_gpu_gles_prepare_window();\n'
     '    g_win = SDL_CreateWindow("God of War (PSP native port)", win_w, DISP_H * scale,\n'
     '                             SDL_WINDOW_RESIZABLE | (g_o.gpu ? SDL_WINDOW_OPENGL : 0));'),
]
for old, new in edits:
    if text.count(old) != 1:
        raise SystemExit(f"rt_host.c: expected exactly one occurrence of {old!r}")
    text = text.replace(old, new)
out.write_text(text)
PY

flags="-std=c11 -O2 -fno-strict-aliasing -ffp-contract=off -pthread -DGOW_HAVE_SDL -I $sdl_include -I $source/runtime"
for name in rt_host rt_gpu_gles; do
    # shellcheck disable=SC2086
    timeout -k 3 120 cc $flags -Wall -c "$work/$name.c" -o "$work/$name.o" >"$work/$name.log" 2>&1 ||
        { tail -n 40 "$work/$name.log"; exit 1; }
done
grep -n 'warning' "$work/rt_gpu_gles.log" || true

set -- "$stage/objects/"*.o "$work/rt_host.o" "$work/rt_gpu_gles.o" "$visible/rt_audio.o" "$trace/rt_hle.o" "$trace/rt_gesoft.o"
while IFS= read -r item; do
    case "$item" in
        lib/lib*.a) set -- "$@" "$bundle/$item" ;;
        -lm|-lpthread) set -- "$@" "$item" ;;
        *) printf 'unexpected link input: %s\n' "$item" >&2; exit 1 ;;
    esac
done <"$bundle/link-inputs.txt"
timeout -k 3 120 cc -o "$work/native" "$@" -l:libSDL3.so.0.4.16 -lGLESv2 -l:libstdc++.so.6 \
    >"$work/link.log" 2>&1 || { tail -n 30 "$work/link.log"; exit 1; }
ldd "$work/native" >"$work/deps"
if grep -q 'not found' "$work/deps"; then cat "$work/deps"; exit 1; fi
nm "$work/native" | grep -q ' T rt_gpu_gles_prepare_window$'
if nm "$work/native" | grep -q ' T SDL_CreateGPUDevice'; then echo 'unexpected SDL GPU renderer linked' >&2; exit 1; fi

# headless: the software path still boots (the GLES renderer needs a window, so it is not used here)
mkdir "$work/save-check"
timeout -k 3 20 "$work/native" --disc "$iso" --image "$stage/generated/image.bin" --boot --ms0 "$work/save-check" \
    --renderer soft --max-frames 8 --wall-ms 12000 >"$work/boot-check.log" 2>&1 ||
    { tail -n 28 "$work/boot-check.log"; exit 1; }
grep -Fqx '[hle] unimplemented functions that were called: none' "$work/boot-check.log"

cat >"$work/run.sh" <<EOF
#!/bin/bash
# Two replays of the recorded menu input with the GLES renderer.
cd "$work" || exit 1
export MESA_SHADER_CACHE_DISABLE=true
printf 'live_gles_started=%s\n' "\$(date -Iseconds)"
rm -rf ms0-gpu ms0-both && mkdir ms0-gpu ms0-both
BIFROST_TRACE_WALL_MS=120000 timeout -k 8 140 stdbuf -oL -eL ./native --disc "$iso" --image "$stage/generated/image.bin" \\
    --ms0 ms0-gpu --boot --window --fullscreen --scale 1 --nearest --renderer gpu --skip-movies \\
    --input "$input" --cpu-ms 330000 --max-frames 944 --perf-csv gpu-frames.csv >gpu.log 2>&1
printf 'gpu_exit=%s\n' "\$?"
RT_GE_THREADS=3 BIFROST_TRACE_WALL_MS=150000 timeout -k 8 170 stdbuf -oL -eL ./native --disc "$iso" --image "$stage/generated/image.bin" \\
    --ms0 ms0-both --boot --window --fullscreen --scale 1 --nearest --renderer both --skip-movies \\
    --input "$input" --cpu-ms 330000 --max-frames 944 --gpu-compare-at 300,500,600,700,800,900,935 \\
    --perf-csv both-frames.csv >both.log 2>&1
printf 'both_exit=%s\n' "\$?"
printf 'live_gles_complete=yes\n'
EOF
chmod 700 "$work/run.sh"
bash -n "$work/run.sh"

cp -- "$launcher" "$work/previous-launcher.sh"
cat >"$work/launcher.sh" <<EOF
#!/bin/bash
# Local Bifrost test: Chains of Olympus with the GLES renderer (recorded menu input, two runs).
if [ -d /opt/system/Tools/PortMaster ]; then
    controlfolder=/opt/system/Tools/PortMaster
elif [ -d /opt/tools/PortMaster ]; then
    controlfolder=/opt/tools/PortMaster
else
    controlfolder=/roms/ports/PortMaster
fi
source "\$controlfolder/control.txt"
if [ -f "\$controlfolder/mod_\${CFW_NAME}.txt" ]; then
    source "\$controlfolder/mod_\${CFW_NAME}.txt"
fi
get_controls
if [ -n "\${sdl_controllerconfig:-}" ]; then
    export SDL_GAMECONTROLLERCONFIG="\$sdl_controllerconfig"
fi
pm_platform_helper "$work/native"
"$work/run.sh" >"$work/live-gles.log" 2>&1
pm_finish
EOF
bash -n "$work/launcher.sh"
systemctl is-active --quiet emulationstation
install -m 755 "$work/launcher.sh" "$launcher.new"
mv -f -- "$launcher.new" "$launcher"
sha256sum "$work/native" "$launcher"
printf 'staged=yes\n'
