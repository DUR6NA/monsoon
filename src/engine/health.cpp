#include "engine/health.hpp"

#include <algorithm>
#include <cmath>
#include <format>

#include "base/strings.hpp"

namespace mn::engine {

namespace {

std::string pct(double f) {
    if (f < 0.01 && f > 0) return "<1%";
    return std::format("{:.0f}%", f * 100.0);
}

struct Builder {
    std::vector<Finding> out;
    void add(std::string id, Severity sev, Stage stage, int impact, std::string title, std::string detail,
             FixKind fix = FixKind::none, std::string fix_label = {}) {
        Finding f;
        f.id = std::move(id);
        f.severity = sev;
        f.stage = stage;
        f.impact = impact;
        f.title = std::move(title);
        f.detail = std::move(detail);
        f.fix = fix;
        f.fix_label = std::move(fix_label);
        out.push_back(std::move(f));
    }
};

bool slow(const SwarmFacts& f) {
    // "Slow" relative to what this torrent has shown it can do, with an absolute floor.
    double best = std::max(f.down_rate_peak_recent, 256.0 * 1024);
    return f.down_rate < 0.5 * best;
}

void network_rules(const SwarmFacts& f, Builder& b) {
    if (f.vpn_binding_down) {
        b.add("vpn-down", Severity::problem, Stage::local, 1000, "Your VPN is disconnected",
              "Monsoon is bound to a network interface that's no longer available, so it stopped all traffic to "
              "avoid leaking your real address. It resumes automatically when the VPN reconnects.",
              FixKind::open_network_settings, "Network settings");
    }
    if (!f.proxy_error.empty()) {
        b.add("proxy-failing", Severity::problem, Stage::connection, 980, "Your proxy isn't working",
              std::format("Peer connections go through your proxy, and it keeps failing: {}. Check its address, port "
                          "and sign-in, or turn the proxy off.",
                          f.proxy_error),
              FixKind::open_network_settings, "Proxy settings");
    }
    if (f.network_down) {
        b.add("offline", Severity::problem, Stage::local, 990, "You're offline",
              "No network connection is available. Monsoon will reconnect automatically.");
    }
    if (!f.listen_ok) {
        b.add("listen-failed", Severity::problem, Stage::connection, 900,
              std::format("Couldn't open listening port {}", f.listen_port),
              std::format("Other peers can't connect to you: {}. Another program may be using the port.",
                          f.listen_error.empty() ? "the port is unavailable" : f.listen_error),
              FixKind::open_network_settings, "Choose another port");
    }
}

void discovery_rules(const SwarmFacts& f, Builder& b) {
    bool all_trackers_failed = f.trackers_total > 0 && f.trackers_working == 0 && f.trackers_failing >= f.trackers_total;
    bool starving = f.peers_known < 5 && f.peers_connected < 3;

    if (f.trackers_total == 0 && !f.dht_enabled && f.peers_known == 0) {
        b.add("no-sources", Severity::problem, Stage::discovery, 800, "This torrent has no way to find peers",
              "It has no trackers, and DHT and peer exchange are off (private torrent). Add the tracker URL "
              "from the site you got it from.",
              FixKind::none);
    }
    if (all_trackers_failed && starving) {
        std::string err = f.tracker_error_sample.empty() ? "" : std::format(" Last error: “{}”.", f.tracker_error_sample);
        if (f.is_private) {
            b.add("trackers-down", Severity::problem, Stage::discovery, 780,
                  "The private tracker isn't responding",
                  std::format("All {} tracker{} failed.{} Private torrents can only find peers through their own "
                              "tracker, so check your account on the site.",
                              f.trackers_total, f.trackers_total == 1 ? "" : "s", err),
                  FixKind::reannounce, "Try again");
        } else {
            b.add("trackers-down", Severity::warning, Stage::discovery, 600,
                  std::format("None of the {} trackers are responding", f.trackers_total),
                  std::format("{}Monsoon can still find peers through DHT, but backup trackers usually help a lot.", err.empty() ? "" : err.substr(1) + " "),
                  FixKind::add_trackers, "Add backup trackers");
        }
    }
    if (f.dht_enabled && f.dht_nodes == 0 && f.session_uptime > 90) {
        b.add("dht-unreachable", Severity::warning, Stage::discovery, 420, "Can't reach the DHT network",
              "Monsoon couldn't contact any DHT nodes, so it can only find peers through trackers. UDP traffic "
              "may be blocked by a firewall, router or VPN.",
              FixKind::open_network_settings, "Network settings");
    }
    if (f.swarm_seeds == 0 && f.swarm_leechers == 0 && f.peers_known == 0 && f.trackers_working > 0) {
        b.add("empty-swarm", Severity::problem, Stage::discovery, 700, "Nobody is sharing this torrent right now",
              std::format("The {} working tracker{} report 0 seeds and 0 peers.{}", f.trackers_working,
                          f.trackers_working == 1 ? "" : "s",
                          f.is_private ? "" : " Other trackers may know about more people."),
              f.is_private ? FixKind::none : FixKind::add_trackers, f.is_private ? "" : "Search more trackers");
    } else if (starving && f.seconds_active > 120 && !all_trackers_failed) {
        bool can_boost = !f.is_private && !f.auto_trackers_added;
        b.add("few-peers", Severity::warning, Stage::discovery, 520,
              f.peers_known == 0 ? "No peers found yet" : std::format("Only {} peer{} found", f.peers_known, f.peers_known == 1 ? "" : "s"),
              std::format("After {} Monsoon has found very few people sharing this torrent "
                          "(trackers {}, DHT {}, peer exchange {}, local network {}).",
                          format_duration(f.seconds_active), f.sources_tracker, f.sources_dht, f.sources_pex,
                          f.sources_lsd),
              can_boost ? FixKind::add_trackers : FixKind::reannounce,
              can_boost ? "Add backup trackers" : "Search again");
    }
}

void connection_rules(const SwarmFacts& f, Builder& b) {
    int failures = f.connect_timeouts + f.connect_refused + f.connect_other_failures + f.handshake_failures;
    // A failing proxy explains the failures on its own (see "proxy-failing").
    if (f.proxy_error.empty() && f.connect_attempts >= 10 && f.peers_connected < 4 && failures >= 0.8 * f.connect_attempts) {
        b.add("connect-failures", Severity::warning, Stage::connection, 560, "Most peers can't be reached",
              std::format("{} of {} connection attempts failed ({} timed out, {} refused). Many peers are behind "
                          "firewalls; if you're reachable yourself, they can connect to you instead.",
                          failures, f.connect_attempts, f.connect_timeouts, f.connect_refused),
              f.reachability == Reachability::firewalled ? FixKind::enable_port_mapping : FixKind::none,
              f.reachability == Reachability::firewalled ? "Fix reachability" : "");
    }
    if (f.reachability == Reachability::firewalled && f.session_uptime > 300) {
        if (!f.port_mapping_enabled) {
            b.add("firewalled", Severity::warning, Stage::connection, 450, "Other peers can't connect to you",
                  std::format("No incoming connections have reached port {}. Firewalled clients can only talk to "
                              "reachable peers, which roughly halves who you can download from. Automatic port "
                              "forwarding (UPnP / NAT-PMP) is turned off.",
                              f.listen_port),
                  FixKind::enable_port_mapping, "Turn on port forwarding");
        } else {
            std::string why = f.port_mapping_error.empty()
                                  ? "Your router didn't answer automatic port forwarding requests"
                                  : "Your router refused automatic port forwarding (" + f.port_mapping_error + ")";
            b.add("firewalled", Severity::warning, Stage::connection, 450, "Other peers can't connect to you",
                  std::format("No incoming connections have reached port {}. {}. Forward TCP and UDP port {} to "
                              "this computer in your router, or allow Monsoon through your firewall.",
                              f.listen_port, why, f.listen_port),
                  FixKind::open_network_settings, "How to fix");
        }
    }
    bool at_limit = f.connection_limit > 0 && f.peers_connected >= f.connection_limit * 95 / 100;
    if ((at_limit || f.global_connection_limit_hit) && f.connect_candidates > 10 && slow(f) &&
        f.peers_sending * 4 < std::max(f.peers_connected, 1)) {
        b.add("connection-limit", Severity::warning, Stage::connection, 380,
              f.global_connection_limit_hit ? "Global connection limit reached" : "Connection limit reached",
              std::format("Connected to {} peers (the limit) while {} more are waiting, and only {} of the "
                          "connected peers are sending data.",
                          f.peers_connected, f.connect_candidates, f.peers_sending),
              FixKind::raise_connection_limit, "Allow more connections");
    }
    if (f.encryption_mismatch >= 3) {
        b.add("encryption-policy", Severity::warning, Stage::connection, 300,
              std::format("{} peers were dropped by your encryption setting", f.encryption_mismatch),
              "Encryption is set to “required”, which rejects peers that don't support it. "
              "“Preferred” keeps encryption without losing them.",
              FixKind::open_network_settings, "Change setting");
    }
}

void exchange_rules(const SwarmFacts& f, Builder& b) {
    if (f.bytes_remaining > 0 && f.bytes_unavailable > 0 && f.seeds_connected == 0 && f.peers_connected > 0) {
        double frac = static_cast<double>(f.bytes_unavailable) / static_cast<double>(f.bytes_remaining);
        if (f.swarm_seeds == 0) {
            std::string what = frac >= 0.999 ? std::format("None of the remaining {} is", format_bytes(f.bytes_remaining))
                                             : std::format("{} of what's left ({}) isn't", pct(frac), format_bytes(f.bytes_unavailable));
            b.add("no-seeds", Severity::problem, Stage::exchange, 750,
                  std::format("Stalled: nobody has the missing {}", format_bytes(f.bytes_unavailable)),
                  std::format("{} available from any connected peer, and the trackers report no seeds. The download "
                              "can't finish until someone with the full file comes online. Monsoon keeps searching "
                              "and will continue automatically.",
                              what),
                  f.is_private ? FixKind::reannounce : FixKind::add_trackers,
                  f.is_private ? "Search again" : "Search more trackers");
        } else {
            b.add("seed-not-connected", Severity::warning, Stage::exchange, 540,
                  std::format("Waiting for a seed: {} isn't available from connected peers", pct(frac)),
                  f.swarm_seeds > 0
                      ? std::format("Trackers report {} seed{}, but none are connected yet. Monsoon is trying to "
                                    "reach them.",
                                    f.swarm_seeds, f.swarm_seeds == 1 ? "" : "s")
                      : std::string("None of the connected peers have these pieces. Monsoon keeps looking for "
                                    "peers that do."),
                  FixKind::reannounce, "Search again");
        }
    }
    if (f.peers_with_needed >= 3 && f.peers_unchoking_us * 4 < f.peers_with_needed && slow(f)) {
        bool low_upload = f.up_limit > 0 && f.up_limit < 50 * 1024;
        b.add("choked", Severity::warning, Stage::exchange, 480, "Peers are busy and not sending to you",
              std::format("{} peers have what you need, but only {} {} uploading to you. Peers give priority to "
                          "people who upload back{}.",
                          f.peers_with_needed, f.peers_unchoking_us, f.peers_unchoking_us == 1 ? "is" : "are",
                          low_upload ? std::format(", and your upload is capped at {}", format_rate(static_cast<double>(f.up_limit))) : ""),
              low_upload ? FixKind::raise_upload_limit : FixKind::none, low_upload ? "Raise upload limit" : "");
    }
}

void transfer_rules(const SwarmFacts& f, Builder& b) {
    if (f.down_limit > 0 && (f.down_rate >= 0.85 * static_cast<double>(f.down_limit) || f.peers_waiting_down_quota > 0)) {
        if (f.alt_speed_active) {
            b.add("alt-speed", Severity::info, Stage::transfer, 640,
                  std::format("Slow mode is limiting downloads to {}", format_rate(static_cast<double>(f.down_limit))),
                  "Alternative speed limits are on (manually or by the schedule).", FixKind::disable_alt_speed,
                  "Turn off slow mode");
        } else {
            b.add("download-cap", Severity::info, Stage::transfer, 620,
                  std::format("Limited by your download cap of {}", format_rate(static_cast<double>(f.down_limit))),
                  f.down_limit_is_global ? "The global download limit is the bottleneck, not the swarm."
                                         : "This torrent's download limit is the bottleneck, not the swarm.",
                  FixKind::remove_download_limit, "Remove limit");
        }
    }
    if (f.up_limit > 0 && f.up_limit < 10 * 1024 && f.activity == Activity::downloading) {
        b.add("upload-cap-low", Severity::warning, Stage::transfer, 400,
              std::format("Upload limit of {} is hurting downloads", format_rate(static_cast<double>(f.up_limit))),
              "BitTorrent peers favour people who upload back; a very low upload cap usually lowers download "
              "speed too. Even 50 KB/s makes a big difference.",
              FixKind::raise_upload_limit, "Raise upload limit");
    }
    if (f.peers_sending >= 2 && f.down_rate > 0 && f.down_rate / f.peers_sending < 20 * 1024 && f.down_rate < 512 * 1024 &&
        f.down_limit == 0) {
        bool can_boost = !f.is_private && !f.auto_trackers_added;
        b.add("slow-peers", Severity::info, Stage::transfer, 260,
              std::format("Connected peers are slow ({} each on average)", format_rate(f.down_rate / f.peers_sending)),
              "The people sharing this torrent have limited upload capacity. Finding more peers is the only way "
              "to go faster.",
              can_boost ? FixKind::add_trackers : FixKind::none, can_boost ? "Find more peers" : "");
    }
    if (f.web_seeds > 0 && f.web_seeds_failing == f.web_seeds) {
        b.add("web-seeds-down", Severity::info, Stage::transfer, 200,
              std::format("{} web seed{} unavailable", f.web_seeds, f.web_seeds == 1 ? " is" : "s are"),
              "The HTTP mirrors listed in this torrent aren't responding.");
    }
}

void local_rules(const SwarmFacts& f, Builder& b) {
    if (f.free_space > 0 && f.bytes_remaining > f.free_space) {
        b.add("disk-space", Severity::problem, Stage::local, 850, "Not enough disk space",
              std::format("This download needs {} more, but only {} is free on the destination drive.",
                          format_bytes(f.bytes_remaining), format_bytes(f.free_space)),
              FixKind::change_location, "Change location");
    }
    if (f.disk_bound || f.disk_write_ms_p95 > 750 || f.peers_waiting_on_disk > 3) {
        b.add("disk-slow", Severity::warning, Stage::local, 500, "Your disk can't keep up",
              std::format("Writes are taking {:.0f} ms (95th percentile). Downloading to a slow, nearly full, USB "
                          "or network drive limits speed.",
                          f.disk_write_ms_p95),
              FixKind::change_location, "Change location");
    }
    if (f.hash_failed_bytes >= 1024 * 1024) {
        b.add("corrupt-data", Severity::info, Stage::exchange, 150,
              std::format("{} of corrupt data discarded", format_bytes(f.hash_failed_bytes)),
              f.peers_banned > 0
                  ? std::format("Some peers sent data that failed verification. Monsoon re-downloaded it and banned "
                                "{} peer{}.",
                                f.peers_banned, f.peers_banned == 1 ? "" : "s")
                  : std::string("Some peers sent data that failed verification. Monsoon re-downloaded it."));
    }
}

// BEP 52: a v2 torrent opened from a magnet link gets its file list from
// peers but not the per-piece hashes, which have to be requested separately.
void piece_layer_rules(const SwarmFacts& f, Builder& b) {
    if (!f.fetching_piece_layers) return;
    const double frac = f.piece_layer_hashes_total
                            ? static_cast<double>(f.piece_layer_hashes_done) / static_cast<double>(f.piece_layer_hashes_total)
                            : 0.0;
    const std::string files = std::format("{} of {} file{}", f.piece_layer_files_done, f.piece_layer_files_total,
                                          f.piece_layer_files_total == 1 ? "" : "s");
    const std::string waiting =
        f.pieces_awaiting_layers == 0
            ? std::string()
            : std::format(" {} downloaded piece{} will be verified as soon as {} hashes arrive.", f.pieces_awaiting_layers,
                          f.pieces_awaiting_layers == 1 ? "" : "s", f.pieces_awaiting_layers == 1 ? "its" : "their");
    if (f.v2_peers == 0 && f.peers_connected > 0 && f.seconds_fetching_piece_layers > 30) {
        b.add("piece-layers-no-v2-peers", Severity::warning, Stage::exchange, 560,
              "Waiting for a peer that can send the file hashes",
              std::format("This BitTorrent v2 torrent came from a magnet link, so the hashes Monsoon checks each piece "
                          "against have to come from peers that support v2 ({} complete). None of the {} connected "
                          "peer{} do yet.{}",
                          files, f.peers_connected, f.peers_connected == 1 ? "" : "s", waiting),
              FixKind::fetch_piece_layers, "Look for v2 peers");
    } else if (f.v2_peers > 0 && f.piece_layer_refusals > 0 && f.seconds_since_piece_layer_progress > 60) {
        b.add("piece-layers-refused", Severity::warning, Stage::exchange, 550, "Peers aren't sending the file hashes",
              std::format("Monsoon still needs the piece hashes of this v2 torrent ({} complete, {}), but the {} v2 "
                          "peer{} rejected, ignored or botched {} request{}. It keeps asking new peers.{}",
                          files, pct(frac), f.v2_peers, f.v2_peers == 1 ? "" : "s", f.piece_layer_refusals,
                          f.piece_layer_refusals == 1 ? "" : "s", waiting),
              FixKind::fetch_piece_layers, "Ask again");
    } else {
        // Progress. It's the headline while it holds the download up.
        const int impact = f.pieces_awaiting_layers > 0 || f.down_rate <= 0 ? 610 : 250;
        b.add("fetching-piece-layers", Severity::info, Stage::exchange, impact,
              std::format("Fetching file hashes — {}", pct(frac)),
              std::format("Magnet links don't include the per-piece hashes of v2 torrents, so Monsoon asks peers for "
                          "them and checks each answer against the torrent: {} complete, {} request{} out to {} v2 "
                          "peer{}.{}",
                          files, f.piece_layer_requests, f.piece_layer_requests == 1 ? "" : "s", f.v2_peers,
                          f.v2_peers == 1 ? "" : "s", waiting));
    }
}

}  // namespace

std::string activity_label(Activity a) {
    switch (a) {
        case Activity::paused: return "Paused";
        case Activity::queued: return "Queued";
        case Activity::checking: return "Checking";
        case Activity::metadata: return "Fetching info";
        case Activity::downloading: return "Downloading";
        case Activity::seeding: return "Seeding";
        case Activity::finished: return "Completed";
        case Activity::moving: return "Moving";
        case Activity::error: return "Error";
    }
    return "";
}

Health diagnose(const SwarmFacts& f) {
    Health h;
    h.funnel.found = std::max(f.peers_known, f.peers_connected);
    h.funnel.connected = f.peers_connected;
    h.funnel.have_needed = f.peers_with_needed;
    h.funnel.sending = f.peers_sending;
    h.funnel.rate = f.down_rate;
    h.funnel.rate_cap = static_cast<double>(f.down_limit);

    Builder b;
    network_rules(f, b);

    switch (f.activity) {
        case Activity::error:
            b.add("error", Severity::problem, Stage::local, 950,
                  f.error_is_disk ? "Stopped by a disk error" : "Stopped by an error",
                  f.error.empty() ? "The torrent stopped unexpectedly." : f.error,
                  f.error_is_disk ? FixKind::retry_error : FixKind::retry_error, "Retry");
            break;
        case Activity::paused:
            h.level = Severity::info;
            h.headline = "Paused";
            h.subline = f.progress >= 1.0f ? "Complete" : std::format("{} done", pct(f.progress));
            break;
        case Activity::queued:
            h.level = Severity::info;
            h.headline = f.queue_position >= 0 ? std::format("Queued — #{} in line", f.queue_position + 1) : "Queued";
            h.subline = std::format("Waiting for a free slot ({} of {} downloads active)", f.active_downloads,
                                    f.active_download_slots);
            b.add("queued", Severity::info, Stage::local, 100, h.headline, h.subline, FixKind::force_start,
                  "Start now");
            break;
        case Activity::checking:
            h.level = Severity::info;
            h.headline = std::format("Checking files — {}", pct(f.check_progress));
            h.subline = "Verifying data already on disk";
            break;
        case Activity::moving:
            h.level = Severity::info;
            h.headline = "Moving files";
            h.subline = "Moving data to the new location";
            break;
        case Activity::metadata:
            discovery_rules(f, b);
            connection_rules(f, b);
            if (f.peers_connected > 0 && f.seconds_fetching_metadata > 60) {
                b.add("metadata-slow", Severity::warning, Stage::exchange, 450,
                      "Peers haven't sent the torrent's file list yet",
                      std::format("Connected to {} peer{} for {}, but none has shared the torrent info. Some "
                                  "clients don't support magnet links; Monsoon keeps trying others.",
                                  f.peers_connected, f.peers_connected == 1 ? "" : "s",
                                  format_duration(f.seconds_fetching_metadata)));
            }
            break;
        case Activity::downloading:
            discovery_rules(f, b);
            connection_rules(f, b);
            exchange_rules(f, b);
            transfer_rules(f, b);
            local_rules(f, b);
            piece_layer_rules(f, b);
            break;
        case Activity::seeding:
        case Activity::finished:
            if (f.reachability == Reachability::firewalled && f.session_uptime > 300 && f.activity == Activity::seeding) {
                b.add("firewalled-seed", Severity::info, Stage::connection, 200,
                      "Firewalled: fewer people can download from you",
                      std::format("No incoming connections have reached port {}, so only reachable peers can get "
                                  "data from you.",
                                  f.listen_port),
                      f.port_mapping_enabled ? FixKind::open_network_settings : FixKind::enable_port_mapping,
                      f.port_mapping_enabled ? "How to fix" : "Turn on port forwarding");
            }
            if (f.activity == Activity::seeding && f.up_limit > 0 &&
                (f.up_rate >= 0.85 * static_cast<double>(f.up_limit) || f.peers_waiting_up_quota > 0)) {
                b.add("upload-cap", Severity::info, Stage::transfer, 120,
                      std::format("Uploads limited to {}", format_rate(static_cast<double>(f.up_limit))),
                      "Your upload limit is the bottleneck for people downloading from you.",
                      FixKind::raise_upload_limit, "Raise limit");
            }
            break;
    }

    std::stable_sort(b.out.begin(), b.out.end(), [](const Finding& a, const Finding& c) {
        if (a.severity != c.severity) return a.severity > c.severity;
        return a.impact > c.impact;
    });
    h.findings = std::move(b.out);

    // Overall level and headline.
    const Finding* top = nullptr;
    for (const auto& fd : h.findings)
        if (fd.severity >= Severity::warning) {
            top = &fd;
            break;
        }
    if (top) {
        h.level = top->severity;
        h.bottleneck = top->stage;
        h.headline = top->title;
        h.subline = top->fix_label.empty() ? std::string() : top->fix_label;
        return h;
    }
    if (!h.headline.empty()) {
        // paused / queued / checking / moving: keep the state headline unless an info
        // finding about the network is more urgent.
        return h;
    }
    const Finding* info = h.findings.empty() ? nullptr : &h.findings.front();
    switch (f.activity) {
        case Activity::downloading:
        case Activity::metadata:
            if (f.activity == Activity::metadata) {
                h.level = Severity::info;
                h.headline = f.peers_connected > 0 ? "Fetching torrent info from peers" : "Looking for peers";
                h.subline = std::format("{} found · {} connected", f.peers_known, f.peers_connected);
            } else if (info && info->impact >= 600) {  // a cap is the binding constraint
                h.level = Severity::info;
                h.bottleneck = info->stage;
                h.headline = info->title;
                h.subline = info->detail;
            } else if (f.down_rate > 0) {
                h.level = Severity::good;
                h.headline = std::format("Downloading from {} of {} peers", f.peers_sending, f.peers_connected);
                h.subline = info ? info->title : std::string("No problems found");
            } else if (f.seconds_active < 45) {
                h.level = Severity::info;
                h.headline = f.peers_connected > 0 ? "Connecting to peers" : "Looking for peers";
                h.subline = std::format("{} found · {} connected", f.peers_known, f.peers_connected);
            } else {
                h.level = Severity::info;
                h.headline = "Waiting for peers to send data";
                h.subline = std::format("{} connected · {} have what you need", f.peers_connected, f.peers_with_needed);
            }
            break;
        case Activity::seeding:
            h.level = Severity::good;
            if (f.peers_interested_in_us == 0) {
                h.headline = "Seeding — nobody needs data right now";
                h.subline = std::format("Connected to {} peer{}", f.peers_connected, f.peers_connected == 1 ? "" : "s");
            } else {
                h.headline = std::format("Seeding to {} peer{}", f.peers_interested_in_us, f.peers_interested_in_us == 1 ? "" : "s");
                h.subline = info ? info->title : std::string("Sharing normally");
            }
            break;
        case Activity::finished:
            h.level = Severity::good;
            h.headline = "Completed";
            h.subline = "All selected files are downloaded";
            break;
        default:
            break;
    }
    return h;
}

}  // namespace mn::engine
