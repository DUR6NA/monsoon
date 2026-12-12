// Filesystem helpers. All paths in Monsoon are UTF-8 std::strings; these
// helpers convert to native paths (UTF-16 on Windows) at the OS boundary.
#pragma once

#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "base/error.hpp"
#include "base/types.hpp"

namespace mn::fs {

std::filesystem::path to_path(std::string_view utf8);
std::string to_utf8(const std::filesystem::path& p);

// Joins with the platform separator, normalising '/' and '\\'.
std::string join(std::string_view a, std::string_view b);

FILE* open_file(std::string_view utf8_path, const char* mode);
std::optional<Bytes> read_file(std::string_view path, size_t max_size = 256u << 20);
// Writes to "<path>.tmp", flushes, then atomically renames over `path`.
Error write_file_atomic(std::string_view path, ByteSpan data);
inline Error write_file_atomic(std::string_view path, std::string_view data) {
    return write_file_atomic(path, as_bytes(data));
}
bool exists(std::string_view path);
bool is_directory(std::string_view path);
Error create_directories(std::string_view path);
Error remove(std::string_view path);
std::optional<u64> file_size(std::string_view path);
// Free bytes on the volume holding `path` (or its nearest existing parent).
std::optional<u64> free_space(std::string_view path);

// Replaces characters that are invalid in file names on any supported OS
// (Windows is the strictest) and neutralises reserved names like "CON".
std::string sanitize_component(std::string_view name);

}  // namespace mn::fs
