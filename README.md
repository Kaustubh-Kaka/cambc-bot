# CAMBC 2026a bot (invisibleAgain)

A C++ bot for CAMBC 2026a, a MOBA-style game: draft champions, farm camps, tribute gems. It comes with Python and Node tooling to evaluate and tune it.

**Live:** `bots/hybrid-v39` (platform version 32). It is Let's LARP's Forge (forge52 + v23 config) plus our additions:

- auto map-agnostic mode (per-map tables only on the 17 known layouts);
- the team fight layer;
- stand-and-fight;
- per-map rules and the seed table;
- fight thresholds found by arena self-play.

The dev line is `bots/hybrid2`, identical in code to v39 with every research feature behind an off switch.

## Read first
| Doc | What it holds |
|---|---|
| **MERGE.md** | Handover for the merged team. Current state, lineage, every addition with its switch and evidence, how changes are judged, tool inventory, lessons, merge checklist, **roadmap** (self-play for fight tactics and camp clearing) |
| **SUMMARY.md** | Condensed rules and API, plus engine-verified rules and fuel costs (§12). Use it instead of the large `GameRules.md` / `BotAPICpp.md` |
| **STRATEGY.md** | §4 "Current status", then the full experiment log (7a–8u): every version, every test, every number |
| **CLAUDE.md** | Working guide for Claude Code sessions: all commands, conventions, engine notes, platform details |
| `report-v3.md` | An older external analysis, trimmed to its verified parts |

## Setup
1. Install **cambc 2.2.5**. It must match `sdk_version` in `cambc.toml`.
   - Run `python -m pip install --upgrade cambc --target .cambc-pip`, then copy `.cambc-pip/bin/cambc` here as `./cambc`.
   - On Windows, copy `cambc.exe` from `.cambc-pip` instead.
   - Binaries are not in git. Never run `cambc init` in this folder: it overwrites `.gitignore` and `cambc.toml`.
2. You need Python 3.10+. Most tools use only the standard library. The analysis and learning tools (`aggro.py`, `arena.py fit`, `opp_model.py`, `sim_*`, `rl_*`) need numpy / scikit-learn; we use a conda env (`~/miniconda3/envs/battlecode`).
3. You need Node for replay decoding and map generation. The engine wasm is fetched into `.cache/` on first use.
4. Check the setup: `python3 tools/farm_speed.py hybrid2 hybrid-v39 --variants 99-99` should show 34/34 and identical games. Matches are deterministic, so any difference means a version mismatch or a stale build. After an engine upgrade, run `rm -rf bots/*/.cambc`.

## Everyday commands
```
./cambc build hybrid2
./cambc run hybrid2 opp-larp23 --map maps/swirl.map26a
python3 tools/src_variant.py hyb-x 'config.h:constexpr float kRetreatAdv = 0.5f;=>constexpr float kRetreatAdv = 0.4f;' --src hybrid2   # a candidate
python3 tools/arena.py fight hyb-ar-real hyb-ar-x --opp hyb-ar-real --n 150 --tag f-x     # fast gate for fight rules (kArena 2 copies), ~1 min
python3 tools/farm_speed.py hybrid-v39 hyb-x --opp opp-larp23 --maps collision contest corners eight elkring fragment interlock lanes monolith packs pilgrimage rushbait-v2 stampede swirl --variants 0-9
python3 tools/farm_speed.py agnostic hyb-x-agn --opp hybrid-v32 --maps gen genc --variants 0-59   # unseen maps
./cambc submit hyb-x && python3 tools/scrim_ab.py rerun replays/seed-top8-fight.json --ver <kBotVersion> --no-quota-check   # platform: submit first, then scrims
```
The full command list is in CLAUDE.md. The judging protocol and its pitfalls are in MERGE.md §5.

## Working rules
- Bot source lives in `bots/<name>/src`.
  - `hybrid-vNN` and `main-vN` are frozen platform versions: don't edit them.
  - Freeze a new `hybrid-vNN` (bump `kBotVersion`) before submitting.
- Generated bots (`bots/hyb-*`, `dev-*`, `mt*-*`, `evo-*`), `matches/`, `replays/`, `larp/` and `.cache/` are gitignored.
- Map variants (`maps_var/`) and search state (`search/`) are committed.
- Add an entry to STRATEGY.md's log whenever an experiment finishes, with the numbers, including failures.
- Split compute-heavy runs across machines with `--shard i/n` + `--report`. Supported by `pool_eval.py`, `farm_speed.py`, `map_eval.py`, `heldout.py`, `arena.py` and `sim_calib.py`.

## Legacy
`tools/evolve.py` (island GA over main-bot parameters, synced through git), `train_es.py`, `map_tune.py` and `forge_tune.py` (CMA-ES) belong to earlier lines. They ran, and their gains did not transfer to platform games (STRATEGY 7i, 8l), so they are kept for reference only. `bots/main-bot` / `main-vN` is the original pre-Forge line (versions 1-12).
