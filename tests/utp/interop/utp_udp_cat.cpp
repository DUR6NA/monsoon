// Interop driver: runs a Monsoon uTP Context over a real UDP socket so it can
// be tested against other implementations (e.g. libutp's `ucat`, which is what
// Transmission and uTorrent use). Linux only; not part of the CTest suite.
//
// Build (from the repo root):
//   g++ -std=c++20 -O2 -I src -o utp_udp_cat src/base/*.cpp src/utp/*.cpp tests/utp/interop/utp_udp_cat.cpp -lpthread
//
// Usage:
//   utp_udp_cat gen <bytes> <file>                     write the test pattern
//   utp_udp_cat send <ip> <port> <bytes> [loss [mbit [delay_ms]]]   connect, send the pattern, close
//   utp_udp_cat recv <port> <bytes> [loss [mbit [delay_ms]]]        accept one stream, verify the pattern
//   utp_udp_cat btget <ip> <port> <infohash> <bytes> <piece_len> [loss [mbit [delay_ms]]]
//       download a single-file v1 torrent whose content is the `gen` pattern
//   utp_udp_cat btseed <port> <infohash> <bytes> <piece_len> <seconds> [loss [mbit [delay_ms]]]
//       seed it to the first peer that connects
// `loss` drops that fraction of datagrams in each direction (e.g. 0.02); `mbit`
// and `delay_ms` emulate a link (rate, one-way delay, 500 ms tail-drop queue)
// in each direction.
#ifdef __linux__

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <random>
#include <string>

#include "utp/utp.hpp"

using namespace mn;
using namespace mn::utp;

namespace {

u8 pattern_byte(u64 i) {
    u64 z = (i / 8) + 0x9E3779B97F4A7C15ull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    z ^= z >> 31;
    return static_cast<u8>(z >> (8 * (i % 8)));
}

std::mt19937_64 g_rng(12345);
double g_loss = 0;
bool lose() { return g_loss > 0 && std::uniform_real_distribution<double>(0, 1)(g_rng) < g_loss; }

Endpoint from_sockaddr(const sockaddr_in& sa) {
    return Endpoint(IpAddress::v4(ntohl(sa.sin_addr.s_addr)), ntohs(sa.sin_port));
}
sockaddr_in to_sockaddr(const Endpoint& ep) {
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(ep.port);
    sa.sin_addr.s_addr = htonl(ep.addr.v4_host_order());
    return sa;
}

// User-space link emulation (rate limit, delay, tail-drop queue) so loopback
// behaves like a real path instead of an infinitely fast one.
struct EmuLink {
    double rate = 0;  // bytes/s; 0 = unlimited
    Duration delay{};
    size_t queue_limit = 0;
    TimePoint busy{};
    struct Pkt {
        TimePoint t;
        Endpoint ep;
        Bytes data;
    };
    std::deque<Pkt> q;
    u64 dropped = 0;
    bool enabled() const { return rate > 0 || delay > Duration::zero(); }
    void push(TimePoint now, const Endpoint& ep, ByteSpan d) {
        TimePoint start = std::max(now, busy);
        if (rate > 0) {
            const double backlog = std::chrono::duration<double>(start - now).count() * rate;
            if (backlog + static_cast<double>(d.size()) > static_cast<double>(queue_limit)) {
                ++dropped;
                return;
            }
            busy = start + std::chrono::duration_cast<Duration>(
                               std::chrono::duration<double>(static_cast<double>(d.size()) / rate));
        } else {
            busy = now;
        }
        q.push_back(Pkt{busy + delay, ep, Bytes(d.begin(), d.end())});
    }
};

double g_rate_mbit = 0;
double g_delay_ms = 0;

struct Driver {
    int fd = -1;
    std::unique_ptr<Context> ctx;
    u64 dropped = 0;
    TimePoint cur{};
    EmuLink out, in;

    explicit Driver(u16 port) {
        fd = socket(AF_INET, SOCK_DGRAM, 0);
        int buf = 4 << 20;
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof buf);
        setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf, sizeof buf);
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_port = htons(port);
        if (bind(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0) {
            std::perror("bind");
            std::exit(2);
        }
        for (EmuLink* l : {&out, &in}) {
            l->rate = g_rate_mbit * 1e6 / 8;
            l->delay = std::chrono::duration_cast<Duration>(std::chrono::duration<double, std::milli>(g_delay_ms));
            l->queue_limit = static_cast<size_t>(l->rate * 0.5) + 64 * 1024;  // 500 ms of buffer
        }
        cur = Clock::now();
        ctx = std::make_unique<Context>([this](const Endpoint& to, ByteSpan d) {
            if (lose()) {
                ++dropped;
                return;
            }
            if (out.enabled()) {
                out.push(cur, to, d);
                return;
            }
            raw_send(to, d);
        });
    }

    void raw_send(const Endpoint& to, ByteSpan d) {
        sockaddr_in sa2 = to_sockaddr(to);
        sendto(fd, d.data(), d.size(), 0, reinterpret_cast<sockaddr*>(&sa2), sizeof sa2);
    }

    // Runs the loop until done() or the deadline.
    template <class F>
    bool run(F done, double seconds) {
        const TimePoint end = Clock::now() + std::chrono::duration_cast<Duration>(std::chrono::duration<double>(seconds));
        TimePoint next_tick = Clock::now();
        u8 buf[65536];
        while (!done()) {
            TimePoint now = Clock::now();
            if (now >= end) return false;
            pollfd p{fd, POLLIN, 0};
            poll(&p, 1, (out.q.empty() && in.q.empty()) ? 2 : 0);
            now = cur = Clock::now();
            for (int i = 0; i < 1000; ++i) {
                sockaddr_in from{};
                socklen_t fl = sizeof from;
                ssize_t n = recvfrom(fd, buf, sizeof buf, MSG_DONTWAIT, reinterpret_cast<sockaddr*>(&from), &fl);
                if (n < 0) break;
                if (lose()) {
                    ++dropped;
                    continue;
                }
                if (in.enabled()) {
                    in.push(now, from_sockaddr(from), ByteSpan(buf, static_cast<size_t>(n)));
                } else {
                    ctx->on_packet(from_sockaddr(from), ByteSpan(buf, static_cast<size_t>(n)), now);
                }
            }
            while (!in.q.empty() && in.q.front().t <= now) {
                auto pkt = std::move(in.q.front());
                in.q.pop_front();
                ctx->on_packet(pkt.ep, pkt.data, now);
            }
            ctx->flush(now);
            if (now >= next_tick) {
                ctx->tick(now);
                next_tick = now + 20ms;
            }
            while (!out.q.empty() && out.q.front().t <= now) {
                raw_send(out.q.front().ep, out.q.front().data);
                out.q.pop_front();
            }
        }
        return true;
    }
};

void print_stats(const char* who, const StreamStats& s, double secs, u64 bytes) {
    std::printf("%s: %.2f s, %.1f Mbit/s, rtt %.1f ms, cwnd %zu, mtu %zu, retx %llu (fast %llu, rto %llu), "
                "loss events %llu, dup pkts %llu, ooo %llu, our_delay %.1f ms, their_delay %.1f ms\n",
                who, secs, secs > 0 ? static_cast<double>(bytes) * 8 / secs / 1e6 : 0.0,
                std::chrono::duration<double, std::milli>(s.rtt).count(), s.cwnd, s.mtu,
                static_cast<unsigned long long>(s.retransmits), static_cast<unsigned long long>(s.fast_retransmits),
                static_cast<unsigned long long>(s.timeouts), static_cast<unsigned long long>(s.loss_events),
                static_cast<unsigned long long>(s.duplicate_packets),
                static_cast<unsigned long long>(s.out_of_order_packets),
                std::chrono::duration<double, std::milli>(s.our_delay).count(),
                std::chrono::duration<double, std::milli>(s.their_delay).count());
    std::printf("%s: mtu %zu ceiling %zu done %d probes %llu lost %llu, rtt %lld us\n", who, s.mtu, s.mtu_ceiling,
                int(s.mtu_search_done), static_cast<unsigned long long>(s.mtu_probes),
                static_cast<unsigned long long>(s.mtu_probes_lost),
                static_cast<long long>(std::chrono::duration_cast<Micros>(s.rtt).count()));
}

int cmd_gen(u64 bytes, const char* path) {
    FILE* f = std::fopen(path, "wb");
    if (!f) return 2;
    std::string chunk;
    for (u64 i = 0; i < bytes;) {
        chunk.clear();
        for (int k = 0; k < 65536 && i < bytes; ++k, ++i) chunk.push_back(static_cast<char>(pattern_byte(i)));
        std::fwrite(chunk.data(), 1, chunk.size(), f);
    }
    std::fclose(f);
    return 0;
}

int cmd_send(const char* ip, u16 port, u64 bytes) {
    Driver d(0);
    auto addr = IpAddress::parse(ip);
    if (!addr) return 2;
    bool connected = false, failed = false, closed = false;
    Error close_err;
    u64 written = 0;
    std::shared_ptr<Stream> s;
    auto pump = [&] {
        u8 buf[16384];
        while (written < bytes) {
            size_t n = static_cast<size_t>(std::min<u64>(sizeof buf, bytes - written));
            for (size_t i = 0; i < n; ++i) buf[i] = pattern_byte(written + i);
            size_t w = s->write(ByteSpan(buf, n));
            written += w;
            if (w < n) return;
        }
        s->close();
    };
    const TimePoint t0 = Clock::now();
    s = d.ctx->connect(Endpoint(*addr, port), t0, [&](Error e) {
        if (e) {
            std::printf("connect failed: %s\n", e.message().c_str());
            failed = true;
            return;
        }
        connected = true;
        pump();
    });
    s->set_handlers([](ByteSpan) {}, [&] { pump(); }, [&](Error e) {
        closed = true;
        close_err = e;
    });
    bool ok = d.run([&] { return failed || closed; }, 300);
    const double secs = std::chrono::duration<double>(Clock::now() - t0).count();
    print_stats("send", s->stats(), secs, written);
    std::printf("connected=%d closed=%d close=%s written=%llu dropped=%llu\n", connected, closed,
                close_err ? close_err.message().c_str() : "ok", static_cast<unsigned long long>(written),
                static_cast<unsigned long long>(d.dropped));
    // Linger so the last ACKs go out.
    d.run([] { return false; }, 1);
    return ok && connected && closed && !close_err && written == bytes ? 0 : 1;
}

int cmd_recv(u16 port, u64 bytes) {
    Driver d(port);
    std::shared_ptr<Stream> s;
    u64 received = 0;
    bool intact = true, closed = false;
    Error close_err;
    TimePoint t0{};
    d.ctx->set_accept_handler([&](std::shared_ptr<Stream> st) {
        if (s) {
            st->reset();
            return;
        }
        s = st;
        t0 = Clock::now();
        s->set_handlers(
            [&](ByteSpan data) {
                for (u8 b : data) {
                    if (b != pattern_byte(received)) intact = false;
                    ++received;
                }
            },
            nullptr,
            [&](Error e) {
                closed = true;
                close_err = e;
            });
    });
    bool ok = d.run([&] { return closed; }, 300);
    const double secs = std::chrono::duration<double>(Clock::now() - t0).count();
    if (s) print_stats("recv", s->stats(), secs, received);
    std::printf("received=%llu intact=%d close=%s dropped=%llu\n", static_cast<unsigned long long>(received),
                intact, close_err ? close_err.message().c_str() : "ok", static_cast<unsigned long long>(d.dropped));
    d.run([] { return false; }, 2);  // our FIN and the final ACKs
    return ok && intact && received == bytes && close_err == Errc::eof ? 0 : 1;
}


// --- Minimal BitTorrent peer (v1 handshake, bitfield, unchoke, request/piece)
// for exercising other clients' uTP stacks with real traffic.

bool parse_hash(const char* hex, u8 (&out)[20]) {
    if (std::strlen(hex) != 40) return false;
    for (int i = 0; i < 20; ++i) {
        unsigned v = 0;
        if (std::sscanf(hex + 2 * i, "%2x", &v) != 1) return false;
        out[i] = static_cast<u8>(v);
    }
    return true;
}

void put32(Bytes& b, u32 v) {
    b.push_back(static_cast<u8>(v >> 24));
    b.push_back(static_cast<u8>(v >> 16));
    b.push_back(static_cast<u8>(v >> 8));
    b.push_back(static_cast<u8>(v));
}
u32 get32(const u8* p) { return (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | u32(p[3]); }

Bytes handshake(const u8 (&ih)[20]) {
    Bytes b;
    b.push_back(19);
    const char* pstr = "BitTorrent protocol";
    b.insert(b.end(), pstr, pstr + 19);
    b.insert(b.end(), 8, 0);
    b.insert(b.end(), ih, ih + 20);
    const char* pid = "-MN0001-utpinterop00";
    b.insert(b.end(), pid, pid + 20);
    return b;
}

// Buffers outgoing bytes and writes them as the stream accepts them.
struct Outbox {
    Bytes q;
    size_t off = 0;
    void flush(Stream& s) {
        while (off < q.size()) {
            size_t w = s.write(ByteSpan(q.data() + off, q.size() - off));
            if (w == 0) break;
            off += w;
        }
        if (off == q.size()) {
            q.clear();
            off = 0;
        } else if (off > (1u << 20)) {
            q.erase(q.begin(), q.begin() + static_cast<std::ptrdiff_t>(off));
            off = 0;
        }
    }
    size_t pending() const { return q.size() - off; }
};

// Splits the byte stream into the handshake and length-prefixed messages.
struct MsgReader {
    Bytes buf;
    bool got_handshake = false;
    template <class OnHs, class OnMsg>
    bool feed(ByteSpan d, OnHs on_hs, OnMsg on_msg) {
        buf.insert(buf.end(), d.begin(), d.end());
        size_t pos = 0;
        if (!got_handshake) {
            if (buf.size() < 68) return true;
            if (!on_hs(ByteSpan(buf.data(), 68))) return false;
            got_handshake = true;
            pos = 68;
        }
        while (buf.size() - pos >= 4) {
            const u32 len = get32(buf.data() + pos);
            if (len > (1u << 20)) return false;
            if (buf.size() - pos - 4 < len) break;
            if (len > 0) on_msg(buf[pos + 4], ByteSpan(buf.data() + pos + 5, len - 1));
            pos += 4 + len;
        }
        buf.erase(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(pos));
        return true;
    }
};

// Download the whole torrent from a seed and verify every block.
int cmd_btget(const char* ip, u16 port, const char* hex, u64 total, u32 piece_len) {
    u8 ih[20];
    auto addr = IpAddress::parse(ip);
    if (!parse_hash(hex, ih) || !addr) return 2;
    Driver d(0);
    std::shared_ptr<Stream> s;
    MsgReader rd;
    Outbox out;
    bool unchoked = false, failed = false, intact = true, done = false;
    u64 next = 0, received = 0;
    int outstanding = 0;
    Error close_err;
    auto pump = [&] {
        while (unchoked && outstanding < 256 && next < total) {
            const u32 index = static_cast<u32>(next / piece_len);
            const u32 begin = static_cast<u32>(next % piece_len);
            const u32 len = static_cast<u32>(std::min<u64>({16384, piece_len - begin, total - next}));
            Bytes m;
            put32(m, 13);
            m.push_back(6);
            put32(m, index);
            put32(m, begin);
            put32(m, len);
            out.q.insert(out.q.end(), m.begin(), m.end());
            next += len;
            ++outstanding;
        }
        out.flush(*s);
    };
    const TimePoint t0 = Clock::now();
    s = d.ctx->connect(Endpoint(*addr, port), t0, [&](Error e) {
        if (e) {
            std::printf("connect failed: %s\n", e.message().c_str());
            failed = true;
            return;
        }
        Bytes hs = handshake(ih);
        out.q.insert(out.q.end(), hs.begin(), hs.end());
        put32(out.q, 1);
        out.q.push_back(2);  // interested
        out.flush(*s);
    });
    s->set_handlers(
        [&](ByteSpan data) {
            bool ok = rd.feed(
                data, [&](ByteSpan hs) { return std::memcmp(hs.data() + 28, ih, 20) == 0; },
                [&](u8 id, ByteSpan body) {
                    if (id == 1) {
                        unchoked = true;
                    } else if (id == 0) {
                        unchoked = false;
                    } else if (id == 7 && body.size() >= 8) {
                        const u64 off = u64{get32(body.data())} * piece_len + get32(body.data() + 4);
                        for (size_t i = 8; i < body.size(); ++i)
                            if (body[i] != pattern_byte(off + i - 8)) intact = false;
                        received += body.size() - 8;
                        --outstanding;
                    }
                });
            if (!ok) {
                std::printf("bad handshake or message\n");
                failed = true;
                return;
            }
            pump();
            if (received == total && !done) {
                done = true;
                s->close();
            }
        },
        [&] { out.flush(*s); }, [&](Error e) {
            close_err = e;
            if (!done) failed = true;
            done = true;
        });
    TimePoint next_report = Clock::now() + 1s;
    const bool verbose = std::getenv("MN_VERBOSE") != nullptr;
    bool ok = d.run(
        [&] {
            if (verbose && Clock::now() >= next_report) {
                next_report += 1s;
                auto st = s->stats();
                std::printf("  t=%.0fs rx=%llu our_delay %.1f ms their_delay %.1f ms rtt %.1f ms cwnd %zu\n",
                            std::chrono::duration<double>(Clock::now() - t0).count(),
                            static_cast<unsigned long long>(received),
                            std::chrono::duration<double, std::milli>(st.our_delay).count(),
                            std::chrono::duration<double, std::milli>(st.their_delay).count(),
                            std::chrono::duration<double, std::milli>(st.rtt).count(), st.cwnd);
            }
            return failed || (done && s->is_closed());
        },
        600);
    const double secs = std::chrono::duration<double>(Clock::now() - t0).count();
    print_stats("btget", s->stats(), secs, received);
    std::printf("received=%llu/%llu intact=%d close=%s dropped=%llu\n", static_cast<unsigned long long>(received),
                static_cast<unsigned long long>(total), intact, close_err ? close_err.message().c_str() : "ok",
                static_cast<unsigned long long>(d.dropped));
    d.run([] { return false; }, 1);
    return ok && !failed && intact && received == total ? 0 : 1;
}

// Seed the torrent to a peer that connects to us.
int cmd_btseed(u16 port, const char* hex, u64 total, u32 piece_len, double seconds) {
    u8 ih[20];
    if (!parse_hash(hex, ih)) return 2;
    Driver d(port);
    std::shared_ptr<Stream> s;
    MsgReader rd;
    Outbox out;
    u64 served = 0;
    bool closed = false;
    Error close_err;
    TimePoint t0{}, t_last{};
    const u32 npieces = static_cast<u32>((total + piece_len - 1) / piece_len);
    d.ctx->set_accept_handler([&](std::shared_ptr<Stream> st) {
        if (s) {
            st->reset();
            return;
        }
        s = st;
        t0 = Clock::now();
        s->set_handlers(
            [&](ByteSpan data) {
                bool ok = rd.feed(
                    data,
                    [&](ByteSpan hs) {
                        if (std::memcmp(hs.data() + 28, ih, 20) != 0) return false;
                        Bytes h2 = handshake(ih);
                        out.q.insert(out.q.end(), h2.begin(), h2.end());
                        Bytes bf((npieces + 7) / 8, 0xFF);
                        if (npieces % 8) bf.back() = static_cast<u8>(0xFF << (8 - npieces % 8));
                        put32(out.q, static_cast<u32>(1 + bf.size()));
                        out.q.push_back(5);
                        out.q.insert(out.q.end(), bf.begin(), bf.end());
                        put32(out.q, 1);
                        out.q.push_back(1);  // unchoke
                        return true;
                    },
                    [&](u8 id, ByteSpan body) {
                        if (id != 6 || body.size() != 12) return;
                        const u32 index = get32(body.data()), begin = get32(body.data() + 4),
                                  len = get32(body.data() + 8);
                        const u64 off = u64{index} * piece_len + begin;
                        if (len > 131072 || off + len > total) return;
                        put32(out.q, 9 + len);
                        out.q.push_back(7);
                        put32(out.q, index);
                        put32(out.q, begin);
                        for (u32 i = 0; i < len; ++i) out.q.push_back(pattern_byte(off + i));
                        served += len;
                        t_last = Clock::now();
                    });
                if (!ok) s->reset();
                out.flush(*s);
            },
            [&] { out.flush(*s); },
            [&](Error e) {
                closed = true;
                close_err = e;
            });
    });
    d.run([&] { return closed; }, seconds);
    if (s) {
        const double secs = std::chrono::duration<double>(t_last - t0).count();
        print_stats("btseed", s->stats(), secs, served);
    }
    std::printf("served=%llu/%llu closed=%d close=%s dropped=%llu\n", static_cast<unsigned long long>(served),
                static_cast<unsigned long long>(total), closed, close_err ? close_err.message().c_str() : "-",
                static_cast<unsigned long long>(d.dropped));
    return served >= total ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc >= 4 && !std::strcmp(argv[1], "gen")) return cmd_gen(std::strtoull(argv[2], nullptr, 10), argv[3]);
    if (argc >= 5 && !std::strcmp(argv[1], "send")) {
        if (argc >= 6) g_loss = std::atof(argv[5]);
        if (argc >= 7) g_rate_mbit = std::atof(argv[6]);
        if (argc >= 8) g_delay_ms = std::atof(argv[7]);
        return cmd_send(argv[2], static_cast<u16>(std::atoi(argv[3])), std::strtoull(argv[4], nullptr, 10));
    }
    if (argc >= 4 && !std::strcmp(argv[1], "recv")) {
        if (argc >= 5) g_loss = std::atof(argv[4]);
        if (argc >= 6) g_rate_mbit = std::atof(argv[5]);
        if (argc >= 7) g_delay_ms = std::atof(argv[6]);
        return cmd_recv(static_cast<u16>(std::atoi(argv[2])), std::strtoull(argv[3], nullptr, 10));
    }
    if (argc >= 7 && !std::strcmp(argv[1], "btget")) {
        if (argc >= 8) g_loss = std::atof(argv[7]);
        if (argc >= 9) g_rate_mbit = std::atof(argv[8]);
        if (argc >= 10) g_delay_ms = std::atof(argv[9]);
        return cmd_btget(argv[2], static_cast<u16>(std::atoi(argv[3])), argv[4], std::strtoull(argv[5], nullptr, 10),
                         static_cast<u32>(std::strtoul(argv[6], nullptr, 10)));
    }
    if (argc >= 7 && !std::strcmp(argv[1], "btseed")) {
        if (argc >= 8) g_loss = std::atof(argv[7]);
        if (argc >= 9) g_rate_mbit = std::atof(argv[8]);
        if (argc >= 10) g_delay_ms = std::atof(argv[9]);
        return cmd_btseed(static_cast<u16>(std::atoi(argv[2])), argv[3], std::strtoull(argv[4], nullptr, 10),
                          static_cast<u32>(std::strtoul(argv[5], nullptr, 10)), std::atof(argv[6]));
    }
    std::fprintf(stderr, "usage: see the comment at the top of utp_udp_cat.cpp\n");
    return 2;
}

#else
int main() { return 0; }
#endif
