#!/usr/bin/env python3
"""Learned value of camp trips (target selection), from our platform games: every `goal` line in our stdout starts a
trip; its features come from the replay at that round (position, path distance to the group, true group state, champions
nearby) and its outcome from the stdout (cleared or why not, rounds, gems gained, death).

  ~/miniconda3/envs/battlecode/bin/python tools/rl_trip.py build [--vers 12-20]   # -> .cache/rl_trip.npz
  ~/miniconda3/envs/battlecode/bin/python tools/rl_trip.py report                  # outcomes by feature bins
  ~/miniconda3/envs/battlecode/bin/python tools/rl_trip.py train                   # held-out P(cleared), gems/round

Group ids are the bot's (mapcache: groups sorted by their top-left spawn tile), so `goal group=` lines map onto the
replay's camps. Only games after the 2026-10-16 map edits (invisibleAgain, ver >= 12) match the current map layouts.
"""
from __future__ import annotations

import argparse
import collections
import json
import sys
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import platform_pull as pp  # noqa: E402
import rl_macro as rm  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
DATA = ROOT / ".cache" / "rl_trip.npz"
X_, Y_, HP, ALIVE, GEMS, GOLD, CH = range(7)
ENDS = {"cleared", "retreat", "stuck", "disengage", "hunt", "death"}
OUTCOMES = ["cleared", "drop:retarget", "drop:empty", "drop:shared", "disengage", "retreat", "stuck", "death", "other"]
FEATS = rm.TYPES + ["hp", "maxhp", "bag", "gold", "round", "score_us", "score_them",
                    "travel", "gems", "goldv", "wolves", "elks", "clusters", "monolith", "da", "de",
                    "state_alive", "state_reward", "state_resp", "seen_alive_ago",
                    "pred_frac", "turns", "has_pred", "coop", "plan", "pair",
                    "e8_me", "e8_group", "ehp8_group", "a4_me", "claimers", "dead_mates"]


def parse_stdout(path: Path) -> list[tuple[int, str, str, dict]]:
    raw = path.read_bytes().decode("utf-8", "replace").replace("\x00", "\n")
    out = []
    for ln in raw.splitlines():
        p = ln.strip().split("|", 4)
        if len(p) < 4 or p[0] != "T" or not p[1].isdigit() or p[2] == "draft":
            continue
        kv = dict(x.split("=", 1) for x in p[4].split() if "=" in x) if len(p) > 4 else {}
        out.append((int(p[1]), p[2], p[3], kv))
    return out


def trips(events) -> list[dict]:
    """Per champion: goal -> first ending (or the next goal). Gains are summed over the trip (+2 rounds for the capture)."""
    open_, out = {}, []
    gains = collections.defaultdict(list)
    for r, who, ev, kv in events:
        if ev == "gain":
            gains[who].append((r, int(kv.get("gems", 0))))
    for r, who, ev, kv in events:
        if ev == "drop":
            ev = "drop:" + kv.get("why", "?")
        if who in open_ and (ev in ENDS or ev.startswith("drop:") or ev == "goal"):
            t = open_.pop(who)
            t["end"] = ev if ev != "goal" else "other"
            t["r1"] = r
            t["gained"] = sum(g for q, g in gains[who] if t["r0"] < q <= r + 2)
            out.append(t)
        if ev == "goal" and "group" in kv:
            open_[who] = {"who": who, "r0": r, "kv": kv, "group": int(kv["group"])}
    return out


def bot_groups(u: dict) -> list[list[tuple[int, int, str]]]:
    by = collections.defaultdict(list)
    for c in u["camps"]:
        by[c["group"]].append((c["x"], c["y"], c["type"], c["group"]))
    gs = list(by.values())
    for g in gs:
        g.sort(key=lambda t: (t[1], t[0]))
    gs.sort(key=lambda g: (g[0][1], g[0][0]))
    return gs


def game(d: Path):
    m = json.loads((d / "meta.json").read_text())
    side = m.get("side")
    so = d / f"team-{side}.stdout"
    if not side or not so.exists() or not (d / "units.json").exists():
        return []
    lay = rm.layouts().get(m["map"].replace("_", "-"))
    if lay is None:
        return []
    u = json.loads((d / "units.json").read_text())
    st, ch, W, H = u["state"], u["champs"], lay["W"], lay["H"]
    T, n, us = len(u["rounds"]), len(ch), "ab".index(side)
    team = [c["team"] for c in ch]
    groups = bot_groups(u)
    fl = rm.fields(lay, {t: [st[k][0][:2] for k in range(n) if team[k] == t] for t in (0, 1)})
    base = np.zeros(W * H, bool)
    for i in lay["walls"] + lay["holes"]:
        base[i] = True
    for x, y in lay["altars"]:
        base[y * W + x] = True
    blocked = base.copy()
    for i in fl[1 - us]["spawn"]:
        blocked[i] = True
    gfield = {}
    for gi, g in enumerate(groups):
        roots = [y * W + x for x, y, _, _ in g]
        b = blocked.copy()
        for i in roots:
            b[i] = False
        gfield[gi] = rm.bfs(W, H, b, roots)
    da = [min(int(gfield[gi][i]) for i in fl[us]["spawn"]) for gi in range(len(groups))]
    de_fields = {}
    for gi, g in enumerate(groups):
        b = base.copy()
        for i in fl[us]["spawn"]:
            b[i] = True
        roots = [y * W + x for x, y, _, _ in g]
        for i in roots:
            b[i] = False
        de_fields[gi] = min(int(v) for v in rm.bfs(W, H, b, roots)[list(fl[1 - us]["spawn"])])
    mh = []
    for k in range(n):
        row, cur, ev = [], max(st[k][0][HP], 1), sorted((r_, inv.get("max_hp", 0)) for r_, inv in u["items"][k])
        j = 0
        for r in range(T):
            while j < len(ev) and ev[j][0] <= u["rounds"][r]:
                cur = ev[j][1] or cur
                j += 1
            row.append(float(max(cur, 1)))
        mh.append(row)
    rindex = {rr: i for i, rr in enumerate(u["rounds"])}
    ours = {c["type"]: c["idx"] for c in ch if c["team"] == us}
    tr = trips(parse_stdout(so))
    # Last round each group was seen alive by us (any of our champions within 8 of its anchor): a proxy for what the bot knew.
    out = []
    for t in tr:
        k = ours.get(t["who"])
        r = rindex.get(t["r0"])
        g = t["group"]
        if k is None or r is None or g >= len(groups):
            continue
        s = st[k][r]
        if not s[ALIVE]:
            continue
        gt = groups[g]
        ax, ay = gt[0][0], gt[0][1]
        uid = gt[0][3]
        gstate = u["groups"][r][uid][0] if uid < len(u["groups"][r]) else 1
        seen = 99
        for q in range(r, max(-1, r - 99), -1):
            if u["groups"][q][uid][0] == 1 and any(team[j] == us and st[j][q][ALIVE]
                                                    and max(abs(st[j][q][X_] - ax), abs(st[j][q][Y_] - ay)) <= 8 for j in range(n)):
                seen = r - q
                break
        kinds = collections.Counter(c[2] for c in gt)
        gems = 22 * kinds["wolf"] + 36 * kinds["elk"] + 24 * kinds["gem_cluster"] + 200 * kinds["monolith"]
        goldv = 90 * kinds["wolf"] + 160 * kinds["elk"] + 35 * kinds["gold_cluster"] + 300 * kinds["monolith"]
        kv = t["kv"]
        pred = float(kv.get("pred_dmg", -1))
        hp = s[HP]
        foes = [j for j in range(n) if team[j] != us and st[j][r][ALIVE]]
        e8_me = sum(1 for j in foes if max(abs(st[j][r][X_] - s[X_]), abs(st[j][r][Y_] - s[Y_])) <= 8)
        near_g = [j for j in foes if max(abs(st[j][r][X_] - ax), abs(st[j][r][Y_] - ay)) <= 8]
        a4 = sum(1 for j in range(n) if j != k and team[j] == us and st[j][r][ALIVE]
                 and max(abs(st[j][r][X_] - s[X_]), abs(st[j][r][Y_] - s[Y_])) <= 4)
        claim = sum(1 for o in tr if o is not t and o["group"] == g and o["r0"] <= t["r0"] < o["r1"])
        x = [0.0] * len(rm.TYPES)
        if t["who"] in rm.TYPES:
            x[rm.TYPES.index(t["who"])] = 1.0
        x += [hp / mh[k][r], mh[k][r] / 1000, s[GEMS] / 100, s[GOLD] / 100, u["rounds"][r] / 1000,
              u["sub"][r][us] / 1000, u["sub"][r][1 - us] / 1000,
              min(int(gfield[g][s[Y_] * W + s[X_]]), 80) / 30, gems / 100, goldv / 100,
              kinds["wolf"], kinds["elk"], kinds["gem_cluster"] + kinds["gold_cluster"], kinds["monolith"],
              min(da[g], 80) / 30, min(de_fields[g], 80) / 30,
              float(gstate == 1), float(gstate == 2), float(gstate == 3), min(seen, 99) / 99,
              pred / max(hp, 1) if pred >= 0 else 0.0, float(kv.get("turns", 0)) / 30, float(pred >= 0),
              float(kv.get("coop", 0)), float(kv.get("plan", 0)), float(kv.get("pair", 0)),
              e8_me, len(near_g), sum(st[j][r][HP] for j in near_g) / 1000, a4, claim,
              sum(1 for j in range(n) if team[j] == us and not st[j][r][ALIVE])]
        end = t["end"] if t["end"] in OUTCOMES else "other"
        died = any(not st[k][q][ALIVE] for q in range(r, min(T, rindex.get(t["r1"], r) + 1)))
        out.append((x, OUTCOMES.index(end), t["r1"] - t["r0"], t["gained"], died, m["map"]))
    return out


def build(args) -> None:
    lo, hi = map(int, args.vers.split("-"))
    rm.layouts()
    dirs = []
    for d in sorted(pp.DIR.iterdir()):
        mf = d / "meta.json"
        if not mf.exists() or not (d / "units.json").exists():
            continue
        v = json.loads(mf.read_text()).get("ver")
        if v is not None and str(v).isdigit() and lo <= int(v) <= hi:
            dirs.append(d)
    X, O, R, G, D, GI, MP = [], [], [], [], [], [], []
    with ProcessPoolExecutor(8) as ex:
        for gi, rows in enumerate(ex.map(game, dirs, chunksize=2)):
            for x, o, r, g, died, mp in rows:
                X.append(x); O.append(o); R.append(r); G.append(g); D.append(died); GI.append(gi); MP.append(mp)
    np.savez_compressed(DATA, X=np.array(X, np.float32), O=np.array(O), R=np.array(R, np.float32), G=np.array(G, np.float32),
                        D=np.array(D, np.float32), GI=np.array(GI), MP=np.array(MP))
    O = np.array(O)
    print(f"{len(O)} trips from {len(set(GI))} games ({len(dirs)} dirs) -> {DATA}")
    for i, name in enumerate(OUTCOMES):
        m = O == i
        if m.any():
            print(f"  {name:<14} {m.mean():6.1%}  rounds {np.mean(np.array(R)[m]):5.1f}  gems {np.mean(np.array(G)[m]):5.1f}")


def load():
    z = np.load(DATA)
    return {k: z[k] for k in z.files}


def report(args) -> None:
    z = load()
    X, O, R, G = z["X"], z["O"], z["R"], z["G"]
    f = lambda name: X[:, FEATS.index(name)]  # noqa: E731
    ok = O == 0

    def table(title, key, bins):
        print(f"\n{title}")
        for lo, hi in bins:
            m = (key >= lo) & (key < hi)
            if m.sum() < 30:
                continue
            ends = collections.Counter(O[m])
            top = ", ".join(f"{OUTCOMES[i]} {c / m.sum():.0%}" for i, c in ends.most_common(4))
            print(f"  [{lo:g},{hi:g})  n={m.sum():5d}  cleared {ok[m].mean():5.1%}  rounds {R[m].mean():5.1f}  "
                  f"gems/round {G[m].sum() / max(1, R[m].sum()):.2f}   {top}")

    table("travel (path steps)", f("travel") * 30, [(0, 5), (5, 10), (10, 15), (15, 20), (20, 30), (30, 45), (45, 81)])
    table("true group state at goal (1 alive, 2 reward waiting, 3 respawning)",
          f("state_alive") * 1 + f("state_reward") * 2 + f("state_resp") * 3, [(1, 2), (2, 3), (3, 4)])
    table("rounds since we last saw it alive (99 = not in 99)", f("seen_alive_ago") * 99, [(0, 1), (1, 10), (10, 30), (30, 60), (60, 98), (98, 100)])
    table("enemies within 8 of the group", f("e8_group"), [(0, 1), (1, 2), (2, 3), (3, 9)])
    table("contest: (enemy spawn dist - ours), path steps", (f("de") - f("da")) * 30, [(-80, -10), (-10, 0), (0, 10), (10, 25), (25, 81)])
    table("bodies already on the group", f("claimers"), [(0, 1), (1, 2), (2, 3), (3, 9)])
    table("coop flag", f("coop"), [(0, 0.5), (0.5, 2)])
    table("predicted damage / HP", np.where(f("has_pred") > 0, f("pred_frac"), -1), [(-1, 0), (0, 0.2), (0.2, 0.4), (0.4, 0.6), (0.6, 0.8), (0.8, 2)])
    table("round", f("round") * 1000, [(0, 100), (100, 250), (250, 500), (500, 2001)])


def train(args) -> None:
    from sklearn.ensemble import HistGradientBoostingClassifier, HistGradientBoostingRegressor
    from sklearn.metrics import log_loss, roc_auc_score
    z = load()
    X, O, R, G, GI = z["X"], z["O"], z["R"], z["G"], z["GI"]
    y = (O == 0).astype(int)
    games = np.unique(GI)
    rng = np.random.default_rng(0)
    te = np.isin(GI, rng.choice(games, len(games) // 5, replace=False))
    tr = ~te
    clf = HistGradientBoostingClassifier(max_iter=300, learning_rate=0.05, min_samples_leaf=50).fit(X[tr], y[tr])
    p = clf.predict_proba(X[te])[:, 1]
    print(f"P(cleared): held-out log-loss {log_loss(y[te], p):.3f} (constant {log_loss(y[te], np.full(te.sum(), y[tr].mean())):.3f}), "
          f"AUC {roc_auc_score(y[te], p):.3f}")
    rate = G / np.maximum(R, 1)
    reg = HistGradientBoostingRegressor(max_iter=300, learning_rate=0.05, min_samples_leaf=50).fit(X[tr], rate[tr])
    pr = reg.predict(X[te])
    print(f"gems/round of the trip: held-out R2 {1 - np.mean((pr - rate[te]) ** 2) / np.var(rate[te]):.3f}")
    from sklearn.inspection import permutation_importance
    imp = permutation_importance(clf, X[te], y[te], n_repeats=3, random_state=0, scoring="neg_log_loss")
    order = np.argsort(-imp.importances_mean)[:15]
    print("P(cleared) permutation importance (log-loss increase):")
    for i in order:
        print(f"  {FEATS[i]:<16} {imp.importances_mean[i]:.4f}")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    b = sub.add_parser("build")
    b.add_argument("--vers", default="12-20")
    sub.add_parser("report")
    sub.add_parser("train")
    args = ap.parse_args()
    {"build": build, "report": report, "train": train}[args.cmd](args)


if __name__ == "__main__":
    main()
