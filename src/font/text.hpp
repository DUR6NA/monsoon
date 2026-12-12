// Text layout and the glyph cache: UTF-8 -> lines of positioned glyphs that
// reference rasterized bitmaps in the glyph atlas.
//
// Pipeline: UTF-8 decode -> clusters (base + combining marks) -> bidi levels
// -> per-cluster font selection (style face -> configured fallbacks -> system
// fallback) -> advances + kerning -> line breaking (word/character, hard
// breaks) -> max_lines / ellipsis (end or middle) -> visual reordering of RTL
// runs -> alignment -> glyph rasterization into the atlas.
//
// Threading: a TextEngine and the Layouts it returns belong to one thread (the
// UI thread). Coordinates are physical pixels with y pointing down; the layout
// origin is the top-left corner of the first line box. Draw a layout at an
// integral origin for crisp text.
#pragma once

#include <list>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "base/error.hpp"
#include "base/types.hpp"
#include "font/atlas.hpp"
#include "font/face.hpp"
#include "font/raster.hpp"
#include "font/system_fonts.hpp"

namespace mn::font {

using FontId = u32;
inline constexpr FontId kNoFont = 0;

enum class Wrap : u8 { none, word, character };
enum class Ellipsis : u8 { none, end, middle };
// start/end follow the paragraph direction (start = left for LTR, right for RTL).
enum class Align : u8 { start, left, center, right, end };

struct TextStyle {
    std::string family;       // empty = default family (Inter when embedded fonts are loaded)
    FontId face = kNoFont;    // explicit face; overrides family/weight/italic
    float size_px = 14.f;
    float letter_spacing = 0.f;  // px added after every cluster
    u16 weight = 400;            // 100..900; synthesized (emboldened) when no face is bold enough
    bool italic = false;         // synthesized (sheared) when the family has no italic
    float line_height = 0.f;     // px; 0 = the font's natural line height

    bool operator==(const TextStyle&) const = default;
};

struct LayoutOptions {
    float max_width = 0.f;  // px; 0 = unbounded
    Wrap wrap = Wrap::word;
    u32 max_lines = 0;      // 0 = unlimited
    Ellipsis ellipsis = Ellipsis::none;
    Align align = Align::start;

    bool operator==(const LayoutOptions&) const = default;
};

struct RectF {
    float x = 0.f, y = 0.f, w = 0.f, h = 0.f;
    bool operator==(const RectF&) const = default;
};

struct PositionedGlyph {
    u32 page = 0;        // atlas page id
    IRect uv;            // pixel rectangle inside the page
    RectF dst;           // destination rectangle relative to the layout origin
    u32 byte_index = 0;  // first byte of the source cluster
};

struct LayoutLine {
    float x = 0.f;         // left edge of the line content (after alignment)
    float top = 0.f;       // top of the line box
    float width = 0.f;     // content width (trailing spaces excluded)
    float height = 0.f;    // line box height
    float baseline = 0.f;  // baseline y relative to the layout origin
    u32 byte_begin = 0;    // logical source range of the line (excludes the line break)
    u32 byte_end = 0;
    u32 content_end = 0;    // byte_end minus trailing spaces
    u32 cluster_begin = 0;  // range in Layout::clusters (visual order)
    u32 cluster_count = 0;
    bool hard_break = false;  // the line ended with a newline
    bool truncated = false;   // an ellipsis replaced part of the text
    bool rtl = false;         // paragraph direction
};

struct LayoutCluster {
    float x0 = 0.f, x1 = 0.f;  // horizontal extent relative to the layout origin
    u32 byte_begin = 0, byte_end = 0;
    bool rtl = false;
    bool ellipsis = false;     // the "…" inserted by truncation; bytes = elided range
};

struct TextMetrics {
    float width = 0.f;  // widest line
    float height = 0.f;
    float ascent = 0.f;
    float descent = 0.f;
    float line_height = 0.f;
    u32 lines = 0;
};

struct LineMetrics {
    float ascent = 0.f;       // px above the baseline
    float descent = 0.f;      // px below the baseline (positive)
    float line_height = 0.f;  // line box height
    float baseline = 0.f;     // baseline offset from the line box top
    float x_height = 0.f;
    float cap_height = 0.f;
    float underline_position = 0.f;   // px below the baseline (positive = down)
    float underline_thickness = 0.f;
    float strikeout_position = 0.f;   // px above the baseline
};

class Layout {
public:
    std::vector<LayoutLine> lines;
    std::vector<LayoutCluster> clusters;  // grouped by line, visual order within a line
    std::vector<PositionedGlyph> glyphs;
    float width = 0.f;   // widest line content
    float height = 0.f;  // sum of line heights
    bool truncated = false;

    // Byte offset of the caret position nearest to (x, y) (layout coordinates).
    size_t hit_test(float x, float y) const;
    // Caret rectangle (1 px wide, line height tall) for a byte offset.
    RectF caret_rect(size_t byte_index) const;
    // Highlight rectangles for the byte range [begin, end) (merged per line).
    std::vector<RectF> selection_rects(size_t begin, size_t end) const;
    // Index of the line containing a byte offset.
    size_t line_for_byte(size_t byte_index) const;

private:
    friend class TextEngine;
    struct GlyphRef {
        FontId font;
        GlyphId glyph;
        u32 size64;
        u8 phase;
        u8 flags;
        float x;         // integral pen position (phase applied separately)
        float baseline;  // integral baseline
        u32 byte_index;
    };
    std::vector<GlyphRef> refs_;
    u64 atlas_epoch_ = ~0ull;
    u64 page_mask_ = 0;
    u32 text_size_ = 0;
};

// A rasterized glyph in the atlas.
struct AtlasGlyph {
    bool empty = true;  // nothing to draw (space, or larger than an atlas page)
    u32 page = 0;
    IRect uv;
    int left = 0;  // bitmap offset from the pen position
    int top = 0;   // bitmap offset from the baseline (negative = above)
};

enum GlyphFlags : u8 {
    kGlyphHinted = 1,  // light vertical grid fitting
    kGlyphBold = 2,    // synthetic bold
    kGlyphItalic = 4,  // synthetic oblique
};

class TextEngine {
public:
    struct Config {
        Atlas::Config atlas{};
        size_t layout_cache_size = 2048;
        size_t measure_cache_size = 4096;
        int subpixel_phases = 4;           // horizontal glyph positions per pixel (1..4)
        bool hinting = true;               // snap x-height/cap-height to the pixel grid
        float hinting_max_size = 30.f;     // px; larger text is rendered unhinted
        float gamma = 1.25f;               // coverage curve (perceived weight)
        float contrast = 0.1f;
        bool load_embedded_fonts = true;   // Inter + JetBrains Mono, default family Inter
        bool system_fallback = true;
        std::string system_index_cache;    // optional cache file for the system font index
    };

    TextEngine();
    explicit TextEngine(Config cfg);
    ~TextEngine();
    TextEngine(const TextEngine&) = delete;
    TextEngine& operator=(const TextEngine&) = delete;

    // --- fonts ---
    FontId load(ByteSpan data, u32 face_index = 0, Error* err = nullptr);         // copies the bytes
    FontId load_static(ByteSpan data, u32 face_index = 0, Error* err = nullptr);  // bytes must outlive the engine
    FontId load_file(std::string_view path, u32 face_index = 0, Error* err = nullptr);  // memory-mapped
    // Loads the fonts compiled into the binary; returns how many loaded.
    size_t load_embedded_fonts();
    const Face* face(FontId id) const;
    // Best loaded face of a family (or from the system index when not loaded).
    FontId find_face(std::string_view family, u16 weight = 400, bool italic = false);
    void set_default_family(std::string family);
    const std::string& default_family() const { return default_family_; }
    // Fonts tried (in order) before the system fallback.
    void set_fallbacks(std::vector<FontId> fonts);
    void set_system_fallback(bool on);
    // Installs a prebuilt index (e.g. built on a worker thread at startup).
    void set_system_index(std::unique_ptr<SystemFontIndex> index);
    SystemFontIndex& system_fonts();
    // Face used for `cp` with this style (after fallback); kNoFont if none covers it.
    FontId font_for_codepoint(char32_t cp, const TextStyle& style);

    // --- text ---
    TextMetrics measure(std::string_view text, const TextStyle& style);
    LineMetrics line_metrics(const TextStyle& style);
    // Cached (LRU on text + style + options). The returned layout stays valid
    // after later calls; its glyph UVs are refreshed on the next call for the
    // same text after an atlas page reset, so call layout() every frame rather
    // than keeping glyph positions across frames.
    std::shared_ptr<const Layout> layout(std::string_view text, const TextStyle& style,
                                         const LayoutOptions& opts = {});

    // --- glyphs and atlas ---
    // Marks the start of a frame (drives atlas page LRU).
    void begin_frame();
    Atlas& atlas() { return atlas_; }
    const Atlas& atlas() const { return atlas_; }
    // Rasterizes (or finds) one glyph. `subpixel_x` in [0,1) selects the phase.
    AtlasGlyph glyph(FontId font, GlyphId glyph, float size_px, float subpixel_x = 0.f, u8 flags = 0);
    void clear_caches();
    const Config& config() const { return cfg_; }

private:
    struct FontEntry;
    struct Shaped;
    struct GlyphKey {
        FontId font;
        GlyphId glyph;
        u32 size64;
        u8 phase;
        u8 flags;
        bool operator==(const GlyphKey&) const = default;
    };
    struct GlyphKeyHash {
        size_t operator()(const GlyphKey& k) const noexcept {
            u64 h = (static_cast<u64>(k.font) << 40) ^ (static_cast<u64>(k.glyph) << 20) ^ k.size64 ^
                    (static_cast<u64>(k.phase) << 56) ^ (static_cast<u64>(k.flags) << 60);
            h ^= h >> 33;
            h *= 0xff51afd7ed558ccdull;
            h ^= h >> 33;
            return static_cast<size_t>(h);
        }
    };
    struct Resolved {
        FontId font = kNoFont;
        u8 synth = 0;  // kGlyphBold | kGlyphItalic
    };
    struct CacheEntry {
        u64 hash;
        std::string text;
        TextStyle style;
        LayoutOptions opts;
        std::shared_ptr<Layout> layout;
    };
    struct MeasureEntry {
        u64 hash;
        std::string text;
        TextStyle style;
        TextMetrics metrics;
    };

    FontId add_face(std::shared_ptr<const FontData> data, u32 index, std::string key, Error* err);
    FontId load_system_face(const SystemFace& sf);
    Resolved resolve_style(const TextStyle& style);
    Resolved font_for(char32_t cp, const Resolved& primary, const TextStyle& style);
    u8 synth_for(FontId id, const TextStyle& style) const;
    void shape(std::string_view text, const TextStyle& style, Shaped& out);
    std::shared_ptr<Layout> build_layout(std::string_view text, const TextStyle& style, const LayoutOptions& opts);
    void materialize(Layout& layout);
    const AtlasGlyph& glyph_entry(const GlyphKey& key);
    Bitmap rasterize_glyph(const GlyphKey& key);

    Config cfg_;
    std::vector<std::unique_ptr<FontEntry>> fonts_;
    std::unordered_map<std::string, FontId> by_key_;
    std::string default_family_;
    std::vector<FontId> fallbacks_;
    bool system_fallback_ = true;
    std::unique_ptr<SystemFontIndex> system_;
    std::unordered_map<u64, Resolved> fallback_cache_;
    std::unordered_map<std::string, Resolved> style_cache_;

    Atlas atlas_;
    std::unordered_map<GlyphKey, AtlasGlyph, GlyphKeyHash> glyphs_;
    CoverageCurve curve_{};

    std::list<CacheEntry> lru_;
    std::unordered_map<u64, std::list<CacheEntry>::iterator> lru_map_;
    std::list<MeasureEntry> mlru_;
    std::unordered_map<u64, std::list<MeasureEntry>::iterator> mlru_map_;
};

}  // namespace mn::font
