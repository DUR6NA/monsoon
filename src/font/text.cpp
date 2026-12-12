#include "font/text.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "base/encoding.hpp"
#include "base/log.hpp"
#include "base/strings.hpp"
#include "font/embedded.hpp"
#include "font/style_match.hpp"
#include "font/unicode.hpp"

namespace mn::font {

namespace {

constexpr float kMinSize = 1.f;
constexpr float kMaxSize = 2048.f;
constexpr float kItalicShear = 0.2f;
constexpr int kMaxFallbackLoads = 8;

class Hasher {
public:
    void bytes(const void* p, size_t n) {
        const u8* b = static_cast<const u8*>(p);
        for (size_t i = 0; i < n; ++i) {
            h_ ^= b[i];
            h_ *= 0x100000001b3ull;
        }
    }
    void u32v(u32 v) { bytes(&v, sizeof v); }
    void f32(float v) { bytes(&v, sizeof v); }
    void str(std::string_view s) {
        u32v(static_cast<u32>(s.size()));
        bytes(s.data(), s.size());
    }
    u64 done() const {
        u64 h = h_;
        h ^= h >> 33;
        h *= 0xff51afd7ed558ccdull;
        h ^= h >> 33;
        return h;
    }

private:
    u64 h_ = 0xcbf29ce484222325ull;
};

void hash_style(Hasher& h, const TextStyle& s) {
    h.str(s.family);
    h.u32v(s.face);
    h.f32(s.size_px);
    h.f32(s.letter_spacing);
    h.u32v(s.weight);
    h.u32v(s.italic ? 1 : 0);
    h.f32(s.line_height);
}

u32 size_to_64(float px) {
    if (!(px >= kMinSize)) px = kMinSize;  // also catches NaN
    if (px > kMaxSize) px = kMaxSize;
    return static_cast<u32>(std::lround(px * 64.f));
}

KernScript kern_script(char32_t cp) {
    switch (uni::script_of(cp)) {
        case uni::Script::latin:
        case uni::Script::common:
            return KernScript::latin;
        case uni::Script::cyrillic:
            return KernScript::cyrillic;
        case uni::Script::greek:
            return KernScript::greek;
        default:
            return KernScript::other;
    }
}

bool hintable_script(char32_t cp) {
    uni::Script s = uni::script_of(cp);
    return s == uni::Script::latin || s == uni::Script::common || s == uni::Script::cyrillic ||
           s == uni::Script::greek;
}

// Width (in em) of space characters a font may lack. -1 = not a space; -2 =
// use the font's U+0020 advance; -3 = digit width; -4 = period width.
float synthetic_space_em(char32_t cp) {
    switch (cp) {
        case 0x00A0: case 0x1680: return -2.f;
        case 0x2000: case 0x2002: return 0.5f;
        case 0x2001: case 0x2003: case 0x3000: return 1.f;
        case 0x2004: return 1.f / 3.f;
        case 0x2005: return 0.25f;
        case 0x2006: return 1.f / 6.f;
        case 0x2007: return -3.f;
        case 0x2008: return -4.f;
        case 0x2009: case 0x202F: return 0.2f;
        case 0x200A: return 0.1f;
        case 0x205F: return 4.f / 18.f;
        default: return -1.f;
    }
}

enum ClusterKind : u8 { kNormal, kSpace, kBreak, kTab, kInvisible };

// Vertical grid fitting: piecewise-linear map of font-unit y to pixels that
// lands the baseline, x-height and cap height on pixel boundaries.
struct VerticalWarp {
    bool on = false;
    bool two_zones = false;
    float scale = 1.f;
    float s0 = 1.f, xh = 0.f, xh_px = 0.f, s1 = 1.f, cap = 0.f, cap_px = 0.f, s2 = 1.f;

    float map(float y) const {
        if (!on) return y * scale;
        if (y <= xh) return y * s0;
        if (!two_zones) return y * s0;
        if (y <= cap) return xh_px + (y - xh) * s1;
        return cap_px + (y - cap) * s2;
    }
};

VerticalWarp make_warp(const FaceMetrics& m, float scale, bool hint) {
    VerticalWarp w;
    w.scale = scale;
    if (!hint || m.x_height <= 0) return w;
    float xh_nat = m.x_height * scale;
    if (xh_nat < 2.5f) return w;
    w.xh = m.x_height;
    w.xh_px = std::round(xh_nat);
    w.s0 = w.xh_px / w.xh;
    if (std::fabs(w.s0 / scale - 1.f) > 0.2f) return w;
    w.on = true;
    if (m.cap_height > m.x_height * 1.05f) {
        w.cap = m.cap_height;
        float cap_nat = m.cap_height * scale;
        w.cap_px = std::round(cap_nat);
        if (w.cap_px > w.xh_px) {
            w.s1 = (w.cap_px - w.xh_px) / (w.cap - w.xh);
            float r = w.s1 / scale;
            if (r > 0.7f && r < 1.35f) {
                w.s2 = scale * (w.cap_px / cap_nat);
                w.two_zones = true;
            }
        }
    }
    return w;
}

}  // namespace

// --- internal types ---------------------------------------------------------------

struct TextEngine::FontEntry {
    std::unique_ptr<Face> face;
    std::string key;  // "path#index" for file fonts
    std::string family_lc;
};

struct TextEngine::Shaped {
    struct Cluster {
        u32 byte_begin = 0, byte_end = 0;
        u32 glyph_begin = 0, glyph_end = 0;
        float advance = 0.f;
        u8 level = 0;       // bidi embedding level
        u8 para_level = 0;  // paragraph base level
        u8 kind = kNormal;
        bool brk = false;   // line break opportunity after this cluster
        bool soft = false;  // emergency break point after this cluster
        char32_t base = 0;
    };
    struct Glyph {
        FontId font;
        GlyphId glyph;
        float x;  // offset from the cluster's start
        float y;  // offset above the baseline (marks), px
        u8 flags;
    };
    std::vector<Cluster> clusters;
    std::vector<Glyph> glyphs;
    Resolved primary;
    float size = 14.f;
    u32 size64 = 0;
    LineMetrics lm;
};

// --- construction -------------------------------------------------------------------

TextEngine::TextEngine() : TextEngine(Config{}) {}

TextEngine::TextEngine(Config cfg) : cfg_(std::move(cfg)), atlas_(cfg_.atlas) {
    cfg_.subpixel_phases = std::clamp(cfg_.subpixel_phases, 1, 4);
    cfg_.layout_cache_size = std::max<size_t>(cfg_.layout_cache_size, 1);
    cfg_.measure_cache_size = std::max<size_t>(cfg_.measure_cache_size, 1);
    system_fallback_ = cfg_.system_fallback;
    curve_ = make_coverage_curve(cfg_.gamma, cfg_.contrast);
    if (cfg_.load_embedded_fonts) load_embedded_fonts();
}

TextEngine::~TextEngine() = default;

// --- fonts ------------------------------------------------------------------------------

FontId TextEngine::add_face(std::shared_ptr<const FontData> data, u32 index, std::string key, Error* err) {
    if (!data) return kNoFont;
    if (!key.empty()) {
        auto it = by_key_.find(key);
        if (it != by_key_.end()) return it->second;
    }
    Error e;
    auto face = Face::load(std::move(data), index, &e);
    if (!face) {
        if (err) *err = e;
        return kNoFont;
    }
    auto fe = std::make_unique<FontEntry>();
    fe->family_lc = to_lower(face->info().family);
    fe->face = std::move(face);
    fe->key = key;
    fonts_.push_back(std::move(fe));
    FontId id = static_cast<FontId>(fonts_.size());
    if (!key.empty()) by_key_.emplace(std::move(key), id);
    if (default_family_.empty()) default_family_ = fonts_.back()->face->info().family;
    return id;
}

FontId TextEngine::load(ByteSpan data, u32 face_index, Error* err) {
    FontId id = add_face(FontData::copy(data), face_index, {}, err);
    if (id) clear_caches();
    return id;
}

FontId TextEngine::load_static(ByteSpan data, u32 face_index, Error* err) {
    FontId id = add_face(FontData::borrow(data), face_index, {}, err);
    if (id) clear_caches();
    return id;
}

FontId TextEngine::load_file(std::string_view path, u32 face_index, Error* err) {
    std::string key = std::string(path) + "#" + std::to_string(face_index);
    auto it = by_key_.find(key);
    if (it != by_key_.end()) return it->second;
    auto data = FontData::open_file(path, err);
    if (!data) return kNoFont;
    FontId id = add_face(std::move(data), face_index, key, err);
    if (id) clear_caches();
    return id;
}

size_t TextEngine::load_embedded_fonts() {
    size_t n = 0;
    for (const EmbeddedFont& ef : embedded_fonts()) {
        Error err;
        if (add_face(FontData::borrow(ef.data), 0, "embedded:" + std::string(ef.name), &err)) ++n;
        else MN_WARN("font", "embedded font {} failed to load: {}", ef.name, err.message());
    }
    for (const auto& fe : fonts_) {
        if (fe->family_lc == "inter") {
            default_family_ = fe->face->info().family;
            break;
        }
    }
    clear_caches();
    return n;
}

const Face* TextEngine::face(FontId id) const {
    if (id == kNoFont || id > fonts_.size()) return nullptr;
    return fonts_[id - 1]->face.get();
}

FontId TextEngine::load_system_face(const SystemFace& sf) {
    std::string key = sf.path + "#" + std::to_string(sf.index);
    auto it = by_key_.find(key);
    if (it != by_key_.end()) return it->second;
    Error err;
    auto data = FontData::open_file(sf.path, &err);
    if (!data) {
        MN_WARN("font", "cannot open system font {}: {}", sf.path, err.message());
        by_key_.emplace(key, kNoFont);
        return kNoFont;
    }
    FontId id = add_face(std::move(data), sf.index, key, &err);
    if (!id) {
        MN_WARN("font", "cannot load system font {}: {}", sf.path, err.message());
        by_key_.emplace(key, kNoFont);
    }
    return id;
}

FontId TextEngine::find_face(std::string_view family, u16 weight, bool italic) {
    std::string lc = to_lower(family);
    FontId best = kNoFont;
    int best_d = 0;
    for (size_t i = 0; i < fonts_.size(); ++i) {
        const FontEntry& fe = *fonts_[i];
        if (fe.family_lc != lc) continue;
        int d = style_distance(fe.face->info().weight, fe.face->info().italic, weight, italic);
        if (!best || d < best_d) {
            best = static_cast<FontId>(i + 1);
            best_d = d;
        }
    }
    bool from_file = best && !fonts_[best - 1]->key.empty() && !starts_with(fonts_[best - 1]->key, "embedded:");
    if (best && (best_d == 0 || !from_file)) return best;
    // Not loaded (or only an inexact face of a system family): ask the system index.
    if (const SystemFace* sf = system_fonts().find_family(family, weight, italic)) {
        int d = style_distance(sf->weight, sf->italic, weight, italic);
        if (!best || d < best_d) {
            if (FontId id = load_system_face(*sf)) return id;
        }
    }
    return best;
}

void TextEngine::set_default_family(std::string family) {
    default_family_ = std::move(family);
    clear_caches();
}

void TextEngine::set_fallbacks(std::vector<FontId> fonts) {
    fallbacks_.clear();
    for (FontId f : fonts)
        if (face(f)) fallbacks_.push_back(f);
    clear_caches();
}

void TextEngine::set_system_fallback(bool on) {
    system_fallback_ = on;
    clear_caches();
}

void TextEngine::set_system_index(std::unique_ptr<SystemFontIndex> index) {
    system_ = std::move(index);
    fallback_cache_.clear();
    style_cache_.clear();
}

SystemFontIndex& TextEngine::system_fonts() {
    if (!system_) system_ = std::make_unique<SystemFontIndex>(cfg_.system_index_cache);
    return *system_;
}

u8 TextEngine::synth_for(FontId id, const TextStyle& style) const {
    const Face* f = face(id);
    if (!f) return 0;
    u8 s = 0;
    if (style.weight >= 600 && f->info().weight <= 500) s |= kGlyphBold;
    if (style.italic && !f->info().italic) s |= kGlyphItalic;
    return s;
}

TextEngine::Resolved TextEngine::resolve_style(const TextStyle& style) {
    if (style.face != kNoFont && face(style.face)) return {style.face, synth_for(style.face, style)};
    const std::string& fam = style.family.empty() ? default_family_ : style.family;
    std::string key = to_lower(fam);
    key += '\x1f';
    key += std::to_string(style.weight);
    key += style.italic ? 'i' : 'r';
    auto it = style_cache_.find(key);
    if (it != style_cache_.end()) return it->second;
    FontId id = fam.empty() ? kNoFont : find_face(fam, style.weight, style.italic);
    if (!id && !default_family_.empty() && fam != default_family_)
        id = find_face(default_family_, style.weight, style.italic);
    if (!id && !fonts_.empty()) id = 1;
    Resolved r{id, synth_for(id, style)};
    style_cache_.emplace(std::move(key), r);
    return r;
}

TextEngine::Resolved TextEngine::font_for(char32_t cp, const Resolved& primary, const TextStyle& style) {
    const Face* pf = face(primary.font);
    if (pf && pf->glyph_index(cp)) return primary;
    u64 key = (static_cast<u64>(primary.font) << 32) ^ static_cast<u64>(cp) ^
              (static_cast<u64>(style.weight >= 600) << 62) ^ (static_cast<u64>(style.italic) << 63);
    auto it = fallback_cache_.find(key);
    if (it != fallback_cache_.end()) return it->second;
    Resolved r;
    for (FontId fb : fallbacks_) {
        const Face* f = face(fb);
        if (f && f->glyph_index(cp)) {
            r = {fb, synth_for(fb, style)};
            break;
        }
    }
    if (!r.font && system_fallback_ && cp >= 0x20) {
        auto candidates = system_fonts().fallback_candidates(cp, style.weight, style.italic);
        int loads = 0;
        for (const SystemFace* sf : candidates) {
            std::string k = sf->path + "#" + std::to_string(sf->index);
            bool loaded = by_key_.count(k) != 0;
            if (!loaded && ++loads > kMaxFallbackLoads) break;
            FontId id = load_system_face(*sf);
            const Face* f = face(id);
            if (f && f->glyph_index(cp)) {
                r = {id, synth_for(id, style)};
                break;
            }
        }
    }
    fallback_cache_.emplace(key, r);
    return r;
}

FontId TextEngine::font_for_codepoint(char32_t cp, const TextStyle& style) {
    Resolved prim = resolve_style(style);
    const Face* pf = face(prim.font);
    if (pf && pf->glyph_index(cp)) return prim.font;
    return font_for(cp, prim, style).font;
}

// --- shaping ---------------------------------------------------------------------------

namespace {

LineMetrics compute_line_metrics(const Face* f, float size, float line_height) {
    LineMetrics lm;
    float asc = size * 0.8f, desc = size * 0.2f, gap = 0.f;
    if (f) {
        const FaceMetrics& m = f->metrics();
        float scale = size / static_cast<float>(m.units_per_em);
        asc = m.ascender * scale;
        desc = -m.descender * scale;
        gap = m.line_gap * scale;
        lm.x_height = m.x_height * scale;
        lm.cap_height = m.cap_height * scale;
        lm.underline_position = -m.underline_position * scale;
        lm.underline_thickness = m.underline_thickness * scale;
        lm.strikeout_position = m.strikeout_position * scale;
    }
    float ra = std::round(asc), rd = std::round(desc), rg = std::round(std::max(0.f, gap));
    lm.ascent = asc;
    lm.descent = desc;
    float lh = line_height > 0.f ? std::round(line_height) : ra + rd + rg;
    lm.line_height = std::max(1.f, lh);
    lm.baseline = std::round((lm.line_height - (ra + rd)) * 0.5f) + ra;
    return lm;
}

uni::Bidi strong_dir(uni::Bidi c) {
    using B = uni::Bidi;
    if (c == B::L) return B::L;
    if (c == B::R || c == B::AL || c == B::EN || c == B::AN) return B::R;
    return B::ON;
}

// Simplified Unicode Bidirectional Algorithm (no explicit embeddings/isolates)
// over one paragraph's clusters. Writes levels; returns the paragraph level.
u8 resolve_bidi(std::vector<uni::Bidi>& cls, std::vector<u8>& levels) {
    using B = uni::Bidi;
    const size_t n = cls.size();
    levels.assign(n, 0);
    u8 base = 0;
    for (B c : cls) {
        if (c == B::L) break;
        if (c == B::R || c == B::AL) {
            base = 1;
            break;
        }
    }
    const B sos = base ? B::R : B::L;
    bool any_rtl = false;
    for (B c : cls)
        if (c == B::R || c == B::AL || c == B::AN) any_rtl = true;
    if (!any_rtl && base == 0) return 0;  // fast path: pure LTR

    for (size_t i = 0; i < n; ++i)  // W1 (+ BN treated like NSM)
        if (cls[i] == B::NSM || cls[i] == B::BN) cls[i] = i ? cls[i - 1] : sos;
    B last = sos;  // W2
    for (size_t i = 0; i < n; ++i) {
        if (cls[i] == B::L || cls[i] == B::R || cls[i] == B::AL) last = cls[i];
        else if (cls[i] == B::EN && last == B::AL) cls[i] = B::AN;
    }
    for (B& c : cls)  // W3
        if (c == B::AL) c = B::R;
    for (size_t i = 1; i + 1 < n; ++i) {  // W4
        if (cls[i] == B::ES && cls[i - 1] == B::EN && cls[i + 1] == B::EN) cls[i] = B::EN;
        else if (cls[i] == B::CS && cls[i - 1] == B::EN && cls[i + 1] == B::EN) cls[i] = B::EN;
        else if (cls[i] == B::CS && cls[i - 1] == B::AN && cls[i + 1] == B::AN) cls[i] = B::AN;
    }
    for (size_t i = 0; i < n;) {  // W5
        if (cls[i] != B::ET) {
            ++i;
            continue;
        }
        size_t j = i;
        while (j < n && cls[j] == B::ET) ++j;
        if ((i > 0 && cls[i - 1] == B::EN) || (j < n && cls[j] == B::EN))
            for (size_t k = i; k < j; ++k) cls[k] = B::EN;
        i = j;
    }
    for (B& c : cls)  // W6
        if (c == B::ES || c == B::ET || c == B::CS) c = B::ON;
    last = sos;  // W7
    for (size_t i = 0; i < n; ++i) {
        if (cls[i] == B::L || cls[i] == B::R) last = cls[i];
        else if (cls[i] == B::EN && last == B::L) cls[i] = B::L;
    }
    auto neutral = [](B c) { return c == B::ON || c == B::WS || c == B::S || c == B::B; };
    for (size_t i = 0; i < n;) {  // N1, N2
        if (!neutral(cls[i])) {
            ++i;
            continue;
        }
        size_t j = i;
        while (j < n && neutral(cls[j])) ++j;
        B before = i > 0 ? strong_dir(cls[i - 1]) : sos;
        B after = j < n ? strong_dir(cls[j]) : sos;
        B r = before == after ? before : sos;
        for (size_t k = i; k < j; ++k) cls[k] = r;
        i = j;
    }
    for (size_t i = 0; i < n; ++i) {  // I1, I2
        B c = cls[i];
        if (base == 0) levels[i] = c == B::R ? 1 : (c == B::AN || c == B::EN) ? 2 : 0;
        else levels[i] = (c == B::L || c == B::EN || c == B::AN) ? 2 : 1;
    }
    return base;
}

}  // namespace

void TextEngine::shape(std::string_view text, const TextStyle& style, Shaped& out) {
    out.clusters.clear();
    out.glyphs.clear();
    out.size64 = size_to_64(style.size_px);
    out.size = static_cast<float>(out.size64) / 64.f;
    const float size = out.size;
    out.primary = resolve_style(style);
    const Face* pf = face(out.primary.font);
    out.lm = compute_line_metrics(pf, size, style.line_height);
    const bool hinting = cfg_.hinting && size <= cfg_.hinting_max_size;

    // 1. Decode and group into clusters.
    struct Cp {
        char32_t cp;
        u32 byte;
    };
    std::vector<Cp> cps;
    cps.reserve(text.size());
    for (size_t i = 0; i < text.size();) {
        size_t b = i;
        char32_t c = utf8_next(text, i);
        if (i == b) ++i;  // defensive: never stall
        cps.push_back({c, static_cast<u32>(b)});
    }
    std::vector<u32> cluster_cp;  // first code point index of each cluster (+ sentinel)
    auto byte_after = [&](size_t k) { return k + 1 < cps.size() ? cps[k + 1].byte : static_cast<u32>(text.size()); };
    for (size_t k = 0; k < cps.size(); ++k) {
        char32_t c = cps[k].cp;
        bool extend = false;
        if (!out.clusters.empty()) {
            const Shaped::Cluster& last = out.clusters.back();
            char32_t prev = cps[k - 1].cp;
            if (last.kind == kBreak) extend = prev == '\r' && c == '\n';
            else if (uni::is_mark(c) || uni::is_cluster_extender(c)) extend = last.kind != kTab;
            else if (prev == 0x200D && last.kind == kNormal) extend = true;
        }
        if (extend) {
            out.clusters.back().byte_end = byte_after(k);
            continue;
        }
        Shaped::Cluster cl;
        cl.byte_begin = cps[k].byte;
        cl.byte_end = byte_after(k);
        cl.base = c;
        if (uni::is_hard_break(c)) cl.kind = kBreak;
        else if (c == '\t') cl.kind = kTab;
        else if (c == 0x200B || uni::is_default_ignorable(c)) cl.kind = kInvisible;
        else if (uni::is_break_space(c)) cl.kind = kSpace;
        else cl.kind = kNormal;
        out.clusters.push_back(cl);
        cluster_cp.push_back(static_cast<u32>(k));
    }
    cluster_cp.push_back(static_cast<u32>(cps.size()));
    const size_t n = out.clusters.size();

    // 2. Bidi levels per paragraph.
    {
        std::vector<uni::Bidi> cls;
        std::vector<u8> levels;
        size_t p = 0;
        while (p < n) {
            size_t e = p;
            while (e < n && out.clusters[e].kind != kBreak) ++e;
            cls.clear();
            for (size_t k = p; k < e; ++k) cls.push_back(uni::bidi_class(out.clusters[k].base));
            u8 base = resolve_bidi(cls, levels);
            for (size_t k = p; k < e; ++k) {
                out.clusters[k].level = levels[k - p];
                out.clusters[k].para_level = base;
            }
            if (e < n) {
                out.clusters[e].level = base;
                out.clusters[e].para_level = base;
            }
            p = e + 1;
        }
    }

    // 3. Glyphs and advances.
    auto scale_of = [&](const Face* f) { return f ? size / static_cast<float>(f->metrics().units_per_em) : 0.f; };
    const float bold_px = size / 24.f;
    float space_adv = 0.f;
    if (pf) space_adv = pf->advance_width(pf->glyph_index(' ')) * scale_of(pf);
    if (space_adv <= 0.f) space_adv = size * 0.25f;

    for (size_t ci = 0; ci < n; ++ci) {
        Shaped::Cluster& cl = out.clusters[ci];
        cl.glyph_begin = static_cast<u32>(out.glyphs.size());
        float pen = 0.f, base_adv = 0.f, base_x = 0.f;
        Resolved base_font = out.primary;
        GlyphId base_glyph = 0;
        bool have_mark = false;
        GlyphId mark_glyph = 0;
        FontId mark_font = kNoFont;
        float mark_x = 0.f, mark_y = 0.f;
        const KernScript script = kern_script(cl.base);
        if (cl.kind == kTab) {
            pen = space_adv * 4.f;
        } else if (cl.kind == kNormal || cl.kind == kSpace) {
            for (u32 k = cluster_cp[ci]; k < cluster_cp[ci + 1]; ++k) {
                char32_t ch = cps[k].cp;
                const bool first = k == cluster_cp[ci];
                if (!first && (uni::is_cluster_extender(ch) || uni::is_default_ignorable(ch))) continue;
                if (cl.level & 1) ch = uni::bidi_mirror(ch);
                Resolved r;
                if (first) {
                    r = font_for(ch, out.primary, style);
                } else {
                    const Face* bf = face(base_font.font);
                    r = (bf && bf->glyph_index(ch)) ? base_font : font_for(ch, out.primary, style);
                }
                const Face* f = face(r.font);
                GlyphId g = f ? f->glyph_index(ch) : 0;
                float adv = 0.f;
                bool draw = true;
                if (!f || g == 0) {
                    // Nothing covers it: synthesize spaces, else the primary font's .notdef box.
                    float em = synthetic_space_em(ch);
                    if (em != -1.f || cl.kind == kSpace) {
                        if (em == -3.f && pf) adv = pf->advance_width(pf->glyph_index('0')) * scale_of(pf);
                        else if (em == -4.f && pf) adv = pf->advance_width(pf->glyph_index('.')) * scale_of(pf);
                        else if (em > 0.f) adv = em * size;
                        else adv = space_adv;
                        draw = false;
                    } else {
                        r = out.primary;
                        f = pf;
                        g = 0;
                        adv = f ? f->advance_width(0) * scale_of(f) : size * 0.5f;
                    }
                } else {
                    adv = f->advance_width(g) * scale_of(f);
                }
                if (draw && (r.synth & kGlyphBold)) adv += bold_px;
                u8 flags = r.synth;
                if (hinting && hintable_script(ch)) flags |= kGlyphHinted;
                float x = pen, y = 0.f;
                if (first) {
                    base_x = pen;
                    pen += adv;
                    base_adv = adv;
                    base_font = r;
                    base_glyph = draw ? g : 0;
                } else if (uni::is_mark(ch) && draw && f) {
                    const float ms = scale_of(f);
                    const Face* bf = face(base_font.font);
                    float dx = 0.f, dy = 0.f;
                    if (have_mark && mark_font == r.font && f->mark_to_mark(mark_glyph, g, script, dx, dy)) {
                        x = mark_x + dx * ms;  // stacked on the previous mark
                        y = mark_y + dy * ms;
                    } else if (base_glyph && r.font == base_font.font && f->mark_to_base(base_glyph, g, script, dx, dy)) {
                        x = base_x + dx * ms;  // GPOS anchor attachment
                        y = dy * ms;
                    } else if (adv > 0.f && !uni::is_generic_combining(ch)) {
                        pen += adv;  // spacing mark (Indic vowel signs etc.)
                    } else {
                        // No anchors: center the mark's ink over the base's ink and lift
                        // marks above tall bases (capitals, ascenders).
                        PathBounds bb, mb;
                        if (bf && base_glyph && bf->glyph_bounds(base_glyph, bb) && f->glyph_bounds(g, mb)) {
                            const float bs = scale_of(bf);
                            x = base_x + (bb.x0 + bb.x1) * 0.5f * bs - (mb.x0 + mb.x1) * 0.5f * ms;
                            const float xh = bf->metrics().x_height * bs, top = bb.y1 * bs;
                            if (mb.y0 * ms > xh * 0.5f && xh > 0.f && top > xh + 0.5f) y = top - xh;
                        } else {
                            x = base_x + base_adv * 0.5f - adv * 0.5f;
                        }
                        if (have_mark && mb.y0 > 0.f) y = std::max(y, mark_y + (mb.y1 - mb.y0) * ms * 0.9f);
                    }
                    have_mark = true;
                    mark_glyph = g;
                    mark_font = r.font;
                    mark_x = x;
                    mark_y = y;
                } else {
                    pen += adv;  // ZWJ-joined component (or an undrawable mark)
                }
                if (draw && f) out.glyphs.push_back({r.font, g, x, y, flags});
            }
        }
        cl.advance = pen;
        cl.glyph_end = static_cast<u32>(out.glyphs.size());
    }

    // 4. Kerning between adjacent clusters of the same font and direction.
    for (size_t ci = 1; ci < n; ++ci) {
        Shaped::Cluster& a = out.clusters[ci - 1];
        const Shaped::Cluster& b = out.clusters[ci];
        if (a.kind != kNormal || b.kind != kNormal || a.glyph_begin == a.glyph_end || b.glyph_begin == b.glyph_end)
            continue;
        if (a.level != b.level) continue;
        const Shaped::Glyph& ga = out.glyphs[a.glyph_begin];
        const Shaped::Glyph& gb = out.glyphs[b.glyph_begin];
        if (ga.font != gb.font) continue;
        const Face* f = face(ga.font);
        if (!f || !f->has_kerning()) continue;
        i32 k = f->kerning(ga.glyph, gb.glyph, kern_script(a.base));
        if (k != 0) a.advance += static_cast<float>(k) * scale_of(f);
    }
    if (style.letter_spacing != 0.f && std::isfinite(style.letter_spacing)) {
        for (Shaped::Cluster& cl : out.clusters)
            if (cl.kind == kNormal || cl.kind == kSpace || cl.kind == kTab) cl.advance += style.letter_spacing;
    }

    // 5. Line break opportunities.
    for (size_t ci = 0; ci + 1 < n; ++ci) {
        Shaped::Cluster& a = out.clusters[ci];
        const Shaped::Cluster& b = out.clusters[ci + 1];
        const bool a_space = a.kind == kSpace || a.kind == kTab;
        const bool b_space = b.kind == kSpace || b.kind == kTab;
        if (b_space || b.kind == kBreak) {
            a.brk = false;
        } else if (a_space || a.base == 0x200B) {
            a.brk = true;
        } else if ((uni::is_ideographic(a.base) || uni::is_ideographic(b.base)) && !uni::no_break_before(b.base) &&
                   !uni::no_break_after(a.base)) {
            a.brk = true;
        } else if (uni::is_hyphen(a.base) && ci > 0 && uni::is_letter_like(out.clusters[ci - 1].base) &&
                   uni::is_letter_like(b.base)) {
            a.brk = true;
        }
        a.soft = !b_space && (uni::is_soft_break_after(a.base) || b.base == '(' || b.base == '[');
    }
}

// --- layout -----------------------------------------------------------------------------

std::shared_ptr<Layout> TextEngine::build_layout(std::string_view text, const TextStyle& style, const LayoutOptions& opts) {
    auto layout = std::make_shared<Layout>();
    Layout& L = *layout;
    L.text_size_ = static_cast<u32>(text.size());
    Shaped sh;
    shape(text, style, sh);
    const auto& C = sh.clusters;
    const u32 n = static_cast<u32>(C.size());
    const float maxw = (opts.max_width > 0.f && std::isfinite(opts.max_width)) ? opts.max_width : 0.f;
    const bool wrapping = opts.wrap != Wrap::none && maxw > 0.f;
    const float eps = 0.01f;

    // 1. Break into lines: [b, e) cluster ranges; newline clusters excluded.
    struct Span {
        u32 b, e;
        bool hard;
    };
    std::vector<Span> spans;
    for (u32 i = 0;;) {
        Span sp{i, i, false};
        float width = 0.f;
        i64 last_break = -1, last_soft = -1;
        u32 j = i;
        bool ended = false;
        for (; j < n; ++j) {
            const Shaped::Cluster& c = C[j];
            if (c.kind == kBreak) {
                sp.e = j;
                sp.hard = true;
                i = j + 1;
                ended = true;
                break;
            }
            const bool space = c.kind == kSpace || c.kind == kTab || c.kind == kInvisible;
            if (wrapping && !space && j > sp.b && width + c.advance > maxw + eps) {
                u32 brk = j;
                if (opts.wrap == Wrap::word) {
                    if (last_break >= static_cast<i64>(sp.b)) brk = static_cast<u32>(last_break + 1);
                    else if (last_soft >= static_cast<i64>(sp.b)) brk = static_cast<u32>(last_soft + 1);
                }
                sp.e = brk;
                i = brk;
                ended = true;
                break;
            }
            width += c.advance;
            if (opts.wrap == Wrap::character || c.brk) last_break = j;
            if (c.soft) last_soft = j;
        }
        if (!ended) {
            sp.e = n;
            spans.push_back(sp);
            break;
        }
        spans.push_back(sp);
        if (i >= n) {
            if (sp.hard) spans.push_back({n, n, false});  // text ends with a newline
            break;
        }
    }
    if (spans.empty()) spans.push_back({0, 0, false});
    const bool cut = opts.max_lines > 0 && spans.size() > opts.max_lines;
    if (cut) spans.resize(opts.max_lines);
    L.truncated = cut;

    // 2. Ellipsis glyphs (shaped on demand).
    std::vector<Shaped::Glyph> ell;
    float ell_w = 0.f;
    bool ell_ready = false;
    auto prepare_ellipsis = [&]() {
        if (ell_ready) return;
        ell_ready = true;
        Resolved r = font_for(0x2026, sh.primary, style);
        const Face* f = face(r.font);
        GlyphId g = f ? f->glyph_index(0x2026) : 0;
        u8 flags = static_cast<u8>(r.synth | ((cfg_.hinting && sh.size <= cfg_.hinting_max_size) ? kGlyphHinted : 0));
        if (f && g) {
            ell.push_back({r.font, g, 0.f, 0.f, flags});
            ell_w = f->advance_width(g) * sh.size / f->metrics().units_per_em;
        } else if (const Face* pf = face(sh.primary.font)) {
            GlyphId dot = pf->glyph_index('.');
            float adv = pf->advance_width(dot) * sh.size / pf->metrics().units_per_em;
            for (int k = 0; k < 3; ++k) ell.push_back({sh.primary.font, dot, adv * static_cast<float>(k), 0.f, flags});
            ell_w = adv * 3.f;
        }
        if (r.synth & kGlyphBold) ell_w += sh.size / 24.f;
    };

    auto is_space = [&](u32 k) { return C[k].kind == kSpace || C[k].kind == kTab || C[k].kind == kInvisible; };
    auto content_width = [&](u32 b, u32 e) {
        float w = 0.f, content = 0.f;
        for (u32 k = b; k < e; ++k) {
            w += C[k].advance;
            if (!is_space(k)) content = w;
        }
        return content;
    };
    auto paragraph_end = [&](u32 from) {
        while (from < n && C[from].kind != kBreak) ++from;
        return from;
    };

    // 3. Per line: logical items (-1 = ellipsis), bidi reordering, positions.
    struct LineTmp {
        std::vector<i32> visual;
        float width = 0.f, content = 0.f, trailing = 0.f;
        u8 base = 0;
        u32 elided_b = 0, elided_e = 0;
        u32 byte_b = 0, byte_e = 0, content_end = 0;
        bool truncated = false;
        bool hard = false;
    };
    std::vector<LineTmp> tmp(spans.size());
    float widest = 0.f;
    for (size_t li = 0; li < spans.size(); ++li) {
        const Span& sp = spans[li];
        LineTmp& lt = tmp[li];
        lt.hard = sp.hard;
        lt.base = sp.b < n ? C[sp.b].para_level : (n ? C[n - 1].para_level : 0);
        lt.byte_b = sp.b < n ? C[sp.b].byte_begin : static_cast<u32>(text.size());
        lt.byte_e = sp.e > sp.b ? C[sp.e - 1].byte_end : lt.byte_b;
        std::vector<i32> items;
        const bool last = li + 1 == spans.size();
        const bool overflow = maxw > 0.f && content_width(sp.b, sp.e) > maxw + eps;
        if (opts.ellipsis != Ellipsis::none && ((last && cut) || overflow)) {
            prepare_ellipsis();
            const float avail = maxw > 0.f ? std::max(0.f, maxw - ell_w) : 1e30f;
            lt.truncated = true;
            if (opts.ellipsis == Ellipsis::end || maxw <= 0.f) {
                u32 k = sp.b;
                float w = 0.f;
                while (k < sp.e && w + C[k].advance <= avail + eps) w += C[k++].advance;
                u32 vis_end = k;
                while (vis_end > sp.b && is_space(vis_end - 1)) --vis_end;
                for (u32 m = sp.b; m < vis_end; ++m) items.push_back(static_cast<i32>(m));
                items.push_back(-1);
                lt.elided_b = vis_end < n ? C[vis_end].byte_begin : static_cast<u32>(text.size());
                lt.elided_e = cut && last ? static_cast<u32>(text.size()) : lt.byte_e;
                lt.byte_e = lt.elided_e;
            } else {
                // Middle: keep the start of the line and the end of its paragraph.
                const u32 tail_end = cut && last ? paragraph_end(sp.e) : sp.e;
                u32 h = sp.b, t = tail_end;
                float hw = 0.f, tw = 0.f;
                while (h < t && hw + C[h].advance <= avail * 0.5f + eps) hw += C[h++].advance;
                while (t > h && tw + C[t - 1].advance <= avail - hw + eps) tw += C[--t].advance;
                while (h < t && hw + tw + C[h].advance <= avail + eps) hw += C[h++].advance;
                if (h >= t && !(cut && last)) {
                    lt.truncated = false;  // everything fits after all
                    for (u32 m = sp.b; m < sp.e; ++m) items.push_back(static_cast<i32>(m));
                } else {
                    u32 he = h, ts = t;
                    while (he > sp.b && is_space(he - 1)) --he;
                    while (ts < tail_end && is_space(ts)) ++ts;
                    for (u32 m = sp.b; m < he; ++m) items.push_back(static_cast<i32>(m));
                    items.push_back(-1);
                    for (u32 m = ts; m < tail_end; ++m) items.push_back(static_cast<i32>(m));
                    lt.elided_b = he < n ? C[he].byte_begin : static_cast<u32>(text.size());
                    lt.elided_e = ts < n ? C[ts].byte_begin : static_cast<u32>(text.size());
                    if (ts >= tail_end) lt.elided_e = tail_end > sp.b ? C[tail_end - 1].byte_end : lt.elided_b;
                    lt.byte_e = tail_end > sp.b ? C[tail_end - 1].byte_end : lt.byte_b;
                    if (cut && last && tail_end < n) lt.byte_e = std::max(lt.byte_e, lt.elided_e);
                }
            }
        } else {
            for (u32 m = sp.b; m < sp.e; ++m) items.push_back(static_cast<i32>(m));
        }
        if (lt.truncated) L.truncated = true;

        // Levels, L1 (trailing whitespace to the paragraph level), L2 (reverse runs).
        std::vector<u8> lev(items.size());
        for (size_t k = 0; k < items.size(); ++k) lev[k] = items[k] < 0 ? lt.base : C[static_cast<size_t>(items[k])].level;
        for (size_t k = items.size(); k-- > 0;) {
            if (items[k] < 0 || !is_space(static_cast<u32>(items[k]))) break;
            lev[k] = lt.base;
            lt.trailing += C[static_cast<size_t>(items[k])].advance;
        }
        u8 maxl = 0, min_odd = 255;
        for (u8 v : lev) {
            maxl = std::max(maxl, v);
            if (v & 1) min_odd = std::min(min_odd, v);
        }
        lt.visual = items;
        if (maxl > 0 && min_odd != 255) {
            for (int lvl = maxl; lvl >= min_odd; --lvl) {
                for (size_t k = 0; k < lt.visual.size();) {
                    if (lev[k] < lvl) {
                        ++k;
                        continue;
                    }
                    size_t e = k;
                    while (e < lt.visual.size() && lev[e] >= lvl) ++e;
                    std::reverse(lt.visual.begin() + static_cast<std::ptrdiff_t>(k), lt.visual.begin() + static_cast<std::ptrdiff_t>(e));
                    std::reverse(lev.begin() + static_cast<std::ptrdiff_t>(k), lev.begin() + static_cast<std::ptrdiff_t>(e));
                    k = e;
                }
            }
        }
        lt.content_end = lt.byte_b;
        for (size_t k = items.size(); k-- > 0;) {
            if (items[k] < 0) {
                lt.content_end = lt.elided_e;
                break;
            }
            if (!is_space(static_cast<u32>(items[k]))) {
                lt.content_end = C[static_cast<size_t>(items[k])].byte_end;
                break;
            }
        }
        for (i32 it : items) lt.width += it < 0 ? ell_w : C[static_cast<size_t>(it)].advance;
        lt.content = lt.width - lt.trailing;
        widest = std::max(widest, lt.content);
    }

    // 4. Emit lines, clusters and glyph references.
    const LineMetrics& lm = sh.lm;
    const float avail = maxw > 0.f ? maxw : widest;
    const int phases = cfg_.subpixel_phases;
    float top = 0.f;
    for (size_t li = 0; li < tmp.size(); ++li) {
        LineTmp& lt = tmp[li];
        LayoutLine line;
        line.top = top;
        line.height = lm.line_height;
        line.baseline = top + lm.baseline;
        line.width = lt.content;
        line.hard_break = lt.hard;
        line.truncated = lt.truncated;
        line.rtl = lt.base & 1;
        line.byte_begin = lt.byte_b;
        line.byte_end = std::max(lt.byte_e, lt.byte_b);
        line.content_end = std::clamp(lt.content_end, line.byte_begin, line.byte_end);
        Align a = opts.align;
        if (a == Align::start) a = line.rtl ? Align::right : Align::left;
        else if (a == Align::end) a = line.rtl ? Align::left : Align::right;
        float offset = 0.f;
        if (a == Align::right) offset = avail - lt.content;
        else if (a == Align::center) offset = (avail - lt.content) * 0.5f;
        offset = std::round(offset);
        line.x = offset;
        line.cluster_begin = static_cast<u32>(L.clusters.size());
        float x = offset - (line.rtl ? lt.trailing : 0.f);
        auto emit_glyph = [&](const Shaped::Glyph& g, float gx, u32 byte) {
            float fl = std::floor(gx);
            int phase = static_cast<int>(std::lround((gx - fl) * static_cast<float>(phases)));
            if (phase >= phases) {
                fl += 1.f;
                phase = 0;
            }
            L.refs_.push_back({g.font, g.glyph, sh.size64, static_cast<u8>(phase), g.flags, fl,
                               line.baseline - std::round(g.y), byte});
        };
        for (i32 it : lt.visual) {
            LayoutCluster lc;
            lc.x0 = x;
            if (it < 0) {
                lc.x1 = x + ell_w;
                lc.byte_begin = lt.elided_b;
                lc.byte_end = std::max(lt.elided_e, lt.elided_b);
                lc.ellipsis = true;
                lc.rtl = line.rtl;
                for (const Shaped::Glyph& g : ell) emit_glyph(g, x + g.x, lt.elided_b);
                x += ell_w;
            } else {
                const Shaped::Cluster& c = C[static_cast<size_t>(it)];
                lc.x1 = x + c.advance;
                lc.byte_begin = c.byte_begin;
                lc.byte_end = c.byte_end;
                lc.rtl = c.level & 1;
                for (u32 gi = c.glyph_begin; gi < c.glyph_end; ++gi) emit_glyph(sh.glyphs[gi], x + sh.glyphs[gi].x, c.byte_begin);
                x += c.advance;
            }
            L.clusters.push_back(lc);
        }
        line.cluster_count = static_cast<u32>(L.clusters.size()) - line.cluster_begin;
        L.lines.push_back(line);
        top += lm.line_height;
    }
    L.width = widest;
    L.height = top;
    materialize(L);
    return layout;
}

void TextEngine::materialize(Layout& L) {
    for (int attempt = 0; attempt < 3; ++attempt) {
        const u64 epoch = atlas_.epoch();
        L.glyphs.clear();
        L.glyphs.reserve(L.refs_.size());
        L.page_mask_ = 0;
        for (const Layout::GlyphRef& r : L.refs_) {
            const AtlasGlyph& g = glyph_entry({r.font, r.glyph, r.size64, r.phase, r.flags});
            if (g.empty) continue;
            PositionedGlyph pg;
            pg.page = g.page;
            pg.uv = g.uv;
            pg.dst = {r.x + static_cast<float>(g.left), r.baseline + static_cast<float>(g.top),
                      static_cast<float>(g.uv.w), static_cast<float>(g.uv.h)};
            pg.byte_index = r.byte_index;
            L.glyphs.push_back(pg);
            L.page_mask_ |= 1ull << std::min<u32>(g.page, 63);
        }
        if (atlas_.epoch() == epoch) break;  // nothing evicted while placing this layout
    }
    L.atlas_epoch_ = atlas_.epoch();
    for (u32 p = 0; p < 64; ++p)
        if (L.page_mask_ & (1ull << p)) atlas_.touch(p);
}

std::shared_ptr<const Layout> TextEngine::layout(std::string_view text, const TextStyle& style, const LayoutOptions& opts) {
    Hasher h;
    h.str(text);
    hash_style(h, style);
    h.f32(opts.max_width);
    h.u32v(static_cast<u32>(opts.wrap));
    h.u32v(opts.max_lines);
    h.u32v(static_cast<u32>(opts.ellipsis));
    h.u32v(static_cast<u32>(opts.align));
    const u64 key = h.done();
    auto it = lru_map_.find(key);
    if (it != lru_map_.end()) {
        CacheEntry& e = *it->second;
        if (e.text == text && e.style == style && e.opts == opts) {
            lru_.splice(lru_.begin(), lru_, it->second);
            Layout& L = *e.layout;
            if (L.atlas_epoch_ != atlas_.epoch()) {
                materialize(L);
            } else {
                for (u32 p = 0; p < 64; ++p)
                    if (L.page_mask_ & (1ull << p)) atlas_.touch(p);
            }
            return e.layout;
        }
        lru_.erase(it->second);  // hash collision: replace
        lru_map_.erase(it);
    }
    auto built = build_layout(text, style, opts);
    lru_.push_front({key, std::string(text), style, opts, built});
    lru_map_[key] = lru_.begin();
    while (lru_.size() > cfg_.layout_cache_size) {
        lru_map_.erase(lru_.back().hash);
        lru_.pop_back();
    }
    return built;
}

TextMetrics TextEngine::measure(std::string_view text, const TextStyle& style) {
    Hasher h;
    h.str(text);
    hash_style(h, style);
    const u64 key = h.done();
    auto it = mlru_map_.find(key);
    if (it != mlru_map_.end()) {
        if (it->second->text == text && it->second->style == style) {
            mlru_.splice(mlru_.begin(), mlru_, it->second);
            return it->second->metrics;
        }
        mlru_.erase(it->second);
        mlru_map_.erase(it);
    }
    Shaped sh;
    shape(text, style, sh);
    TextMetrics m;
    m.ascent = sh.lm.ascent;
    m.descent = sh.lm.descent;
    m.line_height = sh.lm.line_height;
    m.lines = 1;
    float w = 0.f, content = 0.f;
    for (const Shaped::Cluster& c : sh.clusters) {
        if (c.kind == kBreak) {
            m.width = std::max(m.width, content);
            w = content = 0.f;
            ++m.lines;
            continue;
        }
        w += c.advance;
        if (c.kind != kSpace && c.kind != kTab && c.kind != kInvisible) content = w;
    }
    m.width = std::max(m.width, content);
    m.height = m.line_height * static_cast<float>(m.lines);
    mlru_.push_front({key, std::string(text), style, m});
    mlru_map_[key] = mlru_.begin();
    while (mlru_.size() > cfg_.measure_cache_size) {
        mlru_map_.erase(mlru_.back().hash);
        mlru_.pop_back();
    }
    return m;
}

LineMetrics TextEngine::line_metrics(const TextStyle& style) {
    Resolved r = resolve_style(style);
    return compute_line_metrics(face(r.font), static_cast<float>(size_to_64(style.size_px)) / 64.f, style.line_height);
}

// --- glyph cache ------------------------------------------------------------------------

void TextEngine::begin_frame() { atlas_.begin_frame(); }

Bitmap TextEngine::rasterize_glyph(const GlyphKey& key) {
    const Face* f = face(key.font);
    if (!f) return {};
    Path p;
    if (!f->outline(key.glyph, p) || p.empty()) return {};
    const float size = static_cast<float>(key.size64) / 64.f;
    const float scale = size / static_cast<float>(f->metrics().units_per_em);
    const VerticalWarp warp = make_warp(f->metrics(), scale, (key.flags & kGlyphHinted) != 0);
    const float shear = (key.flags & kGlyphItalic) ? kItalicShear : 0.f;
    const float bold = (key.flags & kGlyphBold) ? size / 24.f : 0.f;
    const float phase = static_cast<float>(key.phase) / static_cast<float>(cfg_.subpixel_phases);
    p.map_points([&](Point q) {
        float y = warp.map(q.y);
        return Point{q.x * scale + shear * y + phase + bold * 0.5f, -y};
    });
    RasterOptions o;
    o.tolerance = 0.05f;
    o.curve = &curve_;
    o.embolden_x = bold;
    o.embolden_y = bold * 0.5f;
    return rasterize(p, Transform{}, o);
}

const AtlasGlyph& TextEngine::glyph_entry(const GlyphKey& key) {
    auto it = glyphs_.find(key);
    if (it != glyphs_.end()) return it->second;
    AtlasGlyph g;
    Bitmap bmp = rasterize_glyph(key);
    if (!bmp.empty()) {
        const u64 epoch = atlas_.epoch();
        auto alloc = atlas_.allocate(bmp.width, bmp.height);
        if (atlas_.epoch() != epoch) {
            const u32 evicted = atlas_.last_evicted_page();
            for (auto i = glyphs_.begin(); i != glyphs_.end();) {
                if (!i->second.empty && i->second.page == evicted) i = glyphs_.erase(i);
                else ++i;
            }
        }
        if (alloc) {
            atlas_.write(*alloc, bmp.pixels.data(), static_cast<size_t>(bmp.width));
            g.empty = false;
            g.page = alloc->page;
            g.uv = alloc->rect;
            g.left = bmp.left;
            g.top = bmp.top;
        }
    }
    return glyphs_.emplace(key, g).first->second;
}

AtlasGlyph TextEngine::glyph(FontId font, GlyphId glyph_id, float size_px, float subpixel_x, u8 flags) {
    const int phases = cfg_.subpixel_phases;
    float frac = subpixel_x - std::floor(subpixel_x);
    int phase = static_cast<int>(std::lround(frac * static_cast<float>(phases))) % phases;
    return glyph_entry({font, glyph_id, size_to_64(size_px), static_cast<u8>(phase), flags});
}

void TextEngine::clear_caches() {
    lru_.clear();
    lru_map_.clear();
    mlru_.clear();
    mlru_map_.clear();
    fallback_cache_.clear();
    style_cache_.clear();
}

// --- Layout queries ---------------------------------------------------------------------------

size_t Layout::line_for_byte(size_t byte) const {
    if (lines.empty()) return 0;
    for (size_t li = 0; li < lines.size(); ++li) {
        const LayoutLine& ln = lines[li];
        if (byte < ln.byte_begin) return li > 0 ? li - 1 : 0;
        if (byte < ln.byte_end) return li;
        if (byte == ln.byte_end) {
            if (li + 1 == lines.size() || ln.hard_break || lines[li + 1].byte_begin > byte) return li;
        }
    }
    return lines.size() - 1;
}

size_t Layout::hit_test(float x, float y) const {
    if (lines.empty()) return 0;
    size_t li = 0;
    while (li + 1 < lines.size() && y >= lines[li].top + lines[li].height) ++li;
    const LayoutLine& ln = lines[li];
    if (ln.cluster_count == 0) return ln.byte_begin;
    const LayoutCluster* cs = clusters.data() + ln.cluster_begin;
    const u32 n = ln.cluster_count;
    // Logical end of the line; on soft-wrapped lines keep the caret before the
    // hanging spaces so it stays on this line.
    auto line_end = [&]() -> size_t {
        bool soft = !ln.hard_break && li + 1 < lines.size();
        return soft ? ln.content_end : ln.byte_end;
    };
    if (x < cs[0].x0) return ln.rtl ? line_end() : ln.byte_begin;
    if (x >= cs[n - 1].x1) return ln.rtl ? ln.byte_begin : line_end();
    for (u32 k = 0; k < n; ++k) {
        const LayoutCluster& c = cs[k];
        if (x >= c.x1 && k + 1 < n) continue;
        const bool leading = x < (c.x0 + c.x1) * 0.5f;
        if (c.ellipsis) return leading ? c.byte_begin : c.byte_end;
        if (!c.rtl) return leading ? c.byte_begin : c.byte_end;
        return leading ? c.byte_end : c.byte_begin;
    }
    return ln.byte_end;
}

RectF Layout::caret_rect(size_t byte) const {
    if (lines.empty()) return {};
    byte = std::min<size_t>(byte, text_size_);
    const size_t li = line_for_byte(byte);
    const LayoutLine& ln = lines[li];
    float x = ln.x;
    const LayoutCluster* cs = clusters.data() + ln.cluster_begin;
    const u32 n = ln.cluster_count;
    bool found = false;
    for (u32 k = 0; k < n && !found; ++k) {
        const LayoutCluster& c = cs[k];
        if (byte >= c.byte_begin && byte < c.byte_end) {
            x = (c.rtl && !c.ellipsis) ? c.x1 : c.x0;
            found = true;
        }
    }
    for (u32 k = 0; k < n && !found; ++k) {
        const LayoutCluster& c = cs[k];
        if (byte == c.byte_end) {
            x = c.rtl ? c.x0 : c.x1;
            found = true;
        }
    }
    if (!found && n > 0) {
        if (byte <= ln.byte_begin) x = ln.rtl ? cs[n - 1].x1 : cs[0].x0;
        else x = ln.rtl ? cs[0].x0 : cs[n - 1].x1;
    }
    return {std::round(x), ln.top, 1.f, ln.height};
}

std::vector<RectF> Layout::selection_rects(size_t begin, size_t end) const {
    std::vector<RectF> out;
    if (begin > end) std::swap(begin, end);
    if (begin == end) return out;
    for (const LayoutLine& ln : lines) {
        const size_t first = out.size();
        const LayoutCluster* cs = clusters.data() + ln.cluster_begin;
        for (u32 k = 0; k < ln.cluster_count; ++k) {
            const LayoutCluster& c = cs[k];
            if (c.byte_begin < end && c.byte_end > begin && c.x1 > c.x0) {
                if (out.size() > first && std::fabs(out.back().x + out.back().w - c.x0) < 0.5f) {
                    out.back().w = c.x1 - out.back().x;
                } else {
                    out.push_back({c.x0, ln.top, c.x1 - c.x0, ln.height});
                }
            }
        }
        // Selected line break: show a small marker after the line content.
        if (ln.hard_break && begin <= ln.byte_end && end > ln.byte_end) {
            float xe = ln.cluster_count ? (ln.rtl ? cs[0].x0 : cs[ln.cluster_count - 1].x1) : ln.x;
            float w = std::max(2.f, std::round(ln.height * 0.25f));
            out.push_back({ln.rtl ? xe - w : xe, ln.top, w, ln.height});
        }
    }
    return out;
}

}  // namespace mn::font
