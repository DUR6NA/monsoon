#include <algorithm>
#include <cstring>

#include "base/fs.hpp"
#include "base/log.hpp"
#include "base/thread_pool.hpp"
#include "storage/disk_io_impl.hpp"
#include "storage/file_io.hpp"

namespace mn::storage {

using namespace detail;

namespace {

u64 piece_key(StorageId s, u32 p) { return (static_cast<u64>(s) << 32) | p; }

constexpr u32 kMaxRun = 8u << 20;          // largest coalesced write
constexpr u32 kHashChunk = 4u << 20;       // hashing step between lock re-checks
const u8 kZeros[64 * 1024] = {};

u64 effective_cache(const DiskIoConfig& cfg) {
    u64 limit = cfg.cache_size;
    u64 phys = physical_memory();
    if (phys > 0) limit = std::min(limit, std::max<u64>(16ull << 20, phys / 8));
    return std::max<u64>(limit, 4ull << 20);
}

size_t pick_threads(const DiskIoConfig& cfg) {
    if (cfg.threads > 0) return cfg.threads;
    size_t hw = std::thread::hardware_concurrency();
    return std::clamp<size_t>(hw == 0 ? 2 : hw, 2, 8);
}

i64 slot_of(TimePoint t) { return to_ms(t.time_since_epoch()) / 100; }

}  // namespace

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

namespace detail {

void HashState::feed(ByteSpan d, bool v1, bool v2_on, u32 v2_len) {
    if (v1) sha1.update(d);
    if (v2_on && cursor < v2_len) {
        ByteSpan part = d.first(std::min<size_t>(d.size(), v2_len - cursor));
        while (!part.empty()) {
            size_t take = std::min<size_t>(part.size(), kBlockSize - blk_fill);
            blk.update(part.first(take));
            blk_fill += static_cast<u32>(take);
            part = part.subspan(take);
            if (blk_fill == kBlockSize) {
                v2.push_back(blk.finish());
                blk.reset();
                blk_fill = 0;
            }
        }
    }
    cursor += static_cast<u32>(d.size());
}

void RateWindow::add(u64 v, TimePoint now) {
    const i64 s = slot_of(now);
    const size_t i = static_cast<size_t>(s % static_cast<i64>(kBuckets));
    std::lock_guard lk(mu_);
    if (slot_[i] != s) {
        slot_[i] = s;
        val_[i] = 0;
    }
    val_[i] += v;
}

u64 RateWindow::sum(TimePoint now) const {
    const i64 s = slot_of(now);
    u64 total = 0;
    std::lock_guard lk(mu_);
    for (size_t i = 0; i < kBuckets; ++i)
        if (slot_[i] <= s && s - slot_[i] < static_cast<i64>(kBuckets)) total += val_[i];
    return total;
}

void LatencyWindow::add(Duration d, TimePoint now) {
    const i64 us = std::chrono::duration_cast<Micros>(d).count();
    const u32 v = static_cast<u32>(std::clamp<i64>(us, 0, 0xFFFFFFFF));
    std::lock_guard lk(mu_);
    if (ring_.size() < kMax) {
        ring_.emplace_back(now, v);
    } else {
        ring_[next_] = {now, v};
        next_ = (next_ + 1) % kMax;
    }
}

void LatencyWindow::summarize(TimePoint now, double& avg_ms, double& p95_ms) const {
    std::vector<u32> v;
    {
        std::lock_guard lk(mu_);
        v.reserve(ring_.size());
        for (const auto& [t, us] : ring_)
            if (now - t <= Seconds(5)) v.push_back(us);
    }
    avg_ms = p95_ms = 0;
    if (v.empty()) return;
    double sum = 0;
    for (u32 x : v) sum += x;
    avg_ms = sum / static_cast<double>(v.size()) / 1000.0;
    size_t k = (v.size() * 95) / 100;
    if (k >= v.size()) k = v.size() - 1;
    std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(k), v.end());
    p95_ms = v[k] / 1000.0;
}

bool ReadCache::get(StorageId s, u32 piece, u32 chunk, u32 off_in_chunk, MutByteSpan out) {
    std::lock_guard lk(mu_);
    auto it = map_.find(Key{s, piece, chunk});
    if (it == map_.end()) return false;
    const Bytes& d = it->second.data;
    if (off_in_chunk > d.size() || out.size() > d.size() - off_in_chunk) return false;
    std::memcpy(out.data(), d.data() + off_in_chunk, out.size());
    lru_.splice(lru_.begin(), lru_, it->second.lru);
    return true;
}

ReadCache::Gen ReadCache::generation(StorageId s, u32 piece) const {
    std::lock_guard lk(mu_);
    auto it = piece_gen_.find(piece_key(s, piece));
    return Gen{epoch_, it == piece_gen_.end() ? 0 : it->second};
}

void ReadCache::put(StorageId s, u32 piece, u32 chunk, Bytes data, Gen g) {
    if (budget_ == 0 || data.size() > budget_) return;
    std::lock_guard lk(mu_);
    auto git = piece_gen_.find(piece_key(s, piece));
    if (Gen{epoch_, git == piece_gen_.end() ? 0 : git->second} != g) return;  // written meanwhile
    Key k{s, piece, chunk};
    auto it = map_.find(k);
    if (it != map_.end()) {
        bytes_ -= it->second.data.size();
        lru_.erase(it->second.lru);
        map_.erase(it);
    }
    bytes_ += data.size();
    lru_.push_front(k);
    map_.emplace(k, Entry{std::move(data), lru_.begin()});
    while (bytes_ > budget_ && !lru_.empty()) {
        auto vit = map_.find(lru_.back());
        lru_.pop_back();
        if (vit != map_.end()) {
            bytes_ -= vit->second.data.size();
            map_.erase(vit);
        }
    }
}

void ReadCache::invalidate_piece(StorageId s, u32 piece) {
    std::lock_guard lk(mu_);
    if (piece_gen_.size() > 65536) {
        piece_gen_.clear();
        ++epoch_;
    }
    ++piece_gen_[piece_key(s, piece)];
    for (auto it = map_.lower_bound(Key{s, piece, 0}); it != map_.end() && std::get<0>(it->first) == s &&
                                                        std::get<1>(it->first) == piece;) {
        bytes_ -= it->second.data.size();
        lru_.erase(it->second.lru);
        it = map_.erase(it);
    }
}

void ReadCache::invalidate_storage(StorageId s) {
    std::lock_guard lk(mu_);
    ++epoch_;
    for (auto it = map_.lower_bound(Key{s, 0, 0}); it != map_.end() && std::get<0>(it->first) == s;) {
        bytes_ -= it->second.data.size();
        lru_.erase(it->second.lru);
        it = map_.erase(it);
    }
}

u64 ReadCache::bytes() const {
    std::lock_guard lk(mu_);
    return bytes_;
}

}  // namespace detail

// ---------------------------------------------------------------------------
// Impl: setup, callbacks, scheduler
// ---------------------------------------------------------------------------

DiskIo::Impl::Impl(DiskIoConfig cfg, Post post)
    : cfg_(cfg),
      post_(std::move(post)),
      alive_(std::make_shared<std::atomic<bool>>(true)),
      nthreads_(pick_threads(cfg)),
      cache_limit_(effective_cache(cfg)),
      pool_(cfg.max_open_files),
      rcache_(cache_limit_ * std::min<u32>(cfg.read_cache_percent, 90) / 100) {
    write_budget_ = std::max<u64>(cache_limit_ - rcache_.budget(), 2ull << 20);
    flush_mark_ = write_budget_ / 2;
    low_mark_ = write_budget_ * 3 / 8;
    throttle_mark_ = write_budget_ * 7 / 8;
    if (cfg_.read_ahead < kBlockSize) cfg_.read_ahead = kBlockSize;
}

void DiskIo::Impl::start() {
    workers_.reserve(nthreads_);
    for (size_t i = 0; i < nthreads_; ++i)
        workers_.emplace_back([this, i] {
            set_current_thread_name("mn-disk-" + std::to_string(i));
            worker_main();
        });
    maint_ = std::thread([this] {
        set_current_thread_name("mn-disk-maint");
        maintenance_main();
    });
}

void DiskIo::Impl::shutdown() {
    // From here on no callback reaches the engine.
    alive_->store(false, std::memory_order_release);
    std::vector<StoragePtr> all;
    {
        std::lock_guard lk(storages_mu_);
        for (auto& [id, st] : storages_) {
            st->abort.store(true);
            all.push_back(st);
        }
    }
    std::vector<Job> dropped;  // destroyed outside the lock
    {
        std::unique_lock lk(sched_mu_);
        accepting_ = false;
        for (auto& st : all) {
            for (auto& j : st->queue) dropped.push_back(std::move(j));
            st->queue.clear();
        }
        ready_.clear();
        queued_.fill(0);
        queued_total_ = 0;
        idle_cv_.wait(lk, [&] { return busy_ == 0; });
        stop_ = true;
    }
    sched_cv_.notify_all();
    for (auto& t : workers_) t.join();
    workers_.clear();
    {
        std::lock_guard lk(maint_mu_);
        maint_stop_ = true;
    }
    maint_cv_.notify_all();
    if (maint_.joinable()) maint_.join();
    dropped.clear();
    // Persist whatever is still cached; this is the last chance.
    for (auto& st : all) {
        if (Error e = flush_storage_sync(st)) MN_ERROR("storage", "flush at shutdown failed: {}", e.message());
        drop_storage_cache(st->id, Error(Errc::aborted));
        close_storage_files(*st);
    }
    pool_.release_all();
    std::lock_guard lk(storages_mu_);
    storages_.clear();
}

void DiskIo::Impl::post(std::function<void()> fn) const {
    // Once shutdown has begun the engine's post function may be going away too.
    if (!post_ || !fn || !alive_->load(std::memory_order_acquire)) return;
    post_([alive = alive_, fn = std::move(fn)]() mutable {
        if (alive->load(std::memory_order_acquire)) fn();
    });
}

void DiskIo::Impl::post_all(Posts& posts) const {
    for (auto& f : posts) post(std::move(f));
    posts.clear();
}

DiskIo::Impl::StoragePtr DiskIo::Impl::find(StorageId id) const {
    std::lock_guard lk(storages_mu_);
    auto it = storages_.find(id);
    return it == storages_.end() ? nullptr : it->second;
}

void DiskIo::Impl::set_error(StorageState& st, const Error& e) {
    if (!e || e.code == Errc::aborted) return;
    MN_WARN("storage", "{}", e.message());
    std::lock_guard lk(st.err_mu);
    st.error = e;
}

CreateOptions DiskIo::Impl::create_options(const StorageState& st, u32 file) const {
    const FileEntry& f = st.layout->file(file);
    CreateOptions co;
    co.sparse = st.allocation == Allocation::sparse;
    co.preallocate = st.allocation == Allocation::full;
    co.size = f.size;
    co.executable = f.executable;
    co.hidden = f.hidden;
    return co;
}

void DiskIo::Impl::submit(const StoragePtr& st, Job job) {
    std::function<void()> cancel;
    {
        std::lock_guard lk(sched_mu_);
        if (!accepting_ || st->removed) {
            cancel = std::move(job.cancel);
        } else {
            ++queued_[static_cast<size_t>(job.type)];
            ++queued_total_;
            st->queue.push_back(std::move(job));
            make_ready_locked(st);
            update_saturation_locked(Clock::now());
        }
    }
    if (cancel) cancel();
}

bool DiskIo::Impl::runnable_locked(const StorageState& st) const {
    if (st.queue.empty() || st.running_exclusive) return false;
    return !st.queue.front().exclusive || st.running_shared == 0;
}

void DiskIo::Impl::make_ready_locked(const StoragePtr& st) {
    if (!st->in_ready && runnable_locked(*st)) {
        st->in_ready = true;
        ready_.push_back(st);
        sched_cv_.notify_one();
    }
}

void DiskIo::Impl::update_saturation_locked(TimePoint now) {
    const bool sat = busy_ >= nthreads_ && queued_total_ > 0;
    if (sat && !saturated_since_) saturated_since_ = now;
    if (!sat) saturated_since_.reset();
}

void DiskIo::Impl::worker_main() {
    std::unique_lock lk(sched_mu_);
    for (;;) {
        sched_cv_.wait(lk, [&] { return stop_ || !ready_.empty(); });
        if (stop_) return;
        StoragePtr st = std::move(ready_.front());
        ready_.pop_front();
        st->in_ready = false;
        if (!runnable_locked(*st)) continue;
        Job job = std::move(st->queue.front());
        st->queue.pop_front();
        --queued_[static_cast<size_t>(job.type)];
        --queued_total_;
        const bool excl = job.exclusive;
        if (excl)
            st->running_exclusive = true;
        else
            ++st->running_shared;
        ++busy_;
        make_ready_locked(st);  // more shared jobs of this storage may run in parallel
        update_saturation_locked(Clock::now());
        lk.unlock();
        try {
            job.run();
        } catch (const std::exception& e) {
            MN_ERROR("storage", "disk job failed: {}", e.what());
        } catch (...) {
            MN_ERROR("storage", "disk job failed");
        }
        job = Job{};
        lk.lock();
        if (excl)
            st->running_exclusive = false;
        else
            --st->running_shared;
        --busy_;
        std::vector<Job> dropped;
        if (st->removed && !st->queue.empty()) {
            for (auto& j : st->queue) {
                --queued_[static_cast<size_t>(j.type)];
                --queued_total_;
                dropped.push_back(std::move(j));
            }
            st->queue.clear();
        }
        make_ready_locked(st);
        update_saturation_locked(Clock::now());
        idle_cv_.notify_all();
        if (!dropped.empty()) {
            lk.unlock();
            for (auto& j : dropped)
                if (j.cancel) j.cancel();
            dropped.clear();
            lk.lock();
        }
    }
}

void DiskIo::Impl::maintenance_main() {
    std::unique_lock lk(maint_mu_);
    while (!maint_stop_) {
        maint_cv_.wait_for(lk, Millis(250));
        if (maint_stop_) break;
        lk.unlock();
        const TimePoint now = Clock::now();
        {
            std::lock_guard ck(cache_mu_);
            for (auto& [k, pe] : pieces_) {
                if (pe->dirty > 0 && !pe->flush_queued && !pe->flushing && now - pe->last_write >= cfg_.idle_flush_after)
                    schedule_flush_locked(*pe, false);
            }
            maybe_evict_locked();
            if (cache_bytes_ > throttle_mark_) {
                if (!over_high_water_since_) over_high_water_since_ = now;
            } else {
                over_high_water_since_.reset();
            }
        }
        {
            std::lock_guard sk(sched_mu_);
            update_saturation_locked(now);
        }
        lk.lock();
    }
}

// ---------------------------------------------------------------------------
// Write cache
// ---------------------------------------------------------------------------

PieceEntry* DiskIo::Impl::find_piece_locked(StorageId s, u32 piece) {
    auto it = pieces_.find(piece_key(s, piece));
    return it == pieces_.end() ? nullptr : it->second.get();
}

PieceEntry* DiskIo::Impl::get_piece_locked(const StoragePtr& st, u32 piece) {
    auto& slot = pieces_[piece_key(st->id, piece)];
    if (!slot) {
        slot = std::make_unique<PieceEntry>();
        slot->owner = st;
        slot->sid = st->id;
        slot->piece = piece;
        slot->size = st->layout->piece_size(piece);
        slot->pad_bytes = st->layout->pad_bytes_in_piece(piece);
        slot->v2_len = st->v2 ? st->layout->v2_piece_data_size(piece) : 0;
        slot->last_write = Clock::now();
    }
    return slot.get();
}

void DiskIo::Impl::add_block_locked(PieceEntry& pe, Block b) {
    pe.bytes += b.len;
    cache_bytes_ += b.len;
    ++cache_blocks_;
    if (!b.flushed) {
        pe.dirty += b.len;
        cache_dirty_ += b.len;
    }
    const u32 off = b.offset;
    pe.blocks.emplace(off, std::move(b));
}

Block DiskIo::Impl::remove_block_locked(PieceEntry& pe, std::map<u32, Block>::iterator it) {
    Block b = std::move(it->second);
    pe.blocks.erase(it);
    pe.bytes -= b.len;
    cache_bytes_ -= b.len;
    --cache_blocks_;
    if (!b.flushed) {
        pe.dirty -= b.len;
        cache_dirty_ -= b.len;
    }
    return b;
}

void DiskIo::Impl::fire_token_locked(const std::shared_ptr<WriteToken>& t, Posts& posts) {
    if (t->pending > 0) --t->pending;
    if (t->pending == 0 && t->handler) {
        posts.push_back([h = std::move(t->handler), e = t->error] { h(e); });
        t->handler = nullptr;
    }
}

void DiskIo::Impl::reset_hash_locked(PieceEntry& pe) {
    ++pe.hash_epoch;
    pe.hashed_upto = 0;
    pe.result_ready = false;
    pe.result_v2.clear();
    for (auto& [o, b] : pe.blocks) b.hashed = false;
    if (!pe.hashing) pe.hs.reset();  // otherwise the owner resets on seeing the new epoch
}

void DiskIo::Impl::insert_block_locked(PieceEntry& pe, u32 off, u32 len, const std::shared_ptr<const Bytes>& data,
                                       u32 data_off, const std::shared_ptr<WriteToken>& token, Posts& posts) {
    const u32 end = off + len;
    // Identical data already cached (endgame duplicates): keep the old block.
    if (auto same = pe.blocks.find(off); same != pe.blocks.end() && same->second.len == len &&
                                         std::memcmp(same->second.span().data(), data->data() + data_off, len) == 0) {
        if (!same->second.flushed) {
            same->second.tokens.push_back(token);
            ++token->pending;
        }
        return;
    }
    bool reset = pe.result_ready || off < std::max(pe.hashed_upto, pe.hash_inflight_end);
    auto it = pe.blocks.lower_bound(off);
    if (it != pe.blocks.begin() && std::prev(it)->second.end() > off) --it;
    std::vector<Block> keep;
    std::vector<std::shared_ptr<WriteToken>> inherited;
    while (it != pe.blocks.end() && it->second.offset < end) {
        auto next = std::next(it);
        Block b = remove_block_locked(pe, it);
        it = next;
        if (b.hashed) reset = true;
        auto part = [&](u32 from, u32 to) {
            Block p;
            p.offset = from;
            p.len = to - from;
            p.data = b.data;
            p.data_off = b.data_off + (from - b.offset);
            p.hashed = b.hashed;
            p.tokens = b.tokens;
            for (auto& t : p.tokens) ++t->pending;
            return p;
        };
        if (b.offset < off) {
            // Same id and offset: an in-flight flush of `b` resolves this part.
            Block l = part(b.offset, off);
            l.id = b.id;
            l.flushing = b.flushing;
            l.flushed = b.flushed;
            keep.push_back(std::move(l));
        }
        if (b.end() > end) {
            Block r = part(end, b.end());
            r.id = next_block_id_++;
            r.flushed = b.flushed;  // if b was in flight, r gets written again
            keep.push_back(std::move(r));
        }
        // The overwritten middle is superseded: its writers complete with the new block.
        for (auto& t : b.tokens) inherited.push_back(t);
    }
    for (auto& b : keep) add_block_locked(pe, std::move(b));
    Block nb;
    nb.id = next_block_id_++;
    nb.offset = off;
    nb.len = len;
    nb.data = data;
    nb.data_off = data_off;
    nb.tokens = std::move(inherited);  // pending counts carry over from the removed blocks
    nb.tokens.push_back(token);
    ++token->pending;
    add_block_locked(pe, std::move(nb));
    if (reset) reset_hash_locked(pe);
    (void)posts;
}

void DiskIo::Impl::drop_clean_blocks_locked(PieceEntry& pe, bool even_unhashed) {
    for (auto it = pe.blocks.begin(); it != pe.blocks.end();) {
        const Block& b = it->second;
        if (b.flushed && !b.flushing && (b.hashed || even_unhashed)) {
            auto next = std::next(it);
            remove_block_locked(pe, it);
            it = next;
        } else {
            ++it;
        }
    }
}

void DiskIo::Impl::maybe_erase_locked(PieceEntry& pe) {
    if (!pe.blocks.empty() || pe.hashing || pe.flushing || !pe.waiters.empty() || pe.result_ready ||
        pe.hashed_upto != 0)
        return;
    evict_inflight_ -= std::min(evict_inflight_, pe.evict_bytes);
    pieces_.erase(piece_key(pe.sid, pe.piece));
}

void DiskIo::Impl::schedule_flush_locked(PieceEntry& pe, bool evict) {
    if (evict && pe.evict_bytes == 0 && pe.dirty > 0) {
        pe.evict_bytes = pe.dirty;
        evict_inflight_ += pe.dirty;
    }
    pe.evict = pe.evict || evict;
    if (pe.flush_queued) return;
    StoragePtr st = pe.owner.lock();
    if (!st) return;
    pe.flush_queued = true;
    const u32 piece = pe.piece;
    submit(st, Job{JobType::flush, false, [this, st, piece] { (void)flush_piece(st, piece); }, {}});
}

void DiskIo::Impl::schedule_hash_locked(PieceEntry& pe) {
    if (pe.hashing) {
        pe.hash_more = true;
        return;
    }
    if (pe.hash_queued) return;
    StoragePtr st = pe.owner.lock();
    if (!st) return;
    pe.hash_queued = true;
    const u32 piece = pe.piece;
    submit(st, Job{JobType::hash, false, [this, st, piece] { drive_hash(st, piece); }, {}});
}

bool DiskIo::Impl::hash_can_progress_locked(const StorageState& st, const PieceEntry& pe) const {
    if (pe.result_ready) return false;
    const u32 c = pe.hashed_upto;
    if (c >= pe.size) return true;
    auto it = pe.blocks.upper_bound(c);
    if (it != pe.blocks.begin() && std::prev(it)->second.end() > c) return true;
    if (pe.pad_bytes == 0) return false;
    bool pad = false;
    st.layout->for_each_slice(pe.piece, c, 1, [&](const FileSlice& s) { pad = s.pad; });
    return pad;
}

void DiskIo::Impl::maybe_evict_locked() {
    if (cache_bytes_ <= flush_mark_) return;
    const u64 want = cache_bytes_ - low_mark_;
    if (evict_inflight_ >= want) return;
    std::vector<PieceEntry*> cands;
    cands.reserve(pieces_.size());
    for (auto& [k, pe] : pieces_)
        if (pe->bytes > 0) cands.push_back(pe.get());
    std::sort(cands.begin(), cands.end(),
              [](const PieceEntry* a, const PieceEntry* b) { return a->last_write < b->last_write; });
    u64 freed = evict_inflight_;
    for (PieceEntry* pe : cands) {
        if (freed >= want) break;
        const u64 before = pe->bytes;
        drop_clean_blocks_locked(*pe, true);  // already on disk: just forget it
        freed += before - pe->bytes;
        if (pe->dirty > 0 && pe->evict_bytes == 0) {
            freed += pe->dirty;
            schedule_flush_locked(*pe, true);
        }
        maybe_erase_locked(*pe);  // may destroy *pe; not used afterwards
    }
}

void DiskIo::Impl::deliver_hash_locked(PieceEntry& pe, Posts& posts) {
    if (pe.waiters.empty() || !pe.result_ready) return;
    if (pe.dirty > 0 || pe.flushing) {
        // "Hash ok" promises the data is on disk: wait for the flush.
        if (pe.dirty > 0) schedule_flush_locked(pe, false);
        return;
    }
    for (auto& w : pe.waiters)
        if (w) posts.push_back([w, e = pe.write_error, v1 = pe.result_v1, v2 = pe.result_v2] { w(e, v1, v2); });
    pe.waiters.clear();
    pe.result_ready = false;
    pe.result_v2.clear();
    pe.write_error = {};
    ++pe.hash_epoch;
    pe.hashed_upto = 0;
    if (!pe.hashing) pe.hs.reset();
    drop_clean_blocks_locked(pe, true);
}

void DiskIo::Impl::drop_piece_locked(PieceEntry& pe, const Error& why, Posts& posts) {
    for (auto it = pe.blocks.begin(); it != pe.blocks.end();) {
        auto next = std::next(it);
        Block b = remove_block_locked(pe, it);
        it = next;
        for (auto& t : b.tokens) {
            if (!t->error) t->error = why;
            fire_token_locked(t, posts);
        }
    }
    for (auto& w : pe.waiters)
        if (w) posts.push_back([w, why] { w(why, Hash20{}, {}); });
    pe.waiters.clear();
    reset_hash_locked(pe);
    pe.write_error = {};
    evict_inflight_ -= std::min(evict_inflight_, pe.evict_bytes);
    pe.evict_bytes = 0;
    pe.evict = false;
}

void DiskIo::Impl::drop_storage_cache(StorageId s, const Error& why) {
    Posts posts;
    {
        std::lock_guard lk(cache_mu_);
        std::vector<PieceEntry*> mine;
        for (auto& [k, pe] : pieces_)
            if (pe->sid == s) mine.push_back(pe.get());
        for (PieceEntry* pe : mine) {
            drop_piece_locked(*pe, why, posts);
            maybe_erase_locked(*pe);
        }
    }
    rcache_.invalidate_storage(s);
    post_all(posts);
}

// ---------------------------------------------------------------------------
// Jobs: flush, hash, read
// ---------------------------------------------------------------------------

Error DiskIo::Impl::flush_piece(const StoragePtr& st, u32 piece) {
    struct Item {
        u64 id;
        u32 off;
        u32 len;
        std::shared_ptr<const Bytes> data;
        u32 data_off;
    };
    thread_local Bytes staging;
    Posts posts;
    Error first_error;
    std::unique_lock lk(cache_mu_);
    PieceEntry* pe = find_piece_locked(st->id, piece);
    if (!pe) return {};
    pe->flush_queued = false;
    if (pe->flushing) return {};  // the running flush loops until nothing is dirty
    pe->flushing = true;
    for (;;) {
        std::vector<Item> items;
        for (auto& [o, b] : pe->blocks) {
            if (b.flushed || b.flushing) continue;
            b.flushing = true;
            items.push_back(Item{b.id, b.offset, b.len, b.data, b.data_off});
        }
        if (items.empty()) break;
        lk.unlock();
        // Coalesce adjacent blocks into large writes.
        std::vector<Error> errs(items.size());
        for (size_t i = 0; i < items.size();) {
            size_t j = i + 1;
            u64 run = items[i].len;
            while (j < items.size() && items[j].off == items[j - 1].off + items[j - 1].len &&
                   run + items[j].len <= kMaxRun) {
                run += items[j].len;
                ++j;
            }
            Error e;
            if (j == i + 1) {
                e = write_to_disk(*st, piece, items[i].off, {items[i].data->data() + items[i].data_off, items[i].len});
            } else {
                staging.resize(run);
                size_t pos = 0;
                for (size_t k = i; k < j; ++k) {
                    std::memcpy(staging.data() + pos, items[k].data->data() + items[k].data_off, items[k].len);
                    pos += items[k].len;
                }
                e = write_to_disk(*st, piece, items[i].off, {staging.data(), static_cast<size_t>(run)});
            }
            for (size_t k = i; k < j; ++k) errs[k] = e;
            if (e && !first_error) first_error = e;
            i = j;
        }
        if (staging.capacity() > (16u << 20)) Bytes().swap(staging);
        // A seeding read may have cached a chunk read from disk while these
        // blocks were only in memory. Drop such chunks now, while the blocks
        // are still in the write cache (reads overlay them until then).
        rcache_.invalidate_piece(st->id, piece);
        lk.lock();
        for (size_t i = 0; i < items.size(); ++i) {
            auto it = pe->blocks.find(items[i].off);
            if (it == pe->blocks.end() || it->second.id != items[i].id) continue;  // superseded meanwhile
            Block& b = it->second;
            b.flushing = false;
            if (!errs[i]) {
                b.flushed = true;
                pe->dirty -= b.len;
                cache_dirty_ -= b.len;
                for (auto& t : b.tokens) fire_token_locked(t, posts);
                b.tokens.clear();
            } else {
                Block dead = remove_block_locked(*pe, it);
                for (auto& t : dead.tokens) {
                    if (!t->error) t->error = errs[i];
                    fire_token_locked(t, posts);
                }
                if (!pe->write_error) pe->write_error = errs[i];
            }
        }
    }
    pe->flushing = false;
    evict_inflight_ -= std::min(evict_inflight_, pe->evict_bytes);
    pe->evict_bytes = 0;
    const bool pressure = cache_bytes_ > flush_mark_;
    drop_clean_blocks_locked(*pe, pe->evict || pressure);
    pe->evict = false;
    deliver_hash_locked(*pe, posts);
    maybe_erase_locked(*pe);
    lk.unlock();
    if (first_error) set_error(*st, first_error);
    post_all(posts);
    return first_error;
}

Error DiskIo::Impl::flush_storage_sync(const StoragePtr& st) {
    std::vector<u32> todo;
    {
        std::lock_guard lk(cache_mu_);
        for (auto& [k, pe] : pieces_)
            if (pe->sid == st->id && pe->dirty > 0) todo.push_back(pe->piece);
    }
    Error first;
    for (u32 p : todo) {
        Error e = flush_piece(st, p);
        if (e && !first) first = e;
    }
    return first;
}

void DiskIo::Impl::note_hash(u64 bytes, Duration took) {
    const TimePoint now = Clock::now();
    hashed_.add(bytes, now);
    hash_us_.add(static_cast<u64>(std::chrono::duration_cast<Micros>(took).count()), now);
    total_hashed_.fetch_add(bytes, std::memory_order_relaxed);
}

void DiskIo::Impl::drive_hash(const StoragePtr& st, u32 piece) {
    struct Seg {
        enum Kind { mem, zero, disk } kind;
        u32 off;
        u32 len;
        std::shared_ptr<const Bytes> data;
        u32 data_off;
    };
    thread_local Bytes buf;
    Posts posts;
    std::unique_lock lk(cache_mu_);
    PieceEntry* pe = find_piece_locked(st->id, piece);
    if (!pe) return;
    pe->hash_queued = false;
    if (pe->hashing) {
        pe->hash_more = true;
        return;
    }
    if (!st->v1 && !st->v2) {
        // Nothing to compute; the request still waits for the data to be on disk.
        if (!pe->waiters.empty()) {
            pe->result_ready = true;
            pe->result_v1 = Hash20{};
            pe->result_v2.clear();
        }
        deliver_hash_locked(*pe, posts);
        maybe_erase_locked(*pe);
        lk.unlock();
        post_all(posts);
        return;
    }
    pe->hashing = true;
    u64 epoch = pe->hash_epoch;
    const FileLayout& L = *st->layout;
    for (;;) {
        if (epoch != pe->hash_epoch) {
            pe->hs.reset();
            epoch = pe->hash_epoch;
        }
        if (!pe->result_ready && pe->hs.cursor >= pe->size) {
            pe->result_v1 = st->v1 ? pe->hs.sha1.finish() : Hash20{};
            if (st->v2 && pe->hs.blk_fill > 0) pe->hs.v2.push_back(pe->hs.blk.finish());
            pe->result_v2 = std::move(pe->hs.v2);
            pe->hs.reset();
            pe->result_ready = true;
            pe->hashed_upto = pe->size;
            for (auto& [o, b] : pe->blocks) b.hashed = true;
            drop_clean_blocks_locked(*pe, false);
        }
        if (pe->result_ready) {
            deliver_hash_locked(*pe, posts);
            break;
        }
        // Collect what can be hashed now: cached blocks and padding, plus
        // disk reads for gaps when someone is waiting for the result.
        const bool allow_disk = !pe->waiters.empty();
        std::vector<Seg> segs;
        std::vector<std::pair<u32, u32>> pads;
        if (pe->pad_bytes)
            L.for_each_slice(piece, pe->hs.cursor, pe->size - pe->hs.cursor, [&](const FileSlice& s) {
                if (s.pad)
                    pads.emplace_back(pe->hs.cursor + static_cast<u32>(s.request_offset),
                                      pe->hs.cursor + static_cast<u32>(s.request_offset + s.size));
            });
        u32 c = pe->hs.cursor;
        u64 budget = 0;
        size_t pi = 0;
        while (c < pe->size && budget < kHashChunk) {
            while (pi < pads.size() && pads[pi].second <= c) ++pi;
            if (pi < pads.size() && pads[pi].first <= c) {
                segs.push_back(Seg{Seg::zero, c, pads[pi].second - c, nullptr, 0});
                budget += pads[pi].second - c;
                c = pads[pi].second;
                continue;
            }
            auto it = pe->blocks.upper_bound(c);
            if (it != pe->blocks.begin() && std::prev(it)->second.end() > c) {
                const Block& b = std::prev(it)->second;
                segs.push_back(Seg{Seg::mem, c, b.end() - c, b.data, b.data_off + (c - b.offset)});
                budget += b.end() - c;
                c = b.end();
                continue;
            }
            if (!allow_disk) break;
            u32 next = pe->size;
            if (it != pe->blocks.end()) next = std::min(next, it->first);
            if (pi < pads.size()) next = std::min(next, pads[pi].first);
            next = static_cast<u32>(std::min<u64>(next, c + (kHashChunk - budget)));
            segs.push_back(Seg{Seg::disk, c, next - c, nullptr, 0});
            budget += next - c;
            c = next;
        }
        if (segs.empty()) {
            if (pe->hash_more) {
                pe->hash_more = false;
                continue;
            }
            break;
        }
        pe->hash_more = false;
        pe->hash_inflight_end = c;
        HashState& hs = pe->hs;  // owned by this worker while pe->hashing
        const bool v1 = st->v1, v2 = st->v2;
        const u32 v2_len = pe->v2_len;
        lk.unlock();
        Error err;
        u64 hashed_bytes = 0;
        Duration hash_time{};
        for (const Seg& s : segs) {
            if (s.kind == Seg::mem) {
                auto t0 = Clock::now();
                hs.feed({s.data->data() + s.data_off, s.len}, v1, v2, v2_len);
                hash_time += Clock::now() - t0;
            } else if (s.kind == Seg::zero) {
                auto t0 = Clock::now();
                for (u32 done = 0; done < s.len;) {
                    u32 n = std::min<u32>(s.len - done, sizeof(kZeros));
                    hs.feed({kZeros, n}, v1, v2, v2_len);
                    done += n;
                }
                hash_time += Clock::now() - t0;
            } else {
                buf.resize(s.len);
                err = read_from_disk(*st, piece, s.off, {buf.data(), s.len}, ReadMode::lenient);
                if (err) break;
                auto t0 = Clock::now();
                hs.feed({buf.data(), s.len}, v1, v2, v2_len);
                hash_time += Clock::now() - t0;
            }
            hashed_bytes += s.len;
        }
        if (buf.capacity() > (8u << 20)) Bytes().swap(buf);
        note_hash(hashed_bytes, hash_time);
        lk.lock();
        pe->hash_inflight_end = 0;
        if (err) {
            set_error(*st, err);
            for (auto& w : pe->waiters)
                if (w) posts.push_back([w, err] { w(err, Hash20{}, {}); });
            pe->waiters.clear();
            reset_hash_locked(*pe);
            pe->hs.reset();
            epoch = pe->hash_epoch;
            break;
        }
        if (epoch != pe->hash_epoch) continue;  // data changed underneath: start over
        pe->hashed_upto = pe->hs.cursor;
        for (auto& [o, b] : pe->blocks)
            if (b.end() <= pe->hashed_upto) b.hashed = true;
        drop_clean_blocks_locked(*pe, false);
    }
    pe->hashing = false;
    maybe_erase_locked(*pe);
    lk.unlock();
    post_all(posts);
}

void DiskIo::Impl::do_read(const StoragePtr& st, u32 piece, u32 offset, u32 len, const ReadHandler& cb) {
    struct Mem {
        u32 off;
        u32 len;
        std::shared_ptr<const Bytes> data;
        u32 data_off;
    };
    Bytes out(len);
    std::vector<Mem> mem;
    const u32 end = offset + len;
    {
        std::lock_guard lk(cache_mu_);
        if (PieceEntry* pe = find_piece_locked(st->id, piece)) {
            auto it = pe->blocks.upper_bound(offset);
            if (it != pe->blocks.begin()) --it;
            for (; it != pe->blocks.end() && it->second.offset < end; ++it) {
                const Block& b = it->second;
                if (b.end() <= offset) continue;
                u32 s = std::max(b.offset, offset), e = std::min(b.end(), end);
                mem.push_back(Mem{s, e - s, b.data, b.data_off + (s - b.offset)});
            }
        }
    }
    bool touched_disk = false;
    Error err;
    const u32 chunk_size = cfg_.read_ahead;
    const u32 psize = st->layout->piece_size(piece);
    auto read_gap = [&](u32 g0, u32 g1) {
        if (rcache_.budget() == 0) {
            touched_disk = true;
            err = read_from_disk(*st, piece, g0, {out.data() + (g0 - offset), g1 - g0}, ReadMode::strict);
            return;
        }
        for (u32 c = g0 / chunk_size; !err && static_cast<u64>(c) * chunk_size < g1; ++c) {
            const u32 c0 = c * chunk_size;
            const u32 c1 = static_cast<u32>(std::min<u64>(static_cast<u64>(c0) + chunk_size, psize));
            const u32 o0 = std::max(g0, c0), o1 = std::min(g1, c1);
            MutByteSpan dst{out.data() + (o0 - offset), o1 - o0};
            if (rcache_.get(st->id, piece, c, o0 - c0, dst)) continue;
            touched_disk = true;
            const ReadCache::Gen gen = rcache_.generation(st->id, piece);
            Bytes chunk(c1 - c0);
            if (read_from_disk(*st, piece, c0, chunk, ReadMode::strict)) {
                // Read-ahead failed (e.g. the chunk reaches data we don't have):
                // read exactly what was asked for.
                err = read_from_disk(*st, piece, o0, dst, ReadMode::strict);
                continue;
            }
            std::memcpy(dst.data(), chunk.data() + (o0 - c0), dst.size());
            rcache_.put(st->id, piece, c, std::move(chunk), gen);
        }
    };
    u32 pos = offset;
    for (const Mem& m : mem) {
        if (err) break;
        if (m.off > pos) read_gap(pos, m.off);
        std::memcpy(out.data() + (m.off - offset), m.data->data() + m.data_off, m.len);
        pos = m.off + m.len;
    }
    if (!err && pos < end) read_gap(pos, end);
    const TimePoint now = Clock::now();
    reads_total_.add(1, now);
    if (!touched_disk) reads_hit_.add(1, now);
    if (err) {
        set_error(*st, err);
        post_cb(cb, err, Bytes{});
    } else {
        post_cb(cb, Error{}, std::move(out));
    }
}

// ---------------------------------------------------------------------------
// Disk primitives
// ---------------------------------------------------------------------------

Error DiskIo::Impl::write_to_disk(StorageState& st, u32 piece, u32 offset, ByteSpan data) {
    Error err;
    st.layout->for_each_slice(piece, offset, data.size(), [&](const FileSlice& s) {
        if (err || s.pad) return;
        ByteSpan part = data.subspan(static_cast<size_t>(s.request_offset), static_cast<size_t>(s.size));
        const TimePoint t0 = Clock::now();
        if (st.prio[s.file] == 0) {
            err = st.part->write(piece, offset + static_cast<u32>(s.request_offset), part);
        } else {
            CreateOptions co = create_options(st, s.file);
            auto f = pool_.acquire(st.id, s.file, st.full_paths[s.file], true, &co, err);
            if (!err) err = f->write_at(s.file_offset, part);
        }
        const TimePoint t1 = Clock::now();
        write_lat_.add(t1 - t0, t1);
        io_us_.add(static_cast<u64>(std::chrono::duration_cast<Micros>(t1 - t0).count()), t1);
        if (!err) {
            written_.add(part.size(), t1);
            total_written_.fetch_add(part.size(), std::memory_order_relaxed);
        }
    });
    return err;
}

Error DiskIo::Impl::read_from_disk(StorageState& st, u32 piece, u32 offset, MutByteSpan out, ReadMode mode) {
    Error err;
    st.layout->for_each_slice(piece, offset, out.size(), [&](const FileSlice& s) {
        if (err) return;
        MutByteSpan dst = out.subspan(static_cast<size_t>(s.request_offset), static_cast<size_t>(s.size));
        if (s.pad) {
            std::memset(dst.data(), 0, dst.size());
            return;
        }
        const TimePoint t0 = Clock::now();
        bool lenient = mode == ReadMode::lenient;
        if (st.prio[s.file] == 0) {
            bool found = false;
            err = st.part->read(piece, offset + static_cast<u32>(s.request_offset), dst, found);
            if (err || found) return;
            lenient = true;  // not in the part file: whatever the real file has, else zeros
        }
        auto f = pool_.acquire(st.id, s.file, st.full_paths[s.file], false, nullptr, err);
        if (err) {
            if (lenient && err.code == Errc::file_not_found) {
                err = {};
                std::memset(dst.data(), 0, dst.size());
            }
            return;
        }
        size_t got = 0;
        err = f->read_at(s.file_offset, dst, got);
        const TimePoint t1 = Clock::now();
        read_lat_.add(t1 - t0, t1);
        io_us_.add(static_cast<u64>(std::chrono::duration_cast<Micros>(t1 - t0).count()), t1);
        read_bytes_.add(got, t1);
        total_read_.fetch_add(got, std::memory_order_relaxed);
        if (err) return;
        if (got < dst.size()) {
            if (lenient)
                std::memset(dst.data() + got, 0, dst.size() - got);
            else
                err = Error(Errc::io_error, "read \"" + st.full_paths[s.file] +
                                                "\": file is shorter than expected (modified outside Monsoon?)");
        }
    });
    return err;
}

Error DiskIo::Impl::hash_from_disk(StorageState& st, u32 piece, bool want_v1, bool want_v2, Bytes& buf, Hash20& v1,
                                   std::vector<Hash32>& v2) {
    const u32 size = st.layout->piece_size(piece);
    const u32 v2_len = want_v2 ? st.layout->v2_piece_data_size(piece) : 0;
    HashState hs;
    buf.resize(std::min<u32>(size, kHashChunk));
    for (u32 off = 0; off < size;) {
        const u32 n = std::min<u32>(size - off, static_cast<u32>(buf.size()));
        if (Error e = read_from_disk(st, piece, off, {buf.data(), n}, ReadMode::lenient)) return e;
        const TimePoint t0 = Clock::now();
        hs.feed({buf.data(), n}, want_v1, want_v2, v2_len);
        note_hash(n, Clock::now() - t0);
        off += n;
    }
    v1 = want_v1 ? hs.sha1.finish() : Hash20{};
    if (want_v2 && hs.blk_fill > 0) hs.v2.push_back(hs.blk.finish());
    v2 = std::move(hs.v2);
    return {};
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

DiskIo::DiskIo(DiskIoConfig config, Post post_to_network_thread)
    : impl_(std::make_shared<Impl>(config, std::move(post_to_network_thread))) {
    impl_->start();
}

DiskIo::~DiskIo() { impl_->shutdown(); }

StorageId DiskIo::add_storage(StorageParams p, Error* error) {
    auto fail = [&](Error e) {
        if (error) *error = std::move(e);
        return kInvalidStorage;
    };
    if (error) *error = {};
    if (!p.layout) return fail(Error(Errc::invalid_argument, "storage without a file layout"));
    if (p.save_path.empty()) return fail(Error(Errc::invalid_argument, "empty save path"));
    if (Error e = p.layout->validate(p.v2_hashes)) return fail(e);
    const size_t nfiles = p.layout->num_files();
    if (p.file_priorities.empty()) p.file_priorities.assign(nfiles, 1);
    if (p.file_priorities.size() != nfiles)
        return fail(Error(Errc::invalid_argument, "file priority count does not match the file count"));
    auto st = std::make_shared<StorageState>();
    st->layout = p.layout;
    st->allocation = p.allocation;
    st->v1 = p.v1_hashes;
    st->v2 = p.v2_hashes;
    st->save_path = p.save_path;
    st->prio = std::move(p.file_priorities);
    st->part_dir = p.part_file_dir.empty() ? p.save_path : p.part_file_dir;
    st->part_name = fs::sanitize_component(p.name_for_partfile.empty() ? "torrent" : p.name_for_partfile) + ".parts";
    st->rel_paths.reserve(nfiles);
    st->full_paths.reserve(nfiles);
    for (const auto& f : p.layout->files()) {
        st->rel_paths.push_back(f.path);
        st->full_paths.push_back(join_path(st->save_path, f.path));
    }
    st->part = std::make_unique<PartFile>(join_path(st->part_dir, st->part_name), p.layout->piece_length(),
                                          p.layout->num_pieces());
    st->save_path_snapshot = st->save_path;
    std::lock_guard lk(impl_->storages_mu_);
    StorageId id = impl_->next_id_++;
    if (impl_->next_id_ == kInvalidStorage) impl_->next_id_ = 1;
    st->id = id;
    impl_->storages_.emplace(id, std::move(st));
    return id;
}

void DiskIo::async_write(StorageId id, u32 piece, u32 offset, Bytes block, WriteHandler cb) {
    Impl& I = *impl_;
    auto st = I.find(id);
    if (!st) return I.post_cb(cb, Error(Errc::invalid_argument, "unknown storage"));
    const FileLayout& L = *st->layout;
    if (piece >= L.num_pieces() || block.empty() || offset > L.piece_size(piece) ||
        block.size() > L.piece_size(piece) - offset)
        return I.post_cb(cb, Error(Errc::invalid_argument, "write outside the piece"));
    const u32 len = static_cast<u32>(block.size());
    // Pad-file bytes are never stored.
    std::vector<std::pair<u32, u32>> runs;
    L.for_each_slice(piece, offset, len, [&](const FileSlice& s) {
        if (s.pad) return;
        const u32 a = offset + static_cast<u32>(s.request_offset);
        const u32 b = a + static_cast<u32>(s.size);
        if (!runs.empty() && runs.back().second == a)
            runs.back().second = b;
        else
            runs.emplace_back(a, b);
    });
    if (runs.empty()) return I.post_cb(cb, Error{});
    I.rcache_.invalidate_piece(id, piece);
    auto data = std::make_shared<const Bytes>(std::move(block));
    auto token = std::make_shared<WriteToken>();
    token->handler = std::move(cb);
    token->pending = 1;  // guard while inserting
    Impl::Posts posts;
    {
        std::lock_guard lk(I.cache_mu_);
        if (st->cache_closed) {
            I.post_cb(token->handler, Error(Errc::aborted, "storage removed"));
            return;
        }
        PieceEntry* pe = I.get_piece_locked(st, piece);
        pe->last_write = Clock::now();
        for (auto [a, b] : runs) I.insert_block_locked(*pe, a, b - a, data, a - offset, token, posts);
        I.fire_token_locked(token, posts);  // drop the guard
        if ((st->v1 || st->v2) && I.hash_can_progress_locked(*st, *pe)) I.schedule_hash_locked(*pe);
        if (pe->dirty > 0 && pe->bytes + pe->pad_bytes >= pe->size) I.schedule_flush_locked(*pe, false);
        I.maybe_evict_locked();
    }
    I.post_all(posts);
}

void DiskIo::async_hash_piece(StorageId id, u32 piece, HashHandler cb) {
    Impl& I = *impl_;
    auto st = I.find(id);
    if (!st) return I.post_cb(cb, Error(Errc::invalid_argument, "unknown storage"), Hash20{}, std::vector<Hash32>{});
    if (piece >= st->layout->num_pieces())
        return I.post_cb(cb, Error(Errc::invalid_argument, "piece out of range"), Hash20{}, std::vector<Hash32>{});
    Impl::Posts posts;
    {
        std::lock_guard lk(I.cache_mu_);
        if (st->cache_closed) {
            I.post_cb(cb, Error(Errc::aborted, "storage removed"), Hash20{}, std::vector<Hash32>{});
            return;
        }
        PieceEntry* pe = I.get_piece_locked(st, piece);
        pe->waiters.push_back(std::move(cb));
        if (pe->result_ready)
            I.deliver_hash_locked(*pe, posts);
        else
            I.schedule_hash_locked(*pe);
        if (pe->dirty > 0) I.schedule_flush_locked(*pe, false);
    }
    I.post_all(posts);
}

void DiskIo::async_block_hashes(StorageId id, u32 piece, HashHandler cb) {
    Impl& I = *impl_;
    auto st = I.find(id);
    if (!st) return I.post_cb(cb, Error(Errc::invalid_argument, "unknown storage"), Hash20{}, std::vector<Hash32>{});
    const FileLayout& L = *st->layout;
    if (piece >= L.num_pieces() || !L.v2_aligned() || L.v2_file_of_piece(piece) < 0)
        return I.post_cb(cb, Error(Errc::invalid_argument, "not a v2 data piece"), Hash20{}, std::vector<Hash32>{});
    Job j;
    j.type = JobType::hash;
    j.run = [&I, st, piece, cb] {
        thread_local Bytes buf;
        Hash20 v1;
        std::vector<Hash32> v2;
        Error e = I.hash_from_disk(*st, piece, false, true, buf, v1, v2);
        if (e) v2.clear();
        I.post_cb(cb, e, Hash20{}, std::move(v2));
    };
    j.cancel = [&I, cb] { I.post_cb(cb, Error(Errc::aborted), Hash20{}, std::vector<Hash32>{}); };
    I.submit(st, std::move(j));
}

void DiskIo::clear_piece(StorageId id, u32 piece) {
    Impl& I = *impl_;
    Impl::Posts posts;
    {
        std::lock_guard lk(I.cache_mu_);
        if (PieceEntry* pe = I.find_piece_locked(id, piece)) {
            I.drop_piece_locked(*pe, Error(Errc::aborted, "piece cleared"), posts);
            I.maybe_erase_locked(*pe);
        }
    }
    I.rcache_.invalidate_piece(id, piece);
    I.post_all(posts);
}

void DiskIo::async_read(StorageId id, u32 piece, u32 offset, u32 length, ReadHandler cb) {
    Impl& I = *impl_;
    auto st = I.find(id);
    if (!st) return I.post_cb(cb, Error(Errc::invalid_argument, "unknown storage"), Bytes{});
    const FileLayout& L = *st->layout;
    if (piece >= L.num_pieces() || length == 0 || offset > L.piece_size(piece) || length > L.piece_size(piece) - offset)
        return I.post_cb(cb, Error(Errc::invalid_argument, "read outside the piece"), Bytes{});
    Job j;
    j.type = JobType::read;
    j.run = [&I, st, piece, offset, length, cb] { I.do_read(st, piece, offset, length, cb); };
    j.cancel = [&I, cb] { I.post_cb(cb, Error(Errc::aborted), Bytes{}); };
    I.submit(st, std::move(j));
}

void DiskIo::async_check_files(StorageId id, PieceHashProvider hashes, CheckProgress progress, CheckHandler done) {
    Impl& I = *impl_;
    auto st = I.find(id);
    if (!st) return I.post_cb(done, Error(Errc::invalid_argument, "unknown storage"), Bitfield{});
    Job j;
    j.type = JobType::check;
    j.exclusive = true;
    j.run = [&I, st, hashes = std::move(hashes), progress = std::move(progress), done] {
        I.run_check(st, hashes, progress, done);
    };
    j.cancel = [&I, done, n = st->layout->num_pieces()] { I.post_cb(done, Error(Errc::aborted), Bitfield(n)); };
    I.submit(st, std::move(j));
}

void DiskIo::async_move(StorageId id, std::string new_save_path, MoveProgress progress, Handler cb, MovePolicy policy) {
    Impl& I = *impl_;
    auto st = I.find(id);
    if (!st) return I.post_cb(cb, Error(Errc::invalid_argument, "unknown storage"));
    Job j;
    j.type = JobType::other;
    j.exclusive = true;
    j.run = [&I, st, dest = std::move(new_save_path), progress = std::move(progress), cb, policy] {
        I.run_move(st, dest, policy, progress, cb);
    };
    j.cancel = [&I, cb] { I.post_cb(cb, Error(Errc::aborted)); };
    I.submit(st, std::move(j));
}

void DiskIo::async_delete_files(StorageId id, Handler cb) {
    Impl& I = *impl_;
    auto st = I.find(id);
    if (!st) return I.post_cb(cb, Error(Errc::invalid_argument, "unknown storage"));
    Job j;
    j.type = JobType::other;
    j.exclusive = true;
    j.run = [&I, st, cb] { I.run_delete(st, cb); };
    j.cancel = [&I, cb] { I.post_cb(cb, Error(Errc::aborted)); };
    I.submit(st, std::move(j));
}

void DiskIo::async_rename_file(StorageId id, u32 file_index, std::string new_relative_path, Handler cb) {
    Impl& I = *impl_;
    auto st = I.find(id);
    if (!st) return I.post_cb(cb, Error(Errc::invalid_argument, "unknown storage"));
    Job j;
    j.type = JobType::other;
    j.exclusive = true;
    j.run = [&I, st, file_index, rel = std::move(new_relative_path), cb] { I.run_rename(st, file_index, rel, cb); };
    j.cancel = [&I, cb] { I.post_cb(cb, Error(Errc::aborted)); };
    I.submit(st, std::move(j));
}

void DiskIo::set_file_priorities(StorageId id, std::vector<u8> priorities, Handler cb) {
    Impl& I = *impl_;
    auto st = I.find(id);
    if (!st) return I.post_cb(cb, Error(Errc::invalid_argument, "unknown storage"));
    Job j;
    j.type = JobType::other;
    j.exclusive = true;
    j.run = [&I, st, prio = std::move(priorities), cb]() mutable { I.run_set_priorities(st, std::move(prio), cb); };
    j.cancel = [&I, cb] { I.post_cb(cb, Error(Errc::aborted)); };
    I.submit(st, std::move(j));
}

void DiskIo::release_files(StorageId id, Handler cb) {
    Impl& I = *impl_;
    auto st = I.find(id);
    if (!st) return I.post_cb(cb, Error(Errc::invalid_argument, "unknown storage"));
    Job j;
    j.type = JobType::other;
    j.exclusive = true;
    j.run = [&I, st, cb] { I.run_release(st, cb); };
    j.cancel = [&I, cb] { I.post_cb(cb, Error(Errc::aborted)); };
    I.submit(st, std::move(j));
}

void DiskIo::remove_storage(StorageId id, Handler cb) {
    Impl& I = *impl_;
    auto st = I.find(id);
    if (!st) return I.post_cb(cb, Error(Errc::invalid_argument, "unknown storage"));
    st->abort.store(true);  // stop a running check/move right away
    Job j;
    j.type = JobType::other;
    j.exclusive = true;
    j.run = [&I, st, cb] { I.run_remove(st, cb); };
    j.cancel = [&I, cb] { I.post_cb(cb, Error(Errc::aborted)); };
    I.submit(st, std::move(j));
}

void DiskIo::flush(StorageId id, Handler cb) {
    Impl& I = *impl_;
    auto st = I.find(id);
    if (!st) return I.post_cb(cb, Error(Errc::invalid_argument, "unknown storage"));
    Job j;
    j.type = JobType::other;
    j.exclusive = true;
    j.run = [&I, st, cb] { I.post_cb(cb, I.flush_storage_sync(st)); };
    j.cancel = [&I, cb] { I.post_cb(cb, Error(Errc::aborted)); };
    I.submit(st, std::move(j));
}

bool DiskIo::should_throttle_downloads() const {
    std::lock_guard lk(impl_->cache_mu_);
    return impl_->cache_bytes_ > impl_->throttle_mark_;
}

DiskStats DiskIo::stats() const {
    const Impl& I = *impl_;
    DiskStats s;
    const TimePoint now = Clock::now();
    s.threads = I.nthreads_;
    s.cache_limit = I.cache_limit_;
    bool saturated = false;
    {
        std::lock_guard lk(I.sched_mu_);
        s.queued_read_jobs = I.queued_[static_cast<size_t>(JobType::read)];
        s.queued_hash_jobs = I.queued_[static_cast<size_t>(JobType::hash)];
        s.queued_flush_jobs = I.queued_[static_cast<size_t>(JobType::flush)];
        s.queued_check_jobs = I.queued_[static_cast<size_t>(JobType::check)];
        s.queued_other_jobs = I.queued_[static_cast<size_t>(JobType::other)];
        s.running_jobs = I.busy_;
        saturated = I.saturated_since_ && now - *I.saturated_since_ >= I.cfg_.disk_bound_after;
    }
    {
        std::lock_guard lk(I.cache_mu_);
        s.write_cache_bytes = I.cache_bytes_;
        s.write_cache_dirty_bytes = I.cache_dirty_;
        s.write_cache_blocks = I.cache_blocks_;
        s.throttle_downloads = I.cache_bytes_ > I.throttle_mark_;
        // A write cache stuck above its high-water mark is saturation too: the
        // engine is being asked to slow down because the disk can't keep up.
        if (s.throttle_downloads && I.over_high_water_since_ &&
            now - *I.over_high_water_since_ >= I.cfg_.disk_bound_after)
            saturated = true;
    }
    s.read_cache_bytes = I.rcache_.bytes();
    const u64 reads = I.reads_total_.sum(now);
    s.read_cache_hit_rate = reads ? static_cast<double>(I.reads_hit_.sum(now)) / static_cast<double>(reads) : 0.0;
    I.write_lat_.summarize(now, s.write_latency_avg_ms, s.write_latency_p95_ms);
    I.read_lat_.summarize(now, s.read_latency_avg_ms, s.read_latency_p95_ms);
    s.write_rate = static_cast<double>(I.written_.sum(now)) / 5.0;
    s.read_rate = static_cast<double>(I.read_bytes_.sum(now)) / 5.0;
    s.hash_rate = static_cast<double>(I.hashed_.sum(now)) / 5.0;
    const double capacity_us = 5e6 * static_cast<double>(I.nthreads_);
    s.io_busy = std::min(1.0, static_cast<double>(I.io_us_.sum(now)) / capacity_us);
    s.hash_busy = std::min(1.0, static_cast<double>(I.hash_us_.sum(now)) / capacity_us);
    s.disk_bound = saturated && s.io_busy >= s.hash_busy;
    s.hash_bound = saturated && s.hash_busy > s.io_busy;
    s.total_written = I.total_written_.load();
    s.total_read = I.total_read_.load();
    s.total_hashed = I.total_hashed_.load();
    s.open_files = I.pool_.open_count();
    {
        std::lock_guard lk(I.storages_mu_);
        for (const auto& [id, st] : I.storages_) {
            std::lock_guard ek(st->err_mu);
            if (st->error) s.storage_errors.emplace_back(id, st->error);
        }
    }
    return s;
}

Error DiskIo::storage_error(StorageId id) const {
    auto st = impl_->find(id);
    if (!st) return Error(Errc::invalid_argument, "unknown storage");
    std::lock_guard lk(st->err_mu);
    return st->error;
}

void DiskIo::clear_error(StorageId id) {
    if (auto st = impl_->find(id)) {
        std::lock_guard lk(st->err_mu);
        st->error = {};
    }
}

std::string DiskIo::save_path(StorageId id) const {
    auto st = impl_->find(id);
    if (!st) return {};
    std::lock_guard lk(st->err_mu);
    return st->save_path_snapshot;
}

}  // namespace mn::storage
