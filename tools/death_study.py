#!/usr/bin/env python3
"""Every death of ours in platform games, with its context: what we were doing, who killed us, how the fight started.

  python3 tools/death_study.py --ver 14 [--losses] [--source scrim] [--map ..] [--list]

Per death (decoded unit state + our stdout): the killer (an enemy champion within 4 tiles in the last 3 rounds = pvp,
else camp), our activity in the 12 rounds before (recalling, fleeing/disengaging, clearing a camp, walking to a goal,
banking), first contact (the first round in that window an enemy came within 5 tiles: our HP share then, allies vs
enemies within 5), and the gems lost. The summary groups deaths by activity and contact so the cause with the most
gems lost stands out. --list prints every death.
"""
from __future__ import annotations

import argparse
import collections
import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import platform_pull as pp  # noqa: E402
import replay_units as ru  # noqa: E402

X, Y, HP, ALIVE, GEMS = 0, 1, 2, 3, 4
CH = ru.CH
WINDOW = 12
NAMES = {"cassi": "cassi_and_issac", "issac": "cassi_and_issac"}


def cheb(a, b) -> int:
    return max(abs(a[X] - b[X]), abs(a[Y] - b[Y]))


def events(d: Path, side: str) -> dict[str, list[tuple[int, str, str]]]:
    """Our telemetry per champion name: [(round, event, rest)]."""
    f = d / f"team-{side}.stdout"
    out = collections.defaultdict(list)
    if not f.exists():
        return out
    for ln in f.read_bytes().decode("utf-8", "replace").replace("\x00", "\n").splitlines():
        p = ln.strip().split("|", 4)
        if len(p) >= 4 and p[0] == "T" and p[1].isdigit():
            out[p[2]].append((int(p[1]), p[3], p[4] if len(p) > 4 else ""))
    return out


def activity(ev: list[tuple[int, str, str]], r: int, ch: int) -> str:
    """What the champion was doing just before dying (latest telemetry first)."""
    if ch == ru.CH_RECALL:
        return "recalling"
    win = [e for e in ev if r - WINDOW <= e[0] <= r]
    names = [e[1] for e in win]
    if "recall" in names[-3:]:
        return "recalling"
    if "flee" in names or "disengage" in names or "retreat" in names:
        return "fleeing"
    if "bank" in names[-2:] or "tribute" in names[-2:]:
        return "banking"
    last_goal = max((e[0] for e in ev if e[1] == "goal" and e[0] <= r), default=-1)
    last_end = max((e[0] for e in ev if e[1] in ("cleared", "drop", "stuck") and e[0] <= r), default=-1)
    if last_goal > last_end:
        return "camp trip"
    return "other"


def study(d: Path, u: dict, meta: dict) -> list[dict]:
    us = "ab".index(meta["side"])
    st, ch, rounds = u["state"], u["champs"], u["rounds"]
    ev = events(d, meta["side"])
    maxhp = [max(s[HP] for s in st[k]) for k in range(len(ch))]
    mine = [k for k, c in enumerate(ch) if c["team"] == us]
    theirs = [k for k, c in enumerate(ch) if c["team"] != us]
    out = []
    for k in mine:
        name = NAMES.get(ch[k]["type"], ch[k]["type"])
        for i in range(1, len(rounds)):
            if not (st[k][i - 1][ALIVE] and not st[k][i][ALIVE]):
                continue
            p = st[k][i - 1]
            near = lambda j, r, t: st[j][r][ALIVE] and cheb(st[k][r], st[j][r]) <= t  # noqa: E731
            killers = {ch[j]["type"] for j in theirs for r in range(max(0, i - 3), i) if near(j, r, 4)}
            contact = next((r for r in range(max(0, i - WINDOW), i) if any(near(j, r, 5) for j in theirs)), None)
            c = {}
            if contact is not None:
                c = {"hp": st[k][contact][HP] / maxhp[k], "allies": sum(near(j, contact, 5) for j in mine if j != k),
                     "enemies": sum(near(j, contact, 5) for j in theirs), "rounds": i - contact}
            out.append({"map": meta["map"], "game": d.name[:8], "round": rounds[i], "champ": name, "gems": p[GEMS],
                        "by": "pvp" if killers else "camp", "killers": sorted(killers),
                        "act": activity(ev.get(name, []) or ev.get(ch[k]["type"], []), rounds[i], p[CH]),
                        "contact": c, "allies_at_death": sum(near(j, i - 1, 4) for j in mine if j != k)})
    return out


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--ver")
    ap.add_argument("--source")
    ap.add_argument("--map", nargs="*")
    ap.add_argument("--losses", action="store_true")
    ap.add_argument("--scrims", help="only the games of the scrim groups in this replays/scrims-<date>.json")
    ap.add_argument("--list", action="store_true")
    args = ap.parse_args()
    groups = {v["groupId"] for v in json.loads(Path(args.scrims).read_text()).values()} if args.scrims else None
    dirs = []
    for d in sorted(pp.DIR.iterdir()):
        f = d / "meta.json"
        if not f.exists() or not (d / "replay.repl26a").exists():
            continue
        m = json.loads(f.read_text())
        if not m.get("side") or (args.ver and m.get("ver") != args.ver) or (args.source and m.get("source") != args.source):
            continue
        if (args.map and m["map"] not in args.map) or (groups is not None and m.get("groupId") not in groups):
            continue
        res = next((t["result"] for t in m["teams"] if t["side"] == m["side"]), None)
        if args.losses and res != "loss":
            continue
        dirs.append((d, m))
    units = ru.decode_units([d / "replay.repl26a" for d, _ in dirs], jobs=8)
    deaths = [x for d, m in dirs for x in study(d, units[d / "replay.repl26a"], m)]
    n = max(1, len(dirs))
    print(f"{len(dirs)} games, {len(deaths)} deaths ({len(deaths) / n:.1f}/game), gems lost {sum(x['gems'] for x in deaths)}"
          f" ({sum(x['gems'] for x in deaths) / n:.0f}/game), pvp {sum(x['by'] == 'pvp' for x in deaths)}")
    if args.list:
        for x in deaths:
            c = x["contact"]
            cs = f"contact -{c['rounds']:>2} hp {c['hp']:.0%} {c['allies'] + 1}v{c['enemies']}" if c else "no contact"
            print(f"  {x['map']:<12} {x['game']} r{x['round']:>4} {x['champ']:<16} {x['by']:<4} {x['act']:<10} gems {x['gems']:>3}"
                  f"  {cs:<28} allies@death {x['allies_at_death']}  {','.join(x['killers'])}")

    def table(key, label):
        g = collections.defaultdict(list)
        for x in deaths:
            g[key(x)].append(x)
        print(f"\nby {label}:")
        for kk, xs in sorted(g.items(), key=lambda t: -sum(x["gems"] for x in t[1])):
            print(f"  {kk:<28} {len(xs):>3} deaths  gems lost {sum(x['gems'] for x in xs):>5}")

    table(lambda x: f"{x['by']} / {x['act']}", "killer / activity")
    table(lambda x: "no contact" if not x["contact"] else
          ("outnumbered" if x["contact"]["enemies"] > x["contact"]["allies"] + 1 else "even or ahead")
          + (" low hp" if x["contact"]["hp"] < 0.5 else " healthy"), "first contact")
    table(lambda x: x["champ"], "champion")
    table(lambda x: ",".join(x["killers"]) or "-", "killers")


if __name__ == "__main__":
    main()
