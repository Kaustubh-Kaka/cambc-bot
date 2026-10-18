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

> **Current status (2026-10-18, ~22:30 UTC). Read this first.**
> - **Platform bot: `hybrid-v39`** (invisibleAgain **version 32**, ~21:50 UTC) = the sprint bot v38 + `kRetreatAdv` 0.5 + `kAssistAdv` 0.8 (arena self-play, 8u; scrims vs the top 8 40 -> 37/120, within noise, kept). Before it: **`hybrid-v38` = the sprint bot** (invisibleAgain **version 31**, 17:38 UTC) = hybrid2 with `kAgnosticMode` 2 (v32 on the 17 known layouts, agnostic on every other map; 8s). Before it, `hybrid-v37` (version 30, agnostic everywhere) lost its scrim test vs fresh v32 baselines 54 -> 35/135 on the known maps (tables matter there). Ladder rank 12.
> - **Sprint 2026-10-19: completely new maps, no new champion.** The agnostic mode (no map tables, feature rules, team fight on everywhere, kite 100) beats v32 103-57 on held-out generated maps (8r) and wins ~62% vs v32 / larp23 / fx2-meta on 160 generated maps, flat across map types (8s). Unseen-map sets: `maps_var/gen`, `genc` (development), `genb`, `gend`, `gene`, `genf`, `geng`, `genh` (held out; each used once or twice). Let's LARP: no new pulls before the team merge; judged only in scrims (8r).
> - **`bots/hybrid2` = hybrid-v32 + auto agnostic mode (`kAgnosticMode` 2) + switchable code, all off** (plays exactly as v32 on known maps): agnostic-mode sim `kAgnSim`, fog prior `kFogEngage` / `kSimFog` (8s), fight simulator `kFightSim` with `kSimOppModel` (1 top-10 tree, 2 local tree), `kSimAllyModel`, `kSimSearch` (1 max over continuations, 2 rollout with the top-team policy), `kSimCalib`, `kSimSkipMaps`, fitted dynamics `kSimEngageR` / `kSimMyBudget` / `kSimOtherBudget` / `kSimSpellCut` (8q); `kTargetScore` (v35), `kCasterRange4`, `kPokeStand`, `kFourStellar` + `kFourStellarMaps`, `kTeamShare` + `kTeamShareSkipMaps` (v34). **`bots/hybrid-v33`** = the simulator on (frozen research line, 8o).
> - **Direction (user):** structural work first, judged by paired scrims plus a **local head-to-head against the previous live bot** (opponents improve too: never call a version a regression from ranked records alone); parameter search allowed as one tool. v33 is the promising line.
> - **What 8p settled:** target score (v35) loses head-to-head 134/308 and scrims 58 -> 54/135; shared focus loses scrims (stampede farm collapses); caster range 4 loses locally; every simulator variant (learned enemy / ally models, search, rollout, calibration, retreat-only) is <= plain v33 locally (top-team enemy model: head-to-head 154/308 vs v33's 182); the simulator overstates exchanges 2-4x (calibration); top teams hold position 45% of contact rounds (we 32%); contest is our worst map (66 deaths a game vs the top 9, third clear r362 vs Fish r41).
> - **What 8q settled:** the simulator's dynamics stay as in v33. Its 3-round predictions match the actual 6-10 round outcome (the 8p "overstatement" used the wrong horizon); dynamics fitted to 3 rounds calibrate perfectly and lose head-to-head (vs v33: 140-144/308 against the control's 168). `tools/sim_calib.py` (dump / games / join / validate / eval, Python mirror `tools/sim_port.py`) measures any dynamics change offline in seconds.
> - **What 8r settled:** tables are worth ~25-30/308 on their own maps but nothing on new ones; as general rules, health-first build, cooldown window 4, fight build everywhere and team fight off do not help; kite 100 everywhere does (+43/600 development, +62/480 held out).
> - **What 8s settled:** the seed table (+35/374, best-of-40 seed selection) cannot carry over to new maps (fixed seeds do nothing there); no map type is weak, so segmenting by type has nothing to fix; kite / build-walk / penalty / draft variants all lose or tie; the simulator in agnostic mode is +52/3040 on unseen maps but runs out of fuel in crowded fights (3-10% of games): off; **terrain:** walls and sight rules barely change forecasts, the blind spot is enemies outside the state (2+ unseen within 8: our deaths 0.20 vs 0.08 predicted), predictable from local occlusion (`tools/sim_terrain.py`, fog prior); acting on it (`kFogEngage`, `kSimFog`) makes the bot cautious and loses locally: basis for after the merge.
> - **What 8t settled:** in arena brawls (`tools/arena.py`) champion value is additive (no counter-picks; C&I and Ren are weak brawlers) but brawl-strong lineups lose full games badly (farming decides); the current target choice beats every alternative; turn order helps brawls only; our engage / retreat rules beat brawling 156-44; fights cluster where the distance to the enemy spawn is ~0.45 of the separation (predictable on unseen maps, `tools/aggro.py`), but danger-aware placement loses (-13 to -33/800).
> - **What 8u settled:** `tools/arena.py fight` is the fast gate for fight-rule changes (self-play vs our rules + robustness vs brawl and the top-team tree, ~1 min per candidate); it found retreat 0.5 + assist 0.8 (arena z +4.0, full games +44/1016, scrims 40 -> 37/120) = hybrid-v39; the top-team tree as our policy loses badly; camp / group-attack switches give nothing; the mini-game with camps costs as much as a full game.
> - **Next steps (merge with Let's LARP): MERGE.md** holds the handover (lineage, every addition with switch / status / evidence, judging protocol, merge checklist) and the **roadmap (MERGE.md §9)**: (1) self-play for fight tactics in the arena (`tools/arena.py fight`): a fictitious-play opponent pool (Let's LARP's fight code, our frozen versions, per-team movement trees from replays), state-dependent engage / retreat / assist rules searched by successive halving, team tactics (initiator, shared focus variants, stun chains with turn order), the simulator as policy after its fuel fix, a learned fight value from arena rollouts (adopt only if it predicts platform fights); (2) self-play for camp clearing: a camp arena (one group type per map, our team only, 60-120 rounds), calibrating `plan_group`'s kill-time / damage estimate against it, camp micro (kite threshold, casts, stand tiles, aggro, captures), group structure (one rendezvous group, squads by features); (3) top-team replay study of how they avoid dying, draft-turn ward plan from the aggression map, safest altar for big bags. Older candidates (sim fuel-outs, fog prior vs real teams, longer forecast horizon) are folded into (1).
> - **Scrim batches vs the top 8 (since 2026-10-18 night; quota 50 groups/hour; submit the candidate first, then scrim it):** `replays/seed-top8-fight|mixed|rest.json` (ranks 1-8: Fish, Nyx, Mite, procless, Sneaky, hello, Univ, Pantheon; 24 groups = 120 games); v38 records `scrims-2026-10-19`, `19b`, `19c`, v39 `19d`, `19e`, `19f` (40 -> 37/120). Older: **Scrim batches vs the top 9** (ranks 1-9; one A/B = 27 groups, ~1 h of the 30/hour quota): fight `seed-fight.json` (swirl, fragment, eight, packs, elkring), mixed `seed-mixed.json` (pilgrimage, stampede, corners, collision, lanes), rest `seed-rest.json` (contest, interlock, monolith, rushbait_v2, expanse). v32 baselines: `18k`/`18l` (AlphaSlop dropped: 9-team copies, 8 and 24 of 45), `18o` (26/45), refreshed from `18v` on. Rerun: `scrim_ab.py run <record> --ver N`; only round-0 divergence marks a real opponent resubmission (a changed target choice moves the enemy's health first).
> - **Fast gate for fight rules (8u):** `tools/arena.py fight hyb-ar-real <cands> --opp hyb-ar-real --n 150` (self-play, ~1 min / 300 games) + robustness vs the brawler and the top-team tree; then the full-game judges below. **Local judge for fight changes:** head-to-head `farm_speed.py <cand> --opp hybrid-v32 --maps <14 contact maps> --variants 0-9` (parity 154/308, +-9) + `farm_speed.py hybrid2 <cand> --opp opp-larp23|opp-fx2-meta|opp-fx-caster --maps <14 contact maps> --variants 0-9` (308 games per opponent; Forge-family: a regression guard only) + `--variants 99-99` vs idle (race maps must stay identical). Quick loop: `--variants 0-1` vs larp23 (84 games, ~35 s; +-5 wins of noise). Analysis: `death_study.py --ver N --scrims <record>`, `econ.py`/`play_compare.py` (`--team` for any team), fresh summaries.
> - **New maps (sprint 2026-10-19):** `./cambc maps pull`, then `tools/new_maps.py --write --variants` (map ids + layout keys into harness.MAP_IDS / port_hybrid.MAP_KEYS, variants); unknown maps play with default rules. A 13th champion and more maps come with a later cambc version: robustness plan A-E (fail-safe kits/roles, feature rules instead of map tables, generated test maps, kit-feature draft, new-maps routine) is parked in memory `future-maps-champion`.
> - **Engine: cambc 2.2.5.** `bots/main-bot` (main-v22 + options) is the dead previous line.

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
     - Fix tried (code removed in the cleanup): `stuck_reset = 1` restarted the clock after any turn the check didn't run. **Worse:** 265 vs 274 out of 324, with v5 10/18 vs 15/18. The false stuck seems to act as a useful re-plan (target dropped, 30-round avoid) after banking, so the flag stays off. Real pathing jams are rare.
   - **Steps 6–7 skipped.**
     - A two-pass altar choice (unlocked first) would rarely trigger, because two altars are seldom in range at once.
     - The rows co-op rework is a large job.
   - **Next:**
     1. ✅ main-v7 submitted (platform version 3). Collect its games (game25+) and compare with v5's 16/20.
     2. Add opp-meta1/2 to `POOL` (this breaks comparability with older pool scores, so re-score main-v5..v7).
     3. Maybe a short racing ES over the PvP parameters (`disengage_*`, `threat_radius`, `fight_ratio`, `flee_frac`, `build_variant`) with the meta bots as the hardest stage-1 opponents.
     4. Rebuild opp-meta bots from v7 code, since the pool should keep up with the platform.
7h. **Learned leave/stay rule and PvP ES (2026-10-15):**
   - **Change 1: offline-fitted leave rule. Built, no gain over v7.**
     - New `Params` keys: `leave_mode` (0 off, 1 linear score, 2 random exploration), `leave_explore`, `leave_seed`, `leave_commit` (6 turns), and `leave_w[12]`.
     - `Bot::leave_decision`: at each decision point (an enemy enters `threat_radius`, or more enemies arrive), log a `ctx` line with 11 features ×1000 and the action. Leave for `leave_commit` turns if `w·f > 0`.
     - The features are: hp fraction, strength share (ally hp×dmg vs enemy), enemy count, ally count, nearest/r, bag/20, engaged on a camp, round/1000, turns to die, turns to kill, path to spawn.
     - `tools/leave_fit.py data` runs the exploration bots (`bots/dev-lx<seed>`) against 9 opponents and labels each decision with the next 25 rounds (gems picked up, death, bag lost). `fit` regresses R = gained − died×(lost + death_cost) on [f, a·f]. Because a was a coin flip, the a·f weights are the advantage of leaving. It also prints a CV check split by game.
     - **lx1** (the leave rule *replaced* disengage), 648 games, 34k decisions:
       - Offline the policy looked good: CV reward 6.8 vs always-stay 5.7 and always-leave 2.6. It leaves when carrying gems, when not engaged on a camp, early in the game, and when outnumbered.
       - **In real games it was worse:** dev-L0/20/40/80 scored 85–89/126 against main-v7's 98 (meta pool + v6), about v6 level.
     - **lx2** (the rule *added* to v7's disengage): the CV policy reward is no better than always-stay (7.9 vs 8.3 at death_cost 0, 5.3 vs 5.5 at 20, 2.8 vs 2.6 at 40). **v7's disengage rule already captures what this linear feature set can learn** from a 25-round local reward.
     - **Removed in the 2026-10-15 cleanup** (leave_mode code, tools/leave_fit.py and its data). Reconstruct it from main-v8's source or git history if needed. Possible fixes, if revisited: a reward that counts team outcome and kills, per-turn decisions, a non-linear model, ward-extended vision.
   - **Change 2: ES over the PvP parameters (done, no gain).**
     - `train_es.py --space pvp` searches 11 knobs, with defaults = v7: fight_ratio, flee_frac, retreat_frac, recall_frac, bag_cap, bank_detour, threat_radius, disengage_ratio, disengage_min_dist, join_radius, join_ratio. Every other key comes from main-bot's `params_gen.hpp` (`base_lines()`), so build 8 stays fixed.
     - Command: `python3 tools/train_es.py --tag es-pvp1 --space pvp --gens 15 --patience 5 --sigma 0.15 --race 3 --opponents opp-meta2 opp-meta1 main-v6 main-v5 opp-hunter opp-locker main-v4`. Log in `matches/es-pvp1.out`, results in `matches/es/es-pvp1/`.
     - **Result: not adopted.** It stopped at gen 6 on patience. Its best (0.965 vs v7's 0.933 on the training pool) has fight_ratio 0.31, flee_frac 0.77, retreat 0.19, recall 0.62, bag_cap 14, bank_detour 1, disengage_ratio 0.50, min_dist 4.
     - Full pool + meta + v5/v6 (out of 324): dev-pvp 276 (+480, 5.3 deaths) vs main-v7 274 (+490, 4.1), and 31 vs 33 against meta1+meta2. That is noise, with more deaths. **The PvP parameters are saturated around v7.** Further gains need new behaviour (score awareness, carrier hunting, wards), not re-tuning.
7i. **Per-map optimisation with generated map variants (2026-10-15):**
   - **Why:** the platform map pool is fixed (`cambc maps`), so a deck or parameter set only needs to work on its own map. Earlier draft work judged map-conditioned choices by leave-one-map-out CV, which is the wrong test for fixed maps. One (map, side, opponent) game is a single deterministic sample, so per-map tuning on originals alone would fit exact trajectories.
   - **Map variants:**
     - The engine wasm exports a full `MapBuilder_*` API: FromFileBytes, Add/Remove Wall/Bush/Hole/Altar, AddCamp, VerifyIntegrity, Encode. Edits are mirrored by the builder according to the map's symmetry. `GetCamp` takes a handle from `GetCampHandle(h, i)`.
     - `tools/map_variants.js` (node) applies about 4 random edits per variant (bush add/blob/remove, wall add/remove) at least 3 tiles from camps, altars and spawns, verified by the engine. `tools/map_variants.py --n 20` writes `maps_var/<map>/<map>-vNN.map26a` (deterministic from `--seed`, gitignored). `cambc run --map <path>` plays them.
     - **Check:** v7 vs opp-meta2, original vs 20 variants per map (win%, margin mean±sd). Means match the originals on every map: collision +768 / +811±110, corners +569 / +510±305, expanse +76 / +86±212, rows −72 / −22±182, and so on. Variants keep a map's character but give a spread of outcomes, so a variant-averaged score measures the map rather than one replay.
   - **Per-map table in the bot** (merged into main-bot; with no `map_table_gen.hpp` it plays identically to v7: 9/18, margin +0 mirror):
     - `mapcache::Cache::id()` is an FNV-1a hash of size, altars and camp tiles. It is identical across a map's variants and distinct across the 9 maps (ids in `tools/map_tune.py MAP_IDS`), and logged as `mapid` telemetry.
     - `cfg::P` is now a mutable `inline Params` initialised from `params_gen.hpp` (wrapped in `cfg::gen`). `cfg::select_map(id)` applies the `map_table_gen.hpp` entry (an override lambda) in `Bot::init`. The draft picks from the entry's deck (the first draft turn has 10× fuel for the map cache).
     - Unknown maps keep the generic params and deck, so a pool change can't break the bot.
   - **`tools/map_tune.py`** (numpy, conda env):
     - Runs one SepCMA per map in lockstep. Candidate k of every map is packed into one bot `bots/mt-<k>` via the map table, so a generation costs lam builds rather than lam × 9.
     - Space: deck (6 options, incl. the meta decks), build (8/4/7/0), bag_cap, bank_detour, coop_bonus, recall_frac, retreat_frac, fight_ratio, flee_frac, threat_radius, disengage_ratio. Defaults are read from main-bot `params_gen.hpp`.
     - Train: variants v00–v07 × opp-meta2, opp-meta1, main-v6 × 2 sides (48 games per candidate per map). Validation: variants v08–v15 plus the original × opp-meta2, opp-hunter, main-v5, opp-locker. A map's best is accepted only if its validation fitness beats the defaults by `--accept-delta` 0.03.
     - Output: `matches/maptune/<tag>/map_table_gen.hpp`, plus best.json.
     - **mt1 run:** 10 generations (stopped by the user on a plateau). About 14 min per generation: ~3,500 games at ~6 games/s on 8 cores. The earlier 50 games/s estimate was wrong.
       - Training best vs defaults: rows 0.55→1.13, expanse 0.59→1.03, collision 1.12→1.34, elkring 1.01→1.20, interlock 0.99→1.16, corners 1.12→1.34, packs 0.98→1.16, monolith 0.95→1.11, lanes 0.99→1.10.
       - These are the max over candidates on the same 48 games, so they are optimistic. Validation decides.
       - Resume: `--resume --gens N`. State backups: state-gen10.json and cache-gen10.json; the new version's game cache is games.json.
     - **mt1 validation** (held-out variants v08–v15 + original × opp-meta2, opp-hunter, main-v5, opp-locker; accept if > default + 0.03):

       | Map | Tuned | Default | Verdict | Main changes |
       |---|---|---|---|---|
       | rows | 1.01 | 0.39 | **accept** | meta2 deck, build 4, bag_cap 60, threat_radius 9 |
       | expanse | 0.97 | 0.53 | **accept** | Varg-first deck, flee 0.8 |
       | monolith | 1.13 | 0.97 | **accept** | |
       | interlock | 1.21 | 1.09 | **accept** | |
       | corners | 1.37 | 1.28 | **accept** | |
       | elkring | 1.29 | 1.21 | **accept** | |
       | collision | 1.36 | 1.36 | reject (tie) | |
       | packs | 1.06 | 1.15 | reject (worse) | |
       | lanes | 0.80 | 0.95 | reject (worse) | |

     - **main-v8 = main-v7 + mt1's map table (6 maps).** On the original maps, full pool + meta + v5/v6 (out of 324): **308 (+560, 4.0 deaths) vs main-v7's 274 (+490, 4.1).** Meta bots 36/36, v6 16/18, v5 18/18; head-to-head 11/18 vs v7. `mapid` telemetry confirms table=1 on exactly the 6 accepted maps. **Submitted as platform version 4.**
     - **Speed-ups added after mt1:**
       - Racing: stage 1 = `--race-variants 3` variants vs the first opponent for every candidate, and only the `--race-top 3` per map get the full 48 games. About 2.2× fewer games.
       - A per-game cache, so stage-1 and validation games are reused.
       - Per-map early stopping (`--patience 3`; a stopped map shows `*`).
       - Skipping identical rebuilds.
       - Sharding: disjoint `--maps` subsets per machine (or `--cand-prefix` on one machine), then `--tag X --merge A B`.
7j. **Harder pool, new behaviours, unused mechanics (2026-10-15):**
   - **Pool v2** (`pool_eval.py --set v2`, 216 games/bot): main-v5..v8, opp-locker, opp-hunter, opp-meta1..4, opp-k2, d-tsr.
     - `opp-meta3`/`opp-meta4` = main-v8 code (no map table) + hunting + the meta1/meta2 decks.
     - main-v8 187/216 (+396), main-v7 164. The v1 pool (v8 308/324) no longer separated bots.
     - `pool_eval` now shards: `--shard i/n` per machine, copy `matches/pool/<bot>/`, then `--report`.
     - **Always build before `--no-build`:** `cambc run` builds unbuilt bots on demand from 8 parallel games and corrupts them (seen: build failures, a bot scoring 11/216).
   - **New behaviours** (main-bot params, all default off; with all off main-bot plays exactly like v8):
     - `ward_mode`: ward up to 2 tiles toward the enemy spawn every `ward_every` turns (mapcache `enemy_field()`).
     - `hunt_bag`/`hunt_radius`/`hunt_hp`/`hunt_share`: chase visible carriers with a local strength edge; in-reach targets prefer carriers.
     - `endgame_bank`: tribute at once if score + bag ≥ 1000.
     - `endgame_guard`: relaxed fight/hunt limits against an enemy whose bag would win them the game.
   - **Results on pool v2** (main-v8 = 187, +396, 4.66 deaths):

     | Feature | Wins | Margin | Deaths |
     |---|---|---|---|
     | endgame_bank | 186 | | |
     | endgame_bank + guard | 186 | | |
     | hunt_bag 15 / 25 / 15 + share 0.45 | 179 / 178 / 178 | | |
     | **ward (every 2)** | **191** | +414 | 4.43 |
     | ward every 1 / every 4 | 188 / 189 | | |
     | ward + disengage_min_dist 4 | 194 | +391 | 4.74 |
     | ward + min dist 5, radius 7 | 191 | | |
     | ward + strict hunt (bag 30, share 0.7, r 4, hp 0.7) | 191 | | |
     | ward + endgame | 192 | +410 | |

     - Hunting costs more farming than the stolen bags return, at least against local bots, which carry small bags (bag_cap ~16).
     - The endgame features rarely trigger.
     - **Wards are a small, consistent gain** (all 7 variants ≥ 188), near noise level on their own. They are expected to matter more once allies share what they see (next).
   - **Unused mechanics** (agreed with the user: do 1–3):
     1. Shared-memory danger broadcast: vision isn't shared, and 3 of the 8 bytes are free on 5-champion maps.
     2. Tribute ignores damage (only a stun, death or a new lock cancels it), so tribute under fire when the channel (bag/10 turns) beats the threat.
     3. Aggro redirection onto enemies (wake an Elk or Monolith that an enemy is closest to).
     - Later: respawn blocking, `set_priority` (tank first), capture + 1-tick tribute (needs a camp next to an altar), bump scouting, tp_crystal / Home emblem escapes.
   - **Cleanup:** removed `danger_avoid`, `stuck_reset`, `leave_mode` and `tools/leave_fit.py` from main-bot (still in main-v5..v8); generated bots, `games/` directories, pool results of deleted bots, and the visualiser JS in `.cache/`. matches/ went from 2.1 GB to 80 MB, bots/ from 743 MB to 94 MB.
7k. **Danger broadcast, tribute under fire, aggro redirection; evolve.py (2026-10-15):**
   - **Features** (main-bot params, default off; with everything off main-bot plays exactly like v8):
     - `share_danger`: the nearest visible enemy outside their spawn goes into shared-memory bytes 6–7 as (x/2 + 1) << 10 | (y/2) << 4 | (2+ enemies) << 3 | (round & 7). The newest sighting wins, and the writer clears its own once the area is in view and empty. Camp groups within `danger_radius` of a fresh sighting (≤ `danger_fresh` rounds old, with ≥ `danger_min_enemies` enemies) get their score × `danger_penalty` (0 = skip). `danger_leave` abandons the current target if fewer than `danger_allies` allies are near.
     - `fire_tribute`: in the flee and disengage branches, tribute at an adjacent unlocked altar if HP > enemy damage per turn (within 4) × (ticks + 1) × `fire_margin`, and no stunner (Ryth, Prism, Tavi, Ren, Cassi, Marcella) is within 4 unless ticks ≤ `fire_stun_ticks`.
     - `aggro_redirect`: cast a range-4 damage or cc spell on a camp member (strength ≥ `aggro_min_str`) exactly 4 tiles away that has an enemy within 3 and no closer ally.
     - The enemy-spawn field is computed on the setup turn (peak fuel 81.7k vs v8's 78.6k).
     - **Bug fixed:** aggro read camps killed earlier the same turn, causing about 1,000 error-97 aborts in 36 games. It now uses the start-of-turn (tile, HP) snapshot.
   - **Trigger rates** (all on, 36 games): danger_leave about 30 per game, aggro 1.4 per game, fire_tribute 0.1 per game (2 of 3 banked).
   - **Screening, pool v2** (main-v8 = 187, ward = 191):

     | Variant | Wins |
     |---|---|
     | share_danger (hard skip, radius 6) | 182 |
     | + danger_leave | **144** |
     | ward + share | 179 |
     | ward + share + leave | **140** |
     | fire_tribute | 188 |
     | aggro_redirect | 188 |
     | ward + share + fire + aggro | 182 |

     After the rework (2+ enemies, score penalty): share (min 2, penalty 0.5, radius 4) 187; + ward 189; ward + share with penalty 0 and radius 5 187. **danger_leave as built is very harmful.** Hard-skipping near any sighting hurt; the reworked danger is neutral. Fire and aggro are neutral (rare).
   - **`tools/evolve.py`** (standard library only):
     - Island GA over 23 genes in 8 blocks (ward, danger, fire, aggro, endgame, hunt, pvp). Defaults = v8 behaviour; no map-table keys.
     - Each generation uses a fresh map variant per map (v00–v13 train range), racing (2 opponents first, top 40% get all 8 + the hall of fame), and a hall of fame of the last 2 winners as opponents.
     - Elitism 2, tournament 3, uniform crossover per block, mutation (Gaussian with a step shrinking 0.93× per generation, flips, choice swaps). `--algo cma` is the fallback.
     - Migration via `search/<run>/<island>/migrants.json` (tracked in git). Paired validation (v14–v19 + originals × pool v2 × sides; sign test on discordant pairs) shards through `search/<run>/validate/*.json`.
     - The candidate is the most frequent generation winner over the last 3 generations.
     - Smoke-tested: search, resume, migration import, best, export, 2-shard validate + report.
     - Instructions: README "Distributed parameter search". `maps_var/` is now committed (no node needed on Windows).

7l. **Full replay decoding: both teams' play (2026-10-15):**
   - `replay_decode.js --units` steps the engine timeline (ReplayNext, about 3 s per game; seeking per position is quadratic). At every round start it records each champion's position, HP, alive, bag, gold, channel (1 = recall, 2 = tribute), K/D/A and items/consumables, plus camp groups, wards and altar locks (`Game_API_GetAltarLocks`, 24-byte records). The struct layout comes from the visualiser bundle (`Nt`/`Jt`; documented in the decoder).
   - `tools/replay_units.py` turns that into per-side metrics (tributes and bag sizes, deaths and gems lost, ganked vs camp, locks, ward moves, recalls, the 250/500/750 rounds, contact, time in the enemy half, item builds), plus an us-vs-them aggregate split by result. Platform games know our side from the stdout name; `--version` filters.
   - **Validated** on 216 local games against stats.json: 9242/9250 per-champion fields exact (K/D/A, final bag, gold, consumables, gems tributed per champion). The misses are consumables bought on the final round and one same-round double tribute.
   - **First read of the 60 platform games (v3 and v5 only; no v7/v8 downloads yet):**
     - In our 33 losses we lose 300 gems per game on death (45 in wins), with 10 deaths per game against 5. 56 of those deaths carried bags of 40 or more (7,450 gems in total), mostly with 2 or more enemies within 4 tiles.
     - Opponents who beat us tribute bigger bags (mean 50, max 111) than we do (31–36).
     - Opponents build Durability-on-health on Ren, Ryth and Varg, and many re-place wards almost every round (we never do).
   - **Next, once the newer games download:** split by version and opponent, and build replica opponents from the patterns (pool v3).
7m. **A harder pool that keeps hardening (2026-10-15 night):**
   - **Replica opponents** (`tools/make_replicas.py` → `bots/opp-rep-*`, committed and then fixed): main-bot code with each archetype's deck, build (written as build 9 in its own config.hpp) and params, without the map table.
     - tank: Varg, Ryth, Ren, Tavi, Prism; Durability hp first; locks, bag 48, joins fights.
     - ward: Varg, Tavi, Ryth, Vendetta, Ren; Power hp first; ward every round, bag 60, hunts bags ≥ 25.
     - gank: Ryth, Vendetta, Stellar, Willow, Ren; hunts bags ≥ 10 within 8, bag 60.
     - farm (Stellar, Ryth, Cassi, small bags) was dropped: v8 beat it 18/18.
   - **Pool v3** = v2 minus saturated opponents (main-v5, opp-meta1/2, d-tsr) plus the 3 replicas: 11 opponents, 198 games. **Baseline: main-v8 154, main-v7 143** (paired: v8-only wins 31 vs 20, p = 0.16). Against the replicas: v8 11/10/16 of 18, v7 13/14/14.
   - **`--set ladder`** = core (locker, hunter, meta3/4, k2, replicas) + the 3 newest `main-vN` on disk, so each freeze joins automatically. **`--paired`** prints a sign test for candidate vs incumbent. Opponents every bot beats 18/18 are flagged as saturated, to drop from the next pool version.
   - **Refresh loop:** new platform downloads → `replay_units.py` → a new archetype spec (new name, e.g. opp-rep-tank2) → add it if the latest bot fails to beat it about 16/18 or more.
   - evolve.py's ev1 still uses the v2 opponents. Future runs should add opp-rep-tank and opp-rep-ward to its opponent list.
7n. **Champion specials and shopping gaps** (dash, Willow heal and Marcella done in `bots/dev-abil`, Tavi shop-anywhere in v10, draft fuel → map plan in `bots/dev-pre`; see 7r. Still open: builds per champion type) (found 2026-10-15; needs main-bot edits, so after ev1):
   - **Dash never cast** (Issac, Vesper Vale, Vendetta, Ren slot "dash 2"): `cast_best` has no dash case. Uses: escape when fleeing or disengaging, closing distance on a fleeing carrier, travel when not in combat.
   - **Tavi's shop-anywhere passive unused:** `shop()` only runs on spawn or while dead. Tavi should buy a shard whenever gold ≥ 30, wherever it is.
   - **Willow's heal** isn't implemented in main-bot (main-dev has an unmerged version). Low priority while Willow isn't in our deck.
   - **Marcella's stun immunity** is ignored in fight evaluation.
   - **One build for every champion:** casters (Stellar, Prism, Cassi, Tavi) deal damage from focus, yet we buy them strength. Platform winners buy Jungle *focus* for Stellar and Durability *health* first for Ren/Ryth/Varg. Plan: a build per champion type, searchable per role. Treasure (+20% gold) and Home (3-tick recall) are never considered.
   - **Use the draft's spare fuel:** the first draft turn has 1M fuel and we use only about 150–200k (map cache, map id, deck, feature log). Draft memory (1,024 bytes, readable by champions in the match) holds only "main-bot v1". Plan: write a one-byte path-distance table there (group↔group, group→altar, group→our spawn: about 440 bytes for 20 groups, 960 for 30). Champions then target with real path distances from round 1, instead of Chebyshev lower bounds until `warm()` has built each group's field (one per turn). Optional: a precomputed opening claim per champion. Expected gain is small (first 20–40 rounds); about 1–2 h of work.
7o. **ev1 result and main-v9 (2026-10-16):**
   - ev1 ran 15 generations, Mac island only (the Windows island never started). The 14 distinct generation winners (g1–g15) were each evaluated on all 15 opponents (pool v3 + main-v5, opp-meta1/2, d-tsr; 270 games, paired with main-v8 = 224). **Every one scored 231–236; none was significant alone** (best: g5 236, p = 0.09; g10 236, p = 0.10).
   - Unseen maps (v14–v16 + originals, pool v3 opponents, 792 paired games each): g5 632 vs v8 612 (94/74 discordant, p = 0.14); g6 628 vs 612 (p = 0.27).
   - ev1's own pick rule ("most frequent winner over the last 3 generations") chose weak candidates (g9 = 156/198 on pool v3). Rank by an independent evaluation instead.
   - **Shared core = consensus genome** (`search/evc/cons.json`): ward_mode, endgame_bank, hunt_bag 21 (share 0.58, hp 0.60, radius 5), disengage_min_dist 2. It equals g13 with the inactive genes reset, and plays identically to it. 234/270, paired 26/16 vs v8 (p = 0.16). Against the replicas: tank 15/18 (v8 11), ward 10/18 (v8 10).
   - **main-v9 = main-bot with that genome, submitted as platform version 5 on the user's call before the large validation.** Pending: `evolve.py validate --run evc --genome search/evc/cons.json --train-variants 0 --val-variants 20` against the 15 opponents (about 11k games; shardable).
   - **Platform risk to watch:** carrier hunting adds fights, and our platform losses come from big-bag deaths. Compare v9's deaths and gems lost with v8's using `replay_units.py --version v9`, and revert to v8 if big-bag deaths rise.
   - Weak spot unchanged: opp-rep-ward (7–11/18 for every candidate).
7p. **Per-map search round 2, mt2 (2026-10-16; superseded by mt3 in 7q after the map pool update, stopped after gen 1):** `map_tune.py` on top of main-v9 (each map starts from and is compared with v9's generic settings).
   - Decks: added 4 platform decks (Varg+Tavi+Ryth and Vendetta+Stellar+Ryth trios for the 3-champion maps, plus the tank and ward replica decks). Builds: added 6 (Durability hp first).
   - Opponents: train against opp-rep-ward (the racing opponent), opp-rep-tank and main-v8; validate against opp-meta4, opp-rep-gank, opp-hunter, opp-locker and main-v7.
   - Shards: mt2a (collision, corners, elkring, expanse, packs) on the Mac, log `matches/mt2a.out`; mt2b (interlock, lanes, monolith, rows) on Windows or on the Mac afterwards. Merge: `--tag mt2 --merge mt2a mt2b`.
   - **After:** build the table per map: the mt2 entry if accepted, else the current mt1 entry. Then validate the whole bot against main-v9 (pool v3 --paired plus unseen variants) before freezing v10.
   - Don't edit bots/main-bot/src while it runs.
7q. **Map pool update (2026-10-16): 17 maps, main-v10:**
   - `./cambc maps pull` added ambush (100×100), contest, eight, fragment, pilgrimage, rushbait-v2, stampede and swirl. Their variants are in maps_var (20 each) and their ids in map_tune `MAP_IDS`.
   - **Bug: on contest and stampede, v8/v9 scored 0 and stood at spawn for 2000 rounds.** Those maps have gold-only camps plus 1–2 huge gem objectives (contest: 2 monoliths, 200 gems each; stampede: a 6-elk + 6-gem-cluster group, 360 gems). gold_weight = 0 made gold camps worthless, the objectives were never safe solo, and a team that never takes damage never goes home to shop.
   - **Fixes (main-v10):**
     - Third target pass: on gem-scarce maps only (fewer than `gold_scarce_frac` = 40% of groups carry gems: stampede 8%, contest 14%, pilgrimage 22%; every other map is 67% or more), gold camps score `gold_floor` = 0.05 × gold as a last resort.
     - Pass 1 (help request) only targets gem objectives. For big ones (a monolith group or 200+ gems), requester and joiners assume the whole team (`team_n`) rather than the allies in sight.
     - `shop_trip_gold` = 300: with an empty bag, go home to shop.
     - `shop_anywhere` = 1: shop() every turn, which lets Tavi's passive buy away from spawn (TODO 7n item).
   - **Ablation** (old 9 maps, pool v3, 198 games; v9 = 168): all changes 157, no gold floor 164, no trips 157, no shop-anywhere 151, no whole-team help 157. An always-on gold floor cost rows 5 wins (idle champions farmed gold instead of answering help calls), hence the gem-scarce gate.
   - **Result, pool v3 on 17 maps (374 games):** v10 304 vs v9 292 (paired 43/31, p = 0.20). Old maps 164 vs 168 (12/16, noise); new maps 140 vs 124, with contest and stampede 22 vs 11 each (1000–0 wins around round 1100). Safety: no faults; worst turn 99.0k on ambush.
   - **TODO, ambush fuel:** round 2 = target choice (18–34k) + the first 100×100 camp field (52k) = 99.0k, which v9 also hits. A guard that waits when the field won't fit cut the peak to 88.6k but dropped ambush from 15 to 7–8 of 22 for unclear reasons, so it was reverted. Investigate (likely: build the first target's field on the 2× setup turn instead).
   - **Per-map search mt3** on v10 with all 17 maps: shard mt3a (ambush, collision, contest, corners, eight, elkring, expanse, fragment) on the Mac, log `matches/mt3a.out`; shard mt3b (interlock, lanes, monolith, packs, pilgrimage, rows, rushbait-v2, stampede, swirl) on Windows. Merge with `--tag mt3 --merge mt3a mt3b`.
7r. **Abilities, map plan, engine 2.2.2, platform match groups (2026-10-16):**
   - **`bots/dev-abil`** (= v10 + abilities; all switchable params):
     - `dash_escape`/`dash_chase`/`dash_travel` (+ `dash_travel_min` 6): `dash_by()` lands on the free tile within 2 that minimises a score (spawn field, distance to prey, group/altar field), tries up to 3 landings (a wall on the path throws).
     - `heal_allies`: Willow heals the most injured ally in range when ≥ 70% of the heal lands (ported from main-dev).
     - Marcella: `stun_str()` gives no stun value against an enemy Marcella; our Marcella ignores stunners in fire_tribute.
     - A/B (engine 2.1.6, pool v3 17 maps, 374 games, same deck in both; no map table): Varg/Tavi/Ryth/Vendetta/Ren 265 vs 263 (neutral); Vendetta/Stellar/Ryth/Marcella/Willow **273 vs 213 (79/19, p < 0.001)**; Cassi&Issac/Vesper/Varg/Tavi/Ryth 258 vs 241 (p = 0.08). Our default deck has none of these champions, so this matters for deck search and replicas.
   - **`bots/dev-pre`** (= dev-abil + map plan, `plan.hpp`):
     - The draft computes the plan and passes ~160 bytes through draft memory: "PM1", groups, ward spots, opening per champion_type, per group (da, de, dalt).
     - **Draft memory can't be written after `pick()` in the same turn.** First draft turn (1M): pick, then the static part (leaves ≥ 698k fuel on every map). Later turns: decide the pick, compute the opening if it completes the team (leaves ≥ 52k of 100k), submit, then pick.
     - Ward spots = gems-weighted overlap of the enemy's shortest paths (down their spawn field) into our-side gem groups, 3–10 steps out, spaced > ward vision radius.
     - Opening = greedy assignment from base stats (`cambc::champion(type).base_stats()`), with pairs for groups no one clears solo.
     - Champion params: `plan_opening`, `plan_table` (draft distances at spawn before fields exist), `contest_penalty`/`contest_margin`, `ward_mode` 2.
     - A/B vs dev-abil (302/374, engine 2.1.6): plan 307ish (32/27), + ward spots 311 (35/26), + contest 0.3 **315 (38/25, p = 0.13)**.
   - **mt3a** (old engine, v10 code): accepted eight, elkring, expanse; rejected ambush, collision, contest, corners, fragment on validation.
   - **Engine 2.2.2** (CLAUDE.md "Engine version"): `--release`, binary stats unless `--json` (new schema → `harness.load_stats`), replay format v2 (engine wasm v0_0_2), run-batch per-row statistics, and new platform commands (`ladder`, `matches list/show/download/summary`, `match-groups create/quota/show/download`; all need `cambc login`). The platform also edited the terrain of collision, corners, expanse, interlock, lanes and packs (ids unchanged; variants regenerated). Smoke test on 2.2.2 release: v10 beats v9 21/34, no faults, ambush worst turn 99.0k.
   - **Platform match groups** (`replays/real/newformat`, 4 groups × 5 games, all v10): 12–8 (5a4c 3–2, da3b 4–1, e5a6 1–4, fd50 4–1).
     - Pilgrimage 0/3. Losses: we get 1.6 kills/game (7.3 in wins); opponents die 2.9 times.
     - Opponent builds are mostly Power shards.
     - Ambush: our 3rd champion used exactly 100000 fuel on round 2 (out of fuel).
     - Our stdout now includes the draft's lines. Decoded with `replay_units.py` using the v0_0_2 engine (`replay_stats.CAMBC` pointed at 2.2.2).
7s. **cambc 2.2.2 tooling, platform pipeline, main-v11 (2026-10-16 night):**
   - **Tooling:**
     - `run-batch --release --jobs 8` is no faster than per-game `run` (14.9 vs 14.6 s for 34 games); the harness keeps per-game runs. More than 8 jobs doesn't help.
     - cambc 2.2.2 bug: a bot's first `--release` build fails ("CMake did not generate compile_commands.json") until it has had one debug build; `harness.build` does the debug build when `.cambc/build` is missing.
     - `tools/stats_events.py`: per-team profile from the 2.2 statistics events (tributes with gems, deaths with cause and position, gem drops, fuel exhaustion, wards, camp clears, buys, emblems, locks). Same schema for local stats.json and platform summaries.
     - `tools/platform_pull.py` (pull/report), `tools/platform_maps.py` (per-map strategy, lost games), `tools/heldout.py` (paired comparison on held-out map variants), `sh tools/status.sh` (progress of background jobs).
   - **Platform findings** (64 summaries, mostly v10; mirrored camp-group ids per side):
     - Losses (us/them): gems per tribute rows 44/84, ambush 51/84, expanse 29/66, interlock 32/68; camps cleared ambush 7/23, contest 24/80; gold 1.3–2.5× ours; first emblem earlier. We valued gold at 0 except on gem-scarce maps (`gold_weight` 0), so gold-only camps were never targets.
     - Ambush: we cycle two gem camps; our champions died re-channelling recall while hit from bushes (reproduced locally on v10). The round-2 fuel-out is harmless: guarding it (move_towards when the field doesn't fit) dropped ambush 16 → 10/22, as the 7q guard did.
     - contest 1/15: score 0, ~50 deaths a game.
   - **Builds:** `champ::focus_main()` compares Strength vs Focus damage per shard from growth values and the kit; `stat_retarget` turns *_of_strength items into *_of_focus for Focus champions (Stellar, Cassi). Builds 10–13 (damage first); `build_force` overrides the map table. Pool v3 (vs 299): b12 (Jungle → Power main stat → Durability health) 312, r8 303, b13 303; damage-first b10/b11/b2 248–257 (local opponents punish them); b10 without retarget 222 vs 257 with.
   - **Feature A/B on dev-v11** (= wip-pre + ward_mode 2 + contest 0.3 + recall fix; 293/374, vs wip-abil 299, neutral on 2.2.2): b12 312 (37/18, p = 0.014), safe-bag 70 309 (p = 0.06), safe-bag 40 308, retarget only 308, gold 0.1 303 (fewer deaths), threat bank 20 301, gold 0.5/0.25 301/297.
   - **Combinations:** b12 + safe 70: 301; **+ gold 0.1: 320 (44/17, p = 0.001)** = main-v11; + threat bank: 312; with safe 40: 316.
   - **main-v11 validation** (see status block): beats main-v10 on pool v3 (p = 0.03) and on held-out variants (p < 0.001).
7t. **v11 on the platform, team shape, turn order, pairing (2026-10-16/17):**
   - main-v11 submitted as platform version 7. Its first 30 games (all `ver=11` in our stdout): 18–12.
   - **Rematch vs No_thing_is_...:** pilgrimage v10 → v11: first tribute r211 → r79, gems/tribute 33 → 69, gold 1575 → 3625 (opponent 3940); lost 824–1006 instead of 460–1020. Swirl 812–1020, even gold, their first emblem r58 vs our r128.
   - **contest correction:** v11 already targets only gold camps there (the 200-gem centre never passes the clear estimate), so `scarce_gold_weight` (bots/dev-v12) changed nothing (0 discordant games); dropped. contest is decided by fights (v11 mirror: 47 vs 16 deaths).
   - **`tools/team_shape.py`** (replays): cohesion (ally within 4) us 0.27–0.28 vs them 0.47–0.48 in losses and wins; group size 1.4 vs 1.8; enemy-half time 17–19% vs 10–14%, of it idle (no gem/gold/kill gain in 15 rounds, no enemy near) 9–10% vs 4–6% (swirl ~30%, rows loss 21%, ambush 12–15%). Idle time is mostly under a `goal` (walking to a camp).
   - **Goal outcomes (our stdout):** 788 targets cleared vs 1529 abandoned (goal→goal 405, bank 315, recall 305, disengage 269, stuck 132, death 83); median ~15 rounds walked before switching.
   - **Roles (summaries, v10 losses):** opponents' Ren/Vendetta 8–12k champion damage and 4–8 kills a game; their Stellar 0 champion damage (pure farmer). On v11 the split is less pronounced.
   - **API doc update (BotAPICpp.md, user):** no new API, a fuller reference of SDK 2.2.2; GameRules.md unchanged. Unused so far: `set_priority` (higher acts first within a team, from the next round), `cancel_recall`/`cancel_submit`, camp `is_asleep`/`is_awake`.
   - **bots/dev-v13** (= main-v11 + `buddy`, `prio_mode`), pool v3 vs base 320: `prio_mode` 3 (lowest-HP champion near an enemy acts first) 323, 2 318, 1 310; `buddy` 1 (Cassi follows Issac) 318; `buddy` 2 (all pairs follow) **255**. Forced C&I deck (cassi_and_issac stellar varg tavi ryth, no map table) **324**, + buddy 1 309, + buddy 2 254.
   - `tools/heldout.py` got `--maps` and `--originals`. map_tune now searches `build_force` (builds 12, 8, 4, 13, 10, 7), `bag_cap_safe`, `gold_weight`, and trains against main-v10 (mt5a/b on main-v11, paused after gen 2).
7u. **Cleanup (2026-10-17):** removed main-v1..v5, main-dev, the pool v1/v2-only opponents, wip-abil/wip-pre, the draft-model tools (roster_*, round2_decks, fit_draft, draft_ml, draft_lomo, matches/roster) and the legacy platform tools (platform_games, deaths); dead bot code (`champ::simulate`, draft `log_map_features`) removed from main-bot (34-game check vs main-v11: identical games). `harness.play` stores `stats.json.gz` (1.3 MB → 75 KB; matches/ had grown to 28 GB) and readers use `harness.find_stats`. pool_eval defaults to v3; evolve's opponents now come from pool v3. `tools/variant.py` makes candidates.
7v. **One replay store (2026-10-17):** every platform game (pulled, website downloads, the v10 match groups, the legacy v3/v5 downloads) is now `replays/platform/<matchId>/` with meta.json (list row + `ver` from our stdout or the legacy classification, `side`, `source`), replay, our stdout/fuel, summary.json.gz and the units.json cache: 1073 games (118 replays, 147 summaries; ver 3: 40, 5: 20, 10: 28 logged, 11: 30). Raw zips moved to `replays/archive/`; `replays/real/` (older log entries refer to it) is gone. `platform_pull.py import` takes website zips; our team is recognised by id or name (`OUR_IDS`, `OUR_NAMES`).
7w. **Trip fixes (2026-10-17):** `tools/trip_stats.py` (a `goal` starts a trip; cleared / drop / stuck / disengage / hunt / death end it). v11 on the platform: 44% of trips cleared, 1079 rounds/game lost on the rest; locally main-v11 35% and 1707.
   - **Bugs found:** (1) `fight_camp` read a group's state only with *all* spawn tiles visible and after walking onto them (the API needs one tile); (2) teammates never learned a group was emptied; (3) stuck detection compared the first turn's Chebyshev bound with later path distances (stuck 17 rounds in), never reset its timer for a new trip on a former target (stuck 1 round in), and ran its timer during bank/recall/heal detours (225 of 290 stuck calls); (4) `recall()` while stunned threw ("cannot act", ~1/game in v11) and lost the turn.
   - **Fixes:** `state_peek` (state with one tile in view), `share_empty` (bytes 6-7 = latest respawning group; the unused `share_danger` and its genes removed), stuck timer only on turns spent on the target, recall guarded, `drop` telemetry (why = empty / shared / retarget).
   - Pool v3 vs main-v11 (320, +363): cleanup only 317 (4/7 discordant), peek 317, share 324 (+495), **peek+share 324 (+506)**: adopted in main-bot with the stuck and recall fixes (smoke: errors 27 → 0, stuck 13 → 4/game, cleared 35 → 39%).
   - **main-v12** = main-bot at this point (`bot_version` 12), submitted as invisibleAgain version 1 for a fresh replay feed (pool v3 of this exact build pending in round 2).
   - New switchable options (TODO 1-3, off): `contest_slope` (sliding contest penalty by depth into the enemy half), `altar_weight` (plan `dalt` in the trip cost), `retarget_gain`/`retarget_every` (re-score while walking), `cluster_bonus`/`cluster_radius` (groups near teammates' claims), `roles` + `lead_*`/`farm_*` multipliers (melee lead: fight_ratio, contest penalty; ranged farm, no hunting).
7x. **Pool rounds 2-3, v12 on the platform (2026-10-17):**
   - **Round 2** (pool v3; main-v12 = main-bot then 334 vs main-v11 320): re-score while walking `retarget_gain` 1.5 **345** (vs v11 33/8 discordant, p < 0.001: adopted), sliding contest 336, altar weight 331, prio_mode 3 330, contest 0.6 326, cluster bonus 324, no table 322, C&I deck 320, roles (fight/contest multipliers) **314**.
   - **Squads** (`squad`, `squad_radius`, `squad_join`: leaders = strongest melee, members farm around the leader's claimed group): stacking members on the leader's group 12/34 in smoke (one group's gems shared by 3), a hard zone 14/34 (`drop:shared` 30/game, `drop:zone` 15), a soft stable zone (zone first, else anywhere; drop only on a 2x-radius move) neutral: round 3 sq8 340 / sq12 328 vs main-bot 345. Cohesion only 0.34 -> 0.38-0.40 (platform winners 0.5-0.75). Also round 3: `fight_local` 0.7 344, `tribute_guard` 337, C&I in deck3 341. **Pool v3 is saturated** (main-bot 92%; opp-k2 always beaten): it guards against regressions but cannot steer any more.
   - **v12 on the platform: 40 games (invisibleAgain v1), 25-15.** Losses are farming failures, not fights: farm rate (gems per 100 alive champion-rounds) us/them 24.6/36.8 in losses, 42.5/22.7 in wins; dead share equal (7%/8%).
     - **ambush:** groups 5 and 7 are walled off (path distance unreachable from both spawns) but were picked first (Chebyshev distance before the field exists): 17 idle rounds, stuck, the other one, ... 0 gems by round 150 in all 6 games. Only ambush has such groups (probe over 17 maps).
     - **rows 0/4:** opponents solo the 66-gem groups (first at r31); we clear them in 2-3s (22-33 gems each) and the stale rows table entry recalls below 90% HP (17-31 recalls/game).
     - **Clear estimate too pessimistic:** solo clears take a median 64% of the predicted damage (9% exceed it; n = 1089); co-op: the nearest champion tanks (others 9%, tank p90 2.2x).
     - **Map ids:** the platform's edit of collision/corners/expanse/interlock changed their ids (now 3587876291, 465933332, 58553523, 545614139); `harness.MAP_IDS` fixed (+ `OLD_MAP_IDS`), the dead table entries removed. Local maps were already current.
     - contest losses: chaos (287 goals, 71 disengages, 39 deaths) and the 200-gem centre lost twice. vs C&I teams 18-12, others 7-3.
   - `replays/inbox/` + `platform_pull.py import`: offline import of website zips (meta from replay + stdout, duplicates skipped).
7y. **main-v13 (invisibleAgain version 2, 2026-10-17):** main-bot = v12 + stuck-detection fixes, recall guard (7w), `retarget_gain` 1.5 (7x), unreachable camp groups skipped in scoring and in the draft opening (ambush 5/7), enemies inside their own spawn ignored and no disengage/flee on our spawn (rushbait-v2: Prism idle 776 rounds in v12), dead table entries removed. Pool v3 345 (v12 code 334); head-to-head vs main-v12 22/34; submitted at the user's request before the pool v4 round finished (candidates still open: `sim_dmg_fudge` 0.8/0.95, rows entry deck-only, no hunting, no shop trips). Pool v4 = rep2 replicas from main-v12 code (make_replicas --prefix rep2) + main-v11/v12 + the v3 opponents that still take games.
7z. **Pool v4, v14 candidate, scrims (2026-10-17):**
   - **Pool v4** (9 harder opponents, 306 games/bot) separates what v3 cannot: main-v13 code vs main-v12 **50/21 discordant (p = 0.001)**, 236 vs 207 (v3: 339 vs 334).
   - Round 5 (v4, vs main-bot = v13): `sim_dmg_fudge` 0.95 243 / 0.8 242, no hunting 240, rows deck-only 236 (2/2), no shop trips 231 (8/13): calibration, no hunting and rows deck-only adopted, shop trips kept.
   - **Re-pick fix:** re-scoring while walking compared the target's path distance with other groups' Chebyshev bound (shorter), so champions switched toward unwarmed groups (36 re-picks/game in v13's platform games); now only groups with a field are candidates (30 -> 27/game). A higher threshold (`retarget_gain` 2.0) is significantly worse (21/40 vs 1.5): the re-picks pay.
   - Round 6 (v4 vs main-v13 236): re-pick fix 239, + calibration/no hunting/rows deck-only (`c2`) 245, + **deck3 = C&I, Stellar, Ryth (`c3`) 247 (38/27, p = 0.22)**: merged into main-bot as the v14 candidate. deck3 C&I is platform-motivated (v12 on 3-champion maps: 4-1 with equal bodies, 5-4 when the opponent had one more; v13 lost packs to Varg+Stellar+C&I).
   - **v13 on the platform: 7-2** (losses interlock, packs: slow starts 110 vs 242 gems by r150, dead 27% vs 16%, one body fewer). Server errors left two matches unfinished; `.camstat` files (website statistics) are converted through `cambc matches summary <id> --json` by `platform_pull.py import`.
   - **Scrims** (`cambc match-groups create`, 2026-10-17): v13 vs the top 5 (Intercontinental Fish, Mite, Sneaky Bush Campers, Univardisty of Shingtonwash, procless) on rows, pilgrimage, expanse, packs, interlock; group ids in replays/scrims-2026-10-17.json. v14 is held back until they finish (a submission mid-scrims would mix versions).
8a. **main-v14, scrims, trips home (2026-10-17):**
   - **main-v14 = invisibleAgain version 3** (v13 + re-pick fix, `sim_dmg_fudge` 0.95, no hunting, rows deck-only, deck3 C&I/Stellar/Ryth; pool v4 247 vs v13 236).
   - **Scrims vs the top 5 (v13): 2-23** (won pilgrimage vs Mite and procless). Their drafts: C&I 24/25, Stellar 24/25 (+ Varg/Ren). Rows: they solo the 3-wolf lane groups (61 gems/pickup, 845 gems by r300) while we stall at 132 after r100 (help calls, lanes blocked by live camps of the group in front); bags 44-81 vs our 24-43; on packs/interlock/pilgrimage we die ~8x a game vs their 1-2: 52/123 deaths with one enemy in view, 46 while disengaging/fleeing (dashers catch runners). Cohesion 0.4-0.7 vs 0.1-0.4.
   - **Round 7-9 (pool v4 vs v14 247):** `fight_local` 0.7 neutral (35/35), soft squads 25/35, both **27/46 (p = 0.03)**; `pack_discount` 0.5 241 / 0.7 244, `bag_cap` 40 243, `stand_ratio` 0.7 243, meta deck C&I/Stellar/Varg/Ren/Ryth **233 (14/28, p = 0.04; deaths 4.5 -> 7.5)**, C&I/Stellar/Varg/Ryth/Tavi 242; lane rule `skip_behind` 8/34 smoke (too broad); `shop_merge` 244 (4/7, kept in main-bot), `recall_safe` 0.5 237.
   - **Trips home:** 89% of v14's recalls are low-HP recalls right after a clear (clears are accepted down to 5% HP, the recall fires below 68.5%): about one camp per trip. Lowering `recall_frac` cuts trips but raises deaths (0.3: 15.7 recalls, 10.9 deaths, 6/34). Our time at spawn equals the opponents' (6% vs 4-8%). The lever is HP lost per clear and per duel (camps reach 3 = our ranged attack range; only a tank in front saves HP): tank-first co-op, pairs, duel micro (plan B).
8b. **Engine 2.2.4, cleanup (2026-10-17):** the platform moved to cambc 2.2.4 (replay format 3; 2.2.2 cannot read it, 2.2.4 cannot read format 2): repo upgraded (old binary `cambc-2.2.2`), `replay_stats.wasm_for` picks the engine per replay format; v14 vs v13 gives 34/34 identical games on both engines, so earlier pool results stand. main-bot: options that lost or did nothing removed (buddy, prio_mode, roles, cluster bonus, squads, fight_local, stand_ratio, tribute_guard, skip_behind, recall_safe, altar_weight, contest_slope; bot.cpp 1351 -> 1148 lines; 34/34 games identical to before). Pool v4 is now `pool_eval`'s default; heldout/map_tune default to rep2 opponents; `tools/econ.py` (both teams' economy and survival from replays) added; opp-rep2-gank/-pack removed; matches/ 2.1 GB -> 0.3 GB.
8c. **v14 platform analysis, scrims, main-v15 (2026-10-17, late):**
   - **Data:** 5 ranked matches (v14: 4-1, 4-1, 1-4, 2-3, 3-2) + 50 scrim games. New tool `tools/death_study.py` (every death of ours: killer, activity in the 12 rounds before, first contact HP/numbers, gems lost); `econ.py`/`death_study.py --scrims <file>`; `platform_pull import` labels scrim games (source, opponent name) from `replays/scrims-*.json`.
   - **Camp deaths with no enemy** (excluding contest): v12 0.40/game, v13 0.46, **v14 0.86** (median predicted damage 34% -> 65% of HP): v14's `sim_dmg_fudge` 0.95 picks long solo clears (Varg: pred 742/1000 HP, 33 turns, dies retreating inside camp range). Pool v4: fudge 1.2 244, 1.08 246, `retreat_frac` 0.25 240 vs v14 247 (all neutral) -> **fudge back to 1.2** on platform evidence.
   - **Rows:** help calls snowball (joiners set the help bit): the whole team clears one 3-wolf group at a time, 22 gems each; top teams solo them (61/pickup, 845 by r300 vs 462). `party_max` 2 230 / 3 238, `coop_bonus` 1.0 245 (pool v4, vs 247): rejected locally.
   - **Recall bursts:** recall started 1-2 rounds after an enemy left vision. `recall_quiet` 3 229 / 6 234: rejected locally.
   - **Contest:** never targeted a gem group in 1507 rounds (pass 0 always finds a solo-safe gold camp, so the monolith help call never goes out). `big_rally` (gem-scarce maps: monolith rated as a team clear in pass 0; engage only with min(alive, 3) allies within 4): contest worse locally, stampede better (2/2 vs 0/2 on several opponents) -> stampede map-table entry only. `avoid_mid` 10 (skip centre gold): 0/2 vs most opponents, 40-55 deaths (the centre gold funds items) -> off.
   - **Fragment:** C&I split to different camps; Cassi dies alone (linked death), 8 times in 765 rounds; enemy team waits 7-10 tiles outside our spawn. `ci_pair` (Cassi takes Issac's target, stays within 3) 231 vs v15 245 (5/19, p = 0.007): rejected as written.
   - **Fuel chaos:** an extra per-turn loop over enemies (~70 fuel per getter) changed contest/stampede games (spare fuel warms distance fields); option code must not run when the option is off.
   - **main-v15** = main-bot (v14 + shop_merge) + fudge 1.2 + stampede rally: pool v4 245 vs v14 247 (35/37, p = 0.91), better margin. **Submitted as invisibleAgain version 4.**
   - **Scrims (v14):** top 5 on rows/pilgrimage/expanse/packs/interlock 3-22; ranks 12/28/50/81/120 on corners/eight/interlock/packs/contest 6-19 (losses: dead 32% vs 8%, farm rate 27 vs 37). Group ids: replays/scrims-2026-10-17b.json, -c.json.
8d. **Platform A/B, map fixes, fight data (2026-10-17, night):**
   - **Method:** baseline scrims with the live bot before submitting a candidate, then the same batch after: deterministic, so unchanged games are identical (v16 vs v15: every game on maps we did not touch matched exactly, except two opponents that had updated). `tools/scrim_ab.py`, `platform_pull.py fetch`, `tools/map_eval.py` (one map's variants x pool v4: wins + farm rate).
   - **main-v16** (version 5) = v15 + rows (`gold_weight` 0 + `ci_pair`: map_eval 357/378 vs 276) + packs deck Varg/Stellar/Ryth (310 vs 204, deaths 5.2 -> 2.0). Pool v4 259 vs 245. **Scrims 9 -> 15/30** (gained 6, lost 0). Ranked: 4-1 first match.
   - Rejected/neutral locally: rows `party_max` 2 (155), `coop_bonus` 0.5, no-C&I rows deck (320), fudge 0.9/0.8; gold 0 everywhere 237; no-C&I deck3 on collision 258 vs 311, fragment neutral; **expanse no-C&I 359 vs 259 -> adopted (v18)**. `stand_reach` 2 251 / 3 241 / **4 185** (deaths 13.6); `spawn_wait` 246; `adapt` with farm mode 204 (farm mode raised fight_ratio, which also triggers fleeing; with a separate `engage_ratio` still 207: ignoring passing enemies loses), fight mode alone 258; `focus_fire` 256; `kite` 256.
   - **main-v17** (version 6) = v16 + expanse + `focus_fire`: **scrims 15 -> 12** (collision 4 -> 1: deaths 1-6 -> 19-27, C&I diving; corners 3 -> 4, rows 1 -> 2). Reverted: **main-v18** (version 7) = v16 + expanse.
   - **Fight data** (`tools/fight_data.py`, 125k samples, both teams): retreat lowers P(die) in every situation (outnumbered 0.38 vs 0.50 hold) and halves P(kill): "64% of deaths while fleeing" was a base rate. Same situation, opponents kill twice as often; our melee champions almost never kill (Varg 4% vs 21%).
   - Code: bot.cpp split (combat.cpp, farm.cpp, world.hpp, actions.hpp; 31/32 games identical); `fire_tribute`, `aggro_redirect` removed. API doc replaced with the 2.2.4 version (no rule changes; SUMMARY 11b).
8e. **cambc 2.2.5, RL fight policy, tooling (2026-10-17, late night):**
   - **cambc 2.2.5:** main-v18 vs main-v16 34/34 games identical to 2.2.4 (scratch init and harness), replay format 3, CLI unchanged, SDK diff = one doc comment; README reference check 21/34 still holds. New CLI uses: `match-groups quota` (30 groups/h + every team's rank), `match-groups show` (scrims finish ~20 s after creation), `matches list --map`. `run-batch --jobs 8` 9.8 s vs harness 9.1 s (34 games): no gain.
   - **Tooling:** `platform_pull.py fetch` (match-group downloads, 1 request per match); `scrim_ab.py run|rerun|compare`; `harness.fresh_results` (pool_eval/map_eval/heldout clear a bot's cached games when its source hash changes: the old caches silently compared stale code); BotAPICpp.md replaced by the 2.2.4 doc.
   - **Offline RL** (`tools/rl_fight.py`, torch 2.14 in the conda env): 196k fight decisions (enemy within 4) from 598 platform games, both teams; inputs = own state + nearest 4 allies / 5 enemies within 8 (per-round max HP from the item timeline, as `max_health()`); action = intent (approach / hold / retreat relative to where the enemies stood); outcomes over 12 rounds: died, killed, own pickups. Held-out log-loss (constant 0.545): GBM 0.384, attention 0.387, MLP-32 0.392 (= MLP-64). Policy = argmax of P(kill)(30 + their bags) - P(die)(30 + our bag) + farmed gems. Where our champions happened to do what the policy says, realised swing + farm +12 vs -2..-4. The first version without the farm term retreated constantly (595 retreat switches in 34 games).
   - **Deployment:** `rl_fight` in combat.cpp, MLP-32 exported to `rl_gen.hpp` (2313 weights; C++ matches torch to 6e-6; no fuel change: worst turn 91.9k vs v18 92.0k). Head-to-head vs main-v18: rl1 13/34, rl2 14/34, rl2ff 13/34 (deaths up ~1/game); pool v4 and per-map evals pending at commit time (TODO 1).
   - **Other findings:** recall habits, standing at camps, bag per death (status block). `focus_approach` 0/1/2 on collision locally: 314 / 350 / 330 vs 311.
8f. **RL round 2: macro decisions, model families, batch-constrained policies (2026-10-17):**
   - **Per-map scan of rl1** (`rl_fight` 1, MLP-32; map_eval variants vs main-bot, paired wins rl1/base): collision 17/2, corners 40/15; worse on ambush 2/25, contest 4/26, eight 5/19, interlock 13/31, lanes 11/35, monolith 9/23, pilgrimage 3/42, packs 10/20; neutral on elkring, expanse, fragment, rows, rushbait, stampede, swirl. Farm rate lower on almost every map (retreats cost camp time). Pool v4: rl1 229, rl2 239, rl2ff 246 vs 263.
   - **`dev-rlmap`** = rl1 on collision + corners only (map table): pool v4 **266** vs 263, the two maps as above, all other games identical. The scrim A/B candidate.
   - **Macro RL** (`tools/rl_macro.py`; new `tools/map_layout.js` reads walls/altars/spawns for path-distance features): 849k decisions outside fights (no enemy within 4, off spawn, not channelling), both teams; actions farm / home (recall starts) / bank (a tribute about as fast as the path allows); return = gems tributed + 0.9 x bag kept over 80 rounds - bag now. First labels counted walking onto the spawn as "home": passing the spawn on the way to a camp looked like going home (52k full-HP samples) and every model wanted to go home: those samples are now dropped.
     - Model families (held-out R2 of the taken action's return): GBM 0.21, monotone GBM 0.20, MLP-32 0.17, 5-seed MLP ensemble 0.15, ridge 0.10, depth-4 tree 0.09. **Every greedy policy went home in 50-94% of states** (DR "gain" +11..+15 gems/decision: extrapolation, recalls are 1.6% of samples). **Batch-constrained (BCQ: only actions with behaviour probability >= 0.1 from a model of all teams)** fixed it: GBM +0.74 +- 0.10 gems/decision (DR), agreement 91%; MLP +1.0, ensemble - std + margin 2: +1.25 (DR leans on each model's own Q: not comparable across models). Signal: bank earlier (bag 50-80 with an altar 10-20 away: bank 50% vs our 23%), recall at ~54% HP with some gold.
     - Distilled into an MLP classifier (28 -> 32 -> 32 -> 3, 94% agreement, DR +0.53) in `rl_macro_gen.hpp`, `rl_macro` option in bot.cpp. **Pool v4: mode 1 (policy replaces recall + bag-cap rules) 156 -> 196 after blocking it mid-clear; mode 2 (adds recalls/banks) 229 -> 235; mode 3 (adds banks only) 235, 22/50 paired (p = 0.001). Rejected.** Mode 1 recalled 13 vs 21 times per game at 326 vs 747 HP, deaths 9.1 vs 6.7: a per-state classifier fires "home" at single moments (as recall starts appear in the data) and otherwise says farm, so it cancels the rules' recalls. Economy changes are what the local pool can judge, so this is a real loss.
   - **Fight RL, batch-constrained + distilled** (`rl_fight.py train` now saves model outputs + a behaviour model, reports DR; `distill --support 0.25`; `export --kind pi` writes a 3-output header that combat.cpp reads as policy logits): GBM teacher DR +1.07, student 86% agreement, retreats 22% vs rl1's ~39%. Pool v4 253 (rl1 229); corners 189 vs 155 (38/4), collision 167 (13/9), pilgrimage 169 vs 185 (8/24).
   - **main-v19** (= `dev-rlmap`, 34/34 harness games identical to it) **submitted as version 8**. Scrim A/B vs v16's batch (`scrims-2026-10-17g.json`): 15 -> 13 (gained 1, lost 3, 12 identical), but PTN Artemis, Unimportant and Lucky Shard had updated (games changed on packs/pilgrimage/rows, maps v19 does not touch: pilgrimage 4 -> 2 and packs 3 -> 4 are theirs). On the three unchanged opponents (Hidden Pathfinders, Kaizen, T1 Faker) collision and corners kept every result (W/L/W both); margins mixed (Kaizen collision 88 -> 672, T1 collision 1016-110 -> 1052-490, Kaizen corners 380 -> 234). Collision deaths: Kaizen 20 -> 17, Unimportant 22 -> 24, T1 1 -> 9. Verdict: neutral, kept live; ranked games and a fresh baseline will tell more.
   - **Lessons:** (1) offline Q from replays needs support constraints, or the policy picks actions the data never shows in such states; (2) DR estimates are optimistic and model-biased: only games judge; (3) label decisions at the frequency the bot makes them; (4) the learned fight policy helps on open fight maps (corners, collision) and hurts on farm maps, so gate it by map.
8g. **main-v20..v22, farm-speed benchmark, main-bot options round (2026-10-17):**
   - **Farm speed vs `opp-idle`** (`tools/farm_speed.py`; opp-idle = starter that never acts): our side of a game is deterministic until an opponent interacts, and on rows our platform score timeline was identical against all 6 scrim opponents up to r400, so rounds to 1000 gems vs idle reproduce our platform farm race. `tools/phase_budget.py` (turn share per phase from a patched copy), `tools/map_options.py` (per-map farm and pool deltas of option bots).
   - **ci_pair fix:** Cassi never moved (`move_towards` refuses an occupied target tile, i.e. Issac's); now `approach()` when farther than 2. The walk/approach hysteresis slowed contest (1407 vs 1198 vs idle) and was removed.
   - **main-v20** (version 9) = v19 + those two: scrims 13 -> 13 (24 identical). **main-v21** (version 10) = + `trip_cal` (trip value scaled by a contest curve and enemies near, fitted to 46k platform trips with `tools/rl_trip.py`): pool 252 vs 266, **scrims 13 -> 8** (packs 4 -> 1): reverted (version 11 = v19). Third failure of a replay-fitted decision rule (8f, memory feedback-observational-rl).
   - **Options round** (pool v4 vs dev-base20 264/306; farm = mean rounds to 1000 vs idle, 627): `capture_one` 243 (farm +7), `coop_split` 244, `help_claims` 248 (+13), `aoe_aim` 262, `kite` 257 (+10), **`cap_recall` 0.7 261 (farm -11, 129/69 faster)**, `flee_strike` 259 (no farm effect), `bank_steps` 253 (+2): all off by default in main-bot; `respawn_wait` (count respawning groups due within N rounds) and `focus_cc` (Tavi/Ren Focus) never evaluated.
   - **main-v22** (version 12) = v19 + `cap_recall` 0.7 (recall right after a capture when below 70% HP; cancelled if the reward is still pending) + `flee_strike` (stun/hit before stepping away) + the ci_pair fix: **scrims 13 -> 13** (gained 5, lost 5: collision 3 -> 4, pilgrimage 2 -> 4, corners 3 -> 2, packs 4 -> 2). Kept live.
8h. **let's larp's Forge 4.6 vs us, the hybrid bot (2026-10-17, late):**
   - **Source:** `larp/cambc` (clone of the let's larp team's public repo; read-only, gitignored). Forge 4.6 per turn: channels -> spawn shop -> winning tribute -> champion fights (burst/advantage model) -> low-HP recall (30%, C&I 38%) -> distress -> capture -> tribute/shop -> farm. Farming: `choose_target` scores value/turn with respawn waits up to 30 rounds, heal-trip and recruit cost, shares; `plan_group` sizes the party (need / t_kill / feasibility); one capturer per group; stepped banking (40 gems within 10 steps, 60/20, 100/35, always at 110); retreat = stun first, melee hit, least-burst tile, dash; bush wards. Draft by map size: 3 picks C&I/Ren/Stellar, 4 adds Varg/Ryth, 5 adds Stellar (Marcella on long spawn walks), Vesper on gold races. Their ladder notes (`experiments/ladder-2026-10-17.md`): top teams buy a Health emblem by r100-250, then main-stat Power; casters kite stampede from range 4 (spells reach 4, camps strike within 3 and never chase).
   - **Forge vs main-v22 locally:** harness 27-7; pool v4 297/306 (deaths 2.1) vs 268 (4.4); over map variants (204 games) v22 wins 52. Farm speed vs idle: Forge 625 vs 617 mean, but rows 400 vs 603, swirl 373 vs 753; Forge never finishes stampede (2000) and is slower on contest/pilgrimage. Forge itself is ranked well above us (rows 34/45, lanes 36/41 in its own record).
   - **`bots/hybrid`** = Forge 4.6 source (`bots/opp-forge46` keeps the pristine copy as a pool opponent) + our map id/version telemetry line (main-bot's FNV map hash, so our per-map tables and platform tools apply; `kBotVersion` 23) + **spell kiting** (`kSpellKite`: a body with a damage/cc spell of range >= 4 holds exactly 4 tiles from the nearest damaging member of a group dealing >= 300 dps or holding a monolith, casts, basic-attacks harmless members in reach; `plan_group` sizes such groups by spell dps) + a **caster draft on gold races without monoliths** (stampede: Stellar/Prism/C&I/Tavi/Ryth). Kiting at 150/190 dps lost swirl (6 -> 2 of 12 vs Forge): 300 + monoliths only. vs Forge over variants: 107/204 (stampede 11/12, +5/-0); vs idle stampede 1000 by r428 with 0 deaths.
   - **Builds** (vs Forge over variants 0-4, 204 games each; Forge plan = jungle -> monster -> treasure -> durability, then Power): Health first wins: {40,62,22} jungle -> bruiser health -> durability health **123** (deaths 6.2), {22,40} 122, {40,22} 113, {40,0,30,22} 117 vs 105 (7.6); Focus for Tavi/Ren 92. Held-out variants 5-9: {40,62,22} 122, {22,40} 110 vs 108. Pool v4 (vs main-v22 268): Forge plan 301, {40,62,22} 302, {22,40} 304 (saturated).
   - **Per-map rules (`kMapRules`, keyed by the map hash):** maps_var/ variants only move walls and keep their map's id, so entries apply to variants too. Kept only where both variant samples agreed: expanse (Health first 1/12 and 0/12), rows, rushbait-v2 -> Forge plan; corners -> {22,40} (11/12 twice). Kiting off changes nothing but stampede (22/22 -> 10/22), so no kite overrides.
   - **Fuel trap:** hashing the map inside `World::init` (first turn) made every champion sit turn 1 out on ambush (only ~450 fuel above `kFirstTurnMinFuel`): ambush 20/24 -> 10/22. The hash now runs on turn 2 (champions) and in the draft.
   - **hybrid-v23** (table + Health first + kiting): vs Forge over variants 0-9 **246/374** (ambush 18, corners 20, pilgrimage 18, interlock 18 of 22; stampede 22/22), pool v4 **304/306** vs main-v22 268 (38 vs 2 discordant, deaths 1.6 vs 4.4), harness vs main-v22 32/34, vs idle 548 rounds to 1000 vs 617 (faster on 149 of 204 layouts; contest slower, 1637 vs 1248). **Submitted as version 13**; scrim A/B vs `scrims-2026-10-17m.json` (v22 13/30, identical to l: no opponent updated): **13 -> 28/30** (gained 16, lost 1: Lucky Shard packs; collision 4 -> 6, corners 2 -> 6, packs 2 -> 5, pilgrimage 4 -> 6, rows 1 -> 5; deaths per game fell on every map). Record `replays/scrims-2026-10-17n.json` = the next baseline.
8i. **Strong scrims, a self-hardening pool, larp's v21, hybrid on forge52 (2026-10-17, late):**
   - **Strong batch** (`scrims-2026-10-17o.json`: top 7 + PTN Hyperion #11 + Let's LARP #21 on rows/corners/pilgrimage/contest/expanse; seed `replays/seed-strong.json`): hybrid-v23 **8/40**. Contest 0 points in 6/8 (each of our champions dies ~10 times by r1000; they ~0.02 dead share), rows/expanse close farm races lost 924-1000, pilgrimage 0/8 (farm 15 vs 20-28). Top teams on contest draft casters (Fish: C&I/Prism/Ren/Stellar/Tavi; Mite: C&I/Prism/Ryth/Stellar/Tavi).
   - **`tools/make_pool.py`**: candidates = larp's Forge 1-4.5 (opp-forge*), larp dev builds (opp-larp*), Forge-code archetype replicas on hybrid code (opp-fx-meta/tank/caster/gank), frozen bots; `rank --bot <live> --write` keeps the 9 hardest unsaturated as `tools/pools.json` set autoN (`pool_eval --set latest`). auto1 (ranked by hybrid-v23): hybrid-v23 67% (pool v4: 99%); hardest fx-caster and fx-meta 20/34, forge46 23/34. The caster replica reproduces the contest collapse locally (0/2, 136 deaths).
   - **Contest caster draft** (`kMapRules` casters = 1, no kiting): vs fx-caster/forge46/fx-meta/forge45 over variants 68/88 vs 44 -> **hybrid-v24 = version 14**. Strong-batch A/B 8 -> 7 (contest only: +Let's LARP, -AlphaSlop, -PTN Hyperion; 30 games identical).
   - **larp's latest** (`larp/cambc`, dev/forge52 + `v21_config.h` = their ladder v21: Forge 5.0 + ladder death-log fixes, Fish/Mite builds on fight maps, Cassi Health first, kite project with the Mite draft on stampede, per-map kite table and seed table): `bots/opp-larp21`. hybrid-v24 vs larp21 over variants **138/374**; harness 16/34 (they win ambush 2/22, expanse 0/22, rows 3/22, rushbait 0/2).
   - **`tools/port_hybrid.py`** rebuilds our additions (map id + version line, `kMapRules`) on their source: **hybrid2 = larp21 + contest casters**: hard pool 225/306 vs 219 without the rule (7/1 discordant), contest variants 49/66 vs 39/66, vs hybrid-v24 22/34. **hybrid-v25 = version 15.** vs the real Let's LARP (`scrims-2026-10-17q.json`, maps 1-10): 4/10 (contest 1000-0, elkring, expanse, interlock won; eight 248-1030 and fragment 212-1020 lost: farm 10-12 vs 28-34).
   - **Weaknesses in hybrid losses vs top teams** (`econ.py --ver 23/24 --losses --by-map`): contest dead 41-46% vs 4%; corners farm 24 vs 38 with 8 tributes vs 21 (dead 15% vs 5%); expanse 27 gems per pickup vs 45 (they kite the 120-gem elk groups); pilgrimage 41 vs 58 per pickup; rows a close race (726 vs 839 by r300).
   - **Health first per map on the larp21 base** (whole-bot variants vs larp21 and fx-caster, variants 0-9): better on both for interlock 11 -> 17 / 21 -> 22, corners 5 -> 9 / 13 -> 18, pilgrimage 13 -> 16 / 7 -> 13, packs 11 -> 13 / 5 -> 8, monolith, stampede, rushbait-v2; worse on expanse 11 -> 0, rows 11 -> 5, lanes, eight -> table entries for the seven.
   - **Seed table rebuilt for our build** (`tools/seed_table.py`: seeds 0-19 vs opp-idle, 17 maps x 2 sides, keys/sides from our `mapid` line): solo mean 525.6 -> 502.9 rounds (27 entries; contest -106, corners -65, pilgrimage -43..-55); 32/34 tabled games replay their seed's game exactly (the other two are still faster than seed 0).
   - **hybrid-v26 = version 16** (= hybrid2: + the seven Health-first entries + our seed table): pool auto3 188/306 vs hybrid-v25 175 (51/38 discordant, p = 0.2), vs larp21 22/34 (v25 16), head-to-head vs v25 21/34. Pool auto3 (re-ranked by v25 with fx2 replicas from v25's code): hybrid-v25, fx2-meta, larp21, fx2-caster, fx-caster, hybrid-v23, hybrid-v24, fx-meta, fx2-tank.
   - **v26 on the platform** (records r/s/t/u): **real Let's LARP 15/20** (`scrims-2026-10-17t.json`, all 17 maps; lost contest, eight, elkring, packs, stampede); **strong batch 7 -> 16/40** vs v24 (`s` pairs with `p`: gained 10, lost 1; expanse 2 -> 7, rows 2 -> 4, pilgrimage 0 -> 2, corners 2 -> 3, contest 1 -> 0); easy batch 28 -> 28 vs v23 (`u` pairs with `n`); **diverse batch 14/25** (`r`; tip's group returned no games): collision, monolith, stampede 3/3; fragment, lanes, swirl 0/2.
   - **Weaknesses from the v26 replays:** fights on swirl (dead 45-49% vs 10%), fragment (32% vs 12%), interlock vs Zarzorki's casters (29% vs 3%), eight (21% vs 13%); ambush vs Ely2sh is pure farm speed (22 vs 44, no deaths); lanes close races (944-950 to 1000). Eight is structurally lost from side A against larp's code (2/11 vs larp21 with every build; caster draft / kite off / Health first 0-4 of 11): no rule. larp switches on hybrid2 (pool auto3, vs 188): `kTeamGems` 188, `kStellarHealthFirst` 190 (10/8), `kFightBuildMapTable` 184: none adopted.
   - **Scrim batches added:** `replays/seed-larp.json` (Let's LARP, all 17 maps in 4 groups), `replays/seed-diverse.json` (Nyx #8, Zarzorki #14, Ely2sh #27, Stubborn Gold Clusters #45, tip #80, Gem_alert #100 on eight/fragment/lanes/ambush/swirl and collision/elkring/interlock/monolith/stampede). Seeds are not `scrims-*` (the importer reads those as records); `scrim_ab rerun` waits for quota (30 groups per rolling hour) and saves the record after every group.
8j. **Rank 27; larp v23 port, team banking, contest rebuilt (2026-10-17, night):**
   - **Ladder:** v26 took us to **rank 27** (from ~157); ranked 25/35. Scrims now only against teams at or above our rank: new batches `seed-top2.json` (ranks 6-18 not in s) -> **`v` 20/45**, `seed-peer.json` (ranks 20-29) -> **`w` 22/45** (v26 baselines; teams alternate ambush/fragment/collision/interlock/eight and monolith/stampede/packs/lanes/swirl, the maps s does not play; the ranked ladder draws all 17 maps about evenly). Easy batch u and the low half of r dropped.
   - **Meta vs the top 20** (215 games): C&I 95%, Stellar 90%, Varg 68%, Ren 65%, Ryth 51%, Tavi 30%; usual five C&I+Ren+Ryth+Stellar+Varg (= larp's default). Nobody plays five casters on contest (Prism 33%). Our v25/26 record vs them: expanse 10/11, rows 6/10, corners 4/10, pilgrimage 4/10, contest 1/10, eight 0/3.
   - **Death classes** (`tools/bb_deaths.py`, larp's FORGE_BLACKBOX dumps in our stdout, v26 140 games): 34% after engaging, 48% in contact without engaging, 13% no enemy seen, 4% channelling. **Contest v26: 67 deaths a game**, 0/9 in strong scrims, deaths in the centre (monoliths/altars); engaged deaths at a median estimated advantage of 3.1 (25 above 10): the fight estimate ignores enemy spells on cooldown (larp's finding).
   - **Thrown races** (units.json, v25/26 losses): 11 games where banked + carried reached 1000 first. Rushbait vs Still Testing: 948 banked + 130 carried by Ren/Varg/Ryth for 40 rounds (Forge only banks for the win when one bag reaches it). Fix: larp's `kTeamGems` (team carried gems in shared bytes 6-7; every bag banks once banked + carried wins): vs idle 29 faster / 1 slower, vs larp23 +2/-1.
   - **larp v22/v23** pulled (Cassi and Stellar take captures, two-turn kills, Stellar fifth on pilgrimage; v23 seed table also picks a farming-parameter variant: value = 1000 x v + s). `bots/opp-larp23` = their ladder bot. `port_hybrid.py` now defaults to `v23_config.h`, keeps RULES as a list (`--drop-rule`), sets global switches (`CONFIG_SET`) and per-map switch values (`OVERRIDES`, `--ovr map:kName=value`; OVERRIDABLE switches become mutable and are set once the map is hashed).
   - **hyb-p23** (v23 port + our rules) vs v26 over variants 0-9: larp23 201 vs 191, fx2-meta 225 vs 188, fx-caster 275 vs 278 (swirl worse on all three).
   - **Contest screen** (66 games, larp23/fx2-meta/fx-caster): casters 41, Forge draft 33, + unseen-enemy weight/memory 19 (timid), **+ squad all game + cooldown estimate 42 with 23 deaths a game vs 36**. **Cooldown estimate (`kDmg5CdWindow` 4)** on fight maps: swirl 22 -> 25, fragment 32 -> 36, eight 40 -> 39 (worse as A: left out).
   - **hybrid-v27 = version 17** (= hybrid2): v23 port + `kTeamGems` + contest: Forge draft, `kSquadMonoRounds` 2000, `kDmg5CdWindow` 4 + swirl/fragment `kDmg5CdWindow` 4 + seed table over 80 trajectories (seeds 0-29, variants 1-5 x 10; 30 entries, solo mean 509.6 -> 481; lanes A/swirl A entries dropped, rushbait B seed 5 = 488 instead of 500: the table lookup shifts fuel). vs v26: larp23 195 vs 191, fx2-meta 233 vs 188, deaths 5-6 vs 7 a game. Submitted 2026-10-17 ~22:45 IST; A/B on s/t/v/w -> records x/y/z/A.
   - **v27 A/B: 73 -> 78 of 150** (gained 24, lost 19; 23 identical): s 16 -> 16, t (Let's LARP) 15 -> 13, v (ranks 6-18) 20 -> 22, w (ranks 20-29) 22 -> 27. **Kept.** By map: contest 0 -> 3 of 13 (Let's LARP 1000-0 with 4 deaths, AlphaSlop 1000-200; Mite/Nyxius/Fish/Sneaky/procless/PTN still 57-97 deaths), fragment +3 and monolith +3, interlock/packs/ambush +1; **corners 4 -> 1** (Let's LARP x2, PTN, Sneaky lost, farm 15-24 vs 31-39: suspect v22's `kCarryCapture` 3, larp measured corners -3), lanes -2 (close: 864/870/974 to 1000), swirl -1, stampede -1 (new team(4) 0-1080, farm 0).

8k. **Corners fixed (v28), opponent-change detection, scrim bandit (2026-10-18, ~01:00 IST):**
   - **Who changed?** Paired games replay identically unless someone's code changed, and an opponent cannot react to our change before contact, so the side whose units diverge first changed (`scrim_ab.first_divergence`; `compare` now flags "opponent changed" and leaves those pairs out of gained/lost; a map whose bandit arm did not change counts any divergence as theirs, contact maps tie: contest r22 = r22). v26 -> v27: 3 of 43 flips were opponents (new team(4) stampede 0-1080: their units diverge at round 7, ours 27; Mite corners, Boost eight), so v27 was ours +22/-18.
   - **Corners:** all four v27 corners losses diverged at round 28 (opening), not in fights. Solo vs idle: **v26 348, v27 366** (v27's corners seed entries 2008/5000 did not replay with the table: the earlier 347/350 was a stale cache) -> the farm drop in scrims. Screens (variants 0-9 vs larp23/fx2-meta/fx-caster, 66 games): v27 38, `kCarryCapture` 0 29, 1 25, **2 (v21/v26: Cassi takes captures) 39**, no corners seed 34. cc=2 + a seed search (110 seeds incl. variants 6-8) -> side A seed 3009 = 336, side B untabled 350: **solo 343**, local 40/66. A per-map override leaves the other 16 maps' solo games identical (32/32).
   - **hybrid-v28 = version 18** = v27 + corners `kCarryCapture` 2 (port_hybrid OVERRIDES) + corners A seed 3009 (B entry dropped); ported from the frozen v23 source (`--src bots/opp-larp23/src --config ''`: larp's forge52/src moved on, vf3). Submitted 2026-10-18 ~00:50 IST.
   - **v28 A/B (corners only):** bandit-planned batch (8 peer teams ranked 9-22, `seed-bandit-corners.json` -> `scrims-2026-10-18` (v27) / `18b` (v28)) corners 2 -> 5/8, gained Shawn/print dont int/天使, lost none, the other 32 games identical; batch s (`17x` -> `18c`) corners 1 -> 2 (gained Let's LARP, procless; lost Mite). **Corners 3 -> 7 of 16, +5/-1. Kept.** Let's LARP resubmitted between the runs (vf3: pilgrimage, rows, contest flagged as opponent changes).
   - **larp vf3** (pulled): v23 knobs + a 150-trajectory seed table; their FT1 contact bench rejected focus fire, engage-by-numbers, poke caution and the squad opening (swirl 47 -> 20 in their pool). Nothing to port.
   - **`tools/scrim_bandit.py`** (ML idea 3): Thompson sampling over per-map arms. Bayesian logistic regression with a Laplace posterior, P(win) = sigmoid(theta[map, arm] - strength[team] - matchup[team, map]); child arms (a per-map change) are deltas on their parent (prior sd 1), the matchup term makes paired games inform the delta by their flips; one cell per deterministic game (latest per team/map/arm/side, 24 h half-life). `propose` = one draw -> arm per map + port flags; `plan` = peer teams (rank <= ours) with the least certain outcome on the changed maps, five maps each, as a scrim seed record. State: `search/bandit.json` (arms; versions keyed by kBotVersion). After v28: corners cc2 P(delta > 0) 0.90.
   - **hybrid-v29 = version 19** = v28 + lanes seeds A 9000 / B 7012 (search over 105 more seeds incl. variants 6-11; replay in the table build): solo lanes A 403 -> 379, B 386 -> 384, other 32 games identical; local lanes (variants 0-9) **60 vs 45/66** (larp23 21 vs 12, fx2-meta 20 vs 15, fx-caster 19 vs 18). Submitted 2026-10-18 ~01:30 IST. **Lanes A/B** (8 recent v27/v28 groups with lanes as baselines, `scrims-2026-10-18-lanes-base.json` -> `18d`): ours +1 (hello) / -1 (Master of Betas), geese geese go resubmitted (3 flagged games); margins mixed. Neutral: kept on the local result. Bandit P(delta > 0) 0.30 is skewed by the geese pair (TODO: drop cells whose opponent changed after them, e.g. older-arm cells of a team flagged by compare).
   - **Seed-table audit (v29):** 33/34 tabled solo games replay their search times (rushbait B 488: known, better than 500 without an entry). v27's corners entries were the only silent failure.
   - **Next:** more seeds per map (larp vf3 uses 150 per map and side; we have 80-110) or ML idea 1 (per-map CMA-ES over Forge farming parameters vs idle); fight maps (eight 0/2, contest vs top 8) remain the weak spot.
   - **Quota pattern for a one-map change:** reuse recent records that already contain the map as baselines (no baseline run; resubmitted opponents get flagged), plus planned new teams with a baseline: 24 groups for 16 games on the changed map.
8l. **ML idea 1: per-map farming constants by CMA-ES (v30), overnight games (2026-10-18, ~13:00 IST):**
   - **`tools/forge_tune.py`:** CMA-ES (full covariance, numpy) per map over 20 Forge farming constants (port_hybrid `FARM`: gold weights + switch round, camp margin, heal-trip weight, recruit costs, stickiness, rally ETA/wait, endgame flush, tribute thresholds, heal-recall HP/gain, capture-recall HP, shop gold, fresh bonus, recall HP), per-map values through port_hybrid OVERRIDES. Fitness = mean rounds to 1000 vs opp-idle over the real map + variants 0-9 x 2 sides (22 games); candidates in lockstep (one build carries every map's k-th sample). Making the FARM constants mutable left 33/34 solo games identical (lanes A seed 9000 moved 379 -> 395 inside the table build). Run ft1: 12 race maps, pop 12, 15 generations, ~19 min/gen (4.5 h).
   - **Held-out solo (variants 10-19, top 3 per map):** every map faster, 18-20 of 20 games: ambush -54, interlock -51, pilgrimage -41, lanes -38, packs -34, collision -30, corners -28, elkring -26, expanse -24, monolith -23, stampede -15, rows -12 rounds. With fresh seeds (seed_table `--maps`, `write --keep-other`): solo mean 479 -> 463, all 24 tuned games faster.
   - **But contact lost** (variants 0-9 vs larp23/fx2-meta/fx-caster, 66 games/map): all 12 maps 522 vs 547/792; interlock +12, expanse +10, rows +2, ambush -1, pilgrimage -3, corners/elkring/stampede -4, lanes/monolith -7, packs -9, collision -10 (low camp margins / late recalls die in contact). Kept the four where contact agreed; **held-out contact check (variants 10-19) 216 vs 193/264, +33/-10** (expanse 33 -> 44/44, interlock 29 -> 35, rows 32 -> 36, ambush 11 -> 13 of 44 vs larp23/fx2-meta; fx-caster 88/88 both).
   - **Lanes seeds are contact chaos locally:** per-side screen (33 contact games per entry): side A seeds 11-25/33, side B 12-30/33 for solo times within 15 rounds of each other (v29's lanes 60 vs 45/66 was this noise; its scrims were neutral). Kept B 7012 (= v29's B game, 384) and A 3004 (388; 9000 = 395 in the table build).
   - **hybrid-v30 = version 20** (submitted 2026-10-18 ~13:00 IST) = live port (`port_hybrid FARM_PICKS` reads `search/forge_tune/ft1/pick.json` for the four maps; re-port reproduces it) + seed table. Solo vs v29: ambush 546/547 -> 502/523, expanse 427/438 -> 410/416, interlock 426/451 -> 385/401, rows 366/384 -> 358/373, lanes A 379 -> 388; the other 12 maps identical. Bandit arms `ft1` (prior 0.3) and lanes `seedC`, version 30 assigned.
   - **Overnight v29 ranked** (285 games, all pulled: `fetch --pages/--since`, inbox zips get their list rows): **149/285, rank 16 -> 11**; Let's LARP 18/30, PTN Hyperion 19/30; Sneaky 2/10, Mite 1/5, AlphaSlop 5/15. By map: expanse 13/14, ambush 11/16, rows 11/17, collision 15/23; fragment 5/20, elkring 5/17, packs 6/20, swirl 7/20, interlock 5/13. econ: swirl dead 39% vs 22% (farm 27 vs 44), fragment 26% vs 14%, eight 21% vs 11%, packs 19% vs 12%; elkring is pace (gems by r150 218 vs 270, equal deaths); stampede they pick up 133 gems per pickup to our 77.
   - **Bandit:** `scrim_ab compare` writes `opp_changes` (each opponent's latest detected resubmission; the bandit drops their older games): 11 teams flagged from the v27/v28/v29 pairs; lanes P(delta > 0) 0.30 -> 0.40 without the stale geese games.
   - **Other teams' games:** `platform_pull fetch --team <id> --maps ..` (1 list request + 1 per 5-game group; replays only): 50 Intercontinental Fish games vs top-8 teams in `replays/platform` (side None, ver "-"); analysis needs a both-teams mode in econ.py.
   - **Next:** v30 A/B; fight maps (swirl/fragment/eight/packs deaths) using the Fish replays; a contact-aware forge_tune fitness (solo + games vs larp23/fx2-meta on variants) for the 8 maps where solo-only tuning lost.
8m. **Architecture review: us vs Intercontinental Fish (2026-10-18, afternoon).** Data: 95 Fish games (50 vs top-8 teams + our scrims) and our 390 v29 games, both teams decoded (`econ.py --team`, new `tools/play_compare.py`). Fish wins 74% (67/90) with the same draft as ours (C&I + Stellar + Ren + Varg/Ryth); expanse is its weak map (2/12; our 10/10).
   - **Fights decide the ladder, and we lose them however they start.** Kills/deaths in contact episodes by entry HP ratio (ours within 7 tiles / theirs): Fish 5.5 (behind < 0.67), 5.0 (even), 6.0 (ahead > 1.5); **us 0.41 / 0.65 / 1.11**. By entry numbers: Fish 192-33 even when outnumbered, we 746-1021 when we outnumber. Deaths per 1000 alive champion-rounds: C&I 4.0 vs Fish 0.99, Stellar 2.7 vs 0.6, Ren 2.1 vs 0.3, Varg 2.1 vs 0.3. Blackbox (v29, 3049 deaths): 50% "in contact without engaging" (hold / farm / back off near enemies), 32% engaged, 14% no enemy seen. Contest: 54 deaths per game (pure PvP map: only two 200-gem monoliths; Fish won 1000-0, 64 kills per game).
   - **Stats: Fish goes all-in on the damage stat.** Shards by round 300 (per team): Fish swirl 99 / eight 66 / packs 71 / elkring 117 / contest 69, us 42 / 32 / 35 / 80 / 18. Mix: Fish Power 50-79% + Durability/Bruiser Health, **no Jungle or Treasure anywhere** (Monster only on expanse/rows); we buy Jungle 34-62% on ambush, corners, interlock, lanes, packs, pilgrimage, rushbait, stampede (Forge's race plan where spawns are > 46 walk apart, plus our Health-first rules). Final: Fish Issac Power-Strength 25 shards (ours 10), Ren Power-Focus 30 (ours 7 Focus + 6 Strength: half our Rens build Strength, while Ren's stun nuke scales on Focus; Fish Ren's nuke ~500 vs ours ~210).
   - **Income snowballs from kills.** Gold by round 300, Fish / us: swirl 3078 / 1436, eight 2251 / 1055, packs 2270 / 1104, elkring 3542 / 2529, contest 2039 / 647 (50 g per kill: Fish makes 18-20 kills per game on eight/swirl). Gems by r300: packs 636 / 333, elkring 711 / 468, corners 604 / 436, swirl 576 / 241.
   - **Openings:** round of the team's third clear: Fish 30-58 on fight maps, us eight 133, packs 120, swirl 172, fragment 110, ambush 191, stampede 215. Eight (replays): Fish walks all six bodies as one ball to its own-side elk (r16-32), then takes the centre wolves healthy at r40; we split 3/3, converge on the contested centre wolves first, take camp damage, and are wiped when the enemy arrives (r40-56). Fish clears with more bodies (party 3.3 vs 2.4 on eight/swirl, solo clears 6-11% vs 21-23%) and one body captures (1.0 per capture).
   - **Isolation, not low HP:** share of alive time alone near enemies (no ally within 4, enemy within 8) on fight maps: us 17%, Fish 9%. Fish spends more time below 50% HP outside spawn (14% vs 13%) and its C&I stand as far apart as ours (~11 tiles): those are not the gap. Bags held are similar (27-34% of alive time).
   - **Structural limits of the Forge design:** every body decides alone on its own vision (vision is not shared), from an HP x damage advantage ratio with fixed thresholds; teammates' decisions are not coordinated (no shared focus target, no team engage/retreat, no stun chaining); **no enemy information is shared** (bytes 6-7 carry the team's carried gems under kTeamGems, which disables the sighting; an ally's bag is readable directly via `champion_gems` since allies are always visible, so those two bytes can be freed); target choice is greedy value/time per body, with no notion of contested ground or tempo.
   - **Priorities (no parameter search; each change judged by a fight-map scrim batch):**
     A. **Build policy:** the damage stat on Power from the first shop on every map except the pure race maps (expanse, rows: keep Monster); Ren/Tavi Focus everywhere; Durability/Bruiser Health as the second family; no Jungle/Treasure on contact maps. Cheapest change, largest measured gap.
     B. **Team fight layer:** a deterministic team decision every body computes the same way from shared inputs (allies' state is visible to all): engage together or retreat together, one focus target (lowest effective HP; Cassi kills two bodies), stuns chained (Ren, Cassi, Ryth, Tavi, Prism) onto the focus; no "hold and keep farming" next to enemies (the 50% class).
     C. **Shared enemy intel:** free bytes 6-7 (read ally bags directly) and pack claims tighter; publish the latest enemy sighting (position, count, round) so bodies out of vision join or avoid the fight.
     D. **Openings per map:** script the first ~60-100 rounds from the fastest top-team openings in our replay store (which groups in which order, with how many bodies): own-side camps as a ball first, then contested ones at full HP.
     E. **Squad movement on fight maps:** move and farm as one or two balls (Fish cohesion 57-85% vs our 45-72%), splitting only on race maps.
     F. **Contest plan:** never fight below parity; take the monolith only when the enemy is dead or away; otherwise farm gold clusters and hold near our monolith.
8n. **First overhaul round (2026-10-18, afternoon): builds, team fight layer, ball (v31 = version 21).** Fight-map scrim batch `seed-fight.json` (top 10 x eight/swirl/fragment/packs/elkring): **v30 7/50** (`scrims-2026-10-18g`: eight 0, fragment 1, swirl 1, packs 2, elkring 3); mixed batch `seed-mixed.json` (pilgrimage/stampede/corners/collision/lanes): **v30 22/50** (`18h`: collision 6, corners 2, lanes 5, pilgrimage 3, stampede 6). Ladder rank 17 at v30's submission.
   - **Damage, from fresh summaries** (15 of our 18g games, 15 Fish fight-map games): we deal about as much champion damage per game as Fish (10.5k vs 11.3k) but take 24.0k to Fish's 8.4k, kill 2.0 and die 16.5 per game (Fish 5.9 / 3.4); **damage per kill 5.2k vs Fish's 1.9k** (spread damage, targets escape and heal). Issac deals 0.7k and takes 3.9k; Ren deals 1.7k (Fish's Ren 3.9k). Our casters move on more contact rounds (Stellar 65% vs 48%: excl-walk spells are lost); openings are alike (both clear their own side first).
   - **A (builds):** Fish's order per champion: dealers Monster main x5 then Power main forever (race maps) or Power main / Durability Health (contact maps); Ren/Ryth Durability + Bruiser Health first, then Power main. Forge's `kBuildPlan` 1 is that contact build already, but only within 46 tiles of walk (collision, contest, eight, elkring, fragment, swirl). Fight build on all 14 contact maps (`hyb-fb`, variants 0-9 x larp23/fx2-meta/fx-caster, 66 games a map): lanes 52 -> 32, monolith 49 -> 36, corners 41 -> 32, interlock 61 -> 55, packs 43 -> 42, rushbait 33 -> 30, **pilgrimage 36 -> 49, stampede 42 -> 45** (solo: corners +60, pilgrimage +80, interlock +51 rounds). Kept on pilgrimage and stampede (`port_hybrid FIGHT_BUILD`).
   - **B (team fight layer, `hyb-tfl`, switches in config.h):** shared fight record in bytes 6-7 (focus enemy type + round stamp + zone; team gems read from ally bags via `champion_gems`), commit (engage down to adv 0.5, retreat only from lethal burst), join (healthy bodies walk to a live fight within 12), focus (posted focus, C&I x1.7, channellers x3) + stun on the focus. Local (14 maps x 22 games): **commit + join 138 vs 168 (larp23), deaths 7.0 -> 12.5**; join only 142 vs 168 / 156 vs 205 (fx2-meta); shared focus only 179 / 172; **local focus without sharing (kTeamShare off) 183 vs 168, 195 vs 205, 228 vs 214** (+19 net, mostly pilgrimage +8 / stampede +19; the other 12 maps 501 vs 509).
   - **hybrid-v31 = version 21** (submitted 2026-10-18 ~07:12 UTC) = v30 + fight build on pilgrimage/stampede + local focus fire (C&I bonus, stun on the focus) on the 14 contact maps; solo vs idle identical to v30 on 14 of 17 maps (pilgrimage +80 rounds from the build, stampede +1, corners 343 -> 354 on one side: a fuel shift from the new map test); bytes 6-7 and distress as v30 (kTeamShare off). **bots/hybrid2 is now our own fork** (no more re-ports from larp: the fight layer lives in the source).
   - **E (ball):** squad mode all game on eight/swirl/fragment/packs/elkring, leader planning with every follower (`hyb-ball`): solo 418 -> 598 rounds, contact 52 -> 18, 61 -> 22, 65 -> 41 of 110. Rejected: one camp at a time with six bodies wastes the team; Fish's ball works because it kills camps fast and one body captures while the rest move on.
   - **Where fight turns go (instrumented local games, eight/swirl/packs/fragment/elkring/contest vs larp23 + fx2-meta, both sides):** v31 on turns with an enemy within 4 tiles: cast 21%, basic attack 27%, move 74%; **engage turns with an attack or cast: 38%** (the body decided to fight and then chased the primary: a ranged body that walks cannot basic attack and nobody can cast walk-excluded spells after walking), backoff 25%, leave poke 14%.
   - **Stand and fight (`kStandFight`, combat.cpp `fight_enemies`):** no step while something can be hit from here (ranged: a basic attack on any listed enemy; anyone: a ready walk-excluded damage spell on any listed enemy; melee: an adjacent enemy). Engage turns with an action 38% -> 47%, contact turns -32%. Local (14 contact maps x variants 0-9 x 2 sides): **larp23 190 -> 218, fx2-meta 198 -> 230, fx-caster 232 -> 239 of 308; deaths 6.4 -> 5.3, 5.9 -> 4.5, 8.9 -> 6.7**; eight 40 -> 52, contest 52 -> 62, fragment 33 -> 42, rushbait 37 -> 47, corners 41 -> 49, elkring 43 -> 50 (of 66); interlock 60 -> 58, lanes 44 -> 42, stampede 61 -> 59. The first fight change that gains on every opponent.
   - **Rejected locally:** decisive disengage on all contact maps (after backing off, no camp within 9 tiles of the enemies for 10 rounds): 183 -> 147, 195 -> 155, 228 -> 201 (stepping away hands the camps over) **except swirl 21 -> 38 of 66** (7 -> 15, 6 -> 9, 8 -> 14: kept on swirl only, `kDisengageMaps`); Stellar instead of Varg on swirl/interlock (58 of 62 top-16 drafts there have Stellar): swirl 35 -> 23, interlock 60 -> 52, solo slower; no futile melee chase (engage only enemies within 2 tiles, 3 with a dash): 218 -> 176, 230 -> 202, 239 -> 233 (the chase itself pushes enemies off camps).
   - **v31 A/B:** fight batch 7 -> 9/50 (`18g` -> `18i`: fragment 1 -> 4, swirl 1 -> 2, elkring 3 -> 2, packs 2 -> 1; 18 games identical), mixed 22 -> 25/50 (`18h` -> `18j`: collision 6 -> 8, pilgrimage 3 -> 4; +5/-3).
   - **hybrid-v32 = version 22** (submitted 2026-10-18 ~07:40 UTC) = v31 + stand and fight + swirl disengage; solo identical to v31 (34/34). **v32 A/B vs the v31 records:** fight batch 9 -> 11/50 (`18i` -> `18k`: eight 0 -> 2, elkring 2 -> 4, packs 1 -> 2, fragment 4 -> 2, swirl 2 -> 1; +7/-4), mixed 25 -> 26/50 (`18j` -> `18l`: stampede 6 -> 8, collision 8 -> 7; ours +6/-2, 3 opponent flips). **v30 -> v32: fight 7 -> 11, mixed 22 -> 26 of 50.** Kept. Safe shooting (shoot instead of backing off when no enemy can hit my tile next turn) was neutral locally (+9 of 924: fx-caster +20, larp23 -8, fx2-meta -3): not adopted.
   - **Next (fight layer, judged by these two batches):** the remaining idle fight turns are approaches (ranged walking into range) and retreats; C&I still die most (Cassi 4.4 deaths a game in the v30 fight scrims, 3.4k damage taken vs Fish's Cassi 0.7k); shared focus/join/commit lost locally but were never scrim-tested; Stellar in the four on swirl/interlock lost locally (top teams all play it).
8o. **Fight simulator (2026-10-18, evening; v33 = version 23).** User direction: test the "different approaches" first, the forward fight simulator above all. **Design** (`bots/hybrid2/src/fight.cpp`, namespace `sim`, switches `kFightSim`/`kSim*` in config.h): the local fight (me, allies near it, remembered enemies within 8; at most 12 units) is played forward `kSimRounds` 3 rounds under three plans for me (engage the most valuable reachable target, hold and hit what is in reach, retreat); units alternate by team, one move + one attack + one cast each, kits read from the engine designs (so a new champion is simulated without code), ranged cannot move and attack, walk-excluded spells need a turn without a step, stuns skip a turn, resets, dashes, shields, heals, Ren's reflect, Varg's splash, C&I die together. Space is the matrix of pairwise Chebyshev distances only (a step toward a target shortens that distance and those to units beyond it; a step back lengthens those to opponents within 8). Score = kills (1 body + gems/100, a C&I body whose partner is out of the fight counts 2) - our losses + 0.5 x health traded + 0.5 x a square-law projection of the fight left at the horizon (bodies within 4 of an opponent: health x damage per turn decides who wins and what share the winner loses). The verdict overrides the threshold rules (danger retreat, engage at adv 1.4, back off at 0.7) only when decisive: the best plan beats both others by `kSimDecisive` 0.15; otherwise, or below 45k fuel left, the old rules decide.
   - **Fuel is the constraint:** wasm costs 40-70 fuel per inner-loop iteration (a 3-line Chebyshev helper 71 per call in a benchmark loop; a host call is 22), tile moves with free-tile checks ~600 each; the first tile-based version cost 25-80k per decision and suspended 115 turns in one game. The distance-matrix version costs ~5k per unit (n=5: 25k; mean 21k), with a fuel floor (30k) that drops the verdict instead of suspending.
   - **What went wrong first (larp23, 14 contact maps x variants 0-1 x 2 sides, 84 games; v32 63/84, 4.9 deaths a game):** full replacement 44/84 (11 deaths): a 3-round horizon cannot see a lost duel coming (every plan scores the same until someone dies), "enemies always press in" made wounded enemies walk into our kills, and hold returned to farming in poke range. With the square-law tail, wounded bodies (<35%) backing off on both sides, enemies pressing only when their strength is >= 0.8 x ours, and the old even-fight rules after a hold: 44-58. Pessimistic variants (enemies hold against our engage, enemies act first) 41-50. **The real fault was coordination:** each body simulated its allies following its own plan, but every ally decides from its own view (and mostly by the old rules), so bodies engaged expecting three allies and arrived alone (old rule "none" -> sim engage: 2.9% died within 5 rounds vs 0.8%). **Allies modelled as holding** (fight what is in reach): 60/84, 5.3 deaths (decisive 0.3: 58/84, 4.6 deaths, margin 309 vs 273).
   - **Full local judge (variants 0-9, 308 games per opponent): v32 218 / 230 / 239 = 687, sim (decisive 0.15) 226 / 228 / 252 = 706, decisive 0.3: 222 / 222 / 249 = 693** (larp23 / fx2-meta / fx-caster); deaths 5.3 / 4.7 / 7.6 vs 5.3 / 4.5 / 6.7. Solo vs idle identical on all 17 maps (34/34). **hybrid-v33 = version 23** (submitted 2026-10-18 evening) = v32 + the simulator (decisive 0.15, allies hold).
   - **v33 A/B (vs the v32 records): fight batch 11 -> 11/50** (`18k` -> `18m`; +6/-6; mean score 506 -> 548, deaths 12.7 -> 13.8 a game; packs +161, fragment +110, swirl +72, eight -90, elkring -41), **mixed 26 -> 21/50** (`18l` -> `18n`; ours +6/-11, 6 opponents changed, 2 of them flipped; stampede 8 -> 5 with farm 30 -> 23, collision 7 -> 5, corners 2 -> 1, pilgrimage 4 -> 5). **Lost (37 -> 32 of 100): reverted, version 24 = hybrid-v32 again.** `bots/hybrid2` keeps the code with `kFightSim` false (plays exactly as v32). Against the top teams the simulator did not cut deaths (it engaged and held more) and cost farm on the caster map.
   - **Rejected locally:** `kBackline` (a ranged body does not step closer to the enemies than the frontmost allied melee body): larp23 226 -> 203, fx2-meta 228 -> 230, fx-caster 252 -> 266 (deaths 7.6 -> 5.4) = 706 -> 699. Coordination through the shared fight record (`kTeamShare` on; a decisive engage posts the fight, allies within 4 of a live posted fight engage in every body's simulation): 211 / 235 / 262 = 708 vs 706 (not scrim-tested: its base lost).
   - **Positioning (replays, contact rounds = some own body within 5 of an enemy, 80 v32 games vs 80 Fish games):** share of contact rounds as the frontmost own body: our Cassi 25%, Stellar 30% vs Fish's Cassi 16%, Stellar 17% (their melee 25-30%); deaths per 100 contact rounds ours 0.5-1.3 per champion, Fish's 0.03-0.32. v32 fight batch deaths: 397 of 637 came from fights entered even or ahead and healthy; C&I 350 of 637 (`death_study.py --ver 32 --scrims 18k`). Candidate: `kBackline` (a ranged body does not step closer to the enemies than the frontmost allied melee body).
8p. **Second overhaul round (2026-10-18, late morning; v34 = version 25, v35 = 26): the agreed recommendations + v33 tinkering, run in parallel** (platform A/Bs one at a time, local judges and replay studies alongside). New batch `seed-rest.json` (top 9 x contest, interlock, monolith, rushbait_v2, expanse): **v32 26/45** (`scrims-2026-10-18o`: expanse 9, interlock 7, monolith 6, contest 2, rushbait 2). AlphaSlop fell below us (rank 10): reruns of the fight / mixed batches use 9-team copies of `18k` / `18l` (45 games each; v32 baselines 8 and 24).
   - **Who damages whom (summaries v30+, 15 of our games, 18 of Fish's; `championDamageTaken` per enemy champion = our damage on that target):** damage per kill ours 3.4k, Fish 1.3k. We hit Issac (900 HP, the melee half in front) 2.5k a game and Cassi (700) 1.1k for 1.0 C&I deaths; Fish 2.1k / 1.6k for 2.47 (either body's death kills both, Cassi is the cheap kill). 23% of our damage goes into Ren (reflects 0.2 x Focus per hit taken) for 0.5 deaths. Our Ren takes 5.7k and deals 1.7k (Fish's Ren 2.5k / 4.3k, 0.28 deaths).
   - **`kTargetScore`** (fight.cpp `target_score`, used by the engage order, basic attacks, spells, answer poke and leftover attacks): kill value per health, C&I x2 (the lower one of the pair first), Ren x0.6. Local 215 / 228 / 242 = 685 vs 687 (deaths 5.0 / 5.1 / 6.6 vs 5.3 / 4.5 / 6.7): neutral, as expected against Forge-family opponents. **hybrid-v35 = version 26.** A/B (note: a target change alters the *enemy's* health first, so `first_divergence` blames the opponent for target-choice changes; only round-0 divergence marks a real resubmission, here Sneaky and Univ): **fight 8 -> 10/45** (`18s`; own flips 0, 18 identical), **mixed 24 -> 20/45** (`18t`; own -4/+1: stampede procless 1080-720 -> 0-1080 with farm 0 and Nyx, pilgrimage Mite and Nyx; deaths on stampede fell 6.3 -> 5.6 a game, the lost games lost the race to the gem block), **rest 26 -> 24/45** (`18u`; interlock 7 -> 4: own Boost and Nyx). **58 -> 54 of 135: rejected.** Ranked today: v32 34/50 (68%), v34 9/20, v35 11/25; ladder rank 10 -> 14. **Version 27 = hybrid-v32 again** (11:43 UTC); fresh v32 baselines rerun on all three batches (Sneaky and Univ resubmitted).
   - **Head-to-head vs v32 (user: opponents improve too, so check for regression directly; 14 contact maps x variants 0-9 x 2 sides = 308 games, parity 154, about +-9):** **v33 182** (59%; stampede 19/22, lanes 17, corners/interlock/swirl 15), v34 167, **v35 134** (44%: a real regression), v36 154 (the top-team enemy model costs the simulator its edge). v33's platform A/B (37 -> 32/100) had 6 changed opponents in the mixed batch: **retest v33 against the refreshed v32 baselines** (queued: resubmit after the refresh, same three batches).
   - **Self-play (assessment, not started):** the head-to-head ranked v35 (44%) the way the scrims did; if the v33 retest confirms its 59%, self-play is a validated judge and opens (1) **league tuning of the v33 line**: CMA-ES over the simulator's ~8 constants (`kSimDecisive`, engage / retreat margins, tail and health weights, press ratio, wounded share, radius) with fitness = head-to-head vs v32 and v33 plus the Forge trio (league: a candidate must beat the frozen versions, not just the last one, so it cannot cycle or exploit one bot), 308 games per opponent, sharded like `forge_tune` (~4-5 h on the Mac, half with the laptop); (2) every new structural change judged by head-to-head first, scrims second; (3) self-play games as training data for the simulator's dynamics (who presses, who is engaged), which the calibration showed is where it is wrong. Limits: self-play shares our blind spots (the top teams hold position 45% of contact rounds, Forge-family bots 30%); scrims stay the final judge.
   - **`kCasterRange4`** (ranged bodies with a range-4 spell close only to 4, never to 3 for a basic attack): quick loop 54 vs 63/84, collision 5 -> 1 of 6. Rejected.
   - **v34 = version 25** (scrim-only tests): Stellar four (`kFourStellar` 2, `kFourStellarMaps` swirl; interlock left out: v32 wins it 7/9 and Stellar is 100 rounds slower solo there) + shared focus (`kTeamShare`, `kTeamShareSkipMaps` swirl) everywhere else. **Fight 8 -> 5/45** (`18p`; elkring 3 -> 1, eight 2 -> 1; swirl 0 -> 0 with mean score ~220 -> ~340), **mixed 24 -> 22/45** (`18q`; stampede 7 -> 4 with farm 0-10 in the lost games: reading allies' bags for team gems breaks the caster map; corners 2 -> 5 mostly against changed opponents); rest stopped after 3 groups (`18r`). Rejected; Stellar on swirl might deserve a lone retest (scores up, no wins).
   - **Opponent model (`tools/opp_model.py`):** next-round intent (approach / hold / retreat) of every champion of a modelled team in contact (enemy within 6), features the simulator has. **Top-10 teams (348k samples, games vs v30+): hold 45%, approach 27%, retreat 28%.** The simulator's rule (press when their strength >= 0.8 x ours) says press 69% of the time; they approach in 34% of those rounds. Held-out accuracy: hand rule 0.37, depth-3/4 tree 0.46/0.47, gradient boosting 0.51. Tree: not ahead locally (strength within 5 <= 1.14 x ours) -> adjacent hold, below 45% retreat, else melee retreat / ranged hold; ahead -> below 27% retreat, below 40% or adjacent hold, else melee approach / ranged hold. Local opponents (larp23 / fx2-meta / fx-caster vs v33, 943k): 31 / 30 / 40%. **Our own bodies (v32-v33, 174k): approach 30%, hold 32%, retreat 37%; when locally ahead we retreat 31% of rounds, the top teams 20%.**
   - **Simulator variants (local, wins of 924 vs v33 706 / v32 687):** top-team enemy model (`kSimOppModel` 1) 676; enemy model fitted on the local opponents (2) 704; allies as our bodies actually move (`kSimAllyModel`, `--ours` tree) 675, with the local enemy model 642; plan search (`kSimSearch` 1: first plan x two continuations, max) 54/84 quick (max over continuations favours plans with more options; 13% decisive verdicts, fuel 42k a decision); rollout search (`kSimSearch` 2: one round of my plan, then the top teams' policy) 665 / 667; simulator for retreat and back-off only (`kSimMode` 2) 655 / 663; per-plan calibration (`kSimCalib`) 51/84 quick. **Nothing beats plain v33 locally.** Simulator stats (64 games): v33 gives a decisive verdict on 27% of calls, drops 14% (fuel, nothing to simulate), mean 29k fuel per call (p90 49k).
   - **Calibration (v33 vs larp23, 58k decisions; predicted vs actual over 3 rounds, by the move made):** engage: my health lost 109 vs 33, enemy health lost 259 vs 102, enemy deaths 0.13 vs 0.05; hold: 85 vs 55, 243 vs 146; retreat: 119 vs 28, 91 vs 65. The forward model overstates every exchange 2-4x (all units in the set fight at once, enemies press), most of all our losses while backing off. Rescaling the score per plan does not fix it (51/84): the error is in the dynamics (who presses, who is engaged), not the scoring.
   - **Branch attribution (v32 local, 91k contact turns):** when ahead by its own estimate a body engages 60% of turns (steps toward 69% of those: the chase), falls through to farming 29%, leaves poke range 5%; even: falls through 41%, leaves poke 22% (97% steps away), engages 16%, answers poke 14%. **`kPokeStand`** (even or ahead and >= 50% health: engage the poker instead of leaving): 686 / 687 (adv 1.0 / 1.25) vs 687, neutral locally.
   - **Contest (2/9 vs the top 9):** 65.8 deaths a game (468 of 592 entered even or ahead and healthy; C&I 25), our farm 0 in 7 of 9 games. Replays: our third clear at round 362 vs our opponents' 89 (Fish 41, which wins 64 kills to 3 deaths a game and 137-11 even when behind in numbers); solo our third clear is at round 52, so the camps (all around the middle) are lost to the first fights. Squad mode already runs all game there (v27).

8q. **Simulator dynamics from data (2026-10-18, early afternoon; local only, nothing submitted).** v33 was resubmitted meanwhile as version 28 for its retest (fresh v32 baselines: fight 9/45 `18v`, mixed 18/45 `18w`, rest 25/45 `18x`).
   - **Tool `tools/sim_calib.py` + `tools/sim_port.py`:** `dump` makes `bots/hyb-dump` (simulator on; one SIM line per decision = start state of every body + the bot's predicted health per plan, integer-formatted into one buffer: printf with floats ran out of fuel mid-line and broke the bot), `games` (dump bot vs opponents, contact maps, sharded), `join` (replay outcomes of every body after 3 / 6 / 10 rounds + my actual first move), `validate` (the Python port reproduces 99.99% of the bot's predictions), `eval <dynamics>` (calibration and per-decision correlation under the plan actually taken; `--horizon`, `--rounds`, `oracle` = damage model on the true positions). Data: 448 games of v33 vs larp23 / fx2-meta / fx-caster / v32 (variants 0-3), 450k decisions.
   - **Where the 3-round "overstatement" sits:** bodies adjacent at the start are calibrated (actual / predicted 0.8-1.0); bodies 4-7 tiles from the nearest opponent are predicted to lose ~120 health and lose 10-60. With the true positions (oracle) the overstatement stays (spells at full reach rarely land), so it is not the movement model. Best learned predictor (gradient boosting on state + simulator outputs, held-out games): net swing r 0.30; the simulator 0.17.
   - **Fitted dynamics D** (`kSimEngageR` 4: bodies farther than 4 from every opponent sit the horizon out; `kSimOtherBudget` 1; `kSimSpellCut` 1; all in hybrid2, off): 3-round totals calibrated by plan (retreat: own loss 217 -> 60 vs 54 actual; hold: deaths 0.030 vs 0.031), more decisive verdicts (32% vs 27%), more engage verdicts (20% vs 13%). **Games: no gain.** Head-to-head vs v32 (of 308): v33 182, control `hyb-s33` (hybrid2 + simulator = v33's logic) 165 (code layout alone moves it ~15), D 174, D + my budget 1 161, engage cut alone 161, D + decisive 0.25 / tail 1.0 / health 1.0: 164 / 173 / 167; vs v33: control 168, the whole D family 140-144. Forge trio: v33 706, control 699, D 702.
   - **Why: the horizon.** v33's 3-round predictions match what happens over 6 rounds (enemy health lost 174 vs 127, ours 195 vs 149, deaths 0.063 / 0.056 and 0.087 / 0.090) and over 10 rounds in health (174 / 170, 195 / 214). The far bodies do arrive, and a lost fight keeps costing. The "2-4x overstatement" of 8p compared the model with the wrong horizon, and the inflated model works as a cheap 6-10 round forecast; dynamics calibrated to 3 rounds forecast the wrong thing. Against the 6-round outcome no variant beats the base dynamics (net r 0.16-0.19 vs 0.18). **Settled: keep v33's dynamics**; a better forecast needs a longer horizon (fuel: v33 averages 29k a call over 3 rounds) or a learned value of the state at the horizon, judged by `sim_calib.py eval --horizon 10` first, then head-to-head.

8r. **v33 retest, larp policy, the map-agnostic bot (2026-10-18, afternoon).**
   - **v33 retest (version 28, 12:42-14:09 UTC):** scrims 52 -> 49/135 (fight 9 -> 10 `18y`, mixed 18 -> 17 `18z`, rest 25 -> 22 `18A`; our own changes gained 15, lost 20), ranked 24/40 (60%) vs v32's 42/65 (65%), same opponents 14/25 vs 21/30. **Reverted: hybrid-v32 = version 29 (14:09 UTC).** The local head-to-head (v33 182/308 vs v32; on all 17 maps 215/374) did not carry over to the platform.
   - **Let's LARP policy (user):** no new larp pulls (the teams merge before the sprint; pulling their newer code would be code sharing between two teams). The code we have stays usable (forge52/v21, v23, Forge 1-4.6 copies, vf3); our gains are measured against our frozen bases, and the live Let's LARP is judged only in scrims. Pulled versions: Forge 1-4.6 (10-17 afternoon), ladder v21 = forge52 + v21_config (10-17 late; base of hybrid-v25/26), v22/v23 (10-17 night; `opp-larp23`, hybrid-v27; every hybrid since v28 is ported from that frozen v23 source and ours since v31), vf3 (10-18 early; nothing ported).
   - **Unseen maps:** `tools/map_gen.py` (+ `map_gen.js`, engine MapBuilder: `Create(w, h, symmetry)`, `SetTeamASpawnArea`, `AddCamp(kind 0-4 = wolf / elk / gem / gold / monolith, x, y)`, `AddAltar/Wall/Hole/Bush`, `SetNumChampsPerTeam`, `VerifyIntegrity`, `Encode`; the builder stores one half and mirrors it) writes `maps_var/<set>/<set>-vNN.map26a`: development `gen` (60, open) + `genc` (40, `--dense`: corridors and water), held out `genb` + `gend` (40 each, judged once). `tools/map_profile.js` dumps any map's builder contents; `tools/map_features.py` computes draft-computable features (spawn walk, mirrored groups, gem groups, monoliths, contested groups, gold race, open share). Real maps: 62-98% walkable, 1-18 altars, 3-21 groups (one half).
   - **`kMapAgnostic`** (hybrid2, off; `bots/agnostic` = on): no table keyed by map id / layout key (map rules, per-map overrides incl. the forge_tune FARM values, seed table, Stellar / four-Stellar maps, kite / fight-build / disengage / team-fight / skip maps); `apply_feature_rules()` + `kAgn*` switches instead. **Found: on any map it does not know, the table bot also turns its team fight layer off** (kTeamFightMaps lists the 14 contact maps), i.e. the sprint bot on new maps.
   - **Baseline (agnostic = tables off, team fight on, monolith races squad all game):** generated maps vs larp23 / fx2-meta / fx-caster / v32 (of 120): hybrid2 66 / 73 / 107 / 59, agnostic 67 / 66 / 104 / 53; real 14 contact maps (of 308): hybrid2 218 / 230 / 239 / 154, agnostic 193 / 202 / 246 / 124: **the tables are worth ~25-30/308 on the maps they were fitted on** (interlock 1/22, monolith 4, corners 5 without them; expanse 0/22 vs v32 and v33: ~30% slower farming, not a crash). All 17 platform maps (of 374): vs v33 hybrid2 159, agnostic 145, agnostic + simulator 146; vs v32 v33 215, agnostic 137, agnostic + simulator 170. On generated maps the worst and best thirds share their features (size, walk, groups, monoliths): losses come from fights (deaths 4.5 vs 3.2, kills 3.9 vs 7.5), not map types.
   - **Feature rules (development sets vs fx2-meta / fx-caster / v32, of 600; real 17 maps vs fx2-meta / fx-caster / v32 or vs fx2-meta / v32):** health-first build (the table's plan) where walk <= 50: 369 vs 374, real 664 vs 671; everywhere: 369, real 675; team fight off: 374, real 651 (keep on); cooldown window 4 everywhere: 365, real 335 vs 359; Stellar fifth always: identical (no generated map has walk > 100); fight build everywhere: 357, real 353; kite 100 only where walk > 60: 376, real 373; **kite 100 everywhere (ranged bodies kite groups dealing 100+, the table's value on expanse / ambush / collision): 417 vs 374 (discordant 49/31, 23/16, 49/31; gems by r250 322 -> 364), real 356 vs 359; held out (genb + gend, of 480): 341 vs 279 (fx2-meta 94 vs 70, fx-caster 144 vs 130, v32 103 vs 79; discordant 102/40), ~250 rounds faster. Adopted: `kAgnKiteDps` 100** (the agnostic bot now beats v32 103-57 on unseen maps).
   - **Next for the sprint bot:** submit-ready candidate = `bots/agnostic` (or hybrid2 with tables + agnostic fallbacks on unknown maps: team fight on, kite 100); more feature rules judged the same way (agnostic + simulator with kite, opening / ward plan from main-bot's draft-turn inference, gold-race classification on maps whose gems sit in big groups: gen-v30 lost to larp23 both sides); new sprint maps: `./cambc maps pull`, `tools/new_maps.py`, then scrims.
8s. **Map-agnostic sprint bot, terrain in the simulator (2026-10-18, evening).**
   - **Auto mode:** `cfg::kMapAgnostic` is now a runtime flag set in `World::init` from `kAgnosticMode` (0 tables everywhere = v32, 1 agnostic everywhere = `bots/agnostic` / `hybrid-v37`, **2 = hybrid2 default: tables only on the 17 known layouts `kKnownLayouts` (map_key), agnostic on any other map**). Known maps: 34/34 solo games identical to the old hybrid2 except 3 ending a few rounds apart (code layout / fuel), head-to-head vs v32 40/84 (parity 42); generated maps: identical to agnostic.
   - **Table ablation (agnostic + one table back, vs v32, 17 maps x variants 0-9, of 374):** agnostic 130, + seed table **165 (+35)**, + build rules 142, + Stellar-fifth table 137, + fight-build maps 133, + disengage 128, + FARM overrides 126; hybrid2 187 (= v32, 11/22 on every map). The seed table is best-of-40 selection of a target-jitter seed per map: on unseen maps fixed seeds do nothing (gen vs idle, mean end 422 for seed 0 vs 423-425 for five seeds; per-game spread ~30 rounds, best of 6 seeds -15), so it cannot be carried over; target-order luck is small on new maps.
   - **Agnostic win rate is flat across map types** (vs v32 / larp23 / fx2-meta on 160 generated maps: 0.57-0.69 by walk, size, team size, openness, gem groups, monoliths, altars): no weak type to segment on.
   - **Rejected for agnostic mode (generated dev maps gen + genc vs 3-4 opponents):** kite 60 (365 vs 364/600) / 150 (320), build walk 30 / 60 (356 / 356), stronger contested penalty (334), stronger enemy-side penalty (362, deaths -25%), team join (no-op without the shared fight record), four-pick Stellar for Ren (+20/336 on 4-player dev maps, -2/640 held out: noise), for Ryth / Varg (-3 / -10), five-pick Tavi for Ryth (285 -> 209/360), Marcella fifth (206/360).
   - **Simulator in agnostic mode (`kAgnSim`: sim only where `kMapAgnostic`):** dev +31/800 and +25/800, held out gene/genf -9/640, fresh geng/genh +5/800 (+52/3040 overall, none of it tuned). **Fuel:** the sim ran out of fuel in 154 of 1600 generated-map games (314 fuel-outs, mostly maps under 2800 tiles: crowded fights, one simulated round of 12 units costs more than the 30k floor); agnostic without it: 0. A per-pair fuel check in `play()` (kept in hybrid2) cut it to 112 games (dev 561 vs 539, held out 537 vs 531); floors 60k / 45k (`kSimMinFuel` / `kSimFuelFloor`) to 52 games (dev 559, held out 532): the rest of a crowded turn after the sim also overruns. **Sim stays off for the sprint** (held-out gain +1..+6/800, v33's platform record negative, fuel-outs remain); next: find where the remaining fuel goes (crowded turns after the sim) before retesting.
   - **Terrain in the simulator (`tools/sim_terrain.py`, offline on the 8q decision dumps + each game's map; `sim_calib.py games --maps genc` adds dense generated maps):** the base simulator's space is pairwise Chebyshev distances. Diagnosis (45k decisions on real maps, 6-round outcome): walls rarely matter (the nearest enemy's walk = Chebyshev in 94% of decisions; with a detour our deaths are under-predicted 0.021 vs 0.047); **hidden pairs matter: with any pair out of sight we die 21% more than predicted** (0.089 vs 0.108; in the open the sim over-predicts, 0.090 vs 0.082). Terrain dynamics in the mirror (`TerrainSim`: melee walking distance, ranged Chebyshev with line of sight else walking distance; targets only what it sees (bush clusters, walls, sight 8) until adjacent; retreat room from a walking field of the opponents): walls neutral, vision gating **worse** (net r 0.18 -> 0.17, deaths in hidden setups 0.067 predicted vs 0.108), room neutral. **Cause: enemies not in the state at all.** From replay ground truth: with 2+ unseen enemies within 8 our deaths are 0.201 vs 0.081 predicted, with an unseen arrival within 4 0.168 vs 0.058; the expected number of unseen enemies within 8 = (enemies not accounted for) x rate(share of the walkable tiles within 8 my vision misses), rate 0.05 (open) / 0.09 / 0.12 / 0.175 / 0.375 (60%+ hidden). **Fog prior** (`add_phantom`: one phantom = the strongest known enemy scaled by the expected count, 4 tiles from my bodies, pressing in): x0.5 calibrates deaths where fog is high (0.097 vs 0.091; base 0.058), net r 0.18 -> 0.19 overall, 0.19 -> 0.21 in fog; holds out of sample on genc dumps (0.027 vs 0.028) without a correlation gain. C++: `kFogEngage` (+ `kFogEngageMul`: the engage rule counts unseen reachable enemies with weight rate x mul, Forge's `kUnseenEngageWeight` slot) and `kSimFog` (+ `kFogMul`, `kFogCap`, `kFogDist`), occlusion from the champion's own `vision::visible_tiles()` each turn (`World::occ8`); the engine's `visible_tiles_from(pos)` / `bitboard::shadow_cast` give exact sight for later vision models. **In games both lose** (dev vs 4 opponents, of 800: agnostic 539, fog engage x1 / x2 / x4 530 / 518 / 501, sim 564, sim + fog x0.5 / x1 536 / 544; fresh geng/genh: sim + fog x1 540 vs sim 536 vs 531): acting on calibrated danger makes the bot cautious and costs farm, as the calibrated dynamics did in 8q. Kept off as the basis for after the merge (judge it against real teams, who may punish exposure more than the Forge-family local opponents).
   - **Platform:** fresh v32 scrim baselines `18aa` (fight 9/45), `18ab` (mixed 21/45), `18ac` (rest 24/45) = 54/135; `hybrid-v37` (agnostic everywhere) submitted as **version 30** (16:38 UTC) for a paired rerun of the same batches (agnostic vs real teams on known maps): **54 -> 35/135** (`18ad` fight 9 -> 5, `18ae` mixed 21 -> 14, `18af` rest 24 -> 16; ours gained 8, lost 20; pilgrimage 3 -> 0, monolith 6 -> 2, interlock 5 -> 2, lanes 5 -> 2, elkring 4 -> 1): on their own maps the tables are worth more on the platform (-14%) than locally (~-9%), which is why the sprint bot keeps them on known layouts. Recent ranked v32 (15:00-15:50 UTC): 12/30.
   - **Sprint bot: `hybrid-v38`** = hybrid2 (`kAgnosticMode` 2: v32 on the 17 known layouts, agnostic + kite 100 + team fight elsewhere; sim and fog off), verified identical to hybrid2 on known maps (34/34) and to agnostic on generated maps. **Submitted as version 31 (17:38 UTC).**
8t. **Arena self-play (lineups, micro) and the aggression map (2026-10-18, evening).** User ideas: champions fighting on an empty map to learn counter-picks and attack / move order, and an aggression score per cell to place champions on unknown maps. All switches below are in hybrid2, off (hybrid2 = v38: 34/34 solo, 102/102 vs larp23).
   - **Arena (`tools/arena.py`, `tools/arena_map.js`):** 30-36 x 30-34 open maps mirrored in x, no camps, a few bush / wall strokes; both pick masks written into the map as holes on the border rows, so one binary (hybrid2 + `kArena`) plays any matchup. `kArena` 1 = brawl (engage the best target in sight, never retreat), 2 = our real fight rules; bodies walk to the map centre, then to 4 tiles off the enemy spawn. Score = health share left at round 68 (contact ~r10, resolved by ~r40, first respawn >= r75). ~0.3 s a game.
   - **Lineups (brawl, random pairs both sides; 5v5 3000 games, 4v4 and 3v3 1600 each):** champion value is **additive**: per-pick strengths predict the held-out winner 80-82% (R2 0.54-0.60); 55 pairwise counter terms add nothing (R2 +0.01, winner accuracy -0.01). Order (5v5): Stellar +0.14, Ryth +0.13, Varg +0.12, Willow +0.11, Prism / Marcella / Tavi ~0, Ren -0.05, Vesper -0.09, **C&I -0.16**, Vendetta -0.20 (4v4 / 3v3 the same). No counter-picking exists to exploit, and our five carries the two weakest brawlers. **In full games the brawl-strong lineups lose** (`kDraftSwapFrom/To`): generated maps vs v32 / larp23 / fx2-meta / fx-caster (of 200 each): agnostic 113 / 122 / 127 / 177, Willow for Ren 97 / 109 / 96 / 163, Willow for C&I 66 / 74 / 71 / 146, Willow + Prism for C&I + Ren 48 / 65 / 62 / 139; real contact maps vs larp23 (of 308): v38 213, 181, 162, 111. Gems by r500 777 -> 729 / 679 / 652: C&I's two bodies are a farming pick, and farming decides.
   - **Micro (same lineup both sides, 200 arenas x 2 sides; brawl base):** target rules (`kTargetRule`): damage per health 74-95 (z -1.6), lowest health 13-9 (nearly the current rule), nearest 77-122 (z -3.2), ranged first 79-114 (z -2.5), `kTargetScore` 50-47: **the current target choice is as good as any**. Spell order (`kSpellOrder`) neutral (16-12, 90-75); no team focus 93-70 (z +1.8). **Turn order (`kPriorityRule`; hybrid2 sets none):** melee first 66-125 (z -4.3), **ranged first 114-76 (z +2.8), ready stun first 117-77 (z +2.9)**; on top of our real fight rules it shrinks to 102-93 / 103-91; full games: generated maps (of 800) 529 / 543 vs 539, real maps vs larp23 + fx2-meta (of 616) 434 / 427 vs 451, head-to-head vs v32 149 / 114 vs 147: **rejected**. **Our engage / retreat rules beat the brawl 156-44 (z +7.9; deaths 1080 vs 1940).**
   - **Aggression map (`tools/aggro.py`, 3000 platform games, both teams, own-team frame):** contact / PvP death rates per cell are predictable on a map left out (weighted Spearman, 16 maps): contact 0.77 (distance-to-enemy alone 0.67, mid-path 0.72), deaths 0.59 (0.54 / 0.56); the model is mostly walking distance to the enemy spawn over map scale. By Chebyshev distance to the enemy spawn / spawn separation: contact 0.35 and 5.2 PvP deaths / 1000 champion-rounds at 0.4-0.5, 0.6 deaths at 0.9-1.0. Opponents do **not** place champions by role (every type sits at median 0.60-0.67 of the separation; 13-23% of their time past the middle vs our 11-17%). **`kDangerPlace`** (group score x (1 - 0.3 x tent(0.45, +-0.35) x fragility): role-aware / uniform / strong role) on generated maps vs 4 opponents (of 800): 526 / 506 / 522 vs 539, fewer deaths, fewer wins: **rejected** (caution costs farm, as in 8q and 8s).
   - **Conclusions:** self-play on an empty map measures what beats our own fight code, not what wins games: lineup strength and turn order both reverse or vanish once farming and real opponents enter. The arena stays useful as a fast regression test for fight-code changes (2-sigma effects in 400 games, ~2 min) and, with camps added, as a cheap mini-game; the aggression map is better spent where it costs no farm (ward spots in the contact band, the safest altar for a big bag).
8u. **Self-play with fast checks, camp / group search, hybrid-v39 = version 32 (2026-10-18, night).** User: run the self-play with fast checks (my 8t suggestions), fewer iterations, push, validate with scrims (50 groups).
   - **Fast check (`arena.py fight`):** each candidate (hybrid2 + `kArena` 2 = our real fight rules) meets an opponent on the same 150 arenas from both sides (same lineup both teams), paired against the base; ~1 min per 300 games. Opponents: our base rules (self-play), the top-10 movement tree as a policy (`kFightPolicy` 1), the brawl (`kArena` 1). **Mini-game (`arena.py game`):** arena maps with camps and an altar per side, the normal bot (`kArena` 3, default draft), 450 rounds, value = banked + bag/2 from the decoded replay (any opponent): ~1.7 s CPU a game, as much as a full generated-map game, so not a fast check (built, not used for decisions).
   - **`kFightPolicy` 1 (the top teams' tree as our policy): 12-138 (z -10)** vs our rules: ranged bodies only "hold" and never commit.
   - **Round 1 (self-play, 150 arenas):** `kRetreatAdv` 0.7 -> **0.5: 95-53 (z +3.45)**, 0.9: 65-84; engage advantage 1.2 / 1.7, danger fraction 0.7 / 1.0, engage min HP 0.3 / 0.5: neutral. **Round 2:** retreat 0.3 / 0.4 / 0.5: self-play +1.6 / +1.6 / +3.45 (z), vs brawl -2.4 / -1.4 / -0.7, vs top-team tree neutral. Full games: 0.4: generated maps (of 800) 571 vs 539, real contact maps (vs larp23 + fx2-meta + head-to-head v32, of 924) 613 vs 598; 0.5: 540 / 632 (head-to-head 165 vs 147). **Round 3:** **`kAssistAdv` / `kCasterAssistAdv` 1.0 -> 0.8: 90-54 (z +3.0)**; poke stand, C&I danger 0.45 / 0.75, Cassi never initiates, kill chase 3, lethal spell first, linked focus bonus 1.0 / 2.5: neutral; retreat radius 4: -1.8.
   - **Candidate = retreat 0.5 + assist 0.8:** arena **99-50 (z +4.0)**; quick full games: head-to-head vs v32 **178 vs 147/308**, vs larp23 207 vs 213, generated maps vs v32 121 vs 113 and vs larp23 133 vs 122/200: +44/1016. **hybrid-v39 = version 32 (~21:50 UTC)**; hybrid2's defaults set to it. Map fallback verified: v39 plays identically to `agnostic` on 200 generated-map games and to hybrid2 on real maps (tables only on the 17 known layouts).
   - **Scrims (50-group budget; top 8 = ranks 1-8: Fish, Nyx, Mite, procless, Sneaky, hello, Univ, Pantheon x fight / mixed / rest, `replays/seed-top8-*.json`):** v38 baselines `19`, `19b`, `19c` (24 groups, created before the submission; all 120 games played by v38), v39 `19d`, `19e`, `19f`: **40 -> 37/120** (fight 3 -> 3, mixed 20 -> 17, rest 17 -> 17; ours gained 8, lost 11; no opponent changed). By map: interlock 2 -> 5, elkring 1 -> 2, packs 0 -> 1, corners 1 -> 2; monolith 5 -> 2, collision 7 -> 5, lanes 6 -> 4, fragment 2 -> 0. Farm 31.3 -> 32.1, deaths 12.1 -> 13.1 a game (fight maps 13.9 -> 15.1). Within noise (sign test z -0.7); **kept live** (user: the new top teams are much stronger; judge over ranked games too). Revert = `./cambc submit hybrid-v38`. (Process note: the user wanted the scrims spent on the new bot after uploading, not on fresh baselines.)
   - **Camp / group-attack search (agnostic, solo race vs idle on gen + genc, 200 games each):** recruit cost alone 8 / 25, rally wait 8, camp margin 0.10, camp model 2 (splash / radius spells, Varg shield), share by bodies, carry capture 1: all within +-4 rounds of 413; squad for the first 150 rounds +21 rounds slower. Contact (vs larp23 + v32, of 400): camp model 2 248 vs 254, share by bodies 236: **rejected**; the camp logic stays.

8. **A stronger co-op protocol:** one rendezvous group per team (the lowest help-claimed id), with joiners committed until it is cleared. This is needed for rows-like maps.
9. **Calibrate the estimator:** compare `cleared` telemetry (`hp_lost` vs `pred`) and fit `sim_dmg_fudge` per camp type.
10. **Opponent pool:** partly done. `opp-locker` and `opp-hunter` exist, and every frozen `main-vN` is kept. Meta-deck bots `opp-meta1` and `opp-meta2` now exist (7g) but are not yet in `POOL`.

### Engineering rules
- Wrap each turn in try/catch, and check `can_*` before every action.
- Check `is_visible()` before any live getter on another unit.
- Snapshot objects (`ward`, `altar_lock`, `buff_collection`, `ability`) go stale. Re-query them each turn.
- Use the `_into` bitboard variants with scratch buffers so nothing is allocated in hot paths.
- Draw a debug overlay of goal lines and stand tiles in replays. It is the fastest way to catch micro bugs.
