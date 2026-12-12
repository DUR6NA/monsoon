#include <cmath>

#include "base/test.hpp"
#include "ui/icons.hpp"
#include "ui/svg_path.hpp"
#include "ui/text_edit.hpp"
#include "ui/theme.hpp"

using namespace mn;
using namespace mn::ui;

TEST(svg_path_basic) {
    PathData p;
    REQUIRE(parse_svg_path("M10 20 l5 0 h5 v5 z m1 1 1 1", p));
    REQUIRE(p.size() == 7);
    CHECK(p[0].op == PathCmd::move);
    CHECK_EQ(p[1].p[0].x, 15.f);
    CHECK_EQ(p[2].p[0].x, 20.f);
    CHECK_EQ(p[3].p[0].y, 25.f);
    CHECK(p[4].op == PathCmd::close);
    CHECK(p[5].op == PathCmd::move);
    CHECK(p[6].op == PathCmd::line);
    CHECK_EQ(p[6].p[0].x, 12.f);  // relative to the moved-to point (11, 26)
}

TEST(svg_path_arc_circle) {
    // Two half arcs make a circle of radius 5 around (12, 12).
    PathData p;
    REQUIRE(parse_svg_path("M12 7a5 5 0 1 0 0 10a5 5 0 1 0 0-10z", p));
    float maxd = 0;
    for (auto& c : p)
        if (c.op == PathCmd::cubic) {
            Vec2 e = c.p[2];
            maxd = std::max(maxd, std::fabs((e - Vec2{12, 12}).length() - 5.f));
        }
    CHECK(maxd < 0.01f);
    CHECK(p.back().op == PathCmd::close);
}

TEST(all_icons_parse) {
    for (int i = 0; i < static_cast<int>(Icon::count_); ++i) {
        PathData p;
        CHECK(parse_svg_path(icon_def(static_cast<Icon>(i)).stroke, p));
        CHECK(!icon_stroke(static_cast<Icon>(i)).empty());
        for (auto& c : p)
            for (int k = 0; k < 3; ++k) {
                CHECK(c.p[k].x >= -0.01f && c.p[k].x <= 24.01f);
                CHECK(c.p[k].y >= -0.01f && c.p[k].y <= 24.01f);
            }
    }
}

TEST(text_edit_ops) {
    TextEdit t;
    t.set_text("hello world");
    t.move_left(true, false);
    CHECK_EQ(t.caret, size_t(6));
    t.backspace(true);
    CHECK_EQ(t.text, std::string("world"));
    t.undo();
    CHECK_EQ(t.text, std::string("hello world"));
    t.select_all();
    t.insert("caf\xC3\xA9\n!");
    CHECK_EQ(t.text, std::string("caf\xC3\xA9 !"));
    t.move_left(false, false);
    t.move_left(false, false);
    t.move_left(false, false);
    CHECK_EQ(t.caret, size_t(3));  // before the 2-byte é
    t.del(false);
    CHECK_EQ(t.text, std::string("caf !"));
    t.select_word_at(1);
    CHECK_EQ(t.selected_text(), std::string("caf"));
}

TEST(theme_tokens) {
    auto d = Theme::make_dark();
    auto l = Theme::make_light();
    CHECK(d.c.text.luminance() > d.c.bg.luminance() + 0.6f);
    CHECK(l.c.text.luminance() + 0.6f < l.c.bg.luminance());
}
