#include "targets.h"
#include <stddef.h>
#include <string.h>

static unsigned pixel_bytes(enum BifrostColorFormat format)
{
    return format == BIFROST_RGBA8888 ? 4 : 2;
}

static bool desc_valid(BifrostTargetDesc desc)
{
    if ((unsigned)desc.format > BIFROST_RGBA8888 || !desc.width || !desc.height ||
        desc.width > INT32_MAX || desc.height > INT32_MAX)
        return false;
    unsigned bpp = pixel_bytes(desc.format);
    return !(desc.address % bpp) && !(desc.pitch % bpp) && desc.pitch / bpp >= desc.width &&
           (uint64_t)desc.address + (uint64_t)desc.pitch * desc.height <= (uint64_t)UINT32_MAX + 1;
}

static bool same_desc(BifrostTargetDesc a, BifrostTargetDesc b)
{
    return a.address == b.address && a.pitch == b.pitch && a.width == b.width &&
           a.height == b.height && a.format == b.format && a.has_stencil == b.has_stencil;
}

void bifrost_target_destroy(BifrostTarget *target)
{
    if (target->depth_stencil) glDeleteRenderbuffers(1, &target->depth_stencil);
    if (target->color) glDeleteTextures(1, &target->color);
    if (target->framebuffer) glDeleteFramebuffers(1, &target->framebuffer);
    memset(target, 0, sizeof *target);
}

static bool allocate_target(BifrostTarget *target)
{
    static const GLenum formats[] = {GL_RGB565, GL_RGB5_A1, GL_RGBA4, GL_RGBA8};
    BifrostTargetDesc desc = target->desc;
    GLint draw, read, texture, renderbuffer;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
    glGetIntegerv(GL_RENDERBUFFER_BINDING, &renderbuffer);
    glGenFramebuffers(1, &target->framebuffer);
    glGenTextures(1, &target->color);
    glBindTexture(GL_TEXTURE_2D, target->color);
    glTexStorage2D(GL_TEXTURE_2D, 1, formats[desc.format], desc.width, desc.height);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, target->framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target->color, 0);
    if (desc.has_stencil) {
        glGenRenderbuffers(1, &target->depth_stencil);
        glBindRenderbuffer(GL_RENDERBUFFER, target->depth_stencil);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, desc.width, desc.height);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER,
                                  target->depth_stencil);
    }
    bool ok = target->framebuffer && target->color && (!desc.has_stencil || target->depth_stencil) &&
              glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    if (ok) {
        // Use these known values for a new target without changing the caller's clear values.
        GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
        GLboolean color_mask[4];
        GLint stencil_front, stencil_back;
        glGetBooleanv(GL_COLOR_WRITEMASK, color_mask);
        glGetIntegerv(GL_STENCIL_WRITEMASK, &stencil_front);
        glGetIntegerv(GL_STENCIL_BACK_WRITEMASK, &stencil_back);
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        const GLfloat black[4] = {0};
        glClearBufferfv(GL_COLOR, 0, black);
        if (desc.has_stencil) {
            const GLint zero[1] = {0};
            glStencilMask(0xff);
            glClearBufferiv(GL_STENCIL, 0, zero);
            glStencilMaskSeparate(GL_FRONT, stencil_front);
            glStencilMaskSeparate(GL_BACK, stencil_back);
        }
        glColorMask(color_mask[0], color_mask[1], color_mask[2], color_mask[3]);
        if (scissor) glEnable(GL_SCISSOR_TEST);
    }
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)draw);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)read);
    glBindTexture(GL_TEXTURE_2D, (GLuint)texture);
    glBindRenderbuffer(GL_RENDERBUFFER, (GLuint)renderbuffer);
    if (!ok) bifrost_target_destroy(target);
    return ok;
}

BifrostTarget *bifrost_target_get(BifrostTargets *pool, BifrostTargetDesc desc)
{
    if (!desc_valid(desc)) return NULL;
    for (unsigned i = 0; i < pool->count; ++i)
        if (same_desc(pool->entries[i].desc, desc)) return &pool->entries[i];
    if (pool->count == sizeof pool->entries / sizeof pool->entries[0]) return NULL;
    BifrostTarget *target = &pool->entries[pool->count];
    target->desc = desc;
    if (pool->use_gles && !allocate_target(target)) return NULL;
    ++pool->count;
    return target;
}

BifrostTarget *bifrost_target_find(BifrostTargets *pool, uint32_t address, uint32_t pitch,
                                   unsigned bytes_per_pixel, int *x, int *y)
{
    BifrostTarget *latest = NULL;
    for (unsigned i = 0; i < pool->count; ++i) {
        BifrostTarget *target = &pool->entries[i];
        const BifrostTargetDesc *desc = &target->desc;
        if (!target->last_write || (latest && target->last_write <= latest->last_write) ||
            (pitch && pitch != desc->pitch) || bytes_per_pixel != pixel_bytes(desc->format) ||
            address < desc->address)
            continue;
        uint32_t offset = address - desc->address;
        uint32_t row = offset / desc->pitch, column = (offset % desc->pitch) / bytes_per_pixel;
        if (row >= desc->height || column >= desc->width || offset % bytes_per_pixel) continue;
        latest = target;
        if (x) *x = (int)column;
        if (y) *y = (int)row;
    }
    return latest;
}

void bifrost_target_written(BifrostTargets *pool, BifrostTarget *target)
{
    target->last_write = ++pool->write_sequence;
}

void bifrost_targets_destroy(BifrostTargets *pool)
{
    for (unsigned i = 0; i < pool->count; ++i)
        bifrost_target_destroy(&pool->entries[i]);
    memset(pool, 0, sizeof *pool);
}

bool bifrost_scratch_create(BifrostTarget *target, uint32_t width, uint32_t height)
{
    if (width > UINT32_MAX / 4) return false;
    target->desc = (BifrostTargetDesc){0, width * 4, width, height, BIFROST_RGBA8888, false};
    return desc_valid(target->desc) && allocate_target(target);
}
