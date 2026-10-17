// Draft: fixed compositions by team size, modelled on the top of the ladder.
// Picks are not exclusive between teams, so there is nothing to counter-pick;
// what matters is bodies that can farm alone. Cassi & Issac give two bodies for
// one pick, Ren and Varg are durable solo farmers, Ryth tanks and stuns, and
// Stellar adds burst and area damage.
#include "forge.h"

#include <algorithm>

void play_draft() {
    using D = bc::champion_draft;
    const std::uint32_t n = bc::draft::team_size();
    std::vector<D> plan;
    const D flex = cfg::kDraftTavi ? D::tavi : D::stellar;
    const D third = cfg::kDraftThree >= 0 ? static_cast<D>(cfg::kDraftThree) : flex;
    const D fifth = cfg::kDraftFifth >= 0 ? static_cast<D>(cfg::kDraftFifth) : flex;
    if (n <= 3) plan = { D::cassi_and_issac, D::ren, third };
    else if (n == 4) plan = { D::cassi_and_issac, D::ren, D::varg, D::ryth };
    else plan = { D::cassi_and_issac, D::ren, D::varg, D::ryth, fifth };
    // Fallbacks in case the roster or size is unusual.
    for (D extra : { D::vendetta, D::tavi, D::marcella, D::prism, D::willow, D::vesper_vale, D::stellar, D::varg, D::ryth })
        if (std::find(plan.begin(), plan.end(), extra) == plan.end()) plan.push_back(extra);

    const auto mine = bc::draft::current_draft(bc::team::ally);
    for (D p : plan) {
        if (std::find(mine.begin(), mine.end(), p) != mine.end()) continue;
        bc::draft::pick(p);
        break;
    }

    // Record the plan for the champions (read-only after the draft).
    if (mine.empty()) {
        std::array<std::uint8_t, 8> mem{ 'F', 'G', 1, static_cast<std::uint8_t>(n), 0, 0, 0, 0 };
        try {
            bc::draft_memory = std::span<const std::byte>{ reinterpret_cast<const std::byte*>(mem.data()), mem.size() };
        } catch (const std::exception&) {
        }
    }
}
