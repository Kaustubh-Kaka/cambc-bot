#!/usr/bin/env python3
"""Pull platform matches with the cambc >= 2.2 CLI (needs `./cambc login`), import manual downloads, report.

  python3 tools/platform_pull.py pull [--no-bundles] [--losses-first] [--max N]   # our finished games, newest first
  python3 tools/platform_pull.py pull --top 10 --max 60    # also the 10 best ladder teams' recent games
  python3 tools/platform_pull.py fetch [--team id --maps ..] [--limit 100 --pages N [--since ISO]] [--max-groups N] [--scrims replays/scrims-<date>.json]  # new ranked matches (+ scrim
    groups) as whole match-group zips: 1 list request + 1 per group (rate limit 100/h), then import as below
  python3 tools/platform_pull.py import                 # everything dropped in replays/inbox/ (website downloads), offline
  python3 tools/platform_pull.py import a.zip b.repl26a  # or explicit files
    accepted: match-group zips (nested NN-<id>.zip), game zips (any name with the match uuid), lone replays (.repl26a),
    lone summaries (.json / .json.gz), .camstat (the website's binary statistics: converted through
    `cambc matches summary <id> --json`, one request each). Games already stored are skipped. Without a list row the
    meta is built from the replay (winner, drafts, map file embedded at byte 14) and our stdout (side, map id, ver);
    without our stdout the side comes from the drafts (OUR_PICKS) and ver is "?". Opponent names stay "?" until a
    `pull` (or a scrim record, replays/scrims-<date>.json) fills them in.
  python3 tools/platform_pull.py report [--since 2026-10-16] [--ver 11] [--kind ranked] [--by map|opp|ver]
  python3 tools/platform_pull.py report --team <id|name> --meta   # any team's decks/builds (e.g. ladder leaders)

Store (one homogeneous layout for every platform game, whatever its source): replays/platform/<matchId>/
  meta.json        the `matches list` row (map, kind, createdAt, teams with side/name/teamId/result/draftPicks,
                   groupId) plus normalised fields: ver (our bot version: "11", "10", .., "<9" = v3-v8 without
                   a ver= line, "?" = no stdout), side ("a"/"b" = ours, null if we did not play), source
                   (pull / manual / legacy / scrim)
  replay.repl26a   the engine replay (download or manual zip)
  team-<side>.stdout / .fuel   our telemetry and fuel log (only when we played; ver= on the mapid line, v9+)
  summary.json.gz  `matches summary --json`: both teams' full statistics (stats_events.py reads it)
  units.json       decode cache of tools/replay_units.py
Raw downloaded zips are moved to replays/archive/. Pulling is incremental (games on disk are skipped) and free,
so each machine pulls its own copy (replays/ is gitignored). The CLI is rate-limited per account (a burst, then
about 1 request/min across commands; one download at a time): the user can also download from the website and
`import` the zips.
"""
from __future__ import annotations

import argparse
import gzip
import hashlib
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

# Our team: renamed weAreSoCooked -> invisibleAgain on 2026-10-17, probably as a fresh team with a new id.
# OUR_TEAM is used for platform queries; matches are recognised as ours by any id or name below.
OUR_TEAM = "b5f069f2-c9a8-4ab4-ba28-29256bdf24ac"  # invisibleAgain (fresh team, 2026-10-17)
OUR_IDS = {OUR_TEAM, "5fe68a94-2fa4-444c-89bd-edc008f65bee"}  # + weAreSoCooked (games up to v11)
OUR_NAMES = {"weAreSoCooked", "invisibleAgain"}
INBOX = Path(__file__).resolve().parent.parent / "replays" / "inbox"
DIR = harness.ROOT / "replays" / "platform"
ARCHIVE = harness.ROOT / "replays" / "archive"
VER = re.compile(rb"\|mapid\|[^\n]*?ver=(\d+)")


def ours(team: dict) -> bool:
    return team.get("teamId") in OUR_IDS or team.get("name") in OUR_NAMES


def write_meta(m: dict, source: str) -> None:
    """meta.json = the list row + ver/side/source (keeps an existing ver/source)."""
    d = DIR / m["matchId"]
    d.mkdir(parents=True, exist_ok=True)
    old = json.loads((d / "meta.json").read_text()) if (d / "meta.json").exists() else {}
    us = [t for t in m["teams"] if ours(t)]
    m = {**m, "side": us[0]["side"] if us else None, "source": old.get("source", source)}
    m["ver"] = old["ver"] if old.get("ver", "?") != "?" else stdout_version(d, m["side"])
    (d / "meta.json").write_text(json.dumps(m))


def stdout_version(d: Path, side: str | None) -> str:
    so = d / f"team-{side}.stdout" if side else None
    if not so or not so.exists():
        return "?" if side else "-"
    v = VER.search(so.read_bytes())
    return v.group(1).decode() if v else "<9"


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
            unpack(Path(f"{tmp}/b.zip"), d)
            write_meta(m, "pull")  # the stdout now gives our version
    return m["matchId"]


def unpack(zip_path: Path, d: Path) -> None:
    """A game zip (download or website) -> replay.repl26a + our team-x.stdout/.fuel in the match dir."""
    with zipfile.ZipFile(zip_path) as z:
        for n in z.namelist():
            if n == "replay.repl26a" or n.endswith((".stdout", ".fuel")):
                (d / Path(n).name).write_bytes(z.read(n))


OUR_PICKS = ("tavi", "stellar", "ryth", "prism", "varg")  # main-v12..v14 deck (rows: C&I stellar varg tavi; v14 3-champion maps: C&I stellar ryth)


def map_of(d: Path, summary: dict | None) -> str:
    """Map name without our stdout: the map file embedded in the replay (byte 14) matched against maps/, else the
    summary's mapHash matched against summaries of known maps."""
    rp = d / "replay.repl26a"
    if rp.exists():
        b = rp.read_bytes()
        for f in sorted((DIR.parent.parent / "maps").glob("*.map26a")):
            if f.read_bytes() in b[:20000]:
                return f.stem
    if summary:
        h = summary["match"].get("mapHash")
        for q in DIR.glob("*/summary.json.gz"):
            mq = q.parent / "meta.json"
            if mq.exists() and q.parent != d:
                try:
                    if se.load_raw(q)["match"].get("mapHash") == h:
                        return json.loads(mq.read_text())["map"]
                except Exception:
                    continue
    return "?"


def synth_meta(d: Path, mid: str, created: str, decoded: dict) -> None:
    """meta.json for a website download without a list row, from the replay (winner, drafts) and our stdout
    (side, map id, version). The opponent shows as "?" until a later `pull` writes the real list row over it."""
    so = sorted(d.glob("team-?.stdout"))
    side = so[0].name[5] if so else None
    text = so[0].read_bytes().decode("utf-8", "replace") if so else ""
    summary = se.load_raw(d / "summary.json.gz") if (d / "summary.json.gz").exists() else None
    if summary and not decoded.get("drafts"):  # summary only: drafts, winner, round from it
        names = {"cassi": "cassi_and_issac", "issac": "cassi_and_issac", "vesper vale": "vesper_vale"}
        drafts = [[], []]
        for c in summary["champions"]:
            n = names.get(c["name"].lower(), c["name"].lower().replace(" ", "_"))
            i = 0 if c["team"] == "teamA" else 1
            if n not in drafts[i]:
                drafts[i].append(n)
        decoded = {"drafts": drafts, "winner": {"teamA": "a", "teamB": "b"}.get(summary["match"].get("outcome")),
                   "round": int(summary["match"].get("roundsStarted", 0)), "gems": None}
    if side is None and decoded.get("drafts"):
        # No stdout: our side is the one whose picks overlap our decks most (ties: unknown).
        ours_set = set(OUR_PICKS)
        ov = [len(ours_set & set(t)) for t in decoded["drafts"]]
        side = "ab"[ov.index(max(ov))] if ov[0] != ov[1] else None
    mid_map = re.search(r"\|mapid\|id=(\d+)", text)
    names = {v: k for k, v in {**harness.OLD_MAP_IDS, **harness.MAP_IDS}.items()}
    winner = decoded.get("winner")
    teams = []
    for i, s in enumerate("ab"):
        mine = s == side
        picks = [harness.DRAFT_PICKS.index(c) for c in (decoded.get("drafts") or [[], []])[i] if c in harness.DRAFT_PICKS]
        teams.append({"side": s, "name": "invisibleAgain" if mine else "?", "teamId": OUR_TEAM if mine else "",
                      "result": None if winner is None else ("win" if winner == s else "loss"),
                      "draftPicks": picks, "characters": []})
    map_name = names.get(int(mid_map.group(1)), "?") if mid_map else map_of(d, summary)
    m = {"matchId": mid, "createdAt": created, "kind": "?", "status": "finished", "groupId": None,
         "map": map_name, "teams": teams,
         "gems": decoded.get("gems"), "round": decoded.get("round")}
    write_meta(m, "manual")


UUID = re.compile(r"[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}")


def match_id(name: str) -> str:
    """The game's match id from a zip name ("01-<id>.zip", "<id>.zip", "match-<id>.zip"...): the last uuid in it."""
    ids = UUID.findall(Path(name).name)
    return ids[-1] if ids else Path(name).stem


def import_file(p: Path) -> tuple[str, bool]:
    """A replay binary (.repl26a) or a summary (.json / .json.gz) -> its match dir. The id is the uuid in the file
    name, else a content hash (the same file twice lands in the same dir). Returns (id, newly added)."""
    data = p.read_bytes()
    ids = UUID.findall(p.name)
    mid = ids[-1] if ids else "file-" + hashlib.md5(data).hexdigest()[:12]
    d = DIR / mid
    gz = data[:2] == b"\x1f\x8b"
    is_replay = p.suffix == ".repl26a" or (not gz and data.lstrip()[:1] != b"{")
    target = d / ("replay.repl26a" if is_replay else "summary.json.gz")
    if target.exists():
        return mid, False
    d.mkdir(parents=True, exist_ok=True)
    target.write_bytes(data if is_replay or gz else gzip.compress(data, 6))
    return mid, not (d / "meta.json").exists()


def scrim_groups() -> dict[str, str]:
    """Scrim group id -> opponent name, from the records in replays/scrims-<date>.json."""
    out = {}
    for f in sorted((DIR.parent).glob("scrims-*.json")):
        for name, r in json.loads(f.read_text()).items():
            out[r["groupId"]] = r.get("teamName", name)
    return out


def import_zips(paths: list[str], online: bool = False, list_rows: dict | None = None, source: str = "manual") -> None:
    """Website downloads: match-group zips (nested NN-<matchId>.zip games) or single game zips named by match id.
    No paths = every zip in replays/inbox/. Games already in the store are skipped (no duplicates); new ones get a
    meta.json built offline from the replay (--online: from one `matches list` call instead, when the CLI is free).
    The zips move to replays/archive/downloads/."""
    paths = [Path(p) for p in paths] or sorted(q for q in INBOX.iterdir() if q.suffix in (".zip", ".repl26a", ".json", ".gz", ".camstat"))
    # .camstat (the website's binary statistics): only the CLI converts it, and only by match id (one request each).
    for c in [q for q in paths if q.suffix == ".camstat"]:
        mid = match_id(c.name)
        js = c.with_name(f"summary-{mid}.json")
        if not (DIR / mid / "summary.json.gz").exists() and not js.exists() and UUID.fullmatch(mid):
            cli("matches", "summary", mid, "--json", "-o", str(js))
        if js.exists() and js not in paths:
            paths.append(js)
    new, dup = [], 0
    scrims = scrim_groups()
    groups = {}  # match id -> scrim group id (match-group-<groupId>.zip of a group we created)
    for p in paths:
        if p.suffix == ".camstat":  # converted above; the binary is only archived
            continue
        if p.suffix != ".zip":  # a lone replay binary or summary JSON (no stdout: side from the drafts, version unknown)
            mid, fresh = import_file(p)
            if fresh:
                new.append((mid, time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(p.stat().st_mtime))))
            else:
                dup += 1
            continue
        with zipfile.ZipFile(p) as z:
            inner = [n for n in z.namelist() if n.endswith(".zip")]
            items = [(match_id(n), n) for n in inner] if inner else [(match_id(p.name), None)]
            for mid, n in items:
                if inner and match_id(p.name) in scrims:
                    groups[mid] = match_id(p.name)
                d = DIR / mid
                if (d / "replay.repl26a").exists():
                    dup += 1
                    continue
                d.mkdir(parents=True, exist_ok=True)
                if n is None:
                    unpack(p, d)
                else:
                    with tempfile.TemporaryDirectory(dir=DIR) as tmp:
                        (Path(tmp) / "g.zip").write_bytes(z.read(n))
                        unpack(Path(tmp) / "g.zip", d)
                new.append((mid, time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(p.stat().st_mtime))))
    missing = [(g, c) for g, c in new if not (DIR / g / "meta.json").exists()]
    rows = dict(list_rows or {})  # fetch passes the list rows it already has (names, times, groups)
    if missing and online and not rows:
        rows = {m["matchId"]: m for m in json.loads(cli("matches", "list", "--team", OUR_TEAM, "--limit", "100", "--json"))["matches"]}
    offline = [(g, c) for g, c in missing if g not in rows and (DIR / g / "replay.repl26a").exists()]
    decoded = {}
    if offline:
        import replay_stats  # needs node (engine wasm)
        res = replay_stats.decode([DIR / g / "replay.repl26a" for g, _ in offline], timeline=0)
        decoded = {g: r for (g, _), r in zip(offline, res)}
    for g, c in missing:
        if g in rows:
            write_meta(rows[g], source)
        else:
            synth_meta(DIR / g, g, c, decoded.get(g, {}))
    for g, _ in new:
        if (DIR / g / "meta.json").exists():
            write_meta(json.loads((DIR / g / "meta.json").read_text()), "manual")
    for g, gid in groups.items():  # scrims: label the source and the opponent's name
        f = DIR / g / "meta.json"
        if f.exists():
            m = json.loads(f.read_text())
            for t in m["teams"]:
                if t["side"] != m.get("side"):
                    t["name"] = scrims[gid]
            f.write_text(json.dumps({**m, "groupId": gid, "source": "scrim"}, indent=1))
    (ARCHIVE / "downloads").mkdir(parents=True, exist_ok=True)
    for p in paths:
        dst = ARCHIVE / "downloads" / p.name
        if dst.exists():
            p.unlink()  # the same zip again
        else:
            os.replace(p, dst)
    print(f"imported {len(new)} new games ({dup} already in the store) -> {DIR}; zips -> {ARCHIVE / 'downloads'}")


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
        lost = lambda m: any(ours(t) and t["result"] == "loss" for t in m["teams"])  # noqa: E731
        todo.sort(key=lambda m: not lost(m))
    bund = [m for m in rows.values() if not (DIR / m["matchId"] / "replay.repl26a").exists()
            and (args.replays or any(ours(x) for x in m["teams"]))]
    print(f"{len(rows)} finished matches from {len(teams)} team(s): {len(todo)} summaries, "
          f"{0 if args.no_bundles else len(bund)} bundles to fetch", flush=True)
    for m in rows.values():  # the list row alone has map, result, drafts and opponent
        write_meta(m, "pull")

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

def fuel_out_turns(d: Path, side: str) -> int:
    """Turns of ours that hit the 100k cap (from team-x.fuel: 13-byte header, 8 budget records)."""
    f = d / f"team-{side}.fuel"
    if not f.exists():
        return -1
    raw = f.read_bytes()
    used = [int.from_bytes(raw[i:i + 4], "little") for i in range(13, len(raw) - 7, 8)][8:]
    return sum(u >= 100000 for u in used)


def load(team: str | None = None) -> list[dict]:
    """One row per finished match of `team` (default: ours, by any known id/name). meta.json gives map, result,
    opponent, drafts and our version; us/them stats profiles are None until summary.json.gz is pulled."""
    rows = []
    for d in sorted(DIR.glob("*/meta.json")):
        m = json.loads(d.read_text())
        mine = [t for t in m["teams"] if (ours(t) if team in (None, OUR_TEAM) else team in (t.get("teamId"), t.get("name")))]
        if not mine or m["status"] != "finished":
            continue
        us = mine[0]
        them = [t for t in m["teams"] if t is not us][0]
        r = {"id": m["matchId"], "date": (m.get("createdAt") or "")[:16], "kind": m["kind"], "map": m["map"],
             "opp": them["name"], "side": us["side"], "result": us["result"] or "?",
             "draft": [harness.DRAFT_PICKS[i] for i in us["draftPicks"] or []],
             "opp_draft": [harness.DRAFT_PICKS[i] for i in them["draftPicks"] or []],
             "ver": m.get("ver", "?") if ours(us) else "-",
             "round": 0, "us": None, "them": None, "dir": d.parent}
        if (d.parent / "summary.json.gz").exists():
            p = se.profile(se.load_raw(d.parent / "summary.json.gz"))
            key = "team" + us["side"].upper()
            r.update(round=p["round"], us=p["teams"][key], them=p["teams"]["teamB" if key == "teamA" else "teamA"])
        rows.append(r)
    rows.sort(key=lambda r: r["date"])
    # Matches without our stdout: take the version of the surrounding known ones when both sides agree
    # (a submission switches all later matches).
    known = [(i, r["ver"]) for i, r in enumerate(rows) if r["ver"] not in ("?", "-", "<9")]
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


def fetch(args) -> None:
    """Our new ranked matches (and scrim groups) as whole match-group zips: one `matches list` request, then one
    `match-groups download` per new group (5 games; the same zip as the website's), then the usual import."""
    stored = [json.loads(f.read_text()) for f in DIR.glob("*/meta.json")]
    have = {m["matchId"] for m in stored}
    have_groups = {m.get("groupId") for m in stored}
    rows, groups, n_req, fixed = {}, {}, 0, 0
    synthetic = {m["matchId"] for m in stored if m.get("kind") == "?"}
    if not args.scrims_only:
        cursor = None
        for _ in range(args.pages):  # newest first; page back until a stored game shows up (the gap is closed)
            page = json.loads(cli("matches", "list", "--team", args.team or OUR_TEAM, "--kind", "ranked", "--limit", str(args.limit), "--json",
                                  *(["--cursor", cursor] if cursor else [])))
            n_req += 1
            ms = page.get("matches", [])
            for r in ms:
                if r.get("status") == "finished" and r["matchId"] not in have:
                    rows[r["matchId"]] = r
                    groups.setdefault(r["groupId"], r["createdAt"])
                elif r["matchId"] in synthetic:  # imported from an inbox zip without its list row: real names/times/group
                    write_meta(r, "manual")
                    fixed += 1
            cursor = page.get("nextCursor")
            if not cursor or not ms or (ms[-1]["createdAt"] < args.since if args.since else ms[-1]["matchId"] in have):
                break
    if args.maps:  # only groups with a game on one of these maps (another team's games: the maps worth studying)
        want = {x.replace("-", "_") for x in args.maps}
        keep = {r["groupId"] for r in rows.values() if r["map"].replace("-", "_") in want}
        groups = {g: c for g, c in groups.items() if g in keep}
        rows = {k: r for k, r in rows.items() if r["groupId"] in keep}
    for f in args.scrims or []:
        for v in json.loads(Path(f).read_text()).values():
            if v["groupId"] not in have_groups:
                groups.setdefault(v["groupId"], "scrim")
    todo = sorted(groups, key=lambda g: groups[g])[-args.max_groups:] if args.max_groups else list(groups)
    INBOX.mkdir(parents=True, exist_ok=True)
    got = []
    for g in todo:
        out = INBOX / f"match-group-{g}.zip"
        try:
            cli("match-groups", "download", g, "-o", str(out))
            got.append(out)
        except RuntimeError as e:  # unfinished scrim group, server error
            print(f"  {g[:8]}: not downloaded ({str(e)[-120:]})")
        n_req += 1
    print(f"fetch: {len(got)}/{len(todo)} groups downloaded, {n_req} requests" + (f"; {fixed} synthetic metas replaced by list rows" if fixed else ""))
    if got:
        import_zips([str(q) for q in got], list_rows=rows, source="pull")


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
    f = sub.add_parser("fetch")
    f.add_argument("--limit", type=int, default=25, help="ranked list rows to check (games; 5 per match)")
    f.add_argument("--team", help="another team's id (default ours): their ranked match groups, replays only (our stdout is ours alone)")
    f.add_argument("--maps", nargs="*", help="only groups with a game on one of these maps")
    f.add_argument("--pages", type=int, default=1, help="list pages to walk back (each --limit rows) until a stored game")
    f.add_argument("--since", help="walk back to this time (ISO, e.g. 2026-10-17T19:40) instead of the first stored game")
    f.add_argument("--max-groups", type=int, default=0, help="download at most the N newest new groups (0 = all)")
    f.add_argument("--scrims", nargs="*", help="also these scrim records (replays/scrims-<date>.json)")
    f.add_argument("--scrims-only", action="store_true", help="skip the ranked list")
    i = sub.add_parser("import")
    i.add_argument("zips", nargs="*", help="match-group or game zips (default: every zip in replays/inbox/)")
    i.add_argument("--online", action="store_true", help="fill meta from one `matches list` call (opponent names)")
    r = sub.add_parser("report")
    r.add_argument("--team", help="team id or name (default: ours)")
    r.add_argument("--since", help="ISO date/time prefix, e.g. 2026-10-16T12")
    r.add_argument("--ver", help="our bot version (ver=N telemetry)")
    r.add_argument("--kind", choices=["ranked", "unranked", "tournament"])
    r.add_argument("--by", choices=["map", "opp", "ver", "kind"], default="map")
    r.add_argument("--matches", action="store_true", help="one line per match")
    r.add_argument("--meta", action="store_true", help="decks, picks and builds")
    args = ap.parse_args()
    {"pull": pull, "fetch": fetch, "report": report, "import": lambda a: import_zips(a.zips, a.online)}[args.cmd](args)


if __name__ == "__main__":
    main()
