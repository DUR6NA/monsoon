// Fundamental types shared by every Monsoon module.
#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mn {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using i8 = std::int8_t;
using i16 = std::int16_t;
using i32 = std::int32_t;
using i64 = std::int64_t;

using Bytes = std::vector<u8>;
using ByteSpan = std::span<const u8>;
using MutByteSpan = std::span<u8>;

// Monotonic time. Sans-IO modules never read the clock themselves: the caller
// passes `now` in, which keeps them deterministic and testable.
using Clock = std::chrono::steady_clock;
using TimePoint = Clock::time_point;
using Duration = Clock::duration;
using Millis = std::chrono::milliseconds;
using Micros = std::chrono::microseconds;
using Seconds = std::chrono::seconds;
using namespace std::chrono_literals;

inline ByteSpan as_bytes(std::string_view s) {
    return {reinterpret_cast<const u8*>(s.data()), s.size()};
}
inline std::string_view as_string_view(ByteSpan b) {
    return {reinterpret_cast<const char*>(b.data()), b.size()};
}
inline std::string to_string(ByteSpan b) { return std::string(as_string_view(b)); }
inline Bytes to_bytes(std::string_view s) { return Bytes(s.begin(), s.end()); }

template <class D>
inline i64 to_ms(D d) {
    return std::chrono::duration_cast<Millis>(d).count();
}

}  // namespace mn
