#define _GNU_SOURCE
/* BIFROST_GL_THREAD: the GL calls of rt_gpu_gles.c are recorded into a ring by the thread that
 * runs the display lists, and replayed by a thread of their own that owns the GL context. The
 * driver's work (about 40% of the drawing thread on the Mali-G31) then overlaps the PSP command
 * processing. Calls that return a value, or write the caller's memory, run on the GL thread while
 * the caller waits (they are rare: object creation, readbacks). glGetError reports errors the GL
 * thread found since the last call. A swap waits until the frame before it is shown. */
#include <GLES3/gl32.h>
#include <SDL3/SDL.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bifrost_timeline.h"
#include "gl_proxy_present.h"
#include "bifrost_menu.h"
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "rt_gpu_hw.h"

typedef struct { void (*run)(void *); uint32_t len, dlen; } PxHdr;

int px_on;
static __thread int t_gl;
static int px_gl_thread(void) { return t_gl; }

#define PX_SIZE ((size_t)64 << 20)
#define SEQ __ATOMIC_SEQ_CST
static uint8_t *px_buf;
static size_t px_w, px_r;        /* bytes recorded and replayed, counted from the start */
static size_t px_curlen;
static pthread_mutex_t px_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t px_cons = PTHREAD_COND_INITIALIZER, px_prod = PTHREAD_COND_INITIALIZER;
static int px_cons_wait, px_prod_wait;
static SDL_Window *px_win;
static SDL_GLContext px_ctx;
static unsigned long long px_swaps_sub, px_swaps_done, px_waits;
static GLenum px_err;

typedef int (*PxCond)(size_t);
static int space_ok(size_t n) { return px_w + n - __atomic_load_n(&px_r, SEQ) <= PX_SIZE; }
static int done_to(size_t pos) { return __atomic_load_n(&px_r, SEQ) >= pos; }
static int swaps_ok(size_t left) { return __atomic_load_n(&px_swaps_done, SEQ) + left >= px_swaps_sub; }
static PxCond px_wait_c;  /* what the recording thread waits for, while px_prod_wait is set */
static size_t px_wait_a;
/* Both threads used to wake the other one for every call: the GL thread while the recording thread waited
 * for a swap, which no call before the swap can end, and the recording thread whenever the GL thread had
 * caught up, which made it sleep and wake once per call. BIFROST_WAKE_EVERY=1: as before. */
static int px_every = -1;
static void px_wake_consumer(void) {
    if (!__atomic_load_n(&px_cons_wait, SEQ)) return;
    pthread_mutex_lock(&px_m);
    pthread_cond_signal(&px_cons);
    pthread_mutex_unlock(&px_m);
}
static void px_wake_producer(void) {
    if (!__atomic_load_n(&px_prod_wait, SEQ)) return;
    if (!px_every && !px_wait_c(px_wait_a)) return;
    pthread_mutex_lock(&px_m);
    pthread_cond_broadcast(&px_prod);
    pthread_mutex_unlock(&px_m);
}
static void px_wait(PxCond c, size_t arg) {
    if (c(arg)) return;
    px_waits++;
    px_wake_consumer();  /* it may sleep on calls px_commit did not announce */
    pthread_mutex_lock(&px_m);
    px_wait_c = c; px_wait_a = arg;
    __atomic_store_n(&px_prod_wait, 1, SEQ);
    while (!c(arg)) pthread_cond_wait(&px_prod, &px_m);
    __atomic_store_n(&px_prod_wait, 0, SEQ);
    pthread_mutex_unlock(&px_m);
}

#ifdef PX_CHECK_PRODUCER
/* debug build: the ring has one writer, the thread that records first. Any other is reported. */
static unsigned long long px_strays;
static void px_check_producer(void) {
    static pthread_t owner;
    static int have;
    if (!__atomic_exchange_n(&have, 1, SEQ)) { owner = pthread_self(); return; }
    if (pthread_equal(owner, pthread_self())) return;
    if (__atomic_add_fetch(&px_strays, 1, SEQ) <= 5) fprintf(stderr, "[gl thread] a second thread records GL calls\n");
}
#else
#define px_check_producer() ((void)0)
#endif
void *px_alloc(size_t sz, size_t dlen, void (*run)(void *)) {
    px_check_producer();
    size_t n = (sz + dlen + 15) & ~(size_t)15;
    if (n > PX_SIZE / 2) { fprintf(stderr, "[gl thread] a call of %zu bytes does not fit\n", n); abort(); }
    size_t pos = px_w % PX_SIZE;
    if (pos + n > PX_SIZE) {
        /* the end of the ring: skip it */
        size_t pad = PX_SIZE - pos;
        px_wait(space_ok, pad + n);
        PxHdr *p = (PxHdr *)(px_buf + pos);
        p->run = NULL; p->len = (uint32_t)pad; p->dlen = 0;
        __atomic_store_n(&px_w, px_w + pad, SEQ);
        pos = 0;
    } else px_wait(space_ok, n);
    PxHdr *h = (PxHdr *)(px_buf + pos);
    h->run = run; h->len = (uint32_t)n; h->dlen = (uint32_t)dlen;
    px_curlen = n;
    return h;
}
void px_commit(void) {
    __atomic_store_n(&px_w, px_w + px_curlen, SEQ);
    /* a sleeping GL thread is woken for 32 KB of calls (some ten draws); px_kick() at the end of each list
     * and present, and px_wait, wake it for less */
    if (px_every || px_w - __atomic_load_n(&px_r, SEQ) >= 32768) px_wake_consumer();
}
void px_kick(void) { if (px_on) px_wake_consumer(); }

struct pxsync { PxHdr h; void (*fn)(void *); void *arg; };
static void pxsync_run(void *p) { struct pxsync *s = p; s->fn(s->arg); }
void px_sync(void (*fn)(void *), void *arg) {
    struct pxsync *s = px_alloc(sizeof(*s), 0, pxsync_run);
    s->fn = fn; s->arg = arg;
    px_commit();
    px_wait(done_to, px_w);
}

#include "gl_proxy_gen.inc"

static GLsync px_fences[8];      /* GL thread only */
static int px_fence_busy[8];     /* set when the fence is recorded, cleared when the GL thread has seen it done */
unsigned long long px_fence_waits;
static void fence_set(int i) { if (px_fences[i]) glDeleteSync(px_fences[i]); px_fences[i] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0); }
static int fence_poll(int i, uint64_t ns) {
    if (px_fences[i]) {
        if (glClientWaitSync(px_fences[i], ns ? GL_SYNC_FLUSH_COMMANDS_BIT : 0, ns) == GL_TIMEOUT_EXPIRED) return 0;
        glDeleteSync(px_fences[i]);
        px_fences[i] = 0;
        __atomic_store_n(&px_fence_busy[i], 0, SEQ);
    }
    return 1;
}
static void fence_wait(void *p) { while (!fence_poll(*(int *)p, 1000000000u)) {} }
/* the GL calls after this one use vertices the vertex thread is still writing: up to its job seq */
struct pxvert { PxHdr h; uint64_t seq; };
static void pxr_vertex_wait(void *p) { bifrost_vd_wait(((struct pxvert *)p)->seq, VD_GL); }
void px_vertex_wait(uint64_t seq) {
    if (!px_on || t_gl) { bifrost_vd_wait(seq, VD_LIST); return; }
    struct pxvert *s = px_alloc(sizeof(*s), 0, pxr_vertex_wait);
    s->seq = seq;
    px_commit();
}
struct pxfence { PxHdr h; int i; };
static void pxr_fence(void *p) {
    int i = ((struct pxfence *)p)->i;
    fence_set(i);
    /* the older ones, looked at here: asking from the other thread would wait for all calls recorded so far */
    for (int k = 0; k < 8; k++) if (k != i) fence_poll(k, 0);
}
void px_fence(int i) {
    __atomic_store_n(&px_fence_busy[i], 1, SEQ);
    if (!px_on || t_gl) { fence_set(i); return; }
    struct pxfence *s = px_alloc(sizeof(*s), 0, pxr_fence);
    s->i = i;
    px_commit();
}
void px_fence_wait(int i) {
    if (!__atomic_load_n(&px_fence_busy[i], SEQ)) return;
    px_fence_waits++;
    if (!px_on || t_gl) fence_wait(&i);
    else px_sync(fence_wait, &i);
}

static void pxr_geterr(void *p) {
    (void)p;
    GLenum e = glGetError();
    if (e != GL_NO_ERROR) { GLenum z = GL_NO_ERROR; __atomic_compare_exchange_n(&px_err, &z, e, 0, SEQ, SEQ); }
    while (glGetError() != GL_NO_ERROR) {}
}
GLenum px_glGetError(void) {
    if (!px_on || t_gl) return glGetError();
    px_alloc(sizeof(PxHdr), 0, pxr_geterr);
    px_commit();
    return __atomic_exchange_n(&px_err, GL_NO_ERROR, SEQ);
}

/* BIFROST_PRESENT_THREAD: the window is drawn and swapped by a thread of its own, in a context
 * that shares the textures. A swap on the Mali waits for the GPU to finish the frame (about 23 ms);
 * here the GL thread goes on with the next frame meanwhile. The GL thread's context then has no
 * surface. A frame is shown from the render target itself: the game draws the next one into its
 * other display buffer, and the caller waits for this swap before the frame after that (swaps_ok). */
static int pt_on;
static pthread_t pt_th;
static SDL_GLContext pt_ctx;
static PxWindow pt_w;
static struct { PxPresent p; GLsync f; int quit, again; } pt_q[8];  /* again: the last picture once more, for the menu */
static unsigned pt_head, pt_tail;
static pthread_mutex_t pt_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pt_c = PTHREAD_COND_INITIALIZER;
static int pt_ready;  /* 0 starting, 1 running, -1 the context did not work here */

static void pt_push(const PxPresent *p, GLsync f, int quit, int again) {
    pthread_mutex_lock(&pt_m);
    while (pt_tail - pt_head >= 8) pthread_cond_wait(&pt_c, &pt_m);
    if (p) pt_q[pt_tail % 8].p = *p;
    pt_q[pt_tail % 8].f = f;
    pt_q[pt_tail % 8].quit = quit;
    pt_q[pt_tail % 8].again = again;
    pt_tail++;
    pthread_cond_broadcast(&pt_c);
    pthread_mutex_unlock(&pt_m);
}
/* BIFROST_OSD: "20 FPS • 100%" at the upper right of the window (in the black bar, where there is one), in
 * Roboto. A small texture, filled again only when a number changes, and one draw a frame. */
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "../../port/ui/stb_truetype.h"
#pragma GCC diagnostic pop
#include "osd_font.h"
volatile int bifrost_osd_fps = -1, bifrost_osd_speed = -1;
volatile int bifrost_osd_on, bifrost_was_paused, bifrost_smooth, bifrost_full;
#define OSD_CHARS "0123456789 FPS%*"  /* *: drawn as a bullet */
enum { OSD_N = sizeof(OSD_CHARS) - 1 };
static void osd_draw(const PxWindow *w) {
    static int broken, s_fps = -2, s_speed = -2;
    static int win_w, win_h, tw, th, pad;
    static GLuint tex;
    static struct { unsigned char *bits; int w, h, x, y, adv; } g[OSD_N];
    static uint32_t *px;
    int fps = bifrost_osd_fps, speed = bifrost_osd_speed;
    if (broken || fps < 0 || !bifrost_osd_on) return;
    if (!tex) {
        stbtt_fontinfo f;
        SDL_GetWindowSizeInPixels(px_win, &win_w, &win_h);
        if (win_w <= 0 || win_h <= 0 || !stbtt_InitFont(&f, osd_font, 0)) { broken = 1; return; }
        const float size = 20.0f * (float)win_h / 480, k = stbtt_ScaleForMappingEmToPixels(&f, size);
        pad = (int)(size / 5 + 0.5f);
        int top = 0;
        for (int i = 0; i < OSD_N; i++) {
            int adv, lsb;
            const int code = OSD_CHARS[i] == '*' ? 0x2022 : OSD_CHARS[i];
            stbtt_GetCodepointHMetrics(&f, code, &adv, &lsb);
            g[i].adv = (int)((float)adv * k + 0.5f);
            g[i].bits = stbtt_GetCodepointBitmap(&f, k, k, code, &g[i].w, &g[i].h, &g[i].x, &g[i].y);
            if (-g[i].y > top) top = -g[i].y;
        }
        /* room for the widest text, and the digits' height (nothing here goes below the line but a pixel) */
        static const char widest[] = "888 FPS * 888%";
        tw = 2 * pad; th = top + 1 + 2 * pad;
        for (const char *c = widest; *c; c++) tw += g[strchr(OSD_CHARS, *c) - OSD_CHARS].adv;
        px = malloc((size_t)tw * (size_t)th * 4);
        if (!px) { broken = 1; return; }
        for (int i = 0; i < OSD_N; i++) g[i].y += pad + top;
        glGenTextures(1, &tex); glBindTexture(GL_TEXTURE_2D, tex); glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, tw, th);
    } else glBindTexture(GL_TEXTURE_2D, tex);
    if (fps != s_fps || speed != s_speed) {
        char text[16];
        int n = snprintf(text, sizeof(text), "%d FPS * %d%%", fps > 999 ? 999 : fps, speed > 999 ? 999 : speed), x = tw - pad;
        memset(px, 0, (size_t)tw * (size_t)th * 4);
        for (int i = n - 1; i >= 0; i--) {  /* from the right edge */
            const int c = (int)(strchr(OSD_CHARS, text[i]) - OSD_CHARS);
            x -= g[c].adv;
            for (int v = 0; v < g[c].h; v++) for (int u = 0; u < g[c].w; u++) {
                const int dx = x + g[c].x + u, dy = g[c].y + v;
                const uint32_t a = g[c].bits[v * g[c].w + u];
                if (a && dx >= 0 && dx < tw && dy >= 0 && dy < th) px[dy * tw + dx] |= a * 0x01010101u;
            }
        }
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, tw, th, GL_RGBA, GL_UNSIGNED_BYTE, px);
        s_fps = fps; s_speed = speed;
    }
    const float src[4] = { 0, 0, (float)tw, (float)th }, size[2] = { (float)tw, (float)th };
    glViewport(win_w - tw - pad, win_h - th - pad, tw, th);
    glUniform4fv(w->u_src, 1, src);
    glUniform2fv(w->u_size, 1, size);
    glBindSampler(0, w->osd_sampler);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindSampler(0, w->sampler);
}

/* The settings menu (bifrost_menu.h): an opaque panel in the middle of the window, drawn anew when it changes.
 * In the setup screen's font when that lies in the working directory, else in the overlay's. */
static BifrostMenu menu;  /* under pt_m */
static unsigned menu_version;
static struct { uint32_t *px; int w, h; stbtt_fontinfo f; } mp;
static void menu_fill(int x, int y, int w, int h, uint32_t c) {
    for (int v = y < 0 ? 0 : y; v < y + h && v < mp.h; v++) for (int u = x < 0 ? 0 : x; u < x + w && u < mp.w; u++) mp.px[v * mp.w + u] = c;
}
/* y: the middle of the line; align 0 left of x, 1 centred on it, 2 ending at it. Returns the width. */
static float menu_text(const char *s, float x, float y, float size, int align, uint32_t c) {
    const float k = stbtt_ScaleForMappingEmToPixels(&mp.f, size);
    float wide = 0;
    int adv, lsb;
    for (const char *p = s; *p; p++) { stbtt_GetCodepointHMetrics(&mp.f, *p, &adv, &lsb); wide += (float)adv * k; }
    x -= align == 1 ? wide / 2 : align == 2 ? wide : 0;
    const int base = (int)(y + size * 0.36f);  /* capitals are about 0.7 em high */
    for (const char *p = s; *p; p++) {
        int w, h, ox, oy;
        unsigned char *b = stbtt_GetCodepointBitmap(&mp.f, k, k, *p, &w, &h, &ox, &oy);
        for (int v = 0; b && v < h; v++) for (int u = 0; u < w; u++) {
            const int dx = (int)(x + 0.5f) + ox + u, dy = base + oy + v;
            if (dx < 0 || dx >= mp.w || dy < 0 || dy >= mp.h) continue;
            uint32_t *d = &mp.px[dy * mp.w + dx], a = b[v * w + u], o = 0xFF000000u;
            for (int i = 0; i < 24; i += 8) o |= (((c >> i & 255) * a + (*d >> i & 255) * (255 - a) + 127) / 255) << i;
            *d = o;
        }
        stbtt_FreeBitmap(b, NULL);
        stbtt_GetCodepointHMetrics(&mp.f, *p, &adv, &lsb);
        x += (float)adv * k;
    }
    return wide;
}
#define RGB(r, g, b) (0xFF000000u | (uint32_t)(b) << 16 | (uint32_t)(g) << 8 | (uint32_t)(r))
static void menu_draw(const PxWindow *w) {
    static GLuint tex;
    static unsigned drawn;
    static int win_w, win_h, broken;
    static float k;
    static BifrostMenu m;
    pthread_mutex_lock(&pt_m);
    const unsigned version = menu_version;
    if (version != drawn) m = menu;
    pthread_mutex_unlock(&pt_m);
    if (!m.open || broken) { drawn = version; return; }
    if (!tex) {
        SDL_GetWindowSizeInPixels(px_win, &win_w, &win_h);
        void *own = SDL_LoadFile("RussoOne-Regular.ttf", NULL);  /* kept: the font is read from it */
        if (!(own && stbtt_InitFont(&mp.f, own, 0)) && !stbtt_InitFont(&mp.f, osd_font, 0)) { broken = 1; return; }
        k = (float)win_w / 640 < (float)win_h / 480 ? (float)win_w / 640 : (float)win_h / 480;
        mp.w = (int)(460 * k); mp.h = (int)((float)(106 + 30 * MENU_ROWS) * k);
        mp.px = malloc((size_t)mp.w * (size_t)mp.h * 4);
        if (!mp.px || mp.w < 1) { broken = 1; return; }
        glGenTextures(1, &tex); glBindTexture(GL_TEXTURE_2D, tex); glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, mp.w, mp.h);
    } else glBindTexture(GL_TEXTURE_2D, tex);
    const int high = (int)((float)(106 + 30 * m.rows) * k), edge = k < 1 ? 1 : (int)(2 * k);
    if (version != drawn) {
        menu_fill(0, 0, mp.w, high, RGB(120, 110, 200));
        menu_fill(edge, edge, mp.w - 2 * edge, high - 2 * edge, RGB(10, 10, 24));
        menu_text(m.title, (float)mp.w / 2, 32 * k, 26 * k, 1, RGB(236, 200, 110));
        menu_text(m.battery, 20 * k, 20 * k, 13 * k, 0, RGB(170, 170, 200));
        menu_text(m.clock, (float)mp.w - 20 * k, 20 * k, 13 * k, 2, RGB(170, 170, 200));
        for (int i = 0; i < m.rows; i++) {
            const float y = (float)(76 + 30 * i) * k;
            if (i == m.sel) menu_fill((int)(14 * k), (int)(y - 13 * k), mp.w - 2 * (int)(14 * k), (int)(26 * k), RGB(62, 52, 120));
            menu_text(m.row[i].label, 28 * k, y, 19 * k, 0, RGB(235, 235, 245));
            menu_text(m.row[i].value, (float)mp.w - 28 * k, y, 19 * k, 2, i == m.sel ? RGB(236, 200, 110) : RGB(200, 200, 220));
        }
        menu_text(m.hint, (float)mp.w / 2, (float)high - 24 * k, 14 * k, 1, RGB(170, 170, 200));
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, mp.w, high, GL_RGBA, GL_UNSIGNED_BYTE, mp.px);
        drawn = version;
    }
    const float src[4] = { 0, 0, (float)mp.w, (float)high }, size[2] = { (float)mp.w, (float)mp.h };
    glViewport((win_w - mp.w) / 2, (win_h - high) / 2, mp.w, high);
    glUniform4fv(w->u_src, 1, src);
    glUniform2fv(w->u_size, 1, size);
    glBindSampler(0, w->osd_sampler);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindSampler(0, w->sampler);
}
int bifrost_menu_show(const BifrostMenu *m) {
    if (!px_on || !pt_on) return 0;
    pthread_mutex_lock(&pt_m);
    menu = *m;
    menu_version++;
    pthread_mutex_unlock(&pt_m);
    pt_push(NULL, 0, 0, 1);
    return 1;
}

/* A thread that builds shader programs in a context of its own, sharing nothing: the Mali driver takes about
 * 0.4 s for one, and the picture would stop for that long. fn leaves the program in the disk cache, *state
 * becomes 2 (built) or 3 (failed), and the caller loads it from there. */
#define PB_N 64
static SDL_GLContext pb_ctx;
static pthread_t pb_th;
static int pb_on, pb_quit;
static struct { PxBuild fn; char *vs, *fs, *path; uint64_t key; int *state; } pb_q[PB_N];
static unsigned pb_head, pb_tail;
static pthread_mutex_t pb_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pb_c = PTHREAD_COND_INITIALIZER;
static void *pb_thread(void *u) {
    (void)u;
    t_gl = 1;
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 10);  /* after the game's own threads */
    int ok = SDL_GL_MakeCurrent(NULL, pb_ctx);
    if (!ok) fprintf(stderr, "[gpu] shader thread: %s\n", SDL_GetError());
    for (;;) {
        pthread_mutex_lock(&pb_m);
        while (pb_head == pb_tail && !pb_quit) pthread_cond_wait(&pb_c, &pb_m);
        if (pb_quit) { pthread_mutex_unlock(&pb_m); break; }
        const unsigned i = pb_head % PB_N;
        pthread_mutex_unlock(&pb_m);
        int built = ok && pb_q[i].fn(pb_q[i].vs, pb_q[i].fs, pb_q[i].path, pb_q[i].key);
        int *state = pb_q[i].state;
        free(pb_q[i].vs); free(pb_q[i].fs); free(pb_q[i].path);
        __atomic_store_n(state, built ? 2 : 3, SEQ);
        pthread_mutex_lock(&pb_m);
        pb_head++;
        pthread_mutex_unlock(&pb_m);
    }
    SDL_GL_MakeCurrent(NULL, NULL);
    return NULL;
}
int px_build(PxBuild fn, const char *vs, const char *fs, const char *path, uint64_t key, int *state) {
    if (!pb_on) return 0;
    pthread_mutex_lock(&pb_m);
    int room = pb_tail - pb_head < PB_N;
    if (room) {
        const unsigned i = pb_tail % PB_N;
        pb_q[i].fn = fn; pb_q[i].vs = strdup(vs); pb_q[i].fs = strdup(fs); pb_q[i].path = strdup(path);
        pb_q[i].key = key; pb_q[i].state = state;
        *state = 1;
        pb_tail++;
        pthread_cond_signal(&pb_c);
    }
    pthread_mutex_unlock(&pb_m);
    return room;
}
/* on the GL thread, with px_ctx current on the window */
static void pb_start(void) {
    const char *e = getenv("BIFROST_SHADER_THREAD");
    if (e && !atoi(e)) return;
    pb_ctx = SDL_GL_CreateContext(px_win);
    SDL_GL_MakeCurrent(px_win, px_ctx);
    if (pb_ctx && pthread_create(&pb_th, NULL, pb_thread, NULL) == 0) {
        pb_on = 1;
        printf("[gpu] new shaders are built on a thread of their own\n");
    } else if (pb_ctx) { SDL_GL_DestroyContext(pb_ctx); pb_ctx = NULL; }
}
static void pb_stop(void) {
    if (!pb_on) return;
    pthread_mutex_lock(&pb_m);
    pb_quit = 1;
    pthread_cond_signal(&pb_c);
    pthread_mutex_unlock(&pb_m);
    pthread_join(pb_th, NULL);
    SDL_GL_DestroyContext(pb_ctx);
    pb_on = 0;
}

static void *pt_thread(void *u) {
    (void)u;
    t_gl = 1;
    int ok = SDL_GL_MakeCurrent(px_win, pt_ctx);
    GLuint vao = 0;
    if (ok) {
        SDL_GL_SetSwapInterval(pt_w.interval);
        glGenVertexArrays(1, &vao);
        glBindVertexArray(vao);
        glUseProgram(pt_w.prog);
        glActiveTexture(GL_TEXTURE0);
        glBindSampler(0, pt_w.sampler);
    } else fprintf(stderr, "[gpu] present thread: %s\n", SDL_GetError());
    pthread_mutex_lock(&pt_m);
    pt_ready = ok ? 1 : -1;
    pthread_cond_broadcast(&pt_c);
    pthread_mutex_unlock(&pt_m);
    while (ok) {
        pthread_mutex_lock(&pt_m);
        while (pt_head == pt_tail) pthread_cond_wait(&pt_c, &pt_m);
        PxPresent p = pt_q[pt_head % 8].p;
        GLsync f = pt_q[pt_head % 8].f;
        int quit = pt_q[pt_head % 8].quit, again = pt_q[pt_head % 8].again;
        pt_head++;
        pthread_cond_broadcast(&pt_c);
        pthread_mutex_unlock(&pt_m);
        if (quit) break;
        static PxPresent shown;
        if (again) p = shown; else shown = p;
        bifrost_tl(TL_GL_SWAP_IN, 0);
        if (f) { glWaitSync(f, 0, GL_TIMEOUT_IGNORED); glDeleteSync(f); }
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        if (p.tex) {
            int ww = 0, wh = 0;
            const int full = bifrost_full;
            if (full) SDL_GetWindowSizeInPixels(px_win, &ww, &wh);
            if (full && ww > 0 && wh > 0) { p.vp[0] = p.vp[1] = 0; p.vp[2] = ww; p.vp[3] = wh; }
            /* a picture larger than the screen is always blended: skipping pixels would make it flicker */
            const int smooth = bifrost_smooth || p.src[2] - p.src[0] > (float)p.vp[2] + 0.5f;
            if (smooth) {  /* half a screen pixel of blending at the edges would reach outside the picture */
                const float ex = 0.5f - 0.5f * (p.src[2] - p.src[0]) / (float)p.vp[2], ey = 0.5f - 0.5f * (p.src[3] - p.src[1]) / (float)p.vp[3];
                if (ex > 0) { p.src[0] += ex; p.src[2] -= ex; }
                if (ey > 0) { p.src[1] += ey; p.src[3] -= ey; }
            }
            glBindSampler(0, smooth ? pt_w.smooth : pt_w.sampler);
            glViewport(p.vp[0], p.vp[1], p.vp[2], p.vp[3]);
            glUniform4fv(pt_w.u_src, 1, p.src);
            glUniform2fv(pt_w.u_size, 1, p.size);
            glBindTexture(GL_TEXTURE_2D, p.tex);
            glDrawArrays(GL_TRIANGLES, 0, 3);
        }
        osd_draw(&pt_w);
        menu_draw(&pt_w);
        /* BIFROST_WINDOW_SHOT=N: the window as shown at the Nth swap, overlay included, into window-shot-WxH.rgba
         * (bottom row first); -N: the first N pictures of the settings menu, numbered */
        static int known, shot, swaps;
        if (!known) { known = 1; const char *e = getenv("BIFROST_WINDOW_SHOT"); shot = e ? atoi(e) : 0; }
        if (shot && (shot > 0 || again) && (++swaps, shot < 0 ? swaps <= -shot : swaps == shot)) {
            int w = 0, h = 0;
            SDL_GetWindowSizeInPixels(px_win, &w, &h);
            uint8_t *d = malloc((size_t)w * h * 4);
            glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, d);
            char nm[64]; if (shot < 0) snprintf(nm, sizeof(nm), "menu-shot-%02d-%dx%d.rgba", swaps, w, h); else snprintf(nm, sizeof(nm), "window-shot-%dx%d.rgba", w, h);
            FILE *o = fopen(nm, "wb"); if (o) { fwrite(d, 4, (size_t)w * h, o); fclose(o); }
            free(d);
        }
        SDL_GL_SwapWindow(px_win);
        GLenum e = glGetError();
        if (e != GL_NO_ERROR) { GLenum z = GL_NO_ERROR; __atomic_compare_exchange_n(&px_err, &z, e, 0, SEQ, SEQ); }
        bifrost_tl(TL_GL_SWAP_OUT, 0);
        if (again) continue;  /* not one of the game's */
        __atomic_add_fetch(&px_swaps_done, 1, SEQ);
        px_wake_producer();
    }
    SDL_GL_MakeCurrent(NULL, NULL);
    return NULL;
}
/* on the GL thread, with px_ctx current on the window */
static void pt_start(void) {
    SDL_GL_SetAttribute(SDL_GL_SHARE_WITH_CURRENT_CONTEXT, 1);
    pt_ctx = SDL_GL_CreateContext(px_win);
    SDL_GL_SetAttribute(SDL_GL_SHARE_WITH_CURRENT_CONTEXT, 0);
    if (!pt_ctx || !SDL_GL_MakeCurrent(NULL, px_ctx)) goto fail;
    if (pthread_create(&pt_th, NULL, pt_thread, NULL) != 0) goto fail;
    pthread_mutex_lock(&pt_m);
    while (!pt_ready) pthread_cond_wait(&pt_c, &pt_m);
    pthread_mutex_unlock(&pt_m);
    if (pt_ready < 0) { pthread_join(pt_th, NULL); goto fail; }
    pt_on = 1;
    printf("[gpu] the window is swapped on a thread of its own\n");
    return;
fail:
    fprintf(stderr, "[gpu] no present thread: %s\n", SDL_GetError());
    SDL_GL_MakeCurrent(px_win, px_ctx);
    if (pt_ctx) SDL_GL_DestroyContext(pt_ctx);
    pt_ctx = NULL;
}
static void pt_stop(void) {
    if (!pt_on) return;
    pt_push(NULL, 0, 1, 0);
    pthread_join(pt_th, NULL);
    SDL_GL_DestroyContext(pt_ctx);
    pt_on = 0;
}
/* a texture with all its levels (bs: bytes per 4x4 block, or 0 for plain RGBA), from malloc'd memory that is freed once GL has copied it */
struct pxctex { PxHdr h; GLuint tex; GLenum fmt; int w, h0, nl, bs; void *data; };
static void pxr_ctex(void *v) {
    struct pxctex *s = v;
    const uint8_t *p = s->data;
    GLint was = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &was);
    glBindTexture(GL_TEXTURE_2D, s->tex);
    glTexStorage2D(GL_TEXTURE_2D, s->nl, s->fmt, s->w, s->h0);
    for (int l = 0; l < s->nl; l++) {
        const int w = s->w >> l > 0 ? s->w >> l : 1, h = s->h0 >> l > 0 ? s->h0 >> l : 1, n = s->bs ? (w + 3) / 4 * ((h + 3) / 4) * s->bs : w * h * 4;
        if (s->bs) glCompressedTexSubImage2D(GL_TEXTURE_2D, l, 0, 0, w, h, s->fmt, n, p);
        else glTexSubImage2D(GL_TEXTURE_2D, l, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, p);
        p += n;
    }
    glBindTexture(GL_TEXTURE_2D, (GLuint)was);
    free(s->data);
}
void px_texture_compressed(GLuint tex, GLenum fmt, int w, int h, int nl, int bs, void *data) {
    if (!px_on || t_gl) { struct pxctex s = { .tex = tex, .fmt = fmt, .w = w, .h0 = h, .nl = nl, .bs = bs, .data = data }; pxr_ctex(&s); return; }
    struct pxctex *s = px_alloc(sizeof(*s), 0, pxr_ctex);
    s->tex = tex; s->fmt = fmt; s->w = w; s->h0 = h; s->nl = nl; s->bs = bs; s->data = data;
    px_commit();
}

struct pxpres { PxHdr h; PxPresent p; };
static void pxr_present(void *v) {
    struct pxpres *s = v;
    GLsync f = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    glFlush();
    pt_push(&s->p, f, 0, 0);
}
int px_presenting(void) { return px_on && pt_on; }
static void px_swap_wait(void);
void px_present(const PxPresent *p) {
    struct pxpres *s = px_alloc(sizeof(*s), 0, pxr_present);
    s->p = *p;
    px_swaps_sub++;
    px_commit();
    px_wake_consumer();
    bifrost_tl(TL_SWAP_REC, 0);
    px_swap_wait();
}

static void pxr_swap(void *p) {
    (void)p;
    bifrost_tl(TL_GL_SWAP_IN, 0);
    SDL_GL_SwapWindow(px_win);
    bifrost_tl(TL_GL_SWAP_OUT, 0);
    __atomic_add_fetch(&px_swaps_done, 1, SEQ);
}
static void px_swap_wait(void) {
    static int lag = -1;
    if (lag < 0) { const char *e = getenv("BIFROST_GL_LAG"); lag = e ? atoi(e) : 1; if (lag < 1) lag = 1; if (lag > 4) lag = 4; }
    px_wait(swaps_ok, (size_t)lag);  /* frames on their way at most (BIFROST_GL_LAG, default 1) */
    bifrost_tl(TL_SWAP_WAITED, 0);
}
bool px_SDL_GL_SwapWindow(SDL_Window *w) {
    if (!px_on || t_gl) return SDL_GL_SwapWindow(w);
    px_alloc(sizeof(PxHdr), 0, pxr_swap);
    px_swaps_sub++;
    px_commit();
    px_wake_consumer();
    bifrost_tl(TL_SWAP_REC, 0);
    px_swap_wait();
    return true;
}
bool px_SDL_GL_MakeCurrent(SDL_Window *w, SDL_GLContext c) {
    if (px_on && !t_gl) return true;  /* the GL thread keeps the context */
    return SDL_GL_MakeCurrent(w, c);
}
static void pxr_destroy(void *p) { pb_stop(); pt_stop(); SDL_GL_MakeCurrent(NULL, NULL); SDL_GL_DestroyContext(*(SDL_GLContext *)p); }
bool px_SDL_GL_DestroyContext(SDL_GLContext c) {
    if (!px_on || t_gl) return SDL_GL_DestroyContext(c);
    px_sync(pxr_destroy, &c);
    return true;
}

/* BIFROST_GL_TIMING: wall time of the GL thread by call, for px_report */
static int px_timing;
static struct { void (*run)(void *); uint64_t ns, n; } px_t[96];
static uint64_t px_idle_ns;
static void px_note(void (*run)(void *), uint64_t ns) {
    for (int i = 0; i < 96; i++) {
        if (px_t[i].run == run || !px_t[i].run) { px_t[i].run = run; px_t[i].ns += ns; px_t[i].n++; return; }
    }
}
static int px_started;
static void *px_thread(void *u) {
    (void)u;
    t_gl = 1;
    SDL_GL_MakeCurrent(px_win, px_ctx);
    pb_start();
    const char *pe = getenv("BIFROST_PRESENT_THREAD");
    if (pe && atoi(pe) > 0) pt_start();
    pthread_mutex_lock(&px_m);
    px_started = 1;
    pthread_cond_broadcast(&px_prod);
    pthread_mutex_unlock(&px_m);
    for (;;) {
        size_t r = px_r;
        if (__atomic_load_n(&px_w, SEQ) == r) {
            uint64_t i0 = px_timing ? SDL_GetTicksNS() : 0;
            pthread_mutex_lock(&px_m);
            __atomic_store_n(&px_cons_wait, 1, SEQ);
            while (__atomic_load_n(&px_w, SEQ) == px_r) pthread_cond_wait(&px_cons, &px_m);
            if (px_timing) px_idle_ns += SDL_GetTicksNS() - i0;
            __atomic_store_n(&px_cons_wait, 0, SEQ);
            pthread_mutex_unlock(&px_m);
            continue;
        }
        PxHdr *h = (PxHdr *)(px_buf + r % PX_SIZE);
        uint64_t t0 = px_timing ? SDL_GetTicksNS() : 0;
        if (h->run) h->run(h);
        if (px_timing) px_note(h->run, SDL_GetTicksNS() - t0);
        __atomic_store_n(&px_r, r + h->len, SEQ);
        px_wake_producer();
    }
    return NULL;
}

/* the caller has released the context (SDL_GL_MakeCurrent(w, NULL)) */
int px_start(SDL_Window *w, SDL_GLContext c, const PxWindow *pw) {
    pt_w = *pw;
    px_buf = malloc(PX_SIZE);
    if (!px_buf) return 0;
    px_every = getenv("BIFROST_WAKE_EVERY") != NULL;
    px_win = w;
    px_ctx = c;
    pthread_t th;
    if (pthread_create(&th, NULL, px_thread, NULL) != 0) { free(px_buf); px_buf = NULL; return 0; }
    pthread_detach(th);
    pthread_mutex_lock(&px_m);
    while (!px_started) pthread_cond_wait(&px_prod, &px_m);  /* whether there is a present thread is known from here on */
    pthread_mutex_unlock(&px_m);
    px_timing = getenv("BIFROST_GL_TIMING") != NULL;
    px_on = 1;
    printf("[gpu] GL calls run on a thread of their own\n");
    return 1;
}
unsigned long long px_wait_count(void) { return px_waits; }
#include <dlfcn.h>
/* BIFROST_GL_TIMING: where the GL thread's time went, slowest calls first */
void px_report(void) {
#ifdef PX_CHECK_PRODUCER
    printf("[gl thread] %llu GL calls recorded by a second thread\n", px_strays);
#endif
    if (!px_timing) return;
    printf("[gl thread] idle %.1f s; by call:\n", px_idle_ns / 1e9);
    for (int k = 0; k < 12; k++) {
        int best = -1;
        for (int i = 0; i < 96; i++) if (px_t[i].run && px_t[i].n && (best < 0 || px_t[i].ns > px_t[best].ns)) best = i;
        if (best < 0) break;
        Dl_info di;
        int ok = dladdr((void *)px_t[best].run, &di);
        const char *nm = ok && di.dli_sname ? di.dli_sname : "?";
        printf("  %-20s +%-10lx ", nm, ok ? (unsigned long)((char *)px_t[best].run - (char *)di.dli_fbase) : 0ul);
        printf("%8.2f s %9llu calls %7.1f us each\n", px_t[best].ns / 1e9, (unsigned long long)px_t[best].n, px_t[best].ns / 1e3 / px_t[best].n);
        px_t[best].n = 0;
    }
}
