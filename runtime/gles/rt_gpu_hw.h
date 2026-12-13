/* Project Aether: hardware transform and lighting for the GLES renderer (the way PPSSPP draws).
 * rt_gesoft.c decodes the PSP vertices of a 3D draw into model-space floats and hands them over
 * untransformed, with one block of per-draw parameters (matrices, bones, lights, material); the
 * vertex shader in rt_gpu_gles.c skins, transforms, lights and projects them. Draws with the same
 * fixed-function state still go to the GPU together: each vertex carries its draw's index into
 * the parameter blocks. */
#ifndef RT_GPU_HW_H
#define RT_GPU_HW_H
#include <stdint.h>
#include "rt_gpu.h"

typedef struct {
    float pos[3], nrm[3], uv[2];
    uint8_t col[4];
    uint16_t w[8]; /* skinning weights x 32768 (0 past the draw's bone count) */
    float id;     /* filled in by rt_gpu_draw_hw */
} GpuHwVertex;

/* vec4s in one draw's parameter block; the layout is in rt_gesoft.c gpu_hw_params and the
 * vertex shader of rt_gpu_gles.c */
#define GPU_HW_BLOCK 80

/* 1 when the hardware transform program built (rt_gpu_draw_hw can be used) */
int rt_gpu_hw_ready(void);

/* a draw's vertices as they are in PSP memory: rt_gesoft's format description and the first one */
typedef struct { const void *fmt; const uint8_t *p; } GpuHwSrc;

/* The vertex thread (rt_gesoft-r36s.c): decodes the vertices of hardware draws straight into the mapped
 * buffers, beside the list thread. The GL thread waits for a batch's vertices before it draws the batch, and
 * a list is done (the game may then change its vertices) only when all of its vertices are decoded.
 * BIFROST_VERTEX_THREAD=0: the list thread decodes them itself. */
int bifrost_vd_on(void);
void bifrost_vd_decode(const GpuHwSrc *s, uint32_t nv, GpuHwVertex *out, float id);      /* here and now */
uint64_t bifrost_vd_submit(const GpuHwSrc *s, uint32_t nv, GpuHwVertex *out, float id);  /* list thread only; its number */
void bifrost_vd_kick(void);
enum { VD_LIST, VD_GL };                                                                /* who waits */
void bifrost_vd_wait(uint64_t seq, int who);                                             /* for this one and all before */
void bifrost_vd_wait_all(void);                                                          /* list thread only: at the end of a list */
void bifrost_vd_report(void);

/* cull: 0 off, 1 keep counter-clockwise (PSP screen order), 2 keep clockwise.
 * idx: n_idx indices into v (a triangle list). */
void rt_gpu_draw_hw(const GpuDraw *d, int cull, const float *params, uint32_t nvec, const GpuHwSrc *v, uint32_t nv,
                    const uint32_t *idx, uint32_t n_idx);

#endif
