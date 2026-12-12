// Internal: OS socket headers and small portable helpers. Not part of the
// public API; included only by src/net/*.cpp.
#pragma once

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/endpoint.hpp"
#include "base/error.hpp"

namespace mn::net::detail {

#ifdef _WIN32
using socket_t = SOCKET;
inline const socket_t kInvalidSocket = INVALID_SOCKET;
using sock_len = int;
#else
using socket_t = int;
inline constexpr socket_t kInvalidSocket = -1;
using sock_len = socklen_t;
#endif

// Winsock initialisation (no-op elsewhere). Safe to call repeatedly.
void ensure_net_init();

sock_len to_sockaddr(const Endpoint& ep, sockaddr_storage& out);
std::optional<Endpoint> from_sockaddr(const sockaddr* sa, size_t len);
inline int af_of(const Endpoint& ep) { return ep.is_v4() ? AF_INET : AF_INET6; }
inline int af_of(const IpAddress& a) { return a.is_v4() ? AF_INET : AF_INET6; }

int last_socket_error();
Error socket_error(int native, std::string detail = {});
void close_socket(socket_t s);
Error set_nonblocking(socket_t s, bool on);
Error set_int_option(socket_t s, int level, int name, int value, const char* what);
std::optional<Endpoint> local_endpoint_of(socket_t s);
std::optional<Endpoint> remote_endpoint_of(socket_t s);

// Restricts outgoing traffic of `s` to a network interface (VPN binding).
// Linux: SO_BINDTODEVICE. Windows: IP_UNICAST_IF / IPV6_UNICAST_IF with the
// interface index of the adapter whose name or friendly name matches.
Error bind_to_interface(socket_t s, int af, std::string_view name);

// Applies SO_RCVBUF / SO_SNDBUF when > 0.
Error set_buffer_sizes(socket_t s, int recv_bytes, int send_bytes);

// Blocking getaddrinfo (UTF-8 host). `af` is AF_UNSPEC, AF_INET or AF_INET6.
// "localhost" and "*.localhost" resolve to loopback without DNS (RFC 6761).
struct LookupResult {
    Error error;
    std::vector<IpAddress> addrs;
    bool definitive = false;  // the name does not exist (safe to cache the failure)
};
LookupResult lookup_host(const std::string& host, int af);

// Process-wide DNS cache shared by Resolver and HttpClient (thread-safe).
struct DnsCache {
    static constexpr auto kPositiveTtl = std::chrono::minutes(5);
    static constexpr auto kNegativeTtl = std::chrono::seconds(30);
    static std::optional<LookupResult> get(const std::string& key, TimePoint now);
    static void put(const std::string& key, const LookupResult& r, TimePoint now);
    static void clear();
};
std::string dns_cache_key(std::string_view host, int af);

// Orders addresses for connecting: keeps resolver order but moves the
// preferred family first when asked.
enum class Prefer : u8 { none, v4, v6 };
void order_addresses(std::vector<IpAddress>& addrs, Prefer p);

}  // namespace mn::net::detail
