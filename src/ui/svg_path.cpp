#include "ui/svg_path.hpp"

#include <cmath>
#include <cstdlib>
#include <string>

namespace mn::ui {

namespace {

constexpr float kPi = 3.14159265358979f;

struct Lexer {
    std::string_view s;
    size_t i = 0;
    void skip() {
        while (i < s.size() && (s[i] == ' ' || s[i] == ',' || s[i] == '\n' || s[i] == '\t' || s[i] == '\r')) ++i;
    }
    bool at_number() {
        skip();
        if (i >= s.size()) return false;
        char c = s[i];
        return (c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.';
    }
    bool number(float& out) {
        skip();
        size_t start = i;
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
        if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
            ++i;
            if (i < s.size() && (s[i] == '-' || s[i] == '+')) ++i;
            while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
        }
        if (!digits) {
            i = start;
            return false;
        }
        out = std::strtof(std::string(s.substr(start, i - start)).c_str(), nullptr);
        return true;
    }
    // Arc flags may be written without separators ("a1 1 0 01 5 5").
    bool flag(bool& out) {
        skip();
        if (i < s.size() && (s[i] == '0' || s[i] == '1')) {
            out = s[i] == '1';
            ++i;
            return true;
        }
        return false;
    }
};

void arc_to_cubics(Vec2 p0, float rx, float ry, float phi_deg, bool large, bool sweep, Vec2 p1, PathData& out) {
    if (p0 == p1) return;
    rx = std::fabs(rx);
    ry = std::fabs(ry);
    if (rx == 0 || ry == 0) {
        out.push_back({PathCmd::line, {p1, {}, {}}});
        return;
    }
    float phi = phi_deg * kPi / 180.f;
    float cphi = std::cos(phi), sphi = std::sin(phi);
    float dx = (p0.x - p1.x) * 0.5f, dy = (p0.y - p1.y) * 0.5f;
    float x1p = cphi * dx + sphi * dy;
    float y1p = -sphi * dx + cphi * dy;
    float lambda = (x1p * x1p) / (rx * rx) + (y1p * y1p) / (ry * ry);
    if (lambda > 1) {
        float sl = std::sqrt(lambda);
        rx *= sl;
        ry *= sl;
    }
    float num = rx * rx * ry * ry - rx * rx * y1p * y1p - ry * ry * x1p * x1p;
    float den = rx * rx * y1p * y1p + ry * ry * x1p * x1p;
    float coef = den == 0 ? 0 : std::sqrt(std::max(0.f, num / den));
    if (large == sweep) coef = -coef;
    float cxp = coef * (rx * y1p / ry);
    float cyp = coef * -(ry * x1p / rx);
    float cx = cphi * cxp - sphi * cyp + (p0.x + p1.x) * 0.5f;
    float cy = sphi * cxp + cphi * cyp + (p0.y + p1.y) * 0.5f;
    auto angle = [](float ux, float uy, float vx, float vy) {
        float a = std::atan2(ux * vy - uy * vx, ux * vx + uy * vy);
        return a;
    };
    float t1 = angle(1, 0, (x1p - cxp) / rx, (y1p - cyp) / ry);
    float dt = angle((x1p - cxp) / rx, (y1p - cyp) / ry, (-x1p - cxp) / rx, (-y1p - cyp) / ry);
    if (!sweep && dt > 0) dt -= 2 * kPi;
    else if (sweep && dt < 0) dt += 2 * kPi;
    int segs = static_cast<int>(std::ceil(std::fabs(dt) / (kPi / 2) - 1e-4f));
    segs = std::max(segs, 1);
    float step = dt / static_cast<float>(segs);
    float k = 4.f / 3.f * std::tan(step / 4);
    // Maps a point on the unit circle (before scaling/rotation) to user space.
    auto pt = [&](float ex, float ey) {
        float x = rx * ex, y = ry * ey;
        return Vec2{cx + cphi * x - sphi * y, cy + sphi * x + cphi * y};
    };
    float t = t1;
    for (int n = 0; n < segs; ++n) {
        float c1 = std::cos(t), s1 = std::sin(t);
        float c2 = std::cos(t + step), s2 = std::sin(t + step);
        Vec2 q1 = pt(c1 - k * s1, s1 + k * c1);
        Vec2 q2 = pt(c2 + k * s2, s2 - k * c2);
        Vec2 q3 = (n == segs - 1) ? p1 : pt(c2, s2);
        out.push_back({PathCmd::cubic, {q1, q2, q3}});
        t += step;
    }
}

}  // namespace

bool parse_svg_path(std::string_view d, PathData& out) {
    Lexer lx{d};
    Vec2 cur{}, start{}, last_ctrl{};
    char prev = 0;
    char cmd = 0;
    while (true) {
        lx.skip();
        if (lx.i >= d.size()) return true;
        char c = d[lx.i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) {
            cmd = c;
            ++lx.i;
        } else if (!cmd || !lx.at_number()) {
            return false;
        }
        bool rel = cmd >= 'a';
        char up = static_cast<char>(rel ? cmd - 32 : cmd);
        Vec2 base = rel ? cur : Vec2{};
        auto pt = [&](Vec2& p) {
            float x, y;
            if (!lx.number(x) || !lx.number(y)) return false;
            p = {base.x + x, base.y + y};
            return true;
        };
        switch (up) {
            case 'M': {
                Vec2 p;
                if (!pt(p)) return false;
                out.push_back({PathCmd::move, {p, {}, {}}});
                cur = start = p;
                cmd = rel ? 'l' : 'L';  // subsequent pairs are implicit lines
                break;
            }
            case 'L': {
                Vec2 p;
                if (!pt(p)) return false;
                out.push_back({PathCmd::line, {p, {}, {}}});
                cur = p;
                break;
            }
            case 'H': {
                float x;
                if (!lx.number(x)) return false;
                cur = {rel ? cur.x + x : x, cur.y};
                out.push_back({PathCmd::line, {cur, {}, {}}});
                break;
            }
            case 'V': {
                float y;
                if (!lx.number(y)) return false;
                cur = {cur.x, rel ? cur.y + y : y};
                out.push_back({PathCmd::line, {cur, {}, {}}});
                break;
            }
            case 'C': {
                Vec2 a, b, e;
                if (!pt(a) || !pt(b) || !pt(e)) return false;
                out.push_back({PathCmd::cubic, {a, b, e}});
                last_ctrl = b;
                cur = e;
                break;
            }
            case 'S': {
                Vec2 b, e;
                if (!pt(b) || !pt(e)) return false;
                Vec2 a = (prev == 'C' || prev == 'S') ? cur * 2 - last_ctrl : cur;
                out.push_back({PathCmd::cubic, {a, b, e}});
                last_ctrl = b;
                cur = e;
                break;
            }
            case 'Q': {
                Vec2 a, e;
                if (!pt(a) || !pt(e)) return false;
                out.push_back({PathCmd::quad, {a, e, {}}});
                last_ctrl = a;
                cur = e;
                break;
            }
            case 'T': {
                Vec2 e;
                if (!pt(e)) return false;
                Vec2 a = (prev == 'Q' || prev == 'T') ? cur * 2 - last_ctrl : cur;
                out.push_back({PathCmd::quad, {a, e, {}}});
                last_ctrl = a;
                cur = e;
                break;
            }
            case 'A': {
                float rx, ry, rot;
                bool large, sweep;
                Vec2 e;
                if (!lx.number(rx) || !lx.number(ry) || !lx.number(rot) || !lx.flag(large) || !lx.flag(sweep) || !pt(e))
                    return false;
                arc_to_cubics(cur, rx, ry, rot, large, sweep, e, out);
                cur = e;
                break;
            }
            case 'Z': {
                out.push_back({PathCmd::close, {}});
                cur = start;
                break;
            }
            default:
                return false;
        }
        prev = up;
        if (up == 'Z') {
            // Z takes no arguments; a following number would be an error.
            cmd = 0;
        }
    }
}

}  // namespace mn::ui
