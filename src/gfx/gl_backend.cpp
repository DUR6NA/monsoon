// OpenGL 3.3 core / OpenGL ES 3.0 backend with a minimal function loader.
#include <SDL3/SDL_video.h>

#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <string>

#include "base/log.hpp"
#include "gfx/backend.hpp"
#include "gfx/shaders/generated/shaders_glsl.h"

#if defined(_WIN32)
#define MN_GLAPI __stdcall
#else
#define MN_GLAPI
#endif

namespace mn::gfx::detail {

namespace {

using GLenum = unsigned int;
using GLuint = unsigned int;
using GLint = int;
using GLsizei = int;
using GLboolean = unsigned char;
using GLfloat = float;
using GLbitfield = unsigned int;
using GLchar = char;
using GLubyte = unsigned char;
using GLsizeiptr = std::ptrdiff_t;
using GLintptr = std::ptrdiff_t;

constexpr GLenum GL_NO_ERROR = 0;
constexpr GLenum GL_TRIANGLES = 0x0004;
constexpr GLenum GL_UNSIGNED_BYTE = 0x1401;
constexpr GLenum GL_UNSIGNED_SHORT = 0x1403;
constexpr GLenum GL_UNSIGNED_INT = 0x1405;
constexpr GLenum GL_FLOAT = 0x1406;
constexpr GLenum GL_BLEND = 0x0BE2;
constexpr GLenum GL_DEPTH_TEST = 0x0B71;
constexpr GLenum GL_CULL_FACE = 0x0B44;
constexpr GLenum GL_SCISSOR_TEST = 0x0C11;
constexpr GLenum GL_DITHER = 0x0BD0;
constexpr GLenum GL_FRAMEBUFFER_SRGB = 0x8DB9;
constexpr GLenum GL_ONE = 1;
constexpr GLenum GL_ONE_MINUS_SRC_ALPHA = 0x0303;
constexpr GLbitfield GL_COLOR_BUFFER_BIT = 0x4000;
constexpr GLenum GL_TEXTURE_2D = 0x0DE1;
constexpr GLenum GL_TEXTURE0 = 0x84C0;
constexpr GLenum GL_TEXTURE_MIN_FILTER = 0x2801;
constexpr GLenum GL_TEXTURE_MAG_FILTER = 0x2800;
constexpr GLenum GL_TEXTURE_WRAP_S = 0x2802;
constexpr GLenum GL_TEXTURE_WRAP_T = 0x2803;
constexpr GLenum GL_TEXTURE_MAX_LEVEL = 0x813D;
constexpr GLint GL_LINEAR = 0x2601;
constexpr GLint GL_CLAMP_TO_EDGE = 0x812F;
constexpr GLenum GL_R8 = 0x8229;
constexpr GLenum GL_RED = 0x1903;
constexpr GLenum GL_RGBA = 0x1908;
constexpr GLenum GL_RGBA8 = 0x8058;
constexpr GLenum GL_UNPACK_ALIGNMENT = 0x0CF5;
constexpr GLenum GL_PACK_ALIGNMENT = 0x0D05;
constexpr GLenum GL_UNPACK_ROW_LENGTH = 0x0CF2;
constexpr GLenum GL_ARRAY_BUFFER = 0x8892;
constexpr GLenum GL_ELEMENT_ARRAY_BUFFER = 0x8893;
constexpr GLenum GL_STREAM_DRAW = 0x88E0;
constexpr GLenum GL_VERTEX_SHADER = 0x8B31;
constexpr GLenum GL_FRAGMENT_SHADER = 0x8B30;
constexpr GLenum GL_COMPILE_STATUS = 0x8B81;
constexpr GLenum GL_LINK_STATUS = 0x8B82;
constexpr GLenum GL_INFO_LOG_LENGTH = 0x8B84;
constexpr GLenum GL_FRAMEBUFFER = 0x8D40;
constexpr GLenum GL_COLOR_ATTACHMENT0 = 0x8CE0;
constexpr GLenum GL_FRAMEBUFFER_COMPLETE = 0x8CD5;
constexpr GLenum GL_VENDOR = 0x1F00;
constexpr GLenum GL_RENDERER = 0x1F01;
constexpr GLenum GL_VERSION = 0x1F02;

// X-macro list of every GL entry point used: name, return type, parameters.
#define MN_GL_FUNCS(X)                                                                         \
    X(glGetString, const GLubyte*, (GLenum))                                                   \
    X(glGetError, GLenum, ())                                                                  \
    X(glViewport, void, (GLint, GLint, GLsizei, GLsizei))                                      \
    X(glClearColor, void, (GLfloat, GLfloat, GLfloat, GLfloat))                                \
    X(glClear, void, (GLbitfield))                                                             \
    X(glEnable, void, (GLenum))                                                                \
    X(glDisable, void, (GLenum))                                                               \
    X(glBlendFunc, void, (GLenum, GLenum))                                                     \
    X(glPixelStorei, void, (GLenum, GLint))                                                    \
    X(glReadPixels, void, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void*))             \
    X(glFinish, void, ())                                                                      \
    X(glGenTextures, void, (GLsizei, GLuint*))                                                 \
    X(glDeleteTextures, void, (GLsizei, const GLuint*))                                        \
    X(glBindTexture, void, (GLenum, GLuint))                                                   \
    X(glTexImage2D, void, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void*)) \
    X(glTexSubImage2D, void, (GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void*)) \
    X(glTexParameteri, void, (GLenum, GLenum, GLint))                                          \
    X(glActiveTexture, void, (GLenum))                                                         \
    X(glCreateShader, GLuint, (GLenum))                                                        \
    X(glShaderSource, void, (GLuint, GLsizei, const GLchar* const*, const GLint*))             \
    X(glCompileShader, void, (GLuint))                                                         \
    X(glGetShaderiv, void, (GLuint, GLenum, GLint*))                                           \
    X(glGetShaderInfoLog, void, (GLuint, GLsizei, GLsizei*, GLchar*))                          \
    X(glDeleteShader, void, (GLuint))                                                          \
    X(glCreateProgram, GLuint, ())                                                             \
    X(glAttachShader, void, (GLuint, GLuint))                                                  \
    X(glLinkProgram, void, (GLuint))                                                           \
    X(glGetProgramiv, void, (GLuint, GLenum, GLint*))                                          \
    X(glGetProgramInfoLog, void, (GLuint, GLsizei, GLsizei*, GLchar*))                         \
    X(glDeleteProgram, void, (GLuint))                                                         \
    X(glUseProgram, void, (GLuint))                                                            \
    X(glGetUniformLocation, GLint, (GLuint, const GLchar*))                                    \
    X(glUniform1i, void, (GLint, GLint))                                                       \
    X(glUniform4f, void, (GLint, GLfloat, GLfloat, GLfloat, GLfloat))                          \
    X(glGenVertexArrays, void, (GLsizei, GLuint*))                                             \
    X(glDeleteVertexArrays, void, (GLsizei, const GLuint*))                                    \
    X(glBindVertexArray, void, (GLuint))                                                       \
    X(glGenBuffers, void, (GLsizei, GLuint*))                                                  \
    X(glDeleteBuffers, void, (GLsizei, const GLuint*))                                         \
    X(glBindBuffer, void, (GLenum, GLuint))                                                    \
    X(glBufferData, void, (GLenum, GLsizeiptr, const void*, GLenum))                           \
    X(glBufferSubData, void, (GLenum, GLintptr, GLsizeiptr, const void*))                      \
    X(glEnableVertexAttribArray, void, (GLuint))                                               \
    X(glVertexAttribPointer, void, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void*))   \
    X(glVertexAttribIPointer, void, (GLuint, GLint, GLenum, GLsizei, const void*))             \
    X(glVertexAttribDivisor, void, (GLuint, GLuint))                                           \
    X(glDrawArraysInstanced, void, (GLenum, GLint, GLsizei, GLsizei))                          \
    X(glDrawElements, void, (GLenum, GLsizei, GLenum, const void*))                            \
    X(glGenFramebuffers, void, (GLsizei, GLuint*))                                             \
    X(glDeleteFramebuffers, void, (GLsizei, const GLuint*))                                    \
    X(glBindFramebuffer, void, (GLenum, GLuint))                                               \
    X(glFramebufferTexture2D, void, (GLenum, GLenum, GLenum, GLuint, GLint))                   \
    X(glCheckFramebufferStatus, GLenum, (GLenum))

struct GlFuncs {
#define MN_GL_DECL(name, ret, args) ret(MN_GLAPI* name) args = nullptr;
    MN_GL_FUNCS(MN_GL_DECL)
#undef MN_GL_DECL

    bool load() {
        bool ok = true;
#define MN_GL_LOAD(name, ret, args)                                                    \
    name = reinterpret_cast<ret(MN_GLAPI*) args>(SDL_GL_GetProcAddress(#name));        \
    if (!name) {                                                                       \
        MN_WARN("gfx", "OpenGL function {} is missing", #name);                        \
        ok = false;                                                                    \
    }
        MN_GL_FUNCS(MN_GL_LOAD)
#undef MN_GL_LOAD
        return ok;
    }
};

struct AttribSpec {
    GLuint loc;
    GLint size;
    GLenum type;
    bool normalized;
    bool integer;
    u32 offset;
};

constexpr AttribSpec kQuadAttribs[] = {
    {0, 4, GL_FLOAT, false, false, u32(offsetof(QuadInstance, rect))},
    {1, 4, GL_FLOAT, false, false, u32(offsetof(QuadInstance, radii))},
    {2, 4, GL_FLOAT, false, false, u32(offsetof(QuadInstance, geom))},
    {3, 4, GL_UNSIGNED_BYTE, true, false, u32(offsetof(QuadInstance, colors))},
    {4, 4, GL_UNSIGNED_BYTE, true, false, u32(offsetof(QuadInstance, colors) + 4)},
    {5, 4, GL_UNSIGNED_BYTE, true, false, u32(offsetof(QuadInstance, colors) + 8)},
    {6, 4, GL_UNSIGNED_BYTE, true, false, u32(offsetof(QuadInstance, colors) + 12)},
    {7, 4, GL_UNSIGNED_BYTE, true, false, u32(offsetof(QuadInstance, stops))},
    {8, 4, GL_UNSIGNED_BYTE, true, false, u32(offsetof(QuadInstance, border_color))},
    {9, 2, GL_FLOAT, false, false, u32(offsetof(QuadInstance, param))},
    {10, 4, GL_UNSIGNED_SHORT, false, true, u32(offsetof(QuadInstance, clip))},
    {11, 1, GL_UNSIGNED_INT, false, true, u32(offsetof(QuadInstance, flags))},
};

constexpr AttribSpec kMeshAttribs[] = {
    {0, 2, GL_FLOAT, false, false, u32(offsetof(MeshVertex, pos))},
    {1, 4, GL_FLOAT, false, false, u32(offsetof(MeshVertex, edge))},
    {2, 4, GL_FLOAT, false, false, u32(offsetof(MeshVertex, geom))},
    {3, 4, GL_UNSIGNED_BYTE, true, false, u32(offsetof(MeshVertex, colors))},
    {4, 4, GL_UNSIGNED_BYTE, true, false, u32(offsetof(MeshVertex, colors) + 4)},
    {5, 4, GL_UNSIGNED_BYTE, true, false, u32(offsetof(MeshVertex, colors) + 8)},
    {6, 4, GL_UNSIGNED_BYTE, true, false, u32(offsetof(MeshVertex, colors) + 12)},
    {7, 4, GL_UNSIGNED_BYTE, true, false, u32(offsetof(MeshVertex, stops))},
    {8, 4, GL_UNSIGNED_SHORT, false, true, u32(offsetof(MeshVertex, clip))},
    {9, 1, GL_FLOAT, false, false, u32(offsetof(MeshVertex, clip_radius))},
    {10, 1, GL_UNSIGNED_INT, false, true, u32(offsetof(MeshVertex, flags))},
};

class GlRenderer final : public Renderer {
public:
    explicit GlRenderer(SDL_Window* w) : Renderer(w) {}
    ~GlRenderer() override { destroy_context(); }

    bool init() { return init_context(); }

    bool begin_frame() override;
    void render(const DrawList& list, Color clear) override;
    void end_frame() override;
    void set_vsync(bool on) override;
    BackendInfo info() const override { return info_; }
    bool capture_rgba(std::vector<u8>& rgba, int& width, int& height) override;
    bool reset_device() override;

protected:
    bool gpu_create_texture(Texture& t) override;
    void gpu_destroy_texture(Texture& t) override;

private:
    bool init_context();
    bool init_objects();
    void destroy_context();
    GLuint compile(GLenum stage, const char* body);
    GLuint link(const char* vs, const char* fs);
    void set_attribs(const AttribSpec* specs, size_t n, GLsizei stride, size_t base, bool instanced);
    void upload_buffer(GLenum target, GLuint buf, size_t& cap, const void* data, size_t bytes);
    void upload_textures();
    void draw_batches(int w, int h);
    bool make_current();

    SDL_GLContext ctx_ = nullptr;
    GlFuncs gl_;
    bool es_ = false;
    GLuint quad_prog_ = 0, mesh_prog_ = 0;
    GLint quad_vp_ = -1, mesh_vp_ = -1;
    GLuint quad_vao_ = 0, mesh_vao_ = 0;
    GLuint inst_vbo_ = 0, vert_vbo_ = 0, ibo_ = 0;
    size_t inst_cap_ = 0, vert_cap_ = 0, idx_cap_ = 0;
    GLuint white_ = 0;
    GLuint fbo_ = 0, fbo_tex_ = 0;
    int fbo_w_ = 0, fbo_h_ = 0;

    bool in_frame_ = false;
    int frame_w_ = 0, frame_h_ = 0;
    std::vector<Batch> last_batches_;
    Color last_clear_;
    int last_w_ = 0, last_h_ = 0;
    bool have_last_ = false;
    bool vsync_ = true;
    BackendInfo info_;
};

bool GlRenderer::make_current() {
    return ctx_ && SDL_GL_GetCurrentContext() == ctx_ ? true : SDL_GL_MakeCurrent(window_, ctx_);
}

bool GlRenderer::init_context() {
    // Desktop GL 3.3 core first, then OpenGL ES 3.0.
    struct Attempt {
        int profile, major, minor;
    };
    const Attempt attempts[] = {{SDL_GL_CONTEXT_PROFILE_CORE, 3, 3}, {SDL_GL_CONTEXT_PROFILE_ES, 3, 0}};
    // MONSOON_GL_ES=1 skips desktop GL (exercises the GLES path on desktops).
    const char* force_es = std::getenv("MONSOON_GL_ES");
    const bool only_es = force_es && force_es[0] == '1';
    for (const Attempt& a : attempts) {
        if (only_es && a.profile != SDL_GL_CONTEXT_PROFILE_ES) continue;
        SDL_GL_ResetAttributes();
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, a.profile);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, a.major);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, a.minor);
        SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
        ctx_ = SDL_GL_CreateContext(window_);
        if (ctx_) {
            es_ = a.profile == SDL_GL_CONTEXT_PROFILE_ES;
            break;
        }
        MN_WARN("gfx", "OpenGL {}{}.{} context: {}", a.profile == SDL_GL_CONTEXT_PROFILE_ES ? "ES " : "",
                a.major, a.minor, SDL_GetError());
    }
    if (!ctx_) return false;
    if (!SDL_GL_MakeCurrent(window_, ctx_) || !gl_.load() || !init_objects()) {
        destroy_context();
        return false;
    }
    SDL_GL_SetSwapInterval(vsync_ ? 1 : 0);
    auto str = [&](GLenum e) {
        const GLubyte* s = gl_.glGetString(e);
        return s ? std::string(reinterpret_cast<const char*>(s)) : std::string();
    };
    info_.backend = Backend::opengl;
    info_.api = es_ ? "OpenGL ES 3.0" : "OpenGL 3.3";
    info_.device = str(GL_RENDERER);
    info_.driver = str(GL_VENDOR) + " " + str(GL_VERSION);
    MN_INFO("gfx", "renderer: {} on {} ({})", info_.api, info_.device, info_.driver);
    return true;
}

GLuint GlRenderer::compile(GLenum stage, const char* body) {
    const char* header = es_ ? "#version 300 es\nprecision highp float;\nprecision highp int;\n"
                               "precision highp sampler2D;\n"
                             : "#version 330 core\n";
    const char* src[2] = {header, body};
    GLuint s = gl_.glCreateShader(stage);
    gl_.glShaderSource(s, 2, src, nullptr);
    gl_.glCompileShader(s);
    GLint ok = 0;
    gl_.glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        GLint len = 0;
        gl_.glGetShaderiv(s, GL_INFO_LOG_LENGTH, &len);
        std::string log(size_t(len > 1 ? len : 1), '\0');
        gl_.glGetShaderInfoLog(s, len, nullptr, log.data());
        MN_ERROR("gfx", "GLSL compile error: {}", log);
        gl_.glDeleteShader(s);
        return 0;
    }
    return s;
}

GLuint GlRenderer::link(const char* vs_src, const char* fs_src) {
    GLuint vs = compile(GL_VERTEX_SHADER, vs_src);
    GLuint fs = compile(GL_FRAGMENT_SHADER, fs_src);
    if (!vs || !fs) {
        if (vs) gl_.glDeleteShader(vs);
        if (fs) gl_.glDeleteShader(fs);
        return 0;
    }
    GLuint p = gl_.glCreateProgram();
    gl_.glAttachShader(p, vs);
    gl_.glAttachShader(p, fs);
    gl_.glLinkProgram(p);
    gl_.glDeleteShader(vs);
    gl_.glDeleteShader(fs);
    GLint ok = 0;
    gl_.glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        GLint len = 0;
        gl_.glGetProgramiv(p, GL_INFO_LOG_LENGTH, &len);
        std::string log(size_t(len > 1 ? len : 1), '\0');
        gl_.glGetProgramInfoLog(p, len, nullptr, log.data());
        MN_ERROR("gfx", "GLSL link error: {}", log);
        gl_.glDeleteProgram(p);
        return 0;
    }
    return p;
}

void GlRenderer::set_attribs(const AttribSpec* specs, size_t n, GLsizei stride, size_t base,
                             bool instanced) {
    for (size_t i = 0; i < n; ++i) {
        const AttribSpec& a = specs[i];
        const void* ptr = reinterpret_cast<const void*>(base + a.offset);
        if (a.integer)
            gl_.glVertexAttribIPointer(a.loc, a.size, a.type, stride, ptr);
        else
            gl_.glVertexAttribPointer(a.loc, a.size, a.type, a.normalized ? 1 : 0, stride, ptr);
        if (instanced) gl_.glVertexAttribDivisor(a.loc, 1);
    }
}

bool GlRenderer::init_objects() {
    quad_prog_ = link(k_quad_vs_glsl, k_quad_fs_glsl);
    mesh_prog_ = link(k_mesh_vs_glsl, k_mesh_fs_glsl);
    if (!quad_prog_ || !mesh_prog_) return false;
    quad_vp_ = gl_.glGetUniformLocation(quad_prog_, "u_viewport");
    mesh_vp_ = gl_.glGetUniformLocation(mesh_prog_, "u_viewport");
    gl_.glUseProgram(quad_prog_);
    gl_.glUniform1i(gl_.glGetUniformLocation(quad_prog_, "u_tex"), 0);
    gl_.glUseProgram(0);

    gl_.glGenBuffers(1, &inst_vbo_);
    gl_.glGenBuffers(1, &vert_vbo_);
    gl_.glGenBuffers(1, &ibo_);

    gl_.glGenVertexArrays(1, &quad_vao_);
    gl_.glBindVertexArray(quad_vao_);
    gl_.glBindBuffer(GL_ARRAY_BUFFER, inst_vbo_);
    for (const AttribSpec& a : kQuadAttribs) gl_.glEnableVertexAttribArray(a.loc);
    set_attribs(kQuadAttribs, std::size(kQuadAttribs), GLsizei(sizeof(QuadInstance)), 0, true);

    gl_.glGenVertexArrays(1, &mesh_vao_);
    gl_.glBindVertexArray(mesh_vao_);
    gl_.glBindBuffer(GL_ARRAY_BUFFER, vert_vbo_);
    gl_.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo_);
    for (const AttribSpec& a : kMeshAttribs) gl_.glEnableVertexAttribArray(a.loc);
    set_attribs(kMeshAttribs, std::size(kMeshAttribs), GLsizei(sizeof(MeshVertex)), 0, false);
    gl_.glBindVertexArray(0);
    inst_cap_ = vert_cap_ = idx_cap_ = 0;

    const u8 white[4] = {255, 255, 255, 255};
    gl_.glGenTextures(1, &white_);
    gl_.glBindTexture(GL_TEXTURE_2D, white_);
    gl_.glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    gl_.glTexImage2D(GL_TEXTURE_2D, 0, GLint(GL_RGBA8), 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
    gl_.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);

    bool tex_ok = true;
    for_each_texture([&](Texture& t) {
        t.gl = 0;
        if (!gpu_create_texture(t)) tex_ok = false;
        t.dirty = {0, 0, t.w, t.h};
        t.has_dirty = true;
    });
    GLenum err = gl_.glGetError();
    if (err != GL_NO_ERROR) MN_WARN("gfx", "OpenGL error 0x{:x} during setup", err);
    return tex_ok;
}

void GlRenderer::destroy_context() {
    if (!ctx_) return;
    if (make_current()) {
        for_each_texture([&](Texture& t) {
            if (t.gl) gl_.glDeleteTextures(1, &t.gl);
            t.gl = 0;
        });
        if (gl_.glDeleteProgram) {
            if (quad_prog_) gl_.glDeleteProgram(quad_prog_);
            if (mesh_prog_) gl_.glDeleteProgram(mesh_prog_);
            if (quad_vao_) gl_.glDeleteVertexArrays(1, &quad_vao_);
            if (mesh_vao_) gl_.glDeleteVertexArrays(1, &mesh_vao_);
            GLuint bufs[3] = {inst_vbo_, vert_vbo_, ibo_};
            gl_.glDeleteBuffers(3, bufs);
            if (white_) gl_.glDeleteTextures(1, &white_);
            if (fbo_) gl_.glDeleteFramebuffers(1, &fbo_);
            if (fbo_tex_) gl_.glDeleteTextures(1, &fbo_tex_);
        }
    }
    quad_prog_ = mesh_prog_ = quad_vao_ = mesh_vao_ = inst_vbo_ = vert_vbo_ = ibo_ = 0;
    white_ = fbo_ = fbo_tex_ = 0;
    fbo_w_ = fbo_h_ = 0;
    have_last_ = false;
    SDL_GL_MakeCurrent(window_, nullptr);
    SDL_GL_DestroyContext(ctx_);
    ctx_ = nullptr;
}

bool GlRenderer::reset_device() {
    MN_WARN("gfx", "recreating OpenGL context");
    destroy_context();
    return init_context();
}

void GlRenderer::set_vsync(bool on) {
    vsync_ = on;
    if (make_current()) SDL_GL_SetSwapInterval(on ? 1 : 0);
}

// ---------------------------------------------------------------------------
// Textures

bool GlRenderer::gpu_create_texture(Texture& t) {
    if (!ctx_ || !make_current()) return true;  // created with the context
    gl_.glGenTextures(1, &t.gl);
    gl_.glBindTexture(GL_TEXTURE_2D, t.gl);
    const bool r8 = t.format == TextureFormat::r8;
    gl_.glTexImage2D(GL_TEXTURE_2D, 0, GLint(r8 ? GL_R8 : GL_RGBA8), t.w, t.h, 0, r8 ? GL_RED : GL_RGBA,
                     GL_UNSIGNED_BYTE, nullptr);
    gl_.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    gl_.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    gl_.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    gl_.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    gl_.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    if (gl_.glGetError() != GL_NO_ERROR) {
        MN_ERROR("gfx", "glTexImage2D {}x{} failed", t.w, t.h);
        gl_.glDeleteTextures(1, &t.gl);
        t.gl = 0;
        return false;
    }
    return true;
}

void GlRenderer::gpu_destroy_texture(Texture& t) {
    if (t.gl && make_current()) gl_.glDeleteTextures(1, &t.gl);
    t.gl = 0;
}

void GlRenderer::upload_textures() {
    gl_.glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    for_each_dirty([&](Texture& t) {
        if (!t.gl) return;
        const int bpp = bytes_per_pixel(t.format);
        gl_.glBindTexture(GL_TEXTURE_2D, t.gl);
        gl_.glPixelStorei(GL_UNPACK_ROW_LENGTH, t.w);
        const u8* src = t.shadow.data() + (size_t(t.dirty.y) * size_t(t.w) + size_t(t.dirty.x)) * size_t(bpp);
        gl_.glTexSubImage2D(GL_TEXTURE_2D, 0, t.dirty.x, t.dirty.y, t.dirty.w, t.dirty.h,
                            t.format == TextureFormat::r8 ? GL_RED : GL_RGBA, GL_UNSIGNED_BYTE, src);
    });
    gl_.glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
}

// ---------------------------------------------------------------------------
// Frames

bool GlRenderer::begin_frame() {
    if (in_frame_) return true;
    if (!ctx_ && !reset_device()) return false;
    if (SDL_GetWindowFlags(window_) & SDL_WINDOW_MINIMIZED) return false;
    int pw = 0, ph = 0;
    SDL_GetWindowSizeInPixels(window_, &pw, &ph);
    if (pw <= 0 || ph <= 0) return false;
    if (!make_current()) {
        MN_ERROR("gfx", "SDL_GL_MakeCurrent failed: {}", SDL_GetError());
        return false;
    }
    frame_w_ = pw;
    frame_h_ = ph;
    in_frame_ = true;
    return true;
}

void GlRenderer::upload_buffer(GLenum target, GLuint buf, size_t& cap, const void* data, size_t bytes) {
    gl_.glBindBuffer(target, buf);
    if (bytes > cap) {
        size_t c = cap ? cap : 64 * 1024;
        while (c < bytes) c *= 2;
        cap = c;
    }
    // Orphan the previous contents so the driver never stalls on the GPU.
    gl_.glBufferData(target, GLsizeiptr(cap), nullptr, GL_STREAM_DRAW);
    gl_.glBufferSubData(target, 0, GLsizeiptr(bytes), data);
}

void GlRenderer::render(const DrawList& list, Color clear) {
    if (!in_frame_) return;
    upload_textures();
    const auto quads = list.quads();
    const auto verts = list.mesh_vertices();
    const auto idx = list.mesh_indices();
    gl_.glBindVertexArray(0);
    if (!quads.empty()) upload_buffer(GL_ARRAY_BUFFER, inst_vbo_, inst_cap_, quads.data(), quads.size_bytes());
    if (!verts.empty()) upload_buffer(GL_ARRAY_BUFFER, vert_vbo_, vert_cap_, verts.data(), verts.size_bytes());
    if (!idx.empty()) {
        // The element buffer binding is VAO state: upload through the mesh VAO.
        gl_.glBindVertexArray(mesh_vao_);
        upload_buffer(GL_ELEMENT_ARRAY_BUFFER, ibo_, idx_cap_, idx.data(), idx.size_bytes());
        gl_.glBindVertexArray(0);
    }
    const auto batches = list.batches();
    last_batches_.assign(batches.begin(), batches.end());
    last_clear_ = clear;
    last_w_ = frame_w_;
    last_h_ = frame_h_;
    have_last_ = true;

    gl_.glBindFramebuffer(GL_FRAMEBUFFER, 0);
    gl_.glClearColor(clear.r / 255.0f, clear.g / 255.0f, clear.b / 255.0f, clear.a / 255.0f);
    gl_.glViewport(0, 0, frame_w_, frame_h_);
    gl_.glClear(GL_COLOR_BUFFER_BIT);
    draw_batches(frame_w_, frame_h_);
}

void GlRenderer::draw_batches(int w, int h) {
    gl_.glDisable(GL_DEPTH_TEST);
    gl_.glDisable(GL_CULL_FACE);
    gl_.glDisable(GL_SCISSOR_TEST);
    gl_.glDisable(GL_DITHER);
    if (!es_) gl_.glDisable(GL_FRAMEBUFFER_SRGB);
    gl_.glEnable(GL_BLEND);
    gl_.glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    gl_.glActiveTexture(GL_TEXTURE0);
    GLuint bound = 0;
    for (const Batch& b : last_batches_) {
        if (b.count == 0) continue;
        if (b.kind == Batch::Kind::quads) {
            if (bound != quad_prog_) {
                gl_.glUseProgram(quad_prog_);
                gl_.glUniform4f(quad_vp_, float(w), float(h), 0, 0);
                gl_.glBindVertexArray(quad_vao_);
                gl_.glBindBuffer(GL_ARRAY_BUFFER, inst_vbo_);
                bound = quad_prog_;
            }
            // GL 3.3 / ES 3.0 have no base instance: rebase the instance attributes.
            set_attribs(kQuadAttribs, std::size(kQuadAttribs), GLsizei(sizeof(QuadInstance)),
                        size_t(b.first) * sizeof(QuadInstance), false);
            Texture* t = texture_for_batch(b.texture);
            gl_.glBindTexture(GL_TEXTURE_2D, (t && t->gl) ? t->gl : white_);
            gl_.glDrawArraysInstanced(GL_TRIANGLES, 0, 6, GLsizei(b.count));
        } else {
            if (bound != mesh_prog_) {
                gl_.glUseProgram(mesh_prog_);
                gl_.glUniform4f(mesh_vp_, float(w), float(h), 0, 0);
                gl_.glBindVertexArray(mesh_vao_);
                bound = mesh_prog_;
            }
            gl_.glDrawElements(GL_TRIANGLES, GLsizei(b.count), GL_UNSIGNED_INT,
                               reinterpret_cast<const void*>(size_t(b.first) * sizeof(u32)));
        }
    }
    gl_.glBindVertexArray(0);
    gl_.glUseProgram(0);
}

void GlRenderer::end_frame() {
    if (!in_frame_) return;
    in_frame_ = false;
    SDL_GL_SwapWindow(window_);
}

bool GlRenderer::capture_rgba(std::vector<u8>& rgba, int& width, int& height) {
    if (in_frame_ || !have_last_ || last_w_ <= 0 || last_h_ <= 0 || !make_current()) return false;
    const int w = last_w_, h = last_h_;
    if (!fbo_ || fbo_w_ != w || fbo_h_ != h) {
        if (!fbo_) gl_.glGenFramebuffers(1, &fbo_);
        if (fbo_tex_) gl_.glDeleteTextures(1, &fbo_tex_);
        gl_.glGenTextures(1, &fbo_tex_);
        gl_.glBindTexture(GL_TEXTURE_2D, fbo_tex_);
        gl_.glTexImage2D(GL_TEXTURE_2D, 0, GLint(GL_RGBA8), w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        gl_.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
        gl_.glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
        gl_.glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, fbo_tex_, 0);
        if (gl_.glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            MN_ERROR("gfx", "capture framebuffer incomplete");
            gl_.glBindFramebuffer(GL_FRAMEBUFFER, 0);
            return false;
        }
        fbo_w_ = w;
        fbo_h_ = h;
    }
    gl_.glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
    gl_.glViewport(0, 0, w, h);
    gl_.glClearColor(last_clear_.r / 255.0f, last_clear_.g / 255.0f, last_clear_.b / 255.0f,
                     last_clear_.a / 255.0f);
    gl_.glClear(GL_COLOR_BUFFER_BIT);
    draw_batches(w, h);
    std::vector<u8> tmp(size_t(w) * size_t(h) * 4);
    gl_.glPixelStorei(GL_PACK_ALIGNMENT, 1);
    gl_.glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, tmp.data());
    gl_.glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (gl_.glGetError() != GL_NO_ERROR) return false;
    // GL rows are bottom-up.
    rgba.resize(tmp.size());
    const size_t row = size_t(w) * 4;
    for (int y = 0; y < h; ++y)
        std::memcpy(rgba.data() + size_t(y) * row, tmp.data() + size_t(h - 1 - y) * row, row);
    width = w;
    height = h;
    return true;
}

}  // namespace

std::unique_ptr<Renderer> create_gl_renderer(SDL_Window* window) {
    auto r = std::make_unique<GlRenderer>(window);
    if (!r->init()) return nullptr;
    return r;
}

}  // namespace mn::gfx::detail
