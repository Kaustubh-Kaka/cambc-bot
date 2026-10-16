#pragma once
// Static map knowledge, built once per process and cached for the whole match.
// Camp groups get deterministic ids (sorted by first spawn tile) so every ally
// process, and the draft, agree on numbering for shared/draft memory.
#include <cambc.h>
#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace mapcache {

using cambc::vec2;

struct Group {
    int id;
    cambc::map::camp_group handle;
    std::vector<vec2> tiles;     // monster spawn tiles, row-major order
    vec2 anchor;                 // first tile; sort key and display point
    std::uint32_t gems, gold;
    int respawn;                 // longest member cooldown
    int monsters;                // members that can attack
    float hp;                    // total base HP to clear
    bool has_monolith;
};

// Base HP per camp type (GameRules). Avoids one engine call per camp during build.
inline float base_health(cambc::camp_type t) {
    switch (t) {
    case cambc::camp_type::wolf: return 1350;
    case cambc::camp_type::elk: return 2400;
    case cambc::camp_type::monolith: return 20000;
    default: return 500;  // gem/gold cluster
    }
}

struct Cache {
    int width = 0, height = 0;
    cambc::bitboard walls;       // terrain an ordinary move can never enter
    cambc::bitboard ally_spawn;
    std::vector<vec2> altars;
    std::vector<Group> groups;

    // Lazily computed distance fields over static terrain only.
    std::unique_ptr<cambc::distance_field> to_altar;   // to any tile in tribute range of an altar
    std::unique_ptr<cambc::distance_field> to_spawn;   // to any ally spawn tile
    std::unique_ptr<cambc::distance_field> to_enemy;   // to any enemy spawn tile (wards)
    std::vector<std::unique_ptr<cambc::distance_field>> to_group;
    std::vector<std::vector<std::uint16_t>> to_group_lin;  // local copies: get() is a ~70-fuel host call

    void build() {
        width = cambc::map::width();
        height = cambc::map::height();
        walls = cambc::map::walls() | cambc::map::holes() | cambc::map::altars()
            | cambc::map::spawn_region(cambc::team::enemy);
        ally_spawn = cambc::map::spawn_region(cambc::team::ally);
        altars = cambc::map::altars().positions();

        for (const auto& g : cambc::map::camp_groups()) {
            std::vector<vec2> tiles;
            float hp = 0;
            int monsters = 0;
            bool monolith = false;
            for (const auto& c : g) {
                tiles.push_back(c.spawn_position());
                hp += base_health(c.kind());
                if (!c.is_gem_cluster() && !c.is_gold_cluster()) ++monsters;
                monolith |= c.is_monolith();
            }
            std::sort(tiles.begin(), tiles.end(), [](vec2 a, vec2 b) { return a.y != b.y ? a.y < b.y : a.x < b.x; });
            groups.push_back(Group{0, g, tiles, tiles.front(), g.gem_value(), g.gold_value(),
                g.max_respawn_timer(), monsters, hp, monolith});
        }
        std::sort(groups.begin(), groups.end(), [](const Group& a, const Group& b) {
            return a.anchor.y != b.anchor.y ? a.anchor.y < b.anchor.y : a.anchor.x < b.anchor.x;
        });
        for (int i = 0; i < int(groups.size()); ++i) groups[i].id = i;
        to_group.resize(groups.size());
        to_group_lin.resize(groups.size());
    }

    // Map identity for per-map tables: FNV-1a over size, altars and camp tiles (absolute coordinates,
    // so both teams agree). Bush/wall edits (tools/map_variants.py) keep it, so variants share the id.
    std::uint32_t id() const {
        std::uint32_t h = 2166136261u;
        auto mix = [&](int v) { h = (h ^ std::uint32_t(v & 0xffff)) * 16777619u; };
        mix(width); mix(height);
        std::vector<vec2> a = altars;
        std::sort(a.begin(), a.end(), [](vec2 p, vec2 q) { return p.y != q.y ? p.y < q.y : p.x < q.x; });
        for (auto p : a) { mix(p.x); mix(p.y); }
        for (const auto& g : groups) for (auto t : g.tiles) { mix(t.x); mix(t.y); }
        return h;
    }

    static std::unique_ptr<cambc::distance_field> field_to(const cambc::bitboard& walls, const cambc::bitboard& roots) {
        auto field = std::make_unique<cambc::distance_field>();
        cambc::bitboard visited;
        field->compute(walls, roots, visited);
        return field;
    }

    const cambc::distance_field& altar_field() {
        if (!to_altar) {
            cambc::bitboard roots;
            for (auto a : altars) roots.draw_chebyshev(a, cambc::constants::submit_gems_range);
            roots &= ~walls;
            to_altar = field_to(walls, roots);
        }
        return *to_altar;
    }

    const cambc::distance_field& spawn_field() {
        if (!to_spawn) to_spawn = field_to(walls, ally_spawn);
        return *to_spawn;
    }

    // Distance to the enemy spawn (their spawn region is a wall for us, so it is made the root here).
    const cambc::distance_field& enemy_field() {
        if (!to_enemy) {
            const cambc::bitboard enemy = cambc::map::spawn_region(cambc::team::enemy);
            to_enemy = field_to(walls & ~enemy, enemy);
        }
        return *to_enemy;
    }

    // Spend spare fuel on one missing field per call (end of turn). Returns true when all exist.
    bool warm(std::uint64_t spare_needed) {
        for (int i = 0; i < int(groups.size()); ++i) {
            if (to_group[i]) continue;
            if (cambc::fuel_remaining() < spare_needed) return false;
            (void)group_field(i);
            return false;
        }
        return true;
    }

    bool has_group_field(int id) const { return bool(to_group[id]); }

    // Path distance if the field exists, else Chebyshev distance (a lower bound).
    int group_distance(int id, vec2 from) const {
        if (to_group[id]) return to_group_lin[id][std::size_t(from.y) * width + from.x];
        int best = 1 << 20;
        for (auto t : groups[id].tiles) best = std::min<int>(best, int(t.chebyshev_distance(from)));
        return best;
    }

    // Distance to the group's spawn tiles. Monsters stand on them, so they are roots, not walls.
    const cambc::distance_field& group_field(int id) {
        if (!to_group[id]) {
            cambc::bitboard roots;
            for (auto t : groups[id].tiles) roots.set(t);
            to_group[id] = field_to(walls & ~roots, roots);
            to_group_lin[id] = to_group[id]->export_linear_buffer();
        }
        return *to_group[id];
    }
};

inline Cache& get() {
    static Cache cache = [] { Cache c; c.build(); return c; }();
    return cache;
}

// Step one tile down a static distance field, avoiding currently visible occupants.
// Returns false if no improving or equal step is free.
inline bool step_along(const cambc::distance_field& field) {
    auto& me = cambc::self();
    if (!me.can_move()) return false;
    const vec2 here = me.position();
    const auto cur = field.get(here);
    if (cur == 0 || cur == cambc::distance_field::unreachable) return false;

    const auto occupied = cambc::vision::champion_tiles() | cambc::vision::camp_tiles()
        | cambc::vision::teleport_tiles();
    const auto& walls = get().walls;
    std::optional<vec2> best;
    std::uint16_t best_d = cur;  // a sideways step (equal distance) is allowed only as a fallback
    for (auto d : {cambc::vec2::north, cambc::vec2::north_east, cambc::vec2::east, cambc::vec2::south_east,
                   cambc::vec2::south, cambc::vec2::south_west, cambc::vec2::west, cambc::vec2::north_west}) {
        const vec2 to = here + d;
        if (!cambc::map::is_in_bounds(to) || walls.is_set(to) || occupied.is_set(to)) continue;
        const auto dist = field.get(to);
        if (dist < best_d || (!best && dist == cur)) { best = d; best_d = dist; }
    }
    return best && me.move(*best);
}

} // namespace mapcache
