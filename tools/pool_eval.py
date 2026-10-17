#!/usr/bin/env python3
"""Evaluate bots against a fixed, diverse opponent pool (every map x both sides per opponent).

Single (map, side) games are deterministic but chaotic: any code change reshuffles a few results,
so one match against one opponent is too noisy to judge small changes.

  python3 tools/pool_eval.py <cand> <incumbent> --paired     # pool v4 (default), 9 opponents x 17 maps x 2 sides = 306 games/bot
  python3 tools/pool_eval.py <cand> <incumbent> --paired --set v3   # the saturated v3 pool (374 games): regression guard
  python3 tools/pool_eval.py main-bot --pool main-v10 opp-rep-ward

v3 (2026-10-15 night): frozen baselines main-v6..v8, opp-locker (places altar locks, as platform opponents
do), opp-hunter (chases champions), opp-meta3/4 (v8 code with platform meta decks), opp-k2 (v3 code, other
deck) and the replicas of platform archetypes (tools/make_replicas.py: opp-rep-tank, -ward, -gank).
The retired sets v1/v2 and their opponents (main-v1..v5, d-tsr/d-tsv, opp-c*, opp-k1/k3, opp-meta1/2) were
removed on 2026-10-17; they are in git history.

ladder = a pool that hardens by itself: a fixed core (locker, hunter, meta3/4, k2, the replicas) plus the
3 newest frozen bots/main-vN found on disk. Scores are only comparable between runs with the same
composition (printed as the pool line); for a decision, run the candidate and the incumbent together and
read --paired.

--paired (exactly 2 bots): game-by-game comparison on the same (opponent, map, side) with a two-sided
sign test on the games where exactly one of them won. Opponents every bot beats in every game are flagged
as saturated (they no longer separate bots; drop them from the next pool version).

Games always replay; matches/pool/<bot>/ keeps their stats (gzipped) only for --report and pool_maps.py.
Sharding (split across machines): every machine runs the same command with --shard i/n; copy the
matches/pool/<bot>/ directories to one machine, then --report prints the table without playing.
"""
from __future__ import annotations

import argparse
import json
import math
import re
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness  # noqa: E402

ROOT = harness.ROOT
POOLS = {
    "v3": ["main-v6", "main-v7", "main-v8", "opp-locker", "opp-hunter", "opp-meta3", "opp-meta4", "opp-k2",
           "opp-rep-tank", "opp-rep-ward", "opp-rep-gank"],
    # v4 (2026-10-17): v3 saturated (main-bot 92%, opp-k2/hunter/meta3 always beaten). Harder: replicas regenerated
    # from main-v12 code (make_replicas --prefix rep2; tank 21/34, ward 24/34 vs main-bot), the two newest
    # frozen bots, and the v3 opponents that still take games. 9 x 34 = 306 games/bot.
    "v4": ["main-v11", "main-v12", "opp-rep2-tank", "opp-rep2-ward", "opp-rep-tank", "opp-rep-ward", "opp-locker",
           "opp-meta4", "main-v8"],
}
# Sets written by tools/make_pool.py (auto1, auto2, ...; "latest" names the newest): hardest opponents for the live bot.
_POOLS_FILE = ROOT / "tools" / "pools.json"
if _POOLS_FILE.exists():
    _auto = json.loads(_POOLS_FILE.read_text())
    POOLS.update({k: v["opponents"] for k, v in _auto.items() if isinstance(v, dict)})
    if _auto.get("latest") in POOLS:
        POOLS["latest"] = POOLS[_auto["latest"]]
LADDER_CORE = ["opp-locker", "opp-hunter", "opp-meta3", "opp-meta4", "opp-k2",
               "opp-rep-tank", "opp-rep-ward", "opp-rep-gank"]
LADDER_LATEST = 3


def ladder() -> list[str]:
    """Fixed core plus the newest frozen main-vN directories (the pool grows with every freeze)."""
    vs = sorted((int(m.group(1)), p.name) for p in (ROOT / "bots").iterdir()
                if (m := re.fullmatch(r"main-v(\d+)", p.name)))
    return [n for _, n in vs[-LADDER_LATEST:]] + LADDER_CORE


def sign_test(a: int, b: int) -> float:
    """Two-sided exact binomial p-value for a wins vs b wins among discordant games."""
    n, k = a + b, min(a, b)
    if n == 0:
        return 1.0
    return min(1.0, 2 * sum(math.comb(n, i) for i in range(k + 1)) / 2 ** n)


def read_game(d: Path, side: int) -> dict | None:
    """Result of one finished game directory (stats.json[.gz]), from our side's view."""
    f = harness.find_stats(d)
    if f is None:
        return None
    st = harness.load_stats(f)
    teams = {t["team"]: t for t in st["teams"]}
    win = {"teamA": 0, "teamB": 1}.get(st.get("outcome", ""))
    return {"win": win == side, "margin": teams[side]["submittedGems"] - teams[1 - side]["submittedGems"],
            "deaths": sum(c["deaths"] for c in st["champions"] if c["team"] == side)}


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("bots", nargs="+")
    ap.add_argument("--set", choices=sorted(POOLS) + ["ladder"], default="v4",
                    help="named pool (default v4; v3 = the saturated 11-opponent pool, a regression guard; ladder grows itself)")
    ap.add_argument("--pool", nargs="*", default=None, help="explicit opponent list (overrides --set)")
    ap.add_argument("--jobs", type=int, default=8)
    ap.add_argument("--no-build", action="store_true")
    ap.add_argument("--shard", default="0/1", help="i/n: play every n-th game starting at i (split across machines)")
    ap.add_argument("--maps", nargs="*", help="only these maps (default: every maps/*.map26a)")
    ap.add_argument("--report", action="store_true", help="only print the table from existing results")
    ap.add_argument("--paired", action="store_true", help="2 bots: per-game sign test of the first against the second")
    args = ap.parse_args()
    pool_opps = args.pool if args.pool is not None else (ladder() if args.set == "ladder" else POOLS[args.set])
    print("pool: " + " ".join(pool_opps))
    si, sn = map(int, args.shard.split("/"))

    maps = args.maps or sorted(p.stem for p in (ROOT / "maps").glob("*.map26a"))
    tasks = [(b, o, harness.Game(m, s, 0, ROOT / "matches" / "pool" / b / f"{o}-{m}-s{s}"))
             for b in args.bots for o in pool_opps for m in maps for s in (0, 1)]
    t0 = time.time()
    if not args.report:
        mine = tasks[si::sn]
        for b in args.bots:
            harness.fresh_results(b, ROOT / "matches" / "pool" / b)
        if not args.no_build:
            for b in dict.fromkeys(args.bots + pool_opps):
                harness.build(b)
        with ThreadPoolExecutor(max_workers=args.jobs) as pool:
            list(pool.map(lambda t: harness.play(t[2], t[0], t[1], None, None, 300, False), mine))
        print(f"played {len(mine)} games (shard {si}/{sn}) in {time.time() - t0:.0f}s")
        if sn > 1:
            print("other shards: copy their matches/pool/<bot>/ dirs here, then run with --report")

    res = [(b, o, read_game(g.outdir, g.side)) for b, o, g in tasks]
    missing = sum(r is None for _, _, r in res)
    print(f"{'':<12}" + "".join(f"{o[-7:]:>9}" for o in pool_opps) + f"{'TOTAL':>10}{'margin':>9}{'deaths':>8}")
    for b in args.bots:
        row, tot_w, tot_n, tot_m, tot_d = [], 0, 0, 0.0, 0
        for o in pool_opps:
            gs = [r for bb, oo, r in res if bb == b and oo == o and r]
            w = sum(r["win"] for r in gs)
            row.append(f"{w:>6}/{len(gs):<2}")
            tot_w += w
            tot_n += len(gs)
            tot_m += sum(r["margin"] for r in gs)
            tot_d += sum(r["deaths"] for r in gs)
        print(f"{b:<12}" + "".join(row) + f"{tot_w:>6}/{tot_n:<3}{tot_m / max(1, tot_n):>+9.1f}{tot_d / max(1, tot_n):>8.2f}")
    saturated = [o for o in pool_opps
                 if all(sum(r["win"] for bb, oo, r in res if bb == b and oo == o and r) == 2 * len(maps)
                        for b in args.bots)]
    if saturated:
        print("saturated (every bot won all games): " + " ".join(saturated))
    if args.paired and len(args.bots) == 2:
        a, b = args.bots
        by = {(bb, oo, g.map, g.side): r for (bb, oo, g), (_, _, r) in zip(tasks, res)}
        aw = bw = both = 0
        for o in pool_opps:
            for m in maps:
                for sd in (0, 1):
                    ra, rb = by.get((a, o, m, sd)), by.get((b, o, m, sd))
                    if not ra or not rb:
                        continue
                    aw += ra["win"] and not rb["win"]
                    bw += rb["win"] and not ra["win"]
                    both += 1
        p = sign_test(aw, bw)
        verdict = "significant" if p < 0.05 else "not significant"
        print(f"\npaired over {both} games: {a} only {aw}, {b} only {bw}  sign test p = {p:.3f} ({verdict})")
    if missing:
        print(f"\n{missing} of {len(tasks)} games have no result yet (other shards, or failed)")


if __name__ == "__main__":
    main()
