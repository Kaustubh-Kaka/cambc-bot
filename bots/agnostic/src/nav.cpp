// Navigation. Long trips walk downhill on precomputed static distance fields (no
// per-step search); short tactical moves use a bounded host-side search that
// accounts for units in the way. Dashes add two tiles when a trip is long.
#include "forge.h"

#include <algorithm>
#include <cstdlib>

bc::bitboard ring(vec2 c, int r) {
    bc::bitboard b;
    b.draw_chebyshev(c, static_cast<float>(r));
    return b;
}

namespace {

bool free_tile(vec2 q) { return world.walkable(q) && !world.is_occupied(q); }

// Movement veto (kSafeMoves): do not step onto a tile where the visible enemies'
// next-turn burst would take most of my health, unless it is no worse than here.
bool risky(vec2 q) {
    if (!cfg::kSafeMoves || g_allow_risky_move || world.ghosts.empty()) return false;
    const float safety = me.role.linked ? cfg::kLinkedDangerFrac : cfg::kDangerFrac;
    const float d = move_danger(q);
    return d >= me.hp * safety && d > move_danger(me.pos);
}

bool do_move(vec2 q) {
    if (risky(q)) return false;
    try {
        if (bc::self().move_absolute(q)) {
            me.pos = q;
            me.moved = true;
            me.can_move = false;
            if (!me.role.melee) me.can_attack = false; // ranged: moving spends the attack
            return true;
        }
    } catch (const std::exception&) {
    }
    return false;
}

bool try_dash(vec2 t) {
    Ability* dash = me.find(bc::ability_kind::dash);
    if (!dash || !dash->ready || !me.can_cast || me.cast) return false;
    if (risky(t)) return false;
    try {
        if (bc::self().abilities()[dash->slot].use(t)) {
            me.pos = t;
            me.cast = true;
            me.can_cast = false;
            dash->ready = false;
            return true;
        }
    } catch (const std::exception&) {
    }
    return false;
}

bool dash_ready() {
    const Ability* dash = me.find(bc::ability_kind::dash);
    return dash && dash->ready && me.can_cast && !me.cast;
}

} // namespace

bool step_field(const Field& f, int goal, bool allow_dash) {
    if (!f.ready() || !me.can_move || me.moved) return false;
    int d0 = f.at(world.idx(me.pos));
    if (d0 == kFar || d0 <= goal) return false;

    if (allow_dash && d0 - goal >= 4 && dash_ready()) {
        vec2 best{ -1, -1 };
        int bd = d0 - 1;
        for (int dx = -2; dx <= 2; ++dx)
            for (int dy = -2; dy <= 2; ++dy) {
                if (std::max(std::abs(dx), std::abs(dy)) != 2) continue;
                const vec2 t{ me.pos.x + dx, me.pos.y + dy };
                if (!free_tile(t)) continue;
                const int v = f.at(world.idx(t));
                if (v < bd && v >= goal) { bd = v; best = t; }
            }
        if (best.x >= 0 && bd <= d0 - 2 && try_dash(best)) d0 = bd;
    }
    if (d0 <= goal) return true;

    std::array<std::pair<int, vec2>, 8> cand{};
    int n = 0;
    for (auto d : kDirs) {
        const vec2 q = me.pos + d;
        if (!world.in_bounds(q)) continue;
        const int v = f.at(world.idx(q));
        if (v < d0 && free_tile(q)) cand[n++] = { v, q };
    }
    std::sort(cand.begin(), cand.begin() + n, [](const auto& a, const auto& b) { return a.first < b.first; });
    for (int i = 0; i < n; ++i)
        if (do_move(cand[i].second)) return true;
    // Path blocked by units: route around them with a short dynamic search toward a
    // nearby free tile that is closer on the static field.
    {
        bc::bitboard goals;
        int n_goals = 0;
        for (int dx = -3; dx <= 3; ++dx)
            for (int dy = -3; dy <= 3; ++dy) {
                const vec2 q{ me.pos.x + dx, me.pos.y + dy };
                if (!world.in_bounds(q) || !free_tile(q)) continue;
                if (f.at(world.idx(q)) < d0) { goals.set(q); ++n_goals; }
            }
        if (n_goals > 0 && step_to(goals, false)) return true;
    }
    // Otherwise side-step to an equally good tile if one is free.
    for (auto d : kDirs) {
        const vec2 q = me.pos + d;
        if (!world.in_bounds(q)) continue;
        if (f.at(world.idx(q)) == d0 && free_tile(q) && do_move(q)) return true;
    }
    return me.cast;
}

bool step_to(const bc::bitboard& goals_in, bool allow_dash) {
    if (!me.can_move || me.moved) return false;
    bc::bitboard blocked = world.dyn_block;
    blocked.set(me.pos, false);
    bc::bitboard goals = goals_in & ~blocked;
    if (goals.is_empty() || goals.is_set(me.pos)) return false;
    bc::distance_field f;
    bc::bitboard visited, dest;
    dest.set(me.pos);
    f.compute_to(blocked, goals, dest, visited, 60);
    std::uint16_t d0 = f.get(me.pos);
    if (d0 == bc::distance_field::unreachable) return false;

    if (allow_dash && d0 >= 4 && dash_ready()) {
        vec2 best{ -1, -1 };
        std::uint16_t bd = d0;
        for (int dx = -2; dx <= 2; ++dx)
            for (int dy = -2; dy <= 2; ++dy) {
                if (std::max(std::abs(dx), std::abs(dy)) != 2) continue;
                const vec2 t{ me.pos.x + dx, me.pos.y + dy };
                if (!free_tile(t)) continue;
                const auto v = f.get(t);
                if (v < bd) { bd = v; best = t; }
            }
        if (best.x >= 0 && bd + 2 <= d0 && try_dash(best)) d0 = bd;
    }
    std::array<std::pair<std::uint16_t, vec2>, 8> cand{};
    int n = 0;
    for (auto d : kDirs) {
        const vec2 q = me.pos + d;
        if (!free_tile(q)) continue;
        const auto v = f.get(q);
        if (v < d0) cand[n++] = { v, q };
    }
    std::sort(cand.begin(), cand.begin() + n, [](const auto& a, const auto& b) { return a.first < b.first; });
    for (int i = 0; i < n; ++i)
        if (do_move(cand[i].second)) return true;
    return me.cast;
}

bool step_away(const std::vector<vec2>& threats, bool allow_dash) {
    if (threats.empty()) return false;
    auto score = [&](vec2 q) {
        int m = 1 << 20;
        for (auto t : threats) m = std::min(m, cheb(q, t));
        const int home = world.home_f.ready() ? world.home_f.at(world.idx(q)) : 0;
        return std::min(m, 9) * 1000 - std::min(home, 999);
    };
    if (allow_dash && dash_ready()) {
        vec2 best{ -1, -1 };
        int bs = score(me.pos) + 1500;
        for (int dx = -2; dx <= 2; ++dx)
            for (int dy = -2; dy <= 2; ++dy) {
                const vec2 t{ me.pos.x + dx, me.pos.y + dy };
                if ((dx == 0 && dy == 0) || !free_tile(t)) continue;
                const int s = score(t);
                if (s > bs) { bs = s; best = t; }
            }
        if (best.x >= 0) try_dash(best);
    }
    if (!me.can_move || me.moved) return me.cast;
    vec2 best = me.pos;
    int bs = score(me.pos);
    for (auto d : kDirs) {
        const vec2 q = me.pos + d;
        if (!free_tile(q)) continue;
        const int s = score(q);
        if (s > bs) { bs = s; best = q; }
    }
    if (best == me.pos) return me.cast;
    return do_move(best);
}

bool go_home() { return step_field(world.home_f, 0, true); }
