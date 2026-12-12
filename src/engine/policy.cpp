#include "engine/policy.hpp"

#include <algorithm>
#include <numeric>

namespace mn::engine::policy {

std::vector<bool> decide_queue(const std::vector<QueueEntry>& entries, const QueueLimits& lim) {
    std::vector<bool> active(entries.size(), false);
    std::vector<size_t> order(entries.size());
    std::iota(order.begin(), order.end(), size_t{0});
    std::stable_sort(order.begin(), order.end(),
                     [&](size_t a, size_t b) { return entries[a].position < entries[b].position; });

    auto unlimited = [](int v) { return v < 0; };
    int downloads = 0, seeds = 0, total = 0;

    // Force-started torrents run regardless of limits but still count.
    for (size_t i : order) {
        const auto& e = entries[i];
        if (e.user_paused || e.errored) continue;
        if (e.force_started) {
            active[i] = true;
            ++total;
            if (e.wants_download || e.checking) ++downloads;
            else ++seeds;
        }
    }
    // Downloads first (they matter most to the user), then seeds.
    for (int pass = 0; pass < 2; ++pass) {
        for (size_t i : order) {
            const auto& e = entries[i];
            if (active[i] || e.user_paused || e.errored || e.force_started) continue;
            bool is_download = e.wants_download || e.checking;
            if ((pass == 0) != is_download) continue;
            bool total_ok = unlimited(lim.max_total) || total < lim.max_total;
            if (is_download) {
                bool counts = !(lim.skip_stalled && e.stalled && !e.checking);
                bool slot_ok = unlimited(lim.max_downloads) || downloads < lim.max_downloads;
                if (counts) {
                    if (!slot_ok || !total_ok) continue;
                    ++downloads;
                    ++total;
                }
                // Stalled torrents stay active without taking a slot, so they keep
                // looking for peers and resume the moment a seed appears.
                active[i] = true;
            } else {
                bool slot_ok = unlimited(lim.max_seeds) || seeds < lim.max_seeds;
                if (!slot_ok || !total_ok) continue;
                ++seeds;
                ++total;
                active[i] = true;
            }
        }
    }
    return active;
}

ChokeResult decide_unchokes(const std::vector<ChokeCandidate>& peers, const ChokeOptions& o) {
    ChokeResult r;
    std::vector<const ChokeCandidate*> cand;
    for (const auto& p : peers)
        if (p.interested && !p.is_seed) cand.push_back(&p);
    if (cand.empty()) return r;

    if (o.seeding) {
        // Seeding: prefer peers we can upload to fastest, but guarantee every
        // unchoke at least ~30 s and favour peers that just arrived or are about
        // to finish (they help the swarm most).
        std::stable_sort(cand.begin(), cand.end(), [](const ChokeCandidate* a, const ChokeCandidate* b) {
            bool a_hold = a->unchoked && a->seconds_since_unchoke < 30;
            bool b_hold = b->unchoked && b->seconds_since_unchoke < 30;
            if (a_hold != b_hold) return a_hold;
            auto score = [](const ChokeCandidate* c) {
                double s = c->rate_to_them;
                if (c->their_progress < 0.05f || c->their_progress > 0.9f) s += 50.0 * 1024;
                if (c->unchoked && c->seconds_since_unchoke > 90) s *= 0.5;  // rotate long holders
                return s;
            };
            return score(a) > score(b);
        });
    } else {
        // Downloading: tit-for-tat — reciprocate the peers that give us the most.
        std::stable_sort(cand.begin(), cand.end(), [](const ChokeCandidate* a, const ChokeCandidate* b) {
            if (a->rate_from_them != b->rate_from_them) return a->rate_from_them > b->rate_from_them;
            return a->rate_to_them > b->rate_to_them;
        });
    }

    int slots = std::max(1, o.slots);
    for (const auto* c : cand) {
        if (static_cast<int>(r.unchoke.size()) >= slots) break;
        r.unchoke.push_back(c->key);
    }

    // Optimistic unchoke: one extra slot that rotates every 30 s, weighted
    // towards newly connected peers (3x), so newcomers can start trading.
    std::vector<const ChokeCandidate*> rest;
    for (const auto* c : cand)
        if (std::find(r.unchoke.begin(), r.unchoke.end(), c->key) == r.unchoke.end()) rest.push_back(c);
    if (rest.empty()) return r;
    u32 keep = 0;
    if (!o.rotate_optimistic && o.current_optimistic) {
        for (const auto* c : rest)
            if (c->key == o.current_optimistic) keep = c->key;
    }
    if (!keep) {
        u64 total_w = 0;
        for (const auto* c : rest) total_w += c->seconds_connected < 120 ? 3 : 1;
        u64 x = o.random_seed % std::max<u64>(total_w, 1);
        for (const auto* c : rest) {
            u64 w = c->seconds_connected < 120 ? 3 : 1;
            if (x < w) {
                keep = c->key;
                break;
            }
            x -= w;
        }
        if (!keep) keep = rest.front()->key;
    }
    r.optimistic = keep;
    r.unchoke.push_back(keep);
    return r;
}

int auto_upload_slots(int current, double up_rate, i64 up_limit, int peers_interested) {
    current = std::max(current, 2);
    if (peers_interested <= current) return std::max(2, std::min(current, peers_interested + 1));
    if (up_limit > 0 && up_rate >= 0.9 * static_cast<double>(up_limit)) return std::max(2, current);  // capped
    double per_slot = up_rate / current;
    if (per_slot > 30.0 * 1024) return std::min(current + 1, 64);
    if (per_slot < 4.0 * 1024 && current > 4) return current - 1;
    return current;
}

BoostActions decide_boost(const BoostFacts& f, bool auto_trackers) {
    BoostActions a;
    if (!f.downloading) return a;
    bool starving = f.peers_connected < 8 && f.peers_known < 30;
    bool stuck = f.seeds_missing && f.down_rate < 16 * 1024;
    bool trackers_dead = f.trackers_total == 0 || f.trackers_working == 0;

    // 1. Reannounce / DHT re-lookup when we're running out of peers to try.
    if ((starving || stuck) && f.connect_candidates < 5) {
        if (f.seconds_since_reannounce > 120) a.reannounce = true;
        if (!f.is_private && f.seconds_since_dht_lookup > 90) a.dht_lookup = true;
    }
    // 2. Add proven public trackers (never for private torrents).
    if (auto_trackers && !f.is_private && f.seconds_active > (f.has_metadata ? 45 : 30)) {
        bool need = (starving && (trackers_dead || f.seconds_active > 120)) || (stuck && f.seconds_active > 180);
        i64 cooldown = f.boost_rounds == 0 ? 0 : 600 * f.boost_rounds;  // 10, 20, 30 min...
        bool cool = f.seconds_since_boost < 0 || f.seconds_since_boost > cooldown;
        if (need && cool && f.boost_rounds < 4) {
            a.add_trackers = true;
            a.tracker_count = f.boost_rounds == 0 ? 12 : 8;
        }
    }
    // 3. Starving torrents with plenty of candidates but few connections: let
    //    them use more connections than the default share.
    if (f.connect_candidates > 50 && f.peers_connected < 20 && f.down_rate < 256 * 1024) a.raise_connection_limit = true;
    return a;
}

}  // namespace mn::engine::policy
