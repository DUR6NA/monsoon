// Asynchronous TCP sockets and listeners bound to an EventLoop.
//
// Rules (see also event_loop.hpp):
//  * Loop thread only. Callbacks run on the loop thread and are never invoked
//    from inside the call that started the operation.
//  * At most one outstanding read and one outstanding write. The buffer given
//    to read_some()/write() must stay valid until its callback runs or the
//    socket is closed or destroyed.
//  * close() makes every pending callback fire with Errc::aborted (posted).
//  * Destroying a socket guarantees that none of its callbacks fires again.
//  * A TcpSocket is single-use: after close() or a failed connect, create a
//    new one.
//  * EOF is reported as Errc::eof. Connect timeouts are the caller's job (use
//    a timer and close()).
#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "base/endpoint.hpp"
#include "base/error.hpp"
#include "base/types.hpp"
#include "net/proxy.hpp"

namespace mn::net {

class EventLoop;
namespace detail {
class TcpImpl;
class ListenerImpl;
struct TcpAccess;
}  // namespace detail

struct ConnectOptions {
    // Local address to bind before connecting.
    std::optional<IpAddress> bind_address;
    // Restrict the connection to one network interface (VPN binding).
    // Linux: SO_BINDTODEVICE (interface name, e.g. "wg0").
    // Windows: IP_UNICAST_IF (adapter name, GUID or friendly name, e.g. "WireGuard").
    std::string bind_interface;
    // Connect through this proxy when proxy->enabled(). The caller decides
    // whether a connection should be proxied (ProxyConfig::proxy_peer_connections).
    std::optional<ProxyConfig> proxy;
};

class TcpSocket {
public:
    using ConnectHandler = std::function<void(Error)>;
    using IoHandler = std::function<void(Error, size_t)>;

    explicit TcpSocket(EventLoop& loop);
    ~TcpSocket();
    TcpSocket(const TcpSocket&) = delete;
    TcpSocket& operator=(const TcpSocket&) = delete;

    void connect(const Endpoint& to, ConnectHandler cb, ConnectOptions opts = {});
    // Connects to a host name. With an enabled proxy and
    // proxy->proxy_hostname_lookups the proxy resolves the name; otherwise it
    // is resolved locally and each address is tried in turn.
    void connect(const std::string& host, u16 port, ConnectHandler cb, ConnectOptions opts = {});

    // Completes with at least one byte, Errc::eof on orderly shutdown, or an error.
    void read_some(MutByteSpan buf, IoHandler cb);
    // Completes when ALL bytes have been written (or on error, with the count written).
    void write(ByteSpan data, IoHandler cb);
    void close();

    bool is_open() const;       // connecting or connected
    bool is_connected() const;  // connect completed successfully and not closed
    std::optional<Endpoint> local_endpoint() const;
    // The peer. For proxied connections this is the target, not the proxy.
    std::optional<Endpoint> remote_endpoint() const;

    // Options may be set before connect(); they are applied once the socket exists.
    Error set_nodelay(bool on);
    // 0 leaves a size at the OS default (and its auto-tuning).
    Error set_buffer_sizes(int recv_bytes, int send_bytes);

    EventLoop& loop() const { return loop_; }

private:
    friend struct detail::TcpAccess;
    TcpSocket(EventLoop& loop, std::shared_ptr<detail::TcpImpl> impl);
    EventLoop& loop_;
    std::shared_ptr<detail::TcpImpl> impl_;
};

class TcpListener {
public:
    using AcceptHandler = std::function<void(Error, std::unique_ptr<TcpSocket>)>;

    explicit TcpListener(EventLoop& loop);
    ~TcpListener();
    TcpListener(const TcpListener&) = delete;
    TcpListener& operator=(const TcpListener&) = delete;

    // Binds and listens. Port 0 picks an ephemeral port (see local_endpoint()).
    // Windows uses SO_EXCLUSIVEADDRUSE, Linux SO_REUSEADDR; IPv6 listeners are
    // IPv6-only (open a second listener for IPv4).
    Error listen(const Endpoint& at, int backlog = 128);
    // One outstanding accept at a time. After an error (e.g. out of file
    // descriptors) retry after a delay rather than immediately.
    void accept(AcceptHandler cb);
    void close();
    bool is_open() const;
    std::optional<Endpoint> local_endpoint() const;

private:
    std::shared_ptr<detail::ListenerImpl> impl_;
};

}  // namespace mn::net
