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
"""
from __future__ import annotations

import argparse
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness  # noqa: E402

ROOT = harness.ROOT
POOL = ["main-v1", "main-v2", "main-v3", "main-v4", "d-tsr", "d-tsv",
        "opp-c0", "opp-c3", "opp-c7", "opp-k1", "opp-k2", "opp-k3", "opp-locker", "opp-hunter"]


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("bots", nargs="+")
    ap.add_argument("--pool", nargs="*", default=POOL)
    ap.add_argument("--jobs", type=int, default=8)
    ap.add_argument("--no-build", action="store_true")
    args = ap.parse_args()

    maps = sorted(p.stem for p in (ROOT / "maps").glob("*.map26a"))
    if not args.no_build:
        for b in dict.fromkeys(args.bots + args.pool):
            harness.build(b)
    t0 = time.time()
    tasks = [(b, o, harness.Game(m, s, 0, ROOT / "matches" / "pool" / b / f"{o}-{m}-s{s}"))
             for b in args.bots for o in args.pool for m in maps for s in (0, 1)]
    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        res = list(pool.map(lambda t: (t[0], t[1], harness.play(t[2], t[0], t[1], None, None, 300, False)), tasks))

    print(f"{'':<12}" + "".join(f"{o[-7:]:>9}" for o in args.pool) + f"{'TOTAL':>10}{'margin':>9}{'deaths':>8}")
    for b in args.bots:
        row, tot_w, tot_n, tot_m, tot_d = [], 0, 0, 0.0, 0
        for o in args.pool:
            gs = [g for bb, oo, g in res if bb == b and oo == o and g.ok]
            w = sum(g.outcome == "win" for g in gs)
            row.append(f"{w:>6}/{len(gs):<2}")
            tot_w += w
            tot_n += len(gs)
            tot_m += sum(g.our_gems - g.opp_gems for g in gs)
            tot_d += sum(g.our_deaths for g in gs)
        print(f"{b:<12}" + "".join(row) + f"{tot_w:>6}/{tot_n:<3}{tot_m / max(1, tot_n):>+9.1f}{tot_d / max(1, tot_n):>8.2f}")
    print(f"\n{len(tasks)} games in {time.time() - t0:.0f}s")


if __name__ == "__main__":
    main()
