#!/usr/bin/env python3
"""Pure farm speed: our bot against opp-idle (never acts), so nothing interferes with farming. Our side of a game is
deterministic until an opponent interacts, and on farm-race maps (rows: our platform score timeline was identical
against six opponents up to round 400) this reproduces our platform play. Metric: rounds to 1000 gems (lower is better)
and gems tributed by rounds 300/500, over map variants x both sides, paired against the first bot.

  python3 tools/farm_speed.py main-v20 dev-a dev-b [--maps rows ..] [--variants 0-9] [--shard i/n | --report]
"""
from __future__ import annotations

import argparse
import statistics
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness  # noqa: E402
import stats_events  # noqa: E402

ROOT = harness.ROOT
OPP = "opp-idle"


def read(d: Path, side: int) -> dict | None:
    f = harness.find_stats(d)
    if f is None:
        return None
    p = stats_events.profile(stats_events.load_raw(f))
    t = p["teams"]["teamA" if side == 0 else "teamB"]
    o = p["teams"]["teamB" if side == 0 else "teamA"]
    win = p["outcome"] == ("teamA" if side == 0 else "teamB")
    return {"end": p["round"] if t.get("score", 0) >= 1000 else 2000, "g300": t.get("g250", 0), "g500": t.get("g500", 0),
            "deaths": len(t["deaths"]), "win": int(win), "margin": t.get("score", 0) - o.get("score", 0)}


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("bots", nargs="+")
    ap.add_argument("--maps", nargs="*")
    ap.add_argument("--variants", default="0-4")
    ap.add_argument("--jobs", type=int, default=8)
    ap.add_argument("--shard", default="0/1")
    ap.add_argument("--report", action="store_true")
    ap.add_argument("--opp", default=OPP, help="opponent (default opp-idle; e.g. opp-forge46 for a head-to-head over variants)")
    args = ap.parse_args()
    opp = args.opp
    lo, hi = map(int, args.variants.split("-"))
    names = args.maps or sorted(p.stem for p in (ROOT / "maps").glob("*.map26a"))
    maps = []
    for n in names:
        maps.append(ROOT / "maps" / f"{n}.map26a")
        maps += [p for p in sorted((ROOT / "maps_var" / n).glob("*.map26a")) if lo <= int(p.stem.rsplit("-v", 1)[1]) <= hi]
    si, sn = map(int, args.shard.split("/"))
    games = [(b, m, s) for m in maps for s in (0, 1) for b in args.bots]
    out = ROOT / "matches" / ("farmspeed" if opp == OPP else f"vs-{opp}")

    def gdir(t):
        return out / t[0] / f"{t[1].stem}-s{t[2]}"

    if not args.report:
        for b in args.bots:
            harness.fresh_results(b, out / b)
        for b in {*args.bots, opp}:
            harness.build(b)

        def run(t):
            g = harness.Game(str(t[1]), t[2], 0, gdir(t))
            if harness.find_stats(g.outdir) is None:
                harness.play(g, t[0], opp, None, None, 900, False)

        with ThreadPoolExecutor(args.jobs) as ex:
            list(ex.map(run, games[si::sn]))
    res = {t: read(gdir(t), t[2]) for t in games}
    base = args.bots[0]
    keys = sorted({(str(m), s) for _, m, s in games})
    print(f"vs {opp}: {len(keys)} games/bot ({len(names)} maps, variants {args.variants}, both sides)")
    print(f"{'bot':<18}{'wins':>8}{'margin':>8}{'end':>7}{'g250':>7}{'g500':>7}{'deaths':>8}   paired vs {base}: end faster/slower, mean diff; wins +/-")
    for b in args.bots:
        rows = [res[(b, Path(m), s)] for m, s in keys]
        ok = [r for r in rows if r]
        if not ok:
            continue
        line = (f"{b:<18}{sum(r['win'] for r in ok):>4}/{len(ok):<3}{statistics.mean(r['margin'] for r in ok):8.0f}"
                f"{statistics.mean(r['end'] for r in ok):7.0f}{statistics.mean(r['g300'] for r in ok):7.0f}"
                f"{statistics.mean(r['g500'] for r in ok):7.0f}{statistics.mean(r['deaths'] for r in ok):8.2f}")
        if b != base:
            pairs = [(res[(base, Path(m), s)], res[(b, Path(m), s)]) for m, s in keys]
            pairs = [(x, y) for x, y in pairs if x and y]
            fast = sum(y["end"] < x["end"] for x, y in pairs)
            slow = sum(y["end"] > x["end"] for x, y in pairs)
            gw = sum(y["win"] > x["win"] for x, y in pairs)
            gl = sum(y["win"] < x["win"] for x, y in pairs)
            line += f"   {fast}/{slow}  {statistics.mean(y['end'] - x['end'] for x, y in pairs):+.0f}   wins +{gw}/-{gl}"
        print(line)
    if len(names) > 1:
        print("\nper map (mean end; wins; wins as team A = our scrim side):")
        print(f"{'map':<14}" + "".join(f"{b[:18]:>19}" for b in args.bots))

        def of_map(m: str, n: str) -> bool:
            st = Path(m).stem
            return st == n or (st.rsplit("-v", 1)[0] == n and st.rsplit("-v", 1)[1].isdigit() and len(st.rsplit("-v", 1)[1]) == 2)
        for n in names:
            cells = []
            for b in args.bots:
                v = [(res[(b, Path(m), s)], s) for m, s in keys if of_map(m, n)]
                v = [(r, s) for r, s in v if r]
                va = [r for r, s in v if s == 0]
                cells.append(f"{statistics.mean(r['end'] for r, _ in v):6.0f} {sum(r['win'] for r, _ in v):2d}/{len(v):<2d} A{sum(r['win'] for r in va):2d}/{len(va):<2d}"
                             if v else f"{'-':>19}")
            print(f"{n:<14}" + "".join(cells))


if __name__ == "__main__":
    main()
