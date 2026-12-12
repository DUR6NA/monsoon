// Big-endian (network order) readers and writers for binary protocols.
#pragma once

#include <cstring>
#include <string>

#include "base/types.hpp"

namespace mn {

inline u16 load_be16(const u8* p) { return static_cast<u16>(p[0] << 8 | p[1]); }
inline u32 load_be32(const u8* p) {
    return (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | u32(p[3]);
}
inline u64 load_be64(const u8* p) { return (u64(load_be32(p)) << 32) | load_be32(p + 4); }
inline void store_be16(u8* p, u16 v) {
    p[0] = static_cast<u8>(v >> 8);
    p[1] = static_cast<u8>(v);
}
inline void store_be32(u8* p, u32 v) {
    p[0] = static_cast<u8>(v >> 24);
    p[1] = static_cast<u8>(v >> 16);
    p[2] = static_cast<u8>(v >> 8);
    p[3] = static_cast<u8>(v);
}
inline void store_be64(u8* p, u64 v) {
    store_be32(p, static_cast<u32>(v >> 32));
    store_be32(p + 4, static_cast<u32>(v));
}

// Bounds-checked sequential reader. After any short read `ok()` turns false and
// all further reads return zeros, so parsers can read a whole header and check
// once at the end.
class ByteReader {
public:
    explicit ByteReader(ByteSpan data) : data_(data) {}

    bool ok() const { return ok_; }
    size_t remaining() const { return ok_ ? data_.size() - pos_ : 0; }
    size_t position() const { return pos_; }
    bool empty() const { return remaining() == 0; }

    u8 u8_() { return need(1) ? data_[pos_++] : u8{0}; }
    u16 u16_() { return need(2) ? advance(load_be16(data_.data() + pos_), 2) : u16{0}; }
    u32 u32_() { return need(4) ? advance(load_be32(data_.data() + pos_), 4) : u32{0}; }
    u64 u64_() { return need(8) ? advance(load_be64(data_.data() + pos_), 8) : u64{0}; }
    ByteSpan bytes(size_t n) {
        if (!need(n)) return {};
        ByteSpan s = data_.subspan(pos_, n);
        pos_ += n;
        return s;
    }
    ByteSpan rest() { return bytes(remaining()); }
    void skip(size_t n) { (void)bytes(n); }

private:
    bool need(size_t n) {
        if (!ok_ || data_.size() - pos_ < n) {
            ok_ = false;
            return false;
        }
        return true;
    }
    template <class T>
    T advance(T v, size_t n) {
        pos_ += n;
        return v;
    }
    ByteSpan data_;
    size_t pos_ = 0;
    bool ok_ = true;
};

// Appending writer over a Bytes buffer.
class ByteWriter {
public:
    explicit ByteWriter(Bytes& out) : out_(out) {}
    void u8_(u8 v) { out_.push_back(v); }
    void u16_(u16 v) {
        u8 b[2];
        store_be16(b, v);
        small(b, 2);
    }
    void u32_(u32 v) {
        u8 b[4];
        store_be32(b, v);
        small(b, 4);
    }
    void u64_(u64 v) {
        u8 b[8];
        store_be64(b, v);
        small(b, 8);
    }
    void bytes(ByteSpan s) { out_.insert(out_.end(), s.begin(), s.end()); }
    void bytes(std::string_view s) { bytes(as_bytes(s)); }
    void zeros(size_t n) { out_.insert(out_.end(), n, 0); }
    size_t size() const { return out_.size(); }

private:
    // Byte by byte rather than vector::insert: after a few push_backs into an empty buffer,
    // GCC 13 flags the reallocating insert with a bogus -Wstringop-overflow ("writing 2
    // bytes into a region of size 0"). The values are at most 8 bytes.
    void small(const u8* p, size_t n) {
        for (size_t k = 0; k < n; ++k) out_.push_back(p[k]);
    }
    Bytes& out_;
};

}  // namespace mn
