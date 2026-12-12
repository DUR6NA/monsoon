# cmake -DINPUT=<font.ttf> -DOUTPUT=<file.cpp> -P embed_display_font.cmake
file(SIZE "${INPUT}" _size)
file(READ "${INPUT}" _hex HEX)
# 16 bytes per line, then every byte pair -> "0xNN,".
set(_b "[0-9a-f][0-9a-f]")
string(REGEX REPLACE "(${_b}${_b}${_b}${_b}${_b}${_b}${_b}${_b}${_b}${_b}${_b}${_b}${_b}${_b}${_b}${_b})" "\\1\n" _hex "${_hex}")
string(REGEX REPLACE "(${_b})" "0x\\1," _hex "${_hex}")
file(WRITE "${OUTPUT}.tmp" "// Generated from the display font. Do not edit.\n#include <span>\n\nnamespace mn::app {\n\nalignas(16) static const unsigned char kDisplayFont[${_size}] = {\n${_hex}\n};\n\nstd::span<const unsigned char> display_font_data() { return {kDisplayFont, ${_size}}; }\n\n}  // namespace mn::app\n")
file(COPY_FILE "${OUTPUT}.tmp" "${OUTPUT}" ONLY_IF_DIFFERENT)
file(REMOVE "${OUTPUT}.tmp")
