#include "storage/part_file.hpp"

#include <cstring>

#include "base/log.hpp"

namespace mn::storage::detail {

namespace {
constexpr char kMagic[8] = {'M', 'N', 'P', 'A', 'R', 'T', 'S', '1'};
constexpr u64 kTableOffset = 16;

void put_le32(u8* p, u32 v) {
    p[0] = static_cast<u8>(v);
    p[1] = static_cast<u8>(v >> 8);
    p[2] = static_cast<u8>(v >> 16);
    p[3] = static_cast<u8>(v >> 24);
}
u32 get_le32(const u8* p) { return u32(p[0]) | u32(p[1]) << 8 | u32(p[2]) << 16 | u32(p[3]) << 24; }
}  // namespace

PartFile::PartFile(std::string path, u32 piece_length, u32 num_pieces)
    : path_(std::move(path)), piece_length_(piece_length), num_pieces_(num_pieces) {}

std::string PartFile::path() const {
    std::lock_guard lk(mu_);
    return path_;
}

void PartFile::set_path(std::string path) {
    std::lock_guard lk(mu_);
    file_.close();
    path_ = std::move(path);
}

u64 PartFile::header_size() const {
    u64 raw = kTableOffset + 4ull * num_pieces_;
    return (raw + 16383) / 16384 * 16384;
}

Error PartFile::load_locked() {
    if (loaded_) return {};
    slot_of_.assign(num_pieces_, 0);
    slot_used_.clear();
    used_ = 0;
    Error se;
    PathInfo pi = stat_path(path_, &se);
    if (se) return se;
    if (!pi.exists) {
        loaded_ = true;
        return {};
    }
    Error oe;
    File f = File::open(path_, true, nullptr, oe);
    if (oe) return oe;
    Bytes hdr(kTableOffset + 4ull * num_pieces_);
    size_t got = 0;
    if (Error re = f.read_at(0, hdr, got)) return re;
    bool ok = got == hdr.size() && std::memcmp(hdr.data(), kMagic, 8) == 0 &&
              get_le32(hdr.data() + 8) == piece_length_ && get_le32(hdr.data() + 12) == num_pieces_;
    if (ok) {
        for (u32 p = 0; p < num_pieces_ && ok; ++p) {
            u32 v = get_le32(hdr.data() + kTableOffset + 4ull * p);
            if (v == 0) continue;
            u32 slot = v - 1;
            if (slot >= num_pieces_) {
                ok = false;
                break;
            }
            if (slot >= slot_used_.size()) slot_used_.resize(slot + 1, 0);
            if (slot_used_[slot]) {
                ok = false;  // two pieces claim one slot
                break;
            }
            slot_used_[slot] = 1;
            slot_of_[p] = v;
            ++used_;
        }
    }
    if (!ok) {
        // Never overwrite something we don't understand: set it aside.
        f.close();
        std::string aside = path_ + ".corrupt";
        MN_WARN("storage", "part file \"{}\" does not match this torrent; moved to \"{}\"", path_, aside);
        bool xdev = false;
        if (Error re = rename_file(path_, aside, true, &xdev)) return re;
        slot_of_.assign(num_pieces_, 0);
        slot_used_.clear();
        used_ = 0;
        loaded_ = true;
        return {};
    }
    file_ = std::move(f);
    loaded_ = true;
    return {};
}

Error PartFile::open_for_write_locked() {
    if (file_.is_open() && file_.writable()) return {};
    file_.close();
    CreateOptions co;
    co.sparse = true;
    Error oe;
    bool created = false;
    file_ = File::open(path_, true, &co, oe, &created);
    if (oe) return oe;
    if (created || used_ == 0) {
        Bytes hdr(kTableOffset + 4ull * num_pieces_, 0);
        std::memcpy(hdr.data(), kMagic, 8);
        put_le32(hdr.data() + 8, piece_length_);
        put_le32(hdr.data() + 12, num_pieces_);
        if (Error we = file_.write_at(0, hdr)) {
            file_.close();
            return we;
        }
    }
    return {};
}

Error PartFile::write(u32 piece, u32 offset, ByteSpan data) {
    if (piece >= num_pieces_ || offset > piece_length_ || data.size() > piece_length_ - offset)
        return Error(Errc::invalid_argument, "part file write out of range");
    std::lock_guard lk(mu_);
    if (Error e = load_locked()) return e;
    if (Error e = open_for_write_locked()) return e;
    u32 entry = slot_of_[piece];
    bool fresh = false;
    if (entry == 0) {
        u32 slot = 0;
        while (slot < slot_used_.size() && slot_used_[slot]) ++slot;
        entry = slot + 1;
        fresh = true;
    }
    const u64 pos = header_size() + static_cast<u64>(entry - 1) * piece_length_ + offset;
    if (Error e = file_.write_at(pos, data)) return e;
    if (fresh) {
        u8 b[4];
        put_le32(b, entry);
        if (Error e = file_.write_at(kTableOffset + 4ull * piece, {b, 4})) return e;
        u32 slot = entry - 1;
        if (slot >= slot_used_.size()) slot_used_.resize(slot + 1, 0);
        slot_used_[slot] = 1;
        slot_of_[piece] = entry;
        ++used_;
    }
    return {};
}

Error PartFile::read(u32 piece, u32 offset, MutByteSpan out, bool& found) {
    found = false;
    if (piece >= num_pieces_ || offset > piece_length_ || out.size() > piece_length_ - offset)
        return Error(Errc::invalid_argument, "part file read out of range");
    std::lock_guard lk(mu_);
    if (Error e = load_locked()) return e;
    u32 entry = slot_of_[piece];
    if (entry == 0) return {};
    if (!file_.is_open()) {
        Error oe;
        file_ = File::open(path_, true, nullptr, oe);
        if (oe) return oe;
    }
    size_t got = 0;
    const u64 pos = header_size() + static_cast<u64>(entry - 1) * piece_length_ + offset;
    if (Error e = file_.read_at(pos, out, got)) return e;
    if (got < out.size()) std::memset(out.data() + got, 0, out.size() - got);
    found = true;
    return {};
}

bool PartFile::has_piece(u32 piece) {
    std::lock_guard lk(mu_);
    if (load_locked()) return false;
    return piece < num_pieces_ && slot_of_[piece] != 0;
}

size_t PartFile::used_slots() {
    std::lock_guard lk(mu_);
    if (load_locked()) return 0;
    return used_;
}

Error PartFile::free_piece(u32 piece) {
    std::lock_guard lk(mu_);
    if (Error e = load_locked()) return e;
    if (piece >= num_pieces_ || slot_of_[piece] == 0) return {};
    if (used_ == 1) {
        // Last slot: the whole file goes.
        file_.close();
        if (Error e = remove_file(path_)) return e;
        slot_of_.assign(num_pieces_, 0);
        slot_used_.clear();
        used_ = 0;
        return {};
    }
    if (Error e = open_for_write_locked()) return e;
    u8 zero[4] = {};
    if (Error e = file_.write_at(kTableOffset + 4ull * piece, {zero, 4})) return e;
    slot_used_[slot_of_[piece] - 1] = 0;
    slot_of_[piece] = 0;
    --used_;
    return {};
}

void PartFile::close() {
    std::lock_guard lk(mu_);
    file_.close();
}

Error PartFile::remove() {
    std::lock_guard lk(mu_);
    file_.close();
    slot_of_.assign(num_pieces_, 0);
    slot_used_.clear();
    used_ = 0;
    loaded_ = true;
    return remove_file(path_);
}

}  // namespace mn::storage::detail
