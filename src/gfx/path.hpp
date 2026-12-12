// Vector paths: construction (lines, quadratic/cubic Béziers, arcs, SVG path
// data), flattening to polylines, robust fill tessellation and anti-aliased
// mesh generation for fills and strokes.
//
// Fill tessellation is a sweep-line trapezoidation: it accepts any input
// (concave shapes, holes, self-intersections, coincident edges, NaNs) and
// honours the nonzero and even-odd fill rules. Anti-aliasing uses a one
// device-pixel fringe whose vertices carry signed edge distances, so the
// shader computes exact box-filter coverage (see shaders/common.h).
#pragma once

#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "gfx/types.hpp"

namespace mn::gfx {

class Path {
public:
    enum class Verb : u8 { move, line, quad, cubic, close };

    Path& move_to(Vec2 p);
    Path& line_to(Vec2 p);
    Path& quad_to(Vec2 c, Vec2 p);
    Path& cubic_to(Vec2 c1, Vec2 c2, Vec2 p);
    // Circular arc around `center` from angle a0 to a1 (radians, 0 = +x,
    // positive = clockwise on screen since y points down). Connects to the
    // current point with a line, or starts a new contour.
    Path& arc(Vec2 center, float radius, float a0, float a1);
    // SVG elliptical arc ("A" command) from the current point to `p`.
    Path& svg_arc_to(Vec2 radii, float x_rotation_deg, bool large_arc, bool sweep, Vec2 p);
    Path& close();

    Path& add_rect(const Rect& r);
    Path& add_rounded_rect(const Rect& r, const CornerRadii& radii);
    Path& add_circle(Vec2 center, float radius);
    Path& add_ellipse(Vec2 center, Vec2 radii);
    Path& add_polygon(std::span<const Vec2> pts, bool closed = true);

    // Parses SVG path data ("M10 10h4v4z", all commands incl. arcs).
    // Returns false (leaving a partial path) on malformed input.
    bool append_svg(std::string_view d);
    static std::optional<Path> from_svg(std::string_view d);

    void clear();
    bool empty() const { return verbs_.empty(); }
    Vec2 current_point() const { return cur_; }
    // Bounds of all points including control points.
    Rect bounds() const;

    std::span<const Verb> verbs() const { return verbs_; }
    std::span<const Vec2> points() const { return pts_; }

private:
    void ensure_started();
    std::vector<Verb> verbs_;
    std::vector<Vec2> pts_;
    Vec2 start_{};
    Vec2 cur_{};
    bool open_ = false;  // a contour is in progress
};

// A run of points in a flattened polyline set.
struct Contour {
    u32 first = 0;
    u32 count = 0;
    bool closed = false;
};

// Flattens `path` (points mapped by p * scale + offset) into polylines whose
// maximum deviation from the true curves is `tolerance`. Appends to the
// output vectors. Consecutive duplicate points are dropped.
void flatten(const Path& path, float scale, Vec2 offset, float tolerance,
             std::vector<Vec2>& points, std::vector<Contour>& contours);

// Horizontal trapezoid: top edge at y0 spanning [x0l, x0r], bottom at y1 spanning [x1l, x1r].
struct Trapezoid {
    float y0, y1;
    float x0l, x0r;
    float x1l, x1r;
};

double trapezoid_area(std::span<const Trapezoid> t);
// Signed shoelace area of each contour (treated as closed), summed.
double shoelace_area(std::span<const Vec2> pts, std::span<const Contour> contours);
// Winding number of point p with respect to all contours (treated as closed).
int winding_number(std::span<const Vec2> pts, std::span<const Contour> contours, Vec2 p);

class Tessellator {
public:
    // Decomposes the filled region of the contours (all treated as closed)
    // into non-overlapping trapezoids, appended to `out`. Returns false if the
    // input was truncated because of pathological complexity (the output is
    // still valid, just incomplete).
    bool fill(std::span<const Vec2> pts, std::span<const Contour> contours, FillRule rule,
              std::vector<Trapezoid>& out);

private:
    struct Edge {
        double x0, y0, x1, y1;
        double dxdy;
        int dir;
        double x_at(double y) const { return x0 + (y - y0) * dxdy; }
    };
    struct Open {
        int left, right;
        double y;
    };
    void emit(const Open& o, double y_bottom, std::vector<Trapezoid>& out) const;

    std::vector<Edge> edges_;
    std::vector<double> ys_;
    std::vector<int> active_;
    std::vector<double> keys_;
    std::vector<Open> open_;
    std::vector<Open> next_open_;
};

// Vertex of an anti-aliased mesh: position + edge distances (a, b, c, d).
struct AAVertex {
    Vec2 pos;
    float edge[4];
};

// Builds anti-aliased triangle meshes from trapezoids and polylines.
class AAMesh {
public:
    static constexpr float kFar = 1.0e5f;  // "no boundary nearby" distance

    std::vector<AAVertex> verts;
    std::vector<u32> indices;

    void clear() {
        verts.clear();
        indices.clear();
    }
    // Interior of a fill (fully covered).
    void add_trapezoids(std::span<const Trapezoid> traps);
    // One-pixel outer fringe along every contour of a fill. The outside of
    // each contour is determined with the fill rule, so holes and reversed
    // contours fringe correctly.
    void add_fill_fringe(std::span<const Vec2> pts, std::span<const Contour> contours,
                         FillRule rule, float width = 1.0f);
    // Stroke of one polyline (device px). Closed contours get joins all round.
    void add_stroke(std::span<const Vec2> pts, const Contour& contour, float half_width,
                    LineJoin join, LineCap cap, float miter_limit);

private:
    u32 vert(Vec2 p, float a, float b, float c, float d);
    void tri(u32 i0, u32 i1, u32 i2);
    void fan(Vec2 center, float cdist, float ddist, Vec2 from, float angle, float half_width,
             float extent);
};

}  // namespace mn::gfx
