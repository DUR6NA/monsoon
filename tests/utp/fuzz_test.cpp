// Hostile input: random datagrams, forged headers for live connections and
// mutated real packets must never crash or wedge a Context.
#include "harness.hpp"

using namespace mn;
using namespace mn::utp;
using namespace mn::utp::test;

namespace {

Bytes random_datagram(sim::Rng& rng, size_t max_len) {
    Bytes b(static_cast<size_t>(rng.next() % (max_len + 1)));
    for (auto& x : b) x = static_cast<u8>(rng.next());
    return b;
}

// A syntactically valid header with random fields and a random extension chain.
Bytes forged_packet(sim::Rng& rng, u16 conn_id) {
    Bytes b;
    b.reserve(1500);
    b.push_back(static_cast<u8>(((rng.next() % 5) << 4) | 1));
    const bool ext = rng.next() % 2;
    b.push_back(ext ? static_cast<u8>(rng.next() % 4) : 0);
    const u16 id = rng.next() % 4 ? conn_id : static_cast<u16>(rng.next());
    b.push_back(static_cast<u8>(id >> 8));
    b.push_back(static_cast<u8>(id));
    for (int i = 0; i < 16; ++i) b.push_back(static_cast<u8>(rng.next()));
    if (ext && b[1] != 0) {
        int n = static_cast<int>(rng.next() % 4) + 1;
        for (int i = 0; i < n; ++i) {
            const u8 next = i + 1 < n ? static_cast<u8>(rng.next() % 3) : 0;
            const u8 len = static_cast<u8>(rng.next() % 40);
            b.push_back(next);
            b.push_back(len);
            for (int k = 0; k < len; ++k) b.push_back(static_cast<u8>(rng.next()));
        }
    }
    const size_t payload = static_cast<size_t>(rng.next() % 1400);
    for (size_t i = 0; i < payload; ++i) b.push_back(static_cast<u8>(rng.next()));
    return b;
}

}  // namespace

TEST(utp_fuzz_hostile_input) {
    Pair p(sim::LinkConfig{.loss = 0.01});
    std::vector<std::pair<Endpoint, Bytes>> captured;  // (sender, datagram)
    u16 id_at_a = 0, id_at_b = 0;                       // conn ids each side receives
    p.net.drop = [&](const Endpoint& from, const Endpoint&, ByteSpan d) {
        Packet pk;
        if (parse_packet(d, pk) && pk.h.type != PacketType::syn) {
            if (from == kA) id_at_b = pk.h.conn_id;
            else id_at_a = pk.h.conn_id;
        }
        if (captured.size() < 4000) captured.emplace_back(from, Bytes(d.begin(), d.end()));
        return false;
    };

    auto src = std::make_shared<Source>();
    auto sink = std::make_shared<Sink>();
    src->total = 2'000'000;
    p.on_accept = [&](std::shared_ptr<Stream> s) {
        s->set_handlers([sink](ByteSpan d) { sink->on_data(d); }, nullptr, nullptr);
    };
    REQUIRE(p.connect());
    src->s = p.sa;
    p.sa->set_handlers(nullptr, [src] { src->pump(); }, nullptr);
    src->pump();
    p.ca->flush(p.net.now);
    p.net.run_for(1s);
    REQUIRE(id_at_a != 0 || id_at_b != 0);

    sim::Rng rng(0xF00D);
    u64 consumed = 0, offered = 0;
    auto feed = [&](Context& c, const Endpoint& from, ByteSpan d) {
        ++offered;
        if (c.on_packet(from, d, p.net.now)) ++consumed;
    };
    const Endpoint stranger{IpAddress::v4(192, 0, 2, 7), 4444};
    for (int round = 0; round < 200; ++round) {
        for (int i = 0; i < 500; ++i) {
            const u64 kind = rng.next() % 6;
            Context& target = rng.next() % 2 ? *p.ca : *p.cb;
            const bool to_a = &target == p.ca;
            const Endpoint& peer = to_a ? kB : kA;
            if (kind == 0) {
                Bytes b = random_datagram(rng, 1600);
                feed(target, rng.next() % 2 ? peer : stranger, b);
            } else if (kind == 1) {
                Bytes b = random_datagram(rng, 40);  // header-sized garbage
                if (!b.empty()) b[0] = static_cast<u8>((b[0] & 0xF0) | 1);
                feed(target, peer, b);
            } else if (kind <= 3) {
                Bytes b = forged_packet(rng, to_a ? id_at_a : id_at_b);
                feed(target, peer, b);
            } else if (!captured.empty()) {
                auto& [from, orig] = captured[static_cast<size_t>(rng.next() % captured.size())];
                Bytes b = orig;
                const int flips = 1 + static_cast<int>(rng.next() % 4);
                for (int f = 0; f < flips && !b.empty(); ++f)
                    b[static_cast<size_t>(rng.next() % b.size())] ^= static_cast<u8>(1u << (rng.next() % 8));
                if (rng.next() % 4 == 0) b.resize(static_cast<size_t>(rng.next() % (b.size() + 1)));
                Context& dst = from == kA ? *p.cb : *p.ca;
                feed(dst, from, b);
            }
        }
        p.ca->flush(p.net.now);
        p.cb->flush(p.net.now);
        p.net.run_for(50ms);
    }
    const auto sa = p.ca->stats();
    const auto sb = p.cb->stats();
    std::fprintf(stderr, "    fuzz: %llu datagrams, %llu consumed as uTP, rejected A %llu / B %llu, resets sent %llu\n",
                 static_cast<unsigned long long>(offered), static_cast<unsigned long long>(consumed),
                 static_cast<unsigned long long>(sa.rejected_packets),
                 static_cast<unsigned long long>(sb.rejected_packets),
                 static_cast<unsigned long long>(sa.resets_sent + sb.resets_sent));
    CHECK(sa.rejected_packets + sb.rejected_packets > 0);
    CHECK(sb.streams <= Config{}.max_streams);

    // Whatever happened to the attacked connection, the Contexts still work.
    p.net.drop = nullptr;
    src->s.reset();
    p.sa.reset();
    p.sb.reset();
    p.net.run_for(60s);
    p.connect_done = false;
    auto r = bulk_transfer(p, 500'000, 60s, 99);
    CHECK(r.done);
    CHECK(r.intact);
}

TEST(utp_syn_flood_is_bounded) {
    Config cb;
    cb.max_streams = 300;
    Pair p(sim::LinkConfig{}, Config{}, cb);
    std::vector<std::shared_ptr<Stream>> accepted;
    p.on_accept = [&](std::shared_ptr<Stream> s) { accepted.push_back(s); };
    sim::Rng rng(77);
    for (int i = 0; i < 2000; ++i) {
        Header h;
        h.type = PacketType::syn;
        h.conn_id = static_cast<u16>(rng.next());
        h.seq_nr = static_cast<u16>(rng.next());
        h.timestamp_us = static_cast<u32>(rng.next());
        Bytes b;
        build_packet(b, h, {}, 0, {});
        const Endpoint from{IpAddress::v4(198, 51, 100, static_cast<u8>(i % 250)), static_cast<u16>(1000 + i)};
        CHECK(p.cb->on_packet(from, b, p.net.now));
    }
    CHECK_EQ(p.cb->stats().streams, size_t{300});
    CHECK(p.cb->stats().syns_refused >= 1700);
    // Half-open connections that never complete the handshake expire.
    accepted.clear();
    p.net.run_for(120s);
    CHECK_EQ(p.cb->stats().streams, size_t{0});
}
