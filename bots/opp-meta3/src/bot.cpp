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

using cambc::team;
using cambc::vec2;

namespace {

// Per-turn vision snapshot: each query costs 1-4k fuel, so read once.
struct Seen {
    std::vector<cambc::camp> camps;
    cambc::bitboard visible{cambc::uninitialized};
    cambc::bitboard camp_tiles{cambc::uninitialized};
    std::vector<cambc::champion> enemies;
    std::vector<cambc::champion> allies;  // only fetched when a team-fight feature is on (~4k fuel)
    std::vector<std::pair<vec2, float>> camp_hp;  // visible camps: spawn tile -> live HP (one host call each)
    // Local row-major copies: bitboard::is_set() is a ~70-fuel host call.
    std::vector<std::uint8_t> vis, camp;
    std::array<std::uint8_t, 8> shm{};  // team shared memory, read once per turn
    int width = 0;

    void refresh() {
        camps = cambc::vision::camps();
        camp_hp.clear();
        for (const auto& c : camps) camp_hp.push_back({c.spawn_position(), c.health()});
        cambc::vision::visible_tiles_into(visible);
        cambc::vision::camp_tiles_into(camp_tiles);
        enemies = cambc::vision::champions(team::enemy);
        if (cfg::P.join_radius > 0 || cfg::P.disengage_ratio > 0 || cfg::P.leave_mode > 0) allies = cambc::vision::champions(team::ally);
        width = cambc::map::width();
        vis.resize(cambc::bitboard::linear_buffer_size());
        camp.resize(vis.size());
        visible.export_linear_buffer(vis);
        camp_tiles.export_linear_buffer(camp);
        cambc::shared_memory.read(0, std::as_writable_bytes(std::span{shm}));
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

// An ally within 4 tiles (co-op clears only start once help has arrived).
bool helper_near() {
    for (const auto& c : cambc::vision::champions(team::ally))
        if (c.is_visible() && !(c.position() == cambc::self().position())
            && dist(c.position(), cambc::self().position()) <= 4) return true;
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

} // namespace

// ---------------------------------------------------------------- setup & memory

void Bot::init() {
    auto& map = mapcache::get();
    const std::uint32_t id = map.id();
    cfg::select_map(id);
    tel::emit("mapid", "id", id, "table", cfg::map_entry(id) != nullptr);
    empty_until.assign(map.groups.size(), 0);
    avoid_until.assign(map.groups.size(), 0);
    state_checked.assign(map.groups.size(), -100);
    state_checked_open.assign(map.groups.size(), 0);
    // Shared-memory slot: rank of our champion type among allies (same answer in every ally process).
    std::vector<int> types;
    for (const auto& c : cambc::champions(team::ally)) types.push_back(int(c.champion_name()));
    std::sort(types.begin(), types.end());
    const int mine = int(cambc::self().champion_name());
    my_slot = int(std::find(types.begin(), types.end(), mine) - types.begin());
    if (my_slot >= int(cambc::constants::shared_memory_bytes)) my_slot = -1;
    (void)champ::kit();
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
        // Platform games: we died again and again walking back to the same contested camps.
        if (cfg::P.danger_avoid > 0 && target >= 0)
            avoid_until[target] = int(cambc::round_number()) + 60 + cfg::P.danger_avoid;  // 60 = respawn wait
        target = -1;
        engage_round = -1;
    }
    if (!was_alive && alive) tel::emit("respawn");
    was_alive = alive;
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
        const auto item = build[family];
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
        if (!best || e.health() < best->health()) best = &e;
    }
    const bool can_finish = best && best->health() <= me.strength() * 2 + me.focus() * 2;
    // Outmatched locally (counting every ally and enemy nearby, not just the weakest enemy): leave
    // now, at any HP, unless a kill is available this turn. Also covers farming with enemies close.
    // leave_mode adds an encounter-level leave decision on top of this rule.
    if (cfg::P.leave_mode > 0 && leave_decision(can_finish)) return true;
    if (cfg::P.disengage_ratio > 0 && !can_finish) {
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
                tel::phase = "disengage";
                if (target >= 0) { avoid_until[target] = int(cambc::round_number()) + 20; claim(-1); }
                target = -1;
                engage_round = -1;
                tel::emit("disengage", "hp", me.health(), "ally_hp", ahp, "enemy_hp", ehp, "d", nearest);
                mapcache::step_along(mapcache::get().spawn_field());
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
                if (dist(me.position(), pick->position()) <= me.attack_range()) strike(*pick, moved, pick->strength());
                return true;
            }
        }
    }
    // Evaluation opponent: hunt. With HP above 60%, chase the nearest visible enemy champion within 8.
    if (!best && me.health() > me.max_health() * 0.6f) {
        const cambc::champion* prey = nullptr;
        int pd = 99;
        for (const auto& e : S().enemies) {
            if (!e.is_visible() || !e.is_alive()) continue;
            const int d = dist(me.position(), e.position());
            if (d <= 8 && d < pd) { prey = &e; pd = d; }
        }
        if (prey) {
            tel::phase = "hunt";
            const bool moved = approach(*prey);
            if (prey->is_visible() && dist(me.position(), prey->position()) <= me.attack_range())
                strike(*prey, moved, prey->strength());
            return true;
        }
    }
    if (!best) return false;
    const bool winning = me.health() >= best->health() * cfg::P.fight_ratio || can_finish;
    if (!winning && me.health() < me.max_health() * cfg::P.flee_frac) {
        tel::phase = "flee";
        mapcache::step_along(mapcache::get().spawn_field());
        tel::emit("flee", "hp", me.health(), "enemy_hp", best->health());
        if (cfg::P.danger_avoid > 0 && target >= 0) {
            avoid_until[target] = int(cambc::round_number()) + cfg::P.danger_avoid / 2;
            claim(-1);
            target = -1;
            engage_round = -1;
        }
        return true;
    }
    if (!winning) return false;
    tel::phase = "pvp";
    strike(*best, false, best->strength());
    return !me.can_attack();
}

// Leave-or-stay at encounter level. Features (all O(1) in scale, order fixed: leave_fit.py mirrors it):
//  0 bias  1 hp_frac  2 strength share (ally hp*dmg / (ally + enemy))  3 enemies  4 allies (incl. me)
//  5 nearest enemy / radius  6 bag / 20  7 engaged on a camp  8 round / 1000
//  9 turns we survive focused (/10, cap 3)  10 turns to kill them all (/10, cap 3)  11 path to spawn / 20
bool Bot::leave_decision(bool can_finish) {
    auto& me = cambc::self();
    const int now = int(cambc::round_number());
    const int r = cfg::P.threat_radius;
    const vec2 p = me.position();
    float ehp = 0, edmg = 0, ahp = me.health(), admg = me.strength() + me.focus();
    int ne = 0, na = 1, nearest = 99;
    for (const auto& e : S().enemies) {
        if (!e.is_visible() || !e.is_alive()) continue;
        const int d = dist(p, e.position());
        if (d > r) continue;
        ++ne;
        ehp += e.health();
        edmg += e.strength() + e.focus();
        nearest = std::min(nearest, d);
    }
    if (ne == 0) {
        if (now - last_enemy_round > 3) { enc_active = false; enc_n = 0; }
        leave_until = -1;
        return false;
    }
    last_enemy_round = now;
    if (!enc_active || ne > enc_n) {
        enc_active = true;
        enc_n = ne;
        for (const auto& a : S().allies)
            if (a.is_visible() && a.is_alive() && !(a.position() == p) && dist(p, a.position()) <= r) {
                ++na;
                ahp += a.health();
                admg += a.strength() + a.focus();
            }
        const float ours = ahp * admg, theirs = ehp * edmg;
        const std::array<float, 12> f{1.0f, me.health() / me.max_health(), ours / std::max(ours + theirs, 1.0f),
            float(ne), float(na), float(nearest) / float(r), float(me.gem_count()) / 20.0f,
            engage_round >= 0 ? 1.0f : 0.0f, float(now) / 1000.0f,
            std::min(3.0f, me.health() / std::max(edmg, 1.0f) / 10.0f),
            std::min(3.0f, ehp / std::max(admg, 1.0f) / 10.0f),
            float(mapcache::get().spawn_field().get(p)) / 20.0f};
        bool leave;
        if (cfg::P.leave_mode == 2) {
            std::uint64_t h = (std::uint64_t(cfg::P.leave_seed) << 40) ^ (std::uint64_t(now) << 8) ^ std::uint64_t(my_slot + 1);
            h += 0x9e3779b97f4a7c15ull; h = (h ^ (h >> 30)) * 0xbf58476d1ce4e5b9ull;
            h = (h ^ (h >> 27)) * 0x94d049bb133111ebull; h ^= h >> 31;
            leave = float(h >> 40) / float(1u << 24) < cfg::P.leave_explore;
        } else {
            float score = 0;
            for (std::size_t i = 0; i < f.size(); ++i) score += cfg::P.leave_w[i] * f[i];
            leave = score > 0;
        }
        auto m = [&](int i) { return int(f[i] * 1000.0f); };  // telemetry prints integers: features x1000
        tel::emit("ctx", "a", int(leave), "f1", m(1), "f2", m(2), "f3", m(3), "f4", m(4), "f5", m(5), "f6", m(6),
            "f7", m(7), "f8", m(8), "f9", m(9), "f10", m(10), "f11", m(11), "bag", me.gem_count());
        leave_until = leave ? now + cfg::P.leave_commit : -1;
    }
    if (now >= leave_until || can_finish) return false;
    tel::phase = "leave";
    if (target >= 0) { avoid_until[target] = now + 20; claim(-1); }
    target = -1;
    engage_round = -1;
    mapcache::step_along(mapcache::get().spawn_field());
    return true;
}

bool Bot::bank_gems(bool force) {
    auto& me = cambc::self();
    if (me.gem_count() == 0) return false;
    auto& map = mapcache::get();
    const auto& field = map.altar_field();
    const int d = field.get(me.position());
    if (!force && d > cfg::P.bank_detour) return false;
    for (auto altar : map.altars) {
        if (dist(me.position(), altar) > cambc::constants::submit_gems_range) continue;
        // An enemy altar lock blocks tributes until it takes 3 basic attacks. Skipping locked altars
        // (as v3 did) let platform opponents lock us out of banking for the rest of the game.
        const auto locks = cambc::vision::altar_locks(team::enemy);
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
        try {
            me.submit_gems(altar);
            tel::emit("tribute", "gems", me.gem_count());
            return true;
        } catch (const cambc::error& e) {
            tel::emit("tributefail", "code", int(e.code()));
        }
    }
    return mapcache::step_along(field);
}

// Approach, fight and capture the current target. Returns false when the target is finished/invalid.
bool Bot::fight_camp() {
    auto& me = cambc::self();
    auto& map = mapcache::get();
    const auto& g = map.groups[target];
    const int now = int(cambc::round_number());
    auto live = live_camps_of(g);

    if (live.empty()) {
        bool all_visible = true;
        for (auto t : g.tiles) all_visible &= S().vis_at(t);
        if (!all_visible) return mapcache::step_along(map.group_field(target)) || true;
        if (!on_tiles(g, me.position())) {
            mapcache::step_along(map.group_field(target));
            return true;
        }
        const auto st = g.handle.state();
        if (std::holds_alternative<cambc::map::camp_group_reward_available>(st)) return true;  // hold for capture
        const auto* timer = std::get_if<cambc::map::camp_group_respawning>(&st);
        empty_until[target] = now + (timer ? timer->timer : g.respawn);
        if (engage_round >= 0)
            tel::emit("cleared", "group", target, "turns", now - engage_round,
                "hp_lost", engage_hp - me.health(), "pred", engage_pred);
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
        if (map.group_field(target).get(me.position()) > 3) moved = mapcache::step_along(map.group_field(target));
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

void Bot::choose_target() {
    auto& me = cambc::self();
    auto& map = mapcache::get();
    const int now = int(cambc::round_number());
    const float str = me.strength(), focus = me.focus();
    const float dpt = std::max(1.0f, champ::dpt(str, focus));

    // Score every group; reject unsafe ones with the closed-form estimate (cheap enough for all groups).
    // Pass 1: solo-safe groups, plus joining allies who asked for help. Pass 2 (nothing found): ask for help.
    const float floor_hp = me.max_health() * cfg::P.safety_frac;
    int allies = 0;
    // vision::champions costs ~3k fuel; the global champions() costs 25-40k (measured).
    for (const auto& c : cambc::vision::champions(team::ally)) allies += c.is_visible() && c.is_alive();
    const int team_help = std::clamp(allies, 1, 3);

    for (int pass = 0; pass < 2; ++pass) {
        int best = -1;
        float best_score = 0, best_dmg = 0;
        int best_turns = 0;
        bool best_coop = false;
        for (const auto& g : map.groups) {
            if (cambc::fuel_remaining() < 30'000) break;  // hard floor: finish the turn safely
            if (now < empty_until[g.id] || now < avoid_until[g.id]) continue;
            const int other = claim_of_other(g.id);
            if (other == 1) continue;                       // someone is soloing it
            const bool join = other == 2;
            if (pass == 1 && join) continue;
            // Best case (no clear time): skip groups that cannot beat the current best.
            const float travel = float(map.group_distance(g.id, me.position()));
            const float value = float(g.gems) + cfg::P.gold_weight * float(g.gold);
            const float bonus = join ? cfg::P.coop_bonus : 1.0f;
            if (bonus * value / (travel + float(cfg::P.capture_turns)) <= best_score) continue;
            bool all_seen = true, any_alive = false;
            for (auto t : g.tiles) { all_seen &= S().vis_at(t); any_alive |= S().camp_at(t); }
            champ::SimResult est;
            if (all_seen && !any_alive) {
                // Emptied group: respawning (skip) or a capture reward waiting (free target).
                // state() costs ~4k fuel, so reuse a recent answer.
                if (state_checked[g.id] < now - 3) {
                    const auto st = g.handle.state();
                    state_checked[g.id] = now;
                    state_checked_open[g.id] = std::holds_alternative<cambc::map::camp_group_reward_available>(st);
                    if (const auto* r = std::get_if<cambc::map::camp_group_respawning>(&st))
                        empty_until[g.id] = now + r->timer;
                }
                if (!state_checked_open[g.id]) continue;
                est.finished = true;
            } else {
                auto& ms = monsters_of(g);
                const int helpers = (join || pass == 1) ? team_help : 1;  // requester and joiner must agree
                est = champ::estimate(ms, str, focus, mitigation(), dpt, helpers, cfg::P.pack_discount);
            }
            const float dmg = est.damage * cfg::P.sim_dmg_fudge;
            if (!est.finished || me.health() - dmg < floor_hp) continue;
            // Answering a help call (bonus) unblocks a teammate.
            const float score = bonus * value / (travel + float(est.turns) + float(cfg::P.capture_turns));
            if (score > best_score) {
                best_score = score; best = g.id; best_dmg = dmg; best_turns = est.turns; best_coop = join || pass == 1;
            }
        }
        if (best >= 0) {
            target = best;
            coop = best_coop;
            engage_pred = best_dmg;
            tel::emit("goal", "group", target, "pred_dmg", best_dmg, "turns", best_turns, "gems", map.groups[target].gems,
                "gold", map.groups[target].gold, "hp", me.health(), "coop", coop);
            return;
        }
    }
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
    if (home) shop();

    mark("champions");
    if (fight_champions()) return;

    // Heal on spawn (turn-end healing) before heading out again.
    if (home && me.health() < me.max_health() * cfg::P.heal_frac) { claim(-1); return; }

    mark("recall");
    const bool engaged = engage_round >= 0 && target >= 0;
    // Low HP and not mid-fight: go home. Recall if spawn is far; damage cancels a recall.
    if (!engaged && me.health() < me.max_health() * cfg::P.recall_frac) {
        bool threatened = false;
        for (const auto& [tile, hp] : S().camp_hp) threatened |= hp > 0 && dist(me.position(), tile) <= 3;
        for (const auto& e : S().enemies) threatened |= e.is_visible() && dist(me.position(), e.position()) <= 5;
        if (bank_gems(false)) return;
        if (!threatened && map.spawn_field().get(me.position()) > 8) {
            me.recall();
            tel::emit("recall", "hp", me.health(), "bag", me.gem_count());
        } else {
            mapcache::step_along(map.spawn_field());
        }
        claim(-1);
        return;
    }

    mark("bank");
    if (!engaged && int(me.gem_count()) >= cfg::P.bag_cap && bank_gems(true)) return;
    if (!engaged && bank_gems(false)) return;

    // Stuck detection. Walking: no new closest approach to the target in 15 turns (catches
    // sideways oscillation around blocked corridors). Engaged: no hit landed for 12 turns.
    if (target >= 0) {
        const int now = int(cambc::round_number());
        if (target != progress_target) { progress_target = target; best_fd = 1 << 20; best_fd_round = now; }
        // Turns spent elsewhere (banking, recall, fights) are not lack of progress: restart the clock.
        if (cfg::P.stuck_reset && now - last_progress_check > 1) {
            best_fd = 1 << 20;
            best_fd_round = now;
            last_strike = std::max(last_strike, now);
        }
        last_progress_check = now;
        bool stuck = false;
        if (engage_round < 0) {
            const int fd = map.group_distance(target, me.position());
            if (fd < best_fd) { best_fd = fd; best_fd_round = now; }
            stuck = now - best_fd_round > 15;
        } else {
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
    last_pos = me.position();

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
