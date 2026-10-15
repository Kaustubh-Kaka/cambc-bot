# Bot Strategy: Architecture, Data/Training, Implementation

This plan builds on `SUMMARY.md`. Items marked ⚠ depend on the open questions in SUMMARY §12, which need to be verified in the engine first.

---

## 1. What actually wins this game

### 1.1 Race math (rough, to be confirmed in M1)
- **Gem cluster** (500 HP, 24 gems, no damage): at about 60 DPT it dies in about 9 turns, plus a 5-round capture. That is **≈1.7 gems/round** with zero risk, the best income in the game.
- **Wolf** (1350 HP, 22 gems): about 20 turns to clear, plus capture and travel. That is **≈0.6 gems/round**, and it costs HP.
- **Projection:** with 4 champions averaging about 0.8 gems/round each, the team makes about 3 gems/round and reaches 1000 gems in **about 330–500 rounds**, before counting tribute trips and deaths.
- **Conclusion:**
  - Games are probably decided well before round 2000.
  - **PvE throughput is the main axis**, and PvP is a multiplier on it: stealing gems, denying tributes, and avoiding the 60-round death penalty.
  - Lifetime gold (the second tiebreak) matters only in slow games.

### 1.2 Core principles
1. **Never die carelessly.** Death costs 60 rounds, which is 12–18% of a likely game. It also gives the enemy your bag plus 50g, or destroys the bag if a camp got the kill. Weight risk heavily in every decision.
2. **Bank gems often.** Short tributes are cheap: 1–10 gems take 1 tick. Use the capture-then-tribute combo (start a 1-tick tribute while a capture is resolving). Cap the carried bag based on the threat estimate.
3. **Clusters first, Wolves second, Elk only once built up, Monolith only when nothing else is available or the enemy is dead.**
4. **Gold → shards → faster clears** compounds early. A first emblem around round 50–80 is about right.
5. **Use symmetry.** The enemy's camps and spawn mirror ours. Infer their timers from what we see, and contest their clusters when it is cheap.
6. **Hunt enemy carriers.** Both teams' banked scores are visible. A visible enemy with a large bag near our team is a high-value target.

---

## 2. Architecture

```
┌─────────────────────────── per-champion process (persistent) ───────────────────────────┐
│ Turn loop: try { tick(); } catch(...) {} ; end_turn()                                    │
│                                                                                          │
│  FuelGuard ── checks fuel_remaining() before each stage; skips optional work when low    │
│                                                                                          │
│  1. Perception   : read vision → update WorldModel (only cheap engine calls)             │
│  2. WorldModel   : static map cache + dynamic beliefs                                    │
│  3. Strategy     : choose GOAL (farm camp X / tribute at altar Y / recall / hunt / guard)│
│  4. Tactics      : choose this-turn ACTIONS to serve goal (combat micro, positioning)    │
│  5. Executor     : legality checks (can_*), ordered action emission, failure fallback    │
│  6. Comms        : write own slot to shared_memory                                       │
└──────────────────────────────────────────────────────────────────────────────────────────┘
Draft process: map analysis → deck choice → picks → write draft_memory (plan + precomputed tables)
```

### 2.1 Modules (one header each)
| Module | Contents |
|---|---|
| `fuel.hpp` | `FuelGuard`: per-stage budgets, a `bail_if_below(n)` check, and profiling counters. **Hard rule: no action is issued after fuel drops below about 8k.** Running out mid-turn makes the next round act on stale state. |
| `mapcache.hpp` | Static bitboards, camp group table (id, tiles, gem/gold value, respawn time, the stand-tile ring at Chebyshev distance 3–4), altars, and spawn. Distance fields to each altar, our spawn, and each camp group are computed **lazily and spread over turns** (fuel suspension makes spillover safe only if no action follows). Cached forever. |
| `world.hpp` | Dynamic beliefs:<br>• Per camp group: state, last-seen round, respawn ETA (from our own captures, mirrored inference, and broadcasts).<br>• Per enemy champion: last position and round, last HP, estimated bag, alive/dead, and a respawn ETA (60 rounds after the kill).<br>• Own team: claims read from shared memory. |
| `champ.hpp` | Champion profile built **from the API** (`abilities()[i].info()`, `base_stats`, `passive`), not hardcoded. Provides DPT estimates, burst, and whether the champion can move and attack in the same turn. |
| `sim.hpp` | Small deterministic simulators:<br>• `clear_time(champ, build, group)`: turns to clear and damage taken, using first-hit-free, nearest-target aggro, and shields.<br>• `duel(our set, their set)`: expected outcome of a 1v1 or 2v2 fight for engage/flee decisions.<br>Called rarely and memoized. |
| `strategy.hpp` | Goal selection by utility (§2.2). |
| `tactics.hpp` | Per-goal micro (§2.3). |
| `shop.hpp` | Build-order table per champion: a list of `(item, count)`. Purchases happen whenever the champion is on spawn or dead. Tavi has a field-buy hook. |
| `comms.hpp` | Shared-memory protocol (§2.4). |
| `draft.hpp` | Map features, deck choice and picks (§2.5). |

### 2.2 Strategy layer: utility over goals
Each turn (or each time a goal completes or is invalidated), score every candidate goal for this champion:

```
U(farm g)    = (w_gem·gems_g + w_gold·gold_g·goldmult) / (travel + wait_respawn + clear_g + capture)
               − w_risk·(dmg_taken_g / hp_now) − w_contest·enemy_near(g) − claimed_by_ally(g)·∞
U(tribute a) = w_bank·bag·risk_multiplier / (travel_a + ceil(bag/10)) ; forced if bag ≥ cap(threat)
U(recall)    = f(hp_frac, gold ≥ next_item_cost, travel_to_spawn)
U(hunt e)    = P(win duel)·(bag_e + 50g + kill value) − P(lose)·(own bag + 60-round penalty)
U(guard/lock)= value of denying an enemy tribute (visible enemy channel near altar)
```

- **Hysteresis:** switch goals only if the new utility is at least 1.2× the current one, to avoid oscillation.
- **Claims:** ally claims from shared memory prevent two champions from walking to the same cluster.
- **Weights** (`w_*`, the bag-cap function, recall thresholds) come from one `Params` struct. That struct is the thing training tunes (§3).

### 2.3 Tactics layer
- **Camp clearing:**
  - Choose a stand tile where the champion is in range of the target but is the nearest champion only if it is the designated tank.
  - Ranged champions without a reset should stand still and attack. With a reset, use walk → reset → attack only when the reposition is worth it.
  - Burn spells as soon as they are ready ⚠(Q1).
  - Kill damaging monsters before clusters. Vendetta should chain kill-resets.
  - After the capture completes, **step off the spawn tiles**.
- **Capture plus tribute combo:** if an altar is within 1 tile of the capture region, start a 1-tick tribute so it lands on the capture tick.
- **Threat model:**
  - For each visible enemy, compute burst on us over the next turn using its abilities' `damage_amount(self)` where it is ready, plus its Str.
  - For enemies seen recently but now unseen, keep a decaying "ghost" threat at their last position.
  - Enemies hiding in bushes are a known risk. Use the ward and bump scouting near bushes.
- **Fight or flight:**
  - Fight if `sim::duel` says we win with margin, or if the enemy is mid-channel (tribute or recall) and we can interrupt it.
  - Otherwise retreat toward spawn, or **recall only if no enemy can hit us within 5 ticks**.
- **Altar lock:** carry one (10g). Place it when an enemy starts a tribute near us, which cancels their channel. Clear enemy locks with 3 basic attacks.
- **Wards:** keep the ward on the approach to our current camp or altar, or in the bush cluster next to it.
- **Pathing:**
  - Never call `move_towards` in a hot loop. Use the cached distance field `next_move_from`.
  - Recompute a local BFS only when a visible unit blocks the path.

### 2.4 Shared memory (8 bytes)
| Byte | Use |
|---|---|
| 0–5 | One slot per bot. The index is the bot's position in `champions(team::ally)`, sorted by type so all bots agree. Each slot holds `[2 bits intent: farm/tribute/hunt/retreat][6 bits target id]`. **The single writer per byte means no races.** |
| 6 | Event: `[2 bits type][6 bits id]`. Types: enemy carrier seen at sector, camp captured, help needed at sector, enemy locked altar. |
| 7 | `round & 0xFF` of the event, so readers can ignore stale events. A single slot means last writer wins, which is acceptable for hints. |

The 6-bit ids cover camp groups 0–47, altars 48–55, and map sectors 56–63. Ids are assigned from a deterministic sort, so every process derives the same numbering.

### 2.5 Draft process
- **Budget:** the first draft turn gets 1M fuel. **Pick first, analyse second.**
  1. Make a safe default pick early in the turn.
  2. Spend the leftover fuel, plus later draft turns, on analysis.
  3. Write the results to draft memory before the last pick.
  - This removes the risk of a random pick from running out of fuel.
- **Map features:** size, number and type of camp groups, cluster count, mean distance from spawn to camps and to altars, altar contestedness (distance from our spawn versus the enemy's), bush density, and Monolith presence.
- **Deck policy:** start with a lookup from map features to deck, filled from self-play results (§3.3). Adjust reactively to enemy picks; for example, if they take 2 or more stunners, value Marcella higher.
- **Initial deck priors** (to be validated, not trusted):
  - Sustained farmers: Vendetta (kill resets), Varg (splash on grouped camps plus shield), Stellar (top ranged DPT).
  - Vesper or Tavi for the gold engine.
  - Ryth or Marcella as a tanky contester.
  - **Avoid Cassi and Issac early**: the shared death is a big liability until the micro is solid.
- **Draft memory layout (1024 bytes):**
  - Version byte.
  - Deck plan and per-champion role.
  - Opening target per champion.
  - The camp group id ordering.
  - A per-group "best stand tile" and clear-time table (2 bytes each).
  - Use 16-bit fields wherever values can exceed 255 (gems for Monolith groups, BFS distances).
  - Champions can recompute everything else themselves. Draft memory is a speed-up, not a dependency.

---

## 3. Data and training

The fuel budget (100k instructions per turn) rules out running neural-network inference in the bot. Training therefore means **offline tuning of a parameterized heuristic bot, plus tables computed offline and baked into the code**.

### 3.1 Infrastructure (build first)
- **Harness** (`tools/`, Python):
  - Generate `run-batch` manifests for every map × both sides × an opponent pool.
  - Run with `--jobs $(nproc) --jsonl --statistics`.
  - Collect the winner, the score margin (submitted gems), and the round the game ended.
- **Telemetry:**
  - Each bot prints compact `T|round|champ|event|...` lines to stdout: goal changes, captures, tributes, deaths with cause, fuel high-water mark, and exceptions.
  - The harness parses `team-X.stdout` into a parquet or CSV table.
  - This is the main dataset, because the `.repl26a` format is undocumented.
- **Parameter injection:**
  - Compile `Params` from a generated header (`params_gen.hpp`).
  - The harness builds one variant per candidate as `bots/cand_<hash>`.
  - Compiled-in parameters cost no fuel.

### 3.2 Rule verification bots (week 1, before strategy work)
Write tiny probe bots that answer SUMMARY §12 Q1–Q8 and log the results. Examples:
- Stand still, attack, then cast. Did both succeed?
- Stun a camp. Does it attack next round?
- Profile the fuel cost of `distance_field::compute` on `expanse` (the largest map).

Record the answers in `SUMMARY.md`. Several tactics depend on them.

### 3.3 What gets learned or tuned
| Target | Method | Data |
|---|---|---|
| Clear-time and damage tables per (champion, build, camp group type) | Exhaustive offline simulation in a Python mirror of `sim.hpp`, **validated against in-engine probe runs**. Output is a `constexpr` table. | Probe bots plus the simulator |
| Build orders per champion | Enumerate shard/emblem sequences up to about 600g. Score each by simulated gems per round over the first 300 rounds, keep the top 3, then confirm in self-play. | Simulator, then matches |
| Strategy weights in `Params` (about 15–25 numbers) | **CMA-ES or SPSA** on win rate plus score margin. Each candidate is evaluated over about 18 maps × side games against the opponent pool. Use successive halving to drop weak candidates early. | `run-batch` results |
| Deck selection | Round-robin of candidate decks × maps through self-play. This builds a deck-vs-deck win matrix per map cluster. The draft uses the row with the best worst case, plus reactive counter-picks. | Matches |
| Threat and duel model calibration | Log every PvP engagement (predicted versus actual outcome) and fit correction factors. | Telemetry |

### 3.4 Opponent pool (to avoid overfitting to ourselves)
- `starter-cpp`.
- Frozen snapshots of our own past versions, with Elo tracked.
- **Scripted adversaries:**
  - Pure farmer with no PvP.
  - Aggressive ganker that hunts carriers.
  - Altar camper that uses locks.
  - Respawn-blocker.
- When tuning, require a candidate to beat the current champion on **at least 55% of maps**, not just on average, so it doesn't win by exploiting one map.

### 3.5 Metrics dashboard
- Win rate per map and side.
- Average round of victory.
- Gems per round per champion.
- Deaths per game, by cause (camp or enemy).
- Gems lost when dying.
- Fuel high-water mark (alert above 90k).
- Exceptions per game (target: 0).

---

## 4. Implementation roadmap

> **Current status (2026-10-15, evening)**
> - **Latest bot:** `main-v7` = main-v5 + build_variant 8 (main-v6) + leave-before-contact on (`disengage_ratio 0.6`, `disengage_min_dist 3`). **Not submitted yet.** The platform has main-v5 as **version 2** (version 1 was main-v3).
>   - Deck: Tavi, Stellar, Ryth, Prism, Varg; 3-champion maps take Tavi, Stellar, Ryth (`cfg::deck3` exists but defaults to the main deck). Params: es1 + the overrides above in `params_gen.hpp`.
>   - Altar locks: it attacks enemy locks (`bank_gems`) and places its own (`place_locks = 1` default).
> - **`bots/main-bot` = main-v7 plus switched-off experiments:** `join_radius`, `danger_avoid`, `stuck_reset` (0 = off), and `pack_discount` (1 = off).
> - **Platform:** v5 16/20, v3 11/40. Workflow: user drops downloads in `replays/real/gameN/`, then run `python3 tools/platform_games.py --classify replays/real` (needs node). One line per match with the real score, opponent draft and map; results in `replays/real/extracted/summary.json`.
> - **Evaluation:** `tools/pool_eval.py` (14 opponents, 252 games), plus the meta bots `opp-meta1` and `opp-meta2` via `--pool`. Meta pool: `--pool opp-meta1 opp-meta2 opp-hunter opp-locker main-v4 main-v5` (108 games). Scores in 7g.
> - **Next:** see the end of 7g.

| Milestone | Deliverable | Exit criterion |
|---|---|---|
| **M0 Infra** (2–3 days) | Harness, telemetry, `FuelGuard`, rule probes answered | `run-batch` over all maps runs end to end; §12 questions resolved |
| **M1 Solo farmer** | One champion (Vendetta or Varg): path, clear, capture, step off, recall, buy, tribute | Beats the starter 100%; gems/round per champion measured on every map |
| **M2 Generic team PvE** | `champ.hpp` reads abilities generically; every roster champion farms; claims via shared memory; build tables | No duplicate targeting; every champion type gets positive gems/round; 0 deaths to camps |
| **M3 Safety + PvP** | Threat model, ghosts, retreat/recall logic, carrier hunting, altar locks, wards, bag cap | Death rate below 1 per champion per 500 rounds; beats the ganker and camper bots |
| **M4 Draft** | Map features, deck table, safe early pick, draft memory | Draft never runs out of fuel; deck choice measurably beats a fixed deck |
| **M5 Tuning** | CMA-ES over `Params` and the deck matrix | Elo gain over M4 is significant |
| **M6 Polish** | Exploits (capture+tribute combo, respawn blocking, aggro redirection onto enemies), priority ordering (tank acts first on fight turns), Tavi sell/rebuy heal | Each feature is A/B tested and kept only if it shows a gain |

### Code layout
```
bots/main-bot/src/
  main.cpp        loop + try/catch
  fuel.hpp  mapcache.hpp  world.hpp  champ.hpp  sim.hpp
  strategy.hpp  tactics.hpp  shop.hpp  comms.hpp  draft.hpp
  params_gen.hpp  tables_gen.hpp   (generated by tools/)
tools/
  harness.py  tune_cmaes.py  sim.py  parse_telemetry.py  probes/
```

### Immediate next steps (M0 → M1)
**Done (2026-10-14):**
1. ✅ **Scaffold:** `bots/main-bot` is set up with `log.hpp` (cheap telemetry), `fuel.hpp` (budget and per-turn meter), `mapcache.hpp` (deterministic group ids, lazy and warmed distance fields, `step_along`) and `bot.cpp`, which still runs the starter behaviour as the baseline.
2. ✅ **Baseline run:** output formats are documented in SUMMARY §11.
3. ✅ **Harness:** `tools/harness.py` runs parallel `cambc run --statistics` and writes `matches/<tag>/results.csv` plus `telemetry.jsonl`.
4. ✅ **Fuel profiler:** results are in SUMMARY §12.5.
5. ✅ **Rule probes:** Q1–Q4, Q6 and Q8 are answered (SUMMARY §12). Q7 is deferred.

**Baseline scores:**
- main-bot v0.3 vs starter: **13/18 games (72%)**, mean margin +156 gems, fuel high-water mark 44k.
- It still dies about 21 times per game, nearly all to camps. That is the first thing M1 has to fix.

**Implications of the probe results:**
- Ranged champions should **stand still and use both the attack and the spell** every turn they can.
- **Stun-type spells cancel one camp attack** each.
- **Pulling out of range resets aggro**, and since camps don't regenerate, a hurt champion can leave, heal and come back to finish the camp.
- The **ward can be moved every round**, so it can work as a moving scout.

**Evaluation caveat:** matches are deterministic, so one harness run is only 18 samples. For tuning:
- add map variants with `./cambc mapeditor` or new `maps/*.map26a` files;
- add a compile-time seed to the bot's tie-breaking;
- judge candidates on margin as well as win/loss.

**M1 done (2026-10-15):** `main-bot` v1 vs starter-cpp went from **13/18, mean margin +156, 21 deaths per game** (v0.3) to **16/18, mean margin +545, 0.6 deaths per game, 0 errors, fuel high-water mark 89k**. It wins 8 of 9 maps by +500 to +800 gems and finishes around round 600.

What M1 added:
- **Fixed-deck draft** (`config.hpp`): Varg, Ryth, Ren, Marcella, Vendetta, Stellar.
- **Champion kit read from the API** (`champ.hpp`).
- **Closed-form clear estimate** (`champ::estimate`): first hit free, stuns, shields, splash, Jungle mitigation, damage shared across helpers. The full turn-by-turn `simulate()` is kept for offline use only, because it costs about 15k fuel per call.
- **Target scoring:** (gems + 0.25 × gold) / (travel + clear + capture), with upper-bound pruning, a safety floor of 30% HP after the clear, and co-op "help wanted" claims in shared memory (bit 7).
- **Combat:** ranged champions stand still and use attack plus spell; melee use attack resets. Every cast is wrapped in try/catch.
- **Recovery:** retreat at 20% HP (stepping out of range resets aggro), recall when safe, heal on spawn.
- **Economy:** buy Jungle, then Monster, then Power shards.
- **Robustness:** progress-based stuck detection, per-phase fuel spike reports (`fuelspike` telemetry), and guards for units leaving vision.

**Known gaps:**
- **rows is still lost (−418).** Its camps need team clears; co-op requests and joins often fail to line up, which produces "stuck" churn.
- **No PvP strategy** beyond fighting enemies that are already in reach.
- **No capture + tribute combo** and no altar locks.
- **The build order and every `cfg::P` number are untuned guesses.**

**Next:**
6. **Parameter search (running, 2026-10-15).** `tools/train_es.py` is separable CMA-ES in pure Python over 12 parameters: `cfg::Params` plus a discrete `build_variant` from 4 shard orders.
   - **Candidates:** each one is `bots/cand-<k>` = main-bot source + a generated `params_gen.hpp`.
   - **Fitness:** win rate + 0.5 × margin / 1000, measured against `main-v1` and `starter-cpp` on 7 training maps × 2 sides.
   - **Holdout:** corners and packs are kept out of training to check the result generalises.
   - **Cache:** matches are deterministic, so results are cached by parameter vector.
   - **Adopt:** copy `matches/es/<tag>/best_params_gen.hpp` to `bots/main-bot/src/params_gen.hpp`, then re-verify on all 9 maps and freeze it as the next baseline.
   - **Don't edit `bots/main-bot/src` while a search is running.** Every generation copies it.
   - **es1 result (stopped at gen 6 on a plateau):** fitness went from 0.807 to 1.232. Adopted as `main-v2`.
     - Against starter-cpp: **18/18, mean margin +762** (v1 was 16/18, +545). rows is now won.
     - Against main-v1: **16/18, +319**.
     - Holdout maps: corners +971 and packs +758 against the starter.
     - Learned parameters: gold_weight 0, safety_frac 0.05, retreat 0.14, recall 0.69, heal 1.0, bag_cap 16, bank_detour 4, fudge 1.20, coop_bonus 2.12, fight_ratio 0.4, flee 0.54, build 0 (Jungle → Monster → Power).
     - The pattern: more aggressive, bank small bags often, heal fully, lean on co-op.
     - Several parameters sat at their bounds, so es2 widens those bounds. es2 plays against `main-v2` and `main-v1` (the starter is saturated) and uses `--patience 5` early stopping.
   - **es2 (stopped at gen 11):** its best candidate scored 0.917 on the training maps, but against `main-v2` it went **9/18, −108**, lost both holdout maps and died 8 times per game. **Not adopted.** The parameter search is saturated; further gains need new behaviour or a new roster. Next searches must check each new best on the holdout maps and against the current baseline.
   - **Competency check (`tools/roster_check.py`, 198 games in 42 s):** X picked first, the rest from the standard deck. Gems per 100 rounds: Tavi 42.7, Varg 39.9, Cassi&Issac 39.6 (4.1 deaths), Stellar 37.7, Ryth 35.7, Marcella 33.7, Ren 28.7, Vendetta 28.6, Prism 28.4, Vesper 26.0, Willow 23.0 (the bot never uses her ally heal). Elkring is the worst map for almost every champion.
   - **Deck tests against main-v2:**
     - Tavi/Stellar/Ryth/Varg/Marcella: 17/18, +315.
     - Tavi/Stellar/Varg/Cassi&Issac/Ryth: 16/18, +357.
     - **Not transitive:** the second beats the first 12/18 head to head. Matchups matter, which is the case for an enemy-aware draft.
     - **Adopted Tavi/Stellar/Varg/Cassi&Issac/Ryth as `main-v3`** (`deck_gen.hpp`): v1 17/18 +540, starter 18/18 +785. `bots/d-tsr` is kept as a sparring opponent.
7. **Roster optimizer (map- and enemy-aware draft)**, the "find the optimal" stage. Ordered steps:
   1. **Competency check:** play each of the 11 champions as a solo-repeated deck, recording gems per round and deaths per map. Fix any champion the bot plays badly, so the model learns champion value and not bot bugs.
   2. **Deck hook:** `deck_gen.hpp` overrides `cfg::deck`, the same way `params_gen.hpp` overrides parameters.
   3. **Map features in the draft:** computed after the safe first pick, using the 1M first-turn fuel, and logged as `mapfeat` telemetry. These are used for training and at runtime:
      - size and team size;
      - camp makeup (cluster, Wolf, Elk and Monolith groups) and gems/gold per round on offer;
      - path distance from our spawn to groups and to altars, and the contested fraction (groups closer to the enemy spawn);
      - bush and hole density.
   4. **Champion-on-map features from our own estimator:** for each champion's static kit (`champion(champion_type)` works in the draft), compute the farm rate on this map and the fraction of groups it can solo safely. This lets the model generalise to unseen maps.
   5. **Data:** about 1,000 random decks × 9 maps × 2 sides against the baseline (around 2 hours on 8 cores) via `tools/roster_data.py`. Map variants made with `./cambc mapeditor` reduce overfitting to the 9 maps.
   6. **Model (`tools/fit_draft.py`):** ridge or logistic regression of margin and win on [map features × champion features, team synergy (Elk coverage, tank plus ranged, splash potential, Cassi/Issac risk), enemy-matchup pairs], about 30–60 weights, exported as `draft_model_gen.hpp`.
   7. **Draft policy:** at each pick, enumerate every completion of our team (at most C(11,5) = 462) and pick the next champion of the best-scoring one, given the enemy picks revealed so far. **Duplicate picks across teams are legal, so there is no denial value**; enemy picks matter only through matchups.
   8. **Retune** `cfg::P` on the decks the model actually picks: the parameters and the roster interact.
   - **Roster model, first full pass (2026-10-15):**
     - **Data:** 300 random decks × 27 games = 8,100 games (`tools/roster_data.py`, 2 shards of about 18 min each on the Mac).
     - **Map features:** logged by the draft bot itself (`mapfeat` / `mapgroup` telemetry).
     - **Model** (`tools/fit_draft.py --synergy --matchups`, λ=3000): additive champion values conditioned on 10 map features, plus within-team synergy and enemy-matchup pairs. Leave-one-map-out R² is 0.267, and it predicts the winner on unseen maps 74% of the time (65% without the pair terms).
     - **Runtime draft** (`bots/main-dev/src/draft.hpp`): on the first turn (1M fuel) it summarises the map and enumerates every team completion as a best response to the enemy's revealed picks. Later turns have only 100k fuel, so they pick greedily by marginal gain (about 7k fuel).
     - **Trap found:** full enumeration with pair terms exceeds 100k on later draft turns. The bot ran out of fuel and the engine **randomly** auto-picked for it.
     - **Real-game leave-one-map-out test** (`tools/draft_lomo.py`, where each map's model never saw that map): **vs main-v3 11/18 +92, vs d-tsr 10/18 −1, vs main-v2 14/18 +335**. With half the data it was 9/18, and elkring improved from 1/6 to 5/6.
     - **Verdict:** roughly on par with main-v3's hand-picked deck, with a small head-to-head edge, and it generalises to unseen maps (the in-sample model is no better: 9/18 +43). **Not yet adopted.** It needs a clearer margin.
     - **Next:** a focused round-2 dataset around each map's top teams (the random decks waste games on weak champions), plus map variants for more feature diversity.
   - **Round 2 (started 2026-10-15):** `tools/round2_decks.py` ranks every team per (map, side) with the data1 model and keeps the top 16 per map, plus 50 random decks for coverage: 191 decks × 27 games ≈ 5,150 games (`--tag data2 --decks-file`). Fit and test on the merged set with `--tag data1+data2`.
     - **Result: round 2 made the draft worse.** Merged data (13,257 games), real-game leave-one-map-out vs main-v3: **3/18 at λ=3000, 5/18 at λ=1000, 5/18 at λ=10000**. data1 alone reproduces 11/18 +92 at λ=3000, but gives 7/18 at λ=1000. So the earlier 11/18 is within noise of λ choice. CV R² on the merged set is 0.239 (λ=10000, sign 71%). It is not comparable to round 1, because focused decks are harder to separate.
     - **Verdict:** a model draft is **not reliably better than main-v3's fixed deck**. Every variant converges on a Tavi+Stellar core, which v3 already has, and the remaining swaps are noise at 18 games. The draft line is parked. The leverage is in play quality (PvP deaths, co-op, estimator calibration, items 8–10).
7b. **Death analysis and PvP behaviour (2026-10-15):**
   - **Telemetry:** the bot logs its last 5 alive turns as `pre` lines on death. `tools/deaths.py <tags>` classifies the deaths.
   - **Deaths:** 532 deaths over 90 games: 29% fled too late, 23% camps, 22% PvP while outnumbered, 18% ganked while farming, 8% even PvP. At the first sighting it is typically about 500 HP against 2 enemies with about 1,500 HP.
   - **Tried** (all on the main-bot code; params off by default):
     - disengage when allies' HP nearby < ratio × enemies' HP (`disengage_ratio`, `threat_radius`, `disengage_min_dist`);
     - joining an ally's fight (`join_radius`, `join_ratio`);
     - never fleeing (`flee_frac` 0).
   - **Results:** the opponent pool (`tools/pool_eval.py`, 11 opponents, 198 games each) gives **main-v3 148 wins, +220; best variant 144; disengage 133; never flee 127**. Disengaging cuts deaths, 6.5 against 7.3 per game, but loses more farm than it saves. Move speed is equal, so fleeing after contact just gives free hits. **Nothing adopted.**
   - **Fuel find:** global `cambc::champions(team)` costs 25–40k per call. choose_target paid this every turn, and it is now replaced by `vision::champions` (fuel peak down from 89k to 75k). On the pool this is 140 vs 148 wins, within noise (about ±6). It is kept for the fuel headroom.
   - **Estimator calibration:** `cleared` telemetry shows the raw estimate over-predicts pack damage: 3 wolves cost 0.53× the estimate, 2 wolves 0.67×, a single wolf 0.86×. A `pack_discount` weight on the 2nd and later damaging monsters fits this at about 0.45, but on the pool it scores 128–138 against 140: farming more boldly means more deaths. The over-prediction works as a safety margin that ES tuned jointly with `safety_frac`.
   - **Platform submission:** main-v3 was submitted as **bot version 1** on 2026-10-15 (`./cambc submit main-v3`).
   - **es3 (started 2026-10-15):** joint CMA-ES over the old params plus `pack_discount`, `threat_radius`, `disengage_*` and `join_*` (all off by default), with `flee_frac` allowed down to 0. Fitness is the 11-opponent pool on 7 maps (corners and packs held out). The defaults score 68% wins. Log: `matches/es3.out`.
     - Gens 1–4 ran without racing, about 6–7 min per generation. Gen 4 best is 0.807 (70% wins, +211), against 0.767 for the defaults. Gens 1–4 are backed up in `matches/es/es3-backup-gen4/` and their log in `matches/es3-part1.out`.
     - From gen 5: **racing** (`--race 5`). Stage 1 is the 5 hardest opponents (main-v3, d-tsr, d-tsv, opp-k3, opp-k1). The generation's top 3, plus anything within 0.03 of the best's stage-1 score, play the other 6. Stopped candidates are ranked by stage-1 score plus the mean offset. The cache is now per opponent, and state.json saves the RNG and the stale counter.
     - **Result:** it stopped after gen 9 (patience 5), and racing gens took 266–293 s against about 430 s unraced. The best (gen 4) sets **disengage_ratio 0 and join_radius 0**, so the search rejects both features. It has pack_discount 0.68, sim_dmg_fudge 1.33, bag_cap 5 and bank_detour 0. Pool: **143/198 +231, 6.5 deaths, vs main-v3 148/198 +220** (fitness 0.838 vs 0.857). Head-to-head vs main-v3 11/18, held-out maps 3/4. **Not adopted**; parameter tuning around this code is saturated.
   - **Evaluation lesson:** an 18-game match swings by ±3 wins from any code change, because results are chaotic though deterministic. Judge candidates on the pool.
7c. **Draft model, numpy lab (2026-10-15):**
   - **Tool:** `tools/draft_ml.py` runs under the conda env `battlecode` (numpy, sklearn). It compares model families on data1+data2 (13,257 games) with leave-one-map-out CV, standardizing map features on the training maps only, so its ridge R² is lower than fit_draft's.
   - **CV results:**

     | Model | R² | Sign accuracy | Rows sign accuracy |
     |---|---|---|---|
     | ridge | 0.146 | 69.8% | |
     | gbm | 0.252 | 70.5% | |
     | fm (factorization machine) | −0.26 | | 34% |
     | setnet (MLP over summed champion embeddings) | −0.36 | | 37% |
     | **fm-nomap** | **0.252** | | 66% |
     | ridge-nomap | 0.241 | | |
     | ridge-nomap without matchups | 0.252 | | |

     The gradients were checked numerically (relative error < 1e-6).
   - **Lesson 1:** with 9 maps, **map-conditioned champion values don't transfer to unseen maps**. The flexible models collapse on rows and lanes, and map-free models do as well or better.
   - **Lesson 2:** matchup (counter-pick) terms hurt CV slightly. The model says best-response counter-picking is worth only about 5–8 gems over the best static deck, so **the draft question reduces to choosing a static deck**.
   - **Model-suggested static decks** (v3 code, pool):
     - **dk2** = Tavi, Stellar, Ryth, Prism, Varg: **153/198 +240, 5.0 deaths** (vs main-v3 12/18);
     - dk1 = Stellar, Prism, Tavi, Ryth, Ren: 150/198;
     - dk4 = Stellar, Tavi, Prism, Ryth, Cassi&Issac: 149/198;
     - main-v3: 148/198 +220, 7.3 deaths.

     Prism replacing Cassi&Issac cuts deaths sharply.
   - **Neighbourhood search** around dk2 (34 decks: every single swap plus adjacent reorders, on the pool) is in `matches/deck-nbrs.out`.
7d. **Platform losses and main-v4 (2026-10-15):**
   - **Platform replays** (`replays/real/`, read with `tools/platform_games.py`): the bundles hold only our stdout plus the binary replay. The draft process's stdout is missing, so the map is identified from goal-line camp groups.
   - **Collision game:** we banked about 88 gems in 664 rounds. After round 71 there are **zero tribute attempts**; bags reach 116–196 and Stellar dies holding 196.
   - **Cause:** the opponent places **altar locks** (10 gold each; 3 basic attacks clear one). `bank_gems` *skipped* enemy-locked altars, so we were locked out of banking for good.
   - **Fix:** attack the lock (`attack(altar_lock)`), with `unlock`, `unlockfail` and `tributefail` telemetry.
   - **Test opponent `opp-locker`** (v3 code that buys a lock at spawn and places it on any altar within 2): **main-v3 3/18 −467 (collision 0/2 −1033), fixed bot 9/18 +71 (collision 2/2 +563)**. It is now part of the pool.
   - **Neighbourhood deck search:** 34 decks around dk2. dk2 (Tavi, Stellar, Ryth, Prism, Varg) is a local optimum, and every swap scores worse.
   - **main-v4** = main-bot code (lock fix, `vision::champions`, death telemetry, new PvP features off), v3 params, dk2 deck.
     - Pool plus locker: **main-v4 173/216 +295, 4.95 deaths, vs main-v3 151/216 +163, 7.7 deaths**. The original 198-game pool alone gives 161 vs 148.
     - Head-to-head vs main-v3 12/18. **Adopted and frozen as `bots/main-v4`.**
   - **All 25 platform games** (game1–5): **12 show a tribute lock-out**, a gap of more than 200 rounds with no tribute, and every one of them tributed under 720, so they are likely losses. The worst: game4 corners lost 1,278 gems on death, and game5 collision 2,742 in a 1,109-round game with a single tribute. That is the dominant platform loss, and main-v4's fix covers it. game3's opponent is also strong at PvP: corners had 37 deaths, almost all one turn after a flee.
   - **Tried and not adopted:**
     - `danger_avoid`: skip a camp group after dying or fleeing on the way to it. Pool 175–184 vs main-v4 186.
     - `opp-hunter`: v4 code that chases any enemy champion within 8 while above 60% HP. Added to the pool as an opponent: v4 13/18, v3 9/18.
   - **main-v5 = main-v4 plus our own altar locks** (`place_locks`, now on by default in config.hpp). Buy a lock at spawn and place it on any unlocked altar within 2. There is one lock per altar and the owner's team can still tribute, so the enemy can't lock us out there, and bots that skip locked altars can't bank there at all.
     - Pool (now 14 opponents, 252 games, with main-v4 and opp-hunter added): **main-v5 213/252 +540 vs main-v4 195/252 +257**.
     - Against the lock-breaking opponents it is never worse: vs main-v4 10/18 +82, locker 13 vs 12, hunter 14 vs 13.
     - Deaths rise from 5.5 to 8.1, from fights at the altars. **Adopted and frozen as `bots/main-v5`.**
   - **Platform submission:** main-v5 was submitted as **bot version 2** on 2026-10-15.
7e. **Platform replay decoding (2026-10-15):** `tools/replay_stats.py` and `replay_decode.js` run the engine's wasm (from the visualiser) in Node and read the final round, the winner, both scores, both drafts and a score timeline. They are validated 18/18 exact against stats.json. `platform_games.py --classify` gives real results; output goes to `replays/real/extracted/summary.json`.
   - **45 unique matches (games 1–10):**
     - **v3: 11/40.** 15 losses are lock-outs and 14 are farming losses, only 3 of them within 80 gems.
     - Per map: collision 0/4, monolith 0/4, rows 0/4, elkring 1/6, interlock 1/6, corners 1/4, packs 1/4, expanse 4/5, lanes 3/3.
     - **v5: 5/5** (game10: elkring, lanes, monolith, packs, rows).
   - **Opponent meta** (picks across 45 matches): Ryth 39, Varg 24, Ren 22, Tavi 19, Vendetta 19, Stellar 17, Cassi&Issac 15, Prism 11, Willow 11, Vesper 6, Marcella 3.
7f. **Platform games 11–12 (main-v5) and the next plan (2026-10-15):**
   - **main-v5 on the platform: 11/15** (main-v3 was 11/40). **No lock-outs**: the longest gap without a tribute is 135 rounds, against 200–1,000 for v3. Lock handling works as designed, in this order: 3 `unlock` hits, `placelock`, `tribute`.
   - **Losses:**
     - **corners** 284–1014 in 388 rounds, vs Vendetta, Stellar, Ryth, Varg, Willow. We led 214–0 at round 70, then scored only 70 gems in 318 rounds. 11 deaths, 9 of them fled-too-late, all while farming camp groups 14–19 (game3's corners loss died at groups 16–20).
     - **collision** 654–1008, vs Vendetta, Stellar, Ryth. Level at round 661 (654–652), then the enemy scored 334 in 80 rounds while we scored 0. 6 of 10 deaths were ganks while farming, two of them carrying 58 and 36 gems.
     - **packs** 896–1016 vs Vendetta, Stellar, Ryth (14 stuck events), and 732–1012 vs Cassi&Issac, Varg, Stellar (even until round 356; 18 stuck events).
   - **Patterns:**
     1. **3-champion maps are the weak spot**: v5 is 1/4 on packs and collision and 10/11 on the rest. Its trio there is Tavi, Stellar, Ryth, and the deck search was scored against our own v3-code bots, not meta trios.
     2. **Late-game collapse**: level past mid-game, then out-scaled. Our build is PvE (Jungle, then Monster), against PvP-heavy comps.
     3. **Fled too late** is still the top death cause: 9/11 on corners, 8/12 even in the elkring win. Strong PvP comps farm our side and we walk back into them.
     4. **Each enemy lock costs 3–6 turns** at the altar, a gank spot.
     5. **Stuck pathing on packs and collision**: 14–18 stuck events per game on a 31×31 map.
   - **Next steps, in order (none started):**
     1. **Meta opponents in the local pool.** Our code with real platform decks: Vendetta+Stellar+Ryth(+Varg+Willow) and Cassi+Varg+Stellar(+Ren+Tavi), optionally with hunter and locker behaviour. Then re-score main-v5. Earlier PvP experiments (disengage, danger memory) were neutral partly because nothing in the pool fights like these teams. Everything below needs this to be measured.
     2. **Re-pick the 3-champion trio** against the meta bots on packs, collision and expanse. Maybe reorder the deck so 3-champion maps get a fighting trio while 4–5-champion maps keep v5's team.
     3. **Late-game builds:** Durability emblem or Power after the first emblem (`build_variant` / the `builds` table in config.hpp), judged against the meta pool.
     4. **Leave before contact on contested camps** (`disengage_ratio`, `threat_radius`, `disengage_min_dist`, `danger_avoid` already exist and are off), re-tuned against a pool that punishes staying.
     5. **Packs and collision pathing:** diagnose the stuck events (telemetry `stuck group= engaged=`).
     6. **Smaller altar improvements:** batch or escort tributes, and prefer an unlocked altar when one is about as close.
     7. **Rows co-op rework** (item 8 below): v3 0/4, v5 1/1 but slow (1,084 rounds).
7g. **Game 13 and 7f steps 1–5 (2026-10-15):**
   - **Game 13:** main-v5 won all 5 matches (collision, elkring, lanes, packs, rows), against Varg+Stellar+Tavi and Cassi+Stellar+Varg+Tavi(+Ryth/Willow). **Platform total for v5: 16/20.**
   - **Step 1 done: meta opponents.**
     - `opp-meta1` = main-v5 code + the opp-hunter chase block + deck Vendetta, Stellar, Ryth, Varg, Willow.
     - `opp-meta2` = the same with Cassi&Issac, Stellar, Varg, Tavi, Ryth.
     - Both place locks (v5 code) and break them. They are **not yet in `pool_eval.POOL`**; pass them with `--pool`.
     - Meta pool used below: `--pool opp-meta1 opp-meta2 opp-hunter opp-locker main-v4 main-v5` (108 games per bot, ~20 s).
     - main-v5 vs meta1 13/18, **vs meta2 8/18**; main-v4 14/18 and 13/18. **expanse is lost 0/2 to both meta bots.** meta2 looks like the platform losses.
     - New tool `tools/pool_maps.py <bots> --opp <opps>`: per-map W/L, margin and deaths from finished pool games.
   - **Step 2 done: the 3-champion trio is kept.**
     - main-bot now has `cfg::deck3` (from `deck3_gen.hpp` if present, else the main deck), used when `cambc::draft::team_size() == 3`. Picks are not exclusive between teams, so a trio can be tested on its own.
     - Wins on packs, collision and expanse against the meta pool, out of 36:

       | Trio | Wins |
       |---|---|
       | Tavi, Stellar, Ryth (current) | **25** |
       | Varg, Stellar, Ryth | 24 (best on expanse and packs, but loses collision) |
       | Varg, Stellar, Tavi | 22 |
       | Ryth, Stellar, Varg | 21 |
       | Vendetta, Stellar, Ryth | 20 |

       Cassi+Varg+Stellar, Vendetta+Ryth+Varg and Vendetta+Varg+Stellar were worse on all maps. No change.
   - **Step 3 (partly done): late-game builds, the biggest gain so far.**
     - Gold income is only ~260 per champion per game (~8 shards), so the build is really "first emblem + 3 shards".
     - New `builds` 4–9 in config.hpp. `train_es.py` `build_variant` now spans 0–9.
     - Results on the meta pool (out of 108):

       | Variant | Build | Wins | Margin | Deaths |
       |---|---|---|---|---|
       | 0 (current) | Jungle str → Monster → Power | 67 | +183 | 9.1 |
       | 1 | Jungle → Power str → Monster | 65 | | |
       | 3 | Jungle hp → Power → Monster | 75 | | |
       | 4 | Jungle str → Durability hp → Power str | 79 | +271 | 7.1 |
       | 5 | Jungle → Power hp → Monster | 76 | | |
       | 6 | Durability hp → Jungle → Power | 74 | | |
       | 7 | all health | 78 | | 5.9 |
       | **8** | **Jungle str → Durability hp → Power hp** | **83** | **+334** | **6.4** |
       | 9 | Jungle hp → Durability hp → Power str | 74 | | |

     - Health shards also heal when bought on spawn, and Durability cuts incoming champion damage by 10%. Deaths fall by about 30%.
     - **Not adopted yet:** main-bot `params_gen.hpp` still has `build_variant = 0`.
     - **Next:** run the full pool, `python3 tools/pool_eval.py dev-b0 dev-b4 dev-b8 dev-b7` (`bots/dev-b<k>` = main-bot with that variant). If b8 holds up, set `p.build_variant = 8` in main-bot, re-check vs main-v5 on the meta pool, and freeze it as **main-v6**.
   - **Step 3 finished: adopted build 8 as `main-v6`.**
     - Full 14-opponent pool, out of 252:

       | Build | Wins | Margin | Deaths |
       |---|---|---|---|
       | b0 | 213 | +540 | 8.1 |
       | b4 | 219 | | 6.2 |
       | **b8** | **220** | **+575** | **5.2** |
       | b7 | 215 | | 4.7 |

     - On the meta pool, b8 scores 83/108 against b0's 67.
   - **Step 4 done: leave before contact, adopted as `main-v7`.** The `disengage` block in `fight_champions_inner`: leave while the nearest enemy is still at least `disengage_min_dist` away, if local ally HP is below `disengage_ratio` × enemy HP within `threat_radius`.
     - Meta pool, out of 108 (v6 = 83):

       | Setting | Wins |
       |---|---|
       | ratio 0.6 / 0.8 / 1.0 (min dist 4) | 85 / 83 / 82 |
       | **ratio 0.8, min dist 3 (g4)** | **90** |
       | ratio 0.8, radius 7, min dist 5 | 86 |
       | `danger_avoid` 30 / 90 | 81 / 84 |
       | flee_frac 0.7 | 83 |
       | **ratio 0.6, min dist 3 (h1)** | **89** |
       | ratio 1.0, min dist 3 | 78 |
       | ratio 0.8, min dist 2 | 81 |
       | ratio 0.8, min dist 3, radius 6 / 4 | 83 / 86 |
       | ratio 0.8, min dist 3, danger_avoid 90 | 85 |

     - Full pool + meta + v5 (17 opponents, out of 306): v6 261 (+531, 5.4 deaths), g4 263 (+495, 3.8), **h1 265 (+517, 4.1)**. Against meta1+meta2: h1 33/36, v6 27/36.
     - **Adopted h1 as `main-v7`.** Caveat: head-to-head, **v7 vs v6 is only 9/18**. The gain is against meta-style hunters, and it is modest elsewhere, so confirm it on the platform.
   - **Step 5 diagnosed, fix rejected.**
     - Telemetry games: `matches/v7-meta{1,2}-3p`.
     - 80 stuck events on packs, collision and expanse: 74 while walking, 6 engaged.
     - Most follow a tribute (38), bank (14), recall (15) or lock action within the previous 16 rounds. The 15-turn progress clock keeps running while banking, so most "stuck" events are false positives right after a bank trip.
     - Fix tried: `stuck_reset = 1` restarts the clock after any turn the check didn't run. **Worse:** 265 vs 274 out of 324, with v5 10/18 vs 15/18. The false stuck seems to act as a useful re-plan (target dropped, 30-round avoid) after banking, so the flag stays off. Real pathing jams are rare.
   - **Steps 6–7 skipped.**
     - A two-pass altar choice (unlocked first) would rarely trigger, because two altars are seldom in range at once.
     - The rows co-op rework is a large job.
   - **Next:**
     1. Submit main-v7 when the user approves, then collect platform games and compare with v5's 16/20.
     2. Add opp-meta1/2 to `POOL` (this breaks comparability with older pool scores, so re-score main-v5..v7).
     3. Maybe a short racing ES over the PvP parameters (`disengage_*`, `threat_radius`, `fight_ratio`, `flee_frac`, `build_variant`) with the meta bots as the hardest stage-1 opponents.
     4. Rebuild opp-meta bots from v7 code, since the pool should keep up with the platform.
8. **A stronger co-op protocol:** one rendezvous group per team (the lowest help-claimed id), with joiners committed until it is cleared. This is needed for rows-like maps.
9. **Calibrate the estimator:** compare `cleared` telemetry (`hp_lost` vs `pred`) and fit `sim_dmg_fudge` per camp type.
10. **Opponent pool:** partly done. `opp-locker` and `opp-hunter` exist, and every frozen `main-vN` is kept. Meta-deck bots `opp-meta1` and `opp-meta2` now exist (7g) but are not yet in `POOL`.

### Engineering rules
- Wrap each turn in try/catch, and check `can_*` before every action.
- Check `is_visible()` before any live getter on another unit.
- Snapshot objects (`ward`, `altar_lock`, `buff_collection`, `ability`) go stale. Re-query them each turn.
- Use the `_into` bitboard variants with scratch buffers so nothing is allocated in hot paths.
- Draw a debug overlay of goal lines and stand tiles in replays. It is the fastest way to catch micro bugs.
