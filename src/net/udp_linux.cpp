// UDP on epoll with recvmmsg batching.
#ifdef __linux__

#include <sys/epoll.h>

#include "net/detail/udp_impl.hpp"

namespace mn::net::detail {

namespace {
constexpr int kBudget = 256;  // datagrams per wake-up before yielding to other work
}

Error UdpImpl::open_socket(int af) {
    sock = ::socket(af, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_UDP);
    if (sock < 0) {
        sock = kInvalidSocket;
        return socket_error(errno, "creating UDP socket");
    }
    Counters::add(core.ctr.udp_open);
    return {};
}

Error UdpImpl::after_bind() {
    if (!mem) {
        mem = std::make_unique<u8[]>(static_cast<size_t>(kBatch) * UdpSocket::kMaxDatagram);
        for (size_t i = 0; i < static_cast<size_t>(kBatch); ++i) {
            iovs[i].iov_base = mem.get() + i * UdpSocket::kMaxDatagram;
            iovs[i].iov_len = UdpSocket::kMaxDatagram;
        }
    }
    if (Error e = core.add_fd(sock, *this, EPOLLIN | EPOLLET)) return e;
    registered = true;
    readable = true;  // datagrams may already be queued
    return {};
}

void UdpImpl::start_receiving() {
    if (is_open() && handler && readable) core.schedule(*this);
}

void UdpImpl::close_native() {
    if (sock == kInvalidSocket) return;
    if (registered) {
        core.del_fd(sock);
        registered = false;
        core.retire(*this);
    }
    close_socket(sock);
    sock = kInvalidSocket;
    readable = false;
    Counters::sub(core.ctr.udp_open);
}

void UdpImpl::on_scheduled() { drain(); }

void UdpImpl::on_events(u32 ev) {
    if (!is_open()) return;
    if (ev & (EPOLLIN | EPOLLERR)) readable = true;
    drain();
}

void UdpImpl::drain() {
    int budget = kBudget;
    while (readable && is_open() && handler && budget > 0) {
        for (size_t i = 0; i < static_cast<size_t>(kBatch); ++i) {
            auto& h = msgs[i].msg_hdr;
            h.msg_name = &froms[i];
            h.msg_namelen = sizeof(sockaddr_storage);
            h.msg_iov = &iovs[i];
            h.msg_iovlen = 1;
            h.msg_control = nullptr;
            h.msg_controllen = 0;
            h.msg_flags = 0;
            msgs[i].msg_len = 0;
        }
        int n = ::recvmmsg(sock, msgs.data(), static_cast<unsigned>(kBatch), MSG_DONTWAIT, nullptr);
        if (n < 0) {
            int e = errno;
            if (e == EINTR) continue;
            if (e == EAGAIN || e == EWOULDBLOCK) {
                readable = false;
                break;
            }
            // Queued socket errors (e.g. ICMP) are reported once each; keep going.
            Counters::add(core.ctr.udp_recv_errors);
            budget -= kBatch;
            continue;
        }
        auto hold = handler;  // the handler may reset or destroy us
        for (int i = 0; i < n; ++i) {
            auto& m = msgs[static_cast<size_t>(i)];
            if (m.msg_hdr.msg_flags & MSG_TRUNC) {
                Counters::add(core.ctr.udp_truncated);
                continue;
            }
            auto from = from_sockaddr(reinterpret_cast<sockaddr*>(&froms[static_cast<size_t>(i)]), m.msg_hdr.msg_namelen);
            if (!from) continue;
            Counters::add(core.ctr.udp_dgrams_in);
            Counters::add(core.ctr.udp_bytes_in, m.msg_len);
            (*hold)(*from, ByteSpan(static_cast<const u8*>(iovs[static_cast<size_t>(i)].iov_base), m.msg_len));
            if (!is_open()) return;
        }
        budget -= n;
        if (n < kBatch) {
            readable = false;  // queue drained; the next datagram raises a new edge
            break;
        }
    }
    if (readable && is_open() && handler) core.schedule(*this);
}

}  // namespace mn::net::detail

#endif  // __linux__
