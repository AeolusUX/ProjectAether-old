#!/bin/bash
# Sets the game up if it is new or the port was updated, then plays it. Select+Start quits.
# BIFROST_TEST_ARGS: more game arguments, for tests. BIFROST_OSD=1 or 0: the frame rate display, whatever settings.txt says.
cd "$(dirname "$0")" || exit 1
port=$PWD
mkdir -p save gamedata build textures
# the player's settings: made from the defaults when missing, so an update leaves them alone
[ -f settings.txt ] || cp setup/settings-default.txt settings.txt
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
[ -f play.log ] && mv -f play.log play.log.old
iso=
for f in gamedata/*.[iI][sS][oO] gamedata/*.[cC][hH][dD]; do [ -f "$f" ] && iso=$f && break; done
# on the R36S (RK3326), a lower top clock for the graphics chip while playing (less heat, ~5% faster); put back on exit
gpu=$(ls -d /sys/class/devfreq/*gpu* 2>/dev/null | head -1)
gpu_old=$(tr " " "\n" <"$gpu/available_frequencies" 2>/dev/null | sort -n | tail -1)
gpu_restore() { [ -n "$gpu_old" ] && echo "$gpu_old" | sudo -n tee "$gpu/max_freq" >/dev/null; }
if grep -qa rk3326 /proc/device-tree/compatible && [ "${gpu_old:-0}" -gt 400000000 ]; then trap gpu_restore EXIT; trap "exit 143" TERM INT HUP; echo 400000000 | sudo -n tee "$gpu/max_freq" >/dev/null; fi
BIFROST_GE_THREAD=1 BIFROST_GL_THREAD=1 BIFROST_MULTITEX=1 BIFROST_PRESENT_THREAD=1 BIFROST_FLIP_VBLANKS=auto \
BIFROST_SETTINGS=settings.txt BIFROST_AUDIO_STRETCH=1 BIFROST_HD=textures ./build/aether-coo --disc "$iso" --image build/image.bin --ms0 save \
  --boot --window --fullscreen --scale 1 --nearest --renderer gpu --controls setup/controls.txt $BIFROST_TEST_ARGS >play.log 2>&1
echo "play_exit=$?" >>play.log
