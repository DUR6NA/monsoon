// Basic value types of the gfx module: geometry in logical pixels, sRGB colours
// and paints (solid / linear gradient / radial gradient).
#pragma once

#include <algorithm>
#include <cmath>
#include <initializer_list>

#include "base/types.hpp"

namespace mn::gfx {

struct Vec2 {
    float x = 0, y = 0;

    constexpr Vec2() = default;
    constexpr Vec2(float x_, float y_) : x(x_), y(y_) {}

    constexpr Vec2 operator+(Vec2 o) const { return {x + o.x, y + o.y}; }
    constexpr Vec2 operator-(Vec2 o) const { return {x - o.x, y - o.y}; }
    constexpr Vec2 operator*(float s) const { return {x * s, y * s}; }
    constexpr Vec2 operator/(float s) const { return {x / s, y / s}; }
    constexpr Vec2 operator-() const { return {-x, -y}; }
    constexpr Vec2& operator+=(Vec2 o) { x += o.x; y += o.y; return *this; }
    constexpr Vec2& operator-=(Vec2 o) { x -= o.x; y -= o.y; return *this; }
    constexpr bool operator==(const Vec2&) const = default;
};

inline float dot(Vec2 a, Vec2 b) { return a.x * b.x + a.y * b.y; }
inline float cross(Vec2 a, Vec2 b) { return a.x * b.y - a.y * b.x; }
inline float length(Vec2 v) { return std::sqrt(v.x * v.x + v.y * v.y); }
inline Vec2 lerp(Vec2 a, Vec2 b, float t) { return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t}; }

// Axis-aligned rectangle: origin + size.
struct Rect {
    float x = 0, y = 0, w = 0, h = 0;

    constexpr Rect() = default;
    constexpr Rect(float x_, float y_, float w_, float h_) : x(x_), y(y_), w(w_), h(h_) {}
    static constexpr Rect from_points(Vec2 a, Vec2 b) { return {a.x, a.y, b.x - a.x, b.y - a.y}; }

    constexpr float left() const { return x; }
    constexpr float top() const { return y; }
    constexpr float right() const { return x + w; }
    constexpr float bottom() const { return y + h; }
    constexpr Vec2 origin() const { return {x, y}; }
    constexpr Vec2 size() const { return {w, h}; }
    constexpr Vec2 center() const { return {x + w * 0.5f, y + h * 0.5f}; }
    constexpr bool empty() const { return !(w > 0 && h > 0); }
    constexpr bool contains(Vec2 p) const { return p.x >= x && p.y >= y && p.x < x + w && p.y < y + h; }

    constexpr Rect inset(float d) const { return {x + d, y + d, w - 2 * d, h - 2 * d}; }
    constexpr Rect inset(float dx, float dy) const { return {x + dx, y + dy, w - 2 * dx, h - 2 * dy}; }
    constexpr Rect translated(Vec2 d) const { return {x + d.x, y + d.y, w, h}; }
    Rect intersect(const Rect& o) const {
        float x0 = std::max(x, o.x), y0 = std::max(y, o.y);
        float x1 = std::min(right(), o.right()), y1 = std::min(bottom(), o.bottom());
        return {x0, y0, std::max(0.0f, x1 - x0), std::max(0.0f, y1 - y0)};
    }
    constexpr bool operator==(const Rect&) const = default;
};

// Integer pixel rectangle (texture regions, viewports).
struct IRect {
    int x = 0, y = 0, w = 0, h = 0;
    constexpr bool operator==(const IRect&) const = default;
};

// 8-bit sRGB colour with straight (non-premultiplied) alpha. Colours are used
// exactly as designed: blending happens in sRGB space like a web browser.
struct Color {
    u8 r = 0, g = 0, b = 0, a = 255;

    constexpr Color() = default;
    constexpr Color(u8 r_, u8 g_, u8 b_, u8 a_ = 255) : r(r_), g(g_), b(b_), a(a_) {}

    // 0xRRGGBB, opaque.
    static constexpr Color hex(u32 rgb) {
        return {u8(rgb >> 16), u8(rgb >> 8), u8(rgb), 255};
    }
    // 0xRRGGBBAA.
    static constexpr Color hexa(u32 rgba) {
        return {u8(rgba >> 24), u8(rgba >> 16), u8(rgba >> 8), u8(rgba)};
    }
    static constexpr Color white() { return {255, 255, 255, 255}; }
    static constexpr Color black() { return {0, 0, 0, 255}; }
    static constexpr Color transparent() { return {0, 0, 0, 0}; }

    // Same colour with alpha replaced (0..1).
    constexpr Color with_alpha(float alpha) const {
        float v = alpha < 0 ? 0 : (alpha > 1 ? 1 : alpha);
        return {r, g, b, u8(v * 255.0f + 0.5f)};
    }
    // Same colour with alpha multiplied (0..1).
    constexpr Color faded(float k) const {
        float v = k < 0 ? 0 : (k > 1 ? 1 : k);
        return {r, g, b, u8(float(a) * v + 0.5f)};
    }
    constexpr u32 packed() const {  // little-endian RGBA bytes as u32
        return u32(r) | (u32(g) << 8) | (u32(b) << 16) | (u32(a) << 24);
    }
    constexpr bool operator==(const Color&) const = default;
};

// Linear interpolation of two colours in sRGB space (0..1).
constexpr Color mix(Color a, Color b, float t) {
    auto l = [t](u8 x, u8 y) { return u8(float(x) + (float(y) - float(x)) * t + 0.5f); };
    return {l(a.r, b.r), l(a.g, b.g), l(a.b, b.b), l(a.a, b.a)};
}

// Per-corner radii in logical pixels: top-left, top-right, bottom-right, bottom-left.
struct CornerRadii {
    float tl = 0, tr = 0, br = 0, bl = 0;

    constexpr CornerRadii() = default;
    constexpr CornerRadii(float all) : tl(all), tr(all), br(all), bl(all) {}  // NOLINT: implicit by design
    constexpr CornerRadii(float tl_, float tr_, float br_, float bl_) : tl(tl_), tr(tr_), br(br_), bl(bl_) {}
    static constexpr CornerRadii top(float r) { return {r, r, 0, 0}; }
    static constexpr CornerRadii bottom(float r) { return {0, 0, r, r}; }
    static constexpr CornerRadii left(float r) { return {r, 0, 0, r}; }
    static constexpr CornerRadii right(float r) { return {0, r, r, 0}; }
    constexpr bool is_zero() const { return tl <= 0 && tr <= 0 && br <= 0 && bl <= 0; }
    constexpr bool operator==(const CornerRadii&) const = default;
};

struct GradientStop {
    float offset = 0;  // 0..1 along the gradient
    Color color;
};

// How a shape is filled. Gradients take 2..4 stops (extra stops are dropped,
// a single stop degrades to a solid colour). Colours between stops are
// interpolated in premultiplied sRGB, as CSS does.
struct Paint {
    enum class Kind : u8 { solid, linear, radial };
    // Gradient geometry is relative to the bounds of the shape being filled
    // (CSS semantics) unless `absolute` is set, in which case the points are
    // logical coordinates in the current transform.
    Kind kind = Kind::solid;
    bool absolute = false;
    u8 count = 1;
    GradientStop stops[4] = {};
    // linear, relative: CSS angle in degrees (0 = to top, 90 = to right, 180 = to bottom)
    float angle = 180;
    // linear, absolute: gradient line from p0 to p1
    // radial: centre (relative 0..1 of the bounds, or absolute) and radius
    //         (relative to the bounds' half size, or absolute logical px)
    Vec2 p0{0.5f, 0.5f};
    Vec2 p1{0.5f, 0.5f};

    constexpr Paint() = default;
    constexpr Paint(Color c) { stops[0] = {0, c}; }  // NOLINT: implicit by design

    static constexpr Paint solid(Color c) { return Paint(c); }

    // CSS-style linear gradient across the shape: linear(180, {{0, a}, {1, b}}) is top-to-bottom.
    static Paint linear(float angle_deg, std::initializer_list<GradientStop> s) {
        Paint p = with_stops(Kind::linear, s);
        p.angle = angle_deg;
        return p;
    }
    static Paint linear(float angle_deg, Color from, Color to) {
        return linear(angle_deg, {{0, from}, {1, to}});
    }
    // Linear gradient between two absolute points (logical px).
    static Paint linear_between(Vec2 from_pt, Vec2 to_pt, std::initializer_list<GradientStop> s) {
        Paint p = with_stops(Kind::linear, s);
        p.absolute = true;
        p.p0 = from_pt;
        p.p1 = to_pt;
        return p;
    }
    // Radial gradient; centre relative to the shape (0.5,0.5 = middle), radius
    // relative to its half size (1,1 = ellipse touching the edges).
    static Paint radial(Vec2 center_rel, Vec2 radius_rel, std::initializer_list<GradientStop> s) {
        Paint p = with_stops(Kind::radial, s);
        p.p0 = center_rel;
        p.p1 = radius_rel;
        return p;
    }
    // Radial gradient with absolute centre and radius (logical px).
    static Paint radial_at(Vec2 center, float radius, std::initializer_list<GradientStop> s) {
        Paint p = with_stops(Kind::radial, s);
        p.absolute = true;
        p.p0 = center;
        p.p1 = {radius, radius};
        return p;
    }

    bool is_solid() const { return kind == Kind::solid || count < 2; }
    Color color() const { return stops[0].color; }
    // True when nothing would be drawn.
    bool invisible() const {
        for (int i = 0; i < (is_solid() ? 1 : int(count)); ++i)
            if (stops[i].color.a != 0) return false;
        return true;
    }

private:
    static Paint with_stops(Kind k, std::initializer_list<GradientStop> s) {
        Paint p;
        p.kind = k;
        int n = 0;
        for (const GradientStop& st : s) {
            if (n == 4) break;
            p.stops[n++] = st;
        }
        p.count = u8(n < 1 ? 1 : n);
        // Offsets must be non-decreasing and within 0..1.
        float prev = 0;
        for (int i = 0; i < n; ++i) {
            float o = std::clamp(p.stops[i].offset, 0.0f, 1.0f);
            if (o < prev) o = prev;
            p.stops[i].offset = prev = o;
        }
        if (n == 1) p.kind = Kind::solid;
        return p;
    }
};

// Inside border drawn over the fill (CSS background-clip: border-box).
struct Border {
    float width = 0;
    Paint paint;
};

enum class LineCap : u8 { butt, round, square };
enum class LineJoin : u8 { miter, round, bevel };
enum class FillRule : u8 { nonzero, even_odd };

struct StrokeStyle {
    float width = 1;
    LineJoin join = LineJoin::miter;
    LineCap cap = LineCap::butt;
    float miter_limit = 4;
};

// Texture handle issued by Renderer::create_texture. 0 is "no texture".
using TextureId = u32;

enum class TextureFormat : u8 {
    r8,     // single-channel coverage (glyph atlases)
    rgba8,  // sRGB colour with straight alpha (premultiplied on upload)
};

// One glyph for DrawList::glyphs(): destination rectangle (logical px) and
// normalised texture coordinates of its coverage in an R8 atlas.
struct GlyphQuad {
    Rect dst;
    Rect uv;
};

}  // namespace mn::gfx
