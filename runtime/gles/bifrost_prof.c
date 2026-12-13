/* Project Bifrost: a tiny sampling profiler for Linux ARM64 handhelds without perf.
 * With BIFROST_PROF=FILE, the process is sampled every millisecond of CPU time (SIGPROF); at
 * exit each sampled program counter is written to FILE with its count, as offsets from the
 * executable's load address, for symbolizing with nm (scripts/stage5/prof-report.py). */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <link.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <unistd.h>
#include <ucontext.h>

#define SLOTS 65536 /* power of two */
static uintptr_t g_pc[SLOTS];
static uint32_t g_count[SLOTS];
static volatile uint64_t g_samples, g_dropped;
static const char *g_path;
/* BIFROST_PROF_FRAMES=from,to: only samples from these frames */
volatile uint32_t bifrost_frame_now;
static uint32_t g_from, g_to;
#define THREADS 32
static pid_t g_tid[THREADS];
static uint32_t g_tcount[THREADS];

static uintptr_t thread_tag(void) {
    pid_t tid = (pid_t)syscall(SYS_gettid);
    for (int k = 0; k < THREADS; k++) {
        if (g_tid[k] == tid) { __atomic_add_fetch(&g_tcount[k], 1, __ATOMIC_RELAXED); return (uintptr_t)k << 56; }
        if (!g_tid[k]) {
            pid_t expected = 0;
            if (__atomic_compare_exchange_n(&g_tid[k], &expected, tid, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) || expected == tid) {
                __atomic_add_fetch(&g_tcount[k], 1, __ATOMIC_RELAXED);
                return (uintptr_t)k << 56;
            }
        }
    }
    return (uintptr_t)(THREADS - 1) << 56;
}

static void on_prof(int sig, siginfo_t *si, void *uc_) {
    (void)sig; (void)si;
    const ucontext_t *uc = uc_;
    if (g_to && (bifrost_frame_now < g_from || bifrost_frame_now >= g_to)) return;
    uintptr_t pc = (uintptr_t)uc->uc_mcontext.pc | thread_tag();
    size_t i = (size_t)((pc >> 2) * 0x9E3779B97F4A7C15ull >> 48) & (SLOTS - 1);
    for (int probe = 0; probe < 64; probe++, i = (i + 1) & (SLOTS - 1)) {
        if (g_pc[i] == pc) { __atomic_add_fetch(&g_count[i], 1, __ATOMIC_RELAXED); g_samples++; return; }
        if (!g_pc[i]) {
            uintptr_t expected = 0;
            if (__atomic_compare_exchange_n(&g_pc[i], &expected, pc, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) || expected == pc) {
                __atomic_add_fetch(&g_count[i], 1, __ATOMIC_RELAXED);
                g_samples++;
                return;
            }
        }
    }
    g_dropped++;
}

static uintptr_t g_base;
static int find_base(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size; (void)data;
    if (!g_base && (!info->dlpi_name || !info->dlpi_name[0])) g_base = info->dlpi_addr;  /* the executable */
    return 0;
}

static void dump(void) {
    struct itimerval off;
    memset(&off, 0, sizeof(off));
    setitimer(ITIMER_PROF, &off, NULL);
    dl_iterate_phdr(find_base, NULL);
    FILE *f = fopen(g_path, "w");
    if (!f) return;
    fprintf(f, "# samples %llu dropped %llu base %llx\n", (unsigned long long)g_samples, (unsigned long long)g_dropped,
            (unsigned long long)g_base);
    for (int k = 0; k < THREADS && g_tid[k]; k++) {
        char path[64], comm[32] = "?";
        snprintf(path, sizeof(path), "/proc/self/task/%d/comm", (int)g_tid[k]);
        FILE *c = fopen(path, "r");
        if (c) { if (fgets(comm, sizeof(comm), c)) comm[strcspn(comm, "\n")] = 0; fclose(c); }
        for (char *s = comm; *s; s++) if (*s == ' ') *s = '_';
        fprintf(f, "# thread %d %d %s %u\n", k, (int)g_tid[k], comm, g_tcount[k]);
    }
    Dl_info self;
    memset(&self, 0, sizeof(self));
    dladdr((void *)dump, &self);
    for (size_t i = 0; i < SLOTS; i++) {
        if (!g_pc[i]) continue;
        int k = (int)(g_pc[i] >> 56);
        uintptr_t pc = g_pc[i] & ((1ull << 56) - 1);
        Dl_info di;
        memset(&di, 0, sizeof(di));
        /* samples in shared libraries (the GL driver, libc) are named here; the executable's own
         * functions are mostly static, so prof-report.py names those with nm */
        if (dladdr((void *)pc, &di) && di.dli_fbase && di.dli_fbase != self.dli_fbase) {
            const char *lib = di.dli_fname ? strrchr(di.dli_fname, '/') : NULL;
            char off[32];
            snprintf(off, sizeof(off), "?%llx", (unsigned long long)(pc - (uintptr_t)di.dli_fbase) & ~0x3Full);
            fprintf(f, "t%d lib %s %s %u\n", k, lib ? lib + 1 : (di.dli_fname ? di.dli_fname : "?"), di.dli_sname ? di.dli_sname : off,
                    g_count[i]);
        } else {
            fprintf(f, "t%d %llx %u\n", k, (unsigned long long)(pc - g_base), g_count[i]);
        }
    }
    fclose(f);
}

__attribute__((constructor)) static void bifrost_prof_start(void) {
    g_path = getenv("BIFROST_PROF");
    if (!g_path || !g_path[0]) return;
    const char *fr = getenv("BIFROST_PROF_FRAMES");
    if (fr) sscanf(fr, "%u,%u", &g_from, &g_to);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_prof;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigaction(SIGPROF, &sa, NULL);
    /* no SIGTERM handler: SDL only adds its own, which closes the game cleanly, when there is none */
    atexit(dump);
    struct itimerval it = { { 0, 1000 }, { 0, 1000 } };
    setitimer(ITIMER_PROF, &it, NULL);
}
