#include "font/path.hpp"

#include <algorithm>
#include <cmath>

namespace mn::font {

namespace {
constexpr float kPi = 3.14159265358979323846f;
}

Transform Transform::rotate(float radians) {
    float c = std::cos(radians), s = std::sin(radians);
    return {c, s, -s, c, 0.f, 0.f};
}

Transform Transform::then(const Transform& n) const {
    Transform r;
    r.xx = n.xx * xx + n.xy * yx;
    r.yx = n.yx * xx + n.yy * yx;
    r.xy = n.xx * xy + n.xy * yy;
    r.yy = n.yx * xy + n.yy * yy;
    r.dx = n.xx * dx + n.xy * dy + n.dx;
    r.dy = n.yx * dx + n.yy * dy + n.dy;
    return r;
}

void Path::ensure_open() {
    if (!open_) {
        verbs_.push_back(PathVerb::move);
        points_.push_back(cur_);
        start_ = cur_;
        open_ = true;
    }
}

void Path::move_to(float x, float y) {
    if (open_) close();
    cur_ = start_ = {x, y};
    verbs_.push_back(PathVerb::move);
    points_.push_back(cur_);
    open_ = true;
}

void Path::line_to(float x, float y) {
    ensure_open();
    cur_ = {x, y};
    verbs_.push_back(PathVerb::line);
    points_.push_back(cur_);
}

void Path::quad_to(float cx, float cy, float x, float y) {
    ensure_open();
    verbs_.push_back(PathVerb::quad);
    points_.push_back({cx, cy});
    cur_ = {x, y};
    points_.push_back(cur_);
}

void Path::cubic_to(float c1x, float c1y, float c2x, float c2y, float x, float y) {
    ensure_open();
    verbs_.push_back(PathVerb::cubic);
    points_.push_back({c1x, c1y});
    points_.push_back({c2x, c2y});
    cur_ = {x, y};
    points_.push_back(cur_);
}

void Path::close() {
    if (!open_) return;
    verbs_.push_back(PathVerb::close);
    cur_ = start_;
    open_ = false;
}

void Path::clear() {
    verbs_.clear();
    points_.clear();
    cur_ = start_ = {};
    open_ = false;
}

PathBounds Path::control_bounds() const {
    PathBounds b;
    for (const Point& p : points_) {
        if (b.empty) {
            b = {p.x, p.y, p.x, p.y, false};
        } else {
            b.x0 = std::min(b.x0, p.x);
            b.y0 = std::min(b.y0, p.y);
            b.x1 = std::max(b.x1, p.x);
            b.y1 = std::max(b.y1, p.y);
        }
    }
    return b;
}

void Path::transform(const Transform& t) {
    for (Point& p : points_) p = t.apply(p);
    cur_ = t.apply(cur_);
    start_ = t.apply(start_);
}

void Path::append(const Path& other, const Transform& t) {
    if (open_) close();
    size_t pi = 0;
    for (PathVerb v : other.verbs_) {
        switch (v) {
            case PathVerb::move: {
                Point p = t.apply(other.points_[pi++]);
                move_to(p.x, p.y);
                break;
            }
            case PathVerb::line: {
                Point p = t.apply(other.points_[pi++]);
                line_to(p.x, p.y);
                break;
            }
            case PathVerb::quad: {
                Point c = t.apply(other.points_[pi]);
                Point p = t.apply(other.points_[pi + 1]);
                pi += 2;
                quad_to(c.x, c.y, p.x, p.y);
                break;
            }
            case PathVerb::cubic: {
                Point c1 = t.apply(other.points_[pi]);
                Point c2 = t.apply(other.points_[pi + 1]);
                Point p = t.apply(other.points_[pi + 2]);
                pi += 3;
                cubic_to(c1.x, c1.y, c2.x, c2.y, p.x, p.y);
                break;
            }
            case PathVerb::close:
                close();
                break;
        }
    }
    if (open_) close();
}

void Path::add_rect(float x, float y, float w, float h) {
    move_to(x, y);
    line_to(x + w, y);
    line_to(x + w, y + h);
    line_to(x, y + h);
    close();
}

void Path::add_rounded_rect(float x, float y, float w, float h, float r) {
    r = std::max(0.f, std::min(r, std::min(w, h) * 0.5f));
    if (r <= 0.f) {
        add_rect(x, y, w, h);
        return;
    }
    constexpr float k = 0.5522847498f;  // 4/3 * (sqrt(2) - 1)
    float c = r * (1.f - k);
    move_to(x + r, y);
    line_to(x + w - r, y);
    cubic_to(x + w - c, y, x + w, y + c, x + w, y + r);
    line_to(x + w, y + h - r);
    cubic_to(x + w, y + h - c, x + w - c, y + h, x + w - r, y + h);
    line_to(x + r, y + h);
    cubic_to(x + c, y + h, x, y + h - c, x, y + h - r);
    line_to(x, y + r);
    cubic_to(x, y + c, x + c, y, x + r, y);
    close();
}

void Path::add_ellipse(float cx, float cy, float rx, float ry) {
    constexpr float k = 0.5522847498f;
    float ox = rx * k, oy = ry * k;
    move_to(cx + rx, cy);
    cubic_to(cx + rx, cy + oy, cx + ox, cy + ry, cx, cy + ry);
    cubic_to(cx - ox, cy + ry, cx - rx, cy + oy, cx - rx, cy);
    cubic_to(cx - rx, cy - oy, cx - ox, cy - ry, cx, cy - ry);
    cubic_to(cx + ox, cy - ry, cx + rx, cy - oy, cx + rx, cy);
    close();
}

void Path::arc_to(float rx, float ry, float rotation_deg, bool large_arc, bool sweep, float x, float y) {
    // SVG 1.1 appendix F.6: endpoint to center parameterization.
    Point p0 = cur_;
    if (!open_) ensure_open();
    if (p0.x == x && p0.y == y) return;
    rx = std::fabs(rx);
    ry = std::fabs(ry);
    if (rx < 1e-6f || ry < 1e-6f) {
        line_to(x, y);
        return;
    }
    float phi = rotation_deg * kPi / 180.f;
    float cphi = std::cos(phi), sphi = std::sin(phi);
    float hx = (p0.x - x) * 0.5f, hy = (p0.y - y) * 0.5f;
    float x1p = cphi * hx + sphi * hy;
    float y1p = -sphi * hx + cphi * hy;
    float lambda = (x1p * x1p) / (rx * rx) + (y1p * y1p) / (ry * ry);
    if (lambda > 1.f) {
        float s = std::sqrt(lambda);
        rx *= s;
        ry *= s;
    }
    float num = rx * rx * ry * ry - rx * rx * y1p * y1p - ry * ry * x1p * x1p;
    float den = rx * rx * y1p * y1p + ry * ry * x1p * x1p;
    float coef = den > 0.f ? std::sqrt(std::max(0.f, num / den)) : 0.f;
    if (large_arc == sweep) coef = -coef;
    float cxp = coef * (rx * y1p / ry);
    float cyp = coef * -(ry * x1p / rx);
    float cx = cphi * cxp - sphi * cyp + (p0.x + x) * 0.5f;
    float cy = sphi * cxp + cphi * cyp + (p0.y + y) * 0.5f;
    auto angle = [](float ux, float uy, float vx, float vy) {
        return std::atan2(ux * vy - uy * vx, ux * vx + uy * vy);
    };
    float ux = (x1p - cxp) / rx, uy = (y1p - cyp) / ry;
    float vx = (-x1p - cxp) / rx, vy = (-y1p - cyp) / ry;
    float theta = angle(1.f, 0.f, ux, uy);
    float delta = angle(ux, uy, vx, vy);
    if (!sweep && delta > 0.f) delta -= 2.f * kPi;
    if (sweep && delta < 0.f) delta += 2.f * kPi;
    int segs = std::max(1, static_cast<int>(std::ceil(std::fabs(delta) / (kPi * 0.5f) - 1e-4f)));
    segs = std::min(segs, 8);
    float step = delta / static_cast<float>(segs);
    float k = 4.f / 3.f * std::tan(step * 0.25f);
    auto on_ellipse = [&](float t) {
        float ct = std::cos(t), st = std::sin(t);
        return Point{cx + rx * ct * cphi - ry * st * sphi, cy + rx * ct * sphi + ry * st * cphi};
    };
    auto deriv = [&](float t) {
        float ct = std::cos(t), st = std::sin(t);
        return Point{-rx * st * cphi - ry * ct * sphi, -rx * st * sphi + ry * ct * cphi};
    };
    float t = theta;
    for (int i = 0; i < segs; ++i) {
        float t2 = t + step;
        Point a = on_ellipse(t), b = on_ellipse(t2);
        Point da = deriv(t), db = deriv(t2);
        if (i == segs - 1) b = {x, y};
        cubic_to(a.x + k * da.x, a.y + k * da.y, b.x - k * db.x, b.y - k * db.y, b.x, b.y);
        t = t2;
    }
}

// --- SVG path data -----------------------------------------------------------

namespace {

class SvgLexer {
public:
    explicit SvgLexer(std::string_view s) : s_(s) {}

    void skip_ws_comma() {
        while (i_ < s_.size() && (s_[i_] == ' ' || s_[i_] == '\t' || s_[i_] == '\n' ||
                                  s_[i_] == '\r' || s_[i_] == '\f' || s_[i_] == ','))
            ++i_;
    }
    bool at_end() {
        skip_ws_comma();
        return i_ >= s_.size();
    }
    bool peek_command(char& c) {
        skip_ws_comma();
        if (i_ >= s_.size()) return false;
        char ch = s_[i_];
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')) {
            if (ch == 'e' || ch == 'E') return false;
            c = ch;
            return true;
        }
        return false;
    }
    void advance() { ++i_; }
    bool number(float& out) {
        skip_ws_comma();
        size_t start = i_;
        if (i_ < s_.size() && (s_[i_] == '+' || s_[i_] == '-')) ++i_;
        bool digits = false;
        while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9') {
            ++i_;
            digits = true;
        }
        if (i_ < s_.size() && s_[i_] == '.') {
            ++i_;
            while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9') {
                ++i_;
                digits = true;
            }
        }
        if (!digits) {
            i_ = start;
            return false;
        }
        if (i_ < s_.size() && (s_[i_] == 'e' || s_[i_] == 'E')) {
            size_t save = i_;
            ++i_;
            if (i_ < s_.size() && (s_[i_] == '+' || s_[i_] == '-')) ++i_;
            bool exp_digits = false;
            while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9') {
                ++i_;
                exp_digits = true;
            }
            if (!exp_digits) i_ = save;
        }
        // Manual conversion: locale-independent and bounded.
        std::string_view tok = s_.substr(start, i_ - start);
        double sign = 1.0, mant = 0.0, scale = 1.0;
        size_t k = 0;
        if (k < tok.size() && (tok[k] == '+' || tok[k] == '-')) sign = tok[k++] == '-' ? -1.0 : 1.0;
        while (k < tok.size() && tok[k] >= '0' && tok[k] <= '9') mant = mant * 10.0 + (tok[k++] - '0');
        if (k < tok.size() && tok[k] == '.') {
            ++k;
            while (k < tok.size() && tok[k] >= '0' && tok[k] <= '9') {
                scale *= 0.1;
                mant += (tok[k++] - '0') * scale;
            }
        }
        int exp = 0;
        if (k < tok.size() && (tok[k] == 'e' || tok[k] == 'E')) {
            ++k;
            int es = 1;
            if (k < tok.size() && (tok[k] == '+' || tok[k] == '-')) es = tok[k++] == '-' ? -1 : 1;
            while (k < tok.size() && tok[k] >= '0' && tok[k] <= '9') {
                exp = std::min(exp * 10 + (tok[k++] - '0'), 400);
            }
            exp *= es;
        }
        double v = sign * mant * std::pow(10.0, exp);
        if (!std::isfinite(v) || std::fabs(v) > 1e9) return false;
        out = static_cast<float>(v);
        return true;
    }
    bool flag(bool& out) {
        skip_ws_comma();
        if (i_ < s_.size() && (s_[i_] == '0' || s_[i_] == '1')) {
            out = s_[i_++] == '1';
            return true;
        }
        return false;
    }

private:
    std::string_view s_;
    size_t i_ = 0;
};

}  // namespace

bool parse_svg_path(std::string_view d, Path& out) {
    SvgLexer lx(d);
    char cmd = 0;
    Point cur{}, start{}, last_ctrl{};
    char prev_cmd = 0;
    while (!lx.at_end()) {
        char c;
        if (lx.peek_command(c)) {
            lx.advance();
            cmd = c;
        } else if (cmd == 0) {
            return false;
        }
        bool rel = cmd >= 'a' && cmd <= 'z';
        char up = static_cast<char>(rel ? cmd - 32 : cmd);
        float ox = rel ? cur.x : 0.f, oy = rel ? cur.y : 0.f;
        switch (up) {
            case 'M': {
                float x, y;
                if (!lx.number(x) || !lx.number(y)) return false;
                cur = start = {ox + x, oy + y};
                out.move_to(cur.x, cur.y);
                cmd = rel ? 'l' : 'L';  // subsequent pairs are implicit line-tos
                break;
            }
            case 'L': {
                float x, y;
                if (!lx.number(x) || !lx.number(y)) return false;
                cur = {ox + x, oy + y};
                out.line_to(cur.x, cur.y);
                break;
            }
            case 'H': {
                float x;
                if (!lx.number(x)) return false;
                cur.x = ox + x;
                out.line_to(cur.x, cur.y);
                break;
            }
            case 'V': {
                float y;
                if (!lx.number(y)) return false;
                cur.y = oy + y;
                out.line_to(cur.x, cur.y);
                break;
            }
            case 'C': {
                float x1, y1, x2, y2, x, y;
                if (!lx.number(x1) || !lx.number(y1) || !lx.number(x2) || !lx.number(y2) ||
                    !lx.number(x) || !lx.number(y))
                    return false;
                out.cubic_to(ox + x1, oy + y1, ox + x2, oy + y2, ox + x, oy + y);
                last_ctrl = {ox + x2, oy + y2};
                cur = {ox + x, oy + y};
                break;
            }
            case 'S': {
                float x2, y2, x, y;
                if (!lx.number(x2) || !lx.number(y2) || !lx.number(x) || !lx.number(y)) return false;
                Point c1 = cur;
                if (prev_cmd == 'C' || prev_cmd == 'S') c1 = {2 * cur.x - last_ctrl.x, 2 * cur.y - last_ctrl.y};
                out.cubic_to(c1.x, c1.y, ox + x2, oy + y2, ox + x, oy + y);
                last_ctrl = {ox + x2, oy + y2};
                cur = {ox + x, oy + y};
                break;
            }
            case 'Q': {
                float x1, y1, x, y;
                if (!lx.number(x1) || !lx.number(y1) || !lx.number(x) || !lx.number(y)) return false;
                out.quad_to(ox + x1, oy + y1, ox + x, oy + y);
                last_ctrl = {ox + x1, oy + y1};
                cur = {ox + x, oy + y};
                break;
            }
            case 'T': {
                float x, y;
                if (!lx.number(x) || !lx.number(y)) return false;
                Point c1 = cur;
                if (prev_cmd == 'Q' || prev_cmd == 'T') c1 = {2 * cur.x - last_ctrl.x, 2 * cur.y - last_ctrl.y};
                out.quad_to(c1.x, c1.y, ox + x, oy + y);
                last_ctrl = c1;
                cur = {ox + x, oy + y};
                break;
            }
            case 'A': {
                float rx, ry, rot, x, y;
                bool large, sweep;
                if (!lx.number(rx) || !lx.number(ry) || !lx.number(rot) || !lx.flag(large) ||
                    !lx.flag(sweep) || !lx.number(x) || !lx.number(y))
                    return false;
                out.arc_to(rx, ry, rot, large, sweep, ox + x, oy + y);
                cur = {ox + x, oy + y};
                break;
            }
            case 'Z': {
                out.close();
                cur = start;
                prev_cmd = 'Z';
                // Z takes no arguments; a following number is an error unless a command follows.
                char nc;
                if (!lx.at_end() && !lx.peek_command(nc)) return false;
                cmd = 0;
                continue;
            }
            default:
                return false;
        }
        prev_cmd = up;
    }
    return true;
}

}  // namespace mn::font
