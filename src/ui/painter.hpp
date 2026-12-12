// Painter: the UI's drawing surface. Wraps a gfx::DrawList (shapes) and the
// font::TextEngine (text), working in logical pixels while keeping text and
// hairlines crisp on the device pixel grid at any display scale.
#pragma once

#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "font/text.hpp"
#include "gfx/draw_list.hpp"
#include "gfx/renderer.hpp"
#include "ui/color.hpp"
#include "ui/geometry.hpp"
#include "ui/icons.hpp"
#include "ui/theme.hpp"

namespace mn::ui {

enum class HAlign : unsigned char { left, center, right };
enum class VAlign : unsigned char { top, center, bottom };

struct TextOptions {
    HAlign halign = HAlign::left;
    VAlign valign = VAlign::center;
    font::Ellipsis ellipsis = font::Ellipsis::end;
    font::Wrap wrap = font::Wrap::none;
    unsigned max_lines = 1;
};

inline gfx::Color to_gfx(Color c) {
    auto q = [](float v) { return static_cast<u8>(std::clamp(v, 0.f, 1.f) * 255.f + 0.5f); };
    return {q(c.r), q(c.g), q(c.b), q(c.a)};
}
inline gfx::Rect to_gfx(const Rect& r) { return {r.x, r.y, r.w, r.h}; }
inline gfx::Vec2 to_gfx(Vec2 v) { return {v.x, v.y}; }
inline gfx::CornerRadii to_gfx(const Radii& r) { return {r.tl, r.tr, r.br, r.bl}; }

class Painter {
public:
    Painter(gfx::Renderer& renderer, font::TextEngine& text);
    ~Painter();

    void begin_frame(float scale);
    // Uploads changed glyph atlas regions and renders the frame.
    void end_frame(Color clear);
    gfx::DrawList& list() { return list_; }
    float scale() const { return scale_; }
    font::TextEngine& text_engine() { return text_; }
    gfx::Renderer& renderer() { return renderer_; }

    // Shapes
    void fill(const Rect& r, Color c, Radii radii = {});
    void fill(const Rect& r, const gfx::Paint& paint, Radii radii = {});
    void fill_border(const Rect& r, Color c, Radii radii, float width, Color border);
    void stroke_rect(const Rect& r, Color border, Radii radii = {}, float width = 1.f);
    void shadow(const Rect& r, Radii radii, float blur, float spread, Color c, Vec2 offset = {});
    void circle(Vec2 c, float radius, Color color);
    void ring(Vec2 c, float radius, float width, Color color);
    void line(Vec2 a, Vec2 b, float width, Color c);
    void hline(float x0, float x1, float y, Color c);  // crisp 1-device-pixel line
    void vline(float x, float y0, float y1, Color c);
    void polyline(std::span<const Vec2> pts, float width, Color c);
    // Filled area under a polyline down to `baseline_y`, with a vertical fade.
    void area(std::span<const Vec2> pts, float baseline_y, Color top, Color bottom);
    void arc(Vec2 c, float radius, float a0, float a1, float width, Color color);

    // Icons (24×24 design grid, drawn into `r`).
    void icon(Icon icon, const Rect& r, Color c, float stroke = 2.0f);

    // Text. Style sizes are logical px.
    font::TextStyle font_style(const TextStyle& s) const;
    float text_width(std::string_view s, const TextStyle& style);
    float line_height(const TextStyle& style);
    std::shared_ptr<const font::Layout> layout(std::string_view s, const TextStyle& style, float max_width,
                                               const TextOptions& opts = {});
    // Draws a laid-out text block with its top-left at `pos` (logical px).
    void draw_layout(const font::Layout& layout, Vec2 pos, Color color);
    // Draws text inside a rect with alignment and truncation. Returns the drawn width.
    float text(const Rect& r, std::string_view s, const TextStyle& style, Color color, const TextOptions& opts = {});

    // Clipping / opacity
    void push_clip(const Rect& r, float radius = 0);
    void pop_clip();
    void push_opacity(float a);
    void pop_opacity();
    Rect clip_rect() const;

    // Face used for FontFamily::serif (display headings); kNoFont = sans.
    void set_serif_face(font::FontId f) { serif_face_ = f; }

    // Smooth filled wave chart of `values` (oldest first) scaled to `max_value`.
    void wave(const Rect& r, std::span<const float> values, float max_value, Color line, Color fill_top,
              float line_width = 1.75f);

    // Snaps a logical coordinate to the device pixel grid.
    float snap(float v) const { return std::round(v * scale_) / scale_; }

private:
    void sync_atlas();
    gfx::Renderer& renderer_;
    font::TextEngine& text_;
    gfx::DrawList list_;
    float scale_ = 1;
    font::FontId serif_face_ = font::kNoFont;
    struct PageTex {
        gfx::TextureId tex = 0;
        u64 generation = ~0ull;
        int w = 0, h = 0;
    };
    std::unordered_map<u32, PageTex> pages_;
    std::vector<gfx::GlyphQuad> quads_;
    std::vector<gfx::Vec2> pts_;
    std::vector<std::unique_ptr<gfx::Path>> icon_paths_;
};

}  // namespace mn::ui
