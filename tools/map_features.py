#!/usr/bin/env python3
"""Map features (what a map-agnostic bot can compute in its draft turn), for any .map26a: size, open share, team size,
spawn walk (BFS over walkable tiles between the two spawn areas), camp groups mirrored over the map's symmetry, gems /
gold on offer, gem groups a squad can take, monoliths, groups nearer us than them, contested groups, gold race, altars.

  python3 tools/map_features.py [maps/*.map26a | --set gen] [--csv out.csv]
"""
from __future__ import annotations

import argparse
import collections
import json
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import replay_stats  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
# camp values (map profile: single-camp groups): gems, gold, damage per round (SUMMARY camp table, rough)
CAMP = {"wolf": (22, 90), "elk": (36, 160), "gold": (0, 35), "gem": (24, 0), "monolith": (200, 300)}


def profiles(files: list[Path]) -> list[dict]:
    out = subprocess.run(["node", str(ROOT / "tools" / "map_profile.js"), str(replay_stats.engine_wasm())] + [str(f) for f in files],
                         capture_output=True, text=True, check=True).stdout
    return [json.loads(ln) for ln in out.splitlines() if ln.strip()]


def mirror(d: dict, x: int, y: int) -> tuple[int, int]:
    W, H = d["W"], d["H"]
    return (W - 1 - x, y) if d["sym"] == 0 else (x, H - 1 - y) if d["sym"] == 1 else (W - 1 - x, H - 1 - y)


def bfs(d: dict, starts: list[tuple[int, int]]) -> dict:
    W, H, rows = d["W"], d["H"], d["rows"]
    dist = {s: 0 for s in starts}
    q = collections.deque(starts)
    while q:
        x, y = q.popleft()
        for dx in (-1, 0, 1):
            for dy in (-1, 0, 1):
                n = (x + dx, y + dy)
                if (dx or dy) and 0 <= n[0] < W and 0 <= n[1] < H and n not in dist and rows[n[1]][n[0]] not in "WH":
                    dist[n] = dist[(x, y)] + 1
                    q.append(n)
    return dist


def features(d: dict) -> dict:
    W, H = d["W"], d["H"]
    x0, y0, x1, y1 = d["spawn"]
    sa = [(x, y) for x in range(x0, x1 + 1) for y in range(y0, y1 + 1)]
    sb = [mirror(d, x, y) for x, y in sa]
    da, db = bfs(d, sa), bfs(d, sb)
    walk = min((da.get(t, 1 << 20) for t in sb), default=-1)
    groups = []
    for g in d["groups"]:
        for side in (0, 1):
            camps = g["camps"] if side == 0 else [(k, *mirror(d, x, y)) for k, x, y in g["camps"]]
            # walk distance from each spawn to the group (nearest walkable neighbour of a camp tile)
            def near(dist):
                best = 1 << 20
                for _, x, y in camps:
                    for dx in (-1, 0, 1):
                        for dy in (-1, 0, 1):
                            best = min(best, dist.get((x + dx, y + dy), 1 << 20))
                return best
            groups.append({"gems": g["gem"], "gold": g["gold"], "n": g["n"], "mono": any(c[0] == "monolith" for c in camps),
                           "da": near(da), "db": near(db)})
            if all((k, *mirror(d, x, y)) == (k, x, y) for k, x, y in g["camps"]):
                break  # a group on the mirror line maps onto itself
    reach = [g for g in groups if g["da"] < 1 << 19]
    gem_groups = [g for g in reach if g["gems"] > 0]
    small_gem = [g for g in gem_groups if not g["mono"] and g["n"] <= 4]
    open_share = sum(r.count(".") + r.count("B") for r in d["rows"]) / (W * H)
    return {
        "map": d["map"], "W": W, "H": H, "area": W * H, "sym": d["sym"], "team": d["team"], "open": round(open_share, 3),
        "walls": d["walls"], "holes": d["holes"], "bushes": d["bushes"], "altars": len(d["altars"]),
        "spawn_walk": walk, "groups": len(groups), "gem_groups": len(gem_groups), "small_gem_groups": len(small_gem),
        "mono": sum(g["mono"] for g in groups), "gems_total": sum(g["gems"] for g in groups), "gold_total": sum(g["gold"] for g in groups),
        "gems_ours": sum(g["gems"] for g in reach if g["da"] < g["db"]),
        "contested": sum(1 for g in gem_groups if abs(g["da"] - g["db"]) <= 6),
        "gold_race": not small_gem, "mean_gem_dist": round(sum(g["da"] for g in gem_groups) / max(1, len(gem_groups)), 1),
        "gem_per_walk": round(sum(g["gems"] / (g["da"] + 10) for g in gem_groups if g["da"] < g["db"] + 3), 2),
    }


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("files", nargs="*")
    ap.add_argument("--set", help="maps_var/<set>/*.map26a")
    ap.add_argument("--csv")
    a = ap.parse_args()
    files = [Path(f) for f in a.files] if a.files else []
    if a.set:
        files += sorted((ROOT / "maps_var" / a.set).glob("*.map26a"))
    if not files:
        files = sorted((ROOT / "maps").glob("*.map26a"))
    rows = [features(d) for d in profiles(files)]
    keys = list(rows[0])
    if a.csv:
        Path(a.csv).write_text(",".join(keys) + "\n" + "\n".join(",".join(str(r[k]) for k in keys) for r in rows) + "\n")
    show = ["map", "W", "H", "team", "open", "spawn_walk", "groups", "gem_groups", "small_gem_groups", "mono", "gems_total", "gems_ours",
            "contested", "gold_race", "mean_gem_dist", "altars"]
    print(" ".join(f"{k[:10]:>10}" for k in show))
    for r in rows:
        print(" ".join(f"{str(r[k])[:10]:>10}" for k in show))


if __name__ == "__main__":
    main()
