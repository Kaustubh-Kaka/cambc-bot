// Draft: fixed compositions by team size, modelled on the top of the ladder.
// Picks are not exclusive between teams, so there is nothing to counter-pick;
// what matters is bodies that can farm alone. Cassi & Issac give two bodies for
// one pick, Ren and Varg are durable solo farmers, Ryth tanks and stuns, and
// Stellar adds burst and area damage.
#include "forge.h"

#include <algorithm>
#include <utility>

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
            apply_map_overrides();
            dp = classify_map();
        } catch (const std::exception&) {
        }
    }
    std::vector<D> plan;
    const D flex = cfg::kDraftTavi ? D::tavi : D::stellar;
    const D third = cfg::kDraftThree >= 0 ? static_cast<D>(cfg::kDraftThree) : flex;
    D fifth = cfg::kDraftFifth >= 0 ? static_cast<D>(cfg::kDraftFifth) : flex;
    const int fifth_walk = cfg::kMapAgnostic ? cfg::kAgnFifthStellarWalk : cfg::kFifthStellarMaxWalk;
    if (fifth_walk > 0 && dp.spawn_walk >= 0 && dp.spawn_walk <= fifth_walk) fifth = D::stellar;
    // kStellarFifthMapTable: Stellar fifth on the listed maps too (pilgrimage: every one of nine top
    // teams plays Stellar there; we played Marcella and lost 9 of 10 brawls in the middle).
    if (cfg::kStellarFifthMapTable && !cfg::kMapAgnostic && !world.groups.empty()) {
        const std::uint32_t key = layout_key();
        for (const auto k : cfg::kStellarFifthMaps)
            if (k == key) fifth = D::stellar;
    }
    if (n <= 3) plan = { D::cassi_and_issac, D::ren, third };
    else if (n == 4) {
        plan = { D::cassi_and_issac, D::ren, D::varg, D::ryth };
        // Every top-six ladder team has Stellar in its four (17 Oct): 1 for Ryth, 2 for Varg, 3 for Ren.
        bool four = cfg::kFourStellar >= 1 && cfg::kFourStellar <= 3;
        if (four && cfg::kFourStellarMapTable && !cfg::kMapAgnostic) {
            four = false;
            const std::uint32_t key = world.groups.empty() ? 0u : layout_key();
            for (const auto k : cfg::kFourStellarMaps)
                if (k == key) four = true;
        }
        if (four) plan[static_cast<std::size_t>(4 - cfg::kFourStellar)] = D::stellar;
    }
    else plan = { D::cassi_and_issac, D::ren, D::varg, D::ryth, fifth };
    // A pure gold race (no takeable gem camp and no monolith to fight over): Vesper Vale
    // earns 20% more gold. Where the gems are monoliths (contest) the fights decide, and
    // Vesper lost there (19 of 48 against 26 on tuning seeds), so the lineup stays.
    if (dp.gold_race && !dp.monolith_race && cfg::kGoldRaceVesper >= 0 &&
        static_cast<std::size_t>(cfg::kGoldRaceVesper) < plan.size() &&
        std::find(plan.begin(), plan.end(), D::vesper_vale) == plan.end())
        plan[static_cast<std::size_t>(cfg::kGoldRaceVesper)] = D::vesper_vale;
    // Kiting project maps (stampede): five spell casters that reach 4 tiles (Mite's draft).
    if (cfg::kKiteDraft && cfg::kKite && cfg::kKiteProject && dp.gold_race && !dp.monolith_race && n >= 4) {
        if (n >= 5) plan = { D::prism, D::stellar, D::cassi_and_issac, D::ryth, D::tavi };
        else plan = { D::stellar, D::prism, D::cassi_and_issac, D::tavi };
    }
    // Hybrid: per-map five-caster draft.
    if (const cfg::MapRule* r = map_rule(); r && r->casters == 1) {
        plan = { D::prism, D::stellar, D::cassi_and_issac, D::ryth, D::tavi };
        plan.resize(std::min<std::size_t>(plan.size(), std::max<std::uint32_t>(n, 1)));
    }
    // kDraftSwap: one champion of the plan for another (arena brawl strength, 8t).
    for (const auto& [from, to] : { std::pair<int, int>{ cfg::kDraftSwapFrom, cfg::kDraftSwapTo }, std::pair<int, int>{ cfg::kDraftSwap2From, cfg::kDraftSwap2To } }) {
        if (from < 0 || to < 0 || std::find(plan.begin(), plan.end(), static_cast<D>(to)) != plan.end()) continue;
        for (auto& p : plan)
            if (p == static_cast<D>(from)) p = static_cast<D>(to);
    }
    // kArena (tools/arena.py): the lineup is written into the arena map, bit i = champion_draft i, as holes on row 0 for the
    // left spawn (team A), row H-1 for the right one.
    if (cfg::kArena) {
        std::vector<D> lineup;
        const bc::bitboard holes = bc::map::holes();
        const int row = world.my_spawn_c.x < world.W / 2 ? 0 : world.H - 1;
        for (int i = 0; i < 11; ++i)
            if (holes.is_set(vec2{ i, row })) lineup.push_back(static_cast<D>(i));
        if (!lineup.empty()) plan = lineup;
    }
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
