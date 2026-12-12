#include "base/bencode.hpp"
#include "base/encoding.hpp"
#include "base/strings.hpp"
#include "base/test.hpp"
#include "tracker/http_tracker.hpp"
#include "tracker/tracker_url.hpp"

using namespace mn;
using namespace mn::tracker;

namespace {

Hash20 hash_from(std::initializer_list<u8> bytes) {
    Hash20 h;
    size_t i = 0;
    for (u8 b : bytes) h.bytes[i++] = b;
    return h;
}

Hash20 hash_from_string(std::string_view s) { return Hash20::from_span(as_bytes(s)); }

bool contains(std::string_view hay, std::string_view needle) { return hay.find(needle) != std::string_view::npos; }

std::string compact_v4(std::initializer_list<Endpoint> eps) {
    std::string s;
    for (const auto& e : eps) e.append_compact(s);
    return s;
}

}  // namespace

TEST(http_announce_url_basic) {
    AnnounceRequest r;
    r.info_hash = hash_from_string("abcdefghij0123456789");
    r.peer_id = hash_from_string("-MN0001-abcdefghijkl");
    r.port = 51413;
    r.uploaded = 1;
    r.downloaded = 2;
    r.left = 3;
    r.event = Event::started;
    r.numwant = 200;
    r.key = 0xDEADBEEF;
    std::string url = build_announce_url("http://tracker.example.org/announce", r);
    CHECK_EQ(url,
             std::string("http://tracker.example.org/announce?info_hash=abcdefghij0123456789"
                         "&peer_id=-MN0001-abcdefghijkl&port=51413&uploaded=1&downloaded=2&left=3"
                         "&corrupt=0&redundant=0&event=started&key=DEADBEEF&compact=1&no_peer_id=1&numwant=200"));

    // No event, tracker default numwant, tracker id, crypto, BEP 7 addresses.
    r.event = Event::none;
    r.numwant = -1;
    r.tracker_id = "id 1&x";
    r.supportcrypto = true;
    r.report_corrupt_redundant = false;
    r.ipv4 = IpAddress::parse("203.0.113.9");
    r.ipv6 = IpAddress::parse("2001:db8::1");
    url = build_announce_url("http://t.example/announce", r);
    CHECK(!contains(url, "event="));
    CHECK(!contains(url, "numwant="));
    CHECK(!contains(url, "corrupt="));
    CHECK(contains(url, "&trackerid=id%201%26x"));
    CHECK(contains(url, "&supportcrypto=1"));
    CHECK(!contains(url, "requirecrypto"));
    CHECK(contains(url, "&ipv4=203.0.113.9"));
    CHECK(contains(url, "&ipv6=2001%3Adb8%3A%3A1"));
}

TEST(http_announce_url_preserves_query_and_encodes_binary) {
    AnnounceRequest r;
    r.info_hash = hash_from({0x00, 0xff, 0x20, 0x25, 0x26, 0x3d, 0x2b, 0x3f, 'a', 'Z', '0', '-', '.', '_', '~', 0x80,
                             0x7f, 0x0a, 0x23, 0x2f});
    r.peer_id = hash_from_string("-MN0001-000000000000");
    r.port = 6881;
    r.event = Event::stopped;
    std::string url = build_announce_url("https://t.example/a/announce.php?passkey=abc123&uid=7#frag", r);
    CHECK(starts_with(url, "https://t.example/a/announce.php?passkey=abc123&uid=7&info_hash="
                           "%00%FF%20%25%26%3D%2B%3FaZ0-._~%80%7F%0A%23%2F&peer_id=-MN0001-000000000000"));
    CHECK(!contains(url, "frag"));
    CHECK(contains(url, "&event=stopped"));

    CHECK(starts_with(build_announce_url("http://x.example/announce?", r), "http://x.example/announce?info_hash="));
    CHECK(starts_with(build_announce_url("http://x.example/announce?pk=1&", r),
                      "http://x.example/announce?pk=1&info_hash="));
    CHECK(starts_with(build_announce_url("  http://x.example/ann/pk123/announce  ", r),
                      "http://x.example/ann/pk123/announce?info_hash="));
}

TEST(http_parse_compact_response) {
    BValue d = BValue::make_dict();
    d.set("interval", 1800);
    d.set("min interval", 900);
    d.set("complete", 10);
    d.set("incomplete", 5);
    d.set("downloaded", 100);
    d.set("tracker id", "abc");
    d.set("peers", compact_v4({Endpoint(IpAddress::v4(1, 2, 3, 4), 6881), Endpoint(IpAddress::v4(5, 6, 7, 8), 51413),
                               Endpoint(IpAddress::v4(9, 9, 9, 9), 0)}));
    std::string p6;
    Endpoint(*IpAddress::parse("2001:db8::7"), 6882).append_compact(p6);
    d.set("peers6", p6);
    d.set("external ip", std::string("\xcb\x00\x71\x05", 4));
    std::string body = bencode(d);

    AnnounceResponse r;
    REQUIRE(!parse_announce_response(as_bytes(body), r));
    CHECK(!r.failed());
    CHECK_EQ(r.interval, i64(1800));
    CHECK_EQ(r.min_interval, i64(900));
    CHECK_EQ(r.complete, i64(10));
    CHECK_EQ(r.incomplete, i64(5));
    CHECK_EQ(r.downloaded, i64(100));
    CHECK_EQ(r.tracker_id, std::string("abc"));
    REQUIRE(r.external_ip);
    CHECK_EQ(r.external_ip->to_string(), std::string("203.0.113.5"));
    REQUIRE(r.peers.size() == 3);  // the port-0 peer is dropped
    CHECK_EQ(r.peers[0].to_string(), std::string("1.2.3.4:6881"));
    CHECK_EQ(r.peers[1].to_string(), std::string("5.6.7.8:51413"));
    CHECK_EQ(r.peers[2].to_string(), std::string("[2001:db8::7]:6882"));

    // Leading BOM/newline and a trailing newline are tolerated.
    std::string noisy = "\xEF\xBB\xBF\n" + body + "\n";
    REQUIRE(!parse_announce_response(as_bytes(noisy), r));
    CHECK_EQ(r.peers.size(), size_t(3));

    // A truncated compact string keeps the whole entries.
    BValue t = BValue::make_dict();
    t.set("interval", 60);
    t.set("peers", compact_v4({Endpoint(IpAddress::v4(1, 2, 3, 4), 1)}) + "xyz");
    std::string tb = bencode(t);
    REQUIRE(!parse_announce_response(as_bytes(tb), r));
    CHECK_EQ(r.peers.size(), size_t(1));
}

TEST(http_parse_dict_peers) {
    BValue d = BValue::make_dict();
    d.set("interval", 600);
    BValue peers = BValue::make_list();
    auto peer = [](BValue ip, i64 port) {
        BValue p = BValue::make_dict();
        p.set("ip", std::move(ip));
        p.set("port", port);
        p.set("peer id", "-XX0000-aaaaaaaaaaaa");
        return p;
    };
    peers.push(peer("10.0.0.1", 6881));
    peers.push(peer("2001:db8::2", 6882));
    peers.push(peer("peer.example.org", 6883));            // hostname: skipped
    peers.push(peer("10.0.0.3", 0));                       // bad port
    peers.push(peer("10.0.0.4", 70000));                   // bad port
    peers.push(peer(std::string("\x0a\x00\x00\x05", 4), 6884));  // raw 4-byte address
    peers.push(peer("0.0.0.0", 6885));                     // unspecified
    peers.push(BValue(42));                                // not a dict
    d.set("peers", std::move(peers));
    std::string body = bencode(d);
    AnnounceResponse r;
    REQUIRE(!parse_announce_response(as_bytes(body), r));
    REQUIRE(r.peers.size() == 3);
    CHECK_EQ(r.peers[0].to_string(), std::string("10.0.0.1:6881"));
    CHECK_EQ(r.peers[1].to_string(), std::string("[2001:db8::2]:6882"));
    CHECK_EQ(r.peers[2].to_string(), std::string("10.0.0.5:6884"));
}

TEST(http_parse_failure_and_warning) {
    AnnounceResponse r;
    std::string body = "d14:failure reason22:Unregistered torrent\r\n8:retry in5:nevere";
    REQUIRE(!parse_announce_response(as_bytes(body), r));
    CHECK(r.failed());
    CHECK_EQ(r.failure_reason, std::string("Unregistered torrent"));
    REQUIRE(r.retry_in_minutes);
    CHECK_EQ(*r.retry_in_minutes, i64(-1));

    body = "d14:failure reason0:e";
    REQUIRE(!parse_announce_response(as_bytes(body), r));
    CHECK(r.failed());

    body = "d8:intervali1800e15:warning message26:Your client is \x01outdated\t!5:peers0:8:retry ini5ee";
    REQUIRE(!parse_announce_response(as_bytes(body), r));
    CHECK(!r.failed());
    CHECK_EQ(r.warning_message, std::string("Your client is outdated !"));
    CHECK_EQ(*r.retry_in_minutes, i64(5));

    // Negative and absurd numbers are clamped.
    body = "d8:intervali-5e12:min intervali99999999999e8:completei-1ee";
    REQUIRE(!parse_announce_response(as_bytes(body), r));
    CHECK_EQ(r.interval, i64(0));
    CHECK_EQ(r.min_interval, i64(7 * 24 * 3600));
    CHECK_EQ(r.complete, i64(-1));
}

TEST(http_parse_garbage) {
    AnnounceResponse r;
    for (std::string bad : {std::string(""), std::string("   \n"), std::string("not bencode"), std::string("li1ee"),
                            std::string("d8:intervali1800e5:peers6:abc"), std::string("d5:peers99999999999:x"),
                            std::string("i42e"), std::string(200, 'd')}) {
        Error e = parse_announce_response(as_bytes(bad), r);
        CHECK(e);
        CHECK(e.code == Errc::protocol_error);
    }
    std::string html = "<!DOCTYPE html><html><head><title>Attention Required! | Cloudflare</title></head></html>";
    Error e = parse_announce_response(as_bytes(html), r);
    REQUIRE(e);
    CHECK(contains(e.detail, "web page"));

    std::string huge(kMaxTrackerResponse + 1, 'x');
    CHECK(parse_announce_response(as_bytes(huge), r).code == Errc::too_large);
}

TEST(http_scrape_url_derivation) {
    auto s = [](std::string_view u) { return scrape_url_from_announce(u).value_or("<none>"); };
    CHECK_EQ(s("http://t.example/announce"), std::string("http://t.example/scrape"));
    CHECK_EQ(s("http://t.example/x/announce.php?passkey=1"), std::string("http://t.example/x/scrape.php?passkey=1"));
    CHECK_EQ(s("http://t.example/announce?x=/y"), std::string("http://t.example/scrape?x=/y"));
    CHECK_EQ(s("https://t.example:8443/pk/announce"), std::string("https://t.example:8443/pk/scrape"));
    CHECK_EQ(s("http://t.example/announce-secure#x"), std::string("http://t.example/scrape-secure"));
    CHECK_EQ(s("udp://t.example:1337/announce"), std::string("udp://t.example:1337/announce"));
    CHECK_EQ(s("http://t.example/a"), std::string("<none>"));
    CHECK_EQ(s("http://t.example/announce/x"), std::string("<none>"));
    CHECK_EQ(s("http://t.example/x%064announce"), std::string("<none>"));
    CHECK_EQ(s("http://t.example"), std::string("<none>"));
    CHECK_EQ(s("http://t.example?announce"), std::string("<none>"));
    CHECK_EQ(s("wss://t.example/announce"), std::string("<none>"));

    Hash20 a = hash_from_string("aaaaaaaaaaaaaaaaaaaa");
    Hash20 b = hash_from({0xff, 0x00});
    std::vector<Hash20> hs{a, b};
    CHECK_EQ(build_scrape_url("http://t.example/scrape?pk=9", hs),
             std::string("http://t.example/scrape?pk=9&info_hash=aaaaaaaaaaaaaaaaaaaa&info_hash=%FF%00%00%00%00%00"
                         "%00%00%00%00%00%00%00%00%00%00%00%00%00%00"));
}

TEST(http_scrape_parse) {
    Hash20 a = hash_from_string("aaaaaaaaaaaaaaaaaaaa");
    Hash20 b = hash_from_string("bbbbbbbbbbbbbbbbbbbb");
    BValue files = BValue::make_dict();
    BValue fa = BValue::make_dict();
    fa.set("complete", 7);
    fa.set("incomplete", 3);
    fa.set("downloaded", 99);
    fa.set("name", "x");
    files.set(a.view(), std::move(fa));
    BValue fb = BValue::make_dict();
    fb.set("complete", 1);
    files.set(b.hex(), std::move(fb));  // broken trackers key by hex
    files.set("short", BValue::make_dict());
    BValue d = BValue::make_dict();
    d.set("files", std::move(files));
    BValue flags = BValue::make_dict();
    flags.set("min_request_interval", 3600);
    d.set("flags", std::move(flags));
    std::string body = bencode(d);
    ScrapeResponse r;
    REQUIRE(!parse_scrape_response(as_bytes(body), r));
    CHECK_EQ(r.files.size(), size_t(2));
    const ScrapeEntry* ea = r.find(a);
    REQUIRE(ea);
    CHECK_EQ(ea->complete, i64(7));
    CHECK_EQ(ea->incomplete, i64(3));
    CHECK_EQ(ea->downloaded, i64(99));
    const ScrapeEntry* eb = r.find(b);
    REQUIRE(eb);
    CHECK_EQ(eb->complete, i64(1));
    CHECK_EQ(eb->incomplete, i64(-1));
    CHECK_EQ(r.min_request_interval, i64(3600));

    std::string fail = "d14:failure reason9:forbiddene";
    REQUIRE(!parse_scrape_response(as_bytes(fail), r));
    CHECK(r.failed());
    CHECK(parse_scrape_response(as_bytes(std::string("<html></html>")), r));
}

TEST(http_status_descriptions) {
    CHECK_EQ(describe_http_status(503), std::string("Tracker returned HTTP 503 (Service Unavailable)"));
    CHECK_EQ(describe_http_status(404), std::string("Tracker returned HTTP 404 (Not Found)"));
    CHECK_EQ(describe_http_status(299), std::string("Tracker returned HTTP 299"));
}

TEST(tracker_url_normalisation) {
    auto n = [](std::string_view u) { return normalize_tracker_url(u).value_or("<invalid>"); };
    CHECK_EQ(n("HTTP://Tracker.Example.org:80/announce/"), std::string("http://tracker.example.org/announce"));
    CHECK_EQ(n("https://t.example:443/announce"), std::string("https://t.example/announce"));
    CHECK_EQ(n("https://t.example:8443/announce"), std::string("https://t.example:8443/announce"));
    CHECK_EQ(n("udp://Open.Tracker:1337"), std::string("udp://open.tracker:1337/announce"));
    CHECK_EQ(n("udp://open.tracker:1337/"), std::string("udp://open.tracker:1337/announce"));
    CHECK_EQ(n("  udp://open.tracker:1337/announce#x \r\n"), std::string("udp://open.tracker:1337/announce"));
    CHECK_EQ(n("http://t.example/announce?passkey=AbC"), std::string("http://t.example/announce?passkey=AbC"));
    CHECK_EQ(n("http://[2001:DB8::1]:6969/announce"), std::string("http://[2001:db8::1]:6969/announce"));
    CHECK_EQ(n("wss://tracker.openwebtorrent.com"), std::string("wss://tracker.openwebtorrent.com/"));
    CHECK_EQ(n("udp://no-port.example/announce"), std::string("<invalid>"));
    CHECK_EQ(n("http://bad host/announce"), std::string("<invalid>"));
    CHECK_EQ(n("http:///announce"), std::string("<invalid>"));
    CHECK_EQ(n("http://a..b/announce"), std::string("<invalid>"));
    CHECK_EQ(n("not a url"), std::string("<invalid>"));
    CHECK_EQ(n("http://[zz::1]/announce"), std::string("<invalid>"));
    CHECK(protocol_of("UDP://x:1/announce") == Protocol::udp);
    CHECK(protocol_of("https://x/announce") == Protocol::https);
    CHECK(protocol_of("ws://x/announce") == Protocol::unsupported);
    CHECK(looks_public_tracker_url("udp://open.tracker:1337/announce"));
    CHECK(!looks_public_tracker_url("http://t.example/announce?passkey=1"));
    CHECK(!looks_public_tracker_url("http://t.example/abcdef0123/announce"));

    auto u = parse_tracker_url("udp://t.example:80/announce?pk=x");
    REQUIRE(u);
    CHECK_EQ(udp_url_data(*u), std::string("/announce?pk=x"));
}

TEST(tracker_sanitize_remote_text) {
    CHECK_EQ(sanitize_remote_text("  hello\r\n\tworld  "), std::string("hello world"));
    CHECK_EQ(sanitize_remote_text("bad \xff\xfe utf8"), std::string("bad \xEF\xBF\xBD\xEF\xBF\xBD utf8"));
    std::string long_text(1000, 'a');
    std::string s = sanitize_remote_text(long_text, 10);
    CHECK_EQ(s, std::string("aaaaaaaaaa\xE2\x80\xA6"));
    // Never cut inside a multi-byte sequence.
    std::string e = sanitize_remote_text("\xC3\xA9\xC3\xA9\xC3\xA9", 3);
    CHECK_EQ(e, std::string("\xC3\xA9\xE2\x80\xA6"));
    CHECK(plausible_peer(Endpoint(IpAddress::v4(1, 2, 3, 4), 1)));
    CHECK(!plausible_peer(Endpoint(IpAddress::v4(1, 2, 3, 4), 0)));
    CHECK(!plausible_peer(Endpoint(IpAddress::v4(224, 0, 0, 1), 1)));
    CHECK(!plausible_peer(Endpoint(IpAddress::v4(255, 255, 255, 255), 1)));
}
