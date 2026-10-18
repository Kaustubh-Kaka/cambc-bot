// Entry point: dispatch draft and gameplay turns. A failed turn is swallowed so the
// bot always yields and keeps playing next round.
#include "forge.h"

#include <cstdio>

ProfSlot g_prof[8];

int main() {
#if FORGE_PROF
    std::uint64_t peak = 0, total = 0, turns = 0, over = 0;
#endif
    while (true) {
#if FORGE_PROF
        const std::uint64_t start = bc::fuel_remaining();
#endif
        try {
            if (bc::is_draft()) play_draft();
            else play_turn();
        } catch (const std::exception& e) {
            std::printf("turn error: %s\n", e.what()); // rare: worth the fuel to see it in logs
        } catch (...) {
        }
#if FORGE_PROF
        const std::uint64_t left = bc::fuel_remaining();
        if (!bc::is_draft() && start > left) {
            const std::uint64_t used = start - left;
            const unsigned r = bc::round_number();
            if (r > 1) { peak = used > peak ? used : peak; total += used; ++turns; if (used > 85000) { ++over; std::printf("HEAVY r%u used %llu start %llu\n", r, (unsigned long long)used, (unsigned long long)start); } }
            if (r % 200 == 0 && turns) {
                std::printf("PROF r%u turns %llu avg %llu peak %llu over85k %llu\n", r, (unsigned long long)turns,
                            (unsigned long long)(total / turns), (unsigned long long)peak, (unsigned long long)over);
                for (const auto& p : g_prof)
                    if (p.name && p.calls)
                        std::printf("PROF   %-12s calls %u avg %llu\n", p.name, p.calls, (unsigned long long)(p.total / p.calls));
                activity_report();
            }
        }
#endif
        bc::end_turn();
    }
}
