// Monsoon's mark: the sidebar's ink tile with the rain cloud.
#pragma once

#include <vector>

#include "base/types.hpp"

namespace mn::app {

// RGBA8 image, straight alpha, rows top to bottom.
struct Rgba {
    int width = 0, height = 0;
    std::vector<u8> pixels;
};

// The mark drawn at exactly `size` pixels (1..1024). `dark` gives the
// dark-appearance variant (light tile, dark cloud).
Rgba render_mark(int size, bool dark);

}  // namespace mn::app
