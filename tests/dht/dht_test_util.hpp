// Shared helpers for the DHT tests: a single-node harness that captures what
// the node sends, and an in-memory network of many nodes on a virtual clock.
#pragma once

#include <algorithm>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "base/random.hpp"
#include "dht/dht.hpp"
#include "dht/krpc.hpp"

namespace mn::dht::testing {

inline const TimePoint kT0 = TimePoint{} + std::chrono::hours(1000);

inline Endpoint ep(std::string_view s) { return *Endpoint::parse(s); }

inline Message make_query(Method m, const NodeId& id, std::string tid = "aa") {
    Message q;
    q.type = MessageType::query;
    q.method = m;
    q.tid = std::move(tid);
    q.has_id = true;
    q.id = id;
    return q;
}

inline Message make_reply(const Message& q, const NodeId& id) {
    Message r;
    r.type = MessageType::response;
    r.tid = q.tid;
    r.has_id = true;
    r.id = id;
    return r;
}

struct Sent {
    Endpoint to;
    Message msg;
};

// One Node under test; everything it sends is captured in `out`.
struct Harness {
    std::vector<std::pair<Endpoint, Bytes>> out;
    TimePoint now = kT0;
    std::unique_ptr<Node> node;

    explicit Harness(Config cfg = {}, NodeId id = {}) {
        node = std::make_unique<Node>(
            std::move(cfg), [this](const Endpoint& to, ByteSpan b) { out.emplace_back(to, Bytes(b.begin(), b.end())); },
            id);
    }

    // Parses and clears everything sent so far.
    std::vector<Sent> take() {
        std::vector<Sent> r;
        for (auto& [to, bytes] : out) {
            Message m;
            if (parse_message(bytes, m)) r.push_back(Sent{to, std::move(m)});
        }
        out.clear();
        return r;
    }
    bool deliver(const Endpoint& from, const Message& m) {
        const std::string wire = encode_message(m);
        return node->on_packet(from, as_bytes(wire), now);
    }
    void tick(Duration d = std::chrono::seconds(1)) {
        now += d;
        node->tick(now);
    }
};

// Many nodes exchanging datagrams through a delay queue on a virtual clock.
class SimNet {
public:
    TimePoint now = kT0;
    double loss = 0.0;  // probability a datagram is dropped
    std::vector<std::unique_ptr<Node>> nodes;
    std::vector<Endpoint> eps;
    u64 delivered = 0;

    size_t add(const Endpoint& at, Config cfg, NodeId id = {}) {
        const size_t i = nodes.size();
        nodes.push_back(std::make_unique<Node>(std::move(cfg), sender(at), id));
        eps.push_back(at);
        index_[at] = i;
        return i;
    }
    // Replaces node i by a fresh instance at the same address (a restart).
    void restart(size_t i, Config cfg, NodeId id = {}) {
        nodes[i].reset();
        nodes[i] = std::make_unique<Node>(std::move(cfg), sender(eps[i]), id);
    }

    void run_for(Duration d, Duration tick = std::chrono::milliseconds(500)) { run_to(now + d, tick); }

    bool run_until(const std::function<bool()>& done, Duration max, Duration tick = std::chrono::milliseconds(500)) {
        const TimePoint end = now + max;
        while (now < end) {
            if (done()) return true;
            run_to(std::min(end, now + tick), tick);
        }
        return done();
    }

private:
    struct Packet {
        TimePoint at;
        u64 seq;
        Endpoint from, to;
        Bytes data;
    };
    static bool later(const Packet& a, const Packet& b) { return a.at != b.at ? a.at > b.at : a.seq > b.seq; }

    Node::SendFn sender(const Endpoint& at) {
        return [this, at](const Endpoint& to, ByteSpan b) {
            if (loss > 0 && random_unit() < loss) return;
            const Duration latency = std::chrono::milliseconds(5 + static_cast<i64>(random_range(0, 75)));
            heap_.push_back(Packet{now + latency, seq_++, at, to, Bytes(b.begin(), b.end())});
            std::push_heap(heap_.begin(), heap_.end(), later);
        };
    }

    void run_to(TimePoint end, Duration tick) {
        if (next_tick_ == TimePoint{}) next_tick_ = now;
        while (now < end) {
            const TimePoint horizon = std::min(next_tick_, end);
            while (!heap_.empty() && heap_.front().at <= horizon) {
                std::pop_heap(heap_.begin(), heap_.end(), later);
                Packet p = std::move(heap_.back());
                heap_.pop_back();
                now = p.at;
                auto it = index_.find(p.to);
                if (it != index_.end() && nodes[it->second]) {
                    ++delivered;
                    nodes[it->second]->on_packet(p.from, p.data, now);
                }
            }
            now = horizon;
            if (now >= next_tick_) {
                for (auto& n : nodes)
                    if (n) n->tick(now);
                next_tick_ = now + tick;
            }
        }
    }

    std::vector<Packet> heap_;
    std::unordered_map<Endpoint, size_t> index_;
    u64 seq_ = 0;
    TimePoint next_tick_{};
};

}  // namespace mn::dht::testing
