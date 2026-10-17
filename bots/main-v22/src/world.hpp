#pragma once
// Shared by the controller files (bot.cpp, combat.cpp, farm.cpp): the per-turn vision snapshot and cheap
// queries on it. Everything here is inline: one Seen instance for the whole process.
#include <cambc.h>
#include <algorithm>
#include <array>
#include <optional>
#include <span>
#include <vector>
#include "champ.hpp"
#include "config.hpp"
#include "log.hpp"
#include "mapcache.hpp"

using cambc::team;
using cambc::vec2;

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
inline Seen& S() { static Seen s; return s; }

inline int dist(vec2 a, vec2 b) { return int(a.chebyshev_distance(b)); }

inline bool on_tiles(const mapcache::Group& g, vec2 p) {
    return std::find(g.tiles.begin(), g.tiles.end(), p) != g.tiles.end();
}

inline bool at_spawn() { return mapcache::get().ally_spawn.is_set(cambc::self().position()); }

inline bool no_enemy_in_sight() {
    for (const auto& e : S().enemies) if (e.is_visible() && e.is_alive()) return false;
    return true;
}

// An ally within 4 tiles (co-op clears only start once help has arrived). By type, not position: we may have moved.
inline bool helper_near() {
    auto& me = cambc::self();
    for (const auto& c : S().allies)
        if (c.is_visible() && c.is_alive() && c.champion_name() != me.champion_name()
            && dist(c.position(), me.position()) <= 4) return true;
    return false;
}

// Allies within 4 tiles, and alive allies anywhere (the big-objective rally waits for most of the team).
inline std::pair<int, int> helpers_near() {
    auto& me = cambc::self();
    int near = 0, alive = 0;
    for (const auto& c : S().allies) {
        if (!c.is_alive() || c.champion_name() == me.champion_name()) continue;
        ++alive;
        near += c.is_visible() && dist(c.position(), me.position()) <= 4;
    }
    return {near, alive};
}

// Stun-relevant strength for cast scoring: stunning Marcella (stun immune) prevents nothing.
inline float stun_str(const cambc::champion& c) {
    return c.champion_name() == cambc::champion_type::marcella ? 0.0f : c.strength();
}

// Phase marks: name the running stage for error reports and record fuel for spike reports.
struct Mark { const char* name; std::uint64_t fuel; };
inline std::array<Mark, 12> marks;
inline int n_marks = 0;
inline void mark(const char* name) {
    tel::phase = name;
    if (n_marks < int(marks.size())) marks[n_marks++] = {name, cambc::fuel_remaining()};
}
