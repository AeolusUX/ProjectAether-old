#ifndef BIFROST_MENU_TRACE_H
#define BIFROST_MENU_TRACE_H

#include "rt_gpu.h"

/* Local diagnostic format. Capture and replay use the same pinned runtime ABI. */
enum {
    TRACE_MAGIC = 0x31465442, TRACE_VRAM_BASE = 0x04000000, TRACE_VRAM_BYTES = 0x200000,
    TRACE_WIDTH = 480, TRACE_HEIGHT = 272, TRACE_MAX_BYTES = 128 * 1024 * 1024,
    TRACE_MAX_TEXTURES = 4096
};
enum { TRACE_DRAW = 1, TRACE_TEXTURE, TRACE_WRITE, TRACE_DRAW_WITH_SOURCE,
       TRACE_SURFACE_BEGIN, TRACE_SURFACE_END, TRACE_CHAIN_BEGIN,
       TRACE_CHAIN_END, TRACE_CHAIN_RETURN, TRACE_CHAIN_FINAL };

typedef struct {
    uint32_t magic, frame, address, stride, format, events, reference_offset;
} MenuTrace;

typedef struct { uint32_t type, bytes; } MenuEvent;
typedef struct { GpuDraw state; uint32_t vertices; } MenuDraw;
typedef struct { uint64_t key; uint32_t width, height; } MenuTexture;
typedef struct {
    uint32_t address, pitch, width, height, format, swizzled;
} MenuTextureSource;
typedef struct { MenuDraw draw; MenuTextureSource source; } MenuDrawWithSource;
typedef struct { uint32_t address, pitch, width, height, format; } MenuSurface;
/* Writes carry packed rows. Address is the clipped-to-VRAM first byte. */
typedef struct { uint32_t address, pitch, row_bytes, rows; } MenuWrite;

#endif
