// monsoon_gfx_demo: gallery of everything the gfx renderer draws, plus a
// screenshot mode and a CPU benchmark.
//
//   monsoon_gfx_demo                                   interactive window
//   monsoon_gfx_demo --screenshot out.png [--size 1280x800] [--scale 1]
//                    [--backend gpu|vulkan|gl] [--frames 3] [--reset-test]
//   monsoon_gfx_demo --bench 300 [--backend ...]      10k rects + 5k glyphs per frame
//
// Labels use a tiny built-in 5x7 bitmap font (the real UI uses the font
// module); it exercises the glyph fast path.
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <numbers>
#include <string>
#include <string_view>
#include <vector>

#include "base/log.hpp"
#include "gfx/draw_list.hpp"
#include "gfx/path.hpp"
#include "gfx/renderer.hpp"

// Heap allocation counter (reported by --bench).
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

constexpr float kPi = std::numbers::pi_v<float>;
constexpr float kDesignW = 1280, kDesignH = 800;

// ---------------------------------------------------------------------------
// Palette

namespace col {
constexpr Color bg = Color::hex(0x0B0D12);
constexpr Color bar = Color::hex(0x0F1218);
constexpr Color card = Color::hex(0x151922);
constexpr Color card_hi = Color::hex(0x1A1F2A);
constexpr Color track = Color::hex(0x232836);
constexpr Color text = Color::hex(0xE6E9EF);
constexpr Color muted = Color::hex(0x8A93A6);
constexpr Color faint = Color::hex(0x5B6375);
constexpr Color accent = Color::hex(0x7C8CFF);
constexpr Color green = Color::hex(0x3DD68C);
constexpr Color amber = Color::hex(0xF5B547);
constexpr Color red = Color::hex(0xF2555A);
constexpr Color cyan = Color::hex(0x4CC9F0);
constexpr Color pink = Color::hex(0xF472B6);
constexpr Color violet = Color::hex(0x9D6BFF);
constexpr Color hairline = Color{255, 255, 255, 18};
}  // namespace col

// ---------------------------------------------------------------------------
// 5x7 bitmap font, ASCII 32..126. Rows top to bottom, bit 4 = leftmost pixel.

constexpr u8 kFont[95][7] = {
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, {0x04, 0x04, 0x04, 0x04, 0x04, 0x00, 0x04},
    {0x0A, 0x0A, 0x00, 0x00, 0x00, 0x00, 0x00}, {0x0A, 0x0A, 0x1F, 0x0A, 0x1F, 0x0A, 0x0A},
    {0x04, 0x0F, 0x14, 0x0E, 0x05, 0x1E, 0x04}, {0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03},
    {0x0C, 0x12, 0x14, 0x08, 0x15, 0x12, 0x0D}, {0x04, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00},
    {0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02}, {0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08},
    {0x00, 0x04, 0x15, 0x0E, 0x15, 0x04, 0x00}, {0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00},
    {0x00, 0x00, 0x00, 0x00, 0x0C, 0x04, 0x08}, {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00},
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C}, {0x00, 0x01, 0x02, 0x04, 0x08, 0x10, 0x00},
    {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},
    {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}, {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E},
    {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},
    {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}, {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},
    {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}, {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},
    {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00}, {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x04, 0x08},
    {0x02, 0x04, 0x08, 0x10, 0x08, 0x04, 0x02}, {0x00, 0x00, 0x1F, 0x00, 0x1F, 0x00, 0x00},
    {0x08, 0x04, 0x02, 0x01, 0x02, 0x04, 0x08}, {0x0E, 0x11, 0x01, 0x02, 0x04, 0x00, 0x04},
    {0x0E, 0x11, 0x01, 0x0D, 0x15, 0x15, 0x0E}, {0x0E, 0x11, 0x11, 0x11, 0x1F, 0x11, 0x11},
    {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}, {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E},
    {0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C}, {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F},
    {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}, {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F},
    {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}, {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E},
    {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C}, {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11},
    {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}, {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11},
    {0x11, 0x11, 0x19, 0x15, 0x13, 0x11, 0x11}, {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E},
    {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}, {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D},
    {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}, {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E},
    {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}, {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E},
    {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04}, {0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0A},
    {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}, {0x11, 0x11, 0x11, 0x0A, 0x04, 0x04, 0x04},
    {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F}, {0x0E, 0x08, 0x08, 0x08, 0x08, 0x08, 0x0E},
    {0x00, 0x10, 0x08, 0x04, 0x02, 0x01, 0x00}, {0x0E, 0x02, 0x02, 0x02, 0x02, 0x02, 0x0E},
    {0x04, 0x0A, 0x11, 0x00, 0x00, 0x00, 0x00}, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1F},
    {0x08, 0x04, 0x02, 0x00, 0x00, 0x00, 0x00}, {0x00, 0x00, 0x0E, 0x01, 0x0F, 0x11, 0x0F},
    {0x10, 0x10, 0x16, 0x19, 0x11, 0x11, 0x1E}, {0x00, 0x00, 0x0E, 0x10, 0x10, 0x11, 0x0E},
    {0x01, 0x01, 0x0D, 0x13, 0x11, 0x11, 0x0F}, {0x00, 0x00, 0x0E, 0x11, 0x1F, 0x10, 0x0E},
    {0x06, 0x09, 0x08, 0x1C, 0x08, 0x08, 0x08}, {0x00, 0x0F, 0x11, 0x11, 0x0F, 0x01, 0x0E},
    {0x10, 0x10, 0x16, 0x19, 0x11, 0x11, 0x11}, {0x04, 0x00, 0x0C, 0x04, 0x04, 0x04, 0x0E},
    {0x02, 0x00, 0x06, 0x02, 0x02, 0x12, 0x0C}, {0x10, 0x10, 0x12, 0x14, 0x18, 0x14, 0x12},
    {0x0C, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}, {0x00, 0x00, 0x1A, 0x15, 0x15, 0x11, 0x11},
    {0x00, 0x00, 0x16, 0x19, 0x11, 0x11, 0x11}, {0x00, 0x00, 0x0E, 0x11, 0x11, 0x11, 0x0E},
    {0x00, 0x00, 0x1E, 0x11, 0x1E, 0x10, 0x10}, {0x00, 0x00, 0x0D, 0x13, 0x0F, 0x01, 0x01},
    {0x00, 0x00, 0x16, 0x19, 0x10, 0x10, 0x10}, {0x00, 0x00, 0x0E, 0x10, 0x0E, 0x01, 0x1E},
    {0x08, 0x08, 0x1C, 0x08, 0x08, 0x09, 0x06}, {0x00, 0x00, 0x11, 0x11, 0x11, 0x13, 0x0D},
    {0x00, 0x00, 0x11, 0x11, 0x11, 0x0A, 0x04}, {0x00, 0x00, 0x11, 0x11, 0x15, 0x15, 0x0A},
    {0x00, 0x00, 0x11, 0x0A, 0x04, 0x0A, 0x11}, {0x00, 0x00, 0x11, 0x11, 0x0F, 0x01, 0x0E},
    {0x00, 0x00, 0x1F, 0x02, 0x04, 0x08, 0x1F}, {0x02, 0x04, 0x04, 0x08, 0x04, 0x04, 0x02},
    {0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}, {0x08, 0x04, 0x04, 0x02, 0x04, 0x04, 0x08},
    {0x00, 0x00, 0x08, 0x15, 0x02, 0x00, 0x00},
};

// R8 atlas with the font pre-scaled by 1..4 so text stays pixel-exact.
class BitmapFont {
public:
    static constexpr int kMaxK = 4;
    static constexpr int kAtlas = 512;

    bool create(Renderer& r) {
        std::vector<u8> pixels(size_t(kAtlas) * kAtlas, 0);
        int y0 = 0;
        for (int k = 1; k <= kMaxK; ++k) {
            const int cw = 5 * k + 2, ch = 7 * k + 2;
            for (int g = 0; g < 95; ++g) {
                const int cx = (g % 16) * cw, cy = y0 + (g / 16) * ch;
                for (int row = 0; row < 7; ++row)
                    for (int bit = 0; bit < 5; ++bit) {
                        if (!(kFont[g][row] & (0x10 >> bit))) continue;
                        for (int sy = 0; sy < k; ++sy)
                            for (int sx = 0; sx < k; ++sx)
                                pixels[size_t(cy + 1 + row * k + sy) * kAtlas + size_t(cx + 1 + bit * k + sx)] = 255;
                    }
                cells_[k - 1][g] = {float(cx + 1) / kAtlas, float(cy + 1) / kAtlas, float(5 * k) / kAtlas,
                                    float(7 * k) / kAtlas};
            }
            y0 += 6 * ch;
        }
        tex_ = r.create_texture(kAtlas, kAtlas, TextureFormat::r8);
        if (!tex_) return false;
        r.update_texture(tex_, {0, 0, kAtlas, kAtlas}, pixels.data(), kAtlas);
        return true;
    }
    TextureId texture() const { return tex_; }

    // Device-pixel scale factor of the glyphs for a logical size step `k`.
    static int device_k(float k, float scale) {
        return std::clamp(int(std::lround(k * scale)), 1, kMaxK);
    }
    static float width(std::string_view s, float k, float scale) {
        return float(s.size()) * 6.0f * float(device_k(k, scale)) / scale;
    }

    // Appends glyph quads for `s` with its top-left at (x, y) (snapped to device pixels).
    void layout(std::vector<GlyphQuad>& out, float x, float y, std::string_view s, float k,
                float scale) const {
        const int dk = device_k(k, scale);
        const float px = std::round(x * scale) / scale, py = std::round(y * scale) / scale;
        const float gw = 5.0f * float(dk) / scale, gh = 7.0f * float(dk) / scale;
        const float adv = 6.0f * float(dk) / scale;
        float cx = px;
        for (char c : s) {
            int g = int(u8(c)) - 32;
            if (g > 0 && g < 95) out.push_back({{cx, py, gw, gh}, cells_[dk - 1][g]});
            cx += adv;
        }
    }

private:
    TextureId tex_ = 0;
    Rect cells_[kMaxK][95];
};

// ---------------------------------------------------------------------------
// Icons (24x24 design grid)

Path star_path(Vec2 c, float r_out, float r_in, int points) {
    Path p;
    for (int i = 0; i < points * 2; ++i) {
        float a = -kPi / 2 + float(i) * kPi / float(points);
        float r = (i & 1) ? r_in : r_out;
        Vec2 v{c.x + r * std::cos(a), c.y + r * std::sin(a)};
        if (i == 0) p.move_to(v);
        else p.line_to(v);
    }
    return p.close(), p;
}

Path gear_path() {
    // Eight teeth with rounded flanks and a hole (opposite orientation).
    Path p;
    const int teeth = 8;
    const Vec2 c{12, 12};
    for (int i = 0; i < teeth; ++i) {
        float a = float(i) * 2 * kPi / teeth;
        float w = kPi / teeth * 0.55f;
        auto pt = [&](float ang, float r) { return Vec2{c.x + r * std::cos(ang), c.y + r * std::sin(ang)}; };
        Vec2 a0 = pt(a - w * 1.25f, 7.4f), a1 = pt(a - w * 0.7f, 10.6f), a2 = pt(a + w * 0.7f, 10.6f),
             a3 = pt(a + w * 1.25f, 7.4f);
        if (i == 0) p.move_to(a0);
        else p.line_to(a0);
        p.line_to(a1);
        p.quad_to(pt(a, 11.2f), a2);
        p.line_to(a3);
        float next = float(i + 1) * 2 * kPi / teeth - w * 1.25f;
        p.quad_to(pt((a + w * 1.25f + next) * 0.5f, 7.0f), pt(next, 7.4f));
    }
    p.close();
    // Hole: circle drawn counter-clockwise.
    p.move_to({c.x + 3.2f, c.y});
    p.arc(c, 3.2f, 0, -2 * kPi);
    p.close();
    return p;
}

Path heart_path() {
    Path p;
    p.move_to({12, 20.5f});
    p.cubic_to({8.5f, 17.6f}, {3, 13.8f}, {3, 9});
    p.cubic_to({3, 6.2f}, {5.1f, 4}, {7.8f, 4});
    p.cubic_to({9.6f, 4}, {11.1f, 5.0f}, {12, 6.5f});
    p.cubic_to({12.9f, 5.0f}, {14.4f, 4}, {16.2f, 4});
    p.cubic_to({18.9f, 4}, {21, 6.2f}, {21, 9});
    p.cubic_to({21, 13.8f}, {15.5f, 17.6f}, {12, 20.5f});
    return p.close(), p;
}

struct Icons {
    Path play, pause, download, upload, gear, heart, star, pentagram, folder, bolt, check_circle, lock_body, magnet;
    Path search, plus, cross, activity, lock_shackle;

    void build() {
        play = *Path::from_svg("M8 4.8c0-.8.9-1.3 1.6-.9l10 6.4c.6.4.6 1.3 0 1.7l-10 6.4c-.7.4-1.6-.1-1.6-.9z");
        pause.add_rounded_rect({6, 4.5f, 4, 15}, CornerRadii(1.2f)).add_rounded_rect({14, 4.5f, 4, 15}, CornerRadii(1.2f));
        download = *Path::from_svg("M11 3.5h2v10.1l3.3-3.3 1.4 1.4L12 17.4l-5.7-5.7 1.4-1.4 3.3 3.3zM5 19h14v2H5z");
        upload = *Path::from_svg("M11 17h2V6.9l3.3 3.3 1.4-1.4L12 3.1 6.3 8.8l1.4 1.4L11 6.9zM5 19h14v2H5z");
        gear = gear_path();
        heart = heart_path();
        star = star_path({12, 12.6f}, 10, 4.2f, 5);
        // Self-intersecting pentagram: nonzero fills the centre, even-odd leaves it empty.
        for (int i = 0; i < 5; ++i) {
            float a = -kPi / 2 + float(i) * 4 * kPi / 5;
            Vec2 v{12 + 10.5f * std::cos(a), 12.8f + 10.5f * std::sin(a)};
            if (i == 0) pentagram.move_to(v);
            else pentagram.line_to(v);
        }
        pentagram.close();
        folder = *Path::from_svg(
            "M3 6.5A2.5 2.5 0 0 1 5.5 4h4l2 2.2h7A2.5 2.5 0 0 1 21 8.7v9.8a2.5 2.5 0 0 1-2.5 2.5h-13"
            "A2.5 2.5 0 0 1 3 18.5z");
        bolt = *Path::from_svg("M13.5 2 5 13.5h6L9.5 22 19 10h-6.2z");
        // Disc with a check-mark hole (the check runs the opposite way).
        check_circle.add_circle({12, 12}, 9.5f);
        check_circle.add_polygon(std::vector<Vec2>{{7, 12.2f}, {10.4f, 15.6f}, {17.2f, 8.8f}, {15.8f, 7.4f},
                                                   {10.4f, 12.8f}, {8.4f, 10.8f}});
        lock_body.add_rounded_rect({5, 10.5f, 14, 10.5f}, CornerRadii(2.2f));
        lock_body.move_to({13.6f, 15.4f}).arc({12, 15.4f}, 1.6f, 0, -2 * kPi).close();  // keyhole (reversed)
        lock_shackle = *Path::from_svg("M8 10.5V7.5a4 4 0 0 1 8 0v3");
        magnet = *Path::from_svg("M6 4v7a6 6 0 0 0 12 0V4");
        search = *Path::from_svg("M10.5 4a6.5 6.5 0 1 0 0 13 6.5 6.5 0 1 0 0-13zM15.4 15.4 20 20");
        plus = *Path::from_svg("M12 5v14M5 12h14");
        cross = *Path::from_svg("M6 6l12 12M18 6 6 18");
        activity = *Path::from_svg("M3 12h3.5l2.5-6 4 13 3-9 1.5 2H21");
    }
};

// ---------------------------------------------------------------------------
// Chart data

std::vector<float> make_series(int n, u32 seed, float base, float amp) {
    std::vector<float> v(static_cast<size_t>(n));
    u32 s = seed;
    float noise = 0;
    for (int i = 0; i < n; ++i) {
        s = s * 1664525u + 1013904223u;
        float r = float(s >> 8) / float(1 << 24) - 0.5f;
        noise = noise * 0.7f + r * 0.6f;
        float t = float(i);
        v[size_t(i)] = std::max(0.0f, base + amp * (0.55f * std::sin(t * 0.09f) + 0.3f * std::sin(t * 0.23f + 1.3f) +
                                                    0.35f * noise + 0.25f * std::sin(t * 0.031f + 0.5f)));
    }
    return v;
}

// Smooth curve through the points (Catmull-Rom as cubic Béziers).
void smooth_curve(Path& p, const std::vector<Vec2>& pts, bool start) {
    if (pts.empty()) return;
    if (start) p.move_to(pts[0]);
    else p.line_to(pts[0]);
    for (size_t i = 0; i + 1 < pts.size(); ++i) {
        Vec2 p0 = pts[i ? i - 1 : 0], p1 = pts[i], p2 = pts[i + 1], p3 = pts[std::min(i + 2, pts.size() - 1)];
        Vec2 c1 = p1 + (p2 - p0) * (1.0f / 6.0f);
        Vec2 c2 = p2 - (p3 - p1) * (1.0f / 6.0f);
        c1.y = std::clamp(c1.y, std::min(p1.y, p2.y) - 6, std::max(p1.y, p2.y) + 6);
        c2.y = std::clamp(c2.y, std::min(p1.y, p2.y) - 6, std::max(p1.y, p2.y) + 6);
        p.cubic_to(c1, c2, p2);
    }
}

// ---------------------------------------------------------------------------
// The gallery

struct Gallery {
    BitmapFont font;
    TextureId cover[3] = {0, 0, 0};
    Icons icons;
    std::vector<GlyphQuad> glyph_buf;
    std::vector<float> down, up;
    Path area_down, line_down, line_up;
    Rect chart{};
    float scale = 1;
    float hover = -1;  // chart hover x (logical, chart-relative), <0 = none

    bool create(Renderer& r) {
        if (!font.create(r)) return false;
        // Procedural "cover art" textures (RGBA, straight alpha).
        const u32 tints[3][2] = {{0x7C8CFF, 0xF472B6}, {0x3DD68C, 0x4CC9F0}, {0xF5B547, 0xF2555A}};
        for (int t = 0; t < 3; ++t) {
            const int n = 64;
            std::vector<u8> px(size_t(n) * n * 4);
            Color a = Color::hex(tints[t][0]), b = Color::hex(tints[t][1]);
            for (int y = 0; y < n; ++y)
                for (int x = 0; x < n; ++x) {
                    float u = float(x) / (n - 1), v = float(y) / (n - 1);
                    Color c = mix(a, b, (u + v) * 0.5f);
                    float dx = u - 0.68f, dy = v - 0.32f;
                    float ring = std::abs(std::sqrt(dx * dx + dy * dy) - 0.22f);
                    if (ring < 0.06f) c = mix(c, Color::white(), 0.55f * (1 - ring / 0.06f));
                    if ((x / 8 + y / 8) % 2 == 0) c = mix(c, Color::black(), 0.08f);
                    u8* p = &px[(size_t(y) * n + size_t(x)) * 4];
                    p[0] = c.r;
                    p[1] = c.g;
                    p[2] = c.b;
                    p[3] = 255;
                }
            cover[t] = r.create_texture(n, n, TextureFormat::rgba8);
            r.update_texture(cover[t], {0, 0, n, n}, px.data(), n * 4);
        }
        icons.build();
        down = make_series(96, 7, 34, 22);
        up = make_series(96, 99, 9, 6);
        glyph_buf.reserve(4096);
        return true;
    }

    void text(DrawList& dl, float x, float y, std::string_view s, Color c, float k = 2) {
        glyph_buf.clear();
        font.layout(glyph_buf, x, y, s, k, scale);
        dl.glyphs(font.texture(), glyph_buf, c);
    }
    float text_w(std::string_view s, float k = 2) const { return BitmapFont::width(s, k, scale); }

    void icon(DrawList& dl, const Path& p, Vec2 at, float size, const Paint& paint) {
        dl.push_transform(at, size / 24.0f);
        dl.fill_path(p, paint);
        dl.pop_transform();
    }
    void icon_stroke(DrawList& dl, const Path& p, Vec2 at, float size, const Paint& paint, float width = 2) {
        dl.push_transform(at, size / 24.0f);
        dl.stroke_path(p, {width, LineJoin::round, LineCap::round, 4}, paint);
        dl.pop_transform();
    }

    void card(DrawList& dl, const Rect& r, float radius = 14) {
        dl.shadow(r, CornerRadii(radius), 24, -6, Color{0, 0, 0, 110}, {0, 10});
        dl.shadow(r, CornerRadii(radius), 2, 0, Color{0, 0, 0, 120}, {0, 1});
        dl.rect(r, Paint::linear(180, col::card_hi, col::card), CornerRadii(radius), Border{1, col::hairline});
    }

    void build_chart_paths() {
        if (!area_down.empty()) return;
        const float max_v = 70;
        auto to_pts = [&](const std::vector<float>& v) {
            std::vector<Vec2> pts;
            for (size_t i = 0; i < v.size(); ++i)
                pts.push_back({chart.x + chart.w * float(i) / float(v.size() - 1),
                               chart.bottom() - chart.h * std::min(v[i], max_v) / max_v});
            return pts;
        };
        auto pd = to_pts(down), pu = to_pts(up);
        smooth_curve(line_down, pd, true);
        smooth_curve(line_up, pu, true);
        area_down.move_to({chart.x, chart.bottom()});
        smooth_curve(area_down, pd, false);
        area_down.line_to({chart.right(), chart.bottom()});
        area_down.close();
    }

    void speed_card(DrawList& dl, const Rect& r) {
        card(dl, r);
        text(dl, r.x + 20, r.y + 20, "Download speed", col::muted, 2);
        text(dl, r.x + 20, r.y + 44, "48.2 MB/s", col::text, 4);
        // Legend.
        float lx = r.right() - 210;
        dl.circle({lx, r.y + 27}, 4, col::accent);
        text(dl, lx + 10, r.y + 20, "Down", col::muted, 2);
        dl.circle({lx + 90, r.y + 27}, 4, col::green);
        text(dl, lx + 100, r.y + 20, "Up", col::muted, 2);
        // Segmented control.
        Rect seg{r.right() - 160, r.y + 48, 140, 26};
        dl.rect(seg, col::track, CornerRadii(8));
        dl.shadow({seg.x + 49, seg.y + 3, 44, 20}, CornerRadii(6), 4, 0, Color{0, 0, 0, 120}, {0, 1});
        dl.rect({seg.x + 49, seg.y + 3, 44, 20}, Color::hex(0x2E3446), CornerRadii(6), Border{1, Color{255, 255, 255, 14}});
        text(dl, seg.x + 25 - text_w("1m", 1) / 2, seg.y + 10, "1m", col::faint, 1);
        text(dl, seg.x + 71 - text_w("1h", 1) / 2, seg.y + 10, "1h", col::text, 1);
        text(dl, seg.x + 117 - text_w("24h", 1) / 2, seg.y + 10, "24h", col::faint, 1);

        chart = {r.x + 20, r.y + 96, r.w - 40, r.h - 124};
        build_chart_paths();
        // Grid.
        for (int i = 0; i <= 4; ++i) {
            float y = std::round(chart.y + chart.h * float(i) / 4) + 0.5f;
            dl.line({chart.x, y}, {chart.right(), y}, 1, Color{255, 255, 255, u8(i == 4 ? 28 : 12)});
        }
        const char* labels[] = {"60", "45", "30", "15"};
        for (int i = 0; i < 4; ++i) text(dl, chart.right() - 14, chart.y + chart.h * float(i) / 4 + 4, labels[i], col::faint, 1);
        dl.push_clip({chart.x, chart.y - 4, chart.w, chart.h + 6});
        dl.fill_path(area_down, Paint::linear_between({0, chart.y}, {0, chart.bottom()},
                                                      {{0, col::accent.with_alpha(0.42f)},
                                                       {0.6f, col::accent.with_alpha(0.10f)},
                                                       {1, col::accent.with_alpha(0.0f)}}));
        dl.stroke_path(line_up, {1.5f, LineJoin::round, LineCap::round, 4}, col::green);
        dl.stroke_path(line_down, {2, LineJoin::round, LineCap::round, 4}, col::accent);
        dl.pop_clip();

        // Hover marker + tooltip.
        float hx = hover >= 0 ? hover : chart.w * 0.71f;
        size_t idx = size_t(std::clamp(hx / chart.w * float(down.size() - 1) + 0.5f, 0.0f, float(down.size() - 1)));
        float px = chart.x + chart.w * float(idx) / float(down.size() - 1);
        float py = chart.bottom() - chart.h * std::min(down[idx], 70.0f) / 70;
        dl.line({px, chart.y}, {px, chart.bottom()}, 1, Color{255, 255, 255, 40});
        dl.circle({px, py}, 9, col::accent.with_alpha(0.18f));
        dl.circle({px, py}, 4.5f, col::accent, Border{2, Color::hex(0x151922)});
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.1f MB/s", double(down[idx]));
        float tw = text_w(buf, 2) + 24;
        Rect tip{std::min(px + 12, chart.right() - tw), py - 44, tw, 30};
        dl.shadow(tip, CornerRadii(8), 16, -2, Color{0, 0, 0, 140}, {0, 6});
        dl.rect(tip, Color::hex(0x222838), CornerRadii(8), Border{1, Color{255, 255, 255, 20}});
        text(dl, tip.x + 12, tip.y + 9, buf, col::text, 2);
    }

    void swatch_card(DrawList& dl, const Rect& r) {
        card(dl, r);
        text(dl, r.x + 20, r.y + 20, "Paint", col::muted, 2);
        const float s = 72, g = 14;
        float x0 = r.x + 20, y0 = r.y + 48;
        dl.rect({x0, y0, s, s}, Paint::linear(135, col::accent, col::pink), CornerRadii(16));
        dl.rect({x0 + (s + g), y0, s, s},
                Paint::linear(180, {{0, col::amber}, {0.5f, col::red}, {1, col::violet}}), CornerRadii(16));
        dl.circle({x0 + 2 * (s + g) + s / 2, y0 + s / 2}, s / 2,
                  Paint::radial({0.32f, 0.28f}, {1.5f, 1.5f},
                                {{0, Color::hex(0xD8F3FF)}, {0.35f, col::cyan}, {1, Color::hex(0x0B2F55)}}));
        float y1 = y0 + s + g;
        dl.rect({x0, y1, s, s},
                Paint::linear(90, {{0, col::green}, {0.33f, col::cyan}, {0.66f, col::accent}, {1, col::pink}}),
                CornerRadii(4, 24, 4, 24));
        dl.rect({x0 + (s + g), y1, s, s}, Color::hex(0x10131A), CornerRadii(16),
                Border{2.5f, Paint::linear(135, col::amber, col::pink)});
        dl.ellipse({x0 + 2 * (s + g) + s / 2, y1 + s / 2}, {s / 2, s / 3}, col::track,
                   Border{2, col::green});
        // Progress bars.
        float py = y1 + s + 22;
        for (int i = 0; i < 2; ++i) {
            float frac = i ? 0.36f : 0.68f;
            Rect tr{x0, py + float(i) * 22, r.w - 40, 8};
            dl.rect(tr, col::track, CornerRadii(4));
            dl.rect({tr.x, tr.y, tr.w * frac, tr.h},
                    i ? Paint::linear(90, col::green, col::cyan) : Paint::linear(90, col::accent, col::pink),
                    CornerRadii(4));
        }
        // Toggles.
        float ty = py + 48;
        for (int i = 0; i < 2; ++i) {
            Rect sw{x0 + float(i) * 60, ty, 40, 22};
            bool on = i == 0;
            dl.rect(sw, on ? Paint::linear(180, Color::hex(0x8F9CFF), Color::hex(0x6E7CF2)) : Paint(col::track),
                    CornerRadii(11), Border{1, Color{255, 255, 255, u8(on ? 30 : 12)}});
            Vec2 kc{on ? sw.right() - 11 : sw.x + 11, sw.y + 11};
            dl.shadow({kc.x - 8, kc.y - 8, 16, 16}, CornerRadii(8), 4, 0, Color{0, 0, 0, 110}, {0, 1});
            dl.circle(kc, 8, Color::hex(0xF4F6FA));
        }
        text(dl, x0 + 124, ty + 7, "Hairlines:", col::faint, 1);
        for (int i = 0; i < 4; ++i) {
            float w = 0.25f * float(i + 1);
            dl.line({x0 + 190 + float(i) * 12, ty}, {x0 + 196 + float(i) * 12, ty + 22}, w, col::text, LineCap::round);
        }
    }

    void icons_card(DrawList& dl, const Rect& r) {
        card(dl, r);
        text(dl, r.x + 20, r.y + 20, "Paths", col::muted, 2);
        struct Item {
            const Path* p;
            Color c;
            bool stroke;
        };
        const Item items[] = {
            {&icons.play, col::green, false},     {&icons.pause, col::amber, false},
            {&icons.download, col::accent, false}, {&icons.upload, col::cyan, false},
            {&icons.gear, col::muted, false},      {&icons.heart, col::pink, false},
            {&icons.star, col::amber, false},      {&icons.folder, col::accent, false},
            {&icons.bolt, col::amber, false},      {&icons.check_circle, col::green, false},
            {&icons.search, col::text, true},      {&icons.activity, col::red, true},
        };
        const float cell = 44, gap = 10;
        for (int i = 0; i < 12; ++i) {
            float x = r.x + 20 + float(i % 6) * (cell + gap), y = r.y + 48 + float(i / 6) * (cell + gap);
            dl.rect({x, y, cell, cell}, Color{255, 255, 255, 8}, CornerRadii(10), Border{1, Color{255, 255, 255, 12}});
            if (items[i].stroke)
                icon_stroke(dl, *items[i].p, {x + 10, y + 10}, 24, items[i].c, 2);
            else
                icon(dl, *items[i].p, {x + 10, y + 10}, 24, items[i].c);
        }
        // Lock: filled body with keyhole + stroked shackle; magnet: thick round stroke.
        float y = r.y + 48 + 2 * (cell + gap);
        icon_stroke(dl, icons.lock_shackle, {r.x + 20, y}, 40, col::muted, 2.2f);
        icon(dl, icons.lock_body, {r.x + 20, y}, 40, Paint::linear(180, Color::hex(0xC7CEDB), Color::hex(0x7D8699)));
        dl.push_transform({r.x + 76, y}, 40.0f / 24);
        dl.stroke_path(icons.magnet, {4, LineJoin::round, LineCap::butt, 4}, Paint::linear(90, col::red, col::accent));
        dl.pop_transform();
        // Big gradient star (self-intersecting pentagram, nonzero).
        Path* star = &icons.star;
        dl.push_transform({r.x + 130, y - 4}, 2.0f);
        dl.fill_path(*star, Paint::radial({0.5f, 0.45f}, {1, 1}, {{0, Color::hex(0xFFE7A3)}, {1, col::amber}}));
        dl.pop_transform();
        dl.push_transform({r.x + 190, y - 4}, 2.0f);
        dl.fill_path(icons.pentagram, col::accent.with_alpha(0.85f), FillRule::even_odd);
        dl.pop_transform();
        // Heart at 2x with an outline.
        dl.push_transform({r.x + 250, y - 6}, 2.1f);
        dl.fill_path(icons.heart, Paint::linear(160, Color::hex(0xFF8FC8), col::red));
        dl.stroke_path(icons.heart, {0.6f, LineJoin::round, LineCap::round, 4}, Color{255, 255, 255, 90});
        dl.pop_transform();
    }

    void list_card(DrawList& dl, const Rect& r) {
        card(dl, r);
        text(dl, r.x + 20, r.y + 20, "Torrents", col::muted, 2);
        struct Row {
            const char* name;
            float progress;
            Color c;
            const char* speed;
        };
        const Row rows[] = {
            {"debian-13.1-amd64.iso", 0.82f, col::accent, "12.4 MB/s"},
            {"Blender Open Movie 4K", 0.47f, col::green, "6.1 MB/s"},
            {"archlinux-2026.12.01", 1.0f, col::cyan, "seeding"},
            {"ubuntu-26.04-desktop", 0.18f, col::amber, "820 kB/s"},
            {"fedora-workstation-43", 0.63f, col::pink, "3.3 MB/s"},
        };
        Rect body{r.x + 8, r.y + 46, r.w - 16, r.h - 54};
        dl.push_clip(body, 10);
        for (int i = 0; i < 5; ++i) {
            float y = body.y + float(i) * 52;
            if (i == 1) dl.rect({body.x, y, body.w, 50}, col::accent.with_alpha(0.10f), CornerRadii(10));
            dl.image({body.x + 12, y + 10, 30, 30}, cover[i % 3], {0, 0, 1, 1}, Color::white(), CornerRadii(8));
            text(dl, body.x + 54, y + 10, rows[i].name, col::text, 2);
            const float sw = text_w(rows[i].speed, 1);
            text(dl, body.right() - 12 - sw, y + 31, rows[i].speed, col::muted, 1);
            Rect bar{body.x + 54, y + 32, body.w - 78 - sw, 5};
            dl.rect(bar, col::track, CornerRadii(2.5f));
            dl.rect({bar.x, bar.y, bar.w * rows[i].progress, bar.h}, rows[i].c, CornerRadii(2.5f));
        }
        dl.pop_clip();
    }

    void menu(DrawList& dl, Vec2 at) {
        Rect m{at.x, at.y, 196, 152};
        dl.shadow(m, CornerRadii(12), 40, -4, Color{0, 0, 0, 150}, {0, 18});
        dl.shadow(m, CornerRadii(12), 4, 0, Color{0, 0, 0, 90}, {0, 1});
        dl.rect(m, Color::hex(0x1C2130), CornerRadii(12), Border{1, Color{255, 255, 255, 24}});
        const char* items[] = {"Resume", "Pause", "Open folder", "Copy magnet", "Remove"};
        for (int i = 0; i < 5; ++i) {
            float y = m.y + 8 + float(i) * 27 + (i == 4 ? 4 : 0);
            if (i == 4) dl.line({m.x + 10, y - 3}, {m.right() - 10, y - 3}, 1, Color{255, 255, 255, 18});
            if (i == 1) dl.rect({m.x + 6, y, m.w - 12, 25}, col::accent.with_alpha(0.22f), CornerRadii(7));
            text(dl, m.x + 36, y + 8, items[i], i == 4 ? col::red : col::text, 1.5f);
            const Path* ic = i == 0 ? &icons.play : i == 1 ? &icons.pause : i == 2 ? &icons.folder
                           : i == 3 ? &icons.bolt : &icons.cross;
            if (i == 4) icon_stroke(dl, *ic, {m.x + 14, y + 5}, 15, col::red, 2);
            else icon(dl, *ic, {m.x + 14, y + 5}, 15, i == 1 ? col::text : col::muted);
        }
    }

    void piece_card(DrawList& dl, const Rect& r, float t) {
        card(dl, r);
        text(dl, r.x + 20, r.y + 20, "Pieces", col::muted, 2);
        text(dl, r.x + 20 + text_w("Pieces ", 2), r.y + 20, "10,080 x 4 MiB", col::faint, 2);
        // Legend in the header.
        const struct {
            Color c;
            const char* label;
        } legend[] = {{Color::hex(0x3C8F6A), "Have"}, {col::amber, "Downloading"}, {col::cyan, "Rare"},
                      {Color::hex(0x222735), "Missing"}};
        float lx = r.right() - 20;
        for (int i = 3; i >= 0; --i) {
            lx -= text_w(legend[i].label, 1.5f);
            text(dl, lx, r.y + 22, legend[i].label, col::muted, 1.5f);
            lx -= 18;
            dl.rect({lx, r.y + 21, 11, 11}, legend[i].c, CornerRadii(3));
            lx -= 16;
        }
        // 180 x 56 = 10,080 cells, one rounded rect instance each.
        const int cols = 180, rows = 56;
        const float pitch = 4, cell = 3;
        const float x0 = r.x + 20, y0 = r.y + 54;
        u32 s = 12345;
        for (int y = 0; y < rows; ++y)
            for (int x = 0; x < cols; ++x) {
                s = s * 1664525u + 1013904223u;
                float rnd = float(s >> 8) / float(1 << 24);
                int idx = y * cols + x;
                float progress = float(idx) / float(cols * rows);
                Color c;
                if (rnd < 0.93f - progress * 0.85f) c = Color::hex(0x3C8F6A);
                else if (rnd > 0.985f) c = col::amber.faded(0.65f + 0.35f * std::sin(t * 4 + float(idx)));
                else c = Color::hex(0x222735);
                if (rnd > 0.9965f) c = col::cyan;
                dl.rect({x0 + float(x) * pitch, y0 + float(y) * pitch, cell, cell}, c, CornerRadii(0.75f));
            }
        // Availability ring: stroked arc with round caps and a gradient.
        Vec2 rc{x0 + float(cols) * pitch + (r.right() - (x0 + float(cols) * pitch)) * 0.5f, y0 + 70};
        dl.circle(rc, 34, Color::transparent(), Border{7, col::track});
        Path arc;
        arc.arc(rc, 30.5f, -kPi / 2, -kPi / 2 + 2 * kPi * 0.73f);
        dl.stroke_path(arc, {7, LineJoin::round, LineCap::round, 4}, Paint::linear(90, col::green, col::cyan));
        text(dl, rc.x - text_w("73%", 2) / 2, rc.y - 7, "73%", col::text, 2);
        text(dl, rc.x - text_w("available", 1.5f) / 2, rc.y + 48, "available", col::faint, 1.5f);
        text(dl, rc.x - text_w("87 peers", 1.5f) / 2, rc.y + 66, "87 peers", col::faint, 1.5f);
    }

    void top_bar(DrawList& dl, float w) {
        dl.rect({0, 0, w, 56}, col::bar);
        dl.line({0, 55.5f}, {w, 55.5f}, 1, Color{255, 255, 255, 14});
        // Logo: raindrop with a gradient.
        Path drop;
        drop.move_to({12, 2});
        drop.cubic_to({16, 8}, {20, 12}, {20, 16});
        drop.arc({12, 16}, 8, 0, kPi);
        drop.cubic_to({4, 12}, {8, 8}, {12, 2});
        drop.close();
        dl.push_transform({22, 14}, 1.15f);
        dl.fill_path(drop, Paint::linear(160, Color::hex(0x9AA8FF), Color::hex(0x4C5BE0)));
        dl.pop_transform();
        text(dl, 56, 21, "Monsoon", col::text, 2);
        text(dl, 56 + text_w("Monsoon ", 2), 21, "gfx gallery", col::faint, 2);
        // Search pill.
        Rect sp{w / 2 - 170, 12, 340, 32};
        dl.rect(sp, Color::hex(0x161A23), CornerRadii(16), Border{1, Color{255, 255, 255, 16}});
        icon_stroke(dl, icons.search, {sp.x + 12, sp.y + 8}, 16, col::faint, 2);
        text(dl, sp.x + 38, sp.y + 11, "Search torrents, trackers...", col::faint, 1.5f);
        // Buttons.
        const float bw1 = text_w("Add torrent", 2) + 50;
        Rect b1{w - 24 - bw1, 12, bw1, 32};
        dl.shadow(b1, CornerRadii(9), 10, -2, col::accent.with_alpha(0.45f), {0, 4});
        dl.rect(b1, Paint::linear(180, Color::hex(0x95A3FF), Color::hex(0x6672EA)), CornerRadii(9),
                Border{1, Color{255, 255, 255, 40}});
        icon_stroke(dl, icons.plus, {b1.x + 12, b1.y + 8}, 16, Color::white(), 2.2f);
        text(dl, b1.x + 36, b1.y + 10, "Add torrent", Color::white(), 2);
        const float bw2 = text_w("Pause", 2) + 30;
        Rect b2{b1.x - 10 - bw2, 12, bw2, 32};
        dl.rect(b2, Color::hex(0x1B1F2A), CornerRadii(9), Border{1, Color{255, 255, 255, 18}});
        text(dl, b2.x + 16, b2.y + 10, "Pause", col::text, 2);
        // Disabled-looking button through the opacity stack.
        dl.push_opacity(0.4f);
        const float bw3 = text_w("Stop", 2) + 30;
        Rect b3{b2.x - 10 - bw3, 12, bw3, 32};
        dl.rect(b3, Color::hex(0x1B1F2A), CornerRadii(9), Border{1, Color{255, 255, 255, 18}});
        text(dl, b3.x + 16, b3.y + 10, "Stop", col::text, 2);
        dl.pop_opacity();
    }

    void status_bar(DrawList& dl, float w, float h) {
        dl.rect({0, h - 30, w, 30}, col::bar);
        dl.line({0, h - 29.5f}, {w, h - 29.5f}, 1, Color{255, 255, 255, 12});
        dl.circle({20, h - 15}, 4, col::green);
        dl.circle({20, h - 15}, 8, col::green.with_alpha(0.15f));
        text(dl, 34, h - 20, "Connected  DHT 412 nodes  Peers 87  Ratio 1.84", col::muted, 1.5f);
        char buf[64];
        std::snprintf(buf, sizeof(buf), "scale %.2f", double(scale));
        text(dl, w - 24 - text_w(buf, 1.5f), h - 20, buf, col::faint, 1.5f);
    }

    void build(DrawList& dl, float canvas_w, float canvas_h, float t) {
        // Lay out at the design size, scaled down to fit small windows.
        const float fit = std::min({1.0f, canvas_w / kDesignW, canvas_h / kDesignH});
        const float w = canvas_w / fit, h = canvas_h / fit;
        if (fit < 1) dl.push_transform({0, 0}, fit);
        dl.rect({0, 0, w, h}, col::bg);
        const float ox = std::max(0.0f, (w - kDesignW) * 0.5f);
        top_bar(dl, w);
        dl.push_transform({ox, 0});
        speed_card(dl, {24, 72, 560, 300});
        swatch_card(dl, {600, 72, 290, 300});
        icons_card(dl, {906, 72, 350, 300});
        piece_card(dl, {24, 388, 866, 300}, t);
        list_card(dl, {906, 388, 350, 300});
        menu(dl, {560, 474});
        dl.pop_transform();
        status_bar(dl, w, h);
        if (fit < 1) dl.pop_transform();
    }
};

// ---------------------------------------------------------------------------

struct Options {
    std::string screenshot;
    int width = 1280, height = 800;
    float scale = 0;  // 0 = window display scale (interactive) / 1 (screenshot)
    Backend backend = Backend::automatic;
    bool vulkan = false;
    int frames = 3;
    int bench = 0;
    bool reset_test = false;
};

bool parse(int argc, char** argv, Options& o) {
    for (int i = 1; i < argc; ++i) {
        std::string_view a = argv[i];
        auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : nullptr; };
        if (a == "--screenshot") {
            const char* v = next();
            if (!v) return false;
            o.screenshot = v;
        } else if (a == "--size") {
            const char* v = next();
            if (!v || std::sscanf(v, "%dx%d", &o.width, &o.height) != 2 || o.width < 64 || o.height < 64)
                return false;
        } else if (a == "--scale") {
            const char* v = next();
            if (!v) return false;
            o.scale = float(std::atof(v));
        } else if (a == "--backend") {
            const char* v = next();
            if (!v) return false;
            std::string_view b = v;
            if (b == "gl" || b == "opengl") o.backend = Backend::opengl;
            else if (b == "gpu" || b == "d3d12") o.backend = Backend::sdl_gpu;
            else if (b == "vulkan") o.backend = Backend::sdl_gpu, o.vulkan = true;
            else if (b != "auto") return false;
        } else if (a == "--frames") {
            const char* v = next();
            if (!v) return false;
            o.frames = std::max(1, std::atoi(v));
        } else if (a == "--bench") {
            const char* v = next();
            if (!v) return false;
            o.bench = std::max(1, std::atoi(v));
        } else if (a == "--reset-test") {
            o.reset_test = true;
        } else {
            return false;
        }
    }
    return true;
}

int run_bench(Renderer& r, Gallery& g, int frames) {
    r.set_vsync(false);
    DrawList dl;
    std::vector<GlyphQuad> glyphs;
    // 5k glyphs of text in a grid.
    const char* lorem = "Monsoon renders 10k rects and 5k glyphs per frame with near-zero idle cost. ";
    for (int i = 0; glyphs.size() < 5000; ++i)
        g.font.layout(glyphs, 10, 10 + float(i) * 12, lorem, 1, 1.0f);
    glyphs.resize(5000);
    auto record = [&](float t) {
        dl.reset(1.0f);
        dl.rect({0, 0, 1280, 800}, col::bg);
        for (int y = 0; y < 100; ++y)
            for (int x = 0; x < 100; ++x)
                dl.rect({float(x) * 12.8f, float(y) * 8, 11.8f, 7}, Color{u8(40 + x), u8(60 + y), u8(int(t * 50) % 200), 255},
                        CornerRadii(2));
        dl.glyphs(g.font.texture(), glyphs, col::text);
    };
    std::vector<double> rec_ms, ren_ms, end_ms, tot_ms;
    for (auto* v : {&rec_ms, &ren_ms, &end_ms, &tot_ms}) v->reserve(size_t(frames) + 16);
    long long allocs = 0;
    int measured = 0;
    for (int f = 0; f < frames + 10; ++f) {
        if (!r.begin_frame()) continue;
        long long a0 = g_allocs.load();
        auto t0 = std::chrono::steady_clock::now();
        record(float(f) * 0.016f);
        auto t1 = std::chrono::steady_clock::now();
        r.render(dl, col::bg);
        auto t2 = std::chrono::steady_clock::now();
        r.end_frame();
        auto t3 = std::chrono::steady_clock::now();
        if (f >= 10) {  // skip warm-up (buffer growth)
            auto ms = [](auto a, auto b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
            rec_ms.push_back(ms(t0, t1));
            ren_ms.push_back(ms(t1, t2));
            end_ms.push_back(ms(t2, t3));
            tot_ms.push_back(ms(t0, t2));
            allocs += g_allocs.load() - a0;
            ++measured;
        }
    }
    auto stats = [](std::vector<double>& v, const char* label) {
        std::sort(v.begin(), v.end());
        double sum = 0;
        for (double x : v) sum += x;
        std::printf("  %-28s p50 %7.3f  p90 %7.3f  min %7.3f  avg %7.3f ms\n", label, v[v.size() / 2],
                    v[v.size() * 9 / 10], v.front(), sum / double(v.size()));
    };
    BackendInfo bi = r.info();
    std::printf("bench [%s on %s]: %d frames, %zu quads/frame (10k rects + 5k glyphs)\n", bi.api.c_str(),
                bi.device.c_str(), measured, dl.quads().size());
    stats(rec_ms, "record DrawList");
    stats(ren_ms, "render() upload+encode");
    stats(tot_ms, "record+render CPU");
    stats(end_ms, "end_frame() submit/present");
    std::printf("  heap allocations per frame: %.2f\n", double(allocs) / double(std::max(measured, 1)));
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    Options opt;
    if (!parse(argc, argv, opt)) {
        std::fprintf(stderr,
                     "usage: monsoon_gfx_demo [--screenshot out.png] [--size WxH] [--scale S]\n"
                     "                        [--backend auto|gpu|vulkan|gl] [--frames N] [--bench N]\n"
                     "                        [--reset-test]\n");
        return 2;
    }
    log::set_stderr(true);
    if (opt.vulkan) SDL_SetHint(SDL_HINT_GPU_DRIVER, "vulkan");
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }
    const bool headless = !opt.screenshot.empty() || opt.bench > 0;
    SDL_WindowFlags flags = SDL_WINDOW_HIGH_PIXEL_DENSITY | (headless ? SDL_WINDOW_HIDDEN : SDL_WINDOW_RESIZABLE);
    WindowAndRenderer wr = create_window_and_renderer("Monsoon gfx demo", opt.width, opt.height, flags, opt.backend);
    if (!wr.renderer) {
        std::fprintf(stderr, "no renderer available\n");
        SDL_Quit();
        return 1;
    }
    Renderer& r = *wr.renderer;
    if (headless) {
        // Make the framebuffer exactly the requested pixel size.
        IRect ps = r.pixel_size();
        if (ps.w != opt.width || ps.h != opt.height) {
            int ww = 0, wh = 0;
            SDL_GetWindowSize(wr.window, &ww, &wh);
            SDL_SetWindowSize(wr.window, int(std::lround(double(ww) * opt.width / std::max(ps.w, 1))),
                              int(std::lround(double(wh) * opt.height / std::max(ps.h, 1))));
            SDL_SyncWindow(wr.window);
        }
    }
    BackendInfo bi = r.info();
    std::printf("backend: %s | device: %s | driver: %s\n", bi.api.c_str(), bi.device.c_str(), bi.driver.c_str());

    Gallery g;
    if (!g.create(r)) {
        std::fprintf(stderr, "failed to create demo resources\n");
        return 1;
    }
    int rc = 0;
    if (opt.bench > 0) {
        rc = run_bench(r, g, opt.bench);
    } else {
        DrawList dl;
        bool running = true, dirty = true;
        int frame = 0;
        const auto start = std::chrono::steady_clock::now();
        while (running) {
            SDL_Event ev;
            bool have = headless ? SDL_PollEvent(&ev) : (dirty ? SDL_PollEvent(&ev) : SDL_WaitEvent(&ev));
            while (have) {
                switch (ev.type) {
                    case SDL_EVENT_QUIT: running = false; break;
                    case SDL_EVENT_KEY_DOWN:
                        if (ev.key.key == SDLK_ESCAPE) running = false;
                        if (ev.key.key == SDLK_V) {
                            static bool vs = true;
                            vs = !vs;
                            r.set_vsync(vs);
                        }
                        if (ev.key.key == SDLK_R) r.reset_device();
                        dirty = true;
                        break;
                    case SDL_EVENT_MOUSE_MOTION: {
                        float sc = opt.scale > 0 ? opt.scale : r.display_scale();
                        float density = SDL_GetWindowPixelDensity(wr.window);
                        float mx = ev.motion.x * density / sc;
                        float my = ev.motion.y * density / sc;
                        IRect ps = r.pixel_size();
                        float ox = std::max(0.0f, (float(ps.w) / sc - kDesignW) * 0.5f);
                        float cx = mx - ox - g.chart.x;
                        float nh = (cx >= 0 && cx <= g.chart.w && my >= g.chart.y && my <= g.chart.bottom()) ? cx : -1;
                        if (nh != g.hover) {
                            g.hover = nh;
                            dirty = true;
                        }
                        break;
                    }
                    case SDL_EVENT_WINDOW_RESIZED:
                    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
                    case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
                    case SDL_EVENT_WINDOW_EXPOSED:
                    case SDL_EVENT_WINDOW_RESTORED: dirty = true; break;
                    default: break;
                }
                have = SDL_PollEvent(&ev);
            }
            if (!running) break;
            if (!dirty && !headless) continue;
            if (!r.begin_frame()) {
                if (headless) {
                    std::fprintf(stderr, "begin_frame failed\n");
                    rc = 1;
                    break;
                }
                dirty = false;
                continue;
            }
            const float scale = opt.scale > 0 ? opt.scale : (headless ? 1.0f : r.display_scale());
            IRect ps = r.pixel_size();
            g.scale = scale;
            dl.reset(scale);
            float t = std::chrono::duration<float>(std::chrono::steady_clock::now() - start).count();
            g.build(dl, float(ps.w) / scale, float(ps.h) / scale, headless ? 1.0f : t);
            r.render(dl, col::bg);
            r.end_frame();
            dirty = false;
            ++frame;
            if (headless) {
                if (opt.reset_test && frame == 1 && !r.reset_device()) {
                    std::fprintf(stderr, "reset_device failed\n");
                    rc = 1;
                    break;
                }
                if (frame >= opt.frames) {
                    if (r.capture_png(opt.screenshot)) {
                        std::printf("wrote %s (%dx%d, %zu quads, %zu mesh vertices, %zu batches)\n",
                                    opt.screenshot.c_str(), ps.w, ps.h, dl.quads().size(),
                                    dl.mesh_vertices().size(), dl.batches().size());
                    } else {
                        std::fprintf(stderr, "capture failed\n");
                        rc = 1;
                    }
                    running = false;
                }
            }
        }
    }
    wr.renderer.reset();
    SDL_DestroyWindow(wr.window);
    SDL_Quit();
    return rc;
}
