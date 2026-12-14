#!/bin/bash
# Makes the port folder (no game data in it): runs in an arm64 debian:trixie container, after docker/arm64-build/build.sh.
#   /work/in, /work/out: as for build.sh   /work/repo: this repository   /work/upstream: gow-psp-recomp   /work/pkg: the result
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive
apt-get update >/dev/null
apt-get install -y --no-install-recommends gcc-14 binutils tcc libc6-dev libstdc++-14-dev libgles-dev python3 >/dev/null
R=/work/in/.local/share/project-bifrost
A=/work/pkg/aether-coo; L=/usr/lib/aarch64-linux-gnu; G=/usr/lib/gcc/aarch64-linux-gnu/14
rm -rf /work/pkg/*; mkdir -p $A/{gamedata,textures,lib,runtime,tools/bin,tools/lib,setup/recomp,setup/include,setup/include-gcc,setup/include-tcc,licenses}
cp "/work/repo/port/launcher/Aether Chains of Olympus.sh" /work/pkg/
cp /work/repo/port/launcher/play.sh /work/repo/port/ui/{logo.png,RussoOne-Regular.ttf} $A/
cp /work/repo/port/launcher/{settings-default,controls}.txt $A/setup/
cp /work/repo/runtime/gles/roboto-LICENSE.txt $A/licenses/Roboto-Apache-2.0.txt
cp /work/repo/port/setup/{setup.sh,translate.py,hot-functions.txt} $A/setup/
cp /work/repo/port/setup/include/*.h $A/setup/include/
cp /work/upstream/recomp/{allegrex,emitc,pspelf}.py /work/upstream/recomp/runtime_funcs.json $A/setup/recomp/
cp /work/upstream/re/out/recomp/UCUS98653_EBOOT.BIN.recomp.json $A/setup/UCUS98653.recomp.json
cp /work/upstream/re/out/psp_nids_ppsspp.tsv $A/setup/psp_nids.tsv
cp $R/coo-first-boot.bdG6Ku/inl-include/psp_rt.h $A/setup/include-gcc/
# tcc inlines neither functions nor memcpy: its guest memory access is plain macros
python3 - $A/setup/include-gcc/psp_rt.h $A/setup/include-tcc/psp_rt.h <<'PY'
import sys
s = open(sys.argv[1]).read()
a = s.index("static inline __attribute__((always_inline)) uint8_t *rt_ptr"); b = s.index("static inline uint32_t rt_lwl")
open(sys.argv[2], "w").write(s[:a] + """#define rt_ptr(a) (rt_mem + ((a) & RT_ADDR_MASK))
#define rt_r32(a) (*(uint32_t *)rt_ptr(a))
#define rt_r16(a) ((uint32_t)*(uint16_t *)rt_ptr(a))
#define rt_r8(a) ((uint32_t)*rt_ptr(a))
#define rt_w32(a, v) ((void)(*(uint32_t *)rt_ptr(a) = (v)))
#define rt_w16(a, v) ((void)(*(uint16_t *)rt_ptr(a) = (uint16_t)(v)))
#define rt_w8(a, v) ((void)(*rt_ptr(a) = (uint8_t)(v)))

""" + s[b:])
PY
# build tools, started through their own loader and libraries
cp -L /usr/libexec/gcc/aarch64-linux-gnu/14/cc1 /usr/bin/as /usr/bin/ld.bfd /usr/bin/tcc $A/tools/bin/
cp /work/tools-in/gow_disc $A/tools/bin/
for f in $A/tools/bin/*; do ldd "$f" | awk '/=> \//{print $3}'; done | sort -u | xargs -I{} cp -L {} $A/tools/lib/
cp -L /lib/ld-linux-aarch64.so.1 $A/tools/lib/
# the runtime's objects and the libraries to link against
cp /work/out/rt/{rt_host,rt_gpu_gles,gl_proxy,bifrost_timeline,bifrost_prof,rt_audio-r36s,rt_stretch,rt_hle-r36s,rt_gesoft-r36s,rt_thread-r36s,rt_ge,rt_vfpu,rt_sas,rt_mpeg-r36s,rt_frames-r36s,bifrost_runinfo}.o $A/runtime/
cp $R/ge-rebuild.CeQYHJ/bundle/lib/*.a $A/runtime/
cp $L/{crt1,crti,crtn}.o $L/libc_nonshared.a $G/{crtbegin.o,crtend.o,libgcc.a} $A/runtime/
cp -L $L/{libc.so.6,libm.so.6,libgcc_s.so.1,libstdc++.so.6,libGLESv2.so.2} $A/runtime/
cp /work/in/usr/lib/aarch64-linux-gnu/libSDL3.so.0.4.16 $A/lib/libSDL3.so.0
# a .a with the same members as a replaced object is searched last, as in build.sh
libs=$(while IFS= read -r i; do case "$i" in lib/lib*.a) echo "${i#lib/}";; esac; done <$R/ge-rebuild.CeQYHJ/bundle/link-inputs.txt | tr '\n' ' ')
objs=$(cd $A/runtime && ls rt_*.o gl_proxy.o bifrost_*.o | tr '\n' ' ')
echo "-dynamic-linker /lib/ld-linux-aarch64.so.1 --hash-style=gnu --eh-frame-hdr --allow-shlib-undefined -z noexecstack --strip-debug crt1.o crti.o crtbegin.o @GAME@ $objs $libs ../lib/libSDL3.so.0 libGLESv2.so.2 libstdc++.so.6 libm.so.6 libgcc.a libgcc_s.so.1 libc.so.6 libc_nonshared.a libgcc.a crtend.o crtn.o" >$A/runtime/link.rsp
aarch64-linux-gnu-gcc-14 -O2 -I $R/ge-rebuild.CeQYHJ/include /work/repo/port/ui/setup-ui.c -o $A/setup-ui $A/lib/libSDL3.so.0 -lm -Wl,--allow-shlib-undefined
cp /work/upstream/LICENSE $A/licenses/gow-psp-recomp-GPL-3.0.txt
cp /work/repo/port/ui/RussoOne-OFL.txt $A/licenses/
for p in gcc-14 binutils tcc libc6 libgmp10 libmpfr6 libmpc3 libisl23 libzstd1 zlib1g; do [ -f /usr/share/doc/$p/copyright ] && cp -L /usr/share/doc/$p/copyright $A/licenses/$p.txt; done
echo "Put your own God of War: Chains of Olympus ISO (US version, UCUS98653) in this folder." >$A/gamedata/README.txt
cat >$A/textures/README.txt <<'T'
HD textures (optional). Put a PPSSPP texture pack for UCUS98653 here: its textures.ini and the folders next to it,
or the whole UCUS98653 folder. The game uses it the next time it starts. Empty this folder to go back to the
game's own textures. Only packs with .png or .dds (DXT5) files and "hash = quick" work.
A .aether file made with tools/hdpack from Project Aether's source loads faster and is used first.
T
cat $A/setup/{translate.py,hot-functions.txt,UCUS98653.recomp.json,recomp/*,include/*,include-gcc/*,include-tcc/*} $A/tools/bin/{cc1,tcc} | sha256sum | cut -c1-16 >$A/setup/CODE_VERSION
(cd $A && find . -type f ! -name VERSION | sort | xargs sha256sum | sha256sum | cut -c1-16 >/tmp/v && mv /tmp/v VERSION)
chmod +x /work/pkg/*.sh $A/*.sh $A/setup/*.sh $A/setup-ui $A/tools/bin/* $A/tools/lib/ld-linux-aarch64.so.1
du -sh $A $A/*
