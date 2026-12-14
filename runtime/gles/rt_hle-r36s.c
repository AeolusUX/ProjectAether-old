/* HLE dispatcher plus the smaller PSP modules: display, GE, controller, power, RTC, impose,
 * message dialog, modules. Audio lives in rt_audio.c, rt_sas.c and rt_atrac.c, save
 * data in rt_savedata.c.
 * Unimplemented functions return 0 and are logged the first time they are called. */
#include <stdarg.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "rt_frames.h"
#include "rt_ge.h"
#include "rt_host.h"
#include "rt_kernel.h"
#include "bifrost_timeline.h"
#include "bifrost_runinfo.h"
/* BIFROST_GE_THREAD (rt_gpu_gles.c): lists are queued for the drawing thread */
extern int bifrost_ge_threaded(void);
extern void bifrost_ge_submit_list(uint32_t list, uint32_t stall, int skip, uint32_t id);
extern int bifrost_ge_list_sync(uint32_t id, uint32_t mode);
extern void bifrost_ge_wait_idle(void);
extern void bifrost_ge_memory_changed(void);
static int g_skip_cur;  /* whether the frame being built is drawn (rt_ge_skip_draw, kept here) */

int rt_hle_verbose;
const char *volatile rt_hle_last = "";
static RtHleMode g_mode;
static uint64_t g_calls;
static uint64_t g_max_calls;

void rt_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    if (k_cur) printf("[%9.3f %-12.12s] ", (double)k_now / 1e6, k_cur->name);
    else printf("[%9.3f %-12s] ", (double)k_now / 1e6, "-");
    vprintf(fmt, ap);
    va_end(ap);
}

/* --- dispatcher ------------------------------------------------------------- */
typedef struct { uint32_t nid; int resolved; HleFn fn; const char *lib, *name; uint64_t count; } Slot;
static Slot g_slots[2048];

static const HleEntry *const g_tables[] = { rt_hle_kernel, rt_hle_io, rt_hle_misc, rt_hle_mpeg, rt_hle_audio, rt_hle_sas, rt_hle_atrac,
                                             rt_hle_savedata };

static Slot *slot_for(uint32_t nid, const char *lib, const char *name) {
    uint32_t h = (nid * 2654435761u) & 2047;
    while (g_slots[h].resolved && g_slots[h].nid != nid) h = (h + 1) & 2047;
    Slot *s = &g_slots[h];
    if (!s->resolved) {
        s->nid = nid; s->lib = lib; s->name = name; s->resolved = 1;
        for (size_t t = 0; t < sizeof(g_tables) / sizeof(g_tables[0]) && !s->fn; t++)
            for (const HleEntry *e = g_tables[t]; e->name; e++)
                if (!strcmp(e->name, name)) { s->fn = e->fn; break; }
    }
    return s;
}

void rt_hle_init(RtHleMode mode, uint32_t heap_start, uint32_t max_calls) {
    g_mode = mode;
    g_max_calls = max_calls;
    if (heap_start) k_mem_init(heap_start, 0x0A000000u);
}

void rt_hle(RtCtx *c, uint32_t nid, const char *lib, const char *name) {
    if (g_mode == RT_HLE_ABORT) rt_abort(RT_ABORT_HLE, nid, c->r[31], name);
    if (++g_calls > g_max_calls && g_max_calls) rt_abort(RT_ABORT_BUDGET, nid, (uint32_t)g_calls, "HLE call budget exhausted");
    Slot *s = slot_for(nid, lib, name);
    s->count++;
    rt_hle_last = name;
    uint32_t a0 = c->r[4], a1 = c->r[5], a2 = c->r[6], a3 = c->r[7];
    if (s->fn) {
        s->fn(c);
        if (rt_hle_verbose)
            rt_log("[hle] %s::%s(%08X, %08X, %08X, %08X) -> %08X\n", lib, name, a0, a1, a2, a3, c->r[2]);
    } else {
        c->r[2] = 0;
        c->r[3] = 0;
        if (s->count == 1 || rt_hle_verbose)
            rt_log("[hle] UNIMPLEMENTED %s::%s(%08X, %08X, %08X, %08X) -> 0%s\n", lib, name, a0, a1, a2, a3,
                   rt_hle_verbose ? "" : "  (logged once)");
    }
}

void rt_hle_report(void) {
    Slot *top[2048];
    int n = 0, unimpl = 0;
    for (int i = 0; i < 2048; i++) if (g_slots[i].resolved) top[n++] = &g_slots[i];
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && top[j]->count > top[j - 1]->count; j--) { Slot *t = top[j]; top[j] = top[j - 1]; top[j - 1] = t; }
    printf("[hle] %llu calls to %d distinct functions. Most called:\n", (unsigned long long)g_calls, n);
    for (int i = 0; i < n && i < 15; i++)
        printf("  %8llu  %s::%s%s\n", (unsigned long long)top[i]->count, top[i]->lib, top[i]->name, top[i]->fn ? "" : "  [unimplemented]");
    printf("[hle] unimplemented functions that were called:");
    for (int i = 0; i < n; i++) if (!top[i]->fn) { printf(" %s", top[i]->name); unimpl++; }
    printf("%s\n", unimpl ? "" : " none");
}

/* --- display ---------------------------------------------------------------- */
/* 59.94 Hz, or --fps N (docs/phase13-graphics.md): the vblank period, the vblank count and the
 * flip pacing follow it. Both games step their logic by elapsed time, so they keep their speed. */
static uint32_t g_vblank_us = 16683u;
void rt_display_set_hz(double hz) {
    g_vblank_us = hz >= 30 && hz <= 1000 && (hz < 59.5 || hz > 60.5) ? (uint32_t)(1e6 / hz + 0.5) : 16683u;
}
double rt_display_hz(void) { return g_vblank_us == 16683u ? 59.94 : 1e6 / g_vblank_us; }
#define VBLANK_US g_vblank_us
static uint64_t g_frames;
uint64_t bifrost_ge_completed_frames;
static uint64_t bifrost_stop_at_us;
static uint32_t g_fb_addr, g_fb_width, g_fb_format;

static void hle_DisplaySetMode(RtCtx *c) { RET(0); }
/* God of War flips faster than 60 Hz and relies on the real GE's rendering time to pace
 * itself; like PPSSPP's ForceMax60FPS compat flag (set for these games), a flip to a new
 * framebuffer that comes early delays the calling thread until the next frame slot. */
static uint64_t g_next_flip;
static int g_flip_every, g_flip_auto, g_frameskip = -1;
static uint64_t g_flip_from;  /* BIFROST_FLIP_FROM: the first frame BIFROST_FLIP_VBLANKS applies to (tests) */
static void read_settings(void) {
    const char *e = getenv("BIFROST_FLIP_VBLANKS");
    g_flip_auto = e && !strcmp(e, "auto");
    g_flip_every = g_flip_auto ? 2 : e ? atoi(e) : 1;
    if (g_flip_every < 1 || g_flip_every > 4) g_flip_every = 1;
    e = getenv("BIFROST_FLIP_FROM");
    g_flip_from = e ? strtoull(e, NULL, 10) : 0;
    e = getenv("BIFROST_FRAMESKIP");
    g_frameskip = e ? atoi(e) : 0;
    if (g_frameskip < 0) g_frameskip = 0;
}
void bifrost_effective_display(FILE *f) {
    if (g_frameskip < 0) read_settings();
    if (g_flip_auto) fprintf(f, "flip_vblanks=auto\n"); else fprintf(f, "flip_vblanks=%d\n", g_flip_every);
    fprintf(f, "flip_from=%llu\nframeskip=%d\nfast_forward=%u\n", (unsigned long long)g_flip_from, g_frameskip, rt_fast_forward);
}
static void hle_DisplaySetFrameBuf(RtCtx *c) {
    uint32_t prev = g_fb_addr;
    g_frames++;
    { extern volatile uint32_t bifrost_frame_now; bifrost_frame_now = (uint32_t)g_frames; }
    bifrost_tl(TL_FLIP, (uint32_t)g_frames);
    bifrost_ge_completed_frames = g_frames;
    {
        /* BIFROST_OSD: frames shown a second and game time against real time, over the last second (drawn by gl_proxy.c) */
        extern volatile int bifrost_osd_fps, bifrost_osd_speed;
        static uint64_t o_real, o_now, o_n;
        uint64_t real = rt_frames_host_us();
        o_n++;
        extern volatile int bifrost_was_paused;
        const int paused = bifrost_was_paused;
        if (paused) { bifrost_was_paused = 0; o_real = 0; }
        /* what a player sees as a freeze, for the log */
        static uint64_t last;
        if (last && !paused && real - last > 250000) {
            int t = 0;
            FILE *tf = fopen("/sys/class/thermal/thermal_zone0/temp", "r");
            if (tf) { if (fscanf(tf, "%d", &t) != 1) t = 0; fclose(tf); }
            printf("[slow] frame %llu took %llu ms, chip at %d C\n", (unsigned long long)g_frames, (unsigned long long)((real - last) / 1000), t / 1000);
        }
        last = real;
        if (!o_real) { o_real = real; o_now = k_now; o_n = 0; }
        else if (real - o_real >= 1000000) {
            bifrost_osd_fps = (int)((o_n * 1000000 + (real - o_real) / 2) / (real - o_real));
            bifrost_osd_speed = (int)(((k_now - o_now) * 100 + (real - o_real) / 2) / (real - o_real));
            o_real = real; o_now = k_now; o_n = 0;
        }
    }
    if (g_frames == 1) {
        const char *value = getenv("BIFROST_TRACE_WALL_MS");
        const uint64_t limit = value ? strtoull(value, NULL, 10) : 0;
        if (limit > 0 && limit <= 180000)
            bifrost_stop_at_us = rt_frames_host_us() + limit * 1000;
    }
    g_fb_addr = A0; g_fb_width = A1; g_fb_format = A2;
    if (g_frames == 1 || g_frames % 600 == 0)
        rt_log("[display] frame %llu: framebuffer %08X width %u format %u\n", (unsigned long long)g_frames, A0, A1, A2);
    /* BIFROST_FRAMESKIP=N: draw one frame in N+1 (as PPSSPP's frame skipping); the game runs
     * every frame. The frame shown now was drawn under the flag as it was before. */
    if (g_frameskip < 0) read_settings();
    const int fskip = g_frameskip;
    extern int bifrost_present_skip;
    bifrost_present_skip = g_skip_cur && fskip;
    g_skip_cur = g_frames + 1 < rt_fast_forward ||
                      (fskip && g_frames > 300 && (g_frames + 1) % (uint64_t)(fskip + 1) != 0);  /* the next frame's drawing */
    if (!bifrost_ge_threaded()) rt_ge_skip_draw = g_skip_cur;
    if (rt_fast_forward && g_frames + 1 == rt_fast_forward) rt_log("[display] fast-forward over: drawing from frame %u\n", rt_fast_forward);
    rt_frames_present(g_frames, k_now, A0, A1, A2);
    int closed = rt_host_present(g_frames, A0, A1, A2);
    bifrost_ge_frame_end(g_frames);  /* its drawing counters, for rt_frames_present's row */
    rt_frames_after_present(g_frames, A0, A1, A2);
    bifrost_ge_memory_changed();  /* the CPU may change textures before the next frame */
    {
        /* BIFROST_TEST_SAVE_AT=N: at frame N put the game's own "save game" request in its job slot, as a
         * save point does (its first save point is far into the level). For testing saves only. */
        static int64_t at = -1;
        if (at < 0) { const char *e = getenv("BIFROST_TEST_SAVE_AT"); at = e ? atoll(e) : 0; }
        if (at > 0 && g_frames == (uint64_t)at) {
            rt_log("[savedata] test: the game's save request is queued at frame %llu\n", (unsigned long long)g_frames);
            rt_w32(0x08B324FCu, 0x0898F918u);
        }
    }
    if (closed) k_stop(RT_ABORT_HLE, 0, (uint32_t)g_frames, "window closed");
    else if (bifrost_stop_at_us && rt_frames_host_us() >= bifrost_stop_at_us)
        k_stop(RT_ABORT_BUDGET, 0, (uint32_t)g_frames, "Aether trace wall limit reached");
    if (rt_max_frames && g_frames >= rt_max_frames) k_stop(RT_ABORT_BUDGET, 0, (uint32_t)g_frames, "frame limit reached");
    if (A0 && prev && A0 != prev) {
        uint64_t now = k_now, wait = g_next_flip > now ? g_next_flip - now : 0;
        /* BIFROST_FLIP_VBLANKS=2: one frame each two vblanks (30 fps). The game steps by elapsed time,
         * so it keeps its speed and draws half the frames. */
        uint64_t nv = g_frames >= g_flip_from ? (uint64_t)g_flip_every : 1;
        if (g_flip_auto && g_frames >= g_flip_from) {
            /* auto: 30 fps, and a frame the host was late with covers 3 or 4 vblanks, as on the PSP when
             * its GE was late: the game keeps its speed and loses frames instead. A long stall (a level
             * load) is not caught up. */
            /* How late this flip is against its own slot (g_next_flip, up to which the game waits below). The
             * count before took the time up to the slot for lateness too, so frames ready after 40 ms settled at
             * 4 vblanks (15 fps) and slept the rest. BIFROST_OLD_DEBT=1: as before. */
            extern int64_t bifrost_host_late_us(uint64_t now_virt);
            static int old = -1;
            if (old < 0) old = getenv("BIFROST_OLD_DEBT") != NULL;
            static uint64_t l_real, l_now;
            static int64_t debt;
            if (old) {
                uint64_t real = rt_frames_host_us();
                if (l_real) debt += (int64_t)(real - l_real) - (int64_t)(now - l_now);
                l_real = real; l_now = now;
            } else debt = bifrost_host_late_us(now) - (int64_t)wait;
            const int64_t slack = -debt;  /* how early the frame was ready for its slot */
            if (debt < 0) debt = 0;
            if (debt > 3 * (int64_t)VBLANK_US) debt = 3 * (int64_t)VBLANK_US;
            /* A movie plays at a steady 30 fps: a longer frame would have to decode two or three of its
             * pictures, come late for that, and so cause the next longer one. */
            extern uint64_t bifrost_movie_pictures;
            static uint64_t m_seen, m_now;
            if (bifrost_movie_pictures != m_seen) { m_seen = bifrost_movie_pictures; m_now = now; }
            const int movie = m_seen && now - m_now < 200000;
            if (movie) debt = 0;
            if (old) nv = 2 + (debt >= (int64_t)VBLANK_US) + (debt >= 2 * (int64_t)VBLANK_US);
            else nv = 2 + (debt >= (int64_t)VBLANK_US / 2) + (debt >= (int64_t)VBLANK_US * 3 / 2);
            /* Scenes too heavy for 30 fps settle at a steady 20 (what the game itself keeps on a PSP in its big
             * fights) instead of mixing frames of 33, 50 and 67 ms: with 4 of the last 12 frames late every
             * frame gets 3 vblanks, until they have been ready in time for 30 fps for a while. When 30 fps
             * then fails again soon, the next try comes later. Within 6 s of a movie 8 such frames are enough:
             * the camera move after the intro has a second of heavy blur, and stayed at 20 fps for as long
             * again. (In fights that made the pace less steady.) BIFROST_PACE_MIX=1: the mix. */
            static int mix = -1, steady, run, need = 24, since = 1000;
            static uint32_t lates;
            if (mix < 0) mix = old || getenv("BIFROST_PACE_MIX") != NULL;
            if (mix || movie) { steady = 0; lates = 0; }
            else if (!steady) {
                lates = lates << 1 | (nv > 2);
                since++;
                if (__builtin_popcount(lates & 0xFFF) >= 4) {
                    steady = 1;
                    run = 0;
                    need = since < 90 ? (need < 384 ? need * 2 : 384) : 24;
                }
            } else {
                if (slack >= (int64_t)VBLANK_US + 2000) run++;
                else run = run > 4 ? run - 4 : 0;
                if (run >= (need == 24 && m_seen && now - m_now < 6000000 ? 8 : need)) { steady = 0; lates = 0; since = 0; }
            }
            if (steady && nv < 3) nv = 3;
        }
        g_next_flip = (g_next_flip > now ? g_next_flip : now) + nv * VBLANK_US - 10;
        if (wait > 1000) k_wait(WT_VBLANK, 0, wait);
    }
    RET(0);
}
static void hle_DisplayWaitVblankStart(RtCtx *c) {
    uint64_t next = (k_now / VBLANK_US + 1) * VBLANK_US;
    k_wait(WT_VBLANK, 0, next - k_now);
    RET(0);
}
static void hle_DisplayGetVcount(RtCtx *c) { RET((uint32_t)(k_now / VBLANK_US)); }
static void hle_DisplayGetFramePerSec(RtCtx *c) { c->fpr[0].f = VBLANK_US == 16683u ? 59.9400599f : 1e6f / (float)VBLANK_US; RET(0); }

/* --- GE (graphics engine): lists are accepted and counted, nothing is drawn yet -- */
static uint32_t g_ge_lists;
static unsigned long long g_list_syncs;
static void hle_GeEdramGetAddr(RtCtx *c) { RET(0x04000000u); }
static void hle_GeEdramGetSize(RtCtx *c) { RET(0x00200000u); }
static void hle_GeEdramSetAddrTranslation(RtCtx *c) { RET(0x400u); }
static void hle_GeListEnQueue(RtCtx *c) {
    g_ge_lists++;
    bifrost_tl(TL_ENQUEUE, g_ge_lists);
    if (bifrost_ge_threaded()) bifrost_ge_submit_list(A0, A1, g_skip_cur, g_ge_lists);
    else rt_ge_run(A0, A1);
    if (g_ge_lists <= 3 || (g_ge_lists & (g_ge_lists - 1)) == 0)
        rt_log("[ge] display list #%u enqueued: list %08X stall %08X cb %d\n", g_ge_lists, A0, A1, (int)A2);
    RET(g_ge_lists);
}
static void hle_GeListSync(RtCtx *c) {
    g_list_syncs++;
    static int nosync = -1;
    if (nosync < 0) nosync = getenv("BIFROST_GE_NOSYNC") != NULL;
    if (nosync) { RET(0); return; }
    bifrost_tl(TL_SYNC_IN, A0);
    uint32_t st = (uint32_t)bifrost_ge_list_sync(A0, A1);
    bifrost_tl(TL_SYNC_OUT, A0);
    RET(st);
}  /* PSP_GE_LIST_COMPLETED */

/* --- controller --------------------------------------------------------------- */
/* SceCtrlData: TimeStamp, Buttons, Lx, Ly, 6 reserved bytes. Every entry gets the current
 * state (keyboard/gamepad in the window, or the --input script by displayed frame). */
static void hle_CtrlPeekBufferPositive(RtCtx *c) {
    uint32_t n = A1 ? A1 : 1;
    uint8_t lx, ly;
    uint32_t buttons = rt_host_buttons(g_frames, k_now, &lx, &ly);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t p = A0 + i * 16;
        rt_w32(p, (uint32_t)k_now);
        rt_w32(p + 4, buttons);
        rt_w8(p + 8, lx); rt_w8(p + 9, ly);
        memset(rt_ptr(p + 10), 0, 6);
    }
    RET(n);
}

/* --- power / volatile memory ----------------------------------------------------- */
static void hle_VolatileMemLock(RtCtx *c) {
    if (A1) rt_w32(A1, 0x08400000u);
    if (A2) rt_w32(A2, 0x00400000u);
    RET(0);
}

/* --- RTC / impose ------------------------------------------------------------- */
/* The guest's wall clock moves with virtual time from a fixed start, so a replay of an
 * input recording sees the same dates as the session it was recorded in. */
static int64_t g_epoch = -1;
void rt_wall_set_epoch(int64_t seconds) { g_epoch = seconds; }
int64_t rt_wall_epoch(void) {
    if (g_epoch < 0) g_epoch = (int64_t)time(NULL);
    return g_epoch;
}
uint64_t rt_wall_time_us(void) { return (uint64_t)rt_wall_epoch() * 1000000u + k_now; }

static void hle_RtcGetCurrentClockLocalTime(RtCtx *c) {
    uint64_t us = rt_wall_time_us();
    time_t now = (time_t)(us / 1000000u);
    struct tm *tm = localtime(&now);
    uint16_t v[6] = { (uint16_t)(tm->tm_year + 1900), (uint16_t)(tm->tm_mon + 1), (uint16_t)tm->tm_mday,
                      (uint16_t)tm->tm_hour, (uint16_t)tm->tm_min, (uint16_t)tm->tm_sec };
    memcpy(rt_ptr(A0), v, sizeof(v));
    rt_w32(A0 + 12, (uint32_t)(us % 1000000u));
    RET(0);
}
int rt_language = 1, rt_confirm_cross = 1;
static void hle_ImposeGetLanguageMode(RtCtx *c) {
    if (A0) rt_w32(A0, (uint32_t)rt_language);  /* English unless --language */
    if (A1) rt_w32(A1, (uint32_t)rt_confirm_cross);  /* 1: cross confirms; 0: circle (Japan; --confirm circle) */
    RET(0);
}

/* --- message dialog: completes at once with OK (save data: rt_savedata.c) ----------- */
static int g_msg_status;
static int dialog_status(int *st) {
    int s = *st;
    if (s == 1) *st = 2;
    else if (s == 4) *st = 0;
    return s;
}
static void hle_MsgDialogInitStart(RtCtx *c) { g_msg_status = 1; rt_log("[utility] message dialog\n"); RET(0); }
static void hle_MsgDialogGetStatus(RtCtx *c) { RET(dialog_status(&g_msg_status)); }
static void hle_MsgDialogUpdate(RtCtx *c) { if (g_msg_status == 2) g_msg_status = 3; RET(0); }
static void hle_MsgDialogShutdownStart(RtCtx *c) { g_msg_status = 4; RET(0); }
/* --- modules / process ------------------------------------------------------------ */
static void hle_LoadModule(RtCtx *c) {
    rt_log("[module] load \"%s\" (system module: emulated by HLE)\n", A0 ? (const char *)rt_ptr(A0) : "");
    RET(k_obj_new(OBJ_MODULE, NULL));
}
/* sceUtilityLoadModule (Ghost of Sparta loads its codecs this way, Chains of Olympus loads PRX
 * files): the modules themselves are HLE, so a load does what PPSSPP's sceUtility books for it:
 * the module's memory in the user partition, its dependencies, an error for a second load, and
 * 25 ms of load time (0.13 ms for 0x3FF). */
typedef struct { uint16_t id; uint32_t size; uint16_t deps[6]; const char *name; } UtilModule;
static const UtilModule g_util_mods[] = {
    {0x100, 0x14000, {0}, "net_common"}, {0x101, 0x20000, {0}, "net_adhoc"}, {0x102, 0x58000, {0}, "net_inet"},
    {0x103, 0x06000, {0}, "net_parse_uri"}, {0x104, 0x02000, {0}, "net_parse_http"},
    {0x105, 0x28000, {0x102, 0x103, 0x104}, "net_http"}, {0x106, 0x44000, {0x102}, "net_ssl"},
    {0x107, 0x10000, {0}, "unk_0x107"}, {0x108, 0x08000, {0x100, 0x102, 0x103, 0x104, 0x105}, "usb_pspcm"},
    {0x200, 0, {0}, "usb_mic"}, {0x201, 0, {0}, "usb_cam"}, {0x202, 0, {0}, "usb_gps"}, {0x203, 0, {0}, "usb_unk_0x203"},
    {0x2FF, 0, {0}, "unk_0x2ff"}, {0x300, 0, {0}, "av_avcodec"}, {0x301, 0, {0}, "av_sascore"},
    {0x302, 0x08000, {0x300}, "av_atrac3plus"}, {0x303, 0x0C000, {0x300}, "av_mpegbase"}, {0x304, 0x04000, {0}, "av_mp3"},
    {0x305, 0x0A300, {0}, "av_vaudio"}, {0x306, 0x04000, {0}, "av_aac"}, {0x307, 0, {0}, "av_g729"},
    {0x308, 0x3C000, {0x300}, "av_mp4"}, {0x3FE, 0, {0}, "me_stuff"}, {0x3FF, 0, {0}, "me_core"},
    {0x400, 0x0C000, {0}, "np_common"}, {0x401, 0x18000, {0}, "np_service"}, {0x402, 0x48000, {0}, "np_matching2"},
    {0x403, 0x0E000, {0}, "np_unk_0x403"}, {0x500, 0, {0}, "np_drm"}, {0x600, 0, {0}, "irda"}, {0x601, 0, {0}, "unk_0x601"},
};
#define N_UTIL_MODS (sizeof(g_util_mods) / sizeof(g_util_mods[0]))
static int g_util_loaded[N_UTIL_MODS];
static uint32_t g_util_addr[N_UTIL_MODS];

static int util_module(uint32_t id) {
    for (int i = 0; i < (int)N_UTIL_MODS; i++) if (g_util_mods[i].id == id) return i;
    return -1;
}
static void hle_UtilityLoadModule(RtCtx *c) {
    int m = util_module(A0);
    if (m < 0) RET(0x80111101u);                     /* SCE_ERROR_MODULE_BAD_ID */
    if (g_util_loaded[m]) RET(0x80111102u);          /* SCE_ERROR_MODULE_ALREADY_LOADED */
    for (int d = 0; d < 6 && g_util_mods[m].deps[d]; d++) {
        int dm = util_module(g_util_mods[m].deps[d]);
        if (dm < 0 || !g_util_loaded[dm]) RET(0x8002013Cu);  /* SCE_KERNEL_ERROR_LIBRARY_NOTFOUND */
    }
    g_util_loaded[m] = 1;
    g_util_addr[m] = g_util_mods[m].size ? k_alloc(g_util_mods[m].size, 0, 0x100) : 0;
    rt_log("[module] utility module 0x%03X %s: emulated by HLE, %X bytes at %08X\n", A0, g_util_mods[m].name,
           g_util_mods[m].size, g_util_addr[m]);
    k_wait(WT_DELAY, 0, A0 == 0x3FF ? 130 : 25000);
    RET(0);
}
static void hle_UtilityUnloadModule(RtCtx *c) {
    int m = util_module(A0);
    if (m < 0) RET(0x80111101u);
    if (!g_util_loaded[m]) RET(0x80111103u);         /* SCE_ERROR_MODULE_NOT_LOADED */
    if (g_util_addr[m]) k_free(g_util_addr[m]);
    g_util_loaded[m] = 0;
    g_util_addr[m] = 0;
    k_wait(WT_DELAY, 0, A0 == 0x3FF ? 110 : 400);
    RET(0);
}

static void hle_GetModuleId(RtCtx *c) { RET(1); }
static void hle_ExitGame(RtCtx *c) { k_stop(RT_ABORT_HLE, 0, 0, "game called sceKernelExitGame"); }
static void hle_StopUnloadSelf(RtCtx *c) { k_stop(RT_ABORT_HLE, 0, 0, "module unloaded itself"); }
static void hle_Zero(RtCtx *c) { RET(0); }
static void hle_Stdin(RtCtx *c) { RET(3); }
static void hle_Stdout(RtCtx *c) { RET(1); }
static void hle_Stderr(RtCtx *c) { RET(2); }

const HleEntry rt_hle_misc[] = {
    {"sceDisplaySetMode", hle_DisplaySetMode}, {"sceDisplaySetFrameBuf", hle_DisplaySetFrameBuf},
    {"sceDisplayWaitVblankStart", hle_DisplayWaitVblankStart}, {"sceDisplayWaitVblankStartCB", hle_DisplayWaitVblankStart},
    {"sceDisplayGetVcount", hle_DisplayGetVcount}, {"sceDisplayGetFramePerSec", hle_DisplayGetFramePerSec},
    {"sceGeEdramGetAddr", hle_GeEdramGetAddr}, {"sceGeEdramGetSize", hle_GeEdramGetSize},
    {"sceGeEdramSetAddrTranslation", hle_GeEdramSetAddrTranslation}, {"sceGeListEnQueue", hle_GeListEnQueue},
    {"sceGeListSync", hle_GeListSync}, {"sceGeContinue", hle_Zero},
    {"sceCtrlSetSamplingCycle", hle_Zero}, {"sceCtrlSetSamplingMode", hle_Zero},
    {"sceCtrlSetIdleCancelThreshold", hle_Zero}, {"sceCtrlPeekBufferPositive", hle_CtrlPeekBufferPositive},
    {"scePowerSetClockFrequency350", hle_Zero}, {"scePower_469989ad", hle_Zero},
    {"scePowerRegisterCallback", hle_Zero}, {"scePowerUnregisterCallback", hle_Zero},
    {"sceKernelPowerLock", hle_Zero}, {"sceKernelPowerUnlock", hle_Zero}, {"sceKernelPowerTick", hle_Zero},
    {"sceKernelVolatileMemLock", hle_VolatileMemLock}, {"sceKernelVolatileMemUnlock", hle_Zero},
    {"sceRtcGetCurrentClockLocalTime", hle_RtcGetCurrentClockLocalTime},
    {"sceImposeGetLanguageMode", hle_ImposeGetLanguageMode}, {"sceImposeSetLanguageMode", hle_Zero},
    {"sceUtilityMsgDialogInitStart", hle_MsgDialogInitStart}, {"sceUtilityMsgDialogGetStatus", hle_MsgDialogGetStatus},
    {"sceUtilityMsgDialogUpdate", hle_MsgDialogUpdate}, {"sceUtilityMsgDialogShutdownStart", hle_MsgDialogShutdownStart},
    {"sceUtilityLoadModule", hle_UtilityLoadModule}, {"sceUtilityUnloadModule", hle_UtilityUnloadModule},
    {"sceKernelLoadModule", hle_LoadModule}, {"sceKernelStartModule", hle_Zero}, {"sceKernelStopModule", hle_Zero},
    {"sceKernelUnloadModule", hle_Zero}, {"sceKernelGetModuleId", hle_GetModuleId},
    {"sceKernelGetModuleIdByAddress", hle_GetModuleId}, {"sceKernelStopUnloadSelfModuleWithStatus", hle_StopUnloadSelf},
    {"sceKernelRegisterExitCallback", hle_Zero}, {"sceKernelExitGame", hle_ExitGame}, {"sceKernelLoadExec", hle_ExitGame},
    {"sceKernelStdin", hle_Stdin}, {"sceKernelStdout", hle_Stdout}, {"sceKernelStderr", hle_Stderr},
    {NULL, NULL},
};
