#!/usr/bin/env python3
"""How each team played, from per-round unit state decoded out of replays (tools/replay_decode.js
--units: positions, HP, bags, gold, items, channels, K/D/A, altar locks and wards for BOTH teams).

Per match and side: tributes (count, bag size, timing), deaths (gems lost, ganked vs camp), kills,
altar locks placed/broken, ward placements (each move counts), recalls, the round each 250-gem mark was reached, PvP contact,
time in the enemy half, and each champion's item build in purchase order. The aggregate compares
our side with the opponents' over all matches (platform downloads know our side from the
team-a/team-b stdout name), split by result.

  python3 tools/replay_units.py replays/real/extracted              # every match; caches units.json
  python3 tools/replay_units.py replays/real/extracted --matches 055b90cb 1f2e  # id prefixes
  python3 tools/replay_units.py matches/<tag>/*.zip --per-match      # local games (side a vs b)
  python3 tools/replay_units.py ... --json out.json                  # all metrics, machine-readable

Needs node (the decoder runs the engine wasm). Decoding takes ~3 s per replay and runs in
parallel (--jobs); results are cached next to the replay (platform) or in .cache/units/ (local).
"""
from __future__ import annotations

import argparse
import collections
import json
import os
import statistics
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import platform_pull  # noqa: E402
import replay_stats  # noqa: E402

ROOT = replay_stats.ROOT
X, Y, HP, ALIVE, GEMS, GOLD, CH, CHT, K, D, A = range(11)  # state tuple fields (replay_decode.js)
CH_RECALL, CH_TRIBUTE = 1, 2
MARKS = (250, 500, 750)


def cache_path(f: Path) -> Path:
    if f.name == "replay.repl26a":
        return f.parent / "units.json"
    return ROOT / ".cache" / "units" / (f.parent.name + "-" + f.stem + ".json")


def decode_units(files: list[Path], jobs: int, force: bool = False) -> dict[Path, dict]:
    """Decoded unit state per replay, cached; missing ones are decoded in parallel node processes."""
    todo = [f for f in files if force or not cache_path(f).exists()]
    if todo:
        wasm = str(replay_stats.engine_wasm())
        chunks = [todo[i::jobs] for i in range(min(jobs, len(todo)))]

        def run(chunk: list[Path]) -> None:
            args = ["node", str(replay_stats.DECODER), wasm, "--units"] + [str(replay_stats.inner_replay(f)) for f in chunk]
            out = subprocess.run(args, capture_output=True, text=True, check=True).stdout
            for f, ln in zip(chunk, [ln for ln in out.splitlines() if ln.strip()]):
                p = cache_path(f)
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text(ln)

        with ThreadPoolExecutor(len(chunks)) as ex:
            list(ex.map(run, chunks))
        print(f"decoded {len(todo)} replays", file=sys.stderr)
    return {f: json.loads(cache_path(f).read_text()) for f in files}


def our_side(f: Path) -> str | None:
    """Platform bundles carry only our stdout: team-a.stdout or team-b.stdout."""
    so = next(f.parent.glob("team-*.stdout"), None) if f.name == "replay.repl26a" else None
    return so.name[5] if so else None


def cheb(a, b) -> int:
    return max(abs(a[0] - b[0]), abs(a[1] - b[1]))


def analyse(u: dict) -> dict:
    """Per-side metrics ('a', 'b') of one decoded match."""
    champs, st, rounds, subs = u["champs"], u["state"], u["rounds"], u["sub"]
    if "final" in u:  # append the end-of-game resolution as one more row
        st = [rows + [u["final"]["state"][k]] for k, rows in enumerate(st)]
        rounds, subs = rounds + [u["final"]["round"]], subs + [u["final"]["sub"]]
    n, T = len(champs), len(rounds)
    team = [c["team"] for c in champs]
    start = [st[k][0][:2] for k in range(n)]  # spawn tile at round 0
    sides = {}
    for t in (0, 1):
        mine = [k for k in range(n) if team[k] == t]
        foes = [k for k in range(n) if team[k] != t]
        tributes, deaths, recalls, unattributed = [], [], 0, 0
        contact = enemy_half = alive_rounds = 0
        for r in range(1, T):
            enemy_kills = sum(st[j][r][K] - st[j][r - 1][K] for j in foes)
            # A tribute lands the round after its channel timer reads 0; the team score confirms it
            # (a stun, death or new lock cancels the channel, and the bag can refill the same round).
            delta = subs[r][t] - subs[r - 1][t]
            for k in mine:
                p = st[k][r - 1]
                if delta > 0 and p[ALIVE] and p[CH] == CH_TRIBUTE and p[CHT] == 0 and 0 < p[GEMS] <= delta:
                    tributes.append({"round": rounds[r], "champ": champs[k]["type"], "gems": p[GEMS]})
                    delta -= p[GEMS]
            unattributed += max(delta, 0)
            for k in mine:
                p, c = st[k][r - 1], st[k][r]
                if p[CH] != CH_RECALL and c[CH] == CH_RECALL:
                    recalls += 1
                if p[ALIVE] and not c[ALIVE]:
                    near = sum(1 for j in foes if st[j][r - 1][ALIVE] and cheb(st[j][r - 1], p) <= 4)
                    deaths.append({"round": rounds[r], "champ": champs[k]["type"], "gems": p[GEMS],
                                   "x": p[X], "y": p[Y], "enemies_near": near,
                                   "by": "champion" if enemy_kills > 0 and near else "camp"})
                if c[ALIVE] and c[X] >= 0:
                    alive_rounds += 1
                    if any(st[j][r][ALIVE] and st[j][r][X] >= 0 and cheb(st[j][r], c) <= 2 for j in foes):
                        contact += 1
                    # nearer to the enemy spawn than to our own
                    if cheb(c, start[foes[0]]) < cheb(c, start[k]):
                        enemy_half += 1
        # Altar locks: a lock appearing (placed) or disappearing (broken) between round starts.
        placed, broken, prev = [], [], set()
        for r, locks in zip(rounds, u["locks"]):
            cur = {(l[0], l[1], l[2]) for l in locks}
            placed += [{"round": r, "x": l[0], "y": l[1]} for l in cur - prev if l[2] == t]
            broken += [{"round": r, "x": l[0], "y": l[1]} for l in prev - cur if l[2] == t]
            prev = cur
        sub = [s[t] for s in subs]
        final = sub[-1]
        marks = {m: next((rounds[r] for r in range(T) if sub[r] >= m), None) for m in MARKS}
        builds = {}
        for k in mine:
            order = []
            for _, inv in u["items"][k]:
                for item in inv:
                    if item != "max_hp" and item not in order and item not in ("altar_lock", "crystal",
                                                                              "control_ward", "teleport"):
                        order.append(item)
            builds[champs[k]["type"]] = order
        bags = [x["gems"] for x in tributes]
        sides["ab"[t]] = {
            "score": final, "champs": [champs[k]["type"] for k in mine],
            "tributes": len(tributes), "bag_mean": statistics.mean(bags) if bags else 0,
            "bag_max": max(bags, default=0), "unattributed": unattributed, "first_tribute": tributes[0]["round"] if tributes else None,
            "deaths": len(deaths), "ganked": sum(d["by"] == "champion" for d in deaths),
            "gems_lost": sum(d["gems"] for d in deaths), "kills": sum(st[k][-1][K] for k in mine),
            "locks_placed": len(placed), "locks_broken": len(broken),
            "first_lock": placed[0]["round"] if placed else None,
            "ward_moves": sum(1 for w in u["wards"] if w[1] == t), "recalls": recalls,
            "marks": marks, "contact": contact / max(alive_rounds, 1),
            "enemy_half": enemy_half / max(alive_rounds, 1),
            "max_hp": {champs[k]["type"]: u["items"][k][-1][1].get("max_hp") for k in mine},
            "builds": builds, "tribute_list": tributes, "death_list": deaths,
        }
    fo = u.get("final", {}).get("outcome", 0)
    return {"round": u.get("final", {}).get("round", rounds[-1]), "winner": {1: "a", 2: "b"}.get(fo), **sides}


def fmt_side(s: dict) -> str:
    m = " ".join(f"{k}@{v if v is not None else '-'}" for k, v in s["marks"].items())
    return (f"{s['score']:>5}  trib {s['tributes']:>2} bag {s['bag_mean']:>5.1f} (max {s['bag_max']:>3})  "
            f"deaths {s['deaths']:>2} (ganked {s['ganked']:>2}, lost {s['gems_lost']:>3})  kills {s['kills']:>2}  "
            f"locks {s['locks_placed']}/{s['locks_broken']}  ward moves {s['ward_moves']:>4}  recalls {s['recalls']:>2}  "
            f"contact {s['contact']:.2f}  away {s['enemy_half']:.2f}  {m}")


SUMMARY_KEYS = ["score", "tributes", "bag_mean", "bag_max", "first_tribute", "deaths", "ganked", "gems_lost",
                "kills", "locks_placed", "locks_broken", "first_lock", "ward_moves", "recalls", "contact", "enemy_half"]


def aggregate(rows: list[tuple[str, dict, str]]) -> None:
    """rows: (match id, analysis, our side). Means of each metric for us and them, by result."""
    groups = collections.defaultdict(list)
    for mid, a, us in rows:
        res = "win" if a["winner"] == us else "loss"
        groups[("us", res)].append(a[us])
        groups[("them", res)].append(a["b" if us == "a" else "a"])
    cols = [(w, r) for r in ("win", "loss") for w in ("us", "them") if groups[(w, r)]]
    print(f"\n{'metric (mean)':<16}" + "".join(f"{w + ' ' + r + ' (' + str(len(groups[(w, r)])) + ')':>18}" for w, r in cols))
    for key in SUMMARY_KEYS:
        vals = []
        for c in cols:
            xs = [s[key] for s in groups[c] if s[key] is not None]
            vals.append(f"{statistics.mean(xs):>18.2f}" if xs else f"{'-':>18}")
        print(f"{key:<16}" + "".join(vals))
    for m in MARKS:
        vals = []
        for c in cols:
            xs = [s["marks"][m] for s in groups[c] if s["marks"][m] is not None]
            vals.append(f"{statistics.mean(xs):>12.0f} ({len(xs):>2})" if xs else f"{'-':>18}")
        print(f"{'round @' + str(m):<16}" + "".join(vals))
    # Opponent builds: most common first two items per champion type.
    print("\nopponent item builds (first 3 distinct items in purchase order, by champion):")
    builds = collections.defaultdict(collections.Counter)
    for _, a, us in rows:
        for champ, order in a["b" if us == "a" else "a"]["builds"].items():
            builds[champ][" > ".join(order[:3]) or "(none)"] += 1
    for champ, c in sorted(builds.items()):
        print(f"  {champ:<10} " + "; ".join(f"{b} x{n}" for b, n in c.most_common(3)))


def collect(paths: list[str]) -> list[Path]:
    files = []
    for p in map(Path, paths):
        if p.is_dir():  # platform: <match>/replay.repl26a; local: <tag>/<game>/<a>-vs-<b>-<t>.repl26a (a zip)
            files += (sorted(p.glob("*/replay.repl26a")) or sorted(p.glob("*/*.repl26a"))
                      or sorted(p.glob("*.repl26a")) + sorted(p.glob("*.zip")))
        else:
            files.append(p)
    return files


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("paths", nargs="+", help="replays (.repl26a / local .zip) or directories of them")
    ap.add_argument("--matches", nargs="*", help="only match ids starting with these prefixes")
    ap.add_argument("--per-match", action="store_true", help="print one block per match")
    ap.add_argument("--deaths", action="store_true", help="with --per-match: list every death and tribute")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 4)
    ap.add_argument("--force", action="store_true", help="re-decode cached replays")
    ap.add_argument("--version", nargs="*", help="platform: only matches our bot version played (v3 v5 v7 v8)")
    ap.add_argument("--json", help="write all metrics to this file")
    args = ap.parse_args()
    files = collect(args.paths)
    if args.matches:
        files = [f for f in files if any((f.parent.name if f.name == "replay.repl26a" else f.stem).startswith(m)
                                         for m in args.matches)]
    decoded = decode_units(files, args.jobs, args.force)
    summary = {}
    if (s := next((f.parent.parent / "summary.json" for f in files if f.name == "replay.repl26a"), None)) and s.exists():
        summary = {r["id"]: r for r in json.loads(s.read_text())}
    rows, out = [], {}
    for f, u in decoded.items():
        mid = f.parent.name if f.name == "replay.repl26a" else f.stem
        if "error" in u:
            print(f"{mid}: {u['error']}")
            continue
        a = analyse(u)
        us = our_side(f)
        meta = summary.get(mid[:8], {})
        if (mj := f.parent / "meta.json").exists():  # tools/platform_pull.py layout
            m = json.loads(mj.read_text())
            meta = {"map": m["map"], "version": "v" + platform_pull.our_version(f.parent, us) if us else None}
        if args.version and meta.get("version") not in args.version:
            continue
        out[mid] = {**a, "us": us, "map": meta.get("map"), "version": meta.get("version")}
        if us:
            rows.append((mid, a, us))
        if args.per_match or not us:
            tag = f"{meta.get('version', '')} {meta.get('map', '')}".strip()
            print(f"{mid[:8]} {tag}  r{a['round']} winner {a['winner']}" + (f"  (us = {us})" if us else ""))
            for side in "ab":
                s = a[side]
                who = "us  " if side == us else ("them" if us else side + "   ")
                print(f"  {who} {'+'.join(s['champs']):<34} {fmt_side(s)}")
                if args.deaths:
                    for t in s["tribute_list"]:
                        print(f"      tribute r{t['round']:<4} {t['champ']:<9} {t['gems']} gems")
                    for d in s["death_list"]:
                        print(f"      death   r{d['round']:<4} {d['champ']:<9} bag {d['gems']:>3} at ({d['x']},{d['y']}) "
                              f"by {d['by']} ({d['enemies_near']} enemies near)")
    if rows:
        aggregate(rows)
    if args.json:
        Path(args.json).write_text(json.dumps(out, indent=1))


if __name__ == "__main__":
    main()
