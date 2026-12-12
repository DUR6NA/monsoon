// The detail sheet: a full-height panel on the right that reads like a short
// document — status, name, a few plain sentences, then the details.
#include <algorithm>
#include <format>

#include "app/app.hpp"
#include "base/strings.hpp"

namespace mn::app {

using namespace mn::ui;
using engine::Activity;
using engine::Severity;
using engine::TorrentRow;

void App::draw_sheet(Rect area, const TorrentRow& t) {
    auto& p = ui_.p();
    const auto& c = ui_.c();
    const auto& ty = ui_.type();
    const engine::TorrentDetail* d = (snap_ && snap_->focus && snap_->focus->id == t.id) ? &*snap_->focus : nullptr;

    // The column animates open (its width); content is laid out at full width
    // and clipped, so text doesn't reflow while it slides. No block_input():
    // the sheet is not an overlay, so a blocker would also swallow the input of
    // its own widgets (nothing is drawn underneath it).
    Rect sheet{area.x, area.y, std::max(area.w, 440.f), area.h};
    p.push_clip(area);
    p.push_opacity(1.f);
    p.fill(sheet, c.surface2);
    p.vline(sheet.x, sheet.y, sheet.bottom(), c.border_strong);
    Rect in = sheet.inset({36, 26, 36, 0});

    // Top bar: status label + quiet actions.
    Rect bar = in.cut_top(34);
    Rect close = bar.cut_right(34);
    if (ui_.icon_button(ui_.id("sheet-close"), close, Icon::x, "Close (Esc)")) {
        select(std::nullopt);
        p.pop_opacity();
        p.pop_clip();
        return;
    }
    Rect more = bar.cut_right(34);
    if (ui_.icon_button(ui_.id("sheet-more"), more, Icon::more, "More")) row_menu(t, {more.x, more.bottom() + 4});
    Rect folder = bar.cut_right(34);
    if (ui_.icon_button(ui_.id("sheet-folder"), folder, Icon::folder_open, "Show in folder") && on_reveal) on_reveal(t.save_path);
    bool paused = t.activity == Activity::paused;
    Rect pause = bar.cut_right(34);
    if (ui_.icon_button(ui_.id("sheet-pause"), pause, paused ? Icon::play : Icon::pause, paused ? "Resume" : "Pause")) {
        if (paused) client_.resume(t.id);
        else client_.pause(t.id);
    }
    std::string label = engine::activity_label(t.activity);
    for (auto& ch : label) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    if (t.activity == Activity::downloading || t.activity == Activity::paused) label += "  ·  " + format_percent(t.progress, false);
    Color lc = state_color(t);
    p.fill({bar.x, bar.center().y - 3.5f, 7, 7}, lc, 1);
    p.text(bar.inset({16, 0, 0, 0}), label, TextStyle{11.5f, FontWeight::semibold, FontFamily::sans, 0.8f}, c.text_muted);
    in.cut_top(20);

    // Name, in the display serif.
    auto name = p.layout(t.name, TextStyle{30, FontWeight::regular, FontFamily::serif, -0.4f}, in.w,
                         {HAlign::left, VAlign::top, font::Ellipsis::end, font::Wrap::word, 3});
    p.draw_layout(*name, {in.x, in.y}, c.text);
    in.cut_top(name->height / p.scale() + 14);

    // The story in plain sentences.
    TextStyle story{15, FontWeight::regular};
    auto lay = p.layout(narrative(t), story, in.w, {HAlign::left, VAlign::top, font::Ellipsis::end, font::Wrap::word, 6});
    Color story_c = t.health.level >= Severity::warning ? c.text : c.text_muted;
    p.draw_layout(*lay, {in.x, in.y}, story_c);
    in.cut_top(lay->height / p.scale() + 16);
    const engine::Finding* top = t.health.findings.empty() ? nullptr : &t.health.findings.front();
    if (top && top->fix != engine::FixKind::none && !top->fix_label.empty() &&
        (t.health.level >= Severity::warning || top->impact >= 100)) {
        float bw = p.text_width(top->fix_label, ty.body_medium) + 34;
        if (ui_.button(ui_.id("sheet-fix") ^ std::hash<std::string>()(t.id.hex()), in.cut_top(38).left(bw), top->fix_label, ButtonKind::primary))
            fix(*top, &t);
        in.cut_top(18);
    } else {
        in.cut_top(4);
    }

    // Tabs
    std::vector<std::string> labels = {"Overview", "Health", "Peers", "Trackers", "Files"};
    std::vector<std::string> counts(5);
    if (d) {
        counts[2] = std::to_string(d->peers.size());
        counts[3] = std::to_string(d->trackers.size());
        counts[4] = std::to_string(d->files.size());
    }
    int tab = static_cast<int>(tab_);
    Rect tabs_r = in.cut_top(32);
    ui_.pills(ui_.id("sheet-tabs"), tabs_r, tab, labels, counts);
    tab_ = static_cast<InspectorTab>(tab);
    p.hline(sheet.x, sheet.right(), tabs_r.bottom(), c.border);

    Rect body{sheet.x, tabs_r.bottom() + 1, sheet.w, sheet.bottom() - tabs_r.bottom() - 1};
    switch (tab_) {
        case InspectorTab::overview: draw_overview(body, t, d); break;
        case InspectorTab::health: draw_health(body, t, d); break;
        case InspectorTab::peers: draw_peers(body, d); break;
        case InspectorTab::trackers: draw_trackers(body, t, d); break;
        case InspectorTab::files: draw_files(body, t, d); break;
    }
    p.pop_opacity();
    p.pop_clip();
}

void App::draw_overview(Rect r, const TorrentRow& t, const engine::TorrentDetail* d) {
    auto& p = ui_.p();
    const auto& c = ui_.c();
    const auto& ty = ui_.type();
    float content_h = 640;
    u64 sid = ui_.id("ov-scroll");
    float off = ui_.scroll_begin(sid, r, content_h);
    Rect in{r.x + 36, r.y + 24 - off, r.w - 72, content_h};

    // Figures: four across, or 2×2 in a narrow column.
    bool dl = t.activity == Activity::downloading;
    std::pair<std::string, std::string> figs4[] = {
        {dl ? "download speed" : "upload speed", format_rate(dl ? t.down_rate : t.up_rate)},
        {"downloaded", format_bytes(t.downloaded_total)},
        {"uploaded", format_bytes(t.uploaded_total)},
        {dl ? "time left" : "ratio", dl ? (t.eta >= 0 ? format_duration(t.eta) : std::string("—")) : format_ratio(t.ratio)}};
    int cols = in.w >= 480 ? 4 : 2;
    float fw = in.w / static_cast<float>(cols);
    int rows = 4 / cols;
    Rect figs = in.cut_top(56.f * static_cast<float>(rows));
    for (int i = 0; i < 4; ++i)
        figure({figs.x + fw * static_cast<float>(i % cols), figs.y + 56.f * static_cast<float>(i / cols), fw - 12, 50},
               figs4[i].first, figs4[i].second);
    in.cut_top(20);

    // Speed, last five minutes.
    Rect ch = in.cut_top(120);
    if (d && !d->down_history.empty()) {
        float mx = 1;
        for (float v : d->down_history) mx = std::max(mx, v);
        for (float v : d->up_history) mx = std::max(mx, v);
        mx *= 1.15f;
        p.wave(ch, d->down_history, mx, c.accent, c.accent.with_alpha(ui_.theme().dark ? 0.12f : 0.09f), 1.75f);
        p.wave(ch, d->up_history, mx, c.upload, Color::transparent(), 1.25f);
        p.text({ch.right() - 140, ch.y - 2, 140, 16}, format_rate(mx), ty.caption, c.text_faint, {HAlign::right});
    }
    p.hline(ch.x, ch.right(), ch.bottom(), c.border_strong);
    p.text({ch.x, ch.bottom() + 4, 100, 14}, "5 min ago", ty.caption, c.text_faint);
    p.text({ch.right() - 100, ch.bottom() + 4, 100, 14}, "now", ty.caption, c.text_faint, {HAlign::right});
    in.cut_top(34);

    // Pieces
    Rect ph = in.cut_top(20);
    p.text(ph, "Pieces", ty.body_strong, c.text);
    if (d) p.text(ph, std::format("{} of {}  ·  {} each", d->pieces_have, d->num_pieces, format_bytes(d->piece_length)), ty.small, c.text_faint, {HAlign::right});
    in.cut_top(8);
    piece_map(in.cut_top(16), d ? d->piece_map : std::vector<engine::PieceState>{});
    in.cut_top(8);
    Rect leg = in.cut_top(16);
    auto key = [&](Color col, std::string_view label) {
        p.fill({leg.x, leg.center().y - 4, 8, 8}, col, 1);
        float w = p.text_width(label, ty.small);
        p.text({leg.x + 13, leg.y, w + 4, leg.h}, label, ty.small, c.text_faint);
        leg.cut_left(w + 30);
    };
    key(c.piece_have, "have");
    key(c.piece_partial, "in progress");
    key(c.border_strong, "missing");
    key(c.piece_unavailable, "nobody has it");
    in.cut_top(28);

    // Details as a two-column list.
    auto line = [&](std::string_view k, std::string_view v, bool mono = false) {
        Rect lr = in.cut_top(30);
        p.hline(lr.x, lr.right(), lr.y, c.border);
        p.text(lr.left(130), k, ty.body, c.text_faint);
        p.text(lr.inset({130, 0, 0, 0}), v, mono ? ty.mono : ty.body, c.text, {HAlign::left, VAlign::center, font::Ellipsis::middle});
    };
    line("Size", t.size ? format_bytes(t.size) : "—");
    std::string swarm = t.swarm_seeds >= 0 ? std::format("{} seeds, {} downloading", t.swarm_seeds, std::max(0, t.swarm_peers)) : std::string("—");
    line("Swarm", swarm);
    line("Saved to", t.save_path);
    line("Added", t.added_time && snap_ ? std::format("{} ago", format_duration(snap_->unix_time - t.added_time)) : "—");
    if (d) line("Info hash", d->info_hash_v1.empty() ? d->info_hash_v2 : d->info_hash_v1, true);
    ui_.scroll_end(sid, r, content_h);
}

void App::draw_health(Rect r, const TorrentRow& t, const engine::TorrentDetail* d) {
    auto& p = ui_.p();
    const auto& c = ui_.c();
    const auto& ty = ui_.type();
    const auto& h = t.health;
    float content_h = 300 + 130.f * static_cast<float>(h.findings.size()) + 240 + (d ? 60.f * static_cast<float>(d->safety.size()) : 0.f);
    u64 sid = ui_.id("health-scroll");
    float off = ui_.scroll_begin(sid, r, content_h);
    Rect in{r.x + 36, r.y + 24 - off, r.w - 72, content_h};

    p.text(in.cut_top(20), "WHERE THE SPEED GOES", TextStyle{11.5f, FontWeight::semibold, FontFamily::sans, 0.8f}, c.text_faint);
    in.cut_top(10);
    funnel(in.cut_top(162), h);
    in.cut_top(16);

    if (!h.findings.empty()) {
        p.text(in.cut_top(20), "FINDINGS", TextStyle{11.5f, FontWeight::semibold, FontFamily::sans, 0.8f}, c.text_faint);
        in.cut_top(6);
    }
    int k = 0;
    for (const auto& f : h.findings) {
        Color sc = severity_color(f.severity);
        auto dl = p.layout(f.detail, ty.body, in.w - 20, {HAlign::left, VAlign::top, font::Ellipsis::none, font::Wrap::word, 0});
        bool has_fix = f.fix != engine::FixKind::none && !f.fix_label.empty();
        float hgt = 18 + 24 + dl->height / p.scale() + (has_fix ? 50 : 16);
        Rect fr = in.cut_top(hgt);
        p.hline(fr.x, fr.right(), fr.y, c.border);
        p.fill({fr.x, fr.y + 22, 7, 7}, sc, 1);
        Rect fi = fr.inset({20, 14, 0, 12});
        p.text(fi.cut_top(24), f.title, ty.body_strong, c.text);
        p.draw_layout(*dl, {fi.x, fi.y + 2}, c.text_muted);
        if (has_fix) {
            float bw = p.text_width(f.fix_label, ty.body_medium) + 32;
            if (ui_.button(ui_.id(std::format("finding{}{}", k, t.id.hex())), Rect{fi.x, fi.bottom() - 34, bw, 34}, f.fix_label,
                           f.severity >= Severity::warning ? ButtonKind::primary : ButtonKind::secondary))
                fix(f, &t);
        }
        ++k;
    }

    // What's fine: reassurance matters as much as alarms.
    std::vector<std::string> ok;
    auto has = [&](std::string_view id) {
        for (const auto& f : h.findings)
            if (f.id == id) return true;
        return false;
    };
    if (snap_) {
        if (!has("trackers-down") && !has("no-sources")) ok.push_back("Trackers are responding");
        if (snap_->net.dht_nodes > 0 && !has("dht-unreachable")) ok.push_back(std::format("DHT is healthy ({} nodes)", snap_->net.dht_nodes));
        if (snap_->net.reachability == engine::Reachability::open && !has("firewalled")) ok.push_back("Other peers can reach you");
        if (!has("disk-slow") && !has("disk-space")) ok.push_back("Your disk is keeping up");
        if (!has("download-cap") && !has("alt-speed")) ok.push_back("No speed limit is in the way");
        if (!has("no-seeds") && !has("seed-not-connected") && t.activity == Activity::downloading) ok.push_back("Every piece is available");
    }
    if (!ok.empty()) {
        in.cut_top(18);
        p.text(in.cut_top(20), "LOOKS GOOD", TextStyle{11.5f, FontWeight::semibold, FontFamily::sans, 0.8f}, c.text_faint);
        in.cut_top(4);
        for (const auto& s : ok) {
            Rect lr = in.cut_top(28);
            p.icon(Icon::check, {lr.x, lr.center().y - 7, 14, 14}, c.good, 2.2f);
            p.text(lr.inset({22, 0, 0, 0}), s, ty.body, c.text_muted);
        }
    }
    if (d && !d->safety.empty()) {
        in.cut_top(18);
        p.text(in.cut_top(20), "SAFETY", TextStyle{11.5f, FontWeight::semibold, FontFamily::sans, 0.8f}, c.text_faint);
        for (const auto& n : d->safety) {
            Rect lr = in.cut_top(52);
            p.fill({lr.x, lr.y + 9, 7, 7}, severity_color(n.severity), 1);
            p.text({lr.x + 20, lr.y, lr.w - 20, 24}, n.title, ty.body_strong, c.text);
            p.text({lr.x + 20, lr.y + 24, lr.w - 20, 20}, n.detail, ty.small, c.text_muted, {HAlign::left, VAlign::center, font::Ellipsis::end});
        }
    }
    ui_.scroll_end(sid, r, content_h);
}

void App::draw_peers(Rect r, const engine::TorrentDetail* d) {
    auto& p = ui_.p();
    const auto& c = ui_.c();
    const auto& ty = ui_.type();
    if (!d || d->peers.empty()) {
        p.text(Rect{r.x + 36, r.y + 24, r.w - 72, 24}, "Not connected to anyone yet.", ty.body, c.text_muted);
        return;
    }
    float row_h = 56;
    float content_h = row_h * static_cast<float>(d->peers.size()) + 16;
    u64 sid = ui_.id("peers-scroll");
    float off = ui_.scroll_begin(sid, r, content_h);
    for (size_t i = 0; i < d->peers.size(); ++i) {
        const auto& pr = d->peers[i];
        Rect row{r.x + 36, r.y + 8 + row_h * static_cast<float>(i) - off, r.w - 72, row_h};
        if (row.bottom() < r.y || row.y > r.bottom()) continue;
        Rect in = row.inset({0, 9, 0, 9});
        Rect rates = in.cut_right(100);
        p.text(in.top(20), pr.client, ty.body_medium, c.text, {HAlign::left, VAlign::center, font::Ellipsis::end});
        std::string meta = pr.state + "  ·  " + pr.source + (pr.utp ? "  ·  uTP" : "") + (pr.encrypted ? "  ·  encrypted" : "");
        Color sc = pr.down_rate > 512 ? c.text : c.text_faint;
        p.text(in.bottom_part(18), meta, ty.small, sc, {HAlign::left, VAlign::center, font::Ellipsis::end});
        if (pr.down_rate > 0) p.text(rates.top(20), format_rate(pr.down_rate), ty.body_strong, c.text, {HAlign::right});
        if (pr.up_rate > 0) p.text(rates.bottom_part(18), "↑ " + format_rate(pr.up_rate), ty.small, c.text_muted, {HAlign::right});
        if (pr.down_rate <= 0 && pr.up_rate <= 0) p.text(rates.top(20), format_percent(pr.progress, pr.seed), ty.small, c.text_faint, {HAlign::right});
        p.hline(row.x, row.right(), row.bottom(), c.border);
    }
    ui_.scroll_end(sid, r, content_h);
}

void App::draw_trackers(Rect r, const TorrentRow& t, const engine::TorrentDetail* d) {
    auto& p = ui_.p();
    const auto& c = ui_.c();
    const auto& ty = ui_.type();
    Rect in = r.inset({36, 20, 36, 20});
    Rect bar = in.cut_top(34);
    if (ui_.button(ui_.id("tr-reannounce"), bar.cut_left(160), "Ask for more peers", ButtonKind::secondary, Icon::refresh)) {
        client_.reannounce(t.id);
        ui_.toast("Asking every tracker for more peers…", c.accent);
    }
    bar.cut_left(8);
    if (!t.is_private && ui_.button(ui_.id("tr-boost"), bar.cut_left(170), "Add backup trackers", ButtonKind::secondary, Icon::zap)) {
        client_.apply_fix(t.id, engine::FixKind::add_trackers);
        ui_.toast("Added proven public trackers", c.accent);
    }
    in.cut_top(16);
    if (!d) return;
    for (const auto& tr : d->trackers) {
        Rect row = in.cut_top(56);
        p.hline(row.x, row.right(), row.y, c.border);
        Color dot = tr.state == engine::TrackerState::working ? c.good
                    : tr.state == engine::TrackerState::warning ? c.warning
                    : tr.state == engine::TrackerState::error ? c.problem
                    : tr.state == engine::TrackerState::updating ? c.info : c.text_faint;
        p.fill({row.x, row.y + 17, 7, 7}, dot, 1);
        Rect tx = row.inset({20, 9, 0, 9});
        std::string host = tr.url;
        if (auto pos = host.find("://"); pos != std::string::npos) host = host.substr(pos + 3);
        if (auto pos = host.find('/'); pos != std::string::npos) host = host.substr(0, pos);
        Rect top = tx.top(20);
        if (tr.seeds >= 0) p.text(top.right_part(170), std::format("{} seeds  ·  {} peers", tr.seeds, std::max(0, tr.leechers)), ty.small, c.text_muted, {HAlign::right});
        p.text(top.inset({0, 0, 176, 0}), host, ty.body_medium, c.text, {HAlign::left, VAlign::center, font::Ellipsis::middle});
        std::string msg = !tr.message.empty() ? tr.message
                          : tr.state == engine::TrackerState::working ? std::format("Working · {} peers last time", tr.peers_last)
                          : tr.state == engine::TrackerState::updating ? "Contacting…" : "Not contacted yet";
        if (tr.next_announce_in > 0 && tr.state == engine::TrackerState::working) msg += std::format(" · next in {}", format_duration(tr.next_announce_in));
        if (tr.auto_added) msg = "Added by Swarm Boost · " + msg;
        p.text(tx.bottom_part(18), msg, ty.small, tr.state == engine::TrackerState::error ? c.problem : c.text_faint);
    }
}

void App::draw_files(Rect r, const TorrentRow& t, const engine::TorrentDetail* d) {
    auto& p = ui_.p();
    const auto& c = ui_.c();
    const auto& ty = ui_.type();
    if (!d || d->files.empty()) {
        p.text(Rect{r.x + 36, r.y + 24, r.w - 72, 24}, t.has_metadata ? "No files." : "Waiting for the file list…", ty.body, c.text_muted);
        return;
    }
    float row_h = 58;
    float content_h = row_h * static_cast<float>(d->files.size()) + 16;
    u64 sid = ui_.id("files-scroll");
    float off = ui_.scroll_begin(sid, r, content_h);
    // Indexed by the torrent's file index (padding files aren't listed).
    size_t nfiles = 0;
    for (const auto& f : d->files) nfiles = std::max(nfiles, static_cast<size_t>(f.index) + 1);
    std::vector<u8> prios(nfiles, 0);
    for (const auto& f : d->files) prios[static_cast<size_t>(f.index)] = f.priority;
    bool changed = false;
    // A "Play while downloading" waits for the start and end of the file.
    if (pending_play_ && (pending_play_->first != t.id)) pending_play_.reset();
    for (size_t i = 0; i < d->files.size(); ++i) {
        const auto& f = d->files[i];
        Rect row{r.x + 36, r.y + 8 + row_h * static_cast<float>(i) - off, r.w - 72, row_h};
        if (row.bottom() < r.y || row.y > r.bottom()) continue;
        Rect in = row.inset({0, 10, 0, 10});
        bool on = f.priority > 0;
        if (ui_.checkbox(ui_.id(std::format("file{}", i)), Rect{in.x, in.y + 1, 18, 18}, on)) {
            prios[static_cast<size_t>(f.index)] = on ? 4 : 0;
            changed = true;
        }
        in.cut_left(30);
        bool waiting = pending_play_ && pending_play_->second == f.index;
        if (waiting && (f.progress >= 1.f || (f.streaming && f.stream_buffer >= 1.f))) {
            pending_play_.reset();
            waiting = false;
            if (on_open_path) on_open_path(client_.file_path(t.id, f.index));
        }
        if (f.media) {
            Rect act = in.cut_right(34).top(34);
            if (waiting) {
                ui_.spinner(act.center(), 7, c.accent);
                if (ui_.interact(ui_.id(std::format("play{}", i)), act).clicked) pending_play_.reset();
            } else if (ui_.icon_button(ui_.id(std::format("play{}", i)), act, Icon::play, f.progress >= 1.f ? "Play" : "Play while downloading")) {
                if (f.progress >= 1.f) {
                    if (on_open_path) on_open_path(client_.file_path(t.id, f.index));
                } else {
                    client_.stream_file(t.id, f.index);
                    pending_play_ = {t.id, f.index};
                }
            }
        }
        std::string name = f.path;
        if (auto s = name.find_last_of('/'); s != std::string::npos) name = name.substr(s + 1);
        Rect top = in.top(20);
        if (waiting || (f.streaming && f.progress < 1.f))
            p.text(top.right_part(150), f.stream_buffer < 1.f ? std::format("Buffering {}", format_percent(f.stream_buffer, false)) : std::format("Streaming · {}", format_percent(f.progress, false)),
                   ty.small, c.accent, {HAlign::right});
        else
            p.text(top.right_part(150), std::format("{}  ·  {}", format_percent(f.progress, f.progress >= 1.f), format_bytes(f.size)), ty.small, c.text_faint, {HAlign::right});
        p.text(top.inset({0, 0, 156, 0}), name, ty.body_medium, on ? c.text : c.text_faint, {HAlign::left, VAlign::center, font::Ellipsis::middle});
        Rect line{in.x, in.bottom() - 4, in.w, 2};
        p.fill(line, c.surface4);
        if (f.progress > 0) p.fill(line.with_w(std::max(2.f, line.w * f.progress)), on ? c.accent : c.text_faint);
        p.hline(row.x - 0, row.right(), row.bottom(), c.border);
    }
    ui_.scroll_end(sid, r, content_h);
    if (changed) client_.set_file_priorities(t.id, prios);
}

}  // namespace mn::app
