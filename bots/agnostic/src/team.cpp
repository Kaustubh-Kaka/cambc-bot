// Team: the 8 shared bytes. Each body owns one byte holding the camp group it is
// working on (low 7 bits, group + 1), so bodies spread out instead of chasing the
// same camp; bit 7 is the body's distress flag (losing a fight: allies nearby come
// to help). Two bytes carry the latest enemy sighting.
#include "forge.h"

#include <algorithm>
#include <span>

Team team;

void Team::init() {
    // Every ally sees the same handle order, so the index doubles as a byte slot.
    const auto allies = bc::champions(bc::team::ally);
    bodies = static_cast<int>(allies.size());
    slot = 0;
    for (std::size_t i = 0; i < allies.size(); ++i) {
        if (allies[i] == bc::self()) slot = static_cast<int>(i);
        if (i < handles.size()) handles[i] = static_cast<std::uint32_t>(static_cast<bc::handle_champion_t>(allies[i]));
    }
    if (slot >= cfg::kMaxBodies) slot = cfg::kMaxBodies - 1;
    bodies = std::min(bodies, cfg::kMaxBodies);
    claim(-1);
}

// Cassi <-> Issac: find the linked partner's byte (needs me.type, so called after
// the first refresh).
void Team::find_partner() {
    partner_slot = -1;
    if (!me.role.linked) return;
    const auto want = me.type == bc::champion_type::cassi ? bc::champion_type::issac : bc::champion_type::cassi;
    const auto allies = bc::champions(bc::team::ally);
    for (std::size_t i = 0; i < allies.size() && i < static_cast<std::size_t>(cfg::kMaxBodies); ++i) {
        bc::detail::champion_info ci{};
        if (bc::detail::sdk_champion(static_cast<std::uint32_t>(static_cast<bc::handle_champion_t>(allies[i])), &ci) == 0 &&
            static_cast<bc::champion_type>(ci.type) == want) { partner_slot = static_cast<int>(i); break; }
    }
}

void Team::read() {
    std::array<std::byte, 8> raw{};
    bc::shared_memory.read(0, std::span<std::byte>{ raw.data(), raw.size() });
    for (int i = 0; i < 8; ++i) mem[i] = std::to_integer<std::uint8_t>(raw[i]);
    // An unchanged 8-bit timestamp must not look fresh again 256 rounds later.
    const unsigned event = mem[cfg::kSightRoundByte] | (static_cast<unsigned>(mem[cfg::kSightZoneByte]) << 8);
    if (event != last_sighting) {
        last_sighting = event;
        sighting_round = world.round - ((world.round - mem[cfg::kSightRoundByte]) & 0xFF);
    }
    if (team_share_on() && event != last_fight) {
        // a new fight record: its age from the 4-bit stamp (records never repeat within 16 rounds unnoticed)
        last_fight = event;
        fight_round = mem[cfg::kSightZoneByte] == 0 ? -1000 : world.round - ((world.round - (mem[cfg::kSightRoundByte] >> 4)) & 0xF);
    }
}

void Team::post_fight(int focus_type, vec2 at) {
    const auto b6 = static_cast<std::uint8_t>(((world.round & 0xF) << 4) | (focus_type >= 0 && focus_type < 15 ? focus_type + 1 : 0));
    const auto b7 = static_cast<std::uint8_t>(1 + std::min(14, std::max(0, at.x) / 7) + 15 * std::min(14, std::max(0, at.y) / 7));
    if (mem[cfg::kSightRoundByte] == b6 && mem[cfg::kSightZoneByte] == b7) return;
    bc::shared_memory[cfg::kSightRoundByte] = b6;
    bc::shared_memory[cfg::kSightZoneByte] = b7;
    mem[cfg::kSightRoundByte] = b6;
    mem[cfg::kSightZoneByte] = b7;
    last_fight = b6 | (static_cast<unsigned>(b7) << 8);
    fight_round = world.round;
}

bool Team::fight_live() const { return mem[cfg::kSightZoneByte] != 0 && world.round - fight_round <= cfg::kTeamFightAge; }

vec2 Team::fight_at() const {
    const int z = mem[cfg::kSightZoneByte] - 1;
    return { std::min(world.W - 1, (z % 15) * 7 + 3), std::min(world.H - 1, (z / 15) * 7 + 3) };
}

int Team::fight_focus() const { return static_cast<int>(mem[cfg::kSightRoundByte] & 0xF) - 1; }

int team_carried() {
    int total = static_cast<int>(me.gems);
    for (int i = 0; i < team.bodies && i < cfg::kMaxBodies; ++i) {
        if (i == team.slot) continue;
        std::uint32_t g = 0;
        if (bc::detail::sdk_champion_gems(team.handles[static_cast<std::size_t>(i)], &g) == 0) total += static_cast<int>(g);
    }
    return total;
}

void Team::claim(int group) {
    const std::uint8_t v = static_cast<std::uint8_t>((group < 0 ? 0 : (group + 1) & 0x7F) | (distress ? 0x80 : 0));
    my_claim = group;
    if (slot < 0 || mem[slot] == v) return;
    mem[slot] = v;
    bc::shared_memory[static_cast<std::size_t>(slot)] = v;
}

int Team::claims_on(int group) const {
    int n = 0;
    for (int i = 0; i < bodies && i < cfg::kMaxBodies; ++i)
        if (i != slot && (mem[i] & 0x7F) == group + 1) ++n;
    return n;
}

void Team::set_distress(bool on) {
    distress = on;
    claim(my_claim);
}

int Team::distressed_ally() const {
    for (int i = 0; i < bodies && i < cfg::kMaxBodies; ++i)
        if (i != slot && (mem[i] & 0x80)) return i;
    return -1;
}

void Team::report_enemy(vec2 p) {
    const auto r = static_cast<std::uint8_t>(world.round & 0xFF);
    const auto zone = static_cast<std::uint8_t>(1 + std::min(12, p.x / 8) + 13 * std::min(12, p.y / 8)); // 0 = none
    bc::shared_memory[cfg::kSightRoundByte] = r;
    bc::shared_memory[cfg::kSightZoneByte] = zone;
    mem[cfg::kSightRoundByte] = r;
    mem[cfg::kSightZoneByte] = zone;
    last_sighting = r | (static_cast<unsigned>(zone) << 8);
    sighting_round = world.round;
}

bool Team::recent_enemy_near(vec2 p, int radius) const {
    const int age = world.round - sighting_round;
    if (mem[cfg::kSightZoneByte] == 0 || age > cfg::kEnemyMemoryRounds) return false;
    const int zone = mem[cfg::kSightZoneByte] - 1;
    const vec2 c{ (zone % 13) * 8 + 4, (zone / 13) * 8 + 4 };
    return cheb(c, p) <= radius;
}

// Squad mode: every ally's champion type, read once.
void Team::read_types() {
    const auto allies = bc::champions(bc::team::ally);
    for (std::size_t i = 0; i < allies.size() && i < slot_type.size(); ++i) {
        bc::detail::champion_info ci{};
        if (bc::detail::sdk_champion(static_cast<std::uint32_t>(static_cast<bc::handle_champion_t>(allies[i])), &ci) == 0)
            slot_type[i] = static_cast<int>(ci.type);
    }
}

// The squad follows the first durable melee body (Ren, Varg, Ryth) that holds a camp claim;
// failing that, the first body with a claim.
int Team::squad_leader() const {
    int any = -1;
    for (int i = 0; i < bodies && i < cfg::kMaxBodies; ++i) {
        if (claim_of(i) < 0) continue;
        const auto ty = static_cast<bc::champion_type>(slot_type[static_cast<std::size_t>(i)]);
        const bool tank = ty == bc::champion_type::ren || ty == bc::champion_type::varg || ty == bc::champion_type::ryth;
        if (tank || !cfg::kSquadNoLinked) return i;
        if (any < 0) any = i;
    }
    return any;
}

void Team::report_gems(int gems) {
    if (gems == reported_gems) return;
    int total = team_gems() + gems - reported_gems;
    if (total < 0) total = 0;
    if (total > 0xFFFF) total = 0xFFFF;
    reported_gems = gems;
    const auto lo = static_cast<std::uint8_t>(total & 0xFF), hi = static_cast<std::uint8_t>(total >> 8);
    bc::shared_memory[cfg::kSightRoundByte] = lo;
    bc::shared_memory[cfg::kSightZoneByte] = hi;
    mem[cfg::kSightRoundByte] = lo;
    mem[cfg::kSightZoneByte] = hi;
}
