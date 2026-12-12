// Renders sample text into PNGs (build/<dir>/samples) for visual inspection:
// sizes 12-40 px, weights, UI strings, a middle-ellipsized torrent name,
// CJK/Cyrillic/Greek/accented/RTL text, dark-on-light and light-on-dark.
#include <cstdio>

#include "base/test.hpp"
#include "font_test_util.hpp"

using namespace mn;
using namespace mn::font;
using testutil::Canvas;
using testutil::Rgb;

namespace {

TextStyle st(float size, u16 weight = 400, const char* family = "") {
    TextStyle s;
    s.size_px = size;
    s.weight = weight;
    s.family = family;
    return s;
}

struct Sheet {
    TextEngine& eng;
    Canvas cv;
    Rgb fg, dim, accent, box;
    int x = 24, y = 18;

    std::shared_ptr<const Layout> text(std::string_view t, const TextStyle& s, LayoutOptions o = {}, Rgb* color = nullptr,
                                       int gap = 6) {
        auto l = eng.layout(t, s, o);
        cv.draw(eng, *l, x, y, color ? *color : fg);
        y += static_cast<int>(l->height) + gap;
        return l;
    }
    void label(std::string_view t) {
        auto l = eng.layout(t, st(11, 500));
        cv.draw(eng, *l, x, y, dim);
        y += static_cast<int>(l->height) + 2;
    }
};

void render_sheet(TextEngine& eng, bool dark, const std::string& path, Canvas* keep) {
    Rgb bg = dark ? Rgb{28, 29, 33} : Rgb{250, 250, 249};
    Rgb fg = dark ? Rgb{232, 232, 235} : Rgb{24, 24, 27};
    Rgb dim = dark ? Rgb{150, 152, 160} : Rgb{110, 112, 120};
    Rgb accent = dark ? Rgb{120, 170, 255} : Rgb{20, 90, 210};
    Rgb box = dark ? Rgb{44, 46, 52} : Rgb{236, 237, 240};
    Sheet sh{eng, Canvas(980, 1010, bg), fg, dim, accent, box};
    const char* pangram = "The quick brown fox jumps over the lazy dog. 0123456789 (\xE2\x82\xAC 42.5%)";
    for (float size : {12.f, 14.f, 16.f, 24.f, 40.f}) {
        char lbl[32];
        std::snprintf(lbl, sizeof lbl, "Inter %.0f px", static_cast<double>(size));
        sh.label(lbl);
        sh.text(pangram, st(size), {}, nullptr, 10);
    }
    sh.label("Weights 14 px: Regular / Medium / SemiBold / Bold / synthetic italic");
    {
        int x0 = sh.x;
        int y0 = sh.y;
        const char* names[] = {"Regular", "Medium", "SemiBold", "Bold"};
        u16 weights[] = {400, 500, 600, 700};
        for (int i = 0; i < 4; ++i) {
            auto l = eng.layout(names[i], st(14, weights[i]));
            sh.cv.draw(eng, *l, sh.x, sh.y, fg);
            sh.x += static_cast<int>(l->width) + 18;
        }
        TextStyle it = st(14);
        it.italic = true;
        auto l = eng.layout("Italic (synthetic)", it);
        sh.cv.draw(eng, *l, sh.x, sh.y, fg);
        sh.x = x0;
        sh.y = y0 + static_cast<int>(l->height) + 10;
    }
    sh.label("UI strings 13 px");
    sh.text("Downloading \xC2\xB7 45.3 MB/s \xE2\x86\x93 \xC2\xB7 1.2 MB/s \xE2\x86\x91 \xC2\xB7 ETA 3m 12s \xC2\xB7 Ratio 1.25 \xC2\xB7 Peers 37 (112)",
            st(13), {}, nullptr, 3);
    sh.text("Seeding  \xE2\x80\xA2  Queued  \xE2\x80\xA2  Paused  \xE2\x80\xA2  Checking 42%  \xE2\x80\xA2  Error: tracker unreachable",
            st(13, 500), {}, &sh.accent, 10);

    const char* torrent =
        "[Group] Some.Really.Long.Torrent.Name.2024.S01E01.Episode.Title.1080p.WEB-DL.DDP5.1.Atmos.H.264-GROUP.mkv";
    sh.label("Torrent name, 14 px, 420 px box: middle ellipsis / end ellipsis / word wrap (3 lines max)");
    LayoutOptions mid;
    mid.max_width = 420;
    mid.wrap = Wrap::none;
    mid.ellipsis = Ellipsis::middle;
    sh.cv.fill(sh.x - 4, sh.y - 2, 428, 21, sh.box);
    sh.text(torrent, st(14), mid, nullptr, 6);
    LayoutOptions end = mid;
    end.ellipsis = Ellipsis::end;
    sh.cv.fill(sh.x - 4, sh.y - 2, 428, 21, sh.box);
    sh.text(torrent, st(14), end, nullptr, 6);
    LayoutOptions wrap;
    wrap.max_width = 420;
    wrap.max_lines = 3;
    wrap.ellipsis = Ellipsis::end;
    sh.cv.fill(sh.x - 4, sh.y - 2, 428, 55, sh.box);
    sh.text(std::string(torrent) + " " + torrent, st(14), wrap, nullptr, 12);

    sh.label("Scripts 16 px (system fallback for CJK / Hebrew / Arabic / symbols)");
    sh.text("\xD0\xA1\xD1\x8A\xD0\xB5\xD1\x88\xD1\x8C \xD0\xB6\xD0\xB5 \xD0\xB5\xD1\x89\xD1\x91 \xD1\x8D\xD1\x82\xD0\xB8\xD1\x85 "
            "\xD0\xBC\xD1\x8F\xD0\xB3\xD0\xBA\xD0\xB8\xD1\x85 \xD1\x84\xD1\x80\xD0\xB0\xD0\xBD\xD1\x86\xD1\x83\xD0\xB7\xD1\x81\xD0\xBA\xD0\xB8\xD1\x85 "
            "\xD0\xB1\xD1\x83\xD0\xBB\xD0\xBE\xD0\xBA, \xD0\xB4\xD0\xB0 \xD0\xB2\xD1\x8B\xD0\xBF\xD0\xB5\xD0\xB9 \xD1\x87\xD0\xB0\xD1\x8E.",
            st(16), {}, nullptr, 4);
    sh.text("\xCE\xA4\xCE\xB1\xCF\x87\xCE\xAF\xCF\x83\xCF\x84\xCE\xB7 \xCE\xB1\xCE\xBB\xCF\x8E\xCF\x80\xCE\xB7\xCE\xBE "
            "\xCE\xB2\xCE\xB1\xCF\x86\xCE\xAE\xCF\x82 \xCF\x88\xCE\xB7\xCE\xBC\xCE\xAD\xCE\xBD\xCE\xB7 \xCE\xB3\xCE\xB7, "
            "\xCE\xB4\xCF\x81\xCE\xB1\xCF\x83\xCE\xBA\xCE\xB5\xCE\xBB\xCE\xAF\xCE\xB6\xCE\xB5\xCE\xB9 \xCF\x85\xCF\x80\xCE\xAD\xCF\x81 "
            "\xCE\xBD\xCF\x89\xCE\xB8\xCF\x81\xCE\xBF\xCF\x8D \xCE\xBA\xCF\x85\xCE\xBD\xCF\x8C\xCF\x82",
            st(16), {}, nullptr, 4);
    sh.text("P\xC5\x99\xC3\xAD\x6C\x69\xC5\xA1 \xC5\xBE\x6C\x75\xC5\xA5\x6F\x75\xC4\x8D\x6B\xC3\xBD \x6B\xC5\xAF\xC5\x88 "
            "\xC3\xBA\x70\xC4\x9B\x6C \xC4\x8F\xC3\xA1\x62\x65\x6C\x73\x6B\xC3\xA9 \xC3\xB3\x64\x79 \xE2\x80\x94 "
            "combining: e\xCC\x81 a\xCC\x88 o\xCC\x82 n\xCC\x83 \xC2\xB7 \xC3\x86\x73\x69\x72 \xC3\x98\x72\x65\x73\x75\x6E\x64",
            st(16), {}, nullptr, 4);
    sh.text("\xE4\xB8\xAD\xE6\x96\x87\xE5\xAD\x97\xE4\xBD\x93\xE6\xB5\x8B\xE8\xAF\x95\xEF\xBC\x9A\xE4\xB8\x8B\xE8\xBD\xBD\xE5\xAE\x8C\xE6\x88\x90 "
            "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E\xE3\x81\xAE\xE3\x83\x86\xE3\x82\xAD\xE3\x82\xB9\xE3\x83\x88 "
            "\xED\x95\x9C\xEA\xB5\xAD\xEC\x96\xB4 \xED\x85\x8D\xEC\x8A\xA4\xED\x8A\xB8 \xE2\x80\x94 Mixed 123",
            st(16), {}, nullptr, 4);
    sh.text("Hebrew: \xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D \xD7\xA2\xD7\x95\xD7\x9C\xD7\x9D 2024 \xC2\xB7 Arabic: "
            "\xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7 \xC2\xB7 Symbols: \xE2\x9C\x93 \xE2\x9A\xA0 \xE2\x99\xA5 \xE2\x86\x92 "
            "\xE2\x88\x9E \xE2\x98\x85 \xF0\x9F\x98\x80 \xF0\x9F\x93\x81",
            st(16), {}, nullptr, 10);

    sh.label("JetBrains Mono 13 px");
    sh.text("0O 1lI| {}[]() => != == <= >= -> ++ :: 0x7F3A_FF00  sha1:a94a8fe5ccb19ba61c4c0873d391e987982fbbd3",
            st(13, 400, "JetBrains Mono"), {}, nullptr, 10);

    sh.label("Paragraph 14 px, wrapped at 600 px, centered");
    LayoutOptions para;
    para.max_width = 600;
    para.align = Align::center;
    sh.text("Monsoon renders every string with its own OpenType parser and rasterizer. Glyphs are cached in an atlas "
            "with subpixel positioning, light vertical hinting and a tuned coverage curve, so text should look as "
            "crisp as the operating system's own.",
            st(14), para, nullptr, 6);
    if (keep) *keep = sh.cv;
    CHECK(sh.cv.save(path));
}

}  // namespace

TEST(font_render_samples) {
    TextEngine eng;
    const std::string dir = testutil::samples_dir();
    Canvas light(1, 1, {0, 0, 0});
    render_sheet(eng, false, dir + "/light.png", &light);
    render_sheet(eng, true, dir + "/dark.png", nullptr);
    // 4x zoom of the 12/14 px lines to inspect anti-aliasing and hinting.
    CHECK(light.zoom(20, 14, 240, 60, 4).save(dir + "/zoom_small.png"));
    // Atlas page 0 as a grayscale image.
    if (const AtlasPage* p = eng.atlas().page(0)) {
        std::vector<u8> px(p->pixels(), p->pixels() + static_cast<size_t>(p->width()) * p->height());
        CHECK(testutil::write_png(dir + "/atlas0.png", p->width(), p->height(), 1, px));
    }
    std::fprintf(stderr, "    samples written to %s\n", dir.c_str());
}

TEST(font_icon_path_sample) {
    // Path API at several scales (icons).
    const char* folder = "M3 6a2 2 0 0 1 2-2h4l2 2h8a2 2 0 0 1 2 2v9a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2z";
    const char* check = "M5 12.5l4.5 4.5L19 7.5";
    Path p;
    REQUIRE(parse_svg_path(folder, p));
    Path c;
    REQUIRE(parse_svg_path(check, c));
    Canvas cv(360, 120, {250, 250, 249});
    int x = 10;
    for (float s : {16.f, 24.f, 48.f, 96.f}) {
        float k = s / 24.f;
        Bitmap b = rasterize(p, Transform::scale(k, k));
        REQUIRE(!b.empty());
        for (int j = 0; j < b.height; ++j)
            for (int i = 0; i < b.width; ++i) {
                u8 a = b.at(i, j);
                u8* d = &cv.px[(static_cast<size_t>(10 + b.top + j) * cv.w + x + b.left + i) * 3];
                for (int ch = 0; ch < 3; ++ch) d[ch] = static_cast<u8>((d[ch] * (255 - a) + 40 * a) / 255);
            }
        x += static_cast<int>(s) + 14;
    }
    CHECK(cv.save(testutil::samples_dir() + "/icons.png"));
}

TEST(font_render_compare_sheets) {
    // Same strings/sizes as a native reference render, for side-by-side comparison:
    // compare_inter.png (embedded Inter) and compare_system.png (Segoe UI / DejaVu Sans).
    TextEngine eng;
#ifdef _WIN32
    const char* sys_family = "Segoe UI";
#else
    const char* sys_family = "DejaVu Sans";
#endif
    for (int pass = 0; pass < 2; ++pass) {
        const char* family = pass == 0 ? "" : sys_family;
        if (pass == 1 && !eng.system_fonts().find_family(family)) continue;
        Canvas cv(980, 200, {250, 250, 249});
        int y = 10;
        for (float size : {12.f, 14.f, 16.f, 24.f}) {
            auto l = eng.layout("The quick brown fox jumps over the lazy dog. 0123456789", st(size, 400, family));
            cv.draw(eng, *l, 20, y, {24, 24, 27});
            y += static_cast<int>(size * 1.5f) + 6;
        }
        CHECK(cv.save(testutil::samples_dir() + (pass == 0 ? "/compare_inter.png" : "/compare_system.png")));
    }
}
