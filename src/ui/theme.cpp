#include "ui/theme.hpp"

namespace mn::ui {

namespace {
struct Accent {
    Color dark, light;
};
Accent accent_for(std::string_view name) {
    if (name == "blue") return {Color::hex(0x5B9BFF), Color::hex(0x2563EB)};
    if (name == "violet") return {Color::hex(0x9B8CFF), Color::hex(0x6D5CE7)};
    if (name == "amber") return {Color::hex(0xF5B544), Color::hex(0xC2780A)};
    if (name == "rose") return {Color::hex(0xFF6B8B), Color::hex(0xE11D48)};
    return {Color::hex(0x35D0C6), Color::hex(0x0E9F9A)};  // teal: rain on a dark sky
}
}  // namespace

Theme Theme::make_dark(std::string_view accent) {
    Theme th;
    th.dark = true;
    Palette& p = th.c;
    Color a = accent_for(accent).dark;
    p.bg = Color::hex(0x0B0E13);
    p.surface1 = Color::hex(0x0F131A);
    p.surface2 = Color::hex(0x141922);
    p.surface3 = Color::hex(0x1A202A);
    p.surface4 = Color::hex(0x222A36);
    p.border = Color::hex(0x1F2631);
    p.border_strong = Color::hex(0x2C3542);
    p.text = Color::hex(0xE9EDF3);
    p.text_muted = Color::hex(0x9BA5B4);
    p.text_faint = Color::hex(0x6A7485);
    p.text_on_accent = Color::hex(0x06201F);
    p.accent = a;
    p.accent_hover = a.lighten(0.12f);
    p.accent_soft = a.with_alpha(0.14f);
    p.download = Color::hex(0x35D0C6);
    p.upload = Color::hex(0xA08CFF);
    p.good = Color::hex(0x3DD68C);
    p.warning = Color::hex(0xF5B544);
    p.problem = Color::hex(0xFF5D6C);
    p.info = Color::hex(0x6AA8FF);
    p.shadow = Color::black(0.55f);
    p.scrim = Color::hex(0x05070A, 0.62f);
    p.focus_ring = a.with_alpha(0.55f);
    p.piece_have = p.download;
    p.piece_partial = p.download.with_alpha(0.55f);
    p.piece_requested = p.download.with_alpha(0.28f);
    p.piece_missing = Color::hex(0x1E2531);
    p.piece_unavailable = p.problem.with_alpha(0.45f);
    if (accent != "teal") p.text_on_accent = Color::hex(0x0B0E13);
    return th;
}

Theme Theme::make_light(std::string_view accent) {
    Theme th;
    th.dark = false;
    Palette& p = th.c;
    Color a = accent_for(accent).light;
    p.bg = Color::hex(0xF3F5F8);
    p.surface1 = Color::hex(0xFAFBFC);
    p.surface2 = Color::hex(0xFFFFFF);
    p.surface3 = Color::hex(0xF0F3F7);
    p.surface4 = Color::hex(0xE6EAF0);
    p.border = Color::hex(0xE3E7ED);
    p.border_strong = Color::hex(0xCFD5DE);
    p.text = Color::hex(0x111620);
    p.text_muted = Color::hex(0x586274);
    p.text_faint = Color::hex(0x8A93A2);
    p.text_on_accent = Color::hex(0xFFFFFF);
    p.accent = a;
    p.accent_hover = a.darken(0.08f);
    p.accent_soft = a.with_alpha(0.11f);
    p.download = Color::hex(0x0E9F9A);
    p.upload = Color::hex(0x6D5CE7);
    p.good = Color::hex(0x16A34A);
    p.warning = Color::hex(0xD97706);
    p.problem = Color::hex(0xE5484D);
    p.info = Color::hex(0x2563EB);
    p.shadow = Color::hex(0x1B2433, 0.16f);
    p.scrim = Color::hex(0x0F1520, 0.38f);
    p.focus_ring = a.with_alpha(0.45f);
    p.piece_have = p.download;
    p.piece_partial = p.download.with_alpha(0.5f);
    p.piece_requested = p.download.with_alpha(0.22f);
    p.piece_missing = Color::hex(0xE4E8EE);
    p.piece_unavailable = p.problem.with_alpha(0.4f);
    return th;
}

}  // namespace mn::ui
