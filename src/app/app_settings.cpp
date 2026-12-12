// Settings page: plain-language options grouped into sections, applied live.
#include <format>
#include <functional>

#include "app/app.hpp"
#include "base/strings.hpp"

namespace mn::app {

using namespace mn::ui;

namespace {
std::string kbps_text(i64 bps) { return bps > 0 ? std::to_string(bps / 1024) : std::string(); }
i64 parse_kbps(const std::string& s) {
    auto v = parse_int(s);
    return v && *v > 0 ? *v * 1024 : 0;
}
}  // namespace

void App::draw_settings(Rect r) {
    auto& p = ui_.p();
    const auto& c = ui_.c();
    const auto& ty = ui_.type();
    if (!settings_loaded_) {
        settings_edit_ = client_.settings();
        down_limit_edit_.set_text(kbps_text(settings_edit_.down_limit));
        up_limit_edit_.set_text(kbps_text(settings_edit_.up_limit));
        port_edit_.set_text(settings_edit_.listen_port ? std::to_string(settings_edit_.listen_port) : std::string());
        dir_edit_.set_text(settings_edit_.download_dir);
        settings_loaded_ = true;
    }
    engine::Settings before = settings_edit_;
    engine::Settings& s = settings_edit_;

    Rect in = r.inset({36, 30, 36, 24});
    Rect head = in.cut_top(70);
    p.text(head.top(40), "Settings", ty.heading, c.text);
    p.text({head.x, head.y + 42, head.w, 20}, "Changes take effect immediately.", ty.body, c.text_muted);
    in.cut_top(10);

    // Section list
    static const char* sections[] = {"General", "Speed", "Connection", "Privacy", "Automation", "About"};
    static const Icon icons[] = {Icon::folder, Icon::gauge, Icon::wifi, Icon::shield, Icon::sparkles, Icon::info};
    Rect nav = in.cut_left(200);
    in.cut_left(28);
    for (int i = 0; i < 6; ++i) {
        Rect row = nav.cut_top(38);
        nav.cut_top(2);
        bool sel = settings_section_ == i;
        auto it = ui_.interact(ui_.id(std::format("sset{}", i)), row);
        if (sel) p.fill(row, ui_.theme().dark ? c.surface3 : c.surface2, ui_.m().radius_md);
        else if (it.hovered) p.fill(row, c.surface3.fade(0.7f), ui_.m().radius_md);
        p.icon(icons[i], {row.x + 12, row.center().y - 8, 16, 16}, sel ? c.accent : c.text_muted, 2.f);
        p.text(row.inset({40, 0, 0, 0}), sections[i], sel ? ty.body_medium : ty.body, sel ? c.text : c.text_muted);
        if (it.hovered) ui_.set_cursor(Cursor::hand);
        if (it.clicked) settings_section_ = i;
    }

    Rect panel = in;
    card(panel);
    Rect body = panel.inset({28, 24, 28, 24});

    // One setting row: title + description on the left, control on the right.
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
    auto toggle_row = [&](std::string_view id, std::string_view title, std::string_view desc, bool& v) {
        row(title, desc, 44, [&](Rect cr) { ui_.toggle(ui_.id(id), cr.center_box(40, 24), v); });
    };

    switch (settings_section_) {
        case 0:  // General
            row("Download folder", "Where new torrents are saved unless you choose another place.", 320, [&](Rect cr) {
                Rect b = cr.cut_right(88);
                cr.cut_right(8);
                if (ui_.text_field(ui_.id("set-dir"), cr, dir_edit_, "Folder") == FieldResult::changed) s.download_dir = dir_edit_.text;
                if (ui_.button(ui_.id("set-dir-b"), b, "Browse", ButtonKind::secondary) && on_choose_folder)
                    on_choose_folder([this](std::string path) {
                        if (path.empty()) return;
                        settings_edit_.download_dir = path;
                        dir_edit_.set_text(path);
                        client_.apply_settings(settings_edit_);
                    });
            });
            toggle_row("set-paused", "Add torrents paused", "New torrents wait for you to press Resume.", s.start_paused);
            toggle_row("set-prealloc", "Reserve disk space up front", "Allocates the full size when a download starts. Prevents running out of space halfway, but takes longer to start.", s.preallocate);
            toggle_row("set-safety", "Safety scan", "Warns about disguised programs, bundled installers and scripts before anything is downloaded.", s.safety_scan);
            toggle_row("set-confirm", "Ask before removing", "Confirm before a torrent is removed from the list.", s.confirm_delete);
            if (on_register_handler)
                row("Open magnet links with Monsoon", "Make Monsoon the app for magnet links and .torrent files.", 150, [&](Rect cr) {
                    if (ui_.button(ui_.id("set-assoc"), cr, "Make default", ButtonKind::secondary)) on_register_handler();
                });
            break;
        case 1:  // Speed
            row("Download limit", "In KB/s. Leave empty for no limit. Most people never need one.", 160, [&](Rect cr) {
                if (ui_.text_field(ui_.id("set-dl"), cr, down_limit_edit_, "No limit", Icon::arrow_down) != FieldResult::none)
                    s.down_limit = parse_kbps(down_limit_edit_.text);
            });
            row("Upload limit", "In KB/s. Very low upload limits also slow your downloads, because peers favour people who share back.", 160, [&](Rect cr) {
                if (ui_.text_field(ui_.id("set-ul"), cr, up_limit_edit_, "No limit", Icon::arrow_up) != FieldResult::none)
                    s.up_limit = parse_kbps(up_limit_edit_.text);
            });
            toggle_row("set-smart", "Keep my connection snappy", "Uses uTP's congestion control so torrents back off when other apps need the network: video calls and games stay smooth without manual limits.", s.smart_bandwidth);
            toggle_row("set-sched", "Slow mode on a schedule", "Automatically switch to slow mode during working hours (9:00–17:00, weekdays).", s.alt_schedule);
            break;
        case 2:  // Connection
            row("Listening port", "Other peers connect to you on this port. Leave empty to pick one automatically.", 160, [&](Rect cr) {
                if (ui_.text_field(ui_.id("set-port"), cr, port_edit_, "Automatic") != FieldResult::none) {
                    auto v = parse_uint(port_edit_.text);
                    s.listen_port = v && *v < 65536 ? static_cast<u16>(*v) : 0;
                }
            });
            toggle_row("set-upnp", "Automatic port forwarding", "Asks your router (UPnP, NAT-PMP, PCP) to forward the port so others can reach you. Being reachable roughly doubles the peers you can download from.", s.port_mapping);
            toggle_row("set-utp", "uTP", "A transport that yields to your other traffic. Recommended.", s.enable_utp);
            toggle_row("set-dht", "DHT", "Finds peers without trackers. Always off for private torrents.", s.enable_dht);
            toggle_row("set-pex", "Peer exchange", "Peers tell each other about more peers.", s.enable_pex);
            toggle_row("set-lsd", "Local peer discovery", "Finds peers on your own network for very fast local transfers.", s.enable_lsd);
            row("Encryption", "“Preferred” encrypts when the peer supports it. “Required” rejects peers that don't, which can cost speed.", 170, [&](Rect cr) {
                int idx = static_cast<int>(s.encryption);
                if (ui_.select(ui_.id("set-enc"), cr, idx, {"Off", "Preferred", "Required"})) s.encryption = static_cast<engine::EncryptionPolicy>(idx);
            });
            break;
        case 3:  // Privacy
            row("Bind to network interface", "Use only one network (for example your VPN). Leave empty to use all.", 220, [&](Rect cr) {
                static TextEdit iface;
                if (iface.text.empty() && !s.bind_interface.empty()) iface.set_text(s.bind_interface);
                if (ui_.text_field(ui_.id("set-iface"), cr, iface, "All interfaces") != FieldResult::none) s.bind_interface = iface.text;
            });
            toggle_row("set-kill", "Kill switch", "If the chosen interface disappears (VPN disconnects), stop all torrent traffic until it's back.", s.kill_switch);
            toggle_row("set-anon", "Anonymous mode", "Hides Monsoon's name and version from peers and trackers.", s.anonymous_mode);
            toggle_row("set-ipf", "IP block list", "Refuse peers whose addresses are on a block list you provide.", s.ip_filter);
            break;
        case 4:  // Automation
            toggle_row("set-boost", "Swarm Boost", "When a public torrent has few peers, Monsoon adds proven public trackers, searches the DHT again and asks trackers for more seeds. Private torrents are never touched.", s.auto_trackers);
            toggle_row("set-lists", "Keep the tracker list fresh", "Downloads an up-to-date list of working public trackers once a day.", s.fetch_tracker_lists);
            toggle_row("set-smartq", "Smart queue", "Stalled torrents keep searching without taking a download slot, so one dead torrent never blocks the rest.", s.smart_queue);
            toggle_row("set-retry", "Auto resume", "Torrents pick up where they left off: when Monsoon starts, when the network or VPN comes back, after your computer wakes, and after temporary problems like a disconnected drive.", s.auto_retry);
            toggle_row("set-turnover", "Replace idle peers", "Swaps peers that stopped sending for fresh ones when downloads slow down.", s.peer_turnover);
            toggle_row("set-agents", "AI agents", "Lets assistants like Claude list, add, diagnose and fix torrents over MCP. They connect by running “monsoon mcp”. Only apps running under your account can connect.", s.agent_access);
            row("Active downloads", "How many torrents download at the same time.", 160, [&](Rect cr) {
                int idx = std::clamp(s.max_active_downloads, 1, 10) - 1;
                if (ui_.select(ui_.id("set-maxdl"), cr, idx, {"1", "2", "3", "4", "5", "6", "7", "8", "9", "10"})) s.max_active_downloads = idx + 1;
            });
            break;
        case 5: {  // About
            p.text(body.cut_top(40), "Monsoon", TextStyle{28, FontWeight::regular, FontFamily::serif}, c.text);
            p.text(body.cut_top(22), "Version 0.1.0", ty.body, c.text_muted);
            body.cut_top(12);
            auto lay = p.layout("A native BitTorrent client with its own engine. Built in C++ with a GPU-rendered interface, for Windows and Linux on x64 and ARM64.",
                                ty.body, std::min(body.w, 560.f), {HAlign::left, VAlign::top, font::Ellipsis::none, font::Wrap::word, 0});
            p.draw_layout(*lay, {body.x, body.y}, c.text_muted);
            body.cut_top(lay->height / p.scale() + 20);
            if (snap_) {
                p.text(body.cut_top(22), std::format("Hashing: {} ({:.0f} MB/s)", snap_->disk.sha_impl.empty() ? "—" : snap_->disk.sha_impl, snap_->disk.hash_mb_s), ty.small, c.text_faint);
                if (!renderer_info.empty()) p.text(body.cut_top(22), "Graphics: " + renderer_info, ty.small, c.text_faint);
            }
            break;
        }
    }

    bool changed = s.download_dir != before.download_dir || s.start_paused != before.start_paused ||
                   s.preallocate != before.preallocate || s.safety_scan != before.safety_scan ||
                   s.confirm_delete != before.confirm_delete || s.down_limit != before.down_limit ||
                   s.up_limit != before.up_limit || s.smart_bandwidth != before.smart_bandwidth ||
                   s.alt_schedule != before.alt_schedule || s.listen_port != before.listen_port ||
                   s.port_mapping != before.port_mapping || s.enable_utp != before.enable_utp ||
                   s.enable_dht != before.enable_dht || s.enable_pex != before.enable_pex ||
                   s.enable_lsd != before.enable_lsd || s.encryption != before.encryption ||
                   s.bind_interface != before.bind_interface || s.kill_switch != before.kill_switch ||
                   s.anonymous_mode != before.anonymous_mode || s.ip_filter != before.ip_filter ||
                   s.auto_trackers != before.auto_trackers || s.fetch_tracker_lists != before.fetch_tracker_lists ||
                   s.smart_queue != before.smart_queue || s.auto_retry != before.auto_retry ||
                   s.peer_turnover != before.peer_turnover || s.agent_access != before.agent_access || s.max_active_downloads != before.max_active_downloads;
    if (changed) client_.apply_settings(s);
}

}  // namespace mn::app
