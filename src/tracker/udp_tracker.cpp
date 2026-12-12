#include "tracker/udp_tracker.hpp"

#include <algorithm>

#include "base/byte_io.hpp"
#include "base/random.hpp"

namespace mn::tracker {

namespace {

constexpr u32 kActionConnect = 0;
constexpr u32 kActionAnnounce = 1;
constexpr u32 kActionScrape = 2;
constexpr u32 kActionError = 3;
constexpr size_t kMaxUrlData = 1020;  // 4 BEP 41 options of 255 bytes

Endpoint normalise(const Endpoint& e) { return Endpoint(e.addr.unmapped(), e.port); }

std::string error_text(ByteSpan payload) {
    std::string msg = sanitize_remote_text(as_string_view(payload));
    if (msg.empty()) msg = "Tracker returned an error without a message";
    return msg;
}

}  // namespace

UdpTrackerClient::UdpTrackerClient(SendFn send) : UdpTrackerClient(std::move(send), Config{}) {}

UdpTrackerClient::UdpTrackerClient(SendFn send, Config cfg) : send_(std::move(send)), cfg_(cfg) {
    if (cfg_.max_attempts < 1) cfg_.max_attempts = 1;
    if (cfg_.initial_timeout < Millis(1)) cfg_.initial_timeout = Millis(1);
    if (cfg_.max_timeout < cfg_.initial_timeout) cfg_.max_timeout = cfg_.initial_timeout;
}

UdpTrackerClient::~UdpTrackerClient() = default;

u32 UdpTrackerClient::new_txid() {
    for (;;) {
        u32 t = random_u32();
        if (!txids_.contains(t)) return t;
    }
}

Millis UdpTrackerClient::attempt_timeout(int attempt) const {
    Millis t = cfg_.initial_timeout;
    for (int i = 0; i < attempt && t < cfg_.max_timeout; ++i) t *= 2;
    return t < cfg_.max_timeout ? t : cfg_.max_timeout;
}

u64 UdpTrackerClient::announce(const Endpoint& tracker, const AnnounceRequest& req, std::string_view url_data,
                               TimePoint now, AnnounceCallback cb) {
    Request r;
    r.kind = Kind::announce;
    r.ep = normalise(tracker);
    r.on_announce = std::move(cb);
    r.deadline = now + (req.event == Event::stopped ? cfg_.stopped_timeout : cfg_.request_timeout);
    if (r.ep.port == 0 || r.ep.addr.is_unspecified() || r.ep.addr.is_multicast()) {
        r.immediate_error = Error(Errc::invalid_argument, "invalid tracker address " + tracker.to_string());
        return add_request(std::move(r), now);
    }
    r.txid = new_txid();
    ByteWriter w(r.body);
    w.u32_(kActionAnnounce);
    w.u32_(r.txid);
    w.bytes(req.info_hash.span());
    w.bytes(req.peer_id.span());
    w.u64_(req.downloaded);
    w.u64_(req.left);
    w.u64_(req.uploaded);
    w.u32_(static_cast<u32>(req.event));
    w.u32_(0);  // IP address: let the tracker use the packet's source
    w.u32_(req.key);
    w.u32_(static_cast<u32>(req.numwant));  // -1 -> 0xFFFFFFFF = default
    w.u16_(req.port);
    if (!url_data.empty() && url_data != "/") {
        if (url_data.size() > kMaxUrlData) url_data = url_data.substr(0, kMaxUrlData);
        while (!url_data.empty()) {
            size_t n = url_data.size() < 255 ? url_data.size() : 255;
            w.u8_(0x2);  // URLData
            w.u8_(static_cast<u8>(n));
            w.bytes(url_data.substr(0, n));
            url_data.remove_prefix(n);
        }
    }
    return add_request(std::move(r), now);
}

u64 UdpTrackerClient::scrape(const Endpoint& tracker, std::span<const Hash20> hashes, TimePoint now,
                             ScrapeCallback cb) {
    Request r;
    r.kind = Kind::scrape;
    r.ep = normalise(tracker);
    r.on_scrape = std::move(cb);
    r.deadline = now + cfg_.request_timeout;
    if (r.ep.port == 0 || r.ep.addr.is_unspecified() || r.ep.addr.is_multicast()) {
        r.immediate_error = Error(Errc::invalid_argument, "invalid tracker address " + tracker.to_string());
        return add_request(std::move(r), now);
    }
    if (hashes.empty() || hashes.size() > kMaxScrapeHashes) {
        r.immediate_error = Error(Errc::invalid_argument, "scrape needs 1 to 74 info-hashes");
        return add_request(std::move(r), now);
    }
    r.txid = new_txid();
    r.hashes.assign(hashes.begin(), hashes.end());
    ByteWriter w(r.body);
    w.u32_(kActionScrape);
    w.u32_(r.txid);
    for (const auto& h : hashes) w.bytes(h.span());
    return add_request(std::move(r), now);
}

u64 UdpTrackerClient::add_request(Request r, TimePoint now) {
    u64 id = next_id_++;
    r.id = id;
    if (r.immediate_error) {
        r.phase = Phase::failed;
        r.deadline = now;
        requests_.emplace(id, std::move(r));
        return id;
    }
    txids_[r.txid] = TxRef{false, r.ep, id};
    Request& req = requests_.emplace(id, std::move(r)).first->second;
    dispatch(req, now);
    return id;
}

void UdpTrackerClient::dispatch(Request& r, TimePoint now) {
    Connection& c = conns_[r.ep];
    if (c.valid && now < c.valid_until) {
        send_action(r, now);
        return;
    }
    c.valid = false;
    r.phase = Phase::wait_connect;
    if (std::find(c.waiting.begin(), c.waiting.end(), r.id) == c.waiting.end()) c.waiting.push_back(r.id);
    if (!c.connecting) start_connect(r.ep, now);
}

void UdpTrackerClient::start_connect(const Endpoint& ep, TimePoint now) {
    Connection& c = conns_[ep];
    c.connecting = true;
    c.attempts = 0;
    c.txid = new_txid();
    txids_[c.txid] = TxRef{true, ep, 0};
    send_connect(c, ep, now);
}

void UdpTrackerClient::send_connect(Connection& c, const Endpoint& ep, TimePoint now) {
    Bytes p;
    p.reserve(16);
    ByteWriter w(p);
    w.u64_(kProtocolId);
    w.u32_(kActionConnect);
    w.u32_(c.txid);
    c.resend_at = now + attempt_timeout(c.attempts);
    ++c.attempts;
    send_(ep, p);
}

void UdpTrackerClient::send_action(Request& r, TimePoint now) {
    const Connection& c = conns_[r.ep];
    Bytes p;
    p.reserve(8 + r.body.size());
    ByteWriter w(p);
    w.u64_(c.conn_id);
    w.bytes(r.body);
    r.phase = Phase::sent;
    r.resend_at = now + attempt_timeout(r.attempts);
    ++r.attempts;
    send_(r.ep, p);
}

void UdpTrackerClient::drop_request(u64 id) {
    auto it = requests_.find(id);
    if (it == requests_.end()) return;
    const Request& r = it->second;
    if (auto t = txids_.find(r.txid); t != txids_.end() && !t->second.is_connect && t->second.request == id)
        txids_.erase(t);
    if (auto c = conns_.find(r.ep); c != conns_.end()) {
        auto& w = c->second.waiting;
        w.erase(std::remove(w.begin(), w.end(), id), w.end());
    }
    requests_.erase(it);
}

void UdpTrackerClient::finish(u64 id, const Error& err_ref, AnnounceResponse ar, ScrapeResponse sr) {
    auto it = requests_.find(id);
    if (it == requests_.end()) return;
    // Copy first: `err_ref` may live inside the request erased below.
    Error err = err_ref;
    Kind kind = it->second.kind;
    AnnounceCallback acb = std::move(it->second.on_announce);
    ScrapeCallback scb = std::move(it->second.on_scrape);
    drop_request(id);
    if (kind == Kind::announce) {
        if (acb) acb(err, std::move(ar));
    } else if (scb) {
        scb(err, std::move(sr));
    }
}

void UdpTrackerClient::cancel(u64 id) { drop_request(id); }

bool UdpTrackerClient::on_packet(const Endpoint& from, ByteSpan data, TimePoint now) {
    if (data.size() < 8) return false;
    u32 action = load_be32(data.data());
    u32 txid = load_be32(data.data() + 4);
    auto it = txids_.find(txid);
    if (it == txids_.end()) return false;
    if (it->second.ep != normalise(from)) return false;
    TxRef ref = it->second;
    if (ref.is_connect) {
        handle_connect_response(ref.ep, action, data.subspan(8), now);
    } else {
        handle_action_response(ref.request, action, data.subspan(8), now);
    }
    return true;
}

void UdpTrackerClient::handle_connect_response(const Endpoint& ep, u32 action, ByteSpan payload, TimePoint now) {
    auto cit = conns_.find(ep);
    if (cit == conns_.end()) return;
    Connection& c = cit->second;
    txids_.erase(c.txid);
    c.connecting = false;
    std::vector<u64> waiting = std::move(c.waiting);
    c.waiting.clear();

    if (action == kActionConnect && payload.size() >= 8) {
        c.conn_id = load_be64(payload.data());
        c.valid = true;
        c.valid_until = now + cfg_.connection_id_lifetime;
        for (u64 id : waiting) {
            auto it = requests_.find(id);
            if (it != requests_.end() && it->second.phase == Phase::wait_connect) send_action(it->second, now);
        }
        return;
    }
    // `c` must not be used below: callbacks may add connections.
    if (action == kActionError) {
        std::string msg = error_text(payload);
        for (u64 id : waiting) {
            AnnounceResponse ar;
            ar.failure_reason = msg;
            ScrapeResponse sr;
            sr.failure_reason = msg;
            finish(id, {}, std::move(ar), std::move(sr));
        }
        return;
    }
    for (u64 id : waiting) fail(id, Error(Errc::protocol_error, "malformed UDP tracker connect response"));
}

void UdpTrackerClient::handle_action_response(u64 id, u32 action, ByteSpan payload, TimePoint now) {
    (void)now;
    auto it = requests_.find(id);
    if (it == requests_.end()) return;
    Request& r = it->second;
    if (action == kActionError) {
        // Trackers also report "connection ID mismatch" this way: start over
        // with a fresh connection id next time.
        if (auto c = conns_.find(r.ep); c != conns_.end() && !c->second.connecting) c->second.valid = false;
        std::string msg = error_text(payload);
        AnnounceResponse ar;
        ar.failure_reason = msg;
        ScrapeResponse sr;
        sr.failure_reason = msg;
        finish(id, {}, std::move(ar), std::move(sr));
        return;
    }
    if (r.kind == Kind::announce) {
        if (action != kActionAnnounce || payload.size() < 12) {
            fail(id, Error(Errc::protocol_error, "malformed UDP tracker announce response"));
            return;
        }
        ByteReader rd(payload);
        AnnounceResponse ar;
        constexpr i64 kWeek = 7 * 24 * 3600;
        ar.interval = std::min<i64>(rd.u32_(), kWeek);
        ar.incomplete = rd.u32_();
        ar.complete = rd.u32_();
        ByteSpan rest = rd.rest();
        auto family = r.ep.addr.is_v4() ? IpAddress::Family::v4 : IpAddress::Family::v6;
        size_t stride = family == IpAddress::Family::v4 ? 6 : 18;
        size_t n = std::min(rest.size() / stride, kMaxPeersPerResponse);
        for (const auto& e : Endpoint::parse_compact_list(rest.subspan(0, n * stride), family))
            if (plausible_peer(e)) ar.peers.push_back(e);
        finish(id, {}, std::move(ar), {});
        return;
    }
    if (action != kActionScrape) {
        fail(id, Error(Errc::protocol_error, "malformed UDP tracker scrape response"));
        return;
    }
    ScrapeResponse sr;
    ByteReader rd(payload);
    size_t n = std::min(payload.size() / 12, r.hashes.size());
    for (size_t i = 0; i < n; ++i) {
        ScrapeEntry e;
        e.info_hash = r.hashes[i];
        e.complete = rd.u32_();
        e.downloaded = rd.u32_();
        e.incomplete = rd.u32_();
        sr.files.push_back(e);
    }
    finish(id, {}, {}, std::move(sr));
}

void UdpTrackerClient::tick(TimePoint now) {
    // Connect retransmissions.
    std::vector<Endpoint> due;
    for (const auto& [ep, c] : conns_)
        if (c.connecting && now >= c.resend_at) due.push_back(ep);
    for (const Endpoint& ep : due) {
        auto cit = conns_.find(ep);
        if (cit == conns_.end() || !cit->second.connecting) continue;
        Connection& c = cit->second;
        if (c.waiting.empty()) {
            txids_.erase(c.txid);
            c.connecting = false;
            continue;
        }
        if (c.attempts < cfg_.max_attempts) {
            send_connect(c, ep, now);
            continue;
        }
        txids_.erase(c.txid);
        c.connecting = false;
        std::vector<u64> waiting = std::move(c.waiting);
        c.waiting.clear();
        for (u64 id : waiting) fail(id, Error(Errc::timed_out, "no response to UDP tracker connect"));
    }

    // Request deadlines, immediate errors and action retransmissions.
    std::vector<u64> ids;
    ids.reserve(requests_.size());
    for (const auto& [id, r] : requests_)
        if (r.phase == Phase::failed || now >= r.deadline || (r.phase == Phase::sent && now >= r.resend_at))
            ids.push_back(id);
    for (u64 id : ids) {
        auto it = requests_.find(id);
        if (it == requests_.end()) continue;
        Request& r = it->second;
        if (r.phase == Phase::failed) {
            fail(id, r.immediate_error);
            continue;
        }
        if (now >= r.deadline) {
            fail(id, Error(Errc::timed_out, "UDP tracker did not respond"));
            continue;
        }
        if (r.phase != Phase::sent || now < r.resend_at) continue;
        if (r.attempts >= cfg_.max_attempts) {
            fail(id, Error(Errc::timed_out, "UDP tracker did not respond"));
            continue;
        }
        // Second and later retransmissions also refresh the connection id, in
        // case the tracker restarted and silently drops our old one.
        if (r.attempts >= 2) {
            if (auto c = conns_.find(r.ep); c != conns_.end() && !c->second.connecting) c->second.valid = false;
        }
        dispatch(r, now);
    }

    // Forget idle, expired connections.
    for (auto it = conns_.begin(); it != conns_.end();) {
        const Connection& c = it->second;
        if (!c.connecting && c.waiting.empty() && (!c.valid || now >= c.valid_until))
            it = conns_.erase(it);
        else
            ++it;
    }
}

std::optional<TimePoint> UdpTrackerClient::next_wakeup() const {
    std::optional<TimePoint> best;
    auto consider = [&](TimePoint t) {
        if (!best || t < *best) best = t;
    };
    for (const auto& [ep, c] : conns_)
        if (c.connecting) consider(c.resend_at);
    for (const auto& [id, r] : requests_) {
        consider(r.deadline);
        if (r.phase == Phase::sent) consider(r.resend_at);
    }
    return best;
}

void UdpTrackerClient::clear_connection_cache() {
    for (auto& [ep, c] : conns_) c.valid = false;
}

}  // namespace mn::tracker
