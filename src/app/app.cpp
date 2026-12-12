#include "app/app.hpp"

#include <algorithm>
#include <climits>
#include <format>

#include "base/strings.hpp"
#include "engine/magnet.hpp"

namespace mn::app {

using namespace mn::ui;
using engine::Activity;
using engine::Severity;
using engine::TorrentRow;

App::App(Ui& ui, engine::Client& client, AppOptions opts) : ui_(ui), client_(client), opts_(std::move(opts)) {
    dark_ = opts_.theme == "dark" || (opts_.theme == "system" && opts_.system_dark);
    apply_theme();
}

void App::apply_theme() {
    std::string accent = client_.settings().accent;
    if (accent.empty() || accent == "teal") accent = "green";
    ui_.set_theme(dark_ ? Theme::make_dark(accent) : Theme::make_light(accent));
}

void App::set_system_dark(bool dark) {
    opts_.system_dark = dark;
    bool want = opts_.theme == "dark" || (opts_.theme == "system" && dark);
    if (want != dark_) {
        dark_ = want;
        apply_theme();
    }
}

void App::select(const std::optional<engine::TorrentId>& id) {
    selected_ = id;
    client_.set_focus(id);
}

void App::select_index(int i) {
    snap_ = client_.snapshot();
    auto rows = visible_rows();
    if (i >= 0 && i < static_cast<int>(rows.size())) select(rows[static_cast<size_t>(i)]->id);
}

void App::open_add_dialog(std::string source) {
    add_open_ = true;
    add_source_.set_text(std::move(source));
    add_previewed_for_.clear();
    ui_.open_modal(ui_.id("add-dialog"));
}

void App::open_inputs(const std::vector<std::string>& inputs) {
    for (const auto& in : inputs) {
        if (in == "--activate" || in.empty()) continue;
        open_add_dialog(in);
        break;
    }
}

// ---------------------------------------------------------------------------
// Filtering and sorting
// ---------------------------------------------------------------------------
bool App::matches_filter(const TorrentRow& t, Filter f) const {
    switch (f) {
        case Filter::all: return true;
        case Filter::downloading:
            return t.activity == Activity::downloading || t.activity == Activity::metadata ||
                   t.activity == Activity::checking || (t.activity == Activity::queued && t.progress < 1.f);
        case Filter::seeding: return t.activity == Activity::seeding;
        case Filter::completed: return t.progress >= 1.f;
        case Filter::paused: return t.activity == Activity::paused;
        case Filter::attention:
            return t.health.level >= Severity::warning || t.activity == Activity::error || t.safety_warning;
    }
    return true;
}

std::vector<const TorrentRow*> App::visible_rows() {
    std::vector<const TorrentRow*> out;
    if (!snap_) return out;
    for (const auto& t : snap_->torrents) {
        if (!matches_filter(t, filter_)) continue;
        if (!search_.text.empty() && !icontains(t.name, search_.text)) continue;
        out.push_back(&t);
    }
    auto key = [&](const TorrentRow* t) -> double {
        switch (sort_) {
            case SortKey::queue: return t->queue_position;
            case SortKey::progress: return t->progress;
            case SortKey::down: return t->down_rate;
            case SortKey::up: return t->up_rate;
            case SortKey::eta: return t->eta < 0 ? 1e18 : static_cast<double>(t->eta);
            case SortKey::size: return static_cast<double>(t->size);
            case SortKey::added: return static_cast<double>(t->added_time);
            case SortKey::name: return 0;
        }
        return 0;
    };
    std::stable_sort(out.begin(), out.end(), [&](const TorrentRow* a, const TorrentRow* b) {
        if (sort_ == SortKey::name) return sort_desc_ ? to_lower(a->name) > to_lower(b->name) : to_lower(a->name) < to_lower(b->name);
        return sort_desc_ ? key(a) > key(b) : key(a) < key(b);
    });
    return out;
}

const TorrentRow* App::selected_row() const {
    if (!snap_ || !selected_) return nullptr;
    for (const auto& t : snap_->torrents)
        if (t.id == *selected_) return &t;
    return nullptr;
}

// ---------------------------------------------------------------------------
// Frame
// ---------------------------------------------------------------------------
void App::frame() {
    snap_ = client_.snapshot();
    auto& p = ui_.p();
    const auto& c = ui_.c();
    Rect win{0, 0, ui_.size().x, ui_.size().y};
    p.fill(win, c.bg);

    Rect r = win;
    draw_sidebar(r.cut_left(ui_.m().sidebar_w));
    if (page_ != Page::settings && settings_pending_) apply_settings_edit();  // left Settings mid-edit
    if (page_ == Page::settings) draw_settings(r);
    else if (page_ == Page::feeds) draw_feeds(r);
    else if (page_ == Page::create) draw_create(r);
    else draw_home(r);

    draw_row_menu();
    draw_add_dialog();
    draw_remove_dialog();
    handle_shortcuts();

    const auto& in = ui_.in();
    if (!in.dropped_files.empty()) open_inputs(in.dropped_files);
    if (!in.dropped_text.empty() && engine::looks_like_magnet(in.dropped_text)) open_add_dialog(in.dropped_text);
}

// ---------------------------------------------------------------------------
// Sidebar: quiet navigation and connection status, separated by a hairline.
// ---------------------------------------------------------------------------
void App::draw_sidebar(Rect r) {
    auto& p = ui_.p();
    const auto& c = ui_.c();
    const auto& t = ui_.type();
    p.fill(r, c.surface1);
    p.vline(r.right() - 1, r.y, r.bottom(), c.border);
    Rect in = r.inset({22, 28, 18, 22});

    Rect brand = in.cut_top(30);
    Rect mark = brand.left(26).center_box(26, 26);
    p.fill(mark, c.ink, ui_.m().radius_sm);
    p.icon(Icon::cloud_rain, mark.inset(Insets::all(5)), c.on_ink, 2.f);
    p.text(brand.inset({38, 0, 0, 0}), "Monsoon", TextStyle{25, FontWeight::regular, FontFamily::serif, -0.2f}, c.text);
    in.cut_top(34);

    auto nav = [&](std::string_view id, Icon icon, std::string_view label, bool sel, int count, bool warn, auto on_click) {
        Rect row = in.cut_top(34);
        in.cut_top(2);
        u64 nid = ui_.id(id);
        auto it = ui_.interact(nid, row);
        float hov = ui_.anim().animate(nid ^ 1, it.hovered && !sel ? 1.f : 0.f, 22.f);
        if (sel) p.fill(row, ui_.theme().dark ? c.surface3 : c.surface4.fade(0.7f), ui_.m().radius_sm);
        else if (hov > 0.01f) p.fill(row, c.surface4.fade(hov * 0.45f), ui_.m().radius_sm);
        Color fg = sel ? c.text : Color::mix(c.text_muted, c.text, hov);
        p.icon(icon, {row.x + 10, row.center().y - 8, 16, 16}, fg, 1.8f);
        p.text(row.inset({36, 0, 40, 0}), label, t.body_medium, fg);
        if (count > 0) {
            std::string n = std::to_string(count);
            if (warn) {
                float bw = p.text_width(n, t.caption) + 10;
                Rect b{row.right() - 10 - bw, row.center().y - 9, bw, 18};
                p.fill(b, c.warning.with_alpha(0.16f), ui_.m().radius_sm);
                p.text(b, n, t.caption, c.warning, {HAlign::center});
            } else {
                p.text(row.inset({0, 0, 12, 0}), n, t.small, c.text_faint, {HAlign::right});
            }
        }
        if (it.hovered) ui_.set_cursor(Cursor::hand);
        if (it.clicked) on_click();
    };
    auto count = [&](Filter f) {
        int n = 0;
        if (snap_)
            for (const auto& row : snap_->torrents) n += matches_filter(row, f) ? 1 : 0;
        return n;
    };
    struct F {
        Filter f;
        Icon icon;
        const char* label;
    };
    static const F filters[] = {{Filter::all, Icon::layers, "All torrents"},     {Filter::downloading, Icon::arrow_down, "Downloading"},
                                {Filter::seeding, Icon::seed, "Seeding"},        {Filter::completed, Icon::check_circle, "Completed"},
                                {Filter::paused, Icon::pause, "Paused"},         {Filter::attention, Icon::stethoscope, "Needs attention"}};
    for (const auto& f : filters) {
        bool sel = page_ == Page::torrents && filter_ == f.f;
        nav(std::string("nav-f") + std::to_string(static_cast<int>(f.f)), f.icon, f.label, sel, count(f.f), f.f == Filter::attention, [&] {
            filter_ = f.f;
            page_ = Page::torrents;
        });
    }
    in.cut_top(14);
    p.hline(in.x, in.right(), in.y, c.border);
    in.cut_top(14);
    int feed_problems = 0;
    if (snap_ && snap_->rss)
        for (const auto& f : snap_->rss->feeds) feed_problems += f.enabled && !f.error.empty() ? 1 : 0;
    nav("nav-feeds", Icon::rss, "Feeds", page_ == Page::feeds, feed_problems, true, [&] { page_ = Page::feeds; });
    nav("nav-create", Icon::file_plus, "Create torrent", page_ == Page::create, 0, false, [&] { page_ = Page::create; });
    nav("nav-settings", Icon::sliders, "Settings", page_ == Page::settings, 0, false, [&] { page_ = Page::settings; });

    // Bottom: connection status in words.
    Rect bottom = in.cut_bottom(100);
    p.hline(bottom.x, bottom.right(), bottom.y - 14, c.border);
    if (snap_) {
        const auto& net = snap_->net;
        bool proxy_bad = !net.proxy_error.empty();
        bool ok = net.online && net.listen_ok && net.vpn_ok && !proxy_bad;
        bool open = net.reachability == engine::Reachability::open;
        Color dot = !ok ? c.problem : open ? c.good : net.reachability == engine::Reachability::firewalled ? c.warning : c.text_faint;
        std::string status = !net.online ? "Offline" : !net.vpn_ok ? "VPN down — paused" : !net.listen_ok ? "Port unavailable"
                             : proxy_bad ? "Proxy isn't working" : net.proxy ? "Connected via proxy" : "Connected";
        std::string detail = proxy_bad ? "Check Settings → Privacy"
                             : !ok ? "Resumes automatically"
                             : open ? std::format("Reachable on port {}", net.listen_port)
                             : net.reachability == engine::Reachability::firewalled ? "Others can't reach you"
                                                                                       : "Checking reachability…";
        Rect l1 = bottom.cut_top(22);
        p.fill({l1.x + 1, l1.center().y - 3.5f, 7, 7}, dot, 1);
        p.text(l1.inset({16, 0, 0, 0}), status, t.body_medium, c.text);
        p.text(bottom.cut_top(19).inset({16, 0, 0, 0}), detail, t.small, c.text_muted);
        p.text(bottom.cut_top(19).inset({16, 0, 0, 0}), std::format("{} peers · {} DHT nodes", net.connections, net.dht_nodes + net.dht_nodes_v6), t.small, c.text_faint);
        Rect theme_btn = bottom.cut_top(32);
        if (ui_.icon_button(ui_.id("theme-toggle"), Rect{theme_btn.x + 8, theme_btn.y + 4, 28, 28}, dark_ ? Icon::sun : Icon::moon,
                            dark_ ? "Light appearance" : "Dark appearance")) {
            dark_ = !dark_;
            opts_.theme = dark_ ? "dark" : "light";
            apply_theme();
        }
    }
}

// ---------------------------------------------------------------------------
// Home: headline, live throughput, tabs, list, detail sheet.
// ---------------------------------------------------------------------------
void App::draw_home(Rect r) {
    // The detail sheet takes its own column so it never hides the newest data.
    const TorrentRow* sel = selected_row();
    float sheet_target = sel ? std::clamp(r.w * 0.42f, 440.f, 600.f) : 0.f;
    float sheet_w = ui_.anim().animate(ui_.id("sheet-width"), sheet_target, 18.f);
    Rect sheet_area = r.cut_right(sheet_w);
    Rect content = r.inset({44, 30, 44, 30});
    draw_hero(content.cut_top(246));
    content.cut_top(22);

    Rect bar = content.cut_top(30);
    {
        static const char* titles[] = {"All torrents", "Downloading", "Seeding", "Completed", "Paused", "Needs attention"};
        int n = static_cast<int>(visible_rows().size());
        std::string label = std::format("{}  \u00b7  {}", titles[static_cast<int>(filter_)], n);
        ui_.p().text(bar, label, ui_.type().body_medium, ui_.c().text_muted);
    }
    {
        static const char* sort_names[] = {"Queue order", "Name", "Progress", "Download speed", "Upload speed", "Time left", "Size", "Date added"};
        std::string label = sort_names[static_cast<int>(sort_)];
        float tw = ui_.p().text_width(label, ui_.type().body);
        Rect tr = bar.right_part(tw + 40);
        u64 sid = ui_.id("sort-btn");
        auto it = ui_.interact(sid, tr);
        Color fg = it.hovered ? ui_.c().text : ui_.c().text_muted;
        ui_.p().icon(Icon::sort, {tr.x, tr.center().y - 7, 14, 14}, fg, 1.8f);
        ui_.p().text(tr.inset({20, 0, 0, 0}), label, ui_.type().body, fg);
        ui_.p().icon(Icon::chevron_down, {tr.right() - 14, tr.center().y - 7, 14, 14}, fg, 1.9f);
        if (it.hovered) ui_.set_cursor(Cursor::hand);
        if (it.clicked) ui_.open_popup(ui_.id("sort-menu"));
        std::vector<MenuItem> items;
        for (int k = 0; k < 8; ++k) {
            MenuItem mi;
            mi.label = sort_names[k];
            mi.checked = static_cast<int>(sort_) == k;
            mi.action = [this, k] {
                sort_ = static_cast<SortKey>(k);
                sort_desc_ = k == 3 || k == 4 || k == 6 || k == 7;
            };
            items.push_back(std::move(mi));
        }
        ui_.menu(ui_.id("sort-menu"), tr, std::move(items), true);
    }
    ui_.p().hline(bar.x, bar.right(), bar.bottom(), ui_.c().border);
    content.cut_top(8);
    draw_list(content);

    if (sel && sheet_area.w > 1) draw_sheet(sheet_area, *sel);
}

void App::draw_hero(Rect r) {
    auto& p = ui_.p();
    const auto& c = ui_.c();
    const auto& t = ui_.type();
    int downloading = 0, seeding = 0, attention = 0;
    if (snap_)
        for (const auto& row : snap_->torrents) {
            if (row.activity == Activity::downloading || row.activity == Activity::metadata) ++downloading;
            if (row.activity == Activity::seeding) ++seeding;
            if (matches_filter(row, Filter::attention)) ++attention;
        }
    std::string headline;
    if (!snap_ || snap_->torrents.empty()) headline = "Ready when you are.";
    else if (attention == 1) headline = "One torrent needs you.";
    else if (attention > 1) headline = std::format("{} torrents need you.", attention);
    else if (downloading > 0) headline = "Everything's flowing.";
    else headline = "All caught up.";

    // Actions, top right: [Slow mode] [search] [Add torrent]; icons only when narrow.
    bool compact = r.w < 860;
    Rect top = r.top(40);
    Rect add = top.cut_right(compact ? 40.f : 146.f);
    if (compact) {
        p.fill(add, c.ink, ui_.m().radius_md);
        if (ui_.icon_button(ui_.id("add-c"), add, Icon::plus, "Add torrent (Ctrl+N)", false, c.on_ink)) open_add_dialog({});
    } else if (ui_.button(ui_.id("add"), add, "Add torrent", ButtonKind::primary, Icon::plus)) {
        open_add_dialog({});
    }
    top.cut_right(8);
    u64 search_id = ui_.id("search");
    bool searching = search_open_ || !search_.text.empty() || ui_.is_focused(search_id);
    Rect search_r = top.cut_right(searching ? 240.f : 40.f);
    if (searching) {
        auto res = ui_.text_field(search_id, search_r, search_, "Search", Icon::search);
        if (res == FieldResult::cancelled) {
            search_.set_text({});
            search_open_ = false;
        }
        if (!ui_.is_focused(search_id) && search_.text.empty()) search_open_ = false;
    } else {
        p.stroke_rect(search_r, c.border_strong, ui_.m().radius_md);
        if (ui_.icon_button(ui_.id("search-open"), search_r.inset(Insets::all(1)), Icon::search, "Search (Ctrl+F)")) {
            search_open_ = true;
            ui_.focus(search_id);
        }
    }
    top.cut_right(8);
    bool alt = snap_ && snap_->alt_speed;
    Rect slow = top.cut_right(compact ? 40.f : 118.f);
    {
        u64 sid = ui_.id("slowmode");
        auto it = ui_.interact(sid, slow);
        float h = ui_.anim().animate(sid ^ 3, it.hovered ? 1.f : 0.f, 22.f);
        Color bg = alt ? c.ink : (h > 0 ? c.surface3.fade(h) : Color::transparent());
        Color fg = alt ? c.on_ink : c.text_muted;
        p.fill_border(slow, bg, ui_.m().radius_md, 1, alt ? c.ink : c.border_strong);
        if (compact) {
            p.icon(Icon::gauge, slow.center_box(16, 16), fg, 1.8f);
        } else {
            p.icon(Icon::gauge, {slow.x + 13, slow.center().y - 8, 16, 16}, fg, 1.8f);
            p.text(slow.inset({37, 0, 8, 0}), "Slow mode", t.body_medium, fg);
        }
        if (it.hovered) ui_.set_cursor(Cursor::hand);
        ui_.tooltip(sid, slow, alt ? "Slow mode is on: speeds are capped so the rest of your internet stays snappy."
                                   : "Cap speeds for a while so calls, games and browsing stay snappy.");
        if (it.clicked) client_.set_alt_speed(!alt);
    }

    // Headline + one line of context.
    float controls_w = r.right() - top.right() + 24;
    TextStyle head = t.display;
    if (p.text_width(headline, head) > r.w - controls_w) head.size = 32;
    p.text({r.x, r.y - 2, r.w - controls_w, 52}, headline, head, c.text, {HAlign::left, VAlign::center});
    std::string sub;
    if (snap_ && !snap_->torrents.empty()) {
        std::vector<std::string> parts;
        if (downloading) parts.push_back(std::format("{} downloading", downloading));
        if (seeding) parts.push_back(std::format("{} sharing", seeding));
        if (snap_->alt_speed) parts.push_back("slow mode on");
        if (parts.empty()) parts.push_back("Nothing active right now");
        sub = join(parts, "  ·  ");
    } else {
        sub = "Drop a .torrent file or paste a magnet link anywhere.";
    }
    p.text({r.x, r.y + 52, r.w, 22}, sub, TextStyle{15, FontWeight::regular}, c.text_muted);

    // Live throughput: the number is the headline of the chart.
    Rect live{r.x, r.y + 100, r.w, r.h - 100};
    double down = snap_ ? snap_->down_rate : 0, up = snap_ ? snap_->up_rate : 0;
    std::string rate = format_rate(down);
    auto sp = rate.find(' ');
    std::string num = rate.substr(0, sp), unit = sp == std::string::npos ? "" : rate.substr(sp + 1);
    TextStyle big{40, FontWeight::semibold, FontFamily::sans, -1.0f};
    float nw = p.text_width(num, big);
    p.text({live.x, live.y, nw + 4, 48}, num, big, c.text);
    p.text({live.x + nw + 8, live.y + 13, 140, 28}, unit + " down", TextStyle{15, FontWeight::regular}, c.text_muted);
    std::string up_s = format_rate(up) + " up";
    float uw = p.text_width(up_s, TextStyle{15, FontWeight::regular});
    float ux = live.x + nw + 8 + p.text_width(unit + " down", TextStyle{15, FontWeight::regular}) + 28;
    p.fill({ux, live.y + 24, 8, 2}, c.upload);
    p.text({ux + 14, live.y + 13, uw + 4, 28}, up_s, TextStyle{15, FontWeight::regular}, c.text_muted);

    Rect wave{live.x, live.y + 56, live.w, live.h - 58};
    if (snap_ && !snap_->down_history.empty()) {
        float mx = 1;
        for (float v : snap_->down_history) mx = std::max(mx, v);
        for (float v : snap_->up_history) mx = std::max(mx, v);
        mx *= 1.12f;
        p.wave(wave, snap_->down_history, mx, c.accent, c.accent.with_alpha(ui_.theme().dark ? 0.12f : 0.09f), 1.75f);
        p.wave(wave, snap_->up_history, mx, c.upload, Color::transparent(), 1.25f);
        p.text({wave.right() - 200, wave.y - 2, 200, 16}, format_rate(mx), t.caption, c.text_faint, {HAlign::right});
    }
    p.hline(wave.x, wave.right(), wave.bottom(), c.border_strong);
    p.text({wave.x, wave.bottom() + 4, 120, 14}, "5 min ago", t.caption, c.text_faint);
    p.text({wave.right() - 120, wave.bottom() + 4, 120, 14}, "now", t.caption, c.text_faint, {HAlign::right});
}

// ---------------------------------------------------------------------------
// The list: one sentence, one number, one hairline per torrent.
// ---------------------------------------------------------------------------
float App::card(Rect r) {
    ui_.p().fill_border(r, ui_.c().surface2, ui_.m().radius_xl, 1, ui_.c().border);
    return ui_.m().radius_xl;
}

void App::draw_list(Rect r) {
    auto rows = visible_rows();
    if (rows.empty()) {
        draw_empty(r);
        return;
    }
    float row_h = ui_.m().row_h;
    float content_h = row_h * static_cast<float>(rows.size());
    u64 sid = ui_.id("list-scroll");
    float off = ui_.scroll_begin(sid, r, content_h);
    int first = std::max(0, static_cast<int>(off / row_h) - 1);
    int last = std::min(static_cast<int>(rows.size()), static_cast<int>((off + r.h) / row_h) + 2);
    for (int i = first; i < last; ++i) {
        Rect rr{r.x, r.y + row_h * static_cast<float>(i) - off, r.w, row_h};
        bool sel = selected_ && rows[static_cast<size_t>(i)]->id == *selected_;
        draw_row(*rows[static_cast<size_t>(i)], rr, sel, i + 1 == static_cast<int>(rows.size()));
    }
    ui_.scroll_end(sid, r, content_h);
}

void App::draw_row(const TorrentRow& tr, Rect r, bool selected, bool last) {
    auto& p = ui_.p();
    const auto& c = ui_.c();
    const auto& t = ui_.type();
    u64 rid = ui_.id(tr.id.hex());
    // Visual hover only. The row's own interact() runs after its buttons below:
    // a press must reach a button (the child) before the row (the parent) claims
    // it, or the Pause / More buttons could never be clicked.
    bool hot = ui_.hovering(r) && (ui_.active() == 0 || ui_.active() == rid);
    float hov = ui_.anim().animate(rid ^ 7, hot ? 1.f : 0.f, 20.f);
    if (selected) {
        p.fill(r, ui_.theme().dark ? c.surface2 : c.surface2);
        p.fill({r.x, r.y, 2, r.h}, c.ink);
    } else if (hov > 0.01f) {
        p.fill(r, c.surface2.fade(hov * 0.7f));
    }

    Rect in = r.inset({18, 17, 16, 0});
    Rect right = in.cut_right(200);
    in.cut_right(28);
    status_dot(tr, {in.x + 4, in.y + 11}, 4.f);
    Rect text = in.inset({22, 0, 0, 0});
    p.text(text.top(22), tr.name, TextStyle{15, FontWeight::medium}, c.text, {HAlign::left, VAlign::center, font::Ellipsis::end});
    bool alarm = tr.health.level >= Severity::warning || tr.activity == Activity::error;
    Color sc = alarm ? severity_color(tr.activity == Activity::error ? Severity::problem : tr.health.level) : c.text_muted;
    p.text({text.x, text.y + 25, text.w, 20}, sentence(tr), t.body, sc, {HAlign::left, VAlign::center, font::Ellipsis::end});

    // Right: one clear number and one quiet line (or actions on hover).
    bool done = tr.progress >= 1.f;
    std::string big, small;
    if (tr.activity == Activity::downloading && tr.down_rate > 0) big = format_rate(tr.down_rate);
    else if (tr.activity == Activity::seeding && tr.up_rate > 0) big = format_rate(tr.up_rate);
    else if (tr.activity == Activity::checking) big = format_percent(tr.check_progress, false);
    else big = format_percent(tr.progress, done);
    if (tr.size == 0) small = "size unknown";
    else if (done) small = format_bytes(tr.size);
    else small = std::format("{} of {}", format_percent(tr.progress, false), format_bytes(tr.size));
    if (tr.activity == Activity::seeding) small = std::format("ratio {}  ·  {}", format_ratio(tr.ratio), format_bytes(tr.size));
    bool show_actions = hot || selected;
    float act = ui_.anim().animate(rid ^ 9, show_actions ? 1.f : 0.f, 26.f);
    if (act < 0.99f) {
        p.push_opacity(1.f - act);
        p.text(right.top(22), big, TextStyle{15, FontWeight::semibold}, c.text, {HAlign::right});
        p.text({right.x, right.y + 25, right.w, 20}, small, t.body, c.text_faint, {HAlign::right});
        p.pop_opacity();
    }
    if (act > 0.01f) {
        p.push_opacity(act);
        bool paused = tr.activity == Activity::paused;
        Rect b2{right.right() - 34, right.y + 4, 34, 34};
        Rect b1 = b2.offset(-40, 0);
        if (ui_.icon_button(ui_.id(tr.id.hex() + "pa"), b1, paused ? Icon::play : Icon::pause, paused ? "Resume" : "Pause")) {
            if (paused) client_.resume(tr.id);
            else client_.pause(tr.id);
        }
        if (ui_.icon_button(ui_.id(tr.id.hex() + "mo"), b2, Icon::more, "More")) row_menu(tr, {b2.x, b2.bottom() + 4});
        p.pop_opacity();
    }

    // The row itself takes clicks only after its buttons had their chance.
    auto it = ui_.interact(rid, r);
    if (it.clicked) select(selected_ && *selected_ == tr.id ? std::optional<engine::TorrentId>() : std::optional<engine::TorrentId>(tr.id));
    if (it.double_clicked && on_reveal) on_reveal(tr.save_path);
    if (it.right_clicked) {
        select(tr.id);
        row_menu(tr, ui_.in().mouse);
    }

    // Hairline progress under the sentence.
    float frac = tr.activity == Activity::checking ? tr.check_progress : tr.progress;
    Rect line{text.x, r.bottom() - 15, r.right() - 16 - text.x, 2};
    p.fill(line, ui_.theme().dark ? c.surface4 : c.surface4);
    if (frac > 0.001f) p.fill(line.with_w(std::max(2.f, line.w * frac)), state_color(tr));
    if (!last) p.hline(r.x, r.right(), r.bottom() - 0.5f, c.border);
}

// Opens the torrent menu (row ⋯, sheet ⋯, right-click). Menus are immediate
// mode: draw_row_menu() re-issues it every frame while it stays open.
void App::row_menu(const TorrentRow& t, Vec2 at) {
    ui_.open_popup(ui_.id("row-menu"));
    menu_target_ = t.id;
    menu_at_ = at;
}

void App::draw_row_menu() {
    u64 mid = ui_.id("row-menu");
    const TorrentRow* row = nullptr;
    if (ui_.popup_open(mid) && snap_ && menu_target_)
        for (const auto& r : snap_->torrents)
            if (r.id == *menu_target_) row = &r;
    if (!row) {  // closed, or its torrent is gone
        ui_.close_popup(mid);
        menu_target_.reset();
        return;
    }
    const TorrentRow& t = *row;
    engine::TorrentId id = t.id;
    bool paused = t.activity == Activity::paused;
    std::string path = t.save_path;
    std::vector<MenuItem> items;
    if (paused) items.push_back({"Resume", Icon::play, "Space", true, false, false, false, [this, id] { client_.resume(id); }});
    else items.push_back({"Pause", Icon::pause, "Space", true, false, false, false, [this, id] { client_.pause(id); }});
    items.push_back({"Start now", Icon::zap, {}, true, false, false, false, [this, id] { client_.force_start(id); }});
    items.push_back({{}, Icon::count_, {}, true, false, true});
    items.push_back({"Show in folder", Icon::folder_open, {}, true, false, false, false, [this, path] { if (on_reveal) on_reveal(path); }});
    items.push_back({"Copy magnet link", Icon::link, {}, true, false, false, false, [this, id] {
                         if (ui_.set_clipboard) ui_.set_clipboard("magnet:?xt=urn:btih:" + id.hex());
                         ui_.toast("Magnet link copied", ui_.c().accent);
                     }});
    items.push_back({"Look for more peers", Icon::refresh, {}, true, false, false, false, [this, id] { client_.reannounce(id); }});
    items.push_back({"Verify files", Icon::check_circle, {}, true, false, false, false, [this, id] { client_.recheck(id); }});
    items.push_back({{}, Icon::count_, {}, true, false, true});
    items.push_back({"Remove…", Icon::trash, "Del", true, true, false, false, [this, id] {
                         remove_target_ = id;
                         remove_files_ = false;
                         ui_.open_modal(ui_.id("remove-dialog"));
                     }});
    ui_.context_menu(mid, menu_at_, std::move(items));
}

void App::draw_empty(Rect r) {
    auto& p = ui_.p();
    const auto& c = ui_.c();
    const auto& t = ui_.type();
    Rect box{r.x, r.y + 40, std::min(r.w, 520.f), 200};
    bool searching = !search_.text.empty();
    std::string_view head = searching ? "No matches." : filter_ == Filter::attention ? "Nothing needs you." : filter_ == Filter::all ? "Nothing here yet." : "All quiet.";
    p.text(box.top(44), head, t.heading, c.text);
    std::string_view sub = searching ? "Try a different search."
                           : filter_ == Filter::all ? "Drop a .torrent file or paste a magnet link anywhere."
                           : filter_ == Filter::attention ? "Every torrent is healthy."
                                                          : "No torrents in this view right now.";
    p.text({box.x, box.y + 50, box.w, 22}, sub, TextStyle{15, FontWeight::regular}, c.text_muted);
    if (filter_ == Filter::all && !searching) {
        if (ui_.button(ui_.id("empty-add"), Rect{box.x, box.y + 96, 146, 40}, "Add torrent", ButtonKind::primary, Icon::plus))
            open_add_dialog({});
    }
}

// ---------------------------------------------------------------------------
// Keyboard
// ---------------------------------------------------------------------------
void App::handle_shortcuts() {
    if (ui_.any_modal() || ui_.wants_text_input()) return;
    const auto& in = ui_.in();
    auto rows = visible_rows();
    auto index_of_sel = [&]() -> int {
        if (!selected_) return -1;
        for (size_t i = 0; i < rows.size(); ++i)
            if (rows[i]->id == *selected_) return static_cast<int>(i);
        return -1;
    };
    if (ui_.key(Key::down) && !rows.empty()) select(rows[static_cast<size_t>(std::min(index_of_sel() + 1, static_cast<int>(rows.size()) - 1))]->id);
    if (ui_.key(Key::up) && !rows.empty()) select(rows[static_cast<size_t>(std::max(index_of_sel() - 1, 0))]->id);
    if (const TorrentRow* t = selected_row()) {
        if (ui_.key_down_once(Key::space)) {
            if (t->activity == Activity::paused) client_.resume(t->id);
            else client_.pause(t->id);
        }
        if (ui_.key_down_once(Key::del)) {
            remove_target_ = t->id;
            remove_files_ = in.shift;
            ui_.open_modal(ui_.id("remove-dialog"));
        }
        if (ui_.key_down_once(Key::escape)) select(std::nullopt);
    }
    if (in.ctrl && ui_.key_down_once(Key::v) && ui_.get_clipboard) {
        std::string clip(trim(ui_.get_clipboard()));
        if (engine::looks_like_magnet(clip) || istarts_with(clip, "http")) open_add_dialog(clip);
    }
    if (in.ctrl && ui_.key_down_once(Key::n)) open_add_dialog({});
    if (in.ctrl && ui_.key_down_once(Key::o) && on_open_file) on_open_file();
    if (in.ctrl && ui_.key_down_once(Key::f)) {
        search_open_ = true;
        ui_.focus(ui_.id("search"));
    }
    if (in.ctrl && ui_.key_down_once(Key::comma)) page_ = Page::settings;
    if (ui_.key_down_once(Key::escape) && page_ != Page::torrents && !ui_.wants_text_input()) page_ = Page::torrents;
}

}  // namespace mn::app
