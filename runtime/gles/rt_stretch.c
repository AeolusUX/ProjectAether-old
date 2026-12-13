/* Audio time stretch: when the game runs below full speed, its sound arrives slower than the device
 * plays it. Instead of running dry (a click and a hole each time), the sound is played slower at the
 * same pitch. The idea comes from DavPSP's use of SoundTouch; this is a small WSOLA of its own.
 *
 * The sound is played in 30 ms pieces. The tempo follows the fill of the cushion (fill / target,
 * smoothed), so it settles at the speed the game really runs at. Each piece starts where the tempo
 * says, moved by up to 8 ms to where the waveform best continues the piece before, and is cross-faded
 * into it over 8 ms. Near full speed the pieces just follow each other: the sound passes unchanged. */
#include "rt_stretch.h"

#include <math.h>
#include <string.h>

#define RING (1u << 17)    /* frames, ~3 s; the older part is the history the pieces may repeat */
#define SEQ 1323u          /* 30 ms */
#define OVL 352u           /* 8 ms */
#define SEEK 352           /* each way */
#define ST_STALL 5         /* pieces without new sound before it fades out (150 ms): a load, a pause */
#define MIN_TEMPO 0.4f
#define MAX_TEMPO 1.5f

static int16_t g_in[RING * 2];
static uint64_t g_wp;                  /* frames written; shared */
static uint32_t g_target = 5292;
/* the reader's */
static int g_playing;
static uint64_t g_start, g_last_wp;    /* the piece being played; g_wp when it was chosen */
static uint32_t g_at = SEQ;            /* frames of it already out */
static uint64_t g_prev;                /* where the piece before would have continued: faded out over OVL */
static int g_fade;                     /* 0 none, 1 cross-fade from g_prev, 2 fade in from silence */
static int g_stall, g_ending;
static float g_tempo = 1.0f;
static double g_pos;                   /* the start the tempo asks for */
static StretchStats g_s = { .tempo = 1, .min_tempo = 1 };

void stretch_init(uint32_t target_frames) { g_target = target_frames < 3000 ? 3000 : target_frames; }

void stretch_put(const int16_t *s, uint32_t n) {
    uint64_t w = g_wp;
    if (n > RING / 2) { s += (n - RING / 2) * 2; w += n - RING / 2; n = RING / 2; }
    uint32_t at = (uint32_t)w & (RING - 1), a = n < RING - at ? n : RING - at;
    memcpy(g_in + at * 2, s, a * 4);
    memcpy(g_in, s + a * 2, (n - a) * 4);
    __atomic_store_n(&g_wp, w + n, __ATOMIC_RELEASE);
}

uint32_t stretch_fill(void) {
    uint64_t w = __atomic_load_n(&g_wp, __ATOMIC_ACQUIRE), r = __atomic_load_n(&g_start, __ATOMIC_RELAXED);
    return w > r ? (uint32_t)(w - r) : 0;
}

void stretch_stats(StretchStats *s) { *s = g_s; s->tempo = g_tempo; }

static inline const int16_t *fr(uint64_t p) { return g_in + ((uint32_t)p & (RING - 1)) * 2; }
static inline float mono(uint64_t p) { const int16_t *s = fr(p); return (float)(s[0] + s[1]); }

/* how well the sound at p continues the template */
static float match(const float *t, uint64_t p, uint32_t step) {
    float c = 0, e = 1.0f;
    for (uint32_t i = 0; i < OVL; i += step) { float v = mono(p + i); c += t[i] * v; e += v * v; }
    return c / sqrtf(e);
}

/* chooses the next piece; 0 when there is nothing to play */
static int next_piece(void) {
    uint64_t w = __atomic_load_n(&g_wp, __ATOMIC_ACQUIRE);
    if (!g_playing) {
        if (w < g_target || w - g_start < g_target) return 0;
        g_pos = (double)(w - g_target);
        __atomic_store_n(&g_start, w - g_target, __ATOMIC_RELAXED);
        g_playing = 1; g_fade = 2; g_stall = 0; g_ending = 0; g_tempo = 1.0f;
        g_last_wp = w;
        return 1;
    }
    uint64_t nat = g_start + SEQ;  /* always written up to nat + OVL */
    if (g_ending) {                /* the fade-out has been played */
        g_playing = 0;
        __atomic_store_n(&g_start, w, __ATOMIC_RELAXED);
        return 0;
    }
    g_stall = w == g_last_wp ? g_stall + 1 : 0;
    g_last_wp = w;
    g_s.sequences++;
    g_prev = nat;
    if (g_stall >= ST_STALL) { g_ending = 1; g_s.gaps++; return 1; }
    float want = (float)(w - nat + SEQ) / (float)g_target;
    want = want < MIN_TEMPO ? MIN_TEMPO : want > MAX_TEMPO ? MAX_TEMPO : want;
    g_tempo += (want - g_tempo) * 0.15f;
    if (g_tempo < g_s.min_tempo) g_s.min_tempo = g_tempo;
    uint64_t hi = w - SEQ - OVL;   /* the latest start whose piece and tail are already here */
    uint64_t lo = w > RING / 2 ? w - RING / 2 : 0;
    if (w - nat > g_target * 5) {  /* far behind (the game ran ahead): jump */
        g_pos = (double)(w - g_target);
    } else {
        g_pos += SEQ * (double)g_tempo;
        if (g_tempo > 0.9f && g_tempo < 1.1f && nat <= hi) g_pos = (double)nat;
    }
    if (g_pos > (double)hi) g_pos = (double)hi;
    if (g_pos < (double)lo) g_pos = (double)lo;
    uint64_t best = (uint64_t)g_pos;
    if (best != nat) {
        uint64_t a = best > lo + SEEK ? best - SEEK : lo, b = best + SEEK < hi ? best + SEEK : hi;
        if (nat >= a && nat <= b) best = nat;  /* close enough to play straight on */
        else {
            float t[OVL], top = -1e30f;
            for (uint32_t i = 0; i < OVL; i++) t[i] = mono(nat + i);
            uint64_t c = best;
            for (uint64_t p = a; p <= b; p += 4) { float m = match(t, p, 4); if (m > top) { top = m; c = p; } }
            uint64_t f0 = c > a + 3 ? c - 3 : a, f1 = c + 3 < b ? c + 3 : b;
            top = -1e30f;
            for (uint64_t p = f0; p <= f1; p++) { float m = match(t, p, 2); if (m > top) { top = m; best = p; } }
        }
    }
    g_fade = best != nat;
    g_s.spliced += (uint64_t)g_fade;
    __atomic_store_n(&g_start, best, __ATOMIC_RELAXED);
    return 1;
}

void stretch_get(int16_t *out, uint32_t n) {
    while (n) {
        if (g_at >= SEQ || (g_ending && g_at >= OVL) || !g_playing) {
            if (!next_piece()) { memset(out, 0, n * 4); g_at = SEQ; return; }
            g_at = 0;
        }
        uint32_t end = g_ending || (g_fade && g_at < OVL) ? OVL : SEQ, k = end - g_at;
        if (k > n) k = n;
        if (g_ending || (g_fade && g_at < OVL)) {
            for (uint32_t i = 0; i < k; i++) {
                int x = (int)(g_at + i), y = (int)OVL - x;
                const int16_t *o = fr(g_prev + (uint32_t)x), *s = fr(g_start + (uint32_t)x);
                for (int ch = 0; ch < 2; ch++) {
                    int v = g_ending ? o[ch] * y : g_fade == 2 ? s[ch] * x : o[ch] * y + s[ch] * x;
                    out[i * 2 + (uint32_t)ch] = (int16_t)(v / (int)OVL);
                }
            }
        } else {
            for (uint32_t i = 0; i < k; i++) memcpy(out + i * 2, fr(g_start + g_at + i), 4);
        }
        out += k * 2; n -= k; g_at += k;
    }
}
