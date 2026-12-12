#include "tracker/tracker_manager.hpp"

#include <algorithm>
#include <climits>

#include "base/log.hpp"
#include "base/random.hpp"
#include "base/strings.hpp"
#include "tracker/http_tracker.hpp"
#include "tracker/tracker_pool.hpp"
#include "tracker/tracker_url.hpp"
#include "tracker/udp_tracker.hpp"

namespace mn::tracker {

i64 TrackerIo::unix_now() const {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

const char* tracker_source_name(TrackerSource s) {
    switch (s) {
        case TrackerSource::torrent_file: return "torrent file";
        case TrackerSource::magnet: return "magnet link";
        case TrackerSource::user: return "added by you";
        case TrackerSource::auto_added: return "added automatically";
    }
    return "torrent file";
}

const char* tracker_state_name(TrackerState s) {
    switch (s) {
        case TrackerState::not_contacted: return "Not contacted";
        case TrackerState::updating: return "Updating";
        case TrackerState::working: return "Working";
        case TrackerState::warning: return "Working (warning)";
        case TrackerState::error: return "Error";
        case TrackerState::timed_out: return "Timed out";
        case TrackerState::disabled: return "Disabled";
    }
    return "Not contacted";
}

namespace {

std::string describe_error(const Error& e, const std::string& host) {
    std::string detail = e.detail.empty() ? std::string() : ": " + e.detail;
    switch (e.code) {
        case Errc::dns_failure: return "Could not resolve host " + host;
        case Errc::timed_out: return "Connection timed out";
        case Errc::connection_refused: return "Connection refused";
        case Errc::connection_reset: return "Connection reset by the tracker";
        case Errc::connection_aborted: return "Connection aborted";
        case Errc::host_unreachable: return "Host unreachable";
        case Errc::network_unreachable: return "Network unreachable";
        case Errc::network_down: return "Network is down";
        case Errc::address_not_available: return "No usable address (no IPv4/IPv6 connectivity?)";
        case Errc::tls_error: return "Secure connection (TLS) failed" + detail;
        case Errc::proxy_error: return "Proxy error" + detail;
        case Errc::eof: return "Tracker closed the connection without answering";
        case Errc::protocol_error: return "Tracker sent an invalid response";
        case Errc::too_large: return "Tracker response was too large";
        case Errc::unsupported: return "Unsupported tracker protocol";
        case Errc::aborted: return "Cancelled";
        case Errc::http_error: return e.detail.empty() ? "HTTP error" : e.detail;
        default: break;
    }
    std::string m = e.message();
    if (!m.empty() && m[0] >= 'a' && m[0] <= 'z') m[0] = static_cast<char>(m[0] - 'a' + 'A');
    return m;
}

Seconds jittered(Seconds s, double spread) {
    double f = 1.0 - spread + 2.0 * spread * random_unit();
    auto v = static_cast<i64>(static_cast<double>(s.count()) * f);
    return Seconds(v < 1 ? 1 : v);
}

template <class T>
T max_tp(T a, T b) {
    return a < b ? b : a;
}

}  // namespace

// ---------------------------------------------------------------------------
// Internal state
// ---------------------------------------------------------------------------

struct TrackerManager::Round {
    bool active = false;
    u64 gen = 0;
    Event event = Event::none;
    TimePoint started_at{};
    TimePoint deadline{};
    bool complete_at_send = false;
    AnnounceStats stats;
    u64 resolve_id = 0;
    struct Sub {
        bool udp = false;
        u64 handle = 0;
        bool done = false;
    };
    std::vector<Sub> subs;
    int pending = 0;
    // Aggregated outcome over all sub-requests (hashes x address families).
    bool any_success = false;
    AnnounceResponse merged;
    std::string failure_reason;
    std::optional<i64> retry_in;
    i64 failure_min_interval = 0;
    Error transport;
    int http_status = 0;
    std::string parse_error;
};

struct TrackerManager::Tracker {
    u32 id = 0;
    std::string url;
    std::string norm;
    Url parsed;
    Protocol protocol = Protocol::http;
    int tier = 0;
    TrackerSource source = TrackerSource::torrent_file;
    bool enabled = true;
    bool supported = true;

    // Event sequencing.
    bool started_ok = false;            // the tracker acknowledged event=started
    bool announced_as_leecher = false;  // it has seen us with left > 0
    bool completed_sent = false;        // event=completed acknowledged (once per tracker)

    // Scheduling.
    std::optional<TimePoint> next_announce;
    TimePoint min_next{};
    int fails = 0;
    bool retry_never = false;

    // Status.
    TrackerState state = TrackerState::not_contacted;
    std::string message;
    i64 seeds = -1, leechers = -1, downloaded = -1;
    i64 peers_last = -1;
    u64 peers_total = 0;
    std::optional<TimePoint> last_announce, last_success, last_counts;
    std::optional<Millis> last_rtt;
    Seconds interval{0}, min_interval{0};
    std::string tracker_id;

    // DNS cache (UDP).
    std::vector<Endpoint> addrs;
    bool has_addrs = false;
    TimePoint resolved_at{};
    size_t addr_rotate = 0;

    Round round;

    // Scrape.
    struct Scrape {
        bool active = false;
        u64 gen = 0;
        bool udp = false;
        u64 handle = 0;
        u64 resolve_id = 0;
        TimePoint deadline{};
        Error pending_error;  // delivered by expire_rounds()
    } scr;
    std::string scrape_url;
    bool scrape_supported = true;
    std::optional<TimePoint> next_scrape;
    std::optional<TimePoint> last_scrape;
    std::string scrape_message;
};

// ---------------------------------------------------------------------------

TrackerManager::TrackerManager(TrackerIo& io, TrackerManagerConfig cfg, TrackerPool* pool)
    : io_(io), cfg_(std::move(cfg)), pool_(pool), alive_(std::make_shared<int>(0)) {
    if (cfg_.key == 0) {
        while (cfg_.key == 0) cfg_.key = random_u32();
    }
    if (cfg_.min_interval_floor < Seconds(1)) cfg_.min_interval_floor = Seconds(1);
    if (cfg_.max_interval < cfg_.min_interval_floor) cfg_.max_interval = cfg_.min_interval_floor;
    if (cfg_.retry_base < Seconds(1)) cfg_.retry_base = Seconds(1);
    if (cfg_.retry_cap < cfg_.retry_base) cfg_.retry_cap = cfg_.retry_base;
}

TrackerManager::~TrackerManager() {
    for (auto& t : trackers_) {
        abort_scrape(*t);
        // Cancel without counting down stopped rounds: no callbacks after destruction.
        Round& r = t->round;
        if (r.resolve_id) io_.cancel_resolve(r.resolve_id);
        for (const auto& s : r.subs) {
            if (s.done) continue;
            if (s.udp)
                io_.udp().cancel(s.handle);
            else
                io_.cancel_http(s.handle);
        }
        r = Round{};
    }
    alive_.reset();
}

TrackerManager::Tracker* TrackerManager::by_id(u32 id) {
    for (auto& t : trackers_)
        if (t->id == id) return t.get();
    return nullptr;
}

std::optional<size_t> TrackerManager::index_of(u32 id) const {
    for (size_t i = 0; i < trackers_.size(); ++i)
        if (trackers_[i]->id == id) return i;
    return std::nullopt;
}

std::optional<size_t> TrackerManager::find(std::string_view url) const {
    auto n = normalize_tracker_url(url);
    if (!n) return std::nullopt;
    for (size_t i = 0; i < trackers_.size(); ++i)
        if (trackers_[i]->norm == *n) return i;
    return std::nullopt;
}

void TrackerManager::mark_dirty(u32 id) {
    if (std::find(dirty_.begin(), dirty_.end(), id) == dirty_.end()) dirty_.push_back(id);
}

void TrackerManager::flush_notifications() {
    std::weak_ptr<int> alive = alive_;
    bool list = list_dirty_;
    list_dirty_ = false;
    std::vector<u32> dirty = std::move(dirty_);
    dirty_.clear();
    if (on_status_changed) {
        if (list) {
            on_status_changed(SIZE_MAX);
            if (alive.expired()) return;
        } else {
            for (u32 id : dirty) {
                if (auto i = index_of(id)) on_status_changed(*i);
                if (alive.expired()) return;
            }
        }
    }
    if (stopped_notify_) {
        stopped_notify_ = false;
        if (on_stopped) on_stopped();
    }
}

std::vector<std::string> TrackerManager::current_urls() const {
    std::vector<std::string> v;
    v.reserve(trackers_.size());
    for (const auto& t : trackers_) v.push_back(t->norm);
    return v;
}

// ---------------------------------------------------------------------------
// Tracker list
// ---------------------------------------------------------------------------

Error TrackerManager::insert_tracker(std::string_view url, int tier, TrackerSource source, size_t* index,
                                     bool notify) {
    std::string u(trim(url));
    auto parsed = parse_tracker_url(u);
    if (!parsed) return Error(Errc::invalid_argument, "Invalid tracker URL");
    auto norm = normalize_tracker_url(u);
    if (!norm) return Error(Errc::invalid_argument, "Invalid tracker URL");
    for (size_t i = 0; i < trackers_.size(); ++i) {
        if (trackers_[i]->norm == *norm) {
            if (index) *index = i;
            return Error(Errc::invalid_argument, "Tracker is already in the list");
        }
    }
    if (source == TrackerSource::auto_added && cfg_.private_torrent)
        return Error(Errc::permission_denied, "Private torrent: trackers are never added automatically");

    auto t = std::make_unique<Tracker>();
    t->id = next_tracker_id_++;
    t->url = u;
    t->norm = *norm;
    t->parsed = *parsed;
    t->protocol = protocol_of(u);
    t->tier = std::clamp(tier, 0, 1000);
    t->source = source;
    if (t->protocol == Protocol::unsupported) {
        t->supported = false;
        t->state = TrackerState::disabled;
        t->scrape_supported = false;
        if (parsed->scheme == "ws" || parsed->scheme == "wss")
            t->message = "WebSocket (WebTorrent) trackers are not supported";
        else
            t->message = "Unsupported tracker protocol \"" + parsed->scheme + "\"";
    } else if (t->protocol == Protocol::udp) {
        t->scrape_url = u;
    } else if (auto s = scrape_url_from_announce(u)) {
        t->scrape_url = *s;
    } else {
        t->scrape_supported = false;
        t->scrape_message = "This tracker URL cannot be scraped (it does not end in /announce)";
    }
    if (started_ && t->supported) t->next_announce = io_.now();

    auto pos = std::upper_bound(trackers_.begin(), trackers_.end(), t->tier,
                                [](int tr, const std::unique_ptr<Tracker>& x) { return tr < x->tier; });
    size_t at = static_cast<size_t>(pos - trackers_.begin());
    trackers_.insert(pos, std::move(t));
    if (index) *index = at;
    if (notify) list_dirty_ = true;
    return {};
}

Error TrackerManager::add_tracker(std::string_view url, int tier, TrackerSource source, size_t* index) {
    return insert_tracker(url, tier, source, index, true);
}

size_t TrackerManager::add_tiers(const std::vector<std::vector<std::string>>& tiers, TrackerSource source) {
    int base = 0;
    for (const auto& t : trackers_) base = std::max(base, t->tier + 1);
    if (trackers_.empty()) base = 0;
    size_t added = 0;
    int tier = base;
    for (const auto& list : tiers) {
        std::vector<std::string> shuffled = list;
        mn::random_shuffle(shuffled.begin(), shuffled.end());  // BEP 12
        size_t before = added;
        for (const auto& u : shuffled)
            if (!insert_tracker(u, tier, source, nullptr, true)) ++added;
        if (added > before) ++tier;
    }
    return added;
}

size_t TrackerManager::auto_add(std::span<const std::string> urls, TimePoint now) {
    if (cfg_.private_torrent) return 0;
    int tier = 0;
    bool have_auto = false;
    for (const auto& t : trackers_) {
        if (t->source == TrackerSource::auto_added) {
            tier = t->tier;
            have_auto = true;
            break;
        }
        tier = std::max(tier, t->tier + 1);
    }
    if (!have_auto && trackers_.empty()) tier = 0;
    size_t added = 0;
    for (const auto& u : urls) {
        if (protocol_of(u) == Protocol::unsupported) continue;
        size_t idx = 0;
        if (!insert_tracker(u, tier, TrackerSource::auto_added, &idx, true)) {
            ++added;
            if (started_) trackers_[idx]->next_announce = now;
        }
    }
    if (added) {
        MN_INFO("tracker", "added {} public trackers to find more peers", added);
        if (started_) launch_due(now);
    }
    return added;
}

void TrackerManager::abort_round(Tracker& t) {
    Round& r = t.round;
    if (!r.active) return;
    if (r.resolve_id) io_.cancel_resolve(r.resolve_id);
    for (const auto& s : r.subs) {
        if (s.done) continue;
        if (s.udp)
            io_.udp().cancel(s.handle);
        else
            io_.cancel_http(s.handle);
    }
    bool was_stopped = r.event == Event::stopped;
    r = Round{};
    if (t.state == TrackerState::updating) t.state = t.fails ? TrackerState::error : TrackerState::not_contacted;
    if (was_stopped) stopped_round_done();
}

void TrackerManager::abort_scrape(Tracker& t) {
    auto& s = t.scr;
    if (!s.active) return;
    if (s.resolve_id) io_.cancel_resolve(s.resolve_id);
    if (s.handle) {
        if (s.udp)
            io_.udp().cancel(s.handle);
        else
            io_.cancel_http(s.handle);
    }
    s = Tracker::Scrape{};
}

Error TrackerManager::remove_tracker(size_t index) {
    if (index >= trackers_.size()) return Error(Errc::invalid_argument, "no such tracker");
    abort_round(*trackers_[index]);
    abort_scrape(*trackers_[index]);
    trackers_.erase(trackers_.begin() + static_cast<std::ptrdiff_t>(index));
    list_dirty_ = true;
    return {};
}

Error TrackerManager::replace_tracker(size_t index, std::string_view new_url) {
    if (index >= trackers_.size()) return Error(Errc::invalid_argument, "no such tracker");
    auto n = normalize_tracker_url(new_url);
    if (!n || !parse_tracker_url(new_url)) return Error(Errc::invalid_argument, "Invalid tracker URL");
    for (size_t i = 0; i < trackers_.size(); ++i)
        if (i != index && trackers_[i]->norm == *n)
            return Error(Errc::invalid_argument, "Tracker is already in the list");
    int tier = trackers_[index]->tier;
    TrackerSource source = trackers_[index]->source;
    bool enabled = trackers_[index]->enabled;
    remove_tracker(index);
    size_t at = 0;
    if (Error e = insert_tracker(new_url, tier, source, &at, true)) return e;
    if (!enabled) set_enabled(at, false);
    return {};
}

void TrackerManager::replace_all(const std::vector<TrackerEntry>& entries) {
    std::vector<std::unique_ptr<Tracker>> old = std::move(trackers_);
    trackers_.clear();
    for (const auto& e : entries) {
        auto n = normalize_tracker_url(e.url);
        if (!n) continue;
        auto it = std::find_if(old.begin(), old.end(), [&](const auto& t) { return t && t->norm == *n; });
        if (it != old.end()) {
            bool dup = std::any_of(trackers_.begin(), trackers_.end(), [&](const auto& t) { return t->norm == *n; });
            if (dup) continue;
            (*it)->tier = std::clamp(e.tier, 0, 1000);
            (*it)->source = e.source;
            auto pos = std::upper_bound(trackers_.begin(), trackers_.end(), (*it)->tier,
                                        [](int tr, const std::unique_ptr<Tracker>& x) { return tr < x->tier; });
            trackers_.insert(pos, std::move(*it));
        } else {
            insert_tracker(e.url, e.tier, e.source, nullptr, false);
        }
    }
    for (auto& t : old) {
        if (!t) continue;
        abort_round(*t);
        abort_scrape(*t);
    }
    list_dirty_ = true;
}

Error TrackerManager::set_enabled(size_t index, bool enabled) {
    if (index >= trackers_.size()) return Error(Errc::invalid_argument, "no such tracker");
    Tracker& t = *trackers_[index];
    if (!t.supported) return Error(Errc::unsupported, t.message);
    if (t.enabled == enabled) return {};
    t.enabled = enabled;
    if (!enabled) {
        abort_round(t);
        abort_scrape(t);
        t.state = TrackerState::disabled;
        t.message = "Disabled";
        t.next_announce.reset();
    } else {
        t.state = TrackerState::not_contacted;
        t.message.clear();
        t.fails = 0;
        t.retry_never = false;
        if (started_) t.next_announce = max_tp(io_.now(), t.min_next);
    }
    mark_dirty(t.id);
    return {};
}

void TrackerManager::set_private(bool is_private) {
    if (cfg_.private_torrent == is_private) return;
    cfg_.private_torrent = is_private;
    if (!is_private) return;
    for (size_t i = trackers_.size(); i-- > 0;)
        if (trackers_[i]->source == TrackerSource::auto_added) remove_tracker(i);
}

void TrackerManager::set_announce_mode(AnnounceMode mode) {
    cfg_.mode = mode;
    list_dirty_ = true;
}

// ---------------------------------------------------------------------------
// Scheduling
// ---------------------------------------------------------------------------

bool TrackerManager::eligible(const Tracker& t) const { return t.enabled && t.supported; }

std::vector<bool> TrackerManager::selection() const {
    const size_t n = trackers_.size();
    std::vector<bool> sel(n, false);
    if (cfg_.mode == AnnounceMode::all_trackers) {
        for (size_t i = 0; i < n; ++i) sel[i] = eligible(*trackers_[i]);
        return sel;
    }
    auto good = [](const Tracker& t) {
        return t.round.active || t.fails == 0;  // in flight, working, or not tried yet
    };
    auto later = [](const Tracker& t) { return t.next_announce.value_or(TimePoint::max()); };

    // For each tier: the first good tracker, or else the one retrying soonest.
    struct Pick {
        size_t idx;
        bool good;
    };
    std::vector<Pick> picks;
    for (size_t i = 0; i < n;) {
        size_t j = i;
        std::optional<size_t> first_good, soonest;
        while (j < n && trackers_[j]->tier == trackers_[i]->tier) {
            const Tracker& t = *trackers_[j];
            if (eligible(t)) {
                if (!first_good && good(t)) first_good = j;
                if (!soonest || later(t) < later(*trackers_[*soonest])) soonest = j;
            }
            ++j;
        }
        if (first_good)
            picks.push_back({*first_good, true});
        else if (soonest)
            picks.push_back({*soonest, false});
        i = j;
    }
    if (cfg_.mode == AnnounceMode::one_per_tier) {
        for (const auto& p : picks) sel[p.idx] = true;
        return sel;
    }
    // Strict BEP 12: the first tier that has a usable tracker.
    for (const auto& p : picks) {
        if (p.good) {
            sel[p.idx] = true;
            return sel;
        }
    }
    std::optional<size_t> best;
    for (const auto& p : picks)
        if (!best || later(*trackers_[p.idx]) < later(*trackers_[*best])) best = p.idx;
    if (best) sel[*best] = true;
    return sel;
}

Event TrackerManager::next_event(const Tracker& t) const {
    if (!t.started_ok) return Event::started;
    if (complete_ && t.announced_as_leecher && !t.completed_sent) return Event::completed;
    return Event::none;
}

std::vector<Hash20> TrackerManager::announce_hashes() const {
    std::vector<Hash20> h;
    h.push_back(cfg_.info_hashes.id());
    if (cfg_.announce_v2_hash && cfg_.info_hashes.has_v1() && cfg_.info_hashes.has_v2())
        h.push_back(cfg_.info_hashes.v2_truncated());
    return h;
}

AnnounceRequest TrackerManager::make_request(const Tracker& t, Event ev, const AnnounceStats& st) const {
    AnnounceRequest r;
    r.peer_id = cfg_.peer_id;
    r.port = cfg_.listen_port;
    r.uploaded = st.uploaded;
    r.downloaded = st.downloaded;
    r.left = st.left;
    r.corrupt = st.corrupt;
    r.redundant = st.redundant;
    r.event = ev;
    r.numwant = ev == Event::stopped ? 0 : (starving_ ? cfg_.numwant_starving : cfg_.numwant);
    r.key = cfg_.key;
    r.tracker_id = t.tracker_id;
    r.supportcrypto = cfg_.supportcrypto;
    r.requirecrypto = cfg_.requirecrypto;
    r.ipv4 = cfg_.announce_ipv4;
    r.ipv6 = cfg_.announce_ipv6;
    return r;
}

Seconds TrackerManager::starving_delay(const Tracker& t) const {
    Seconds base = t.interval.count() > 0 ? t.interval : cfg_.default_interval;
    Seconds d = std::min(base, std::max(cfg_.starving_interval, t.min_interval));
    return std::max(d, cfg_.min_interval_floor);
}

void TrackerManager::launch_due(TimePoint now) {
    if (!started_) return;
    std::vector<bool> sel = selection();
    for (size_t i = 0; i < trackers_.size(); ++i) {
        Tracker& t = *trackers_[i];
        if (!sel[i] || t.round.active || !t.next_announce || t.retry_never) continue;
        if (now < *t.next_announce) continue;
        start_announce(t, next_event(t), now);
    }
}

void TrackerManager::start_announce(Tracker& t, Event ev, TimePoint now) {
    abort_round(t);
    Round& r = t.round;
    r.active = true;
    r.gen = next_gen_++;
    r.event = ev;
    r.started_at = now;
    r.deadline = now + (ev == Event::stopped ? cfg_.stopped_timeout + Millis(2000) : cfg_.announce_timeout);
    r.complete_at_send = complete_;
    r.stats = stats ? stats() : AnnounceStats{};
    if (ev != Event::stopped) t.state = TrackerState::updating;
    mark_dirty(t.id);

    const u32 id = t.id;
    const u64 gen = r.gen;
    std::weak_ptr<int> alive = alive_;
    if (t.protocol == Protocol::http || t.protocol == Protocol::https) {
        Millis timeout = ev == Event::stopped ? cfg_.stopped_timeout : cfg_.http_timeout;
        for (const Hash20& h : announce_hashes()) {
            AnnounceRequest req = make_request(t, ev, r.stats);
            req.info_hash = h;
            std::string url = build_announce_url(t.url, req);
            size_t sub = r.subs.size();
            r.subs.push_back({false, 0, false});
            ++r.pending;
            r.subs[sub].handle =
                io_.http_get(url, timeout, [this, alive, id, gen, sub](const Error& err, int status, std::string body) {
                    if (alive.expired()) return;
                    SubOutcome o;
                    if (err) {
                        o.transport = err;
                    } else {
                        Error pe = parse_announce_response(as_bytes(body), o.resp);
                        if (status != 200) {
                            // Many trackers send a bencoded failure reason with 4xx/5xx.
                            if (pe || !o.resp.failed()) {
                                o.resp = AnnounceResponse{};
                                o.http_status = status;
                            }
                        } else if (pe) {
                            o.parse_error = pe.detail.empty() ? "invalid response" : pe.detail;
                        }
                    }
                    on_sub_result(id, gen, sub, std::move(o));
                });
        }
        return;
    }

    // UDP: resolve (cached), then one announce per hash and address family.
    bool fresh = t.has_addrs && now - t.resolved_at < cfg_.dns_ttl;
    if (!fresh) {
        if (auto ip = IpAddress::parse(t.parsed.host)) {
            t.addrs = {Endpoint(ip->unmapped(), t.parsed.port)};
            t.has_addrs = true;
            t.resolved_at = now;
            fresh = true;
        }
    }
    if (fresh) {
        send_udp_round(id, gen, now);
        return;
    }
    r.resolve_id = io_.resolve(t.parsed.host, t.parsed.port,
                               [this, alive, id, gen](const Error& err, std::vector<Endpoint> eps) {
                                   if (alive.expired()) return;
                                   Tracker* tr = by_id(id);
                                   if (!tr || !tr->round.active || tr->round.gen != gen) return;
                                   tr->round.resolve_id = 0;
                                   TimePoint t_now = io_.now();
                                   if (err || eps.empty()) {
                                       tr->round.transport =
                                           err ? err : Error(Errc::dns_failure, "no addresses");
                                       if (tr->round.transport.code != Errc::dns_failure &&
                                           tr->round.transport.code != Errc::timed_out)
                                           tr->round.transport = Error(Errc::dns_failure, err.message());
                                       tr->has_addrs = false;
                                       finish_round(id, t_now);
                                       return;
                                   }
                                   for (auto& e : eps) e = Endpoint(e.addr.unmapped(), e.port);
                                   if (eps.size() > 16) eps.resize(16);
                                   tr->addrs = std::move(eps);
                                   tr->has_addrs = true;
                                   tr->resolved_at = t_now;
                                   send_udp_round(id, gen, t_now);
                               });
}

void TrackerManager::send_udp_round(u32 id, u64 gen, TimePoint now) {
    Tracker* t = by_id(id);
    if (!t || !t->round.active || t->round.gen != gen) return;
    Round& r = t->round;
    std::vector<Endpoint> v4, v6;
    for (const auto& e : t->addrs) (e.addr.is_v4() ? v4 : v6).push_back(e);
    std::vector<Endpoint> targets;
    if (io_.udp_ipv4() && !v4.empty()) targets.push_back(v4[t->addr_rotate % v4.size()]);
    if (io_.udp_ipv6() && !v6.empty()) targets.push_back(v6[t->addr_rotate % v6.size()]);
    if (targets.empty()) {
        // Reported from the next tick(): this may run inside start() or
        // force_reannounce(), which must not invoke callbacks.
        r.transport = Error(Errc::address_not_available,
                            v4.empty() ? "tracker has no IPv4 address" : "tracker has no IPv6 address");
        r.deadline = now;
        return;
    }
    std::string url_data = udp_url_data(t->parsed);
    std::weak_ptr<int> alive = alive_;
    for (const Endpoint& ep : targets) {
        for (const Hash20& h : announce_hashes()) {
            AnnounceRequest req = make_request(*t, r.event, r.stats);
            req.info_hash = h;
            size_t sub = r.subs.size();
            r.subs.push_back({true, 0, false});
            ++r.pending;
            r.subs[sub].handle = io_.udp().announce(
                ep, req, url_data, now, [this, alive, id, gen, sub](const Error& err, AnnounceResponse resp) {
                    if (alive.expired()) return;
                    SubOutcome o;
                    o.transport = err;
                    o.resp = std::move(resp);
                    on_sub_result(id, gen, sub, std::move(o));
                });
        }
    }
}

void TrackerManager::on_sub_result(u32 id, u64 gen, size_t sub, SubOutcome o) {
    Tracker* t = by_id(id);
    if (!t || !t->round.active || t->round.gen != gen) return;
    Round& r = t->round;
    if (sub >= r.subs.size() || r.subs[sub].done) return;
    r.subs[sub].done = true;
    --r.pending;

    if (o.transport) {
        if (!r.transport) r.transport = o.transport;
    } else if (o.http_status != 0) {
        r.http_status = o.http_status;
    } else if (!o.parse_error.empty()) {
        r.parse_error = o.parse_error;
    } else if (o.resp.failed()) {
        if (r.failure_reason.empty()) r.failure_reason = o.resp.failure_reason;
        if (o.resp.retry_in_minutes) r.retry_in = o.resp.retry_in_minutes;
        r.failure_min_interval = std::max(r.failure_min_interval, o.resp.min_interval);
    } else {
        AnnounceResponse& m = r.merged;
        if (!r.any_success) {
            m.interval = o.resp.interval;
            m.min_interval = o.resp.min_interval;
        } else {
            if (m.interval == 0) m.interval = o.resp.interval;
            if (m.min_interval == 0) m.min_interval = o.resp.min_interval;
        }
        r.any_success = true;
        m.complete = std::max(m.complete, o.resp.complete);
        m.incomplete = std::max(m.incomplete, o.resp.incomplete);
        m.downloaded = std::max(m.downloaded, o.resp.downloaded);
        if (m.tracker_id.empty()) m.tracker_id = o.resp.tracker_id;
        if (m.warning_message.empty()) m.warning_message = o.resp.warning_message;
        if (!m.external_ip) m.external_ip = o.resp.external_ip;
        for (const auto& p : o.resp.peers) {
            if (m.peers.size() >= 2 * kMaxPeersPerResponse) break;
            m.peers.push_back(p);
        }
    }
    if (r.pending == 0 && r.resolve_id == 0) finish_round(id, io_.now());
}

void TrackerManager::schedule_after_success(Tracker& t, const AnnounceResponse& m, TimePoint now) {
    Seconds interval = m.interval > 0 ? Seconds(m.interval) : cfg_.default_interval;
    interval = std::clamp(interval, cfg_.min_interval_floor, cfg_.max_interval);
    Seconds min_iv = m.min_interval > 0 ? Seconds(m.min_interval) : cfg_.default_min_interval;
    min_iv = std::min(min_iv, interval);
    t.interval = interval;
    t.min_interval = min_iv;
    t.min_next = now + min_iv;
    Seconds delay = starving_ ? starving_delay(t) : interval;
    t.next_announce = now + delay;
    if (next_event(t) == Event::completed) t.next_announce = now;  // finished while that announce was in flight
}

void TrackerManager::schedule_after_failure(Tracker& t, std::optional<i64> retry_in, i64 min_interval,
                                            TimePoint now) {
    if (retry_in && *retry_in < 0) {
        t.retry_never = true;
        t.next_announce.reset();
        t.message += " (the tracker asked not to retry)";
        return;
    }
    int shift = std::min(t.fails > 0 ? t.fails - 1 : 0, 20);
    i64 base = cfg_.retry_base.count();
    i64 cap = cfg_.retry_cap.count();
    i64 backoff = base;
    for (int i = 0; i < shift && backoff < cap; ++i) backoff *= 2;
    backoff = std::min(backoff, cap);
    Seconds delay = jittered(Seconds(backoff), 0.2);
    if (min_interval > 0) delay = std::max(delay, Seconds(std::min<i64>(min_interval, cap)));
    if (retry_in) delay = Seconds(std::clamp<i64>(*retry_in * 60, 60, 7 * 24 * 3600));
    t.next_announce = now + delay;
}

void TrackerManager::finish_round(u32 id, TimePoint now) {
    auto idx = index_of(id);
    if (!idx) return;
    Tracker& t = *trackers_[*idx];
    Round r = std::move(t.round);
    t.round = Round{};
    // Anything still outstanding (deadline expiry) is cancelled.
    if (r.resolve_id) io_.cancel_resolve(r.resolve_id);
    for (const auto& s : r.subs) {
        if (s.done) continue;
        if (s.udp)
            io_.udp().cancel(s.handle);
        else
            io_.cancel_http(s.handle);
    }

    if (r.event == Event::stopped) {
        // Saying goodbye: whatever the outcome, the tracker no longer counts
        // us. Keep the last real status for the UI.
        t.started_ok = false;
        if (started_) {
            t.next_announce = now;  // resumed while the goodbye was in flight
        } else {
            t.next_announce.reset();
        }
        mark_dirty(id);
        stopped_round_done();
        flush_notifications();
        return;
    }

    const Millis rtt = std::chrono::duration_cast<Millis>(now - r.started_at);
    const bool report = pool_ && !cfg_.private_torrent;
    t.last_announce = now;
    std::vector<Endpoint> peers;
    std::optional<IpAddress> external_ip;

    if (r.any_success) {
        AnnounceResponse& m = r.merged;
        switch (r.event) {
            case Event::started:
                t.started_ok = true;
                t.announced_as_leecher = !r.complete_at_send;
                break;
            case Event::completed: t.completed_sent = true; break;
            case Event::stopped: break;
            case Event::none:
                if (!r.complete_at_send) t.announced_as_leecher = true;
                break;
        }
        t.fails = 0;
        t.retry_never = false;
        t.state = m.warning_message.empty() ? TrackerState::working : TrackerState::warning;
        t.message = m.warning_message;
        if (m.complete >= 0 || m.incomplete >= 0 || m.downloaded >= 0) t.last_counts = now;
        if (m.complete >= 0) t.seeds = m.complete;
        if (m.incomplete >= 0) t.leechers = m.incomplete;
        if (m.downloaded >= 0) t.downloaded = m.downloaded;
        if (!m.tracker_id.empty()) t.tracker_id = m.tracker_id;
        std::sort(m.peers.begin(), m.peers.end());
        m.peers.erase(std::unique(m.peers.begin(), m.peers.end()), m.peers.end());
        t.peers_last = static_cast<i64>(m.peers.size());
        t.peers_total += m.peers.size();
        t.last_success = now;
        t.last_rtt = rtt;
        schedule_after_success(t, m, now);
        peers = std::move(m.peers);
        external_ip = m.external_ip;
        if (report) pool_->record_success(t.norm, rtt, static_cast<size_t>(t.peers_last), io_.unix_now());
        if (cfg_.mode != AnnounceMode::all_trackers) promote(*idx);
    } else {
        ++t.fails;
        if (!r.failure_reason.empty()) {
            t.state = TrackerState::error;
            t.message = r.failure_reason;
        } else if (r.http_status) {
            t.state = TrackerState::error;
            t.message = describe_http_status(r.http_status);
        } else if (!r.parse_error.empty()) {
            t.state = TrackerState::error;
            t.message = r.parse_error.find("web page") != std::string::npos
                            ? "Tracker sent a web page instead of a tracker response (blocked, or a login/captive page?)"
                            : "Tracker sent an invalid response";
        } else if (r.transport) {
            t.state = r.transport.code == Errc::timed_out ? TrackerState::timed_out : TrackerState::error;
            t.message = describe_error(r.transport, t.parsed.host);
            if (t.protocol == Protocol::udp) {
                ++t.addr_rotate;     // try the next address next time
                t.has_addrs = false;  // and re-resolve
            }
        } else {
            t.state = TrackerState::timed_out;
            t.message = "Tracker did not respond";
            if (t.protocol == Protocol::udp) {
                ++t.addr_rotate;
                t.has_addrs = false;
            }
        }
        schedule_after_failure(t, r.retry_in, r.failure_min_interval, now);
        if (report) pool_->record_failure(t.norm, io_.unix_now());
        MN_DEBUG("tracker", "announce to {} failed: {}", t.url, t.message);
    }
    mark_dirty(id);

    // User callbacks last: they may modify the tracker list (or even destroy us).
    std::weak_ptr<int> alive = alive_;
    if (!peers.empty() && on_peers) {
        size_t index = index_of(id).value_or(SIZE_MAX);
        on_peers(std::move(peers), index);
        if (alive.expired()) return;
    }
    if (external_ip && on_external_ip) {
        on_external_ip(*external_ip);
        if (alive.expired()) return;
    }
    flush_notifications();
}

void TrackerManager::promote(size_t index) {
    // BEP 12: a tracker that works moves to the front of its tier.
    int tier = trackers_[index]->tier;
    size_t first = index;
    while (first > 0 && trackers_[first - 1]->tier == tier) --first;
    if (first == index) return;
    std::rotate(trackers_.begin() + static_cast<std::ptrdiff_t>(first),
                trackers_.begin() + static_cast<std::ptrdiff_t>(index),
                trackers_.begin() + static_cast<std::ptrdiff_t>(index) + 1);
    list_dirty_ = true;
}

void TrackerManager::stopped_round_done() {
    if (stopping_ > 0 && --stopping_ == 0) stopped_notify_ = true;
}

// ---------------------------------------------------------------------------
// Scrape
// ---------------------------------------------------------------------------

void TrackerManager::start_scrape(Tracker& t, TimePoint now) {
    abort_scrape(t);
    auto& s = t.scr;
    s.active = true;
    s.gen = next_gen_++;
    s.deadline = now + cfg_.http_timeout + Millis(5000);
    const u32 id = t.id;
    const u64 gen = s.gen;
    std::weak_ptr<int> alive = alive_;
    mark_dirty(id);
    if (t.protocol != Protocol::udp) {
        Hash20 h = cfg_.info_hashes.id();
        std::string url = build_scrape_url(t.scrape_url, std::span<const Hash20>(&h, 1));
        s.udp = false;
        s.handle = io_.http_get(url, cfg_.http_timeout, [this, alive, id, gen](const Error& err, int status, std::string body) {
            if (alive.expired()) return;
            SubOutcome o;
            ScrapeResponse resp;
            if (err) {
                o.transport = err;
            } else if (status != 200) {
                o.http_status = status;
            } else if (Error pe = parse_scrape_response(as_bytes(body), resp)) {
                o.parse_error = pe.detail.empty() ? "invalid response" : pe.detail;
            }
            on_scrape_result(id, gen, std::move(o), resp);
        });
        return;
    }
    s.udp = true;
    bool fresh = t.has_addrs && now - t.resolved_at < cfg_.dns_ttl;
    if (!fresh) {
        if (auto ip = IpAddress::parse(t.parsed.host)) {
            t.addrs = {Endpoint(ip->unmapped(), t.parsed.port)};
            t.has_addrs = true;
            t.resolved_at = now;
            fresh = true;
        }
    }
    if (fresh) {
        send_udp_scrape(id, gen, now);
        return;
    }
    s.resolve_id = io_.resolve(t.parsed.host, t.parsed.port, [this, alive, id, gen](const Error& err, std::vector<Endpoint> eps) {
        if (alive.expired()) return;
        Tracker* tr = by_id(id);
        if (!tr || !tr->scr.active || tr->scr.gen != gen) return;
        tr->scr.resolve_id = 0;
        if (err || eps.empty()) {
            SubOutcome o;
            o.transport = Error(Errc::dns_failure, err.message());
            on_scrape_result(id, gen, std::move(o), {});
            return;
        }
        for (auto& e : eps) e = Endpoint(e.addr.unmapped(), e.port);
        if (eps.size() > 16) eps.resize(16);
        tr->addrs = std::move(eps);
        tr->has_addrs = true;
        tr->resolved_at = io_.now();
        send_udp_scrape(id, gen, io_.now());
    });
}

void TrackerManager::send_udp_scrape(u32 id, u64 gen, TimePoint now) {
    Tracker* t = by_id(id);
    if (!t || !t->scr.active || t->scr.gen != gen) return;
    std::optional<Endpoint> target;
    for (const auto& e : t->addrs) {
        if ((e.addr.is_v4() && io_.udp_ipv4()) || (e.addr.is_v6() && io_.udp_ipv6())) {
            target = e;
            if (e.addr.is_v4()) break;  // prefer IPv4 for scrape
        }
    }
    if (!target) {
        // Reported from the next tick() (no re-entrant callbacks from scrape()).
        t->scr.pending_error = Error(Errc::address_not_available, "no usable tracker address");
        t->scr.deadline = now;
        return;
    }
    Hash20 h = cfg_.info_hashes.id();
    std::weak_ptr<int> alive = alive_;
    t->scr.handle = io_.udp().scrape(*target, std::span<const Hash20>(&h, 1), now,
                                     [this, alive, id, gen](const Error& err, ScrapeResponse resp) {
                                         if (alive.expired()) return;
                                         SubOutcome o;
                                         o.transport = err;
                                         on_scrape_result(id, gen, std::move(o), resp);
                                     });
}

void TrackerManager::on_scrape_result(u32 id, u64 gen, SubOutcome o, const ScrapeResponse& resp) {
    Tracker* t = by_id(id);
    if (!t || !t->scr.active || t->scr.gen != gen) return;
    t->scr = Tracker::Scrape{};
    TimePoint now = io_.now();
    t->last_scrape = now;
    t->next_scrape = now + jittered(cfg_.scrape_interval, 0.1);
    if (o.transport) {
        t->scrape_message = "Scrape failed: " + describe_error(o.transport, t->parsed.host);
    } else if (o.http_status) {
        if (o.http_status == 404 || o.http_status == 410 || o.http_status == 501) {
            t->scrape_supported = false;
            t->scrape_message = "Tracker does not support scrape (HTTP " + std::to_string(o.http_status) + ")";
        } else {
            t->scrape_message = "Scrape failed: " + describe_http_status(o.http_status);
        }
    } else if (!o.parse_error.empty()) {
        t->scrape_message = "Scrape failed: tracker sent an invalid response";
    } else if (resp.failed()) {
        t->scrape_message = "Scrape refused: " + resp.failure_reason;
    } else if (const ScrapeEntry* e = resp.find(cfg_.info_hashes.id())) {
        t->scrape_message.clear();
        if (e->complete >= 0) t->seeds = e->complete;
        if (e->incomplete >= 0) t->leechers = e->incomplete;
        if (e->downloaded >= 0) t->downloaded = e->downloaded;
        t->last_counts = now;
    } else {
        t->scrape_message = "Tracker does not know this torrent";
    }
    if (resp.min_request_interval > 0) {
        TimePoint earliest = now + Seconds(std::min<i64>(resp.min_request_interval, 24 * 3600));
        if (*t->next_scrape < earliest) t->next_scrape = earliest;
    }
    mark_dirty(id);
    flush_notifications();
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

void TrackerManager::start(TimePoint now) {
    if (started_) return;
    started_ = true;
    for (auto& tp : trackers_) {
        Tracker& t = *tp;
        if (!eligible(t)) continue;
        t.retry_never = false;
        if (!t.round.active) t.next_announce = now;
        if (!t.next_scrape) t.next_scrape = now + Seconds(static_cast<i64>(random_range(20, 90)));
    }
    list_dirty_ = true;
    launch_due(now);
}

void TrackerManager::stop(TimePoint now) {
    if (!started_) return;
    started_ = false;
    starving_since_.reset();
    for (auto& tp : trackers_) {
        Tracker& t = *tp;
        if (t.round.active && t.round.event == Event::stopped) continue;  // already saying goodbye
        abort_round(t);
        if (!cfg_.scrape_when_stopped) abort_scrape(t);
        t.next_announce.reset();
        if (t.started_ok && eligible(t)) {
            ++stopping_;
            start_announce(t, Event::stopped, now);
        } else {
            t.started_ok = false;
            if (t.state == TrackerState::updating) t.state = TrackerState::not_contacted;
        }
    }
    if (stopping_ == 0) stopped_notify_ = true;  // delivered from the next tick()
    list_dirty_ = true;
}

void TrackerManager::set_complete(bool complete, TimePoint now) {
    if (complete_ == complete) return;
    complete_ = complete;
    if (!complete || !started_) return;
    for (auto& tp : trackers_) {
        Tracker& t = *tp;
        if (t.round.active || !eligible(t) || !t.next_announce) continue;
        if (next_event(t) == Event::completed) t.next_announce = now;
    }
    launch_due(now);
}

void TrackerManager::set_starving(bool starving, TimePoint now) {
    if (starving_ == starving) return;
    starving_ = starving;
    starving_since_ = starving ? std::optional<TimePoint>(now) : std::nullopt;
    if (!starving || !started_) return;
    for (auto& tp : trackers_) {
        Tracker& t = *tp;
        if (t.round.active || !t.next_announce || t.retry_never || t.fails > 0) continue;
        TimePoint base = t.last_success.value_or(now);
        TimePoint cand = max_tp(base + starving_delay(t), t.min_next);
        if (cand < *t.next_announce) t.next_announce = max_tp(cand, now);
    }
    launch_due(now);
}

void TrackerManager::set_listen_port(u16 port, TimePoint now) {
    if (cfg_.listen_port == port) return;
    cfg_.listen_port = port;
    if (!started_) return;
    for (auto& tp : trackers_) {
        Tracker& t = *tp;
        if (t.round.active || !t.next_announce || !t.started_ok) continue;
        t.next_announce = max_tp(now, t.min_next);
    }
    launch_due(now);
}

void TrackerManager::force_reannounce(TimePoint now, bool ignore_min_interval, std::optional<size_t> index) {
    if (!started_) return;
    if (index) {
        if (*index >= trackers_.size()) return;
        Tracker& t = *trackers_[*index];
        if (!eligible(t) || t.round.active) return;
        t.retry_never = false;
        t.next_announce = ignore_min_interval ? now : max_tp(now, t.min_next);
        if (now >= *t.next_announce) start_announce(t, next_event(t), now);
        return;
    }
    for (auto& tp : trackers_) {
        Tracker& t = *tp;
        if (!eligible(t) || t.round.active) continue;
        t.retry_never = false;
        t.next_announce = ignore_min_interval ? now : max_tp(now, t.min_next);
    }
    launch_due(now);
}

void TrackerManager::scrape(TimePoint now, std::optional<size_t> index) {
    for (size_t i = 0; i < trackers_.size(); ++i) {
        if (index && *index != i) continue;
        Tracker& t = *trackers_[i];
        if (!eligible(t) || !t.scrape_supported || t.scr.active) continue;
        t.next_scrape = now;
        start_scrape(t, now);
    }
}

void TrackerManager::expire_rounds(TimePoint now) {
    std::weak_ptr<int> alive = alive_;
    std::vector<u32> expired;
    for (const auto& t : trackers_)
        if (t->round.active && now >= t->round.deadline) expired.push_back(t->id);
    for (u32 id : expired) {
        Tracker* t = by_id(id);
        if (!t || !t->round.active) continue;
        if (!t->round.any_success && !t->round.transport && t->round.failure_reason.empty() &&
            !t->round.http_status && t->round.parse_error.empty())
            t->round.transport = Error(Errc::timed_out, "announce deadline");
        finish_round(id, now);
        if (alive.expired()) return;
    }
    std::vector<u32> scrapes;
    for (const auto& t : trackers_)
        if (t->scr.active && now >= t->scr.deadline) scrapes.push_back(t->id);
    for (u32 id : scrapes) {
        Tracker* t = by_id(id);
        if (!t || !t->scr.active) continue;
        u64 gen = t->scr.gen;
        SubOutcome o;
        o.transport = t->scr.pending_error ? t->scr.pending_error : Error(Errc::timed_out, "scrape deadline");
        abort_scrape(*t);
        t->scr.active = true;  // let on_scrape_result accept this generation
        t->scr.gen = gen;
        on_scrape_result(id, gen, std::move(o), {});
        if (alive.expired()) return;
    }
}

void TrackerManager::maybe_auto_add(TimePoint now) {
    if (cfg_.private_torrent || !pool_ || !cfg_.auto_add_trackers || !started_ || !starving_ || !starving_since_)
        return;
    if (now - *starving_since_ < cfg_.auto_add_after) return;
    if (last_auto_add_ && now - *last_auto_add_ < cfg_.auto_add_cooldown) return;
    size_t existing = 0;
    for (const auto& t : trackers_)
        if (t->source == TrackerSource::auto_added) ++existing;
    last_auto_add_ = now;
    if (existing >= cfg_.auto_add_max_total) return;
    size_t want = std::min(cfg_.auto_add_count, cfg_.auto_add_max_total - existing);
    std::vector<std::string> urls = pool_->candidates(want, current_urls(), io_.unix_now());
    auto_add(urls, now);
}

void TrackerManager::tick(TimePoint now) {
    std::weak_ptr<int> alive = alive_;
    expire_rounds(now);
    if (alive.expired()) return;
    launch_due(now);

    const bool scrape_allowed = cfg_.periodic_scrape && (started_ || cfg_.scrape_when_stopped);
    for (auto& tp : trackers_) {
        Tracker& t = *tp;
        if (!scrape_allowed || !eligible(t) || !t.scrape_supported || t.scr.active) continue;
        if (!t.next_scrape) {
            t.next_scrape = now + Seconds(static_cast<i64>(random_range(20, 90)));
            continue;
        }
        if (now < *t.next_scrape) continue;
        // Announces already report swarm sizes: only scrape trackers whose
        // numbers are stale (standby or failing trackers, trackers that send
        // no counts, stopped torrents).
        Seconds fresh = std::max(cfg_.scrape_interval, t.interval + Seconds(120));
        if (t.last_counts && now - *t.last_counts < fresh) {
            t.next_scrape = *t.last_counts + fresh;
            continue;
        }
        start_scrape(t, now);
    }

    maybe_auto_add(now);
    flush_notifications();
}

std::optional<TimePoint> TrackerManager::next_wakeup() const {
    std::optional<TimePoint> best;
    auto consider = [&](TimePoint tp) {
        if (!best || tp < *best) best = tp;
    };
    std::vector<bool> sel = selection();
    for (size_t i = 0; i < trackers_.size(); ++i) {
        const Tracker& t = *trackers_[i];
        if (t.round.active) consider(t.round.deadline);
        if (t.scr.active) consider(t.scr.deadline);
        if (started_ && sel[i] && !t.round.active && t.next_announce && !t.retry_never) consider(*t.next_announce);
        if (cfg_.periodic_scrape && (started_ || cfg_.scrape_when_stopped) && t.next_scrape && !t.scr.active &&
            t.scrape_supported)
            consider(*t.next_scrape);
    }
    if (stopped_notify_ || !dirty_.empty() || list_dirty_) consider(TimePoint::min());
    return best;
}

// ---------------------------------------------------------------------------
// Status
// ---------------------------------------------------------------------------

TrackerStatus TrackerManager::make_status(const Tracker& t, bool standby) const {
    TrackerStatus s;
    s.id = t.id;
    s.url = t.url;
    s.tier = t.tier;
    s.source = t.source;
    s.protocol = t.protocol;
    s.state = t.round.active && t.round.event != Event::stopped ? TrackerState::updating : t.state;
    s.message = t.message;
    s.seeds = t.seeds;
    s.leechers = t.leechers;
    s.downloaded = t.downloaded;
    s.peers_returned_last = t.peers_last;
    s.total_peers_returned = t.peers_total;
    s.fails = t.fails;
    s.last_announce = t.last_announce;
    s.last_success = t.last_success;
    s.next_announce = standby ? std::nullopt : t.next_announce;
    if (t.last_success) s.min_next_announce = t.min_next;
    s.last_response_time = t.last_rtt;
    s.interval = t.interval;
    s.min_interval = t.min_interval;
    s.last_scrape = t.last_scrape;
    s.scrape_message = t.scrape_message;
    s.scrape_supported = t.scrape_supported;
    s.updating = t.round.active;
    s.scraping = t.scr.active;
    s.enabled = t.enabled && t.supported;
    s.standby = standby;
    if (standby && s.state == TrackerState::not_contacted && s.message.empty())
        s.message = "Standby: another tracker in this tier is being used";
    return s;
}

std::vector<TrackerStatus> TrackerManager::status() const {
    std::vector<bool> sel = selection();
    std::vector<TrackerStatus> out;
    out.reserve(trackers_.size());
    for (size_t i = 0; i < trackers_.size(); ++i) {
        const Tracker& t = *trackers_[i];
        bool standby = cfg_.mode != AnnounceMode::all_trackers && eligible(t) && !sel[i];
        out.push_back(make_status(t, standby));
    }
    return out;
}

TrackerStatus TrackerManager::status(size_t index) const {
    if (index >= trackers_.size()) return {};
    std::vector<bool> sel = selection();
    const Tracker& t = *trackers_[index];
    return make_status(t, cfg_.mode != AnnounceMode::all_trackers && eligible(t) && !sel[index]);
}

TrackerSummary TrackerManager::summary() const {
    TrackerSummary s;
    std::string last_error;
    std::optional<TimePoint> last_error_at;
    for (const auto& tp : trackers_) {
        const Tracker& t = *tp;
        ++s.total;
        if (!eligible(t)) continue;
        ++s.enabled;
        s.best_seeds = std::max(s.best_seeds, t.seeds);
        s.best_leechers = std::max(s.best_leechers, t.leechers);
        s.best_downloaded = std::max(s.best_downloaded, t.downloaded);
        if (t.round.active && t.round.event != Event::stopped) ++s.updating;
        if (t.state == TrackerState::working || t.state == TrackerState::warning) {
            ++s.working;
        } else if (t.state == TrackerState::error || t.state == TrackerState::timed_out) {
            ++s.failing;
            if (!last_error_at || (t.last_announce && *t.last_announce > *last_error_at)) {
                last_error = t.message;
                last_error_at = t.last_announce.value_or(TimePoint{});
            }
        }
    }
    s.any_working = s.working > 0;
    if (s.total == 0) {
        s.message = "No trackers: peers can only come from DHT, PEX and local discovery";
    } else if (s.enabled == 0) {
        s.message = "All trackers are disabled or unsupported";
    } else if (s.working > 0) {
        s.message = std::to_string(s.working) + " of " + std::to_string(s.enabled) +
                    (s.enabled == 1 ? " tracker working" : " trackers working");
        if (s.failing > 0) s.message += ", " + std::to_string(s.failing) + " failing";
    } else if (s.failing > 0) {
        if (s.enabled == 1)
            s.message = "The tracker is not working: " + last_error;
        else if (s.failing == s.enabled)
            s.message = "All " + std::to_string(s.enabled) + " trackers are failing (latest: " + last_error + ")";
        else
            s.message = std::to_string(s.failing) + " of " + std::to_string(s.enabled) +
                        " trackers failing (latest: " + last_error + "), the rest not answered yet";
    } else if (s.updating > 0) {
        s.message = "Contacting trackers...";
    } else if (!started_) {
        s.message = "Trackers are not contacted while the torrent is stopped";
    } else {
        s.message = "Trackers not contacted yet";
    }
    return s;
}

}  // namespace mn::tracker
