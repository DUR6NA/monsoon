#include "storage/file_pool.hpp"

#include <vector>

namespace mn::storage::detail {

std::shared_ptr<File> FilePool::acquire(u32 storage, u32 file, const std::string& path, bool writable,
                                        const CreateOptions* create, Error& err) {
    err = {};
    const u64 k = key(storage, file);
    {
        std::lock_guard lk(mu_);
        auto it = map_.find(k);
        if (it != map_.end() && (!writable || it->second.file->writable()) && it->second.file->path() == path) {
            lru_.splice(lru_.begin(), lru_, it->second.lru);
            return it->second.file;
        }
    }
    auto f = std::make_shared<File>(File::open(path, writable, writable ? create : nullptr, err));
    if (err) return nullptr;
    std::vector<std::shared_ptr<File>> closed;  // destroyed outside the lock
    std::lock_guard lk(mu_);
    auto it = map_.find(k);
    if (it != map_.end()) {
        // Someone raced us. Keep theirs if it is good enough, else replace it.
        if ((!writable || it->second.file->writable()) && it->second.file->path() == path) {
            lru_.splice(lru_.begin(), lru_, it->second.lru);
            closed.push_back(std::move(f));
            return it->second.file;
        }
        closed.push_back(std::move(it->second.file));
        it->second.file = f;
        lru_.splice(lru_.begin(), lru_, it->second.lru);
        return f;
    }
    lru_.push_front(k);
    map_.emplace(k, Entry{f, lru_.begin()});
    evict_locked(closed);
    return f;
}

void FilePool::evict_locked(std::vector<std::shared_ptr<File>>& closed) {
    while (map_.size() > max_open_) {
        u64 victim = lru_.back();
        lru_.pop_back();
        auto it = map_.find(victim);
        if (it != map_.end()) {
            closed.push_back(std::move(it->second.file));
            map_.erase(it);
        }
    }
}

void FilePool::release_file(u32 storage, u32 file) {
    std::shared_ptr<File> f;
    std::lock_guard lk(mu_);
    auto it = map_.find(key(storage, file));
    if (it == map_.end()) return;
    f = std::move(it->second.file);
    lru_.erase(it->second.lru);
    map_.erase(it);
}

void FilePool::release_storage(u32 storage) {
    std::vector<std::shared_ptr<File>> closed;
    std::lock_guard lk(mu_);
    for (auto it = map_.begin(); it != map_.end();) {
        if (static_cast<u32>(it->first >> 32) == storage) {
            closed.push_back(std::move(it->second.file));
            lru_.erase(it->second.lru);
            it = map_.erase(it);
        } else {
            ++it;
        }
    }
}

void FilePool::release_all() {
    std::vector<std::shared_ptr<File>> closed;
    std::lock_guard lk(mu_);
    for (auto& [k, e] : map_) closed.push_back(std::move(e.file));
    map_.clear();
    lru_.clear();
}

size_t FilePool::open_count() const {
    std::lock_guard lk(mu_);
    return map_.size();
}

}  // namespace mn::storage::detail
