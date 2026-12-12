// OpenType / TrueType face: parses .ttf, .otf and one face of a .ttc/.otc
// collection. Every read is bounds-checked; malformed fonts produce errors or
// empty glyphs, never crashes.
//
// Supported tables: head, hhea, hmtx, maxp, cmap (formats 0, 4, 6, 12, 13),
// loca + glyf (simple and composite glyphs, incl. point matching), CFF
// (Type 2 charstrings, CID-keyed), OS/2, name, post, kern (format 0) and GPOS
// pair adjustment (lookup type 2 formats 1 and 2, also via extension lookups)
// for the 'kern' feature.
//
// Not thread-safe: kerning lookups use an internal cache. Use one Face per thread.
#pragma once

#include <array>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "base/error.hpp"
#include "base/types.hpp"
#include "font/cff.hpp"
#include "font/font_data.hpp"
#include "font/path.hpp"

namespace mn::font {

using GlyphId = u32;

// Script used to pick GPOS kerning lookups.
enum class KernScript : u8 { latin, cyrillic, greek, other };

struct FaceMetrics {
    u16 units_per_em = 1000;
    // Line metrics in font units (OS/2 typo metrics when USE_TYPO_METRICS is
    // set, else hhea, else OS/2 win metrics). descender is negative.
    i16 ascender = 0;
    i16 descender = 0;
    i16 line_gap = 0;
    i16 x_height = 0;
    i16 cap_height = 0;
    i16 underline_position = 0;  // top of the underline, negative = below the baseline
    i16 underline_thickness = 0;
    i16 strikeout_position = 0;
    i16 strikeout_thickness = 0;
    i16 x_min = 0, y_min = 0, x_max = 0, y_max = 0;  // head bounding box
};

struct FaceInfo {
    std::string family;     // typographic family (name ID 16), else name ID 1
    std::string subfamily;  // typographic subfamily (17), else 2
    std::string full_name;  // name ID 4
    std::string postscript_name;
    u16 weight = 400;       // OS/2 usWeightClass (100..900)
    u16 width = 5;          // OS/2 usWidthClass (1..9)
    bool italic = false;
    bool monospace = false;
    bool symbol_encoding = false;  // (3,0) cmap: code points live at U+F0xx
};

class Face {
public:
    // Number of faces in a font file: 1 for .ttf/.otf, N for collections, 0 if
    // the data is not a supported font.
    static u32 face_count(ByteSpan data);

    static std::unique_ptr<Face> load(std::shared_ptr<const FontData> data, u32 index = 0,
                                      Error* err = nullptr);

    const FaceInfo& info() const { return info_; }
    const FaceMetrics& metrics() const { return metrics_; }
    u32 glyph_count() const { return num_glyphs_; }
    u32 face_index() const { return index_; }
    bool is_cff() const { return cff_ != nullptr; }
    const std::shared_ptr<const FontData>& data() const { return data_; }

    // Raw table bytes ("glyf", "GPOS", ...); empty when absent.
    ByteSpan table(std::string_view tag) const;

    // Glyph for a code point, 0 (.notdef) when unmapped.
    GlyphId glyph_index(char32_t cp) const;
    bool has_glyph(char32_t cp) const { return glyph_index(cp) != 0; }
    u16 advance_width(GlyphId g) const;
    i16 left_side_bearing(GlyphId g) const;

    // Appends the outline in font units (y up) to `out`. Returns false for an
    // invalid id or malformed data (nothing is appended then). Empty glyphs
    // such as the space return true with nothing appended.
    bool outline(GlyphId g, Path& out) const;

    // Horizontal pair adjustment in font units (GPOS 'kern' when the font has
    // it, else the legacy 'kern' table). 0 when there is none.
    i32 kerning(GlyphId left, GlyphId right, KernScript script = KernScript::latin) const;
    bool has_kerning() const { return has_gpos_kern_ || !kern_subtables_.empty(); }

    // GPOS mark attachment ('mark' feature, MarkBasePos): offset in font units
    // of the mark glyph's origin relative to the base glyph's origin.
    bool mark_to_base(GlyphId base, GlyphId mark, KernScript script, float& dx, float& dy) const;
    // GPOS mark stacking ('mkmk' feature, MarkMarkPos): offset of `mark` relative to `prev_mark`.
    bool mark_to_mark(GlyphId prev_mark, GlyphId mark, KernScript script, float& dx, float& dy) const;

    // Ink bounding box in font units (glyf header or CFF outline). False for empty glyphs.
    bool glyph_bounds(GlyphId g, PathBounds& out) const;

    // Calls fn(first, last) for each inclusive range of mapped code points.
    void for_each_mapped_range(const std::function<void(char32_t, char32_t)>& fn) const;

private:
    Face() = default;
    Error parse(u32 index);
    Error parse_cmap();
    void parse_names();
    void parse_os2_and_metrics();
    void parse_gpos();
    void parse_kern();
    GlyphId cmap_lookup(char32_t cp) const;
    ByteSpan glyf_data(GlyphId g) const;

    struct TTPoint {
        float x, y;
        bool on;
    };
    bool tt_points(GlyphId g, int depth, std::vector<TTPoint>& pts, std::vector<u32>& ends,
                   size_t& budget) const;

    i32 gpos_kerning(GlyphId left, GlyphId right, KernScript script) const;
    const std::vector<u16>* lookups_for(int feature, KernScript script) const;
    bool mark_attach(int feature, GlyphId base, GlyphId mark, KernScript script, float& dx, float& dy) const;
    i32 legacy_kerning(GlyphId left, GlyphId right) const;

    std::shared_ptr<const FontData> data_;
    ByteSpan file_;
    u32 index_ = 0;
    struct TableRec {
        u32 tag;
        ByteSpan span;
    };
    std::vector<TableRec> tables_;

    ByteSpan head_, maxp_, hhea_, hmtx_, cmap_, loca_, glyf_, os2_, name_, post_, kern_, gpos_;
    u32 num_glyphs_ = 0;
    u32 num_hmetrics_ = 0;
    bool long_loca_ = false;

    ByteSpan cmap_sub_;  // selected cmap subtable (to the end of the cmap table)
    u16 cmap_format_ = 0;

    std::unique_ptr<CffFont> cff_;

    FaceInfo info_;
    FaceMetrics metrics_;

    struct GposLookup {
        std::vector<u32> subtables;  // absolute offsets of the (extension-resolved) subtables in GPOS
    };
    std::vector<GposLookup> gpos_lookups_;
    // [feature: kern, mark, mkmk][script: latn, cyrl, grek, DFLT] -> gpos_lookups_ indices
    std::array<std::array<std::vector<u16>, 4>, 3> script_lookups_;
    bool has_gpos_kern_ = false;

    struct KernSubtable {
        ByteSpan pairs;
        u32 count;
        bool override_;
    };
    std::vector<KernSubtable> kern_subtables_;

    mutable std::unordered_map<u64, i32> kern_cache_;
};

}  // namespace mn::font
