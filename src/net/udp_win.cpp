// UDP on IOCP: several WSARecvFrom kept outstanding into buffers owned by
// the socket object (alive until every op completes).
#ifdef _WIN32

#include "net/detail/udp_impl.hpp"

// From mstcpip.h (which needs headers WIN32_LEAN_AND_MEAN leaves out).
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#ifndef SIO_UDP_NETRESET
#define SIO_UDP_NETRESET _WSAIOW(IOC_VENDOR, 15)
#endif

namespace mn::net::detail {

Error UdpImpl::open_socket(int af) {
    sock = ::WSASocketW(af, SOCK_DGRAM, IPPROTO_UDP, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (sock == INVALID_SOCKET) return socket_error(::WSAGetLastError(), "creating UDP socket");
    Counters::add(core.ctr.udp_open);
    if (Error e = core.associate(sock)) {
        close_native();
        return e;
    }
    if (Error e = set_nonblocking(sock, true)) {
        close_native();
        return e;
    }
    // Without this an ICMP "port unreachable" for an earlier send makes the
    // next receive fail with WSAECONNRESET — fatal for a DHT/uTP socket.
    DWORD off = FALSE, bytes = 0;
    ::WSAIoctl(sock, SIO_UDP_CONNRESET, &off, sizeof(off), nullptr, 0, &bytes, nullptr, nullptr);
    ::WSAIoctl(sock, SIO_UDP_NETRESET, &off, sizeof(off), nullptr, 0, &bytes, nullptr, nullptr);
    return {};
}

Error UdpImpl::after_bind() {
    if (!mem) {
        mem = std::make_unique<u8[]>(static_cast<size_t>(kSlots) * UdpSocket::kMaxDatagram);
        for (int i = 0; i < kSlots; ++i) slots[static_cast<size_t>(i)].buf = mem.get() + static_cast<size_t>(i) * UdpSocket::kMaxDatagram;
    }
    return {};
}

void UdpImpl::post_recv(Slot& s) {
    if (!is_open() || s.op.in_flight()) return;
    WSABUF b{static_cast<ULONG>(UdpSocket::kMaxDatagram), reinterpret_cast<CHAR*>(s.buf)};
    s.fromlen = sizeof(s.from);
    s.flags = 0;
    core.op_issued(s.op, *this);
    int r = ::WSARecvFrom(sock, &b, 1, nullptr, &s.flags, reinterpret_cast<sockaddr*>(&s.from), &s.fromlen, s.op.ov(),
                          nullptr);
    if (r == SOCKET_ERROR) {
        int e = ::WSAGetLastError();
        if (e == WSA_IO_PENDING) return;
        core.op_failed(s.op);
        if (e == WSAEMSGSIZE) Counters::add(core.ctr.udp_truncated);
        else Counters::add(core.ctr.udp_recv_errors);
        // Retry shortly instead of spinning on a persistent error.
        if (!retry_timer) {
            std::weak_ptr<IoObject> weak = weak_from_this();
            retry_timer = core.add_timer(std::chrono::milliseconds(20), [weak] {
                if (auto self = std::static_pointer_cast<UdpImpl>(weak.lock())) {
                    self->retry_timer = 0;
                    self->start_receiving();
                }
            });
        }
    }
}

void UdpImpl::start_receiving() {
    if (!is_open() || !handler) return;
    for (auto& s : slots) post_recv(s);
}

void UdpImpl::close_native() {
    if (retry_timer) {
        core.cancel_timer(retry_timer);
        retry_timer = 0;
    }
    if (sock == INVALID_SOCKET) return;
    ::closesocket(sock);  // pending receives complete with "aborted" and are ignored
    sock = INVALID_SOCKET;
    Counters::sub(core.ctr.udp_open);
}

void UdpImpl::on_scheduled() { start_receiving(); }

void UdpImpl::on_complete(IocpOp& op, DWORD bytes, bool ok) {
    if (!is_open()) return;
    Slot* slot = nullptr;
    for (auto& s : slots)
        if (&s.op == &op) slot = &s;
    if (!slot) return;
    int err = ok ? 0 : op_error(sock, op);
    if (!err) {
        if (auto from = from_sockaddr(reinterpret_cast<sockaddr*>(&slot->from), static_cast<size_t>(slot->fromlen))) {
            Counters::add(core.ctr.udp_dgrams_in);
            Counters::add(core.ctr.udp_bytes_in, bytes);
            if (auto h = handler) (*h)(*from, ByteSpan(slot->buf, bytes));
        }
    } else if (err == WSAEMSGSIZE) {
        Counters::add(core.ctr.udp_truncated);
    } else if (err != WSA_OPERATION_ABORTED && err != WSAECONNRESET && err != WSAENETRESET) {
        Counters::add(core.ctr.udp_recv_errors);
    }
    if (!is_open() || !handler) return;
    post_recv(*slot);
}

}  // namespace mn::net::detail

#endif  // _WIN32
