#define _GNU_SOURCE
/* Project Aether: the pinned runtime's hardware renderer interface (rt_gpu.h) on OpenGL ES 3.0,
 * for handhelds without a usable Vulkan driver (the R36S Mali-G31 on dArkOS).
 *
 * Adapted from gow-psp-recomp v1.6.0 runtime/rt_gpu.c and runtime/shaders/ge.hlsl (GPL-3.0). The
 * target model is the same: a GLES render target (RGBA8 colour, D24S8 depth-stencil) stands for
 * a VRAM area of a given pitch and pixel size; textures that lie in what the GPU drew are
 * snapshots of the target; the PSP stencil (alpha channel) is copied from the stencil buffer
 * into alpha before a target is read; transfers between targets are GPU copies, other memory
 * changes are uploaded, and a target read directly by the CPU is read back.
 *
 * Differences from the SDL GPU renderer: commands run immediately instead of being recorded per
 * frame (consecutive draws with the same state are merged into one GL draw); only the PSP's own
 * resolution (1x), no MSAA, texture packs, upscaling, HDR or post-processing. GL texture rows
 * are PSP rows (row 0 is the lowest address); the window presentation flips the picture. */
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <sys/stat.h>
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>

#include <GLES3/gl32.h>
#include <SDL3/SDL.h>

#include "psp_rt.h"
#include "rt_frames.h"
#include "rt_gpu.h"
#include "rt_gpu_hw.h"
#include "gl_proxy.h"       /* after the GL and SDL headers: GL calls go through gl_proxy.c */
#include "gl_proxy_core.h"
#include "bifrost_timeline.h"
#include "bifrost_menu.h"

/* the per-draw timers (the report's per-frame breakdown) only with BIFROST_GPU_TIMING set: a
 * clock read for each of thousands of draws a frame costs several ms */
/* the program in use: glUseProgram to the same program still costs the Mali driver time */
static GLuint g_cur_prog;
static void use_prog(GLuint p) {
    if (p == g_cur_prog) return;
    g_cur_prog = p;
    glUseProgram(p);
}

static inline uint64_t tns(void) {
    static int on = -1;
    if (on < 0) on = getenv("BIFROST_GPU_TIMING") != NULL;
    return on ? SDL_GetTicksNS() : 0;
}

GpuOptions rt_gpu_opt;

#define DISP_W 480
#define DISP_H 272
#define MAX_TARGETS 64
#define MAX_SAMPLERS 256
#define MAX_SNAPS 512
#define TEX_SLOTS 16384 /* power of two */
#define F_SRCFIX 128u
#define F_TEXOPAQUE 256u
#define F_INPLACE 512u   /* samples part of a render target: the shader wraps inside that part (sizes in mode[3] bits 16..23) */
#define F_CLAMPS 1024u   /* with F_INPLACE: clamp s / t, else repeat */
#define F_CLAMPT 2048u
#define F_SHADER 0xFFFu  /* the flags a specialised program fixes */
#define VRAM_LO 0x04000000u
#define VRAM_HI 0x04200000u

/* --- options: the same flags as rt_gpu.c, so launch commands stay compatible --------------- */
int rt_gpu_option(int argc, char **argv, int *i) {
    const char *a = argv[*i], *v = *i + 1 < argc ? argv[*i + 1] : NULL;
    GpuOptions *o = &rt_gpu_opt;
    if (!strcmp(a, "--fxaa")) { o->fxaa = 1; return 1; }
    if (!strcmp(a, "--vsync")) { o->vsync = 1; return 1; }
    if (!strcmp(a, "--crt")) { o->crt = 1; return 1; }
    if (!strcmp(a, "--show-fps")) { o->show_fps = 1; return 1; }
    if (!strcmp(a, "--show-input")) { o->show_input = 1; return 1; }
    if (!strcmp(a, "--hud-edges")) { o->hud_edges = 1; return 1; }
    if (!strcmp(a, "--hdr")) {
        o->hdr = 1;
        if (v && (!strcmp(v, "scrgb") || !strcmp(v, "hdr10") || !strcmp(v, "auto"))) (*i)++;
        return 1;
    }
    if (!v) return 0;
    if (!strcmp(a, "--res-scale")) o->res_scale = atoi(v);
    else if (!strcmp(a, "--fx-scale")) o->fx_scale = atoi(v);
    else if (!strcmp(a, "--msaa")) o->msaa = atoi(v);
    else if (!strcmp(a, "--aniso")) o->aniso = atoi(v);
    else if (!strcmp(a, "--lod-bias")) o->lod_bias = (float)atof(v);
    else if (!strcmp(a, "--paper-white")) o->paper_white = (float)atof(v);
    else if (!strcmp(a, "--peak-nits")) o->peak_nits = (float)atof(v);
    else if (!strcmp(a, "--sharpen")) o->sharpen = (float)atof(v);
    else if (!strcmp(a, "--fps")) o->fps = (float)atof(v);
    else if (!strcmp(a, "--texture-dump")) o->texture_dump = v;
    else if (!strcmp(a, "--texture-pack")) o->texture_pack = v;
    else if (!strcmp(a, "--tex-upscale")) o->tex_upscale = atoi(v);
    else if (!strcmp(a, "--gpu-power")) o->low_power = !strcmp(v, "low");
    else if (!strcmp(a, "--aspect")) {
        const char *colon = strchr(v, ':');
        double w = atof(v), h = colon ? atof(colon + 1) : 1.0;
        o->aspect = h > 0 && w / h >= 1.0 && w / h <= 4.0 ? (float)(w / h) : 0.0f;
    } else return 0;
    (*i)++;
    return 1;
}

typedef struct {
    uint32_t addr, pitch;
    int bpp, fmt, w, h;
    int ux0, uy0, ux1, uy1;    /* area drawn or uploaded: [ux0, ux1) x [uy0, uy1) */
    float k;                   /* stored at k times the PSP's resolution (BIFROST_RES); everything else here counts PSP pixels */
    int pw, ph;                /* stored size */
    GLuint tex, ds, fbo;
    uint64_t seq;
    uint32_t version;
    uint64_t drawn_frame;
    uint64_t zc_frame, zc_part;  /* the last frame in which the game cleared the whole screen's depth, and the one zc_rows counts for */
    float zc_rows, zc_val;
    uint64_t mem_hash;
    int stencil_dirty;
} Target;
float bifrost_lodslope;  /* GE_CMD_TEXLODSLOPE of the draw, set by rt_gesoft's gpu_setup */
static void hd_open(void);
typedef struct { uint64_t key; GLuint tex; int w, h, levels; uint64_t used; int hd, hd_asked, hd_levels; GLuint hd_tex; } TexEntry;  /* hd: 1 + its place in the texture pack; 0: not in it */
typedef struct { GLuint tex, fbo; int w, h, busy, target, x, y; uint32_t version; uint64_t used; } Snap;
typedef struct { uint32_t key; GLuint s; } Samp;

/* Everything a merged draw must share. Zeroed before it is filled, so it compares with memcmp. */
typedef struct {
    int target;
    GLuint tex, sampler;
    int sx, sy, sw, sh;
    int blend;
    GLenum bsrc, bdst, beq;
    float bc[3];
    int cmask;                 /* 1 r, 2 g, 4 b, 8 a */
    GLenum zfunc;
    int zwrite;
    int stencil;
    GLenum sfunc, sfail, szfail, szpass;
    int sref, scmask, swmask;
    uint32_t mode[4];
    float env[3], fogcol[3], fixa[3], zrange[2];
    float uvx[4];
    float lod;
    int lod_const;             /* 1: lod is the level; 2: the level is lod + log2(w) (the GE's slope mode); 0: GL's, with lod added */
    int hw, cull;              /* hardware-transformed vertices (rt_gpu_hw.h); cull 0 off, 1 keep CCW, 2 keep CW */
} DrawState;

static SDL_Window *g_win;
static SDL_GLContext g_ctx;
static int g_on;
static GLuint g_prog, g_present, g_empty_vao, g_white, g_read_fbo, g_draw_fbo, g_point, g_linear;
static GLint g_bound_fbo = -1;
static uint64_t g_binds;
static int g_vp[4] = { -1, -1, -1, -1 };
static void bind_fb(GLuint fbo) {
    if (g_bound_fbo == (GLint)fbo) return;
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    g_bound_fbo = (GLint)fbo;
    g_binds++;
}
static void set_vp(int x, int y, int w, int h) {
    if (g_vp[0] == x && g_vp[1] == y && g_vp[2] == w && g_vp[3] == h) return;
    glViewport(x, y, w, h);
    g_vp[0] = x; g_vp[1] = y; g_vp[2] = w; g_vp[3] = h;
}
/* a buffer of a ring is given storage once (and again only to grow); each fill is a
 * glBufferSubData. glBufferData every fill made the Mali driver allocate and map new memory. */
static size_t g_bufcap[16384];
static void buf_fill(GLenum target, GLuint name, size_t size, const void *data) {
    /* measured slower on the replay (64 against 59 ms a frame): only with BIFROST_BUFSUB */
    static int sub = -1;
    if (sub < 0) sub = getenv("BIFROST_BUFSUB") != NULL;
    if (!sub) { glBufferData(target, (GLsizeiptr)size, data, GL_STREAM_DRAW); return; }
    size_t *cap = name < 16384 ? &g_bufcap[name] : NULL;
    if (!cap || size > *cap) {
        size_t c = 64 * 1024;
        while (c < size) c *= 2;
        glBufferData(target, (GLsizeiptr)c, NULL, GL_DYNAMIC_DRAW);
        if (cap) *cap = c;
        else { glBufferSubData(target, 0, (GLsizeiptr)size, data); return; }
    }
    glBufferSubData(target, 0, (GLsizeiptr)size, data);
}
#define VB_RING 128
static GLuint g_ring_vao[VB_RING], g_ring_vbo[VB_RING];
static int g_ring;
static void next_vb(void) {
    g_ring = (g_ring + 1) % VB_RING;
    glBindVertexArray(g_ring_vao[g_ring]);
    glBindBuffer(GL_ARRAY_BUFFER, g_ring_vbo[g_ring]);
}
static ptrdiff_t ar_put(const void *data, size_t size, size_t align);
static GLint sw_vertices(const void *v, uint32_t n);  /* CPU-transformed vertices for the next glDrawArrays: its first vertex */
/* The arena: vertices, indices and parameter blocks of the batches go straight into buffers that stay mapped
 * (GL_EXT_buffer_storage). A batch used to fill three buffers of its own with glBufferData, which cost the
 * GL thread about 10 ms a frame in fights and one more copy. A quarter of each buffer holds one frame, with a
 * fence: the quarter is written again when the GPU is done with it. A batch that does not fit goes the old
 * way. BIFROST_NO_ARENA=1: all of them. */
#define AR_SEGS 4
#define AR_SEG ((size_t)6 << 20)
#define AR_WIN 65536u  /* texels in a parameter window: what GLES 3.2 guarantees for a texture buffer */
#define AR_WINS 2      /* windows per frame */
static uint8_t *g_ar, *g_arp;
static GLuint g_ar_bo, g_arp_bo, g_ar_hw_vao, g_ar_sw_vao, g_arp_tex[AR_SEGS * AR_WINS];
static int g_ar_seg, g_arp_win;
static size_t g_ar_pos;       /* in the frame's quarter */
static uint32_t g_arp_pos;    /* in the window */
static int g_par_base = -1;   /* the batch's first texel in the window; -1: the batch uploads its own buffer */
static uint32_t g_par_lim;    /* texels the batch may have */
static unsigned long long g_ar_miss;
/* offset in the buffer, a multiple of `align` (the vertex size: GL counts whole vertices), or -1 */
static ptrdiff_t ar_put(const void *data, size_t size, size_t align) {
    if (!g_ar) return -1;
    size_t end = (size_t)(g_ar_seg + 1) * AR_SEG, o = (size_t)g_ar_seg * AR_SEG + g_ar_pos;
    o = (o + align - 1) / align * align;
    if (o + size > end) { g_ar_miss++; return -1; }
    memcpy(g_ar + o, data, size);
    g_ar_pos = o + size - (size_t)g_ar_seg * AR_SEG;
    return (ptrdiff_t)o;
}
/* A hardware batch whose vertices go straight into the arena (the vertex thread writes them there): where it
 * starts, or -1 when it collects them in g_hverts. It stays in one piece: nothing else may be put after it
 * until it is drawn (g_hb_end). */
static ptrdiff_t g_hb = -1;
static size_t g_hb_end;
static uint64_t g_hb_seq;  /* its last job */
static int hb_fits(size_t at, size_t verts, size_t idx) {  /* with its indices, which follow at the flush */
    return at + verts * sizeof(GpuHwVertex) + idx * sizeof(uint32_t) + 4 <= (size_t)(g_ar_seg + 1) * AR_SEG;
}
static void ar_next_frame(void) {
    if (!g_ar) return;
    px_fence(g_ar_seg);
    g_ar_seg = (g_ar_seg + 1) % AR_SEGS;
    px_fence_wait(g_ar_seg);
    g_ar_pos = 0;
    g_arp_win = 0;
    g_arp_pos = 0;
}
static GLuint g_copy;
static GLint c_off;
static GLint u_scr, u_mode, u_env, u_fogcol, u_fixa, u_zr, u_uvx, p_src, p_size;

/* hardware transform (rt_gpu_hw.h): its program, vertex arrays with an index buffer, and the
 * per-draw parameter blocks, uploaded at each flush into the next texture of a ring */
typedef struct { GLint scr, mode, env, fogcol, fixa, zr, uvx; } Locs;
static Locs g_locs, g_hlocs;
static GLuint g_prog_hw;
static const char *g_hw_vs;      /* the hardware transform vertex shader, with its header */
/* BIFROST_MULTITEX: a hardware batch holds up to MT_SLOTS textures (slot 0 on unit 0, slot k on unit k + 1) */
#define MT_SLOTS 8
static int g_mt;
static GLuint g_bt[MT_SLOTS], g_bs[MT_SLOTS];
static int g_nbt;
static uint32_t g_state_epoch = 1;  /* see rt_gpu_draw_hw */
static unsigned long long g_mt_joined;
static void mt_units(GLuint prog) {
    if (!g_mt) return;
    char nm[16];
    for (int k = 1; k < MT_SLOTS; k++) { snprintf(nm, sizeof(nm), "u_tex%d", k); glUniform1i(glGetUniformLocation(prog, nm), k + 1); }
}
#define HW_RING 64
static GLuint g_hw_vao[HW_RING], g_hw_vbo[HW_RING], g_hw_ebo[HW_RING];
static int g_hw_ring;
#define PAR_W 1024
#define PAR_H 8
#define PAR_TEXELS_TEX (PAR_W * PAR_H)
#define PAR_TEXELS_BUF 64000  /* under the smallest GL_MAX_TEXTURE_BUFFER_SIZE GLES allows */
static int g_par_buf_mode;      /* parameters in a texture buffer, refilled with glBufferData */
static uint32_t g_par_texels = PAR_TEXELS_TEX;
static int64_t g_par_last = -1;  /* first texel of the batch's last block, for reuse */
static uint32_t g_par_last_n;
static GLuint g_par_bo[256];  /* PAR_RING */
#define PAR_RING 256  /* about 8 frames of batches: a texture is not refilled while the GPU may still read it */
static GLuint g_par_tex[PAR_RING];
static int g_par_ring;
static float *g_par;            /* PAR_W x PAR_H vec4s */
static uint32_t g_npar;         /* parameter texels in the pending batch */
static GpuHwVertex *g_hverts;
static size_t g_nhverts, g_hvcap;
static uint32_t *g_hidx;
static size_t g_nhidx, g_hicap;
static Target g_targets[MAX_TARGETS];
static int g_ntargets;
static uint64_t g_seq;
static Snap g_snaps[MAX_SNAPS];
static int g_nsnaps;
static Samp g_samps[MAX_SAMPLERS];
static int g_nsamps;
static TexEntry *g_tex;
static size_t g_tex_count;
static GpuVertex *g_verts;
static size_t g_nverts, g_vcap;
static DrawState g_pend;
static int g_pending;
static uint32_t *g_dl;
static size_t g_dlcap;
static uint32_t g_disp[16];
static int g_ndisp;
static uint64_t g_frame;
static int g_xfer_gpu;
static struct {
    uint64_t frames, draws, merged, gl_draws, verts, uploads, upload_bytes, targets, snapshots, target_uploads, gpu_copies, readbacks,
        resolves, fills, swap_ns, swap_max, gl_errors, direct, flush_ns, copy_ns, resolve_ns, draw_ns, upload_ns, drawcall_ns, seg_ns[5], splits, par_reused, programs, skipped, fx_skipped, hw_draws, hw_batches, hw_verts, state_cached;
} g_st;

static void grow(void **p, size_t *cap, size_t need, size_t elem) {
    if (need <= *cap) return;
    size_t n = *cap ? *cap : 1024;
    while (n < need) n *= 2;
    void *q = realloc(*p, n * elem);
    if (!q) { fprintf(stderr, "[gpu] out of memory\n"); exit(1); }
    *p = q;
    *cap = n;
}
static int imin(int a, int b) { return a < b ? a : b; }
static int imax(int a, int b) { return a > b ? a : b; }

int rt_gpu_active(void) { return g_on; }
int rt_gpu_scale(void) { return 1; }
int rt_gpu_capture_full(void) { return 0; }
float rt_gpu_aspect_squeeze(void) { return 1.0f; }
int rt_gpu_shown_fb(uint32_t addr) {
    for (int i = 0; i < g_ndisp; i++) if (g_disp[i] == addr) return 1;
    return 0;
}

/* --- PSP pixels, packed and expanded as the software renderer does ---------------------- */
static uint32_t pixel_in(const uint8_t *p, int fmt) {
    uint32_t v = (uint32_t)p[0] | (uint32_t)p[1] << 8, r, g, b, a;
    switch (fmt) {
    case 0:
        r = v & 31; g = (v >> 5) & 63; b = (v >> 11) & 31;
        return ((r << 3) | (r >> 2)) | ((g << 2) | (g >> 4)) << 8 | ((b << 3) | (b >> 2)) << 16 | 0xFF000000u;
    case 1:
        r = v & 31; g = (v >> 5) & 31; b = (v >> 10) & 31; a = v >> 15;
        return ((r << 3) | (r >> 2)) | ((g << 3) | (g >> 2)) << 8 | ((b << 3) | (b >> 2)) << 16 | (a ? 0xFF000000u : 0);
    case 2:
        r = v & 15; g = (v >> 4) & 15; b = (v >> 8) & 15; a = v >> 12;
        return r * 17 | (g * 17) << 8 | (b * 17) << 16 | (a * 17) << 24;
    default: { uint32_t c; memcpy(&c, p, 4); return c; }
    }
}

static void pixel_out(uint8_t *p, uint32_t c, int fmt) {
    uint32_t v;
    switch (fmt) {
    case 0: v = ((c >> 3) & 0x1F) | (((c >> 10) & 0x3F) << 5) | (((c >> 19) & 0x1F) << 11); break;
    case 1: v = ((c >> 3) & 0x1F) | (((c >> 11) & 0x1F) << 5) | (((c >> 19) & 0x1F) << 10) | ((c >> 31) << 15); break;
    case 2: v = ((c >> 4) & 0xF) | (((c >> 12) & 0xF) << 4) | (((c >> 20) & 0xF) << 8) | (((c >> 28) & 0xF) << 12); break;
    default: memcpy(p, &c, 4); return;
    }
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void color3(uint32_t c, float out[3]) {
    for (int i = 0; i < 3; i++) out[i] = ((c >> (8 * i)) & 0xFF) / 255.0f;
}

static void check_gl(const char *where) {
    GLenum e = glGetError();
    if (e == GL_NO_ERROR) return;
    if (g_st.gl_errors++ < 8) fprintf(stderr, "[gpu] GL error 0x%04X after %s\n", e, where);
    while (glGetError() != GL_NO_ERROR) {}
}

/* --- shaders ------------------------------------------------------------------------ */
/* ge.hlsl in GLSL ES 3.00. Colours and fog interpolate in screen space as on the PSP: GLES 3.0
 * has no noperspective, so the vertex shader multiplies them by clip w and the fragment shader
 * by gl_FragCoord.w (1/w interpolated in screen space). */
static const char k_vs[] =
    "#version 300 es\n"
    "layout(location=0) in highp vec4 a_p; layout(location=1) in highp vec3 a_uvq;\n"
    "layout(location=2) in mediump vec4 a_c0; layout(location=3) in mediump vec4 a_c1; layout(location=4) in highp float a_fog;\n"
    "uniform highp vec2 u_scr;\n"
    "out highp vec3 v_uvq; out highp vec4 v_c0w; out highp vec4 v_c1w;\n"
    "void main() {\n"
    "  float w = a_p.w;\n"
    "  gl_Position = vec4((a_p.x * u_scr.x - 1.0) * w, (a_p.y * u_scr.y - 1.0) * w, (a_p.z * (2.0 / 65535.0) - 1.0) * w, w);\n"
    "  v_uvq = a_uvq; v_c0w = a_c0 * w; v_c1w = vec4(a_c1.rgb, a_fog) * w;\n"
    "}\n";

/* hardware transform: rt_gesoft.c transform_vertex, do_lighting and project() on the GPU. Each
 * vertex reads its draw's parameter block (rt_gesoft.c gpu_hw_params) from u_par. */
static const char k_hw_head_buf[] =
    "#version 320 es\n"
    "precision highp float; precision highp int;\n"
    "uniform highp samplerBuffer u_par;\n"
    "vec4 Pk(int k) { return texelFetch(u_par, k); }\n";
static const char k_hw_head_tex[] =
    "#version 300 es\n"
    "precision highp float; precision highp int;\n"
    "uniform highp sampler2D u_par;\n"
    "vec4 Pk(int k) { return texelFetch(u_par, ivec2(k & 1023, k >> 10), 0); }\n";
static const char k_vs_hw[] =
    "layout(location=0) in vec3 a_pos; layout(location=1) in vec3 a_nrm; layout(location=2) in vec2 a_uv;\n"
    "layout(location=3) in mediump vec4 a_col; layout(location=4) in vec4 a_w0; layout(location=5) in vec4 a_w1;\n"
    "layout(location=6) in float a_id;\n"
    "uniform vec2 u_scr;\n"
    "out highp vec3 v_uvq; out highp vec4 v_c0w; out highp vec4 v_c1w;\n"
    "flat out int v_unit;\n"
    "int g_base;\n"
    "vec4 P(int i) { return Pk(g_base + i); }\n"
    "float lpow(float v, float e) { return e <= 0.0 ? 1.0 : (v > 0.0 ? pow(v, e) : v); }\n"
    "vec3 safe_norm(vec3 v) { float l = length(v); return l > 0.0 ? v / l : vec3(0.0, 0.0, 1.0); }\n"
    "void main() {\n"
    "  int idv = int(a_id + 0.5); g_base = idv & 65535; v_unit = idv >> 16;\n"
    "  vec4 f8 = P(8), f11 = P(11), f12 = P(12), f13 = P(13);\n"
    "  vec3 pos = a_pos, nrm = f11.w > 0.5 ? a_nrm : f12.xyz;\n"
    "  int nb = int(f8.w + 0.5);\n"
    "  if (nb > 0) {\n"
    "    vec4 s0 = vec4(0.0), s1 = vec4(0.0), s2 = vec4(0.0); int bo = int(f13.w + 0.5);\n"
    "    for (int j = 0; j < 8; j++) {\n"
    "      if (j >= nb) break;\n"
    "      float w = (j < 4 ? a_w0[j] : a_w1[j - 4]) * (1.0 / 32768.0);\n"
    "      if (w != 0.0) { s0 += w * P(bo + 3 * j); s1 += w * P(bo + 1 + 3 * j); s2 += w * P(bo + 2 + 3 * j); }\n"
    "    }\n"
    "    vec4 p4 = vec4(pos, 1.0), n4 = vec4(nrm, 0.0);\n"
    "    pos = vec3(dot(p4, s0), dot(p4, s1), dot(p4, s2));\n"
    "    nrm = vec3(dot(n4, s0), dot(n4, s1), dot(n4, s2));\n"
    "  }\n"
    "  if (f12.w > 0.5) nrm = -nrm;\n"
    "  vec4 mp = vec4(pos, 1.0);\n"
    "  vec4 w0 = P(0), w1 = P(1), w2 = P(2);\n"
    "  vec3 wp = vec3(dot(mp, w0), dot(mp, w1), dot(mp, w2));\n"
    "  vec4 wp4 = vec4(wp, 1.0);\n"
    "  vec4 clip = vec4(dot(wp4, P(3)), dot(wp4, P(4)), dot(wp4, P(5)), dot(wp4, P(6)));\n"
    "  vec4 f7 = P(7);\n"
    "  float w = clip.w;\n"
    "  gl_Position = vec4((clip.x * f7.x + f8.x * w) * u_scr.x - w, (clip.y * f7.y + f8.y * w) * u_scr.y - w,\n"
    "                     (clip.z * f7.z + f8.z * w) * (2.0 / 65535.0) - w, w);\n"
    "  vec4 f9 = P(9);\n"
    "  vec2 uv = f11.z > 0.5 ? a_uv * f9.xy + f9.zw : f11.xy;\n"
    "  vec4 col = f13.x > 0.5 ? a_col : P(14);\n"
    "  vec4 c0 = col; vec3 c1 = vec3(0.0);\n"
    "  if (f13.y > 0.5) {\n"
    "    vec3 n4w = vec3(dot(vec4(nrm, 0.0), w0), dot(vec4(nrm, 0.0), w1), dot(vec4(nrm, 0.0), w2));\n"
    "    vec3 wn = safe_norm(n4w);\n"
    "    vec4 f20 = P(20), f21 = P(21);\n"
    "    vec4 mac = f20.y > 0.5 ? col : P(15), mdc = f20.z > 0.5 ? col : P(16), msc = f20.w > 0.5 ? col : P(17);\n"
    "    vec4 fin = P(19) + mac * P(18);\n"
    "    vec3 spec = vec3(0.0);\n"
    "    for (int li = 0; li < 4; li++) {\n"
    "      int b = 22 + 8 * li;\n"
    "      vec4 k = P(b + 6);\n"
    "      if (k.x < 0.5) continue;\n"
    "      vec3 L = P(b).xyz; float att = 1.0;\n"
    "      if (k.y < 0.5) {\n"
    "        L -= wp; float d = length(L); L = d > 0.0 ? L / d : vec3(0.0, 0.0, 1.0);\n"
    "        vec3 a = P(b + 2).xyz; float at = 1.0 / (a.x + a.y * d + a.z * d * d);\n"
    "        att = at > 0.0 ? min(at, 1.0) : 0.0;\n"
    "      }\n"
    "      if (k.z > 0.5) { vec4 ce = P(b + 7); float raw = dot(P(b + 1).xyz, L); att *= raw >= ce.x ? lpow(raw, ce.y) : 0.0; }\n"
    "      fin += P(b + 3) * mac * att;\n"
    "      float df = dot(L, wn);\n"
    "      if (k.w > 1.5) df = lpow(df, f20.x);\n"
    "      if (df > 0.0) fin += P(b + 4) * mdc * (att * df);\n"
    "      if (k.w > 0.5 && k.w < 1.5 && df >= 0.0) {\n"
    "        float sf = lpow(dot(safe_norm(L + vec3(0.0, 0.0, 1.0)), wn), f20.x);\n"
    "        if (sf > 0.0) spec += (P(b + 5) * msc).rgb * (att * sf);\n"
    "      }\n"
    "    }\n"
    "    c0 = clamp(fin + (f21.y > 0.5 ? vec4(spec, 0.0) : vec4(0.0)), 0.0, 1.0);\n"
    "    c1 = f21.x > 0.5 ? clamp(spec, 0.0, 1.0) : vec3(0.0);\n"
    "  }\n"
    "  float fog = f13.z > 0.5 ? dot(mp, P(10)) : 1.0;\n"
    "  v_uvq = vec3(uv, 1.0); v_c0w = c0 * w; v_c1w = vec4(c1, fog) * w;\n"
    "}\n";

static const char k_fs[] =
    "#version 300 es\n"
    "precision highp float; precision highp int;\n"
    "in highp vec3 v_uvq; in highp vec4 v_c0w; in highp vec4 v_c1w; out vec4 o;\n"
    "uniform sampler2D u_tex; uniform uvec4 u_mode; uniform vec3 u_env; uniform vec3 u_fogcol; uniform vec3 u_fixa;\n"
    "uniform highp vec4 u_uvx;\n" /* scale and offset into a render target sampled in place */
    "uniform vec4 u_zr;\n" /* x, y: depth range; z: LOD bias or constant level; w: 1 when constant */
    /* a specialised program (spec_program) defines these as constants: the compiler then drops
     * the branches and, for most draws, the discards that turn off Mali's early depth test */
    "#ifndef MODE_X\n#define MODE_X u_mode.x\n#define MODE_Y u_mode.y\n#define MODE_Z u_mode.z\n#define LODC (u_zr.w > 0.5)\n#define LODS (u_zr.w > 1.5)\n#endif\n"
    /* HWMT (BIFROST_MULTITEX, hardware draws): up to 8 textures in one batch, each draw's slot in v_unit */
    "#ifdef HWMT\n"
    /* HWMT is the number of units the batch may use (1, 2, 4 or 8): the Mali-G31 pays for the whole switch
     * at every pixel, 11 ms a frame where the game draws many see-through layers */
    "#if HWMT > 1\nflat in int v_unit; uniform sampler2D u_tex1;\n#endif\n"
    "#if HWMT > 2\nuniform sampler2D u_tex2, u_tex3;\n#endif\n"
    "#if HWMT > 4\nuniform sampler2D u_tex4, u_tex5, u_tex6, u_tex7;\n#endif\n"
    "#define TS1(s) (LODC ? textureLod(s, uv, b) : texture(s, uv, b))\n"
    "vec4 TS(highp vec2 uv, float b) {\n"
    "#if HWMT == 1\n  return TS1(u_tex);\n"
    "#elif HWMT == 2\n  if (v_unit == 1) return TS1(u_tex1); return TS1(u_tex);\n"
    "#else\n"
    "  switch (v_unit) { case 1: return TS1(u_tex1); case 2: return TS1(u_tex2); case 3: return TS1(u_tex3);\n"
    "#if HWMT > 4\n"
    "    case 4: return TS1(u_tex4); case 5: return TS1(u_tex5); case 6: return TS1(u_tex6); case 7: return TS1(u_tex7);\n"
    "#endif\n"
    "    default: return TS1(u_tex); }\n"
    "#endif\n"
    "}\n"
    "#else\n"
    "vec4 TS(highp vec2 uv, float b) { return LODC ? textureLod(u_tex, uv, b) : texture(u_tex, uv, b); }\n"
    "#endif\n"
    "bool atest(uint f, uint a, uint r) {\n"
    "  if (f == 0u) return false; if (f == 2u) return a == r; if (f == 3u) return a != r;\n"
    "  if (f == 4u) return a < r; if (f == 5u) return a <= r; if (f == 6u) return a > r;\n"
    "  if (f == 7u) return a >= r; return true;\n"
    "}\n"
    "void main() {\n"
    "  uint flags = MODE_X;\n"
    "  if ((flags & 64u) != 0u && (gl_FragCoord.z < u_zr.x || gl_FragCoord.z > u_zr.y)) discard;\n"
    "  float iw = gl_FragCoord.w;\n"
    "  vec4 c = v_c0w * iw;\n"
    "  if ((flags & 16u) != 0u) { o = c; return; }\n"
    "  if ((flags & 1u) != 0u) {\n"
    "    highp vec2 uv = (flags & 8u) != 0u ? v_uvq.xy / v_uvq.z : v_uvq.xy;\n"
    /* the sampler would clamp or repeat at the edges of the whole target, and read what lies around the
     * texture (the first level's floor shadows showed the noise below them as rainbow streaks) */
    "    if ((flags & 512u) != 0u) {\n"
    "      if ((flags & 1024u) == 0u) uv.x = fract(uv.x);\n"
    "      if ((flags & 2048u) == 0u) uv.y = fract(uv.y);\n"
    "      highp vec2 h = 0.5 / vec2(uvec2(1u) << uvec2((u_mode.w >> 16u) & 15u, (u_mode.w >> 20u) & 15u));\n"
    "      uv = clamp(uv, h, 1.0 - h);\n"
    "    }\n"
    "    uv = uv * u_uvx.xy + u_uvx.zw;\n"
    /* the GE's slope mode: the level follows the distance, log2(2 w slope) (u_zr.z holds the constant part) */
    "    vec4 t = TS(uv, LODS ? u_zr.z - log2(iw) : u_zr.z);\n"
    "    if ((flags & 256u) != 0u) t.a = 1.0;\n"
    "    float k = (flags & 4u) != 0u ? 2.0 : 1.0;\n"
    "    bool rgba = (flags & 2u) != 0u;\n"
    "    vec3 rgb; float a = c.a; uint fn = MODE_Y;\n"
    "    if (fn == 0u) { rgb = c.rgb * t.rgb * k; if (rgba) a = c.a * t.a; }\n"
    "    else if (fn == 1u) { rgb = (rgba ? mix(c.rgb, t.rgb, t.a) : t.rgb) * k; }\n"
    "    else if (fn == 2u) { rgb = mix(c.rgb, u_env, t.rgb) * k; if (rgba) a = c.a * t.a; }\n"
    "    else if (fn == 3u) { rgb = t.rgb * k; if (rgba) a = t.a; }\n"
    "    else { rgb = (c.rgb + t.rgb) * k; if (rgba) a = c.a * t.a; }\n"
    "    c = vec4(rgb, a);\n"
    "  }\n"
    "  vec4 e = v_c1w * iw;\n"
    "  c.rgb += e.rgb;\n"
    "  c = clamp(c, 0.0, 1.0);\n"
    "  uint a8 = uint(round(c.a * 255.0));\n"
    "  if (!atest(MODE_Z, a8 & (u_mode.w >> 8u), u_mode.w & 255u)) discard;\n"
    "  if ((flags & 32u) != 0u) c.rgb = mix(u_fogcol, c.rgb, clamp(e.a, 0.0, 1.0));\n"
    "  if ((flags & 128u) != 0u) c.rgb *= u_fixa;\n"
    "  o = c;\n"
    "}\n";

/* the displayed framebuffer into the window: one triangle over the viewport, rows flipped */
static const char k_present_vs[] =
    "#version 300 es\n"
    "uniform highp vec4 u_src; uniform highp vec2 u_size; out highp vec2 v_uv;\n"
    "void main() {\n"
    "  vec2 p = vec2(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0);\n"
    "  vec2 t = (p + 1.0) * 0.5;\n"
    "  v_uv = vec2(mix(u_src.x, u_src.z, t.x), mix(u_src.w, u_src.y, t.y)) / u_size;\n"
    "  gl_Position = vec4(p, 0.0, 1.0);\n"
    "}\n";
static const char k_present_fs[] =
    "#version 300 es\n"
    "precision mediump float; in highp vec2 v_uv; out vec4 o; uniform sampler2D u_tex;\n"
    "void main() { o = vec4(texture(u_tex, v_uv).rgb, 1.0); }\n";

/* a render-target region into a snapshot texture, pixel for pixel, as a draw: on Mali a draw into
 * another framebuffer is queued, where glBlitFramebuffer out of the current one waits for the GPU */
static const char k_copy_vs[] =
    "#version 300 es\n"
    "void main() { gl_Position = vec4(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0, 0.0, 1.0); }\n";
static const char k_copy_fs[] =
    "#version 300 es\n"
    "precision mediump float; out vec4 o; uniform sampler2D u_tex; uniform ivec2 u_off;\n"
    "void main() { o = texelFetch(u_tex, min(ivec2(gl_FragCoord.xy) + u_off, textureSize(u_tex, 0) - 1), 0); }\n";

static GLuint compile(GLenum stage, const char *src) {
    GLuint s = glCreateShader(stage);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048] = { 0 };
        glGetShaderInfoLog(s, sizeof(log), NULL, log);
        fprintf(stderr, "[gpu] shader compile: %s\n", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

static uint64_t g_link_ns, g_links, g_texup_ns;  /* for the slow list report */
static uint64_t g_links_cached, g_links_later;
static GLuint link_program_impl(const char *vs_src, const char *fs_src);

/* Compiled programs are kept on disk: the Mali driver takes about 0.4 s for each, which stopped the
 * first level for 3 s twice. One file per program in BIFROST_SHADER_CACHE (default "shader-cache" in
 * the working directory, 0: off), named by the driver's version and both sources; a file the driver
 * does not take, or a damaged one, is built anew. */
static uint64_t fnv(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001B3ull;
    return h;
}
#define FNV0 0xCBF29CE484222325ull
typedef struct { char magic[8]; uint64_t key, check; uint32_t format, size; } CacheHead;
static const char *cache_dir(void) {
    static const char *dir;
    static int read;
    if (!read) {
        read = 1;
        dir = getenv("BIFROST_SHADER_CACHE");
        if (!dir) dir = "shader-cache";
        if (!strcmp(dir, "0")) dir = NULL;
        GLint n = 0;
        glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &n);
        if (n < 1) dir = NULL;
        if (dir) mkdir(dir, 0755);
    }
    return dir;
}
static uint64_t cache_key(const char *vs, const char *fs) {
    static uint64_t drv;
    if (!drv) {
        const char *a = (const char *)glGetString(GL_RENDERER), *b = (const char *)glGetString(GL_VERSION);
        drv = FNV0;
        if (a) drv = fnv(drv, a, strlen(a) + 1);
        if (b) drv = fnv(drv, b, strlen(b) + 1);
    }
    return fnv(fnv(drv, vs, strlen(vs) + 1), fs, strlen(fs) + 1);
}
static GLuint cache_load(const char *path, uint64_t key) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    CacheHead h;
    GLuint p = 0;
    uint8_t *d = NULL;
    if (fread(&h, sizeof(h), 1, f) == 1 && !memcmp(h.magic, "BFSHDR1", 8) && h.key == key && h.size && h.size < (8u << 20) &&
        (d = malloc(h.size)) != NULL && fread(d, 1, h.size, f) == h.size && fnv(FNV0, d, h.size) == h.check) {
        GLint ok = 0;
        p = glCreateProgram();
        glProgramBinary(p, h.format, d, (GLsizei)h.size);
        glGetProgramiv(p, GL_LINK_STATUS, &ok);
        if (!ok) { glDeleteProgram(p); p = 0; while (glGetError() != GL_NO_ERROR) {} }
    }
    free(d);
    fclose(f);
    return p;
}
static void cache_store(const char *path, uint64_t key, GLuint p) {
    GLint n = 0;
    GLsizei got = 0;
    GLenum format = 0;
    glGetProgramiv(p, GL_PROGRAM_BINARY_LENGTH, &n);
    uint8_t *d = n > 0 ? malloc((size_t)n) : NULL;
    if (!d) return;
    glGetProgramBinary(p, n, &got, &format, d);
    if (got > 0) {
        char tmp[600];
        CacheHead h = { "BFSHDR1", key, fnv(FNV0, d, (size_t)got), format, (uint32_t)got };
        snprintf(tmp, sizeof(tmp), "%s.tmp", path);
        FILE *f = fopen(tmp, "wb");
        if (f) {
            int ok = fwrite(&h, sizeof(h), 1, f) == 1 && fwrite(d, 1, (size_t)got, f) == (size_t)got;
            ok &= fclose(f) == 0;
            if (!ok || rename(tmp, path) != 0) remove(tmp);
        }
    }
    free(d);
}
static GLuint link_program(const char *vs_src, const char *fs_src) {
    uint64_t t0 = SDL_GetTicksNS(), key = 0;
    const char *dir = cache_dir();
    char path[560];
    GLuint p = 0;
    if (dir) {
        key = cache_key(vs_src, fs_src);
        snprintf(path, sizeof(path), "%.500s/%016llx.bin", dir, (unsigned long long)key);
        p = cache_load(path, key);
        if (p) g_links_cached++;
    }
    if (!p) {
        p = link_program_impl(vs_src, fs_src);
        if (p && dir) cache_store(path, key, p);
    }
    g_link_ns += SDL_GetTicksNS() - t0;
    g_links++;
    return p;
}
/* on the shader thread: the program goes into the cache */
static int build_into_cache(const char *vs_src, const char *fs_src, const char *path, uint64_t key) {
    GLuint p = link_program_impl(vs_src, fs_src);
    if (!p) return 0;
    cache_store(path, key, p);
    glDeleteProgram(p);
    return access(path, R_OK) == 0;
}
/* link_program without the wait: when the program is not in the cache it is built on the shader thread,
 * and *state stays 1 until that is done. The caller asks again, and draws with the uber program meanwhile. */
static GLuint link_program_later(const char *vs_src, const char *fs_src, int *state) {
    const char *dir = cache_dir();
    if (!dir) return link_program(vs_src, fs_src);
    const uint64_t key = cache_key(vs_src, fs_src);
    char path[560];
    snprintf(path, sizeof(path), "%.500s/%016llx.bin", dir, (unsigned long long)key);
    if (access(path, R_OK) != 0 && px_build(build_into_cache, vs_src, fs_src, path, key, state)) { g_links_later++; return 0; }
    return link_program(vs_src, fs_src);
}
static GLuint link_program_impl(const char *vs_src, const char *fs_src) {
    GLuint vs = compile(GL_VERTEX_SHADER, vs_src), fs = compile(GL_FRAGMENT_SHADER, fs_src), p = 0;
    if (vs && fs) {
        p = glCreateProgram();
        glAttachShader(p, vs);
        glAttachShader(p, fs);
        glProgramParameteri(p, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
        glLinkProgram(p);
        GLint ok = 0;
        glGetProgramiv(p, GL_LINK_STATUS, &ok);
        if (!ok) {
            char log[2048] = { 0 };
            glGetProgramInfoLog(p, sizeof(log), NULL, log);
            fprintf(stderr, "[gpu] program link: %s\n", log);
            glDeleteProgram(p);
            p = 0;
        }
    }
    if (vs) glDeleteShader(vs);
    if (fs) glDeleteShader(fs);
    return p;
}

/* --- device -------------------------------------------------------------------------- */
/* Called by the patched rt_host.c before it creates the window: the window then carries an
 * OpenGL ES 3.0 surface (on KMSDRM SDL picks the EGL configuration when it makes the window). */
void rt_gpu_gles_prepare_window(void) {
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 0);
}

static GLuint make_sampler(GLenum filter) {
    GLuint s;
    glGenSamplers(1, &s);
    glSamplerParameteri(s, GL_TEXTURE_MIN_FILTER, (GLint)filter);
    glSamplerParameteri(s, GL_TEXTURE_MAG_FILTER, (GLint)filter);
    glSamplerParameteri(s, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glSamplerParameteri(s, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return s;
}

static void hw_layout(void) {
    const GLsizei st = sizeof(GpuHwVertex);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, st, (void *)offsetof(GpuHwVertex, pos));
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, st, (void *)offsetof(GpuHwVertex, nrm));
    glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, st, (void *)offsetof(GpuHwVertex, uv));
    glVertexAttribPointer(3, 4, GL_UNSIGNED_BYTE, GL_TRUE, st, (void *)offsetof(GpuHwVertex, col));
    glVertexAttribPointer(4, 4, GL_UNSIGNED_SHORT, GL_FALSE, st, (void *)offsetof(GpuHwVertex, w));
    glVertexAttribPointer(5, 4, GL_UNSIGNED_SHORT, GL_FALSE, st, (void *)(offsetof(GpuHwVertex, w) + 4 * sizeof(uint16_t)));
    glVertexAttribPointer(6, 1, GL_FLOAT, GL_FALSE, st, (void *)offsetof(GpuHwVertex, id));
    for (GLuint i = 0; i < 7; i++) glEnableVertexAttribArray(i);
}
static void sw_layout(void) {
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(GpuVertex), (void *)offsetof(GpuVertex, x));
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(GpuVertex), (void *)offsetof(GpuVertex, s));
    glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(GpuVertex), (void *)offsetof(GpuVertex, c0));
    glVertexAttribPointer(3, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(GpuVertex), (void *)offsetof(GpuVertex, c1));
    glVertexAttribPointer(4, 1, GL_FLOAT, GL_FALSE, sizeof(GpuVertex), (void *)offsetof(GpuVertex, fog));
    for (GLuint i = 0; i < 5; i++) glEnableVertexAttribArray(i);
}

#ifndef GL_MAP_PERSISTENT_BIT_EXT
#define GL_MAP_PERSISTENT_BIT_EXT 0x0040
#define GL_MAP_COHERENT_BIT_EXT 0x0080
#endif
typedef void (*BufferStorageFn)(GLenum, GLsizeiptr, const void *, GLbitfield);
/* during start-up, when the GL context is still this thread's */
static void ar_init(void) {
    if (getenv("BIFROST_NO_ARENA") || !SDL_GL_ExtensionSupported("GL_EXT_buffer_storage")) return;
    BufferStorageFn storage = (BufferStorageFn)SDL_GL_GetProcAddress("glBufferStorageEXT");
    if (!storage) return;
    const GLbitfield fl = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT_EXT | GL_MAP_COHERENT_BIT_EXT;
    const size_t psize = (size_t)AR_SEGS * AR_WINS * AR_WIN * 16;
    glGenBuffers(1, &g_ar_bo);
    glGenBuffers(1, &g_arp_bo);
    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, g_ar_bo);
    storage(GL_ARRAY_BUFFER, (GLsizeiptr)(AR_SEGS * AR_SEG), NULL, fl);
    uint8_t *a = glMapBufferRange(GL_ARRAY_BUFFER, 0, (GLsizeiptr)(AR_SEGS * AR_SEG), fl);
    glBindBuffer(GL_TEXTURE_BUFFER, g_arp_bo);
    storage(GL_TEXTURE_BUFFER, (GLsizeiptr)psize, NULL, fl);
    g_arp = glMapBufferRange(GL_TEXTURE_BUFFER, 0, (GLsizeiptr)psize, fl);
    glGenTextures(AR_SEGS * AR_WINS, g_arp_tex);
    for (int i = 0; i < AR_SEGS * AR_WINS; i++) {
        glBindTexture(GL_TEXTURE_BUFFER, g_arp_tex[i]);
        glTexBufferRange(GL_TEXTURE_BUFFER, GL_RGBA32F, g_arp_bo, (GLintptr)((size_t)i * AR_WIN * 16), (GLsizeiptr)AR_WIN * 16);
    }
    glBindBuffer(GL_TEXTURE_BUFFER, 0);
    glGenVertexArrays(1, &g_ar_hw_vao);
    glBindVertexArray(g_ar_hw_vao);
    glBindBuffer(GL_ARRAY_BUFFER, g_ar_bo);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_ar_bo);
    hw_layout();
    glGenVertexArrays(1, &g_ar_sw_vao);
    glBindVertexArray(g_ar_sw_vao);
    glBindBuffer(GL_ARRAY_BUFFER, g_ar_bo);
    sw_layout();
    glBindVertexArray(0);
    int bad = !a || !g_arp;
    while (glGetError() != GL_NO_ERROR) bad = 1;
    if (bad) { fprintf(stderr, "[gpu] no arena: every batch uploads buffers of its own\n"); return; }
    g_ar = a;
    printf("[gpu] batches go into mapped buffers (%zu MB)\n", (AR_SEGS * AR_SEG + psize) >> 20);
}

int rt_gpu_init(void *window, const char *driver) {
    (void)driver;
    if (!window) { fprintf(stderr, "[gpu] the GLES renderer needs a window\n"); return 0; }
    if (rt_gpu_opt.res_scale > 1 || rt_gpu_opt.msaa > 1)
        printf("[gpu] GLES renderer: drawing at the PSP's resolution (1x, no MSAA)\n");
    g_win = window;
    g_ctx = SDL_GL_CreateContext(g_win);
    if (!g_ctx) { fprintf(stderr, "[gpu] SDL_GL_CreateContext: %s\n", SDL_GetError()); g_win = NULL; return 0; }
    SDL_GL_MakeCurrent(g_win, g_ctx);
    SDL_GL_SetSwapInterval(rt_gpu_opt.vsync ? 1 : 0);
    g_prog = link_program(k_vs, k_fs);
    g_present = link_program(k_present_vs, k_present_fs);
    g_copy = link_program(k_copy_vs, k_copy_fs);
    use_prog(g_copy);
    glUniform1i(glGetUniformLocation(g_copy, "u_tex"), 0);
    c_off = glGetUniformLocation(g_copy, "u_off");
    if (!g_prog || !g_present) {
        SDL_GL_DestroyContext(g_ctx);
        g_ctx = NULL;
        g_win = NULL;
        return 0;
    }
    use_prog(g_prog);
    glUniform1i(glGetUniformLocation(g_prog, "u_tex"), 0);
    u_scr = glGetUniformLocation(g_prog, "u_scr");
    u_mode = glGetUniformLocation(g_prog, "u_mode");
    u_env = glGetUniformLocation(g_prog, "u_env");
    u_fogcol = glGetUniformLocation(g_prog, "u_fogcol");
    u_fixa = glGetUniformLocation(g_prog, "u_fixa");
    u_zr = glGetUniformLocation(g_prog, "u_zr");
    u_uvx = glGetUniformLocation(g_prog, "u_uvx");
    g_locs = (Locs){ u_scr, u_mode, u_env, u_fogcol, u_fixa, u_zr, u_uvx };
    {
        static char src[16384];
        snprintf(src, sizeof(src), "%s%s", k_hw_head_buf, k_vs_hw);
        static char fs32[8192];
        /* GLSL ES needs one version in a program: the fragment shader as 3.20 too */
        { const char *e = getenv("BIFROST_MULTITEX"); g_mt = e && atoi(e) > 0; }
        snprintf(fs32, sizeof(fs32), "#version 320 es\n%s%s", g_mt ? "#define HWMT 8\n" : "", k_fs + strlen("#version 300 es\n"));
        g_prog_hw = getenv("BIFROST_PAR_TEX") ? 0 : link_program(src, fs32);
        g_par_buf_mode = g_prog_hw != 0;
        if (!g_prog_hw) g_mt = 0;
        g_hw_vs = src;
        if (!g_prog_hw) {
            snprintf(src, sizeof(src), "%s%s", k_hw_head_tex, k_vs_hw);
            g_prog_hw = link_program(src, k_fs);
        }
    }
    if (g_prog_hw) {
        use_prog(g_prog_hw);
        glUniform1i(glGetUniformLocation(g_prog_hw, "u_tex"), 0);
        glUniform1i(glGetUniformLocation(g_prog_hw, "u_par"), 1);
        mt_units(g_prog_hw);
        g_hlocs = (Locs){ glGetUniformLocation(g_prog_hw, "u_scr"), glGetUniformLocation(g_prog_hw, "u_mode"),
                          glGetUniformLocation(g_prog_hw, "u_env"), glGetUniformLocation(g_prog_hw, "u_fogcol"),
                          glGetUniformLocation(g_prog_hw, "u_fixa"), glGetUniformLocation(g_prog_hw, "u_zr"),
                          glGetUniformLocation(g_prog_hw, "u_uvx") };
        glGenTextures(PAR_RING, g_par_tex);
        if (g_par_buf_mode) {
            g_par_texels = PAR_TEXELS_BUF;
            glGenBuffers(PAR_RING, g_par_bo);
            for (int r = 0; r < PAR_RING; r++) {
                glBindBuffer(GL_TEXTURE_BUFFER, g_par_bo[r]);
                glBufferData(GL_TEXTURE_BUFFER, 16 * GPU_HW_BLOCK, NULL, GL_STREAM_DRAW);
                glBindTexture(GL_TEXTURE_BUFFER, g_par_tex[r]);
                glTexBuffer(GL_TEXTURE_BUFFER, GL_RGBA32F, g_par_bo[r]);
            }
            glBindBuffer(GL_TEXTURE_BUFFER, 0);
        } else for (int r = 0; r < PAR_RING; r++) {
            glBindTexture(GL_TEXTURE_2D, g_par_tex[r]);
            glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA32F, PAR_W, PAR_H);
            /* a float texture is not filterable: with the default mipmap filter it would be
             * incomplete and texelFetch would read zeros */
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        }
        g_par = calloc((size_t)PAR_TEXELS_BUF * 4, sizeof(float));
        glGenVertexArrays(HW_RING, g_hw_vao);
        glGenBuffers(HW_RING, g_hw_vbo);
        glGenBuffers(HW_RING, g_hw_ebo);
        for (int r = 0; r < HW_RING; r++) {
            glBindVertexArray(g_hw_vao[r]);
            glBindBuffer(GL_ARRAY_BUFFER, g_hw_vbo[r]);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_hw_ebo[r]);
            hw_layout();
        }
        glBindVertexArray(0);
        printf("[gpu] hardware transform and lighting on (parameters in a %s)\n", g_par_buf_mode ? "texture buffer" : "2D texture");
    } else {
        fprintf(stderr, "[gpu] the hardware transform program did not build: 3D draws are transformed on the CPU\n");
    }
    use_prog(g_present);
    glUniform1i(glGetUniformLocation(g_present, "u_tex"), 0);
    p_src = glGetUniformLocation(g_present, "u_src");
    p_size = glGetUniformLocation(g_present, "u_size");

    glGenVertexArrays(1, &g_empty_vao);
    /* a ring of vertex buffers, each with its own vertex array: re-filling a buffer the GPU may
     * still read makes the Mali driver wait for it */
    glGenVertexArrays(VB_RING, g_ring_vao);
    glGenBuffers(VB_RING, g_ring_vbo);
    for (int r = 0; r < VB_RING; r++) {
        glBindVertexArray(g_ring_vao[r]);
        glBindBuffer(GL_ARRAY_BUFFER, g_ring_vbo[r]);
        sw_layout();
    }

    if (g_par_buf_mode) ar_init();
    glGenFramebuffers(1, &g_read_fbo);
    glGenFramebuffers(1, &g_draw_fbo);
    g_point = make_sampler(GL_NEAREST);
    g_linear = make_sampler(GL_LINEAR);
    glGenTextures(1, &g_white);
    glBindTexture(GL_TEXTURE_2D, g_white);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 1, 1);
    static const uint32_t white = 0xFFFFFFFFu;
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &white);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glDisable(GL_DITHER);
    glDisable(GL_CULL_FACE);
    g_tex = calloc(TEX_SLOTS, sizeof(TexEntry));
    if (!g_tex) return 0;
    hd_open();
    check_gl("init");
    g_on = 1;
    printf("[gpu] OpenGL ES renderer: %s, %s (%s)\n", (const char *)glGetString(GL_RENDERER), (const char *)glGetString(GL_VERSION),
           SDL_GetCurrentVideoDriver());
    fflush(stdout);
    return 1;
}

/* --- render targets ----------------------------------------------------------------- */
static uint64_t display_hash(const Target *t) {
    uint64_t h[4] = { 0x9E3779B97F4A7C15ull, 0xC2B2AE3D27D4EB4Full, 0x165667B19E3779F9ull, 0x27D4EB2F165667C5ull };
    int rows = imin(DISP_H, t->h), n = imin(DISP_W, t->w) * t->bpp;
    for (int y = 0; y < rows; y++) {
        const uint8_t *p = rt_ptr(t->addr + (uint32_t)y * t->pitch);
        int i = 0;
        for (; i + 32 <= n; i += 32)
            for (int k = 0; k < 4; k++) {
                uint64_t v;
                memcpy(&v, p + i + 8 * k, 8);
                h[k] = (h[k] ^ v) * 0x100000001B3ull;
                h[k] ^= h[k] >> 29;
            }
        for (; i < n; i++) h[0] = (h[0] ^ p[i]) * 0x100000001B3ull;
    }
    return h[0] ^ (h[1] * 0x9E3779B97F4A7C15ull) ^ (h[2] * 0xC2B2AE3D27D4EB4Full) ^ (h[3] * 0x165667B19E3779F9ull);
}

static void flush(void);

static GLint sw_vertices(const void *v, uint32_t n) {
    ptrdiff_t o = ar_put(v, n * sizeof(GpuVertex), sizeof(GpuVertex));
    if (o >= 0) { glBindVertexArray(g_ar_sw_vao); return (GLint)(o / (ptrdiff_t)sizeof(GpuVertex)); }
    next_vb();
    buf_fill(GL_ARRAY_BUFFER, g_ring_vbo[g_ring], n * sizeof(GpuVertex), v);
    return 0;
}

/* PSP memory (rows of pitch bytes from addr, pixel format fmt) into rectangle (x, y, w, h) of tex */
static void upload_rect(GLuint tex, int x, int y, int w, int h, uint32_t addr, uint32_t pitch, int fmt) {
    if (w <= 0 || h <= 0) return;
    flush();
    int bpp = fmt == 3 ? 4 : 2;
    grow((void **)&g_dl, &g_dlcap, (size_t)w * h, sizeof(uint32_t));
    for (int j = 0; j < h; j++) {
        const uint8_t *row = rt_ptr(addr + (uint32_t)j * pitch);
        for (int i = 0; i < w; i++) g_dl[(size_t)j * w + i] = pixel_in(row + (size_t)i * bpp, fmt);
    }
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, g_dl);
    g_st.target_uploads++;
    g_st.upload_bytes += (uint64_t)w * h * 4;
}

/* A target stored larger than the PSP's: pixels go through a texture of the PSP's size, scaled on the GPU */
volatile int bifrost_res_w = 480;  /* from the settings; BIFROST_RES overrides it. Takes effect at the next picture */
static float res_k(void) {
    static int env = -1;
    if (env < 0) { const char *e = getenv("BIFROST_RES"); env = e ? atoi(e) : 0; }
    int w = env ? env : bifrost_res_w;
    return w > 480 && w <= 1920 ? (float)w / 480.0f : 1.0f;
}
static void phys(const Target *t, int x, int y, int w, int h, int *o) {
    o[0] = (int)lroundf((float)x * t->k); o[1] = (int)lroundf((float)y * t->k);
    o[2] = (int)lroundf((float)(x + w) * t->k) - o[0]; o[3] = (int)lroundf((float)(y + h) * t->k) - o[1];
}
static void scissor(const Target *t, int x, int y, int w, int h) {
    int o[4];
    phys(t, x, y, w, h, o);
    glScissor(o[0], o[1], o[2], o[3]);
}
static GLuint g_one_tex, g_one_fbo;
static void one_to_one(void) {
    if (g_one_tex) return;
    glGenTextures(1, &g_one_tex);
    glBindTexture(GL_TEXTURE_2D, g_one_tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 512, 512);
    glGenFramebuffers(1, &g_one_fbo);
    bind_fb(g_one_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_one_tex, 0);
}
/* from fbo (PSP pixels) into rectangle (x, y, w, h) of t, or back */
static void blit_scaled(GLuint fbo, int fx, int fy, const Target *t, int x, int y, int w, int h, int back) {
    int o[4];
    phys(t, x, y, w, h, o);
    g_bound_fbo = -1;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, back ? t->fbo : fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, back ? fbo : t->fbo);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    if (back) glBlitFramebuffer(o[0], o[1], o[0] + o[2], o[1] + o[3], fx, fy, fx + w, fy + h, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    else glBlitFramebuffer(fx, fy, fx + w, fy + h, o[0], o[1], o[0] + o[2], o[1] + o[3], GL_COLOR_BUFFER_BIT, GL_LINEAR);
    bind_fb(0);
}
static void upload_target(const Target *t, int x, int y, int w, int h, uint32_t addr, uint32_t pitch, int fmt) {
    if (t->k == 1.0f) { upload_rect(t->tex, x, y, w, h, addr, pitch, fmt); return; }
    flush();
    one_to_one();
    upload_rect(g_one_tex, 0, 0, w, h, addr, pitch, fmt);
    blit_scaled(g_one_fbo, 0, 0, t, x, y, w, h, 0);
}

/* the size of a target, and of what stores it: only the two pictures the game shows in turn are larger.
 * 276 rows are a multiple of 3 and 4, for a whole number of pixels at 640 */
static void target_size(Target *t) {
    t->w = imax(1, imin(1024, (int)(t->pitch / (uint32_t)t->bpp)));
    uint32_t rows = t->addr >= VRAM_LO && t->addr < VRAM_HI ? (VRAM_HI - t->addr) / t->pitch : 512;
    t->h = rows > 512 ? 512 : rows < 1 ? 1 : (int)rows;
    t->k = 1.0f;
    if (t->bpp == 4 && t->pitch == 2048 && ((t->addr & 0x1FFFFF) == 0 || (t->addr & 0x1FFFFF) == 0x8C000) && res_k() > 1.0f) { t->k = res_k(); t->w = DISP_W; t->h = 276; }
    t->pw = (int)lroundf((float)t->w * t->k);
    t->ph = (int)lroundf((float)t->h * t->k);
}
static int target_storage(Target *t) {
    glGenTextures(1, &t->tex);
    glBindTexture(GL_TEXTURE_2D, t->tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, t->pw, t->ph);
    glGenRenderbuffers(1, &t->ds);
    glBindRenderbuffer(GL_RENDERBUFFER, t->ds);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, t->pw, t->ph);
    glGenFramebuffers(1, &t->fbo);
    bind_fb(t->fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->tex, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, t->ds);
    GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (st != GL_FRAMEBUFFER_COMPLETE) {
        fprintf(stderr, "[gpu] render target %08X (%dx%d): framebuffer status 0x%04X\n", t->addr, t->pw, t->ph, st);
        glDeleteFramebuffers(1, &t->fbo); g_bound_fbo = -1;
        glDeleteRenderbuffers(1, &t->ds);
        glDeleteTextures(1, &t->tex);
        return 0;
    }
    /* depth 0 and stencil 0, as the SDL GPU renderer clears a new depth-stencil buffer */
    glDisable(GL_SCISSOR_TEST);
    glDepthMask(GL_TRUE);
    glStencilMask(0xFF);
    glClearDepthf(0.0f);
    glClearStencil(0);
    glClear(GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    return 1;
}
/* After a picture: the resolution setting may have changed. The targets it is about get new storage, with
 * the picture they hold. The window's thread may still be showing the old one: it goes a few frames later. */
static void resolve(int ti);
static void follow_resolution(void) {
    static struct { GLuint tex; uint64_t frame; } old[16];
    static int n_old;
    for (int i = 0; i < n_old;) if (g_frame > old[i].frame + 8) { glDeleteTextures(1, &old[i].tex); old[i] = old[--n_old]; } else i++;
    for (int i = 0; i < g_ntargets; i++) {
        Target *t = &g_targets[i], o;
        if (t->pitch != 2048 || t->bpp != 4) continue;
        o = *t;
        target_size(&o);
        if (o.k == t->k || n_old == 16) continue;
        resolve(i);
        flush();
        o = *t;
        target_size(t);
        if (!target_storage(t)) { *t = o; return; }
        int w = imin(o.w, t->w), h = imin(o.h, t->h), a[4], b[4];
        phys(&o, 0, 0, w, h, a);
        phys(t, 0, 0, w, h, b);
        g_bound_fbo = -1;
        glBindFramebuffer(GL_READ_FRAMEBUFFER, o.fbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, t->fbo);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glBlitFramebuffer(0, 0, a[2], a[3], 0, 0, b[2], b[3], GL_COLOR_BUFFER_BIT, GL_LINEAR);
        bind_fb(0);
        glDeleteFramebuffers(1, &o.fbo); g_bound_fbo = -1;
        glDeleteRenderbuffers(1, &o.ds);
        old[n_old].tex = o.tex; old[n_old++].frame = g_frame;
        t->ux1 = imin(t->ux1, t->w); t->uy1 = imin(t->uy1, t->h);
        t->zc_frame = 0;
        t->version++;
        g_state_epoch++;
        printf("[gpu] target %08X is now %dx%d\n", t->addr, t->pw, t->ph);
    }
    check_gl("resolution");
}

static int new_target(uint32_t addr, uint32_t pitch, int bpp, int fmt) {
    g_state_epoch++;
    if (g_ntargets == MAX_TARGETS) {
        static int warned;
        if (!warned++) fprintf(stderr, "[gpu] more than %d render targets: draws to new ones are dropped\n", MAX_TARGETS);
        return -1;
    }
    flush();
    Target *t = &g_targets[g_ntargets];
    memset(t, 0, sizeof(*t));
    t->addr = addr;
    t->pitch = pitch;
    t->bpp = bpp;
    t->fmt = fmt;
    target_size(t);
    t->ux0 = t->uy0 = 1 << 30;
    if (!target_storage(t)) return -1;
    /* start from what is in memory: an image the CPU or a transfer put there before any draw */
    upload_target(t, 0, 0, t->w, t->h, addr, pitch, fmt);
    t->mem_hash = display_hash(t);
    g_st.targets++;
    return g_ntargets++;
}

static int locate(const Target *t, uint32_t addr, uint32_t pitch, int bpp, int *x, int *y) {
    if (t->pitch != pitch || t->bpp != bpp || addr < t->addr) return 0;
    uint32_t off = addr - t->addr;
    if ((off % pitch) % (uint32_t)bpp) return 0;
    *y = (int)(off / pitch);
    *x = (int)((off % pitch) / (uint32_t)bpp);
    return *y < t->h && *x < t->w;
}

static int target_for_draw(uint32_t addr, uint32_t pitch, int bpp, int fmt, int *ox, int *oy) {
    int best = -1, bx = 0, by = 0;
    for (int i = 0; i < g_ntargets; i++) {
        int x, y;
        if (!locate(&g_targets[i], addr, pitch, bpp, &x, &y)) continue;
        if (x == 0 && y == 0) { best = i; bx = by = 0; break; }
        if (y < g_targets[i].uy1 && (best < 0 || g_targets[i].seq > g_targets[best].seq)) { best = i; bx = x; by = y; }
    }
    if (best < 0) { best = new_target(addr, pitch, bpp, fmt); bx = by = 0; }
    *ox = bx;
    *oy = by;
    return best;
}

static int target_for_texture(uint32_t addr, uint32_t pitch, int bpp, int *ox, int *oy) {
    int best = -1;
    for (int i = 0; i < g_ntargets; i++) {
        const Target *t = &g_targets[i];
        int x, y;
        if (!locate(t, addr, pitch, bpp, &x, &y) || x < t->ux0 || x >= t->ux1 || y < t->uy0 || y >= t->uy1) continue;
        int exact = !x && !y, best_exact = best >= 0 && !*ox && !*oy;
        if (best < 0 || exact > best_exact || (exact == best_exact && t->seq > g_targets[best].seq)) { best = i; *ox = x; *oy = y; }
    }
    return best;
}

static int target_for_rect(uint32_t base, uint32_t pitch, int bpp, int x, int y, int w, int h, int drawn, int *tx, int *ty) {
    if (!pitch) return -1;
    uint32_t addr = base + (uint32_t)y * pitch + (uint32_t)x * (uint32_t)bpp;
    int best = -1;
    for (int i = 0; i < g_ntargets; i++) {
        const Target *t = &g_targets[i];
        int px, py;
        if (!locate(t, addr, pitch, bpp, &px, &py) || px + w > t->w || py + h > t->h) continue;
        if (drawn && !(px < t->ux1 && px + w > t->ux0 && py < t->uy1 && py + h > t->uy0)) continue;
        if (best < 0 || t->seq > g_targets[best].seq) { best = i; *tx = px; *ty = py; }
    }
    return best;
}

static void mark_written(Target *t, int x0, int y0, int x1, int y1) {
    x0 = imax(x0, 0); y0 = imax(y0, 0); x1 = imin(x1, t->w); y1 = imin(y1, t->h);
    if (x1 <= x0 || y1 <= y0) return;
    t->ux0 = imin(t->ux0, x0); t->uy0 = imin(t->uy0, y0);
    t->ux1 = imax(t->ux1, x1); t->uy1 = imax(t->uy1, y1);
    t->seq = ++g_seq;
    t->version++;
}

int rt_gpu_texture_is_target(uint32_t addr, uint32_t pitch, int bpp) {
    int x, y;
    return g_on && target_for_texture(addr, pitch, bpp, &x, &y) >= 0;
}

/* --- immediate GL helpers ------------------------------------------------------------ */
static void bind_target(const Target *t) {
    bind_fb(t->fbo);
    set_vp(0, 0, t->pw, t->ph);
}

/* a quad over [x0, x1) x [y0, y1) of target t in one colour (shader clear mode), with the GL
 * blend, mask and stencil state the caller set */
static void quad(const Target *t, int x0, int y0, int x1, int y1, uint32_t rgba) {
    GpuVertex v[6];
    static const int cx[6] = { 0, 1, 0, 0, 1, 1 }, cy[6] = { 0, 0, 1, 1, 0, 1 };
    memset(v, 0, sizeof(v));
    for (int i = 0; i < 6; i++) {
        v[i].x = (float)(cx[i] ? x1 : x0);
        v[i].y = (float)(cy[i] ? y1 : y0);
        v[i].w = v[i].q = 1.0f;
        memcpy(v[i].c0, &rgba, 4);
    }
    use_prog(g_prog);
    glUniform2f(u_scr, 2.0f / (float)t->w, 2.0f / (float)t->h);
    glUniform4ui(u_mode, 16u, 0, 1, 0);
    glDrawArrays(GL_TRIANGLES, sw_vertices(v, 6), 6);
    g_st.gl_draws++;
}

/* The PSP keeps the stencil in the alpha channel of the colour buffer, GLES in the stencil
 * buffer. Before a target is read its alpha gets the stencil: zeroed, then each stencil bit adds
 * its value where the bit is set. */
static void resolve_impl(int ti) {
    Target *t = &g_targets[ti];
    if (!t->stencil_dirty) return;
    flush();
    t->stencil_dirty = 0;
    if (t->ux1 <= t->ux0 || t->uy1 <= t->uy0) return;
    bind_target(t);
    glEnable(GL_SCISSOR_TEST);
    scissor(t, t->ux0, t->uy0, t->ux1 - t->ux0, t->uy1 - t->uy0);
    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_TRUE);
    glDepthMask(GL_FALSE);
    glStencilMask(0);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_DEPTH_TEST);
    glEnable(GL_STENCIL_TEST);
    glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    glEnable(GL_BLEND);
    glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
    glBlendFuncSeparate(GL_ONE, GL_ZERO, GL_ONE, GL_ONE);
    for (int b = 0; b < 8; b++) {
        glStencilFunc(GL_NOTEQUAL, 0, 1u << b);
        quad(t, t->ux0, t->uy0, t->ux1, t->uy1, (uint32_t)(1u << b) << 24);
    }
    t->version++;
    g_st.resolves++;
    check_gl("stencil-to-alpha");
}
static void resolve(int ti) { uint64_t t0 = tns(); resolve_impl(ti); g_st.resolve_ns += tns() - t0; }

static void copy_impl(GLuint src_fbo_tex, int src_is_fbo, int sx, int sy, GLuint dst_tex, int dx, int dy, int w, int h) {
    if (w <= 0 || h <= 0) return;
    if (src_is_fbo) g_bound_fbo = -1, glBindFramebuffer(GL_READ_FRAMEBUFFER, src_fbo_tex);
    else {
        g_bound_fbo = -1, glBindFramebuffer(GL_READ_FRAMEBUFFER, g_read_fbo);
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, src_fbo_tex, 0);
    }
    g_bound_fbo = -1, glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_draw_fbo);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dst_tex, 0);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glBlitFramebuffer(sx, sy, sx + w, sy + h, dx, dy, dx + w, dy + h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    bind_fb(0);
}
static void copy_tex(GLuint s, int f, int sx, int sy, GLuint d, int dx, int dy, int w, int h) {
    uint64_t t0 = tns();
    copy_impl(s, f, sx, sy, d, dx, dy, w, h);
    g_st.copy_ns += tns() - t0;
}

static Snap *pool_get(int w, int h) {
    Snap *best = NULL;
    for (int i = 0; i < g_nsnaps; i++) {
        Snap *s = &g_snaps[i];
        if (!s->busy && s->w == w && s->h == h) { best = s; break; }
    }
    if (!best) {
        if (g_nsnaps == MAX_SNAPS) return NULL;
        best = &g_snaps[g_nsnaps++];
        memset(best, 0, sizeof(*best));
        glGenTextures(1, &best->tex);
        glBindTexture(GL_TEXTURE_2D, best->tex);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, w, h);
        glGenFramebuffers(1, &best->fbo);
        bind_fb(best->fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, best->tex, 0);
        best->w = w;
        best->h = h;
    }
    best->busy = 1;
    best->target = -1;
    best->used = g_frame;
    return best;
}

/* a copy of the w x h region at (x, y) of target ti as it is now */
static GLuint snapshot(int ti, int x, int y, int w, int h) {
    Target *t = &g_targets[ti];
    resolve(ti);
    flush();
    for (int i = 0; i < g_nsnaps; i++) {
        const Snap *p = &g_snaps[i];
        if (p->busy && p->target == ti && p->version == t->version && p->x == x && p->y == y && p->w == w && p->h == h) return p->tex;
    }
    Snap *p = pool_get(w, h);
    if (!p) return 0;
    p->target = ti;
    p->version = t->version;
    p->x = x;
    p->y = y;
    if (t->k != 1.0f) blit_scaled(p->fbo, 0, 0, t, x, y, imin(w, t->w - x), imin(h, t->h - y), 1);
    else {
        uint64_t c0 = tns();
        bind_fb(p->fbo);
        set_vp(0, 0, w, h);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_BLEND);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_STENCIL_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        use_prog(g_copy);
        glUniform2i(c_off, x, y);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, t->tex);
        glBindSampler(0, g_point);
        glBindVertexArray(g_empty_vao);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        g_st.copy_ns += tns() - c0;
    }
    g_st.snapshots++;
    return p->tex;
}

/* --- the player's texture pack -------------------------------------------------------------
 * BIFROST_HD: a folder the player may put one in; with nothing in it the game uses its own textures. Either
 *   a .aether file, made from a PPSSPP texture pack by tools/hdpack (loads faster): a table of the pack's names
 *   (pack_hash, rt_gesoft) sorted by name, then ETC2 textures with all their levels; or
 *   the pack as it is: textures.ini and its .dds (DXT5) or .png files, also inside a folder UCUS98653.
 * A texture starts as the game's own; when it
 * is drawn and the pack has it, a thread reads the larger one and it takes over a few frames later, so the
 * game never waits for the card. */
int bifrost_hd_found;          /* there is a pack */
uint32_t bifrost_pack_name;    /* of the texture uploaded next */
typedef struct { uint32_t name, kind; uint16_t w, h; uint32_t size; uint64_t off; } HdTex;  /* kind: 1 no alpha, 2 alpha; its number of levels << 8 */
static HdTex *hd_dir;
static uint32_t hd_n;
static int hd_fd = -1;
#define HD_Q 256
static struct HdJob { uint64_t key; int at; void *data; int w, h, nl, bs; GLenum fmt; } hd_q[HD_Q];
static char **hd_file;  /* a pack as it is: each texture's file */
static unsigned hd_in, hd_read, hd_out;  /* asked for, read, taken */
static pthread_mutex_t hd_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t hd_c = PTHREAD_COND_INITIALIZER;
static unsigned hd_count;
static void hd_dxt5(const uint8_t *b, uint8_t o[16][4]) {
    int a[8] = { b[0], b[1] }, c[4][3];
    if (a[0] > a[1]) for (int i = 1; i < 7; i++) a[i + 1] = ((7 - i) * a[0] + i * a[1]) / 7;
    else { for (int i = 1; i < 5; i++) a[i + 1] = ((5 - i) * a[0] + i * a[1]) / 5; a[6] = 0; a[7] = 255; }
    uint64_t ab = 0;
    for (int i = 0; i < 6; i++) ab |= (uint64_t)b[2 + i] << 8 * i;
    for (int i = 0; i < 2; i++) {
        const int v = b[8 + 2 * i] | b[9 + 2 * i] << 8, r = v >> 11, g = v >> 5 & 63, l = v & 31;
        c[i][0] = r << 3 | r >> 2; c[i][1] = g << 2 | g >> 4; c[i][2] = l << 3 | l >> 2;
    }
    for (int k = 0; k < 3; k++) { c[2][k] = (2 * c[0][k] + c[1][k]) / 3; c[3][k] = (c[0][k] + 2 * c[1][k]) / 3; }
    for (int i = 0; i < 16; i++) {
        const int q = b[12 + i / 4] >> 2 * (i & 3) & 3;
        for (int k = 0; k < 3; k++) o[i][k] = (uint8_t)c[q][k];
        o[i][3] = (uint8_t)a[ab >> 3 * i & 7];
    }
}
static size_t hd_chain(uint32_t w, uint32_t h, int *nl) {  /* bytes of all levels */
    size_t all = 0;
    for (*nl = 0;; w = w > 1 ? w / 2 : 1, h = h > 1 ? h / 2 : 1) { all += (size_t)w * h * 4; ++*nl; if (w == 1 && h == 1) return all; }
}
/* out: room for all levels, the largest filled in. Makes the others; those over 512 pixels are dropped */
static void hd_finish(struct HdJob *j, uint8_t *out, uint32_t w, uint32_t h, int nl, size_t all) {
    uint8_t *s = out;
    for (uint32_t x = w, y = h; x > 1 || y > 1;) {
        uint8_t *q = s + (size_t)x * y * 4;
        const uint32_t nx = x > 1 ? x / 2 : 1, ny = y > 1 ? y / 2 : 1, dx = x > 1, dy = y > 1;
        for (uint32_t v = 0; v < ny; v++) for (uint32_t u = 0; u < nx; u++) {
            const uint8_t *p[4] = { s + ((size_t)(v << dy) * x + (u << dx)) * 4 };
            p[1] = p[0] + 4 * dx; p[2] = p[0] + (size_t)4 * x * dy; p[3] = p[2] + 4 * dx;
            uint32_t sum[4] = { 0 };
            for (int i = 0; i < 4; i++) { const uint32_t al = p[i][3] + 1u; for (int k = 0; k < 3; k++) sum[k] += p[i][k] * al; sum[3] += al; }
            uint8_t *t = q + ((size_t)v * nx + u) * 4;
            for (int k = 0; k < 3; k++) t[k] = (uint8_t)(sum[k] / sum[3]);
            t[3] = (uint8_t)((sum[3] - 4 + 2) / 4);
        }
        s = q; x = nx; y = ny;
    }
    size_t skip = 0;
    for (; w > 512 || h > 512; nl--) { skip += (size_t)w * h * 4; w = w > 1 ? w / 2 : 1; h = h > 1 ? h / 2 : 1; }
    if (skip) {
        memmove(out, out + skip, all - skip);
        uint8_t *less = realloc(out, all - skip);
        if (less) out = less;
    }
    j->w = (int)w; j->h = (int)h; j->nl = nl; j->bs = 0; j->fmt = GL_RGBA8;
    j->data = out;
}
static void hd_read_png(struct HdJob *j, const char *path) {
    SDL_Surface *f = SDL_LoadPNG(path), *s = f ? SDL_ConvertSurface(f, SDL_PIXELFORMAT_RGBA32) : NULL;
    if (s && s->w > 0 && s->h > 0 && s->w <= 4096 && s->h <= 4096) {
        int nl;
        const size_t all = hd_chain((uint32_t)s->w, (uint32_t)s->h, &nl);
        uint8_t *out = malloc(all);
        for (int y = 0; out && y < s->h; y++) memcpy(out + (size_t)y * (size_t)s->w * 4, (const uint8_t *)s->pixels + (size_t)y * (size_t)s->pitch, (size_t)s->w * 4);
        if (out) hd_finish(j, out, (uint32_t)s->w, (uint32_t)s->h, nl, all);
    }
    SDL_DestroySurface(s);
    SDL_DestroySurface(f);
}
/* a .dds file: from its first level of at most 512 pixels */
static void hd_read_dds(struct HdJob *j, const char *path) {
    uint8_t d[128], *in = NULL, *out = NULL;
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    if (pread(fd, d, 128, 0) != 128 || memcmp(d, "DDS ", 4) || memcmp(d + 84, "DXT5", 4)) goto end;
    uint32_t h, w, mips;
    memcpy(&h, d + 12, 4); memcpy(&w, d + 16, 4); memcpy(&mips, d + 28, 4);
    if (!w || !h || w > 8192 || h > 8192) goto end;
    off_t at = 128;
    for (; (w > 512 || h > 512) && mips > 1; mips--) {
        at += (off_t)((w + 3) / 4) * ((h + 3) / 4) * 16;
        w = w > 1 ? w / 2 : 1; h = h > 1 ? h / 2 : 1;
    }
    const size_t n = (size_t)((w + 3) / 4) * ((h + 3) / 4) * 16;
    size_t got = 0;
    int nl;
    const size_t all = hd_chain(w, h, &nl);
    if (!(in = malloc(n)) || !(out = malloc(all))) goto end;
    while (got < n) { ssize_t r = pread(fd, in + got, n - got, at + (off_t)got); if (r <= 0) goto end; got += (size_t)r; }
    const uint8_t *b = in;
    for (uint32_t y = 0; y < h; y += 4) for (uint32_t x = 0; x < w; x += 4, b += 16) {
        uint8_t o[16][4];
        hd_dxt5(b, o);
        for (uint32_t i = 0; i < 16; i++) if (x + (i & 3) < w && y + (i >> 2) < h) memcpy(out + ((size_t)(y + (i >> 2)) * w + x + (i & 3)) * 4, o[i], 4);
    }
    hd_finish(j, out, w, h, nl, all);
    out = NULL;
end:
    free(in);
    free(out);
    close(fd);
}
static void hd_read_packed(struct HdJob *j) {
    const HdTex *t = &hd_dir[j->at];
    char *d = malloc(t->size);
    size_t n = 0;
    while (d && n < t->size) {
        ssize_t r = pread(hd_fd, d + n, t->size - n, (off_t)(t->off + n));
        if (r <= 0) { free(d); return; }
        n += (size_t)r;
    }
    const int alpha = (t->kind & 255) != 1;
    j->w = t->w; j->h = t->h; j->nl = (int)(t->kind >> 8); j->bs = alpha ? 16 : 8;
    j->fmt = alpha ? GL_COMPRESSED_RGBA8_ETC2_EAC : GL_COMPRESSED_RGB8_ETC2;
    j->data = d;
}
static void *hd_thread(void *u) {
    (void)u;
    for (;;) {
        pthread_mutex_lock(&hd_m);
        while (hd_read == hd_in) pthread_cond_wait(&hd_c, &hd_m);
        struct HdJob *j = &hd_q[hd_read % HD_Q];
        pthread_mutex_unlock(&hd_m);
        if (hd_file) {
            const char *p = hd_file[j->at];
            if (!strcasecmp(p + strlen(p) - 4, ".png")) hd_read_png(j, p); else hd_read_dds(j, p);
        }
        else hd_read_packed(j);
        pthread_mutex_lock(&hd_m);
        hd_read++;
        pthread_mutex_unlock(&hd_m);
    }
    return NULL;
}
static int hd_start(void) {
    pthread_t th;
    if (pthread_create(&th, NULL, hd_thread, NULL)) return 0;
    pthread_detach(th);
    bifrost_hd_found = 1;
    printf("[gpu] texture pack: %u textures\n", hd_n);
    return 1;
}
static int hd_by_name(const void *a, const void *b) {  /* the same name twice: the later line first */
    const HdTex *x = a, *y = b;
    return x->name != y->name ? (x->name < y->name ? -1 : 1) : x->off > y->off ? -1 : 1;
}
static int hd_open_ini(const char *dir) {  /* 1: there was one */
    char path[1024], l[1024];
    snprintf(path, sizeof path, "%s/textures.ini", dir);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char **file = NULL;
    uint32_t n = 0, cap = 0, m = 0;
    int quick = 0;
    while (fgets(l, sizeof l, f)) {
        char key[32], val[768], hash[16];
        if (sscanf(l, " hash = %15[a-z0-9]", hash) == 1) quick = !strcmp(hash, "quick");
        if (sscanf(l, " %31[0-9a-fA-F] = %767[^#\r\n]", key, val) != 2 || strlen(key) != 24) continue;
        size_t k = strlen(val);
        while (k && (val[k - 1] == ' ' || val[k - 1] == '\t')) val[--k] = 0;
        for (char *c = val; *c; c++) if (*c == '\\') *c = '/';
        if (k < 5 || (strcasecmp(val + k - 4, ".dds") && strcasecmp(val + k - 4, ".png")) || val[0] == '/' || strstr(val, "..") || n >= 100000) continue;
        if (n == cap) {
            cap = cap ? cap * 2 : 1024;
            hd_dir = realloc(hd_dir, cap * sizeof(HdTex));
            file = realloc(file, cap * sizeof(char *));
            if (!hd_dir || !file) { fclose(f); return 1; }
        }
        snprintf(path, sizeof path, "%s/%s", dir, val);
        hd_dir[n] = (HdTex){ .name = (uint32_t)strtoul(key + 16, NULL, 16), .off = n };
        file[n++] = strdup(path);
    }
    fclose(f);
    if (!n || !quick) { fprintf(stderr, "[gpu] %s/textures.ini: %s\n", dir, n ? "only packs with hash = quick work" : "no .dds or .png textures in it"); return 1; }
    qsort(hd_dir, n, sizeof(HdTex), hd_by_name);
    if (!(hd_file = malloc(n * sizeof(char *)))) return 1;
    for (uint32_t i = 0; i < n; i++) if (!m || hd_dir[m - 1].name != hd_dir[i].name) { hd_file[m] = file[hd_dir[i].off]; hd_dir[m++] = hd_dir[i]; }
    free(file);
    hd_n = m;
    hd_start();
    return 1;
}
static void hd_open(void) {
    const char *path = getenv("BIFROST_HD");
    char found[1024] = "";
    DIR *dp = path ? opendir(path) : NULL;
    if (dp) {
        for (struct dirent *e; (e = readdir(dp));) {
            const size_t k = strlen(e->d_name);
            if (k > 7 && e->d_name[0] != '.' && !strcasecmp(e->d_name + k - 7, ".aether") && !found[0]) snprintf(found, sizeof found, "%s/%s", path, e->d_name);
        }
        closedir(dp);
        if (!found[0]) {
            snprintf(found, sizeof found, "%s/UCUS98653", path);
            if (!hd_open_ini(path)) hd_open_ini(found);
            return;
        }
        path = found;
    }
    uint32_t hd[4];
    struct stat st;
    if (!path || (hd_fd = open(path, O_RDONLY | O_CLOEXEC)) < 0) return;
    if (fstat(hd_fd, &st) || pread(hd_fd, hd, 16, 0) != 16 || hd[0] != 0x31585441 || hd[2] != sizeof(HdTex) || !hd[1] || hd[1] > 100000) goto bad;
    hd_n = hd[1];
    const size_t dir = hd_n * sizeof(HdTex);
    if (!(hd_dir = malloc(dir)) || pread(hd_fd, hd_dir, dir, 16) != (ssize_t)dir) goto bad;
    for (uint32_t i = 0; i < hd_n; i++) {
        const HdTex *t = &hd_dir[i];
        const int nl = (int)(t->kind >> 8), bs = (t->kind & 255) == 1 ? 8 : 16;
        size_t n = 0;
        if (nl < 1 || nl > 12 || !t->w || !t->h || t->w > 2048 || t->h > 2048 || (imax(t->w, t->h) >> (nl - 1)) < 1) goto bad;
        for (int l = 0; l < nl; l++) n += (size_t)((imax(1, t->w >> l) + 3) / 4) * (size_t)((imax(1, t->h >> l) + 3) / 4) * (size_t)bs;
        if (n != t->size || t->off + n > (uint64_t)st.st_size || (i && t->name <= hd_dir[i - 1].name)) goto bad;
    }
    if (hd_start()) return;
bad:
    fprintf(stderr, "[gpu] %s is not a texture pack this game can use\n", path);
    close(hd_fd);
    hd_fd = -1;
}
static int hd_find(uint32_t name) {  /* 1 + its place, or 0 */
    uint32_t a = 0, b = bifrost_hd_found ? hd_n : 0;
    while (a < b) { uint32_t m = (a + b) / 2; if (hd_dir[m].name < name) a = m + 1; else b = m; }
    return bifrost_hd_found && a < hd_n && hd_dir[a].name == name ? (int)a + 1 : 0;
}
static void hd_ask(TexEntry *e) {
    pthread_mutex_lock(&hd_m);
    if (hd_in - hd_out < HD_Q) {
        hd_q[hd_in % HD_Q] = (struct HdJob){ .key = e->key, .at = e->hd - 1 };
        hd_in++;
        e->hd_asked = 1;
        pthread_cond_signal(&hd_c);
    }
    pthread_mutex_unlock(&hd_m);
}
static TexEntry *tex_slot(uint64_t key);
static void hd_take(void) {  /* once a picture: what has been read, two at most */
    if (!bifrost_hd_found) return;
    for (int k = 0; k < 2; k++) {
        pthread_mutex_lock(&hd_m);
        const int any = hd_out != hd_read;
        struct HdJob j = hd_q[hd_out % HD_Q];
        pthread_mutex_unlock(&hd_m);
        if (!any) return;
        TexEntry *e = tex_slot(j.key);
        if (e->key == j.key && !e->hd_tex && j.data) {
            glGenTextures(1, &e->hd_tex);
            px_texture_compressed(e->hd_tex, j.fmt, j.w, j.h, j.nl, j.bs, j.data);
            e->hd_levels = j.nl;
            hd_count++;
            g_state_epoch++;
        } else free(j.data);
        pthread_mutex_lock(&hd_m);
        hd_out++;
        pthread_mutex_unlock(&hd_m);
    }
}

/* --- textures ------------------------------------------------------------------------ */
static TexEntry *tex_slot(uint64_t key) {
    size_t i = (size_t)((key * 0x9E3779B97F4A7C15ull) >> 50) & (TEX_SLOTS - 1);
    while (g_tex[i].key && g_tex[i].key != key) i = (i + 1) & (TEX_SLOTS - 1);
    return &g_tex[i];
}

int rt_gpu_texture_resident(uint64_t key) {
    if (!g_on) return 1;
    TexEntry *e = tex_slot(key | 1);
    if (!e->key) return 0;
    e->used = g_frame;
    return 1;
}

void rt_gpu_texture_upload(uint64_t key, int w, int h, int levels, const uint32_t *rgba) {
    g_state_epoch++;
    if (!g_on) return;
    key |= 1;
    TexEntry *e = tex_slot(key);
    if (e->key || g_tex_count > TEX_SLOTS * 3 / 4) return;
    /* BIFROST_TEX_SMALL=N: textures at 1/2^N of their size (a test of what texture detail costs) */
    static int small = -1;
    static uint32_t *sbuf; static size_t scap;
    if (small < 0) { const char *q = getenv("BIFROST_TEX_SMALL"); small = q ? atoi(q) : 0; if (small < 0 || small > 6) small = 0; }
    if (small && w > 1 && h > 1) {
        int sw = imax(1, w >> small), sh = imax(1, h >> small);
        grow((void **)&sbuf, &scap, (size_t)sw * sh, sizeof(uint32_t));
        for (int y = 0; y < sh; y++) for (int x = 0; x < sw; x++) sbuf[y * sw + x] = rgba[(size_t)(y * h / sh) * w + x * w / sw];
        w = sw; h = sh; levels = 1; rgba = sbuf;
    }
    int nl = levels < 1 ? 1 : levels;
    uint64_t t0 = SDL_GetTicksNS();
    glGenTextures(1, &e->tex);
    glBindTexture(GL_TEXTURE_2D, e->tex);
    glTexStorage2D(GL_TEXTURE_2D, nl, GL_RGBA8, w, h);
    for (int l = 0; l < nl; l++) {
        int lw = w >> l > 0 ? w >> l : 1, lh = h >> l > 0 ? h >> l : 1;
        glTexSubImage2D(GL_TEXTURE_2D, l, 0, 0, lw, lh, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
        rgba += (size_t)lw * lh;
        g_st.upload_bytes += (uint64_t)lw * lh * 4;
    }
    e->key = key;
    e->hd = hd_find(bifrost_pack_name);
    e->hd_asked = 0;
    e->hd_tex = 0;
    e->w = w;
    e->h = h;
    e->levels = nl;
    e->used = g_frame;
    g_tex_count++;
    g_texup_ns += SDL_GetTicksNS() - t0;
    g_st.uploads++;
}

static void evict_textures(void) {
    if (g_tex_count < TEX_SLOTS / 2 && g_frame % 600) return;
    TexEntry *old = g_tex;
    g_tex = calloc(TEX_SLOTS, sizeof(TexEntry));
    if (!g_tex) { g_tex = old; return; }
    g_tex_count = 0;
    for (size_t i = 0; i < TEX_SLOTS; i++) {
        if (!old[i].key) continue;
        if (g_frame - old[i].used > 300) { glDeleteTextures(1, &old[i].tex); if (old[i].hd_tex) glDeleteTextures(1, &old[i].hd_tex); continue; }
        *tex_slot(old[i].key) = old[i];
        g_tex_count++;
    }
    free(old);
}

static void evict_pool(void) {
    if (g_frame % 120) return;
    int n = 0;
    for (int i = 0; i < g_nsnaps; i++) {
        if (g_frame - g_snaps[i].used > 240) { glDeleteFramebuffers(1, &g_snaps[i].fbo); g_bound_fbo = -1; glDeleteTextures(1, &g_snaps[i].tex); continue; }
        g_snaps[n++] = g_snaps[i];
    }
    g_nsnaps = n;
}

/* PSP texture filtering (see rt_gpu.c sampler_for); GLES 3.0 samplers have no LOD bias, so the
 * fragment shader adds it */
static GLuint sampler_for(const GpuDraw *d, int levels) {
    uint32_t key = (uint32_t)(d->minf & 1) | (uint32_t)(d->magf & 1) << 1 | (uint32_t)(d->mipf & 1) << 2 |
                   (uint32_t)(d->clampS & 1) << 3 | (uint32_t)(d->clampT & 1) << 4 | (uint32_t)(levels - 1) << 5;
    for (int i = 0; i < g_nsamps; i++) if (g_samps[i].key == key) return g_samps[i].s;
    if (g_nsamps == MAX_SAMPLERS) return g_linear;
    GLuint s;
    glGenSamplers(1, &s);
    GLenum minf;
    if (levels > 1) minf = d->minf ? (d->mipf ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR_MIPMAP_NEAREST)
                                   : (d->mipf ? GL_NEAREST_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_NEAREST);
    else minf = d->minf ? GL_LINEAR : GL_NEAREST;
    glSamplerParameteri(s, GL_TEXTURE_MIN_FILTER, (GLint)minf);
    glSamplerParameteri(s, GL_TEXTURE_MAG_FILTER, d->magf ? GL_LINEAR : GL_NEAREST);
    glSamplerParameteri(s, GL_TEXTURE_WRAP_S, d->clampS ? GL_CLAMP_TO_EDGE : GL_REPEAT);
    glSamplerParameteri(s, GL_TEXTURE_WRAP_T, d->clampT ? GL_CLAMP_TO_EDGE : GL_REPEAT);
    glSamplerParameterf(s, GL_TEXTURE_MIN_LOD, 0.0f);
    glSamplerParameterf(s, GL_TEXTURE_MAX_LOD, (float)(levels - 1));
    g_samps[g_nsamps].key = key;
    g_samps[g_nsamps++].s = s;
    return s;
}

/* --- draws --------------------------------------------------------------------------- */
static const GLenum k_cmp[8] = { GL_NEVER, GL_ALWAYS, GL_EQUAL, GL_NOTEQUAL, GL_LESS, GL_LEQUAL, GL_GREATER, GL_GEQUAL };
static const GLenum k_sop[8] = { GL_KEEP, GL_ZERO, GL_REPLACE, GL_INVERT, GL_INCR, GL_DECR, GL_KEEP, GL_KEEP };
/* 5: absolute difference, approximated by an addition as in rt_gpu.c */
static const GLenum k_op[6] = { GL_FUNC_ADD, GL_FUNC_SUBTRACT, GL_FUNC_REVERSE_SUBTRACT, GL_MIN, GL_MAX, GL_FUNC_ADD };

static GLenum map_factor(int f, int is_dst, uint32_t fix, int *uses_const) {
    switch (f) {
    case 0: return is_dst ? GL_SRC_COLOR : GL_DST_COLOR;
    case 1: return is_dst ? GL_ONE_MINUS_SRC_COLOR : GL_ONE_MINUS_DST_COLOR;
    case 2: case 6: return GL_SRC_ALPHA; /* 6..9: doubled factors, approximated */
    case 3: case 7: return GL_ONE_MINUS_SRC_ALPHA;
    case 4: case 8: return GL_DST_ALPHA;
    case 5: case 9: return GL_ONE_MINUS_DST_ALPHA;
    default:
        fix &= 0xFFFFFF;
        if (fix == 0) return GL_ZERO;
        if (fix == 0xFFFFFF) return GL_ONE;
        *uses_const = 1;
        return GL_CONSTANT_COLOR;
    }
}

/* draws the merged vertices with the pending state */
/* --- specialised programs: the draw's fragment modes as constants (as PPSSPP generates shaders) --- */
/* the uniform values last set in a program, to skip setting them again */
typedef struct { float scr[2]; GLuint mode[4]; float env[3], fogcol[3], fixa[3], zr[4], uvx[4]; int valid; } UCache;
typedef struct { uint32_t key; GLuint prog; Locs L; UCache u; int state; } Prog;  /* state: see link_program_later */
#define PROG_SLOTS 1024
static Prog g_progs[PROG_SLOTS];
static int g_nprogs;

/* the units a batch's program has: 1, 2, 4 or 8. BIFROST_ALL_UNITS=1: always 8 (as before) */
static int batch_units(void) {
    static int all = -1;
    if (all < 0) all = getenv("BIFROST_ALL_UNITS") != NULL;
    return all || g_nbt > 4 ? 8 : g_nbt > 2 ? 4 : g_nbt > 1 ? 2 : 1;
}
static Prog *spec_program(const DrawState *s) {
    static int off = -1;
    if (off < 0) off = getenv("BIFROST_UBERSHADER") != NULL;
    if (off || (s->hw && !g_prog_hw)) return NULL;
    /* fine (the default; measured faster on the GPU): every mode fixed. BIFROST_COARSE_SHADERS: only what decides whether the program can discard (the depth range
     * test and the alpha test) is fixed, the rest stays uniform, so few programs and few switches;
     * the GPU work grows more than the switches save */
    static int fine = -1;
    if (fine < 0) fine = getenv("BIFROST_COARSE_SHADERS") == NULL;
    uint32_t key = fine ? (s->mode[0] & 0x1FFu) | (s->mode[0] >> 9 & 7u) << 19 | (s->mode[1] & 7u) << 9 | (s->mode[2] & 7u) << 12 | (s->lod_const ? 1u : 0u) << 15 | (s->lod_const == 2 ? 1u : 0u) << 18
                        : (s->mode[0] & 64u) | (s->mode[2] & 7u) << 12 | 1u << 17;
    key |= (s->hw ? 1u : 0u) << 16;
    const int units = s->hw && g_mt ? batch_units() : 0;
    key |= (units == 8 ? 3u : units == 4 ? 2u : units == 2 ? 1u : 0u) << 22;
    uint32_t h = (key * 2654435761u) >> 22;  /* 10 bits */
    for (uint32_t i = 0; i < PROG_SLOTS; i++) {
        Prog *p = &g_progs[(h + i) & (PROG_SLOTS - 1)];
        if (p->key == key + 1) {
            if (p->prog) return p;
            if (__atomic_load_n(&p->state, __ATOMIC_ACQUIRE) != 2) return NULL;
            p->state = 0;  /* built: loaded below */
        } else {
            if (p->key) continue;
            if (g_nprogs >= PROG_SLOTS / 2) return NULL;
            g_nprogs++;
            p->key = key + 1;
        }
        static char fs[8192];
        int buf32 = s->hw && g_par_buf_mode;
        char mtd[24] = "";
        if (units) snprintf(mtd, sizeof(mtd), "#define HWMT %d\n", units);
        if (fine)
            snprintf(fs, sizeof(fs), "#version %s es\n%s#define MODE_X %uu\n#define MODE_Y %uu\n#define MODE_Z %uu\n#define LODC %s\n#define LODS %s\n%s",
                     buf32 ? "320" : "300", mtd, s->mode[0] & F_SHADER, s->mode[1] & 7u, s->mode[2] & 7u, s->lod_const ? "true" : "false", s->lod_const == 2 ? "true" : "false",
                     k_fs + strlen("#version 300 es\n"));
        else
            snprintf(fs, sizeof(fs),
                     "#version %s es\n%s#define MODE_X ((u_mode.x & ~64u) | %uu)\n#define MODE_Y u_mode.y\n#define MODE_Z %uu\n"
                     "#define LODC (u_zr.w > 0.5)\n#define LODS (u_zr.w > 1.5)\n%s",
                     buf32 ? "320" : "300", mtd, s->mode[0] & 64u, s->mode[2] & 7u, k_fs + strlen("#version 300 es\n"));
        p->prog = link_program_later(s->hw ? g_hw_vs : k_vs, fs, &p->state);
        if (!p->prog) return NULL;
        use_prog(p->prog);
        glUniform1i(glGetUniformLocation(p->prog, "u_tex"), 0);
        if (s->hw) glUniform1i(glGetUniformLocation(p->prog, "u_par"), 1);
        if (s->hw) mt_units(p->prog);
        p->L = (Locs){ glGetUniformLocation(p->prog, "u_scr"), glGetUniformLocation(p->prog, "u_mode"),
                       glGetUniformLocation(p->prog, "u_env"), glGetUniformLocation(p->prog, "u_fogcol"),
                       glGetUniformLocation(p->prog, "u_fixa"), glGetUniformLocation(p->prog, "u_zr"),
                       glGetUniformLocation(p->prog, "u_uvx") };
        g_st.programs++;
        return p;
    }
    return NULL;
}

static void flush_impl(void) {
    if (!g_pending) return;
    g_pending = 0;
    const DrawState *s = &g_pend;
    if ((s->hw ? !g_nhidx : !g_nverts) || !s->sw || !s->sh) { g_nverts = 0; g_nhverts = g_nhidx = 0; g_npar = 0; g_par_last = -1; g_hb = -1; return; }
    const Target *t = &g_targets[s->target];
    uint64_t q0 = tns();
    bind_target(t);
    uint64_t q1 = tns();
    glEnable(GL_SCISSOR_TEST);
    scissor(t, s->sx, s->sy, s->sw, s->sh);
    if (s->blend) {
        glEnable(GL_BLEND);
        glBlendEquationSeparate(s->beq, GL_FUNC_ADD);
        glBlendFuncSeparate(s->bsrc, s->bdst, GL_ONE, GL_ZERO);
        glBlendColor(s->bc[0], s->bc[1], s->bc[2], 1.0f);
    } else glDisable(GL_BLEND);
    glColorMask(s->cmask & 1 ? GL_TRUE : GL_FALSE, s->cmask & 2 ? GL_TRUE : GL_FALSE, s->cmask & 4 ? GL_TRUE : GL_FALSE,
                s->cmask & 8 ? GL_TRUE : GL_FALSE);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(s->zfunc);
    glDepthMask(s->zwrite ? GL_TRUE : GL_FALSE);
    if (s->stencil) {
        glEnable(GL_STENCIL_TEST);
        glStencilFunc(s->sfunc, s->sref, (GLuint)s->scmask);
        glStencilOp(s->sfail, s->szfail, s->szpass);
        glStencilMask((GLuint)s->swmask);
    } else glDisable(GL_STENCIL_TEST);
    uint64_t q2 = tns();
    Prog *pg = spec_program(s);
    const Locs *L = pg ? &pg->L : s->hw ? &g_hlocs : &g_locs;
    use_prog(pg ? pg->prog : s->hw ? g_prog_hw : g_prog);
    g_st.seg_ns[4] += tns() - q2;
    {
        /* only the values that changed for this program (the uber programs: all of them) */
        static UCache none;
        UCache *u = pg ? &pg->u : &none;
        int all = !u->valid;
        float scr[2] = { 2.0f / (float)t->w, 2.0f / (float)t->h };
        float zr[4] = { s->zrange[0], s->zrange[1], s->lod, (float)s->lod_const };
#define UPD(field, call) if (all || memcmp(u->field, field, sizeof(u->field))) { memcpy(u->field, field, sizeof(u->field)); call; }
        UPD(scr, glUniform2f(L->scr, scr[0], scr[1]))
        const GLuint *mode = s->mode;
        UPD(mode, glUniform4ui(L->mode, mode[0], mode[1], mode[2], mode[3]))
        const float *env = s->env, *fogcol = s->fogcol, *fixa = s->fixa, *uvx = s->uvx;
        UPD(env, glUniform3fv(L->env, 1, env))
        UPD(fogcol, glUniform3fv(L->fogcol, 1, fogcol))
        UPD(fixa, glUniform3fv(L->fixa, 1, fixa))
        UPD(zr, glUniform4fv(L->zr, 1, zr))
        UPD(uvx, glUniform4fv(L->uvx, 1, uvx))
#undef UPD
        u->valid = pg != NULL;
    }
    if (s->cull) {
        /* GL rows are PSP rows, so the PSP's screen orientation is GL's */
        glEnable(GL_CULL_FACE);
        glCullFace(GL_BACK);
        glFrontFace(s->cull == 1 ? GL_CCW : GL_CW);
    } else glDisable(GL_CULL_FACE);
    uint64_t q3 = tns();
    if (s->hw) {
        /* this batch's parameter blocks into the next texture of the ring: the rows they use */
        uint32_t texels = g_npar, rows = (texels + PAR_W - 1) / PAR_W;
        if (g_par_base < 0) g_par_ring = (g_par_ring + 1) % PAR_RING;
        glActiveTexture(GL_TEXTURE1);
        if (g_par_base >= 0) {
            uint32_t w = (uint32_t)(g_ar_seg * AR_WINS + g_arp_win);
            memcpy(g_arp + ((size_t)w * AR_WIN + (uint32_t)g_par_base) * 16, g_par, (size_t)texels * 16);
            g_arp_pos = (uint32_t)g_par_base + texels;
            glBindTexture(GL_TEXTURE_BUFFER, g_arp_tex[w]);
        } else if (g_par_buf_mode) {
            glBindBuffer(GL_TEXTURE_BUFFER, g_par_bo[g_par_ring]);
            buf_fill(GL_TEXTURE_BUFFER, g_par_bo[g_par_ring], (size_t)texels * 16, g_par);
            glBindTexture(GL_TEXTURE_BUFFER, g_par_tex[g_par_ring]);
        } else {
            glBindTexture(GL_TEXTURE_2D, g_par_tex[g_par_ring]);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, PAR_W, (GLsizei)rows, GL_RGBA, GL_FLOAT, g_par);
        }
        /* a buffer texture uses no sampler, but Mali driver g29p1 (5.10 kernel) crashes in the draw without one */
        glBindSampler(1, g_point);
    }
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, s->tex ? s->tex : g_white);
    glBindSampler(0, s->sampler);
    if (s->hw && g_mt) {
        glBindTexture(GL_TEXTURE_2D, g_bt[0] ? g_bt[0] : g_white);
        glBindSampler(0, g_bs[0]);
        for (int k = 1, n = pg ? batch_units() : MT_SLOTS; k < n; k++) {
            GLuint tx = k < g_nbt ? (g_bt[k] ? g_bt[k] : g_white) : g_white, sm = k < g_nbt ? g_bs[k] : 0;
            /* always bound: a cache of the bindings would miss a texture deleted (evicted) and its name
             * given to a new one, and the draw would sample freed memory */
            glActiveTexture(GL_TEXTURE0 + k + 1);
            glBindTexture(GL_TEXTURE_2D, tx);
            glBindSampler(k + 1, sm);
        }
        glActiveTexture(GL_TEXTURE0);
    }
    ptrdiff_t av = -1, ai = -1;
    if (s->hw) {
        if (g_hb >= 0) { av = g_hb; bifrost_vd_kick(); px_vertex_wait(g_hb_seq); }
        else av = ar_put(g_hverts, g_nhverts * sizeof(GpuHwVertex), sizeof(GpuHwVertex));
        if (av >= 0) ai = ar_put(g_hidx, g_nhidx * sizeof(uint32_t), sizeof(uint32_t));
        if (ai < 0 && g_hb >= 0) {  /* no room for the indices: back out of the arena, the old way */
            bifrost_vd_wait(g_hb_seq, VD_LIST);
            grow((void **)&g_hverts, &g_hvcap, g_nhverts, sizeof(GpuHwVertex));
            memcpy(g_hverts, g_ar + g_hb, g_nhverts * sizeof(GpuHwVertex));
        }
        if (ai >= 0) glBindVertexArray(g_ar_hw_vao);
        else {
            g_hw_ring = (g_hw_ring + 1) % HW_RING;
            glBindVertexArray(g_hw_vao[g_hw_ring]);
            glBindBuffer(GL_ARRAY_BUFFER, g_hw_vbo[g_hw_ring]);
        }
    }
    GLint first = 0;
    int idx16 = 0;
    uint64_t b0 = tns();
    g_st.seg_ns[0] += q1 - q0; g_st.seg_ns[1] += q2 - q1; g_st.seg_ns[2] += q3 - q2; g_st.seg_ns[3] += b0 - q3;
    if (s->hw && ai >= 0) {
    } else if (s->hw) {
        buf_fill(GL_ARRAY_BUFFER, g_hw_vbo[g_hw_ring], g_nhverts * sizeof(GpuHwVertex), g_hverts);
        static int i16 = -1;
        if (i16 < 0) i16 = getenv("BIFROST_IDX16") != NULL;
        idx16 = i16 && g_nhverts <= 65536;
        if (idx16) {
            static uint16_t *s16;
            static size_t s16cap;
            if (s16cap < g_nhidx) { s16cap = g_nhidx * 2; s16 = realloc(s16, s16cap * sizeof(uint16_t)); }
            for (uint32_t i = 0; i < g_nhidx; i++) s16[i] = (uint16_t)g_hidx[i];
            buf_fill(GL_ELEMENT_ARRAY_BUFFER, g_hw_ebo[g_hw_ring], g_nhidx * sizeof(uint16_t), s16);
        } else buf_fill(GL_ELEMENT_ARRAY_BUFFER, g_hw_ebo[g_hw_ring], g_nhidx * sizeof(uint32_t), g_hidx);
    } else first = sw_vertices(g_verts, (uint32_t)g_nverts);
    uint64_t b1 = tns();
    if (s->hw && ai >= 0) {
        glDrawRangeElementsBaseVertex(GL_TRIANGLES, 0, (GLuint)g_nhverts - 1, (GLsizei)g_nhidx, GL_UNSIGNED_INT, (const void *)ai, (GLint)(av / (ptrdiff_t)sizeof(GpuHwVertex)));
        g_st.hw_batches++;
    } else if (s->hw) {
        glDrawRangeElements(GL_TRIANGLES, 0, (GLuint)g_nhverts - 1, (GLsizei)g_nhidx, idx16 ? GL_UNSIGNED_SHORT : GL_UNSIGNED_INT, 0);
        g_st.hw_batches++;
    } else glDrawArrays(GL_TRIANGLES, first, (GLsizei)g_nverts);
    g_nhverts = g_nhidx = 0;
    g_hb = -1;
    g_npar = 0;
    g_par_last = -1;
    if (s->cull) glDisable(GL_CULL_FACE);  /* the other draws (quads, copies, the window) assume no culling */
    g_st.upload_ns += b1 - b0;
    g_st.drawcall_ns += tns() - b1;
    g_nverts = 0;
    g_st.gl_draws++;
}
/* BIFROST_PIXEL=frame,x,y (with BIFROST_MULTITEX=0): which GL draws change one pixel of each target in that frame */
static void pixel_history(void) {
    static int on = -1, fr, px, py;
    if (on < 0) { const char *e = getenv("BIFROST_PIXEL"); on = e && sscanf(e, "%d,%d,%d", &fr, &px, &py) == 3; }
    if (!on || (int)g_frame != fr) return;
    static uint32_t last[MAX_TARGETS];
    static int n;
    const DrawState *s = &g_pend;
    const Target *t = &g_targets[s->target];
    uint32_t c = 0;
    n++;
    if (px >= t->w || py >= t->h) return;
    glBindFramebuffer(GL_FRAMEBUFFER, t->fbo); g_bound_fbo = -1;
    glReadPixels(px, py, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &c);
    if (c == last[s->target]) return;
    printf("[pixel] draw %d target %08X: %08X -> %08X hw %d tex %u lod %.2f/%d blend %d %04X %04X %04X bc %.2f mask %d z %04X/%d stencil %d %04X ref %02X mask %02X mode %X %u %u %X env %.2f %.2f %.2f\n",
           n, t->addr, last[s->target], c, s->hw, s->tex, s->lod, s->lod_const, s->blend, s->bsrc, s->bdst, s->beq, s->bc[0], s->cmask, s->zfunc, s->zwrite,
           s->stencil, s->sfunc, s->sref, s->scmask, s->mode[0], s->mode[1], s->mode[2], s->mode[3], s->env[0], s->env[1], s->env[2]);
    for (size_t i = 0; s->tex && i < TEX_SLOTS; i++) if (g_tex[i].key && g_tex[i].tex == s->tex) {
        printf("[pixel]   texture %dx%d, %d levels, key %016llx\n", g_tex[i].w, g_tex[i].h, g_tex[i].levels, (unsigned long long)g_tex[i].key);
        for (int l = 0; l < g_tex[i].levels; l++) {
            int w = imax(1, g_tex[i].w >> l), h = imax(1, g_tex[i].h >> l);
            uint8_t *d = malloc((size_t)w * h * 4);
            glBindFramebuffer(GL_FRAMEBUFFER, g_read_fbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s->tex, l);
            glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, d);
            char nm[64]; snprintf(nm, sizeof(nm), "pixel-%d-l%d-%dx%d.rgba", n, l, w, h);
            FILE *o = fopen(nm, "wb"); if (o) { fwrite(d, 4, (size_t)w * h, o); fclose(o); }
            free(d);
        }
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    }
    for (int i = 0; i < g_ntargets; i++) if (s->tex && g_targets[i].tex == s->tex) {
        const Target *u = &g_targets[i];
        printf("[pixel]   texture is target %08X (%dx%d), part %.3f %.3f + %.3f %.3f, written %d..%d, %d..%d\n", u->addr, u->w, u->h, s->uvx[0], s->uvx[1], s->uvx[2], s->uvx[3],
               u->ux0, u->ux1, u->uy0, u->uy1);
        uint8_t *d = malloc((size_t)u->w * u->h * 4);
        glBindFramebuffer(GL_FRAMEBUFFER, u->fbo);
        glReadPixels(0, 0, u->w, u->h, GL_RGBA, GL_UNSIGNED_BYTE, d);
        char nm[64]; snprintf(nm, sizeof(nm), "pixel-%d-target-%dx%d.rgba", n, u->w, u->h);
        FILE *o = fopen(nm, "wb"); if (o) { fwrite(d, 4, (size_t)u->w * u->h, o); fclose(o); }
        free(d);
    }
    last[s->target] = c;
}
static void flush(void) {
    if (!g_pending) return;
    uint64_t t0 = tns();
    flush_impl();
    pixel_history();
    g_st.flush_ns += tns() - t0;
}

/* the GL state of a draw and its target; 0 when it draws nowhere */
static int build_state(const GpuDraw *d, const GpuVertex *v, DrawState *sp, int *pti, int *pox, int *poy, int *px1, int *py1, int *px2, int *py2) {
    /* BIFROST_SKIP_FX: like PPSSPP's "skip buffer effects", draws into buffers that are never shown
     * (glow, blur, haze passes) and draws that texture from a drawn buffer are left out */
    static int skip_fx = -1;
    if (skip_fx < 0) skip_fx = getenv("BIFROST_SKIP_FX") != NULL;
    if (skip_fx && g_ndisp && (!rt_gpu_shown_fb(d->fb_addr) || (d->textured && d->tex_target))) {
        g_st.fx_skipped++;
        return 0;
    }
    int bpp = d->fb_fmt == 3 ? 4 : 2, ox, oy;
    uint32_t pitch = (d->fb_stride ? d->fb_stride : 512) * (uint32_t)bpp;
    int ti = target_for_draw(d->fb_addr, pitch, bpp, (int)d->fb_fmt, &ox, &oy);
    if (ti < 0) return 0;
    if (d->textured && d->tex_target && (ox || oy)) {
        /* a draw into one part of a target that textures from another part of it (the bloom chain
         * steps through regions of one buffer): give the drawn region a target of its own, so the
         * source is sampled in place, where a copy would cost two render passes on Mali */
        int tx, ty;
        if (target_for_texture(d->tex_addr, d->tex_pitch, d->tex_bpp, &tx, &ty) == ti) {
            int own = -1;
            for (int i = 0; i < g_ntargets && own < 0; i++)
                if (g_targets[i].addr == d->fb_addr && g_targets[i].pitch == pitch && g_targets[i].bpp == bpp) own = i;
            if (own < 0) own = new_target(d->fb_addr, pitch, bpp, (int)d->fb_fmt);
            if (own >= 0) { ti = own; ox = oy = 0; g_st.splits++; }
        }
    }
    Target *t = &g_targets[ti];
    DrawState s;
    memset(&s, 0, sizeof(s));
    s.target = ti;
    s.uvx[0] = s.uvx[1] = 1.0f;
    uint32_t extra = 0, wrap = 0;
    int levels = 1, hd = 0;
    if (d->textured) {
        if (d->tex_target) {
            int tx = 0, ty = 0, si = target_for_texture(d->tex_addr, d->tex_pitch, d->tex_bpp, &tx, &ty);
            if (si >= 0 && si != ti) {
                /* another target: sample it in place (GL keeps the order of draws), no copy */
                const Target *src = &g_targets[si];
                resolve(si);
                s.tex = src->tex;
                s.uvx[0] = (float)d->tex_w / (float)src->w;
                s.uvx[1] = (float)d->tex_h / (float)src->h;
                s.uvx[2] = (float)tx / (float)src->w;
                s.uvx[3] = (float)ty / (float)src->h;
                extra |= F_INPLACE | (d->clampS ? F_CLAMPS : 0) | (d->clampT ? F_CLAMPT : 0);
                wrap = (uint32_t)(31 - __builtin_clz((unsigned)imax(d->tex_w, 1))) << 16 | (uint32_t)(31 - __builtin_clz((unsigned)imax(d->tex_h, 1))) << 20;
                g_st.direct++;
            } else if (si >= 0) s.tex = snapshot(si, tx, ty, d->tex_w, d->tex_h);
            if (d->tex_fmt == 0) extra |= F_TEXOPAQUE;
        } else {
            TexEntry *e = tex_slot(d->tex_key | 1);
            if (e->key) {
                s.tex = e->tex; e->used = g_frame; levels = e->levels;
                if (e->hd) {
                    if (e->hd_tex) { s.tex = e->hd_tex; hd = e->hd_levels; }
                    else if (!e->hd_asked) hd_ask(e);
                }
            }
        }
    }
    if (hd) {  /* larger than the game's: always through its smaller copies, or it would glitter */
        GpuDraw q = *d;
        q.minf = q.magf = 1;
        q.mipf = 0;
        levels = hd;
        s.sampler = sampler_for(&q, levels);
        static float sharp = 1;
        if (sharp > 0) { const char *q_ = getenv("BIFROST_HD_LOD"); sharp = q_ ? -fabsf((float)atof(q_)) : -0.5f; }
        s.lod = sharp;
        goto blending;
    }
    if (d->levels > 0 && d->levels < levels) levels = d->levels;
    s.sampler = s.tex ? sampler_for(d, levels) : g_point;
    float off = (float)d->lodoff / 16.0f, top = (float)(levels - 1);
    if (d->lodmode == 2) { s.lod = off < 0 ? 0 : off > top ? top : off; s.lod_const = 1; }
    else if (d->lodmode == 1 && levels > 1 && bifrost_lodslope > 0) {
        /* the level follows the distance, as in rt_gesoft's texture() */
        s.lod = off + 1.0f + log2f(bifrost_lodslope);
        s.lod_const = 2;
    } else s.lod = levels > 1 ? off : 0.0f;
blending:;
    /* blending */
    int uses_a = 0, uses_b = 0, srcfix = 0;
    if (d->blend) {
        s.blend = 1;
        s.bsrc = map_factor(d->bsrc, 0, d->fixa, &uses_a);
        s.bdst = map_factor(d->bdst, 1, d->fixb, &uses_b);
        if (uses_a && uses_b) { srcfix = 1; s.bsrc = GL_ONE; uses_a = 0; }
        color3(uses_a ? d->fixa : d->fixb, s.bc);
        s.beq = k_op[d->beq % 6];
    }
    s.cmask = ((d->mask_rgb & 0xFF) != 0xFF ? 1 : 0) | ((d->mask_rgb & 0xFF00) != 0xFF00 ? 2 : 0) |
              ((d->mask_rgb & 0xFF0000) != 0xFF0000 ? 4 : 0) | (d->write_alpha ? 8 : 0);
    s.zfunc = k_cmp[d->zfunc & 7];
    s.zwrite = d->zwrite ? 1 : 0;
    if (d->clear_stencil) {
        s.stencil = 1;
        s.sfunc = GL_ALWAYS;
        s.sfail = s.szfail = s.szpass = GL_REPLACE;
        s.scmask = 0xFF;
        s.swmask = (int)(~d->skeep & 0xFF);
        s.sref = v ? v[0].c0[3] : 0;
    } else if (d->stest) {
        s.stencil = 1;
        s.sfunc = k_cmp[d->sfunc & 7];
        s.sfail = k_sop[d->sfail & 7];
        s.szfail = k_sop[d->zfail & 7];
        s.szpass = k_sop[d->zpass & 7];
        s.scmask = d->smask & 0xFF;
        s.swmask = (int)(~d->skeep & 0xFF);
        s.sref = d->sref & 0xFF;
    }
    int x1 = imax(d->sx1 + ox, 0), y1 = imax(d->sy1 + oy, 0);
    int x2 = imin(d->sx2 + ox, t->w - 1), y2 = imin(d->sy2 + oy, t->h - 1);
    s.sx = x1; s.sy = y1;
    s.sw = x2 >= x1 ? x2 - x1 + 1 : 0;
    s.sh = y2 >= y1 ? y2 - y1 + 1 : 0;
    s.mode[0] = d->flags | (srcfix ? F_SRCFIX : 0) | extra;
    if (d->textured && !s.tex) s.mode[0] &= ~(uint32_t)GPU_F_TEX;
    s.mode[1] = d->texfunc;
    s.mode[2] = d->afunc;
    s.mode[3] = (d->aref & 0xFF) | ((d->amask & 0xFF) << 8) | wrap;
    color3(d->env, s.env);
    color3(d->fogcol, s.fogcol);
    color3(d->fixa, s.fixa);
    s.zrange[0] = d->minz / 65535.0f;
    s.zrange[1] = d->maxz / 65535.0f;
    *sp = s; *pti = ti; *pox = ox; *poy = oy; *px1 = x1; *py1 = y1; *px2 = x2; *py2 = y2;
    return 1;
}

/* BIFROST_DRAWLOG=from,to: the PSP draws that clear, or that start using another colour or depth buffer, in those frames */
static void draw_log(const GpuDraw *d, const GpuVertex *v, uint32_t n, int hw) {
    static int on = -1, a, b;
    if (on < 0) { const char *e = getenv("BIFROST_DRAWLOG"); on = e && sscanf(e, "%d,%d", &a, &b) == 2; }
    if (!on || (int)g_frame < a || (int)g_frame > b) return;
    static uint32_t lf, lz, lfr, k;
    if (lfr != (uint32_t)g_frame) { lfr = (uint32_t)g_frame; k = 0; lf = lz = 0; }
    k++;
    static int fx = -1;
    if (fx < 0) fx = getenv("BIFROST_DRAWLOG_FX") != NULL;
    static int all = -1;
    if (all < 0) all = getenv("BIFROST_DRAWLOG_ALL") != NULL;
    if (all) {  /* every draw: its texture and blending, and the area of its triangles on the screen when they are known */
        double ar = 0;
        for (uint32_t i = 0; v && i + 2 < n; i += 3) ar += fabs((double)(v[i + 1].x - v[i].x) * (v[i + 2].y - v[i].y) - (double)(v[i + 2].x - v[i].x) * (v[i + 1].y - v[i].y)) / 2;
        printf("[all] %u %s fb%06X tex%08X %dx%d f%d blend%d %d/%d z%d n %u area %.0f\n", lfr, hw ? "hw" : "sw", d->fb_addr & 0xFFFFFF, d->textured ? d->tex_addr : 0, d->textured ? d->tex_w : 0, d->textured ? d->tex_h : 0, d->tex_fmt,
               d->blend, d->bsrc, d->bdst, d->zwrite, n, ar);
        return;
    }
    if (fx) {  /* only the passes that read a drawn buffer, or draw into one that is not shown */
        if (!(d->textured && d->tex_target) && (d->fb_addr & 0x1FFFFF) % 0x8C000 == 0 && d->fb_stride == 512) return;
        float a0 = 1e9f, b0 = 1e9f, a1 = -1e9f, b1 = -1e9f;
        for (uint32_t i = 0; v && i < n; i++) { a0 = fminf(a0, v[i].x); a1 = fmaxf(a1, v[i].x); b0 = fminf(b0, v[i].y); b1 = fmaxf(b1, v[i].y); }
        printf("[fxlog] %u #%u fb %08X/%u f%u <- %s%08X/%u %dx%d n %u box %.0f,%.0f-%.0f,%.0f sc %d,%d-%d,%d blend %d %d/%d col %02X%02X%02X%02X %s%s\n", lfr, k, d->fb_addr, d->fb_stride, d->fb_fmt,
               d->textured ? d->tex_target ? "T" : "t" : "-", d->textured ? d->tex_addr : 0, d->textured ? d->tex_pitch : 0, d->textured ? d->tex_w : 0, d->textured ? d->tex_h : 0,
               n, a0, b0, a1, b1, d->sx1, d->sy1, d->sx2, d->sy2, d->blend, d->bsrc, d->bdst, v ? v[0].c0[0] : 0, v ? v[0].c0[1] : 0, v ? v[0].c0[2] : 0, v ? v[0].c0[3] : 0, hw ? "hw " : "", d->flags & GPU_F_CLEAR ? "clear" : "");
        return;
    }
    int clr = (d->flags & GPU_F_CLEAR) != 0;
    if (!clr && d->fb_addr == lf && d->z_addr == lz && !(d->zfunc == 1 && d->zwrite)) return;
    lf = d->fb_addr; lz = d->z_addr;
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f, z0 = 1e9f, z1 = -1e9f;
    for (uint32_t i = 0; v && i < n; i++) {
        x0 = fminf(x0, v[i].x); x1 = fmaxf(x1, v[i].x); y0 = fminf(y0, v[i].y); y1 = fmaxf(y1, v[i].y); z0 = fminf(z0, v[i].z); z1 = fmaxf(z1, v[i].z);
    }
    printf("[drawlog] frame %u draw %u: fb %08X/%u fmt %u z %08X/%u %s hw %d zfunc %d zwrite %d rgbmask %06X stencil %d n %u x %.0f..%.0f y %.0f..%.0f z %.4f..%.4f scissor %d,%d-%d,%d\n", lfr, k, d->fb_addr, d->fb_stride, d->fb_fmt, d->z_addr,
           d->z_stride, clr ? "CLEAR" : "draw", hw, d->zfunc, d->zwrite, d->mask_rgb, d->clear_stencil, n, x0, x1, y0, y1, z0, z1, d->sx1, d->sy1, d->sx2, d->sy2);
}

/* The game draws the sky first and clears depth after it, so the sky is tested against what the frame
 * before left in the PSP's one depth buffer. Here each screen buffer has its own, whose leftovers are two
 * frames old, as old as the picture under them: they kept the sky off exactly the moving things of that
 * picture, which stayed on screen as ghosts. So when the game clears the whole depth buffer every frame,
 * that clear is also done before the frame's first draw. BIFROST_LATE_ZCLEAR=1: as before. */
static void frame_depth(Target *t, const GpuDraw *d) {
    static int late = -1;
    if (late < 0) { const char *e = getenv("BIFROST_LATE_ZCLEAR"); late = e && atoi(e) > 0; }
    if (t->drawn_frame == g_frame || !t->zc_frame || t->zc_frame != t->drawn_frame || late || (d->flags & GPU_F_CLEAR)) return;
    flush();
    bind_target(t);
    glDisable(GL_SCISSOR_TEST);
    glDepthMask(GL_TRUE);
    glClearDepthf(t->zc_val);
    glClear(GL_DEPTH_BUFFER_BIT);
}
/* a depth clear by the game (it comes as strips from the top down) */
static void note_depth_clear(Target *t, float x0, float y0, float x1, float y1, float z) {
    if (t->zc_part != g_frame) { t->zc_part = g_frame; t->zc_rows = 0; }
    if (x0 > 1 || x1 < DISP_W - 1 || y0 > t->zc_rows + 1) return;  /* a pixel of slack: the strips have sub-pixel edges */
    if (y1 > t->zc_rows) t->zc_rows = y1;
    if (t->zc_rows >= DISP_H - 1) { t->zc_frame = g_frame; t->zc_val = z / 65535.0f; }
}

static void draw_impl(const GpuDraw *d, const GpuVertex *v, uint32_t n) {
    if (!g_on || !n) return;
    draw_log(d, v, n, 0);
    DrawState s;
    int ti, ox, oy, x1, y1, x2, y2;
    if (!build_state(d, v, &s, &ti, &ox, &oy, &x1, &y1, &x2, &y2)) return;
    Target *t = &g_targets[ti];
    int bpp = d->fb_fmt == 3 ? 4 : 2;
    frame_depth(t, d);
    if (g_pending && !memcmp(&g_pend, &s, sizeof(s))) g_st.merged++;
    else { flush(); g_pend = s; g_pending = 1; }
    grow((void **)&g_verts, &g_vcap, g_nverts + n, sizeof(GpuVertex));
    GpuVertex *o = g_verts + g_nverts;
    memcpy(o, v, n * sizeof(GpuVertex));
    float bx0 = 1e30f, by0 = 1e30f, bx1 = -1e30f, by1 = -1e30f;
    for (uint32_t i = 0; i < n; i++) {
        o[i].x += (float)ox;
        o[i].y += (float)oy;
        if (o[i].x < bx0) bx0 = o[i].x;
        if (o[i].x > bx1) bx1 = o[i].x;
        if (o[i].y < by0) by0 = o[i].y;
        if (o[i].y > by1) by1 = o[i].y;
    }
    g_nverts += n;
    if ((d->flags & GPU_F_CLEAR) && d->zwrite && d->sx1 <= 0 && d->sy1 <= 0 && d->sx2 >= DISP_W - 1 && d->sy2 >= DISP_H - 1) note_depth_clear(t, bx0, by0, bx1, by1, v[0].z);
    int wx0 = imax(x1, (int)bx0), wy0 = imax(y1, (int)by0), wx1 = imin(x2 + 1, (int)bx1 + 1), wy1 = imin(y2 + 1, (int)by1 + 1);
    if (s.sw && s.sh) mark_written(t, wx0, wy0, wx1, wy1);
    if (s.stencil && (d->clear_stencil || ((d->sfail || d->zfail || d->zpass) && (~d->skeep & 0xFF)))) t->stencil_dirty = 1;
    t->drawn_frame = g_frame;
    t->fmt = (int)d->fb_fmt;
    g_st.draws++;
    g_st.verts += n;
    /* a 32-bit fill over memory a 16-bit target uses: the same fill there, when the 32-bit value
     * is two equal 16-bit pixels (rt_gpu.c) */
    if (bpp == 4 && !d->textured && !(d->flags & GPU_F_FOG) && !d->mask_rgb && !d->skeep && wx1 > wx0 && wy1 > wy0) {
        int same = 1, alpha = -1;
        for (uint32_t i = 1; i < n && same; i++) same = !memcmp(v[i].c0, v[0].c0, 4) && !memcmp(v[i].c1, v[0].c1, 3);
        same = same && !v[0].c1[0] && !v[0].c1[1] && !v[0].c1[2];
        if (d->blend && !(d->bsrc == 2 && d->bdst == 3 && d->beq == 0 && v[0].c0[3] == 255)) same = 0;
        if (d->flags & GPU_F_CLEAR) alpha = d->clear_stencil ? v[0].c0[3] : -1;
        else if (d->stest && d->sfunc == 1 && d->zfunc == 1) alpha = d->zpass == 1 ? 0 : d->zpass == 2 ? (d->sref & 0xFF) : -1;
        uint32_t v32 = (uint32_t)v[0].c0[0] | (uint32_t)v[0].c0[1] << 8 | (uint32_t)v[0].c0[2] << 16 | (uint32_t)alpha << 24;
        if (same && alpha >= 0 && (v32 & 0xFFFF) == (v32 >> 16)) {
            uint8_t px[2] = { (uint8_t)v32, (uint8_t)(v32 >> 8) };
            for (int i = 0; i < g_ntargets; i++) {
                Target *u = &g_targets[i];
                if (i == ti || u->pitch != t->pitch || u->bpp != 2) continue;
                int64_t offb = (int64_t)t->addr - (int64_t)u->addr, dy = offb >= 0 ? offb / u->pitch : -((-offb + u->pitch - 1) / u->pitch);
                int64_t dxb = offb - dy * (int64_t)u->pitch;
                if (dxb & 1 || dxb + (int64_t)wx1 * 4 > (int64_t)u->pitch) continue;
                int ux0 = imax(0, (int)(dxb / 2) + 2 * wx0), ux1 = imin(u->w, (int)(dxb / 2) + 2 * wx1);
                int uy0 = imax(0, (int)dy + wy0), uy1 = imin(u->h, (int)dy + wy1);
                if (ux1 <= ux0 || uy1 <= uy0 || ux1 <= u->ux0 || ux0 >= u->ux1 || uy1 <= u->uy0 || uy0 >= u->uy1) continue;
                flush();
                uint32_t c = pixel_in(px, u->fmt);
                bind_target(u);
                glEnable(GL_SCISSOR_TEST);
                scissor(u, ux0, uy0, ux1 - ux0, uy1 - uy0);
                glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_FALSE);
                glClearColor((c & 0xFF) / 255.0f, ((c >> 8) & 0xFF) / 255.0f, ((c >> 16) & 0xFF) / 255.0f, 0.0f);
                glClear(GL_COLOR_BUFFER_BIT);
                mark_written(u, ux0, uy0, ux1, uy1);
                g_st.fills++;
            }
        }
    }
}
/* The game's two full-screen effects, every frame: it copies the picture into a 240x136 buffer and lays
 * that back over the screen as 256 wobbling tiles (the blur), then takes the bright parts of the picture
 * into the same buffer, softens them and adds them (the glow). bifrost_fx_off: 1 no blur, 2 no glow, 3 neither. */
volatile int bifrost_fx_off;
static int fx_left_out(const GpuDraw *d) {
    static int env = -1, stage;
    static uint64_t frame;
    if (env < 0) { const char *e = getenv("BIFROST_NOFX"); env = e ? atoi(e) & 3 : 0; }
    if (frame != g_frame) { frame = g_frame; stage = 0; }
    if (!d->textured || !d->tex_target || d->fb_fmt != 3 || d->tex_bpp != 4) return 0;
    int off = env | bifrost_fx_off, to = rt_gpu_shown_fb(d->fb_addr), from = rt_gpu_shown_fb(d->tex_addr);
    if (!to && from) stage = d->blend ? 2 : stage == 2 ? 2 : 1;
    static int lg = -1;
    static uint64_t lf;
    if (lg < 0) lg = getenv("BIFROST_FXLOG") != NULL;
    if (lg && to && stage == 1 && lf != g_frame) { lf = g_frame; printf("[blur] %llu %06X %06X\n", (unsigned long long)g_frame, d->fixa & 0xFFFFFF, d->fixb & 0xFFFFFF); }
    if (!off || !stage) return 0;
    if (off == 3) return 1;
    return off == 1 ? to && stage == 1 : stage == 2;
}
void rt_gpu_draw(const GpuDraw *d, const GpuVertex *v, uint32_t n) {
    if (g_on && n && fx_left_out(d)) { g_st.fx_skipped++; return; }
    uint64_t t0 = tns();
    draw_impl(d, v, n);
    g_st.draw_ns += tns() - t0;
}

int rt_gpu_hw_ready(void) { return g_on && g_prog_hw && g_par; }

/* why a draw could not join the batch before it: the first field group that differs */
static const char *k_why[] = { "target", "texture", "sampler", "scissor", "blend", "colour mask", "depth", "stencil", "shader modes",
                               "uniforms", "hw or cull", "parameters full", "after a flush" };
static unsigned long long g_why[13];
static void count_break(const DrawState *a, const DrawState *b, int full) {
    if (!g_pending) { g_why[12]++; return; }
    if (full) { g_why[11]++; return; }
#define D(f) memcmp(&a->f, &b->f, sizeof(a->f))
    int w = a->target != b->target ? 0 : a->tex != b->tex ? 1 : a->sampler != b->sampler ? 2
          : (a->sx != b->sx || a->sy != b->sy || a->sw != b->sw || a->sh != b->sh) ? 3
          : (a->blend != b->blend || a->bsrc != b->bsrc || a->bdst != b->bdst || a->beq != b->beq || D(bc)) ? 4
          : a->cmask != b->cmask ? 5 : (a->zfunc != b->zfunc || a->zwrite != b->zwrite) ? 6
          : (a->stencil != b->stencil || a->sfunc != b->sfunc || a->sfail != b->sfail || a->szfail != b->szfail || a->szpass != b->szpass ||
             a->sref != b->sref || a->scmask != b->scmask || a->swmask != b->swmask) ? 7
          : D(mode) ? 8 : (D(env) || D(fogcol) || D(fixa) || D(zrange) || D(uvx) || a->lod != b->lod || a->lod_const != b->lod_const) ? 9 : 10;
#undef D
    g_why[w]++;
}

/* build_state of the draw before, kept while the GpuDraw is the same one (bifrost_hw_gd_gen counts
 * rt_gesoft's recomputations) and nothing it looked up changed (g_state_epoch: texture uploads,
 * new targets, presents, which also evict). Draws that texture from a target are always rebuilt. */
uint32_t bifrost_hw_gd_gen;
int bifrost_hw_par_same;  /* set by rt_gesoft: the parameters are those of its draw before */
static int g_par_trust;  /* g_par_last is the block of the hardware draw before, as it came (no offset added) */

void rt_gpu_draw_hw(const GpuDraw *d, int cull, const float *params, uint32_t nvec, const GpuHwSrc *v, uint32_t nv,
                    const uint32_t *idx, uint32_t n_idx) {
    if (!g_on || !nv || !n_idx) return;
    draw_log(d, NULL, n_idx, 1);
    /* BIFROST_DROP_HW=MIN,MAX: leaves out blended draws of so many indices, to see what they cost */
    static int drop = -1, drop_max;
    if (drop < 0) { const char *e = getenv("BIFROST_DROP_HW"); drop = e && sscanf(e, "%d,%d", &drop, &drop_max) == 2 ? drop : 0; }
    if (drop && d->blend && d->bsrc == 2 && !d->zwrite && (int)n_idx >= drop && (int)n_idx <= drop_max) return;
    uint64_t t0 = tns();
    DrawState s;
    int ti, ox, oy, x1, y1, x2, y2;
    static int nocache = -1;
    if (nocache < 0) nocache = getenv("BIFROST_NO_STATE_CACHE") != NULL;
    static const GpuDraw *c_d;
    static uint32_t c_gen, c_epoch;
    static DrawState c_s;
    static int c_v[7], c_ok;
    int ok;
    if (!nocache && c_ok && d == c_d && c_gen == bifrost_hw_gd_gen && c_epoch == g_state_epoch && !d->tex_target) {
        s = c_s; ti = c_v[0]; ox = c_v[1]; oy = c_v[2]; x1 = c_v[3]; y1 = c_v[4]; x2 = c_v[5]; y2 = c_v[6]; ok = 1;
        g_st.state_cached++;
    } else {
        ok = build_state(d, NULL, &s, &ti, &ox, &oy, &x1, &y1, &x2, &y2);
        c_ok = ok && !d->tex_target;
        if (c_ok) { c_d = d; c_gen = bifrost_hw_gd_gen; c_epoch = g_state_epoch; c_s = s; c_v[0] = ti; c_v[1] = ox; c_v[2] = oy; c_v[3] = x1; c_v[4] = y1; c_v[5] = x2; c_v[6] = y2; }
    }
    if (ok) {
        frame_depth(&g_targets[ti], d);
        s.hw = 1;
        s.cull = cull;
        GLuint mtex = s.tex, msamp = s.sampler;
        int slot = 0;
        if (g_mt) s.tex = s.sampler = 0;
        int join = g_pending && g_npar + nvec <= g_par_lim && !memcmp(&g_pend, &s, sizeof(s));
        if (join && g_hb >= 0) join = g_hb_end == (size_t)g_ar_seg * AR_SEG + g_ar_pos && hb_fits(g_hb_end, nv, g_nhidx + n_idx);
        if (join && g_mt) {
            slot = -1;
            for (int k = 0; k < g_nbt && slot < 0; k++) if (g_bt[k] == mtex && g_bs[k] == msamp) slot = k;
            /* BIFROST_BLEND_UNITS=N (test): at most N textures in a batch that blends */
            static int bu = -1;
            if (bu < 0) { const char *e = getenv("BIFROST_BLEND_UNITS"); bu = e ? atoi(e) : MT_SLOTS; if (bu < 1 || bu > MT_SLOTS) bu = MT_SLOTS; }
            if (slot < 0 && g_nbt < (s.blend ? bu : MT_SLOTS)) { slot = g_nbt++; g_bt[slot] = mtex; g_bs[slot] = msamp; if (slot) g_mt_joined++; }
            if (slot < 0) join = 0;
        }
        if (join) g_st.merged++;
        else {
            count_break(&g_pend, &s, g_pending && g_npar + nvec > g_par_lim);
            flush(); g_pend = s; g_pending = 1;
            /* where the batch's parameter blocks go: known now, as the vertices carry their places */
            if (g_ar && AR_WIN - g_arp_pos < 8192 && g_arp_win + 1 < AR_WINS) { g_arp_win++; g_arp_pos = 0; }
            if (g_ar && AR_WIN - g_arp_pos >= 8192) { g_par_base = (int)g_arp_pos; g_par_lim = AR_WIN - g_arp_pos < g_par_texels ? AR_WIN - g_arp_pos : g_par_texels; }
            else { g_par_base = -1; g_par_lim = g_par_texels; }
            if (g_mt) { g_nbt = 1; g_bt[0] = mtex; g_bs[0] = msamp; slot = 0; }
            g_hb = -1;
            if (g_ar && bifrost_vd_on()) {
                size_t at = (size_t)g_ar_seg * AR_SEG + g_ar_pos, z = sizeof(GpuHwVertex);
                at = (at + z - 1) / z * z;
                if (hb_fits(at, nv, n_idx)) { g_hb = (ptrdiff_t)at; g_hb_end = at; }
            }
        }
        float *P = g_par + (size_t)g_npar * 4;
        const size_t pbytes = nvec * 4 * sizeof(float);
        const float *prev = g_par_last >= 0 && g_par_last_n == nvec ? g_par + g_par_last * 4 : NULL;
        const float *cmp = params;
        static int nopsame = -1;
        if (nopsame < 0) nopsame = getenv("BIFROST_NO_PAR_SAME") != NULL;
        if (ox || oy) {
            memcpy(P, params, pbytes);
            P[32] += (float)ox;  /* a draw at an offset into its target */
            P[33] += (float)oy;
            cmp = P;
        }
        /* the same block as the draw before (same matrices, lights, bones): its texels again;
         * compared before it is copied, as most draws reuse it */
        float id;
        if (prev && (cmp == params && bifrost_hw_par_same && g_par_trust && !nopsame ? 1 : !memcmp(prev, cmp, pbytes))) {
            id = (float)g_par_last;
            g_st.par_reused++;
        } else {
            id = (float)g_npar;
            if (cmp == params) memcpy(P, params, pbytes);
            g_par_last = g_npar;
            g_par_last_n = nvec;
            g_npar += nvec;
        }
        id += (float)(slot * 65536 + (g_par_base > 0 ? g_par_base : 0));
        if (g_hb >= 0) {
            g_hb_seq = bifrost_vd_submit(v, nv, (GpuHwVertex *)(g_ar + g_hb) + g_nhverts, id);
            g_hb_end = (size_t)g_hb + (g_nhverts + nv) * sizeof(GpuHwVertex);
            g_ar_pos = g_hb_end - (size_t)g_ar_seg * AR_SEG;
        } else {
            grow((void **)&g_hverts, &g_hvcap, g_nhverts + nv, sizeof(GpuHwVertex));
            bifrost_vd_decode(v, nv, g_hverts + g_nhverts, id);
        }
        grow((void **)&g_hidx, &g_hicap, g_nhidx + n_idx, sizeof(uint32_t));
        uint32_t base = (uint32_t)g_nhverts, *oi = g_hidx + g_nhidx;
        for (uint32_t i = 0; i < n_idx; i++) oi[i] = idx[i] + base;
        g_nhverts += nv;
        g_nhidx += n_idx;
        Target *t = &g_targets[ti];
        if (s.sw && s.sh) mark_written(t, x1, y1, x2 + 1, y2 + 1);  /* the scissor: the vertices are not on the CPU */
        if (s.stencil && (d->clear_stencil || ((d->sfail || d->zfail || d->zpass) && (~d->skeep & 0xFF)))) t->stencil_dirty = 1;
        t->drawn_frame = g_frame;
        t->fmt = (int)d->fb_fmt;
        g_st.draws++;
        g_st.hw_draws++;
        g_st.hw_verts += nv;
    }
    g_par_trust = ok && !ox && !oy;
    g_st.draw_ns += tns() - t0;
}

/* --- memory ---------------------------------------------------------------------------- */
/* reads rectangle (x, y, w, h) of target ti as RGBA8 into out */
static int download(int ti, int x, int y, int w, int h, uint32_t *out) {
    if (w <= 0 || h <= 0) return 0;
    flush();
    const Target *t = &g_targets[ti];
    if (t->k != 1.0f) {
        one_to_one();
        blit_scaled(g_one_fbo, 0, 0, t, x, y, w, h, 1);
        g_bound_fbo = -1, glBindFramebuffer(GL_READ_FRAMEBUFFER, g_one_fbo);
        x = y = 0;
    } else g_bound_fbo = -1, glBindFramebuffer(GL_READ_FRAMEBUFFER, t->fbo);
    glReadPixels(x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, out);
    bind_fb(0);
    g_st.readbacks++;
    check_gl("readback");
    return 1;
}

static void write_back(int ti, int x, int y, int w, int h) {
    Target *t = &g_targets[ti];
    w = imin(w, t->w - x);
    h = imin(h, t->h - y);
    if (w <= 0 || h <= 0) return;
    grow((void **)&g_dl, &g_dlcap, (size_t)w * h, sizeof(uint32_t));
    resolve(ti);
    if (!download(ti, x, y, w, h, g_dl)) return;
    for (int j = 0; j < h; j++) {
        uint8_t *row = rt_ptr(t->addr + (uint32_t)(y + j) * t->pitch) + (size_t)x * t->bpp;
        for (int i = 0; i < w; i++) pixel_out(row + (size_t)i * t->bpp, g_dl[(size_t)j * w + i], t->fmt);
    }
}

void rt_gpu_debug_compare_texture(uint32_t addr, uint32_t pitch, int bpp, int fmt, int w, int h) {
    int x = 0, y = 0, ti = g_on ? target_for_texture(addr, pitch, bpp, &x, &y) : -1;
    if (ti < 0) return;
    const Target *t = &g_targets[ti];
    w = imin(w, t->ux1 - x);
    h = imin(h, t->uy1 - y);
    if (w <= 0 || h <= 0) return;
    resolve(ti);
    uint32_t *g = malloc((size_t)w * h * 4);
    if (!g || !download(ti, x, y, w, h, g)) { free(g); return; }
    double sum = 0;
    int worst = 0, nch = fmt == 3 ? 4 : 3;
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++) {
            uint32_t m = pixel_in(rt_ptr(addr + (uint32_t)j * pitch + (uint32_t)i * (uint32_t)bpp), fmt), c = g[(size_t)j * w + i];
            for (int ch = 0; ch < nch; ch++) {
                int dd = abs((int)((m >> (8 * ch)) & 0xFF) - (int)((c >> (8 * ch)) & 0xFF));
                sum += dd;
                if (dd > worst) worst = dd;
            }
        }
    printf("[gpu-check] texture %08X pitch %u fmt %d %dx%d (target %08X +%d,%d): mean |diff| %.2f, max %d\n", addr, pitch, fmt, w, h,
           t->addr, x, y, sum / ((double)w * h * nch), worst);
    free(g);
}

void rt_gpu_transfer_begin(uint32_t src, uint32_t spitch, int sx, int sy, uint32_t dst, uint32_t dpitch, int dx, int dy,
                           int w, int h, int bpp, int readback) {
    g_xfer_gpu = 0;
    if (!g_on) return;
    int stx = 0, sty = 0, dtx = 0, dty = 0;
    int s = target_for_rect(src, spitch, bpp, sx, sy, w, h, 1, &stx, &sty);
    if (s < 0) return;
    int d = target_for_rect(dst, dpitch, bpp, dx, dy, w, h, 0, &dtx, &dty);
    if (d >= 0) {
        GLuint snap = snapshot(s, stx, sty, w, h); /* source and destination may overlap */
        if (!snap) return;
        Target *dt = &g_targets[d];
        if (dt->k != 1.0f) {
            GLuint from = 0;
            for (int i = 0; i < g_nsnaps; i++) if (g_snaps[i].tex == snap) from = g_snaps[i].fbo;
            blit_scaled(from, 0, 0, dt, dtx, dty, w, h, 0);
        } else copy_tex(snap, 0, 0, 0, dt->tex, dtx, dty, imin(w, dt->w - dtx), imin(h, dt->h - dty));
        mark_written(dt, dtx, dty, dtx + w, dty + h);
        g_xfer_gpu = 1;
        g_st.gpu_copies++;
        return;
    }
    if (readback) write_back(s, stx, sty, w, h);
}

static void memory_written(uint32_t dst, uint32_t dpitch, int dx, int dy, int w, int h, int bpp) {
    if (!g_on) return;
    int tx = 0, ty = 0, d = target_for_rect(dst, dpitch, bpp, dx, dy, w, h, 0, &tx, &ty);
    if (d < 0) return;
    Target *t = &g_targets[d];
    upload_target(t, tx, ty, w, h, t->addr + (uint32_t)ty * t->pitch + (uint32_t)tx * (uint32_t)t->bpp, t->pitch, t->fmt);
    mark_written(t, tx, ty, tx + w, ty + h);
    t->mem_hash = display_hash(t);
}

void rt_gpu_transfer_end(uint32_t dst, uint32_t dpitch, int dx, int dy, int w, int h, int bpp) {
    if (!g_xfer_gpu) memory_written(dst, dpitch, dx, dy, w, h, bpp);
}

void rt_gpu_memory_written(uint32_t dst, uint32_t dpitch, int dx, int dy, int w, int h, int bpp) {
    memory_written(dst, dpitch, dx, dy, w, h, bpp);
}

void rt_gpu_sync_span(uint32_t addr, uint32_t size) {
    if (!g_on || !size) return;
    int order[MAX_TARGETS], n = 0;
    for (int i = 0; i < g_ntargets; i++) {
        const Target *t = &g_targets[i];
        if (t->ux1 <= t->ux0 || t->uy1 <= t->uy0) continue;
        uint32_t lo = t->addr + (uint32_t)t->uy0 * t->pitch, hi = t->addr + (uint32_t)t->uy1 * t->pitch;
        if (addr + size <= lo || addr >= hi) continue;
        int k = n++;
        while (k > 0 && g_targets[order[k - 1]].seq > t->seq) { order[k] = order[k - 1]; k--; }
        order[k] = i;
    }
    for (int k = 0; k < n; k++) {
        const Target *t = &g_targets[order[k]];
        int y0 = t->uy0, y1 = t->uy1;
        if (addr > t->addr) y0 = imax(y0, (int)((addr - t->addr) / t->pitch));
        y1 = imin(y1, (int)((addr + size - t->addr + t->pitch - 1) / t->pitch));
        write_back(order[k], t->ux0, y0, t->ux1 - t->ux0, y1 - y0);
    }
}

/* --- presentation ---------------------------------------------------------------------- */
static int display_target(uint32_t addr, uint32_t stride, uint32_t fmt, int *x, int *y) {
    int bpp = fmt == 3 ? 4 : 2, best = -1;
    uint32_t pitch = stride * (uint32_t)bpp;
    for (int i = 0; i < g_ntargets; i++) {
        int px, py;
        if (!locate(&g_targets[i], addr, pitch, bpp, &px, &py)) continue;
        if (px == 0 && py == 0) { *x = *y = 0; return i; }
        if (best < 0 || g_targets[i].seq > g_targets[best].seq) { best = i; *x = px; *y = py; }
    }
    return best;
}

static void draw_to_window(int ti, int x, int y) {
    int sw = 0, sh = 0;
    SDL_GetWindowSizeInPixels(g_win, &sw, &sh);
    if (px_presenting()) {
        PxPresent p = { 0 };
        if (ti >= 0 && sw > 0 && sh > 0) {
            const Target *t = &g_targets[ti];
            float f = (float)sw / DISP_W < (float)sh / DISP_H ? (float)sw / DISP_W : (float)sh / DISP_H;
            int dw = (int)floorf(DISP_W * f), dh = (int)floorf(DISP_H * f);
            p = (PxPresent){ t->tex, { (sw - dw) / 2, (sh - dh) / 2, dw, dh },
                             { (float)x, (float)y, (float)(x + imin(DISP_W, t->w - x)), (float)(y + imin(DISP_H, t->h - y)) },
                             { (float)t->w, (float)t->h } };
        }
        px_present(&p);
        return;
    }
    bind_fb(0);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    set_vp(0, 0, sw, sh);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    if (ti < 0 || sw <= 0 || sh <= 0) return;
    const Target *t = &g_targets[ti];
    int pw = imin(DISP_W, t->w - x), ph = imin(DISP_H, t->h - y);
    float f = (float)sw / DISP_W < (float)sh / DISP_H ? (float)sw / DISP_W : (float)sh / DISP_H;
    int dw = (int)floorf(DISP_W * f), dh = (int)floorf(DISP_H * f);
    set_vp((sw - dw) / 2, (sh - dh) / 2, dw, dh);
    use_prog(g_present);
    glUniform4f(p_src, (float)x, (float)y, (float)(x + pw), (float)(y + ph));
    glUniform2f(p_size, (float)t->w, (float)t->h);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, t->tex);
    glBindSampler(0, rt_gpu_opt.nearest ? g_point : g_linear);
    glBindVertexArray(g_empty_vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
}

/* set by the display code (rt_hle.c) when the frame being shown was not drawn (frame skipping):
 * the window keeps the frame before */
int bifrost_present_skip;

static void present_impl(uint32_t addr, uint32_t stride, uint32_t fmt, int skip) {
    if (!g_on) return;
    g_state_epoch++;
    flush();
    if (skip) { g_st.skipped++; goto done; }
    int ti = -1, x = 0, y = 0;
    if (addr && stride) {
        int known = 0;
        for (int i = 0; i < g_ndisp && !known; i++) known = g_disp[i] == addr;
        if (!known && g_ndisp < (int)(sizeof(g_disp) / sizeof(g_disp[0]))) g_disp[g_ndisp++] = addr;
        ti = display_target(addr, stride, fmt, &x, &y);
        if (ti < 0) {
            int bpp = fmt == 3 ? 4 : 2;
            ti = new_target(addr, stride * (uint32_t)bpp, bpp, (int)fmt);
        } else if (g_targets[ti].drawn_frame != g_frame) {
            Target *tg = &g_targets[ti];
            uint64_t h = display_hash(tg);
            if (h != tg->mem_hash) {
                tg->mem_hash = h;
                upload_target(tg, 0, 0, imin(DISP_W, tg->w), imin(DISP_H, tg->h), tg->addr, tg->pitch, tg->fmt);
                tg->version++;
            }
        }
    }
    draw_to_window(ti, x, y);
    check_gl("present");
    static int sync_before = -1;
    if (sync_before < 0) sync_before = getenv("RT_GPU_SYNC") != NULL;
    if (sync_before) {
        /* RT_GPU_SYNC: the wait for the GPU to finish the frame, before the swap's own wait */
        uint64_t f0 = SDL_GetTicksNS();
        glFinish();
        rt_perf_us[RT_PERF_GPU] += (SDL_GetTicksNS() - f0) / 1000;
    }
    uint64_t t0 = SDL_GetTicksNS();
    if (!px_presenting()) SDL_GL_SwapWindow(g_win);  /* else px_present has */
    uint64_t dt = SDL_GetTicksNS() - t0;
    g_st.swap_ns += dt;
    if (dt > g_st.swap_max) g_st.swap_max = dt;
    static int sync = -1;
    if (sync < 0) sync = getenv("RT_GPU_SYNC") != NULL;
    if (sync) {
        /* RT_GPU_SYNC: wait for the GPU each frame, so --perf-csv gpu_ms shows its time */
        uint64_t f0 = SDL_GetTicksNS();
        glFinish();
        rt_perf_us[RT_PERF_GPU] += (SDL_GetTicksNS() - f0) / 1000;
    }
done:
    for (int i = 0; i < g_nsnaps; i++) g_snaps[i].busy = 0;
    follow_resolution();
    hd_take();
    ar_next_frame();
    g_frame++;
    g_st.frames++;
    evict_textures();
    evict_pool();
}

static int read_target_impl(uint32_t addr, uint32_t stride, uint32_t fmt, uint8_t *rgba) {
    if (!g_on) return 0;
    int x = 0, y = 0, ti = display_target(addr, stride, fmt, &x, &y);
    if (ti < 0) return 0;
    const Target *tg = &g_targets[ti];
    int w = imin(DISP_W, tg->w - x), h = imin(DISP_H, tg->h - y);
    grow((void **)&g_dl, &g_dlcap, (size_t)DISP_W * DISP_H, sizeof(uint32_t));
    if (!download(ti, x, y, w, h, g_dl)) return 0;
    memset(rgba, 0, (size_t)DISP_W * DISP_H * 4);
    for (int j = 0; j < h; j++) memcpy(rgba + (size_t)j * DISP_W * 4, g_dl + (size_t)j * w, (size_t)w * 4);
    return 1;
}

uint8_t *rt_gpu_read_target_full(uint32_t addr, uint32_t stride, uint32_t fmt, int *w, int *h) {
    uint8_t *out = malloc((size_t)DISP_W * DISP_H * 4);
    if (!out || !rt_gpu_read_target(addr, stride, fmt, out)) { free(out); return NULL; }
    *w = DISP_W;
    *h = DISP_H;
    return out;
}

/* --- BIFROST_GE_THREAD: the display lists and the presents run on a worker thread that owns
 * the GL context, so the game's next frame runs on the CPU while this one is drawn (as the PSP's
 * GE runs beside its CPU). The game waits at most one frame behind: each present waits until the
 * frame before it is shown. Calls that read the GPU from the game thread run on the worker. */
#include <pthread.h>
#include "bifrost_runinfo.h"
enum { JOB_LIST, JOB_PRESENT, JOB_MEMCHANGED, JOB_CALL, JOB_WROTE, JOB_SNAPSHOT, JOB_EXIT };
typedef struct { int kind, skip; uint32_t a, b, c, id; uint64_t frame; void (*fn)(void *); void *arg; } GeJob;
#define GEQ 4096u
static GeJob g_q[GEQ];
static unsigned g_qhead, g_qtail;
static unsigned long long g_pres_sub, g_pres_done, g_waits, g_wait_us;
static volatile uint32_t g_list_done;  /* the id of the last list the worker finished */
static unsigned long long g_lwaits, g_lwait_us, g_lpeeks;
static pthread_mutex_t g_qm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_qc = PTHREAD_COND_INITIALIZER, g_qd = PTHREAD_COND_INITIALIZER;
static pthread_t g_worker;
static int g_threaded = -1;
static __thread int t_worker;
extern void rt_ge_run(uint32_t list, uint32_t stall);
extern void ge_memory_changed(void);
extern void ge_cpu_wrote_now(uint32_t addr, uint32_t pitch, int w, int h, int bpp);
extern int rt_ge_skip_draw;

/* a list that takes 200 ms or more says where the time went */
static void run_list_timed(uint32_t list, uint32_t stall, uint32_t id) {
    uint64_t t0 = SDL_GetTicksNS(), l0 = g_link_ns, n0 = g_links, x0 = g_texup_ns, u0 = g_st.uploads, b0 = g_st.upload_bytes, r0 = g_st.readbacks, w0 = px_wait_count();
    rt_ge_run(list, stall);
    uint64_t ms = (SDL_GetTicksNS() - t0) / 1000000;
    if (ms >= 200)
        printf("[slow list] %u: %llu ms, of it building %llu shader programs %llu ms, uploading %llu textures (%.1f MB) %llu ms; %llu readbacks, %llu waits for the GL thread\n", id,
               (unsigned long long)ms, (unsigned long long)(g_links - n0), (unsigned long long)(g_link_ns - l0) / 1000000, (unsigned long long)(g_st.uploads - u0),
               (double)(g_st.upload_bytes - b0) / 1048576.0, (unsigned long long)(g_texup_ns - x0) / 1000000, (unsigned long long)(g_st.readbacks - r0), (unsigned long long)(px_wait_count() - w0));
}
static void shutdown_impl(void);
static void *ge_worker(void *u) {
    (void)u;
    t_worker = 1;
    SDL_GL_MakeCurrent(g_win, g_ctx);
    for (;;) {
        pthread_mutex_lock(&g_qm);
        while (g_qhead == g_qtail) pthread_cond_wait(&g_qc, &g_qm);
        GeJob j = g_q[g_qhead % GEQ];
        pthread_mutex_unlock(&g_qm);
        switch (j.kind) {
        case JOB_LIST: bifrost_tl(TL_LIST_IN, j.id); rt_ge_skip_draw = j.skip; run_list_timed(j.a, j.b, j.id); px_kick(); bifrost_vd_wait_all(); bifrost_tl(TL_LIST_OUT, j.id); __atomic_store_n(&g_list_done, j.id, __ATOMIC_RELEASE); break;
        case JOB_PRESENT: present_impl(j.a, j.b, j.c, j.skip); break;
        case JOB_MEMCHANGED: ge_memory_changed(); break;
        case JOB_CALL: j.fn(j.arg); px_kick(); break;
        case JOB_WROTE: ge_cpu_wrote_now(j.a, j.b, (int)(j.c & 0xFFFF), (int)(j.c >> 16), (int)j.id); break;
        case JOB_SNAPSHOT: rt_frames_ge_snapshot(j.frame); break;
        default: break;
        }
        pthread_mutex_lock(&g_qm);
        g_qhead++;
        if (j.kind == JOB_PRESENT) g_pres_done++;
        pthread_cond_broadcast(&g_qd);
        pthread_mutex_unlock(&g_qm);
        if (j.kind == JOB_EXIT) break;
    }
    SDL_GL_MakeCurrent(g_win, NULL);
    return NULL;
}
int bifrost_ge_threaded(void) {
    if (g_threaded < 0) {
        const char *e = getenv("BIFROST_GE_THREAD");
        g_threaded = g_on && e && atoi(e) > 0;
        if (g_threaded) {
            SDL_GL_MakeCurrent(g_win, NULL);
            { PxWindow pw = { g_present, rt_gpu_opt.nearest ? g_point : g_linear, g_point, g_linear, p_src, p_size, rt_gpu_opt.vsync ? 1 : 0 };
              const char *gt = getenv("BIFROST_GL_THREAD"); if (gt && atoi(gt) > 0 && !px_start(g_win, g_ctx, &pw)) SDL_GL_MakeCurrent(g_win, g_ctx); }
            if (pthread_create(&g_worker, NULL, ge_worker, NULL) != 0) { SDL_GL_MakeCurrent(g_win, g_ctx); g_threaded = 0; }
            else printf("[gpu] display lists run on a thread of their own\n");
        }
    }
    return g_threaded;
}
static void ge_push(GeJob j) {
    pthread_mutex_lock(&g_qm);
    while (g_qtail - g_qhead >= GEQ) pthread_cond_wait(&g_qd, &g_qm);
    g_q[g_qtail % GEQ] = j;
    g_qtail++;
    if (j.kind == JOB_PRESENT) g_pres_sub++;
    pthread_cond_signal(&g_qc);
    pthread_mutex_unlock(&g_qm);
}
/* waits until the worker has done all but `left` presents (left < 0: everything) */
static void ge_wait(long long left) {
    if (g_threaded <= 0 || t_worker) return;
    uint64_t t0 = SDL_GetTicksNS();
    pthread_mutex_lock(&g_qm);
    int waited = 0;
    if (left < 0) while (g_qhead != g_qtail) { pthread_cond_wait(&g_qd, &g_qm); waited = 1; }
    else while (g_pres_done + (unsigned long long)left < g_pres_sub) { pthread_cond_wait(&g_qd, &g_qm); waited = 1; }
    if (waited) { g_waits++; g_wait_us += (SDL_GetTicksNS() - t0) / 1000; }
    pthread_mutex_unlock(&g_qm);
}
void bifrost_ge_wait_idle(void) { ge_wait(-1); }
void bifrost_ge_submit_list(uint32_t list, uint32_t stall, int skip, uint32_t id) { ge_push((GeJob){ .kind = JOB_LIST, .a = list, .b = stall, .skip = skip, .id = id }); }
/* sceGeListSync: 0 when list `id` is done; mode 1 only asks (2: still drawing), mode 0 waits */
int bifrost_ge_list_sync(uint32_t id, uint32_t mode) {
    if (g_threaded <= 0) return 0;
    if ((int32_t)(__atomic_load_n(&g_list_done, __ATOMIC_ACQUIRE) - id) >= 0) return 0;
    if (mode == 1) { g_lpeeks++; return 2; }
    uint64_t t0 = SDL_GetTicksNS();
    pthread_mutex_lock(&g_qm);
    while ((int32_t)(g_list_done - id) < 0) pthread_cond_wait(&g_qd, &g_qm);
    pthread_mutex_unlock(&g_qm);
    g_lwaits++;
    g_lwait_us += (SDL_GetTicksNS() - t0) / 1000;
    return 0;
}
void bifrost_ge_memory_changed(void) {
    if (bifrost_ge_threaded()) ge_push((GeJob){ .kind = JOB_MEMCHANGED });
    else ge_memory_changed();
}
/* The video decoder (game thread) is about to write pixels into PSP memory: everything queued that may
 * read what is there now finishes first. With the notice below queued in order, the memory then also
 * stays as it is until the worker has taken the picture over, as the next write waits here again. */
void bifrost_ge_cpu_write_begin(void) { if (bifrost_ge_threaded()) ge_wait(-1); }
/* It wrote them. Page stamps, targets and GL calls belong to the thread that draws. */
void rt_ge_cpu_wrote(uint32_t addr, uint32_t pitch, int w, int h, int bpp) {
    if (w <= 0 || h <= 0) return;
    if (!bifrost_ge_threaded() || t_worker) { ge_cpu_wrote_now(addr, pitch, w, h, bpp); return; }
    if (w > 0xFFFF || h > 0x7FFF) { w = w > 0xFFFF ? 0xFFFF : w; h = h > 0x7FFF ? 0x7FFF : h; }
    ge_push((GeJob){ .kind = JOB_WROTE, .a = addr, .b = pitch, .c = (uint32_t)w | (uint32_t)h << 16, .id = (uint32_t)bpp });
}
void bifrost_ge_frame_end(uint64_t frame) {
    if (bifrost_ge_threaded() && !t_worker) ge_push((GeJob){ .kind = JOB_SNAPSHOT, .frame = frame });
    else rt_frames_ge_snapshot(frame);
}
void bifrost_effective_gpu(FILE *f) {
    fprintf(f, "gpu_renderer=%d\nge_thread=%d\ngl_thread=%d\npresent_thread=%d\nmultitex=%d\nhw_transform=%d\nosd=%d\n", g_on, g_threaded > 0, px_on,
            px_presenting(), g_mt, g_prog_hw && !(getenv("BIFROST_HW") && getenv("BIFROST_HW")[0] == '0'),
            px_presenting() && bifrost_osd_on);
}
static void ge_call(void (*fn)(void *), void *arg) {
    ge_push((GeJob){ .kind = JOB_CALL, .fn = fn, .arg = arg });
    ge_wait(-1);
}

void rt_gpu_present(uint32_t addr, uint32_t stride, uint32_t fmt) {
    if (!bifrost_ge_threaded() || t_worker) { present_impl(addr, stride, fmt, bifrost_present_skip); return; }
    ge_push((GeJob){ .kind = JOB_PRESENT, .a = addr, .b = stride, .c = fmt, .skip = bifrost_present_skip });
    ge_wait(1);
    bifrost_tl(TL_PRESENT_WAIT, 0);
}
typedef struct { uint32_t addr, stride, fmt; uint8_t *rgba; int ok; } ReadJob;
static void read_job(void *p) { ReadJob *r = p; r->ok = read_target_impl(r->addr, r->stride, r->fmt, r->rgba); }
int rt_gpu_read_target(uint32_t addr, uint32_t stride, uint32_t fmt, uint8_t *rgba) {
    if (g_threaded <= 0 || t_worker) return read_target_impl(addr, stride, fmt, rgba);
    ReadJob r = { addr, stride, fmt, rgba, 0 };
    ge_call(read_job, &r);
    return r.ok;
}
static void shutdown_job(void *p) { (void)p; shutdown_impl(); }
void rt_gpu_shutdown(void) {
    if (g_threaded <= 0 || t_worker) { shutdown_impl(); return; }
    ge_call(shutdown_job, NULL);
    ge_push((GeJob){ .kind = JOB_EXIT });
    pthread_join(g_worker, NULL);
    g_threaded = 0;
}

void rt_gpu_report(void) {
    bifrost_ge_wait_idle();
    bifrost_tl_write();
    px_report();
    bifrost_vd_report();
    if (!g_on) return;
    if (g_threaded > 0) printf("[gpu] game thread waited for the drawing %llu times, %.1f s in all\n", g_waits, g_wait_us / 1e6);
    if (g_threaded > 0) printf("[gpu] sceGeListSync: waited %llu times (%.1f s), %llu asked while drawing\n", g_lwaits, g_lwait_us / 1e6, g_lpeeks);
    if (bifrost_hd_found) printf("[gpu] %u textures taken from the pack\n", hd_count);
    printf("[gpu] GLES %llu frames: %llu draws (%llu merged into the one before, %llu GL draws), %llu vertices, %llu texture uploads (%.1f MB)\n",
           (unsigned long long)g_st.frames, (unsigned long long)g_st.draws, (unsigned long long)g_st.merged, (unsigned long long)g_st.gl_draws,
           (unsigned long long)g_st.verts, (unsigned long long)g_st.uploads, g_st.upload_bytes / 1048576.0);
    printf("[gpu] %llu render targets, %llu render-to-texture snapshots, %llu uploads into targets, %llu GPU copies, "
           "%llu readbacks, %llu stencil-to-alpha copies, %llu fills across formats, %llu GL errors\n",
           (unsigned long long)g_st.targets, (unsigned long long)g_st.snapshots, (unsigned long long)g_st.target_uploads,
           (unsigned long long)g_st.gpu_copies, (unsigned long long)g_st.readbacks, (unsigned long long)g_st.resolves,
           (unsigned long long)g_st.fills, (unsigned long long)g_st.gl_errors);
    printf("[gpu] swap: %.2f ms on average, %.2f ms at most\n", g_st.swap_ns / 1e6 / (double)(g_st.frames ? g_st.frames : 1),
           g_st.swap_max / 1e6);
    double fr = (double)(g_st.frames ? g_st.frames : 1);
    printf("[gpu] hardware transform: %llu draws (%llu vertices) in %llu GL draws\n", (unsigned long long)g_st.hw_draws,
           (unsigned long long)g_st.hw_verts, (unsigned long long)g_st.hw_batches);
    printf("[gpu] %llu shader programs built in %.1f s, %llu of them from the cache, %llu built while playing\n", (unsigned long long)g_links, g_link_ns / 1e9, (unsigned long long)g_links_cached, (unsigned long long)g_links_later);
    printf("[gpu] %llu specialised shader programs, %llu frames not drawn (frame skipping), %llu effect draws left out\n",
           (unsigned long long)g_st.programs, (unsigned long long)g_st.skipped, (unsigned long long)g_st.fx_skipped);
    printf("[gpu] hardware transform: %llu draws reused the parameters of the draw before\n", (unsigned long long)g_st.par_reused);
    printf("[gpu] %llu render-target textures sampled in place, %llu draws moved to a target of their own\n",
           (unsigned long long)g_st.direct, (unsigned long long)g_st.splits);
    printf("[gpu] per frame: %.2f ms in glBufferData, %.2f ms in glDrawArrays\n", g_st.upload_ns / 1e6 / (double)(g_st.frames ? g_st.frames : 1), g_st.drawcall_ns / 1e6 / (double)(g_st.frames ? g_st.frames : 1));
    printf("[gpu] per frame: %.2f ms in rt_gpu_draw, of which GL draw submits %.2f ms, snapshot copies %.2f ms, stencil resolves %.2f ms\n",
           g_st.draw_ns / 1e6 / fr, g_st.flush_ns / 1e6 / fr, g_st.copy_ns / 1e6 / fr, g_st.resolve_ns / 1e6 / fr);
    printf("[gpu] %.1f framebuffer switches per frame\n", (double)g_binds / fr);
    printf("[gpu] per frame in GL draw submits: %.2f ms binding the target, %.2f ms fixed-function state, %.2f ms uniforms, %.2f ms texture and sampler binds\n",
           g_st.seg_ns[0] / 1e6 / fr, g_st.seg_ns[1] / 1e6 / fr, g_st.seg_ns[2] / 1e6 / fr, g_st.seg_ns[3] / 1e6 / fr);
    printf("[gpu] %llu hardware draws kept the state of the draw before\n", g_st.state_cached);
    if (g_mt) printf("[gpu] %llu draws joined a batch with another texture\n", g_mt_joined);
    if (g_ar) { extern unsigned long long px_fence_waits; printf("[gpu] %llu times the mapped buffers were full, %llu waits for their fences\n", g_ar_miss, px_fence_waits); }
    printf("[gpu] hardware batches broken by:");
    for (int i = 0; i < 13; i++) if (g_why[i]) printf(" %s %llu,", k_why[i], g_why[i]);
    printf("\n");
    printf("[gpu] per frame: %.2f ms choosing and switching programs\n", g_st.seg_ns[4] / 1e6 / fr);
}

static void shutdown_impl(void) {
    if (!g_on) return;
    g_on = 0;
    for (size_t i = 0; g_tex && i < TEX_SLOTS; i++) if (g_tex[i].key) glDeleteTextures(1, &g_tex[i].tex);
    free(g_tex);
    g_tex = NULL;
    for (int i = 0; i < g_ntargets; i++) {
        glDeleteFramebuffers(1, &g_targets[i].fbo); g_bound_fbo = -1;
        glDeleteRenderbuffers(1, &g_targets[i].ds);
        glDeleteTextures(1, &g_targets[i].tex);
    }
    for (int i = 0; i < g_nsnaps; i++) glDeleteTextures(1, &g_snaps[i].tex);
    for (int i = 0; i < g_nsamps; i++) glDeleteSamplers(1, &g_samps[i].s);
    g_ntargets = g_nsnaps = g_nsamps = 0;
    SDL_GL_DestroyContext(g_ctx);
    g_ctx = NULL;
    g_win = NULL;
}
