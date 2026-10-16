#!/usr/bin/env python3
"""Per-map strategy comparison from pulled platform games (tools/platform_pull.py): how the teams that beat us
play each map, against how we play it. Uses the summary events (both teams): opening route (camp groups cleared,
in order), tribute timing and size, gold, first emblem, fights, where and with what bag we die.

  python3 tools/platform_maps.py [--since 2026-10-16T11:30] [--maps rows ambush] [--team <id|name>]
"""
from __future__ import annotations

import argparse
import collections
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import platform_pull as pp  # noqa: E402


def mean(xs) -> float:
    xs = list(xs)
    return sum(xs) / len(xs) if xs else 0.0


def opening(t: dict, n: int = 4) -> str:
    """First n camp groups the team cleared (group ids are the engine's, stable per map)."""
    seen = []
    for _, gid, _ in t["clears"]:
        if gid not in seen:
            seen.append(gid)
        if len(seen) == n:
            break
    return "-".join(map(str, seen))


def first_emblem(t: dict) -> tuple[int, str]:
    if not t["emblems"]:
        return 0, "-"
    r, _, item = t["emblems"][0]
    w = item.split()
    return r, f"{w[0]} {w[-1]}"


def row(t: dict) -> dict:
    trib = t["tribute_gems"]
    return {"score": t.get("score", 0), "@250": t.get("g250", 0), "@500": t.get("g500", 0),
            "trib": t.get("tributes", 0), "gems/trib": mean(trib), "1st trib": t["first_tribute"],
            "gold": t.get("gold", 0), "pvp d": t.get("deaths_champion", 0), "camp d": t.get("deaths_camp", 0),
            "dropped": sum(v for _, _, v, c in t["gem_drops"] if c == "champion"), "kills": t.get("kills", 0),
            "camps": t.get("camps", 0), "locks": len(t["locks_bought"]), "emblem@": first_emblem(t)[0]}


def block(title: str, rs: list[dict]) -> None:
    if not rs:
        return
    keys = list(row(rs[0]["us"]).keys())
    us = {k: mean(row(r["us"])[k] for r in rs) for k in keys}
    th = {k: mean(row(r["them"])[k] for r in rs) for k in keys}
    print(f"  {title} (n={len(rs)})  us/them: " + "  ".join(f"{k} {us[k]:.0f}/{th[k]:.0f}" for k in keys))


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--since", default="")
    ap.add_argument("--maps", nargs="*")
    ap.add_argument("--team", default=pp.OUR_TEAM)
    args = ap.parse_args()
    rows = [r for r in pp.load(args.team) if r["date"] >= args.since and (not args.maps or r["map"] in args.maps)]
    bymap = collections.defaultdict(list)
    for r in rows:
        bymap[r["map"]].append(r)
    for m, rs in sorted(bymap.items(), key=lambda kv: sum(r["result"] == "win" for r in kv[1]) / len(kv[1])):
        full = [r for r in rs if r["us"]]
        w = sum(r["result"] == "win" for r in rs)
        print(f"\n== {m}: won {w}/{len(rs)} ({100 * w / len(rs):.0f}%), {len(full)} with stats")
        lost = [r for r in full if r["result"] == "loss"]
        won = [r for r in full if r["result"] == "win"]
        block("lost", lost)
        block("won ", won)
        for r in lost:
            u, t = r["us"], r["them"]
            ue, te = first_emblem(u), first_emblem(t)
            drops = [(d[0], d[1], d[2]) for d in u["gem_drops"] if d[3] == "champion" and d[2] > 0]
            print(f"   L {r['score'] if 'score' in r else ''}{u['score']:4d}-{t['score']:<4d} r{r['round']:<4d} vs {r['opp'][:18]:<18} "
                  f"{'+'.join(c[:5] for c in t['draft'])}")
            print(f"      open us {opening(u):<14} them {opening(t):<14} | 1st trib {u['first_tribute']}/{t['first_tribute']}"
                  f"  gems/trib {mean(u['tribute_gems']):.0f}/{mean(t['tribute_gems']):.0f}  gold {u.get('gold', 0)}/{t.get('gold', 0)}"
                  f"  emblem r{ue[0]} {ue[1]} / r{te[0]} {te[1]}  locks {len(u['locks_bought'])}/{len(t['locks_bought'])}")
            if drops:
                print(f"      our gems lost to champions: {drops[:6]}")
        if won:
            print("   won openings: " + ", ".join(opening(r["us"], 3) for r in won[:8]))


if __name__ == "__main__":
    main()
