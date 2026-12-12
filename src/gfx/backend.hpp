// Internal: backend factories and helpers shared by the renderer backends.
#pragma once

#include <memory>

#include "gfx/renderer.hpp"

namespace mn::gfx::detail {

std::unique_ptr<Renderer> create_sdl_gpu_renderer(SDL_Window* window);
std::unique_ptr<Renderer> create_gl_renderer(SDL_Window* window);

inline int bytes_per_pixel(TextureFormat f) { return f == TextureFormat::r8 ? 1 : 4; }

}  // namespace mn::gfx::detail
