#!/usr/bin/env python3
"""Match harness: play bot A against bot B on many maps, from both sides, in parallel.

Each game is a separate `cambc run ... --statistics` process, because run-batch
does not export statistics. Results are reported from bot A's point of view.

  python3 tools/harness.py main-bot starter-cpp                 # all maps, both sides
  python3 tools/harness.py main-bot starter-cpp --maps expanse rows --repeat 3 --jobs 8
  python3 tools/harness.py main-bot starter-cpp --tag v0 --telemetry

Outputs under matches/<tag>/: results.csv, telemetry.jsonl (with --telemetry), replays.
"""
from __future__ import annotations

import argparse
import collections
import csv
import gzip
import json
import os
import subprocess
import sys
import time
import zipfile
from concurrent.futures import ThreadPoolExecutor, as_completed
from dataclasses import asdict, dataclass, field
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CAMBC = ROOT / ("cambc.exe" if os.name == "nt" else "cambc")  # Windows laptop support

# Index order of champion_type in the stats JSON (sdk/cpp/cambc.h: enum class champion_type).
CHAMPION_TYPES = ["ryth", "vesper_vale", "vendetta", "cassi", "issac", "stellar", "prism",
                  "marcella", "willow", "ren", "varg", "tavi"]
# champion_draft order (draftPicks in the stats JSON).
# Map ids (mapcache::Cache::id(), logged as `mapid` telemetry; identical on all variants of a map).
MAP_IDS = {"collision": 3587876291, "corners": 465933332, "elkring": 2888846047, "expanse": 58553523,
           "interlock": 545614139, "lanes": 2820246473, "monolith": 1619486347, "packs": 809668671,
           "rows": 1041958751,
           # map pool update 2026-10-16
           "ambush": 3282922483, "contest": 3310487349, "eight": 3365212933, "fragment": 1742898123,
           "pilgrimage": 3528230813, "rushbait-v2": 4224382511, "stampede": 3414070736, "swirl": 1674900157}
# Ids before the platform edited collision/corners/expanse/interlock (2026-10-16 ~11:00 UTC): old games only.
# (map_table_gen.hpp entries written with these ids no longer fire.)
OLD_MAP_IDS = {"collision": 240243781, "corners": 974809704, "expanse": 1345376091, "interlock": 1783284733}

DRAFT_PICKS = ["ryth", "vesper_vale", "vendetta", "cassi_and_issac", "stellar", "prism",
               "marcella", "willow", "ren", "varg", "tavi"]


@dataclass
class Game:
    map: str
    side: int          # 0: A plays team A (acts first in round 1); 1: A plays team B
    rep: int
    outdir: Path
    ok: bool = False
    error: str = ""
    outcome: str = ""  # win / loss / draw / unfinished
    end_round: int = 0
    our_gems: int = 0
    opp_gems: int = 0
    our_gold: int = 0
    opp_gold: int = 0
    our_deaths: int = 0
    opp_deaths: int = 0
    our_kills: int = 0
    our_monster_dmg_taken: float = 0.0
    our_faults: int = 0
    our_draft: str = ""
    opp_draft: str = ""
    seconds: float = 0.0
    telemetry: dict = field(default_factory=dict)


def load_stats(path: Path) -> dict:
    """A game's statistics in the original (cambc 2.1) schema. cambc 2.2 `--statistics --json` nests the
    outcome/round under `match`, names teams "teamA"/"teamB", writes counts as strings and moves per-champion
    numbers under `metrics`; convert so every tool reads one shape."""
    data = path.read_bytes()
    s = json.loads(gzip.decompress(data) if data[:2] == b"\x1f\x8b" else data)
    if "match" not in s:
        return s
    side = {"teamA": 0, "teamB": 1}
    num = lambda v: float(v) if isinstance(v, (int, float)) or "." in str(v) else int(v)  # noqa: E731
    picks = {n.replace(" & ", "_and_").replace(" ", "_").lower(): i for i, n in enumerate(DRAFT_PICKS)}
    teams = [{"team": side[t["team"]], "submittedGems": int(t["submittedGems"]), "draftPicks": []} for t in s["teams"]]
    for d in s.get("roster", {}).get("draft", []):
        key = d["champion"].replace(" & ", "_and_").replace(" ", "_").lower()
        if key in picks:
            teams[side[d["team"]]]["draftPicks"].append(picks[key])
    champs = [{"champion": c["id"], "team": side[c["team"]], "type": c["name"],
               **{k: num(v) for k, v in c.get("metrics", {}).items()}} for c in s["champions"]]
    faults = s.get("diagnostics", {}).get("botFaults", {})
    return {"outcome": s["match"].get("outcome", ""), "round": s["match"].get("roundsStarted", 0),
            "teams": sorted(teams, key=lambda t: t["team"]), "champions": champs,
            "botFaults": [faults.get("teamA", 0), faults.get("teamB", 0)]}


def find_stats(d: Path) -> Path | None:
    """A game directory's statistics: stats.json.gz (written by play) or a plain stats.json (older runs)."""
    for name in ("stats.json.gz", "stats.json"):
        if (d / name).exists():
            return d / name
    return None


def fresh_results(bot: str, outdir: Path) -> None:
    """Cached games in outdir (matches/<tool>/<bot>) belong to one version of the bot's source: clear them when the
    source changed since (a stale cache silently compared old code; the tools skip games already on disk)."""
    import hashlib
    import shutil
    h = hashlib.sha1()
    for f in sorted((ROOT / "bots" / bot / "src").rglob("*")):
        if f.is_file():
            h.update(f.name.encode()); h.update(f.read_bytes())
    stamp = outdir / ".src_hash"
    if outdir.exists() and (not stamp.exists() or stamp.read_text() != h.hexdigest()) and any(outdir.iterdir()):
        print(f"{bot}: source changed since its cached games in {outdir.relative_to(ROOT)}: cleared")
        shutil.rmtree(outdir)
    outdir.mkdir(parents=True, exist_ok=True)
    stamp.write_text(h.hexdigest())


def build(bot: str) -> None:
    # --release (cambc >= 2.2): the platform's build (no debug_block, no fuel-pause imports). Games run with
    # --release too; a mismatch would make `cambc run` rebuild on demand, racing parallel games.
    # cambc 2.2.2 bug: a bot's first --release build fails ("CMake did not generate compile_commands.json")
    # until it has had one debug build, so fresh candidate copies get a debug build first.
    if not (ROOT / "bots" / bot / ".cambc" / "build").exists():
        subprocess.run([str(CAMBC), "build", bot], cwd=ROOT, capture_output=True, text=True)
    r = subprocess.run([str(CAMBC), "build", bot, "--release"], cwd=ROOT, capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit(f"build failed for {bot}:\n{r.stdout}\n{r.stderr}")


def read_stdout(replay: Path, team_letter: str) -> list[str]:
    """Bot stdout lives inside the replay zip. Engine pads it with NUL bytes."""
    with zipfile.ZipFile(replay) as z:
        raw = z.read(f"team-{team_letter}.stdout").decode("utf-8", "replace")
    return [ln.strip("\x00 \t") for ln in raw.replace("\x00", "\n").splitlines() if ln.strip("\x00 \t")]


def parse_telemetry(lines: list[str]) -> dict:
    """Aggregate T|round|champ|event|k=v lines into per-event counts plus error samples."""
    events = collections.Counter()
    per_champ = collections.defaultdict(collections.Counter)
    errors: list[str] = []
    fuel_worst = 0
    fuel_first = 0
    for ln in lines:
        if not ln.startswith("T|"):
            continue
        parts = ln.split("|", 4)
        if len(parts) < 4:
            continue
        _, rnd, champ, event = parts[:4]
        kv = dict(p.split("=", 1) for p in (parts[4].split() if len(parts) > 4 else []) if "=" in p)
        events[event] += 1
        per_champ[champ][event] += 1
        if event == "error" and len(errors) < 5:
            errors.append(ln)
        if event == "tick":
            fuel_worst = max(fuel_worst, int(kv.get("fuel_worst", 0)))
            fuel_first = max(fuel_first, int(kv.get("fuel_first", 0)))
    return {"events": dict(events), "per_champ": {k: dict(v) for k, v in per_champ.items()},
            "errors": errors, "fuel_worst": fuel_worst, "fuel_first": fuel_first}


def play(game: Game, a: str, b: str, rounds: int | None, fuel: int | None, timeout: int, telemetry: bool) -> Game:
    game.outdir.mkdir(parents=True, exist_ok=True)
    stats_path = game.outdir / "stats.json"
    stats_path.unlink(missing_ok=True)  # never read a previous run's result from a reused directory
    (game.outdir / "stats.json.gz").unlink(missing_ok=True)
    first, second = (a, b) if game.side == 0 else (b, a)
    cmd = [str(CAMBC), "run", first, second, "--map", game.map, "-o", str(game.outdir),
           "--statistics", str(stats_path), "--json", "--release"]
    if rounds:
        cmd += ["--rounds", str(rounds)]
    if fuel:
        cmd += ["--fuel", str(fuel)]
    t0 = time.time()
    try:
        r = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        game.error = "timeout"
        return game
    game.seconds = time.time() - t0
    if r.returncode != 0 and not stats_path.exists():
        tail = (r.stdout + r.stderr).strip().splitlines()[-3:]
        game.error = " / ".join(tail) or f"exit {r.returncode}"
        # A truncated game (--rounds) has no statistics; still count it.
        if "Unfinished" in r.stdout:
            game.outcome, game.ok, game.error = "unfinished", True, ""
        return game

    # Keep the statistics gzipped (1.3 MB of JSON -> ~75 KB; matches/ reached 28 GB with plain files).
    (game.outdir / "stats.json.gz").write_bytes(gzip.compress(stats_path.read_bytes(), 6))
    stats_path.unlink()
    stats_path = game.outdir / "stats.json.gz"
    s = load_stats(stats_path)
    us, them = game.side, 1 - game.side
    game.end_round = s.get("round", 0)
    outcome = s.get("outcome", "")
    winner = {"teamA": 0, "teamB": 1}.get(outcome)
    game.outcome = "draw" if winner is None else ("win" if winner == us else "loss")
    teams = {t["team"]: t for t in s["teams"]}
    game.our_gems = teams[us]["submittedGems"]
    game.opp_gems = teams[them]["submittedGems"]
    game.our_draft = "+".join(DRAFT_PICKS[p] for p in teams[us].get("draftPicks", []))
    game.opp_draft = "+".join(DRAFT_PICKS[p] for p in teams[them].get("draftPicks", []))
    for c in s["champions"]:
        mine = c["team"] == us
        if mine:
            game.our_gold += c["earnedGold"]
            game.our_deaths += c["deaths"]
            game.our_kills += c["kills"]
            game.our_monster_dmg_taken += c["monsterDamageTaken"]
        else:
            game.opp_gold += c["earnedGold"]
            game.opp_deaths += c["deaths"]
    game.our_faults = s.get("botFaults", [0, 0])[us]

    if telemetry:
        replays = sorted(game.outdir.glob("*.repl26a"), key=lambda p: p.stat().st_mtime)
        if replays:
            game.telemetry = parse_telemetry(read_stdout(replays[-1], "ab"[us]))
    game.ok = True
    return game


def summarize(games: list[Game], a: str, b: str) -> None:
    done = [g for g in games if g.ok]
    failed = [g for g in games if not g.ok]
    by_map = collections.defaultdict(list)
    for g in done:
        by_map[g.map].append(g)

    def line(name: str, gs: list[Game]) -> str:
        n = len(gs)
        w = sum(g.outcome == "win" for g in gs)
        margin = sum(g.our_gems - g.opp_gems for g in gs) / max(n, 1)
        rnd = sum(g.end_round for g in gs) / max(n, 1)
        deaths = sum(g.our_deaths for g in gs) / max(n, 1)
        faults = sum(g.our_faults for g in gs)
        errs = sum(g.telemetry.get("events", {}).get("error", 0) for g in gs)
        fuel = max((g.telemetry.get("fuel_worst", 0) for g in gs), default=0)
        return (f"{name:<12} {w:>3}/{n:<3} {100 * w / max(n, 1):5.1f}%  margin {margin:+7.1f}  "
                f"end {rnd:6.0f}  deaths {deaths:4.1f}  faults {faults}  errors {errs}  fuel_max {fuel}")

    print(f"\n{a} vs {b}")
    for m in sorted(by_map):
        print(line(m, by_map[m]))
    print(line("ALL", done))
    maps_won = sum(sum(g.outcome == "win" for g in gs) * 2 > len(gs) for gs in by_map.values())
    print(f"maps won (majority): {maps_won}/{len(by_map)}")
    for g in failed:
        print(f"FAILED {g.map} side={g.side} rep={g.rep}: {g.error}")
    samples = [e for g in done for e in g.telemetry.get("errors", [])][:5]
    for e in samples:
        print("  err:", e)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("a")
    ap.add_argument("b")
    ap.add_argument("--maps", nargs="*", help="map names (default: all in maps/)")
    ap.add_argument("--sides", choices=["both", "0", "1"], default="both")
    ap.add_argument("--repeat", type=int, default=1, help="games per map and side")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 4)
    ap.add_argument("--rounds", type=int)
    ap.add_argument("--fuel", type=int)
    ap.add_argument("--timeout", type=int, default=300)
    ap.add_argument("--tag", default=None)
    ap.add_argument("--telemetry", action="store_true", help="parse bot A's T| lines from replays")
    ap.add_argument("--no-build", action="store_true")
    args = ap.parse_args()

    maps = args.maps or sorted(p.stem for p in (ROOT / "maps").glob("*.map26a"))
    sides = [0, 1] if args.sides == "both" else [int(args.sides)]
    tag = args.tag or f"{args.a}-vs-{args.b}-{time.strftime('%Y%m%d-%H%M%S')}"
    out = ROOT / "matches" / tag
    out.mkdir(parents=True, exist_ok=True)

    if not args.no_build:
        for bot in dict.fromkeys([args.a, args.b]):
            build(bot)

    games = [Game(m, s, r, out / f"{m}-s{s}-r{r}") for m in maps for s in sides for r in range(args.repeat)]
    t0 = time.time()
    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        futures = [pool.submit(play, g, args.a, args.b, args.rounds, args.fuel, args.timeout, args.telemetry)
                   for g in games]
        for i, f in enumerate(as_completed(futures), 1):
            g = f.result()
            status = g.outcome if g.ok else f"FAIL {g.error}"
            print(f"[{i}/{len(games)}] {g.map:<10} side {g.side} rep {g.rep}: {status} "
                  f"{g.our_gems}-{g.opp_gems} r{g.end_round}", flush=True)

    with open(out / "results.csv", "w", newline="") as fh:
        cols = [k for k in asdict(games[0]) if k not in ("telemetry", "outdir")]
        w = csv.DictWriter(fh, fieldnames=cols)
        w.writeheader()
        for g in games:
            d = asdict(g)
            w.writerow({k: d[k] for k in cols})
    if args.telemetry:
        with open(out / "telemetry.jsonl", "w") as fh:
            for g in games:
                fh.write(json.dumps({"map": g.map, "side": g.side, "rep": g.rep, **g.telemetry}) + "\n")

    summarize(games, args.a, args.b)
    print(f"\n{len(games)} games in {time.time() - t0:.1f}s -> {out.relative_to(ROOT)}")


if __name__ == "__main__":
    main()
