#!/usr/bin/env python3
"""Offline RL data for fight decisions, from platform replays (both teams: we learn from the opponents too).

  ~/miniconda3/envs/battlecode/bin/python tools/fight_data.py [--ver 15 16] [--out .cache/fight.npz] [--fit]

Every 2nd round, for every living champion with an enemy champion within 4 tiles: a feature vector of the local
situation, the action it took over the next round (approach / hold / retreat: change in distance to the nearest enemy),
and outcomes over the next HORIZON rounds (it died; an enemy that was within 4 died while it lived). --fit trains one
classifier per outcome on (features, action) and prints, per situation bucket, how dying and killing depend on the
action: the contextual-bandit view of "fight or run". Needs the units.json caches (tools/replay_units.py).
"""
from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import platform_pull as pp  # noqa: E402

X, Y, HP, ALIVE, GEMS = 0, 1, 2, 3, 4
TYPES = ["ryth", "vesper_vale", "vendetta", "cassi", "issac", "stellar", "prism", "marcella", "willow", "ren", "varg", "tavi"]
ACTIONS = ["approach", "hold", "retreat"]
HORIZON = 12
FEATURES = ([f"type_{t}" for t in TYPES] + ["hp_frac", "max_hp", "allies4", "ally_hp4", "allies8", "enemies4", "enemy_hp4",
            "enemy_min_frac", "nearest", "enemy_ci4", "bag", "enemy_bag4", "home_dist", "round", "ours"])


def cheb(a, b) -> int:
    return max(abs(a[X] - b[X]), abs(a[Y] - b[Y]))


def game_samples(u: dict, us: int):
    st, ch = u["state"], u["champs"]
    T = len(u["rounds"])
    n = len(ch)
    maxhp = [max(s[HP] for s in st[k]) or 1.0 for k in range(n)]
    home = {}
    for t in (0, 1):
        ks = [k for k in range(n) if ch[k]["team"] == t]
        home[t] = (sum(st[k][0][X] for k in ks) / len(ks), sum(st[k][0][Y] for k in ks) / len(ks))
    for r in range(1, T - 1, 2):
        for k in range(n):
            s = st[k][r]
            if not s[ALIVE]:
                continue
            team = ch[k]["team"]
            foes = [j for j in range(n) if ch[j]["team"] != team and st[j][r][ALIVE] and cheb(s, st[j][r]) <= 4]
            if not foes:
                continue
            mates = [j for j in range(n) if j != k and ch[j]["team"] == team and st[j][r][ALIVE]]
            near = min(cheb(s, st[j][r]) for j in foes)
            # Intent, not result: our step relative to where the enemies stood (equal move speed: a chased runner keeps
            # the same distance, so the resulting distance would label failed escapes as "hold").
            nxt = st[k][r + 1]
            if not nxt[ALIVE] or (nxt[X], nxt[Y]) == (s[X], s[Y]):
                act = 1
            else:
                d1 = min(cheb(nxt, st[j][r]) for j in foes)
                act = 0 if d1 < near else 2 if d1 > near else 1
            end = min(T, r + 1 + HORIZON)
            died = any(not st[k][i][ALIVE] for i in range(r + 1, end))
            death_at = next((i for i in range(r + 1, end) if not st[k][i][ALIVE]), end)
            kill = any(not st[j][i][ALIVE] for j in foes for i in range(r + 1, death_at))
            f = [0.0] * len(TYPES)
            t = ch[k]["type"]
            if t in TYPES:
                f[TYPES.index(t)] = 1.0
            hx, hy = home[team]
            f += [s[HP] / maxhp[k], maxhp[k] / 1000,
                  sum(cheb(s, st[j][r]) <= 4 for j in mates), sum(st[j][r][HP] for j in mates if cheb(s, st[j][r]) <= 4) / 1000,
                  sum(cheb(s, st[j][r]) <= 8 for j in mates),
                  len(foes), sum(st[j][r][HP] for j in foes) / 1000, min(st[j][r][HP] / maxhp[j] for j in foes), near,
                  sum(ch[j]["type"] in ("cassi", "issac") for j in foes),
                  s[GEMS] / 100, sum(st[j][r][GEMS] for j in foes) / 100,
                  max(abs(s[X] - hx), abs(s[Y] - hy)) / 30, u["rounds"][r] / 1000, float(team == us)]
            yield f, act, died, kill


def build(vers: list[str]) -> dict:
    Xs, A, D, K, G = [], [], [], [], []
    for gi, d in enumerate(sorted(pp.DIR.iterdir())):
        mf, uf = d / "meta.json", d / "units.json"
        if not mf.exists() or not uf.exists():
            continue
        m = json.loads(mf.read_text())
        if not m.get("side") or (vers and m.get("ver") not in vers):
            continue
        u = json.loads(uf.read_text())
        for f, a, died, kill in game_samples(u, "ab".index(m["side"])):
            Xs.append(f); A.append(a); D.append(died); K.append(kill); G.append(gi)
    return {"X": np.array(Xs, np.float32), "A": np.array(A, np.int8), "D": np.array(D, bool), "K": np.array(K, bool),
            "G": np.array(G, np.int32)}


def fit(data: dict) -> None:
    from sklearn.ensemble import HistGradientBoostingClassifier
    Xa = np.hstack([data["X"], np.eye(3, dtype=np.float32)[data["A"]]])
    games = np.unique(data["G"])
    rng = np.random.default_rng(0)
    test = np.isin(data["G"], rng.choice(games, len(games) // 5, replace=False))  # hold out whole games
    models = {}
    for name in ("D", "K"):
        y = data[name]
        clf = HistGradientBoostingClassifier(max_iter=300, learning_rate=0.05, max_leaf_nodes=31)
        clf.fit(Xa[~test], y[~test])
        p = clf.predict_proba(Xa[test])[:, 1]
        base = y[~test].mean()
        ll = -np.mean(y[test] * np.log(p + 1e-9) + (1 - y[test]) * np.log(1 - p + 1e-9))
        ll0 = -np.mean(y[test] * np.log(base) + (1 - y[test]) * np.log(1 - base))
        print(f"P({'die' if name == 'D' else 'kill'}): base rate {base:.3f}, held-out log-loss {ll:.4f} vs constant {ll0:.4f}")
        models[name] = clf
    # Counterfactual: the same situations under each action.
    X0 = data["X"]
    ours = X0[:, FEATURES.index("ours")] == 1
    hp = X0[:, FEATURES.index("hp_frac")]
    e4 = X0[:, FEATURES.index("enemies4")]
    a4 = X0[:, FEATURES.index("allies4")] + 1
    preds = {a: {n: models[n].predict_proba(np.hstack([X0, np.tile(np.eye(3, dtype=np.float32)[i], (len(X0), 1))]))[:, 1]
                 for n in ("D", "K")} for i, a in enumerate(ACTIONS)}
    print("\nour samples by situation: P(die) / P(kill) if we approach | hold | retreat   (taken: approach/hold/retreat share)")
    for label, mask in [("1v1 hp>=50%", (e4 == 1) & (a4 == 1) & (hp >= .5)), ("1v1 hp<50%", (e4 == 1) & (a4 == 1) & (hp < .5)),
                        ("outnumbered", e4 > a4), ("even 2+", (e4 == a4) & (a4 >= 2)), ("ahead", a4 > e4)]:
        mk = mask & ours
        if mk.sum() < 30:
            continue
        cells = " | ".join(f"{preds[a]['D'][mk].mean():.2f}/{preds[a]['K'][mk].mean():.2f}" for a in ACTIONS)
        taken = np.bincount(data["A"][mk], minlength=3) / mk.sum()
        print(f"  {label:<13} n={mk.sum():>5}  {cells}   ({taken[0]:.2f}/{taken[1]:.2f}/{taken[2]:.2f})")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--ver", nargs="*", default=["14", "15", "16"])
    ap.add_argument("--out", default=str(pp.DIR.parent.parent / ".cache" / "fight.npz"))
    ap.add_argument("--fit", action="store_true")
    args = ap.parse_args()
    data = build(args.ver)
    np.savez_compressed(args.out, **data)
    print(f"{len(data['A'])} samples from {len(np.unique(data['G']))} games -> {args.out}; "
          f"actions approach/hold/retreat {np.bincount(data['A'], minlength=3).tolist()}, died {data['D'].mean():.3f}, kill {data['K'].mean():.3f}")
    if args.fit:
        fit(data)


if __name__ == "__main__":
    main()
