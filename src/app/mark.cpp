// Monsoon's mark, rasterized in software (no GPU, no SDL): used for the window
// and tray icons, notifications, the Linux icon theme and the Windows .ico.
#include "app/mark.hpp"

#include <algorithm>
#include <cmath>

#include "ui/icons.hpp"

namespace mn::app {

namespace {

struct Segment {
    float ax, ay, bx, by;
};

// Flattens icon path data (24x24 grid) into segments, mapped by p * scale + origin.
void flatten(const ui::PathData& path, float scale, float ox, float oy, std::vector<Segment>& out) {
    auto map = [&](ui::Vec2 p) { return ui::Vec2{ox + p.x * scale, oy + p.y * scale}; };
    ui::Vec2 cur, start;
    auto to = [&](ui::Vec2 p) {
        out.push_back({cur.x, cur.y, p.x, p.y});
        cur = p;
    };
    constexpr int kSteps = 16;
    for (const auto& c : path) {
        switch (c.op) {
            case ui::PathCmd::move: cur = start = map(c.p[0]); break;
            case ui::PathCmd::line: to(map(c.p[0])); break;
            case ui::PathCmd::quad: {
                ui::Vec2 a = cur, b = map(c.p[0]), e = map(c.p[1]);
                for (int i = 1; i <= kSteps; ++i) {
                    float t = static_cast<float>(i) / kSteps, u = 1 - t;
                    to(a * (u * u) + b * (2 * u * t) + e * (t * t));
                }
                break;
            }
            case ui::PathCmd::cubic: {
                ui::Vec2 a = cur, b = map(c.p[0]), d = map(c.p[1]), e = map(c.p[2]);
                for (int i = 1; i <= kSteps; ++i) {
                    float t = static_cast<float>(i) / kSteps, u = 1 - t;
                    to(a * (u * u * u) + b * (3 * u * u * t) + d * (3 * u * t * t) + e * (t * t * t));
                }
                break;
            }
            case ui::PathCmd::close: to(start); break;
        }
    }
}

float segment_distance(const Segment& s, float px, float py) {
    float dx = s.bx - s.ax, dy = s.by - s.ay;
    float len2 = dx * dx + dy * dy;
    float t = len2 > 0 ? std::clamp(((px - s.ax) * dx + (py - s.ay) * dy) / len2, 0.f, 1.f) : 0.f;
    float ex = s.ax + t * dx - px, ey = s.ay + t * dy - py;
    return std::sqrt(ex * ex + ey * ey);
}

struct Rgb {
    float r, g, b;
};
constexpr Rgb hex_rgb(unsigned v) {
    return {static_cast<float>((v >> 16) & 0xFF), static_cast<float>((v >> 8) & 0xFF), static_cast<float>(v & 0xFF)};
}

}  // namespace

Rgba render_mark(int size, bool dark) {
    Rgba img;
    if (size <= 0 || size > 1024) return img;
    img.width = img.height = size;
    img.pixels.assign(static_cast<size_t>(size) * static_cast<size_t>(size) * 4, 0);
    // The theme's ink tile and on-ink cloud (ui/theme.cpp).
    const Rgb tile = dark ? hex_rgb(0xEDECE7) : hex_rgb(0x1C1C1A);
    const Rgb cloud = dark ? hex_rgb(0x141413) : hex_rgb(0xFFFFFF);

    const float s = static_cast<float>(size);
    const float margin = std::floor(s / 16.f);
    const float side = s - 2 * margin;
    const float radius = std::max(0.75f, side * 2.f / 26.f);  // radius_sm on the 26 px sidebar tile
    // Small icons get a larger cloud and a relatively heavier stroke so it stays legible.
    const float inset = side * (size <= 20 ? 2.6f : size <= 24 ? 3.4f : 4.6f) / 26.f;
    const float box = side - 2 * inset;
    const float half_stroke = std::max(0.62f, box * (size <= 20 ? 3.0f : size <= 24 ? 3.1f : 2.8f) / 24.f) / 2;
    std::vector<Segment> segs;
    flatten(ui::icon_stroke(ui::Icon::cloud_rain), box / 24.f, margin + inset, margin + inset, segs);

    const float c = s / 2, half = side / 2;
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            float px = static_cast<float>(x) + 0.5f, py = static_cast<float>(y) + 0.5f;
            // Rounded-square signed distance; one pixel of anti-aliasing.
            float qx = std::abs(px - c) - (half - radius), qy = std::abs(py - c) - (half - radius);
            float outside = std::sqrt(std::max(qx, 0.f) * std::max(qx, 0.f) + std::max(qy, 0.f) * std::max(qy, 0.f));
            float d = outside + std::min(std::max(qx, qy), 0.f) - radius;
            float alpha = std::clamp(0.5f - d, 0.f, 1.f);
            if (alpha <= 0) continue;
            float dist = 1e9f;
            for (const auto& sg : segs) dist = std::min(dist, segment_distance(sg, px, py));
            float k = std::clamp(half_stroke + 0.5f - dist, 0.f, 1.f);
            u8* p = &img.pixels[(static_cast<size_t>(y) * static_cast<size_t>(size) + static_cast<size_t>(x)) * 4];
            p[0] = static_cast<u8>(std::lround(tile.r + (cloud.r - tile.r) * k));
            p[1] = static_cast<u8>(std::lround(tile.g + (cloud.g - tile.g) * k));
            p[2] = static_cast<u8>(std::lround(tile.b + (cloud.b - tile.b) * k));
            p[3] = static_cast<u8>(std::lround(alpha * 255.f));
        }
    }
    return img;
}

}  // namespace mn::app
