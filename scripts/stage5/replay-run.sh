#!/bin/bash
# On the R36S: replay-run.sh TAG BINARY INPUT [END_FRAME] [GAME ARGS...]
# One measured run under the conditions the menu gives a port (menu stopped, perfmax, nice -19).
# Settings come from the caller's BIFROST_* environment; GPU_MAX=HZ lowers the GPU's top clock for
# the run (never above 520 MHz). Leaves TAG-frames.csv, TAG-frames-run.txt (binary and input SHA-256,
# settings in effect, where it ended), TAG.log and TAG.done.
w=${BIFROST_RUN_DIR:-/home/ark/.local/share/project-bifrost/coo-first-boot.bdG6Ku/live-gles.7nhfzf}
cd "$w" || exit 1
tag=$1 bin=$2 input=$3 end=${4:-0}
if [ $# -lt 3 ] || [ ! -x "$bin" ] || [ ! -f "$input" ]; then
  echo "usage: $0 TAG BINARY INPUT [END_FRAME] [GAME ARGS...]"; exit 2
fi
shift 3; [ $# -gt 0 ] && shift
export BIFROST_OSD=${BIFROST_OSD:-1}  # tests show the frame rate, as it costs a little time too
if pgrep -x native-best >/dev/null; then echo "the game is being played: not started"; exit 3; fi
gpu=$(ls -d /sys/class/devfreq/*gpu* | head -1)
if [ "${GPU_MAX:-0}" -gt 520000000 ]; then echo "GPU_MAX is above 520 MHz"; exit 2; fi
temp() { cat /sys/class/thermal/thermal_zone0/temp; }
pid=
restore() {
  [ -n "$pid" ] && kill -KILL $pid 2>/dev/null
  [ -n "${GPU_MAX:-}" ] && echo 520000000 | sudo -n tee $gpu/max_freq >/dev/null
  sudo -n /usr/local/bin/perfnorm >/dev/null 2>&1
  sudo -n systemctl start emulationstation
  echo done >"$tag.done"
}
trap restore EXIT
rm -f "$tag.done" "$tag-frames.csv" "$tag-frames-run.txt"
# start no hotter than 66 C: runs compare, and the chip gets a rest
for i in $(seq 90); do [ "$(temp)" -le 66000 ] && break; sleep 5; done
t0=$(temp)
sudo -n systemctl stop emulationstation
sleep 2
sudo -n /usr/local/bin/perfmax performance /roms/ports/bench >/dev/null 2>&1
[ -n "${GPU_MAX:-}" ] && echo "$GPU_MAX" | sudo -n tee $gpu/max_freq >/dev/null
rm -rf ms0-replay; mkdir -p ms0-replay
./$bin --disc /roms/ports/gow-psp-stage3/cache/chains-of-olympus.iso --image "$w/../generated/image.bin" \
  --ms0 ms0-replay --boot --window --fullscreen --scale 1 --nearest --renderer gpu \
  --perf-csv "$tag-frames.csv" --input "$input" "$@" >"$tag.log" 2>&1 &
pid=$!
sudo -n renice -n -19 -p $pid >/dev/null 2>&1
while kill -0 $pid 2>/dev/null; do
  n=$(tail -n 2 "$tag-frames.csv" 2>/dev/null | head -n 1 | cut -d, -f1)
  case $n in ''|*[!0-9]*) n=0;; esac
  if [ "$end" -gt 0 ] && [ "$n" -ge "$end" ]; then
    kill -TERM $pid  # a shell's background job ignores INT; the game closes cleanly on TERM
    for i in $(seq 60); do kill -0 $pid 2>/dev/null || break; sleep 0.5; done
    kill -KILL $pid 2>/dev/null
    break
  fi
  sleep 1
done
wait $pid
echo "exit=$?" >>"$tag.log"
pid=
{ echo "[conditions]"; echo "temperature_start=$t0"; echo "temperature_end=$(temp)"; echo "gpu_max_hz=$(cat $gpu/max_freq)"; } >>"$tag-frames-run.txt"
