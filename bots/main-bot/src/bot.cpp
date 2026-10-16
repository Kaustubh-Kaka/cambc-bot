// M1 controller: safe camp farming. Each turn, in priority order:
//   dead -> shop | channel -> wait | spawn -> shop + heal | enemy in range -> fight or back off
//   | low HP -> recall | full bag -> bank | fight/capture target camp | pick a new safe target.
// Targets are scored by (gems + w*gold) / (travel + clear + capture) and accepted only if the
// clear simulator says we finish with HP to spare.
#include "bot.hpp"
#include <algorithm>
#include <array>
#include <cstdio>
#include <span>
#include <variant>
#include "champ.hpp"
#include "config.hpp"
#include "log.hpp"
#include "mapcache.hpp"
#include "plan.hpp"

using cambc::team;
using cambc::vec2;

namespace {

// Per-turn vision snapshot: each query costs 1-4k fuel, so read once.
struct Seen {
    std::vector<cambc::camp> camps;
    cambc::bitboard visible{cambc::uninitialized};
    cambc::bitboard camp_tiles{cambc::uninitialized};
    std::vector<cambc::champion> enemies;
    std::vector<cambc::champion> allies;  // includes us (~4k fuel; every live config needs it)
    std::vector<std::pair<vec2, float>> camp_hp;  // visible camps: spawn tile -> live HP (one host call each)
    // Local row-major copies: bitboard::is_set() is a ~70-fuel host call.
    std::vector<std::uint8_t> vis, camp;
    std::array<std::uint8_t, 8> shm{};  // team shared memory, read once per turn
    int score_us = 0, score_them = 0;   // tributed gems (read only when a score-aware feature is on)
    int width = 0;

    void refresh() {
        camps = cambc::vision::camps();
        camp_hp.clear();
        for (const auto& c : camps) camp_hp.push_back({c.spawn_position(), c.health()});
        cambc::vision::visible_tiles_into(visible);
        cambc::vision::camp_tiles_into(camp_tiles);
        enemies = cambc::vision::champions(team::enemy);
        // Enemies inside their own spawn are no threat and no target: v12 on rushbait-v2 kept Prism on our spawn
        // for 776 rounds, disengaging from an enemy standing in its spawn 3 tiles away.
        const auto& ef = mapcache::get().enemy_field();
        std::erase_if(enemies, [&](const cambc::champion& e) { return e.is_visible() && ef.get(e.position()) == 0; });
        allies = cambc::vision::champions(team::ally);
        width = cambc::map::width();
        vis.resize(cambc::bitboard::linear_buffer_size());
        camp.resize(vis.size());
        visible.export_linear_buffer(vis);
        camp_tiles.export_linear_buffer(camp);
        cambc::shared_memory.read(0, std::as_writable_bytes(std::span{shm}));
        if (cfg::P.endgame_bank || cfg::P.endgame_guard) {
            score_us = int(cambc::global_submitted_gems(team::ally));
            score_them = int(cambc::global_submitted_gems(team::enemy));
        }
    }
    // Packed bits, LSB first, index y*width + x (verified in-engine; the SDK comment says bytes).
    static bool bit(const std::vector<std::uint8_t>& v, std::size_t i) { return (v[i >> 3] >> (i & 7)) & 1; }
    bool vis_at(vec2 p) const { return bit(vis, std::size_t(p.y) * width + p.x); }
    bool camp_at(vec2 p) const { return bit(camp, std::size_t(p.y) * width + p.x); }
};
// Function-local: bitboards need the engine's map layout, unavailable during static init.
Seen& S() { static Seen s; return s; }

bool on_tiles(const mapcache::Group& g, vec2 p) {
    return std::find(g.tiles.begin(), g.tiles.end(), p) != g.tiles.end();
}

std::vector<const cambc::camp*> live_camps_of(const mapcache::Group& g) {
    std::vector<const cambc::camp*> out;
    for (const auto& c : S().camps)
        if (on_tiles(g, c.spawn_position()) && c.health() > 0) out.push_back(&c);
    return out;
}

// Monsters still to kill: live HP where visible, base stats for unseen tiles.
std::vector<champ::Monster>& monsters_of(const mapcache::Group& g) {
    static std::vector<champ::Monster> ms;  // reused scratch: allocation is costly under fuel metering
    ms.clear();
    for (const auto& c : g.handle) {
        const vec2 t = c.spawn_position();
        if (S().vis_at(t)) {
            if (!S().camp_at(t)) continue;  // dead
            for (const auto& [tile, hp] : S().camp_hp)
                if (tile == t) ms.push_back({hp, champ::camp_strength(c.kind())});
        } else {
            ms.push_back({mapcache::base_health(c.kind()), champ::camp_strength(c.kind())});
        }
    }
    return ms;
}

std::array<int, 2> live_cooldowns() {
    std::array<int, 2> cd{0, 0};
    for (const auto& a : cambc::self().abilities())
        if (a.info() && a.slot() < 2) cd[a.slot()] = a.cooldown();
    return cd;
}

int dist(vec2 a, vec2 b) { return int(a.chebyshev_distance(b)); }

// Cast the most valuable ready ability on a target unit. Returns the kind cast, if any.
template<class Target>
std::optional<cambc::ability_kind> cast_best(const Target& target, bool moved, float target_str) {
    auto& me = cambc::self();
    const auto& kit = champ::kit();
    const int d = dist(me.position(), target.position());
    struct Option { int slot; float value; };
    std::vector<Option> opts;
    for (int s = 0; s < kit.n_slots; ++s) {
        const auto& sl = kit.slots[s];
        if (sl.excl_walk && moved) continue;
        float v = 0;
        switch (sl.kind) {
        case cambc::ability_kind::damage: v = d <= sl.range ? sl.modifier * me.focus() : 0; break;
        case cambc::ability_kind::cc: v = d <= sl.range ? sl.modifier * me.focus() + target_str * 1.5f : 0; break;
        case cambc::ability_kind::aoe_damage: v = d <= sl.range ? sl.modifier * me.focus() : 0; break;
        case cambc::ability_kind::shield: v = target_str > 0 ? sl.modifier * me.focus() * 0.8f : 0; break;
        case cambc::ability_kind::attack_reset: v = me.can_attack() ? 0 : me.strength(); break;
        default: break;
        }
        if (v > 0) opts.push_back({s, v});
    }
    std::sort(opts.begin(), opts.end(), [](const Option& a, const Option& b) { return a.value > b.value; });
    auto abilities = me.abilities();
    for (const auto& o : opts) {
        auto& a = abilities[o.slot];
        if (!a.is_ready()) continue;
        try {
            bool ok = false;
            switch (kit.slots[o.slot].kind) {
            case cambc::ability_kind::aoe_damage: ok = a.use(target.position()); break;
            case cambc::ability_kind::shield:
            case cambc::ability_kind::attack_reset: ok = a.use(); break;
            default: ok = a.use(target); break;
            }
            if (ok) return kit.slots[o.slot].kind;
        } catch (const cambc::error&) {
            // Illegal this turn (range/allowance); try the next option.
        }
    }
    return std::nullopt;
}

template<class Target>
bool attack(const Target& t) {
    auto& me = cambc::self();
    if (!me.can_attack() || !t.is_visible() || dist(me.position(), t.position()) > me.attack_range()) return false;
    try { me.attack(t); return true; } catch (const cambc::error&) { return false; }
}

// Full combat turn on one unit: basic attack, best cast, and a second attack after a reset.
template<class Target>
void strike(const Target& t, bool moved, float target_str) {
    attack(t);
    if (!t.is_visible()) return;  // the attack killed it (dead units leave vision)
    if (auto kind = cast_best(t, moved, target_str); kind == cambc::ability_kind::attack_reset && t.is_visible())
        attack(t);
}

// An ally within 4 tiles (co-op clears only start once help has arrived). By type, not position: we may have moved.
bool helper_near() {
    auto& me = cambc::self();
    for (const auto& c : S().allies)
        if (c.is_visible() && c.is_alive() && c.champion_name() != me.champion_name()
            && dist(c.position(), me.position()) <= 4) return true;
    return false;
}

// Phase marks: name the running stage for error reports and record fuel for spike reports.
struct Mark { const char* name; std::uint64_t fuel; };
std::array<Mark, 12> marks;
int n_marks = 0;
void mark(const char* name) {
    tel::phase = name;
    if (n_marks < int(marks.size())) marks[n_marks++] = {name, cambc::fuel_remaining()};
}

// Move toward the closest free, walkable tile from which `target` is in attack range.
bool approach(const cambc::unit& target) {
    auto& me = cambc::self();
    if (!me.can_move()) return false;
    const auto& walls = mapcache::get().walls;
    const int r = me.attack_range();
    std::optional<vec2> best;
    int best_d = 1 << 20;
    for (int dy = -r; dy <= r; ++dy)
        for (int dx = -r; dx <= r; ++dx) {
            const vec2 t = target.position() + vec2{dx, dy};
            if (!cambc::map::is_in_bounds(t) || walls.is_set(t) || S().camp_at(t)) continue;
            if (cambc::vision::has_champion(t) && !(t == me.position())) continue;
            const int d = dist(me.position(), t);
            if (d < best_d) { best_d = d; best = t; }
        }
    if (!best || *best == me.position()) return false;
    try { return me.move_towards(*best); } catch (const cambc::error&) { return false; }
}

bool at_spawn() { return mapcache::get().ally_spawn.is_set(cambc::self().position()); }

// Dash: land on the free tile within 2 that minimises score(tile), if it beats staying by at least
// `gain`. Uses the turn's single cast; walking-compatible, so it stacks with this turn's move.
template<class F>
bool dash_by(F score, int gain, const char* why) {
    const auto& kit = champ::kit();
    int slot = -1;
    for (int s = 0; s < kit.n_slots; ++s) if (kit.slots[s].kind == cambc::ability_kind::dash) slot = s;
    if (slot < 0) return false;
    auto& me = cambc::self();
    auto abilities = me.abilities();
    auto& a = abilities[slot];
    if (!a.is_ready()) return false;
    const vec2 here = me.position();
    const auto occupied = cambc::vision::champion_tiles() | cambc::vision::camp_tiles()
        | cambc::vision::teleport_tiles();
    const auto& walls = mapcache::get().walls;  // walls, holes, altars, enemy spawn: no landing
    const int base = score(here);
    std::vector<std::pair<int, vec2>> cands;
    for (int dy = -2; dy <= 2; ++dy)
        for (int dx = -2; dx <= 2; ++dx) {
            const vec2 t = here + vec2{dx, dy};
            if (t == here || !cambc::map::is_in_bounds(t) || walls.is_set(t) || occupied.is_set(t)) continue;
            const int sc = score(t);
            if (sc <= base - gain) cands.push_back({sc, t});
        }
    std::sort(cands.begin(), cands.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
    for (int i = 0; i < int(cands.size()) && i < 3; ++i) {
        try {
            if (a.use(cands[i].second)) {
                tel::emit("dash", "why", why, "gain", base - cands[i].first);
                return true;
            }
        } catch (const cambc::error&) {}  // path blocked by a wall: try the next landing
    }
    return false;
}

bool dash_along(const cambc::distance_field& f, int gain, const char* why) {
    return dash_by([&](vec2 t) { return int(f.get(t)); }, gain, why);
}

// Stun-relevant strength for cast scoring: stunning Marcella (stun immune) prevents nothing.
float stun_str(const cambc::champion& c) {
    return c.champion_name() == cambc::champion_type::marcella ? 0.0f : c.strength();
}

bool can_stun(cambc::champion_type t) {
    switch (t) {
    case cambc::champion_type::ryth: case cambc::champion_type::prism: case cambc::champion_type::tavi:
    case cambc::champion_type::ren: case cambc::champion_type::cassi: case cambc::champion_type::marcella:
        return true;
    default: return false;
    }
}

// A visible stun-capable enemy within d (Marcella is immune to stuns: then never).
bool stun_threat(int d) {
    auto& me = cambc::self();
    if (me.passive() == cambc::passive_type::stun_immunity) return false;
    for (const auto& e : S().enemies)
        if (e.is_visible() && e.is_alive() && can_stun(e.champion_name()) && dist(me.position(), e.position()) <= d) return true;
    return false;
}

// Local strength (HP x damage) of our side around us, and of the enemy within r + 1 of us.
std::pair<float, float> local_strength(int r) {
    auto& me = cambc::self();
    const vec2 p = me.position();
    float ours = me.health() * (me.strength() + me.focus()), theirs = 0;
    for (const auto& a : S().allies)
        if (a.is_visible() && a.is_alive() && a.champion_name() != me.champion_name() && dist(a.position(), p) <= r)
            ours += a.health() * (a.strength() + a.focus());
    for (const auto& e : S().enemies)
        if (e.is_visible() && e.is_alive() && dist(e.position(), p) <= r + 1) theirs += e.health() * (e.strength() + e.focus());
    return {ours, theirs};
}

bool no_enemy_in_sight() {
    for (const auto& e : S().enemies) if (e.is_visible() && e.is_alive()) return false;
    return true;
}

} // namespace

// ---------------------------------------------------------------- setup & memory

void Bot::init() {
    auto& map = mapcache::get();
    const std::uint32_t id = map.id();
    cfg::select_map(id);
    if (cfg::P.roles) {
        // Soft roles: melee champions lead fights and take contested groups; ranged ones farm.
        auto& P = cfg::P;
        const bool lead = cambc::self().attack_range() <= 1;
        P.fight_ratio *= lead ? P.lead_fight_mul : P.farm_fight_mul;
        P.contest_penalty = std::min(0.95f, P.contest_penalty * (lead ? P.lead_contest_mul : P.farm_contest_mul));
        if (!lead && !P.farm_hunt) P.hunt_bag = 0;
        tel::emit("role", "lead", lead);
    }
    tel::emit("mapid", "id", id, "table", cfg::map_entry(id) != nullptr, "ver", cfg::bot_version);
    (void)map.enemy_field();  // ~12k, on the 2x-fuel setup turn (enemy spawn test in Seen::refresh, wards)
    empty_until.assign(map.groups.size(), 0);
    avoid_until.assign(map.groups.size(), 0);
    state_checked.assign(map.groups.size(), -100);
    state_seen.assign(map.groups.size(), 0);
    // Shared-memory slot: rank of our champion type among allies (same answer in every ally process).
    std::vector<int> types;
    const auto team_all = cambc::champions(team::ally);  // 25-40k: setup turn only
    for (const auto& c : team_all) types.push_back(int(c.champion_name()));
    team_n = std::max(1, int(types.size()));
    int gem_groups = 0;
    for (const auto& g : map.groups) gem_groups += g.gems > 0;
    gems_scarce = float(gem_groups) < cfg::P.gold_scarce_frac * float(map.groups.size());
    std::sort(types.begin(), types.end());
    const int mine = int(cambc::self().champion_name());
    my_slot = int(std::find(types.begin(), types.end(), mine) - types.begin());
    if (my_slot >= int(cambc::constants::shared_memory_bytes)) my_slot = -1;
    // Buddy pairs (slots are ranks of champion types; Cassi and Issac are adjacent types).
    if (cfg::P.buddy && my_slot >= 0) {
        const int cassi = int(cambc::champion_type::cassi), issac = int(cambc::champion_type::issac);
        auto slot_of = [&](int t) { auto it = std::find(types.begin(), types.end(), t); return it == types.end() ? -1 : int(it - types.begin()); };
        if (mine == cassi || mine == issac) {
            buddy_slot = slot_of(mine == cassi ? issac : cassi);
            buddy_follow = mine == cassi;
        } else if (cfg::P.buddy >= 2) {
            std::vector<int> rest;
            for (int i = 0; i < int(types.size()); ++i) if (types[i] != cassi && types[i] != issac) rest.push_back(i);
            const int k = int(std::find(rest.begin(), rest.end(), my_slot) - rest.begin());
            const int pk = k ^ 1;
            if (pk < int(rest.size())) { buddy_slot = rest[pk]; buddy_follow = (k & 1) == 1; }
        }
        if (buddy_slot >= int(cambc::constants::shared_memory_bytes)) buddy_slot = -1;
    }
    if (cfg::P.squad && my_slot >= 0) elect_squads(team_all, types);
    (void)champ::kit();
}

// Squads, computed identically in every ally process from the team (slots = ranks of champion types).
// Leaders: strongest melee bodies; members fill the smallest squad; Cassi and Issac share one.
void Bot::elect_squads(const std::vector<cambc::champion>& team_all, const std::vector<int>& sorted_types) {
    const int n = int(sorted_types.size());
    struct B { int slot, type; bool melee; float hp; };
    std::vector<B> bs;
    for (int s = 0; s < n; ++s)
        for (const auto& c : team_all)
            if (int(c.champion_name()) == sorted_types[s]) bs.push_back({s, sorted_types[s], c.attack_range() <= 1, c.max_health()});
    if (int(bs.size()) != n) return;
    const int nsq = std::max(1, (n + cfg::P.squad_size / 2) / std::max(1, cfg::P.squad_size));
    std::vector<B> order = bs;
    std::sort(order.begin(), order.end(), [](const B& a, const B& b) {
        if (a.melee != b.melee) return a.melee;
        if (a.hp != b.hp) return a.hp > b.hp;
        return a.type < b.type;
    });
    std::vector<int> squad_of(n, -1), leaders, count(nsq, 1);
    for (int i = 0; i < nsq && i < n; ++i) { leaders.push_back(order[i].slot); squad_of[order[i].slot] = i; }
    const int cassi = int(cambc::champion_type::cassi), issac = int(cambc::champion_type::issac);
    auto slot_of = [&](int t) { for (const auto& b : bs) if (b.type == t) return b.slot; return -1; };
    for (const auto& b : order) {
        if (squad_of[b.slot] >= 0) continue;
        int q = 0;
        // Cassi and Issac stay together: follow the partner if it already has a squad.
        const int partner = b.type == cassi ? slot_of(issac) : b.type == issac ? slot_of(cassi) : -1;
        if (partner >= 0 && squad_of[partner] >= 0) q = squad_of[partner];
        else for (int i = 1; i < nsq; ++i) if (count[i] < count[q]) q = i;
        squad_of[b.slot] = q;
        ++count[q];
    }
    const int lead = leaders[std::size_t(squad_of[my_slot])];
    squad_leader = lead == my_slot ? -1 : lead;
    tel::emit("squad", "id", squad_of[my_slot], "leader", lead, "lead", squad_leader < 0, "squads", nsq);
}

// Member: the leader's claimed group (remembered for 30 rounds while the leader banks, heals or is dead).
int Bot::zone_group() {
    if (squad_leader < 0) return -1;
    const int now = int(cambc::round_number());
    const int g = (S().shm[squad_leader] & 0x7f) - 1;
    if (g >= 0 && g < int(mapcache::get().groups.size())) { zone_last = g; zone_round = now; }
    return zone_last >= 0 && now - zone_round <= 30 ? zone_last : -1;
}

// Shared-memory byte per champion: bits 0-6 = group id + 1 (0 = none), bit 7 = help wanted / co-op.
void Bot::claim(int group) {
    if (my_slot < 0) return;
    cambc::shared_memory[my_slot] = std::uint8_t(group < 0 ? 0 : ((group + 1) | (coop ? 0x80 : 0)));
}

int Bot::claim_of_other(int group) const {
    int result = 0;
    for (int i = 0; i < int(cambc::constants::shared_memory_bytes) && i < 6; ++i) {
        if (i == my_slot) continue;
        const auto b = S().shm[i];
        if ((b & 0x7f) == group + 1) result = std::max(result, (b & 0x80) ? 2 : 1);
    }
    return result;
}

// Camp-group state, readable with one original spawn tile in view (~4k fuel: a recent answer is reused
// unless `fresh`). 0 alive, 1 capture reward waiting, 2 respawning (empty_until updated), -1 not in view.
int Bot::group_state(int g, bool fresh) {
    const int now = int(cambc::round_number());
    if (!fresh && state_checked[g] >= now - 3) return state_seen[g];
    const auto& grp = mapcache::get().groups[g];
    if (std::none_of(grp.tiles.begin(), grp.tiles.end(), [](vec2 t) { return S().vis_at(t); })) return -1;
    try {
        const auto st = grp.handle.state();
        int r = 0;
        if (std::holds_alternative<cambc::map::camp_group_reward_available>(st)) r = 1;
        else if (const auto* t = std::get_if<cambc::map::camp_group_respawning>(&st)) { r = 2; mark_empty(g, now + t->timer); }
        state_checked[g] = now;
        state_seen[g] = std::int8_t(r);
        return r;
    } catch (const cambc::error& e) {
        if (e.code() != cambc::error_code::api_not_in_vision) throw;
        return -1;
    }
}

// Shared empty group, bytes 6-7: (group + 1) << 9 | (until / 8). Newest write wins; teammates copy it each turn.
namespace { constexpr int kEmptyByte = 6; }

void Bot::mark_empty(int g, int until) {
    empty_until[g] = until;
    if (!cfg::P.share_empty || g >= 127) return;
    const auto v = std::uint16_t(((g + 1) << 9) | std::min(until / 8, 511));
    if (v == std::uint16_t((S().shm[kEmptyByte] << 8) | S().shm[kEmptyByte + 1])) return;
    cambc::shared_memory[kEmptyByte] = std::uint8_t(v >> 8);
    cambc::shared_memory[kEmptyByte + 1] = std::uint8_t(v & 0xff);
    S().shm[kEmptyByte] = std::uint8_t(v >> 8);
    S().shm[kEmptyByte + 1] = std::uint8_t(v & 0xff);
}

void Bot::read_shared_empty() {
    const int v = (S().shm[kEmptyByte] << 8) | S().shm[kEmptyByte + 1];
    const int g = (v >> 9) - 1;
    if (g < 0 || g >= int(empty_until.size())) return;
    const int until = (v & 511) * 8;  // rounded down: the group may come back up to 7 rounds earlier
    if (until <= empty_until[g]) return;
    empty_until[g] = until;
    // Our target is being farmed out from under us: re-plan (unless mid-clear, which the state check handles).
    if (g == target && engage_round < 0) {
        tel::emit("drop", "group", g, "why", "shared", "d", mapcache::get().group_distance(g, cambc::self().position()));
        target = -1;
        claim(-1);
    }
}

float Bot::mitigation() const {
    // Jungle emblem cuts camp damage by 30%: active once its family's fifth shard is bought.
    static const int jungle_done = [] {
        const auto& build = cfg::build();
        for (int f = 0; f < int(build.size()); ++f) {
            const auto it = build[f];
            if (it == cambc::item_type::jungle_shard_of_strength || it == cambc::item_type::jungle_shard_of_health
                || it == cambc::item_type::jungle_shard_of_focus)
                return (f + 1) * cfg::shards_per_family;
        }
        return 1 << 20;
    }();
    return shards_bought >= jungle_done ? 0.7f : 1.0f;
}

void Bot::observe() {
    auto& me = cambc::self();
    const bool alive = me.is_alive();
    if (was_alive && !alive) {
        ++deaths;
        tel::emit("death", "gems", last_gems, "n", deaths, "target", target,
            "enemies_seen", int(S().enemies.size()));
        const int n = std::min<int>(history_n, int(history.size()));
        for (int i = n; i >= 1; --i) {  // oldest first
            const auto& s = history[(history_n - i) % history.size()];
            tel::emit("pre", "ago", i, "r", s.round, "hp", s.hp, "x", s.x, "y", s.y, "en", s.enemies,
                "ed", s.enemy_dist, "ehp", s.enemy_hp, "camps", s.camps, "bag", s.bag, "ph", s.phase);
        }
        history_n = 0;
        target = -1;
        engage_round = -1;
    }
    if (!was_alive && alive) tel::emit("respawn");
    was_alive = alive;
    if (cfg::P.share_empty) read_shared_empty();
    if (!alive) return;

    const auto gems = me.gem_count();
    if (gems > last_gems) tel::emit("gain", "gems", gems - last_gems, "bag", gems);
    if (gems < last_gems) tel::emit("bank", "gems", last_gems - gems);
    last_gems = gems;

    if (cambc::round_number() % 100 == 0)
        tel::emit("tick", "hp", int(me.health()), "gold", me.gold_count(), "bag", gems, "shards", shards_bought,
            "fuel_first", meter.first, "fuel_worst", meter.worst, "fuel_worst_round", meter.worst_round);
}

// State at the end of an alive turn: own HP, nearby enemies (sum of HP, nearest distance), camps in reach.
void Bot::record_snapshot() {
    auto& me = cambc::self();
    if (!me.is_alive()) return;
    const vec2 p = me.position();
    int en = 0, ed = 99, ehp = 0, camps = 0;
    for (const auto& e : S().enemies) {
        if (!e.is_visible() || !e.is_alive()) continue;
        const int d = dist(p, e.position());
        if (d > 8) continue;
        ++en;
        ed = std::min(ed, d);
        ehp += int(e.health());
    }
    for (const auto& [tile, hp] : S().camp_hp) camps += hp > 0 && dist(p, tile) <= 3;
    history[history_n++ % history.size()] = {int(cambc::round_number()), int(me.health()), p.x, p.y,
        en, ed, ehp, camps, int(me.gem_count()), tel::phase};
}

// ---------------------------------------------------------------- behaviours

// Our own lock on an altar keeps it usable for us (owner's team can tribute) and unusable for the
// enemy, who also can't place their lock on it (one lock per altar) until they break ours (3 hits).
void Bot::place_lock(bool home) {
    auto& me = cambc::self();
    const auto lock_t = cambc::consumable_type::altar_lock;
    if (home && me.can_buy(lock_t)) me.buy(lock_t);
    if (me.consumables()[lock_t].count() == 0) return;
    const auto locked = cambc::vision::altar_lock_tiles();
    std::vector<std::uint8_t> bits(cambc::bitboard::linear_buffer_size());
    locked.export_linear_buffer(bits);
    for (auto altar : mapcache::get().altars) {
        if (dist(me.position(), altar) > 2) continue;
        if (Seen::bit(bits, std::size_t(altar.y) * S().width + altar.x)) continue;
        try {
            me.consumables()[lock_t].use(altar);
            tel::emit("placelock", "x", altar.x, "y", altar.y);
        } catch (const cambc::error& e) {
            tel::emit("placelockfail", "code", int(e.code()));
        }
        return;
    }
}


void Bot::shop() {
    auto& me = cambc::self();
    while (true) {
        const auto& build = cfg::build();
        const int family = std::min<int>(shards_bought / cfg::shards_per_family, int(build.size()) - 1);
        auto item = build[family];
        // Strength items sit 2 before the same family's focus items (sdk item_type enum layout).
        const auto idx = static_cast<std::uint32_t>(static_cast<cambc::item_type::enum_type>(item));
        if (cfg::P.stat_retarget && idx % 6 == 0 && champ::focus_main()) item = cambc::item_type(idx + 2);
        if (me.gold_count() < item.cost() || !me.can_buy(item)) break;
        me.buy(item);
        ++shards_bought;
    }
}

// Only fights enemies already in reach; never chases. Returns true if the turn was used.
bool Bot::fight_champions() {
    try {
        return fight_champions_inner();
    } catch (const cambc::error& e) {
        if (e.code() != cambc::error_code::api_not_in_vision) throw;
        return false;  // target slipped out of vision (bush, death) mid-turn
    }
}

bool Bot::fight_champions_inner() {
    auto& me = cambc::self();
    const cambc::champion* best = nullptr;
    for (const auto& e : S().enemies) {
        if (!e.is_visible() || !e.is_alive()) continue;
        if (dist(me.position(), e.position()) > std::max(me.attack_range(), 4)) continue;
        if (cfg::P.hunt_bag > 0) {  // carriers first: a kill takes their bag
            auto value = [](const cambc::champion& c) { return c.health() - 15.0f * float(c.gem_count()); };
            if (!best || value(e) < value(*best)) best = &e;
        } else if (!best || e.health() < best->health()) best = &e;
    }
    bool can_finish = best && best->health() <= me.strength() * 2 + me.focus() * 2;
    if (best && cfg::P.stand_ratio > 0 && !can_finish) {
        // Running at equal speed from a dasher only gives it free hits: stand and fight when the local fight is close.
        const auto [ours, theirs] = local_strength(cfg::P.threat_radius);
        if (ours >= cfg::P.stand_ratio * theirs) can_finish = true;  // treated as a fight we take (no disengage/flee)
    }
    // Outmatched locally (counting every ally and enemy nearby, not just the weakest enemy): leave
    // now, at any HP, unless a kill is available this turn. Also covers farming with enemies close.
    if (cfg::P.disengage_ratio > 0 && !can_finish && !at_spawn()) {  // our spawn: enemies cannot enter it
        const int r = cfg::P.threat_radius;
        float ehp = 0, ahp = 0;
        int nearest = 99;
        for (const auto& e : S().enemies) {
            if (!e.is_visible() || !e.is_alive()) continue;
            const int d = dist(me.position(), e.position());
            if (d <= r) { ehp += e.health(); nearest = std::min(nearest, d); }
        }
        // Equal move speed: once an enemy is in reach, running only gives it free hits. Leave early or not at all.
        if (ehp > 0 && nearest >= cfg::P.disengage_min_dist) {
            ahp = me.health();
            for (const auto& a : S().allies)
                if (a.is_visible() && a.is_alive() && !(a.position() == me.position())
                    && dist(me.position(), a.position()) <= r) ahp += a.health();
            if (ahp < ehp * cfg::P.disengage_ratio) {
                if (cfg::P.fire_tribute && fire_tribute()) return true;
                tel::phase = "disengage";
                if (target >= 0) { avoid_until[target] = int(cambc::round_number()) + 20; claim(-1); }
                target = -1;
                engage_round = -1;
                tel::emit("disengage", "hp", me.health(), "ally_hp", ahp, "enemy_hp", ehp, "d", nearest);
                mapcache::step_along(mapcache::get().spawn_field());
                if (cfg::P.dash_escape) dash_along(mapcache::get().spawn_field(), 2, "escape");
                return true;
            }
        }
    }
    // Join a teammate's fight nearby when the combined side is favourable (kills pay bag + gold).
    if (!best && cfg::P.join_radius > 0) {
        const cambc::champion* pick = nullptr;
        int pick_d = 99;
        for (const auto& e : S().enemies) {
            if (!e.is_visible() || !e.is_alive()) continue;
            const int d = dist(me.position(), e.position());
            if (d > cfg::P.join_radius || d >= pick_d) continue;
            bool contested = false;
            for (const auto& a : S().allies)
                contested |= a.is_visible() && a.is_alive() && !(a.position() == me.position())
                    && dist(a.position(), e.position()) <= 3;
            if (contested) { pick = &e; pick_d = d; }
        }
        if (pick) {
            const vec2 at = pick->position();
            float ahp = dist(me.position(), at) <= cfg::P.join_radius ? me.health() : 0.0f, ehp = 0;
            for (const auto& a : S().allies)
                if (a.is_visible() && a.is_alive() && !(a.position() == me.position())
                    && dist(a.position(), at) <= cfg::P.join_radius) ahp += a.health();
            for (const auto& e : S().enemies)
                if (e.is_visible() && e.is_alive() && dist(e.position(), at) <= cfg::P.join_radius) ehp += e.health();
            if (ahp >= ehp * cfg::P.join_ratio) {
                tel::phase = "join";
                const bool moved = approach(*pick);
                if (dist(me.position(), pick->position()) <= me.attack_range()) strike(*pick, moved, stun_str(*pick));
                return true;
            }
        }
    }
    if (!best && (cfg::P.hunt_bag > 0 || cfg::P.endgame_guard) && hunt()) return true;
    if (!best) return false;
    // An enemy whose bag would win them the game is worth any trade.
    const bool must_stop = cfg::P.endgame_guard && S().score_them + int(best->gem_count()) >= 1000;
    bool winning = me.health() >= best->health() * cfg::P.fight_ratio || can_finish || must_stop;
    if (cfg::P.fight_local > 0 && !can_finish && !must_stop) {
        // Decide on the whole local fight, not on the weakest enemy: commit while our side is stronger, otherwise
        // leave now, at any HP (staying to farm next to a stronger group is how v12 lost collision/pilgrimage).
        const auto [ours, theirs] = local_strength(cfg::P.threat_radius);
        winning = ours >= cfg::P.fight_local * theirs;
        if (!winning) {
            if (cfg::P.fire_tribute && fire_tribute()) return true;
            tel::phase = "outnumbered";
            if (target >= 0 && engage_round < 0) { claim(-1); target = -1; }
            tel::emit("outnumbered", "ours", int(ours / 1000), "theirs", int(theirs / 1000), "hp", int(me.health()));
            mapcache::step_along(mapcache::get().spawn_field());
            if (cfg::P.dash_escape) dash_along(mapcache::get().spawn_field(), 2, "escape");
            return true;
        }
    }
    if (!winning && me.health() < me.max_health() * cfg::P.flee_frac && !at_spawn()) {
        if (cfg::P.fire_tribute && fire_tribute()) return true;
        tel::phase = "flee";
        mapcache::step_along(mapcache::get().spawn_field());
        if (cfg::P.dash_escape) dash_along(mapcache::get().spawn_field(), 2, "escape");
        tel::emit("flee", "hp", me.health(), "enemy_hp", best->health());
        return true;
    }
    if (!winning) return false;
    tel::phase = "pvp";
    strike(*best, false, stun_str(*best));
    return !me.can_attack();
}

// Chase a visible enemy carrier: a kill moves its whole bag (plus 50g) to us. Only with a local
// strength edge around the prey, and with relaxed limits if its bag would win the enemy the game.
bool Bot::hunt() {
    auto& me = cambc::self();
    const vec2 p = me.position();
    const cambc::champion* prey = nullptr;
    int prey_bag = 0;
    bool critical = false;
    for (const auto& e : S().enemies) {
        if (!e.is_visible() || !e.is_alive() || dist(p, e.position()) > cfg::P.hunt_radius) continue;
        const int bag = int(e.gem_count());
        const bool wins = cfg::P.endgame_guard && S().score_them + bag >= 1000 && bag > 0;
        const int need = wins ? 1 : (cfg::P.hunt_bag > 0 ? cfg::P.hunt_bag : 1 << 20);
        if (bag < need || bag <= prey_bag) continue;
        prey = &e; prey_bag = bag; critical = wins;
    }
    if (!prey) { hunt_prey = -1; return false; }
    if (me.health() < me.max_health() * (critical ? 0.2f : cfg::P.hunt_hp)) return false;
    const int r = cfg::P.threat_radius;
    const vec2 at = prey->position();
    float ours = 0, theirs = 0;
    if (dist(p, at) <= r) ours += me.health() * (me.strength() + me.focus());
    for (const auto& a : S().allies)
        if (a.is_visible() && a.is_alive() && !(a.position() == p) && dist(a.position(), at) <= r)
            ours += a.health() * (a.strength() + a.focus());
    if (dist(p, at) > r) ours += me.health() * (me.strength() + me.focus());  // we arrive too
    for (const auto& e : S().enemies)
        if (e.is_visible() && e.is_alive() && dist(e.position(), at) <= r) theirs += e.health() * (e.strength() + e.focus());
    if (ours < (critical ? 0.35f : cfg::P.hunt_share) * (ours + theirs)) return false;
    tel::phase = "hunt";
    if (hunt_prey != int(prey->champion_name())) {
        hunt_prey = int(prey->champion_name());
        tel::emit("hunt", "bag", prey_bag, "d", dist(p, at), "critical", critical);
    }
    if (target >= 0) { claim(-1); target = -1; engage_round = -1; }
    const bool moved = approach(*prey);
    if (cfg::P.dash_chase && prey->is_visible() && dist(me.position(), prey->position()) > me.attack_range()) {
        const vec2 pp = prey->position();
        dash_by([&](vec2 t) { return dist(t, pp); }, 1, "chase");
    }
    if (prey->is_visible() && dist(me.position(), prey->position()) <= me.attack_range())
        strike(*prey, moved, stun_str(*prey));
    return true;
}

// Ward up to 2 tiles toward the enemy spawn: our own vision plus the ward's (radius 6) sees ganks coming,
// so the leave/disengage rules fire before contact, when leaving still works (equal move speed).
void Bot::place_ward_forward() {
    const int now = int(cambc::round_number());
    if (now - last_ward_round < cfg::P.ward_every) return;
    last_ward_round = now;
    auto& me = cambc::self();
    auto& map = mapcache::get();
    const vec2 p = me.position();
    // Plan spots (gank paths into our camps) within placement range and not already warded by us.
    if (cfg::P.ward_mode == 2 && plan::get().ok) {
        const auto ours = cambc::vision::ward_tiles(team::ally).positions();
        for (auto spot : plan::get().wards) {
            if (dist(p, spot) > int(cambc::constants::ward_placement_radius)) continue;
            if (std::any_of(ours.begin(), ours.end(), [&](vec2 w) { return dist(w, spot) <= 2; })) continue;
            try { if (me.place_ward(spot)) return; } catch (const cambc::error&) {}
        }
    }
    const auto& ef = map.enemy_field();
    vec2 best = p;
    int best_d = ef.get(p);
    for (int dy = -2; dy <= 2; ++dy)
        for (int dx = -2; dx <= 2; ++dx) {
            const vec2 t = p + vec2{dx, dy};
            if (!cambc::map::is_in_bounds(t) || map.walls.is_set(t)) continue;
            const int d = ef.get(t);
            if (d < best_d) { best_d = d; best = t; }
        }
    try { me.place_ward(best); } catch (const cambc::error&) {}
}

// Tribute instead of running when next to an altar and the channel can finish: damage does not cancel
// it, and banked gems are safe even if we die right after (the killer then gets 50g, not our bag).
// Healer kit (Willow): heal the most-injured visible ally in range when most of the heal would land.
// Uses this turn's single cast, so it only fires for real missing HP.
void Bot::heal_allies() {
    const auto& kit = champ::kit();
    int slot = -1;
    for (int s = 0; s < kit.n_slots; ++s) if (kit.slots[s].kind == cambc::ability_kind::heal) slot = s;
    if (slot < 0) return;
    auto& me = cambc::self();
    auto abilities = me.abilities();
    auto& a = abilities[slot];
    if (!a.is_ready()) return;
    const cambc::champion* best = nullptr;
    float best_missing = 0;
    for (const auto& c : S().allies) {
        if (!c.is_visible() || !c.is_alive() || c.position() == me.position()) continue;
        if (dist(me.position(), c.position()) > int(kit.slots[slot].range)) continue;
        const float missing = c.max_health() - c.health();
        if (missing > best_missing) { best_missing = missing; best = &c; }
    }
    if (!best || best_missing < a.heal_amount() * 0.7f) return;
    try {
        if (a.use(*best)) tel::emit("heal", "missing", best_missing);
    } catch (const cambc::error&) {}
}

bool Bot::fire_tribute() {
    auto& me = cambc::self();
    const int bag = int(me.gem_count());
    if (bag == 0) return false;
    const vec2 p = me.position();
    const int ticks = std::max(1, (bag + 9) / 10);
    float edmg = 0;
    bool stunner = false;
    for (const auto& e : S().enemies) {
        if (!e.is_visible() || !e.is_alive() || dist(p, e.position()) > 4) continue;
        edmg += e.strength() + e.focus();
        stunner |= can_stun(e.champion_name());
    }
    const bool immune = me.passive() == cambc::passive_type::stun_immunity;  // Marcella
    if (stunner && !immune && ticks > cfg::P.fire_stun_ticks) return false;
    if (me.health() <= edmg * float(ticks + 1) * cfg::P.fire_margin) return false;
    const auto locks = cambc::vision::altar_locks(team::enemy);
    for (auto altar : mapcache::get().altars) {
        if (dist(p, altar) > cambc::constants::submit_gems_range) continue;
        if (std::any_of(locks.begin(), locks.end(), [&](const auto& l) { return l.position() == altar; })) continue;
        try {
            me.submit_gems(altar);
            tel::emit("firetribute", "gems", bag, "ticks", ticks, "edmg", int(edmg), "hp", int(me.health()));
            return true;
        } catch (const cambc::error&) {}
    }
    return false;
}

// Wake a strong camp that an enemy stands within 3 of, from exactly 4 tiles (outside the camp's range):
// awake camps hit the nearest champion in range, so it hits them (Elk 60, Monolith 200 per round).
bool Bot::aggro_redirect() {
    auto& me = cambc::self();
    if (target >= 0 && engage_round >= 0) return false;  // mid-clear
    const auto& kit = champ::kit();
    int slot = -1;
    for (int s = 0; s < kit.n_slots; ++s) {
        const auto k = kit.slots[s].kind;
        if ((k == cambc::ability_kind::damage || k == cambc::ability_kind::cc) && kit.slots[s].range >= 4) slot = s;
    }
    if (slot < 0) return false;
    auto abilities = me.abilities();
    if (!abilities[slot].is_ready()) return false;
    const vec2 p = me.position();
    for (std::size_t i = 0; i < S().camps.size(); ++i) {
        // Start-of-turn snapshot (tile, HP): a camp killed earlier this turn has left vision and would throw.
        const auto& [cp, hp] = S().camp_hp[i];
        if (hp <= 0 || dist(p, cp) != 4 || !S().camp_at(cp)) continue;
        const auto& c = S().camps[i];
        if (champ::camp_strength(c.kind()) < cfg::P.aggro_min_str) continue;
        int ed = 99;
        for (const auto& e : S().enemies)
            if (e.is_visible() && e.is_alive()) ed = std::min(ed, dist(e.position(), cp));
        if (ed > 3) continue;
        bool ally_closer = false;  // never redirect onto a teammate
        for (const auto& a : S().allies)
            ally_closer |= a.is_visible() && a.is_alive() && !(a.position() == p) && dist(a.position(), cp) <= ed;
        if (ally_closer) continue;
        try {
            if (c.is_visible() && abilities[slot].use(c)) {
                tel::emit("aggro", "str", int(champ::camp_strength(c.kind())), "enemy_d", ed);
                return true;
            }
        } catch (const cambc::error&) {}
    }
    return false;
}

bool Bot::bank_gems(bool force) {
    auto& me = cambc::self();
    if (me.gem_count() == 0) return false;
    auto& map = mapcache::get();
    const auto& field = map.altar_field();
    const int d = field.get(me.position());
    if (!force && d > cfg::P.bank_detour) return false;
    // An enemy altar lock blocks tributes until it takes 3 basic attacks. Skipping locked altars
    // (as v3 did) let platform opponents lock us out of banking for the rest of the game.
    const bool in_range = std::any_of(map.altars.begin(), map.altars.end(),
        [&](vec2 a) { return dist(me.position(), a) <= int(cambc::constants::submit_gems_range); });
    const auto locks = in_range ? cambc::vision::altar_locks(team::enemy) : std::vector<cambc::altar_lock>{};
    for (auto altar : map.altars) {
        if (dist(me.position(), altar) > cambc::constants::submit_gems_range) continue;
        const auto lock = std::find_if(locks.begin(), locks.end(), [&](const auto& l) { return l.position() == altar; });
        if (lock != locks.end()) {
            if (!me.can_attack()) return true;  // hold position; hit it next turn
            try {
                me.attack(*lock);
                tel::emit("unlock", "x", altar.x, "y", altar.y, "bag", me.gem_count());
                return true;
            } catch (const cambc::error& e) {
                tel::emit("unlockfail", "code", int(e.code()));
                continue;
            }
        }
        if (cfg::P.tribute_guard && me.gem_count() > 10 && stun_threat(5)) {
            // A stun cancels the channel and the stunner's team then kills the carrier: go home first.
            tel::emit("tributeguard", "bag", me.gem_count());
            mapcache::step_along(map.spawn_field());
            if (cfg::P.dash_escape) dash_along(map.spawn_field(), 2, "escape");
            return true;
        }
        try {
            me.submit_gems(altar);
            tel::emit("tribute", "gems", me.gem_count());
            return true;
        } catch (const cambc::error& e) {
            tel::emit("tributefail", "code", int(e.code()));
        }
    }
    const bool stepped = mapcache::step_along(field);
    if (cfg::P.dash_travel && field.get(me.position()) >= cfg::P.dash_travel_min && no_enemy_in_sight())
        dash_along(field, 2, "travel");
    return stepped;
}

// Approach, fight and capture the current target. Returns false when the target is finished/invalid.
bool Bot::fight_camp() {
    auto& me = cambc::self();
    auto& map = mapcache::get();
    const auto& g = map.groups[target];
    const int now = int(cambc::round_number());
    auto live = live_camps_of(g);
    on_target_round = now;

    if (live.empty()) {
        bool all_visible = true;
        for (auto t : g.tiles) all_visible &= S().vis_at(t);
        const bool on = on_tiles(g, me.position());
        int st = -1;
        if (cfg::P.state_peek) {
            // One spawn tile in view answers it: drop a respawning group now instead of walking onto it.
            st = group_state(target, on);
            if (st == 1 && on) return true;  // hold for capture
            if (st == 0 && all_visible && on) mark_empty(target, now + g.respawn);  // as before: nothing left here
            else if (st != 2) return mapcache::step_along(map.group_field(target)) || true;
        } else {
            if (!all_visible || !on) return mapcache::step_along(map.group_field(target)) || true;
            st = group_state(target, true);
            if (st == 1) return true;  // hold for capture
            if (st != 2) mark_empty(target, now + g.respawn);
        }
        if (engage_round >= 0)
            tel::emit("cleared", "group", target, "turns", now - engage_round,
                "hp_lost", engage_hp - me.health(), "pred", engage_pred);
        else
            tel::emit("drop", "group", target, "why", "empty", "d", map.group_distance(target, me.position()));
        target = -1;
        engage_round = -1;
        return false;
    }

    // Kill order: most strength per HP first.
    std::sort(live.begin(), live.end(), [](const cambc::camp* a, const cambc::camp* b) {
        return champ::camp_strength(a->kind()) * b->health() > champ::camp_strength(b->kind()) * a->health();
    });

    // Retreat once engaged and hurt: stepping out of range resets aggro and camps never regenerate.
    if (engage_round >= 0 && me.health() < me.max_health() * cfg::P.retreat_frac) {
        avoid_until[target] = now + 40;
        tel::phase = "retreat";
        tel::emit("retreat", "group", target, "hp", me.health(), "turns", now - engage_round);
        target = -1;
        engage_round = -1;
        mapcache::step_along(map.spawn_field());
        if (cfg::P.dash_escape) dash_along(map.spawn_field(), 2, "escape");
        return true;
    }

    // Prefer the first monster in kill order that is already in range.
    auto in_range = [&](const cambc::camp* c) {
        return c->is_visible() && dist(me.position(), c->position()) <= me.attack_range();
    };
    const cambc::camp* tgt = nullptr;
    for (auto* c : live) if (in_range(c)) { tgt = c; break; }

    bool moved = false;
    if (!tgt) {
        // Far: follow the cached field to the group. Close: walk to the nearest free tile within
        // attack range of the first monster (the field ends on spawn tiles, which may be out of reach).
        if (map.group_field(target).get(me.position()) > 3) {
            moved = mapcache::step_along(map.group_field(target));
            if (cfg::P.dash_travel && map.group_field(target).get(me.position()) >= cfg::P.dash_travel_min
                && no_enemy_in_sight())
                dash_along(map.group_field(target), 2, "travel");
        }
        else moved = approach(*live[0]);
        for (auto* c : live) if (in_range(c)) { tgt = c; break; }
        if (!tgt || champ::kit().ranged) {
            // Ranged champions cannot attack after moving; non-exclusive spells may still land.
            if (tgt && moved) cast_best(*tgt, true, champ::camp_strength(tgt->kind()));
            return true;
        }
    }
    if (engage_round < 0 && coop && !helper_near()) return true;  // wait in range for the team
    if (engage_round < 0) {
        engage_round = now;
        engage_hp = me.health();
    }
    strike(*tgt, moved, champ::camp_strength(tgt->kind()));
    last_strike = now;
    return true;
}

void Bot::choose_target(bool retarget) {
    auto& me = cambc::self();
    auto& map = mapcache::get();
    const int now = int(cambc::round_number());
    const float str = me.strength(), focus = me.focus();
    const float dpt = std::max(1.0f, champ::dpt(str, focus));

    // Score every group; reject unsafe ones with the closed-form estimate (cheap enough for all groups).
    // Pass 0: solo-safe groups, plus joining allies who asked for help. Pass 1 (nothing found): ask for help
    // on a gem objective. Pass 2 (still nothing): gold camps at gold_floor.
    const float floor_hp = me.max_health() * cfg::P.safety_frac;
    int allies = 0;  // visible allies incl. us
    for (const auto& c : S().allies) allies += c.is_visible() && c.is_alive();
    const int team_help = std::clamp(allies, 1, 3);

    const auto& pl = plan::get();
    const bool table = pl.ok && pl.groups == int(map.groups.size());

    // Soft clustering: anchors of the groups teammates have claimed.
    std::array<vec2, 6> mates{};
    int n_mates = 0;
    if (cfg::P.cluster_bonus > 0)
        for (int i = 0; i < 6; ++i) {
            const int mg = (S().shm[i] & 0x7f) - 1;
            if (i != my_slot && mg >= 0 && mg < int(map.groups.size())) mates[n_mates++] = map.groups[mg].anchor;
        }

    const int zone = zone_group();  // squad member: farm around the leader's group
    std::array<int, 6> claims{};
    int n_claims = 0;
    if (cfg::P.skip_behind)
        for (int i = 0; i < 6; ++i) {
            const int cg = (S().shm[i] & 0x7f) - 1;
            if (i != my_slot && cg >= 0 && cg < int(map.groups.size())) claims[n_claims++] = cg;
        }
    if (squad_leader >= 0) opening_used = true;  // members skip the draft's opening and go with their leader

    // First choice: the draft's opening assignment (a pair shares a group as co-op).
    if (cfg::P.plan_opening && !opening_used && !retarget) {
        opening_used = true;
        const int e = table ? pl.open[std::size_t(me.champion_name()) % plan::kTypes] : 0;
        const int g = (e & 0x7f) - 1;
        if (g >= 0 && g < int(map.groups.size()) && claim_of_other(g) != 1) {
            target = g;
            coop = (e & 0x80) != 0;
            engage_pred = 0;
            progress_target = -1;
            tel::emit("goal", "group", target, "plan", 1, "coop", coop, "gems", map.groups[target].gems);
            return;
        }
    }

    const int cur = retarget ? target : -1;
    float cur_score = 0;
    // Squad member: first only groups around the leader's; if none is safe, anywhere (never idle or stack up).
    for (int zt = 0; zt < (zone >= 0 && !retarget ? 2 : 1); ++zt) {
    const int z = zt == 0 ? zone : -1;
    for (int pass = 0; pass < (retarget ? 1 : gems_scarce ? 3 : 2); ++pass) {
        int best = -1;
        float best_score = 0, best_dmg = 0;
        int best_turns = 0;
        bool best_coop = false, complete = true;
        for (const auto& g : map.groups) {
            if (cambc::fuel_remaining() < 30'000) { complete = false; break; }  // hard floor: finish the turn safely
            if (now < empty_until[g.id] || now < avoid_until[g.id]) continue;
            // Walled-off groups (ambush 5 and 7): unreachable from both spawns, or by our path field. v12 picked
            // them first (Chebyshev distance before the field existed) and stood still 17 rounds each time.
            if (table && pl.da[g.id] == 255 && pl.de[g.id] == 255) continue;
            if (map.has_group_field(g.id) && map.group_distance(g.id, me.position()) >= 65535) continue;
            float dmul = 1.0f;
            if (cfg::P.contest_penalty > 0 && table) {
                if (cfg::P.contest_slope > 0) {
                    // Sliding: how deep into the enemy half, 0 at the midline, 1 at their spawn.
                    const float da = pl.da[g.id], de = pl.de[g.id];
                    const float depth = (da - de) / std::max(1.0f, da + de);
                    dmul *= 1.0f - cfg::P.contest_penalty * std::clamp(depth * cfg::P.contest_slope, 0.0f, 1.0f);
                } else if (int(pl.de[g.id]) + cfg::P.contest_margin < int(pl.da[g.id])) {
                    dmul *= 1.0f - cfg::P.contest_penalty;
                }
            }
            if (dmul <= 0) continue;
            // Re-scoring while walking: compare like with like. The current target's distance is a path distance;
            // groups without a field only have the (shorter) Chebyshev bound, which made v13 switch 36x a game.
            if (retarget && g.id != cur && !map.has_group_field(g.id)) continue;
            if (z >= 0 && g.id != z && dist(g.anchor, map.groups[z].anchor) > cfg::P.squad_radius) continue;
            for (int i = 0; i < n_mates; ++i)
                if (dist(mates[i], g.anchor) <= cfg::P.cluster_radius) { dmul *= 1.0f + cfg::P.cluster_bonus; break; }
            if (cfg::P.skip_behind && n_claims > 0) {
                // A teammate's group lies on our way to this one (its live camps block lanes like rows'): skip it.
                const int dg = map.group_distance(g.id, me.position());
                bool behind = false;
                for (int i = 0; i < n_claims && !behind; ++i) {
                    const int h = claims[i];
                    if (h == g.id) continue;
                    const int dh = map.group_distance(h, me.position());
                    behind = dh < dg && dh + dist(map.groups[h].anchor, g.anchor) <= dg + 2;
                }
                if (behind) continue;
            }
            const int other = g.id == z && cfg::P.squad_join ? 2 : claim_of_other(g.id);  // squad_join: the leader's group is always joinable
            if (other == 1) continue;                       // someone is soloing it
            const bool join = other == 2;
            if (pass >= 1 && join) continue;
            if (pass == 1 && g.gems == 0) continue;         // only ask for help on gem objectives
            // Big objectives (monolith, 200+ gems): a help call gathers the whole team.
            const bool big = g.has_monolith || g.gems >= 200;
            // Best case (no clear time): skip groups that cannot beat the current best.
            // Path distance once the group's field exists; before that, from spawn, the draft's table.
            const float travel = float(!map.has_group_field(g.id) && cfg::P.plan_table && table && at_spawn()
                ? int(pl.da[g.id]) : map.group_distance(g.id, me.position()));
            // Gems only count once tributed: the walk from the group to an altar is part of the trip.
            const float extra = float(cfg::P.capture_turns)
                + (cfg::P.altar_weight > 0 && table ? cfg::P.altar_weight * float(std::min<int>(pl.dalt[g.id], 60)) : 0.0f);
            // Pass 2 (last resort, no gem camp possible solo or with help): gold counts at least gold_floor.
            // On contest/stampede-like maps gold camps buy shards until the gem objective becomes possible,
            // and lifetime gold decides a 0-0 game.
            const float gw = pass == 2 ? std::max(cfg::P.gold_weight, cfg::P.gold_floor) : cfg::P.gold_weight;
            const float value = float(g.gems) + gw * float(g.gold);
            const float bonus = (join ? cfg::P.coop_bonus : 1.0f) * dmul;
            if (g.id != cur && bonus * value / (travel + extra) <= best_score) continue;
            bool all_seen = true, any_seen = false, any_alive = false;
            for (auto t : g.tiles) {
                const bool v = S().vis_at(t);
                all_seen &= v; any_seen |= v; any_alive |= S().camp_at(t);
            }
            champ::SimResult est;
            const int st = !any_alive && (all_seen || (cfg::P.state_peek && any_seen)) ? group_state(g.id, false) : 0;
            if (st == 2 || (st == 0 && !any_alive && all_seen)) continue;  // respawning
            if (st == 1) {
                est.finished = true;  // capture reward waiting: a free target
            } else {
                auto& ms = monsters_of(g);
                const int helpers = (join || pass == 1) ? (big ? team_n : team_help) : 1;  // requester and joiner must agree
                est = champ::estimate(ms, str, focus, mitigation(), dpt, helpers, cfg::P.pack_discount);
            }
            const float dmg = est.damage * cfg::P.sim_dmg_fudge;
            if (!est.finished || me.health() - dmg < floor_hp) continue;
            // Answering a help call (bonus) unblocks a teammate.
            const float score = bonus * value / (travel + float(est.turns) + extra);
            if (g.id == cur) cur_score = score;
            if (score > best_score) {
                best_score = score; best = g.id; best_dmg = dmg; best_turns = est.turns; best_coop = join || pass == 1;
            }
        }
        if (retarget) {
            // Keep walking unless the best is clearly better than what is left of the current trip.
            if (!complete || best < 0 || best == cur || best_score <= cfg::P.retarget_gain * cur_score) return;
            tel::emit("drop", "group", cur, "why", "retarget", "d", map.group_distance(cur, me.position()));
        }
        if (best >= 0) {
            target = best;
            coop = best_coop;
            engage_pred = best_dmg;
            progress_target = -1;  // a new trip: restart stuck detection even if this group was a target before
            zone_pick = z >= 0;
            tel::emit("goal", "group", target, "pred_dmg", best_dmg, "turns", best_turns, "gems", map.groups[target].gems,
                "gold", map.groups[target].gold, "hp", me.health(), "coop", coop);
            return;
        }
    }
    }  // zone tries
    target = -1;
    coop = false;
}

void Bot::act() {
    auto& me = cambc::self();
    auto& map = mapcache::get();

    if (!me.is_alive()) { shop(); claim(-1); return; }
    if (me.is_recalling() || me.is_submitting_gems() || me.is_teleporting()) return;

    const bool home = at_spawn();
    if (cfg::P.place_locks) place_lock(home);
    if (home || cfg::P.shop_anywhere) shop();  // can_buy fails away from spawn, except for Tavi (passive)
    if (cfg::P.ward_mode && !home) place_ward_forward();

    // Our bag wins the game: tribute now. The channel is not cancelled by damage, only by stun/death/lock.
    if (cfg::P.endgame_bank && me.gem_count() > 0 && S().score_us + int(me.gem_count()) >= 1000) {
        tel::phase = "winbank";
        if (bank_gems(true)) return;
    }

    if (cfg::P.heal_allies) heal_allies();
    mark("champions");
    if (fight_champions()) return;
    if (cfg::P.aggro_redirect && aggro_redirect()) return;

    // Heal on spawn (turn-end healing) before heading out again.
    if (home && me.health() < me.max_health() * cfg::P.heal_frac) { claim(-1); return; }

    mark("recall");
    const bool engaged = engage_round >= 0 && target >= 0;
    // Low HP and not mid-fight: go home. Recall if spawn is far; damage cancels a recall.
    // Also go shopping with an empty bag and a full purse (on quiet maps nobody is ever sent home).
    bool shop_trip = !home && me.gem_count() == 0 && cfg::P.shop_trip_gold > 0
        && int(me.gold_count()) >= cfg::P.shop_trip_gold;
    // Merged trips: v13 went home after almost every tribute (empty bag + 300 gold after a clear or two). Go only when the
    // trip also heals, or for a big purse; otherwise the gold waits for the next trip home.
    if (shop_trip && cfg::P.shop_merge && me.health() >= me.max_health() * cfg::P.shop_merge_hp
        && int(me.gold_count()) < 2 * cfg::P.shop_trip_gold) shop_trip = false;
    // Quiet area (no enemy seen for safe_rounds): keep chaining camps down to recall_safe; the clear estimate still
    // refuses any camp we cannot finish with HP to spare. Enemies around: the usual, earlier recall (lower HP = picked off).
    const bool quiet = no_enemy_in_sight() && int(cambc::round_number()) - last_enemy_round > cfg::P.safe_rounds;
    const float rfrac = cfg::P.recall_safe > 0 && quiet ? cfg::P.recall_safe : cfg::P.recall_frac;
    if (!engaged && (me.health() < me.max_health() * rfrac || shop_trip)) {
        bool threatened = false;
        for (const auto& [tile, hp] : S().camp_hp) threatened |= hp > 0 && dist(me.position(), tile) <= 3;
        for (const auto& e : S().enemies) threatened |= e.is_visible() && dist(me.position(), e.position()) <= 5;
        // Last turn's recall was cancelled by damage from something we cannot see (an enemy in a bush:
        // ambush, v10 lost Stellar and Tavi re-channelling in place). Walk away instead.
        const int now_r = int(cambc::round_number());
        threatened |= recall_round == now_r - 1 && me.health() < recall_hp;
        if (bank_gems(false)) return;
        if (!threatened && map.spawn_field().get(me.position()) > 8) {
            try {
                me.recall();
                recall_round = now_r;
                recall_hp = me.health();
                tel::emit("recall", "hp", me.health(), "bag", me.gem_count(), "shop", shop_trip);
            } catch (const cambc::error&) {
                mapcache::step_along(map.spawn_field());  // stunned ("cannot act"): v11 lost the rest of the turn here
            }
        } else {
            mapcache::step_along(map.spawn_field());
            if (cfg::P.dash_escape && threatened) dash_along(map.spawn_field(), 2, "escape");
        }
        claim(-1);
        return;
    }

    mark("bank");
    int near_enemy = 1 << 20;
    for (const auto& e : S().enemies)
        if (e.is_visible() && e.is_alive()) near_enemy = std::min(near_enemy, dist(me.position(), e.position()));
    const int now_b = int(cambc::round_number());
    if (near_enemy < (1 << 20)) last_enemy_round = now_b;
    const bool safe = now_b - last_enemy_round > cfg::P.safe_rounds;
    const int cap = safe ? std::max(cfg::P.bag_cap, cfg::P.bag_cap_safe) : cfg::P.bag_cap;
    if (cfg::P.bag_threat > 0 && near_enemy <= cfg::P.threat_radius + 3 && int(me.gem_count()) >= cfg::P.bag_threat
        && bank_gems(true)) {
        tel::emit("threatbank", "bag", me.gem_count(), "d", near_enemy);
        return;
    }
    if (!engaged && int(me.gem_count()) >= cap && bank_gems(true)) return;
    if (!engaged && bank_gems(false)) return;

    // Stuck detection. Walking: no new closest approach to the target in 15 turns (catches
    // sideways oscillation around blocked corridors). Engaged: no hit landed for 12 turns.
    if (target >= 0) {
        const int now = int(cambc::round_number());
        if (target != progress_target) { progress_target = target; best_fd = 1 << 20; best_fd_round = now; }
        bool stuck = false;
        if (engage_round < 0) {
            // Path distances only: before the group's field exists group_distance is the Chebyshev lower bound,
            // which the walk never beats (v11 flagged such walks stuck 17 rounds in).
            // The timer only runs on turns spent on the target: after a bank trip, recall, heal or fight, the
            // walk back restarts it (those detours made 225 of 290 v11 stuck calls).
            if (!map.has_group_field(target) || on_target_round < now - 1) { best_fd = 1 << 20; best_fd_round = now; }
            else if (const int fd = map.group_distance(target, me.position()); fd < best_fd) { best_fd = fd; best_fd_round = now; }
            stuck = now - best_fd_round > 15;
        } else {
            if (on_target_round < now - 1) last_strike = now;  // interrupted (fight, flee): not stuck on the camp
            stuck = now - last_strike > 12;
        }
        if (stuck) {
            tel::emit("stuck", "group", target, "engaged", engage_round >= 0);
            avoid_until[target] = now + 30;
            target = -1;
            engage_round = -1;
            progress_target = -1;
        }
    }

    // Buddy: follow the partner's claimed group while not mid-clear.
    if (buddy_follow && buddy_slot >= 0 && engage_round < 0) {
        const int g = (S().shm[buddy_slot] & 0x7f) - 1;
        const int now = int(cambc::round_number());
        if (g >= 0 && g < int(map.groups.size()) && g != target && now >= avoid_until[g] && now >= empty_until[g]) {
            target = g;
            coop = true;
            progress_target = -1;
            tel::emit("buddy", "group", g, "slot", buddy_slot);
        }
    }

    if (squad_leader >= 0 && zone_pick && target >= 0 && engage_round < 0) {
        const int zone = zone_group();
        // Only when the leader has moved far: a nearby re-pick by the leader must not cancel our walk.
        if (zone >= 0 && target != zone && dist(map.groups[target].anchor, map.groups[zone].anchor) > 2 * cfg::P.squad_radius) {
            tel::emit("drop", "group", target, "why", "zone", "d", map.group_distance(target, me.position()));
            claim(-1);
            target = -1;
        }
    }
    if (cfg::P.retarget_gain > 0 && target >= 0 && engage_round < 0 && !coop
        && int(cambc::round_number()) - last_retarget >= cfg::P.retarget_every) {
        last_retarget = int(cambc::round_number());
        mark("retarget");
        choose_target(true);
    }

    for (int attempt = 0; attempt < 2; ++attempt) {
        mark("choose");
        if (target < 0) choose_target();
        if (target < 0) break;
        claim(target);
        mark("camp");
        try {
            if (fight_camp()) return;
        } catch (const cambc::error& e) {
            if (e.code() != cambc::error_code::api_not_in_vision) throw;
            return;  // a monster died or left vision mid-turn; re-plan next turn
        }
    }
    // Nothing safe to do: bank what we carry, otherwise heal up at spawn.
    claim(-1);
    if (bank_gems(true)) return;
    if (me.health() < me.max_health()) mapcache::step_along(map.spawn_field());
}

// Turn order within our team for the next round (higher acts first; GameRules "Who goes first").
void Bot::set_turn_priority() {
    auto& me = cambc::self();
    if (!me.is_alive()) return;
    int near = 1 << 20;
    for (const auto& e : S().enemies)
        if (e.is_visible() && e.is_alive()) near = std::min(near, dist(me.position(), e.position()));
    const bool danger = near <= 6;
    const int bag = std::min(int(me.gem_count()), 99);
    int p = 0;
    switch (cfg::P.prio_mode) {
    case 1: p = bag; break;
    case 2: p = (danger ? 100 : 0) + bag; break;
    case 3: p = danger ? 1000 - int(100.0f * me.health() / std::max(1.0f, me.max_health())) : bag; break;
    default: return;
    }
    if (p != prio_set) {
        try { me.set_priority(p); prio_set = p; } catch (const cambc::error&) {}
    }
}

void Bot::play_turn() {
    meter.begin();
    n_marks = 0;
    if (my_slot == -1 && empty_until.empty()) {
        // First turn (2x fuel): build caches only. Acting too can overrun even 200k and spill
        // into round 2 with a stale world view.
        init();
        meter.finish();
        return;
    }
    mark("observe");
    S().refresh();
    observe();
    if (fuel::can_spend(0)) act();
    record_snapshot();
    if (cfg::P.prio_mode) set_turn_priority();
    mark("warm");
    mapcache::get().warm(45'000);  // a field costs up to ~12k; keep the turn well under budget
    mark("end");
    const auto used = meter.finish();
    if (used > 70'000 && meter.seen_first) {
        // Report fuel spent per phase (first two pairs only fit one line comfortably).
        tel::Line line;
        line.put("T|"); line.put(cambc::round_number()); line.put('|'); line.put(tel::who()); line.put("|fuelspike|used=");
        line.put(used);
        for (int i = 0; i + 1 < n_marks; ++i) {
            line.put(' '); line.put(marks[i].name); line.put('='); line.put(marks[i].fuel - marks[i + 1].fuel);
        }
        line.put('\n');
        std::fwrite(line.buf, 1, line.n, stdout);
    }
}
