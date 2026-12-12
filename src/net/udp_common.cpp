#include <cstring>

#include "net/detail/udp_impl.hpp"
#include "net/event_loop.hpp"
#include "net/interfaces.hpp"

namespace mn::net {

UdpSocket::UdpSocket(EventLoop& loop) : impl_(std::make_shared<detail::UdpImpl>(loop.core())) {}
UdpSocket::~UdpSocket() { impl_->owner_gone(); }
Error UdpSocket::bind(const Endpoint& at, BindOptions opts) { return impl_->bind(at, opts); }
void UdpSocket::set_receive_handler(ReceiveHandler h) { impl_->set_handler(std::move(h)); }
Error UdpSocket::send_to(const Endpoint& to, ByteSpan data) { return impl_->send_to(to, data); }
Error UdpSocket::join_multicast(const IpAddress& group, std::optional<IpAddress> iface) {
    return impl_->membership(group, iface, true);
}
Error UdpSocket::leave_multicast(const IpAddress& group, std::optional<IpAddress> iface) {
    return impl_->membership(group, iface, false);
}
Error UdpSocket::set_multicast_interface(const IpAddress& iface) { return impl_->set_multicast_interface(iface); }
Error UdpSocket::set_multicast_ttl(int ttl) { return impl_->set_multicast_ttl(ttl); }
Error UdpSocket::set_multicast_loopback(bool on) { return impl_->set_multicast_loopback(on); }
Error UdpSocket::set_broadcast(bool on) {
    if (!impl_->is_open()) return Error(Errc::invalid_argument, "UDP socket is not bound");
    return detail::set_int_option(impl_->sock, SOL_SOCKET, SO_BROADCAST, on ? 1 : 0, "SO_BROADCAST");
}
Error UdpSocket::set_buffer_sizes(int r, int s) {
    if (!impl_->is_open()) return Error(Errc::invalid_argument, "UDP socket is not bound");
    if (r < 0 || s < 0) return Error(Errc::invalid_argument, "negative buffer size");
    return detail::set_buffer_sizes(impl_->sock, r, s);
}
std::pair<int, int> UdpSocket::buffer_sizes() const {
    int r = 0, s = 0;
    if (!impl_->is_open()) return {0, 0};
    detail::sock_len len = sizeof(int);
#ifdef _WIN32
    ::getsockopt(impl_->sock, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<char*>(&r), &len);
    len = sizeof(int);
    ::getsockopt(impl_->sock, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<char*>(&s), &len);
#else
    ::getsockopt(impl_->sock, SOL_SOCKET, SO_RCVBUF, &r, &len);
    len = sizeof(int);
    ::getsockopt(impl_->sock, SOL_SOCKET, SO_SNDBUF, &s, &len);
#endif
    return {r, s};
}
void UdpSocket::close() { impl_->close(); }
bool UdpSocket::is_open() const { return impl_->is_open(); }
std::optional<Endpoint> UdpSocket::local_endpoint() const {
    return impl_->is_open() ? detail::local_endpoint_of(impl_->sock) : std::nullopt;
}

namespace detail {

namespace {
std::optional<u32> index_for_address(const IpAddress& a) {
    for (const auto& itf : list_interfaces())
        for (const auto& ia : itf.addresses)
            if (ia.addr == a) return itf.index;
    return std::nullopt;
}
}  // namespace

Error UdpImpl::bind(const Endpoint& at_in, const UdpSocket::BindOptions& o) {
    if (sock != kInvalidSocket || closed) return Error(Errc::invalid_argument, "UDP socket already bound");
    Endpoint at(at_in.addr.unmapped(), at_in.port);
    family = af_of(at);
    if (Error e = open_socket(family)) return e;
    auto fail = [&](Error e) {
        close_native();
        return e;
    };
    if (family == AF_INET6)
        if (Error e = set_int_option(sock, IPPROTO_IPV6, IPV6_V6ONLY, 1, "IPV6_V6ONLY")) return fail(e);
#ifdef _WIN32
    if (o.reuse_address) {
        if (Error e = set_int_option(sock, SOL_SOCKET, SO_REUSEADDR, 1, "SO_REUSEADDR")) return fail(e);
    } else {
        if (Error e = set_int_option(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1, "SO_EXCLUSIVEADDRUSE")) return fail(e);
    }
#else
    if (o.reuse_address)
        if (Error e = set_int_option(sock, SOL_SOCKET, SO_REUSEADDR, 1, "SO_REUSEADDR")) return fail(e);
#endif
    if (!o.bind_interface.empty())
        if (Error e = bind_to_interface(sock, family, o.bind_interface)) return fail(e);
    sockaddr_storage ss;
    sock_len len = to_sockaddr(at, ss);
    if (::bind(sock, reinterpret_cast<sockaddr*>(&ss), len) != 0)
        return fail(socket_error(last_socket_error(), "binding UDP socket to " + at.to_string()));
    if (Error e = after_bind()) return fail(e);
    if (handler) start_receiving();
    return {};
}

void UdpImpl::set_handler(UdpSocket::ReceiveHandler h) {
    if (h) handler = std::make_shared<UdpSocket::ReceiveHandler>(std::move(h));
    else handler.reset();
    if (handler && is_open()) start_receiving();
}

Error UdpImpl::send_to(const Endpoint& to_in, ByteSpan data) {
    if (!is_open()) return Error(Errc::invalid_argument, "UDP socket is not bound");
    if (data.size() > 65507) return Error(Errc::too_large);
    const IpAddress addr = to_in.addr.unmapped();
    if ((family == AF_INET) != addr.is_v4()) return Error(Errc::invalid_argument, "address family mismatch");
    sockaddr_storage ss;
    sock_len len = to_sockaddr(Endpoint(addr, to_in.port), ss);
#ifdef _WIN32
    int r = ::sendto(sock, reinterpret_cast<const char*>(data.data()), static_cast<int>(data.size()), 0,
                     reinterpret_cast<sockaddr*>(&ss), len);
    if (r == SOCKET_ERROR) {
        int e = ::WSAGetLastError();
        if (e == WSAEWOULDBLOCK || e == WSAENOBUFS) {
            Counters::add(core.ctr.udp_send_drops);
            return Error(Errc::would_block);
        }
        Counters::add(core.ctr.udp_send_errors);
        return Error::from_native(e);
    }
#else
    ssize_t r;
    do {
        r = ::sendto(sock, data.data(), data.size(), MSG_DONTWAIT | MSG_NOSIGNAL, reinterpret_cast<sockaddr*>(&ss),
                     len);
    } while (r < 0 && errno == EINTR);
    if (r < 0) {
        int e = errno;
        if (e == EAGAIN || e == EWOULDBLOCK || e == ENOBUFS) {
            Counters::add(core.ctr.udp_send_drops);
            return Error(Errc::would_block);
        }
        Counters::add(core.ctr.udp_send_errors);
        return Error::from_native(e);
    }
#endif
    Counters::add(core.ctr.udp_dgrams_out);
    Counters::add(core.ctr.udp_bytes_out, data.size());
    return {};
}

Error UdpImpl::membership(const IpAddress& group_in, const std::optional<IpAddress>& iface, bool join) {
    if (!is_open()) return Error(Errc::invalid_argument, "UDP socket is not bound");
    const IpAddress group = group_in.unmapped();
    if (!group.is_multicast()) return Error(Errc::invalid_argument, group.to_string() + " is not a multicast address");
    if ((family == AF_INET) != group.is_v4()) return Error(Errc::invalid_argument, "address family mismatch");
    int rc;
    if (family == AF_INET) {
        ip_mreq m{};
        std::memcpy(&m.imr_multiaddr, group.bytes().data(), 4);
        if (iface) {
            if (!iface->unmapped().is_v4()) return Error(Errc::invalid_argument, "interface address must be IPv4");
            std::memcpy(&m.imr_interface, iface->unmapped().bytes().data(), 4);
        }
        rc = ::setsockopt(sock, IPPROTO_IP, join ? IP_ADD_MEMBERSHIP : IP_DROP_MEMBERSHIP,
                          reinterpret_cast<const char*>(&m), sizeof(m));
    } else {
        ipv6_mreq m{};
        std::memcpy(&m.ipv6mr_multiaddr, group.bytes().data(), 16);
        if (iface) {
            auto idx = index_for_address(*iface);
            if (!idx) return Error(Errc::not_found, "no interface has address " + iface->to_string());
            m.ipv6mr_interface = *idx;
        }
        rc = ::setsockopt(sock, IPPROTO_IPV6, join ? IPV6_JOIN_GROUP : IPV6_LEAVE_GROUP,
                          reinterpret_cast<const char*>(&m), sizeof(m));
    }
    if (rc != 0)
        return socket_error(last_socket_error(), std::string(join ? "joining" : "leaving") + " multicast group " +
                                                     group.to_string());
    return {};
}

Error UdpImpl::set_multicast_interface(const IpAddress& iface_in) {
    if (!is_open()) return Error(Errc::invalid_argument, "UDP socket is not bound");
    const IpAddress iface = iface_in.unmapped();
    int rc;
    if (family == AF_INET) {
        if (!iface.is_v4()) return Error(Errc::invalid_argument, "interface address must be IPv4");
        in_addr a{};
        std::memcpy(&a, iface.bytes().data(), 4);
        rc = ::setsockopt(sock, IPPROTO_IP, IP_MULTICAST_IF, reinterpret_cast<const char*>(&a), sizeof(a));
    } else {
        auto idx = index_for_address(iface);
        if (!idx) return Error(Errc::not_found, "no interface has address " + iface.to_string());
#ifdef _WIN32
        DWORD v = *idx;
#else
        unsigned int v = *idx;
#endif
        rc = ::setsockopt(sock, IPPROTO_IPV6, IPV6_MULTICAST_IF, reinterpret_cast<const char*>(&v), sizeof(v));
    }
    if (rc != 0) return socket_error(last_socket_error(), "setting multicast interface");
    return {};
}

Error UdpImpl::set_multicast_ttl(int ttl) {
    if (!is_open()) return Error(Errc::invalid_argument, "UDP socket is not bound");
    if (ttl < 0 || ttl > 255) return Error(Errc::invalid_argument, "multicast TTL out of range");
    if (family == AF_INET) return set_int_option(sock, IPPROTO_IP, IP_MULTICAST_TTL, ttl, "IP_MULTICAST_TTL");
    return set_int_option(sock, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, ttl, "IPV6_MULTICAST_HOPS");
}

Error UdpImpl::set_multicast_loopback(bool on) {
    if (!is_open()) return Error(Errc::invalid_argument, "UDP socket is not bound");
    if (family == AF_INET) return set_int_option(sock, IPPROTO_IP, IP_MULTICAST_LOOP, on ? 1 : 0, "IP_MULTICAST_LOOP");
    return set_int_option(sock, IPPROTO_IPV6, IPV6_MULTICAST_LOOP, on ? 1 : 0, "IPV6_MULTICAST_LOOP");
}

void UdpImpl::close() {
    if (closed) return;
    closed = true;
    close_native();
}

void UdpImpl::owner_gone() {
    owner_alive = false;
    auto h = std::move(handler);  // an executing handler keeps its own reference
    handler.reset();
    close();
}

UdpImpl::~UdpImpl() {
    if (sock != kInvalidSocket) {
        close_socket(sock);
        Counters::sub(core.ctr.udp_open);
    }
}

}  // namespace detail
}  // namespace mn::net
