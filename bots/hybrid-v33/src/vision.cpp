// Wards. Idea from cambc-bot (Kaustubh-Kaka); our own implementation. Each champion's ward
// adds vision for that champion only; Forge never used it. Every kWardEvery rounds a body
// moves its ward to the legal placement tile, among the farthest one in each of the 8
// directions, that reveals the most tiles it cannot see now: bush tiles count extra
// (ambushers hide in bushes, and bushes block sight from outside) and tiles on the side
// towards the enemy spawn count 1.5x.
#include "forge.h"

void place_ward() {
    if (!cfg::kWards || !me.alive) return;
    if ((world.round + team.slot) % cfg::kWardEvery != 0) return;
    if (bc::fuel_remaining() < cfg::kWardMinFuel) return;
    try {
        const auto& s = bc::self();
        if (s.ward_cooldown() > 0) return;
        const bc::bitboard legal = s.ward_placement_tiles();
        const bc::bitboard cur = bc::vision::visible_tiles();
        const bc::bitboard& bushes = bc::map::bushes();
        const vec2 to_enemy{ world.enemy_spawn_c.x - me.pos.x, world.enemy_spawn_c.y - me.pos.y };
        static const vec2 kDirs[8] = { { 0, -1 }, { 1, -1 }, { 1, 0 }, { 1, 1 }, { 0, 1 }, { -1, 1 }, { -1, 0 }, { -1, -1 } };
        bc::bitboard gain;
        float best = cfg::kWardMinGain;
        vec2 best_t{ -1, -1 };
        for (const auto dir : kDirs) {
            vec2 t{ -1, -1 };
            for (int k = 2; k >= 1; --k) {
                const vec2 q{ me.pos.x + dir.x * k, me.pos.y + dir.y * k };
                if (world.in_bounds(q) && legal.is_set(q)) { t = q; break; }
            }
            if (t.x < 0) continue;
            bc::ward::visible_tiles_from_into(t, gain);
            gain &= ~cur;
            float score = cfg::kWardBushOnly ? 0.0f : static_cast<float>(gain.count());
            if (cfg::kWardBushOnly || cfg::kWardBushWeight > 0.0f) {
                gain &= bushes;
                score += (cfg::kWardBushOnly ? 1.0f : cfg::kWardBushWeight) * static_cast<float>(gain.count());
            }
            if (dir.x * to_enemy.x + dir.y * to_enemy.y > 0) score *= cfg::kWardEnemyBias;
            if (score > best) { best = score; best_t = t; }
        }
        if (best_t.x < 0) return;
        const auto wards = s.ward_positions();
        if (!wards.empty() && cheb(wards.front(), best_t) <= 1) return;
        s.place_ward(best_t);
    } catch (const std::exception&) {
    }
}
