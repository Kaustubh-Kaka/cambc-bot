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
    if (cfg::kUnseenEngageWeight > 0.0f || cfg::kFogEngage) {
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
            float w = cfg::kFogEngage ? std::min(1.0f, fog_rate(world.occ8) * cfg::kFogEngageMul) : cfg::kUnseenEngageWeight;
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
} // namespace

// kTargetScore: kill value per health of an enemy champion.
float target_score(const Seen& e) {
    float s = (1.0f + static_cast<float>(e.gems) / 30.0f) / std::max(50.0f, e.hp);
    if (e.submitting || e.recalling) s *= 3.0f;
    if (e.type == bc::champion_type::cassi || e.type == bc::champion_type::issac) s *= cfg::kLinkedTargetMul;
    else if (e.type == bc::champion_type::ren) s *= cfg::kRenTargetMul;
    return s;
}

// kTargetRule (arena micro switches): the target value that replaces the default in every target choice.
float rule_score(const Seen& e) {
    float s;
    switch (cfg::kTargetRule) {
    case 1: s = std::max(1.0f, e.threat) / std::max(50.0f, e.hp); break;
    case 2: s = 1.0f / std::max(50.0f, e.hp); break;
    case 3: s = 1.0f / (1.0f + static_cast<float>(cheb(e.pos, me.pos))); break;
    default: s = (e.range > 1 ? 2.0f : 1.0f) / std::max(50.0f, e.hp); break;
    }
    if (cfg::kTargetRule != 3) {
        if (e.type == bc::champion_type::cassi || e.type == bc::champion_type::issac) s *= 2.0f;
        s *= 1.0f + static_cast<float>(e.gems) / 30.0f;
    }
    if (e.submitting || e.recalling) s *= 3.0f;
    return s;
}

namespace {

int pick_target(float budget_turns) {
    int best = -1;
    float bs = 0;
    for (std::size_t i = 0; i < world.enemies.size(); ++i) {
        const auto& e = world.enemies[i];
        const int d = cheb(e.pos, me.pos);
        if (d > 8) continue;
        float s = (1.0f + static_cast<float>(e.gems) / 30.0f) / std::max(50.0f, e.hp);
        if (e.submitting || e.recalling) s *= 3.0f;
        if (cfg::kTargetScore) s = target_score(e);
        if (cfg::kTargetRule) s = rule_score(e);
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
    const int posted = team_share_on() && team.fight_live() ? team.fight_focus() : -1;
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
        if (cfg::kTargetScore) s = target_score(e);
        if (cfg::kTargetRule) s = rule_score(e);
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
    if (cfg::kTargetRule)
        std::sort(rest.begin(), rest.end(), [](int a, int b) { return rule_score(world.enemies[a]) > rule_score(world.enemies[b]); });
    else if (cfg::kTargetScore)
        std::sort(rest.begin(), rest.end(), [](int a, int b) { return target_score(world.enemies[a]) > target_score(world.enemies[b]); });
    else
        std::sort(rest.begin(), rest.end(), [](int a, int b) { return world.enemies[a].hp < world.enemies[b].hp; });
    order.insert(order.end(), rest.begin(), rest.end());
    return order;
}

// ---- Fight simulator (kFightSim) ------------------------------------------------------------
// The local fight played forward kSimRounds rounds. Our side follows one plan (engage the most valuable
// target in reach, hold and hit what is in reach, retreat); the enemies always press in on the most valuable
// target they can reach (the top teams stand and fight). Units act alternately by team, the starting team
// swapping every round, with one move, one basic attack and one cast each and the kits read from the engine:
// ranged units cannot move and attack, "excludes walking" spells need a turn without a step, stuns skip the
// next turn, resets give a second attack, dashes move two tiles, shields absorb, heals restore, Ren reflects,
// Varg splashes, Cassi and Issac die together. Space is the matrix of pairwise Chebyshev distances only: a
// step toward a target shortens that distance and those to units beyond it, a step back lengthens those to
// the opponents within 4 (walls and stacking are ignored over the short horizon). Fuel: wasm costs 40-70
// fuel per inner-loop iteration and tile moves cost ~600 each, so nothing here touches the map.
namespace sim {

enum Plan : int { kEngage = 0, kHold = 1, kRetreat = 2 };
constexpr int kMax = cfg::kSimMaxUnits;

struct U {
    vec2 pos{};
    float hp = 0, max_hp = 1, str = 0, foc = 0, shield = 0, value = 1;
    const Kit* kit = nullptr;
    std::int8_t cd[2] = { 0, 0 };
    std::int8_t reach[2] = { -1, -1 }; // damage spell reach per slot (range + area radius), -1 = none
    std::int8_t k_heal = -1, k_shield = -1, k_dash = -1, k_reset = -1;
    std::int8_t team = 0, range = 1, partner = -1;
    bool melee = true, alive = true, acts = true, stunned = false;
    bool hit = false, hit_now = false; // took damage in the previous / this simulated round (kSimOppModel 2)
    bc::champion_type type{};
    int enemy = -1; // index in world.enemies (visible enemies only)
};

struct State {
    std::array<U, kMax> u{};
    std::uint8_t d[kMax][kMax]{};  // pairwise Chebyshev distances (capped at 99)
    std::int8_t side[2][kMax]{};   // unit indices per team
    std::int8_t ns[2] = { 0, 0 };
    int n = 0;
    bool press = true;             // the enemies press in (else they hold and hit what comes in reach)
};

inline int sgn(int v) { return (v > 0) - (v < 0); }
inline int dist(vec2 a, vec2 b) {
    int dx = a.x - b.x, dy = a.y - b.y;
    dx = dx < 0 ? -dx : dx;
    dy = dy < 0 ? -dy : dy;
    return dx > dy ? dx : dy;
}

void kill(State& s, int i) {
    U& v = s.u[i];
    if (!v.alive) return;
    v.alive = false;
    v.hp = 0;
    if (v.partner >= 0) kill(s, v.partner);
}

void deal(State& s, int src, int dst, float dmg) {
    U& v = s.u[dst];
    if (!v.alive || dmg <= 0) return;
    if (v.shield > 0) {
        const float a = std::min(v.shield, dmg);
        v.shield -= a;
        dmg -= a;
    }
    v.hp -= dmg;
    v.hit_now = true;
    if (v.type == bc::champion_type::ren && s.u[src].alive) { // retaliation, even as Ren dies
        U& a = s.u[src];
        a.hp -= 0.2f * v.foc;
        if (a.hp <= 0) kill(s, src);
    }
    if (v.hp <= 0) kill(s, dst);
}

void stun(State& s, int t) {
    if (s.u[t].alive && s.u[t].type != bc::champion_type::marcella) s.u[t].stunned = true;
}

void basic(State& s, int i, int t) {
    const float str = s.u[i].str;
    deal(s, i, t, str);
    if (s.u[i].type == bc::champion_type::varg) { // splash on the target's neighbours
        const int foe = 1 - s.u[i].team;
        for (int q = 0; q < s.ns[foe]; ++q) {
            const int j = s.side[foe][q];
            if (j != t && s.u[j].alive && s.d[t][j] <= 1) deal(s, i, j, str);
        }
    }
}

// Damage, stun or area spell from slot k on target t (area spells land on its tile).
void cast(State& s, int i, int k, int t) {
    U& u = s.u[i];
    const KitSpell& c = (*u.kit)[static_cast<std::size_t>(k)];
    u.cd[k] = 8;
    const float dmg = c.mod * u.foc;
    if (c.kind == bc::ability_kind::aoe_damage) {
        const int r = static_cast<int>(c.radius);
        const int foe = 1 - u.team;
        for (int q = 0; q < s.ns[foe]; ++q) {
            const int j = s.side[foe][q];
            if (!s.u[j].alive || s.d[t][j] > r) continue;
            deal(s, i, j, dmg);
            if (c.stun) stun(s, j);
        }
    } else {
        deal(s, i, t, dmg);
        if (c.stun) stun(s, t);
    }
}

// The best ready damage spell that reaches distance dd (no "excludes walking" one after a step).
int best_spell(const U& u, int dd, bool allow_excl) {
    int best = -1;
    float bv = 0;
    for (int k = 0; k < 2; ++k) {
        if (u.reach[k] < 0 || u.cd[k] > 0 || dd > u.reach[k] - cfg::kSimSpellCut) continue;
        const KitSpell& c = (*u.kit)[static_cast<std::size_t>(k)];
        if (c.excl && !allow_excl) continue;
        const float v = c.mod * u.foc + (c.stun ? 50.0f : 0.0f);
        if (v > bv || best < 0) { bv = v; best = k; }
    }
    return best;
}

// One step toward unit t: the distance to t shrinks (not below 1), and so does the distance to every unit
// closer to t than to me (it lies ahead).
void step_toward(State& s, int i, int t) {
    if (s.d[i][t] <= 1) return;
    for (int j = 0; j < s.n; ++j) {
        if (j == i) continue;
        const int dj = s.d[i][j];
        if (j == t || (s.d[t][j] < dj && dj > 1)) s.d[i][j] = s.d[j][i] = static_cast<std::uint8_t>(dj - 1);
    }
}

// One step back: one tile farther from every opponent within 8.
void step_away(State& s, int i) {
    const int foe = 1 - s.u[i].team;
    for (int q = 0; q < s.ns[foe]; ++q) {
        const int j = s.side[foe][q];
        if (s.d[i][j] <= 8) s.d[i][j] = s.d[j][i] = static_cast<std::uint8_t>(s.d[i][j] + 1);
    }
}

void tick(U& u) {
    if (u.cd[0] > 0) --u.cd[0];
    if (u.cd[1] > 0) --u.cd[1];
}

void act(State& s, int i, int plan) {
    U& u = s.u[i];
    if (!u.alive || !u.acts) return;
    if (u.stunned) { u.stunned = false; tick(u); return; }
    // One scan of the opponents: the nearest, the best target within the plan's reach, the weakest in range.
    const int foe = 1 - u.team;
    const int budget = plan == kHold ? 0 : (i == 0 ? cfg::kSimMyBudget : cfg::kSimOtherBudget);
    int rch = u.range;
    for (int k = 0; k < 2; ++k)
        if (u.reach[k] > rch && u.cd[k] <= 0) rch = u.reach[k];
    int best = -1, weak = -1, nearest = 99;
    float bs = 0;
    for (int q = 0; q < s.ns[foe]; ++q) {
        const int j = s.side[foe][q];
        const U& o = s.u[j];
        if (!o.alive) continue;
        const int dd = s.d[i][j];
        if (dd < nearest) nearest = dd;
        if (dd <= u.range && (weak < 0 || o.hp < s.u[weak].hp)) weak = j;
        const int gap = dd - rch;
        if (gap > budget) continue;
        const float sc = o.value / (std::max(50.0f, o.hp) * (1.0f + 0.35f * static_cast<float>(gap > 0 ? gap : 0)));
        if (sc > bs) { bs = sc; best = j; }
    }
    if (nearest == 99) { tick(u); return; }
    bool cast_done = false;
    // Support casts: heal the ally missing the most, shield myself when threatened.
    if (u.k_heal >= 0 && u.cd[u.k_heal] <= 0) {
        const KitSpell& c = (*u.kit)[static_cast<std::size_t>(u.k_heal)];
        const float amount = c.mod * u.foc;
        int h = -1;
        float miss = amount * 0.5f;
        for (int q = 0; q < s.ns[u.team]; ++q) {
            const int j = s.side[u.team][q];
            const U& a = s.u[j];
            if (j != i && a.alive && s.d[i][j] <= static_cast<int>(c.range) && a.max_hp - a.hp > miss) { miss = a.max_hp - a.hp; h = j; }
        }
        if (h >= 0) {
            s.u[h].hp = std::min(s.u[h].max_hp, s.u[h].hp + amount);
            u.cd[u.k_heal] = 8;
            cast_done = true;
        }
    }
    if (!cast_done && u.k_shield >= 0 && u.cd[u.k_shield] <= 0 && nearest <= 2 && u.hp < 0.9f * u.max_hp) {
        u.shield = (*u.kit)[static_cast<std::size_t>(u.k_shield)].mod * u.foc;
        u.cd[u.k_shield] = 8;
        cast_done = true;
    }
    if (plan == kRetreat) {
        if (u.melee && weak >= 0) basic(s, i, weak);
        if (!cast_done && u.k_dash >= 0 && u.cd[u.k_dash] <= 0 && nearest <= 2) {
            step_away(s, i);
            step_away(s, i);
            u.cd[u.k_dash] = 8;
        }
        if (nearest <= 4) step_away(s, i);
        tick(u);
        return;
    }
    if (best < 0) {
        if (weak >= 0) basic(s, i, weak);
        tick(u);
        return;
    }
    const int t = best;
    int dd = s.d[i][t];
    // 1. A damage spell that reaches from here: cast it without a step (stand and fight).
    const int sk = cast_done ? -1 : best_spell(u, dd, true);
    bool moved = false;
    if (sk >= 0 && (*u.kit)[static_cast<std::size_t>(sk)].excl) {
        cast(s, i, sk, t);
        cast_done = true;
    } else if (plan == kEngage && dd > u.range) {
        if (!cast_done && u.melee && dd >= 3 && u.k_dash >= 0 && u.cd[u.k_dash] <= 0) {
            step_toward(s, i, t);
            step_toward(s, i, t);
            u.cd[u.k_dash] = 8;
            cast_done = true;
        }
        step_toward(s, i, t);
        moved = true;
        dd = s.d[i][t];
    }
    // 2. Basic attack: the target if in range, else (no step taken) the weakest in range.
    int bt = s.u[t].alive && dd <= u.range ? t : (!moved && weak >= 0 && s.u[weak].alive ? weak : -1);
    bool attacked = false;
    if (bt >= 0 && (u.melee || !moved)) {
        basic(s, i, bt);
        attacked = true;
    }
    // 3. The cast left: a spell that still reaches the target, else a reset for a second attack.
    if (!cast_done && s.u[t].alive) {
        const int k2 = best_spell(u, s.d[i][t], !moved);
        if (k2 >= 0) {
            cast(s, i, k2, t);
        } else if (attacked && u.k_reset >= 0 && u.cd[u.k_reset] <= 0 && s.u[bt].alive) {
            basic(s, i, bt);
            u.cd[u.k_reset] = 8;
        }
    }
    tick(u);
}

// What unit i does under our plan: me (unit 0) follows it; other bodies below kSimWoundedHp of their health
// back off (both teams pull wounded bodies out). My allies hold (fight what is in reach): each runs its own
// decision from its own view, and assuming they follow my plan sent bodies into fights alone (local, larp23:
// 52 -> 60 of 84 wins, deaths 7.0 -> 5.3 a game). The enemies press in if their side is about as strong as
// ours (else they hold). Tried and worse: enemies holding against our engage and acting first (41-50 of 84).
float dpt(const U& u);

int opp_plan(const State& s, int i, int model) {
    const U& u = s.u[i];
    const float hf = u.hp / u.max_hp;
    int nearest = 99;
    float own = 0, foe = 0, own8 = 0, foe8 = 0;
    for (int j = 0; j < s.n; ++j) {
        const U& o = s.u[j];
        if (!o.alive) continue;
        const int dd = j == i ? 0 : s.d[i][j];
        const float st = o.hp * dpt(o);
        if (o.team == u.team) {
            if (dd <= 5) own += st;
            if (dd <= 8) own8 += st;
        } else {
            if (dd < nearest) nearest = dd;
            if (dd <= 5) foe += st;
            if (dd <= 8) foe8 += st;
        }
    }
    if (model == 2) {
        // Fitted on the local opponents (larp23 / fx2-meta / fx-caster vs v33, 943k samples; held-out accuracy 0.47
        // vs the hand rule's 0.38): behind -> retreat unless hit (adjacent: hold); ahead: wounded retreat, else
        // approach unless hit (then hold).
        const float ra = foe8 > 0 ? own8 / foe8 : 4.0f;
        if (ra <= 0.849f) {
            if (!u.hit) return kRetreat;
            if (hf <= 0.395f) return hf <= 0.084f ? kHold : kRetreat;
            return nearest <= 1 ? kHold : kRetreat;
        }
        if (hf <= 0.295f) return kRetreat;
        return u.hit ? kHold : kEngage;
    }
    const float ratio = foe > 0 ? own / foe : 4.0f;
    if (ratio <= 1.14f) {
        if (nearest <= 1) return kHold;
        if (hf <= 0.45f) return kRetreat;
        return u.melee ? kRetreat : kHold;
    }
    if (hf <= 0.275f) return kRetreat;
    if (hf <= 0.4f || nearest <= 1) return kHold;
    return u.melee ? kEngage : kHold;
}

// kSimAllyModel: how our own bodies actually move in contact (tools/opp_model.py --ours, v32-v33 games, 174k
// samples; held-out accuracy 0.48 vs 0.39 for "allies hold"): not ahead (strength within 8 <= 1.13 x theirs) ->
// retreat (hit by two or more: hold); ahead: below 31% retreat, adjacent hold, else approach.
int ally_plan(const State& s, int i) {
    const U& u = s.u[i];
    int nearest = 99, foes5 = 0;
    float own8 = 0, foe8 = 0;
    for (int j = 0; j < s.n; ++j) {
        const U& o = s.u[j];
        if (!o.alive) continue;
        const int dd = j == i ? 0 : s.d[i][j];
        if (dd > 8) continue;
        const float st = o.hp * dpt(o);
        if (o.team == u.team) own8 += st;
        else {
            foe8 += st;
            if (dd < nearest) nearest = dd;
            if (dd <= 5) ++foes5;
        }
    }
    const float ra = foe8 > 0 ? own8 / foe8 : 4.0f;
    if (ra <= 1.132f) return foes5 >= 2 && u.hit ? kHold : kRetreat;
    if (u.hp <= 0.309f * u.max_hp) return kRetreat;
    return nearest <= 1 ? kHold : kEngage;
}

int plan_of(const State& s, int i, int plan) {
    if (i == 0) return plan >= 0 ? plan : opp_plan(s, 0, 1); // plan -1: the top teams' policy (kSimSearch 2 rollouts)
    const U& u = s.u[i];
    if (cfg::kSimOppModel && u.team == 1) return opp_plan(s, i, cfg::kSimOppModel);
    if (cfg::kSimAllyModel && u.team == 0) return ally_plan(s, i);
    if (u.hp < cfg::kSimWoundedHp * u.max_hp) return kRetreat;
    if (u.team == 0) return kHold;
    return s.press ? kEngage : kHold;
}

// False if the fuel ran short (the verdict is then dropped: a suspended turn costs more than a rough call).
bool play(State& s, int plan, int r0 = 0, int r1 = cfg::kSimRounds) {
    const int no = s.ns[0], nt = s.ns[1];
    const int m = std::max(no, nt);
    for (int r = r0; r < r1; ++r) {
        if (bc::fuel_remaining() < static_cast<std::uint64_t>(cfg::kSimFuelFloor)) return false;
        const bool us_first = (r & 1) == 0;
        for (int k = 0; k < m; ++k) {
            // 8s: one round of a crowded fight (12 units) can cost more than the floor: check before every pair, else
            // the turn ran out of fuel (154 of 1600 games on generated maps, mostly small ones).
            if (k > 0 && bc::fuel_remaining() < static_cast<std::uint64_t>(cfg::kSimFuelFloor)) return false;
            const int a = us_first ? (k < no ? s.side[0][k] : -1) : (k < nt ? s.side[1][k] : -1);
            const int b = us_first ? (k < nt ? s.side[1][k] : -1) : (k < no ? s.side[0][k] : -1);
            if (a >= 0) act(s, a, plan_of(s, a, plan));
            if (b >= 0) act(s, b, plan_of(s, b, plan));
        }
        for (int i = 0; i < s.n; ++i) { s.u[i].hit = s.u[i].hit_now; s.u[i].hit_now = false; }
    }
    return true;
}

// Damage per turn over a long exchange: basic attacks (a reset adds one every 8 turns) plus spells every 8.
float dpt(const U& u) {
    float dp = u.str * (u.k_reset >= 0 ? 1.125f : 1.0f);
    for (int k = 0; k < 2; ++k)
        if (u.reach[k] >= 0) dp += (*u.kit)[static_cast<std::size_t>(k)].mod * u.foc * 0.125f;
    return dp;
}

// The fight left at the horizon, settled by the square law: bodies within 4 of an opponent fight on, each
// side's strength is its health times its damage per turn, the stronger side kills every engaged opponent and
// loses the share 1 - sqrt(1 - weaker / stronger) of its own bodies.
float tail(const State& s) {
    float hp[2] = { 0, 0 }, dps[2] = { 0, 0 }, val[2] = { 0, 0 };
    for (int i = 0; i < s.n; ++i) {
        const U& u = s.u[i];
        if (!u.alive) continue;
        const int foe = 1 - u.team;
        bool engaged = false;
        for (int q = 0; q < s.ns[foe] && !engaged; ++q) {
            const int j = s.side[foe][q];
            engaged = s.u[j].alive && s.d[i][j] <= 4;
        }
        if (!engaged) continue;
        hp[u.team] += u.hp;
        dps[u.team] += dpt(u);
        val[u.team] += u.value;
    }
    if (hp[0] <= 0 || hp[1] <= 0) return 0;
    const float a = hp[0] * dps[0], b = hp[1] * dps[1];
    if (a >= b) return val[1] - cfg::kSimLossWeight * (1.0f - std::sqrt(1.0f - b / a)) * val[0];
    return (1.0f - std::sqrt(1.0f - a / b)) * val[1] - cfg::kSimLossWeight * val[0];
}

// Kills (bodies, carried gems) minus our losses, plus the health traded and the projected rest of the fight.
// kSimCalib: per plan, how much of the predicted damage and deaths happened (calibration against v33's own games vs
// larp23, 58k decisions over 3 rounds, normalised to hold): engage dealt 0.65 and took 0.5 of what hold's
// prediction would say, retreat 1.18 and 0.42 (the forward model overstates every exchange 2-4x, and most of all our
// losses while backing off).
constexpr float kCalFoe[3] = { 0.65f, 1.0f, 1.18f };
constexpr float kCalOwn[3] = { 0.5f, 1.0f, 0.42f };

float score(const State& s0, const State& s, int plan = kHold) {
    const float cf = cfg::kSimCalib ? kCalFoe[plan] : 1.0f, co = cfg::kSimCalib ? kCalOwn[plan] : 1.0f;
    float v = cfg::kSimTailWeight * tail(s);
    for (int i = 0; i < s.n; ++i) {
        const U& a = s.u[i];
        const U& o = s0.u[i];
        if (!a.alive) v += a.team == 1 ? cf * o.value : -co * cfg::kSimLossWeight * o.value;
        else v += (a.team == 1 ? cf : -co) * cfg::kSimHpWeight * (o.hp - a.hp) / o.max_hp;
    }
    return v;
}

void set_kit(U& u, bc::champion_type type) {
    u.type = type;
    u.kit = kit_of(type);
    if (!u.kit) return;
    for (int k = 0; k < 2; ++k) {
        const KitSpell& c = (*u.kit)[static_cast<std::size_t>(k)];
        if (!c.valid) continue;
        const auto kind = c.kind;
        if (is_damage(kind) && (c.mod > 0 || c.stun))
            u.reach[k] = static_cast<std::int8_t>(c.range + (kind == bc::ability_kind::aoe_damage ? c.radius : 0.0f));
        else if (kind == bc::ability_kind::heal) u.k_heal = static_cast<std::int8_t>(k);
        else if (kind == bc::ability_kind::shield) u.k_shield = static_cast<std::int8_t>(k);
        else if (kind == bc::ability_kind::dash) u.k_dash = static_cast<std::int8_t>(k);
        else if (kind == bc::ability_kind::attack_reset) u.k_reset = static_cast<std::int8_t>(k);
    }
}

U unit_from(const Seen& e, int team) {
    U u;
    u.pos = e.pos;
    u.hp = e.hp;
    u.max_hp = e.max_hp;
    u.str = e.str;
    u.foc = e.foc;
    u.range = static_cast<std::int8_t>(e.range);
    u.melee = e.range <= 1;
    set_kit(u, e.type);
    u.team = static_cast<std::int8_t>(team);
    const int age = world.round - e.seen;
    for (int k = 0; k < 2; ++k) u.cd[k] = static_cast<std::int8_t>(std::clamp(e.cd[k] - age, 0, 99));
    u.value = 1.0f + static_cast<float>(e.gems) / cfg::kSimGemValue;
    return u;
}

void add(State& s, const U& u) {
    const int i = s.n++;
    s.u[i] = u;
    s.side[u.team][s.ns[u.team]++] = static_cast<std::int8_t>(i);
}

bool build(State& s) {
    s.n = 0;
    s.ns[0] = s.ns[1] = 0;
    {
        U m;
        m.pos = me.pos;
        m.hp = me.hp;
        m.max_hp = me.max_hp;
        m.str = me.str;
        m.foc = me.foc;
        m.range = static_cast<std::int8_t>(me.range);
        m.melee = me.range <= 1;
        set_kit(m, me.type);
        m.acts = !(me.recalling || me.submitting || me.teleporting);
        m.value = 1.0f + static_cast<float>(me.gems) / cfg::kSimGemValue;
        for (const auto& a : me.abilities) {
            if (a.slot < 0 || a.ready) continue;
            std::int32_t cd = 8;
            if (bc::detail::sdk_champion_cooldown(me.handle, static_cast<std::uint32_t>(a.slot), &cd) != 0) cd = 8;
            m.cd[a.slot] = static_cast<std::int8_t>(std::clamp<std::int32_t>(cd, 1, 99));
        }
        add(s, m);
    }
    for (const auto& e : world.ghosts) {
        if (s.n >= kMax) break;
        if (burst_dist(e, me.pos) > cfg::kSimRadius) continue;
        U u = unit_from(e, 1);
        u.acts = !(e.submitting || e.teleporting);
        if (e.seen == world.round)
            for (std::size_t i = 0; i < world.enemies.size(); ++i)
                if (world.enemies[i].handle == e.handle) { u.enemy = static_cast<int>(i); break; }
        add(s, u);
    }
    if (s.ns[1] == 0) return false;
    for (const auto& a : world.allies) {
        if (s.n >= kMax) break;
        bool near = cheb(a.pos, me.pos) <= 8;
        for (int q = 0; q < s.ns[1] && !near; ++q)
            if (cheb(s.u[s.side[1][q]].pos, a.pos) <= 8) near = true;
        if (!near) continue;
        U u = unit_from(a, 0);
        std::uint32_t gems = 0;
        if (bc::detail::sdk_champion_gems(a.handle, &gems) == 0) u.value = 1.0f + static_cast<float>(gems) / cfg::kSimGemValue;
        u.acts = !(a.recalling || a.submitting || a.teleporting);
        add(s, u);
    }
    // Cassi and Issac die together: link the pair, or count the partner out of the fight in the value.
    for (int i = 0; i < s.n; ++i) {
        const auto t = s.u[i].type;
        if (t != bc::champion_type::cassi && t != bc::champion_type::issac) continue;
        const auto other = t == bc::champion_type::cassi ? bc::champion_type::issac : bc::champion_type::cassi;
        for (int j = 0; j < s.n; ++j)
            if (s.u[j].team == s.u[i].team && s.u[j].type == other) s.u[i].partner = static_cast<std::int8_t>(j);
        if (s.u[i].partner < 0) s.u[i].value += 1.0f;
    }
    for (int i = 0; i < s.n; ++i)
        for (int j = i; j < s.n; ++j) {
            const int dd = std::min(dist(s.u[i].pos, s.u[j].pos), 99);
            s.d[i][j] = s.d[j][i] = static_cast<std::uint8_t>(dd);
        }
    if (cfg::kSimEngageR > 0)
        for (int i = 1; i < s.n; ++i) {
            const int foe = 1 - s.u[i].team;
            int nr = 99;
            for (int q = 0; q < s.ns[foe]; ++q) nr = std::min<int>(nr, s.d[i][s.side[foe][q]]);
            if (nr > cfg::kSimEngageR) s.u[i].acts = false;
        }
    float hp[2] = { 0, 0 }, dp[2] = { 0, 0 };
    for (int i = 0; i < s.n; ++i) {
        hp[s.u[i].team] += s.u[i].hp;
        dp[s.u[i].team] += dpt(s.u[i]);
    }
    s.press = hp[1] * dp[1] >= cfg::kSimPressRatio * hp[0] * dp[0];
    // kSimFog: one phantom for the enemies I cannot see (tools/sim_terrain.py add_phantom), after the press test as there.
    if (cfg::kSimFog && s.n < kMax && world.n_enemy > 0) {
        const float expect = static_cast<float>(std::max(0, world.n_enemy - s.ns[1])) * fog_rate(world.occ8) * cfg::kFogMul;
        int proto = -1;
        for (int q = 0; q < s.ns[1]; ++q)
            if (proto < 0 || dpt(s.u[s.side[1][q]]) > dpt(s.u[proto])) proto = s.side[1][q];
        if (expect >= 0.1f && proto >= 0) {
            const float e = std::min(expect, cfg::kFogCap), e1 = std::min(e, 1.0f);
            U p = s.u[proto];
            p.hp = p.max_hp = s.u[proto].max_hp * e1;
            p.str *= e;
            p.foc *= e;
            p.cd[0] = p.cd[1] = 0;
            p.value = e1;
            p.acts = true;
            p.alive = true;
            p.stunned = false;
            p.shield = 0;
            p.partner = -1;
            p.enemy = -1;
            p.hit = p.hit_now = false;
            const int k = s.n;
            add(s, p);
            for (int i = 0; i < k; ++i) s.d[i][k] = s.d[k][i] = static_cast<std::uint8_t>(s.u[i].team == 0 ? cfg::kFogDist : 2);
            s.d[k][k] = 0;
        }
    }
    return true;
}

struct Verdict {
    bool valid = false;
    int plan = kHold;
    float score[3] = { 0, 0, 0 };
    int focus = -1; // index in world.enemies of my engage target (-1: none visible)
};

Verdict decide() {
    Verdict v;
    if (bc::fuel_remaining() < static_cast<std::uint64_t>(cfg::kSimMinFuel)) return v;
    if (sim_skip_map()) return v;
    State s0;
    if (!build(s0)) return v;
    if (cfg::kSimSearch == 2) {
        // One round of my plan, then I follow the top teams' policy (opp_model tree) for the rest: a reactive
        // continuation instead of a fixed commitment, at the cost of the three fixed plans.
        for (int p = 0; p < 3; ++p) {
            State a = s0;
            if (!play(a, p, 0, 1) || !play(a, -1, 1, cfg::kSimRounds)) return v;
            v.score[p] = score(s0, a, p);
        }
    } else if (cfg::kSimSearch) {
        // A first-round plan is worth its best continuation (receding horizon: only the first round is played).
        static constexpr int kConts[3][2] = { { kEngage, kRetreat }, { kHold, kEngage }, { kRetreat, kHold } };
        for (int p = 0; p < 3; ++p) {
            State a = s0;
            if (!play(a, p, 0, 1)) return v;
            float best = -1e9f;
            for (int c = 0; c < 2; ++c) {
                const int q = kConts[p][c];
                if (q < 0) continue;
                State b = a;
                if (!play(b, q, 1, cfg::kSimRounds)) return v;
                best = std::max(best, score(s0, b, p));
            }
            v.score[p] = best;
        }
    } else {
        for (int p = 0; p < 3; ++p) {
            State s = s0;
            if (!play(s, p)) return v;
            v.score[p] = score(s0, s, p);
        }
    }
    const float e = v.score[kEngage], h = v.score[kHold], r = v.score[kRetreat];
    if (e >= h + cfg::kSimEngageMargin && e >= r) v.plan = kEngage;
    else if (r >= h + cfg::kSimRetreatMargin && r > e) v.plan = kRetreat;
    // Decisive only: the chosen plan beats both others by kSimDecisive (else the threshold rules decide; nothing
    // within the horizon, or an outcome my plan does not change, says nothing about the choice).
    const float top = v.score[v.plan];
    v.valid = true;
    for (int p = 0; p < 3; ++p)
        if (p != v.plan && top - v.score[p] < cfg::kSimDecisive) v.valid = false;
    // My engage target: the same choice the simulation made for me on its first turn.
    int best = -1;
    float bs = 0;
    int rch = s0.u[0].range;
    for (int k = 0; k < 2; ++k)
        if (s0.u[0].reach[k] > rch && s0.u[0].cd[k] <= 0) rch = s0.u[0].reach[k];
    for (int q = 0; q < s0.ns[1]; ++q) {
        const int j = s0.side[1][q];
        const int gap = s0.d[0][j] - rch;
        if (gap > 3) continue;
        const float sc = s0.u[j].value / (std::max(50.0f, s0.u[j].hp) * (1.0f + 0.35f * static_cast<float>(gap > 0 ? gap : 0)));
        if (sc > bs) { bs = sc; best = j; }
    }
    if (best >= 0) v.focus = s0.u[best].enemy;
    return v;
}

} // namespace sim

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
    const bool near_fight = tfl && team_share_on() && team.fight_live() && cheb(team.fight_at(), me.pos) <= cfg::kTeamJoinDist;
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
            if (tfl) { if (team_share_on()) team.post_fight(static_cast<int>(e.type), e.pos); g_focus_type = static_cast<int>(e.type); }
            g_allow_risky_move = true;
            fight_enemies(order_from(static_cast<int>(i)), true);
            g_allow_risky_move = false;
            LOG("  fight: secure kill\n");
            FIGHT_BRANCH(0);
            return true;
        }
    }
    // kFightSim: the simulated plan replaces the threshold rules (kSimMode bit 1: engage, bit 2: retreat and
    // back off; a dropped verdict leaves the rules in charge).
    // kFightPolicy 1: the top teams' movement tree decides in contact.
    if (cfg::kFightPolicy == 1 && b.nearest <= 5) {
        float own = me.hp * (me.str * 1.12f + 0.3f * me.foc), foe = 0;
        for (const auto& a : world.allies)
            if (cheb(a.pos, me.pos) <= 5) own += a.hp * a.threat;
        for (const auto& e : world.enemies)
            if (cheb(e.pos, me.pos) <= 5) foe += e.hp * e.threat;
        const float ratio = foe > 0 ? own / foe : 4.0f;
        const float hf = me.hp_frac();
        int plan;  // 0 engage, 1 hold, 2 retreat
        if (ratio <= 1.14f) plan = b.nearest <= 1 ? 1 : hf <= 0.45f ? 2 : me.role.melee ? 2 : 1;
        else plan = hf <= 0.275f ? 2 : (hf <= 0.4f || b.nearest <= 1) ? 1 : me.role.melee ? 0 : 1;
        if (plan == 2) {
            FIGHT_BRANCH(1);
            mark_disengage();
            retreat();
            opportunistic_actions();
            return true;
        }
        const float budget = me.role.melee ? cfg::kEngageGap : cfg::kEngageGapCaster;
        const int t = tfl ? focus_pick(plan == 0 ? budget : 0.0f) : pick_target(plan == 0 ? budget : 0.0f);
        if (t >= 0) {
            if (tfl) {
                const auto& e = world.enemies[static_cast<std::size_t>(t)];
                if (team_share_on()) team.post_fight(static_cast<int>(e.type), e.pos);
                g_focus_type = static_cast<int>(e.type);
            }
            FIGHT_BRANCH(plan == 0 ? 2 : 6);
            fight_enemies(order_from(t), plan == 0);
            return true;
        }
        // hold with nothing in reach: stand
        FIGHT_BRANCH(7);
        opportunistic_actions();
        return true;
    }
    const sim::Verdict v = (cfg::kFightSim || (cfg::kAgnSim && cfg::kMapAgnostic)) ? sim::decide() : sim::Verdict{};
    const bool sim_engage = v.valid && (cfg::kSimMode & 1);
    const bool sim_retreat = v.valid && (cfg::kSimMode & 2);
    LOG("  fight: sim engage %d hold %d retreat %d\n", (int)(v.score[0] * 100), (int)(v.score[1] * 100), (int)(v.score[2] * 100));
    // 2. The next enemy turn could kill me (or nearly): get out.
    if (sim_retreat ? v.plan == sim::kRetreat : danger >= me.hp * safety) {
        LOG("  fight: retreat danger %d hp %d\n", (int)danger, (int)me.hp);
        FIGHT_BRANCH(danger >= me.hp * safety ? 1 : 3);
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
    const bool engage = sim_engage ? v.plan == sim::kEngage : b.adv_engage >= need_adv && me.hp_frac() >= (live ? 0.2f : cfg::kEngageMinHp);
    if (engage) {
        const float budget = me.role.melee ? cfg::kEngageGap : cfg::kEngageGapCaster;
        int t = sim_engage ? v.focus : -1;
        if (t < 0) t = tfl ? focus_pick(budget) : pick_target(budget);
        if (t >= 0) {
            LOG("  fight: engage adv %d/100%s\n", (int)(b.adv * 100), commit ? " (team commit)" : "");
            if (tfl) {
                const auto& e = world.enemies[static_cast<std::size_t>(t)];
                if (team_share_on()) team.post_fight(static_cast<int>(e.type), e.pos);
                g_focus_type = static_cast<int>(e.type);
            }
            FIGHT_BRANCH(commit ? 10 : 2);
            fight_enemies(order_from(t), true);
            return true;
        }
    }
    if (!sim_retreat) {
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
            const float key = cfg::kTargetRule ? -rule_score(e) : cfg::kTargetScore ? -target_score(e) : e.hp;
            if (d <= strike && key < best_hp) { best_hp = key; reachable = static_cast<int>(i); }
        }
        if (reachable >= 0 && me.hp_frac() >= 0.35f && !(cfg::kCasterNoPoke && !me.role.melee)) {
            LOG("  fight: answer poke\n");
            FIGHT_BRANCH(6);
            fight_enemies(order_from(reachable), true);
            return true;
        }
        // kPokeStand: even or ahead and healthy, answer the poke (the top teams hold 45% of contact rounds, we 31%;
        // leaving poke range was 22% of our even-fight turns, nearly all steps away).
        if (cfg::kPokeStand && b.adv >= cfg::kPokeStandAdv && me.hp_frac() >= 0.5f) {
            int t = -1, bd = 99;
            for (std::size_t i = 0; i < world.enemies.size(); ++i) {
                const int d = cheb(world.enemies[i].pos, me.pos);
                if (d < bd) { bd = d; t = static_cast<int>(i); }
            }
            if (t >= 0) {
                LOG("  fight: stand under poke\n");
                FIGHT_BRANCH(6);
                fight_enemies(order_from(t), true);
                return true;
            }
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

// kArena 1 (tools/arena.py): engage the best target in sight and never retreat.
bool arena_brawl() {
    if (world.enemies.empty()) return false;
    const bool tfl = team_fight_on();
    g_focus_type = -1;
    const int t = tfl ? focus_pick(8.0f) : pick_target(8.0f);
    if (t < 0) return false;
    if (tfl) {
        const auto& e = world.enemies[static_cast<std::size_t>(t)];
        if (team_share_on()) team.post_fight(static_cast<int>(e.type), e.pos);
        g_focus_type = static_cast<int>(e.type);
    }
    fight_enemies(order_from(t), true);
    return true;
}
