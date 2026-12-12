// Byte-stream transports for peer connections: TCP (net::TcpSocket) and uTP
// (utp::Stream). The peer connection sees one interface: push-style reads,
// queued writes, pause/resume for download rate limiting.
#pragma once

#include <deque>
#include <functional>
#include <memory>

#include "base/endpoint.hpp"
#include "base/error.hpp"
#include "base/types.hpp"

namespace mn::net {
class EventLoop;
class TcpSocket;
}  // namespace mn::net
namespace mn::utp {
class Stream;
}

namespace mn::engine {

class Transport {
public:
    virtual ~Transport() = default;

    // Callbacks are invoked on the network thread, never re-entrantly from a call
    // into the transport. on_close fires at most once.
    std::function<void(ByteSpan)> on_data;
    std::function<void(Error)> on_close;
    std::function<void()> on_drained;  // write queue fell below the low-water mark

    virtual void start() = 0;                  // begin reading
    virtual void set_read_paused(bool paused) = 0;
    virtual void write(Bytes data) = 0;
    virtual size_t queued_bytes() const = 0;   // written but not yet handed to the OS/uTP
    virtual void close() = 0;                  // stop everything; on_close is NOT called
    virtual Endpoint remote() const = 0;
    virtual bool is_utp() const = 0;
    virtual int rtt_ms() const { return -1; }
};

// Wraps a connected TCP socket.
std::unique_ptr<Transport> make_tcp_transport(std::unique_ptr<net::TcpSocket> socket, Endpoint remote);

// What a uTP stream needs from its owner: writes made outside uTP callbacks go
// out on the next Context::flush(), and notifications must not re-enter.
struct UtpHooks {
    std::function<void()> request_flush;                  // schedule Context::flush() soon
    std::function<void(std::function<void()>)> post;      // run later on the network thread
};
// Wraps a connected uTP stream.
std::unique_ptr<Transport> make_utp_transport(std::shared_ptr<utp::Stream> stream, Endpoint remote, UtpHooks hooks);

}  // namespace mn::engine
