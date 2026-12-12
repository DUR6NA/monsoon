// Internal: UDP socket implementation object.
#pragma once

#include <array>
#include <memory>

#include "net/detail/loop_core.hpp"
#include "net/udp.hpp"

#ifdef __linux__
#include <sys/socket.h>
#include <sys/uio.h>
#endif

namespace mn::net::detail {

class UdpImpl final : public IoObject {
public:
    explicit UdpImpl(LoopCore& c) : core(c) {}
    ~UdpImpl() override;

    // common (udp_common.cpp)
    Error bind(const Endpoint& at, const UdpSocket::BindOptions& o);
    void set_handler(UdpSocket::ReceiveHandler h);
    Error send_to(const Endpoint& to, ByteSpan data);
    Error membership(const IpAddress& group, const std::optional<IpAddress>& iface, bool join);
    Error set_multicast_interface(const IpAddress& iface);
    Error set_multicast_ttl(int ttl);
    Error set_multicast_loopback(bool on);
    void close();
    void owner_gone();
    bool is_open() const { return !closed && sock != kInvalidSocket; }

    // platform (udp_win.cpp / udp_linux.cpp)
    Error open_socket(int af);
    Error after_bind();       // start receiving machinery
    void start_receiving();
    void close_native();
    void on_scheduled() override;

    LoopCore& core;
    socket_t sock = kInvalidSocket;
    int family = AF_INET;
    bool closed = false;
    bool owner_alive = true;
    std::shared_ptr<UdpSocket::ReceiveHandler> handler;
    std::unique_ptr<u8[]> mem;  // receive buffers, allocated once at bind

#ifdef _WIN32
    static constexpr int kSlots = 8;
    struct Slot {
        IocpOp op;
        sockaddr_storage from{};
        INT fromlen = 0;
        DWORD flags = 0;
        u8* buf = nullptr;
    };
    std::array<Slot, kSlots> slots;
    u64 retry_timer = 0;
    void post_recv(Slot& s);
    void on_complete(IocpOp& op, DWORD bytes, bool ok) override;
#else
    static constexpr int kBatch = 8;
    std::array<mmsghdr, kBatch> msgs{};
    std::array<iovec, kBatch> iovs{};
    std::array<sockaddr_storage, kBatch> froms{};
    bool registered = false;
    bool readable = false;
    void drain();
    void on_events(u32 events) override;
#endif
};

}  // namespace mn::net::detail
