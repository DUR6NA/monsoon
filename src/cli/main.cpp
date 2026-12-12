// monsoon-cli: headless engine runner for testing and servers.
//
//   monsoon-cli add <magnet|file.torrent|url> [--dir DIR] [--seconds N] [--limit KBps] [--state DIR]
//
// Prints one status line per second with the Swarm Doctor's verdict.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#include "base/fs.hpp"
#include "base/log.hpp"
#include "base/strings.hpp"
#include "engine/session.hpp"

using namespace mn;

int main(int argc, char** argv) {
    if (argc < 3 || std::string(argv[1]) != "add") {
        std::fprintf(stderr, "usage: monsoon-cli add <magnet|file.torrent|url> [--dir DIR] [--seconds N] [--limit KBps] [--state DIR]\n");
        return 2;
    }
    std::string source = argv[2], dir = ".", state = "./monsoon-cli-state";
    int seconds = 60;
    i64 limit = 0;
    for (int i = 3; i + 1 < argc; i += 2) {
        std::string a = argv[i];
        if (a == "--dir") dir = argv[i + 1];
        else if (a == "--seconds") seconds = std::atoi(argv[i + 1]);
        else if (a == "--limit") limit = std::atoll(argv[i + 1]) * 1024;
        else if (a == "--state") state = argv[i + 1];
    }
    log::set_stderr(true);
    log::set_level(LogLevel::info);
    fs::create_directories(dir);
    std::string err;
    auto client = engine::make_session_client(state, dir, err);
    if (!client) {
        std::fprintf(stderr, "engine failed: %s\n", err.c_str());
        return 1;
    }
    auto s = client->settings();
    s.download_dir = dir;
    s.down_limit = limit;
    client->apply_settings(s);
    engine::AddRequest req;
    req.source = source;
    req.save_path = dir;
    if (Error e = client->add(req)) std::fprintf(stderr, "add: %s\n", e.message().c_str());
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    for (int t = 0; t < seconds; ++t) {
        auto snap = client->snapshot();
        for (const auto& r : snap->torrents) {
            std::printf("[%3ds] %-28.28s %-11s %6s  down %-10s up %-10s peers %2d+%-2d swarm %d/%d | %s\n", t, r.name.c_str(),
                        engine::activity_label(r.activity).c_str(), format_percent(r.progress, r.progress >= 1.f).c_str(),
                        format_rate(r.down_rate).c_str(), format_rate(r.up_rate).c_str(), r.peers, r.seeds, r.swarm_seeds,
                        r.swarm_peers, r.health.headline.c_str());
        }
        if (!snap->torrents.empty() && t % 10 == 9)
            std::printf("       net: port %u %s, dht %d nodes, %d connections, ext ip %s, port map: %s\n", snap->net.listen_port,
                        snap->net.listen_ok ? "ok" : "FAILED", snap->net.dht_nodes, snap->net.connections,
                        snap->net.external_ip.c_str(), snap->net.port_map_text.c_str());
        std::fflush(stdout);
        bool all_done = !snap->torrents.empty();
        for (const auto& r : snap->torrents)
            if (r.progress < 1.f || !r.has_metadata) all_done = false;
        if (all_done) {
            std::printf("complete.\n");
            break;
        }
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    client.reset();
    return 0;
}
