#include "dht/dht.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <deque>
#include <map>
#include <unordered_map>
#include <unordered_set>

#include "base/bencode.hpp"
#include "base/byte_io.hpp"
#include "base/log.hpp"
#include "base/random.hpp"
#include "dht/krpc.hpp"
#include "dht/lookup.hpp"
#include "dht/node_id.hpp"
#include "dht/peer_store.hpp"
#include "dht/rate_limit.hpp"
#include "dht/routing_table.hpp"
#include "dht/token.hpp"

namespace mn::dht {

namespace {

constexpr size_t kMaxOutstanding = 1024;       // our queries awaiting a reply
constexpr size_t kMaxQueuedLookups = 4096;
constexpr size_t kMaxRouters = 32;
constexpr size_t kMaxSavedNodes = 300;
constexpr size_t kMaxPingQueue = 256;
constexpr size_t kMaxLookupCandidates = 128;
constexpr size_t kMaxLookupQueries = 300;
constexpr size_t kMaxNodesPerReply = 16;       // nodes we take from one response
constexpr size_t kMaintenancePingsPerTick = 2;
constexpr size_t kAddNodePingsPerTick = 4;
constexpr Duration kHousekeepingInterval = std::chrono::seconds(10);
constexpr Duration kRefreshCheckInterval = std::chrono::seconds(5);
constexpr Duration kMinBootstrapBackoff = std::chrono::seconds(5);
constexpr Duration kMaxBootstrapBackoff = std::chrono::minutes(5);
constexpr Duration kContactedGeneration = std::chrono::minutes(10);
constexpr size_t kMaxContactedPerGeneration = 32768;
constexpr Duration kVoteWindow = std::chrono::minutes(30);
constexpr size_t kMaxVoters = 256;
constexpr u32 kMinVotes = 10;
constexpr size_t kMaxSourcesTracked = 4096;

enum class Purpose : u8 { lookup, maintenance, add_node, announce };

struct Request {
    Endpoint to;
    NodeId expected{};
    bool id_known = false;
    Method method = Method::ping;
    Purpose purpose = Purpose::maintenance;
    bool slow = false;
    TimePoint sent{};
    u64 lookup = 0;
};

struct Pending {
    enum class Kind : u8 { peers, done, external_ip };
    Kind kind = Kind::peers;
    u64 lookup = 0;
    std::vector<Endpoint> peers;
    LookupResult result;
    IpAddress ip;
};

// Transaction ids: 4 bytes from the OS CSPRNG, fetched in batches.
class TidSource {
public:
    u32 next() {
        if (pos_ + 4 > buf_.size()) {
            random_bytes(MutByteSpan(buf_.data(), buf_.size()));
            pos_ = 0;
        }
        const u32 v = load_be32(buf_.data() + pos_);
        pos_ += 4;
        return v;
    }

private:
    std::array<u8, 1024> buf_{};
    size_t pos_ = 1024;
};

// IPs we sent something to recently (two generations of >= 10 minutes each),
// to tell solicited from unsolicited incoming queries.
class RecentIps {
public:
    void insert(const IpAddress& ip, TimePoint now) {
        rotate(now);
        if (cur_.size() >= kMaxContactedPerGeneration) {
            prev_ = std::move(cur_);
            cur_.clear();
            since_ = now;
        }
        cur_.insert(key(ip));
    }
    bool contains(const IpAddress& ip, TimePoint now) {
        rotate(now);
        const u64 k = key(ip);
        return cur_.count(k) != 0 || prev_.count(k) != 0;
    }

private:
    static u64 key(const IpAddress& ip) { return static_cast<u64>(std::hash<IpAddress>()(ip)); }
    void rotate(TimePoint now) {
        if (!started_) {
            started_ = true;
            since_ = now;
        }
        if (now - since_ >= kContactedGeneration) {
            prev_ = std::move(cur_);
            cur_.clear();
            since_ = now;
        }
    }
    std::unordered_set<u64> cur_, prev_;
    TimePoint since_{};
    bool started_ = false;
};

void count_method(MethodCounts& c, Method m) {
    switch (m) {
        case Method::ping: ++c.ping; break;
        case Method::find_node: ++c.find_node; break;
        case Method::get_peers: ++c.get_peers; break;
        case Method::announce_peer: ++c.announce_peer; break;
        case Method::unknown: ++c.other; break;
    }
}

Config sanitize(Config c) {
    if (c.bucket_size == 0) c.bucket_size = 8;
    if (c.lookup_alpha == 0) c.lookup_alpha = 1;
    if (c.max_active_lookups == 0) c.max_active_lookups = 1;
    if (c.max_queries_per_second < 1) c.max_queries_per_second = 1;
    if (c.max_responses_per_second < 1) c.max_responses_per_second = 1;
    if (c.max_queries_per_source < 1) c.max_queries_per_source = 1;
    if (c.slow_query_timeout <= Duration::zero()) c.slow_query_timeout = std::chrono::seconds(2);
    if (c.query_timeout < c.slow_query_timeout) c.query_timeout = c.slow_query_timeout;
    if (c.client_version.size() > 16) c.client_version.resize(16);
    return c;
}

RoutingConfig routing_config(const Config& c) {
    RoutingConfig r;
    r.bucket_size = c.bucket_size;
    r.extended = c.extended_routing_table;
    r.restrict_ips = c.restrict_routing_ips;
    r.enforce_node_id = c.enforce_node_id;
    return r;
}

PeerStoreLimits store_limits(const Config& c) {
    PeerStoreLimits l;
    l.max_torrents = c.max_stored_torrents;
    l.max_peers_per_torrent = c.max_peers_per_torrent;
    l.max_total_peers = c.max_stored_peers;
    l.peer_ttl = c.peer_ttl;
    return l;
}

const char* family_name(IpAddress::Family f) { return f == IpAddress::Family::v4 ? "IPv4" : "IPv6"; }

// Remote text for the log: printable ASCII only.
std::string printable(std::string_view s) {
    std::string out(s.substr(0, 100));
    for (char& c : out)
        if (c < 0x20 || c > 0x7e) c = '?';
    return out;
}

}  // namespace

struct Node::Impl {
    Impl(Config c, SendFn s, const NodeId& id)
        : cfg(sanitize(std::move(c))),
          send_fn(std::move(s)),
          self(id.is_zero() ? random_node_id() : id),
          table(self, routing_config(cfg)),
          store(store_limits(cfg)),
          out_budget(cfg.max_queries_per_second, cfg.max_queries_per_second),
          resp_budget(cfg.max_responses_per_second, cfg.max_responses_per_second),
          sources(static_cast<u32>(cfg.max_queries_per_source), cfg.source_block_time, kMaxSourcesTracked) {}

    Config cfg;
    SendFn send_fn;
    NodeId self;
    RoutingTable table;
    TokenManager tokens;
    PeerStore store;
    TokenBucket out_budget;
    TokenBucket resp_budget;
    SourceLimiter sources;
    TidSource tids;
    RecentIps contacted;

    std::unordered_map<u32, Request> requests;
    std::map<u64, std::unique_ptr<Lookup>> lookups;
    std::deque<u64> queue;  // user lookups waiting for a slot
    size_t active_user = 0;
    u64 next_lookup_id = 1;
    u64 bootstrap_id = 0;
    u64 refresh_id = 0;

    std::vector<Endpoint> routers;
    std::vector<NodeInfo> saved;
    std::deque<Endpoint> ping_queue;
    std::deque<Pending> pending;
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);

    std::optional<IpAddress> external_ip;
    std::function<void(const IpAddress&)> on_external_ip;
    const Node* other = nullptr;
    std::unordered_set<IpAddress> voters;
    std::vector<std::pair<IpAddress, u32>> votes;
    TimePoint vote_epoch{};
    bool vote_started = false;

    Stats st;
    TimePoint now_{};
    TimePoint next_bootstrap{};
    TimePoint next_refresh{};
    TimePoint next_housekeeping{};
    Duration bootstrap_backoff = kMinBootstrapBackoff;
    static constexpr size_t kSizeSamples = 31;
    std::vector<double> size_samples;  // ring of per-lookup network size estimates
    size_t size_sample_next = 0;
    bool was_bootstrapped = false;

    // ---- sending ------------------------------------------------------------

    void transmit(const Endpoint& to, const std::string& bytes) {
        ++st.packets_out;
        st.bytes_out += bytes.size();
        // Anything we send (a reply too) may open a NAT pinhole for that IP.
        contacted.insert(to.addr, now_);
        if (send_fn) send_fn(to, as_bytes(bytes));
    }

    // Sends a query and records it. Returns the transaction id, or 0 when the
    // outgoing budget (or the outstanding-query cap) says not now.
    u32 send_query(Message& q, Request req, bool force) {
        if (requests.size() >= (force ? 2 * kMaxOutstanding : kMaxOutstanding)) {
            ++st.queries_deferred;
            return 0;
        }
        if (!out_budget.try_take(now_) && !force) {
            ++st.queries_deferred;
            return 0;
        }
        u32 tid;
        do tid = tids.next();
        while (tid == 0 || requests.count(tid));
        q.type = MessageType::query;
        q.tid.assign(4, '\0');
        store_be32(reinterpret_cast<u8*>(q.tid.data()), tid);
        q.has_id = true;
        q.id = self;
        q.version = cfg.client_version;
        q.read_only = cfg.read_only;
        req.sent = now_;
        req.method = q.method;
        const Endpoint to = req.to;
        requests.emplace(tid, std::move(req));
        count_method(st.queries_out, q.method);
        transmit(to, encode_message(q));
        return tid;
    }

    bool send_ping(const Endpoint& to, const NodeId* id, Purpose purpose) {
        Message q;
        q.method = Method::ping;
        Request r;
        r.to = to;
        if (id) {
            r.expected = *id;
            r.id_known = true;
        }
        r.purpose = purpose;
        return send_query(q, std::move(r), false) != 0;
    }

    void respond(const Endpoint& to, Message& r) {
        r.type = MessageType::response;
        r.has_id = true;
        r.id = self;
        r.version = cfg.client_version;
        r.ip = to;  // BEP 42: tell the querier its external address
        ++st.responses_out;
        transmit(to, encode_message(r));
    }

    void send_error(const Endpoint& to, const std::string& tid, int code, const char* text) {
        Message e;
        e.type = MessageType::error;
        e.tid = tid;
        e.error_code = code;
        e.error_message = text;
        e.version = cfg.client_version;
        e.ip = to;
        ++st.errors_out;
        transmit(to, encode_message(e));
    }

    bool is_router(const Endpoint& ep) const { return std::find(routers.begin(), routers.end(), ep) != routers.end(); }

    // ---- incoming -------------------------------------------------------------

    bool on_packet(const Endpoint& from, ByteSpan data) {
        if (data.empty() || data[0] != 'd') return false;
        // IPv4-mapped sources belong to the IPv4 node: let the engine route them.
        if (from.addr.family() != cfg.family || from.addr.is_v4_mapped()) return false;
        Message m;
        if (!parse_message(data, m)) {
            ++st.dropped_malformed;
            return false;
        }
        ++st.packets_in;
        st.bytes_in += data.size();
        if (!usable_endpoint(from, cfg.family)) {
            ++st.dropped_malformed;  // port 0, broadcast, ...
            return true;
        }
        if (m.type == MessageType::query) handle_query(from, m);
        else handle_reply(from, m);
        return true;
    }

    void fill_nodes(Message& r, const Message& q) {
        bool want4 = q.want_v4, want6 = q.want_v6;
        if (!want4 && !want6) {
            want4 = cfg.family == IpAddress::Family::v4;
            want6 = !want4;
        }
        const bool own_is_v4 = cfg.family == IpAddress::Family::v4;
        auto own = [&]() { return table.closest(q.target, cfg.bucket_size, RoutingTable::Filter::confirmed); };
        auto foreign = [&]() {
            std::vector<NodeInfo> v;
            if (other)
                for (auto& [id, ep] : other->closest_nodes(q.target, cfg.bucket_size)) v.push_back(NodeInfo{id, ep});
            return v;
        };
        if (want4) {
            r.nodes = own_is_v4 ? own() : foreign();
            r.nodes_present = true;
        }
        if (want6) {
            r.nodes6 = own_is_v4 ? foreign() : own();
            r.nodes6_present = true;
        }
    }

    void handle_query(const Endpoint& from, const Message& m) {
        count_method(st.queries_in, m.method);
        if (m.has_id && m.id == self) return;  // our own query reflected back, or a spoof

        ++st.incoming_queries_seen;
        st.last_incoming_query = now_;
        if (!contacted.contains(from.addr, now_)) {
            ++st.unsolicited_queries_seen;
            st.last_unsolicited_query = now_;
        }

        if (cfg.read_only) return;  // BEP 43: read-only nodes do not answer
        if (!sources.allow(from.addr, now_) || !resp_budget.try_take(now_)) {
            ++st.dropped_rate_limited;
            return;
        }
        if (!m.has_id) {
            send_error(from, m.tid, errcode::protocol, "missing or invalid id");
            return;
        }
        // BEP 43: queries flagged read-only must not put the sender in our table.
        if (!m.read_only) table.heard_from(m.id, from, RoutingTable::Contact::query, now_);

        Message r;
        r.tid = m.tid;
        switch (m.method) {
            case Method::ping:
                respond(from, r);
                return;
            case Method::find_node:
                if (!m.has_target) return send_error(from, m.tid, errcode::protocol, "missing or invalid target");
                fill_nodes(r, m);
                respond(from, r);
                return;
            case Method::get_peers: {
                if (!m.has_target) return send_error(from, m.tid, errcode::protocol, "missing or invalid info_hash");
                r.token = tokens.make(from.addr, m.target);
                // Keep the datagram under ~1400 bytes: values + filters + nodes.
                const bool v4 = cfg.family == IpAddress::Family::v4;
                ScrapeBloom seeds, downloaders;
                const bool scrape = m.scrape && store.scrape(m.target, seeds, downloaders);
                const size_t max_values = v4 ? (scrape ? 50 : 100) : (scrape ? 20 : 40);
                r.values = store.get(m.target, max_values, m.noseed);
                r.values_present = !r.values.empty();
                if (scrape) {
                    r.bf_seeds = seeds;
                    r.bf_peers = downloaders;
                }
                fill_nodes(r, m);
                respond(from, r);
                return;
            }
            case Method::announce_peer: {
                if (!m.has_target) return send_error(from, m.tid, errcode::protocol, "missing or invalid info_hash");
                if (!tokens.check(m.token, from.addr, m.target))
                    return send_error(from, m.tid, errcode::protocol, "bad token");
                if (!m.implied_port && !m.has_port)
                    return send_error(from, m.tid, errcode::protocol, "missing or invalid port");
                const u16 port = m.implied_port ? from.port : m.port;
                if (store.announce(m.target, Endpoint(from.addr, port), m.seed, now_)) ++st.announces_stored;
                respond(from, r);
                return;
            }
            case Method::unknown:
                return send_error(from, m.tid, errcode::method_unknown, "method unknown");
        }
    }

    void handle_reply(const Endpoint& from, const Message& m) {
        if (m.tid.size() != 4) {
            ++st.dropped_unexpected;
            MN_TRACE("dht", "reply with {}-byte transaction id from {}", m.tid.size(), from.to_string());
            return;
        }
        const u32 tid = load_be32(reinterpret_cast<const u8*>(m.tid.data()));
        auto it = requests.find(tid);
        if (it == requests.end() || it->second.to != from) {
            ++st.dropped_unexpected;  // late, duplicate or spoofed
            MN_TRACE("dht", "unexpected {} from {}", m.type == MessageType::error ? "error" : "reply",
                     from.to_string());
            return;
        }
        Request req = std::move(it->second);
        requests.erase(it);

        if (m.type == MessageType::error) {
            ++st.errors_in;
            MN_DEBUG("dht", "{} replied to {} with error {} \"{}\"", from.to_string(), method_name(req.method),
                     m.error_code, printable(m.error_message));
            request_failed(req, false, true);
            return;
        }
        if (!m.has_id || m.id == self) {
            ++st.dropped_unexpected;
            MN_TRACE("dht", "reply from {} {}", from.to_string(), m.has_id ? "claims our own id" : "has no valid id");
            request_failed(req, false, true);
            return;
        }
        ++st.responses_in;
        if (m.ip && cfg.learn_external_ip) vote(m.ip->addr, from.addr);
        if (!is_router(from)) table.heard_from(m.id, from, RoutingTable::Contact::response, now_, now_ - req.sent);
        if (req.purpose == Purpose::lookup) lookup_reply(req, from, m);
    }

    void request_failed(const Request& req, bool timeout, bool drive_now) {
        if (timeout) {
            ++st.timeouts;
            if (req.id_known) table.node_failed(req.expected, req.to, now_);
        }
        if (req.purpose != Purpose::lookup) return;
        auto it = lookups.find(req.lookup);
        if (it == lookups.end() || it->second->finished) return;
        Lookup& l = *it->second;
        Candidate* c = l.find(req.to);
        if (c && c->state == CandidateState::in_flight) c->state = CandidateState::failed;
        if (drive_now) drive(l);
    }

    // ---- lookups ------------------------------------------------------------

    bool plausible_node(const NodeInfo& n, const Endpoint& source) const {
        if (n.id == self || !usable_endpoint(n.ep, cfg.family)) return false;
        // A public node handing out private addresses is pointing at its own LAN.
        if (source.addr.is_global() && !n.ep.addr.is_global()) return false;
        if (cfg.enforce_node_id && !bep42_verify(n.id, n.ep.addr)) return false;
        return true;
    }

    void lookup_reply(const Request& req, const Endpoint& from, const Message& m) {
        auto it = lookups.find(req.lookup);
        if (it == lookups.end() || it->second->finished) return;
        Lookup& l = *it->second;
        Candidate* c = l.find(from);
        if (!c || c->state != CandidateState::in_flight) return;
        c->state = CandidateState::responded;
        if (!m.token.empty()) c->token = m.token;
        const bool update = !c->id_known || c->id != m.id;
        ++l.responses;
        if (update) l.update_id(from, m.id);  // invalidates c

        const auto& nodes = cfg.family == IpAddress::Family::v4 ? m.nodes : m.nodes6;
        size_t taken = 0;
        for (const NodeInfo& n : nodes) {
            if (taken >= kMaxNodesPerReply) break;
            if (plausible_node(n, from) && l.add(n)) ++taken;
        }

        if (l.kind == LookupKind::get_peers) {
            if (!m.values.empty()) {
                std::vector<Endpoint> valid;
                valid.reserve(m.values.size());
                for (const Endpoint& v : m.values) {
                    if (!usable_endpoint(v, cfg.family)) continue;
                    if (from.addr.is_global() && !v.addr.is_global()) continue;
                    valid.push_back(v);
                }
                std::vector<Endpoint> fresh = l.add_peers(valid);
                if (!fresh.empty() && !l.internal) {
                    Pending p;
                    p.kind = Pending::Kind::peers;
                    p.lookup = l.id;
                    p.peers = std::move(fresh);
                    pending.push_back(std::move(p));
                }
            }
            if (m.bf_seeds || m.bf_peers) {
                if (m.bf_seeds) l.bf_seeds.merge(*m.bf_seeds);
                if (m.bf_peers) l.bf_peers.merge(*m.bf_peers);
                ++l.scrape_responses;
            }
        }
        drive(l);
    }

    bool send_lookup_query(Lookup& l, Candidate& c) {
        Message q;
        q.method = l.kind == LookupKind::get_peers ? Method::get_peers : Method::find_node;
        q.has_target = true;
        q.target = l.target;
        if (l.kind == LookupKind::get_peers) {
            q.scrape = l.announce.scrape;
            q.noseed = l.announce.seed;
        }
        Request r;
        r.to = c.ep;
        r.expected = c.id;
        r.id_known = c.id_known;
        r.purpose = Purpose::lookup;
        r.lookup = l.id;
        if (!send_query(q, std::move(r), false)) return false;
        c.state = CandidateState::in_flight;
        c.slow = false;
        ++l.queries_sent;
        return true;
    }

    // Sends what can be sent; finishes the lookup when the k closest live
    // candidates have answered and nothing closer is still pending. May
    // destroy `l` (internal lookups): callers must not touch it afterwards.
    void drive(Lookup& l) {
        if (l.finished || !l.started) return;
        if (now_ - l.started_at >= cfg.max_lookup_time) return finish(l, true);

        size_t active = 0;
        for (const Candidate& c : l.initial())
            if (c.state == CandidateState::in_flight && !c.slow) ++active;
        for (const Candidate& c : l.sorted())
            if (c.state == CandidateState::in_flight && !c.slow) ++active;

        bool waiting = false, blocked = false;
        for (Candidate& c : l.initial()) {
            if (c.state == CandidateState::fresh) {
                waiting = true;
                if (!blocked && l.queries_sent < kMaxLookupQueries) {
                    if (send_lookup_query(l, c)) ++active;
                    else blocked = true;
                }
            } else if (c.state == CandidateState::in_flight && !c.slow) {
                waiting = true;
            }
        }
        size_t responded = 0;
        for (Candidate& c : l.sorted()) {
            if (responded >= l.k) break;
            switch (c.state) {
                case CandidateState::responded: ++responded; break;
                case CandidateState::failed: break;
                case CandidateState::in_flight:
                    if (!c.slow) waiting = true;
                    break;
                case CandidateState::fresh:
                    if (l.queries_sent >= kMaxLookupQueries) break;
                    waiting = true;
                    if (!blocked && active < cfg.lookup_alpha) {
                        if (send_lookup_query(l, c)) ++active;
                        else blocked = true;
                    }
                    break;
            }
        }
        if (!waiting) finish(l, false);
    }

    size_t send_announces(Lookup& l) {
        size_t sent = 0;
        for (const Candidate& c : l.sorted()) {
            if (sent >= l.k) break;
            if (c.state != CandidateState::responded || c.token.empty()) continue;
            Message q;
            q.method = Method::announce_peer;
            q.has_target = true;
            q.target = l.target;
            q.token = c.token;
            q.has_port = true;
            // Some implementations require "port" even with implied_port.
            q.port = l.announce.port != 0 ? l.announce.port : u16{1};
            q.implied_port = l.announce.implied_port;
            q.seed = l.announce.seed;
            Request r;
            r.to = c.ep;
            r.expected = c.id;
            r.id_known = true;
            r.purpose = Purpose::announce;
            if (send_query(q, std::move(r), true)) ++sent;
        }
        return sent;
    }

    void update_size_estimate(const Lookup& l) {
        // The i-th closest of N uniformly random ids lies at about i/N of the
        // id space, so each of the k closest responders gives an estimate
        // i/d_i. Sybil/crawler nodes answer with ids right next to any target
        // (absurdly large estimates), so take the median per lookup, and
        // report the median over recent lookups.
        std::vector<double> per_rank;
        per_rank.reserve(l.k);
        for (const Candidate& c : l.sorted()) {
            if (c.state != CandidateState::responded || !c.id_known) continue;
            const double d = normalized_distance(c.id, l.target);
            per_rank.push_back(d > 0 ? static_cast<double>(per_rank.size() + 1) / d : 1e18);
            if (per_rank.size() == l.k) break;
        }
        if (per_rank.size() < l.k) return;
        std::nth_element(per_rank.begin(), per_rank.begin() + static_cast<std::ptrdiff_t>(per_rank.size() / 2),
                         per_rank.end());
        const double est = std::min(per_rank[per_rank.size() / 2], 1e12);
        if (size_samples.size() < kSizeSamples) size_samples.push_back(est);
        else size_samples[size_sample_next] = est;
        size_sample_next = (size_sample_next + 1) % kSizeSamples;
    }

    u64 dht_size_estimate() const {
        if (size_samples.empty()) return table.size_estimate();
        std::vector<double> v = size_samples;
        std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2), v.end());
        return static_cast<u64>(std::llround(v[v.size() / 2]));
    }

    void finish(Lookup& l, bool timed_out) {
        l.finished = true;
        LookupResult res;
        res.id = l.id;
        res.info_hash = l.target;
        res.nodes_queried = l.queries_sent;
        res.responses = l.responses;
        res.failures = l.queries_sent - std::min(l.queries_sent, l.responses);  // errors, timeouts, still pending
        res.peers_found = l.peer_count();
        res.scrape_responses = l.scrape_responses;
        if (l.scrape_responses) {
            res.scrape_seeds = static_cast<u64>(std::llround(l.bf_seeds.estimate()));
            res.scrape_peers = static_cast<u64>(std::llround(l.bf_peers.estimate()));
        }
        res.timed_out = timed_out;
        res.no_nodes = l.queries_sent == 0;
        res.elapsed = now_ - l.started_at;
        if (l.kind == LookupKind::get_peers && l.announce.announce) res.announced_to = send_announces(l);
        update_size_estimate(l);
        // Outstanding queries stay in `requests`: late replies still feed the
        // routing table, and are ignored by the (finished) lookup.
        const u64 id = l.id;
        if (l.internal) {
            const LookupKind kind = l.kind;
            lookups.erase(id);  // destroys l
            internal_done(kind, res);
            return;
        }
        if (active_user) --active_user;
        Pending p;
        p.kind = Pending::Kind::done;
        p.lookup = id;
        p.result = res;
        pending.push_back(std::move(p));
    }

    void internal_done(LookupKind kind, const LookupResult& res) {
        if (kind == LookupKind::bootstrap) {
            bootstrap_id = 0;
            const size_t n = table.size();
            if (n >= cfg.bucket_size) saved.clear();
            MN_DEBUG("dht", "{} bootstrap lookup done: {} queries, {} responses, {} nodes in table",
                     family_name(cfg.family), res.nodes_queried, res.responses, n);
        } else if (kind == LookupKind::refresh) {
            refresh_id = 0;
        }
    }

    void start(Lookup& l) {
        l.started = true;
        l.started_at = now_;
        if (!l.internal) ++active_user;
        for (const NodeInfo& n : table.closest(l.target, 2 * cfg.bucket_size, RoutingTable::Filter::alive)) l.add(n);
        if (l.kind == LookupKind::bootstrap || l.sorted().size() < cfg.bucket_size) {
            for (const NodeInfo& n : saved) l.add(n);
            for (const Endpoint& r : routers) l.add_initial(r);
        }
        drive(l);
    }

    Lookup& new_lookup(LookupKind kind, const NodeId& target, bool internal) {
        const u64 id = next_lookup_id++;
        auto l = std::make_unique<Lookup>(id, kind, target, cfg.bucket_size, kMaxLookupCandidates,
                                          cfg.restrict_search_ips);
        l->internal = internal;
        l->created = now_;
        Lookup& ref = *l;
        lookups.emplace(id, std::move(l));
        return ref;
    }

    void start_queued() {
        while (active_user < cfg.max_active_lookups && !queue.empty()) {
            const u64 id = queue.front();
            queue.pop_front();
            auto it = lookups.find(id);
            if (it == lookups.end() || it->second->started) continue;
            start(*it->second);
        }
    }

    void drive_all() {
        std::vector<u64> ids;
        ids.reserve(lookups.size());
        for (const auto& [id, l] : lookups)
            if (l->started && !l->finished) ids.push_back(id);
        for (u64 id : ids) {
            auto it = lookups.find(id);
            if (it != lookups.end()) drive(*it->second);
        }
    }

    // A self-lookup: finds our neighbours and fills the routing table.
    void start_bootstrap() {
        if (bootstrap_id) return;
        if (routers.empty() && saved.empty() && table.size() == 0) return;
        Lookup& l = new_lookup(LookupKind::bootstrap, self, true);
        bootstrap_id = l.id;
        start(l);
    }

    void maybe_bootstrap() {
        if (bootstrap_id) return;
        if (table.counts(now_).good >= cfg.bucket_size) {
            bootstrap_backoff = kMinBootstrapBackoff;
            return;
        }
        if (now_ < next_bootstrap) return;
        next_bootstrap = now_ + bootstrap_backoff;
        bootstrap_backoff = std::min<Duration>(bootstrap_backoff * 2, kMaxBootstrapBackoff);
        start_bootstrap();
    }

    void maybe_refresh() {
        if (refresh_id || bootstrap_id || table.size() == 0 || now_ < next_refresh) return;
        next_refresh = now_ + kRefreshCheckInterval;
        auto bucket = table.bucket_to_refresh(now_);
        if (!bucket) return;
        table.mark_refreshed(*bucket, now_);
        Lookup& l = new_lookup(LookupKind::refresh, table.refresh_target(*bucket), true);
        refresh_id = l.id;
        start(l);
    }

    void maintenance() {
        const double reserve = out_budget.burst() * 0.25;
        for (size_t i = 0; i < kMaintenancePingsPerTick; ++i) {
            if (out_budget.available(now_) <= reserve) return;
            auto e = table.next_ping(now_);
            if (!e) break;
            if (!send_ping(e->ep, &e->id, Purpose::maintenance)) return;
            table.mark_pinged(e->id, now_);
        }
        for (size_t i = 0; i < kAddNodePingsPerTick && !ping_queue.empty(); ++i) {
            if (out_budget.available(now_) <= reserve) return;
            const Endpoint ep = ping_queue.front();
            ping_queue.pop_front();
            send_ping(ep, nullptr, Purpose::add_node);
        }
    }

    void expire_requests() {
        std::vector<Request> expired;
        for (auto it = requests.begin(); it != requests.end();) {
            Request& r = it->second;
            const Duration age = now_ - r.sent;
            if (age >= cfg.query_timeout) {
                expired.push_back(std::move(r));
                it = requests.erase(it);
                continue;
            }
            if (!r.slow && age >= cfg.slow_query_timeout) {
                r.slow = true;
                if (r.purpose == Purpose::lookup) {
                    auto l = lookups.find(r.lookup);
                    if (l != lookups.end()) {
                        Candidate* c = l->second->find(r.to);
                        if (c && c->state == CandidateState::in_flight) c->slow = true;
                    }
                }
            }
            ++it;
        }
        for (const Request& r : expired) request_failed(r, true, false);
    }

    // ---- external address (BEP 42) -------------------------------------------

    void vote(const IpAddress& reported, const IpAddress& voter) {
        if (reported.family() != cfg.family || !reported.is_global() || !voter.is_global()) return;
        if (!vote_started) {
            vote_started = true;
            vote_epoch = now_;
        }
        if (voters.size() >= kMaxVoters || !voters.insert(voter).second) return;
        auto it = std::find_if(votes.begin(), votes.end(), [&](const auto& v) { return v.first == reported; });
        if (it == votes.end()) votes.emplace_back(reported, 1u);
        else ++it->second;
        auto best = std::max_element(votes.begin(), votes.end(),
                                     [](const auto& a, const auto& b) { return a.second < b.second; });
        if (best->second < kMinVotes || u64(best->second) * 3 <= u64(voters.size()) * 2) return;
        if (!external_ip || *external_ip != best->first) apply_external_ip(best->first, true);
    }

    void apply_external_ip(const IpAddress& ip, bool learned) {
        if (ip.family() != cfg.family || !ip.is_global()) return;
        const bool changed = !external_ip || *external_ip != ip;
        external_ip = ip;
        if (changed) MN_INFO("dht", "{} external address {}", family_name(cfg.family), ip.to_string());
        if (!bep42_id_matches(self, ip)) change_id(bep42_node_id(ip));
        if (changed && learned && on_external_ip) {
            Pending p;
            p.kind = Pending::Kind::external_ip;
            p.ip = ip;
            pending.push_back(std::move(p));
        }
    }

    void change_id(const NodeId& id) {
        if (id == self || id.is_zero()) return;
        std::vector<NodeEntry> all = table.entries(true);
        std::stable_sort(all.begin(), all.end(), [&](const NodeEntry& a, const NodeEntry& b) {
            return a.good(now_) && !b.good(now_);
        });
        MN_INFO("dht", "{} node id {} -> {}", family_name(cfg.family), self.hex(), id.hex());
        self = id;
        table = RoutingTable(self, routing_config(cfg));
        for (const NodeEntry& e : all) table.restore(e, now_);
        next_refresh = now_;
        if (table.size() > 0) start_bootstrap();  // refill the buckets around the new id
    }

    // ---- callbacks ----------------------------------------------------------

    void dispatch() {
        const std::shared_ptr<bool> guard = alive;
        while (!pending.empty()) {
            Pending p = std::move(pending.front());
            pending.pop_front();
            switch (p.kind) {
                case Pending::Kind::peers: {
                    auto it = lookups.find(p.lookup);
                    if (it == lookups.end() || !it->second->on_peers) continue;
                    PeersFn fn = it->second->on_peers;
                    fn(p.peers);
                    break;
                }
                case Pending::Kind::done: {
                    auto it = lookups.find(p.lookup);
                    if (it == lookups.end()) continue;
                    DoneFn fn = std::move(it->second->on_done);
                    lookups.erase(it);
                    if (fn) fn(p.result);
                    break;
                }
                case Pending::Kind::external_ip: {
                    if (!on_external_ip) continue;
                    auto fn = on_external_ip;
                    fn(p.ip);
                    break;
                }
            }
            if (!*guard) return;  // the Node was destroyed by the callback
        }
    }

    void housekeeping() {
        if (now_ < next_housekeeping) return;
        next_housekeeping = now_ + kHousekeepingInterval;
        store.expire(now_);
        sources.prune(now_);
        if (vote_started && now_ - vote_epoch >= kVoteWindow) {
            voters.clear();
            votes.clear();
            vote_epoch = now_;
        }
        const bool ready = table.counts(now_).good > 0;
        if (ready != was_bootstrapped) {
            was_bootstrapped = ready;
            MN_INFO("dht", "{} DHT {}: {} nodes", family_name(cfg.family), ready ? "ready" : "lost all good nodes",
                    table.size());
        }
    }
};

// ---- Node -------------------------------------------------------------------

Node::Node(Config cfg, SendFn send, Hash20 initial_id)
    : impl_(std::make_unique<Impl>(std::move(cfg), std::move(send), initial_id)) {}

Node::~Node() {
    if (impl_) *impl_->alive = false;
}

bool Node::on_packet(const Endpoint& from, ByteSpan data, TimePoint now) {
    Impl& d = *impl_;
    d.now_ = now;
    const bool ours = d.on_packet(from, data);
    if (!ours) return false;
    d.start_queued();
    d.dispatch();  // may destroy *this
    return true;
}

void Node::tick(TimePoint now) {
    Impl& d = *impl_;
    d.now_ = now;
    d.tokens.tick(now);
    d.expire_requests();
    d.housekeeping();
    d.maybe_bootstrap();
    d.maybe_refresh();
    d.maintenance();
    d.start_queued();
    d.drive_all();
    d.dispatch();  // may destroy *this
}

void Node::bootstrap(std::vector<Endpoint> nodes, TimePoint now) {
    Impl& d = *impl_;
    d.now_ = now;
    for (const Endpoint& ep : nodes) {
        if (d.routers.size() >= kMaxRouters) break;
        if (usable_endpoint(ep, d.cfg.family) && !d.is_router(ep)) d.routers.push_back(ep);
    }
    d.bootstrap_backoff = kMinBootstrapBackoff;
    d.next_bootstrap = now + d.bootstrap_backoff;
    d.start_bootstrap();
}

void Node::add_node(const Endpoint& ep, TimePoint now) {
    Impl& d = *impl_;
    d.now_ = now;
    if (!usable_endpoint(ep, d.cfg.family) || d.is_router(ep)) return;
    if (d.ping_queue.size() >= kMaxPingQueue) return;
    if (std::find(d.ping_queue.begin(), d.ping_queue.end(), ep) != d.ping_queue.end()) return;
    d.ping_queue.push_back(ep);
}

u64 Node::get_peers(const Hash20& info_hash, TimePoint now, PeersFn on_peers, DoneFn on_done,
                    AnnounceOptions announce) {
    Impl& d = *impl_;
    d.now_ = now;
    if (announce.announce && announce.port == 0 && !announce.implied_port) announce.announce = false;
    Lookup& l = d.new_lookup(LookupKind::get_peers, info_hash, false);
    l.announce = announce;
    l.on_peers = std::move(on_peers);
    l.on_done = std::move(on_done);
    const u64 id = l.id;
    if (d.queue.size() >= kMaxQueuedLookups) {
        // Overloaded: fail it (delivered from the next tick, never re-entrantly).
        l.started = true;
        l.finished = true;
        Pending p;
        p.kind = Pending::Kind::done;
        p.lookup = id;
        p.result.id = id;
        p.result.info_hash = info_hash;
        p.result.no_nodes = true;
        d.pending.push_back(std::move(p));
        return id;
    }
    d.queue.push_back(id);
    d.start_queued();
    return id;
}

void Node::cancel(u64 lookup_id) {
    Impl& d = *impl_;
    auto it = d.lookups.find(lookup_id);
    if (it == d.lookups.end() || it->second->internal) return;
    if (!it->second->started) {
        auto q = std::find(d.queue.begin(), d.queue.end(), lookup_id);
        if (q != d.queue.end()) d.queue.erase(q);
    } else if (!it->second->finished && d.active_user) {
        --d.active_user;
    }
    d.lookups.erase(it);  // pending callbacks for it are skipped
}

void Node::set_external_ip(const IpAddress& ip, TimePoint now) {
    impl_->now_ = now;
    impl_->apply_external_ip(ip, false);
}

void Node::set_external_ip_callback(std::function<void(const IpAddress&)> cb) { impl_->on_external_ip = std::move(cb); }

void Node::set_other_family(const Node* other) { impl_->other = other == this ? nullptr : other; }

const NodeId& Node::id() const { return impl_->self; }

std::vector<std::pair<NodeId, Endpoint>> Node::closest_nodes(const Hash20& target, size_t count) const {
    std::vector<std::pair<NodeId, Endpoint>> out;
    for (const NodeInfo& n : impl_->table.closest(target, count, RoutingTable::Filter::confirmed))
        out.emplace_back(n.id, n.ep);
    return out;
}

Stats Node::stats() const {
    const Impl& d = *impl_;
    Stats s = d.st;
    s.node_id = d.self;
    s.family = d.cfg.family;
    s.read_only = d.cfg.read_only;
    s.external_ip = d.external_ip;
    s.node_id_verified = d.external_ip && bep42_id_matches(d.self, *d.external_ip);
    const RoutingTable::Counts c = d.table.counts(d.now_);
    s.buckets = c.buckets;
    s.nodes_good = c.good;
    s.nodes_questionable = c.questionable;
    s.nodes_unconfirmed = c.unconfirmed;
    s.replacement_nodes = c.replacements;
    s.estimated_dht_size = d.dht_size_estimate();
    for (const auto& [lid, l] : d.lookups) {
        if (!l->started) ++s.queued_lookups;
        else if (!l->finished) ++s.active_lookups;
    }
    s.outstanding_queries = d.requests.size();
    s.stored_torrents = d.store.torrent_count();
    s.stored_peers = d.store.peer_count();
    s.bootstrapped = c.good > 0;
    return s;
}

Bytes Node::save_state() const {
    const Impl& d = *impl_;
    BValue root = BValue::make_dict();
    root.set("id", d.self.view());
    std::vector<NodeEntry> all = d.table.entries(true);
    std::stable_sort(all.begin(), all.end(),
                     [&](const NodeEntry& a, const NodeEntry& b) { return a.good(d.now_) && !b.good(d.now_); });
    std::string nodes;
    size_t n = 0;
    for (const NodeEntry& e : all) {
        if (n >= kMaxSavedNodes) break;
        if (!e.confirmed || e.bad()) continue;
        append_compact_node(nodes, NodeInfo{e.id, e.ep});
        ++n;
    }
    root.set(d.cfg.family == IpAddress::Family::v4 ? "nodes" : "nodes6", std::move(nodes));
    const std::string s = bencode(root);
    return Bytes(s.begin(), s.end());
}

Error Node::load_state(ByteSpan data, TimePoint now) {
    Impl& d = *impl_;
    d.now_ = now;
    BValue root;
    BDecodeOptions opts;
    opts.max_depth = 4;
    opts.max_items = 1024;
    if (data.size() > 64 * 1024 || !bdecode(data, root, nullptr, nullptr, opts) || !root.is_dict())
        return Error(Errc::protocol_error, "invalid DHT state");
    if (const std::string* id = root.get_string("id"); id && id->size() == NodeId::size()) {
        const NodeId saved_id = NodeId::from_span(as_bytes(*id));
        if (!d.external_ip || bep42_id_matches(saved_id, *d.external_ip)) d.change_id(saved_id);
    }
    const bool v4 = d.cfg.family == IpAddress::Family::v4;
    if (const std::string* s = root.get_string(v4 ? "nodes" : "nodes6")) {
        for (const NodeInfo& n : parse_compact_nodes(as_bytes(*s), d.cfg.family, kMaxSavedNodes)) {
            if (d.saved.size() >= kMaxSavedNodes) break;
            if (n.id == d.self || !usable_endpoint(n.ep, d.cfg.family)) continue;
            const bool dup = std::any_of(d.saved.begin(), d.saved.end(),
                                         [&](const NodeInfo& x) { return x.ep == n.ep || x.id == n.id; });
            if (!dup) d.saved.push_back(n);
        }
    }
    return {};
}

}  // namespace mn::dht
