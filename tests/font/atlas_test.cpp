#include "base/test.hpp"
#include "font_test_util.hpp"

using namespace mn;
using namespace mn::font;

namespace {

bool overlaps(const IRect& a, const IRect& b, int pad) {
    return a.x < b.x + b.w + pad && b.x < a.x + a.w + pad && a.y < b.y + b.h + pad && b.y < a.y + a.h + pad;
}

}  // namespace

TEST(atlas_packing_no_overlap) {
    Atlas::Config cfg;
    cfg.initial_size = 256;
    cfg.max_size = 256;
    cfg.max_pages = 1;
    Atlas atlas(cfg);
    std::vector<IRect> placed;
    u32 seed = 12345;
    auto rnd = [&](int lo, int hi) {
        seed = seed * 1664525u + 1013904223u;
        return lo + static_cast<int>((seed >> 8) % static_cast<u32>(hi - lo + 1));
    };
    for (int i = 0; i < 400; ++i) {
        int w = rnd(2, 14), h = rnd(4, 18);
        u64 epoch = atlas.epoch();
        auto a = atlas.allocate(w, h);
        REQUIRE(a.has_value());
        if (atlas.epoch() != epoch) break;  // page full: stop before the reset
        const IRect& r = a->rect;
        CHECK(r.x >= 0 && r.y >= 0 && r.x + r.w <= 256 && r.y + r.h <= 256);
        CHECK_EQ(r.w, w);
        CHECK_EQ(r.h, h);
        for (const IRect& o : placed) CHECK(!overlaps(r, o, 1 - 1));  // padding keeps a 1px gap
        for (const IRect& o : placed) {
            bool gap_ok = r.x >= o.x + o.w + 1 || o.x >= r.x + r.w + 1 || r.y >= o.y + o.h + 1 || o.y >= r.y + r.h + 1;
            CHECK(gap_ok);
        }
        placed.push_back(r);
        std::vector<u8> px(static_cast<size_t>(w) * h, 200);
        atlas.write(*a, px.data(), static_cast<size_t>(w));
    }
    CHECK(placed.size() > 250);  // skyline packs densely
    // Dirty rects cover every write.
    const AtlasPage& page = atlas.pages()[0];
    for (const IRect& r : placed) {
        bool covered = false;
        for (const IRect& d : page.dirty_rects())
            if (r.x >= d.x && r.y >= d.y && r.x + r.w <= d.x + d.w && r.y + r.h <= d.y + d.h) covered = true;
        CHECK(covered);
        CHECK_EQ(page.pixels()[static_cast<size_t>(r.y) * 256 + r.x], 200);
    }
    CHECK(page.dirty_rects().size() <= 48);
    atlas.clear_dirty();
    CHECK(page.dirty_rects().empty());
}

TEST(atlas_growth_and_pages) {
    Atlas::Config cfg;
    cfg.initial_size = 64;
    cfg.max_size = 128;
    cfg.max_pages = 2;
    Atlas atlas(cfg);
    auto a = atlas.allocate(40, 40);
    REQUIRE(a);
    std::vector<u8> px(40 * 40, 99);
    atlas.write(*a, px.data(), 40);
    REQUIRE(atlas.pages().size() == 1);
    CHECK_EQ(atlas.pages()[0].width(), 64);
    u64 gen = atlas.pages()[0].generation();
    auto b = atlas.allocate(40, 40);  // does not fit in 64x64 next to the first: grows to 128
    REQUIRE(b);
    CHECK_EQ(atlas.pages()[0].width(), 128);
    CHECK(atlas.pages()[0].generation() != gen);
    // Contents survive growth.
    CHECK_EQ(atlas.pages()[0].pixels()[static_cast<size_t>(a->rect.y) * 128 + a->rect.x], 99);
    CHECK_EQ(atlas.epoch(), 0u);
    // Fill the page, then a second page appears.
    for (int i = 0; i < 20 && atlas.pages().size() == 1; ++i) REQUIRE(atlas.allocate(40, 40));
    CHECK_EQ(atlas.pages().size(), 2u);
    CHECK_EQ(atlas.epoch(), 0u);
    // Too large for any page.
    CHECK(!atlas.allocate(200, 10));
    CHECK(!atlas.allocate(0, 10));
}

TEST(atlas_eviction_resets_lru_page) {
    Atlas::Config cfg;
    cfg.initial_size = 64;
    cfg.max_size = 64;
    cfg.max_pages = 2;
    Atlas atlas(cfg);
    // 30x30 + 1px padding: exactly four rectangles per 64x64 page.
    for (int i = 0; i < 4; ++i) {
        auto a = atlas.allocate(30, 30);
        REQUIRE(a);
        CHECK_EQ(a->page, 0u);
    }
    atlas.begin_frame();
    for (int i = 0; i < 4; ++i) {
        auto a = atlas.allocate(30, 30);
        REQUIRE(a);
        CHECK_EQ(a->page, 1u);
    }
    CHECK_EQ(atlas.epoch(), 0u);
    atlas.begin_frame();
    atlas.touch(0);
    u64 epoch = atlas.epoch();
    auto c = atlas.allocate(30, 30);
    REQUIRE(c);
    CHECK_EQ(atlas.epoch(), epoch + 1);
    CHECK_EQ(atlas.last_evicted_page(), 1u);  // page 1 was used least recently
    CHECK_EQ(c->page, 1u);
    CHECK_EQ(atlas.pages()[1].dirty_rects().size(), 1u);
    CHECK_EQ(atlas.pages()[1].dirty_rects()[0].w, 64);  // full re-upload after reset
}
