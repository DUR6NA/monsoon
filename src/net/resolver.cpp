#include "net/resolver.hpp"

#include <condition_variable>
#include <deque>
#include <mutex>
#include <system_error>
#include <thread>

#include "base/log.hpp"
#include "base/strings.hpp"
#include "base/thread_pool.hpp"
#include "net/detail/loop_core.hpp"
#include "net/event_loop.hpp"

namespace mn::net {

namespace {
struct Job {
    std::string key;
    std::string host;
    int af;
};
}  // namespace

struct Resolver::Shared {
    std::mutex mu;
    std::condition_variable cv;
    std::deque<Job> jobs;
    bool stop = false;
    size_t max_threads = 2;
    size_t threads = 0;
    size_t idle = 0;
    std::shared_ptr<detail::LoopHandle> loop;
    Resolver* owner = nullptr;  // loop thread only

    static void worker(std::shared_ptr<Shared> sh) {
        set_current_thread_name("mn-dns");
        std::unique_lock lk(sh->mu);
        for (;;) {
            ++sh->idle;
            bool have = sh->cv.wait_for(lk, std::chrono::seconds(30), [&] { return sh->stop || !sh->jobs.empty(); });
            --sh->idle;
            if (sh->stop || !have) break;  // stopped, or idle long enough to retire
            Job job = std::move(sh->jobs.front());
            sh->jobs.pop_front();
            lk.unlock();
            detail::LookupResult res = detail::lookup_host(job.host, job.af);
            lk.lock();
            if (sh->stop) break;
            sh->loop->post([sh, key = std::move(job.key), host = std::move(job.host), res = std::move(res)]() mutable {
                if (sh->owner) sh->owner->on_lookup_done(key, host, std::move(res));
            });
        }
        --sh->threads;
    }
};

Resolver::Resolver(EventLoop& loop, size_t threads) : core_(loop.core()), shared_(std::make_shared<Shared>()) {
    detail::ensure_net_init();
    shared_->max_threads = threads == 0 ? 1 : threads;
    shared_->loop = core_.handle;
    shared_->owner = this;
}

Resolver::~Resolver() {
    std::lock_guard lk(shared_->mu);
    shared_->stop = true;
    shared_->owner = nullptr;
    shared_->jobs.clear();
    shared_->cv.notify_all();
    // Workers are detached: one stuck inside getaddrinfo finishes on its own
    // and then finds `stop` set.
}

static bool host_is_local(std::string_view h) {
    if (h.size() >= 2 && h.front() == '[' && h.back() == ']') h = h.substr(1, h.size() - 2);
    if (IpAddress::parse(h)) return true;
    if (!h.empty() && h.back() == '.') h.remove_suffix(1);
    if (h.size() >= 9 && iequals(h.substr(h.size() - 9), "localhost") &&
        (h.size() == 9 || h[h.size() - 10] == '.'))
        return true;
    return false;
}

u64 Resolver::resolve(const std::string& host, u16 port, Callback cb, FamilyPreference pref) {
    const u64 id = next_id_++;
    const int af = pref == FamilyPreference::v4_only ? AF_INET : pref == FamilyPreference::v6_only ? AF_INET6 : AF_UNSPEC;
    std::string key = detail::dns_cache_key(host, af);
    pending_.emplace(id, Pending{std::move(cb), port, pref, key});
    auto sh = shared_;

    if (host_is_local(host)) {
        detail::LookupResult r = detail::lookup_host(host, af);
        core_.post([sh, id, r = std::move(r)] {
            if (sh->owner) sh->owner->deliver(id, r.error, r.addrs);
        });
        return id;
    }
    if (auto cached = detail::DnsCache::get(key, Clock::now())) {
        detail::Counters::add(core_.ctr.dns_cache_hits);
        Error e = cached->error;
        if (e && e.detail.find(host) == std::string::npos) e.detail = host + ": " + e.detail;
        core_.post([sh, id, e = std::move(e), addrs = std::move(cached->addrs)] {
            if (sh->owner) sh->owner->deliver(id, e, addrs);
        });
        return id;
    }
    auto& waiters = inflight_[key];
    waiters.push_back(id);
    if (waiters.size() > 1) return id;  // a lookup for this name is already running

    bool spawn_failed = false;
    {
        std::lock_guard lk(sh->mu);
        sh->jobs.push_back(Job{key, host, af});
        if (sh->idle < sh->jobs.size() && sh->threads < sh->max_threads) {
            try {
                std::thread(&Shared::worker, sh).detach();
                ++sh->threads;
            } catch (const std::system_error&) {
                if (sh->threads == 0) {
                    sh->jobs.pop_back();
                    spawn_failed = true;
                }
            }
        }
        sh->cv.notify_one();
    }
    if (spawn_failed) {
        inflight_.erase(key);
        Error e(Errc::dns_failure, host + ": cannot start resolver thread");
        core_.post([sh, id, e] {
            if (sh->owner) sh->owner->deliver(id, e, {});
        });
    }
    return id;
}

void Resolver::cancel(u64 id) { pending_.erase(id); }

void Resolver::clear_cache() { detail::DnsCache::clear(); }

void Resolver::deliver(u64 id, const Error& e, const std::vector<IpAddress>& addrs) {
    auto it = pending_.find(id);
    if (it == pending_.end()) return;  // cancelled
    Pending p = std::move(it->second);
    pending_.erase(it);
    if (e) {
        if (p.cb) p.cb(e, {});
        return;
    }
    std::vector<IpAddress> a;
    a.reserve(addrs.size());
    for (const auto& x : addrs) {
        if (p.pref == FamilyPreference::v4_only && !x.is_v4()) continue;
        if (p.pref == FamilyPreference::v6_only && !x.is_v6()) continue;
        a.push_back(x);
    }
    if (p.pref == FamilyPreference::prefer_v4) detail::order_addresses(a, detail::Prefer::v4);
    if (p.pref == FamilyPreference::prefer_v6) detail::order_addresses(a, detail::Prefer::v6);
    if (a.empty()) {
        if (p.cb) p.cb(Error(Errc::dns_failure, "no address in the requested family"), {});
        return;
    }
    std::vector<Endpoint> eps;
    eps.reserve(a.size());
    for (const auto& x : a) eps.emplace_back(x, p.port);
    if (p.cb) p.cb(Error{}, std::move(eps));
}

void Resolver::on_lookup_done(const std::string& key, const std::string& host, detail::LookupResult&& res) {
    detail::Counters::add(core_.ctr.dns_lookups);
    if (res.error) {
        detail::Counters::add(core_.ctr.dns_failures);
        res.error.detail = host + ": " + res.error.detail;
        MN_DEBUG("net", "DNS lookup failed: {}", res.error.message());
    }
    detail::DnsCache::put(key, res, Clock::now());
    auto it = inflight_.find(key);
    if (it == inflight_.end()) return;
    std::vector<u64> ids = std::move(it->second);
    inflight_.erase(it);
    auto sh = shared_;
    for (u64 id : ids) {
        deliver(id, res.error, res.addrs);
        if (!sh->owner) return;  // a callback destroyed the resolver
    }
}

}  // namespace mn::net
