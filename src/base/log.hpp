// Thread-safe logging. Lines go to an optional file/stderr sink and to an
// in-memory ring the UI can show ("Activity log").
//
//   MN_INFO("dht", "bootstrapped with {} nodes", n);
#pragma once

#include <format>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "base/types.hpp"

namespace mn {

enum class LogLevel : u8 { trace, debug, info, warn, error };

struct LogLine {
    i64 unix_ms;
    LogLevel level;
    std::string module;
    std::string text;
};

namespace log {
void set_level(LogLevel min_level);
LogLevel level();
inline bool enabled(LogLevel l) { return l >= level(); }
void set_stderr(bool on);
bool set_file(const std::string& utf8_path);  // appends; empty path closes
void write(LogLevel l, std::string_view module, std::string text);
// Newest-last copy of up to `max` recent lines.
std::vector<LogLine> recent(size_t max = 500);
const char* level_name(LogLevel l);
}  // namespace log

}  // namespace mn

#define MN_LOG(lvl, module, ...)                                                       \
    do {                                                                               \
        if (::mn::log::enabled(lvl)) ::mn::log::write(lvl, module, std::format(__VA_ARGS__)); \
    } while (0)
#define MN_TRACE(module, ...) MN_LOG(::mn::LogLevel::trace, module, __VA_ARGS__)
#define MN_DEBUG(module, ...) MN_LOG(::mn::LogLevel::debug, module, __VA_ARGS__)
#define MN_INFO(module, ...) MN_LOG(::mn::LogLevel::info, module, __VA_ARGS__)
#define MN_WARN(module, ...) MN_LOG(::mn::LogLevel::warn, module, __VA_ARGS__)
#define MN_ERROR(module, ...) MN_LOG(::mn::LogLevel::error, module, __VA_ARGS__)
