// Helpers shared by the net tests: loop driving, an echo server, a tiny
// HTTP/1.1 server and a SOCKS5 / HTTP CONNECT proxy, all running on the
// EventLoop under test.
#pragma once

#include <array>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "base/strings.hpp"
#include "base/test.hpp"
#include "net/event_loop.hpp"
#include "net/tcp.hpp"

namespace mn::net::testutil {

// Runs the loop until `done()` or `max` elapsed. Returns done().
inline bool run_until(EventLoop& loop, const std::function<bool()>& done, Duration max = std::chrono::seconds(10)) {
    auto end = Clock::now() + max;
    while (!done() && Clock::now() < end) loop.run_for(std::chrono::milliseconds(5));
    return done();
}

inline void skip(const char* test, const std::string& why) {
    std::fprintf(stderr, "    SKIP %s: %s\n", test, why.c_str());
}

// ---------------------------------------------------------------------------
// Echo server

class EchoServer {
public:
    explicit EchoServer(EventLoop& loop, IpAddress addr = IpAddress::loopback_v4()) : listener_(loop) {
        listen_error = listener_.listen(Endpoint(addr, 0));
        if (!listen_error) {
            endpoint = *listener_.local_endpoint();
            accept_next();
        }
    }
    Error listen_error;
    Endpoint endpoint;
    int accepted = 0;
    size_t sessions_open() const { return sessions_.size(); }

private:
    struct Session {
        std::unique_ptr<TcpSocket> s;
        std::array<u8, 16384> buf{};
        void read() {
            s->read_some(buf, [this](Error e, size_t n) {
                if (e) {
                    s->close();
                    return;
                }
                s->write(ByteSpan(buf.data(), n), [this](Error we, size_t) {
                    if (we) return;
                    read();
                });
            });
        }
    };
    void accept_next() {
        listener_.accept([this](Error e, std::unique_ptr<TcpSocket> s) {
            if (e) return;
            ++accepted;
            auto sess = std::make_unique<Session>();
            sess->s = std::move(s);
            sess->read();
            sessions_.push_back(std::move(sess));
            accept_next();
        });
    }
    TcpListener listener_;
    std::vector<std::unique_ptr<Session>> sessions_;
};

// ---------------------------------------------------------------------------
// Minimal HTTP/1.1 server. The handler fills the raw response bytes; returning
// false sends nothing (used for timeout tests).

struct HttpReq {
    std::string method, path, head, body;
    std::string header(std::string_view name) const {
        for (auto line : split(head, '\n')) {
            auto l = trim(line);
            auto c = l.find(':');
            if (c != std::string_view::npos && iequals(trim(l.substr(0, c)), name))
                return std::string(trim(l.substr(c + 1)));
        }
        return {};
    }
};

class HttpServer {
public:
    using Handler = std::function<bool(const HttpReq&, std::string& response, bool& close_after)>;
    HttpServer(EventLoop& loop, Handler h) : listener_(loop), handler_(std::move(h)) {
        listen_error = listener_.listen(Endpoint(IpAddress::loopback_v4(), 0));
        if (!listen_error) {
            endpoint = *listener_.local_endpoint();
            accept_next();
        }
    }
    std::string base() const { return "http://127.0.0.1:" + std::to_string(endpoint.port); }
    Error listen_error;
    Endpoint endpoint;
    int connections = 0;
    int requests = 0;
    std::vector<HttpReq> seen;

private:
    struct Conn {
        HttpServer* srv;
        std::unique_ptr<TcpSocket> s;
        std::string in, out;
        std::array<u8, 4096> buf{};
        void read() {
            s->read_some(buf, [this](Error e, size_t n) {
                if (e) {
                    s->close();
                    return;
                }
                in.append(reinterpret_cast<const char*>(buf.data()), n);
                process();
            });
        }
        void process() {
            auto end = in.find("\r\n\r\n");
            if (end == std::string::npos) return read();
            HttpReq r;
            r.head = in.substr(0, end);
            size_t cl = 0;
            if (auto v = parse_uint(r.header("Content-Length"))) cl = static_cast<size_t>(*v);
            if (in.size() < end + 4 + cl) return read();
            r.body = in.substr(end + 4, cl);
            in.erase(0, end + 4 + cl);
            auto parts = split(std::string_view(r.head).substr(0, r.head.find("\r\n")), ' ');
            if (parts.size() >= 2) {
                r.method = std::string(parts[0]);
                r.path = std::string(parts[1]);
            }
            ++srv->requests;
            srv->seen.push_back(r);
            bool close_after = false;
            out.clear();
            if (!srv->handler_(r, out, close_after)) return;  // never answer
            s->write(as_bytes(out), [this, close_after](Error e, size_t) {
                if (e || close_after) {
                    s->close();
                    return;
                }
                process();
            });
        }
    };
    void accept_next() {
        listener_.accept([this](Error e, std::unique_ptr<TcpSocket> s) {
            if (e) return;
            ++connections;
            auto c = std::make_unique<Conn>();
            c->srv = this;
            c->s = std::move(s);
            c->read();
            conns_.push_back(std::move(c));
            accept_next();
        });
    }
    TcpListener listener_;
    Handler handler_;
    std::vector<std::unique_ptr<Conn>> conns_;
};

// ---------------------------------------------------------------------------
// Proxy server: SOCKS5 (no auth or user/pass) and HTTP CONNECT on one port.

class ProxyServer {
public:
    explicit ProxyServer(EventLoop& loop) : loop_(loop), listener_(loop) {
        listen_error = listener_.listen(Endpoint(IpAddress::loopback_v4(), 0));
        if (!listen_error) {
            endpoint = *listener_.local_endpoint();
            accept_next();
        }
    }
    Error listen_error;
    Endpoint endpoint;
    std::string require_user, require_pass;
    int tunnels = 0;
    std::vector<std::string> targets;  // "host:port" as requested by clients

private:
    struct Session {
        ProxyServer* srv;
        std::unique_ptr<TcpSocket> c, u;
        std::string in;
        std::array<u8, 1024> hb{};
        std::array<u8, 16384> a{}, b{};
        int stage = 0;  // socks: 0 greeting, 1 auth, 2 request
        bool http = false;
        bool dead = false;

        void fail() {
            dead = true;
            c->close();
            if (u) u->close();
        }
        void reply(std::string bytes, std::function<void()> then) {
            auto data = std::make_shared<std::string>(std::move(bytes));
            c->write(as_bytes(*data), [this, data, then](Error e, size_t) {
                if (e) return fail();
                if (then) then();
            });
        }
        void read() {
            c->read_some(hb, [this](Error e, size_t n) {
                if (e) return fail();
                in.append(reinterpret_cast<const char*>(hb.data()), n);
                step();
            });
        }
        void step() {
            if (in.empty()) return read();
            if (stage == 0 && in[0] == 'C') http = true;
            if (http) {
                auto end = in.find("\r\n\r\n");
                if (end == std::string::npos) return read();
                auto line = in.substr(0, in.find("\r\n"));
                auto parts = split(line, ' ');
                if (parts.size() < 2 || parts[0] != "CONNECT") return fail();
                std::string hp(parts[1]);
                auto colon = hp.rfind(':');
                std::string host = hp.substr(0, colon);
                if (host.size() > 2 && host.front() == '[') host = host.substr(1, host.size() - 2);
                u16 port = static_cast<u16>(parse_uint(hp.substr(colon + 1)).value_or(0));
                in.erase(0, end + 4);
                return connect_upstream(host, port, true);
            }
            auto u8at = [&](size_t i) { return static_cast<u8>(in[i]); };
            if (stage == 0) {
                if (in.size() < 2 || in.size() < 2u + u8at(1)) return read();
                bool offers_auth = in.find('\x02', 2) != std::string::npos;
                in.erase(0, 2u + u8at(1));
                if (!srv->require_user.empty()) {
                    if (!offers_auth) return reply(std::string("\x05\xFF", 2), [this] { fail(); });
                    stage = 1;
                    return reply(std::string("\x05\x02", 2), [this] { step(); });
                }
                stage = 2;
                return reply(std::string("\x05\x00", 2), [this] { step(); });
            }
            if (stage == 1) {
                if (in.size() < 2 || in.size() < 3u + u8at(1)) return read();
                size_t ul = u8at(1);
                if (in.size() < 3 + ul + u8at(2 + ul)) return read();
                std::string user = in.substr(2, ul), pass = in.substr(3 + ul, u8at(2 + ul));
                in.erase(0, 3 + ul + u8at(2 + ul));
                bool ok = user == srv->require_user && pass == srv->require_pass;
                if (!ok) return reply(std::string("\x01\x01", 2), [this] { fail(); });
                stage = 2;
                return reply(std::string("\x01\x00", 2), [this] { step(); });
            }
            // CONNECT request
            if (in.size() < 5) return read();
            u8 atyp = u8at(3);
            size_t need = atyp == 1 ? 10 : atyp == 4 ? 22 : atyp == 3 ? 7u + u8at(4) : 0;
            if (need == 0) return fail();
            if (in.size() < need) return read();
            std::string host;
            if (atyp == 1) host = IpAddress::v4(u8at(4), u8at(5), u8at(6), u8at(7)).to_string();
            else if (atyp == 3) host = in.substr(5, u8at(4));
            else {
                std::array<u8, 16> b6{};
                for (int i = 0; i < 16; ++i) b6[static_cast<size_t>(i)] = u8at(4 + static_cast<size_t>(i));
                host = IpAddress::v6(b6).to_string();
            }
            u16 port = static_cast<u16>(u8at(need - 2) << 8 | u8at(need - 1));
            in.erase(0, need);
            connect_upstream(host, port, false);
        }
        void connect_upstream(const std::string& host, u16 port, bool is_http) {
            srv->targets.push_back(host + ":" + std::to_string(port));
            u = std::make_unique<TcpSocket>(srv->loop_);
            auto ip = IpAddress::parse(host);
            if (!ip && iequals(host, "localhost")) ip = IpAddress::loopback_v4();
            if (!ip) {
                return reply(is_http ? std::string("HTTP/1.1 502 Bad Gateway\r\n\r\n") : std::string("\x05\x04\x00\x01\0\0\0\0\0\0", 10),
                             [this] { fail(); });
            }
            u->connect(Endpoint(*ip, port), [this, is_http](Error e) {
                if (e) {
                    return reply(is_http ? std::string("HTTP/1.1 502 Bad Gateway\r\n\r\n")
                                         : std::string("\x05\x05\x00\x01\0\0\0\0\0\0", 10),
                                 [this] { fail(); });
                }
                ++srv->tunnels;
                reply(is_http ? std::string("HTTP/1.1 200 Connection established\r\nProxy-Agent: test\r\n\r\n")
                              : std::string("\x05\x00\x00\x01\x7f\x00\x00\x01\x12\x34", 10),
                      [this] {
                          pump(c.get(), u.get(), a);
                          pump(u.get(), c.get(), b);
                      });
            });
        }
        void pump(TcpSocket* from, TcpSocket* to, std::array<u8, 16384>& buf) {
            from->read_some(buf, [this, from, to, &buf](Error e, size_t n) {
                if (e) return fail();
                to->write(ByteSpan(buf.data(), n), [this, from, to, &buf](Error we, size_t) {
                    if (we) return fail();
                    pump(from, to, buf);
                });
            });
        }
    };
    void accept_next() {
        listener_.accept([this](Error e, std::unique_ptr<TcpSocket> s) {
            if (e) return;
            auto sess = std::make_unique<Session>();
            sess->srv = this;
            sess->c = std::move(s);
            sess->read();
            sessions_.push_back(std::move(sess));
            accept_next();
        });
    }
    EventLoop& loop_;
    TcpListener listener_;
    std::vector<std::unique_ptr<Session>> sessions_;
};

}  // namespace mn::net::testutil
