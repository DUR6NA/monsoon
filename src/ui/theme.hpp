// Monsoon's design tokens: palette, typography scale, spacing, radii and
// elevation for the dark and light themes. See theme.cpp for the direction.
#pragma once

#include <string_view>

#include "ui/color.hpp"

namespace mn::ui {

enum class FontWeight : unsigned char { regular, medium, semibold, bold };
enum class FontFamily : unsigned char { sans, mono, serif };  // serif: editorial display headings

struct TextStyle {
    float size = 13;
    FontWeight weight = FontWeight::regular;
    FontFamily family = FontFamily::sans;
    float letter_spacing = 0;
};

struct Palette {
    Color bg;            // window background
    Color surface1;      // sidebar, panels
    Color surface2;      // cards, table body
    Color surface3;      // hover
    Color surface4;      // pressed / selected
    Color border;
    Color border_strong;
    Color text;
    Color text_muted;
    Color text_faint;
    Color text_on_accent;
    Color ink;           // primary buttons (dark pill on light, light pill on dark)
    Color ink_hover;
    Color on_ink;
    Color accent;
    Color accent_hover;
    Color accent_soft;   // tinted background for selections / badges
    Color download;
    Color upload;
    Color good;
    Color warning;
    Color problem;
    Color info;
    Color shadow;
    Color scrim;         // behind modal dialogs
    Color focus_ring;
    // Piece map
    Color piece_have;
    Color piece_partial;
    Color piece_requested;
    Color piece_missing;
    Color piece_unavailable;
};

struct Typography {
    TextStyle caption{11, FontWeight::medium};
    TextStyle small{12, FontWeight::regular};
    TextStyle body{13, FontWeight::regular};
    TextStyle body_medium{13, FontWeight::medium};
    TextStyle body_strong{13, FontWeight::semibold};
    TextStyle label{12, FontWeight::medium};
    TextStyle title{15, FontWeight::semibold};
    TextStyle heading{20, FontWeight::semibold, FontFamily::sans, -0.2f};
    TextStyle display{28, FontWeight::bold, FontFamily::sans, -0.5f};
    TextStyle number{13, FontWeight::medium};
    TextStyle mono{12, FontWeight::regular, FontFamily::mono};
};

struct Metrics {
    float radius_sm = 6;
    float radius_md = 8;
    float radius_lg = 12;
    float radius_xl = 16;
    float control_h = 32;     // buttons, inputs
    float control_h_sm = 26;
    float row_h = 52;         // torrent list rows
    float row_h_compact = 30; // peers/trackers/files tables
    float sidebar_w = 232;
    float topbar_h = 56;
    float statusbar_h = 30;
    float pad = 16;
    float gap = 8;
};

struct Theme {
    bool dark = true;
    Palette c;
    Typography t;
    Metrics m;

    static Theme make_dark(std::string_view accent = "teal");
    static Theme make_light(std::string_view accent = "teal");
};

}  // namespace mn::ui
