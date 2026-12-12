#include "net/proxy.hpp"
#include "net_test_util.hpp"

using namespace mn;
using namespace mn::net;

namespace {
Bytes B(std::initializer_list<int> v) {
    Bytes b;
    for (int x : v) b.push_back(static_cast<u8>(x));
    return b;
}
}  // namespace

TEST(proxy_socks5_no_auth_ipv4_target) {
    ProxyConfig c;
    c.type = ProxyConfig::Type::socks5;
    c.host = "127.0.0.1";
    c.port = 1080;
    ProxyHandshake h(c, "10.1.2.3", 6881);
    CHECK(h.take_output() == B({5, 1, 0}));
    CHECK_EQ(h.bytes_wanted(), size_t(2));
    REQUIRE(!h.feed(B({5, 0})));
    CHECK(h.take_output() == B({5, 1, 0, 1, 10, 1, 2, 3, 0x1A, 0xE1}));
    CHECK_EQ(h.bytes_wanted(), size_t(2));
    REQUIRE(!h.feed(B({5, 0})));
    CHECK_EQ(h.bytes_wanted(), size_t(3));
    REQUIRE(!h.feed(B({0, 1, 9})));
    CHECK_EQ(h.bytes_wanted(), size_t(5));  // never asks for more than the reply holds
    REQUIRE(!h.feed(B({8, 7, 6, 0x12, 0x34})));
    CHECK(h.done());
    REQUIRE(h.bound().has_value());
    CHECK_EQ(h.bound()->to_string(), std::string("9.8.7.6:4660"));
    CHECK_EQ(h.bytes_wanted(), size_t(0));
}

TEST(proxy_socks5_auth_and_hostname) {
    ProxyConfig c;
    c.type = ProxyConfig::Type::socks5;
    c.host = "proxy";
    c.port = 1080;
    c.user = "bob";
    c.password = "pw";
    ProxyHandshake h(c, "tracker.example.org", 443);
    CHECK(h.take_output() == B({5, 2, 0, 2}));
    REQUIRE(!h.feed(B({5, 2})));
    CHECK(h.take_output() == B({1, 3, 'b', 'o', 'b', 2, 'p', 'w'}));
    REQUIRE(!h.feed(B({1, 0})));
    Bytes req = h.take_output();
    REQUIRE(req.size() == 5 + 19 + 2);
    CHECK_EQ(req[3], u8(3));
    CHECK_EQ(req[4], u8(19));
    CHECK_EQ(std::string(req.begin() + 5, req.begin() + 24), std::string("tracker.example.org"));
    REQUIRE(!h.feed(B({5, 0})));
    REQUIRE(!h.feed(B({0, 3, 4})));       // domain reply of length 4
    CHECK_EQ(h.bytes_wanted(), size_t(6));  // 4 + port
    REQUIRE(!h.feed(B({'a', 'b', 'c', 'd', 0, 80})));
    CHECK(h.done());
}

TEST(proxy_socks5_failures) {
    ProxyConfig c;
    c.type = ProxyConfig::Type::socks5;
    c.host = "p";
    c.port = 1;
    {
        ProxyHandshake h(c, "1.2.3.4", 1);
        h.take_output();
        CHECK(h.feed(B({5, 0xFF})) == Errc::proxy_error);
        CHECK(h.failed());
    }
    {
        ProxyHandshake h(c, "1.2.3.4", 1);
        h.take_output();
        REQUIRE(!h.feed(B({5, 0})));
        h.take_output();
        CHECK(h.feed(B({5, 5})) == Errc::connection_refused);
    }
    {
        ProxyHandshake h(c, "1.2.3.4", 1);
        h.take_output();
        CHECK(h.feed(B({4, 0})) == Errc::proxy_error);  // not SOCKS5
    }
    {
        c.user = "u";
        c.password = "p";
        ProxyHandshake h(c, "1.2.3.4", 1);
        h.take_output();
        REQUIRE(!h.feed(B({5, 2})));
        h.take_output();
        CHECK(h.feed(B({1, 1})) == Errc::proxy_error);
    }
    {
        ProxyHandshake h(c, "bad\r\nhost", 1);
        CHECK(h.failed());
    }
}

TEST(proxy_http_connect_never_overreads) {
    ProxyConfig c;
    c.type = ProxyConfig::Type::http_connect;
    c.host = "p";
    c.port = 3128;
    c.user = "u";
    c.password = "p";
    ProxyHandshake h(c, "2001:db8::1", 443);
    std::string req(as_string_view(h.take_output()));
    CHECK(starts_with(req, "CONNECT [2001:db8::1]:443 HTTP/1.1\r\n"));
    CHECK(req.find("Proxy-Authorization: Basic dTpw\r\n") != std::string::npos);
    CHECK(ends_with(req, "\r\n\r\n"));
    // Feed the response one "wanted" piece at a time, followed by tunnel data
    // that must never be consumed.
    std::string resp = "HTTP/1.1 200 Connection established\r\nX: y\r\n\r\nTUNNEL-DATA";
    size_t pos = 0;
    while (!h.done()) {
        size_t want = h.bytes_wanted();
        REQUIRE(want > 0);
        REQUIRE(!h.feed(as_bytes(std::string_view(resp).substr(pos, want))));
        pos += want;
    }
    CHECK_EQ(resp.substr(pos), std::string("TUNNEL-DATA"));
}

TEST(proxy_http_connect_rejections) {
    ProxyConfig c;
    c.type = ProxyConfig::Type::http_connect;
    c.host = "p";
    c.port = 3128;
    for (auto [resp, expect] : {std::pair<std::string, const char*>{"HTTP/1.1 407 Proxy Auth\r\n\r\n", "407"},
                                {"HTTP/1.0 403 Forbidden\r\n\r\n", "403"},
                                {"SSH-2.0-OpenSSH\r\n\r\n", "not an HTTP proxy"}}) {
        ProxyHandshake h(c, "example.com", 443);
        h.take_output();
        Error e;
        size_t pos = 0;
        while (!e && !h.done() && pos < resp.size()) {
            size_t want = h.bytes_wanted();
            e = h.feed(as_bytes(std::string_view(resp).substr(pos, want)));
            pos += want;
        }
        CHECK(e == Errc::proxy_error);
        CHECK(e.detail.find(expect) != std::string::npos);
    }
}
