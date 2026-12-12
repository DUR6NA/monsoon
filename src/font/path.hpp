// Vector paths: move/line/quad/cubic/close, affine transforms and SVG path data.
// Glyph outlines use font units with y pointing up; icons usually use y down.
// The rasterizer (raster.hpp) turns a Path plus a Transform into coverage.
#pragma once

#include <string_view>
#include <vector>

#include "base/types.hpp"

namespace mn::font {

struct Point {
    float x = 0.f;
    float y = 0.f;
};

// Affine transform:  x' = xx*x + xy*y + dx,   y' = yx*x + yy*y + dy
struct Transform {
    float xx = 1.f, yx = 0.f, xy = 0.f, yy = 1.f, dx = 0.f, dy = 0.f;

    static Transform scale(float sx, float sy) { return {sx, 0.f, 0.f, sy, 0.f, 0.f}; }
    static Transform translate(float tx, float ty) { return {1.f, 0.f, 0.f, 1.f, tx, ty}; }
    static Transform rotate(float radians);
    // Shear along x proportional to y (synthetic italics): x' = x + k*y.
    static Transform shear_x(float k) { return {1.f, 0.f, k, 1.f, 0.f, 0.f}; }

    // `this` applied first, then `next`.
    Transform then(const Transform& next) const;
    Point apply(Point p) const { return {xx * p.x + xy * p.y + dx, yx * p.x + yy * p.y + dy}; }
    Point apply_vector(Point p) const { return {xx * p.x + xy * p.y, yx * p.x + yy * p.y}; }
};

enum class PathVerb : u8 { move, line, quad, cubic, close };

struct PathBounds {
    float x0 = 0.f, y0 = 0.f, x1 = 0.f, y1 = 0.f;
    bool empty = true;
};

class Path {
public:
    void move_to(float x, float y);
    void line_to(float x, float y);
    void quad_to(float cx, float cy, float x, float y);
    void cubic_to(float c1x, float c1y, float c2x, float c2y, float x, float y);
    // Closes the current contour. Contours are also closed implicitly by the
    // next move_to and at the end of the path (fills are always closed).
    void close();
    void clear();

    bool empty() const { return verbs_.empty(); }
    const std::vector<PathVerb>& verbs() const { return verbs_; }
    const std::vector<Point>& points() const { return points_; }
    Point current() const { return cur_; }

    // Bounds of all points including control points (a superset of the true bounds).
    PathBounds control_bounds() const;
    void transform(const Transform& t);
    // Replaces every point p with fn(p) (non-affine warps such as hinting).
    template <class Fn>
    void map_points(Fn&& fn) {
        for (Point& p : points_) p = fn(p);
        cur_ = fn(cur_);
        start_ = fn(start_);
    }
    void append(const Path& other, const Transform& t);

    // Convenience shapes (all closed contours, clockwise in a y-down space).
    void add_rect(float x, float y, float w, float h);
    void add_rounded_rect(float x, float y, float w, float h, float radius);
    void add_ellipse(float cx, float cy, float rx, float ry);
    void add_circle(float cx, float cy, float r) { add_ellipse(cx, cy, r, r); }
    // Appends an SVG elliptical arc from the current point (SVG "A" semantics).
    void arc_to(float rx, float ry, float x_axis_rotation_deg, bool large_arc, bool sweep, float x,
                float y);

private:
    void ensure_open();

    std::vector<PathVerb> verbs_;
    std::vector<Point> points_;
    Point cur_{};
    Point start_{};
    bool open_ = false;  // a contour is in progress
};

// Parses SVG path data ("M10 10 h20 v20 z", all commands incl. arcs, relative
// and absolute) and appends it to `out`. Returns false on malformed input
// (whatever parsed before the error is kept).
bool parse_svg_path(std::string_view d, Path& out);

}  // namespace mn::font
