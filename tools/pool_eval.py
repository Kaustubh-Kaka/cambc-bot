#!/usr/bin/env python3
"""Evaluate bots against a fixed, diverse opponent pool (all 9 maps x both sides per opponent).

Single (map, side) games are deterministic but chaotic: any code change reshuffles a few results,
so one 18-game match against one opponent is too noisy to judge small changes. The pool gives
252 games per bot.

  python3 tools/pool_eval.py main-bot dev-j6 dev-dC        # compare bots on the same pool
  python3 tools/pool_eval.py main-bot --pool main-v3 d-tsr

Pool: frozen baselines, sparring decks, ES-era param variants (opp-c*), v3 code with other decks (opp-k*),
opp-locker (places altar locks, as platform opponents do) and opp-hunter (chases champions).
Only main-v4, opp-locker and opp-hunter can break altar locks; the v3-code opponents can't, so
bots that place locks (main-v5+) score high against them. Read those three columns separately.

Pool sets (--set): v1 = the original 14 (comparable with older scores), v2 = the harder pool from
2026-10-15 (main-v5..v8, locker, hunter, the four meta-deck bots, opp-k2, d-tsr; main-v8 scored 308/324
against v1+meta, so v1 no longer separates good bots).

v3 (2026-10-15 night) = v2 without its saturated opponents (main-v5, opp-meta1/2: v5 code; d-tsr) plus
the replica opponents from platform archetypes (tools/make_replicas.py: opp-rep-tank, -ward, -gank;
main-v8 beat tank 11/18 and ward 10/18, the hardest opponents we have). 11 opponents, 198 games.

ladder = a pool that hardens by itself: a fixed core (locker, hunter, meta3/4, k2, the replicas) plus the
3 newest frozen bots/main-vN found on disk. Freezing main-v9 moves it in and main-v6 out. Scores are only
comparable between runs with the same composition (printed as the pool line); for a decision, run the
candidate and the incumbent together and read --paired.

--paired (exactly 2 bots): game-by-game comparison on the same (opponent, map, side) with a two-sided
sign test on the games where exactly one of them won. Opponents every bot beats 18/18 are flagged as
saturated (they no longer separate bots; drop them from the next pool version).

Sharding (split across machines): every machine runs the same command with --shard i/n; each plays
every n-th game into matches/pool/<bot>/. Copy those directories to one machine, then --report prints
the table from the stats.json files without playing.
  python3 tools/pool_eval.py main-bot --set v2 --shard 0/2     # machine A
  python3 tools/pool_eval.py main-bot --set v2 --shard 1/2     # machine B
  python3 tools/pool_eval.py main-bot --set v2 --report        # after copying matches/pool/main-bot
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
POOL = ["main-v1", "main-v2", "main-v3", "main-v4", "d-tsr", "d-tsv",
        "opp-c0", "opp-c3", "opp-c7", "opp-k1", "opp-k2", "opp-k3", "opp-locker", "opp-hunter"]
POOLS = {
    "v1": POOL,
    "v2": ["main-v5", "main-v6", "main-v7", "main-v8", "opp-locker", "opp-hunter",
           "opp-meta1", "opp-meta2", "opp-meta3", "opp-meta4", "opp-k2", "d-tsr"],
    "v3": ["main-v6", "main-v7", "main-v8", "opp-locker", "opp-hunter", "opp-meta3", "opp-meta4", "opp-k2",
           "opp-rep-tank", "opp-rep-ward", "opp-rep-gank"],
}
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
    """Result of one finished game directory (stats.json), from our side's view."""
    f = d / "stats.json"
    if not f.exists():
        return None
    st = json.loads(f.read_text())
    teams = {t["team"]: t for t in st["teams"]}
    win = {"teamA": 0, "teamB": 1}.get(st.get("outcome", ""))
    return {"win": win == side, "margin": teams[side]["submittedGems"] - teams[1 - side]["submittedGems"],
            "deaths": sum(c["deaths"] for c in st["champions"] if c["team"] == side)}


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("bots", nargs="+")
    ap.add_argument("--set", choices=sorted(POOLS) + ["ladder"], default="v1",
                    help="named pool (default v1, the original 14; v3 is the current standard; ladder grows itself)")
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
