// Immutable font file bytes: owned, borrowed (static data such as the embedded
// fonts) or memory-mapped from disk (system fonts, which can be tens of MB).
#pragma once

#include <memory>
#include <string>
#include <string_view>

#include "base/error.hpp"
#include "base/types.hpp"

namespace mn::font {

class FontData {
public:
    // Largest font file Monsoon will open (big CJK collections are ~30 MB).
    static constexpr u64 kMaxFileSize = 512ull << 20;

    // Copies `bytes`.
    static std::shared_ptr<const FontData> copy(ByteSpan bytes);
    // Takes ownership of `bytes`.
    static std::shared_ptr<const FontData> adopt(Bytes bytes);
    // References `bytes` without copying; the caller guarantees they outlive
    // every user (used for fonts compiled into the binary).
    static std::shared_ptr<const FontData> borrow(ByteSpan bytes);
    // Memory-maps the file read-only (falls back to reading it into memory).
    static std::shared_ptr<const FontData> open_file(std::string_view utf8_path, Error* err = nullptr);

    ~FontData();
    FontData(const FontData&) = delete;
    FontData& operator=(const FontData&) = delete;

    ByteSpan bytes() const { return view_; }
    size_t size() const { return view_.size(); }
    const std::string& path() const { return path_; }  // empty unless loaded from a file

private:
    FontData() = default;

    Bytes owned_;
    ByteSpan view_;
    std::string path_;
    void* map_base_ = nullptr;  // mapped view
    size_t map_size_ = 0;
#ifdef _WIN32
    void* map_handle_ = nullptr;
#endif
};

}  // namespace mn::font
