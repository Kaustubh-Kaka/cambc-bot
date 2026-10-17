// Shopping: buy shards family by family so each emblem passive arrives as early as
// possible. Every shard adds its stat immediately; the fifth combines into the
// emblem, which adds the passive.
//
// The order comes from config.h (kMeleePlan / kCasterPlan, then a repeatable emblem).
// Family passives: Monster +10% damage to camps, Jungle -30% damage from camps,
// Treasure +20% gold, Durability -10% damage taken, Power = six shards' worth.
#include "forge.h"

#include <algorithm>
#include <array>
#include <span>

namespace {

enum Family : int { monster = 0, power = 1, durability = 2, treasure = 3, jungle = 4, home = 5, bruiser = 6 };
enum StatIx : int { s_strength = 0, s_focus = 1, s_health = 2 };

bc::item_type shard(Family f, StatIx s) { return bc::item_type{ static_cast<std::uint32_t>(f * 6 + s * 2) }; }
bc::item_type emblem(Family f, StatIx s) { return bc::item_type{ static_cast<std::uint32_t>(f * 6 + s * 2 + 1) }; }

[[maybe_unused]] int emblems_of(const bc::enum_map<bc::item_type>& items, Family f) {
    return static_cast<int>(items[emblem(f, s_strength)] + items[emblem(f, s_focus)] + items[emblem(f, s_health)]);
}

bool buy_shards(bc::item_type it, int count, std::uint32_t& gold) {
    const int afford = static_cast<int>(gold / 30);
    const int n = std::min(count, afford);
    if (n <= 0) return false;
    try {
        if (!bc::self().can_buy(it, static_cast<std::uint32_t>(n))) return false;
        bc::self().buy(it, static_cast<std::uint32_t>(n));
        gold -= static_cast<std::uint32_t>(n) * 30;
        return true;
    } catch (const std::exception&) {
    }
    return false;
}

} // namespace

void shop() {
    auto& s = bc::self();
    std::uint32_t gold = 0;
    try { gold = s.gold_count(); } catch (const std::exception&) { return; }
    if (gold < 10) return;

    const StatIx M = me.role.stat == MainStat::focus ? s_focus : s_strength;
    // Build plans from config: entries are family * 10 + stat (0 = main stat, 2 = health).
    bool no_elk = false;
    if constexpr (cfg::kPowerFirstNoElk) {
        no_elk = true;
        for (const auto& g : world.groups)
            if (g.has_elk) { no_elk = false; break; }
    }
    const cfg::MapRule* rule = map_rule();
    const std::span<const int, 6> plan = no_elk ? cfg::kNoElkPlan
                     : rule && rule->plan[0] != cfg::kKeepPlan ? rule->plan
                     : (me.role.melee ? cfg::kMeleePlan : cfg::kCasterPlan);
    auto decode = [&](int code, Family& f, StatIx& st) {
        f = static_cast<Family>(code / 10);
        st = (code % 10) == 2 ? s_health : M;
    };

    if constexpr (cfg::kShopPlanGF) {
        // Gemforge order: steps may repeat a family (Power twice); count emblems used up
        // by earlier identical steps.
        static constexpr int kGFCaster[9] = { 40, 10, 20, 10, 62, 10, 0, 10, 10 };
        static constexpr int kGFFighter[9] = { 10, 40, 10, 20, 62, 10, 0, 10, 10 };
        const int* steps = me.role.stat == MainStat::focus ? kGFCaster : kGFFighter;
        for (int guard = 0; guard < 12 && gold >= 30; ++guard) {
            const auto items = s.item_count();
            std::array<std::uint32_t, 64> used{};
            Family f = power;
            StatIx st = M;
            for (int k = 0; k < 9; ++k) {
                Family sf;
                StatIx ss;
                decode(steps[k], sf, ss);
                const auto e = static_cast<std::size_t>(static_cast<std::uint32_t>(emblem(sf, ss)));
                if (e < used.size() && items[emblem(sf, ss)] > used[e]) { ++used[e]; continue; }
                f = sf;
                st = ss;
                break;
            }
            const int have = static_cast<int>(items[shard(f, st)]);
            if (!buy_shards(shard(f, st), have >= 5 ? 1 : 5 - have, gold)) break;
        }
        gold = 0; // fall through to the lock purchase below with the real balance
        try { gold = s.gold_count(); } catch (const std::exception&) { return; }
    }
    for (int guard = 0; guard < 12 && gold >= 30 && !cfg::kShopPlanGF; ++guard) {
        const auto items = s.item_count();
        bool bought = false, handled = false;
        for (int code : plan) {
            if (code < 0) break;
            Family f;
            StatIx st;
            decode(code, f, st);
            if (items[emblem(f, st)] > 0) continue;
            const int have = static_cast<int>(items[shard(f, st)]);
            bought = buy_shards(shard(f, st), 5 - have, gold);
            handled = true;
            break; // only work on the first unfinished emblem
        }
        if (!handled) {
            // Repeatable emblem once the plan is complete.
            Family f;
            StatIx st;
            decode(me.role.melee ? cfg::kMeleeRepeat : cfg::kCasterRepeat, f, st);
            const int have = static_cast<int>(items[shard(f, st)]);
            bought = buy_shards(shard(f, st), 5 - have, gold);
        }
        if (!bought) break;
    }

    // Carry one altar lock for denying enemy tributes.
    if (world.round >= cfg::kAltarLockMinRound && gold >= 10 && !me.has_lock) {
        try {
            if (s.can_buy(bc::consumable_type::altar_lock)) {
                s.buy(bc::consumable_type::altar_lock);
                me.has_lock = true;
            }
        } catch (const std::exception&) {
        }
    }
}
