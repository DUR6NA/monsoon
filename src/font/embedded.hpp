// Fonts compiled into the binary (generated at build time from assets/fonts by
// embed_fonts.cmake): Inter Regular/Medium/SemiBold/Bold and JetBrains Mono
// Regular, all under the SIL Open Font License 1.1.
#pragma once

#include <span>
#include <string_view>

#include "base/types.hpp"

namespace mn::font {

struct EmbeddedFont {
    std::string_view name;  // file stem, e.g. "Inter-Regular"
    ByteSpan data;          // static storage, valid for the whole program
};

std::span<const EmbeddedFont> embedded_fonts();

}  // namespace mn::font
