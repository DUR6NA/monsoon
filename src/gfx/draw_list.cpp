#include "gfx/draw_list.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace mn::gfx {

namespace {

constexpr float kClipMax = 65535.0f;
constexpr float kFlattenTolerance = 0.2f;  // device px

u32 pack_stops(const Paint& p) {
    u32 v = 0;
    for (int i = 0; i < 4; ++i) {
        float o = i < p.count ? p.stops[i].offset : 1.0f;
        u32 b = u32(std::clamp(o, 0.0f, 1.0f) * 255.0f + 0.5f);
        v |= b << (8 * i);
    }
    return v;
}

CornerRadii clamp_radii(float w, float h, CornerRadii c) {
    c.tl = std::max(0.0f, c.tl);
    c.tr = std::max(0.0f, c.tr);
    c.br = std::max(0.0f, c.br);
    c.bl = std::max(0.0f, c.bl);
    float f = 1.0f;
    auto lim = [&f](float side, float a, float b) {
        if (a + b > side && a + b > 0) f = std::min(f, side / (a + b));
    };
    lim(w, c.tl, c.tr);
    lim(w, c.bl, c.br);
    lim(h, c.tl, c.bl);
    lim(h, c.tr, c.br);
    return {c.tl * f, c.tr * f, c.br * f, c.bl * f};
}

}  // namespace

DrawList::DrawList() {
    xf_stack_.reserve(16);
    clip_stack_.reserve(16);
    opacity_stack_.reserve(16);
    reset(1.0f);
}

void DrawList::reset(float device_scale) {
    scale_ = (device_scale > 0 && std::isfinite(device_scale)) ? device_scale : 1.0f;
    opacity_ = 1;
    xf_ = {scale_, 0, 0};
    clip_ = {0, 0, kClipMax, kClipMax, 0};
    xf_stack_.clear();
    clip_stack_.clear();
    opacity_stack_.clear();
    quads_.clear();
    verts_.clear();
    indices_.clear();
    batches_.clear();
}

// ---------------------------------------------------------------------------
// State stacks

void DrawList::push_clip(const Rect& r, float radius) {
    clip_stack_.push_back(clip_);
    Vec2 a = xf_.apply({r.x, r.y});
    Vec2 b = xf_.apply({r.right(), r.bottom()});
    auto snap = [](float v) {
        if (!std::isfinite(v)) return 0.0f;
        return std::clamp(std::round(v), 0.0f, kClipMax);
    };
    float x0 = snap(std::min(a.x, b.x)), x1 = snap(std::max(a.x, b.x));
    float y0 = snap(std::min(a.y, b.y)), y1 = snap(std::max(a.y, b.y));
    Clip c;
    c.x0 = std::max(x0, clip_.x0);
    c.y0 = std::max(y0, clip_.y0);
    c.x1 = std::max(c.x0, std::min(x1, clip_.x1));
    c.y1 = std::max(c.y0, std::min(y1, clip_.y1));
    float rad = radius > 0 ? radius * xf_.s : 0.0f;
    if (rad <= 0 && clip_.radius > 0) {
        // Keep the parent's rounding where the new clip still reaches one of
        // its corners.
        bool sx = c.x0 == clip_.x0 || c.x1 == clip_.x1;
        bool sy = c.y0 == clip_.y0 || c.y1 == clip_.y1;
        if (sx && sy) rad = clip_.radius;
    }
    c.radius = std::min(rad, std::min(c.x1 - c.x0, c.y1 - c.y0) * 0.5f);
    clip_ = c;
}

void DrawList::pop_clip() {
    if (clip_stack_.empty()) return;
    clip_ = clip_stack_.back();
    clip_stack_.pop_back();
}

void DrawList::push_transform(Vec2 t, float s) {
    xf_stack_.push_back(xf_);
    if (!(s > 0) || !std::isfinite(s)) s = 1;
    xf_ = {xf_.s * s, xf_.tx + t.x * xf_.s, xf_.ty + t.y * xf_.s};
}

void DrawList::pop_transform() {
    if (xf_stack_.empty()) return;
    xf_ = xf_stack_.back();
    xf_stack_.pop_back();
}

void DrawList::push_opacity(float alpha) {
    opacity_stack_.push_back(opacity_);
    opacity_ *= std::isfinite(alpha) ? std::clamp(alpha, 0.0f, 1.0f) : 1.0f;
}

void DrawList::pop_opacity() {
    if (opacity_stack_.empty()) return;
    opacity_ = opacity_stack_.back();
    opacity_stack_.pop_back();
}

Rect DrawList::clip_rect() const {
    float inv = 1.0f / xf_.s;
    return {(clip_.x0 - xf_.tx) * inv, (clip_.y0 - xf_.ty) * inv, (clip_.x1 - clip_.x0) * inv,
            (clip_.y1 - clip_.y0) * inv};
}

// ---------------------------------------------------------------------------
// Helpers

u32 DrawList::apply_opacity(Color c) const {
    if (opacity_ < 1.0f) c.a = u8(float(c.a) * opacity_ + 0.5f);
    return c.packed();
}

void DrawList::set_clip(QuadInstance& q) const {
    q.clip[0] = u16(clip_.x0);
    q.clip[1] = u16(clip_.y0);
    q.clip[2] = u16(clip_.x1);
    q.clip[3] = u16(clip_.y1);
    q.clip_radius = clip_.radius;
}

bool DrawList::cull(float x0, float y0, float x1, float y1) const {
    return !(x1 > clip_.x0 && y1 > clip_.y0 && x0 < clip_.x1 && y0 < clip_.y1);
}

QuadInstance* DrawList::push_quad(TextureId tex) {
    if (batches_.empty() || batches_.back().kind != Batch::Kind::quads ||
        (tex != 0 && batches_.back().texture != 0 && batches_.back().texture != tex)) {
        batches_.push_back({Batch::Kind::quads, tex, u32(quads_.size()), 0});
    } else if (tex != 0 && batches_.back().texture == 0) {
        batches_.back().texture = tex;
    }
    ++batches_.back().count;
    return &quads_.push();
}

void DrawList::radii_to(QuadInstance& q, float w, float h, const CornerRadii& radii) const {
    if (radii.is_zero()) {
        q.radii[0] = q.radii[1] = q.radii[2] = q.radii[3] = 0;
        return;
    }
    CornerRadii c = clamp_radii(w, h, radii);
    q.radii[0] = c.tl * xf_.s;
    q.radii[1] = c.tr * xf_.s;
    q.radii[2] = c.br * xf_.s;
    q.radii[3] = c.bl * xf_.s;
}

void DrawList::encode_paint(const Paint& p, float bx0, float by0, float bx1, float by1,
                            EncodedPaint& out) const {
    out.geom[0] = out.geom[1] = out.geom[2] = out.geom[3] = 0;
    if (p.is_solid()) {
        u32 c = apply_opacity(p.stops[0].color);
        out.colors[0] = out.colors[1] = out.colors[2] = out.colors[3] = c;
        out.stops = 0;
        out.flags = 0;
        return;
    }
    const int n = std::clamp(int(p.count), 2, 4);
    for (int i = 0; i < 4; ++i) out.colors[i] = apply_opacity(p.stops[std::min(i, n - 1)].color);
    out.stops = pack_stops(p);
    u32 kind = p.kind == Paint::Kind::radial ? 2u : 1u;
    out.flags = (kind << flag::paint_shift) | (u32(n - 1) << flag::stops_shift) | flag::dither;
    const float w = bx1 - bx0, h = by1 - by0;
    if (p.kind == Paint::Kind::linear) {
        if (p.absolute) {
            Vec2 a = xf_.apply(p.p0), b = xf_.apply(p.p1);
            out.geom[0] = a.x;
            out.geom[1] = a.y;
            out.geom[2] = b.x;
            out.geom[3] = b.y;
        } else {
            // CSS: the gradient line passes through the centre at `angle`,
            // long enough that the corners get the first/last stop colours.
            float a = p.angle * std::numbers::pi_v<float> / 180.0f;
            float sx = std::sin(a), cy = -std::cos(a);
            float len = std::abs(w * sx) + std::abs(h * cy);
            float cx0 = (bx0 + bx1) * 0.5f, cy0 = (by0 + by1) * 0.5f;
            out.geom[0] = cx0 - sx * len * 0.5f;
            out.geom[1] = cy0 - cy * len * 0.5f;
            out.geom[2] = cx0 + sx * len * 0.5f;
            out.geom[3] = cy0 + cy * len * 0.5f;
        }
    } else {
        if (p.absolute) {
            Vec2 c = xf_.apply(p.p0);
            out.geom[0] = c.x;
            out.geom[1] = c.y;
            out.geom[2] = p.p1.x * xf_.s;
            out.geom[3] = p.p1.y * xf_.s;
        } else {
            out.geom[0] = bx0 + p.p0.x * w;
            out.geom[1] = by0 + p.p0.y * h;
            out.geom[2] = p.p1.x * w * 0.5f;
            out.geom[3] = p.p1.y * h * 0.5f;
        }
    }
}

// ---------------------------------------------------------------------------
// Analytic shapes

void DrawList::shape(u32 kind, const Rect& r, const Paint& fill, const CornerRadii& radii,
                     const Border& border) {
    if (!(r.w > 0) || !(r.h > 0)) return;
    const bool has_border = border.width > 0 && !border.paint.invisible();
    const bool has_fill = !fill.invisible();
    if (!has_fill && !has_border) return;
    const Vec2 a = xf_.apply({r.x, r.y});
    const Vec2 b = xf_.apply({r.right(), r.bottom()});
    if (cull(a.x - 1, a.y - 1, b.x + 1, b.y + 1)) return;

    const bool fill_grad = has_fill && !fill.is_solid();
    const bool border_grad = has_border && !border.paint.is_solid();
    const float bw = has_border ? std::min(border.width * xf_.s, std::min(b.x - a.x, b.y - a.y) * 0.5f) : 0.0f;

    // Writes one instance: `slot_paint` goes into the gradient-capable paint
    // slot, `other` is the solid colour of the other role.
    auto emit = [&](const Paint* slot_paint, u32 other, u32 extra, float param) {
        QuadInstance& q = *push_quad(0);
        q.rect[0] = a.x;
        q.rect[1] = a.y;
        q.rect[2] = b.x;
        q.rect[3] = b.y;
        if (kind == quad_kind::rect) radii_to(q, r.w, r.h, radii);
        else q.radii[0] = q.radii[1] = q.radii[2] = q.radii[3] = 0;
        EncodedPaint ep;
        if (slot_paint) {
            encode_paint(*slot_paint, a.x, a.y, b.x, b.y, ep);
        } else {
            ep = {{0, 0, 0, 0}, 0, {0, 0, 0, 0}, 0};
        }
        std::memcpy(q.colors, ep.colors, sizeof(q.colors));
        std::memcpy(q.geom, ep.geom, sizeof(q.geom));
        q.stops = ep.stops;
        q.border_color = other;
        q.param = param;
        set_clip(q);
        q.flags = kind | ep.flags | extra;
        q.reserved = 0;
    };

    if (!has_border) {
        emit(&fill, 0, 0, 0);
    } else if (!border_grad) {
        // Paint slot holds the fill, the border colour is solid.
        emit(has_fill ? &fill : nullptr, apply_opacity(border.paint.color()), flag::border, bw);
    } else if (!fill_grad) {
        // Gradient border over a solid fill: swap the roles.
        emit(&border.paint, has_fill ? apply_opacity(fill.color()) : 0,
             flag::border | flag::paint_on_border, bw);
    } else {
        // Both gradients: fill first, then the border ring on top.
        emit(&fill, 0, 0, 0);
        emit(&border.paint, 0, flag::border | flag::paint_on_border, bw);
    }
}

void DrawList::rect(const Rect& r, const Paint& fill, const CornerRadii& radii, const Border& border) {
    shape(quad_kind::rect, r, fill, radii, border);
}

void DrawList::rect(const Rect& r, const Paint& fill, const CornerRadii& radii) {
    if (fill.is_solid()) return rect(r, fill.color(), radii);
    static const Border kNoBorder{};
    shape(quad_kind::rect, r, fill, radii, kNoBorder);
}

void DrawList::rect(const Rect& r, Color fill, const CornerRadii& radii) {
    if (fill.a == 0 || !(r.w > 0) || !(r.h > 0)) return;
    const float s = xf_.s;
    const float x0 = r.x * s + xf_.tx, y0 = r.y * s + xf_.ty;
    const float x1 = x0 + r.w * s, y1 = y0 + r.h * s;
    if (cull(x0 - 1, y0 - 1, x1 + 1, y1 + 1)) return;
    const u32 c = apply_opacity(fill);
    if ((c >> 24) == 0) return;
    QuadInstance& q = *push_quad(0);
    q.rect[0] = x0;
    q.rect[1] = y0;
    q.rect[2] = x1;
    q.rect[3] = y1;
    radii_to(q, r.w, r.h, radii);
    q.geom[0] = q.geom[1] = q.geom[2] = q.geom[3] = 0;
    q.colors[0] = q.colors[1] = q.colors[2] = q.colors[3] = c;
    q.stops = 0;
    q.border_color = 0;
    q.param = 0;
    set_clip(q);
    q.flags = quad_kind::rect;
    q.reserved = 0;
}

void DrawList::circle(Vec2 c, float radius, const Paint& fill, const Border& border) {
    if (!(radius > 0)) return;
    shape(quad_kind::rect, {c.x - radius, c.y - radius, radius * 2, radius * 2}, fill,
          CornerRadii(radius), border);
}

void DrawList::ellipse(Vec2 c, Vec2 r, const Paint& fill, const Border& border) {
    if (!(r.x > 0) || !(r.y > 0)) return;
    if (r.x == r.y) return circle(c, r.x, fill, border);
    shape(quad_kind::ellipse, {c.x - r.x, c.y - r.y, r.x * 2, r.y * 2}, fill, {}, border);
}

void DrawList::shadow(const Rect& r, const CornerRadii& radii, float blur, float spread,
                      Color color, Vec2 offset) {
    if (color.a == 0 || !std::isfinite(blur) || !std::isfinite(spread)) return;
    Rect s{r.x + offset.x - spread, r.y + offset.y - spread, r.w + 2 * spread, r.h + 2 * spread};
    if (!(s.w > 0) || !(s.h > 0)) return;
    CornerRadii c = radii;
    auto grow = [spread](float v) { return v > 0 ? std::max(0.0f, v + spread) : 0.0f; };
    c = clamp_radii(s.w, s.h, {grow(c.tl), grow(c.tr), grow(c.br), grow(c.bl)});
    float sigma = std::max(0.0f, blur) * 0.5f * xf_.s;
    if (sigma < 0.1f) {
        shape(quad_kind::rect, s, Paint(color), c, {});
        return;
    }
    Vec2 a = xf_.apply({s.x, s.y});
    Vec2 b = xf_.apply({s.right(), s.bottom()});
    float m = 3 * sigma + 1;
    if (cull(a.x - m, a.y - m, b.x + m, b.y + m)) return;
    QuadInstance* q = push_quad(0);
    *q = QuadInstance{};
    q->rect[0] = a.x;
    q->rect[1] = a.y;
    q->rect[2] = b.x;
    q->rect[3] = b.y;
    q->radii[0] = c.tl * xf_.s;
    q->radii[1] = c.tr * xf_.s;
    q->radii[2] = c.br * xf_.s;
    q->radii[3] = c.bl * xf_.s;
    q->colors[0] = apply_opacity(color);
    q->param = sigma;
    set_clip(*q);
    q->flags = quad_kind::shadow | flag::dither;
}

void DrawList::line(Vec2 p0, Vec2 p1, float width, Color color, LineCap cap) {
    if (color.a == 0 || !(width > 0)) return;
    Vec2 a = xf_.apply(p0), b = xf_.apply(p1);
    if (!std::isfinite(a.x + a.y + b.x + b.y)) return;
    float hw = width * 0.5f * xf_.s;
    if (cap == LineCap::butt && length(b - a) < 1e-6f) return;
    float m = hw * 2 + 2;
    if (cull(std::min(a.x, b.x) - m, std::min(a.y, b.y) - m, std::max(a.x, b.x) + m,
             std::max(a.y, b.y) + m))
        return;
    QuadInstance* q = push_quad(0);
    *q = QuadInstance{};
    q->rect[0] = a.x;
    q->rect[1] = a.y;
    q->rect[2] = b.x;
    q->rect[3] = b.y;
    q->colors[0] = apply_opacity(color);
    q->param = hw;
    set_clip(*q);
    q->flags = quad_kind::segment | (u32(cap) << flag::cap_shift);
}

void DrawList::image(const Rect& dst, TextureId texture, const Rect& uv, Color tint,
                     const CornerRadii& radii) {
    if (texture == 0 || tint.a == 0 || !(dst.w > 0) || !(dst.h > 0)) return;
    Vec2 a = xf_.apply({dst.x, dst.y});
    Vec2 b = xf_.apply({dst.right(), dst.bottom()});
    if (cull(a.x - 1, a.y - 1, b.x + 1, b.y + 1)) return;
    CornerRadii c = clamp_radii(dst.w, dst.h, radii);
    QuadInstance* q = push_quad(texture);
    *q = QuadInstance{};
    q->rect[0] = a.x;
    q->rect[1] = a.y;
    q->rect[2] = b.x;
    q->rect[3] = b.y;
    q->radii[0] = c.tl * xf_.s;
    q->radii[1] = c.tr * xf_.s;
    q->radii[2] = c.br * xf_.s;
    q->radii[3] = c.bl * xf_.s;
    q->geom[0] = uv.x;
    q->geom[1] = uv.y;
    q->geom[2] = uv.right();
    q->geom[3] = uv.bottom();
    q->colors[0] = apply_opacity(tint);
    set_clip(*q);
    q->flags = quad_kind::image;
}

void DrawList::glyphs(TextureId atlas, std::span<const GlyphQuad> glyphs, Color color) {
    if (atlas == 0 || glyphs.empty() || color.a == 0) return;
    QuadInstance t{};
    t.colors[0] = apply_opacity(color);
    if ((t.colors[0] >> 24) == 0) return;
    set_clip(t);
    t.flags = quad_kind::glyph;

    if (batches_.empty() || batches_.back().kind != Batch::Kind::quads ||
        (batches_.back().texture != 0 && batches_.back().texture != atlas)) {
        batches_.push_back({Batch::Kind::quads, atlas, u32(quads_.size()), 0});
    } else {
        batches_.back().texture = atlas;
    }
    if (quads_.capacity() < quads_.size() + glyphs.size())
        quads_.reserve(std::max(quads_.size() + glyphs.size(), quads_.capacity() * 2));

    const float s = xf_.s, tx = xf_.tx, ty = xf_.ty;
    const float cx0 = clip_.x0, cy0 = clip_.y0, cx1 = clip_.x1, cy1 = clip_.y1;
    u32 added = 0;
    for (const GlyphQuad& g : glyphs) {
        float x0 = g.dst.x * s + tx, y0 = g.dst.y * s + ty;
        float x1 = x0 + g.dst.w * s, y1 = y0 + g.dst.h * s;
        if (!(x1 > cx0 && y1 > cy0 && x0 < cx1 && y0 < cy1)) continue;
        t.rect[0] = x0;
        t.rect[1] = y0;
        t.rect[2] = x1;
        t.rect[3] = y1;
        t.geom[0] = g.uv.x;
        t.geom[1] = g.uv.y;
        t.geom[2] = g.uv.x + g.uv.w;
        t.geom[3] = g.uv.y + g.uv.h;
        quads_.push_back(t);
        ++added;
    }
    batches_.back().count += added;
    if (batches_.back().count == 0) batches_.pop_back();
}

// ---------------------------------------------------------------------------
// Meshes

void DrawList::emit_mesh(const EncodedPaint& paint) {
    if (aa_.indices.empty()) return;
    const u32 base = u32(verts_.size());
    if (batches_.empty() || batches_.back().kind != Batch::Kind::mesh)
        batches_.push_back({Batch::Kind::mesh, 0, u32(indices_.size()), 0});
    MeshVertex m{};
    for (int i = 0; i < 4; ++i) {
        m.geom[i] = paint.geom[i];
        m.colors[i] = paint.colors[i];
    }
    m.stops = paint.stops;
    m.clip[0] = u16(clip_.x0);
    m.clip[1] = u16(clip_.y0);
    m.clip[2] = u16(clip_.x1);
    m.clip[3] = u16(clip_.y1);
    m.clip_radius = clip_.radius;
    m.flags = paint.flags;
    for (const AAVertex& v : aa_.verts) {
        m.pos[0] = v.pos.x;
        m.pos[1] = v.pos.y;
        m.edge[0] = v.edge[0];
        m.edge[1] = v.edge[1];
        m.edge[2] = v.edge[2];
        m.edge[3] = v.edge[3];
        verts_.push_back(m);
    }
    for (u32 idx : aa_.indices) indices_.push_back(base + idx);
    batches_.back().count += u32(aa_.indices.size());
}

namespace {
struct Bounds {
    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
    void add(Vec2 p) {
        x0 = std::min(x0, p.x);
        y0 = std::min(y0, p.y);
        x1 = std::max(x1, p.x);
        y1 = std::max(y1, p.y);
    }
    bool valid() const { return x1 >= x0 && y1 >= y0; }
};
}  // namespace

void DrawList::polyline(std::span<const Vec2> points, float width, const Paint& paint,
                        LineJoin join, LineCap cap, bool closed) {
    if (points.empty() || !(width > 0) || paint.invisible()) return;
    xpts_.clear();
    Bounds bb;
    for (Vec2 p : points) {
        Vec2 d = xf_.apply(p);
        if (!std::isfinite(d.x) || !std::isfinite(d.y)) continue;
        if (!xpts_.empty() && std::abs(xpts_.back().x - d.x) < 1e-4f &&
            std::abs(xpts_.back().y - d.y) < 1e-4f)
            continue;
        xpts_.push_back(d);
        bb.add(d);
    }
    if (xpts_.empty()) return;
    const float hw = width * 0.5f * xf_.s;
    const float m = hw * 4 + 2;  // generous: miter tips
    if (cull(bb.x0 - m, bb.y0 - m, bb.x1 + m, bb.y1 + m)) return;
    aa_.clear();
    aa_.add_stroke(xpts_, Contour{0, u32(xpts_.size()), closed}, hw, join, cap, 4.0f);
    EncodedPaint ep;
    encode_paint(paint, bb.x0, bb.y0, bb.x1, bb.y1, ep);
    emit_mesh(ep);
}

void DrawList::fill_path(const Path& path, const Paint& paint, FillRule rule) {
    if (path.empty() || paint.invisible()) return;
    pts_.clear();
    contours_.clear();
    flatten(path, xf_.s, {xf_.tx, xf_.ty}, kFlattenTolerance, pts_, contours_);
    Bounds bb;
    for (Vec2 p : pts_) bb.add(p);
    if (!bb.valid() || cull(bb.x0 - 1, bb.y0 - 1, bb.x1 + 1, bb.y1 + 1)) return;
    traps_.clear();
    tess_.fill(pts_, contours_, rule, traps_);
    aa_.clear();
    aa_.add_trapezoids(traps_);
    aa_.add_fill_fringe(pts_, contours_, rule, 1.0f);
    EncodedPaint ep;
    encode_paint(paint, bb.x0, bb.y0, bb.x1, bb.y1, ep);
    emit_mesh(ep);
}

void DrawList::stroke_path(const Path& path, const StrokeStyle& style, const Paint& paint) {
    if (path.empty() || !(style.width > 0) || paint.invisible()) return;
    pts_.clear();
    contours_.clear();
    flatten(path, xf_.s, {xf_.tx, xf_.ty}, kFlattenTolerance, pts_, contours_);
    Bounds bb;
    for (Vec2 p : pts_) bb.add(p);
    const float hw = style.width * 0.5f * xf_.s;
    const float m = hw * std::max(style.miter_limit, 1.0f) + 2;
    if (!bb.valid() || cull(bb.x0 - m, bb.y0 - m, bb.x1 + m, bb.y1 + m)) return;
    aa_.clear();
    for (const Contour& c : contours_)
        aa_.add_stroke(pts_, c, hw, style.join, style.cap, std::max(style.miter_limit, 1.0f));
    EncodedPaint ep;
    encode_paint(paint, bb.x0, bb.y0, bb.x1, bb.y1, ep);
    emit_mesh(ep);
}

}  // namespace mn::gfx
