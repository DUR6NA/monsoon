#include "font/atlas.hpp"

#include <algorithm>
#include <climits>
#include <cstring>

namespace mn::font {

namespace {
constexpr size_t kMaxDirtyRects = 48;

int round_up_pow2(int v, int start) {
    int s = start;
    while (s < v) s *= 2;
    return s;
}
}  // namespace

// --- page --------------------------------------------------------------------------

bool AtlasPage::place(int w, int h, int& out_x, int& out_y) {
    // Skyline bottom-left: lowest resulting top edge, then least wasted area.
    int best_y = INT_MAX, best_waste = INT_MAX;
    size_t best_i = SIZE_MAX;
    for (size_t i = 0; i < skyline_.size(); ++i) {
        int x = skyline_[i].x;
        if (x + w > width_) break;
        int y = 0, waste = 0, remaining = w;
        size_t j = i;
        while (remaining > 0 && j < skyline_.size()) {
            y = std::max(y, skyline_[j].y);
            remaining -= skyline_[j].w;
            ++j;
        }
        if (remaining > 0 || y + h > height_) continue;
        // Area trapped under the new rectangle.
        remaining = w;
        for (size_t k = i; k < j; ++k) {
            int seg = std::min(remaining, skyline_[k].w);
            waste += seg * (y - skyline_[k].y);
            remaining -= seg;
        }
        if (y < best_y || (y == best_y && waste < best_waste)) {
            best_y = y;
            best_waste = waste;
            best_i = i;
        }
    }
    if (best_i == SIZE_MAX) return false;
    int x = skyline_[best_i].x;
    Node nn{x, best_y + h, w};
    skyline_.insert(skyline_.begin() + static_cast<std::ptrdiff_t>(best_i), nn);
    // Shrink or remove the nodes now covered by the new one.
    size_t k = best_i + 1;
    while (k < skyline_.size()) {
        Node& n = skyline_[k];
        int covered_end = x + w;
        if (n.x >= covered_end) break;
        int overlap = covered_end - n.x;
        if (overlap >= n.w) {
            skyline_.erase(skyline_.begin() + static_cast<std::ptrdiff_t>(k));
        } else {
            n.x += overlap;
            n.w -= overlap;
            break;
        }
    }
    // Merge neighbours of equal height.
    for (size_t m = 0; m + 1 < skyline_.size();) {
        if (skyline_[m].y == skyline_[m + 1].y) {
            skyline_[m].w += skyline_[m + 1].w;
            skyline_.erase(skyline_.begin() + static_cast<std::ptrdiff_t>(m + 1));
        } else {
            ++m;
        }
    }
    out_x = x;
    out_y = best_y;
    used_area_ += static_cast<size_t>(w) * static_cast<size_t>(h);
    return true;
}

void AtlasPage::grow(int new_size) {
    if (new_size <= width_ && new_size <= height_) return;
    std::vector<u8> np(static_cast<size_t>(new_size) * static_cast<size_t>(new_size), 0);
    for (int y = 0; y < height_; ++y) {
        std::memcpy(np.data() + static_cast<size_t>(y) * static_cast<size_t>(new_size),
                    pixels_.data() + static_cast<size_t>(y) * static_cast<size_t>(width_), static_cast<size_t>(width_));
    }
    pixels_ = std::move(np);
    if (new_size > width_) {
        if (!skyline_.empty() && skyline_.back().y == 0) skyline_.back().w += new_size - width_;
        else skyline_.push_back({width_, 0, new_size - width_});
    }
    width_ = height_ = new_size;
    dirty_.assign(1, IRect{0, 0, width_, height_});
}

void AtlasPage::reset() {
    std::fill(pixels_.begin(), pixels_.end(), u8{0});
    skyline_.assign(1, Node{0, 0, width_});
    dirty_.assign(1, IRect{0, 0, width_, height_});
    used_area_ = 0;
}

void AtlasPage::mark_dirty(IRect r) {
    if (r.w <= 0 || r.h <= 0) return;
    if (!dirty_.empty()) {
        IRect& last = dirty_.back();
        int x0 = std::min(last.x, r.x), y0 = std::min(last.y, r.y);
        int x1 = std::max(last.x + last.w, r.x + r.w), y1 = std::max(last.y + last.h, r.y + r.h);
        long long merged = static_cast<long long>(x1 - x0) * (y1 - y0);
        long long sum = static_cast<long long>(last.w) * last.h + static_cast<long long>(r.w) * r.h;
        if (merged <= sum * 2) {
            last = {x0, y0, x1 - x0, y1 - y0};
            return;
        }
    }
    dirty_.push_back(r);
    if (dirty_.size() > kMaxDirtyRects) {
        IRect u = dirty_[0];
        for (const IRect& d : dirty_) {
            int x0 = std::min(u.x, d.x), y0 = std::min(u.y, d.y);
            int x1 = std::max(u.x + u.w, d.x + d.w), y1 = std::max(u.y + u.h, d.y + d.h);
            u = {x0, y0, x1 - x0, y1 - y0};
        }
        dirty_.assign(1, u);
    }
}

// --- atlas -----------------------------------------------------------------------------

Atlas::Atlas(Config cfg) : cfg_(cfg) {
    cfg_.initial_size = std::clamp(cfg_.initial_size, 64, 16384);
    cfg_.max_size = std::clamp(cfg_.max_size, cfg_.initial_size, 16384);
    cfg_.max_pages = std::clamp<u32>(cfg_.max_pages, 1, 64);
    cfg_.padding = std::clamp(cfg_.padding, 0, 8);
}

AtlasPage& Atlas::add_page(int size) {
    AtlasPage p;
    p.id_ = static_cast<u32>(pages_.size());
    p.width_ = p.height_ = size;
    p.pixels_.assign(static_cast<size_t>(size) * static_cast<size_t>(size), 0);
    p.skyline_.assign(1, AtlasPage::Node{0, 0, size});
    p.generation_ = ++generation_counter_;
    p.dirty_.assign(1, IRect{0, 0, size, size});
    p.last_used_ = frame_;
    pages_.push_back(std::move(p));
    return pages_.back();
}

void Atlas::reset_page(AtlasPage& p) {
    p.reset();
    p.generation_ = ++generation_counter_;
    ++epoch_;
    last_evicted_ = p.id_;
}

std::optional<Atlas::Allocation> Atlas::allocate(int w, int h) {
    if (w <= 0 || h <= 0) return std::nullopt;
    const int pw = w + cfg_.padding, ph = h + cfg_.padding;
    if (pw > cfg_.max_size || ph > cfg_.max_size) return std::nullopt;
    auto try_page = [&](AtlasPage& p) -> std::optional<Allocation> {
        int x, y;
        if (!p.place(pw, ph, x, y)) return std::nullopt;
        p.last_used_ = frame_;
        return Allocation{p.id_, IRect{x, y, w, h}};
    };
    // 1. Free space in an existing page (newest first: older pages are fuller).
    for (size_t i = pages_.size(); i-- > 0;)
        if (auto a = try_page(pages_[i])) return a;
    // 2. Grow a page that is below the maximum size.
    for (size_t i = pages_.size(); i-- > 0;) {
        AtlasPage& p = pages_[i];
        while (p.width_ < cfg_.max_size) {
            p.grow(std::min(p.width_ * 2, cfg_.max_size));
            p.generation_ = ++generation_counter_;
            if (auto a = try_page(p)) return a;
        }
    }
    // 3. Add a page.
    if (pages_.size() < cfg_.max_pages) {
        int size = std::min(round_up_pow2(std::max(pw, ph), cfg_.initial_size), cfg_.max_size);
        AtlasPage& p = add_page(size);
        if (auto a = try_page(p)) return a;
    }
    // 4. Evict the least recently used page (prefer one not used this frame).
    AtlasPage* victim = nullptr;
    for (AtlasPage& p : pages_) {
        if (!victim || p.last_used_ < victim->last_used_) victim = &p;
    }
    if (!victim) return std::nullopt;
    reset_page(*victim);
    return try_page(*victim);
}

void Atlas::write(const Allocation& a, const u8* src, size_t src_stride) {
    if (a.page >= pages_.size() || !src) return;
    AtlasPage& p = pages_[a.page];
    const IRect& r = a.rect;
    if (r.x < 0 || r.y < 0 || r.x + r.w > p.width_ || r.y + r.h > p.height_) return;
    for (int y = 0; y < r.h; ++y) {
        std::memcpy(p.pixels_.data() + static_cast<size_t>(r.y + y) * static_cast<size_t>(p.width_) + static_cast<size_t>(r.x),
                    src + static_cast<size_t>(y) * src_stride, static_cast<size_t>(r.w));
    }
    p.mark_dirty(r);
}

void Atlas::touch(u32 page) {
    if (page < pages_.size()) pages_[page].last_used_ = frame_;
}

void Atlas::clear_dirty() {
    for (AtlasPage& p : pages_) p.clear_dirty();
}

void Atlas::clear() {
    for (AtlasPage& p : pages_) reset_page(p);
}

}  // namespace mn::font
