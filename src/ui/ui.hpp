// Monsoon's immediate-mode UI toolkit.
//
// Each frame the app calls begin_frame() with the input, then builds the UI by
// calling widget functions that both draw and report interaction, then
// end_frame() which draws overlays (menus, tooltips, modals, toasts). Widget
// state that must persist (animations, scroll offsets, text edits, open
// popups) is keyed by a 64-bit id derived from strings/ints and an id stack.
#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "ui/anim.hpp"
#include "ui/painter.hpp"
#include "ui/text_edit.hpp"
#include "ui/theme.hpp"

namespace mn::ui {

enum class Key : u16 {
    none, tab, enter, escape, backspace, del, left, right, up, down, home, end, page_up, page_down, space,
    a, c, v, x, z, y, f, n, o, p, comma, f2, f5, plus, minus,
};
enum class Cursor : u8 { arrow, hand, text, resize_ew, resize_ns, move };
enum class MouseButton : u8 { left = 0, right = 1, middle = 2 };

struct KeyEvent {
    Key key = Key::none;
    bool repeat = false;
};

struct Input {
    Vec2 mouse{-1e6f, -1e6f};
    bool mouse_inside = false;
    bool down[3] = {};
    bool pressed[3] = {};
    bool released[3] = {};
    int clicks = 0;            // 1 = single, 2 = double click (for the left button press)
    Vec2 wheel;                // in "lines"; +y scrolls content up
    bool wheel_precise = false;  // touchpad: wheel is in pixels
    std::string text;          // committed text input
    std::string composition;   // IME pre-edit
    std::vector<KeyEvent> keys;
    bool ctrl = false, shift = false, alt = false, super = false;
    bool focused = true;       // window has keyboard focus
    std::vector<std::string> dropped_files;
    std::string dropped_text;
};

enum class ButtonKind : u8 { primary, secondary, ghost, danger, subtle };

struct Interaction {
    bool hovered = false;
    bool pressed = false;        // mouse went down on it this frame
    bool held = false;           // active and the button is still down
    bool clicked = false;        // released over it
    bool double_clicked = false;
    bool right_clicked = false;
    Vec2 drag;                   // total drag since press (while held)
};

enum class FieldResult : u8 { none, changed, submitted, cancelled };

struct MenuItem {
    std::string label;
    Icon icon = Icon::count_;   // count_ = no icon
    std::string shortcut;
    bool enabled = true;
    bool danger = false;
    bool separator = false;     // draws a divider instead of an item
    bool checked = false;
    std::function<void()> action;
};

struct Toast {
    std::string text;
    Color accent;
    double created = 0;
    double duration = 4.0;
    std::string action_label;
    std::function<void()> action;
};

class Ui {
public:
    Ui(Painter& painter, Theme theme);

    void set_theme(Theme t) { theme_ = std::move(t); }
    const Theme& theme() const { return theme_; }
    const Palette& c() const { return theme_.c; }
    const Typography& type() const { return theme_.t; }
    const Metrics& m() const { return theme_.m; }
    Painter& p() { return painter_; }
    AnimStore& anim() { return anim_; }
    const Input& in() const { return in_; }
    double time() const { return time_; }
    Vec2 size() const { return size_; }

    void begin_frame(const Input& input, Vec2 window_size, float dt);
    void end_frame();

    // Platform requests after end_frame().
    Cursor cursor() const { return cursor_; }
    void set_cursor(Cursor c) { cursor_ = c; }
    bool wants_text_input() const { return focused_text_ != 0; }
    Rect text_input_rect() const { return ime_rect_; }
    bool needs_redraw() const;
    std::function<std::string()> get_clipboard;
    std::function<void(const std::string&)> set_clipboard;

    // Ids
    u64 id(std::string_view s) const;
    u64 id(u64 n) const;
    void push_id(std::string_view s);
    void push_id(u64 n);
    void pop_id();

    // Interaction
    Interaction interact(u64 id, const Rect& r, bool keyboard_focusable = false);
    bool hovering(const Rect& r) const;   // respects overlays and clipping
    bool mouse_in(const Rect& r) const { return r.contains(in_.mouse); }
    u64 active() const { return active_; }
    void focus(u64 id) { focused_ = id; }
    bool is_focused(u64 id) const { return focused_ == id; }
    bool key(Key k) const;                // pressed this frame (including repeats)
    bool key_down_once(Key k) const;      // pressed this frame, no repeat
    bool consume_key(Key k);              // returns true and removes it

    // Overlays: drawn after the main UI, block input underneath (from the next frame).
    void overlay(std::function<void()> draw);
    void block_input(const Rect& r);      // call while drawing an overlay
    bool in_overlay() const { return in_overlay_; }

    // Popups (menus, dropdowns)
    void open_popup(u64 id) { open_popups_[id] = frame_; }
    void close_popup(u64 id) { open_popups_.erase(id); }
    bool popup_open(u64 id) const { return open_popups_.count(id) != 0; }
    void close_all_popups() { open_popups_.clear(); }
    void context_menu(u64 id, Vec2 at, std::vector<MenuItem> items);
    void menu(u64 id, const Rect& anchor, std::vector<MenuItem> items, bool align_right = false);

    // Modal dialogs: begin_modal returns the content rect when open.
    void open_modal(u64 id) { modal_ = id; }
    void close_modal() { modal_ = 0; }
    bool modal_open(u64 id) const { return modal_ == id; }
    bool any_modal() const { return modal_ != 0; }
    std::optional<Rect> modal(u64 id, std::string_view title, Vec2 size, const std::function<void(Rect)>& body);

    void tooltip(u64 id, const Rect& anchor, std::string text);
    void toast(std::string text, Color accent, std::string action_label = {}, std::function<void()> action = {});

    // Widgets
    bool button(u64 id, const Rect& r, std::string_view label, ButtonKind kind = ButtonKind::secondary,
                Icon icon = Icon::count_, bool enabled = true);
    bool icon_button(u64 id, const Rect& r, Icon icon, std::string_view tooltip_text = {}, bool active = false,
                     Color tint = Color::transparent());
    bool toggle(u64 id, const Rect& r, bool& value);
    bool checkbox(u64 id, const Rect& r, bool& value, std::string_view label = {});
    FieldResult text_field(u64 id, const Rect& r, TextEdit& edit, std::string_view placeholder = {},
                           Icon icon = Icon::count_, bool mono = false);
    bool select(u64 id, const Rect& r, int& index, const std::vector<std::string>& options);
    bool segmented(u64 id, const Rect& r, int& index, const std::vector<std::string>& options);
    // Tab strip with an animated underline. `badges` (optional) shows counts.
    bool tabs(u64 id, const Rect& r, int& index, const std::vector<std::string>& labels,
              const std::vector<std::string>& badges = {});
    // Row of pill-shaped filter chips with optional counts; the selection slides.
    bool pills(u64 id, const Rect& r, int& index, const std::vector<std::string>& labels,
               const std::vector<std::string>& counts = {});
    void progress(const Rect& r, float fraction, Color color, Color track, bool stripes = false);
    bool splitter(u64 id, const Rect& r, float& pos, float min, float max, bool vertical_bar);
    void badge(const Rect& r, std::string_view text, Color fg, Color bg);
    float badge_width(std::string_view text);
    void spinner(Vec2 center, float radius, Color color);
    void separator_h(float x0, float x1, float y);

    // Scroll areas. begin returns the scroll offset; draw content translated by it.
    float scroll_begin(u64 id, const Rect& viewport, float content_height);
    void scroll_end(u64 id, const Rect& viewport, float content_height);
    void scroll_to(u64 id, float offset);
    void scroll_into_view(u64 id, float item_top, float item_bottom, float viewport_h);

private:
    struct ScrollState {
        float offset = 0, target = 0;
        double last_activity = -10;
    };
    struct FieldState {
        double blink_start = 0;
        float scroll_x = 0;
    };
    void draw_tooltip();
    void draw_toasts();
    void menu_impl(u64 id, Rect anchor, Vec2 at, std::vector<MenuItem> items, bool align_right, bool at_point);

    Painter& painter_;
    Theme theme_;
    AnimStore anim_;
    Input in_;
    Vec2 size_;
    double time_ = 0;
    u64 frame_ = 0;
    std::vector<u64> id_stack_;
    u64 hot_ = 0, active_ = 0, focused_ = 0, focused_text_ = 0;
    Vec2 press_pos_;
    Cursor cursor_ = Cursor::arrow;
    Rect ime_rect_;
    bool in_overlay_ = false;
    std::vector<std::function<void()>> overlays_;
    std::vector<Rect> blockers_, blockers_prev_;
    std::unordered_map<u64, u64> open_popups_;  // id -> frame opened
    u64 modal_ = 0;
    bool modal_drawn_ = false;
    std::unordered_map<u64, ScrollState> scroll_;
    std::unordered_map<u64, FieldState> fields_;
    // Tooltip
    u64 tip_id_ = 0, tip_candidate_ = 0;
    double tip_since_ = 0;
    Rect tip_anchor_;
    std::string tip_text_;
    std::vector<Toast> toasts_;
    std::vector<KeyEvent> consumed_;
    bool redraw_ = false;
};

}  // namespace mn::ui
