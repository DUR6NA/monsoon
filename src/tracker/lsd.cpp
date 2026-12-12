#include "tracker/lsd.hpp"

#include <algorithm>
#include <cstdio>

#include "base/random.hpp"
#include "base/strings.hpp"

namespace mn::tracker {

namespace {
constexpr size_t kMaxMessage = 8192;
constexpr size_t kMaxHashesParsed = 64;
constexpr size_t kMaxRecent = 4096;
}  // namespace

Endpoint Lsd::multicast_v4() { return Endpoint(IpAddress::v4(239, 192, 152, 143), kPort); }

Endpoint Lsd::multicast_v6() {
    return Endpoint(IpAddress::v6({0xff, 0x15, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xef, 0xc0, 0x98, 0x8f}), kPort);
}

Lsd::Lsd(SendFn send, PeerFn on_peer, u16 listen_port, LsdConfig cfg)
    : send_(std::move(send)), on_peer_(std::move(on_peer)), port_(listen_port), cfg_(cfg) {
    if (cfg_.max_hashes_per_packet < 1) cfg_.max_hashes_per_packet = 1;
    if (cfg_.max_packets_per_minute < 1) cfg_.max_packets_per_minute = 1;
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%08x", static_cast<unsigned>(random_u32()));
    cookie_ = buf;
}

std::string Lsd::build_message(const Endpoint& group, u16 port, const std::vector<Hash20>& hashes,
                               std::string_view cookie) {
    std::string m = "BT-SEARCH * HTTP/1.1\r\nHost: ";
    m += group.to_string();
    m += "\r\nPort: ";
    m += std::to_string(port);
    m += "\r\n";
    for (const auto& h : hashes) {
        m += "Infohash: ";
        m += h.hex();
        m += "\r\n";
    }
    if (!cookie.empty()) {
        m += "cookie: ";
        m += cookie;
        m += "\r\n";
    }
    m += "\r\n\r\n";
    return m;
}

std::optional<Lsd::Message> Lsd::parse_message(std::string_view data) {
    if (data.empty() || data.size() > kMaxMessage) return std::nullopt;
    size_t eol = data.find('\n');
    std::string_view first = trim(data.substr(0, eol));
    // "BT-SEARCH * HTTP/1.1"
    auto parts = split(first, ' ');
    if (parts.size() != 3 || parts[0] != "BT-SEARCH" || parts[1] != "*" || !istarts_with(parts[2], "HTTP/1."))
        return std::nullopt;
    Message msg;
    bool have_port = false;
    std::string_view rest = eol == std::string_view::npos ? std::string_view{} : data.substr(eol + 1);
    for (std::string_view line : split(rest, '\n', false)) {
        line = trim(line);
        if (line.empty()) break;  // end of headers
        size_t colon = line.find(':');
        if (colon == std::string_view::npos) continue;
        std::string_view name = trim(line.substr(0, colon));
        std::string_view value = trim(line.substr(colon + 1));
        if (iequals(name, "Port")) {
            auto p = parse_uint(value);
            if (!p || *p == 0 || *p > 65535) return std::nullopt;
            msg.port = static_cast<u16>(*p);
            have_port = true;
        } else if (iequals(name, "Infohash")) {
            if (msg.info_hashes.size() >= kMaxHashesParsed) continue;
            if (auto h = Hash20::from_hex(value)) msg.info_hashes.push_back(*h);
        } else if (iequals(name, "cookie")) {
            if (value.size() <= 64) msg.cookie = std::string(value);
        }
    }
    if (!have_port || msg.info_hashes.empty()) return std::nullopt;
    return msg;
}

void Lsd::set_listen_port(u16 port) { port_ = port; }

void Lsd::add_torrent(const Hash20& info_hash, TimePoint now) {
    auto [it, inserted] = torrents_.try_emplace(info_hash);
    if (inserted) it->second.next = now;
}

void Lsd::remove_torrent(const Hash20& info_hash) {
    torrents_.erase(info_hash);
    recent_.erase(info_hash);
}

void Lsd::announce_now(const Hash20& info_hash, TimePoint now) {
    auto it = torrents_.find(info_hash);
    if (it == torrents_.end()) return;
    TimePoint earliest = it->second.last_sent ? *it->second.last_sent + cfg_.min_gap : now;
    TimePoint when = earliest < now ? now : earliest;
    if (when < it->second.next) it->second.next = when;
}

bool Lsd::budget_available(TimePoint now) {
    while (!sent_times_.empty() && now - sent_times_.front() >= Seconds(60)) sent_times_.pop_front();
    int families = (cfg_.ipv4 ? 1 : 0) + (cfg_.ipv6 ? 1 : 0);
    return static_cast<int>(sent_times_.size()) + families <= cfg_.max_packets_per_minute;
}

void Lsd::send_batch(const std::vector<Hash20>& hashes, TimePoint now) {
    if (cfg_.ipv4) {
        std::string m = build_message(multicast_v4(), port_, hashes, cookie_);
        send_(multicast_v4(), as_bytes(m));
        sent_times_.push_back(now);
    }
    if (cfg_.ipv6) {
        std::string m = build_message(multicast_v6(), port_, hashes, cookie_);
        send_(multicast_v6(), as_bytes(m));
        sent_times_.push_back(now);
    }
}

void Lsd::tick(TimePoint now) {
    // Expire incoming de-duplication records.
    for (auto it = recent_.begin(); it != recent_.end();) {
        auto& peers = it->second;
        for (auto p = peers.begin(); p != peers.end();) {
            if (now - p->second >= cfg_.dedupe_window) {
                p = peers.erase(p);
                --recent_count_;
            } else {
                ++p;
            }
        }
        it = peers.empty() ? recent_.erase(it) : std::next(it);
    }

    if (port_ == 0 || (!cfg_.ipv4 && !cfg_.ipv6)) return;
    std::vector<std::pair<TimePoint, Hash20>> due;
    for (const auto& [ih, t] : torrents_)
        if (now >= t.next) due.emplace_back(t.next, ih);
    std::sort(due.begin(), due.end());
    size_t i = 0;
    while (i < due.size() && budget_available(now)) {
        std::vector<Hash20> batch;
        for (; i < due.size() && batch.size() < cfg_.max_hashes_per_packet; ++i) batch.push_back(due[i].second);
        send_batch(batch, now);
        for (const auto& h : batch) {
            Torrent& t = torrents_[h];
            t.last_sent = now;
            t.next = now + cfg_.announce_interval;
        }
    }
}

bool Lsd::on_packet(const Endpoint& from, ByteSpan data, TimePoint now) {
    auto msg = parse_message(as_string_view(data));
    if (!msg) return false;
    if (!msg->cookie.empty() && msg->cookie == cookie_) return true;  // our own, looped back
    IpAddress addr = from.addr.unmapped();
    if (addr.is_unspecified() || addr.is_multicast()) return true;
    Endpoint peer(addr, msg->port);
    for (const Hash20& ih : msg->info_hashes) {
        if (!torrents_.contains(ih)) continue;
        auto& seen = recent_[ih];
        auto it = seen.find(peer);
        if (it != seen.end() && now - it->second < cfg_.dedupe_window) continue;
        if (it == seen.end()) {
            if (recent_count_ >= kMaxRecent) {
                recent_.clear();
                recent_count_ = 0;
            }
            recent_[ih][peer] = now;
            ++recent_count_;
        } else {
            it->second = now;
        }
        if (on_peer_) on_peer_(ih, peer);
    }
    return true;
}

std::optional<TimePoint> Lsd::next_wakeup() const {
    std::optional<TimePoint> best;
    for (const auto& [ih, t] : torrents_)
        if (!best || t.next < *best) best = t.next;
    if (best && !sent_times_.empty() &&
        static_cast<int>(sent_times_.size()) >= cfg_.max_packets_per_minute) {
        TimePoint freed = sent_times_.front() + Seconds(60);
        if (*best < freed) best = freed;
    }
    return best;
}

}  // namespace mn::tracker
