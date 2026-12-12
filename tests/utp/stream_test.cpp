// uTP protocol behaviour through the simulated network.
#include "harness.hpp"

using namespace mn;
using namespace mn::utp;
using namespace mn::utp::test;

TEST(utp_connect_and_small_transfer) {
    Pair p(sim::LinkConfig{});
    auto r = bulk_transfer(p, 100'000, 30s);
    CHECK(r.done);
    CHECK(r.intact);
    CHECK(r.rx_close == Errc::eof);
    CHECK(r.sender_closed_ok);
    // Both ends are removed once the close and the linger period are over.
    p.net.run_for(10s);
    CHECK_EQ(p.ca->stats().streams, size_t{0});
    CHECK_EQ(p.cb->stats().streams, size_t{0});
    CHECK(p.sa->is_closed());
}

TEST(utp_connection_ids_follow_bep29) {
    // Initiator: SYN carries recv_id, data carries recv_id + 1.
    std::vector<std::pair<PacketType, u16>> a_to_b;
    sim::LinkConfig link;
    Config ca;
    ca.random = [] { return u32{1000}; };
    Pair p(link, ca);
    p.net.drop = [&](const Endpoint& from, const Endpoint&, ByteSpan d) {
        Packet pk;
        if (from == kA && parse_packet(d, pk)) a_to_b.emplace_back(pk.h.type, pk.h.conn_id);
        return false;
    };
    auto r = bulk_transfer(p, 5000, 10s);
    CHECK(r.intact);
    REQUIRE(a_to_b.size() >= 2);
    CHECK(a_to_b[0].first == PacketType::syn);
    CHECK_EQ(a_to_b[0].second, u16{1000});
    for (size_t i = 1; i < a_to_b.size(); ++i) CHECK_EQ(a_to_b[i].second, u16{1001});
}

TEST(utp_bidirectional_transfer) {
    Pair p(sim::LinkConfig{.bandwidth = 20e6 / 8, .loss = 0.005, .reorder = 0.02});
    const u64 kBytes = 4'000'000;
    auto src_a = std::make_shared<Source>();
    auto src_b = std::make_shared<Source>();
    auto sink_a = std::make_shared<Sink>();
    auto sink_b = std::make_shared<Sink>();
    src_a->seed = sink_b->seed = 11;
    src_b->seed = sink_a->seed = 22;
    src_a->total = src_b->total = kBytes;
    p.on_accept = [&](std::shared_ptr<Stream> s) {
        src_b->s = s;
        s->set_handlers([sink_b](ByteSpan d) { sink_b->on_data(d); }, [src_b] { src_b->pump(); }, nullptr);
        src_b->pump();
    };
    REQUIRE(p.connect());
    src_a->s = p.sa;
    p.sa->set_handlers([sink_a](ByteSpan d) { sink_a->on_data(d); }, [src_a] { src_a->pump(); }, nullptr);
    src_a->pump();
    p.ca->flush(p.net.now);
    const TimePoint t0 = p.net.now;
    bool done = p.net.run_until([&] { return sink_a->received == kBytes && sink_b->received == kBytes; }, 120s);
    const double el = secs(p.net.now - t0);
    std::fprintf(stderr, "    bidirectional 2x4MB: %.2f s, %.2f + %.2f Mbit/s\n", el, mbit(kBytes, el),
                 mbit(kBytes, el));
    CHECK(done);
    CHECK(sink_a->intact);
    CHECK(sink_b->intact);
    src_a->s.reset();
    src_b->s.reset();
}

TEST(utp_graceful_close_initiator_first) {
    Pair p(sim::LinkConfig{});
    auto r = bulk_transfer(p, 300'000, 30s);
    CHECK(r.done && r.intact);
    CHECK(r.rx_close == Errc::eof);
    CHECK(r.sender_closed_ok);
}

TEST(utp_graceful_close_acceptor_first) {
    // B (acceptor) sends a reply and closes; A sees eof after all data.
    Pair p(sim::LinkConfig{.loss = 0.02});
    auto sink = std::make_shared<Sink>();
    auto src = std::make_shared<Source>();
    sink->seed = src->seed = 5;
    src->total = 200'000;
    src->close_when_done = true;
    bool b_closed = false;
    Error b_err{Errc::other};
    p.on_accept = [&](std::shared_ptr<Stream> s) {
        src->s = s;
        s->set_handlers(
            [&, src](ByteSpan) { src->pump(); }, [src] { src->pump(); },
            [&](Error e) {
                b_closed = true;
                b_err = e;
            });
    };
    REQUIRE(p.connect());
    p.sa->set_handlers([sink](ByteSpan d) { sink->on_data(d); }, nullptr, [sink](Error e) {
        sink->closed = true;
        sink->close_err = e;
    });
    // The initiator speaks first (as in BitTorrent); the acceptor answers.
    CHECK_EQ(p.sa->write(as_bytes("hello")), size_t{5});
    p.ca->flush(p.net.now);
    CHECK(p.net.run_until([&] { return sink->closed && b_closed; }, 60s));
    CHECK(sink->intact);
    CHECK_EQ(sink->received, u64{200'000});
    CHECK(sink->close_err == Errc::eof);
    CHECK(b_closed && !b_err);
    src->s.reset();
}

TEST(utp_simultaneous_close) {
    Pair p(sim::LinkConfig{});
    int b_events = 0, a_events = 0;
    p.on_accept = [&](std::shared_ptr<Stream> s) {
        s->set_handlers(nullptr, nullptr, [&](Error) { ++b_events; });
    };
    REQUIRE(p.connect());
    p.sa->set_handlers(nullptr, nullptr, [&](Error) { ++a_events; });
    p.sa->write(as_bytes("x"));
    p.ca->flush(p.net.now);
    p.net.run_for(200ms);
    REQUIRE(p.sb != nullptr);
    p.sa->close();
    p.sb->close();
    p.ca->flush(p.net.now);
    p.cb->flush(p.net.now);
    p.net.run_for(10s);
    CHECK_EQ(a_events, 1);
    CHECK_EQ(b_events, 1);
    CHECK_EQ(p.ca->stats().streams, size_t{0});
    CHECK_EQ(p.cb->stats().streams, size_t{0});
}

TEST(utp_reset) {
    Pair p(sim::LinkConfig{});
    Error b_err;
    bool b_closed = false;
    int a_events = 0;
    p.on_accept = [&](std::shared_ptr<Stream> s) {
        s->set_handlers(nullptr, nullptr, [&](Error e) {
            b_closed = true;
            b_err = e;
        });
    };
    REQUIRE(p.connect());
    p.sa->set_handlers(nullptr, nullptr, [&](Error) { ++a_events; });
    p.sa->write(as_bytes("data before reset"));
    p.ca->flush(p.net.now);
    p.net.run_for(200ms);
    p.sa->reset();
    CHECK(p.sa->is_closed());
    CHECK_EQ(p.sa->write(as_bytes("more")), size_t{0});
    p.ca->flush(p.net.now);
    p.net.run_for(1s);
    CHECK(b_closed);
    CHECK(b_err == Errc::connection_reset);
    CHECK_EQ(a_events, 0);  // a local reset reports nothing
    CHECK_EQ(p.ca->stats().streams, size_t{0});
    CHECK_EQ(p.cb->stats().streams, size_t{0});
}

TEST(utp_connect_timeout) {
    Pair p(sim::LinkConfig{.loss = 1.0});
    const TimePoint t0 = p.net.now;
    CHECK(!p.connect(30s));
    CHECK(p.connect_done);
    CHECK(p.connect_err == Errc::timed_out);
    const double el = secs(p.net.now - t0);
    std::fprintf(stderr, "    connect timed out after %.2f s\n", el);
    CHECK(el <= secs(Config{}.connect_timeout) + 0.1);
    CHECK_EQ(p.ca->stats().streams, size_t{0});
}

TEST(utp_connect_refused) {
    Pair p(sim::LinkConfig{});
    p.cb->set_accepting(false);
    CHECK(!p.connect(5s));
    CHECK(p.connect_err == Errc::connection_refused);
    CHECK(p.cb->stats().syns_refused >= 1);
}

TEST(utp_lost_syn_ack_recovers) {
    // Drop B's first two SYN-ACKs: A retransmits the SYN, B repeats the SYN-ACK
    // with its initial sequence number, and data then flows both ways intact.
    Pair p(sim::LinkConfig{});
    int dropped = 0;
    p.net.drop = [&](const Endpoint& from, const Endpoint&, ByteSpan d) {
        Packet pk;
        if (from == kB && parse_packet(d, pk) && pk.h.type == PacketType::state && dropped < 2) {
            ++dropped;
            return true;
        }
        return false;
    };
    auto sink_a = std::make_shared<Sink>();
    auto src_b = std::make_shared<Source>();
    sink_a->seed = src_b->seed = 3;
    src_b->total = 50'000;
    p.on_accept = [&](std::shared_ptr<Stream> s) {
        src_b->s = s;
        s->set_handlers(nullptr, [src_b] { src_b->pump(); }, nullptr);
        src_b->pump();  // the acceptor queues data before the handshake is confirmed
    };
    REQUIRE(p.connect());
    CHECK_EQ(dropped, 2);
    p.sa->set_handlers([sink_a](ByteSpan d) { sink_a->on_data(d); }, nullptr, nullptr);
    p.sa->write(as_bytes("handshake"));
    p.ca->flush(p.net.now);
    CHECK(p.net.run_until([&] { return sink_a->received == 50'000; }, 30s));
    CHECK(sink_a->intact);
    src_b->s.reset();
}

TEST(utp_sequence_wraparound) {
    // Both sides start at sequence 65530 with small packets, so the transfer
    // crosses 65535 -> 0 immediately and wraps the 16-bit space once more.
    Config cfg;
    cfg.random = [] { return u32{65530}; };
    cfg.mtu_probing = false;
    cfg.initial_packet_size = 300;
    Pair p(sim::LinkConfig{.bandwidth = 50e6 / 8, .loss = 0.01, .reorder = 0.02, .duplicate = 0.01}, cfg, cfg);
    auto r = bulk_transfer(p, 22'000'000, 600s);
    report("wrap 22MB 300B pkts 1% loss", r);
    CHECK(r.done);
    CHECK(r.intact);
    CHECK(r.tx.packets_sent > 70'000);
}

TEST(utp_read_pause_and_resume) {
    Config cb;
    cb.recv_buffer = 256 * 1024;
    Pair p(sim::LinkConfig{}, Config{}, cb);
    auto src = std::make_shared<Source>();
    auto sink = std::make_shared<Sink>();
    src->seed = sink->seed = 9;
    src->total = 3'000'000;
    p.on_accept = [&](std::shared_ptr<Stream> s) {
        s->set_read_paused(true);
        s->set_handlers([sink](ByteSpan d) { sink->on_data(d); }, nullptr, nullptr);
    };
    REQUIRE(p.connect());
    src->s = p.sa;
    p.sa->set_handlers(nullptr, [src] { src->pump(); }, nullptr);
    src->pump();
    p.ca->flush(p.net.now);
    // Paused for longer than several RTOs: zero-window probing must keep the
    // connection alive without delivering anything.
    p.net.run_for(40s);
    REQUIRE(p.sb != nullptr);
    CHECK_EQ(sink->received, u64{0});
    auto rx = p.sb->stats();
    auto tx = p.sa->stats();
    CHECK(rx.read_paused);
    CHECK(rx.recv_buffer_used > 200 * 1024 && rx.recv_buffer_used <= 256 * 1024);
    CHECK_EQ(rx.advertised_window, size_t{0});
    CHECK(tx.send_limit == SendLimit::peer_window);
    CHECK(p.sa->is_connected());
    std::fprintf(stderr, "    paused: rx buffered %zu, tx limit '%s', tx timeouts %llu, sent %llu pkts\n",
                 rx.recv_buffer_used, send_limit_name(tx.send_limit),
                 static_cast<unsigned long long>(tx.timeouts), static_cast<unsigned long long>(tx.packets_sent));

    p.sb->set_read_paused(false);
    const TimePoint t0 = p.net.now;
    CHECK(p.net.run_until([&] { return sink->received == src->total; }, 60s));
    CHECK(sink->intact);
    std::fprintf(stderr, "    resumed: %.2f s to drain 3 MB\n", secs(p.net.now - t0));

    // Pause again mid-stream and resume quickly (rate-limiter style).
    src->total += 1'000'000;
    src->pump();
    p.ca->flush(p.net.now);
    for (int i = 0; i < 20; ++i) {
        p.sb->set_read_paused(i % 2 == 0);
        p.net.run_for(100ms);
    }
    p.sb->set_read_paused(false);
    CHECK(p.net.run_until([&] { return sink->received == src->total; }, 60s));
    CHECK(sink->intact);
    src->s.reset();
}

TEST(utp_small_writes_are_coalesced) {
    Pair p(sim::LinkConfig{});
    auto sink = std::make_shared<Sink>();
    p.on_accept = [&](std::shared_ptr<Stream> s) {
        s->set_handlers([sink](ByteSpan d) { sink->received += d.size(); }, nullptr, nullptr);
    };
    REQUIRE(p.connect());
    p.sa->write(as_bytes("x"));
    p.ca->flush(p.net.now);
    p.net.run_for(500ms);
    const u64 before = p.ca->stats().packets_out;
    u8 msg[10] = {};
    for (int i = 0; i < 1000; ++i) CHECK_EQ(p.sa->write(ByteSpan(msg, 10)), size_t{10});
    CHECK_EQ(p.ca->stats().packets_out, before);  // write() never sends by itself
    p.ca->flush(p.net.now);
    CHECK(p.net.run_until([&] { return sink->received == 10001; }, 5s));
    // A only sends data here (B's acks need no reply), so this counts data packets.
    const u64 sent = p.ca->stats().packets_out - before;
    const size_t payload = p.sa->stats().mtu - kHeaderSize;
    std::fprintf(stderr, "    10000 bytes in 1000 writes -> %llu packets (payload <= %zu)\n",
                 static_cast<unsigned long long>(sent), payload);
    CHECK(sent <= 10000 / (Config{}.min_packet_size - kHeaderSize) + 2);
}

TEST(utp_write_capacity_and_writable) {
    Config ca;
    ca.send_buffer = 64 * 1024;
    Pair p(sim::LinkConfig{}, ca);
    p.on_accept = [&](std::shared_ptr<Stream> s) { s->set_handlers([](ByteSpan) {}, nullptr, nullptr); };
    REQUIRE(p.connect());
    int writable = 0;
    p.sa->set_handlers(nullptr, [&] { ++writable; }, nullptr);
    Bytes big(100 * 1024, 1);
    CHECK_EQ(p.sa->write_capacity(), size_t{64 * 1024});
    CHECK_EQ(p.sa->write(big), size_t{64 * 1024});
    CHECK_EQ(p.sa->write_capacity(), size_t{0});
    CHECK_EQ(writable, 0);  // never re-entrant
    p.ca->flush(p.net.now);
    CHECK(p.net.run_until([&] { return writable > 0; }, 5s));
    CHECK_EQ(writable, 1);
    CHECK(p.sa->write_capacity() >= 16 * 1024);
}

TEST(utp_mtu_discovery) {
    {
        Pair p(sim::LinkConfig{.mtu = 1300});
        auto r = bulk_transfer(p, 3'000'000, 60s);
        CHECK(r.intact);
        std::fprintf(stderr, "    path MTU 1300: discovered packet size %zu (done=%d), %.2f Mbit/s\n", r.tx.mtu,
                     int(r.tx.mtu_search_done), r.mbps);
        CHECK(r.tx.mtu <= 1300 && r.tx.mtu >= 1300 - 2 * 16);
        CHECK(r.tx.mtu_search_done);
        CHECK_EQ(r.tx.loss_events, u64{0});  // failed probes are not congestion
    }
    {
        Pair p(sim::LinkConfig{});
        auto r = bulk_transfer(p, 3'000'000, 60s);
        CHECK(r.intact);
        std::fprintf(stderr, "    path MTU 1500: discovered packet size %zu\n", r.tx.mtu);
        CHECK(r.tx.mtu >= 1452 - 16);
    }
    {
        // IPv6 never goes below 1232.
        sim::Network net;
        Endpoint a{IpAddress::parse("2001:db8::1").value(), 1}, b{IpAddress::parse("2001:db8::2").value(), 2};
        net.set_links(a.addr, b.addr, sim::LinkConfig{});
        auto& ca = net.add_node(a);
        auto& cb = net.add_node(b);
        std::shared_ptr<Stream> sb;
        cb.set_accept_handler([&](std::shared_ptr<Stream> s) { sb = s; });
        auto sa = ca.connect(b, net.now, nullptr);
        net.run_for(1s);
        CHECK(sa->is_connected());
        CHECK_EQ(sa->stats().mtu, size_t{1232});
        if (sb) sb->reset();
        sa->reset();
    }
}

TEST(utp_many_streams) {
    Pair p(sim::LinkConfig{.bandwidth = 50e6 / 8});
    std::vector<std::shared_ptr<Sink>> sinks;
    std::vector<std::shared_ptr<Source>> srcs;
    p.on_accept = [&](std::shared_ptr<Stream> s) {
        auto sink = std::make_shared<Sink>();
        sinks.push_back(sink);
        sink->seed = 100;
        s->set_handlers([sink](ByteSpan d) { sink->on_data(d); }, nullptr, nullptr);
    };
    for (int i = 0; i < 20; ++i) {
        auto src = std::make_shared<Source>();
        src->seed = 100;
        src->total = 200'000;
        src->s = p.ca->connect(kB, p.net.now, [src](Error e) {
            if (!e) src->pump();
        });
        REQUIRE(src->s != nullptr);
        src->s->set_handlers(nullptr, [src] { src->pump(); }, nullptr);
        srcs.push_back(src);
    }
    bool done = p.net.run_until(
        [&] {
            if (sinks.size() < 20) return false;
            for (auto& s : sinks)
                if (s->received < 200'000) return false;
            return true;
        },
        60s);
    CHECK(done);
    for (auto& s : sinks) CHECK(s->intact);
    CHECK_EQ(p.cb->stats().incoming_streams, size_t{20});
    for (auto& s : srcs) s->s.reset();
}

TEST(utp_handlers_released_after_close) {
    // Handlers that capture the stream must not leak it.
    Pair p(sim::LinkConfig{});
    std::weak_ptr<Stream> weak_b;
    p.on_accept = [&](std::shared_ptr<Stream> s) {
        weak_b = s;
        s->set_handlers([s](ByteSpan) {}, [s] {}, [s](Error) {});
    };
    REQUIRE(p.connect());
    p.sa->write(as_bytes("bye"));
    p.sa->close();
    p.ca->flush(p.net.now);
    p.sb.reset();
    p.net.run_for(10s);
    CHECK(weak_b.expired());
}

TEST(utp_context_destroyed_with_live_streams) {
    std::shared_ptr<Stream> keep;
    {
        Pair p(sim::LinkConfig{});
        REQUIRE(p.connect());
        keep = p.sa;
        p.sa->write(as_bytes("pending"));
    }
    // The Context is gone: the stream is inert but safe to use.
    CHECK(keep->is_closed());
    CHECK_EQ(keep->write(as_bytes("x")), size_t{0});
    keep->close();
    keep->reset();
    (void)keep->stats();
}
