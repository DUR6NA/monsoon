// Conn: setup, the Stream API, the send path, timers and callback dispatch.
// The receive path and congestion control live in conn_recv.cpp.
#include <algorithm>
#include <cmath>
#include <limits>

#include "utp/conn.hpp"

namespace mn::utp::detail {

namespace {
i64 to_us(Duration d) { return std::chrono::duration_cast<Micros>(d).count(); }
u32 now_us32(TimePoint t) { return static_cast<u32>(to_us(t.time_since_epoch())); }
}  // namespace

Conn::Conn(Engine& e, std::shared_ptr<const Config> cfg, const Endpoint& remote, bool incoming)
    : eng_(&e), cfg_(std::move(cfg)), remote_(remote), incoming_(incoming),
      state_(incoming ? State::syn_recv : State::syn_sent) {
    const Config& c = *cfg_;
    rto_us_ = std::max<i64>(to_us(c.initial_rto), 1000);
    our_hist_.configure(c.base_delay_window);
    their_hist_.configure(c.base_delay_window);

    // Path MTU search bounds (uTP datagram sizes).
    const size_t abs_min = kHeaderSize + 64;
    size_t floor = std::max(c.min_packet_size, abs_min);
    if (remote.is_v6()) floor = std::max(floor, kMinIpv6PacketSize);
    size_t ceiling = std::max(c.max_packet_size, floor);
    if (!c.mtu_probing) {
        floor = ceiling = std::clamp(c.initial_packet_size, abs_min, size_t{65000});
    }
    mtu_floor_ = floor;
    mtu_ceiling_ = ceiling;
    mtu_target_ = std::clamp(c.initial_packet_size, floor + 1, std::max(ceiling, floor + 1));
    mtu_done_ = ceiling <= floor + kMtuPrecision;
    if (!mtu_done_ && mtu_target_ > ceiling) mtu_target_ = ceiling;

    cwnd_ = static_cast<double>(2 * std::max(c.initial_packet_size, mtu_floor_));
    ssthresh_ = std::numeric_limits<u32>::max();
    peer_wnd_ = static_cast<u32>(std::min<size_t>(c.recv_buffer, std::numeric_limits<u32>::max()));
    sack_scratch_.resize(kMaxSackBytes);
}

void Conn::start_outgoing(u16 recv_id, u16 seq, TimePoint now, std::function<void(Error)> on_connected) {
    recv_id_ = recv_id;
    send_id_ = static_cast<u16>(recv_id + 1);
    seq_nr_ = seq;
    syn_seq_ = seq;
    acked_seq_ = static_cast<u16>(seq - 1);
    last_ack_ = acked_seq_;
    on_connected_ = std::move(on_connected);
    connect_deadline_ = now + cfg_->connect_timeout;
    last_recv_ = now;
    pace_last_ = now;

    OutPacket syn;
    syn.type = PacketType::syn;
    syn.seq = seq_nr_++;
    outq_.push_back(std::move(syn));
    transmit(outq_.back(), now);
}

void Conn::start_incoming(const Packet& syn, TimePoint now) {
    recv_id_ = static_cast<u16>(syn.h.conn_id + 1);
    send_id_ = syn.h.conn_id;
    ack_nr_ = syn.h.seq_nr;
    peer_syn_seq_ = syn.h.seq_nr;
    seq_nr_ = static_cast<u16>(eng_->rand32());
    syn_seq_ = seq_nr_;
    acked_seq_ = static_cast<u16>(seq_nr_ - 1);
    last_ack_ = acked_seq_;
    peer_wnd_ = syn.h.wnd_size;
    last_recv_ = now;
    pace_last_ = now;
    // A half-open connection (SYN flood, initiator gone) expires if the
    // initiator never sends anything after our SYN-ACK.
    connect_deadline_ = now + std::max<Duration>(cfg_->connect_timeout * 5, Duration(30s));
    if (syn.h.timestamp_us != 0) {
        reply_micro_ = now_us32(now) - syn.h.timestamp_us;
        their_hist_.add(reply_micro_, now);
    }
    ++packets_received_;
    // The SYN-ACK is an ST_STATE carrying our initial sequence number (which
    // does not consume it) and acking the SYN.
    send_control(PacketType::state, syn_seq_, now);
}

// ---------------------------------------------------------------------------
// Stream API

void Conn::set_handlers(std::function<void(ByteSpan)> on_data, std::function<void()> on_writable,
                        std::function<void(Error)> on_close) {
    if (!eng_ || close_fired_ || user_reset_) return;
    if (in_callback_) {
        handlers_pending_ = true;
        pend_on_data_ = std::move(on_data);
        pend_on_writable_ = std::move(on_writable);
        pend_on_close_ = std::move(on_close);
        return;
    }
    on_data_ = std::move(on_data);
    on_writable_ = std::move(on_writable);
    on_close_ = std::move(on_close);
}

size_t Conn::write_capacity() const {
    if (!eng_ || finished_ || user_closed_ || close_requested_ || state_ == State::closed) return 0;
    size_t used = sendbuf_.size() + outq_payload_;
    return used >= cfg_->send_buffer ? 0 : cfg_->send_buffer - used;
}

size_t Conn::writable_threshold() const {
    return std::min(cfg_->send_buffer, std::max(packet_size(), cfg_->send_buffer / 4));
}

size_t Conn::write(ByteSpan data) {
    size_t n = std::min(data.size(), write_capacity());
    if (n < data.size()) want_writable_ = true;
    if (n == 0) return 0;
    sendbuf_.push(data.first(n));
    mark_dirty();
    return n;
}

void Conn::close() {
    if (!eng_ || dead_ || user_closed_ || user_reset_) return;
    user_closed_ = true;
    if (state_ == State::syn_sent) {
        // Nothing was established: abort quietly. on_connected will not fire.
        reset();
        return;
    }
    if (finished_) return;  // already ended (e.g. eof reported); the close is automatic
    close_requested_ = true;
    want_writable_ = false;
    mark_dirty();
}

void Conn::reset() {
    if (!eng_ || dead_ || user_reset_) return;
    user_reset_ = true;
    finished_ = true;
    ev_connected_ = ev_writable_ = ev_close_ = false;
    if (state_ != State::closed || linger_deadline_) reset_pending_ = true;
    state_ = State::closed;
    release_buffers();
    mark_dirty();
}

void Conn::set_read_paused(bool paused) {
    if (paused_ == paused) return;
    paused_ = paused;
    // Delivery of buffered data resumes from the next on_packet()/tick(); the
    // window update goes out once the data has been handed over.
}

void Conn::mark_dirty() {
    if (eng_) eng_->mark_dirty(*this);
}

u32 Conn::cap_by_rtt(u32 delay_us) const {
    // A one-way queuing delay is part of the round trip, so it can never exceed
    // RTT - min RTT. Timestamp-based estimates can: a peer whose clock steps
    // (libtorrent stamps packets with the wall clock, which NTP or VM time sync
    // can step by hundreds of ms) shifts every later sample by the step, and the
    // rolling base takes minutes to forget it. Without this bound LEDBAT would
    // throttle the upload to that peer for minutes over a phantom queue.
    if (!have_rtt_) return delay_us;
    const i64 slack = std::max(last_rtt_us_, srtt_us_) - min_rtt_us_;
    return static_cast<u32>(std::clamp<i64>(slack, 0, delay_us));
}

u32 Conn::adv_window() const {
    size_t used = reorder_bytes_ + pending_.size();
    if (used >= cfg_->recv_buffer) return 0;
    return static_cast<u32>(std::min<size_t>(cfg_->recv_buffer - used, std::numeric_limits<u32>::max()));
}

void Conn::release_buffers() {
    outq_.clear();
    n_need_resend_ = 0;
    sendbuf_.clear();
    reorder_.clear();
    reorder_bytes_ = 0;
    // A handler may still be reading a span into pending_ (reset() from inside
    // on_data); it is freed once the callback has returned.
    if (!in_callback_) pending_.clear();
    outq_payload_ = bytes_in_flight_ = payload_in_flight_ = 0;
    rto_deadline_.reset();
}

void Conn::fail(Error err) {
    if (dead_) return;
    if (!finished_) {
        finished_ = true;
        if (state_ == State::syn_sent) {
            ev_connected_ = true;
            connect_err_ = std::move(err);
        } else if (!user_reset_) {
            ev_close_ = true;
            close_err_ = std::move(err);
        }
    }
    state_ = State::closed;
    dead_ = true;
    release_buffers();
}

void Conn::on_reset_received() {
    if (dead_) return;
    fail(state_ == State::syn_sent ? Error(Errc::connection_refused, "uTP connection refused (ST_RESET)")
                                   : Error(Errc::connection_reset, "uTP connection reset by peer"));
}

void Conn::detach() {
    eng_ = nullptr;
    dead_ = true;
    finished_ = true;
    state_ = State::closed;
    release_buffers();
    on_data_ = nullptr;
    on_writable_ = nullptr;
    on_close_ = nullptr;
    on_connected_ = nullptr;
    pend_on_data_ = nullptr;
    pend_on_writable_ = nullptr;
    pend_on_close_ = nullptr;
}

bool Conn::removable(TimePoint now) const {
    if (dead_) return !ev_connected_ && !ev_close_ && !reset_pending_;
    return linger_deadline_ && now >= *linger_deadline_;
}

// ---------------------------------------------------------------------------
// Sending

size_t Conn::build_sack(u8* out, size_t max_bytes) const {
    max_bytes &= ~size_t{3};
    if (reorder_.empty() || max_bytes == 0) return 0;
    std::fill(out, out + max_bytes, u8{0});
    const u16 base = static_cast<u16>(ack_nr_ + 2);
    size_t highest = 0;
    bool any = false;
    for (const auto& kv : reorder_) {
        size_t d = seq_dist(base, kv.first);
        if (d >= max_bytes * 8) continue;
        out[d / 8] = static_cast<u8>(out[d / 8] | (1u << (d % 8)));
        highest = std::max(highest, d);
        any = true;
    }
    if (!any) return 0;
    return std::min(max_bytes, (highest / 32 + 1) * 4);
}

void Conn::after_send(TimePoint now, u32 wnd, size_t wire) {
    ack_now_ = false;
    ack_deferred_ = false;
    unacked_in_order_ = 0;
    last_send_ = now;
    last_adv_wnd_ = wnd;
    ++packets_sent_;
    pace_tokens_ -= static_cast<double>(wire);
}

void Conn::send_control(PacketType type, u16 seq, TimePoint now) {
    if (!eng_) return;
    Header h;
    h.type = type;
    h.conn_id = send_id_;
    h.timestamp_us = now_us32(now);
    h.timestamp_diff_us = reply_micro_;
    h.wnd_size = type == PacketType::reset ? 0 : adv_window();
    h.seq_nr = seq;
    h.ack_nr = ack_nr_;
    size_t sack_len = type == PacketType::state ? build_sack(sack_scratch_.data(), kMaxSackBytes) : 0;
    build_packet(eng_->out, h, ByteSpan(sack_scratch_.data(), sack_len), 0, {});
    eng_->send(remote_, eng_->out);
    if (type == PacketType::reset) ++eng_->counters.resets_sent;
    after_send(now, h.wnd_size, eng_->out.size());
}

void Conn::transmit(OutPacket& p, TimePoint now) {
    Header h;
    h.type = p.type;
    h.conn_id = p.type == PacketType::syn ? recv_id_ : send_id_;
    h.timestamp_us = now_us32(now);
    h.timestamp_diff_us = p.type == PacketType::syn ? 0 : reply_micro_;
    h.wnd_size = adv_window();
    h.seq_nr = p.seq;
    h.ack_nr = p.type == PacketType::syn ? 0 : ack_nr_;

    // Fit the SACK into the packet size this payload was cut for.
    size_t limit = std::max(packet_size(), kHeaderSize + p.payload.size());
    size_t room = limit - kHeaderSize - p.payload.size();
    size_t sack_len = 0;
    if (p.type != PacketType::syn && room >= 6) {
        sack_len = build_sack(sack_scratch_.data(), std::min(kMaxSackBytes, room - 2));
    }
    size_t padding = 0;
    if (p.mtu_probe) {
        size_t base = kHeaderSize + extension_overhead(sack_len, 0) + p.payload.size();
        if (p.probe_size > base + 1) padding = p.probe_size - base;
    }
    build_packet(eng_->out, h, ByteSpan(sack_scratch_.data(), sack_len), padding, p.payload);

    const bool retx = p.transmissions > 0;
    if (retx) {
        ++retransmits_;
        ++eng_->counters.retransmits;
        p.lost_mark = seq_nr_;
    } else {
        p.lost_mark = static_cast<u16>(p.seq + 1);
        bytes_sent_ += p.payload.size();
        eng_->counters.payload_sent += p.payload.size();
    }
    if (p.need_resend) {
        p.need_resend = false;
        --n_need_resend_;
    }
    ++p.transmissions;
    p.sent = now;
    p.wire = static_cast<u32>(eng_->out.size());
    bytes_in_flight_ += p.wire;
    payload_in_flight_ += p.payload.size();
    if (!rto_deadline_) rto_deadline_ = now + Micros(rto_us_);

    eng_->send(remote_, eng_->out);
    after_send(now, h.wnd_size, p.wire);
}

void Conn::refill_pacing(TimePoint now) {
    if (!cfg_->pacing || !have_rtt_ || srtt_us_ <= 0) {
        pace_tokens_ = 1e18;
        pace_last_ = now;
        return;
    }
    const double srtt_s = static_cast<double>(srtt_us_) / 1e6;
    const double rate = cwnd_ / srtt_s * (slow_start_ ? 2.0 : 1.25);
    const double burst = std::max(16.0 * static_cast<double>(packet_size()), rate * 0.05);
    if (pace_tokens_ > burst) pace_tokens_ = burst;
    double dt = std::chrono::duration<double>(now - pace_last_).count();
    if (dt > 0) pace_tokens_ = std::min(burst, pace_tokens_ + rate * dt);
    pace_last_ = now;
}

bool Conn::may_send(size_t wire, size_t payload, TimePoint now) {
    if (payload_in_flight_ + payload > peer_wnd_ && payload > 0) {
        if (payload_in_flight_ > 0) {
            limit_ = SendLimit::peer_window;
            return false;
        }
        // Zero (or too small) window with nothing outstanding: probe on a timer.
        if (!zw_allow_) {
            if (!zw_deadline_) zw_deadline_ = now + zw_interval_;
            limit_ = SendLimit::peer_window;
            return false;
        }
    }
    if (bytes_in_flight_ > 0) {
        if (static_cast<double>(bytes_in_flight_ + wire) > cwnd_) {
            limit_ = SendLimit::congestion_window;
            last_cwnd_full_ = now;
            return false;
        }
        if (pace_tokens_ <= 0) {
            limit_ = SendLimit::pacing;
            return false;
        }
    }
    return true;
}

void Conn::send_pending(TimePoint now, bool force_ack) {
    if (!eng_) return;
    if (reset_pending_) {
        reset_pending_ = false;
        send_control(PacketType::reset, seq_nr_, now);
        dead_ = true;
        return;
    }
    if (dead_ || state_ == State::syn_sent) return;
    if (syn_ack_pending_) {
        syn_ack_pending_ = false;
        send_control(PacketType::state, syn_seq_, now);
    }

    refill_pacing(now);
    bool sent_any = false;
    limit_ = SendLimit::idle;
    const bool established = state_ == State::connected;

    // 1. Retransmissions, oldest first. One fast retransmission per call may
    //    exceed the windows (as in TCP and libtorrent): after a loss the halved
    //    window is often still below the bytes in flight, partly packets the
    //    peer holds but cannot report (libutp's SACK covers only 30 packets),
    //    and waiting would turn every loss into a retransmission timeout. The
    //    receiver keeps room for the hole, so the peer window allows it too.
    if (established && n_need_resend_ > 0) {
        bool bypass_used = false;
        for (auto& p : outq_) {
            if (!p.need_resend) continue;
            const bool zw = payload_in_flight_ == 0 && p.payload.size() > peer_wnd_;
            const bool bypass = p.fast && !bypass_used;
            if (!bypass && !may_send(p.wire ? p.wire : kHeaderSize + p.payload.size(), p.payload.size(), now)) {
                break;
            }
            if (bypass) bypass_used = true;
            p.fast = false;
            if (zw) {
                zw_allow_ = false;
                p.zw_probe = true;
            }
            transmit(p, now);
            sent_any = true;
            if (n_need_resend_ == 0) break;
        }
    }

    // 2. New data, cut into full packets.
    while (established && limit_ == SendLimit::idle && !sendbuf_.empty()) {
        if (outq_.size() >= kMaxOutPackets) {
            limit_ = SendLimit::congestion_window;
            break;
        }
        // SACK room is reserved only while we hold out-of-order data.
        const size_t sack_room = reorder_.empty() ? 0 : 2 + 8;
        const size_t max_payload = packet_size() - kHeaderSize - sack_room;
        size_t n = std::min(sendbuf_.size(), max_payload);
        if (payload_in_flight_ == 0 && peer_wnd_ > 0 && n > peer_wnd_) n = peer_wnd_;
        bool probe = !mtu_done_ && !probe_in_flight_ && have_rtt_ && n == max_payload &&
                     sendbuf_.size() >= 2 * max_payload;
        size_t wire = probe ? mtu_target_ : kHeaderSize + sack_room + n;
        if (probe && !may_send(wire, n, now)) {
            limit_ = SendLimit::idle;
            probe = false;
            wire = kHeaderSize + sack_room + n;
        }
        const bool zw = payload_in_flight_ == 0 && n > peer_wnd_;
        if (!may_send(wire, n, now)) break;

        OutPacket p;
        p.type = PacketType::data;
        p.seq = seq_nr_++;
        p.payload.resize(n);
        sendbuf_.peek(p.payload.data(), n);
        sendbuf_.pop(n);
        outq_payload_ += n;
        if (probe) {
            p.mtu_probe = true;
            p.probe_size = static_cast<u32>(mtu_target_);
            probe_in_flight_ = true;
            ++mtu_probes_;
        }
        if (zw) {
            zw_allow_ = false;
            p.zw_probe = true;
        }
        outq_.push_back(std::move(p));
        transmit(outq_.back(), now);
        sent_any = true;
    }
    if (sendbuf_.empty()) sendbuf_.shrink();

    // 3. FIN once everything queued has been packetized.
    if (established && close_requested_ && !fin_queued_ && sendbuf_.empty() &&
        outq_.size() < kMaxOutPackets) {
        OutPacket fin;
        fin.type = PacketType::fin;
        fin.seq = seq_nr_++;
        fin_seq_ = fin.seq;
        fin_queued_ = true;
        outq_.push_back(std::move(fin));
        transmit(outq_.back(), now);
        sent_any = true;
    }

    if (state_ == State::syn_recv && (!sendbuf_.empty() || close_requested_)) limit_ = SendLimit::handshake;
    if (state_ == State::closed) limit_ = SendLimit::closed;

    // 4. A bare ACK if nothing above carried one.
    if (!sent_any) {
        if (ack_now_ || (force_ack && ack_deferred_)) {
            send_control(PacketType::state, seq_nr_, now);
        } else if (ack_deferred_) {
            mark_dirty();
        }
    }
}

// ---------------------------------------------------------------------------
// Timers

void Conn::tick(TimePoint now) {
    if (!eng_ || dead_) return;

    if (state_ == State::syn_sent) {
        if (now >= connect_deadline_) {
            fail(Error(Errc::timed_out, "uTP connect timed out"));
            return;
        }
        if (syn_resend_now_ || (rto_deadline_ && now >= *rto_deadline_)) {
            syn_resend_now_ = false;
            if (syn_retries_ >= cfg_->max_syn_retries) {
                fail(Error(Errc::timed_out, "uTP connect timed out"));
                return;
            }
            ++syn_retries_;
            rto_us_ = std::min(rto_us_ * 2, to_us(cfg_->max_rto));
            OutPacket& syn = outq_.front();
            bytes_in_flight_ -= syn.wire;
            rto_deadline_.reset();
            transmit(syn, now);
        }
        return;
    }

    if (state_ == State::syn_recv && now >= connect_deadline_) {
        fail(Error(Errc::timed_out, "uTP handshake not completed"));
        return;
    }

    if (rto_deadline_ && now >= *rto_deadline_) {
        if (bytes_in_flight_ > 0) {
            on_timeout(now);
            if (dead_) return;
        } else {
            rto_deadline_.reset();
        }
    }

    if (zw_deadline_ && now >= *zw_deadline_) {
        zw_deadline_.reset();
        zw_allow_ = true;
        zw_interval_ = std::min<Duration>(zw_interval_ * 2, Duration(15s));
        mark_dirty();
    }

    if (cfg_->idle_timeout > Duration::zero() && state_ != State::closed &&
        now - last_recv_ >= cfg_->idle_timeout) {
        fail(Error(Errc::timed_out, "uTP connection idle"));
        return;
    }

    if (close_requested_ && !close_deadline_) close_deadline_ = now + cfg_->close_timeout;
    if (close_deadline_ && now >= *close_deadline_ && state_ != State::closed) {
        fail(Error(Errc::timed_out, "uTP close timed out"));
        return;
    }

    if ((state_ == State::connected || state_ == State::syn_recv) &&
        now - last_send_ >= cfg_->keepalive_interval) {
        ack_now_ = true;
    }
}

// ---------------------------------------------------------------------------
// Callback dispatch (only from Context::on_packet / Context::tick)

void Conn::dispatch() {
    if (!eng_) return;
    std::shared_ptr<Stream> keep = self.lock();
    in_callback_ = true;

    if (ev_connected_) {
        ev_connected_ = false;
        auto cb = std::move(on_connected_);
        on_connected_ = nullptr;
        if (cb) cb(connect_err_);
        if (!eng_) return;
    }

    // In-order data. Stops as soon as the user pauses, resets or the stream ends.
    while (!pending_.empty() && !paused_ && !user_reset_ && !close_fired_ && on_data_ && eng_) {
        ByteSpan chunk = pending_.front();
        chunk = chunk.first(std::min<size_t>(chunk.size(), 256 * 1024));
        auto& fn = on_data_;
        fn(chunk);
        if (!eng_) return;
        pending_.pop(chunk.size());
    }
    if (!eng_) return;
    if (pending_.empty()) pending_.shrink();

    // Window update once the reader drained a buffer that had throttled the peer.
    if (!finished_ && state_ != State::syn_sent) {
        const u32 wnd = adv_window();
        const size_t pkt = packet_size();
        if ((last_adv_wnd_ < pkt && wnd >= pkt) ||
            (wnd > last_adv_wnd_ && wnd - last_adv_wnd_ >= cfg_->recv_buffer / 2)) {
            ack_now_ = true;
            mark_dirty();
        }
    }

    // Remote end of stream: every byte before the FIN has been handed over.
    if (eof_reached_ && pending_.empty() && !finished_ && !user_closed_) {
        finished_ = true;
        ev_close_ = true;
        close_err_ = Error(Errc::eof);
        close_requested_ = true;  // send our own FIN after whatever is still queued
        mark_dirty();
    }

    if (ev_writable_) {
        ev_writable_ = false;
        if (on_writable_ && !finished_ && !user_closed_) {
            auto& fn = on_writable_;
            fn();
            if (!eng_) return;
        }
    }

    if (ev_close_) {
        ev_close_ = false;
        close_fired_ = true;
        auto cb = std::move(on_close_);
        on_close_ = nullptr;
        if (cb) cb(close_err_);
        if (!eng_) return;
    }

    in_callback_ = false;
    if (handlers_pending_) {
        handlers_pending_ = false;
        if (!close_fired_ && !user_reset_) {
            on_data_ = std::move(pend_on_data_);
            on_writable_ = std::move(pend_on_writable_);
            on_close_ = std::move(pend_on_close_);
        }
        pend_on_data_ = nullptr;
        pend_on_writable_ = nullptr;
        pend_on_close_ = nullptr;
    }
    // Release the handlers once the stream can no longer call them, so handlers
    // that capture the stream's shared_ptr do not keep it alive.
    if (close_fired_ || user_reset_ || (finished_ && dead_)) {
        on_data_ = nullptr;
        on_writable_ = nullptr;
        on_close_ = nullptr;
        on_connected_ = nullptr;
    }
}

StreamStats Conn::stats() const {
    StreamStats s;
    s.rtt = Micros(srtt_us_);
    s.rtt_var = Micros(rttvar_us_);
    s.min_rtt = Micros(min_rtt_us_);
    s.rto = Micros(rto_us_);
    s.cwnd = static_cast<size_t>(cwnd_);
    s.ssthresh = ssthresh_;
    s.slow_start = slow_start_;
    s.bytes_in_flight = bytes_in_flight_;
    s.peer_window = peer_wnd_;
    s.advertised_window = adv_window();
    s.our_delay = Micros(our_delay_us());
    s.their_delay = Micros(their_delay_us());
    s.retransmits = retransmits_;
    s.fast_retransmits = fast_retransmits_;
    s.timeouts = timeouts_;
    s.loss_events = loss_events_;
    s.dup_acks = dup_ack_count_;
    s.duplicate_packets = dup_packets_;
    s.out_of_order_packets = ooo_packets_;
    s.packets_sent = packets_sent_;
    s.packets_received = packets_received_;
    s.bytes_sent = bytes_sent_;
    s.bytes_received = bytes_received_;
    s.send_buffer_used = sendbuf_.size() + outq_payload_;
    s.send_buffer_size = cfg_->send_buffer;
    s.recv_buffer_used = reorder_bytes_ + pending_.size();
    s.recv_buffer_size = cfg_->recv_buffer;
    s.mtu = mtu_floor_;
    s.mtu_ceiling = mtu_ceiling_;
    s.mtu_search_done = mtu_done_;
    s.mtu_probes = mtu_probes_;
    s.mtu_probes_lost = mtu_probes_lost_;
    s.read_paused = paused_;
    if (is_closed()) {
        s.send_limit = SendLimit::closed;
    } else if (state_ == State::syn_sent || (state_ == State::syn_recv && !sendbuf_.empty())) {
        s.send_limit = SendLimit::handshake;
    } else if (sendbuf_.empty() && n_need_resend_ == 0) {
        s.send_limit = SendLimit::idle;
    } else {
        s.send_limit = limit_ == SendLimit::idle ? SendLimit::congestion_window : limit_;
    }
    return s;
}

}  // namespace mn::utp::detail
