// Every parser in the tracker module sees bytes from the network. Feed them
// random and mutated input: they must never crash, hang or read out of
// bounds (run under ASan/UBSan to make the last part meaningful).
#include <random>

#include "base/bencode.hpp"
#include "base/byte_io.hpp"
#include "base/test.hpp"
#include "tracker/http_tracker.hpp"
#include "tracker/lsd.hpp"
#include "tracker/natpmp.hpp"
#include "tracker/udp_tracker.hpp"
#include "tracker/upnp.hpp"
#include "tracker/xml.hpp"

using namespace mn;
using namespace mn::tracker;

namespace {

struct Mutator {
    std::mt19937 rng{12345};

    size_t below(size_t n) { return n ? std::uniform_int_distribution<size_t>(0, n - 1)(rng) : 0; }
    u8 byte() { return static_cast<u8>(below(256)); }

    std::string random_string(size_t max_len) {
        std::string s(below(max_len + 1), '\0');
        for (auto& c : s) c = static_cast<char>(byte());
        return s;
    }
    // Flip, insert, delete or duplicate a few bytes of a valid sample.
    std::string mutate(std::string s) {
        size_t edits = 1 + below(8);
        for (size_t i = 0; i < edits; ++i) {
            switch (below(5)) {
                case 0:
                    if (!s.empty()) s[below(s.size())] = static_cast<char>(byte());
                    break;
                case 1: s.insert(s.begin() + static_cast<std::ptrdiff_t>(below(s.size() + 1)), static_cast<char>(byte())); break;
                case 2:
                    if (!s.empty()) s.erase(below(s.size()), 1 + below(8));
                    break;
                case 3: s = s.substr(0, below(s.size() + 1)); break;
                default: {
                    if (s.empty()) break;
                    size_t at = below(s.size());
                    s.insert(at, s.substr(at, below(32)));
                }
            }
        }
        return s;
    }
};

std::string sample_announce() {
    BValue d = BValue::make_dict();
    d.set("interval", 1800);
    d.set("complete", 3);
    d.set("peers", std::string("\x01\x02\x03\x04\x1a\xe1\x05\x06\x07\x08\x1a\xe2", 12));
    BValue list = BValue::make_list();
    BValue p = BValue::make_dict();
    p.set("ip", "2001:db8::1");
    p.set("port", 6881);
    list.push(std::move(p));
    d.set("peers6", std::move(list));
    d.set("external ip", std::string("\x01\x02\x03\x04", 4));
    return bencode(d);
}

}  // namespace

TEST(robustness_http_tracker_parsers) {
    Mutator m;
    std::string ann = sample_announce();
    std::string scrape = "d5:filesd20:aaaaaaaaaaaaaaaaaaaad8:completei5e10:downloadedi50e10:incompletei10eeee";
    for (int i = 0; i < 4000; ++i) {
        AnnounceResponse ar;
        ScrapeResponse sr;
        std::string a = (i % 4 == 0) ? m.random_string(200) : m.mutate(ann);
        (void)parse_announce_response(as_bytes(a), ar);
        CHECK(ar.peers.size() <= kMaxPeersPerResponse);
        std::string s = (i % 4 == 0) ? m.random_string(200) : m.mutate(scrape);
        (void)parse_scrape_response(as_bytes(s), sr);
        std::string url = m.mutate("http://t.example/a/announce.php?pk=1");
        (void)scrape_url_from_announce(url);
    }
}

TEST(robustness_udp_tracker_client) {
    Mutator m;
    std::vector<Bytes> sent;
    UdpTrackerClient c([&](const Endpoint&, ByteSpan d) { sent.emplace_back(d.begin(), d.end()); });
    Endpoint ep(IpAddress::v4(198, 51, 100, 1), 6969);
    TimePoint now = TimePoint{} + std::chrono::hours(1);
    AnnounceRequest req;
    int done = 0;
    for (int round = 0; round < 300; ++round) {
        c.announce(ep, req, "/announce", now, [&](const Error&, AnnounceResponse r) {
            ++done;
            CHECK(r.peers.size() <= kMaxPeersPerResponse);
        });
        Hash20 h;
        c.scrape(ep, std::span<const Hash20>(&h, 1), now, [&](const Error&, ScrapeResponse) { ++done; });
        for (int k = 0; k < 20 && !sent.empty(); ++k) {
            const Bytes& last = sent.back();
            // Reply with the right transaction id but random action and payload.
            Bytes reply;
            ByteWriter w(reply);
            w.u32_(static_cast<u32>(m.below(5)));
            w.u32_(load_be32(last.data() + 12));
            std::string junk = m.random_string(120);
            w.bytes(junk);
            if (m.below(3) == 0) reply.resize(m.below(reply.size() + 1));
            c.on_packet(ep, reply, now);
        }
        now += Millis(500);
        c.tick(now);
    }
    for (int i = 0; i < 200; ++i) {
        now += Seconds(10);
        c.tick(now);
    }
    CHECK_EQ(done, 600);  // every request finished exactly once
    CHECK_EQ(c.pending_requests(), size_t(0));
}

TEST(robustness_lsd_natpmp_upnp_xml) {
    Mutator m;
    std::string lsd = Lsd::build_message(Lsd::multicast_v4(), 6881, {Hash20{}}, "cookie");
    Bytes pcp(60, 0);
    pcp[0] = 2;
    pcp[1] = 0x81;
    std::string ssdp = "HTTP/1.1 200 OK\r\nST: x\r\nLOCATION: http://192.168.0.1:1900/d.xml\r\n\r\n";
    std::string desc =
        "<root><URLBase>http://192.168.0.1:5000/</URLBase><device><friendlyName>R</friendlyName><deviceList>"
        "<device><serviceList><service><serviceType>urn:schemas-upnp-org:service:WANIPConnection:1</serviceType>"
        "<controlURL>/ctl</controlURL></service></serviceList></device></deviceList></device></root>";
    std::string soap =
        "<s:Envelope><s:Body><s:Fault><detail><UPnPError><errorCode>718</errorCode>"
        "<errorDescription>x</errorDescription></UPnPError></detail></s:Fault></s:Body></s:Envelope>";
    for (int i = 0; i < 3000; ++i) {
        (void)Lsd::parse_message(m.mutate(lsd));
        std::string p = m.mutate(std::string(pcp.begin(), pcp.end()));
        (void)natpmp::parse_pcp_response(as_bytes(p));
        (void)natpmp::parse_natpmp_response(as_bytes(m.random_string(24)));
        (void)upnp::parse_ssdp_response(m.mutate(ssdp));
        (void)upnp::parse_description(m.mutate(desc), "http://192.168.0.1:5000/d.xml");
        (void)upnp::parse_soap_response(m.mutate(soap));
        (void)xml::parse(m.random_string(300));
        (void)xml::decode_entities(m.mutate("&#x10FFFF;&#1114112;&#xD800;&amp;&#;&#x;"));
    }
}
