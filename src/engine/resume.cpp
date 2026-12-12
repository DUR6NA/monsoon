#include "engine/resume.hpp"

#include "base/bencode.hpp"

namespace mn::engine {

std::string ResumeData::encode() const {
    BValue d = BValue::make_dict();
    d.set("format", "monsoon-resume-1");
    if (hashes.v1) d.set("info-hash", hashes.v1->view());
    if (hashes.v2) d.set("info-hash2", hashes.v2->view());
    d.set("name", name);
    d.set("save-path", save_path);
    if (!magnet_name.empty()) d.set("magnet-name", magnet_name);
    d.set("added", added_time);
    d.set("completed", completed_time);
    d.set("active-seconds", active_seconds);
    d.set("seeding-seconds", seeding_seconds);
    d.set("uploaded", uploaded);
    d.set("downloaded", downloaded);
    d.set("num-pieces", static_cast<u64>(have.size()));
    d.set("pieces", to_string(have.span()));
    std::string prios(file_priorities.begin(), file_priorities.end());
    d.set("file-priorities", prios);
    if (!renamed_files.empty()) {
        BValue r = BValue::make_list();
        for (const auto& [idx, path] : renamed_files) {
            BValue e = BValue::make_list();
            e.push(idx);
            e.push(path);
            r.push(std::move(e));
        }
        d.set("renamed", std::move(r));
    }
    BValue stamps = BValue::make_list();
    for (const auto& [size, mtime] : file_stamps) {
        BValue e = BValue::make_list();
        e.push(size);
        e.push(mtime);
        stamps.push(std::move(e));
    }
    d.set("file-stamps", std::move(stamps));
    BValue tr = BValue::make_list();
    for (const auto& t : trackers) {
        BValue e = BValue::make_dict();
        e.set("url", t.url);
        e.set("tier", t.tier);
        if (t.auto_added) e.set("auto", 1);
        if (t.user_added) e.set("user", 1);
        tr.push(std::move(e));
    }
    d.set("trackers", std::move(tr));
    if (!web_seeds.empty()) {
        BValue ws = BValue::make_list();
        for (const auto& w : web_seeds) ws.push(w);
        d.set("web-seeds", std::move(ws));
    }
    std::string p4, p6;
    for (const auto& ep : peers) ep.is_v4() ? ep.append_compact(p4) : ep.append_compact(p6);
    if (!p4.empty()) d.set("peers", p4);
    if (!p6.empty()) d.set("peers6", p6);
    d.set("paused", user_paused ? 1 : 0);
    d.set("force-started", force_started ? 1 : 0);
    d.set("sequential", sequential ? 1 : 0);
    d.set("queue-position", queue_position);
    d.set("down-limit", down_limit);
    d.set("up-limit", up_limit);
    d.set("max-connections", max_connections);
    if (!category.empty()) d.set("category", category);
    if (!tags.empty()) {
        BValue t = BValue::make_list();
        for (const auto& s : tags) t.push(s);
        d.set("tags", std::move(t));
    }
    d.set("boost-rounds", boost_rounds);
    d.set("seed-goal-reached", seed_goal_reached ? 1 : 0);
    return bencode(d);
}

std::optional<ResumeData> ResumeData::decode(ByteSpan data, Error* err) {
    BValue d;
    std::string perr;
    if (!bdecode(data, d, &perr) || !d.is_dict()) {
        if (err) *err = Error(Errc::protocol_error, "corrupt resume data: " + perr);
        return std::nullopt;
    }
    ResumeData r;
    if (const std::string* h = d.get_string("info-hash"); h && h->size() == 20) r.hashes.v1 = Hash20::from_span(as_bytes(*h));
    if (const std::string* h = d.get_string("info-hash2"); h && h->size() == 32) r.hashes.v2 = Hash32::from_span(as_bytes(*h));
    if (r.hashes.empty()) {
        if (err) *err = Error(Errc::protocol_error, "resume data has no info-hash");
        return std::nullopt;
    }
    auto str = [&](const char* k) {
        const std::string* s = d.get_string(k);
        return s ? *s : std::string();
    };
    auto num = [&](const char* k) { return d.get_int(k).value_or(0); };
    r.name = str("name");
    r.save_path = str("save-path");
    r.magnet_name = str("magnet-name");
    r.added_time = num("added");
    r.completed_time = num("completed");
    r.active_seconds = num("active-seconds");
    r.seeding_seconds = num("seeding-seconds");
    r.uploaded = static_cast<u64>(std::max<i64>(0, num("uploaded")));
    r.downloaded = static_cast<u64>(std::max<i64>(0, num("downloaded")));
    i64 np = num("num-pieces");
    if (np > 0 && np < (i64(1) << 31)) r.have = Bitfield::from_bytes(as_bytes(str("pieces")), static_cast<size_t>(np));
    std::string prios = str("file-priorities");
    r.file_priorities.assign(prios.begin(), prios.end());
    for (auto& p : r.file_priorities) p = std::min<u8>(p, 7);
    if (const auto* rl = d.get_list("renamed"))
        for (const auto& e : *rl)
            if (e.is_list() && e.as_list().size() == 2 && e.as_list()[0].is_int() && e.as_list()[1].is_string())
                r.renamed_files.emplace_back(static_cast<int>(e.as_list()[0].as_int()), e.as_list()[1].as_string());
    if (const auto* sl = d.get_list("file-stamps"))
        for (const auto& e : *sl)
            if (e.is_list() && e.as_list().size() == 2 && e.as_list()[0].is_int() && e.as_list()[1].is_int())
                r.file_stamps.emplace_back(static_cast<u64>(e.as_list()[0].as_int()), e.as_list()[1].as_int());
    if (const auto* tl = d.get_list("trackers"))
        for (const auto& e : *tl) {
            if (!e.is_dict() || !e.get_string("url")) continue;
            ResumeTracker t;
            t.url = *e.get_string("url");
            t.tier = static_cast<int>(e.get_int("tier").value_or(0));
            t.auto_added = e.get_int("auto").value_or(0) != 0;
            t.user_added = e.get_int("user").value_or(0) != 0;
            r.trackers.push_back(std::move(t));
        }
    if (const auto* wl = d.get_list("web-seeds"))
        for (const auto& e : *wl)
            if (e.is_string()) r.web_seeds.push_back(e.as_string());
    for (const auto& ep : Endpoint::parse_compact_list(as_bytes(str("peers")), IpAddress::Family::v4)) r.peers.push_back(ep);
    for (const auto& ep : Endpoint::parse_compact_list(as_bytes(str("peers6")), IpAddress::Family::v6)) r.peers.push_back(ep);
    r.user_paused = num("paused") != 0;
    r.force_started = num("force-started") != 0;
    r.sequential = num("sequential") != 0;
    r.queue_position = static_cast<int>(num("queue-position"));
    r.down_limit = std::max<i64>(0, num("down-limit"));
    r.up_limit = std::max<i64>(0, num("up-limit"));
    r.max_connections = static_cast<int>(std::max<i64>(0, num("max-connections")));
    r.category = str("category");
    if (const auto* tl = d.get_list("tags"))
        for (const auto& e : *tl)
            if (e.is_string()) r.tags.push_back(e.as_string());
    r.boost_rounds = static_cast<int>(num("boost-rounds"));
    r.seed_goal_reached = num("seed-goal-reached") != 0;
    return r;
}

}  // namespace mn::engine
