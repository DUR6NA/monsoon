// Immediate-mode draw recording.
//
// A DrawList records one frame of drawing commands in logical pixels. The
// device-pixel scale passed to reset() (and any pushed transforms) is applied
// while recording, so everything stored is already in device pixels and
// anti-aliasing is exactly one device pixel wide at any DPI.
//
// Recording is plain CPU work: a DrawList can be built on any thread, then
// handed to Renderer::render() on the render thread. reset() keeps all
// capacity, so steady-state recording performs no heap allocations.
//
// Output is two GPU-ready streams plus a batch list in painter's order:
//   * instanced quads (rect / ellipse / shadow / image / glyph / line segment),
//     shaded analytically with signed distance functions;
//   * triangle meshes with per-vertex AA edge distances (paths, polylines).
// Consecutive commands that can share a draw call are merged: quads merge
// unless they need different textures; meshes always merge.
#pragma once

#include <bit>
#include <cstring>
#include <memory>
#include <span>
#include <type_traits>
#include <vector>

#include "gfx/path.hpp"
#include "gfx/types.hpp"

namespace mn::gfx {

// Colours are packed as u32 and read by the GPU as R,G,B,A bytes.
static_assert(std::endian::native == std::endian::little, "gfx assumes a little-endian target");

// GPU instance of one analytic quad. Layout is shared with the shaders
// (shaders/common.h, ui.hlsl, ui.glsl): 96 bytes.
// QuadInstance kinds (low 4 bits of QuadInstance::flags).
namespace quad_kind {
inline constexpr u32 rect = 0;
inline constexpr u32 ellipse = 1;
inline constexpr u32 shadow = 2;
inline constexpr u32 image = 3;
inline constexpr u32 glyph = 4;
inline constexpr u32 segment = 5;
}  // namespace quad_kind

struct QuadInstance {
    float rect[4];       // x0 y0 x1 y1 device px (segment: p0, p1)
    float radii[4];      // tl tr br bl device px
    float geom[4];       // image/glyph: uv rect u0 v0 u1 v1; gradients: geometry
    u32 colors[4];       // paint stop colours (RGBA8, straight alpha)
    u32 stops;           // stop offsets, 4 x u8
    u32 border_color;    // RGBA8
    float param;         // border width | shadow sigma | segment half width
    float clip_radius;   // rounded clip radius (device px)
    u16 clip[4];         // clip rect x0 y0 x1 y1 (device px)
    u32 flags;           // see flag bits below
    u32 reserved;
};
static_assert(sizeof(QuadInstance) == 96);

// One vertex of a path/polyline mesh: 76 bytes.
struct MeshVertex {
    float pos[2];        // device px
    float edge[4];       // AA distances (see shaders/common.h edge_cov)
    float geom[4];       // gradient geometry
    u32 colors[4];
    u32 stops;
    u16 clip[4];
    float clip_radius;
    u32 flags;
};
static_assert(sizeof(MeshVertex) == 76);

// Flag bits (QuadInstance::flags and MeshVertex::flags).
namespace flag {
inline constexpr u32 kind_mask = 15u;
inline constexpr u32 paint_shift = 4;   // 0 solid, 1 linear, 2 radial
inline constexpr u32 stops_shift = 6;   // stop count - 1
inline constexpr u32 cap_shift = 8;     // LineCap
inline constexpr u32 border = 1u << 10;
inline constexpr u32 paint_on_border = 1u << 11;
inline constexpr u32 dither = 1u << 12;
}  // namespace flag

// Growable array of trivially copyable elements whose new slots are left
// uninitialised (std::vector would zero them): the hot recording path writes
// every field of each instance exactly once.
template <class T>
class PodBuffer {
    static_assert(std::is_trivially_copyable_v<T>);

public:
    T& push() {
        if (size_ == cap_) grow(size_ + 1);
        return data_[size_++];
    }
    void push_back(const T& v) { push() = v; }
    void reserve(size_t n) {
        if (n > cap_) grow(n);
    }
    void clear() { size_ = 0; }
    void pop_back() { --size_; }
    size_t size() const { return size_; }
    size_t capacity() const { return cap_; }
    bool empty() const { return size_ == 0; }
    T* data() { return data_.get(); }
    const T* data() const { return data_.get(); }
    T& back() { return data_[size_ - 1]; }
    T& operator[](size_t i) { return data_[i]; }
    std::span<const T> span() const { return {data_.get(), size_}; }

private:
    void grow(size_t need) {
        size_t c = cap_ ? cap_ * 2 : 256;
        while (c < need) c *= 2;
        auto p = std::make_unique_for_overwrite<T[]>(c);
        if (size_) std::memcpy(p.get(), data_.get(), size_ * sizeof(T));
        data_ = std::move(p);
        cap_ = c;
    }
    std::unique_ptr<T[]> data_;
    size_t size_ = 0, cap_ = 0;
};

struct Batch {
    enum class Kind : u8 { quads, mesh };
    Kind kind = Kind::quads;
    TextureId texture = 0;  // quads: texture to bind (0 = none needed)
    u32 first = 0;          // quads: first instance; mesh: first index
    u32 count = 0;          // quads: instances; mesh: indices
};

class DrawList {
public:
    DrawList();

    // Starts a new frame. `device_scale` converts logical to device pixels
    // (SDL_GetWindowDisplayScale). Clears all commands and stacks, keeps capacity.
    void reset(float device_scale = 1.0f);
    float device_scale() const { return scale_; }

    // Filled rounded rectangle with optional inside border.
    void rect(const Rect& r, const Paint& fill, const CornerRadii& radii, const Border& border);
    void rect(const Rect& r, const Paint& fill, const CornerRadii& radii = {});
    // Fast path: solid colour, no border.
    void rect(const Rect& r, Color fill, const CornerRadii& radii = {});
    // Gaussian drop shadow of a rounded box (CSS box-shadow semantics: blur is
    // the blur radius = 2 sigma, spread grows the box). Draw it before the shape.
    void shadow(const Rect& r, const CornerRadii& radii, float blur, float spread, Color color,
                Vec2 offset = {});
    void circle(Vec2 center, float radius, const Paint& fill, const Border& border = {});
    void ellipse(Vec2 center, Vec2 radii, const Paint& fill, const Border& border = {});
    // Straight line with exact analytic AA.
    void line(Vec2 p0, Vec2 p1, float width, Color color, LineCap cap = LineCap::butt);
    // Connected line strip (speed graphs). Overlapping parts of a translucent
    // polyline blend twice; use opaque colours for crisp results.
    void polyline(std::span<const Vec2> points, float width, const Paint& paint,
                  LineJoin join = LineJoin::miter, LineCap cap = LineCap::butt,
                  bool closed = false);
    // Arbitrary path (curves, concave shapes, holes, self-intersections).
    void fill_path(const Path& path, const Paint& paint, FillRule rule = FillRule::nonzero);
    void stroke_path(const Path& path, const StrokeStyle& style, const Paint& paint);
    // RGBA texture, optionally with rounded corners. `uv` is normalised.
    void image(const Rect& dst, TextureId texture, const Rect& uv = {0, 0, 1, 1},
               Color tint = Color::white(), const CornerRadii& radii = {});
    // Text fast path: R8 coverage atlas, colour x coverage.
    void glyphs(TextureId atlas, std::span<const GlyphQuad> quads, Color color);

    // Clip to a rectangle (intersected with the current clip), optionally
    // with rounded corners. Nested rounded clips keep only the innermost radius.
    void push_clip(const Rect& r, float radius = 0);
    void pop_clip();
    // Children are drawn at p * scale + translate (composes with the parent).
    void push_transform(Vec2 translate, float scale = 1);
    void pop_transform();
    // Multiplies the alpha of everything drawn until pop_opacity().
    void push_opacity(float alpha);
    void pop_opacity();

    // Current clip in logical coordinates of the current transform.
    Rect clip_rect() const;

    // Recorded data, consumed by Renderer::render().
    std::span<const QuadInstance> quads() const { return quads_.span(); }
    std::span<const MeshVertex> mesh_vertices() const { return verts_; }
    std::span<const u32> mesh_indices() const { return indices_; }
    std::span<const Batch> batches() const { return batches_; }
    bool empty() const { return batches_.empty(); }

private:
    struct Xform {
        float s;
        float tx, ty;
        Vec2 apply(Vec2 p) const { return {p.x * s + tx, p.y * s + ty}; }
    };
    struct Clip {
        float x0, y0, x1, y1;  // device px, integer-valued
        float radius;
    };
    struct EncodedPaint {
        u32 colors[4];
        u32 stops;
        float geom[4];
        u32 flags;
    };

    QuadInstance* push_quad(TextureId tex);
    void radii_to(QuadInstance& q, float w, float h, const CornerRadii& radii) const;
    void encode_paint(const Paint& p, float bx0, float by0, float bx1, float by1,
                      EncodedPaint& out) const;
    u32 apply_opacity(Color c) const;
    void set_clip(QuadInstance& q) const;
    void shape(u32 kind, const Rect& r, const Paint& fill, const CornerRadii& radii,
               const Border& border);
    void begin_mesh();
    void emit_mesh(const EncodedPaint& paint);
    bool cull(float x0, float y0, float x1, float y1) const;

    float scale_ = 1;
    float opacity_ = 1;
    Xform xf_{1, 0, 0};
    Clip clip_{};
    std::vector<Xform> xf_stack_;
    std::vector<Clip> clip_stack_;
    std::vector<float> opacity_stack_;

    PodBuffer<QuadInstance> quads_;
    std::vector<MeshVertex> verts_;
    std::vector<u32> indices_;
    std::vector<Batch> batches_;

    // Scratch for path processing (kept across frames).
    std::vector<Vec2> pts_;
    std::vector<Contour> contours_;
    std::vector<Vec2> xpts_;
    std::vector<Trapezoid> traps_;
    Tessellator tess_;
    AAMesh aa_;
};

}  // namespace mn::gfx
