// CSS-like font style matching shared by the face registry and the system index.
#pragma once

#include "base/types.hpp"

namespace mn::font {

// Lower is better. Italic mismatches dominate; weights follow the CSS Fonts
// matching order (e.g. 400 prefers 500, then lighter, then heavier).
inline int style_distance(u16 have_weight, bool have_italic, u16 want_weight, bool want_italic) {
    int have = have_weight, want = want_weight;
    int d = have_italic != want_italic ? 100000 : 0;
    if (want >= 400 && want <= 500) {
        if (have >= want && have <= 500) d += have - want;
        else if (have < want) d += 1000 + (want - have);
        else d += 2000 + (have - want);
    } else if (want < 400) {
        d += have <= want ? want - have : 1000 + (have - want);
    } else {
        d += have >= want ? have - want : 1000 + (want - have);
    }
    return d;
}

}  // namespace mn::font
