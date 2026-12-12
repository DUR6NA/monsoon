#include <charconv>
#include "base/json.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "base/encoding.hpp"

namespace mn {

const Json* Json::find(std::string_view key) const {
    if (!is_object()) return nullptr;
    for (const auto& [k, v] : as_object())
        if (k == key) return &v;
    return nullptr;
}

Json& Json::set(std::string_view key, Json value) {
    if (is_null()) v_ = Object{};
    for (auto& [k, v] : as_object())
        if (k == key) {
            v = std::move(value);
            return v;
        }
    as_object().emplace_back(std::string(key), std::move(value));
    return as_object().back().second;
}

Json& Json::push(Json value) {
    if (is_null()) v_ = Array{};
    as_array().push_back(std::move(value));
    return as_array().back();
}

bool Json::get_bool(std::string_view key, bool def) const {
    const Json* j = find(key);
    return j && j->is_bool() ? j->as_bool() : def;
}
double Json::get_number(std::string_view key, double def) const {
    const Json* j = find(key);
    return j && j->is_number() ? j->as_number() : def;
}
i64 Json::get_int(std::string_view key, i64 def) const {
    const Json* j = find(key);
    return j && j->is_number() ? j->as_int() : def;
}
std::string Json::get_string(std::string_view key, std::string_view def) const {
    const Json* j = find(key);
    return j && j->is_string() ? j->as_string() : std::string(def);
}

namespace {
struct Parser {
    std::string_view s;
    size_t i = 0;
    std::string err;
    int depth = 0;

    bool fail(const char* m) {
        if (err.empty()) err = std::string(m) + " at offset " + std::to_string(i);
        return false;
    }
    void ws() {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) ++i;
    }
    bool lit(std::string_view w) {
        if (s.substr(i, w.size()) != w) return fail("invalid literal");
        i += w.size();
        return true;
    }
    static int hexv(char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    }
    bool hex4(u32& out) {
        out = 0;  // defined on every path
        if (i + 4 > s.size()) return fail("short \\u escape");
        for (int k = 0; k < 4; ++k) {
            int h = hexv(s[i + k]);
            if (h < 0) return fail("bad \\u escape");
            out = out << 4 | u32(h);
        }
        i += 4;
        return true;
    }
    bool str(std::string& out) {
        ++i;  // opening quote
        while (true) {
            if (i >= s.size()) return fail("unterminated string");
            char c = s[i++];
            if (c == '"') return true;
            if (static_cast<unsigned char>(c) < 0x20) return fail("control character in string");
            if (c != '\\') {
                out += c;
                continue;
            }
            if (i >= s.size()) return fail("bad escape");
            char e = s[i++];
            switch (e) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    u32 cp;
                    if (!hex4(cp)) return false;
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        u32 lo;
                        if (i + 2 > s.size() || s[i] != '\\' || s[i + 1] != 'u') return fail("lone surrogate");
                        i += 2;
                        if (!hex4(lo) || lo < 0xDC00 || lo > 0xDFFF) return fail("bad surrogate pair");
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                        return fail("lone surrogate");
                    }
                    utf8_append(out, static_cast<char32_t>(cp));
                    break;
                }
                default: return fail("bad escape");
            }
        }
    }
    bool num(double& out) {
        size_t start = i;
        if (i < s.size() && s[i] == '-') ++i;
        if (i >= s.size()) return fail("bad number");
        if (s[i] == '0') ++i;
        else if (s[i] >= '1' && s[i] <= '9') while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
        else return fail("bad number");
        if (i < s.size() && s[i] == '.') {
            ++i;
            if (i >= s.size() || s[i] < '0' || s[i] > '9') return fail("bad fraction");
            while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
        }
        if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
            ++i;
            if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
            if (i >= s.size() || s[i] < '0' || s[i] > '9') return fail("bad exponent");
            while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
        }
        std::string tmp(s.substr(start, i - start));
        out = std::strtod(tmp.c_str(), nullptr);
        return true;
    }
    bool value(Json& out) {
        if (++depth > 200) return fail("nesting too deep");
        ws();
        if (i >= s.size()) return fail("unexpected end");
        char c = s[i];
        bool ok = true;
        if (c == '{') {
            ++i;
            out = Json::object();
            ws();
            if (i < s.size() && s[i] == '}') {
                ++i;
            } else {
                while (true) {
                    ws();
                    if (i >= s.size() || s[i] != '"') { ok = fail("expected key"); break; }
                    std::string key;
                    if (!str(key)) { ok = false; break; }
                    ws();
                    if (i >= s.size() || s[i] != ':') { ok = fail("expected ':'"); break; }
                    ++i;
                    Json v;
                    if (!value(v)) { ok = false; break; }
                    out.set(key, std::move(v));
                    ws();
                    if (i < s.size() && s[i] == ',') { ++i; continue; }
                    if (i < s.size() && s[i] == '}') { ++i; break; }
                    ok = fail("expected ',' or '}'");
                    break;
                }
            }
        } else if (c == '[') {
            ++i;
            out = Json::array();
            ws();
            if (i < s.size() && s[i] == ']') {
                ++i;
            } else {
                while (true) {
                    Json v;
                    if (!value(v)) { ok = false; break; }
                    out.push(std::move(v));
                    ws();
                    if (i < s.size() && s[i] == ',') { ++i; continue; }
                    if (i < s.size() && s[i] == ']') { ++i; break; }
                    ok = fail("expected ',' or ']'");
                    break;
                }
            }
        } else if (c == '"') {
            std::string v;
            ok = str(v);
            out = Json(std::move(v));
        } else if (c == 't') {
            ok = lit("true");
            out = Json(true);
        } else if (c == 'f') {
            ok = lit("false");
            out = Json(false);
        } else if (c == 'n') {
            ok = lit("null");
            out = Json();
        } else {
            double d = 0;  // num() leaves it unset when it fails
            ok = num(d);
            out = Json(d);
        }
        --depth;
        return ok;
    }
};

void escape(std::string& out, const std::string& s) {
    out += '"';
    for (char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(static_cast<unsigned char>(c)));
                    out += buf;
                } else {
                    out += c;
                }
        }
    }
    out += '"';
}
}  // namespace

std::optional<Json> Json::parse(std::string_view text, std::string* error) {
    Parser p{text};
    // Skip a UTF-8 BOM if present.
    if (text.size() >= 3 && static_cast<u8>(text[0]) == 0xEF && static_cast<u8>(text[1]) == 0xBB &&
        static_cast<u8>(text[2]) == 0xBF)
        p.i = 3;
    Json out;
    if (!p.value(out)) {
        if (error) *error = p.err;
        return std::nullopt;
    }
    p.ws();
    if (p.i != text.size()) {
        if (error) *error = "trailing characters at offset " + std::to_string(p.i);
        return std::nullopt;
    }
    return out;
}

void Json::dump_to(std::string& out, int indent, int depth) const {
    auto nl = [&](int d) {
        if (indent < 0) return;
        out += '\n';
        out.append(static_cast<size_t>(indent * d), ' ');
    };
    switch (type()) {
        case Type::null: out += "null"; break;
        case Type::boolean: out += as_bool() ? "true" : "false"; break;
        case Type::number: {
            double d = as_number();
            char buf[40];
            if (!std::isfinite(d)) out += "null";
            else if (d == std::floor(d) && std::fabs(d) < 9e15) {
                std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(d));
                out += buf;
            } else {
                auto r = std::to_chars(buf, buf + sizeof(buf), d);  // shortest form that round-trips
                out.append(buf, r.ptr);
            }
            break;
        }
        case Type::string: escape(out, as_string()); break;
        case Type::array: {
            const auto& a = as_array();
            if (a.empty()) { out += "[]"; break; }
            out += '[';
            for (size_t k = 0; k < a.size(); ++k) {
                if (k) out += ',';
                nl(depth + 1);
                a[k].dump_to(out, indent, depth + 1);
            }
            nl(depth);
            out += ']';
            break;
        }
        case Type::object: {
            const auto& o = as_object();
            if (o.empty()) { out += "{}"; break; }
            out += '{';
            for (size_t k = 0; k < o.size(); ++k) {
                if (k) out += ',';
                nl(depth + 1);
                escape(out, o[k].first);
                out += indent < 0 ? ":" : ": ";
                o[k].second.dump_to(out, indent, depth + 1);
            }
            nl(depth);
            out += '}';
            break;
        }
    }
}

std::string Json::dump(int indent) const {
    std::string out;
    dump_to(out, indent, 0);
    if (indent >= 0) out += '\n';
    return out;
}

}  // namespace mn
