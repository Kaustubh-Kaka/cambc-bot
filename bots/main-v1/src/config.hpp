#pragma once
// Tunable knobs in one place. tools/ will later generate params_gen.hpp to override these.
#include <cambc.h>
#include <array>

namespace cfg {

// Draft preference, best first. Data (67 starter-level games): bruisers lead on gems/game and
// gems/death; Cassi & Issac's linked death doubles downtime.
inline constexpr std::array deck{
    cambc::champion_draft::varg, cambc::champion_draft::ryth, cambc::champion_draft::ren,
    cambc::champion_draft::marcella, cambc::champion_draft::vendetta, cambc::champion_draft::stellar,
};

// Shard purchase order. Five matching shards combine into an emblem automatically.
// Jungle first (-30% camp damage) to cut camp deaths, then Monster (+10% camp damage), then Power.
inline const std::array build{
    cambc::item_type::jungle_shard_of_strength,
    cambc::item_type::monster_shard_of_strength,
    cambc::item_type::power_shard_of_strength,
};
inline constexpr int shards_per_family = 5;

struct Params {
    float gold_weight = 0.25f;       // value of 1 gold relative to 1 gem in target scoring
    float safety_frac = 0.30f;       // HP fraction that must remain after a simulated clear
    float retreat_frac = 0.20f;      // mid-fight: pull out when HP falls below this
    float recall_frac = 0.45f;       // with no safe target, recall below this HP fraction
    int bag_cap = 40;                // bank gems once carrying this many
    int bank_detour = 12;            // bank any bag if an altar is within this many steps
    int capture_turns = 5;           // capture timer (constants::capture_time)
    float sim_dmg_fudge = 1.15f;     // inflate simulated damage taken (calibrate from logs)
};
inline constexpr Params P{};

} // namespace cfg
