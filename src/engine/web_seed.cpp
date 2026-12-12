#include "engine/web_seed.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <format>

#include "base/bencode.hpp"
#include "base/encoding.hpp"
#include "base/log.hpp"
#include "base/random.hpp"
#include "base/strings.hpp"
#include "base/url.hpp"
#include "engine/metainfo.hpp"
#include "engine/session.hpp"
#include "engine/torrent.hpp"
#include "net/http.hpp"
#include "storage/file_layout.hpp"

namespace mn::engine {

namespace {

constexpr size_t kMaxWebSeedsPerTorrent = 10;
constexpr size_t kMaxRuns = 2;                      // requests in flight per web seed
constexpr u64 kMinRunBytes = 1u << 20;              // first request / slow servers
constexpr u64 kMaxRunBytes = 4u << 20;              // "a few MB" per request
constexpr auto kStallTimeout = std::chrono::seconds(30);  // no body bytes for this long
constexpr auto kHeadTimeout = std::chrono::seconds(150);  // queued + connect + redirects + head
constexpr auto kFileBlock = std::chrono::hours(6);        // after a 404/410/416 for a file
constexpr auto kBadPieceRetry = std::chrono::hours(1);    // a piece it sent corrupt
constexpr auto kMaxBackoff = std::chrono::minutes(30);
constexpr auto kMaxHashBackoff = std::chrono::hours(2);
constexpr int kMaxTreeDepth = 64;

using Headers = std::vector<std::pair<std::string, std::string>>;

std::string_view header(const Headers& h, std::string_view name) {
    for (const auto& [k, v] : h)
        if (iequals(k, name)) return v;
    return {};
}

std::string escape_component(std::string_view c) {
    if (c == "..") return "%2E%2E";  // never a dot segment the server would resolve
    return url_encode(c);
}

bool usable_component(const std::string& c) { return !c.empty() && c != "."; }

// The v2 file tree's leaves in the order TorrentInfo lays them out (in-order
// DFS over byte-sorted keys, like the metainfo parser).
bool walk_tree(const BValue& node, std::vector<std::string>& stack, std::vector<std::vector<std::string>>& out,
               size_t max_leaves, int depth) {
    if (depth > kMaxTreeDepth || !node.is_dict()) return false;
    for (const auto& [key, child] : node.as_dict()) {
        if (key.empty()) continue;
        if (!child.is_dict()) return false;
        stack.push_back(key);
        if (child.get_dict("")) {
            if (out.size() >= max_leaves) return false;
            std::vector<std::string> comps;
            for (const auto& c : stack)
                if (usable_component(c)) comps.push_back(c);
            out.push_back(std::move(comps));
        } else if (!walk_tree(child, stack, out, max_leaves, depth + 1)) {
            return false;
        }
        stack.pop_back();
    }
    return true;
}

std::string describe(const Error& e) {
    if (e.code == Errc::http_error && !e.detail.empty()) return e.detail;  // "HTTP 503 Service Unavailable"
    if (e.code == Errc::timed_out) return "timed out";
    if (e.code == Errc::too_large) return "sent more data than requested";
    return e.message();
}

std::string last_component(std::string_view path) {
    auto slash = path.rfind('/');
    return std::string(slash == std::string_view::npos ? path : path.substr(slash + 1));
}

}  // namespace

// ---------------------------------------------------------------------------
// Pure helpers
// ---------------------------------------------------------------------------
WebSeedNames web_seed_names(const TorrentInfo& info) {
    WebSeedNames n;
    const auto& files = info.files();
    n.paths.assign(files.size(), {});
    n.name = info.name();
    BValue d;
    const bool ok = !info.info_bytes().empty() && bdecode(as_bytes(info.info_bytes()), d) && d.is_dict();
    if (ok) {
        const std::string* s = d.get_string("name.utf-8");
        if (!s || s->empty()) s = d.get_string("name");
        if (s && !s->empty()) n.name = *s;
    }
    if (ok) {
        if (const BValue::List* list = d.get_list("files")) {
            // v1 / hybrid: one list entry per TorrentInfo file (pad files included), in order.
            n.multi_file = true;
            if (list->size() == files.size()) {
                std::vector<std::vector<std::string>> paths(files.size());
                bool good = true;
                for (size_t i = 0; i < list->size() && good; ++i) {
                    const BValue& e = (*list)[i];
                    const BValue::List* parts = e.is_dict() ? e.get_list("path.utf-8") : nullptr;
                    if (!parts && e.is_dict()) parts = e.get_list("path");
                    if (!parts) {
                        good = false;
                        break;
                    }
                    if (files[i].pad) continue;
                    for (const BValue& c : *parts) {
                        if (!c.is_string()) {
                            good = false;
                            break;
                        }
                        if (usable_component(c.as_string())) paths[i].push_back(c.as_string());
                    }
                }
                if (good) {
                    n.paths = std::move(paths);
                    return n;
                }
            }
        } else if (const BValue* tree = d.get_dict("file tree")) {
            // v2-only: the tree's leaves map onto the non-pad files (the parser
            // inserts the pad files).
            size_t real = 0;
            for (const auto& f : files) real += f.pad ? 0 : 1;
            std::vector<std::vector<std::string>> leaves;
            std::vector<std::string> stack;
            if (walk_tree(*tree, stack, leaves, real + 1, 0) && leaves.size() == real && real > 0) {
                n.multi_file = leaves.size() > 1 || leaves[0].size() > 1;
                if (n.multi_file) {
                    size_t k = 0;
                    for (size_t i = 0; i < files.size(); ++i)
                        if (!files[i].pad) n.paths[i] = std::move(leaves[k++]);
                }
                return n;
            }
        } else {
            n.multi_file = false;  // v1 single-file
            return n;
        }
    }
    // Fallback: the sanitized paths ("<name>/<dir>/<file>" for multi-file).
    n.multi_file = files.size() > 1 || (files.size() == 1 && files[0].path.find('/') != std::string::npos);
    if (n.multi_file) {
        for (size_t i = 0; i < files.size(); ++i) {
            if (files[i].pad) continue;
            auto parts = split(files[i].path, '/');
            for (size_t k = 1; k < parts.size(); ++k) n.paths[i].emplace_back(parts[k]);
        }
    }
    return n;
}

std::string web_seed_file_url(std::string_view base, const WebSeedNames& names, size_t file) {
    const size_t cut = base.find_first_of("?#");
    std::string url(base.substr(0, cut));
    std::string query;
    if (cut != std::string_view::npos && base[cut] == '?') {
        std::string_view q = base.substr(cut);
        query = std::string(q.substr(0, q.find('#')));
    }
    if (!names.multi_file) {
        if (!url.empty() && url.back() == '/') url += escape_component(names.name);
    } else {
        if (url.empty() || url.back() != '/') url += '/';
        url += escape_component(names.name);
        if (file < names.paths.size())
            for (const auto& c : names.paths[file]) {
                url += '/';
                url += escape_component(c);
            }
    }
    return url + query;
}

std::vector<WebSeedSegment> web_seed_segments(const storage::FileLayout& layout, u64 offset, u64 length) {
    std::vector<WebSeedSegment> out;
    if (length == 0 || offset >= layout.total_size()) return out;
    length = std::min(length, layout.total_size() - offset);
    const u64 end = offset + length;
    u64 pos = offset;
    for (size_t i = layout.file_index_at(pos); pos < end && i < layout.num_files(); ++i) {
        const storage::FileEntry& f = layout.file(i);
        if (f.size == 0 || f.offset + f.size <= pos || f.offset > pos) continue;
        const u64 in_file = pos - f.offset;
        const u64 take = std::min(f.size - in_file, end - pos);
        out.push_back(WebSeedSegment{static_cast<u32>(i), in_file, take, pos - offset, f.pad});
        pos += take;
    }
    return out;
}

std::string web_seed_range(u64 offset, u64 length) {
    return std::format("bytes={}-{}", offset, offset + (length ? length - 1 : 0));
}

std::string check_web_seed_response(int status, const Headers& headers, u64 offset, u64 length, u64 file_size) {
    if (icontains(header(headers, "Content-Type"), "multipart/")) return "the server sent a multipart response";
    if (status == 200 && !(offset == 0 && length == file_size)) return "the server doesn't support range requests";
    std::string_view cl = trim(header(headers, "Content-Length"));
    if (!cl.empty()) {
        auto v = parse_uint(trim(cl.substr(0, cl.find(','))));
        if (!v) return "the server sent an invalid Content-Length";
        if (*v != length) return std::format("the server sent {} bytes instead of {}", *v, length);
    }
    if (status == 206) {
        std::string_view cr = trim(header(headers, "Content-Range"));
        if (!istarts_with(cr, "bytes ")) return "the server sent a partial response without a valid Content-Range";
        cr = trim(cr.substr(6));
        const size_t dash = cr.find('-'), slash = cr.find('/');
        if (dash == std::string_view::npos || slash == std::string_view::npos || slash < dash)
            return "the server sent an invalid Content-Range";
        auto first = parse_uint(trim(cr.substr(0, dash)));
        auto last = parse_uint(trim(cr.substr(dash + 1, slash - dash - 1)));
        std::string_view total = trim(cr.substr(slash + 1));
        if (!first || !last) return "the server sent an invalid Content-Range";
        if (*first != offset || *last != offset + length - 1)
            return std::format("the server sent bytes {}-{} instead of {}-{}", *first, *last, offset, offset + length - 1);
        if (total != "*") {
            auto t = parse_uint(total);
            if (!t) return "the server sent an invalid Content-Range";
            if (*t != file_size) return std::format("the file on the server is {} bytes, expected {}", *t, file_size);
        }
        return {};
    }
    if (status == 200) {
        if (offset == 0 && length == file_size) return {};
        return "the server doesn't support range requests";
    }
    return std::format("unexpected HTTP status {}", status);
}

std::optional<Seconds> parse_retry_after(std::string_view value) {
    value = trim(value);
    if (value.empty() || value.size() > 12) return std::nullopt;
    auto n = parse_uint(value);
    if (!n) return std::nullopt;
    return Seconds(static_cast<Seconds::rep>(std::min<u64>(*n, 86400)));
}

void dedupe_web_seeds(std::vector<std::string>& urls) {
    std::vector<std::string> out;
    out.reserve(urls.size());
    for (auto& u : urls)
        if (!u.empty() && std::find(out.begin(), out.end(), u) == out.end()) out.push_back(std::move(u));
    urls = std::move(out);
}

// ---------------------------------------------------------------------------
// WebSeed
// ---------------------------------------------------------------------------
struct WebSeed::Run {
    u64 id = 0;
    u64 offset = 0;  // in the torrent's byte stream
    u64 length = 0;
    std::vector<wire::BlockRef> blocks;  // contiguous, ascending
    size_t delivered = 0;                // blocks handed to the torrent
    Bytes buf;                           // zero-filled: pad segments stay zero
    std::vector<WebSeedSegment> segs;
    size_t seg = 0;                      // current segment
    u64 seg_received = 0;
    u64 http_id = 0;
    u64 token = 0;                       // identifies the current request's callbacks
    bool head_ok = false;
    std::string error;                   // why we aborted the current request
    TimePoint last_data{};
};

WebSeed::WebSeed(Session& s, Torrent& t, std::string url)
    : session_(s), torrent_(t), url_(std::move(url)), key_(s.next_peer_key()), alive_(std::make_shared<bool>(true)) {
    if (auto u = Url::parse(url_)) {
        host_ = u->host;
        https_ = u->scheme == "https";
    }
    if (host_.empty()) host_ = url_;
    layout_ = t.layout();
    if (t.info()) names_ = web_seed_names(*t.info());
    set_seed_counted(true);
    MN_DEBUG("webseed", "{}: web seed {}", t.name(), host_);
}

WebSeed::~WebSeed() {
    *alive_ = false;
    if (net::HttpClient* http = session_.web_seed_http())
        for (auto& r : runs_)
            if (r->http_id) http->cancel(r->http_id);
    runs_.clear();
    if (waiting_quota_) session_.limiter_down().cancel(key_ * 2);
    if (torrent_.has_metadata()) {
        torrent_.picker().abort_peer(key_);
        if (seed_counted_) torrent_.picker().remove_seed();
    }
    seed_counted_ = false;
}

void WebSeed::set_seed_counted(bool on) {
    if (on == seed_counted_ || !torrent_.has_metadata()) return;
    seed_counted_ = on;
    if (on) torrent_.picker().add_seed();
    else torrent_.picker().remove_seed();
}

bool WebSeed::failing() const { return failures_ > 0 || nothing_to_get_; }

WebSeed::Run* WebSeed::find_run(u64 run_id) {
    for (auto& r : runs_)
        if (r->id == run_id) return r.get();
    return nullptr;
}

u64 WebSeed::block_offset(wire::BlockRef b) const {
    return static_cast<u64>(b.piece) * torrent_.picker().piece_length() + static_cast<u64>(b.block) * wire::block_size;
}

bool WebSeed::range_blocked(u64 offset, u64 length, TimePoint now) const {
    if (!layout_) return true;
    for (const auto& [file, until] : file_blocked_until_) {
        if (until <= now || file >= layout_->num_files()) continue;
        const auto& f = layout_->file(file);
        if (f.offset < offset + length && offset < f.offset + f.size) return true;
    }
    return false;
}

bool WebSeed::block_usable(wire::BlockRef b, TimePoint now) const {
    if (auto it = bad_pieces_.find(b.piece); it != bad_pieces_.end() && it->second > now) return false;
    return !range_blocked(block_offset(b), torrent_.picker().block_length(b), now);
}

bool WebSeed::can_request(TimePoint now) const {
    if (!torrent_.has_metadata() || !layout_ || torrent_.is_paused_or_seeding() || torrent_.checking()) return false;
    if (retry_at_ != TimePoint{} && now < retry_at_) return false;
    return !session_.disk_throttled();
}

u64 WebSeed::target_bytes() const {
    // ~4 s of data at the rate this server has shown, within [1, 4] MiB.
    u64 t = std::clamp<u64>(static_cast<u64>(down_.smooth() * 4.0), kMinRunBytes, kMaxRunBytes);
    // A download limit caps the burst one response can cause.
    i64 cap = 0;
    for (auto id : torrent_.download_path()) {
        i64 l = session_.limiter_down().limit(id);
        if (l > 0 && (cap == 0 || l < cap)) cap = l;
    }
    if (cap > 0) t = std::min<u64>(t, std::max<u64>(static_cast<u64>(cap), wire::block_size));
    return t;
}

void WebSeed::fill() {
    const TimePoint now = session_.now();
    if (!can_request(now)) return;
    const size_t max_runs = failures_ > 0 ? 1 : kMaxRuns;  // one probe at a time after a failure
    auto& lim = session_.limiter_down();
    const auto path = torrent_.download_path();
    while (runs_.size() < max_runs) {
        if (!lim.available(path)) {
            // Over the download limit (bytes already charged): wait for quota.
            if (!waiting_quota_) {
                waiting_quota_ = true;
                lim.wait(key_ * 2, path, 1, [this, alive = alive_](i64) {
                    if (!*alive) return;
                    waiting_quota_ = false;
                    fill();
                });
            }
            return;
        }
        if (!start_run(now)) break;
    }
}

bool WebSeed::start_run(TimePoint now) {
    wire::Picker& pk = torrent_.picker();
    const u32 target_blocks = static_cast<u32>(std::max<u64>(1, target_bytes() / wire::block_size));
    wire::PickOptions o;
    o.speed = wire::SpeedClass::fast;
    o.prefer_whole_pieces = true;
    o.sequential = torrent_.sequential();
    o.deadlines = torrent_.deadlines();
    o.endgame = true;
    o.endgame_max_requests = 2;
    picked_.clear();
    // A few pieces' worth, so pieces this seed can't serve can be skipped.
    const u32 ask = std::min(target_blocks, pk.max_blocks_per_piece()) * 4;
    pk.pick(key_, nullptr, ask, o, picked_);
    if (picked_.empty()) return false;

    size_t first = picked_.size();
    for (size_t i = 0; i < picked_.size(); ++i)
        if (block_usable(picked_[i], now)) {
            first = i;
            break;
        }
    if (first == picked_.size()) {
        for (const auto& b : picked_) pk.abort_request(b, key_);
        nothing_to_get_ = true;  // everything we'd need from it is missing or corrupt there
        return false;
    }
    nothing_to_get_ = false;

    auto next_block = [&pk](wire::BlockRef b) -> std::optional<wire::BlockRef> {
        if (b.block + 1 < pk.blocks_in_piece(b.piece)) return wire::BlockRef{b.piece, b.block + 1};
        if (b.piece + 1 < pk.num_pieces()) return wire::BlockRef{b.piece + 1, 0};
        return std::nullopt;
    };
    auto run = std::make_unique<Run>();
    run->blocks.push_back(picked_[first]);
    size_t used_end = first + 1;  // picks come in ascending runs: take the ones that follow on
    while (used_end < picked_.size() && run->blocks.size() < target_blocks) {
        auto nb = next_block(run->blocks.back());
        if (!nb || !(picked_[used_end] == *nb) || !block_usable(*nb, now)) break;
        run->blocks.push_back(*nb);
        ++used_end;
    }
    for (size_t i = 0; i < picked_.size(); ++i)
        if (i < first || i >= used_end) pk.abort_request(picked_[i], key_);
    // Extend over free blocks of the following wanted pieces (sequential reads
    // on the server, fewer requests).
    while (run->blocks.size() < target_blocks) {
        auto nb = next_block(run->blocks.back());
        if (!nb || !pk.is_interesting(nb->piece) || pk.block_state(*nb) != wire::BlockState::none ||
            !block_usable(*nb, now) || !pk.mark_requested(*nb, key_))
            break;
        run->blocks.push_back(*nb);
    }

    const wire::BlockRef last = run->blocks.back();
    run->id = ++next_run_;
    run->offset = block_offset(run->blocks.front());
    run->length = block_offset(last) + pk.block_length(last) - run->offset;
    run->segs = web_seed_segments(*layout_, run->offset, run->length);
    run->buf.assign(static_cast<size_t>(run->length), 0);
    run->last_data = now;
    runs_.push_back(std::move(run));
    issue(*runs_.back());  // may finish (and erase) the run
    return true;
}

std::string WebSeed::file_url(u32 file) {
    auto it = url_cache_.find(file);
    if (it != url_cache_.end()) return it->second;
    std::string u = web_seed_file_url(url_, names_, file);
    url_cache_.emplace(file, u);
    return u;
}

void WebSeed::issue(Run& run) {
    const u64 id = run.id;
    while (run.seg < run.segs.size() && run.segs[run.seg].pad) {  // padding: zeros, nothing to fetch
        ++run.seg;
        run.seg_received = 0;
    }
    deliver(run);
    if (run.seg >= run.segs.size()) {
        drop_run(id);  // every block delivered
        return;
    }
    net::HttpClient* http = session_.web_seed_http();
    if (!http) {
        drop_run(id);
        return;
    }
    const WebSeedSegment& sg = run.segs[run.seg];
    const Settings& st = session_.cfg();
    net::HttpRequest req;
    req.url = file_url(sg.file);
    req.headers.emplace_back("Range", web_seed_range(sg.file_offset, sg.length));
    // Generous for the size, but a stalled body is caught much sooner by tick().
    req.timeout = Millis(std::min<u64>(30000 + sg.length * 1000 / (32 * 1024), 600000));
    req.max_redirects = 5;
    req.max_body = static_cast<size_t>(sg.length);
    req.user_agent = st.anonymous_mode ? std::string() : std::string("Monsoon/0.1.0");
    req.bind_interface = st.bind_interface;
    const u64 token = ++run.token;
    run.head_ok = false;
    run.error.clear();
    run.last_data = session_.now();
    req.on_stream_head = [this, alive = alive_, id](int status, const Headers& h) { return *alive && on_head(id, status, h); };
    req.on_body_chunk = [this, alive = alive_, id](ByteSpan d) { return *alive && on_chunk(id, d); };
    run.http_id = http->request(std::move(req), [this, alive = alive_, id, token](net::HttpResponse r) {
        if (!*alive) return;
        Run* rr = find_run(id);
        if (!rr || rr->token != token) return;
        on_response(id, r.status, r.header("Retry-After"), std::move(r.error));
    });
}

bool WebSeed::on_head(u64 run_id, int status, const Headers& headers) {
    Run* r = find_run(run_id);
    if (!r || r->seg >= r->segs.size()) return false;
    const WebSeedSegment& sg = r->segs[r->seg];
    std::string why = check_web_seed_response(status, headers, sg.file_offset, sg.length, layout_->file(sg.file).size);
    if (!why.empty()) {
        r->error = std::move(why);
        return false;
    }
    r->head_ok = true;
    return true;
}

bool WebSeed::on_chunk(u64 run_id, ByteSpan data) {
    Run* r = find_run(run_id);
    if (!r || r->seg >= r->segs.size()) return false;
    if (!r->head_ok) {
        if (r->error.empty()) r->error = "the server's response was not checked";
        return false;
    }
    const WebSeedSegment& sg = r->segs[r->seg];
    if (data.size() > sg.length - r->seg_received) {
        r->error = "the server sent more data than requested";
        return false;
    }
    std::memcpy(r->buf.data() + sg.buffer_offset + r->seg_received, data.data(), data.size());
    r->seg_received += data.size();
    r->last_data = session_.now();
    const u64 n = data.size();
    down_.add(n);
    session_.count_down(n);
    session_.count_payload_down(n);
    session_.limiter_down().charge(torrent_.download_path(), static_cast<i64>(n));
    deliver(*r);
    return true;
}

void WebSeed::deliver(Run& run) {
    const u64 filled = run.seg < run.segs.size() ? run.segs[run.seg].buffer_offset + run.seg_received : run.length;
    wire::Picker& pk = torrent_.picker();
    while (run.delivered < run.blocks.size()) {
        const wire::BlockRef b = run.blocks[run.delivered];
        const u64 off = block_offset(b) - run.offset;
        const u32 len = pk.block_length(b);
        if (off + len > filled) break;
        torrent_.on_web_seed_block(key_, b, ByteSpan(run.buf.data() + off, len));
        ++run.delivered;
    }
}

void WebSeed::drop_run(u64 run_id) {
    auto it = std::find_if(runs_.begin(), runs_.end(), [&](const auto& r) { return r->id == run_id; });
    if (it == runs_.end()) return;
    Run& r = **it;
    if (r.http_id)
        if (net::HttpClient* http = session_.web_seed_http()) http->cancel(r.http_id);
    wire::Picker& pk = torrent_.picker();
    for (size_t i = r.delivered; i < r.blocks.size(); ++i) pk.abort_request(r.blocks[i], key_);
    runs_.erase(it);
}

void WebSeed::on_response(u64 run_id, int status, const std::string& retry_after, Error error) {
    Run* r = find_run(run_id);
    if (!r) return;
    r->http_id = 0;
    const TimePoint now = session_.now();
    const WebSeedSegment sg = r->segs[r->seg];
    if (error || r->seg_received != sg.length) {
        std::string why = !r->error.empty() ? r->error
                          : error           ? describe(error)
                                            : std::format("the response ended early ({} of {} bytes)", r->seg_received, sg.length);
        drop_run(run_id);
        if (status == 404 || status == 410 || status == 416) {
            // This file is missing (or shorter) there: skip it for a long time,
            // keep using the seed for the other files.
            file_blocked_until_[sg.file] = now + kFileBlock;
            std::string name = last_component(layout_->file(sg.file).path);
            fail(std::format("“{}” isn't on the server ({})", name, why), now, Seconds(0));
        } else if (status == 503 || status == 429) {
            fail(why, now, parse_retry_after(retry_after));
        } else {
            fail(why, now);
        }
        fill();
        return;
    }
    succeeded();
    ++r->seg;
    r->seg_received = 0;
    issue(*r);  // next file of the run, or done (may erase it)
    fill();
}

void WebSeed::fail(std::string why, TimePoint now, std::optional<Seconds> retry_after, Duration min_wait) {
    if (retry_at_ > now && !retry_after && min_wait == Duration::zero()) {
        // Another request that was already in flight failed too: one
        // outage, one step of backoff.
        last_error_ = std::move(why);
        return;
    }
    ++failures_;
    last_error_ = std::move(why);
    Duration wait;
    if (retry_after) {
        wait = std::clamp<Duration>(*retry_after, Seconds(0), std::chrono::hours(1));
    } else {
        // 10 s, 20 s, 40 s, ... up to 30 min, with jitter.
        Duration base = Seconds(10) * (1 << std::min(failures_ - 1, 8));
        base = std::min<Duration>(base, kMaxBackoff);
        double jitter = 0.8 + static_cast<double>(random_u64() % 4001) / 10000.0;
        wait = std::chrono::duration_cast<Duration>(base * jitter);
    }
    wait = std::max(wait, min_wait);
    retry_at_ = now + wait;
    set_seed_counted(false);
    MN_INFO("webseed", "{}: {} {} (retry in {} s)", torrent_.name(), host_, last_error_,
            std::chrono::duration_cast<Seconds>(wait).count());
}

void WebSeed::succeeded() {
    if (failures_ > 0) MN_INFO("webseed", "{}: {} is working again", torrent_.name(), host_);
    failures_ = 0;
    retry_at_ = {};
    last_error_.clear();
    nothing_to_get_ = false;
    set_seed_counted(true);
}

void WebSeed::on_hash_failed(u32 piece, bool sole_source) {
    ++hash_failures_;
    const TimePoint now = session_.now();
    // Its data is suspect: stop what's in flight. When it alone supplied the
    // piece, don't ask it for that piece again for a while.
    while (!runs_.empty()) drop_run(runs_.back()->id);
    if (sole_source) bad_pieces_[piece] = now + kBadPieceRetry;
    Duration min_wait = std::min<Duration>(Seconds(30) * (1 << std::min(hash_failures_ - 1, 8)), kMaxHashBackoff);
    fail(std::format("sent corrupt data (piece {} failed the hash check)", piece), now, std::nullopt, min_wait);
}

void WebSeed::tick(TimePoint now) {
    down_.tick();
    // Finished (or everything left was skipped): stop end-game duplicates.
    if (torrent_.is_seeding())
        while (!runs_.empty()) drop_run(runs_.back()->id);
    // Stalled bodies: the HTTP timeout is sized for the whole response, this
    // catches a server that stops sending. Before the response head the
    // request may still be queued for an HTTP worker (whose own timeout
    // starts later), so only a generous cap applies there.
    std::vector<std::pair<u64, bool>> stalled;
    for (const auto& r : runs_)
        if (r->http_id && now - r->last_data > (r->head_ok ? kStallTimeout : kHeadTimeout)) stalled.emplace_back(r->id, r->head_ok);
    for (auto [id, mid_body] : stalled) {
        drop_run(id);
        fail(mid_body ? "timed out (no data for 30 s)" : "timed out waiting for the server", now);
    }
    std::erase_if(file_blocked_until_, [now](const auto& kv) { return kv.second <= now; });
    std::erase_if(bad_pieces_, [now](const auto& kv) { return kv.second <= now; });
    fill();
}

std::string WebSeed::status(TimePoint now) const {
    if (failing()) {
        std::string s = last_error_;
        if (failures_ == 0 || s.empty()) {  // working, but nothing it has is usable any more
            s = !bad_pieces_.empty() ? std::format("Its copy is corrupt ({} piece{} failed the hash check)", bad_pieces_.size(),
                                                   bad_pieces_.size() == 1 ? "" : "s")
                : file_blocked_until_.size() == 1
                    ? std::format("“{}” is missing on the server", last_component(layout_->file(file_blocked_until_.begin()->first).path))
                : !file_blocked_until_.empty() ? std::format("{} files still needed are missing on the server", file_blocked_until_.size())
                                               : std::string("Has nothing more that's needed");
        }
        if (!s.empty()) s[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(s[0])));
        if (failures_ > 0 && retry_at_ > now)
            return std::format("{} · retrying in {}", s, format_duration(std::chrono::duration_cast<Seconds>(retry_at_ - now).count() + 1));
        return s;
    }
    if (!runs_.empty()) return "Downloading";
    if (waiting_quota_ && !torrent_.is_seeding()) return "Waiting for the download limit";
    return "Idle";
}

PeerRow WebSeed::row(TimePoint now) const {
    PeerRow pr;
    pr.address = url_;
    pr.client = host_;
    pr.progress = 1.f;
    pr.down_rate = down_.smooth();
    pr.downloaded = down_.total();
    pr.encrypted = https_;
    pr.seed = true;
    pr.web_seed = true;
    pr.they_choke_us = failing();
    pr.we_interested = !runs_.empty();
    pr.source = "Web seed";
    pr.state = status(now);
    pr.requests_out = static_cast<int>(runs_.size());
    return pr;
}

// ---------------------------------------------------------------------------
// Torrent glue (kept here so torrent.cpp only has the call sites)
// ---------------------------------------------------------------------------
void Torrent::start_web_seeds() {
    if (!running_ || !info_ || !layout_ || !has_storage_ || checking_ || !web_seed_conns_.empty()) return;
    if (!session_.web_seed_http()) return;
    for (const auto& u : web_seeds_) {
        if (web_seed_conns_.size() >= kMaxWebSeedsPerTorrent) break;
        auto p = Url::parse(u);
        if (!p || (p->scheme != "http" && p->scheme != "https") || p->host.empty()) continue;
        web_seed_conns_.push_back(std::make_unique<WebSeed>(session_, *this, u));
    }
    for (auto& w : web_seed_conns_) w->fill();
}

void Torrent::stop_web_seeds() { web_seed_conns_.clear(); }

bool Torrent::on_web_seed_block(wire::PeerId who, wire::BlockRef b, ByteSpan data) {
    return store_block(who, nullptr, b, data);
}

void Torrent::web_seeds_hash_failed(u32 piece, const std::vector<wire::PeerId>& who) {
    for (auto& w : web_seed_conns_)
        if (std::find(who.begin(), who.end(), w->key()) != who.end()) w->on_hash_failed(piece, who.size() == 1);
}

void Torrent::web_seed_facts(SwarmFacts& f) const {
    if (web_seed_conns_.empty()) {
        int usable = 0;
        for (const auto& u : web_seeds_) {
            auto p = Url::parse(u);
            if (p && (p->scheme == "http" || p->scheme == "https") && !p->host.empty()) ++usable;
        }
        f.web_seeds = std::min(usable, static_cast<int>(kMaxWebSeedsPerTorrent));
        return;
    }
    f.web_seeds = static_cast<int>(web_seed_conns_.size());
    const bool need = info_ && picker_.num_wanted_left() > 0;
    for (const auto& w : web_seed_conns_) {
        if (w->failing()) {
            ++f.web_seeds_failing;
            continue;
        }
        // A working web seed is a connected seed that never chokes.
        ++f.peers_connected;
        ++f.seeds_connected;
        if (need) {
            ++f.peers_with_needed;
            ++f.peers_unchoking_us;
        }
        if (w->down_rate() > 256) ++f.peers_sending;
    }
}

void Torrent::web_seed_rows(TorrentDetail& d, TimePoint now) const {
    for (const auto& w : web_seed_conns_) d.peers.push_back(w->row(now));
}

}  // namespace mn::engine
