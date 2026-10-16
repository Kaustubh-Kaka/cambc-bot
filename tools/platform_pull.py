#!/usr/bin/env python3
"""Pull platform matches with the cambc >= 2.2 CLI (needs `./cambc login`) and report on them.

  python3 tools/platform_pull.py pull                      # our new finished matches: meta + summary + bundle
  python3 tools/platform_pull.py pull --top 10 --max 60    # also the 10 best ladder teams' recent matches
  python3 tools/platform_pull.py report [--since 2026-10-16] [--ver 10] [--kind ranked] [--by map|opp|ver]
  python3 tools/platform_pull.py report --team <id|name> --meta   # any team's decks/builds (e.g. ladder leaders)

Layout: replays/real/platform/<matchId>/ holds meta.json (the `matches list` row), summary.json.gz
(`matches summary --json`: the full statistics of BOTH teams, same schema as local --statistics --json)
and bundle.zip (`matches download`: replay, plus our stdout and .fuel when we played). Pulling is
incremental (finished matches already on disk are skipped) and free, so each machine pulls its own copy
(replays/ is gitignored). Our bot version comes from the `ver=N` field of the mapid telemetry line in
our stdout (v9+).
"""
from __future__ import annotations

import argparse
import gzip
import collections
import json
import os
import re
import subprocess
import sys
import tempfile
import time
import zipfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness  # noqa: E402
import stats_events as se  # noqa: E402

OUR_TEAM = "5fe68a94-2fa4-444c-89bd-edc008f65bee"  # weAreSoCooked
DIR = harness.ROOT / "replays" / "real" / "platform"


def cli(*args: str, timeout: int = 120) -> str:
    """Run cambc; on HTTP 429 wait as long as the server asks and retry."""
    for _ in range(30):
        r = subprocess.run([str(harness.CAMBC), *args], cwd=harness.ROOT, capture_output=True, text=True,
                           timeout=timeout)
        if r.returncode == 0:
            return r.stdout
        err = (r.stderr or r.stdout).strip()
        wait = re.search(r"429.*?retry after (\d+)|(HTTP 409)", err)
        if not wait:
            break
        time.sleep(int(wait.group(1)) + 1 if wait.group(1) else 3)
    raise RuntimeError(f"cambc {' '.join(args)}: {err[-300:]}")


def list_matches(team: str, kind: str | None, limit: int) -> list[dict]:
    """Newest first; stops paging once a full page is already on disk."""
    out, cursor = [], None
    while len(out) < limit:
        args = ["matches", "list", "--team", team, "--limit", str(min(100, limit - len(out))), "--json"]
        if kind:
            args += ["--kind", kind]
        if cursor:
            args += ["--cursor", cursor]
        page = json.loads(cli(*args))
        rows = page.get("matches", [])
        out += rows
        cursor = page.get("nextCursor")
        if not rows or not cursor or all((DIR / m["matchId"] / "summary.json.gz").exists() for m in rows):
            break
    return out


def fetch(m: dict, what: str) -> str:
    """what = "summary" or "bundle"; meta.json is written with the summary."""
    d = DIR / m["matchId"]
    d.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=DIR) as tmp:  # cambc refuses to overwrite -o
        if what == "summary":
            cli("matches", "summary", m["matchId"], "--json", "-o", f"{tmp}/s.json")
            (d / "summary.json.gz").write_bytes(gzip.compress(Path(f"{tmp}/s.json").read_bytes(), 6))
        else:
            cli("matches", "download", m["matchId"], "-o", f"{tmp}/b.zip")
            os.replace(f"{tmp}/b.zip", d / "bundle.zip")
            unpack(d)
    return m["matchId"]


def unpack(d: Path) -> None:
    """replay.repl26a (+ our team-x.stdout/.fuel) next to bundle.zip: the layout tools/replay_units.py reads."""
    with zipfile.ZipFile(d / "bundle.zip") as z:
        for n in z.namelist():
            if n == "replay.repl26a" or n.endswith((".stdout", ".fuel")):
                (d / Path(n).name).write_bytes(z.read(n))


def pull(args) -> None:
    DIR.mkdir(parents=True, exist_ok=True)
    teams = [args.team or OUR_TEAM]
    if args.top:
        lad = json.loads(cli("ladder", "--json", "--limit", str(args.top)))
        teams += [t["teamId"] for t in lad["teams"] if t["teamId"] not in teams]
    rows = {}
    for t in teams:
        for m in list_matches(t, args.kind, args.max):
            if m["status"] == "finished":
                rows.setdefault(m["matchId"], m)  # newest first
    # Summaries first (all analysis needs), in parallel; then bundles one at a time (the platform allows a
    # single download per account: HTTP 409), only ours unless --replays.
    todo = [m for m in rows.values() if not (DIR / m["matchId"] / "summary.json.gz").exists()]
    if args.losses_first:  # our lost games first (newest first within each group)
        lost = lambda m: any(t["teamId"] == OUR_TEAM and t["result"] == "loss" for t in m["teams"])  # noqa: E731
        todo.sort(key=lambda m: not lost(m))
    bund = [m for m in rows.values() if not (DIR / m["matchId"] / "bundle.zip").exists()
            and (args.replays or OUR_TEAM in {x["teamId"] for x in m["teams"]})]
    print(f"{len(rows)} finished matches from {len(teams)} team(s): {len(todo)} summaries, "
          f"{0 if args.no_bundles else len(bund)} bundles to fetch", flush=True)
    for m in rows.values():  # the list row alone has map, result, drafts and opponent
        (DIR / m["matchId"]).mkdir(parents=True, exist_ok=True)
        (DIR / m["matchId"] / "meta.json").write_text(json.dumps(m))

    def run(what: str, ms: list[dict]) -> None:
        done = 0
        for m in ms:
            try:
                fetch(m, what)
                done += 1
                if done % 20 == 0:
                    print(f"  {what} {done}/{len(ms)}", flush=True)
            except Exception as e:  # noqa: BLE001 (one failed match must not stop the pull)
                print("  failed:", e, flush=True)
        print(f"{what}: fetched {done}/{len(ms)} -> {DIR}", flush=True)

    # The two endpoints are limited per account (a burst, then about 1 request/min across all endpoints; downloads also one at a
    # time), so each gets one serial worker and they run side by side.
    with ThreadPoolExecutor(2) as ex:
        list(ex.map(run, ("summary", "bundle"), (todo, [] if args.no_bundles else bund)))

VER = re.compile(rb"\|mapid\|[^\n]*?ver=(\d+)")


def our_version(d: Path, side: str) -> str:
    try:
        with zipfile.ZipFile(d / "bundle.zip") as z:
            m = VER.search(z.read(f"team-{side}.stdout"))
        return m.group(1).decode() if m else "<9"
    except (FileNotFoundError, KeyError, zipfile.BadZipFile):
        return "?"


def fuel_out_turns(d: Path, side: str) -> int:
    """Turns of ours that hit the 100k cap (from team-x.fuel: 13-byte header, 8 budget records)."""
    try:
        with zipfile.ZipFile(d / "bundle.zip") as z:
            raw = z.read(f"team-{side}.fuel")
    except (FileNotFoundError, KeyError, zipfile.BadZipFile):
        return -1
    used = [int.from_bytes(raw[i:i + 4], "little") for i in range(13, len(raw) - 7, 8)][8:]
    return sum(u >= 100000 for u in used)


def load(team: str) -> list[dict]:
    """One row per match of `team`. The list row (meta.json) gives map, result, opponent and drafts; us/them
    stats profiles are None until summary.json.gz is pulled."""
    rows = []
    for d in sorted(DIR.glob("*/meta.json")):
        m = json.loads(d.read_text())
        mine = [t for t in m["teams"] if team in (t["teamId"], t["name"])]
        if not mine or m["status"] != "finished":
            continue
        us = mine[0]
        them = [t for t in m["teams"] if t is not us][0]
        r = {"id": m["matchId"], "date": m["createdAt"][:16], "kind": m["kind"], "map": m["map"],
             "opp": them["name"], "side": us["side"], "result": us["result"] or "?",
             "draft": [harness.DRAFT_PICKS[i] for i in us["draftPicks"] or []],
             "opp_draft": [harness.DRAFT_PICKS[i] for i in them["draftPicks"] or []],
             "ver": our_version(d.parent, us["side"]) if us["teamId"] == OUR_TEAM else "-",
             "round": 0, "us": None, "them": None, "dir": d.parent}
        if (d.parent / "summary.json.gz").exists():
            p = se.profile(se.load_raw(d.parent / "summary.json.gz"))
            key = "team" + us["side"].upper()
            r.update(round=p["round"], us=p["teams"][key], them=p["teams"]["teamB" if key == "teamA" else "teamA"])
        rows.append(r)
    rows.sort(key=lambda r: r["date"])
    # Matches without a bundle: take the version of the surrounding bundles when both sides agree
    # (a submission switches all later matches).
    known = [(i, r["ver"]) for i, r in enumerate(rows) if r["ver"] not in ("?", "-")]
    for (i, v), (j, w) in zip(known, known[1:]):
        if v == w:
            for r in rows[i + 1:j]:
                r["ver"] = v
    return rows


def mean(xs) -> float:
    xs = list(xs)
    return sum(xs) / len(xs) if xs else 0.0


def report(args) -> None:
    rows = [r for r in load(args.team or OUR_TEAM)
            if r["date"] >= (args.since or "") and (not args.ver or r["ver"] == args.ver)
            and (not args.kind or r["kind"] == args.kind)]
    if not rows:
        sys.exit("no matches (run `platform_pull.py pull` first?)")
    full = [r for r in rows if r["us"]]
    if args.matches:
        for r in rows:
            sc = f"{r['us']['score']:4d}-{r['them']['score']:<4d} r{r['round']:4d}" if r["us"] else " " * 15
            ex = (f"  fuel_out {len(r['us']['fuel_out'])}/{len(r['them']['fuel_out'])}  pvp deaths "
                  f"{r['us'].get('deaths_champion', 0)}/{r['them'].get('deaths_champion', 0)}") if r["us"] else ""
            print(f"{r['date']} {r['kind'][:4]} v{r['ver']:>2} {r['map']:<12} {r['result']:<4} {sc} "
                  f"{r['opp'][:22]:<22} {'+'.join(r['opp_draft'])}{ex}")
    wins = sum(r["result"] == "win" for r in rows)
    print(f"\n{len(rows)} matches ({len(full)} with stats)  {wins} won ({100 * wins / len(rows):.0f}%)  "
          f"{rows[0]['date']} .. {rows[-1]['date']}")
    groups = collections.defaultdict(list)
    for r in rows:
        groups[r[args.by]].append(r)
    print(f"\nby {args.by}:")
    for k, rs in sorted(groups.items(), key=lambda kv: (-len(kv[1]), str(kv[0]))):
        w = sum(r["result"] == "win" for r in rs)
        fs = [r for r in rs if r["us"]]
        mg = f"margin {mean(r['us']['score'] - r['them']['score'] for r in fs):+6.0f} (n={len(fs)})" if fs else ""
        print(f"  {str(k)[:24]:<24} {w:3d}/{len(rs):<3d} {100 * w / len(rs):4.0f}%  {mg}")
    if full:
        print("\nus/them means, matches with stats:  score  @500  tributes  pvp-deaths  camp-deaths  kills  stolen  wards  locks")
        for res in ("win", "loss"):
            rs = [r for r in full if r["result"] == res]
            if not rs:
                continue
            def pair(f):  # noqa: E306
                return f"{mean(f(r['us']) for r in rs):.0f}/{mean(f(r['them']) for r in rs):.0f}"
            print(f"  {res:<5} n={len(rs):<3d} " + "  ".join(pair(f) for f in (
                lambda t: t.get("score", 0), lambda t: t.get("g500", 0), lambda t: t.get("tributes", 0),
                lambda t: t.get("deaths_champion", 0), lambda t: t.get("deaths_camp", 0), lambda t: t.get("kills", 0),
                lambda t: t.get("gems_stolen", 0), lambda t: t.get("wards", 0), lambda t: len(t["locks_bought"]))))
        fo = [(r["map"], r["us"]["fuel_out"][:3]) for r in full if r["us"]["fuel_out"]]
        print(f"\nour fuel exhaustion: {len(fo)}/{len(full)} matches" + "".join(f"\n  {m}: {f}" for m, f in fo[:12]))
    if args.meta:
        meta(rows)


def meta(rows: list[dict]) -> None:
    """Opponent (or, with --team X, X's own) decks and champion win rates; final items from summaries."""
    own = rows[0]["ver"] == "-"
    key = "draft" if own else "opp_draft"
    res = (lambda r: r["result"] == "win") if own else (lambda r: r["result"] == "loss")  # that side won
    decks = collections.Counter("+".join(sorted(r[key])) for r in rows)
    champs = collections.Counter(c for r in rows for c in r[key])
    cw = collections.Counter(c for r in rows if res(r) for c in r[key])
    who = "their" if own else "opponents'"
    print(f"\n{who} picks over {len(rows)} matches (pick count, that side's win %):")
    print("  " + ", ".join(f"{c} {n} ({100 * cw[c] / n:.0f}%)" for c, n in champs.most_common()))
    print("top decks:" + "".join(f"\n  {n:3d}  {d}" for d, n in decks.most_common(8)))
    items = collections.defaultdict(collections.Counter)
    side = "us" if own else "them"
    for r in rows:
        for name, inv in (r[side] or {}).get("builds", []):
            for it, q in inv.items():
                items[name][it] += int(q)
    if items:
        print("final items per champion (summed over matches with stats):")
        for c in items:
            print(f"  {c:<14} " + ", ".join(f"{it.replace(' of ', ' ')} {q}" for it, q in items[c].most_common(4)))


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("pull")
    p.add_argument("--team", help="team id (default: ours)")
    p.add_argument("--top", type=int, default=0, help="also pull the N best ladder teams")
    p.add_argument("--kind", choices=["ranked", "unranked", "tournament"])
    p.add_argument("--max", type=int, default=300, help="matches per team (newest first)")
    p.add_argument("--replays", action="store_true", help="also download replays of matches we did not play")
    p.add_argument("--no-bundles", action="store_true", help="summaries only")
    p.add_argument("--losses-first", action="store_true", help="fetch our lost games before the rest")
    r = sub.add_parser("report")
    r.add_argument("--team", help="team id or name (default: ours)")
    r.add_argument("--since", help="ISO date/time prefix, e.g. 2026-10-16T12")
    r.add_argument("--ver", help="our bot version (ver=N telemetry)")
    r.add_argument("--kind", choices=["ranked", "unranked", "tournament"])
    r.add_argument("--by", choices=["map", "opp", "ver", "kind"], default="map")
    r.add_argument("--matches", action="store_true", help="one line per match")
    r.add_argument("--meta", action="store_true", help="decks, picks and builds")
    args = ap.parse_args()
    pull(args) if args.cmd == "pull" else report(args)


if __name__ == "__main__":
    main()
