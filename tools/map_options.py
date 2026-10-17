#!/usr/bin/env python3
"""Per-map option selection: which switchable options help on which map. Reads finished runs (it plays nothing):
farm speed vs opp-idle (tools/farm_speed.py, matches/farmspeed/<bot>) and pool v4 (tools/pool_eval.py,
matches/pool/<bot>), for a base bot and option variants made from it with tools/variant.py. Per map and option:
mean rounds to 1000 gems vs idle (negative = faster) and pool wins/margin vs the base on the same games.

  python3 tools/map_options.py dev-base20 dev-cap1 dev-split .. [--min-farm 15] [--maps rows ..]

An option is suggested for a map when it farms at least --min-farm rounds faster AND loses no pool games there
(the pool sample per map is small: 18 games, so this is a filter, not a verdict; map_eval and scrims decide).
"""
from __future__ import annotations

import argparse
import re
import statistics
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import farm_speed  # noqa: E402
import harness  # noqa: E402
import pool_eval  # noqa: E402

ROOT = harness.ROOT


def farm(bot: str) -> dict[str, list[float]]:
    out: dict[str, list[float]] = {}
    for d in sorted((ROOT / "matches" / "farmspeed" / bot).glob("*-s[01]")):
        stem, side = d.name.rsplit("-s", 1)
        r = farm_speed.read(d, int(side))
        if r:
            out.setdefault(re.sub(r"-v\d\d$", "", stem), []).append(r["end"])
    return out


def pool(bot: str) -> dict[str, tuple[int, int, int]]:
    """map -> (wins, games, margin) over the pool v4 opponents."""
    out: dict[str, list[int]] = {}
    for opp in pool_eval.POOLS["v4"]:
        for d in sorted((ROOT / "matches" / "pool" / bot).glob(f"{opp}-*-s[01]")):
            f = harness.find_stats(d)
            if f is None:
                continue
            m, side = d.name[len(opp) + 1:].rsplit("-s", 1)
            us = int(side)
            s = harness.load_stats(f)
            teams = {t["team"]: t for t in s["teams"]}
            w = {"teamA": 0, "teamB": 1}.get(s.get("outcome", "")) == us
            v = out.setdefault(m, [0, 0, 0])
            v[0] += int(w)
            v[1] += 1
            v[2] += teams[us]["submittedGems"] - teams[1 - us]["submittedGems"]
    return {k: tuple(v) for k, v in out.items()}


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("base")
    ap.add_argument("options", nargs="+")
    ap.add_argument("--min-farm", type=float, default=15)
    ap.add_argument("--maps", nargs="*")
    args = ap.parse_args()
    bf, bp = farm(args.base), pool(args.base)
    data = {o: (farm(o), pool(o)) for o in args.options}
    maps = args.maps or sorted(set(bf) | set(bp))
    print(f"per map: d_end = rounds to 1000 vs opp-idle minus {args.base} (negative = faster); pool = wins minus base (margin)")
    print(f"{'map':<13}{'base end':>9}{'base pool':>10}  " + "".join(f"{o.replace('dev-', '')[:13]:>17}" for o in args.options))
    picks = {}
    for m in maps:
        be = statistics.mean(bf[m]) if bf.get(m) else None
        bw = bp.get(m)
        cells = []
        for o in args.options:
            of, op = data[o]
            de = statistics.mean(of[m]) - be if of.get(m) and be is not None else None
            dw = (op[m][0] - bw[0], op[m][2] - bw[2]) if op.get(m) and bw else None
            cells.append(f"{de:+5.0f} {dw[0]:+3d}({dw[1]:+5d})" if de is not None and dw else f"{'-':>17}")
            if de is not None and dw and de <= -args.min_farm and dw[0] >= 0:
                picks.setdefault(m, []).append(f"{o.replace('dev-', '')} ({de:+.0f} r, {dw[0]:+d} w)")
        print(f"{m:<13}{be if be is None else round(be):>9}{(f'{bw[0]}/{bw[1]}' if bw else '-'):>10}  " + "".join(f"{c:>17}" for c in cells))
    print("\nsuggested per map (faster vs idle and no pool games lost):")
    for m in maps:
        if m in picks:
            print(f"  {m:<13}" + ", ".join(picks[m]))


if __name__ == "__main__":
    main()
