#ifndef BIFROST_GLES_VRAM_H
#define BIFROST_GLES_VRAM_H

#include "targets.h"
#include <stddef.h>

typedef struct { int x, y, w, h; } BifrostRect;

/* Coordinates use a top-left origin. Guest row padding is not part of a target.
 * Operations require a current context and can change framebuffer/texture bindings. */
bool bifrost_vram_upload_rgba8(const BifrostTarget *target, BifrostRect rect,
                              const uint8_t *guest, size_t pitch);
bool bifrost_vram_upload_rgb565(const BifrostTarget *target, BifrostRect rect,
                               const uint8_t *guest, size_t pitch);
bool bifrost_vram_read_rgba8(const BifrostTarget *target, int x, int y,
                            uint8_t *guest, size_t bytes);
bool bifrost_vram_snapshot(const BifrostTarget *source, BifrostTarget *scratch);
bool bifrost_vram_copy(const BifrostTarget *source, BifrostRect rect,
                       BifrostTarget *destination, int x, int y, BifrostTarget *scratch);

#endif
