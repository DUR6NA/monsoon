// Growable byte ring used for the send queue and the paused-receive buffer.
#pragma once

#include <algorithm>
#include <cstring>

#include "base/types.hpp"

namespace mn::utp {

class ByteRing {
public:
    size_t size() const { return size_; }
    bool empty() const { return size_ == 0; }

    void push(ByteSpan data) {
        if (data.empty()) return;
        reserve(size_ + data.size());
        size_t tail = (head_ + size_) % buf_.size();
        size_t first = std::min(data.size(), buf_.size() - tail);
        std::memcpy(buf_.data() + tail, data.data(), first);
        if (first < data.size()) std::memcpy(buf_.data(), data.data() + first, data.size() - first);
        size_ += data.size();
    }

    // Copies the first n bytes (n <= size()) to out without consuming them.
    void peek(u8* out, size_t n) const {
        size_t first = std::min(n, buf_.size() - head_);
        std::memcpy(out, buf_.data() + head_, first);
        if (first < n) std::memcpy(out + first, buf_.data(), n - first);
    }

    // The longest contiguous run at the front.
    ByteSpan front() const {
        if (size_ == 0) return {};
        return {buf_.data() + head_, std::min(size_, buf_.size() - head_)};
    }

    void pop(size_t n) {
        n = std::min(n, size_);
        size_ -= n;
        head_ = size_ == 0 ? 0 : (head_ + n) % buf_.size();
    }

    void clear() {
        head_ = 0;
        size_ = 0;
        Bytes().swap(buf_);
    }

    // Releases memory if the ring is mostly unused.
    void shrink() {
        if (size_ == 0 && buf_.size() > 64 * 1024) Bytes().swap(buf_);
    }

private:
    void reserve(size_t need) {
        if (need <= buf_.size()) return;
        size_t cap = std::max<size_t>(buf_.size() * 2, 4096);
        while (cap < need) cap *= 2;
        Bytes nb(cap);
        if (size_) peek(nb.data(), size_);
        buf_.swap(nb);
        head_ = 0;
    }

    Bytes buf_;
    size_t head_ = 0;
    size_t size_ = 0;
};

}  // namespace mn::utp
