// uTP: the Micro Transport Protocol (BEP 29) with LEDBAT congestion control
// (RFC 6817). Sans-IO: this module never touches sockets or clocks.
//
// The engine owns one Context per UDP socket. It feeds received datagrams into
// on_packet(), calls tick() every 20-50 ms, and calls flush() after it has
// processed a batch of datagrams or written to streams. Outgoing datagrams are
// emitted through the SendFn.
//
// Callback rules
//  * Stream handlers (on_data / on_writable / on_close), connect()'s
//    on_connected and the accept handler are only invoked from inside
//    Context::on_packet() and Context::tick(). They are never invoked from
//    write(), close(), reset(), set_read_paused(), connect() or flush(), and
//    never after the Context is destroyed.
//  * The SendFn may be called from on_packet(), tick(), flush() and connect().
//    write()/close()/reset() only queue work; it goes out on the next
//    on_packet()/flush()/tick(), with an accurate timestamp. Small writes made
//    between two flushes are coalesced into full packets.
//  * Handlers may call any Stream/Context method (write, close, reset,
//    set_read_paused, connect, set_handlers...) but must not destroy the Context.
//  * Each stream reports its end exactly once, except after a local reset():
//      - outgoing stream that never connects: on_connected(error), no on_close
//      - otherwise on_close(): Errc::eof (remote closed; all data delivered),
//        Errc::ok (our close() completed), connection_reset, timed_out,
//        protocol_error.
//    After that no further callbacks fire and the handlers are released (so
//    they may safely capture the stream's shared_ptr).
//
// Protocol notes
//  * A remote ST_FIN ends the stream (BitTorrent semantics, no half-close):
//    on_close(eof) fires once every byte before it was delivered; data already
//    queued is still sent before our own FIN, but write() then returns 0.
//  * An accepted stream holds outgoing data until the initiator's first packet
//    confirms the handshake (as libutp does); in BitTorrent the initiator
//    always speaks first.
//  * Path-MTU probes are ordinary data packets padded with ignorable
//    extensions, so a lost probe is resent unpadded under the same sequence
//    number. Interop-tested against libutp (ucat) and libtorrent 2.1.
#pragma once

#include <functional>
#include <memory>

#include "base/endpoint.hpp"
#include "base/error.hpp"
#include "base/types.hpp"

namespace mn::utp {

struct Config {
    // Packet sizes are uTP datagram sizes (UDP payload including the 20-byte
    // uTP header). Data starts at the path-MTU floor and padded probes binary-
    // search upward, the first one at initial_packet_size (usually confirmed
    // within an RTT or two of bulk transfer). The socket should set DF.
    size_t initial_packet_size = 1400;
    size_t min_packet_size = 548;   // 576 (IPv4 minimum MTU) - 20 (IP) - 8 (UDP); IPv6 uses >= 1232
    size_t max_packet_size = 1452;  // 1500 - 40 (IPv6) - 8 (UDP)
    bool mtu_probing = true;        // false: every packet uses initial_packet_size

    Duration target_delay = 100ms;  // LEDBAT queuing-delay target
    size_t gain = 3000;             // max cwnd increase per RTT in bytes (libutp's MAX_CWND_INCREASE)
    Duration base_delay_window = 2min;  // base-delay rolling-minimum history

    size_t send_buffer = 1 << 20;   // unsent + unacknowledged bytes per stream
    size_t recv_buffer = 1 << 20;   // advertised receive window per stream

    Duration connect_timeout = 6s;  // overall deadline for the SYN handshake
    int max_syn_retries = 3;
    Duration initial_rto = 1s;
    Duration min_rto = 500ms;
    Duration max_rto = 60s;
    int max_timeouts = 7;           // consecutive RTOs without progress before timed_out
    Duration keepalive_interval = 29s;  // keeps NAT mappings alive
    Duration idle_timeout = 0s;     // 0 = disabled; else close if nothing is received for this long
    Duration close_timeout = 30s;   // a graceful close gives up after this
    Duration linger = 3s;           // after the close completes, keep acking stray FINs
    bool pacing = true;             // spread bursts over the RTT instead of sending cwnd at once
    int ack_every = 2;              // ack in-order data immediately every N packets (rest at flush)
    size_t max_streams = 4096;      // incoming SYNs beyond this are refused
    bool reset_unknown = true;      // answer data for unknown connections with ST_RESET (rate-limited)

    // Source of connection ids and initial sequence numbers. Empty: mn::random_u32.
    std::function<u32()> random;
};

// What currently stops a stream from sending faster. This is the main input for
// "why is this transfer slow" diagnostics.
enum class SendLimit : u8 {
    idle,               // nothing to send (application-limited)
    handshake,          // still connecting (or waiting for the initiator's first packet)
    congestion_window,  // LEDBAT/loss congestion window is full (path congested or delay above target)
    peer_window,        // the peer's advertised receive window is full (peer is slow to read)
    pacing,             // pacing is spreading the window over the RTT
    closed,
};
const char* send_limit_name(SendLimit l);

struct StreamStats {
    Duration rtt{};      // smoothed round-trip time (0 until measured)
    Duration rtt_var{};
    Duration min_rtt{};
    Duration rto{};
    size_t cwnd = 0;     // congestion window, bytes
    size_t ssthresh = 0;
    bool slow_start = false;
    size_t bytes_in_flight = 0;
    size_t peer_window = 0;        // receive window the peer advertised
    size_t advertised_window = 0;  // receive window we advertise
    // Queuing delays from one-way timestamps against a rolling base, bounded by
    // RTT - min RTT (which also defuses peers whose clocks step).
    Duration our_delay{};    // on our sending path (LEDBAT input; uplink congestion)
    Duration their_delay{};  // on the peer->us path (downlink congestion)
    u64 retransmits = 0;     // packets retransmitted
    u64 fast_retransmits = 0;
    u64 timeouts = 0;        // retransmission timeouts
    u64 loss_events = 0;     // window reductions due to loss
    u64 dup_acks = 0;
    u64 duplicate_packets = 0;  // data packets received more than once
    u64 out_of_order_packets = 0;
    u64 packets_sent = 0;
    u64 packets_received = 0;
    u64 bytes_sent = 0;      // payload bytes, first transmissions only
    u64 bytes_received = 0;  // payload bytes delivered in order
    size_t send_buffer_used = 0;
    size_t send_buffer_size = 0;
    size_t recv_buffer_used = 0;  // out-of-order + undelivered (paused) bytes
    size_t recv_buffer_size = 0;
    size_t mtu = 0;           // current data packet size (path-MTU floor)
    size_t mtu_ceiling = 0;   // smallest size known (or assumed) not to fit
    bool mtu_search_done = false;
    u64 mtu_probes = 0;
    u64 mtu_probes_lost = 0;
    bool read_paused = false;
    SendLimit send_limit = SendLimit::idle;
};

struct ContextStats {
    size_t streams = 0;
    size_t incoming_streams = 0;
    size_t outgoing_streams = 0;
    u64 packets_in = 0;   // datagrams consumed as uTP
    u64 packets_out = 0;
    u64 bytes_in = 0;     // UDP payload bytes
    u64 bytes_out = 0;
    u64 retransmits = 0;
    u64 timeouts = 0;
    u64 rejected_packets = 0;  // malformed for their connection, invalid acks, unknown connections
    u64 syns_refused = 0;
    u64 resets_sent = 0;
    u64 resets_received = 0;
    Duration avg_queuing_delay{};  // mean our_delay over streams that are sending
    Duration avg_their_delay{};    // mean their_delay over streams that are receiving
    u64 payload_sent = 0;
    u64 payload_received = 0;
};

namespace detail {
class Conn;
class Engine;
}  // namespace detail

class Stream {
public:
    ~Stream();
    Stream(const Stream&) = delete;
    Stream& operator=(const Stream&) = delete;

    // Replaces the handlers. Safe to call from inside a handler.
    void set_handlers(std::function<void(ByteSpan)> on_data, std::function<void()> on_writable,
                      std::function<void(Error)> on_close);

    // Copies as much of `data` as fits in the send buffer and returns the number
    // of bytes accepted. After a short write, on_writable fires once space frees up.
    size_t write(ByteSpan data);
    size_t write_capacity() const;

    // Graceful close: queued data is sent, then ST_FIN. on_close(ok) fires when
    // the FIN is acknowledged (or eof if the peer closed first).
    void close();
    // Abortive close: sends ST_RESET, discards buffers. No callbacks fire afterwards.
    void reset();

    // While paused, received data is buffered (up to recv_buffer) instead of
    // delivered, and the advertised window shrinks accordingly.
    void set_read_paused(bool paused);
    bool read_paused() const;

    Endpoint remote() const;
    bool is_connected() const;  // handshake done and not closed
    bool is_incoming() const;
    bool is_closed() const;     // closed, reset, failed or the Context is gone
    StreamStats stats() const;

private:
    friend class detail::Engine;
    explicit Stream(std::unique_ptr<detail::Conn> c);
    std::unique_ptr<detail::Conn> c_;
};

class Context {
public:
    using SendFn = std::function<void(const Endpoint&, ByteSpan)>;

    explicit Context(SendFn send, Config cfg = {});
    ~Context();
    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;

    // Returns true if the datagram was consumed as uTP: a valid v1 header that
    // belongs to a known connection, or an ST_SYN. Datagrams for unknown
    // connections return false (an ST_RESET may still be sent, rate-limited).
    bool on_packet(const Endpoint& from, ByteSpan data, TimePoint now);
    // Sends queued data and delayed ACKs. Call after a batch of on_packet()
    // calls and after writing to streams outside of callbacks.
    void flush(TimePoint now);
    // Timers: retransmissions, SYN retries, keepalives, delayed delivery after
    // set_read_paused(false), closing. Call every 20-50 ms.
    void tick(TimePoint now);

    // Starts a connection; the SYN is sent immediately. on_connected fires from
    // on_packet()/tick() with Errc::ok, timed_out or connection_refused.
    // Returns nullptr if the stream limit is reached.
    std::shared_ptr<Stream> connect(const Endpoint& to, TimePoint now,
                                    std::function<void(Error)> on_connected);

    void set_accept_handler(std::function<void(std::shared_ptr<Stream>)> handler);
    void set_accepting(bool accepting);

    ContextStats stats() const;
    const Config& config() const;

    // Cheap header check (valid v1 type/version byte and length), for dispatch.
    static bool looks_like_utp(ByteSpan data);

private:
    std::unique_ptr<detail::Engine> e_;
};

}  // namespace mn::utp
