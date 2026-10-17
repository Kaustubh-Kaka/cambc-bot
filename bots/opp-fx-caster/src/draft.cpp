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
    // First draft turn (10x fuel): read the whole map once; the draft bot instance lives on
    // through the later picks.
    static bool planned = false;
    static DraftPlan dp;
    if (!planned) {
        planned = true;
        try {
            world.init();
            world.compute_map_id();
            dp = classify_map();
        } catch (const std::exception&) {
        }
    }
    std::vector<D> plan;
    const D flex = cfg::kDraftTavi ? D::tavi : D::stellar;
    const D third = cfg::kDraftThree >= 0 ? static_cast<D>(cfg::kDraftThree) : flex;
    D fifth = cfg::kDraftFifth >= 0 ? static_cast<D>(cfg::kDraftFifth) : flex;
    if (cfg::kFifthStellarMaxWalk > 0 && dp.spawn_walk >= 0 && dp.spawn_walk <= cfg::kFifthStellarMaxWalk) fifth = D::stellar;
    if (n <= 3) plan = { D::cassi_and_issac, D::ren, third };
    else if (n == 4) plan = { D::cassi_and_issac, D::ren, D::varg, D::ryth };
    else plan = { D::cassi_and_issac, D::ren, D::varg, D::ryth, fifth };
    // A pure gold race (no takeable gem camp and no monolith to fight over): Vesper Vale
    // earns 20% more gold. Where the gems are monoliths (contest) the fights decide, and
    // Vesper lost there (19 of 48 against 26 on tuning seeds), so the lineup stays.
    if (dp.gold_race && !dp.monolith_race && cfg::kGoldRaceVesper >= 0 &&
        static_cast<std::size_t>(cfg::kGoldRaceVesper) < plan.size() &&
        std::find(plan.begin(), plan.end(), D::vesper_vale) == plan.end())
        plan[static_cast<std::size_t>(cfg::kGoldRaceVesper)] = D::vesper_vale;
    // Hybrid: a gold race without monoliths (stampede) has one big block the casters can kite from spell range.
    if (kite_on() && cfg::kKiteDraft && dp.gold_race && !dp.monolith_race)
        plan = { D::stellar, D::prism, D::cassi_and_issac, D::tavi, D::ryth };
    plan = { D::stellar, D::prism, D::cassi_and_issac, D::tavi, D::ryth };  // replica lineup (tools/make_pool.py)
    plan.resize(std::min<std::size_t>(plan.size(), std::max<std::uint32_t>(n, 1)));
    // Fallbacks in case the roster or size is unusual.
    for (D extra : { D::vendetta, D::tavi, D::marcella, D::prism, D::willow, D::vesper_vale, D::stellar, D::varg, D::ryth })
        if (std::find(plan.begin(), plan.end(), extra) == plan.end()) plan.push_back(extra);

    // The plan for the champions goes into draft memory before the pick: the engine
    // refuses the write once this turn's pick is made. The last write wins.
    dp.team_size = static_cast<std::uint8_t>(n);
    for (std::size_t i = 0; i < 5; ++i) dp.picks[i] = i < n && i < plan.size() ? static_cast<std::uint8_t>(plan[i]) : 255;
    try {
        write_draft_plan(dp);
    } catch (const std::exception&) {
    }

    const auto mine = bc::draft::current_draft(bc::team::ally);
    for (D p : plan) {
        if (std::find(mine.begin(), mine.end(), p) != mine.end()) continue;
        bc::draft::pick(p);
        break;
    }
}
