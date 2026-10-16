#pragma once
// Draft: fixed-deck picks, plus map-feature telemetry for the roster model.
// Picks happen first thing in the turn so a fuel overrun can never cause a random pick.
// After the first pick (first draft turn has 10x fuel), the map is summarised once:
//   T|..|draft|mapfeat|w h team groups altars holes bushes walls spawn_altar
//   T|..|draft|mapgroup|id wolf elk gem gold mono gems goldv resp da de   (one per camp group)
// da/de = path distance from our/enemy spawn. tools/roster_data.py turns these into features.
#include <cambc.h>
#include <algorithm>
#include <span>
#include <optional>
#include <string_view>
#include <vector>
#include "champ.hpp"
#include "config.hpp"
#include "log.hpp"
#include "mapcache.hpp"
#include "plan.hpp"

inline void log_map_features() {
    auto& map = mapcache::get();
    const auto& from_ally = map.spawn_field();
    cambc::bitboard enemy_spawn = cambc::map::spawn_region(cambc::team::enemy);
    cambc::bitboard walls_for_enemy = (cambc::map::walls() | cambc::map::holes() | cambc::map::altars()
        | cambc::map::spawn_region(cambc::team::ally));
    auto from_enemy = mapcache::Cache::field_to(walls_for_enemy, enemy_spawn);

    // Spawn tiles and camp tiles are walls/roots in these fields: measure from the best neighbour.
    auto near = [](const cambc::distance_field& f, cambc::vec2 t) {
        int best = cambc::distance_field::unreachable;
        for (int dy = -1; dy <= 1; ++dy)
            for (int dx = -1; dx <= 1; ++dx) {
                const cambc::vec2 p = t + cambc::vec2{dx, dy};
                if (cambc::map::is_in_bounds(p)) best = std::min<int>(best, f.get(p));
            }
        return best;
    };

    int spawn_altar = cambc::distance_field::unreachable;
    const auto& to_altar = map.altar_field();
    for (auto p : map.ally_spawn.positions()) spawn_altar = std::min<int>(spawn_altar, to_altar.get(p));

    tel::emit("mapfeat", "w", map.width, "h", map.height, "team", cambc::draft::team_size(),
        "groups", int(map.groups.size()), "altars", int(map.altars.size()),
        "holes", cambc::map::holes().count(), "bushes", cambc::map::bushes().count(),
        "walls", cambc::map::walls().count(), "spawn_altar", spawn_altar);

    for (const auto& g : map.groups) {
        int wolf = 0, elk = 0, gem = 0, gold = 0, mono = 0;
        for (const auto& c : g.handle) {
            switch (c.kind()) {
            case cambc::camp_type::wolf: ++wolf; break;
            case cambc::camp_type::elk: ++elk; break;
            case cambc::camp_type::gem_cluster: ++gem; break;
            case cambc::camp_type::gold_cluster: ++gold; break;
            case cambc::camp_type::monolith: ++mono; break;
            }
        }
        int da = cambc::distance_field::unreachable, de = da;
        for (auto t : g.tiles) { da = std::min(da, near(from_ally, t)); de = std::min(de, near(*from_enemy, t)); }
        tel::emit("mapgroup", "id", g.id, "wolf", wolf, "elk", elk, "gem", gem, "gold", gold, "mono", mono,
            "gems", g.gems, "goldv", g.gold, "resp", g.respawn, "da", da, "de", de);
    }
}

// ---- Map plan (plan.hpp): computed here with the draft's spare fuel, read by every champion process.
namespace plan_draft {
inline plan::Plan P;

inline std::uint8_t clamp8(int v) { return std::uint8_t(std::clamp(v, 0, 255)); }

// Team-independent part, on the first draft turn (10x fuel): group distances and ward spots.
// Ward spots: trace the enemy's shortest path from each of our-side gem groups back to their spawn
// (down the enemy distance field); tiles 3-10 steps out from the group, weighted by its gems, are where
// a gank comes from. Keep the heaviest, at least a ward's vision radius apart.
inline void compute_static() {
    auto& map = mapcache::get();
    const int W = map.width;
    const auto sp = map.spawn_field().export_linear_buffer();
    const auto en = map.enemy_field().export_linear_buffer();
    const auto al = map.altar_field().export_linear_buffer();
    const int G = std::min<int>(int(map.groups.size()), 127);
    auto at = [&](const std::vector<std::uint16_t>& f, cambc::vec2 t) { return int(f[std::size_t(t.y) * W + t.x]); };
    P.groups = G;
    P.da.assign(G, 255); P.de.assign(G, 255); P.dalt.assign(G, 255);
    std::vector<std::pair<int, int>> visits;  // (tile index, weight)
    for (int g = 0; g < G; ++g) {
        int da = 1 << 20, de = 1 << 20, dl = 1 << 20;
        cambc::vec2 start = map.groups[g].anchor;
        for (auto t : map.groups[g].tiles) {
            da = std::min(da, at(sp, t)); dl = std::min(dl, at(al, t));
            if (at(en, t) < de) { de = at(en, t); start = t; }
        }
        P.da[g] = clamp8(da); P.de[g] = clamp8(de); P.dalt[g] = clamp8(dl);
        if (map.groups[g].gems == 0 || da > de + 2 || de >= 65535) continue;
        cambc::vec2 cur = start;
        for (int step = 1; step <= 10; ++step) {
            const int d = at(en, cur);
            if (d == 0) break;
            cambc::vec2 best = cur;
            int bd = d;
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx) {
                    const cambc::vec2 n = cur + cambc::vec2{dx, dy};
                    if (n.x < 0 || n.y < 0 || n.x >= W || n.y >= map.height) continue;
                    if (at(en, n) < bd) { bd = at(en, n); best = n; }
                }
            if (best == cur) break;
            cur = best;
            if (step >= 3) visits.push_back({cur.y * W + cur.x, int(map.groups[g].gems)});
        }
    }
    std::sort(visits.begin(), visits.end());
    std::vector<std::pair<int, int>> tiles;  // (weight, index), duplicates merged
    for (const auto& [i, w] : visits) {
        if (!tiles.empty() && tiles.back().second == i) tiles.back().first += w;
        else tiles.push_back({w, i});
    }
    std::sort(tiles.begin(), tiles.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    const int spacing = int(cambc::constants::ward_vision_radius);
    P.wards.clear();
    for (const auto& [w, i] : tiles) {
        const cambc::vec2 t{i % W, i / W};
        bool far = true;
        for (auto o : P.wards) far &= std::max(std::abs(o.x - t.x), std::abs(o.y - t.y)) > spacing;
        if (far) P.wards.push_back(t);
        if (int(P.wards.size()) >= plan::kMaxWards) break;
    }
}

// Opening plan, once our team is complete: each champion's first camp group from its base stats
// (closed-form clear estimate like champ::estimate); groups no one can clear alone get a pair.
inline void compute_opening(const std::vector<cambc::champion_draft>& team) {
    auto& map = mapcache::get();
    std::vector<int> types;
    for (auto d : team) {
        const int v = int(d);
        if (d == cambc::champion_draft::cassi_and_issac) { types.push_back(3); types.push_back(4); }
        else types.push_back(v < 3 ? v : v + 1);
    }
    struct C { int type; float hp, dpt; };
    std::vector<C> cs;
    for (int t : types) {
        const cambc::champion design{cambc::champion_type(t)};
        const auto st = design.base_stats();
        cs.push_back({t, st.base_health, st.base_strength * 1.125f + st.base_focus * 0.25f});
    }
    std::sort(cs.begin(), cs.end(), [](const C& a, const C& b) { return a.hp > b.hp; });
    struct M { float hp, str; };
    const int G = P.groups;
    std::vector<std::vector<M>> ms(G);
    for (int g = 0; g < G; ++g) {
        for (const auto& c : map.groups[g].handle)
            ms[g].push_back({mapcache::base_health(c.kind()), champ::camp_strength(c.kind())});
        std::sort(ms[g].begin(), ms[g].end(), [](const M& a, const M& b) { return a.str > b.str; });
    }
    auto est = [&](int g, float dpt, float& dmg) {  // turns to clear, damage taken
        float cum = 0; int t = 0; dmg = 0;
        for (const auto& m : ms[g]) { cum += m.hp; t = int(cum / std::max(1.0f, dpt)) + 1; dmg += m.str * float(t - 1); }
        return t;
    };
    std::vector<char> taken(G, 0), done(cs.size(), 0);
    P.open.fill(0);
    for (std::size_t i = 0; i < cs.size(); ++i) {
        if (done[i]) continue;
        int best = -1; float bs = 0;
        for (int g = 0; g < G; ++g) {
            if (taken[g] || map.groups[g].gems == 0) continue;
            float dmg;
            const int t = est(g, cs[i].dpt, dmg);
            if (dmg * 1.15f > cs[i].hp * 0.7f) continue;
            const float sc = float(map.groups[g].gems) / float(P.da[g] + t + 5);
            if (sc > bs) { bs = sc; best = g; }
        }
        if (best >= 0) { taken[best] = 1; done[i] = 1; P.open[cs[i].type] = std::uint8_t(best + 1); continue; }
        // Nothing solo: pair with the next free champion on the best group the two can clear together.
        std::size_t j = i + 1;
        while (j < cs.size() && done[j]) ++j;
        if (j >= cs.size()) continue;
        for (int g = 0; g < G; ++g) {
            if (taken[g] || map.groups[g].gems == 0) continue;
            float dmg;
            const int t = est(g, cs[i].dpt + cs[j].dpt, dmg);
            if (dmg * 1.15f / 2 > std::min(cs[i].hp, cs[j].hp) * 0.7f) continue;
            const float sc = float(map.groups[g].gems) / float(P.da[g] + t + 5);
            if (sc > bs) { bs = sc; best = g; }
        }
        if (best < 0) continue;
        taken[best] = 1; done[i] = done[j] = 1;
        P.open[cs[i].type] = P.open[cs[j].type] = std::uint8_t((best + 1) | 0x80);
    }
}

inline void submit() {
    const auto b = P.encode();
    cambc::draft_memory = b;
}
}  // namespace plan_draft

inline void play_draft() {
    static bool first = true, logged = false, opened = false;
    const auto mine = cambc::draft::current_draft(cambc::team::ally);
    // The pick this turn, decided before acting: draft memory can only be written before pick().
    auto choose = [&](const auto& deck) -> std::optional<cambc::champion_draft> {
        for (auto pick : deck)
            if (std::find(mine.begin(), mine.end(), pick) == mine.end()) return pick;
        return std::nullopt;
    };
    // First draft turn has 10x fuel: building the map cache (~100k) for the per-map deck is safe there.
    static const cfg::MapEntry* entry = cfg::map_entry(mapcache::get().id());
    std::optional<cambc::champion_draft> pick;
    if (entry && entry->deck_n > 0) pick = choose(std::span(entry->deck.data(), std::size_t(entry->deck_n)));
    else if (cambc::draft::team_size() == 3) pick = choose(cfg::deck3);
    else pick = choose(cfg::deck);

    if (!first) {
        // Later turns (100k): submit the plan before picking; add the opening once this pick completes the team.
        std::vector<cambc::champion_draft> team(mine.begin(), mine.end());
        if (pick) team.push_back(*pick);
        try {
            if (!opened && int(team.size()) >= cambc::draft::team_size()) {
                opened = true;
                plan_draft::compute_opening(team);
                tel::emit("planopen", "fuel_left", int(cambc::fuel_remaining()));
            }
            plan_draft::submit();
        } catch (const cambc::error& e) {
            tel::emit("planerr", "code", int(e.code()));
        }
    }
    if (pick) cambc::draft::pick(*pick);
    if (first) {
        // Pick first on the 10x turn, so a fuel overrun here can never cause a random pick; the plan
        // is submitted on the next draft turn.
        first = false;
        plan_draft::compute_static();
        tel::emit("planstatic", "groups", plan_draft::P.groups, "wards", int(plan_draft::P.wards.size()),
            "fuel_left", int(cambc::fuel_remaining()));
    }
    if (!logged) {
        logged = true;  // set first: an exception must not retry this on later (100k) draft turns
        log_map_features();
    }
}
