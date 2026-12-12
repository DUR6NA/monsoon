// Shared helpers for uTP simulator tests.
#pragma once

#include <cstdio>
#include <memory>
#include <string>

#include "base/test.hpp"
#include "sim.hpp"
#include "utp/packet.hpp"

namespace mn::utp::test {

inline const Endpoint kA{IpAddress::v4(10, 0, 0, 1), 6881};
inline const Endpoint kB{IpAddress::v4(10, 0, 0, 2), 51413};

// Writes `total` bytes of a deterministic pattern, refilling from on_writable.
struct Source {
    std::shared_ptr<Stream> s;
    u64 seed = 1;
    u64 total = 0;
    u64 written = 0;
    bool close_when_done = false;
    bool closed = false;

    void pump() {
        u8 buf[16384];
        while (s && written < total) {
            const size_t n = static_cast<size_t>(std::min<u64>(sizeof(buf), total - written));
            for (size_t i = 0; i < n; ++i) buf[i] = sim::pattern_byte(seed, written + i);
            const size_t w = s->write(ByteSpan(buf, n));
            written += w;
            if (w < n) break;
        }
        if (s && written == total && close_when_done && !closed) {
            closed = true;
            s->close();
        }
    }
};

// Checks received bytes against the pattern.
struct Sink {
    u64 seed = 1;
    u64 received = 0;
    bool intact = true;
    bool closed = false;
    Error close_err;
    void on_data(ByteSpan d) {
        for (u8 b : d) {
            if (b != sim::pattern_byte(seed, received)) intact = false;
            ++received;
        }
    }
};

// Two hosts A (initiator) and B (acceptor) joined by symmetric links.
struct Pair {
    sim::Network net;
    Context* ca = nullptr;
    Context* cb = nullptr;
    std::shared_ptr<Stream> sa;  // A's end
    std::shared_ptr<Stream> sb;  // B's end
    bool connect_done = false;
    Error connect_err;
    std::function<void(std::shared_ptr<Stream>)> on_accept;

    explicit Pair(sim::LinkConfig link, Config cfga = {}, Config cfgb = {}, u64 seed = 1) : net(seed) {
        net.set_links(kA.addr, kB.addr, link);
        ca = &net.add_node(kA, std::move(cfga));
        cb = &net.add_node(kB, std::move(cfgb));
        cb->set_accept_handler([this](std::shared_ptr<Stream> s) {
            sb = s;
            if (on_accept) on_accept(s);
        });
    }
    Pair(const Pair&) = delete;

    bool connect(Duration limit = 20s) {
        sa = ca->connect(kB, net.now, [this](Error e) {
            connect_done = true;
            connect_err = e;
        });
        if (!sa) return false;
        return net.run_until([&] { return connect_done; }, limit) && !connect_err;
    }
};

inline double mbit(double bytes, double seconds) { return seconds > 0 ? bytes * 8 / seconds / 1e6 : 0; }
inline double ms(Duration d) { return std::chrono::duration<double, std::milli>(d).count(); }
inline double secs(Duration d) { return std::chrono::duration<double>(d).count(); }

struct BulkResult {
    bool done = false;
    bool intact = false;
    bool sender_closed_ok = false;
    double seconds = 0;
    double mbps = 0;
    u64 received = 0;
    StreamStats tx, rx;
    Error rx_close;
};

// A sends `bytes` to B and closes; B verifies and must see eof.
inline BulkResult bulk_transfer(Pair& p, u64 bytes, Duration limit, u64 seed = 7) {
    BulkResult r;
    auto src = std::make_shared<Source>();
    auto sink = std::make_shared<Sink>();
    src->seed = seed;
    src->total = bytes;
    src->close_when_done = true;
    sink->seed = seed;
    struct AState {
        bool closed = false;
        Error err;
    };
    auto as = std::make_shared<AState>();
    p.on_accept = [sink](std::shared_ptr<Stream> s) {
        s->set_handlers([sink](ByteSpan d) { sink->on_data(d); }, nullptr,
                        [sink](Error e) {
                            sink->closed = true;
                            sink->close_err = e;
                        });
    };
    const TimePoint t0 = p.net.now;
    if (!p.connect()) return r;
    src->s = p.sa;
    p.sa->set_handlers(nullptr, [src] { src->pump(); }, [as](Error e) {
        as->closed = true;
        as->err = e;
    });
    src->pump();
    p.ca->flush(p.net.now);
    r.done = p.net.run_until([&] { return sink->closed && as->closed; }, limit);
    const double el = secs(p.net.now - t0);
    r.seconds = el;
    r.received = sink->received;
    r.intact = sink->intact && sink->received == bytes;
    r.rx_close = sink->close_err;
    r.sender_closed_ok = as->closed && !as->err;
    r.mbps = mbit(static_cast<double>(sink->received), el);
    r.tx = p.sa->stats();
    if (p.sb) r.rx = p.sb->stats();
    src->s.reset();
    return r;
}

inline void report(const char* name, const BulkResult& r) {
    std::fprintf(stderr,
                 "    %-28s %6.2f s  %6.2f Mbit/s  rtt %5.1f ms  retx %llu  fast %llu  rto %llu  loss-ev %llu  mtu %zu\n",
                 name, r.seconds, r.mbps, ms(r.tx.rtt), static_cast<unsigned long long>(r.tx.retransmits),
                 static_cast<unsigned long long>(r.tx.fast_retransmits),
                 static_cast<unsigned long long>(r.tx.timeouts), static_cast<unsigned long long>(r.tx.loss_events),
                 r.tx.mtu);
}

}  // namespace mn::utp::test
