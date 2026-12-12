#include <algorithm>

#include "base/bencode.hpp"
#include "base/byte_io.hpp"
#include "base/strings.hpp"
#include "base/test.hpp"
#include "tracker/tracker_manager.hpp"
#include "tracker/tracker_pool.hpp"
#include "tracker/udp_tracker.hpp"

using namespace mn;
using namespace mn::tracker;

namespace {

bool contains(std::string_view hay, std::string_view needle) { return hay.find(needle) != std::string_view::npos; }

struct FakeIo : TrackerIo {
    struct Http {
        u64 id;
        std::string url;
        Millis timeout;
        HttpCallback cb;
        bool cancelled = false;
        bool done = false;
    };
    struct Resolve {
        u64 id;
        std::string host;
        u16 port;
        ResolveCallback cb;
        bool cancelled = false;
        bool done = false;
    };

    TimePoint t = TimePoint{} + std::chrono::hours(10);
    std::vector<Http> http;
    std::vector<Resolve> resolves;
    std::vector<std::pair<Endpoint, Bytes>> udp_sent;
    UdpTrackerClient udp_client;
    u64 next_id = 1;
    bool v6 = false;

    FakeIo()
        : udp_client([this](const Endpoint& to, ByteSpan d) { udp_sent.emplace_back(to, Bytes(d.begin(), d.end())); }) {}

    u64 http_get(const std::string& url, Millis timeout, HttpCallback cb) override {
        http.push_back({next_id, url, timeout, std::move(cb)});
        return next_id++;
    }
    void cancel_http(u64 id) override {
        for (auto& h : http)
            if (h.id == id) h.cancelled = true;
    }
    u64 resolve(const std::string& host, u16 port, ResolveCallback cb) override {
        resolves.push_back({next_id, host, port, std::move(cb)});
        return next_id++;
    }
    void cancel_resolve(u64 id) override {
        for (auto& r : resolves)
            if (r.id == id) r.cancelled = true;
    }
    UdpTrackerClient& udp() override { return udp_client; }
    bool udp_ipv6() const override { return v6; }
    TimePoint now() const override { return t; }
    i64 unix_now() const override {
        return 1'700'000'000 + std::chrono::duration_cast<Seconds>(t.time_since_epoch()).count();
    }

    std::vector<size_t> open() const {
        std::vector<size_t> v;
        for (size_t i = 0; i < http.size(); ++i)
            if (!http[i].done && !http[i].cancelled) v.push_back(i);
        return v;
    }
    void reply(size_t i, int status, std::string body) {
        REQUIRE(i < http.size() && !http[i].done && !http[i].cancelled);
        http[i].done = true;
        HttpCallback cb = http[i].cb;
        cb({}, status, std::move(body));
    }
    void fail(size_t i, Error e) {
        REQUIRE(i < http.size() && !http[i].done && !http[i].cancelled);
        http[i].done = true;
        HttpCallback cb = http[i].cb;
        cb(e, 0, {});
    }
    void resolve_reply(size_t i, Error e, std::vector<Endpoint> eps) {
        REQUIRE(i < resolves.size() && !resolves[i].done && !resolves[i].cancelled);
        resolves[i].done = true;
        ResolveCallback cb = resolves[i].cb;
        cb(e, std::move(eps));
    }
};

std::string ok_body(i64 interval, const std::vector<Endpoint>& peers = {}, i64 seeds = -1, i64 leechers = -1,
                    i64 min_interval = 0, std::string warning = {}) {
    BValue d = BValue::make_dict();
    d.set("interval", interval);
    if (min_interval) d.set("min interval", min_interval);
    if (seeds >= 0) d.set("complete", seeds);
    if (leechers >= 0) d.set("incomplete", leechers);
    if (!warning.empty()) d.set("warning message", warning);
    std::string compact;
    for (const auto& p : peers) p.append_compact(compact);
    d.set("peers", compact);
    return bencode(d);
}

std::string failure_body(std::string_view reason, std::string_view retry_in = {}) {
    BValue d = BValue::make_dict();
    d.set("failure reason", reason);
    if (!retry_in.empty()) d.set("retry in", retry_in);
    return bencode(d);
}

Hash20 make_hash(u8 seed) {
    Hash20 h;
    for (u8 i = 0; i < 20; ++i) h.bytes[i] = static_cast<u8>(seed + i);
    return h;
}

TrackerManagerConfig test_config() {
    TrackerManagerConfig c;
    c.info_hashes.v1 = make_hash(0x41);  // "ABCDEFGHIJKLMNOPQRST"
    c.peer_id = make_hash(0x61);
    c.listen_port = 6881;
    c.key = 0x1234;
    c.periodic_scrape = false;  // tested on its own
    return c;
}

Endpoint peer(u8 last, u16 port = 6881) { return Endpoint(IpAddress::v4(10, 0, 0, last), port); }

bool between(TimePoint t, TimePoint lo, TimePoint hi) { return t >= lo && t <= hi; }

}  // namespace

TEST(mgr_announce_lifecycle) {
    FakeIo io;
    TrackerManager m(io, test_config());
    std::vector<std::pair<std::vector<Endpoint>, size_t>> got;
    int status_calls = 0;
    m.on_peers = [&](std::vector<Endpoint> p, size_t i) { got.emplace_back(std::move(p), i); };
    m.on_status_changed = [&](size_t) { ++status_calls; };
    m.stats = [] {
        AnnounceStats s;
        s.left = 1000;
        s.downloaded = 5;
        s.uploaded = 7;
        return s;
    };
    REQUIRE(!m.add_tracker("http://tracker.example.org/announce", 0, TrackerSource::torrent_file));
    m.start(io.t);
    CHECK_EQ(status_calls, 0);  // never re-entrant
    REQUIRE(io.http.size() == 1);
    const std::string& url = io.http[0].url;
    CHECK(starts_with(url, "http://tracker.example.org/announce?info_hash=ABCDEFGHIJKLMNOPQRST&peer_id=abcdefghijklmnopqrst"));
    CHECK(contains(url, "&port=6881&uploaded=7&downloaded=5&left=1000"));
    CHECK(contains(url, "&event=started"));
    CHECK(contains(url, "&key=00001234"));
    CHECK(contains(url, "&numwant=200"));
    CHECK(m.status(0).state == TrackerState::updating);
    CHECK_EQ(m.summary().updating, 1);

    io.t += Millis(200);
    io.reply(0, 200, ok_body(1800, {peer(1), peer(2), peer(1)}, 10, 3));
    REQUIRE(got.size() == 1);
    CHECK_EQ(got[0].first.size(), size_t(2));  // de-duplicated
    CHECK_EQ(got[0].second, size_t(0));
    CHECK(status_calls > 0);
    TrackerStatus st = m.status(0);
    CHECK(st.state == TrackerState::working);
    CHECK(st.message.empty());
    CHECK_EQ(st.seeds, i64(10));
    CHECK_EQ(st.leechers, i64(3));
    CHECK_EQ(st.peers_returned_last, i64(2));
    CHECK_EQ(st.total_peers_returned, u64(2));
    CHECK(st.interval == Seconds(1800));
    REQUIRE(st.last_response_time);
    CHECK(*st.last_response_time == Millis(200));
    REQUIRE(st.next_announce && st.min_next_announce);
    CHECK(*st.next_announce == io.t + Seconds(1800));
    CHECK(*st.min_next_announce == io.t + Seconds(60));
    CHECK(m.summary().any_working);
    CHECK_EQ(m.summary().message, std::string("1 of 1 tracker working"));

    TimePoint done = io.t;
    io.t = done + Seconds(1799);
    m.tick(io.t);
    CHECK_EQ(io.http.size(), size_t(1));
    io.t = done + Seconds(1800);
    m.tick(io.t);
    REQUIRE(io.http.size() == 2);
    CHECK(!contains(io.http[1].url, "event="));
}

TEST(mgr_completed_exactly_once) {
    FakeIo io;
    TrackerManager m(io, test_config());
    u64 left = 500;
    m.stats = [&] {
        AnnounceStats s;
        s.left = left;
        return s;
    };
    m.add_tracker("http://a.example/announce", 0, TrackerSource::torrent_file);
    m.start(io.t);
    REQUIRE(io.http.size() == 1);
    // The torrent finishes while "started" is in flight: completed follows right after.
    left = 0;
    m.set_complete(true, io.t);
    CHECK_EQ(io.http.size(), size_t(1));
    io.reply(0, 200, ok_body(1800));
    m.tick(io.t);
    REQUIRE(io.http.size() == 2);
    CHECK(contains(io.http[1].url, "event=completed"));
    CHECK(contains(io.http[1].url, "left=0"));
    // A failed completed announce is retried as completed.
    io.fail(1, Error(Errc::timed_out));
    io.t += Seconds(3600);
    m.tick(io.t);
    REQUIRE(io.http.size() == 3);
    CHECK(contains(io.http[2].url, "event=completed"));
    io.reply(2, 200, ok_body(1800));

    // Re-check makes it incomplete then complete again: no second completed.
    m.set_complete(false, io.t);
    m.set_complete(true, io.t);
    m.tick(io.t);
    CHECK_EQ(io.http.size(), size_t(3));
    io.t += Seconds(1800);
    m.tick(io.t);
    REQUIRE(io.http.size() == 4);
    CHECK(!contains(io.http[3].url, "event="));

    // A tracker added after completion only ever sees us as a seed.
    m.add_tracker("http://b.example/announce", 0, TrackerSource::user);
    m.tick(io.t);
    REQUIRE(io.http.size() == 5);
    CHECK(contains(io.http[4].url, "b.example"));
    CHECK(contains(io.http[4].url, "event=started"));
    io.reply(4, 200, ok_body(1800));
    m.tick(io.t);
    CHECK_EQ(io.http.size(), size_t(5));
}

TEST(mgr_stop_sends_stopped_only_to_trackers_that_know_us) {
    FakeIo io;
    TrackerManager m(io, test_config());
    bool stopped = false;
    m.on_stopped = [&] { stopped = true; };
    m.add_tracker("http://a.example/announce", 0, TrackerSource::torrent_file);
    m.add_tracker("http://b.example/announce", 0, TrackerSource::torrent_file);
    m.start(io.t);
    REQUIRE(io.http.size() == 2);
    io.reply(0, 200, ok_body(1800));
    io.fail(1, Error(Errc::connection_refused));

    m.stop(io.t);
    REQUIRE(io.http.size() == 3);
    CHECK(contains(io.http[2].url, "a.example"));
    CHECK(contains(io.http[2].url, "event=stopped"));
    CHECK(contains(io.http[2].url, "numwant=0"));
    CHECK(io.http[2].timeout == Millis(5000));
    CHECK(!stopped);  // not re-entrant
    CHECK(m.stopping());
    io.reply(2, 200, ok_body(1800, {peer(9)}));
    CHECK(stopped);
    CHECK(!m.stopping());
    io.t += Seconds(7200);
    m.tick(io.t);
    CHECK_EQ(io.http.size(), size_t(3));

    // Starting again sends started to everyone.
    m.start(io.t);
    REQUIRE(io.http.size() == 5);
    CHECK(contains(io.http[3].url, "event=started"));
    CHECK(contains(io.http[4].url, "event=started"));

    // Stop with nobody to tell: on_stopped comes from the next tick.
    FakeIo io2;
    TrackerManager m2(io2, test_config());
    bool stopped2 = false;
    m2.on_stopped = [&] { stopped2 = true; };
    m2.start(io2.t);
    m2.stop(io2.t);
    CHECK(!stopped2);
    m2.tick(io2.t);
    CHECK(stopped2);
}

TEST(mgr_failure_backoff_and_plain_language_messages) {
    FakeIo io;
    TrackerManager m(io, test_config());
    m.add_tracker("http://tracker.example.org/announce", 0, TrackerSource::torrent_file);
    m.start(io.t);
    io.fail(0, Error(Errc::dns_failure));
    TrackerStatus st = m.status(0);
    CHECK(st.state == TrackerState::error);
    CHECK_EQ(st.message, std::string("Could not resolve host tracker.example.org"));
    CHECK_EQ(st.fails, 1);
    REQUIRE(st.next_announce);
    CHECK(between(*st.next_announce, io.t + Seconds(24), io.t + Seconds(36)));
    CHECK(m.summary().message == "The tracker is not working: Could not resolve host tracker.example.org");

    io.t += Seconds(36);
    m.tick(io.t);
    REQUIRE(io.http.size() == 2);
    CHECK(contains(io.http[1].url, "event=started"));  // still not acknowledged
    io.fail(1, Error(Errc::timed_out));
    st = m.status(0);
    CHECK(st.state == TrackerState::timed_out);
    CHECK_EQ(st.message, std::string("Connection timed out"));
    CHECK_EQ(st.fails, 2);
    CHECK(between(*st.next_announce, io.t + Seconds(48), io.t + Seconds(72)));

    io.t += Seconds(72);
    m.tick(io.t);
    REQUIRE(io.http.size() == 3);
    io.reply(2, 503, "");
    CHECK_EQ(m.status(0).message, std::string("Tracker returned HTTP 503 (Service Unavailable)"));

    io.t += Seconds(7200);
    m.tick(io.t);
    REQUIRE(io.http.size() == 4);
    io.reply(3, 200, "<!DOCTYPE html><html><body>Access denied</body></html>");
    CHECK(contains(m.status(0).message, "web page"));

    io.t += Seconds(7200);
    m.tick(io.t);
    REQUIRE(io.http.size() == 5);
    io.reply(4, 403, failure_body("Unregistered torrent"));
    CHECK_EQ(m.status(0).message, std::string("Unregistered torrent"));
    CHECK_EQ(m.status(0).fails, 5);
    // Backoff is capped (1 h +-20%).
    CHECK(*m.status(0).next_announce <= io.t + Seconds(4320));

    io.t += Seconds(7200);
    m.tick(io.t);
    REQUIRE(io.http.size() == 6);
    io.reply(5, 200, ok_body(900, {}, -1, -1, 0, "Please upgrade"));
    st = m.status(0);
    CHECK(st.state == TrackerState::warning);
    CHECK_EQ(st.message, std::string("Please upgrade"));
    CHECK_EQ(st.fails, 0);
    CHECK(m.summary().any_working);
}

TEST(mgr_retry_in_never_and_retry_minutes) {
    FakeIo io;
    TrackerManager m(io, test_config());
    m.add_tracker("http://a.example/announce", 0, TrackerSource::torrent_file);
    m.start(io.t);
    io.reply(0, 200, failure_body("Banned client", "never"));
    TrackerStatus st = m.status(0);
    CHECK(st.state == TrackerState::error);
    CHECK(contains(st.message, "Banned client"));
    CHECK(!st.next_announce);
    io.t += Seconds(86400);
    m.tick(io.t);
    CHECK_EQ(io.http.size(), size_t(1));
    m.force_reannounce(io.t);
    REQUIRE(io.http.size() == 2);

    BValue d = BValue::make_dict();
    d.set("failure reason", "Overloaded");
    d.set("retry in", 30);
    io.reply(1, 200, bencode(d));
    REQUIRE(m.status(0).next_announce);
    CHECK(*m.status(0).next_announce == io.t + Seconds(1800));
}

TEST(mgr_announce_modes_and_tiers) {
    auto setup = [](FakeIo& io, AnnounceMode mode) {
        TrackerManagerConfig c = test_config();
        c.mode = mode;
        auto m = std::make_unique<TrackerManager>(io, c);
        m->add_tracker("http://a.example/announce", 0, TrackerSource::torrent_file);
        m->add_tracker("http://b.example/announce", 0, TrackerSource::torrent_file);
        m->add_tracker("http://c.example/announce", 1, TrackerSource::torrent_file);
        return m;
    };
    {
        FakeIo io;
        auto m = setup(io, AnnounceMode::all_trackers);
        m->start(io.t);
        CHECK_EQ(io.http.size(), size_t(3));
    }
    {
        FakeIo io;
        auto m = setup(io, AnnounceMode::one_per_tier);
        m->start(io.t);
        REQUIRE(io.http.size() == 2);
        CHECK(contains(io.http[0].url, "a.example"));
        CHECK(contains(io.http[1].url, "c.example"));
        CHECK(m->status(1).standby);
        // A fails: B takes over within the tier, then gets promoted (BEP 12).
        io.fail(0, Error(Errc::connection_refused));
        m->tick(io.t);
        REQUIRE(io.http.size() == 3);
        CHECK(contains(io.http[2].url, "b.example"));
        io.reply(2, 200, ok_body(1800));
        CHECK(contains(m->status(0).url, "b.example"));
        CHECK(contains(m->status(1).url, "a.example"));
    }
    {
        FakeIo io;
        auto m = setup(io, AnnounceMode::bep12);
        m->start(io.t);
        REQUIRE(io.http.size() == 1);
        CHECK(contains(io.http[0].url, "a.example"));
        io.fail(0, Error(Errc::dns_failure));
        m->tick(io.t);
        REQUIRE(io.http.size() == 2);
        CHECK(contains(io.http[1].url, "b.example"));
        io.fail(1, Error(Errc::dns_failure));
        m->tick(io.t);
        REQUIRE(io.http.size() == 3);
        CHECK(contains(io.http[2].url, "c.example"));
        io.reply(2, 200, ok_body(1800));
        // C keeps being used; the failed tier-0 trackers wait.
        io.t += Seconds(1800);
        m->tick(io.t);
        REQUIRE(io.http.size() == 4);
        CHECK(contains(io.http[3].url, "c.example"));
    }
}

TEST(mgr_min_interval_and_force) {
    FakeIo io;
    TrackerManager m(io, test_config());
    m.add_tracker("http://a.example/announce", 0, TrackerSource::torrent_file);
    m.start(io.t);
    io.reply(0, 200, ok_body(1800, {}, -1, -1, 300));
    TimePoint done = io.t;
    CHECK(m.status(0).min_interval == Seconds(300));
    io.t = done + Seconds(10);
    m.force_reannounce(io.t);
    CHECK_EQ(io.http.size(), size_t(1));
    REQUIRE(m.status(0).next_announce);
    CHECK(*m.status(0).next_announce == done + Seconds(300));
    io.t = done + Seconds(299);
    m.tick(io.t);
    CHECK_EQ(io.http.size(), size_t(1));
    io.t = done + Seconds(300);
    m.tick(io.t);
    REQUIRE(io.http.size() == 2);
    io.reply(1, 200, ok_body(1800, {}, -1, -1, 300));
    m.force_reannounce(io.t, true);
    CHECK_EQ(io.http.size(), size_t(3));
    // Absurd intervals are clamped.
    io.reply(2, 200, ok_body(1));
    CHECK(m.status(0).interval == Seconds(60));
}

TEST(mgr_starving_asks_for_more_sooner) {
    FakeIo io;
    TrackerManager m(io, test_config());
    m.add_tracker("http://a.example/announce", 0, TrackerSource::torrent_file);
    m.start(io.t);
    io.reply(0, 200, ok_body(1800));
    TimePoint done = io.t;
    m.set_starving(true, io.t);
    REQUIRE(m.status(0).next_announce);
    CHECK(*m.status(0).next_announce == done + Seconds(600));
    io.t = done + Seconds(600);
    m.tick(io.t);
    REQUIRE(io.http.size() == 2);
    CHECK(contains(io.http[1].url, "numwant=400"));
    io.reply(1, 200, ok_body(1800));
    CHECK(*m.status(0).next_announce == io.t + Seconds(600));
    m.set_starving(false, io.t);
    io.t += Seconds(600);
    m.tick(io.t);
    REQUIRE(io.http.size() == 3);
    io.reply(2, 200, ok_body(1800));
    CHECK(*m.status(0).next_announce == io.t + Seconds(1800));
}

TEST(mgr_udp_tracker_end_to_end) {
    FakeIo io;
    TrackerManager m(io, test_config());
    std::vector<Endpoint> peers;
    m.on_peers = [&](std::vector<Endpoint> p, size_t) { peers = std::move(p); };
    m.add_tracker("udp://tracker.example.net:6969/announce?pk=1", 0, TrackerSource::magnet);
    m.start(io.t);
    REQUIRE(io.resolves.size() == 1);
    CHECK_EQ(io.resolves[0].host, std::string("tracker.example.net"));
    CHECK_EQ(io.resolves[0].port, u16(6969));
    Endpoint ep(IpAddress::v4(203, 0, 113, 10), 6969);
    io.resolve_reply(0, {}, {ep, Endpoint(*IpAddress::parse("2001:db8::5"), 6969)});
    REQUIRE(io.udp_sent.size() == 1);  // IPv4 only: the socket has no IPv6
    CHECK(io.udp_sent[0].first == ep);
    // Play the tracker.
    const Bytes& conn = io.udp_sent[0].second;
    Bytes reply;
    {
        ByteWriter w(reply);
        w.u32_(0);
        w.u32_(load_be32(conn.data() + 12));
        w.u64_(77);
    }
    CHECK(io.udp_client.on_packet(ep, reply, io.t));
    REQUIRE(io.udp_sent.size() == 2);
    const Bytes& ann = io.udp_sent[1].second;
    CHECK_EQ(load_be64(ann.data()), u64(77));
    std::string tail = to_string(ByteSpan(ann).subspan(ann.size() - 16));
    CHECK_EQ(tail, std::string("\x02\x0e/announce?pk=1", 16));
    Bytes ar;
    {
        ByteWriter w(ar);
        w.u32_(1);
        w.u32_(load_be32(ann.data() + 12));
        w.u32_(1200);
        w.u32_(4);
        w.u32_(6);
        peer(7).append_compact(ar);
    }
    io.t += Millis(80);
    CHECK(io.udp_client.on_packet(ep, ar, io.t));
    REQUIRE(peers.size() == 1);
    CHECK(peers[0] == peer(7));
    TrackerStatus st = m.status(0);
    CHECK(st.state == TrackerState::working);
    CHECK(st.protocol == Protocol::udp);
    CHECK_EQ(st.seeds, i64(6));
    CHECK_EQ(st.leechers, i64(4));
    CHECK(st.interval == Seconds(1200));

    // Next round reuses the DNS answer.
    io.t += Seconds(1200);
    m.tick(io.t);
    io.udp_client.tick(io.t);
    CHECK_EQ(io.resolves.size(), size_t(1));
    CHECK_EQ(io.udp_sent.size(), size_t(3));
}

TEST(mgr_udp_dual_stack_and_dns_failure) {
    FakeIo io;
    io.v6 = true;
    TrackerManager m(io, test_config());
    m.add_tracker("udp://tracker.example.net:6969", 0, TrackerSource::magnet);
    m.add_tracker("udp://dead.example:1337/announce", 0, TrackerSource::magnet);
    m.start(io.t);
    REQUIRE(io.resolves.size() == 2);
    io.resolve_reply(0, {}, {Endpoint(IpAddress::v4(203, 0, 113, 10), 6969),
                             Endpoint(*IpAddress::parse("2001:db8::5"), 6969)});
    REQUIRE(io.udp_sent.size() == 2);
    CHECK(io.udp_sent[0].first.is_v4());
    CHECK(io.udp_sent[1].first.is_v6());
    io.resolve_reply(1, Error(Errc::dns_failure, "NXDOMAIN"), {});
    CHECK_EQ(m.status(1).message, std::string("Could not resolve host dead.example"));
    // Literal addresses skip DNS.
    m.add_tracker("udp://198.51.100.1:80/announce", 0, TrackerSource::user);
    m.tick(io.t);
    CHECK_EQ(io.resolves.size(), size_t(2));
    CHECK_EQ(io.udp_sent.size(), size_t(3));
}

TEST(mgr_scrape) {
    FakeIo io;
    TrackerManager m(io, test_config());
    m.add_tracker("http://a.example/x/announce.php?pk=5", 0, TrackerSource::torrent_file);
    m.add_tracker("http://b.example/tracker", 0, TrackerSource::torrent_file);
    CHECK(!m.status(1).scrape_supported);
    m.scrape(io.t);  // works while stopped
    REQUIRE(io.http.size() == 1);
    CHECK(starts_with(io.http[0].url, "http://a.example/x/scrape.php?pk=5&info_hash=ABCDEFGHIJKLMNOPQRST"));
    CHECK(m.status(0).scraping);
    BValue files = BValue::make_dict();
    BValue e = BValue::make_dict();
    e.set("complete", 12);
    e.set("incomplete", 34);
    e.set("downloaded", 56);
    files.set(make_hash(0x41).view(), std::move(e));
    BValue d = BValue::make_dict();
    d.set("files", std::move(files));
    io.reply(0, 200, bencode(d));
    TrackerStatus st = m.status(0);
    CHECK_EQ(st.seeds, i64(12));
    CHECK_EQ(st.leechers, i64(34));
    CHECK_EQ(st.downloaded, i64(56));
    CHECK(st.last_scrape.has_value());
    CHECK(st.state == TrackerState::not_contacted);  // scrape is not an announce
    CHECK_EQ(m.summary().best_seeds, i64(12));

    m.scrape(io.t);
    REQUIRE(io.http.size() == 2);
    io.reply(1, 404, "");
    CHECK(!m.status(0).scrape_supported);
    CHECK(contains(m.status(0).scrape_message, "does not support scrape"));
}

TEST(mgr_hybrid_torrent_announces_both_hashes) {
    FakeIo io;
    TrackerManagerConfig c = test_config();
    Hash32 v2;
    for (u8 i = 0; i < 32; ++i) v2.bytes[i] = static_cast<u8>('0' + (i % 10));
    c.info_hashes.v2 = v2;
    TrackerManager m(io, c);
    std::vector<Endpoint> got;
    int calls = 0;
    m.on_peers = [&](std::vector<Endpoint> p, size_t) {
        ++calls;
        got = std::move(p);
    };
    m.add_tracker("http://a.example/announce", 0, TrackerSource::torrent_file);
    m.start(io.t);
    REQUIRE(io.http.size() == 2);
    CHECK(contains(io.http[0].url, "info_hash=ABCDEFGHIJKLMNOPQRST"));
    CHECK(contains(io.http[1].url, "info_hash=01234567890123456789"));
    io.reply(0, 200, ok_body(1800, {peer(1)}, 5, 1));
    CHECK_EQ(calls, 0);
    CHECK(m.status(0).updating);
    io.reply(1, 200, ok_body(1800, {peer(2), peer(1)}, 2, 7));
    CHECK_EQ(calls, 1);
    CHECK_EQ(got.size(), size_t(2));
    CHECK_EQ(m.status(0).seeds, i64(5));
    CHECK_EQ(m.status(0).leechers, i64(7));
}

TEST(mgr_list_management) {
    FakeIo io;
    TrackerManager m(io, test_config());
    size_t idx = 99;
    CHECK(!m.add_tracker("http://a.example/announce", 0, TrackerSource::torrent_file, &idx));
    CHECK_EQ(idx, size_t(0));
    idx = 99;
    Error dup = m.add_tracker("HTTP://A.example:80/announce/", 3, TrackerSource::user, &idx);
    CHECK(dup.code == Errc::invalid_argument);
    CHECK_EQ(idx, size_t(0));
    CHECK(m.add_tracker("garbage", 0, TrackerSource::user));
    CHECK(!m.add_tracker("wss://tracker.openwebtorrent.com", 0, TrackerSource::magnet));
    REQUIRE(m.size() == 2);
    TrackerStatus ws = m.status(1);
    CHECK(ws.state == TrackerState::disabled);
    CHECK(contains(ws.message, "WebSocket"));
    CHECK(!ws.enabled);
    CHECK(m.set_enabled(1, true).code == Errc::unsupported);
    CHECK_EQ(m.find("http://a.example/announce/").value_or(99), size_t(0));

    m.start(io.t);
    REQUIRE(io.http.size() == 1);
    // Disabling cancels the request in flight.
    CHECK(!m.set_enabled(0, false));
    CHECK(io.http[0].cancelled);
    CHECK(m.status(0).state == TrackerState::disabled);
    CHECK(!m.set_enabled(0, true));
    m.tick(io.t);
    REQUIRE(io.http.size() == 2);
    io.reply(1, 200, ok_body(1800, {}, 3, 4));

    // replace_all keeps the state of surviving trackers.
    m.replace_all({{"http://new.example/announce", 0, TrackerSource::user},
                   {"http://a.example/announce", 1, TrackerSource::torrent_file}});
    REQUIRE(m.size() == 2);
    CHECK(contains(m.status(0).url, "new.example"));
    CHECK(m.status(1).state == TrackerState::working);
    CHECK_EQ(m.status(1).seeds, i64(3));
    CHECK_EQ(m.status(1).tier, 1);

    // replace_tracker and remove_tracker cancel what is in flight.
    m.tick(io.t);
    REQUIRE(io.http.size() == 3);
    CHECK(contains(io.http[2].url, "new.example"));
    CHECK(!m.replace_tracker(0, "http://newer.example/announce"));
    CHECK(io.http[2].cancelled);
    CHECK(contains(m.status(0).url, "newer.example"));
    CHECK_EQ(m.status(0).tier, 0);
    m.tick(io.t);
    REQUIRE(io.http.size() == 4);
    CHECK(!m.remove_tracker(0));
    CHECK(io.http[3].cancelled);
    CHECK_EQ(m.size(), size_t(1));
    CHECK(m.remove_tracker(5));
}

TEST(mgr_tiers_from_torrent_file) {
    FakeIo io;
    TrackerManager m(io, test_config());
    size_t n = m.add_tiers({{"http://a1.example/announce", "http://a2.example/announce", "http://a3.example/announce"},
                            {"udp://b1.example:80"},
                            {"http://a1.example/announce"}},  // duplicate, empty tier dropped
                           TrackerSource::torrent_file);
    CHECK_EQ(n, size_t(4));
    REQUIRE(m.size() == 4);
    CHECK_EQ(m.status(0).tier, 0);
    CHECK_EQ(m.status(2).tier, 0);
    CHECK_EQ(m.status(3).tier, 1);
    CHECK(m.status(3).protocol == Protocol::udp);
}

TEST(mgr_auto_add_public_only_and_pool_reporting) {
    FakeIo io;
    TrackerPool pool(true, io.unix_now());
    TrackerManagerConfig c = test_config();
    TrackerManager pub(io, c, &pool);
    pub.add_tracker("http://a.example/announce", 0, TrackerSource::torrent_file);
    pub.start(io.t);
    io.reply(0, 200, ok_body(1800, {peer(1)}));
    const TrackerReputation* rep = pool.find("http://a.example/announce");
    REQUIRE(rep);
    CHECK_EQ(rep->successes, u32(1));

    TimePoint t0 = io.t;
    pub.set_starving(true, io.t);
    io.t = t0 + Seconds(299);
    pub.tick(io.t);
    CHECK_EQ(pub.size(), size_t(1));
    io.t = t0 + Seconds(300);
    pub.tick(io.t);
    CHECK_EQ(pub.size(), size_t(1 + 8));
    int auto_added = 0;
    for (const auto& s : pub.status()) {
        if (s.source != TrackerSource::auto_added) continue;
        ++auto_added;
        CHECK(s.state == TrackerState::updating);
        CHECK_EQ(s.tier, 1);
    }
    CHECK_EQ(auto_added, 8);
    // Cooldown: nothing more for an hour.
    io.t += Seconds(600);
    pub.tick(io.t);
    CHECK_EQ(pub.size(), size_t(9));
    // Turning private removes them.
    pub.set_private(true);
    CHECK_EQ(pub.size(), size_t(1));

    FakeIo io2;
    TrackerManagerConfig pc = test_config();
    pc.private_torrent = true;
    TrackerManager priv(io2, pc, &pool);
    priv.add_tracker("http://private.example/announce?passkey=secret", 0, TrackerSource::torrent_file);
    CHECK(priv.add_tracker("udp://open.example:1337", 0, TrackerSource::auto_added).code == Errc::permission_denied);
    std::vector<std::string> urls{"udp://open.example:1337/announce"};
    CHECK_EQ(priv.auto_add(urls, io2.t), size_t(0));
    priv.start(io2.t);
    io2.reply(0, 200, ok_body(1800));
    CHECK(pool.find("http://private.example/announce?passkey=secret") == nullptr);
    priv.set_starving(true, io2.t);
    io2.t += Seconds(3600);
    priv.tick(io2.t);
    CHECK_EQ(priv.size(), size_t(1));
}

TEST(mgr_deadline_safety_net) {
    FakeIo io;
    TrackerManagerConfig c = test_config();
    c.announce_timeout = Millis(10000);
    TrackerManager m(io, c);
    m.add_tracker("http://a.example/announce", 0, TrackerSource::torrent_file);
    m.start(io.t);
    io.t += Seconds(10);
    m.tick(io.t);
    CHECK(io.http[0].cancelled);
    CHECK(m.status(0).state == TrackerState::timed_out);
    CHECK_EQ(m.status(0).fails, 1);
}

TEST(mgr_summary_messages) {
    FakeIo io;
    TrackerManager m(io, test_config());
    CHECK(contains(m.summary().message, "No trackers"));
    m.add_tracker("http://a.example/announce", 0, TrackerSource::torrent_file);
    m.add_tracker("http://b.example/announce", 0, TrackerSource::torrent_file);
    m.add_tracker("http://c.example/announce", 0, TrackerSource::torrent_file);
    CHECK(contains(m.summary().message, "stopped"));
    m.start(io.t);
    CHECK_EQ(m.summary().message, std::string("Contacting trackers..."));
    io.reply(0, 200, ok_body(1800, {}, 9, 9));
    io.reply(1, 200, ok_body(1800, {}, 20, 1));
    io.fail(2, Error(Errc::connection_refused));
    TrackerSummary s = m.summary();
    CHECK_EQ(s.message, std::string("2 of 3 trackers working, 1 failing"));
    CHECK_EQ(s.best_seeds, i64(20));
    CHECK_EQ(s.best_leechers, i64(9));
    CHECK_EQ(s.working, 2);
    CHECK_EQ(s.failing, 1);
}

TEST(mgr_periodic_scrape_only_when_counts_are_stale) {
    FakeIo io;
    TrackerManagerConfig c = test_config();
    c.periodic_scrape = true;
    TrackerManager m(io, c);
    m.add_tracker("http://counts.example/announce", 0, TrackerSource::torrent_file);
    m.add_tracker("http://nocounts.example/announce", 0, TrackerSource::torrent_file);
    m.start(io.t);
    REQUIRE(io.http.size() == 2);
    io.reply(0, 200, ok_body(1800, {}, 4, 2));
    io.reply(1, 200, ok_body(1800));
    TimePoint t0 = io.t;
    auto scrapes = [&] {
        int n = 0;
        for (const auto& h : io.http)
            if (contains(h.url, "/scrape?")) ++n;
        return n;
    };
    for (int i = 1; i <= 60 && scrapes() == 0; ++i) {
        io.t = t0 + Seconds(10 * i);
        m.tick(io.t);
    }
    // Only the tracker that never reports swarm sizes is scraped (20-90 s after start).
    REQUIRE(scrapes() == 1);
    CHECK(io.t - t0 <= Seconds(100));
    CHECK(contains(io.http.back().url, "nocounts.example/scrape?info_hash="));
    BValue files = BValue::make_dict();
    BValue e = BValue::make_dict();
    e.set("complete", 50);
    e.set("incomplete", 60);
    files.set(make_hash(0x41).view(), std::move(e));
    BValue d = BValue::make_dict();
    d.set("files", std::move(files));
    io.reply(io.http.size() - 1, 200, bencode(d));
    CHECK_EQ(m.status(1).seeds, i64(50));
    CHECK_EQ(m.summary().best_seeds, i64(50));
    // Nothing more for either tracker until their numbers go stale (30 min).
    for (int i = 1; i <= 150; ++i) {
        io.t += Seconds(10);
        m.tick(io.t);
    }
    CHECK_EQ(scrapes(), 1);
}

TEST(mgr_no_reentrant_callbacks_for_unreachable_family) {
    FakeIo io;  // IPv4-only UDP
    TrackerManagerConfig c = test_config();
    c.periodic_scrape = true;
    TrackerManager m(io, c);
    int calls = 0;
    m.on_status_changed = [&](size_t) { ++calls; };
    m.add_tracker("udp://[2001:db8::9]:6969/announce", 0, TrackerSource::user);
    m.start(io.t);
    m.scrape(io.t);
    m.force_reannounce(io.t, true);
    CHECK_EQ(calls, 0);
    CHECK(io.udp_sent.empty());
    CHECK(io.resolves.empty());
    m.tick(io.t);
    CHECK(calls > 0);
    TrackerStatus st = m.status(0);
    CHECK(st.state == TrackerState::error);
    CHECK(contains(st.message, "No usable address"));
    CHECK(contains(st.scrape_message, "No usable address"));
    CHECK(!st.scraping);
}

TEST(mgr_owner_may_destroy_manager_from_callback) {
    FakeIo io;
    auto m = std::make_unique<TrackerManager>(io, test_config());
    m->add_tracker("http://a.example/announce", 0, TrackerSource::torrent_file);
    bool destroyed = false;
    m->on_peers = [&](std::vector<Endpoint>, size_t) {
        // Copy what we need first: the closure dies with the manager.
        bool* flag = &destroyed;
        std::unique_ptr<TrackerManager>* owner = &m;
        owner->reset();
        *flag = true;
    };
    m->on_status_changed = [&](size_t) { CHECK(!destroyed); };
    m->start(io.t);
    io.reply(0, 200, ok_body(1800, {peer(1)}));
    CHECK(destroyed);
    CHECK(!m);
}
