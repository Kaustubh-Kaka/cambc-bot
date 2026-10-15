#pragma once
// Draft. Picks happen first thing in a turn so a fuel overrun can never cause a random pick.
//
// With draft_model_gen.hpp (written by tools/fit_draft.py --export): rank champions by the
// learned map-conditioned value v_c(m) = a_c + sum_j b_cj * m_j and pick the best one we do not
// have yet. The model is additive, so the best team is the top-k champions. Without the model,
// fall back to cfg::deck.
//
// Map summary telemetry (training data for the model):
//   T|..|draft|mapfeat|w h team groups altars holes bushes walls spawn_altar
//   T|..|draft|mapgroup|id wolf elk gem gold mono gems goldv resp da de
// map_features() below must stay identical to tools/fit_draft.py:map_features().
#include <cambc.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <optional>
#include <string_view>
#include <vector>
#include "config.hpp"
#include "log.hpp"
#include "mapcache.hpp"

#if __has_include("draft_model_gen.hpp")
#include "draft_model_gen.hpp"  // namespace draft_model { champs, n_features, mu, sd, weights }
#define HAVE_DRAFT_MODEL 1
#endif

namespace draft {

struct GroupSummary { int wolf, elk, gem, gold, mono, gems, goldv, resp, da, de; };

struct MapSummary {
    int w = 0, h = 0, team = 0, altars = 0, holes = 0, bushes = 0, walls = 0, spawn_altar = 0;
    std::vector<GroupSummary> groups;
};

inline MapSummary summarize() {
    MapSummary s;
    auto& map = mapcache::get();
    const auto& from_ally = map.spawn_field();
    const cambc::bitboard enemy_spawn = cambc::map::spawn_region(cambc::team::enemy);
    const cambc::bitboard walls_for_enemy = cambc::map::walls() | cambc::map::holes() | cambc::map::altars()
        | cambc::map::spawn_region(cambc::team::ally);
    auto from_enemy = mapcache::Cache::field_to(walls_for_enemy, enemy_spawn);

    // Spawn and camp tiles are roots/walls in these fields: measure from the best neighbour.
    auto near = [](const cambc::distance_field& f, cambc::vec2 t) {
        int best = cambc::distance_field::unreachable;
        for (int dy = -1; dy <= 1; ++dy)
            for (int dx = -1; dx <= 1; ++dx) {
                const cambc::vec2 p = t + cambc::vec2{dx, dy};
                if (cambc::map::is_in_bounds(p)) best = std::min<int>(best, f.get(p));
            }
        return best;
    };

    s.w = map.width;
    s.h = map.height;
    s.team = int(cambc::draft::team_size());
    s.altars = int(map.altars.size());
    s.holes = int(cambc::map::holes().count());
    s.bushes = int(cambc::map::bushes().count());
    s.walls = int(cambc::map::walls().count());
    s.spawn_altar = cambc::distance_field::unreachable;
    const auto& to_altar = map.altar_field();
    for (auto p : map.ally_spawn.positions()) s.spawn_altar = std::min<int>(s.spawn_altar, to_altar.get(p));

    for (const auto& g : map.groups) {
        GroupSummary gs{};
        for (const auto& c : g.handle) {
            switch (c.kind()) {
            case cambc::camp_type::wolf: ++gs.wolf; break;
            case cambc::camp_type::elk: ++gs.elk; break;
            case cambc::camp_type::gem_cluster: ++gs.gem; break;
            case cambc::camp_type::gold_cluster: ++gs.gold; break;
            case cambc::camp_type::monolith: ++gs.mono; break;
            }
        }
        gs.gems = int(g.gems);
        gs.goldv = int(g.gold);
        gs.resp = g.respawn;
        gs.da = gs.de = cambc::distance_field::unreachable;
        for (auto t : g.tiles) { gs.da = std::min(gs.da, near(from_ally, t)); gs.de = std::min(gs.de, near(*from_enemy, t)); }
        s.groups.push_back(gs);
    }
    return s;
}

inline void log_summary(const MapSummary& s) {
    tel::emit("mapfeat", "w", s.w, "h", s.h, "team", s.team, "groups", int(s.groups.size()), "altars", s.altars,
        "holes", s.holes, "bushes", s.bushes, "walls", s.walls, "spawn_altar", s.spawn_altar);
    for (std::size_t i = 0; i < s.groups.size(); ++i) {
        const auto& g = s.groups[i];
        tel::emit("mapgroup", "id", int(i), "wolf", g.wolf, "elk", g.elk, "gem", g.gem, "gold", g.gold, "mono", g.mono,
            "gems", g.gems, "goldv", g.goldv, "resp", g.resp, "da", g.da, "de", g.de);
    }
}

// Mirror of tools/fit_draft.py:map_features(). Order: area, elk_share, easy_share, contested,
// near_share, mean_da, spawn_altar, bush_density, hole_density, mono.
inline std::array<float, 10> map_features(const MapSummary& s) {
    const float tiles = float(std::max(1, s.w * s.h));
    auto rate = [](const GroupSummary& g) { return float(g.gems) / float(std::max(1, g.resp)); };
    float total = 0, easy = 0, near_rate = 0, da_weighted = 0;
    int elk_groups = 0, reach = 0, contested = 0;
    bool mono = false;
    for (const auto& g : s.groups) {
        const float r = rate(g);
        total += r;
        if (g.elk == 0 && g.mono == 0) easy += r;
        if (g.da <= 20) near_rate += r;
        if (g.elk > 0) ++elk_groups;
        if (g.mono > 0) mono = true;
        if (g.da < 60000) {
            ++reach;
            contested += g.de < g.da;
            da_weighted += r * float(std::min(g.da, 200));
        }
    }
    if (total <= 0) total = 1;
    const float n = float(std::max<std::size_t>(1, s.groups.size()));
    return {tiles / 10000.0f, float(elk_groups) / n, easy / total, float(contested) / float(std::max(1, reach)),
            near_rate / total, da_weighted / total / 50.0f, float(std::min(s.spawn_altar, 200)) / 50.0f,
            float(s.bushes) / tiles, float(s.holes) / tiles, mono ? 1.0f : 0.0f};
}

#ifdef HAVE_DRAFT_MODEL
// Per-champion map-conditioned values v_c(m), computed once on the first draft turn.
inline std::array<float, 11>& values() { static std::array<float, 11> v{}; return v; }

inline int champ_index(cambc::champion_draft c) {
    for (std::size_t i = 0; i < draft_model::champs.size(); ++i) if (draft_model::champs[i] == c) return int(i);
    return -1;
}

// Index of unordered pair (i<j) in the upper-triangle layout used by tools/fit_draft.py.
inline int pair_index(int i, int j) {
    const int n = int(draft_model::champs.size());
    return i * n - i * (i + 1) / 2 + (j - i - 1);
}

inline void compute_values(const MapSummary& s) {
    const auto raw = map_features(s);
    float m[draft_model::n_features];
    for (int j = 0; j < draft_model::n_features; ++j) m[j] = (raw[j] - draft_model::mu[j]) / draft_model::sd[j];
    for (std::size_t c = 0; c < draft_model::champs.size(); ++c) {
        const float* w = draft_model::weights[c];
        float v = w[0];
        for (int j = 0; j < draft_model::n_features; ++j) v += w[1 + j] * m[j];
        values()[c] = v;
    }
    tel::emit("draftmodel", "f_area", raw[0] * 1000, "f_elk", raw[1] * 1000, "f_easy", raw[2] * 1000,
        "f_cont", raw[3] * 1000);
}

// Pair terms expanded once into dense matrices: syn[i][j] (symmetric), mat[i][j] = value of our i
// facing their j (antisymmetric). Avoids per-combination index math; the draft has 100k fuel
// on every turn after the first.
struct PairTables { float syn[11][11]{}, mat[11][11]{}; };
inline const PairTables& pairs() {
    static const PairTables t = [] {
        PairTables p;
        const int n = int(draft_model::champs.size());
        for (int i = 0; i < n; ++i)
            for (int j = i + 1; j < n; ++j) {
                const int k = pair_index(i, j);
                if (draft_model::has_synergy) p.syn[i][j] = p.syn[j][i] = draft_model::synergy[k];
                if (draft_model::has_matchups) { p.mat[i][j] = draft_model::matchups[k]; p.mat[j][i] = -draft_model::matchups[k]; }
            }
        return p;
    }();
    return t;
}

// Gain from adding champion c to `team` facing `enemy`.
inline float marginal(int c, const int* team, int n_team, const int* enemy, int n_enemy) {
    const auto& p = pairs();
    float v = values()[c];
    for (int t = 0; t < n_team; ++t) v += p.syn[c][team[t]];
    for (int e = 0; e < n_enemy; ++e) v += p.mat[c][enemy[e]];
    return v;
}

// Best next pick. With plenty of fuel (first draft turn), enumerate every completion of our team
// and take its highest-value new member; otherwise pick greedily by marginal gain (O(11 * k)).
inline std::optional<cambc::champion_draft> best_pick(int team_size) {
    int mine[11], enemy[11], n_mine = 0, n_enemy = 0;
    bool taken[11] = {};
    for (auto c : cambc::draft::current_draft(cambc::team::ally))
        if (int i = champ_index(c); i >= 0) { mine[n_mine++] = i; taken[i] = true; }
    for (auto c : cambc::draft::current_draft(cambc::team::enemy))
        if (int i = champ_index(c); i >= 0 && n_enemy < 11) enemy[n_enemy++] = i;
    const int n = int(draft_model::champs.size());
    const int need = team_size - n_mine;
    if (need <= 0) return std::nullopt;

    int choice = -1;
    float best = -1e9f;
    if (cambc::fuel_remaining() > 400'000) {
        // Exhaustive: combinations of `need` from the free champions, scored incrementally.
        int pool[11], n_pool = 0;
        for (int i = 0; i < n; ++i) if (!taken[i]) pool[n_pool++] = i;
        int idx[11], team[11];
        for (int k = 0; k < need; ++k) idx[k] = k;
        while (true) {
            int n_team = n_mine;
            for (int t = 0; t < n_mine; ++t) team[t] = mine[t];
            float v = 0;
            for (int t = 0; t < n_mine; ++t) v += marginal(mine[t], team, t, enemy, n_enemy);
            int top = -1;
            for (int k = 0; k < need; ++k) {
                const int c = pool[idx[k]];
                v += marginal(c, team, n_team, enemy, n_enemy);
                team[n_team++] = c;
                if (top < 0 || values()[c] > values()[top]) top = c;
            }
            if (v > best) { best = v; choice = top; }
            int k = need - 1;
            while (k >= 0 && idx[k] == n_pool - need + k) --k;
            if (k < 0) break;
            ++idx[k];
            for (int t = k + 1; t < need; ++t) idx[t] = idx[t - 1] + 1;
        }
    } else {
        for (int c = 0; c < n; ++c) {
            if (taken[c]) continue;
            const float v = marginal(c, mine, n_mine, enemy, n_enemy);
            if (v > best) { best = v; choice = c; }
        }
    }
    if (choice < 0) return std::nullopt;
    tel::emit("draftpick", "pick", choice, "score_x1000", best * 1000, "enemy_known", n_enemy);
    return draft_model::champs[choice];
}
#endif

} // namespace draft

inline void play_draft() {
    static bool first = true;
    tel::emit("draftturn", "fuel", cambc::fuel_remaining(), "first", first,
        "picked", int(cambc::draft::current_draft(cambc::team::ally).size()));
    std::fflush(stdout);
    static bool model_ok = false;
    const auto mine = cambc::draft::current_draft(cambc::team::ally);
    auto pick_fallback = [&] {
        for (auto pick : cfg::deck)
            if (std::find(mine.begin(), mine.end(), pick) == mine.end()) { cambc::draft::pick(pick); return; }
    };

    if (first) {
        first = false;  // set first: an exception must not retry this on later (100k) draft turns
        cambc::draft_memory = std::string_view("main-bot v1");
        // The first draft turn has 10x fuel: summarise the map before the first pick.
        // If anything throws, the fallback deck still picks this turn.
        try {
            const auto summary = draft::summarize();
            draft::log_summary(summary);
#ifdef HAVE_DRAFT_MODEL
            draft::compute_values(summary);
            model_ok = true;
#endif
        } catch (...) {
            model_ok = false;
        }
    }
#ifdef HAVE_DRAFT_MODEL
    if (model_ok) {
        try {
            if (auto c = draft::best_pick(int(cambc::draft::team_size()))) {
                cambc::draft::pick(*c);
                tel::emit("draftdone", "fuel_left", cambc::fuel_remaining());
                return;
            }
            tel::emit("draftfallback", "why", "no_pick");
        } catch (const std::exception& e) {
            tel::emit("draftfallback", "why", e.what());
        }
    }
#endif
    pick_fallback();
}
