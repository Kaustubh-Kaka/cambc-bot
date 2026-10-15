#!/usr/bin/env python3
"""Classify our champions' deaths from the death/pre telemetry (last 5 alive turns before a death).

  python3 tools/harness.py main-bot main-v3 --tag death-v3 --telemetry
  python3 tools/deaths.py death-v3 death-v2 [--side a] [--show 10]

Categories (from the last snapshot before death and the 5-turn window):
  pvp_outnumbered  fighting (phase pvp) with 2+ enemies near, or enemy HP > 2x ours
  pvp_even         fighting a 1v1 that went wrong
  fled_late        died while fleeing (flee started too late or path blocked)
  farm_ganked      farming/walking with enemies within 8 tiles and no pvp decision
  camp             no enemy near: killed by camps (retreat too late / bad estimate)
"""
from __future__ import annotations

import argparse
import collections
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness  # noqa: E402

ROOT = harness.ROOT


def kv(s: str) -> dict:
    out = {}
    for p in s.split():
        if "=" in p:
            k, v = p.split("=", 1)
            out[k] = int(v) if v.lstrip("-").isdigit() else v
    return out


def deaths_in(replay: Path, letter: str) -> list[dict]:
    out, cur = [], None
    for ln in harness.read_stdout(replay, letter):
        parts = ln.split("|", 4)
        if len(parts) < 5 or parts[0] != "T":
            continue
        _, rnd, champ, ev, rest = parts
        if ev == "death":
            cur = {"round": int(rnd), "champ": champ, **kv(rest), "pre": []}
            out.append(cur)
        elif ev == "pre" and cur is not None and cur["champ"] == champ:
            cur["pre"].append(kv(rest))
    return out


def classify(d: dict) -> str:
    pre = d["pre"]
    if not pre:
        return "unknown"
    last = pre[-1]
    phases = {s["ph"] for s in pre}
    en, ehp, hp = last["en"], last["ehp"], max(1, last["hp"])
    if last["ph"] == "flee" or ("flee" in phases and en):
        return "fled_late"
    if "pvp" in phases:
        return "pvp_outnumbered" if en >= 2 or ehp > 2 * hp else "pvp_even"
    if any(s["en"] for s in pre):
        return "farm_ganked"
    return "camp"


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("tags", nargs="+")
    ap.add_argument("--show", type=int, default=0, help="print N example deaths per category")
    args = ap.parse_args()

    all_d = []
    games = 0
    for tag in args.tags:
        for gdir in sorted((ROOT / "matches" / tag).glob("*-s[01]-r*")):
            side = int(gdir.name.split("-s")[-1][0])
            reps = sorted(gdir.glob("*.repl26a"), key=lambda p: p.stat().st_mtime)
            if not reps:
                continue
            games += 1
            for d in deaths_in(reps[-1], "ab"[side]):
                d["game"] = f"{tag}/{gdir.name}"
                d["cat"] = classify(d)
                all_d.append(d)

    print(f"{len(all_d)} deaths in {games} games ({len(all_d) / max(1, games):.2f}/game)\n")
    cats = collections.Counter(d["cat"] for d in all_d)
    bag = collections.Counter()
    for d in all_d:
        bag[d["cat"]] += d.get("gems", 0)
    print(f"{'category':<17}{'deaths':>7}{'share':>7}{'gems lost':>10}")
    for c, n in cats.most_common():
        print(f"{c:<17}{n:>7}{100 * n / len(all_d):>6.0f}%{bag[c]:>10}")

    print("\nper champion:")
    per = collections.defaultdict(collections.Counter)
    for d in all_d:
        per[d["champ"]][d["cat"]] += 1
    for ch, c in sorted(per.items(), key=lambda t: -sum(t[1].values())):
        tot = sum(c.values())
        print(f"  {ch:<16}{tot:>4} ({tot / max(1, games):.2f}/game)  " + ", ".join(f"{k} {v}" for k, v in c.most_common()))

    # How much warning did we have? First snapshot with an enemy near, and our HP vs theirs then.
    print("\nwarning before pvp/gank deaths (first snapshot with enemies near):")
    for c in ("pvp_outnumbered", "pvp_even", "fled_late", "farm_ganked"):
        ds = [d for d in all_d if d["cat"] == c]
        firsts = [next((s for s in d["pre"] if s["en"]), None) for d in ds]
        firsts = [f for f in firsts if f]
        if not firsts:
            continue
        ago = sum(f["ago"] for f in firsts) / len(firsts)
        hp = sum(f["hp"] for f in firsts) / len(firsts)
        ehp = sum(f["ehp"] for f in firsts) / len(firsts)
        en = sum(f["en"] for f in firsts) / len(firsts)
        print(f"  {c:<17} {ago:.1f} turns before death: our hp {hp:.0f}, {en:.1f} enemies, enemy hp {ehp:.0f}")

    if args.show:
        for c in cats:
            print(f"\n== {c}")
            for d in [d for d in all_d if d["cat"] == c][:args.show]:
                print(f"  {d['game']} r{d['round']} {d['champ']} bag {d.get('gems', 0)}")
                for s in d["pre"]:
                    print(f"     -{s['ago']} hp {s['hp']:>4} en {s['en']} ed {s['ed']:>2} ehp {s['ehp']:>5} "
                          f"camps {s['camps']} bag {s['bag']:>3} {s['ph']}")


if __name__ == "__main__":
    main()
