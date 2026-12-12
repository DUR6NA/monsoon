// UDP tracker protocol client (BEP 15, with the BEP 41 URL-data option), sans-IO.
//
// One client is shared by every torrent of a session. It never touches sockets
// or clocks: the engine feeds received datagrams to on_packet(), advances
// timers with tick(), and the client emits datagrams through the SendFn.
//
// on_packet() only consumes a datagram that matches an outstanding transaction
// from the endpoint it was sent to, so the engine can share one UDP socket
// between the tracker client, the DHT and uTP.
//
// Callbacks are invoked from on_packet() and tick() only (never from inside
// announce()/scrape()/cancel()), exactly once per request unless the request
// was cancelled, and never after the client is destroyed. A callback may start
// or cancel other requests but must not destroy the client.
#pragma once

#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "base/error.hpp"
#include "tracker/types.hpp"

namespace mn::tracker {

class UdpTrackerClient {
public:
    using SendFn = std::function<void(const Endpoint& to, ByteSpan packet)>;
    // On success `err` is ok; a tracker refusal (error action) is a success
    // with resp.failure_reason set. Errors: timed_out, protocol_error, aborted,
    // invalid_argument.
    using AnnounceCallback = std::function<void(const Error& err, AnnounceResponse resp)>;
    using ScrapeCallback = std::function<void(const Error& err, ScrapeResponse resp)>;

    struct Config {
        // First retransmission timeout; doubles per attempt (BEP 15 says
        // 15 s * 2^n, which is far too slow for interactive use; libtorrent
        // also uses shorter timeouts).
        Millis initial_timeout{3000};
        Millis max_timeout{30000};
        int max_attempts = 4;               // sends per packet (connect and action counted separately)
        Millis request_timeout{60000};      // overall budget per announce/scrape
        Millis stopped_timeout{5000};       // overall budget for event=stopped (shutdown must not hang)
        Millis connection_id_lifetime{60000};  // BEP 15: usable for one minute
    };

    static constexpr size_t kMaxScrapeHashes = 74;  // what fits in one packet (BEP 15)
    static constexpr u64 kProtocolId = 0x41727101980ull;

    explicit UdpTrackerClient(SendFn send);
    UdpTrackerClient(SendFn send, Config cfg);
    ~UdpTrackerClient();
    UdpTrackerClient(const UdpTrackerClient&) = delete;
    UdpTrackerClient& operator=(const UdpTrackerClient&) = delete;

    // `url_data` is the path and query of the udp:// URL (BEP 41), e.g.
    // "/announce?passkey=abc"; empty or "/" sends no option. Returns a request
    // id (never 0) for cancel().
    u64 announce(const Endpoint& tracker, const AnnounceRequest& req, std::string_view url_data, TimePoint now,
                 AnnounceCallback cb);
    // Scrapes up to kMaxScrapeHashes info-hashes in one packet.
    u64 scrape(const Endpoint& tracker, std::span<const Hash20> hashes, TimePoint now, ScrapeCallback cb);
    // The callback will not be invoked. Unknown ids are ignored.
    void cancel(u64 id);

    // Returns true if the datagram belonged to an outstanding transaction from
    // `from` (and was therefore consumed).
    bool on_packet(const Endpoint& from, ByteSpan data, TimePoint now);
    void tick(TimePoint now);
    // Earliest time tick() has work to do.
    std::optional<TimePoint> next_wakeup() const;

    size_t pending_requests() const { return requests_.size(); }
    // Forget cached connection ids (e.g. after a network change).
    void clear_connection_cache();
    const Config& config() const { return cfg_; }

private:
    enum class Kind : u8 { announce, scrape };
    enum class Phase : u8 { failed, wait_connect, sent };

    struct Request {
        u64 id = 0;
        Kind kind = Kind::announce;
        Phase phase = Phase::wait_connect;
        Endpoint ep;          // normalised (v4-mapped addresses unmapped)
        Bytes body;           // packet without the 8-byte connection id prefix
        u32 txid = 0;         // transaction id of the action packet (kept across retransmits)
        int attempts = 0;     // action sends so far
        TimePoint resend_at{};
        TimePoint deadline{};
        std::vector<Hash20> hashes;  // scrape: order of results
        Error immediate_error;       // delivered on the next tick (no re-entrant callbacks)
        AnnounceCallback on_announce;
        ScrapeCallback on_scrape;
    };
    struct Connection {
        u64 conn_id = 0;
        bool valid = false;
        TimePoint valid_until{};
        bool connecting = false;
        u32 txid = 0;
        int attempts = 0;
        TimePoint resend_at{};
        std::vector<u64> waiting;  // requests waiting for a connection id
    };
    struct TxRef {
        bool is_connect = false;
        Endpoint ep;
        u64 request = 0;
    };

    u64 add_request(Request r, TimePoint now);
    void start_connect(const Endpoint& ep, TimePoint now);
    void send_connect(Connection& c, const Endpoint& ep, TimePoint now);
    void send_action(Request& r, TimePoint now);
    void dispatch(Request& r, TimePoint now);  // send now or wait for a connection id
    u32 new_txid();
    Millis attempt_timeout(int attempt) const;
    void finish(u64 id, const Error& err, AnnounceResponse ar, ScrapeResponse sr);
    void fail(u64 id, const Error& err) { finish(id, err, {}, {}); }
    void drop_request(u64 id);
    void handle_connect_response(const Endpoint& ep, u32 action, ByteSpan payload, TimePoint now);
    void handle_action_response(u64 id, u32 action, ByteSpan payload, TimePoint now);

    SendFn send_;
    Config cfg_;
    u64 next_id_ = 1;
    std::map<u64, Request> requests_;
    std::unordered_map<Endpoint, Connection> conns_;
    std::unordered_map<u32, TxRef> txids_;
};

}  // namespace mn::tracker
