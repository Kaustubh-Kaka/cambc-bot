#pragma once
// Tunable knobs in one place. tools/ will later generate params_gen.hpp to override these.
#include <cambc.h>
#include <array>
#include <cstdint>

namespace cfg {

// Frozen version this code becomes (logged on the mapid line so platform games can be attributed).
inline constexpr int bot_version = 14;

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
inline const std::array<Build, 14> builds{{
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
    int dash_chase = 1;              // 1: dash at a hunted carrier that is out of reach
    int dash_travel = 1;             // 1: dash along long walks while no enemy is in sight
    int dash_travel_min = 6;         // ...only when the destination is at least this far
    int heal_allies = 1;             // 1: Willow heals the most injured ally in range (heal >= 70% used)
    // Map plan from the draft (plan.hpp). ward_mode 2 = ward the plan's gank-path spots when in range.
    int plan_opening = 1;            // 1: first target = the draft's opening assignment (pairs as co-op)
    int plan_table = 1;              // 1: at spawn, score groups by the draft's path distances (no field yet)
    float contest_penalty = 0.0f;    // score x (1 - this) for groups nearer the enemy spawn than ours
    int contest_margin = 0;          // ...counted as contested when de + margin < da
    float safety_frac = 0.30f;       // HP fraction that must remain after a simulated clear
    float retreat_frac = 0.20f;      // mid-fight: pull out when HP falls below this
    float recall_frac = 0.45f;       // with no safe target, recall below this HP fraction
    float recall_safe = 0.0f;        // > 0: recall threshold while no enemy was seen for safe_rounds (v14 recalled after almost every clear)
    float heal_frac = 0.90f;         // stay on spawn until healed to this fraction
    int bag_cap = 40;                // bank gems once carrying this many
    int buddy = 0;                   // 1: Cassi follows Issac's target; 2: also pair the other champions (follower adopts leader's target)
    int prio_mode = 0;               // set_priority: 1 bag size first, 2 enemy-near then bag, 3 enemy-near lowest HP first
    int bag_cap_safe = 0;            // > 0: bank threshold while no enemy seen for safe_rounds (platform winners bank ~2x bigger bags)
    int safe_rounds = 30;
    int bag_threat = 0;              // > 0: bank now when an enemy is in sight (threat_radius + 3) and we carry this many
    int bank_detour = 12;            // bank any bag if an altar is within this many steps
    int capture_turns = 5;           // capture timer (constants::capture_time)
    float sim_dmg_fudge = 1.15f;     // inflate estimated damage taken
    float pack_discount = 1.0f;      // estimate weight of the 2nd+ damaging monster in a group (1 = off)
    float coop_bonus = 1.5f;         // score multiplier for answering a teammate's help call
    float fight_ratio = 0.8f;        // engage an enemy champion if our HP >= ratio * theirs
    float flee_frac = 0.5f;          // when losing a fight, flee below this HP fraction
    int build_variant = 0;           // index into builds
    int build_force = -1;            // >= 0: use this build on every map (overrides the map table)
    int stat_retarget = 0;           // 1: strength items -> focus items for Focus-main champions (champ::focus_main)
    int threat_radius = 5;           // allies/enemies within this many tiles count toward local strength
    float disengage_ratio = 0.0f;    // leave when ally HP nearby < ratio * enemy HP nearby (0 = off)
    int disengage_min_dist = 4;      // ...but only while the nearest such enemy is at least this far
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
    // Trip quality (TODO 1, 2026-10-17; all off by default).
    float altar_weight = 0.0f;       // target cost += this x the group's path distance to the nearest altar's tribute range (plan dalt)
    float contest_slope = 0.0f;      // > 0: sliding contest penalty, full at depth (da - de) / (da + de) = 1 / slope (replaces the binary test)
    float retarget_gain = 0.0f;      // > 0: while walking, re-score every retarget_every rounds; switch if the best beats the target by this factor
    int retarget_every = 5;
    // Soft clustering (TODO 2): groups near a teammate's claimed group score x (1 + cluster_bonus).
    float cluster_bonus = 0.0f;
    int cluster_radius = 8;          // anchor-to-anchor Chebyshev distance
    // Soft roles (TODO 3): melee champions lead (fight and take contested groups), ranged ones farm.
    int roles = 0;                   // 1: apply the multipliers below per champion at init
    float lead_fight_mul = 0.8f;     // leader: fight_ratio x this (lower = engages more readily)
    float farm_fight_mul = 1.25f;    // farmer: fight_ratio x this
    float lead_contest_mul = 0.5f;   // leader: contest_penalty x this
    float farm_contest_mul = 1.5f;   // farmer: contest_penalty x this (capped at 0.95)
    int farm_hunt = 0;               // 0: farmers never hunt carriers
    // Squads (2026-10-17): leaders (strongest melee) pick targets; members farm within squad_radius of their
    // leader's claimed group, join it when nothing else is in reach, and drop targets outside the zone.
    int squad = 0;                   // 1: on
    int squad_size = 3;              // bodies per squad: 3-4 bodies -> 1 squad, 5-6 -> 2
    int squad_radius = 7;            // member targets: anchor within this of the leader's group anchor
    int squad_join = 0;              // 1: the leader's group is always joinable (stacks the squad on one group: v12 smoke -12 wins)
    float fight_local = 0.0f;        // > 0: fight while our local strength (hp x dmg within threat_radius) >= this x theirs, else leave
    float stand_ratio = 0.0f;        // > 0: fight back instead of disengaging/fleeing while our local strength >= this x theirs
                                     // (scrims: 52 of 123 deaths to a single enemy, 46 while running from dashers)
    int skip_behind = 0;             // 1: skip groups whose path runs past a teammate's claimed group (rows: lanes blocked by live camps)
    int tribute_guard = 0;           // 1: no tribute longer than one tick with a stun-capable enemy within 5 (walk home instead)
    // Shared empty group: shared-memory bytes 6-7 = (group + 1) << 9 | (respawn end round / 8); 0 = none.
    // (bytes 0..5 are per-champion claims; Cassi & Issac make six bodies)
    int share_empty = 0;             // 1: broadcast the latest respawning group we saw; teammates skip it
    // Tribute under fire: the channel (ceil(bag/10) turns) ignores damage; only stun, death or a new lock cancel it.
    int fire_tribute = 0;            // 1: when fleeing/disengaging next to an altar, tribute instead if it can finish
    float fire_margin = 1.0f;        // our HP must exceed (enemy damage per turn) x (ticks + 1) x margin
    int fire_stun_ticks = 1;         // with a stun-capable enemy within 4, only channels this short
    // Aggro redirection: wake a strong camp that an enemy stands next to, from outside its range (4 tiles).
    int aggro_redirect = 0;          // 1: on
    float aggro_min_str = 60.0f;     // only camps hitting at least this hard (60 = Elk, 200 = Monolith)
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
