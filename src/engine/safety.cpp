#include "engine/safety.hpp"

#include <algorithm>
#include <format>

#include "base/strings.hpp"

namespace mn::engine {

namespace {

std::string ext_of(std::string_view path) {
    auto slash = path.find_last_of('/');
    std::string_view name = slash == std::string_view::npos ? path : path.substr(slash + 1);
    auto dot = name.find_last_of('.');
    if (dot == std::string_view::npos || dot == 0) return {};
    return to_lower(name.substr(dot + 1));
}

std::string name_of(std::string_view path) {
    auto slash = path.find_last_of('/');
    return std::string(slash == std::string_view::npos ? path : path.substr(slash + 1));
}

bool in(const std::string& e, std::initializer_list<const char*> list) {
    for (const char* x : list)
        if (e == x) return true;
    return false;
}

bool is_executable_ext(const std::string& e) {
    return in(e, {"exe", "scr", "com", "pif", "msi", "msp", "cpl", "dll", "sys", "appimage", "run", "bin", "elf"});
}
bool is_script_ext(const std::string& e) {
    return in(e, {"bat", "cmd", "ps1", "psm1", "vbs", "vbe", "js", "jse", "wsf", "wsh", "hta", "jar", "sh", "py", "reg"});
}

}  // namespace

bool is_video_path(std::string_view path) {
    return in(ext_of(path), {"mkv", "mp4", "m4v", "avi", "mov", "wmv", "webm", "mpg", "mpeg", "ts", "m2ts", "flv",
                             "ogv", "3gp"});
}
bool is_audio_path(std::string_view path) {
    return in(ext_of(path), {"mp3", "flac", "m4a", "aac", "ogg", "opus", "wav", "wma", "alac", "ape"});
}
bool is_media_path(std::string_view path) { return is_video_path(path) || is_audio_path(path); }

std::vector<SafetyNote> scan_files(const std::string& torrent_name, const std::vector<SafetyFile>& files) {
    std::vector<SafetyNote> notes;
    u64 video_bytes = 0, exe_bytes = 0, total = 0;
    int videos = 0, audios = 0, exes = 0, scripts = 0, links = 0;
    std::vector<std::string> double_ext, exe_names, script_names, link_names;

    for (const auto& f : files) {
        total += f.size;
        std::string e = ext_of(f.path);
        std::string n = name_of(f.path);
        if (is_video_path(f.path)) {
            ++videos;
            video_bytes += f.size;
        } else if (is_audio_path(f.path)) {
            ++audios;
        }
        if (is_executable_ext(e)) {
            ++exes;
            exe_bytes += f.size;
            if (exe_names.size() < 3) exe_names.push_back(n);
            // "name.mp4.exe" — a media extension immediately before an executable one.
            std::string lower = to_lower(n);
            auto last = lower.find_last_of('.');
            if (last != std::string::npos && last > 0) {
                std::string inner = ext_of(lower.substr(0, last));
                if (is_media_path("x." + inner) || in(inner, {"pdf", "jpg", "png", "txt", "doc", "docx", "zip", "rar"}))
                    double_ext.push_back(n);
            }
        }
        if (is_script_ext(e)) {
            ++scripts;
            if (script_names.size() < 3) script_names.push_back(n);
        }
        if (e == "lnk" || e == "url" || e == "scf") {
            ++links;
            if (link_names.size() < 3) link_names.push_back(n);
        }
    }

    auto list = [](const std::vector<std::string>& v) {
        std::string s;
        for (size_t i = 0; i < v.size(); ++i) s += (i ? ", " : "") + v[i];
        return s;
    };

    if (!double_ext.empty()) {
        notes.push_back({Severity::problem, "Disguised program",
                         std::format("{} looks like a media or document file but is actually a program. This is a "
                                     "classic malware trick; don't run it.",
                                     list(double_ext))});
    }
    std::string lname = to_lower(torrent_name);
    bool looks_like_video_release = lname.find("1080p") != std::string::npos || lname.find("720p") != std::string::npos ||
                                    lname.find("2160p") != std::string::npos || lname.find("x264") != std::string::npos ||
                                    lname.find("x265") != std::string::npos || lname.find("hevc") != std::string::npos ||
                                    lname.find("webrip") != std::string::npos || lname.find("bluray") != std::string::npos ||
                                    lname.find("web-dl") != std::string::npos;
    if (exes > 0 && double_ext.empty()) {
        if ((videos > 0 || looks_like_video_release) && exe_bytes < total / 4) {
            notes.push_back({Severity::warning, "Program bundled with video",
                             std::format("This torrent contains {} next to video files. Videos never need an "
                                         "installer or “codec” to play.",
                                         list(exe_names))});
        } else if (videos == 0 && looks_like_video_release) {
            notes.push_back({Severity::problem, "Fake video release",
                             "The name says it's a video release, but there are no video files, only programs."});
        }
    }
    if (scripts > 0 && (videos > 0 || audios > 0)) {
        notes.push_back({Severity::warning, "Scripts bundled with media",
                         std::format("Contains script files ({}) next to media files. Don't run them.", list(script_names))});
    }
    if (links > 0) {
        notes.push_back({Severity::warning, "Shortcut files",
                         std::format("Contains Windows shortcuts or internet links ({}), which can launch programs or "
                                     "open websites when clicked.",
                                     list(link_names))});
    }
    return notes;
}

}  // namespace mn::engine
