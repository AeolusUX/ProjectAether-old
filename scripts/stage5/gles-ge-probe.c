/* Feed a synthetic PSP display list through GoW's GE decoder into GLES.
 * The linker's --wrap redirects this executable's draw and texture hooks. */
#include <SDL3/SDL.h>
#include <GLES3/gl3.h>
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rt_ge_internal.h"
#include "rt_gpu.h"
#include "rt_internal.h"
#include "targets.h"
#include "vram.h"

enum { WIDTH = 480, HEIGHT = 272, STRIDE = 512, FB = 0x04000000, SOURCE = 0x04100000,
       COLOR565 = 0x04090000,
       LIST = 0x08804800, VERTICES = 0x08805000, TILE = 0x08806000, TILE_SIZE = 16 };
enum { PATCH_X = 350, PATCH_Y = 85, PATCH_W = 24, PATCH_H = 12, PATCH_SHIFT = 8,
       PATCH_DROP = 4, PITCH = STRIDE * 4 };
static BifrostTargets targets;
static BifrostTarget scratch;
static GLuint buffer, tile_texture;
static GLint tex_mode, tex_size, bit_alpha, alpha_ref;
static uint64_t tile_key;
static int tile_w, tile_h;
static unsigned draws, uploads, textured_draws, feedback_draws, snapshots, stencil_draws;
static unsigned vram_uploads, vram_reads, multirow_reads, horizontal_transfers, vertical_transfers;
static unsigned packed_draws[3], packed_samples[3];
static unsigned guest_submissions;
static int transfer_pending;
static bool unsupported, reference_only;
static SDL_Rect stencil_dirty;
static BifrostRect feedback_sample;
static unsigned feedback_snapshot_pixels;
static Uint64 upload_ns, readback_ns, copy_ns, snapshot_ns, stencil_submit_ns, finish_ns;

static void submit_guest_list(void)
{
    RtCtx guest = {0};
    guest.r[4] = LIST;
    guest.r[31] = 0x09900000;
    rt_call(&guest, RT_ENTRY);
    ++guest_submissions;
    if (guest.r[2] != guest_submissions) {
        fprintf(stderr, "guest enqueue returned %u, expected %u\n", guest.r[2], guest_submissions);
        unsupported = true;
    }
}

int __wrap_rt_gpu_texture_resident(uint64_t key)
{
    return uploads && key == tile_key;
}

void __wrap_rt_gpu_texture_upload(uint64_t key, int w, int h, int levels, const uint32_t *rgba)
{
    if (w != TILE_SIZE || h != TILE_SIZE || levels != 1) {
        unsupported = true;
        return;
    }
    ++uploads;
    tile_key = key;
    tile_w = w;
    tile_h = h;
    if (reference_only) return;
    glBindTexture(GL_TEXTURE_2D, tile_texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
}

int __wrap_rt_gpu_texture_is_target(uint32_t address, uint32_t pitch, int bpp)
{
    return bifrost_target_find(&targets, address, pitch, (unsigned)bpp, NULL, NULL) != NULL;
}

static BifrostTarget *source_position(uint32_t address, int *x, int *y)
{
    BifrostTarget *source = bifrost_target_find(&targets, address, PITCH, 4, x, y);
    return source && source->desc.address == SOURCE ? source : NULL;
}

void __wrap_rt_gpu_memory_written(uint32_t address, uint32_t pitch, int dx, int dy,
                                 int w, int h, int bpp)
{
    int x, y;
    BifrostTarget *source = source_position(address, &x, &y);
    if (!source || pitch != PITCH || dx || dy || bpp != 4 ||
        w != PATCH_W || h != PATCH_H || x + w > WIDTH || y + h > HEIGHT) {
        fprintf(stderr, "unexpected VRAM upload\n");
        unsupported = true;
        return;
    }
    ++vram_uploads;
    bifrost_target_written(&targets, source);
    if (reference_only) return;
    Uint64 start = SDL_GetTicksNS();
    unsupported |= !bifrost_vram_upload_rgba8(source, (BifrostRect){x,y,w,h}, rt_ptr(address), pitch);
    upload_ns += SDL_GetTicksNS() - start;
}

void __wrap_rt_gpu_sync_span(uint32_t address, uint32_t bytes)
{
    int x, y;
    BifrostTarget *source = source_position(address, &x, &y);
    if (!source || !bytes || (bytes & 3) ||
        bytes > PITCH * HEIGHT - (address - SOURCE)) {
        fprintf(stderr, "unexpected VRAM readback span\n");
        unsupported = true;
        return;
    }
    ++vram_reads;
    multirow_reads += bytes > (uint32_t)(STRIDE - x) * 4;
    if (reference_only) return;
    Uint64 start = SDL_GetTicksNS();
    unsupported |= !bifrost_vram_read_rgba8(source, x, y, rt_ptr(address), bytes);
    Uint64 elapsed = SDL_GetTicksNS() - start;
    readback_ns += elapsed;
    printf("vram_readback_us x=%d y=%d bytes=%u elapsed=%.1f\n", x, y, bytes, elapsed/1000.0);
}

void __wrap_rt_gpu_transfer_begin(uint32_t src, uint32_t spitch, int sx, int sy, uint32_t dst,
                                  uint32_t dpitch, int dx, int dy, int w, int h, int bpp, int readback)
{
    bool horizontal = sx == PATCH_X && dx == PATCH_X + PATCH_SHIFT && dy == PATCH_Y;
    bool vertical = sx == PATCH_X + PATCH_SHIFT && dx == sx && dy == PATCH_Y + PATCH_DROP;
    BifrostTarget *source = bifrost_target_find(&targets, src, spitch, (unsigned)bpp, NULL, NULL);
    if (transfer_pending || !source || src != SOURCE || dst != SOURCE ||
        spitch != PITCH || dpitch != PITCH || bpp != 4 || readback ||
        sy != PATCH_Y || (!horizontal && !vertical) || w != PATCH_W || h != PATCH_H) {
        fprintf(stderr, "unexpected GE transfer\n");
        unsupported = true;
        return;
    }
    transfer_pending = horizontal ? 1 : 2;
    bifrost_target_written(&targets, source);
    if (reference_only) return;
    Uint64 start = SDL_GetTicksNS();
    unsupported |= !bifrost_vram_copy(source, (BifrostRect){sx,sy,w,h}, source, dx, dy, &scratch);
    copy_ns += SDL_GetTicksNS() - start;
}

void __wrap_rt_gpu_transfer_end(uint32_t dst, uint32_t pitch, int x, int y, int w, int h, int bpp)
{
    int expected_y = PATCH_Y + (transfer_pending == 2 ? PATCH_DROP : 0);
    if (!transfer_pending || dst != SOURCE || pitch != PITCH || x != PATCH_X + PATCH_SHIFT ||
        y != expected_y || w != PATCH_W || h != PATCH_H || bpp != 4) {
        fprintf(stderr, "unexpected GE transfer completion\n");
        unsupported = true;
        return;
    }
    horizontal_transfers += transfer_pending == 1;
    vertical_transfers += transfer_pending == 2;
    transfer_pending = 0;
}

static void mark_stencil_dirty(const GpuDraw *draw, const GpuVertex *vertices, uint32_t count)
{
    float left = vertices[0].x, right = left;
    float top = vertices[0].y, bottom = top;
    for (uint32_t i = 1; i < count; ++i) {
        left = SDL_min(left, vertices[i].x);
        right = SDL_max(right, vertices[i].x);
        top = SDL_min(top, vertices[i].y);
        bottom = SDL_max(bottom, vertices[i].y);
    }
    left = SDL_max(left, (float)draw->sx1);
    top = SDL_max(top, (float)draw->sy1);
    right = SDL_min(right, (float)(draw->sx2 + 1));
    bottom = SDL_min(bottom, (float)(draw->sy2 + 1));
    if (!(left < right && top < bottom)) return;
    int x = (int)SDL_floorf(left), y = (int)SDL_floorf(top);
    const SDL_Rect bounds = {x, y, (int)SDL_ceilf(right) - x, (int)SDL_ceilf(bottom) - y};
    SDL_Rect combined;
    SDL_GetRectUnion(&stencil_dirty, &bounds, &combined);
    stencil_dirty = combined;
}

/* The probe accepts only through-mode, nearest, clamped framebuffer sampling.
 * Interpolated UVs stay within the vertices' extrema. Include one texel on
 * either side to cover rounding at integer boundaries. */
static BifrostRect feedback_bounds(const GpuDraw *draw, const GpuVertex *vertices, uint32_t count)
{
    float left = WIDTH-1, right = 0, top = HEIGHT-1, bottom = 0;
    for (uint32_t i = 0; i < count; ++i) {
        float x = vertices[i].s * draw->tex_w, y = vertices[i].t * draw->tex_h;
        if (!isfinite(x) || !isfinite(y)) return (BifrostRect){0, 0, WIDTH, HEIGHT};
        x = SDL_clamp(x, 0.0f, WIDTH-1.0f);
        y = SDL_clamp(y, 0.0f, HEIGHT-1.0f);
        left = SDL_min(left, x);
        right = SDL_max(right, x);
        top = SDL_min(top, y);
        bottom = SDL_max(bottom, y);
    }
    int x = SDL_max(0, (int)SDL_floorf(left) - 1);
    int y = SDL_max(0, (int)SDL_floorf(top) - 1);
    int end_x = SDL_min(WIDTH, (int)SDL_floorf(right) + 2);
    int end_y = SDL_min(HEIGHT, (int)SDL_floorf(bottom) + 2);
    return (BifrostRect){x, y, end_x-x, end_y-y};
}

void __wrap_rt_gpu_draw(const GpuDraw *draw, const GpuVertex *vertices, uint32_t count)
{
    const bool source = draw->fb_addr == SOURCE;
    const bool packed = draw->fb_addr == COLOR565;
    const bool packed_write_alpha = packed && (draw->fb_fmt == 1 || draw->fb_fmt == 2);
    const bool packed_sample = draw->textured && draw->tex_target && draw->tex_addr == COLOR565;
    const bool packed_alpha_test = packed_sample && (draw->tex_fmt == 1 || draw->tex_fmt == 2);
    const int mode = !draw->textured ? 0 : !draw->tex_target ? 1 : packed_sample ? 4 + draw->tex_fmt : 2;
    const bool target_sample = draw->textured && draw->tex_target;
    int texture_x = 0, texture_y = 0;
    BifrostTarget *sample_target = target_sample ?
        bifrost_target_find(&targets, draw->tex_addr, draw->tex_pitch, (unsigned)draw->tex_bpp,
                            &texture_x, &texture_y) : NULL;
    const bool stencil = draw->stest != 0;
    if ((!source && !packed && draw->fb_addr != FB) || draw->fb_stride != STRIDE ||
        (packed ? draw->fb_fmt > 2 : draw->fb_fmt != 3) ||
        !draw->through || draw->blend ||
        draw->zfunc != 1 || draw->zwrite || draw->mask_rgb ||
        (packed_alpha_test ? draw->afunc != 2 || draw->amask != 255 : draw->afunc != 1) ||
        draw->sx1 < 0 || draw->sy1 < 0 || draw->sx2 >= WIDTH || draw->sy2 >= HEIGHT ||
        draw->sx1 > draw->sx2 || draw->sy1 > draw->sy2 ||
        (!mode && (draw->flags != (packed_write_alpha ? GPU_F_CLEAR : 0) ||
                   (packed_write_alpha && !draw->write_alpha) ||
                   (stencil ? count != 6 || source || packed
                            : packed ? count != 6 : count != 3 || !source))) ||
        (stencil && (mode || (draw->sfunc != 1 && draw->sfunc != 2) || draw->sfail ||
                     draw->zfail || (draw->zpass != 0 && draw->zpass != 2))) ||
        (mode && (source || packed || count != 6 ||
                  draw->flags != (GPU_F_TEX | (packed_alpha_test ? GPU_F_RGBA : 0)) || draw->texfunc != 3 ||
                  draw->levels != 1 || draw->minf || draw->magf || !draw->clampS || !draw->clampT)) ||
        (mode == 1 && !__wrap_rt_gpu_texture_resident(draw->tex_key)) ||
        (target_sample && (!sample_target || texture_x || texture_y ||
                          draw->tex_w != STRIDE || draw->tex_h != STRIDE ||
                          draw->tex_fmt != (int)sample_target->desc.format))) {
        fprintf(stderr, "unsupported GE draw: target=%x source=%x mode=%d fmt=%u flags=%u vertices=%u\n",
                draw->fb_addr, draw->tex_addr, mode, draw->fb_fmt, draw->flags, count);
        unsupported = true;
        return;
    }
    BifrostTargetDesc desc = {
        draw->fb_addr, draw->fb_stride * (packed ? 2u : 4u), WIDTH, HEIGHT,
        (enum BifrostColorFormat)draw->fb_fmt, draw->fb_addr == FB
    };
    BifrostTarget *destination = bifrost_target_get(&targets, desc);
    if (!destination) {
        fprintf(stderr, "could not allocate GLES target %x\n", draw->fb_addr);
        unsupported = true;
        return;
    }
    const bool alias = sample_target && sample_target == destination;
    bifrost_target_written(&targets, destination);
    ++draws;
    textured_draws += mode == 1;
    feedback_draws += mode == 2 && !alias;
    snapshots += alias;
    stencil_draws += stencil;
    if (stencil && draw->zpass == 2 && draw->skeep != 0xff)
        mark_stencil_dirty(draw, vertices, count);
    if (packed) {
        ++packed_draws[draw->fb_fmt];
    }
    if (packed_sample) ++packed_samples[draw->tex_fmt];
    if (alias) {
        feedback_sample = feedback_bounds(draw, vertices, count);
        feedback_snapshot_pixels += feedback_sample.w * feedback_sample.h;
    }
    if (reference_only) return;
    if (alias) {
        Uint64 start = SDL_GetTicksNS();
        bool copied = bifrost_vram_copy(destination, feedback_sample, &scratch,
                                        feedback_sample.x, feedback_sample.y, NULL);
        snapshot_ns += SDL_GetTicksNS() - start;
        if (!copied) { unsupported = true; return; }
    }
    GLuint sample = mode == 1 ? tile_texture : sample_target ? (alias ? scratch.color : sample_target->color) : 0;
    glBindFramebuffer(GL_FRAMEBUFFER, destination->framebuffer);
    glBindTexture(GL_TEXTURE_2D, sample);
    glUniform1i(tex_mode, mode);
    glUniform1i(alpha_ref, (GLint)draw->aref);
    glUniform2f(tex_size, target_sample ? draw->tex_w : tile_w, target_sample ? draw->tex_h : tile_h);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, packed_write_alpha);
    if (stencil) {
        glEnable(GL_STENCIL_TEST);
        glStencilFunc(draw->sfunc == 1 ? GL_ALWAYS : GL_EQUAL, draw->sref, draw->smask);
        glStencilMask(~draw->skeep & 0xff);
        glStencilOp(GL_KEEP, GL_KEEP, draw->zpass == 2 ? GL_REPLACE : GL_KEEP);
    } else {
        glDisable(GL_STENCIL_TEST);
    }
    glScissor(draw->sx1, HEIGHT-1-draw->sy2, draw->sx2-draw->sx1+1, draw->sy2-draw->sy1+1);
    glEnable(GL_SCISSOR_TEST);
    glBindBuffer(GL_ARRAY_BUFFER, buffer);
    glBufferData(GL_ARRAY_BUFFER, count * sizeof *vertices, vertices, GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLES, 0, count);
}

static GLuint compile_shader(GLenum type, const char *source)
{
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char message[512] = "";
        glGetShaderInfoLog(shader, sizeof message, NULL, message);
        fprintf(stderr, "GLES shader compilation: %s\n", message);
        exit(1);
    }
    return shader;
}

static GLuint setup_program(void)
{
    GLuint vs = compile_shader(GL_VERTEX_SHADER,
        "#version 300 es\nlayout(location=0) in vec2 pos; layout(location=1) in vec4 color;\n"
        "layout(location=2) in vec2 uv; out vec4 vColor; out highp vec2 vUv;\n"
        "void main(){gl_Position=vec4(pos.x/240.0-1.0,1.0-pos.y/136.0,0,1);vColor=color;vUv=uv;}");
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER,
        "#version 300 es\nprecision highp float; in vec4 vColor; in vec2 vUv; out vec4 outColor;\n"
        "uniform highp sampler2D image; uniform int mode,alphaRef; uniform vec2 logicalSize; uniform float bitAlpha;\n"
        "void main(){ if(mode == 0){outColor=vColor;return;}"
        "if(mode==3){outColor=vec4(0,0,0,bitAlpha);return;} ivec2 size=textureSize(image,0);\n"
        "ivec2 p=clamp(ivec2(vUv*logicalSize),ivec2(0),size-1);"
        "if(mode==2 || mode>=4)p.y=size.y-1-p.y; vec4 texel=texelFetch(image,p,0); vec3 rgb=texel.rgb;\n"
        "if(mode==4){ivec3 q=ivec3(round(rgb*vec3(31,63,31)));"
        "rgb=vec3((q.r<<3)|(q.r>>2),(q.g<<2)|(q.g>>4),(q.b<<3)|(q.b>>2))/255.0;}"
        "if(mode>=5 && int(round(texel.a*255.0))!=alphaRef)discard;"
        "if(mode==5){ivec3 q=ivec3(round(rgb*31.0));rgb=vec3((q<<3)|(q>>2))/255.0;}"
        "if(mode==6)rgb=round(rgb*15.0)*17.0/255.0;"
        "outColor=vec4(rgb,vColor.a);}");
    GLuint program = glCreateProgram();
    glAttachShader(program, vs);
    glAttachShader(program, fs);
    glLinkProgram(program);
    GLint ok = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    glDeleteShader(vs);
    glDeleteShader(fs);
    if (!ok) {
        char message[512] = "";
        glGetProgramInfoLog(program, sizeof message, NULL, message);
        fprintf(stderr, "GLES program link: %s\n", message);
        exit(1);
    }
    return program;
}

#define GE_WORD(command, operand) ((uint32_t)(command) << 24 | (uint32_t)(operand))
static void stencil_sprite(SDL_Rect area, uint32_t color, unsigned compare, unsigned ref,
                           unsigned keep_mask, unsigned pass)
{
    struct { uint32_t rgba; float x, y, z; } const sprite[] = {
        {color, area.x, area.y, 0}, {color, area.x+area.w, area.y+area.h, 0}
    };
    const uint32_t list[] = {
        GE_WORD(GE_CMD_VADDR, VERTICES & 0xffffff),
        GE_WORD(GE_CMD_VERTEXTYPE, (1 << 23) | (7 << 2) | (3 << 7)),
        GE_WORD(GE_CMD_TEXTUREMAPENABLE, 0), GE_WORD(GE_CMD_ALPHATESTENABLE, 0),
        GE_WORD(GE_CMD_STENCILTESTENABLE, 1),
        GE_WORD(GE_CMD_STENCILTEST, (0xff << 16) | (ref << 8) | compare),
        GE_WORD(GE_CMD_STENCILOP, pass << 16), GE_WORD(GE_CMD_MASKALPHA, keep_mask),
        GE_WORD(GE_CMD_PRIM, (6 << 16) | 2), GE_WORD(GE_CMD_END, 0),
    };
    memcpy(rt_ptr(VERTICES), sprite, sizeof sprite);
    memcpy(rt_ptr(LIST), list, sizeof list);
    submit_guest_list();
}

static void draw_sprite(uint32_t address, int pitch, int log_size, int format, SDL_Rect screen, SDL_Rect uv)
{
    struct { float u, v; uint32_t rgba; float x, y, z; } const sprite[] = {
        {uv.x, uv.y, 0xffffffff, screen.x, screen.y, 0},
        {uv.x+uv.w, uv.y+uv.h, 0xffffffff, screen.x+screen.w, screen.y+screen.h, 0}
    };
    bool use_alpha = format == 1 || format == 2;
    unsigned ref = format == 1 ? 255 : 204;
    const uint32_t list[] = {
        GE_WORD(GE_CMD_BASE, 0x080000), GE_WORD(GE_CMD_VADDR, VERTICES & 0xffffff),
        GE_WORD(GE_CMD_VERTEXTYPE, (1 << 23) | (7 << 2) | (3 << 7) | 3),
        GE_WORD(GE_CMD_FRAMEBUFPTR, 0), GE_WORD(GE_CMD_FRAMEBUFPIXFORMAT, 3),
        GE_WORD(GE_CMD_CLEARMODE, 0), GE_WORD(GE_CMD_ALPHATESTENABLE, use_alpha),
        GE_WORD(GE_CMD_ALPHATEST, (255 << 16) | (ref << 8) | 2),
        GE_WORD(GE_CMD_TEXTUREMAPENABLE, 1),
        GE_WORD(GE_CMD_TEXADDR0, address & 0xffffff),
        GE_WORD(GE_CMD_TEXBUFWIDTH0, ((address >> 8) & 0x0f0000) | pitch),
        GE_WORD(GE_CMD_TEXSIZE0, (log_size << 8) | log_size), GE_WORD(GE_CMD_TEXFORMAT, format),
        GE_WORD(GE_CMD_TEXFILTER, 0), GE_WORD(GE_CMD_TEXWRAP, 0x101),
        GE_WORD(GE_CMD_TEXFUNC, 3 | (use_alpha ? 0x100 : 0)),
        GE_WORD(GE_CMD_SCISSOR1, 0), GE_WORD(GE_CMD_SCISSOR2, ((HEIGHT-1) << 10) | (WIDTH-1)),
        GE_WORD(GE_CMD_PRIM, (6 << 16) | 2), GE_WORD(GE_CMD_END, 0),
    };
    memcpy(rt_ptr(VERTICES), sprite, sizeof sprite);
    memcpy(rt_ptr(LIST), list, sizeof list);
    submit_guest_list();
}

static void write_packed(SDL_Rect area, int format, uint32_t color)
{
    struct { uint32_t rgba; float x, y, z; } const sprite[] = {
        {color, area.x, area.y, 0}, {color, area.x+area.w, area.y+area.h, 0}
    };
    const uint32_t list[] = {
        GE_WORD(GE_CMD_VADDR, VERTICES & 0xffffff),
        GE_WORD(GE_CMD_VERTEXTYPE, (1 << 23) | (7 << 2) | (3 << 7)),
        GE_WORD(GE_CMD_FRAMEBUFPTR, COLOR565 & 0x1ffff0), GE_WORD(GE_CMD_FRAMEBUFPIXFORMAT, format),
        GE_WORD(GE_CMD_TEXTUREMAPENABLE, 0), GE_WORD(GE_CMD_STENCILTESTENABLE, 0),
        GE_WORD(GE_CMD_ALPHATESTENABLE, 0), GE_WORD(GE_CMD_CLEARMODE, format == 0 ? 0 : 0x301),
        GE_WORD(GE_CMD_PRIM, (6 << 16) | 2), GE_WORD(GE_CMD_END, 0),
    };
    memcpy(rt_ptr(VERTICES), sprite, sizeof sprite);
    memcpy(rt_ptr(LIST), list, sizeof list);
    submit_guest_list();
}

static void copy_overlapping_patch(bool vertical)
{
    const uint32_t list[] = {
        GE_WORD(GE_CMD_TRANSFERSRC, SOURCE & 0xffffff),
        GE_WORD(GE_CMD_TRANSFERSRCW, ((SOURCE >> 8) & 0xff0000) | STRIDE),
        GE_WORD(GE_CMD_TRANSFERDST, SOURCE & 0xffffff),
        GE_WORD(GE_CMD_TRANSFERDSTW, ((SOURCE >> 8) & 0xff0000) | STRIDE),
        GE_WORD(GE_CMD_TRANSFERSRCPOS, (PATCH_Y << 10) | (PATCH_X + (vertical ? PATCH_SHIFT : 0))),
        GE_WORD(GE_CMD_TRANSFERDSTPOS, ((PATCH_Y + (vertical ? PATCH_DROP : 0)) << 10) | (PATCH_X + PATCH_SHIFT)),
        GE_WORD(GE_CMD_TRANSFERSIZE, ((PATCH_H - 1) << 10) | (PATCH_W - 1)),
        GE_WORD(GE_CMD_TRANSFERSTART, 1), GE_WORD(GE_CMD_END, 0),
    };
    memcpy(rt_ptr(LIST), list, sizeof list);
    submit_guest_list();
}

static void check_guest_read(int x, int y, int words)
{
    unsigned bytes = (unsigned)words * 4;
    uint32_t address = SOURCE + PITCH*y + 4*x;
    uint8_t *guest = rt_ptr(address);
    uint8_t expected[PITCH * 2];
    if (bytes > sizeof expected) { unsupported = true; return; }
    memcpy(expected, guest, bytes);
    uint32_t before = rt_r32(address-4), after = rt_r32(address+bytes);
    if (!reference_only)
        for (int i = 0; i < words; ++i)
            if ((x + i) % STRIDE < WIDTH) memset(guest + 4*i, 0x5a, 4);
    rt_ge_set_renderer(0, 1);
    ge_sync_read(address, bytes, FLUSH_TEXTURE);
    rt_ge_set_renderer(1, 1);
    bool ok = !memcmp(guest, expected, bytes) &&
              before == rt_r32(address-4) && after == rt_r32(address+bytes);
    printf("vram_readback_x=%d y=%d bytes=%u result=%s\n", x, y, bytes, ok ? "PASS" : "FAIL");
    unsupported |= !ok;
    memcpy(guest, expected, bytes);
}

static void reset_scene(void)
{
    memset(rt_ptr(FB), 0, PITCH * HEIGHT);
    memset(rt_ptr(SOURCE), 0, PITCH * HEIGHT);
    memset(rt_ptr(COLOR565), 0, STRIDE * 2 * HEIGHT);
    stencil_dirty = (SDL_Rect){0};
    if (reference_only) return;

    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glStencilMask(0xff);
    for (unsigned i = 0; i < targets.count; ++i) {
        const BifrostTarget *target = &targets.entries[i];
        glBindFramebuffer(GL_FRAMEBUFFER, target->framebuffer);
        glClear(GL_COLOR_BUFFER_BIT | (target->desc.has_stencil ? GL_STENCIL_BUFFER_BIT : 0));
    }
}

static void run_guest_list(bool check_readbacks)
{
    struct { uint32_t rgba; float x, y, z; } const triangle[] = {
        {0xff3050e0, 48, 40, 0}, {0xff3050e0, 400, 64, 0}, {0xff3050e0, 82, 228, 0}
    };
    const uint32_t list[] = {
        GE_WORD(GE_CMD_BASE, 0x080000), GE_WORD(GE_CMD_VADDR, VERTICES & 0xffffff),
        GE_WORD(GE_CMD_VERTEXTYPE, (1 << 23) | (7 << 2) | (3 << 7)),
        GE_WORD(GE_CMD_FRAMEBUFPTR, SOURCE & 0x1ffff0), GE_WORD(GE_CMD_FRAMEBUFWIDTH, STRIDE),
        GE_WORD(GE_CMD_FRAMEBUFPIXFORMAT, 3),
        GE_WORD(GE_CMD_TEXTUREMAPENABLE, 0), GE_WORD(GE_CMD_STENCILTESTENABLE, 0),
        GE_WORD(GE_CMD_ALPHATESTENABLE, 0), GE_WORD(GE_CMD_CLEARMODE, 0),
        GE_WORD(GE_CMD_MASKALPHA, 0),
        GE_WORD(GE_CMD_SCISSOR1, (64 << 10) | 96), GE_WORD(GE_CMD_SCISSOR2, (215 << 10) | 319),
        GE_WORD(GE_CMD_PRIM, (3 << 16) | 3), GE_WORD(GE_CMD_END, 0),
    };
    memcpy(rt_ptr(VERTICES), triangle, sizeof triangle);
    memcpy(rt_ptr(LIST), list, sizeof list);
    rt_ge_set_renderer(1, 1);
    submit_guest_list();
    if (check_readbacks) check_guest_read(150, 100, 8);
    for (int y = 0; y < PATCH_H; ++y)
        for (int x = 0; x < PATCH_W; ++x)
            rt_w32(SOURCE + PITCH*(PATCH_Y+y) + 4*(PATCH_X+x),
                   y < PATCH_H/2 ? (x/8 == 1 ? 0x0018c8f0 : 0x00d040c0) : 0x0040c030);
    rt_ge_cpu_wrote(SOURCE + PITCH*PATCH_Y + 4*PATCH_X, PITCH, PATCH_W, PATCH_H, 4);
    if (check_readbacks) check_guest_read(PATCH_X+2, PATCH_Y+1, 8);
    copy_overlapping_patch(false);
    copy_overlapping_patch(true);
    if (check_readbacks) {
        check_guest_read(PATCH_X+PATCH_SHIFT+16, PATCH_Y+PATCH_H+PATCH_DROP-1, 8);
        for (int x = WIDTH; x < STRIDE; ++x)
            rt_w32(SOURCE + PITCH*PATCH_Y + 4*x, 0x5c000000u | (uint32_t)x);
        check_guest_read(WIDTH-5, PATCH_Y, STRIDE-(WIDTH-5)+PATCH_X+PATCH_W+PATCH_SHIFT);
    }
    SDL_Rect full = {0, 0, WIDTH, HEIGHT};
    draw_sprite(SOURCE, STRIDE, 9, 3, full, full);
    for (int y = 0; y < TILE_SIZE; ++y)
        for (int x = 0; x < TILE_SIZE; ++x)
            rt_w32(TILE + 4 * (y*TILE_SIZE+x), ((x/4) ^ (y/4)) & 1 ? 0xff30d0f0 : 0xffe0d040);
    draw_sprite(TILE, TILE_SIZE, 4, 3, (SDL_Rect){16, 16, 64, 64},
                (SDL_Rect){0, 0, TILE_SIZE, TILE_SIZE});
    SDL_Rect first_copy = {96, 8, 64, 48};
    draw_sprite(FB, STRIDE, 9, 3, first_copy, (SDL_Rect){16, 16, 64, 48});
    // The next draw must see the previous copy, so a stale snapshot will fail.
    draw_sprite(FB, STRIDE, 9, 3, (SDL_Rect){176, 8, 64, 48}, first_copy);
    SDL_Rect swatch = {248, 16, 80, 48};
    write_packed(swatch, 0, 0xffec6aa4);
    draw_sprite(COLOR565, STRIDE, 9, 0, swatch, swatch);
    write_packed((SDL_Rect){16, 230, 56, 26}, 1, 0x005ace31);
    write_packed((SDL_Rect){72, 230, 56, 26}, 1, 0xff5ace31);
    swatch = (SDL_Rect){16, 230, 112, 26};
    draw_sprite(COLOR565, STRIDE, 9, 1, swatch, swatch);
    write_packed((SDL_Rect){144, 230, 56, 26}, 2, 0x559944ee);
    write_packed((SDL_Rect){200, 230, 56, 26}, 2, 0xcc9944ee);
    swatch = (SDL_Rect){144, 230, 112, 26};
    draw_sprite(COLOR565, STRIDE, 9, 2, swatch, swatch);
    stencil_sprite((SDL_Rect){280, 140, 120, 80}, 0xffe06030, 1, 0xa5, 0, 2);
    stencil_sprite((SDL_Rect){320, 140, 40, 80}, 0xffe06030, 1, 0x39, 0xf0, 2);
    stencil_sprite((SDL_Rect){280, 140, 120, 80}, 0xff40dc80, 2, 0xa9, 0xff, 0);
}

static bool expected_draws(void)
{
    printf("guest_ge_submissions=%u\n", guest_submissions);
    printf("ge_draws=%u guest_texture_uploads=%u textured_draws=%u distinct_target_draws=%u same_target_draws=%u\n",
           draws, uploads, textured_draws, feedback_draws, snapshots);
    printf("stencil_draws=%u\n", stencil_draws);
    printf("feedback_snapshot_pixels=%u\n", feedback_snapshot_pixels);
    printf("vram_uploads=%u vram_readbacks=%u\n", vram_uploads, vram_reads);
    printf("vram_multirow_readbacks=%u horizontal_overlap=%u vertical_overlap=%u\n",
           multirow_reads, horizontal_transfers, vertical_transfers);
    printf("packed_draws_565_5551_4444=%u,%u,%u packed_samples=%u,%u,%u\n",
           packed_draws[0], packed_draws[1], packed_draws[2],
           packed_samples[0], packed_samples[1], packed_samples[2]);
    return !unsupported && guest_submissions == 18 && draws == 16 && uploads == 1 && textured_draws == 1 &&
           feedback_draws == 1 && snapshots == 2 && feedback_snapshot_pixels == 2*67*51 &&
           stencil_draws == 3 &&
           stencil_dirty.x == 280 && stencil_dirty.y == 140 &&
           stencil_dirty.w == 120 && stencil_dirty.h == 80 &&
           vram_uploads == 1 && vram_reads == 4 && multirow_reads == 1 &&
           horizontal_transfers == 1 && vertical_transfers == 1 && !transfer_pending &&
           packed_draws[0] == 1 && packed_draws[1] == 2 && packed_draws[2] == 2 &&
           packed_samples[0] == 1 && packed_samples[1] == 1 && packed_samples[2] == 1;
}

static void mirror_stencil_alpha(const BifrostTarget *display, const SDL_Rect *region)
{
    // GLES keeps stencil separate; the PSP also exposes it in the framebuffer's alpha byte.
    const GpuVertex fullscreen[] = {{.x=0, .y=0}, {.x=WIDTH*2, .y=0}, {.x=0, .y=HEIGHT*2}};
    glBindFramebuffer(GL_FRAMEBUFFER, display->framebuffer);
    if (region) {
        glScissor(region->x, HEIGHT-region->y-region->h, region->w, region->h);
        glEnable(GL_SCISSOR_TEST);
    } else {
        glDisable(GL_SCISSOR_TEST);
    }
    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_TRUE);
    glClear(GL_COLOR_BUFFER_BIT);
    glStencilMask(0);
    glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    glEnable(GL_STENCIL_TEST);
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_ONE, GL_ONE);
    glUniform1i(tex_mode, 3);
    glBindBuffer(GL_ARRAY_BUFFER, buffer);
    glBufferData(GL_ARRAY_BUFFER, sizeof fullscreen, fullscreen, GL_STREAM_DRAW);
    for (unsigned bit = 1; bit < 256; bit <<= 1) {
        glStencilFunc(GL_EQUAL, (GLint)bit, bit);
        glUniform1f(bit_alpha, (float)bit / 255.0f);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }
    glDisable(GL_BLEND);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
}

static bool stencil_samples(const uint8_t *left, const uint8_t *middle)
{
    printf("stencil_alpha_left=%u stencil_alpha_middle=%u stencil_color_left=%u stencil_color_middle=%u\n",
           left[3], middle[3], left[0], middle[0]);
    return left[3] == 0xa5 && middle[3] == 0xa9 && left[0] == 0x30 && middle[0] == 0x80;
}

static bool packed_alpha_samples(const uint8_t *clear5551, const uint8_t *keep5551,
                                 const uint8_t *clear4444, const uint8_t *keep4444)
{
    static const uint8_t blank[3] = {0}, color5551[3] = {49, 206, 90}, color4444[3] = {238, 68, 153};
    bool pass5551 = !memcmp(clear5551, blank, 3) && !memcmp(keep5551, color5551, 3);
    bool pass4444 = !memcmp(clear4444, blank, 3) && !memcmp(keep4444, color4444, 3);
    printf("rgba5551_alpha_test=%s rgba4444_alpha_test=%s\n", pass5551 ? "PASS" : "FAIL",
           pass4444 ? "PASS" : "FAIL");
    return pass5551 && pass4444;
}

static bool compare(const BifrostTarget *display)
{
    static uint8_t pixels[HEIGHT][WIDTH][4];
    glBindFramebuffer(GL_READ_FRAMEBUFFER, display->framebuffer);
    glReadPixels(0, 0, WIDTH, HEIGHT, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    unsigned covered = 0, differences = 0;
    for (int y = 0; y < HEIGHT; ++y) {
        const uint8_t *cpu = rt_ptr(FB + 4 * STRIDE * y);
        for (int x = 0; x < WIDTH; ++x) {
            covered += cpu[x * 4] != 0;
            differences += memcmp(cpu + x * 4, pixels[HEIGHT-1-y][x], 4) != 0;
        }
    }
    const bool interior = pixels[HEIGHT-1-100][150][0] == 0xe0;
    const bool clipped = pixels[HEIGHT-1-100][80][0] == 0 && pixels[HEIGHT-1-200][260][0] == 0;
    const bool tile = pixels[HEIGHT-1-20][20][0] == 0x40 && pixels[HEIGHT-1-20][36][0] == 0xf0;
    const bool copies = pixels[HEIGHT-1-12][100][0] == 0x40 && pixels[HEIGHT-1-12][116][0] == 0xf0 &&
                        pixels[HEIGHT-1-12][180][0] == 0x40 && pixels[HEIGHT-1-12][196][0] == 0xf0;
    printf("software_covered_pixels=%u rgba_pixel_differences=%u\n", covered, differences);
    bool stencil = stencil_samples(pixels[HEIGHT-1-170][300], pixels[HEIGHT-1-170][340]);
    const unsigned tail = pixels[HEIGHT-(PATCH_Y+PATCH_H+PATCH_DROP)][PATCH_X+PATCH_SHIFT+20][0];
    const uint8_t *swatch = pixels[HEIGHT-1-32][280];
    const uint8_t (*packed_row)[4] = pixels[HEIGHT-1-240];
    bool packed_alpha = packed_alpha_samples(packed_row[30], packed_row[100], packed_row[160], packed_row[220]);
    printf("vertical_overlap_tail_red=%u rgb565_sample=%u,%u,%u\n",
           tail, swatch[0], swatch[1], swatch[2]);
    const bool patch = pixels[HEIGHT-1-(PATCH_Y+1)][PATCH_X+2][0] == 0xc0 &&
                       pixels[HEIGHT-1-(PATCH_Y+10)][PATCH_X+2][0] == 0x30 &&
                       pixels[HEIGHT-1-(PATCH_Y+1)][PATCH_X+PATCH_SHIFT+10][0] == 0xf0 &&
                       tail == 0xc0;
    return covered > 10000 && differences == 0 && interior && clipped && tile && copies && stencil && patch && packed_alpha &&
           swatch[0] == 165 && swatch[1] == 105 && swatch[2] == 239;
}

static int compare_ticks(const void *a, const void *b)
{
    Uint64 left = *(const Uint64 *)a, right = *(const Uint64 *)b;
    return (left > right) - (left < right);
}

static void measure_stencil_mirror(const BifrostTarget *display)
{
    enum { SAMPLES = 11 };
    Uint64 samples[2][SAMPLES];
    glFinish();
    for (int i = -2; i < SAMPLES; ++i) {
        for (int order = 0; order < 2; ++order) {
            const int clipped = (i + order + 2) & 1;
            const Uint64 start = SDL_GetTicksNS();
            mirror_stencil_alpha(display, clipped ? &stencil_dirty : NULL);
            glFinish();
            if (i >= 0) samples[clipped][i] = SDL_GetTicksNS() - start;
        }
    }
    for (int i = 0; i < 2; ++i) qsort(samples[i], SAMPLES, sizeof(Uint64), compare_ticks);
    printf("warm_stencil_samples=%d full_pixels=%d clipped_pixels=%d "
           "full_median_us=%.1f clipped_median_us=%.1f\n", SAMPLES,
           WIDTH * HEIGHT, stencil_dirty.w * stencil_dirty.h,
           samples[0][SAMPLES/2]/1000.0, samples[1][SAMPLES/2]/1000.0);
}

static bool measure_feedback_snapshot(const BifrostTarget *display)
{
    enum { SAMPLES = 11 };
    Uint64 samples[2][SAMPLES];
    glFinish();
    for (int i = -2; i < SAMPLES; ++i) {
        for (int order = 0; order < 2; ++order) {
            const int clipped = (i + order + 2) & 1;
            const Uint64 start = SDL_GetTicksNS();
            bool copied = clipped ?
                bifrost_vram_copy(display, feedback_sample, &scratch,
                                  feedback_sample.x, feedback_sample.y, NULL) :
                bifrost_vram_snapshot(display, &scratch);
            glFinish();
            if (!copied) return false;
            if (i >= 0) samples[clipped][i] = SDL_GetTicksNS() - start;
        }
    }
    for (int i = 0; i < 2; ++i) qsort(samples[i], SAMPLES, sizeof(Uint64), compare_ticks);
    printf("warm_feedback_samples=%d full_pixels=%d clipped_pixels=%d "
           "full_median_us=%.1f clipped_median_us=%.1f\n", SAMPLES,
           WIDTH * HEIGHT, feedback_sample.w * feedback_sample.h,
           samples[0][SAMPLES/2]/1000.0, samples[1][SAMPLES/2]/1000.0);
    return true;
}

static bool measure_cross_row_readback(void)
{
    enum { X = WIDTH-5, Y = PATCH_Y, NEXT = PATCH_X+PATCH_W+PATCH_SHIFT,
           FIRST_WORDS = STRIDE-X, WORDS = FIRST_WORDS+NEXT, SAMPLES = 25 };
    BifrostTarget *source = bifrost_target_find(&targets, SOURCE, PITCH, 4, NULL, NULL);
    if (!source) return false;
    uint8_t expected[WORDS*4+8] = {0};
    memset(expected, 0x47, sizeof expected);
    memcpy(expected+4, rt_ptr(SOURCE+PITCH*Y+4*X), WORDS*4);
    Uint64 samples[2][SAMPLES];
    glFinish();
    for (int i = -2; i < SAMPLES; ++i) {
        for (int order = 0; order < 2; ++order) {
            const int batched = (i + order + 2) & 1;
            uint8_t output[sizeof expected];
            memcpy(output, expected, sizeof output);
            for (int word = 0; word < WORDS; ++word)
                if ((X + word) % STRIDE < WIDTH) memset(output + 4 + word*4, 0x5a, 4);
            Uint64 start = SDL_GetTicksNS();
            if (batched) {
                if (!bifrost_vram_read_rgba8(source, X, Y, output+4, WORDS*4)) return false;
            } else {
                // The previous row-wise implementation called GLES once per visible row.
                glBindFramebuffer(GL_READ_FRAMEBUFFER, source->framebuffer);
                glReadPixels(X, HEIGHT-1-Y, WIDTH-X, 1, GL_RGBA, GL_UNSIGNED_BYTE, output+4);
                glReadPixels(0, HEIGHT-2-Y, NEXT, 1, GL_RGBA, GL_UNSIGNED_BYTE, output+4+FIRST_WORDS*4);
            }
            Uint64 elapsed = SDL_GetTicksNS() - start;
            if (memcmp(output, expected, sizeof expected)) {
                fprintf(stderr, "cross-row benchmark returned different bytes (batched=%d)\n", batched);
                return false;
            }
            if (i >= 0) samples[batched][i] = elapsed;
        }
    }
    for (int i = 0; i < 2; ++i) qsort(samples[i], SAMPLES, sizeof(Uint64), compare_ticks);
    printf("warm_readback_samples=%d rowwise_median_us=%.1f batched_median_us=%.1f "
           "rowwise_p95_us=%.1f batched_p95_us=%.1f bytes_and_guards=PASS\n", SAMPLES,
           samples[0][SAMPLES/2]/1000.0, samples[1][SAMPLES/2]/1000.0,
           samples[0][23]/1000.0, samples[1][23]/1000.0);
    return true;
}

static bool present_paced_pass(SDL_Window *window, const BifrostTarget *display, Uint64 refresh_pair_ns)
{
    enum { WARMUP = 12, SAMPLES = 120, RATE = 30 };
    const Uint64 ns_per_second = 1000000000;
    const Uint64 render_lead_ns = 14000000;
    const GLuint fbo = display->framebuffer;
    int window_width, window_height;
    if (!SDL_GetWindowSizeInPixels(window, &window_width, &window_height)) return false;
    int w = window_width, h = w * HEIGHT / WIDTH;
    if (h > window_height) { h = window_height; w = h * WIDTH / HEIGHT; }
    if (w <= 0 || h <= 0) return false;
    int left = (window_width-w)/2, bottom = (window_height-h)/2;
    int x = left + 150*w/WIDTH, y = bottom + (HEIGHT-1-100)*h/HEIGHT;
    const unsigned initial_submissions = guest_submissions;
    const unsigned initial_draws = draws;
    bool window_pixel_ok = false;
    Uint64 ready_ns[SAMPLES], interval_ns[SAMPLES], swap_call_ns[SAMPLES];
    Uint64 elapsed_ns = 0;
    Uint64 previous_swap = 0;
    unsigned over_budget = 0;
    const Uint64 epoch = SDL_GetTicksNS();
    for (unsigned frame = 0; frame < WARMUP + SAMPLES; ++frame) {
        // Start before the second expected refresh after the previous swap.
        // Re-anchor each frame so the timer cannot drift away from scanout.
        const Uint64 scheduled = refresh_pair_ns && frame
            ? previous_swap + refresh_pair_ns - render_lead_ns
            : epoch + frame * ns_per_second / RATE;
        const Uint64 now = SDL_GetTicksNS();
        if (now < scheduled) SDL_DelayPrecise(scheduled - now);
        const Uint64 render_start = SDL_GetTicksNS();
        SDL_PumpEvents();
        reset_scene();
        run_guest_list(false);
        if (unsupported) return false;
        mirror_stencil_alpha(display, &stencil_dirty);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        glClear(GL_COLOR_BUFFER_BIT);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
        glBlitFramebuffer(0, 0, WIDTH, HEIGHT, left, bottom, left+w, bottom+h,
                          GL_COLOR_BUFFER_BIT, GL_NEAREST);
        glFinish();
        const Uint64 ready = SDL_GetTicksNS();
        if (!frame) {
            unsigned char pixel[4] = {0};
            glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
            glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
            window_pixel_ok = abs(pixel[0]-224) <= 8 && abs(pixel[1]-80) <= 8 &&
                              abs(pixel[2]-48) <= 8;
            printf("window_pixel=%u,%u,%u expected=224,80,48\n", pixel[0], pixel[1], pixel[2]);
        }
        const Uint64 swap_start = SDL_GetTicksNS();
        if (!SDL_GL_SwapWindow(window)) {
            fprintf(stderr, "GLES swap: %s\n", SDL_GetError());
            return false;
        }
        const Uint64 swapped = SDL_GetTicksNS();
        if (frame >= WARMUP) {
            ready_ns[frame-WARMUP] = ready - render_start;
            interval_ns[frame-WARMUP] = swapped - previous_swap;
            swap_call_ns[frame-WARMUP] = swapped - swap_start;
            elapsed_ns += swapped - previous_swap;
            over_budget += swapped - previous_swap > ns_per_second / RATE;
        }
        previous_swap = swapped;
    }
    qsort(ready_ns, SAMPLES, sizeof *ready_ns, compare_ticks);
    qsort(interval_ns, SAMPLES, sizeof *interval_ns, compare_ticks);
    qsort(swap_call_ns, SAMPLES, sizeof *swap_call_ns, compare_ticks);
    enum { P95 = (SAMPLES*95+99)/100-1, P99 = (SAMPLES*99+99)/100-1 };
    printf("paced_mode=%s paced_scene=full paced_frames=%d warmup_frames=%d measured_hz=%.3f intervals_over_budget=%u "
           "render_gpu_p95_ms=%.3f render_gpu_p99_ms=%.3f "
           "swap_interval_median_ms=%.3f swap_interval_p95_ms=%.3f swap_interval_p99_ms=%.3f "
           "swap_call_p95_ms=%.3f\n",
           refresh_pair_ns ? "refresh_anchored" : "fixed_30hz",
           SAMPLES, WARMUP, (double)SAMPLES*ns_per_second/elapsed_ns, over_budget,
           ready_ns[P95]/1e6, ready_ns[P99]/1e6,
           (interval_ns[SAMPLES/2-1]+interval_ns[SAMPLES/2])/2e6,
           interval_ns[P95]/1e6, interval_ns[P99]/1e6, swap_call_ns[P95]/1e6);

    const unsigned submitted = guest_submissions - initial_submissions;
    const unsigned rendered = draws - initial_draws;
    const bool frame_ok = compare(display);
    printf("window_frames=%d window_pixel_check=%s paced_guest_lists=%u paced_draws=%u paced_final_frame=%s\n",
           WARMUP + SAMPLES, window_pixel_ok ? "PASS" : "FAIL", submitted, rendered,
           frame_ok ? "PASS" : "FAIL");
    return window_pixel_ok && frame_ok && submitted == 18*(WARMUP+SAMPLES) &&
           rendered == 16*(WARMUP+SAMPLES);
}

static double display_refresh_hz(const SDL_DisplayMode *mode)
{
    if (!mode) return 0.0;
    if (mode->refresh_rate_numerator > 0 && mode->refresh_rate_denominator > 0)
        return (double)mode->refresh_rate_numerator / mode->refresh_rate_denominator;
    return mode->refresh_rate;
}

static bool request_60hz_mode(SDL_Window *window)
{
    const SDL_DisplayID display = SDL_GetDisplayForWindow(window);
    const SDL_DisplayMode *desktop = SDL_GetDesktopDisplayMode(display);
    if (!desktop) return false;
    printf("probe_desktop_mode=%dx%d refresh_hz=%.4f\n",
           desktop->w, desktop->h, display_refresh_hz(desktop));
    int count = 0;
    SDL_DisplayMode **modes = SDL_GetFullscreenDisplayModes(display, &count);
    if (!modes) return false;
    const SDL_DisplayMode *selected = NULL;
    double best_delta = 2.0;
    for (int i = 0; i < count; ++i) {
        const SDL_DisplayMode *mode = modes[i];
        const double refresh = display_refresh_hz(mode);
        const double delta = fabs(refresh - 60.0);
        printf("probe_available_mode=%dx%d refresh_hz=%.4f\n", mode->w, mode->h, refresh);
        if (mode->w == desktop->w && mode->h == desktop->h && delta < best_delta) {
            selected = mode;
            best_delta = delta;
        }
    }
    bool ok = true;
    if (selected) {
        printf("probe_requested_mode=%dx%d refresh_hz=%.4f\n",
               selected->w, selected->h, display_refresh_hz(selected));
        ok = SDL_SetWindowFullscreenMode(window, selected) && SDL_SyncWindow(window);
    } else {
        printf("probe_requested_mode=desktop reason=no_matching_60hz_mode\n");
    }
    SDL_free(modes);
    return ok;
}

static bool present_scene(SDL_Window *window, const BifrostTarget *display)
{
    int swap_interval = -1;
    if (!SDL_GL_SetSwapInterval(1))
        printf("paced_vsync_request=%s\n", SDL_GetError());
    const bool swap_interval_known = SDL_GL_GetSwapInterval(&swap_interval);
    const double refresh = display_refresh_hz(SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(window)));
    printf("paced_swap_interval=%d known=%s display_refresh_hz=%.4f\n",
           swap_interval, swap_interval_known ? "yes" : "no", refresh);
    if (!swap_interval_known || swap_interval != 1 || refresh < 55.0 || refresh > 65.0) {
        printf("refresh_anchored=skipped requires_vsync_and_approximately_60hz\n");
        return present_paced_pass(window, display, 0);
    }
    return present_paced_pass(window, display, (Uint64)(2000000000.0 / refresh + 0.5));
}

static bool verify_target_lookup(void)
{
    BifrostTargets pool = {0};
    BifrostTargetDesc desc = {0x04070000, 64, 16, 4, BIFROST_RGB565, false};
    BifrostTarget *old = bifrost_target_get(&pool, desc);
    if (!old || bifrost_target_get(&pool, desc) != old ||
        bifrost_target_find(&pool, desc.address, 64, 2, NULL, NULL))
        return false;
    bifrost_target_written(&pool, old);
    desc.format = BIFROST_RGBA5551;
    BifrostTarget *latest = bifrost_target_get(&pool, desc);
    if (!latest || latest == old) return false;
    bifrost_target_written(&pool, latest);
    int x, y;
    bool ok = bifrost_target_find(&pool, desc.address+64+6, 64, 2, &x, &y) == latest && x == 3 && y == 1 &&
              !bifrost_target_find(&pool, desc.address+32, 64, 2, NULL, NULL) &&
              !bifrost_target_find(&pool, desc.address, 32, 2, NULL, NULL) &&
              !bifrost_target_find(&pool, desc.address+1, 64, 2, NULL, NULL);
    bifrost_target_written(&pool, old);
    ok = ok && bifrost_target_find(&pool, desc.address, 64, 2, NULL, NULL) == old;
    bifrost_targets_destroy(&pool);
    printf("target_address_lookup=%s\n", ok ? "PASS" : "FAIL");
    return ok;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (!verify_target_lookup()) return 1;
    if (argc == 2 && !strcmp(argv[1], "--reference-only")) {
        reference_only = true;
        rt_mem_init();
        rt_hle_init(RT_HLE_BOOT, 0, 0);
        run_guest_list(true);
        bool ok = expected_draws() && rt_ptr(FB+4*(STRIDE*100+150))[0] == 0xe0
                  && rt_ptr(FB+4*(STRIDE*100+80))[0] == 0
                  && rt_ptr(FB+4*(STRIDE*200+260))[0] == 0
                  && rt_ptr(FB+4*(STRIDE*20+20))[0] == 0x40
                  && rt_ptr(FB+4*(STRIDE*20+36))[0] == 0xf0
                  && rt_ptr(FB+4*(STRIDE*12+180))[0] == 0x40
                  && rt_ptr(FB+4*(STRIDE*12+196))[0] == 0xf0
                  && rt_ptr(FB+PITCH*(PATCH_Y+1)+4*(PATCH_X+2))[0] == 0xc0
                  && rt_ptr(FB+PITCH*(PATCH_Y+10)+4*(PATCH_X+2))[0] == 0x30
                  && rt_ptr(FB+PITCH*(PATCH_Y+1)+4*(PATCH_X+PATCH_SHIFT+10))[0] == 0xf0
                  && rt_ptr(FB+PITCH*(PATCH_Y+PATCH_H+PATCH_DROP-1)+4*(PATCH_X+PATCH_SHIFT+20))[0] == 0xc0
                  && rt_r16(COLOR565+2*(STRIDE*32+280)) == 0xeb54
                  && rt_r16(COLOR565+2*(STRIDE*240+30)) == 0x2f26
                  && rt_r16(COLOR565+2*(STRIDE*240+100)) == 0xaf26
                  && rt_r16(COLOR565+2*(STRIDE*240+160)) == 0x594e
                  && rt_r16(COLOR565+2*(STRIDE*240+220)) == 0xc94e
                  && rt_ptr(FB+PITCH*32+4*280)[0] == 165
                  && packed_alpha_samples(rt_ptr(FB+PITCH*240+4*30), rt_ptr(FB+PITCH*240+4*100),
                                          rt_ptr(FB+PITCH*240+4*160), rt_ptr(FB+PITCH*240+4*220))
                  && stencil_samples(rt_ptr(FB+4*(STRIDE*170+300)), rt_ptr(FB+4*(STRIDE*170+340)));
        printf("ge_software_reference=%s ge_draws=%u\n", ok ? "PASS" : "FAIL", draws);
        if (!ok) return 1;
        static uint8_t first_frame[PITCH * HEIGHT];
        memcpy(first_frame, rt_ptr(FB), sizeof first_frame);
        reset_scene();
        run_guest_list(false);
        ok = !unsupported && guest_submissions == 36 && draws == 32 && vram_reads == 4 &&
             !memcmp(first_frame, rt_ptr(FB), sizeof first_frame);
        printf("ge_software_replay=%s ge_draws=%u\n", ok ? "PASS" : "FAIL", draws);
        return ok ? 0 : 1;
    }
    if (argc != 1) return 2;
    if (!SDL_Init(SDL_INIT_VIDEO)) { fprintf(stderr, "%s\n", SDL_GetError()); return 1; }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_Window *window = SDL_CreateWindow("Bifrost GE to GLES Probe", WIDTH, HEIGHT,
                                          SDL_WINDOW_FULLSCREEN | SDL_WINDOW_OPENGL);
    SDL_GLContext context = window && request_60hz_mode(window) ? SDL_GL_CreateContext(window) : NULL;
    if (!context) {
        fprintf(stderr, "GLES window, display mode or context: %s\n", SDL_GetError());
        if (window) SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }
    printf("video_driver=%s gl_renderer=%s\n", SDL_GetCurrentVideoDriver(), glGetString(GL_RENDERER));
    GLuint vao;
    targets.use_gles = true;
    glDisable(GL_DITHER);
    glClearColor(0, 0, 0, 0);
    if (!bifrost_scratch_create(&scratch, WIDTH, HEIGHT)) {
        fprintf(stderr, "could not create scratch target\n");
        SDL_GL_DestroyContext(context);
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }
    glGenTextures(1, &tile_texture);
    glBindTexture(GL_TEXTURE_2D, tile_texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glViewport(0, 0, WIDTH, HEIGHT);
    glDisable(GL_DITHER);
    GLuint program = setup_program();
    glUseProgram(program);
    tex_mode = glGetUniformLocation(program, "mode");
    tex_size = glGetUniformLocation(program, "logicalSize");
    bit_alpha = glGetUniformLocation(program, "bitAlpha");
    alpha_ref = glGetUniformLocation(program, "alphaRef");
    glUniform1i(glGetUniformLocation(program, "image"), 0);
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(1, &buffer);
    glBindBuffer(GL_ARRAY_BUFFER, buffer);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(GpuVertex), (void *)offsetof(GpuVertex, x));
    glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(GpuVertex), (void *)offsetof(GpuVertex, c0));
    glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(GpuVertex), (void *)offsetof(GpuVertex, s));
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glEnableVertexAttribArray(2);
    const Uint64 scene_start = SDL_GetTicksNS();
    rt_mem_init();
    rt_hle_init(RT_HLE_BOOT, 0, 0);
    run_guest_list(true);
    BifrostTarget *display = bifrost_target_find(&targets, FB, PITCH, 4, NULL, NULL);
    if (display && stencil_dirty.w && stencil_dirty.h) {
        Uint64 start = SDL_GetTicksNS();
        mirror_stencil_alpha(display, &stencil_dirty);
        stencil_submit_ns = SDL_GetTicksNS() - start;
    }
    Uint64 wait_start = SDL_GetTicksNS();
    glFinish();
    finish_ns = SDL_GetTicksNS() - wait_start;
    printf("cold_fixture_gpu_ready_ms=%.3f\n", (SDL_GetTicksNS() - scene_start)/1e6);
    printf("probe_cpu_us upload=%llu readback=%llu copy=%llu snapshot=%llu stencil=%llu final_gpu_wait=%llu\n",
           (unsigned long long)(upload_ns/1000), (unsigned long long)(readback_ns/1000),
           (unsigned long long)(copy_ns/1000), (unsigned long long)(snapshot_ns/1000),
           (unsigned long long)(stencil_submit_ns/1000), (unsigned long long)(finish_ns/1000));
    bool ok = expected_draws() && display && compare(display) && measure_cross_row_readback();
    if (ok) {
        measure_stencil_mirror(display);
        ok = measure_feedback_snapshot(display);
    }
    glDisable(GL_SCISSOR_TEST);
    bool presented = ok && present_scene(window, display);
    GLenum error = glGetError();
    printf("ge_to_gles=%s gl_error=0x%x window_swap=%s\n",
           ok ? "PASS" : "FAIL", error, presented ? "PASS" : "FAIL");
    bifrost_targets_destroy(&targets);
    bifrost_target_destroy(&scratch);
    SDL_GL_DestroyContext(context);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return ok && error == GL_NO_ERROR && presented ? 0 : 1;
}
