// GPU renderer for DrawLists.
//
// Backends
//   * SDL_GPU: Direct3D 12 on Windows, Vulkan on Linux (and on Windows when
//     D3D12 is unavailable). Shaders are precompiled DXIL / SPIR-V.
//   * OpenGL 3.3 core, or OpenGL ES 3.0: fallback for old GPUs, VMs, WSL.
//     GLSL is compiled at runtime; functions are loaded via SDL_GL_GetProcAddress.
// Both run the same shading math (shaders/common.h) and produce the same pixels.
//
// Window flags
//   * SDL_GPU needs no special flag (create the window WITHOUT SDL_WINDOW_OPENGL).
//   * OpenGL requires SDL_WINDOW_OPENGL.
//   Backend::automatic on a window without SDL_WINDOW_OPENGL can only use
//   SDL_GPU; use create_window_and_renderer() to get the fallback handled
//   (it recreates the window with SDL_WINDOW_OPENGL when SDL_GPU fails).
//   SDL_WINDOW_HIGH_PIXEL_DENSITY is recommended for crisp output on HiDPI.
//
// Threading and frame rules
//   * All Renderer calls must happen on the thread that created the window
//     (SDL video thread). DrawLists may be recorded on any thread.
//   * Per frame: if (begin_frame()) { record; render(list, clear); end_frame(); }
//     begin_frame() returns false while minimised / zero-sized or while the
//     device is being recreated: skip the frame and wait for events.
//     begin_frame() blocks for vsync pacing on SDL_GPU, so build the DrawList
//     after it for the lowest latency.
//   * Texture create/update/destroy may be called any time outside
//     render()...end_frame(); uploads are applied before the next frame draws.
//   * capture_png()/capture_rgba() re-render the last frame off-screen; call
//     them after end_frame().
//   * The renderer never polls: render only when something changed (wait on
//     SDL_WaitEvent between frames) for near-zero idle cost.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include <SDL3/SDL_video.h>

#include "gfx/draw_list.hpp"
#include "gfx/types.hpp"

namespace mn::gfx {

enum class Backend : u8 { automatic, sdl_gpu, opengl };

struct BackendInfo {
    Backend backend = Backend::automatic;
    std::string api;     // "Direct3D 12", "Vulkan", "OpenGL 3.3", "OpenGL ES 3.0"
    std::string device;  // GPU name
    std::string driver;  // driver version / vendor string
};

class Renderer {
public:
    // Creates a renderer for an existing window (see "Window flags" above).
    // Returns nullptr (with the reason logged) if no backend can be created.
    static std::unique_ptr<Renderer> create(SDL_Window* window, Backend pref = Backend::automatic);

    // SDL window flags the given backend requires.
    static SDL_WindowFlags required_window_flags(Backend b);

    virtual ~Renderer();
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    TextureId create_texture(int width, int height, TextureFormat format);
    // Replaces `region` with `pixels` (rows of `stride` bytes; R8: 1 byte per
    // pixel, RGBA8: 4 bytes, straight alpha).
    void update_texture(TextureId id, const IRect& region, const void* pixels, int stride);
    void destroy_texture(TextureId id);
    bool texture_size(TextureId id, int& w, int& h) const;

    virtual bool begin_frame() = 0;
    virtual void render(const DrawList& list, Color clear) = 0;
    virtual void end_frame() = 0;

    virtual void set_vsync(bool on) = 0;
    virtual BackendInfo info() const = 0;

    // Reads back the last presented frame (re-rendered off-screen).
    bool capture_png(const std::string& path);
    virtual bool capture_rgba(std::vector<u8>& rgba, int& width, int& height) = 0;

    // Destroys and recreates the GPU device / GL context, restoring all
    // textures. Called automatically after device loss; public for tests.
    virtual bool reset_device() = 0;

    // Framebuffer size in device pixels and logical->device scale of the window.
    IRect pixel_size() const;
    float display_scale() const;
    SDL_Window* window() const { return window_; }

protected:
    explicit Renderer(SDL_Window* window) : window_(window) {}

    struct Texture {
        int w = 0, h = 0;
        TextureFormat format = TextureFormat::rgba8;
        u32 generation = 0;
        bool alive = false;
        Bytes shadow;        // CPU copy (premultiplied for RGBA) for device recreation
        IRect dirty{};       // region to upload before the next draw
        bool has_dirty = false;
        void* gpu = nullptr; // backend handle
        u32 gl = 0;          // GL texture name
    };

    // Backend hooks.
    virtual bool gpu_create_texture(Texture& t) = 0;
    virtual void gpu_destroy_texture(Texture& t) = 0;

    Texture* lookup(TextureId id);
    const Texture* lookup(TextureId id) const;
    // Calls fn(texture) for each texture with a pending dirty region and clears it.
    template <class Fn>
    void for_each_dirty(Fn&& fn) {
        for (Texture& t : textures_) {
            if (t.alive && t.has_dirty) {
                fn(t);
                t.has_dirty = false;
            }
        }
    }
    template <class Fn>
    void for_each_texture(Fn&& fn) {
        for (Texture& t : textures_)
            if (t.alive) fn(t);
    }
    Texture* texture_for_batch(TextureId id);  // nullptr if none/invalid

    SDL_Window* window_;
    std::vector<Texture> textures_;
    std::vector<u32> free_slots_;
};

struct WindowAndRenderer {
    SDL_Window* window = nullptr;
    std::unique_ptr<Renderer> renderer;
};

// Creates a window plus renderer, handling the SDL_GPU -> OpenGL fallback
// (which needs a window created with SDL_WINDOW_OPENGL). `flags` are extra
// window flags (e.g. SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIDDEN). On failure
// both members are null and the reason is logged.
WindowAndRenderer create_window_and_renderer(const char* title, int width, int height,
                                             SDL_WindowFlags flags,
                                             Backend pref = Backend::automatic);

const char* backend_name(Backend b);

}  // namespace mn::gfx
