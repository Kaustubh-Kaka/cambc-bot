#!/usr/bin/env python3
"""Paired platform A/B with scrims (how bots are judged since 2026-10-17). Games are deterministic and we are always
side a in scrims, so rerunning a batch (same teams, same maps) after a submission pairs every game with its twin;
games where neither side changed come out identical (an opponent that updated shows up as changed games on maps we
did not touch).

  python3 tools/scrim_ab.py run replays/scrims-<base>.json --ver 17    # rerun + wait (match-groups show) + fetch + compare
  python3 tools/scrim_ab.py rerun replays/scrims-<base>.json --ver 17 [--out replays/scrims-<new>.json]   # 1 request/team
  python3 tools/platform_pull.py fetch --scrims-only --scrims replays/scrims-<new>.json                     # when finished
  python3 tools/scrim_ab.py compare replays/scrims-<base>.json replays/scrims-<new>.json
  python3 tools/scrim_ab.py show replays/scrims-<batch>.json        # one batch alone: results, scores, deaths, drafts

A new batch: write a seed record {teamName: {teamId, rank, maps}} and `rerun` it (teams from `cambc ladder --json`).
"""
from __future__ import annotations

import argparse
import collections
import json
import string
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import platform_pull as pp  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent


def next_record() -> Path:
    day = time.strftime("%Y-%m-%d")
    for suffix in [""] + list(string.ascii_lowercase[1:]) + list(string.ascii_uppercase) + [a + b for a in string.ascii_lowercase for b in string.ascii_lowercase]:
        p = ROOT / "replays" / f"scrims-{day}{suffix}.json"
        if not p.exists():
            return p
    raise SystemExit("no free record name")


def wait_quota() -> None:
    """The scrim quota is 30 groups per rolling hour: wait until one is free (1 request per check)."""
    import datetime
    while True:
        q = json.loads(pp.cli("match-groups", "quota", "--json"))["quota"]
        if q["used"] < q["limit"]:
            return
        until = datetime.datetime.fromisoformat(q["resetsAt"].replace("Z", "+00:00"))
        wait = (until - datetime.datetime.now(datetime.timezone.utc)).total_seconds() + 5
        print(f"  quota {q['used']}/{q['limit']}: waiting {max(wait, 30):.0f} s", flush=True)
        time.sleep(max(wait, 30))


def rerun(args) -> None:
    base = json.loads(Path(args.base).read_text())
    out = Path(args.out) if args.out else next_record()
    rec = {}
    for name, v in base.items():
        if "teamId" not in v:
            print(f"  {name}: no teamId in the record, skipped")
            continue
        if not getattr(args, "no_quota_check", False):
            wait_quota()
        d = json.loads(pp.cli("match-groups", "create", v["teamId"], "--maps", v["maps"], "--json"))
        rec[name] = {"groupId": d["groupId"], "matchId": d["matchId"], "teamName": name, "teamId": v["teamId"],
                     "ver": args.ver, "rank": v.get("rank"), "maps": v["maps"], "pairs_with": Path(args.base).name}
        print(f"  {name}: {d['groupId']}", flush=True)
        out.write_text(json.dumps(rec, indent=1))  # after every group: a quota stop must not lose the ids
    out.write_text(json.dumps(rec, indent=1))
    print(f"{len(rec)} groups -> {out}")


def wait_finished(record: Path, timeout: int = 900) -> bool:
    """Poll `match-groups show` (1 request per unfinished group, every 30 s) until every game finished. Scrim groups
    usually finish within ~20 s of being created (cambc 2.2.5: finishedAt - createdAt)."""
    pending = {v["groupId"] for v in json.loads(record.read_text()).values()}
    t0 = time.time()
    while pending and time.time() - t0 < timeout:
        time.sleep(30)
        for g in list(pending):
            ms = json.loads(pp.cli("match-groups", "show", g, "--json")).get("matches", [])
            if ms and all(m.get("status") in ("finished", "error", "failed") for m in ms):
                pending.discard(g)
    return not pending


def run(args) -> None:
    args.out = args.out or str(next_record())
    rerun(args)
    if not wait_finished(Path(args.out)):
        print("not all groups finished; fetch later with platform_pull.py fetch --scrims-only --scrims " + args.out)
    pp.fetch(argparse.Namespace(scrims_only=True, scrims=[args.out], limit=25, max_groups=0, team=None, maps=None, pages=1, since=None))
    if all("groupId" in v for v in json.loads(Path(args.base).read_text()).values()):
        compare(argparse.Namespace(base=args.base, new=args.out))
    else:  # a seed (new batch): nothing to pair with yet
        show(argparse.Namespace(record=args.out))


def load(f) -> dict:
    """(teamName, map) -> (meta, game dir) for the fetched games of a scrim record."""
    sc = json.loads(Path(f).read_text())
    gid = {v["groupId"]: k for k, v in sc.items()}
    out = {}
    for p in pp.DIR.glob("*/meta.json"):
        m = json.loads(p.read_text())
        if m.get("groupId") in gid:
            out[(gid[m["groupId"]], m["map"])] = (m, p.parent)
    return out


def show(args) -> None:
    import econ
    import replay_units as ru

    games = load(args.record)
    rank = {k: v.get("rank") for k, v in json.loads(Path(args.record).read_text()).items()}
    keys = sorted(games, key=lambda k: (rank.get(k[0]) or 999, k[1]))
    units = ru.decode_units([games[k][1] / "replay.repl26a" for k in keys], jobs=8)
    wins = collections.Counter()
    bymap = collections.defaultdict(lambda: [0, 0])
    for k in keys:
        m, d = games[k]
        u = units[d / "replay.repl26a"]
        us = "ab".index(m["side"])
        e, o = econ.team_econ(u, us), econ.team_econ(u, 1 - us)
        res = next(t["result"] for t in m["teams"] if t["side"] == m["side"])
        them = sorted({c["type"] for c in u["champs"] if c["team"] != us})
        wins[k[0]] += res == "win"
        bymap[k[1]][0] += res == "win"
        bymap[k[1]][1] += 1
        print(f"#{rank.get(k[0]) or '?':<4}{k[0][:20]:<21}{k[1]:<11} v{m.get('ver')} {res:<5}{u['final']['sub'][us]:>5}-{u['final']['sub'][1 - us]:<5}"
              f" farm {e['rate']:3.0f}/{o['rate']:<3.0f} dead {e['dead']:.2f}/{o['dead']:.2f}  them: {','.join(map(str, them))}")
    print(f"\n{sum(wins.values())}/{len(keys)} won; by team: " + ", ".join(f"{t} {w}" for t, w in sorted(wins.items(), key=lambda x: rank.get(x[0]) or 999)))
    print("by map: " + ", ".join(f"{m} {v[0]}/{v[1]}" for m, v in sorted(bymap.items())))


def first_divergence(ua: dict, ub: dict, us: int) -> tuple[int, int]:
    """First round any of our / their units differ between two replays of the same pairing (9999: never). Their side
    diverging first means the opponent's bot changed (it cannot react to our change before seeing us)."""
    first = [9999, 9999]
    n = min(len(ua["rounds"]), len(ub["rounds"]))
    for i, c in enumerate(ua["champs"]):
        t = 0 if c["team"] == us else 1
        for r in range(min(n, first[t])):
            if ua["state"][i][r] != ub["state"][i][r]:
                first[t] = r
                break
    return first[0], first[1]


def compare(args) -> None:
    import death_study as ds
    import econ
    import replay_units as ru

    a, b = load(args.base), load(args.new)
    keys = sorted(set(a) & set(b))
    units = ru.decode_units([x[1] / "replay.repl26a" for k in keys for x in (a[k], b[k])], jobs=8)

    def row(x):
        m, d = x
        u = units[d / "replay.repl26a"]
        us = "ab".index(m["side"])
        e = econ.team_econ(u, us)
        res = next(t["result"] for t in m["teams"] if t["side"] == m["side"])
        return res, m.get("ver"), u["final"]["sub"][us], u["final"]["sub"][1 - us], e["rate"], e["dead"], len(ds.study(d, u, m))

    wins = collections.Counter()
    bymap = collections.defaultdict(lambda: [0, 0])
    gained = lost = same = 0
    opp_changed = []
    import scrim_bandit as sb
    st = sb.load_state()
    arms = {v: {mp: sb.arm_of(st, v, mp) for mp in sb.maps()} for v in st["versions"]}
    for k in keys:
        ra, rb = row(a[k]), row(b[k])
        identical = ra[2:4] == rb[2:4] and ra[6] == rb[6]
        same += identical
        ours, theirs = first_divergence(units[a[k][1] / "replay.repl26a"], units[b[k][1] / "replay.repl26a"], "ab".index(a[k][0]["side"]))
        # a map whose arm did not change between the versions (scrim_bandit's version map) replays identically unless
        # the opponent changed, whoever diverges first (contact maps tie: contest r22 = r22)
        same_arm = arms.get(ra[1], {}).get(k[1].replace("_", "-"), 1) == arms.get(rb[1], {}).get(k[1].replace("_", "-"), 2)
        opp = theirs < ours or (same_arm and min(ours, theirs) < 9999)
        flag = "" if ra[0] == rb[0] else ("  <-- GAINED" if rb[0] == "win" else "  <-- LOST")
        if opp:
            flag += f"  (opponent changed: theirs diverge r{theirs}, ours r{ours})"
            opp_changed.append((k, ra[0], rb[0]))
            # scrim_bandit drops this team's games from before the change (their old bot)
            ch = st.setdefault("opp_changes", {})
            them = next(t["name"] for t in b[k][0]["teams"] if t["side"] != b[k][0]["side"])
            ch[them] = max(ch.get(them, ""), b[k][0]["createdAt"])
        elif ra[0] != rb[0]:
            gained += rb[0] == "win"
            lost += ra[0] == "win"
        print(f"{k[0]:<19} {k[1]:<11} v{ra[1]} {ra[0]:<4} {ra[2]:>4}-{ra[3]:<4} farm {ra[4]:3.0f} dead {ra[5]:.2f} d{ra[6]:<3}"
              f"| v{rb[1]} {rb[0]:<4} {rb[2]:>4}-{rb[3]:<4} farm {rb[4]:3.0f} dead {rb[5]:.2f} d{rb[6]:<3}{'  =' if identical else ''}{flag}")
        wins["a"] += ra[0] == "win"
        wins["b"] += rb[0] == "win"
        bymap[k[1]][0] += ra[0] == "win"
        bymap[k[1]][1] += rb[0] == "win"
    if opp_changed:
        sb.save_state(st)
    print(f"\n{len(keys)} paired games: before {wins['a']}, after {wins['b']} (ours: gained {gained}, lost {lost}; {same} identical;"
          f" {len(opp_changed)} with a changed opponent, {sum(x[1] != x[2] for x in opp_changed)} of them flipped)")
    print("by map: " + ", ".join(f"{m} {v[0]}->{v[1]}" for m, v in sorted(bymap.items())))


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("rerun")
    r.add_argument("base")
    r.add_argument("--ver", type=int, required=True, help="our bot version now live (bot_version)")
    r.add_argument("--no-quota-check", action="store_true", help="skip the quota request before each group (saves requests)")
    r.add_argument("--out")
    a = sub.add_parser("run")
    a.add_argument("base")
    a.add_argument("--ver", type=int, required=True)
    a.add_argument("--no-quota-check", action="store_true", help="skip the quota request before each group (saves requests)")
    a.add_argument("--out")
    c = sub.add_parser("compare")
    c.add_argument("base")
    c.add_argument("new")
    s = sub.add_parser("show")
    s.add_argument("record")
    args = ap.parse_args()
    {"rerun": rerun, "run": run, "compare": compare, "show": show}[args.cmd](args)


if __name__ == "__main__":
    main()
