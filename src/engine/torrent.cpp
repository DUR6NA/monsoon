#include "engine/torrent.hpp"

#include <algorithm>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <format>

#include "base/fs.hpp"
#include "base/log.hpp"
#include "base/random.hpp"
#include "base/strings.hpp"
#include "crypto/sha1.hpp"
#include "crypto/sha256.hpp"
#include "engine/peer.hpp"
#include "engine/policy.hpp"
#include "engine/safety.hpp"
#include "engine/session.hpp"
#include "engine/web_seed.hpp"
#include "engine/torrent_hashes.hpp"
#include "storage/merkle.hpp"
#include "tracker/tracker_manager.hpp"
#include "tracker/tracker_pool.hpp"

namespace mn::engine {

namespace {
constexpr auto kChokeInterval = std::chrono::seconds(10);
constexpr auto kOptimisticInterval = std::chrono::seconds(30);
constexpr auto kPexInterval = std::chrono::seconds(60);
constexpr auto kFailWindow = std::chrono::minutes(5);
constexpr u32 kMetaPiece = 16384;

i64 secs(Duration d) { return std::chrono::duration_cast<Seconds>(d).count(); }
}  // namespace

Torrent::Torrent(Session& s, TorrentParams p)
    : session_(s), hashes_(p.hashes), name_(std::move(p.name)), save_path_(std::move(p.save_path)),
      category_(std::move(p.category)), sequential_(p.sequential) {
    queue_position_ = p.queue_position;
    added_time_ = p.added_time ? p.added_time : static_cast<i64>(std::time(nullptr));
    user_paused_ = p.paused;
    file_prios_ = std::move(p.file_priorities);
    web_seeds_ = std::move(p.web_seeds);
    meta_name_ = name_;
    const Settings& st = session_.cfg();
    max_connections_ = st.max_connections_per_torrent;
    upload_slots_ = st.max_uploads_per_torrent;

    std::vector<ResumeTracker> resume_trackers;
    if (p.resume) {
        const ResumeData& r = *p.resume;
        added_time_ = r.added_time ? r.added_time : added_time_;
        completed_time_ = r.completed_time;
        active_seconds_ = r.active_seconds;
        seeding_seconds_ = r.seeding_seconds;
        total_down_ = r.downloaded;
        total_up_ = r.uploaded;
        user_paused_ = r.user_paused;
        force_started_ = r.force_started;
        sequential_ = r.sequential;
        queue_position_ = r.queue_position;
        down_limit_ = r.down_limit;
        up_limit_ = r.up_limit;
        if (r.max_connections > 0) max_connections_ = r.max_connections;
        category_ = r.category;
        boost_rounds_ = r.boost_rounds;
        seed_goal_reached_ = r.seed_goal_reached;
        if (!r.file_priorities.empty()) file_prios_ = r.file_priorities;
        if (save_path_.empty()) save_path_ = r.save_path;
        if (name_.empty()) name_ = r.name.empty() ? r.magnet_name : r.name;
        web_seeds_.insert(web_seeds_.end(), r.web_seeds.begin(), r.web_seeds.end());
        resume_trackers = r.trackers;
        for (const auto& ep : r.peers) peer_list_.add(ep, PeerSource::resume, session_.now());
    }
    if (name_.empty()) name_ = hashes_.id().hex();
    down_channel_ = session_.limiter_down().create(down_limit_);
    up_channel_ = session_.limiter_up().create(up_limit_);
    peer_list_.set_self(session_.external_ip(), session_.listen_port());
    for (const auto& ep : p.peers) peer_list_.add(ep, PeerSource::magnet, session_.now());

    // Trackers
    private_ = p.info && p.info->is_private();
    tracker::TrackerManagerConfig tc;
    tc.info_hashes = hashes_;
    tc.peer_id = session_.peer_id();
    tc.listen_port = session_.listen_port();
    tc.private_torrent = private_;
    tc.supportcrypto = st.encryption != EncryptionPolicy::disabled;
    tc.requirecrypto = st.encryption == EncryptionPolicy::require;
    tc.auto_add_trackers = false;  // Swarm Boost decides (policy::decide_boost)
    trackers_ = std::make_unique<tracker::TrackerManager>(session_.tracker_io(), tc, private_ ? nullptr : session_.tracker_pool());
    trackers_->stats = [this] {
        tracker::AnnounceStats a;
        a.uploaded = total_up_;
        a.downloaded = total_down_;
        a.left = info_ ? picker_.wanted_bytes_left() : 0;
        a.corrupt = failed_bytes_;
        return a;
    };
    trackers_->on_peers = [this](std::vector<Endpoint> peers, size_t) { add_peers(peers, PeerSource::tracker); };
    trackers_->on_external_ip = [this](const IpAddress& ip) { session_.vote_external_ip(ip, "tracker"); };
    trackers_->on_status_changed = [this](size_t) { dirty_ = true; };
    if (p.info) {
        std::vector<std::vector<std::string>> tiers;
        for (const auto& t : p.info->trackers()) {
            if (static_cast<size_t>(t.tier) >= tiers.size()) tiers.resize(static_cast<size_t>(t.tier) + 1);
            tiers[static_cast<size_t>(t.tier)].push_back(t.url);
        }
        trackers_->add_tiers(tiers, tracker::TrackerSource::torrent_file);
        web_seeds_.insert(web_seeds_.end(), p.info->web_seeds().begin(), p.info->web_seeds().end());
    }
    if (!p.trackers.empty()) trackers_->add_tiers(p.trackers, tracker::TrackerSource::magnet);
    dedupe_web_seeds(web_seeds_);  // resume data repeats the .torrent's url-list
    for (const auto& rt : resume_trackers) {
        if (trackers_->find(rt.url)) continue;
        if (private_ && rt.auto_added) continue;
        trackers_->add_tracker(rt.url, rt.tier, rt.auto_added ? tracker::TrackerSource::auto_added
                                                 : rt.user_added ? tracker::TrackerSource::user
                                                                 : tracker::TrackerSource::torrent_file);
    }

    if (p.info) {
        init_metadata(p.info, false);
        if (p.resume && p.resume->have.size() == info_->num_pieces()) {
            // Trust fast-resume data only if the files still look the same.
            bool stamps_ok = !p.resume->file_stamps.empty() && p.resume->file_stamps.size() == info_->files().size();
            if (stamps_ok) {
                for (size_t i = 0; i < info_->files().size(); ++i) {
                    const auto& f = info_->files()[i];
                    if (f.pad) continue;
                    auto sz = fs::file_size(fs::join(save_path_, f.path));
                    u64 expected = p.resume->file_stamps[i].first;
                    if ((sz ? *sz : 0) != expected) stamps_ok = false;
                }
            }
            if (stamps_ok) {
                for (size_t i = 0; i < p.resume->have.size(); ++i)
                    if (p.resume->have.get(i)) picker_.set_have(static_cast<u32>(i));
                finished_once_ = picker_.num_wanted_left() == 0;
            } else if (p.resume->have.count() > 0) {
                needs_check_ = true;
            }
        } else {
            // New torrent: only check when files already exist (e.g. re-adding).
            for (const auto& f : info_->files())
                if (!f.pad && fs::exists(fs::join(save_path_, f.path))) needs_check_ = true;
        }
    } else {
        metadata_started_ = session_.now();
    }
}

Torrent::~Torrent() {
    stop_web_seeds();
    for (auto& [k, p] : peers_) p->attach(nullptr);
    peers_.clear();
    session_.limiter_down().destroy(down_channel_);
    session_.limiter_up().destroy(up_channel_);
}

bool Torrent::matches_handshake(const Hash20& h) const {
    if (hashes_.v1 && *hashes_.v1 == h) return true;
    if (hashes_.v2 && hashes_.v2_truncated() == h) return true;
    return false;
}

const std::string& Torrent::metadata_bytes() const {
    static const std::string empty;
    return info_ ? info_->info_bytes() : empty;
}

std::vector<RateLimiter::Id> Torrent::download_path() const { return {session_.global_down(), down_channel_}; }
std::vector<RateLimiter::Id> Torrent::upload_path() const { return {session_.global_up(), up_channel_}; }

std::string Torrent::announce_hash_hex() const { return handshake_hash().hex(); }

// ---------------------------------------------------------------------------
// Metadata
// ---------------------------------------------------------------------------
void Torrent::init_metadata(std::shared_ptr<TorrentInfo> info, bool from_magnet) {
    info_ = std::move(info);
    if (!info_->name().empty() && (name_.empty() || from_magnet || name_ == hashes_.id().hex())) name_ = info_->name();
    private_ = info_->is_private();
    if (trackers_) trackers_->set_private(private_);
    // Storage layout
    std::vector<storage::FileEntry> files;
    for (const auto& f : info_->files()) {
        storage::FileEntry e;
        e.path = f.path;
        e.size = f.size;
        e.pad = f.pad;
        e.executable = f.executable;
        e.hidden = f.hidden;
        e.symlink_target = f.symlink_target;
        e.pieces_root = f.pieces_root;
        files.push_back(std::move(e));
    }
    layout_ = std::make_shared<storage::FileLayout>(info_->piece_length(), std::move(files));
    picker_.init(info_->total_size(), info_->piece_length());
    picker_.seed_random(random_u64());
    for (u32 pc = 0; pc < info_->num_pieces(); ++pc) {
        u32 pad = layout_->pad_bytes_in_piece(pc);
        if (pad) picker_.set_pad_bytes(pc, pad);
    }
    // File priorities: magnet so= selection, explicit priorities, or all normal.
    size_t nf = info_->files().size();
    if (file_prios_.size() != nf) {
        std::vector<u8> pr(nf, 4);
        if (!file_prios_.empty())
            for (size_t i = 0; i < std::min(nf, file_prios_.size()); ++i) pr[i] = file_prios_[i];
        file_prios_ = std::move(pr);
    }
    for (size_t i = 0; i < nf; ++i)
        if (info_->files()[i].pad) file_prios_[i] = 0;
    compute_piece_priorities();

    storage::StorageParams sp;
    sp.save_path = save_path_;
    sp.layout = layout_;
    sp.file_priorities = file_prios_;
    sp.allocation = session_.cfg().preallocate ? storage::Allocation::full : storage::Allocation::sparse;
    sp.part_file_dir = save_path_;
    sp.v1_hashes = info_->is_v1();
    sp.v2_hashes = info_->is_v2() && !info_->is_v1();
    sp.name_for_partfile = "." + hashes_.id().hex();
    Error err;
    storage_ = session_.disk().add_storage(sp, &err);
    has_storage_ = !err;
    if (err) set_error("Couldn't prepare the download folder: " + err.message(), true);
    start_hash_transfer();  // v2 without piece layers (magnet): fetch them from peers
    dirty_ = true;
}

void Torrent::compute_piece_priorities() {
    if (!info_ || !layout_) return;
    std::vector<u8> prio(info_->num_pieces(), 0);
    for (size_t i = 0; i < info_->files().size(); ++i) {
        u8 fp = i < file_prios_.size() ? file_prios_[i] : 4;
        if (fp == 0 || info_->files()[i].size == 0) continue;
        auto range = layout_->file_piece_range(i);
        for (u32 pc = range.first; pc < range.end && pc < prio.size(); ++pc) prio[pc] = std::max(prio[pc], fp);
    }
    picker_.set_priorities(prio);
}

void Torrent::metadata_round(TimePoint now) {
    if (info_ || !running_) return;
    // Learn the size from any peer that advertises it.
    if (meta_size_ == 0) {
        for (auto& [k, p] : peers_)
            if (p->active() && p->supports_metadata() && p->metadata_size() <= kMaxInfoDictSize) {
                meta_size_ = p->metadata_size();
                meta_.assign(wire::metadata_num_pieces(meta_size_), MetaPiece{});
                break;
            }
        if (meta_size_ == 0) return;
    }
    // One outstanding piece per peer; re-request after 20 s.
    for (size_t i = 0; i < meta_.size(); ++i) {
        MetaPiece& mp = meta_[i];
        if (mp.have) continue;
        if (mp.requested_from && now - mp.requested_at < std::chrono::seconds(20)) continue;
        Peer* best = nullptr;
        for (auto& [k, p] : peers_) {
            if (!p->active() || !p->supports_metadata() || p->metadata_size() != meta_size_) continue;
            bool busy = false;
            for (const auto& other : meta_)
                if (!other.have && other.requested_from == p->key() && now - other.requested_at < std::chrono::seconds(20)) busy = true;
            if (busy || (mp.requested_from == p->key())) continue;
            best = p.get();
            break;
        }
        if (!best) break;
        mp.requested_from = best->key();
        mp.requested_at = now;
        best->request_metadata_piece(static_cast<u32>(i));
    }
}

void Torrent::on_metadata_piece(Peer& p, u32 piece, u64 total, ByteSpan data) {
    if (info_ || meta_size_ == 0 || total != meta_size_ || piece >= meta_.size()) return;
    MetaPiece& mp = meta_[piece];
    if (mp.have) return;
    u64 expected = std::min<u64>(kMetaPiece, meta_size_ - static_cast<u64>(piece) * kMetaPiece);
    if (data.size() != expected) return;
    mp.data.assign(data.begin(), data.end());
    mp.have = true;
    (void)p;
    for (const auto& m : meta_)
        if (!m.have) {
            metadata_round(session_.now());
            return;
        }
    std::string all;
    all.reserve(static_cast<size_t>(meta_size_));
    for (const auto& m : meta_) all.append(reinterpret_cast<const char*>(m.data.data()), m.data.size());
    bool ok = false;
    if (hashes_.v1) ok = crypto::sha1(as_bytes(all)) == *hashes_.v1;
    else if (hashes_.v2) ok = crypto::sha256(as_bytes(all)) == *hashes_.v2;
    if (!ok) {
        MN_WARN("torrent", "{}: metadata hash mismatch, retrying", name_);
        meta_.assign(meta_.size(), MetaPiece{});
        return;
    }
    Error err;
    auto info = TorrentInfo::parse_info_dict(as_bytes(all), err);
    if (!info) {
        set_error("The torrent's metadata is invalid: " + err.message(), false);
        return;
    }
    MN_INFO("torrent", "{}: received metadata ({} bytes, {} files)", info->name(), all.size(), info->files().size());
    // Keep magnet trackers (already in the manager); the info dict has no outer fields.
    init_metadata(info, true);
    meta_.clear();
    session_.on_metadata_received(*this);
    for (auto& [k, peer] : peers_) peer->on_metadata_ready();
    hash_round(session_.now());  // v2: ask for the piece layers right away
    if (needs_check_) start_check(true);
    start_web_seeds();  // magnet ws= (no-op while checking or stopped)
}

void Torrent::on_metadata_reject(Peer& p, u32 piece) {
    if (piece < meta_.size() && meta_[piece].requested_from == p.key()) meta_[piece].requested_from = 0;
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------
void Torrent::set_active(bool active) {
    if (active_ == active) return;
    active_ = active;
    if (active && !user_paused_ && error_.empty()) start_networking();
    else if (!active) stop_networking(false);
    dirty_ = true;
}

void Torrent::start_networking() {
    if (running_ || user_paused_ || !error_.empty()) return;
    if (needs_check_ && info_) {
        start_check(true);
        return;
    }
    running_ = true;
    started_at_ = session_.now();
    if (!info_) metadata_started_ = started_at_;
    trackers_->set_listen_port(session_.listen_port(), session_.now());
    trackers_->set_complete(is_seeding(), session_.now());
    trackers_->start(session_.now());
    if (!private_) session_.lsd_add(handshake_hash());
    next_dht_ = session_.now();
    MN_INFO("torrent", "{}: started", name_);
    start_web_seeds();
}

void Torrent::stop_networking(bool) {
    if (!running_) return;
    running_ = false;
    stop_web_seeds();
    trackers_->stop(session_.now());
    session_.lsd_remove(handshake_hash());
    for (auto& [k, p] : peers_) p->disconnect("torrent stopped");
    sweep_peers();
}

void Torrent::pause() {
    user_paused_ = true;
    force_started_ = false;
    stop_networking(true);
    dirty_ = true;
    session_.queue_changed();
}

void Torrent::resume() {
    user_paused_ = false;
    if (!error_.empty()) {
        error_.clear();
        if (has_storage_) session_.disk().clear_error(storage_);
    }
    retry_count_ = 0;
    dirty_ = true;
    session_.queue_changed();
    if (active_) start_networking();
}

void Torrent::force_start() {
    force_started_ = true;
    resume();
}

void Torrent::reannounce(bool force) {
    last_reannounce_ = session_.now();
    trackers_->force_reannounce(session_.now(), force);
    next_dht_ = session_.now();
    if (!private_) session_.lsd_announce(handshake_hash());
}

void Torrent::start_check(bool full) {
    if (!info_ || !has_storage_ || checking_) return;
    (void)full;
    bool was_running = running_;
    if (was_running) stop_networking(false);
    hash_transfer_on_check();
    checking_ = true;
    check_progress_ = 0;
    needs_check_ = false;
    dirty_ = true;
    auto info = info_;
    auto layout = layout_;
    storage::PieceHashProvider provider = [info, layout](u32 piece) {
        storage::ExpectedPieceHash h;
        if (info->is_v1()) {
            h.has_v1 = true;
            h.v1 = info->piece_hash_v1(piece);
        } else if (info->is_v2()) {
            // Locate the file owning this piece and its layer hash.
            for (size_t i = 0; i < info->files().size(); ++i) {
                const auto& f = info->files()[i];
                if (f.pad || f.size == 0) continue;
                auto r = layout->file_piece_range(i);
                if (piece < r.first || piece >= r.end) continue;
                if (f.size <= info->piece_length()) {
                    h.has_v2 = true;
                    h.v2 = f.pieces_root;
                } else if (const auto* layer = info->piece_layer(i); layer && piece - r.first < layer->size()) {
                    h.has_v2 = true;
                    h.v2 = (*layer)[piece - r.first];
                }
                break;
            }
        }
        return h;
    };
    auto alive = session_.alive_token();
    session_.disk().async_check_files(
        storage_, provider,
        [this, alive](u32 done, u32 total) {
            if (!*alive) return;
            check_progress_ = total ? static_cast<float>(done) / static_cast<float>(total) : 1.f;
            dirty_ = true;
        },
        [this, alive](Error e, Bitfield have) {
            if (!*alive) return;
            checking_ = false;
            if (e) {
                set_error("Checking files failed: " + e.message(), true);
                return;
            }
            for (u32 pc = 0; pc < picker_.num_pieces(); ++pc) picker_.set_have(pc, pc < have.size() && have.get(pc));
            finished_once_ = picker_.num_wanted_left() == 0;
            dirty_ = true;
            MN_INFO("torrent", "{}: check done, {} of {} pieces", name_, picker_.num_have(), picker_.num_pieces());
            session_.queue_changed();
            if (active_ && !user_paused_) start_networking();
        });
}

void Torrent::recheck() {
    if (!info_) return;
    needs_check_ = true;
    start_check(true);
}

void Torrent::remove(bool delete_files, std::function<void()> done) {
    removing_ = true;
    stop_networking(false);
    for (auto& [k, p] : peers_) p->disconnect("removed");
    sweep_peers();
    if (has_storage_) {
        auto& disk = session_.disk();
        storage::StorageId id = storage_;
        has_storage_ = false;
        if (delete_files) {
            disk.async_delete_files(id, [&disk, id, done](Error) { disk.remove_storage(id, [done](Error) {
                if (done) done();
            }); });
        } else {
            disk.remove_storage(id, [done](Error) {
                if (done) done();
            });
        }
    } else if (done) {
        done();
    }
}

void Torrent::set_file_priorities(std::vector<u8> prios) {
    if (!info_) {
        file_prios_ = std::move(prios);
        return;
    }
    prios.resize(info_->files().size(), 4);
    for (size_t i = 0; i < prios.size(); ++i)
        if (info_->files()[i].pad) prios[i] = 0;
    bool was_seeding = is_seeding();
    file_prios_ = prios;
    if (has_storage_) session_.disk().set_file_priorities(storage_, prios);
    compute_piece_priorities();
    for (auto& [k, p] : peers_) p->update_interest();
    if (was_seeding && !is_seeding()) {
        trackers_->set_complete(false, session_.now());
        session_.queue_changed();
    }
    dirty_ = true;
}

// Players need the start of a file (headers, first seconds) and often its end
// (MP4 moov box, MKV cues) before they can play; after that, data in order.
u32 Torrent::stream_head_pieces() const {
    u64 pl = info_ ? std::max<u64>(info_->piece_length(), 1) : 1;
    return static_cast<u32>(std::clamp<u64>((8ull << 20) / pl, 2, 64));
}

void Torrent::stream_file(int index) {
    if (!info_ || index < 0 || static_cast<size_t>(index) >= info_->files().size() || info_->files()[static_cast<size_t>(index)].pad) return;
    std::vector<u8> prios = file_prios_;
    prios.resize(info_->files().size(), 4);
    if (prios[static_cast<size_t>(index)] < 7) {
        prios[static_cast<size_t>(index)] = 7;
        set_file_priorities(std::move(prios));
    }
    stream_file_ = index;
    update_stream();
    if (user_paused_) resume();
    if (!active_) force_start();  // the user is waiting to watch: don't queue it
    for (auto& [k, p] : peers_) p->update_interest();
    dirty_ = true;
}

void Torrent::update_stream() {
    deadlines_.clear();
    if (stream_file_ < 0 || !info_ || !layout_) return;
    auto r = layout_->file_piece_range(static_cast<size_t>(stream_file_));
    u32 first_missing = r.first;
    while (first_missing < r.end && picker_.have(first_missing)) ++first_missing;
    if (first_missing >= r.end && (r.empty() || picker_.have(r.end - 1))) {
        stream_file_ = -1;  // complete
        return;
    }
    u32 head_end = std::min(r.end, r.first + stream_head_pieces());
    if (first_missing < head_end) deadlines_.push_back({first_missing, head_end});
    if (r.end - 1 >= head_end && !picker_.have(r.end - 1)) deadlines_.push_back({r.end - 1, r.end});
    u32 rest = std::max(first_missing, head_end);
    if (rest < r.end - 1) deadlines_.push_back({rest, r.end - 1});
}

void Torrent::set_limits(i64 down, i64 up) {
    down_limit_ = std::max<i64>(0, down);
    up_limit_ = std::max<i64>(0, up);
    session_.limiter_down().set_limit(down_channel_, down_limit_);
    session_.limiter_up().set_limit(up_channel_, up_limit_);
    dirty_ = true;
}

void Torrent::move_storage(const std::string& path) {
    if (!has_storage_ || moving_) {
        save_path_ = path;
        dirty_ = true;
        return;
    }
    moving_ = true;
    dirty_ = true;
    auto alive = session_.alive_token();
    session_.disk().async_move(
        storage_, path, [](u64, u64) {},
        [this, alive, path](Error e) {
            if (!*alive) return;
            moving_ = false;
            if (e) session_.notice(Severity::warning, std::format("Couldn't move “{}”: {}", name_, e.message()), id());
            else save_path_ = path;
            dirty_ = true;
        },
        storage::MovePolicy::fail_if_exists);
}

void Torrent::add_trackers(const std::vector<std::string>& urls, bool auto_added) {
    if (private_ && auto_added) return;
    if (auto_added) {
        trackers_->auto_add(urls, session_.now());
    } else {
        int tier = 0;
        for (const auto& s : trackers_->status()) tier = std::max(tier, s.tier + 1);
        for (const auto& u : urls) trackers_->add_tracker(u, tier++, tracker::TrackerSource::user);
    }
    if (running_) trackers_->force_reannounce(session_.now(), false);
    dirty_ = true;
}

void Torrent::apply_fix(FixKind fix) {
    switch (fix) {
        case FixKind::resume: resume(); break;
        case FixKind::force_start: force_start(); break;
        case FixKind::add_trackers: {
            std::vector<std::string> have;
            for (const auto& s : trackers_->status()) have.push_back(s.url);
            if (auto* pool = session_.tracker_pool()) {
                auto cands = pool->candidates(12, have, static_cast<i64>(std::time(nullptr)));
                add_trackers(cands, true);
                ++boost_rounds_;
                last_boost_ = session_.now();
            }
            reannounce(false);
            break;
        }
        case FixKind::reannounce: reannounce(true); break;
        case FixKind::raise_connection_limit: max_connections_ = std::min(max_connections_ * 2, 1000); break;
        case FixKind::remove_download_limit: set_limits(0, up_limit_); break;
        case FixKind::raise_upload_limit: set_limits(down_limit_, 0); break;
        case FixKind::retry_error: resume(); break;
        case FixKind::recheck: recheck(); break;
        case FixKind::fetch_piece_layers: retry_hash_transfer(); break;
        default: break;
    }
    dirty_ = true;
}

void Torrent::on_settings_changed() {
    const Settings& st = session_.cfg();
    max_connections_ = std::max(max_connections_, st.max_connections_per_torrent);
    upload_slots_ = std::max(2, st.max_uploads_per_torrent);
    trackers_->set_listen_port(session_.listen_port(), session_.now());
}

void Torrent::on_network_changed() {
    peer_list_.set_self(session_.external_ip(), session_.listen_port());
    if (running_) reannounce(true);
}

void Torrent::set_error(std::string msg, bool disk) {
    MN_WARN("torrent", "{}: {}", name_, msg);
    error_ = std::move(msg);
    error_disk_ = disk;
    stop_networking(false);
    // Auto resume: retry transient (disk) errors with backoff.
    if (session_.cfg().auto_retry && disk) {
        static const int backoff[] = {30, 60, 120, 300, 600, 1800};
        retry_at_ = session_.now() + std::chrono::seconds(backoff[std::min(retry_count_, 5)]);
        ++retry_count_;
    }
    dirty_ = true;
    session_.notice(Severity::problem, std::format("“{}” stopped: {}", name_, error_), id());
}

// ---------------------------------------------------------------------------
// Peers
// ---------------------------------------------------------------------------
void Torrent::drop_utp_peers() {
    for (auto& [k, p] : peers_)
        if (p->is_utp()) p->disconnect("network changed", FailReason::reset);
    sweep_peers();
}

void Torrent::drop_peers(std::string_view reason) {
    for (auto& [k, p] : peers_)
        if (!p->closed()) p->disconnect(std::string(reason), FailReason::reset);
    sweep_peers();
}

size_t Torrent::num_peers() const {
    size_t n = 0;
    for (const auto& [k, p] : peers_)
        if (!p->closed()) ++n;
    return n;
}

Peer* Torrent::adopt(std::unique_ptr<Peer> p) {
    Peer* raw = p.get();
    p->attach(this);
    peers_[p->key()] = std::move(p);
    return raw;
}

bool Torrent::on_peer_connected(Peer& p) {
    if (!running_) {
        p.disconnect("torrent not running");
        return false;
    }
    // Duplicate connection to the same address: keep the first.
    for (auto& [k, other] : peers_) {
        if (other.get() == &p || other->closed() || !other->active()) continue;
        if (other->endpoint() == p.endpoint()) {
            p.disconnect("duplicate connection");
            return false;
        }
    }
    if (static_cast<int>(num_peers()) > max_connections_ + 5) {
        p.disconnect("too many connections");
        return false;
    }
    contributors_[p.key()] = p.endpoint();
    if (p.outgoing()) peer_list_.mark_connected(p.endpoint(), session_.now());
    else peer_list_.add(p.endpoint(), PeerSource::incoming, session_.now());
    if (!p.outgoing()) session_.on_incoming_peer(p.endpoint());
    dirty_ = true;
    return true;
}

void Torrent::on_peer_disconnected(Peer& p, FailReason why, bool was_active) {
    TimePoint now = session_.now();
    // A duplicate closed in favour of a live connection to the same address
    // says nothing about that address: keep its entry "connected".
    bool duplicate = false;
    for (const auto& [k, other] : peers_)
        if (other.get() != &p && !other->closed() && other->endpoint() == p.endpoint()) duplicate = true;
    if (p.outgoing() && !duplicate) {
        if (!was_active) {
            peer_list_.mark_failed(p.endpoint(), why, now);
            record_failure(why, now);
        } else {
            peer_list_.mark_disconnected(p.endpoint(), now, p.ever_sent_payload());
        }
    }
    dirty_ = true;
    session_.post_sweep(this);
}

void Torrent::on_connect_failed(const Endpoint& ep, FailReason why) {
    TimePoint now = session_.now();
    peer_list_.mark_failed(ep, why, now);
    record_failure(why, now);
}

void Torrent::record_failure(FailReason why, TimePoint now) {
    fails_.push_back({now, why});
    while (!fails_.empty() && now - fails_.front().at > kFailWindow) fails_.pop_front();
}

void Torrent::sweep_peers() {
    for (auto it = peers_.begin(); it != peers_.end();) {
        if (it->second->closed()) it = peers_.erase(it);
        else ++it;
    }
}

void Torrent::add_peers(const std::vector<Endpoint>& eps, PeerSource src) {
    TimePoint now = session_.now();
    for (const auto& ep : eps) {
        if (session_.ip_blocked(ep.addr)) continue;
        peer_list_.add(ep, src, now);
    }
    dirty_ = true;
}

void Torrent::on_extended_handshake(Peer& p, const wire::ExtendedHandshake& h) {
    if (h.your_ip) session_.vote_external_ip(*h.your_ip, "peer");
    // An incoming peer tells us its listen port: it's connectable there.
    if (!p.outgoing() && h.listen_port && *h.listen_port)
        peer_list_.add(Endpoint(p.endpoint().addr, *h.listen_port), PeerSource::incoming, session_.now(), h.upload_only);
    if (!info_) metadata_round(session_.now());
}

void Torrent::on_pex(Peer& p, const wire::PexMessage& m) {
    (void)p;
    TimePoint now = session_.now();
    for (const auto& a : m.added) {
        if (session_.ip_blocked(a.endpoint.addr)) continue;
        peer_list_.add(a.endpoint, PeerSource::pex, now, (a.flags & wire::pex_flags::seed) != 0,
                       (a.flags & wire::pex_flags::utp) != 0, (a.flags & wire::pex_flags::prefers_encryption) != 0);
    }
}

void Torrent::connect_more(TimePoint now) {
    if (!running_) return;
    int connected = static_cast<int>(num_peers());
    if (connected >= max_connections_) return;
    bool starving = connected < 10;
    int budget = starving ? 8 : 3;
    if (is_seeding()) budget = 1;
    peer_list_.set_seeding(is_seeding());
    while (budget-- > 0 && connected < max_connections_ && session_.can_connect()) {
        auto ep = peer_list_.next_candidate(now);
        if (!ep) break;
        PeerEntry* e = peer_list_.find(*ep);
        peer_list_.mark_attempt(*ep, now);
        attempts_.push_back(now);
        bool encrypt = session_.encryption_policy() != EncryptionPolicy::disabled &&
                       !(e && e->last_fail == FailReason::encryption && session_.encryption_policy() == EncryptionPolicy::prefer);
        if (session_.connect_peer(*this, *ep, e && (e->sources & static_cast<u8>(PeerSource::pex)) ? PeerSource::pex : PeerSource::tracker,
                                  e && e->utp, encrypt))
            ++connected;
    }
    while (!attempts_.empty() && now - attempts_.front() > kFailWindow) attempts_.pop_front();
}

// ---------------------------------------------------------------------------
// Data
// ---------------------------------------------------------------------------
void Torrent::on_block(Peer& p, wire::BlockRef b, ByteSpan data, bool requested) {
    (void)requested;
    if (store_block(p.key(), &p, b, data)) contributors_[p.key()] = p.endpoint();
}

// The data path shared by peers and web seeds: picker, stats, end-game
// cancels, disk write, then hashing when the piece is complete.
bool Torrent::store_block(wire::PeerId who, const Peer* from, wire::BlockRef b, ByteSpan data) {
    if (!info_ || !has_storage_) return false;
    if (data.size() != picker_.block_length(b)) return false;
    auto res = picker_.mark_received(b, who);
    if (res != wire::ReceiveResult::accepted) return false;
    down_.add(data.size());
    total_down_ += data.size();
    last_payload_ = session_.now();
    if (picker_.in_endgame())
        for (auto& [k, other] : peers_)
            if (other.get() != from) other->cancel_block(b);
    Bytes block(data.begin(), data.end());
    auto alive = session_.alive_token();
    session_.disk().async_write(storage_, b.piece, b.block * wire::block_size, std::move(block), [this, alive, b](Error e) {
        if (!*alive || removing_) return;
        if (e) {
            picker_.mark_write_failed(b);
            set_error("Couldn't write to disk: " + e.message(), true);
            return;
        }
        if (picker_.mark_written(b)) on_piece_complete(b.piece);
    });
    return true;
}

void Torrent::on_piece_complete(u32 piece) {
    auto alive = session_.alive_token();
    session_.disk().async_hash_piece(storage_, piece, [this, alive, piece](Error e, Hash20 v1, std::vector<Hash32> v2) {
        if (!*alive) return;
        on_hash_result(piece, e, v1, v2);
    });
}

void Torrent::on_hash_result(u32 piece, Error err, const Hash20& v1, const std::vector<Hash32>& v2) {
    if (!info_) return;
    if (err) {
        set_error("Couldn't read back a piece: " + err.message(), true);
        return;
    }
    bool ok = true;
    if (info_->is_v1()) {
        ok = v1 == info_->piece_hash_v1(piece);
    } else if (info_->is_v2()) {
        ok = false;
        for (size_t i = 0; i < info_->files().size(); ++i) {
            const auto& f = info_->files()[i];
            if (f.pad || f.size == 0) continue;
            auto r = layout_->file_piece_range(i);
            if (piece < r.first || piece >= r.end) continue;
            if (f.size <= info_->piece_length()) ok = storage::merkle::file_root(v2) == f.pieces_root;
            else if (const auto* layer = known_piece_layer(i))
                ok = piece - r.first < layer->size() &&
                     storage::merkle::piece_root(v2, f.size, info_->piece_length()) == (*layer)[piece - r.first];
            else if (defer_v2_verdict(piece, i, v2))
                return;  // the file's piece layer is still being fetched: verified when it arrives
            break;
        }
    }
    apply_hash_verdict(piece, ok);
}

void Torrent::apply_hash_verdict(u32 piece, bool ok) {
    if (ok) {
        picker_.piece_passed(piece);
        for (auto& [k, p] : peers_) {
            p->send_have(piece);
            p->update_interest();
        }
        dirty_ = true;
        if (picker_.num_wanted_left() == 0) on_finished();
    } else {
        std::vector<wire::PeerId> who;
        picker_.piece_failed(piece, &who);
        web_seeds_hash_failed(piece, who);  // web seeds back off; they're never banned by IP
        session_.disk().clear_piece(storage_, piece);
        failed_bytes_ += info_->piece_size(piece);
        for (auto id : who) {
            auto it = contributors_.find(id);
            if (it == contributors_.end()) continue;
            peer_list_.mark_hashfail(it->second);
            if (PeerEntry* e = peer_list_.find(it->second); e && e->banned) {
                ++peers_banned_;
                for (auto& [k, p] : peers_)
                    if (p->endpoint() == it->second) p->disconnect("sent corrupt data (banned)", FailReason::protocol);
            }
        }
        MN_WARN("torrent", "{}: piece {} failed its hash check", name_, piece);
    }
}

void Torrent::on_finished() {
    if (finished_once_) return;
    finished_once_ = true;
    completed_time_ = static_cast<i64>(std::time(nullptr));
    trackers_->set_complete(true, session_.now());
    for (auto& [k, p] : peers_) p->update_interest();
    if (has_storage_) session_.disk().release_files(storage_);
    session_.notice(Severity::good, std::format("Finished “{}”", name_), id());
    session_.queue_changed();
    // Move out of the incomplete folder when configured.
    const Settings& st = session_.cfg();
    if (st.use_incomplete_dir && !st.download_dir.empty() && save_path_ != st.download_dir) move_storage(st.download_dir);
    dirty_ = true;
}

void Torrent::read_block(u32 piece, u32 begin, u32 len, std::function<void(Error, Bytes)> cb) {
    if (!has_storage_) {
        cb(Error(Errc::aborted), {});
        return;
    }
    session_.disk().async_read(storage_, piece, begin, len, std::move(cb));
}

void Torrent::count_upload(u64 n) {
    up_.add(n);
    total_up_ += n;
}

// ---------------------------------------------------------------------------
// Periodic work
// ---------------------------------------------------------------------------
bool Torrent::stalled(TimePoint now) const {
    if (!running_ || !info_ || is_seeding()) return false;
    if (now - started_at_ < std::chrono::minutes(5)) return false;
    return last_payload_ == TimePoint{} || now - last_payload_ > std::chrono::minutes(5);
}

void Torrent::choke_round(TimePoint now) {
    std::vector<policy::ChokeCandidate> cands;
    for (auto& [k, p] : peers_) {
        if (!p->active() || p->closed()) continue;
        policy::ChokeCandidate c;
        c.key = static_cast<u32>(k & 0xFFFFFFFF);
        c.interested = p->peer_interested();
        c.unchoked = !p->am_choking();
        c.rate_from_them = p->down_rate();
        c.rate_to_them = p->up_rate();
        c.seconds_connected = p->seconds_connected(now);
        c.seconds_since_unchoke = p->seconds_since_unchoked(now);
        c.their_progress = p->progress();
        c.is_seed = p->is_seed() || p->upload_only();
        cands.push_back(c);
    }
    double up = up_.smooth();
    int interested = 0;
    for (const auto& c : cands) interested += c.interested ? 1 : 0;
    i64 up_cap = up_limit_ > 0 ? up_limit_ : session_.effective_up_limit();
    upload_slots_ = policy::auto_upload_slots(upload_slots_, up, up_cap, interested);
    policy::ChokeOptions o;
    o.slots = std::max(upload_slots_, session_.cfg().max_uploads_per_torrent / 2);
    o.seeding = is_seeding();
    o.rotate_optimistic = now - last_optimistic_ >= kOptimisticInterval;
    o.current_optimistic = static_cast<u32>(optimistic_ & 0xFFFFFFFF);
    o.random_seed = random_u64();
    if (o.rotate_optimistic) last_optimistic_ = now;
    auto res = policy::decide_unchokes(cands, o);
    optimistic_ = res.optimistic;
    for (auto& [k, p] : peers_) {
        if (!p->active() || p->closed()) continue;
        u32 key = static_cast<u32>(k & 0xFFFFFFFF);
        bool unchoke = std::find(res.unchoke.begin(), res.unchoke.end(), key) != res.unchoke.end();
        p->set_optimistic(key == res.optimistic);
        p->set_choked(!unchoke);
    }
}

void Torrent::pex_round(TimePoint now) {
    (void)now;
    if (private_ || !session_.cfg().enable_pex) return;
    wire::PexMessage msg;
    for (auto& [k, p] : peers_) {
        if (!p->active() || p->closed() || !p->outgoing()) continue;
        wire::PexPeer pp;
        pp.endpoint = p->endpoint();
        pp.flags = wire::pex_flags::reachable;
        if (p->is_seed()) pp.flags |= wire::pex_flags::seed;
        if (p->is_utp()) pp.flags |= wire::pex_flags::utp;
        if (p->encrypted()) pp.flags |= wire::pex_flags::prefers_encryption;
        msg.added.push_back(pp);
        if (msg.added.size() >= 50) break;
    }
    for (auto& [k, p] : peers_) {
        if (!p->active() || p->closed()) continue;
        wire::PexMessage m;
        for (const auto& a : msg.added)
            if (!(a.endpoint == p->endpoint())) m.added.push_back(a);
        p->send_pex(m);
    }
}

void Torrent::tick(TimePoint now) {
    sweep_peers();
    downloading_peers_ = 0;
    for (const auto& [k, p] : peers_)
        if (!p->closed() && p->active() && p->am_interested() && !p->peer_choking()) ++downloading_peers_;
    down_.tick();
    up_.tick();
    down_hist_.push(static_cast<float>(down_.smooth()));
    up_hist_.push(static_cast<float>(up_.smooth()));
    peak_rate_ = std::max(peak_rate_ * 0.999, down_.smooth());
    if (running_) {
        ++active_seconds_;
        if (is_seeding()) ++seeding_seconds_;
    }
    trackers_->tick(now);
    if (stream_file_ >= 0) update_stream();

    // Auto resume: retry after transient errors.
    if (!error_.empty() && retry_at_ != TimePoint{} && now >= retry_at_ && !user_paused_) {
        retry_at_ = {};
        error_.clear();
        if (has_storage_) session_.disk().clear_error(storage_);
        if (active_) start_networking();
        dirty_ = true;
    }
    if (!running_) return;

    for (auto& [k, p] : peers_) p->tick(now);
    for (auto& w : web_seed_conns_) w->tick(now);
    connect_more(now);
    if (!info_) metadata_round(now);
    hash_round(now);  // BEP 52 piece layers (no-op unless some are missing)
    if (now - last_choke_ >= kChokeInterval) {
        last_choke_ = now;
        choke_round(now);
    }
    if (now - last_pex_ >= kPexInterval) {
        last_pex_ = now;
        pex_round(now);
    }
    // DHT: every 15 minutes, every 5 when starving.
    bool starving = num_peers() < 10 && wants_download();
    trackers_->set_starving(starving, now);
    if (!private_ && session_.dht_enabled() && now >= next_dht_) {
        last_dht_ = now;
        next_dht_ = now + (starving ? std::chrono::minutes(5) : std::chrono::minutes(15));
        session_.dht_get_peers(*this, handshake_hash(), is_seeding());
    }
    // Swarm Boost
    if (session_.cfg().auto_trackers && !private_) {
        policy::BoostFacts bf;
        bf.is_private = private_;
        bf.downloading = wants_download();
        bf.has_metadata = info_ != nullptr;
        bf.seconds_active = secs(now - started_at_);
        bf.peers_known = static_cast<int>(peer_list_.size());
        bf.peers_connected = static_cast<int>(num_peers());
        bf.connect_candidates = peer_list_.count_candidates(now);
        auto sum = trackers_->summary();
        bf.trackers_total = sum.total;
        bf.trackers_working = sum.working;
        bf.down_rate = down_.smooth();
        if (info_) {
            auto un = picker_.unavailable();
            bool seeds = false;
            for (auto& [k, p] : peers_)
                if (p->active() && p->is_seed()) seeds = true;
            bf.seeds_missing = un.bytes > 0 && !seeds;
        }
        bf.seconds_since_boost = last_boost_ == TimePoint{} ? -1 : secs(now - last_boost_);
        bf.seconds_since_reannounce = last_reannounce_ == TimePoint{} ? (1 << 30) : secs(now - last_reannounce_);
        bf.seconds_since_dht_lookup = last_dht_ == TimePoint{} ? (1 << 30) : secs(now - last_dht_);
        bf.boost_rounds = boost_rounds_;
        auto act = policy::decide_boost(bf, true);
        if (act.add_trackers) {
            std::vector<std::string> have;
            for (const auto& s : trackers_->status()) have.push_back(s.url);
            if (auto* pool = session_.tracker_pool()) {
                auto cands = pool->candidates(static_cast<size_t>(act.tracker_count), have, static_cast<i64>(std::time(nullptr)));
                if (!cands.empty()) {
                    trackers_->auto_add(cands, now);
                    MN_INFO("boost", "{}: added {} trackers", name_, cands.size());
                }
            }
            ++boost_rounds_;
            last_boost_ = now;
            dirty_ = true;
        }
        if (act.reannounce) {
            last_reannounce_ = now;
            trackers_->force_reannounce(now, false);
        }
        if (act.dht_lookup) next_dht_ = now;
        if (act.raise_connection_limit) max_connections_ = std::min(session_.cfg().max_connections_per_torrent * 2, 400);
    }
    // Seeding goals
    const Settings& st = session_.cfg();
    if (is_seeding() && !seed_goal_reached_) {
        double ratio = total_down_ ? static_cast<double>(total_up_) / static_cast<double>(total_down_) : 0;
        bool ratio_hit = st.ratio_limit > 0 && ratio >= st.ratio_limit;
        bool time_hit = st.seed_minutes_limit > 0 && seeding_seconds_ >= st.seed_minutes_limit * 60;
        if (ratio_hit || time_hit) {
            seed_goal_reached_ = true;
            session_.on_seed_goal(*this);
        }
    }
    dirty_ = true;
}

// ---------------------------------------------------------------------------
// Snapshot
// ---------------------------------------------------------------------------
Activity Torrent::activity() const {
    if (!error_.empty()) return Activity::error;
    if (moving_) return Activity::moving;
    if (checking_) return Activity::checking;
    if (user_paused_) return Activity::paused;
    if (!running_) return is_seeding() ? Activity::finished : Activity::queued;
    if (!info_) return Activity::metadata;
    if (is_seeding()) return seed_goal_reached_ ? Activity::finished : Activity::seeding;
    return Activity::downloading;
}

SwarmFacts Torrent::facts(TimePoint now) const {
    SwarmFacts f;
    f.activity = activity();
    f.is_private = private_;
    f.has_metadata = info_ != nullptr;
    f.progress = info_ && picker_.num_wanted_total() ? static_cast<float>(picker_.num_wanted_total() - picker_.num_wanted_left()) /
                                                       static_cast<float>(picker_.num_wanted_total())
                                                     : 0.f;
    if (info_ && picker_.num_wanted_left() == 0) f.progress = 1.f;
    f.check_progress = check_progress_;
    f.seconds_active = running_ ? secs(now - started_at_) : 0;
    f.seconds_since_payload = last_payload_ == TimePoint{} ? -1 : secs(now - last_payload_);
    f.seconds_fetching_metadata = !info_ && running_ ? secs(now - metadata_started_) : 0;
    f.error = error_;
    f.error_is_disk = error_disk_;
    f.queue_position = queue_position_;
    f.down_rate = down_.smooth();
    f.up_rate = up_.smooth();
    f.down_rate_peak_recent = peak_rate_;
    i64 gd = session_.effective_down_limit(), gu = session_.effective_up_limit();
    f.down_limit = down_limit_ > 0 && (gd == 0 || down_limit_ < gd) ? down_limit_ : gd;
    f.down_limit_is_global = !(down_limit_ > 0 && (gd == 0 || down_limit_ < gd));
    f.up_limit = up_limit_ > 0 && (gu == 0 || up_limit_ < gu) ? up_limit_ : gu;
    f.alt_speed_active = session_.cfg().alt_speed;
    f.peers_waiting_down_quota = session_.limiter_down().waiting_on(down_channel_) + session_.limiter_down().waiting_on(session_.global_down());
    f.peers_waiting_up_quota = session_.limiter_up().waiting_on(up_channel_) + session_.limiter_up().waiting_on(session_.global_up());

    auto sum = trackers_->summary();
    f.trackers_total = sum.enabled;
    f.trackers_working = sum.working;
    f.trackers_failing = sum.failing;
    for (const auto& s : trackers_->status())
        if ((s.state == tracker::TrackerState::error || s.state == tracker::TrackerState::timed_out) && !s.message.empty()) {
            f.tracker_error_sample = s.message;
            break;
        }
    f.swarm_seeds = static_cast<int>(sum.best_seeds);
    f.swarm_leechers = static_cast<int>(sum.best_leechers);
    f.dht_enabled = !private_ && session_.dht_enabled();
    f.dht_nodes = session_.dht_nodes();
    f.pex_enabled = !private_ && session_.cfg().enable_pex;
    f.lsd_enabled = !private_ && session_.cfg().enable_lsd;
    f.peers_known = static_cast<int>(peer_list_.size());
    f.connect_candidates = peer_list_.count_candidates(now);
    f.sources_tracker = peer_list_.from(PeerSource::tracker);
    f.sources_dht = peer_list_.from(PeerSource::dht);
    f.sources_pex = peer_list_.from(PeerSource::pex);
    f.sources_lsd = peer_list_.from(PeerSource::lsd);
    f.sources_incoming = peer_list_.from(PeerSource::incoming);
    web_seed_facts(f);
    hash_transfer_facts(f, now);
    f.auto_trackers_added = boost_rounds_ > 0;

    f.connect_attempts = static_cast<int>(attempts_.size());
    for (const auto& fl : fails_) {
        switch (fl.why) {
            case FailReason::timeout: ++f.connect_timeouts; break;
            case FailReason::refused: ++f.connect_refused; break;
            case FailReason::handshake: ++f.handshake_failures; break;
            case FailReason::encryption:
                // Only "required" encryption actually drops peers; in "prefer"
                // mode they're retried without it.
                if (session_.encryption_policy() == EncryptionPolicy::require) ++f.encryption_mismatch;
                else ++f.handshake_failures;
                break;
            default: ++f.connect_other_failures; break;
        }
    }
    f.connection_limit = max_connections_;
    f.global_connection_limit_hit = session_.connections_full();
    for (const auto& [k, p] : peers_) {
        if (!p->active() || p->closed()) continue;
        ++f.peers_connected;
        if (p->is_seed()) ++f.seeds_connected;
        bool needed = info_ && picker_.is_interesting(p->is_seed() ? nullptr : &p->has());
        if (needed) {
            ++f.peers_with_needed;
            if (!p->peer_choking()) ++f.peers_unchoking_us;
        }
        if (p->down_rate() > 256) ++f.peers_sending;
        if (p->snubbed()) ++f.peers_snubbed;
        if (p->peer_interested()) ++f.peers_interested_in_us;
        if (!p->am_choking()) ++f.peers_we_unchoke;
    }
    if (info_) {
        f.bytes_remaining = picker_.wanted_bytes_left();
        auto un = picker_.unavailable();
        f.bytes_unavailable = un.bytes;
        f.distributed_copies = static_cast<float>(picker_.distributed_copies());
    }
    session_.fill_session_facts(f);
    f.hash_failed_bytes = failed_bytes_;
    f.peers_banned = peers_banned_;
    return f;
}

TorrentRow Torrent::row(TimePoint now) const {
    TorrentRow r;
    r.id = id();
    r.name = name_;
    r.activity = activity();
    r.user_paused = user_paused_;
    r.has_metadata = info_ != nullptr;
    r.is_private = private_;
    r.sequential = sequential_;
    r.force_started = force_started_;
    r.check_progress = check_progress_;
    if (info_) {
        u64 wanted = 0;
        for (size_t i = 0; i < info_->files().size(); ++i)
            if (!info_->files()[i].pad && (i >= file_prios_.size() || file_prios_[i] > 0)) wanted += info_->files()[i].size;
        u64 left = std::min(wanted, picker_.wanted_bytes_left());
        r.size = wanted;
        r.done = wanted - left;
        r.total_size = info_->content_size();
        r.progress = wanted ? static_cast<float>(static_cast<double>(r.done) / static_cast<double>(wanted)) : 1.f;
    }
    r.down_rate = down_.smooth();
    r.up_rate = up_.smooth();
    r.eta = r.down_rate > 0 && r.size > r.done ? static_cast<i64>(static_cast<double>(r.size - r.done) / r.down_rate) : -1;
    r.downloaded_total = total_down_;
    r.uploaded_total = total_up_;
    r.ratio = total_down_ ? static_cast<double>(total_up_) / static_cast<double>(total_down_) : 0;
    for (const auto& [k, p] : peers_) {
        if (!p->active() || p->closed()) continue;
        if (p->is_seed()) ++r.seeds;
        else ++r.peers;
    }
    auto sum = trackers_->summary();
    r.swarm_seeds = static_cast<int>(sum.best_seeds);
    r.swarm_peers = static_cast<int>(sum.best_leechers);
    r.availability = info_ ? static_cast<float>(picker_.distributed_copies()) : -1.f;
    r.queue_position = queue_position_;
    r.added_time = added_time_;
    r.completed_time = completed_time_;
    r.save_path = save_path_;
    r.category = category_;
    r.error = error_;
    r.health = diagnose(facts(now));
    r.rate_history = down_hist_.values(60);
    return r;
}

TorrentDetail Torrent::detail(TimePoint now) const {
    (void)now;
    TorrentDetail d;
    d.id = id();
    if (hashes_.v1) d.info_hash_v1 = hashes_.v1->hex();
    if (hashes_.v2) d.info_hash_v2 = hashes_.v2->hex();
    d.magnet = "magnet:?xt=urn:btih:" + handshake_hash().hex();
    d.save_path = save_path_;
    d.web_seeds = web_seeds_;
    d.down_history = down_hist_.values();
    d.up_history = up_hist_.values();
    if (info_) {
        d.comment = info_->comment();
        d.created_by = info_->created_by();
        d.creation_date = info_->creation_date();
        d.piece_length = info_->piece_length();
        d.num_pieces = info_->num_pieces();
        d.pieces_have = picker_.num_have();
        // Files with progress.
        std::vector<SafetyFile> sf;
        for (size_t i = 0; i < info_->files().size(); ++i) {
            const auto& f = info_->files()[i];
            if (f.pad) continue;
            FileRow fr;
            fr.index = static_cast<int>(i);
            fr.path = f.path;
            fr.size = f.size;
            fr.priority = i < file_prios_.size() ? file_prios_[i] : 4;
            fr.media = is_media_path(f.path);
            if (static_cast<int>(i) == stream_file_ && f.size > 0) {
                fr.streaming = true;
                auto sr = layout_->file_piece_range(i);
                u32 head_end = std::min(sr.end, sr.first + stream_head_pieces());
                u32 need = 0, got = 0;
                for (u32 pc = sr.first; pc < head_end; ++pc, ++need) got += picker_.have(pc) ? 1 : 0;
                if (sr.end - 1 >= head_end) {
                    ++need;
                    got += picker_.have(sr.end - 1) ? 1 : 0;
                }
                fr.stream_buffer = need ? static_cast<float>(got) / static_cast<float>(need) : 1.f;
            }
            if (f.size > 0) {
                auto range = layout_->file_piece_range(i);
                u64 have = 0;
                for (u32 pc = range.first; pc < range.end; ++pc) {
                    if (!picker_.have(pc)) continue;
                    u64 ps = static_cast<u64>(pc) * info_->piece_length(), pe = ps + info_->piece_size(pc);
                    u64 fs_ = f.offset, fe = f.offset + f.size;
                    u64 a = std::max(ps, fs_), b = std::min(pe, fe);
                    if (b > a) have += b - a;
                }
                fr.progress = static_cast<float>(static_cast<double>(have) / static_cast<double>(f.size));
            } else {
                fr.progress = 1.f;
            }
            d.files.push_back(std::move(fr));
            sf.push_back({f.path, f.size});
        }
        d.safety = scan_files(name_, sf);
        // Piece map, downsampled.
        std::vector<wire::PieceStatus> st;
        picker_.piece_map(st);
        size_t cells = std::min<size_t>(st.size(), 2048);
        d.piece_map.resize(cells);
        for (size_t c = 0; c < cells; ++c) {
            size_t a = c * st.size() / cells, b = std::max(a + 1, (c + 1) * st.size() / cells);
            int counts[5] = {};
            for (size_t i = a; i < b; ++i) {
                switch (st[i]) {
                    case wire::PieceStatus::have: ++counts[4]; break;
                    case wire::PieceStatus::hashing:
                    case wire::PieceStatus::partial: ++counts[3]; break;
                    case wire::PieceStatus::requested: ++counts[2]; break;
                    case wire::PieceStatus::unavailable: ++counts[1]; break;
                    default: ++counts[0]; break;
                }
            }
            int best = 0;
            for (int k = 1; k < 5; ++k)
                if (counts[k] > counts[best]) best = k;
            d.piece_map[c] = static_cast<PieceState>(best);
        }
    }
    for (const auto& [k, p] : peers_) {
        if (!p->active() || p->closed()) continue;
        PeerRow pr;
        pr.address = p->endpoint().to_string();
        pr.client = p->client().empty() ? std::string("Unknown client") : p->client();
        pr.progress = p->progress();
        pr.down_rate = p->down_rate();
        pr.up_rate = p->up_rate();
        pr.downloaded = p->downloaded();
        pr.uploaded = p->uploaded();
        pr.incoming = !p->outgoing();
        pr.utp = p->is_utp();
        pr.encrypted = p->encrypted();
        pr.seed = p->is_seed();
        pr.they_choke_us = p->peer_choking();
        pr.we_interested = p->am_interested();
        pr.they_interested = p->peer_interested();
        pr.we_choke_them = p->am_choking();
        pr.snubbed = p->snubbed();
        pr.optimistic = p->optimistic();
        switch (p->source()) {
            case PeerSource::dht: pr.source = "DHT"; break;
            case PeerSource::pex: pr.source = "PEX"; break;
            case PeerSource::lsd: pr.source = "LSD"; break;
            case PeerSource::incoming: pr.source = "Incoming"; break;
            default: pr.source = "Tracker"; break;
        }
        if (!p->outgoing()) pr.source = "Incoming";
        pr.rtt_ms = p->rtt_ms();
        pr.requests_out = static_cast<int>(p->requests_out());
        pr.state = describe_peer_state(pr);
        d.peers.push_back(std::move(pr));
    }
    web_seed_rows(d, now);
    std::sort(d.peers.begin(), d.peers.end(), [](const PeerRow& a, const PeerRow& b) { return a.down_rate + a.up_rate > b.down_rate + b.up_rate; });
    for (const auto& s : trackers_->status()) {
        TrackerRow tr;
        tr.url = s.url;
        tr.tier = s.tier;
        switch (s.state) {
            case tracker::TrackerState::working: tr.state = TrackerState::working; break;
            case tracker::TrackerState::warning: tr.state = TrackerState::warning; break;
            case tracker::TrackerState::updating: tr.state = TrackerState::updating; break;
            case tracker::TrackerState::error:
            case tracker::TrackerState::timed_out: tr.state = TrackerState::error; break;
            case tracker::TrackerState::disabled: tr.state = TrackerState::disabled; break;
            default: tr.state = TrackerState::not_contacted; break;
        }
        tr.message = s.message;
        tr.seeds = static_cast<int>(s.seeds);
        tr.leechers = static_cast<int>(s.leechers);
        tr.downloaded = static_cast<int>(s.downloaded);
        tr.peers_last = static_cast<int>(std::max<i64>(0, s.peers_returned_last));
        if (s.next_announce) tr.next_announce_in = std::max<i64>(0, secs(*s.next_announce - session_.now()));
        tr.auto_added = s.source == tracker::TrackerSource::auto_added;
        tr.user_added = s.source == tracker::TrackerSource::user;
        d.trackers.push_back(std::move(tr));
    }
    d.from_tracker = peer_list_.from(PeerSource::tracker);
    d.from_dht = peer_list_.from(PeerSource::dht);
    d.from_pex = peer_list_.from(PeerSource::pex);
    d.from_lsd = peer_list_.from(PeerSource::lsd);
    d.from_incoming = peer_list_.from(PeerSource::incoming);
    d.connect_attempts = static_cast<int>(attempts_.size());
    d.connect_failures = static_cast<int>(fails_.size());
    d.wasted_bytes = failed_bytes_;
    d.active_seconds = active_seconds_;
    d.seeding_seconds = seeding_seconds_;
    return d;
}

ResumeData Torrent::resume_data() const {
    ResumeData r;
    r.hashes = hashes_;
    r.name = name_;
    r.magnet_name = info_ ? std::string() : meta_name_;
    r.save_path = save_path_;
    r.added_time = added_time_;
    r.completed_time = completed_time_;
    r.active_seconds = active_seconds_;
    r.seeding_seconds = seeding_seconds_;
    r.uploaded = total_up_;
    r.downloaded = total_down_;
    if (info_) r.have = picker_.have_bitfield();
    r.file_priorities = file_prios_;
    if (info_) {
        for (const auto& f : info_->files()) {
            auto sz = f.pad ? std::optional<u64>(0) : fs::file_size(fs::join(save_path_, f.path));
            r.file_stamps.emplace_back(sz ? *sz : 0, 0);
        }
    }
    for (const auto& s : trackers_->status()) {
        ResumeTracker t;
        t.url = s.url;
        t.tier = s.tier;
        t.auto_added = s.source == tracker::TrackerSource::auto_added;
        t.user_added = s.source == tracker::TrackerSource::user;
        r.trackers.push_back(std::move(t));
    }
    r.web_seeds = web_seeds_;
    r.peers = peer_list_.good_peers(100);
    r.user_paused = user_paused_;
    r.force_started = force_started_;
    r.sequential = sequential_;
    r.queue_position = queue_position_;
    r.down_limit = down_limit_;
    r.up_limit = up_limit_;
    r.max_connections = max_connections_;
    r.category = category_;
    r.boost_rounds = boost_rounds_;
    r.seed_goal_reached = seed_goal_reached_;
    return r;
}

std::string Torrent::file_path(int index) const {
    if (!info_ || index < 0 || static_cast<size_t>(index) >= info_->files().size()) return {};
    return fs::join(save_path_, info_->files()[static_cast<size_t>(index)].path);
}

}  // namespace mn::engine
