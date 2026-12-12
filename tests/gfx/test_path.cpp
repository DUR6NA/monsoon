// Path construction, flattening, SVG parsing, fill tessellation (area and
// point-membership against the winding rule) and AA mesh generation.
#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <random>

#include "base/test.hpp"
#include "gfx/path.hpp"

using namespace mn;
using namespace mn::gfx;

namespace {

struct Flat {
    std::vector<Vec2> pts;
    std::vector<Contour> contours;
};

Flat flat(const Path& p, float tol = 0.1f) {
    Flat f;
    flatten(p, 1.0f, {0, 0}, tol, f.pts, f.contours);
    return f;
}

bool near(double a, double b, double rel, double abs_tol = 1e-3) {
    return std::abs(a - b) <= std::max(abs_tol, rel * std::max(std::abs(a), std::abs(b)));
}

double fill_area(const Flat& f, FillRule rule) {
    Tessellator t;
    std::vector<Trapezoid> traps;
    t.fill(f.pts, f.contours, rule, traps);
    return trapezoid_area(traps);
}

bool in_trap(const Trapezoid& t, Vec2 p) {
    if (p.y < t.y0 || p.y >= t.y1) return false;
    float k = (p.y - t.y0) / (t.y1 - t.y0);
    float xl = t.x0l + (t.x1l - t.x0l) * k, xr = t.x0r + (t.x1r - t.x0r) * k;
    return p.x >= xl && p.x < xr;
}

float dist_to_segment(Vec2 p, Vec2 a, Vec2 b) {
    Vec2 ab = b - a;
    float t = std::clamp(dot(p - a, ab) / std::max(dot(ab, ab), 1e-12f), 0.0f, 1.0f);
    return length(p - (a + ab * t));
}

// For grid points away from edges, "covered by exactly one trapezoid" must
// equal "inside according to the fill rule".
int membership_mismatches(const Flat& f, FillRule rule, Rect area, int n) {
    Tessellator t;
    std::vector<Trapezoid> traps;
    t.fill(f.pts, f.contours, rule, traps);
    int bad = 0;
    for (int iy = 0; iy < n; ++iy)
        for (int ix = 0; ix < n; ++ix) {
            Vec2 p{area.x + (ix + 0.37f) * area.w / float(n), area.y + (iy + 0.61f) * area.h / float(n)};
            float dmin = 1e9f;
            for (const Contour& c : f.contours)
                for (u32 i = 0; i < c.count; ++i)
                    dmin = std::min(dmin, dist_to_segment(p, f.pts[c.first + i], f.pts[c.first + (i + 1) % c.count]));
            if (dmin < 1e-3f) continue;
            int w = winding_number(f.pts, f.contours, p);
            bool inside = rule == FillRule::nonzero ? w != 0 : (w & 1) != 0;
            int cover = 0;
            for (const Trapezoid& z : traps) cover += in_trap(z, p);
            if (cover > 1 || (cover == 1) != inside) ++bad;
        }
    return bad;
}

}  // namespace

TEST(gfx_path_flatten_circle) {
    Path p;
    p.add_circle({50, 50}, 40);
    Flat f = flat(p, 0.05f);
    REQUIRE(f.contours.size() == 1);
    CHECK(f.contours[0].closed);
    const double want = std::numbers::pi * 40 * 40;
    CHECK(near(std::abs(shoelace_area(f.pts, f.contours)), want, 0.005));
    for (Vec2 v : f.pts) CHECK(std::abs(length(v - Vec2{50, 50}) - 40) < 0.06f);
}

TEST(gfx_path_svg_parse) {
    auto sq = Path::from_svg("M10 10 h20 v20 h-20 z");
    REQUIRE(sq.has_value());
    Rect b = sq->bounds();
    CHECK(b == Rect(10, 10, 20, 20));
    Flat f = flat(*sq);
    CHECK(near(shoelace_area(f.pts, f.contours), 400, 1e-6));

    // Arc through the top: sweep=1 is clockwise on screen.
    auto arc = Path::from_svg("M0 0 A10 10 0 0 1 20 0");
    REQUIRE(arc.has_value());
    Flat fa = flat(*arc);
    float min_y = 0;
    for (Vec2 v : fa.pts) min_y = std::min(min_y, v.y);
    CHECK(std::abs(min_y + 10) < 0.05f);
    CHECK(std::abs(fa.pts.back().x - 20) < 1e-4f);

    // Compact number syntax, implicit commands, relative curves, S/T reflection.
    auto c = Path::from_svg("m1.5.5l2-1 1e1,0.5c1 1 2 2 3 3s1 1 2 2q1-1 2 0t2 0z");
    CHECK(c.has_value());
    CHECK(!Path::from_svg("M10").has_value());
    CHECK(!Path::from_svg("X 1 2").has_value());
    CHECK(!Path::from_svg("M 0 0 L 1").has_value());
}

TEST(gfx_tessellate_simple_shapes_area) {
    // Square, both orientations.
    Path sq;
    sq.add_polygon(std::vector<Vec2>{{0, 0}, {10, 0}, {10, 10}, {0, 10}});
    CHECK(near(fill_area(flat(sq), FillRule::nonzero), 100, 1e-6));
    Path sq2;
    sq2.add_polygon(std::vector<Vec2>{{0, 0}, {0, 10}, {10, 10}, {10, 0}});
    CHECK(near(fill_area(flat(sq2), FillRule::nonzero), 100, 1e-6));

    // Concave L and a concave "comb".
    Path l;
    l.add_polygon(std::vector<Vec2>{{0, 0}, {4, 0}, {4, 6}, {10, 6}, {10, 10}, {0, 10}});
    Flat fl = flat(l);
    CHECK(near(fill_area(fl, FillRule::nonzero), std::abs(shoelace_area(fl.pts, fl.contours)), 1e-6));
    Path comb;
    comb.add_polygon(std::vector<Vec2>{{0, 0}, {1, 8}, {2, 0}, {3, 8}, {4, 0}, {5, 8}, {6, 0}, {6, 10}, {0, 10}});
    Flat fc = flat(comb);
    CHECK(near(fill_area(fc, FillRule::nonzero), std::abs(shoelace_area(fc.pts, fc.contours)), 1e-6));

    // Square with a hole: opposite orientation (nonzero) and same orientation (even-odd).
    Path hole;
    hole.add_polygon(std::vector<Vec2>{{0, 0}, {20, 0}, {20, 20}, {0, 20}});
    hole.add_polygon(std::vector<Vec2>{{5, 5}, {5, 15}, {15, 15}, {15, 5}});
    CHECK(near(fill_area(flat(hole), FillRule::nonzero), 300, 1e-6));
    Path hole_eo;
    hole_eo.add_polygon(std::vector<Vec2>{{0, 0}, {20, 0}, {20, 20}, {0, 20}});
    hole_eo.add_polygon(std::vector<Vec2>{{5, 5}, {15, 5}, {15, 15}, {5, 15}});
    CHECK(near(fill_area(flat(hole_eo), FillRule::even_odd), 300, 1e-6));
    CHECK(near(fill_area(flat(hole_eo), FillRule::nonzero), 400, 1e-6));

    // Rounded rect and circle with curves.
    Path rr;
    rr.add_rounded_rect({0, 0, 100, 60}, CornerRadii(12));
    Flat fr = flat(rr, 0.05f);
    CHECK(near(fill_area(fr, FillRule::nonzero), std::abs(shoelace_area(fr.pts, fr.contours)), 1e-5));
    const double rr_area = 100.0 * 60 - (4 - std::numbers::pi) * 144;
    CHECK(near(fill_area(fr, FillRule::nonzero), rr_area, 0.002));
}

TEST(gfx_tessellate_random_simple_polygons) {
    // Star-shaped polygons (random radius at sorted angles) are always simple.
    std::mt19937 rng(42);
    std::uniform_real_distribution<float> rad(5.0f, 100.0f);
    for (int iter = 0; iter < 200; ++iter) {
        int n = 3 + int(rng() % 60);
        std::vector<Vec2> pts;
        for (int i = 0; i < n; ++i) {
            float a = 2 * std::numbers::pi_v<float> * (float(i) + 0.3f * float(rng() % 100) / 100.0f) / float(n);
            float r = rad(rng);
            pts.push_back({200 + r * std::cos(a), 200 + r * std::sin(a)});
        }
        if (iter & 1) std::reverse(pts.begin(), pts.end());
        Path p;
        p.add_polygon(pts);
        Flat f = flat(p);
        double want = std::abs(shoelace_area(f.pts, f.contours));
        CHECK(near(fill_area(f, FillRule::nonzero), want, 1e-4));
        CHECK(near(fill_area(f, FillRule::even_odd), want, 1e-4));
    }
}

TEST(gfx_tessellate_self_intersecting) {
    // Pentagram: nonzero fills the centre pentagon, even-odd leaves it empty.
    std::vector<Vec2> star;
    for (int i = 0; i < 5; ++i) {
        float a = -std::numbers::pi_v<float> / 2 + float(i) * 4 * std::numbers::pi_v<float> / 5;
        star.push_back({50 + 40 * std::cos(a), 50 + 40 * std::sin(a)});
    }
    Path p;
    p.add_polygon(star);
    Flat f = flat(p);
    double nz = fill_area(f, FillRule::nonzero), eo = fill_area(f, FillRule::even_odd);
    CHECK(nz > eo * 1.2);
    CHECK(membership_mismatches(f, FillRule::nonzero, {0, 0, 100, 100}, 120) == 0);
    CHECK(membership_mismatches(f, FillRule::even_odd, {0, 0, 100, 100}, 120) == 0);

    // Random scribbles: never crash, never overlap, match the winding rule.
    std::mt19937 rng(7);
    for (int iter = 0; iter < 40; ++iter) {
        Path s;
        int contours = 1 + int(rng() % 3);
        for (int c = 0; c < contours; ++c) {
            int n = 3 + int(rng() % 25);
            std::vector<Vec2> pts;
            for (int i = 0; i < n; ++i) pts.push_back({float(rng() % 1000) / 10.0f, float(rng() % 1000) / 10.0f});
            s.add_polygon(pts);
        }
        Flat fs = flat(s);
        for (FillRule rule : {FillRule::nonzero, FillRule::even_odd}) {
            Tessellator t;
            std::vector<Trapezoid> traps;
            CHECK(t.fill(fs.pts, fs.contours, rule, traps));
            for (const Trapezoid& z : traps) {
                CHECK(std::isfinite(z.x0l) && std::isfinite(z.x1r));
                CHECK(z.y1 > z.y0);
                CHECK(z.x0r >= z.x0l && z.x1r >= z.x1l);
            }
            CHECK(trapezoid_area(traps) <= 100.0 * 100.0 + 1e-3);
            if (iter < 12) CHECK(membership_mismatches(fs, rule, {0, 0, 100, 100}, 60) <= 1);
        }
    }
}

TEST(gfx_tessellate_degenerate_input) {
    Tessellator t;
    std::vector<Trapezoid> traps;
    // Collinear, duplicate points, two-point contours, NaN and infinities.
    std::vector<Vec2> pts = {{0, 0}, {5, 5}, {10, 10}, {10, 10}, {3, 3}};
    std::vector<Contour> cs = {{0, 5, true}};
    t.fill(pts, cs, FillRule::nonzero, traps);
    CHECK(trapezoid_area(traps) < 1e-6);
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    std::vector<Vec2> bad = {{0, 0}, {nan, 5}, {10, inf}, {10, 0}, {0, 10}};
    std::vector<Contour> cb = {{0, 5, true}, {0, 2, true}};
    traps.clear();
    t.fill(bad, cb, FillRule::even_odd, traps);
    for (const Trapezoid& z : traps) CHECK(std::isfinite(z.y0) && std::isfinite(z.x0l));
    // Out-of-range contour is ignored.
    std::vector<Contour> oob = {{3, 100, true}};
    traps.clear();
    t.fill(bad, oob, FillRule::nonzero, traps);
    CHECK(traps.empty());
    // Coincident opposite edges cancel.
    Path p;
    p.add_polygon(std::vector<Vec2>{{0, 0}, {10, 0}, {10, 10}, {0, 10}});
    p.add_polygon(std::vector<Vec2>{{0, 0}, {0, 10}, {10, 10}, {10, 0}});
    CHECK(fill_area(flat(p), FillRule::nonzero) < 1e-6);
}

TEST(gfx_fill_fringe_points_outward) {
    // Fringe outer vertices (edge distance -1) must lie outside the fill for
    // every orientation and fill rule combination.
    for (int variant = 0; variant < 4; ++variant) {
        bool reverse_outer = variant & 1, same_orient_hole = variant & 2;
        std::vector<Vec2> outer = {{0, 0}, {40, 0}, {40, 40}, {0, 40}};
        std::vector<Vec2> inner = {{10, 10}, {10, 30}, {30, 30}, {30, 10}};
        if (reverse_outer) std::reverse(outer.begin(), outer.end());
        if (same_orient_hole != reverse_outer) std::reverse(inner.begin(), inner.end());
        // same_orient_hole: the hole runs the same way as the outer contour.
        Path p;
        p.add_polygon(outer);
        p.add_polygon(inner);
        Flat f = flat(p);
        FillRule rule = same_orient_hole ? FillRule::even_odd : FillRule::nonzero;
        AAMesh m;
        m.add_fill_fringe(f.pts, f.contours, rule, 1.0f);
        REQUIRE(!m.verts.empty());
        int checked = 0;
        for (const AAVertex& v : m.verts) {
            if (v.edge[0] > -0.5f) continue;
            // Corner vertices of reflex corners land exactly on the adjacent
            // edge (winding is ambiguous there); everything else must be outside.
            float dmin = 1e9f;
            for (const Contour& c : f.contours)
                for (u32 i = 0; i < c.count; ++i)
                    dmin = std::min(dmin, dist_to_segment(v.pos, f.pts[c.first + i], f.pts[c.first + (i + 1) % c.count]));
            if (dmin < 1e-3f) continue;
            int w = winding_number(f.pts, f.contours, v.pos);
            bool inside = rule == FillRule::nonzero ? w != 0 : (w & 1) != 0;
            CHECK(!inside);
            ++checked;
        }
        CHECK(checked > 8);
    }
}

TEST(gfx_stroke_mesh) {
    AAMesh m;
    std::vector<Vec2> pts = {{0, 0}, {50, 0}, {50, 30}, {10, 40}};
    for (LineJoin j : {LineJoin::miter, LineJoin::round, LineJoin::bevel})
        for (LineCap c : {LineCap::butt, LineCap::round, LineCap::square}) {
            m.clear();
            m.add_stroke(pts, Contour{0, 4, false}, 2.0f, j, c, 4.0f);
            CHECK(m.indices.size() % 3 == 0);
            CHECK(m.indices.size() >= 3 * 2 * 3);
            for (u32 i : m.indices) CHECK(i < m.verts.size());
            for (const AAVertex& v : m.verts) CHECK(std::isfinite(v.pos.x) && std::isfinite(v.edge[0]));
            // Everything stays within half width + AA margin (+ miter / square extension).
            for (const AAVertex& v : m.verts) CHECK(v.pos.x > -12 && v.pos.x < 62 && v.pos.y > -12 && v.pos.y < 52);
        }
    // Closed polygon stroke, a dot, a degenerate repeated point.
    m.clear();
    m.add_stroke(pts, Contour{0, 4, true}, 1.0f, LineJoin::miter, LineCap::butt, 4.0f);
    CHECK(!m.indices.empty());
    m.clear();
    std::vector<Vec2> dot = {{5, 5}};
    m.add_stroke(dot, Contour{0, 1, false}, 3.0f, LineJoin::round, LineCap::round, 4.0f);
    CHECK(!m.indices.empty());
    m.clear();
    m.add_stroke(dot, Contour{0, 1, false}, 3.0f, LineJoin::round, LineCap::butt, 4.0f);
    CHECK(m.indices.empty());
    // 180-degree reversal and hairline width.
    std::vector<Vec2> rev = {{0, 0}, {20, 0}, {5, 0}};
    m.clear();
    m.add_stroke(rev, Contour{0, 3, false}, 0.25f, LineJoin::miter, LineCap::butt, 4.0f);
    CHECK(!m.indices.empty());
}
