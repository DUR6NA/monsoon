#include "app/notify.hpp"

#include <algorithm>
#include <cmath>
#include <format>

#include "base/encoding.hpp"
#include "base/strings.hpp"
#include "ui/icons.hpp"

#ifdef __linux__
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

#include "base/log.hpp"
#endif

namespace mn::app {

using engine::Activity;

// ---------------------------------------------------------------------------
// Events from snapshots
// ---------------------------------------------------------------------------
namespace {
// Errors that show up this soon after the first snapshot belong to startup
// (a missing drive, a folder that can't be created) and stay quiet.
constexpr auto kStartupGrace = std::chrono::seconds(15);
}  // namespace

std::vector<TorrentEvent> TorrentEventWatcher::update(const engine::SessionSnapshot& snap, TimePoint now) {
    std::vector<TorrentEvent> out;
    if (snap.generation == 0) return out;  // the engine hasn't published yet
    const bool first = !primed_;
    if (first) {
        primed_ = true;
        primed_at_ = now;
    }
    const bool startup = first || now - primed_at_ < kStartupGrace;
    std::map<engine::TorrentId, Seen> next;
    for (const auto& t : snap.torrents) {
        auto it = seen_.find(t.id);
        Seen s = it != seen_.end() ? it->second : Seen{};
        // Only a download we watched happen can finish: torrents that were
        // complete at startup, or are added complete, never notify.
        bool fetching = t.progress < 1.f && (t.activity == Activity::downloading || t.activity == Activity::metadata);
        bool done = t.has_metadata && t.progress >= 1.f &&
                    (t.activity == Activity::seeding || t.activity == Activity::finished ||
                     t.activity == Activity::queued || t.activity == Activity::paused);
        if (fetching) s.downloading = true;
        if (done && s.downloading) {
            s.downloading = false;
            s.notified_error.clear();
            out.push_back({TorrentEvent::Kind::finished, t.id, t.name, t.size, {}});
        }
        bool err = t.activity == Activity::error && !t.error.empty();
        if (err && !s.in_error && t.error != s.notified_error) {
            // The same error coming back after an automatic retry stays quiet.
            s.notified_error = t.error;
            if (!startup) out.push_back({TorrentEvent::Kind::failed, t.id, t.name, t.size, t.error});
        }
        s.in_error = err;
        next[t.id] = std::move(s);
    }
    seen_ = std::move(next);
    return out;
}

namespace {

std::string clip(std::string_view s, size_t max_bytes) {
    if (s.size() <= max_bytes) return std::string(s);
    size_t cut = max_bytes;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;  // keep whole code points
    return std::string(s.substr(0, cut)) + "…";
}

std::string names(const std::vector<const TorrentEvent*>& evs) {
    std::vector<std::string> parts;
    for (size_t i = 0; i < evs.size() && i < 3; ++i) parts.push_back(clip(evs[i]->name, 60));
    std::string s = join(parts, ", ");
    if (evs.size() > 3) s += std::format(" and {} more", evs.size() - 3);
    return s;
}

}  // namespace

std::vector<Notification> describe(const std::vector<TorrentEvent>& events) {
    std::vector<Notification> out;
    std::vector<const TorrentEvent*> finished, failed;
    for (const auto& e : events) (e.kind == TorrentEvent::Kind::finished ? finished : failed).push_back(&e);
    if (finished.size() == 1) {
        const TorrentEvent& e = *finished[0];
        Notification n;
        n.title = "Download finished";
        n.body = e.size > 0 ? std::format("{}\n{}", clip(e.name, 200), format_bytes(e.size)) : clip(e.name, 200);
        n.tag = e.id.hex();
        out.push_back(std::move(n));
    } else if (finished.size() > 1) {
        out.push_back({std::format("{} downloads finished", finished.size()), names(finished), {}, false});
    }
    if (failed.size() == 1) {
        const TorrentEvent& e = *failed[0];
        Notification n;
        n.title = "Download stopped";
        n.body = std::format("{}\n{}", clip(e.name, 120), clip(e.error, 160));
        n.tag = e.id.hex();
        n.problem = true;
        out.push_back(std::move(n));
    } else if (failed.size() > 1) {
        out.push_back({std::format("{} downloads stopped", failed.size()), names(failed), {}, true});
    }
    return out;
}

// ---------------------------------------------------------------------------
// The mark
// ---------------------------------------------------------------------------
namespace {

struct Segment {
    float ax, ay, bx, by;
};

// Flattens icon path data (24x24 grid) into segments, mapped by p * scale + origin.
void flatten(const ui::PathData& path, float scale, float ox, float oy, std::vector<Segment>& out) {
    auto map = [&](ui::Vec2 p) { return ui::Vec2{ox + p.x * scale, oy + p.y * scale}; };
    ui::Vec2 cur, start;
    auto to = [&](ui::Vec2 p) {
        out.push_back({cur.x, cur.y, p.x, p.y});
        cur = p;
    };
    constexpr int kSteps = 16;
    for (const auto& c : path) {
        switch (c.op) {
            case ui::PathCmd::move: cur = start = map(c.p[0]); break;
            case ui::PathCmd::line: to(map(c.p[0])); break;
            case ui::PathCmd::quad: {
                ui::Vec2 a = cur, b = map(c.p[0]), e = map(c.p[1]);
                for (int i = 1; i <= kSteps; ++i) {
                    float t = static_cast<float>(i) / kSteps, u = 1 - t;
                    to(a * (u * u) + b * (2 * u * t) + e * (t * t));
                }
                break;
            }
            case ui::PathCmd::cubic: {
                ui::Vec2 a = cur, b = map(c.p[0]), d = map(c.p[1]), e = map(c.p[2]);
                for (int i = 1; i <= kSteps; ++i) {
                    float t = static_cast<float>(i) / kSteps, u = 1 - t;
                    to(a * (u * u * u) + b * (3 * u * u * t) + d * (3 * u * t * t) + e * (t * t * t));
                }
                break;
            }
            case ui::PathCmd::close: to(start); break;
        }
    }
}

float segment_distance(const Segment& s, float px, float py) {
    float dx = s.bx - s.ax, dy = s.by - s.ay;
    float len2 = dx * dx + dy * dy;
    float t = len2 > 0 ? std::clamp(((px - s.ax) * dx + (py - s.ay) * dy) / len2, 0.f, 1.f) : 0.f;
    float ex = s.ax + t * dx - px, ey = s.ay + t * dy - py;
    return std::sqrt(ex * ex + ey * ey);
}

struct Rgb {
    float r, g, b;
};
constexpr Rgb hex_rgb(unsigned v) {
    return {static_cast<float>((v >> 16) & 0xFF), static_cast<float>((v >> 8) & 0xFF), static_cast<float>(v & 0xFF)};
}

}  // namespace

Rgba render_mark(int size, bool dark) {
    Rgba img;
    if (size <= 0 || size > 1024) return img;
    img.width = img.height = size;
    img.pixels.assign(static_cast<size_t>(size) * static_cast<size_t>(size) * 4, 0);
    // The theme's ink tile and on-ink cloud (ui/theme.cpp).
    const Rgb tile = dark ? hex_rgb(0xEDECE7) : hex_rgb(0x1C1C1A);
    const Rgb cloud = dark ? hex_rgb(0x141413) : hex_rgb(0xFFFFFF);

    const float s = static_cast<float>(size);
    const float margin = std::floor(s / 16.f);
    const float side = s - 2 * margin;
    const float radius = std::max(0.75f, side * 2.f / 26.f);  // radius_sm on the 26 px sidebar tile
    // Small icons get a larger cloud and a relatively heavier stroke so it stays legible.
    const float inset = side * (size <= 20 ? 2.6f : size <= 24 ? 3.4f : 4.6f) / 26.f;
    const float box = side - 2 * inset;
    const float half_stroke = std::max(0.62f, box * (size <= 20 ? 3.0f : size <= 24 ? 3.1f : 2.8f) / 24.f) / 2;
    std::vector<Segment> segs;
    flatten(ui::icon_stroke(ui::Icon::cloud_rain), box / 24.f, margin + inset, margin + inset, segs);

    const float c = s / 2, half = side / 2;
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            float px = static_cast<float>(x) + 0.5f, py = static_cast<float>(y) + 0.5f;
            // Rounded-square signed distance; one pixel of anti-aliasing.
            float qx = std::abs(px - c) - (half - radius), qy = std::abs(py - c) - (half - radius);
            float outside = std::sqrt(std::max(qx, 0.f) * std::max(qx, 0.f) + std::max(qy, 0.f) * std::max(qy, 0.f));
            float d = outside + std::min(std::max(qx, qy), 0.f) - radius;
            float alpha = std::clamp(0.5f - d, 0.f, 1.f);
            if (alpha <= 0) continue;
            float dist = 1e9f;
            for (const auto& sg : segs) dist = std::min(dist, segment_distance(sg, px, py));
            float k = std::clamp(half_stroke + 0.5f - dist, 0.f, 1.f);
            u8* p = &img.pixels[(static_cast<size_t>(y) * static_cast<size_t>(size) + static_cast<size_t>(x)) * 4];
            p[0] = static_cast<u8>(std::lround(tile.r + (cloud.r - tile.r) * k));
            p[1] = static_cast<u8>(std::lround(tile.g + (cloud.g - tile.g) * k));
            p[2] = static_cast<u8>(std::lround(tile.b + (cloud.b - tile.b) * k));
            p[3] = static_cast<u8>(std::lround(alpha * 255.f));
        }
    }
    return img;
}

// ---------------------------------------------------------------------------
// Linux: org.freedesktop.Notifications over a minimal D-Bus client
// ---------------------------------------------------------------------------
#ifdef __linux__
namespace {

// Marshalling (little-endian, see the D-Bus specification, "Message Protocol").
// Alignment is relative to the start of the buffer, which is 8-aligned in the
// message for both the header and the body.
class DOut {
public:
    std::string b;
    void pad(size_t n) {
        while (b.size() % n) b.push_back('\0');
    }
    void y(u8 v) { b.push_back(static_cast<char>(v)); }
    void u(u32 v) {
        pad(4);
        for (int i = 0; i < 4; ++i) b.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
    }
    void i(i32 v) { u(static_cast<u32>(v)); }
    void boolean(bool v) { u(v ? 1u : 0u); }
    void s(std::string_view v) {
        u(static_cast<u32>(v.size()));
        b.append(v);
        b.push_back('\0');
    }
    void g(std::string_view v) {
        y(static_cast<u8>(v.size()));
        b.append(v);
        b.push_back('\0');
    }
    struct Array {
        size_t len_at, start;
    };
    Array begin_array(size_t elem_align) {
        u(0);
        size_t at = b.size() - 4;
        pad(elem_align);  // present even when the array is empty
        return {at, b.size()};
    }
    void end_array(Array a) {
        u32 n = static_cast<u32>(b.size() - a.start);
        for (int i = 0; i < 4; ++i) b[a.len_at + static_cast<size_t>(i)] = static_cast<char>((n >> (8 * i)) & 0xFF);
    }
};

// Unmarshalling with bounds checks everywhere; the bus is local but still input.
class DIn {
public:
    DIn(std::string_view d, bool big_endian, size_t pos = 0) : d_(d), p_(pos), be_(big_endian) {}
    bool ok() const { return ok_; }
    size_t pos() const { return p_; }
    bool align(size_t n) {
        size_t np = (p_ + n - 1) / n * n;
        if (np > d_.size()) return ok_ = false;
        p_ = np;
        return true;
    }
    u8 y() {
        if (!ok_ || p_ >= d_.size()) return fail<u8>();
        return static_cast<u8>(d_[p_++]);
    }
    u32 u() {
        if (!align(4) || d_.size() - p_ < 4) return fail<u32>();
        u32 v = 0;
        for (int i = 0; i < 4; ++i) {
            u32 byte = static_cast<u8>(d_[p_ + static_cast<size_t>(i)]);
            v |= be_ ? byte << (8 * (3 - i)) : byte << (8 * i);
        }
        p_ += 4;
        return v;
    }
    std::string_view s() {
        u32 n = u();
        if (!ok_ || d_.size() - p_ < static_cast<size_t>(n) + 1) return fail<std::string_view>();
        auto v = d_.substr(p_, n);
        p_ += static_cast<size_t>(n) + 1;
        return v;
    }
    std::string_view g() {
        u8 n = y();
        if (!ok_ || d_.size() - p_ < static_cast<size_t>(n) + 1) return fail<std::string_view>();
        auto v = d_.substr(p_, n);
        p_ += static_cast<size_t>(n) + 1;
        return v;
    }
    // Skips one complete value of the type starting at sig[si].
    bool skip(std::string_view sig, size_t& si, int depth = 0) {
        if (!ok_ || depth > 32 || si >= sig.size()) return ok_ = false;
        char c = sig[si++];
        switch (c) {
            case 'y': y(); break;
            case 'n': case 'q': advance(2, 2); break;
            case 'b': case 'i': case 'u': case 'h': advance(4, 4); break;
            case 'x': case 't': case 'd': advance(8, 8); break;
            case 's': case 'o': s(); break;
            case 'g': g(); break;
            case 'v': {
                std::string_view vs = g();
                size_t vi = 0;
                if (ok_ && (!skip(vs, vi, depth + 1) || vi != vs.size())) ok_ = false;
                break;
            }
            case 'a': {
                u32 len = u();
                if (!ok_ || si >= sig.size()) return ok_ = false;
                if (!align(alignment(sig[si])) || d_.size() - p_ < len) return ok_ = false;
                p_ += len;
                si = type_end(sig, si, depth + 1);
                if (si == std::string_view::npos) ok_ = false;
                break;
            }
            case '(':
            case '{': {
                char close = c == '(' ? ')' : '}';
                if (!align(8)) return false;
                while (ok_ && si < sig.size() && sig[si] != close) skip(sig, si, depth + 1);
                if (si >= sig.size()) return ok_ = false;
                ++si;
                break;
            }
            default: ok_ = false;
        }
        return ok_;
    }

private:
    template <class T>
    T fail() {
        ok_ = false;
        return T{};
    }
    void advance(size_t al, size_t n) {
        if (!align(al) || d_.size() - p_ < n) {
            ok_ = false;
            return;
        }
        p_ += n;
    }
    static size_t alignment(char c) {
        switch (c) {
            case 'n': case 'q': return 2;
            case 'b': case 'i': case 'u': case 'h': case 's': case 'o': case 'a': return 4;
            case 'x': case 't': case 'd': case '(': case '{': return 8;
            default: return 1;
        }
    }
    // Index just past the single complete type that starts at sig[si].
    static size_t type_end(std::string_view sig, size_t si, int depth) {
        if (depth > 32 || si >= sig.size()) return std::string_view::npos;
        char c = sig[si];
        if (c == 'a') return type_end(sig, si + 1, depth + 1);
        if (c == '(' || c == '{') {
            char close = c == '(' ? ')' : '}';
            size_t i = si + 1;
            while (i < sig.size() && sig[i] != close) {
                i = type_end(sig, i, depth + 1);
                if (i == std::string_view::npos) return i;
            }
            return i < sig.size() ? i + 1 : std::string_view::npos;
        }
        return si + 1;
    }

    std::string_view d_;
    size_t p_ = 0;
    bool be_ = false;
    bool ok_ = true;
};

struct Message {
    u8 type = 0;  // 1 call, 2 return, 3 error, 4 signal
    u32 serial = 0;
    u32 reply_serial = 0;
    std::string path, iface, member, sig;
    bool big_endian = false;
    std::string body;
};

constexpr u8 kMethodCall = 1, kMethodReturn = 2, kError = 3, kSignal = 4;
constexpr size_t kMaxMessage = 1u << 20;
constexpr int kCallTimeoutMs = 3000;

std::string hex_uid() {
    std::string dec = std::to_string(getuid()), out;
    for (char c : dec) out += std::format("{:02x}", static_cast<unsigned>(static_cast<unsigned char>(c)));
    return out;
}

// Body markup (when the server supports it) treats < and & as tags/entities.
std::string escape_markup(std::string_view s) {
    std::string out;
    for (char c : s) {
        if (c == '&') out += "&amp;";
        else if (c == '<') out += "&lt;";
        else if (c == '>') out += "&gt;";
        else out += c;
    }
    return out;
}

std::string bus_text(std::string_view s) {
    std::string t = utf8_sanitize(s);  // invalid UTF-8 makes the bus drop the connection
    std::erase(t, '\0');
    return t;
}

class DBusNotifier final : public DesktopNotifier {
public:
    DBusNotifier(ClickFn on_click, Rgba icon) : on_click_(std::move(on_click)), icon_(std::move(icon)) {
        if (pipe2(wake_, O_CLOEXEC | O_NONBLOCK) != 0) wake_[0] = wake_[1] = -1;
        thread_ = std::thread([this] { run(); });
    }
    ~DBusNotifier() override {
        {
            std::lock_guard lk(mu_);
            stop_ = true;
        }
        wake();
        if (thread_.joinable()) thread_.join();
        disconnect();
        if (wake_[0] >= 0) close(wake_[0]);
        if (wake_[1] >= 0) close(wake_[1]);
    }

    void notify(const Notification& n) override {
        {
            std::lock_guard lk(mu_);
            if (jobs_.size() >= 16) return;  // the bus is stuck: drop rather than pile up
            jobs_.push_back(Job{n, {}});
        }
        wake();
    }
    void check_tray_host(std::function<void(bool)> done) override {
        {
            std::lock_guard lk(mu_);
            jobs_.push_back(Job{{}, std::move(done)});
        }
        wake();
    }

private:
    struct Job {
        Notification n;
        std::function<void(bool)> tray_check;  // set: a tray-host query instead of a notification
    };

    void wake() {
        if (wake_[1] >= 0) {
            char c = 1;
            (void)!write(wake_[1], &c, 1);
        }
    }

    void run() {
        while (true) {
            std::deque<Job> jobs;
            {
                std::lock_guard lk(mu_);
                if (stop_) return;
                jobs.swap(jobs_);
            }
            if (!jobs.empty() && fd_ < 0 && std::chrono::steady_clock::now() >= retry_at_) {
                if (!connect_bus()) {
                    disconnect();
                    retry_at_ = std::chrono::steady_clock::now() + std::chrono::seconds(30);
                }
            }
            for (auto& j : jobs) {
                if (j.tray_check) j.tray_check(fd_ >= 0 && tray_host_present());
                else if (fd_ >= 0) send_notification(j.n);
            }
            drain();
            pollfd fds[2] = {{wake_[0], POLLIN, 0}, {fd_, POLLIN, 0}};
            int n = poll(fds, fd_ >= 0 ? 2 : 1, wake_[0] >= 0 ? -1 : 500);  // no wake pipe: check for work twice a second
            if (n < 0 && errno != EINTR) return;
            if (fds[0].revents & POLLIN) {
                char buf[64];
                while (read(wake_[0], buf, sizeof(buf)) > 0) {
                }
            }
            if (fd_ >= 0 && (fds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
                if (!fill_some(std::chrono::steady_clock::now())) disconnect();  // readable but empty: closed
            }
        }
    }

    // Handles every complete message already received (signals: clicks).
    void drain() {
        while (fd_ >= 0 && buffered_complete()) {
            Message m;
            if (!read_message(m, 0)) {
                disconnect();
                return;
            }
            handle_signal(m);
        }
        if (fd_ >= 0 && message_size() == std::string::npos) disconnect();
    }

    // --- connection -------------------------------------------------------
    bool connect_bus() {
        std::string addr;
        if (const char* a = std::getenv("DBUS_SESSION_BUS_ADDRESS")) addr = a;
        if (addr.empty())
            if (const char* rt = std::getenv("XDG_RUNTIME_DIR")) addr = std::string("unix:path=") + rt + "/bus";
        for (auto entry : split(addr, ';')) {
            if (!starts_with(entry, "unix:")) continue;
            std::string path;
            bool abstract = false;
            for (auto kv : split(entry.substr(5), ',')) {
                auto eq = kv.find('=');
                if (eq == std::string_view::npos) continue;
                auto k = kv.substr(0, eq);
                if (k == "path" || k == "abstract") {
                    path = url_decode(kv.substr(eq + 1));
                    abstract = k == "abstract";
                }
            }
            sockaddr_un sa{};
            if (path.empty() || path.size() + 1 > sizeof(sa.sun_path)) continue;
            int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            if (fd < 0) continue;
            sa.sun_family = AF_UNIX;
            size_t off = abstract ? 1 : 0;
            std::memcpy(sa.sun_path + off, path.data(), path.size());
            auto len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + off + path.size() + (abstract ? 0 : 1));
            if (::connect(fd, reinterpret_cast<sockaddr*>(&sa), len) != 0) {
                close(fd);
                continue;
            }
            fd_ = fd;
            if (authenticate() && hello()) return true;
            disconnect();
        }
        return false;
    }

    bool authenticate() {
        std::string hello = std::string(1, '\0') + "AUTH EXTERNAL " + hex_uid() + "\r\n";
        if (!send_all(hello)) return false;
        std::string line;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kCallTimeoutMs);
        while (line.find("\r\n") == std::string::npos) {
            if (line.size() > 4096 || !fill_some(deadline)) return false;
            line += in_;
            in_.clear();
        }
        size_t end = line.find("\r\n");
        in_ = line.substr(end + 2);  // nothing should follow before BEGIN, but keep it
        if (!starts_with(line, "OK ")) return false;
        return send_all("BEGIN\r\n");
    }

    bool hello() {
        Message r;
        if (!call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "Hello", {}, {}, r)) return false;
        // Clicks come back as signals.
        DOut m;
        m.s("type='signal',interface='org.freedesktop.Notifications',path='/org/freedesktop/Notifications'");
        call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "AddMatch", "s", m.b, r);
        if (call("org.freedesktop.Notifications", "/org/freedesktop/Notifications", "org.freedesktop.Notifications",
                 "GetCapabilities", {}, {}, r) &&
            r.sig == "as") {
            DIn in(r.body, r.big_endian);
            u32 len = in.u();
            size_t end = in.pos() + len;
            while (in.ok() && in.pos() < end) {
                auto cap = in.s();
                if (cap == "body-markup") markup_ = true;
            }
        }
        return true;
    }

    void disconnect() {
        if (fd_ >= 0) close(fd_);
        fd_ = -1;
        in_.clear();
        ids_.clear();
    }

    bool send_all(std::string_view data) {
        while (!data.empty()) {
            ssize_t n = send(fd_, data.data(), data.size(), MSG_NOSIGNAL);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) {
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                    pollfd p{fd_, POLLOUT, 0};
                    if (poll(&p, 1, kCallTimeoutMs) > 0) continue;
                }
                return false;
            }
            data.remove_prefix(static_cast<size_t>(n));
        }
        return true;
    }

    // Reads whatever is available into in_, waiting until `deadline`.
    bool fill_some(std::chrono::steady_clock::time_point deadline) {
        auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        pollfd p{fd_, POLLIN, 0};
        int r = poll(&p, 1, static_cast<int>(std::max<long long>(0, left)));
        if (r <= 0) return false;
        char buf[8192];
        ssize_t n = recv(fd_, buf, sizeof(buf), 0);
        if (n <= 0) return false;
        in_.append(buf, static_cast<size_t>(n));
        return true;
    }

    // Size of the first message in in_, 0 if the fixed header isn't there yet, npos if invalid.
    size_t message_size() const {
        if (in_.size() < 16) return 0;
        bool be = in_[0] == 'B';
        if (!be && in_[0] != 'l') return std::string::npos;
        DIn h(std::string_view(in_).substr(0, 16), be, 4);
        u32 body = h.u();
        h.u();
        u32 fields = h.u();
        if (fields > kMaxMessage || body > kMaxMessage) return std::string::npos;
        size_t header = (16 + static_cast<size_t>(fields) + 7) / 8 * 8;
        return header + body;
    }
    bool buffered_complete() const {
        size_t n = message_size();
        return n != 0 && n != std::string::npos && in_.size() >= n;
    }

    bool read_message(Message& m, int timeout_ms) {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        size_t n;
        while ((n = message_size()) == 0 || (n != std::string::npos && in_.size() < n))
            if (!fill_some(deadline)) return false;
        if (n == std::string::npos) return false;
        std::string_view raw(in_.data(), n);
        m = Message{};
        m.big_endian = raw[0] == 'B';
        m.type = static_cast<u8>(raw[1]);
        DIn h(raw, m.big_endian, 4);
        u32 body_len = h.u();
        m.serial = h.u();
        u32 fields_len = h.u();
        size_t fields_end = 16 + fields_len;
        while (h.ok() && h.pos() < fields_end) {
            if (!h.align(8)) break;
            u8 code = h.y();
            std::string_view vs = h.g();
            if (!h.ok()) break;
            if ((code == 1 || code == 2 || code == 3) && (vs == "o" || vs == "s")) {
                std::string v(h.s());
                if (code == 1) m.path = std::move(v);
                else if (code == 2) m.iface = std::move(v);
                else m.member = std::move(v);
            } else if (code == 5 && vs == "u") {
                m.reply_serial = h.u();
            } else if (code == 8 && vs == "g") {
                m.sig = std::string(h.g());
            } else {
                size_t si = 0;
                h.skip(vs, si);
            }
        }
        bool ok = h.ok();
        if (ok) m.body.assign(raw.substr(n - body_len));
        in_.erase(0, n);
        return ok;
    }

    // Sends a method call and waits for its reply, handling signals meanwhile.
    bool call(std::string_view dest, std::string_view path, std::string_view iface, std::string_view member,
              std::string_view sig, const std::string& body, Message& reply) {
        if (fd_ < 0) return false;
        u32 serial = ++serial_;
        DOut h;
        h.y('l');
        h.y(kMethodCall);
        h.y(0);
        h.y(1);
        h.u(static_cast<u32>(body.size()));
        h.u(serial);
        auto arr = h.begin_array(8);
        auto field = [&](u8 code, std::string_view type, std::string_view v) {
            h.pad(8);
            h.y(code);
            h.g(type);
            if (type == "g") h.g(v);
            else h.s(v);
        };
        field(1, "o", path);
        field(2, "s", iface);
        field(3, "s", member);
        field(6, "s", dest);
        if (!sig.empty()) field(8, "g", sig);
        h.end_array(arr);
        h.pad(8);
        if (!send_all(h.b) || !send_all(body)) {
            disconnect();
            return false;
        }
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kCallTimeoutMs);
        while (true) {
            auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
            if (left <= 0) return false;
            if (!read_message(reply, static_cast<int>(left))) {
                if (message_size() == std::string::npos) disconnect();
                return false;
            }
            if ((reply.type == kMethodReturn || reply.type == kError) && reply.reply_serial == serial)
                return reply.type == kMethodReturn;
            handle_signal(reply);
        }
    }

    void handle_signal(const Message& m) {
        if (m.type != kSignal || m.iface != "org.freedesktop.Notifications") return;
        DIn in(m.body, m.big_endian);
        if (m.member == "ActionInvoked" && m.sig == "us") {
            u32 id = in.u();
            std::string key(in.s());
            if (!in.ok()) return;
            for (auto& [nid, tag] : ids_)
                if (nid == id && on_click_) on_click_(tag);
        } else if (m.member == "NotificationClosed" && m.sig == "uu") {
            u32 id = in.u();
            if (in.ok()) std::erase_if(ids_, [id](const auto& e) { return e.first == id; });
        }
    }

    bool tray_host_present() {
        Message r;
        DOut a;
        a.s("org.kde.StatusNotifierWatcher");
        if (!call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "NameHasOwner", "s", a.b, r) || r.sig != "b")
            return false;
        DIn in(r.body, r.big_endian);
        if (!in.u() || !in.ok()) return false;
        DOut g;
        g.s("org.kde.StatusNotifierWatcher");
        g.s("IsStatusNotifierHostRegistered");
        if (!call("org.kde.StatusNotifierWatcher", "/StatusNotifierWatcher", "org.freedesktop.DBus.Properties", "Get", "ss", g.b, r) ||
            r.sig != "v")
            return true;  // a watcher without the property: assume it has a host
        DIn v(r.body, r.big_endian);
        if (v.g() != "b") return true;
        u32 on = v.u();
        return !v.ok() || on != 0;
    }

    void send_notification(const Notification& n) {
        DOut b;
        b.s("Monsoon");                                 // app_name
        b.u(0);                                         // replaces_id
        b.s("");                                        // app_icon (the image travels as a hint)
        b.s(bus_text(n.title));                         // summary
        std::string body = bus_text(n.body);
        b.s(markup_ ? escape_markup(body) : body);      // body
        auto actions = b.begin_array(4);                // actions: clicking the notification opens Monsoon
        b.s("default");
        b.s("Open");
        b.end_array(actions);
        auto hints = b.begin_array(8);
        auto hint_begin = [&](std::string_view key, std::string_view type) {
            b.pad(8);
            b.s(key);
            b.g(type);
        };
        hint_begin("urgency", "y");
        b.y(1);
        hint_begin("category", "s");
        b.s(n.problem ? "transfer.error" : "transfer.complete");
        if (icon_.width > 0 && icon_.pixels.size() == static_cast<size_t>(icon_.width * icon_.height * 4)) {
            hint_begin("image-data", "(iiibiiay)");
            b.pad(8);
            b.i(icon_.width);
            b.i(icon_.height);
            b.i(icon_.width * 4);
            b.boolean(true);
            b.i(8);
            b.i(4);
            auto px = b.begin_array(1);
            b.b.append(reinterpret_cast<const char*>(icon_.pixels.data()), icon_.pixels.size());
            b.end_array(px);
        }
        b.end_array(hints);
        b.i(-1);  // expire_timeout: server default
        Message r;
        if (!call("org.freedesktop.Notifications", "/org/freedesktop/Notifications", "org.freedesktop.Notifications", "Notify",
                  "susssasa{sv}i", b.b, r) ||
            r.sig != "u")
            return;
        DIn in(r.body, r.big_endian);
        u32 id = in.u();
        if (!in.ok() || n.tag.empty()) return;
        ids_.emplace_back(id, n.tag);
        if (ids_.size() > 32) ids_.erase(ids_.begin());
    }

    ClickFn on_click_;
    Rgba icon_;
    std::thread thread_;
    std::mutex mu_;
    std::deque<Job> jobs_;
    bool stop_ = false;
    int wake_[2] = {-1, -1};

    // Worker thread only.
    int fd_ = -1;
    u32 serial_ = 0;
    std::string in_;
    bool markup_ = false;
    std::vector<std::pair<u32, std::string>> ids_;  // notification id -> tag
    std::chrono::steady_clock::time_point retry_at_{};
};

}  // namespace

std::unique_ptr<DesktopNotifier> DesktopNotifier::create(ClickFn on_click, Rgba icon) {
    return std::make_unique<DBusNotifier>(std::move(on_click), std::move(icon));
}

#else

std::unique_ptr<DesktopNotifier> DesktopNotifier::create(ClickFn, Rgba) { return nullptr; }

#endif

}  // namespace mn::app
