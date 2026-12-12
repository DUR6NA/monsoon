// In-memory network simulator for uTP tests: a virtual clock, per-host-pair
// links with bandwidth, propagation delay, a tail-drop bottleneck queue, random
// loss, reordering, duplication and an MTU black hole. Contexts are ticked every
// `tick_interval` and flushed after every batch of deliveries.
#pragma once

#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <queue>
#include <vector>

#include "utp/utp.hpp"

namespace mn::utp::sim {

struct Rng {
    u64 s;
    explicit Rng(u64 seed) : s(seed ? seed : 0x9E3779B97F4A7C15ull) {}
    u64 next() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return s;
    }
    double unit() { return static_cast<double>(next() >> 11) * (1.0 / 9007199254740992.0); }
    u32 u32_() { return static_cast<u32>(next() >> 32); }
};

struct LinkConfig {
    double bandwidth = 10e6 / 8;  // bytes per second; 0 = unlimited
    Duration delay = 20ms;        // one-way propagation delay
    size_t queue_bytes = 256 * 1024;
    double loss = 0;
    double reorder = 0;           // probability of extra delay
    Duration reorder_delay = 15ms;
    double duplicate = 0;
    size_t mtu = 65535;           // larger datagrams vanish
};

struct LinkStats {
    u64 packets = 0, delivered = 0, dropped_loss = 0, dropped_queue = 0, dropped_mtu = 0;
    u64 bytes_delivered = 0;
    // Queuing delay experienced by packets admitted to the queue.
    double qdelay_sum_s = 0;
    u64 qdelay_n = 0;
    double qdelay_max_s = 0;
    double avg_qdelay_ms() const { return qdelay_n ? qdelay_sum_s / static_cast<double>(qdelay_n) * 1000 : 0; }
    void reset_qdelay() {
        qdelay_sum_s = 0;
        qdelay_n = 0;
        qdelay_max_s = 0;
    }
};

class Network {
public:
    using RawHandler = std::function<void(const Endpoint& from, ByteSpan data)>;
    using Filter = std::function<bool(const Endpoint& from, const Endpoint& to, ByteSpan data)>;

    explicit Network(u64 seed = 1) : rng(seed) {}

    TimePoint now = TimePoint{} + 1000s;
    Duration tick_interval = 20ms;
    Rng rng;
    Filter drop;  // return true to drop a datagram before it enters the link

    Context& add_node(const Endpoint& ep, Config cfg = {}) {
        auto& n = nodes_[ep];
        n.ctx = std::make_unique<Context>(
            [this, ep](const Endpoint& to, ByteSpan data) { transmit(ep, to, data); }, std::move(cfg));
        return *n.ctx;
    }
    void add_raw(const Endpoint& ep, RawHandler h) { nodes_[ep].raw = std::move(h); }
    // Shifts the clock a node's Context sees (a peer whose clock steps).
    void set_clock_offset(const Endpoint& ep, Duration offset) { nodes_[ep].offset = offset; }
    void remove_node(const Endpoint& ep) { nodes_.erase(ep); }

    // Directional link between two hosts (all ports share it).
    void set_link(const IpAddress& from, const IpAddress& to, LinkConfig cfg) {
        auto& l = links_[{from, to}];
        l.cfg = cfg;
    }
    void set_links(const IpAddress& a, const IpAddress& b, LinkConfig cfg) {
        set_link(a, b, cfg);
        set_link(b, a, cfg);
    }
    LinkStats& stats(const IpAddress& from, const IpAddress& to) { return links_[{from, to}].st; }
    LinkConfig& link(const IpAddress& from, const IpAddress& to) { return links_[{from, to}].cfg; }

    void transmit(const Endpoint& from, const Endpoint& to, ByteSpan data) {
        if (drop && drop(from, to, data)) return;
        auto& l = links_[{from.addr, to.addr}];
        ++l.st.packets;
        if (data.size() > l.cfg.mtu) {
            ++l.st.dropped_mtu;
            return;
        }
        if (l.cfg.loss > 0 && rng.unit() < l.cfg.loss) {
            ++l.st.dropped_loss;
            return;
        }
        TimePoint depart = now;
        if (l.cfg.bandwidth > 0) {
            const TimePoint start = std::max(now, l.busy_until);
            const double backlog_s = std::chrono::duration<double>(start - now).count();
            if (backlog_s * l.cfg.bandwidth + static_cast<double>(data.size()) >
                static_cast<double>(l.cfg.queue_bytes)) {
                ++l.st.dropped_queue;
                return;
            }
            l.st.qdelay_sum_s += backlog_s;
            l.st.qdelay_max_s = std::max(l.st.qdelay_max_s, backlog_s);
            ++l.st.qdelay_n;
            const auto ser = std::chrono::duration_cast<Duration>(
                std::chrono::duration<double>(static_cast<double>(data.size()) / l.cfg.bandwidth));
            l.busy_until = start + ser;
            depart = l.busy_until;
        }
        TimePoint arrive = depart + l.cfg.delay;
        if (l.cfg.reorder > 0 && rng.unit() < l.cfg.reorder) arrive += l.cfg.reorder_delay;
        push(arrive, from, to, data, l);
        if (l.cfg.duplicate > 0 && rng.unit() < l.cfg.duplicate) push(arrive + 1ms, from, to, data, l);
    }

    // Runs the simulation until `done()` is true or `limit` virtual time passed.
    // Returns true if `done()` became true.
    bool run_until(const std::function<bool()>& done, Duration limit) {
        const TimePoint end = now + limit;
        if (next_tick_ < now) next_tick_ = now;
        while (!done()) {
            TimePoint next_ev = events_.empty() ? TimePoint::max() : events_.top().t;
            TimePoint t = std::min(next_ev, next_tick_);
            if (t > end) {
                now = end;
                return done();
            }
            now = t;
            if (next_ev == t) {
                std::vector<std::pair<Context*, Duration>> touched;
                while (!events_.empty() && events_.top().t == t) {
                    Event ev = events_.top();
                    events_.pop();
                    auto it = nodes_.find(ev.to);
                    if (it == nodes_.end()) continue;
                    auto& lk = links_[{ev.from.addr, ev.to.addr}];
                    ++lk.st.delivered;
                    lk.st.bytes_delivered += ev.data.size();
                    if (it->second.raw) {
                        it->second.raw(ev.from, ev.data);
                    } else if (it->second.ctx) {
                        ++delivered_to_ctx;
                        const Duration off = it->second.offset;
                        if (!it->second.ctx->on_packet(ev.from, ev.data, now + off)) ++not_consumed;
                        const auto key = std::make_pair(it->second.ctx.get(), off);
                        if (std::find(touched.begin(), touched.end(), key) == touched.end()) touched.push_back(key);
                    }
                }
                for (auto& [c, off] : touched) c->flush(now + off);
            }
            if (t >= next_tick_) {
                std::vector<std::pair<Context*, Duration>> ctxs;
                for (auto& [ep, n] : nodes_)
                    if (n.ctx) ctxs.emplace_back(n.ctx.get(), n.offset);
                for (auto& [c, off] : ctxs) c->tick(now + off);
                for (auto& f : tickers) f(now);
                next_tick_ = t + tick_interval;
            }
        }
        return true;
    }
    void run_for(Duration d) {
        run_until([] { return false; }, d);
    }

    std::vector<std::function<void(TimePoint)>> tickers;
    u64 delivered_to_ctx = 0;
    u64 not_consumed = 0;

private:
    struct Event {
        TimePoint t;
        u64 order;
        Endpoint from, to;
        Bytes data;
        bool operator>(const Event& o) const { return t != o.t ? t > o.t : order > o.order; }
    };
    struct Link {
        LinkConfig cfg;
        TimePoint busy_until{};
        LinkStats st;
    };
    struct Node {
        std::unique_ptr<Context> ctx;
        RawHandler raw;
        Duration offset{};
    };

    void push(TimePoint t, const Endpoint& from, const Endpoint& to, ByteSpan data, Link&) {
        events_.push(Event{t, order_++, from, to, Bytes(data.begin(), data.end())});
    }

    std::map<Endpoint, Node> nodes_;
    std::map<std::pair<IpAddress, IpAddress>, Link> links_;
    std::priority_queue<Event, std::vector<Event>, std::greater<Event>> events_;
    u64 order_ = 0;
    TimePoint next_tick_{};
};

// A loss-based AIMD flow (TCP Reno-like, SACK-style loss detection) used to
// check that LEDBAT yields. Sends 1400-byte datagrams starting with 0xFF.
class RenoFlow {
public:
    RenoFlow(Network& net, Endpoint src, Endpoint dst) : net_(net), src_(src), dst_(dst) {
        net_.add_raw(dst_, [this](const Endpoint& from, ByteSpan d) {
            if (d.size() < 9) return;
            Bytes ack(d.begin(), d.begin() + 9);
            ack[0] = 0xFE;
            net_.transmit(dst_, from, ack);
        });
        net_.add_raw(src_, [this](const Endpoint&, ByteSpan d) { on_ack(d); });
        net_.tickers.push_back([this](TimePoint now) { on_tick(now); });
    }
    void start() {
        running_ = true;
        send_more();
    }
    void stop() { running_ = false; }
    u64 acked_bytes = 0;
    double cwnd = 2;

private:
    void send_more() {
        while (running_ && static_cast<double>(outstanding_.size()) < cwnd) {
            Bytes p(1400, 0);
            p[0] = 0xFF;
            u64 seq = next_seq_++;
            for (int i = 0; i < 8; ++i) p[1 + i] = static_cast<u8>(seq >> (8 * i));
            outstanding_[seq] = net_.now;
            net_.transmit(src_, dst_, p);
        }
    }
    void on_ack(ByteSpan d) {
        if (d.size() < 9 || d[0] != 0xFE) return;
        u64 seq = 0;
        for (int i = 0; i < 8; ++i) seq |= u64{d[1 + i]} << (8 * i);
        auto it = outstanding_.find(seq);
        if (it == outstanding_.end()) return;
        outstanding_.erase(it);
        acked_bytes += 1400;
        highest_ = std::max(highest_, seq);
        if (cwnd < ssthresh_) cwnd += 1;
        else cwnd += 1.0 / cwnd;
        // SACK-style: anything 3 below the highest ack is lost.
        for (auto i2 = outstanding_.begin(); i2 != outstanding_.end() && i2->first + 3 <= highest_;) {
            if (i2->first > recovery_) {
                cwnd = std::max(1.0, cwnd / 2);
                ssthresh_ = cwnd;
                recovery_ = next_seq_ - 1;
            }
            i2 = outstanding_.erase(i2);
        }
        send_more();
    }
    void on_tick(TimePoint now) {
        if (!running_ || outstanding_.empty()) return;
        if (now - outstanding_.begin()->second > 1s) {
            outstanding_.clear();
            ssthresh_ = std::max(2.0, cwnd / 2);
            cwnd = 1;
            recovery_ = next_seq_ - 1;
            send_more();
        }
    }

    Network& net_;
    Endpoint src_, dst_;
    bool running_ = false;
    std::map<u64, TimePoint> outstanding_;
    u64 next_seq_ = 1;
    u64 highest_ = 0;
    u64 recovery_ = 0;
    double ssthresh_ = 1e9;
};

// Deterministic content for integrity checks: byte i of a stream with `seed`.
inline u8 pattern_byte(u64 seed, u64 i) {
    u64 z = (i / 8) + seed * 0x9E3779B97F4A7C15ull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    z ^= z >> 31;
    return static_cast<u8>(z >> (8 * (i % 8)));
}

}  // namespace mn::utp::sim
