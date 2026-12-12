find_package(SDL3 CONFIG REQUIRED)
set(_sdl SDL3::SDL3)
if(TARGET SDL3::SDL3-static)
  set(_sdl SDL3::SDL3-static)
endif()

file(GLOB _app_srcs CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/*.cpp")

# The editorial display serif used for headings, embedded into the binary.
set(_serif "${PROJECT_SOURCE_DIR}/assets/fonts/InstrumentSerif-Regular.ttf")
set(_serif_cpp "${CMAKE_CURRENT_BINARY_DIR}/generated/display_font.cpp")
add_custom_command(
  OUTPUT "${_serif_cpp}"
  COMMAND "${CMAKE_COMMAND}" "-DINPUT=${_serif}" "-DOUTPUT=${_serif_cpp}" -P "${CMAKE_CURRENT_SOURCE_DIR}/embed_display_font.cmake"
  DEPENDS "${_serif}" "${CMAKE_CURRENT_SOURCE_DIR}/embed_display_font.cmake"
  COMMENT "Embedding display font")

add_executable(monsoon WIN32 ${_app_srcs} "${_serif_cpp}")
target_include_directories(monsoon PRIVATE "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(monsoon PRIVATE mn::ui mn::engine mn::gfx mn::font mn::base ${_sdl})
if(WIN32)
  target_link_libraries(monsoon PRIVATE dwmapi shell32 advapi32)
endif()
set_target_properties(monsoon PROPERTIES OUTPUT_NAME monsoon RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/bin")
