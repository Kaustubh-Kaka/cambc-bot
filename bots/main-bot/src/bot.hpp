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
    int buddy_slot = -1;             // partner's shared-memory slot (buddy mode)
    bool buddy_follow = false;       // we adopt the partner's target
    int last_retarget = -100;
    int squad_leader = -1;            // shared-memory slot of our squad leader (-1: we lead, or no squads)
    int zone_last = -1, zone_round = -1000;  // leader's last claimed group and when it was seen
    int zone_group();
    bool zone_pick = false;          // the current target was picked around the leader's group
    void elect_squads(const std::vector<cambc::champion>& team_all, const std::vector<int>& sorted_types);
    int prio_set = -1;               // last priority sent to the engine
    int last_enemy_round = -1000;    // last round we saw an enemy champion
    int recall_round = -10;          // last turn we started a recall, and our HP then
    float recall_hp = 0;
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
    bool fire_tribute();               // cfg::P.fire_tribute
    bool aggro_redirect();             // cfg::P.aggro_redirect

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
    void set_turn_priority();
    void claim(int group);
    int claim_of_other(int group) const;   // 0 none, 1 solo claim, 2 help wanted
    float mitigation() const;

public:
    void play_turn();
};
