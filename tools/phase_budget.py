#!/usr/bin/env python3
"""Where do our turns go? Plays a patched copy of a bot that logs one line per alive turn (the last act() stage, the
phase, target, HP, position, bag) and reports the share of turns per phase: walking to camps, fighting camps, waiting
for help, capturing, banking, channels, fights against champions, idle. The patch lives only in the copy
(bots/dev-phase-<bot>), so the bot itself keeps its fuel profile.

  python3 tools/phase_budget.py main-bot [--opp opp-rep2-tank] [--maps rows ..] [--by-map] [--champ issac --from 60 --to 120]

--champ prints that champion's per-turn lines between --from and --to (first game of each map; for debugging stalls).
"""
from __future__ import annotations

import argparse
import collections
import shutil
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness  # noqa: E402

ROOT = harness.ROOT

# (file, old, new): every old string must occur exactly once in the source.
PATCHES = [
    ("bot.cpp", """    if (fuel::can_spend(0)) act();
    record_snapshot();""", """    tel::phase = "-";
    if (fuel::can_spend(0)) act();
    if (cambc::self().is_alive())
        tel::emit("ph", "m", marks[n_marks - 1].name, "p", tel::phase, "t", target, "hp", int(cambc::self().health()),
            "x", cambc::self().position().x, "y", cambc::self().position().y, "bag", cambc::self().gem_count(),
            "eng", engage_round, "atk", !cambc::self().can_attack());
    record_snapshot();"""),
    ("farm.cpp", "if (st == 1 && on) return true;  // hold for capture",
     'if (st == 1 && on) { tel::phase = "capture"; return true; }'),
    ("farm.cpp", "if (st == 1) return true;  // hold for capture", 'if (st == 1) { tel::phase = "capture"; return true; }'),
    ("farm.cpp", "else if (st != 2) return mapcache::step_along(map.group_field(target)) || true;",
     'else if (st != 2) { tel::phase = "walk"; return mapcache::step_along(map.group_field(target)) || true; }'),
    ("farm.cpp", "if (!all_visible || !on) return mapcache::step_along(map.group_field(target)) || true;",
     'if (!all_visible || !on) { tel::phase = "walk"; return mapcache::step_along(map.group_field(target)) || true; }'),
    ("farm.cpp", "if (engage_round < 0 && coop && !helper_near()) return true;  // wait in range for the team",
     'if (engage_round < 0 && coop && !helper_near()) { tel::phase = "wait_help"; return true; }'),
    ("farm.cpp", """            moved = mapcache::step_along(map.group_field(target));""",
     """            tel::phase = "walk";
            moved = mapcache::step_along(map.group_field(target));"""),
    ("farm.cpp", "moved = approach(*live[0]);", 'tel::phase = "approach"; moved = approach(*live[0]);'),
    ("bot.cpp", "if (dist(me.position(), issac->position()) > 2) approach(*issac);",
     'tel::phase = "pair_follow"; if (dist(me.position(), issac->position()) > 2) approach(*issac);'),
]


def make(bot: str) -> str:
    name = f"dev-phase-{bot}"
    dst = ROOT / "bots" / name
    if dst.exists():
        shutil.rmtree(dst)
    shutil.copytree(ROOT / "bots" / bot / "src", dst / "src")
    for f, old, new in PATCHES:
        p = dst / "src" / f
        s = p.read_text()
        if s.count(old) != 1:
            print(f"  patch skipped ({f}): {old[:60]!r} found {s.count(old)}x", file=sys.stderr)
            continue
        p.write_text(s.replace(old, new))
    return name


def category(kv: dict) -> str:
    m, ph, eng = kv["m"], kv["p"], kv["eng"] != "-1"
    if m == "observe":
        return "channel (tribute/recall)"
    if m in ("camp", "choose") and ph in ("walk", "approach", "wait_help", "capture", "kite", "retreat"):
        return f"camp: {ph}" + (" (engaged)" if eng and ph != "capture" else "")
    if m == "camp":
        return "camp: fight"
    if m == "choose":
        return "idle: no target"
    if m == "champions":
        return f"vs champions: {ph}"
    return f"{m}: {ph}"


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("bot")
    ap.add_argument("--opp", default="opp-rep2-tank")
    ap.add_argument("--maps", nargs="*")
    ap.add_argument("--by-map", action="store_true")
    ap.add_argument("--champ")
    ap.add_argument("--from", dest="r0", type=int, default=0)
    ap.add_argument("--to", dest="r1", type=int, default=2000)
    args = ap.parse_args()
    name = make(args.bot)
    tag = f"phase-{args.bot}-{args.opp}"
    cmd = [sys.executable, str(ROOT / "tools" / "harness.py"), name, args.opp, "--tag", tag]
    if args.maps:
        cmd += ["--maps", *args.maps]
    import subprocess
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL)
    total, per_map = collections.Counter(), collections.defaultdict(collections.Counter)
    atk = collections.defaultdict(lambda: [0, 0])
    for d in sorted((ROOT / "matches" / tag).glob("*-s*-r0")):
        mp, side = d.name.rsplit("-s", 1)[0], int(d.name.rsplit("-s", 1)[1][0])
        replay = next(d.glob("*.repl26a"), None)
        if replay is None:
            continue
        for ln in harness.read_stdout(replay, "ab"[side]):
            p = ln.split("|")
            if len(p) < 5 or p[3] != "ph":
                continue
            if args.champ and p[2] == args.champ and side == 0 and args.r0 <= int(p[1]) <= args.r1:
                print(mp, ln)
            kv = dict(x.split("=", 1) for x in p[4].split())
            c = category(kv)
            if c in ("camp: fight", "camp: approach (engaged)"):
                atk[p[2]][0] += kv.get("atk") == "1"
                atk[p[2]][1] += 1
            total[c] += 1
            per_map[mp][c] += 1
    if args.champ:
        return
    print("attack rate on camp-fight turns (basic attack used):")
    for who, (a, t) in sorted(atk.items()):
        print(f"  {who:10s} {a / max(1, t):6.1%}  of {t} turns")
    n = sum(total.values())
    print(f"{args.bot} vs {args.opp}: {n} alive champion-turns")
    for c, v in total.most_common():
        print(f"  {c:34s} {v / n:6.1%}")
    if args.by_map:
        cats = [c for c, _ in total.most_common(8)]
        print(f"\n{'map':14s}" + "".join(f"{c[:12]:>13s}" for c in cats))
        for mp, cnt in sorted(per_map.items()):
            m = sum(cnt.values())
            print(f"{mp:14s}" + "".join(f"{cnt[c] / m:13.1%}" for c in cats))


if __name__ == "__main__":
    main()
