#pragma once
// Fuel budgeting. Running out of fuel suspends the bot mid-execution and resumes it
// next round with a stale world view, so actions must never be issued on a low budget.
#include <cambc.h>
#include <cstdint>

namespace fuel {

// Below this, skip optional work and issue no further actions this turn.
inline constexpr std::uint64_t action_floor = 8'000;

inline std::uint64_t left() { return cambc::fuel_remaining(); }
inline bool can_spend(std::uint64_t estimate) { return left() > estimate + action_floor; }

// Tracks the most fuel used in a single turn, reported in telemetry.
struct TurnMeter {
    std::uint64_t start = 0;
    std::uint64_t first = 0;         // first play turn has 2x fuel and builds caches
    std::uint64_t worst = 0;         // worst over every later turn
    std::uint32_t worst_round = 0;
    bool seen_first = false;

    void begin() { start = left(); }
    // Call right before end_turn(); returns fuel used this turn.
    std::uint64_t finish() {
        const auto now = left();
        const auto used = start > now ? start - now : 0;
        if (!seen_first) { seen_first = true; first = used; }
        else if (used > worst) { worst = used; worst_round = cambc::round_number(); }
        return used;
    }
};

} // namespace fuel
