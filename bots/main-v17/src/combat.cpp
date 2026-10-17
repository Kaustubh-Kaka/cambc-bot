// Fights against enemy champions: engage, stand, disengage or flee; carrier hunting; healing allies.
#include "actions.hpp"
#include "bot.hpp"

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
        mapcache::step_along(mapcache::get().spawn_field());
        if (cfg::P.dash_escape) dash_along(mapcache::get().spawn_field(), 2, "escape");
        tel::emit("flee", "hp", me.health(), "enemy_hp", best->health());
        return true;
    }
    if (!winning) return false;
    tel::phase = "pvp";
    if (cfg::P.focus_fire && dist(me.position(), best->position()) > me.attack_range() && !at_spawn()) {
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
