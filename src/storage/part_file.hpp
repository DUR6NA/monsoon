// Internal: the "<name>.parts" file. Bytes of unwanted files (priority 0)
// that share a piece with wanted files are stored here instead of creating
// the unwanted file. Layout (little-endian):
//
//   0   "MNPARTS1"
//   8   u32 piece_length
//   12  u32 num_pieces
//   16  u32 slot_plus_one[num_pieces]   (0 = piece has no slot)
//   H   slot 0, slot 1, ...  (H = header rounded up to 16 KiB; each slot is
//       piece_length bytes, at H + slot * piece_length + offset_in_piece)
//
// Slot data is written before the table entry pointing at it, so a crash can
// lose recent part data (it is re-downloaded) but never makes the table point
// at another piece's bytes. All methods are thread-safe.
#pragma once

#include <mutex>
#include <string>
#include <vector>

#include "base/error.hpp"
#include "base/types.hpp"
#include "storage/file_io.hpp"

namespace mn::storage::detail {

class PartFile {
public:
    PartFile(std::string path, u32 piece_length, u32 num_pieces);

    std::string path() const;
    // Points at a new location (after the file was moved). Closes the handle.
    void set_path(std::string path);

    Error write(u32 piece, u32 offset, ByteSpan data);
    // `found` is false (and nothing is read) when the piece has no slot.
    // Bytes of the slot never written read as zeros.
    Error read(u32 piece, u32 offset, MutByteSpan out, bool& found);
    bool has_piece(u32 piece);
    // Drops the piece's slot; deletes the file when no slot remains.
    Error free_piece(u32 piece);
    size_t used_slots();
    // Closes the OS handle (re-opened lazily).
    void close();
    // Deletes the file and forgets all slots.
    Error remove();

private:
    Error load_locked();
    Error open_for_write_locked();
    u64 header_size() const;

    mutable std::mutex mu_;
    std::string path_;
    const u32 piece_length_;
    const u32 num_pieces_;
    bool loaded_ = false;
    File file_;
    std::vector<u32> slot_of_;   // per piece: slot + 1, 0 = none
    std::vector<u8> slot_used_;  // per slot
    size_t used_ = 0;
};

}  // namespace mn::storage::detail
