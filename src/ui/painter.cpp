#include "ui/painter.hpp"

#include <algorithm>
#include <cmath>

namespace mn::ui {

Painter::Painter(gfx::Renderer& renderer, font::TextEngine& text) : renderer_(renderer), text_(text) {
    icon_paths_.resize(static_cast<size_t>(Icon::count_));
}

Painter::~Painter() {
    for (auto& [id, p] : pages_)
        if (p.tex) renderer_.destroy_texture(p.tex);
}

void Painter::begin_frame(float scale) {
    scale_ = scale > 0 ? scale : 1.f;
    list_.reset(scale_);
    text_.begin_frame();
}

void Painter::sync_atlas() {
    const auto& atlas = text_.atlas();
    for (const auto& page : atlas.pages()) {
        PageTex& pt = pages_[page.id()];
        bool recreate = pt.tex == 0 || pt.w != page.width() || pt.h != page.height();
        if (recreate) {
            if (pt.tex) renderer_.destroy_texture(pt.tex);
            pt.tex = renderer_.create_texture(page.width(), page.height(), gfx::TextureFormat::r8);
            pt.w = page.width();
            pt.h = page.height();
            pt.generation = ~0ull;
        }
        if (pt.generation != page.generation()) {
            renderer_.update_texture(pt.tex, {0, 0, page.width(), page.height()}, page.pixels(), page.width());
            pt.generation = page.generation();
        } else {
            for (const auto& d : page.dirty_rects()) {
                const u8* src = page.pixels() + static_cast<size_t>(d.y) * static_cast<size_t>(page.width()) + static_cast<size_t>(d.x);
                renderer_.update_texture(pt.tex, {d.x, d.y, d.w, d.h}, src, page.width());
            }
        }
        const_cast<font::AtlasPage&>(page).clear_dirty();
    }
}

void Painter::end_frame(Color clear) {
    sync_atlas();
    renderer_.render(list_, to_gfx(clear));
}

void Painter::fill(const Rect& r, Color c, Radii radii) {
    if (r.empty() || c.a <= 0) return;
    list_.rect(to_gfx(r), gfx::Paint(to_gfx(c)), to_gfx(radii));
}
void Painter::fill(const Rect& r, const gfx::Paint& paint, Radii radii) {
    if (r.empty()) return;
    list_.rect(to_gfx(r), paint, to_gfx(radii));
}
void Painter::fill_border(const Rect& r, Color c, Radii radii, float width, Color border) {
    if (r.empty()) return;
    gfx::Border b;
    b.width = width;
    b.paint = gfx::Paint(to_gfx(border));
    list_.rect(to_gfx(r), gfx::Paint(to_gfx(c)), to_gfx(radii), b);
}
void Painter::stroke_rect(const Rect& r, Color border, Radii radii, float width) {
    fill_border(r, Color::transparent(), radii, width, border);
}
void Painter::shadow(const Rect& r, Radii radii, float blur, float spread, Color c, Vec2 offset) {
    list_.shadow(to_gfx(r), to_gfx(radii), blur, spread, to_gfx(c), to_gfx(offset));
}
void Painter::circle(Vec2 c, float radius, Color color) { list_.circle(to_gfx(c), radius, gfx::Paint(to_gfx(color))); }
void Painter::ring(Vec2 c, float radius, float width, Color color) {
    gfx::Border b;
    b.width = width;
    b.paint = gfx::Paint(to_gfx(color));
    list_.circle(to_gfx(c), radius, gfx::Paint(gfx::Color::transparent()), b);
}
void Painter::line(Vec2 a, Vec2 b, float width, Color c) { list_.line(to_gfx(a), to_gfx(b), width, to_gfx(c), gfx::LineCap::round); }
void Painter::hline(float x0, float x1, float y, Color c) {
    float px = 1.f / scale_;
    fill({x0, snap(y), x1 - x0, px}, c);
}
void Painter::vline(float x, float y0, float y1, Color c) {
    float px = 1.f / scale_;
    fill({snap(x), y0, px, y1 - y0}, c);
}
void Painter::polyline(std::span<const Vec2> pts, float width, Color c) {
    if (pts.size() < 2) return;
    pts_.clear();
    for (auto p : pts) pts_.push_back(to_gfx(p));
    list_.polyline(pts_, width, gfx::Paint(to_gfx(c)), gfx::LineJoin::round, gfx::LineCap::round);
}
void Painter::area(std::span<const Vec2> pts, float baseline_y, Color top, Color bottom) {
    if (pts.size() < 2) return;
    gfx::Path path;
    path.move_to({pts.front().x, baseline_y});
    float min_y = baseline_y;
    for (auto p : pts) {
        path.line_to(to_gfx(p));
        min_y = std::min(min_y, p.y);
    }
    path.line_to({pts.back().x, baseline_y});
    path.close();
    gfx::Paint paint = gfx::Paint::linear_between({0, min_y}, {0, baseline_y}, {{0, to_gfx(top)}, {1, to_gfx(bottom)}});
    list_.fill_path(path, paint);
}
void Painter::arc(Vec2 c, float radius, float a0, float a1, float width, Color color) {
    gfx::Path path;
    path.arc(to_gfx(c), radius, a0, a1);
    gfx::StrokeStyle st;
    st.width = width;
    st.cap = gfx::LineCap::round;
    list_.stroke_path(path, st, gfx::Paint(to_gfx(color)));
}

void Painter::wave(const Rect& r, std::span<const float> values, float max_value, Color line, Color fill_top,
                   float line_width) {
    if (values.size() < 2 || r.empty()) return;
    // Light smoothing (centered moving average) then resample to ~1 point per 6 px.
    size_t n = values.size();
    std::vector<float> sm(n);
    for (size_t i = 0; i < n; ++i) {
        float acc = 0;
        int cnt = 0;
        for (int k = -3; k <= 3; ++k) {
            long j = static_cast<long>(i) + k;
            if (j < 0 || j >= static_cast<long>(n)) continue;
            acc += values[static_cast<size_t>(j)];
            ++cnt;
        }
        sm[i] = acc / static_cast<float>(cnt);
    }
    size_t pts_n = std::clamp<size_t>(static_cast<size_t>(r.w / 6.f), 8, 160);
    std::vector<gfx::Vec2> pts(pts_n);
    float mx = max_value > 0 ? max_value : 1.f;
    for (size_t i = 0; i < pts_n; ++i) {
        float t = static_cast<float>(i) / static_cast<float>(pts_n - 1);
        float fi = t * static_cast<float>(n - 1);
        size_t i0 = static_cast<size_t>(fi);
        size_t i1 = std::min(i0 + 1, n - 1);
        float v = sm[i0] + (sm[i1] - sm[i0]) * (fi - static_cast<float>(i0));
        float y = r.bottom() - std::clamp(v / mx, 0.f, 1.f) * r.h;
        pts[i] = {r.x + r.w * t, y};
    }
    // Catmull-Rom through the points, as cubic béziers.
    auto build = [&](gfx::Path& path, bool closed) {
        path.move_to(pts[0]);
        for (size_t i = 0; i + 1 < pts_n; ++i) {
            gfx::Vec2 p0 = pts[i == 0 ? 0 : i - 1], p1 = pts[i], p2 = pts[i + 1], p3 = pts[std::min(i + 2, pts_n - 1)];
            gfx::Vec2 c1 = p1 + (p2 - p0) * (1.f / 6.f);
            gfx::Vec2 c2 = p2 - (p3 - p1) * (1.f / 6.f);
            c1.y = std::min(c1.y, r.bottom());
            c2.y = std::min(c2.y, r.bottom());
            path.cubic_to(c1, c2, p2);
        }
        if (closed) {
            path.line_to({pts.back().x, r.bottom()});
            path.line_to({pts.front().x, r.bottom()});
            path.close();
        }
    };
    if (fill_top.a > 0) {
        gfx::Path area;
        build(area, true);
        list_.fill_path(area, gfx::Paint(to_gfx(fill_top)));  // flat tint, no gradient
    }
    if (line.a > 0) {
        gfx::Path stroke;
        build(stroke, false);
        gfx::StrokeStyle st;
        st.width = line_width;
        st.join = gfx::LineJoin::round;
        st.cap = gfx::LineCap::round;
        list_.stroke_path(stroke, st, gfx::Paint(to_gfx(line)));
    }
}

void Painter::icon(Icon ic, const Rect& r, Color c, float stroke) {
    size_t i = static_cast<size_t>(ic);
    if (i >= icon_paths_.size()) return;
    if (!icon_paths_[i]) {
        auto p = std::make_unique<gfx::Path>();
        p->append_svg(icon_def(ic).stroke);
        icon_paths_[i] = std::move(p);
    }
    float s = std::min(r.w, r.h) / 24.f;
    Vec2 origin{snap(r.x + (r.w - 24.f * s) * 0.5f), snap(r.y + (r.h - 24.f * s) * 0.5f)};
    list_.push_transform(to_gfx(origin), s);
    gfx::StrokeStyle st;
    st.width = stroke;
    st.cap = gfx::LineCap::round;
    st.join = gfx::LineJoin::round;
    list_.stroke_path(*icon_paths_[i], st, gfx::Paint(to_gfx(c)));
    list_.pop_transform();
}

font::TextStyle Painter::font_style(const TextStyle& s) const {
    font::TextStyle f;
    f.family = s.family == FontFamily::mono ? "JetBrains Mono" : std::string();
    if (s.family == FontFamily::serif && serif_face_ != font::kNoFont) f.face = serif_face_;
    f.size_px = s.size * scale_;
    f.letter_spacing = s.letter_spacing * scale_;
    switch (s.weight) {
        case FontWeight::regular: f.weight = 400; break;
        case FontWeight::medium: f.weight = 500; break;
        case FontWeight::semibold: f.weight = 600; break;
        case FontWeight::bold: f.weight = 700; break;
    }
    return f;
}

float Painter::text_width(std::string_view s, const TextStyle& style) {
    return text_.measure(s, font_style(style)).width / scale_;
}

float Painter::line_height(const TextStyle& style) { return text_.line_metrics(font_style(style)).line_height / scale_; }

std::shared_ptr<const font::Layout> Painter::layout(std::string_view s, const TextStyle& style, float max_width,
                                                    const TextOptions& opts) {
    font::LayoutOptions lo;
    lo.max_width = max_width > 0 ? max_width * scale_ : 0;
    lo.wrap = opts.wrap;
    lo.max_lines = opts.max_lines;
    lo.ellipsis = max_width > 0 ? opts.ellipsis : font::Ellipsis::none;
    lo.align = opts.halign == HAlign::center ? font::Align::center
               : opts.halign == HAlign::right ? font::Align::right
                                              : font::Align::left;
    return text_.layout(s, font_style(style), lo);
}

void Painter::draw_layout(const font::Layout& lay, Vec2 pos, Color color) {
    if (lay.glyphs.empty() || color.a <= 0) return;
    // Snap the origin to the device grid so glyph bitmaps map 1:1 to pixels.
    float ox = std::round(pos.x * scale_), oy = std::round(pos.y * scale_);
    float inv = 1.f / scale_;
    const auto& atlas = text_.atlas();
    // Group by atlas page (almost always one).
    u32 page = lay.glyphs.front().page;
    quads_.clear();
    auto flush = [&](u32 pg) {
        if (quads_.empty()) return;
        const font::AtlasPage* ap = atlas.page(pg);
        if (!ap) {
            quads_.clear();
            return;
        }
        PageTex& pt = pages_[pg];
        if (pt.tex == 0 || pt.w != ap->width() || pt.h != ap->height()) {
            if (pt.tex) renderer_.destroy_texture(pt.tex);
            pt.tex = renderer_.create_texture(ap->width(), ap->height(), gfx::TextureFormat::r8);
            pt.w = ap->width();
            pt.h = ap->height();
            pt.generation = ~0ull;
        }
        list_.glyphs(pt.tex, quads_, to_gfx(color));
        quads_.clear();
    };
    for (const auto& g : lay.glyphs) {
        if (g.page != page) {
            flush(page);
            page = g.page;
        }
        const font::AtlasPage* ap = atlas.page(g.page);
        if (!ap) continue;
        float iw = 1.f / static_cast<float>(ap->width()), ih = 1.f / static_cast<float>(ap->height());
        gfx::GlyphQuad q;
        q.dst = {(ox + g.dst.x) * inv, (oy + g.dst.y) * inv, g.dst.w * inv, g.dst.h * inv};
        q.uv = {static_cast<float>(g.uv.x) * iw, static_cast<float>(g.uv.y) * ih, static_cast<float>(g.uv.w) * iw,
                static_cast<float>(g.uv.h) * ih};
        quads_.push_back(q);
    }
    flush(page);
}

float Painter::text(const Rect& r, std::string_view s, const TextStyle& style, Color color, const TextOptions& opts) {
    if (s.empty() || r.w <= 0) return 0;
    auto lay = layout(s, style, r.w, opts);
    float w = lay->width / scale_, h = lay->height / scale_;
    float x = r.x;
    // Alignment inside the layout already handles multi-line centering when a
    // max width is set; for single lines position the block ourselves.
    if (opts.halign == HAlign::center && opts.max_lines == 1) x = r.x + (r.w - w) * 0.5f;
    else if (opts.halign == HAlign::right && opts.max_lines == 1) x = r.right() - w;
    float y = r.y;
    if (opts.valign == VAlign::center) y = r.y + (r.h - h) * 0.5f;
    else if (opts.valign == VAlign::bottom) y = r.bottom() - h;
    // With an aligned layout (max_width set) the glyph x already includes the offset.
    if (opts.max_lines == 1 && opts.halign != HAlign::left) {
        float lx = lay->lines.empty() ? 0 : lay->lines[0].x / scale_;
        x -= lx;
    }
    draw_layout(*lay, {x, y}, color);
    return w;
}

void Painter::push_clip(const Rect& r, float radius) { list_.push_clip(to_gfx(r), radius); }
void Painter::pop_clip() { list_.pop_clip(); }
void Painter::push_opacity(float a) { list_.push_opacity(a); }
void Painter::pop_opacity() { list_.pop_opacity(); }
Rect Painter::clip_rect() const {
    auto r = list_.clip_rect();
    return {r.x, r.y, r.w, r.h};
}

}  // namespace mn::ui
