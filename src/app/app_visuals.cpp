// Shared visual pieces: status markers, plain-language sentences, figures,
// the swarm funnel, piece map. Flat colour only.
#include <algorithm>
#include <cmath>
#include <format>

#include "app/app.hpp"
#include "base/strings.hpp"

namespace mn::app {

using namespace mn::ui;
using engine::Activity;
using engine::Severity;
using engine::TorrentRow;

Color App::severity_color(Severity s) const {
    const auto& c = ui_.c();
    switch (s) {
        case Severity::good: return c.good;
        case Severity::info: return c.info;
        case Severity::warning: return c.warning;
        case Severity::problem: return c.problem;
    }
    return c.text_muted;
}

Color App::state_color(const TorrentRow& t) const {
    const auto& c = ui_.c();
    switch (t.activity) {
        case Activity::error: return c.problem;
        case Activity::paused:
        case Activity::queued: return c.text_faint;
        case Activity::checking:
        case Activity::moving: return c.info;
        case Activity::seeding:
        case Activity::finished: return c.ink;
        case Activity::metadata:
        case Activity::downloading:
            if (t.health.level == Severity::problem) return c.problem;
            if (t.health.level == Severity::warning) return c.warning;
            return c.accent;
    }
    return c.accent;
}

void App::status_dot(const TorrentRow& t, Vec2 center, float radius) {
    // A small square marker; downloading markers breathe gently while data flows.
    Color col = state_color(t);
    float s = radius * 2;
    ui_.p().fill({center.x - radius, center.y - radius, s, s}, col, 1.f);
    if (t.activity == Activity::downloading && t.down_rate > 0) {
        float ph = static_cast<float>(std::fmod(ui_.time(), 2.4) / 2.4);
        float a = 0.35f * (1.f - ph);
        float g = radius + 5.f * ph;
        ui_.p().stroke_rect({center.x - g, center.y - g, g * 2, g * 2}, col.fade(a), 1.5f, 1.f);
    }
}

std::string App::sentence(const TorrentRow& t) const {
    const auto& h = t.health;
    if (t.activity == Activity::error) return t.error.empty() ? h.headline : t.error;
    if (h.level >= Severity::warning) return h.headline;
    switch (t.activity) {
        case Activity::downloading: {
            int connected = t.peers + t.seeds;
            std::string s = h.funnel.sending > 0 ? std::format("Downloading from {} of {} peers", h.funnel.sending, connected)
                                                 : connected > 0 ? std::format("Connected to {} peers, waiting for data", connected)
                                                                 : std::string("Looking for peers");
            if (t.eta >= 0 && t.down_rate > 0) s += std::format("  ·  {} left", format_duration(t.eta));
            if (h.level == Severity::info && !h.findings.empty() && h.findings.front().impact >= 600) s = h.headline;
            return s;
        }
        case Activity::seeding:
            if (t.up_rate > 0) {
                int n = std::max(1, t.health.funnel.connected - t.seeds);
                return std::format("Sharing with {} {}", n, n == 1 ? "peer" : "peers");
            }
            return std::string("Sharing · nobody needs data right now");
        case Activity::finished: return "Done";
        case Activity::paused: return t.progress >= 1.f ? "Paused" : std::format("Paused at {}", format_percent(t.progress, false));
        case Activity::queued: return t.queue_position >= 0 ? std::format("Waiting for a free slot · #{} in line", t.queue_position + 1) : "Waiting for a free slot";
        case Activity::checking: return std::format("Checking files · {}", format_percent(t.check_progress, false));
        case Activity::metadata: return "Getting the file list from peers…";
        case Activity::moving: return "Moving files…";
        case Activity::error: break;
    }
    return h.headline;
}

std::string App::narrative(const TorrentRow& t) const {
    // A few plain sentences: what's happening, why, and what happens next.
    const auto& h = t.health;
    const engine::Finding* top = h.findings.empty() ? nullptr : &h.findings.front();
    if (t.activity == Activity::error) return (t.error.empty() ? std::string("This torrent stopped because of an error.") : t.error) + " Fix the cause and choose Retry.";
    if (h.level >= Severity::warning && top) return top->detail;
    switch (t.activity) {
        case Activity::downloading: {
            int connected = t.peers + t.seeds;
            std::string s = std::format("Downloading from {} of {} connected peers at {}.", h.funnel.sending, connected, format_rate(t.down_rate));
            if (top && top->impact >= 600) s += " " + top->detail;
            else s += " Nothing is holding it back";
            if (t.eta >= 0 && (!top || top->impact < 600)) s += std::format(" — it should be done in about {}.", format_duration(t.eta));
            else if (!top || top->impact < 600) s += ".";
            return s;
        }
        case Activity::seeding:
            return std::format("Finished and sharing with others at {}. You've uploaded {} — a ratio of {}.",
                               format_rate(t.up_rate), format_bytes(t.uploaded_total), format_ratio(t.ratio));
        case Activity::finished: return std::format("All {} are downloaded and verified.", format_bytes(t.size));
        case Activity::paused: return "Paused. Nothing is downloaded or shared until you resume it.";
        case Activity::queued: return h.subline + ". It starts automatically when another download finishes, or start it now.";
        case Activity::checking: return "Verifying the data already on disk, piece by piece, before downloading the rest.";
        case Activity::metadata: return "This was added from a magnet link, so Monsoon is first asking peers for the list of files. It usually takes a few seconds.";
        case Activity::moving: return "Moving the files to their new location.";
        case Activity::error: break;
    }
    return h.headline;
}

void App::fix(const engine::Finding& f, const TorrentRow* t) {
    std::optional<engine::TorrentId> id;
    if (t) id = t->id;
    switch (f.fix) {
        case engine::FixKind::open_network_settings:
            page_ = Page::settings;
            settings_section_ = 2;
            return;
        case engine::FixKind::change_location:
            if (on_choose_folder && id) {
                engine::TorrentId tid = *id;
                on_choose_folder([this, tid](std::string path) {
                    if (!path.empty()) client_.move_storage(tid, path);
                });
            }
            return;
        default:
            break;
    }
    client_.apply_fix(id, f.fix);
    std::string msg;
    switch (f.fix) {
        case engine::FixKind::add_trackers: msg = "Added backup trackers. Looking for more peers…"; break;
        case engine::FixKind::reannounce: msg = "Looking for more peers…"; break;
        case engine::FixKind::remove_download_limit: msg = "Download limit removed"; break;
        case engine::FixKind::raise_upload_limit: msg = "Upload limit raised"; break;
        case engine::FixKind::raise_connection_limit: msg = "Allowing more connections"; break;
        case engine::FixKind::enable_port_mapping: msg = "Port forwarding turned on"; break;
        case engine::FixKind::disable_alt_speed: msg = "Slow mode off"; break;
        case engine::FixKind::retry_error: msg = "Retrying…"; break;
        case engine::FixKind::force_start: msg = "Starting now"; break;
        default: break;
    }
    if (!msg.empty()) ui_.toast(msg, ui_.c().accent);
}

void App::figure(Rect r, std::string_view label, std::string_view value) {
    auto& p = ui_.p();
    p.text(r.top(24), value, TextStyle{20, FontWeight::semibold, FontFamily::sans, -0.3f}, ui_.c().text);
    p.text({r.x, r.y + 28, r.w, 18}, label, ui_.type().small, ui_.c().text_faint);
}

void App::sparkline(Rect r, const std::vector<float>& values, Color color) {
    if (values.size() < 2) return;
    float mx = 0;
    for (float v : values) mx = std::max(mx, v);
    ui_.p().wave(r, values, mx * 1.1f, color, Color::transparent(), 1.25f);
}

void App::piece_map(Rect r, const std::vector<engine::PieceState>& cells) {
    auto& p = ui_.p();
    const auto& c = ui_.c();
    p.fill(r, c.piece_missing);
    if (cells.empty()) return;
    float cw = r.w / static_cast<float>(cells.size());
    size_t i = 0;
    while (i < cells.size()) {
        size_t j = i;
        while (j < cells.size() && cells[j] == cells[i]) ++j;
        Color col;
        switch (cells[i]) {
            case engine::PieceState::have: col = c.piece_have; break;
            case engine::PieceState::partial: col = c.piece_partial; break;
            case engine::PieceState::requested: col = c.piece_requested; break;
            case engine::PieceState::unavailable: col = c.piece_unavailable; break;
            case engine::PieceState::missing: col = Color::transparent(); break;
        }
        if (col.a > 0) p.fill({r.x + cw * static_cast<float>(i), r.y, cw * static_cast<float>(j - i), r.h}, col);
        i = j;
    }
}

void App::funnel(Rect r, const engine::Health& h) {
    // Four stages as a stepped, flat bar chart: each bar's length is the share of
    // peers that made it to that stage. The narrowest point is labelled.
    auto& p = ui_.p();
    const auto& c = ui_.c();
    const auto& t = ui_.type();
    struct Stage {
        const char* label;
        int value;
        engine::Stage stage;
    };
    Stage stages[] = {
        {"Found", h.funnel.found, engine::Stage::discovery},
        {"Connected", h.funnel.connected, engine::Stage::connection},
        {"Have what you need", h.funnel.have_needed, engine::Stage::exchange},
        {"Sending to you", h.funnel.sending, engine::Stage::transfer},
    };
    int mx = std::max(1, h.funnel.found);
    float row_h = 34;
    float label_w = 150, value_w = 48;
    for (int i = 0; i < 4; ++i) {
        const Stage& s = stages[i];
        Rect row{r.x, r.y + row_h * static_cast<float>(i), r.w, row_h};
        bool neck = h.bottleneck == s.stage && h.level >= Severity::warning;
        Color col = neck ? severity_color(h.level) : (i == 3 ? c.accent : c.ink.fade(0.75f - 0.12f * static_cast<float>(i)));
        p.text(row.left(label_w), s.label, t.body, neck ? col : c.text_muted);
        Rect bar{row.x + label_w, row.center().y - 5, row.w - label_w - value_w, 10};
        float frac = std::clamp(static_cast<float>(s.value) / static_cast<float>(mx), 0.f, 1.f);
        float a = ui_.anim().animate(ui_.id(std::string("funnel") + std::to_string(i)), frac, 10.f);
        p.fill(bar, c.surface4.fade(0.6f));
        if (a > 0.001f) p.fill(bar.with_w(std::max(2.f, bar.w * a)), col);
        p.text(row.right_part(value_w), std::to_string(s.value), t.body_strong, neck ? col : c.text, {HAlign::right});
    }
    if (h.bottleneck != engine::Stage::none && h.level >= Severity::warning) {
        const char* where = "";
        switch (h.bottleneck) {
            case engine::Stage::discovery: where = "Bottleneck: finding peers"; break;
            case engine::Stage::connection: where = "Bottleneck: connecting to peers"; break;
            case engine::Stage::exchange: where = "Bottleneck: what peers have and share"; break;
            case engine::Stage::transfer: where = "Bottleneck: transfer speed"; break;
            case engine::Stage::local: where = "Bottleneck: this computer"; break;
            case engine::Stage::none: break;
        }
        p.text({r.x, r.y + row_h * 4 + 6, r.w, 18}, where, t.small, severity_color(h.level));
    }
}

}  // namespace mn::app
