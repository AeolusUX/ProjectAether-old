/* see bifrost_timeline.h */
#include "bifrost_timeline.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

typedef struct { uint64_t ns; uint32_t ev, arg; } TlEv;
#define TL_MAX (1u << 20)
static TlEv *g_tl;
static uint32_t g_ntl;
static int g_on = -1;

void bifrost_tl(int ev, uint32_t arg) {
    if (g_on < 0) { g_on = getenv("BIFROST_TIMELINE") != NULL; if (g_on) g_tl = calloc(TL_MAX, sizeof(TlEv)); if (!g_tl) g_on = 0; }
    if (!g_on) return;
    uint32_t i = __atomic_fetch_add(&g_ntl, 1, __ATOMIC_RELAXED);
    if (i >= TL_MAX) return;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    g_tl[i] = (TlEv){ (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec, (uint32_t)ev, arg };
}
void bifrost_tl_write(void) {
    if (g_on <= 0) return;
    FILE *f = fopen(getenv("BIFROST_TIMELINE"), "w");
    if (!f) return;
    uint32_t n = g_ntl < TL_MAX ? g_ntl : TL_MAX;
    for (uint32_t i = 0; i < n; i++) fprintf(f, "%llu,%u,%u\n", (unsigned long long)g_tl[i].ns, g_tl[i].ev, g_tl[i].arg);
    fclose(f);
    printf("[timeline] %u events written\n", n);
}
