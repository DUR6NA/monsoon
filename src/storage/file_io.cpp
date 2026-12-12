#include "storage/file_io.hpp"

#include <algorithm>
#include <system_error>

#ifdef _WIN32
#include <windows.h>
#include <winioctl.h>

#include "base/encoding.hpp"
#else
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace mn::storage::detail {

namespace {

bool is_sep(char c) { return c == '/' || c == '\\'; }

#ifdef _WIN32
#ifndef SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE
#define SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE 0x2
#endif

// UTF-8 path -> absolute \\?\ path, so paths longer than MAX_PATH work.
std::wstring to_native(const std::string& path) {
    std::wstring w = utf8_to_wide(path);
    for (auto& c : w)
        if (c == L'/') c = L'\\';
    if (w.rfind(L"\\\\?\\", 0) == 0) return w;
    DWORD n = GetFullPathNameW(w.c_str(), 0, nullptr, nullptr);
    if (n == 0) return w;
    std::wstring full(n, L'\0');
    DWORD m = GetFullPathNameW(w.c_str(), n, full.data(), nullptr);
    if (m == 0 || m >= n) return w;
    full.resize(m);
    if (full.rfind(L"\\\\.\\", 0) == 0) return full;  // device namespace: leave alone
    if (full.rfind(L"\\\\", 0) == 0) return L"\\\\?\\UNC\\" + full.substr(2);
    return L"\\\\?\\" + full;
}

bool is_not_found(DWORD e) { return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND; }
#endif

}  // namespace

char path_sep() {
#ifdef _WIN32
    return '\\';
#else
    return '/';
#endif
}

std::string join_path(std::string_view base, std::string_view rel) {
    std::string out(base);
    if (!out.empty() && !is_sep(out.back())) out += path_sep();
    for (char c : rel) out += (c == '/' ? path_sep() : c);
    return out;
}

std::string parent_path(std::string_view p) {
    size_t end = p.size();
    auto is_root_end = [&](size_t e) { return e == 1 || (e == 3 && p[1] == ':'); };
    while (end > 0 && is_sep(p[end - 1]) && !is_root_end(end)) --end;
    if (end == 0) return {};
    size_t i = p.substr(0, end).find_last_of("/\\");
    if (i == std::string_view::npos) return {};
    if (i == 0) return std::string(p.substr(0, 1));
    if (i == 2 && p[1] == ':') return std::string(p.substr(0, 3));
    return std::string(p.substr(0, i));
}

std::string normalize_for_compare(std::string_view path) {
#ifdef _WIN32
    std::string s = wide_to_utf8(to_native(std::string(path)));
    for (auto& c : s)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
#else
    std::string s(path);
#endif
    while (s.size() > 1 && is_sep(s.back())) s.pop_back();
    return s;
}

int last_error() {
#ifdef _WIN32
    return static_cast<int>(GetLastError());
#else
    return errno;
#endif
}

Error disk_error(int native, std::string_view op, std::string_view path) {
    Errc c = Error::from_native(native).code;
#ifdef _WIN32
    switch (static_cast<DWORD>(native)) {
        case ERROR_WRITE_PROTECT:
        case ERROR_CANT_ACCESS_FILE:
        case ERROR_ACCESS_DENIED:
        case ERROR_SHARING_VIOLATION:
        case ERROR_LOCK_VIOLATION:
            c = Errc::permission_denied;
            break;
        case ERROR_DISK_FULL:
        case ERROR_HANDLE_DISK_FULL:
        case ERROR_DISK_QUOTA_EXCEEDED:
            c = Errc::disk_full;
            break;
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
            c = Errc::file_not_found;
            break;
        default:
            break;
    }
#endif
    if (c != Errc::permission_denied && c != Errc::disk_full && c != Errc::file_not_found) c = Errc::io_error;
    std::string msg = std::system_category().message(native);
    while (!msg.empty() && (msg.back() == '\n' || msg.back() == '\r' || msg.back() == ' ' || msg.back() == '.'))
        msg.pop_back();
    std::string detail(op);
    detail += " \"";
    detail += path;
    detail += "\"";
    if (!msg.empty()) {
        detail += ": ";
        detail += msg;
    }
    return Error(c, native, std::move(detail));
}

// ---------------------------------------------------------------------------
// File
// ---------------------------------------------------------------------------

File::~File() { close(); }

File::File(File&& o) noexcept { *this = std::move(o); }

File& File::operator=(File&& o) noexcept {
    if (this != &o) {
        close();
#ifdef _WIN32
        h_ = o.h_;
        o.h_ = nullptr;
#else
        fd_ = o.fd_;
        o.fd_ = -1;
#endif
        writable_ = o.writable_;
        path_ = std::move(o.path_);
    }
    return *this;
}

bool File::is_open() const {
#ifdef _WIN32
    return h_ != nullptr;
#else
    return fd_ >= 0;
#endif
}

void File::close() {
#ifdef _WIN32
    if (h_) CloseHandle(h_);
    h_ = nullptr;
#else
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
#endif
}

#ifdef _WIN32

File File::open(const std::string& path, bool writable, const CreateOptions* create, Error& err, bool* created) {
    err = {};
    if (created) *created = false;
    const std::wstring np = to_native(path);
    const DWORD access = GENERIC_READ | (writable ? GENERIC_WRITE : 0);
    const DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    const DWORD disp = create ? OPEN_ALWAYS : OPEN_EXISTING;
    const DWORD attrs = (create && create->hidden) ? FILE_ATTRIBUTE_HIDDEN : FILE_ATTRIBUTE_NORMAL;
    HANDLE h = CreateFileW(np.c_str(), access, share, nullptr, disp, attrs, nullptr);
    DWORD e = GetLastError();
    if (h == INVALID_HANDLE_VALUE && create && e == ERROR_PATH_NOT_FOUND) {
        if (Error de = create_directories(parent_path(path))) {
            err = de;
            return {};
        }
        h = CreateFileW(np.c_str(), access, share, nullptr, disp, attrs, nullptr);
        e = GetLastError();
    }
    if (h == INVALID_HANDLE_VALUE) {
        err = disk_error(static_cast<int>(e), writable ? "open for writing" : "open", path);
        return {};
    }
    File f;
    f.h_ = h;
    f.writable_ = writable;
    f.path_ = path;
    const bool was_created = create && e != ERROR_ALREADY_EXISTS;
    if (was_created) {
        if (created) *created = true;
        if (create->preallocate && create->size > 0) {
            FILE_ALLOCATION_INFO ai{};
            ai.AllocationSize.QuadPart = static_cast<LONGLONG>(create->size);
            FILE_END_OF_FILE_INFO eof{};
            eof.EndOfFile.QuadPart = static_cast<LONGLONG>(create->size);
            if (!SetFileInformationByHandle(h, FileAllocationInfo, &ai, sizeof(ai)) ||
                !SetFileInformationByHandle(h, FileEndOfFileInfo, &eof, sizeof(eof))) {
                DWORD ae = GetLastError();
                f.close();
                DeleteFileW(np.c_str());  // don't leave a half-allocated file behind
                err = disk_error(static_cast<int>(ae), "allocate", path);
                return {};
            }
        } else if (create->sparse) {
            // Sparse files avoid zero-filling the gap when pieces are written
            // out of order. Unsupported on FAT/exFAT: ignore and carry on.
            DWORD bytes = 0;
            DeviceIoControl(h, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &bytes, nullptr);
        }
    }
    return f;
}

Error File::read_at(u64 offset, MutByteSpan out, size_t& got) const {
    got = 0;
    while (got < out.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(out.size() - got, size_t{1} << 30));
        OVERLAPPED ov{};
        const u64 o = offset + got;
        ov.Offset = static_cast<DWORD>(o);
        ov.OffsetHigh = static_cast<DWORD>(o >> 32);
        DWORD n = 0;
        if (!ReadFile(h_, out.data() + got, chunk, &n, &ov)) {
            DWORD e = GetLastError();
            if (e == ERROR_HANDLE_EOF) break;
            return disk_error(static_cast<int>(e), "read", path_);
        }
        if (n == 0) break;
        got += n;
    }
    return {};
}

Error File::write_at(u64 offset, ByteSpan data) const {
    size_t done = 0;
    while (done < data.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(data.size() - done, size_t{1} << 30));
        OVERLAPPED ov{};
        const u64 o = offset + done;
        ov.Offset = static_cast<DWORD>(o);
        ov.OffsetHigh = static_cast<DWORD>(o >> 32);
        DWORD n = 0;
        if (!WriteFile(h_, data.data() + done, chunk, &n, &ov))
            return disk_error(static_cast<int>(GetLastError()), "write", path_);
        if (n == 0) return Error(Errc::io_error, "write \"" + path_ + "\": no progress");
        done += n;
    }
    return {};
}

Error File::size(u64& out) const {
    LARGE_INTEGER li{};
    if (!GetFileSizeEx(h_, &li)) return disk_error(static_cast<int>(GetLastError()), "stat", path_);
    out = static_cast<u64>(li.QuadPart);
    return {};
}

Error File::set_size(u64 size) const {
    FILE_END_OF_FILE_INFO eof{};
    eof.EndOfFile.QuadPart = static_cast<LONGLONG>(size);
    if (!SetFileInformationByHandle(h_, FileEndOfFileInfo, &eof, sizeof(eof)))
        return disk_error(static_cast<int>(GetLastError()), "resize", path_);
    return {};
}

Error File::sync() const {
    if (!FlushFileBuffers(h_)) return disk_error(static_cast<int>(GetLastError()), "flush", path_);
    return {};
}

void File::advise_sequential() const {}

PathInfo stat_path(const std::string& path, Error* err) {
    PathInfo info;
    WIN32_FILE_ATTRIBUTE_DATA d{};
    if (!GetFileAttributesExW(to_native(path).c_str(), GetFileExInfoStandard, &d)) {
        DWORD e = GetLastError();
        if (err && !is_not_found(e)) *err = disk_error(static_cast<int>(e), "stat", path);
        return info;
    }
    info.exists = true;
    info.is_dir = (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    info.is_symlink = (d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    info.size = (static_cast<u64>(d.nFileSizeHigh) << 32) | d.nFileSizeLow;
    return info;
}

Error create_directories(const std::string& dir) {
    if (dir.empty()) return {};
    const std::wstring np = to_native(dir);
    DWORD a = GetFileAttributesW(np.c_str());
    if (a != INVALID_FILE_ATTRIBUTES) {
        if (a & FILE_ATTRIBUTE_DIRECTORY) return {};
        return Error(Errc::io_error, "create directory \"" + dir + "\": a file with that name exists");
    }
    if (CreateDirectoryW(np.c_str(), nullptr)) return {};
    DWORD e = GetLastError();
    if (e == ERROR_PATH_NOT_FOUND) {
        std::string parent = parent_path(dir);
        if (parent.empty() || parent == dir) return disk_error(static_cast<int>(e), "create directory", dir);
        if (Error pe = create_directories(parent)) return pe;
        if (CreateDirectoryW(np.c_str(), nullptr)) return {};
        e = GetLastError();
    }
    if (e == ERROR_ALREADY_EXISTS) {
        a = GetFileAttributesW(np.c_str());
        if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) return {};
        return Error(Errc::io_error, "create directory \"" + dir + "\": a file with that name exists");
    }
    return disk_error(static_cast<int>(e), "create directory", dir);
}

Error remove_file(const std::string& path) {
    const std::wstring np = to_native(path);
    DWORD a = GetFileAttributesW(np.c_str());
    if (a == INVALID_FILE_ATTRIBUTES) {
        DWORD e = GetLastError();
        return is_not_found(e) ? Error{} : disk_error(static_cast<int>(e), "delete", path);
    }
    if ((a & FILE_ATTRIBUTE_DIRECTORY) && (a & FILE_ATTRIBUTE_REPARSE_POINT)) {
        if (RemoveDirectoryW(np.c_str())) return {};
        return disk_error(static_cast<int>(GetLastError()), "delete", path);
    }
    if (a & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(np.c_str(), a & ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY));
    if (DeleteFileW(np.c_str())) return {};
    DWORD e = GetLastError();
    if (is_not_found(e)) return {};
    return disk_error(static_cast<int>(e), "delete", path);
}

void remove_dir_if_empty(const std::string& dir) {
    if (!dir.empty()) RemoveDirectoryW(to_native(dir).c_str());
}

Error rename_file(const std::string& from, const std::string& to, bool replace_existing, bool* cross_device) {
    if (cross_device) *cross_device = false;
    const std::wstring nf = to_native(from), nt = to_native(to);
    const DWORD flags = MOVEFILE_WRITE_THROUGH | (replace_existing ? MOVEFILE_REPLACE_EXISTING : 0);
    if (MoveFileExW(nf.c_str(), nt.c_str(), flags)) return {};
    DWORD e = GetLastError();
    if (e == ERROR_PATH_NOT_FOUND && GetFileAttributesW(nf.c_str()) != INVALID_FILE_ATTRIBUTES) {
        if (Error de = create_directories(parent_path(to))) return de;
        if (MoveFileExW(nf.c_str(), nt.c_str(), flags)) return {};
        e = GetLastError();
    }
    if (e == ERROR_NOT_SAME_DEVICE) {
        if (cross_device) *cross_device = true;
        return Error(Errc::io_error, static_cast<int>(e), "rename \"" + from + "\": destination is on another volume");
    }
    if (e == ERROR_ALREADY_EXISTS || e == ERROR_FILE_EXISTS)
        return Error(Errc::io_error, static_cast<int>(e), "rename to \"" + to + "\": destination already exists");
    return disk_error(static_cast<int>(e), "rename to \"" + to + "\" from", from);
}

Error create_symlink(const std::string& link, const std::string& target_rel, bool target_is_dir) {
    std::wstring target = utf8_to_wide(target_rel);
    for (auto& c : target)
        if (c == L'/') c = L'\\';
    DWORD flags = SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE | (target_is_dir ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0);
    if (Error de = create_directories(parent_path(link))) return de;
    if (CreateSymbolicLinkW(to_native(link).c_str(), target.c_str(), flags)) return {};
    return disk_error(static_cast<int>(GetLastError()), "create symlink", link);
}

u64 physical_memory() {
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (!GlobalMemoryStatusEx(&ms)) return 0;
    return ms.ullTotalPhys;
}

#else  // POSIX

File File::open(const std::string& path, bool writable, const CreateOptions* create, Error& err, bool* created) {
    err = {};
    if (created) *created = false;
    const int flags = (writable ? O_RDWR : O_RDONLY) | O_CLOEXEC;
    int fd = ::open(path.c_str(), flags);
    bool was_created = false;
    if (fd < 0 && errno == ENOENT && create) {
        const mode_t mode = create->executable ? 0777 : 0666;
        fd = ::open(path.c_str(), flags | O_CREAT | O_EXCL, mode);
        if (fd < 0 && errno == ENOENT) {
            if (Error de = create_directories(parent_path(path))) {
                err = de;
                return {};
            }
            fd = ::open(path.c_str(), flags | O_CREAT | O_EXCL, mode);
        }
        if (fd >= 0) {
            was_created = true;
        } else if (errno == EEXIST) {
            fd = ::open(path.c_str(), flags);  // lost a creation race; open the winner's file
        }
    }
    if (fd < 0) {
        err = disk_error(errno, writable ? "open for writing" : "open", path);
        return {};
    }
    File f;
    f.fd_ = fd;
    f.writable_ = writable;
    f.path_ = path;
    if (was_created) {
        if (created) *created = true;
        if (create->preallocate && create->size > 0) {
            int r = ::fallocate(fd, 0, 0, static_cast<off_t>(create->size));
            int e = r == 0 ? 0 : errno;
            if (r != 0 && (e == EOPNOTSUPP || e == ENOSYS)) e = ::posix_fallocate(fd, 0, static_cast<off_t>(create->size));
            if (e != 0) {
                f.close();
                ::unlink(path.c_str());
                err = disk_error(e, "allocate", path);
                return {};
            }
        }
    }
    return f;
}

Error File::read_at(u64 offset, MutByteSpan out, size_t& got) const {
    got = 0;
    while (got < out.size()) {
        const size_t chunk = std::min<size_t>(out.size() - got, size_t{1} << 30);
        ssize_t n = ::pread(fd_, out.data() + got, chunk, static_cast<off_t>(offset + got));
        if (n < 0) {
            if (errno == EINTR) continue;
            return disk_error(errno, "read", path_);
        }
        if (n == 0) break;
        got += static_cast<size_t>(n);
    }
    return {};
}

Error File::write_at(u64 offset, ByteSpan data) const {
    size_t done = 0;
    while (done < data.size()) {
        const size_t chunk = std::min<size_t>(data.size() - done, size_t{1} << 30);
        ssize_t n = ::pwrite(fd_, data.data() + done, chunk, static_cast<off_t>(offset + done));
        if (n < 0) {
            if (errno == EINTR) continue;
            return disk_error(errno, "write", path_);
        }
        if (n == 0) return Error(Errc::io_error, "write \"" + path_ + "\": no progress");
        done += static_cast<size_t>(n);
    }
    return {};
}

Error File::size(u64& out) const {
    struct stat st {};
    if (::fstat(fd_, &st) != 0) return disk_error(errno, "stat", path_);
    out = static_cast<u64>(st.st_size);
    return {};
}

Error File::set_size(u64 size) const {
    if (::ftruncate(fd_, static_cast<off_t>(size)) != 0) return disk_error(errno, "resize", path_);
    return {};
}

Error File::sync() const {
    if (::fdatasync(fd_) != 0) return disk_error(errno, "flush", path_);
    return {};
}

void File::advise_sequential() const { ::posix_fadvise(fd_, 0, 0, POSIX_FADV_SEQUENTIAL); }

PathInfo stat_path(const std::string& path, Error* err) {
    PathInfo info;
    struct stat st {};
    if (::lstat(path.c_str(), &st) != 0) {
        if (err && errno != ENOENT && errno != ENOTDIR) *err = disk_error(errno, "stat", path);
        return info;
    }
    info.exists = true;
    info.is_symlink = S_ISLNK(st.st_mode);
    if (info.is_symlink) {
        struct stat tgt {};
        if (::stat(path.c_str(), &tgt) == 0) st = tgt;
    }
    info.is_dir = S_ISDIR(st.st_mode);
    info.size = static_cast<u64>(st.st_size);
    return info;
}

Error create_directories(const std::string& dir) {
    if (dir.empty()) return {};
    struct stat st {};
    if (::stat(dir.c_str(), &st) == 0) {
        if (S_ISDIR(st.st_mode)) return {};
        return Error(Errc::io_error, "create directory \"" + dir + "\": a file with that name exists");
    }
    if (::mkdir(dir.c_str(), 0777) == 0) return {};
    int e = errno;
    if (e == ENOENT) {
        std::string parent = parent_path(dir);
        if (parent.empty() || parent == dir) return disk_error(e, "create directory", dir);
        if (Error pe = create_directories(parent)) return pe;
        if (::mkdir(dir.c_str(), 0777) == 0) return {};
        e = errno;
    }
    if (e == EEXIST && ::stat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) return {};
    return disk_error(e, "create directory", dir);
}

Error remove_file(const std::string& path) {
    if (::unlink(path.c_str()) == 0 || errno == ENOENT) return {};
    return disk_error(errno, "delete", path);
}

void remove_dir_if_empty(const std::string& dir) {
    if (!dir.empty()) ::rmdir(dir.c_str());
}

Error rename_file(const std::string& from, const std::string& to, bool replace_existing, bool* cross_device) {
    if (cross_device) *cross_device = false;
    struct stat st {};
    if (!replace_existing && ::lstat(to.c_str(), &st) == 0)
        return Error(Errc::io_error, EEXIST, "rename to \"" + to + "\": destination already exists");
    if (::rename(from.c_str(), to.c_str()) == 0) return {};
    int e = errno;
    if (e == ENOENT && ::lstat(from.c_str(), &st) == 0) {
        if (Error de = create_directories(parent_path(to))) return de;
        if (::rename(from.c_str(), to.c_str()) == 0) return {};
        e = errno;
    }
    if (e == EXDEV) {
        if (cross_device) *cross_device = true;
        return Error(Errc::io_error, e, "rename \"" + from + "\": destination is on another file system");
    }
    return disk_error(e, "rename to \"" + to + "\" from", from);
}

Error create_symlink(const std::string& link, const std::string& target_rel, bool) {
    if (Error de = create_directories(parent_path(link))) return de;
    if (::symlink(target_rel.c_str(), link.c_str()) == 0) return {};
    return disk_error(errno, "create symlink", link);
}

u64 physical_memory() {
    long pages = ::sysconf(_SC_PHYS_PAGES);
    long page = ::sysconf(_SC_PAGE_SIZE);
    if (pages <= 0 || page <= 0) return 0;
    return static_cast<u64>(pages) * static_cast<u64>(page);
}

#endif

}  // namespace mn::storage::detail
