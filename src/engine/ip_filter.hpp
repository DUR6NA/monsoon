// IP block lists: eMule "ipfilter.dat", PeerGuardian ".p2p" and plain CIDR /
// range lists. Lookups are O(log n) over merged ranges.
#pragma once

#include <string_view>
#include <utility>
#include <vector>

#include "base/endpoint.hpp"

namespace mn::engine {

class IpFilter {
public:
    // Parses any of the supported formats (auto-detected per line). Returns the
    // number of ranges added; malformed lines are skipped.
    size_t load(std::string_view text);
    void add_range(const IpAddress& first, const IpAddress& last);
    void clear();
    bool blocked(const IpAddress& addr) const;
    size_t size() const { return v4_.size() + v6_.size(); }

private:
    using U128 = std::pair<u64, u64>;
    void finalize();
    std::vector<std::pair<u32, u32>> v4_;
    std::vector<std::pair<U128, U128>> v6_;
    bool dirty_ = false;
};

}  // namespace mn::engine
