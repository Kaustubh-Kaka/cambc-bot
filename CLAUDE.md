# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

C++ bot for **CAMBC 2026a**, a MOBA-style game (draft champions, farm camps, tribute gems), plus Python tooling that tunes and evaluates it.

## Read first
- **SUMMARY.md** is the condensed rules + API reference. §12 lists engine-verified rules and fuel costs. Use it instead of `GameRules.md` / `BotAPICpp.md`, which are large (grep them for edge cases only).
- **STRATEGY.md** holds the architecture, roadmap and a running log of experiment results, with every adopted version and why. Update it when you finish an experiment.
  - **Start with its "Current status" block (§4)**: the latest bot, the platform record, unmerged work and the **ordered TODO list** (latest log entries 7w–8c).
- `report-v3.md` is an older external analysis, trimmed to its verified parts.

## Commands
Run everything from this directory: `./cambc` needs `cambc.toml`.
```
./cambc build <bot>                                   # bots/<bot>/src/*.cpp -> wasm (~3 s)
./cambc run <A> <B> --map <m> [--rounds N] [--statistics s.json] [-o dir]
./cambc maps pull                                     # refresh maps/ with the platform's current pool (17 maps since 2026-10-16); then map_variants.py --maps <new> and add ids to map_tune MAP_IDS
./cambc login                                         # (user, interactive; 7 days) enables the platform commands below
./cambc ladder --json | matches list --team <id> --kind ranked --json [--cursor c] | matches download <id> -o d | matches summary <id> --json -o f
./cambc match-groups create <team id> --maps a,b,c,d,e  # 5 unranked scrims; uses the team's shared quota: only with user approval
python3 tools/variant.py <name> "p.x = 1;" .. [--deck ..] [--no-table] [--src main-bot]  # candidate bots/dev-<name> = main-bot + param lines (deck3: write src/deck3_gen.hpp)
python3 tools/harness.py <A> <B> [--maps ..] [--tag t] [--telemetry]    # all 17 maps x both sides, ~15 s
python3 tools/pool_eval.py <cand> <incumbent> --paired [--set v3] [--shard i/n | --report]  # opponent pool: v4 (default) = 9 harder opps (rep2 replicas, main-v11/v12...), 306 games/bot, ~2 min/bot: judge here; v3 = 11 opps, 374 games (saturated: regression guard); --paired = per-game sign test; matches/pool/main-v15 holds the v15 baseline (245/306)
python3 tools/make_replicas.py [--list] [--src bots/main-vN/src --prefix rep2 --only tank ward]  # platform-archetype opponents; a new --prefix = a new generation (rep = v8 code, pool v3; rep2 = v12 code, pool v4)
python3 tools/pool_maps.py <bot> .. --opp <opp> ..   # per-map breakdown of finished pool games
python3 tools/platform_pull.py pull [--losses-first] [--no-bundles] [--top N] [--team id]  # our platform games: list rows + summaries (+ replays), incremental
python3 tools/platform_pull.py import [files]         # the user drops website downloads in replays/inbox/: match-group/game zips, lone .repl26a or summary .json, .camstat (converted via `matches summary <id>`, 1 request each) -> replays/platform, meta built offline from replay + stdout (side from drafts if no stdout), duplicates skipped; files -> replays/archive
python3 tools/platform_pull.py report [--by map|opp|ver] [--since ..] [--matches] [--meta]  # record, us vs them, fuel exhaustion, opponent picks
python3 tools/platform_maps.py [--maps ..]            # per-map strategy: how teams that beat us play (bags, camps, gold, openings, deaths)
python3 tools/stats_events.py <stats.json|summary.json.gz>  # per-team profile from 2.2 statistics events (local or platform)
python3 tools/heldout.py <cand> <base> [--maps ..] [--originals] [--opps ..] [--shard i/n]  # paired comparison on held-out map variants 15-19 x 4 opponents
python3 tools/death_study.py --ver N [--losses] [--map ..] [--scrims f] [--list]  # every death of ours: killer, activity before it (fleeing/recalling/camp trip), first contact (HP, numbers), gems lost
python3 tools/trip_stats.py matches/<tag> | replays/platform --ver N  # camp trips from our telemetry: share cleared, rounds lost on failed trips, endings (drop/stuck/disengage..)
python3 tools/econ.py --ver N [--losses] [--source scrim] [--scrims replays/scrims-<date>.json] [--map ..] [--by-map]  # replays, both teams: farm rate, gems by r150/300/500, gems per pickup, tributes/bag, dead share, cohesion (the first thing to run on new platform games)
python3 tools/team_shape.py [--since ..] [--losses] [--ids ..]  # replays: cohesion, spread, enemy-half and idle time, roles per champion (us vs them)
sh tools/status.sh                                    # progress of background jobs (pool_eval, map_tune mt5, platform pull)
python3 tools/replay_stats.py <dir|replay>            # decode any replay: winner, scores, both drafts, score timeline (needs node)
python3 tools/replay_units.py replays/platform [--per-match --deaths] [--version v11]  # per-round state of BOTH teams -> tributes, deaths, locks, wards, builds; us vs them (STRATEGY 7l)
python3 tools/train_es.py --tag <t> [--resume] [--race 5 --opponents <hardest first> ..]  # CMA-ES over cfg::Params; --race = early rejection, --cand-prefix for a 2nd concurrent run, --space pvp = PvP knobs only
python3 tools/map_variants.py --n 20                  # near-copies of each map (engine MapBuilder via node) -> maps_var/
~/miniconda3/envs/battlecode/bin/python tools/map_tune.py --tag <t> [--maps ..shard] [--resume]  # per-map CMA-ES on variants (racing, per-map patience) -> map_table_gen.hpp; --merge <tags> joins shards (STRATEGY 7i)
python3 tools/evolve.py search|best|validate|export --run <r> ..  # island GA (+ --algo cma) over new-feature params; git-synced islands; paired validation (README: Distributed search)
```
Results go to `matches/<tag>/` (results.csv, telemetry.jsonl, per-game dirs with the replay and `stats.json.gz`; read stats with `harness.load_stats`/`harness.find_stats`). There is no unit-test suite. A single 18-game harness run swings by ±3 wins from any code change (chaotic but deterministic), so judge candidates with `pool_eval.py`.

## Architecture (bots/main-bot/src)
- **Lifecycle:** `main.cpp` runs one persistent process per champion, plus a separate draft process from the same binary (`cambc::is_draft()`). State persists between turns.
- **`bot.cpp`:** the per-turn priority chain is shop → heal → fight champions → recall → bank gems → choose and fight a camp target.
  - Targets are scored by gems (+ `gold_weight` × gold) per turn, gated by `champ::estimate`, a closed-form clear estimate.
  - Shared-memory bytes 0–5: byte i belongs to champion i (ranked by champion type; Cassi & Issac make six bodies) and holds a claimed camp group; bit 7 means "help wanted" for a co-op clear. Bytes 6–7: the latest respawning camp group anyone saw, `(group + 1) << 9 | until/8` (`share_empty`, 7w).
  - Trip logic (7w–7z): a target's state is read with one spawn tile in view (`state_peek`); unreachable groups (plan da = de = 255) are skipped; while walking the target is re-scored every 5 rounds against groups whose path field exists (`retarget_gain` 1.5); stuck detection only counts turns spent on the target. `drop` telemetry says why a target was abandoned.
- **`champ.hpp`:** the champion kit, read from the ability API rather than hardcoded; `focus_main()` picks Strength or Focus items per champion.
- **`draft.hpp` + `plan.hpp`:** the draft process picks from the deck and computes a map plan (groups, ward spots, openings) passed to the champions through draft memory (STRATEGY 7r).
- **`mapcache.hpp`:** static map cache with deterministic camp-group ids, distance fields warmed with spare fuel each turn, and `step_along`.
- **`config.hpp`:** every tunable value and the deck. Generated headers override them when present:
  - `params_gen.hpp` (hand-edited + evolve export; `cfg::P` is a mutable `inline Params` initialised from it)
  - `deck_gen.hpp` (the deck)
  - `map_table_gen.hpp` (from map_tune: per-map param overrides and decks, selected at runtime by `mapcache::Cache::id()`; `cfg::P` is mutable)
- **Telemetry:** lines of the form `T|round|champion|event|k=v ...` on stdout. They are stored inside the replay zip, padded with NUL bytes, and parsed by `harness.read_stdout`.

## Bot directories
- `main-bot`: **the development line** = main-v15 + switchable options, all off by default (8c, each rejected or unproven locally): `party_max` (cap bodies per co-op group), `recall_quiet` (no recall N rounds after seeing an enemy), `avoid_mid` (skip groups near the map centre), `ci_pair` (Cassi follows Issac), `big_rally` (gem-scarce maps: monolith as a team clear; on only in the stampede map-table entry). Option code must not run while the option is off: an extra per-turn engine call shifts fuel and reshuffles games (8c). Older switchable flags searched by `tools/evolve.py` (`join_radius`, `pack_discount`, `hunt_*`, `endgame_guard`, `fire_tribute`, `aggro_redirect`) are off. Options that lost or did nothing on pools v3/v4 were **removed 2026-10-17** (8b; in git history): buddy, prio_mode, roles, cluster bonus, squads, fight_local, stand_ratio, tribute_guard, skip_behind, recall_safe, altar_weight, contest_slope, share_danger. Make candidates with `tools/variant.py` (bots/dev-<name>), judge them with `pool_eval --paired` (v4) against the latest main-vN.
- `main-vN`: frozen baselines; **main-v15 is the latest** (invisibleAgain version 4, submitted 2026-10-17: main-v14 + `shop_merge` + `sim_dmg_fudge` 1.2 (0.95 doubled camp deaths on the platform) + monolith rally on stampede; pool v4 245 vs v14 247, neutral; STRATEGY 8c). main-v14 = version 3 (v13 + re-pick fix, `sim_dmg_fudge` 0.95, no hunting, rows table entry = deck only, deck3 = C&I/Stellar/Ryth; pool v4 247 vs 236; STRATEGY 7z/8a). main-v13 = version 2 (v12 + stuck fixes, recall guard, `retarget_gain` 1.5, unreachable groups skipped, no disengage at spawn / from enemies in their spawn; 7y). main-v12 = invisibleAgain version 1 (main-v11 + the 7w trip fixes, `state_peek` + `share_empty`). main-v11 = weAreSoCooked version 7 (submitted 2026-10-16: abilities, draft map plan, bush-recall fix, damage stat per champion via `stat_retarget` + `build_force` 12, `bag_cap_safe` 70, `gold_weight` 0.1; STRATEGY 7s). main-v10 = version 6 (7q), main-v9 = version 5 (7o), main-v8 = version 4, main-v7 = version 3, main-v6 (pool v3 opponent). v9+ log `ver=N` on the `mapid` telemetry line (`cfg::bot_version`; bump it when freezing). **Every candidate must beat the latest one** (pool v4 --paired, v3 as a regression guard, + `heldout.py`) before adoption. Then freeze it as the next `main-vN`.
- `opp-*`: evaluation-pool opponents (keep them fixed so pool scores stay comparable): `opp-locker` places altar locks, `opp-hunter` chases champions, `opp-meta3`/`opp-meta4` (v8 code, platform meta decks), `opp-k2` (v3 code), `opp-rep-tank`/`-ward`/`-gank` (tools/make_replicas.py from v8 code), `opp-rep2-tank`/`-ward` (same archetypes from main-v12 code: pool v4).
- `dev-*`, `mt*-*`, `evo-*`: generated and disposable (gitignored; delete freely, the tools rebuild them). `starter-cpp` is the SDK starter. `probe`: rule and fuel probes.
- Removed 2026-10-17 (in git history): main-v1..v5, main-dev (model-driven draft), the pool v1/v2 opponents (d-tsr, d-tsv, opp-c*, opp-k1/k3, opp-meta1/2), wip-abil/wip-pre (merged into v11), and the draft-model and legacy platform tools (roster_*, round2_decks, fit_draft, draft_ml, draft_lomo, platform_games, deaths).

## Replays
- `.repl26a` is the engine's own event log; `tools/replay_decode.js` runs the engine wasm (fetched once per cambc version from `cambc mapeditor --no-browser` into `.cache/engine-<version>.wasm`) headlessly. **Each engine reads only its own replay format** (byte 10: 1 = 2.1.6, 2 = 2.2.2, 3 = 2.2.4): `replay_stats.wasm_for()` picks the engine per replay, so keep the older `.cache/engine-*.wasm` files. Seek to position `size`, not `size-1`, for the final state. Validated 18/18 exact against stats.json.
- `--units` walks the timeline with `ReplayNext` (seeking each position is quadratic) and records per-round unit state. Snapshot offsets are documented in the decoder. If the engine version changes, the size check fails: re-derive the offsets from the visualiser bundle (`cambc mapeditor --no-browser`, `assets/index-*.js`, tables `Nt`/`Jt`).
- Platform bundles contain only our stdout (no draft-process lines) plus the replay. The map file is embedded in the replay at byte 14.

## Engine version (cambc 2.2.4 since 2026-10-17; 2.2.2 since 2026-10-16)
- **2.2.4** (platform switched 2026-10-17): replay format 3, draft errors `draft_already_picked`/`draft_no_champion_selected`, champion type/team readable without vision (`identity()`); game logic unchanged (v14 vs v13: 34/34 games identical on 2.2.2 and 2.2.4).
- Installed with `python -m pip install --upgrade cambc --target .cambc-pip` (gitignored) and copied to `./cambc`; the previous binary is kept as `cambc-2.2.2`. Don't run `cambc init` in the repo: it rewrites .gitignore/cambc.toml. Init a scratch folder and copy over `sdk/`, `cmake/`, maps and the `sdk_version` line instead. The Windows laptop needs the same version (`cambc.exe`).
- **`--release`** (build and run): the platform's build, without debug_block and fuel-pause imports. `harness.build`/`harness.play` always use it (release builds live in `.cambc/build-release`).
- **`--statistics` is binary unless `--json` is given**, and the JSON schema changed (outcome/round under `match`, teams named "teamA"/"teamB", numbers as strings, per-champion numbers under `metrics`). Always read it through `harness.load_stats()`, which converts it to the old shape.
- **Replay formats:** 2.2.2 wrote format 2, 2.2.4 writes format 3 (byte 10 of the bare replay); the snapshot layout is unchanged (the `--units` decoder works on both).
- **Platform downloads ("match-group" zips):** 5 nested game zips, each with replay, our stdout (now including the draft's lines) and `team-x.fuel`. The fuel file is a 13-byte header (`a62leuf\0` + 5 bytes), then 8-byte records `(u32 fuel used, u32 0)`: 8 budget records (draft first 1M, draft 100k, play first 200k, play 100k, ×2), then one per process turn. A turn that ran out of fuel shows exactly 100000; the second field doesn't flag it.
- `run-batch` manifest rows now accept `--statistics path --json` (bot and map paths must be absolute). It is no faster than per-game `run`, so the harness keeps per-game runs.
- **Stale builds:** a `.cambc/` build dir from an older engine/SDK can play differently from a fresh build of the same source (8c: main-bot 203 vs a copy 245). After upgrading cambc, `rm -rf bots/*/.cambc` before any evaluation.
- **Build bug:** a bot's first `--release` build fails ("CMake did not generate compile_commands.json") until it has had one debug build. `harness.build` handles it; build fresh copies through it.
- **Statistics events** (2.2 JSON, local and platform summaries): tributes, deaths with cause/position, gem drops, `fuelExhausted`, wards, camp clears, buys, emblems; read with `tools/stats_events.py`.
- **Platform:** our team is **invisibleAgain**, a fresh team since 2026-10-17: id `b5f069f2-c9a8-4ab4-ba28-29256bdf24ac` (`platform_pull.OUR_TEAM`; the old weAreSoCooked id `5fe68a94-…` stays in `OUR_IDS` for games up to v11). Its submission numbering restarted: **platform version 1 = main-v12, 2 = main-v13, 3 = main-v14, 4 = main-v15**. The user downloads games from the website into `replays/inbox/`; `platform_pull.py import` processes them (game zips carry our stdout; server-errored matches have no 5th game). **Every platform game lives in `replays/platform/<matchId>/`** (meta.json = list row + `ver`/`side`/`source`, replay.repl26a, our team-x.stdout/.fuel, summary.json.gz, units.json cache; see the platform_pull docstring); raw zips are kept in `replays/archive/`. A match = 5 games; `matches list` rows are games. Ranked matches are queued every 10 min; unranked ones can be requested 30×/hour against any team (their current or an earlier version: website only) on chosen maps. Any team's games can be pulled (summary + replay). The CLI is rate-limited per account (a burst, then ~1 request/min across commands; downloads one at a time); the user can download games manually from each match page.
- The platform edited collision, corners, expanse and interlock on 2026-10-16; their map ids changed (`harness.MAP_IDS` current, `OLD_MAP_IDS` for old games; local maps are current). maps_var/ variants of those 4 maps predate the edit: regenerate before the next per-map search. Check new maps against a fresh scratch `init`.
- **Scrims** (`cambc match-groups create <team id> --maps ..`): one request per group, no rate limit hit for 5; save the batch's create outputs as `replays/scrims-<date>.json` (teamName -> {groupId, matchId}); `platform_pull import` then labels those games `source: scrim` with the opponent's name. Our ladder rank: page 2 of `ladder --limit 100 --page 2` (rank 157 on 2026-10-17).

## Non-obvious constraints (details in SUMMARY.md §11–12)
- **Fuel:** 100k per turn. Every SDK call that reaches the engine costs about 70 fuel (`bitboard::is_set`, `distance_field::get`, `shared_memory[i]`, unit getters). Copy data locally once per turn instead. The global `cambc::champions(team)` costs **25–40k**, so use `vision::champions`.
  - `bitboard::export_linear_buffer` returns **packed bits** (LSB first, index `y*w+x`), despite the SDK comment.
  - Running out of fuel suspends the bot mid-turn, and it resumes next round on stale state.
- **First play turn** (2× fuel): setup only. **Draft turns after the first** have only 100k, and running out there makes the engine pick a **random** champion.
- **Matches are deterministic.** One (map, side) pair is one sample; repeats add nothing.
- **Altar locks decide platform games.** Opponents lock altars; you must `attack()` an enemy lock (3 hits) rather than skip the altar. Placing our own lock first denies theirs (one lock per altar). Keep `opp-locker` in every evaluation.
- **The local pool is not the platform.** Top platform teams draft C&I + Stellar (24/25 scrim games) with Varg/Ren, die 1–2 times a game to our ~8 and solo 3-wolf groups; our own-code replicas share our blind spots (the ambush bug never showed locally). Confirm results on platform games (`platform_pull.py report`, `platform_maps.py`, `team_shape.py`).
- **Python:** well-known libraries (numpy, scikit-learn) are fine. Prioritise execution speed, but avoid obscure libraries. Tools that need them run with the conda env `battlecode` (`~/miniconda3/envs/battlecode/bin/python`), never a venv. The older tools are standard-library only and run with plain `python3`. Replay decoding and generating map variants need `node` (variants are committed, so using them doesn't).
- **Don't edit `bots/main-bot/src` while `train_es.py`, `evolve.py` or `map_tune.py` runs from it** (they copy it for every candidate; `map_tune --src bots/main-vN` avoids this). Make a `tools/variant.py` copy instead.
- **Build bots before playing them in parallel.** `cambc run` builds an unbuilt bot on demand, and 8 parallel games then build the same directory at once and corrupt it (seen: build failures, a bot scoring 11/216). The tools build first; with `pool_eval --no-build`, build fresh copies yourself.
- **Speed:** about 6 games/s on this Mac (8 cores). Per-map search mt1 took about 3 h, a 216-game pool run takes about 1 min per bot. **Design compute-heavy work to split across machines:** the other machine is the teammate's Windows laptop (Ryzen AI 7 350, 8 cores/16 threads), synced only through git. Tools: `pool_eval --shard i/n` + `--report`, `map_tune --maps` subsets + `--merge`, `evolve.py` islands + `validate --shard`.
- **Git-tracked results vs local:** `search/<run>/` (evolve islands, migrants, validation shards) and `maps_var/` are committed. `matches/` is gitignored except the `matches/es` summaries. The user runs all git commands; give them exact commands.
