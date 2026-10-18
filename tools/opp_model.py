#!/usr/bin/env python3
"""Opponent model for the fight simulator (STRATEGY 8o, v33 line): how the top teams' champions respond in contact
(approach / hold / retreat over the next round), learned from platform replays and compared with the hand rule in
bots/hybrid2/src/fight.cpp `sim::plan_of` (wounded < 35% retreat; press when their local strength >= 0.8 x ours, else
hold).

  ~/miniconda3/envs/battlecode/bin/python tools/opp_model.py [--teams top] [--min-ver 30] [--depth 3] [--export]
  ~/miniconda3/envs/battlecode/bin/python tools/opp_model.py --local matches/vs-opp-larp23/hybrid-v33 .. --export   # a local opponent

Samples: every round, every living champion of a modelled team with an enemy champion within 6 tiles. Features are
the ones the simulator has (its distance matrix and unit records): own health share, melee, nearest enemy distance,
bodies and strength (health x base damage per turn) on each side within 5, the weakest enemy's health share, carried
gems, whether it lost health last round. The label is the intent of its next step (as tools/fight_data.py: distance to
where the enemies stood). Whole games are held out. --export prints the fitted tree as C++ for sim::plan_of.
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
ACTIONS = ["approach", "hold", "retreat"]
MELEE = {"ryth", "vendetta", "issac", "marcella", "ren", "varg"}
DPT = {"ryth": 68.8, "vesper_vale": 50.6, "vendetta": 78.8, "cassi": 60.0, "issac": 35.0, "stellar": 77.5, "prism": 60.0,
       "marcella": 63.1, "willow": 50.6, "ren": 55.6, "varg": 56.3, "tavi": 66.9}
TOP = {"Intercontinental Fish", "Mite", "procless", "Nyxius", "new team(4)", "Sneaky Bush Campers",
       "Univardisty of Shingtonwash", "Boost", "Nyx", "Tartarus", "AlphaSlop"}
FEATURES = ["hp_frac", "melee", "nearest", "own5", "foe5", "ratio5", "foe_min_frac", "gems", "hit", "ratio_all"]
CONTACT = 6


def cheb(a, b) -> int:
    return max(abs(a[X] - b[X]), abs(a[Y] - b[Y]))


def game_samples(u: dict, sides: list[int]):
    st, ch = u["state"], u["champs"]
    T, n = len(u["rounds"]), len(ch)
    maxhp = [max(s[HP] for s in st[k]) or 1.0 for k in range(n)]
    dpt = [DPT.get(c["type"], 60.0) for c in ch]
    for r in range(1, T - 1):
        for k in range(n):
            if ch[k]["team"] not in sides:
                continue
            s = st[k][r]
            if not s[ALIVE]:
                continue
            team = ch[k]["team"]
            foes = [j for j in range(n) if ch[j]["team"] != team and st[j][r][ALIVE] and cheb(s, st[j][r]) <= CONTACT]
            if not foes:
                continue
            near = min(cheb(s, st[j][r]) for j in foes)
            nxt = st[k][r + 1]
            if not nxt[ALIVE] or (nxt[X], nxt[Y]) == (s[X], s[Y]):
                act = 1
            else:
                d1 = min(cheb(nxt, st[j][r]) for j in foes)
                act = 0 if d1 < near else 2 if d1 > near else 1
            own5 = [j for j in range(n) if ch[j]["team"] == team and st[j][r][ALIVE] and cheb(s, st[j][r]) <= 5]
            foe5 = [j for j in foes if cheb(s, st[j][r]) <= 5]
            # the simulator's set: every body within 8 of k (its press rule compares the two sides over the whole set)
            own8 = [j for j in range(n) if ch[j]["team"] == team and st[j][r][ALIVE] and cheb(s, st[j][r]) <= 8]
            foe8 = [j for j in range(n) if ch[j]["team"] != team and st[j][r][ALIVE] and cheb(s, st[j][r]) <= 8]
            sw = lambda js: sum(st[j][r][HP] * dpt[j] for j in js)  # noqa: E731
            f = [s[HP] / maxhp[k], float(ch[k]["type"] in MELEE), near, len(own5), len(foe5),
                 sw(own5) / max(1.0, sw(foe5)) if foe5 else 4.0,
                 min(st[j][r][HP] / maxhp[j] for j in foes), s[GEMS] / 100, float(st[k][r - 1][HP] > s[HP] + 1),
                 sw(own8) / max(1.0, sw(foe8))]
            yield f, act


def build(teams: set[str], min_ver: int, ours_only: bool = False, max_ver: int = 999) -> dict:
    """ours_only: model our own champions (games of our versions min_ver..max_ver) instead of the listed teams."""
    Xs, A, G = [], [], []
    for gi, d in enumerate(sorted(pp.DIR.iterdir())):
        mf, uf = d / "meta.json", d / "units.json"
        if not mf.exists() or not uf.exists():
            continue
        m = json.loads(mf.read_text())
        side_of = {t["name"]: "ab".index(t["side"]) for t in m["teams"]}
        ours = m.get("side")
        if ours:
            try:
                if int(m.get("ver") or 0) < min_ver:
                    continue
            except ValueError:
                continue
        if ours_only:
            if not ours:
                continue
            try:
                if int(m.get("ver") or 0) > max_ver:
                    continue
            except ValueError:
                continue
            sides = ["ab".index(ours)]
        else:
            sides = [i for name, i in side_of.items() if name in teams and (not ours or i != "ab".index(ours))]
        if not sides:
            continue
        u = json.loads(uf.read_text())
        for f, a in game_samples(u, sides):
            Xs.append(f); A.append(a); G.append(gi)
    return {"X": np.array(Xs, np.float32), "A": np.array(A, np.int8), "G": np.array(G, np.int32)}


def build_local(dirs: list[str]) -> dict:
    """Local games (farm_speed result dirs matches/vs-<opp>/<bot>): the opponent's champions are modelled (the replay
    file is named '<A>-vs-<B>-<ts>.repl26a')."""
    import replay_units as ru
    reps, opp_side = [], {}
    for dr in dirs:
        opp = Path(dr).parent.name[3:]  # vs-<opp>
        for f in sorted(Path(dr).glob("*/*.repl26a")):
            reps.append(f)
            opp_side[f] = 0 if f.name.startswith(opp + "-vs-") else 1
    units = ru.decode_units(reps, jobs=8)
    Xs, A, G = [], [], []
    for gi, f in enumerate(reps):
        for x, a in game_samples(units[f], [opp_side[f]]):
            Xs.append(x); A.append(a); G.append(gi)
    return {"X": np.array(Xs, np.float32), "A": np.array(A, np.int8), "G": np.array(G, np.int32)}


def hand_rule(Xm: np.ndarray) -> np.ndarray:
    """sim::plan_of for an enemy unit: wounded (< 35%) retreat; press (approach) when their side's strength over the
    simulated set is >= 0.8 x ours; else hold."""
    hp, ratio = Xm[:, FEATURES.index("hp_frac")], Xm[:, FEATURES.index("ratio_all")]
    return np.where(hp < 0.35, 2, np.where(ratio >= 0.8, 0, 1))


def report(name: str, y: np.ndarray, p: np.ndarray) -> None:
    acc = (y == p).mean()
    cm = np.zeros((3, 3), int)
    np.add.at(cm, (y, p), 1)
    rec = " ".join(f"{ACTIONS[i][:4]} {cm[i, i] / max(1, cm[i].sum()):.2f}" for i in range(3))
    print(f"  {name:<22} accuracy {acc:.3f}   recall: {rec}")


def to_cpp(tree, names: list[str]) -> str:
    t = tree.tree_
    out = []

    def rec(node: int, ind: str) -> None:
        if t.children_left[node] == -1:
            out.append(f"{ind}return {ACTIONS[int(np.argmax(t.value[node]))]};  // {np.round(t.value[node][0] / t.value[node][0].sum(), 2).tolist()}")
            return
        out.append(f"{ind}if ({names[t.feature[node]]} <= {t.threshold[node]:.3f}f) {{")
        rec(t.children_left[node], ind + "    ")
        out.append(f"{ind}}} else {{")
        rec(t.children_right[node], ind + "    ")
        out.append(f"{ind}}}")

    rec(0, "    ")
    return "\n".join(out)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--teams", nargs="*", default=["top"], help="team names, or 'top' (the ladder's top 10 of 2026-10-18)")
    ap.add_argument("--min-ver", type=int, default=30, help="games against us: only our versions >= this")
    ap.add_argument("--depth", type=int, default=3)
    ap.add_argument("--export", action="store_true")
    ap.add_argument("--local", nargs="*", help="local result dirs (matches/vs-<opp>/<bot>) instead of platform games")
    ap.add_argument("--ours", action="store_true", help="model our own champions (versions --min-ver..--max-ver): the simulator's allies")
    ap.add_argument("--max-ver", type=int, default=999)
    a = ap.parse_args()
    teams = TOP if a.teams == ["top"] else set(a.teams)
    data = build_local(a.local) if a.local else build(teams, a.min_ver, a.ours, a.max_ver)
    Xm, y, g = data["X"], data["A"], data["G"]
    games = np.unique(g)
    print(f"{len(y)} samples from {len(games)} games; approach/hold/retreat {np.round(np.bincount(y, minlength=3) / len(y), 3).tolist()}")
    rng = np.random.default_rng(0)
    test = np.isin(g, rng.choice(games, len(games) // 4, replace=False))
    from sklearn.ensemble import HistGradientBoostingClassifier
    from sklearn.tree import DecisionTreeClassifier
    print("held-out games:")
    report("always hold", y[test], np.ones(test.sum(), int))
    report("hand rule (plan_of)", y[test], hand_rule(Xm[test]))
    trees = {}
    for depth in sorted({2, 3, 4, a.depth}):
        dt = DecisionTreeClassifier(max_depth=depth, min_samples_leaf=200, random_state=0).fit(Xm[~test], y[~test])
        report(f"tree depth {depth}", y[test], dt.predict(Xm[test]))
        trees[depth] = dt
    hgb = HistGradientBoostingClassifier(max_iter=300, learning_rate=0.05).fit(Xm[~test], y[~test])
    report("gradient boosting", y[test], hgb.predict(Xm[test]))
    # where the hand rule goes wrong: action shares by its prediction
    hr = hand_rule(Xm)
    print("\nobserved actions when the hand rule says (approach / hold / retreat shares):")
    for i, an in enumerate(ACTIONS):
        mk = hr == i
        if mk.sum():
            print(f"  {an:<9} n={mk.sum():>6}  {np.round(np.bincount(y[mk], minlength=3) / mk.sum(), 2).tolist()}")
    print("\nby situation (approach / hold / retreat shares):")
    hp, near, ratio = Xm[:, 0], Xm[:, 2], Xm[:, FEATURES.index("ratio5")]
    for label, mk in [("hp < 35%", hp < 0.35), ("hp >= 35%, ratio5 < 0.8", (hp >= .35) & (ratio < .8)),
                      ("hp >= 35%, ratio5 0.8-1.25", (hp >= .35) & (ratio >= .8) & (ratio < 1.25)),
                      ("hp >= 35%, ratio5 >= 1.25", (hp >= .35) & (ratio >= 1.25)),
                      ("nearest <= 2", near <= 2), ("nearest 3-4", (near >= 3) & (near <= 4)), ("nearest 5-6", near >= 5)]:
        if mk.sum():
            print(f"  {label:<28} n={mk.sum():>6}  {np.round(np.bincount(y[mk], minlength=3) / mk.sum(), 2).tolist()}")
    if a.export:
        dt = trees[a.depth]
        print(f"\n// opp_model.py tree depth {a.depth} ({len(y)} samples)\n" + to_cpp(dt, FEATURES))


if __name__ == "__main__":
    main()
