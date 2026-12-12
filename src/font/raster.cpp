#include "font/raster.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace mn::font {

namespace {

constexpr size_t kMaxFlattenPoints = 4u << 20;
constexpr int kMaxSegmentsPerCurve = 512;

bool finite(Point p) { return std::isfinite(p.x) && std::isfinite(p.y); }

float length(Point p) { return std::sqrt(p.x * p.x + p.y * p.y); }

}  // namespace

// --- coverage curves ---------------------------------------------------------

CoverageCurve make_coverage_curve(float gamma, float contrast) {
    CoverageCurve c{};
    if (!(gamma > 0.05f)) gamma = 1.f;
    contrast = std::clamp(contrast, 0.f, 1.f);
    for (int i = 0; i < 256; ++i) {
        double v = i / 255.0;
        v = std::pow(v, 1.0 / gamma);
        double s = v * v * (3.0 - 2.0 * v);
        v += contrast * (s - v);
        c[static_cast<size_t>(i)] = static_cast<u8>(std::clamp(static_cast<int>(v * 255.0 + 0.5), 0, 255));
    }
    c[0] = 0;
    c[255] = 255;
    return c;
}

const CoverageCurve& identity_curve() {
    static const CoverageCurve c = [] {
        CoverageCurve r{};
        for (int i = 0; i < 256; ++i) r[static_cast<size_t>(i)] = static_cast<u8>(i);
        return r;
    }();
    return c;
}

float text_alpha_exponent(float lum) {
    if (!(lum >= 0.f)) lum = 0.f;
    if (lum > 1.f) lum = 1.f;
    return 1.12f - 0.32f * lum;
}

float srgb_luminance(u8 r, u8 g, u8 b) {
    auto lin = [](u8 v) {
        float c = static_cast<float>(v) / 255.f;
        return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
    };
    return 0.2126f * lin(r) + 0.7152f * lin(g) + 0.0722f * lin(b);
}

// --- flattening ----------------------------------------------------------------

void flatten(const Path& path, const Transform& t, float tolerance, Polylines& out) {
    out.clear();
    if (!(tolerance > 1e-4f)) tolerance = 1e-4f;
    const auto& verbs = path.verbs();
    const auto& pts = path.points();
    size_t pi = 0;
    size_t contour_start = 0;
    bool overflow = false;

    auto finish_contour = [&]() {
        size_t n = out.points.size() - contour_start;
        if (n < 2) {
            out.points.resize(contour_start);
        } else {
            out.ends.push_back(static_cast<u32>(out.points.size()));
        }
        contour_start = out.points.size();
    };
    auto push = [&](Point p) {
        if (out.points.size() >= kMaxFlattenPoints) {
            overflow = true;
            return;
        }
        if (out.points.size() > contour_start) {
            Point q = out.points.back();
            if (q.x == p.x && q.y == p.y) return;
        }
        out.points.push_back(p);
    };

    Point cur{};
    for (PathVerb v : verbs) {
        if (overflow) break;
        switch (v) {
            case PathVerb::move:
                finish_contour();
                if (pi >= pts.size()) return out.clear();
                cur = t.apply(pts[pi++]);
                push(cur);
                break;
            case PathVerb::line:
                if (pi >= pts.size()) return out.clear();
                cur = t.apply(pts[pi++]);
                push(cur);
                break;
            case PathVerb::quad: {
                if (pi + 2 > pts.size()) return out.clear();
                Point p0 = cur, p1 = t.apply(pts[pi]), p2 = t.apply(pts[pi + 1]);
                pi += 2;
                float ddx = p0.x - 2.f * p1.x + p2.x, ddy = p0.y - 2.f * p1.y + p2.y;
                float m = std::sqrt(ddx * ddx + ddy * ddy);
                int n = 1;
                if (m > 0.f && std::isfinite(m))
                    n = static_cast<int>(std::ceil(std::sqrt(0.25f * m / tolerance)));
                n = std::clamp(n, 1, kMaxSegmentsPerCurve);
                for (int i = 1; i <= n; ++i) {
                    float s = static_cast<float>(i) / static_cast<float>(n), u = 1.f - s;
                    push({u * u * p0.x + 2.f * u * s * p1.x + s * s * p2.x,
                          u * u * p0.y + 2.f * u * s * p1.y + s * s * p2.y});
                }
                cur = p2;
                break;
            }
            case PathVerb::cubic: {
                if (pi + 3 > pts.size()) return out.clear();
                Point p0 = cur, p1 = t.apply(pts[pi]), p2 = t.apply(pts[pi + 1]), p3 = t.apply(pts[pi + 2]);
                pi += 3;
                float ax = p0.x - 2.f * p1.x + p2.x, ay = p0.y - 2.f * p1.y + p2.y;
                float bx = p1.x - 2.f * p2.x + p3.x, by = p1.y - 2.f * p2.y + p3.y;
                float m = std::max(std::sqrt(ax * ax + ay * ay), std::sqrt(bx * bx + by * by));
                int n = 1;
                if (m > 0.f && std::isfinite(m))
                    n = static_cast<int>(std::ceil(std::sqrt(0.75f * m / tolerance)));
                n = std::clamp(n, 1, kMaxSegmentsPerCurve);
                for (int i = 1; i <= n; ++i) {
                    float s = static_cast<float>(i) / static_cast<float>(n), u = 1.f - s;
                    float c0 = u * u * u, c1 = 3.f * u * u * s, c2 = 3.f * u * s * s, c3 = s * s * s;
                    push({c0 * p0.x + c1 * p1.x + c2 * p2.x + c3 * p3.x,
                          c0 * p0.y + c1 * p1.y + c2 * p2.y + c3 * p3.y});
                }
                cur = p3;
                break;
            }
            case PathVerb::close:
                finish_contour();
                break;
        }
    }
    finish_contour();
    if (overflow) {
        out.clear();
        return;
    }
    for (const Point& p : out.points) {
        if (!finite(p) || std::fabs(p.x) > 1e7f || std::fabs(p.y) > 1e7f) {
            out.clear();
            return;
        }
    }
}

void embolden(Polylines& lines, float dx, float dy) {
    if (dx == 0.f && dy == 0.f) return;
    // Orientation of the whole outline decides which side is "outside".
    double area = 0.0;
    size_t begin = 0;
    for (u32 end : lines.ends) {
        size_t n = end - begin;
        for (size_t i = 0; i < n; ++i) {
            const Point& a = lines.points[begin + i];
            const Point& b = lines.points[begin + (i + 1) % n];
            area += static_cast<double>(a.x) * b.y - static_cast<double>(b.x) * a.y;
        }
        begin = end;
    }
    if (area == 0.0) return;
    const float sign = area > 0.0 ? 1.f : -1.f;
    const float hx = dx * 0.5f, hy = dy * 0.5f;

    std::vector<Point> src = lines.points;
    begin = 0;
    for (u32 end : lines.ends) {
        size_t n = end - begin;
        if (n < 3) {
            begin = end;
            continue;
        }
        for (size_t i = 0; i < n; ++i) {
            Point v = src[begin + i];
            // Nearest distinct neighbours.
            Point prev = v, next = v;
            for (size_t k = 1; k < n; ++k) {
                prev = src[begin + (i + n - k) % n];
                if (prev.x != v.x || prev.y != v.y) break;
            }
            for (size_t k = 1; k < n; ++k) {
                next = src[begin + (i + k) % n];
                if (next.x != v.x || next.y != v.y) break;
            }
            Point d0{v.x - prev.x, v.y - prev.y}, d1{next.x - v.x, next.y - v.y};
            float l0 = length(d0), l1 = length(d1);
            if (l0 <= 0.f || l1 <= 0.f) continue;
            d0 = {d0.x / l0, d0.y / l0};
            d1 = {d1.x / l1, d1.y / l1};
            Point n0{sign * d0.y, -sign * d0.x}, n1{sign * d1.y, -sign * d1.x};
            float dot = n0.x * n1.x + n0.y * n1.y;
            Point sum{n0.x + n1.x, n0.y + n1.y};
            Point m;
            float denom = 1.f + dot;
            if (denom < 0.0625f) {
                float l = length(sum);
                if (l < 1e-6f) continue;
                m = {sum.x / l, sum.y / l};
            } else {
                m = {sum.x / denom, sum.y / denom};
                float l = length(m);
                if (l > 4.f) m = {m.x * 4.f / l, m.y * 4.f / l};
            }
            lines.points[begin + i] = {v.x + m.x * hx, v.y + m.y * hy};
        }
        begin = end;
    }
}

// --- accumulation rasterizer -----------------------------------------------------

void Rasterizer::reset(int width, int height) {
    w_ = std::max(0, width);
    h_ = std::max(0, height);
    stride_ = static_cast<size_t>(w_) + 2;
    acc_.assign(stride_ * static_cast<size_t>(h_), 0.f);
}

void Rasterizer::span(int row, float xa, float xb, float d) {
    float* a = acc_.data() + static_cast<size_t>(row) * stride_;
    float x0 = std::min(xa, xb), x1 = std::max(xa, xb);
    int i0 = static_cast<int>(x0);  // x0 >= 0
    float x1c = std::ceil(x1);
    int i1 = static_cast<int>(x1c);
    if (i1 <= i0 + 1) {
        float xm = 0.5f * (xa + xb) - static_cast<float>(i0);
        a[i0] += d - d * xm;
        a[i0 + 1] += d * xm;
        return;
    }
    float s = 1.f / (x1 - x0);
    float x0f = x0 - static_cast<float>(i0);
    float a0 = 0.5f * s * (1.f - x0f) * (1.f - x0f);
    float x1f = x1 - x1c + 1.f;
    float am = 0.5f * s * x1f * x1f;
    a[i0] += d * a0;
    if (i1 == i0 + 2) {
        a[i0 + 1] += d * (1.f - a0 - am);
    } else {
        float a1 = s * (1.5f - x0f);
        a[i0 + 1] += d * (a1 - a0);
        for (int x = i0 + 2; x < i1 - 1; ++x) a[x] += d * s;
        float a2 = a1 + static_cast<float>(i1 - i0 - 3) * s;
        a[i1 - 1] += d * (1.f - a2 - am);
    }
    a[i1] += d * am;
}

void Rasterizer::span_clipped(int row, float xa, float xb, float d) {
    const float w = static_cast<float>(w_);
    if (xa >= 0.f && xb >= 0.f && xa <= w && xb <= w) {
        span(row, xa, xb, d);
        return;
    }
    if (xa <= 0.f && xb <= 0.f) {
        acc_[static_cast<size_t>(row) * stride_] += d;  // wholly left: full winding change
        return;
    }
    if (xa >= w && xb >= w) return;  // wholly right: affects nothing visible
    // Split at x = 0 and x = w.
    const float dxs = xb - xa;
    float cuts[4] = {0.f, 1.f, 1.f, 1.f};
    int nc = 1;
    const float t_left = -xa / dxs, t_right = (w - xa) / dxs;
    if (t_left > 0.f && t_left < 1.f) cuts[nc++] = t_left;
    if (t_right > 0.f && t_right < 1.f) cuts[nc++] = t_right;
    if (nc == 3 && cuts[1] > cuts[2]) std::swap(cuts[1], cuts[2]);
    cuts[nc++] = 1.f;
    for (int i = 0; i + 1 < nc; ++i) {
        float t0 = cuts[i], t1 = cuts[i + 1];
        if (t1 <= t0) continue;
        float pa = xa + dxs * t0, pb = xa + dxs * t1;
        float dp = d * (t1 - t0);
        float mid = 0.5f * (pa + pb);
        if (mid <= 0.f) {
            acc_[static_cast<size_t>(row) * stride_] += dp;
        } else if (mid < w) {
            span(row, std::clamp(pa, 0.f, w), std::clamp(pb, 0.f, w), dp);
        }
    }
}

void Rasterizer::line(Point p0, Point p1) {
    if (!finite(p0) || !finite(p1) || p0.y == p1.y || w_ <= 0 || h_ <= 0) return;
    float dir = 1.f;
    if (p0.y > p1.y) {
        std::swap(p0, p1);
        dir = -1.f;
    }
    const float h = static_cast<float>(h_);
    if (p1.y <= 0.f || p0.y >= h) return;
    float dxdy = (p1.x - p0.x) / (p1.y - p0.y);
    float ys = std::max(p0.y, 0.f), ye = std::min(p1.y, h);
    int r0 = static_cast<int>(ys);
    int r1 = std::min(static_cast<int>(std::ceil(ye)), h_);
    float x = p0.x + (ys - p0.y) * dxdy;
    for (int r = r0; r < r1; ++r) {
        float ya = std::max(static_cast<float>(r), ys);
        float yb = std::min(static_cast<float>(r + 1), ye);
        float dy = yb - ya;
        if (dy <= 0.f) continue;
        float xn = x + dxdy * dy;
        span_clipped(r, x, xn, dy * dir);
        x = xn;
    }
}

void Rasterizer::resolve(u8* out, size_t stride, FillRule fill, const CoverageCurve* curve) const {
    for (int y = 0; y < h_; ++y) {
        const float* a = acc_.data() + static_cast<size_t>(y) * stride_;
        u8* o = out + static_cast<size_t>(y) * stride;
        float acc = 0.f;
        for (int x = 0; x < w_; ++x) {
            acc += a[x];
            float v = std::fabs(acc);
            if (fill == FillRule::nonzero) {
                v = std::min(v, 1.f);
            } else {
                v = std::fmod(v, 2.f);
                if (v > 1.f) v = 2.f - v;
            }
            int c = static_cast<int>(v * 255.f + 0.5f);
            c = std::clamp(c, 0, 255);
            o[x] = curve ? (*curve)[static_cast<size_t>(c)] : static_cast<u8>(c);
        }
    }
}

// --- entry points ------------------------------------------------------------------

namespace {

void accumulate(Rasterizer& r, const Polylines& lines, float ox, float oy) {
    size_t begin = 0;
    for (u32 end : lines.ends) {
        size_t n = end - begin;
        for (size_t i = 0; i < n; ++i) {
            Point a = lines.points[begin + i];
            Point b = lines.points[begin + (i + 1) % n];
            r.line({a.x - ox, a.y - oy}, {b.x - ox, b.y - oy});
        }
        begin = end;
    }
}

}  // namespace

Bitmap rasterize(const Path& path, const Transform& t, const RasterOptions& opt) {
    Bitmap bmp;
    Polylines lines;
    flatten(path, t, opt.tolerance, lines);
    if (lines.points.empty()) return bmp;
    if (opt.embolden_x != 0.f || opt.embolden_y != 0.f) embolden(lines, opt.embolden_x, opt.embolden_y);
    float x0 = lines.points[0].x, y0 = lines.points[0].y, x1 = x0, y1 = y0;
    for (const Point& p : lines.points) {
        x0 = std::min(x0, p.x);
        y0 = std::min(y0, p.y);
        x1 = std::max(x1, p.x);
        y1 = std::max(y1, p.y);
    }
    float fx0 = std::floor(x0), fy0 = std::floor(y0), fx1 = std::ceil(x1), fy1 = std::ceil(y1);
    if (fx1 - fx0 > static_cast<float>(kMaxBitmapDim) || fy1 - fy0 > static_cast<float>(kMaxBitmapDim))
        return bmp;
    int w = static_cast<int>(fx1 - fx0), h = static_cast<int>(fy1 - fy0);
    if (w <= 0 || h <= 0) return bmp;
    Rasterizer r;
    r.reset(w, h);
    accumulate(r, lines, fx0, fy0);
    bmp.width = w;
    bmp.height = h;
    bmp.left = static_cast<int>(fx0);
    bmp.top = static_cast<int>(fy0);
    bmp.pixels.resize(static_cast<size_t>(w) * static_cast<size_t>(h));
    r.resolve(bmp.pixels.data(), static_cast<size_t>(w), opt.fill, opt.curve);
    // Trim fully transparent borders (curves rarely reach their control box).
    int top = 0, bottom = h, left = w, right = 0;
    while (top < h) {
        const u8* row = bmp.pixels.data() + static_cast<size_t>(top) * static_cast<size_t>(w);
        if (std::any_of(row, row + w, [](u8 v) { return v != 0; })) break;
        ++top;
    }
    if (top == h) return Bitmap{};
    while (bottom > top) {
        const u8* row = bmp.pixels.data() + static_cast<size_t>(bottom - 1) * static_cast<size_t>(w);
        if (std::any_of(row, row + w, [](u8 v) { return v != 0; })) break;
        --bottom;
    }
    for (int y = top; y < bottom; ++y) {
        const u8* row = bmp.pixels.data() + static_cast<size_t>(y) * static_cast<size_t>(w);
        for (int x = 0; x < w; ++x) {
            if (row[x]) {
                left = std::min(left, x);
                right = std::max(right, x + 1);
            }
        }
    }
    if (top == 0 && bottom == h && left == 0 && right == w) return bmp;
    Bitmap out;
    out.width = right - left;
    out.height = bottom - top;
    out.left = bmp.left + left;
    out.top = bmp.top + top;
    out.pixels.resize(static_cast<size_t>(out.width) * static_cast<size_t>(out.height));
    for (int y = 0; y < out.height; ++y) {
        std::memcpy(out.pixels.data() + static_cast<size_t>(y) * static_cast<size_t>(out.width),
                    bmp.pixels.data() + static_cast<size_t>(y + top) * static_cast<size_t>(w) + static_cast<size_t>(left),
                    static_cast<size_t>(out.width));
    }
    return out;
}

void rasterize_into(const Path& path, const Transform& t, int width, int height, u8* out, size_t stride,
                    const RasterOptions& opt) {
    if (width <= 0 || height <= 0 || !out) return;
    width = std::min(width, kMaxBitmapDim);
    height = std::min(height, kMaxBitmapDim);
    Polylines lines;
    flatten(path, t, opt.tolerance, lines);
    if (opt.embolden_x != 0.f || opt.embolden_y != 0.f) embolden(lines, opt.embolden_x, opt.embolden_y);
    Rasterizer r;
    r.reset(width, height);
    accumulate(r, lines, 0.f, 0.f);
    r.resolve(out, stride, opt.fill, opt.curve);
}

}  // namespace mn::font
