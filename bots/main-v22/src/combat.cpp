// Fights against enemy champions: engage, stand, disengage or flee; carrier hunting; healing allies.
#include "actions.hpp"
#include "bot.hpp"
#if __has_include("rl_gen.hpp")
#include "rl_gen.hpp"
#define HAVE_RL 1
#endif

// Only fights enemies already in reach; never chases. Returns true if the turn was used.
// Adaptive aggression: opponents differ. Some gank all game (v15 scrims: Kaizen/Unimportant killed us 20+ times
// while we kept farming and fled), others farm and ignore us (we lost farm time to fights). Same rule in every
// process, from shared team vision, so the team agrees without shared memory.
void Bot::adapt_aggression() {
    const int now = int(cambc::round_number());
    if (adapt_mode < 0) {
        base_fight_ratio = cfg::P.fight_ratio;
        base_stand = cfg::P.stand_reach;
        base_spawn_wait = cfg::P.spawn_wait;
    }
    // Keyed by champion type; a body missing from the list counts as dead (the list may skip dead allies).
    auto died = [&](vec2 at) {
        if (!pvp_deaths.empty() && pvp_deaths.back() == now) return;  // one fight (C&I: two bodies) = one event
        for (const auto& e : S().enemies)
            if (e.is_visible() && e.is_alive() && dist(e.position(), at) <= 5) { pvp_deaths.push_back(now); return; }
    };
    std::array<bool, 16> present{};
    for (const auto& a : S().allies) {
        const int type = int(a.champion_name());
        if (type < 0 || type >= int(ally_seen.size())) continue;
        auto& s = ally_seen[type];
        const bool alive = a.is_alive();
        present[type] = true;
        if (s.known && s.alive && !alive) died(s.pos);
        s.known = true;
        s.alive = alive;
        if (alive && a.is_visible()) s.pos = a.position();
    }
    for (int t = 0; t < int(ally_seen.size()); ++t)
        if (ally_seen[t].known && ally_seen[t].alive && !present[t]) { died(ally_seen[t].pos); ally_seen[t].alive = false; }
    std::erase_if(pvp_deaths, [&](int r) { return r < now - cfg::P.adapt_window; });
    const int n = int(pvp_deaths.size());
    const int mode = n >= cfg::P.adapt_hi ? 2 : n == 0 ? 0 : 1;
    if (mode == 2) {
        cfg::P.fight_ratio = base_fight_ratio;
        cfg::P.stand_reach = std::max(base_stand, cfg::P.adapt_stand);
        cfg::P.spawn_wait = std::max(base_spawn_wait, 6);
    } else {
        cfg::P.fight_ratio = mode == 0 ? std::max(base_fight_ratio, cfg::P.adapt_farm_ratio) : base_fight_ratio;
        cfg::P.stand_reach = base_stand;
        cfg::P.spawn_wait = base_spawn_wait;
    }
    if (mode != adapt_mode) tel::emit("adapt", "mode", mode, "pvp_deaths", n);
    adapt_mode = mode;
}

bool Bot::fight_champions() {
    try {
        return fight_champions_inner();
    } catch (const cambc::error& e) {
        if (e.code() != cambc::error_code::api_not_in_vision) throw;
        return false;  // target slipped out of vision (bush, death) mid-turn
    }
}

// The team's shared target among enemies within 4 of us (focus_fire): weak and rich first. Spreading damage over a
// group kills nobody; the same rule in every process (same team vision) makes the bodies converge on one enemy.
// focus_approach 2: C&I bodies never step in (one caught body kills both), others only into a 2-on-1 or better.
bool Bot::focus_gang(const cambc::champion& target) const {
    const auto t = cambc::self().champion_name();
    if (t == cambc::champion_type::cassi || t == cambc::champion_type::issac) return false;
    int reach = 0;
    for (const auto& a : S().allies) reach += a.is_visible() && a.is_alive() && dist(a.position(), target.position()) <= 4;
    return reach >= 2;  // the list includes us
}

#ifdef HAVE_RL
// Fight policy inputs, in tools/rl_fight.py aggregate() order: own type one-hot, HP share, max HP, bag, distance from our
// spawn centre, round, ours = 1; then allies (nearest 4 within 8) and enemies (nearest 5 within 8) summarised.
int Bot::rl_action() {
    auto& me = cambc::self();
    const vec2 p = me.position();
    static const vec2 home = [] {
        const auto tiles = mapcache::get().ally_spawn.positions();
        float x = 0, y = 0;
        for (auto t : tiles) { x += float(t.x); y += float(t.y); }
        const float n = float(std::max<std::size_t>(tiles.size(), 1));
        return vec2{int(x / n + 0.5f), int(y / n + 0.5f)};
    }();
    static const char* kTypes[] = {"ryth", "vesper_vale", "vendetta", "cassi", "issac", "stellar", "prism", "marcella",
                                   "willow", "ren", "varg", "tavi"};
    static const cambc::champion_type kEnum[] = {cambc::champion_type::ryth, cambc::champion_type::vesper_vale,
        cambc::champion_type::vendetta, cambc::champion_type::cassi, cambc::champion_type::issac, cambc::champion_type::stellar,
        cambc::champion_type::prism, cambc::champion_type::marcella, cambc::champion_type::willow, cambc::champion_type::ren,
        cambc::champion_type::varg, cambc::champion_type::tavi};
    (void)kTypes;
    float x[rl::kIn] = {};
    const auto mine = me.champion_name();
    for (int i = 0; i < 12; ++i) x[i] = mine == kEnum[i] ? 1.0f : 0.0f;
    const float mhp = std::max(1.0f, float(me.max_health()));
    x[12] = me.health() / mhp;
    x[13] = mhp / 1000;
    x[14] = float(me.gem_count()) / 100;
    x[15] = float(dist(p, home)) / 30;
    x[16] = float(cambc::round_number()) / 1000;
    x[17] = 1;
    struct E { int d; float hp, frac; int bag; bool ci; };
    E al[16], en[16];
    int na = 0, ne = 0;
    for (const auto& a : S().allies) {
        if (na >= 16 || !a.is_visible() || !a.is_alive() || a.position() == p) continue;
        const int d = dist(p, a.position());
        if (d <= 8) al[na++] = {d, a.health(), 0, 0, false};
    }
    for (const auto& e : S().enemies) {
        if (ne >= 16 || !e.is_visible() || !e.is_alive()) continue;
        const int d = dist(p, e.position());
        if (d > 8) continue;
        const auto t = e.champion_name();
        en[ne++] = {d, e.health(), e.health() / std::max(1.0f, float(e.max_health())), int(e.gem_count()),
                    t == cambc::champion_type::cassi || t == cambc::champion_type::issac};
    }
    auto by_d = [](const E& a, const E& b) { return a.d < b.d; };
    std::sort(al, al + na, by_d);
    std::sort(en, en + ne, by_d);
    na = std::min(na, 4);
    ne = std::min(ne, 5);
    float a4 = 0, ahp4 = 0, e4 = 0, ehp4 = 0, ehp8 = 0, near = 99, minfrac = 2, ci4 = 0, ebag4 = 0;
    for (int i = 0; i < na; ++i) if (al[i].d <= 4) { a4 += 1; ahp4 += al[i].hp / 1000; }
    for (int i = 0; i < ne; ++i) {
        ehp8 += en[i].hp / 1000;
        near = std::min(near, float(en[i].d));
        if (en[i].d > 4) continue;
        e4 += 1; ehp4 += en[i].hp / 1000; minfrac = std::min(minfrac, en[i].frac);
        ci4 += en[i].ci; ebag4 += float(en[i].bag) / 100;
    }
    const float agg[11] = {a4, ahp4, float(na), e4, ehp4, ehp8, near / 8, minfrac, ci4, ebag4, ahp4 - ehp4};
    for (int i = 0; i < 11; ++i) x[18 + i] = agg[i];
    // MLP: normalise, 2 x (Linear + ReLU), Linear -> 6 logits [action][die, kill].
    float h0[rl::kHidden], h1[rl::kHidden], o[rl::kOut == 3 ? 3 : 9];
    for (int i = 0; i < rl::kIn; ++i) x[i] = (x[i] - rl::kMu[i]) / rl::kSd[i];
    for (int j = 0; j < rl::kHidden; ++j) {
        float s = rl::kB0[j];
        for (int i = 0; i < rl::kIn; ++i) s += rl::kW0[j * rl::kIn + i] * x[i];
        h0[j] = std::max(0.0f, s);
    }
    for (int j = 0; j < rl::kHidden; ++j) {
        float s = rl::kB1[j];
        for (int i = 0; i < rl::kHidden; ++i) s += rl::kW1[j * rl::kHidden + i] * h0[i];
        h1[j] = std::max(0.0f, s);
    }
    if constexpr (rl::kOut == 3) {  // distilled policy (rl_fight.py distill): approach / hold / retreat logits
        int best = 0;
        float best_v = -1e30f;
        for (int j = 0; j < 3; ++j) {
            float s = rl::kB2[j];
            for (int i = 0; i < rl::kHidden; ++i) s += rl::kW2[j * rl::kHidden + i] * h1[i];
            if (s > best_v) { best_v = s; best = j; }
        }
        return best;
    }
    for (int j = 0; j < 9; ++j) {
        float s = rl::kB2[j];
        for (int i = 0; i < rl::kHidden; ++i) s += rl::kW2[j * rl::kHidden + i] * h1[i];
        o[j] = j % 3 == 2 ? s * 100 : 1.0f / (1.0f + std::exp(-s));  // [action][P(die), P(kill), farmed gems]
    }
    const float win = cfg::P.focus_kill_gems + ebag4 * 100, lose = cfg::P.focus_kill_gems + float(me.gem_count());
    int best = 1;
    float best_v = -1e9f;
    for (int a = 0; a < 3; ++a) {
        const float v = o[a * 3 + 1] * win - o[a * 3] * lose + o[a * 3 + 2];
        if (v > best_v) { best_v = v; best = a; }
    }
    return best;
}
#endif

const cambc::champion* Bot::focus_target() const {
    auto& me = cambc::self();
    const cambc::champion* best = nullptr;
    float best_score = 0;
    for (const auto& e : S().enemies) {
        if (!e.is_visible() || !e.is_alive() || dist(me.position(), e.position()) > std::max(me.attack_range(), 4)) continue;
        const vec2 at = e.position();
        int reach = 0;
        for (const auto& a : S().allies) reach += a.is_visible() && a.is_alive() && dist(a.position(), at) <= 4;
        float kills = 1, bag = float(e.gem_count());
        const auto t = e.champion_name();
        if (t == cambc::champion_type::cassi || t == cambc::champion_type::issac) {
            const auto partner = t == cambc::champion_type::cassi ? cambc::champion_type::issac : cambc::champion_type::cassi;
            for (const auto& o : S().enemies)
                if (o.is_visible() && o.is_alive() && o.champion_name() == partner) { kills = 2; bag += float(o.gem_count()); }
        }
        const float turns = std::max(1.0f, e.health()) / float(std::max(reach, 1));
        const float score = (kills * cfg::P.focus_kill_gems + bag) / turns;
        if (!best || score > best_score) { best = &e; best_score = score; }
    }
    return best;
}

bool Bot::fight_champions_inner() {
    auto& me = cambc::self();
    const cambc::champion* best = nullptr;
    if (cfg::P.focus_fire) best = focus_target();
    else for (const auto& e : S().enemies) {
        if (!e.is_visible() || !e.is_alive()) continue;
        if (dist(me.position(), e.position()) > std::max(me.attack_range(), 4)) continue;
        if (cfg::P.hunt_bag > 0) {  // carriers first: a kill takes their bag
            auto value = [](const cambc::champion& c) { return c.health() - 15.0f * float(c.gem_count()); };
            if (!best || value(e) < value(*best)) best = &e;
        } else if (!best || e.health() < best->health()) best = &e;
    }
#ifdef HAVE_RL
    if (cfg::P.rl_fight && best && dist(me.position(), best->position()) <= 4) {
        const int a = rl_action();
        if (a != rl_last) { tel::emit("rl", "a", a); rl_last = a; }
        const bool home = at_spawn();
        if (a == 1 && cfg::P.rl_fight == 2) goto rules;  // hold: keep the hand-written behaviour
        if (a == 2 && !home) {
            tel::phase = "rl_retreat";
            if (cfg::P.flee_strike) flee_hit();
            mapcache::step_along(mapcache::get().spawn_field());
            if (cfg::P.dash_escape) dash_along(mapcache::get().spawn_field(), 2, "escape");
            return true;
        }
        tel::phase = a == 0 ? "rl_approach" : "rl_hold";
        const bool moved = a == 0 && !home && dist(me.position(), best->position()) > me.attack_range() && approach(*best);
        strike(*best, moved, stun_str(*best));
        return true;
    }
rules:
#endif
    const bool can_finish = best && best->health() <= me.strength() * 2 + me.focus() * 2;
    // Equal move speed: running from an enemy already in reach only gives it free hits (v15 platform: 64% of
    // PvP deaths came within 12 rounds of a flee/disengage, mostly 1v1 at half HP). Turn and fight instead.
    if (cfg::P.stand_reach > 0 && best && dist(me.position(), best->position()) <= cfg::P.stand_reach) {
        tel::phase = "stand";
        // At spawn (enemies cannot enter): hit what is in range, never step out after it.
        const bool moved = dist(me.position(), best->position()) > me.attack_range() && !at_spawn() && approach(*best);
        strike(*best, moved, stun_str(*best));
        return true;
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
                tel::phase = "disengage";
                if (target >= 0) { avoid_until[target] = int(cambc::round_number()) + 20; claim(-1); }
                target = -1;
                engage_round = -1;
                tel::emit("disengage", "hp", me.health(), "ally_hp", ahp, "enemy_hp", ehp, "d", nearest);
                if (cfg::P.flee_strike) flee_hit();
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
    const bool winning = me.health() >= best->health() * cfg::P.fight_ratio || can_finish || must_stop;
    if (!winning && me.health() < me.max_health() * cfg::P.flee_frac && !at_spawn()) {
        tel::phase = "flee";
        if (cfg::P.flee_strike) flee_hit();
        mapcache::step_along(mapcache::get().spawn_field());
        if (cfg::P.dash_escape) dash_along(mapcache::get().spawn_field(), 2, "escape");
        tel::emit("flee", "hp", me.health(), "enemy_hp", best->health());
        return true;
    }
    if (!winning) return false;
    tel::phase = "pvp";
    if (cfg::P.focus_fire && cfg::P.focus_approach > 0 && dist(me.position(), best->position()) > me.attack_range() && !at_spawn()
        && (cfg::P.focus_approach == 1 || focus_gang(*best))) {
        const bool moved = approach(*best);  // melee: the shared target is rarely adjacent already
        strike(*best, moved, stun_str(*best));
        return true;
    }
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
