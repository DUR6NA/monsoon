// Asynchronous disk I/O for torrents.
//
// THREADING
//  * Public methods are thread-safe and never block on disk I/O. They are
//    normally called from the network thread. async_write() inserts the block
//    into the write cache immediately (a short lock), everything else is
//    queued as a job for the worker pool.
//  * Every completion callback is delivered through the `post` function given
//    to the constructor (normally "run this on the network thread"), never
//    re-entrantly from the call that registered it, and never after the
//    DiskIo has been destroyed. `post` itself is called from worker threads,
//    so it must be thread-safe.
//  * Jobs of one storage run in submission order with respect to exclusive
//    operations (check, move, delete, rename, priorities, release, remove,
//    flush): those wait for earlier jobs of the storage and block later ones.
//    Reads, hashes and cache flushes of a storage run in parallel.
//
// WRITE PATH
//  Blocks go to a per-piece write cache. Pieces are hashed progressively on
//  the disk threads as contiguous data arrives, so async_hash_piece() normally
//  completes without reading anything back. Adjacent blocks are coalesced into
//  large writes when a piece completes, when the cache passes its flush mark
//  (oldest pieces first), when a partial piece has been idle, or on flush().
//  A write callback fires once that block is on disk (or failed).
//  async_hash_piece() fires only after the piece's cached data has been
//  written, so "hash ok" also means "durable on disk"; a failed write of any
//  block of the piece is reported as that hash's error.
//
// BACK-PRESSURE AND DIAGNOSTICS
//  should_throttle_downloads() turns true when the write cache passes its
//  high-water mark: the engine should stop issuing block requests until it
//  turns false. stats() explains where time goes (queue depths, latencies,
//  throughput, disk_bound / hash_bound).
#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/bitfield.hpp"
#include "base/error.hpp"
#include "base/hash.hpp"
#include "base/types.hpp"
#include "storage/file_layout.hpp"

namespace mn::storage {

using StorageId = u32;
inline constexpr StorageId kInvalidStorage = 0;

enum class Allocation : u8 {
    sparse,  // files grow as data arrives (sparse where the file system supports it)
    full,    // reserve each file's full size when it is created
};

struct StorageParams {
    std::string save_path;                    // UTF-8 directory the torrent's paths are relative to
    std::shared_ptr<const FileLayout> layout;
    std::vector<u8> file_priorities;          // per file; 0 = don't download. Empty = all wanted
    Allocation allocation = Allocation::sparse;
    std::string part_file_dir;                // where "<name>.parts" lives; empty = save_path
    bool v1_hashes = true;                    // compute SHA-1 piece hashes
    bool v2_hashes = false;                   // compute SHA-256 16 KiB block hashes (layout must be v2-aligned)
    std::string name_for_partfile;            // "<name>.parts"; empty = "torrent"
};

// What a piece must hash to (for async_check_files). For v2, `v2` is the
// piece-layer hash (or the file's pieces_root for files that fit in one
// piece); see merkle::piece_root().
struct ExpectedPieceHash {
    bool has_v1 = false;
    Hash20 v1;
    bool has_v2 = false;
    Hash32 v2;
};
// Called concurrently from disk threads: must be thread-safe and non-blocking.
using PieceHashProvider = std::function<ExpectedPieceHash(u32 piece)>;

enum class MovePolicy : u8 {
    fail_if_exists,    // abort (nothing moved) if a destination file exists
    replace_existing,  // overwrite destination files
    keep_existing,     // leave existing destination files alone and use them; their sources stay
};

struct DiskIoConfig {
    size_t threads = 0;                 // 0 = clamp(hardware threads, 2, 8)
    u64 cache_size = 128ull << 20;      // write + read cache budget; also capped at physical RAM / 8
    size_t max_open_files = 256;
    u32 read_ahead = 256 * 1024;        // read cache unit (bytes read per miss)
    u32 read_cache_percent = 25;        // share of cache_size usable by the read cache
    Millis disk_bound_after{1000};      // saturation must last this long to raise disk_bound / hash_bound
    Millis idle_flush_after{15000};     // partial pieces untouched this long are written out
};

struct DiskStats {
    // Queues
    size_t queued_read_jobs = 0;
    size_t queued_hash_jobs = 0;
    size_t queued_flush_jobs = 0;
    size_t queued_check_jobs = 0;
    size_t queued_other_jobs = 0;       // move/delete/rename/priorities/release/remove/flush
    size_t running_jobs = 0;
    size_t threads = 0;
    // Cache
    u64 cache_limit = 0;                // effective cache budget
    u64 write_cache_bytes = 0;          // block data held in the write cache
    u64 write_cache_dirty_bytes = 0;    // of which not yet on disk
    u64 write_cache_blocks = 0;
    u64 read_cache_bytes = 0;
    double read_cache_hit_rate = 0;     // async_reads served without touching the disk, last ~5 s
    bool throttle_downloads = false;
    // Latency of individual disk operations over the last ~5 s, milliseconds
    double write_latency_avg_ms = 0, write_latency_p95_ms = 0;
    double read_latency_avg_ms = 0, read_latency_p95_ms = 0;
    // Throughput over the last ~5 s, bytes per second
    double write_rate = 0, read_rate = 0, hash_rate = 0;
    // Share of worker time (0..1) spent in disk syscalls vs hashing, last ~5 s
    double io_busy = 0, hash_busy = 0;
    // All workers busy with work waiting (or write cache over its high-water
    // mark) for longer than disk_bound_after, and mostly waiting on the disk
    // (disk_bound) or mostly hashing (hash_bound).
    bool disk_bound = false;
    bool hash_bound = false;
    u64 total_written = 0, total_read = 0, total_hashed = 0;
    size_t open_files = 0;
    // Most recent error per storage (cleared with clear_error()).
    std::vector<std::pair<StorageId, Error>> storage_errors;
};

class DiskIo {
public:
    using Post = std::function<void(std::function<void()>)>;
    using Handler = std::function<void(Error)>;
    using WriteHandler = std::function<void(Error)>;
    using HashHandler = std::function<void(Error, Hash20 v1, std::vector<Hash32> v2_block_hashes)>;
    using ReadHandler = std::function<void(Error, Bytes)>;
    using CheckProgress = std::function<void(u32 pieces_checked, u32 total)>;
    using CheckHandler = std::function<void(Error, Bitfield have)>;
    using MoveProgress = std::function<void(u64 bytes_done, u64 bytes_total)>;

    DiskIo(DiskIoConfig config, Post post_to_network_thread);
    // Writes out everything still in the write cache, cancels queued jobs
    // (their callbacks are dropped) and joins the workers.
    ~DiskIo();
    DiskIo(const DiskIo&) = delete;
    DiskIo& operator=(const DiskIo&) = delete;

    // Returns kInvalidStorage (and sets *error) for an invalid layout, unsafe
    // paths, mismatched priorities or v2 hashing on an unaligned layout.
    StorageId add_storage(StorageParams params, Error* error = nullptr);

    // `block` must lie inside the piece. Writes to pad files are dropped;
    // bytes of priority-0 files go to the part file.
    void async_write(StorageId id, u32 piece, u32 offset, Bytes block, WriteHandler cb);
    // SHA-1 of the piece (if v1_hashes) and SHA-256 of each 16 KiB block of
    // its file data (if v2_hashes; the last block of a file may be short).
    void async_hash_piece(StorageId id, u32 piece, HashHandler cb);
    // SHA-256 of each 16 KiB block of the piece's file data, read from disk
    // whatever the storage's hash settings (answering BEP 52 hash requests
    // for pieces we have). Needs a v2-aligned layout; v1 is always zero.
    void async_block_hashes(StorageId id, u32 piece, HashHandler cb);
    // Forgets cached (not yet written) data of a piece, e.g. after its hash
    // failed. Pending write callbacks of dropped blocks get Errc::aborted.
    void clear_piece(StorageId id, u32 piece);
    // Seeding reads (served from the write cache when the data is still there).
    void async_read(StorageId id, u32 piece, u32 offset, u32 length, ReadHandler cb);
    // Full recheck. Missing or short files mark their pieces missing without
    // reading. `progress` is rate limited (~10 per second). On completion,
    // zero-length files and BEP 47 symlinks of wanted files are created.
    void async_check_files(StorageId id, PieceHashProvider hashes, CheckProgress progress, CheckHandler done);
    void async_move(StorageId id, std::string new_save_path, MoveProgress progress, Handler cb,
                    MovePolicy policy = MovePolicy::fail_if_exists);
    void async_delete_files(StorageId id, Handler cb);
    void async_rename_file(StorageId id, u32 file_index, std::string new_relative_path, Handler cb);
    void set_file_priorities(StorageId id, std::vector<u8> priorities, Handler cb = {});
    // Writes cached data and closes the storage's file handles.
    void release_files(StorageId id, Handler cb = {});
    // Writes cached data, closes files and forgets the storage. Cancels a
    // running recheck. Later jobs for `id` fail with Errc::aborted.
    void remove_storage(StorageId id, Handler cb = {});
    // Completes once everything queued before it is done and all cached data
    // of the storage is on disk.
    void flush(StorageId id, Handler cb);

    bool should_throttle_downloads() const;
    DiskStats stats() const;
    Error storage_error(StorageId id) const;
    void clear_error(StorageId id);
    // Current save path (reflects completed moves).
    std::string save_path(StorageId id) const;

    struct Impl;

private:
    std::shared_ptr<Impl> impl_;
};

}  // namespace mn::storage
