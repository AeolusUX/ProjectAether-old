/* the window's thread (BIFROST_PRESENT_THREAD, gl_proxy.c). Include after the GL headers. */
#pragma once
/* what draws the window: the program (its vertex shader needs no buffers), its uniforms, the sampler, the swap interval */
typedef struct { GLuint prog, sampler, osd_sampler, smooth; GLint u_src, u_size; int interval; } PxWindow;
/* one frame: the texture (0: black), viewport, source rectangle, texture size */
typedef struct { GLuint tex; int vp[4]; float src[4], size[2]; } PxPresent;
int px_presenting(void);
void px_present(const PxPresent *p);
/* builds a program on the shader thread: 0 when there is none, or no room. *state: 1 waiting, 2 built, 3 failed */
typedef int (*PxBuild)(const char *vs, const char *fs, const char *path, uint64_t key);
int px_build(PxBuild fn, const char *vs, const char *fs, const char *path, uint64_t key, int *state);
/* wakes the GL thread for the calls recorded so far */
void px_kick(void);
/* fence i (0..7) marks the GL work so far; the wait returns when the GPU has done it (at once when never set) */
void px_vertex_wait(uint64_t seq);  /* the calls after it use vertices up to this job of the vertex thread */
void px_fence(int i);
void px_fence_wait(int i);
