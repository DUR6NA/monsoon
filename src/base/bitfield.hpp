// Dynamic bitfield using BitTorrent bit order: bit 0 is the high bit of byte 0.
// This matches the wire format of the "bitfield" message, so to_bytes() can be
// sent as-is.
#pragma once

#include <algorithm>
#include <bit>
#include <cstring>

#include "base/types.hpp"

namespace mn {

class Bitfield {
public:
    Bitfield() = default;
    explicit Bitfield(size_t nbits, bool value = false) { resize(nbits, value); }

    static Bitfield from_bytes(ByteSpan bytes, size_t nbits) {
        Bitfield b(nbits);
        size_t n = std::min(bytes.size(), b.bytes_.size());
        std::memcpy(b.bytes_.data(), bytes.data(), n);
        b.clear_tail();
        b.recount();
        return b;
    }

    void resize(size_t nbits, bool value = false) {
        size_t old = nbits_;
        bytes_.resize((nbits + 7) / 8, value ? 0xFF : 0x00);
        nbits_ = nbits;
        if (value && old < nbits) {
            for (size_t i = old; i < std::min(nbits, (old + 7) / 8 * 8); ++i) set(i);
        }
        clear_tail();
        recount();
    }

    size_t size() const { return nbits_; }
    bool empty() const { return nbits_ == 0; }
    size_t count() const { return count_; }
    bool all() const { return count_ == nbits_; }
    bool none() const { return count_ == 0; }

    bool get(size_t i) const { return (bytes_[i >> 3] >> (7 - (i & 7))) & 1; }
    bool operator[](size_t i) const { return get(i); }
    void set(size_t i) {
        u8& b = bytes_[i >> 3];
        u8 m = static_cast<u8>(0x80 >> (i & 7));
        if (!(b & m)) {
            b |= m;
            ++count_;
        }
    }
    void clear(size_t i) {
        u8& b = bytes_[i >> 3];
        u8 m = static_cast<u8>(0x80 >> (i & 7));
        if (b & m) {
            b &= static_cast<u8>(~m);
            --count_;
        }
    }
    void assign(size_t i, bool v) { v ? set(i) : clear(i); }
    void set_all() {
        std::memset(bytes_.data(), 0xFF, bytes_.size());
        clear_tail();
        count_ = nbits_;
    }
    void clear_all() {
        std::memset(bytes_.data(), 0, bytes_.size());
        count_ = 0;
    }

    const Bytes& to_bytes() const { return bytes_; }
    ByteSpan span() const { return {bytes_.data(), bytes_.size()}; }

    // Count of bits set in both this and `o` (same size required).
    size_t count_and(const Bitfield& o) const {
        size_t n = 0, sz = std::min(bytes_.size(), o.bytes_.size());
        for (size_t i = 0; i < sz; ++i) n += std::popcount(static_cast<unsigned>(bytes_[i] & o.bytes_[i]));
        return n;
    }
    // Count of bits set in `o` but not in this ("pieces they have that we lack").
    size_t count_missing_from(const Bitfield& o) const {
        size_t n = 0, sz = std::min(bytes_.size(), o.bytes_.size());
        for (size_t i = 0; i < sz; ++i)
            n += std::popcount(static_cast<unsigned>(o.bytes_[i] & static_cast<u8>(~bytes_[i])));
        return n;
    }

    bool operator==(const Bitfield& o) const { return nbits_ == o.nbits_ && bytes_ == o.bytes_; }

private:
    void clear_tail() {
        if (nbits_ % 8 && !bytes_.empty()) bytes_.back() &= static_cast<u8>(0xFF << (8 - nbits_ % 8));
    }
    void recount() {
        count_ = 0;
        for (u8 b : bytes_) count_ += std::popcount(static_cast<unsigned>(b));
    }
    Bytes bytes_;
    size_t nbits_ = 0;
    size_t count_ = 0;
};

}  // namespace mn
