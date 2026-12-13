# run on the handheld: adds the 400 MHz GPU cap to run.sh
cd ~/.local/share/project-bifrost/coo-first-boot.bdG6Ku/live-gles.7nhfzf || exit 1
pgrep -x native-best >/dev/null && { echo PLAYING; exit 3; }
grep -q available_frequencies run.sh && { echo "already there"; exit 0; }
[ -f run.sh.prev4 ] || cp -p run.sh run.sh.prev4
awk '/^printf .play_started/ {
  print "# GPU_CAP: a lower top clock for the graphics chip while playing (less heat, ~5% faster); put back on exit"
  print "gpu=$(ls -d /sys/class/devfreq/*gpu* 2>/dev/null | head -1)"
  print "# the chip'\''s own top speed, not max_freq: heat protection lowers that one for a while"
  print "gpu_old=$(tr \" \" \"\\n\" <\"$gpu/available_frequencies\" 2>/dev/null | sort -n | tail -1)"
  print "gpu_restore() { [ -n \"$gpu_old\" ] && echo \"$gpu_old\" | sudo -n tee \"$gpu/max_freq\" >/dev/null; }"
  print "if [ \"${gpu_old:-0}\" -gt 400000000 ]; then trap gpu_restore EXIT; trap \"exit 143\" TERM INT HUP; echo 400000000 | sudo -n tee \"$gpu/max_freq\" >/dev/null; fi"
} {print}' run.sh.prev4 > run.sh.new && bash -n run.sh.new && chmod +x run.sh.new && mv run.sh.new run.sh && sed -n 5,16p run.sh | cut -c1-170
