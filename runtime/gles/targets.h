#ifndef BIFROST_GLES_TARGETS_H
#define BIFROST_GLES_TARGETS_H

#include <GLES3/gl3.h>
#include <stdbool.h>
#include <stdint.h>

enum BifrostColorFormat { BIFROST_RGB565, BIFROST_RGBA5551, BIFROST_RGBA4444, BIFROST_RGBA8888 };

typedef struct {
    uint32_t address, pitch, width, height;
    enum BifrostColorFormat format;
    bool has_stencil;
} BifrostTargetDesc;

typedef struct {
    BifrostTargetDesc desc;
    GLuint framebuffer, color, depth_stencil;
    uint64_t last_write;
} BifrostTarget;

typedef struct {
    BifrostTarget entries[12];
    unsigned count;
    uint64_t write_sequence;
    bool use_gles;
} BifrostTargets;

/* Zero-initialize the pool; set use_gles with a current context to allocate GL objects. */
BifrostTarget *bifrost_target_get(BifrostTargets *pool, BifrostTargetDesc desc);
BifrostTarget *bifrost_target_find(BifrostTargets *pool, uint32_t address, uint32_t pitch,
                                   unsigned bytes_per_pixel, int *x, int *y);
void bifrost_target_written(BifrostTargets *pool, BifrostTarget *target);
void bifrost_targets_destroy(BifrostTargets *pool);
bool bifrost_scratch_create(BifrostTarget *target, uint32_t width, uint32_t height);
void bifrost_target_destroy(BifrostTarget *target);

#endif
