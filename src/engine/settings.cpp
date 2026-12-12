#include "engine/settings.hpp"

#include <algorithm>

namespace mn::engine {

namespace {

const char* enc_name(EncryptionPolicy p) {
    switch (p) {
        case EncryptionPolicy::disabled: return "disabled";
        case EncryptionPolicy::prefer: return "prefer";
        case EncryptionPolicy::require: return "require";
    }
    return "prefer";
}
EncryptionPolicy enc_from(const std::string& s) {
    if (s == "disabled") return EncryptionPolicy::disabled;
    if (s == "require") return EncryptionPolicy::require;
    return EncryptionPolicy::prefer;
}
const char* goal_name(SeedGoalAction a) {
    switch (a) {
        case SeedGoalAction::pause: return "pause";
        case SeedGoalAction::remove: return "remove";
        case SeedGoalAction::remove_with_files: return "remove_with_files";
    }
    return "pause";
}
SeedGoalAction goal_from(const std::string& s) {
    if (s == "remove") return SeedGoalAction::remove;
    if (s == "remove_with_files") return SeedGoalAction::remove_with_files;
    return SeedGoalAction::pause;
}
const char* proxy_name(ProxyType t) {
    switch (t) {
        case ProxyType::none: return "none";
        case ProxyType::socks5: return "socks5";
        case ProxyType::http: return "http";
    }
    return "none";
}
ProxyType proxy_from(const std::string& s) {
    if (s == "socks5") return ProxyType::socks5;
    if (s == "http") return ProxyType::http;
    return ProxyType::none;
}

}  // namespace

Json settings_to_json(const Settings& s) {
    Json j = Json::object();
    Json dl = Json::object();
    dl.set("download_dir", s.download_dir);
    dl.set("use_incomplete_dir", s.use_incomplete_dir);
    dl.set("keep_awake", s.keep_awake);
    dl.set("incomplete_dir", s.incomplete_dir);
    dl.set("start_paused", s.start_paused);
    dl.set("preallocate", s.preallocate);
    dl.set("create_subfolder", s.create_subfolder);
    dl.set("confirm_delete", s.confirm_delete);
    dl.set("safety_scan", s.safety_scan);
    j.set("downloads", std::move(dl));

    Json sp = Json::object();
    sp.set("down_limit", s.down_limit);
    sp.set("up_limit", s.up_limit);
    sp.set("alt_down_limit", s.alt_down_limit);
    sp.set("alt_up_limit", s.alt_up_limit);
    sp.set("alt_speed", s.alt_speed);
    sp.set("alt_schedule", s.alt_schedule);
    sp.set("alt_from_minute", s.alt_from_minute);
    sp.set("alt_to_minute", s.alt_to_minute);
    sp.set("alt_days", static_cast<int>(s.alt_days));
    sp.set("smart_bandwidth", s.smart_bandwidth);
    j.set("speed", std::move(sp));

    Json q = Json::object();
    q.set("max_active_downloads", s.max_active_downloads);
    q.set("max_active_seeds", s.max_active_seeds);
    q.set("max_active_total", s.max_active_total);
    q.set("skip_slow_in_queue", s.skip_slow_in_queue);
    q.set("ratio_limit", s.ratio_limit);
    q.set("seed_minutes_limit", s.seed_minutes_limit);
    q.set("seed_goal_action", goal_name(s.seed_goal_action));
    j.set("queue", std::move(q));

    Json c = Json::object();
    c.set("listen_port", static_cast<int>(s.listen_port));
    c.set("port_mapping", s.port_mapping);
    c.set("max_connections", s.max_connections);
    c.set("max_connections_per_torrent", s.max_connections_per_torrent);
    c.set("max_uploads_per_torrent", s.max_uploads_per_torrent);
    c.set("enable_tcp", s.enable_tcp);
    c.set("enable_utp", s.enable_utp);
    c.set("encryption", enc_name(s.encryption));
    c.set("enable_dht", s.enable_dht);
    c.set("enable_pex", s.enable_pex);
    c.set("enable_lsd", s.enable_lsd);
    c.set("anonymous_mode", s.anonymous_mode);
    c.set("bind_interface", s.bind_interface);
    c.set("kill_switch", s.kill_switch);
    c.set("ip_filter", s.ip_filter);
    c.set("ip_filter_path", s.ip_filter_path);
    Json p = Json::object();
    p.set("type", proxy_name(s.proxy.type));
    p.set("host", s.proxy.host);
    p.set("port", static_cast<int>(s.proxy.port));
    p.set("user", s.proxy.user);
    p.set("password", s.proxy.password);
    p.set("peers", s.proxy.peers);
    p.set("trackers", s.proxy.trackers);
    c.set("proxy", std::move(p));
    j.set("connection", std::move(c));

    Json a = Json::object();
    a.set("auto_trackers", s.auto_trackers);
    a.set("fetch_tracker_lists", s.fetch_tracker_lists);
    a.set("tracker_list_url", s.tracker_list_url);
    a.set("smart_queue", s.smart_queue);
    a.set("auto_retry", s.auto_retry);
    a.set("peer_turnover", s.peer_turnover);
    a.set("watch_folder_enabled", s.watch_folder_enabled);
    a.set("watch_folder", s.watch_folder);
    a.set("agent_access", s.agent_access);
    j.set("automation", std::move(a));

    Json ui = Json::object();
    ui.set("theme", s.theme);
    ui.set("accent", s.accent);
    ui.set("notifications", s.notifications);
    ui.set("close_to_tray", s.close_to_tray);
    ui.set("tray_hint_shown", s.tray_hint_shown);
    ui.set("ui_scale", static_cast<double>(s.ui_scale));
    j.set("interface", std::move(ui));
    return j;
}

Settings settings_from_json(const Json& j) {
    Settings s;
    static const Json empty = Json::object();
    auto sec = [&](const char* k) -> const Json& {
        const Json* p = j.find(k);
        return p && p->is_object() ? *p : empty;
    };
    const Json& dl = sec("downloads");
    s.download_dir = dl.get_string("download_dir", s.download_dir);
    s.use_incomplete_dir = dl.get_bool("use_incomplete_dir", s.use_incomplete_dir);
    s.keep_awake = dl.get_bool("keep_awake", s.keep_awake);
    s.incomplete_dir = dl.get_string("incomplete_dir", s.incomplete_dir);
    s.start_paused = dl.get_bool("start_paused", s.start_paused);
    s.preallocate = dl.get_bool("preallocate", s.preallocate);
    s.create_subfolder = dl.get_bool("create_subfolder", s.create_subfolder);
    s.confirm_delete = dl.get_bool("confirm_delete", s.confirm_delete);
    s.safety_scan = dl.get_bool("safety_scan", s.safety_scan);

    const Json& sp = sec("speed");
    s.down_limit = sp.get_int("down_limit", s.down_limit);
    s.up_limit = sp.get_int("up_limit", s.up_limit);
    s.alt_down_limit = sp.get_int("alt_down_limit", s.alt_down_limit);
    s.alt_up_limit = sp.get_int("alt_up_limit", s.alt_up_limit);
    s.alt_speed = sp.get_bool("alt_speed", s.alt_speed);
    s.alt_schedule = sp.get_bool("alt_schedule", s.alt_schedule);
    s.alt_from_minute = static_cast<int>(sp.get_int("alt_from_minute", s.alt_from_minute));
    s.alt_to_minute = static_cast<int>(sp.get_int("alt_to_minute", s.alt_to_minute));
    s.alt_days = static_cast<u8>(sp.get_int("alt_days", s.alt_days));
    s.smart_bandwidth = sp.get_bool("smart_bandwidth", s.smart_bandwidth);

    const Json& q = sec("queue");
    s.max_active_downloads = static_cast<int>(q.get_int("max_active_downloads", s.max_active_downloads));
    s.max_active_seeds = static_cast<int>(q.get_int("max_active_seeds", s.max_active_seeds));
    s.max_active_total = static_cast<int>(q.get_int("max_active_total", s.max_active_total));
    s.skip_slow_in_queue = q.get_bool("skip_slow_in_queue", s.skip_slow_in_queue);
    s.ratio_limit = q.get_number("ratio_limit", s.ratio_limit);
    s.seed_minutes_limit = q.get_int("seed_minutes_limit", s.seed_minutes_limit);
    s.seed_goal_action = goal_from(q.get_string("seed_goal_action", goal_name(s.seed_goal_action)));

    const Json& c = sec("connection");
    s.listen_port = static_cast<u16>(c.get_int("listen_port", s.listen_port));
    s.port_mapping = c.get_bool("port_mapping", s.port_mapping);
    s.max_connections = static_cast<int>(c.get_int("max_connections", s.max_connections));
    s.max_connections_per_torrent = static_cast<int>(c.get_int("max_connections_per_torrent", s.max_connections_per_torrent));
    s.max_uploads_per_torrent = static_cast<int>(c.get_int("max_uploads_per_torrent", s.max_uploads_per_torrent));
    s.enable_tcp = c.get_bool("enable_tcp", s.enable_tcp);
    s.enable_utp = c.get_bool("enable_utp", s.enable_utp);
    s.encryption = enc_from(c.get_string("encryption", enc_name(s.encryption)));
    s.enable_dht = c.get_bool("enable_dht", s.enable_dht);
    s.enable_pex = c.get_bool("enable_pex", s.enable_pex);
    s.enable_lsd = c.get_bool("enable_lsd", s.enable_lsd);
    s.anonymous_mode = c.get_bool("anonymous_mode", s.anonymous_mode);
    s.bind_interface = c.get_string("bind_interface", s.bind_interface);
    s.kill_switch = c.get_bool("kill_switch", s.kill_switch);
    s.ip_filter = c.get_bool("ip_filter", s.ip_filter);
    s.ip_filter_path = c.get_string("ip_filter_path", s.ip_filter_path);
    if (const Json* p = c.find("proxy"); p && p->is_object()) {
        s.proxy.type = proxy_from(p->get_string("type", "none"));
        s.proxy.host = p->get_string("host", "");
        s.proxy.port = static_cast<u16>(p->get_int("port", s.proxy.port));
        s.proxy.user = p->get_string("user", "");
        s.proxy.password = p->get_string("password", "");
        s.proxy.peers = p->get_bool("peers", s.proxy.peers);
        s.proxy.trackers = p->get_bool("trackers", s.proxy.trackers);
    }

    const Json& a = sec("automation");
    s.auto_trackers = a.get_bool("auto_trackers", s.auto_trackers);
    s.fetch_tracker_lists = a.get_bool("fetch_tracker_lists", s.fetch_tracker_lists);
    s.tracker_list_url = a.get_string("tracker_list_url", s.tracker_list_url);
    s.smart_queue = a.get_bool("smart_queue", s.smart_queue);
    s.auto_retry = a.get_bool("auto_retry", s.auto_retry);
    s.peer_turnover = a.get_bool("peer_turnover", s.peer_turnover);
    s.watch_folder_enabled = a.get_bool("watch_folder_enabled", s.watch_folder_enabled);
    s.watch_folder = a.get_string("watch_folder", s.watch_folder);
    s.agent_access = a.get_bool("agent_access", s.agent_access);

    const Json& ui = sec("interface");
    s.theme = ui.get_string("theme", s.theme);
    s.accent = ui.get_string("accent", s.accent);
    s.notifications = ui.get_bool("notifications", s.notifications);
    s.close_to_tray = ui.get_bool("close_to_tray", s.close_to_tray);
    s.tray_hint_shown = ui.get_bool("tray_hint_shown", s.tray_hint_shown);
    s.ui_scale = static_cast<float>(ui.get_number("ui_scale", s.ui_scale));
    sanitize(s);
    return s;
}

void sanitize(Settings& s) {
    s.down_limit = std::max<i64>(0, s.down_limit);
    s.up_limit = std::max<i64>(0, s.up_limit);
    s.alt_down_limit = std::max<i64>(0, s.alt_down_limit);
    s.alt_up_limit = std::max<i64>(0, s.alt_up_limit);
    s.alt_from_minute = std::clamp(s.alt_from_minute, 0, 24 * 60 - 1);
    s.alt_to_minute = std::clamp(s.alt_to_minute, 0, 24 * 60 - 1);
    s.alt_days &= 0x7F;
    s.max_active_downloads = std::clamp(s.max_active_downloads, -1, 10000);
    s.max_active_seeds = std::clamp(s.max_active_seeds, -1, 10000);
    s.max_active_total = std::clamp(s.max_active_total, -1, 10000);
    s.ratio_limit = std::clamp(s.ratio_limit, 0.0, 1000.0);
    s.seed_minutes_limit = std::max<i64>(0, s.seed_minutes_limit);
    s.max_connections = std::clamp(s.max_connections, 10, 65535);
    s.max_connections_per_torrent = std::clamp(s.max_connections_per_torrent, 2, 65535);
    s.max_uploads_per_torrent = std::clamp(s.max_uploads_per_torrent, 1, 1000);
    if (!s.enable_tcp && !s.enable_utp) s.enable_tcp = true;
    s.ui_scale = std::clamp(s.ui_scale, 0.5f, 3.0f);
    if (s.theme != "dark" && s.theme != "light") s.theme = "system";
}

}  // namespace mn::engine
