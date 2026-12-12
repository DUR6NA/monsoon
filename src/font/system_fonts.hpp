// Index of the fonts installed on the system, used for family lookup and for
// per-code-point fallback.
//
// Windows: %WINDIR%\Fonts and %LOCALAPPDATA%\Microsoft\Windows\Fonts.
// Linux:   /usr/share/fonts, /usr/local/share/fonts, $XDG_DATA_HOME/fonts
//          (~/.local/share/fonts) and ~/.fonts, recursively.
//
// Building the index parses the name/OS/2/cmap tables of every face (memory
// mapped). With a cache path the result is stored on disk and later builds only
// re-parse files whose size or mtime changed. The index is built lazily on first
// use. A SystemFontIndex has no shared state, so it may be built on a worker
// thread and then handed to the UI thread (TextEngine::set_system_index).
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "base/error.hpp"
#include "base/types.hpp"

namespace mn::font {

struct SystemFace {
    std::string path;       // UTF-8
    u32 index = 0;          // face index inside a collection
    std::string family;     // typographic family name
    std::string subfamily;
    u16 weight = 400;
    bool italic = false;
    bool monospace = false;
    // Coverage summary: sorted list of 256-code-point pages with at least one mapped glyph.
    std::vector<u16> pages;

    bool covers_page(char32_t cp) const;
};

class SystemFontIndex {
public:
    // Directories scanned by default on this platform.
    static std::vector<std::string> default_directories();

    // `cache_path` may be empty (no persistence).
    explicit SystemFontIndex(std::string cache_path = {}, std::vector<std::string> dirs = default_directories());

    // Scans the directories (using/updating the cache). Called lazily by the
    // accessors below; call it explicitly to control when the cost is paid.
    void build();
    bool built() const { return built_; }

    const std::vector<SystemFace>& faces();
    // Best face of a family (case-insensitive) for the requested style, or nullptr.
    const SystemFace* find_family(std::string_view family, u16 weight = 400, bool italic = false);
    // Faces that probably contain `cp` (page coverage), best first: the platform's
    // preferred fallback families, then other families closest to the style.
    std::vector<const SystemFace*> fallback_candidates(char32_t cp, u16 weight = 400, bool italic = false);

    // Statistics of the last build.
    struct Stats {
        size_t files = 0;
        size_t parsed = 0;      // files (re)parsed this build
        size_t from_cache = 0;  // files reused from the cache
        bool cache_written = false;
    };
    const Stats& stats() const { return stats_; }

private:
    struct FileRecord {
        std::string path;
        u64 size = 0;
        i64 mtime = 0;
        std::vector<SystemFace> faces;  // empty when the file is not a usable font
    };
    bool load_cache(std::vector<FileRecord>& out) const;
    Error save_cache(const std::vector<FileRecord>& files) const;
    static void parse_file(FileRecord& rec);

    std::string cache_path_;
    std::vector<std::string> dirs_;
    std::vector<SystemFace> faces_;
    bool built_ = false;
    Stats stats_;
};

// Family preference order for fallback on this platform.
const std::vector<std::string_view>& preferred_fallback_families();

}  // namespace mn::font
