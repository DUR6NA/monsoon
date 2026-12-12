// Small JSON value type with a strict parser and a pretty printer. Used for
// human-editable files (settings, categories, RSS rules). Protocol data uses
// bencode instead.
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "base/types.hpp"

namespace mn {

class Json {
public:
    enum class Type : u8 { null, boolean, number, string, array, object };
    using Array = std::vector<Json>;
    using Object = std::vector<std::pair<std::string, Json>>;  // insertion order preserved

    Json() = default;
    Json(std::nullptr_t) {}                       // NOLINT
    Json(bool b) : v_(b) {}                       // NOLINT
    Json(int n) : v_(static_cast<double>(n)) {}   // NOLINT
    Json(i64 n) : v_(static_cast<double>(n)) {}   // NOLINT
    Json(u64 n) : v_(static_cast<double>(n)) {}   // NOLINT
    Json(u32 n) : v_(static_cast<double>(n)) {}   // NOLINT
    Json(double n) : v_(n) {}                     // NOLINT
    Json(std::string s) : v_(std::move(s)) {}     // NOLINT
    Json(std::string_view s) : v_(std::string(s)) {}  // NOLINT
    Json(const char* s) : v_(std::string(s)) {}   // NOLINT
    Json(Array a) : v_(std::move(a)) {}           // NOLINT

    static Json array() { return Json(Array{}); }
    static Json object() {
        Json j;
        j.v_ = Object{};
        return j;
    }

    Type type() const { return static_cast<Type>(v_.index()); }
    bool is_null() const { return type() == Type::null; }
    bool is_bool() const { return type() == Type::boolean; }
    bool is_number() const { return type() == Type::number; }
    bool is_string() const { return type() == Type::string; }
    bool is_array() const { return type() == Type::array; }
    bool is_object() const { return type() == Type::object; }

    bool as_bool() const { return std::get<bool>(v_); }
    double as_number() const { return std::get<double>(v_); }
    i64 as_int() const { return static_cast<i64>(std::get<double>(v_)); }
    const std::string& as_string() const { return std::get<std::string>(v_); }
    const Array& as_array() const { return std::get<Array>(v_); }
    Array& as_array() { return std::get<Array>(v_); }
    const Object& as_object() const { return std::get<Object>(v_); }
    Object& as_object() { return std::get<Object>(v_); }

    const Json* find(std::string_view key) const;
    Json& set(std::string_view key, Json value);  // object (none -> object)
    Json& push(Json value);                       // array (none -> array)

    // Lenient typed getters for config reading: fall back to `def` when the
    // key is missing or has the wrong type.
    bool get_bool(std::string_view key, bool def) const;
    double get_number(std::string_view key, double def) const;
    i64 get_int(std::string_view key, i64 def) const;
    std::string get_string(std::string_view key, std::string_view def) const;

    // Parses RFC 8259 JSON. Comments are not allowed.
    static std::optional<Json> parse(std::string_view text, std::string* error = nullptr);
    // indent < 0: compact; otherwise pretty-printed with `indent` spaces.
    std::string dump(int indent = 2) const;

private:
    void dump_to(std::string& out, int indent, int depth) const;
    std::variant<std::monostate, bool, double, std::string, Array, Object> v_;
};

}  // namespace mn
