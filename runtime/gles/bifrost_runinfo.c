#define _GNU_SOURCE
#include "bifrost_runinfo.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* --- SHA-256 (FIPS 180-4) --- */
static uint32_t ror(uint32_t v, int n) { return v >> n | v << (32 - n); }
static void sha_block(uint32_t h[8], const uint8_t *p) {
    static const uint32_t K[64] = {
        0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
        0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
        0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2 };
    uint32_t w[64], v[8];
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[i * 4] << 24 | (uint32_t)p[i * 4 + 1] << 16 | (uint32_t)p[i * 4 + 2] << 8 | p[i * 4 + 3];
    for (int i = 16; i < 64; i++)
        w[i] = w[i - 16] + w[i - 7] + (ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ w[i - 15] >> 3) + (ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ w[i - 2] >> 10);
    memcpy(v, h, 32);
    for (int i = 0; i < 64; i++) {
        uint32_t a = v[7] + (ror(v[4], 6) ^ ror(v[4], 11) ^ ror(v[4], 25)) + ((v[4] & v[5]) ^ (~v[4] & v[6])) + K[i] + w[i];
        uint32_t b = (ror(v[0], 2) ^ ror(v[0], 13) ^ ror(v[0], 22)) + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
        memmove(v + 1, v, 28);
        v[4] += a;
        v[0] = a + b;
    }
    for (int i = 0; i < 8; i++) h[i] += v[i];
}
/* out: 64 hex digits, or "unreadable" */
static void sha_file(const char *path, char out[65]) {
    uint32_t h[8] = { 0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19 };
    static uint8_t b[65536 + 128];
    uint64_t total = 0;
    size_t n;
    FILE *f = path ? fopen(path, "rb") : NULL;
    if (!f) { strcpy(out, path ? "unreadable" : "none"); return; }
    while ((n = fread(b, 1, 65536, f)) == 65536) { for (size_t i = 0; i < n; i += 64) sha_block(h, b + i); total += n; }
    int bad = ferror(f);
    fclose(f);
    if (bad) { strcpy(out, "unreadable"); return; }
    total += n;
    size_t end = (n + 9 + 63) / 64 * 64;
    memset(b + n, 0, end - n);
    b[n] = 0x80;
    for (int i = 0; i < 8; i++) b[end - 1 - i] = (uint8_t)(total * 8 >> (8 * i));
    for (size_t i = 0; i < end; i += 64) sha_block(h, b + i);
    for (int i = 0; i < 8; i++) sprintf(out + i * 8, "%08x", h[i]);
}

extern char **environ;
void bifrost_runinfo_write(const char *csv, int ended, uint64_t frames, uint64_t virtual_us, uint64_t host_us) {
    static char exe[65], input[65], args[4096], in_path[1024], started[40];
    if (!csv) return;
    if (!exe[0]) {
        FILE *c = fopen("/proc/self/cmdline", "rb");
        size_t n = c ? fread(args, 1, sizeof(args) - 1, c) : 0;
        if (c) fclose(c);
        for (size_t i = 0; i < n; i += strlen(args + i) + 1)
            if (!strcmp(args + i, "--input") && i + 8 < n) snprintf(in_path, sizeof(in_path), "%s", args + i + 8);
        for (size_t i = 0; i + 1 < n; i++) if (!args[i]) args[i] = ' ';
        time_t t = time(NULL);
        strftime(started, sizeof(started), "%Y-%m-%dT%H:%M:%S%z", localtime(&t));
        sha_file("/proc/self/exe", exe);
        sha_file(in_path[0] ? in_path : NULL, input);
    }
    char path[1100], tmp[1110];
    size_t l = strlen(csv);
    if (l > 4 && !strcmp(csv + l - 4, ".csv")) l -= 4;
    snprintf(path, sizeof(path), "%.*s-run.txt", (int)(l > 1000 ? 1000 : l), csv);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "started=%s\nexe_sha256=%s\ninput=%s\ninput_sha256=%s\nargs=%s\n[environment]\n", started, exe, in_path[0] ? in_path : "none", input, args);
    for (char **e = environ; *e; e++)
        if (!strncmp(*e, "BIFROST_", 8) || !strncmp(*e, "RT_", 3) || !strncmp(*e, "MESA_", 5)) fprintf(f, "%s\n", *e);
    fprintf(f, "[in effect]\n");
    bifrost_effective_gpu(f);
    bifrost_effective_display(f);
    bifrost_effective_audio(f);
    if (ended)
        fprintf(f, "[end]\nframes=%llu\ngame_ms=%.3f\nhost_ms=%.3f\n", (unsigned long long)frames, virtual_us / 1000.0, host_us / 1000.0);
    if (fclose(f) == 0) rename(tmp, path);
}
