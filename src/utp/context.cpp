// Context (Engine): connection demultiplexing, SYN handling, timers and the
// public Stream/Context wrappers.
#include <algorithm>

#include "base/random.hpp"
#include "utp/conn.hpp"

namespace mn::utp {

const char* send_limit_name(SendLimit l) {
    switch (l) {
        case SendLimit::idle: return "idle";
        case SendLimit::handshake: return "handshake";
        case SendLimit::congestion_window: return "congestion window";
        case SendLimit::peer_window: return "peer receive window";
        case SendLimit::pacing: return "pacing";
        case SendLimit::closed: return "closed";
    }
    return "?";
}

namespace detail {

namespace {
u32 now_us32(TimePoint t) {
    return static_cast<u32>(std::chrono::duration_cast<Micros>(t.time_since_epoch()).count());
}
}  // namespace

Engine::Engine(Context::SendFn send, Config c)
    : cfg(std::make_shared<const Config>(std::move(c))), send_fn(std::move(send)) {}

Engine::~Engine() {
    // Detach every stream so user-held shared_ptrs stay safe and no callback
    // fires after the Context is gone. Clearing handlers may drop the last
    // external reference, so work on a snapshot.
    std::vector<std::shared_ptr<Stream>> all;
    all.reserve(conns_.size());
    for (auto& kv : conns_) all.push_back(kv.second);
    conns_.clear();
    dirty_.clear();
    for (auto& s : all) conn_of(*s).detach();
}

Conn& Engine::conn_of(Stream& s) { return *s.c_; }

u32 Engine::rand32() { return cfg->random ? cfg->random() : random_u32(); }

void Engine::send(const Endpoint& to, ByteSpan pkt) {
    ++counters.packets_out;
    counters.bytes_out += pkt.size();
    if (send_fn) send_fn(to, pkt);
}

void Engine::mark_dirty(Conn& c) {
    if (c.in_dirty) return;
    auto s = c.self.lock();
    if (!s) return;
    c.in_dirty = true;
    dirty_.push_back(std::move(s));
}

void Engine::send_reset(const Endpoint& to, u16 conn_id, u16 ack_nr, TimePoint now) {
    // Token bucket (20/s, burst 20): resets answer unsolicited traffic and must
    // not turn us into a reflector.
    if (rst_last_ != TimePoint{}) {
        const double dt = std::chrono::duration<double>(now - rst_last_).count();
        if (dt > 0) rst_tokens_ = std::min(20.0, rst_tokens_ + dt * 20.0);
    }
    rst_last_ = now;
    if (rst_tokens_ < 1.0) return;
    rst_tokens_ -= 1.0;
    Header h;
    h.type = PacketType::reset;
    h.conn_id = conn_id;
    h.timestamp_us = now_us32(now);
    h.seq_nr = static_cast<u16>(rand32());
    h.ack_nr = ack_nr;
    build_packet(out, h, {}, 0, {});
    ++counters.resets_sent;
    send(to, out);
}

std::shared_ptr<Stream> Engine::make_stream(const Endpoint& remote, bool incoming) {
    auto conn = std::make_unique<Conn>(*this, cfg, remote, incoming);
    Conn* c = conn.get();
    std::shared_ptr<Stream> s(new Stream(std::move(conn)));
    c->self = s;
    return s;
}

Conn* Engine::find(const Endpoint& ep, u16 id) {
    auto it = conns_.find(ConnKey{ep, id});
    return it == conns_.end() ? nullptr : &conn_of(*it->second);
}

void Engine::remove(const std::shared_ptr<Stream>& s) {
    Conn& c = conn_of(*s);
    auto it = conns_.find(ConnKey{c.remote(), c.recv_id()});
    if (it != conns_.end() && it->second == s) {
        conns_.erase(it);
        if (c.is_incoming()) --n_incoming_;
        else --n_outgoing_;
    }
    c.detach();
}

void Engine::finish(const std::shared_ptr<Stream>& s, TimePoint now) {
    Conn& c = conn_of(*s);
    c.dispatch();
    c.send_pending(now, false);
    if (c.removable(now)) remove(s);
}

bool Engine::on_packet(const Endpoint& from, ByteSpan data, TimePoint now) {
    Packet pk;
    if (!parse_packet(data, pk)) return false;
    const Header& h = pk.h;

    auto consume = [&] {
        ++counters.packets_in;
        counters.bytes_in += data.size();
    };

    if (h.type == PacketType::syn) {
        consume();
        const u16 recv_id = static_cast<u16>(h.conn_id + 1);
        auto it = conns_.find(ConnKey{from, recv_id});
        if (it != conns_.end()) {
            std::shared_ptr<Stream> s = it->second;
            Conn& c = conn_of(*s);
            if (c.is_incoming() && c.send_id() == h.conn_id) {
                c.incoming(pk, now);
                finish(s, now);
            } else {
                ++counters.rejected_packets;  // id collision with one of our own connections
            }
            return true;
        }
        if (!accepting || !accept_handler || conns_.size() >= cfg->max_streams) {
            ++counters.syns_refused;
            send_reset(from, h.conn_id, h.seq_nr, now);
            return true;
        }
        std::shared_ptr<Stream> s = make_stream(from, true);
        conns_.emplace(ConnKey{from, recv_id}, s);
        ++n_incoming_;
        Conn& c = conn_of(*s);
        c.start_incoming(pk, now);
        auto handler = accept_handler;  // the handler may replace itself
        handler(s);
        finish(s, now);
        return true;
    }

    if (h.type == PacketType::reset) {
        // Matches our receive id (normal case) or our send id (a peer that
        // echoes the id we used, as libutp does for unknown connections).
        std::shared_ptr<Stream> s;
        if (auto it = conns_.find(ConnKey{from, h.conn_id}); it != conns_.end()) {
            s = it->second;
        } else if (auto it2 = conns_.find(ConnKey{from, static_cast<u16>(h.conn_id - 1)});
                   it2 != conns_.end() && conn_of(*it2->second).send_id() == h.conn_id) {
            s = it2->second;
        } else if (auto it3 = conns_.find(ConnKey{from, static_cast<u16>(h.conn_id + 1)});
                   it3 != conns_.end() && conn_of(*it3->second).send_id() == h.conn_id) {
            s = it3->second;
        }
        if (!s) return false;
        consume();
        ++counters.resets_received;
        conn_of(*s).on_reset_received();
        finish(s, now);
        return true;
    }

    auto it = conns_.find(ConnKey{from, h.conn_id});
    if (it == conns_.end()) {
        if (cfg->reset_unknown && (h.type == PacketType::data || h.type == PacketType::fin)) {
            ++counters.rejected_packets;
            send_reset(from, h.conn_id, h.seq_nr, now);
        }
        return false;
    }
    consume();
    std::shared_ptr<Stream> s = it->second;
    conn_of(*s).incoming(pk, now);
    finish(s, now);
    return true;
}

void Engine::flush(TimePoint now) {
    // send_pending() never runs callbacks, but may re-mark a stream dirty.
    for (int round = 0; round < 2 && !dirty_.empty(); ++round) {
        std::vector<std::shared_ptr<Stream>> list;
        list.swap(dirty_);
        for (auto& s : list) {
            Conn& c = conn_of(*s);
            c.in_dirty = false;
            c.send_pending(now, true);
            if (c.removable(now)) remove(s);
        }
    }
}

void Engine::tick(TimePoint now) {
    std::vector<std::shared_ptr<Stream>> all;
    all.reserve(conns_.size());
    for (auto& kv : conns_) all.push_back(kv.second);
    for (auto& s : all) {
        Conn& c = conn_of(*s);
        if (c.is_closed() && c.removable(now) && !c.in_dirty) {
            remove(s);
            continue;
        }
        c.tick(now);
        c.dispatch();
        c.send_pending(now, true);
        if (c.removable(now)) remove(s);
    }
    flush(now);
}

std::shared_ptr<Stream> Engine::connect(const Endpoint& to, TimePoint now, std::function<void(Error)> cb) {
    if (conns_.size() >= cfg->max_streams) return nullptr;
    u16 id = 0;
    bool found = false;
    for (int i = 0; i < 64 && !found; ++i) {
        id = static_cast<u16>(rand32());
        found = !conns_.count(ConnKey{to, id});
    }
    if (!found) return nullptr;
    const u16 seq = static_cast<u16>(rand32());
    std::shared_ptr<Stream> s = make_stream(to, false);
    conns_.emplace(ConnKey{to, id}, s);
    ++n_outgoing_;
    conn_of(*s).start_outgoing(id, seq, now, std::move(cb));
    return s;
}

ContextStats Engine::stats() const {
    ContextStats st = counters;
    st.streams = conns_.size();
    st.incoming_streams = n_incoming_;
    st.outgoing_streams = n_outgoing_;
    u64 our_sum = 0, their_sum = 0;
    u64 our_n = 0, their_n = 0;
    for (auto& kv : conns_) {
        const Conn& c = *kv.second->c_;
        if (c.sending()) {
            our_sum += c.our_delay_us();
            ++our_n;
        }
        if (c.their_delay_us() > 0) {
            their_sum += c.their_delay_us();
            ++their_n;
        }
    }
    if (our_n) st.avg_queuing_delay = Micros(static_cast<i64>(our_sum / our_n));
    if (their_n) st.avg_their_delay = Micros(static_cast<i64>(their_sum / their_n));
    return st;
}

}  // namespace detail

// ---------------------------------------------------------------------------
// Public wrappers

Stream::Stream(std::unique_ptr<detail::Conn> c) : c_(std::move(c)) {}
Stream::~Stream() = default;

void Stream::set_handlers(std::function<void(ByteSpan)> on_data, std::function<void()> on_writable,
                          std::function<void(Error)> on_close) {
    c_->set_handlers(std::move(on_data), std::move(on_writable), std::move(on_close));
}
size_t Stream::write(ByteSpan data) { return c_->write(data); }
size_t Stream::write_capacity() const { return c_->write_capacity(); }
void Stream::close() { c_->close(); }
void Stream::reset() { c_->reset(); }
void Stream::set_read_paused(bool paused) { c_->set_read_paused(paused); }
bool Stream::read_paused() const { return c_->read_paused(); }
Endpoint Stream::remote() const { return c_->remote(); }
bool Stream::is_connected() const { return c_->is_connected(); }
bool Stream::is_incoming() const { return c_->is_incoming(); }
bool Stream::is_closed() const { return c_->is_closed(); }
StreamStats Stream::stats() const { return c_->stats(); }

Context::Context(SendFn send, Config cfg)
    : e_(std::make_unique<detail::Engine>(std::move(send), std::move(cfg))) {}
Context::~Context() = default;

bool Context::on_packet(const Endpoint& from, ByteSpan data, TimePoint now) {
    return e_->on_packet(from, data, now);
}
void Context::flush(TimePoint now) { e_->flush(now); }
void Context::tick(TimePoint now) { e_->tick(now); }
std::shared_ptr<Stream> Context::connect(const Endpoint& to, TimePoint now,
                                         std::function<void(Error)> on_connected) {
    return e_->connect(to, now, std::move(on_connected));
}
void Context::set_accept_handler(std::function<void(std::shared_ptr<Stream>)> handler) {
    e_->accept_handler = std::move(handler);
}
void Context::set_accepting(bool accepting) { e_->accepting = accepting; }
ContextStats Context::stats() const { return e_->stats(); }
const Config& Context::config() const { return *e_->cfg; }

bool Context::looks_like_utp(ByteSpan data) {
    if (data.size() < kHeaderSize) return false;
    const u8 type = static_cast<u8>(data[0] >> 4);
    return (data[0] & 0x0F) == kVersion && type <= static_cast<u8>(PacketType::syn);
}

}  // namespace mn::utp
