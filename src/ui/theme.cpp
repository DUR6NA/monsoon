#include "ui/theme.hpp"

namespace mn::ui {

// Design direction: calm, editorial and boxy. Warm soft neutrals, flat colour
// (no gradients, no blurred shadows), hairline borders, 2-3 px corners, an ink
// colour for primary actions and one calm green for progress and good news.

namespace {
struct Accent {
    Color dark, light;
};
Accent accent_for(std::string_view name) {
    if (name == "blue") return {Color::hex(0x7DA8F0), Color::hex(0x2F5FB8)};
    if (name == "violet") return {Color::hex(0xA99BF0), Color::hex(0x5B4BC4)};
    if (name == "amber") return {Color::hex(0xE8B460), Color::hex(0xA86A12)};
    if (name == "rose") return {Color::hex(0xEE8FA3), Color::hex(0xB8325A)};
    if (name == "teal") return {Color::hex(0x5FCFC4), Color::hex(0x0E7C77)};
    return {Color::hex(0x7ED4A6), Color::hex(0x2E7A55)};  // "rain-fed green" (default)
}
}  // namespace

static void common_metrics(Theme& th) {
    Metrics& m = th.m;
    // Boxy: hairline borders and barely-there corners; no gradients, no shadows.
    m.radius_sm = 2;
    m.radius_md = 3;
    m.radius_lg = 3;
    m.radius_xl = 4;
    m.control_h = 34;
    m.control_h_sm = 28;
    m.row_h = 80;
    m.row_h_compact = 36;
    m.sidebar_w = 248;
    m.topbar_h = 64;
    m.statusbar_h = 34;
    m.pad = 24;
    m.gap = 10;
    Typography& t = th.t;
    t.caption = {11, FontWeight::medium, FontFamily::sans, 0.2f};
    t.small = {12, FontWeight::regular};
    t.body = {13.5f, FontWeight::regular};
    t.body_medium = {13.5f, FontWeight::medium};
    t.body_strong = {13.5f, FontWeight::semibold};
    t.label = {12, FontWeight::medium, FontFamily::sans, 0.1f};
    t.title = {16, FontWeight::semibold, FontFamily::sans, -0.1f};
    t.heading = {28, FontWeight::regular, FontFamily::serif, -0.2f};
    t.display = {40, FontWeight::regular, FontFamily::serif, -0.6f};
    t.number = {13.5f, FontWeight::medium};
    t.mono = {12, FontWeight::regular, FontFamily::mono};
}

Theme Theme::make_dark(std::string_view accent) {
    Theme th;
    th.dark = true;
    common_metrics(th);
    Palette& p = th.c;
    Color a = accent_for(accent).dark;
    // Warm charcoal, not blue-black.
    p.bg = Color::hex(0x121211);
    p.surface1 = Color::hex(0x161614);
    p.surface2 = Color::hex(0x1C1C1A);
    p.surface3 = Color::hex(0x242421);
    p.surface4 = Color::hex(0x2D2D29);
    p.border = Color::hex(0x272724);
    p.border_strong = Color::hex(0x34342F);
    p.text = Color::hex(0xEDECE7);
    p.text_muted = Color::hex(0xA4A29A);
    p.text_faint = Color::hex(0x6F6D66);
    p.text_on_accent = Color::hex(0x0E1F16);
    p.ink = Color::hex(0xEDECE7);
    p.ink_hover = Color::hex(0xFFFFFF);
    p.on_ink = Color::hex(0x141413);
    p.accent = a;
    p.accent_hover = a.lighten(0.1f);
    p.accent_soft = a.with_alpha(0.13f);
    p.download = a;
    p.upload = Color::hex(0xA9A4E8);
    p.good = Color::hex(0x7ED4A6);
    p.warning = Color::hex(0xE9B45E);
    p.problem = Color::hex(0xEE7D6F);
    p.info = Color::hex(0x8FB3EC);
    p.shadow = Color::black(0.5f);
    p.scrim = Color::hex(0x0A0A09, 0.6f);
    p.focus_ring = a.with_alpha(0.5f);
    p.piece_have = a;
    p.piece_partial = a.with_alpha(0.55f);
    p.piece_requested = a.with_alpha(0.25f);
    p.piece_missing = Color::hex(0x262623);
    p.piece_unavailable = p.problem.with_alpha(0.5f);
    return th;
}

Theme Theme::make_light(std::string_view accent) {
    Theme th;
    th.dark = false;
    common_metrics(th);
    Palette& p = th.c;
    Color a = accent_for(accent).light;
    // Warm paper tones.
    p.bg = Color::hex(0xF6F5F1);
    p.surface1 = Color::hex(0xF1F0EB);
    p.surface2 = Color::hex(0xFFFFFF);
    p.surface3 = Color::hex(0xF0EFEA);
    p.surface4 = Color::hex(0xE7E5DF);
    p.border = Color::hex(0xE9E7E1);
    p.border_strong = Color::hex(0xDAD7CF);
    p.text = Color::hex(0x1C1C1A);
    p.text_muted = Color::hex(0x68665F);
    p.text_faint = Color::hex(0x9C9A92);
    p.text_on_accent = Color::hex(0xFFFFFF);
    p.ink = Color::hex(0x1C1C1A);
    p.ink_hover = Color::hex(0x34332F);
    p.on_ink = Color::hex(0xFFFFFF);
    p.accent = a;
    p.accent_hover = a.darken(0.08f);
    p.accent_soft = a.with_alpha(0.10f);
    p.download = a;
    p.upload = Color::hex(0x5B54B0);
    p.good = Color::hex(0x2E7A55);
    p.warning = Color::hex(0xB86E12);
    p.problem = Color::hex(0xC24A3B);
    p.info = Color::hex(0x2F5FB8);
    p.shadow = Color::hex(0x2B2A24, 0.10f);
    p.scrim = Color::hex(0x1C1C1A, 0.28f);
    p.focus_ring = a.with_alpha(0.35f);
    p.piece_have = a;
    p.piece_partial = a.with_alpha(0.5f);
    p.piece_requested = a.with_alpha(0.2f);
    p.piece_missing = Color::hex(0xE9E7E1);
    p.piece_unavailable = p.problem.with_alpha(0.4f);
    return th;
}

}  // namespace mn::ui
