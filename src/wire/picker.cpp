#include "wire/picker.hpp"

#include <algorithm>
#include <bit>
#include <cstring>

#include "base/random.hpp"

namespace mn::wire {

namespace {

constexpr u32 kBlock = 16 * 1024;
constexpr u32 kInitialStride = 8;

u64 load64(const u8* p) {
    u64 v;
    std::memcpy(&v, p, 8);
    return v;
}

u32 mix32(u32 x) {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

// Calls f(piece) for every set bit (BitTorrent bit order), skipping zero words.
template <class F>
void for_each_set(const Bitfield& bf, F&& f) {
    ByteSpan s = bf.span();
    const size_t n = s.size();
    size_t i = 0;
    while (i < n) {
        if (i + 8 <= n && load64(s.data() + i) == 0) {
            i += 8;
            continue;
        }
        u8 v = s[i];
        while (v) {
            int bit = std::countl_zero(v);
            f(static_cast<u32>(i * 8 + static_cast<size_t>(bit)));
            v = static_cast<u8>(v & ~(0x80u >> bit));
        }
        ++i;
    }
}

}  // namespace

struct Picker::Ctx {
    PeerId peer;
    const Bitfield* has;  // nullptr = seed
    const PickOptions& o;
    u32 need;
    std::vector<BlockRef>& out;
    bool peer_has(u32 p) const { return !has || has->get(p); }
};

u64 Picker::rand64() {  // splitmix64
    u64 z = (rng_ += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

// ---- setup / geometry ---------------------------------------------------------

void Picker::init(u64 total_size, u32 piece_length) {
    u32 random_first = random_first_;
    *this = Picker();
    random_first_ = random_first;
    rng_ = random_u64();
    if (total_size == 0 || piece_length == 0) return;
    u64 n = (total_size + piece_length - 1) / piece_length;
    if (n > 0x7FFFFFFFu) return;
    n_ = static_cast<u32>(n);
    piece_len_ = piece_length;
    last_len_ = static_cast<u32>(total_size - (n - 1) * piece_length);
    bpp_ = (piece_length + kBlock - 1) / kBlock;
    avail_.assign(n_, 0);
    prio_.assign(n_, 4);
    flags_.assign(n_, kQueued);
    idx_.resize(n_);
    have_ = Bitfield(n_);
    want_ = Bitfield(n_, true);
    wanted_total_ = n_;
    wanted_bytes_left_ = total_size;
    stride_ = kInitialStride;
    buckets_.assign(size_t{kBands} * stride_, {});
    auto& b = buckets_[bucket_of(0)];
    b.resize(n_);
    for (u32 p = 0; p < n_; ++p) {
        b[p] = p;
        idx_[p] = p;
    }
    queued_ = n_;
    cands_.reserve(1024);
    chosen_.reserve(256);
}

u32 Picker::piece_size(u32 p) const {
    if (p >= n_) return 0;
    u32 size = p + 1 == n_ ? last_len_ : piece_len_;
    if (!pads_.empty()) {
        auto it = std::lower_bound(pads_.begin(), pads_.end(), p,
                                   [](const std::pair<u32, u32>& e, u32 v) { return e.first < v; });
        if (it != pads_.end() && it->first == p) size -= it->second;
    }
    return size;
}

u32 Picker::blocks_in_piece(u32 p) const { return (piece_size(p) + kBlock - 1) / kBlock; }

u32 Picker::block_length(BlockRef b) const {
    u32 size = piece_size(b.piece);
    u64 off = u64{b.block} * kBlock;
    if (off >= size) return 0;
    return static_cast<u32>(std::min<u64>(kBlock, size - off));
}

void Picker::set_pad_bytes(u32 p, u32 pad) {
    if (p >= n_) return;
    u32 full = p + 1 == n_ ? last_len_ : piece_len_;
    pad = std::min(pad, full - 1);
    u32 old_size = piece_size(p);
    if (flags_[p] & kPartial) remove_partial(p);
    if (flags_[p] & kQueued) queue_remove(p);
    auto it = std::lower_bound(pads_.begin(), pads_.end(), p,
                               [](const std::pair<u32, u32>& e, u32 v) { return e.first < v; });
    if (it != pads_.end() && it->first == p) {
        if (pad) it->second = pad;
        else pads_.erase(it);
    } else if (pad) {
        pads_.insert(it, {p, pad});
    }
    if (want_.get(p)) wanted_bytes_left_ = wanted_bytes_left_ - old_size + piece_size(p);
    requeue_if_wanted(p);
}

// ---- queue of untouched wanted pieces ---------------------------------------------

void Picker::queue_add(u32 p) {
    flags_[p] |= kQueued;
    ++queued_;
    if (dirty_) return;  // placed by the pending rebuild
    if (avail_[p] >= stride_) {
        rebuild_queue(std::max(stride_ * 2, avail_[p] + 1));  // includes p
        return;
    }
    auto& b = buckets_[bucket_of(p)];
    idx_[p] = static_cast<u32>(b.size());
    b.push_back(p);
}

void Picker::queue_remove(u32 p) {
    if (!dirty_) {
        auto& b = buckets_[bucket_of(p)];
        u32 i = idx_[p];
        u32 last = b.back();
        b[i] = last;
        idx_[last] = i;
        b.pop_back();
    }
    flags_[p] = static_cast<u8>(flags_[p] & ~kQueued);
    --queued_;
}

void Picker::rebuild_queue(u32 stride) {
    stride_ = stride;
    dirty_ = false;
    for (auto& b : buckets_) b.clear();
    buckets_.resize(size_t{kBands} * stride_);
    for (u32 p = 0; p < n_; ++p) {
        if (!(flags_[p] & kQueued)) continue;
        auto& b = buckets_[bucket_of(p)];
        idx_[p] = static_cast<u32>(b.size());
        b.push_back(p);
    }
}

void Picker::ensure_queue() {
    if (!dirty_) return;
    u32 max_avail = 0;
    for (u32 p = 0; p < n_; ++p)
        if (flags_[p] & kQueued) max_avail = std::max(max_avail, avail_[p]);
    u32 stride = stride_;
    if (max_avail >= stride) stride = std::max(stride * 2, max_avail + 1 + max_avail / 2);
    rebuild_queue(stride);
}

bool Picker::any_queued_available() const {
    if (num_seeds_) return queued_ > 0;
    if (dirty_) {
        for (u32 p = 0; p < n_; ++p)
            if ((flags_[p] & kQueued) && avail_[p]) return true;
        return false;
    }
    u32 q = queued_;
    for (u32 band = 0; band < kBands; ++band) q -= static_cast<u32>(buckets_[size_t{band} * stride_].size());
    return q > 0;
}

u32 Picker::queued_min_availability() const {
    u32 m = 0xFFFFFFFFu;
    if (dirty_) {
        for (u32 p = 0; p < n_; ++p)
            if (flags_[p] & kQueued) m = std::min(m, avail_[p]);
        return m;
    }
    for (u32 band = 0; band < kBands; ++band)
        for (u32 a = 0; a < stride_ && a < m; ++a)
            if (!buckets_[size_t{band} * stride_ + a].empty()) {
                m = a;
                break;
            }
    return m;
}

void Picker::requeue_if_wanted(u32 p) {
    if (!(flags_[p] & (kHave | kQueued | kPartial)) && prio_[p] > 0) queue_add(p);
}

// ---- partial pieces -------------------------------------------------------------------

Picker::Partial& Picker::make_partial(u32 p, PeerId owner, SpeedClass speed) {
    if (flags_[p] & kQueued) queue_remove(p);
    u32 slot;
    if (!free_slots_.empty()) {
        slot = free_slots_.back();
        free_slots_.pop_back();
    } else {
        slot = num_slots_++;
        size_t sz = size_t{num_slots_} * bpp_;
        bstate_.resize(sz);
        breq_.resize(sz);
        bpeer_.resize(sz, no_peer);
    }
    Partial pt;
    pt.piece = p;
    pt.slot = slot;
    pt.blocks = blocks_in_piece(p);
    pt.owner = owner;
    pt.speed = speed;
    size_t base = size_t{slot} * bpp_;
    std::memset(bstate_.data() + base, 0, pt.blocks);
    std::memset(breq_.data() + base, 0, pt.blocks);
    std::fill_n(bpeer_.begin() + static_cast<std::ptrdiff_t>(base), pt.blocks, no_peer);
    flags_[p] |= kPartial;
    idx_[p] = static_cast<u32>(partials_.size());
    partials_.push_back(pt);
    return partials_.back();
}

void Picker::remove_partial(u32 p) {
    u32 i = idx_[p];
    free_slots_.push_back(partials_[i].slot);
    if (i + 1 != partials_.size()) {
        partials_[i] = partials_.back();
        idx_[partials_[i].piece] = i;
    }
    partials_.pop_back();
    flags_[p] = static_cast<u8>(flags_[p] & ~kPartial);
    extra_purge(p);
}

void Picker::set_block_state(Partial& pt, u32 block, BlockState s) {
    u8& st = bstate_[slot_index(pt, block)];
    switch (static_cast<BlockState>(st)) {
        case BlockState::requested: --pt.requested; break;
        case BlockState::writing: --pt.writing; break;
        case BlockState::finished: --pt.finished; break;
        case BlockState::none: break;
    }
    switch (s) {
        case BlockState::requested: ++pt.requested; break;
        case BlockState::writing: ++pt.writing; break;
        case BlockState::finished: ++pt.finished; break;
        case BlockState::none:
            if (block < pt.first_free) pt.first_free = block;
            break;
    }
    st = static_cast<u8>(s);
}

void Picker::release_if_empty(u32 p) {
    const Partial* pt = partial_of(p);
    if (pt && pt->requested + pt->writing + pt->finished == 0) {
        remove_partial(p);
        requeue_if_wanted(p);
    }
}

bool Picker::extra_remove(u32 piece, u32 block, PeerId peer) {
    for (size_t k = 0; k < extra_.size(); ++k) {
        const ExtraRequest& e = extra_[k];
        if (e.piece == piece && e.block == block && e.peer == peer) {
            extra_[k] = extra_.back();
            extra_.pop_back();
            return true;
        }
    }
    return false;
}

bool Picker::extra_has(u32 piece, u32 block, PeerId peer) const {
    for (const ExtraRequest& e : extra_)
        if (e.piece == piece && e.block == block && e.peer == peer) return true;
    return false;
}

void Picker::extra_purge(u32 piece) {
    for (size_t k = 0; k < extra_.size();) {
        if (extra_[k].piece == piece) {
            extra_[k] = extra_.back();
            extra_.pop_back();
        } else {
            ++k;
        }
    }
}

// ---- have / priority ---------------------------------------------------------------------

void Picker::change_have(u32 p, bool have) {
    if (have == ((flags_[p] & kHave) != 0)) return;
    u32 size = piece_size(p);
    if (have) {
        if (flags_[p] & kPartial) remove_partial(p);
        if (flags_[p] & kQueued) queue_remove(p);
        flags_[p] |= kHave;
        have_.set(p);
        ++have_count_;
        if (prio_[p] > 0) {
            ++wanted_have_;
            wanted_bytes_left_ -= size;
            want_.clear(p);
        }
    } else {
        flags_[p] = static_cast<u8>(flags_[p] & ~kHave);
        have_.clear(p);
        --have_count_;
        if (prio_[p] > 0) {
            --wanted_have_;
            wanted_bytes_left_ += size;
            want_.set(p);
        }
        if (p < seq_cursor_) seq_cursor_ = p;
        requeue_if_wanted(p);
    }
}

void Picker::set_have(u32 p, bool have) {
    if (p >= n_) return;
    if (!have && (flags_[p] & kPartial)) {
        remove_partial(p);
        requeue_if_wanted(p);
    }
    change_have(p, have);
}

void Picker::set_priority(u32 p, u8 prio) {
    if (p >= n_) return;
    prio = std::min<u8>(prio, 7);
    u8 old = prio_[p];
    if (old == prio) return;
    if (flags_[p] & kQueued) queue_remove(p);
    prio_[p] = prio;
    bool was = old > 0, is = prio > 0;
    if (was != is) {
        if (is) ++wanted_total_;
        else --wanted_total_;
        if (flags_[p] & kHave) {
            if (is) ++wanted_have_;
            else --wanted_have_;
        } else {
            u32 size = piece_size(p);
            if (is) {
                wanted_bytes_left_ += size;
                want_.set(p);
            } else {
                wanted_bytes_left_ -= size;
                want_.clear(p);
            }
        }
    }
    requeue_if_wanted(p);
}

void Picker::set_priorities(std::span<const u8> prios) {
    size_t m = std::min<size_t>(prios.size(), n_);
    u32 max_avail = 0;
    for (u32 p = 0; p < m; ++p) {
        u8 prio = std::min<u8>(prios[p], 7);
        u8 old = prio_[p];
        if (old != prio) {
            bool was = old > 0, is = prio > 0;
            prio_[p] = prio;
            if (was != is) {
                if (is) ++wanted_total_;
                else --wanted_total_;
                if (flags_[p] & kHave) {
                    if (is) ++wanted_have_;
                    else --wanted_have_;
                } else {
                    u32 size = piece_size(p);
                    if (is) {
                        wanted_bytes_left_ += size;
                        want_.set(p);
                    } else {
                        wanted_bytes_left_ -= size;
                        want_.clear(p);
                    }
                }
            }
            bool queued = flags_[p] & kQueued;
            bool should = prio > 0 && !(flags_[p] & (kHave | kPartial));
            if (queued && !should) {
                flags_[p] = static_cast<u8>(flags_[p] & ~kQueued);
                --queued_;
            } else if (!queued && should) {
                flags_[p] |= kQueued;
                ++queued_;
            }
        }
    }
    for (u32 p = 0; p < n_; ++p)
        if (flags_[p] & kQueued) max_avail = std::max(max_avail, avail_[p]);
    rebuild_queue(std::max(stride_, max_avail + 1));
}

// ---- availability -----------------------------------------------------------------------------

void Picker::inc_availability(u32 p) {
    if (p >= n_) return;
    if ((flags_[p] & kQueued) && !dirty_) {
        queue_remove(p);
        ++avail_[p];
        queue_add(p);
    } else {
        ++avail_[p];
    }
}

void Picker::dec_availability(u32 p) {
    if (p >= n_ || avail_[p] == 0) return;
    if ((flags_[p] & kQueued) && !dirty_) {
        queue_remove(p);
        --avail_[p];
        queue_add(p);
    } else {
        --avail_[p];
    }
}

// Large bitfields (a peer joining or leaving): update the counters only and let the
// next pick rebuild the buckets once, which is several times cheaper than moving
// tens of thousands of pieces between buckets one by one - and a burst of joins
// costs a single rebuild.
void Picker::inc_availability(const Bitfield& has) {
    if (has.size() != n_) return;
    if (has.count() * 8 >= queued_ && has.count() >= 64) {
        dirty_ = true;
        for_each_set(has, [this](u32 p) { ++avail_[p]; });
        return;
    }
    for_each_set(has, [this](u32 p) { inc_availability(p); });
}

void Picker::dec_availability(const Bitfield& has) {
    if (has.size() != n_) return;
    if (has.count() * 8 >= queued_ && has.count() >= 64) {
        dirty_ = true;
        for_each_set(has, [this](u32 p) {
            if (avail_[p]) --avail_[p];
        });
        return;
    }
    for_each_set(has, [this](u32 p) { dec_availability(p); });
}

void Picker::add_seed() { ++num_seeds_; }
void Picker::remove_seed() {
    if (num_seeds_) --num_seeds_;
}
void Picker::peer_became_seed(const Bitfield& has) {
    dec_availability(has);
    add_seed();
}

// ---- picking -------------------------------------------------------------------------------------

size_t Picker::pick(PeerId peer, const Bitfield* peer_has, u32 num_blocks, const PickOptions& o,
                    std::vector<BlockRef>& out) {
    if (num_blocks == 0 || n_ == 0 || wanted_total_ == wanted_have_) return 0;
    if (peer_has && peer_has->size() != n_) return 0;
    ensure_queue();
    const size_t start = out.size();
    Ctx c{peer, peer_has, o, num_blocks, out};

    if (o.choked) {
        for (u32 p : o.allowed_fast) {
            if (!c.need) break;
            if (p < n_ && c.peer_has(p)) take_any(c, p);
        }
        return out.size() - start;
    }
    for (const PieceRange& r : o.deadlines) {
        u32 end = std::min(r.end, n_);
        for (u32 p = r.begin; p < end && c.need; ++p)
            if (c.peer_has(p)) take_any(c, p);
        if (!c.need) return out.size() - start;
    }
    if (o.sequential) {
        pick_sequential(c);
    } else {
        pick_partials(c, true);
        for (u32 p : o.suggested) {
            if (!c.need) break;
            if (p < n_ && (flags_[p] & kQueued) && c.peer_has(p)) take_new(c, p);
        }
        if (c.need && queued_) pick_new(c);
        if (c.need) pick_partials(c, false);
    }
    if (c.need && o.endgame && o.endgame_max_requests >= 2 && in_endgame()) pick_busy(c);
    return out.size() - start;
}

void Picker::take_free(Ctx& c, Partial& pt) {
    if (pt.free() == 0 || !c.need) return;
    const size_t base = size_t{pt.slot} * bpp_;
    u32 b = pt.first_free;
    for (; b < pt.blocks && c.need; ++b) {
        if (bstate_[base + b] != static_cast<u8>(BlockState::none)) continue;
        bstate_[base + b] = static_cast<u8>(BlockState::requested);
        breq_[base + b] = 1;
        bpeer_[base + b] = c.peer;
        ++pt.requested;
        c.out.push_back({pt.piece, b});
        --c.need;
    }
    pt.first_free = b;  // every block below b is now taken
}

void Picker::take_new(Ctx& c, u32 p) {
    Partial& pt = make_partial(p, c.peer, c.o.speed);
    take_free(c, pt);
}

void Picker::take_any(Ctx& c, u32 p) {
    u8 f = flags_[p];
    if ((f & kHave) || prio_[p] == 0) return;
    if (f & kPartial) take_free(c, partials_[idx_[p]]);
    else if (f & kQueued) take_new(c, p);
}

void Picker::pick_partials(Ctx& c, bool preferred) {
    cands_.clear();
    for (u32 i = 0; i < partials_.size(); ++i) {
        const Partial& pt = partials_[i];
        u32 free = pt.free();
        if (free == 0) continue;
        u32 p = pt.piece;
        u8 pr = prio_[p];
        if (pr == 0 || !c.peer_has(p)) continue;
        bool mine = pt.owner == c.peer;
        bool pref = mine || pt.owner == no_peer || (pt.speed == c.o.speed && !c.o.prefer_whole_pieces);
        if (pref != preferred) continue;
        // priority first, then pieces this peer started, then the ones closest to done
        u64 key = (u64{kBands - pr} << 60) | (u64{mine ? 0u : 1u} << 59) |
                  (u64{std::min<u32>(free, (1u << 27) - 1)} << 32) | i;
        cands_.push_back({key, i});
    }
    if (cands_.empty()) return;
    if (cands_.size() > 1)
        std::sort(cands_.begin(), cands_.end(), [](const Cand& a, const Cand& b) { return a.key < b.key; });
    for (const Cand& cd : cands_) {
        if (!c.need) break;
        take_free(c, partials_[cd.piece]);
    }
}

void Picker::pick_new(Ctx& c) {
    const bool rnd = have_count_ < random_first_;
    chosen_.clear();
    u64 acc = 0;
    // Visiting more pieces than the peer has (plus a bitfield scan's worth) means
    // its pieces sit in the common buckets: switch to scanning its bitfield.
    const size_t budget = c.has ? n_ / 64 + c.has->count() + 64 : SIZE_MAX;
    size_t scanned = 0;
    bool overflow = false, stop = false;
    auto visit = [&](u32 p) {
        if (++scanned > budget) {
            overflow = stop = true;
            return;
        }
        if (!c.peer_has(p)) return;
        chosen_.push_back(p);
        acc += blocks_in_piece(p);
        if (acc >= c.need) stop = true;
    };
    // Pieces only seeds have sit at availability 0; a bitfield peer can't have them.
    const u32 a0 = c.has ? 1 : 0;
    for (u32 band = 0; band < kBands && !stop; ++band) {
        const size_t base = size_t{band} * stride_;
        if (rnd) {
            size_t total = 0;
            for (u32 a = a0; a < stride_; ++a) total += buckets_[base + a].size();
            if (total == 0) continue;
            size_t r = rand_below(static_cast<u32>(std::min<size_t>(total, 0xFFFFFFFFu)));
            u32 a = a0;
            while (r >= buckets_[base + a].size()) {
                r -= buckets_[base + a].size();
                ++a;
            }
            size_t remaining = total;
            size_t off = r;
            while (remaining && !stop) {
                const auto& b = buckets_[base + a];
                for (; off < b.size() && remaining && !stop; ++off, --remaining) visit(b[off]);
                off = 0;
                a = a + 1 == stride_ ? a0 : a + 1;
            }
        } else {
            for (u32 a = a0; a < stride_ && !stop; ++a) {
                const auto& b = buckets_[base + a];
                const size_t sz = b.size();
                if (!sz) continue;
                size_t off = rand_below(static_cast<u32>(sz));
                for (size_t k = 0; k < sz && !stop; ++k) {
                    size_t i = off + k;
                    if (i >= sz) i -= sz;
                    visit(b[i]);
                }
            }
        }
    }
    for (u32 p : chosen_) {
        if (!c.need) break;
        take_new(c, p);
    }
    if (overflow && c.need) pick_sparse(c, rnd);
}

void Picker::pick_sparse(Ctx& c, bool random_order) {
    cands_.clear();
    const u32 salt = static_cast<u32>(rand64());
    for_each_set(*c.has, [&](u32 p) {
        if (!(flags_[p] & kQueued)) return;
        u64 band = kBands - prio_[p];
        u64 key = band << 61 | mix32(p ^ salt);
        if (!random_order) key |= u64{std::min<u32>(avail_[p], (1u << 29) - 1)} << 32;
        cands_.push_back({key, p});
    });
    if (cands_.empty()) return;
    auto by_key = [](const Cand& a, const Cand& b) { return a.key < b.key; };
    size_t m = std::min(cands_.size(), size_t{c.need / std::max(bpp_, 1u)} + 2);
    std::partial_sort(cands_.begin(), cands_.begin() + static_cast<std::ptrdiff_t>(m), cands_.end(), by_key);
    for (size_t i = 0; i < cands_.size() && c.need; ++i) {
        if (i == m) std::sort(cands_.begin() + static_cast<std::ptrdiff_t>(m), cands_.end(), by_key);
        take_new(c, cands_[i].piece);
    }
}

void Picker::pick_sequential(Ctx& c) {
    while (seq_cursor_ < n_ && (flags_[seq_cursor_] & kHave)) ++seq_cursor_;
    for (u32 p = seq_cursor_; p < n_ && c.need; ++p) {
        u8 f = flags_[p];
        if ((f & kHave) || prio_[p] == 0 || !c.peer_has(p)) continue;
        if (f & kPartial) take_free(c, partials_[idx_[p]]);
        else if (f & kQueued) take_new(c, p);
    }
}

bool Picker::in_endgame() const {
    if (wanted_total_ == wanted_have_) return false;
    if (any_queued_available()) return false;
    for (const Partial& pt : partials_)
        if (prio_[pt.piece] && pt.free() && avail_[pt.piece] + num_seeds_ > 0) return false;
    return true;
}

void Picker::pick_busy(Ctx& c) {
    const u32 max_req = std::min<u32>(c.o.endgame_max_requests, 255);
    // Blocks with the fewest outstanding requests first.
    for (u32 level = 1; level < max_req && c.need; ++level) {
        for (const Partial& pt : partials_) {
            if (!pt.requested) continue;
            const u32 p = pt.piece;
            if (!prio_[p] || !c.peer_has(p)) continue;
            const size_t base = size_t{pt.slot} * bpp_;
            for (u32 b = 0; b < pt.blocks && c.need; ++b) {
                if (bstate_[base + b] != static_cast<u8>(BlockState::requested) || breq_[base + b] != level) continue;
                if (bpeer_[base + b] == c.peer || extra_has(p, b, c.peer)) continue;
                ++breq_[base + b];
                extra_.push_back({p, b, c.peer});
                c.out.push_back({p, b});
                --c.need;
            }
            if (!c.need) return;
        }
    }
}

bool Picker::is_interesting(const Bitfield* has) const {
    if (wanted_total_ == wanted_have_) return false;
    if (!has) return true;
    if (has->size() != n_) return false;
    ByteSpan a = has->span(), w = want_.span();
    const size_t n = a.size();
    size_t i = 0;
    for (; i + 8 <= n; i += 8)
        if (load64(a.data() + i) & load64(w.data() + i)) return true;
    for (; i < n; ++i)
        if (a[i] & w[i]) return true;
    return false;
}

// ---- block bookkeeping ---------------------------------------------------------------------------

bool Picker::mark_requested(BlockRef b, PeerId peer) {
    if (!valid(b) || (flags_[b.piece] & kHave)) return false;
    Partial* pt = partial_of(b.piece);
    if (!pt) pt = &make_partial(b.piece, peer, SpeedClass::medium);
    size_t i = slot_index(*pt, b.block);
    switch (static_cast<BlockState>(bstate_[i])) {
        case BlockState::none:
            set_block_state(*pt, b.block, BlockState::requested);
            breq_[i] = 1;
            bpeer_[i] = peer;
            return true;
        case BlockState::requested:
            if (bpeer_[i] == peer || breq_[i] == 255 || extra_has(b.piece, b.block, peer)) return false;
            ++breq_[i];
            extra_.push_back({b.piece, b.block, peer});
            return true;
        default: return false;
    }
}

void Picker::abort_request(BlockRef b, PeerId peer) {
    if (!valid(b)) return;
    Partial* pt = partial_of(b.piece);
    if (!pt) return;
    size_t i = slot_index(*pt, b.block);
    switch (static_cast<BlockState>(bstate_[i])) {
        case BlockState::requested:
            if (bpeer_[i] == peer) {
                // Promote a duplicate requester, if any, to primary.
                for (size_t k = 0; k < extra_.size(); ++k) {
                    if (extra_[k].piece == b.piece && extra_[k].block == b.block) {
                        bpeer_[i] = extra_[k].peer;
                        extra_[k] = extra_.back();
                        extra_.pop_back();
                        --breq_[i];
                        return;
                    }
                }
                breq_[i] = 0;
                bpeer_[i] = no_peer;
                set_block_state(*pt, b.block, BlockState::none);
                release_if_empty(b.piece);
            } else if (extra_remove(b.piece, b.block, peer)) {
                --breq_[i];
            }
            break;
        case BlockState::writing:
        case BlockState::finished:
            if (extra_remove(b.piece, b.block, peer) && breq_[i]) --breq_[i];
            break;
        case BlockState::none: break;
    }
}

void Picker::abort_peer(PeerId peer) {
    for (size_t k = 0; k < extra_.size();) {
        if (extra_[k].peer == peer) {
            const size_t before = extra_.size();
            abort_request({extra_[k].piece, extra_[k].block}, peer);  // removes entry k
            if (extra_.size() == before) {  // stale entry (should not happen): drop it
                extra_[k] = extra_.back();
                extra_.pop_back();
            }
            continue;
        }
        ++k;
    }
    for (size_t i = partials_.size(); i-- > 0;) {
        if (i >= partials_.size()) continue;
        const u32 p = partials_[i].piece;
        if (partials_[i].owner == peer) partials_[i].owner = no_peer;
        if (!partials_[i].requested) continue;
        for (u32 b = 0;; ++b) {
            const Partial* pt = partial_of(p);
            if (!pt || b >= pt->blocks) break;
            size_t si = slot_index(*pt, b);
            if (bstate_[si] == static_cast<u8>(BlockState::requested) && bpeer_[si] == peer) abort_request({p, b}, peer);
        }
    }
}

ReceiveResult Picker::mark_received(BlockRef b, PeerId peer) {
    if (!valid(b)) return ReceiveResult::invalid;
    if (flags_[b.piece] & kHave) return ReceiveResult::duplicate;
    Partial* pt = partial_of(b.piece);
    if (!pt) pt = &make_partial(b.piece, peer, SpeedClass::medium);
    size_t i = slot_index(*pt, b.block);
    switch (static_cast<BlockState>(bstate_[i])) {
        case BlockState::none:
            set_block_state(*pt, b.block, BlockState::writing);
            bpeer_[i] = peer;
            breq_[i] = 0;
            return ReceiveResult::accepted;
        case BlockState::requested: {
            u32 outstanding = breq_[i];
            const PeerId primary = bpeer_[i];
            if (primary == peer) {
                --outstanding;
            } else {
                if (extra_remove(b.piece, b.block, peer)) --outstanding;
                extra_.push_back({b.piece, b.block, primary});  // still outstanding there
            }
            set_block_state(*pt, b.block, BlockState::writing);
            bpeer_[i] = peer;
            breq_[i] = static_cast<u8>(outstanding);
            return ReceiveResult::accepted;
        }
        case BlockState::writing:
        case BlockState::finished:
            if (extra_remove(b.piece, b.block, peer) && breq_[i]) --breq_[i];
            return ReceiveResult::duplicate;
    }
    return ReceiveResult::invalid;
}

bool Picker::mark_written(BlockRef b) {
    if (!valid(b)) return false;
    Partial* pt = partial_of(b.piece);
    if (!pt) return false;
    size_t i = slot_index(*pt, b.block);
    if (bstate_[i] != static_cast<u8>(BlockState::writing)) return false;
    set_block_state(*pt, b.block, BlockState::finished);
    return pt->finished == pt->blocks;
}

void Picker::mark_write_failed(BlockRef b) {
    if (!valid(b)) return;
    Partial* pt = partial_of(b.piece);
    if (!pt) return;
    size_t i = slot_index(*pt, b.block);
    if (bstate_[i] != static_cast<u8>(BlockState::writing)) return;
    for (size_t k = 0; k < extra_.size();) {
        if (extra_[k].piece == b.piece && extra_[k].block == b.block) {
            extra_[k] = extra_.back();
            extra_.pop_back();
        } else {
            ++k;
        }
    }
    breq_[i] = 0;
    bpeer_[i] = no_peer;
    set_block_state(*pt, b.block, BlockState::none);
    release_if_empty(b.piece);
}

void Picker::piece_passed(u32 p) {
    if (p >= n_) return;
    change_have(p, true);
}

void Picker::piece_failed(u32 p, std::vector<PeerId>* contributors) {
    if (p >= n_) return;
    const Partial* pt = partial_of(p);
    if (!pt) return;
    if (contributors) {
        const size_t start = contributors->size();
        const size_t base = size_t{pt->slot} * bpp_;
        for (u32 b = 0; b < pt->blocks; ++b) {
            u8 s = bstate_[base + b];
            if (s != static_cast<u8>(BlockState::writing) && s != static_cast<u8>(BlockState::finished)) continue;
            PeerId q = bpeer_[base + b];
            if (q != no_peer &&
                std::find(contributors->begin() + static_cast<std::ptrdiff_t>(start), contributors->end(), q) ==
                    contributors->end())
                contributors->push_back(q);
        }
    }
    remove_partial(p);
    requeue_if_wanted(p);
}

BlockState Picker::block_state(BlockRef b) const {
    if (!valid(b)) return BlockState::none;
    if (flags_[b.piece] & kHave) return BlockState::finished;
    const Partial* pt = partial_of(b.piece);
    return pt ? static_cast<BlockState>(bstate_[slot_index(*pt, b.block)]) : BlockState::none;
}

u32 Picker::block_requests(BlockRef b) const {
    if (!valid(b)) return 0;
    const Partial* pt = partial_of(b.piece);
    return pt ? breq_[slot_index(*pt, b.block)] : 0;
}

PeerId Picker::block_peer(BlockRef b) const {
    if (!valid(b)) return no_peer;
    const Partial* pt = partial_of(b.piece);
    return pt ? bpeer_[slot_index(*pt, b.block)] : no_peer;
}

bool Picker::is_hashing(u32 p) const {
    if (p >= n_) return false;
    const Partial* pt = partial_of(p);
    return pt && pt->finished == pt->blocks;
}

// ---- diagnostics ------------------------------------------------------------------------------------

UnavailableInfo Picker::unavailable() const {
    UnavailableInfo r;
    if (num_seeds_ || n_ == 0) return r;
    if (dirty_) {
        for (u32 p = 0; p < n_; ++p) {
            if ((flags_[p] & kQueued) && !avail_[p]) {
                ++r.pieces;
                r.bytes += piece_size(p);
            }
        }
    } else {
        for (u32 band = 0; band < kBands; ++band) {
            for (u32 p : buckets_[size_t{band} * stride_]) {
                ++r.pieces;
                r.bytes += piece_size(p);
            }
        }
    }
    for (const Partial& pt : partials_) {
        const u32 p = pt.piece;
        if (!prio_[p] || avail_[p] || pt.finished + pt.writing == pt.blocks) continue;
        u64 bytes = 0;
        const size_t base = size_t{pt.slot} * bpp_;
        for (u32 b = 0; b < pt.blocks; ++b) {
            u8 s = bstate_[base + b];
            if (s == static_cast<u8>(BlockState::none) || s == static_cast<u8>(BlockState::requested))
                bytes += block_length({p, b});
        }
        ++r.pieces;
        r.bytes += bytes;
    }
    return r;
}

double Picker::distributed_copies() const {
    if (n_ == 0) return 0;
    u32 min = 0xFFFFFFFFu;
    u64 at_min = 0, above = 0;
    for (u32 p = 0; p < n_; ++p) {
        u32 c = avail_[p] + ((flags_[p] & kHave) ? 1u : 0u);
        if (c < min) {
            above += at_min;
            at_min = 1;
            min = c;
        } else if (c == min) {
            ++at_min;
        } else {
            ++above;
        }
    }
    return static_cast<double>(min + num_seeds_) + static_cast<double>(above) / n_;
}

PieceStatus Picker::piece_status(u32 p) const {
    if (p >= n_) return PieceStatus::skipped;
    const u8 f = flags_[p];
    if (f & kHave) return PieceStatus::have;
    if (f & kPartial) {
        const Partial& pt = partials_[idx_[p]];
        if (pt.finished == pt.blocks) return PieceStatus::hashing;
        if (pt.writing + pt.finished) return PieceStatus::partial;
        return PieceStatus::requested;
    }
    if (!prio_[p]) return PieceStatus::skipped;
    if (avail_[p] + num_seeds_ == 0) return PieceStatus::unavailable;
    return PieceStatus::missing;
}

void Picker::piece_map(std::vector<PieceStatus>& out) const {
    out.resize(n_);
    for (u32 p = 0; p < n_; ++p) out[p] = piece_status(p);
}

PickerStats Picker::stats() const {
    PickerStats s;
    s.num_pieces = n_;
    s.have = have_count_;
    s.wanted_total = wanted_total_;
    s.wanted_left = wanted_total_ - wanted_have_;
    s.partial = static_cast<u32>(partials_.size());
    for (const Partial& pt : partials_)
        if (pt.finished == pt.blocks) ++s.hashing;
    s.seeds = num_seeds_;
    s.wanted_bytes_left = wanted_bytes_left_;
    UnavailableInfo u = unavailable();
    s.unavailable_pieces = u.pieces;
    s.unavailable_bytes = u.bytes;
    // Missing wanted pieces are either queued or partial.
    u32 min = queued_min_availability();
    for (const Partial& pt : partials_)
        if (prio_[pt.piece]) min = std::min(min, avail_[pt.piece]);
    s.min_wanted_availability = s.wanted_left && min != 0xFFFFFFFFu ? min + num_seeds_ : 0;
    s.distributed_copies = distributed_copies();
    s.endgame = in_endgame();
    return s;
}

}  // namespace mn::wire
