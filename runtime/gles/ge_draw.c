#include "ge_draw.h"

#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

static const GLenum compare_ops[] = {
    GL_NEVER, GL_ALWAYS, GL_EQUAL, GL_NOTEQUAL, GL_LESS, GL_LEQUAL, GL_GREATER, GL_GEQUAL
};
static const GLenum stencil_ops[] = {
    GL_KEEP, GL_ZERO, GL_REPLACE, GL_INVERT, GL_INCR, GL_DECR
};

static bool uses_blend_constant(int factor, uint32_t color)
{
    return factor == 10 && (color & 0xffffff) != 0 && (color & 0xffffff) != 0xffffff;
}

BifrostGeDrawStatus bifrost_ge_draw_status(const GpuDraw *draw)
{
    if (draw->fb_fmt != BIFROST_RGBA8888 && (draw->fb_fmt != BIFROST_RGB565 || draw->stest))
        return BIFROST_GE_DRAW_TARGET;
    if (draw->tex_target || (draw->textured &&
        (draw->levels != 1 || (draw->texfunc != 0 && draw->texfunc != 3))))
        return BIFROST_GE_DRAW_TEXTURE;

    for (unsigned shift = 0; shift < 24; shift += 8) {
        const unsigned channel = (draw->mask_rgb >> shift) & 255;
        if (channel != 0 && channel != 255) return BIFROST_GE_DRAW_MASK;
    }
    if (draw->blend && ((unsigned)draw->bsrc > 10 || (unsigned)draw->bdst > 10 ||
        (draw->bsrc >= 6 && draw->bsrc <= 9) || (draw->bdst >= 6 && draw->bdst <= 9) ||
        (unsigned)draw->beq > 2 ||
        (uses_blend_constant(draw->bsrc, draw->fixa) && uses_blend_constant(draw->bdst, draw->fixb) &&
         ((draw->fixa ^ draw->fixb) & 0xffffff))))
        return BIFROST_GE_DRAW_BLEND;
    if ((unsigned)draw->zfunc > 7 || draw->afunc > 7 ||
        draw->clear_stencil || draw->write_alpha ||
        (draw->flags & ~(GPU_F_TEX | GPU_F_RGBA | GPU_F_DOUBLE | GPU_F_PROJ |
                         GPU_F_CLEAR | GPU_F_FOG | GPU_F_ZRANGE)) ||
        (draw->stest && ((unsigned)draw->sfunc > 7 || (unsigned)draw->sfail > 5 ||
                         (unsigned)draw->zfail > 5 || (unsigned)draw->zpass > 5)))
        return BIFROST_GE_DRAW_STATE;
    return BIFROST_GE_DRAW_SUPPORTED;
}

static const char vertex_shader[] =
    "#version 300 es\n"
    "layout(location=0) in highp vec4 p; layout(location=1) in highp vec3 uvq;\n"
    "layout(location=2) in highp vec4 c0; layout(location=3) in highp vec4 c1;\n"
    "layout(location=4) in highp float fog; uniform highp vec2 targetSize;\n"
    "out highp vec3 uv; out highp vec4 baseW; out highp vec4 secondaryFogW;\n"
    "void main() {\n"
    "  vec2 ndc = p.xy * (2.0 / targetSize) - 1.0;\n"
    "  gl_Position = vec4(ndc.x, -ndc.y, p.z * (2.0/65535.0) - 1.0, 1.0) * p.w;\n"
    "  uv = uvq;\n"
    "  baseW = c0 * p.w; secondaryFogW = vec4(c1.rgb, fog) * p.w;\n"
    "}\n";

/* GPU_F_* values come from the pinned rt_gpu.h. Multiplying the colour and
 * fog by clip W in the vertex shader lets them interpolate in screen space
 * even on GLES drivers without a noperspective qualifier. */
static const char fragment_shader[] =
    "#version 300 es\n"
    "precision highp float; precision highp int;\n"
    "in vec3 uv; in vec4 baseW; in vec4 secondaryFogW; out vec4 pixel;\n"
    "uniform sampler2D image; uniform uvec4 state; uniform vec3 fogColor; uniform vec2 depthRange;\n"
    "uniform bool renderTexture;\n"
    "bool alphaPass(uint op, uint a, uint ref) {\n"
    "  switch (op) {\n"
    "    case 0u: return false; case 2u: return a == ref; case 3u: return a != ref;\n"
    "    case 4u: return a < ref; case 5u: return a <= ref;\n"
    "    case 6u: return a > ref; case 7u: return a >= ref; default: return true;\n"
    "  }\n"
    "}\n"
    "void main() {\n"
    "  uint flags = state.x;\n"
    "  if ((flags & 64u) != 0u && (gl_FragCoord.z < depthRange.x || gl_FragCoord.z > depthRange.y)) discard;\n"
    "  vec4 c = baseW * gl_FragCoord.w;\n"
    "  if ((flags & 16u) != 0u) { pixel = c; return; }\n"
    "  if ((flags & 1u) != 0u) {\n"
    "    vec2 sampleUv = (flags & 8u) != 0u ? uv.xy / uv.z : uv.xy;\n"
    "    if (renderTexture) sampleUv.y = 1.0 - sampleUv.y;\n"
    "    vec4 t = texture(image, sampleUv);\n"
    "    bool replaceColor = state.y == 3u;\n"
    "    c.rgb = replaceColor ? t.rgb : c.rgb * t.rgb;\n"
    "    if ((flags & 4u) != 0u) c.rgb *= 2.0;\n"
    "    if ((flags & 2u) != 0u) c.a = replaceColor ? t.a : c.a * t.a;\n"
    "  }\n"
    "  vec4 extra = secondaryFogW * gl_FragCoord.w;\n"
    "  c = clamp(c + vec4(extra.rgb, 0.0), 0.0, 1.0);\n"
    "  uint mask = state.w >> 8u;\n"
    "  if (!alphaPass(state.z, uint(round(c.a * 255.0)) & mask, state.w & mask & 255u)) discard;\n"
    "  if ((flags & 32u) != 0u) c.rgb = mix(fogColor, c.rgb, clamp(extra.a, 0.0, 1.0));\n"
    "  pixel = c;\n"
    "}\n";

static GLuint compile_shader(GLenum stage, const char *source)
{
    GLuint shader = glCreateShader(stage);
    if (!shader) return 0;
    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);
    GLint ok;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (ok) return shader;
    char log[1024] = {0};
    glGetShaderInfoLog(shader, sizeof log, NULL, log);
    fprintf(stderr, "Bifrost GE shader compile: %s\n", log);
    glDeleteShader(shader);
    return 0;
}

bool bifrost_ge_draw_init(BifrostGeDraw *renderer)
{
    GLuint vs = compile_shader(GL_VERTEX_SHADER, vertex_shader);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fragment_shader);
    if (vs && fs) {
        renderer->program = glCreateProgram();
        glAttachShader(renderer->program, vs);
        glAttachShader(renderer->program, fs);
        glLinkProgram(renderer->program);
    }
    if (vs) glDeleteShader(vs);
    if (fs) glDeleteShader(fs);
    GLint linked = GL_FALSE;
    if (renderer->program) glGetProgramiv(renderer->program, GL_LINK_STATUS, &linked);
    if (!linked) {
        if (renderer->program) {
            char log[1024] = {0};
            glGetProgramInfoLog(renderer->program, sizeof log, NULL, log);
            fprintf(stderr, "Bifrost GE program link: %s\n", log);
        }
        bifrost_ge_draw_destroy(renderer);
        return false;
    }

    glUseProgram(renderer->program);
    glUniform1i(glGetUniformLocation(renderer->program, "image"), 0);
    renderer->target_size = glGetUniformLocation(renderer->program, "targetSize");
    renderer->state = glGetUniformLocation(renderer->program, "state");
    renderer->fog_color = glGetUniformLocation(renderer->program, "fogColor");
    renderer->depth_range = glGetUniformLocation(renderer->program, "depthRange");
    renderer->render_texture = glGetUniformLocation(renderer->program, "renderTexture");
    glGenVertexArrays(1, &renderer->vao);
    glGenBuffers(1, &renderer->vertices);
    glGenSamplers(1, &renderer->sampler);
    if (!renderer->vao || !renderer->vertices || !renderer->sampler) {
        bifrost_ge_draw_destroy(renderer);
        return false;
    }
    glBindVertexArray(renderer->vao);
    glBindBuffer(GL_ARRAY_BUFFER, renderer->vertices);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(GpuVertex), (void *)offsetof(GpuVertex, x));
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(GpuVertex), (void *)offsetof(GpuVertex, s));
    glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(GpuVertex), (void *)offsetof(GpuVertex, c0));
    glVertexAttribPointer(3, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(GpuVertex), (void *)offsetof(GpuVertex, c1));
    glVertexAttribPointer(4, 1, GL_FLOAT, GL_FALSE, sizeof(GpuVertex), (void *)offsetof(GpuVertex, fog));
    for (GLuint attr = 0; attr < 5; ++attr) glEnableVertexAttribArray(attr);
    return true;
}

void bifrost_ge_draw_destroy(BifrostGeDraw *renderer)
{
    if (renderer->sampler) glDeleteSamplers(1, &renderer->sampler);
    if (renderer->vertices) glDeleteBuffers(1, &renderer->vertices);
    if (renderer->vao) glDeleteVertexArrays(1, &renderer->vao);
    if (renderer->program) glDeleteProgram(renderer->program);
    memset(renderer, 0, sizeof *renderer);
}

static GLfloat color_component(uint32_t rgba, unsigned shift)
{
    return ((rgba >> shift) & 255) / 255.0f;
}

static GLenum blend_factor(int mode, bool destination, uint32_t fixed)
{
    switch (mode) {
    case 0: return destination ? GL_SRC_COLOR : GL_DST_COLOR;
    case 1: return destination ? GL_ONE_MINUS_SRC_COLOR : GL_ONE_MINUS_DST_COLOR;
    case 2: return GL_SRC_ALPHA;
    case 3: return GL_ONE_MINUS_SRC_ALPHA;
    case 4: return GL_DST_ALPHA;
    case 5: return GL_ONE_MINUS_DST_ALPHA;
    default:
        fixed &= 0xffffff;
        if (!fixed) return GL_ZERO;
        if (fixed == 0xffffff) return GL_ONE;
        return GL_CONSTANT_COLOR;
    }
}

static void set_blend(const GpuDraw *draw)
{
    static const GLenum equations[] = {GL_FUNC_ADD, GL_FUNC_SUBTRACT, GL_FUNC_REVERSE_SUBTRACT};
    if (!draw->blend) {
        glDisable(GL_BLEND);
        return;
    }
    const GLenum src = blend_factor(draw->bsrc, false, draw->fixa);
    const GLenum dst = blend_factor(draw->bdst, true, draw->fixb);
    const uint32_t color = src == GL_CONSTANT_COLOR ? draw->fixa : draw->fixb;
    if (src == GL_CONSTANT_COLOR || dst == GL_CONSTANT_COLOR)
        glBlendColor(color_component(color, 0), color_component(color, 8), color_component(color, 16), 1.0f);
    glEnable(GL_BLEND);
    glBlendEquationSeparate(equations[draw->beq], GL_FUNC_ADD);
    glBlendFuncSeparate(src, dst, GL_ONE, GL_ZERO);
}

bool bifrost_ge_draw(BifrostGeDraw *renderer, const BifrostTarget *target,
                     GLuint texture, bool render_texture, const GpuDraw *draw,
                     const GpuVertex *vertices, uint32_t count)
{
    if (!renderer->program || !target->framebuffer || !vertices || !count || count % 3 ||
        count > INT_MAX / sizeof *vertices || bifrost_ge_draw_status(draw) != BIFROST_GE_DRAW_SUPPORTED ||
        (uint32_t)target->desc.format != draw->fb_fmt ||
        (draw->textured && (!texture || texture == target->color)) ||
        ((draw->zfunc != 1 || draw->zwrite || draw->stest) && !target->depth_stencil))
        return false;

    const int width = (int)target->desc.width, height = (int)target->desc.height;
    const int left = draw->sx1 < 0 ? 0 : draw->sx1, top = draw->sy1 < 0 ? 0 : draw->sy1;
    const int right = draw->sx2 >= width ? width - 1 : draw->sx2;
    const int bottom = draw->sy2 >= height ? height - 1 : draw->sy2;
    if (left > right || top > bottom) return true;

    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, target->framebuffer);
    glViewport(0, 0, width, height);
    glEnable(GL_SCISSOR_TEST);
    glScissor(left, height - 1 - bottom, right - left + 1, bottom - top + 1);
    glDisable(GL_CULL_FACE);
    glDisable(GL_DITHER);
    glColorMask(!(draw->mask_rgb & 255), !(draw->mask_rgb & 0xff00),
                !(draw->mask_rgb & 0xff0000), GL_FALSE);
    glDepthMask(draw->zwrite ? GL_TRUE : GL_FALSE);
    if (draw->zfunc != 1 || draw->zwrite) {
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(compare_ops[draw->zfunc]);
    } else {
        glDisable(GL_DEPTH_TEST);
    }
    if (draw->stest) {
        glEnable(GL_STENCIL_TEST);
        glStencilFunc(compare_ops[draw->sfunc], draw->sref, draw->smask);
        glStencilMask(~draw->skeep & 255);
        glStencilOp(stencil_ops[draw->sfail], stencil_ops[draw->zfail], stencil_ops[draw->zpass]);
    } else {
        glDisable(GL_STENCIL_TEST);
    }
    set_blend(draw);

    glUseProgram(renderer->program);
    glUniform2f(renderer->target_size, width, height);
    glUniform4ui(renderer->state, draw->flags, draw->texfunc, draw->afunc,
                 (draw->aref & 255) | ((draw->amask & 255) << 8));
    glUniform3f(renderer->fog_color, color_component(draw->fogcol, 0),
                color_component(draw->fogcol, 8), color_component(draw->fogcol, 16));
    glUniform2f(renderer->depth_range, draw->minz / 65535.0f, draw->maxz / 65535.0f);
    glUniform1i(renderer->render_texture, render_texture);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, texture);
    glBindSampler(0, renderer->sampler);
    glSamplerParameteri(renderer->sampler, GL_TEXTURE_MIN_FILTER, draw->minf ? GL_LINEAR : GL_NEAREST);
    glSamplerParameteri(renderer->sampler, GL_TEXTURE_MAG_FILTER, draw->magf ? GL_LINEAR : GL_NEAREST);
    glSamplerParameteri(renderer->sampler, GL_TEXTURE_WRAP_S, draw->clampS ? GL_CLAMP_TO_EDGE : GL_REPEAT);
    glSamplerParameteri(renderer->sampler, GL_TEXTURE_WRAP_T, draw->clampT ? GL_CLAMP_TO_EDGE : GL_REPEAT);
    glBindVertexArray(renderer->vao);
    glBindBuffer(GL_ARRAY_BUFFER, renderer->vertices);
    glBufferData(GL_ARRAY_BUFFER, count * sizeof *vertices, vertices, GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLES, 0, (GLsizei)count);
    glBindSampler(0, 0);
    return true;
}
