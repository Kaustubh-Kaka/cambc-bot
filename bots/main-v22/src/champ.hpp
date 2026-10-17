#pragma once
// Champion kit (read from the API, not hardcoded) and a closed-form camp-clear estimate.
// Sim rules verified in-engine (SUMMARY §12): first hit is free, a stunned camp skips its
// attack, stationary champions can basic attack AND cast in the same turn, one cast per turn.
#include <cambc.h>
#include <algorithm>
#include <array>
#include <vector>

namespace champ {

struct Slot {
    cambc::ability_kind kind{};
    float modifier = 0, range = 0;
    bool excl_walk = false;
};

struct Kit {
    bool ranged = false;
    bool splash = false;            // Varg: basic attacks splash Strength in radius 1
    std::array<Slot, 2> slots{};
    int n_slots = 0;

    void load() {
        auto& me = cambc::self();
        ranged = me.attack_range() > 1;
        splash = me.passive() == cambc::passive_type::splash_attack;
        n_slots = 0;
        for (const auto& a : me.abilities()) {
            if (!a.info()) continue;
            Slot s;
            std::visit([&](const auto& p) {
                using T = std::decay_t<decltype(p)>;
                s.kind = T::kind;
                s.excl_walk = p.exclusive_with_movement;
                if constexpr (requires { p.modifier; }) s.modifier = p.modifier;
                if constexpr (requires { p.range; }) s.range = p.range;
            }, *a.info());
            slots[a.slot()] = s;
            n_slots = std::max<int>(n_slots, int(a.slot()) + 1);
        }
    }
    bool has(cambc::ability_kind k) const {
        for (int i = 0; i < n_slots; ++i) if (slots[i].kind == k) return true;
        return false;
    }
};

inline Kit& kit() {
    static Kit k = [] { Kit x; x.load(); return x; }();
    return k;
}

// Base strength per camp type (GameRules). Live strength() needs vision.
inline float camp_strength(cambc::camp_type t) {
    switch (t) {
    case cambc::camp_type::wolf: return 20;
    case cambc::camp_type::elk: return 60;
    case cambc::camp_type::monolith: return 200;
    default: return 0;
    }
}

struct Monster { float hp, str; };

struct SimResult {
    int turns = 0;          // turns until the group is dead (cap = did not finish)
    float damage = 0;       // HP we lose
    bool finished = false;
};

// Kill order: damaging monsters first (most strength per HP), clusters last.
inline void order(std::vector<Monster>& ms) {
    std::sort(ms.begin(), ms.end(), [](const Monster& a, const Monster& b) {
        return a.str * b.hp > b.str * a.hp;
    });
}

// Closed-form clear estimate, O(monsters) (a turn-by-turn simulator cost ~15k fuel; removed 2026-10-17). Kill order as in order().
// Monster i (cumulative HP H_i) dies at T_i = ceil(H_i / dpt); it hits us T_i - 1 times (first hit free).
// Each stun slot cancels one hit of the strongest live monster per 9-turn cycle; shields absorb per cycle.
// pack: weight of the 2nd+ damaging monster. Telemetry shows packs hurt about half as much as the
// all-in-range sum (not every monster reaches us at once): 3 wolves cost 0.53x, 2 wolves 0.67x of raw.
inline SimResult estimate(std::vector<Monster>& ms, float str, float focus, float mitigation, float dpt_all,
                          int helpers = 1, float pack = 1.0f) {
    const Kit& k = kit();
    order(ms);
    SimResult r;
    float cum = 0, raw = 0, max_str = 0;
    int danger_turns = 0;  // turns while at least one damaging monster lives
    int damaging = 0;
    const int n = int(ms.size());
    const float team_dpt = dpt_all * float(helpers);
    for (int i = 0; i < n; ++i) {
        cum += ms[i].hp;
        // Splash effectively adds damage while two or more monsters live.
        const float eff = (n - i >= 2 && k.splash) ? team_dpt + str * 0.8f : team_dpt;
        const int t = int(cum / std::max(1.0f, eff)) + 1;
        raw += ms[i].str * float(std::max(0, t - 1)) * (damaging > 0 ? pack : 1.0f);
        if (ms[i].str > 0) {
            ++damaging;
            max_str = std::max(max_str, ms[i].str);
            danger_turns = t;
        }
        r.turns = t;
    }
    // Stuns cancel one hit per 9-turn cycle; a shield absorbs at most 5 hits per cast. Only while in danger.
    const float cycles = danger_turns > 1 ? float(danger_turns - 1) / 9.0f + 1.0f : 0.0f;
    for (int s = 0; s < k.n_slots; ++s) {
        const auto& sl = k.slots[s];
        if (sl.kind == cambc::ability_kind::cc) raw -= cycles * max_str;
        if (sl.kind == cambc::ability_kind::shield) raw -= cycles * std::min(sl.modifier * focus, 5 * max_str);
    }
    // Camps hit the nearest champion only; with helpers assume the damage is shared.
    r.damage = std::max(0.0f, raw) * mitigation / float(helpers);
    r.finished = r.turns < 400;
    return r;
}

// True when a Focus shard adds more damage per turn than a Strength shard: growth values times what each
// stat feeds (basic attacks + resets + Varg's splash vs the Focus multipliers of damaging casts, 8-turn
// cooldowns; AoE counted for 1.5 targets). Stellar and Cassi come out Focus; physical kits Strength.
inline bool focus_main() {
    static const bool r = [] {
        const Kit& k = kit();
        const auto st = cambc::self().base_stats();
        float per_str = 1.0f, per_foc = 0.0f;
        for (int s = 0; s < k.n_slots; ++s) {
            const auto& sl = k.slots[s];
            if (sl.kind == cambc::ability_kind::attack_reset) per_str += 1.0f / 8;
            else if (sl.kind == cambc::ability_kind::damage || sl.kind == cambc::ability_kind::cc)
                per_foc += sl.modifier / 8;
            else if (sl.kind == cambc::ability_kind::aoe_damage) per_foc += 1.5f * sl.modifier / 8;
        }
        if (k.splash) per_str *= 1.6f;
        return st.focus_growth * per_foc > st.strength_growth * per_str;
    }();
    return r;
}

// Rough damage per turn for target scoring (no sim).
inline float dpt(float str, float focus) {
    const Kit& k = kit();
    float d = str;
    for (int s = 0; s < k.n_slots; ++s) {
        const auto& sl = k.slots[s];
        if (sl.kind == cambc::ability_kind::attack_reset) d += str / 8;
        else if (sl.kind == cambc::ability_kind::damage || sl.kind == cambc::ability_kind::cc
                 || sl.kind == cambc::ability_kind::aoe_damage) d += sl.modifier * focus / 8;
    }
    return d;
}

} // namespace champ
