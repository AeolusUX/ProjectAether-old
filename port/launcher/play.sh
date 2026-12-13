#!/bin/bash
# Sets the game up if it is new or the port was updated, then plays it. Hold Select+Start for 2 s to quit.
# BIFROST_TEST_ARGS: more game arguments, for tests.
cd "$(dirname "$0")" || exit 1
port=$PWD
mkdir -p save gamedata build
export LD_LIBRARY_PATH="$port/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" MESA_SHADER_CACHE_DISABLE=true
if [ ! -x build/aether-coo ] || ! cmp -s VERSION build/version; then
  rm -f build/status
  setsid bash setup/setup.sh "$port" >setup.log 2>&1 & pid=$!
  ./setup-ui build/status $pid >>setup-ui.log 2>&1; ui=$?
  # no screen: the setup still runs to its end
  [ $ui = 3 ] && wait $pid
  if [ $ui = 2 ]; then kill -TERM -- -$pid 2>/dev/null; fi
  if [ $ui = 1 ] || [ $ui = 2 ] || ! cmp -s VERSION build/version; then exit 1; fi
fi
iso=
for f in gamedata/*.[iI][sS][oO] gamedata/*.[cC][hH][dD]; do [ -f "$f" ] && iso=$f && break; done
# a lower top clock for the graphics chip while playing (less heat, ~5% faster); put back on exit
gpu=$(ls -d /sys/class/devfreq/*gpu* 2>/dev/null | head -1)
gpu_old=$(tr " " "\n" <"$gpu/available_frequencies" 2>/dev/null | sort -n | tail -1)
gpu_restore() { [ -n "$gpu_old" ] && echo "$gpu_old" | sudo -n tee "$gpu/max_freq" >/dev/null; }
if [ "${gpu_old:-0}" -gt 400000000 ]; then trap gpu_restore EXIT; trap "exit 143" TERM INT HUP; echo 400000000 | sudo -n tee "$gpu/max_freq" >/dev/null; fi
BIFROST_GE_THREAD=1 BIFROST_GL_THREAD=1 BIFROST_MULTITEX=1 BIFROST_PRESENT_THREAD=1 BIFROST_FLIP_VBLANKS=auto \
BIFROST_OSD=1 BIFROST_AUDIO_STRETCH=1 ./build/aether-coo --disc "$iso" --image build/image.bin --ms0 save \
  --boot --window --fullscreen --scale 1 --nearest --renderer gpu $BIFROST_TEST_ARGS >play.log 2>&1
echo "play_exit=$?" >>play.log
