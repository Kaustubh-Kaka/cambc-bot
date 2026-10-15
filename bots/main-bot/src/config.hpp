#pragma once
// Tunable knobs in one place. tools/ will later generate params_gen.hpp to override these.
#include <cambc.h>
#include <array>
#include <cstdint>

namespace cfg {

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
inline const std::array<Build, 10> builds{{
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
}};
inline constexpr int shards_per_family = 5;

// Every tunable number. tools/train_es.py writes params_gen.hpp to override the defaults.
struct Params {
    float gold_weight = 0.25f;       // value of 1 gold relative to 1 gem in target scoring
    float safety_frac = 0.30f;       // HP fraction that must remain after a simulated clear
    float retreat_frac = 0.20f;      // mid-fight: pull out when HP falls below this
    float recall_frac = 0.45f;       // with no safe target, recall below this HP fraction
    float heal_frac = 0.90f;         // stay on spawn until healed to this fraction
    int bag_cap = 40;                // bank gems once carrying this many
    int bank_detour = 12;            // bank any bag if an altar is within this many steps
    int capture_turns = 5;           // capture timer (constants::capture_time)
    float sim_dmg_fudge = 1.15f;     // inflate estimated damage taken
    float pack_discount = 1.0f;      // estimate weight of the 2nd+ damaging monster in a group (1 = off)
    float coop_bonus = 1.5f;         // score multiplier for answering a teammate's help call
    float fight_ratio = 0.8f;        // engage an enemy champion if our HP >= ratio * theirs
    float flee_frac = 0.5f;          // when losing a fight, flee below this HP fraction
    int build_variant = 0;           // index into builds
    int stuck_reset = 0;             // 1: stuck clock restarts after turns spent off-target (banking etc.)
    int threat_radius = 5;           // allies/enemies within this many tiles count toward local strength
    float disengage_ratio = 0.0f;    // leave when ally HP nearby < ratio * enemy HP nearby (0 = off)
    int disengage_min_dist = 4;      // ...but only while the nearest such enemy is at least this far
    int join_radius = 0;             // walk to an enemy within this range that is fighting an ally (0 = off)
    float join_ratio = 1.0f;         // ...if ally HP >= ratio * enemy HP around it
    int place_locks = 1;             // 1: buy an altar lock at spawn and lock unlocked altars within 2 (ours stay usable)
    int danger_avoid = 0;            // after dying (flee: half) on a camp group's way, skip it this many rounds (0 = off)
    // Encounter-level leave/stay decision, on top of the disengage rule. At each decision point (an enemy
    // enters threat_radius, or more enemies arrive) features are logged as `ctx` telemetry and the bot
    // leaves for leave_commit turns if the score w . features > 0 (mode 1) or with probability
    // leave_explore (mode 2: data collection for tools/leave_fit.py). 0 = off.
    int leave_mode = 0;
    float leave_explore = 0.5f;
    int leave_seed = 0;
    int leave_commit = 6;
    std::array<float, 12> leave_w{};  // feature order: see Bot::leave_features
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

inline const Build& build() { return builds[std::size_t(P.build_variant) % builds.size()]; }

} // namespace cfg
