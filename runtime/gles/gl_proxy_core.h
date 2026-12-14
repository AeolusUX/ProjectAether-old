/* gl_proxy.c: GL calls on a thread of their own (BIFROST_GL_THREAD). Include after the GL and
 * SDL headers, with gl_proxy.h. */
#pragma once
#include <GLES3/gl32.h>
#include <SDL3/SDL.h>
extern int px_on;
#include "gl_proxy_present.h"
int px_start(SDL_Window *w, SDL_GLContext c, const PxWindow *pw);
unsigned long long px_wait_count(void);
void px_report(void);
GLenum px_glGetError(void);
#define glGetError px_glGetError
bool px_SDL_GL_SwapWindow(SDL_Window *w);
#define SDL_GL_SwapWindow px_SDL_GL_SwapWindow
bool px_SDL_GL_MakeCurrent(SDL_Window *w, SDL_GLContext c);
#define SDL_GL_MakeCurrent px_SDL_GL_MakeCurrent
bool px_SDL_GL_DestroyContext(SDL_GLContext c);
#define SDL_GL_DestroyContext px_SDL_GL_DestroyContext
/* tex gets fmt, w x h, nl levels of bs-byte blocks; data is from malloc and is freed */
void px_texture_compressed(GLuint tex, GLenum fmt, int w, int h, int nl, int bs, void *data);
