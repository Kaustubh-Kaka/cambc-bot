#!/usr/bin/env python3
"""Team shape from platform replays (tools/platform_pull.py layout, bundle unpacked): how clustered each team
plays, how much time it spends in the enemy half and whether that time is productive, and the role split per
champion (from the summary metrics).

  python3 tools/team_shape.py [--ids 4557a966 ..] [--losses] [--since 2026-10-16T15:50]

Per team, over alive champion-rounds:
  cohesion   share of rounds with an ally within 4 tiles (Chebyshev)
  group      mean size of the champion's local group (itself + allies within 4)
  spread     mean pairwise distance between alive teammates
  enemy½     share of rounds nearer to the enemy spawn than to our own
  idle½      share of rounds in the enemy half with no gain (gems, gold, kills) over the next 15 rounds and no
             enemy champion within 6: trips with no purpose
  deaths½    deaths in the enemy half / all deaths
Roles (summary metrics per champion): champion damage, monster damage, gems collected, kills, deaths.
"""
from __future__ import annotations

import argparse
import collections
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import platform_pull as pp  # noqa: E402
import replay_units as ru  # noqa: E402
import stats_events as se  # noqa: E402

X, Y, HP, ALIVE, GEMS, GOLD, K = 0, 1, 2, 3, 4, 5, 8
W = 15  # look-ahead window (rounds) for "productive"


def cheb(a, b) -> int:
    return max(abs(a[X] - b[X]), abs(a[Y] - b[Y]))


def shape(u: dict) -> dict:
    champs, st = u["champs"], u["state"]
    n, T = len(champs), len(u["rounds"])
    team = [c["team"] for c in champs]
    start = [st[k][0][:2] for k in range(n)]
    out = {}
    for t in (0, 1):
        mine = [k for k in range(n) if team[k] == t]
        foes = [k for k in range(n) if team[k] != t]
        c = collections.Counter()
        for r in range(1, T - W):
            alive = [k for k in mine if st[k][r][ALIVE] and st[k][r][X] >= 0]
            if len(alive) >= 2:
                ds = [cheb(st[a][r], st[b][r]) for i, a in enumerate(alive) for b in alive[i + 1:]]
                c["spread"] += sum(ds) / len(ds)
                c["spread_n"] += 1
            for k in alive:
                p = st[k][r]
                c["rounds"] += 1
                near = sum(1 for j in alive if j != k and cheb(st[j][r], p) <= 4)
                c["cohesive"] += near > 0
                c["group"] += 1 + near
                if cheb(p, start[foes[0]]) < cheb(p, start[k]):
                    c["enemy_half"] += 1
                    q = st[k][r + W]
                    gain = q[GEMS] > p[GEMS] or q[GOLD] > p[GOLD] or q[K] > p[K] or not q[ALIVE]
                    threat = any(st[j][r][ALIVE] and st[j][r][X] >= 0 and cheb(st[j][r], p) <= 6 for j in foes)
                    c["idle_half"] += not gain and not threat
                if not st[k][r + 1][ALIVE]:
                    c["deaths"] += 1
                    c["deaths_half"] += cheb(p, start[foes[0]]) < cheb(p, start[k])
        R = max(1, c["rounds"])
        out["ab"[t]] = {"cohesion": c["cohesive"] / R, "group": c["group"] / R,
                        "spread": c["spread"] / max(1, c["spread_n"]), "enemy_half": c["enemy_half"] / R,
                        "idle_half": c["idle_half"] / R, "deaths": c["deaths"], "deaths_half": c["deaths_half"]}
    return out


def roles(raw: dict, team: str) -> list[tuple]:
    rows = []
    for c in raw["champions"]:
        if c["team"] != team:
            continue
        m = {k: float(v) for k, v in c.get("metrics", {}).items()}
        rows.append((c["name"], m.get("championDamageDone", 0), m.get("monsterDamageDone", 0),
                     m.get("collectedGems", 0), m.get("kills", 0), m.get("deaths", 0)))
    return rows


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--ids", nargs="*", help="match id prefixes")
    ap.add_argument("--losses", action="store_true")
    ap.add_argument("--since", default="")
    ap.add_argument("--jobs", type=int, default=4)
    args = ap.parse_args()
    rows = [r for r in pp.load(pp.OUR_TEAM) if (r["dir"] / "replay.repl26a").exists() and r["date"] >= args.since
            and (not args.ids or any(r["id"].startswith(i) for i in args.ids))
            and (not args.losses or r["result"] == "loss")]
    if not rows:
        sys.exit("no matches with replays (pull bundles first)")
    dec = ru.decode_units([r["dir"] / "replay.repl26a" for r in rows], args.jobs)
    agg = collections.defaultdict(lambda: collections.defaultdict(list))
    role_agg = collections.defaultdict(lambda: collections.defaultdict(list))
    keys = ("cohesion", "group", "spread", "enemy_half", "idle_half")
    for r in rows:
        u = dec[r["dir"] / "replay.repl26a"]
        if "error" in u:
            print(r["id"][:8], u["error"])
            continue
        s = shape(u)
        us, them = r["side"], "b" if r["side"] == "a" else "a"
        print(f"{r['date']} {r['map']:<11} {r['result']:<4} vs {r['opp'][:18]:<18} "
              + "  ".join(f"{k} {s[us][k]:.2f}/{s[them][k]:.2f}" for k in keys)
              + f"  deaths½ {s[us]['deaths_half']}/{s[us]['deaths']} vs {s[them]['deaths_half']}/{s[them]['deaths']}")
        for side, who in ((us, "us"), (them, "them")):
            for k in keys:
                agg[(r["result"], who)][k].append(s[side][k])
        if r["us"]:
            raw = se.load_raw(r["dir"] / "summary.json.gz")
            for who, tm in (("us", "team" + us.upper()), ("them", "team" + them.upper())):
                for name, cd, md, gems, kills, deaths in roles(raw, tm):
                    for k, v in zip(("champ_dmg", "camp_dmg", "gems", "kills", "deaths"), (cd, md, gems, kills, deaths)):
                        role_agg[(who, name)][k].append(v)
    print("\nmeans (us/them):")
    for res in ("loss", "win"):
        if (res, "us") in agg:
            n = len(agg[(res, "us")]["cohesion"])
            print(f"  {res:<5} n={n:<3d} " + "  ".join(
                f"{k} {sum(agg[(res, 'us')][k]) / n:.2f}/{sum(agg[(res, 'them')][k]) / n:.2f}" for k in keys))
    print("\nroles per champion (mean per game: champion dmg, camp dmg, gems collected, kills, deaths):")
    for (who, name), d in sorted(role_agg.items(), key=lambda kv: (kv[0][0], -sum(kv[1]["champ_dmg"]) / len(kv[1]["champ_dmg"]))):
        n = len(d["champ_dmg"])
        print(f"  {who:<4} {name:<14} n={n:<3d} " + "  ".join(f"{k} {sum(v) / n:6.0f}" for k, v in d.items()))


if __name__ == "__main__":
    main()
