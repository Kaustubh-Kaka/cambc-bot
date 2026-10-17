#pragma once
// Acting primitives shared by fights and camp clears: casts, attacks, approach, dashes.
#include "world.hpp"

// Cast the most valuable ready ability on a target unit. Returns the kind cast, if any.
template<class Target>
std::optional<cambc::ability_kind> cast_best(const Target& target, bool moved, float target_str) {
    auto& me = cambc::self();
    const auto& kit = champ::kit();
    const int d = dist(me.position(), target.position());
    struct Option { int slot; float value; };
    std::vector<Option> opts;
    for (int s = 0; s < kit.n_slots; ++s) {
        const auto& sl = kit.slots[s];
        if (sl.excl_walk && moved) continue;
        float v = 0;
        switch (sl.kind) {
        case cambc::ability_kind::damage: v = d <= sl.range ? sl.modifier * me.focus() : 0; break;
        case cambc::ability_kind::cc: v = d <= sl.range ? sl.modifier * me.focus() + target_str * 1.5f : 0; break;
        case cambc::ability_kind::aoe_damage: v = d <= sl.range ? sl.modifier * me.focus() : 0; break;
        case cambc::ability_kind::shield: v = target_str > 0 ? sl.modifier * me.focus() * 0.8f : 0; break;
        case cambc::ability_kind::attack_reset: v = me.can_attack() ? 0 : me.strength(); break;
        default: break;
        }
        if (v > 0) opts.push_back({s, v});
    }
    std::sort(opts.begin(), opts.end(), [](const Option& a, const Option& b) { return a.value > b.value; });
    auto abilities = me.abilities();
    for (const auto& o : opts) {
        auto& a = abilities[o.slot];
        if (!a.is_ready()) continue;
        try {
            bool ok = false;
            switch (kit.slots[o.slot].kind) {
            case cambc::ability_kind::aoe_damage: ok = a.use(target.position()); break;
            case cambc::ability_kind::shield:
            case cambc::ability_kind::attack_reset: ok = a.use(); break;
            default: ok = a.use(target); break;
            }
            if (ok) return kit.slots[o.slot].kind;
        } catch (const cambc::error&) {
            // Illegal this turn (range/allowance); try the next option.
        }
    }
    return std::nullopt;
}

template<class Target>
bool attack(const Target& t) {
    auto& me = cambc::self();
    if (!me.can_attack() || !t.is_visible() || dist(me.position(), t.position()) > me.attack_range()) return false;
    try { me.attack(t); return true; } catch (const cambc::error&) { return false; }
}

// Full combat turn on one unit: basic attack, best cast, and a second attack after a reset.
template<class Target>
void strike(const Target& t, bool moved, float target_str) {
    attack(t);
    if (!t.is_visible()) return;  // the attack killed it (dead units leave vision)
    if (auto kind = cast_best(t, moved, target_str); kind == cambc::ability_kind::attack_reset && t.is_visible())
        attack(t);
}

// Move toward the closest free, walkable tile from which `target` is in attack range.
inline bool approach(const cambc::unit& target) {
    auto& me = cambc::self();
    if (!me.can_move()) return false;
    const auto& walls = mapcache::get().walls;
    const int r = me.attack_range();
    std::optional<vec2> best;
    int best_d = 1 << 20;
    for (int dy = -r; dy <= r; ++dy)
        for (int dx = -r; dx <= r; ++dx) {
            const vec2 t = target.position() + vec2{dx, dy};
            if (!cambc::map::is_in_bounds(t) || walls.is_set(t) || S().camp_at(t)) continue;
            if (cambc::vision::has_champion(t) && !(t == me.position())) continue;
            const int d = dist(me.position(), t);
            if (d < best_d) { best_d = d; best = t; }
        }
    if (!best || *best == me.position()) return false;
    try { return me.move_towards(*best); } catch (const cambc::error&) { return false; }
}

// Dash: land on the free tile within 2 that minimises score(tile), if it beats staying by at least
// `gain`. Uses the turn's single cast; walking-compatible, so it stacks with this turn's move.
template<class F>
bool dash_by(F score, int gain, const char* why) {
    const auto& kit = champ::kit();
    int slot = -1;
    for (int s = 0; s < kit.n_slots; ++s) if (kit.slots[s].kind == cambc::ability_kind::dash) slot = s;
    if (slot < 0) return false;
    auto& me = cambc::self();
    auto abilities = me.abilities();
    auto& a = abilities[slot];
    if (!a.is_ready()) return false;
    const vec2 here = me.position();
    const auto occupied = cambc::vision::champion_tiles() | cambc::vision::camp_tiles()
        | cambc::vision::teleport_tiles();
    const auto& walls = mapcache::get().walls;  // walls, holes, altars, enemy spawn: no landing
    const int base = score(here);
    std::vector<std::pair<int, vec2>> cands;
    for (int dy = -2; dy <= 2; ++dy)
        for (int dx = -2; dx <= 2; ++dx) {
            const vec2 t = here + vec2{dx, dy};
            if (t == here || !cambc::map::is_in_bounds(t) || walls.is_set(t) || occupied.is_set(t)) continue;
            const int sc = score(t);
            if (sc <= base - gain) cands.push_back({sc, t});
        }
    std::sort(cands.begin(), cands.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
    for (int i = 0; i < int(cands.size()) && i < 3; ++i) {
        try {
            if (a.use(cands[i].second)) {
                tel::emit("dash", "why", why, "gain", base - cands[i].first);
                return true;
            }
        } catch (const cambc::error&) {}  // path blocked by a wall: try the next landing
    }
    return false;
}

inline bool dash_along(const cambc::distance_field& f, int gain, const char* why) {
    return dash_by([&](vec2 t) { return int(f.get(t)); }, gain, why);
}

// flee_strike (as Forge's retreat, larp/cambc: deaths -15%): before the retreat step, stun the nearest enemy within 2 with a
// stun that allows walking, and (melee: the move and the attack are separate allowances) hit the weakest adjacent enemy.
inline void flee_hit() {
    auto& me = cambc::self();
    const cambc::champion* near = nullptr;
    const cambc::champion* weak = nullptr;
    int nd = 99;
    for (const auto& e : S().enemies) {
        if (!e.is_visible() || !e.is_alive()) continue;
        const int d = dist(me.position(), e.position());
        if (d < nd) { nd = d; near = &e; }
        if (d <= me.attack_range() && (!weak || e.health() < weak->health())) weak = &e;
    }
    if (!near) return;
    if (nd <= 2 && me.can_cast()) {
        const auto& kit = champ::kit();
        auto abilities = me.abilities();
        for (int s = 0; s < kit.n_slots; ++s) {
            const auto& sl = kit.slots[s];
            if (sl.kind != cambc::ability_kind::cc || sl.excl_walk || nd > int(sl.range) || !abilities[s].is_ready()) continue;
            try { if (abilities[s].use(*near)) { tel::emit("flee_stun"); break; } } catch (const cambc::error&) {}
        }
    }
    if (weak && !champ::kit().ranged && weak->is_visible()) attack(*weak);
}
