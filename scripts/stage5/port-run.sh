#!/bin/bash
# port-run.sh TAG END_FRAME GAME_ARGS...: the Ports script itself, as the menu starts it, stopped at END_FRAME
cd ~/.local/share/project-bifrost/coo-first-boot.bdG6Ku/live-gles.7nhfzf || exit 1
tag=$1 end=$2; shift 2
pgrep -x native-best >/dev/null && { echo "the game is being played"; exit 3; }
rm -f $tag.done $tag-frames.csv $tag-frames-run.txt
for i in $(seq 60); do [ "$(cat /sys/class/thermal/thermal_zone0/temp)" -le 66000 ] && break; sleep 5; done
export BIFROST_OSD=${BIFROST_OSD:-1}  # shown in tests; off by default in the port's settings.txt
export BIFROST_TEST_ARGS="--perf-csv $tag-frames.csv --record-input $tag-recorded.txt $*"
sudo -n systemctl stop emulationstation; sleep 2
trap 'sudo -n /usr/local/bin/perfnorm >/dev/null 2>&1; sudo -n systemctl start emulationstation; echo done >$tag.done' EXIT
sudo -n /usr/local/bin/perfmax performance /roms/ports/bench >/dev/null 2>&1
nice -n 0 bash "/roms/ports/Aether Chains of Olympus.sh" & sh=$!
p=; for i in $(seq 60); do p=$(pgrep -x native-best) && break; sleep .5; done
[ -n "$p" ] && sudo -n renice -n -19 -p $p >/dev/null
while kill -0 $p 2>/dev/null; do
  n=$(tail -n 2 $tag-frames.csv 2>/dev/null | head -n 1 | cut -d, -f1); case $n in ''|*[!0-9]*) n=0;; esac
  [ $n -ge $end ] && { kill -TERM $p; break; }; sleep 1
done
wait $sh; cp play.log $tag.log; cat live-gles.log | tail -3
