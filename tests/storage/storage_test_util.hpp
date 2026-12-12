// Helpers shared by the storage tests: a fake network thread, temp dirs and
// synthetic torrents with known contents.
#pragma once

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <optional>
#include <functional>
#include <mutex>
#include <random>
#include <string>

#include "base/fs.hpp"
#include "base/random.hpp"
#include "base/test.hpp"
#include "crypto/sha1.hpp"
#include "storage/disk_io.hpp"
#include "storage/file_layout.hpp"
#include "storage/merkle.hpp"

namespace mn::storage::test_util {

// Stands in for the network thread: callbacks posted by DiskIo are queued and
// run by the test thread inside run_until().
class Loop {
public:
    DiskIo::Post poster() {
        return [this](std::function<void()> f) {
            {
                std::lock_guard lk(mu_);
                q_.push_back(std::move(f));
            }
            cv_.notify_one();
        };
    }
    bool run_until(const std::function<bool()>& done, Millis timeout = Millis(120000)) {
        const auto deadline = Clock::now() + timeout;
        while (!done()) {
            std::function<void()> f;
            {
                std::unique_lock lk(mu_);
                if (!cv_.wait_until(lk, deadline, [&] { return !q_.empty(); })) return done();
                f = std::move(q_.front());
                q_.pop_front();
            }
            f();
        }
        return true;
    }
    size_t pending() {
        std::lock_guard lk(mu_);
        return q_.size();
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> q_;
};

// A scratch directory under the current working directory (the build tree
// when run by ctest), removed on destruction.
struct TempDir {
    std::string path;
    explicit TempDir(const std::string& tag) {
        const std::string base = fs::to_utf8(std::filesystem::current_path());
        path = fs::join(base, "mn-storage-" + tag + "-" + std::to_string(random_u64() % 1000000000));
        std::error_code ec;
        std::filesystem::remove_all(fs::to_path(path), ec);
        std::filesystem::create_directories(fs::to_path(path), ec);
    }
    ~TempDir() {
        std::error_code ec;
        // Clear read-only bits left by error-mapping tests before deleting.
        for (auto it = std::filesystem::recursive_directory_iterator(fs::to_path(path), ec);
             !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
            std::filesystem::permissions(it->path(), std::filesystem::perms::owner_all,
                                         std::filesystem::perm_options::add, ec);
        std::filesystem::permissions(fs::to_path(path), std::filesystem::perms::owner_all,
                                     std::filesystem::perm_options::add, ec);
        std::filesystem::remove_all(fs::to_path(path), ec);
    }
    std::string sub(const std::string& rel) const { return fs::join(path, rel); }
};

inline FileEntry fe(std::string path, u64 size, bool pad = false) {
    FileEntry f;
    f.path = std::move(path);
    f.size = size;
    f.pad = pad;
    return f;
}

struct Torrent {
    std::shared_ptr<const FileLayout> layout;
    Bytes data;  // the whole byte stream; pad files are zeros

    ByteSpan piece(u32 p) const {
        return {data.data() + layout->piece_offset(p), layout->piece_size(p)};
    }
    Hash20 piece_hash(u32 p) const { return crypto::sha1(piece(p)); }
    ByteSpan file_data(size_t i) const {
        const FileEntry& f = layout->file(i);
        return {data.data() + f.offset, static_cast<size_t>(f.size)};
    }
    // v2 expectations for piece p: block hashes and the piece-layer node.
    std::vector<Hash32> v2_blocks(u32 p) const {
        const u64 start = layout->piece_offset(p);
        return merkle::block_hashes({data.data() + start, layout->v2_piece_data_size(p)});
    }
    Hash32 v2_expected(u32 p) const {
        i64 fi = layout->v2_file_of_piece(p);
        auto blocks = merkle::block_hashes(file_data(static_cast<size_t>(fi)));
        auto layer = merkle::piece_layer(blocks, layout->piece_length());
        if (layer.empty()) return merkle::file_root(blocks);
        return layer[p - layout->file_piece_range(static_cast<size_t>(fi)).first];
    }
};

inline Torrent make_torrent(u32 piece_length, std::vector<FileEntry> files, u64 seed) {
    Torrent t;
    t.layout = std::make_shared<FileLayout>(piece_length, std::move(files));
    t.data.resize(static_cast<size_t>(t.layout->total_size()));
    std::mt19937_64 rng(seed);
    for (const auto& f : t.layout->files()) {
        if (f.pad) continue;
        for (u64 i = 0; i < f.size; ++i) t.data[static_cast<size_t>(f.offset + i)] = static_cast<u8>(rng() >> 13);
    }
    return t;
}

inline StorageParams params(const Torrent& t, const std::string& save_path) {
    StorageParams p;
    p.save_path = save_path;
    p.layout = t.layout;
    p.name_for_partfile = "test";
    return p;
}

struct BlockRef {
    u32 piece;
    u32 offset;
    u32 len;
};

inline std::vector<BlockRef> blocks_of(const FileLayout& L, const std::vector<u32>& pieces, u32 block = kBlockSize) {
    std::vector<BlockRef> out;
    for (u32 p : pieces)
        for (u32 off = 0; off < L.piece_size(p); off += block)
            out.push_back({p, off, std::min(block, L.piece_size(p) - off)});
    return out;
}

inline std::vector<u32> all_pieces(const FileLayout& L) {
    std::vector<u32> v(L.num_pieces());
    for (u32 i = 0; i < L.num_pieces(); ++i) v[i] = i;
    return v;
}

// Writes the given blocks (in the given order), flushes, and waits for every
// write callback (they fire once the data is on disk).
inline Error write_blocks(Loop& loop, DiskIo& io, StorageId id, const Torrent& t, const std::vector<BlockRef>& blocks) {
    size_t done = 0;
    bool flushed = false;
    Error first;
    for (const auto& b : blocks) {
        const u8* src = t.data.data() + t.layout->piece_offset(b.piece) + b.offset;
        io.async_write(id, b.piece, b.offset, Bytes(src, src + b.len), [&](Error e) {
            if (e && !first) first = e;
            ++done;
        });
    }
    io.flush(id, [&](Error e) {
        if (e && !first) first = e;
        flushed = true;
    });
    REQUIRE(loop.run_until([&] { return done == blocks.size() && flushed; }));
    return first;
}

inline Error write_all(Loop& loop, DiskIo& io, StorageId id, const Torrent& t, u64 shuffle_seed = 1) {
    auto blocks = blocks_of(*t.layout, all_pieces(*t.layout));
    std::mt19937_64 rng(shuffle_seed);
    std::shuffle(blocks.begin(), blocks.end(), rng);
    return write_blocks(loop, io, id, t, blocks);
}

struct HashResult {
    Error error;
    Hash20 v1;
    std::vector<Hash32> v2;
};

inline HashResult hash_piece(Loop& loop, DiskIo& io, StorageId id, u32 piece) {
    HashResult r;
    bool done = false;
    io.async_hash_piece(id, piece, [&](Error e, Hash20 v1, std::vector<Hash32> v2) {
        r = {std::move(e), v1, std::move(v2)};
        done = true;
    });
    REQUIRE(loop.run_until([&] { return done; }));
    return r;
}

inline std::pair<Error, Bytes> read(Loop& loop, DiskIo& io, StorageId id, u32 piece, u32 off, u32 len) {
    std::pair<Error, Bytes> r;
    bool done = false;
    io.async_read(id, piece, off, len, [&](Error e, Bytes b) {
        r = {std::move(e), std::move(b)};
        done = true;
    });
    REQUIRE(loop.run_until([&] { return done; }));
    return r;
}

inline Error wait_handler(Loop& loop, const std::function<void(DiskIo::Handler)>& start) {
    Error r;
    bool done = false;
    start([&](Error e) {
        r = std::move(e);
        done = true;
    });
    REQUIRE(loop.run_until([&] { return done; }));
    return r;
}

inline std::pair<Error, Bitfield> check(Loop& loop, DiskIo& io, StorageId id, const Torrent& t, bool v1 = true,
                                        bool v2 = false) {
    std::pair<Error, Bitfield> r;
    bool done = false;
    auto provider = [&t, v1, v2](u32 p) {
        ExpectedPieceHash e;
        if (v1) {
            e.has_v1 = true;
            e.v1 = t.piece_hash(p);
        }
        if (v2 && t.layout->v2_file_of_piece(p) >= 0) {
            e.has_v2 = true;
            e.v2 = t.v2_expected(p);
        }
        return e;
    };
    io.async_check_files(id, provider, {}, [&](Error e, Bitfield b) {
        r = {std::move(e), std::move(b)};
        done = true;
    });
    REQUIRE(loop.run_until([&] { return done; }));
    return r;
}

// Reads a whole file with a sharing-friendly stream (base's fopen-based
// helper uses _wfopen_s, which refuses files another handle has open for
// writing, as DiskIo's handle cache does).
inline std::optional<Bytes> slurp(const std::string& path) {
    std::ifstream in(fs::to_path(path), std::ios::binary);
    if (!in) return std::nullopt;
    Bytes out((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return out;
}

inline bool file_equals(const std::string& path, ByteSpan expected) {
    auto got = slurp(path);
    return got && got->size() == expected.size() &&
           (expected.empty() || std::memcmp(got->data(), expected.data(), expected.size()) == 0);
}

}  // namespace mn::storage::test_util
