#!/bin/sh
# Use the built upstream ARM64 tool with the verified US Chains of Olympus ISO.
set -eu
umask 077

if [ "$#" -ne 3 ]; then
    printf 'usage: %s GOW_DISC INPUT_ISO PRIVATE_WORK_DIR\n' "$0" >&2
    exit 2
fi

tool=$1
iso=$2
work=$3
if [ ! -x "$tool" ] || [ ! -f "$iso" ]; then
    printf 'The pinned disc tool and a readable ISO are required.\n' >&2
    exit 1
fi
disc_id=$("$tool" --disc "$iso" --id)
if [ "$disc_id" != UCUS98653 ]; then
    printf 'Expected the US Chains of Olympus ISO (UCUS98653).\n' >&2
    exit 1
fi

mkdir -p "$work"
output=$work/UCUS98653_EBOOT.BIN
if [ -e "$output" ] || [ -L "$output" ]; then
    printf 'The private work directory already contains an EBOOT.\n' >&2
    exit 1
fi

partial=$(mktemp "$work/.eboot.XXXXXX")
trap 'rm -f -- "$partial"' EXIT
trap 'exit 1' HUP INT TERM
"$tool" --disc "$iso" --decrypt-eboot "$partial"
header=$(LC_ALL=C readelf -h "$partial")
if ! printf '%s\n' "$header" | grep -Eq 'Class:[[:space:]]+ELF32' ||
   ! printf '%s\n' "$header" | grep -Eq 'Data:.*little endian' ||
   ! printf '%s\n' "$header" | grep -Eq 'Machine:.*MIPS'; then
    printf 'Prepared executable is not a 32-bit little-endian MIPS ELF.\n' >&2
    exit 1
fi
mv -n "$partial" "$output"
test ! -e "$partial"
printf 'disc_id=%s\n' "$disc_id"
printf 'eboot_bytes=%s\n' "$(stat -c %s "$output")"
printf 'eboot_sha256=%s\n' "$(sha256sum "$output" | cut -d ' ' -f 1)"
