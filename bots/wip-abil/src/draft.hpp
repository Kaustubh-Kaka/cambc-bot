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
#include <string_view>
#include "config.hpp"
#include "log.hpp"
#include "mapcache.hpp"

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

inline void play_draft() {
    static bool wrote = false, logged = false;
    if (!wrote) { cambc::draft_memory = std::string_view("main-bot v1"); wrote = true; }
    const auto mine = cambc::draft::current_draft(cambc::team::ally);
    auto pick_from = [&](const auto& deck) {
        for (auto pick : deck) {
            if (std::find(mine.begin(), mine.end(), pick) != mine.end()) continue;
            cambc::draft::pick(pick);
            return;
        }
    };
    // First draft turn has 10x fuel: building the map cache (~100k) for the per-map deck is safe there.
    static const cfg::MapEntry* entry = cfg::map_entry(mapcache::get().id());
    if (entry && entry->deck_n > 0) pick_from(std::span(entry->deck.data(), std::size_t(entry->deck_n)));
    else if (cambc::draft::team_size() == 3) pick_from(cfg::deck3);
    else pick_from(cfg::deck);
    if (!logged) {
        logged = true;  // set first: an exception must not retry this on later (100k) draft turns
        log_map_features();
    }
}
