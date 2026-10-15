# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

C++ bot for **CAMBC 2026a**, a MOBA-style game (draft champions, farm camps, tribute gems), plus Python tooling that tunes and evaluates it.

## Read first
- **SUMMARY.md** is the condensed rules + API reference. §12 lists engine-verified rules and fuel costs. Use it instead of `GameRules.md` / `BotAPICpp.md`, which are large (grep them for edge cases only).
- **STRATEGY.md** holds the architecture, roadmap and a running log of experiment results, with every adopted version and why. Update it when you finish an experiment.
  - **Start with its "Current status" block (§4)**: the latest bot, what is on or off in main-bot, the platform record, and the next-step plan (items 7f–7g).
- `report-v3.md` is an older external analysis, trimmed to its verified parts.

## Commands
Run everything from this directory: `./cambc` needs `cambc.toml`.
```
./cambc build <bot>                                   # bots/<bot>/src/*.cpp -> wasm (~3 s)
./cambc run <A> <B> --map <m> [--rounds N] [--statistics s.json] [-o dir]
python3 tools/harness.py <A> <B> [--maps ..] [--tag t] [--telemetry]    # all 9 maps x both sides, ~7 s
python3 tools/pool_eval.py <bot> .. [--set v2] [--shard i/n | --report]  # opponent pool (v2 = harder 12-opp set, 216 games/bot): judge changes here
python3 tools/pool_maps.py <bot> .. --opp <opp> ..   # per-map breakdown of finished pool games
python3 tools/deaths.py <match-tag> ..                # classify deaths from death/pre telemetry
python3 tools/platform_games.py --classify replays/real  # platform downloads: extract, decode, one line per match
python3 tools/replay_stats.py <dir|replay>            # decode any replay: winner, scores, both drafts, score timeline (needs node)
python3 tools/train_es.py --tag <t> [--resume] [--race 5 --opponents <hardest first> ..]  # CMA-ES over cfg::Params; --race = early rejection, --cand-prefix for a 2nd concurrent run, --space pvp = PvP knobs only
python3 tools/map_variants.py --n 20                  # near-copies of each map (engine MapBuilder via node) -> maps_var/
~/miniconda3/envs/battlecode/bin/python tools/map_tune.py --tag <t> [--maps ..shard] [--resume]  # per-map CMA-ES on variants (racing, per-map patience) -> map_table_gen.hpp; --merge <tags> joins shards (STRATEGY 7i)
python3 tools/evolve.py search|best|validate|export --run <r> ..  # island GA (+ --algo cma) over new-feature params; git-synced islands; paired validation (README: Distributed search)
python3 tools/roster_check.py                         # per-champion competency check
python3 tools/roster_data.py --decks N [--shard i/n]  # random-deck dataset for the draft model
python3 tools/round2_decks.py                         # focused decks from a fitted model -> roster_data --decks-file
python3 tools/fit_draft.py --tag <t> --synergy --matchups [--export bots/<bot>/src]
~/miniconda3/envs/battlecode/bin/python tools/draft_ml.py [--models ..]  # numpy model lab (LOMO CV); needs the conda env 'battlecode'
python3 tools/draft_lomo.py --tag <t>                 # (tags merge: data1+data2) leave-one-map-out draft test in real games
```
Results go to `matches/<tag>/` (results.csv, telemetry.jsonl, replay zips). There is no unit-test suite. A single 18-game harness run swings by ±3 wins from any code change (chaotic but deterministic), so judge candidates with `pool_eval.py`.

## Architecture (bots/main-bot/src)
- **Lifecycle:** `main.cpp` runs one persistent process per champion, plus a separate draft process from the same binary (`cambc::is_draft()`). State persists between turns.
- **`bot.cpp`:** the per-turn priority chain is shop → heal → fight champions → recall → bank gems → choose and fight a camp target.
  - Targets are scored by gems per turn, gated by `champ::estimate`, a closed-form clear simulator.
  - Shared-memory byte i belongs to champion i (ranked by champion type) and holds a claimed camp group; bit 7 means "help wanted" for a co-op clear.
- **`champ.hpp`:** the champion kit, read from the ability API rather than hardcoded. `simulate()` exists but costs about 15k fuel, so it is for offline use only.
- **`mapcache.hpp`:** static map cache with deterministic camp-group ids, distance fields warmed with spare fuel each turn, and `step_along`.
- **`config.hpp`:** every tunable value and the deck. Generated headers override them when present:
  - `params_gen.hpp` (from train_es)
  - `deck_gen.hpp` (from roster tools)
  - `draft_model_gen.hpp` (from fit_draft, used by the model-driven `draft.hpp`)
  - `map_table_gen.hpp` (from map_tune: per-map param overrides and decks, selected at runtime by `mapcache::Cache::id()`; `cfg::P` is mutable)
- **Telemetry:** lines of the form `T|round|champion|event|k=v ...` on stdout. They are stored inside the replay zip, padded with NUL bytes, and parsed by `harness.read_stdout`.

## Bot directories
- `main-bot`: the working copy, currently main-v8 plus experiments that are switched off by default in config.hpp (`join_radius`, `pack_discount`; plus the 7j features `ward_mode`, `hunt_bag`, `endgame_bank`, `endgame_guard`).
- `main-vN`: frozen baselines; **main-v8 is the latest** (main-v7 + per-map table for 6 maps; submitted as platform version 4; main-v7 = version 3). **Every candidate must beat the latest one** (and be checked on maps held out of training) before adoption. Then freeze it as the next `main-vN`.
- `main-dev`: unmerged work (model-driven draft, PvP retreat/targeting, Willow heal). See STRATEGY.md for status.
- `d-tsr`: a sparring deck. `opp-*`: evaluation-pool opponents (keep them fixed so pool scores stay comparable). `opp-locker` places altar locks, a platform tactic that main-v3 couldn't handle. `opp-hunter` chases champions. `opp-meta1` and `opp-meta2` are v5 code plus hunting, with platform meta decks; they are the closest local stand-in for platform opponents (pass them with `--pool`).
- `cand-*`, `rd-*`, `roster-*`, `lomo-*`, `dev-*`, `mt-*`: generated and disposable (gitignored; delete freely, the tools rebuild them). `starter-cpp` is the SDK starter, the baseline opponent.
- `probe`: rule and fuel probes.

## Replays
- `.repl26a` is the engine's own event log; `tools/replay_decode.js` runs the engine wasm (fetched once from `cambc mapeditor --no-browser` into `.cache/`) headlessly. Seek to position `size`, not `size-1`, for the final state. Validated 18/18 exact against stats.json.
- Platform bundles contain only our stdout (no draft-process lines) plus the replay. The map file is embedded in the replay at byte 14.

## Non-obvious constraints (details in SUMMARY.md §11–12)
- **Fuel:** 100k per turn. Every SDK call that reaches the engine costs about 70 fuel (`bitboard::is_set`, `distance_field::get`, `shared_memory[i]`, unit getters). Copy data locally once per turn instead. The global `cambc::champions(team)` costs **25–40k**, so use `vision::champions`.
  - `bitboard::export_linear_buffer` returns **packed bits** (LSB first, index `y*w+x`), despite the SDK comment.
  - Running out of fuel suspends the bot mid-turn, and it resumes next round on stale state.
- **First play turn** (2× fuel): setup only. **Draft turns after the first** have only 100k, and running out there makes the engine pick a **random** champion.
- **Matches are deterministic.** One (map, side) pair is one sample; repeats add nothing.
- **Altar locks decide platform games.** Opponents lock altars; you must `attack()` an enemy lock (3 hits) rather than skip the altar. Placing our own lock first denies theirs (one lock per altar). Keep `opp-locker` in every evaluation.
- **The local pool is not the platform.** Real opponents favour Ryth (39/45 games), Varg, Ren, Vendetta and Stellar and fight harder than our bots. Confirm results on platform replays (`platform_games.py --classify`).
- **Python:** well-known libraries (numpy, scikit-learn) are fine. Prioritise execution speed, but avoid obscure libraries. Tools that need them run with the conda env `battlecode` (`~/miniconda3/envs/battlecode/bin/python`), never a venv. The older tools are standard-library only and run with plain `python3`. Replay decoding and map variants need `node`.
- **Don't edit `bots/main-bot/src` while `train_es.py` or `roster_data.py` is running.** They copy it for every batch. Use `bots/main-dev` instead.
