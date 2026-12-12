#include "base/bencode.hpp"

#include <algorithm>
#include <charconv>

namespace mn {

namespace {
auto dict_lower(BValue::Dict& d, std::string_view key) {
    return std::lower_bound(d.begin(), d.end(), key,
                            [](const auto& kv, std::string_view k) { return std::string_view(kv.first) < k; });
}
auto dict_lower(const BValue::Dict& d, std::string_view key) {
    return std::lower_bound(d.begin(), d.end(), key,
                            [](const auto& kv, std::string_view k) { return std::string_view(kv.first) < k; });
}
}  // namespace

const BValue* BValue::find(std::string_view key) const {
    if (!is_dict()) return nullptr;
    const auto& d = as_dict();
    auto it = dict_lower(d, key);
    if (it != d.end() && it->first == key) return &it->second;
    return nullptr;
}

BValue* BValue::find(std::string_view key) {
    if (!is_dict()) return nullptr;
    auto& d = as_dict();
    auto it = dict_lower(d, key);
    if (it != d.end() && it->first == key) return &it->second;
    return nullptr;
}

std::optional<i64> BValue::get_int(std::string_view key) const {
    const BValue* v = find(key);
    if (v && v->is_int()) return v->as_int();
    return std::nullopt;
}
const std::string* BValue::get_string(std::string_view key) const {
    const BValue* v = find(key);
    return v && v->is_string() ? &v->as_string() : nullptr;
}
const BValue::List* BValue::get_list(std::string_view key) const {
    const BValue* v = find(key);
    return v && v->is_list() ? &v->as_list() : nullptr;
}
const BValue* BValue::get_dict(std::string_view key) const {
    const BValue* v = find(key);
    return v && v->is_dict() ? v : nullptr;
}

BValue& BValue::set(std::string_view key, BValue value) {
    if (is_none()) v_ = Dict{};
    auto& d = as_dict();
    auto it = dict_lower(d, key);
    if (it != d.end() && it->first == key) {
        it->second = std::move(value);
        return it->second;
    }
    return d.insert(it, {std::string(key), std::move(value)})->second;
}

BValue& BValue::operator[](std::string_view key) {
    if (BValue* v = find(key)) return *v;
    return set(key, BValue{});
}

void BValue::erase(std::string_view key) {
    if (!is_dict()) return;
    auto& d = as_dict();
    auto it = dict_lower(d, key);
    if (it != d.end() && it->first == key) d.erase(it);
}

BValue& BValue::push(BValue value) {
    if (is_none()) v_ = List{};
    auto& l = as_list();
    l.push_back(std::move(value));
    return l.back();
}

// ---------------------------------------------------------------------------
// Decoder
// ---------------------------------------------------------------------------
namespace {
struct Decoder {
    const u8* base;
    size_t size;
    size_t pos = 0;
    size_t items = 0;
    const BDecodeOptions& opts;
    std::string err;

    bool fail(const char* what) {
        if (err.empty()) err = std::string(what) + " at offset " + std::to_string(pos);
        return false;
    }

    bool parse_uint(u64& out, char terminator) {
        out = 0;  // defined on every path
        size_t start = pos;
        u64 v = 0;
        while (pos < size && base[pos] >= '0' && base[pos] <= '9') {
            u64 nv = v * 10 + (base[pos] - '0');
            if (nv / 10 != v) return fail("integer overflow");
            v = nv;
            ++pos;
        }
        if (pos == start) return fail("expected digit");
        if (pos >= size || base[pos] != static_cast<u8>(terminator)) return fail("unterminated number");
        if (base[start] == '0' && pos - start > 1) return fail("leading zero");
        ++pos;  // terminator
        out = v;
        return true;
    }

    bool value(BValue& out, int depth) {
        if (depth > opts.max_depth) return fail("nesting too deep");
        if (++items > opts.max_items) return fail("too many items");
        if (pos >= size) return fail("unexpected end");
        size_t begin = pos;
        u8 c = base[pos];
        if (c == 'i') {
            ++pos;
            bool neg = false;
            if (pos < size && base[pos] == '-') {
                neg = true;
                ++pos;
                if (pos < size && base[pos] == '0') return fail("negative zero");
            }
            u64 v;
            if (!parse_uint(v, 'e')) return false;
            if (v > static_cast<u64>(INT64_MAX) + (neg ? 1u : 0u)) return fail("integer overflow");
            out = BValue(neg ? static_cast<i64>(0 - v) : static_cast<i64>(v));
        } else if (c >= '0' && c <= '9') {
            u64 len;
            if (!parse_uint(len, ':')) return false;
            if (len > size - pos) return fail("string length exceeds input");
            out = BValue(std::string(reinterpret_cast<const char*>(base + pos), static_cast<size_t>(len)));
            pos += static_cast<size_t>(len);
        } else if (c == 'l') {
            ++pos;
            out = BValue::make_list();
            auto& l = out.as_list();
            while (true) {
                if (pos >= size) return fail("unterminated list");
                if (base[pos] == 'e') { ++pos; break; }
                l.emplace_back();
                if (!value(l.back(), depth + 1)) return false;
            }
        } else if (c == 'd') {
            ++pos;
            out = BValue::make_dict();
            auto& d = out.as_dict();
            bool sorted = true;
            while (true) {
                if (pos >= size) return fail("unterminated dict");
                if (base[pos] == 'e') { ++pos; break; }
                if (base[pos] < '0' || base[pos] > '9') return fail("dict key must be a string");
                u64 len;
                if (!parse_uint(len, ':')) return false;
                if (len > size - pos) return fail("key length exceeds input");
                std::string key(reinterpret_cast<const char*>(base + pos), static_cast<size_t>(len));
                pos += static_cast<size_t>(len);
                if (!d.empty() && !(d.back().first < key)) sorted = false;
                d.emplace_back(std::move(key), BValue{});
                if (!value(d.back().second, depth + 1)) return false;
            }
            if (!sorted) {
                std::stable_sort(d.begin(), d.end(), [](auto& a, auto& b) { return a.first < b.first; });
                // Drop duplicate keys, keeping the first occurrence.
                d.erase(std::unique(d.begin(), d.end(), [](auto& a, auto& b) { return a.first == b.first; }),
                        d.end());
            }
        } else {
            return fail("invalid type byte");
        }
        out.raw_begin = begin;
        out.raw_end = pos;
        return true;
    }
};
}  // namespace

bool bdecode(ByteSpan data, BValue& out, std::string* error, size_t* consumed, const BDecodeOptions& opts) {
    Decoder d{data.data(), data.size(), 0, 0, opts, {}};
    bool ok = d.value(out, 0);
    if (ok && !opts.allow_trailing && consumed == nullptr && d.pos != data.size()) {
        ok = d.fail("trailing data");
    }
    if (consumed) *consumed = d.pos;
    if (!ok && error) *error = d.err;
    return ok;
}

// ---------------------------------------------------------------------------
// Encoder
// ---------------------------------------------------------------------------
void bencode_append(std::string& out, const BValue& v) {
    switch (v.type()) {
        case BValue::Type::none:
            break;
        case BValue::Type::integer: {
            char buf[24];
            auto r = std::to_chars(buf, buf + sizeof(buf), v.as_int());
            out += 'i';
            out.append(buf, r.ptr);
            out += 'e';
            break;
        }
        case BValue::Type::string: {
            const auto& s = v.as_string();
            out += std::to_string(s.size());
            out += ':';
            out += s;
            break;
        }
        case BValue::Type::list:
            out += 'l';
            for (const auto& e : v.as_list()) bencode_append(out, e);
            out += 'e';
            break;
        case BValue::Type::dict:
            out += 'd';
            for (const auto& [k, e] : v.as_dict()) {
                if (e.is_none()) continue;
                out += std::to_string(k.size());
                out += ':';
                out += k;
                bencode_append(out, e);
            }
            out += 'e';
            break;
    }
}

std::string bencode(const BValue& v) {
    std::string out;
    bencode_append(out, v);
    return out;
}

}  // namespace mn
