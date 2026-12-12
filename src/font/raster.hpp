// Anti-aliased scanline rasterizer. Outlines are flattened into line segments
// (adaptive quadratic/cubic subdivision) and accumulated into a signed-area
// buffer (the font-rs / stb_truetype v2 approach), which gives exact area
// coverage per pixel. Non-zero winding is resolved by clamping |winding| to 1,
// so overlapping contours (common in variable-font instances and composite
// glyphs) fill correctly.
#pragma once

#include <array>
#include <vector>

#include "base/types.hpp"
#include "font/path.hpp"

namespace mn::font {

enum class FillRule : u8 { nonzero, evenodd };

// 8-bit coverage bitmap. Pixel (0,0) is the top-left; rows are `width` bytes.
struct Bitmap {
    int width = 0;
    int height = 0;
    // Device-space position of the top-left pixel (y grows downwards). For a
    // glyph rendered with its origin at (0,0) this is the classic bearing:
    // left = x offset from the pen, top = y offset from the baseline (negative
    // above the baseline).
    int left = 0;
    int top = 0;
    std::vector<u8> pixels;

    bool empty() const { return width <= 0 || height <= 0; }
    u8 at(int x, int y) const { return pixels[static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)]; }
};

// Maps linear coverage [0,255] to output alpha. Use to tune perceived weight.
using CoverageCurve = std::array<u8, 256>;

// gamma > 1 darkens/thickens (coverage^(1/gamma)); contrast in [0,1] steepens
// the curve around the midpoint, sharpening edges.
CoverageCurve make_coverage_curve(float gamma, float contrast);
const CoverageCurve& identity_curve();

// Blend-time weight correction for renderers that blend glyph coverage in
// sRGB space (non-sRGB render targets): there, dark-on-light text reads heavier
// and light-on-dark text thinner than intended. Returns k for
// `alpha = pow(coverage, k)`, computed from the text color's relative
// luminance in [0, 1] (0.2126 R + 0.7152 G + 0.0722 B of linear components):
// 1.12 for black text (slightly thinner) down to 0.80 for white text (bolder).
float text_alpha_exponent(float text_luminance);
// Relative luminance of an 8-bit sRGB color, for text_alpha_exponent().
float srgb_luminance(u8 r, u8 g, u8 b);

struct RasterOptions {
    FillRule fill = FillRule::nonzero;
    // Maximum distance (device px) between a curve and its flattened polyline.
    float tolerance = 0.05f;
    // Outline emboldening in device px: every edge moves outwards by half of
    // this (synthetic bold). Applied after the transform.
    float embolden_x = 0.f;
    float embolden_y = 0.f;
    const CoverageCurve* curve = nullptr;  // nullptr = linear
};

// Hard cap on either bitmap dimension; larger requests produce an empty bitmap.
inline constexpr int kMaxBitmapDim = 8192;

// Rasterizes `path` mapped through `t` (into y-down device pixels). The bitmap
// covers exactly the pixels touched by the shape.
Bitmap rasterize(const Path& path, const Transform& t, const RasterOptions& opt = {});

// Rasterizes into a caller-provided buffer of width x height (stride bytes per
// row). Pixel (0,0) covers device-space [0,1)x[0,1); coverage is written
// (overwriting) for every pixel.
void rasterize_into(const Path& path, const Transform& t, int width, int height, u8* out,
                    size_t stride, const RasterOptions& opt = {});

// Low-level: device-space polylines (closed contours) -> coverage.
class Rasterizer {
public:
    void reset(int width, int height);
    // Adds one directed edge in device space. Coordinates outside the target
    // are clipped correctly.
    void line(Point a, Point b);
    // Writes coverage. `curve` may be null.
    void resolve(u8* out, size_t stride, FillRule fill, const CoverageCurve* curve) const;
    int width() const { return w_; }
    int height() const { return h_; }

private:
    void span(int row, float xa, float xb, float d);
    void span_clipped(int row, float xa, float xb, float d);

    int w_ = 0, h_ = 0;
    size_t stride_ = 0;
    std::vector<float> acc_;
};

// Flattened device-space contours (used by the rasterizer; exposed for tests).
struct Polylines {
    std::vector<Point> points;
    std::vector<u32> ends;  // exclusive end index of each contour in `points`
    void clear() {
        points.clear();
        ends.clear();
    }
};
void flatten(const Path& path, const Transform& t, float tolerance, Polylines& out);
// Offsets every vertex outwards by (dx, dy) along the miter direction.
void embolden(Polylines& lines, float dx, float dy);

}  // namespace mn::font
