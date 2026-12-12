#include "app/demo.hpp"

#include <algorithm>
#include <cmath>
#include <ctime>
#include <string>
#include <vector>

#include "engine/health.hpp"
#include "engine/safety.hpp"

namespace mn::app {

using namespace mn::engine;

namespace {

struct DemoTorrent {
    TorrentRow row;
    SwarmFacts facts;
    double base_down = 0, base_up = 0;
    std::vector<FileRow> files;
    std::vector<TrackerRow> trackers;
    u32 pieces = 0;
    u32 piece_len = 0;
    std::vector<std::string> web_seeds;
};

u64 GB(double g) { return static_cast<u64>(g * 1024.0 * 1024 * 1024); }
u64 MB(double m) { return static_cast<u64>(m * 1024.0 * 1024); }

TorrentId make_id(int n) {
    TorrentId id;
    for (size_t i = 0; i < id.bytes.size(); ++i) id.bytes[i] = static_cast<u8>((n * 73 + static_cast<int>(i) * 31) & 0xFF);
    return id;
}

SwarmFacts healthy_facts() {
    SwarmFacts f;
    f.activity = Activity::downloading;
    f.seconds_active = 900;
    f.session_uptime = 3600;
    f.trackers_total = 3;
    f.trackers_working = 3;
    f.dht_nodes = 412;
    f.peers_known = 260;
    f.connect_candidates = 60;
    f.peers_connected = 64;
    f.seeds_connected = 21;
    f.connection_limit = 120;
    f.peers_with_needed = 52;
    f.peers_unchoking_us = 31;
    f.peers_sending = 29;
    f.swarm_seeds = 1840;
    f.swarm_leechers = 312;
    f.reachability = Reachability::open;
    f.listen_port = 51413;
    f.port_mapped = true;
    f.sources_tracker = 140;
    f.sources_dht = 88;
    f.sources_pex = 31;
    f.sources_lsd = 1;
    return f;
}

}  // namespace

struct DemoSession::Sim {
    std::vector<DemoTorrent> torrents;
    i64 start_unix = static_cast<i64>(std::time(nullptr));
    u64 generation = 0;
};

DemoSession::DemoSession() : sim_(std::make_shared<Sim>()) {
    auto add = [&](int n, std::string name, u64 size, float progress, double down, double up, SwarmFacts f) {
        DemoTorrent t;
        t.row.id = make_id(n);
        t.row.name = std::move(name);
        t.row.size = t.row.total_size = size;
        t.row.progress = progress;
        t.row.done = static_cast<u64>(static_cast<double>(size) * progress);
        t.base_down = down;
        t.base_up = up;
        t.row.added_time = sim_->start_unix - 3600 * (n + 1);
        t.row.save_path = "C:/Users/you/Downloads";
        t.row.queue_position = n;
        t.facts = f;
        t.facts.progress = progress;
        t.facts.bytes_remaining = size - t.row.done;
        t.piece_len = size > GB(4) ? 8u << 20 : 4u << 20;
        t.pieces = static_cast<u32>((size + t.piece_len - 1) / t.piece_len);
        sim_->torrents.push_back(std::move(t));
        return &sim_->torrents.back();
    };

    // 1. Healthy, fast download.
    {
        auto f = healthy_facts();
        f.down_rate_peak_recent = 42 * 1024.0 * 1024;
        auto* t = add(0, "ubuntu-25.10-desktop-amd64.iso", GB(6.2), 0.61f, 38.4 * 1024 * 1024, 2.1 * 1024 * 1024, f);
        t->files = {{0, "ubuntu-25.10-desktop-amd64.iso", GB(6.2), 0.61f, 4, false}};
        t->trackers = {{"https://torrent.ubuntu.com/announce", 0, TrackerState::working, "", 1840, 312, 90211, 200, 1620},
                       {"https://ipv6.torrent.ubuntu.com/announce", 1, TrackerState::working, "", 402, 77, 12011, 63, 1580}};
    }
    // 2. Seeding.
    {
        auto f = healthy_facts();
        f.activity = Activity::seeding;
        f.peers_interested_in_us = 7;
        f.peers_connected = 12;
        auto* t = add(1, "Big Buck Bunny (2008) 4K 60fps", GB(2.3), 1.0f, 0, 1.4 * 1024 * 1024, f);
        t->row.activity = Activity::seeding;
        t->row.completed_time = sim_->start_unix - 86400 * 2;
        t->row.uploaded_total = GB(6.9);
        t->row.downloaded_total = GB(2.3);
        t->files = {{0, "Big Buck Bunny/bbb_sunflower_2160p_60fps_normal.mp4", GB(2.25), 1.f, 4, true},
                    {1, "Big Buck Bunny/README.txt", 2048, 1.f, 4, false}};
        t->web_seeds = {"https://download.blender.org/demo/movies/BBB/"};
    }
    // 3. Stalled: nobody has the missing pieces.
    {
        auto f = healthy_facts();
        f.peers_connected = 9;
        f.seeds_connected = 0;
        f.swarm_seeds = 0;
        f.swarm_leechers = 14;
        f.peers_with_needed = 0;
        f.peers_unchoking_us = 0;
        f.peers_sending = 0;
        f.peers_known = 31;
        f.seconds_since_payload = 5400;
        auto* t = add(2, "Sintel (2010) Director's Cut 1080p", GB(1.4), 0.87f, 0, 22 * 1024, f);
        t->facts.bytes_unavailable = t->facts.bytes_remaining;
        t->files = {{0, "Sintel/sintel-1080p.mkv", GB(1.38), 0.87f, 4, true},
                    {1, "Sintel/sintel-en.srt", 41000, 1.f, 4, false},
                    {2, "Sintel/poster.jpg", 820000, 1.f, 4, false}};
    }
    // 4. Limited by the user's download cap.
    {
        auto f = healthy_facts();
        f.down_limit = 5 * 1024 * 1024;
        f.down_limit_is_global = true;
        f.peers_waiting_down_quota = 38;
        add(3, "debian-13.2.0-arm64-DVD-1.iso", GB(3.7), 0.34f, 4.97 * 1024 * 1024, 640 * 1024, f);
    }
    // 5. Firewalled and choked, upload cap too low.
    {
        auto f = healthy_facts();
        f.reachability = Reachability::firewalled;
        f.port_mapping_enabled = true;
        f.port_mapping_error = "router refused the mapping: 718 ConflictInMappingEntry";
        f.peers_with_needed = 34;
        f.peers_unchoking_us = 3;
        f.peers_sending = 3;
        f.up_limit = 8 * 1024;
        f.down_rate_peak_recent = 3 * 1024.0 * 1024;
        add(4, "enwiki-20261101-pages-articles-multistream.xml.bz2", GB(24.6), 0.18f, 96 * 1024, 8 * 1024, f);
    }
    // 6. Paused.
    {
        auto f = healthy_facts();
        f.activity = Activity::paused;
        auto* t = add(5, "Prelinger Archives \u2014 Ephemeral Films Collection", GB(48.1), 0.42f, 0, 0, f);
        t->row.activity = Activity::paused;
        t->row.user_paused = true;
    }
    // 7. Queued.
    {
        auto f = healthy_facts();
        f.activity = Activity::queued;
        f.queue_position = 0;
        f.active_downloads = 5;
        f.active_download_slots = 5;
        auto* t = add(6, "Fedora-Workstation-Live-x86_64-43.iso", GB(2.6), 0.0f, 0, 0, f);
        t->row.activity = Activity::queued;
    }
    // 8. Magnet fetching metadata.
    {
        auto f = healthy_facts();
        f.activity = Activity::metadata;
        f.has_metadata = false;
        f.peers_connected = 4;
        f.peers_known = 17;
        f.seconds_fetching_metadata = 12;
        f.seconds_active = 12;
        auto* t = add(7, "Spring \u2014 Blender Open Movie (2019)", 0, 0.f, 0, 0, f);
        t->row.activity = Activity::metadata;
        t->row.has_metadata = false;
    }
    // 9. Checking files.
    {
        auto f = healthy_facts();
        f.activity = Activity::checking;
        f.check_progress = 0.45f;
        auto* t = add(8, "openSUSE-Tumbleweed-DVD-x86_64-Snapshot20261208.iso", GB(4.4), 0.45f, 0, 0, f);
        t->row.activity = Activity::checking;
        t->row.check_progress = 0.45f;
    }
    // 10. Completed.
    {
        auto f = healthy_facts();
        f.activity = Activity::finished;
        auto* t = add(9, "archlinux-2026.12.01-x86_64.iso", MB(1180), 1.0f, 0, 0, f);
        t->row.activity = Activity::finished;
        t->row.completed_time = sim_->start_unix - 7200;
        t->row.uploaded_total = MB(2950);
        t->row.downloaded_total = MB(1180);
    }
    // 11. Disk error.
    {
        auto f = healthy_facts();
        f.activity = Activity::error;
        f.error = "Disk full: couldn't write \u201cD:/Timelapse/part-07.mov\u201d (needs 3.1 GB more, 220 MB free)";
        f.error_is_disk = true;
        auto* t = add(10, "Ancient Cities \u2014 8K Timelapse Pack", GB(31.0), 0.72f, 0, 0, f);
        t->row.activity = Activity::error;
        t->row.error = f.error;
    }
    rebuild();
}

void DemoSession::rebuild() {
    double secs = secs_;
    const std::optional<TorrentId>& focus = focus_;
    auto snap = std::make_shared<SessionSnapshot>();
    snap->generation = ++sim_->generation;
    snap->unix_time = sim_->start_unix + static_cast<i64>(secs);
    double total_down = 0, total_up = 0;

    // Smooth, believable throughput: slow swells plus a little texture.
    auto wobble_at = [](double base, double ts, int k) {
        if (base <= 0) return 0.0;
        double w = 1.0 + 0.10 * std::sin(ts * 0.045 + k) + 0.06 * std::sin(ts * 0.11 + k * 1.7) +
                   0.025 * std::sin(ts * 0.37 + k * 0.6);
        return base * w;
    };
    auto wobble = [&](double base, int k) { return wobble_at(base, secs, k); };

    for (size_t k = 0; k < sim_->torrents.size(); ++k) {
        DemoTorrent& t = sim_->torrents[k];
        TorrentRow row = t.row;
        row.down_rate = wobble(t.base_down, static_cast<int>(k));
        row.up_rate = wobble(t.base_up, static_cast<int>(k) + 3);
        if (row.activity == Activity::downloading && row.size > 0) {
            double grown = static_cast<double>(t.row.done) + t.base_down * std::max(0.0, secs - 600.0) * 0.2;
            double done = std::min<double>(static_cast<double>(row.size) * 0.985, grown);
            done = std::max<double>(done, static_cast<double>(t.row.done));
            row.done = static_cast<u64>(done);
            row.progress = static_cast<float>(done / static_cast<double>(row.size));
            row.eta = row.down_rate > 0 ? static_cast<i64>((static_cast<double>(row.size) - done) / row.down_rate) : -1;
        }
        row.downloaded_total = std::max(row.downloaded_total, row.done);
        if (row.uploaded_total == 0) row.uploaded_total = static_cast<u64>(static_cast<double>(row.done) * 0.31);
        row.ratio = row.downloaded_total ? static_cast<double>(row.uploaded_total) / static_cast<double>(row.downloaded_total) : 0;
        SwarmFacts f = t.facts;
        f.down_rate = row.down_rate;
        f.up_rate = row.up_rate;
        f.progress = row.progress;
        if (f.down_rate_peak_recent == 0) f.down_rate_peak_recent = t.base_down * 1.1;
        row.health = diagnose(f);
        row.peers = f.peers_connected - f.seeds_connected;
        row.seeds = f.seeds_connected;
        row.swarm_seeds = f.swarm_seeds;
        row.swarm_peers = f.swarm_leechers;
        row.availability = f.seeds_connected > 0 ? static_cast<float>(f.seeds_connected) + 0.4f : 0.87f;
        for (int s = 0; s < 60; ++s) row.rate_history.push_back(static_cast<float>(wobble_at(t.base_down, secs - 60 + s, static_cast<int>(k))));
        total_down += row.down_rate;
        total_up += row.up_rate;

        if (focus && *focus == row.id) {
            TorrentDetail d;
            d.id = row.id;
            d.info_hash_v1 = row.id.hex();
            d.magnet = "magnet:?xt=urn:btih:" + row.id.hex();
            d.piece_length = t.piece_len;
            d.num_pieces = std::max<u32>(t.pieces, 1);
            d.pieces_have = static_cast<u32>(row.progress * static_cast<float>(d.num_pieces));
            d.save_path = row.save_path;
            d.files = t.files.empty() ? std::vector<FileRow>{{0, row.name, row.size, row.progress, 4, false}} : t.files;
            d.trackers = t.trackers.empty()
                             ? std::vector<TrackerRow>{{"udp://tracker.opentrackr.org:1337/announce", 0, TrackerState::working, "", f.swarm_seeds, f.swarm_leechers, 4410, 74, 1720},
                                                       {"udp://open.stealth.si:80/announce", 1, TrackerState::working, "", f.swarm_seeds / 2, f.swarm_leechers / 2, -1, 50, 1500},
                                                       {"udp://tracker.torrent.eu.org:451/announce", 2, TrackerState::error, "Connection timed out", -1, -1, -1, 0, 240}}
                             : t.trackers;
            d.web_seeds = t.web_seeds;
            // Piece map: mostly have, a band of partial/requested at the frontier, unavailable tail when stalled.
            size_t cells = std::min<size_t>(d.num_pieces, 2048);
            d.piece_map.resize(cells);
            for (size_t i = 0; i < cells; ++i) {
                double pos = static_cast<double>(i) / static_cast<double>(cells);
                u32 h = static_cast<u32>(i * 2654435761u);
                if (pos < row.progress * 0.92) d.piece_map[i] = (h % 23 == 0) ? PieceState::partial : PieceState::have;
                else if (f.bytes_unavailable > 0) d.piece_map[i] = (h % 5 == 0) ? PieceState::have : PieceState::unavailable;
                else if (pos < row.progress) d.piece_map[i] = (h % 3 == 0) ? PieceState::have : (h % 3 == 1 ? PieceState::partial : PieceState::requested);
                else d.piece_map[i] = (h % 7 == 0) ? PieceState::requested : PieceState::missing;
            }
            static const char* clients[] = {"qBittorrent 5.1.2", "Transmission 4.1.0", "libtorrent 2.1.3", "\u00b5Torrent 3.6.0", "Deluge 2.2.0", "BiglyBT 3.8.0", "Monsoon 0.1.0", "Tixati 3.33"};
            static const char* sources[] = {"Tracker", "DHT", "PEX", "Tracker", "Incoming", "DHT"};
            int npeers = std::min(f.peers_connected, 40);
            for (int i = 0; i < npeers; ++i) {
                PeerRow p;
                u32 h = static_cast<u32>((i + 1) * 2246822519u + static_cast<u32>(k) * 3266489917u);
                p.address = std::to_string(20 + h % 200) + "." + std::to_string((h >> 8) % 256) + "." +
                            std::to_string((h >> 16) % 256) + "." + std::to_string((h >> 24) % 254 + 1) + ":" +
                            std::to_string(6881 + h % 50000);
                p.client = clients[h % 8];
                p.seed = i < f.seeds_connected;
                p.progress = p.seed ? 1.f : static_cast<float>((h >> 4) % 1000) / 1000.f;
                p.we_interested = p.seed || i < f.peers_with_needed;
                p.they_choke_us = !(i < f.peers_unchoking_us);
                p.down_rate = (i < f.peers_sending) ? row.down_rate / std::max(1, f.peers_sending) * (0.4 + (h % 120) / 100.0) : 0;
                p.up_rate = (i % 4 == 0 && row.up_rate > 0) ? row.up_rate / 8 : 0;
                p.they_interested = !p.seed && i % 3 == 0;
                p.we_choke_them = !(p.up_rate > 0);
                p.utp = h % 3 != 0;
                p.encrypted = h % 2 == 0;
                p.incoming = (h % 6) == 4;
                p.source = sources[h % 6];
                p.rtt_ms = 18 + static_cast<int>(h % 180);
                p.downloaded = static_cast<u64>(p.down_rate * 600);
                p.uploaded = static_cast<u64>(p.up_rate * 600);
                p.state = describe_peer_state(p);
                d.peers.push_back(std::move(p));
            }
            for (int s = 0; s < 300; ++s) {
                double ts = secs - 300 + s;
                double ramp = std::min(1.0, (s + 30) / 110.0);
                ramp = ramp * ramp * (3 - 2 * ramp);
                d.down_history.push_back(static_cast<float>(std::max(0.0, wobble_at(t.base_down, ts, static_cast<int>(k)) * ramp)));
                d.up_history.push_back(static_cast<float>(std::max(0.0, wobble_at(t.base_up, ts, static_cast<int>(k) + 5))));
            }
            std::vector<SafetyFile> sf;
            for (const auto& fr : d.files) sf.push_back({fr.path, fr.size});
            d.safety = scan_files(row.name, sf);
            d.from_tracker = f.sources_tracker;
            d.from_dht = f.sources_dht;
            d.from_pex = f.sources_pex;
            d.from_lsd = f.sources_lsd;
            d.connect_attempts = 180;
            d.connect_failures = 61;
            d.active_seconds = f.seconds_active;
            snap->focus = std::move(d);
        }
        snap->torrents.push_back(std::move(row));
    }
    snap->down_rate = total_down;
    snap->up_rate = total_up;
    for (int s = 0; s < 300; ++s) {
        double ts = secs - 300 + s;
        double ramp = std::min(1.0, (s + 40) / 130.0);
        ramp = ramp * ramp * (3 - 2 * ramp);
        snap->down_history.push_back(static_cast<float>(wobble_at(total_down, ts, 1) * ramp));
        snap->up_history.push_back(static_cast<float>(wobble_at(total_up, ts, 7)));
    }
    snap->session_downloaded = GB(18.4);
    snap->session_uploaded = GB(6.1);
    snap->net.listen_port = 51413;
    snap->net.listen_ok = true;
    snap->net.reachability = Reachability::open;
    snap->net.port_map = PortMapState::mapped;
    snap->net.port_map_text = "Forwarded via UPnP on TP-Link Archer AX55";
    snap->net.external_ip = "203.0.113.42";
    snap->net.dht_nodes = 412;
    snap->net.dht_nodes_v6 = 188;
    snap->net.dht_reachable = true;
    snap->net.connections = 214;
    snap->net.connections_limit = 600;
    snap->disk.write_ms_p95 = 6.2;
    snap->disk.free_space = GB(412);
    snap->disk.sha_impl = "sha-ni";
    snap->disk.hash_mb_s = 2140;
    snap->alt_speed = settings_.alt_speed;
    {
        std::lock_guard lk(mu_);
        snap_ = snap;
    }
    if (listener_) listener_();
}

void DemoSession::advance(double seconds) {
    secs_ = seconds;
    rebuild();
}

std::shared_ptr<const SessionSnapshot> DemoSession::snapshot() const {
    std::lock_guard lk(mu_);
    return snap_;
}

void DemoSession::set_focus(std::optional<TorrentId> id) {
    focus_ = id;
    rebuild();
}

namespace {
DemoTorrent* find_t(DemoSession::Sim& sim, const TorrentId& id);
}

AddPreview DemoSession::preview(const AddRequest& req) {
    AddPreview p;
    p.ok = !req.source.empty() || !req.torrent_bytes.empty();
    if (!p.ok) {
        p.error = "Paste a magnet link or choose a .torrent file";
        return p;
    }
    p.is_magnet = req.source.rfind("magnet:", 0) == 0;
    p.has_metadata = !p.is_magnet;
    p.name = p.is_magnet ? "Cosmos Laundromat — First Cycle (2015)" : "Cosmos Laundromat (2015) 4K";
    p.size = GB(3.9);
    p.files = {{0, "Cosmos Laundromat/cosmos-laundromat-4k.mkv", GB(3.86), 0, 4, true},
               {1, "Cosmos Laundromat/subtitles/en.srt", 52000, 0, 4, false},
               {2, "Cosmos Laundromat/poster.png", MB(4.1), 0, 4, false}};
    p.trackers = {"udp://tracker.opentrackr.org:1337/announce"};
    p.info_hash = "c9e15763f722f23e98a29decdfae341b98d53056";
    p.free_space = GB(412);
    return p;
}

Error DemoSession::add(const AddRequest&) { return {}; }

void DemoSession::remove(const TorrentId& id, bool) {
    auto& v = sim_->torrents;
    v.erase(std::remove_if(v.begin(), v.end(), [&](const DemoTorrent& t) { return t.row.id == id; }), v.end());
    rebuild();
}

void DemoSession::pause(const TorrentId& id) {
    if (auto* t = find_t(*sim_, id)) {
        t->row.user_paused = true;
        t->row.activity = Activity::paused;
        t->facts.activity = Activity::paused;
    }
    rebuild();
}

void DemoSession::resume(const TorrentId& id) {
    if (auto* t = find_t(*sim_, id)) {
        t->row.user_paused = false;
        Activity a = t->row.progress >= 1.f ? Activity::seeding : Activity::downloading;
        t->row.activity = a;
        t->facts.activity = a;
        if (t->base_down == 0 && a == Activity::downloading) t->base_down = 3.2 * 1024 * 1024;
    }
    rebuild();
}

void DemoSession::force_start(const TorrentId& id) {
    if (auto* t = find_t(*sim_, id)) t->row.force_started = true;
    resume(id);
}

void DemoSession::recheck(const TorrentId& id) {
    if (auto* t = find_t(*sim_, id)) {
        t->row.activity = Activity::checking;
        t->facts.activity = Activity::checking;
        t->row.check_progress = t->facts.check_progress = 0.1f;
    }
    rebuild();
}

void DemoSession::pause_all() {
    for (auto& t : sim_->torrents) pause(t.row.id);
}
void DemoSession::resume_all() {
    for (auto& t : sim_->torrents)
        if (t.row.activity == Activity::paused) resume(t.row.id);
}

void DemoSession::set_file_priorities(const TorrentId& id, std::vector<u8> prios) {
    if (auto* t = find_t(*sim_, id))
        for (size_t i = 0; i < t->files.size() && i < prios.size(); ++i) t->files[i].priority = prios[i];
    rebuild();
}

void DemoSession::apply_fix(std::optional<TorrentId> id, FixKind fix) {
    DemoTorrent* t = id ? find_t(*sim_, *id) : nullptr;
    switch (fix) {
        case FixKind::remove_download_limit:
            if (t) {
                t->facts.down_limit = 0;
                t->facts.peers_waiting_down_quota = 0;
                t->base_down = 21.0 * 1024 * 1024;
            }
            break;
        case FixKind::raise_upload_limit:
            if (t) {
                t->facts.up_limit = 0;
                t->facts.peers_unchoking_us = 19;
                t->facts.peers_sending = 18;
                t->base_down = 2.4 * 1024 * 1024;
            }
            break;
        case FixKind::add_trackers:
            if (t) {
                t->facts.auto_trackers_added = true;
                t->facts.trackers_total += 12;
                t->facts.trackers_working += 9;
            }
            break;
        case FixKind::resume:
        case FixKind::force_start:
            if (id) resume(*id);
            break;
        default:
            break;
    }
    rebuild();
}

namespace {
DemoTorrent* find_t(DemoSession::Sim& sim, const TorrentId& id) {
    for (auto& t : sim.torrents)
        if (t.row.id == id) return &t;
    return nullptr;
}
}

}  // namespace mn::app
