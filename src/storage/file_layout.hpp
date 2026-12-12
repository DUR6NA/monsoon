// How a torrent's byte stream maps onto files.
//
// A torrent is one contiguous byte stream cut into pieces of `piece_length`
// bytes (the last piece may be shorter). Files are laid out back to back in
// that stream. Pad files (BEP 47) occupy space in the stream but are never
// stored: reads of them return zeros and writes to them are dropped. In v2 and
// hybrid torrents every non-empty, non-pad file starts on a piece boundary (the
// metainfo parser inserts pad files to achieve that), so each piece belongs to
// exactly one file.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "base/error.hpp"
#include "base/hash.hpp"
#include "base/types.hpp"

namespace mn::storage {

// BEP 52 block size; also the conventional request size on the wire.
inline constexpr u32 kBlockSize = 16 * 1024;

struct FileEntry {
    std::string path;            // relative UTF-8, '/'-separated, components already sanitized
    u64 size = 0;
    u64 offset = 0;              // in the torrent byte stream (computed by FileLayout)
    bool pad = false;
    bool executable = false;
    bool hidden = false;
    std::string symlink_target;  // BEP 47 symlink (relative to the torrent root), empty if none
    Hash32 pieces_root;          // v2 merkle root, zero if none
    i64 mtime = 0;               // unix seconds, 0 if unknown
};

// A contiguous part of a request that falls inside one file.
struct FileSlice {
    u32 file = 0;          // index into FileLayout::files()
    u64 file_offset = 0;   // offset inside that file
    u64 size = 0;
    u64 request_offset = 0;  // offset of this slice from the start of the mapped range
    bool pad = false;
};

// Half-open range of piece indices [first, end).
struct PieceRange {
    u32 first = 0;
    u32 end = 0;
    bool empty() const { return first >= end; }
    u32 count() const { return empty() ? 0 : end - first; }
    bool contains(u32 p) const { return p >= first && p < end; }
};

class FileLayout {
public:
    FileLayout() = default;
    // Lays `files` out back to back (their `offset` fields are recomputed).
    FileLayout(u32 piece_length, std::vector<FileEntry> files);

    // Structural checks: piece length, piece count, path safety (relative, no
    // "."/".." or empty components, no drive letters or backslashes) and path
    // collisions (case-insensitive, and a file used as another file's
    // directory). `require_v2` additionally checks BEP 52 constraints: piece
    // length a power of two >= 16 KiB and every data file piece-aligned.
    Error validate(bool require_v2 = false) const;

    u32 piece_length() const { return piece_length_; }
    u64 total_size() const { return total_size_; }
    u32 num_pieces() const { return num_pieces_; }
    size_t num_files() const { return files_.size(); }
    const std::vector<FileEntry>& files() const { return files_; }
    const FileEntry& file(size_t i) const { return files_[i]; }

    u32 piece_size(u32 piece) const;
    u64 piece_offset(u32 piece) const { return static_cast<u64>(piece) * piece_length_; }

    // Calls fn(const FileSlice&) for each file (pad files included, empty files
    // skipped) overlapping bytes [offset, offset + len) of `piece`, in order.
    // The range must lie inside the piece.
    template <class Fn>
    void for_each_slice(u32 piece, u64 offset, u64 len, Fn&& fn) const {
        u64 pos = piece_offset(piece) + offset;
        u64 remaining = len;
        u64 req = 0;
        for (size_t i = file_index_at(pos); remaining > 0 && i < files_.size(); ++i) {
            const FileEntry& f = files_[i];
            if (f.size == 0) continue;
            u64 in_file = pos - f.offset;
            u64 take = f.size - in_file < remaining ? f.size - in_file : remaining;
            fn(FileSlice{static_cast<u32>(i), in_file, take, req, f.pad});
            pos += take;
            req += take;
            remaining -= take;
        }
    }
    std::vector<FileSlice> map_block(u32 piece, u64 offset, u64 len) const;

    // Index of the non-empty file containing stream offset `pos`
    // (num_files() if pos >= total_size()).
    size_t file_index_at(u64 pos) const;

    // Pieces overlapping file `i` (empty for zero-length files).
    PieceRange file_piece_range(size_t i) const;
    // Files (including pad files) overlapping `piece`.
    std::vector<u32> files_in_piece(u32 piece) const;
    // Bytes of `piece` that belong to pad files.
    u32 pad_bytes_in_piece(u32 piece) const;

    // True if every non-empty, non-pad file starts on a piece boundary.
    bool v2_aligned() const { return v2_aligned_; }
    // v2: the data file owning `piece` (the file starting at or before the
    // piece start), or -1 if the piece holds no file data.
    i64 v2_file_of_piece(u32 piece) const;
    // v2: number of data bytes of `piece` (excluding trailing padding).
    u32 v2_piece_data_size(u32 piece) const;

private:
    u32 piece_length_ = 0;
    u64 total_size_ = 0;
    u32 num_pieces_ = 0;
    bool v2_aligned_ = true;
    std::vector<FileEntry> files_;
    std::vector<u64> ends_;  // files_[i].offset + files_[i].size, non-decreasing
};

// Checks one relative torrent path ('/'-separated) for safety.
Error validate_relative_path(std::string_view path);

}  // namespace mn::storage
