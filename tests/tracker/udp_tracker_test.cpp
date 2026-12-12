#include <optional>

#include "base/byte_io.hpp"
#include "base/test.hpp"
#include "tracker/udp_tracker.hpp"

using namespace mn;
using namespace mn::tracker;

namespace {

struct Packet {
    Endpoint to;
    Bytes data;
    u64 conn_id() const { return load_be64(data.data()); }
    u32 action() const { return load_be32(data.data() + 8); }
    u32 txid() const { return load_be32(data.data() + 12); }
};

// The client plus a recording "network" and a virtual clock.
struct Harness {
    std::vector<Packet> sent;
    UdpTrackerClient client;
    TimePoint now = TimePoint{} + std::chrono::hours(1);

    explicit Harness(UdpTrackerClient::Config cfg = {})
        : client([this](const Endpoint& to, ByteSpan d) { sent.push_back({to, Bytes(d.begin(), d.end())}); }, cfg) {}

    void advance(Millis d) {
        now += d;
        client.tick(now);
    }
};

// A minimal in-test UDP tracker implementing BEP 15.
struct FakeTracker {
    Endpoint ep;
    u64 conn_id = 0x1122334455667788ull;
    u32 interval = 1800, leechers = 4, seeders = 9;
    std::vector<Endpoint> peers;

    Bytes connect_reply(u32 txid) const {
        Bytes b;
        ByteWriter w(b);
        w.u32_(0);
        w.u32_(txid);
        w.u64_(conn_id);
        return b;
    }
    Bytes announce_reply(u32 txid) const {
        Bytes b;
        ByteWriter w(b);
        w.u32_(1);
        w.u32_(txid);
        w.u32_(interval);
        w.u32_(leechers);
        w.u32_(seeders);
        for (const auto& p : peers) p.append_compact(b);
        return b;
    }
    static Bytes error_reply(u32 txid, std::string_view msg) {
        Bytes b;
        ByteWriter w(b);
        w.u32_(3);
        w.u32_(txid);
        w.bytes(msg);
        return b;
    }
    // Answers a request the way a real tracker would. Returns nullopt for
    // requests it rejects (wrong protocol id / connection id).
    std::optional<Bytes> handle(const Packet& p) const {
        if (p.data.size() < 16) return std::nullopt;
        if (p.action() == 0) {
            if (p.conn_id() != UdpTrackerClient::kProtocolId) return std::nullopt;
            return connect_reply(p.txid());
        }
        if (p.conn_id() != conn_id) return error_reply(p.txid(), "Connection ID missmatch");
        if (p.action() == 1) return announce_reply(p.txid());
        if (p.action() == 2) {
            size_t n = (p.data.size() - 16) / 20;
            Bytes b;
            ByteWriter w(b);
            w.u32_(2);
            w.u32_(p.txid());
            for (size_t i = 0; i < n; ++i) {
                w.u32_(static_cast<u32>(10 + i));   // seeders
                w.u32_(static_cast<u32>(100 + i));  // completed
                w.u32_(static_cast<u32>(20 + i));   // leechers
            }
            return b;
        }
        return std::nullopt;
    }
};

AnnounceRequest sample_request() {
    AnnounceRequest r;
    for (u8 i = 0; i < 20; ++i) {
        r.info_hash.bytes[i] = static_cast<u8>(0xA0 + i);
        r.peer_id.bytes[i] = static_cast<u8>('a' + i);
    }
    r.port = 51413;
    r.uploaded = 1000;
    r.downloaded = 2000;
    r.left = 3000;
    r.event = Event::started;
    r.key = 0xCAFEBABE;
    r.numwant = 200;
    return r;
}

struct AnnounceResult {
    bool called = false;
    Error err;
    AnnounceResponse resp;
};

UdpTrackerClient::AnnounceCallback capture(AnnounceResult& out) {
    return [&out](const Error& e, AnnounceResponse r) {
        out.called = true;
        out.err = e;
        out.resp = std::move(r);
    };
}

}  // namespace

TEST(udp_connect_then_announce) {
    Harness h;
    FakeTracker t;
    t.ep = Endpoint(IpAddress::v4(198, 51, 100, 7), 6969);
    t.peers = {Endpoint(IpAddress::v4(1, 2, 3, 4), 6881), Endpoint(IpAddress::v4(5, 6, 7, 8), 0),
               Endpoint(IpAddress::v4(9, 8, 7, 6), 51413)};
    AnnounceResult res;
    h.client.announce(t.ep, sample_request(), "/announce?passkey=xyz", h.now, capture(res));

    REQUIRE(h.sent.size() == 1);
    const Packet& c = h.sent[0];
    CHECK(c.to == t.ep);
    CHECK_EQ(c.data.size(), size_t(16));
    CHECK_EQ(c.conn_id(), UdpTrackerClient::kProtocolId);
    CHECK_EQ(c.action(), u32(0));

    // A reply with the wrong transaction id, or from the wrong address, is not ours.
    Bytes wrong = t.connect_reply(c.txid() + 1);
    CHECK(!h.client.on_packet(t.ep, wrong, h.now));
    CHECK(!h.client.on_packet(Endpoint(IpAddress::v4(198, 51, 100, 8), 6969), t.connect_reply(c.txid()), h.now));
    CHECK(!h.client.on_packet(Endpoint(t.ep.addr, 6970), t.connect_reply(c.txid()), h.now));
    CHECK(!h.client.on_packet(t.ep, Bytes{1, 2, 3}, h.now));
    CHECK_EQ(h.sent.size(), size_t(1));

    CHECK(h.client.on_packet(t.ep, *t.handle(c), h.now));
    REQUIRE(h.sent.size() == 2);
    const Packet& a = h.sent[1];
    CHECK_EQ(a.conn_id(), t.conn_id);
    CHECK_EQ(a.action(), u32(1));
    std::string url_data = "/announce?passkey=xyz";
    REQUIRE(a.data.size() == 98 + 2 + url_data.size());
    ByteReader r(a.data);
    r.skip(16);
    AnnounceRequest req = sample_request();
    CHECK(Hash20::from_span(r.bytes(20)) == req.info_hash);
    CHECK(Hash20::from_span(r.bytes(20)) == req.peer_id);
    CHECK_EQ(r.u64_(), u64(2000));  // downloaded
    CHECK_EQ(r.u64_(), u64(3000));  // left
    CHECK_EQ(r.u64_(), u64(1000));  // uploaded
    CHECK_EQ(r.u32_(), u32(2));     // started
    CHECK_EQ(r.u32_(), u32(0));     // ip
    CHECK_EQ(r.u32_(), u32(0xCAFEBABE));
    CHECK_EQ(r.u32_(), u32(200));
    CHECK_EQ(r.u16_(), u16(51413));
    CHECK_EQ(r.u8_(), u8(2));  // BEP 41 URLData
    CHECK_EQ(r.u8_(), u8(url_data.size()));
    CHECK_EQ(to_string(r.bytes(url_data.size())), url_data);
    CHECK(r.ok() && r.empty());

    CHECK(!res.called);
    CHECK(h.client.on_packet(t.ep, *t.handle(a), h.now));
    REQUIRE(res.called);
    CHECK(!res.err);
    CHECK_EQ(res.resp.interval, i64(1800));
    CHECK_EQ(res.resp.complete, i64(9));
    CHECK_EQ(res.resp.incomplete, i64(4));
    REQUIRE(res.resp.peers.size() == 2);  // port 0 dropped
    CHECK_EQ(res.resp.peers[1].to_string(), std::string("9.8.7.6:51413"));
    CHECK_EQ(h.client.pending_requests(), size_t(0));
    // A duplicate reply is no longer ours.
    CHECK(!h.client.on_packet(t.ep, *t.handle(a), h.now));
}

TEST(udp_connection_id_cache_and_expiry) {
    Harness h;
    FakeTracker t;
    t.ep = Endpoint(IpAddress::v4(198, 51, 100, 7), 6969);
    AnnounceResult r1, r2, r3;
    h.client.announce(t.ep, sample_request(), "", h.now, capture(r1));
    REQUIRE(h.sent.size() == 1);
    h.client.on_packet(t.ep, *t.handle(h.sent[0]), h.now);
    REQUIRE(h.sent.size() == 2);
    CHECK_EQ(h.sent[1].data.size(), size_t(98));  // no URL data option
    h.client.on_packet(t.ep, *t.handle(h.sent[1]), h.now);
    CHECK(r1.called && !r1.err);

    // Within a minute the connection id is reused: no connect.
    h.advance(Millis(30000));
    h.client.announce(t.ep, sample_request(), "/", h.now, capture(r2));
    REQUIRE(h.sent.size() == 3);
    CHECK_EQ(h.sent[2].action(), u32(1));
    CHECK_EQ(h.sent[2].conn_id(), t.conn_id);
    h.client.on_packet(t.ep, *t.handle(h.sent[2]), h.now);
    CHECK(r2.called && !r2.err);

    // After it expires we connect again.
    h.advance(Millis(31000));
    t.conn_id = 0x99;
    h.client.announce(t.ep, sample_request(), "", h.now, capture(r3));
    REQUIRE(h.sent.size() == 4);
    CHECK_EQ(h.sent[3].action(), u32(0));
    h.client.on_packet(t.ep, *t.handle(h.sent[3]), h.now);
    REQUIRE(h.sent.size() == 5);
    CHECK_EQ(h.sent[4].conn_id(), u64(0x99));
    h.client.on_packet(t.ep, *t.handle(h.sent[4]), h.now);
    CHECK(r3.called && !r3.err);
}

TEST(udp_shared_connect_and_ipv6_peers) {
    Harness h;
    FakeTracker t;
    t.ep = Endpoint(*IpAddress::parse("2001:db8::10"), 1337);
    t.peers = {Endpoint(*IpAddress::parse("2001:db8::1"), 6881), Endpoint(*IpAddress::parse("2001:db8::2"), 6882)};
    AnnounceResult a, b;
    h.client.announce(t.ep, sample_request(), "", h.now, capture(a));
    AnnounceRequest other = sample_request();
    other.info_hash.bytes[0] = 0x01;
    h.client.announce(t.ep, other, "", h.now, capture(b));
    REQUIRE(h.sent.size() == 1);  // one connect for both
    h.client.on_packet(t.ep, *t.handle(h.sent[0]), h.now);
    REQUIRE(h.sent.size() == 3);
    // Answer the second announce first.
    h.client.on_packet(t.ep, *t.handle(h.sent[2]), h.now);
    CHECK(b.called && !a.called);
    h.client.on_packet(t.ep, *t.handle(h.sent[1]), h.now);
    REQUIRE(a.called);
    REQUIRE(a.resp.peers.size() == 2);
    CHECK_EQ(a.resp.peers[0].to_string(), std::string("[2001:db8::1]:6881"));
}

TEST(udp_v4_mapped_source_accepted) {
    Harness h;
    FakeTracker t;
    t.ep = Endpoint(IpAddress::v4(203, 0, 113, 1), 80);
    AnnounceResult a;
    h.client.announce(t.ep, sample_request(), "", h.now, capture(a));
    REQUIRE(h.sent.size() == 1);
    Endpoint mapped(*IpAddress::parse("::ffff:203.0.113.1"), 80);
    CHECK(h.client.on_packet(mapped, *t.handle(h.sent[0]), h.now));
    REQUIRE(h.sent.size() == 2);
    CHECK(h.client.on_packet(mapped, *t.handle(h.sent[1]), h.now));
    CHECK(a.called && !a.err);
}

TEST(udp_scrape_multiple_hashes) {
    Harness h;
    FakeTracker t;
    t.ep = Endpoint(IpAddress::v4(198, 51, 100, 7), 6969);
    std::vector<Hash20> hashes(3);
    for (size_t i = 0; i < 3; ++i) hashes[i].bytes[0] = static_cast<u8>(i + 1);
    bool called = false;
    ScrapeResponse got;
    h.client.scrape(t.ep, hashes, h.now, [&](const Error& e, ScrapeResponse r) {
        called = true;
        CHECK(!e);
        got = std::move(r);
    });
    h.client.on_packet(t.ep, *t.handle(h.sent[0]), h.now);
    REQUIRE(h.sent.size() == 2);
    CHECK_EQ(h.sent[1].action(), u32(2));
    CHECK_EQ(h.sent[1].data.size(), size_t(16 + 60));
    h.client.on_packet(t.ep, *t.handle(h.sent[1]), h.now);
    REQUIRE(called);
    REQUIRE(got.files.size() == 3);
    const ScrapeEntry* e = got.find(hashes[2]);
    REQUIRE(e);
    CHECK_EQ(e->complete, i64(12));
    CHECK_EQ(e->downloaded, i64(102));
    CHECK_EQ(e->incomplete, i64(22));

    // Too many or no hashes: error delivered from tick, not re-entrantly.
    std::vector<Hash20> many(UdpTrackerClient::kMaxScrapeHashes + 1);
    bool err_called = false;
    h.client.scrape(t.ep, many, h.now, [&](const Error& er, ScrapeResponse) {
        err_called = true;
        CHECK(er.code == Errc::invalid_argument);
    });
    CHECK(!err_called);
    h.client.tick(h.now);
    CHECK(err_called);
}

TEST(udp_error_action) {
    Harness h;
    FakeTracker t;
    t.ep = Endpoint(IpAddress::v4(198, 51, 100, 7), 6969);
    AnnounceResult a;
    h.client.announce(t.ep, sample_request(), "", h.now, capture(a));
    h.client.on_packet(t.ep, *t.handle(h.sent[0]), h.now);
    REQUIRE(h.sent.size() == 2);
    CHECK(h.client.on_packet(t.ep, FakeTracker::error_reply(h.sent[1].txid(), "torrent not registered\n"), h.now));
    REQUIRE(a.called);
    CHECK(!a.err);
    CHECK_EQ(a.resp.failure_reason, std::string("torrent not registered"));

    // An error in reply to connect fails every request waiting for it.
    Harness h2;
    AnnounceResult b, c;
    h2.client.announce(t.ep, sample_request(), "", h2.now, capture(b));
    h2.client.announce(t.ep, sample_request(), "", h2.now, capture(c));
    REQUIRE(h2.sent.size() == 1);
    h2.client.on_packet(t.ep, FakeTracker::error_reply(h2.sent[0].txid(), "go away"), h2.now);
    CHECK(b.called && c.called);
    CHECK_EQ(b.resp.failure_reason, std::string("go away"));
}

TEST(udp_retransmit_backoff_and_timeout) {
    Harness h;  // defaults: 3 s, doubling, 4 attempts
    FakeTracker t;
    t.ep = Endpoint(IpAddress::v4(198, 51, 100, 7), 6969);
    AnnounceResult a;
    h.client.announce(t.ep, sample_request(), "", h.now, capture(a));
    REQUIRE(h.sent.size() == 1);
    u32 txid = h.sent[0].txid();
    REQUIRE(h.client.next_wakeup());
    CHECK(*h.client.next_wakeup() == h.now + Millis(3000));
    h.advance(Millis(2999));
    CHECK_EQ(h.sent.size(), size_t(1));
    h.advance(Millis(1));
    REQUIRE(h.sent.size() == 2);
    CHECK_EQ(h.sent[1].txid(), txid);  // same transaction, late replies still match
    h.advance(Millis(6000));
    CHECK_EQ(h.sent.size(), size_t(3));
    h.advance(Millis(12000));
    CHECK_EQ(h.sent.size(), size_t(4));
    CHECK(!a.called);
    h.advance(Millis(24000));
    REQUIRE(a.called);
    CHECK(a.err.code == Errc::timed_out);
    CHECK_EQ(h.sent.size(), size_t(4));
    CHECK_EQ(h.client.pending_requests(), size_t(0));
    CHECK(!h.client.next_wakeup());
}

TEST(udp_lost_announce_is_retransmitted_then_reconnects) {
    UdpTrackerClient::Config cfg;
    cfg.initial_timeout = Millis(1000);
    Harness h(cfg);
    FakeTracker t;
    t.ep = Endpoint(IpAddress::v4(198, 51, 100, 7), 6969);
    AnnounceResult a;
    h.client.announce(t.ep, sample_request(), "", h.now, capture(a));
    h.client.on_packet(t.ep, *t.handle(h.sent[0]), h.now);
    REQUIRE(h.sent.size() == 2);
    u32 announce_tx = h.sent[1].txid();
    h.advance(Millis(1000));  // first retransmission reuses the connection id
    REQUIRE(h.sent.size() == 3);
    CHECK_EQ(h.sent[2].action(), u32(1));
    CHECK_EQ(h.sent[2].txid(), announce_tx);
    h.advance(Millis(2000));  // second: refresh the connection id first
    REQUIRE(h.sent.size() == 4);
    CHECK_EQ(h.sent[3].action(), u32(0));
    h.client.on_packet(t.ep, *t.handle(h.sent[3]), h.now);
    REQUIRE(h.sent.size() == 5);
    CHECK_EQ(h.sent[4].action(), u32(1));
    // The answer to the very first announce packet still completes it.
    CHECK(h.client.on_packet(t.ep, *t.handle(h.sent[1]), h.now));
    CHECK(a.called && !a.err);
}

TEST(udp_overall_deadline_and_cancel) {
    UdpTrackerClient::Config cfg;
    cfg.initial_timeout = Millis(1000);
    cfg.max_attempts = 100;
    cfg.request_timeout = Millis(5000);
    cfg.stopped_timeout = Millis(2000);
    Harness h(cfg);
    Endpoint ep(IpAddress::v4(198, 51, 100, 7), 6969);
    AnnounceResult normal, stopped, cancelled;
    h.client.announce(ep, sample_request(), "", h.now, capture(normal));
    AnnounceRequest s = sample_request();
    s.event = Event::stopped;
    h.client.announce(ep, s, "", h.now, capture(stopped));
    u64 id = h.client.announce(ep, sample_request(), "", h.now, capture(cancelled));
    h.client.cancel(id);
    h.advance(Millis(2000));
    CHECK(stopped.called && stopped.err.code == Errc::timed_out);
    CHECK(!normal.called);
    h.advance(Millis(3000));
    CHECK(normal.called && normal.err.code == Errc::timed_out);
    CHECK(!cancelled.called);
    CHECK_EQ(h.client.pending_requests(), size_t(0));
}

TEST(udp_malformed_reply_and_hostile_peer_count) {
    Harness h;
    FakeTracker t;
    t.ep = Endpoint(IpAddress::v4(198, 51, 100, 7), 6969);
    AnnounceResult a;
    h.client.announce(t.ep, sample_request(), "", h.now, capture(a));
    h.client.on_packet(t.ep, *t.handle(h.sent[0]), h.now);
    // Matching transaction id but truncated body.
    Bytes bad;
    ByteWriter w(bad);
    w.u32_(1);
    w.u32_(h.sent[1].txid());
    w.u32_(1800);
    CHECK(h.client.on_packet(t.ep, bad, h.now));
    REQUIRE(a.called);
    CHECK(a.err.code == Errc::protocol_error);

    // A huge peer list is capped.
    AnnounceResult b;
    h.client.announce(t.ep, sample_request(), "", h.now, capture(b));
    REQUIRE(h.sent.size() == 3);
    for (u32 i = 0; i < kMaxPeersPerResponse + 100; ++i)
        t.peers.push_back(
            Endpoint(IpAddress::v4(static_cast<u8>(10 + (i >> 16)), static_cast<u8>(i >> 8), static_cast<u8>(i), 1), 1000));
    h.client.on_packet(t.ep, *t.handle(h.sent[2]), h.now);
    REQUIRE(b.called);
    CHECK_EQ(b.resp.peers.size(), kMaxPeersPerResponse);

    // Invalid tracker address: reported from tick.
    AnnounceResult c;
    h.client.announce(Endpoint(IpAddress::v4(0, 0, 0, 0), 80), sample_request(), "", h.now, capture(c));
    CHECK(!c.called);
    h.client.tick(h.now);
    CHECK(c.called && c.err.code == Errc::invalid_argument);
}
