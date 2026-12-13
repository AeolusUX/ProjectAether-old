#!/bin/bash
# First launch: builds the game's program from the player's own ISO. setup.sh PORT_DIR
# Writes "PERCENT<tab>TEXT" to build/status for the setup screen; "done" or "failed<tab>REASON" at the end.
# Can be stopped at any time: the next run continues with the files that are missing.
port=$1; cd "$port" || exit 1
set -o pipefail
export LC_ALL=C.UTF-8 port
T=$port/tools; B=$port/build; export T B
mkdir -p "$B/src" "$B/obj"
status() { printf '%s\t%s\n' "$1" "$2" >"$B/status.tmp" && mv -f "$B/status.tmp" "$B/status"; }
fail() { echo "FAILED: $1"; status failed "$1"; exit 1; }
tool() { local t=$1; shift; "$T/lib/ld-linux-aarch64.so.1" --library-path "$T/lib" "$T/bin/$t" "$@"; }
export -f tool
SECONDS=0
say() { echo "[$SECONDS s] $*"; }

# follow TEXT FROM TO TOTAL COUNT_COMMAND: runs until the background job $! ends, moving the percentage on
follow() {
  local job=$! text=$1 from=$2 to=$3 total=$4 n; shift 4
  while kill -0 $job 2>/dev/null; do
    n=$("$@" | wc -l); status $((from + (to - from) * n / total)) "$text"; sleep 1
  done
  wait $job
}
count() { ls "$B/obj" 2>/dev/null | grep "^$1_.*\.o$"; }

# building heats the chip more than playing does: a lower top clock meanwhile, put back at the end
cpu=/sys/devices/system/cpu/cpu0/cpufreq
cpu_old=$(cat $cpu/scaling_max_freq 2>/dev/null)
cpu_restore() { echo "$cpu_old" | sudo -n tee $cpu/scaling_max_freq >/dev/null 2>&1; }
if [ "${cpu_old:-0}" -gt 1008000 ] && grep -qw 1008000 $cpu/scaling_available_frequencies 2>/dev/null; then
  trap cpu_restore EXIT; trap "exit 143" TERM INT HUP
  echo 1008000 | sudo -n tee $cpu/scaling_max_freq >/dev/null 2>&1
fi

status 0 "Looking for your game"
free=$(df -Pm "$port" | awk 'NR==2 {print $4}')
[ "$free" -ge 250 ] || fail "Not enough free space: 250 MB are needed, $free MB are free."
command -v python3 >/dev/null || fail "Python 3 is missing on this system."
iso=
found=
shopt -s nullglob nocaseglob
for f in gamedata/*.iso gamedata/*.chd; do
  found=$f
  if [ "$(tool gow_disc --disc "$f" --id 2>/dev/null)" = UCUS98653 ]; then iso=$f; break; fi
done
if [ -z "$iso" ]; then
  [ -n "$found" ] && fail "That is not the US version of Chains of Olympus (UCUS98653)."
  cso=(gamedata/*.cso); [ ${#cso[@]} -gt 0 ] && fail "CSO files do not work yet. Please convert yours to ISO."
  fail "No game found. Put your Chains of Olympus ISO (US) in ports/aether-coo/gamedata."
fi
shopt -u nullglob nocaseglob
say "game: $iso"

# the objects stay valid until the translation itself changes: an update of the port only links again
code=$(cat setup/CODE_VERSION)
if [ "$(cat "$B/code-version" 2>/dev/null)" != "$code" ]; then
  rm -rf "$B/src" "$B/obj" "$B/translated" "$B/image.bin"; mkdir -p "$B/src" "$B/obj"
  echo "$code" >"$B/code-version"
fi

total_files=48
if [ ! -f "$B/compiled" ]; then
  if [ ! -f "$B/translated" ]; then
    status 2 "Reading the game's program"
    tool gow_disc --disc "$iso" --decrypt-eboot "$B/UCUS98653_EBOOT.BIN" || fail "The ISO could not be read. Is it damaged?"
    : >"$B/translate.progress"
    python3 -I setup/translate.py --elf "$B/UCUS98653_EBOOT.BIN" --ghidra setup/UCUS98653.recomp.json \
      --nids setup/psp_nids.tsv --hot setup/hot-functions.txt --recomp setup/recomp --out "$B/src" --progress "$B/translate.progress" &
    follow "Translating the game" 3 30 $total_files cat "$B/translate.progress" || fail "Translating the game failed."
    mv -f "$B/src/image.bin" "$B/image.bin"; rm -f "$B/UCUS98653_EBOOT.BIN"
    touch "$B/translated"; say "translated"
  fi
  fast() { # everything but the busiest functions
    b=$(basename "$1" .c); [ -f "$B/obj/$b.o" ] && return
    tool tcc -nostdinc -c -I setup/include-tcc -I setup/include -I "$B/src" "$1" -o "$B/obj/$b.tmp" && mv -f "$B/obj/$b.tmp" "$B/obj/$b.o"
  }
  full() { # the busiest functions, fully optimised
    b=$(basename "$1" .c); [ -f "$B/obj/$b.o" ] && return
    tool cc1 -quiet -nostdinc -std=c11 -O1 -mcpu=cortex-a35 -fno-strict-aliasing -ffp-contract=off -fno-pie -w \
      -I setup/include-gcc -I setup/include -I "$B/src" "$1" -o "$B/obj/$b.s" &&
      tool as "$B/obj/$b.s" -o "$B/obj/$b.tmp" && rm -f "$B/obj/$b.s" && mv -f "$B/obj/$b.tmp" "$B/obj/$b.o"
  }
  export -f fast full
  ls "$B"/src/cold_*.c "$B/src/stubs.c" "$B/src/table.c" "$B/src/module_info.c" | xargs -d '\n' -P 3 -I{} bash -c 'fast "$1"' _ {} &
  follow "Building the game (1 of 2)" 30 35 32 count cold || fail "Building the game failed."
  say "fast part built"
  # three at a time: kinder to the chip's temperature and to memory than all four cores
  ls -S "$B"/src/hot_*.c | xargs -d '\n' -P 3 -I{} bash -c 'full "$1"' _ {} &
  follow "Building the game (2 of 2)" 35 97 16 count hot || fail "Building the game failed."
  say "optimised part built"
  touch "$B/compiled"; rm -rf "$B/src" "$B/translate.progress"
fi

status 97 "Putting it together"
(cd runtime && tool ld.bfd -o "$B/aether-coo.tmp" $(sed "s#@GAME@#$B/obj/*.o#" link.rsp)) || fail "Putting the game together failed."
chmod +x "$B/aether-coo.tmp" && mv -f "$B/aether-coo.tmp" "$B/aether-coo" && cp VERSION "$B/version" || fail "The game could not be saved. Is the card full?"
sync
say "ready"
status done "Ready"
