/* The first launch's screen: setup-ui STATUS_FILE SETUP_PID. Shows the percentage and text of setup.sh.
 * Exit 0: setup finished; 1: it failed (after a button press); 2: the player stopped it (Select + Start). */
#include <SDL3/SDL.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "stb_truetype.h"

static SDL_Renderer *g_r;
static float g_w, g_h;

/* Text in the TrueType font next to this program; without it, in SDL's built-in one. A size's letters are
 * drawn into one texture the first time it is used. */
static unsigned char *g_ttf;
static stbtt_fontinfo g_info;
typedef struct { int px, ascent; SDL_Texture *tex; stbtt_packedchar ch[95]; } Size;
#define SHEET 512
static Size *size_of(int px) {
    static Size sizes[8];
    static int n;
    for (int i = 0; i < n; i++) if (sizes[i].px == px) return sizes[i].tex ? &sizes[i] : NULL;
    if (!g_ttf || n == 8) return NULL;
    Size *z = &sizes[n++];
    z->px = px;
    unsigned char *a = calloc(1, SHEET * SHEET);
    SDL_Surface *pic = SDL_CreateSurface(SHEET, SHEET, SDL_PIXELFORMAT_RGBA32);
    stbtt_pack_context pc;
    if (a && pic && stbtt_PackBegin(&pc, a, SHEET, SHEET, 0, 1, NULL)) {
        int ok = stbtt_PackFontRange(&pc, g_ttf, 0, STBTT_POINT_SIZE(px), 32, 95, z->ch), up, down, gap;
        stbtt_PackEnd(&pc);
        stbtt_GetFontVMetrics(&g_info, &up, &down, &gap);
        z->ascent = (int)((float)up * stbtt_ScaleForMappingEmToPixels(&g_info, (float)px) + 0.5f);
        for (int y = 0; y < SHEET; y++)
            for (int x = 0; x < SHEET; x++) {
                Uint8 *p = (Uint8 *)pic->pixels + y * pic->pitch + x * 4;
                p[0] = p[1] = p[2] = 255; p[3] = a[y * SHEET + x];
            }
        if (ok) z->tex = SDL_CreateTextureFromSurface(g_r, pic);
        if (z->tex) SDL_SetTextureBlendMode(z->tex, SDL_BLENDMODE_BLEND);
    }
    SDL_DestroySurface(pic); free(a);
    return z->tex ? z : NULL;
}
static int letter(char c) { return c >= 32 && c < 127 ? c - 32 : '?' - 32; }
static float width(int px, const char *s, int n) {
    Size *z = size_of(px);
    float w = 0;
    if (!z) return (float)(n * px) * 8 / 11;
    for (int i = 0; i < n; i++) w += z->ch[letter(s[i])].xadvance;
    return w;
}
/* a centred line, y its top; px the size on a 480 pixel high screen */
static int pixels(float px) { float u = SDL_min(g_w / 640, g_h / 480); return SDL_max(8, (int)(px * u + 0.5f)); }
static void text(float y, float size, Uint8 r, Uint8 g, Uint8 b, const char *s) {
    int px = pixels(size), n = (int)strlen(s);
    while (px > 8 && width(px, s, n) > g_w - 8) px--;
    Size *z = size_of(px);
    if (!z) {
        float scale = (float)px / 11;
        SDL_SetRenderScale(g_r, scale, scale);
        SDL_SetRenderDrawColor(g_r, r, g, b, 255);
        SDL_RenderDebugText(g_r, (g_w / scale - 8.0f * (float)n) / 2, (y + (float)px / 4) / scale, s);
        SDL_SetRenderScale(g_r, 1, 1);
        return;
    }
    SDL_SetTextureColorMod(z->tex, r, g, b);
    float x = (float)(int)((g_w - width(px, s, n)) / 2), base = (float)((int)y + z->ascent);
    for (int i = 0; i < n; i++) {
        stbtt_aligned_quad q;
        stbtt_GetPackedQuad(z->ch, SHEET, SHEET, letter(s[i]), &x, &base, &q, 1);
        SDL_FRect from = { q.s0 * SHEET, q.t0 * SHEET, (q.s1 - q.s0) * SHEET, (q.t1 - q.t0) * SHEET }, to = { q.x0, q.y0, q.x1 - q.x0, q.y1 - q.y0 };
        SDL_RenderTexture(g_r, z->tex, &from, &to);
    }
}
/* words wrapped to the screen's width */
static float wrapped(float y, float size, Uint8 r, Uint8 g, Uint8 b, const char *s) {
    int px = pixels(size);
    char line[256];
    while (*s) {
        int n = 0, fit = 0;
        while (s[n] && n < 255) {
            do n++; while (s[n] && s[n] != ' ' && n < 255);
            if (fit && width(px, s, n) > g_w - 40) break;
            fit = n;
        }
        memcpy(line, s, (size_t)fit); line[fit] = 0;
        text(y, size, r, g, b, line);
        y += 1.4f * (float)px; s += fit; while (*s == ' ') s++;
    }
    return y;
}

int main(int argc, char **argv) {
    if (argc < 3) return 1;
    int pid = atoi(argv[2]), held_sel = 0, held_start = 0, failed = 0, pct = 0;
    float shown = 0;
    char msg[256] = "Starting";
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) { fprintf(stderr, "setup-ui: %s\n", SDL_GetError()); return 3; }
    SDL_Window *win = SDL_CreateWindow("Project Aether", 640, 480, SDL_WINDOW_FULLSCREEN);
    if (!win || !(g_r = SDL_CreateRenderer(win, NULL))) { fprintf(stderr, "setup-ui: %s\n", SDL_GetError()); return 3; }
    SDL_HideCursor();
    /* the logo lies next to this program; without it the title is text */
    SDL_Texture *logo = NULL;
    const char *dir = SDL_GetBasePath();
    char path[1024];
    snprintf(path, sizeof path, "%slogo.png", dir ? dir : "");
    SDL_Surface *pic = SDL_LoadPNG(path);
    if (pic) { logo = SDL_CreateTextureFromSurface(g_r, pic); SDL_DestroySurface(pic); }
    if (!logo) fprintf(stderr, "setup-ui: no logo: %s\n", SDL_GetError());
    snprintf(path, sizeof path, "%sRussoOne-Regular.ttf", dir ? dir : "");
    g_ttf = SDL_LoadFile(path, NULL);
    if (g_ttf && !stbtt_InitFont(&g_info, g_ttf, 0)) { SDL_free(g_ttf); g_ttf = NULL; }
    if (!g_ttf) fprintf(stderr, "setup-ui: no font: %s\n", SDL_GetError());
    Uint64 t0 = SDL_GetTicks(), next = 0;
    for (;;) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_EVENT_GAMEPAD_ADDED) SDL_OpenGamepad(e.gdevice.which);
            if (e.type == SDL_EVENT_QUIT) return 2;
            if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || e.type == SDL_EVENT_GAMEPAD_BUTTON_UP) {
                int down = e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
                if (e.gbutton.button == SDL_GAMEPAD_BUTTON_BACK) held_sel = down;
                if (e.gbutton.button == SDL_GAMEPAD_BUTTON_START) held_start = down;
                if (failed && down) return 1;
                if (held_sel && held_start) return 2;
            }
        }
        if (SDL_GetTicks() >= next) {
            next = SDL_GetTicks() + 500;
            FILE *f = fopen(argv[1], "r");
            char l[300];
            if (f && fgets(l, sizeof l, f)) {
                char *t = strchr(l, '\t');
                if (t) {
                    *t++ = 0; t[strcspn(t, "\n")] = 0;
                    if (!strcmp(l, "done")) return 0;
                    if (!strcmp(l, "failed")) failed = 1; else pct = atoi(l);
                    snprintf(msg, sizeof msg, "%s", t);
                }
            }
            if (f) fclose(f);
            if (!failed && kill(pid, 0) != 0) { failed = 1; snprintf(msg, sizeof msg, "Setup stopped. See ports/aether-coo/setup.log."); }
        }
        int wi, hi;
        SDL_GetRenderOutputSize(g_r, &wi, &hi);
        g_w = (float)wi; g_h = (float)hi;
        float u = g_h / 480;
        SDL_SetRenderDrawColor(g_r, 10, 10, 24, 255);
        SDL_RenderClear(g_r);
        if (logo) {
            float lh = 222 * u, lw = lh * (float)logo->w / (float)logo->h;
            if (lw > g_w * 0.9f) { lh *= g_w * 0.9f / lw; lw = g_w * 0.9f; }
            SDL_FRect at = { (g_w - lw) / 2, 12 * u, lw, lh };
            SDL_RenderTexture(g_r, logo, NULL, &at);
        } else {
            text(90 * u, 36, 236, 200, 110, "PROJECT AETHER");
            text(150 * u, 22, 170, 170, 200, "Chains of Olympus");
        }
        if (failed) {
            float y = wrapped(264 * u, 20, 255, 130, 120, msg);
            text(y + 52 * u, 16, 200, 200, 220, "Press any button to go back");
        } else {
            char p[64];
            int s = (int)((SDL_GetTicks() - t0) / 1000);
            text(250 * u, 22, 235, 235, 245, msg);
            shown += ((float)pct - shown) * 0.1f;
            SDL_FRect box = { g_w * 0.1f, 290 * u, g_w * 0.8f, 26 * u }, bar = { box.x + 3, box.y + 3, (box.w - 6) * shown / 100, box.h - 6 };
            SDL_SetRenderDrawColor(g_r, 120, 110, 200, 255); SDL_RenderRect(g_r, &box);
            SDL_SetRenderDrawColor(g_r, 130, 110, 240, 255); SDL_RenderFillRect(g_r, &bar);
            snprintf(p, sizeof p, "%d%%   %d:%02d", pct, s / 60, s % 60);
            text(323 * u, 20, 200, 200, 220, p);
            text(384 * u, 16, 170, 170, 200, "This happens only once. Keep the charger plugged in.");
            text(408 * u, 16, 170, 170, 200, "Select + Start stops it. It continues next time.");
        }
        SDL_RenderPresent(g_r);
        SDL_Delay(50);
    }
}
