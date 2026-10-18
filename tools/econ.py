#!/usr/bin/env python3
"""Both teams' economy and survival from platform replays (decoded unit state): where a game is won or lost.

  python3 tools/econ.py --ver 14 [--losses] [--map rows ..] [--source scrim|pull|manual] [--by-map]
  python3 tools/econ.py --team "Intercontinental Fish" [--by-map]   # any team's games ("us" = that team)

Per game (us/them): farm rate (gems collected per 100 alive champion-rounds), gems collected by rounds 150/300/500,
gems per pickup (66 = a whole 3-wolf group alone, 22-33 = shared clears), tributes and mean bag, share of time dead,
cohesion (an ally within 4 tiles); then means over wins and losses. Needs node (tools/replay_units.py).
STRATEGY 7x/8a: v12 lost on farming (24.6 vs 36.8), v14 loses on deaths (dead 26% vs 4%).
"""
from __future__ import annotations

import argparse
import collections
import json
import statistics
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import platform_pull as pp  # noqa: E402
import replay_units as ru  # noqa: E402
import team_shape as ts  # noqa: E402

X, Y, HP, ALIVE, GEMS = 0, 1, 2, 3, 4
KEYS = ("rate", "g150", "g300", "g500", "per_pick", "tribs", "bag", "dead", "coh")


def team_econ(u: dict, t: int) -> dict:
    st, ch, T = u["state"], u["champs"], len(u["rounds"])
    col = {150: 0, 300: 0, 500: 0}
    picks, tribs = [], []
    alive = dead = 0
    for k, c in enumerate(ch):
        if c["team"] != t:
            continue
        for i in range(1, T):
            a, b = st[k][i - 1], st[k][i]
            if not b[ALIVE]:
                dead += 1
                continue
            alive += 1
            if not a[ALIVE]:
                continue
            d = b[GEMS] - a[GEMS]
            if d > 0:
                picks.append(d)
                for R in col:
                    col[R] += d if i <= R else 0
            elif d < 0 and b[HP] > 0:
                tribs.append(-d)
    return {"rate": sum(picks) / max(1, alive) * 100, "g150": col[150], "g300": col[300], "g500": col[500],
            "per_pick": statistics.mean(picks) if picks else 0.0, "tribs": len(tribs),
            "bag": statistics.mean(tribs) if tribs else 0.0, "dead": dead / max(1, alive + dead),
            "coh": ts.shape(u)["ab"[t]]["cohesion"]}


def fmt(k: str, a: float, b: float) -> str:
    return f"{k} {a:.0%}/{b:.0%}" if k in ("dead", "coh") else f"{k} {a:.0f}/{b:.0f}" if k.startswith(("g", "tribs")) else f"{k} {a:.1f}/{b:.1f}"


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--ver", help="our bot version (meta.json ver)")
    ap.add_argument("--source", help="meta.json source: pull, manual, scrim, legacy")
    ap.add_argument("--map", nargs="*")
    ap.add_argument("--losses", action="store_true")
    ap.add_argument("--scrims", help="only the games of the scrim groups in this replays/scrims-<date>.json")
    ap.add_argument("--by-map", action="store_true", help="means per map instead of per game")
    ap.add_argument("--team", help="another team's id or name: its games, with it as 'us'")
    ap.add_argument("--jobs", type=int, default=8)
    args = ap.parse_args()
    groups = {v["groupId"] for v in json.loads(Path(args.scrims).read_text()).values()} if args.scrims else None
    rows = []
    for r in pp.load(args.team):
        meta = json.loads((r["dir"] / "meta.json").read_text())
        if (r["dir"] / "replay.repl26a").exists() and (not args.ver or r["ver"] == args.ver) \
                and (not args.source or meta.get("source") == args.source) and (not args.map or r["map"] in args.map) \
                and (not args.losses or r["result"] == "loss") and (groups is None or meta.get("groupId") in groups):
            rows.append(r)
    if not rows:
        sys.exit("no games with replays match")
    dec = ru.decode_units([r["dir"] / "replay.repl26a" for r in rows], args.jobs)
    agg = collections.defaultdict(lambda: collections.defaultdict(list))
    for r in rows:
        u = dec[r["dir"] / "replay.repl26a"]
        if "error" in u:
            print(r["id"][:8], u["error"])
            continue
        us = 0 if r["side"] == "a" else 1
        e = {"us": team_econ(u, us), "them": team_econ(u, 1 - us)}
        key = r["map"] if args.by_map else r["result"]
        for who in e:
            for k in KEYS:
                agg[(key, who)][k].append(e[who][k])
        if not args.by_map:
            print(f"{r['map']:<11} {r['result']:<4} {r['opp'][:18]:<18} " + "  ".join(fmt(k, e["us"][k], e["them"][k]) for k in KEYS))
    print("\nmeans (us/them):")
    for key in sorted({k for k, _ in agg}):
        d, o = agg[(key, "us")], agg[(key, "them")]
        print(f"  {key:<11} n={len(d['rate']):<3d} " + "  ".join(fmt(k, statistics.mean(d[k]), statistics.mean(o[k])) for k in KEYS))


if __name__ == "__main__":
    main()
