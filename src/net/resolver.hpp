// Asynchronous DNS: blocking getaddrinfo on worker threads, results posted to
// the loop thread. IP literals and "localhost" never touch DNS. Results are
// cached for ~5 minutes (definitive "no such host" for 30 s); concurrent
// lookups of the same name share one getaddrinfo call.
//
// Loop thread only. The callback is never invoked re-entrantly, never after
// cancel(), and never after the Resolver is destroyed. Destruction does not
// wait for a getaddrinfo call that is stuck in the OS.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "base/endpoint.hpp"
#include "base/error.hpp"
#include "base/types.hpp"

namespace mn::net {

class EventLoop;
namespace detail {
class LoopCore;
struct LookupResult;
}

enum class FamilyPreference : u8 {
    any,        // resolver order (RFC 6724 on most systems)
    prefer_v4,  // all addresses, IPv4 first
    prefer_v6,  // all addresses, IPv6 first
    v4_only,
    v6_only,
};

class Resolver {
public:
    using Callback = std::function<void(Error, std::vector<Endpoint>)>;

    explicit Resolver(EventLoop& loop, size_t threads = 2);
    ~Resolver();
    Resolver(const Resolver&) = delete;
    Resolver& operator=(const Resolver&) = delete;

    // Returns an id for cancel(). On success the vector is non-empty.
    u64 resolve(const std::string& host, u16 port, Callback cb, FamilyPreference pref = FamilyPreference::any);
    void cancel(u64 id);
    // Drops cached answers (e.g. after the network changed).
    void clear_cache();

private:
    struct Shared;
    struct Pending {
        Callback cb;
        u16 port;
        FamilyPreference pref;
        std::string key;
    };
    void deliver(u64 id, const Error& e, const std::vector<IpAddress>& addrs);
    void on_lookup_done(const std::string& key, const std::string& host, detail::LookupResult&& res);

    detail::LoopCore& core_;
    std::shared_ptr<Shared> shared_;
    std::unordered_map<u64, Pending> pending_;
    std::unordered_map<std::string, std::vector<u64>> inflight_;  // key -> waiting ids
    u64 next_id_ = 1;
};

}  // namespace mn::net
