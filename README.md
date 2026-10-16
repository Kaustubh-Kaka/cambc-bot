# CAMBC 2026a bot

C++ bot plus Python tooling for tuning and evaluating it. Start with **SUMMARY.md** (the rules and API, condensed) and **STRATEGY.md** (the plan and a log of every experiment's results).

## Setup
1. Install **cambc 2.2.2** (it must match `sdk_version` in `cambc.toml`): `python -m pip install --upgrade cambc --target .cambc-pip`, then copy `.cambc-pip/bin/cambc` to this folder as `./cambc` (Windows: find `cambc.exe` under `.cambc-pip` and copy it here as `cambc.exe`). Binaries are not in git. Don't run `cambc init` in this folder (it overwrites .gitignore and cambc.toml).
2. You need Python 3.10 or newer. Most tools use only the standard library; `map_tune.py` and `draft_ml.py` need numpy (conda env `battlecode` on the Mac).
3. Check the setup: `python3 tools/harness.py main-v10 main-v9` should give **21/34** (17 maps, engine 2.2.2, release builds). Matches are deterministic, so any other result means a version mismatch.

## Working together
- Bot source lives in `bots/<name>/src`. `main-vN` are frozen baselines, so don't edit them. Freeze a new one only after it beats the latest. Experiment in `bots/main-dev` or a new bot of your own.
- Generated bots (`cand-*`, `rd-*`, `roster-*`, `lomo-*`, `dev-*`), replays and per-game match folders are ignored by git. Datasets under `matches/roster/<tag>/` and search summaries under `matches/es/<tag>/` are committed.
- To split a data run between two machines, both use the same seed and deck list with `--shard 0/2` and `--shard 1/2`. Each machine writes its own `games-shardIofN.csv`, so the commits never conflict.
- Add a line to STRATEGY.md's results log whenever you finish an experiment.

## Distributed parameter search (two machines, synced only through git)
`tools/evolve.py` runs an **island-model genetic search** over main-bot's new-feature parameters (wards, shared danger, tribute under fire, aggro redirection, endgame, hunting, a few PvP knobs). Each machine runs its own island and writes only to `search/<run>/<island>/`, so commits never conflict. Every 3 generations an island publishes its best genomes (`migrants.json`) and imports the other island's, if a `git pull` has brought them. Islands never wait for each other.

**One-time setup (both machines):** pull the latest commit, put `cambc` 2.1.6 in the repo folder (`cambc.exe` on Windows), and check that `python tools/harness.py main-v3 main-v2` prints **16/18, +356.8**. Any other result means a version mismatch, and the two machines' results won't be comparable. The map variants (`maps_var/`) are committed, so node isn't needed. Plain Python 3.10+ is enough (standard library only).

### 1. Search (about 1 h per 15 generations on 8 cores)
| | Mac (this session's machine) | Windows laptop |
|---|---|---|
| start | `python3 tools/evolve.py search --run ev1 --island mac --seed 1 --gens 15` | `python tools\evolve.py search --run ev1 --island win --seed 2 --gens 15` |
| resume after a stop | same command + `--resume` | same command + `--resume` |

- On Windows, `--jobs 12` may be faster (8 cores / 16 threads); the default is 8 parallel games.
- Watch progress in the `gen N ... best ...` lines; the state is in `search/ev1/<island>/state.json`.

### 2. Exchange migrants (optional while running, e.g. every 30–60 min; each person runs their own)
```
git add search/ev1/<island>                 # mac or win: ONLY your island's folder
git commit -m "ev1 <island> progress"
git pull --rebase --autostash               # brings the other island's migrants.json
git push
```
Pulling while the search runs is safe: it only reads the other island's folder at its next migration point.

### 3. Finish
1. Both machines push their final island folder (the step-2 commands).
2. Mac: `git pull`, then `python3 tools/evolve.py best --run ev1` shows each island's candidate. Pick one (say `mac`).
3. Paired validation of the candidate against main-v8, split in two. Both machines must have pulled the chosen island's `state.json`:
   - Mac: `python3 tools/evolve.py validate --run ev1 --from mac --shard 0/2`
   - Windows: `git pull`, then `python tools\evolve.py validate --run ev1 --from mac --shard 1/2`, then commit and push `search/ev1/validate/`.
   - Mac: `git pull`, then `python3 tools/evolve.py validate --run ev1 --from mac --report`. Verdict ADOPT means the candidate beat main-v8 on the same held-out games (sign test p < 0.05).
4. Adopt (Mac): `python3 tools/evolve.py export --run ev1 --from mac` prints the lines to paste into `bots/main-bot/src/params_gen.hpp`.

### Fallbacks
- `--algo cma`: the same evaluation with separable CMA-ES instead of the GA (as `train_es.py`). Use a new `--run` name.
- Manual A/B (the old method): make `bots/dev-x` copies with a changed `params_gen.hpp`, then `python3 tools/pool_eval.py dev-x .. --set v2 --shard i/2` on each machine. Copy or commit `matches/pool/<bot>/` from the other machine, then run `--report`.
