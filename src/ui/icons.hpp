// Monsoon's icon set: original stroke icons on a 24×24 grid, drawn with a
// round-capped stroke (default 1.75 px at 24 px, scaled with the icon).
// Some icons also have filled parts (`fill`).
#pragma once

#include <string_view>

#include "ui/svg_path.hpp"

namespace mn::ui {

enum class Icon : unsigned char {
    plus, x, check, chevron_down, chevron_up, chevron_left, chevron_right, more,
    arrow_down, arrow_up, pause, play, stop, trash, folder, folder_open, search,
    magnet, link, sliders, alert_triangle, info, alert_circle, check_circle, activity,
    users, globe, file, files, layers, shield, zap, gauge, hard_drive, refresh, filter,
    clock, sun, moon, copy, external, tag, list, grid, sort, lock, wifi, seed, cloud_rain,
    stethoscope, sparkles, rss, inbox, file_plus, minimize, maximize, restore, play_circle,
    eye, download_cloud, power, keyboard, heart_pulse,
    count_
};

struct IconDef {
    std::string_view stroke;  // SVG path data drawn with a stroke
    std::string_view fill;    // optional SVG path data drawn filled
};

const IconDef& icon_def(Icon icon);
// Parsed and cached on first use.
const PathData& icon_stroke(Icon icon);
const PathData& icon_fill(Icon icon);

}  // namespace mn::ui
