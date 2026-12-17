// The OpenGL backend. OpenGL counts rows from the bottom and the game from the top,
// so this picture is stored upside down in memory and copies are turned over.
//
// In a browser the same code runs on WebGL 2 (OpenGL ES 3.0), which lacks a few things; each
// has a `shortcut:` below: dual-source blending, early depth tests, base-vertex draws,
// mapping a buffer, reading a texture or the depth back, and anisotropic filtering.
#define GL_SILENCE_DEPRECATION
#ifdef __EMSCRIPTEN__
#include <GLES3/gl3.h>
#include <emscripten.h>
#include <emscripten/html5.h>
#define glDepthRange(near, far) glDepthRangef((GLfloat)(near), (GLfloat)(far))
#define glClearDepth(depth)     glClearDepthf((GLfloat)(depth))
#define glDrawBuffer(which)                                                                                            \
    do {                                                                                                               \
        GLenum buffer_ = (which);                                                                                      \
        glDrawBuffers(1, &buffer_);                                                                                    \
    } while (0)
#else
#define GL_GLEXT_PROTOTYPES
#define GLFW_INCLUDE_GLCOREARB
#include <GLFW/glfw3.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "debug.h"
#include "gx_backend.h"
#include "gx_shot.h"

#ifdef __EMSCRIPTEN__
// A browser has no unsynchronized mapping, and rewriting part of a buffer that earlier draws still read
// makes its graphics layer wait for them (about 100 microseconds a time, the whole of the lag), so each
// draw's vertices, and each change of constants, go into storage of their own: no big buffers here.
enum { VERTEX_BUFFER_BYTES = 0, CONSTANT_BUFFER_BYTES = 0 };
#else
enum { VERTEX_BUFFER_BYTES = 64 * 1024 * 1024, CONSTANT_BUFFER_BYTES = 32 * 1024 * 1024 };
#endif
enum {
    LOG_BYTES = 1024,
    TEXT_BYTES = 64 * 1024,
    SETUP_UNIT = MAX_TEXTURE_MAPS, // A texture unit no draw reads, for handling textures.
    VERTICES_PER_QUAD = 4,
    INDICES_PER_QUAD = 6,
    QUADS = MAX_VERTICES / VERTICES_PER_QUAD,
    SAMPLER_SLOTS = 8192,
    LEVEL_STEPS = 16,
};

static const char *const prefix =
#ifdef __EMSCRIPTEN__
    "#version 300 es\n"
    "precision highp float;\nprecision highp int;\nprecision highp sampler2D;\n"
    "#define GX_NO_DUAL_SOURCE\n"
#else
    "#version 330 core\n"
#endif
    "#define GX_VARYING(n)\n"
    "#define GX_BLOCK(n) layout(std140)\n"
    "#define GX_MAP(n)\n"
    "#define GX_DEPTH(z, w) ((z) * 2.0 + (w))\n";

// Blocks are found by name, as OpenGL 3.3 can't set their numbers in the shader.
static const char *const block_names[CONSTANTS_BLOCKS] = {
    [CONSTANTS_PIXEL] = "PixelValues",      [CONSTANTS_DRAW] = "DrawValues",   [CONSTANTS_MATRICES] = "Matrices",
    [CONSTANTS_NORMALS] = "NormalMatrices", [CONSTANTS_POST] = "PostMatrices", [CONSTANTS_LIGHTS] = "Lights",
};

struct GxTexture {
    GLuint name;
    int width, height, depth;
};

typedef struct {
    uint8_t last[GX_CONSTANT_BYTES];
    size_t bytes;
} Block;

static GLuint vertex_array, buffer, quad_indices, constant_buffer, efb, copy_framebuffer;
static size_t stream_at, vertex_bytes;
static Block blocks[GX_CONSTANT_BLOCKS];
static GLintptr constants_at;
static GLint constant_alignment;
static struct {
    uint64_t key;
    GLuint sampler;
} samplers[SAMPLER_SLOTS];
static GLuint map_texture[MAX_TEXTURE_MAPS], map_sampler[MAX_TEXTURE_MAPS];

#ifdef __EMSCRIPTEN__
// In a browser each GL call costs a message to the graphics process, so state a draw shares with the
// one before is not sent again. Anything else that changes this state calls FORGET_* to clear a flag.
static GxRenderState applied_state;
static GxViewport applied_viewport;
static GxRectangle applied_scissor;
static GLuint applied_program;
static int state_known, viewport_known, scissor_known;
#define FORGET_STATE()   (state_known = 0)
#define FORGET_SCISSOR() (scissor_known = 0)
#define SKIP_IF_SAME(known, applied, now)                                                                              \
    do {                                                                                                               \
        if (known && !memcmp(&(applied), (now), sizeof(applied))) return;                                              \
        (applied) = *(now), (known) = 1;                                                                               \
    } while (0)
#else
#define FORGET_STATE()                    ((void)0)
#define FORGET_SCISSOR()                  ((void)0)
#define SKIP_IF_SAME(known, applied, now) ((void)0)
#endif

#ifdef __EMSCRIPTEN__
static GxAttribute attribute_list[16];
static int attribute_total;
static GLuint constant_buffers[GX_CONSTANT_BLOCKS]; // One per block: see constants_send().
static void window_prepare(void) {}
#else
static void window_prepare(void)
{
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, GL_TRUE);
}
#endif

// Points the vertex inputs at the start of the buffer, once.
static void point_attributes(void)
{
#ifdef __EMSCRIPTEN__
    for (int i = 0; i < attribute_total; i++) {
        GLuint location = (GLuint)attribute_list[i].location;
        void *at = (void *)attribute_list[i].offset;
        if (attribute_list[i].kind == GX_ATTRIBUTE_BYTE)
            glVertexAttribIPointer(location, attribute_list[i].components, GL_UNSIGNED_BYTE, (GLsizei)vertex_bytes, at);
        else
            glVertexAttribPointer(location, attribute_list[i].components, GL_FLOAT, GL_FALSE, (GLsizei)vertex_bytes,
                                  at);
    }
#endif
}

static void window_ready(struct GLFWwindow *window)
{
    (void)window;
}

#ifdef __EMSCRIPTEN__
EM_JS_DEPS(web_gl, "$GL");
EM_JS(int, web_gl_open, (int width, int height), {
    var canvas = new OffscreenCanvas(width, height);
    var attributes = {
        majorVersion: 2,
        minorVersion: 0,
        alpha: false,
        depth: false,
        stencil: false,
        antialias: false,
        powerPreference: "high-performance",
        enableExtensionsByDefault: true
    };
    var handle = GL.createContext(canvas, attributes);
    return handle && GL.makeContextCurrent(handle) ? handle : 0;
});
// The picture goes to the page as an ImageBitmap on a channel the page's script listens to (web/shell.html).
EM_JS(void, web_gl_show, (void), {
    var bitmap = GL.currentContext.GLctx.canvas.transferToImageBitmap();
    (Module.frames || (Module.frames = new BroadcastChannel("wii-recomp-frames"))).postMessage(bitmap);
    bitmap.close();
});
#endif

static void start(const GxAttribute *attributes, int attribute_count, size_t bytes)
{
#ifdef __EMSCRIPTEN__
    // The game's thread makes the context, on a canvas of its own (an OffscreenCanvas): WebGL calls then
    // run right here instead of being forwarded one by one to the page's main thread, which they
    // were when the page's canvas was drawn on. present() sends each finished picture to the page.
    int window_width, window_height;
    window_size(&window_width, &window_height);
    if (!web_gl_open(window_width, window_height)) {
        fprintf(stderr, "stop: no WebGL 2 context\n");
        exit(10);
    }
#else
    glfwMakeContextCurrent(window_handle());
    glfwSwapInterval(0);
#endif
    GLuint color, depth;
    glGenTextures(1, &color);
    glBindTexture(GL_TEXTURE_2D, color);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, EFB_WIDTH * EFB_SCALE, EFB_HEIGHT * EFB_SCALE, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, 0);
    glGenTextures(1, &depth);
    glBindTexture(GL_TEXTURE_2D, depth);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, EFB_WIDTH * EFB_SCALE, EFB_HEIGHT * EFB_SCALE, 0,
                 GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, 0);
    glGenFramebuffers(1, &efb);
    glBindFramebuffer(GL_FRAMEBUFFER, efb);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color, 0);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, depth, 0);
    glGenFramebuffers(1, &copy_framebuffer);
    glGenVertexArrays(1, &vertex_array);
    glBindVertexArray(vertex_array);
    glGenBuffers(1, &buffer);
    glBindBuffer(GL_ARRAY_BUFFER, buffer);
#ifndef __EMSCRIPTEN__
    glBufferData(GL_ARRAY_BUFFER, VERTEX_BUFFER_BYTES, 0, GL_STREAM_DRAW);
#endif
    vertex_bytes = bytes;
#ifdef __EMSCRIPTEN__
    if (attribute_count > (int)(sizeof attribute_list / sizeof attribute_list[0])) {
        fprintf(stderr, "stop: too many vertex inputs\n");
        exit(10);
    }
    memcpy(attribute_list, attributes, (size_t)attribute_count * sizeof *attributes);
    attribute_total = attribute_count;
    point_attributes();
    for (int i = 0; i < attribute_count; i++)
        glEnableVertexAttribArray((GLuint)attributes[i].location);
#else
    for (int i = 0; i < attribute_count; i++) {
        GLuint location = (GLuint)attributes[i].location;
        if (attributes[i].kind == GX_ATTRIBUTE_BYTE) {
            glVertexAttribIPointer(location, attributes[i].components, GL_UNSIGNED_BYTE, (GLsizei)bytes,
                                   (void *)attributes[i].offset);
        } else {
            glVertexAttribPointer(location, attributes[i].components, GL_FLOAT, GL_FALSE, (GLsizei)bytes,
                                  (void *)attributes[i].offset);
        }
        glEnableVertexAttribArray(location);
    }
#endif
    static uint16_t indices[QUADS * INDICES_PER_QUAD];
    for (int quad = 0; quad < QUADS; quad++) {
        static const int corners[INDICES_PER_QUAD] = {0, 1, 2, 0, 2, 3};
        for (int i = 0; i < INDICES_PER_QUAD; i++)
            indices[quad * INDICES_PER_QUAD + i] = (uint16_t)(quad * VERTICES_PER_QUAD + corners[i]);
    }
    glGenBuffers(1, &quad_indices);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, quad_indices);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof indices, indices, GL_STATIC_DRAW);
    glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &constant_alignment);
#ifdef __EMSCRIPTEN__
    glGenBuffers(GX_CONSTANT_BLOCKS, constant_buffers);
    for (int i = 0; i < GX_CONSTANT_BLOCKS; i++)
        glBindBufferBase(GL_UNIFORM_BUFFER, (GLuint)i, constant_buffers[i]);
#else
    glGenBuffers(1, &constant_buffer);
    glBindBuffer(GL_UNIFORM_BUFFER, constant_buffer);
    glBufferData(GL_UNIFORM_BUFFER, CONSTANT_BUFFER_BYTES, 0, GL_STREAM_DRAW);
#endif
}

static GLuint compile(GLenum kind, const char *text)
{
    static char source[TEXT_BYTES];
    if ((size_t)snprintf(source, sizeof source, "%s%s", prefix, text) >= sizeof source) {
        fprintf(stderr, "shader: text too long\n");
        exit(9);
    }
#ifdef __EMSCRIPTEN__
    // OpenGL ES 3.0 has no output index. The text only gives index 0 beside a second output, which
    // GX_NO_DUAL_SOURCE removed, so the qualifier is cut out.
    for (char *at; (at = strstr(source, ", index = 0")) != 0;)
        memmove(at, at + strlen(", index = 0"), strlen(at + strlen(", index = 0")) + 1);
#endif
    const char *pointer = source;
    GLuint shader = glCreateShader(kind);
    glShaderSource(shader, 1, &pointer, 0);
    glCompileShader(shader);
    GLint ok;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[LOG_BYTES];
        glGetShaderInfoLog(shader, sizeof log, 0, log);
        fprintf(stderr, "shader: %s\n", log);
        exit(9);
    }
    return shader;
}

static GxStage stage_compile(int kind, const char *text)
{
    // OpenGL 3.3 can't test depth before the shader, so a discard there still keeps depth from being stored.
    if (kind != GX_STAGE_VERTEX && strstr(text, "early_fragment_tests")) {
        debug_unsupported("pixel.z_compare_location_early_z", "depth stored where the alpha test fails, on OpenGL", 0);
    }
    return compile(kind == GX_STAGE_VERTEX ? GL_VERTEX_SHADER : GL_FRAGMENT_SHADER, text);
}

static GxShader shader_link(GxStage vertex, GxStage fragment)
{
    GLuint program = glCreateProgram();
    glAttachShader(program, vertex);
    glAttachShader(program, fragment);
    glLinkProgram(program);
    GLint ok;
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[LOG_BYTES];
        glGetProgramInfoLog(program, sizeof log, 0, log);
        fprintf(stderr, "shader: %s\n", log);
        exit(9);
    }
    glUseProgram(program);
#ifdef __EMSCRIPTEN__
    applied_program = program;
#endif
    for (size_t i = 0; i < sizeof block_names / sizeof block_names[0]; i++) {
        GLuint block = glGetUniformBlockIndex(program, block_names[i]);
        if (block != GL_INVALID_INDEX) glUniformBlockBinding(program, block, (GLuint)i);
    }
    for (int map = 0; map < MAX_TEXTURE_MAPS; map++) {
        char name[8];
        snprintf(name, sizeof name, "map%d", map);
        GLint at = glGetUniformLocation(program, name);
        if (at >= 0) glUniform1i(at, map);
    }
    return program;
}

static void shader_use(GxShader shader)
{
#ifdef __EMSCRIPTEN__
    if (applied_program == shader) return;
    applied_program = shader;
#endif
    glUseProgram(shader);
}

static void place_block(int index)
{
    size_t bytes = blocks[index].bytes;
#ifdef __EMSCRIPTEN__
    glBufferSubData(GL_UNIFORM_BUFFER, constants_at, (GLsizeiptr)bytes,
                    blocks[index].last); // Never reached: the web path returns in constants_send().
#else
    void *to = glMapBufferRange(GL_UNIFORM_BUFFER, constants_at, (GLsizeiptr)bytes,
                                GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT | GL_MAP_INVALIDATE_RANGE_BIT);
    memcpy(to, blocks[index].last, bytes);
    glUnmapBuffer(GL_UNIFORM_BUFFER);
#endif
    glBindBufferRange(GL_UNIFORM_BUFFER, (GLuint)index, constant_buffer, constants_at, (GLsizeiptr)bytes);
    constants_at += (GLintptr)((bytes + (size_t)constant_alignment - 1) & ~((size_t)constant_alignment - 1));
}

// Each block lands in a fresh part of one large buffer, as earlier draws may still be
// reading the old part. A fresh buffer loses them all, so all are placed again.
static void constants_send(int index, const void *data, size_t bytes)
{
    Block *block = &blocks[index];
    if (block->bytes == bytes && !memcmp(block->last, data, bytes)) return;
    memcpy(block->last, data, bytes);
    block->bytes = bytes;
#ifdef __EMSCRIPTEN__
    glBindBuffer(GL_UNIFORM_BUFFER, constant_buffers[index]); // Bound to its block for good, at start().
    glBufferData(GL_UNIFORM_BUFFER, (GLsizeiptr)bytes, data, GL_STREAM_DRAW);
    return;
#endif
    glBindBuffer(GL_UNIFORM_BUFFER, constant_buffer);
    if (constants_at + GX_CONSTANT_BLOCKS * GX_CONSTANT_BYTES > CONSTANT_BUFFER_BYTES) {
        glBufferData(GL_UNIFORM_BUFFER, CONSTANT_BUFFER_BYTES, 0, GL_STREAM_DRAW);
        constants_at = 0;
        for (int i = 0; i < GX_CONSTANT_BLOCKS; i++) {
            if (blocks[i].bytes && i != index) place_block(i);
        }
    }
    place_block(index);
}

#ifdef __EMSCRIPTEN__
// shortcut: WebGL 2 has no second shader output to blend with, so the game's own alpha stands in for it.
#define GL_SRC1_ALPHA           GL_SRC_ALPHA
#define GL_ONE_MINUS_SRC1_ALPHA GL_ONE_MINUS_SRC_ALPHA
#endif
static GLenum factor(int which)
{
    static const GLenum factors[] = {
        [GX_FACTOR_ZERO] = GL_ZERO,
        [GX_FACTOR_ONE] = GL_ONE,
        [GX_FACTOR_SOURCE_COLOR] = GL_SRC_COLOR,
        [GX_FACTOR_INVERSE_SOURCE_COLOR] = GL_ONE_MINUS_SRC_COLOR,
        [GX_FACTOR_TARGET_COLOR] = GL_DST_COLOR,
        [GX_FACTOR_INVERSE_TARGET_COLOR] = GL_ONE_MINUS_DST_COLOR,
        [GX_FACTOR_SOURCE_ALPHA] = GL_SRC_ALPHA,
        [GX_FACTOR_INVERSE_SOURCE_ALPHA] = GL_ONE_MINUS_SRC_ALPHA,
        [GX_FACTOR_TARGET_ALPHA] = GL_DST_ALPHA,
        [GX_FACTOR_INVERSE_TARGET_ALPHA] = GL_ONE_MINUS_DST_ALPHA,
        [GX_FACTOR_SOURCE1_ALPHA] = GL_SRC1_ALPHA,
        [GX_FACTOR_INVERSE_SOURCE1_ALPHA] = GL_ONE_MINUS_SRC1_ALPHA,
    };
    return factors[which];
}

static void render_state(const GxRenderState *state)
{
    SKIP_IF_SAME(state_known, applied_state, state);
    static const GLenum tests[8] = {GL_NEVER,   GL_LESS,     GL_EQUAL,  GL_LEQUAL,
                                    GL_GREATER, GL_NOTEQUAL, GL_GEQUAL, GL_ALWAYS};
    if (state->blend_on) {
        glEnable(GL_BLEND);
        glBlendEquationSeparate(state->blend_subtract ? GL_FUNC_REVERSE_SUBTRACT : GL_FUNC_ADD,
                                state->blend_subtract_alpha ? GL_FUNC_REVERSE_SUBTRACT : GL_FUNC_ADD);
        glBlendFuncSeparate(factor(state->blend_source), factor(state->blend_target), factor(state->blend_source_alpha),
                            factor(state->blend_target_alpha));
    } else {
        glDisable(GL_BLEND);
    }
    if (state->depth_test_on) {
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(tests[state->depth_test]);
    } else {
        glDisable(GL_DEPTH_TEST);
    }
    glDepthMask(state->depth_write ? GL_TRUE : GL_FALSE);
    glColorMask(state->color_write, state->color_write, state->color_write, state->alpha_write);
    if (state->cull != GX_CULL_NONE) {
        glEnable(GL_CULL_FACE);
        glCullFace(state->cull == GX_CULL_FRONT ? GL_FRONT : state->cull == GX_CULL_BACK ? GL_BACK : GL_FRONT_AND_BACK);
    } else {
        glDisable(GL_CULL_FACE);
    }
}

static void viewport(const GxViewport *v)
{
    SKIP_IF_SAME(viewport_known, applied_viewport, v);
    glViewport((GLint)(v->x * EFB_SCALE), (GLint)((EFB_HEIGHT - v->y - v->height) * EFB_SCALE),
               (GLsizei)(v->width * EFB_SCALE), (GLsizei)(v->height * EFB_SCALE));
    glDepthRange(v->depth_near, v->depth_far);
}

static void set_scissor(const GxRectangle *area)
{
    SKIP_IF_SAME(scissor_known, applied_scissor, area);
    glEnable(GL_SCISSOR_TEST);
    glScissor(area->x * EFB_SCALE, (EFB_HEIGHT - area->y - area->height) * EFB_SCALE, area->width * EFB_SCALE,
              area->height * EFB_SCALE);
}

static GxTexture *texture_create(void)
{
    GxTexture *texture = calloc(1, sizeof *texture);
    glGenTextures(1, &texture->name);
    return texture;
}

static void texture_upload(GxTexture *texture, uint32_t width, uint32_t height, uint32_t levels, const uint8_t *rgba)
{
    glActiveTexture(GL_TEXTURE0 + SETUP_UNIT);
    glBindTexture(GL_TEXTURE_2D, texture->name);
    for (uint32_t level = 0; level < levels; level++) {
        GLsizei level_width = width >> level ? (GLsizei)(width >> level) : 1,
                level_height = height >> level ? (GLsizei)(height >> level) : 1;
        glTexImage2D(GL_TEXTURE_2D, (GLint)level, GL_RGBA, level_width, level_height, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                     rgba);
        rgba += (size_t)level_width * (size_t)level_height * 4;
    }
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, (GLint)levels - 1);
}

static GLint minify_filter(const GxSampling *sampling)
{
    if (sampling->mip_mode == GX_MIP_NONE) return sampling->minify_linear ? GL_LINEAR : GL_NEAREST;
    if (sampling->mip_mode == GX_MIP_LINEAR)
        return sampling->minify_linear ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR;
    return sampling->minify_linear ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST;
}

// Wrapping and filtering live in sampler objects, one per combination the game uses,
// so a draw changes nothing the driver would have to check again.
static GLuint sampler_for(const GxSampling *sampling)
{
    static const GLint wraps[] = {
        [GX_WRAP_CLAMP] = GL_CLAMP_TO_EDGE, [GX_WRAP_REPEAT] = GL_REPEAT, [GX_WRAP_MIRROR] = GL_MIRRORED_REPEAT};
    static uint32_t count;
    GxSampling keyed = *sampling;
    keyed.anisotropy = (uint8_t)(sampling->anisotropy | GX_SAMPLING_IN_USE); // No key is ever 0, a free slot.
    uint64_t key;
    memcpy(&key, &keyed, sizeof key);
    uint32_t slot = (uint32_t)((key * 0x9e3779b97f4a7c15ull) >> 40) & (SAMPLER_SLOTS - 1);
    while (samplers[slot].key && samplers[slot].key != key)
        slot = (slot + 1) & (SAMPLER_SLOTS - 1);
    if (samplers[slot].key) return samplers[slot].sampler;
    if (count >= SAMPLER_SLOTS / 2) {
        debug_unsupported("limit.texture_samplers", "more texture samplers than the table holds", SAMPLER_SLOTS / 2);
        return 0; // The texture's own settings.
    }
    count++;
    samplers[slot].key = key;
    GLuint sampler;
    glGenSamplers(1, &sampler);
    glSamplerParameteri(sampler, GL_TEXTURE_WRAP_S, wraps[sampling->wrap_s]);
    glSamplerParameteri(sampler, GL_TEXTURE_WRAP_T, wraps[sampling->wrap_t]);
    glSamplerParameteri(sampler, GL_TEXTURE_MAG_FILTER, sampling->magnify_linear ? GL_LINEAR : GL_NEAREST);
    glSamplerParameteri(sampler, GL_TEXTURE_MIN_FILTER, minify_filter(sampling));
    glSamplerParameterf(sampler, GL_TEXTURE_MIN_LOD, (float)sampling->min_level / LEVEL_STEPS);
    glSamplerParameterf(sampler, GL_TEXTURE_MAX_LOD, (float)sampling->max_level / LEVEL_STEPS);
    // EXT_texture_filter_anisotropic, which every Mac and Linux driver has. Its value is the
    // same as GL 4.6's GL_TEXTURE_MAX_ANISOTROPY.
#ifndef __EMSCRIPTEN__
    if (sampling->anisotropy) glSamplerParameterf(sampler, 0x84fe, (float)(1 << sampling->anisotropy));
#endif
    samplers[slot].sampler = sampler;
    return sampler;
}

static void texture_bind(int map, GxTexture *texture, const GxSampling *sampling)
{
    GLuint sampler = sampler_for(sampling);
    if (map_texture[map] != texture->name) {
        glActiveTexture(GL_TEXTURE0 + (GLenum)map);
        glBindTexture(GL_TEXTURE_2D, texture->name);
        map_texture[map] = texture->name;
    }
    if (map_sampler[map] != sampler) {
        glBindSampler((GLuint)map, sampler);
        map_sampler[map] = sampler;
    }
}

// Vertices go into one large buffer in turn. Only when it fills is a fresh one
// started, so the driver never has to wait for earlier draws to finish.
// A copy per draw costs the driver far less than mapping the buffer for each.
static void vertices_send(const void *vertices, int count)
{
    size_t bytes = (size_t)count * vertex_bytes;
#ifdef __EMSCRIPTEN__
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)bytes, vertices, GL_STREAM_DRAW); // Fresh storage, read from its start.
    stream_at = 0;
#else
    if (stream_at + bytes > VERTEX_BUFFER_BYTES) {
        glBufferData(GL_ARRAY_BUFFER, VERTEX_BUFFER_BYTES, 0, GL_STREAM_DRAW);
        stream_at = 0;
    }
    glBufferSubData(GL_ARRAY_BUFFER, (GLintptr)stream_at, (GLsizeiptr)bytes, vertices);
#endif
}

static void draw(int primitive, int count)
{
    GLint first = (GLint)(stream_at / vertex_bytes);
    stream_at += (size_t)count * vertex_bytes;
    if (primitive == PRIM_QUADS || primitive == PRIM_QUADS2) {
#ifdef __EMSCRIPTEN__
        glDrawElements(GL_TRIANGLES, count / VERTICES_PER_QUAD * INDICES_PER_QUAD, GL_UNSIGNED_SHORT,
                       0); // first is 0 here
#else
        glDrawElementsBaseVertex(GL_TRIANGLES, count / VERTICES_PER_QUAD * INDICES_PER_QUAD, GL_UNSIGNED_SHORT, 0,
                                 first);
#endif
    } else {
        glDrawArrays(primitive == PRIM_STRIP ? GL_TRIANGLE_STRIP
                     : primitive == PRIM_FAN ? GL_TRIANGLE_FAN
                                             : GL_TRIANGLES,
                     first, count);
    }
}

static void clear(const GxClear *c)
{
    FORGET_STATE(); // The masks below are the clear's own.
    glColorMask((GLboolean)c->color_write, (GLboolean)c->color_write, (GLboolean)c->color_write,
                (GLboolean)c->alpha_write);
    glDepthMask((GLboolean)c->depth_write);
    set_scissor(&c->area);
    glClearColor(c->color[0], c->color[1], c->color[2], c->color[3]);
    glClearDepth(c->depth);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
}

// Makes `to` the size a copy needs and points the copy framebuffer's reading and drawing the right way.
static void prepare_copy(GxTexture *to, int width, int height, GLint format, GLenum layout, GLenum type)
{
    FORGET_SCISSOR();
    glActiveTexture(GL_TEXTURE0 + SETUP_UNIT);
    glBindTexture(GL_TEXTURE_2D, to->name);
    if (to->width != width || to->height != height) {
        glTexImage2D(GL_TEXTURE_2D, 0, format, width, height, 0, layout, type, 0);
        to->width = width;
        to->height = height;
    }
    glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, efb);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, copy_framebuffer);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
}

static void set_channels(GxChannels channels)
{
    static const GLint names[] = {[GX_CHANNEL_RED] = GL_RED,
                                  [GX_CHANNEL_GREEN] = GL_GREEN,
                                  [GX_CHANNEL_BLUE] = GL_BLUE,
                                  [GX_CHANNEL_ALPHA] = GL_ALPHA,
                                  [GX_CHANNEL_ONE] = GL_ONE};
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, names[channels.red]);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_G, names[channels.green]);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, names[channels.blue]);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A, names[channels.alpha]);
}

// Textures start at their top row and OpenGL's buffers at the bottom, so copies are
// turned over: the source's top comes first.
static void blit_from(const GxRectangle *from, int width, int height, GLbitfield what, GLenum filter)
{
    glBlitFramebuffer(from->x * EFB_SCALE, (EFB_HEIGHT - from->y) * EFB_SCALE, (from->x + from->width) * EFB_SCALE,
                      (EFB_HEIGHT - from->y - from->height) * EFB_SCALE, 0, 0, width, height, what, filter);
}

static void copy_color(GxTexture *to, const GxRectangle *from, int width, int height, GxChannels channels, int smooth)
{
    if (to->depth) to->width = 0; // A new image of its own kind.
    to->depth = 0;
    prepare_copy(to, width, height, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE);
    set_channels(channels);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, to->name, 0);
    blit_from(from, width, height, GL_COLOR_BUFFER_BIT, smooth ? GL_LINEAR : GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, efb);
}

static void copy_depth(GxTexture *to, const GxRectangle *from, int width, int height)
{
    if (!to->depth) to->width = 0;
    to->depth = 1;
    prepare_copy(to, width, height, GL_DEPTH_COMPONENT24, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT);
    GxChannels channels = {GX_CHANNEL_RED, GX_CHANNEL_RED, GX_CHANNEL_RED, GX_CHANNEL_ONE};
    set_channels(channels);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, to->name, 0);
    glDrawBuffer(GL_NONE);
    blit_from(from, width, height, GL_DEPTH_BUFFER_BIT, GL_NEAREST);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
    glDrawBuffer(GL_COLOR_ATTACHMENT0);
    glBindFramebuffer(GL_FRAMEBUFFER, efb);
}

// The picture being shown, read back for gx_shot.c, top row first as Vulkan gives it.
static void shot(const GxRectangle *from)
{
    int width = from->width * EFB_SCALE, height = from->height * EFB_SCALE;
    uint8_t *rgba = malloc((size_t)width * height * 4), *row = malloc((size_t)width * 4);
    if (!rgba || !row) {
        free(rgba);
        free(row);
        return;
    }
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(from->x * EFB_SCALE, (EFB_HEIGHT - from->y - from->height) * EFB_SCALE, width, height, GL_RGBA,
                 GL_UNSIGNED_BYTE, rgba);
    for (int y = 0; y < height / 2; y++) {
        uint8_t *top = rgba + (size_t)y * width * 4, *bottom = rgba + (size_t)(height - 1 - y) * width * 4;
        memcpy(row, top, (size_t)width * 4);
        memcpy(top, bottom, (size_t)width * 4);
        memcpy(bottom, row, (size_t)width * 4);
    }
    gx_shot_write(rgba, width, height);
    free(rgba);
    free(row);
}

#ifdef __EMSCRIPTEN__
// With WII_RECOMP_FRAME_LOG set, says once a second where the graphics thread spent its time.
static double web_present_ms, web_read_ms, web_report_at;
static int web_frames, web_reads;
static void web_report(void)
{
    if (!getenv("WII_RECOMP_FRAME_LOG")) return;
    double now = emscripten_get_now();
    if (now - web_report_at < 1000) return;
    fprintf(stderr, "web: %d frames, present %.0f ms, %d readbacks %.0f ms, in %.0f ms\n", web_frames, web_present_ms,
            web_reads, web_read_ms, now - web_report_at);
    web_frames = web_reads = 0, web_present_ms = web_read_ms = 0, web_report_at = now;
}
#endif

static void present(const GxRectangle *from)
{
    FORGET_SCISSOR();
#ifdef __EMSCRIPTEN__
    double began = emscripten_get_now();
    // The last picture goes to the page now, a frame late: sending it waits for the graphics process to
    // finish drawing it, and by now it has, where right after the draw the game's thread would sit there.
    static int picture_waiting;
    if (picture_waiting) web_gl_show();
    picture_waiting = 0;
#endif
    int window_width, window_height;
    window_size(&window_width, &window_height);
    glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, efb);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
#ifdef __EMSCRIPTEN__
    // Chrome (and other browsers built on its engine) clears the window's picture by itself after each
    // transferToImageBitmap(), but only when the next clear or draw comes, and a blit is neither: that
    // late clear then wipes the blitted picture and every frame goes out black. Clearing here first
    // spends the pending clear before the blit.
    GLboolean colors[4];
    glGetBooleanv(GL_COLOR_WRITEMASK, colors);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClear(GL_COLOR_BUFFER_BIT);
#endif
    glBlitFramebuffer(from->x * EFB_SCALE, (EFB_HEIGHT - from->y - from->height) * EFB_SCALE,
                      (from->x + from->width) * EFB_SCALE, (EFB_HEIGHT - from->y) * EFB_SCALE, 0, 0, window_width,
                      window_height, GL_COLOR_BUFFER_BIT, GL_LINEAR);
#ifdef __EMSCRIPTEN__
    glColorMask(colors[0], colors[1], colors[2], colors[3]);
#endif
    if (gx_shot_wanted()) shot(from);
#ifdef __EMSCRIPTEN__
    glFlush();
    picture_waiting = 1;
    web_present_ms += emscripten_get_now() - began, web_frames++;
    web_report();
#else
    glfwSwapBuffers(window_handle());
#endif
    window_refresh_size();
    glBindFramebuffer(GL_FRAMEBUFFER, efb);
}

// Reading back. OpenGL waits for the card on each read, so every ticket is ready at
// once. Copies' textures hold their top row first; the picture holds its bottom row first.
enum { READ_SLOTS = 8 };
static struct {
    unsigned ticket;
    int width, height;
    uint8_t *pixels;
    size_t size;
} reads[READ_SLOTS];
static unsigned next_ticket = 1;

static int read_slot(int width, int height)
{
    int slot = (int)(next_ticket % READ_SLOTS);
    size_t bytes = (size_t)width * (size_t)height * 4;
    if (bytes > reads[slot].size) reads[slot].pixels = realloc(reads[slot].pixels, reads[slot].size = bytes);
    reads[slot].ticket = next_ticket++;
    reads[slot].width = width, reads[slot].height = height;
    return slot;
}

static unsigned read_texture(GxTexture *t, int width, int height, int smooth)
{
    (void)width, (void)height, (void)smooth; // Read whole: gx_copy.c picks each texel's pixels.
    if (!t->width || !t->height) return 0;
    int slot = read_slot(t->width, t->height);
#ifdef __EMSCRIPTEN__
    // shortcut: WebGL 2 can't read a texture back directly, nor depth at all; a copy's colors go through
    // a framebuffer, and depth reads say they can't be done (gx_copy.c then keeps the game's own memory).
    if (t->depth) {
        debug_unsupported("efb.depth_readback_web", "reading depth back on WebGL", 0);
        return 0;
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, copy_framebuffer);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->name, 0);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    double began = emscripten_get_now();
    glReadPixels(0, 0, t->width, t->height, GL_RGBA, GL_UNSIGNED_BYTE, reads[slot].pixels);
    web_read_ms += emscripten_get_now() - began, web_reads++;
    glBindFramebuffer(GL_FRAMEBUFFER, efb);
#else
    glActiveTexture(GL_TEXTURE0 + SETUP_UNIT);
    glBindTexture(GL_TEXTURE_2D, t->name);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    if (t->depth)
        glGetTexImage(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT, GL_FLOAT, reads[slot].pixels);
    else
        glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, reads[slot].pixels);
#endif
    return reads[slot].ticket;
}

// The picture is read at its own size, then each of the game's pixels takes the one at its middle.
static unsigned read_picture(int depth, const GxRectangle *area)
{
    static uint8_t *whole;
    static size_t whole_size;
    if (area->width <= 0 || area->height <= 0 || area->x < 0 || area->y < 0 || area->x + area->width > EFB_WIDTH ||
        area->y + area->height > EFB_HEIGHT)
        return 0;
#ifdef __EMSCRIPTEN__
    if (depth) { // shortcut: WebGL 2 can't read depth; the game's peeks at it get no answer, as above.
        debug_unsupported("efb.depth_readback_web", "reading depth back on WebGL", 0);
        return 0;
    }
#endif
    int left = area->x * EFB_SCALE, bottom = (EFB_HEIGHT - area->y - area->height) * EFB_SCALE;
    int width = (area->x + area->width) * EFB_SCALE - left, height = (EFB_HEIGHT - area->y) * EFB_SCALE - bottom;
    size_t bytes = (size_t)width * (size_t)height * 4;
    if (bytes > whole_size) whole = realloc(whole, whole_size = bytes);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, efb);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
#ifdef __EMSCRIPTEN__
    double began = emscripten_get_now();
#endif
    if (depth)
        glReadPixels(left, bottom, width, height, GL_DEPTH_COMPONENT, GL_FLOAT, whole);
    else
        glReadPixels(left, bottom, width, height, GL_RGBA, GL_UNSIGNED_BYTE, whole);
#ifdef __EMSCRIPTEN__
    web_read_ms += emscripten_get_now() - began, web_reads++;
#endif
    int slot = read_slot(area->width, area->height);
    for (int y = 0; y < area->height; y++) {
        int from_y = height - 1 - (int)(((int64_t)y * 2 + 1) * height / (area->height * 2));
        for (int x = 0; x < area->width; x++) {
            int from_x = (int)(((int64_t)x * 2 + 1) * width / (area->width * 2));
            memcpy(reads[slot].pixels + ((size_t)y * area->width + x) * 4,
                   whole + ((size_t)from_y * width + from_x) * 4, 4);
        }
    }
    return reads[slot].ticket;
}

static int read_ready(unsigned ticket)
{
    return reads[ticket % READ_SLOTS].ticket == ticket;
}

static const void *read_finish(unsigned ticket, int *width, int *height)
{
    int slot = (int)(ticket % READ_SLOTS);
    if (reads[slot].ticket != ticket) return 0;
    *width = reads[slot].width, *height = reads[slot].height;
    return reads[slot].pixels;
}

// A poke clears the pixels covering the game's ones, with everything a clear follows put back after.
static void poke(int depth, int x, int y, int pixels, uint32_t rgba, float depth_value)
{
    FORGET_STATE(), FORGET_SCISSOR(); // Put back below, but not through the caches.
    GLboolean colors[4], depth_mask, scissor_on = glIsEnabled(GL_SCISSOR_TEST);
    GLint scissor_box[4];
    glGetBooleanv(GL_COLOR_WRITEMASK, colors);
    glGetBooleanv(GL_DEPTH_WRITEMASK, &depth_mask);
    glGetIntegerv(GL_SCISSOR_BOX, scissor_box);
    glBindFramebuffer(GL_FRAMEBUFFER, efb);
    glEnable(GL_SCISSOR_TEST);
    int left = x * EFB_SCALE, bottom = (EFB_HEIGHT - y - 1) * EFB_SCALE;
    glScissor(left, bottom, (x + pixels) * EFB_SCALE - left, (EFB_HEIGHT - y) * EFB_SCALE - bottom);
    if (depth) {
        glDepthMask(GL_TRUE);
        glClearDepth(depth_value);
        glClear(GL_DEPTH_BUFFER_BIT);
    } else {
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearColor((rgba & 255) / 255.0f, ((rgba >> 8) & 255) / 255.0f, ((rgba >> 16) & 255) / 255.0f,
                     (rgba >> 24) / 255.0f);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    glColorMask(colors[0], colors[1], colors[2], colors[3]);
    glDepthMask(depth_mask);
    glScissor(scissor_box[0], scissor_box[1], scissor_box[2], scissor_box[3]);
    if (!scissor_on) glDisable(GL_SCISSOR_TEST);
}

const GxBackend gx_backend_opengl = {
    .name = "opengl",
    .window_prepare = window_prepare,
    .window_ready = window_ready,
    .start = start,
    .stage_compile = stage_compile,
    .shader_link = shader_link,
    .shader_use = shader_use,
    .constants_send = constants_send,
    .render_state = render_state,
    .viewport = viewport,
    .scissor = set_scissor,
    .texture_create = texture_create,
    .texture_upload = texture_upload,
    .texture_bind = texture_bind,
    .vertices_send = vertices_send,
    .draw = draw,
    .clear = clear,
    .copy_color = copy_color,
    .copy_depth = copy_depth,
    .present = present,
    .read_texture = read_texture,
    .read_picture = read_picture,
    .read_ready = read_ready,
    .read_finish = read_finish,
    .poke = poke,
};
