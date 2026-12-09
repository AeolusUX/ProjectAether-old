#include "menu-trace.h"
#include "psp_rt.h"
#include "rt_ge_internal.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

extern uint64_t bifrost_ge_completed_frames;
void __real_rt_ge_run(uint32_t list, uint32_t stall);
void __real_rt_frames_present(uint64_t frame, uint64_t time, uint32_t address,
                              uint32_t stride, uint32_t format);

static FILE *output;
static MenuTrace trace;
static uint64_t keys[TRACE_MAX_TEXTURES];
static unsigned key_count;
static bool configured, failed;
static MenuTextureSource pending_source;
static const MenuSurface offscreen = {0x04161800, 2048, 64, 64, 0};
static const MenuSurface second_surface = {0x04181800, 2048, 32, 32, 0};
enum { BEFORE_PASS, FIRST_PASS, FIRST_DONE, SECOND_PASS, SECOND_DONE, RETURN_PASS, CHAIN_DONE };
static unsigned pass;
static bool capture_offscreen, capture_chain;

static bool write_bytes(const void *data, size_t size)
{
    if (!failed && fwrite(data, 1, size, output) == size) return true;
    failed = true;
    return false;
}

static bool begin_event(uint32_t type, size_t bytes)
{
    if (failed || !output) return false;
    const long offset = ftell(output);
    if (offset < 0 || (uint64_t)offset + sizeof(MenuEvent) + bytes + TRACE_VRAM_BYTES > TRACE_MAX_BYTES) {
        failed = true;
        return false;
    }
    const MenuEvent event = {type, (uint32_t)bytes};
    if (!write_bytes(&event, sizeof event)) return false;
    ++trace.events;
    return true;
}

static void record_offscreen(uint32_t event, const MenuSurface *surface)
{
    const unsigned row_bytes = surface->width * 2u;
    ge_flush(FLUSH_TRACE);
    if (!begin_event(event, sizeof *surface + (size_t)row_bytes * surface->height) ||
        !write_bytes(surface, sizeof *surface)) return;
    for (unsigned y = 0; y < surface->height && !failed; ++y)
        write_bytes(rt_ptr(surface->address + y * surface->pitch), row_bytes);
}

/* The private recorder calls this before the software queue takes the state
 * for the new draw, so a checkpoint flush cannot invalidate its state index. */
void bifrost_menu_draw_boundary(uint32_t address, uint32_t stride, uint32_t format)
{
    if (!output || failed || !capture_offscreen || pass == CHAIN_DONE) return;
    const bool selected = address == offscreen.address && stride == offscreen.pitch / 2u &&
                          format == offscreen.format;
    const bool next = address == second_surface.address && stride == second_surface.pitch / 2u &&
                      format == second_surface.format;
    if (selected && pass == BEFORE_PASS) {
        record_offscreen(TRACE_SURFACE_BEGIN, &offscreen);
        pass = FIRST_PASS;
    } else if (!selected && pass == FIRST_PASS) {
        record_offscreen(TRACE_SURFACE_END, &offscreen);
        pass = FIRST_DONE;
    }
    if (!capture_chain) return;
    if (next && pass == FIRST_DONE) {
        record_offscreen(TRACE_CHAIN_BEGIN, &second_surface);
        pass = SECOND_PASS;
    } else if (!next && pass == SECOND_PASS) {
        record_offscreen(TRACE_CHAIN_END, &second_surface);
        pass = SECOND_DONE;
    }
    if (selected && pass == SECOND_DONE) {
        record_offscreen(TRACE_CHAIN_RETURN, &offscreen);
        pass = RETURN_PASS;
    } else if (!selected && pass == RETURN_PASS) {
        record_offscreen(TRACE_CHAIN_FINAL, &offscreen);
        pass = CHAIN_DONE;
    }
}

int __wrap_rt_gpu_init(void *window, const char *driver)
{
    (void)driver;
    return window == NULL;
}

void __wrap_rt_ge_run(uint32_t list, uint32_t stall)
{
    if (!configured) {
        const char *requested = getenv("BIFROST_CAPTURE_FRAME");
        trace.frame = requested ? (uint32_t)strtoul(requested, NULL, 10) : 0;
        capture_offscreen = getenv("BIFROST_CAPTURE_RGB565") != NULL;
        capture_chain = getenv("BIFROST_CAPTURE_RGB565_CHAIN") != NULL;
        configured = true;
    }
    if (trace.frame && !output && !failed && bifrost_ge_completed_frames + 1 == trace.frame) {
        const char *path = getenv("BIFROST_CAPTURE_FILE");
        output = path ? fopen(path, "wbx") : NULL;
        if (output) {
            trace.magic = TRACE_MAGIC;
            write_bytes(&trace, sizeof trace);
            write_bytes(rt_ptr(TRACE_VRAM_BASE), TRACE_VRAM_BYTES);
        } else {
            failed = true;
        }
    }
    __real_rt_ge_run(list, stall);
}

int __wrap_rt_gpu_texture_resident(uint64_t key)
{
    if (!output || failed) return 1;
    for (unsigned i = 0; i < key_count; ++i)
        if (keys[i] == key) return 1;
    return 0;
}

void __wrap_rt_gpu_texture_upload(uint64_t key, int w, int h, int levels, const uint32_t *rgba)
{
    if (!output || failed) return;
    if (w <= 0 || h <= 0 || w > 512 || h > 512 || levels < 1 || key_count == TRACE_MAX_TEXTURES) {
        failed = true;
        return;
    }
    const MenuTexture texture = {key, (uint32_t)w, (uint32_t)h};
    const size_t bytes = (size_t)w * h * sizeof *rgba;
    if (begin_event(TRACE_TEXTURE, sizeof texture + bytes) &&
        write_bytes(&texture, sizeof texture) && write_bytes(rgba, bytes))
        keys[key_count++] = key;
}

/* Called by the private capture build at the decoder's texture setup point. */
void bifrost_menu_texture_source(uint32_t address, uint32_t pitch, int width, int height,
                                 int format, int swizzled)
{
    pending_source = (MenuTextureSource){address, pitch, (uint32_t)width, (uint32_t)height,
                                         (uint32_t)format, swizzled != 0};
}

void __wrap_rt_gpu_draw(const GpuDraw *state, const GpuVertex *vertices, uint32_t count)
{
    const MenuDraw draw = {*state, count};
    const size_t bytes = (size_t)count * sizeof *vertices;
    if (state->textured) {
        const MenuDrawWithSource packet = {draw, pending_source};
        if (begin_event(TRACE_DRAW_WITH_SOURCE, sizeof packet + bytes) &&
            write_bytes(&packet, sizeof packet)) write_bytes(vertices, bytes);
        return;
    }
    if (begin_event(TRACE_DRAW, sizeof draw + bytes) && write_bytes(&draw, sizeof draw))
        write_bytes(vertices, bytes);
}

static void record_write(uint32_t address, uint32_t pitch, int x, int y, int w, int h, int bpp)
{
    if (!output || failed || address < TRACE_VRAM_BASE || address >= TRACE_VRAM_BASE + TRACE_VRAM_BYTES ||
        x < 0 || y < 0 || w <= 0 || h <= 0 || (bpp != 2 && bpp != 4)) return;

    const uint64_t first = (uint64_t)address + (uint64_t)y * pitch + (uint64_t)x * bpp;
    const uint64_t row_bytes = (uint64_t)w * bpp;
    const uint64_t end = first + (uint64_t)(h - 1) * pitch + row_bytes;
    if (row_bytes > pitch || end > TRACE_VRAM_BASE + TRACE_VRAM_BYTES) {
        failed = true;
        return;
    }
    const MenuWrite write = {(uint32_t)first, pitch, (uint32_t)row_bytes, (uint32_t)h};
    if (!begin_event(TRACE_WRITE, sizeof write + (size_t)row_bytes * h) ||
        !write_bytes(&write, sizeof write)) return;
    for (int row = 0; row < h && !failed; ++row)
        write_bytes(rt_ptr(write.address + (uint32_t)row * pitch), write.row_bytes);
}

void __wrap_rt_gpu_transfer_end(uint32_t addr, uint32_t pitch, int x, int y, int w, int h, int bpp)
{
    record_write(addr, pitch, x, y, w, h, bpp);
}

void __wrap_rt_gpu_memory_written(uint32_t addr, uint32_t pitch, int x, int y, int w, int h, int bpp)
{
    record_write(addr, pitch, x, y, w, h, bpp);
}

void __wrap_rt_frames_present(uint64_t frame, uint64_t time, uint32_t address,
                              uint32_t stride, uint32_t format)
{
    if (output && frame == trace.frame) {
        bifrost_menu_draw_boundary(0, 0, 0);
        const long offset = ftell(output);
        if (offset >= 0 && offset <= TRACE_MAX_BYTES - TRACE_VRAM_BYTES && trace.events) {
            trace.address = address;
            trace.stride = stride;
            trace.format = format;
            trace.reference_offset = (uint32_t)offset;
            if (write_bytes(rt_ptr(TRACE_VRAM_BASE), TRACE_VRAM_BYTES) &&
                fseek(output, 0, SEEK_SET) == 0 && write_bytes(&trace, sizeof trace) &&
                fflush(output) == 0) {
                printf("menu_trace=PASS frame=%u events=%u textures=%u format=%u stride=%u "
                       "rgb565_checkpoint=%s rgb565_chain=%s\n", trace.frame, trace.events, key_count,
                       trace.format, trace.stride, pass >= FIRST_DONE ? "yes" : "no",
                       pass == CHAIN_DONE ? "yes" : "no");
            } else {
                failed = true;
            }
        } else {
            failed = true;
        }
        if (failed) fprintf(stderr, "Bifrost menu trace incomplete\n");
        fclose(output);
        output = NULL;
    }
    __real_rt_frames_present(frame, time, address, stride, format);
}
