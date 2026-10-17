// M1 controller: safe camp farming. Each turn, in priority order:
//   dead -> shop | channel -> wait | spawn -> shop + heal | enemy in range -> fight or back off
//   | low HP -> recall | full bag -> bank | fight/capture target camp | pick a new safe target.
// Targets are scored by (gems + w*gold) / (travel + clear + capture) and accepted only if the
// clear simulator says we finish with HP to spare.
#include "bot.hpp"
#include <cstdio>
#include "actions.hpp"
#include "plan.hpp"
#if __has_include("rl_macro_gen.hpp")
#include "rl_macro_gen.hpp"
#define HAVE_RLM 1
#endif

// ---------------------------------------------------------------- setup & memory

void Bot::init() {
    auto& map = mapcache::get();
    const std::uint32_t id = map.id();
    cfg::select_map(id);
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
    if (mine == int(cambc::champion_type::cassi)) {
        const auto it = std::find(types.begin(), types.end(), int(cambc::champion_type::issac));
        if (it != types.end() && it - types.begin() < 6) partner_slot = int(it - types.begin());
    }
    (void)champ::kit();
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
        if (cfg::P.stat_retarget && idx % 6 == 0
            && (champ::focus_main() || (cfg::P.focus_cc && (me.champion_name() == cambc::champion_type::tavi
                                                            || me.champion_name() == cambc::champion_type::ren))))
            item = cambc::item_type(idx + 2);
        if (me.gold_count() < item.cost() || !me.can_buy(item)) break;
        me.buy(item);
        ++shards_bought;
    }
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

#ifdef HAVE_RLM
// Macro policy inputs, in tools/rl_macro.py FEATS order: own type one-hot, HP share, max HP, bag, gold, path distance to
// our spawn and to tribute range of an altar, round, both scores, ours = 1, then champions within 8.
int Bot::rl_macro_action() {
    auto& me = cambc::self();
    auto& map = mapcache::get();
    const vec2 p = me.position();
    static const cambc::champion_type kEnum[] = {cambc::champion_type::ryth, cambc::champion_type::vesper_vale,
        cambc::champion_type::vendetta, cambc::champion_type::cassi, cambc::champion_type::issac, cambc::champion_type::stellar,
        cambc::champion_type::prism, cambc::champion_type::marcella, cambc::champion_type::willow, cambc::champion_type::ren,
        cambc::champion_type::varg, cambc::champion_type::tavi};
    float x[rlm::kIn] = {};
    const auto mine = me.champion_name();
    for (int i = 0; i < 12; ++i) x[i] = mine == kEnum[i] ? 1.0f : 0.0f;
    const float mhp = std::max(1.0f, float(me.max_health()));
    x[12] = me.health() / mhp;
    x[13] = mhp / 1000;
    x[14] = float(me.gem_count()) / 100;
    x[15] = float(me.gold_count()) / 100;
    x[16] = float(std::min(60, int(map.spawn_field().get(p)))) / 30;
    x[17] = float(std::min(60, int(map.altar_field().get(p)))) / 30;
    x[18] = float(cambc::round_number()) / 1000;
    x[19] = float(S().score_us) / 1000;
    x[20] = float(S().score_them) / 1000;
    x[21] = 1;
    float e8 = 0, ehp8 = 0, enear = 9, ebag8 = 0, a8 = 0, dead = 0;
    for (const auto& e : S().enemies) {
        if (!e.is_visible() || !e.is_alive()) continue;
        const int d = dist(p, e.position());
        if (d > 8) continue;
        e8 += 1; ehp8 += e.health() / 1000; enear = std::min(enear, float(d)); ebag8 += float(e.gem_count()) / 100;
    }
    for (const auto& a : S().allies) {
        if (!a.is_alive()) { dead += 1; continue; }
        if (a.is_visible() && !(a.position() == p) && dist(p, a.position()) <= 8) a8 += 1;
    }
    const float tail[6] = {e8, ehp8, enear / 8, ebag8, a8, dead};
    for (int i = 0; i < 6; ++i) x[22 + i] = tail[i];
    float h0[rlm::kHidden], h1[rlm::kHidden];
    for (int i = 0; i < rlm::kIn; ++i) x[i] = (x[i] - rlm::kMu[i]) / rlm::kSd[i];
    for (int j = 0; j < rlm::kHidden; ++j) {
        float s = rlm::kB0[j];
        for (int i = 0; i < rlm::kIn; ++i) s += rlm::kW0[j * rlm::kIn + i] * x[i];
        h0[j] = std::max(0.0f, s);
    }
    for (int j = 0; j < rlm::kHidden; ++j) {
        float s = rlm::kB1[j];
        for (int i = 0; i < rlm::kHidden; ++i) s += rlm::kW1[j * rlm::kHidden + i] * h0[i];
        h1[j] = std::max(0.0f, s);
    }
    int best = 0;
    float best_v = -1e30f;
    for (int j = 0; j < rlm::kOut; ++j) {
        float s = rlm::kB2[j];
        for (int i = 0; i < rlm::kHidden; ++i) s += rlm::kW2[j * rlm::kHidden + i] * h1[i];
        if (s > best_v) { best_v = s; best = j; }
    }
    return best;
}
#endif

// ---------------------------------------------------------------- turn

void Bot::act() {
    auto& me = cambc::self();
    auto& map = mapcache::get();

    if (!me.is_alive()) { shop(); claim(-1); return; }
    if (cfg::P.cap_recall && cap_recall_group >= 0) {
        // The capture must land before the recall does (the recall moves us off the reward tiles): cancel it the turn
        // before landing if the reward is still pending.
        const int now_c = int(cambc::round_number());
        if (!me.is_recalling()) cap_recall_group = -1;
        else if (now_c >= cap_recall_due - 1) {
            if (group_state(cap_recall_group, true) == 1) {
                try { me.cancel_recall(); tel::emit("caprecall", "cancel", 1); } catch (const cambc::error&) {}
            }
            cap_recall_group = -1;
        }
    }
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

    if (cfg::P.recall_quiet > 0)
        for (const auto& e : S().enemies)
            if (e.is_visible() && e.is_alive()) enemy_seen_round = int(cambc::round_number());
    if (cfg::P.heal_allies) heal_allies();
    mark("champions");
    if (cfg::P.adapt) adapt_aggression();
    if (fight_champions()) return;

    // Respawn waves (v15 fragment/collision: enemies wait outside our spawn and pick us off one by one as we leave):
    // hold on spawn while the enemies close by outnumber us there, until allies arrive or they leave (capped).
    if (cfg::P.spawn_wait > 0) {
        int en = 0, al = 1;
        if (home) {
            for (const auto& e : S().enemies)
                en += e.is_visible() && e.is_alive() && dist(me.position(), e.position()) <= cfg::P.spawn_wait;
            for (const auto& a : S().allies)
                al += a.is_visible() && a.is_alive() && !(a.position() == me.position()) && dist(me.position(), a.position()) <= 3;
        }
        const int now_r = int(cambc::round_number());
        if (en <= al) hold_start = -1;            // the cap clears only once the threat is gone
        else if (hold_start < 0) hold_start = now_r;
        if (hold_start >= 0 && now_r - hold_start < 40) { tel::phase = "hold"; claim(-1); return; }
    }

    // Heal on spawn (turn-end healing) before heading out again.
    if (home && me.health() < me.max_health() * cfg::P.heal_frac) { claim(-1); return; }

    int macro = -1;  // cfg::P.rl_macro: 0 farm, 1 home, 2 bank
#ifdef HAVE_RLM
    // Not mid-clear: leaving a camp half-cleared to bank or recall (as the rules never do) cost 263 -> 156 on pool v4.
    if (cfg::P.rl_macro && !home && !(engage_round >= 0 && target >= 0)) {
        mark("macro");
        macro = rl_macro_action();
        if (macro != rlm_last) { tel::emit("rlm", "a", macro, "hp", int(me.health()), "bag", me.gem_count()); rlm_last = macro; }
        if (macro == 2 && me.gem_count() > 0) { tel::phase = "rlm_bank"; claim(-1); if (bank_gems(true)) return; }
    }
#endif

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
    bool go_home = !engaged && (me.health() < me.max_health() * cfg::P.recall_frac || shop_trip);
    if (macro == 1 && cfg::P.rl_macro <= 2) go_home = true;
    else if (macro == 0 && cfg::P.rl_macro == 1) go_home = false;
    if (go_home) {
        bool threatened = false;
        for (const auto& [tile, hp] : S().camp_hp) threatened |= hp > 0 && dist(me.position(), tile) <= 3;
        for (const auto& e : S().enemies) threatened |= e.is_visible() && dist(me.position(), e.position()) <= 5;
        // Last turn's recall was cancelled by damage from something we cannot see (an enemy in a bush:
        // ambush, v10 lost Stellar and Tavi re-channelling in place). Walk away instead.
        const int now_r = int(cambc::round_number());
        threatened |= recall_round == now_r - 1 && me.health() < recall_hp;
        // An enemy seen a moment ago is still there (fog, bush): v14 scrims lost channels to bursts 1-2 rounds later.
        threatened |= cfg::P.recall_quiet > 0 && now_r - enemy_seen_round <= cfg::P.recall_quiet;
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
    if (!engaged && int(me.gem_count()) >= cap && !(macro == 0 && cfg::P.rl_macro == 1) && bank_gems(true)) return;
    if (cfg::P.bank_steps && !engaged && me.gem_count() >= 40) {
        // Forge's stepped banking (larp/cambc, +10 points there): the bag worth a trip grows with the walk to the altar.
        const int bag = int(me.gem_count()), d = map.altar_field().get(me.position());
        if (((bag >= 40 && d <= 10) || (bag >= 60 && d <= 20) || (bag >= 100 && d <= 35) || bag >= 110) && bank_gems(true)) return;
    }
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


    // Cassi & Issac die together, and Cassi (700 HP) is the weak link: v14 sent them to different camps and the pick
    // died every ~70 rounds on fragment (Cassi caught alone). Cassi takes Issac's target and stays at his side.
    if (cfg::P.ci_pair && partner_slot >= 0) {
        const cambc::champion* issac = nullptr;
        for (const auto& c : S().allies)
            if (c.is_visible() && c.is_alive() && c.champion_name() == cambc::champion_type::issac) issac = &c;
        const int pg = (S().shm[partner_slot] & 0x7f) - 1;
        if (pg >= 0 && pg != target && pg < int(map.groups.size()) && !(cfg::P.capture_one && avoid_until[pg] > int(cambc::round_number()))) {
            target = pg;
            coop = false;
            engage_round = -1;
            progress_target = -1;
            tel::emit("goal", "group", target, "pair", 1);
        }
        if (issac && engage_round < 0 && (pg < 0 || dist(me.position(), issac->position()) > 3)) {
            // move_towards(issac's tile) never moved: the SDK refuses a blocked target, and his own body blocks it
            // (v16-v19 rows: Cassi stood still 100+ rounds holding her bag). Step to a free tile in reach of him.
            if (dist(me.position(), issac->position()) > 2) approach(*issac);
            claim(target);
            return;
        }
    }

    if (cfg::P.retarget_gain > 0 && target >= 0 && engage_round < 0 && !coop && !(cfg::P.ci_pair && partner_slot >= 0)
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
