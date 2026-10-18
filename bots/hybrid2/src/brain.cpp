// Brain: the per-turn decision procedure.
//
// Priority order each turn (first match acts):
//   dead -> shop | channelling -> wait (a tribute that would not survive the damage
//   being taken is cancelled; a capture-overlap recall is cancelled if the reward is
//   still unclaimed the turn before it lands) | on spawn -> shop (+ stay to heal)
//   winning tribute -> go tribute
//   enemy champions near -> fight.cpp decides (secure kill / retreat / engage /
//                           answer pokes / hold)
//   low HP -> keep farming a nearby harmless camp, else step out of reach and recall
//   capture a cleared group -> stand on it; if home is wanted afterwards (shopping,
//                           healing, or the home altar is the shorter way to bank),
//                           recall during the capture so both finish together
//   bag full or altar close -> tribute
//   enough gold -> recall to shop
//   farm the best-scoring camp group (rally with allies first if it needs several);
//                           a wounded body without gems recalls first when a full-health
//                           start from home scores clearly better (heal recall)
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
enum Act : int { A_DEAD, A_CHANNEL, A_SPAWN, A_WIN_TRIB, A_CHAMPS, A_LOWHP, A_CAPTURE, A_TRIBUTE, A_SHOP, A_FIGHT, A_RALLY, A_RESPAWN, A_REWARD, A_NOTARGET, A_RECALL_FIRST, A_N };
const char* const kActNames[A_N] = { "dead", "channel", "spawn", "win_trib", "champs", "low_hp", "capture", "tribute", "shop_trip", "fight_camp", "rally", "wait_respawn", "go_capture", "no_target", "recall_first" };
unsigned act_count_[A_N][3] = {};
int act_ = A_NOTARGET;

int target_ = -1;   // camp group being farmed
int capture_ = -1;  // camp group being captured
int rally_start_ = -1;               // round I started waiting for helpers at target_
int rally_any_start_ = -1;           // kRallyTimerOnArrival: round I started heading for rally_any_group_
int rally_any_group_ = -1;
int rally_last_round_ = -1;
int tribute_target_ = -1;            // kStickyTribute: the farm target whose detour sent me to bank
int front_wait_start_ = -1;          // round I started waiting for a melee front at target_
std::vector<int> give_up_until_;     // per group: skip it until this round (failed rally)

// Capture-overlap recall (kCaptureRecall): the 5-round capture and the 5-turn recall
// can run at the same time, so a body that wants to go home after a capture starts
// the recall while it waits. Timing as in Gemforge: start one turn after first seeing
// ourselves on the reward, cancel on the turn before arrival if the reward is still
// unclaimed (a contest reset the timer).
int trib_start_ = -1;        // round my current tribute started
int trib_turns_ = 0;         // its length in my turns
int cap_region_ = -1;        // reward group under me at the start of this turn
int cap_arrival_ = -1;       // first round I was seen there (reset when contested)
int cap_recall_group_ = -1;  // capture I am recalling out of
int cap_recall_due_ = -1;    // round that recall completes
int spawn_altar_dist_ = -1;  // walking distance from my spawn to the nearest altar

int pvar();  // per-map parameter variant from the seed table (below)

float gold_weight() {
    return world.round < cfg::kGoldWeightSwitchRound ? (pvar() == 4 ? 0.20f : pvar() == 11 ? 0.30f : cfg::kGoldWeightEarly) : cfg::kGoldWeightLate;
}

// Kiting project (kKiteProject): on a gold race without monoliths (stampede) the bodies that
// can kite take the one big gem group together, split its capture and bank right away.
int kite_project() {
    static int project = -2;
    if (project == -2) {
        project = -1;
        if (cfg::kKiteProject && cfg::kKite && dplan.gold_race && !dplan.monolith_race) {
            int best = 0;
            for (const auto& g : world.groups)
                if (g.gems >= 300 && g.gems > best && g.dist_spawn < kFar && kite_worthy(g)) { best = g.gems; project = g.index; }
        }
    }
    return project;
}

// How many of our bodies may work on a group at once. Big, dangerous groups take
// the whole team (camps hit the nearest champion, so more bodies = less damage each).
int capacity(const Group& g) {
    if (g.harmless) return g.max_hp_total >= 1500.0f ? 2 : 1;
    int c = 1 + static_cast<int>(g.max_hp_total / 1300.0f) + (g.dps_total >= 60.0f ? 1 : 0);
    if (g.has_monolith) c = 8;
    return std::max(2, std::min(c, 8));
}

// Map identity for the seed table: the size and the camp group layout (FNV-1a), and which of the
// two spawns is ours (0: the one first in x, then y).
std::uint32_t map_key() {
    std::uint32_t h = 2166136261u;
    auto mix = [&](std::uint32_t v) { h = (h ^ v) * 16777619u; };
    mix(static_cast<std::uint32_t>(world.W));
    mix(static_cast<std::uint32_t>(world.H));
    for (const auto& g : world.groups) {
        mix(static_cast<std::uint32_t>(g.center.x));
        mix(static_cast<std::uint32_t>(g.center.y));
        mix(static_cast<std::uint32_t>(g.members.size()));
    }
    return h;
}
int map_side() {
    const auto a = world.my_spawn_c, b = world.enemy_spawn_c;
    return (a.x < b.x || (a.x == b.x && a.y < b.y)) ? 0 : 1;
}

// Target-score jitter seed. kSeed (local A/B sampling) wins; otherwise kSeedTable: a race without
// contact replays on the ladder exactly as the solo game does locally, so on each map and side the
// bot uses the seed whose solo game finished first.
unsigned run_seed() {
    static int cached = -1;
    if (cached >= 0) return static_cast<unsigned>(cached);
    unsigned s = cfg::kSeed;
    if (s == 0 && cfg::kSeedTable && !cfg::kMapAgnostic) {
        const std::uint32_t key = map_key();
        const int side = map_side();
        for (const auto& e : cfg::kSeeds)
            if (e.key == key && e.side == side) { s = e.seed; break; }
        LOG("MAPKEY %08x side %d seed %u\n", key, side, s);
    }
    cached = static_cast<int>(s);
    return s;
}

// Per-map parameter variant (kSeedTable entries >= 1000): seed = 1000 x variant + jitter seed. A few
// (1 rally early window 3, 2 heal-trip weight 0.3, 3 camp margin 0.10, 4 early gold weight 0.20, 5 rally
// wait 20, 6 respawn wait counted 1.5x, 7 lone recruit cost 10, 8 target stickiness 1.1, 9 camp margin 0.30,
// 10 endgame flush from 700 banked, 11 early gold weight 0.30)
// farming parameters move a race's trajectory as much as the jitter does; the table keeps the
// fastest combination per map and side.
int pvar() {
    static int v = -1;
    if (v < 0) v = static_cast<int>(run_seed() / 1000u);
    return v;
}

// kShareByBodies: 1 everywhere, 2 only where the spawns are more than kBuildPlanMaxWalk apart on
// foot (the race maps, where the camps' respawn timers bound the farming speed).
bool share_by_bodies() {
    if (cfg::kShareByBodies == 0) return false;
    if (cfg::kShareByBodies == 1) return true;
    const int sw = world.spawn_walk_now();
    return sw < 0 || sw > cfg::kBuildPlanMaxWalk;
}

// kCarryCapture: the slot of the team's carry (the first Varg, else the first Stellar; -1: none).
int carry_slot() {
    static int slot = -2;
    if (slot != -2) return slot;
    slot = -1;
    team.read_types();
    const auto wants = cfg::kCarryCapture == 2 ? std::array<bc::champion_type, 2>{ bc::champion_type::cassi, bc::champion_type::cassi }
                                               : std::array<bc::champion_type, 2>{ bc::champion_type::varg, bc::champion_type::stellar };
    for (const auto want : wants) {
        for (int i = 0; i < team.bodies && i < cfg::kMaxBodies; ++i)
            if (team.slot_type[static_cast<std::size_t>(i)] == static_cast<int>(want)) { slot = i; return slot; }
    }
    return slot;
}

// The carries' slots: carry_slot(), or (kCarryCapture 3) the first Cassi and the first Stellar.
std::array<int, 2> carry_slots() {
    static std::array<int, 2> s = { -2, -2 };
    if (s[0] != -2) return s;
    s = { -1, -1 };
    if (cfg::kCarryCapture == 3) {
        team.read_types();
        int k = 0;
        for (const auto want : { bc::champion_type::cassi, bc::champion_type::stellar })
            for (int i = 0; i < team.bodies && i < cfg::kMaxBodies; ++i)
                if (team.slot_type[static_cast<std::size_t>(i)] == static_cast<int>(want)) { s[static_cast<std::size_t>(k++)] = i; break; }
    } else {
        s[0] = carry_slot();
    }
    return s;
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
    if (kiting(g)) {
        // From spell range: no damage taken and no tank needed; allies on it add their spells.
        const int n = std::min(others + 1, std::max(1, std::min(capacity(g), team.bodies)));
        p.need = 1;
        p.t_kill = group_hp_left(g) / (kite_dps(g) * (1.0f + 0.9f * static_cast<float>(n - 1)));
        p.my_dmg = 0;
        p.feasible = true;
        return p;
    }
    const float hp_left = group_hp_left(g);
    const float mdps = me.camp_dps(g);
    const float gdps = g.harmless ? 0.0f : group_live_dps(g) * me.camp_mitigation();
    const float avail = me.hp - me.max_hp * (pvar() == 3 ? 0.10f : pvar() == 9 ? 0.30f : cfg::kCampMarginFrac);
    const int max_n = std::max(1, std::min(capacity(g), team.bodies));
    auto t_of = [&](int k) { return hp_left / (mdps * (1.0f + 0.9f * static_cast<float>(k - 1))); };
    // kCampModel2: Varg's shield (2.5 x Focus every 8 rounds) soaks part of the camps' damage.
    const float shield = cfg::kCampModel2 && me.type == bc::champion_type::varg ? 2.5f * me.foc * 0.125f : 0.0f;
    auto dmg_of = [&](int k) {
        const float share = (k >= 2 && !me.role.melee) ? cfg::kRangedShare : 1.0f;
        const float t = t_of(k);
        return std::max(0.0f, share * gdps * t / static_cast<float>(k) - shield * t);
    };
    int n = std::min(others + 1, max_n);
    while (n < max_n && dmg_of(n) > avail) ++n;
    p.need = n;
    p.t_kill = t_of(n);
    p.my_dmg = dmg_of(n);
    p.feasible = p.my_dmg <= avail;
    return p;
}

float score_group(const Group& g, bool current, int d_override = -1) {
    if (g.members.empty()) return -1;
    if (give_up_until_[g.index] > world.round) return -1;
    if (world.round < g_disengage_until && disengage_map() && cheb(g.center, g_disengage_from) <= cfg::kDisengageRadius + g.radius) return -1;
    const int d = d_override >= 0 ? d_override : world.group_dist(g, me.range);
    if (d >= kFar) return -1;
    const int others = team.claims_on(g.index);
    if (others >= capacity(g)) return -1;
    if (g.state == GroupState::reward && others > 0) return -1; // an ally is capturing it

    int wait = 0;
    if (g.state == GroupState::respawning) {
        wait = std::max(0, g.respawn_at - (world.round + d));
        if (wait > 30) return -1;
    }
    if (g.has_monolith && me.camp_dps(g) < cfg::kMonolithMinDps && !kiting(g)) return -1;
    // Monolith races (contest): the enemy's five-stack holds the middle; farm our own half only.
    if (cfg::kMonoRaceHalf && dplan.monolith_race && g.cheb_enemy + cfg::kMonoRaceHalfSlack < cheb(g.center, world.my_spawn_c)) return -1;

    const Plan p = plan_group(g, others);
    // Damage taken must eventually be healed on spawn: charge the share of a
    // recall-and-walk-back trip that this fight uses up.
    const float trip = 5.0f + static_cast<float>(std::min(g.dist_spawn, 200));
    const float heal_cost = (pvar() == 2 ? 0.3f : cfg::kHealTripWeight) * p.my_dmg / me.max_hp * trip;
    // Allies still have to be recruited when the plan needs more bodies than claim it.
    const float recruit = (others > 0 ? cfg::kRecruitCost : (pvar() == 7 ? 10.0f : cfg::kRecruitCostAlone)) * static_cast<float>(std::max(0, p.need - others - 1));

    const float T = static_cast<float>(d) + static_cast<float>(wait) * (pvar() == 6 ? 1.5f : 1.0f) + p.t_kill + 6.0f + heal_cost + recruit;
    // A shared fight only adds my share of the kill speed to the team. kShareByBodies: the share
    // counts every body on the group (claims), not just the ones the fight needs, so joining a
    // group others are already killing no longer looks better than taking a free one (rows:
    // four bodies on one wolf group while another stood respawned with nobody there).
    int n_share = p.need;
    if (share_by_bodies()) n_share = std::max(p.need, std::min(others + 1, std::max(1, std::min(capacity(g), team.bodies))));
    const float share = 1.0f + 0.9f * static_cast<float>(n_share - 1);
    const float value = (static_cast<float>(g.gems) + gold_weight() * static_cast<float>(g.gold)) / share;
    float s = value / std::max(T, 1.0f);
    if (!p.feasible) s *= p.my_dmg <= me.max_hp * 0.9f ? 0.3f : 0.06f;
    if (g.enemy_seen > world.round - cfg::kEnemyMemoryRounds) s *= cfg::kContestedPenalty;
    if (cfg::kSharedSightPenalty != 1.0f && team.recent_enemy_near(g.center, 6)) s *= cfg::kSharedSightPenalty;
    // Groups deep on the enemy side are riskier to farm.
    if (g.cheb_enemy + 6 < cheb(g.center, world.my_spawn_c)) s *= 0.85f;
    if (cfg::kDangerPlace) {
        const float sep = static_cast<float>(std::max(8, cheb(world.my_spawn_c, world.enemy_spawn_c)));
        const float r = static_cast<float>(g.cheb_enemy) / sep;
        const float danger = std::max(0.0f, 1.0f - std::abs(r - 0.45f) / 0.35f);
        using T = bc::champion_type;
        const bool tough = me.type == T::varg || me.type == T::ryth || me.type == T::ren || me.type == T::marcella;
        float frag = cfg::kDangerPlace == 2 ? 1.0f : !me.role.melee ? 1.0f : tough ? (cfg::kDangerPlace == 3 ? -1.0f : -0.5f) : 0.0f;
        s *= 1.0f - cfg::kDangerPlaceK * danger * frag;
    }
    // Carrying gems: prefer camps that also lie near an altar.
    if (me.gems > 0 && g.dist_altar < kFar) s *= 1.0f + 0.15f * std::max(0.0f, 1.0f - static_cast<float>(g.dist_altar) / 20.0f);
    // kFreshBonus: early on, a group nobody has killed yet (rows: we opened the third wolf group at
    // round 134 as team A and 219 as team B; Sneaky Bush Campers at 88).
    if (cfg::kFreshBonus != 1.0f && world.round < cfg::kFreshBonusRounds && g.state == GroupState::alive && g.respawn_at == 0)
        s *= cfg::kFreshBonus;
    if (current && wait <= 5) s *= pvar() == 8 ? 1.1f : cfg::kTargetStickiness;
    if (g.state == GroupState::reward) s *= cfg::kRewardBonus;
    if (cfg::kClusterBrawl != 1.0f && dplan.monolith_race) {
        const int buddy = team.slot ^ 1;
        if (buddy < team.bodies && team.claim_of(buddy) == g.index) s *= cfg::kClusterBrawl;
    }
    if (team.partner_slot >= 0 && team.claim_of(team.partner_slot) == g.index)
        s *= me.type == bc::champion_type::cassi ? cfg::kPartnerBonusCassi : cfg::kPartnerBonusIssac;
    if (const unsigned seed = run_seed() % 1000u; seed != 0) {
        std::uint32_t h = static_cast<std::uint32_t>(g.index) * 2654435761u ^ (seed * 40503u) ^ (static_cast<std::uint32_t>(me.type) * 97u);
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
        if (cfg::kChooseMinFuel > 0 && bc::fuel_remaining() < cfg::kChooseMinFuel) break; // heavy turn: keep the best so far
        const int lb = std::max(0, cheb(g.center, me.pos) - g.radius - me.range);
        float value = (static_cast<float>(g.gems) + gw * static_cast<float>(g.gold)) * 1.15f;
        if (cfg::kFreshBonus > 1.0f && world.round < cfg::kFreshBonusRounds && g.state == GroupState::alive && g.respawn_at == 0) value *= cfg::kFreshBonus;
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
            const int bag = static_cast<int>(me.gems);
            bc::self().submit_gems(a); // against an enemy lock this attacks the lock instead
            me.refresh_basic(); // a locked altar spends an attack instead of channelling
            if (!me.submitting) me.attacked = true;
            else { trib_start_ = world.round; trib_turns_ = std::max(1, (bag + 9) / 10); }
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
        if (cheb(e.pos, me.pos) <= cfg::kRecallSafeDist) return false;
    if (cfg::kRecallMemoryRounds > 0) {
        // enemies that went out of sight lately may have walked closer since
        for (const auto& e : world.recent)
            if (world.round - e.seen <= cfg::kRecallMemoryRounds && cheb(e.pos, me.pos) - (world.round - e.seen) <= cfg::kRecallSafeDist) return false;
    }
    return true;
}

bool do_recall() {
    if (me.on_spawn) return false;
    if (!recall_safe()) {
        // Get out of reach of whatever is hitting us first: awake camps and enemies
        // seen recently (sleeping camps are harmless and must not steer us).
        std::vector<vec2> threats;
        for (const auto& cv : world.camps) {
            if (cheb(cv.pos, me.pos) > 4) continue;
            if (cfg::kFixEscape) {
                // Only camps that can hit: attackers that are awake (hit lately or
                // damaged), or any attacker in reach while something is hurting us.
                if (cv.group < 0) continue;
                const auto& g = world.groups[cv.group];
                if (g.members[cv.member].strength <= 0) continue;
                const bool awake = cfg::kLiveCampState ? world.camp_awake(cv) : (world.round - g.hit_round <= 2 || g.hp_left() + 1.0f < g.max_hp_total);
                if (!awake && (cfg::kLiveCampState || !(me.damaged && cheb(cv.pos, me.pos) <= 3))) continue;
                threats.push_back(cv.pos);
                continue;
            }
            if (!cfg::kRecallAwakeOnly || (cv.group >= 0 && world.round - world.groups[cv.group].hit_round <= 2))
                threats.push_back(cv.pos);
        }
        for (const auto& e : world.ghosts)
            if (cheb(e.pos, me.pos) <= 8) threats.push_back(e.pos);
        if (cfg::kRecallMemoryRounds > 0 || cfg::kRecallSafeDist > 7) {
            // enemies a little farther out, or seen lately and now out of sight: move away from them
            for (const auto& e : world.recent)
                if (world.round - e.seen <= cfg::kRecallMemoryRounds && cheb(e.pos, me.pos) <= cfg::kRecallSafeDist + 2) threats.push_back(e.pos);
            for (const auto& e : world.enemies)
                if (cheb(e.pos, me.pos) <= cfg::kRecallSafeDist + 2) threats.push_back(e.pos);
        }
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
    if (me.on_spawn || me.type == bc::champion_type::tavi || our_score() > 850) return false;
    // kShopMaxBag: a big bag is banked before any shopping trip (v21 ambush: Ryth recalled with 107
    // gems at round 488, then walked them 40 tiles from the spawn to an altar; the team had enough from 504).
    if (me.gems >= static_cast<std::uint32_t>(cfg::kShopMaxBag)) return false;
    const int dh = here_home();
    if (dh >= kFar) return false;
    int need = cfg::kShopGoldBase + cfg::kShopGoldPerTile * dh;
    if (cfg::kFirstEmblemShop && !me.has_jungle) need = cfg::kShopGoldBase;
    if (me.hp_frac() < 0.55f) need = std::min(need, cfg::kShopGoldWhenLow + cfg::kShopGoldPerTile * dh / 2);
    return static_cast<int>(me.gold) >= need;
}

bool want_tribute() {
    if (me.gems == 0) { tribute_target_ = -1; return false; }
    const int da = here_altar();
    if (da >= kFar) return false;
    const int gems = static_cast<int>(me.gems);
    if (our_score() + gems >= static_cast<int>(bc::constants::winning_gems)) return true;
    // The team already carries enough to win: every bag goes to the bank now, however far
    // (ladder: five close races lost after collecting 1,000 first, bags still in the field).
    if (cfg::kTeamGems && our_score() + (team_share_on() ? team_carried() : team.team_gems()) >= static_cast<int>(bc::constants::winning_gems)) return true;
    // Near the finish the race is decided by what is banked: several small bags may win together.
    if (cfg::kEndgameFlushScore > 0 && our_score() >= (pvar() == 10 ? 700 : cfg::kEndgameFlushScore) && gems >= cfg::kEndgameFlushMinGems && da <= cfg::kEndgameFlushDist) return true;
    if (cfg::kPressureFlushEnemy > 0 && our_score() >= cfg::kPressureFlushOurs && gems >= cfg::kEndgameFlushMinGems && da <= cfg::kEndgameFlushDist &&
        static_cast<int>(bc::global_submitted_gems(bc::team::enemy)) >= cfg::kPressureFlushEnemy) return true;
    if (gems >= cfg::kTributeAlways) return true;
    if (cfg::kKiteBankGems > 0 && gems >= cfg::kKiteBankGems && kite_project() >= 0 && kite_capable()) return true;
    if (da <= 1) return true;
    if (gems >= cfg::kTributeNearbyMin && da <= cfg::kTributeNearbyDist) return true;
    if (cfg::kBankSteps && ((gems >= 40 && da <= 10) || (gems >= 60 && da <= 20) || (gems >= 100 && da <= 35))) return true;
    // A bag worth the walk: the threshold grows with the distance to the altar.
    if (static_cast<float>(gems) >= cfg::kTributeBase + cfg::kTributePerTile * static_cast<float>(da)) return true;
    if (me.hp_frac() < 0.5f && da <= 12) return true;
    if (gems >= 60 && !world.enemies.empty()) return true; // bank before a fight
    // The bank is (nearly) on the way to my target. kStickyTribute: remember that target while
    // walking to the altar (going to bank clears target_, and the next turn's farm choice set it
    // again: ambush, bodies alternated between the two every turn).
    const int tg = target_ >= 0 ? target_ : (cfg::kStickyTribute ? tribute_target_ : -1);
    if (tg >= 0 && gems >= 30) {
        const auto& g = world.groups[tg];
        const int dg = world.group_dist(g, me.range);
        if (dg < kFar && g.dist_altar < kFar && da + g.dist_altar <= dg + cfg::kTributeDetourSlack) {
            tribute_target_ = tg;
            return true;
        }
    }
    return false;
}

int shop_need(int dh) {
    int need = cfg::kShopGoldBase + cfg::kShopGoldPerTile * dh;
    if (cfg::kFirstEmblemShop && !me.has_jungle) need = cfg::kShopGoldBase;
    if (me.hp_frac() < 0.55f) need = std::min(need, cfg::kShopGoldWhenLow + cfg::kShopGoldPerTile * dh / 2);
    return need;
}

// After capturing g, would this body head home anyway (shop, heal, or the home altar
// being the shorter way to bank the bag)?
bool home_wanted_after(const Group& g) {
    const int dh = here_home();
    if (dh >= kFar) return false;
    const int gold_after = static_cast<int>(me.gold) + g.gold;
    if (our_score() <= 850 && gold_after >= shop_need(dh)) return true;
    if (me.hp_frac() < cfg::kCaptureRecallHp) return true;
    const int bag_after = static_cast<int>(me.gems) + g.gems;
    if (bag_after < cfg::kCaptureRecallBag) return false;
    if (spawn_altar_dist_ < 0) {
        int best = kFar;
        for (auto t : world.my_spawn_tiles) best = std::min<int>(best, world.altar_f.at(world.idx(t)));
        spawn_altar_dist_ = best;
    }
    if (spawn_altar_dist_ >= 40) return false;
    const int da = here_altar();
    if (da >= kFar) return true;
    return spawn_altar_dist_ + dh + 2 < 2 * da;
}

bool recall_safe();

void update_capture_recall() {
    int region = -1;
    if (world.in_bounds(me.pos)) {
        const int code = world.tile_gm[world.idx(me.pos)];
        if (code >= 0 && world.groups[code >> 4].state == GroupState::reward) region = code >> 4;
    }
    if (region != cap_region_) {
        cap_region_ = region;
        cap_arrival_ = region >= 0 ? world.round : -1;
    }
    if (region >= 0)
        for (const auto& e : world.enemies)
            if (world.groups[region].contains(e.pos)) cap_arrival_ = world.round;
    if (cap_recall_group_ < 0) return;
    if (world.groups[cap_recall_group_].state == GroupState::respawning || !me.recalling) {
        cap_recall_group_ = -1;
        return;
    }
    if (world.round >= cap_recall_due_ - 1) {
        try {
            bc::self().cancel_recall();
            me.recalling = false;
        } catch (const std::exception&) {
        }
        cap_recall_group_ = -1;
        cap_arrival_ = world.round;
    }
}

bool capture_step(int gi) {
    auto& g = world.groups[gi];
    if (g.state != GroupState::reward) return false;
    if (g.contains(me.pos)) {
        // Hold position until the capture completes, overlapping a wanted recall with it.
        if (cfg::kCaptureRecall && cap_region_ == gi && cap_arrival_ >= 0 && !me.recalling &&
            world.round + 5 > cap_arrival_ + 5 && recall_safe() && home_wanted_after(g)) {
            try {
                bc::self().recall();
                me.recalling = true;
                cap_recall_group_ = gi;
                cap_recall_due_ = world.round + 5;
            } catch (const std::exception&) {
            }
        }
        return true;
    }
    // kCarryCapture: the capture's gold goes to the team's carry (Varg, else Stellar: splash and area
    // spells turn gold into the most camp damage) when it fights this group close by.
    const int cc_sw = cfg::kCarryCaptureMaxWalk > 0 ? world.spawn_walk_now() : 0;
    if (cfg::kCarryCapture > 0 && (cfg::kCarryCaptureMaxWalk == 0 || (cc_sw >= 0 && cc_sw <= cfg::kCarryCaptureMaxWalk))) {
        // kCarryCapture 3: Cassi and Stellar are both carries (the casters got no gold on the fight
        // maps: v20's elkring Cassi and Stellar had bought nothing by round 300); carries do not
        // yield to each other.
        const bool i_carry = cfg::kCarryCapture == 3 && (me.type == bc::champion_type::cassi || me.type == bc::champion_type::stellar);
        for (const int cs : carry_slots()) {
            if (i_carry || cs < 0 || cs == team.slot || team.claim_of(cs) != gi) continue;
            const std::uint32_t ch = team.handles[static_cast<std::size_t>(cs)];
            for (auto a : world.ally_pos) {
                if (cheb(a, g.center) > g.radius + cfg::kCarryCaptureDist) continue;
                std::uint32_t h = 0;
                if (bc::detail::sdk_champion_at(a.x, a.y, &h) == 0 && h == ch) return false;
            }
        }
    }
    const bool squad = cfg::kSquadSplit && cfg::kSquadRounds > 0 && world.round < cfg::kSquadRounds &&
                       world.spawn_walk_now() >= 0 && world.spawn_walk_now() <= cfg::kSquadMaxWalk;
    const bool split = (cfg::kKiteSplit && gi == kite_project() && kite_capable()) || squad;
    if (!split)
        for (auto a : world.ally_pos)
            if (g.contains(a)) return false; // an ally is capturing it already
    // Cassi & Issac: the stronger farmer (Issac) moves on while Cassi, who claims the
    // same group and is close, takes the capture (and its gold).
    if (cfg::kLinkedCaptureSwap && me.type == bc::champion_type::issac && team.partner_slot >= 0 &&
        team.claim_of(team.partner_slot) == gi && world.enemies.empty()) {
        for (const auto& a : world.allies)
            if (a.type == bc::champion_type::cassi && cheb(a.pos, g.center) <= g.radius + 4) return false;
        for (auto a : world.ally_pos)
            if (cheb(a, g.center) <= g.radius + 4 && cheb(a, me.pos) <= 6) {
                // ally details are only read when needed; look the body up directly
                std::uint32_t h = 0;
                bc::detail::champion_info ci{};
                if (bc::detail::sdk_champion_at(a.x, a.y, &h) == 0 && bc::detail::sdk_champion(h, &ci) == 0 &&
                    static_cast<bc::champion_type>(ci.type) == bc::champion_type::cassi)
                    return false;
            }
    }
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
    // kRallyNeedMin: the bodies the fight needs, counted from one; plan_group starts at the bodies
    // that claim the group, so a far claimant made everyone at the group wait for it (rows: three
    // bodies stood next to a respawned wolf group for seven rounds).
    const Plan p = plan_group(g, cfg::kRallyNeedMin ? 0 : team.claims_on(g.index));
    if (p.need <= 1) { rally_start_ = -1; return false; }
    int near = 0, coming = 0;
    // Walls can make an ally a few tiles away (Chebyshev) many turns away on foot.
    const bool walk = cfg::kRallyWalkEta && world.gfield[g.index].ready();
    for (auto a : world.ally_pos) {
        const int d = walk ? static_cast<int>(world.gfield[g.index].at(world.idx(a))) : cheb(a, g.center) - g.radius;
        if (d <= cfg::kRallyNearDist) ++near;
        else if (d <= cfg::kRallyNearDist + (pvar() == 1 ? 3 : cfg::kRallyEarlyEta)) ++coming;
    }
    LOG("  rally g%d need%d near%d coming%d others%d\n", g.index, p.need, near, coming, team.claims_on(g.index));
    if (1 + near >= p.need) { rally_start_ = -1; return false; }
    // A durable melee body may open the fight while visible helpers are a few turns
    // out, if it can soak the group's damage until they arrive.
    if (me.role.melee && !me.role.linked && 1 + near + coming >= p.need &&
        me.hp - group_live_dps(g) * me.camp_mitigation() * static_cast<float>(pvar() == 1 ? 3 : cfg::kRallyEarlyEta) > me.max_hp * 0.45f) {
        rally_start_ = -1;
        return false;
    }
    // Hold position just outside striking range.
    const int stand = me.range + 1;
    // kRallyTimerOnArrival: the wait for helpers counts from my arrival at the group, not from the
    // turn I chose it (ambush: four bodies gave up on three groups in a row after 15 rounds of
    // walking each, and reached their first camp at round 72).
    bool arrived = true;
    if (cfg::kRallyTimerOnArrival) {
        const int my_d = walk ? static_cast<int>(world.gfield[g.index].at(world.idx(me.pos))) : cheb(me.pos, g.center) - g.radius;
        arrived = my_d <= stand + 1;
        // a new rally: another group, or the first rally turn after doing something else
        if (rally_any_start_ < 0 || rally_any_group_ != g.index || rally_last_round_ < world.round - 1) {
            rally_any_start_ = world.round;
            rally_any_group_ = g.index;
        }
        rally_last_round_ = world.round;
        if (!arrived) rally_start_ = -1;
    }
    if (arrived && rally_start_ < 0) rally_start_ = world.round;
    const bool waited_out = arrived && world.round - rally_start_ > (me.role.melee ? (pvar() == 5 ? 20 : cfg::kRallyMaxWait) : cfg::kRallyMaxWaitCaster);
    const bool walked_out = cfg::kRallyTimerOnArrival && world.round - rally_any_start_ > cfg::kRallyMaxApproach;
    if (waited_out || walked_out) {
        LOG("  rally give up g%d waited%d walked%d\n", g.index, waited_out ? 1 : 0, walked_out ? 1 : 0);
        give_up_until_[g.index] = world.round + cfg::kRallyGiveUpRounds;
        rally_start_ = rally_any_start_ = -1;
        target_ = -1;
        team.claim(-1);
        return true;
    }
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

// Waiting out a respawn long enough to recall, shop / heal / bank and walk back costs
// nothing extra: do it now instead of a dedicated trip later.
bool idle_recall_worth(const Group& g) {
    if (!cfg::kIdleRecall || me.on_spawn || me.recalling) return false;
    if (g.dist_spawn >= kFar) return false;
    const int wait = g.respawn_at - world.round;
    if (wait < 5 + 2 + g.dist_spawn) return false;
    return static_cast<int>(me.gold) >= cfg::kIdleRecallGold || me.hp_frac() < 0.8f || me.gems >= 20;
}

// The best target score this body would have after a recall: standing at home (5
// turns from now) with full health. Computed at most once per round.
float best_home_score() {
    static int memo_round = -1;
    static float memo = 0;
    if (memo_round == world.round) return memo;
    memo_round = world.round;
    memo = 0;
    if (bc::fuel_remaining() < cfg::kRecallHealMinFuel) return memo; // a heavy turn: no heal recall this round
    // Branch and bound: score groups in order of their optimistic bound (the same
    // bound choose_target uses) and stop once no remaining bound can beat the best.
    static std::vector<std::pair<float, int>> order;
    order.clear();
    const float gw = gold_weight();
    for (const auto& g : world.groups) {
        if (g.dist_spawn >= kFar) continue;
        const int d = std::max(0, g.dist_spawn - me.range) + 5;
        const float value = (static_cast<float>(g.gems) + gw * static_cast<float>(g.gold)) * 1.15f;
        order.emplace_back(value / static_cast<float>(d + 6), g.index);
    }
    std::sort(order.begin(), order.end(), [](const std::pair<float, int>& a, const std::pair<float, int>& b) { return a.first > b.first; });
    const float hp0 = me.hp;
    me.hp = me.max_hp;
    float best = 0;
    for (const auto& [bound, gi] : order) {
        if (bound <= best) break;
        if (cfg::kChooseMinFuel > 0 && bc::fuel_remaining() < cfg::kChooseMinFuel) break; // heavy turn: keep the best so far
        const auto& g = world.groups[gi];
        best = std::max(best, score_group(g, false, std::max(0, g.dist_spawn - me.range) + 5));
    }
    me.hp = hp0;
    memo = best;
    return best;
}

// Recall before heading to target t when that is the better way to get there:
// home is clearly closer to it (travel), or low health rules out the good camps
// now and a full-health start from home scores clearly better (heal).
bool recall_first(int t) {
    if (t < 0 || me.on_spawn || me.recalling || me.gems > 0 || capture_ >= 0 || !world.enemies.empty() || !recall_safe()) return false;
    const auto& g = world.groups[t];
    if (g.state == GroupState::reward) return false;
    if (cfg::kRecallTravel && g.dist_spawn < kFar) {
        const int d_now = world.group_dist(g, me.range);
        const int d_home = std::max(0, g.dist_spawn - me.range);
        if (d_now > d_home + 5 + cfg::kRecallTravelSlack) return true;
    }
    if (cfg::kRecallHealHp > 0.0f && me.hp_frac() < cfg::kRecallHealHp) {
        const float s_now = score_group(g, t == target_);
        if (s_now > 0 && best_home_score() > s_now * cfg::kRecallHealGain) return true;
    }
    return false;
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

#if FORGE_BLACKBOX
}  // namespace
extern int g_bb_branch, g_bb_adv, g_bb_danger, g_bb_nearest, g_bb_round;
namespace {
struct BBEntry { int round, act, branch, hp, adv, danger, nearest, x, y, gems; };
BBEntry bb_[6];
int bb_n_ = 0;
void blackbox_record() {
    const bool fresh = g_bb_round == world.round;
    bb_[bb_n_ % 6] = BBEntry{ world.round, act_, fresh ? g_bb_branch : -2, static_cast<int>(me.hp), fresh ? g_bb_adv : -1, fresh ? g_bb_danger : -1,
                              fresh ? g_bb_nearest : -1, me.pos.x, me.pos.y, static_cast<int>(me.gems) };
    ++bb_n_;
}
void blackbox_dump() {
    std::printf("BLACKBOX %s died r%d:", bc::to_string(me.type).c_str(), world.round);
    for (int k = std::max(0, bb_n_ - 6); k < bb_n_; ++k) {
        const auto& e = bb_[k % 6];
        std::printf(" [r%d %s br%d hp%d adv%d dng%d near%d (%d,%d) g%d]", e.round, kActNames[e.act], e.branch, e.hp, e.adv, e.danger, e.nearest, e.x, e.y, e.gems);
    }
    std::printf("\n");
}
#endif

void decide() {
    act_ = A_NOTARGET;
    LOG("r%d %s pos(%d,%d) hp%d/%d gems%u gold%u mv%d at%d ca%d tgt%d cap%d\n", world.round, bc::to_string(me.type).c_str(), me.pos.x, me.pos.y,
        static_cast<int>(me.hp), static_cast<int>(me.max_hp), me.gems, me.gold, me.can_move, me.can_attack, me.can_cast, target_, capture_);
    if (cfg::kCaptureRecall) update_capture_recall();
    // A tribute is not interrupted by damage: abandon it if the damage now being taken
    // would kill us before it completes (the bag would go to the killer).
    if (cfg::kTributeBail && me.submitting && me.damaged && trib_start_ >= 0) {
        const int remaining = std::max(1, trib_start_ + trib_turns_ - world.round);
        const float rate = std::max(0.0f, me.hp_last_dmg);
        if (remaining >= 2 && rate * static_cast<float>(remaining) >= me.hp * 0.9f) {
            try {
                bc::self().cancel_submit_gems();
                me.submitting = false;
                trib_start_ = -1;
            } catch (const std::exception&) {
            }
        }
    }
    if (me.recalling || me.submitting || me.teleporting) { act_ = A_CHANNEL; return; } // channels run on their own

    if (me.on_spawn || me.type == bc::champion_type::tavi) {
        if (me.on_spawn) act_ = A_SPAWN;
        const bool may_buy = me.gold >= 30;
        shop();
        if (may_buy) me.refresh_items();
        me.refresh_basic();
        me.moved = me.cast = me.attacked = false;
        if (me.on_spawn && me.hp < me.max_hp - 0.5f) me.can_move = false; // heal at turn end
    }

    // kArena: fight, else walk at the enemy (the nearest one seen, else their spawn).
    if (cfg::kArena == 1 || cfg::kArena == 2) {
        act_ = A_CHAMPS;
        if (cfg::kArena == 2 && handle_champions()) { opportunistic_actions(); return; }
        if (cfg::kArena == 1 && arena_brawl()) { opportunistic_actions(); return; }
        // The middle of the map first (the team arrives together), then just outside the enemy spawn (bodies cannot enter it).
        vec2 goal{ world.W / 2, world.H / 2 };
        int radius = 1;
        if (cheb(me.pos, goal) <= 2) { goal = world.enemy_spawn_c; radius = 4; }
        int bd = 1 << 20;
        for (const auto& e : world.enemies)
            if (cheb(e.pos, me.pos) < bd) { bd = cheb(e.pos, me.pos); goal = e.pos; radius = me.range; }
        if (me.can_move) step_to(ring(goal, radius), true);
        opportunistic_actions();
        return;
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
    const bool holding_capture = cfg::kCaptureHoldLowHp && cap_region_ >= 0;
    if (!me.on_spawn && !holding_capture && me.hp_frac() < recall_frac) {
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

    // Answer a nearby ally's distress flag (Gemforge 6 / the user's v3): walk towards the
    // nearest visible flagged ally for a few rounds, unless hurt, rich or capturing.
    if (cfg::kDistress && !team_share_on() && !me.on_spawn && cap_region_ < 0 && me.hp_frac() >= cfg::kDistressMinHp &&
        me.gems < static_cast<std::uint32_t>(cfg::kRichGems)) {
        static int respond_slot = -1, respond_since = -1;
        int ds = -1, best = cfg::kDistressRange + 1;
        vec2 where{};
        for (const auto& a : world.allies) {
            if (a.recalling || a.submitting) continue;
            for (int i = 0; i < team.bodies && i < cfg::kMaxBodies; ++i) {
                if (i == team.slot || !(team.mem[i] & 0x80) || a.handle != team.handles[static_cast<std::size_t>(i)]) continue;
                const int d = cheb(a.pos, me.pos);
                bool better_helper = false;
                if (cfg::kOneResponder) {
                    // Leave the call to a closer healthy, undistressed ally (Gemforge 7).
                    for (const auto& h : world.allies) {
                        if (h.handle == a.handle || h.recalling || h.submitting || h.teleporting || h.hp < h.max_hp * cfg::kDistressMinHp) continue;
                        bool distressed = false;
                        for (int j = 0; j < team.bodies && j < cfg::kMaxBodies; ++j)
                            if (h.handle == team.handles[static_cast<std::size_t>(j)] && (team.mem[j] & 0x80)) distressed = true;
                        if (distressed) continue;
                        const int hd = cheb(h.pos, a.pos);
                        if (hd <= cfg::kDistressRange && (hd < d || (hd == d && h.handle < me.handle))) better_helper = true;
                    }
                }
                if (!better_helper && d > 2 && d < best) { best = d; ds = i; where = a.pos; }
            }
        }
        if (ds < 0 || ds != respond_slot) { respond_slot = ds; respond_since = world.round; }
        if (ds >= 0 && world.round - respond_since < cfg::kDistressRounds && step_to(ring(where, 2), true)) {
            act_ = A_CHAMPS;
            team.claim(-1);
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
    int t = choose_target();
    bool following = false;
    const bool mono_squad = cfg::kSquadMonoRounds > 0 && world.round < cfg::kSquadMonoRounds && dplan.monolith_race;
    if ((cfg::kSquadRounds > 0 && world.round < cfg::kSquadRounds) || mono_squad) {
        const int sw = world.spawn_walk_now();
        if (mono_squad || (sw >= 0 && sw <= cfg::kSquadMaxWalk)) {
            const int lead = team.squad_leader();
            if (lead >= 0 && lead != team.slot) {
                const int L = team.claim_of(lead);
                if (L >= 0 && L < static_cast<int>(world.groups.size()) && give_up_until_[L] <= world.round &&
                    !world.groups[L].members.empty()) {
                    t = L;
                    following = true;
                }
            }
        }
    }
    // kCassiFollow: Cassi (700 HP, and Issac dies with her) farms the group Issac claims, so the pair
    // meets enemies together (ladder: Cassi caught alone by 4-5 enemies, Issac at full HP elsewhere).
    if (cfg::kCassiFollow && me.type == bc::champion_type::cassi && team.partner_slot >= 0 && !following) {
        const int L = team.claim_of(team.partner_slot);
        if (L >= 0 && L < static_cast<int>(world.groups.size()) && give_up_until_[L] <= world.round && !world.groups[L].members.empty()) {
            t = L;
            following = true;
        }
    }
    if (kite_project() >= 0 && kite_capable()) {
        const auto st = world.groups[kite_project()].state;
        if (st == GroupState::alive || st == GroupState::reward) { t = kite_project(); following = false; }
    }
    PROF_END(3, "choose");
    LOG("  target %d d=%d camps=%zu", t, t >= 0 ? world.dist_to_group(t) : -1, world.camps.size());
    for ([[maybe_unused]] const auto& cv : world.camps) LOG(" [g%d m%d (%d,%d) %d]", cv.group, cv.member, cv.pos.x, cv.pos.y, static_cast<int>(cv.hp));
    LOG("\n");
    if (low_hp_farm && t >= 0 && !world.groups[t].harmless && world.groups[t].state != GroupState::reward) {
        team.claim(-1);
        target_ = -1;
        do_recall();
        opportunistic_actions();
        return;
    }
    if ((cfg::kRecallTravel || cfg::kRecallHealHp > 0.0f) && recall_first(t)) {
        LOG("  recall first for %d\n", t);
        act_ = A_RECALL_FIRST;
        team.claim(-1);
        target_ = -1;
        do_recall();
        opportunistic_actions();
        return;
    }
    if (t != target_) rally_start_ = front_wait_start_ = -1;
    target_ = t;
    team.claim(following ? -1 : t);
    if (t >= 0) {
        auto& g = world.groups[t];
        if (g.state == GroupState::reward) {
            act_ = A_REWARD;
            capture_ = t;
            capture_step(t);
        } else if (g.state == GroupState::respawning && world.group_visible(g)) {
            act_ = A_RESPAWN;
            if (idle_recall_worth(g) && recall_safe()) {
                team.claim(-1);
                target_ = -1;
                do_recall();
            } else {
                wait_for_respawn(g);
            }
        } else if (rally(g)) {
            act_ = A_RALLY; // waiting next to an untouched dangerous group for helpers
        } else {
            act_ = A_FIGHT;
            PROF_BEGIN(4);
            if (fight_camps(t, plan_group(g, cfg::kRallyNeedMin ? 0 : team.claims_on(t)).need)) {
                // Waiting for a melee front line: give up on the camp if none comes.
                if (front_wait_start_ < 0) front_wait_start_ = world.round;
                if (world.round - front_wait_start_ > cfg::kRallyMaxWaitCaster) {
                    give_up_until_[t] = world.round + cfg::kRallyGiveUpRounds;
                    front_wait_start_ = -1;
                    target_ = -1;
                    team.claim(-1);
                }
            } else {
                front_wait_start_ = -1;
            }
            // Gemforge 15: a melee body may still have its step after the final kill.
            const bool fast_capture = cfg::kFastCapture ||
                (cfg::kFastCaptureTeamSize > 0 && dplan.team_size == cfg::kFastCaptureTeamSize);
            if (fast_capture && me.can_move && !me.moved && world.enemies.empty()) {
                std::uint32_t state = 0;
                if (bc::detail::sdk_camp_group_state(g.handle, &state) == 0 && state == 2) {
                    g.state = GroupState::reward;
                    for (std::size_t k = 0; k < g.members.size(); ++k) {
                        g.hp[k] = 0;
                        const auto p = g.members[k].pos;
                        world.camp_tiles.set(p, false);
                        if (!world.champ_tiles.is_set(p) && !world.static_block.is_set(p)) {
                            world.dyn_block.set(p, false);
                            const int n = world.idx(p);
                            world.occb[static_cast<std::size_t>(n) >> 3] &= static_cast<std::uint8_t>(~(1u << (n & 7)));
                        }
                    }
                    capture_ = t;
                    capture_step(t);
                }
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
    if (fresh && (cfg::kPartnerBonusCassi != 1.0f || cfg::kPartnerBonusIssac != 1.0f || cfg::kLinkedCaptureSwap || cfg::kCassiFollow)) team.find_partner();
    // Building the map caches can eat most of the first turn's fuel on big maps:
    // rather than overrun (the turn would be suspended mid-decision), sit this one out.
    // The draft's plan is read now when the first turn has fuel to spare, else at the end of a
    // turn: on ambush the first turn has only ~70,450 left here, just above the gate, and
    // reading the plan first would make every champion sit that turn out.
    static bool plan_read = false;
    if (fresh && (cfg::kSquadRounds > 0 || cfg::kSquadMonoRounds > 0)) team.read_types();
    if (fresh) {
        const auto left = bc::fuel_remaining();
        if (left >= cfg::kFirstTurnMinFuel + 20000) { read_draft_plan(); plan_read = true; }
        if (left < cfg::kFirstTurnMinFuel) return;
    }
    // Hybrid: hash the map (per-map rules) and report it with the bot version once.
    static bool id_sent = false;
    if (!fresh && !id_sent) {
        id_sent = true;
        world.compute_map_id();
        apply_map_overrides();
        std::printf("T|%d|%s|mapid|id=%u ver=%d key=%08x side=%d seed=%u\n", world.round, bc::to_string(me.type).c_str(), world.map_id,
                    cfg::kBotVersion, map_key(), map_side(), run_seed());
    }

    if (cfg::kArena) {
        static bool arena_alive = true;
        static int arena_deaths = 0;
        if (!me.alive && arena_alive) ++arena_deaths;
        arena_alive = me.alive;
        if (world.round == (cfg::kArena == 3 ? cfg::kArenaGameReport : cfg::kArenaReport))
            std::printf("T|%d|%s|arena|hp=%d max=%d alive=%d deaths=%d sub=%d gems=%u\n", world.round, bc::to_string(me.type).c_str(), static_cast<int>(me.hp),
                        static_cast<int>(me.max_hp), me.alive ? 1 : 0, arena_deaths, our_score(), me.alive ? me.gems : 0u);
    }
#if FORGE_BLACKBOX
    {
        static bool was_alive = true;
        if (!me.alive && was_alive) blackbox_dump();
        was_alive = me.alive;
    }
#endif
    if (!me.alive) {
        ++act_count_[A_DEAD][2];
        team.read();
        if (cfg::kTeamGems && !team_share_on()) team.report_gems(0); // a dead body carries nothing (its gems went to the killer)
        team.distress = false;
        team.claim(-1);
        target_ = capture_ = -1;
        shop();
        world.compute_fields(30000);
        if (!plan_read) { read_draft_plan(); plan_read = true; }
        return;
    }

    PROF_BEGIN(0);
    team.read();
    if (cfg::kTeamGems && !team_share_on()) team.report_gems(static_cast<int>(me.gems));
    if (team.distress) team.set_distress(false);
    world.observe();
    PROF_END(0, "observe");
    if (!cfg::kTeamGems && !world.enemies.empty()) team.report_enemy(world.enemies.front().pos);

    PROF_BEGIN(1);
    decide();
    PROF_END(1, "decide");
    if (cfg::kStallGuard) {
        // Attack range does not guarantee sight through bushes / walls: after three
        // truly idle farming turns on one spot next to an unseen live target, skip it.
        static int stalled_group = -1, stalled_turns = 0;
        static vec2 stalled_pos{ -1, -1 };
        bool unseen = target_ >= 0 && world.groups[target_].state == GroupState::alive;
        for (const auto& c : world.camps) if (c.group == target_) unseen = false;
        const bool blocked = act_ == A_FIGHT && unseen && !me.moved && !me.attacked && !me.cast && !me.recalling && !me.submitting;
        if (blocked && target_ == stalled_group && me.pos == stalled_pos) ++stalled_turns;
        else stalled_turns = blocked ? 1 : 0;
        stalled_group = target_;
        stalled_pos = me.pos;
        if (stalled_turns >= 3) {
            give_up_until_[target_] = world.round + 15;
            target_ = -1;
            team.claim(-1);
            stalled_turns = 0;
        }
    }
    if (cfg::kUrgencyPriority) {
        // Next round: a tribute about to finish resolves first, then endangered bodies
        // escape first, then melee bodies (Gemforge 8's urgency order).
        int priority = me.role.melee ? 10 : 0;
        if (me.hp_frac() < 0.45f) priority = 100;
        try {
            if (me.submitting && bc::self().remaining_channel_time() <= 1) priority = 200;
            static int last_priority = -999;
            if (priority != last_priority) {
                bc::self().set_priority(priority);
                last_priority = priority;
            }
        } catch (const std::exception&) {
        }
    }
    if (cfg::kPriorityRule) {
        // kPriorityRule: the team's turn order next round (1 melee first, 2 ranged first, 3 a ready stun first).
        int priority = 0;
        if (cfg::kPriorityRule == 1) priority = me.role.melee ? 10 : 0;
        else if (cfg::kPriorityRule == 2) priority = me.role.melee ? 0 : 10;
        else if (const Ability* cc = me.find(bc::ability_kind::cc); cc && cc->ready) priority = 10;
        static int last_rule_priority = -999;
        if (priority != last_rule_priority) {
            try { bc::self().set_priority(priority); last_rule_priority = priority; } catch (const std::exception&) {}
        }
    }
    ++act_count_[act_][me.attacked ? 0 : (me.moved ? 1 : 2)];
    LOG("  act %s tgt%d atk%d mv%d\n", kActNames[act_], target_, me.attacked ? 1 : 0, me.moved ? 1 : 0);
#if FORGE_BLACKBOX
    blackbox_record();
#endif

    if (cfg::kWards) place_ward();

    // Spend spare fuel building distance fields for camp groups not yet mapped.
    PROF_BEGIN(2);
    world.compute_fields(world.round <= 1 ? 40000 : 30000);
    PROF_END(2, "fields");
    if (!plan_read) { read_draft_plan(); plan_read = true; }
}

extern unsigned g_fight_branch[8];
void activity_report() {
    std::printf("ACTREPORT %s fight branches: kill %u danger %u engage %u backoff %u rich %u channeler %u poke %u leavepoke %u\n", bc::to_string(me.type).c_str(),
                g_fight_branch[0], g_fight_branch[1], g_fight_branch[2], g_fight_branch[3], g_fight_branch[4], g_fight_branch[5], g_fight_branch[6], g_fight_branch[7]);
    unsigned total = 0;
    for (auto& a : act_count_) total += a[0] + a[1] + a[2];
    if (!total) return;
    for (int i = 0; i < A_N; ++i) {
        const unsigned n = act_count_[i][0] + act_count_[i][1] + act_count_[i][2];
        if (n) std::printf("ACT %-12s %5u (%2u%%)  atk %u move %u stay %u\n", kActNames[i], n, 100 * n / total, act_count_[i][0], act_count_[i][1], act_count_[i][2]);
    }
}

int kite_project_group() { return kite_project(); }

std::uint32_t layout_key() { return map_key(); }
bool known_layout() {
    const std::uint32_t key = map_key();
    for (const auto k : cfg::kKnownLayouts)
        if (k == key) return true;
    return false;
}

// kTeamFight: the team fight layer runs on this map (kTeamFightMaps, by layout key).
bool team_fight_on() {
    static int v = -1;
    if (v >= 0) return v != 0;
    if (!cfg::kTeamFight) { v = 0; return false; }
    if (cfg::kMapAgnostic) { v = cfg::kAgnTeamFight ? 1 : 0; return v != 0; }  // every map (the table leaves out only maps without contact)
    if (world.groups.empty()) return false; // not known yet: do not cache
    v = 0;
    const std::uint32_t key = map_key();
    for (const auto k : cfg::kTeamFightMaps)
        if (k == key) { v = 1; break; }
    return v != 0;
}

bool sim_skip_map() {
    static int v = -1;
    if (v >= 0) return v != 0;
    if (world.groups.empty()) return false;
    v = 0;
    if (cfg::kMapAgnostic) return false;
    const std::uint32_t key = map_key();
    for (const auto k : cfg::kSimSkipMaps)
        if (k == key) v = 1;
    return v != 0;
}

bool team_share_on() {
    if (!cfg::kTeamShare || !team_fight_on()) return false;
    static int v = -1;
    if (v >= 0) return v != 0;
    v = 1;
    if (cfg::kMapAgnostic) return true;
    const std::uint32_t key = map_key();
    for (const auto k : cfg::kTeamShareSkipMaps)
        if (k == key) v = 0;
    return v != 0;
}

// kDisengage: this map keeps bodies away from enemies they backed off from (kDisengageMaps, by layout key).
bool disengage_map() {
    static int v = -1;
    if (v >= 0) return v != 0;
    if (!cfg::kDisengage || cfg::kMapAgnostic) { v = 0; return false; }
    if (world.groups.empty()) return false;
    v = 0;
    const std::uint32_t key = map_key();
    for (const auto k : cfg::kDisengageMaps)
        if (k == key) { v = 1; break; }
    return v != 0;
}

// kFightBuildMapTable: the ladder (fight) build plan applies on this map whatever the spawn walk.
bool fight_build_map() {
    static int v = -1;
    if (v >= 0) return v != 0;
    if (!cfg::kFightBuildMapTable || cfg::kMapAgnostic) { v = 0; return false; }
    if (world.groups.empty()) return false; // not known yet: do not cache
    v = 0;
    const std::uint32_t key = map_key();
    for (const auto k : cfg::kFightBuildMaps)
        if (k == key) { v = 1; break; }
    LOG("FIGHTBUILD %08x %d\n", key, v);
    return v != 0;
}

// kKiteMapTable: this map's kiting threshold for ranged bodies (0 = not listed).
float kite_map_dps() {
    static float v = -1.0f;
    if (v >= 0.0f) return v;
    if (cfg::kMapAgnostic) {
        if (cfg::kAgnKiteDps <= 0.0f) return v = 0.0f;
        if (cfg::kAgnKiteWalk > 0) {
            const int w = world.spawn_walk_now();
            if (w >= 0 && w <= cfg::kAgnKiteWalk) return v = 0.0f;
        }
        return v = cfg::kAgnKiteDps;
    }
    if (!cfg::kKiteMapTable) return v = 0.0f;
    if (world.groups.empty()) return 0.0f; // not known yet: do not cache
    v = 0.0f;
    {
        const std::uint32_t key = map_key();
        for (const auto& e : cfg::kKiteMaps)
            if (e.key == key) { v = e.min_dps; break; }
        LOG("KITEMAP %08x min_dps %.0f\n", key, v);
    }
    return v;
}
