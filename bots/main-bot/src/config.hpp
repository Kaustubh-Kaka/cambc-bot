#pragma once
// Tunable knobs in one place. tools/ will later generate params_gen.hpp to override these.
#include <cambc.h>
#include <array>
#include <cstdint>

namespace cfg {

// Frozen version this code becomes (logged on the mapid line so platform games can be attributed).
inline constexpr int bot_version = 15;

// Draft preference, best first. Data (67 starter-level games): bruisers lead on gems/game and
// gems/death; Cassi & Issac's linked death doubles downtime. deck_gen.hpp (written by tools/)
// overrides it for roster experiments.
#if __has_include("deck_gen.hpp")
#include "deck_gen.hpp"              // defines: inline constexpr std::array deck{...};
#else
inline constexpr std::array deck{
    cambc::champion_draft::varg, cambc::champion_draft::ryth, cambc::champion_draft::ren,
    cambc::champion_draft::marcella, cambc::champion_draft::vendetta, cambc::champion_draft::stellar,
};
#endif
// Picks for 3-champion maps (packs, collision, expanse), where only the first three of a deck
// play. deck3_gen.hpp overrides it; by default it is the main deck.
#if __has_include("deck3_gen.hpp")
#include "deck3_gen.hpp"             // defines: inline constexpr std::array deck3{...};
#else
inline constexpr auto deck3 = deck;
#endif

// Shard purchase orders (one family of five shards at a time; five matching shards combine
// into an emblem automatically). Params::build_variant selects one; the last family repeats.
using Build = std::array<cambc::item_type, 3>;
inline const std::array<Build, 17> builds{{
    // 0: Jungle (-30% camp damage) -> Monster (+10% camp damage) -> Power
    {cambc::item_type::jungle_shard_of_strength, cambc::item_type::monster_shard_of_strength,
     cambc::item_type::power_shard_of_strength},
    // 1: Jungle -> Power -> Monster
    {cambc::item_type::jungle_shard_of_strength, cambc::item_type::power_shard_of_strength,
     cambc::item_type::monster_shard_of_strength},
    // 2: Power first (raw damage), then Jungle, then Monster
    {cambc::item_type::power_shard_of_strength, cambc::item_type::jungle_shard_of_strength,
     cambc::item_type::monster_shard_of_strength},
    // 3: Jungle on health (survival) -> Power -> Monster
    {cambc::item_type::jungle_shard_of_health, cambc::item_type::power_shard_of_strength,
     cambc::item_type::monster_shard_of_strength},
    // 4: Jungle -> Durability on health (-10% damage taken, +HP: PvP-heavy platform comps) -> Power
    {cambc::item_type::jungle_shard_of_strength, cambc::item_type::durability_shard_of_health,
     cambc::item_type::power_shard_of_strength},
    // 5: Jungle -> Power on health -> Monster
    {cambc::item_type::jungle_shard_of_strength, cambc::item_type::power_shard_of_health,
     cambc::item_type::monster_shard_of_strength},
    // 6: Durability on health first -> Jungle -> Power
    {cambc::item_type::durability_shard_of_health, cambc::item_type::jungle_shard_of_strength,
     cambc::item_type::power_shard_of_strength},
    // 7: all health: Jungle -> Durability -> Power
    {cambc::item_type::jungle_shard_of_health, cambc::item_type::durability_shard_of_health,
     cambc::item_type::power_shard_of_health},
    // 8: Jungle -> Durability on health -> Power on health
    {cambc::item_type::jungle_shard_of_strength, cambc::item_type::durability_shard_of_health,
     cambc::item_type::power_shard_of_health},
    // 9: Jungle on health -> Durability on health -> Power on strength
    {cambc::item_type::jungle_shard_of_health, cambc::item_type::durability_shard_of_health,
     cambc::item_type::power_shard_of_strength},
    // 10-13: damage first, the platform meta (Power counts as 6 extra shards). With Params::stat_retarget
    // the *_of_strength items become *_of_focus for champions whose abilities make Focus the better stat.
    // 10: Power -> Monster -> Jungle
    {cambc::item_type::power_shard_of_strength, cambc::item_type::monster_shard_of_strength,
     cambc::item_type::jungle_shard_of_strength},
    // 11: Monster -> Power -> Jungle
    {cambc::item_type::monster_shard_of_strength, cambc::item_type::power_shard_of_strength,
     cambc::item_type::jungle_shard_of_strength},
    // 12: Jungle -> Power -> Monster (8's survivable opening, then damage)
    {cambc::item_type::jungle_shard_of_strength, cambc::item_type::power_shard_of_strength,
     cambc::item_type::durability_shard_of_health},
    // 13: Power -> Jungle on health -> Monster
    {cambc::item_type::power_shard_of_strength, cambc::item_type::jungle_shard_of_health,
     cambc::item_type::monster_shard_of_strength},
    // 14-16 (8h): what every top-6 platform team buys (larp/cambc ladder traces, 2026-10-17): a Health emblem by round
    // 100-250, then Power emblems of the main stat forever.
    // 14: Durability on health -> Power (repeats)
    {cambc::item_type::durability_shard_of_health, cambc::item_type::power_shard_of_strength,
     cambc::item_type::power_shard_of_strength},
    // 15: Jungle -> Durability on health -> Power (repeats)
    {cambc::item_type::jungle_shard_of_strength, cambc::item_type::durability_shard_of_health,
     cambc::item_type::power_shard_of_strength},
    // 16: Bruiser on health -> Durability on health -> Power (repeats)
    {cambc::item_type::bruiser_shard_of_health, cambc::item_type::durability_shard_of_health,
     cambc::item_type::power_shard_of_strength},
}};
inline constexpr int shards_per_family = 5;

// Every tunable number. tools/train_es.py writes params_gen.hpp to override the defaults.
struct Params {
    float gold_weight = 0.25f;       // value of 1 gold relative to 1 gem in target scoring
    float gold_floor = 0.05f;        // last-resort gold value on gem-scarce maps (gold camps buy shards)
    float gold_scarce_frac = 0.4f;   // gem-scarce: fewer than this fraction of camp groups carry gems
    int shop_trip_gold = 300;        // go home to shop with an empty bag and at least this much gold (0 = off)
    int shop_merge = 0;              // 1: shop trips only when also hurt (HP < shop_merge_hp) or the purse is 2x shop_trip_gold
    float shop_merge_hp = 0.85f;
    int shop_anywhere = 1;           // 1: try to shop every turn (only Tavi's passive allows it away from spawn)
    // Dash (Issac, Vesper Vale, Vendetta, Ren: ground, up to 2 tiles, may cross holes, 8-turn cooldown).
    int dash_escape = 1;             // 1: dash toward spawn when fleeing, disengaging or retreating hurt
    int flee_strike = 0;             // 1: after a retreat step (flee, disengage, rl retreat), attack/cast at the nearest enemy
    int dash_chase = 1;              // 1: dash at a hunted carrier that is out of reach
    int dash_travel = 1;             // 1: dash along long walks while no enemy is in sight
    int dash_travel_min = 6;         // ...only when the destination is at least this far
    int heal_allies = 1;             // 1: Willow heals the most injured ally in range (heal >= 70% used)
    // Map plan from the draft (plan.hpp). ward_mode 2 = ward the plan's gank-path spots when in range.
    int plan_opening = 1;            // 1: first target = the draft's opening assignment (pairs as co-op)
    int plan_table = 1;              // 1: at spawn, score groups by the draft's path distances (no field yet)
    float contest_penalty = 0.0f;    // score x (1 - this) for groups nearer the enemy spawn than ours
    int contest_margin = 0;          // ...counted as contested when de + margin < da
    int trip_cal = 0;                // 1: learned trip multiplier (contest depth curve + enemies near the group) replaces contest_penalty;
                                     // 2: contest curve only, 3: enemies near the group only (contest_penalty kept)
    float safety_frac = 0.30f;       // HP fraction that must remain after a simulated clear
    float retreat_frac = 0.20f;      // mid-fight: pull out when HP falls below this
    float recall_frac = 0.45f;       // with no safe target, recall below this HP fraction
    int recall_quiet = 0;            // no recall within this many rounds of seeing an enemy (walk home instead; 0 = off)
    float heal_frac = 0.90f;         // stay on spawn until healed to this fraction
    int bag_cap = 40;                // bank gems once carrying this many
    int bag_cap_safe = 0;            // > 0: bank threshold while no enemy seen for safe_rounds (platform winners bank ~2x bigger bags)
    int safe_rounds = 30;
    int bag_threat = 0;              // > 0: bank now when an enemy is in sight (threat_radius + 3) and we carry this many
    int bank_steps = 0;              // 1: also bank 40 gems within 10 steps of an altar, 60 within 20, 100 within 35, any bag of 110
    int bank_detour = 12;            // bank any bag if an altar is within this many steps
    int capture_turns = 5;           // capture timer (constants::capture_time)
    float sim_dmg_fudge = 1.15f;     // inflate estimated damage taken
    float pack_discount = 1.0f;      // estimate weight of the 2nd+ damaging monster in a group (1 = off)
    float coop_bonus = 1.5f;         // score multiplier for answering a teammate's help call
    int party_max = 0;               // co-op: no joining a group already claimed by this many bodies (0 = off; 200+ gems exempt)
    int aoe_aim = 0;                 // 1: splash/AoE champions hit the camp monster with the most live neighbours
    int respawn_wait = 0;            // > 0: respawning groups back within this many rounds of our arrival are targets (wait counted)
    int cap_recall = 0;              // 1: recall during a capture when hurt (capture-overlap recall), cancelled if the reward is pending
    float cap_recall_hp = 0.9f;      // ...below this HP fraction
    int capture_one = 0;             // 1: one body captures a cleared group (rewards split among those present), the rest move on
    int help_claims = 0;             // 1: co-op estimates count bodies claimed on the group (join) or the team (request), not allies in vision
    int coop_split = 0;              // 1: joining a group (not monolith/200+) counts its gems split among the bodies on it
    int big_rally = 0;               // gem-scarce maps: score 200+ gem groups as whole-team clears in pass 0 (help call)
    int avoid_mid = 0;               // skip non-monolith groups within this Chebyshev radius of the map centre (0 = off; per-map)
    int ci_pair = 0;                 // Cassi follows Issac: same target, never more than 3 tiles apart
    float fight_ratio = 0.8f;        // engage an enemy champion if our HP >= ratio * theirs
    float flee_frac = 0.5f;          // when losing a fight, flee below this HP fraction
    int build_variant = 0;           // index into builds
    int build_force = -1;            // >= 0: use this build on every map (overrides the map table)
    int focus_cc = 0;                // 1: Tavi and Ren also buy Focus (stun nukes; every top platform team builds them Focus)
    int stat_retarget = 0;           // 1: strength items -> focus items for Focus-main champions (champ::focus_main)
    int threat_radius = 5;           // allies/enemies within this many tiles count toward local strength
    float disengage_ratio = 0.0f;    // leave when ally HP nearby < ratio * enemy HP nearby (0 = off)
    int disengage_min_dist = 4;      // ...but only while the nearest such enemy is at least this far
    // Adaptive aggression (adapt = 1): each turn, count ally deaths in PvP (an enemy within 5 of the body) over the
    // last adapt_window rounds. >= adapt_hi: fight mode (stand_reach 4, spawn_wait 6, base fight_ratio); none: farm
    // mode (fight_ratio adapt_farm_ratio: only clearly winning fights, otherwise keep farming); else the base params.
    // Focus fire (focus_fire = 1): every champion picks the same enemy from shared vision, the best value per turn of
    // killing: (kills x focus_kill_gems + carried gems) / (HP / our bodies within 4 of it). A Cassi or Issac body with
    // a live partner is 2 kills and both bags (either death kills both). Out of attack range but within 4: approach it
    // when the fight is taken.
    // Learned fight policy (rl_fight = 1, needs rl_gen.hpp from tools/rl_fight.py export): with an enemy champion within 4,
    // an MLP trained offline on both teams' platform replays predicts P(die), P(kill) over 12 rounds for approach / hold /
    // retreat; we take the action with the best expected gem swing. Replaces stand/disengage/flee/engage rules there.
    int rl_fight = 0;                // 1: the policy picks all 3 actions; 2: only approach / retreat (hold = the rules below)
    // Learned macro policy (rl_macro, needs rl_macro_gen.hpp from tools/rl_macro.py distill + export): outside fights and
    // off spawn, a classifier distilled from a batch-constrained Q model (both teams' replays, return = gems tributed +
    // 0.9 x bag kept over 80 rounds) picks farm / go home / bank now.
    int rl_macro = 0;                // 1: the policy replaces the recall and bag-cap rules; 2: it can only add recalls and banks;
                                     // 3: it can only add banks
    int focus_fire = 0;
    // Kiting (kite = 1, ranged champions): camps hit the nearest champion within 3 and never chase, so from a tile 3 from
    // the end of a wolf line the other wolves (4+ away) cannot hit. On groups where every damaging monster has such a
    // tile: estimate one monster at a time (solo-safe, no help call) and fight from those tiles.
    int kite = 0;
    float focus_kill_gems = 30.0f;   // a kill (50g + the enemy out for 60 rounds) in gem terms
    int focus_approach = 1;          // step in to the shared target: 0 never, 1 always (v17: collision 4 -> 1, Issac dived and the
                                     // pair died), 2 only non-C&I bodies and only with 2+ of us within 4 of the target
    int adapt = 0;
    int adapt_window = 150;
    int adapt_hi = 2;
    float adapt_farm_ratio = 0.0f;       // farm mode off: ignoring passing enemies lost (r15 pool: 197-207 vs 259); fight mode alone 258
    int adapt_stand = 2;             // fight mode's stand_reach (pool v4: stand 2 251, 3 241, 4 185 vs 245)
    int spawn_wait = 0;              // > 0: on spawn, hold while visible enemies within this many tiles outnumber us there (max 40 rounds)
    int stand_reach = 0;             // > 0: an enemy champion within this many tiles: fight it (approach + strike), never flee/disengage
    int join_radius = 0;             // walk to an enemy within this range that is fighting an ally (0 = off)
    float join_ratio = 1.0f;         // ...if ally HP >= ratio * enemy HP around it
    int place_locks = 1;             // 1: buy an altar lock at spawn and lock unlocked altars within 2 (ours stay usable)
    // Score awareness, carrier hunting, wards (2026-10-15; all off by default).
    int endgame_bank = 0;            // 1: if our score + bag reaches 1000, tribute now (the channel ignores damage)
    int hunt_bag = 0;                // chase a visible enemy carrying at least this many gems (0 = off); a kill takes bag + 50g
    int hunt_radius = 6;             // ...within this range
    float hunt_hp = 0.5f;            // ...while our HP fraction is at least this
    float hunt_share = 0.55f;        // ...and our share of local strength (hp x dmg) around the prey is at least this
    int endgame_guard = 0;           // 1: an enemy whose bag would win them the game is hunted/fought with relaxed limits
    int ward_mode = 0;               // 1: keep our ward up to 2 tiles toward the enemy spawn (early warning)
    int ward_every = 2;              // ...re-placed every this many turns
    // Camp-group state (2026-10-17, off by default).
    int state_peek = 0;              // 1: read a group's state as soon as one spawn tile is in view (drop respawning targets early)
    // Re-score the target while walking (on since v13: retarget_gain 1.5).
    float retarget_gain = 0.0f;      // > 0: while walking, re-score every retarget_every rounds; switch if the best beats the target by this factor
    int retarget_every = 5;
    // Shared empty group: shared-memory bytes 6-7 = (group + 1) << 9 | (respawn end round / 8); 0 = none.
    // (bytes 0..5 are per-champion claims; Cassi & Issac make six bodies)
    int share_empty = 0;             // 1: broadcast the latest respawning group we saw; teammates skip it
};

namespace gen {
#if __has_include("params_gen.hpp")
#include "params_gen.hpp"            // defines: inline constexpr Params P = ...;
#else
inline constexpr Params P{};
#endif
}  // namespace gen

// Live parameters: the generated defaults, then the per-map overrides once the map is known (select_map).
inline Params P = gen::P;

// Per-map overrides (tools/map_tune.py writes map_table_gen.hpp). id = mapcache::Cache::id().
struct MapEntry {
    std::uint32_t id;
    void (*apply)(Params&);                      // parameter overrides for this map
    std::array<cambc::champion_draft, 5> deck;   // draft preference on this map (deck_n entries used)
    int deck_n;
};
#if __has_include("map_table_gen.hpp")
#include "map_table_gen.hpp"         // defines: inline constexpr MapEntry map_table[] = {...};
#else
inline constexpr MapEntry map_table[] = {{0u, nullptr, {}, 0}};
#endif

inline const MapEntry* map_entry(std::uint32_t id) {
    for (const auto& e : map_table)
        if (e.id == id && e.id != 0u) return &e;
    return nullptr;
}

inline void select_map(std::uint32_t id) {
    if (const auto* e = map_entry(id); e && e->apply) e->apply(P);
}

inline const Build& build() {
    return builds[std::size_t(P.build_force >= 0 ? P.build_force : P.build_variant) % builds.size()];
}

} // namespace cfg
