// CFF (Compact Font Format, version 1) outlines: Type 2 charstrings with local
// and global subroutines, CID-keyed fonts (FDArray/FDSelect) and the
// deprecated seac accent composition. Hints are parsed and discarded.
#pragma once

#include <unordered_map>
#include <vector>

#include "base/error.hpp"
#include "base/types.hpp"
#include "font/path.hpp"

namespace mn::font {

struct CffIndex {
    ByteSpan data;          // the whole CFF table
    u32 count = 0;
    u8 off_size = 0;
    size_t offsets_pos = 0;  // position of the offset array
    size_t data_base = 0;    // position of the byte before the first object
    size_t end = 0;          // first byte after the INDEX

    // Object i, or an empty span when the index entry is malformed.
    ByteSpan item(u32 i) const;
};

class CffFont {
public:
    // Parses the 'CFF ' table. `num_glyphs` comes from maxp.
    Error parse(ByteSpan cff, u32 num_glyphs);

    // Appends the glyph outline (font units, y up). Returns false for
    // malformed charstrings (the path is then cleared).
    bool outline(u32 glyph, Path& out) const;

    u32 glyph_count() const { return charstrings_.count; }

private:
    struct Context;
    bool run(Context& ctx, ByteSpan code, int depth) const;
    bool glyph_for_standard_code(int code, u32& glyph) const;
    void build_charset_map(size_t charset_offset);
    int fd_for_glyph(u32 glyph) const;
    const CffIndex* local_subrs_for(u32 glyph) const;

    ByteSpan cff_;
    CffIndex charstrings_;
    CffIndex global_subrs_;
    CffIndex local_subrs_;               // non-CID fonts
    std::vector<CffIndex> fd_subrs_;     // CID fonts: per Font DICT
    size_t fd_select_ = 0;               // offset of FDSelect (0 = none)
    bool cid_ = false;
    u32 num_glyphs_ = 0;
    std::unordered_map<u16, u32> sid_to_glyph_;  // seac support (non-CID fonts)
};

}  // namespace mn::font
