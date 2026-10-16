#!/usr/bin/env python3
"""Summarize platform match downloads (replay zip + logs zip per match) from our own telemetry.

The platform bundle holds only our team's stdout (team-a or team-b = our side) and the binary
replay, no statistics. Map is identified from our draft bot's mapfeat line.

  python3 tools/platform_games.py replays/real/game1 replays/real/game2 [--deaths]
  python3 tools/platform_games.py --classify replays/real          # extract + dedupe + one line per match

--classify extracts every bundle once into <root>/extracted/<match-id>/ (index.json maps ids to source
folders; the same match often appears in several downloads) and labels each match:
  WIN / LOSS / LOSS-lockout (a gap of more than 200 rounds without a tribute: enemy altar locks)
The real result, both scores and both drafts come from decoding the replay with the engine wasm
(tools/replay_stats.py, needs node); the map from the map file embedded in the replay.
Writes <root>/extracted/summary.json.
"""
from __future__ import annotations

import argparse
import collections
import glob
import json
import re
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


def extract(root: Path) -> Path:
    out = root / "extracted"
    out.mkdir(exist_ok=True)
    index: dict = {}
    for z in sorted(root.glob("game*/*.zip")):
        mid = z.name.replace("-logs.zip", "").replace(".zip", "")
        d = out / mid
        d.mkdir(exist_ok=True)
        with zipfile.ZipFile(z) as zf:
            for n in zf.namelist():
                if "/" in n or n.startswith(".") or (d / n).exists():
                    continue  # flat bundle members only
                (d / n).write_bytes(zf.read(n))
        index.setdefault(mid, []).append(str(z.relative_to(root)))
    (out / "index.json").write_text(json.dumps(index, indent=1))
    return out


def map_of_replay(replay: Path, maps: dict) -> str:
    """Replays embed the map file (at byte 14): exact identification."""
    b = replay.read_bytes()
    return next((m for m, mb in maps.items() if mb in b), "?")


V7_FIRST_GAME = 25  # replays/real/game25+ were played by main-v7 (game1-24: v3/v5)


def classify(root: Path) -> None:
    """One line per match. Uses the replay decoder (tools/replay_stats.py) for the real result and
    the opponent's draft, the embedded map for the map, and our stdout for lock-out gaps."""
    import replay_stats  # noqa: E402  (needs node)
    out = extract(root)
    todo = [r for r in sorted(out.glob("*/replay.repl26a")) if not (r.parent / "result.json").exists()]
    for r in replay_stats.decode(todo):
        (Path(r["file"]).parent / "result.json").write_text(json.dumps(r, indent=1))
    maps = {p.stem: p.read_bytes() for p in (ROOT / "maps").glob("*.map26a")}
    rows = []
    for d in sorted(p for p in out.iterdir() if p.is_dir()):
        so = next(d.glob("*.stdout"), None)
        res_p = d / "result.json"
        if so is None or not res_p.exists():
            continue
        res = json.loads(res_p.read_text())
        us = so.name[5]  # team-a.stdout / team-b.stdout: our side
        ui = "ab".index(us)
        T = [ln.split("|", 4) for ln in so.read_text(errors="replace").replace("\x00", "").splitlines()
             if ln.startswith("T|")]
        end = res.get("round", 0)
        tr = [int(p[1]) for p in T if p[3] == "tribute"]
        gap = max((b - a for a, b in zip([0] + tr, tr + [end])), default=end)
        gems = res.get("gems", [0, 0])
        drafts = res.get("drafts", [[], []])
        won = res.get("winner") == us
        kind = "WIN" if won else ("LOSS-lockout" if gap > 200 else "LOSS")
        # v3 deck: tavi stellar varg cassi ryth; v4/v5/v7 deck: tavi stellar ryth prism varg (varg 5th).
        # v7 (platform version 3) has v5's deck; only it emits `disengage`, and its games start at game25.
        srcs = json.loads((out / "index.json").read_text()).get(d.name, [])
        first_game = min((int(m.group(1)) for s in srcs if (m := re.match(r"game(\d+)", s))), default=0)
        ver = next((m.group(1) for p in T if p[3] == "mapid" and (m := re.search(r"ver=(\d+)", p[4]))), None)
        if ver:  # main-v9+ logs its version on the mapid line
            version = f"v{ver}"
        elif "varg" in drafts[ui][:3] and not any(p[3] == "mapid" for p in T):
            version = "v3"
        elif any(p[3] == "mapid" for p in T):  # only main-v8+ (platform version 4) logs the map id
            version = "v8"
        elif any(p[3] == "disengage" for p in T) or first_game >= V7_FIRST_GAME:
            version = "v7"
        else:
            version = "v5"
        rows.append(dict(map=map_of_replay(d / "replay.repl26a", maps), result=kind, us=gems[ui],
                         them=gems[1 - ui], round=end, gap=gap, deaths=sum(p[3] == "death" for p in T),
                         version=version, opp="+".join(drafts[1 - ui]), id=d.name[:8],
                         sources=",".join(sorted({s.split("/")[0] for s in
                                                  json.loads((out / "index.json").read_text()).get(d.name, [])}))))
    for r in sorted(rows, key=lambda r: (r["version"], r["map"], r["result"])):
        print(f"{r['version']} {r['map']:<10} {r['result']:<12} {r['us']:>5}-{r['them']:<5} r{r['round']:<5} "
              f"gap {r['gap']:>4} deaths {r['deaths']:>3}  vs {r['opp']:<40} {r['id']} ({r['sources']})")
    (out / "summary.json").write_text(json.dumps(rows, indent=1))
    for v in sorted({r["version"] for r in rows}):
        c = collections.Counter(r["result"] for r in rows if r["version"] == v)
        print(f"{v}: {sum(c.values())} matches  " + ", ".join(f"{k} {n}" for k, n in c.most_common()))


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("dirs", nargs="+")
    ap.add_argument("--classify", action="store_true", help="dirs[0] is the root holding game*/ folders")
    ap.add_argument("--deaths", action="store_true", help="print each death's 5-turn lead-up")
    args = ap.parse_args()
    if args.classify:
        classify(Path(args.dirs[0]))
        return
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
