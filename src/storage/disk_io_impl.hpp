// Internal: DiskIo implementation types shared by disk_io.cpp (cache,
// scheduler, hashing, reads) and disk_io_ops.cpp (check, move, delete,
// rename, priorities).
//
// Locks (acquire in this order, never the reverse):
//   storages_mu_  ->  cache_mu_  ->  sched_mu_
// ReadCache, FilePool, PartFile, stats windows and StorageState::err_mu are
// leaves (no other lock is taken while holding them). No lock is held during
// disk I/O or hashing.
#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <list>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>

#include "crypto/sha1.hpp"
#include "crypto/sha256.hpp"
#include "storage/disk_io.hpp"
#include "storage/file_pool.hpp"
#include "storage/part_file.hpp"

namespace mn::storage::detail {

enum class JobType : u8 { read, hash, flush, check, other, count_ };

struct Job {
    JobType type = JobType::other;
    bool exclusive = false;
    std::function<void()> run;
    std::function<void()> cancel;  // called instead of run when the job is dropped
};

struct StorageState {
    StorageId id = 0;
    std::shared_ptr<const FileLayout> layout;
    Allocation allocation = Allocation::sparse;
    bool v1 = true;
    bool v2 = false;
    std::string part_name;  // "<name>.parts"

    // Changed only by exclusive jobs (so shared jobs may read them unlocked).
    std::string save_path;
    std::vector<std::string> rel_paths;
    std::vector<std::string> full_paths;
    std::vector<u8> prio;
    std::string part_dir;
    std::unique_ptr<PartFile> part;

    // Scheduler state (sched_mu_).
    std::deque<Job> queue;
    u32 running_shared = 0;
    bool running_exclusive = false;
    bool in_ready = false;
    bool removed = false;

    std::atomic<bool> abort{false};  // stops a running check/move
    bool cache_closed = false;       // under cache_mu_: storage being removed, no new cache entries

    mutable std::mutex err_mu;
    Error error;
    std::string save_path_snapshot;  // under err_mu, for save_path() from any thread
};

struct WriteToken {
    DiskIo::WriteHandler handler;
    u32 pending = 0;  // cached parts not yet resolved
    Error error;
};

struct Block {
    u64 id = 0;
    u32 offset = 0;
    u32 len = 0;
    std::shared_ptr<const Bytes> data;
    u32 data_off = 0;
    std::vector<std::shared_ptr<WriteToken>> tokens;
    bool flushing = false;  // a flush has it in flight
    bool flushed = false;   // on disk; kept only until hashed (or under pressure)
    bool hashed = false;    // the progressive hash has consumed it
    u32 end() const { return offset + len; }
    ByteSpan span() const { return {data->data() + data_off, len}; }
};

struct HashState {
    crypto::Sha1 sha1;
    crypto::Sha256 blk;
    u32 blk_fill = 0;
    std::vector<Hash32> v2;
    u32 cursor = 0;
    void reset() {
        sha1.reset();
        blk.reset();
        blk_fill = 0;
        v2.clear();
        cursor = 0;
    }
    // Feeds bytes [off, off + d.size()) of the piece (must equal cursor).
    void feed(ByteSpan d, bool v1, bool v2_on, u32 v2_len);
};

struct PieceEntry {
    std::weak_ptr<StorageState> owner;
    StorageId sid = 0;
    u32 piece = 0;
    u32 size = 0;
    u32 pad_bytes = 0;
    u32 v2_len = 0;
    std::map<u32, Block> blocks;
    u64 bytes = 0;  // data held
    u64 dirty = 0;  // data not yet on disk
    TimePoint last_write{};

    // Hashing. `hs` is owned by the worker that set `hashing`.
    bool hashing = false;
    bool hash_queued = false;
    bool hash_more = false;
    u64 hash_epoch = 0;
    u32 hashed_upto = 0;
    u32 hash_inflight_end = 0;
    HashState hs;
    bool result_ready = false;
    Hash20 result_v1;
    std::vector<Hash32> result_v2;
    std::vector<DiskIo::HashHandler> waiters;
    Error write_error;

    // Flushing.
    bool flushing = false;
    bool flush_queued = false;
    bool evict = false;
    u64 evict_bytes = 0;
};

// Rolling 5 s sums in 100 ms buckets.
class RateWindow {
public:
    void add(u64 v, TimePoint now);
    u64 sum(TimePoint now) const;

private:
    static constexpr size_t kBuckets = 50;
    mutable std::mutex mu_;
    std::array<u64, kBuckets> val_{};
    std::array<i64, kBuckets> slot_{};
};

// Recent operation latencies (microseconds), last ~5 s.
class LatencyWindow {
public:
    void add(Duration d, TimePoint now);
    void summarize(TimePoint now, double& avg_ms, double& p95_ms) const;

private:
    static constexpr size_t kMax = 4096;
    mutable std::mutex mu_;
    std::vector<std::pair<TimePoint, u32>> ring_;
    size_t next_ = 0;
};

// LRU cache of read-ahead chunks for seeding.
class ReadCache {
public:
    explicit ReadCache(u64 budget) : budget_(budget) {}
    struct Gen {
        u64 epoch = 0;
        u64 piece = 0;
        bool operator==(const Gen&) const = default;
    };
    bool get(StorageId s, u32 piece, u32 chunk, u32 off_in_chunk, MutByteSpan out);
    Gen generation(StorageId s, u32 piece) const;
    void put(StorageId s, u32 piece, u32 chunk, Bytes data, Gen g);
    void invalidate_piece(StorageId s, u32 piece);
    void invalidate_storage(StorageId s);
    u64 bytes() const;
    u64 budget() const { return budget_; }

private:
    using Key = std::tuple<u32, u32, u32>;
    struct Entry {
        Bytes data;
        std::list<Key>::iterator lru;
    };
    const u64 budget_;
    mutable std::mutex mu_;
    std::map<Key, Entry> map_;
    std::list<Key> lru_;
    u64 bytes_ = 0;
    u64 epoch_ = 0;
    std::unordered_map<u64, u64> piece_gen_;
};

}  // namespace mn::storage::detail

namespace mn::storage {

struct DiskIo::Impl {
    using StoragePtr = std::shared_ptr<detail::StorageState>;
    using Posts = std::vector<std::function<void()>>;

    Impl(DiskIoConfig cfg, Post post);
    void start();
    void shutdown();

    // ---- callbacks
    void post(std::function<void()> fn) const;
    void post_all(Posts& posts) const;
    template <class H, class... A>
    void post_cb(const H& h, A&&... args) const {
        if (!h) return;
        post([h, ... a = std::forward<A>(args)]() mutable { h(std::move(a)...); });
    }

    // ---- storages
    StoragePtr find(StorageId id) const;
    void set_error(detail::StorageState& st, const Error& e);
    detail::CreateOptions create_options(const detail::StorageState& st, u32 file) const;

    // ---- scheduler
    void submit(const StoragePtr& st, detail::Job job);
    void worker_main();
    bool runnable_locked(const detail::StorageState& st) const;
    void make_ready_locked(const StoragePtr& st);
    void update_saturation_locked(TimePoint now);

    // ---- write cache (cache_mu_ held where noted "_locked")
    detail::PieceEntry* find_piece_locked(StorageId s, u32 piece);
    detail::PieceEntry* get_piece_locked(const StoragePtr& st, u32 piece);
    void insert_block_locked(detail::PieceEntry& pe, u32 off, u32 len, const std::shared_ptr<const Bytes>& data,
                             u32 data_off, const std::shared_ptr<detail::WriteToken>& token, Posts& posts);
    void add_block_locked(detail::PieceEntry& pe, detail::Block b);
    detail::Block remove_block_locked(detail::PieceEntry& pe, std::map<u32, detail::Block>::iterator it);
    void reset_hash_locked(detail::PieceEntry& pe);
    void fire_token_locked(const std::shared_ptr<detail::WriteToken>& t, Posts& posts);
    void drop_clean_blocks_locked(detail::PieceEntry& pe, bool even_unhashed);
    void maybe_erase_locked(detail::PieceEntry& pe);
    void schedule_flush_locked(detail::PieceEntry& pe, bool evict);
    void schedule_hash_locked(detail::PieceEntry& pe);
    bool hash_can_progress_locked(const detail::StorageState& st, const detail::PieceEntry& pe) const;
    void maybe_evict_locked();
    void deliver_hash_locked(detail::PieceEntry& pe, Posts& posts);
    void drop_piece_locked(detail::PieceEntry& pe, const Error& why, Posts& posts);
    void drop_storage_cache(StorageId s, const Error& why);

    // ---- jobs
    Error flush_piece(const StoragePtr& st, u32 piece);
    Error flush_storage_sync(const StoragePtr& st);
    void drive_hash(const StoragePtr& st, u32 piece);
    void do_read(const StoragePtr& st, u32 piece, u32 offset, u32 len, const ReadHandler& cb);
    void maintenance_main();

    // ---- disk primitives (no locks held by caller)
    Error write_to_disk(detail::StorageState& st, u32 piece, u32 offset, ByteSpan data);
    enum class ReadMode { strict, lenient };  // lenient: missing/short data reads as zeros
    Error read_from_disk(detail::StorageState& st, u32 piece, u32 offset, MutByteSpan out, ReadMode mode);
    // Hashes a whole piece from disk (recheck).
    Error hash_from_disk(detail::StorageState& st, u32 piece, bool want_v1, bool want_v2, Bytes& buf, Hash20& v1,
                         std::vector<Hash32>& v2);
    void note_hash(u64 bytes, Duration took);

    // ---- exclusive operations (disk_io_ops.cpp)
    void run_check(const StoragePtr& st, const PieceHashProvider& hashes, const CheckProgress& progress,
                   const CheckHandler& done);
    Error create_special_files(detail::StorageState& st);
    void run_move(const StoragePtr& st, const std::string& dest, MovePolicy policy, const MoveProgress& progress,
                  const Handler& cb);
    void run_delete(const StoragePtr& st, const Handler& cb);
    void run_rename(const StoragePtr& st, u32 file, const std::string& rel, const Handler& cb);
    void run_set_priorities(const StoragePtr& st, std::vector<u8> prio, const Handler& cb);
    void run_release(const StoragePtr& st, const Handler& cb);
    Error export_from_part_file(detail::StorageState& st, u32 file);
    Error copy_and_verify(detail::StorageState& st, const std::string& from, const std::string& to, bool replace,
                          u64& done, u64 total, const MoveProgress& progress, TimePoint& last_progress);
    void run_remove(const StoragePtr& st, const Handler& cb);
    void close_storage_files(detail::StorageState& st);
    void remove_empty_dirs(const std::string& root, const std::vector<std::string>& rel_paths);

    // ---- configuration
    DiskIoConfig cfg_;
    Post post_;
    std::shared_ptr<std::atomic<bool>> alive_;
    size_t nthreads_ = 2;
    u64 cache_limit_ = 0;
    u64 write_budget_ = 0;
    u64 flush_mark_ = 0;     // start writing out partial pieces above this
    u64 low_mark_ = 0;       // ... until below this
    u64 throttle_mark_ = 0;  // ask the engine to slow down above this
    detail::FilePool pool_;
    detail::ReadCache rcache_;

    // ---- storages
    mutable std::mutex storages_mu_;
    std::unordered_map<StorageId, StoragePtr> storages_;
    StorageId next_id_ = 1;

    // ---- scheduler
    mutable std::mutex sched_mu_;
    std::condition_variable sched_cv_;
    std::condition_variable idle_cv_;
    std::deque<StoragePtr> ready_;
    std::array<size_t, static_cast<size_t>(detail::JobType::count_)> queued_{};
    size_t queued_total_ = 0;
    size_t busy_ = 0;
    bool stop_ = false;       // workers exit
    bool accepting_ = true;   // new jobs allowed
    std::optional<TimePoint> saturated_since_;
    std::vector<std::thread> workers_;

    // ---- write cache
    mutable std::mutex cache_mu_;
    std::unordered_map<u64, std::unique_ptr<detail::PieceEntry>> pieces_;
    u64 cache_bytes_ = 0;
    u64 cache_dirty_ = 0;
    u64 cache_blocks_ = 0;
    u64 evict_inflight_ = 0;
    u64 next_block_id_ = 1;
    std::optional<TimePoint> over_high_water_since_;  // write cache above throttle_mark_ since

    // ---- maintenance
    std::thread maint_;
    std::mutex maint_mu_;
    std::condition_variable maint_cv_;
    bool maint_stop_ = false;

    // ---- stats
    detail::RateWindow written_, read_bytes_, hashed_, io_us_, hash_us_, reads_total_, reads_hit_;
    detail::LatencyWindow write_lat_, read_lat_;
    std::atomic<u64> total_written_{0}, total_read_{0}, total_hashed_{0};
};

}  // namespace mn::storage
