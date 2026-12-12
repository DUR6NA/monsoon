// Feeds page: RSS feeds with their items, and the rules that download from them.
#include <algorithm>
#include <format>
#include <functional>

#include "app/app.hpp"
#include "base/strings.hpp"
#include "engine/rss_manager.hpp"

namespace mn::app {

using namespace mn::ui;

namespace {
std::string ago(i64 then, i64 now) {
    if (then <= 0) return "never";
    i64 d = std::max<i64>(0, now - then);
    if (d < 60) return "just now";
    if (d < 3600) return std::format("{} min ago", d / 60);
    if (d < 86400) return std::format("{} h ago", d / 3600);
    i64 days = d / 86400;
    return days == 1 ? std::string("yesterday") : std::format("{} days ago", days);
}

engine::FeedItem as_item(const engine::RssItemView& v) {
    engine::FeedItem it;
    it.title = v.title;
    it.link = v.link;
    it.guid = v.key;
    it.pub_date = v.pub_date;
    it.size = v.size;
    it.seeders = v.seeders;
    return it;
}

const engine::RssState& empty_state() {
    static const engine::RssState s;
    return s;
}
}  // namespace

void App::draw_feeds(Rect r) {
    auto& p = ui_.p();
    const auto& c = ui_.c();
    const auto& ty = ui_.type();
    const engine::RssState& st = snap_ && snap_->rss ? *snap_->rss : empty_state();

    Rect in = r.inset({36, 30, 36, 24});
    Rect head = in.cut_top(70);
    p.text(head.top(40), "Feeds", ty.heading, c.text);
    p.text({head.x, head.y + 42, head.w, 20}, "Follow RSS feeds. Rules download new episodes and releases as they appear.", ty.body, c.text_muted);
    in.cut_top(6);
    Rect tabs = in.cut_top(34);
    std::vector<std::string> badges = {st.feeds.empty() ? std::string() : std::to_string(st.feeds.size()),
                                       st.rules.empty() ? std::string() : std::to_string(st.rules.size())};
    ui_.tabs(ui_.id("feeds-tabs"), tabs.left(240), feeds_tab_, {"Feeds", "Rules"}, badges);
    in.cut_top(18);
    if (feeds_tab_ == 0) draw_feed_tab(in, st);
    else draw_rules_tab(in, st);
}

void App::draw_feed_tab(Rect in, const engine::RssState& st) {
    auto& p = ui_.p();
    const auto& c = ui_.c();
    const auto& ty = ui_.type();
    i64 now = snap_ ? snap_->unix_time : 0;

    // Left: add field and the feed list.
    Rect left = in.cut_left(272);
    in.cut_left(24);
    Rect add = left.cut_top(36);
    Rect add_b = add.cut_right(64);
    add.cut_right(8);
    auto res = ui_.text_field(ui_.id("feed-url"), add, feed_url_edit_, "Feed address", Icon::rss);
    bool go = ui_.button(ui_.id("feed-add"), add_b, "Add", ButtonKind::primary) || res == FieldResult::submitted;
    std::string url(trim(feed_url_edit_.text));
    if (go && !url.empty()) {
        if (Error e = client_.rss_add_feed(url)) {
            feed_msg_ = e.message();
        } else {
            feed_sel_ = url;
            feed_url_edit_.set_text("");
            feed_msg_.clear();
        }
    }
    if (!feed_msg_.empty()) {
        auto lay = p.layout(feed_msg_, ty.small, left.w, {HAlign::left, VAlign::top, font::Ellipsis::none, font::Wrap::word});
        left.cut_top(8);
        p.draw_layout(*lay, {left.x, left.y}, c.problem);
        left.cut_top(lay->height / p.scale());
    }
    left.cut_top(16);

    if (!st.feeds.empty() && std::none_of(st.feeds.begin(), st.feeds.end(), [&](const auto& f) { return f.url == feed_sel_; }))
        feed_sel_ = st.feeds.front().url;
    for (size_t i = 0; i < st.feeds.size(); ++i) {
        const auto& f = st.feeds[i];
        Rect row = left.cut_top(54);
        left.cut_top(2);
        if (row.y > left.bottom()) break;
        bool sel = f.url == feed_sel_;
        u64 rid = ui_.id(std::format("feed{}", f.url));
        auto it = ui_.interact(rid, row);
        float hov = ui_.anim().animate(rid ^ 1, it.hovered && !sel ? 1.f : 0.f, 22.f);
        if (sel) p.fill(row, ui_.theme().dark ? c.surface3 : c.surface2, ui_.m().radius_md);
        else if (hov > 0.01f) p.fill(row, c.surface3.fade(0.7f * hov), ui_.m().radius_md);
        Vec2 dot{row.x + 14, row.y + 19};
        if (f.refreshing) ui_.spinner(dot, 4.5f, c.accent);
        else p.fill({dot.x - 3.5f, dot.y - 3.5f, 7, 7}, !f.enabled ? c.text_faint : !f.error.empty() ? c.problem : c.good, 1);
        Rect txt = row.inset({30, 8, 10, 8});
        p.text(txt.top(20), f.title, ty.body_medium, f.enabled ? c.text : c.text_muted, {HAlign::left, VAlign::center, font::Ellipsis::end});
        std::string sub = !f.enabled ? "Off" : !f.error.empty() ? "Can't update" : f.refreshing && f.last_refresh == 0 ? "Reading…"
                          : std::format("{} item{} · {}", f.items.size(), f.items.size() == 1 ? "" : "s", ago(f.last_refresh, now));
        p.text({txt.x, txt.y + 21, txt.w, 18}, sub, ty.small, !f.error.empty() && f.enabled ? c.problem : c.text_faint);
        if (it.hovered) ui_.set_cursor(Cursor::hand);
        if (it.clicked) feed_sel_ = f.url;
    }

    // Right: the selected feed.
    Rect panel = in;
    card(panel);
    Rect body = panel.inset({28, 22, 28, 12});
    const engine::RssFeedView* f = nullptr;
    for (const auto& x : st.feeds)
        if (x.url == feed_sel_) f = &x;
    if (!f) {
        Rect e = body.center_box(std::min(body.w, 440.f), 170);
        p.icon(Icon::rss, {e.x, e.y, 28, 28}, c.text_faint, 1.8f);
        p.text({e.x, e.y + 44, e.w, 30}, "No feeds yet", TextStyle{22, FontWeight::regular, FontFamily::serif}, c.text);
        auto lay = p.layout("Paste a feed address on the left. Many sites publish one for new releases, for example "
                            "distrowatch.com/news/torrents.xml for Linux distributions. Then add a rule to download what you want.",
                            ty.body, e.w, {HAlign::left, VAlign::top, font::Ellipsis::none, font::Wrap::word});
        p.draw_layout(*lay, {e.x, e.y + 84}, c.text_muted);
        return;
    }

    // Header: title, status, actions.
    Rect hdr = body.cut_top(58);
    Rect actions = hdr.cut_right(132);
    p.text(hdr.top(30), f->title, TextStyle{22, FontWeight::regular, FontFamily::serif, -0.2f}, c.text, {HAlign::left, VAlign::center, font::Ellipsis::end});
    std::string status = !f->enabled ? "Paused — not checking for new items"
                         : f->refreshing ? "Checking for new items…"
                         : !f->error.empty() ? f->error
                         : std::format("Updated {} · checks every {} min", ago(f->last_refresh, now), f->refresh_minutes);
    p.text({hdr.x, hdr.y + 34, hdr.w, 18}, f->url, ty.small, c.text_faint, {HAlign::left, VAlign::center, font::Ellipsis::middle});
    {
        Rect b = actions.cut_right(34).center_box(32, 32);
        if (ui_.icon_button(ui_.id("feed-del"), b, Icon::trash, "Remove feed")) {
            client_.rss_remove_feed(f->url);
            feed_sel_.clear();
            return;
        }
        actions.cut_right(6);
        Rect t = actions.cut_right(44).center_box(40, 24);
        bool on = f->enabled;
        if (ui_.toggle(ui_.id("feed-on"), t, on)) client_.rss_set_feed_enabled(f->url, on);
        ui_.tooltip(ui_.id("feed-on"), t, on ? "Checking for new items" : "Not checking");
        actions.cut_right(6);
        Rect rb = actions.cut_right(34).center_box(32, 32);
        if (ui_.icon_button(ui_.id("feed-refresh"), rb, Icon::refresh, "Check now")) client_.rss_refresh(f->url);
    }
    body.cut_top(2);
    p.text(body.cut_top(20), status, ty.small, !f->error.empty() && f->enabled ? c.problem : c.text_muted, {HAlign::left, VAlign::center, font::Ellipsis::end});
    body.cut_top(12);
    p.hline(body.x, body.right(), body.y, c.border);

    // Items.
    Rect list = body;
    float row_h = 60;
    float content_h = row_h * static_cast<float>(f->items.size()) + 8;
    u64 sid = ui_.id("feed-items");
    float off = ui_.scroll_begin(sid, list, content_h);
    p.push_clip(list);
    if (f->items.empty())
        p.text({list.x, list.y + 20, list.w, 20}, f->refreshing ? "Reading the feed…" : "This feed has no items right now.", ty.body, c.text_muted);
    for (size_t i = 0; i < f->items.size(); ++i) {
        const auto& item = f->items[i];
        Rect row{list.x, list.y + 4 + row_h * static_cast<float>(i) - off, list.w, row_h};
        if (row.bottom() < list.y || row.y > list.bottom()) continue;
        Rect in_row = row.inset({0, 10, 0, 10});
        Rect act = in_row.cut_right(36);
        in_row.cut_right(10);
        // Right side: state.
        float badge_w = 0;
        if (item.downloaded) {
            p.icon(Icon::check, act.center_box(16, 16), c.good, 2.f);
            ui_.tooltip(ui_.id(std::format("fi-ok{}", i)), act, "Added to your torrents");
        } else {
            if (ui_.icon_button(ui_.id(std::format("fi-dl{}", i)), act.center_box(32, 32), Icon::arrow_down, "Download")) {
                if (Error e = client_.rss_download(f->url, item.key)) feed_msg_ = e.message();
            }
            if (!item.rule.empty()) {
                std::string b = "Rule: " + item.rule;
                badge_w = std::min(ui_.badge_width(b), 180.f);
                Rect br{in_row.right() - badge_w, in_row.y + 1, badge_w, 18};
                ui_.badge(br, b, c.accent, c.accent_soft);
                badge_w += 10;
            }
        }
        p.text({in_row.x, in_row.y, in_row.w - badge_w, 20}, item.title, ty.body_medium, item.downloaded ? c.text_muted : c.text,
               {HAlign::left, VAlign::center, font::Ellipsis::end});
        std::string meta = item.pub_date ? ago(item.pub_date, now) : std::string();
        if (item.size) meta += std::string(meta.empty() ? "" : " · ") + format_bytes(item.size);
        if (item.seeders >= 0) meta += std::format("{}{} seed{}", meta.empty() ? "" : " · ", item.seeders, item.seeders == 1 ? "" : "s");
        if (item.downloaded) meta += std::string(meta.empty() ? "" : " · ") + "added";
        p.text({in_row.x, in_row.y + 22, in_row.w, 18}, meta, ty.small, c.text_faint);
        if (i + 1 < f->items.size()) p.hline(row.x, row.right(), row.bottom(), c.border);
    }
    p.pop_clip();
    ui_.scroll_end(sid, list, content_h);
}

void App::load_rule(const engine::RssRule* rule) {
    rule_edit_ = rule ? *rule : engine::RssRule{};
    rule_sel_ = rule ? rule->name : std::string();
    rule_name_edit_.set_text(rule_edit_.name);
    rule_must_edit_.set_text(rule_edit_.must_contain);
    rule_not_edit_.set_text(rule_edit_.must_not_contain);
    rule_eps_edit_.set_text(rule_edit_.episode_filter);
    rule_path_edit_.set_text(rule_edit_.save_path);
    rule_cat_edit_.set_text(rule_edit_.category);
    rule_msg_.clear();
    rule_loaded_ = true;
}

void App::draw_rules_tab(Rect in, const engine::RssState& st) {
    auto& p = ui_.p();
    const auto& c = ui_.c();
    const auto& ty = ui_.type();
    i64 now = snap_ ? snap_->unix_time : 0;

    // Open the first rule, once the engine has sent them.
    if (!rule_loaded_ && snap_ && snap_->rss) load_rule(st.rules.empty() ? nullptr : &st.rules.front());

    // Left: rules.
    Rect left = in.cut_left(272);
    in.cut_left(24);
    if (ui_.button(ui_.id("rule-new"), left.cut_top(36), "New rule", ButtonKind::secondary, Icon::plus)) load_rule(nullptr);
    left.cut_top(16);
    for (const auto& rule : st.rules) {
        Rect row = left.cut_top(54);
        left.cut_top(2);
        if (row.y > left.bottom()) break;
        bool sel = rule.name == rule_sel_;
        u64 rid = ui_.id("rule" + rule.name);
        auto it = ui_.interact(rid, row);
        float hov = ui_.anim().animate(rid ^ 1, it.hovered && !sel ? 1.f : 0.f, 22.f);
        if (sel) p.fill(row, ui_.theme().dark ? c.surface3 : c.surface2, ui_.m().radius_md);
        else if (hov > 0.01f) p.fill(row, c.surface3.fade(0.7f * hov), ui_.m().radius_md);
        p.fill({row.x + 10.5f, row.y + 15.5f, 7, 7}, rule.enabled ? c.accent : c.text_faint, 1);
        Rect txt = row.inset({30, 8, 10, 8});
        p.text(txt.top(20), rule.name, ty.body_medium, rule.enabled ? c.text : c.text_muted, {HAlign::left, VAlign::center, font::Ellipsis::end});
        std::string sub = !rule.enabled ? "Off" : rule.last_match ? "Last download " + ago(rule.last_match, now) : "Waiting for a match";
        p.text({txt.x, txt.y + 21, txt.w, 18}, sub, ty.small, c.text_faint);
        if (it.hovered) ui_.set_cursor(Cursor::hand);
        if (it.clicked) load_rule(&rule);
    }
    if (st.rules.empty())
        p.text(left.cut_top(40), "Rules pick what to download from your feeds.", ty.small, c.text_faint,
               {HAlign::left, VAlign::top, font::Ellipsis::none, font::Wrap::word});

    // Right: the editor.
    Rect panel = in;
    card(panel);
    Rect view = panel.inset({28, 22, 28, 18});
    u64 scroll_id = ui_.id("rule-scroll");
    float scroll = ui_.scroll_begin(scroll_id, view, rules_content_h_);
    p.push_clip(view.expand(4));
    Rect body{view.x, view.y - scroll, view.w, 1e6f};
    const float top = body.y;
    engine::RssRule& r = rule_edit_;

    p.text(body.cut_top(30), rule_sel_.empty() ? "New rule" : rule_sel_, TextStyle{22, FontWeight::regular, FontFamily::serif, -0.2f}, c.text,
           {HAlign::left, VAlign::center, font::Ellipsis::end});
    body.cut_top(14);

    auto row = [&](std::string_view title, std::string_view desc, float control_w, const std::function<void(Rect)>& control) {
        auto dl = p.layout(desc, ty.small, body.w - control_w - 32, {HAlign::left, VAlign::top, font::Ellipsis::none, font::Wrap::word, 0});
        float h = std::max(56.f, 24 + dl->height / p.scale() + 16);
        Rect rr = body.cut_top(h);
        Rect ctrl = rr.cut_right(control_w);
        p.text(rr.top(22).offset(0, 6), title, ty.body_medium, c.text);
        p.draw_layout(*dl, {rr.x, rr.y + 30}, c.text_muted);
        control(ctrl.center_box(control_w, 36));
        body.cut_top(6);
        p.hline(body.x, body.right(), body.y - 3, c.border);
    };
    auto field = [&](std::string_view id, TextEdit& e, std::string_view ph, std::string& out) {
        return [&, id, ph](Rect cr) {
            if (ui_.text_field(ui_.id(id), cr, e, ph) != FieldResult::none) out = e.text;
        };
    };
    row("Name", "Shown in notices when it downloads something.", 300, field("rule-name", rule_name_edit_, "e.g. Debian releases", r.name));
    row("Look for", "Every word must be in the title. Put | between words to accept either, like 1080p|2160p.", 300,
        field("rule-must", rule_must_edit_, "debian netinst", r.must_contain));
    row("Skip", "Titles containing any of these words are ignored.", 300, field("rule-not", rule_not_edit_, "beta rc", r.must_not_contain));
    row("Episodes", "Optional. 1x01- means season 1 from episode 1 on; 2x means all of season 2; separate with ;.", 300,
        field("rule-eps", rule_eps_edit_, "Any episode", r.episode_filter));
    row("Each episode once", "Skips other releases of an episode it already downloaded, unless it's a PROPER or REPACK.", 44,
        [&](Rect cr) { ui_.toggle(ui_.id("rule-smart"), cr.center_box(40, 24), r.smart_episode); });

    // Feeds: checkboxes; none checked means every feed.
    {
        Rect rr = body.cut_top(30);
        p.text(rr.offset(0, 6), "Feeds", ty.body_medium, c.text);
        p.text({rr.x, rr.y + 6, rr.w, 22}, r.feeds.empty() ? "All feeds" : std::format("{} of {}", r.feeds.size(), st.feeds.size()),
               ty.small, c.text_muted, {HAlign::right});
        body.cut_top(6);
        for (const auto& f : st.feeds) {
            Rect cb = body.cut_top(28);
            bool on = std::find(r.feeds.begin(), r.feeds.end(), f.url) != r.feeds.end();
            if (ui_.checkbox(ui_.id("rule-feed" + f.url), cb.left(std::min(cb.w, 520.f)), on, f.title)) {
                if (on) r.feeds.push_back(f.url);
                else std::erase(r.feeds, f.url);
            }
        }
        if (st.feeds.empty()) p.text(body.cut_top(24), "Add a feed first.", ty.small, c.text_faint);
        body.cut_top(10);
        p.hline(body.x, body.right(), body.y - 3, c.border);
        body.cut_top(4);
    }
    row("Save to", "Leave empty for your download folder.", 320, [&](Rect cr) {
        Rect b = cr.cut_right(88);
        cr.cut_right(8);
        if (ui_.text_field(ui_.id("rule-path"), cr, rule_path_edit_, "Download folder") != FieldResult::none) r.save_path = rule_path_edit_.text;
        if (ui_.button(ui_.id("rule-path-b"), b, "Browse", ButtonKind::secondary) && on_choose_folder)
            on_choose_folder([this](std::string path) {
                if (path.empty()) return;
                rule_edit_.save_path = path;
                rule_path_edit_.set_text(path);
            });
    });
    row("Category", "Optional label for what this rule downloads.", 300, field("rule-cat", rule_cat_edit_, "None", r.category));
    row("Add paused", "Downloads wait for you to press Resume.", 44,
        [&](Rect cr) { ui_.toggle(ui_.id("rule-paused"), cr.center_box(40, 24), r.add_paused); });
    row("Enabled", "Turn the rule off without deleting it.", 44, [&](Rect cr) { ui_.toggle(ui_.id("rule-on"), cr.center_box(40, 24), r.enabled); });

    // What it matches right now.
    std::vector<std::pair<const engine::RssItemView*, const engine::RssFeedView*>> hits;
    int pending = 0;
    bool testable = !trim(r.must_contain).empty() || !trim(r.episode_filter).empty();
    if (testable)
        for (const auto& f : st.feeds)
            for (const auto& item : f.items)
                if (r.matches(as_item(item), f.url)) {
                    hits.emplace_back(&item, &f);
                    if (!item.downloaded) ++pending;
                }

    body.cut_top(16);
    Rect btns = body.cut_top(36);
    if (ui_.button(ui_.id("rule-save"), btns.cut_left(120), "Save rule", ButtonKind::primary)) {
        engine::RssRule out = r;
        out.name = std::string(trim(rule_name_edit_.text));
        if (Error e = client_.rss_set_rule(out, rule_sel_)) {
            rule_msg_ = e.message();
            rule_msg_bad_ = true;
        } else {
            rule_sel_ = out.name;
            rule_msg_ = pending > 0 ? std::format("Saved. {} item{} already in your feeds match{} — download them below, or wait for new ones.",
                                                  pending, pending == 1 ? "" : "s", pending == 1 ? "es" : "")
                                    : "Saved. New matches download as they appear.";
            rule_msg_bad_ = false;
        }
    }
    btns.cut_left(8);
    bool saved = !rule_sel_.empty();
    std::string dl_label = pending > 0 ? std::format("Download {} now", pending) : "Nothing to download";
    if (ui_.button(ui_.id("rule-dl"), btns.cut_left(190), dl_label, ButtonKind::secondary, Icon::arrow_down, saved && pending > 0)) {
        int n = client_.rss_download_matching(rule_sel_);
        rule_msg_ = std::format("Added {} torrent{}.", n, n == 1 ? "" : "s");
        rule_msg_bad_ = false;
    }
    if (saved && ui_.button(ui_.id("rule-del"), btns.cut_right(100), "Delete", ButtonKind::danger)) {
        client_.rss_remove_rule(rule_sel_);
        load_rule(nullptr);
    }
    if (!rule_msg_.empty()) {
        body.cut_top(10);
        auto lay = p.layout(rule_msg_, ty.small, body.w, {HAlign::left, VAlign::top, font::Ellipsis::none, font::Wrap::word});
        p.draw_layout(*lay, {body.x, body.y}, rule_msg_bad_ ? c.problem : c.text_muted);
        body.cut_top(lay->height / p.scale());
    }

    body.cut_top(22);
    p.text(body.cut_top(22), testable ? std::format("Matches in your feeds now ({})", hits.size()) : "Matches in your feeds now", ty.label, c.text_muted);
    body.cut_top(4);
    if (!testable) p.text(body.cut_top(22), "Type some words to look for to see what this rule would take.", ty.small, c.text_faint);
    else if (hits.empty()) p.text(body.cut_top(22), "Nothing yet. The rule keeps watching.", ty.small, c.text_faint);
    for (size_t i = 0; i < hits.size() && i < 8; ++i) {
        const auto& [item, f] = hits[i];
        Rect rr = body.cut_top(40);
        p.text(rr.top(20), item->title, ty.body, item->downloaded ? c.text_muted : c.text, {HAlign::left, VAlign::center, font::Ellipsis::end});
        p.text({rr.x, rr.y + 20, rr.w, 16}, std::format("{} · {}{}", f->title, ago(item->pub_date, now), item->downloaded ? " · added" : ""),
               ty.small, c.text_faint);
    }
    if (hits.size() > 8) p.text(body.cut_top(22), std::format("and {} more", hits.size() - 8), ty.small, c.text_faint);
    body.cut_top(8);

    rules_content_h_ = body.y - top;
    p.pop_clip();
    ui_.scroll_end(scroll_id, view, rules_content_h_);
}

}  // namespace mn::app
