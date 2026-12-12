// R8 texture atlas for glyph bitmaps. Pages start at `initial_size` squared
// and double up to `max_size`; more pages are added up to `max_pages`. When
// everything is full the least recently used page is reset (cleared) and its
// glyphs must be re-rasterized: `epoch()` changes whenever that happens.
//
// No GPU code: a renderer mirrors each page in a texture. Per frame it checks
// every page: when `generation()` changed (resize/reset) it re-creates and
// fully uploads the texture, otherwise it uploads `dirty_rects()`; then it
// calls `clear_dirty()`.
#pragma once

#include <optional>
#include <vector>

#include "base/types.hpp"

namespace mn::font {

struct IRect {
    int x = 0, y = 0, w = 0, h = 0;
    bool operator==(const IRect&) const = default;
};

class AtlasPage {
public:
    u32 id() const { return id_; }
    int width() const { return width_; }
    int height() const { return height_; }
    const u8* pixels() const { return pixels_.data(); }  // width*height bytes, row-major
    // Changes when the page is resized or reset (texture must be re-created/re-uploaded).
    u64 generation() const { return generation_; }
    // Regions written since the last clear_dirty() (merged, at most a few dozen).
    const std::vector<IRect>& dirty_rects() const { return dirty_; }
    void clear_dirty() { dirty_.clear(); }
    u64 last_used_frame() const { return last_used_; }

private:
    friend class Atlas;
    struct Node {
        int x, y, w;
    };
    bool place(int w, int h, int& out_x, int& out_y);
    void grow(int new_size);
    void reset();
    void mark_dirty(IRect r);

    u32 id_ = 0;
    int width_ = 0, height_ = 0;
    std::vector<u8> pixels_;
    std::vector<Node> skyline_;
    std::vector<IRect> dirty_;
    u64 generation_ = 1;
    u64 last_used_ = 0;
    size_t used_area_ = 0;
};

class Atlas {
public:
    struct Config {
        int initial_size = 1024;
        int max_size = 4096;
        u32 max_pages = 4;
        int padding = 1;  // transparent gap kept around every rectangle
    };
    struct Allocation {
        u32 page = 0;
        IRect rect;  // where the w x h content goes (padding excluded)
    };

    Atlas() : Atlas(Config{}) {}
    explicit Atlas(Config cfg);

    // Reserves a w x h rectangle. May grow a page, add a page, or reset the
    // least recently used page (in that order of preference). Returns nullopt
    // only when the rectangle is larger than a maximal page.
    std::optional<Allocation> allocate(int w, int h);
    // Copies a w x h block (rows `src_stride` bytes apart) into the page and marks it dirty.
    void write(const Allocation& a, const u8* src, size_t src_stride);

    void begin_frame() { ++frame_; }
    u64 frame() const { return frame_; }
    void touch(u32 page);
    // Increments whenever a page is reset; positions handed out before are stale.
    u64 epoch() const { return epoch_; }
    // The page id reset by the most recent eviction (valid when epoch() > 0).
    u32 last_evicted_page() const { return last_evicted_; }

    const std::vector<AtlasPage>& pages() const { return pages_; }
    const AtlasPage* page(u32 id) const { return id < pages_.size() ? &pages_[id] : nullptr; }
    void clear_dirty();
    // Drops every page (all cached positions become stale).
    void clear();
    const Config& config() const { return cfg_; }

private:
    AtlasPage& add_page(int size);
    void reset_page(AtlasPage& p);

    Config cfg_;
    std::vector<AtlasPage> pages_;
    u64 frame_ = 1;
    u64 epoch_ = 0;
    u64 generation_counter_ = 1;
    u32 last_evicted_ = 0;
};

}  // namespace mn::font
