# Merge handover: invisibleAgain's bot and tooling

This document is the starting point for the merged team (invisibleAgain + Let's LARP). It covers:

- what our live bot is and where it came from;
- every change we made on top of Let's LARP's Forge, with its switch, its status and the evidence behind it;
- how we judge changes;
- which tools exist;
- what we learned;
- a checklist for merging the code;
- the roadmap we would follow next (self-play for fight tactics and camp clearing).

The detailed experiment log is `STRATEGY.md` §4 (entries 7a–8u). Condensed rules and API notes are in `SUMMARY.md`. `CLAUDE.md` is the working guide for Claude Code sessions in this repo.

---

## 1. Current state (2026-10-18, ~22:30 UTC)

| | |
|---|---|
| Team | invisibleAgain, id `b5f069f2-c9a8-4ab4-ba28-29256bdf24ac`, ladder rank **10** (of ~650) |
| Live bot | **`bots/hybrid-v39` = platform version 32** (submitted ~21:50 UTC) |
| Dev line | `bots/hybrid2`, identical in code to hybrid-v39; every research feature is behind a switch that is off |
| Previous live | `bots/hybrid-v38` = version 31, the sprint bot. To revert: `./cambc submit hybrid-v38` |
| Engine | cambc 2.2.5 (replay format 3); `./cambc` binary in the repo root, not in git |
| Maps | 17 platform maps (ambush, collision, contest, corners, eight, elkring, expanse, fragment, interlock, lanes, monolith, packs, pilgrimage, rows, rushbait_v2, stampede, swirl), plus generated unseen-map sets in `maps_var/gen*` |

**hybrid-v39** is the sprint bot (v38) with two fight thresholds changed by arena self-play: back off only below advantage 0.5 instead of 0.7 (`kRetreatAdv`), and join an ally's fight at advantage 0.8 instead of 1.0 (`kAssistAdv` / `kCasterAssistAdv`).

**Evidence for v39:**
- Arena: 99-50 paired arenas against the old rules (z +4.0).
- Local full games: +44 over 1,016. The head-to-head vs v32 went 178 vs 147 out of 308.
- Platform scrims vs the top 8, 120 paired games: **40 → 37**. This is within noise, so it was kept. Farm rose 31.3 → 32.1 and deaths rose 12.1 → 13.1 a game.
- Ranked games will settle it.

**Map handling (auto agnostic mode, `kAgnosticMode 2`):**
- The bot hashes the map's layout on its first turns.
- On the **17 known layouts** (`kKnownLayouts`) it uses the per-map tables tuned over the past days.
- On **any other map** (new maps, edited versions of known maps) it switches to the map-agnostic logic: no table, feature rules from the draft's map analysis.
- Verified in games: v39 plays identically to `bots/agnostic` on 200 generated-map games, and identically to hybrid2 on the real maps.

---

## 2. Lineage

```
Let's LARP Forge 4.6 ──> bots/hybrid (versions 13-14, Forge 4.6 + our per-map table, kiting, health-first build)
Let's LARP forge52 + v21 config ──> bots/hybrid2 v25-v26 (tools/port_hybrid.py patches our additions onto their source)
Let's LARP forge52 + v23 config (their ladder v23 of 2026-10-17 = bots/opp-larp23) ──> hybrid2 v27-v30
since v31: hybrid2 is our own fork; changes are made directly in its source
```

- `larp/cambc` is a read-only clone of Let's LARP's repository, gitignored.
- **No new pulls happened after 2026-10-18 morning** (code-sharing rule before the merge), so everything after v30 is our own code.
- `bots/opp-larp23` is their v23 with only our map-id telemetry line added. It is the clean reference for "what we changed".

**Diff hybrid2 vs opp-larp23:** about 1,550 added lines in 9 files.

| File | Lines | What changed |
|---|---|---|
| fight.cpp | +862 | Mostly the simulator, plus the team fight layer and the arena hooks |
| config.h | +224 | Switches |
| world.cpp | +171 | Agnostic mode, per-map overrides, fog occlusion |
| brain.cpp | +129 | Seed table, map predicates, danger placement, arena branch, turn order |
| combat.cpp | +52 | Spell order, target rule |
| team.cpp | +37 | Shared fight record |
| draft.cpp | +35 | Stellar-fifth table, four-Stellar, draft swap, arena lineup |
| forge.h | +27 | Declarations |
| shop.cpp | +14 | Fight-build maps |

main.cpp, me.cpp, nav.cpp, plan.cpp and vision.cpp are untouched.

---

## 3. The bot: Forge structure (unchanged) and our additions

**Forge structure** (Let's LARP's design, kept as is):
- `brain.cpp` holds the per-turn chain: channels → spawn shop → winning tribute → champion fights (`handle_champions`) → low-HP recall → distress → capture → tribute / shop → farm (`choose_target` / `score_group` / `plan_group`).
- `combat.cpp` does camp fights and `fight_enemies`; `fight.cpp` does champion fights (burst / advantage model).
- `shop.cpp` holds build plans, `draft.cpp` the lineups, `team.cpp` shared memory, `world.cpp` the static map and fields, `plan.cpp` the draft-turn map classification.

### 3.1 Additions that are ON in the live bot (hybrid-v39)

| Addition | Where / switch | Since | Evidence |
|---|---|---|---|
| Map identity + telemetry line `T|r|champ|mapid|id= ver= key= side= seed=` (our platform tools read it) | `World::compute_map_id`, `map_key()`, `kBotVersion` | v13 | infrastructure |
| **Auto agnostic mode**: tables only on the 17 known layouts, agnostic elsewhere | `kAgnosticMode 2`, `kKnownLayouts`, `known_layout()`, `World::init` | v38 (8s) | agnostic beats v32 103-57 on held-out generated maps; on known maps the tables are worth ~14% in scrims (54 → 35/135 without them) |
| Agnostic feature rules: team fight layer on every map, ranged bodies kite groups dealing 100+, monolith races squad all game, Stellar fifth if spawns ≤ 100 apart, fight build if ≤ 46 apart | `apply_feature_rules`, `kAgnTeamFight`, `kAgnKiteDps 100`, `kAgnFifthStellarWalk`, `kAgnBuildPlanWalk` | 8r | kite 100: +43/600 dev, +62/480 held out |
| Per-map build plan (health-first: jungle, bruiser health, durability health) on interlock, corners, packs, monolith, rushbait | `kMapRules` (port_hybrid RULES) | v26 (8i) | interlock 3 → 10/22 in the table ablation (8s) |
| Seed table: per map and side, the target-jitter seed whose solo race finished first | `kSeedTable`, `kSeeds` (tools/seed_table.py) | v26+ | +35/374 on known maps; worthless on new maps (8s). **Rebuild after every code change** (trajectories move) |
| Per-map Forge switch overrides: contest squad all game + cooldown-aware estimate, swirl / fragment cooldown window 4, corners Cassi captures | `apply_map_overrides` (port_hybrid OVERRIDES) | v27-v28 | 8j, 8k |
| forge_tune farming constants on ambush, expanse, interlock, rows | `apply_map_overrides` (port_hybrid FARM_PICKS, `search/forge_tune/ft1/pick.json`) | v30 (8l) | A/B 26 → 35/50 |
| Team carried gems: bank everything once banked + carried wins | `kTeamGems` | v27 | 8j |
| Stellar fifth on pilgrimage | `kStellarFifthMaps` | v27+ | pilgrimage 2 → 9/22 in the ablation |
| Kite maps (ranged bodies kite 100+ groups) on expanse, ambush, collision | `kKiteMaps` | v26+ | 8i |
| Fight build on pilgrimage and stampede | `kFightBuildMaps` | v31 (8m) | fight 7 → 9, mixed 22 → 25 |
| **Team fight layer** on the 14 contact maps: focus pick (Cassi / Issac count 1.7x), stun on the focus | `kTeamFight`, `kTeamFightMaps`, `focus_pick`, `g_focus_type` | v31 (8m) | 8m |
| **Stand and fight**: no step while something can be hit from here | `kStandFight` (combat.cpp `fight_enemies`) | v32 (8n) | 8n |
| Swirl disengage: after backing off, no camp target near the enemies for 10 rounds | `kDisengage`, `kDisengageMaps` | v32 (8n) | swirl 21 → 38/66; other maps lose: swirl only |
| **Retreat 0.5, assist 0.8** | `kRetreatAdv`, `kAssistAdv`, `kCasterAssistAdv` | v39 (8u) | see §1 |

### 3.2 Research features in the code, OFF (one switch each)

All are compiled out at their defaults. Removing any of them does not change play.

| Feature | Switch(es) | Result | Keep for the merge? |
|---|---|---|---|
| Forward fight simulator (engage / hold / retreat played 3 rounds ahead, kits read from the engine) | `kFightSim`, `kSim*` (namespace `sim` in fight.cpp; Python mirror `tools/sim_port.py`) | v33: scrims 52 → 49/135, ranked worse; agnostic +52/3040 on unseen maps but fuel-outs in crowded fights (8o-8s) | yes: the most promising structural line, needs fuel work |
| Simulator variants: learned enemy / ally models, search, calibration, fitted dynamics | `kSimOppModel`, `kSimAllyModel`, `kSimSearch`, `kSimCalib`, `kSimEngageR`, ... | all ≤ plain v33 (8p, 8q) | with the simulator |
| Simulator in agnostic mode only | `kAgnSim` | +52/3040 on unseen maps; fuel-outs in 3-10% of games | with the simulator |
| Fog prior (expected unseen enemies from local occlusion) in the engage rule / as a simulator phantom | `kFogEngage`, `kSimFog`, `World::occ8`, `fog_rate` | calibrated offline, loses in games (cautious, 8s) | yes: judge against real teams |
| Target score (kill value per health) | `kTargetScore` | v35 lost scrims 58 → 54 | drop |
| Shared fight record, team commit, team join | `kTeamShare`, `kTeamCommit`, `kTeamJoin` | v34 lost; commit doubled deaths | drop or rework |
| Four-pick Stellar | `kFourStellar` | v34 lost | drop |
| Caster range 4, poke stand | `kCasterRange4`, `kPokeStand` | lose / neutral | drop |
| Agnostic health-first, cooldown window | `kAgnHealthPlan`, `kAgnCdWindow` | lose on generated maps | drop |
| Arena harness: brawl / real rules / mini-game | `kArena` 1 / 2 / 3, `kArenaReport`, `kArenaGameReport` | test-only (tools/arena.py) | **yes** (the fast test bed) |
| Arena micro switches: target rule, turn order, spell order | `kTargetRule`, `kPriorityRule`, `kSpellOrder` | current choices are best; turn order helps brawls only (8t) | yes (cheap, useful for arena tests) |
| Draft swap (replace one champion in every lineup) | `kDraftSwapFrom/To`, `kDraftSwap2From/To` | brawl-strong lineups lose full games badly (8t) | yes (test tool) |
| Danger-aware camp placement from the aggression map | `kDangerPlace` | −13 to −33/800 (8t) | drop |
| Top-10 teams' movement tree as our own fight policy | `kFightPolicy 1` | loses 12-138 in the arena (8u) | drop |

---

## 4. Maps: tables, unknown maps, new map pools

**Map keys.** Two keys exist:
- the map id: main-bot's FNV layout hash = `harness.MAP_IDS`;
- the layout key: `map_key()` = size + camp group centres = `port_hybrid.MAP_KEYS`.

`maps_var/<map>/` variants move walls only and keep both keys, so tables are judged on 20 variants per map.

**Tables** (all bypassed when `kMapAgnostic` is set):
- `kMapRules`
- `kSeeds`
- `apply_map_overrides`, including the FARM picks
- `kStellarFifthMaps`, `kFourStellarMaps`
- `kKiteMaps`, `kFightBuildMaps`, `kDisengageMaps`, `kTeamFightMaps`, `kSimSkipMaps`

**A new map pool:**
1. `./cambc maps pull`
2. `python3 tools/new_maps.py --write --variants` adds the ids and keys to the tools and makes variants.
3. Nothing else is needed for the bot: unknown layouts play agnostic.
4. To tune a table for a new map, add its layout key to `kKnownLayouts` and the relevant table, then judge on its variants.

Note: the platform names the map `rushbait_v2`; the local tools use `rushbait-v2`.

**Unseen-map test sets** (`tools/map_gen.py`, engine MapBuilder):

| Set | Purpose |
|---|---|
| `gen` (60 open), `genc` (40 dense) | development |
| `genb`, `gend`, `gene`, `genf`, `geng`, `genh` | held out: judge once, never tune |

---

## 5. How we judge a change

Games are **deterministic**: one (map, side) pair is one sample, and repeats add nothing. Any code change, including an extra engine call that shifts fuel, can flip individual games. So:

1. **Fast gate (fight rules), ~1 min per candidate.** Run `python3 tools/arena.py fight hyb-ar-real <cands..> --opp hyb-ar-real --n 150 --tag f-x`.
   - Self-play is our base rules vs the candidate on the same 150 arenas from both sides, as a paired sign test.
   - Then check robustness against `--opp hyb-arena` (brawl) and against a `kFightPolicy 1` bot (the top-team tree).
   - A candidate should be ≥ +2σ in self-play and not significantly worse against any opponent.
   - Arena bots are hybrid2 copies made with `tools/src_variant.py <name> 'config.h:constexpr int kArena = 0;=>constexpr int kArena = 2;' '<switch edit>' --src hybrid2`. They are gitignored; recreate the standard ones with:
     ```
     python3 tools/src_variant.py hyb-ar-real 'config.h:constexpr int kArena = 0;=>constexpr int kArena = 2;' --src hybrid2     # our rules (self-play base)
     python3 tools/src_variant.py hyb-arena 'config.h:constexpr int kArena = 0;=>constexpr int kArena = 1;' --src hybrid2       # brawler
     python3 tools/src_variant.py hyb-ar-fp1 'config.h:constexpr int kArena = 0;=>constexpr int kArena = 2;' 'config.h:constexpr int kFightPolicy = 0;=>constexpr int kFightPolicy = 1;' --src hybrid2   # top-team tree
     ```
2. **Full games, ~10-20 min.** Base = the previous live bot.
   - Generated maps: `farm_speed.py <base-agnostic> <cand-agnostic> --opp hybrid-v32|opp-larp23|opp-fx2-meta|opp-fx-caster --maps gen genc --variants 0-59` (200 games per opponent).
   - Real contact maps: `farm_speed.py hybrid-v38 <cand> --opp opp-larp23|opp-fx2-meta --maps <14 contact maps> --variants 0-9` (308 each).
   - Head-to-head: `farm_speed.py <cand> --opp hybrid-v32 --maps <14 contact maps> --variants 0-9` (parity 154).
   - Race maps must replay identically vs idle: `farm_speed.py <base> <cand> --variants 99-99`.
3. **Platform scrims (the final judge).**
   - **Submit the candidate first, then spend the scrims on it** (`./cambc submit <bot>`; then `python3 tools/scrim_ab.py rerun <earlier record or seed> --ver <kBotVersion> --no-quota-check`, then `platform_pull.py fetch --scrims-only --scrims ...`, then `scrim_ab.py compare <base> <new>`).
   - Batches: top-8 teams × `replays/seed-top8-fight|mixed|rest.json`, 24 groups = 120 games.
   - `compare` pairs each game with its twin and flags opponents that resubmitted in between.
   - The quota is 50 groups an hour.

**Pitfalls we hit:**
- **Local opponents are not the platform.** The Forge-family pool misjudges fight changes: v33 won the local head-to-head 182/308 and lost on the platform.
- **The arena has no farming,** so it rewards fighting. Lineups and turn order that win brawls lost or vanished in full games (8t). Always confirm with full games.
- **Rebuild the seed table after code changes** on known maps.
- **Build before parallel play,** or the cambc build dir gets corrupted.
- **Clear stale builds** with `rm -rf bots/*/.cambc` after an engine upgrade.
- **Fuel:** 100k per turn, and the global `cambc::champions()` costs 25-40k (use `vision::champions`). The simulator can overrun in crowded fights.

---

## 6. Tool inventory (run from the repo root)

| Area | Tools |
|---|---|
| Games | `harness.py` (all maps × both sides), `farm_speed.py` (vs idle = farm race; `--opp` = head-to-head over variants), `pool_eval.py`, `heldout.py`, `map_eval.py` |
| Arena (8t-8u) | `arena.py` (`lineups`, `micro`, `fight`, `game`, `report`, `greport`, `fit`) + `arena_map.js` |
| Maps | `map_gen.py` (unseen sets), `map_variants.py`, `map_features.py`, `map_profile.js`, `new_maps.py` |
| Bots | `src_variant.py` (exact source edits → `bots/hyb-*`), `port_hybrid.py` (our additions onto a Forge source), `seed_table.py` |
| Platform | `platform_pull.py` (pull / fetch / import / report), `scrim_ab.py` (paired scrim A/B), `scrim_bandit.py` (per-map arms) |
| Replay analysis | `replay_stats.py`, `replay_units.py`, `econ.py` (farm / deaths both teams), `death_study.py`, `bb_deaths.py`, `play_compare.py`, `contact_pos.py`, `team_shape.py`, `platform_maps.py`, `stats_events.py`, `aggro.py` (aggression map) |
| Simulator | `sim_calib.py` + `sim_port.py` (forecast vs outcome), `sim_terrain.py` (walls / sight / fog prior), `opp_model.py` (movement trees from replays) |
| Learning (all rejected in games, kept for reference) | `rl_fight.py`, `rl_macro.py`, `rl_trip.py`, `fight_data.py`, `forge_tune.py` (per-map CMA-ES), `train_es.py`, `evolve.py`, `map_tune.py` |

---

## 7. What we learned

**What worked**
- **Per-map tables on known maps** are worth ~25-30/308 locally and ~14% in scrims. The seed table alone is worth +35/374 locally (target-order luck in close races).
- **Kiting groups dealing 100+ with ranged bodies everywhere** (unseen maps +62/480).
- **The team fight layer and stand-and-fight** (v31-v32): our best scrim results came with them.
- **Paired scrim A/Bs plus a local head-to-head against the previous live bot.** Ranked records alone move with the opponents.
- **The arena as a fast gate for fight thresholds** (8u): it found the direction (back off less, join earlier) that full games confirmed.

**What didn't**
- **Observational learning from replays** (RL fight/macro, trip calibration, calibrated simulator dynamics, the fog prior): they calibrate offline and lose in games, because caution costs farm (8f, 8g, 8q, 8s).
- **CMA-ES / evolutionary parameter search:** slow, and its solo gains lost in contact (8l).
- **Counter-picking:** brawl strength is additive with no counters (8t). Drafting is about farming bodies: C&I is the weakest brawler and still the best pick.
- **Target-choice and spell-order variants:** the current rules are at least as good (8t).
- **The aggression map:** it predicts where fights happen (0.77 rank correlation on unseen maps) but avoiding or role-assigning loses (8t).
- **Single-knob camp / group changes** (recruit cost, rally wait, camp margin, camp model 2, share by bodies, early squad, capture carry): neutral or worse (8u).

**Biggest remaining gap:** fights against the top teams. In the v39 scrims we died 13 times a game (15 on fight maps) and spent 17-18% of the game dead. The top teams die far less (STRATEGY 8m-8o: Fish wins fights 5-6 kills per death).

---

## 8. Merge checklist

1. **Pick the base.**
   - Either Let's LARP's latest Forge (their fight and farm code may already be stronger than our v23-era base),
   - or our hybrid2.
   - Decide with a local head-to-head on the 14 contact maps plus generated maps, then scrims.
2. **If the base is their code, port our ON additions (§3.1).**
   - `tools/port_hybrid.py --src <their src> --config <their config> --dst <name> --version N` carries the map id, `kMapRules` and the per-map overrides.
   - The rest is manual. Use `diff -ru bots/opp-larp23/src bots/hybrid2/src` as the change list. Port in this order:
     1. auto agnostic mode + `known_layout` + `apply_feature_rules`;
     2. team fight layer (`kTeamFight`, `focus_pick`, `g_focus_type` in the stun choice);
     3. `kStandFight`;
     4. `kTeamGems`;
     5. map predicates (`kite_map_dps`, `fight_build_map`, `disengage_map`, `team_fight_on`);
     6. the v39 thresholds.
   - Keep the arena switches (`kArena`, micro switches, `kDraftSwap`) so `tools/arena.py` keeps working.
3. **Re-tune per base.**
   - Rebuild the seed table (`seed_table.py run/write`).
   - Re-judge each per-map rule on its variants (`farm_speed.py --opp .. --maps <map> --variants 0-9`).
   - Rerun the arena gate for the fight thresholds: the best values depend on the base's fight code.
4. **Verify.**
   - Switches off ⇒ identical games to the base.
   - Unknown maps ⇒ identical to the agnostic build (`farm_speed.py agnostic <bot> --maps gen genc --variants 0-59` shows 0/0 differences).
5. **Judge on the platform.** Submit, then paired scrims vs the top teams (§5).

---

## 9. Roadmap after the merge

The order reflects expected value per hour. Every item goes through the same gates: arena (where applicable) → full games → scrims.

### 9.1 Self-play for fight tactics (highest value: deaths are our biggest gap)

The arena (`tools/arena.py fight`, `kArena 2`) plays our real fight code in 30-36 tile open maps with the lineup written into the map. A 300-game paired comparison takes about a minute.

1. **A stronger opponent pool (fictitious play).**
   - Today the pool is our base rules, a brawler and one top-team movement tree.
   - Add: Let's LARP's current fight code (after the merge it's ours); our frozen versions (v32, v38, v39); and one movement tree per top team (`opp_model.py --teams <team> --export`; a per-team tree as an opponent policy, not as our own policy, which lost 12-138).
   - Every adopted candidate joins the pool. A new candidate must beat the pool average and lose to no member at 2σ.
   - This protects against the trap we saw: retreat 0.3 beat our rules but lost to the brawler.
2. **State-dependent fight rules instead of single thresholds.**
   - Engage, retreat and assist thresholds as small functions of HP fraction, numbers within 5 / 8, carried gems, distance to our spawn and champion role (melee / ranged / C&I): 10-20 parameters.
   - Search with successive halving or a bandit over discrete grids in the arena. Evaluations are seconds, so a few hundred candidates fit in an hour. **No CMA-ES:** it was slow and its gains did not transfer.
   - Confirm the top 2-3 in full games, then scrims.
3. **Team tactics in the arena.**
   - Who initiates (the tank first; Cassi never opens: `kCassiNoInitiate` was neutral alone);
   - shared focus through shared memory (the v34 version lost on the platform, but the arena can test cheaper variants: focus only within a fight zone, only on C&I / channellers);
   - chase limits and disengage timing;
   - turn order combined with stun chains (it helped brawls by +2.8σ and vanished with real rules: test it together with stun-first spell order).
4. **The simulator as the fight policy (v33 line).**
   - Evaluate simulator variants in the arena against the pool first. Its main weaknesses are fuel-outs in crowded fights (fix: cap units, reuse states between bodies, stop scoring when fuel runs low; find where the rest of a crowded turn spends fuel) and unseen enemies (the fog prior, judged against real teams).
5. **A learned fight value from arena rollouts.**
   - The arena can produce millions of (state, outcome) pairs cheaply.
   - Train a small model of "who wins this local fight" and use it as the engage rule or as the simulator's value at its horizon.
   - **Adopt only if it predicts platform fight outcomes** (validate on replays with `fight_data.py` / `sim_calib.py`) and wins full games. Offline-fitted models have lost in games every time so far.

### 9.2 Self-play for camp clearing ("camp defeat")

The camp logic is near a local optimum for single knobs (8u). Gains need better estimates and structural changes, measured fast.

1. **A camp arena.**
   - Arena maps with one camp group type each: wolf pair, elk pair / trio, gem cluster, monolith (+ gems), stampede-like blocks.
   - Only our team acts (idle opponent).
   - Measure rounds to clear and capture, HP lost, deaths and gems per round, per group type and per party composition.
   - 60-120 rounds per test is fractions of a second. `arena_map.js` already places camps (`camps` spec); it needs a "one group" layout and a short report round.
2. **Calibrate the camp estimator.**
   - `plan_group` predicts the kill time and the damage taken (`p.t_kill`, `p.my_dmg`), and target choice (`score_group`) trusts it everywhere, including unknown maps.
   - Compare its predictions with camp-arena measurements per group type and composition.
   - Fix systematic errors: splash and area spells hitting several members (`kCampModel2` was a first try), Varg's shield, kiting, Ren's reflect. STRATEGY roadmap item 9.
3. **Camp micro search in the camp arena.**
   - Kite threshold by group damage (`kAgnKiteDps`, the 100 found in 8r);
   - camp-cast-first vs saving stuns for champions;
   - stand tiles at range 4 vs 3;
   - who takes aggro first;
   - capture order (`kCarryCapture`);
   - heal trip vs farming on.
4. **Group-attack structure.**
   - One rendezvous group per team with committed joiners until it is cleared (STRATEGY roadmap item 8; rows-like maps waste bodies rallying);
   - two squads vs spread farming by map features;
   - an early squad only where contact is early. A blanket 150-round squad cost 21 rounds solo.
   - Judge farming in the camp arena and the solo race (`farm_speed.py --maps gen genc`), then contact games.
5. **Transfer to unknown maps.** Express every gain as a feature rule (group damage, member count, distances), not a per-map table, so the agnostic mode gets it.

### 9.3 Other directions

- **Learn from the top teams' replays:** how they avoid dying (`contact_pos.py`, `play_compare.py --fights`, `death_study.py`), and which of their behaviours our fight code lacks. Turn findings into arena-testable rules.
- **Opening and ward plan from the draft turn** for unknown maps (main-bot's draft plan idea): first-contact zones from the aggression map (contact peaks at ~0.45 of the spawn separation from the enemy spawn) for ward spots. Wards cost no farming.
- **The safest altar for big bags** and bank timing in the contact band (aggression map, costs little farming).
- **Robustness to new champions / maps:** kits are read from the engine (fight.cpp `init_kits`), and roles fall back by type. Test with generated maps after each engine update.

---

## 10. Repository map

| Path | Contents |
|---|---|
| `bots/hybrid2` | dev line (= live v39 code) |
| `bots/hybrid-vNN` | frozen platform versions (see CLAUDE.md for the version numbers) |
| `bots/agnostic` | hybrid2 in agnostic mode everywhere (unseen-map test bed; regenerate with `src_variant.py`) |
| `bots/hybrid` | Forge 4.6 line (versions 13-14) |
| `bots/main-*` | our original line (versions 1-12), dead |
| `bots/opp-*` | local opponents. opp-larp23 = Let's LARP v23; opp-forge* = Forge 1-4.6; opp-fx-* / opp-fx2-* = archetype replicas on hybrid code; opp-idle |
| `tools/` | §6 |
| `maps/`, `maps_var/` | platform maps; map variants and generated sets (committed) |
| `search/` | committed search state (forge_tune picks, bandit, evolve) |
| `matches/`, `replays/`, `larp/`, `.cache/`, `bots/hyb-*` | local only (gitignored): game outputs, platform games, the larp clone, engine caches, generated bots |
| `SUMMARY.md`, `STRATEGY.md`, `CLAUDE.md`, `report-v3.md`, `GameRules.md`, `BotAPICpp.md` | docs; the last two are the full official rules / API |
