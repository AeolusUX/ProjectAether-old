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
static struct { PxPresent p; GLsync f; int quit; } pt_q[8];
static unsigned pt_head, pt_tail;
static pthread_mutex_t pt_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pt_c = PTHREAD_COND_INITIALIZER;
static int pt_ready;  /* 0 starting, 1 running, -1 the context did not work here */

static void pt_push(const PxPresent *p, GLsync f, int quit) {
    pthread_mutex_lock(&pt_m);
    while (pt_tail - pt_head >= 8) pthread_cond_wait(&pt_c, &pt_m);
    if (p) pt_q[pt_tail % 8].p = *p;
    pt_q[pt_tail % 8].f = f;
    pt_q[pt_tail % 8].quit = quit;
    pt_tail++;
    pthread_cond_broadcast(&pt_c);
    pthread_mutex_unlock(&pt_m);
}
/* BIFROST_OSD: "18 FPS 91%" at the lower left of the window (in the black bar, where there is one).
 * A small texture, filled again only when a number changes, and one draw a frame. */
volatile int bifrost_osd_fps = -1, bifrost_osd_speed = -1;
#define OSD_W 48
#define OSD_H 7
static void osd_draw(const PxWindow *w) {
    static int on = -1, s_fps = -2, s_speed = -2;
    static GLuint tex;
    if (on < 0) { const char *e = getenv("BIFROST_OSD"); on = e && atoi(e) > 0; }
    int fps = bifrost_osd_fps, speed = bifrost_osd_speed;
    if (!on || fps < 0) return;
    if (!tex) { glGenTextures(1, &tex); glBindTexture(GL_TEXTURE_2D, tex); glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, OSD_W, OSD_H); }
    else glBindTexture(GL_TEXTURE_2D, tex);
    if (fps != s_fps || speed != s_speed) {
        /* 3 x 5 glyphs, one octal digit a row, top row first */
        static const char ch[] = "0123456789FPS%";
        static const uint16_t gl[] = { 075557, 026227, 071747, 071717, 055711, 074717, 074757, 071111, 075757, 075717,
                                       074644, 075744, 074717, 051245 };
        char text[16];
        uint32_t px[OSD_W * OSD_H] = { 0 };
        snprintf(text, sizeof(text), "%d FPS %d%%", fps > 999 ? 999 : fps, speed > 999 ? 999 : speed);
        for (int i = 0; text[i] && i * 4 + 4 < OSD_W; i++) {
            const char *p = strchr(ch, text[i]);
            if (!p) continue;
            for (int y = 0; y < 5; y++) for (int x = 0; x < 3; x++)
                if (gl[p - ch] >> (3 * (4 - y) + 2 - x) & 1) px[(y + 1) * OSD_W + i * 4 + 1 + x] = 0xFFFFFFFFu;
        }
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, OSD_W, OSD_H, GL_RGBA, GL_UNSIGNED_BYTE, px);
        s_fps = fps; s_speed = speed;
    }
    const float src[4] = { 0, 0, OSD_W, OSD_H }, size[2] = { OSD_W, OSD_H };
    glViewport(8, 8, OSD_W * 4, OSD_H * 4);
    glUniform4fv(w->u_src, 1, src);
    glUniform2fv(w->u_size, 1, size);
    glBindSampler(0, w->osd_sampler);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindSampler(0, w->sampler);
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
        int quit = pt_q[pt_head % 8].quit;
        pt_head++;
        pthread_cond_broadcast(&pt_c);
        pthread_mutex_unlock(&pt_m);
        if (quit) break;
        bifrost_tl(TL_GL_SWAP_IN, 0);
        if (f) { glWaitSync(f, 0, GL_TIMEOUT_IGNORED); glDeleteSync(f); }
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        if (p.tex) {
            glViewport(p.vp[0], p.vp[1], p.vp[2], p.vp[3]);
            glUniform4fv(pt_w.u_src, 1, p.src);
            glUniform2fv(pt_w.u_size, 1, p.size);
            glBindTexture(GL_TEXTURE_2D, p.tex);
            glDrawArrays(GL_TRIANGLES, 0, 3);
        }
        osd_draw(&pt_w);
        /* BIFROST_WINDOW_SHOT=N: the window as shown at the Nth swap, overlay included, into window-shot-WxH.rgba (bottom row first) */
        static int shot = -1, swaps;
        if (shot < 0) { const char *e = getenv("BIFROST_WINDOW_SHOT"); shot = e ? atoi(e) : 0; }
        if (shot && ++swaps == shot) {
            int w = 0, h = 0;
            SDL_GetWindowSizeInPixels(px_win, &w, &h);
            uint8_t *d = malloc((size_t)w * h * 4);
            glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, d);
            char nm[64]; snprintf(nm, sizeof(nm), "window-shot-%dx%d.rgba", w, h);
            FILE *o = fopen(nm, "wb"); if (o) { fwrite(d, 4, (size_t)w * h, o); fclose(o); }
            free(d);
        }
        SDL_GL_SwapWindow(px_win);
        GLenum e = glGetError();
        if (e != GL_NO_ERROR) { GLenum z = GL_NO_ERROR; __atomic_compare_exchange_n(&px_err, &z, e, 0, SEQ, SEQ); }
        bifrost_tl(TL_GL_SWAP_OUT, 0);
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
    pt_push(NULL, 0, 1);
    pthread_join(pt_th, NULL);
    SDL_GL_DestroyContext(pt_ctx);
    pt_on = 0;
}
struct pxpres { PxHdr h; PxPresent p; };
static void pxr_present(void *v) {
    struct pxpres *s = v;
    GLsync f = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    glFlush();
    pt_push(&s->p, f, 0);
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
static void pxr_destroy(void *p) { pt_stop(); SDL_GL_MakeCurrent(NULL, NULL); SDL_GL_DestroyContext(*(SDL_GLContext *)p); }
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
