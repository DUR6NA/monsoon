#include "base/log.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <deque>
#include <mutex>

#include "base/fs.hpp"

namespace mn::log {

namespace {
struct State {
    std::mutex mu;
    std::deque<LogLine> ring;
    FILE* file = nullptr;
    bool to_stderr = false;
};
State& state() {
    static State s;
    return s;
}
std::atomic<LogLevel> g_level{LogLevel::info};
constexpr size_t kRingSize = 4000;
}  // namespace

void set_level(LogLevel l) { g_level.store(l, std::memory_order_relaxed); }
LogLevel level() { return g_level.load(std::memory_order_relaxed); }

void set_stderr(bool on) {
    std::lock_guard lk(state().mu);
    state().to_stderr = on;
}

bool set_file(const std::string& path) {
    auto& s = state();
    std::lock_guard lk(s.mu);
    if (s.file) {
        std::fclose(s.file);
        s.file = nullptr;
    }
    if (path.empty()) return true;
    s.file = fs::open_file(path, "ab");
    return s.file != nullptr;
}

const char* level_name(LogLevel l) {
    switch (l) {
        case LogLevel::trace: return "TRACE";
        case LogLevel::debug: return "DEBUG";
        case LogLevel::info: return "INFO";
        case LogLevel::warn: return "WARN";
        case LogLevel::error: return "ERROR";
    }
    return "?";
}

void write(LogLevel l, std::string_view module, std::string text) {
    auto now = std::chrono::system_clock::now();
    i64 ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    auto& s = state();
    std::lock_guard lk(s.mu);
    if (s.file || s.to_stderr) {
        time_t secs = static_cast<time_t>(ms / 1000);
        struct tm tmv;
#ifdef _WIN32
        localtime_s(&tmv, &secs);
#else
        localtime_r(&secs, &tmv);
#endif
        char ts[32];
        std::snprintf(ts, sizeof(ts), "%02d:%02d:%02d.%03d", tmv.tm_hour, tmv.tm_min, tmv.tm_sec, int(ms % 1000));
        auto line = std::format("{} {:5} [{}] {}\n", ts, level_name(l), module, text);
        if (s.file) {
            std::fwrite(line.data(), 1, line.size(), s.file);
            if (l >= LogLevel::warn) std::fflush(s.file);
        }
        if (s.to_stderr) std::fwrite(line.data(), 1, line.size(), stderr);
    }
    s.ring.push_back(LogLine{ms, l, std::string(module), std::move(text)});
    if (s.ring.size() > kRingSize) s.ring.pop_front();
}

std::vector<LogLine> recent(size_t max) {
    auto& s = state();
    std::lock_guard lk(s.mu);
    size_t n = std::min(max, s.ring.size());
    return std::vector<LogLine>(s.ring.end() - static_cast<std::ptrdiff_t>(n), s.ring.end());
}

}  // namespace mn::log
