#!/bin/bash
# Play Chains of Olympus with the GLES renderer. Hold Select+Start for 2 s to quit.
# BIFROST_TEST_ARGS: more game arguments, for tests that go through this launcher.
cd "/home/ark/.local/share/project-bifrost/coo-first-boot.bdG6Ku/live-gles.7nhfzf" || exit 1
export MESA_SHADER_CACHE_DISABLE=true
mkdir -p ms0-play
# GPU_CAP: a lower top clock for the graphics chip while playing (less heat, ~5% faster); put back on exit
gpu=$(ls -d /sys/class/devfreq/*gpu* 2>/dev/null | head -1)
# the chip's own top speed, not max_freq: heat protection lowers that one for a while
gpu_old=$(tr " " "\n" <"$gpu/available_frequencies" 2>/dev/null | sort -n | tail -1)
gpu_restore() { [ -n "$gpu_old" ] && echo "$gpu_old" | sudo -n tee "$gpu/max_freq" >/dev/null; }
if [ "${gpu_old:-0}" -gt 400000000 ]; then trap gpu_restore EXIT; trap "exit 143" TERM INT HUP; echo 400000000 | sudo -n tee "$gpu/max_freq" >/dev/null; fi
printf 'play_started=%s\n' "$(date -Iseconds)"
BIFROST_GE_THREAD=1 BIFROST_GL_THREAD=1 BIFROST_MULTITEX=1 BIFROST_PRESENT_THREAD=1 BIFROST_FLIP_VBLANKS=auto BIFROST_OSD=1 BIFROST_AUDIO_STRETCH=1 BIFROST_PROF=play-prof.txt stdbuf -oL -eL ./native-best --disc /roms/ports/gow-psp-stage3/cache/chains-of-olympus.iso --image "/home/ark/.local/share/project-bifrost/coo-first-boot.bdG6Ku/generated/image.bin"     --ms0 ms0-play --boot --window --fullscreen --scale 1 --nearest --renderer gpu     --perf-csv play-frames.csv --record-input play-input.txt $BIFROST_TEST_ARGS >play.log 2>&1
printf 'play_exit=%s\n' "$?"
