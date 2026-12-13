# R36S runtime (OpenGL ES)

The files named `rt_*` (except `rt_gpu_gles.c`, `rt_gpu_hw.h` and `rt_stretch.*`) are modified copies of the runtime of
[gow-psp-recomp v1.6.0](https://github.com/DrummingBird1/gow-psp-recomp/tree/0eef207548ad1c4c537d79dd8ad0e6de3b6d280b),
which is licensed GPL-3.0-or-later. Its licence is in `LICENSE` in this folder.

`gl_proxy.h` and `gl_proxy_gen.inc` are generated: after a change to `gl_proxy.spec` run
`perl gen_gl_proxy.pl gl_proxy.spec gl_proxy.h gl_proxy_gen.inc`.
