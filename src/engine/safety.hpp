// Content safety scan: flags torrents whose file list looks like a common
// malware pattern, BEFORE anything is downloaded (works on metadata alone).
//
//   * a "movie" whose only playable-looking file is an .exe / .scr / .lnk
//   * double extensions ("Movie.2024.1080p.mp4.exe")
//   * script droppers (.bat, .cmd, .ps1, .vbs, .js, .hta, .jar) next to media
//   * "codec" / "player" installers bundled with video
//   * Windows shortcuts (.lnk) anywhere
#pragma once

#include <string>
#include <vector>

#include "engine/model.hpp"

namespace mn::engine {

struct SafetyFile {
    std::string path;
    u64 size = 0;
};

std::vector<SafetyNote> scan_files(const std::string& torrent_name, const std::vector<SafetyFile>& files);

// Media file detection used by the files table (play button) and streaming.
bool is_media_path(std::string_view path);
bool is_video_path(std::string_view path);
bool is_audio_path(std::string_view path);

}  // namespace mn::engine
