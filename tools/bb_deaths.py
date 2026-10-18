#!/usr/bin/env python3
"""Death classes from Forge's FORGE_BLACKBOX dumps in our platform stdout (hybrid bots; larp's tools/bbparse.py logic on
our replays/platform store). Each death line holds the champion's last six decisions:
`[r<round> <action> br<branch> hp<hp> adv<advantage x100> dng<danger> near<nearest enemy> (<x>,<y>) g<gems>]`.

  python3 tools/bb_deaths.py --ver 26 [--map swirl ..] [--source scrim] [--opp Nyxius ..] [--losses] [--rows]

Classes (larp's): channel = died channelling (recall/capture); no_enemy_seen = no enemy in any of the six decisions (camp,
or unseen damage); engaged = one of them was a kill/engage decision; contact_no_engage = enemies near, never engaged.
"""
from __future__ import annotations

import argparse
import collections
import json
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
STORE = ROOT / "replays" / "platform"
ENTRY = re.compile(r"\[r(-?\d+) (\w+) br(-?\d+) hp(-?\d+) adv(-?\d+) dng(-?\d+) near(-?\d+) \((-?\d+),(-?\d+)\) g(-?\d+)\]")
LINE = re.compile(r"BLACKBOX (\w+) died r(\d+):(.*)")
BR = {-2: "nochk", -1: "-", 0: "KILL", 1: "danger", 2: "ENGAGE", 3: "backoff", 4: "rich", 5: "chan", 6: "poke", 7: "leave", 8: "stand",
      9: "join", 10: "COMMIT"}  # 9/10: team fight layer (v31+): walk to a live team fight / engage below the solo threshold
CLASSES = ("engaged", "contact_no_engage", "channel", "no_enemy_seen")


def games(a):
    for meta in sorted(STORE.glob("*/meta.json")):
        m = json.loads(meta.read_text())
        if a.ver and str(m.get("ver")) not in a.ver:
            continue
        if a.map and m["map"].replace("_", "-") not in a.map:
            continue
        if a.source and m.get("source") != a.source:
            continue
        us = next(t for t in m["teams"] if t["side"] == m["side"])
        them = next(t for t in m["teams"] if t["side"] != m["side"])
        if a.opp and them["name"] not in a.opp:
            continue
        if a.losses and us["result"] == "win":
            continue
        out = meta.parent / f"team-{m['side']}.stdout"
        if out.exists():
            yield m, us, them, out.read_bytes().replace(b"\0", b"").decode(errors="replace")


def classify(es):
    if es[-1][1] == "channel":
        return "channel"
    if all(e[6] in (99, -1) for e in es):
        return "no_enemy_seen"
    if any(e[2] in (0, 2, 10) for e in es):
        return "engaged"
    return "contact_no_engage"


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--ver", nargs="*", default=["26"])
    ap.add_argument("--map", nargs="*")
    ap.add_argument("--source")
    ap.add_argument("--opp", nargs="*")
    ap.add_argument("--losses", action="store_true")
    ap.add_argument("--rows", action="store_true", help="print every death with its six decisions")
    a = ap.parse_args()
    bymap = collections.defaultdict(collections.Counter)
    who = collections.Counter()
    early = collections.Counter()
    ngames = collections.Counter()
    for m, us, them, txt in games(a):
        mp = m["map"].replace("_", "-")
        ngames[mp] += 1
        for line in txt.split("\n"):
            mm = LINE.search(line)
            if not mm:
                continue
            es = [(int(e[0]), e[1], *map(int, e[2:])) for e in ENTRY.findall(mm.group(3))]
            if not es:
                continue
            c = classify(es)
            bymap[mp][c] += 1
            who[(mm.group(1), c)] += 1
            early[(mp, int(mm.group(2)) < 300)] += 1
            if a.rows:
                adv = max((e[4] for e in es if e[2] in (0, 2)), default=-1)
                print(f"{mp:<11} {m['matchId'][:8]} vs {them['name'][:16]:<16} {us['result']:<4} {mm.group(1):<8} r{mm.group(2):<5} "
                      f"{c:<17} maxadv {adv / 100:5.1f}  " + " ".join(f"{e[1][:6]}/{BR.get(e[2], e[2])}/{e[3]}/a{e[4] / 100:g}/n{e[6]}" for e in es))
    print(f"{'map':<12}{'games':>6}{'deaths':>8}{'/game':>7}  " + "".join(f"{c:>19}" for c in CLASSES) + "   <r300")
    tot = collections.Counter()
    for mp in sorted(bymap):
        c = bymap[mp]
        n = sum(c.values())
        tot.update(c)
        print(f"{mp:<12}{ngames[mp]:>6}{n:>8}{n / ngames[mp]:>7.1f}  " + "".join(f"{c[k]:>12} ({100 * c[k] / n:3.0f}%)" for k in CLASSES)
              + f"   {early[(mp, True)]:>4}")
    n = sum(tot.values())
    if n:
        print(f"{'all':<12}{sum(ngames.values()):>6}{n:>8}{n / max(1, sum(ngames.values())):>7.1f}  "
              + "".join(f"{tot[k]:>12} ({100 * tot[k] / n:3.0f}%)" for k in CLASSES))
        print("by champion:", ", ".join(f"{w}/{c} {k}" for (w, c), k in who.most_common(12)))


if __name__ == "__main__":
    main()
