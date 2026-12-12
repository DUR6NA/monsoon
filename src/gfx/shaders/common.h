// Shading code shared by the HLSL (SDL_GPU: DXIL / SPIR-V) and GLSL (OpenGL)
// backends, so both render with exactly the same math.
//
// Written in the common subset of HLSL and GLSL. The including prelude maps
// vec2/vec3/vec4/mix/fract (HLSL) or saturate (GLSL) and provides
// tex_sample(uv) and tex_size(). Rules: no scalar-splat constructors, no
// mixed vector/scalar intrinsics, no globals other than #defines.
//
// Coordinates are device pixels with the origin at the top-left. Colours are
// sRGB with premultiplied alpha after unpacking; blending is ONE, 1-SRC_ALPHA
// in sRGB space (like browsers), so design colours come out exactly.

#define K_RECT 0u
#define K_ELLIPSE 1u
#define K_SHADOW 2u
#define K_IMAGE 3u
#define K_GLYPH 4u
#define K_SEGMENT 5u

#define P_SOLID 0u
#define P_LINEAR 1u
#define P_RADIAL 2u

#define CAP_BUTT 0u
#define CAP_ROUND 1u
#define CAP_SQUARE 2u

#define F_BORDER 1024u
#define F_PAINT_ON_BORDER 2048u
#define F_DITHER 4096u

uint flag_kind(uint f) { return f & 15u; }
uint flag_paint(uint f) { return (f >> 4u) & 3u; }
uint flag_nstops(uint f) { return ((f >> 6u) & 3u) + 1u; }
uint flag_cap(uint f) { return (f >> 8u) & 3u; }

vec4 premul(vec4 c) { return vec4(c.rgb * c.a, c.a); }

vec2 v2(float a) { return vec2(a, a); }
vec3 v3(float a) { return vec3(a, a, a); }
vec4 v4(float a) { return vec4(a, a, a, a); }

// Device pixel position -> clip space. y grows downwards on screen.
// Geometry is nudged by 1/64 px so edges at "nice" coordinates never sit
// exactly on pixel centres: D3D/Vulkan and GL break such rasterization ties
// in opposite vertical directions (GL's window y is flipped), and the nudge
// makes every backend cover exactly the same pixels.
vec4 to_clip(vec2 p, vec2 viewport) {
    vec2 q = p + v2(0.015625);
    return vec4(q.x / viewport.x * 2.0 - 1.0, 1.0 - q.y / viewport.y * 2.0, 0.0, 1.0);
}

// ---------------------------------------------------------------------------
// Signed distance functions (negative inside).

// Rounded box centred at the origin, half size b, radii r = (tl, tr, br, bl).
float sd_round_box(vec2 p, vec2 b, vec4 r) {
    float rad = p.x > 0.0 ? (p.y > 0.0 ? r.z : r.y) : (p.y > 0.0 ? r.w : r.x);
    vec2 q = abs(p) - b + v2(rad);
    return min(max(q.x, q.y), 0.0) + length(max(q, v2(0.0))) - rad;
}

// Ellipse centred at the origin with semi-axes ab (first-order approximation,
// exact on the boundary, which is all anti-aliasing needs).
float sd_ellipse(vec2 p, vec2 ab) {
    vec2 a = max(ab, v2(1e-4));
    float k0 = length(p / a);
    float k1 = length(p / (a * a));
    return k1 > 1e-6 ? k0 * (k0 - 1.0) / k1 : -min(a.x, a.y);
}

// Exact coverage of the pixel [x-0.5, x+0.5] by the interval [lo, hi].
float span_cov(float x, float lo, float hi) {
    return saturate(min(x + 0.5, hi) - max(x - 0.5, lo));
}

// Coverage of an anti-aliased boundary from signed distance d.
float sd_cov(float d) { return saturate(0.5 - d); }

// Clip: hard edges at integer device pixels (scissor semantics), optionally
// with rounded corners of the given radius.
float clip_cov(vec2 p, vec4 clip, float radius) {
    if (p.x < clip.x || p.y < clip.y || p.x >= clip.z || p.y >= clip.w) return 0.0;
    if (radius <= 0.0) return 1.0;
    vec2 c = (clip.xy + clip.zw) * 0.5;
    vec2 hs = (clip.zw - clip.xy) * 0.5;
    return sd_cov(sd_round_box(p - c, hs, v4(radius)));
}

// ---------------------------------------------------------------------------
// Paint

// Interleaved gradient noise in [0, 1): breaks up 8-bit banding in gradients
// and shadows. Deterministic per pixel, identical on every backend.
float noise(vec2 p) {
    return fract(52.9829189 * fract(dot(floor(p), vec2(0.06711056, 0.00583715))));
}

// Evaluates a paint at p. Colours c0..c3 are premultiplied.
vec4 paint_at(vec2 p, uint flags, vec4 geom, vec4 c0, vec4 c1, vec4 c2, vec4 c3, vec4 stops) {
    uint kind = flag_paint(flags);
    if (kind == P_SOLID) return c0;
    float t;
    if (kind == P_LINEAR) {
        vec2 d = geom.zw - geom.xy;
        float dd = dot(d, d);
        t = dd > 0.0 ? dot(p - geom.xy, d) / dd : 0.0;
    } else {
        t = length((p - geom.xy) / max(geom.zw, v2(1e-4)));
    }
    t = saturate(t);
    uint n = flag_nstops(flags);
    vec4 col = c0;
    if (t > stops.x) col = mix(c0, c1, saturate((t - stops.x) / max(stops.y - stops.x, 1e-6)));
    if (n > 2u && t > stops.y) col = mix(c1, c2, saturate((t - stops.y) / max(stops.z - stops.y, 1e-6)));
    if (n > 3u && t > stops.z) col = mix(c2, c3, saturate((t - stops.z) / max(stops.w - stops.z, 1e-6)));
    return col;
}

// +-0.5 LSB of colour noise for gradients (keeps rgb <= alpha).
vec4 dither_color(vec4 c, vec2 p) {
    float n = (noise(p) - 0.5) / 255.0;
    return vec4(clamp(c.rgb + v3(n), v3(0.0), v3(c.a)), c.a);
}

// +-0.5 LSB of alpha noise for soft shadows (scales the premultiplied colour).
vec4 dither_alpha(vec4 c, vec2 p) {
    if (c.a <= 0.0) return c;
    float n = (noise(p) - 0.5) / 255.0;
    float a = saturate(c.a + n);
    return c * (a / c.a);
}

// ---------------------------------------------------------------------------
// Gaussian rounded-box shadow (Evan Wallace,
// https://madebyevan.com/shaders/fast-rounded-rectangle-shadows/).

float gaussian(float x, float sigma) {
    return exp(-(x * x) / (2.0 * sigma * sigma)) / (2.50662827463 * sigma);
}

vec2 erf2(vec2 x) {
    vec2 s = sign(x);
    vec2 a = abs(x);
    vec2 r = v2(1.0) + (v2(0.278393) + (v2(0.230389) + v2(0.078108) * (a * a)) * a) * a;
    r = r * r;
    return s - s / (r * r);
}

float shadow_x(float x, float y, float sigma, float corner, vec2 hs) {
    float delta = min(hs.y - corner - abs(y), 0.0);
    float curved = hs.x - corner + sqrt(max(0.0, corner * corner - delta * delta));
    vec2 integral = v2(0.5) + v2(0.5) * erf2((vec2(x, x) + vec2(-curved, curved)) * (0.70710678 / sigma));
    return integral.y - integral.x;
}

// p relative to the box centre; hs = half size; r = per-corner radii.
float shadow_mask(vec2 p, vec2 hs, float sigma, vec4 r) {
    float corner = p.x > 0.0 ? (p.y > 0.0 ? r.z : r.y) : (p.y > 0.0 ? r.w : r.x);
    corner = min(corner, min(hs.x, hs.y));
    float lo = p.y - hs.y;
    float hi = p.y + hs.y;
    float start = clamp(-3.0 * sigma, lo, hi);
    float stop = clamp(3.0 * sigma, lo, hi);
    float stp = (stop - start) / 4.0;
    float y = start + stp * 0.5;
    float v = 0.0;
    for (int i = 0; i < 4; i++) {
        v += shadow_x(p.x, p.y - y, sigma, corner, hs) * gaussian(y, sigma) * stp;
        y += stp;
    }
    return v;
}

// ---------------------------------------------------------------------------
// Instanced quads (rect, ellipse, shadow, image, glyph, segment)

// Corner of the quad for vertex 0..5 (two triangles).
vec2 quad_corner(uint vid) {
    uint i = vid % 6u;
    float x = (i == 1u || i == 2u || i == 4u) ? 1.0 : 0.0;
    float y = (i == 2u || i == 4u || i == 5u) ? 1.0 : 0.0;
    return vec2(x, y);
}

// Computes the screen-space quad of an instance. Outputs the device pixel
// position `pos` and `local`: texture coordinates for images and glyphs,
// (along, across) coordinates for segments.
void quad_geometry(uint vid, vec4 rect, vec4 geom, float param, vec4 clip, uint flags,
                   out vec2 pos, out vec2 local) {
    vec2 c = quad_corner(vid);
    uint kind = flag_kind(flags);
    if (kind == K_SEGMENT) {
        vec2 p0 = rect.xy;
        vec2 d = rect.zw - rect.xy;
        float len = length(d);
        vec2 dir = len > 1e-6 ? d / len : vec2(1.0, 0.0);
        vec2 nrm = vec2(-dir.y, dir.x);
        float hw = param;
        float ext = (flag_cap(flags) == CAP_BUTT ? 0.0 : hw) + 1.0;
        float along = mix(-ext, len + ext, c.x);
        float across = mix(-(hw + 1.0), hw + 1.0, c.y);
        pos = p0 + dir * along + nrm * across;
        local = vec2(along, across);
        return;
    }
    float expand = 1.0;
    if (kind == K_SHADOW) expand = 3.0 * param + 1.0;
    if (kind == K_GLYPH) expand = 0.0;
    vec2 lo = max(rect.xy - v2(expand), clip.xy);
    vec2 hi = max(min(rect.zw + v2(expand), clip.zw), lo);
    pos = mix(lo, hi, c);
    vec2 size = max(rect.zw - rect.xy, v2(1e-6));
    local = mix(geom.xy, geom.zw, (pos - rect.xy) / size);
}

// Combines fill and an inside border: border composited over the fill
// within the border band, then everything masked by the outer coverage.
vec4 fill_with_border(vec4 fill, vec4 border, float band, float outer) {
    return (fill * (1.0 - band * border.a) + border * band) * outer;
}

// Fragment colour (premultiplied) of an instanced quad before clipping.
// `texel` is the texture sample at `local` (images and glyphs only).
vec4 quad_shade(vec2 p, vec2 local, vec4 rect, vec4 radii, vec4 geom, vec4 c0, vec4 c1,
                vec4 c2, vec4 c3, vec4 stops, vec4 bcol, float param, uint flags, vec4 texel) {
    uint kind = flag_kind(flags);
    vec2 center = (rect.xy + rect.zw) * 0.5;
    vec2 hs = (rect.zw - rect.xy) * 0.5;
    vec2 q = p - center;

    if (kind == K_GLYPH) return c0 * texel.r;

    if (kind == K_SHADOW) {
        float sigma = max(param, 0.25);
        vec4 s = c0 * shadow_mask(q, hs, sigma, radii);
        return (flags & F_DITHER) != 0u ? dither_alpha(s, p) : s;
    }

    if (kind == K_SEGMENT) {
        float len = length(rect.zw - rect.xy);
        float hw = param;
        uint cap = flag_cap(flags);
        float cov;
        if (cap == CAP_ROUND) {
            float u = local.x - clamp(local.x, 0.0, len);
            cov = sd_cov(length(vec2(u, local.y)) - hw) * min(1.0, 2.0 * hw);
        } else {
            float e = cap == CAP_SQUARE ? hw : 0.0;
            cov = span_cov(local.x, -e, len + e) * span_cov(local.y, -hw, hw);
        }
        return c0 * cov;
    }

    float outer;
    float band = 0.0;
    if (kind == K_ELLIPSE) {
        outer = sd_cov(sd_ellipse(q, hs));
        if ((flags & F_BORDER) != 0u)
            band = 1.0 - sd_cov(sd_ellipse(q, max(hs - v2(param), v2(0.0))));
    } else {
        float d = sd_round_box(q, hs, radii);
        // min() with the exact box coverage keeps sub-pixel thin rects exact.
        outer = min(sd_cov(d), span_cov(p.x, rect.x, rect.z) * span_cov(p.y, rect.y, rect.w));
        if ((flags & F_BORDER) != 0u) {
            vec2 ihs = hs - v2(param);
            if (ihs.x <= 0.0 || ihs.y <= 0.0) {
                band = 1.0;
            } else {
                vec4 ir = max(radii - v4(param), v4(0.0));
                band = 1.0 - sd_cov(sd_round_box(q, ihs, ir));
            }
        }
    }

    if (kind == K_IMAGE) {
        // texel is premultiplied; c0 is the premultiplied tint.
        return texel * c0 * outer;
    }

    vec4 pc = paint_at(p, flags, geom, c0, c1, c2, c3, stops);
    if (flag_paint(flags) != P_SOLID && (flags & F_DITHER) != 0u) pc = dither_color(pc, p);
    bool swap = (flags & F_PAINT_ON_BORDER) != 0u;
    vec4 fill = swap ? bcol : pc;
    vec4 border = swap ? pc : bcol;
    return fill_with_border(fill, border, band, outer);
}

// Complete quad fragment: clip, texture fetch, shading. Uses the prelude's
// tex_sample()/tex_size(). params = (border width | sigma | half width, clip radius).
vec4 quad_fragment(vec2 p, vec2 local, vec4 rect, vec4 radii, vec4 geom, vec4 c0, vec4 c1,
                   vec4 c2, vec4 c3, vec4 stops, vec4 bcol, vec2 params, vec4 clip, uint flags) {
    float cc = clip_cov(p, clip, params.y);
    if (cc <= 0.0) return v4(0.0);
    uint kind = flag_kind(flags);
    vec4 texel = v4(0.0);
    if (kind == K_IMAGE || kind == K_GLYPH) {
        vec2 uv = local;
        if (kind == K_IMAGE) {
            // Stay half a texel inside the source rectangle so atlas
            // neighbours never bleed into the anti-aliased edge.
            vec2 ht = v2(0.5) / max(tex_size(), v2(1.0));
            vec2 lo = min(geom.xy, geom.zw) + ht;
            vec2 hi = max(geom.xy, geom.zw) - ht;
            uv = clamp(uv, min(lo, hi), max(lo, hi));
        }
        texel = tex_sample(uv);
    }
    return quad_shade(p, local, rect, radii, geom, c0, c1, c2, c3, stops, bcol, params.x, flags,
                      texel) * cc;
}

// ---------------------------------------------------------------------------
// Triangle meshes (paths, polylines)

// edge = (a, b, c, d): signed distances (positive inside) to the two side
// boundaries of a stroke and to its start/end, or to a fill edge. Exact box
// filter of the pixel footprint, also for hairlines thinner than a pixel.
float edge_cov(vec4 e) {
    float across = saturate(min(e.x, 0.5) + min(e.y, 0.5));
    float along = saturate(min(e.z, 0.5) + min(e.w, 0.5));
    return across * along;
}

vec4 mesh_shade(vec2 p, vec4 edge, vec4 geom, vec4 c0, vec4 c1, vec4 c2, vec4 c3, vec4 stops,
                uint flags) {
    vec4 pc = paint_at(p, flags, geom, c0, c1, c2, c3, stops);
    if (flag_paint(flags) != P_SOLID && (flags & F_DITHER) != 0u) pc = dither_color(pc, p);
    return pc * edge_cov(edge);
}

vec4 mesh_fragment(vec2 p, vec4 edge, vec4 geom, vec4 c0, vec4 c1, vec4 c2, vec4 c3,
                   vec4 stops, vec4 clip, float clip_radius, uint flags) {
    float cc = clip_cov(p, clip, clip_radius);
    if (cc <= 0.0) return v4(0.0);
    return mesh_shade(p, edge, geom, c0, c1, c2, c3, stops, flags) * cc;
}
