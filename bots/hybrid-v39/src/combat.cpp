// Combat: positioning against camps, basic attacks and ability usage against camps
// and champions. Every action updates the cached flags on `me` so later code in the
// same turn knows which allowances are left.
#include "forge.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>

namespace {

Ability* slot_of(bc::ability_kind k) { return me.find(k); }

bool cast_ok(const Ability* a) {
    if (cfg::kFixActions && (me.recalling || me.submitting || me.teleporting)) return false;
    if (!a || !a->ready || !me.can_cast || me.cast) return false;
    if (a->excl_move && me.moved) return false;
    return true;
}

void mark_cast(Ability* a) {
    a->ready = false;
    me.cast = true;
    me.can_cast = false;
    if (a->excl_move) me.can_move = false;
}

template <class Target> bool cast_on(Ability* a, const Target& t) {
    if (!cast_ok(a)) return false;
    try {
        if constexpr (cfg::kFixActions) {
            if (!t.is_visible() || t.health() <= 0.f) return false;
        }
        if (bc::self().abilities()[a->slot].use(t)) {
            mark_cast(a);
            return true;
        }
    } catch (const std::exception&) {
    }
    return false;
}

bool cast_self(Ability* a) {
    if (!cast_ok(a)) return false;
    try {
        if (bc::self().abilities()[a->slot].use()) {
            mark_cast(a);
            if (a->kind == bc::ability_kind::attack_reset) {
                me.can_attack = true;
                if (cfg::kFixReset) me.attacked = false;
            }
            return true;
        }
    } catch (const std::exception&) {
    }
    return false;
}

bool cast_ground(Ability* a, vec2 t) {
    if (!cast_ok(a)) return false;
    try {
        if (bc::self().abilities()[a->slot].use(t)) {
            mark_cast(a);
            return true;
        }
    } catch (const std::exception&) {
    }
    return false;
}

bool enemies_close(int r) {
    for (const auto& e : world.enemies)
        if (cheb(e.pos, me.pos) <= r) return true;
    return false;
}

// Best tile for a radius-1 area spell: maximises camps (and enemies) hit.
std::optional<vec2> best_aoe_tile(const Ability* a, int group, int* hits_out) {
    const int range = static_cast<int>(a->range);
    std::optional<vec2> best;
    int bh = 0;
    float bhp = 1e30f;
    if (cfg::kFastAoe && range <= 8) {
        // Count, for every tile in casting range, the camps and enemies its 3x3 area would
        // hit, by stamping each target's neighbourhood once (the scan below costs ~70,000
        // fuel against stampede's 12-camp block: every candidate tile re-scanned every camp).
        constexpr int S = 17;
        std::array<std::uint8_t, S * S> cnt{};
        std::array<float, S * S> hpsum{};
        std::array<bool, S * S> banned{};
        auto cell = [&](vec2 c) -> int {
            const int dx = c.x - me.pos.x + 8, dy = c.y - me.pos.y + 8;
            if (dx < 0 || dy < 0 || dx >= S || dy >= S) return -1;
            return dy * S + dx;
        };
        auto stamp = [&](vec2 p, int w, float hp, bool ban) {
            for (int dx = -1; dx <= 1; ++dx)
                for (int dy = -1; dy <= 1; ++dy) {
                    const vec2 c{ p.x + dx, p.y + dy };
                    if (!world.in_bounds(c) || cheb(c, me.pos) > range) continue;
                    const int i = cell(c);
                    if (i < 0) continue;
                    if (ban) { banned[static_cast<std::size_t>(i)] = true; continue; }
                    cnt[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(cnt[static_cast<std::size_t>(i)] + w);
                    hpsum[static_cast<std::size_t>(i)] += hp;
                }
        };
        for (const auto& cv : world.camps) {
            if (cheb(cv.pos, me.pos) > range + 1) continue;
            if (group == -2) { stamp(cv.pos, 0, 0.0f, true); continue; } // champion-only cast: never wake a camp
            if (group >= 0 && cv.group != group) continue;
            stamp(cv.pos, 1, cv.hp, false);
        }
        for (const auto& e : world.enemies)
            if (cheb(e.pos, me.pos) <= range + 1) stamp(e.pos, 2, e.hp, false);
        for (int i = 0; i < S * S; ++i) {
            const auto u = static_cast<std::size_t>(i);
            if (!cnt[u] || banned[u]) continue;
            const int hits = cnt[u];
            if (hits > bh || (hits == bh && hpsum[u] < bhp)) {
                bh = hits;
                bhp = hpsum[u];
                best = vec2{ me.pos.x + (i % S) - 8, me.pos.y + (i / S) - 8 };
            }
        }
        if (hits_out) *hits_out = bh;
        return best;
    }
    auto consider = [&](vec2 c) {
        if (!world.in_bounds(c) || cheb(c, me.pos) > range) return;
        int hits = 0;
        float hp = 0;
        for (const auto& cv : world.camps) {
            if (cheb(cv.pos, c) > 1) continue;
            if (group == -2) return; // champion-only cast: never wake a camp
            if (group >= 0 && cv.group != group) continue;
            ++hits;
            hp += cv.hp;
        }
        for (const auto& e : world.enemies)
            if (cheb(e.pos, c) <= 1) { hits += 2; hp += e.hp; }
        if (hits > bh || (hits == bh && hits > 0 && hp < bhp)) { bh = hits; bhp = hp; best = c; }
    };
    for (const auto& cv : world.camps) {
        if (group == -2 || (group >= 0 && cv.group != group)) continue;
        for (int dx = -1; dx <= 1; ++dx)
            for (int dy = -1; dy <= 1; ++dy) consider({ cv.pos.x + dx, cv.pos.y + dy });
    }
    for (const auto& e : world.enemies)
        for (int dx = -1; dx <= 1; ++dx)
            for (int dy = -1; dy <= 1; ++dy) consider({ e.pos.x + dx, e.pos.y + dy });
    if (hits_out) *hits_out = bh;
    return best;
}

int adjacent_members(const CampView& c, int group) {
    int n = 0;
    for (const auto& o : world.camps)
        if (o.group == group && &o != &c && cheb(o.pos, c.pos) <= 1) ++n;
    return n;
}


bool kite_spell(const Ability& a) {
    return a.slot >= 0 && a.modifier > 0 && a.range >= 4.0f &&
           (a.kind == bc::ability_kind::damage || a.kind == bc::ability_kind::aoe_damage || a.kind == bc::ability_kind::cc);
}

// Fight a dangerous group from spell range (kKite). Threats are every live attacker of the
// group (seen now or remembered) and awake attackers of other groups; camps strike within 3.
void kite_camps(int gi, const std::vector<const CampView*>& live) {
    const auto& g = world.groups[gi];
    bc::bitboard danger;
    for (const auto& cv : world.camps) {
        if (world.groups[cv.group].members[cv.member].strength <= 0) continue;
        if (cv.group == gi || world.camp_awake(cv)) danger.draw_chebyshev(cv.pos, 3.0f);
    }
    for (std::size_t k = 0; k < g.members.size(); ++k)
        if (g.hp[k] > 0 && g.members[k].strength > 0 && !world.visible(g.members[k].pos)) danger.draw_chebyshev(g.members[k].pos, 3.0f);

    int srange = 0;
    for (const auto& a : me.abilities)
        if (kite_spell(a)) srange = std::max(srange, static_cast<int>(a.range));
    bc::bitboard goals;
    for (const auto* cv : live) goals.draw_chebyshev(cv->pos, static_cast<float>(srange));
    goals &= ~danger;
    // Ranged bodies also want a harmless member (gem / gold cluster) within basic reach.
    bc::bitboard better;
    if (!me.role.melee)
        for (const auto* cv : live)
            if (g.members[cv->member].strength <= 0) better.draw_chebyshev(cv->pos, static_cast<float>(me.range));
    better &= goals;

    auto cast_best = [&]() {
        if (!me.can_cast || me.cast) return;
        Ability* best_a = nullptr;
        const CampView* best_t = nullptr;
        std::optional<vec2> best_tile;
        float best_v = 0;
        const bool keep_cc = enemies_close(9);
        for (auto& a : me.abilities) {
            if (!kite_spell(a) || !cast_ok(&a)) continue;
            if (a.kind == bc::ability_kind::cc && keep_cc) continue;
            if (a.kind == bc::ability_kind::aoe_damage) {
                int hits = 0;
                const auto t = best_aoe_tile(&a, gi, &hits);
                const float v = a.modifier * me.foc * static_cast<float>(hits);
                if (t && hits > 0 && v > best_v) { best_v = v; best_a = &a; best_tile = t; best_t = nullptr; }
            } else {
                // Single target: attackers first (harmless members fall to basic attacks), then lowest HP.
                const CampView* t = nullptr;
                for (const auto* cv : live) {
                    if (cheb(me.pos, cv->pos) > static_cast<int>(a.range)) continue;
                    const bool harm = g.members[cv->member].strength > 0;
                    if (!t) { t = cv; continue; }
                    const bool th = g.members[t->member].strength > 0;
                    if (harm != th ? harm : cv->hp < t->hp) t = cv;
                }
                const float v = t ? a.modifier * me.foc : 0.0f;
                if (t && v > best_v) { best_v = v; best_a = &a; best_t = t; best_tile.reset(); }
            }
        }
        if (!best_a) return;
        if (best_tile) cast_ground(best_a, *best_tile);
        else if (best_t) cast_on(best_a, world.camp_obj(*best_t));
    };
    auto attack_harmless = [&]() {
        if (!me.can_attack || me.attacked || danger.is_set(me.pos)) return;
        const CampView* t = nullptr;
        for (const auto* cv : live)
            if (g.members[cv->member].strength <= 0 && cheb(me.pos, cv->pos) <= me.range && (!t || cv->hp < t->hp)) t = cv;
        if (t) attack_unit(world.camp_obj(*t));
    };

    const bool in_danger = danger.is_set(me.pos);
    if (!in_danger && goals.is_set(me.pos)) {
        cast_best();
        attack_harmless();
        // Nothing to hit from here: one step to a tile that also reaches a harmless member.
        if (!me.cast && !me.attacked && me.can_move && !me.moved && !better.is_empty() && !better.is_set(me.pos)) {
            bc::bitboard near_better = better & ring(me.pos, 1);
            if (!near_better.is_empty()) {
                bc::bitboard save = world.dyn_block;
                world.dyn_block |= danger;
                step_to(near_better, false);
                world.dyn_block = save;
            }
        }
        LOG("  kite g%d hold (%d,%d) cast=%d attacked=%d\n", gi, me.pos.x, me.pos.y, me.cast, me.attacked);
        return;
    }
    // Walk to a goal tile around the danger zone (or straight out of it).
    bool moved = false;
    if (in_danger) {
        bc::bitboard save = world.dyn_block;
        moved = step_to(goals.is_empty() ? ~danger : goals, true);
        world.dyn_block = save;
        if (!moved) {
            std::vector<vec2> threats;
            for (const auto* cv : live)
                if (g.members[cv->member].strength > 0) threats.push_back(cv->pos);
            step_away(threats, true);
        }
    } else {
        bc::bitboard save = world.dyn_block;
        world.dyn_block |= danger;
        const int dmin = [&] { int d = 99; for (const auto* cv : live) d = std::min(d, cheb(me.pos, cv->pos)); return d; }();
        if (dmin > srange + 6 && world.gfield[gi].ready()) moved = step_field(world.gfield[gi], srange + 2, true);
        if (!moved) moved = step_to(better.is_empty() ? goals : better, dmin > srange + 3);
        if (!moved && !better.is_empty()) moved = step_to(goals, dmin > srange + 3);
        world.dyn_block = save;
    }
    if (!danger.is_set(me.pos)) {
        cast_best();
        attack_harmless();
    }
    LOG("  kite g%d move (%d,%d) danger=%d cast=%d\n", gi, me.pos.x, me.pos.y, in_danger, me.cast);
}
} // namespace

bc::champion champ_obj(const Seen& s) { return bc::vision::champion_at(s.pos); }

bool kite_capable() {
    for (const auto& a : me.abilities)
        if (kite_spell(a)) return true;
    return false;
}

bool kite_worthy(const Group& g) {
    if (const cfg::MapRule* r = map_rule(); r && r->kite == 0) return false;  // Hybrid: per-map kite switch
    const float km = kite_map_dps();
    if (!cfg::kKite || g.harmless || g.dps_total < (km > 0.0f ? km : cfg::kKiteMinGroupDps)) return false;
    if (g.has_monolith && !cfg::kKiteMonolith) return false;
    return true;
}

// I fight this group from spell range: a kite-worthy group, a damaging spell, and (kKiteRangedOnly)
// a ranged body unless the group is the kiting project (stampede's block, where Ryth kites too).
bool kiting(const Group& g) {
    if (!cfg::kKite || !kite_worthy(g) || !kite_capable()) return false;
    if ((cfg::kKiteRangedOnly || kite_map_dps() > 0.0f) && me.role.melee && g.index != kite_project_group()) return false;
    // kKiteOwnHalfSlack: a lone kiter does not go for groups on the enemy's side of the map (v21 ambush:
    // Cassi kiting the 120-gem group 51 from their spawn met them there and died in four of 15 games).
    if (cfg::kKiteOwnHalfSlack >= 0 && g.index != kite_project_group() &&
        g.cheb_enemy + cfg::kKiteOwnHalfSlack < cheb(g.center, world.my_spawn_c)) return false;
    return true;
}

float kite_dps(const Group& g) {
    float d = 0;
    const int n = static_cast<int>(g.members.size());
    for (const auto& a : me.abilities) {
        if (!kite_spell(a)) continue;
        if (a.kind == bc::ability_kind::aoe_damage) d += a.modifier * me.foc * static_cast<float>(std::min(n, 3)) * 0.125f;
        else d += a.modifier * me.foc * 0.125f;
    }
    if (!me.role.melee && g.attackers < n) d += me.str * 0.5f;   // basic attacks on the harmless members
    if (me.has_monster) d *= 1.1f;
    return std::max(1.0f, d);
}

bool attack_unit(const bc::unit& u) {
    if (cfg::kFixActions && (me.recalling || me.submitting || me.teleporting)) return false;
    if (!me.can_attack || me.attacked) return false;
    try {
        if constexpr (cfg::kFixActions) {
            if (!u.is_visible() || u.health() <= 0.f) return false;
        }
        bc::self().attack(u);
        me.attacked = true;
        me.can_attack = false;
        if (!me.role.melee) me.can_move = false; // ranged: attacking spends the move
        return true;
    } catch (const std::exception&) {
    }
    return false;
}

bool try_shield(bool threatened) {
    Ability* s = slot_of(bc::ability_kind::shield);
    if (!s || !threatened || !cast_ok(s)) return false;
    if (me.hp > me.max_hp * 0.92f && !enemies_close(4)) return false;
    try {
        if (bc::self().buffs().has_shield()) return false;
    } catch (const std::exception&) {
    }
    return cast_self(s);
}

bool try_heal_ally() {
    Ability* h = slot_of(bc::ability_kind::heal);
    if (!h || !cast_ok(h)) return false;
    const float amount = h->modifier * me.foc;
    const Seen* best = nullptr;
    float missing_best = amount * 0.5f;
    for (const auto& a : world.allies) {
        if (cheb(a.pos, me.pos) > static_cast<int>(h->range)) continue;
        const float missing = a.max_hp - a.hp;
        if (missing > missing_best) { missing_best = missing; best = &a; }
    }
    return best && cast_on(h, champ_obj(*best));
}

bool use_altar_lock_if_useful() {
    if (!me.has_lock) return false;
    for (const auto& e : world.enemies) {
        if (!e.submitting) continue;
        for (auto a : world.altars) {
            if (cheb(a, e.pos) > 1 || cheb(a, me.pos) > 2) continue;
            try {
                if (bc::self().consumables()[bc::consumable_type::altar_lock].use(a)) {
                    me.has_lock = false;
                    return true;
                }
            } catch (const std::exception&) {
            }
        }
    }
    return false;
}

// Endgame: once the enemy is close to winning, leave our lock on an altar they are
// likely to use (closer to their side than ours). Locks block enemy tributes until
// broken with three basic attacks.
bool endgame_lock() {
    if (!me.has_lock || !me.can_cast) return false;
    if (static_cast<int>(bc::global_submitted_gems(bc::team::enemy)) < cfg::kEndgameLockScore) return false;
    for (auto a : world.altars) {
        if (cheb(a, me.pos) > 2) continue;
        if (cheb(a, world.enemy_spawn_c) > cheb(a, world.my_spawn_c) + 6) continue;
        try {
            if (bc::self().consumables()[bc::consumable_type::altar_lock].use(a)) {
                me.has_lock = false;
                return true;
            }
        } catch (const std::exception&) {
        }
    }
    return false;
}

int awake_threat_dps() {
    int dps = 0;
    for (const auto& cv : world.camps) {
        if (cheb(cv.pos, me.pos) > 3 || cv.group < 0) continue;
        const auto& g = world.groups[cv.group];
        const bool awake = cfg::kLiveCampState ? world.camp_awake(cv) : (g.hp_left() + 1.0f < g.max_hp_total || me.damaged);
        if (awake) dps += static_cast<int>(g.members[cv.member].strength);
    }
    return dps;
}

bool fight_camps(int gi, int need) {
    auto& g = world.groups[gi];
    std::vector<const CampView*> live;
    for (const auto& cv : world.camps)
        if (cv.group == gi) live.push_back(&cv);

    const int reach = me.range;
    if (live.empty()) {
        // Not in sight yet: walk the static field toward the group. Range is not line of
        // sight (Gemforge 7): with kScoutHidden, close to one tile so walls and bushes
        // cannot keep every member hidden.
        const int approach = cfg::kScoutHidden ? std::min(reach, 1) : reach;
        if (world.gfield[gi].ready()) {
            if (!step_field(world.gfield[gi], approach, true)) {
                bc::bitboard goals;
                for (const auto& m : g.members) goals.draw_chebyshev(m.pos, static_cast<float>(approach));
                step_to(goals, true);
            }
        } else {
            bc::bitboard goals;
            for (const auto& m : g.members) goals.draw_chebyshev(m.pos, static_cast<float>(approach));
            step_to(goals, true);
        }
        return false;
    }

    // Focus: harmful members first (less damage taken), then lowest HP. Varg prefers
    // a member with neighbours so the splash lands too.
    const CampView* primary = nullptr;
    float best = 1e30f;
    for (const auto* cv : live) {
        float key = cv->hp;
        if (g.members[cv->member].strength <= 0) key += 1e6f;
        if (me.type == bc::champion_type::varg) key -= 400.0f * static_cast<float>(adjacent_members(*cv, gi));
        if (key < best) { best = key; primary = cv; }
    }

    if (kiting(g)) {
        // Only while an attacker is left: the harmless rest (gem clusters) is fought as usual.
        bool attacker_left = false;
        for (std::size_t k = 0; k < g.members.size(); ++k)
            if (g.hp[k] > 0 && g.members[k].strength > 0) { attacker_left = true; break; }
        if (attacker_left) {
            kite_camps(gi, live);
            return false;
        }
    }

    // Ranged bodies spend their attack when they move: hit anything already in range
    // before repositioning toward the primary target.
    if (!me.role.melee && cheb(me.pos, primary->pos) > reach) {
        const CampView* in_range = nullptr;
        for (const auto* cv : live)
            if (cheb(me.pos, cv->pos) <= reach && (!in_range || cv->hp < in_range->hp)) in_range = cv;
        if (in_range) primary = in_range;
    }

    // Ranged bodies never tank a camp that needs a squad: camps hit the nearest
    // champion, so attack only while an ally stands closer to the target; otherwise
    // hold just outside camp reach (3) until a melee body takes the front.
    const bool no_tank = cfg::kRangedNoTank == 2 ? !me.role.melee : (cfg::kRangedNoTank == 1 && me.role.linked && !me.role.melee);
    if (no_tank && need >= 2 && g.members[primary->member].strength >= cfg::kNoTankMinStrength) {
        const int my_d = cheb(me.pos, primary->pos);
        bool covered = false;
        for (auto a : world.ally_pos)
            if (cheb(a, primary->pos) < my_d || (cfg::kNoTankTies && cheb(a, primary->pos) <= my_d)) { covered = true; break; }
        if (!covered) {
            std::vector<vec2> threats;
            int dmin = 99;
            for (const auto* cv : live) {
                threats.push_back(cv->pos);
                dmin = std::min(dmin, cheb(me.pos, cv->pos));
            }
            if (dmin <= 3) step_away(threats, false);
            else if (dmin > 5) {
                bc::bitboard goals;
                for (const auto* cv : live) goals.draw_chebyshev(cv->pos, 4.0f);
                for (const auto* cv : live) goals &= ~ring(cv->pos, 3);
                step_to(goals, false);
            }
            return true; // holding back
        }
    }

    // A ranged move spends the attack and can forbid a ranged spell (Gemforge 7): at
    // spell range with a ready damaging spell, cast now rather than take an empty step.
    bool spell_here = false;
    if (cfg::kCampCastFirst && !me.role.melee && cheb(me.pos, primary->pos) > reach) {
        for (const auto& a : me.abilities)
            if (cast_ok(&a) && a.modifier > 0 &&
                (a.kind == bc::ability_kind::damage || a.kind == bc::ability_kind::aoe_damage || a.kind == bc::ability_kind::cc) &&
                cheb(me.pos, primary->pos) <= static_cast<int>(a.range)) spell_here = true;
    }
    // Approach: far away, follow the static field; close in, position precisely.
    if (!spell_here && cheb(me.pos, primary->pos) > reach + 4 && world.gfield[gi].ready() &&
        step_field(world.gfield[gi], reach + 2, true)) {
    } else if (!spell_here && cheb(me.pos, primary->pos) > reach) {
        bc::bitboard goals = ring(primary->pos, reach);
        if (me.type == bc::champion_type::varg && live.size() >= 2 && cheb(me.pos, primary->pos) <= reach + 1) {
            // Splash: prefer a tile touching a second member, but only if it is one step away.
            bc::bitboard both;
            for (const auto* other : live)
                if (other != primary && cheb(other->pos, primary->pos) <= 2) {
                    both = goals & ring(other->pos, 1) & ring(me.pos, 1);
                    break;
                }
            if (!(both & ~world.dyn_block).is_empty()) goals = both;
        }
        const bool far = cheb(me.pos, primary->pos) > reach + 3;
        step_to(goals, far);
    }

    // Attack whatever of the group is in range (primary first).
    const CampView* tgt = cheb(me.pos, primary->pos) <= reach ? primary : nullptr;
    if (!tgt)
        for (const auto* cv : live)
            if (cheb(me.pos, cv->pos) <= reach) { tgt = cv; break; }
    if (tgt) attack_unit(world.camp_obj(*tgt));
    LOG("  fight g%d live=%zu primary(%d,%d)hp%d tgt=%d attacked=%d moved=%d pos(%d,%d)\n", gi, live.size(), primary->pos.x, primary->pos.y, (int)primary->hp, tgt ? 1 : 0, me.attacked, me.moved, me.pos.x, me.pos.y);

    // One cast: pick the most damaging option available.
    if (me.can_cast && !me.cast) {
        const bool threatened = !g.harmless && cheb(me.pos, primary->pos) <= 3;
        if (try_shield(threatened || me.damaged)) return false;
        if (try_heal_ally()) return false;

        Ability* dmg = slot_of(bc::ability_kind::damage);
        Ability* aoe = slot_of(bc::ability_kind::aoe_damage);
        Ability* cc = slot_of(bc::ability_kind::cc);
        Ability* reset = slot_of(bc::ability_kind::attack_reset);
        const bool keep_cc = enemies_close(9);

        float best_val = 0;
        int choice = 0; // 1 dmg, 2 aoe, 3 cc, 4 reset
        std::optional<vec2> aoe_tile;
        const CampView* spell_tgt = nullptr;
        for (const auto* cv : live)
            if (cheb(me.pos, cv->pos) <= 4 && (!spell_tgt || cv->hp < spell_tgt->hp)) spell_tgt = cv;
        if (spell_tgt && cast_ok(dmg) && cheb(me.pos, spell_tgt->pos) <= static_cast<int>(dmg->range)) {
            const float v = dmg->modifier * me.foc;
            if (v > best_val) { best_val = v; choice = 1; }
        }
        if (cast_ok(aoe)) {
            int hits = 0;
            aoe_tile = best_aoe_tile(aoe, gi, &hits);
            const float v = aoe->modifier * me.foc * static_cast<float>(hits);
            if (aoe_tile && hits > 0 && v > best_val) { best_val = v; choice = 2; }
        }
        if (spell_tgt && !keep_cc && cast_ok(cc) && cc->modifier > 0 && cheb(me.pos, spell_tgt->pos) <= static_cast<int>(cc->range)) {
            const float v = cc->modifier * me.foc;
            if (v > best_val) { best_val = v; choice = 3; }
        }
        if (reset && cast_ok(reset) && me.attacked && tgt && tgt->hp > me.str * 1.05f) {
            const float v = me.str * (reset->enhanced ? 1.2f : 1.0f);
            if (v > best_val) { best_val = v; choice = 4; }
        }
        bool done = false;
        if (choice == 1) done = cast_on(dmg, world.camp_obj(*spell_tgt));
        else if (choice == 2) done = cast_ground(aoe, *aoe_tile);
        else if (choice == 3) done = cast_on(cc, world.camp_obj(*spell_tgt));
        else if (choice == 4) {
            done = cast_self(reset);
            if (done) {
                const CampView* again = nullptr;
                for (const auto* cv : live)
                    if (cheb(me.pos, cv->pos) <= reach && (!again || cv->hp < again->hp)) again = cv;
                if (again) attack_unit(world.camp_obj(*again));
            }
        }
        LOG("  cast choice=%d done=%d\n", choice, done);
        (void)done;
    }
    return false;
}

void fight_enemies(const std::vector<int>& order, bool chase) {
    if (order.empty()) return;
    const Seen& primary = world.enemies[order.front()];
    bool spell_here = false;
    if (cfg::kChampCastFirst && !me.role.melee && cheb(me.pos, primary.pos) > me.range) {
        for (const auto& a : me.abilities)
            if (cast_ok(&a) &&
                (a.kind == bc::ability_kind::damage || a.kind == bc::ability_kind::aoe_damage || a.kind == bc::ability_kind::cc) &&
                cheb(me.pos, primary.pos) <= static_cast<int>(a.range)) spell_here = true;
    }
    if (cfg::kStandFight && !spell_here && cheb(me.pos, primary.pos) > me.range) {
        for (int i : order) {
            const auto& e = world.enemies[i];
            const int d = cheb(me.pos, e.pos);
            if (d <= me.range && me.can_attack) { spell_here = true; break; }
            for (const auto& a : me.abilities)
                if (cast_ok(&a) && a.excl_move && a.modifier > 0 &&
                    (a.kind == bc::ability_kind::damage || a.kind == bc::ability_kind::aoe_damage || a.kind == bc::ability_kind::cc) &&
                    d <= static_cast<int>(a.range)) { spell_here = true; break; }
            if (spell_here) break;
        }
    }
    // kCasterRange4: a ranged body with a damage spell of range 4 closes only to 4 tiles (not to 3 for a basic attack).
    int reach = me.range;
    if (cfg::kCasterRange4 && !me.role.melee && !primary.submitting && !primary.recalling) {
        for (const auto& a : me.abilities)
            if (a.modifier > 0 && (a.kind == bc::ability_kind::damage || a.kind == bc::ability_kind::aoe_damage || a.kind == bc::ability_kind::cc))
                reach = std::max(reach, static_cast<int>(a.range));
    }
    if (chase && !spell_here && cheb(me.pos, primary.pos) > me.range && !primary.submitting) {
        step_to(ring(primary.pos, reach), cheb(me.pos, primary.pos) > reach + 2);
    } else if (chase && !spell_here && cheb(me.pos, primary.pos) > me.range) {
        step_to(ring(primary.pos, reach), true);
    }

    // Basic attack: first enemy in range following the priority order.
    const Seen* hit = nullptr;
    for (int i : order) {
        const auto& e = world.enemies[i];
        if (cheb(me.pos, e.pos) <= me.range) { hit = &e; break; }
    }
    if (hit) { try { attack_unit(champ_obj(*hit)); } catch (const std::exception&) {} }

    if (!me.can_cast || me.cast) return;
    if (try_shield(true)) return;
    if (try_heal_ally()) return;

    Ability* dmg = slot_of(bc::ability_kind::damage);
    Ability* aoe = slot_of(bc::ability_kind::aoe_damage);
    Ability* cc = slot_of(bc::ability_kind::cc);
    Ability* reset = slot_of(bc::ability_kind::attack_reset);

    // Gemforge 11: finish a visible enemy with one targeted spell when the engine's own
    // damage prediction (shields and mitigation included) covers its remaining health.
    if (cfg::kLethalSpellFirst) {
        for (int i : order) {
            const auto& e = world.enemies[i];
            for (auto& a : me.abilities) {
                if (!cast_ok(&a) || a.modifier <= 0 || (a.kind != bc::ability_kind::damage && a.kind != bc::ability_kind::cc) ||
                    cheb(me.pos, e.pos) > static_cast<int>(a.range)) continue;
                try {
                    const auto target = champ_obj(e);
                    if (!target.is_visible()) continue;
                    const float hp = target.health();
                    if (hp > 0 && bc::self().abilities()[a.slot].damage_amount(target) >= hp && cast_on(&a, target)) return;
                } catch (const std::exception&) {
                }
            }
        }
    }

    // kSpellOrder 1: single-target damage before the stun; 2: the area spell first when it hits 2+ champions.
    if (cfg::kSpellOrder == 1 && cast_ok(dmg)) {
        for (int i : order) {
            const auto& e = world.enemies[i];
            if (cheb(me.pos, e.pos) > static_cast<int>(dmg->range)) continue;
            try { if (cast_on(dmg, champ_obj(e))) return; } catch (const std::exception&) {}
        }
    }
    if (cfg::kSpellOrder == 2 && cast_ok(aoe)) {
        int hits = 0;
        auto t = best_aoe_tile(aoe, -2, &hits);
        if (t && hits >= 2 && cast_ground(aoe, *t)) return;
    }
    // Stun first: it cancels tributes / recalls and stops the strongest attacker.
    const Seen* stun_tgt = nullptr;
    if (cast_ok(cc)) {
        for (int i : order) {
            const auto& e = world.enemies[i];
            if (cheb(me.pos, e.pos) > static_cast<int>(cc->range)) continue;
            if (e.submitting || e.recalling || e.teleporting) { stun_tgt = &e; break; }
            if (!stun_tgt || e.threat > stun_tgt->threat) stun_tgt = &e;
        }
        // Team fight layer: no channel to break, so the stun lands on the team's focus (stun chains finish it).
        if (g_focus_type >= 0 && stun_tgt && !stun_tgt->submitting && !stun_tgt->recalling && !stun_tgt->teleporting) {
            for (int i : order) {
                const auto& e = world.enemies[i];
                if (static_cast<int>(e.type) == g_focus_type && cheb(me.pos, e.pos) <= static_cast<int>(cc->range)) { stun_tgt = &e; break; }
            }
        }
        if (stun_tgt) { try { if (cast_on(cc, champ_obj(*stun_tgt))) return; } catch (const std::exception&) {} }
    }
    if (cast_ok(dmg)) {
        for (int i : order) {
            const auto& e = world.enemies[i];
            if (cheb(me.pos, e.pos) > static_cast<int>(dmg->range)) continue;
            try { if (cast_on(dmg, champ_obj(e))) return; } catch (const std::exception&) {}
        }
    }
    if (cast_ok(aoe)) {
        int hits = 0;
        auto t = best_aoe_tile(aoe, -2, &hits); // -2: only champions count toward the choice
        if (t && hits > 0 && cast_ground(aoe, *t)) return;
    }
    if (reset && cast_ok(reset) && me.attacked) {
        if (cast_self(reset)) {
            for (int i : order) {
                const auto& e = world.enemies[i];
                if (cheb(me.pos, e.pos) <= me.range) { try { attack_unit(champ_obj(e)); } catch (const std::exception&) {} break; }
            }
        }
    }
}

void opportunistic_actions() {
    if (cfg::kFixActions && (me.recalling || me.submitting || me.teleporting)) return;
    // Use a leftover attack on an enemy champion in range (lowest HP first).
    if (me.can_attack && !me.attacked) {
        const Seen* best = nullptr;
        for (const auto& e : world.enemies)
            if (cheb(e.pos, me.pos) <= me.range &&
                (!best || (cfg::kTargetRule ? rule_score(e) > rule_score(*best)
                           : cfg::kTargetScore ? target_score(e) > target_score(*best) : e.hp < best->hp))) best = &e;
        if (best) { try { attack_unit(champ_obj(*best)); } catch (const std::exception&) {} }
    }
    if (me.can_cast && !me.cast) {
        if (try_heal_ally()) return;
        if (!world.enemies.empty()) {
            std::vector<int> order;
            for (std::size_t i = 0; i < world.enemies.size(); ++i)
                if (cheb(world.enemies[i].pos, me.pos) <= 4) order.push_back(static_cast<int>(i));
            if (cfg::kTargetRule)
                std::sort(order.begin(), order.end(), [](int a, int b) { return rule_score(world.enemies[a]) > rule_score(world.enemies[b]); });
            else if (cfg::kTargetScore)
                std::sort(order.begin(), order.end(), [](int a, int b) { return target_score(world.enemies[a]) > target_score(world.enemies[b]); });
            else
                std::sort(order.begin(), order.end(), [](int a, int b) { return world.enemies[a].hp < world.enemies[b].hp; });
            if (!order.empty()) fight_enemies(order, false);
        }
    }
}
