// Forge 4.6: a farming-first CAMBC bot. Shared declarations for every module.
//
// Forge 2 = Forge + the capture-overlap recall from Gemforge 3, the attack-reset and
// action-state fixes found by Gemforge 4, stepped banking, distress calls and the
// stall guard from Gemforge 6 / the user's v3, and new fixes to how champions
// retreat, move near enemies and escape camps (see config.h and the writeup).
// Forge 3 adds Gemforge 7's hidden-camp scouting and cast-before-moving for ranged
// bodies (extended to champion fights) and an endgame banking flush.
// Forge 4 adds the user's v4 / Gemforge 9 camp risk (0.85 near recent enemies, no
// shared-zone penalty) and a heal recall: a wounded body without gems recalls when a
// full-health start from home reaches a clearly better camp than anything in reach now.
// Forge 4.1 (for the 17-map pool and CLI 2.2.2) adds two safeguards: a fuel guard in
// target choice and the heal-recall check, and the standoff breaker, on so that bots
// whose spawns touch (rushbait_v2) do not back off from each other all game.
// Forge 4.2 reads the map in the draft (plan in draft memory: Vesper Vale on pure gold
// races, ignore enemies healing on their spawn where spawns touch); 4.3 places wards to
// reveal bushes; 4.4 drafts Stellar fifth unless the spawns are over 100 tiles apart; 4.5
// turns on Gemforge 15's fast capture on maps with three picks a team; 4.6 ignores enemies
// resting on their own spawn on every map.
//
// Each champion runs its own copy of this program. A turn goes:
//   Me::refresh -> Team::read -> World::observe -> brain decides -> actions.
// Modules: world.cpp (map caches + memory of camps), nav.cpp (pathing),
// combat.cpp (attacks and abilities vs camps), fight.cpp (champion fights),
// shop.cpp (items), team.cpp (shared memory), brain.cpp (decisions),
// draft.cpp (picks), me.cpp (own state), config.h (every tunable constant).
//
// Fuel notes (C++ gets 100k per turn, 2x on the first play turn): host calls
// cost ~20-70 fuel each, a host-side distance field ~1.7 fuel per tile, but
// plain wasm code costs roughly one fuel per instruction, so a simple loop
// costs ~10 fuel per iteration. Static distance fields are therefore computed
// once (lazily, a few per turn), bitboards are exported bit-packed and tested
// bit by bit, and per-turn loops avoid "every group x every camp" work.
// A turn that runs out of fuel is suspended into the next round (a lost turn).
#pragma once
#include <cambc.h>
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "config.h"

namespace bc = cambc;
using bc::vec2;

// Toggle replay debug lines/dots (costs a little fuel per call).
#ifndef FORGE_DEBUG
#define FORGE_DEBUG 0
#endif

// Decision log for local debugging (printf costs ~150 fuel; keep off for submission).
#ifndef FORGE_LOG
#define FORGE_LOG 0
#endif
#if FORGE_LOG
#include <cstdio>
#define LOG(...) std::printf(__VA_ARGS__)
#else
#define LOG(...) ((void)0)
#endif

// Fight-branch statistics for local analysis (FORGE_PROF / FORGE_BLACKBOX builds only).
#define FIGHT_STATS (FORGE_PROF || FORGE_BLACKBOX)

// Death recorder for local analysis: prints the last six turns' decisions when a body dies.
#ifndef FORGE_BLACKBOX
#define FORGE_BLACKBOX 0
#endif

// Aggregated fuel profiler for local tuning (integer output only: float printf is
// very expensive in wasm).
#ifndef FORGE_PROF
#define FORGE_PROF 0
#endif
struct ProfSlot {
    const char* name = nullptr;
    unsigned long long total = 0;
    unsigned calls = 0;
};
extern ProfSlot g_prof[8];
#if FORGE_PROF
#define PROF_BEGIN(id) const std::uint64_t prof_start_##id = bc::fuel_remaining()
#define PROF_END(id, label) do { g_prof[id].name = label; g_prof[id].total += prof_start_##id - bc::fuel_remaining(); ++g_prof[id].calls; } while (0)
#else
#define PROF_BEGIN(id) ((void)0)
#define PROF_END(id, label) ((void)0)
#endif

constexpr std::uint16_t kFar = 0xFFFF;

inline int cheb(vec2 a, vec2 b) { return static_cast<int>(a.chebyshev_distance(b)); }

inline constexpr std::array<vec2, 8> kDirs{ vec2{ 0, 1 }, vec2{ 1, 1 }, vec2{ 1, 0 }, vec2{ 1, -1 },
                                            vec2{ 0, -1 }, vec2{ -1, -1 }, vec2{ -1, 0 }, vec2{ -1, 1 } };

// ------------------------------------------------------------------------------------
// Champion roles derived from the champion type.
// ------------------------------------------------------------------------------------
enum class MainStat : std::uint8_t { strength, focus };

struct Role {
    MainStat stat = MainStat::strength;
    bool melee = true;
    bool linked = false; // Cassi / Issac: if one dies both die
};
Role role_for(bc::champion_type type);

// A static walking-distance field over the whole map (row-major, kFar = unreachable).
struct Field {
    std::unique_ptr<std::uint16_t[]> d;
    bool ready() const { return static_cast<bool>(d); }
    std::uint16_t at(int i) const { return d[i]; }
};

// ------------------------------------------------------------------------------------
// Static + remembered knowledge about camp groups.
// ------------------------------------------------------------------------------------
struct Member {
    vec2 pos;
    bc::camp_type type;
    float max_hp = 0;
    float strength = 0;
};

enum class GroupState : std::uint8_t { alive, reward, respawning };

struct Group {
    int index = 0;
    std::uint32_t handle = 0;
    std::vector<Member> members;
    int gems = 0, gold = 0, respawn = 0;
    int attackers = 0;           // members that deal damage
    float max_hp_total = 0, dps_total = 0;
    bool harmless = false, has_monolith = false, has_elk = false;
    vec2 center{};
    int radius = 0;              // max Chebyshev distance from center to a member
    int adj_max = 0;             // most other members within one tile of a member (splash / radius-1 spells)
    int dist_altar = kFar;       // walking distance from the group to the nearest altar
    int dist_spawn = kFar;       // walking distance from my spawn
    int cheb_enemy = kFar;       // Chebyshev distance to the enemy spawn centre

    std::vector<bc::camp> objs;        // engine camp objects (parallel to members)
    std::vector<std::uint32_t> handles; // raw camp handles (parallel to members)

    // Remembered dynamic state (this bot's own view).
    std::uint32_t alive_mask = 0;  // members seen alive this round (bit per member)
    int alive_round = -1;          // round alive_mask refers to
    GroupState state = GroupState::alive;
    int respawn_at = 0;            // round the group is expected back (if respawning)
    std::vector<float> hp;         // per-member HP estimate
    int last_seen = -1000;         // last round any tile of the group was visible
    int enemy_seen = -1000;        // last round an enemy champion was seen next to it
    int hit_round = -1000;         // last round we saw it lose HP (camps sleep after 2 quiet rounds)

    float hp_left() const {
        float s = 0;
        for (float h : hp) s += h;
        return s;
    }
    bool contains(vec2 p) const {
        for (const auto& m : members)
            if (m.pos == p) return true;
        return false;
    }
};

// A visible champion snapshot taken this turn (raw engine record, no live object).
struct Seen {
    std::uint32_t handle = 0;
    vec2 pos{};
    float hp = 0, max_hp = 1, str = 0, foc = 0;
    int range = 1;
    bc::champion_type type{};
    std::uint32_t gems = 0;
    bool recalling = false, submitting = false, teleporting = false;
    float threat = 0;   // rough damage per turn against champions
    std::int32_t cd[2] = { 1, 1 }; // live ability cooldowns (0 = ready)
    int seen = 0;       // round this snapshot was taken
};

// A visible camp snapshot taken this turn.
struct CampView {
    vec2 pos{};
    float hp = 0;
    int group = -1;
    int member = -1;
};

// ------------------------------------------------------------------------------------
// World: map caches, camp memory and per-turn observations.
// ------------------------------------------------------------------------------------
struct World {
    int W = 0, H = 0;
    int round = 0;
    bool initialised = false;
    std::uint32_t map_id = 0;     // Hybrid: layout hash, compute_map_id()

    // Static terrain.
    bc::bitboard static_block;    // walls | holes | altars | enemy spawn
    bc::bitboard altar_adj;       // free tiles next to an altar
    bc::bitboard my_spawn;        // ally spawn tiles
    // Enemy spawn tiles: the SDK's cached board (no copy: a copy costs fuel on the first turn,
    // which on ambush leaves too little to act; see experiments/LOG.md, 17 Oct).
    static const bc::bitboard& enemy_spawn() { return bc::map::spawn_region(bc::team::enemy); }
    std::vector<vec2> altars;
    std::vector<vec2> my_spawn_tiles;
    vec2 my_spawn_c{}, enemy_spawn_c{};
    Field altar_f;                // walking distance to the nearest altar-adjacent tile
    Field home_f;                 // walking distance to my spawn
    std::vector<Field> gfield;    // per group: walking distance to its nearest member tile
    std::vector<std::uint8_t> blockb; // static_block, bit-packed row-major (LSB first)
    std::vector<std::int16_t> tile_gm;  // camp spawn tile -> group*16 + member (-1 = none)

    std::vector<Group> groups;

    // Per-turn observations.
    std::vector<std::uint8_t> visb;   // visible tiles, bit-packed row-major (LSB first)
    bc::bitboard champ_tiles;         // visible champions (both teams)
    bc::bitboard enemy_tiles;
    bc::bitboard camp_tiles;          // visible living camps
    bc::bitboard dyn_block;           // static_block | camps | champions (this turn)
    std::vector<std::uint8_t> occb;   // camps + champions, bit-packed (this turn)
    std::vector<CampView> camps;
    std::vector<Seen> enemies, allies;
    std::vector<Seen> ghosts;         // enemies seen in the last few rounds (incl. visible ones)
    std::vector<Seen> recent;         // enemies seen in the last kRecallMemoryRounds rounds (recall safety only)
    // kUnseenEngageWeight: every enemy champion (handles include ones out of sight) and when / where
    // this body last saw it.
    int n_enemy = -1;
    std::array<std::uint32_t, 8> enemy_handle{};
    std::array<int, 8> enemy_seen_at{};
    std::array<Seen, 8> enemy_last{};
    std::vector<vec2> ally_pos;       // visible allies (excluding me)

    float occ8 = 0.0f;            // fog prior: share of the walkable tiles within 8 my vision misses (kFogEngage / kSimFog)
    int spawn_walk = -2;          // walking distance to the enemy spawn's edge (-2 = not computed, -1 = unknown)
    int spawn_walk_now();
    void compute_map_id();        // Hybrid
    int idx(vec2 p) const { return p.y * W + p.x; }
    bool in_bounds(vec2 p) const { return p.x >= 0 && p.y >= 0 && p.x < W && p.y < H; }
    static bool bit(const std::vector<std::uint8_t>& b, int i) { return (b[static_cast<std::size_t>(i) >> 3] >> (i & 7)) & 1; }
    bool visible(vec2 p) const { return in_bounds(p) && !visb.empty() && bit(visb, idx(p)); }
    bool is_occupied(vec2 p) const { return in_bounds(p) && !occb.empty() && bit(occb, idx(p)); }
    const bc::camp& camp_obj(const CampView& c) const { return groups[c.group].objs[c.member]; }
    bool walkable(vec2 p) const { return in_bounds(p) && !bit(blockb, idx(p)); }

    void init();
    void observe();
    void compute_fields(std::uint64_t reserve);  // lazily build group fields while fuel allows
    int dist_to_group(int gi) const;             // walking distance from me to a member tile
    int group_dist(const Group& g, int reach) const { return std::max(0, dist_to_group(g.index) - reach); }
    bool group_visible(const Group& g) const;
    bool camp_awake(const CampView& c) const;  // kLiveCampState: the engine's state; else hit lately or damaged
};

// ------------------------------------------------------------------------------------
// Me: the controlled champion's state, refreshed every turn.
// ------------------------------------------------------------------------------------
struct Ability {
    int slot = -1;
    bc::ability_kind kind{};
    bool excl_move = false;
    float range = 0, modifier = 0;
    bool enhanced = false;
    bool ready = false;      // off cooldown (cast allowance checked separately)
};

struct Me {
    std::uint32_t handle = 0;
    bc::champion_type type{};
    Role role;
    vec2 pos{};
    float hp = 0, max_hp = 1, str = 0, foc = 0;
    int range = 1;
    std::uint32_t gems = 0, gold = 0;
    bool alive = true, recalling = false, submitting = false, teleporting = false;
    bool can_move = false, can_attack = false, can_cast = false;
    bool on_spawn = false;
    bool moved = false, cast = false, attacked = false; // actions done this turn
    float hp_last_turn = -1;
    bool damaged = false;       // lost HP since my previous turn
    float hp_last_dmg = 0;      // how much
    std::array<Ability, 2> abilities{};
    bool has_jungle = false, has_monster = false, has_durability = false;
    bool has_lock = false;
    int items_checked_round = -100;

    void refresh_basic();      // position, hp, flags (one host call)
    void refresh_full();       // + gold, gems, abilities, items
    void refresh_items();
    float hp_frac() const { return max_hp > 0 ? hp / max_hp : 0; }
    float camp_dps(const Group& g) const;   // my damage per turn against a camp group
    float camp_mitigation() const;          // multiplier on damage I take from camps
    Ability* find(bc::ability_kind k);
};

// ------------------------------------------------------------------------------------
// Team: shared-memory claims between our bodies.
// ------------------------------------------------------------------------------------
struct Team {
    int slot = -1;                 // my byte in shared memory
    int partner_slot = -1;         // Cassi <-> Issac: the linked partner's byte
    std::array<std::uint32_t, 8> handles{};   // champion handle per slot (the roster order)
    bool distress = false;                    // my own distress flag (bit 7 of my claim byte)
    int bodies = 1;
    std::array<std::uint8_t, 8> mem{};
    int my_claim = -1;
    unsigned last_sighting = 0;
    int sighting_round = -1000;

    void init();
    void find_partner();
    void read();
    void claim(int group);         // -1 to clear
    int claims_on(int group) const;  // other bodies claiming the group
    void report_enemy(vec2 p);
    bool recent_enemy_near(vec2 p, int radius) const;
    void set_distress(bool on);
    int distressed_ally() const;   // slot of an ally flagged in distress, or -1
    int claim_of(int slot) const { return (mem[slot] & 0x7F) - 1; }
    std::array<int, 8> slot_type{ -1, -1, -1, -1, -1, -1, -1, -1 }; // champion type per slot (squad leader choice)
    void read_types();
    int squad_leader() const;            // slot whose camp the squad follows (-1: none)
    // kTeamGems: bytes 6-7 hold the gems the whole team carries (each body adds the change in
    // its own bag on its turn; turns never overlap, so the running total stays exact).
    int reported_gems = 0;
    void report_gems(int gems);
    int team_gems() const { return mem[cfg::kSightRoundByte] | (mem[cfg::kSightZoneByte] << 8); }
    // Team fight layer (kTeamFight maps): bytes 6-7 = the latest posted fight. Byte 6: focus enemy champion type + 1
    // (low 4 bits, 0 = none) and the round mod 16 (high 4 bits); byte 7: fight zone + 1 (x / 7 + 15 * (y / 7)).
    unsigned last_fight = 0;
    int fight_round = -1000;       // round the current record was posted
    void post_fight(int focus_type, vec2 at);
    bool fight_live() const;       // posted within cfg::kTeamFightAge rounds
    vec2 fight_at() const;         // centre of the fight's zone
    int fight_focus() const;       // focus enemy champion type, -1 = none
};
int team_carried();                // my bag + every living ally's bag (kTeamFight maps: replaces bytes 6-7's total)
static_assert(!cfg::kTeamGems || cfg::kSharedSightPenalty == 1.0f, "kTeamGems reuses the shared-sighting bytes");

// ------------------------------------------------------------------------------------
// Globals (one per bot instance).
// ------------------------------------------------------------------------------------
extern World world;
extern Me me;
extern Team team;

// nav.cpp
bc::bitboard ring(vec2 c, int r);
bool step_field(const Field& f, int goal, bool allow_dash);   // downhill on a static field
bool step_to(const bc::bitboard& goals, bool allow_dash);      // dynamic BFS step (local use)
bool step_away(const std::vector<vec2>& threats, bool allow_dash);
bool go_home();

// combat.cpp
bc::champion champ_obj(const Seen& s);
bool attack_unit(const bc::unit& u);
bool fight_camps(int gi, int need);       // approach + attack a camp group; true if holding back for a front line
void fight_enemies(const std::vector<int>& order, bool chase);
void opportunistic_actions();            // spend leftover attack/cast on things in range
bool try_shield(bool threatened);
bool try_heal_ally();
bool use_altar_lock_if_useful();
bool endgame_lock();                      // late game: lock an altar the enemy will want
int  awake_threat_dps();                  // camp damage I might take where I stand
const cfg::MapRule* map_rule();           // Hybrid: this map's entry in cfg::kMapRules, or null
void apply_map_overrides();               // Hybrid: per-map switch values
void apply_feature_rules();
float fog_rate(float occ);                // fog prior: expected unseen enemies near me per enemy not accounted for               // kMapAgnostic: switch values from the map's features (dplan)
bool kite_capable();                      // kKite: I have a damaging spell that reaches 4 tiles
bool kite_worthy(const Group& g);         // kKite: a group to fight from spell range
bool kiting(const Group& g);              // kKite: I fight this group from spell range
float kite_dps(const Group& g);           // my damage per turn on it from spell range
int kite_project_group();                 // kKiteProject: the big gem group the kiting bodies take (-1 = none)
float kite_map_dps();                     // kKiteMapTable: this map's kiting threshold for ranged bodies (0 = none)
bool fight_build_map();                   // kFightBuildMapTable: the fight build applies here whatever the spawn walk
bool team_fight_on();                     // kTeamFight on this map (kTeamFightMaps)
bool team_share_on();
bool sim_skip_map();                      // kSimSkipMaps: the fight simulator stays off on this map
float target_score(const Seen& e);            // kTargetScore: kill value per health of an enemy champion
bool disengage_map();                     // kDisengage on this map (kDisengageMaps)                     // ... and the fight record is shared (kTeamShare)
bool known_layout();                      // kAgnosticMode: the layout key is one of cfg::kKnownLayouts
std::uint32_t layout_key();               // the map's layout key (seed table, map tables)

// fight.cpp
void fight_init();
float move_danger(vec2 p);       // enemy burst that could land on tile p next turn
extern bool g_allow_risky_move;  // set while securing a kill: movement veto off
extern int g_disengage_until;     // kDisengage: no camp target near g_disengage_from before this round
extern vec2 g_disengage_from;
extern int g_focus_type;          // team fight layer: the focus enemy's champion type this turn (-1 = none)
bool handle_champions();      // champion fights: true if this turn's action was taken
float rule_score(const Seen& e); // kTargetRule target value (fight.cpp)
bool arena_brawl();           // kArena 1: engage the best target in sight (tools/arena.py)
bool channel_safe(int turns); // no stun / lethal damage can land during a channel here

// shop.cpp
void shop();

// vision.cpp
void place_ward();

// draft.cpp
void play_draft();

// plan.cpp: the draft's plan, handed to the champions in draft memory
struct DraftPlan {
    bool from_draft = false;       // decoded from the draft memory (else classified by this champion)
    bool gold_race = false;        // no gem camp group a small squad can take: games go to the gold tiebreak
    bool monolith_race = false;    // ... and its gem camps include a monolith (a team can take those)
    bool touching_spawns = false;  // the two spawn regions (nearly) touch
    int spawn_walk = -1;           // walking distance between the spawns (draft only; -1 = unknown)
    std::uint8_t team_size = 0;
    std::uint8_t picks[5] = { 255, 255, 255, 255, 255 }; // our planned picks (champion_draft ids)
};
extern DraftPlan dplan;
DraftPlan classify_map();                     // needs world.init()
void write_draft_plan(const DraftPlan& p);    // draft only, before the pick
void read_draft_plan();                       // champions: decode the draft memory, else classify locally

// brain.cpp
void play_turn();
void activity_report();       // FORGE_PROF: print how turns were spent
