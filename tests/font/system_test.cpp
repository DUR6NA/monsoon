#include <chrono>
#include <cstdio>

#include "base/test.hpp"
#include "font_test_util.hpp"
#include "base/strings.hpp"
#include "font/unicode.hpp"

using namespace mn;
using namespace mn::font;

namespace {

std::string temp_cache_path() {
    std::error_code ec;
    auto dir = std::filesystem::temp_directory_path(ec);
    if (ec) return "monsoon_font_index_test.bin";
    return fs::to_utf8(dir / "monsoon_font_index_test.bin");
}

}  // namespace

TEST(unicode_tables_valid) {
    CHECK(uni::tables_valid());
    CHECK(uni::is_mark(0x0301));
    CHECK(!uni::is_mark('a'));
    CHECK(uni::bidi_class(0x05D0) == uni::Bidi::R);
    CHECK(uni::bidi_class(0x0627) == uni::Bidi::AL);
    CHECK(uni::bidi_class('7') == uni::Bidi::EN);
    CHECK(uni::is_ideographic(0x4E2D));
    CHECK(uni::no_break_before(0x3002));
    CHECK_EQ(uni::bidi_mirror('('), static_cast<char32_t>(')'));
}

TEST(system_font_index_and_cache) {
    auto dirs = SystemFontIndex::default_directories();
    CHECK(!dirs.empty());
    for (const auto& d : dirs) std::fprintf(stderr, "    font dir: %s\n", d.c_str());
    std::string cache = temp_cache_path();
    fs::remove(cache);
    auto t0 = std::chrono::steady_clock::now();
    SystemFontIndex idx(cache);
    idx.build();
    auto t1 = std::chrono::steady_clock::now();
    const auto& faces = idx.faces();
    std::fprintf(stderr, "    indexed %zu files / %zu faces in %lld ms\n", idx.stats().files, faces.size(),
                 static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count()));
    if (faces.empty()) {
        std::fprintf(stderr, "    SKIP: no system fonts installed\n");
        return;
    }
    CHECK(idx.stats().cache_written);
    for (const SystemFace& f : faces) {
        CHECK(!f.family.empty());
        CHECK(!f.pages.empty());
        CHECK(std::is_sorted(f.pages.begin(), f.pages.end()));
        CHECK(f.weight >= 1 && f.weight <= 1000);
    }
    // A second index reuses the cache without parsing anything.
    SystemFontIndex again(cache);
    auto t2 = std::chrono::steady_clock::now();
    again.build();
    auto t3 = std::chrono::steady_clock::now();
    std::fprintf(stderr, "    cached rebuild in %lld ms\n",
                 static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(t3 - t2).count()));
    CHECK_EQ(again.stats().parsed, 0u);
    CHECK_EQ(again.stats().from_cache, idx.stats().files);
    CHECK_EQ(again.faces().size(), faces.size());
    // A corrupt cache is ignored, not trusted.
    REQUIRE(!fs::write_file_atomic(cache, std::string_view("MNFI garbage")));
    SystemFontIndex corrupt(cache);
    corrupt.build();
    CHECK_EQ(corrupt.faces().size(), faces.size());
    fs::remove(cache);
#ifdef _WIN32
    const SystemFace* segoe = idx.find_family("Segoe UI");
    if (segoe) {
        CHECK_EQ(segoe->weight, 400);
        const SystemFace* sb = idx.find_family("segoe ui", 700);
        REQUIRE(sb);
        CHECK(sb->weight >= 600);
    }
#endif
}

TEST(system_fallback_finds_cjk) {
    TextEngine eng;
    SystemFontIndex& idx = eng.system_fonts();
    bool any = false;
    for (const SystemFace& f : idx.faces())
        if (f.covers_page(0x4E2D)) any = true;
    if (!any) {
        std::fprintf(stderr, "    SKIP: no CJK font installed\n");
        return;
    }
    TextStyle s;
    s.size_px = 16;
    FontId id = eng.font_for_codepoint(0x4E2D, s);
    REQUIRE(id != kNoFont);
    const Face* f = eng.face(id);
    REQUIRE(f);
    CHECK(f->glyph_index(0x4E2D) != 0);
    std::fprintf(stderr, "    U+4E2D -> %s %s\n", f->info().family.c_str(), f->info().subfamily.c_str());
    // Latin stays in Inter; the CJK character gets real glyph ink.
    CHECK_EQ(eng.face(eng.font_for_codepoint('A', s))->info().family, std::string("Inter"));
    auto l = eng.layout("Hi \xE4\xB8\xAD\xE6\x96\x87", s);  // "Hi 中文"
    REQUIRE(l->glyphs.size() == 4);
    CHECK(l->glyphs[2].dst.w > 8 && l->glyphs[2].dst.h > 8);
    // Fallback picks a bold CJK face (or synthesizes) for bold text.
    TextStyle bold = s;
    bold.weight = 700;
    FontId bid = eng.font_for_codepoint(0x4E2D, bold);
    CHECK(bid != kNoFont);
}

TEST(system_find_family_loads_faces) {
    TextEngine eng;
#ifdef _WIN32
    const char* fam = "Segoe UI";
#else
    const char* fam = "DejaVu Sans";
#endif
    if (!eng.system_fonts().find_family(fam)) {
        std::fprintf(stderr, "    SKIP: %s not installed\n", fam);
        return;
    }
    FontId id = eng.find_face(fam);
    REQUIRE(id != kNoFont);
    CHECK(iequals(eng.face(id)->info().family, fam));
    TextStyle s;
    s.family = fam;
    s.size_px = 14;
    auto l = eng.layout("System family", s);
    CHECK(!l->glyphs.empty());
}
