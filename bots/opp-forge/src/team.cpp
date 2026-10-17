// Team: the 8 shared bytes. Each body owns one byte holding the camp group it is
// working on, so bodies spread out instead of chasing the same camp. Two bytes
// carry the latest enemy sighting.
#include "forge.h"

#include <span>

Team team;

void Team::init() {
    // Every ally sees the same handle order, so the index doubles as a byte slot.
    const auto allies = bc::champions(bc::team::ally);
    bodies = static_cast<int>(allies.size());
    slot = 0;
    for (std::size_t i = 0; i < allies.size(); ++i)
        if (allies[i] == bc::self()) { slot = static_cast<int>(i); break; }
    if (slot >= cfg::kMaxBodies) slot = cfg::kMaxBodies - 1;
    bodies = std::min(bodies, cfg::kMaxBodies);
    claim(-1);
}

void Team::read() {
    std::array<std::byte, 8> raw{};
    bc::shared_memory.read(0, std::span<std::byte>{ raw.data(), raw.size() });
    for (int i = 0; i < 8; ++i) mem[i] = std::to_integer<std::uint8_t>(raw[i]);
}

void Team::claim(int group) {
    const std::uint8_t v = group < 0 ? 0 : static_cast<std::uint8_t>(group + 1);
    my_claim = group;
    if (slot < 0 || mem[slot] == v) return;
    mem[slot] = v;
    bc::shared_memory[static_cast<std::size_t>(slot)] = v;
}

int Team::claims_on(int group) const {
    int n = 0;
    for (int i = 0; i < bodies && i < cfg::kMaxBodies; ++i)
        if (i != slot && mem[i] == group + 1) ++n;
    return n;
}

void Team::report_enemy(vec2 p) {
    const auto r = static_cast<std::uint8_t>(world.round & 0xFF);
    const auto zone = static_cast<std::uint8_t>(1 + std::min(12, p.x / 8) + 13 * std::min(12, p.y / 8)); // 0 = none
    bc::shared_memory[cfg::kSightRoundByte] = r;
    bc::shared_memory[cfg::kSightZoneByte] = zone;
    mem[cfg::kSightRoundByte] = r;
    mem[cfg::kSightZoneByte] = zone;
}

bool Team::recent_enemy_near(vec2 p, int radius) const {
    const int age = (world.round - mem[cfg::kSightRoundByte]) & 0xFF;
    if (mem[cfg::kSightZoneByte] == 0 || age > cfg::kEnemyMemoryRounds) return false;
    const int zone = mem[cfg::kSightZoneByte] - 1;
    const vec2 c{ (zone % 13) * 8 + 4, (zone / 13) * 8 + 4 };
    return cheb(c, p) <= radius;
}
