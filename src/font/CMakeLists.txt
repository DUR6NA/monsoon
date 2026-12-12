monsoon_library(font DEPS mn::base)

# Bundled fonts are compiled into the library: embed_fonts.cmake (run with
# `cmake -P` on the build host, so cross builds work) turns them into byte arrays.
set(_font_dir "${PROJECT_SOURCE_DIR}/assets/fonts")
set(_fonts
  Inter-Regular.ttf
  Inter-Medium.ttf
  Inter-SemiBold.ttf
  Inter-Bold.ttf
  JetBrainsMono-Regular.ttf)
list(TRANSFORM _fonts PREPEND "${_font_dir}/" OUTPUT_VARIABLE _font_paths)
list(JOIN _fonts "|" _font_arg)
set(_embedded_cpp "${CMAKE_CURRENT_BINARY_DIR}/generated/embedded_fonts_data.cpp")
add_custom_command(
  OUTPUT "${_embedded_cpp}"
  COMMAND "${CMAKE_COMMAND}" "-DFONT_DIR=${_font_dir}" "-DFONTS=${_font_arg}" "-DOUTPUT=${_embedded_cpp}"
          -P "${CMAKE_CURRENT_SOURCE_DIR}/embed_fonts.cmake"
  DEPENDS ${_font_paths} "${CMAKE_CURRENT_SOURCE_DIR}/embed_fonts.cmake"
  COMMENT "Embedding bundled fonts"
  VERBATIM)
target_sources(monsoon_font PRIVATE "${_embedded_cpp}")

monsoon_tests(font)
if(TARGET monsoon_font_tests)
  target_compile_definitions(monsoon_font_tests PRIVATE
    "MONSOON_FONT_SAMPLES_DIR=\"${CMAKE_BINARY_DIR}/samples\"")
endif()
