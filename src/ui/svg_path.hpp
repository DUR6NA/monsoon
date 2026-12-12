// Parser for SVG path data (the "d" attribute): M L H V C S Q T A Z and their
// relative forms. Arcs are converted to cubic béziers. Output is a neutral list
// of absolute commands the renderer flattens.
#pragma once

#include <string_view>
#include <vector>

#include "ui/geometry.hpp"

namespace mn::ui {

struct PathCmd {
    enum Op : unsigned char { move, line, quad, cubic, close } op;
    Vec2 p[3];  // quad: p[0]=ctrl p[1]=end; cubic: p[0],p[1]=ctrls p[2]=end; move/line: p[0]
};

using PathData = std::vector<PathCmd>;

// Returns false (with partial output) on malformed data.
bool parse_svg_path(std::string_view d, PathData& out);

}  // namespace mn::ui
