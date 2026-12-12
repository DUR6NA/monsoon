// Exclusive storage operations: recheck, move, delete, rename, priorities
// (part-file export), release and remove. Each runs as an exclusive job, so no
// other job of the same storage touches its files meanwhile.
#include <algorithm>
#include <set>

#include "base/log.hpp"
#include "base/strings.hpp"
#include "base/thread_pool.hpp"
#include "crypto/sha1.hpp"
#include "storage/disk_io_impl.hpp"
#include "storage/file_io.hpp"
#include "storage/merkle.hpp"

namespace mn::storage {

using namespace detail;

namespace {

// Resolves a BEP 47 symlink target (relative to the link's directory) and
// checks that it stays inside the torrent.
bool symlink_target_safe(std::string_view link_rel, std::string_view target) {
    if (target.empty() || target.front() == '/' || target.find('\\') != std::string_view::npos ||
        target.find(':') != std::string_view::npos || target.find('\0') != std::string_view::npos)
        return false;
    std::vector<std::string_view> stack = split(link_rel, '/');
    if (!stack.empty()) stack.pop_back();  // the link's own name
    for (std::string_view c : split(target, '/')) {
        if (c == "." || c.empty()) continue;
        if (c == "..") {
            if (stack.empty()) return false;
            stack.pop_back();
        } else {
            stack.push_back(c);
        }
    }
    return true;
}

bool all_zero(const u8* p, size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (p[i]) return false;
    return true;
}

}  // namespace

void DiskIo::Impl::close_storage_files(StorageState& st) {
    pool_.release_storage(st.id);
    st.part->close();
}

void DiskIo::Impl::remove_empty_dirs(const std::string& root, const std::vector<std::string>& rel_paths) {
    std::set<std::string> dirs;
    for (const auto& rel : rel_paths)
        for (size_t p = rel.find('/'); p != std::string::npos; p = rel.find('/', p + 1)) dirs.insert(rel.substr(0, p));
    std::vector<std::string> ordered(dirs.begin(), dirs.end());
    // Deepest first, so parents empty out before we try them.
    std::sort(ordered.begin(), ordered.end(), [](const std::string& a, const std::string& b) {
        return std::count(a.begin(), a.end(), '/') > std::count(b.begin(), b.end(), '/');
    });
    for (const auto& d : ordered) remove_dir_if_empty(join_path(root, d));
}

// ---------------------------------------------------------------------------
// Recheck
// ---------------------------------------------------------------------------

void DiskIo::Impl::run_check(const StoragePtr& st, const PieceHashProvider& hashes, const CheckProgress& progress,
                             const CheckHandler& done) {
    const FileLayout& L = *st->layout;
    const u32 n = L.num_pieces();
    Error first_error = flush_storage_sync(st);
    rcache_.invalidate_storage(st->id);

    // Fast path: pieces touching missing or short files are missing.
    std::vector<PathInfo> info(L.num_files());
    for (size_t i = 0; i < L.num_files(); ++i) {
        const FileEntry& f = L.file(i);
        if (f.pad || f.size == 0) continue;
        Error se;
        info[i] = stat_path(st->full_paths[i], &se);
        if (se && !first_error) first_error = se;
    }
    std::vector<u8> candidate(n, 1);
    u32 to_hash = 0;
    for (u32 p = 0; p < n; ++p) {
        L.for_each_slice(p, 0, L.piece_size(p), [&](const FileSlice& s) {
            if (s.pad || !candidate[p]) return;
            const PathInfo& fi = info[s.file];
            const bool on_disk = fi.exists && !fi.is_dir && fi.size >= s.file_offset + s.size;
            if (st->prio[s.file] == 0) {
                if (!on_disk && !st->part->has_piece(p)) candidate[p] = 0;
            } else if (!on_disk) {
                candidate[p] = 0;
            }
        });
        to_hash += candidate[p];
    }
    // Tell the OS we're about to stream these files (bigger read-ahead on Linux).
    for (size_t i = 0; i < L.num_files(); ++i) {
        if (!info[i].exists || info[i].is_dir || st->prio[i] == 0) continue;
        Error oe;
        if (auto f = pool_.acquire(st->id, static_cast<u32>(i), st->full_paths[i], false, nullptr, oe))
            f->advise_sequential();
    }

    Bitfield have(n);
    std::mutex mu;  // guards have, first_error, last_progress
    std::atomic<u32> next{0};
    std::atomic<u32> checked{0};
    TimePoint last_progress = Clock::now();
    auto work = [&] {
        Bytes buf;
        Hash20 v1;
        std::vector<Hash32> v2;
        for (;;) {
            if (st->abort.load(std::memory_order_relaxed)) return;
            const u32 p = next.fetch_add(1);
            if (p >= n) return;
            bool ok = false;
            if (candidate[p] && hashes) {
                const ExpectedPieceHash exp = hashes(p);
                const bool v2_ok_layout = exp.has_v2 && L.v2_aligned() && L.v2_file_of_piece(p) >= 0;
                if ((exp.has_v1 || exp.has_v2) && (!exp.has_v2 || v2_ok_layout)) {
                    Error e = hash_from_disk(*st, p, exp.has_v1, exp.has_v2, buf, v1, v2);
                    if (e) {
                        if (e.code != Errc::file_not_found) {
                            std::lock_guard lk(mu);
                            if (!first_error) first_error = e;
                        }
                    } else {
                        ok = true;
                        if (exp.has_v1 && v1 != exp.v1) ok = false;
                        if (ok && exp.has_v2) {
                            const FileEntry& f = L.file(static_cast<size_t>(L.v2_file_of_piece(p)));
                            ok = merkle::piece_root(v2, f.size, L.piece_length()) == exp.v2;
                        }
                    }
                }
            }
            const u32 c = checked.fetch_add(1) + 1;
            std::lock_guard lk(mu);
            if (ok) have.set(p);
            const TimePoint now = Clock::now();
            if (progress && (now - last_progress >= Millis(100) || c == n)) {
                last_progress = now;
                post_cb(progress, c, n);
            }
        }
    };
    const size_t helpers = std::min<size_t>(nthreads_, std::max<u32>(to_hash, 1)) - 1;
    std::vector<std::thread> threads;
    threads.reserve(helpers);
    for (size_t i = 0; i < helpers; ++i)
        threads.emplace_back([&, i] {
            set_current_thread_name("mn-check-" + std::to_string(i));
            work();
        });
    work();
    for (auto& t : threads) t.join();

    if (st->abort.load()) {
        post_cb(done, Error(Errc::aborted, "check cancelled"), std::move(have));
        return;
    }
    if (Error e = create_special_files(*st); e && !first_error) first_error = e;
    if (first_error) set_error(*st, first_error);
    post_cb(done, first_error, std::move(have));
}

Error DiskIo::Impl::create_special_files(StorageState& st) {
    const FileLayout& L = *st.layout;
    Error first;
    for (size_t i = 0; i < L.num_files(); ++i) {
        const FileEntry& f = L.file(i);
        if (f.pad || f.size != 0 || st.prio[i] == 0) continue;
        const std::string& path = st.full_paths[i];
        if (stat_path(path).exists) continue;
        if (!f.symlink_target.empty()) {
            if (!symlink_target_safe(st.rel_paths[i], f.symlink_target)) {
                MN_WARN("storage", "not creating symlink \"{}\": target \"{}\" leaves the torrent", path,
                        f.symlink_target);
                continue;
            }
            const std::string resolved = join_path(parent_path(path), f.symlink_target);
            if (Error e = create_symlink(path, f.symlink_target, stat_path(resolved).is_dir))
                MN_WARN("storage", "{}", e.message());  // e.g. no symlink privilege on Windows
            continue;
        }
        CreateOptions co = create_options(st, static_cast<u32>(i));
        Error e;
        File::open(path, true, &co, e);
        if (e && !first) first = e;
    }
    return first;
}

// ---------------------------------------------------------------------------
// Move
// ---------------------------------------------------------------------------

Error DiskIo::Impl::copy_and_verify(StorageState& st, const std::string& from, const std::string& to, bool replace,
                                    u64& done, u64 total, const MoveProgress& progress, TimePoint& last_progress) {
    Error e;
    File src = File::open(from, false, nullptr, e);
    if (e) return e;
    if (replace) {
        if (Error re = remove_file(to)) return re;
    }
    CreateOptions co;
    co.sparse = true;
    bool created = false;
    File dst = File::open(to, true, &co, e, &created);
    if (e) return e;
    if (!created) return Error(Errc::io_error, "copy to \"" + to + "\": destination already exists");
    Bytes buf(4u << 20);
    crypto::Sha1 src_hash;
    u64 off = 0;
    for (;;) {
        if (st.abort.load(std::memory_order_relaxed)) return Error(Errc::aborted, "move cancelled");
        size_t got = 0;
        if (Error re = src.read_at(off, buf, got)) return re;
        if (got == 0) break;
        src_hash.update({buf.data(), got});
        // Skip all-zero chunks: the destination is sparse, holes read as zeros.
        if (!all_zero(buf.data(), got)) {
            if (Error we = dst.write_at(off, {buf.data(), got})) return we;
        }
        off += got;
        done += got;
        const TimePoint now = Clock::now();
        if (progress && now - last_progress >= Millis(100)) {
            last_progress = now;
            post_cb(progress, done, total);
        }
    }
    if (Error se = dst.set_size(off)) return se;
    if (Error se = dst.sync()) return se;
    // Verify the copy by reading it back.
    crypto::Sha1 dst_hash;
    for (u64 pos = 0;;) {
        size_t got = 0;
        if (Error re = dst.read_at(pos, buf, got)) return re;
        if (got == 0) break;
        dst_hash.update({buf.data(), got});
        pos += got;
    }
    if (dst_hash.finish() != src_hash.finish())
        return Error(Errc::io_error, "copy to \"" + to + "\": verification failed (data differs after copying)");
    return {};
}

void DiskIo::Impl::run_move(const StoragePtr& st, const std::string& dest, MovePolicy policy,
                            const MoveProgress& progress, const Handler& cb) {
    if (dest.empty()) return post_cb(cb, Error(Errc::invalid_argument, "empty destination path"));
    const std::string old_root = st->save_path;
    if (normalize_for_compare(dest) == normalize_for_compare(old_root)) return post_cb(cb, Error{});
    if (Error fe = flush_storage_sync(st)) return post_cb(cb, fe);
    close_storage_files(*st);
    rcache_.invalidate_storage(st->id);

    const FileLayout& L = *st->layout;
    struct Item {
        std::string from, to;
        u64 size;
        bool replace = false;
        bool skip = false;
    };
    std::vector<Item> items;
    u64 total = 0;
    for (size_t i = 0; i < L.num_files(); ++i) {
        if (L.file(i).pad) continue;
        Error se;
        PathInfo pi = stat_path(st->full_paths[i], &se);
        if (se) return post_cb(cb, se);
        if (!pi.exists || pi.is_dir) continue;
        items.push_back(Item{st->full_paths[i], join_path(dest, st->rel_paths[i]), pi.size});
        total += pi.size;
    }
    const bool part_moves = normalize_for_compare(st->part_dir) == normalize_for_compare(old_root);
    const std::string old_part = join_path(st->part_dir, st->part_name);
    const std::string new_part = join_path(dest, st->part_name);
    if (part_moves) {
        PathInfo pi = stat_path(old_part);
        if (pi.exists && !pi.is_dir) {
            items.push_back(Item{old_part, new_part, pi.size});
            total += pi.size;
        }
    }
    for (auto& it : items) {
        PathInfo d = stat_path(it.to);
        if (!d.exists) continue;
        if (policy == MovePolicy::fail_if_exists)
            return post_cb(cb, Error(Errc::io_error, "move: \"" + it.to + "\" already exists (nothing was moved)"));
        if (policy == MovePolicy::keep_existing)
            it.skip = true;
        else
            it.replace = true;
    }
    if (Error de = create_directories(dest)) return post_cb(cb, de);

    std::vector<const Item*> renamed, copied;
    auto rollback = [&] {
        for (auto it = renamed.rbegin(); it != renamed.rend(); ++it) {
            bool xdev = false;
            if (Error e = rename_file((*it)->to, (*it)->from, false, &xdev))
                MN_ERROR("storage", "move rollback failed: {}", e.message());
        }
        for (const Item* c : copied) (void)remove_file(c->to);
        remove_empty_dirs(dest, st->rel_paths);
    };
    u64 done = 0;
    TimePoint last_progress = Clock::now();
    for (const Item& it : items) {
        if (it.skip) continue;
        if (st->abort.load()) {
            rollback();
            return post_cb(cb, Error(Errc::aborted, "move cancelled"));
        }
        bool xdev = false;
        Error e = rename_file(it.from, it.to, it.replace, &xdev);
        if (!e) {
            renamed.push_back(&it);
            done += it.size;
            continue;
        }
        if (!xdev) {
            rollback();
            set_error(*st, e);
            return post_cb(cb, e);
        }
        e = copy_and_verify(*st, it.from, it.to, it.replace, done, total, progress, last_progress);
        if (e) {
            (void)remove_file(it.to);
            rollback();
            set_error(*st, e);
            return post_cb(cb, e);
        }
        copied.push_back(&it);
    }
    // Commit: everything is in place; drop the sources of copied files.
    for (const Item* c : copied)
        if (Error e = remove_file(c->from))
            MN_WARN("storage", "moved, but could not remove the original: {}", e.message());
    remove_empty_dirs(old_root, st->rel_paths);
    st->save_path = dest;
    for (size_t i = 0; i < L.num_files(); ++i) st->full_paths[i] = join_path(dest, st->rel_paths[i]);
    if (part_moves) {
        st->part_dir = dest;
        st->part->set_path(new_part);
    }
    {
        std::lock_guard lk(st->err_mu);
        st->save_path_snapshot = dest;
    }
    if (progress) post_cb(progress, total, total);
    post_cb(cb, Error{});
}

// ---------------------------------------------------------------------------
// Delete / rename / priorities / release / remove
// ---------------------------------------------------------------------------

void DiskIo::Impl::run_delete(const StoragePtr& st, const Handler& cb) {
    drop_storage_cache(st->id, Error(Errc::aborted, "files deleted"));
    close_storage_files(*st);
    const FileLayout& L = *st->layout;
    Error first;
    for (size_t i = 0; i < L.num_files(); ++i) {
        if (L.file(i).pad) continue;
        Error e = remove_file(st->full_paths[i]);
        if (e && !first) first = e;
    }
    if (Error e = st->part->remove(); e && !first) first = e;
    remove_empty_dirs(st->save_path, st->rel_paths);
    if (first) set_error(*st, first);
    post_cb(cb, first);
}

void DiskIo::Impl::run_rename(const StoragePtr& st, u32 file, const std::string& rel, const Handler& cb) {
    const FileLayout& L = *st->layout;
    if (file >= L.num_files() || L.file(file).pad)
        return post_cb(cb, Error(Errc::invalid_argument, "rename: no such file"));
    if (Error e = validate_relative_path(rel)) return post_cb(cb, e);
    const std::string key = to_lower(rel);
    for (size_t i = 0; i < L.num_files(); ++i) {
        if (i == file || L.file(i).pad) continue;
        const std::string other = to_lower(st->rel_paths[i]);
        if (other == key || starts_with(other, key + "/") || starts_with(key, other + "/"))
            return post_cb(cb, Error(Errc::invalid_argument, "rename: \"" + rel + "\" collides with another file"));
    }
    if (Error fe = flush_storage_sync(st)) return post_cb(cb, fe);
    pool_.release_file(st->id, file);
    rcache_.invalidate_storage(st->id);
    const std::string from = st->full_paths[file];
    const std::string to = join_path(st->save_path, rel);
    if (stat_path(from).exists && normalize_for_compare(from) != normalize_for_compare(to)) {
        bool xdev = false;
        Error e = rename_file(from, to, false, &xdev);
        if (e && xdev) {
            u64 done = 0;
            TimePoint last = Clock::now();
            e = copy_and_verify(*st, from, to, false, done, 0, {}, last);
            if (e)
                (void)remove_file(to);
            else
                (void)remove_file(from);
        }
        if (e) {
            set_error(*st, e);
            return post_cb(cb, e);
        }
        remove_empty_dirs(st->save_path, {st->rel_paths[file]});
    }
    st->rel_paths[file] = rel;
    st->full_paths[file] = to;
    post_cb(cb, Error{});
}

Error DiskIo::Impl::export_from_part_file(StorageState& st, u32 file) {
    const FileLayout& L = *st.layout;
    const FileEntry& f = L.file(file);
    const PieceRange r = L.file_piece_range(file);
    Bytes buf;
    for (u32 p = r.first; p < r.end; ++p) {
        if (!st.part->has_piece(p)) continue;
        const u64 pstart = L.piece_offset(p);
        const u64 s = std::max(f.offset, pstart);
        const u64 e = std::min(f.offset + f.size, pstart + L.piece_size(p));
        buf.resize(static_cast<size_t>(e - s));
        bool found = false;
        if (Error re = st.part->read(p, static_cast<u32>(s - pstart), buf, found)) return re;
        if (!found) continue;
        CreateOptions co = create_options(st, file);
        Error oe;
        auto fh = pool_.acquire(st.id, file, st.full_paths[file], true, &co, oe);
        if (oe) return oe;
        if (Error we = fh->write_at(s - f.offset, buf)) return we;
    }
    return {};
}

void DiskIo::Impl::run_set_priorities(const StoragePtr& st, std::vector<u8> prio, const Handler& cb) {
    const FileLayout& L = *st->layout;
    if (prio.size() != L.num_files())
        return post_cb(cb, Error(Errc::invalid_argument, "file priority count does not match the file count"));
    // Cached blocks were routed with the old priorities; write them out first.
    Error first = flush_storage_sync(st);
    rcache_.invalidate_storage(st->id);
    // Files becoming wanted: move their bytes out of the part file. A file
    // whose export fails stays unwanted internally, so its data keeps being
    // read from (and written to) the part file and nothing is lost.
    for (size_t i = 0; i < L.num_files(); ++i) {
        if (L.file(i).pad || st->prio[i] != 0 || prio[i] == 0) continue;
        if (Error e = export_from_part_file(*st, static_cast<u32>(i))) {
            if (!first) first = e;
            prio[i] = 0;
        }
    }
    // Free slots no longer holding any unwanted file's bytes.
    if (st->part->used_slots() > 0) {
        for (u32 p = 0; p < L.num_pieces(); ++p) {
            if (!st->part->has_piece(p)) continue;
            bool still_needed = false;
            L.for_each_slice(p, 0, L.piece_size(p), [&](const FileSlice& s) {
                if (!s.pad && prio[s.file] == 0) still_needed = true;
            });
            if (!still_needed) {
                if (Error e = st->part->free_piece(p); e && !first) first = e;
            }
        }
    }
    st->prio = std::move(prio);
    if (first) set_error(*st, first);
    post_cb(cb, first);
}

void DiskIo::Impl::run_release(const StoragePtr& st, const Handler& cb) {
    Error e = flush_storage_sync(st);
    close_storage_files(*st);
    rcache_.invalidate_storage(st->id);
    post_cb(cb, e);
}

void DiskIo::Impl::run_remove(const StoragePtr& st, const Handler& cb) {
    {
        std::lock_guard lk(cache_mu_);
        st->cache_closed = true;
    }
    Error e = flush_storage_sync(st);
    drop_storage_cache(st->id, Error(Errc::aborted, "storage removed"));
    close_storage_files(*st);
    {
        std::lock_guard lk(storages_mu_);
        storages_.erase(st->id);
    }
    {
        std::lock_guard lk(sched_mu_);
        st->removed = true;  // the worker drains (cancels) whatever is still queued
    }
    post_cb(cb, e);
}

}  // namespace mn::storage
