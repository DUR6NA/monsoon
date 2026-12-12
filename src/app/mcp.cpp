#include "app/mcp.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <functional>
#include <optional>
#include <thread>
#include <tuple>

#include "base/strings.hpp"
#include "engine/health.hpp"

namespace mn::app {

using engine::Activity;
using engine::FixKind;
using engine::Severity;

namespace {

constexpr const char* kProtocol = "2025-06-18";
constexpr const char* kSupported[] = {"2025-06-18", "2025-03-26", "2024-11-05"};

const char* severity_name(Severity s) {
    switch (s) {
        case Severity::good: return "good";
        case Severity::info: return "info";
        case Severity::warning: return "warning";
        case Severity::problem: return "problem";
    }
    return "info";
}

const char* stage_name(engine::Stage s) {
    switch (s) {
        case engine::Stage::none: return "none";
        case engine::Stage::discovery: return "finding peers";
        case engine::Stage::connection: return "connecting to peers";
        case engine::Stage::exchange: return "what peers have and share";
        case engine::Stage::transfer: return "transfer speed";
        case engine::Stage::local: return "this computer";
    }
    return "none";
}

struct FixName {
    FixKind kind;
    const char* name;
};
constexpr FixName kFixes[] = {
    {FixKind::resume, "resume"},
    {FixKind::force_start, "force_start"},
    {FixKind::add_trackers, "add_trackers"},
    {FixKind::reannounce, "reannounce"},
    {FixKind::raise_connection_limit, "raise_connection_limit"},
    {FixKind::remove_download_limit, "remove_download_limit"},
    {FixKind::raise_upload_limit, "raise_upload_limit"},
    {FixKind::disable_alt_speed, "disable_slow_mode"},
    {FixKind::enable_port_mapping, "enable_port_forwarding"},
    {FixKind::retry_error, "retry"},
    {FixKind::recheck, "recheck"},
    {FixKind::enable_dht, "enable_dht"},
    {FixKind::fetch_piece_layers, "fetch_piece_layers"},
};
const char* fix_name(FixKind k) {
    for (const auto& f : kFixes)
        if (f.kind == k) return f.name;
    return "";
}
std::optional<FixKind> fix_from(std::string_view n) {
    for (const auto& f : kFixes)
        if (n == f.name) return f.kind;
    return std::nullopt;
}

Json str_schema(const char* desc) {
    Json j = Json::object();
    j.set("type", "string");
    j.set("description", desc);
    return j;
}
Json bool_schema(const char* desc) {
    Json j = Json::object();
    j.set("type", "boolean");
    j.set("description", desc);
    return j;
}
Json num_schema(const char* desc) {
    Json j = Json::object();
    j.set("type", "number");
    j.set("description", desc);
    return j;
}

Json tool(const char* name, const char* title, const char* desc, Json props, std::vector<std::string> required, bool read_only,
          bool destructive = false) {
    Json t = Json::object();
    t.set("name", name);
    t.set("title", title);
    t.set("description", desc);
    Json schema = Json::object();
    schema.set("type", "object");
    schema.set("properties", props.is_null() ? Json::object() : std::move(props));
    if (!required.empty()) {
        Json req = Json::array();
        for (auto& r : required) req.push(r);
        schema.set("required", std::move(req));
    }
    schema.set("additionalProperties", false);
    t.set("inputSchema", std::move(schema));
    Json ann = Json::object();
    ann.set("readOnlyHint", read_only);
    ann.set("destructiveHint", destructive);
    ann.set("openWorldHint", false);
    t.set("annotations", std::move(ann));
    return t;
}

Json row_json(const engine::TorrentRow& r) {
    Json j = Json::object();
    j.set("id", r.id.hex());
    j.set("name", r.name);
    j.set("state", engine::activity_label(r.activity));
    j.set("progress_percent", std::round(r.progress * 1000.0) / 10.0);
    j.set("size_bytes", r.size);
    j.set("downloaded_bytes", r.done);
    j.set("download_rate", format_rate(r.down_rate));
    j.set("upload_rate", format_rate(r.up_rate));
    if (r.eta >= 0) j.set("eta", format_duration(r.eta));
    j.set("ratio", std::round(r.ratio * 100.0) / 100.0);
    j.set("peers_connected", r.peers + r.seeds);
    j.set("seeds_connected", r.seeds);
    if (r.swarm_seeds >= 0) j.set("swarm_seeds", r.swarm_seeds);
    if (r.swarm_peers >= 0) j.set("swarm_downloaders", r.swarm_peers);
    j.set("health", severity_name(r.health.level));
    j.set("status", r.health.headline);
    j.set("save_path", r.save_path);
    if (!r.category.empty()) j.set("category", r.category);
    if (!r.error.empty()) j.set("error", r.error);
    return j;
}

Json health_json(const engine::Health& h) {
    Json j = Json::object();
    j.set("level", severity_name(h.level));
    j.set("headline", h.headline);
    j.set("bottleneck", stage_name(h.bottleneck));
    Json f = Json::object();
    f.set("peers_found", h.funnel.found);
    f.set("connected", h.funnel.connected);
    f.set("have_what_you_need", h.funnel.have_needed);
    f.set("sending_to_you", h.funnel.sending);
    f.set("download_rate", format_rate(h.funnel.rate));
    if (h.funnel.rate_cap > 0) f.set("download_cap", format_rate(h.funnel.rate_cap));
    j.set("funnel", std::move(f));
    Json findings = Json::array();
    for (const auto& fd : h.findings) {
        Json x = Json::object();
        x.set("id", fd.id);
        x.set("severity", severity_name(fd.severity));
        x.set("title", fd.title);
        x.set("detail", fd.detail);
        if (fd.fix != FixKind::none && *fix_name(fd.fix)) {
            x.set("fix", fix_name(fd.fix));
            x.set("fix_label", fd.fix_label);
        }
        findings.push(std::move(x));
    }
    j.set("findings", std::move(findings));
    return j;
}

Json text_result(const std::string& text, Json structured = {}) {
    Json r = Json::object();
    Json content = Json::array();
    Json t = Json::object();
    t.set("type", "text");
    t.set("text", text);
    content.push(std::move(t));
    r.set("content", std::move(content));
    if (!structured.is_null()) r.set("structuredContent", std::move(structured));
    return r;
}

}  // namespace

Json McpServer::tools_list() const {
    Json tools = Json::array();
    {
        Json p = Json::object();
        p.set("filter", str_schema("One of: all, downloading, seeding, completed, paused, attention. Default all."));
        p.set("search", str_schema("Only torrents whose name contains this text (case-insensitive)."));
        tools.push(tool("list_torrents", "List torrents",
                        "List torrents with their state, progress, speeds and a one-line health status from Monsoon's Swarm "
                        "Doctor. Use the returned id with the other tools.",
                        std::move(p), {}, true));
    }
    {
        Json p = Json::object();
        p.set("id", str_schema("Torrent id (info-hash hex, at least 6 leading characters) or exact name."));
        tools.push(tool("get_torrent", "Torrent details",
                        "Full details of one torrent: files with progress and priorities, trackers with their status, a "
                        "summary of connected peers, and the health diagnosis.",
                        std::move(p), {"id"}, true));
    }
    {
        Json p = Json::object();
        p.set("id", str_schema("Torrent id or name."));
        tools.push(tool("diagnose_torrent", "Why is it slow?",
                        "Swarm Doctor diagnosis for a torrent: a plain-language headline, where the bottleneck is (finding "
                        "peers, connecting, what peers share, transfer speed, or this computer), the peer funnel numbers, "
                        "and findings with suggested fixes that apply_fix can perform.",
                        std::move(p), {"id"}, true));
    }
    {
        Json p = Json::object();
        p.set("id", str_schema("Torrent id or name. Omit for session-wide fixes (enable_port_forwarding, disable_slow_mode)."));
        p.set("fix", str_schema("A fix from diagnose_torrent: resume, force_start, add_trackers, reannounce, raise_connection_limit, "
                                "remove_download_limit, raise_upload_limit, disable_slow_mode, enable_port_forwarding, retry, recheck, enable_dht."));
        tools.push(tool("apply_fix", "Apply a fix", "Apply one of the fixes suggested by diagnose_torrent.", std::move(p), {"fix"}, false));
    }
    {
        Json p = Json::object();
        p.set("source", str_schema("Magnet link, info-hash, http(s) URL of a .torrent, or a local .torrent path."));
        tools.push(tool("preview_torrent", "Preview before adding",
                        "Inspect a magnet link or .torrent without adding it: name, size, file list, and Monsoon's safety scan "
                        "(flags disguised programs, bundled installers, scripts).",
                        std::move(p), {"source"}, true));
    }
    {
        Json p = Json::object();
        p.set("source", str_schema("Magnet link, info-hash, http(s) URL of a .torrent, or a local .torrent path."));
        p.set("save_path", str_schema("Folder to download into. Defaults to the user's download folder."));
        p.set("paused", bool_schema("Add without starting. Default false."));
        p.set("sequential", bool_schema("Download pieces in order, for streaming media. Default false."));
        Json files = Json::object();
        files.set("type", "array");
        files.set("description", "Indices of the only files to download (from preview_torrent). Omit to download everything.");
        Json items = Json::object();
        items.set("type", "integer");
        files.set("items", std::move(items));
        p.set("only_files", std::move(files));
        p.set("ignore_safety_warnings",
              bool_schema("Add even if the safety scan flags the torrent. Only set this after the user has seen the warning and agreed."));
        tools.push(tool("add_torrent", "Add a torrent",
                        "Add a torrent and start downloading it. Refuses torrents the safety scan flags as dangerous unless "
                        "ignore_safety_warnings is set.",
                        std::move(p), {"source"}, false));
    }
    for (auto [name, title, desc] : {std::tuple{"pause_torrent", "Pause", "Pause a torrent (or every torrent with id \"all\")."},
                                     std::tuple{"resume_torrent", "Resume", "Resume a torrent (or every torrent with id \"all\")."},
                                     std::tuple{"force_start_torrent", "Start now", "Start a torrent immediately, ignoring the download queue."},
                                     std::tuple{"reannounce_torrent", "Look for more peers", "Ask trackers, DHT and the local network for more peers now."},
                                     std::tuple{"recheck_torrent", "Verify files", "Re-check the downloaded data against the torrent's hashes."}}) {
        Json p = Json::object();
        p.set("id", str_schema("Torrent id or name (\"all\" for pause/resume)."));
        tools.push(tool(name, title, desc, std::move(p), {"id"}, false));
    }
    {
        Json p = Json::object();
        p.set("id", str_schema("Torrent id or name."));
        p.set("delete_files", bool_schema("Also delete the downloaded files from disk. Default false."));
        tools.push(tool("remove_torrent", "Remove a torrent", "Remove a torrent from Monsoon, optionally deleting its files.", std::move(p),
                        {"id"}, false, true));
    }
    {
        Json p = Json::object();
        p.set("id", str_schema("Torrent id or name."));
        Json files = Json::object();
        files.set("type", "array");
        files.set("description", "List of {index, priority} where priority is 0 (skip), 1 (low), 4 (normal) or 7 (high).");
        Json item = Json::object();
        item.set("type", "object");
        Json ip = Json::object();
        Json ii = Json::object();
        ii.set("type", "integer");
        ip.set("index", ii);
        ip.set("priority", ii);
        item.set("properties", std::move(ip));
        files.set("items", std::move(item));
        p.set("files", std::move(files));
        tools.push(tool("set_file_priorities", "Choose files", "Select which files of a torrent to download and how urgently.", std::move(p),
                        {"id", "files"}, false));
    }
    {
        Json p = Json::object();
        p.set("id", str_schema("Torrent id or name."));
        p.set("file_index", num_schema("Index of the file (from get_torrent files[].index)."));
        tools.push(tool("stream_file", "Play while downloading",
                        "Prepare a file for playback while it downloads: its start and end are fetched first, then the "
                        "rest in order, and the torrent starts now. get_torrent shows stream_buffer reaching 100% when a "
                        "player can open it.",
                        std::move(p), {"id", "file_index"}, false));
    }
    {
        Json p = Json::object();
        p.set("download_kbps", num_schema("Global download limit in KB/s; 0 removes the limit."));
        p.set("upload_kbps", num_schema("Global upload limit in KB/s; 0 removes the limit."));
        p.set("slow_mode", bool_schema("Turn slow mode (alternative speed limits) on or off."));
        tools.push(tool("set_speed_limits", "Speed limits", "Change global speed limits or toggle slow mode.", std::move(p), {}, false));
    }
    // RSS feeds and rules.
    {
        Json p = Json::object();
        p.set("refresh", bool_schema("Check every feed for new items first (rules then download new matches)."));
        tools.push(tool("list_feeds", "RSS feeds and rules",
                        "RSS feeds (status, newest items, which rule would take each item) and the auto-download rules.",
                        std::move(p), {}, false));
    }
    {
        Json p = Json::object();
        p.set("url", str_schema("Feed address (http or https)."));
        tools.push(tool("add_feed", "Follow a feed", "Follow an RSS/Atom/Torznab feed. Its current items are listed but not downloaded.",
                        std::move(p), {"url"}, false));
    }
    {
        Json p = Json::object();
        p.set("url", str_schema("Feed address, as listed by list_feeds."));
        tools.push(tool("remove_feed", "Unfollow a feed", "Stop following a feed.", std::move(p), {"url"}, false, true));
    }
    {
        Json p = Json::object();
        p.set("name", str_schema("Rule name (also used to update an existing rule)."));
        p.set("look_for", str_schema("Words that must all be in the title; '|' separates alternatives, e.g. \"show 1080p|2160p\"."));
        p.set("skip", str_schema("Titles with any of these words are ignored."));
        p.set("episodes", str_schema("Optional episode filter: \"1x01-\" (season 1 on), \"2x\" (all of season 2), separated by ';'."));
        p.set("each_episode_once", bool_schema("Skip other releases of an episode already downloaded (default true)."));
        Json feeds = Json::object();
        feeds.set("type", "array");
        feeds.set("description", "Feed URLs this rule watches; omit or empty for all feeds.");
        Json fi = Json::object();
        fi.set("type", "string");
        feeds.set("items", std::move(fi));
        p.set("feeds", std::move(feeds));
        p.set("save_path", str_schema("Folder for its downloads; omit for the default."));
        p.set("category", str_schema("Category label."));
        p.set("add_paused", bool_schema("Add matches paused."));
        p.set("enabled", bool_schema("Default true."));
        p.set("rename_from", str_schema("When renaming an existing rule: its current name."));
        tools.push(tool("set_rss_rule", "Auto-download rule",
                        "Create or update a rule that downloads new matching feed items as they appear. Returns how many items "
                        "already in the feeds match (use run_rss_rule to download those).",
                        std::move(p), {"name", "look_for"}, false));
    }
    {
        Json p = Json::object();
        p.set("name", str_schema("Rule name."));
        tools.push(tool("remove_rss_rule", "Delete a rule", "Delete an auto-download rule.", std::move(p), {"name"}, false, true));
    }
    {
        Json p = Json::object();
        p.set("name", str_schema("Rule name."));
        tools.push(tool("run_rss_rule", "Download a rule's matches now",
                        "Download every item already in the feeds that the rule matches (normally rules only take new items).",
                        std::move(p), {"name"}, false));
    }
    {
        Json p = Json::object();
        p.set("feed_url", str_schema("Feed address."));
        p.set("item", str_schema("The item's key from list_feeds, or a unique part of its title."));
        tools.push(tool("download_feed_item", "Download a feed item", "Add one feed item as a torrent.", std::move(p), {"feed_url", "item"}, false));
    }
    tools.push(tool("session_status", "Session status",
                    "Overall status: total speeds, number of torrents by state, network reachability, port forwarding, DHT "
                    "size, disk health and recent events.",
                    Json::object(), {}, true));
    Json r = Json::object();
    r.set("tools", std::move(tools));
    return r;
}

Json McpServer::call_tool(const std::string& name, const Json& args, bool& tool_error) {
    auto snap = client_.snapshot();
    // After a change, wait briefly for the engine to publish it, so the agent's
    // next call already sees the new state.
    auto settle = [&](const std::function<bool(const engine::SessionSnapshot&)>& ok) {
        for (int i = 0; i < 80; ++i) {
            auto s = client_.snapshot();
            if (s->generation > snap->generation && (!ok || ok(*s))) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
    };
    auto has = [](const engine::SessionSnapshot& s, const std::string& hex) {
        for (const auto& t : s.torrents)
            if (t.id.hex() == hex) return true;
        return false;
    };
    auto find = [&](const std::string& key) -> const engine::TorrentRow* {
        if (key.empty()) return nullptr;
        std::string k = to_lower(key);
        const engine::TorrentRow* match = nullptr;
        for (const auto& t : snap->torrents) {
            if (t.id.hex() == k || t.name == key) return &t;
            if (k.size() >= 6 && t.id.hex().rfind(k, 0) == 0) {
                if (match) return nullptr;  // ambiguous prefix
                match = &t;
            }
        }
        if (!match)
            for (const auto& t : snap->torrents)
                if (icontains(t.name, key)) {
                    if (match) return nullptr;
                    match = &t;
                }
        return match;
    };
    auto fail = [&](std::string msg) {
        tool_error = true;
        return text_result(msg);
    };
    std::string id = args.get_string("id", "");

    if (name == "list_torrents") {
        std::string filter = to_lower(args.get_string("filter", "all"));
        std::string search = args.get_string("search", "");
        Json list = Json::array();
        std::string text;
        for (const auto& t : snap->torrents) {
            bool keep = filter == "all" || (filter == "downloading" && (t.activity == Activity::downloading || t.activity == Activity::metadata)) ||
                        (filter == "seeding" && t.activity == Activity::seeding) || (filter == "completed" && t.progress >= 1.f) ||
                        (filter == "paused" && t.activity == Activity::paused) ||
                        (filter == "attention" && (t.health.level >= Severity::warning || t.activity == Activity::error));
            if (!keep || (!search.empty() && !icontains(t.name, search))) continue;
            list.push(row_json(t));
            text += std::format("- {} [{}] {} {} · {} — {}\n", t.name, t.id.hex().substr(0, 8), engine::activity_label(t.activity),
                                format_percent(t.progress, t.progress >= 1.f), format_rate(t.down_rate), t.health.headline);
        }
        Json out = Json::object();
        out.set("torrents", std::move(list));
        return text_result(text.empty() ? std::string("No torrents match.") : text, std::move(out));
    }
    if (name == "get_torrent" || name == "diagnose_torrent") {
        const auto* t = find(id);
        if (!t) return fail("No single torrent matches \"" + id + "\". Use list_torrents to get ids.");
        if (name == "diagnose_torrent") {
            Json h = health_json(t->health);
            std::string text = std::format("{}: {}\nBottleneck: {}\nPeers found {} → connected {} → have what you need {} → sending {}\n",
                                           t->name, t->health.headline, stage_name(t->health.bottleneck), t->health.funnel.found,
                                           t->health.funnel.connected, t->health.funnel.have_needed, t->health.funnel.sending);
            for (const auto& f : t->health.findings)
                text += std::format("• [{}] {} — {}{}\n", severity_name(f.severity), f.title, f.detail,
                                    f.fix != FixKind::none && *fix_name(f.fix) ? std::format(" (fix: {})", fix_name(f.fix)) : "");
            return text_result(text, std::move(h));
        }
        // Details need the focused snapshot.
        client_.set_focus(t->id);
        std::shared_ptr<const engine::SessionSnapshot> s2;
        for (int i = 0; i < 40; ++i) {
            s2 = client_.snapshot();
            if (s2->focus && s2->focus->id == t->id) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        Json j = row_json(*t);
        j.set("health", health_json(t->health));
        if (s2 && s2->focus && s2->focus->id == t->id) {
            const auto& d = *s2->focus;
            Json files = Json::array();
            for (const auto& f : d.files) {
                Json x = Json::object();
                x.set("index", f.index);
                x.set("path", f.path);
                x.set("size_bytes", f.size);
                x.set("progress_percent", std::round(f.progress * 1000.0) / 10.0);
                x.set("priority", static_cast<int>(f.priority));
                if (f.media) x.set("playable", true);
                if (f.streaming) x.set("stream_buffer_percent", std::round(f.stream_buffer * 100.0));
                files.push(std::move(x));
            }
            j.set("files", std::move(files));
            Json trackers = Json::array();
            for (const auto& tr : d.trackers) {
                Json x = Json::object();
                x.set("url", tr.url);
                x.set("working", tr.state == engine::TrackerState::working);
                if (!tr.message.empty()) x.set("message", tr.message);
                if (tr.seeds >= 0) x.set("seeds", tr.seeds);
                if (tr.leechers >= 0) x.set("downloaders", tr.leechers);
                trackers.push(std::move(x));
            }
            j.set("trackers", std::move(trackers));
            j.set("peers_connected", static_cast<int>(d.peers.size()));
            int sending = 0, utp = 0, encrypted = 0, incoming = 0;
            for (const auto& p : d.peers) {
                sending += p.down_rate > 512 ? 1 : 0;
                utp += p.utp;
                encrypted += p.encrypted;
                incoming += p.incoming;
            }
            j.set("peers_sending", sending);
            j.set("peers_over_utp", utp);
            j.set("peers_encrypted", encrypted);
            j.set("peers_incoming", incoming);
            if (!d.safety.empty()) {
                Json sf = Json::array();
                for (const auto& n : d.safety) sf.push(n.title + ": " + n.detail);
                j.set("safety_warnings", std::move(sf));
            }
            if (!d.web_seeds.empty()) {
                Json ws = Json::array();
                for (const auto& url : d.web_seeds) {
                    Json x = Json::object();
                    x.set("url", url);
                    x.set("status", std::string("Stopped"));
                    x.set("down_rate", format_rate(0));
                    for (const auto& p : d.peers)
                        if (p.web_seed && p.address == url) {
                            x.set("status", p.state);
                            x.set("down_rate", format_rate(p.down_rate));
                        }
                    ws.push(std::move(x));
                }
                j.set("web_seeds", std::move(ws));
            }
            j.set("magnet", d.magnet);
        }
        std::string text = j.dump(2);
        return text_result(text, std::move(j));
    }
    if (name == "apply_fix") {
        auto fix = fix_from(args.get_string("fix", ""));
        if (!fix) return fail("Unknown fix. Use one of the fix names returned by diagnose_torrent.");
        std::optional<engine::TorrentId> tid;
        if (!id.empty()) {
            const auto* t = find(id);
            if (!t) return fail("No single torrent matches \"" + id + "\".");
            tid = t->id;
        }
        client_.apply_fix(tid, *fix);
        settle({});
        return text_result(std::format("Applied {}.", fix_name(*fix)));
    }
    if (name == "preview_torrent" || name == "add_torrent") {
        engine::AddRequest req;
        req.source = args.get_string("source", "");
        if (req.source.empty()) return fail("source is required");
        auto pv = client_.preview(req);
        if (!pv.ok) return fail(pv.error.empty() ? std::string("Couldn't read that torrent.") : pv.error);
        if (name == "preview_torrent") {
            Json j = Json::object();
            j.set("name", pv.name);
            j.set("info_hash", pv.info_hash);
            j.set("is_magnet", pv.is_magnet);
            j.set("file_list_known", pv.has_metadata);
            j.set("size_bytes", pv.size);
            j.set("already_added", pv.duplicate);
            j.set("private", pv.is_private);
            Json files = Json::array();
            for (const auto& f : pv.files) {
                Json x = Json::object();
                x.set("index", f.index);
                x.set("path", f.path);
                x.set("size_bytes", f.size);
                files.push(std::move(x));
            }
            j.set("files", std::move(files));
            Json safety = Json::array();
            for (const auto& n : pv.safety) {
                Json x = Json::object();
                x.set("severity", severity_name(n.severity));
                x.set("title", n.title);
                x.set("detail", n.detail);
                safety.push(std::move(x));
            }
            j.set("safety", std::move(safety));
            std::string what = pv.has_metadata ? std::format("{}, {} file{}", format_bytes(pv.size), pv.files.size(), pv.files.size() == 1 ? "" : "s")
                                               : std::string("magnet link; the size and file list arrive from peers after adding");
            std::string text = std::format("{} — {}{}{}", pv.name.empty() ? pv.info_hash : pv.name, what,
                                           pv.duplicate ? " (already added)" : "",
                                           pv.safety.empty() ? "" : std::format(". Safety: {}: {}", pv.safety.front().title, pv.safety.front().detail));
            return text_result(text, std::move(j));
        }
        req.save_path = args.get_string("save_path", "");
        req.paused = args.get_bool("paused", false);
        req.sequential = args.get_bool("sequential", false);
        if (const Json* only = args.find("only_files"); only && only->is_array() && pv.has_metadata) {
            size_t n = 0;
            for (const auto& f : pv.files) n = std::max(n, static_cast<size_t>(f.index) + 1);
            req.file_priorities.assign(n, 0);
            for (const auto& v : only->as_array())
                if (v.is_number() && v.as_int() >= 0 && static_cast<size_t>(v.as_int()) < n) req.file_priorities[static_cast<size_t>(v.as_int())] = 4;
        }
        for (const auto& n : pv.safety)
            if (n.severity >= Severity::problem && !args.get_bool("ignore_safety_warnings", false))
                return fail("Not added: Monsoon's safety scan flagged this torrent (" + n.title + ": " + n.detail +
                            "). Ask the user before adding it anyway.");
        if (Error e = client_.add(req)) return fail("Couldn't add: " + e.message());
        std::string hex = pv.info_hash.substr(0, 40);
        settle([&](const engine::SessionSnapshot& s) { return has(s, hex); });
        return text_result(std::format("Added {} ({}). Its id is {}.", pv.name.empty() ? std::string("the torrent") : pv.name,
                                       pv.size ? format_bytes(pv.size) : std::string("size known after metadata arrives"), pv.info_hash));
    }
    if (name == "pause_torrent" || name == "resume_torrent") {
        bool pause = name == "pause_torrent";
        if (to_lower(id) == "all") {
            pause ? client_.pause_all() : client_.resume_all();
            settle({});
            return text_result(pause ? "Paused everything." : "Resumed everything.");
        }
        const auto* t = find(id);
        if (!t) return fail("No single torrent matches \"" + id + "\".");
        pause ? client_.pause(t->id) : client_.resume(t->id);
        settle({});
        return text_result(std::format("{} {}.", pause ? "Paused" : "Resumed", t->name));
    }
    if (name == "force_start_torrent" || name == "reannounce_torrent" || name == "recheck_torrent" || name == "remove_torrent") {
        const auto* t = find(id);
        if (!t) return fail("No single torrent matches \"" + id + "\".");
        if (name == "force_start_torrent") client_.force_start(t->id);
        else if (name == "reannounce_torrent") client_.reannounce(t->id);
        else if (name == "recheck_torrent") client_.recheck(t->id);
        else client_.remove(t->id, args.get_bool("delete_files", false));
        std::string hex = t->id.hex(), tname = t->name;
        if (name == "remove_torrent") {
            settle([&](const engine::SessionSnapshot& s) { return !has(s, hex); });
            return text_result(std::format("Removed {}{}.", tname, args.get_bool("delete_files", false) ? " and deleted its files" : ""));
        }
        settle({});
        return text_result(std::format("Done: {} → {}.", name, t->name));
    }
    if (name == "list_feeds") {
        if (args.get_bool("refresh", false)) {
            // Check every feed now and wait (briefly) for the answers.
            client_.rss_refresh("");
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            for (int i = 0; i < 60; ++i) {
                auto s = client_.snapshot();
                bool busy = false;
                if (s->rss)
                    for (const auto& f : s->rss->feeds) busy |= f.refreshing;
                if (!busy) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(300));  // rule downloads, next snapshot
            snap = client_.snapshot();
        }
        Json out = Json::object();
        Json feeds = Json::array();
        std::string text;
        i64 now = snap->unix_time;
        if (snap->rss) {
            for (const auto& f : snap->rss->feeds) {
                Json fj = Json::object();
                fj.set("url", f.url);
                fj.set("title", f.title);
                fj.set("enabled", f.enabled);
                fj.set("status", !f.enabled ? "off" : f.refreshing ? "updating" : !f.error.empty() ? "error" : "ok");
                if (!f.error.empty()) fj.set("error", f.error);
                if (f.last_refresh) fj.set("updated_minutes_ago", (now - f.last_refresh) / 60);
                fj.set("item_count", static_cast<int>(f.items.size()));
                Json items = Json::array();
                for (size_t i = 0; i < f.items.size() && i < 15; ++i) {
                    const auto& it = f.items[i];
                    Json ij = Json::object();
                    ij.set("key", it.key);
                    ij.set("title", it.title);
                    if (it.pub_date) ij.set("hours_ago", (now - it.pub_date) / 3600);
                    if (it.size) ij.set("size", format_bytes(it.size));
                    if (it.seeders >= 0) ij.set("seeders", it.seeders);
                    if (it.downloaded) ij.set("downloaded", true);
                    if (!it.rule.empty()) ij.set("rule", it.rule);
                    items.push(std::move(ij));
                }
                fj.set("newest_items", std::move(items));
                feeds.push(std::move(fj));
                text += std::format("{} ({}): {} items{}\n", f.title, f.url, f.items.size(), f.error.empty() ? "" : ", error: " + f.error);
            }
        }
        out.set("feeds", std::move(feeds));
        Json rules = Json::array();
        if (snap->rss)
            for (const auto& r : snap->rss->rules) {
                Json rj = r.to_json();
                rules.push(std::move(rj));
                text += std::format("Rule {}: look for \"{}\"{}\n", r.name, r.must_contain, r.enabled ? "" : " (off)");
            }
        out.set("rules", std::move(rules));
        if (text.empty()) text = "No feeds or rules yet.";
        return text_result(text, std::move(out));
    }
    if (name == "add_feed") {
        if (Error e = client_.rss_add_feed(args.get_string("url", ""))) return fail(e.message());
        settle({});
        return text_result("Following it. Its items appear in list_feeds once it has been read (a few seconds).");
    }
    if (name == "remove_feed") {
        client_.rss_remove_feed(args.get_string("url", ""));
        settle({});
        return text_result("Removed the feed.");
    }
    if (name == "set_rss_rule") {
        engine::RssRule r;
        std::string old = args.get_string("rename_from", args.get_string("name", ""));
        if (snap->rss)
            for (const auto& x : snap->rss->rules)
                if (x.name == old) r = x;  // keep settings the call doesn't mention
        r.name = args.get_string("name", "");
        r.must_contain = args.get_string("look_for", r.must_contain);
        r.must_not_contain = args.get_string("skip", r.must_not_contain);
        r.episode_filter = args.get_string("episodes", r.episode_filter);
        r.smart_episode = args.get_bool("each_episode_once", r.smart_episode);
        r.save_path = args.get_string("save_path", r.save_path);
        r.category = args.get_string("category", r.category);
        r.add_paused = args.get_bool("add_paused", r.add_paused);
        r.enabled = args.get_bool("enabled", r.enabled);
        if (const Json* fl = args.find("feeds"); fl && fl->is_array()) {
            r.feeds.clear();
            for (const auto& u : fl->as_array())
                if (u.is_string()) r.feeds.push_back(u.as_string());
        }
        if (Error e = client_.rss_set_rule(r, old)) return fail(e.message());
        int matches = 0;
        if (snap->rss)
            for (const auto& f : snap->rss->feeds)
                for (const auto& it : f.items) {
                    engine::FeedItem fi;
                    fi.title = it.title;
                    fi.link = it.link;
                    fi.guid = it.key;
                    if (!it.downloaded && r.matches(fi, f.url)) ++matches;
                }
        settle({});
        return text_result(std::format("Saved rule \"{}\". {} item{} already in the feeds match; new matches download automatically.", r.name,
                                       matches, matches == 1 ? "" : "s"));
    }
    if (name == "remove_rss_rule") {
        client_.rss_remove_rule(args.get_string("name", ""));
        settle({});
        return text_result("Deleted the rule.");
    }
    if (name == "run_rss_rule") {
        int n = client_.rss_download_matching(args.get_string("name", ""));
        settle({});
        return text_result(std::format("Added {} torrent{}.", n, n == 1 ? "" : "s"));
    }
    if (name == "download_feed_item") {
        std::string feed = args.get_string("feed_url", ""), want = args.get_string("item", "");
        std::string key;
        if (snap->rss)
            for (const auto& f : snap->rss->feeds) {
                if (f.url != feed) continue;
                for (const auto& it : f.items) {
                    if (it.key == want) {
                        key = it.key;
                        break;
                    }
                    if (icontains(it.title, want)) {
                        if (!key.empty()) return fail("More than one item matches \"" + want + "\"; use its key.");
                        key = it.key;
                    }
                }
            }
        if (key.empty()) return fail("No item in that feed matches \"" + want + "\".");
        if (Error e = client_.rss_download(feed, key)) return fail(e.message());
        settle({});
        return text_result("Added it.");
    }
    if (name == "stream_file") {
        const auto* t = find(id);
        if (!t) return fail("No single torrent matches \"" + id + "\".");
        i64 idx = args.get_int("file_index", -1);
        if (idx < 0) return fail("file_index is required.");
        client_.stream_file(t->id, static_cast<int>(idx));
        settle({});
        return text_result(std::format("Streaming file {} of {}: its start and end come first. Path: {}", idx, t->name,
                                       client_.file_path(t->id, static_cast<int>(idx))));
    }
    if (name == "set_file_priorities") {
        const auto* t = find(id);
        if (!t) return fail("No single torrent matches \"" + id + "\".");
        client_.set_focus(t->id);
        std::shared_ptr<const engine::SessionSnapshot> s2;
        for (int i = 0; i < 40; ++i) {
            s2 = client_.snapshot();
            if (s2->focus && s2->focus->id == t->id) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (!s2 || !s2->focus || s2->focus->files.empty()) return fail("The file list isn't known yet.");
        size_t n = 0;
        for (const auto& f : s2->focus->files) n = std::max(n, static_cast<size_t>(f.index) + 1);
        std::vector<u8> prios(n, 4);
        for (const auto& f : s2->focus->files) prios[static_cast<size_t>(f.index)] = f.priority;
        if (const Json* files = args.find("files"); files && files->is_array())
            for (const auto& e : files->as_array()) {
                i64 idx = e.get_int("index", -1), pr = e.get_int("priority", 4);
                if (idx >= 0 && static_cast<size_t>(idx) < n) prios[static_cast<size_t>(idx)] = static_cast<u8>(std::clamp<i64>(pr, 0, 7));
            }
        client_.set_file_priorities(t->id, prios);
        return text_result("File priorities updated.");
    }
    if (name == "set_speed_limits") {
        auto s = client_.settings();
        if (const Json* d = args.find("download_kbps"); d && d->is_number()) s.down_limit = std::max<i64>(0, d->as_int()) * 1024;
        if (const Json* u = args.find("upload_kbps"); u && u->is_number()) s.up_limit = std::max<i64>(0, u->as_int()) * 1024;
        client_.apply_settings(s);
        if (const Json* sm = args.find("slow_mode"); sm && sm->is_bool()) {
            client_.set_alt_speed(sm->as_bool());
            s.alt_speed = sm->as_bool();
        }
        return text_result(std::format("Download limit {}, upload limit {}, slow mode {}.",
                                       s.down_limit ? format_rate(static_cast<double>(s.down_limit)) : std::string("none"),
                                       s.up_limit ? format_rate(static_cast<double>(s.up_limit)) : std::string("none"),
                                       s.alt_speed ? "on" : "off"));
    }
    if (name == "session_status") {
        Json j = Json::object();
        j.set("download_rate", format_rate(snap->down_rate));
        j.set("upload_rate", format_rate(snap->up_rate));
        int dl = 0, seed = 0, paused = 0, attention = 0;
        for (const auto& t : snap->torrents) {
            dl += t.activity == Activity::downloading || t.activity == Activity::metadata;
            seed += t.activity == Activity::seeding;
            paused += t.activity == Activity::paused;
            attention += t.health.level >= Severity::warning || t.activity == Activity::error;
        }
        j.set("torrents", static_cast<int>(snap->torrents.size()));
        j.set("downloading", dl);
        j.set("seeding", seed);
        j.set("paused", paused);
        j.set("needs_attention", attention);
        Json net = Json::object();
        net.set("listen_port", static_cast<int>(snap->net.listen_port));
        net.set("reachable", snap->net.reachability == engine::Reachability::open
                                 ? "yes"
                                 : snap->net.reachability == engine::Reachability::firewalled ? "no (firewalled)" : "unknown");
        net.set("port_forwarding", snap->net.port_map_text);
        net.set("dht_nodes", snap->net.dht_nodes + snap->net.dht_nodes_v6);
        net.set("connections", snap->net.connections);
        net.set("vpn_ok", snap->net.vpn_ok);
        net.set("proxy", snap->net.proxy);
        if (!snap->net.proxy_error.empty()) net.set("proxy_error", snap->net.proxy_error);
        j.set("network", std::move(net));
        Json disk = Json::object();
        disk.set("free_space", format_bytes(snap->disk.free_space));
        disk.set("disk_bound", snap->disk.disk_bound);
        j.set("disk", std::move(disk));
        j.set("slow_mode", snap->alt_speed);
        Json ev = Json::array();
        for (const auto& n : snap->notices) ev.push(n.text);
        j.set("recent_events", std::move(ev));
        std::string text = j.dump(2);
        return text_result(text, std::move(j));
    }
    return fail("Unknown tool: " + name);
}

Json McpServer::dispatch(const std::string& method, const Json& params, bool& is_error, int& error_code) {
    if (method == "initialize") {
        Json r = Json::object();
        std::string want = params.get_string("protocolVersion", "");
        std::string version = kProtocol;
        for (const char* v : kSupported)
            if (want == v) version = v;
        r.set("protocolVersion", version);
        Json caps = Json::object();
        Json tools = Json::object();
        tools.set("listChanged", false);
        caps.set("tools", std::move(tools));
        r.set("capabilities", std::move(caps));
        Json info = Json::object();
        info.set("name", "monsoon");
        info.set("title", "Monsoon");
        info.set("version", "0.1.0");
        r.set("serverInfo", std::move(info));
        r.set("instructions",
              "Monsoon is a BitTorrent client. Use list_torrents to see torrents and their health, diagnose_torrent to "
              "explain why one is slow, apply_fix to fix it, and preview_torrent before add_torrent so the user can see "
              "the safety scan. Ask before removing torrents or deleting files.");
        return r;
    }
    if (method == "ping") return Json::object();
    if (method == "tools/list") return tools_list();
    if (method == "tools/call") {
        bool tool_error = false;
        if (!client_.settings().agent_access) {
            Json r = text_result("Agent access is turned off in Monsoon (Settings → Automation → AI agents). Ask the user to turn it on.");
            r.set("isError", true);
            return r;
        }
        const Json* args = params.find("arguments");
        Json r = call_tool(params.get_string("name", ""), args && args->is_object() ? *args : Json::object(), tool_error);
        if (tool_error) r.set("isError", true);
        return r;
    }
    if (method == "resources/list") {
        Json r = Json::object();
        r.set("resources", Json::array());
        return r;
    }
    if (method == "prompts/list") {
        Json r = Json::object();
        r.set("prompts", Json::array());
        return r;
    }
    is_error = true;
    error_code = -32601;
    return Json(std::string("Method not found: ") + method);
}

std::string McpServer::handle(std::string_view line) {
    std::lock_guard lk(mu_);
    std::string err;
    auto msg = Json::parse(trim(line), &err);
    auto error_reply = [](const Json& id, int code, const std::string& message) {
        Json r = Json::object();
        r.set("jsonrpc", "2.0");
        r.set("id", id);
        Json e = Json::object();
        e.set("code", code);
        e.set("message", message);
        r.set("error", std::move(e));
        return r.dump(-1);
    };
    if (!msg || !msg->is_object()) return error_reply(Json(), -32700, "Parse error");
    std::string method = msg->get_string("method", "");
    const Json* id = msg->find("id");
    if (method.empty()) return {};  // a response to us (we never send requests)
    if (!id) return {};             // notification (e.g. notifications/initialized)
    const Json* params = msg->find("params");
    bool is_error = false;
    int code = 0;
    Json result = dispatch(method, params && params->is_object() ? *params : Json::object(), is_error, code);
    if (is_error) return error_reply(*id, code, result.is_string() ? result.as_string() : std::string("error"));
    Json r = Json::object();
    r.set("jsonrpc", "2.0");
    r.set("id", *id);
    r.set("result", std::move(result));
    return r.dump(-1);
}

}  // namespace mn::app
