#include "engine/transport.hpp"

#include "net/tcp.hpp"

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

}  // namespace

std::unique_ptr<Transport> make_tcp_transport(std::unique_ptr<net::TcpSocket> socket, Endpoint remote) {
    return std::make_unique<TcpTransport>(std::move(socket), remote);
}

}  // namespace mn::engine
