// Local Service Discovery (BEP 14), sans-IO.
//
// Announces the torrents we have to the LAN with BT-SEARCH datagrams sent to
// 239.192.152.143:6771 and [ff15::efc0:988f]:6771, and reports peers that
// announce torrents we have. The engine owns the multicast sockets (bound to
// port 6771, joined to the groups, multicast loopback on, TTL small) and
// feeds received datagrams to on_packet().
//
// Private torrents (BEP 27) must not be added.
//
// Outgoing rate limits: each torrent is announced at most once per
// `announce_interval` (announce_now() may shorten that to `min_gap`), and no
// more than `max_packets_per_minute` datagrams leave per minute in total;
// several info-hashes share one datagram. Incoming: our own datagrams
// (same cookie) are ignored, only torrents we have are reported, and a given
// (torrent, peer) pair is reported at most once per `dedupe_window`.
//
// Callbacks are invoked only from tick() and on_packet().
#pragma once

#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "base/endpoint.hpp"
#include "base/hash.hpp"
#include "base/types.hpp"

namespace mn::tracker {

struct LsdConfig {
    Seconds announce_interval{300};
    Seconds min_gap{60};
    int max_packets_per_minute = 12;
    bool ipv4 = true;
    bool ipv6 = true;
    size_t max_hashes_per_packet = 16;  // keeps datagrams well under 1400 bytes
    Seconds dedupe_window{60};
};

class Lsd {
public:
    using SendFn = std::function<void(const Endpoint& to, ByteSpan data)>;
    using PeerFn = std::function<void(const Hash20& info_hash, const Endpoint& peer)>;

    static constexpr u16 kPort = 6771;
    static Endpoint multicast_v4();  // 239.192.152.143:6771
    static Endpoint multicast_v6();  // [ff15::efc0:988f]:6771

    Lsd(SendFn send, PeerFn on_peer, u16 listen_port, LsdConfig cfg = {});

    void set_listen_port(u16 port);
    // The torrent is announced on the next tick(), then every announce_interval.
    void add_torrent(const Hash20& info_hash, TimePoint now);
    void remove_torrent(const Hash20& info_hash);
    bool has_torrent(const Hash20& info_hash) const { return torrents_.contains(info_hash); }
    // Announce soon (e.g. the torrent is starving), subject to min_gap.
    void announce_now(const Hash20& info_hash, TimePoint now);

    void tick(TimePoint now);
    // True if the datagram was a well-formed BT-SEARCH message.
    bool on_packet(const Endpoint& from, ByteSpan data, TimePoint now);
    std::optional<TimePoint> next_wakeup() const;

    const std::string& cookie() const { return cookie_; }

    // --- codec (exposed for tests) ---------------------------------------------
    struct Message {
        u16 port = 0;
        std::vector<Hash20> info_hashes;
        std::string cookie;
    };
    static std::string build_message(const Endpoint& group, u16 port, const std::vector<Hash20>& hashes,
                                     std::string_view cookie);
    static std::optional<Message> parse_message(std::string_view data);

private:
    struct Torrent {
        TimePoint next{};
        std::optional<TimePoint> last_sent;
    };
    bool budget_available(TimePoint now);
    void send_batch(const std::vector<Hash20>& hashes, TimePoint now);

    SendFn send_;
    PeerFn on_peer_;
    u16 port_;
    LsdConfig cfg_;
    std::string cookie_;
    std::map<Hash20, Torrent> torrents_;
    std::deque<TimePoint> sent_times_;  // packets sent in the last minute
    std::unordered_map<Hash20, std::map<Endpoint, TimePoint>> recent_;  // incoming dedupe
    size_t recent_count_ = 0;
};

}  // namespace mn::tracker
