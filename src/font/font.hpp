// Monsoon font module: OpenType parsing, rasterization, glyph atlas, text
// layout and system font fallback. Include this for the whole public API.
//
//   mn::font::TextEngine text;                       // loads embedded Inter + JetBrains Mono
//   text.begin_frame();
//   auto lay = text.layout("Ubuntu 24.04 LTS.iso", {.size_px = 14},
//                          {.max_width = 220, .wrap = mn::font::Wrap::none,
//                           .ellipsis = mn::font::Ellipsis::middle});
//   for (const auto& g : lay->glyphs) draw(g.page, g.uv, origin + g.dst);
//   // upload text.atlas().pages() dirty rects, then text.atlas().clear_dirty()
#pragma once

#include "font/atlas.hpp"
#include "font/embedded.hpp"
#include "font/face.hpp"
#include "font/font_data.hpp"
#include "font/path.hpp"
#include "font/raster.hpp"
#include "font/system_fonts.hpp"
#include "font/text.hpp"
