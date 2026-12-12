// 2D geometry for layout: points, rects, insets, and "rect cut" layout helpers.
//
// Rect-cut layout: start from a container rect and slice pieces off its edges:
//     Rect r = window;
//     Rect top_bar = r.cut_top(56);
//     Rect sidebar = r.cut_left(232);
//     // r is now the remaining content area
#pragma once

#include <algorithm>
#include <cmath>

namespace mn::ui {

struct Vec2 {
    float x = 0, y = 0;
    Vec2() = default;
    constexpr Vec2(float x_, float y_) : x(x_), y(y_) {}
    Vec2 operator+(Vec2 o) const { return {x + o.x, y + o.y}; }
    Vec2 operator-(Vec2 o) const { return {x - o.x, y - o.y}; }
    Vec2 operator*(float s) const { return {x * s, y * s}; }
    Vec2& operator+=(Vec2 o) {
        x += o.x;
        y += o.y;
        return *this;
    }
    bool operator==(const Vec2&) const = default;
    float length() const { return std::sqrt(x * x + y * y); }
};

struct Insets {
    float left = 0, top = 0, right = 0, bottom = 0;
    static constexpr Insets all(float v) { return {v, v, v, v}; }
    static constexpr Insets xy(float x, float y) { return {x, y, x, y}; }
};

struct Rect {
    float x = 0, y = 0, w = 0, h = 0;

    Rect() = default;
    constexpr Rect(float x_, float y_, float w_, float h_) : x(x_), y(y_), w(w_), h(h_) {}
    static Rect from_points(Vec2 a, Vec2 b) {
        return {std::min(a.x, b.x), std::min(a.y, b.y), std::fabs(b.x - a.x), std::fabs(b.y - a.y)};
    }

    float right() const { return x + w; }
    float bottom() const { return y + h; }
    Vec2 pos() const { return {x, y}; }
    Vec2 size() const { return {w, h}; }
    Vec2 center() const { return {x + w * 0.5f, y + h * 0.5f}; }
    bool empty() const { return w <= 0 || h <= 0; }
    bool contains(Vec2 p) const { return p.x >= x && p.y >= y && p.x < x + w && p.y < y + h; }
    bool intersects(const Rect& o) const { return x < o.right() && o.x < right() && y < o.bottom() && o.y < bottom(); }
    bool operator==(const Rect&) const = default;

    Rect intersect(const Rect& o) const {
        float nx = std::max(x, o.x), ny = std::max(y, o.y);
        float nr = std::min(right(), o.right()), nb = std::min(bottom(), o.bottom());
        return {nx, ny, std::max(0.f, nr - nx), std::max(0.f, nb - ny)};
    }
    Rect shrink(float d) const { return inset(Insets::all(d)); }
    Rect expand(float d) const { return {x - d, y - d, w + 2 * d, h + 2 * d}; }
    Rect inset(Insets i) const {
        return {x + i.left, y + i.top, std::max(0.f, w - i.left - i.right), std::max(0.f, h - i.top - i.bottom)};
    }
    Rect offset(float dx, float dy) const { return {x + dx, y + dy, w, h}; }
    Rect with_w(float nw) const { return {x, y, nw, h}; }
    Rect with_h(float nh) const { return {x, y, w, nh}; }
    // Centers a box of size (bw, bh) inside this rect.
    Rect center_box(float bw, float bh) const { return {x + (w - bw) * 0.5f, y + (h - bh) * 0.5f, bw, bh}; }
    Rect round() const { return {std::round(x), std::round(y), std::round(w), std::round(h)}; }

    // Rect-cut: remove a slice from one edge and return it.
    Rect cut_top(float a) {
        a = std::clamp(a, 0.f, h);
        Rect r{x, y, w, a};
        y += a;
        h -= a;
        return r;
    }
    Rect cut_bottom(float a) {
        a = std::clamp(a, 0.f, h);
        Rect r{x, y + h - a, w, a};
        h -= a;
        return r;
    }
    Rect cut_left(float a) {
        a = std::clamp(a, 0.f, w);
        Rect r{x, y, a, h};
        x += a;
        w -= a;
        return r;
    }
    Rect cut_right(float a) {
        a = std::clamp(a, 0.f, w);
        Rect r{x + w - a, y, a, h};
        w -= a;
        return r;
    }
    // Non-mutating variants.
    Rect top(float a) const { return {x, y, w, std::min(a, h)}; }
    Rect bottom_part(float a) const { return {x, y + h - std::min(a, h), w, std::min(a, h)}; }
    Rect left(float a) const { return {x, y, std::min(a, w), h}; }
    Rect right_part(float a) const { return {x + w - std::min(a, w), y, std::min(a, w), h}; }
};

struct Radii {
    float tl = 0, tr = 0, br = 0, bl = 0;
    constexpr Radii() = default;
    constexpr Radii(float r) : tl(r), tr(r), br(r), bl(r) {}  // NOLINT
    constexpr Radii(float tl_, float tr_, float br_, float bl_) : tl(tl_), tr(tr_), br(br_), bl(bl_) {}
    static constexpr Radii top(float r) { return {r, r, 0, 0}; }
    static constexpr Radii bottom(float r) { return {0, 0, r, r}; }
    static constexpr Radii left(float r) { return {r, 0, 0, r}; }
    static constexpr Radii right(float r) { return {0, r, r, 0}; }
};

inline float lerp(float a, float b, float t) { return a + (b - a) * t; }

}  // namespace mn::ui
