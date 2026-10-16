#!/usr/bin/env python3
"""Per-map breakdown of finished pool_eval games: W/L, margin and deaths per (bot, opponent, map).

  python3 tools/pool_maps.py main-v11 main-bot --opp opp-rep-ward opp-rep-tank
"""
from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent


def load(bot: str, opp: str) -> dict[str, list[tuple[int, int, int]]]:
    out: dict[str, list[tuple[int, int, int]]] = {}
    for d in sorted((ROOT / "matches" / "pool" / bot).glob(f"{opp}-*-s[01]")):
        f = harness.find_stats(d)
        if f is None:
            continue
        m, side = d.name[len(opp) + 1:].rsplit("-s", 1)
        us = int(side)
        s = harness.load_stats(f)
        teams = {t["team"]: t for t in s["teams"]}
        win = {"teamA": 0, "teamB": 1}.get(s.get("outcome", "")) == us
        deaths = sum(c["deaths"] for c in s["champions"] if c["team"] == us)
        out.setdefault(m, []).append((int(win), teams[us]["submittedGems"] - teams[1 - us]["submittedGems"], deaths))
    return out


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("bots", nargs="+")
    ap.add_argument("--opp", nargs="+", required=True)
    a = ap.parse_args()
    for opp in a.opp:
        data = {b: load(b, opp) for b in a.bots}
        maps = sorted({m for d in data.values() for m in d})
        print(f"vs {opp}")
        print(f"  {'map':<11}" + "".join(f"{b[-14:]:>24}" for b in a.bots))
        for m in maps:
            cells = []
            for b in a.bots:
                g = data[b].get(m, [])
                cells.append(f"{sum(x[0] for x in g)}/{len(g)} {sum(x[1] for x in g):+6d} d{sum(x[2] for x in g):>3}")
            print(f"  {m:<11}" + "".join(f"{c:>24}" for c in cells))


if __name__ == "__main__":
    main()
