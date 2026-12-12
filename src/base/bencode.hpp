// Bencoding (BEP 3): the serialization used by .torrent files, trackers, the DHT,
// the extension protocol and Monsoon's own resume files.
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "base/types.hpp"

namespace mn {

class BValue {
public:
    enum class Type : u8 { none, integer, string, list, dict };
    using List = std::vector<BValue>;
    // Sorted by key (byte order), as bencoding requires. Decoding accepts
    // unsorted input but always stores it sorted.
    using Dict = std::vector<std::pair<std::string, BValue>>;

    BValue() = default;
    BValue(i64 v) : v_(v) {}                        // NOLINT
    BValue(int v) : v_(static_cast<i64>(v)) {}      // NOLINT
    BValue(u32 v) : v_(static_cast<i64>(v)) {}      // NOLINT
    BValue(u64 v) : v_(static_cast<i64>(v)) {}      // NOLINT
    BValue(std::string v) : v_(std::move(v)) {}     // NOLINT
    BValue(std::string_view v) : v_(std::string(v)) {}  // NOLINT
    BValue(const char* v) : v_(std::string(v)) {}   // NOLINT
    BValue(ByteSpan v) : v_(to_string(v)) {}        // NOLINT
    BValue(List v) : v_(std::move(v)) {}            // NOLINT

    static BValue make_list() { return BValue(List{}); }
    static BValue make_dict() {
        BValue b;
        b.v_ = Dict{};
        return b;
    }

    Type type() const { return static_cast<Type>(v_.index()); }
    bool is_none() const { return type() == Type::none; }
    bool is_int() const { return type() == Type::integer; }
    bool is_string() const { return type() == Type::string; }
    bool is_list() const { return type() == Type::list; }
    bool is_dict() const { return type() == Type::dict; }

    // Accessors assert the type in debug builds; check with is_*() first.
    i64 as_int() const { return std::get<i64>(v_); }
    const std::string& as_string() const { return std::get<std::string>(v_); }
    std::string& as_string() { return std::get<std::string>(v_); }
    ByteSpan as_bytes() const { return mn::as_bytes(std::get<std::string>(v_)); }
    const List& as_list() const { return std::get<List>(v_); }
    List& as_list() { return std::get<List>(v_); }
    const Dict& as_dict() const { return std::get<Dict>(v_); }
    Dict& as_dict() { return std::get<Dict>(v_); }

    // Dictionary lookup; nullptr if this is not a dict or the key is absent.
    const BValue* find(std::string_view key) const;
    BValue* find(std::string_view key);
    // Typed lookups: nullopt/nullptr when missing or of the wrong type.
    std::optional<i64> get_int(std::string_view key) const;
    const std::string* get_string(std::string_view key) const;
    const List* get_list(std::string_view key) const;
    const BValue* get_dict(std::string_view key) const;

    // Insert or replace (dict only; converts a none value into a dict).
    BValue& set(std::string_view key, BValue value);
    BValue& operator[](std::string_view key);  // inserts none if missing
    void erase(std::string_view key);
    // Append (list only; converts a none value into a list).
    BValue& push(BValue value);

    // Byte range [raw_begin, raw_end) this value occupied in the decoded input.
    // Used to hash the exact bytes of a torrent's "info" dictionary.
    size_t raw_begin = 0;
    size_t raw_end = 0;

private:
    std::variant<std::monostate, i64, std::string, List, Dict> v_;
};

struct BDecodeOptions {
    int max_depth = 100;
    size_t max_items = 4'000'000;  // total values, guards against hostile input
    bool allow_trailing = false;   // accept bytes after the first value
};

// Decodes one value. Returns false and sets *error on malformed input.
// `consumed` (optional) receives the number of bytes used.
bool bdecode(ByteSpan data, BValue& out, std::string* error = nullptr, size_t* consumed = nullptr,
             const BDecodeOptions& opts = {});

std::string bencode(const BValue& v);
void bencode_append(std::string& out, const BValue& v);

}  // namespace mn
