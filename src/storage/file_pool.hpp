// Internal: LRU cache of open file handles shared by all storages. Handles are
// reference counted, so evicting one that another thread is using only closes
// it once that thread is done. Opening happens outside the pool lock.
#pragma once

#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

#include "storage/file_io.hpp"

namespace mn::storage::detail {

class FilePool {
public:
    explicit FilePool(size_t max_open) : max_open_(max_open < 4 ? 4 : max_open) {}

    // Returns an open handle for (storage, file). A cached read-only handle is
    // replaced when `writable` is requested. `create` (with writable) creates
    // the file and its directories if missing.
    std::shared_ptr<File> acquire(u32 storage, u32 file, const std::string& path, bool writable,
                                  const CreateOptions* create, Error& err);

    void release_file(u32 storage, u32 file);
    void release_storage(u32 storage);
    void release_all();
    size_t open_count() const;

private:
    static u64 key(u32 s, u32 f) { return (static_cast<u64>(s) << 32) | f; }
    struct Entry {
        std::shared_ptr<File> file;
        std::list<u64>::iterator lru;
    };
    void evict_locked(std::vector<std::shared_ptr<File>>& closed);

    const size_t max_open_;
    mutable std::mutex mu_;
    std::unordered_map<u64, Entry> map_;
    std::list<u64> lru_;  // front = most recently used
};

}  // namespace mn::storage::detail
