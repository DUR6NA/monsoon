// Internal: one uTP connection (Conn) and the Context implementation (Engine).
#pragma once

#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

#include "utp/delay.hpp"
#include "utp/packet.hpp"
#include "utp/ring.hpp"
#include "utp/utp.hpp"

namespace mn::utp::detail {

// Packets we keep in flight at most (libutp's reorder buffer holds 1024).
inline constexpr size_t kMaxOutPackets = 1000;
// Out-of-order packets we accept ahead of ack_nr.
inline constexpr u16 kReorderLimit = 2048;
inline constexpr size_t kMtuPrecision = 16;
inline constexpr size_t kMinIpv6PacketSize = 1232;  // 1280 - 40 - 8

struct OutPacket {
    Bytes payload;
    TimePoint sent{};
    u16 seq = 0;
    u16 lost_mark = 0;        // acks of packets with seq >= lost_mark are evidence this one is lost
    u16 transmissions = 0;
    PacketType type = PacketType::data;
    bool acked = false;       // selectively acked; stays queued until the cumulative ack passes it
    bool need_resend = false; // declared lost; not counted in flight
    bool fast = false;        // declared lost by fast retransmit (not by a timeout)
    bool mtu_probe = false;
    bool zw_probe = false;    // sent into a zero window
    u32 wire = 0;             // bytes counted in bytes_in_flight_ while outstanding
    u32 probe_size = 0;
};

class Engine;

class Conn {
public:
    enum class State : u8 { syn_sent, syn_recv, connected, closed };

    Conn(Engine& e, std::shared_ptr<const Config> cfg, const Endpoint& remote, bool incoming);

    void start_outgoing(u16 recv_id, u16 seq, TimePoint now, std::function<void(Error)> on_connected);
    void start_incoming(const Packet& syn, TimePoint now);

    // Engine entry points.
    void incoming(const Packet& p, TimePoint now);
    void on_reset_received();
    void dispatch();
    void send_pending(TimePoint now, bool force_ack);
    void tick(TimePoint now);
    bool removable(TimePoint now) const;
    void detach();  // removed from the Context (or Context destroyed)

    // Stream API.
    void set_handlers(std::function<void(ByteSpan)> on_data, std::function<void()> on_writable,
                      std::function<void(Error)> on_close);
    size_t write(ByteSpan data);
    size_t write_capacity() const;
    void close();
    void reset();
    void set_read_paused(bool paused);
    bool read_paused() const { return paused_; }
    StreamStats stats() const;

    const Endpoint& remote() const { return remote_; }
    u16 recv_id() const { return recv_id_; }
    u16 send_id() const { return send_id_; }
    bool is_incoming() const { return incoming_; }
    bool is_connected() const {
        return eng_ && !finished_ && (state_ == State::connected || state_ == State::syn_recv);
    }
    bool is_closed() const { return !eng_ || finished_ || state_ == State::closed; }
    State state() const { return state_; }
    // Queuing-delay estimates, bounded by what the RTT allows (see cap_by_rtt).
    u32 our_delay_us() const { return cap_by_rtt(our_hist_.queuing()); }
    u32 their_delay_us() const { return cap_by_rtt(their_hist_.queuing()); }
    bool sending() const { return bytes_in_flight_ > 0; }
    bool receiving(TimePoint now) const { return now - last_data_recv_ < 2s; }

    std::weak_ptr<Stream> self;
    bool in_dirty = false;

private:
    u32 cap_by_rtt(u32 delay_us) const;
    u32 adv_window() const;
    size_t packet_size() const { return mtu_floor_; }
    size_t min_cwnd() const { return mtu_floor_; }
    size_t writable_threshold() const;
    void mark_dirty();

    void transmit(OutPacket& p, TimePoint now);
    void send_control(PacketType type, u16 seq, TimePoint now);
    size_t build_sack(u8* out, size_t max_bytes) const;
    void after_send(TimePoint now, u32 wnd, size_t wire);
    bool may_send(size_t wire, size_t payload, TimePoint now);
    void refill_pacing(TimePoint now);

    void process_ack(u16 ack, ByteSpan sack, TimePoint now, bool pure_ack);
    void detect_losses(bool dup_rule);
    void declare_lost(OutPacket& p);
    void on_congestion_loss(u16 seq);
    void update_rtt(i64 sample_us);
    void update_cwnd(size_t acked_bytes, TimePoint now);
    void on_timeout(TimePoint now);
    void receive_data(const Packet& p);
    void accept_in_order(ByteSpan payload);

    void mtu_probe_succeeded(size_t size);
    void mtu_probe_failed(size_t size);
    void update_mtu_target();

    void fail(Error err);
    void release_buffers();

    Engine* eng_;
    std::shared_ptr<const Config> cfg_;
    Endpoint remote_;
    u16 recv_id_ = 0;
    u16 send_id_ = 0;
    bool incoming_;
    State state_;

    // Handlers and pending events.
    std::function<void(ByteSpan)> on_data_;
    std::function<void()> on_writable_;
    std::function<void(Error)> on_close_;
    std::function<void(Error)> on_connected_;
    bool in_callback_ = false;
    bool handlers_pending_ = false;
    std::function<void(ByteSpan)> pend_on_data_;
    std::function<void()> pend_on_writable_;
    std::function<void(Error)> pend_on_close_;
    bool ev_connected_ = false;
    Error connect_err_;
    bool ev_writable_ = false;
    bool ev_close_ = false;
    Error close_err_;
    bool finished_ = false;     // the final user event has been decided
    bool close_fired_ = false;
    bool want_writable_ = false;
    bool user_closed_ = false;
    bool user_reset_ = false;
    bool dead_ = false;         // remove from the Context

    // Send side.
    u16 seq_nr_ = 0;     // next sequence number to assign
    u16 acked_seq_ = 0;  // everything up to and including this is acknowledged
    u16 syn_seq_ = 0;    // our initial sequence number
    u16 last_ack_ = 0;
    std::deque<OutPacket> outq_;  // acked_seq_+1 .. seq_nr_-1, contiguous
    size_t n_need_resend_ = 0;
    ByteRing sendbuf_;
    size_t outq_payload_ = 0;
    size_t bytes_in_flight_ = 0;
    size_t payload_in_flight_ = 0;
    double cwnd_ = 0;
    size_t ssthresh_ = 0;
    bool slow_start_ = true;
    u32 peer_wnd_ = 0;
    bool loss_seq_valid_ = false;
    u16 loss_seq_ = 0;
    int dup_acks_ = 0;
    TimePoint latest_acked_sent_{};  // send time of the most recently sent packet that was acked
    TimePoint last_cwnd_full_{};
    SendLimit limit_ = SendLimit::handshake;
    bool close_requested_ = false;
    bool fin_queued_ = false;
    bool fin_acked_ = false;
    u16 fin_seq_ = 0;
    bool reset_pending_ = false;
    bool syn_ack_pending_ = false;
    bool syn_resend_now_ = false;
    double pace_tokens_ = 0;
    TimePoint pace_last_{};
    Bytes sack_scratch_;

    // RTT / RTO.
    bool have_rtt_ = false;
    i64 srtt_us_ = 0;
    i64 rttvar_us_ = 0;
    i64 min_rtt_us_ = 0;
    i64 last_rtt_us_ = 0;
    i64 rto_us_ = 0;
    std::optional<TimePoint> rto_deadline_;
    int consecutive_timeouts_ = 0;
    int syn_retries_ = 0;
    TimePoint connect_deadline_{};

    // One-way delays.
    DelayHistory our_hist_;    // our->peer, from the peer's timestamp_difference echo
    DelayHistory their_hist_;  // peer->us, measured on receipt
    u32 reply_micro_ = 0;

    // Path MTU discovery.
    size_t mtu_floor_ = 0;
    size_t mtu_ceiling_ = 0;
    size_t mtu_target_ = 0;
    bool mtu_done_ = false;
    bool probe_in_flight_ = false;
    int probe_fails_ = 0;

    // Zero-window probing.
    std::optional<TimePoint> zw_deadline_;
    Duration zw_interval_ = 1s;
    bool zw_allow_ = false;

    // Receive side.
    u16 ack_nr_ = 0;
    u16 peer_syn_seq_ = 0;
    std::map<u16, Bytes> reorder_;
    size_t reorder_bytes_ = 0;
    ByteRing pending_;
    bool paused_ = false;
    bool got_fin_ = false;
    u16 eof_seq_ = 0;
    bool eof_reached_ = false;
    int unacked_in_order_ = 0;
    bool ack_now_ = false;
    bool ack_deferred_ = false;
    u32 last_adv_wnd_ = 0;

    // Timers.
    TimePoint last_send_{};
    TimePoint last_recv_{};
    TimePoint last_data_recv_{};
    std::optional<TimePoint> close_deadline_;
    std::optional<TimePoint> linger_deadline_;

    // Counters.
    u64 retransmits_ = 0, fast_retransmits_ = 0, timeouts_ = 0, loss_events_ = 0, dup_ack_count_ = 0;
    u64 dup_packets_ = 0, ooo_packets_ = 0, packets_sent_ = 0, packets_received_ = 0;
    u64 bytes_sent_ = 0, bytes_received_ = 0;
    u64 mtu_probes_ = 0, mtu_probes_lost_ = 0;
};

struct ConnKey {
    Endpoint ep;
    u16 id = 0;
    bool operator==(const ConnKey& o) const = default;
};
struct ConnKeyHash {
    size_t operator()(const ConnKey& k) const noexcept {
        return std::hash<Endpoint>{}(k.ep) ^ (static_cast<size_t>(k.id) * size_t{0x9E3779B1u});
    }
};

class Engine {
public:
    Engine(Context::SendFn send, Config cfg);
    ~Engine();

    bool on_packet(const Endpoint& from, ByteSpan data, TimePoint now);
    void flush(TimePoint now);
    void tick(TimePoint now);
    std::shared_ptr<Stream> connect(const Endpoint& to, TimePoint now, std::function<void(Error)> cb);
    ContextStats stats() const;

    u32 rand32();
    void send(const Endpoint& to, ByteSpan pkt);
    void mark_dirty(Conn& c);
    void send_reset(const Endpoint& to, u16 conn_id, u16 ack_nr, TimePoint now);

    std::shared_ptr<const Config> cfg;
    Context::SendFn send_fn;
    std::function<void(std::shared_ptr<Stream>)> accept_handler;
    bool accepting = true;
    ContextStats counters;  // cumulative counters (streams/delays filled in by stats())
    Bytes out;              // scratch packet buffer

private:
    std::shared_ptr<Stream> make_stream(const Endpoint& remote, bool incoming);
    Conn* find(const Endpoint& ep, u16 id);
    void finish(const std::shared_ptr<Stream>& s, TimePoint now);
    void remove(const std::shared_ptr<Stream>& s);
    static Conn& conn_of(Stream& s);

    std::unordered_map<ConnKey, std::shared_ptr<Stream>, ConnKeyHash> conns_;
    std::vector<std::shared_ptr<Stream>> dirty_;
    size_t n_incoming_ = 0;
    size_t n_outgoing_ = 0;
    double rst_tokens_ = 20;
    TimePoint rst_last_{};
};

}  // namespace mn::utp::detail
