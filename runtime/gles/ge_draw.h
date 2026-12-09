#ifndef BIFROST_GLES_GE_DRAW_H
#define BIFROST_GLES_GE_DRAW_H

#include "rt_gpu.h"
#include "targets.h"

typedef enum {
    BIFROST_GE_DRAW_SUPPORTED,
    BIFROST_GE_DRAW_TARGET,
    BIFROST_GE_DRAW_TEXTURE,
    BIFROST_GE_DRAW_MASK,
    BIFROST_GE_DRAW_BLEND,
    BIFROST_GE_DRAW_STATE,
    BIFROST_GE_DRAW_STATUS_COUNT
} BifrostGeDrawStatus;

typedef struct {
    GLuint program, vao, vertices, sampler;
    GLint target_size, state, fog_color, depth_range, render_texture;
} BifrostGeDraw;

/* Classifies decoded state without touching GLES. */
BifrostGeDrawStatus bifrost_ge_draw_status(const GpuDraw *draw);

/* Zero-initialize the renderer and use a current GLES 3 context. */
bool bifrost_ge_draw_init(BifrostGeDraw *renderer);
void bifrost_ge_draw_destroy(BifrostGeDraw *renderer);

/* A decoded texture uses guest row order. Set render_texture for a GLES
 * framebuffer texture. The caller owns depth initialization and all aliases.
 * This draw changes GL bindings and raster state. */
bool bifrost_ge_draw(BifrostGeDraw *renderer, const BifrostTarget *target,
                     GLuint texture, bool render_texture, const GpuDraw *draw,
                     const GpuVertex *vertices, uint32_t count);

#endif
