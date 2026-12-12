// The Monsoon application UI: screens and their state. Talks to the engine only
// through engine::Client and renders with the ui toolkit.
//
// Design: calm and editorial. A serif headline tells you how things are going,
// each torrent is one plain-language sentence with a single number and a
// hairline of progress, and the detail sheet reads like a short document.
#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "engine/client.hpp"
#include "ui/ui.hpp"

namespace mn::app {

enum class Filter : u8 { all, downloading, seeding, completed, paused, attention };
enum class InspectorTab : u8 { overview, health, peers, trackers, files };
enum class Page : u8 { torrents, settings };
enum class SortKey : u8 { queue, name, progress, down, up, eta, size, added };

struct AppOptions {
    bool demo = false;
    std::string theme = "system";   // system | light | dark
    bool system_dark = false;
};

class App {
public:
    App(ui::Ui& ui, engine::Client& client, AppOptions opts);

    void frame();

    void open_inputs(const std::vector<std::string>& magnets_or_paths);
    void set_system_dark(bool dark);

    // For screenshots / automation.
    void select_index(int i);
    void set_tab(InspectorTab t) { tab_ = t; }
    void set_filter(Filter f) { filter_ = f; }
    void open_add_dialog(std::string source);
    void open_settings(int section = -1) {
        page_ = Page::settings;
        if (section >= 0) settings_section_ = section;
    }
    bool dark() const { return dark_; }

    // Platform hooks (set by main).
    std::function<void()> on_open_file;
    std::function<void(std::string)> on_reveal;
    std::function<void(std::string)> on_open_path;
    std::function<void(std::function<void(std::string)>)> on_choose_folder;
    std::function<void()> on_register_handler;
    std::string renderer_info;

private:
    // Screens
    void draw_sidebar(ui::Rect r);
    void draw_home(ui::Rect r);
    void draw_hero(ui::Rect r);
    void draw_list(ui::Rect r);
    void draw_row(const engine::TorrentRow& t, ui::Rect r, bool selected, bool last);
    void draw_empty(ui::Rect r);
    void draw_sheet(ui::Rect area, const engine::TorrentRow& t);
    void draw_overview(ui::Rect r, const engine::TorrentRow& t, const engine::TorrentDetail* d);
    void draw_health(ui::Rect r, const engine::TorrentRow& t, const engine::TorrentDetail* d);
    void draw_peers(ui::Rect r, const engine::TorrentDetail* d);
    void draw_trackers(ui::Rect r, const engine::TorrentRow& t, const engine::TorrentDetail* d);
    void draw_files(ui::Rect r, const engine::TorrentRow& t, const engine::TorrentDetail* d);
    void draw_settings(ui::Rect r);
    void draw_add_dialog();
    void draw_remove_dialog();
    void handle_shortcuts();
    void row_menu(const engine::TorrentRow& t, ui::Vec2 at);

    // Visual building blocks
    void status_dot(const engine::TorrentRow& t, ui::Vec2 center, float radius);
    ui::Color state_color(const engine::TorrentRow& t) const;
    std::string sentence(const engine::TorrentRow& t) const;
    std::string narrative(const engine::TorrentRow& t) const;
    void figure(ui::Rect r, std::string_view label, std::string_view value);
    void funnel(ui::Rect r, const engine::Health& h);
    void piece_map(ui::Rect r, const std::vector<engine::PieceState>& cells);
    void sparkline(ui::Rect r, const std::vector<float>& values, ui::Color color);
    ui::Color severity_color(engine::Severity s) const;
    float card(ui::Rect r);
    void fix(const engine::Finding& f, const engine::TorrentRow* t);

    bool matches_filter(const engine::TorrentRow& t, Filter f) const;
    std::vector<const engine::TorrentRow*> visible_rows();
    const engine::TorrentRow* selected_row() const;
    void select(const std::optional<engine::TorrentId>& id);
    void apply_theme();

    ui::Ui& ui_;
    engine::Client& client_;
    AppOptions opts_;
    std::shared_ptr<const engine::SessionSnapshot> snap_;
    bool dark_ = false;

    Page page_ = Page::torrents;
    Filter filter_ = Filter::all;
    SortKey sort_ = SortKey::queue;
    bool sort_desc_ = false;
    InspectorTab tab_ = InspectorTab::overview;
    std::optional<engine::TorrentId> selected_;
    bool search_open_ = false;
    ui::TextEdit search_;

    // Add dialog
    bool add_open_ = false;
    ui::TextEdit add_source_;
    engine::AddPreview add_preview_;
    std::string add_previewed_for_;
    std::vector<bool> add_selected_;
    bool add_start_ = true;
    bool add_sequential_ = false;
    std::string add_save_path_;

    // Remove dialog
    std::optional<engine::TorrentId> remove_target_;
    bool remove_files_ = false;

    // Settings page state
    int settings_section_ = 0;
    engine::Settings settings_edit_;
    bool settings_loaded_ = false;
    ui::TextEdit down_limit_edit_, up_limit_edit_, port_edit_, dir_edit_;
};

}  // namespace mn::app
