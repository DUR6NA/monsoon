#include "dht/token.hpp"

#include "base/random.hpp"
#include "crypto/sha1.hpp"

namespace mn::dht {

TokenManager::TokenManager() {
    random_bytes(MutByteSpan(current_.data(), current_.size()));
    random_bytes(MutByteSpan(previous_.data(), previous_.size()));
}

std::string TokenManager::compute(const Secret& s, const IpAddress& ip, const Hash20& info_hash) {
    const IpAddress a = ip.unmapped();
    const Hash20 h = crypto::sha1({ByteSpan(s.data(), s.size()), a.span(), info_hash.span()});
    return std::string(h.view().substr(0, kTokenSize));
}

std::string TokenManager::make(const IpAddress& ip, const Hash20& info_hash) const {
    return compute(current_, ip, info_hash);
}

bool TokenManager::check(std::string_view token, const IpAddress& ip, const Hash20& info_hash) const {
    if (token.size() != kTokenSize) return false;
    auto same = [&](const std::string& expected) {
        u8 diff = 0;  // constant time
        for (size_t i = 0; i < kTokenSize; ++i)
            diff = static_cast<u8>(diff | (static_cast<u8>(expected[i]) ^ static_cast<u8>(token[i])));
        return diff == 0;
    };
    return same(compute(current_, ip, info_hash)) || same(compute(previous_, ip, info_hash));
}

void TokenManager::tick(TimePoint now) {
    if (!started_) {
        started_ = true;
        last_rotation_ = now;
        return;
    }
    if (now - last_rotation_ >= kRotation) {
        rotate();
        last_rotation_ = now;
    }
}

void TokenManager::rotate() {
    previous_ = current_;
    random_bytes(MutByteSpan(current_.data(), current_.size()));
}

}  // namespace mn::dht
