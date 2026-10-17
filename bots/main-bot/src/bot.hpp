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
    std::vector<signed char> state_seen; // ...and its answer: 0 alive, 1 capture reward waiting, 2 respawning

    // Current plan.
    int target = -1;                   // camp group id
    int engage_round = -1;             // first round we hit the current target
    int last_retarget = -100;
    int last_enemy_round = -1000;    // last round we saw an enemy champion
    int partner_slot = -1;           // Cassi: Issac's shared-memory slot (ci_pair)
    int enemy_seen_round = -1000;    // same, updated every turn (recall_quiet)
    int hold_start = -1;             // spawn_wait: round the current hold on spawn began

    // Adaptive aggression (cfg::P.adapt): ally bodies' last state, recent PvP deaths, the params it rewrites.
    struct AllySeen { bool known = false, alive = false; cambc::vec2 pos{}; };
    std::array<AllySeen, 16> ally_seen{};  // by champion type
    std::vector<int> pvp_deaths;       // rounds of ally deaths with an enemy within 5
    int adapt_mode = -1;               // 0 farm, 1 normal, 2 fight (telemetry on change)
    float base_fight_ratio = 0;
    int base_stand = 0, base_spawn_wait = 0;
    void adapt_aggression();
    const cambc::champion* focus_target() const;  // cfg::P.focus_fire
    bool focus_gang(const cambc::champion& target) const;
    int rl_action();                   // cfg::P.rl_fight: 0 approach, 1 hold, 2 retreat
    int rl_last = -1;
    int rl_macro_action();             // cfg::P.rl_macro: 0 farm, 1 home, 2 bank
    int rlm_last = -1;
    int recall_round = -10;          // last turn we started a recall, and our HP then
    float recall_hp = 0;
    int cap_group = -1, cap_arrive = -1;       // cap_recall: group whose reward we stand on, and since when
    int cap_recall_group = -1, cap_recall_due = -1;  // a recall overlapping that capture, and its landing round
    void capture_recall();
    float engage_hp = 0;               // our HP at engage, for sim calibration
    float engage_pred = 0;             // simulated damage at engage
    int my_slot = -1;                  // shared-memory byte owned by this champion
    int team_n = 1;                    // ally champion bodies (set in init)
    void heal_allies();
    bool gems_scarce = false;          // few camp groups carry gems (contest, stampede): gold fallback on
    bool opening_used = false;         // the draft's opening target was taken (or skipped)
    bool coop = false;                 // current target needs (or joined) a team clear
    int progress_target = -1, best_fd = 0, best_fd_round = 0;  // stuck detection
    int last_strike = -1;              // last round we struck the target
    int on_target_round = -1;          // last round spent walking to / fighting the target (stuck timer)

    // Last few alive turns, dumped as "pre" lines on death (telemetry only).
    struct Snap { int round, hp, x, y, enemies, enemy_dist, enemy_hp, camps, bag; const char* phase; };
    std::array<Snap, 5> history{};
    int history_n = 0;
    void record_snapshot();

    bool hunt();                       // carrier hunting (cfg::P.hunt_bag / endgame_guard)
    void place_ward_forward();         // cfg::P.ward_mode
    int hunt_prey = -1;                // champion id of the current prey (telemetry)
    int last_ward_round = -100;
    int group_state(int g, bool fresh);  // 0 alive, 1 reward waiting, 2 respawning, -1 no spawn tile in view
    void mark_empty(int g, int until);   // empty_until + the team broadcast (cfg::P.share_empty)
    void read_shared_empty();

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
    void choose_target(bool retarget = false);  // retarget: keep the target unless the best beats it by retarget_gain
    void claim(int group);
    int claim_of_other(int group) const;   // 0 none, 1 solo claim, 2 help wanted
    int claimers(int group) const;         // teammates (bodies) claiming this group
    float mitigation() const;

public:
    void play_turn();
};
