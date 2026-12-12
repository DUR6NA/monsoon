// Writes assets/monsoon.ico: the mark at the sizes Windows asks for (title bar,
// taskbar, Start, Explorer at every DPI), each as a PNG entry. Run it after
// changing the mark:  monsoon-icon assets/monsoon.ico
#include <cstdio>
#include <vector>

#include "app/mark.hpp"
#include "base/fs.hpp"
#include "gfx/png.hpp"

using namespace mn;

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: monsoon-icon OUT.ico\n");
        return 2;
    }
    const int sizes[] = {16, 20, 24, 32, 40, 48, 64, 96, 128, 256};
    std::vector<Bytes> images;
    for (int s : sizes) {
        app::Rgba img = app::render_mark(s, false);
        images.push_back(gfx::encode_png(img.pixels.data(), img.width, img.height, 0, 9));
    }
    Bytes out;
    auto u16le = [&](unsigned v) {
        out.push_back(static_cast<u8>(v & 0xFF));
        out.push_back(static_cast<u8>((v >> 8) & 0xFF));
    };
    auto u32le = [&](unsigned v) {
        u16le(v & 0xFFFF);
        u16le(v >> 16);
    };
    // ICONDIR, then one ICONDIRENTRY per image, then the PNG data.
    u16le(0);
    u16le(1);
    u16le(static_cast<unsigned>(images.size()));
    unsigned offset = 6 + 16 * static_cast<unsigned>(images.size());
    for (size_t i = 0; i < images.size(); ++i) {
        int s = sizes[i];
        out.push_back(static_cast<u8>(s >= 256 ? 0 : s));  // 0 means 256
        out.push_back(static_cast<u8>(s >= 256 ? 0 : s));
        out.push_back(0);  // palette
        out.push_back(0);  // reserved
        u16le(1);          // planes
        u16le(32);         // bits per pixel
        u32le(static_cast<unsigned>(images[i].size()));
        u32le(offset);
        offset += static_cast<unsigned>(images[i].size());
    }
    for (const auto& img : images) out.insert(out.end(), img.begin(), img.end());
    if (Error e = fs::write_file_atomic(argv[1], ByteSpan(out))) {
        std::fprintf(stderr, "couldn't write %s: %s\n", argv[1], e.message().c_str());
        return 1;
    }
    std::printf("wrote %s (%zu sizes, %zu bytes)\n", argv[1], images.size(), out.size());
    return 0;
}
