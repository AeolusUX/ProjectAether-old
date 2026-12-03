/* Stage 2 framebuffer test. The Ports launcher owns the display. */
#include <SDL3/SDL.h>
#include <GLES3/gl3.h>
#include <stdio.h>
#include <stdlib.h>

enum { W = 480, H = 272 };

static GLuint shader(GLenum type, const char *source)
{
    GLuint id = glCreateShader(type);
    glShaderSource(id, 1, &source, NULL);
    glCompileShader(id);
    GLint ok = 0;
    glGetShaderiv(id, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024] = "";
        glGetShaderInfoLog(id, sizeof log, NULL, log);
        fprintf(stderr, "shader compile: %s\n", log);
        exit(1);
    }
    return id;
}

static GLuint program(const char *fragment)
{
    const char *vertex =
        "#version 300 es\nuniform float z;\n"
        "void main(){ vec2 p = vec2((gl_VertexID==1)?3.0:-1.0,"
        "(gl_VertexID==2)?3.0:-1.0); gl_Position=vec4(p,z,1.0); }";
    GLuint vs = shader(GL_VERTEX_SHADER, vertex);
    GLuint fs = shader(GL_FRAGMENT_SHADER, fragment);
    GLuint id = glCreateProgram();
    glAttachShader(id, vs);
    glAttachShader(id, fs);
    glLinkProgram(id);
    GLint ok = 0;
    glGetProgramiv(id, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024] = "";
        glGetProgramInfoLog(id, sizeof log, NULL, log);
        fprintf(stderr, "program link: %s\n", log);
        exit(1);
    }
    glDeleteShader(vs);
    glDeleteShader(fs);
    return id;
}

static void draw_color(GLuint prog, float z, float r, float g, float b, float a)
{
    glUniform1f(glGetUniformLocation(prog, "z"), z);
    glUniform4f(glGetUniformLocation(prog, "color"), r, g, b, a);
    glDrawArrays(GL_TRIANGLES, 0, 3);
}

static int check_pixel(int x, int r, int g, int b, int a)
{
    GLubyte pixel[4] = {0};
    glReadPixels(x, H/2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    printf("pixel[%d,%d]=%u,%u,%u,%u expected=%d,%d,%d,%d\n",
           x, H/2, pixel[0], pixel[1], pixel[2], pixel[3], r, g, b, a);
    return abs(pixel[0]-r) <= 1 && abs(pixel[1]-g) <= 1 &&
           abs(pixel[2]-b) <= 1 && abs(pixel[3]-a) <= 1;
}

static int check_targets(void)
{
    GLuint fbo[2], tex[2], ds, vao;
    glGenFramebuffers(2, fbo);
    glGenTextures(2, tex);
    glGenRenderbuffers(1, &ds);
    glBindRenderbuffer(GL_RENDERBUFFER, ds);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, W, H);
    for (int i = 0; i < 2; ++i) {
        glBindTexture(GL_TEXTURE_2D, tex[i]);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, W, H);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo[i]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex[i], 0);
        if (i == 0)
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, ds);
        GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        if (status != GL_FRAMEBUFFER_COMPLETE) {
            fprintf(stderr, "framebuffer %d status=0x%x\n", i, status);
            return 0;
        }
    }
    GLuint paint = program("#version 300 es\nprecision highp float;\n"
                           "uniform vec4 color; out vec4 outColor; void main(){outColor=color;}");
    GLuint copy = program("#version 300 es\nprecision highp float;\n"
                          "uniform highp sampler2D src; out vec4 outColor;"
                          "void main(){outColor=texelFetch(src,ivec2(gl_FragCoord.xy),0);}");
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glViewport(0, 0, W, H);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo[0]);
    glDisable(GL_DITHER);
    glClearColor(0, 0, 1, 1);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    glUseProgram(paint);
    glEnable(GL_DEPTH_TEST);
    glEnable(GL_STENCIL_TEST);
    glEnable(GL_SCISSOR_TEST);
    glScissor(W/4, 0, W-W/4, H);
    glStencilFunc(GL_ALWAYS, 1, 0xff);
    glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
    draw_color(paint, -0.5f, 1, 0, 0, 1);

    /* This green draw must fail stencil on the left and depth on the right. */
    glDisable(GL_SCISSOR_TEST);
    glStencilFunc(GL_EQUAL, 1, 0xff);
    glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    draw_color(paint, 0.5f, 0, 1, 0, 1);
    glEnable(GL_SCISSOR_TEST);
    glScissor(W/2, 0, W/2, H);
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ZERO);
    draw_color(paint, -0.75f, 0, 0, 1, 0.5f);

    glBindFramebuffer(GL_FRAMEBUFFER, fbo[1]);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glUseProgram(copy);
    glBindTexture(GL_TEXTURE_2D, tex[0]);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    int ok = check_pixel(W/8, 0, 0, 255, 255);
    ok &= check_pixel(3*W/8, 255, 0, 0, 255);
    ok &= check_pixel(3*W/4, 128, 0, 128, 128);
    GLenum error = glGetError();
    printf("gl_error=0x%x\n", error);
    return ok && error == GL_NO_ERROR;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        fprintf(stderr, "SDL video: %s\n", SDL_GetError());
        return 1;
    }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_Window *window = SDL_CreateWindow("GoW GLES framebuffer test", W, H,
                                          SDL_WINDOW_OPENGL | SDL_WINDOW_FULLSCREEN);
    SDL_GLContext context = window ? SDL_GL_CreateContext(window) : NULL;
    if (!context) {
        fprintf(stderr, "GLES context: %s\n", SDL_GetError());
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }
    printf("video_driver=%s\ngl_renderer=%s\ngl_version=%s\n",
           SDL_GetCurrentVideoDriver(), glGetString(GL_RENDERER), glGetString(GL_VERSION));
    int ok = check_targets();
    printf("framebuffer_targets=%s\n", ok ? "PASS" : "FAIL");
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glClearColor(ok ? 0.05f : 0.8f, ok ? 0.55f : 0.05f, 0.12f, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    bool presented = SDL_GL_SwapWindow(window);
    printf("window_swap=%s\n", presented ? "PASS" : SDL_GetError());
    if (presented) SDL_Delay(1500);
    SDL_GL_DestroyContext(context);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return ok && presented ? 0 : 1;
}
