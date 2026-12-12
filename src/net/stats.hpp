// Network diagnostics counters. Monsoon's headline feature is explaining why a
// download is slow, so the net layer counts everything the engine needs to
// reason about the network: failed connects by cause, dropped UDP sends, DNS
// failures, proxy failures and how busy the network thread is.
//
// All counters are cumulative since the EventLoop was created, except the
// "_open" / "_active" gauges. EventLoop::stats() is thread-safe.
#pragma once

#include <array>

#include "base/error.hpp"
#include "base/types.hpp"

namespace mn::net {

inline constexpr size_t kErrcCount = static_cast<size_t>(Errc::other) + 1;
inline constexpr size_t errc_index(Errc e) {
    auto i = static_cast<size_t>(e);
    return i < kErrcCount ? i : kErrcCount - 1;
}

struct Stats {
    // Gauges: sockets currently open.
    u64 tcp_sockets_open = 0;
    u64 tcp_listeners_open = 0;
    u64 udp_sockets_open = 0;
    u64 sockets_open() const { return tcp_sockets_open + tcp_listeners_open + udp_sockets_open; }

    // TCP connects (TcpSocket::connect, including proxied ones).
    u64 tcp_connect_attempts = 0;
    u64 tcp_connect_successes = 0;
    u64 tcp_connect_failures = 0;
    std::array<u64, kErrcCount> tcp_connect_failures_by_errc{};  // index: errc_index(Errc)
    u64 tcp_accepted = 0;
    u64 tcp_accept_errors = 0;
    u64 tcp_bytes_in = 0;
    u64 tcp_bytes_out = 0;
    u64 tcp_read_errors = 0;   // reads that failed with something other than EOF/abort
    u64 tcp_write_errors = 0;

    // UDP
    u64 udp_bytes_in = 0;
    u64 udp_bytes_out = 0;
    u64 udp_datagrams_in = 0;
    u64 udp_datagrams_out = 0;
    u64 udp_send_drops = 0;      // send_to() returned would_block (OS buffer full)
    u64 udp_send_errors = 0;     // any other send_to() failure
    u64 udp_receive_errors = 0;
    u64 udp_truncated = 0;       // datagrams larger than the receive buffer (dropped)

    // DNS (Resolver, HttpClient and hostname connects)
    u64 dns_lookups = 0;         // actual getaddrinfo calls
    u64 dns_cache_hits = 0;
    u64 dns_failures = 0;

    // Proxy
    u64 proxy_handshake_failures = 0;

    // HTTP(S)
    u64 http_requests = 0;
    u64 http_failures = 0;       // transport-level failures (not HTTP status codes)
    u64 http_status_errors = 0;  // completed with a non-2xx status
    u64 http_bytes_in = 0;
    u64 http_bytes_out = 0;
    u64 http_connections_reused = 0;
    u64 tls_handshakes = 0;
    u64 tls_failures = 0;

    // Network thread health. busy/(busy+idle) is the loop's utilisation: when
    // it approaches 1 the network thread itself is the bottleneck.
    u64 loop_iterations = 0;
    u64 loop_busy_us = 0;
    u64 loop_idle_us = 0;
    u64 timers_active = 0;
    u64 tasks_posted = 0;
};

}  // namespace mn::net
