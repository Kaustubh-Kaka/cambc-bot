#pragma once
// Per-champion controller. One instance lives for the whole match in each champion process.
#include <cambc.h>
#include <array>
#include <cstdint>
#include <optional>
#include <vector>
#include "fuel.hpp"

class Bot {
    fuel::TurnMeter meter;

    // Observation memory.
    bool was_alive = true;
    std::uint32_t last_gems = 0;
    int deaths = 0;
    std::vector<int> empty_until;      // per camp group: round before which it is known empty/respawning
    std::vector<int> avoid_until;      // per camp group: retreated from it, skip until healed
    std::vector<int> state_checked;    // per camp group: round of the last state() query
    std::vector<char> state_checked_open; // ...and whether a capture reward was waiting

    // Current plan.
    int target = -1;                   // camp group id
    int engage_round = -1;             // first round we hit the current target
    float engage_hp = 0;               // our HP at engage, for sim calibration
    float engage_pred = 0;             // simulated damage at engage
    int my_slot = -1;                  // shared-memory byte owned by this champion
    bool coop = false;                 // current target needs (or joined) a team clear
    int progress_target = -1, best_fd = 0, best_fd_round = 0;  // stuck detection
    int last_strike = -1;              // last round we struck the target
    int last_progress_check = -1;      // last round the stuck check ran
    cambc::vec2 last_pos{-1, -1};

    // Last few alive turns, dumped as "pre" lines on death (telemetry only).
    struct Snap { int round, hp, x, y, enemies, enemy_dist, enemy_hp, camps, bag; const char* phase; };
    std::array<Snap, 5> history{};
    int history_n = 0;
    void record_snapshot();

    // Encounter leave/stay decisions (cfg::P.leave_mode).
    bool enc_active = false;
    int enc_n = 0, last_enemy_round = -100, leave_until = -1;
    bool leave_decision(bool can_finish);

    // Economy.
    int shards_bought = 0;

    void init();
    void observe();
    void act();
    void shop();
    void place_lock(bool home);
    bool fight_champions();
    bool fight_champions_inner();
    bool bank_gems(bool force);
    bool fight_camp();
    void choose_target();
    void claim(int group);
    int claim_of_other(int group) const;   // 0 none, 1 solo claim, 2 help wanted
    float mitigation() const;

public:
    void play_turn();
};
