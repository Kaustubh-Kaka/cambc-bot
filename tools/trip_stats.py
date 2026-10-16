#!/usr/bin/env python3
"""Camp trips from our telemetry: every `goal` starts a trip, the first event that resets the target ends it.

  python3 tools/trip_stats.py matches/<tag> [matches/<tag2> ..]     # harness game dirs (<map>-s<side>-r<rep>/)
  python3 tools/trip_stats.py replays/platform --ver 11              # platform games with our stdout

Trip endings: cleared (success), drop (why=empty: found respawning / why=shared: a teammate saw it emptied),
retreat, stuck, disengage, hunt, death, goal (a new goal with no logged ending). bank/recall keep the target.
Per directory: trips per game, share cleared, rounds per cleared trip, rounds lost on unsuccessful trips per
game, and the endings.
"""
from __future__ import annotations

import argparse
import collections
import json
import statistics
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness  # noqa: E402

ENDS = {"cleared", "drop", "retreat", "stuck", "disengage", "hunt", "death"}


def our_lines(d: Path) -> list[str] | None:
    meta = d / "meta.json"
    if meta.exists():  # platform layout
        side = json.loads(meta.read_text()).get("side")
        so = d / f"team-{side}.stdout"
        if not side or not so.exists():
            return None
        raw = so.read_bytes().decode("utf-8", "replace").replace("\x00", "\n")
        return [ln.strip() for ln in raw.splitlines() if ln.strip()]
    reps = sorted(d.glob("*.repl26a"), key=lambda p: p.stat().st_mtime)
    if not reps or "-s" not in d.name:
        return None
    side = int(d.name.rsplit("-s", 1)[1].split("-")[0])
    return harness.read_stdout(reps[-1], "ab"[side])


def trips(lines: list[str]) -> list[tuple[str, int]]:
    """(ending, rounds) per trip, across champions."""
    open_ = {}
    out = []
    for ln in lines:
        if not ln.startswith("T|"):
            continue
        parts = ln.split("|", 4)
        if len(parts) < 4 or not parts[1].isdigit():
            continue
        rnd, who, ev = int(parts[1]), parts[2], parts[3]
        if who == "draft":
            continue
        if ev == "drop":
            kv = dict(p.split("=", 1) for p in parts[4].split() if "=" in p) if len(parts) > 4 else {}
            ev = "drop:" + kv.get("why", "?")
        if who in open_ and (ev in ENDS or ev.startswith("drop:") or ev == "goal"):
            out.append((ev, rnd - open_.pop(who)))
        if ev == "goal":
            open_[who] = rnd
    return out


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("dirs", nargs="+", type=Path)
    ap.add_argument("--ver", help="platform: only games of this bot version (meta.json ver)")
    args = ap.parse_args()
    for top in args.dirs:
        games = []
        for d in sorted(p for p in top.iterdir() if p.is_dir()):
            if args.ver and (d / "meta.json").exists() and json.loads((d / "meta.json").read_text()).get("ver") != args.ver:
                continue
            lines = our_lines(d)
            if lines:
                games.append(trips(lines))
        if not games:
            print(f"{top}: no games with our stdout")
            continue
        all_t = [t for g in games for t in g]
        ok = [r for e, r in all_t if e == "cleared"]
        bad = [r for e, r in all_t if e != "cleared"]
        n = len(games)
        ends = collections.Counter(e for e, _ in all_t)
        print(f"{top}  games {n}  trips/game {len(all_t) / n:.1f}  cleared {len(ok) / max(1, len(all_t)):.0%}"
              f"  rounds/cleared {statistics.mean(ok) if ok else 0:.1f}"
              f"  lost rounds/game {sum(bad) / n:.0f} (median trip {statistics.median(bad) if bad else 0:.0f})")
        print("   " + "  ".join(f"{e} {c / n:.1f}" for e, c in ends.most_common()))


if __name__ == "__main__":
    main()
