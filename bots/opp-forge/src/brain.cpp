// Brain: the per-turn decision procedure.
//
// Priority order each turn (first match acts):
//   dead -> shop | channelling -> wait | on spawn -> shop (+ stay to heal)
//   winning tribute -> go tribute
//   enemy champions near -> fight.cpp decides (secure kill / retreat / engage /
//                           answer pokes / hold)
//   low HP -> keep farming a nearby harmless camp, else step out of reach and recall
//   capture a cleared group -> stand on it
//   bag full or altar close -> tribute
//   enough gold -> recall to shop
//   farm the best-scoring camp group (rally with allies first if it needs several)
// Leftover attacks and casts are spent on anything worthwhile in range.
//
// Target scoring (score_group): value / time, where value = gems + w * gold (shared
// by the bodies the fight needs) and time = walk + respawn wait + kill time +
// capture + a share of the trip home that healing the expected damage will cost.
#include "forge.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace {

// Activity accounting for local profiling (FORGE_PROF): what each turn was spent on.
enum Act : int { A_DEAD, A_CHANNEL, A_SPAWN, A_WIN_TRIB, A_CHAMPS, A_LOWHP, A_CAPTURE, A_TRIBUTE, A_SHOP, A_FIGHT, A_RALLY, A_RESPAWN, A_REWARD, A_NOTARGET, A_N };
const char* const kActNames[A_N] = { "dead", "channel", "spawn", "win_trib", "champs", "low_hp", "capture", "tribute", "shop_trip", "fight_camp", "rally", "wait_respawn", "go_capture", "no_target" };
unsigned act_count_[A_N][3] = {};
int act_ = A_NOTARGET;

int target_ = -1;   // camp group being farmed
int capture_ = -1;  // camp group being captured
int rally_start_ = -1;               // round I started waiting for helpers at target_
int front_wait_start_ = -1;          // round I started waiting for a melee front at target_
std::vector<int> give_up_until_;     // per group: skip it until this round (failed rally)

float gold_weight() {
    return world.round < cfg::kGoldWeightSwitchRound ? cfg::kGoldWeightEarly : cfg::kGoldWeightLate;
}

// How many of our bodies may work on a group at once. Big, dangerous groups take
// the whole team (camps hit the nearest champion, so more bodies = less damage each).
int capacity(const Group& g) {
    if (g.harmless) return g.max_hp_total >= 1500.0f ? 2 : 1;
    int c = 1 + static_cast<int>(g.max_hp_total / 1300.0f) + (g.dps_total >= 60.0f ? 1 : 0);
    if (g.has_monolith) c = 8;
    return std::max(2, std::min(c, 8));
}

int our_score() { return static_cast<int>(bc::global_submitted_gems(bc::team::ally)); }
int here_altar() { return world.altar_f.at(world.idx(me.pos)); }
int here_home() { return world.home_f.at(world.idx(me.pos)); }

// How a fight against a group would go if `n` of our bodies share it. Camps hit the
// nearest champion, so more bodies mean a faster kill and less damage per body.
struct Plan {
    int need = 1;          // bodies needed for the fight to be survivable
    float t_kill = 0;      // turns to kill with `need` bodies
    float my_dmg = 0;      // damage I expect to take
    bool feasible = true;  // my_dmg fits in my spare HP
};

float group_hp_left(const Group& g) {
    if (g.state == GroupState::respawning) return g.max_hp_total;
    if (g.state == GroupState::reward) return 0.0f;
    return g.hp_left();
}

float group_live_dps(const Group& g) {
    if (g.state != GroupState::alive) return g.dps_total;
    float d = 0;
    for (std::size_t k = 0; k < g.members.size(); ++k)
        if (g.hp[k] > 0) d += g.members[k].strength;
    return d;
}

Plan plan_group(const Group& g, int others) {
    Plan p;
    const float hp_left = group_hp_left(g);
    const float mdps = me.camp_dps(g);
    const float gdps = g.harmless ? 0.0f : group_live_dps(g) * me.camp_mitigation();
    const float avail = me.hp - me.max_hp * cfg::kCampMarginFrac;
    const int max_n = std::max(1, std::min(capacity(g), team.bodies));
    auto t_of = [&](int k) { return hp_left / (mdps * (1.0f + 0.9f * static_cast<float>(k - 1))); };
    auto dmg_of = [&](int k) { return gdps * t_of(k) / static_cast<float>(k); };
    int n = std::min(others + 1, max_n);
    while (n < max_n && dmg_of(n) > avail) ++n;
    p.need = n;
    p.t_kill = t_of(n);
    p.my_dmg = dmg_of(n);
    p.feasible = p.my_dmg <= avail;
    return p;
}

float score_group(const Group& g, bool current) {
    if (g.members.empty()) return -1;
    if (give_up_until_[g.index] > world.round) return -1;
    const int d = world.group_dist(g, me.range);
    if (d >= kFar) return -1;
    const int others = team.claims_on(g.index);
    if (others >= capacity(g)) return -1;
    if (g.state == GroupState::reward && others > 0) return -1; // an ally is capturing it

    int wait = 0;
    if (g.state == GroupState::respawning) {
        wait = std::max(0, g.respawn_at - (world.round + d));
        if (wait > 30) return -1;
    }
    if (g.has_monolith && me.camp_dps(g) < cfg::kMonolithMinDps) return -1;

    const Plan p = plan_group(g, others);
    // Damage taken must eventually be healed on spawn: charge the share of a
    // recall-and-walk-back trip that this fight uses up.
    const float trip = 5.0f + static_cast<float>(std::min(g.dist_spawn, 200));
    const float heal_cost = cfg::kHealTripWeight * p.my_dmg / me.max_hp * trip;
    // Allies still have to be recruited when the plan needs more bodies than claim it.
    const float recruit = (others > 0 ? cfg::kRecruitCost : cfg::kRecruitCostAlone) * static_cast<float>(std::max(0, p.need - others - 1));

    const float T = static_cast<float>(d + wait) + p.t_kill + 6.0f + heal_cost + recruit;
    // A shared fight only adds my share of the kill speed to the team.
    const float share = 1.0f + 0.9f * static_cast<float>(p.need - 1);
    const float value = (static_cast<float>(g.gems) + gold_weight() * static_cast<float>(g.gold)) / share;
    float s = value / std::max(T, 1.0f);
    if (!p.feasible) s *= p.my_dmg <= me.max_hp * 0.9f ? 0.3f : 0.06f;
    if (g.enemy_seen > world.round - cfg::kEnemyMemoryRounds) s *= cfg::kContestedPenalty;
    if (team.recent_enemy_near(g.center, 6)) s *= 0.8f;
    // Groups deep on the enemy side are riskier to farm.
    if (g.cheb_enemy + 6 < cheb(g.center, world.my_spawn_c)) s *= 0.85f;
    // Carrying gems: prefer camps that also lie near an altar.
    if (me.gems > 0 && g.dist_altar < kFar) s *= 1.0f + 0.15f * std::max(0.0f, 1.0f - static_cast<float>(g.dist_altar) / 20.0f);
    if (current && wait <= 5) s *= cfg::kTargetStickiness;
    if constexpr (cfg::kSeed != 0) {
        std::uint32_t h = static_cast<std::uint32_t>(g.index) * 2654435761u ^ (cfg::kSeed * 40503u) ^ (static_cast<std::uint32_t>(me.type) * 97u);
        h ^= h >> 13;
        h *= 0x5bd1e995u;
        h ^= h >> 15;
        s *= 1.0f + 0.04f * (static_cast<float>(h & 1023u) / 1023.0f - 0.5f);
    }
    return s;
}

int choose_target_uncached() {
    // Score the current target first, then only fully score groups whose optimistic
    // bound could beat the best so far. The bound uses the Chebyshev distance, the
    // respawn wait and the fastest possible kill (whole allowed squad), no penalties.
    int best = -1;
    float bs = 0;
    if (target_ >= 0) {
        const float s = score_group(world.groups[target_], true);
        if (s > 0) { bs = s; best = target_; }
    }
    const float gw = gold_weight();
    for (const auto& g : world.groups) {
        if (g.index == target_) continue;
        const int lb = std::max(0, cheb(g.center, me.pos) - g.radius - me.range);
        const float value = (static_cast<float>(g.gems) + gw * static_cast<float>(g.gold)) * 1.15f;
        if (value / static_cast<float>(lb + 6) <= bs) continue; // cheapest test first
        float t = static_cast<float>(lb + 6);
        if (g.state == GroupState::respawning) t += static_cast<float>(std::max(0, g.respawn_at - (world.round + lb)));
        else if (g.state == GroupState::alive) {
            const float squad = 1.0f + 0.9f * static_cast<float>(std::min(capacity(g), team.bodies) - 1);
            t += g.hp_left() / (me.camp_dps(g) * squad);
        }
        if (value / t <= bs) continue;
        const float s = score_group(g, false);
        if (s > bs) { bs = s; best = g.index; }
    }
    return best;
}

// Scoring every group is the most expensive thing a turn does on maps with many
// groups, so it runs at most once per turn.
int choose_target() {
    static int memo_round = -1, memo_target = -1, memo_for = -2;
    if (memo_round == world.round && memo_for == target_) return memo_target;
    memo_target = choose_target_uncached();
    memo_round = world.round;
    memo_for = target_;
    return memo_target;
}

bool tribute_now() {
    // A tribute channel lasts ceil(gems / 10) turns and a stun cancels it: do not start
    // one while an enemy could hit us next turn (unless it wins the game outright).
    const bool winning = our_score() + static_cast<int>(me.gems) >= static_cast<int>(bc::constants::winning_gems);
    if (!winning && cfg::kSafeTribute && !channel_safe((static_cast<int>(me.gems) + 9) / 10)) return false;
    for (auto a : world.altars) {
        if (cheb(me.pos, a) > 1) continue;
        try {
            bc::self().submit_gems(a); // against an enemy lock this attacks the lock instead
            me.submitting = true;
            return true;
        } catch (const std::exception&) {
        }
    }
    return false;
}

bool go_tribute() {
    if (me.gems == 0) return false;
    if (tribute_now()) return true;
    if (!step_field(world.altar_f, 0, here_altar() > 4)) step_to(world.altar_adj, true);
    tribute_now(); // arrived this turn: start immediately
    return true;
}

bool recall_safe() {
    if (me.damaged) return false;
    if (awake_threat_dps() > 0) return false;
    for (const auto& e : world.enemies)
        if (cheb(e.pos, me.pos) <= 7) return false;
    return true;
}

bool do_recall() {
    if (me.on_spawn) return false;
    if (!recall_safe()) {
        // Get out of reach of whatever is hitting us first: awake camps and enemies
        // seen recently (sleeping camps are harmless and must not steer us).
        std::vector<vec2> threats;
        for (const auto& cv : world.camps)
            if (cheb(cv.pos, me.pos) <= 4 && (!cfg::kRecallAwakeOnly || (cv.group >= 0 && world.round - world.groups[cv.group].hit_round <= 2)))
                threats.push_back(cv.pos);
        for (const auto& e : world.ghosts)
            if (cheb(e.pos, me.pos) <= 8) threats.push_back(e.pos);
        if (!threats.empty()) { step_away(threats, true); return true; }
        if (me.damaged) { go_home(); return true; } // hit by something unseen: walk instead
    }
    try {
        bc::self().recall();
        me.recalling = true;
        return true;
    } catch (const std::exception&) {
    }
    return false;
}

bool want_shop() {
    if (me.on_spawn || our_score() > 850) return false;
    const int dh = here_home();
    if (dh >= kFar) return false;
    int need = cfg::kShopGoldBase + cfg::kShopGoldPerTile * dh;
    if (me.hp_frac() < 0.55f) need = std::min(need, cfg::kShopGoldWhenLow + cfg::kShopGoldPerTile * dh / 2);
    return static_cast<int>(me.gold) >= need;
}

bool want_tribute() {
    if (me.gems == 0) return false;
    const int da = here_altar();
    if (da >= kFar) return false;
    const int gems = static_cast<int>(me.gems);
    if (our_score() + gems >= static_cast<int>(bc::constants::winning_gems)) return true;
    if (gems >= cfg::kTributeAlways) return true;
    if (da <= 1) return true;
    if (gems >= cfg::kTributeNearbyMin && da <= cfg::kTributeNearbyDist) return true;
    // A bag worth the walk: the threshold grows with the distance to the altar.
    if (static_cast<float>(gems) >= cfg::kTributeBase + cfg::kTributePerTile * static_cast<float>(da)) return true;
    if (me.hp_frac() < 0.5f && da <= 12) return true;
    if (gems >= 60 && !world.enemies.empty()) return true; // bank before a fight
    if (target_ >= 0 && gems >= 30) {
        const auto& g = world.groups[target_];
        const int dg = world.group_dist(g, me.range);
        if (dg < kFar && g.dist_altar < kFar && da + g.dist_altar <= dg + cfg::kTributeDetourSlack) return true;
    }
    return false;
}

bool capture_step(int gi) {
    auto& g = world.groups[gi];
    if (g.state != GroupState::reward) return false;
    if (g.contains(me.pos)) return true; // hold position until the capture completes
    for (auto a : world.ally_pos)
        if (g.contains(a)) return false; // an ally is capturing it already
    if (!step_field(world.gfield[gi], 0, false)) {
        bc::bitboard goals;
        for (const auto& m : g.members) goals.set(m.pos);
        step_to(goals, false);
    }
    return true;
}

// Dangerous groups that need several bodies: wait just outside the fight (camps only
// wake up when hit) until enough allies are close, then everyone engages together.
// Gives up after a while so a body never waits forever for help that is not coming.
bool rally(const Group& g) {
    if (g.harmless || g.state != GroupState::alive) return false;
    if (g.hp_left() < g.max_hp_total - 1.0f) { rally_start_ = -1; return false; } // already being fought
    const Plan p = plan_group(g, team.claims_on(g.index));
    if (p.need <= 1) { rally_start_ = -1; return false; }
    int near = 0, coming = 0;
    for (auto a : world.ally_pos) {
        const int d = cheb(a, g.center) - g.radius;
        if (d <= 4) ++near;
        else if (d <= 4 + cfg::kRallyEarlyEta) ++coming;
    }
    if (1 + near >= p.need) { rally_start_ = -1; return false; }
    // A durable melee body may open the fight while visible helpers are a few turns
    // out, if it can soak the group's damage until they arrive.
    if (me.role.melee && !me.role.linked && 1 + near + coming >= p.need &&
        me.hp - group_live_dps(g) * me.camp_mitigation() * static_cast<float>(cfg::kRallyEarlyEta) > me.max_hp * 0.45f) {
        rally_start_ = -1;
        return false;
    }
    if (rally_start_ < 0) rally_start_ = world.round;
    if (world.round - rally_start_ > cfg::kRallyMaxWait) {
        give_up_until_[g.index] = world.round + cfg::kRallyGiveUpRounds;
        rally_start_ = -1;
        target_ = -1;
        team.claim(-1);
        return true;
    }
    // Hold position just outside striking range.
    const int stand = me.range + 1;
    if (world.gfield[g.index].ready()) {
        if (world.gfield[g.index].at(world.idx(me.pos)) > static_cast<std::uint16_t>(stand)) step_field(world.gfield[g.index], stand, true);
    } else {
        bc::bitboard goals;
        for (const auto& m : g.members) goals.draw_chebyshev(m.pos, static_cast<float>(stand));
        for (const auto& m : g.members) goals.set(m.pos, false);
        step_to(goals, true);
    }
    return true;
}

void wait_for_respawn(const Group& g) {
    // Stand next to the group (standing on it would delay the respawn).
    if (g.contains(me.pos)) {
        std::vector<vec2> tiles;
        for (const auto& m : g.members) tiles.push_back(m.pos);
        step_away(tiles, false);
        return;
    }
    if (world.gfield[g.index].ready() && world.gfield[g.index].at(world.idx(me.pos)) <= static_cast<std::uint16_t>(me.range)) return;
    if (!step_field(world.gfield[g.index], std::max(1, me.range), false)) {
        bc::bitboard goals;
        for (const auto& m : g.members) goals.draw_chebyshev(m.pos, static_cast<float>(me.range));
        for (const auto& m : g.members) goals.set(m.pos, false);
        step_to(goals, false);
    }
}

void decide() {
    act_ = A_NOTARGET;
    LOG("r%d %s pos(%d,%d) hp%d/%d gems%u gold%u mv%d at%d ca%d tgt%d cap%d\n", world.round, bc::to_string(me.type).c_str(), me.pos.x, me.pos.y,
        static_cast<int>(me.hp), static_cast<int>(me.max_hp), me.gems, me.gold, me.can_move, me.can_attack, me.can_cast, target_, capture_);
    if (me.recalling || me.submitting || me.teleporting) { act_ = A_CHANNEL; return; } // channels run on their own

    if (me.on_spawn || me.type == bc::champion_type::tavi) {
        if (me.on_spawn) act_ = A_SPAWN;
        shop();
        me.refresh_basic();
        me.moved = me.cast = me.attacked = false;
        if (me.on_spawn && me.hp < me.max_hp - 0.5f) me.can_move = false; // heal at turn end
    }

    // Winning tribute takes absolute priority.
    if (me.gems > 0 && our_score() + static_cast<int>(me.gems) >= static_cast<int>(bc::constants::winning_gems)) {
        act_ = A_WIN_TRIB;
        go_tribute();
        opportunistic_actions();
        return;
    }

    if (handle_champions()) {
        act_ = A_CHAMPS;
        LOG("  champions\n");
        opportunistic_actions();
        return;
    }

    // Low health.
    const float recall_frac = me.role.linked ? cfg::kLinkedRecallHpFrac : cfg::kRecallHpFrac;
    bool low_hp_farm = false;
    if (!me.on_spawn && me.hp_frac() < recall_frac) {
        if (me.gems > 0 && here_altar() == 0 && !me.damaged && tribute_now()) return;
        // Harmless camps (gem / gold clusters) cost no HP: keep farming them while
        // nothing is hitting us instead of paying for a trip home.
        if (world.enemies.empty() && !me.damaged && capture_ < 0) {
            const int t = choose_target();
            low_hp_farm = t >= 0 && (world.groups[t].harmless || world.groups[t].state == GroupState::reward) &&
                          world.group_dist(world.groups[t], me.range) <= cfg::kLowHpFarmDist;
        }
        if (!low_hp_farm) {
            act_ = A_LOWHP;
            team.claim(-1);
            target_ = -1;
            do_recall();
            opportunistic_actions();
            return;
        }
    }

    // Capture a cleared group we were fighting.
    if (target_ >= 0 && world.groups[target_].state == GroupState::reward) capture_ = target_;
    if (capture_ >= 0) {
        if (capture_step(capture_)) {
            act_ = A_CAPTURE;
            team.claim(capture_);
            opportunistic_actions();
            return;
        }
        capture_ = -1;
        target_ = -1;
    }

    // Bank gems / go shopping.
    if (want_tribute()) {
        LOG("  tribute altar_d=%d\n", here_altar());
        act_ = A_TRIBUTE;
        team.claim(-1); // do not hold a camp while away banking gems
        target_ = -1;
        go_tribute();
        opportunistic_actions();
        return;
    }
    if (want_shop()) {
        LOG("  shop\n");
        act_ = A_SHOP;
        if (me.gems > 0 && here_altar() <= 3) { go_tribute(); return; }
        team.claim(-1);
        target_ = -1;
        do_recall();
        opportunistic_actions();
        return;
    }

    // Farm.
    PROF_BEGIN(3);
    const int t = choose_target();
    PROF_END(3, "choose");
    LOG("  target %d d=%d camps=%zu", t, t >= 0 ? world.dist_to_group(t) : -1, world.camps.size());
    for (const auto& cv : world.camps) LOG(" [g%d m%d (%d,%d) %d]", cv.group, cv.member, cv.pos.x, cv.pos.y, static_cast<int>(cv.hp));
    LOG("\n");
    if (low_hp_farm && t >= 0 && !world.groups[t].harmless && world.groups[t].state != GroupState::reward) {
        team.claim(-1);
        target_ = -1;
        do_recall();
        opportunistic_actions();
        return;
    }
    if (t != target_) rally_start_ = front_wait_start_ = -1;
    target_ = t;
    team.claim(t);
    if (t >= 0) {
        auto& g = world.groups[t];
        if (g.state == GroupState::reward) {
            act_ = A_REWARD;
            capture_ = t;
            capture_step(t);
        } else if (g.state == GroupState::respawning && world.group_visible(g)) {
            act_ = A_RESPAWN;
            wait_for_respawn(g);
        } else if (rally(g)) {
            act_ = A_RALLY; // waiting next to an untouched dangerous group for helpers
        } else {
            act_ = A_FIGHT;
            PROF_BEGIN(4);
            if (fight_camps(t, plan_group(g, team.claims_on(t)).need)) {
                // Waiting for a melee front line: give up on the camp if none comes.
                if (front_wait_start_ < 0) front_wait_start_ = world.round;
                if (world.round - front_wait_start_ > cfg::kRallyMaxWait) {
                    give_up_until_[t] = world.round + cfg::kRallyGiveUpRounds;
                    front_wait_start_ = -1;
                    target_ = -1;
                    team.claim(-1);
                }
            } else {
                front_wait_start_ = -1;
            }
            PROF_END(4, "fight_camps");
        }
#if FORGE_DEBUG
        bc::debug::draw_line(me.pos, g.center, 0x33DD55);
#endif
    } else if (me.gems > 0) {
        go_tribute();
    } else if (!me.on_spawn && me.gold >= 60) {
        do_recall();
    }
    opportunistic_actions();
    endgame_lock();
}

} // namespace

void play_turn() {
    world.round = static_cast<int>(bc::round_number());
    bool fresh = false;
    if (!world.initialised) {
        world.init();
        team.init();
        give_up_until_.assign(world.groups.size(), -1);
        fight_init();
        fresh = true;
    }
    me.refresh_full();
    // Building the map caches can eat most of the first turn's fuel on big maps:
    // rather than overrun (the turn would be suspended mid-decision), sit this one out.
    if (fresh && bc::fuel_remaining() < cfg::kFirstTurnMinFuel) return;

    if (!me.alive) {
        ++act_count_[A_DEAD][2];
        team.read();
        team.claim(-1);
        target_ = capture_ = -1;
        shop();
        world.compute_fields(30000);
        return;
    }

    PROF_BEGIN(0);
    world.observe();
    PROF_END(0, "observe");
    team.read();
    if (!world.enemies.empty()) team.report_enemy(world.enemies.front().pos);

    PROF_BEGIN(1);
    decide();
    PROF_END(1, "decide");
    ++act_count_[act_][me.attacked ? 0 : (me.moved ? 1 : 2)];

    // Spend spare fuel building distance fields for camp groups not yet mapped.
    PROF_BEGIN(2);
    world.compute_fields(world.round <= 1 ? 40000 : 30000);
    PROF_END(2, "fields");
}

void activity_report() {
    unsigned total = 0;
    for (auto& a : act_count_) total += a[0] + a[1] + a[2];
    if (!total) return;
    for (int i = 0; i < A_N; ++i) {
        const unsigned n = act_count_[i][0] + act_count_[i][1] + act_count_[i][2];
        if (n) std::printf("ACT %-12s %5u (%2u%%)  atk %u move %u stay %u\n", kActNames[i], n, 100 * n / total, act_count_[i][0], act_count_[i][1], act_count_[i][2]);
    }
}
