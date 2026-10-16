#!/usr/bin/env python3
"""Per-team game profile from cambc >= 2.2 statistics JSON: a local `--statistics s.json --json` file
or a platform `cambc matches summary <id> --json` (same schema). Replaces replay decoding for most analysis:
tributes, deaths by cause, gem theft, fuel exhaustion, wards, buys and final builds come straight from the
engine's event log. Altar locks and positions still need tools/replay_units.py.

  python3 tools/stats_events.py matches/<tag>/<game>/stats.json [..]    # one block per game
  python3 tools/stats_events.py replays/real/platform/<id>/summary.json.gz --json
"""
from __future__ import annotations

import argparse
import collections
import gzip
import json
import sys
from pathlib import Path

MARKS = (250, 500, 750, 1000)


def load_raw(path: Path) -> dict:
    data = path.read_bytes()
    return json.loads(gzip.decompress(data) if data[:2] == b"\x1f\x8b" else data)


def at(runs: list[dict], rnd: int) -> int:
    """Value of a run-length timeline (one sample per round) at round rnd; the last value past the end."""
    t, v = 0, 0
    for r in runs:
        v = int(float(r["value"]))
        t += r["duration"]
        if t > rnd:
            break
    return v


def profile(raw: dict) -> dict:
    """{"round", "outcome", "teams": {"teamA": {...}, "teamB": {...}}}. Rounds are engine rounds."""
    teams = {t: collections.defaultdict(int) for t in ("teamA", "teamB")}
    for t in teams.values():
        for k in ("tribute_rounds", "tribute_gems", "fuel_out", "deaths", "draft", "builds", "locks_bought", "clears",
                  "buys", "emblems", "gem_drops"):
            t[k] = []
    for t in raw["teams"]:
        teams[t["team"]]["score"] = int(t["submittedGems"])
    for d in raw.get("roster", {}).get("draft", []):
        teams[d["team"]]["draft"].append(d["champion"])
    for tl in raw.get("teamTimelines", []):
        if tl["metric"] == "submittedGems":
            for m in MARKS:
                teams[tl["owner"]][f"g{m}"] = at(tl["runs"], m)
    for e in raw["events"]:
        o = e["owner"]
        if o.get("kind") != "champion":
            continue
        t, name = teams[o["team"]], o["name"]
        for x in e["entries"]:
            rnd, val = x["timestamp"]["round"], int(float(x["value"]))
            k = e["kind"]
            if k == "gemSubmission":
                t["tributes"] += 1
                t["tribute_rounds"].append(rnd)
                t["tribute_gems"].append(val)
            elif k == "death":
                t["deaths_" + x["context"]] += 1  # camp | champion
                t["deaths"].append((rnd, name, x["context"], x["x"], x["y"]))
            elif k == "gemLoss":
                t["gems_lost_" + x["context"]] += val
                t["gem_drops"].append((rnd, name, val, x["context"]))
            elif k == "gemCollection":
                t["gems_" + ("farmed" if x["context"] == "campGroup" else "stolen")] += val
            elif k == "fuelExhausted":
                t["fuel_out"].append((rnd, name))
            elif k == "wardPlacement":
                t["wards"] += 1
            elif k == "campClear":
                t["camps"] += 1
                t["clears"].append((rnd, x["target"].get("id"), name))
            elif k == "buyItem":
                t["buys"].append((rnd, name, x["target"].get("name", "")))
            elif k == "itemCombination":
                t["emblems"].append((rnd, name, x["target"].get("name", "")))
            elif k == "kill":
                t["kills"] += 1
            elif k == "buyConsumable" and x["target"].get("name") == "Altar Lock":
                t["locks_bought"].append(rnd)
            elif k == "botFault":
                t["faults"] += 1
    for c in raw["champions"]:
        t = teams[c["team"]]
        m = c.get("metrics", {})
        t["gold"] += int(float(m.get("earnedGold", 0)))
        t["spent"] += int(float(m.get("spentGold", 0)))
        t["builds"].append((c["name"], {i["item"]: i["quantity"] for i in c.get("items", [])}))
    for t in teams.values():
        t["first_tribute"] = min(t["tribute_rounds"], default=0)
        for k in ("clears", "buys", "emblems", "deaths", "gem_drops"):
            t[k].sort()
    return {"round": int(raw["match"].get("roundsStarted", 0)), "outcome": raw["match"].get("outcome", ""),
            "teams": {k: dict(v) for k, v in teams.items()}}


def line(t: dict) -> str:
    return (f"score {t.get('score', 0):5d}  trib {t.get('tributes', 0):3d} (1st r{t['first_tribute']:4d})  "
            f"@500 {t.get('g500', 0):4d}  deaths camp {t.get('deaths_camp', 0)} pvp {t.get('deaths_champion', 0)}  "
            f"kills {t.get('kills', 0)}  stolen {t.get('gems_stolen', 0):3d}  wards {t.get('wards', 0):4d}  "
            f"locks {len(t['locks_bought'])}  gold {t.get('gold', 0):5d}  fuel_out {len(t['fuel_out'])}")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("files", nargs="+", type=Path)
    ap.add_argument("--json", action="store_true")
    args = ap.parse_args()
    for f in args.files:
        p = profile(load_raw(f))
        if args.json:
            json.dump(p, sys.stdout)
            print()
            continue
        print(f"{f}  round {p['round']}  winner {p['outcome']}")
        for k, t in p["teams"].items():
            print(f"  {k}  {'+'.join(t['draft'])}\n    {line(t)}")
            if t["fuel_out"]:
                print(f"    fuel out: {t['fuel_out'][:8]}")


if __name__ == "__main__":
    main()
