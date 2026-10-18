// Draft plan (Forge 4.2). The draft bot sees the whole map and its first turn has 10x fuel;
// it classifies the map, adapts the picks and writes the plan into the 1,024-byte draft
// memory, which every champion reads at startup. The engine accepts that write only before
// the pick in a draft turn. A champion that finds no valid plan classifies the map itself,
// so play never depends on the memory.
//
// Layout, version 2: 0 'F'  1 '4'  2 version  3 flags (1 gold race, 2 touching spawns,
// 4 monolith race)  4 team size  5..9 planned picks (champion_draft ids, 255 = none)
// 10 camp group count  11 layout hash.
#include "forge.h"

#include <algorithm>
#include <array>
#include <span>

DraftPlan dplan;

namespace {

constexpr std::uint8_t kVersion = 2;
constexpr std::size_t kSize = 12;
enum : std::uint8_t { kFlagGoldRace = 1, kFlagTouching = 2, kFlagMonolithRace = 4 };

// Guards against a champion reading a plan made for a different camp group order.
std::uint8_t layout_hash() {
    std::uint32_t h = 2166136261u;
    for (const auto& g : world.groups) {
        h = (h ^ static_cast<std::uint32_t>(g.center.x)) * 16777619u;
        h = (h ^ static_cast<std::uint32_t>(g.center.y)) * 16777619u;
        h = (h ^ static_cast<std::uint32_t>(g.members.size())) * 16777619u;
    }
    return static_cast<std::uint8_t>(h ^ (h >> 8) ^ (h >> 16) ^ (h >> 24));
}

} // namespace

DraftPlan classify_map() {
    DraftPlan p;
    // Gold race: no reachable gem camp group that a small squad can take (stampede: one
    // 12-camp group dealing 360 a round; contest: two monoliths). Such games end 0-0 at
    // round 2,000 and are decided on gold earned.
    bool easy = false, monolith = false;
    for (const auto& g : world.groups) {
        if (g.gems <= 0 || g.dist_spawn >= kFar) continue;
        if (g.has_monolith) monolith = true;
        else if (g.dps_total < cfg::kEasyGemDps) easy = true;
    }
    p.gold_race = !easy;
    p.monolith_race = p.gold_race && monolith;
    int dmin = 1 << 20;
    const auto enemy = World::enemy_spawn().positions();
    for (auto a : world.my_spawn_tiles)
        for (auto b : enemy) dmin = std::min(dmin, cheb(a, b));
    p.touching_spawns = dmin <= 2;
    // Walking distance between the spawns, from the home field World::init built.
    if (world.home_f.ready()) {
        int w = 1 << 20;
        for (auto b : enemy)
            for (int dx = -1; dx <= 1; ++dx)
                for (int dy = -1; dy <= 1; ++dy) {
                    const vec2 q{ b.x + dx, b.y + dy };
                    if (!world.in_bounds(q)) continue;
                    w = std::min<int>(w, world.home_f.at(world.idx(q)));
                }
        p.spawn_walk = w >= 0xFFFF ? -1 : w;
    }
    return p;
}

void write_draft_plan(const DraftPlan& p) {
    std::array<std::uint8_t, kSize> buf{};
    buf[0] = 'F';
    buf[1] = '4';
    buf[2] = kVersion;
    buf[3] = static_cast<std::uint8_t>((p.gold_race ? kFlagGoldRace : 0) | (p.touching_spawns ? kFlagTouching : 0) |
                                       (p.monolith_race ? kFlagMonolithRace : 0));
    buf[4] = p.team_size;
    for (int i = 0; i < 5; ++i) buf[5 + static_cast<std::size_t>(i)] = p.picks[i];
    buf[10] = static_cast<std::uint8_t>(std::min<std::size_t>(world.groups.size(), 255));
    buf[11] = layout_hash();
    bc::draft_memory = std::span<const std::byte>{ reinterpret_cast<const std::byte*>(buf.data()), buf.size() };
}

void read_draft_plan() {
    const auto& m = bc::draft_memory;
    auto at = [&](std::size_t i) { return static_cast<std::uint8_t>(m[i]); };
    const bool ok = m.size() >= kSize && at(0) == 'F' && at(1) == '4' && at(2) == kVersion &&
                    at(10) == std::min<std::size_t>(world.groups.size(), 255) && at(11) == layout_hash();
    if (!ok) {
        dplan = classify_map();
        return;
    }
    dplan.from_draft = true;
    dplan.gold_race = (at(3) & kFlagGoldRace) != 0;
    dplan.touching_spawns = (at(3) & kFlagTouching) != 0;
    dplan.monolith_race = (at(3) & kFlagMonolithRace) != 0;
    dplan.team_size = at(4);
    for (int i = 0; i < 5; ++i) dplan.picks[i] = at(5 + static_cast<std::size_t>(i));
}
