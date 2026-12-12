// Internal: TCP socket and listener implementation objects.
#pragma once

#include <memory>
#include <optional>
#include <string>

#include "net/detail/loop_core.hpp"
#include "net/proxy.hpp"
#include "net/tcp.hpp"

namespace mn::net::detail {

class TcpImpl final : public IoObject {
public:
    explicit TcpImpl(LoopCore& c) : core(c) {}
    ~TcpImpl() override;

    enum class St : u8 { idle, resolving, connecting, handshaking, connected, closed };

    // ---- operations (common code, tcp_common.cpp)
    void connect_ep(const Endpoint& to, TcpSocket::ConnectHandler cb, ConnectOptions opts);
    void connect_host(const std::string& host, u16 port, TcpSocket::ConnectHandler cb, ConnectOptions opts);
    void read_some(MutByteSpan buf, TcpSocket::IoHandler cb);
    void write(ByteSpan data, TcpSocket::IoHandler cb);
    void close();
    void owner_gone();  // TcpSocket destroyed: drop callbacks, close
    Error set_nodelay(bool on);
    Error set_buffer_sizes(int r, int s);
    void on_scheduled() override;

    // ---- platform (tcp_win.cpp / tcp_linux.cpp)
    Error start_connect(const Endpoint& ep);  // opens the socket, issues connect
    Error adopt(socket_t s);                  // accepted socket
    void close_native();
    void kick_read();
    void kick_write();
    void platform_progress();  // from on_scheduled
#ifdef _WIN32
    void on_complete(IocpOp& op, DWORD bytes, bool ok) override;
#else
    void on_events(u32 events) override;
#endif

    // ---- helpers
    void apply_options();
    void on_raw_connect_done(Error e);
    void start_attempt();
    void connect_attempt_failed(Error e);
    void finish_connect(Error e);  // deferred delivery via schedule()
    void begin_proxy_handshake();
    void hs_step();
    void hs_read_more();
    void complete_read(Error e, size_t n);
    void complete_write(Error e);
    void post_error(std::function<void()> fn);

    LoopCore& core;
    socket_t sock = kInvalidSocket;
    St st = St::idle;
    bool owner_alive = true;
    bool counted = false;

    int opt_nodelay = -1;
    int opt_rcvbuf = 0, opt_sndbuf = 0;

    // connect
    ConnectOptions opts;
    TcpSocket::ConnectHandler connect_cb;
    std::optional<Error> connect_result;  // ready to deliver
    std::vector<Endpoint> targets;        // addresses to try (target or proxy)
    size_t target_idx = 0;
    Error last_connect_error;
    std::string target_host;              // final target (proxied connects)
    u16 target_port = 0;
    std::optional<Endpoint> target_ep;    // final target endpoint if known
    bool via_proxy = false;
    u64 resolve_id = 0;
    std::unique_ptr<ProxyHandshake> hs;
    Bytes hs_out;
    Bytes hs_in;
    size_t hs_have = 0;

    // read
    bool r_active = false;
    MutByteSpan rbuf;
    TcpSocket::IoHandler rcb;
    std::optional<Error> r_deferred;

    // write
    bool w_active = false;
    ByteSpan wbuf;
    size_t wdone = 0;
    TcpSocket::IoHandler wcb;
    std::optional<Error> w_deferred;

#ifdef _WIN32
    IocpOp connect_op, read_op, write_op;
    bool maybe_readable = false;
#else
    bool registered = false;
    bool raw_connecting = false;
    std::optional<Error> raw_connect_result;
    bool readable = false, writable = false, hup = false;
    void try_read();
    void try_write();
#endif
#ifdef _WIN32
    void try_read();
    void issue_zero_read();
    void issue_write_chunk();
#endif
};

class ListenerImpl final : public IoObject {
public:
    explicit ListenerImpl(LoopCore& c) : core(c) {}
    ~ListenerImpl() override;

    Error listen(const Endpoint& at, int backlog);
    void accept(TcpListener::AcceptHandler cb);
    void close();
    void owner_gone();
    void on_scheduled() override;
#ifdef _WIN32
    void on_complete(IocpOp& op, DWORD bytes, bool ok) override;
    void issue_accept();
    IocpOp accept_op;
    socket_t accept_sock = kInvalidSocket;
    alignas(8) u8 addr_buf[2 * (sizeof(sockaddr_storage) + 16)]{};
#else
    void on_events(u32 events) override;
    void try_accept();
    bool readable = false;
#endif
    void deliver(Error e, socket_t s);

    LoopCore& core;
    socket_t sock = kInvalidSocket;
    int family = AF_INET;
    bool closed = false;
    bool owner_alive = true;
    bool a_active = false;
    TcpListener::AcceptHandler acb;
    std::optional<Error> a_deferred;
};

struct TcpAccess {
    static std::unique_ptr<TcpSocket> make(EventLoop& loop, std::shared_ptr<TcpImpl> impl) {
        return std::unique_ptr<TcpSocket>(new TcpSocket(loop, std::move(impl)));
    }
};

}  // namespace mn::net::detail
