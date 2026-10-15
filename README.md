# CAMBC 2026a bot

C++ bot plus Python tooling for tuning and evaluating it. Start with **SUMMARY.md** (the rules and API, condensed) and **STRATEGY.md** (the plan and a log of every experiment's results).

## Setup
1. Install **cambc 2.1.6** for your OS (it must match `sdk_version` in `cambc.toml`). Put the binary in this folder as `./cambc`, or `cambc.exe` on Windows. The binary is not in git.
2. You need Python 3.10 or newer, using only the standard library.
3. Check the setup: `python3 tools/harness.py main-v3 main-v2` should give **16/18, +356.8**. Matches are deterministic, so any other result means a version mismatch.

## Working together
- Bot source lives in `bots/<name>/src`. `main-vN` are frozen baselines, so don't edit them. Freeze a new one only after it beats the latest. Experiment in `bots/main-dev` or a new bot of your own.
- Generated bots (`cand-*`, `rd-*`, `roster-*`, `lomo-*`, `dev-*`), replays and per-game match folders are ignored by git. Datasets under `matches/roster/<tag>/` and search summaries under `matches/es/<tag>/` are committed.
- To split a data run between two machines, both use the same seed and deck list with `--shard 0/2` and `--shard 1/2`. Each machine writes its own `games-shardIofN.csv`, so the commits never conflict.
- Add a line to STRATEGY.md's results log whenever you finish an experiment.
