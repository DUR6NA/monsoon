// DrawList recording: batching, painter's order, transforms, clipping,
// opacity, paint encoding, zero steady-state allocations and the CPU budget.
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <vector>

#include "base/test.hpp"
#include "gfx/draw_list.hpp"

// Allocation counter for the steady-state test (replaces global new for this
// test executable only).
static std::atomic<long long> g_allocs{0};
// GCC cannot tell that these replacement functions pair malloc with free.
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmismatched-new-delete"
#endif
void* operator new(std::size_t n) {
    g_allocs.fetch_add(1, std::memory_order_relaxed);
    if (void* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

using namespace mn;
using namespace mn::gfx;

namespace {

Color c8(u8 v) { return {v, v, v, 255}; }

void record_heavy_frame(DrawList& dl, const std::vector<GlyphQuad>& glyphs, const Path& icon,
                        const std::vector<Vec2>& graph) {
    dl.reset(1.5f);
    // 10k rect instances: a 100x100 grid of rounded, bordered cells.
    for (int y = 0; y < 100; ++y)
        for (int x = 0; x < 100; ++x)
            dl.rect({float(x) * 8, float(y) * 6, 7, 5}, c8(u8(x + y)), CornerRadii(1.5f),
                    (x & 7) == 0 ? Border{1, Color{255, 255, 255, 30}} : Border{});
    // 5k glyphs.
    dl.glyphs(1, glyphs, Color::white());
    // A few paths and a graph (not part of the budget, but exercised).
    dl.fill_path(icon, Color::hex(0x7AA2F7));
    dl.polyline(graph, 2, Color::hex(0x9ECE6A), LineJoin::round);
}

}  // namespace

TEST(gfx_batching_merges_and_breaks) {
    DrawList dl;
    dl.reset(1);
    GlyphQuad g{{0, 0, 8, 8}, {0, 0, 0.1f, 0.1f}};
    dl.rect({0, 0, 10, 10}, Color::black());                 // quads, tex 0
    dl.rect({10, 0, 10, 10}, Color::white(), CornerRadii(3)); // merges
    dl.glyphs(7, std::span(&g, 1), Color::white());          // merges, batch now uses tex 7
    dl.shadow({0, 0, 10, 10}, CornerRadii(2), 8, 0, Color{0, 0, 0, 100});  // merges (no texture)
    dl.image({0, 0, 5, 5}, 9);                               // texture 9: new batch
    dl.glyphs(7, std::span(&g, 1), Color::white());          // back to 7: new batch
    Path p;
    p.add_rect({0, 0, 20, 20});
    dl.fill_path(p, Color::white());                         // mesh batch
    std::vector<Vec2> line = {{0, 0}, {10, 5}, {20, 0}};
    dl.polyline(line, 2, Color::white());                    // merges into mesh
    dl.line({0, 0}, {5, 5}, 1, Color::white());              // quads again

    auto b = dl.batches();
    REQUIRE(b.size() == 5);
    CHECK(b[0].kind == Batch::Kind::quads);
    CHECK_EQ(b[0].texture, 7u);
    CHECK_EQ(b[0].first, 0u);
    CHECK_EQ(b[0].count, 4u);
    CHECK_EQ(b[1].texture, 9u);
    CHECK_EQ(b[1].count, 1u);
    CHECK_EQ(b[2].texture, 7u);
    CHECK_EQ(b[2].first, 5u);
    CHECK(b[3].kind == Batch::Kind::mesh);
    CHECK_EQ(b[3].count, u32(dl.mesh_indices().size()));
    CHECK(b[4].kind == Batch::Kind::quads);
    CHECK_EQ(b[4].first, 6u);
    CHECK_EQ(dl.quads().size(), size_t(7));

    // Painter's order inside the merged batch is the call order.
    auto q = dl.quads();
    CHECK_EQ(q[0].flags & flag::kind_mask, u32(quad_kind::rect));
    CHECK_EQ(q[2].flags & flag::kind_mask, u32(quad_kind::glyph));
    CHECK_EQ(q[3].flags & flag::kind_mask, u32(quad_kind::shadow));
    CHECK_EQ(q[6].flags & flag::kind_mask, u32(quad_kind::segment));
    for (u32 i : dl.mesh_indices()) CHECK(i < dl.mesh_vertices().size());

    // reset() clears everything.
    dl.reset(2);
    CHECK(dl.empty());
    CHECK(dl.quads().empty());
}

TEST(gfx_transform_clip_opacity) {
    DrawList dl;
    dl.reset(1.5f);
    dl.push_transform({10, 20}, 2);
    dl.rect({1, 1, 2, 2}, Color::white(), CornerRadii(1));
    dl.pop_transform();
    REQUIRE(dl.quads().size() == 1);
    const QuadInstance& r = dl.quads()[0];
    CHECK_EQ(r.rect[0], (1 * 2 + 10) * 1.5f);
    CHECK_EQ(r.rect[1], (1 * 2 + 20) * 1.5f);
    CHECK_EQ(r.rect[2], (3 * 2 + 10) * 1.5f);
    CHECK_EQ(r.radii[0], 1 * 2 * 1.5f);

    // Clip: culls fully outside, stores integer device bounds, nests by intersection.
    dl.reset(2);
    dl.push_clip({0, 0, 10.2f, 10}, 3);
    dl.rect({20, 20, 5, 5}, Color::white());
    CHECK(dl.quads().empty());
    dl.rect({5, 5, 10, 10}, Color::white());
    REQUIRE(dl.quads().size() == 1);
    CHECK_EQ(dl.quads()[0].clip[2], u16(20));
    CHECK_EQ(dl.quads()[0].clip_radius, 6.0f);
    dl.push_clip({5, 5, 100, 100});
    dl.rect({6, 6, 1, 1}, Color::white());
    CHECK_EQ(dl.quads()[1].clip[0], u16(10));
    CHECK_EQ(dl.quads()[1].clip[2], u16(20));
    CHECK_EQ(dl.quads()[1].clip_radius, 5.0f);  // parent rounding kept, clamped to the smaller clip
    dl.pop_clip();
    dl.pop_clip();
    dl.pop_clip();  // unbalanced pops are ignored
    dl.rect({200, 200, 1, 1}, Color::white());
    CHECK_EQ(dl.quads().size(), size_t(3));
    CHECK_EQ(dl.quads()[2].clip[2], u16(65535));

    // Opacity multiplies alpha, nested.
    dl.reset(1);
    dl.push_opacity(0.5f);
    dl.push_opacity(0.5f);
    dl.rect({0, 0, 1, 1}, Color{255, 0, 0, 200});
    dl.pop_opacity();
    dl.rect({0, 0, 1, 1}, Color{255, 0, 0, 200});
    dl.pop_opacity();
    CHECK_EQ(dl.quads()[0].colors[0] >> 24, 50u);
    CHECK_EQ(dl.quads()[1].colors[0] >> 24, 100u);

    // Invisible and empty things record nothing.
    dl.reset(1);
    dl.rect({0, 0, 0, 10}, Color::white());
    dl.rect({0, 0, 10, 10}, Color::transparent());
    dl.circle({5, 5}, 0, Color::white());
    dl.line({0, 0}, {0, 0}, 2, Color::white());
    dl.glyphs(0, {}, Color::white());
    CHECK(dl.empty());
}

TEST(gfx_paint_encoding) {
    DrawList dl;
    dl.reset(1);
    // Gradient fill + solid border.
    dl.rect({0, 0, 100, 50}, Paint::linear(90, Color::black(), Color::white()), CornerRadii(4),
            Border{2, Color{255, 0, 0, 255}});
    // Solid fill + gradient border: roles swap.
    dl.rect({0, 0, 100, 50}, Color::black(), {}, Border{1, Paint::linear(0, Color::white(), Color::black())});
    // Both gradients: two instances.
    dl.rect({0, 0, 100, 50}, Paint::radial({0.5f, 0.5f}, {1, 1}, {{0, Color::white()}, {1, Color::black()}}), {},
            Border{1, Paint::linear(0, Color::white(), Color::black())});
    auto q = dl.quads();
    REQUIRE(q.size() == 4);
    CHECK((q[0].flags >> flag::paint_shift & 3u) == 1u);
    CHECK(q[0].flags & flag::border);
    CHECK(!(q[0].flags & flag::paint_on_border));
    CHECK_EQ(q[0].param, 2.0f);
    CHECK_EQ(q[0].border_color, Color(255, 0, 0, 255).packed());
    // CSS 90deg: left to right across the full width.
    CHECK_EQ(q[0].geom[0], 0.0f);
    CHECK_EQ(q[0].geom[2], 100.0f);
    CHECK(q[1].flags & flag::paint_on_border);
    CHECK_EQ(q[1].border_color, Color::black().packed());
    CHECK((q[2].flags >> flag::paint_shift & 3u) == 2u);
    CHECK(!(q[2].flags & flag::border));
    CHECK(q[3].flags & flag::paint_on_border);
    // Radial relative: centre at the middle, radius = half size.
    CHECK_EQ(q[2].geom[0], 50.0f);
    CHECK_EQ(q[2].geom[2], 50.0f);
    CHECK_EQ(q[2].geom[3], 25.0f);

    // Four stops, offsets packed into bytes.
    dl.reset(1);
    dl.rect({0, 0, 10, 10}, Paint::linear(180, {{0, c8(0)}, {0.25f, c8(50)}, {0.5f, c8(100)}, {1, c8(200)}}));
    CHECK_EQ(dl.quads()[0].stops, 0xFF804000u);
}

TEST(gfx_steady_state_zero_allocations_and_budget) {
    std::vector<GlyphQuad> glyphs;
    for (int i = 0; i < 5000; ++i)
        glyphs.push_back({{float(i % 100) * 9, float(i / 100) * 14, 8, 12},
                          {float(i % 16) / 16, float(i / 16 % 16) / 16, 1 / 16.0f, 1 / 16.0f}});
    auto icon = Path::from_svg("M12 2l3 7h7l-5.5 4.5 2 7.5-6.5-4.5-6.5 4.5 2-7.5L2 9h7z");
    REQUIRE(icon.has_value());
    std::vector<Vec2> graph;
    for (int i = 0; i < 300; ++i) graph.push_back({float(i) * 3, 100 + 40 * std::sin(float(i) * 0.1f)});

    DrawList dl;
    record_heavy_frame(dl, glyphs, *icon, graph);  // warm-up grows capacity
    record_heavy_frame(dl, glyphs, *icon, graph);
    CHECK(dl.quads().size() >= 15000);

    long long before = g_allocs.load();
    for (int i = 0; i < 10; ++i) record_heavy_frame(dl, glyphs, *icon, graph);
    long long allocs = g_allocs.load() - before;
    CHECK_EQ(allocs, 0ll);

    // CPU budget: 10k rect instances + 5k glyphs per frame.
    DrawList budget;
    auto frame = [&] {
        budget.reset(1.5f);
        for (int y = 0; y < 100; ++y)
            for (int x = 0; x < 100; ++x)
                budget.rect({float(x) * 8, float(y) * 6, 7, 5}, c8(u8(x + y)), CornerRadii(1.5f));
        budget.glyphs(1, glyphs, Color::white());
    };
    frame();
    const int n = 200;
    auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < n; ++i) frame();
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / n;
    std::fprintf(stderr, "    record 10k rects + 5k glyphs: %.3f ms/frame\n", ms);
#ifdef NDEBUG
    CHECK(ms < 1.0);
#endif
}
