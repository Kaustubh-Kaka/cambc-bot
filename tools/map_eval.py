#!/usr/bin/env python3
"""Per-map comparison of bots on one map's variants (maps_var/<map>/*, + the original) against an opponent pool,
with economy next to wins: the local pool can't judge survival (8c), but it can judge farming.

  python3 tools/map_eval.py rows main-v15 dev-a dev-b [--variants 0-19] [--set v4 | --opps ..] [--shard i/n | --report]

Per bot: wins, mean gem margin, farm rate (our collected gems per 100 rounds), deaths/game, game length; the first
bot is the base, and every other bot gets a paired sign test against it. Games land in matches/mapeval/<bot>/.
"""
from __future__ import annotations

import argparse
import statistics
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness  # noqa: E402
import pool_eval  # noqa: E402

ROOT = harness.ROOT


def read(d: Path, side: int) -> dict | None:
    f = harness.find_stats(d)
    if f is None:
        return None
    st = harness.load_stats(f)
    teams = {t["team"]: t for t in st["teams"]}
    win = {"teamA": 0, "teamB": 1}.get(st.get("outcome", ""))
    rounds = max(1, int(st.get("round") or 1))
    ours = [c for c in st["champions"] if c["team"] == side]
    return {"win": win == side, "margin": teams[side]["submittedGems"] - teams[1 - side]["submittedGems"],
            "farm": 100 * sum(c["collectedGems"] for c in ours) / rounds,
            "deaths": sum(c["deaths"] for c in ours), "rounds": rounds}


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("map")
    ap.add_argument("bots", nargs="+")
    ap.add_argument("--variants", default="0-19")
    ap.add_argument("--set", default="v4", choices=sorted(pool_eval.POOLS))
    ap.add_argument("--opps", nargs="*")
    ap.add_argument("--jobs", type=int, default=8)
    ap.add_argument("--shard", default="0/1", help="i/n: play every n-th game (split across machines)")
    ap.add_argument("--report", action="store_true", help="only print the table from existing results")
    args = ap.parse_args()
    lo, hi = map(int, args.variants.split("-"))
    maps = [p for p in sorted((ROOT / "maps_var" / args.map).glob("*.map26a")) if lo <= int(p.stem.rsplit("-v", 1)[1]) <= hi]
    maps.append(ROOT / "maps" / f"{args.map}.map26a")
    opps = args.opps or pool_eval.POOLS[args.set]
    si, sn = map(int, args.shard.split("/"))
    games = [(b, o, m, s) for m in maps for o in opps for s in (0, 1) for b in args.bots]
    out = ROOT / "matches" / "mapeval"

    def gdir(t):
        b, o, m, s = t
        return out / b / f"{o}-{m.stem}-s{s}"

    if not args.report:
        for b in args.bots:
            harness.fresh_results(b, out / b)
        for b in {*args.bots, *opps}:
            harness.build(b)

        def run(t):
            g = harness.Game(str(t[2]), t[3], 0, gdir(t))
            if harness.find_stats(g.outdir) is None:
                harness.play(g, t[0], t[1], None, None, 900, False)

        with ThreadPoolExecutor(args.jobs) as ex:
            list(ex.map(run, games[si::sn]))
    res = {t: read(gdir(t), t[3]) for t in games}
    keys = sorted({(o, str(m), s) for _, o, m, s in games})
    base = args.bots[0]
    print(f"{args.map}: {len(maps)} maps x {len(opps)} opps x 2 sides = {len(keys)} games/bot")
    print(f"{'bot':<16}{'wins':>9}{'margin':>9}{'farm':>7}{'deaths':>8}{'rounds':>8}   paired vs {base}")
    for b in args.bots:
        rs = [res.get((b, o, Path(m), s)) for o, m, s in keys]
        done = [r for r in rs if r]
        if not done:
            print(f"{b:<16} (no games)")
            continue
        line = (f"{b:<16}{sum(r['win'] for r in done):>4}/{len(done):<4}{statistics.mean(r['margin'] for r in done):>9.0f}"
                f"{statistics.mean(r['farm'] for r in done):>7.1f}{statistics.mean(r['deaths'] for r in done):>8.2f}"
                f"{statistics.mean(r['rounds'] for r in done):>8.0f}")
        if b != base:
            pairs = [(r, res.get((base, o, Path(m), s))) for r, (o, m, s) in zip(rs, keys)]
            pairs = [(r, q) for r, q in pairs if r and q]
            aw = sum(r["win"] and not q["win"] for r, q in pairs)
            bw = sum(q["win"] and not r["win"] for r, q in pairs)
            df = statistics.mean(r["farm"] - q["farm"] for r, q in pairs) if pairs else 0
            line += f"   {aw}/{bw} p = {pool_eval.sign_test(aw, bw):.3f}  farm {df:+.1f}"
        print(line)


if __name__ == "__main__":
    main()
