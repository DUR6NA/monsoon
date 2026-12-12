#include "gfx/path.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace mn::gfx {

namespace {

constexpr float kPi = std::numbers::pi_v<float>;

bool finite(Vec2 p) { return std::isfinite(p.x) && std::isfinite(p.y); }

Vec2 normalize(Vec2 v) {
    float l = length(v);
    return l > 1e-12f ? v / l : Vec2{1, 0};
}

// CSS-style radius clamping: scale all radii down uniformly so adjacent
// corners never overlap.
CornerRadii clamp_radii(const Rect& r, CornerRadii c) {
    c.tl = std::max(0.0f, c.tl);
    c.tr = std::max(0.0f, c.tr);
    c.br = std::max(0.0f, c.br);
    c.bl = std::max(0.0f, c.bl);
    float f = 1.0f;
    auto lim = [&f](float side, float a, float b) {
        if (a + b > side && a + b > 0) f = std::min(f, side / (a + b));
    };
    lim(r.w, c.tl, c.tr);
    lim(r.w, c.bl, c.br);
    lim(r.h, c.tl, c.bl);
    lim(r.h, c.tr, c.br);
    return {c.tl * f, c.tr * f, c.br * f, c.bl * f};
}

}  // namespace

// ---------------------------------------------------------------------------
// Path construction

void Path::clear() {
    verbs_.clear();
    pts_.clear();
    start_ = cur_ = {};
    open_ = false;
}

void Path::ensure_started() {
    if (!open_) move_to(cur_);
}

Path& Path::move_to(Vec2 p) {
    verbs_.push_back(Verb::move);
    pts_.push_back(p);
    start_ = cur_ = p;
    open_ = true;
    return *this;
}

Path& Path::line_to(Vec2 p) {
    ensure_started();
    verbs_.push_back(Verb::line);
    pts_.push_back(p);
    cur_ = p;
    return *this;
}

Path& Path::quad_to(Vec2 c, Vec2 p) {
    ensure_started();
    verbs_.push_back(Verb::quad);
    pts_.push_back(c);
    pts_.push_back(p);
    cur_ = p;
    return *this;
}

Path& Path::cubic_to(Vec2 c1, Vec2 c2, Vec2 p) {
    ensure_started();
    verbs_.push_back(Verb::cubic);
    pts_.push_back(c1);
    pts_.push_back(c2);
    pts_.push_back(p);
    cur_ = p;
    return *this;
}

Path& Path::close() {
    if (open_) {
        verbs_.push_back(Verb::close);
        cur_ = start_;
        open_ = false;
    }
    return *this;
}

Path& Path::arc(Vec2 c, float r, float a0, float a1) {
    Vec2 p0{c.x + r * std::cos(a0), c.y + r * std::sin(a0)};
    if (open_)
        line_to(p0);
    else
        move_to(p0);
    float sweep = a1 - a0;
    if (!(std::abs(sweep) > 1e-7f) || !(r > 0)) return *this;
    int n = std::clamp(int(std::ceil(std::abs(sweep) / (kPi * 0.5f) - 1e-4f)), 1, 64);
    float step = sweep / float(n);
    float k = 4.0f / 3.0f * std::tan(step * 0.25f) * r;
    float a = a0;
    for (int i = 0; i < n; ++i) {
        float b = (i == n - 1) ? a1 : a + step;
        float ca = std::cos(a), sa = std::sin(a), cb = std::cos(b), sb = std::sin(b);
        Vec2 e0{c.x + r * ca, c.y + r * sa};
        Vec2 e1{c.x + r * cb, c.y + r * sb};
        cubic_to({e0.x - k * sa, e0.y + k * ca}, {e1.x + k * sb, e1.y - k * cb}, e1);
        a = b;
    }
    return *this;
}

Path& Path::svg_arc_to(Vec2 radii, float x_rotation_deg, bool large_arc, bool sweep, Vec2 p) {
    ensure_started();
    Vec2 p0 = cur_;
    if (p0 == p) return *this;
    double rx = std::abs(double(radii.x)), ry = std::abs(double(radii.y));
    if (rx < 1e-9 || ry < 1e-9) return line_to(p);
    double phi = double(x_rotation_deg) * std::numbers::pi / 180.0;
    double cp = std::cos(phi), sp = std::sin(phi);
    double dx2 = (double(p0.x) - p.x) * 0.5, dy2 = (double(p0.y) - p.y) * 0.5;
    double x1p = cp * dx2 + sp * dy2;
    double y1p = -sp * dx2 + cp * dy2;
    double lambda = (x1p * x1p) / (rx * rx) + (y1p * y1p) / (ry * ry);
    if (lambda > 1) {
        double s = std::sqrt(lambda);
        rx *= s;
        ry *= s;
    }
    double num = rx * rx * ry * ry - rx * rx * y1p * y1p - ry * ry * x1p * x1p;
    double den = rx * rx * y1p * y1p + ry * ry * x1p * x1p;
    double coef = den > 0 ? std::sqrt(std::max(0.0, num / den)) : 0.0;
    if (large_arc == sweep) coef = -coef;
    double cxp = coef * rx * y1p / ry;
    double cyp = -coef * ry * x1p / rx;
    double cx = cp * cxp - sp * cyp + (double(p0.x) + p.x) * 0.5;
    double cy = sp * cxp + cp * cyp + (double(p0.y) + p.y) * 0.5;
    auto angle = [](double ux, double uy, double vx, double vy) {
        return std::atan2(ux * vy - uy * vx, ux * vx + uy * vy);
    };
    double ux = (x1p - cxp) / rx, uy = (y1p - cyp) / ry;
    double vx = (-x1p - cxp) / rx, vy = (-y1p - cyp) / ry;
    double t0 = angle(1, 0, ux, uy);
    double dt = angle(ux, uy, vx, vy);
    if (!sweep && dt > 0) dt -= 2 * std::numbers::pi;
    if (sweep && dt < 0) dt += 2 * std::numbers::pi;
    int n = std::clamp(int(std::ceil(std::abs(dt) / (std::numbers::pi * 0.5) - 1e-6)), 1, 64);
    double step = dt / n;
    double k = 4.0 / 3.0 * std::tan(step * 0.25);
    auto map = [&](double x, double y) {
        return Vec2{float(cx + cp * rx * x - sp * ry * y), float(cy + sp * rx * x + cp * ry * y)};
    };
    double a = t0;
    for (int i = 0; i < n; ++i) {
        double b = a + step;
        double ca = std::cos(a), sa = std::sin(a), cb = std::cos(b), sb = std::sin(b);
        Vec2 end = (i == n - 1) ? p : map(cb, sb);
        cubic_to(map(ca - k * sa, sa + k * ca), map(cb + k * sb, sb - k * cb), end);
        a = b;
    }
    return *this;
}

Path& Path::add_rect(const Rect& r) {
    move_to({r.x, r.y});
    line_to({r.right(), r.y});
    line_to({r.right(), r.bottom()});
    line_to({r.x, r.bottom()});
    return close();
}

Path& Path::add_rounded_rect(const Rect& r, const CornerRadii& radii) {
    CornerRadii c = clamp_radii(r, radii);
    if (c.is_zero()) return add_rect(r);
    const float h = kPi * 0.5f;
    move_to({r.x + c.tl, r.y});
    if (c.tr > 0) arc({r.right() - c.tr, r.y + c.tr}, c.tr, -h, 0);
    else line_to({r.right(), r.y});
    if (c.br > 0) arc({r.right() - c.br, r.bottom() - c.br}, c.br, 0, h);
    else line_to({r.right(), r.bottom()});
    if (c.bl > 0) arc({r.x + c.bl, r.bottom() - c.bl}, c.bl, h, 2 * h);
    else line_to({r.x, r.bottom()});
    if (c.tl > 0) arc({r.x + c.tl, r.y + c.tl}, c.tl, 2 * h, 3 * h);
    else line_to({r.x, r.y});
    return close();
}

Path& Path::add_circle(Vec2 center, float radius) {
    return add_ellipse(center, {radius, radius});
}

Path& Path::add_ellipse(Vec2 c, Vec2 r) {
    const float k = 0.5522847498f;
    float kx = r.x * k, ky = r.y * k;
    move_to({c.x + r.x, c.y});
    cubic_to({c.x + r.x, c.y + ky}, {c.x + kx, c.y + r.y}, {c.x, c.y + r.y});
    cubic_to({c.x - kx, c.y + r.y}, {c.x - r.x, c.y + ky}, {c.x - r.x, c.y});
    cubic_to({c.x - r.x, c.y - ky}, {c.x - kx, c.y - r.y}, {c.x, c.y - r.y});
    cubic_to({c.x + kx, c.y - r.y}, {c.x + r.x, c.y - ky}, {c.x + r.x, c.y});
    return close();
}

Path& Path::add_polygon(std::span<const Vec2> pts, bool closed) {
    if (pts.empty()) return *this;
    move_to(pts[0]);
    for (size_t i = 1; i < pts.size(); ++i) line_to(pts[i]);
    if (closed) close();
    return *this;
}

Rect Path::bounds() const {
    if (pts_.empty()) return {};
    float x0 = pts_[0].x, y0 = pts_[0].y, x1 = x0, y1 = y0;
    for (Vec2 p : pts_) {
        x0 = std::min(x0, p.x);
        y0 = std::min(y0, p.y);
        x1 = std::max(x1, p.x);
        y1 = std::max(y1, p.y);
    }
    return {x0, y0, x1 - x0, y1 - y0};
}

// ---------------------------------------------------------------------------
// SVG path data

namespace {

struct SvgLexer {
    std::string_view s;
    size_t i = 0;

    void skip_ws() {
        while (i < s.size() && (s[i] == ' ' || s[i] == ',' || s[i] == '\t' || s[i] == '\n' ||
                                s[i] == '\r' || s[i] == '\f'))
            ++i;
    }
    bool at_number() {
        skip_ws();
        if (i >= s.size()) return false;
        char c = s[i];
        return (c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.';
    }
    bool number(float& out) {
        skip_ws();
        size_t st = i;
        if (i < s.size() && (s[i] == '-' || s[i] == '+')) ++i;
        bool digits = false, dot = false;
        while (i < s.size()) {
            char c = s[i];
            if (c >= '0' && c <= '9') {
                digits = true;
                ++i;
            } else if (c == '.' && !dot) {
                dot = true;
                ++i;
            } else {
                break;
            }
        }
        if (!digits) {
            i = st;
            return false;
        }
        if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
            size_t save = i;
            ++i;
            if (i < s.size() && (s[i] == '-' || s[i] == '+')) ++i;
            bool exp_digits = false;
            while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
                exp_digits = true;
                ++i;
            }
            if (!exp_digits) i = save;
        }
        // Manual parse (locale independent, no allocation).
        double mant = 0, scale = 1;
        int exp10 = 0;
        bool neg = false, in_frac = false;
        size_t j = st;
        if (s[j] == '-' || s[j] == '+') neg = s[j++] == '-';
        for (; j < i; ++j) {
            char c = s[j];
            if (c == '.') {
                in_frac = true;
            } else if (c >= '0' && c <= '9') {
                if (in_frac) {
                    scale *= 0.1;
                    mant += (c - '0') * scale;
                } else {
                    mant = mant * 10 + (c - '0');
                }
            } else if (c == 'e' || c == 'E') {
                ++j;
                bool eneg = false;
                if (j < i && (s[j] == '-' || s[j] == '+')) eneg = s[j++] == '-';
                int e = 0;
                for (; j < i; ++j) e = std::min(e * 10 + (s[j] - '0'), 400);
                exp10 = eneg ? -e : e;
                break;
            }
        }
        double v = mant * std::pow(10.0, exp10);
        out = float(neg ? -v : v);
        return std::isfinite(out);
    }
    bool flag(bool& out) {
        skip_ws();
        if (i < s.size() && (s[i] == '0' || s[i] == '1')) {
            out = s[i++] == '1';
            return true;
        }
        return false;
    }
};

}  // namespace

bool Path::append_svg(std::string_view d) {
    SvgLexer lx{d};
    char cmd = 0;
    Vec2 last_ctrl = cur_;
    char prev_cmd = 0;
    for (;;) {
        lx.skip_ws();
        if (lx.i >= d.size()) return true;
        char c = d[lx.i];
        bool is_cmd = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
        if (is_cmd) {
            cmd = c;
            ++lx.i;
        } else if (cmd == 0 || !lx.at_number()) {
            return false;
        }
        bool rel = cmd >= 'a';
        Vec2 base = rel ? cur_ : Vec2{};
        char uc = char(rel ? cmd - 32 : cmd);
        float v[7];
        auto read = [&](int n) {
            for (int k = 0; k < n; ++k)
                if (!lx.number(v[k])) return false;
            return true;
        };
        switch (uc) {
            case 'M':
                if (!read(2)) return false;
                move_to(base + Vec2{v[0], v[1]});
                cmd = rel ? 'l' : 'L';  // subsequent pairs are implicit lineto
                last_ctrl = cur_;
                break;
            case 'L':
                if (!read(2)) return false;
                line_to(base + Vec2{v[0], v[1]});
                last_ctrl = cur_;
                break;
            case 'H':
                if (!read(1)) return false;
                line_to({(rel ? cur_.x : 0) + v[0], cur_.y});
                last_ctrl = cur_;
                break;
            case 'V':
                if (!read(1)) return false;
                line_to({cur_.x, (rel ? cur_.y : 0) + v[0]});
                last_ctrl = cur_;
                break;
            case 'C':
                if (!read(6)) return false;
                cubic_to(base + Vec2{v[0], v[1]}, base + Vec2{v[2], v[3]}, base + Vec2{v[4], v[5]});
                last_ctrl = base + Vec2{v[2], v[3]};
                break;
            case 'S': {
                if (!read(4)) return false;
                Vec2 c1 = (prev_cmd == 'C' || prev_cmd == 'S') ? cur_ * 2 - last_ctrl : cur_;
                cubic_to(c1, base + Vec2{v[0], v[1]}, base + Vec2{v[2], v[3]});
                last_ctrl = base + Vec2{v[0], v[1]};
                break;
            }
            case 'Q':
                if (!read(4)) return false;
                quad_to(base + Vec2{v[0], v[1]}, base + Vec2{v[2], v[3]});
                last_ctrl = base + Vec2{v[0], v[1]};
                break;
            case 'T': {
                if (!read(2)) return false;
                Vec2 c1 = (prev_cmd == 'Q' || prev_cmd == 'T') ? cur_ * 2 - last_ctrl : cur_;
                quad_to(c1, base + Vec2{v[0], v[1]});
                last_ctrl = c1;
                break;
            }
            case 'A': {
                bool large = false, sw = false;
                if (!lx.number(v[0]) || !lx.number(v[1]) || !lx.number(v[2]) || !lx.flag(large) ||
                    !lx.flag(sw) || !lx.number(v[3]) || !lx.number(v[4]))
                    return false;
                svg_arc_to({v[0], v[1]}, v[2], large, sw, base + Vec2{v[3], v[4]});
                last_ctrl = cur_;
                break;
            }
            case 'Z':
                close();
                last_ctrl = cur_;
                cmd = 0;  // numbers may not follow Z
                break;
            default:
                return false;
        }
        prev_cmd = uc;
    }
}

std::optional<Path> Path::from_svg(std::string_view d) {
    Path p;
    if (!p.append_svg(d)) return std::nullopt;
    return p;
}

// ---------------------------------------------------------------------------
// Flattening

void flatten(const Path& path, float scale, Vec2 offset, float tolerance,
             std::vector<Vec2>& points, std::vector<Contour>& contours) {
    const float tol = std::max(tolerance, 1e-3f);
    auto X = [&](Vec2 p) { return Vec2{p.x * scale + offset.x, p.y * scale + offset.y}; };
    auto pts = path.points();
    size_t pi = 0;
    Contour cur;
    bool in = false;
    Vec2 last{};

    auto add = [&](Vec2 p) {
        if (!finite(p)) return;
        if (points.size() > cur.first) {
            Vec2 b = points.back();
            if (std::abs(b.x - p.x) < 1e-4f && std::abs(b.y - p.y) < 1e-4f) return;
        }
        points.push_back(p);
    };
    auto finish = [&](bool closed) {
        if (!in) return;
        in = false;
        u32 count = u32(points.size()) - cur.first;
        if (closed && count >= 2) {
            Vec2 a = points[cur.first], b = points.back();
            if (std::abs(a.x - b.x) < 1e-4f && std::abs(a.y - b.y) < 1e-4f) {
                points.pop_back();
                --count;
            }
        }
        if (count == 0) return;
        cur.count = count;
        cur.closed = closed;
        contours.push_back(cur);
    };
    auto begin = [&](Vec2 p) {
        cur = Contour{u32(points.size()), 0, false};
        in = true;
        add(p);
        last = p;
    };

    for (Path::Verb v : path.verbs()) {
        switch (v) {
            case Path::Verb::move:
                finish(false);
                begin(X(pts[pi++]));
                break;
            case Path::Verb::line: {
                Vec2 p = X(pts[pi++]);
                if (!in) begin(last);
                add(p);
                last = p;
                break;
            }
            case Path::Verb::quad: {
                Vec2 c = X(pts[pi]), p = X(pts[pi + 1]);
                pi += 2;
                if (!in) begin(last);
                Vec2 dd = last - c * 2 + p;
                float m = length(dd);
                int n = std::clamp(int(std::ceil(std::sqrt(0.25f * m / tol))), 1, 256);
                for (int k = 1; k <= n; ++k) {
                    float t = float(k) / float(n), u = 1 - t;
                    add(last * (u * u) + c * (2 * u * t) + p * (t * t));
                }
                last = p;
                break;
            }
            case Path::Verb::cubic: {
                Vec2 c1 = X(pts[pi]), c2 = X(pts[pi + 1]), p = X(pts[pi + 2]);
                pi += 3;
                if (!in) begin(last);
                float m = std::max(length(last - c1 * 2 + c2), length(c1 - c2 * 2 + p));
                int n = std::clamp(int(std::ceil(std::sqrt(0.75f * m / tol))), 1, 512);
                Vec2 p0 = last;
                for (int k = 1; k <= n; ++k) {
                    float t = float(k) / float(n), u = 1 - t;
                    add(p0 * (u * u * u) + c1 * (3 * u * u * t) + c2 * (3 * u * t * t) + p * (t * t * t));
                }
                last = p;
                break;
            }
            case Path::Verb::close:
                if (in) last = points.size() > cur.first ? points[cur.first] : last;
                finish(true);
                break;
        }
    }
    finish(false);
}

// ---------------------------------------------------------------------------
// Area helpers

double trapezoid_area(std::span<const Trapezoid> t) {
    double a = 0;
    for (const Trapezoid& z : t)
        a += (double(z.x0r - z.x0l) + double(z.x1r - z.x1l)) * 0.5 * double(z.y1 - z.y0);
    return a;
}

double shoelace_area(std::span<const Vec2> pts, std::span<const Contour> contours) {
    double total = 0;
    for (const Contour& c : contours) {
        if (c.count < 3) continue;
        double s = 0;
        for (u32 i = 0; i < c.count; ++i) {
            Vec2 a = pts[c.first + i], b = pts[c.first + (i + 1) % c.count];
            s += double(a.x) * b.y - double(b.x) * a.y;
        }
        total += s * 0.5;
    }
    return total;
}

int winding_number(std::span<const Vec2> pts, std::span<const Contour> contours, Vec2 p) {
    int w = 0;
    for (const Contour& c : contours) {
        if (c.count < 2) continue;
        for (u32 i = 0; i < c.count; ++i) {
            Vec2 a = pts[c.first + i], b = pts[c.first + (i + 1) % c.count];
            float side = cross(b - a, p - a);
            if (a.y <= p.y) {
                if (b.y > p.y && side > 0) ++w;
            } else if (b.y <= p.y && side < 0) {
                --w;
            }
        }
    }
    return w;
}

// ---------------------------------------------------------------------------
// Tessellation: sweep-line trapezoidation

void Tessellator::emit(const Open& o, double y_bottom, std::vector<Trapezoid>& out) const {
    if (!(y_bottom > o.y)) return;
    const Edge& l = edges_[size_t(o.left)];
    const Edge& r = edges_[size_t(o.right)];
    Trapezoid t;
    t.y0 = float(o.y);
    t.y1 = float(y_bottom);
    t.x0l = float(l.x_at(o.y));
    t.x0r = float(r.x_at(o.y));
    t.x1l = float(l.x_at(y_bottom));
    t.x1r = float(r.x_at(y_bottom));
    if (t.x0r < t.x0l) t.x0r = t.x0l;
    if (t.x1r < t.x1l) t.x1r = t.x1l;
    if (t.y1 > t.y0 && (t.x0r > t.x0l || t.x1r > t.x1l)) out.push_back(t);
}

bool Tessellator::fill(std::span<const Vec2> pts, std::span<const Contour> contours,
                       FillRule rule, std::vector<Trapezoid>& out) {
    edges_.clear();
    ys_.clear();
    for (const Contour& c : contours) {
        if (c.count < 3 || size_t(c.first) + c.count > pts.size()) continue;
        for (u32 i = 0; i < c.count; ++i) {
            Vec2 a = pts[c.first + i], b = pts[c.first + (i + 1) % c.count];
            if (!finite(a) || !finite(b) || a.y == b.y) continue;
            Edge e;
            if (a.y < b.y) {
                e = {a.x, a.y, b.x, b.y, 0, 1};
            } else {
                e = {b.x, b.y, a.x, a.y, 0, -1};
            }
            e.dxdy = (e.x1 - e.x0) / (e.y1 - e.y0);
            edges_.push_back(e);
            ys_.push_back(e.y0);
            ys_.push_back(e.y1);
        }
    }
    if (edges_.empty()) return true;
    std::sort(ys_.begin(), ys_.end());
    ys_.erase(std::unique(ys_.begin(), ys_.end()), ys_.end());
    std::sort(edges_.begin(), edges_.end(), [](const Edge& a, const Edge& b) { return a.y0 < b.y0; });

    const bool nonzero = rule == FillRule::nonzero;
    auto inside = [nonzero](int w) { return nonzero ? w != 0 : (w & 1) != 0; };
    constexpr double kMinSlab = 1e-6;  // device px
    constexpr double kTol = 1e-9;

    // Work budget against adversarial inputs with a quadratic number of crossings.
    long long budget = 40'000'000;
    bool complete = true;

    active_.clear();
    open_.clear();
    size_t next = 0;
    double y = ys_.front();

    for (size_t k = 0; k + 1 < ys_.size() && complete; ++k) {
        const double ya = ys_[k], yb = ys_[k + 1];
        std::erase_if(active_, [&](int i) { return edges_[size_t(i)].y1 <= ya; });
        while (next < edges_.size() && edges_[next].y0 <= ya) active_.push_back(int(next++));
        y = ya;

        while (y < yb) {
            double y_end = yb;
            for (;;) {
                // Order by x at the middle of the candidate slab (insertion
                // sort: the order is nearly unchanged between slabs).
                double ym = (y + y_end) * 0.5;
                keys_.resize(active_.size());
                for (size_t i = 0; i < active_.size(); ++i) keys_[i] = edges_[size_t(active_[i])].x_at(ym);
                for (size_t i = 1; i < active_.size(); ++i) {
                    double kk = keys_[i];
                    int ai = active_[i];
                    size_t j = i;
                    while (j > 0 && keys_[j - 1] > kk) {
                        keys_[j] = keys_[j - 1];
                        active_[j] = active_[j - 1];
                        --j;
                    }
                    keys_[j] = kk;
                    active_[j] = ai;
                }
                budget -= (long long)active_.size() + 1;
                // Earliest crossing of adjacent edges inside (y, y_end).
                double yc_min = y_end;
                for (size_t i = 0; i + 1 < active_.size(); ++i) {
                    const Edge& e0 = edges_[size_t(active_[i])];
                    const Edge& e1 = edges_[size_t(active_[i + 1])];
                    double top = e1.x_at(y) - e0.x_at(y);
                    double bot = e1.x_at(y_end) - e0.x_at(y_end);
                    if (top >= -kTol && bot >= -kTol) continue;
                    double ds = e0.dxdy - e1.dxdy;
                    if (std::abs(ds) < 1e-12) continue;
                    double yc = y + top / ds;
                    if (yc > y + kMinSlab && yc < yc_min - kMinSlab) yc_min = yc;
                }
                if (yc_min >= y_end || budget < 0) break;
                y_end = yc_min;
            }
            if (budget < 0) complete = false;

            // Filled spans of this slab, merged with the trapezoids still open
            // from the slab above when they are bounded by the same edges.
            next_open_.clear();
            size_t hint = 0;
            int w = 0, left = -1;
            for (int idx : active_) {
                bool was = inside(w);
                w += edges_[size_t(idx)].dir;
                bool now = inside(w);
                if (!was && now) {
                    left = idx;
                } else if (was && !now && left >= 0) {
                    Open span{left, idx, y};
                    bool matched = false;
                    for (size_t probe = 0; probe < open_.size(); ++probe) {
                        size_t j = (hint + probe) % open_.size();
                        if (open_[j].left == left && open_[j].right == idx) {
                            span.y = open_[j].y;
                            open_[j].left = -1;  // consumed
                            hint = j + 1;
                            matched = true;
                            break;
                        }
                    }
                    (void)matched;
                    next_open_.push_back(span);
                    left = -1;
                }
            }
            for (const Open& o : open_)
                if (o.left >= 0) emit(o, y, out);
            open_.swap(next_open_);
            y = y_end;
        }
    }
    for (const Open& o : open_) emit(o, y, out);
    open_.clear();
    return complete;
}

// ---------------------------------------------------------------------------
// Anti-aliased meshes

u32 AAMesh::vert(Vec2 p, float a, float b, float c, float d) {
    verts.push_back({p, {a, b, c, d}});
    return u32(verts.size() - 1);
}

void AAMesh::tri(u32 i0, u32 i1, u32 i2) {
    indices.push_back(i0);
    indices.push_back(i1);
    indices.push_back(i2);
}

void AAMesh::add_trapezoids(std::span<const Trapezoid> traps) {
    const float F = kFar;
    for (const Trapezoid& t : traps) {
        u32 a = vert({t.x0l, t.y0}, F, F, F, F);
        u32 b = vert({t.x0r, t.y0}, F, F, F, F);
        u32 c = vert({t.x1r, t.y1}, F, F, F, F);
        u32 d = vert({t.x1l, t.y1}, F, F, F, F);
        tri(a, b, c);
        tri(a, c, d);
    }
}

void AAMesh::add_fill_fringe(std::span<const Vec2> pts, std::span<const Contour> contours,
                             FillRule rule, float width) {
    const float F = kFar;
    auto filled = [&](Vec2 p) {
        int w = winding_number(pts, contours, p);
        return rule == FillRule::nonzero ? w != 0 : (w & 1) != 0;
    };
    for (const Contour& c : contours) {
        const u32 n = c.count;
        if (n < 3) continue;
        const Vec2* P = pts.data() + c.first;
        double area = 0;
        for (u32 i = 0; i < n; ++i) {
            Vec2 a = P[i], b = P[(i + 1) % n];
            area += double(a.x) * b.y - double(b.x) * a.y;
        }
        if (std::abs(area) < 1e-6) continue;
        // Outward normal by orientation: for positive area (clockwise on a
        // y-down screen) the interior lies at (-dy, dx).
        float sgn = area > 0 ? 1.0f : -1.0f;
        auto outward = [&](Vec2 d) { return Vec2{d.y, -d.x} * sgn; };

        // Check against the fill rule on the longest edges: holes drawn with
        // the same orientation (even-odd) have their outside on the other side.
        u32 best[3] = {0, 0, 0};
        float best_len[3] = {-1, -1, -1};
        for (u32 i = 0; i < n; ++i) {
            float l = length(P[(i + 1) % n] - P[i]);
            for (int s = 0; s < 3; ++s) {
                if (l > best_len[s]) {
                    for (int t = 2; t > s; --t) {
                        best_len[t] = best_len[t - 1];
                        best[t] = best[t - 1];
                    }
                    best_len[s] = l;
                    best[s] = i;
                    break;
                }
            }
        }
        for (int s = 0; s < 3; ++s) {
            if (best_len[s] <= 0) break;
            Vec2 a = P[best[s]], b = P[(best[s] + 1) % n];
            Vec2 nrm = normalize(outward(b - a));
            Vec2 mid = (a + b) * 0.5f;
            float delta = std::clamp(best_len[s] * 0.01f, 0.01f, 0.1f);
            bool in_side = filled(mid - nrm * delta);
            bool out_side = filled(mid + nrm * delta);
            if (in_side == out_side) continue;  // not a boundary here; try another edge
            if (out_side) sgn = -sgn;
            break;
        }

        for (u32 i = 0; i < n; ++i) {
            Vec2 a = P[i], b = P[(i + 1) % n];
            Vec2 d = b - a;
            float len = length(d);
            if (len < 1e-6f) continue;
            d = d / len;
            Vec2 nrm = outward(d);
            u32 v0 = vert(a, 0, F, F, F);
            u32 v1 = vert(b, 0, F, F, F);
            u32 v2 = vert(b + nrm * width, -width, F, F, F);
            u32 v3 = vert(a + nrm * width, -width, F, F, F);
            tri(v0, v1, v2);
            tri(v0, v2, v3);
            // Convex corner at b: fill the gap between the two fringes.
            Vec2 c2 = P[(i + 2) % n];
            Vec2 d1 = c2 - b;
            float l1 = length(d1);
            if (l1 < 1e-6f) continue;
            d1 = d1 / l1;
            if (dot(d1, nrm) < -1e-4f) {
                Vec2 n1 = outward(d1);
                u32 w0 = vert(b, 0, F, F, F);
                u32 w1 = vert(b + nrm * width, -width, F, F, F);
                u32 w2 = vert(b + n1 * width, -width, F, F, F);
                tri(w0, w1, w2);
            }
        }
    }
}

void AAMesh::fan(Vec2 center, float cdist, float ddist, Vec2 from, float angle, float hw,
                 float e) {
    float step_max = e > 0.3f ? 2.0f * std::acos(std::clamp(1.0f - 0.25f / e, -1.0f, 1.0f)) : kPi * 0.5f;
    int n = std::clamp(int(std::ceil(std::abs(angle) / std::max(step_max, 0.05f))), 1, 64);
    float step = angle / float(n);
    u32 ci = vert(center, hw, hw, cdist, ddist);
    float cs = std::cos(step), sn = std::sin(step);
    Vec2 dir = from;
    u32 prev = vert(center + dir * e, hw - e, hw + e, cdist, ddist);
    for (int i = 0; i < n; ++i) {
        dir = {dir.x * cs - dir.y * sn, dir.x * sn + dir.y * cs};
        u32 cur = vert(center + dir * e, hw - e, hw + e, cdist, ddist);
        tri(ci, prev, cur);
        prev = cur;
    }
}

void AAMesh::add_stroke(std::span<const Vec2> pts, const Contour& contour, float hw,
                        LineJoin join, LineCap cap, float miter_limit) {
    const float F = kFar;
    const u32 n = contour.count;
    if (n == 0 || !(hw > 0) || size_t(contour.first) + n > pts.size()) return;
    const Vec2* P = pts.data() + contour.first;
    const float e = hw + 1.0f;  // geometry extent: half width + AA margin
    const bool closed = contour.closed && n >= 3;

    if (n == 1 || (n == 2 && length(P[1] - P[0]) < 1e-6f)) {
        // A dot: only round and square caps produce output.
        Vec2 p = P[0];
        if (cap == LineCap::round) {
            fan(p, F, F, {1, 0}, 2 * kPi, hw, e);
        } else if (cap == LineCap::square) {
            float m = hw + 1.0f;
            float lo = hw - m, hi = hw + m;  // c/d at -m / +m with the square extension
            u32 a = vert({p.x - m, p.y - m}, hw - e, hw + e, lo, hi);
            u32 b = vert({p.x + m, p.y - m}, hw - e, hw + e, hi, lo);
            u32 c = vert({p.x + m, p.y + m}, hw + e, hw - e, hi, lo);
            u32 d = vert({p.x - m, p.y + m}, hw + e, hw - e, lo, hi);
            tri(a, b, c);
            tri(a, c, d);
        }
        return;
    }

    const u32 segs = closed ? n : n - 1;
    float total = 0;
    for (u32 i = 0; i < segs; ++i) total += length(P[(i + 1) % n] - P[i]);
    const bool use_cd = !closed && cap != LineCap::round;
    const float shift = cap == LineCap::square ? hw : 0.0f;
    auto cdist = [&](float s) { return use_cd ? s + shift : F; };
    auto ddist = [&](float s) { return use_cd ? total - s + shift : F; };

    // Segment bodies.
    float s = 0;
    for (u32 i = 0; i < segs; ++i) {
        Vec2 a = P[i], b = P[(i + 1) % n];
        Vec2 d = b - a;
        float len = length(d);
        if (len < 1e-6f) continue;
        d = d / len;
        Vec2 nrm{-d.y, d.x};
        float s1 = s + len;
        u32 v0 = vert(a + nrm * e, hw - e, hw + e, cdist(s), ddist(s));
        u32 v1 = vert(b + nrm * e, hw - e, hw + e, cdist(s1), ddist(s1));
        u32 v2 = vert(b - nrm * e, hw + e, hw - e, cdist(s1), ddist(s1));
        u32 v3 = vert(a - nrm * e, hw + e, hw - e, cdist(s), ddist(s));
        tri(v0, v1, v2);
        tri(v0, v2, v3);
        s = s1;
    }

    // Joins on the outer side of each turn (the inner side is covered by the
    // overlapping segment bodies).
    float sp = 0;  // arc length at vertex i (open polylines)
    for (u32 i = closed ? 0u : 1u; i < (closed ? n : n - 1); ++i) {
        Vec2 p = P[i];
        Vec2 prev = P[(i + n - 1) % n];
        Vec2 nextp = P[(i + 1) % n];
        if (!closed) sp += length(p - prev);
        Vec2 d0 = nextp - p, dm = p - prev;
        float l0 = length(dm), l1 = length(d0);
        if (l0 < 1e-6f || l1 < 1e-6f) continue;
        Vec2 din = dm / l0, dout = d0 / l1;
        float cr = cross(din, dout), dt = dot(din, dout);
        if (dt > 0.99999f && std::abs(cr) < 1e-4f) continue;
        float side = cr > 0 ? -1.0f : 1.0f;
        Vec2 n0 = Vec2{-din.y, din.x} * side;
        Vec2 n1 = Vec2{-dout.y, dout.x} * side;
        float cv = cdist(sp), dv = ddist(sp);
        if (join == LineJoin::round) {
            float ang = std::atan2(cross(n0, n1), dot(n0, n1));
            fan(p, cv, dv, n0, ang, hw, e);
            continue;
        }
        u32 c = vert(p, hw, hw, cv, dv);
        u32 a = vert(p + n0 * e, hw - e, hw + e, cv, dv);
        u32 b = vert(p + n1 * e, hw - e, hw + e, cv, dv);
        Vec2 bis = n0 + n1;
        float bl = length(bis);
        bool miter = join == LineJoin::miter && bl > 1e-4f;
        if (miter) {
            bis = bis / bl;
            float cos_half = dot(bis, n0);
            miter = cos_half > 1e-4f && 1.0f / cos_half <= miter_limit;
            if (miter) {
                u32 tip = vert(p + bis * (e / cos_half), hw - e, hw + e, cv, dv);
                tri(c, a, tip);
                tri(c, tip, b);
            }
        }
        if (!miter) tri(c, a, b);
    }

    if (closed) return;

    // Caps.
    auto cap_at = [&](Vec2 p, Vec2 dir_out, float s_at, bool at_start) {
        Vec2 nrm{-dir_out.y, dir_out.x};
        if (cap == LineCap::round) {
            // Half disc on the outside: from +normal through dir_out to -normal.
            fan(p, F, F, nrm, -kPi, hw, e);
            return;
        }
        float ext = (cap == LineCap::square ? hw : 0.0f) + 1.0f;
        Vec2 q = p + dir_out * ext;
        float sq = at_start ? s_at - ext : s_at + ext;
        u32 v0 = vert(p + nrm * e, hw - e, hw + e, cdist(s_at), ddist(s_at));
        u32 v1 = vert(q + nrm * e, hw - e, hw + e, cdist(sq), ddist(sq));
        u32 v2 = vert(q - nrm * e, hw + e, hw - e, cdist(sq), ddist(sq));
        u32 v3 = vert(p - nrm * e, hw + e, hw - e, cdist(s_at), ddist(s_at));
        tri(v0, v1, v2);
        tri(v0, v2, v3);
    };
    // First/last non-degenerate directions.
    Vec2 dstart{1, 0}, dend{1, 0};
    for (u32 i = 0; i + 1 < n; ++i) {
        Vec2 d = P[i + 1] - P[i];
        if (length(d) > 1e-6f) {
            dstart = normalize(d);
            break;
        }
    }
    for (u32 i = n - 1; i > 0; --i) {
        Vec2 d = P[i] - P[i - 1];
        if (length(d) > 1e-6f) {
            dend = normalize(d);
            break;
        }
    }
    cap_at(P[0], -dstart, 0.0f, true);
    cap_at(P[n - 1], dend, total, false);
}

}  // namespace mn::gfx
