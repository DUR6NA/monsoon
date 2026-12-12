#include <cstdio>

#include "base/byte_io.hpp"
#include "base/test.hpp"
#include "font_test_util.hpp"

using namespace mn;
using namespace mn::font;

namespace {

ByteSpan embedded(std::string_view name) {
    for (const EmbeddedFont& f : embedded_fonts())
        if (f.name == name) return f.data;
    return {};
}

std::unique_ptr<Face> load_embedded(std::string_view name) {
    Error err;
    auto f = Face::load(FontData::borrow(embedded(name)), 0, &err);
    if (!f) std::fprintf(stderr, "    load %s: %s\n", std::string(name).c_str(), err.message().c_str());
    return f;
}

// numberOfContours of a TrueType glyph read straight from loca/glyf.
int tt_contours(const Face& f, GlyphId g) {
    ByteSpan head = f.table("head"), loca = f.table("loca"), glyf = f.table("glyf");
    bool long_loca = load_be16(head.data() + 50) != 0;
    size_t off = long_loca ? load_be32(loca.data() + g * 4) : size_t{load_be16(loca.data() + g * 2)} * 2;
    return static_cast<i16>(load_be16(glyf.data() + off));
}

double coverage_sum(const Bitmap& b) {
    double s = 0;
    for (u8 v : b.pixels) s += v / 255.0;
    return s;
}

}  // namespace

TEST(font_embedded_fonts_present) {
    auto fonts = embedded_fonts();
    REQUIRE(fonts.size() == 5);
    for (const EmbeddedFont& f : fonts) {
        CHECK(f.data.size() > 100000);
        CHECK_EQ(Face::face_count(f.data), 1u);
    }
}

TEST(font_parse_inter) {
    auto f = load_embedded("Inter-Regular");
    REQUIRE(f);
    CHECK_EQ(f->info().family, std::string("Inter"));
    CHECK_EQ(f->info().weight, 400);
    CHECK(!f->info().italic);
    CHECK(!f->is_cff());
    CHECK(f->glyph_count() > 2000);
    const FaceMetrics& m = f->metrics();
    CHECK_EQ(m.units_per_em, 2048);
    CHECK(m.ascender > 1500 && m.descender < -300);
    CHECK(m.x_height > 1000 && m.cap_height > m.x_height);
    CHECK(m.underline_thickness > 0);
    auto bold = load_embedded("Inter-Bold");
    REQUIRE(bold);
    CHECK_EQ(bold->info().weight, 700);
    auto semi = load_embedded("Inter-SemiBold");
    REQUIRE(semi);
    CHECK_EQ(semi->info().weight, 600);
    auto medium = load_embedded("Inter-Medium");
    REQUIRE(medium);
    CHECK_EQ(medium->info().weight, 500);
}

TEST(font_cmap_lookups) {
    auto f = load_embedded("Inter-Regular");
    REQUIRE(f);
    for (char32_t cp : {U'A', U'z', U'0', U'é', U'ß', U'Ж', U'я', U'Ω', U'λ', U'€', U'…', U'—', U'́'})
        CHECK(f->glyph_index(cp) != 0);
    CHECK(f->glyph_index(U'A') != f->glyph_index(U'B'));
    CHECK_EQ(f->glyph_index(0x4E2D), 0u);    // no CJK in Inter
    CHECK_EQ(f->glyph_index(0x110000), 0u);  // out of range
    CHECK_EQ(f->glyph_index(0xFFFF), 0u);
    size_t ranges = 0;
    char32_t prev_end = 0;
    bool ordered = true;
    f->for_each_mapped_range([&](char32_t a, char32_t b) {
        ++ranges;
        if (a > b || (ranges > 1 && a <= prev_end)) ordered = false;
        prev_end = b;
    });
    CHECK(ranges > 10);
    CHECK(ordered);
}

TEST(font_advance_widths) {
    auto f = load_embedded("Inter-Regular");
    REQUIRE(f);
    u16 i = f->advance_width(f->glyph_index('i'));
    u16 m = f->advance_width(f->glyph_index('m'));
    u16 space = f->advance_width(f->glyph_index(' '));
    CHECK(i > 0 && m > i && space > 0);
    CHECK_EQ(f->advance_width(f->glyph_count() + 5), 0);
    auto mono = load_embedded("JetBrainsMono-Regular");
    REQUIRE(mono);
    CHECK(mono->info().monospace);
    CHECK_EQ(mono->info().family, std::string("JetBrains Mono"));
    u16 w0 = mono->advance_width(mono->glyph_index('i'));
    for (char c = 33; c < 127; ++c) CHECK_EQ(mono->advance_width(mono->glyph_index(static_cast<char32_t>(c))), w0);
}

TEST(font_kerning_pairs) {
    auto f = load_embedded("Inter-Regular");
    REQUIRE(f);
    CHECK(f->has_kerning());
    auto k = [&](char32_t a, char32_t b) { return f->kerning(f->glyph_index(a), f->glyph_index(b)); };
    CHECK(k('A', 'V') < 0);
    CHECK(k('T', 'o') < 0);
    CHECK(k('V', 'A') < 0);
    CHECK_EQ(k('l', 'l'), 0);
    // Cyrillic kerning is looked up through the cyrl script (or DFLT/latn fallback).
    CHECK(f->kerning(f->glyph_index(U'Г'), f->glyph_index(U'о'), KernScript::cyrillic) <= 0);
    CHECK_EQ(f->kerning(f->glyph_count() + 1, 3), 0);
}

TEST(font_composite_glyphs) {
    auto f = load_embedded("Inter-Regular");
    REQUIRE(f);
    // Accented letters are composites in Inter; check one parses with transformed components.
    int composites = 0;
    for (char32_t cp : {U'é', U'Å', U'ñ', U'ö', U'Ç', U'ę', U'ǻ'}) {
        GlyphId g = f->glyph_index(cp);
        if (!g) continue;
        if (tt_contours(*f, g) < 0) ++composites;
        Path p;
        CHECK(f->outline(g, p));
        CHECK(!p.empty());
    }
    CHECK(composites > 0);
    // é = e + acute: taller than e, same advance.
    Path e, eacute;
    REQUIRE(f->outline(f->glyph_index('e'), e));
    REQUIRE(f->outline(f->glyph_index(U'é'), eacute));
    CHECK(eacute.control_bounds().y1 > e.control_bounds().y1 + 200);
    CHECK(eacute.verbs().size() > e.verbs().size());
    // Rendered: é has more ink than e.
    Transform t = Transform::scale(48.f / 2048.f, -48.f / 2048.f);
    CHECK(coverage_sum(rasterize(eacute, t)) > coverage_sum(rasterize(e, t)) * 1.05);
}

TEST(font_outline_shapes) {
    auto f = load_embedded("Inter-Regular");
    REQUIRE(f);
    Path o;
    REQUIRE(f->outline(f->glyph_index('O'), o));
    int moves = 0;
    for (PathVerb v : o.verbs()) moves += v == PathVerb::move;
    CHECK_EQ(moves, 2);  // outer + counter
    Path space;
    CHECK(f->outline(f->glyph_index(' '), space));
    CHECK(space.empty());
    Path bad;
    CHECK(!f->outline(f->glyph_count(), bad));
}

TEST(font_collection_and_garbage) {
    CHECK_EQ(Face::face_count({}), 0u);
    const u8 junk[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14};
    CHECK_EQ(Face::face_count(junk), 0u);
    Error err;
    CHECK(!Face::load(FontData::copy(junk), 0, &err));
    CHECK(err.code != Errc::ok);
    // A fake collection header pointing at an embedded font.
    ByteSpan inter = embedded("Inter-Regular");
    Bytes ttc = {'t', 't', 'c', 'f', 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 16};
    // Table offsets inside the font are absolute, so prepend by rewriting them.
    Bytes font(inter.begin(), inter.end());
    u16 ntables = load_be16(font.data() + 4);
    for (u16 i = 0; i < ntables; ++i) {
        u8* rec = font.data() + 12 + i * 16;
        store_be32(rec + 8, load_be32(rec + 8) + 16);
    }
    ttc.insert(ttc.end(), font.begin(), font.end());
    CHECK_EQ(Face::face_count(ttc), 1u);
    auto f = Face::load(FontData::copy(ttc), 0, &err);
    REQUIRE(f);
    CHECK_EQ(f->info().family, std::string("Inter"));
    CHECK(!Face::load(FontData::copy(ttc), 1, &err));
}

TEST(font_malformed_fonts_never_crash) {
    // Mutate random bytes / truncate the embedded fonts and exercise every API.
    u64 state = 0x9E3779B97F4A7C15ull;
    auto rnd = [&]() {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return state;
    };
    int loaded = 0;
    for (std::string_view name : {"Inter-Regular", "JetBrainsMono-Regular"}) {
        ByteSpan src = embedded(name);
        for (int iter = 0; iter < 120; ++iter) {
            Bytes b(src.begin(), src.end());
            int mode = iter % 4;
            if (mode == 3) {
                b.resize(rnd() % b.size());
            } else {
                int flips = 1 + static_cast<int>(rnd() % 64);
                // Bias towards the table directory and small tables at the start.
                for (int k = 0; k < flips; ++k) {
                    size_t pos = mode == 0 ? rnd() % std::min<size_t>(b.size(), 4096) : rnd() % b.size();
                    b[pos] = static_cast<u8>(rnd());
                }
            }
            auto f = Face::load(FontData::copy(b), 0);
            if (!f) continue;
            ++loaded;
            for (char32_t cp = 0; cp < 0x500; cp += 7) (void)f->glyph_index(cp);
            u32 n = std::min<u32>(f->glyph_count(), 400);
            for (u32 g = 0; g < n; g += 3) {
                Path p;
                if (f->outline(g, p)) {
                    Bitmap bm = rasterize(p, Transform::scale(0.01f, -0.01f));
                    (void)bm;
                }
                (void)f->advance_width(g);
                (void)f->kerning(g, g + 1);
            }
            f->for_each_mapped_range([](char32_t, char32_t) {});
        }
    }
    CHECK(loaded > 50);  // most mutations still parse: we really exercised the glyph code
}

TEST(font_cff_outlines) {
    std::string path = testutil::find_cff_font();
    if (path.empty()) {
        std::fprintf(stderr, "    SKIP: no CFF/OTF font installed (set MONSOON_TEST_CFF_FONT to test one)\n");
        return;
    }
    std::fprintf(stderr, "    CFF font: %s\n", path.c_str());
    Error err;
    auto data = FontData::open_file(path, &err);
    REQUIRE(data);
    auto f = Face::load(data, 0, &err);
    REQUIRE(f);
    CHECK(f->is_cff());
    CHECK(!f->info().family.empty());
    int drawn = 0;
    for (char32_t cp : {U'A', U'g', U'&', U'中', U'あ', U'é'}) {
        GlyphId g = f->glyph_index(cp);
        if (!g) continue;
        Path p;
        CHECK(f->outline(g, p));
        Bitmap b = rasterize(p, Transform::scale(48.f / f->metrics().units_per_em, -48.f / f->metrics().units_per_em));
        CHECK(!b.empty());
        CHECK(coverage_sum(b) > 20);
        ++drawn;
    }
    for (GlyphId g = 1; drawn == 0 && g < std::min<u32>(f->glyph_count(), 200); ++g) {
        Path p;  // fonts without the probe characters: any glyph with ink
        if (f->outline(g, p) && !p.empty())
            drawn += !rasterize(p, Transform::scale(48.f / f->metrics().units_per_em, -48.f / f->metrics().units_per_em)).empty();
    }
    CHECK(drawn > 0);
    // Every glyph must decode without failure (hostile-input robustness + subrs).
    u32 n = std::min<u32>(f->glyph_count(), 20000);
    u32 failed = 0;
    for (u32 g = 0; g < n; ++g) {
        Path p;
        if (!f->outline(g, p)) ++failed;
    }
    CHECK_EQ(failed, 0u);
    // Hostile CFF data: corrupt bytes inside the CFF table and decode everything.
    ByteSpan cff = f->table("CFF ");
    REQUIRE(!cff.empty());
    const size_t cff_off = static_cast<size_t>(cff.data() - data->bytes().data());
    u64 state = 0x2545F4914F6CDD1Dull;
    auto rnd = [&]() {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return state;
    };
    int parsed = 0;
    for (int iter = 0; iter < 60; ++iter) {
        Bytes b(data->bytes().begin(), data->bytes().end());
        int flips = 1 + static_cast<int>(rnd() % 40);
        for (int k = 0; k < flips; ++k) {
            // Half the mutations hit the headers/INDEX structures, half anywhere in the table.
            size_t span = (iter % 2) ? cff.size() : std::min<size_t>(cff.size(), 2048);
            b[cff_off + rnd() % span] = static_cast<u8>(rnd());
        }
        auto m = Face::load(FontData::adopt(std::move(b)), 0);
        if (!m) continue;
        ++parsed;
        u32 gn = std::min<u32>(m->glyph_count(), 3000);
        for (u32 g = 0; g < gn; g += 1 + static_cast<u32>(rnd() % 7)) {
            Path p;
            if (m->outline(g, p)) (void)rasterize(p, Transform::scale(0.02f, -0.02f));
        }
    }
    CHECK(parsed > 0);
}

TEST(font_cff_matches_truetype) {
    // With Inter's OTF (CFF) build, outlines must match the TrueType build.
    const char* otf = std::getenv("MONSOON_TEST_INTER_OTF");
    if (!otf || !*otf) {
        std::fprintf(stderr, "    SKIP: set MONSOON_TEST_INTER_OTF to Inter-Regular.otf\n");
        return;
    }
    auto cff = Face::load(FontData::open_file(otf), 0);
    auto ttf = load_embedded("Inter-Regular");
    REQUIRE(cff && ttf);
    REQUIRE(cff->is_cff());
    for (char32_t cp : {U'a', U'g', U'&', U'S', U'@', U'Ж', U'é'}) {
        Path a, b;
        REQUIRE(cff->outline(cff->glyph_index(cp), a));
        REQUIRE(ttf->outline(ttf->glyph_index(cp), b));
        float sa = 64.f / cff->metrics().units_per_em, sb = 64.f / ttf->metrics().units_per_em;
        double ca = coverage_sum(rasterize(a, Transform::scale(sa, -sa)));
        double cb = coverage_sum(rasterize(b, Transform::scale(sb, -sb)));
        CHECK(std::fabs(ca - cb) / cb < 0.02);
        CHECK_EQ(cff->advance_width(cff->glyph_index(cp)) * 2048 / cff->metrics().units_per_em,
                 ttf->advance_width(ttf->glyph_index(cp)) * 2048 / ttf->metrics().units_per_em);
    }
}
