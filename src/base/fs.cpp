#include "base/fs.hpp"

#include "base/encoding.hpp"
#include "base/strings.hpp"

#include <cstring>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#endif

namespace mn::fs {

std::filesystem::path to_path(std::string_view utf8) {
#ifdef _WIN32
    return std::filesystem::path(utf8_to_wide(utf8));
#else
    return std::filesystem::path(std::string(utf8));
#endif
}

std::string to_utf8(const std::filesystem::path& p) {
#ifdef _WIN32
    return wide_to_utf8(p.native());
#else
    return p.native();
#endif
}

std::string join(std::string_view a, std::string_view b) {
    if (a.empty()) return std::string(b);
    if (b.empty()) return std::string(a);
    return to_utf8(to_path(a) / to_path(b));
}

FILE* open_file(std::string_view path, const char* mode) {
#ifdef _WIN32
    std::wstring wmode(mode, mode + std::strlen(mode));
    FILE* f = nullptr;
    if (_wfopen_s(&f, utf8_to_wide(path).c_str(), wmode.c_str()) != 0) return nullptr;
    return f;
#else
    return std::fopen(std::string(path).c_str(), mode);
#endif
}

std::optional<Bytes> read_file(std::string_view path, size_t max_size) {
    FILE* f = open_file(path, "rb");
    if (!f) return std::nullopt;
    Bytes out;
    u8 buf[65536];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) {
        if (out.size() + n > max_size) {
            std::fclose(f);
            return std::nullopt;
        }
        out.insert(out.end(), buf, buf + n);
    }
    std::fclose(f);
    return out;
}

Error write_file_atomic(std::string_view path, ByteSpan data) {
    std::string tmp = std::string(path) + ".tmp";
    FILE* f = open_file(tmp, "wb");
    if (!f) return Error::from_native(Error::last_native(), "open " + tmp);
    size_t w = data.empty() ? 0 : std::fwrite(data.data(), 1, data.size(), f);
    bool ok = w == data.size() && std::fflush(f) == 0;
#ifdef _WIN32
    if (ok) FlushFileBuffers(reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(f))));
#endif
    std::fclose(f);
    if (!ok) {
        remove(tmp);
        return Error(Errc::io_error, "write " + tmp);
    }
    std::error_code ec;
    std::filesystem::rename(to_path(tmp), to_path(path), ec);
    if (ec) return Error(Errc::io_error, ec.value(), "rename " + tmp + ": " + ec.message());
    return {};
}

bool exists(std::string_view path) {
    std::error_code ec;
    return std::filesystem::exists(to_path(path), ec);
}

bool is_directory(std::string_view path) {
    std::error_code ec;
    return std::filesystem::is_directory(to_path(path), ec);
}

Error create_directories(std::string_view path) {
    std::error_code ec;
    std::filesystem::create_directories(to_path(path), ec);
    if (ec) return Error(Errc::io_error, ec.value(), "create " + std::string(path) + ": " + ec.message());
    return {};
}

Error remove(std::string_view path) {
    std::error_code ec;
    std::filesystem::remove(to_path(path), ec);
    if (ec) return Error(Errc::io_error, ec.value(), ec.message());
    return {};
}

std::optional<u64> file_size(std::string_view path) {
    std::error_code ec;
    auto n = std::filesystem::file_size(to_path(path), ec);
    if (ec) return std::nullopt;
    return static_cast<u64>(n);
}

std::optional<u64> free_space(std::string_view path) {
    std::error_code ec;
    auto p = to_path(path);
    while (!p.empty() && !std::filesystem::exists(p, ec)) {
        auto parent = p.parent_path();
        if (parent == p) break;
        p = parent;
    }
    auto si = std::filesystem::space(p, ec);
    if (ec) return std::nullopt;
    return static_cast<u64>(si.available);
}

std::string sanitize_component(std::string_view in) {
    std::string s = utf8_sanitize(in);
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        unsigned char uc = static_cast<unsigned char>(c);
        if (uc < 32 || c == '<' || c == '>' || c == ':' || c == '"' || c == '/' || c == '\\' || c == '|' ||
            c == '?' || c == '*')
            out += '_';
        else
            out += c;
    }
    // Windows forbids trailing dots/spaces.
    while (!out.empty() && (out.back() == '.' || out.back() == ' ')) out.pop_back();
    if (out.empty() || out == "." || out == "..") out = "_";
    // Reserved device names (case-insensitive, with or without extension).
    std::string stem = to_lower(out.substr(0, out.find('.')));
    static const char* reserved[] = {"con", "prn", "aux", "nul", "com1", "com2", "com3", "com4", "com5",
                                     "com6", "com7", "com8", "com9", "lpt1", "lpt2", "lpt3", "lpt4", "lpt5",
                                     "lpt6", "lpt7", "lpt8", "lpt9"};
    for (const char* r : reserved)
        if (stem == r) {
            out = "_" + out;
            break;
        }
    return out;
}

}  // namespace mn::fs
