#include <cmath>
#include <limits>

#include "base/test.hpp"
#include "font_test_util.hpp"

using namespace mn;
using namespace mn::font;

namespace {

double area(const Bitmap& b) {
    double s = 0;
    for (u8 v : b.pixels) s += v / 255.0;
    return s;
}

double area_into(const Path& p, const Transform& t, int w, int h, const RasterOptions& o = {}) {
    std::vector<u8> buf(static_cast<size_t>(w) * h, 0xAB);
    rasterize_into(p, t, w, h, buf.data(), static_cast<size_t>(w), o);
    double s = 0;
    for (u8 v : buf) s += v / 255.0;
    return s;
}

bool near(double a, double b, double rel) { return std::fabs(a - b) <= rel * std::fabs(b); }

}  // namespace

TEST(raster_filled_square_area) {
    Path p;
    p.add_rect(0.5f, 0.25f, 10.f, 10.f);
    Bitmap b = rasterize(p, Transform{});
    CHECK_EQ(b.width, 11);
    CHECK_EQ(b.height, 11);
    CHECK_EQ(b.left, 0);
    CHECK_EQ(b.top, 0);
    CHECK(near(area(b), 100.0, 0.002));
    // Fully covered interior pixels are exactly 255; edges are half/quarter covered.
    CHECK_EQ(b.at(5, 5), 255);
    CHECK(std::abs(b.at(0, 5) - 128) <= 1);
    CHECK(std::abs(b.at(5, 0) - 191) <= 1);
    // Integer-aligned square: crisp edges.
    Path q;
    q.add_rect(2.f, 3.f, 4.f, 5.f);
    Bitmap c = rasterize(q, Transform{});
    CHECK_EQ(c.width, 4);
    CHECK_EQ(c.height, 5);
    for (u8 v : c.pixels) CHECK_EQ(v, 255);
}

TEST(raster_rotated_shapes_conserve_area) {
    for (float deg : {0.f, 13.f, 30.f, 45.f, 77.f}) {
        Path p;
        p.add_rect(-20.f, -12.f, 40.f, 24.f);
        Transform t = Transform::rotate(deg * 3.14159265f / 180.f).then(Transform::translate(50.3f, 40.7f));
        CHECK(near(area(rasterize(p, t)), 960.0, 0.002));
    }
    // Curves: with fine flattening the coverage equals the analytic area; the
    // default tolerance (inscribed polygon) stays within a fraction of a percent.
    RasterOptions fine;
    fine.tolerance = 0.005f;
    Path circle;
    circle.add_circle(0.f, 0.f, 30.f);
    double expect = 3.14159265 * 900.0;
    CHECK(near(area(rasterize(circle, Transform::translate(40.25f, 40.6f), fine)), expect, 0.0005));
    CHECK(near(area(rasterize(circle, Transform::translate(40.25f, 40.6f))), expect, 0.003));
    // Ellipse under a shear: area is invariant.
    Path e;
    e.add_ellipse(0.f, 0.f, 25.f, 10.f);
    CHECK(near(area(rasterize(e, Transform::shear_x(0.4f).then(Transform::translate(60.f, 30.f)), fine)),
               3.14159265 * 250.0, 0.001));
}

TEST(raster_winding_rules) {
    // Two overlapping squares wound the same way: non-zero fills the union.
    Path same;
    same.add_rect(0.f, 0.f, 20.f, 20.f);
    same.add_rect(10.f, 10.f, 20.f, 20.f);
    CHECK(near(area(rasterize(same, Transform{})), 700.0, 0.002));
    RasterOptions eo;
    eo.fill = FillRule::evenodd;
    CHECK(near(area(rasterize(same, Transform{}, eo)), 600.0, 0.002));
    // Opposite winding: a hole.
    Path hole;
    hole.add_rect(0.f, 0.f, 30.f, 30.f);
    hole.move_to(10.f, 10.f);
    hole.line_to(10.f, 20.f);
    hole.line_to(20.f, 20.f);
    hole.line_to(20.f, 10.f);
    hole.close();
    CHECK(near(area(rasterize(hole, Transform{})), 800.0, 0.002));
    // Triple overlap stays fully covered.
    Path triple;
    for (int i = 0; i < 3; ++i) triple.add_rect(0.f, 0.f, 8.f, 8.f);
    CHECK(near(area(rasterize(triple, Transform{})), 64.0, 0.002));
}

TEST(raster_clipping) {
    Path p;
    p.add_rect(-10.f, -10.f, 30.f, 30.f);  // covers [0,20)^2 of a 16x16 target fully
    CHECK(near(area_into(p, Transform{}, 16, 16), 256.0, 1e-4));
    Path tri;  // triangle crossing the left and right edges
    tri.move_to(-8.f, 0.f);
    tri.line_to(24.f, 0.f);
    tri.line_to(8.f, 16.f);
    tri.close();
    // Exact area inside [0,16]x[0,16]: total 256 minus the two clipped corner triangles.
    double inside = 256.0 - 0.5 * 8 * 8 * 2;
    CHECK(near(area_into(tri, Transform{}, 16, 16), inside, 0.003));
    // Entirely outside -> zero, and the buffer is overwritten.
    Path far;
    far.add_rect(100.f, 100.f, 5.f, 5.f);
    CHECK_EQ(area_into(far, Transform{}, 8, 8), 0.0);
}

TEST(raster_curves_and_svg) {
    Path p;
    REQUIRE(parse_svg_path("M0 0 H10 V10 H0 Z", p));
    CHECK(near(area(rasterize(p, Transform::translate(1.f, 1.f))), 100.0, 1e-3));
    Path c;
    REQUIRE(parse_svg_path("M 0 10 A 10 10 0 1 0 20 10 A 10 10 0 1 0 0 10 Z", c));
    RasterOptions fine;
    fine.tolerance = 0.005f;
    CHECK(near(area(rasterize(c, Transform::translate(2.f, 2.f), fine)), 3.14159265 * 100.0, 0.001));
    CHECK(near(area(rasterize(c, Transform::translate(2.f, 2.f))), 3.14159265 * 100.0, 0.01));
    // Relative commands, implicit repeats, smooth curves and compact numbers.
    Path r;
    REQUIRE(parse_svg_path("m2,2l10,0 0,10-10,0zM20 2c5 0 5 10 0 10s-5-10 0-10zq1 1 2 0t2 0z", r));
    CHECK(!rasterize(r, Transform{}).empty());
    Path bad;
    CHECK(!parse_svg_path("M 1 2 L 3", bad));
    CHECK(!parse_svg_path("X10", bad));
    // Quadratic circle approximation through the flattener: tight area.
    Path q;
    q.move_to(10.f, 0.f);
    q.quad_to(20.f, 0.f, 20.f, 10.f);
    q.quad_to(20.f, 20.f, 10.f, 20.f);
    q.quad_to(0.f, 20.f, 0.f, 10.f);
    q.quad_to(0.f, 0.f, 10.f, 0.f);
    q.close();
    // Coarse and 8x supersampled renders agree on the area.
    double coarse = area(rasterize(q, Transform{}));
    double supersampled = area(rasterize(q, Transform::scale(8.f, 8.f))) / 64.0;
    CHECK(near(coarse, supersampled, 0.01));
}

TEST(raster_embolden_and_curve) {
    Path p;
    p.add_rect(10.f, 10.f, 20.f, 20.f);
    RasterOptions o;
    o.embolden_x = 2.f;
    o.embolden_y = 2.f;
    CHECK(near(area(rasterize(p, Transform{}, o)), 22.0 * 22.0, 0.003));
    // Emboldening a ring thickens the stroke on both sides.
    Path inner;
    inner.add_circle(30.f, 30.f, 15.f);
    Path ring2;
    ring2.add_circle(30.f, 30.f, 20.f);
    Path rev;  // reverse inner circle
    const auto& pts = inner.points();
    rev.move_to(pts[0].x, pts[0].y);
    for (size_t i = pts.size() - 1; i >= 3; i -= 3) rev.cubic_to(pts[i - 1].x, pts[i - 1].y, pts[i - 2].x, pts[i - 2].y, pts[i - 3].x, pts[i - 3].y);
    rev.close();
    ring2.append(rev, Transform{});
    double base = area(rasterize(ring2, Transform{}));
    CHECK(near(base, 3.14159265 * (400.0 - 225.0), 0.01));
    RasterOptions ob;
    ob.embolden_x = ob.embolden_y = 2.f;
    CHECK(near(area(rasterize(ring2, Transform{}, ob)), 3.14159265 * (21.0 * 21.0 - 14.0 * 14.0), 0.02));

    CoverageCurve c = make_coverage_curve(1.4f, 0.2f);
    CHECK_EQ(c[0], 0);
    CHECK_EQ(c[255], 255);
    for (int i = 1; i < 256; ++i) CHECK(c[static_cast<size_t>(i)] >= c[static_cast<size_t>(i - 1)]);
    CHECK(c[128] > 128);  // gamma > 1 darkens mid coverage
    for (int i = 0; i < 256; ++i) CHECK_EQ(identity_curve()[static_cast<size_t>(i)], i);
}

TEST(raster_hostile_input) {
    Path p;
    float nan = std::numeric_limits<float>::quiet_NaN();
    p.move_to(0.f, 0.f);
    p.line_to(nan, 5.f);
    p.line_to(5.f, 5.f);
    CHECK(rasterize(p, Transform{}).empty());
    Path huge;
    huge.add_rect(0.f, 0.f, 1e6f, 1e6f);
    CHECK(rasterize(huge, Transform{}).empty());  // over kMaxBitmapDim
    Path inf;
    inf.add_rect(0.f, 0.f, 10.f, 10.f);
    CHECK(rasterize(inf, Transform::scale(std::numeric_limits<float>::infinity(), 1.f)).empty());
    Path degenerate;
    degenerate.move_to(1.f, 1.f);
    degenerate.line_to(1.f, 1.f);
    degenerate.close();
    CHECK(rasterize(degenerate, Transform{}).empty());
    Path empty;
    CHECK(rasterize(empty, Transform{}).empty());
    std::vector<u8> buf(16, 7);
    rasterize_into(empty, Transform{}, 4, 4, buf.data(), 4);
    for (u8 v : buf) CHECK_EQ(v, 0);
}
