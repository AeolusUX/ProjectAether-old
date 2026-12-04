#include "vram.h"
#include <stdlib.h>
#include <string.h>

static bool rgba8(const BifrostTarget *target)
{
    return target && target->framebuffer && target->color && target->desc.format == BIFROST_RGBA8888;
}

static bool fits(const BifrostTarget *target, BifrostRect rect)
{
    return rect.x >= 0 && rect.y >= 0 && rect.w > 0 && rect.h > 0 &&
           (uint64_t)rect.x + rect.w <= target->desc.width &&
           (uint64_t)rect.y + rect.h <= target->desc.height;
}

bool bifrost_vram_upload_rgba8(const BifrostTarget *target, BifrostRect rect,
                              const uint8_t *guest, size_t pitch)
{
    if (!rgba8(target) || !guest || !fits(target, rect) || (size_t)rect.w > SIZE_MAX / 4 ||
        pitch < (size_t)rect.w * 4 || (size_t)rect.h > SIZE_MAX / ((size_t)rect.w * 4) ||
        (size_t)(rect.h - 1) > (SIZE_MAX - (size_t)rect.w * 4) / pitch)
        return false;
    size_t row_size = (size_t)rect.w * 4;
    uint8_t *flipped = malloc(row_size * (size_t)rect.h);
    if (!flipped) return false;
    for (int row = 0; row < rect.h; ++row)
        memcpy(flipped + (size_t)(rect.h-1-row) * row_size, guest + (size_t)row * pitch, row_size);
    glBindTexture(GL_TEXTURE_2D, target->color);
    glTexSubImage2D(GL_TEXTURE_2D, 0, rect.x, (int)target->desc.height-rect.y-rect.h,
                    rect.w, rect.h, GL_RGBA, GL_UNSIGNED_BYTE, flipped);
    free(flipped);
    return true;
}

static void read_rows(const BifrostTarget *target, int x, int y, uint8_t *guest, size_t words)
{
    unsigned stride = target->desc.pitch / 4;
    while (words) {
        size_t row_words = stride - (unsigned)x;
        if (row_words > words) row_words = words;
        if ((unsigned)x < target->desc.width) {
            size_t visible = target->desc.width - (unsigned)x;
            if (visible > row_words) visible = row_words;
            glReadPixels(x, (int)target->desc.height-1-y, (GLsizei)visible, 1, GL_RGBA, GL_UNSIGNED_BYTE, guest);
        }
        guest += row_words * 4;
        words -= row_words;
        x = 0;
        ++y;
    }
}

bool bifrost_vram_read_rgba8(const BifrostTarget *target, int x, int y,
                            uint8_t *guest, size_t bytes)
{
    if (!rgba8(target) || !guest || !bytes || bytes % 4 || !fits(target, (BifrostRect){x,y,1,1}))
        return false;
    unsigned stride = target->desc.pitch / 4;
    uint64_t available = ((uint64_t)(target->desc.height-y) * stride - (unsigned)x) * 4;
    if (bytes > available) return false;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, target->framebuffer);
    size_t words = bytes / 4;
    size_t rows = ((uint64_t)(unsigned)x + words - 1) / stride + 1;
    if (rows == 1 || (uint64_t)rows * target->desc.width * 4 > 1024 * 1024) {
        read_rows(target, x, y, guest, words);
        return true;
    }

    // Batch the visible part of a multi-row span into one synchronous read.
    // Scatter only requested words back into guest memory, preserving pitch padding.
    const size_t row_size = (size_t)target->desc.width * 4;
    const size_t staging_size = row_size * rows;
    uint8_t small[4096];
    uint8_t *staging = staging_size <= sizeof small ? small : malloc(staging_size);
    if (!staging) {
        read_rows(target, x, y, guest, words);
        return true;
    }
    glReadPixels(0, (int)target->desc.height-y-(int)rows, (GLsizei)target->desc.width, (GLsizei)rows,
                 GL_RGBA, GL_UNSIGNED_BYTE, staging);
    for (size_t row = 0; row < rows; ++row) {
        size_t span = stride - (unsigned)x;
        if (span > words) span = words;
        size_t visible = target->desc.width - (unsigned)x;
        if (visible > span) visible = span;
        memcpy(guest, staging + (rows-1-row)*row_size + (size_t)x*4, visible*4);
        guest += span*4;
        words -= span;
        x = 0;
    }
    if (staging != small) free(staging);
    return true;
}

static void blit(const BifrostTarget *source, BifrostRect rect, BifrostTarget *destination, int x, int y)
{
    int source_top = (int)source->desc.height - rect.y;
    int destination_top = (int)destination->desc.height - y;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, source->framebuffer);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, destination->framebuffer);
    glBlitFramebuffer(rect.x, source_top-rect.h, rect.x+rect.w, source_top,
                      x, destination_top-rect.h, x+rect.w, destination_top, GL_COLOR_BUFFER_BIT, GL_NEAREST);
}

bool bifrost_vram_snapshot(const BifrostTarget *source, BifrostTarget *scratch)
{
    if (!rgba8(source) || !rgba8(scratch) || source->framebuffer == scratch->framebuffer ||
        source->desc.width != scratch->desc.width || source->desc.height != scratch->desc.height)
        return false;
    GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
    glDisable(GL_SCISSOR_TEST);
    blit(source, (BifrostRect){0,0,(int)source->desc.width,(int)source->desc.height}, scratch, 0, 0);
    if (scissor) glEnable(GL_SCISSOR_TEST);
    return true;
}

bool bifrost_vram_copy(const BifrostTarget *source, BifrostRect rect,
                       BifrostTarget *destination, int x, int y, BifrostTarget *scratch)
{
    if (!rgba8(source) || !rgba8(destination) || !fits(source, rect) ||
        !fits(destination, (BifrostRect){x,y,rect.w,rect.h}))
        return false;
    bool alias = source->framebuffer == destination->framebuffer;
    if (alias && (!rgba8(scratch) || scratch->framebuffer == source->framebuffer ||
                  !fits(scratch, (BifrostRect){0,0,rect.w,rect.h})))
        return false;
    GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
    glDisable(GL_SCISSOR_TEST);
    if (alias) {
        // GoW's software GE copies top to bottom. A downward overlap observes
        // earlier writes, so copy only bands whose source rows are still intact.
        bool overlap_x = x < rect.x + rect.w && rect.x < x + rect.w;
        int delta = y - rect.y;
        int step = overlap_x && delta > 0 && delta < rect.h ? delta : rect.h;
        for (int row = 0; row < rect.h;) {
            int height = rect.h - row < step ? rect.h - row : step;
            blit(source, (BifrostRect){rect.x,rect.y+row,rect.w,height}, scratch, 0, 0);
            blit(scratch, (BifrostRect){0,0,rect.w,height}, destination, x, y+row);
            row += height;
        }
    } else {
        blit(source, rect, destination, x, y);
    }
    if (scissor) glEnable(GL_SCISSOR_TEST);
    return true;
}
