#!/bin/sh
# Build the synthetic GE-to-GLES probe on the tested dArkOS ARM64 target.
set -eu

if [ "$#" -ne 4 ]; then
    printf 'usage: %s PINNED_GOW_SOURCE HEADLESS_BUNDLE SDL_INCLUDE NEW_OUTPUT\n' "$0" >&2
    exit 2
fi

source_dir=$1
bundle=$2
sdl_include=$3
output=$4
script_dir=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
backend="$script_dir/../../runtime/gles"
if [ "$(git -C "$source_dir" rev-parse HEAD)" != 0eef207548ad1c4c537d79dd8ad0e6de3b6d280b ]; then
    printf 'Expected the pinned GoW v1.6.0 source checkout.\n' >&2
    exit 1
fi
if [ ! -r "$sdl_include/SDL3/SDL.h" ] || [ -e "$output" ] || [ -L "$output" ]; then
    printf 'SDL3 headers and an unused output path are required.\n' >&2
    exit 1
fi

temporary=$(mktemp "$output.XXXXXX")
fixture=$(mktemp -d)
trap 'rm -f -- "$temporary"; rm -rf -- "$fixture"' EXIT
trap 'exit 1' HUP INT TERM
python3 -B "$script_dir/../stage4/make-smoke-fixture.py" ge "$fixture"
python3 -B "$source_dir/recomp/recomp.py" --elf "$fixture/BIFROST.elf" --ghidra "$fixture/functions.json" \
    --nids "$fixture/nids.tsv" --out "$fixture/generated" --all
set --
while IFS= read -r input; do
    case "$input" in
        lib/lib*.a) set -- "$@" "$bundle/$input" ;;
        -lm|-lpthread) set -- "$@" "$input" ;;
        *) printf 'unexpected link input: %s\n' "$input" >&2; exit 1 ;;
    esac
done < "$bundle/link-inputs.txt"
cc -std=c11 -O2 -Wall -Wextra -Werror -I "$sdl_include" -I "$source_dir/runtime" -I "$backend" \
    "$script_dir/gles-ge-probe.c" "$backend/targets.c" "$backend/vram.c" \
    "$fixture/generated/"*.c \
    -Wl,--wrap=rt_gpu_draw,--wrap=rt_gpu_texture_resident,--wrap=rt_gpu_texture_upload \
    -Wl,--wrap=rt_gpu_texture_is_target,--wrap=rt_gpu_memory_written,--wrap=rt_gpu_sync_span \
    -Wl,--wrap=rt_gpu_transfer_begin,--wrap=rt_gpu_transfer_end \
    "$@" -l:libSDL3.so.0.4.16 -lGLESv2 -l:libstdc++.so.6 -o "$temporary"
chmod +x "$temporary"
timeout -k 2 8 "$temporary" --reference-only
mv -n -- "$temporary" "$output"
test ! -e "$temporary"
sha256sum "$output"
