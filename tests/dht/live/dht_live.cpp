// Manual smoke test against the live Mainline DHT (not part of CTest).
//
//   monsoon_dht_live [--v6] [--seconds N] [--port P] [info_hash_hex]
//
// Binds a UDP socket, bootstraps from the public routers, looks up peers for
// an info-hash (default: Sintel), announces a random info-hash and looks it up
// again to check that our own announce is found, then prints statistics.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <optional>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using socket_t = SOCKET;
static constexpr socket_t kBadSocket = INVALID_SOCKET;
static void close_socket(socket_t s) { closesocket(s); }
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
using socket_t = int;
static constexpr socket_t kBadSocket = -1;
static void close_socket(socket_t s) { close(s); }
#endif

#include "base/log.hpp"
#include "base/random.hpp"
#include "dht/dht.hpp"
#include "dht/node_id.hpp"

using namespace mn;

namespace {

bool to_sockaddr(const Endpoint& ep, sockaddr_storage& ss, socklen_t& len) {
    std::memset(&ss, 0, sizeof(ss));
    if (ep.is_v4()) {
        auto* sa = reinterpret_cast<sockaddr_in*>(&ss);
        sa->sin_family = AF_INET;
        sa->sin_port = htons(ep.port);
        std::memcpy(&sa->sin_addr, ep.addr.bytes().data(), 4);
        len = sizeof(sockaddr_in);
    } else {
        auto* sa = reinterpret_cast<sockaddr_in6*>(&ss);
        sa->sin6_family = AF_INET6;
        sa->sin6_port = htons(ep.port);
        std::memcpy(&sa->sin6_addr, ep.addr.bytes().data(), 16);
        len = sizeof(sockaddr_in6);
    }
    return true;
}

std::optional<Endpoint> from_sockaddr(const sockaddr_storage& ss) {
    if (ss.ss_family == AF_INET) {
        const auto* sa = reinterpret_cast<const sockaddr_in*>(&ss);
        const u8* b = reinterpret_cast<const u8*>(&sa->sin_addr);
        return Endpoint(IpAddress::v4(b[0], b[1], b[2], b[3]), ntohs(sa->sin_port));
    }
    if (ss.ss_family == AF_INET6) {
        const auto* sa = reinterpret_cast<const sockaddr_in6*>(&ss);
        std::array<u8, 16> a;
        std::memcpy(a.data(), &sa->sin6_addr, 16);
        return Endpoint(IpAddress::v6(a), ntohs(sa->sin6_port));
    }
    return std::nullopt;
}

std::vector<Endpoint> resolve(const char* host, u16 port, bool v6) {
    std::vector<Endpoint> out;
    addrinfo hints{};
    hints.ai_family = v6 ? AF_INET6 : AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* res = nullptr;
    if (getaddrinfo(host, std::to_string(port).c_str(), &hints, &res) != 0) return out;
    for (addrinfo* p = res; p; p = p->ai_next) {
        sockaddr_storage ss{};
        std::memcpy(&ss, p->ai_addr, std::min<size_t>(p->ai_addrlen, sizeof(ss)));
        if (auto ep = from_sockaddr(ss)) out.push_back(*ep);
    }
    freeaddrinfo(res);
    return out;
}

double secs(Duration d) { return std::chrono::duration<double>(d).count(); }

void print_stats(const dht::Stats& s, TimePoint now) {
    std::printf(
        "  nodes good=%zu questionable=%zu unconfirmed=%zu repl=%zu buckets=%zu | est. DHT size %llu\n"
        "  queries out=%llu in=%llu (unsolicited %llu) | responses in=%llu out=%llu | timeouts=%llu errors in=%llu\n"
        "  bytes in=%llu out=%llu | deferred=%llu dropped malformed=%llu unexpected=%llu ratelimited=%llu\n",
        s.nodes_good, s.nodes_questionable, s.nodes_unconfirmed, s.replacement_nodes, s.buckets,
        (unsigned long long)s.estimated_dht_size, (unsigned long long)s.queries_out.total(),
        (unsigned long long)s.incoming_queries_seen, (unsigned long long)s.unsolicited_queries_seen,
        (unsigned long long)s.responses_in, (unsigned long long)s.responses_out, (unsigned long long)s.timeouts,
        (unsigned long long)s.errors_in, (unsigned long long)s.bytes_in, (unsigned long long)s.bytes_out,
        (unsigned long long)s.queries_deferred, (unsigned long long)s.dropped_malformed,
        (unsigned long long)s.dropped_unexpected, (unsigned long long)s.dropped_rate_limited);
    std::printf("  external ip: %s (id %s, BEP 42 %s)%s\n",
                s.external_ip ? s.external_ip->to_string().c_str() : "unknown", s.node_id.hex().c_str(),
                s.node_id_verified ? "ok" : "no",
                s.last_unsolicited_query
                    ? (" | last unsolicited query " + std::to_string(secs(now - *s.last_unsolicited_query)) + "s ago")
                          .c_str()
                    : "");
}

}  // namespace

int main(int argc, char** argv) {
    bool v6 = false;
    int seconds = 90;
    u16 bind_port = 0;
    std::string hash_hex = "08ada5a7a6183aae1e09d831df6748d566095a10";  // Sintel
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--v6") v6 = true;
        else if (a == "--seconds" && i + 1 < argc) seconds = std::atoi(argv[++i]);
        else if (a == "--port" && i + 1 < argc) bind_port = static_cast<u16>(std::atoi(argv[++i]));
        else if (a == "--verbose") {
            log::set_stderr(true);
            log::set_level(LogLevel::trace);
        }
        else hash_hex = a;
    }
    auto info_hash = Hash20::from_hex(hash_hex);
    if (!info_hash) {
        std::fprintf(stderr, "bad info hash\n");
        return 2;
    }

#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    socket_t sock = socket(v6 ? AF_INET6 : AF_INET, SOCK_DGRAM, 0);
    if (sock == kBadSocket) {
        std::fprintf(stderr, "socket() failed\n");
        return 1;
    }
    {
        Endpoint any(v6 ? IpAddress::any_v6() : IpAddress::any_v4(), bind_port);
        sockaddr_storage ss;
        socklen_t len;
        to_sockaddr(any, ss, len);
        if (v6) {
            int one = 1;
            setsockopt(sock, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&one), sizeof(one));
        }
        if (bind(sock, reinterpret_cast<sockaddr*>(&ss), len) != 0) {
            std::fprintf(stderr, "bind() failed\n");
            return 1;
        }
        sockaddr_storage bound{};
        socklen_t blen = sizeof(bound);
        getsockname(sock, reinterpret_cast<sockaddr*>(&bound), &blen);
        if (auto ep = from_sockaddr(bound)) bind_port = ep->port;
    }
#ifdef _WIN32
    DWORD tv = 50;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
    timeval tv{0, 50000};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
    std::printf("DHT live test (%s), UDP port %u\n", v6 ? "IPv6" : "IPv4", bind_port);

    dht::Config cfg;
    cfg.family = v6 ? IpAddress::Family::v6 : IpAddress::Family::v4;
    u64 sent_packets = 0;
    dht::Node node(cfg, [&](const Endpoint& to, ByteSpan data) {
        sockaddr_storage ss;
        socklen_t len;
        to_sockaddr(to, ss, len);
        sendto(sock, reinterpret_cast<const char*>(data.data()), static_cast<int>(data.size()), 0,
               reinterpret_cast<sockaddr*>(&ss), len);
        ++sent_packets;
    });

    std::vector<Endpoint> routers;
    struct Host {
        const char* name;
        u16 port;
    };
    const Host hosts[] = {{"router.bittorrent.com", u16{6881}},
                          {"dht.transmissionbt.com", u16{6881}},
                          {"router.utorrent.com", u16{6881}},
                          {"dht.libtorrent.org", u16{25401}}};
    for (const Host& h : hosts) {
        auto eps = resolve(h.name, h.port, v6);
        std::printf("  %s -> %zu address(es)\n", h.name, eps.size());
        routers.insert(routers.end(), eps.begin(), eps.end());
    }
    const TimePoint t0 = Clock::now();
    node.bootstrap(routers, t0);

    struct Run {
        const char* name;
        Hash20 hash;
        TimePoint started{};
        std::vector<Endpoint> peers;
        bool done = false;
        dht::LookupResult result;
    };
    Run sintel{"get_peers", *info_hash};
    Hash20 random_hash;
    random_bytes(MutByteSpan(random_hash.bytes.data(), 20));
    Run announce{"announce", random_hash};
    Run verify{"verify-announce", random_hash};
    const u16 announce_port = static_cast<u16>(20000 + random_range(0, 20000));

    auto start = [&](Run& r, dht::AnnounceOptions opts, TimePoint now) {
        r.started = now;
        node.get_peers(
            r.hash, now, [&r](const std::vector<Endpoint>& p) { r.peers.insert(r.peers.end(), p.begin(), p.end()); },
            [&r](const dht::LookupResult& res) {
                r.done = true;
                r.result = res;
            },
            opts);
    };
    auto report = [&](const Run& r) {
        std::printf(
            "[%s] %s: %zu peers, %zu queried, %zu responses, %zu failures, announced to %zu, scrape(%zu): ~%llu seeds "
            "~%llu peers, %.1f s%s\n",
            r.name, r.hash.hex().c_str(), r.result.peers_found, r.result.nodes_queried, r.result.responses,
            r.result.failures, r.result.announced_to, r.result.scrape_responses,
            (unsigned long long)r.result.scrape_seeds, (unsigned long long)r.result.scrape_peers,
            secs(r.result.elapsed), r.result.timed_out ? " (timed out)" : "");
    };

    bool started_lookups = false, started_verify = false;
    TimePoint last_tick = t0, last_print = t0;
    u8 buf[65536];
    while (true) {
        sockaddr_storage from{};
        socklen_t flen = sizeof(from);
        int n = static_cast<int>(recvfrom(sock, reinterpret_cast<char*>(buf), sizeof(buf), 0,
                                          reinterpret_cast<sockaddr*>(&from), &flen));
        TimePoint now = Clock::now();
        if (n > 0) {
            if (auto ep = from_sockaddr(from)) node.on_packet(*ep, ByteSpan(buf, static_cast<size_t>(n)), now);
        }
        if (now - last_tick >= std::chrono::milliseconds(200)) {
            node.tick(now);
            last_tick = now;
        }
        const dht::Stats s = node.stats();
        if (!started_lookups && (s.nodes_good >= 32 || now - t0 >= std::chrono::seconds(15))) {
            started_lookups = true;
            std::printf("t=%.1fs bootstrapped: %zu good nodes; starting lookups\n", secs(now - t0), s.nodes_good);
            start(sintel, {}, now);
            dht::AnnounceOptions a;
            a.announce = true;
            a.port = announce_port;
            start(announce, a, now);
        }
        if (announce.done && !started_verify) {
            started_verify = true;
            report(announce);
            start(verify, {}, now);
        }
        if (now - last_print >= std::chrono::seconds(10)) {
            last_print = now;
            std::printf("t=%.0fs\n", secs(now - t0));
            print_stats(s, now);
        }
        if ((sintel.done && verify.done) || now - t0 >= std::chrono::seconds(seconds)) break;
    }
    const TimePoint now = Clock::now();
    std::printf("\n==== results after %.1f s ====\n", secs(now - t0));
    if (sintel.done) report(sintel);
    if (verify.done) report(verify);
    if (!sintel.peers.empty()) {
        std::printf("  first peers:");
        for (size_t i = 0; i < sintel.peers.size() && i < 5; ++i) std::printf(" %s", sintel.peers[i].to_string().c_str());
        std::printf("\n");
    }
    const dht::Stats s = node.stats();
    bool own_found = false;
    for (const Endpoint& p : verify.peers)
        if (p.port == announce_port && (!s.external_ip || p.addr == *s.external_ip)) own_found = true;
    // Many nodes leave the requester's own address out of "values", so also
    // look at the BEP 33 filter: on a fresh random hash it can only hold us.
    std::printf("  own announce (port %u): in values: %s, BEP 33 downloaders on that hash: ~%llu\n", announce_port,
                own_found ? "yes" : "no", (unsigned long long)verify.result.scrape_peers);
    print_stats(s, now);
    close_socket(sock);
    return sintel.done && !sintel.peers.empty() ? 0 : 1;
}
