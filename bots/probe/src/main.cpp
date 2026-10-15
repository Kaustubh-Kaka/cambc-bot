// Probe bot: measures API fuel costs and settles ambiguous rules (SUMMARY.md §12).
// Draft picks Stellar, Tavi, Vendetta first; each runs its own script and logs
// T|round|champ|event|k=v lines. Run with: python3 tools/probe.py
#include <cambc.h>
#include <algorithm>
#include <functional>
#include <optional>
#include <string>
#include <vector>
#include "../../main-bot/src/log.hpp"
#include "../../main-bot/src/mapcache.hpp"

using cambc::team;
using cambc::vec2;
using cambc::champion_type;

namespace {

// ---------- draft ----------
void play_draft() {
    const std::array prefs{cambc::champion_draft::stellar, cambc::champion_draft::tavi,
        cambc::champion_draft::vendetta, cambc::champion_draft::varg, cambc::champion_draft::ryth,
        cambc::champion_draft::willow};
    const auto mine = cambc::draft::current_draft(team::ally);
    for (auto p : prefs)
        if (std::find(mine.begin(), mine.end(), p) == mine.end()) {
            cambc::draft::pick(p);
            return;
        }
}

// ---------- shared helpers ----------
std::optional<cambc::camp> visible_camp_of(int group_id) {
    const auto& g = mapcache::get().groups[group_id];
    for (const auto& c : cambc::vision::camps())
        if (std::find(g.tiles.begin(), g.tiles.end(), c.spawn_position()) != g.tiles.end())
            return c;
    return std::nullopt;
}

// Nth-nearest group made only of wolves (by static path distance from current position).
int wolf_group(int nth) {
    auto& map = mapcache::get();
    std::vector<std::pair<int, int>> order;
    for (const auto& g : map.groups) {
        bool wolves = !g.tiles.empty();
        for (const auto& c : g.handle) wolves &= c.is_wolf();
        if (wolves) order.push_back({map.group_field(g.id).get(cambc::self().position()), g.id});
    }
    std::sort(order.begin(), order.end());
    return order.empty() ? -1 : order[std::min<int>(nth, int(order.size()) - 1)].second;
}

// Walk toward group until a monster is within attack range. Returns the camp when in range.
std::optional<cambc::camp> approach(int group_id) {
    auto& me = cambc::self();
    if (auto c = visible_camp_of(group_id); c && me.position().chebyshev_distance(c->position()) <= me.attack_range())
        return c;
    mapcache::step_along(mapcache::get().group_field(group_id));
    return std::nullopt;
}

void log_enemy_gems() {
    static bool done = false;
    if (done) return;
    for (const auto& e : cambc::vision::champions(team::enemy)) {
        try {
            tel::emit("Q8", "enemy", cambc::to_string(e.champion_name()), "gem_count", e.gem_count(), "readable", 1);
        } catch (const std::exception& ex) {
            tel::emit("Q8", "enemy", cambc::to_string(e.champion_name()), "readable", 0, "err", ex.what());
        }
        done = true;
        return;
    }
}

// ---------- fuel profile (Vendetta) ----------
struct Measure { const char* name; std::function<void()> op; };

std::vector<Measure> measures() {
    auto& map = mapcache::get();
    const vec2 me = cambc::self().position();
    vec2 far = map.altars.empty() ? me : map.altars[0];
    for (auto a : map.altars) if (a.chebyshev_distance(me) > far.chebyshev_distance(me)) far = a;
    return {
        {"noop", [] {}},
        {"self_position", [] { (void)cambc::self().position(); }},
        {"self_health", [] { (void)cambc::self().health(); }},
        {"self_state", [] { (void)cambc::self().state(); }},
        {"round_number", [] { (void)cambc::round_number(); }},
        {"vision_visible_tiles", [] { (void)cambc::vision::visible_tiles(); }},
        {"vision_champions", [] { (void)cambc::vision::champions(); }},
        {"vision_camps", [] { (void)cambc::vision::camps(); }},
        {"vision_champion_tiles", [] { (void)cambc::vision::champion_tiles(); }},
        {"vision_camp_groups", [] { (void)cambc::vision::camp_groups(); }},
        {"map_camp_groups", [] { (void)cambc::map::camp_groups(); }},
        {"map_walls_cached", [] { (void)cambc::map::walls(); }},
        {"bitboard_copy", [&map] { cambc::bitboard b = map.walls; (void)b; }},
        {"bitboard_or", [&map] { auto b = map.walls | map.ally_spawn; (void)b; }},
        {"bitboard_positions", [&map] { (void)map.walls.positions(); }},
        {"shadow_cast_r8", [&map, me] { (void)map.walls.shadow_cast(me, 8); }},
        {"reachable_tiles_1", [&map, me] { (void)map.walls.reachable_tiles(me, 1); }},
        {"df_compute_full_1root", [&map, me] {
            cambc::bitboard roots; roots.set(me); cambc::bitboard vis;
            cambc::distance_field f; f.compute(map.walls, roots, vis); }},
        {"df_compute_to_far", [&map, me, far] {
            cambc::bitboard roots; roots.draw_chebyshev(far, 1); roots &= ~map.walls;
            cambc::bitboard dest; dest.set(me); cambc::bitboard vis;
            cambc::distance_field f; f.compute_to(map.walls, roots, dest, vis); }},
        {"df_get", [&map, me] { (void)map.spawn_field().get(me); }},
        {"mapcache_group_field_new", [&map] {
            for (int i = 0; i < int(map.groups.size()); ++i)
                if (!map.to_group[i]) { (void)map.group_field(i); return; } }},
        {"group_state_x1", [&map] { try { (void)map.groups[0].handle.state(); } catch (...) {} }},
        {"ability_info", [] { (void)cambc::self().abilities()[0].info(); }},
        {"abilities_array", [] { (void)cambc::self().abilities(); }},
        {"item_cost", [] { (void)cambc::item_type(cambc::item_type::power_shard_of_strength).cost(); }},
        {"tel_emit", [] { tel::emit("noop"); }},
        {"move_towards_far", [far] { (void)cambc::self().move_towards(far); }},
    };
}

void fuel_script() {
    static std::vector<Measure> list;
    static std::size_t next = 0;
    static std::uint64_t overhead = 0;
    static bool first = true;
    if (first) {
        first = false;
        // First play turn: time the cache build itself (2x fuel turn).
        const auto f0 = cambc::fuel_remaining();
        (void)mapcache::get();
        const auto f1 = cambc::fuel_remaining();
        tel::emit("FUEL", "op", "mapcache_build", "cost", f0 - f1, "groups", mapcache::get().groups.size(),
            "w", mapcache::get().width, "h", mapcache::get().height);
        list = measures();
        return;
    }
    if (next >= list.size()) return;
    // One measurement per turn so a heavy call never runs out of fuel.
    const auto& m = list[next++];
    const auto f0 = cambc::fuel_remaining();
    m.op();
    const auto f1 = cambc::fuel_remaining();
    const auto cost = f0 - f1;
    if (std::string(m.name) == "noop") overhead = cost;
    tel::emit("FUEL", "op", m.name, "cost", cost - std::min(cost, overhead), "raw", cost);
}

// ---------- Q6 wards (Vendetta, after fuel profile) ----------
void ward_script() {
    static int phase = 0, placed_round = 0;
    auto& me = cambc::self();
    if (phase == 0) {
        tel::emit("Q6", "constant_ward_cooldown", cambc::constants::ward_cooldown,
            "constant_ward_lifetime", cambc::constants::ward_lifetime, "active_wards", cambc::constants::active_wards);
        phase = 1;
    }
    const auto tiles = me.ward_placement_tiles().positions();
    if (tiles.empty()) return;
    const vec2 dest = tiles[cambc::round_number() % tiles.size()];
    bool ok = false;
    std::string err;
    try { ok = me.place_ward(dest); } catch (const std::exception& e) { err = e.what(); }
    if (ok && !placed_round) placed_round = int(cambc::round_number());
    if (phase < 25) {
        tel::emit("Q6", "try_place", ok ? 1 : 0, "ward_cooldown", me.ward_cooldown(), "err", err.empty() ? "-" : err);
        ++phase;
    }
}

// ---------- Q1 (Stellar): stand still, basic attack, then excl-walk damage spell ----------
void stellar_script() {
    static int group = -1, trials = 0;
    auto& me = cambc::self();
    if (group < 0) group = wolf_group(0);
    if (group < 0 || trials >= 4) return;
    auto camp = approach(group);
    if (!camp) return;
    auto spell = me.abilities()[0];
    if (!spell.is_ready()) {
        if (me.can_attack()) me.attack(*camp);   // keep it awake
        return;
    }
    const float hp0 = camp->health();
    bool attacked = false, cast = false;
    std::string err = "-";
    try { me.attack(*camp); attacked = true; } catch (const std::exception& e) { err = std::string("attack:") + e.what(); }
    const bool can_cast_after_attack = me.can_cast();
    try { cast = spell.use(*camp); } catch (const std::exception& e) { err = std::string("cast:") + e.what(); }
    tel::emit("Q1", "attacked", attacked, "cast", cast, "can_cast_after_attack", can_cast_after_attack,
        "camp_hp_before", hp0, "camp_hp_after", camp->is_visible() ? camp->health() : -1.f, "err", err);
    ++trials;
}

// ---------- Q2/Q3/Q4 (Tavi): stun effect on camp attacks, sleep timing, regen ----------
void tavi_script() {
    static int group = -1, phase = 0, r0 = 0, away_since = 0;
    static float last_camp_hp = -1, prev_hp = -1;
    auto& me = cambc::self();
    const int r = int(cambc::round_number());
    if (group < 0) group = wolf_group(1);
    if (group < 0) return;

    // Every round while the experiment runs: own HP delta = damage taken from the camp phase.
    if (phase >= 1 && phase <= 3) {
        const float hp = me.health();
        auto c = visible_camp_of(group);
        tel::emit("Q234", "phase", phase, "t", r - r0, "my_hp", hp, "dmg_taken", prev_hp < 0 ? 0.f : prev_hp - hp,
            "camp_hp", c ? c->health() : -1.f, "camp_stunned", c && c->buffs().has_stun() ? 1 : 0);
        prev_hp = hp;
    }

    switch (phase) {
    case 0: {  // approach and open with a basic attack
        auto c = approach(group);
        if (c && me.can_attack()) { me.attack(*c); r0 = r; prev_hp = me.health(); phase = 1; }
        return;
    }
    case 1: {  // t=1: stun (slot 1 is damage + stun); t=2..5: basic attacks only
        auto c = visible_camp_of(group);
        if (!c) return;
        if (r - r0 == 1) {
            bool ok = false; std::string err = "-";
            try { ok = me.abilities()[1].use(*c); } catch (const std::exception& e) { err = e.what(); }
            tel::emit("Q2", "stun_cast", ok, "err", err);
        } else if (me.can_attack()) {
            me.attack(*c);
        }
        if (r - r0 >= 5) phase = 2;
        return;
    }
    case 2: {  // stop attacking but stay in range: when does the camp stop hitting us (sleep)?
        if (r - r0 >= 11) {
            if (auto c = visible_camp_of(group)) last_camp_hp = c->health();
            phase = 3;
        }
        return;
    }
    case 3: {  // walk away out of vision of the camp, wait, come back: did it regenerate?
        mapcache::step_along(mapcache::get().spawn_field());
        if (!away_since && !visible_camp_of(group)) away_since = r;
        if (away_since && r - away_since >= 15) phase = 4;
        return;
    }
    case 4: {
        if (auto c = visible_camp_of(group)) {
            tel::emit("Q3", "camp_hp_before_leaving", last_camp_hp, "camp_hp_on_return", c->health(),
                "rounds_away", r - away_since);
            phase = 5;
            return;
        }
        mapcache::step_along(mapcache::get().group_field(group));
        return;
    }
    default: return;
    }
}

void play_turn() {
    auto& me = cambc::self();
    if (!me.is_alive()) return;
    log_enemy_gems();
    switch (me.champion_name()) {
    case champion_type::vendetta:
        if (cambc::round_number() < 40) fuel_script(); else ward_script();
        break;
    case champion_type::stellar: stellar_script(); break;
    case champion_type::tavi: tavi_script(); break;
    default: break;  // others idle on spawn
    }
}

} // namespace

int main() {
    while (true) {
        try {
            if (cambc::is_draft()) play_draft(); else play_turn();
        } catch (const std::exception& e) {
            tel::emit("error", "msg", e.what());
        }
        cambc::end_turn();
    }
}
