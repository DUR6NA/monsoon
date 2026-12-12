// Internal: thin, error-mapped wrappers over the OS file APIs used by storage.
// Windows: CreateFileW with FILE_SHARE_READ|WRITE|DELETE, positional
// ReadFile/WriteFile via OVERLAPPED offsets on a synchronous handle,
// long paths via the "\\?\" prefix, FSCTL_SET_SPARSE. Linux: open/pread/pwrite, fallocate,
// posix_fadvise. All paths are UTF-8; all errors carry the path.
#pragma once

#include <string>
#include <string_view>

#include "base/error.hpp"
#include "base/types.hpp"

namespace mn::storage::detail {

// Native separator ('\\' on Windows, '/' elsewhere).
char path_sep();
// Joins a base directory and a '/'-separated relative path using native separators.
std::string join_path(std::string_view base, std::string_view rel);
// Directory part of a path ("" if none).
std::string parent_path(std::string_view path);
// Canonical-ish comparison key for "is this the same location" checks.
std::string normalize_for_compare(std::string_view path);

// Maps a native error to one of disk_full / permission_denied / file_not_found /
// io_error, with "<op> "<path>": <OS message>" as detail.
Error disk_error(int native, std::string_view op, std::string_view path);
int last_error();

struct CreateOptions {
    bool sparse = true;       // Windows: FSCTL_SET_SPARSE on creation
    bool preallocate = false; // reserve the full size (Linux fallocate, Windows allocation + EOF)
    u64 size = 0;             // final size, for preallocation
    bool executable = false;  // POSIX: create with mode 0777 (umask applies)
    bool hidden = false;      // Windows: FILE_ATTRIBUTE_HIDDEN
};

class File {
public:
    File() = default;
    ~File();
    File(File&& o) noexcept;
    File& operator=(File&& o) noexcept;
    File(const File&) = delete;
    File& operator=(const File&) = delete;

    // Opens `path`. With `create`, the file (and missing parent directories)
    // is created if needed and `*created` tells whether it was.
    static File open(const std::string& path, bool writable, const CreateOptions* create, Error& err,
                     bool* created = nullptr);

    bool is_open() const;
    bool writable() const { return writable_; }
    const std::string& path() const { return path_; }

    // Reads up to out.size() bytes at `offset`; `got` < size only at end of file.
    Error read_at(u64 offset, MutByteSpan out, size_t& got) const;
    Error write_at(u64 offset, ByteSpan data) const;
    Error size(u64& out) const;
    Error set_size(u64 size) const;
    Error sync() const;
    void advise_sequential() const;
    void close();

private:
#ifdef _WIN32
    void* h_ = nullptr;  // HANDLE; nullptr when closed
#else
    int fd_ = -1;
#endif
    bool writable_ = false;
    std::string path_;
};

struct PathInfo {
    bool exists = false;
    bool is_dir = false;
    bool is_symlink = false;
    u64 size = 0;
};
// Errors other than "not found" are reported through `err` (exists = false).
PathInfo stat_path(const std::string& path, Error* err = nullptr);

Error create_directories(const std::string& dir);
// Removes a file or symlink; succeeds if it does not exist. Clears the Windows
// read-only attribute if needed.
Error remove_file(const std::string& path);
// Removes `dir` if it is empty; succeeds silently otherwise.
void remove_dir_if_empty(const std::string& dir);
// Renames a file. `*cross_device` is set when the OS refuses because source
// and destination are on different volumes (caller falls back to copying).
// Parent directories of `to` are created as needed.
Error rename_file(const std::string& from, const std::string& to, bool replace_existing, bool* cross_device);
Error create_symlink(const std::string& link, const std::string& target_rel, bool target_is_dir);

// Bytes of physical RAM (0 if unknown).
u64 physical_memory();

}  // namespace mn::storage::detail
