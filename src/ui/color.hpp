// Colors in sRGB space with straight alpha, matching design values exactly.
#pragma once

#include <algorithm>
#include <cstdint>
#include <string_view>

namespace mn::ui {

struct Color {
    float r = 0, g = 0, b = 0, a = 1;

    constexpr Color() = default;
    constexpr Color(float r_, float g_, float b_, float a_ = 1.f) : r(r_), g(g_), b(b_), a(a_) {}

    // 0xRRGGBB
    static constexpr Color hex(std::uint32_t rgb, float alpha = 1.f) {
        return {static_cast<float>((rgb >> 16) & 0xFF) / 255.f, static_cast<float>((rgb >> 8) & 0xFF) / 255.f,
                static_cast<float>(rgb & 0xFF) / 255.f, alpha};
    }
    constexpr Color with_alpha(float alpha) const { return {r, g, b, alpha}; }
    constexpr Color fade(float f) const { return {r, g, b, a * f}; }
    bool operator==(const Color&) const = default;

    // Linear blend in sRGB (what designers and browsers do).
    static Color mix(Color x, Color y, float t) {
        t = std::clamp(t, 0.f, 1.f);
        return {x.r + (y.r - x.r) * t, x.g + (y.g - x.g) * t, x.b + (y.b - x.b) * t, x.a + (y.a - x.a) * t};
    }
    // Composite `over` (an opaque result when `bottom` is opaque).
    static Color over(Color top, Color bottom) {
        float a = top.a + bottom.a * (1 - top.a);
        if (a <= 0) return {};
        auto ch = [&](float t, float b) { return (t * top.a + b * bottom.a * (1 - top.a)) / a; };
        return {ch(top.r, bottom.r), ch(top.g, bottom.g), ch(top.b, bottom.b), a};
    }
    Color lighten(float t) const { return mix(*this, Color(1, 1, 1, a), t); }
    Color darken(float t) const { return mix(*this, Color(0, 0, 0, a), t); }
    float luminance() const { return 0.2126f * r + 0.7152f * g + 0.0722f * b; }

    static constexpr Color transparent() { return {0, 0, 0, 0}; }
    static constexpr Color white(float a = 1) { return {1, 1, 1, a}; }
    static constexpr Color black(float a = 1) { return {0, 0, 0, a}; }
};

}  // namespace mn::ui
