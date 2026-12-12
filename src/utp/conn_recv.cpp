// Conn: the receive path, acknowledgement processing, loss detection,
// LEDBAT congestion control, retransmission timeouts and path-MTU search.
#include <algorithm>
#include <cstdlib>

#include "utp/conn.hpp"

namespace mn::utp::detail {

namespace {
i64 to_us(Duration d) { return std::chrono::duration_cast<Micros>(d).count(); }
u32 now_us32(TimePoint t) { return static_cast<u32>(to_us(t.time_since_epoch())); }
// Leave slow start once the queuing delay reaches this fraction of the target:
// the delay signal lags by an RTT while the window doubles every RTT.
constexpr double kSlowStartExit = 0.5;
// How far behind acked_seq_ a stale (reordered) ack may be and still have its
// payload accepted.
constexpr u16 kStaleAckWindow = 4096;
}  // namespace

void Conn::incoming(const Packet& pk, TimePoint now) {
    if (!eng_ || dead_) return;
    const Header& h = pk.h;
    ++packets_received_;
    last_recv_ = now;

    // One-way delay samples. reply_micro_ (peer->us delay plus clock offset) is
    // echoed back in timestamp_difference; the peer's echo of ours is the
    // our->peer delay sample LEDBAT runs on.
    if (h.timestamp_us != 0) {
        reply_micro_ = now_us32(now) - h.timestamp_us;
        const bool had = their_hist_.valid();
        const u32 prev = their_hist_.base();
        their_hist_.add(reply_micro_, now);
        // If the peer->us base delay keeps falling, the peer's clock runs slower
        // than ours, which inflates our->peer samples by the same amount.
        if (had && wrap_less32(their_hist_.base(), prev)) {
            const u32 drift = prev - their_hist_.base();
            if (drift <= 10'000) our_hist_.shift(drift);
        }
    }
    // 0 means "no sample yet"; some uTorrent versions send INT_MAX when
    // uninitialized (the same workaround libtorrent applies).
    if (h.timestamp_diff_us != 0 && h.timestamp_diff_us != 0x7FFFFFFFu && h.type != PacketType::syn) {
        our_hist_.add(h.timestamp_diff_us, now);
    }

    if (h.type == PacketType::syn) {
        // A retransmitted SYN means our SYN-ACK was lost: repeat it, with our
        // initial sequence number so the initiator's ack_nr starts right.
        if (incoming_ && state_ == State::syn_recv && h.seq_nr == peer_syn_seq_) {
            syn_ack_pending_ = true;
        }
        return;
    }
    if (h.type == PacketType::reset) return;  // the engine handles resets

    if (state_ == State::syn_sent) {
        if (h.type == PacketType::state && h.ack_nr == syn_seq_) {
            state_ = State::connected;
            ack_nr_ = static_cast<u16>(h.seq_nr - 1);
            peer_wnd_ = h.wnd_size;
            process_ack(h.ack_nr, {}, now, false);
            ev_connected_ = true;
            connect_err_ = Error{};
            last_send_ = now;
        } else if (h.type == PacketType::data || h.type == PacketType::fin) {
            // The acceptor is already sending, so its SYN-ACK was lost. We cannot
            // know its first sequence number from a data packet: ask again.
            syn_resend_now_ = true;
        }
        return;
    }

    // The ack must cover something we sent: within [acked_seq_, seq_nr_ - 1].
    // A slightly stale ack (reordered behind a newer one) is ignored, but the
    // packet's payload is still used.
    const u16 ahead = seq_dist(acked_seq_, h.ack_nr);
    const u16 outstanding = seq_dist(acked_seq_, static_cast<u16>(seq_nr_ - 1));
    const bool ack_valid = ahead <= outstanding;
    if (!ack_valid && !(seq_less(h.ack_nr, acked_seq_) && seq_dist(h.ack_nr, acked_seq_) <= kStaleAckWindow)) {
        ++eng_->counters.rejected_packets;
        return;
    }

    if (state_ == State::syn_recv) {
        // First packet from the initiator after our SYN-ACK: established.
        state_ = State::connected;
        mark_dirty();
    }

    if (ack_valid) {
        peer_wnd_ = h.wnd_size;
        process_ack(h.ack_nr, pk.sack, now, h.type == PacketType::state);
        if (dead_) return;
    }
    if (h.type == PacketType::data || h.type == PacketType::fin) {
        last_data_recv_ = now;
        receive_data(pk);
    }
}

void Conn::receive_data(const Packet& pk) {
    const Header& h = pk.h;
    const u16 d = seq_dist(ack_nr_, h.seq_nr);
    if (d == 0 || d >= 0x8000) {  // already received
        ++dup_packets_;
        ack_now_ = true;
        return;
    }
    if (got_fin_ && seq_greater(h.seq_nr, eof_seq_)) {  // beyond the end of the stream
        ack_now_ = true;
        return;
    }
    if (d > kReorderLimit) {
        ++eng_->counters.rejected_packets;
        ack_now_ = true;
        return;
    }
    if (h.type == PacketType::fin) {
        if (!got_fin_) {
            got_fin_ = true;
            eof_seq_ = h.seq_nr;
            for (auto it = reorder_.begin(); it != reorder_.end();) {
                if (seq_greater(it->first, eof_seq_)) {
                    reorder_bytes_ -= it->second.size();
                    it = reorder_.erase(it);
                } else {
                    ++it;
                }
            }
        } else if (h.seq_nr != eof_seq_) {
            ack_now_ = true;
            return;
        }
    }

    const ByteSpan payload = pk.payload;
    const size_t buffered = pending_.size() + reorder_bytes_;
    if (d == 1) {
        // In order. Data that cannot be handed over right away must fit the
        // window we advertised.
        const bool deliverable = !paused_ && on_data_ && !finished_;
        if (!deliverable && !payload.empty() && buffered + payload.size() > cfg_->recv_buffer) {
            ack_now_ = true;
            return;
        }
        accept_in_order(payload);
        ack_nr_ = h.seq_nr;
        while (!reorder_.empty()) {
            auto it = reorder_.find(static_cast<u16>(ack_nr_ + 1));
            if (it == reorder_.end()) break;
            reorder_bytes_ -= it->second.size();
            accept_in_order(it->second);
            ack_nr_ = it->first;
            reorder_.erase(it);
        }
        if (got_fin_ && ack_nr_ == eof_seq_) eof_reached_ = true;
        ++unacked_in_order_;
        if (!reorder_.empty() || eof_reached_ || unacked_in_order_ >= std::max(1, cfg_->ack_every)) {
            ack_now_ = true;
        } else {
            ack_deferred_ = true;
        }
    } else {
        ++ooo_packets_;
        auto [it, inserted] = reorder_.try_emplace(h.seq_nr);
        if (!inserted) {
            ++dup_packets_;
        } else if (buffered + payload.size() > cfg_->recv_buffer) {
            reorder_.erase(it);  // over our window: the sender will retransmit
        } else {
            it->second.assign(payload.begin(), payload.end());
            reorder_bytes_ += payload.size();
        }
        ack_now_ = true;  // immediately, with a SACK, to drive fast retransmit
    }
}

void Conn::accept_in_order(ByteSpan payload) {
    if (payload.empty()) return;
    bytes_received_ += payload.size();
    if (eng_) eng_->counters.payload_received += payload.size();
    if (finished_) return;  // nobody left to deliver to
    pending_.push(payload);
}

void Conn::process_ack(u16 ack, ByteSpan sack, TimePoint now, bool pure_ack) {
    size_t acked_bytes = 0;
    bool progress = false;
    bool have_sample = false;
    TimePoint newest{};
    i64 sample = 0;

    auto ack_one = [&](OutPacket& p) {
        if (p.need_resend) {
            p.need_resend = false;
            --n_need_resend_;
        } else {
            bytes_in_flight_ -= p.wire;
            payload_in_flight_ -= p.payload.size();
        }
        outq_payload_ -= p.payload.size();
        acked_bytes += p.wire;
        // An ack that comes back sooner than the minimum RTT after a
        // retransmission is for the original; its send time is unknown, so it
        // must not advance the reordering clock (as in RACK).
        if (p.sent > latest_acked_sent_ &&
            (p.transmissions == 1 || (have_rtt_ && now - p.sent >= Micros(min_rtt_us_)))) {
            latest_acked_sent_ = p.sent;
        }
        // Karn: only packets sent exactly once give unambiguous RTT samples.
        if (p.transmissions == 1 && (!have_sample || p.sent >= newest)) {
            newest = p.sent;
            sample = to_us(now - p.sent);
            have_sample = true;
        }
        if (p.mtu_probe) {
            p.mtu_probe = false;
            probe_in_flight_ = false;
            mtu_probe_succeeded(p.probe_size);
        }
        p.acked = true;
        Bytes().swap(p.payload);
    };

    const u16 n = seq_dist(acked_seq_, ack);
    for (u16 i = 0; i < n && !outq_.empty(); ++i) {
        OutPacket& p = outq_.front();
        if (!p.acked) ack_one(p);
        if (p.type == PacketType::fin) fin_acked_ = true;
        outq_.pop_front();
        progress = true;
    }
    acked_seq_ = ack;

    // Selective ACK: bit i covers ack + 2 + i, i.e. outq_[i + 1].
    if (!sack.empty() && outq_.size() > 1) {
        const size_t bits = std::min(sack.size() * 8, outq_.size() - 1);
        for (size_t i = 0; i < bits; ++i) {
            if (((sack[i / 8] >> (i % 8)) & 1u) == 0) continue;
            OutPacket& p = outq_[i + 1];
            if (!p.acked) ack_one(p);
        }
    }

    if (have_sample) update_rtt(sample);
    if (progress) {
        dup_acks_ = 0;
        consecutive_timeouts_ = 0;
        if (have_rtt_) {
            const i64 rto = srtt_us_ + 4 * rttvar_us_;
            rto_us_ = std::clamp(rto, to_us(cfg_->min_rto), to_us(cfg_->max_rto));
        }
        rto_deadline_.reset();
        if (bytes_in_flight_ > 0) rto_deadline_ = now + Micros(rto_us_);
    } else if (pure_ack && ack == last_ack_ && bytes_in_flight_ > 0) {
        ++dup_acks_;
        ++dup_ack_count_;
    }
    if (bytes_in_flight_ == 0) rto_deadline_.reset();
    last_ack_ = ack;

    if (!sack.empty() || dup_acks_ >= 3) detect_losses(sack.empty() && dup_acks_ >= 3);
    // A retransmitted first hole that is still missing more than an RTT later,
    // while duplicate acks keep arriving, was lost again. SACK cannot tell us
    // (libutp's SACK only covers the 30 packets after the hole, and everything
    // sent after the retransmission lies beyond that), so without this rule
    // every lost retransmission would cost a retransmission timeout.
    if (dup_acks_ >= 3 && have_rtt_ && !outq_.empty()) {
        OutPacket& f = outq_.front();
        const i64 wait_us = srtt_us_ + std::max(srtt_us_ / 4, 4 * rttvar_us_);
        if (!f.acked && !f.need_resend && f.transmissions >= 2 && now - f.sent >= Micros(wait_us)) {
            dup_acks_ = 0;
            ++fast_retransmits_;
            declare_lost(f);
        }
    }
    if (acked_bytes > 0) update_cwnd(acked_bytes, now);

    // The peer's window reopened: probes it dropped while full go out again now
    // instead of waiting for a backed-off retransmission timeout.
    if (peer_wnd_ >= packet_size()) {
        zw_interval_ = 1s;
        zw_deadline_.reset();
        zw_allow_ = false;
        for (auto& p : outq_) {
            if (p.zw_probe && !p.acked && !p.need_resend && now - p.sent >= Micros(std::max<i64>(srtt_us_, 1000))) {
                p.zw_probe = false;
                p.need_resend = true;
                ++n_need_resend_;
                bytes_in_flight_ -= p.wire;
                payload_in_flight_ -= p.payload.size();
            }
        }
    }

    if (fin_acked_ && !linger_deadline_) {
        // Our FIN (and with it everything we sent) is acknowledged.
        if (user_closed_ && !finished_) {
            finished_ = true;
            ev_close_ = true;
            close_err_ = Error{};
        }
        state_ = State::closed;
        linger_deadline_ = now + cfg_->linger;
        close_deadline_.reset();
        rto_deadline_.reset();
    }

    if (want_writable_ && write_capacity() >= writable_threshold()) {
        want_writable_ = false;
        ev_writable_ = true;
    }
}

void Conn::detect_losses(bool dup_rule) {
    const size_t n = outq_.size();
    if (n == 0) return;
    // suffix[i] = acknowledged packets at index >= i.
    thread_local std::vector<u32> suffix;
    suffix.assign(n + 1, 0);
    for (size_t i = n; i-- > 0;) suffix[i] = suffix[i + 1] + (outq_[i].acked ? 1u : 0u);

    // Reordering window (as in RACK): a packet is only declared lost once
    // packets sent sufficiently later than it were acknowledged, so mild
    // reordering does not trigger spurious retransmissions and window cuts.
    const Duration reo_wnd = have_rtt_ ? Duration(Micros(std::min<i64>(min_rtt_us_ / 4, 50'000))) : Duration{};

    const u16 front = outq_.front().seq;
    // Without SACK (old peers), three duplicate acks mean the first packet is
    // lost; only for its first transmission, since acks already in flight
    // when it was retransmitted would otherwise condemn the retransmission too.
    dup_rule = dup_rule && outq_.front().transmissions == 1 && !outq_.front().acked;
    for (size_t i = 0; i < n; ++i) {
        if (suffix[i] == 0 && !(dup_rule && i == 0)) break;
        OutPacket& p = outq_[i];
        if (p.acked || p.need_resend) continue;
        // Lost once three packets sent after its last transmission were acked.
        const size_t mark = seq_dist(front, p.lost_mark);
        bool lost = mark < n && suffix[mark] >= 3 && latest_acked_sent_ - p.sent >= reo_wnd;
        if (!lost && i == 0 && dup_rule) lost = true;
        if (!lost) continue;
        if (i == 0) dup_acks_ = 0;
        ++fast_retransmits_;
        declare_lost(p);
    }
}

void Conn::declare_lost(OutPacket& p) {
    p.need_resend = true;
    p.fast = true;
    ++n_need_resend_;
    bytes_in_flight_ -= p.wire;
    payload_in_flight_ -= p.payload.size();
    if (p.mtu_probe) {
        // Most likely too big for the path, not congestion: no window cut. It is
        // resent without padding.
        p.mtu_probe = false;
        probe_in_flight_ = false;
        mtu_probe_failed(p.probe_size);
        return;
    }
    if (p.zw_probe) {
        p.zw_probe = false;
        return;
    }
    on_congestion_loss(p.seq);
}

void Conn::on_congestion_loss(u16 seq) {
    // React once per window: losses of packets sent before the last cut are
    // part of the same congestion event.
    if (loss_seq_valid_ && !seq_greater(seq, loss_seq_)) return;
    ++loss_events_;
    cwnd_ = std::max(cwnd_ * 0.5, static_cast<double>(min_cwnd()));
    ssthresh_ = static_cast<size_t>(cwnd_);
    slow_start_ = false;
    loss_seq_ = static_cast<u16>(seq_nr_ - 1);
    loss_seq_valid_ = true;
}

void Conn::update_rtt(i64 sample_us) {
    sample_us = std::max<i64>(sample_us, 1);
    if (!have_rtt_) {
        have_rtt_ = true;
        srtt_us_ = sample_us;
        rttvar_us_ = sample_us / 2;
        min_rtt_us_ = sample_us;
    } else {
        const i64 err = sample_us - srtt_us_;
        rttvar_us_ += (std::llabs(err) - rttvar_us_) / 4;
        srtt_us_ += err / 8;
        min_rtt_us_ = std::min(min_rtt_us_, sample_us);
    }
    last_rtt_us_ = sample_us;
    const i64 rto = srtt_us_ + 4 * rttvar_us_;
    rto_us_ = std::clamp(rto, to_us(cfg_->min_rto), to_us(cfg_->max_rto));
}

void Conn::update_cwnd(size_t acked_bytes, TimePoint now) {
    // LEDBAT (BEP 29 / RFC 6817): grow or shrink in proportion to how far the
    // queuing delay is from the target, by at most `gain` bytes per RTT.
    const double target = std::max(1.0, static_cast<double>(to_us(cfg_->target_delay)));
    const double qd = static_cast<double>(our_delay_us());
    const double off_target = (target - qd) / target;
    const double cw = std::max(cwnd_, 1.0);
    const double acked = static_cast<double>(acked_bytes);
    const double window_factor = std::min(acked, cw) / std::max(cw, acked);
    double gain = static_cast<double>(cfg_->gain) * window_factor * off_target;

    // Application-limited: a window we are not using must not keep growing.
    const bool cwnd_limited = now - last_cwnd_full_ < 1s;
    if (gain > 0 && !cwnd_limited) gain = 0;

    const double lo = static_cast<double>(min_cwnd());
    const double hi = static_cast<double>(std::max<size_t>(cfg_->send_buffer, cfg_->recv_buffer) * 4);
    if (slow_start_) {
        if (qd > target * kSlowStartExit) {
            slow_start_ = false;
            ssthresh_ = static_cast<size_t>(cwnd_);
        } else {
            if (cwnd_limited) cwnd_ = std::max(cwnd_ + acked, cwnd_ + gain);
            if (cwnd_ >= static_cast<double>(ssthresh_)) slow_start_ = false;
            cwnd_ = std::clamp(cwnd_, lo, hi);
            return;
        }
    }
    cwnd_ = std::clamp(cwnd_ + gain, lo, hi);
}

void Conn::on_timeout(TimePoint now) {
    OutPacket* first = nullptr;
    for (auto& p : outq_) {
        if (!p.acked && !p.need_resend) {
            first = &p;
            break;
        }
    }
    // A zero-window probe the peer answered (with the window still closed) is
    // not a loss of connectivity.
    const bool zw = first && first->zw_probe && last_recv_ >= first->sent;
    rto_us_ = std::min(rto_us_ * 2, to_us(cfg_->max_rto));
    rto_deadline_.reset();
    if (!zw) {
        ++timeouts_;
        ++eng_->counters.timeouts;
        if (++consecutive_timeouts_ > cfg_->max_timeouts) {
            fail(Error(Errc::timed_out, "uTP retransmission timeout"));
            return;
        }
        ssthresh_ = std::max(static_cast<size_t>(cwnd_ / 2), 2 * min_cwnd());
        cwnd_ = static_cast<double>(min_cwnd());
        slow_start_ = true;
        loss_seq_ = static_cast<u16>(seq_nr_ - 1);
        loss_seq_valid_ = true;
    }
    for (auto& p : outq_) {
        if (p.acked || p.need_resend) continue;
        p.need_resend = true;
        ++n_need_resend_;
        bytes_in_flight_ -= p.wire;
        payload_in_flight_ -= p.payload.size();
        if (p.mtu_probe) {
            p.mtu_probe = false;
            probe_in_flight_ = false;
            mtu_probe_failed(p.probe_size);
        }
        p.zw_probe = false;
    }
    dup_acks_ = 0;
    mark_dirty();
}

void Conn::mtu_probe_succeeded(size_t size) {
    if (size > mtu_floor_) mtu_floor_ = std::min(size, mtu_ceiling_);
    probe_fails_ = 0;
    update_mtu_target();
}

void Conn::mtu_probe_failed(size_t size) {
    ++mtu_probes_lost_;
    // Two failures at the same size before lowering the ceiling, so a single
    // congestion drop does not shrink the MTU for the connection's lifetime.
    if (++probe_fails_ >= 2) {
        probe_fails_ = 0;
        if (size > mtu_floor_ && size - 1 < mtu_ceiling_) mtu_ceiling_ = size - 1;
    }
    update_mtu_target();
}

void Conn::update_mtu_target() {
    if (mtu_ceiling_ <= mtu_floor_ + kMtuPrecision) {
        mtu_done_ = true;
        return;
    }
    mtu_target_ = (mtu_floor_ + mtu_ceiling_ + 1) / 2;
}

}  // namespace mn::utp::detail
