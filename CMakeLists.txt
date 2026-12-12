cmake_minimum_required(VERSION 3.25)

# ---------------------------------------------------------------------------
# Module selection. Every module lives in src/<name> and is a static library
# (target monsoon_<name>, alias mn::<name>). Developers can build a subset in
# isolation:  -DMONSOON_MODULES="base;crypto;dht"
# ---------------------------------------------------------------------------
set(MONSOON_ALL_MODULES base crypto net utp dht tracker storage wire engine font gfx ui app cli)
set(MONSOON_MODULES "${MONSOON_ALL_MODULES}" CACHE STRING "Modules to build")

# Only the graphical modules need SDL3, which comes from vcpkg.
set(_needs_sdl OFF)
foreach(_m gfx app)
  if(_m IN_LIST MONSOON_MODULES)
    set(_needs_sdl ON)
  endif()
endforeach()

if(_needs_sdl AND NOT CMAKE_TOOLCHAIN_FILE AND DEFINED ENV{VCPKG_ROOT})
  set(CMAKE_TOOLCHAIN_FILE "$ENV{VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake" CACHE FILEPATH "")
endif()
if(_needs_sdl)
  set(VCPKG_OVERLAY_TRIPLETS "${CMAKE_CURRENT_SOURCE_DIR}/cmake/triplets" CACHE STRING "")
  set(VCPKG_INSTALLED_DIR "${CMAKE_CURRENT_SOURCE_DIR}/build/vcpkg_installed" CACHE PATH "")
  if(NOT VCPKG_TARGET_TRIPLET)
    if(WIN32 OR CMAKE_HOST_WIN32)
      if(CMAKE_GENERATOR_PLATFORM MATCHES "ARM64" OR CMAKE_SYSTEM_PROCESSOR MATCHES "ARM64")
        set(VCPKG_TARGET_TRIPLET arm64-windows-monsoon CACHE STRING "")
      else()
        set(VCPKG_TARGET_TRIPLET x64-windows-monsoon CACHE STRING "")
      endif()
    else()
      execute_process(COMMAND uname -m OUTPUT_VARIABLE _arch OUTPUT_STRIP_TRAILING_WHITESPACE)
      if(_arch MATCHES "aarch64|arm64")
        set(VCPKG_TARGET_TRIPLET arm64-linux-monsoon CACHE STRING "")
      else()
        set(VCPKG_TARGET_TRIPLET x64-linux-monsoon CACHE STRING "")
      endif()
    endif()
  endif()
  set(VCPKG_HOST_TRIPLET "${VCPKG_TARGET_TRIPLET}" CACHE STRING "")
else()
  set(VCPKG_MANIFEST_MODE OFF CACHE BOOL "" FORCE)
endif()

project(monsoon VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 11)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

option(MONSOON_BUILD_TESTS "Build unit tests" ON)

if(MSVC)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  add_compile_options(/W4 /permissive- /utf-8 /Zc:__cplusplus /Zc:preprocessor /EHsc /MP
                      /wd4100 /wd4127 /wd4324)
  add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00 UNICODE _UNICODE
                          _CRT_SECURE_NO_WARNINGS)
else()
  add_compile_options(-Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
endif()

include(cmake/Monsoon.cmake)
enable_testing()

foreach(_m IN LISTS MONSOON_MODULES)
  if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/${_m}/CMakeLists.txt")
    add_subdirectory(src/${_m})
  endif()
endforeach()
