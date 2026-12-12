#include "net/detail/platform.hpp"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <unordered_map>

#include "base/encoding.hpp"
#include "base/strings.hpp"
#include "net/interfaces.hpp"

#ifdef __linux__
#include <net/if.h>
#endif

namespace mn::net::detail {

void ensure_net_init() {
#ifdef _WIN32
    static const bool ok = [] {
        WSADATA d;
        return WSAStartup(MAKEWORD(2, 2), &d) == 0;
    }();
    (void)ok;
#endif
}

sock_len to_sockaddr(const Endpoint& ep, sockaddr_storage& out) {
    std::memset(&out, 0, sizeof(out));
    if (ep.is_v4()) {
        auto* sa = reinterpret_cast<sockaddr_in*>(&out);
        sa->sin_family = AF_INET;
        sa->sin_port = htons(ep.port);
        std::memcpy(&sa->sin_addr, ep.addr.bytes().data(), 4);
        return static_cast<sock_len>(sizeof(sockaddr_in));
    }
    auto* sa = reinterpret_cast<sockaddr_in6*>(&out);
    sa->sin6_family = AF_INET6;
    sa->sin6_port = htons(ep.port);
    std::memcpy(&sa->sin6_addr, ep.addr.bytes().data(), 16);
    return static_cast<sock_len>(sizeof(sockaddr_in6));
}

std::optional<Endpoint> from_sockaddr(const sockaddr* sa, size_t len) {
    if (!sa) return std::nullopt;
    if (sa->sa_family == AF_INET && len >= sizeof(sockaddr_in)) {
        const auto* in = reinterpret_cast<const sockaddr_in*>(sa);
        const auto* b = reinterpret_cast<const u8*>(&in->sin_addr);
        return Endpoint(IpAddress::v4(b[0], b[1], b[2], b[3]), ntohs(in->sin_port));
    }
    if (sa->sa_family == AF_INET6 && len >= sizeof(sockaddr_in6)) {
        const auto* in6 = reinterpret_cast<const sockaddr_in6*>(sa);
        std::array<u8, 16> b{};
        std::memcpy(b.data(), &in6->sin6_addr, 16);
        return Endpoint(IpAddress::v6(b), ntohs(in6->sin6_port));
    }
    return std::nullopt;
}

int last_socket_error() {
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif
}

Error socket_error(int native, std::string detail) {
#ifdef _WIN32
    // A few completion-port statuses that base does not know about.
    switch (native) {
        case ERROR_NETNAME_DELETED: return Error(Errc::connection_reset, native, std::move(detail));
        case ERROR_PORT_UNREACHABLE: return Error(Errc::connection_refused, native, std::move(detail));
        case ERROR_CONNECTION_REFUSED: return Error(Errc::connection_refused, native, std::move(detail));
        case WSAENOBUFS: return Error(Errc::would_block, native, std::move(detail));
        case WSAESHUTDOWN: return Error(Errc::connection_aborted, native, std::move(detail));
        case WSAENOTCONN: return Error(Errc::connection_aborted, native, std::move(detail));
        case WSAEAFNOSUPPORT: return Error(Errc::unsupported, native, std::move(detail));
        default: break;
    }
#else
    switch (native) {
        case ENOBUFS: return Error(Errc::would_block, native, std::move(detail));
        case ENOTCONN: return Error(Errc::connection_aborted, native, std::move(detail));
        case EAFNOSUPPORT: return Error(Errc::unsupported, native, std::move(detail));
        default: break;
    }
#endif
    return Error::from_native(native, std::move(detail));
}

void close_socket(socket_t s) {
    if (s == kInvalidSocket) return;
#ifdef _WIN32
    ::closesocket(s);
#else
    while (::close(s) != 0 && errno == EINTR) {
        // close() is not restartable on Linux; EINTR still released the fd.
        break;
    }
#endif
}

Error set_nonblocking(socket_t s, bool on) {
#ifdef _WIN32
    u_long v = on ? 1 : 0;
    if (::ioctlsocket(s, FIONBIO, &v) != 0) return socket_error(last_socket_error(), "FIONBIO");
#else
    int fl = ::fcntl(s, F_GETFL, 0);
    if (fl < 0) return socket_error(errno, "F_GETFL");
    fl = on ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK);
    if (::fcntl(s, F_SETFL, fl) != 0) return socket_error(errno, "F_SETFL");
#endif
    return {};
}

Error set_int_option(socket_t s, int level, int name, int value, const char* what) {
#ifdef _WIN32
    if (::setsockopt(s, level, name, reinterpret_cast<const char*>(&value), sizeof(value)) != 0)
#else
    if (::setsockopt(s, level, name, &value, sizeof(value)) != 0)
#endif
        return socket_error(last_socket_error(), what);
    return {};
}

std::optional<Endpoint> local_endpoint_of(socket_t s) {
    if (s == kInvalidSocket) return std::nullopt;
    sockaddr_storage ss{};
    sock_len len = sizeof(ss);
    if (::getsockname(s, reinterpret_cast<sockaddr*>(&ss), &len) != 0) return std::nullopt;
    return from_sockaddr(reinterpret_cast<sockaddr*>(&ss), static_cast<size_t>(len));
}

std::optional<Endpoint> remote_endpoint_of(socket_t s) {
    if (s == kInvalidSocket) return std::nullopt;
    sockaddr_storage ss{};
    sock_len len = sizeof(ss);
    if (::getpeername(s, reinterpret_cast<sockaddr*>(&ss), &len) != 0) return std::nullopt;
    return from_sockaddr(reinterpret_cast<sockaddr*>(&ss), static_cast<size_t>(len));
}

Error bind_to_interface(socket_t s, int af, std::string_view name) {
    if (name.empty()) return {};
#ifdef __linux__
    std::string n(name);
    if (n.size() >= IFNAMSIZ) return Error(Errc::invalid_argument, "interface name too long: " + n);
    if (::setsockopt(s, SOL_SOCKET, SO_BINDTODEVICE, n.c_str(), static_cast<socklen_t>(n.size() + 1)) != 0)
        return socket_error(errno, "binding to interface " + n);
    (void)af;
    return {};
#elif defined(_WIN32)
    // Enumerating adapters costs milliseconds; cache name -> index briefly so
    // VPN-bound peer connects stay cheap on the network thread.
    static std::mutex mu;
    static std::unordered_map<std::string, std::pair<std::optional<u32>, TimePoint>> cache;
    std::optional<u32> idx;
    {
        std::lock_guard lk(mu);
        auto it = cache.find(std::string(name));
        if (it != cache.end() && it->second.second > Clock::now()) {
            idx = it->second.first;
        } else {
            idx = interface_index(name);
            if (cache.size() > 64) cache.clear();
            cache[std::string(name)] = {idx, Clock::now() + std::chrono::seconds(5)};
        }
    }
    if (!idx) return Error(Errc::not_found, "no network interface named " + std::string(name));
    if (af == AF_INET) {
        // IP_UNICAST_IF takes the index in network byte order for IPv4.
        DWORD v = htonl(*idx);
        if (::setsockopt(s, IPPROTO_IP, IP_UNICAST_IF, reinterpret_cast<const char*>(&v), sizeof(v)) != 0)
            return socket_error(last_socket_error(), "binding to interface " + std::string(name));
    } else {
        DWORD v = *idx;
        if (::setsockopt(s, IPPROTO_IPV6, IPV6_UNICAST_IF, reinterpret_cast<const char*>(&v), sizeof(v)) != 0)
            return socket_error(last_socket_error(), "binding to interface " + std::string(name));
    }
    return {};
#else
    (void)s;
    (void)af;
    return Error(Errc::unsupported, "interface binding is not supported on this OS");
#endif
}

Error set_buffer_sizes(socket_t s, int recv_bytes, int send_bytes) {
    if (recv_bytes > 0)
        if (auto e = set_int_option(s, SOL_SOCKET, SO_RCVBUF, recv_bytes, "SO_RCVBUF")) return e;
    if (send_bytes > 0)
        if (auto e = set_int_option(s, SOL_SOCKET, SO_SNDBUF, send_bytes, "SO_SNDBUF")) return e;
    return {};
}

// ---------------------------------------------------------------------------
// Name lookup

static bool is_localhost_name(std::string_view h) {
    if (!h.empty() && h.back() == '.') h.remove_suffix(1);
    return iequals(h, "localhost") || (h.size() > 10 && iequals(h.substr(h.size() - 10), ".localhost"));
}

static Error gai_error(int rc) {
#ifdef _WIN32
    switch (rc) {
        case WSAHOST_NOT_FOUND: return Error(Errc::dns_failure, rc, "host not found");
        case WSATRY_AGAIN: return Error(Errc::dns_failure, rc, "temporary DNS failure (no answer from DNS server)");
        case WSANO_RECOVERY: return Error(Errc::dns_failure, rc, "non-recoverable DNS failure");
        case WSANO_DATA: return Error(Errc::dns_failure, rc, "host has no address records");
        case WSA_NOT_ENOUGH_MEMORY: return Error(Errc::dns_failure, rc, "out of memory");
        case WSANOTINITIALISED: return Error(Errc::dns_failure, rc, "network not initialised");
        default: return Error(Errc::dns_failure, rc, "name lookup failed");
    }
#else
    switch (rc) {
        case EAI_NONAME: return Error(Errc::dns_failure, rc, "host not found");
        case EAI_AGAIN: return Error(Errc::dns_failure, rc, "temporary DNS failure (no answer from DNS server)");
        case EAI_FAIL: return Error(Errc::dns_failure, rc, "non-recoverable DNS failure");
#ifdef EAI_NODATA
        case EAI_NODATA: return Error(Errc::dns_failure, rc, "host has no address records");
#endif
#ifdef EAI_ADDRFAMILY
        case EAI_ADDRFAMILY: return Error(Errc::dns_failure, rc, "host has no address in the requested family");
#endif
        case EAI_MEMORY: return Error(Errc::dns_failure, rc, "out of memory");
        case EAI_SYSTEM: return Error(Errc::dns_failure, errno, "name lookup failed (system error)");
        default: return Error(Errc::dns_failure, rc, "name lookup failed");
    }
#endif
}

static bool gai_definitive(int rc) {
#ifdef _WIN32
    return rc == WSAHOST_NOT_FOUND || rc == WSANO_DATA;
#else
    if (rc == EAI_NONAME) return true;
#ifdef EAI_NODATA
    if (rc == EAI_NODATA) return true;
#endif
    return false;
#endif
}

LookupResult lookup_host(const std::string& host_in, int af) {
    ensure_net_init();
    LookupResult r;
    std::string_view host = host_in;
    if (host.size() >= 2 && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
    if (host.empty() || host.size() > 253) {
        r.error = Error(Errc::invalid_argument, "invalid host name");
        return r;
    }
    for (char c : host) {
        if (static_cast<unsigned char>(c) <= 0x20 || c == '/' || c == '\\' || c == '@' || c == '%') {
            r.error = Error(Errc::invalid_argument, "invalid character in host name");
            return r;
        }
    }
    if (auto lit = IpAddress::parse(host)) {
        IpAddress a = lit->unmapped();
        if ((af == AF_INET && !a.is_v4()) || (af == AF_INET6 && !a.is_v6())) {
            r.error = Error(Errc::dns_failure, "address family mismatch");
        } else {
            r.addrs.push_back(a);
        }
        return r;
    }
    if (is_localhost_name(host)) {
        if (af != AF_INET6) r.addrs.push_back(IpAddress::loopback_v4());
        if (af != AF_INET) r.addrs.push_back(IpAddress::loopback_v6());
        return r;
    }
#ifdef _WIN32
    ADDRINFOW hints{};
    hints.ai_family = af;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_ADDRCONFIG;
    ADDRINFOW* res = nullptr;
    std::wstring whost = utf8_to_wide(host);
    int rc = ::GetAddrInfoW(whost.c_str(), nullptr, &hints, &res);
    if (rc != 0) {
        r.error = gai_error(rc);
        r.definitive = gai_definitive(rc);
        return r;
    }
    for (ADDRINFOW* p = res; p; p = p->ai_next) {
        if (auto ep = from_sockaddr(p->ai_addr, p->ai_addrlen)) {
            IpAddress a = ep->addr.unmapped();
            if (std::find(r.addrs.begin(), r.addrs.end(), a) == r.addrs.end()) r.addrs.push_back(a);
        }
    }
    ::FreeAddrInfoW(res);
#else
    addrinfo hints{};
    hints.ai_family = af;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_ADDRCONFIG;
    addrinfo* res = nullptr;
    std::string h(host);
    int rc = ::getaddrinfo(h.c_str(), nullptr, &hints, &res);
    if (rc != 0) {
        r.error = gai_error(rc);
        r.definitive = gai_definitive(rc);
        return r;
    }
    for (addrinfo* p = res; p; p = p->ai_next) {
        if (auto ep = from_sockaddr(p->ai_addr, p->ai_addrlen)) {
            IpAddress a = ep->addr.unmapped();
            if (std::find(r.addrs.begin(), r.addrs.end(), a) == r.addrs.end()) r.addrs.push_back(a);
        }
    }
    ::freeaddrinfo(res);
#endif
    if (r.addrs.empty()) {
        r.error = Error(Errc::dns_failure, "host has no usable addresses");
        r.definitive = true;
    }
    return r;
}

namespace {
struct CacheEntry {
    LookupResult result;
    TimePoint expires;
};
struct CacheState {
    std::mutex mu;
    std::unordered_map<std::string, CacheEntry> map;
};
CacheState& cache_state() {
    static CacheState* s = new CacheState();  // intentionally leaked: used from detached threads
    return *s;
}
}  // namespace

std::string dns_cache_key(std::string_view host, int af) {
    std::string k = to_lower(host);
    if (!k.empty() && k.back() == '.') k.pop_back();
    k += af == AF_INET ? "|4" : af == AF_INET6 ? "|6" : "|*";
    return k;
}

std::optional<LookupResult> DnsCache::get(const std::string& key, TimePoint now) {
    auto& s = cache_state();
    std::lock_guard lk(s.mu);
    auto it = s.map.find(key);
    if (it == s.map.end()) return std::nullopt;
    if (it->second.expires <= now) {
        s.map.erase(it);
        return std::nullopt;
    }
    return it->second.result;
}

void DnsCache::put(const std::string& key, const LookupResult& r, TimePoint now) {
    if (r.error && !r.definitive) return;  // never cache transient failures
    auto& s = cache_state();
    std::lock_guard lk(s.mu);
    if (s.map.size() > 4096) {
        for (auto it = s.map.begin(); it != s.map.end();) {
            if (it->second.expires <= now) it = s.map.erase(it);
            else ++it;
        }
        if (s.map.size() > 4096) s.map.clear();
    }
    Duration ttl = r.error ? Duration(kNegativeTtl) : Duration(kPositiveTtl);
    s.map[key] = CacheEntry{r, now + ttl};
}

void DnsCache::clear() {
    auto& s = cache_state();
    std::lock_guard lk(s.mu);
    s.map.clear();
}

void order_addresses(std::vector<IpAddress>& addrs, Prefer p) {
    if (p == Prefer::none) return;
    std::stable_partition(addrs.begin(), addrs.end(),
                          [p](const IpAddress& a) { return p == Prefer::v4 ? a.is_v4() : a.is_v6(); });
}

}  // namespace mn::net::detail
