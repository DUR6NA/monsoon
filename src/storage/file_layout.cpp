#include "storage/file_layout.hpp"

#include <algorithm>
#include <unordered_set>

#include "base/strings.hpp"

namespace mn::storage {

FileLayout::FileLayout(u32 piece_length, std::vector<FileEntry> files)
    : piece_length_(piece_length), files_(std::move(files)) {
    u64 off = 0;
    ends_.reserve(files_.size());
    for (auto& f : files_) {
        f.offset = off;
        // Saturate instead of wrapping on absurd sizes; validate() rejects them.
        off = (f.size > ~u64{0} - off) ? ~u64{0} : off + f.size;
        ends_.push_back(off);
    }
    total_size_ = off;
    if (piece_length_ > 0) {
        u64 n = total_size_ / piece_length_ + (total_size_ % piece_length_ ? 1 : 0);
        num_pieces_ = n > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<u32>(n);
    }
    for (const auto& f : files_) {
        if (f.pad || f.size == 0) continue;
        if (piece_length_ == 0 || f.offset % piece_length_ != 0) v2_aligned_ = false;
    }
}

Error validate_relative_path(std::string_view path) {
    if (path.empty()) return Error(Errc::invalid_argument, "empty file path");
    if (path.find('\0') != std::string_view::npos || path.find('\\') != std::string_view::npos ||
        path.find(':') != std::string_view::npos)
        return Error(Errc::invalid_argument, "unsafe file path: " + std::string(path));
    static const char* reserved[] = {"con",  "prn",  "aux",  "nul",  "com1", "com2", "com3", "com4",
                                     "com5", "com6", "com7", "com8", "com9", "lpt1", "lpt2", "lpt3",
                                     "lpt4", "lpt5", "lpt6", "lpt7", "lpt8", "lpt9"};
    for (std::string_view comp : split(path, '/', false)) {
        if (comp.empty() || comp == "." || comp == ".." || comp.back() == '.' || comp.back() == ' ')
            return Error(Errc::invalid_argument, "unsafe file path: " + std::string(path));
        for (char c : comp)
            if (static_cast<unsigned char>(c) < 32)
                return Error(Errc::invalid_argument, "control character in file path: " + std::string(path));
        std::string stem = to_lower(comp.substr(0, comp.find('.')));
        for (const char* r : reserved)
            if (stem == r) return Error(Errc::invalid_argument, "reserved device name in file path: " + std::string(path));
    }
    return {};
}

Error FileLayout::validate(bool require_v2) const {
    if (piece_length_ == 0) return Error(Errc::invalid_argument, "piece length is zero");
    if (total_size_ == ~u64{0}) return Error(Errc::invalid_argument, "total size overflows");
    {
        u64 n = total_size_ / piece_length_ + (total_size_ % piece_length_ ? 1 : 0);
        if (n > 0xFFFFFFFEull) return Error(Errc::invalid_argument, "too many pieces");
    }
    if (files_.size() > 0xFFFFFFFEull) return Error(Errc::invalid_argument, "too many files");
    if (require_v2) {
        if (piece_length_ < kBlockSize || (piece_length_ & (piece_length_ - 1)) != 0)
            return Error(Errc::invalid_argument, "v2 piece length must be a power of two >= 16 KiB");
        if (!v2_aligned_) return Error(Errc::invalid_argument, "v2 files are not aligned to piece boundaries");
    }
    std::unordered_set<std::string> file_paths;
    std::unordered_set<std::string> dir_paths;
    for (const auto& f : files_) {
        if (f.pad) continue;  // never stored; may share names like ".pad/16384"
        if (Error e = validate_relative_path(f.path)) return e;
        // Case-insensitive collisions would make two entries share one file on
        // Windows/macOS file systems and silently corrupt each other.
        std::string key = to_lower(f.path);
        if (!file_paths.insert(key).second)
            return Error(Errc::invalid_argument, "duplicate file path: " + f.path);
        for (size_t p = key.find('/'); p != std::string::npos; p = key.find('/', p + 1))
            dir_paths.insert(key.substr(0, p));
    }
    for (const auto& d : dir_paths)
        if (file_paths.count(d)) return Error(Errc::invalid_argument, "path is both a file and a directory: " + d);
    return {};
}

u32 FileLayout::piece_size(u32 piece) const {
    if (piece >= num_pieces_) return 0;
    u64 start = piece_offset(piece);
    u64 left = total_size_ - start;
    return left < piece_length_ ? static_cast<u32>(left) : piece_length_;
}

std::vector<FileSlice> FileLayout::map_block(u32 piece, u64 offset, u64 len) const {
    std::vector<FileSlice> out;
    for_each_slice(piece, offset, len, [&](const FileSlice& s) { out.push_back(s); });
    return out;
}

size_t FileLayout::file_index_at(u64 pos) const {
    // First file whose end is beyond pos; empty files (end == offset) are
    // skipped automatically unless pos is strictly inside the next file.
    auto it = std::upper_bound(ends_.begin(), ends_.end(), pos);
    return static_cast<size_t>(it - ends_.begin());
}

PieceRange FileLayout::file_piece_range(size_t i) const {
    const FileEntry& f = files_[i];
    if (f.size == 0 || piece_length_ == 0) return {};
    u64 first = f.offset / piece_length_;
    u64 last = (f.offset + f.size - 1) / piece_length_;
    return {static_cast<u32>(first), static_cast<u32>(last + 1)};
}

std::vector<u32> FileLayout::files_in_piece(u32 piece) const {
    std::vector<u32> out;
    for_each_slice(piece, 0, piece_size(piece), [&](const FileSlice& s) { out.push_back(s.file); });
    return out;
}

u32 FileLayout::pad_bytes_in_piece(u32 piece) const {
    u64 n = 0;
    for_each_slice(piece, 0, piece_size(piece), [&](const FileSlice& s) {
        if (s.pad) n += s.size;
    });
    return static_cast<u32>(n);
}

i64 FileLayout::v2_file_of_piece(u32 piece) const {
    if (piece >= num_pieces_) return -1;
    size_t i = file_index_at(piece_offset(piece));
    if (i >= files_.size() || files_[i].pad) return -1;
    return static_cast<i64>(i);
}

u32 FileLayout::v2_piece_data_size(u32 piece) const {
    i64 fi = v2_file_of_piece(piece);
    if (fi < 0) return 0;
    const FileEntry& f = files_[static_cast<size_t>(fi)];
    u64 start = piece_offset(piece);
    u64 left = f.offset + f.size - start;
    u32 ps = piece_size(piece);
    return left < ps ? static_cast<u32>(left) : ps;
}

}  // namespace mn::storage
