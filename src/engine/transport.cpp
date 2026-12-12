#include "engine/transport.hpp"

#include "net/tcp.hpp"
#include "utp/utp.hpp"

namespace mn::engine {

namespace {

class TcpTransport final : public Transport, public std::enable_shared_from_this<TcpTransport> {
public:
    TcpTransport(std::unique_ptr<net::TcpSocket> s, Endpoint remote) : sock_(std::move(s)), remote_(remote) {
        buf_.resize(64 * 1024);
        alive_ = std::make_shared<bool>(true);
    }
    ~TcpTransport() override {
        *alive_ = false;
        if (sock_) sock_->close();
    }

    void start() override {
        started_ = true;
        sock_->set_nodelay(true);
        read_next();
    }

    void set_read_paused(bool paused) override {
        paused_ = paused;
        if (!paused_ && started_) read_next();
    }

    void write(Bytes data) override {
        if (closed_ || data.empty()) return;
        queued_ += data.size();
        out_.push_back(std::move(data));
        if (!writing_) write_next();
    }

    size_t queued_bytes() const override { return queued_; }

    void close() override {
        closed_ = true;
        if (sock_) sock_->close();
    }

    Endpoint remote() const override { return remote_; }
    bool is_utp() const override { return false; }

private:
    void read_next() {
        if (closed_ || paused_ || reading_) return;
        reading_ = true;
        auto alive = alive_;
        sock_->read_some(MutByteSpan(buf_.data(), buf_.size()), [this, alive](Error err, size_t n) {
            if (!*alive) return;
            reading_ = false;
            if (closed_) return;
            if (err) {
                fail(err);
                return;
            }
            if (on_data) on_data(ByteSpan(buf_.data(), n));
            if (!*alive || closed_) return;
            read_next();
        });
    }

    void write_next() {
        if (closed_ || out_.empty()) return;
        writing_ = true;
        // Coalesce small buffers into one write.
        if (out_.size() > 1 && out_.front().size() < 16 * 1024) {
            Bytes merged;
            size_t total = 0;
            while (!out_.empty() && total < 256 * 1024) {
                total += out_.front().size();
                merged.insert(merged.end(), out_.front().begin(), out_.front().end());
                out_.pop_front();
            }
            out_.push_front(std::move(merged));
        }
        current_ = std::move(out_.front());
        out_.pop_front();
        auto alive = alive_;
        sock_->write(ByteSpan(current_), [this, alive](Error err, size_t n) {
            if (!*alive) return;
            writing_ = false;
            queued_ -= std::min(queued_, current_.size());
            current_.clear();
            (void)n;
            if (closed_) return;
            if (err) {
                fail(err);
                return;
            }
            if (!out_.empty()) write_next();
            if (queued_ < 64 * 1024 && on_drained) on_drained();
        });
    }

    void fail(const Error& err) {
        if (closed_) return;
        closed_ = true;
        sock_->close();
        if (on_close) on_close(err);
    }

    std::unique_ptr<net::TcpSocket> sock_;
    Endpoint remote_;
    Bytes buf_;
    std::deque<Bytes> out_;
    Bytes current_;
    size_t queued_ = 0;
    bool reading_ = false, writing_ = false, paused_ = false, closed_ = false, started_ = false;
    std::shared_ptr<bool> alive_;
};

class UtpTransport final : public Transport {
public:
    UtpTransport(std::shared_ptr<utp::Stream> s, Endpoint remote, UtpHooks hooks)
        : s_(std::move(s)), remote_(remote), hooks_(std::move(hooks)), alive_(std::make_shared<bool>(true)) {}
    ~UtpTransport() override {
        *alive_ = false;
        if (s_ && !closed_) {
            s_->set_handlers(nullptr, nullptr, nullptr);
            s_->close();
            flush();
        }
    }

    void start() override {
        auto alive = alive_;
        s_->set_handlers(
            [this, alive](ByteSpan d) {
                if (*alive && !closed_ && on_data) on_data(d);
            },
            [this, alive] {
                if (*alive) pump(true);
            },
            [this, alive](Error e) {
                if (!*alive || closed_) return;
                closed_ = true;
                if (on_close) on_close(e ? e : Error(Errc::eof));
            });
        // An accepted stream may already have data waiting; it arrives through on_data.
    }

    void set_read_paused(bool paused) override {
        if (!closed_) s_->set_read_paused(paused);
    }

    void write(Bytes data) override {
        if (closed_ || data.empty()) return;
        queued_ += data.size();
        out_.push_back(std::move(data));
        pump(false);
    }

    size_t queued_bytes() const override { return queued_; }

    void close() override {
        if (closed_) return;
        closed_ = true;
        s_->set_handlers(nullptr, nullptr, nullptr);
        s_->close();  // graceful: queued data, then FIN
        flush();
    }

    Endpoint remote() const override { return remote_; }
    bool is_utp() const override { return true; }
    int rtt_ms() const override {
        auto rtt = s_->stats().rtt;
        return rtt.count() > 0 ? static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(rtt).count()) : -1;
    }

private:
    // Moves queued bytes into the stream's send buffer. `from_callback`: we're
    // inside a uTP callback, so on_drained may fire right away.
    void pump(bool from_callback) {
        if (closed_) return;
        bool moved = false;
        while (!out_.empty()) {
            Bytes& front = out_.front();
            size_t n = s_->write(ByteSpan(front.data() + offset_, front.size() - offset_));
            if (n == 0) break;
            moved = true;
            offset_ += n;
            queued_ -= n;
            if (offset_ < front.size()) break;  // buffer full: on_writable fires when space frees
            out_.pop_front();
            offset_ = 0;
        }
        if (moved && !from_callback) flush();
        if (queued_ < 64 * 1024) notify_drained(from_callback);
    }

    void notify_drained(bool now) {
        if (!on_drained) return;
        if (now) {
            on_drained();
            return;
        }
        if (drained_pending_ || !hooks_.post) return;
        drained_pending_ = true;
        auto alive = alive_;
        hooks_.post([this, alive] {
            if (!*alive) return;
            drained_pending_ = false;
            if (!closed_ && queued_ < 64 * 1024 && on_drained) on_drained();
        });
    }

    void flush() {
        if (hooks_.request_flush) hooks_.request_flush();
    }

    std::shared_ptr<utp::Stream> s_;
    Endpoint remote_;
    UtpHooks hooks_;
    std::deque<Bytes> out_;
    size_t offset_ = 0;
    size_t queued_ = 0;
    bool closed_ = false;
    bool drained_pending_ = false;
    std::shared_ptr<bool> alive_;
};

}  // namespace

std::unique_ptr<Transport> make_utp_transport(std::shared_ptr<utp::Stream> stream, Endpoint remote, UtpHooks hooks) {
    return std::make_unique<UtpTransport>(std::move(stream), remote, std::move(hooks));
}

std::unique_ptr<Transport> make_tcp_transport(std::unique_ptr<net::TcpSocket> socket, Endpoint remote) {
    return std::make_unique<TcpTransport>(std::move(socket), remote);
}

}  // namespace mn::engine
