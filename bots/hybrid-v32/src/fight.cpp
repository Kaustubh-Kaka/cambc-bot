// Fight: champion-versus-champion decisions.
//
// Every champion type's ability kit is read once from the engine's static designs
// (with a hardcoded fallback). Together with the live cooldowns of visible
// champions this gives a fairly exact "burst": the most damage an enemy can deal to
// a tile on its next turn, and whether it can stun. Each turn a body then decides:
//   - secure a kill it can finish right now,
//   - retreat if the next enemy turn could kill it (or the local fight is lost),
//   - engage if the local fight is clearly won,
//   - otherwise hold (keep farming; leftover actions still hit enemies in range).
// Retreat steps pick the reachable tile with the least incoming burst (and outside
// awake camps' reach); melee bodies strike an adjacent enemy before stepping away,
// and dashers dash when that lands somewhere clearly safer. Ordinary movement
// refuses tiles where the visible enemies' next-turn burst would nearly kill us.
#include "forge.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace {

struct KitSpell {
    bool valid = false;
    bc::ability_kind kind{};
    float mod = 0, range = 0, radius = 0;
    bool stun = false;
    bool excl = false;
};
using Kit = std::array<KitSpell, 2>;
std::array<Kit, 12> kits{};
bool kits_ready = false;

KitSpell spell(bc::ability_kind k, float mod = 0, float range = 0, float radius = 0, bool stun = false, bool excl = false) {
    KitSpell s;
    s.valid = true;
    s.kind = k;
    s.mod = mod;
    s.range = range;
    s.radius = radius;
    s.stun = stun;
    s.excl = excl;
    return s;
}

// Values from the game rules, used if the engine designs cannot be read.
void fallback_kits() {
    using K = bc::ability_kind;
    const auto reset = spell(K::attack_reset), dash = spell(K::dash, 0, 2);
    kits[0] = { spell(K::aoe_damage, 1.0f, 4, 1, true, true), reset };       // ryth
    kits[1] = { reset, dash };                                               // vesper vale
    kits[2] = { reset, dash };                                               // vendetta
    kits[3] = { spell(K::damage, 2.0f, 4, 0, false, true), spell(K::cc, 0.0f, 4, 0, true, false) }; // cassi
    kits[4] = { reset, dash };                                               // issac
    kits[5] = { spell(K::damage, 2.0f, 4, 0, false, true), spell(K::aoe_damage, 1.4f, 4, 1, false, true) }; // stellar
    kits[6] = { spell(K::cc, 1.5f, 4, 0, true, true), spell(K::aoe_damage, 1.0f, 4, 1, false, true) };       // prism
    kits[7] = { reset, spell(K::damage, 2.0f, 4, 0, false, true) };          // marcella
    kits[8] = { spell(K::heal, 3.0f, 4), reset };                            // willow
    kits[9] = { spell(K::cc, 1.25f, 4, 0, true, true), dash };               // ren
    kits[10] = { reset, spell(K::shield, 2.5f) };                            // varg
    kits[11] = { reset, spell(K::cc, 2.2f, 4, 0, true, true) };              // tavi
}

void init_kits() {
    kits_ready = true;
    fallback_kits();
    try {
        for (int t = 0; t < 12; ++t) {
            const auto abs = bc::champion_designs[static_cast<std::size_t>(t)].abilities();
            Kit kit{};
            for (int i = 0; i < 2; ++i) {
                const auto& info = abs[static_cast<std::size_t>(i)].info();
                if (!info) continue;
                KitSpell k;
                k.valid = true;
                std::visit([&](const auto& v) {
                    using V = std::decay_t<decltype(v)>;
                    k.kind = V::kind;
                    k.excl = v.exclusive_with_movement;
                    if constexpr (requires { v.range; }) k.range = v.range;
                    if constexpr (requires { v.modifier; }) k.mod = v.modifier;
                    if constexpr (requires { v.radius; }) k.radius = v.radius;
                    if constexpr (requires { v.duration; })
                        k.stun = v.duration > 0 && (V::kind == bc::ability_kind::cc || V::kind == bc::ability_kind::aoe_damage);
                }, *info);
                kit[static_cast<std::size_t>(i)] = k;
            }
            kits[static_cast<std::size_t>(t)] = kit;
        }
    } catch (...) {
        fallback_kits();
    }
}

const Kit* kit_of(bc::champion_type t) {
    const auto i = static_cast<std::size_t>(t);
    return i < kits.size() ? &kits[i] : nullptr;
}

bool is_damage(bc::ability_kind k) {
    return k == bc::ability_kind::damage || k == bc::ability_kind::aoe_damage || k == bc::ability_kind::cc;
}

struct Burst {
    float dmg = 0;
    bool stun = false;
};

// The most damage champion `e` can deal to tile p on its next turn: one move, one
// basic attack and one cast (dash, reset or spell are mutually exclusive casts).
// It depends on p only through the distance d (a remembered enemy, not currently
// visible, may have walked closer since: d shrinks by the rounds since it was seen).
Burst burst_at(const Seen& e, int d) {
    Burst b;
    if (d > 8) return b;
    const bool melee = e.range <= 1;
    auto basic_in_reach = [&](int moves) { return melee ? d <= 1 + moves : d <= e.range; };
    float best = basic_in_reach(1) ? e.str : 0.0f; // walk (melee) + attack
    const Kit* kit = kit_of(e.type);
    if (kit) {
        for (int i = 0; i < 2; ++i) {
            const auto& k = (*kit)[static_cast<std::size_t>(i)];
            if (!k.valid || e.cd[i] > cfg::kBurstCdReady) continue; // kBurstCdReady 1: a spell coming off cooldown can be cast on its next turn
            switch (k.kind) {
            case bc::ability_kind::dash:
                if (melee && basic_in_reach(3)) best = std::max(best, e.str);
                break;
            case bc::ability_kind::attack_reset:
                if (basic_in_reach(1)) best = std::max(best, 2.0f * e.str);
                break;
            default:
                if (is_damage(k.kind)) {
                    const float reach = k.range + k.radius + (k.excl ? 0.0f : 1.0f);
                    if (static_cast<float>(d) <= reach) {
                        const float basic = basic_in_reach(k.excl ? 0 : 1) ? e.str : 0.0f;
                        best = std::max(best, k.mod * e.foc + basic);
                        if (k.stun) b.stun = true;
                    }
                }
                break;
            }
        }
    }
    b.dmg = best;
    return b;
}

int burst_dist(const Seen& e, vec2 p) { return std::max(0, cheb(e.pos, p) - (world.round - e.seen)); }
Burst burst_of(const Seen& e, vec2 p) { return burst_at(e, burst_dist(e, p)); }

// Retreat scoring asks for the danger of up to 25 tiles: tabulate each remembered
// enemy's burst by distance, lazily, once per turn (same numbers, far less fuel).
struct BurstRow {
    float dmg[9];
    bool stun[9];
    bool have[9];
};
std::vector<BurstRow> burst_rows_;
int burst_rows_round_ = -1;
const BurstRow& burst_row_at(std::size_t i, int d) {
    if (burst_rows_round_ != world.round || burst_rows_.size() != world.ghosts.size()) {
        burst_rows_round_ = world.round;
        burst_rows_.assign(world.ghosts.size(), BurstRow{});
    }
    BurstRow& r = burst_rows_[i];
    if (!r.have[d]) {
        const Burst b = burst_at(world.ghosts[i], d);
        r.dmg[d] = b.dmg;
        r.stun[d] = b.stun;
        r.have[d] = true;
    }
    return r;
}

// Damage per round from awake camps that would reach tile p (camps hit the nearest
// champion within 3 tiles; assume it is us).
float camp_threat_at(vec2 p) {
    if (!cfg::kCampThreatInFights) return 0.0f;
    float d = 0;
    for (const auto& cv : world.camps) {
        if (cv.group < 0 || cheb(cv.pos, p) > 3) continue;
        const auto& g = world.groups[cv.group];
        if (cfg::kLiveCampState ? !world.camp_awake(cv) : world.round - g.hit_round > 2) continue; // asleep
        d += g.members[cv.member].strength;
    }
    return d * me.camp_mitigation();
}

// Incoming damage at tile p over the next enemy turn, plus one more round of basic
// attacks if any enemy can stun us there (we could not step away). Includes enemies
// seen in the last few rounds and awake camps.
float champ_danger_at(vec2 p) {
    float dmg = 0;
    bool stun = false;
    for (std::size_t i = 0; i < world.ghosts.size(); ++i) {
        const int d = burst_dist(world.ghosts[i], p);
        if (d > 8) { dmg += 0.0f; continue; }
        const BurstRow& r = burst_row_at(i, d);
        dmg += r.dmg[d];
        stun = stun || r.stun[d];
    }
    if (stun)
        for (const auto& e : world.ghosts)
            if (cheb(e.pos, p) - (world.round - e.seen) <= (e.range <= 1 ? 2 : e.range)) dmg += e.str;
    return dmg;
}

float danger_at(vec2 p) { return champ_danger_at(p) + camp_threat_at(p); }

// Damage over a short exchange (5 turns): basic attacks plus spells that are ready.
float dmg5(float str, float foc, bc::champion_type type, const std::int32_t* cd) {
    float d = 5.0f * str;
    const Kit* kit = kit_of(type);
    if (!kit) return d;
    for (int i = 0; i < 2; ++i) {
        const auto& k = (*kit)[static_cast<std::size_t>(i)];
        // kDmg5CdWindow >= 0: a spell back within that many turns counts in full, one further away
        // with kDmg5CdFrac (an exchange outlasts a cooldown of 8; the old rule counted only spells
        // ready this turn, so a Focus Ren or Tavi that had just cast looked harmless: ladder bodies
        // engaged at 'advantage' 6-20 and died in two turns).
        float w = 1.0f;
        if (cd && cd[i] != 0) {
            if (cfg::kDmg5CdWindow < 0) continue;
            w = cd[i] <= cfg::kDmg5CdWindow ? 1.0f : cfg::kDmg5CdFrac;
        }
        if (is_damage(k.kind)) d += w * k.mod * foc;
        else if (k.kind == bc::ability_kind::attack_reset) d += w * str;
    }
    return d;
}

struct Battle {
    float our_hp = 0, our_dmg = 0, their_hp = 0, their_dmg = 0;
    float adv = 1;   // > 1: we win the exchange
    float adv_engage = 1; // the same, counting enemies seen lately but out of sight now (kEngageMemoryRounds)
    int nearest = 99;
    bool ally_engaged = false; // an ally is already trading blows with these enemies
};

Battle assess_battle() {
    Battle b;
    std::int32_t my_cd[2] = { 0, 0 };
    for (const auto& a : me.abilities) {
        if (a.slot < 0) continue;
        my_cd[a.slot] = a.ready ? 0 : 1;
        if (cfg::kDmg5CdWindow >= 0 && !a.ready) {
            std::int32_t cd = 8; // the exact cooldown, read only in fights (solo races keep their fuel use)
            if (bc::detail::sdk_champion_cooldown(me.handle, static_cast<std::uint32_t>(a.slot), &cd) != 0) cd = 8;
            my_cd[a.slot] = std::max<std::int32_t>(1, cd);
        }
    }
    b.our_hp = me.hp;
    b.our_dmg = dmg5(me.str, me.foc, me.type, my_cd);
    // Allies count if they are near me or already in contact with the enemies I see.
    for (const auto& a : world.allies) {
        if (cfg::kActiveAllies && (a.recalling || a.submitting || a.teleporting)) continue;
        bool in_fight = cheb(a.pos, me.pos) <= 6;
        for (const auto& e : world.enemies)
            if (!in_fight && cheb(e.pos, me.pos) <= 8 && cheb(a.pos, e.pos) <= 5) in_fight = true;
        if (!in_fight) continue;
        b.our_hp += a.hp;
        b.our_dmg += dmg5(a.str, a.foc, a.type, a.cd);
        for (const auto& e : world.enemies)
            if (cheb(a.pos, e.pos) <= 4) b.ally_engaged = true;
    }
    for (const auto& e : world.ghosts) {
        const int d = std::max(0, cheb(e.pos, me.pos) - (world.round - e.seen));
        b.nearest = std::min(b.nearest, d);
        if (d > 8) continue;
        b.their_hp += e.hp;
        b.their_dmg += dmg5(e.str, e.foc, e.type, e.cd);
    }
    if (b.their_hp <= 0 || b.their_dmg <= 0) { b.adv = 99; return b; }
    b.their_dmg += 5.0f * camp_threat_at(me.pos); // camps already hitting me fight on their side
    b.adv = (b.our_hp * b.our_dmg) / std::max(1.0f, b.their_hp * b.their_dmg);
    b.adv_engage = b.adv;
    if (cfg::kEngageMemoryRounds > 0) {
        // Engaging: enemies that stepped out of sight lately (bushes, vision edges) are
        // probably still around this fight (ladder death logs: bodies engaged one visible
        // enemy at 'advantage' 3-30 and met three).
        float hp = b.their_hp, dmg = b.their_dmg;
        for (const auto& e : world.recent) {
            if (world.round - e.seen > cfg::kEngageMemoryRounds || world.round == e.seen) continue;
            bool visible = false;
            for (const auto& v : world.ghosts)
                if (v.handle == e.handle) { visible = true; break; }
            if (visible) continue;
            if (cheb(e.pos, me.pos) - (world.round - e.seen) > 8) continue;
            hp += e.hp;
            dmg += dmg5(e.str, e.foc, e.type, e.cd);
        }
        b.adv_engage = (b.our_hp * b.our_dmg) / std::max(1.0f, hp * dmg);
    }
    if (cfg::kUnseenEngageWeight > 0.0f) {
        // Enemies out of sight that could be in this fight by now (walking from where they were
        // last seen, or from their spawn if never seen) count with a weight: the contest opening
        // lost five bodies engaging one visible enemy at 'advantage' 8-50 with four in the bushes.
        float hp = 0, dmg = 0;
        for (int i = 0; i < world.n_enemy; ++i) {
            const auto iu = static_cast<std::size_t>(i);
            bool visible = false;
            for (const auto& v : world.ghosts)
                if (v.handle == world.enemy_handle[iu]) { visible = true; break; }
            if (visible) continue;
            const int seen = world.enemy_seen_at[iu];
            // kUnseenOpening / kUnseenMaxAge: never-seen enemies only count in the opening, seen
            // ones only for a while after their last sighting (0 = no limit).
            if (seen < 0 && cfg::kUnseenOpening > 0 && world.round > cfg::kUnseenOpening) continue;
            if (seen >= 0 && cfg::kUnseenMaxAge > 0 && world.round - seen > cfg::kUnseenMaxAge) continue;
            const int reach = seen >= 0 ? cheb(world.enemy_last[iu].pos, me.pos) - (world.round - seen)
                                        : cheb(world.enemy_spawn_c, me.pos) - world.round;
            if (reach > 8) continue;
            float w = cfg::kUnseenEngageWeight;
            if (seen >= 0 && world.round - seen <= cfg::kEngageMemoryRounds) w = 1.0f;
            if (seen >= 0) {
                const auto& e = world.enemy_last[iu];
                hp += w * e.max_hp;
                dmg += w * dmg5(e.str, e.foc, e.type, nullptr);
            } else {
                hp += w * 900.0f;
                dmg += w * 375.0f;
            }
        }
        if (hp > 0) b.adv_engage = (b.our_hp * b.our_dmg) / std::max(1.0f, (b.their_hp + hp) * (b.their_dmg + dmg));
    }
    return b;
}

// My own best burst against one enemy this turn (attack + best ready damage spell).
float my_burst_on(const Seen& e) {
    const int d = cheb(e.pos, me.pos);
    float best = 0;
    const bool can_reach_basic = me.role.melee ? d <= 1 + (me.can_move ? 1 : 0) : d <= me.range;
    if (can_reach_basic && me.can_attack) best = me.str;
    for (const auto& a : me.abilities) {
        if (a.slot < 0 || !a.ready || !me.can_cast) continue;
        if (a.kind == bc::ability_kind::attack_reset && can_reach_basic && me.can_attack) best = std::max(best, 2.0f * me.str);
        else if (is_damage(a.kind) && a.modifier > 0 && static_cast<float>(d) <= a.range + 0.5f)
            best = std::max(best, a.modifier * me.foc + (can_reach_basic && me.can_attack ? me.str : 0.0f));
    }
    return best;
}

// Step (or dash) to the reachable tile with the least incoming burst; ties go to
// tiles closer to allies and to home.
void retreat() {
    if (me.recalling || me.submitting) return;
    // Camps that are (probably) awake and could reach any tile considered below
    // (one step, a dash, then a step: within 3 of here, so camps within 6). Collected
    // once: scoring ~30 tiles against every visible camp cost up to 60k fuel a turn.
    struct AwakeCamp { vec2 pos; float str; };
    std::array<AwakeCamp, 24> awake{};
    int n_awake = 0;
    if (cfg::kRetreatCampAware && !cfg::kCampThreatInFights) {
        for (const auto& cv : world.camps) {
            if (n_awake >= static_cast<int>(awake.size())) break;
            if (cv.group < 0 || cheb(cv.pos, me.pos) > 6) continue;
            const auto& g = world.groups[cv.group];
            const float str = g.members[cv.member].strength;
            if (str <= 0) continue;
            if (cfg::kLiveCampState ? !world.camp_awake(cv) : (world.round - g.hit_round > 2 && g.hp_left() + 1.0f >= g.max_hp_total)) continue; // asleep and untouched
            awake[static_cast<std::size_t>(n_awake++)] = AwakeCamp{ cv.pos, str };
        }
    }
    const float mitigation = me.camp_mitigation();
    auto camp_threat = [&](vec2 q) {
        float d = 0;
        for (int i = 0; i < n_awake; ++i)
            if (cheb(awake[static_cast<std::size_t>(i)].pos, q) <= 3) d += awake[static_cast<std::size_t>(i)].str;
        return d * mitigation;
    };
    // Scores of the 5x5 tiles around the starting tile, computed at most once each.
    const vec2 origin = me.pos;
    std::array<float, 25> memo{};
    std::array<bool, 25> have{};
    auto tile_score_raw = [&](vec2 q) {
        // Each tile costs ~2k fuel in a big fight: on a turn close to the 100k limit,
        // leave the remaining tiles unscored rather than overrun.
        if (bc::fuel_remaining() < cfg::kRetreatMinFuel) return -1e9f;
        float s = -danger_at(q) * 10.0f;
        s -= camp_threat(q) * 10.0f;
        int nearest = 99;
        for (const auto& e : world.ghosts) nearest = std::min(nearest, cheb(e.pos, q));
        s += static_cast<float>(std::min(nearest, 9)) * 40.0f;
        if (world.home_f.ready()) s -= static_cast<float>(std::min<int>(world.home_f.at(world.idx(q)), 200)) * 2.0f;
        for (auto a : world.ally_pos)
            if (cheb(a, q) <= 2) s += 15.0f;
        return s;
    };
    auto tile_score = [&](vec2 q) {
        const int dx = q.x - origin.x + 2, dy = q.y - origin.y + 2;
        if (dx < 0 || dy < 0 || dx > 4 || dy > 4) return tile_score_raw(q);
        const std::size_t k = static_cast<std::size_t>(dy * 5 + dx);
        if (!have[k]) { memo[k] = tile_score_raw(q); have[k] = true; }
        return memo[k];
    };
    // Cover the retreat with a stun on the most dangerous adjacent enemy.
    if (me.can_cast && !me.cast) {
        Ability* cc = me.find(bc::ability_kind::cc);
        if (cc && cc->ready && !(cc->excl_move)) {
            const Seen* worst = nullptr;
            for (const auto& e : world.enemies)
                if (cheb(e.pos, me.pos) <= static_cast<int>(cc->range) && (!worst || e.threat > worst->threat)) worst = &e;
            if (worst && cheb(worst->pos, me.pos) <= 2) {
                try {
                    if (bc::self().abilities()[cc->slot].use(champ_obj(*worst))) {
                        cc->ready = false;
                        me.cast = true;
                        me.can_cast = false;
                    }
                } catch (const std::exception&) {
                }
            }
        }
    }
    // Melee: the move and the attack are separate allowances, so hit an adjacent
    // enemy first (lowest HP) and still step away.
    if (cfg::kRetreatHitFirst && me.role.melee && me.can_attack && !me.attacked && me.can_move && !me.moved) {
        const Seen* adj = nullptr;
        for (const auto& e : world.enemies)
            if (cheb(e.pos, me.pos) <= me.range && (!adj || e.hp < adj->hp)) adj = &e;
        if (adj) { try { attack_unit(champ_obj(*adj)); } catch (const std::exception&) {} }
    }
    std::vector<vec2> threats;
    for (const auto& e : world.ghosts) threats.push_back(e.pos);
    // Dash (Issac / Ren / Vendetta / Vesper) when it lands somewhere clearly safer than
    // any single step; the ordinary move is still available afterwards.
    if (cfg::kRetreatDash && me.can_cast && !me.cast) {
        Ability* dash = me.find(bc::ability_kind::dash);
        if (dash && dash->ready) {
            float step_best = tile_score(me.pos);
            for (auto d : kDirs) {
                const vec2 q = me.pos + d;
                if (world.walkable(q) && !world.is_occupied(q)) step_best = std::max(step_best, tile_score(q));
            }
            vec2 dbest{ -1, -1 };
            float dbs = step_best + 200.0f;  // worth a cooldown only if clearly better
            for (int dx = -2; dx <= 2; ++dx)
                for (int dy = -2; dy <= 2; ++dy) {
                    if (std::max(std::abs(dx), std::abs(dy)) != 2) continue;
                    const vec2 t{ me.pos.x + dx, me.pos.y + dy };
                    if (!world.walkable(t) || world.is_occupied(t)) continue;
                    const float s = tile_score(t);
                    if (s > dbs) { dbs = s; dbest = t; }
                }
            if (dbest.x >= 0) {
                try {
                    if (bc::self().abilities()[dash->slot].use(dbest)) {
                        me.pos = dbest;
                        me.cast = true;
                        me.can_cast = false;
                        dash->ready = false;
                    }
                } catch (const std::exception&) {
                }
            }
        }
    }
    if (!me.can_move || me.moved) return;
    vec2 best = me.pos;
    float bs = tile_score(me.pos);
    for (auto d : kDirs) {
        const vec2 q = me.pos + d;
        if (!world.walkable(q) || world.is_occupied(q)) continue;
        const float s = tile_score(q);
        if (s > bs) { bs = s; best = q; }
    }
    if (best != me.pos) {
        try {
            if (bc::self().move_absolute(best)) {
                me.pos = best;
                me.moved = true;
                me.can_move = false;
                if (!me.role.melee) me.can_attack = false;
            }
        } catch (const std::exception&) {
        }
    } else {
        step_away(threats, true);
    }
}

// Pick the enemy most worth focusing: low HP, carrying gems, channeling, close.
int pick_target(float budget_turns) {
    int best = -1;
    float bs = 0;
    for (std::size_t i = 0; i < world.enemies.size(); ++i) {
        const auto& e = world.enemies[i];
        const int d = cheb(e.pos, me.pos);
        if (d > 8) continue;
        float s = (1.0f + static_cast<float>(e.gems) / 30.0f) / std::max(50.0f, e.hp);
        if (e.submitting || e.recalling) s *= 3.0f;
        const int gap = std::max(0, d - me.range);
        if (static_cast<float>(gap) > budget_turns) continue;
        s /= 1.0f + 0.35f * static_cast<float>(gap);
        if (s > bs) { bs = s; best = static_cast<int>(i); }
    }
    return best;
}

// Team fight layer: the enemy the team focuses. The posted focus if I see it within reach (a little farther
// than my own engage budget), else the best one for me: low health, carried gems, channelling, and Cassi /
// Issac (one kill takes both bodies).
int focus_pick(float budget_turns) {
    const int posted = cfg::kTeamShare && team.fight_live() ? team.fight_focus() : -1;
    int best = -1;
    float bs = 0;
    for (std::size_t i = 0; i < world.enemies.size(); ++i) {
        const auto& e = world.enemies[i];
        const int d = cheb(e.pos, me.pos);
        if (d > 8) continue;
        const int gap = std::max(0, d - me.range);
        if (static_cast<int>(e.type) == posted && static_cast<float>(gap) <= budget_turns + 2.0f) return static_cast<int>(i);
        if (static_cast<float>(gap) > budget_turns) continue;
        float s = (1.0f + static_cast<float>(e.gems) / 30.0f) / std::max(50.0f, e.hp);
        if (e.submitting || e.recalling) s *= 3.0f;
        if (e.type == bc::champion_type::cassi || e.type == bc::champion_type::issac) s *= cfg::kFocusLinkedBonus;
        s /= 1.0f + 0.35f * static_cast<float>(gap);
        if (s > bs) { bs = s; best = static_cast<int>(i); }
    }
    return best;
}

// Standing on a camp reward I am capturing (joining a fight would reset the capture).
bool on_reward_tile() {
    if (!world.in_bounds(me.pos)) return false;
    const int code = world.tile_gm[world.idx(me.pos)];
    return code >= 0 && world.groups[code >> 4].state == GroupState::reward;
}

std::vector<int> order_from(int first) {
    std::vector<int> order;
    if (first >= 0) order.push_back(first);
    std::vector<int> rest;
    for (std::size_t i = 0; i < world.enemies.size(); ++i)
        if (static_cast<int>(i) != first && cheb(world.enemies[i].pos, me.pos) <= 6) rest.push_back(static_cast<int>(i));
    std::sort(rest.begin(), rest.end(), [](int a, int b) { return world.enemies[a].hp < world.enemies[b].hp; });
    order.insert(order.end(), rest.begin(), rest.end());
    return order;
}

} // namespace

float move_danger(vec2 p) { return champ_danger_at(p); }
bool g_allow_risky_move = false;

void fight_init() {
    if (!kits_ready) init_kits();
}

// Is it safe to start a channel of `turns` turns here? Tributes are only broken by
// stuns and death (damage does not stop them), so check for a ready stun that can
// reach us during the channel and for enough sustained damage to kill us.
bool channel_safe(int turns) {
    if (world.ghosts.empty()) return true;
    float dmg = 0;
    for (const auto& e : world.ghosts) {
        const int d = std::max(0, cheb(e.pos, me.pos) - (world.round - e.seen));
        const Kit* kit = kit_of(e.type);
        if (kit)
            for (int i = 0; i < 2; ++i) {
                const auto& k = (*kit)[static_cast<std::size_t>(i)];
                if (!k.valid || !k.stun) continue;
                const int ready_in = std::max(0, e.cd[i]);
                // walking during the channel brings it closer by one tile per turn
                if (ready_in < turns && static_cast<float>(d - (turns - ready_in)) <= k.range + k.radius) return false;
            }
        const Burst b = burst_of(e, me.pos);
        const int reach = e.range <= 1 ? 1 : e.range;
        const int arrive = std::max(0, d - reach);         // turns before it can start hitting
        if (arrive < turns) dmg += b.dmg + e.str * static_cast<float>(turns - arrive - 1);
    }
    return dmg < me.hp * 0.7f;
}

// Local analysis only: how often each branch below is taken (FORGE_PROF) and what the
// last check saw (FORGE_BLACKBOX death recorder).
unsigned g_fight_branch[12] = {};
int g_focus_type = -1;
int g_disengage_until = -1;
vec2 g_disengage_from{};

namespace {
// kDisengage: remember where the enemies I backed off from stand (their centroid) for a while.
void mark_disengage() {
    if (!disengage_map() || world.enemies.empty()) return;
    int sx = 0, sy = 0;
    for (const auto& e : world.enemies) { sx += e.pos.x; sy += e.pos.y; }
    const int n = static_cast<int>(world.enemies.size());
    g_disengage_from = { sx / n, sy / n };
    g_disengage_until = world.round + cfg::kDisengageRounds;
}
} // namespace
int g_bb_branch = -1, g_bb_adv = 0, g_bb_danger = 0, g_bb_nearest = 99, g_bb_round = -1;
#if FIGHT_STATS
#define FIGHT_BRANCH(n) do { ++g_fight_branch[n]; g_bb_branch = (n); } while (0)
#else
#define FIGHT_BRANCH(n) ((void)0)
#endif

namespace {
// Team fight layer: a healthy body out of sight of a live team fight nearby walks to it (branch 9).
bool join_team_fight() {
    if (me.hp_frac() < cfg::kTeamJoinMinHp || me.gems >= static_cast<std::uint32_t>(cfg::kTeamJoinMaxGems) || on_reward_tile()) return false;
    const vec2 at = team.fight_at();
    if (cheb(at, me.pos) <= 2) return false;
    if (!step_to(ring(at, 2), true)) return false;
    LOG("  fight: join team fight at (%d,%d)\n", at.x, at.y);
    FIGHT_BRANCH(9);
    return true;
}
} // namespace

bool handle_champions() {
#if FIGHT_STATS
    g_bb_branch = -1;
    g_bb_round = world.round;
    g_bb_adv = -1;
    g_bb_danger = -1;
    g_bb_nearest = 99;
#endif
    // Team fight layer (kTeamFight maps): a fight an ally posted lately within reach commits me to it.
    const bool tfl = team_fight_on();
    const bool near_fight = tfl && cfg::kTeamShare && team.fight_live() && cheb(team.fight_at(), me.pos) <= cfg::kTeamJoinDist;
    const bool live = near_fight && cfg::kTeamCommit;
    g_focus_type = -1;
    if (world.enemies.empty() && world.ghosts.empty()) return near_fight && cfg::kTeamJoin && join_team_fight();
    use_altar_lock_if_useful();
    const Battle b = assess_battle();
    if (b.nearest > 8) return near_fight && cfg::kTeamJoin && join_team_fight();

    const float danger = danger_at(me.pos);
#if FIGHT_STATS
    g_bb_adv = static_cast<int>(std::min(99.0f, b.adv) * 100.0f);
    g_bb_danger = static_cast<int>(danger);
    g_bb_nearest = b.nearest;
#endif
    const float safety = me.role.linked ? cfg::kLinkedDangerFrac : (live ? cfg::kTeamDangerFrac : cfg::kDangerFrac);

    // 1. A kill I can finish this turn (a target that keeps surviving, e.g. behind a
    // shield or out of reach, is dropped after a few turns).
    static std::uint32_t kill_handle = 0xFFFFFFFFu;
    static int kill_turns = 0, kill_round = -10;
    if (world.round - kill_round > 1) kill_turns = 0;
    for (std::size_t i = 0; i < world.enemies.size(); ++i) {
        const auto& e = world.enemies[i];
        if (cfg::kKillChaseLimit > 0 && e.handle == kill_handle && kill_turns >= cfg::kKillChaseLimit) continue;
        // kKillTwoTurns: also an enemy I finish next turn with a basic attack, if I survive two of
        // its team's turns (52% of v20's deaths against the top teams came while backing away).
        const float burst = my_burst_on(e);
        const bool two = cfg::kKillTwoTurns && burst > 0.0f && e.hp <= burst + me.str && 2.0f * danger < me.hp;
        if ((e.hp <= burst && danger < me.hp * 1.5f) || two) {
            if (e.handle != kill_handle) { kill_handle = e.handle; kill_turns = 0; }
            ++kill_turns;
            kill_round = world.round;
            if (tfl) { if (cfg::kTeamShare) team.post_fight(static_cast<int>(e.type), e.pos); g_focus_type = static_cast<int>(e.type); }
            g_allow_risky_move = true;
            fight_enemies(order_from(static_cast<int>(i)), true);
            g_allow_risky_move = false;
            LOG("  fight: secure kill\n");
            FIGHT_BRANCH(0);
            return true;
        }
    }
    // 2. The next enemy turn could kill me (or nearly): get out.
    if (danger >= me.hp * safety) {
        LOG("  fight: retreat danger %d hp %d\n", (int)danger, (int)me.hp);
        FIGHT_BRANCH(1);
        if (cfg::kDistress && !team_share_on()) team.set_distress(true);
        mark_disengage();
        retreat();
        opportunistic_actions();
        return true;
    }
    // 3. Clearly winning locally (or an ally is already fighting and together we
    //    hold the edge): engage.
    float need_adv = me.role.melee ? (b.ally_engaged ? cfg::kAssistAdv : cfg::kEngageAdv)
                                   : (b.ally_engaged ? cfg::kCasterAssistAdv : cfg::kCasterEngageAdv);
    // kCassiNoInitiate: Cassi (700 HP, Issac dies with her) joins fights allies are in, never opens one.
    if (cfg::kCassiNoInitiate && me.type == bc::champion_type::cassi && !b.ally_engaged && !live) need_adv = 1e9f;
    // A live team fight: stay in it down to kTeamCommitAdv (backing off mid-fight hands out free hits).
    const bool commit = live && b.adv_engage < need_adv;
    if (live) need_adv = std::min(need_adv, cfg::kTeamCommitAdv);
    if (b.adv_engage >= need_adv && me.hp_frac() >= (live ? 0.2f : cfg::kEngageMinHp)) {
        const float budget = me.role.melee ? cfg::kEngageGap : cfg::kEngageGapCaster;
        const int t = tfl ? focus_pick(budget) : pick_target(budget);
        if (t >= 0) {
            LOG("  fight: engage adv %d/100%s\n", (int)(b.adv * 100), commit ? " (team commit)" : "");
            if (tfl) {
                const auto& e = world.enemies[static_cast<std::size_t>(t)];
                if (cfg::kTeamShare) team.post_fight(static_cast<int>(e.type), e.pos);
                g_focus_type = static_cast<int>(e.type);
            }
            FIGHT_BRANCH(commit ? 10 : 2);
            fight_enemies(order_from(t), true);
            return true;
        }
    }
    // 3b. Wounded ranged bodies do not linger near enemy champions.
    if (!me.role.melee && me.hp_frac() < cfg::kSquishyAwayHp && b.nearest <= cfg::kSquishyAwayDist && b.adv < 4.0f) {
        retreat();
        opportunistic_actions();
        return true;
    }
    // 4. Clearly losing (or carrying a lot near enemies): back off before contact.
    const bool rich = me.gems >= static_cast<std::uint32_t>(cfg::kRichGems) && b.adv < 2.0f;
    // Standoff: enemies hovering at the edge of the retreat radius without closing in or
    // hitting us must not freeze us forever.
    static int standoff = 0, last_nearest = 99, last_round = -10;
    if (world.round - last_round > 1) standoff = 0;
    const bool pressed = me.damaged || b.nearest < last_nearest || b.nearest <= 2;
    if ((b.adv < cfg::kRetreatAdv || rich) && b.nearest <= cfg::kRetreatRadius && !pressed) ++standoff; else if (pressed) standoff = 0;
    last_nearest = b.nearest;
    last_round = world.round;
    const bool ignore_hover = cfg::kStandoffRounds > 0 && standoff > cfg::kStandoffRounds && me.hp_frac() >= 0.5f &&
                              (!cfg::kStandoffTouchingOnly || dplan.touching_spawns);
    if ((b.adv < cfg::kRetreatAdv || rich) && b.nearest <= cfg::kRetreatRadius && !ignore_hover) {
        LOG("  fight: back off adv %d/100\n", (int)(b.adv * 100));
        FIGHT_BRANCH(rich && b.adv >= cfg::kRetreatAdv ? 4 : 3);
        if (cfg::kDistress && !rich && !team_share_on()) team.set_distress(true);
        mark_disengage();
        retreat();
        opportunistic_actions();
        return true;
    }
    // 5. Even fight: never stand in an enemy's reach doing something else.
    //    Channelers in reach get stunned / hit; an enemy I can strike this turn gets
    //    fought; if they can hit me but I cannot reach them, step out of range.
    for (std::size_t i = 0; i < world.enemies.size(); ++i) {
        const auto& e = world.enemies[i];
        if ((e.submitting || e.recalling) && cheb(e.pos, me.pos) <= 5) {
            fight_enemies(order_from(static_cast<int>(i)), true);
            FIGHT_BRANCH(5);
            return true;
        }
    }
    const float poke = champ_danger_at(me.pos);
    const bool shrug = cfg::kPokeTolerance > 0.0f && me.role.melee && me.hp_frac() >= 0.6f && poke < me.hp * cfg::kPokeTolerance;
    if (cfg::kNoFreeHits && poke > 0.0f && !shrug) {
        int reachable = -1;
        float best_hp = 1e30f;
        for (std::size_t i = 0; i < world.enemies.size(); ++i) {
            const auto& e = world.enemies[i];
            const int d = cheb(e.pos, me.pos);
            const int strike = me.role.melee ? 2 : me.range;   // melee may step then hit
            if (d <= strike && e.hp < best_hp) { best_hp = e.hp; reachable = static_cast<int>(i); }
        }
        if (reachable >= 0 && me.hp_frac() >= 0.35f && !(cfg::kCasterNoPoke && !me.role.melee)) {
            LOG("  fight: answer poke\n");
            FIGHT_BRANCH(6);
            fight_enemies(order_from(reachable), true);
            return true;
        }
        LOG("  fight: leave poke range\n");
        FIGHT_BRANCH(7);
        mark_disengage();
        retreat();
        opportunistic_actions();
        return true;
    }
    return false;
}
