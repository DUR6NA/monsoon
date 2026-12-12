#include <cstdio>
#include <chrono>
#include <cstring>
#include <limits>

#include "base/test.hpp"
#include "font_test_util.hpp"

using namespace mn;
using namespace mn::font;

namespace {

TextEngine::Config offline_config() {
    TextEngine::Config c;
    c.system_fallback = false;  // deterministic: embedded fonts only
    return c;
}

TextStyle style(float size) {
    TextStyle s;
    s.size_px = size;
    return s;
}

bool has_ellipsis(const Layout& l, size_t line) {
    const LayoutLine& ln = l.lines[line];
    for (u32 k = 0; k < ln.cluster_count; ++k)
        if (l.clusters[ln.cluster_begin + k].ellipsis) return true;
    return false;
}

const char* kSentence =
    "The quick brown fox jumps over the lazy dog while the torrent keeps seeding at full speed.";

}  // namespace

TEST(layout_measure_basics) {
    TextEngine eng(offline_config());
    TextMetrics m = eng.measure("Hello", style(14));
    CHECK(m.width > 20 && m.width < 50);
    CHECK_EQ(m.lines, 1u);
    CHECK(m.line_height >= 16 && m.line_height <= 18);
    CHECK(m.ascent > 10 && m.descent > 2);
    CHECK(eng.measure("Hello world", style(14)).width > m.width);
    CHECK(eng.measure("Hello", style(28)).width > m.width * 1.9f);
    // Trailing spaces do not count; hard breaks make lines.
    CHECK(std::fabs(eng.measure("Hello   ", style(14)).width - m.width) < 0.01f);
    TextMetrics two = eng.measure("Hello\nworld!", style(14));
    CHECK_EQ(two.lines, 2u);
    CHECK(two.height == two.line_height * 2);
    // Kerning tightens "AV".
    float av = eng.measure("AV", style(40)).width;
    float a_v = eng.measure("A", style(40)).width + eng.measure("V", style(40)).width;
    CHECK(av < a_v - 1.f);
    // Letter spacing adds per cluster.
    TextStyle spaced = style(14);
    spaced.letter_spacing = 2.f;
    CHECK(std::fabs(eng.measure("Hello", spaced).width - (m.width + 8.f)) < 2.1f);
    // Weight selects a wider face.
    TextStyle bold = style(14);
    bold.weight = 700;
    CHECK(eng.measure("Hello", bold).width > m.width);
    // Monospace family.
    TextStyle mono = style(14);
    mono.family = "JetBrains Mono";
    CHECK(std::fabs(eng.measure("iiii", mono).width - eng.measure("MMMM", mono).width) < 0.01f);
}

TEST(layout_word_wrap) {
    TextEngine eng(offline_config());
    LayoutOptions o;
    o.max_width = 200;
    auto l = eng.layout(kSentence, style(14), o);
    REQUIRE(l);
    CHECK(l->lines.size() >= 3);
    std::string_view text = kSentence;
    u32 expect_begin = 0;
    for (size_t i = 0; i < l->lines.size(); ++i) {
        const LayoutLine& ln = l->lines[i];
        CHECK(ln.width <= 200.01f);
        CHECK_EQ(ln.byte_begin, expect_begin);
        expect_begin = ln.byte_end;
        if (i + 1 < l->lines.size()) CHECK(text[ln.byte_end - 1] == ' ');  // broke after a space
        CHECK_EQ(ln.top, static_cast<float>(i) * ln.height);
        CHECK(ln.baseline > ln.top && ln.baseline < ln.top + ln.height);
    }
    CHECK_EQ(l->lines.back().byte_end, static_cast<u32>(text.size()));
    CHECK(l->height == l->lines.size() * l->lines[0].height);
    CHECK(!l->glyphs.empty());
    // Glyph bytes are cluster starts and glyphs stay inside the wrap width (plus overhang).
    for (const PositionedGlyph& g : l->glyphs) {
        CHECK(g.byte_index < text.size());
        CHECK(g.dst.x >= -2.f && g.dst.x + g.dst.w <= 203.f);
    }
}

TEST(layout_long_token_and_char_wrap) {
    TextEngine eng(offline_config());
    std::string name = "Some.Really.Long.Torrent.Name.2024.S01E01.1080p.WEB-DL.DDP5.1.H.264-GROUP.mkv";
    LayoutOptions o;
    o.max_width = 120;
    auto l = eng.layout(name, style(14), o);
    CHECK(l->lines.size() >= 4);
    for (const LayoutLine& ln : l->lines) CHECK(ln.width <= 120.01f);
    // Breaks land on soft points (after '.', '-' ...) rather than mid-word where possible.
    int soft = 0;
    for (size_t i = 0; i + 1 < l->lines.size(); ++i) {
        char c = name[l->lines[i].byte_end - 1];
        if (c == '.' || c == '-' || c == '_') ++soft;
    }
    CHECK(soft >= static_cast<int>(l->lines.size()) - 2);
    o.wrap = Wrap::character;
    auto c = eng.layout(name, style(14), o);
    for (const LayoutLine& ln : c->lines) CHECK(ln.width <= 120.01f);
    // Character wrapping fills lines more tightly.
    CHECK(c->lines.size() <= l->lines.size());
    // A single glyph wider than the box still makes progress.
    o.max_width = 3;
    auto tiny = eng.layout("WWW", style(14), o);
    CHECK_EQ(tiny->lines.size(), 3u);
}

TEST(layout_hard_breaks_and_empty) {
    TextEngine eng(offline_config());
    auto l = eng.layout("a\nbb\r\nccc\n", style(14));
    REQUIRE(l->lines.size() == 4);
    CHECK_EQ(l->lines[0].byte_begin, 0u);
    CHECK_EQ(l->lines[0].byte_end, 1u);
    CHECK(l->lines[0].hard_break);
    CHECK_EQ(l->lines[1].byte_begin, 2u);
    CHECK_EQ(l->lines[1].byte_end, 4u);
    CHECK_EQ(l->lines[2].byte_begin, 6u);
    CHECK_EQ(l->lines[3].byte_begin, 10u);
    CHECK_EQ(l->lines[3].cluster_count, 0u);
    auto e = eng.layout("", style(14));
    REQUIRE(e->lines.size() == 1);
    CHECK(e->glyphs.empty());
    CHECK_EQ(e->hit_test(10, 5), 0u);
    RectF c = e->caret_rect(0);
    CHECK(c.h > 0);
    // Wrap none keeps long lines whole.
    LayoutOptions none;
    none.wrap = Wrap::none;
    none.max_width = 50;
    auto n = eng.layout(kSentence, style(14), none);
    CHECK_EQ(n->lines.size(), 1u);
    CHECK(n->width > 50);
}

TEST(layout_ellipsis_end) {
    TextEngine eng(offline_config());
    LayoutOptions o;
    o.max_width = 150;
    o.wrap = Wrap::none;
    o.ellipsis = Ellipsis::end;
    auto l = eng.layout(kSentence, style(14), o);
    REQUIRE(l->lines.size() == 1);
    CHECK(l->truncated);
    CHECK(l->lines[0].truncated);
    CHECK(l->lines[0].width <= 150.01f);
    CHECK(l->lines[0].width > 120.f);
    const LayoutCluster& last = l->clusters[l->lines[0].cluster_begin + l->lines[0].cluster_count - 1];
    CHECK(last.ellipsis);
    CHECK_EQ(last.byte_end, static_cast<u32>(std::strlen(kSentence)));
    // Short text is untouched.
    auto s = eng.layout("Short", style(14), o);
    CHECK(!s->truncated);
    // max_lines with wrapping: ellipsis on the last kept line.
    LayoutOptions ml;
    ml.max_width = 200;
    ml.max_lines = 2;
    ml.ellipsis = Ellipsis::end;
    auto m = eng.layout(kSentence, style(14), ml);
    REQUIRE(m->lines.size() == 2);
    CHECK(m->truncated);
    CHECK(has_ellipsis(*m, 1));
    CHECK(!has_ellipsis(*m, 0));
    CHECK(m->lines[1].width <= 200.01f);
    // max_lines without ellipsis just drops lines.
    ml.ellipsis = Ellipsis::none;
    auto d = eng.layout(kSentence, style(14), ml);
    CHECK_EQ(d->lines.size(), 2u);
    CHECK(!has_ellipsis(*d, 1));
}

TEST(layout_ellipsis_middle) {
    TextEngine eng(offline_config());
    std::string name = "[Group] Some.Really.Long.Torrent.Name.2024.S01E01.1080p.WEB-DL.DDP5.1.H.264-GROUP.mkv";
    LayoutOptions o;
    o.max_width = 260;
    o.wrap = Wrap::none;
    o.ellipsis = Ellipsis::middle;
    auto l = eng.layout(name, style(14), o);
    REQUIRE(l->lines.size() == 1);
    const LayoutLine& ln = l->lines[0];
    CHECK(ln.truncated);
    CHECK(ln.width <= 260.01f);
    CHECK(ln.width > 230.f);
    REQUIRE(ln.cluster_count > 10);
    const LayoutCluster* cs = &l->clusters[ln.cluster_begin];
    CHECK_EQ(cs[0].byte_begin, 0u);                                     // keeps the start
    CHECK_EQ(cs[ln.cluster_count - 1].byte_end, static_cast<u32>(name.size()));  // and the ".mkv" end
    int ell = -1;
    for (u32 k = 0; k < ln.cluster_count; ++k)
        if (cs[k].ellipsis) ell = static_cast<int>(k);
    REQUIRE(ell > 2 && ell < static_cast<int>(ln.cluster_count) - 3);
    // Roughly balanced around the ellipsis.
    float head = cs[ell].x0 - cs[0].x0, tail = cs[ln.cluster_count - 1].x1 - cs[ell].x1;
    CHECK(std::fabs(head - tail) < 40.f);
    // Hit testing on the ellipsis maps to the elided range.
    size_t hit = l->hit_test(cs[ell].x0 + 1.f, 5.f);
    CHECK_EQ(hit, cs[ell].byte_begin);
    // Wrapped multi-line text with max_lines and middle ellipsis keeps the end of the text.
    LayoutOptions ml;
    ml.max_width = 160;
    ml.max_lines = 2;
    ml.ellipsis = Ellipsis::middle;
    auto m = eng.layout(std::string(kSentence), style(14), ml);
    REQUIRE(m->lines.size() == 2);
    const LayoutLine& l2 = m->lines[1];
    CHECK(has_ellipsis(*m, 1));
    CHECK_EQ(m->clusters[l2.cluster_begin + l2.cluster_count - 1].byte_end, static_cast<u32>(std::strlen(kSentence)));
}

TEST(layout_hit_test_and_caret) {
    TextEngine eng(offline_config());
    std::string text = "Hello world";
    auto l = eng.layout(text, style(16));
    REQUIRE(l->lines.size() == 1);
    CHECK_EQ(l->hit_test(-10, 5), 0u);
    CHECK_EQ(l->hit_test(1000, 5), text.size());
    CHECK_EQ(l->hit_test(1000, 1000), text.size());  // below the last line clamps
    // Round trip: the caret of every byte offset hit-tests back to it.
    for (size_t b = 0; b <= text.size(); ++b) {
        RectF r = l->caret_rect(b);
        CHECK_EQ(r.w, 1.f);
        CHECK_EQ(r.h, l->lines[0].height);
        float next = b < text.size() ? l->caret_rect(b + 1).x : r.x + 10.f;
        float probe = r.x + std::min(1.f, (next - r.x) * 0.25f);
        CHECK_EQ(l->hit_test(probe, 4), b);
    }
    // Carets advance monotonically.
    for (size_t b = 1; b <= text.size(); ++b) CHECK(l->caret_rect(b).x > l->caret_rect(b - 1).x);
    // Multi-line caret and hit testing.
    LayoutOptions o;
    o.max_width = 60;
    auto m = eng.layout("alpha beta gamma delta", style(16), o);
    REQUIRE(m->lines.size() >= 2);
    const LayoutLine& second = m->lines[1];
    RectF c = m->caret_rect(second.byte_begin);
    CHECK_EQ(c.y, second.top);
    CHECK_EQ(c.x, second.x);
    CHECK_EQ(m->hit_test(0.5f, second.top + 2), second.byte_begin);
    // Clicking past the end of a soft-wrapped line keeps the caret on that line.
    size_t end_hit = m->hit_test(1000, 2);
    CHECK_EQ(m->line_for_byte(end_hit), 0u);
    // Selection across lines: one rect per line.
    auto rects = m->selection_rects(2, second.byte_begin + 2);
    CHECK_EQ(rects.size(), 2u);
    CHECK(rects[0].y == 0 && rects[1].y == second.top);
    CHECK(m->selection_rects(3, 3).empty());
}

TEST(layout_combining_marks_and_ignorables) {
    TextEngine eng(offline_config());
    float e = eng.measure("e", style(20)).width;
    CHECK(std::fabs(eng.measure("e\xCC\x81", style(20)).width - e) < 0.01f);         // e + U+0301
    CHECK(std::fabs(eng.measure("e\xE2\x80\x8B", style(20)).width - e) < 0.01f);     // + ZWSP
    CHECK(std::fabs(eng.measure("\xEF\xBB\xBF" "e", style(20)).width - e) < 0.01f);  // BOM
    auto l = eng.layout("e\xCC\x81x", style(20));
    REQUIRE(l->lines.size() == 1);
    CHECK_EQ(l->lines[0].cluster_count, 2u);  // "é" (2 code points) + "x"
    CHECK_EQ(l->clusters[0].byte_end, 3u);
    CHECK_EQ(l->glyphs.size(), 3u);  // e, accent, x
    // Invalid UTF-8 renders replacement glyphs instead of failing.
    auto bad = eng.layout("a\xFF\xFE" "b", style(14));
    CHECK(bad->clusters.size() == 4);
}

TEST(layout_rtl_visual_order) {
    TextEngine eng(offline_config());
    // Hebrew "shalom" (no Hebrew in the embedded fonts: .notdef boxes, but ordering still applies).
    std::string heb = "\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D";
    auto l = eng.layout(heb, style(14));
    REQUIRE(l->lines.size() == 1);
    CHECK(l->lines[0].rtl);
    REQUIRE(l->clusters.size() == 4);
    for (size_t i = 1; i < 4; ++i) CHECK(l->clusters[i].byte_begin < l->clusters[i - 1].byte_begin);
    for (const LayoutCluster& c : l->clusters) CHECK(c.rtl);
    // Mixed: LTR paragraph with an embedded RTL word and numbers.
    std::string mixed = "abc " + heb + " 123 def";
    auto m = eng.layout(mixed, style(14));
    const auto& cs = m->clusters;
    CHECK(!m->lines[0].rtl);
    CHECK_EQ(cs[0].byte_begin, 0u);  // 'a' first
    // Visual order (UBA): "abc " + [123] [space] [Hebrew reversed] + " def". The digits
    // and the space after the Hebrew word join the RTL run, so they move left of it.
    std::vector<u32> order;
    for (const LayoutCluster& c : cs) order.push_back(c.byte_begin);
    const u32 h0 = 4, h_end = 4 + static_cast<u32>(heb.size());
    std::vector<u32> expect = {0, 1, 2, 3, h_end + 1, h_end + 2, h_end + 3, h_end, h0 + 6, h0 + 4, h0 + 2, h0,
                               h_end + 4, h_end + 5, h_end + 6, h_end + 7};
    CHECK(order == expect);
    for (const LayoutCluster& c : cs)
        if (c.byte_begin >= h0 && c.byte_begin < h_end) CHECK(c.rtl);
    // Caret at the logical start of an RTL paragraph sits on the right.
    RectF start = l->caret_rect(0);
    RectF end = l->caret_rect(heb.size());
    CHECK(start.x > end.x);
    // Start alignment follows the paragraph direction.
    LayoutOptions o;
    o.max_width = 300;
    auto r = eng.layout(heb, style(14), o);
    CHECK(r->lines[0].x > 200.f);
}

TEST(layout_alignment) {
    TextEngine eng(offline_config());
    LayoutOptions o;
    o.max_width = 300;
    o.align = Align::center;
    auto c = eng.layout("Centered", style(14), o);
    float w = c->lines[0].width;
    CHECK(std::fabs(c->lines[0].x - std::round((300 - w) / 2)) < 0.01f);
    o.align = Align::right;
    auto r = eng.layout("Right", style(14), o);
    CHECK(std::fabs(r->lines[0].x + r->lines[0].width - 300) < 1.f);
    CHECK_EQ(r->lines[0].x, std::round(r->lines[0].x));  // pixel-snapped
}

TEST(layout_cache_and_atlas_refresh) {
    TextEngine::Config cfg = offline_config();
    cfg.atlas.initial_size = 128;
    cfg.atlas.max_size = 128;
    cfg.atlas.max_pages = 1;
    TextEngine eng(cfg);
    auto a = eng.layout("cached", style(14));
    auto b = eng.layout("cached", style(14));
    CHECK(a.get() == b.get());
    auto c = eng.layout("cached", style(15));
    CHECK(a.get() != c.get());
    // Big glyphs overflow the single 128px page and force resets.
    eng.begin_frame();
    std::string alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZ";
    auto big = eng.layout(alphabet, style(60));
    CHECK(eng.atlas().epoch() > 0);
    // After eviction, re-requesting refreshes the glyph UVs to valid, current entries.
    eng.begin_frame();
    auto again = eng.layout("cached", style(14));
    CHECK(again.get() == a.get());
    const AtlasPage* page = eng.atlas().page(0);
    REQUIRE(page);
    for (const PositionedGlyph& g : again->glyphs) {
        CHECK(g.uv.x >= 0 && g.uv.y >= 0 && g.uv.x + g.uv.w <= page->width() && g.uv.y + g.uv.h <= page->height());
        // The atlas pixels at the UV rect are not blank (the glyph is really there).
        int ink = 0;
        for (int y = 0; y < g.uv.h; ++y)
            for (int x = 0; x < g.uv.w; ++x) ink += page->pixels()[static_cast<size_t>(g.uv.y + y) * page->width() + g.uv.x + x];
        CHECK(ink > 0);
    }
}

TEST(layout_glyph_positions_are_pixel_aligned) {
    TextEngine eng(offline_config());
    auto l = eng.layout("Subpixel positioning keeps spacing natural", style(13));
    for (const PositionedGlyph& g : l->glyphs) {
        CHECK_EQ(g.dst.x, std::floor(g.dst.x));
        CHECK_EQ(g.dst.y, std::floor(g.dst.y));
        CHECK_EQ(g.dst.w, static_cast<float>(g.uv.w));
    }
    // The same glyph at different fractional pen positions uses different phases.
    AtlasGlyph p0 = eng.glyph(eng.find_face("Inter"), eng.face(1)->glyph_index('l'), 13.f, 0.f);
    AtlasGlyph p2 = eng.glyph(eng.find_face("Inter"), eng.face(1)->glyph_index('l'), 13.f, 0.5f);
    CHECK(!p0.empty && !p2.empty);
    CHECK(!(p0.uv == p2.uv));
    LineMetrics lm = eng.line_metrics(style(14));
    CHECK(lm.baseline == std::round(lm.baseline));
    CHECK(lm.x_height > 6 && lm.cap_height > lm.x_height);
    CHECK(lm.underline_thickness > 0);
}

TEST(layout_without_any_font) {
    TextEngine::Config cfg = offline_config();
    cfg.load_embedded_fonts = false;
    TextEngine eng(cfg);
    LayoutOptions o;
    o.max_width = 50;
    o.ellipsis = Ellipsis::middle;
    o.max_lines = 1;
    auto l = eng.layout("No fonts loaded at all \xE4\xB8\xAD", style(14), o);
    CHECK(l->glyphs.empty());
    CHECK_EQ(l->lines.size(), 1u);
    CHECK(eng.measure("abc", style(14)).line_height > 0);
    (void)l->hit_test(10, 10);
    (void)l->caret_rect(3);
    // Hostile style values are clamped rather than propagated.
    TextEngine ok(offline_config());
    TextStyle weird;
    weird.size_px = std::numeric_limits<float>::quiet_NaN();
    weird.letter_spacing = std::numeric_limits<float>::infinity();
    weird.line_height = -5;
    LayoutOptions wo;
    wo.max_width = std::numeric_limits<float>::quiet_NaN();
    auto w = ok.layout("Hello", weird, wo);
    CHECK_EQ(w->lines.size(), 1u);
    TextStyle huge = style(100000);
    CHECK(!ok.layout("W", huge)->lines.empty());
}

TEST(layout_performance) {
    TextEngine eng(offline_config());
    std::vector<std::string> names;
    for (int i = 0; i < 2000; ++i)
        names.push_back("Torrent.Name." + std::to_string(i * 7919) + ".1080p.WEB-DL.x264-GRP" + std::to_string(i % 13) + ".mkv");
    LayoutOptions o;
    o.max_width = 300;
    o.wrap = Wrap::none;
    o.ellipsis = Ellipsis::middle;
    auto t0 = std::chrono::steady_clock::now();
    for (const auto& n : names) (void)eng.layout(n, style(13), o);
    auto t1 = std::chrono::steady_clock::now();
    for (int frame = 0; frame < 10; ++frame) {
        eng.begin_frame();
        for (const auto& n : names) (void)eng.layout(n, style(13), o);
    }
    auto t2 = std::chrono::steady_clock::now();
    double cold = std::chrono::duration<double, std::milli>(t1 - t0).count();
    double warm = std::chrono::duration<double, std::milli>(t2 - t1).count() / 10.0;
    std::fprintf(stderr, "    2000 layouts: %.1f ms cold (rasterizing), %.2f ms per cached frame\n", cold, warm);
    CHECK(cold < 5000.0);
    CHECK(warm < 50.0);
}
