#!/usr/bin/env python3
"""How a team plays, from both teams' decoded unit state (replay_units): clears, party sizes, fights by
numbers, kills, time on spawn. Compares any team (default ours) with its opponents, per map.

  python3 tools/play_compare.py [--team "Intercontinental Fish"] [--ver 30] [--map packs ..] [--source pull] [--by-map]
  python3 tools/play_compare.py --fights [--team ..]      # every fight: numbers, HP, kills each way

Per team and game:
  clears   camp groups killed (alive -> reward) per 100 rounds; party = own bodies within 4 tiles of the group then
  solo     share of clears with exactly one body there; cap_bodies = bodies credited per capture (gems rose)
  first3   round of the team's third clear (opening speed)
  fights   contact episodes (an own body within 5 of an enemy, rounds <= 3 apart); per episode the bodies of each
           team within 7 of the first contact, and the kills each way until 3 rounds after it ends
  adv      share of fights we entered with more bodies; k/d in fights entered ahead / even / behind
  ganks    kills of enemies caught with no ally of theirs within 6 tiles
  spawn    share of alive rounds spent standing on the own spawn area (not channelling)
"""
from __future__ import annotations

import argparse
import collections
import json
import statistics
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import platform_pull as pp  # noqa: E402
import replay_units as ru  # noqa: E402

X, Y, HP, ALIVE, GEMS, GOLD, CH, CHT, K, D, A = range(11)
REWARD, RESPAWN = 2, 3


def cheb(a, b) -> int:
    return max(abs(a[0] - b[0]), abs(a[1] - b[1]))


def play(u: dict, t: int) -> dict:
    st, ch, G, T = u["state"], u["champs"], u["groups"], len(u["rounds"])
    mine = [k for k, c in enumerate(ch) if c["team"] == t]
    foes = [k for k, c in enumerate(ch) if c["team"] != t]
    cells = collections.defaultdict(list)
    for c in u["camps"]:
        cells[c["group"]].append((c["x"], c["y"]))
    start = {k: st[k][0][:2] for k in range(len(ch))}

    def pos(k, r):
        s = st[k][r]
        return (s[X], s[Y]) if s[ALIVE] and s[X] >= 0 else None

    # clears: a group turns from alive to reward; the bodies near it then did the kill
    clears, parties, first = 0, [], []
    for g in range(len(G[0])):
        for r in range(1, T):
            if G[r - 1][g][0] == 1 and G[r][g][0] == REWARD:
                near = [k for k in range(len(ch)) if pos(k, r - 1) and min(cheb(pos(k, r - 1), c) for c in cells[g]) <= 4]
                ours = sum(1 for k in near if k in mine)
                theirs = len(near) - ours
                if ours and ours >= theirs:
                    clears += 1
                    parties.append(ours)
                    first.append(r)
    first.sort()
    # captures: bodies whose bag rose on the round a group's reward was claimed
    cap_bodies = []
    for r in range(1, T):
        claimed = sum(1 for g in range(len(G[0])) if G[r - 1][g][0] == REWARD and G[r][g][0] == RESPAWN and G[r - 1][g][1] == t)
        if claimed:
            rose = sum(1 for k in mine if st[k][r][ALIVE] and st[k][r - 1][ALIVE] and st[k][r][GEMS] > st[k][r - 1][GEMS])
            if rose:
                cap_bodies.append(rose / claimed)
    # fights
    fights, cur, last = [], None, -10
    for r in range(T):
        hit = None
        for k in mine:
            p = pos(k, r)
            if not p:
                continue
            for j in foes:
                q = pos(j, r)
                if q and cheb(p, q) <= 5:
                    hit = ((p[0] + q[0]) / 2, (p[1] + q[1]) / 2)
                    break
            if hit:
                break
        if hit:
            if cur is None or r - last > 3:
                cur = {"start": r, "at": hit}
                fights.append(cur)
            cur["end"] = last = r
    out = []
    for f in fights:
        r0, r1 = f["start"], min(T - 1, f["end"] + 3)
        c = f["at"]
        n_us = sum(1 for k in mine if pos(k, r0) and cheb(pos(k, r0), c) <= 7)
        n_them = sum(1 for j in foes if pos(j, r0) and cheb(pos(j, r0), c) <= 7)
        hp_us = sum(st[k][r0][HP] for k in mine if pos(k, r0) and cheb(pos(k, r0), c) <= 7)
        hp_them = sum(st[j][r0][HP] for j in foes if pos(j, r0) and cheb(pos(j, r0), c) <= 7)
        died_us = sum(1 for k in mine for r in range(r0 + 1, r1 + 1) if st[k][r - 1][ALIVE] and not st[k][r][ALIVE])
        died_them = sum(1 for j in foes for r in range(r0 + 1, r1 + 1) if st[j][r - 1][ALIVE] and not st[j][r][ALIVE])
        lost = sum(st[k][r - 1][GEMS] for k in mine for r in range(r0 + 1, r1 + 1) if st[k][r - 1][ALIVE] and not st[k][r][ALIVE])
        out.append({"round": u["rounds"][r0], "len": f["end"] - r0 + 1, "us": n_us, "them": n_them, "hp_us": hp_us,
                    "hp_them": hp_them, "died_us": died_us, "died_them": died_them, "gems_lost": lost})
    # ganks: enemy deaths with no ally of theirs within 6 and one of ours within 5
    ganks = 0
    for j in foes:
        for r in range(1, T):
            if st[j][r - 1][ALIVE] and not st[j][r][ALIVE]:
                q = pos(j, r - 1)
                if q and any(pos(k, r - 1) and cheb(pos(k, r - 1), q) <= 5 for k in mine) and \
                        not any(i != j and pos(i, r - 1) and cheb(pos(i, r - 1), q) <= 6 for i in foes):
                    ganks += 1
    spawn = alive = 0
    for k in mine:
        for r in range(T):
            p = pos(k, r)
            if p:
                alive += 1
                if cheb(p, start[k]) <= 2 and st[k][r][CH] == 0:
                    spawn += 1
    ahead = [f for f in out if f["us"] > f["them"]]
    even = [f for f in out if f["us"] == f["them"]]
    behind = [f for f in out if f["us"] < f["them"]]
    kd = lambda fs: (sum(f["died_them"] for f in fs), sum(f["died_us"] for f in fs))  # noqa: E731
    return {"clears": clears / max(1, T) * 100, "party": statistics.mean(parties) if parties else 0,
            "solo": sum(1 for p in parties if p == 1) / max(1, len(parties)),
            "cap_bodies": statistics.mean(cap_bodies) if cap_bodies else 0,
            "first3": first[2] if len(first) >= 3 else T, "fights": len(out) / max(1, T) * 100,
            "adv": len(ahead) / max(1, len(out)), "kd_ahead": kd(ahead), "kd_even": kd(even), "kd_behind": kd(behind),
            "kills": sum(f["died_them"] for f in out), "deaths": sum(f["died_us"] for f in out), "ganks": ganks,
            "spawn": spawn / max(1, alive), "list": out}


KEYS = ("clears", "party", "solo", "cap_bodies", "first3", "fights", "adv", "kills", "deaths", "ganks", "spawn")


def fmt(k, v):
    return f"{v:.0%}" if k in ("solo", "adv", "spawn") else f"{v:.0f}" if k == "first3" else f"{v:.2f}"


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--team", help="team id or name (default: ours)")
    ap.add_argument("--ver")
    ap.add_argument("--source")
    ap.add_argument("--map", nargs="*")
    ap.add_argument("--losses", action="store_true")
    ap.add_argument("--by-map", action="store_true")
    ap.add_argument("--fights", action="store_true", help="list every fight")
    ap.add_argument("--jobs", type=int, default=8)
    a = ap.parse_args()
    rows = []
    for r in pp.load(a.team):
        meta = json.loads((r["dir"] / "meta.json").read_text())
        if (r["dir"] / "replay.repl26a").exists() and (not a.ver or r["ver"] == a.ver) and (not a.source or meta.get("source") == a.source) \
                and (not a.map or r["map"] in [m.replace("-", "_") for m in a.map]) and (not a.losses or r["result"] == "loss"):
            rows.append(r)
    if not rows:
        sys.exit("no games")
    dec = ru.decode_units([r["dir"] / "replay.repl26a" for r in rows], a.jobs)
    agg = collections.defaultdict(lambda: collections.defaultdict(list))
    kd = collections.defaultdict(lambda: [0, 0])
    for r in rows:
        u = dec[r["dir"] / "replay.repl26a"]
        if "error" in u:
            continue
        t = 0 if r["side"] == "a" else 1
        e = {"us": play(u, t), "them": play(u, 1 - t)}
        key = r["map"] if a.by_map else "all"
        for who in e:
            for k in KEYS:
                agg[(key, who)][k].append(e[who][k])
            for b in ("ahead", "even", "behind"):
                x = e[who]["kd_" + b]
                kd[(who, b)][0] += x[0]
                kd[(who, b)][1] += x[1]
        if a.fights:
            for f in e["us"]["list"]:
                print(f"{r['map']:<11} {r['opp'][:14]:<14} r{f['round']:<4} len {f['len']:<3} {f['us']}v{f['them']} hp {f['hp_us']:.0f}/{f['hp_them']:.0f}"
                      f"  kills {f['died_them']} deaths {f['died_us']} gems lost {f['gems_lost']}")
    print(f"{len(rows)} games ({'us' if not a.team else a.team} / opponents)")
    for key in sorted({k for k, _ in agg}):
        d, o = agg[(key, "us")], agg[(key, "them")]
        print(f"  {key:<11} n={len(d['clears']):<3d} " + "  ".join(f"{k} {fmt(k, statistics.mean(d[k]))}/{fmt(k, statistics.mean(o[k]))}" for k in KEYS))
    print("fight k/d (kills-deaths) by entry numbers:")
    for who in ("us", "them"):
        print(f"  {who:<5} " + "  ".join(f"{b} {kd[(who, b)][0]}-{kd[(who, b)][1]}" for b in ("ahead", "even", "behind")))


if __name__ == "__main__":
    main()
