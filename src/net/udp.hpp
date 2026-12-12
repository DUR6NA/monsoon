// Asynchronous UDP socket bound to an EventLoop (one per address family is
// the intended use: uTP, DHT, UDP trackers and LSD share it).
//
//  * Loop thread only.
//  * Receiving is continuous once bound and a handler is set. The ByteSpan
//    passed to the handler is only valid during the call. The handler may
//    close or destroy the socket.
//  * send_to() is synchronous and never queues: when the OS buffer is full it
//    returns Errc::would_block (counted as a drop in Stats).
//  * No heap allocation per datagram. Windows keeps several WSARecvFrom
//    outstanding; Linux drains with recvmmsg batches.
#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "base/endpoint.hpp"
#include "base/error.hpp"
#include "base/types.hpp"

namespace mn::net {

class EventLoop;
namespace detail {
class UdpImpl;
}

class UdpSocket {
public:
    using ReceiveHandler = std::function<void(const Endpoint& from, ByteSpan data)>;

    struct BindOptions {
        // Share the port with other sockets/processes (needed for multicast
        // listeners such as LSD). Windows: SO_REUSEADDR instead of the default
        // SO_EXCLUSIVEADDRUSE. Linux: SO_REUSEADDR.
        bool reuse_address = false;
        // Restrict to one interface (see ConnectOptions::bind_interface).
        std::string bind_interface;
    };

    explicit UdpSocket(EventLoop& loop);
    ~UdpSocket();
    UdpSocket(const UdpSocket&) = delete;
    UdpSocket& operator=(const UdpSocket&) = delete;

    // IPv6 sockets are IPv6-only. Port 0 picks an ephemeral port.
    Error bind(const Endpoint& at, BindOptions opts);
    Error bind(const Endpoint& at) { return bind(at, BindOptions{}); }
    void set_receive_handler(ReceiveHandler h);
    Error send_to(const Endpoint& to, ByteSpan data);

    // `iface`: local address of the interface to join on (IPv4), or any
    // address of the interface (IPv6, mapped to its index). Default: OS choice.
    Error join_multicast(const IpAddress& group, std::optional<IpAddress> iface = std::nullopt);
    Error leave_multicast(const IpAddress& group, std::optional<IpAddress> iface = std::nullopt);
    // Outgoing interface for multicast sends.
    Error set_multicast_interface(const IpAddress& iface);
    Error set_multicast_ttl(int ttl);
    Error set_multicast_loopback(bool on);
    Error set_broadcast(bool on);
    // 0 leaves a size unchanged. The OS may clamp (Linux: net.core.rmem_max);
    // check buffer_sizes() for the effective values.
    Error set_buffer_sizes(int recv_bytes, int send_bytes);
    // Effective {receive, send} buffer sizes as reported by the OS.
    std::pair<int, int> buffer_sizes() const;

    void close();
    bool is_open() const;
    std::optional<Endpoint> local_endpoint() const;

    // Largest datagram the socket can receive; bigger ones are dropped and
    // counted in Stats::udp_truncated.
    static constexpr size_t kMaxDatagram = 65536;

private:
    std::shared_ptr<detail::UdpImpl> impl_;
};

}  // namespace mn::net
