# gfx: GPU renderer (SDL_GPU: Direct3D 12 / Vulkan, OpenGL 3.3 / ES 3.0 fallback).
# Shaders are precompiled into shaders/generated/ by shaders/compile.py.
find_package(SDL3 CONFIG REQUIRED)

monsoon_library(gfx
  DEPS mn::base SDL3::SDL3
  EXCLUDE "/demo/")

add_executable(monsoon_gfx_demo demo/main.cpp)
target_link_libraries(monsoon_gfx_demo PRIVATE mn::gfx)

monsoon_tests(gfx)
