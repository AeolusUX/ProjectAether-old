#!/bin/sh
# Compile and run only the synthetic fixture from the staged bundle.
set -eu
bundle=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
work=$(mktemp -d /tmp/bifrost-runtime.XXXXXX)
trap 'rm -rf -- "$work"' EXIT
trap 'exit 1' HUP INT TERM
cd "$bundle"

python3 -B make-smoke-fixture.py make "$work"
python3 -B recomp/recomp.py --elf "$work/BIFROST.elf" --ghidra "$work/functions.json" \
    --nids "$work/nids.tsv" --out "$work/generated" --all
set --
for src in "$work"/generated/*.c; do
    obj="$work/$(basename "$src" .c).o"
    cc -std=c11 -O2 -fno-strict-aliasing -ffp-contract=off -I include -c "$src" -o "$obj"
    set -- "$@" "$obj"
done
while IFS= read -r input; do
    case "$input" in
        lib/lib*.a|-lm|-lpthread) set -- "$@" "$input" ;;
        *) printf 'unexpected link input: %s\n' "$input" >&2; exit 1 ;;
    esac
done < link-inputs.txt
cc -o "$work/smoke" "$@" -l:libstdc++.so.6
if command -v ldd >/dev/null 2>&1; then ldd "$work/smoke"; fi
"$work/smoke" --image "$work/generated/image.bin" --difftest "$work/cases.bin" "$work/results.bin"
python3 -B make-smoke-fixture.py check "$work/results.bin"
"$work/smoke" --vfpu-selftest
printf 'isolated_bundle=PASS\n'
