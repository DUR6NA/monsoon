#include "font/system_fonts.hpp"

#include <algorithm>
#include <bitset>
#include <filesystem>
#include <memory>
#include <unordered_map>
#include <unordered_set>

#include "base/byte_io.hpp"
#include "base/encoding.hpp"
#include "base/fs.hpp"
#include "base/log.hpp"
#include "base/strings.hpp"
#include "font/face.hpp"
#include "font/font_data.hpp"
#include "font/style_match.hpp"

#ifdef _WIN32
#include <windows.h>
#else
#include <cstdlib>
#endif

namespace mn::font {

namespace {

constexpr u32 kCacheMagic = 0x4D4E4649;  // "MNFI"
constexpr u32 kCacheVersion = 2;
constexpr size_t kMaxFiles = 50000;
constexpr u32 kMaxFacesPerFile = 64;
constexpr size_t kPages = 0x110000 / 256;

bool font_extension(const std::filesystem::path& p) {
    std::string ext = to_lower(fs::to_utf8(p.extension()));
    return ext == ".ttf" || ext == ".otf" || ext == ".ttc" || ext == ".otc";
}

void write_str(ByteWriter& w, std::string_view s) {
    s = s.substr(0, 0xFFFF);
    w.u16_(static_cast<u16>(s.size()));
    w.bytes(s);
}

bool read_str(ByteReader& r, std::string& out) {
    u16 n = r.u16_();
    ByteSpan b = r.bytes(n);
    if (!r.ok()) return false;
    out.assign(reinterpret_cast<const char*>(b.data()), b.size());
    return true;
}

#ifdef _WIN32
std::string env_utf8(const wchar_t* name) {
    wchar_t buf[2048];
    DWORD n = GetEnvironmentVariableW(name, buf, 2048);
    if (n == 0 || n >= 2048) return {};
    return wide_to_utf8(std::wstring_view(buf, n));
}
#else
std::string env_utf8(const char* name) {
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string();
}
#endif

}  // namespace

bool SystemFace::covers_page(char32_t cp) const {
    if (cp > 0x10FFFF) return false;
    return std::binary_search(pages.begin(), pages.end(), static_cast<u16>(cp >> 8));
}

std::vector<std::string> SystemFontIndex::default_directories() {
    std::vector<std::string> dirs;
#ifdef _WIN32
    wchar_t windir[MAX_PATH];
    UINT n = GetWindowsDirectoryW(windir, MAX_PATH);
    if (n > 0 && n < MAX_PATH) dirs.push_back(fs::join(wide_to_utf8(std::wstring_view(windir, n)), "Fonts"));
    else dirs.push_back("C:\\Windows\\Fonts");
    std::string local = env_utf8(L"LOCALAPPDATA");
    if (!local.empty()) dirs.push_back(fs::join(local, "Microsoft\\Windows\\Fonts"));
#elif defined(__linux__)
    // fontconfig's default <dir>s: the per-user ones, then <XDG_DATA_DIRS>/fonts, which
    // also covers distributions that keep fonts outside /usr (NixOS, Flatpak exports).
    std::string home = env_utf8("HOME");
    std::string xdg = env_utf8("XDG_DATA_HOME");
    if (!xdg.empty()) dirs.push_back(xdg + "/fonts");
    else if (!home.empty()) dirs.push_back(home + "/.local/share/fonts");
    if (!home.empty()) dirs.push_back(home + "/.fonts");
    std::string data_dirs = env_utf8("XDG_DATA_DIRS");
    if (data_dirs.empty()) data_dirs = "/usr/local/share:/usr/share";
    for (std::string_view d : split(data_dirs, ':')) {
        while (d.size() > 1 && d.back() == '/') d.remove_suffix(1);
        if (!d.empty() && d.front() == '/') dirs.push_back(std::string(d) + "/fonts");
    }
    for (const char* d : {"/usr/share/fonts", "/usr/local/share/fonts"}) dirs.emplace_back(d);
    // Keep the first of duplicate entries.
    std::vector<std::string> unique;
    for (std::string& d : dirs)
        if (std::find(unique.begin(), unique.end(), d) == unique.end()) unique.push_back(std::move(d));
    dirs = std::move(unique);
#endif
    return dirs;
}

const std::vector<std::string_view>& preferred_fallback_families() {
#ifdef _WIN32
    static const std::vector<std::string_view> v = {
        "Segoe UI", "Microsoft YaHei", "Yu Gothic", "Malgun Gothic", "Segoe UI Symbol", "Segoe UI Emoji",
        "Segoe UI Historic", "Nirmala UI", "Leelawadee UI", "Ebrima", "Gadugi", "Microsoft JhengHei",
        "Microsoft Himalaya", "Mongolian Baiti", "Microsoft Yi Baiti", "Myanmar Text", "Khmer UI", "Lao UI",
        "Sylfaen", "Cambria Math", "SimSun", "Arial",
    };
#else
    static const std::vector<std::string_view> v = {
        "Noto Sans", "Noto Sans CJK SC", "Noto Sans CJK JP", "Noto Sans CJK KR", "Noto Sans CJK TC",
        "DejaVu Sans", "Droid Sans Fallback", "Noto Sans Symbols", "Noto Sans Symbols2", "Noto Sans Math",
        "Noto Emoji", "WenQuanYi Zen Hei", "Liberation Sans", "FreeSans", "Symbola",
    };
#endif
    return v;
}

SystemFontIndex::SystemFontIndex(std::string cache_path, std::vector<std::string> dirs)
    : cache_path_(std::move(cache_path)), dirs_(std::move(dirs)) {}

void SystemFontIndex::parse_file(FileRecord& rec) {
    rec.faces.clear();
    Error err;
    auto data = FontData::open_file(rec.path, &err);
    if (!data) return;
    u32 count = std::min(Face::face_count(data->bytes()), kMaxFacesPerFile);
    for (u32 i = 0; i < count; ++i) {
        auto face = Face::load(data, i, &err);
        if (!face) continue;
        SystemFace sf;
        sf.path = rec.path;
        sf.index = i;
        sf.family = face->info().family;
        sf.subfamily = face->info().subfamily;
        sf.weight = face->info().weight;
        sf.italic = face->info().italic;
        sf.monospace = face->info().monospace;
        if (sf.family.empty()) continue;
        auto bits = std::make_unique<std::bitset<kPages>>();
        face->for_each_mapped_range([&](char32_t a, char32_t b) {
            for (u32 p = a >> 8; p <= (b >> 8) && p < kPages; ++p) bits->set(p);
        });
        for (size_t p = 0; p < kPages; ++p)
            if (bits->test(p)) sf.pages.push_back(static_cast<u16>(p));
        if (sf.pages.empty()) continue;
        rec.faces.push_back(std::move(sf));
    }
}

bool SystemFontIndex::load_cache(std::vector<FileRecord>& out) const {
    out.clear();
    if (cache_path_.empty()) return false;
    auto bytes = fs::read_file(cache_path_, 64u << 20);
    if (!bytes) return false;
    ByteReader r(*bytes);
    if (r.u32_() != kCacheMagic || r.u32_() != kCacheVersion) return false;
    u32 nfiles = r.u32_();
    if (!r.ok() || nfiles > kMaxFiles) return false;
    out.reserve(nfiles);
    for (u32 i = 0; i < nfiles; ++i) {
        FileRecord fr;
        if (!read_str(r, fr.path)) return false;
        fr.size = r.u64_();
        fr.mtime = static_cast<i64>(r.u64_());
        u16 nfaces = r.u16_();
        if (!r.ok() || nfaces > kMaxFacesPerFile) return false;
        for (u16 k = 0; k < nfaces; ++k) {
            SystemFace sf;
            sf.path = fr.path;
            sf.index = r.u32_();
            if (!read_str(r, sf.family) || !read_str(r, sf.subfamily)) return false;
            sf.weight = r.u16_();
            u8 flags = r.u8_();
            sf.italic = flags & 1;
            sf.monospace = flags & 2;
            u16 npages = r.u16_();
            if (!r.ok() || npages > kPages) return false;
            sf.pages.resize(npages);
            for (u16 p = 0; p < npages; ++p) sf.pages[p] = r.u16_();
            if (!r.ok() || !std::is_sorted(sf.pages.begin(), sf.pages.end())) return false;
            fr.faces.push_back(std::move(sf));
        }
        out.push_back(std::move(fr));
    }
    return r.ok();
}

Error SystemFontIndex::save_cache(const std::vector<FileRecord>& files) const {
    Bytes buf;
    ByteWriter w(buf);
    w.u32_(kCacheMagic);
    w.u32_(kCacheVersion);
    w.u32_(static_cast<u32>(files.size()));
    for (const FileRecord& fr : files) {
        write_str(w, fr.path);
        w.u64_(fr.size);
        w.u64_(static_cast<u64>(fr.mtime));
        w.u16_(static_cast<u16>(fr.faces.size()));
        for (const SystemFace& sf : fr.faces) {
            w.u32_(sf.index);
            write_str(w, sf.family);
            write_str(w, sf.subfamily);
            w.u16_(sf.weight);
            w.u8_(static_cast<u8>((sf.italic ? 1 : 0) | (sf.monospace ? 2 : 0)));
            w.u16_(static_cast<u16>(sf.pages.size()));
            for (u16 p : sf.pages) w.u16_(p);
        }
    }
    std::filesystem::path parent = fs::to_path(cache_path_).parent_path();
    if (!parent.empty()) fs::create_directories(fs::to_utf8(parent));
    return fs::write_file_atomic(cache_path_, buf);
}

void SystemFontIndex::build() {
    stats_ = {};
    std::vector<FileRecord> cached;
    load_cache(cached);
    std::unordered_map<std::string, size_t> by_path;
    for (size_t i = 0; i < cached.size(); ++i) by_path.emplace(cached[i].path, i);

    std::vector<FileRecord> files;
    std::unordered_set<std::string> seen;
    for (const std::string& dir : dirs_) {
        std::error_code ec;
        std::filesystem::path root = fs::to_path(dir);
        if (!std::filesystem::is_directory(root, ec)) continue;
        std::filesystem::recursive_directory_iterator it(
            root, std::filesystem::directory_options::skip_permission_denied, ec);
        std::filesystem::recursive_directory_iterator end;
        for (; !ec && it != end; it.increment(ec)) {
            if (files.size() >= kMaxFiles) break;
            if (it.depth() > 12) {
                it.disable_recursion_pending();
                continue;
            }
            std::error_code fec;
            if (!it->is_regular_file(fec) || fec) continue;
            const std::filesystem::path& p = it->path();
            if (!font_extension(p)) continue;
            FileRecord fr;
            fr.path = fs::to_utf8(p);
#ifdef _WIN32
            std::string key = to_lower(fr.path);
#else
            std::string key = fr.path;
#endif
            if (!seen.insert(key).second) continue;
            fr.size = static_cast<u64>(it->file_size(fec));
            if (fec) continue;
            auto mt = it->last_write_time(fec);
            if (fec) continue;
            fr.mtime = static_cast<i64>(mt.time_since_epoch().count());
            files.push_back(std::move(fr));
        }
    }

    bool changed = files.size() != cached.size();
    for (FileRecord& fr : files) {
        auto hit = by_path.find(fr.path);
        if (hit != by_path.end() && cached[hit->second].size == fr.size && cached[hit->second].mtime == fr.mtime) {
            fr.faces = std::move(cached[hit->second].faces);
            ++stats_.from_cache;
        } else {
            parse_file(fr);
            ++stats_.parsed;
            changed = true;
        }
    }
    stats_.files = files.size();

    faces_.clear();
    for (FileRecord& fr : files)
        for (SystemFace& sf : fr.faces) faces_.push_back(sf);
    built_ = true;

    if (changed && !cache_path_.empty()) {
        if (Error e = save_cache(files)) {
            MN_WARN("font", "cannot write font index cache {}: {}", cache_path_, e.message());
        } else {
            stats_.cache_written = true;
        }
    }
    MN_DEBUG("font", "system font index: {} files, {} faces ({} parsed, {} cached)", stats_.files, faces_.size(),
             stats_.parsed, stats_.from_cache);
}

const std::vector<SystemFace>& SystemFontIndex::faces() {
    if (!built_) build();
    return faces_;
}

const SystemFace* SystemFontIndex::find_family(std::string_view family, u16 weight, bool italic) {
    if (!built_) build();
    const SystemFace* best = nullptr;
    int best_d = 0;
    for (const SystemFace& f : faces_) {
        if (!iequals(f.family, family)) continue;
        int d = style_distance(f.weight, f.italic, weight, italic);
        if (!best || d < best_d) {
            best = &f;
            best_d = d;
        }
    }
    if (best) return best;
    // "Segoe UI Semibold" style names: match family + subfamily.
    for (const SystemFace& f : faces_) {
        if (iequals(f.family + " " + f.subfamily, family)) return &f;
    }
    return nullptr;
}

std::vector<const SystemFace*> SystemFontIndex::fallback_candidates(char32_t cp, u16 weight, bool italic) {
    if (!built_) build();
    std::vector<const SystemFace*> out;
    // Best style match per family among the faces covering cp's page.
    std::unordered_map<std::string, const SystemFace*> best_by_family;
    for (const SystemFace& f : faces_) {
        if (!f.covers_page(cp)) continue;
        std::string key = to_lower(f.family);
        auto it = best_by_family.find(key);
        if (it == best_by_family.end() ||
            style_distance(f.weight, f.italic, weight, italic) < style_distance(it->second->weight, it->second->italic, weight, italic))
            best_by_family[key] = &f;
    }
    std::unordered_set<const SystemFace*> used;
    for (std::string_view fam : preferred_fallback_families()) {
        auto it = best_by_family.find(to_lower(fam));
        if (it != best_by_family.end() && used.insert(it->second).second) out.push_back(it->second);
    }
    std::vector<const SystemFace*> rest;
    for (auto& [k, f] : best_by_family)
        if (!used.count(f)) rest.push_back(f);
    std::sort(rest.begin(), rest.end(), [&](const SystemFace* a, const SystemFace* b) {
        bool ai = a->italic != italic, bi = b->italic != italic;
        if (ai != bi) return !ai;
        if (a->pages.size() != b->pages.size()) return a->pages.size() > b->pages.size();
        return a->family < b->family;
    });
    for (const SystemFace* f : rest) {
        if (out.size() >= 24) break;
        out.push_back(f);
    }
    return out;
}

}  // namespace mn::font
