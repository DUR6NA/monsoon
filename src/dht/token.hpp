// announce_peer write tokens (BEP 5): an opaque value handed out in get_peers
// responses and required back in announce_peer from the same IP.
#pragma once

#include <array>
#include <string>
#include <string_view>

#include "base/endpoint.hpp"
#include "base/hash.hpp"

namespace mn::dht {

// token = first 8 bytes of SHA-1(secret || ip || info_hash). The secret
// rotates every 5 minutes; tokens made with the current or the previous
// secret are accepted, so a token stays valid for 5-10 minutes.
class TokenManager {
public:
    static constexpr size_t kTokenSize = 8;
    static constexpr Duration kRotation = std::chrono::minutes(5);

    TokenManager();  // random secrets (OS CSPRNG)

    std::string make(const IpAddress& ip, const Hash20& info_hash) const;
    bool check(std::string_view token, const IpAddress& ip, const Hash20& info_hash) const;
    void tick(TimePoint now);  // rotates the secret when due
    void rotate();             // previous = current, current = new random secret

private:
    using Secret = std::array<u8, 16>;
    static std::string compute(const Secret& s, const IpAddress& ip, const Hash20& info_hash);
    Secret current_{};
    Secret previous_{};
    TimePoint last_rotation_{};
    bool started_ = false;
};

}  // namespace mn::dht
