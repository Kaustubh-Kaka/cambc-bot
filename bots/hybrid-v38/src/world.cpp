// World: static map caches built on the first turn, lazily built per-group distance
// fields, and the per-turn observation pass that keeps this bot's memory of every
// camp group up to date.
#include "forge.h"

#include <algorithm>
#include <span>

World world;

namespace {

void build_field(const bc::bitboard& walls, const bc::bitboard& roots, Field& out) {
    bc::distance_field f;
    bc::bitboard visited;
    f.compute(walls, roots, visited);
    const std::size_t n = static_cast<std::size_t>(world.W) * world.H;
    out.d.reset(new std::uint16_t[n]);
    f.export_linear_buffer(std::span<std::uint16_t>{ out.d.get(), n });
}

bool read_champion(std::uint32_t h, Seen& s) {
    bc::detail::champion_info ci{};
    if (bc::detail::sdk_champion(h, &ci) != 0) return false;
    const auto st = bc::champion_state::from_bits_retain(static_cast<std::uint32_t>(ci.state));
    if (st.is_dead() || ci.x < 0) return false;
    s.handle = h;
    s.pos = { ci.x, ci.y };
    s.hp = ci.health;
    s.max_hp = std::max(1.0f, ci.max_health);
    s.str = ci.strength;
    s.foc = ci.focus;
    s.range = ci.attack_range;
    s.type = static_cast<bc::champion_type>(ci.type);
    s.recalling = st.contains(bc::champion_state::recalling);
    s.submitting = st.contains(bc::champion_state::submitting_gems);
    s.teleporting = st.contains(bc::champion_state::teleporting);
    s.threat = s.str * 1.12f + 0.3f * s.foc;
    for (std::uint32_t i = 0; i < 2; ++i) {
        std::int32_t c = 1;
        if (bc::detail::sdk_champion_cooldown(h, i, &c) == 0) s.cd[i] = c;
    }
    return true;
}

} // namespace

void World::init() {
    W = bc::map::width();
    H = bc::map::height();

    static_block = bc::map::walls() | bc::map::holes() | bc::map::altars() | bc::map::spawn_region(bc::team::enemy);
    const std::size_t nb = bc::bitboard::linear_buffer_size(); // bit-packed: (W*H+7)/8 bytes
    blockb.assign(nb, 0);
    static_block.export_linear_buffer(std::span<std::uint8_t>{ blockb.data(), nb });
    visb.assign(nb, 0);

    altars = bc::map::altars().positions();
    my_spawn = bc::map::spawn_region(bc::team::ally);
    my_spawn_tiles = my_spawn.positions();
    const auto enemy_tiles_v = bc::map::spawn_region(bc::team::enemy).positions();
    auto centroid = [](const std::vector<vec2>& v) {
        long sx = 0, sy = 0;
        for (auto p : v) { sx += p.x; sy += p.y; }
        const long k = std::max<long>(1, static_cast<long>(v.size()));
        return vec2{ static_cast<std::int32_t>(sx / k), static_cast<std::int32_t>(sy / k) };
    };
    my_spawn_c = centroid(my_spawn_tiles);
    enemy_spawn_c = centroid(enemy_tiles_v);

    altar_adj.clear();
    for (auto a : altars) altar_adj.draw_chebyshev(a, 1.0f);
    altar_adj &= ~static_block;

    // Camp groups (static layout; one batched engine query).
    const auto raw = bc::map::camp_groups();
    std::array<float, 5> type_hp{ 1350, 2400, 500, 500, 20000 }, type_str{ 20, 60, 0, 0, 200 };
    std::array<bool, 5> type_known{};
    groups.clear();
    groups.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size(); ++i) {
        const auto& rg = raw[i];
        Group g;
        g.index = static_cast<int>(i);
        g.handle = static_cast<std::uint32_t>(static_cast<bc::handle_camp_group_t>(rg));
        g.gems = static_cast<int>(rg.gem_value());
        g.gold = static_cast<int>(rg.gold_value());
        g.respawn = rg.max_respawn_timer();
        // Reserve once: every heap allocation costs hundreds of fuel in wasm.
        const std::size_t nm = rg.camps().size();
        g.members.reserve(nm);
        g.objs.reserve(nm);
        g.handles.reserve(nm);
        g.hp.reserve(nm);
        long sx = 0, sy = 0;
        for (const auto& c : rg.camps()) {
            const auto t = static_cast<std::size_t>(c.kind());
            if (t < 5 && !type_known[t]) {
                const auto s = c.base_stats();
                type_hp[t] = s.base_health;
                type_str[t] = s.base_strength;
                type_known[t] = true;
            }
            g.objs.push_back(c);
            g.handles.push_back(static_cast<std::uint32_t>(static_cast<bc::handle_camp_t>(c)));
            Member m;
            m.pos = c.spawn_position();
            m.type = c.kind();
            m.max_hp = t < 5 ? type_hp[t] : 1000.0f;
            m.strength = t < 5 ? type_str[t] : 0.0f;
            g.members.push_back(m);
            g.max_hp_total += m.max_hp;
            g.dps_total += m.strength;
            if (m.strength > 0) ++g.attackers;
            if (m.type == bc::camp_type::monolith) g.has_monolith = true;
            if (m.type == bc::camp_type::elk) g.has_elk = true;
            sx += m.pos.x;
            sy += m.pos.y;
        }
        const long k = std::max<long>(1, static_cast<long>(g.members.size()));
        g.center = { static_cast<std::int32_t>(sx / k), static_cast<std::int32_t>(sy / k) };
        for (const auto& m : g.members) g.radius = std::max(g.radius, cheb(m.pos, g.center));
        for (const auto& m : g.members) {
            int adj = 0;
            for (const auto& o : g.members)
                if (&o != &m && cheb(o.pos, m.pos) <= 1) ++adj;
            g.adj_max = std::max(g.adj_max, adj);
        }
        g.harmless = g.dps_total <= 0.0f;
        g.cheb_enemy = cheb(g.center, enemy_spawn_c);
        for (const auto& m : g.members) g.hp.push_back(m.max_hp);
        groups.push_back(std::move(g));
    }
    // kAgnosticMode: the map tables apply only on the layouts they were made for.
    if (cfg::kAgnosticMode != 0) cfg::kMapAgnostic = cfg::kAgnosticMode == 1 || !known_layout();
    gfield.resize(groups.size());
    tile_gm.assign(static_cast<std::size_t>(W) * H, -1);
    for (const auto& g : groups)
        for (std::size_t k = 0; k < g.members.size() && k < 16; ++k)
            tile_gm[idx(g.members[k].pos)] = static_cast<std::int16_t>(g.index * 16 + static_cast<int>(k));

    // Static walking distances (camp tiles treated as passable: they only block
    // while their monsters are alive).
    build_field(static_block, altar_adj, altar_f);
    build_field(static_block, my_spawn, home_f);
    for (auto& g : groups)
        for (const auto& m : g.members) {
            const int i = idx(m.pos);
            g.dist_altar = std::min<int>(g.dist_altar, altar_f.at(i));
            g.dist_spawn = std::min<int>(g.dist_spawn, home_f.at(i));
        }
#if FORGE_LOG
    for (const auto& g : groups)
        LOG("GROUP %d c(%d,%d) n%zu type%d gems%d gold%d respawn%d hp%.0f dps%.0f spawn%d altar%d enemy%d\n", g.index, g.center.x, g.center.y,
            g.members.size(), static_cast<int>(g.members.empty() ? -1 : static_cast<int>(g.members[0].type)), g.gems, g.gold, g.respawn,
            static_cast<double>(g.max_hp_total), static_cast<double>(g.dps_total), g.dist_spawn, g.dist_altar, g.cheb_enemy);
#endif
    initialised = true;
}

// Hybrid: layout hash (FNV-1a over size, altars and camp-group tiles, each sorted by (y, x); groups by their first tile):
// the id main-bot's mapcache computes, so per-map rules and our platform tools agree. Not part of init(): on ambush a
// champion's first turn has only ~450 fuel above kFirstTurnMinFuel.
void World::compute_map_id() {
    std::uint32_t h = 2166136261u;
    auto mix = [&](int v) { h = (h ^ static_cast<std::uint32_t>(v & 0xffff)) * 16777619u; };
    auto yx = [](vec2 a, vec2 b) { return a.y != b.y ? a.y < b.y : a.x < b.x; };
    mix(W);
    mix(H);
    std::vector<vec2> al = altars;
    std::sort(al.begin(), al.end(), yx);
    for (auto a : al) { mix(a.x); mix(a.y); }
    std::vector<std::vector<vec2>> gs;
    for (const auto& g : groups) {
        std::vector<vec2> t;
        for (const auto& m : g.members) t.push_back(m.pos);
        std::sort(t.begin(), t.end(), yx);
        gs.push_back(t);
    }
    std::sort(gs.begin(), gs.end(), [&](const auto& a, const auto& b) { return yx(a.front(), b.front()); });
    for (const auto& t : gs) for (auto p : t) { mix(p.x); mix(p.y); }
    map_id = h;
}

const cfg::MapRule* map_rule() {
    if (cfg::kMapAgnostic || world.map_id == 0) return nullptr;  // champions: not hashed before turn 2
    for (const auto& r : cfg::kMapRules)
        if (r.id == world.map_id) return &r;
    return nullptr;
}

// kMapAgnostic: switch values from map features instead of map ids (STRATEGY 8r).
void apply_feature_rules() {
    // Monolith races (gold race, gem camps only at monoliths: contest): squad all game (contest's table entry; the
    // switch acts only on monolith races).
    cfg::kSquadMonoRounds = 2000;
    if (cfg::kAgnCdWindow >= 0) cfg::kDmg5CdWindow = cfg::kAgnCdWindow;
}

// Fog prior (tools/sim_terrain.py FOG_OCC / FOG_RATE): expected enemies within 8 of me that I cannot see, per enemy not
// accounted for, by the share of the walkable tiles within 8 my vision misses.
float fog_rate(float occ) {
    static constexpr float kOcc[5] = { 0.075f, 0.225f, 0.375f, 0.525f, 0.675f };
    static constexpr float kRate[5] = { 0.05f, 0.09f, 0.12f, 0.175f, 0.375f };
    if (occ <= kOcc[0]) return kRate[0] * occ / kOcc[0];
    for (int k = 1; k < 5; ++k)
        if (occ <= kOcc[k]) return kRate[k - 1] + (occ - kOcc[k - 1]) / (kOcc[k] - kOcc[k - 1]) * (kRate[k] - kRate[k - 1]);
    return kRate[4];
}

// Hybrid: per-map switch overrides (tools/port_hybrid.py OVERRIDES), once the map is hashed.
void apply_map_overrides() {
    if (cfg::kMapAgnostic) {
        apply_feature_rules();
        return;
    }
    switch (world.map_id) {
    case 3310487349u:  // contest
        cfg::kSquadMonoRounds = 2000;  // squad all game
        cfg::kDmg5CdWindow = 4;  // enemy spells back within 4 turns count
        break;
    case 1674900157u:  // swirl
        cfg::kDmg5CdWindow = 4;
        break;
    case 1742898123u:  // fragment
        cfg::kDmg5CdWindow = 4;
        break;
    case 465933332u:  // corners
        cfg::kCarryCapture = 2;  // Cassi takes the captures
        break;
    case 3282922483u:  // ambush
        cfg::kGoldWeightEarly = 0.225f;
        cfg::kGoldWeightLate = 0.143f;
        cfg::kGoldWeightSwitchRound = 498;
        cfg::kCampMarginFrac = 0.167f;
        cfg::kHealTripWeight = 0.755f;
        cfg::kRecruitCost = 3.491f;
        cfg::kRecruitCostAlone = 9.602f;
        cfg::kTargetStickiness = 1.429f;
        cfg::kRallyEarlyEta = 8;
        cfg::kRallyMaxWait = 22;
        cfg::kEndgameFlushScore = 726;
        cfg::kTributeAlways = 122;
        cfg::kTributeNearbyDist = 10;
        cfg::kTributeNearbyMin = 21;
        cfg::kRecallHealHp = 0.752f;
        cfg::kRecallHealGain = 1.185f;
        cfg::kCaptureRecallHp = 0.972f;
        cfg::kShopGoldBase = 204;
        cfg::kRecallHpFrac = 0.279f;
        break;
    case 58553523u:  // expanse
        cfg::kGoldWeightEarly = 0.263f;
        cfg::kGoldWeightLate = 0.103f;
        cfg::kGoldWeightSwitchRound = 387;
        cfg::kCampMarginFrac = 0.177f;
        cfg::kHealTripWeight = 0.368f;
        cfg::kRecruitCost = 3.883f;
        cfg::kRecruitCostAlone = 13.261f;
        cfg::kTargetStickiness = 1.22f;
        cfg::kRallyEarlyEta = 8;
        cfg::kRallyMaxWait = 13;
        cfg::kEndgameFlushScore = 862;
        cfg::kTributeAlways = 146;
        cfg::kTributeNearbyMin = 5;
        cfg::kRecallHealHp = 0.664f;
        cfg::kRecallHealGain = 1.46f;
        cfg::kCaptureRecallHp = 0.783f;
        cfg::kShopGoldBase = 113;
        cfg::kRecallHpFrac = 0.26f;
        break;
    case 545614139u:  // interlock
        cfg::kGoldWeightEarly = 0.152f;
        cfg::kGoldWeightLate = 0.133f;
        cfg::kGoldWeightSwitchRound = 190;
        cfg::kCampMarginFrac = 0.0f;
        cfg::kHealTripWeight = 0.027f;
        cfg::kRecruitCost = 0.948f;
        cfg::kRecruitCostAlone = 12.172f;
        cfg::kTargetStickiness = 1.331f;
        cfg::kRallyEarlyEta = 7;
        cfg::kRallyMaxWait = 20;
        cfg::kEndgameFlushScore = 813;
        cfg::kTributeAlways = 67;
        cfg::kTributeNearbyDist = 2;
        cfg::kTributeNearbyMin = 52;
        cfg::kRecallHealHp = 0.927f;
        cfg::kRecallHealGain = 1.243f;
        cfg::kCaptureRecallHp = 0.735f;
        cfg::kShopGoldBase = 80;
        cfg::kFreshBonus = 1.137f;
        cfg::kRecallHpFrac = 0.221f;
        break;
    case 1041958751u:  // rows
        cfg::kGoldWeightEarly = 0.339f;
        cfg::kGoldWeightLate = 0.038f;
        cfg::kGoldWeightSwitchRound = 586;
        cfg::kCampMarginFrac = 0.271f;
        cfg::kHealTripWeight = 0.235f;
        cfg::kRecruitCost = 4.553f;
        cfg::kRecruitCostAlone = 8.711f;
        cfg::kTargetStickiness = 1.392f;
        cfg::kRallyEarlyEta = 7;
        cfg::kRallyMaxWait = 9;
        cfg::kEndgameFlushScore = 787;
        cfg::kTributeAlways = 81;
        cfg::kTributeNearbyDist = 5;
        cfg::kTributeNearbyMin = 40;
        cfg::kRecallHealHp = 0.623f;
        cfg::kRecallHealGain = 1.043f;
        cfg::kCaptureRecallHp = 0.913f;
        cfg::kShopGoldBase = 120;
        cfg::kFreshBonus = 1.186f;
        cfg::kRecallHpFrac = 0.291f;
        break;
    default: break;
    }
}

void World::compute_fields(std::uint64_t reserve) {
    // Nearest groups first.
    for (int pass = 0; pass < 64; ++pass) {
        if (bc::fuel_remaining() < reserve) return;
        int best = -1, bd = 1 << 30;
        for (const auto& g : groups) {
            if (gfield[g.index].ready()) continue;
            const int d = cheb(g.center, me.pos);
            if (d < bd) { bd = d; best = g.index; }
        }
        if (best < 0) return;
        bc::bitboard roots;
        for (const auto& m : groups[best].members) roots.set(m.pos);
        build_field(static_block, roots, gfield[best]);
    }
}

int World::dist_to_group(int gi) const {
    const auto& g = groups[gi];
    if (gfield[gi].ready()) return gfield[gi].at(idx(me.pos));
    int c = 1 << 20;
    for (const auto& m : g.members) c = std::min(c, cheb(m.pos, me.pos));
    return c + c / 3 + 2; // estimate until the field is built
}

bool World::camp_awake(const CampView& c) const {
    const auto& g = groups[static_cast<std::size_t>(c.group)];
    if (cfg::kLiveCampState) {
        std::uint32_t state = 0;
        if (bc::detail::sdk_camp_state(g.handles[static_cast<std::size_t>(c.member)], &state) == 0) return state == 1; // 0 dead, 1 awake, 2 asleep
    }
    return round - g.hit_round <= 2 || g.hp_left() + 1.0f < g.max_hp_total;
}

bool World::group_visible(const Group& g) const {
    for (const auto& m : g.members)
        if (visible(m.pos)) return true;
    return false;
}

void World::observe() {
    const vec2 here = me.pos;
    PROF_BEGIN(5);

    {
        const auto vis = bc::vision::visible_tiles();
        vis.export_linear_buffer(std::span<std::uint8_t>{ visb.data(), visb.size() });
        if (cfg::kFogEngage || cfg::kSimFog) {
            bc::bitboard disk;
            disk.draw_chebyshev(here, 8.0f);
            disk &= ~static_block;
            const auto tot = disk.count();
            disk &= vis;
            occ8 = tot > 0 ? 1.0f - static_cast<float>(disk.count()) / static_cast<float>(tot) : 0.0f;
        }
    }
    enemy_tiles = bc::vision::champion_tiles(bc::team::enemy);
    const bc::bitboard ally_tiles = bc::vision::champion_tiles(bc::team::ally);
    champ_tiles = enemy_tiles | ally_tiles;
    camp_tiles = bc::vision::camp_tiles();
    {
        const bc::bitboard occ = camp_tiles | champ_tiles;
        dyn_block = static_block | occ;
        if (occb.size() != visb.size()) occb.assign(visb.size(), 0);
        occ.export_linear_buffer(std::span<std::uint8_t>{ occb.data(), occb.size() });
    }

    PROF_END(5, "obs_boards");
    PROF_BEGIN(6);
    // ---- Visible camps (camps never move: the tile identifies group and member) -----
    camps.clear();
    for (auto p : camp_tiles.positions()) {
        const int code = tile_gm[idx(p)];
        if (code < 0) continue;
        const int gi = code >> 4, mi = code & 15;
        auto& g = groups[gi];
        bc::detail::camp_state st{};
        if (bc::detail::sdk_camp(g.handles[mi], &st) != 0) continue;
        if (g.alive_round != round) { g.alive_round = round; g.alive_mask = 0; }
        g.alive_mask |= 1u << mi;
        if (st.health < g.hp[mi] - 0.5f) g.hit_round = round;
        g.hp[mi] = st.health;
        g.state = GroupState::alive;
        g.last_seen = round;
        camps.push_back(CampView{ p, st.health, gi, mi });
    }

    // ---- Groups in view: dead members and reward / respawn state --------------------
    for (auto& g : groups) {
        if (cheb(g.center, here) > 9 + g.radius) continue;
        const std::uint32_t alive = g.alive_round == round ? g.alive_mask : 0u;
        bool any_tile_visible = false;
        for (std::size_t k = 0; k < g.members.size(); ++k) {
            if (!visible(g.members[k].pos)) continue;
            any_tile_visible = true;
            if (!((alive >> k) & 1u)) g.hp[k] = 0; // tile visible and empty: this member is dead
        }
        if (!any_tile_visible) continue;
        g.last_seen = round;
        if (alive) { g.state = GroupState::alive; continue; }
        std::uint32_t st = 0;
        if (bc::detail::sdk_camp_group_state(g.handle, &st) != 0) continue;
        if (st == 2) {
            g.state = GroupState::reward;
            for (auto& h : g.hp) h = 0;
        } else if (st == 3) {
            std::int32_t timer = 0;
            bc::detail::sdk_camp_group_cooldown(g.handle, &timer);
            g.state = GroupState::respawning;
            g.respawn_at = round + std::max(0, timer);
            for (auto& h : g.hp) h = 0;
        } else if (st == 1) {
            g.state = GroupState::alive; // living members hidden (bush)
        }
    }

    // ---- Groups out of view: age the memory -----------------------------------------
    for (auto& g : groups) {
        if (g.last_seen == round) continue;
        if (g.state == GroupState::respawning && round >= g.respawn_at) {
            g.state = GroupState::alive;
            for (std::size_t k = 0; k < g.members.size(); ++k) g.hp[k] = g.members[k].max_hp;
        } else if (g.state == GroupState::reward && round - g.last_seen > 12) {
            // Somebody (probably the enemy) took the reward while we looked away.
            g.state = GroupState::respawning;
            g.respawn_at = g.last_seen + g.respawn;
        }
    }

    PROF_END(6, "obs_camps");
    PROF_BEGIN(7);
    // ---- Champions ----------------------------------------------------------------
    enemies.clear();
    const bool ignore_spawned = cfg::kSpawnFightIgnore && (dplan.touching_spawns || cfg::kSpawnFightIgnoreAll);
    for (auto p : enemy_tiles.positions()) {
        if (ignore_spawned && enemy_spawn().is_set(p)) continue; // healing on their own spawn: not worth a fight
        std::uint32_t h = 0;
        if (bc::detail::sdk_champion_at(p.x, p.y, &h) != 0) continue;
        Seen s;
        if (!read_champion(h, s)) continue;
        std::uint32_t gems = 0;
        if (bc::detail::sdk_champion_gems(h, &gems) == 0) s.gems = gems;
        s.seen = round;
        enemies.push_back(s);
        for (auto& g : groups)
            if (cheb(g.center, s.pos) <= 5 + g.radius && !(cfg::kWardNoContest && cheb(s.pos, here) > 8)) g.enemy_seen = round;
    }
    // Remember recently seen enemies (bushes and vision edges hide them briefly).
    {
        std::vector<Seen> keep;
        for (const auto& gh : ghosts) {
            if (round - gh.seen > cfg::kGhostRounds) continue;
            bool visible_now = false;
            for (const auto& e : enemies)
                if (e.handle == gh.handle) { visible_now = true; break; }
            // a ghost whose tile is in plain view and empty has moved on or died
            if (!visible_now && !visible(gh.pos)) keep.push_back(gh);
        }
        for (const auto& e : enemies) keep.push_back(e);
        ghosts.swap(keep);
    }
    if (cfg::kUnseenEngageWeight > 0.0f || cfg::kFogEngage || cfg::kSimFog) {
        if (n_enemy < 0) {
            n_enemy = 0;
            try {
                for (const auto& c : bc::champions(bc::team::enemy)) {
                    if (n_enemy >= 8) break;
                    enemy_handle[static_cast<std::size_t>(n_enemy)] = static_cast<std::uint32_t>(static_cast<bc::handle_champion_t>(c));
                    enemy_seen_at[static_cast<std::size_t>(n_enemy)] = -1000;
                    ++n_enemy;
                }
            } catch (const std::exception&) {
            }
        }
        for (const auto& e : enemies)
            for (int i = 0; i < n_enemy; ++i)
                if (enemy_handle[static_cast<std::size_t>(i)] == e.handle) {
                    enemy_seen_at[static_cast<std::size_t>(i)] = round;
                    enemy_last[static_cast<std::size_t>(i)] = e;
                    break;
                }
    }
    // A separate, longer memory used only to decide whether a recall is safe: a recall is a
    // five-turn channel that a stun breaks, and enemies stepping into a bush or out of sight
    // must not make it look safe.
    if (cfg::kRecallMemoryRounds > 0 || cfg::kEngageMemoryRounds > 0) {
        std::vector<Seen> keep;
        for (const auto& gh : recent) {
            if (round - gh.seen > std::max(cfg::kRecallMemoryRounds, cfg::kEngageMemoryRounds)) continue;
            bool visible_now = false;
            for (const auto& e : enemies)
                if (e.handle == gh.handle) { visible_now = true; break; }
            if (!visible_now) keep.push_back(gh);
        }
        for (const auto& e : enemies) keep.push_back(e);
        recent.swap(keep);
    }
    ally_pos.clear();
    allies.clear();
    const bool want_ally_detail = !enemies.empty() || me.find(bc::ability_kind::heal) != nullptr || (cfg::kDistress && team.distressed_ally() >= 0);
    for (auto p : ally_tiles.positions()) {
        if (p == here) continue;
        ally_pos.push_back(p);
        if (!want_ally_detail) continue;
        std::uint32_t h = 0;
        if (bc::detail::sdk_champion_at(p.x, p.y, &h) != 0) continue;
        Seen s;
        if (read_champion(h, s)) allies.push_back(s);
    }

    PROF_END(7, "obs_champs");
}

// Walking distance from our spawn to the tiles next to the enemy spawn (squad mode's map test).
int World::spawn_walk_now() {
    if (spawn_walk != -2) return spawn_walk;
    int best = 1 << 20;
    for (auto p : bc::map::spawn_region(bc::team::enemy).positions())
        for (int dx = -1; dx <= 1; ++dx)
            for (int dy = -1; dy <= 1; ++dy) {
                const vec2 q{ p.x + dx, p.y + dy };
                if (q.x < 0 || q.y < 0 || q.x >= W || q.y >= H || static_block.is_set(q)) continue;
                best = std::min<int>(best, home_f.at(idx(q)));
            }
    spawn_walk = best >= kFar ? -1 : best;
    return spawn_walk;
}
