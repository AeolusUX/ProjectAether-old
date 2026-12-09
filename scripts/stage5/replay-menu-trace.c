#include "menu-trace.h"
#include "ge_draw.h"
#include "vram.h"
#include <SDL3/SDL.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint64_t key;
    GLuint name;
    unsigned width, height;
    uint8_t *pixels;
} ReplayTexture;
typedef struct {
    MenuTrace menu;
    BifrostTargetDesc view;
    BifrostTargetDesc other_view;
    BifrostGeDraw renderer;
    BifrostTargets targets;
    BifrostTarget *target;
    BifrostTarget *other_target;
    GLuint depth_texture;
    uint32_t depth_address, depth_stride;
    ReplayTexture textures[TRACE_MAX_TEXTURES];
    unsigned texture_count, display_draws, offscreen_draws, rendered, other_depth, display_writes;
    unsigned rejected[BIFROST_GE_DRAW_STATUS_COUNT], depth_writes, partial_color_writes;
    unsigned decoded_sources, possible_feedback, feedback_from_view;
    bool check, surface_started, surface_done;
    bool chain, second_active, second_done, return_active, chain_done;
    unsigned chain_to_second, chain_to_first;
    uint8_t aliased[TRACE_WIDTH * TRACE_HEIGHT];
    uint8_t initial[TRACE_VRAM_BYTES], reference[TRACE_VRAM_BYTES];
} Replay;

static bool vram_span(uint32_t address, uint64_t size)
{
    return address >= TRACE_VRAM_BASE &&
           (uint64_t)address + size <= TRACE_VRAM_BASE + TRACE_VRAM_BYTES;
}

static bool read_bytes(FILE *file, void *dest, size_t bytes)
{
    return fread(dest, 1, bytes, file) == bytes;
}

static bool read_trace_header(FILE *file, Replay *r)
{
    MenuTrace *m = &r->menu;
    if (fseek(file, 0, SEEK_END) != 0) return false;
    const long length = ftell(file);
    const size_t start = sizeof *m + TRACE_VRAM_BYTES;
    if (length == -1 || (uint64_t)length > TRACE_MAX_BYTES || fseek(file, 0, SEEK_SET) != 0 ||
        !read_bytes(file, m, sizeof *m) || m->magic != TRACE_MAGIC || m->reference_offset < start ||
        (uint64_t)m->reference_offset + TRACE_VRAM_BYTES != (uint64_t)length ||
        !m->frame || !m->events || m->events > (m->reference_offset - start) / sizeof(MenuEvent) ||
        m->format != BIFROST_RGBA8888 || m->stride < TRACE_WIDTH || m->stride > 2048 ||
        !vram_span(m->address, ((TRACE_HEIGHT - 1u) * m->stride + TRACE_WIDTH) * 4u))
        return false;
    return read_bytes(file, r->initial, sizeof r->initial) &&
           fseek(file, m->reference_offset, SEEK_SET) == 0 &&
           read_bytes(file, r->reference, sizeof r->reference) &&
           fseek(file, (long)start, SEEK_SET) == 0;
}

static bool add_texture(Replay *r, const void *payload, size_t bytes)
{
    MenuTexture tex;
    if (bytes < sizeof tex || r->texture_count == TRACE_MAX_TEXTURES) return false;
    memcpy(&tex, payload, sizeof tex);
    if (!tex.width || !tex.height || tex.width > 512 || tex.height > 512 ||
        bytes != sizeof tex + (size_t)tex.width * tex.height * 4)
        return false;
    ReplayTexture *entry = &r->textures[r->texture_count++];
    entry->key = tex.key;
    entry->width = tex.width;
    entry->height = tex.height;
    if (r->chain && ((tex.width == 64 && tex.height == 64) || (tex.width == 32 && tex.height == 32))) {
        entry->pixels = malloc(bytes - sizeof tex);
        if (!entry->pixels) return false;
        memcpy(entry->pixels, (const uint8_t *)payload + sizeof tex, bytes - sizeof tex);
    }
    if (r->check) return true;
    glGenTextures(1, &entry->name);
    if (!entry->name) return false;
    glBindTexture(GL_TEXTURE_2D, entry->name);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)tex.width, (GLsizei)tex.height, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, (const uint8_t *)payload + sizeof tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    return glGetError() == GL_NO_ERROR;
}

static const ReplayTexture *find_texture(const Replay *r, uint64_t key)
{
    for (unsigned i = 0; i < r->texture_count; ++i)
        if (r->textures[i].key == key) return &r->textures[i];
    return NULL;
}

static void expand_rgb565(uint8_t rgba[4], const uint8_t *source)
{
    const uint16_t v = source[0] | (uint16_t)source[1] << 8;
    const unsigned red = v & 31u, green = (v >> 5) & 63u, blue = v >> 11;
    rgba[0] = (uint8_t)((red << 3) | (red >> 2));
    rgba[1] = (uint8_t)((green << 2) | (green >> 4));
    rgba[2] = (uint8_t)((blue << 3) | (blue >> 2));
    rgba[3] = 255;
}

static bool source_matches(const MenuTextureSource *s, const BifrostTargetDesc *desc)
{
    return s && !s->swizzled && s->address == desc->address && s->pitch == desc->pitch &&
           s->width == desc->width && s->height == desc->height && s->format == desc->format;
}

static bool captured_texture_matches(const Replay *r, const ReplayTexture *tex, const BifrostTargetDesc *desc)
{
    if (!tex || !tex->pixels || tex->width != desc->width || tex->height != desc->height) return false;
    const uint8_t *base = r->reference + (desc->address - TRACE_VRAM_BASE);
    for (unsigned y = 0; y < desc->height; ++y) {
        for (unsigned x = 0; x < desc->width; ++x) {
            uint8_t rgba[4];
            expand_rgb565(rgba, base + (size_t)y * desc->pitch + x * 2u);
            if (memcmp(rgba, tex->pixels + ((size_t)y * tex->width + x) * 4u, sizeof rgba)) return false;
        }
    }
    return true;
}

static bool seed_depth(Replay *r, uint32_t address, uint32_t stride)
{
    if (r->view.format != BIFROST_RGBA8888 || stride < TRACE_WIDTH || stride > 2048 ||
        !vram_span(address, ((TRACE_HEIGHT - 1u) * stride + TRACE_WIDTH) * 2u))
        return false;

    r->depth_address = address;
    r->depth_stride = stride;
    if (r->check) return true;
    uint32_t *pixels = malloc(TRACE_WIDTH * TRACE_HEIGHT * sizeof *pixels);
    if (!pixels) return false;
    const uint8_t *depth = r->initial + (address - TRACE_VRAM_BASE);
    const uint8_t *color = r->initial + (r->menu.address - TRACE_VRAM_BASE);
    for (unsigned y = 0; y < TRACE_HEIGHT; ++y) {
        for (unsigned x = 0; x < TRACE_WIDTH; ++x) {
            uint16_t z;
            memcpy(&z, depth + 2u * (y * stride + x), sizeof z);
            const uint32_t depth24 = (uint32_t)z * 256u + (z >> 8);
            const uint32_t alpha = color[4u * (y * r->menu.stride + x) + 3u];
            pixels[(TRACE_HEIGHT - 1 - y) * TRACE_WIDTH + x] = (depth24 << 8) | alpha;
        }
    }
    glGenTextures(1, &r->depth_texture);
    glBindTexture(GL_TEXTURE_2D, r->depth_texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH24_STENCIL8, TRACE_WIDTH, TRACE_HEIGHT, 0,
                 GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, pixels);
    free(pixels);
    glBindFramebuffer(GL_FRAMEBUFFER, r->target->framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT,
                           GL_TEXTURE_2D, r->depth_texture, 0);
    return r->depth_texture && glGetError() == GL_NO_ERROR &&
           glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
}

/* Mark pixels possibly touched by another layout. Geometry bounds intersected
 * with its scissor are conservative because depth and coverage can reject pixels. */
static void mark_aliases(Replay *r, const MenuDraw *draw, const GpuVertex *vertices)
{
    const GpuDraw *d = &draw->state;
    const unsigned bpp = d->fb_fmt == BIFROST_RGBA8888 ? 4 : 2;
    if (r->view.format != BIFROST_RGB565 || !d->fb_stride ||
        (d->mask_rgb == 0xffffff && !d->write_alpha &&
         (!d->stest || !(d->sfail || d->zfail || d->zpass)))) return;

    float left = vertices[0].x, right = left, top = vertices[0].y, bottom = top;
    for (uint32_t i = 1; i < draw->vertices; ++i) {
        left = fminf(left, vertices[i].x);
        right = fmaxf(right, vertices[i].x);
        top = fminf(top, vertices[i].y);
        bottom = fmaxf(bottom, vertices[i].y);
    }
    left = fmaxf(fmaxf(0, d->sx1), left - 1);
    top = fmaxf(fmaxf(0, d->sy1), top - 1);
    right = fminf(fminf(d->fb_stride, (float)d->sx2 + 1), right + 1);
    bottom = fminf(fminf(1024, (float)d->sy2 + 1), bottom + 1);
    if (!(left < right && top < bottom)) return;

    for (unsigned y = (unsigned)floorf(top); y < (unsigned)ceilf(bottom); ++y) {
        const uint64_t row = d->fb_addr + (uint64_t)y * d->fb_stride * bpp;
        const uint64_t start = row + (unsigned)floorf(left) * bpp;
        const uint64_t end = row + (unsigned)ceilf(right) * bpp;
        for (unsigned view_y = 0; view_y < r->view.height; ++view_y) {
            const uint64_t base = r->view.address + (uint64_t)view_y * r->view.pitch;
            const uint64_t lo = start > base ? start : base;
            const uint64_t limit = base + r->view.width * 2u;
            const uint64_t hi = end < limit ? end : limit;
            if (lo < hi)
                memset(r->aliased + view_y * r->view.width + (size_t)(lo - base) / 2u, 1,
                       (size_t)(hi - base + 1) / 2u - (size_t)(lo - base) / 2u);
        }
    }
}

static bool replay_draw(Replay *r, const void *payload, size_t bytes, bool has_source)
{
    MenuDraw packet;
    const size_t offset = has_source ? sizeof(MenuDrawWithSource) : sizeof packet;
    if (bytes < offset) return false;
    memcpy(&packet, payload, sizeof packet);
    const GpuDraw *d = &packet.state;
    if (!packet.vertices || packet.vertices % 3 ||
        (bytes - offset) % sizeof(GpuVertex) ||
        packet.vertices != (bytes - offset) / sizeof(GpuVertex))
        return false;
    const GpuVertex *vertices = (const GpuVertex *)((const uint8_t *)payload + offset);
    MenuDrawWithSource recorded;
    const MenuTextureSource *source = NULL;
    if (has_source) {
        memcpy(&recorded, payload, sizeof recorded);
        const MenuTextureSource *s = &recorded.source;
        source = s;
        if (!d->textured || !s->width || !s->height) return false;
        ++r->decoded_sources;
        if (!s->swizzled && s->format <= BIFROST_RGBA8888 &&
            s->address >= TRACE_VRAM_BASE && s->address < TRACE_VRAM_BASE + TRACE_VRAM_BYTES) {
            ++r->possible_feedback;
            if (s->address == r->view.address && s->pitch == r->view.pitch && s->format == r->view.format)
                ++r->feedback_from_view;
        }
    }
    const bool second = r->chain && r->second_active && d->fb_addr == r->other_view.address &&
                        d->fb_stride == r->other_view.pitch / 2u && d->fb_fmt == r->other_view.format;
    const unsigned bpp = r->view.format == BIFROST_RGBA8888 ? 4 : 2;
    if (!second && (d->fb_addr != r->view.address || d->fb_stride != r->view.pitch / bpp ||
                    d->fb_fmt != r->view.format)) {
        ++r->offscreen_draws;
        if (!r->surface_done) mark_aliases(r, &packet, vertices);
        return true;
    }

    if (!second && r->surface_done && !r->return_active) return true;
    ++r->display_draws;
    const BifrostGeDrawStatus status = bifrost_ge_draw_status(d);
    if (status != BIFROST_GE_DRAW_SUPPORTED) {
        ++r->rejected[status];
        return true;
    }
    if (d->zfunc != 1 || d->zwrite || d->stest) {
        if (!r->depth_address && !seed_depth(r, d->z_addr, d->z_stride)) return false;
        if (r->depth_address != d->z_addr || r->depth_stride != d->z_stride) {
            ++r->other_depth;
            return true;
        }
    }
    const ReplayTexture *texture = d->textured ? find_texture(r, d->tex_key) : NULL;
    if (d->textured && !texture) return false;
    GLuint sample = texture ? texture->name : 0;
    bool render_texture = false;
    if (second && source_matches(source, &r->view)) {
        if (!captured_texture_matches(r, texture, &r->view)) return false;
        ++r->chain_to_second;
        render_texture = true;
        if (!r->check) sample = r->target->color;
    } else if (r->return_active && source_matches(source, &r->other_view)) {
        if (!captured_texture_matches(r, texture, &r->other_view)) return false;
        ++r->chain_to_first;
        render_texture = true;
        if (!r->check) sample = r->other_target->color;
    }
    BifrostTarget *target = second ? r->other_target : r->target;
    if (!r->check && !bifrost_ge_draw(&r->renderer, target, sample, render_texture,
                                      d, vertices, packet.vertices))
        return false;
    ++r->rendered;
    return true;
}

static bool replay_write(Replay *r, const void *payload, size_t bytes)
{
    MenuWrite write;
    if (bytes < sizeof write) return false;
    memcpy(&write, payload, sizeof write);
    if (!write.rows || !write.row_bytes || write.row_bytes > write.pitch ||
        bytes - sizeof write != (uint64_t)write.row_bytes * write.rows ||
        !vram_span(write.address, (uint64_t)(write.rows - 1) * write.pitch + write.row_bytes))
        return false;
    if (r->surface_done && !r->second_active && !r->return_active) return true;
    const uint8_t *data = (const uint8_t *)payload + sizeof write;
    const BifrostTargetDesc *view = r->second_active ? &r->other_view : &r->view;
    BifrostTarget *target = r->second_active ? r->other_target : r->target;
    const uint32_t pitch = view->pitch;
    const unsigned bpp = view->format == BIFROST_RGBA8888 ? 4 : 2;
    bool wrote_color = false, wrote_depth = false, wrote_partial_color = false;
    for (unsigned y = 0; y < write.rows; ++y) {
        const uint32_t start = write.address + y * write.pitch, end = start + write.row_bytes;
        const uint8_t *pixels = data + (size_t)y * write.row_bytes;
        memcpy(r->initial + (start - TRACE_VRAM_BASE), pixels, write.row_bytes);
        if (r->depth_address && start < r->depth_address + 2u * r->depth_stride * TRACE_HEIGHT &&
            end > r->depth_address) wrote_depth = true;
        for (unsigned row = 0; row < view->height; ++row) {
            const uint32_t left = view->address + pitch * row, right = left + view->width * bpp;
            const uint32_t lo = start > left ? start : left, hi = end < right ? end : right;
            if (lo >= hi) continue;
            if ((lo | hi) & (bpp - 1)) {
                wrote_partial_color = true;
                continue;
            }
            wrote_color = true;
            BifrostRect rect = {(int)((lo - left) / bpp), (int)row, (int)((hi - lo) / bpp), 1};
            if (!r->check) {
                const uint8_t *span = pixels + (lo - start);
                bool ok = bpp == 4 ? bifrost_vram_upload_rgba8(target, rect, span, hi - lo) :
                                    bifrost_vram_upload_rgb565(target, rect, span, hi - lo);
                if (!ok) return false;
            }
        }
    }
    r->display_writes += wrote_color;
    r->depth_writes += wrote_depth;
    r->partial_color_writes += wrote_partial_color;
    return true;
}

static bool replay_surface(Replay *r, uint32_t type, const void *payload, size_t bytes)
{
    MenuSurface surface;
    if (bytes < sizeof surface) return false;
    memcpy(&surface, payload, sizeof surface);
    if (surface.format != BIFROST_RGB565 || !surface.width || !surface.height ||
        surface.width > TRACE_WIDTH || surface.height > TRACE_HEIGHT ||
        surface.pitch < surface.width * 2u ||
        bytes != sizeof surface + (size_t)surface.width * surface.height * 2u ||
        !vram_span(surface.address, (uint64_t)(surface.height - 1) * surface.pitch + surface.width * 2u))
        return false;
    if (type >= TRACE_CHAIN_BEGIN && !r->chain) return true;
    const bool secondary = type == TRACE_CHAIN_BEGIN || type == TRACE_CHAIN_END;
    const BifrostTargetDesc *view = secondary ? &r->other_view : &r->view;
    if (view->format != surface.format || view->address != surface.address ||
        view->pitch != surface.pitch || view->width != surface.width || view->height != surface.height)
        return true;
    const uint8_t *data = (const uint8_t *)payload + sizeof surface;
    const unsigned row_bytes = surface.width * 2u;
    const BifrostRect full = {0, 0, (int)surface.width, (int)surface.height};
    uint8_t *reference = r->reference + (surface.address - TRACE_VRAM_BASE);
    if (type == TRACE_SURFACE_BEGIN) {
        if (r->surface_started || r->display_draws) return false;
        r->surface_started = true;
        memset(r->aliased, 0, sizeof r->aliased);
        return r->check || bifrost_vram_upload_rgb565(r->target, full, data, row_bytes);
    }
    if (type == TRACE_CHAIN_BEGIN) {
        if (!r->surface_done || r->second_active || r->second_done) return false;
        r->second_active = true;
        if (r->check) return true;
        r->other_target = bifrost_target_get(&r->targets, r->other_view);
        return r->other_target && bifrost_vram_upload_rgb565(r->other_target, full, data, row_bytes);
    }
    if (type == TRACE_CHAIN_RETURN) {
        if (!r->second_done || r->return_active || r->chain_done) return false;
        for (unsigned y = 0; y < surface.height; ++y)
            if (memcmp(reference + (size_t)y * surface.pitch, data + (size_t)y * row_bytes, row_bytes))
                return false;
        r->return_active = true;
        return true;
    }
    if (type == TRACE_SURFACE_END) {
        if (!r->surface_started || r->surface_done || !r->rendered) return false;
        r->surface_done = true;
    } else if (type == TRACE_CHAIN_END) {
        if (!r->second_active || !r->chain_to_second) return false;
        r->second_active = false;
        r->second_done = true;
    } else if (type == TRACE_CHAIN_FINAL) {
        if (!r->return_active || !r->chain_to_first) return false;
        r->return_active = false;
        r->chain_done = true;
    } else {
        return false;
    }
    for (unsigned y = 0; y < surface.height; ++y)
        memcpy(reference + (size_t)y * surface.pitch, data + (size_t)y * row_bytes, row_bytes);
    return true;
}

static bool replay_events(FILE *file, Replay *r)
{
    bool ok = true;
    void *buffer = NULL;
    size_t capacity = 0;
    for (uint32_t i = 0; ok && i < r->menu.events; ++i) {
        MenuEvent event;
        const long pos = ftell(file);
        if (pos < 0 || !read_bytes(file, &event, sizeof event) || !event.bytes ||
            (uint64_t)pos + sizeof event + event.bytes > r->menu.reference_offset) {
            ok = false;
            break;
        }
        if (event.bytes > capacity) {
            void *next = realloc(buffer, event.bytes);
            if (!next) { ok = false; break; }
            buffer = next;
            capacity = event.bytes;
        }
        ok = read_bytes(file, buffer, event.bytes);
        if (!ok) break;
        switch (event.type) {
        case TRACE_DRAW: ok = replay_draw(r, buffer, event.bytes, false); break;
        case TRACE_DRAW_WITH_SOURCE: ok = replay_draw(r, buffer, event.bytes, true); break;
        case TRACE_TEXTURE: ok = add_texture(r, buffer, event.bytes); break;
        case TRACE_WRITE: ok = replay_write(r, buffer, event.bytes); break;
        case TRACE_SURFACE_BEGIN: case TRACE_SURFACE_END: case TRACE_CHAIN_BEGIN:
        case TRACE_CHAIN_END: case TRACE_CHAIN_RETURN: case TRACE_CHAIN_FINAL:
            ok = replay_surface(r, event.type, buffer, event.bytes); break;
        default: ok = false; break;
        }
        if (!ok) fprintf(stderr, "Replay event %u type %u failed\n", i, event.type);
    }
    free(buffer);
    printf("menu_frame=%u display_draws=%u eligible_draws=%u offscreen_draws=%u textures=%u "
           "display_writes=%u depth_writes_after_seed=%u alternate_depth_draws=%u partial_color_writes=%u\n",
           r->menu.frame, r->display_draws, r->rendered, r->offscreen_draws, r->texture_count,
           r->display_writes, r->depth_writes, r->other_depth, r->partial_color_writes);
    for (unsigned i = 1; i < BIFROST_GE_DRAW_STATUS_COUNT; ++i)
        if (r->rejected[i]) printf("menu_reject_status=%u draws=%u\n", i, r->rejected[i]);
    unsigned aliases = 0;
    for (unsigned i = 0; i < r->view.width * r->view.height; ++i)
        aliases += r->aliased[i] != 0;
    printf("menu_possible_alias_pixels=%u target_pixels=%u paired_checkpoint=%s\n", aliases,
           r->view.width * r->view.height, r->surface_done ? "yes" : "no");
    printf("menu_texture_sources=%u potential_vram_samples=%u samples_from_selected_target=%u\n",
           r->decoded_sources, r->possible_feedback, r->feedback_from_view);
    if (r->chain)
        printf("menu_chain_forward_samples=%u menu_chain_return_samples=%u chain_complete=%s\n",
               r->chain_to_second, r->chain_to_first, r->chain_done ? "yes" : "no");
    return ok && r->rendered && (!r->surface_started || r->surface_done) &&
           aliases < r->view.width * r->view.height &&
           (!r->chain || (r->chain_done && r->chain_to_second == 1 && r->chain_to_first == 1)) &&
           ftell(file) == r->menu.reference_offset;
}

static bool compare_and_present(Replay *r, SDL_Window *window)
{
    BifrostTarget reference = {0};
    const unsigned width = r->view.width, height = r->view.height;
    const unsigned size = width * height * 4u;
    const bool packed = r->view.format == BIFROST_RGB565;
    const uint8_t *guest = r->reference + (r->view.address - TRACE_VRAM_BASE);
    const BifrostRect full = {0, 0, (int)width, (int)height};
    uint8_t *actual = malloc(size), *expected = malloc(size);
    if (!actual || !expected) {
        free(actual);
        free(expected);
        return false;
    }
    for (unsigned y = 0; y < height; ++y) {
        const uint8_t *row = guest + y * r->view.pitch;
        uint8_t *dest = expected + y * width * 4u;
        if (!packed) {
            memcpy(dest, row, width * 4u);
            continue;
        }
        for (unsigned x = 0; x < width; ++x) expand_rgb565(dest + 4*x, row + 2*x);
    }
    if (!bifrost_scratch_create(&reference, width, height) ||
        !bifrost_vram_upload_rgba8(&reference, full, expected, width * 4u)) {
        free(actual);
        free(expected);
        bifrost_target_destroy(&reference);
        return false;
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, r->target->framebuffer);
    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, actual);
    if (glGetError() != GL_NO_ERROR) {
        fprintf(stderr, "Menu replay readback failed\n");
        free(actual);
        free(expected);
        bifrost_target_destroy(&reference);
        return false;
    }
    uint64_t error_sum = 0;
    unsigned changed = 0, over_four = 0, over_sixteen = 0, worst = 0, compared = 0, excluded = 0;
    for (unsigned y = 0; y < height; ++y) {
        for (unsigned x = 0; x < width; ++x) {
            const unsigned a = 4u * ((height - 1 - y) * width + x);
            const unsigned b = 4u * (y * width + x);
            if (r->aliased[y * width + x]) {
                ++excluded;
                continue;
            }
            ++compared;
            unsigned largest = 0;
            for (unsigned c = 0; c < 3; ++c) {
                unsigned error = (unsigned)abs((int)actual[a + c] - expected[b + c]);
                error_sum += error;
                if (error > largest) largest = error;
            }
            if (largest > worst) worst = largest;
            changed += largest != 0;
            over_four += largest > 4;
            over_sixteen += largest > 16;
        }
    }
    free(actual);
    free(expected);
    printf("menu_rgb_pixels=%u alias_excluded=%u changed=%u over_four=%u over_sixteen=%u "
           "max_channel=%u mean_channel=%.3f\n", compared, excluded, changed, over_four,
           over_sixteen, worst, compared ? (double)error_sum / (compared * 3u) : 0);

    int w, h;
    bool ok = SDL_GetWindowSizeInPixels(window, &w, &h);
    const int half_width = ok ? w / 2 : 0;
    const int half_height = (int)((unsigned)half_width * height / width);
    ok = ok && half_width > 0 && half_height > 0 && half_height <= h;
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(0, 0, 0, 1);
    Uint64 end = SDL_GetTicks() + 5500;
    unsigned swaps = 0;
    while (ok && SDL_GetTicks() < end) {
        const int y = (h - half_height) / 2;
        const GLuint framebuffers[] = {reference.framebuffer, r->target->framebuffer};
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        glClear(GL_COLOR_BUFFER_BIT);
        for (int side = 0; side < 2; ++side) {
            glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffers[side]);
            glBlitFramebuffer(0, 0, width, height, side * half_width, y,
                              (side + 1) * half_width, y + half_height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        }
        SDL_PumpEvents();
        ok = SDL_GL_SwapWindow(window);
        ++swaps;
        SDL_Delay(25);
    }
    GLenum error = glGetError();
    printf("menu_compare_completed=%s window_swaps=%u gl_error=0x%x\n", ok && swaps ? "yes" : "no",
           swaps, error);
    bifrost_target_destroy(&reference);
    return ok && swaps && compared && error == GL_NO_ERROR;
}

static bool compare_second_surface(const Replay *r)
{
    const BifrostTargetDesc *desc = &r->other_view;
    uint8_t *actual = malloc(desc->width * desc->height * 4u);
    if (!actual) return false;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, r->other_target->framebuffer);
    glReadPixels(0, 0, desc->width, desc->height, GL_RGBA, GL_UNSIGNED_BYTE, actual);
    GLenum error = glGetError();
    const uint8_t *expected = r->reference + (desc->address - TRACE_VRAM_BASE);
    unsigned changed = 0, max_channel = 0;
    uint64_t sum = 0;
    if (error == GL_NO_ERROR) {
        for (unsigned y = 0; y < desc->height; ++y) {
            for (unsigned x = 0; x < desc->width; ++x) {
                uint8_t rgba[4];
                expand_rgb565(rgba, expected + y * desc->pitch + x * 2u);
                const uint8_t *pixel = actual + ((desc->height-1-y) * desc->width + x) * 4u;
                unsigned worst = 0;
                for (unsigned c = 0; c < 3; ++c) {
                    const unsigned delta = (unsigned)abs((int)pixel[c] - rgba[c]);
                    if (delta > worst) worst = delta;
                    sum += delta;
                }
                changed += worst > 0;
                if (worst > max_channel) max_channel = worst;
            }
        }
        printf("menu_chain_second_pixels=%u changed=%u max_channel=%u mean_channel=%.3f\n",
               desc->width * desc->height, changed, max_channel,
               (double)sum / (desc->width * desc->height * 3u));
    }
    free(actual);
    return error == GL_NO_ERROR;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    static Replay r;
    int arg = 1;
    if (arg < argc && !strcmp(argv[arg], "--check")) { r.check = true; ++arg; }
    if (argc - arg == 2 && !strcmp(argv[arg], "--chain")) {
        r.chain = true;
        r.view = (BifrostTargetDesc){0x04161800, 2048, 64, 64, BIFROST_RGB565, false};
        r.other_view = (BifrostTargetDesc){0x04181800, 2048, 32, 32, BIFROST_RGB565, false};
        ++arg;
    }
    if (argc - arg == 6 && !strcmp(argv[arg], "--rgb565")) {
        uint32_t value[4];
        for (unsigned i = 0; i < 4; ++i) {
            char *end;
            const unsigned long long number = strtoull(argv[arg + 1 + i], &end, 0);
            if (*end || end == argv[arg + 1 + i] || !number || number > UINT32_MAX) return 2;
            value[i] = (uint32_t)number;
        }
        if (value[1] > 2048 || value[2] > value[1] || value[2] > TRACE_WIDTH ||
            value[3] > TRACE_HEIGHT || (value[0] & 1) ||
            !vram_span(value[0], ((uint64_t)(value[3] - 1) * value[1] + value[2]) * 2u))
            return 2;
        r.view = (BifrostTargetDesc){value[0], value[1] * 2u, value[2], value[3], BIFROST_RGB565, false};
        arg += 5;
    }
    if (argc - arg != 1) return 2;
    FILE *file = fopen(argv[arg], "rb");
    if (!file) { perror("Menu trace"); return 1; }
    bool ok = read_trace_header(file, &r);
    if (!r.view.address)
        r.view = (BifrostTargetDesc){r.menu.address, r.menu.stride * 4u, TRACE_WIDTH,
                                     TRACE_HEIGHT, BIFROST_RGBA8888, true};
    SDL_Window *window = NULL;
    SDL_GLContext context = NULL;
    if (ok && !r.check) {
        ok = SDL_Init(SDL_INIT_VIDEO);
        if (ok) {
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
            window = SDL_CreateWindow("Bifrost Menu Frame Comparison", 640, 480,
                                      SDL_WINDOW_FULLSCREEN | SDL_WINDOW_OPENGL);
            context = window ? SDL_GL_CreateContext(window) : NULL;
            ok = context && bifrost_ge_draw_init(&r.renderer);
        }
        if (ok) {
            printf("menu_gles_renderer=%s\n", glGetString(GL_RENDERER));
            r.targets.use_gles = true;
            const BifrostRect full = {0, 0, (int)r.view.width, (int)r.view.height};
            const uint8_t *initial = r.initial + (r.view.address - TRACE_VRAM_BASE);
            r.target = bifrost_target_get(&r.targets, r.view);
            ok = r.target && (r.view.format == BIFROST_RGBA8888 ?
                bifrost_vram_upload_rgba8(r.target, full, initial, r.view.pitch) :
                bifrost_vram_upload_rgb565(r.target, full, initial, r.view.pitch));
        }
    }
    if (ok) ok = replay_events(file, &r);
    if (ok && !r.check && r.chain) ok = compare_second_surface(&r);
    if (ok && !r.check) ok = compare_and_present(&r, window);
    if (!ok) fprintf(stderr, "Menu frame replay failed: %s\n", SDL_GetError());
    if (context) {
        bifrost_ge_draw_destroy(&r.renderer);
        bifrost_targets_destroy(&r.targets);
        if (r.depth_texture) glDeleteTextures(1, &r.depth_texture);
        for (unsigned i = 0; i < r.texture_count; ++i) glDeleteTextures(1, &r.textures[i].name);
        SDL_GL_DestroyContext(context);
    }
    if (window) SDL_DestroyWindow(window);
    SDL_Quit();
    for (unsigned i = 0; i < r.texture_count; ++i) free(r.textures[i].pixels);
    fclose(file);
    return ok ? 0 : 1;
}
