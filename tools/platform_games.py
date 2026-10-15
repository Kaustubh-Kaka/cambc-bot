#!/usr/bin/env python3
"""Summarize platform match downloads (replay zip + logs zip per match) from our own telemetry.

The platform bundle holds only our team's stdout (team-a or team-b = our side) and the binary
replay, no statistics. Map is identified from our draft bot's mapfeat line.

  python3 tools/platform_games.py replays/real/game1 replays/real/game2 [--deaths]
"""
from __future__ import annotations

import argparse
import collections
import glob
import json
import sys
import zipfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import deaths as dz  # noqa: E402
import harness  # noqa: E402

ROOT = harness.ROOT


def map_groups() -> dict:
    """(map, side) -> {group id: (gems, gold)} from the local roster data's mapgroup telemetry."""
    out = {}
    for p in glob.glob(str(ROOT / "matches" / "roster" / "data1" / "mapfeat*.json")):
        for k, f in json.loads(Path(p).read_text()).items():
            out[k] = {g["id"]: (g["gems"], g["goldv"]) for g in f["group_list"]}
    return out


def identify(goals: dict, groups: dict) -> str:
    """Platform bundles lack the draft process's stdout (no mapfeat), so match the camp groups our
    champions targeted (id -> gems, gold from goal lines) against each known map's group table."""
    best, score = "?", 0
    for k, table in groups.items():
        hits = sum(1 for gid, v in goals.items() if table.get(gid) == v)
        if hits == len(goals) and hits > score:
            best, score = k, hits
    return best


def lines_of(z: Path) -> tuple[str, list[str]]:
    with zipfile.ZipFile(z) as zf:
        name = next(n for n in zf.namelist() if n.endswith(".stdout"))
        txt = zf.read(name).decode("utf-8", "replace").replace("\x00", "")
    return name[5], txt.splitlines()  # 'a' or 'b'


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("dirs", nargs="+")
    ap.add_argument("--deaths", action="store_true", help="print each death's 5-turn lead-up")
    args = ap.parse_args()
    groups = map_groups()
    for d in args.dirs:
        for z in sorted(Path(d).glob("*.zip")):
            if z.name.endswith("-logs.zip"):
                continue
            letter, lines = lines_of(z)
            ev = collections.Counter()
            goals, last, champs, tributed, errs, lost = {}, 0, set(), 0, [], 0
            per_champ = collections.Counter()
            for ln in lines:
                p = ln.split("|", 4)
                if len(p) < 5 or p[0] != "T":
                    continue
                last = max(last, int(p[1]))
                ev[p[3]] += 1
                kv = dz.kv(p[4])
                if p[3] == "goal":
                    goals[kv["group"]] = (kv["gems"], kv["gold"])
                if p[2] != "draft":
                    champs.add(p[2])
                if p[3] == "tribute":
                    tributed += kv.get("gems", 0)  # bag when the tribute starts (~ gems banked)
                if p[3] == "death":
                    lost += kv.get("gems", 0)
                    per_champ[p[2]] += 1
                if p[3] == "error" and len(errs) < 3:
                    errs.append(ln[:140])
            m = identify(goals, groups)
            print(f"{d.split('/')[-1]}/{z.stem[:8]}  map {m:<10} side {letter}  end r{last:<5} "
                  f"team {'+'.join(sorted(champs))}")
            print(f"    tributed~{tributed}  gems lost on death {lost}  deaths by champ "
                  + ", ".join(f"{k} {v}" for k, v in per_champ.most_common()))
            print(f"    deaths {ev['death']}  tributes {ev['tribute']}  recalls {ev['recall']}  "
                  f"retreats {ev['retreat']}  flees {ev['flee']}  stuck {ev['stuck']}  errors {ev['error']}  "
                  f"fuelspikes {ev['fuelspike']}")
            for e in errs:
                print("    " + e)
            # death classification via deaths.py logic
            tmp = []
            cur = None
            for ln in lines:
                p = ln.split("|", 4)
                if len(p) < 5 or p[0] != "T":
                    continue
                if p[3] == "death":
                    cur = {"round": int(p[1]), "champ": p[2], **dz.kv(p[4]), "pre": []}
                    tmp.append(cur)
                elif p[3] == "pre" and cur and cur["champ"] == p[2]:
                    cur["pre"].append(dz.kv(p[4]))
            cats = collections.Counter(dz.classify(x) for x in tmp)
            if cats:
                print("    death causes: " + ", ".join(f"{k} {v}" for k, v in cats.most_common()))
            if args.deaths:
                for x in tmp:
                    print(f"      r{x['round']} {x['champ']} bag {x.get('gems', 0)} -> {dz.classify(x)}")
                    for s in x["pre"]:
                        print(f"         -{s['ago']} hp {s['hp']:>4} en {s['en']} ed {s['ed']:>2} ehp {s['ehp']:>5} "
                              f"camps {s['camps']} bag {s['bag']:>3} {s['ph']}")


if __name__ == "__main__":
    main()
