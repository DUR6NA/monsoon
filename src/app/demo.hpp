// Demo mode (`monsoon --demo`): a simulated session with torrents in every
// interesting state, diagnosed by the real Swarm Doctor. Used for UI
// development, screenshots and showing the app without touching the network.
// Implements the same Client interface as the real engine.
#pragma once

#include <memory>
#include <mutex>
#include <optional>

#include "engine/client.hpp"

namespace mn::app {

class DemoSession final : public engine::Client {
public:
    DemoSession();
    // Advances the simulation clock (seconds since start) and rebuilds the snapshot.
    void advance(double seconds);

    std::shared_ptr<const engine::SessionSnapshot> snapshot() const override;
    void set_snapshot_listener(std::function<void()> fn) override { listener_ = std::move(fn); }
    void set_focus(std::optional<engine::TorrentId> id) override;
    engine::AddPreview preview(const engine::AddRequest& req) override;
    Error add(const engine::AddRequest& req) override;
    void remove(const engine::TorrentId& id, bool delete_files) override;
    void pause(const engine::TorrentId& id) override;
    void resume(const engine::TorrentId& id) override;
    void force_start(const engine::TorrentId& id) override;
    void recheck(const engine::TorrentId& id) override;
    void reannounce(const engine::TorrentId&) override {}
    void pause_all() override;
    void resume_all() override;
    void queue_move(const engine::TorrentId&, int) override {}
    void set_file_priorities(const engine::TorrentId& id, std::vector<u8> priorities) override;
    void set_sequential(const engine::TorrentId&, bool) override {}
    void stream_file(const engine::TorrentId&, int) override {}
    void set_limits(const engine::TorrentId&, i64, i64) override {}
    void move_storage(const engine::TorrentId&, std::string) override {}
    void add_trackers(const engine::TorrentId&, std::vector<std::string>) override {}
    void set_category(const engine::TorrentId&, std::string) override {}
    void apply_fix(std::optional<engine::TorrentId> id, engine::FixKind fix) override;
    engine::Settings settings() const override { return settings_; }
    void apply_settings(const engine::Settings& s) override { settings_ = s; }
    void set_alt_speed(bool on) override { settings_.alt_speed = on; }
    std::string export_torrent(const engine::TorrentId&) override { return {}; }
    std::string file_path(const engine::TorrentId&, int) override { return {}; }

    struct Sim;

private:
    void rebuild();
    std::shared_ptr<Sim> sim_;
    mutable std::mutex mu_;
    std::shared_ptr<const engine::SessionSnapshot> snap_;
    std::optional<engine::TorrentId> focus_;
    double secs_ = 0;
    engine::Settings settings_;
    std::function<void()> listener_;
};

}  // namespace mn::app
