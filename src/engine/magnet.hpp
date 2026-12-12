// Magnet links (BEP 9, BEP 53, BEP 52 btmh).
//   magnet:?xt=urn:btih:<40 hex | 32 base32>&xt=urn:btmh:1220<64 hex>&dn=<name>
//          &tr=<tracker>...&ws=<web seed>&x.pe=<host:port>&so=<file indices>
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/endpoint.hpp"
#include "base/hash.hpp"

namespace mn::engine {

struct MagnetLink {
    InfoHashes hashes;
    std::string name;                     // dn
    std::vector<std::string> trackers;    // tr (order preserved, de-duplicated)
    std::vector<std::string> web_seeds;   // ws
    std::vector<std::string> peers;       // x.pe ("host:port")
    std::vector<int> select_only;         // so, expanded (BEP 53)
    std::optional<u64> exact_length;      // xl

    static std::optional<MagnetLink> parse(std::string_view uri, std::string* error = nullptr);
    std::string to_string() const;
};

// True if the text looks like a magnet link or a bare 40-char hex / 32-char
// base32 info-hash (users paste those too).
bool looks_like_magnet(std::string_view text);

}  // namespace mn::engine
