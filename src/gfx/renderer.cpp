#include "gfx/renderer.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string_view>

#include <SDL3/SDL_gpu.h>

#include "base/log.hpp"
#include "gfx/backend.hpp"
#include "gfx/png.hpp"

namespace mn::gfx {

namespace {

constexpr u32 kIndexBits = 20;
constexpr u32 kIndexMask = (1u << kIndexBits) - 1;
constexpr u32 kGenMask = (1u << (32 - kIndexBits)) - 1;
constexpr int kMaxTextureSize = 16384;

Backend env_backend() {
    const char* v = std::getenv("MONSOON_GFX_BACKEND");
    if (!v) return Backend::automatic;
    std::string_view s(v);
    if (s == "gl" || s == "opengl") return Backend::opengl;
    if (s == "gpu" || s == "sdl_gpu" || s == "d3d12" || s == "vulkan") return Backend::sdl_gpu;
    return Backend::automatic;
}

}  // namespace

const char* backend_name(Backend b) {
    switch (b) {
        case Backend::sdl_gpu: return "sdl_gpu";
        case Backend::opengl: return "opengl";
        default: return "automatic";
    }
}

Renderer::~Renderer() = default;

SDL_WindowFlags Renderer::required_window_flags(Backend b) {
    return b == Backend::opengl ? SDL_WINDOW_OPENGL : SDL_WindowFlags(0);
}

std::unique_ptr<Renderer> Renderer::create(SDL_Window* window, Backend pref) {
    if (!window) return nullptr;
    const bool gl_window = (SDL_GetWindowFlags(window) & SDL_WINDOW_OPENGL) != 0;
    if (pref == Backend::sdl_gpu || pref == Backend::automatic) {
        if (auto r = detail::create_sdl_gpu_renderer(window)) return r;
        if (pref == Backend::sdl_gpu) return nullptr;
    }
    if (!gl_window) {
        MN_ERROR("gfx", "OpenGL fallback needs a window created with SDL_WINDOW_OPENGL "
                        "(use create_window_and_renderer)");
        return nullptr;
    }
    return detail::create_gl_renderer(window);
}

WindowAndRenderer create_window_and_renderer(const char* title, int width, int height,
                                             SDL_WindowFlags flags, Backend pref) {
    WindowAndRenderer out;
    if (pref == Backend::automatic) pref = env_backend();
    if (pref != Backend::opengl) {
        if (SDL_GPUSupportsShaderFormats(SDL_GPU_SHADERFORMAT_DXIL | SDL_GPU_SHADERFORMAT_SPIRV, nullptr)) {
            SDL_Window* w = SDL_CreateWindow(title, width, height, flags & ~SDL_WindowFlags(SDL_WINDOW_OPENGL));
            if (!w) {
                MN_ERROR("gfx", "SDL_CreateWindow failed: {}", SDL_GetError());
                return out;
            }
            if (auto r = detail::create_sdl_gpu_renderer(w)) {
                out.window = w;
                out.renderer = std::move(r);
                return out;
            }
            SDL_DestroyWindow(w);
        } else {
            MN_INFO("gfx", "SDL_GPU is not supported on this system");
        }
        if (pref == Backend::sdl_gpu) return out;
        MN_INFO("gfx", "falling back to OpenGL");
    }
    SDL_Window* w = SDL_CreateWindow(title, width, height, flags | SDL_WINDOW_OPENGL);
    if (!w) {
        MN_ERROR("gfx", "SDL_CreateWindow (OpenGL) failed: {}", SDL_GetError());
        return out;
    }
    if (auto r = detail::create_gl_renderer(w)) {
        out.window = w;
        out.renderer = std::move(r);
        return out;
    }
    SDL_DestroyWindow(w);
    return out;
}

IRect Renderer::pixel_size() const {
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(window_, &w, &h);
    return {0, 0, w, h};
}

float Renderer::display_scale() const {
    float s = SDL_GetWindowDisplayScale(window_);
    return s > 0 ? s : 1.0f;
}

// ---------------------------------------------------------------------------
// Textures

Renderer::Texture* Renderer::lookup(TextureId id) {
    u32 idx = id & kIndexMask;
    if (idx == 0 || idx > textures_.size()) return nullptr;
    Texture& t = textures_[idx - 1];
    if (!t.alive || t.generation != (id >> kIndexBits)) return nullptr;
    return &t;
}

const Renderer::Texture* Renderer::lookup(TextureId id) const {
    return const_cast<Renderer*>(this)->lookup(id);
}

Renderer::Texture* Renderer::texture_for_batch(TextureId id) {
    return id ? lookup(id) : nullptr;
}

TextureId Renderer::create_texture(int width, int height, TextureFormat format) {
    if (width <= 0 || height <= 0 || width > kMaxTextureSize || height > kMaxTextureSize) {
        MN_ERROR("gfx", "invalid texture size {}x{}", width, height);
        return 0;
    }
    u32 idx;
    if (!free_slots_.empty()) {
        idx = free_slots_.back();
        free_slots_.pop_back();
    } else {
        if (textures_.size() >= kIndexMask) return 0;
        textures_.emplace_back();
        idx = u32(textures_.size() - 1);
    }
    Texture& t = textures_[idx];
    t.w = width;
    t.h = height;
    t.format = format;
    t.generation = (t.generation + 1) & kGenMask;
    t.alive = true;
    t.shadow.assign(size_t(width) * size_t(height) * size_t(detail::bytes_per_pixel(format)), 0);
    t.dirty = {0, 0, width, height};
    t.has_dirty = true;
    t.gpu = nullptr;
    t.gl = 0;
    if (!gpu_create_texture(t)) {
        t.alive = false;
        t.shadow = {};
        free_slots_.push_back(idx);
        return 0;
    }
    return ((t.generation & kGenMask) << kIndexBits) | (idx + 1);
}

void Renderer::update_texture(TextureId id, const IRect& region, const void* pixels, int stride) {
    Texture* t = lookup(id);
    if (!t || !pixels) return;
    int x0 = std::max(region.x, 0), y0 = std::max(region.y, 0);
    int x1 = std::min(region.x + region.w, t->w), y1 = std::min(region.y + region.h, t->h);
    if (x1 <= x0 || y1 <= y0) return;
    const int bpp = detail::bytes_per_pixel(t->format);
    if (stride <= 0) stride = region.w * bpp;
    const u8* src = static_cast<const u8*>(pixels);
    for (int y = y0; y < y1; ++y) {
        const u8* s = src + size_t(y - region.y) * size_t(stride) + size_t(x0 - region.x) * size_t(bpp);
        u8* d = t->shadow.data() + (size_t(y) * size_t(t->w) + size_t(x0)) * size_t(bpp);
        if (t->format == TextureFormat::r8) {
            std::memcpy(d, s, size_t(x1 - x0));
        } else {
            // Premultiply so linear filtering never darkens transparent edges.
            for (int x = 0; x < x1 - x0; ++x) {
                u32 a = s[x * 4 + 3];
                d[x * 4 + 0] = u8((s[x * 4 + 0] * a + 127) / 255);
                d[x * 4 + 1] = u8((s[x * 4 + 1] * a + 127) / 255);
                d[x * 4 + 2] = u8((s[x * 4 + 2] * a + 127) / 255);
                d[x * 4 + 3] = u8(a);
            }
        }
    }
    if (!t->has_dirty) {
        t->dirty = {x0, y0, x1 - x0, y1 - y0};
        t->has_dirty = true;
    } else {
        int dx0 = std::min(t->dirty.x, x0), dy0 = std::min(t->dirty.y, y0);
        int dx1 = std::max(t->dirty.x + t->dirty.w, x1), dy1 = std::max(t->dirty.y + t->dirty.h, y1);
        t->dirty = {dx0, dy0, dx1 - dx0, dy1 - dy0};
    }
}

void Renderer::destroy_texture(TextureId id) {
    Texture* t = lookup(id);
    if (!t) return;
    gpu_destroy_texture(*t);
    t->alive = false;
    t->has_dirty = false;
    t->shadow = {};
    t->gpu = nullptr;
    t->gl = 0;
    free_slots_.push_back(u32(t - textures_.data()));
}

bool Renderer::texture_size(TextureId id, int& w, int& h) const {
    const Texture* t = lookup(id);
    if (!t) return false;
    w = t->w;
    h = t->h;
    return true;
}

bool Renderer::capture_png(const std::string& path) {
    std::vector<u8> rgba;
    int w = 0, h = 0;
    if (!capture_rgba(rgba, w, h)) return false;
    Error e = write_png(path, rgba.data(), w, h);
    if (e) {
        MN_ERROR("gfx", "writing {} failed: {}", path, e.message());
        return false;
    }
    return true;
}

}  // namespace mn::gfx
