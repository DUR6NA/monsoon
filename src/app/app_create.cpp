// Create-torrent page: pick a file or folder, hash it on a worker thread, then
// save the .torrent, copy the magnet link and (optionally) start seeding it.
#include <atomic>
#include <format>
#include <functional>
#include <mutex>
#include <thread>

#include "app/app.hpp"
#include "base/fs.hpp"
#include "base/strings.hpp"
#include "engine/creator.hpp"

namespace mn::app {

using namespace mn::ui;

struct App::CreateJob {
    engine::CreateOptions opts;
    std::thread thread;
    std::atomic<u64> done{0}, total{0};
    std::atomic<bool> cancel{false}, finished{false};
    std::mutex m;
    std::string current_file;
    Error error;
    engine::CreateResult result;
    bool seeded = false;     // handed to the engine
    std::string saved_to;    // where the .torrent was saved

    ~CreateJob() {
        cancel = true;
        if (thread.joinable()) thread.join();
    }
};

namespace {
std::vector<std::string> words(const std::string& s) {
    std::vector<std::string> out;
    for (auto w : split(s, ' '))
        for (auto v : split(w, ','))
            if (!trim(v).empty()) out.emplace_back(trim(v));
    return out;
}

std::string parent_dir(const std::string& path) {
    std::string p = path;
    while (p.size() > 1 && (p.back() == '/' || p.back() == '\\')) p.pop_back();
    auto s = p.find_last_of("/\\");
    return s == std::string::npos ? std::string(".") : p.substr(0, s == 0 ? 1 : s);
}
}  // namespace

void App::draw_create(Rect r) {
    auto& p = ui_.p();
    const auto& c = ui_.c();
    const auto& ty = ui_.type();

    Rect in = r.inset({36, 30, 36, 24});
    Rect head = in.cut_top(70);
    p.text(head.top(40), "Create a torrent", ty.heading, c.text);
    p.text({head.x, head.y + 42, head.w, 20}, "Share a file or a folder. Monsoon hashes it and gives you a .torrent file and a magnet link.", ty.body, c.text_muted);
    in.cut_top(10);

    Rect panel = in.with_w(std::min(in.w, 880.f));
    if (create_content_h_ > 0) panel.h = std::min(panel.h, create_content_h_ + 48);  // hug the content (last frame's height)
    card(panel);
    Rect view = panel.inset({28, 24, 28, 24});
    u64 scroll_id = ui_.id("create-scroll");
    float scroll = ui_.scroll_begin(scroll_id, view, create_content_h_);
    p.push_clip(view.expand(4));
    Rect body{view.x, view.y - scroll, view.w, 1e6f};
    const float top = body.y;

    CreateJob* job = create_job_.get();
    // The form while choosing; only the progress, then only the result, once it runs.
    bool show_form = !job || (job->finished && job->error);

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
    auto big = TextStyle{22, FontWeight::regular, FontFamily::serif, -0.2f};
    auto base_name = [](std::string base) {
        while (!base.empty() && (base.back() == '/' || base.back() == '\\')) base.pop_back();
        if (auto s = base.find_last_of("/\\"); s != std::string::npos) base = base.substr(s + 1);
        return base;
    };

    if (show_form) {
        row("Files", "A single file, or a folder with everything inside it.", 420, [&](Rect cr) {
            Rect folder = cr.cut_right(84);
            cr.cut_right(6);
            Rect file = cr.cut_right(70);
            cr.cut_right(8);
            ui_.text_field(ui_.id("create-src"), cr, create_src_edit_, "Choose what to share", Icon::folder);
            if (ui_.button(ui_.id("create-file"), file, "File", ButtonKind::secondary) && on_choose_file)
                on_choose_file({"All files", "*"}, [this](std::string path) {
                    if (!path.empty()) create_src_edit_.set_text(path);
                });
            if (ui_.button(ui_.id("create-folder"), folder, "Folder", ButtonKind::secondary) && on_choose_folder)
                on_choose_folder([this](std::string path) {
                    if (!path.empty()) create_src_edit_.set_text(path);
                });
        });
        row("Format", "Hybrid works with every client and adds v2's per-file hashes. Use v1 only for old private trackers that ask for it.", 300,
            [&](Rect cr) { ui_.segmented(ui_.id("create-ver"), cr, create_version_, {"Hybrid", "v1", "v2"}); });
        row("Piece size", "Automatic aims for about 1,500 pieces. Bigger pieces mean a smaller .torrent file.", 200, [&](Rect cr) {
            ui_.select(ui_.id("create-piece"), cr, create_piece_,
                       {"Automatic", "16 KiB", "32 KiB", "64 KiB", "128 KiB", "256 KiB", "512 KiB", "1 MiB", "2 MiB", "4 MiB", "8 MiB", "16 MiB"});
        });
        row("Trackers", "Optional, separated by spaces. Without trackers, peers still find each other through DHT.", 420,
            [&](Rect cr) { ui_.text_field(ui_.id("create-trk"), cr, create_trackers_edit_, "udp://tracker.example.org:1337/announce"); });
        row("Web seeds", "Optional HTTP addresses that also serve these files.", 420,
            [&](Rect cr) { ui_.text_field(ui_.id("create-ws"), cr, create_seeds_edit_, "https://example.org/files/"); });
        row("Comment", "Shown to people who open the torrent.", 420,
            [&](Rect cr) { ui_.text_field(ui_.id("create-cmt"), cr, create_comment_edit_, "Optional"); });
        row("Private", "Only for private trackers: turns off DHT, peer exchange and local discovery for this torrent.", 44,
            [&](Rect cr) { ui_.toggle(ui_.id("create-priv"), cr.center_box(40, 24), create_private_); });
        row("Start seeding", "Add it to your torrents right away, seeding from where the files are.", 44,
            [&](Rect cr) { ui_.toggle(ui_.id("create-seed"), cr.center_box(40, 24), create_seed_); });

        body.cut_top(18);
        Rect btns = body.cut_top(36);
        std::string src(trim(create_src_edit_.text));
        bool go = ui_.button(ui_.id("create-go"), btns.cut_left(150), "Create torrent", ButtonKind::primary, Icon::count_, !src.empty());
        if (create_autostart_ && !src.empty()) {
            create_autostart_ = false;
            go = true;
        }
        if (go) {
            if (!fs::exists(src)) {
                create_msg_ = "That file or folder doesn't exist.";
            } else {
                create_msg_.clear();
                auto nj = std::make_shared<CreateJob>();
                nj->opts.source_path = src;
                nj->opts.version = create_version_ == 1 ? engine::TorrentVersion::v1
                                   : create_version_ == 2 ? engine::TorrentVersion::v2
                                                          : engine::TorrentVersion::hybrid;
                nj->opts.piece_length = create_piece_ > 0 ? (16u * 1024u) << (create_piece_ - 1) : 0;
                nj->opts.is_private = create_private_;
                for (const auto& t : words(create_trackers_edit_.text)) nj->opts.tracker_tiers.push_back({t});
                nj->opts.web_seeds = words(create_seeds_edit_.text);
                nj->opts.comment = std::string(trim(create_comment_edit_.text));
                CreateJob* raw = nj.get();
                nj->thread = std::thread([raw] {
                    engine::CreateResult res;
                    Error e = engine::create_torrent(raw->opts, res, [raw](const engine::CreateProgress& pr) {
                        raw->done = pr.bytes_done;
                        raw->total = pr.bytes_total;
                        {
                            std::lock_guard lk(raw->m);
                            raw->current_file = pr.current_file;
                        }
                        return !raw->cancel.load();
                    });
                    std::lock_guard lk(raw->m);
                    raw->error = e;
                    raw->result = std::move(res);
                    raw->finished = true;
                });
                create_job_ = std::move(nj);
            }
        }
        std::string msg = create_msg_;
        bool bad = true;
        if (msg.empty() && job && job->finished && job->error) {
            bad = job->error.code != Errc::aborted;
            msg = bad ? "Couldn't create it: " + job->error.message() : "Cancelled.";
        }
        if (!msg.empty()) {
            body.cut_top(12);
            p.text(body.cut_top(20), msg, ty.small, bad ? c.problem : c.text_muted);
        }
    } else if (!job->finished) {
        // Hashing.
        u64 done = job->done, total = job->total;
        float frac = total ? static_cast<float>(static_cast<double>(done) / static_cast<double>(total)) : 0.f;
        std::string file;
        {
            std::lock_guard lk(job->m);
            file = job->current_file;
        }
        p.text(body.cut_top(30), base_name(job->opts.source_path), big, c.text, {HAlign::left, VAlign::center, font::Ellipsis::middle});
        body.cut_top(6);
        Rect line = body.cut_top(22);
        ui_.spinner({line.x + 7, line.center().y}, 6, c.accent);
        p.text(line.inset({22, 0, 60, 0}), total ? std::format("Hashing {} of {}", format_bytes(done), format_bytes(total)) : "Reading the files…",
               ty.body_medium, c.text);
        p.text(line, format_percent(frac, false), ty.body, c.text_muted, {HAlign::right});
        body.cut_top(10);
        ui_.progress(body.cut_top(4), frac, c.accent, c.surface4);
        body.cut_top(8);
        p.text(body.cut_top(18), file, ty.small, c.text_faint, {HAlign::left, VAlign::center, font::Ellipsis::middle});
        body.cut_top(18);
        if (ui_.button(ui_.id("create-cancel"), body.cut_top(36).left(110), "Cancel", ButtonKind::secondary)) job->cancel = true;
    } else {
        // Done.
        bool again = false;
        {
            std::lock_guard lk(job->m);
            const auto& res = job->result;
            if (create_seed_ && !job->seeded) {
                job->seeded = true;
                engine::AddRequest req;
                req.torrent_bytes = Bytes(res.torrent.begin(), res.torrent.end());
                req.save_path = parent_dir(job->opts.source_path);
                if (Error e = client_.add(req)) create_msg_ = "Created, but couldn't start seeding: " + e.message();
            }
            std::string name = base_name(job->opts.source_path);
            if (name.empty()) name = res.info_hash_v1.empty() ? res.info_hash_v2 : res.info_hash_v1;
            Rect title = body.cut_top(30);
            p.icon(Icon::check_circle, {title.x, title.center().y - 10, 20, 20}, c.good, 2.f);
            p.text(title.inset({30, 0, 0, 0}), name, big, c.text, {HAlign::left, VAlign::center, font::Ellipsis::middle});
            body.cut_top(6);
            std::string facts = std::format("{} in {} file{} · {} pieces of {} · {}", format_bytes(res.total_size), res.num_files,
                                            res.num_files == 1 ? "" : "s", res.num_pieces, format_bytes(res.piece_length),
                                            job->opts.version == engine::TorrentVersion::hybrid ? "hybrid v1 + v2"
                                            : job->opts.version == engine::TorrentVersion::v2 ? "v2" : "v1");
            if (job->seeded && create_seed_ && create_msg_.empty()) facts += " · seeding";
            p.text(body.cut_top(20), facts, ty.body, c.text_muted);
            body.cut_top(20);

            p.text(body.cut_top(20), "Magnet link", ty.label, c.text_muted);
            body.cut_top(6);
            Rect ml = body.cut_top(36);
            Rect copy = ml.cut_right(96);
            ml.cut_right(8);
            p.fill_border(ml, ui_.theme().dark ? c.bg : c.surface1, ui_.m().radius_md, 1, c.border);
            p.text(ml.inset({12, 0, 12, 0}), res.magnet, ty.mono, c.text_muted, {HAlign::left, VAlign::center, font::Ellipsis::middle});
            if (ui_.button(ui_.id("create-copy"), copy, "Copy", ButtonKind::secondary, Icon::copy) && on_copy) {
                on_copy(res.magnet);
                ui_.toast("Magnet link copied", c.accent);
            }
            body.cut_top(20);
            Rect b2 = body.cut_top(36);
            if (ui_.button(ui_.id("create-save"), b2.cut_left(170), "Save .torrent file", ButtonKind::primary) && on_save_file) {
                std::shared_ptr<CreateJob> keep = create_job_;
                on_save_file(name + ".torrent", {"Torrent files", "torrent"}, [this, keep](std::string path) {
                    if (path.empty()) return;
                    if (!ends_with(to_lower(path), ".torrent")) path += ".torrent";
                    if (Error e = fs::write_file_atomic(path, keep->result.torrent)) {
                        create_msg_ = "Couldn't save it: " + e.message();
                    } else {
                        keep->saved_to = path;
                        ui_.toast("Saved " + path, ui_.c().good);
                    }
                });
            }
            b2.cut_left(8);
            if (!job->saved_to.empty() && ui_.button(ui_.id("create-reveal"), b2.cut_left(150), "Show in folder", ButtonKind::secondary) && on_reveal)
                on_reveal(job->saved_to);
            again = ui_.button(ui_.id("create-again"), b2.cut_right(150), "Create another", ButtonKind::ghost, Icon::plus);
            body.cut_top(12);
            if (!create_msg_.empty()) p.text(body.cut_top(18), create_msg_, ty.small, c.problem);
            else if (!job->saved_to.empty())
                p.text(body.cut_top(18), "Saved to " + job->saved_to, ty.small, c.text_faint, {HAlign::left, VAlign::center, font::Ellipsis::middle});
        }  // the job's lock is released before the job can go away
        if (again) {
            create_msg_.clear();
            create_src_edit_.set_text("");
            create_job_.reset();
        }
    }
    body.cut_top(8);
    create_content_h_ = body.y - top;
    p.pop_clip();
    ui_.scroll_end(scroll_id, view, create_content_h_);
}

}  // namespace mn::app
