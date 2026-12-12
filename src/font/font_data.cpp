#include "font/font_data.hpp"

#include "base/encoding.hpp"
#include "base/fs.hpp"

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace mn::font {

std::shared_ptr<const FontData> FontData::copy(ByteSpan bytes) {
    return adopt(Bytes(bytes.begin(), bytes.end()));
}

std::shared_ptr<const FontData> FontData::adopt(Bytes bytes) {
    std::shared_ptr<FontData> d(new FontData());
    d->owned_ = std::move(bytes);
    d->view_ = ByteSpan(d->owned_.data(), d->owned_.size());
    return d;
}

std::shared_ptr<const FontData> FontData::borrow(ByteSpan bytes) {
    std::shared_ptr<FontData> d(new FontData());
    d->view_ = bytes;
    return d;
}

std::shared_ptr<const FontData> FontData::open_file(std::string_view utf8_path, Error* err) {
    auto fail = [&](Error e) -> std::shared_ptr<const FontData> {
        if (err) *err = std::move(e);
        return nullptr;
    };
    std::shared_ptr<FontData> d(new FontData());
    d->path_ = std::string(utf8_path);
#ifdef _WIN32
    std::wstring wpath = utf8_to_wide(utf8_path);
    HANDLE file = CreateFileW(wpath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        int code = static_cast<int>(GetLastError());
        return fail(Error::from_native(code, "open font " + d->path_));
    }
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 ||
        static_cast<u64>(size.QuadPart) > kMaxFileSize) {
        CloseHandle(file);
        return fail(Error(Errc::invalid_argument, "font file empty or too large: " + d->path_));
    }
    HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    CloseHandle(file);  // the mapping keeps the file open
    if (mapping) {
        void* view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
        if (view) {
            d->map_handle_ = mapping;
            d->map_base_ = view;
            d->map_size_ = static_cast<size_t>(size.QuadPart);
            d->view_ = ByteSpan(static_cast<const u8*>(view), d->map_size_);
            return d;
        }
        CloseHandle(mapping);
    }
#else
    int fd = ::open(d->path_.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return fail(Error::from_native(errno, "open font " + d->path_));
    struct stat st {};
    if (::fstat(fd, &st) != 0 || st.st_size <= 0 || static_cast<u64>(st.st_size) > kMaxFileSize) {
        ::close(fd);
        return fail(Error(Errc::invalid_argument, "font file empty or too large: " + d->path_));
    }
    void* view = ::mmap(nullptr, static_cast<size_t>(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0);
    ::close(fd);
    if (view != MAP_FAILED) {
        d->map_base_ = view;
        d->map_size_ = static_cast<size_t>(st.st_size);
        d->view_ = ByteSpan(static_cast<const u8*>(view), d->map_size_);
        return d;
    }
#endif
    // Mapping failed (unusual filesystems): read the whole file instead.
    auto bytes = fs::read_file(utf8_path, static_cast<size_t>(kMaxFileSize));
    if (!bytes || bytes->empty()) return fail(Error(Errc::io_error, "read font " + d->path_));
    d->owned_ = std::move(*bytes);
    d->view_ = ByteSpan(d->owned_.data(), d->owned_.size());
    return d;
}

FontData::~FontData() {
    if (!map_base_) return;
#ifdef _WIN32
    UnmapViewOfFile(map_base_);
    if (map_handle_) CloseHandle(map_handle_);
#else
    ::munmap(map_base_, map_size_);
#endif
}

}  // namespace mn::font
