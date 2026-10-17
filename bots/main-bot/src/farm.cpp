// Camp farming: target scoring (choose_target), the clear itself (fight_camp), camp-group state and the team's
// shared-memory claims.
#include <variant>
#include "actions.hpp"
#include "bot.hpp"
#include "plan.hpp"

namespace {

std::vector<const cambc::camp*> live_camps_of(const mapcache::Group& g) {
    std::vector<const cambc::camp*> out;
    for (const auto& c : S().camps)
        if (on_tiles(g, c.spawn_position()) && c.health() > 0) out.push_back(&c);
    return out;
}

// Monsters still to kill: live HP where visible, base stats for unseen tiles.
std::vector<champ::Monster>& monsters_of(const mapcache::Group& g) {
    static std::vector<champ::Monster> ms;  // reused scratch: allocation is costly under fuel metering
    ms.clear();
    for (const auto& c : g.handle) {
        const vec2 t = c.spawn_position();
        if (S().vis_at(t)) {
            if (!S().camp_at(t)) continue;  // dead
            for (const auto& [tile, hp] : S().camp_hp)
                if (tile == t) ms.push_back({hp, champ::camp_strength(c.kind())});
        } else {
            ms.push_back({mapcache::base_health(c.kind()), champ::camp_strength(c.kind())});
        }
    }
    return ms;
}

constexpr int kEmptyByte = 6;  // shared empty group, bytes 6-7

// Kiting (cfg::P.kite). Monsters stand on their spawn tiles and reach 3 (SUMMARY §4).
constexpr int kCampRange = 3;
std::vector<std::uint8_t> walls_lin;  // local copy (bitboard::is_set is a ~70-fuel host call); built on first use

bool wall_at(vec2 p) {
    if (walls_lin.empty()) {
        walls_lin.resize(cambc::bitboard::linear_buffer_size());
        mapcache::get().walls.export_linear_buffer(walls_lin);
    }
    return Seen::bit(walls_lin, std::size_t(p.y) * mapcache::get().width + p.x);
}

// A tile from which we hit monster m (within range) and no other listed monster reaches us.
bool kite_spot(vec2 p, vec2 m, const std::vector<vec2>& mons, int range) {
    if (!cambc::map::is_in_bounds(p) || wall_at(p) || dist(p, m) > range) return false;
    for (auto o : mons) {
        if (o == p) return false;
        if (!(o == m) && dist(p, o) <= kCampRange) return false;
    }
    return true;
}

struct KiteInfo { bool done = false, ok = false; };
std::vector<KiteInfo> kite_cache;

// Every damaging monster of the group can be isolated (static geometry; computed once per group).
bool kiteable(const mapcache::Group& g, int range) {
    if (kite_cache.size() < mapcache::get().groups.size()) kite_cache.resize(mapcache::get().groups.size());
    auto& k = kite_cache[g.id];
    if (k.done) return k.ok;
    k.done = true;
    std::vector<vec2> mons;
    for (const auto& c : g.handle) if (champ::camp_strength(c.kind()) > 0) mons.push_back(c.spawn_position());
    if (mons.size() < 2 || g.has_monolith) return k.ok = false;
    k.ok = std::all_of(mons.begin(), mons.end(), [&](vec2 m) {
        for (int dy = -range; dy <= range; ++dy)
            for (int dx = -range; dx <= range; ++dx)
                if (kite_spot(m + vec2{dx, dy}, m, mons, range)) return true;
        return false;
    });
    return k.ok;
}

// One monster at a time: each hits us every turn we spend on it (we step into its range, so no free first hit),
// plus a turn to reposition between damaging monsters.
champ::SimResult kite_estimate(std::vector<champ::Monster>& ms, float dpt, float mitigation) {
    champ::order(ms);
    champ::SimResult r;
    float dmg = 0;
    for (const auto& m : ms) {
        const int t = int(m.hp / std::max(1.0f, dpt)) + 1;
        r.turns += t + (m.str > 0 ? 1 : 0);
        dmg += m.str * float(t);
    }
    r.damage = dmg * mitigation;
    r.finished = r.turns < 400;
    return r;
}

} // namespace

// Shared-memory byte per champion: bits 0-6 = group id + 1 (0 = none), bit 7 = help wanted / co-op.
void Bot::claim(int group) {
    if (my_slot < 0) return;
    cambc::shared_memory[my_slot] = std::uint8_t(group < 0 ? 0 : ((group + 1) | (coop ? 0x80 : 0)));
}

int Bot::claim_of_other(int group) const {
    int result = 0;
    for (int i = 0; i < int(cambc::constants::shared_memory_bytes) && i < 6; ++i) {
        if (i == my_slot) continue;
        const auto b = S().shm[i];
        if ((b & 0x7f) == group + 1) result = std::max(result, (b & 0x80) ? 2 : 1);
    }
    return result;
}

int Bot::claimers(int group) const {
    int n = 0;
    for (int i = 0; i < int(cambc::constants::shared_memory_bytes) && i < 6; ++i)
        n += i != my_slot && (S().shm[i] & 0x7f) == group + 1;
    return n;
}

// Camp-group state, readable with one original spawn tile in view (~4k fuel: a recent answer is reused
// unless `fresh`). 0 alive, 1 capture reward waiting, 2 respawning (empty_until updated), -1 not in view.
int Bot::group_state(int g, bool fresh) {
    const int now = int(cambc::round_number());
    if (!fresh && state_checked[g] >= now - 3) return state_seen[g];
    const auto& grp = mapcache::get().groups[g];
    if (std::none_of(grp.tiles.begin(), grp.tiles.end(), [](vec2 t) { return S().vis_at(t); })) return -1;
    try {
        const auto st = grp.handle.state();
        int r = 0;
        if (std::holds_alternative<cambc::map::camp_group_reward_available>(st)) r = 1;
        else if (const auto* t = std::get_if<cambc::map::camp_group_respawning>(&st)) { r = 2; mark_empty(g, now + t->timer); }
        state_checked[g] = now;
        state_seen[g] = std::int8_t(r);
        return r;
    } catch (const cambc::error& e) {
        if (e.code() != cambc::error_code::api_not_in_vision) throw;
        return -1;
    }
}

// Shared empty group, bytes 6-7: (group + 1) << 9 | (until / 8). Newest write wins; teammates copy it each turn.
void Bot::mark_empty(int g, int until) {
    empty_until[g] = until;
    if (!cfg::P.share_empty || g >= 127) return;
    const auto v = std::uint16_t(((g + 1) << 9) | std::min(until / 8, 511));
    if (v == std::uint16_t((S().shm[kEmptyByte] << 8) | S().shm[kEmptyByte + 1])) return;
    cambc::shared_memory[kEmptyByte] = std::uint8_t(v >> 8);
    cambc::shared_memory[kEmptyByte + 1] = std::uint8_t(v & 0xff);
    S().shm[kEmptyByte] = std::uint8_t(v >> 8);
    S().shm[kEmptyByte + 1] = std::uint8_t(v & 0xff);
}

void Bot::read_shared_empty() {
    const int v = (S().shm[kEmptyByte] << 8) | S().shm[kEmptyByte + 1];
    const int g = (v >> 9) - 1;
    if (g < 0 || g >= int(empty_until.size())) return;
    const int until = (v & 511) * 8;  // rounded down: the group may come back up to 7 rounds earlier
    if (until <= empty_until[g]) return;
    empty_until[g] = until;
    // Our target is being farmed out from under us: re-plan (unless mid-clear, which the state check handles).
    if (g == target && engage_round < 0) {
        tel::emit("drop", "group", g, "why", "shared", "d", mapcache::get().group_distance(g, cambc::self().position()));
        target = -1;
        claim(-1);
    }
}

float Bot::mitigation() const {
    // Jungle emblem cuts camp damage by 30%: active once its family's fifth shard is bought.
    static const int jungle_done = [] {
        const auto& build = cfg::build();
        for (int f = 0; f < int(build.size()); ++f) {
            const auto it = build[f];
            if (it == cambc::item_type::jungle_shard_of_strength || it == cambc::item_type::jungle_shard_of_health
                || it == cambc::item_type::jungle_shard_of_focus)
                return (f + 1) * cfg::shards_per_family;
        }
        return 1 << 20;
    }();
    return shards_bought >= jungle_done ? 0.7f : 1.0f;
}

// Approach, fight and capture the current target. Returns false when the target is finished/invalid.
bool Bot::fight_camp() {
    auto& me = cambc::self();
    auto& map = mapcache::get();
    const auto& g = map.groups[target];
    const int now = int(cambc::round_number());
    auto live = live_camps_of(g);
    on_target_round = now;

    if (live.empty()) {
        bool all_visible = true;
        for (auto t : g.tiles) all_visible &= S().vis_at(t);
        const bool on = on_tiles(g, me.position());
        // capture_one: the reward is split among the bodies on the tiles and the capture takes 5 rounds, so one
        // body captures (the lowest champion type among those on the tiles) and the rest walk on to the next group.
        auto leave_capture = [&]() {
            if (!cfg::P.capture_one) return false;
            const int mine = int(me.champion_name());
            bool other = false;
            for (const auto& a : S().allies) {
                if (!a.is_visible() || !a.is_alive() || a.position() == me.position() || !on_tiles(g, a.position())) continue;
                other |= !on || int(a.champion_name()) < mine;
            }
            if (!other) return false;
            tel::emit("cleared", "group", target, "turns", engage_round >= 0 ? now - engage_round : 0,
                "hp_lost", engage_round >= 0 ? engage_hp - me.health() : 0.0f, "pred", engage_pred, "left", 1);
            avoid_until[target] = now + 10;
            target = -1;
            engage_round = -1;
            return true;
        };
        int st = -1;
        if (cfg::P.state_peek) {
            // One spawn tile in view answers it: drop a respawning group now instead of walking onto it.
            st = group_state(target, on);
            if (st == 1 && leave_capture()) return false;
            if (st == 1 && on) { capture_recall(); return true; }  // hold for capture
            if (st == 0 && all_visible && on) mark_empty(target, now + g.respawn);  // as before: nothing left here
            else if (st != 2) return mapcache::step_along(map.group_field(target)) || true;
        } else {
            if (!all_visible || !on) return mapcache::step_along(map.group_field(target)) || true;
            st = group_state(target, true);
            if (st == 1 && leave_capture()) return false;
            if (st == 1) { capture_recall(); return true; }  // hold for capture
            if (st != 2) mark_empty(target, now + g.respawn);
        }
        if (cfg::P.respawn_wait && engage_round < 0 && st == 2 && empty_until[target] - now <= cfg::P.respawn_wait) {
            // Back soon: wait next to it, off its spawn tiles (an occupied tile delays the respawn).
            tel::phase = "wait_respawn";
            if (!on && map.group_field(target).get(me.position()) > 2) return mapcache::step_along(map.group_field(target)) || true;
            if (on) {
                const auto& f = map.group_field(target);
                auto& self = cambc::self();
                if (self.can_move())
                    for (auto d : {cambc::vec2::north, cambc::vec2::east, cambc::vec2::south, cambc::vec2::west, cambc::vec2::north_east,
                                   cambc::vec2::south_east, cambc::vec2::south_west, cambc::vec2::north_west}) {
                        const vec2 t = self.position() + d;
                        if (!cambc::map::is_in_bounds(t) || map.walls.is_set(t) || on_tiles(g, t) || f.get(t) > 2) continue;
                        try { if (self.move(d)) break; } catch (const cambc::error&) {}
                    }
            }
            return true;
        }
        if (engage_round >= 0)
            tel::emit("cleared", "group", target, "turns", now - engage_round,
                "hp_lost", engage_hp - me.health(), "pred", engage_pred);
        else
            tel::emit("drop", "group", target, "why", "empty", "d", map.group_distance(target, me.position()));
        target = -1;
        engage_round = -1;
        return false;
    }

    // Kill order: most strength per HP first.
    std::sort(live.begin(), live.end(), [](const cambc::camp* a, const cambc::camp* b) {
        return champ::camp_strength(a->kind()) * b->health() > champ::camp_strength(b->kind()) * a->health();
    });

    // Retreat once engaged and hurt: stepping out of range resets aggro and camps never regenerate.
    if (engage_round >= 0 && me.health() < me.max_health() * cfg::P.retreat_frac) {
        avoid_until[target] = now + 40;
        tel::phase = "retreat";
        tel::emit("retreat", "group", target, "hp", me.health(), "turns", now - engage_round);
        target = -1;
        engage_round = -1;
        mapcache::step_along(map.spawn_field());
        if (cfg::P.dash_escape) dash_along(map.spawn_field(), 2, "escape");
        return true;
    }

    // Kiting: with 2+ damaging monsters alive, fight from a tile where only one of them reaches us.
    if (cfg::P.kite && champ::kit().ranged && kiteable(g, me.attack_range())) {
        std::vector<vec2> mons;
        for (auto* c : live) if (champ::camp_strength(c->kind()) > 0) mons.push_back(c->spawn_position());
        if (mons.size() >= 2) {
            const int range = me.attack_range();
            const vec2 here = me.position();
            const cambc::camp* pick = nullptr;
            vec2 spot = here;
            int best_d = 1 << 20;
            for (auto* c : live) {
                if (champ::camp_strength(c->kind()) <= 0) continue;
                const vec2 m = c->spawn_position();
                for (int dy = -range; dy <= range; ++dy)
                    for (int dx = -range; dx <= range; ++dx) {
                        const vec2 p = m + vec2{dx, dy};
                        const int d = dist(here, p);
                        if (d >= best_d || !kite_spot(p, m, mons, range)) continue;
                        if (!(p == here) && cambc::vision::has_champion(p)) continue;
                        best_d = d; spot = p; pick = c;
                    }
            }
            if (pick) {
                if (!(spot == here)) {
                    tel::phase = "kite";
                    if (me.can_move()) { try { me.move_towards(spot); } catch (const cambc::error&) {} }
                    return true;
                }
                if (engage_round < 0 && coop && !helper_near()) return true;  // as below: wait for the team
                if (engage_round < 0) { engage_round = now; engage_hp = me.health(); }
                strike(*pick, false, champ::camp_strength(pick->kind()));
                last_strike = now;
                return true;
            }
        }
    }

    // Prefer the first monster in kill order that is already in range.
    auto in_range = [&](const cambc::camp* c) {
        return c->is_visible() && dist(me.position(), c->position()) <= me.attack_range();
    };
    const cambc::camp* tgt = nullptr;
    for (auto* c : live) if (in_range(c)) { tgt = c; break; }
    // aoe_aim: Varg's attacks splash full Strength on orthogonal neighbours and radius-1 spells hit them too, so hit the
    // monster with the most live neighbours (a column of 3 wolves: the middle one takes all three down together).
    auto aim = [&](const cambc::camp* t) {
        if (!cfg::P.aoe_aim || !t || !(champ::kit().splash || champ::kit().has(cambc::ability_kind::aoe_damage))) return t;
        int best_n = 0;
        for (auto* c : live) {
            if (!in_range(c)) continue;
            int n = 0;
            for (auto* o : live) n += std::abs(o->position().x - c->position().x) + std::abs(o->position().y - c->position().y) == 1;
            if (n > best_n) { best_n = n; t = c; }
        }
        return t;
    };
    tgt = aim(tgt);

    bool moved = false;
    if (!tgt) {
        // Far: follow the cached field to the group. Close: walk to the nearest free tile within
        // attack range of the first monster (the field ends on spawn tiles, which may be out of reach).
        // (A walk/approach hysteresis against the rows oscillation, 8g, made contest/pilgrimage/rows slower vs opp-idle.)
        if (map.group_field(target).get(me.position()) > 3) {
            moved = mapcache::step_along(map.group_field(target));
            if (cfg::P.dash_travel && map.group_field(target).get(me.position()) >= cfg::P.dash_travel_min
                && no_enemy_in_sight())
                dash_along(map.group_field(target), 2, "travel");
        }
        else moved = approach(*live[0]);
        for (auto* c : live) if (in_range(c)) { tgt = c; break; }
        tgt = aim(tgt);
        if (!tgt || champ::kit().ranged) {
            // Ranged champions cannot attack after moving; non-exclusive spells may still land.
            if (tgt && moved) cast_best(*tgt, true, champ::camp_strength(tgt->kind()));
            return true;
        }
    }
    if (engage_round < 0 && coop && !helper_near()) return true;  // wait in range for the team
    // Monolith rally: v15 smoke lost champions arriving one by one; start with most of the living team.
    if (engage_round < 0 && coop && cfg::P.big_rally && gems_scarce
        && (mapcache::get().groups[target].has_monolith || mapcache::get().groups[target].gems >= 200)) {
        const auto [near, alive] = helpers_near();
        if (near < std::min(alive, 3)) return true;
    }
    if (engage_round < 0) {
        engage_round = now;
        engage_hp = me.health();
    }
    strike(*tgt, moved, champ::camp_strength(tgt->kind()));
    last_strike = now;
    return true;
}

void Bot::choose_target(bool retarget) {
    auto& me = cambc::self();
    auto& map = mapcache::get();
    const int now = int(cambc::round_number());
    const float str = me.strength(), focus = me.focus();
    const float dpt = std::max(1.0f, champ::dpt(str, focus));

    // Score every group; reject unsafe ones with the closed-form estimate (cheap enough for all groups).
    // Pass 0: solo-safe groups, plus joining allies who asked for help. Pass 1 (nothing found): ask for help
    // on a gem objective. Pass 2 (still nothing): gold camps at gold_floor.
    const float floor_hp = me.max_health() * cfg::P.safety_frac;
    int allies = 0;  // visible allies incl. us
    for (const auto& c : S().allies) allies += c.is_visible() && c.is_alive();
    const int team_help = std::clamp(allies, 1, 3);

    const auto& pl = plan::get();
    const bool table = pl.ok && pl.groups == int(map.groups.size());

    // First choice: the draft's opening assignment (a pair shares a group as co-op).
    if (cfg::P.plan_opening && !opening_used && !retarget) {
        opening_used = true;
        const int e = table ? pl.open[std::size_t(me.champion_name()) % plan::kTypes] : 0;
        const int g = (e & 0x7f) - 1;
        if (g >= 0 && g < int(map.groups.size()) && claim_of_other(g) != 1) {
            target = g;
            coop = (e & 0x80) != 0;
            engage_pred = 0;
            progress_target = -1;
            tel::emit("goal", "group", target, "plan", 1, "coop", coop, "gems", map.groups[target].gems);
            return;
        }
    }

    std::vector<vec2> enemy_pos;  // trip_cal: visible enemies, read once (each getter is a host call)
    if (cfg::P.trip_cal)
        for (const auto& e : S().enemies) if (e.is_visible() && e.is_alive()) enemy_pos.push_back(e.position());
    const int cur = retarget ? target : -1;
    float cur_score = 0;
    for (int pass = 0; pass < (retarget ? 1 : gems_scarce ? 3 : 2); ++pass) {
        int best = -1;
        float best_score = 0, best_dmg = 0;
        int best_turns = 0;
        bool best_coop = false, complete = true;
        for (const auto& g : map.groups) {
            if (cambc::fuel_remaining() < 30'000) { complete = false; break; }  // hard floor: finish the turn safely
            if (now < avoid_until[g.id]) continue;
            // respawn_wait (Forge, larp/cambc): a respawning group is a target if it is back within respawn_wait rounds of
            // our arrival; the wait counts as trip time (walking past it to a far group cost more).
            const int resp_left = empty_until[g.id] - now;
            if (resp_left > 0 && (!cfg::P.respawn_wait || resp_left > cfg::P.respawn_wait + 80)) continue;
            // Walled-off groups (ambush 5 and 7): unreachable from both spawns, or by our path field. v12 picked
            // them first (Chebyshev distance before the field existed) and stood still 17 rounds each time.
            if (table && pl.da[g.id] == 255 && pl.de[g.id] == 255) continue;
            if (map.has_group_field(g.id) && map.group_distance(g.id, me.position()) >= 65535) continue;
            float dmul = 1.0f;
            if (cfg::P.trip_cal && table) {
                // Learned from 46k platform trips (tools/rl_trip.py, STRATEGY 8g): realised gems per round relative to
                // the score's prediction falls with depth into the enemy half and with enemies near the group.
                const float c = float(int(pl.de[g.id]) - int(pl.da[g.id]));
                if (cfg::P.trip_cal != 3) dmul *= c <= -25 ? 0.3f : c <= -12 ? 0.3f + (c + 25) * (0.25f / 13) : c <= -3 ? 0.55f + (c + 12) * (0.2f / 9)
                    : c <= 5 ? 0.75f + (c + 3) * (0.25f / 8) : 1.0f;
                int en = 0;
                for (auto e : enemy_pos) en += dist(e, g.anchor) <= 8;
                if (cfg::P.trip_cal != 2) dmul *= en == 0 ? 1.0f : en == 1 ? 0.85f : en == 2 ? 0.72f : 0.5f;
            }
            if ((!cfg::P.trip_cal || cfg::P.trip_cal == 3) && cfg::P.contest_penalty > 0 && table) {
                if (int(pl.de[g.id]) + cfg::P.contest_margin < int(pl.da[g.id])) dmul *= 1.0f - cfg::P.contest_penalty;
            }
            if (dmul <= 0) continue;
            // Re-scoring while walking: compare like with like. The current target's distance is a path distance;
            // groups without a field only have the (shorter) Chebyshev bound, which made v13 switch 36x a game.
            if (retarget && g.id != cur && !map.has_group_field(g.id)) continue;
            const int other = claim_of_other(g.id);
            if (other == 1) continue;                       // someone is soloing it
            const bool join = other == 2;
            if (pass >= 1 && join) continue;
            if (pass == 1 && g.gems == 0) continue;         // only ask for help on gem objectives
            // Big objectives (monolith, 200+ gems): a help call gathers the whole team.
            const bool big = g.has_monolith || g.gems >= 200;
            // Gem-scarce maps (contest: two monoliths, the rest gold): a gold camp always beat the solo-unsafe monolith in
            // pass 0, so the help call never went out (v14: 0 gems in 1507 rounds). Rate it as a whole-team clear instead.
            const bool rally = cfg::P.big_rally && gems_scarce && big && pass == 0 && !join;
            // Contest: 72% of v14's deaths (56 a game) came at the centre gold clusters next to the monoliths.
            if (cfg::P.avoid_mid > 0 && !big && std::max(std::abs(2 * g.anchor.x + 1 - map.width), std::abs(2 * g.anchor.y + 1 - map.height))
                <= 2 * cfg::P.avoid_mid) continue;
            // Rows (v14 scrims): every help call pulled the whole team onto one 3-wolf group (22 gems each).
            if (join && !big && cfg::P.party_max > 0 && g.id != cur && claimers(g.id) >= cfg::P.party_max) continue;
            // Best case (no clear time): skip groups that cannot beat the current best.
            // Path distance once the group's field exists; before that, from spawn, the draft's table.
            const float travel = float(!map.has_group_field(g.id) && cfg::P.plan_table && table && at_spawn()
                ? int(pl.da[g.id]) : map.group_distance(g.id, me.position()));
            // Gems only count once tributed: the walk from the group to an altar is part of the trip.
            float extra = float(cfg::P.capture_turns);
            if (resp_left > 0) {
                const int wait = std::max(0, resp_left - int(travel));
                if (wait > cfg::P.respawn_wait) continue;
                extra += float(wait);
            }
            // Pass 2 (last resort, no gem camp possible solo or with help): gold counts at least gold_floor.
            // On contest/stampede-like maps gold camps buy shards until the gem objective becomes possible,
            // and lifetime gold decides a 0-0 game.
            const float gw = pass == 2 ? std::max(cfg::P.gold_weight, cfg::P.gold_floor) : cfg::P.gold_weight;
            float value = float(g.gems) + gw * float(g.gold);
            // Rows (v19: 4/45 on the platform): the full group value x coop_bonus made joining beat any solo clear, so
            // all five bodies cleared one 3-wolf group at a time while the others sat respawned. A joiner gets its share.
            float bonus = (join ? cfg::P.coop_bonus : 1.0f) * dmul;
            if (cfg::P.coop_split && join && !big) {  // the help bonus is for the first joiner only
                const int n = claimers(g.id);
                value /= float(n + 1);
                if (n >= 2) bonus = dmul;
            }
            if (g.id != cur && bonus * value / (travel + extra) <= best_score) continue;
            bool all_seen = true, any_seen = false, any_alive = false;
            for (auto t : g.tiles) {
                const bool v = S().vis_at(t);
                all_seen &= v; any_seen |= v; any_alive |= S().camp_at(t);
            }
            champ::SimResult est;
            const int st = !any_alive && (all_seen || (cfg::P.state_peek && any_seen)) ? group_state(g.id, false) : 0;
            if (!(resp_left > 0) && (st == 2 || (st == 0 && !any_alive && all_seen))) continue;  // respawning
            if (st == 1) {
                est.finished = true;  // capture reward waiting: a free target
            } else {
                auto& ms = monsters_of(g);
                int helpers = (join || pass == 1 || rally) ? (big ? team_n : team_help) : 1;  // requester and joiner must agree
                // help_claims: allies in vision undercount help that is on its way (v19 rows: Issac at an altar saw nobody,
                // rated every join as a solo clear and idled 40 rounds). Count the bodies claimed on the group instead.
                if (cfg::P.help_claims && !big && (join || pass == 1))
                    helpers = std::clamp(join ? claimers(g.id) + 1 : team_n, 1, 3);
                if (cfg::P.kite && helpers == 1 && champ::kit().ranged && kiteable(g, me.attack_range()))
                    est = kite_estimate(ms, dpt, mitigation());
                else
                    est = champ::estimate(ms, str, focus, mitigation(), dpt, helpers, cfg::P.pack_discount);
            }
            const float dmg = est.damage * cfg::P.sim_dmg_fudge;
            if (!est.finished || me.health() - dmg < floor_hp) continue;
            // Answering a help call (bonus) unblocks a teammate.
            const float score = bonus * value / (travel + float(est.turns) + extra);
            if (g.id == cur) cur_score = score;
            if (score > best_score) {
                best_score = score; best = g.id; best_dmg = dmg; best_turns = est.turns; best_coop = join || pass == 1 || rally;
            }
        }
        if (retarget) {
            // Keep walking unless the best is clearly better than what is left of the current trip.
            if (!complete || best < 0 || best == cur || best_score <= cfg::P.retarget_gain * cur_score) return;
            tel::emit("drop", "group", cur, "why", "retarget", "d", map.group_distance(cur, me.position()));
        }
        if (best >= 0) {
            target = best;
            coop = best_coop;
            engage_pred = best_dmg;
            progress_target = -1;  // a new trip: restart stuck detection even if this group was a target before
            tel::emit("goal", "group", target, "pred_dmg", best_dmg, "turns", best_turns, "gems", map.groups[target].gems,
                "gold", map.groups[target].gold, "hp", me.health(), "coop", coop);
            return;
        }
    }
    target = -1;
    coop = false;
}

// cap_recall (Forge's capture-overlap recall, larp/cambc: +13 points there): the 5-round capture and the 5-turn recall run
// at the same time. Standing on a pending reward and wanting home anyway (hurt), start the recall one turn after arriving;
// act() cancels it the turn before it lands if the reward is still pending.
void Bot::capture_recall() {
    if (!cfg::P.cap_recall) return;
    auto& me = cambc::self();
    const int now = int(cambc::round_number());
    if (cap_group != target) { cap_group = target; cap_arrive = now; return; }
    if (me.is_recalling() || now <= cap_arrive || me.health() >= me.max_health() * cfg::P.cap_recall_hp) return;
    if (mapcache::get().spawn_field().get(me.position()) <= 8) return;
    for (const auto& e : S().enemies)
        if (e.is_visible() && e.is_alive() && dist(me.position(), e.position()) <= 6) return;
    try {
        me.recall();
        cap_recall_group = target;
        cap_recall_due = now + 5;
        recall_round = now;
        recall_hp = me.health();
        tel::emit("recall", "hp", me.health(), "bag", me.gem_count(), "capture", 1);
    } catch (const cambc::error&) {}
}
