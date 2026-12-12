#include "ui/ui.hpp"

#include <algorithm>
#include <cmath>

namespace mn::ui {

namespace {
constexpr u64 kFnvOffset = 1469598103934665603ull;
constexpr u64 kFnvPrime = 1099511628211ull;
u64 fnv(u64 seed, const void* data, size_t n) {
    const u8* p = static_cast<const u8*>(data);
    u64 h = seed;
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * kFnvPrime;
    return h ? h : 1;
}
constexpr float kPi = 3.14159265f;
}  // namespace

Ui::Ui(Painter& painter, Theme theme) : painter_(painter), theme_(std::move(theme)) {}

// ---------------------------------------------------------------------------
// Frame
// ---------------------------------------------------------------------------
void Ui::begin_frame(const Input& input, Vec2 window_size, float dt) {
    in_ = input;
    size_ = window_size;
    time_ += dt;
    ++frame_;
    anim_.begin_frame(dt);
    blockers_prev_ = std::move(blockers_);
    blockers_.clear();
    overlays_.clear();
    consumed_.clear();
    cursor_ = Cursor::arrow;
    hot_ = 0;
    modal_drawn_ = false;
    redraw_ = false;
    if (!in_.focused) {
        active_ = 0;
    }
}

bool Ui::needs_redraw() const { return redraw_; }

void Ui::end_frame() {
    // Overlays (menus, dropdowns) draw on top of everything else.
    in_overlay_ = true;
    for (size_t i = 0; i < overlays_.size(); ++i) {
        auto fn = std::move(overlays_[i]);
        fn();
    }
    overlays_.clear();
    draw_tooltip();
    draw_toasts();
    in_overlay_ = false;

    bool any_press = in_.pressed[0] || in_.pressed[1];
    if (any_press && !open_popups_.empty()) {
        bool inside = false;
        for (const auto& r : blockers_)
            if (r.contains(in_.mouse)) inside = true;
        if (!inside) {
            for (auto it = open_popups_.begin(); it != open_popups_.end();)
                it = (it->second < frame_) ? open_popups_.erase(it) : std::next(it);
        }
    }
    if (key_down_once(Key::escape)) {
        if (!open_popups_.empty()) open_popups_.clear();
        else if (modal_) modal_ = 0;
        else if (focused_) focused_ = focused_text_ = 0;
    }
    if (in_.pressed[0] && hot_ == 0 && !in_overlay_) {
        // Clicking empty space drops keyboard focus.
        focused_ = 0;
        focused_text_ = 0;
    }
    if (focused_text_ && focused_text_ != focused_) focused_text_ = 0;
    if (in_.released[0] || !in_.down[0]) active_ = 0;
    redraw_ = redraw_ || anim_.active() || active_ != 0 || !toasts_.empty() || focused_text_ != 0 ||
              (tip_candidate_ != 0 && tip_id_ == 0) || !open_popups_.empty();
}

// ---------------------------------------------------------------------------
// Ids
// ---------------------------------------------------------------------------
u64 Ui::id(std::string_view s) const { return fnv(id_stack_.empty() ? kFnvOffset : id_stack_.back(), s.data(), s.size()); }
u64 Ui::id(u64 n) const { return fnv(id_stack_.empty() ? kFnvOffset : id_stack_.back(), &n, sizeof(n)); }
void Ui::push_id(std::string_view s) { id_stack_.push_back(id(s)); }
void Ui::push_id(u64 n) { id_stack_.push_back(id(n)); }
void Ui::pop_id() {
    if (!id_stack_.empty()) id_stack_.pop_back();
}

// ---------------------------------------------------------------------------
// Interaction
// ---------------------------------------------------------------------------
bool Ui::hovering(const Rect& r) const {
    if (!in_.mouse_inside || !r.contains(in_.mouse)) return false;
    if (!painter_.clip_rect().contains(in_.mouse)) return false;
    if (!in_overlay_) {
        if (modal_ != 0) return false;
        for (const auto& b : blockers_prev_)
            if (b.contains(in_.mouse)) return false;
    }
    return true;
}

Interaction Ui::interact(u64 wid, const Rect& r, bool focusable) {
    Interaction it;
    bool over = hovering(r);
    it.hovered = over && (active_ == 0 || active_ == wid);
    if (it.hovered) hot_ = wid;
    if (it.hovered && in_.pressed[0]) {
        active_ = wid;
        press_pos_ = in_.mouse;
        it.pressed = true;
        if (in_.clicks >= 2) it.double_clicked = true;
        if (focusable) focused_ = wid;
    }
    if (active_ == wid) {
        it.held = in_.down[0];
        it.drag = in_.mouse - press_pos_;
        if (in_.released[0]) {
            if (over) it.clicked = true;
            active_ = 0;
        }
    }
    if (over && in_.pressed[1]) it.right_clicked = true;
    if (focusable && focused_ == wid && (key_down_once(Key::enter) || key_down_once(Key::space))) it.clicked = true;
    return it;
}

bool Ui::key(Key k) const {
    for (const auto& e : in_.keys)
        if (e.key == k) {
            for (const auto& c : consumed_)
                if (c.key == k) return false;
            return true;
        }
    return false;
}
bool Ui::key_down_once(Key k) const {
    for (const auto& e : in_.keys)
        if (e.key == k && !e.repeat) {
            for (const auto& c : consumed_)
                if (c.key == k) return false;
            return true;
        }
    return false;
}
bool Ui::consume_key(Key k) {
    if (!key(k)) return false;
    consumed_.push_back({k, false});
    return true;
}

void Ui::overlay(std::function<void()> draw) { overlays_.push_back(std::move(draw)); }
void Ui::block_input(const Rect& r) { blockers_.push_back(r); }

// ---------------------------------------------------------------------------
// Menus
// ---------------------------------------------------------------------------
void Ui::menu(u64 mid, const Rect& anchor, std::vector<MenuItem> items, bool align_right) {
    menu_impl(mid, anchor, {}, std::move(items), align_right, false);
}
void Ui::context_menu(u64 mid, Vec2 at, std::vector<MenuItem> items) {
    menu_impl(mid, {}, at, std::move(items), false, true);
}

void Ui::menu_impl(u64 mid, Rect anchor, Vec2 at, std::vector<MenuItem> items, bool align_right, bool at_point) {
    if (!popup_open(mid)) return;
    overlay([this, mid, anchor, at, items = std::move(items), align_right, at_point]() {
        const auto& t = type();
        float item_h = 32, sep_h = 9, pad = 6;
        float w = 200;
        for (const auto& it : items) {
            if (it.separator) continue;
            float iw = painter_.text_width(it.label, t.body) + 56;
            if (!it.shortcut.empty()) iw += painter_.text_width(it.shortcut, t.small) + 24;
            w = std::max(w, iw);
        }
        w = std::min(w, 380.f);
        float h = pad * 2;
        for (const auto& it : items) h += it.separator ? sep_h : item_h;
        Rect r;
        if (at_point) r = {at.x, at.y, w, h};
        else r = {align_right ? anchor.right() - w : anchor.x, anchor.bottom() + 6, w, h};
        if (r.right() > size_.x - 8) r.x = size_.x - 8 - w;
        if (r.bottom() > size_.y - 8) r.y = at_point ? at.y - h : anchor.y - h - 6;
        r.x = std::max(r.x, 8.f);
        r.y = std::max(r.y, 8.f);
        float appear = anim_.animate_from(id(mid) ^ 0xA11, 0.f, 1.f, 26.f);
        block_input(r);
        painter_.push_opacity(appear);
        Rect rr = r.offset(0, (1 - appear) * -4);
        painter_.fill_border(rr, theme_.dark ? c().surface3 : c().surface2, m().radius_md, 1, c().border_strong);
        float y = rr.y + pad;
        for (size_t k = 0; k < items.size(); ++k) {
            const auto& it = items[k];
            if (it.separator) {
                painter_.hline(rr.x + 8, rr.right() - 8, y + sep_h * 0.5f, c().border);
                y += sep_h;
                continue;
            }
            Rect ir{rr.x + pad, y, rr.w - pad * 2, item_h};
            u64 iid = fnv(mid, &k, sizeof(k));
            auto ia = interact(iid, ir);
            bool hot = ia.hovered && it.enabled;
            if (hot) painter_.fill(ir, it.danger ? c().problem.with_alpha(0.12f) : (theme_.dark ? c().surface4 : c().surface3), m().radius_sm);
            Color fg = !it.enabled ? c().text_faint : it.danger ? c().problem : c().text;
            Rect content = ir.inset({10, 0, 10, 0});
            if (it.icon != Icon::count_) {
                painter_.icon(it.icon, content.left(16).center_box(16, 16), it.danger ? c().problem : (hot ? c().text : c().text_muted), 2.f);
            } else if (it.checked) {
                painter_.icon(Icon::check, content.left(16).center_box(16, 16), c().accent, 2.2f);
            }
            content.cut_left(26);
            if (!it.shortcut.empty()) {
                Rect sc = content.cut_right(painter_.text_width(it.shortcut, t.small) + 4);
                painter_.text(sc, it.shortcut, t.small, c().text_faint, {HAlign::right});
            }
            painter_.text(content, it.label, t.body, fg);
            if (ia.hovered && it.enabled) set_cursor(Cursor::hand);
            if (ia.clicked && it.enabled) {
                close_popup(mid);
                if (it.action) it.action();
            }
            y += item_h;
        }
        painter_.pop_opacity();
    });
}

// ---------------------------------------------------------------------------
// Modal
// ---------------------------------------------------------------------------
std::optional<Rect> Ui::modal(u64 mid, std::string_view title, Vec2 dsize, const std::function<void(Rect)>& body) {
    if (modal_ != mid) return std::nullopt;
    bool prev = in_overlay_;
    in_overlay_ = true;
    float t = anim_.animate_from(mid ^ 0x30DA1, 0.f, 1.f, 22.f);
    Rect screen{0, 0, size_.x, size_.y};
    block_input(screen);
    painter_.fill(screen, c().scrim.fade(t));
    float w = std::min(dsize.x, size_.x - 32), h = std::min(dsize.y, size_.y - 32);
    Rect r = screen.center_box(w, h).offset(0, (1 - t) * 12);
    painter_.push_opacity(t);
    painter_.fill_border(r, c().surface2, m().radius_lg, 1, c().border_strong);
    Rect head = r.top(60);
    painter_.text(head.inset({24, 0, 60, 0}), title, type().title, c().text);
    if (icon_button(mid ^ 0xC105E, head.right_part(56).center_box(32, 32), Icon::x, "Close")) close_modal();
    Rect content = r.inset({24, 60, 24, 20});
    body(content);
    painter_.pop_opacity();
    in_overlay_ = prev;
    modal_drawn_ = true;
    return content;
}

// ---------------------------------------------------------------------------
// Tooltips and toasts
// ---------------------------------------------------------------------------
void Ui::tooltip(u64 tid, const Rect& anchor, std::string text) {
    if (text.empty()) return;
    if (hovering(anchor) && active_ == 0) {
        if (tip_candidate_ != tid) {
            tip_candidate_ = tid;
            tip_since_ = time_;
            tip_id_ = 0;
        }
        if (time_ - tip_since_ > 0.45) tip_id_ = tid;
        tip_anchor_ = anchor;
        tip_text_ = std::move(text);
    } else if (tip_candidate_ == tid) {
        tip_candidate_ = 0;
        tip_id_ = 0;
    }
}

void Ui::draw_tooltip() {
    if (!tip_id_ || tip_id_ != tip_candidate_) return;
    if (!tip_anchor_.contains(in_.mouse)) {
        tip_id_ = tip_candidate_ = 0;
        return;
    }
    const TextStyle& st = type().small;
    float maxw = 320;
    auto lay = painter_.layout(tip_text_, st, maxw, {HAlign::left, VAlign::top, font::Ellipsis::none, font::Wrap::word, 0});
    float w = lay->width / painter_.scale() + 20, h = lay->height / painter_.scale() + 14;
    Rect r{tip_anchor_.center().x - w * 0.5f, tip_anchor_.bottom() + 8, w, h};
    if (r.bottom() > size_.y - 6) r.y = tip_anchor_.y - h - 8;
    r.x = std::clamp(r.x, 6.f, std::max(6.f, size_.x - w - 6));
    float a = anim_.animate_from(tip_id_ ^ 0x7177, 0.f, 1.f, 30.f);
    painter_.push_opacity(a);
    painter_.fill(r, c().ink, m().radius_sm);
    painter_.draw_layout(*lay, {r.x + 10, r.y + 7}, c().on_ink);
    painter_.pop_opacity();
}

void Ui::toast(std::string text, Color accent, std::string action_label, std::function<void()> action) {
    Toast t;
    t.text = std::move(text);
    t.accent = accent;
    t.created = time_;
    t.action_label = std::move(action_label);
    t.action = std::move(action);
    toasts_.push_back(std::move(t));
    if (toasts_.size() > 4) toasts_.erase(toasts_.begin());
}

void Ui::draw_toasts() {
    float y = size_.y - 20;
    for (size_t i = toasts_.size(); i-- > 0;) {
        Toast& t = toasts_[i];
        double age = time_ - t.created;
        float in = std::min(1.f, static_cast<float>(age) * 6.f);
        float out = static_cast<float>(std::clamp((t.duration - age) * 4.0, 0.0, 1.0));
        float a = ease_out_cubic(in) * out;
        const TextStyle& st = type().body;
        float aw = t.action_label.empty() ? 0 : painter_.text_width(t.action_label, type().body_strong) + 24;
        float w = std::min(460.f, painter_.text_width(t.text, st) + 56 + aw);
        Rect r{size_.x - w - 20, y - 48 + (1 - a) * 10, w, 48};
        block_input(r);
        painter_.push_opacity(a);
        painter_.fill_border(r, c().ink, m().radius_md, 1, c().ink);
        painter_.fill({r.x + 14, r.y + 20, 8, 8}, t.accent, 1);
        Rect tr = r.inset({28, 0, 14 + aw, 0});
        painter_.text(tr, t.text, st, c().on_ink);
        if (!t.action_label.empty()) {
            Rect ar = r.inset({0, 8, 10, 8}).right_part(aw);
            auto ia = interact(fnv(0x70A57, &i, sizeof(i)), ar);
            if (ia.hovered) {
                painter_.fill(ar, c().on_ink.with_alpha(0.12f), m().radius_sm);
                set_cursor(Cursor::hand);
            }
            painter_.text(ar, t.action_label, type().body_strong, c().on_ink, {HAlign::center});
            if (ia.clicked) {
                if (t.action) t.action();
                t.duration = 0;
            }
        }
        painter_.pop_opacity();
        y -= 58 * a + 1;
        if (r.contains(in_.mouse)) t.created = std::max(t.created, time_ - t.duration + 1.0);  // hold while hovered
    }
    toasts_.erase(std::remove_if(toasts_.begin(), toasts_.end(), [&](const Toast& t) { return time_ - t.created > t.duration; }),
                  toasts_.end());
}

// ---------------------------------------------------------------------------
// Widgets
// ---------------------------------------------------------------------------
bool Ui::button(u64 bid, const Rect& r, std::string_view label, ButtonKind kind, Icon icon, bool enabled) {
    auto it = enabled ? interact(bid, r, true) : Interaction{};
    float hover = anim_.animate(bid ^ 0x40, it.hovered ? 1.f : 0.f, 20.f);
    float press = anim_.animate(bid ^ 0x41, it.held ? 1.f : 0.f, 30.f);
    Color bg, fg, border = Color::transparent();
    switch (kind) {
        case ButtonKind::primary:
            bg = Color::mix(c().ink, c().ink_hover, hover);
            fg = c().on_ink;
            break;
        case ButtonKind::danger:
            bg = Color::mix(c().problem.with_alpha(0.14f), c().problem.with_alpha(0.24f), hover);
            fg = c().problem;
            break;
        case ButtonKind::secondary:
            bg = Color::mix(c().surface2, c().surface3, hover);
            fg = c().text;
            border = c().border_strong;
            break;
        case ButtonKind::ghost:
            bg = c().surface3.fade(hover);
            fg = Color::mix(c().text_muted, c().text, hover);
            break;
        case ButtonKind::subtle:
            bg = Color::mix(c().accent_soft, c().accent.with_alpha(0.22f), hover);
            fg = c().accent;
            break;
    }
    if (!enabled) {
        bg = bg.fade(0.5f);
        fg = c().text_faint;
    }
    Rect br = r.inset(Insets::all(press * 0.75f));
    float rad = m().radius_md;
    if (border.a > 0) painter_.fill_border(br, bg, rad, 1, border);
    else painter_.fill(br, bg, rad);
    if (is_focused(bid) && enabled) painter_.stroke_rect(br.expand(2), c().focus_ring, rad + 2, 2);
    const TextStyle& st = type().body_medium;
    float tw = label.empty() ? 0 : painter_.text_width(label, st);
    float iw = icon == Icon::count_ ? 0.f : 16.f;
    float gap = (iw > 0 && tw > 0) ? 8.f : 0.f;
    float total = tw + iw + gap;
    float x = br.x + (br.w - total) * 0.5f;
    if (iw > 0) painter_.icon(icon, {x, br.center().y - 8, 16, 16}, fg, 2.1f);
    if (tw > 0) painter_.text({x + iw + gap, br.y, tw + 2, br.h}, label, st, fg);
    if (it.hovered && enabled) set_cursor(Cursor::hand);
    return it.clicked;
}

bool Ui::icon_button(u64 bid, const Rect& r, Icon icon, std::string_view tip, bool active_state, Color tint) {
    auto it = interact(bid, r);
    float hover = anim_.animate(bid ^ 0x50, it.hovered || active_state ? 1.f : 0.f, 22.f);
    if (hover > 0.001f) painter_.fill(r, (active_state ? c().accent_soft : (theme_.dark ? c().surface4 : c().surface3)).fade(std::max(hover, active_state ? 1.f : 0.f)), m().radius_sm);
    Color fg = tint.a > 0 ? tint : (active_state ? c().accent : Color::mix(c().text_muted, c().text, hover));
    float s = std::min(18.f, std::min(r.w, r.h) - 10);
    painter_.icon(icon, r.center_box(s, s), fg, 2.0f);
    if (!tip.empty()) tooltip(bid, r, std::string(tip));
    if (it.hovered) set_cursor(Cursor::hand);
    return it.clicked;
}

bool Ui::toggle(u64 tid, const Rect& r, bool& value) {
    Rect tr = r.center_box(34, 18);
    tr.x = r.x;
    auto it = interact(tid, r, true);
    if (it.clicked) value = !value;
    float on = anim_.animate(tid ^ 0x70, value ? 1.f : 0.f, 18.f);
    float hover = anim_.animate(tid ^ 0x71, it.hovered ? 1.f : 0.f, 20.f);
    Color track = Color::mix(Color::mix(c().border_strong, c().text_faint, hover * 0.5f), c().ink, on);
    painter_.fill(tr, track, m().radius_sm);
    float knob = 12.f + (it.held ? 2.f : 0.f);
    float kx = tr.x + 3 + on * (tr.w - 6 - knob);
    painter_.fill({kx, tr.y + 3, knob, 12}, Color::white(), 1.5f);
    if (is_focused(tid)) painter_.stroke_rect(tr.expand(2), c().focus_ring, m().radius_md, 1.5f);
    if (it.hovered) set_cursor(Cursor::hand);
    return it.clicked;
}

bool Ui::checkbox(u64 cid, const Rect& r, bool& value, std::string_view label) {
    auto it = interact(cid, r, true);
    if (it.clicked) value = !value;
    float on = anim_.animate(cid ^ 0x80, value ? 1.f : 0.f, 24.f);
    Rect box = r.left(18).center_box(18, 18);
    box.x = r.x;
    Color bg = Color::mix(c().surface2, c().ink, on);
    Color br = Color::mix(it.hovered ? c().text_faint : c().border_strong, c().ink, on);
    painter_.fill_border(box, bg, m().radius_sm, 1.f, br);
    if (on > 0.05f) {
        painter_.push_opacity(on);
        painter_.icon(Icon::check, box.inset(Insets::all(2)), c().on_ink, 2.6f);
        painter_.pop_opacity();
    }
    if (!label.empty()) painter_.text(r.inset({28, 0, 0, 0}), label, type().body, c().text);
    if (it.hovered) set_cursor(Cursor::hand);
    return it.clicked;
}

FieldResult Ui::text_field(u64 fid, const Rect& r, TextEdit& edit, std::string_view placeholder, Icon icon, bool mono) {
    FieldResult result = FieldResult::none;
    FieldState& fs = fields_[fid];
    const TextStyle& st = mono ? type().mono : type().body;
    auto it = interact(fid, r, true);
    bool focused = is_focused(fid);
    if (it.hovered) set_cursor(Cursor::text);
    if (focused) focused_text_ = fid;

    Rect inner = r.inset({icon != Icon::count_ ? 34.f : 12.f, 0, 12, 0});
    float scale = painter_.scale();
    // Secret fields lay out one dot (3 UTF-8 bytes) per code point; map offsets both ways.
    auto cps_before = [&](size_t b) {
        size_t n = 0;
        for (size_t i = 0; i < b && i < edit.text.size(); ++i)
            if ((static_cast<unsigned char>(edit.text[i]) & 0xC0) != 0x80) ++n;
        return n;
    };
    auto to_shown = [&](size_t b) { return edit.secret ? cps_before(b) * 3 : b; };
    auto from_shown = [&](size_t b) {
        if (!edit.secret) return b;
        size_t want = b / 3, n = 0, i = 0;
        for (; i < edit.text.size(); ++i)
            if ((static_cast<unsigned char>(edit.text[i]) & 0xC0) != 0x80 && n++ == want) break;
        return i;
    };
    auto shown = [&] {
        if (!edit.secret) return edit.text;
        std::string m;
        for (size_t i = 0, n = cps_before(edit.text.size()); i < n; ++i) m += "•";
        return m;
    };
    auto lay = painter_.layout(shown(), st, 0, {HAlign::left, VAlign::center, font::Ellipsis::none});
    float text_h = painter_.line_height(st);
    float ty = r.y + (r.h - text_h) * 0.5f;
    auto byte_at = [&](float mx) {
        float lx = (mx - inner.x + fs.scroll_x) * scale;
        return from_shown(lay->hit_test(lx, text_h * 0.5f * scale));
    };
    if (it.pressed) {
        fs.blink_start = time_;
        if (it.double_clicked) {
            if (edit.secret) edit.select_all();
            else edit.select_word_at(byte_at(in_.mouse.x));
        }
        else edit.set_caret(byte_at(in_.mouse.x), in_.shift);
    } else if (it.held) {
        edit.set_caret(byte_at(in_.mouse.x), true);
    }

    if (focused) {
        bool changed = false;
        bool word = (in_.ctrl || in_.alt) && !edit.secret;
        auto press = [&](Key k) { return key(k); };
        if (!in_.text.empty() && !in_.ctrl) {
            edit.insert(in_.text);
            changed = true;
        }
        if (press(Key::backspace)) { edit.backspace(word); changed = true; }
        if (press(Key::del)) { edit.del(word); changed = true; }
        if (press(Key::left)) edit.move_left(word, in_.shift);
        if (press(Key::right)) edit.move_right(word, in_.shift);
        if (press(Key::home)) edit.home(in_.shift);
        if (press(Key::end)) edit.end(in_.shift);
        if (in_.ctrl && press(Key::a)) edit.select_all();
        if (in_.ctrl && press(Key::c) && edit.has_selection() && set_clipboard && !edit.secret) set_clipboard(edit.selected_text());
        if (in_.ctrl && press(Key::x) && edit.has_selection() && !edit.secret) {
            if (set_clipboard) set_clipboard(edit.selected_text());
            edit.backspace(false);
            changed = true;
        }
        if (in_.ctrl && press(Key::v) && get_clipboard) {
            edit.insert(get_clipboard());
            changed = true;
        }
        if (in_.ctrl && press(Key::z)) changed |= edit.undo();
        if (in_.ctrl && press(Key::y)) changed |= edit.redo();
        if (key_down_once(Key::enter)) {
            result = FieldResult::submitted;
            consume_key(Key::enter);
        }
        if (key_down_once(Key::escape)) {
            result = FieldResult::cancelled;
            consume_key(Key::escape);
            focused_ = focused_text_ = 0;
        }
        if (changed) {
            fs.blink_start = time_;
            if (result == FieldResult::none) result = FieldResult::changed;
            lay = painter_.layout(shown(), st, 0, {HAlign::left, VAlign::center, font::Ellipsis::none});
        }
        for (Key k : {Key::backspace, Key::del, Key::left, Key::right, Key::home, Key::end, Key::a, Key::c, Key::v, Key::x})
            consume_key(k);
    }

    // Keep the caret visible.
    auto caret = lay->caret_rect(to_shown(edit.caret));
    float caret_x = caret.x / scale;
    if (caret_x - fs.scroll_x > inner.w - 2) fs.scroll_x = caret_x - inner.w + 2;
    if (caret_x - fs.scroll_x < 0) fs.scroll_x = caret_x;
    if (lay->width / scale < inner.w) fs.scroll_x = 0;

    float focus_t = anim_.animate(fid ^ 0x90, focused ? 1.f : 0.f, 22.f);
    float hover_t = anim_.animate(fid ^ 0x91, it.hovered ? 1.f : 0.f, 22.f);
    Color border = Color::mix(Color::mix(c().border_strong, c().text_faint, hover_t * 0.5f), c().ink, focus_t);
    painter_.fill_border(r, theme_.dark ? c().bg : c().surface2, m().radius_md, 1, border);

    if (icon != Icon::count_) painter_.icon(icon, {r.x + 10, r.center().y - 8, 16, 16}, focused ? c().text_muted : c().text_faint, 2.f);

    painter_.push_clip(inner.expand(1));
    float ox = inner.x - fs.scroll_x;
    if (focused && edit.has_selection()) {
        for (auto sr : lay->selection_rects(to_shown(edit.sel_begin()), to_shown(edit.sel_end())))
            painter_.fill({ox + sr.x / scale, ty, sr.w / scale, text_h}, c().accent.with_alpha(0.32f), 2);
    }
    if (edit.text.empty() && in_.composition.empty()) {
        if (!placeholder.empty()) painter_.text({inner.x, r.y, inner.w, r.h}, placeholder, st, c().text_faint);
    } else {
        painter_.draw_layout(*lay, {ox, ty}, c().text);
    }
    if (focused) {
        if (!in_.composition.empty()) {
            float cx = ox + caret_x;
            float cw = painter_.text_width(in_.composition, st);
            painter_.fill({cx, ty, cw, text_h}, theme_.dark ? c().surface3 : c().surface3);
            painter_.text({cx, ty, cw + 4, text_h}, in_.composition, st, c().text);
            painter_.fill({cx, ty + text_h - 1, cw, 1}, c().text_muted);
        }
        double phase = std::fmod(time_ - fs.blink_start, 1.06);
        if (phase < 0.53) painter_.fill({painter_.snap(ox + caret_x), ty + 1, 1.5f, text_h - 2}, c().accent);
        ime_rect_ = {ox + caret_x, ty, 2, text_h};
    }
    painter_.pop_clip();
    return result;
}

bool Ui::select(u64 sid, const Rect& r, int& index, const std::vector<std::string>& options) {
    // A selection made in the popup (deferred) is applied here on the next frame.
    static std::unordered_map<u64, int> pending;
    bool changed = false;
    if (auto pit = pending.find(sid); pit != pending.end()) {
        if (index != pit->second) changed = true;
        index = pit->second;
        pending.erase(pit);
    }
    auto it = interact(sid, r, true);
    float hover = anim_.animate(sid ^ 0xA0, it.hovered || popup_open(sid) ? 1.f : 0.f, 22.f);
    painter_.fill_border(r, Color::mix(c().surface2, c().surface3, hover), m().radius_md, 1, c().border_strong);
    std::string_view cur = index >= 0 && index < static_cast<int>(options.size()) ? std::string_view(options[static_cast<size_t>(index)]) : std::string_view("—");
    painter_.text(r.inset({12, 0, 30, 0}), cur, type().body, c().text);
    painter_.icon(popup_open(sid) ? Icon::chevron_up : Icon::chevron_down, {r.right() - 26, r.center().y - 8, 16, 16}, c().text_muted, 2.f);
    if (it.hovered) set_cursor(Cursor::hand);
    if (it.clicked) {
        if (popup_open(sid)) close_popup(sid);
        else open_popup(sid);
    }
    std::vector<MenuItem> items;
    for (size_t k = 0; k < options.size(); ++k) {
        MenuItem mi;
        mi.label = options[k];
        mi.checked = static_cast<int>(k) == index;
        int sel = static_cast<int>(k);
        mi.action = [sid, sel] { pending[sid] = sel; };
        items.push_back(std::move(mi));
    }
    menu(sid, r, std::move(items));
    if (!changed && !pending.empty()) redraw_ = true;
    return changed;
}

bool Ui::segmented(u64 sid, const Rect& r, int& index, const std::vector<std::string>& options) {
    if (options.empty()) return false;
    painter_.fill_border(r, theme_.dark ? c().bg : c().surface3, m().radius_md, 1, c().border);
    float w = r.w / static_cast<float>(options.size());
    float sel_x = anim_.animate(sid ^ 0xB0, r.x + w * static_cast<float>(index), 22.f);
    painter_.fill_border({sel_x + 2, r.y + 2, w - 4, r.h - 4}, theme_.dark ? c().surface4 : c().surface2, m().radius_sm, 1, c().border_strong);
    bool changed = false;
    for (size_t k = 0; k < options.size(); ++k) {
        Rect cr{r.x + w * static_cast<float>(k), r.y, w, r.h};
        auto it = interact(fnv(sid, &k, sizeof(k)), cr);
        if (it.clicked && index != static_cast<int>(k)) {
            index = static_cast<int>(k);
            changed = true;
        }
        if (it.hovered) set_cursor(Cursor::hand);
        bool sel = index == static_cast<int>(k);
        painter_.text(cr, options[k], sel ? type().body_medium : type().body, sel ? c().text : c().text_muted, {HAlign::center});
    }
    return changed;
}

bool Ui::tabs(u64 tid, const Rect& r, int& index, const std::vector<std::string>& labels, const std::vector<std::string>& badges) {
    const TextStyle& st = type().body_medium;
    float x = r.x;
    bool changed = false;
    float sel_x = 0, sel_w = 0;
    for (size_t k = 0; k < labels.size(); ++k) {
        float lw = painter_.text_width(labels[k], st);
        float bw = (k < badges.size() && !badges[k].empty()) ? badge_width(badges[k]) + 6 : 0;
        Rect tr{x, r.y, lw + bw + 24, r.h};
        auto it = interact(fnv(tid, &k, sizeof(k)), tr);
        if (it.clicked && index != static_cast<int>(k)) {
            index = static_cast<int>(k);
            changed = true;
        }
        bool sel = index == static_cast<int>(k);
        float hover = anim_.animate(fnv(tid, &k, sizeof(k)) ^ 0xC0, it.hovered && !sel ? 1.f : 0.f, 22.f);
        Color fg = sel ? c().text : Color::mix(c().text_muted, c().text, hover);
        painter_.text({tr.x + 12, tr.y, lw + 2, tr.h}, labels[k], st, fg);
        if (bw > 0) {
            float bh = 18;
            Rect brc{tr.x + 12 + lw + 6, tr.center().y - bh * 0.5f, bw - 6, bh};
            badge(brc, badges[k], sel ? c().accent : c().text_muted, sel ? c().accent_soft : c().surface3);
        }
        if (it.hovered) set_cursor(Cursor::hand);
        if (sel) {
            sel_x = tr.x + 10;
            sel_w = tr.w - 20;
        }
        x += tr.w + 2;
    }
    float ax = anim_.animate(tid ^ 0xC1, sel_x, 20.f);
    float aw = anim_.animate(tid ^ 0xC2, sel_w, 20.f);
    painter_.fill({ax, r.bottom() - 2, aw, 2}, c().accent, 1);
    return changed;
}

bool Ui::pills(u64 pid, const Rect& r, int& index, const std::vector<std::string>& labels, const std::vector<std::string>& counts) {
    // Underlined text tabs: the selected label is ink with a 2 px rule beneath it.
    const TextStyle& st = type().body_medium;
    float x = r.x;
    bool changed = false;
    float sel_x = -1, sel_w = 0;
    for (size_t k = 0; k < labels.size(); ++k) {
        float lw = painter_.text_width(labels[k], st);
        float cw = (k < counts.size() && !counts[k].empty()) ? painter_.text_width(counts[k], type().small) + 6 : 0;
        Rect pr{x, r.y, lw + cw, r.h};
        u64 kid = fnv(pid, &k, sizeof(k));
        auto it = interact(kid, pr.expand(4));
        bool sel = index == static_cast<int>(k);
        float hov = anim_.animate(kid ^ 0xD3, it.hovered && !sel ? 1.f : 0.f, 22.f);
        Color fg = sel ? c().text : Color::mix(c().text_muted, c().text, hov);
        painter_.text({pr.x, pr.y, lw + 2, pr.h}, labels[k], st, fg);
        if (cw > 0) painter_.text({pr.x + lw + 6, pr.y, cw, pr.h}, counts[k], type().small, c().text_faint);
        if (it.hovered) set_cursor(Cursor::hand);
        if (it.clicked && !sel) {
            index = static_cast<int>(k);
            changed = true;
        }
        if (sel) {
            sel_x = pr.x;
            sel_w = pr.w;
        }
        x += pr.w + 26;
    }
    if (sel_x >= 0) {
        float ax = anim_.animate(pid ^ 0xD1, sel_x, 20.f);
        float aw = anim_.animate(pid ^ 0xD2, sel_w, 20.f);
        painter_.fill({ax, r.bottom() - 2, aw, 2}, c().ink);
    }
    return changed;
}

void Ui::progress(const Rect& r, float f, Color color, Color track, bool stripes) {
    f = std::clamp(f, 0.f, 1.f);
    (void)stripes;
    painter_.fill(r, track, 0.5f);
    if (f <= 0) return;
    painter_.fill(r.with_w(std::max(1.f, r.w * f)), color, 0.5f);
}

bool Ui::splitter(u64 sid, const Rect& r, float& pos, float min, float max, bool vertical_bar) {
    auto it = interact(sid, r);
    static std::unordered_map<u64, float> start;
    if (it.pressed) start[sid] = pos;
    bool changed = false;
    if (it.held) {
        float np = start[sid] + (vertical_bar ? it.drag.x : it.drag.y);
        np = std::clamp(np, min, std::max(min, max));
        changed = np != pos;
        pos = np;
    }
    if (it.hovered || it.held) {
        set_cursor(vertical_bar ? Cursor::resize_ew : Cursor::resize_ns);
        float a = it.held ? 1.f : 0.6f;
        if (vertical_bar) painter_.fill({r.center().x - 1, r.y, 2, r.h}, c().accent.fade(a));
        else painter_.fill({r.x, r.center().y - 1, r.w, 2}, c().accent.fade(a));
    }
    return changed;
}

float Ui::badge_width(std::string_view text) { return painter_.text_width(text, type().caption) + 12; }

void Ui::badge(const Rect& r, std::string_view text, Color fg, Color bg) {
    painter_.fill(r, bg, m().radius_sm);
    painter_.text(r, text, type().caption, fg, {HAlign::center});
}

void Ui::spinner(Vec2 center, float radius, Color color) {
    float t = static_cast<float>(time_);
    float a0 = t * 4.2f;
    float sweep = 1.2f + 0.8f * std::sin(t * 2.1f);
    painter_.arc(center, radius, a0, a0 + sweep * kPi * 0.5f, 2.f, color);
    redraw_ = true;
}

void Ui::separator_h(float x0, float x1, float y) { painter_.hline(x0, x1, y, c().border); }

// ---------------------------------------------------------------------------
// Scrolling
// ---------------------------------------------------------------------------
float Ui::scroll_begin(u64 sid, const Rect& vp, float content_h) {
    ScrollState& s = scroll_[sid];
    float max_off = std::max(0.f, content_h - vp.h);
    if (hovering(vp) && (in_.wheel.y != 0)) {
        float delta = in_.wheel_precise ? in_.wheel.y : in_.wheel.y * 72.f;
        s.target -= delta;
        s.last_activity = time_;
    }
    s.target = std::clamp(s.target, 0.f, max_off);
    s.offset = approach(s.offset, s.target, 22.f, anim_.dt());
    if (std::fabs(s.offset - s.target) > 0.2f) redraw_ = true;
    else s.offset = s.target;
    s.offset = std::clamp(s.offset, 0.f, max_off);
    painter_.push_clip(vp);
    return s.offset;
}

void Ui::scroll_end(u64 sid, const Rect& vp, float content_h) {
    painter_.pop_clip();
    ScrollState& s = scroll_[sid];
    if (content_h <= vp.h + 0.5f) return;
    float max_off = content_h - vp.h;
    float thumb_h = std::max(28.f, vp.h * vp.h / content_h);
    float thumb_y = vp.y + (vp.h - thumb_h) * (s.offset / max_off);
    Rect track{vp.right() - 10, vp.y, 10, vp.h};
    Rect thumb{vp.right() - 8, thumb_y + 2, 6, thumb_h - 4};
    u64 tid = sid ^ 0x5C011;
    auto it = interact(tid, track);
    static std::unordered_map<u64, float> drag_start;
    if (it.pressed) {
        if (!thumb.expand(2).contains(in_.mouse)) {
            // Jump: center the thumb on the click.
            s.target = std::clamp((in_.mouse.y - vp.y - thumb_h * 0.5f) / (vp.h - thumb_h) * max_off, 0.f, max_off);
        }
        drag_start[tid] = s.target;
    }
    if (it.held) {
        s.target = std::clamp(drag_start[tid] + it.drag.y * (max_off / std::max(1.f, vp.h - thumb_h)), 0.f, max_off);
        s.offset = s.target;
        s.last_activity = time_;
    }
    bool show = hovering(vp) || it.held || time_ - s.last_activity < 1.2;
    float vis = anim_.animate(tid ^ 1, show ? 1.f : 0.f, 10.f);
    float wide = anim_.animate(tid ^ 2, it.hovered || it.held ? 1.f : 0.f, 20.f);
    if (vis > 0.01f) {
        Rect th = thumb;
        th.x -= wide * 2;
        th.w += wide * 2;
        painter_.fill(th, c().text_faint.fade(vis * (0.45f + 0.35f * wide)), 1.f);
    }
}

void Ui::scroll_to(u64 sid, float offset) {
    ScrollState& s = scroll_[sid];
    s.target = std::max(0.f, offset);
    s.last_activity = time_;
}

void Ui::scroll_into_view(u64 sid, float top, float bottom, float vh) {
    ScrollState& s = scroll_[sid];
    if (top < s.target) s.target = top;
    else if (bottom > s.target + vh) s.target = bottom - vh;
}

}  // namespace mn::ui
