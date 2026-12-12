// Add-torrent and remove-torrent dialogs.
#include <format>

#include "app/app.hpp"
#include "base/fs.hpp"
#include "base/strings.hpp"
#include "engine/magnet.hpp"

namespace mn::app {

using namespace mn::ui;
using engine::Severity;

void App::draw_add_dialog() {
    u64 mid = ui_.id("add-dialog");
    if (!ui_.modal_open(mid)) {
        add_open_ = false;
        return;
    }
    // Re-preview when the source changes.
    std::string src(trim(add_source_.text));
    if (src != add_previewed_for_) {
        add_previewed_for_ = src;
        engine::AddRequest req;
        req.source = src;
        add_preview_ = src.empty() ? engine::AddPreview{} : client_.preview(req);
        add_selected_.assign(add_preview_.files.size(), true);
    }
    const auto& pv = add_preview_;
    float h = pv.ok ? 640.f : 300.f;
    ui_.modal(mid, "Add a torrent", {700, h}, [&](Rect body) {
        auto& p = ui_.p();
        const auto& c = ui_.c();
        const auto& ty = ui_.type();
        Rect in = body;
        Rect src_row = in.cut_top(40);
        Rect browse = src_row.cut_right(132);
        src_row.cut_right(10);
        if (!ui_.is_focused(ui_.id("add-src")) && add_source_.text.empty()) ui_.focus(ui_.id("add-src"));
        ui_.text_field(ui_.id("add-src"), src_row, add_source_, "Paste a magnet link, info hash or URL", Icon::magnet);
        if (ui_.button(ui_.id("add-browse"), browse, "Choose file", ButtonKind::secondary, Icon::file) && on_open_file) on_open_file();
        in.cut_top(18);
        if (!pv.ok) {
            // Both arms as string_view: mixing a literal and a std::string makes a temporary string.
            std::string_view hint = src.empty() ? std::string_view("Monsoon checks every torrent for disguised programs and other red flags before downloading anything.")
                                                : std::string_view(pv.error);
            auto lay = p.layout(hint, ty.body, in.w, {HAlign::left, VAlign::top, font::Ellipsis::none, font::Wrap::word, 0});
            p.draw_layout(*lay, {in.x, in.y}, src.empty() ? c.text_muted : c.problem);
            return;
        }
        // Name + size
        auto nl = p.layout(pv.name.empty() ? std::string("Unnamed torrent") : pv.name, TextStyle{22, FontWeight::regular, FontFamily::serif, -0.2f}, in.w,
                           {HAlign::left, VAlign::top, font::Ellipsis::end, font::Wrap::word, 2});
        p.draw_layout(*nl, {in.x, in.y}, c.text);
        in.cut_top(nl->height / p.scale() + 6);
        std::string meta = pv.has_metadata ? std::format("{} · {} file{}", format_bytes(pv.size), pv.files.size(), pv.files.size() == 1 ? "" : "s")
                                           : std::string("Magnet link · the file list arrives from peers after adding");
        if (pv.is_private) meta += " · private";
        if (pv.duplicate) meta += " · already in your list";
        p.text(in.cut_top(20), meta, ty.body, c.text_muted);
        in.cut_top(14);

        // Safety scan results (or reassurance).
        if (!pv.safety.empty()) {
            for (const auto& n : pv.safety) {
                Color sc = n.severity >= Severity::problem ? c.problem : c.warning;
                auto dl = p.layout(n.detail, ty.small, in.w - 48, {HAlign::left, VAlign::top, font::Ellipsis::none, font::Wrap::word, 3});
                float hh = 30 + dl->height / p.scale() + 10;
                Rect nr = in.cut_top(hh);
                p.fill_border(nr, sc.with_alpha(0.08f), ui_.m().radius_md, 1, sc.with_alpha(0.25f));
                p.icon(Icon::shield, {nr.x + 12, nr.y + 12, 16, 16}, sc, 2.f);
                p.text({nr.x + 38, nr.y + 8, nr.w - 48, 22}, n.title, ty.body_strong, sc);
                p.draw_layout(*dl, {nr.x + 38, nr.y + 30}, c.text_muted);
                in.cut_top(8);
            }
        } else if (pv.has_metadata) {
            Rect ok = in.cut_top(22);
            p.icon(Icon::shield, {ok.x, ok.center().y - 8, 16, 16}, c.good, 2.f);
            p.text(ok.inset({24, 0, 0, 0}), "Safety scan: nothing suspicious in the file list", ty.small, c.text_muted);
            in.cut_top(10);
        }

        // Footer first (fixed), files list takes the rest.
        Rect footer = in.cut_bottom(40);
        in.cut_bottom(14);
        Rect opts = in.cut_bottom(36);
        in.cut_bottom(10);
        Rect save = in.cut_bottom(40);
        in.cut_bottom(14);

        // File list
        if (pv.has_metadata && !pv.files.empty()) {
            p.fill_border(in, ui_.theme().dark ? c.surface1 : c.bg, ui_.m().radius_md, 1, c.border);
            float rh = 34;
            float ch = rh * static_cast<float>(pv.files.size()) + 8;
            u64 sid = ui_.id("add-files");
            float off = ui_.scroll_begin(sid, in, ch);
            for (size_t i = 0; i < pv.files.size(); ++i) {
                Rect fr{in.x + 12, in.y + 4 + rh * static_cast<float>(i) - off, in.w - 24, rh};
                if (fr.bottom() < in.y || fr.y > in.bottom()) continue;
                bool on = add_selected_[i];
                ui_.checkbox(ui_.id(std::format("addf{}", i)), fr.left(22), on);
                add_selected_[i] = on;
                Rect nm = fr.inset({30, 0, 90, 0});
                p.text(nm, pv.files[i].path, ty.body, on ? c.text : c.text_faint, {HAlign::left, VAlign::center, font::Ellipsis::middle});
                p.text(fr.right_part(84), format_bytes(pv.files[i].size), ty.small, c.text_faint, {HAlign::right});
            }
            ui_.scroll_end(sid, in, ch);
        }

        // Save location
        Rect sl = save;
        p.icon(Icon::folder, {sl.x, sl.center().y - 8, 16, 16}, c.text_muted, 2.f);
        Rect change = sl.cut_right(100);
        std::string where = add_save_path_.empty() ? client_.settings().download_dir : add_save_path_;
        std::string space = pv.free_space ? std::format("  ·  {} free", format_bytes(pv.free_space)) : std::string();
        p.text(sl.inset({26, 0, 10, 0}), where + space, ty.body, c.text, {HAlign::left, VAlign::center, font::Ellipsis::middle});
        if (ui_.button(ui_.id("add-change"), change.center_box(100, 32), "Change", ButtonKind::ghost) && on_choose_folder)
            on_choose_folder([this](std::string path) {
                if (!path.empty()) add_save_path_ = path;
            });

        // Options
        Rect o1 = opts.cut_left(opts.w * 0.5f);
        ui_.toggle(ui_.id("add-start"), o1.left(40), add_start_);
        p.text(o1.inset({48, 0, 0, 0}), "Start right away", ty.body, c.text);
        ui_.toggle(ui_.id("add-seq"), opts.left(40), add_sequential_);
        p.text(opts.inset({48, 0, 0, 0}), "Download in order (for streaming)", ty.body, c.text);

        // Footer
        u64 total_sel = 0;
        for (size_t i = 0; i < pv.files.size(); ++i)
            if (add_selected_[i]) total_sel += pv.files[i].size;
        if (pv.has_metadata) p.text(footer.left(footer.w - 280), std::format("{} selected", format_bytes(total_sel)), ty.body, c.text_muted);
        Rect add_btn = footer.cut_right(150);
        footer.cut_right(10);
        Rect cancel_btn = footer.cut_right(110);
        if (ui_.button(ui_.id("add-cancel"), cancel_btn, "Cancel", ButtonKind::ghost)) ui_.close_modal();
        bool safe = true;
        for (const auto& n : pv.safety)
            if (n.severity >= Severity::problem) safe = false;
        if (ui_.button(ui_.id("add-go"), add_btn, safe ? "Add torrent" : "Add anyway", safe ? ButtonKind::primary : ButtonKind::danger) ||
            (ui_.key_down_once(Key::enter) && in.w > 0 && safe)) {
            engine::AddRequest req;
            req.source = src;
            req.save_path = add_save_path_;
            req.paused = !add_start_;
            req.sequential = add_sequential_;
            if (pv.has_metadata) {
                for (bool b : add_selected_) req.file_priorities.push_back(b ? 4 : 0);
            }
            Error e = client_.add(req);
            if (e) {
                ui_.toast("Couldn't add: " + e.message(), c.problem);
            } else {
                ui_.toast(pv.name.empty() ? std::string("Added") : "Added “" + pv.name + "”", c.accent);
                ui_.close_modal();
                add_source_.set_text({});
                add_save_path_.clear();
            }
        }
    });
}

void App::draw_remove_dialog() {
    u64 mid = ui_.id("remove-dialog");
    if (!ui_.modal_open(mid) || !remove_target_) return;
    const engine::TorrentRow* t = nullptr;
    if (snap_)
        for (const auto& row : snap_->torrents)
            if (row.id == *remove_target_) t = &row;
    if (!t) {
        ui_.close_modal();
        return;
    }
    std::string name = t->name;
    ui_.modal(mid, "Remove torrent?", {520, 270}, [&](Rect body) {
        auto& p = ui_.p();
        const auto& c = ui_.c();
        const auto& ty = ui_.type();
        Rect in = body;
        auto lay = p.layout(name, ty.body_strong, in.w, {HAlign::left, VAlign::top, font::Ellipsis::middle, font::Wrap::none, 1});
        p.draw_layout(*lay, {in.x, in.y}, c.text);
        in.cut_top(30);
        p.text(in.cut_top(22), "It stops downloading and sharing, and leaves your list.", ty.body, c.text_muted);
        in.cut_top(14);
        Rect cb = in.cut_top(30);
        ui_.checkbox(ui_.id("rm-files"), cb, remove_files_, "Also delete the downloaded files");
        Rect footer = in.bottom_part(40);
        Rect go = footer.cut_right(140);
        footer.cut_right(10);
        if (ui_.button(ui_.id("rm-cancel"), footer.cut_right(110), "Cancel", ButtonKind::ghost)) ui_.close_modal();
        if (ui_.button(ui_.id("rm-go"), go, remove_files_ ? "Remove & delete" : "Remove", ButtonKind::danger)) {
            client_.remove(*remove_target_, remove_files_);
            if (selected_ && *selected_ == *remove_target_) {
                selected_.reset();
                client_.set_focus(std::nullopt);
            }
            remove_target_.reset();
            ui_.close_modal();
        }
    });
}

}  // namespace mn::app
