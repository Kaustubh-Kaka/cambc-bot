#!/usr/bin/env python3
"""Learn the encounter-level leave/stay rule (cfg::Params leave_mode / leave_w) from logged games.

1. data: bots/dev-lx<seed> = main-bot with leave_mode=2 (leave with probability leave_explore at each
   decision point, deterministic per seed) play the opponents on all maps; every `ctx` line becomes a row:
   features f1..f11, action a, and outcomes over the next --window rounds for that champion
   (gems picked up, death, gems lost on death).
2. fit: ridge regression of reward R = gained - died * (bag lost + --death-cost) on [f, a*f]. Because a
   was random, the a*f coefficients estimate the gain of leaving given f: leave iff w . f > 0.
   Prints held-out (by game) checks and writes a params snippet with p.leave_w[i].

  python3 tools/leave_fit.py data --tag lx1 --seeds 0 1 2 3
  python3 tools/leave_fit.py fit --tag lx1 [--death-cost 20 --window 25 --ridge 1]
"""
from __future__ import annotations

import argparse
import csv
import random
import shutil
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness  # noqa: E402

ROOT = harness.ROOT
OUT = ROOT / "matches" / "leave"
NF = 12  # features incl. bias; order = Bot::leave_features in bot.cpp
OPPS = ["opp-meta1", "opp-meta2", "opp-hunter", "opp-locker", "main-v4", "main-v5", "main-v7", "opp-k2", "opp-c3"]


def kv(s: str) -> dict:
    return {k: int(v) for k, v in (p.split("=", 1) for p in s.split() if "=" in p) if v.lstrip("-").isdigit()}


def rows_from(lines: list[str], window: int, game: str) -> list[dict]:
    ev = []
    for ln in lines:
        p = ln.split("|", 4)
        if len(p) >= 4 and p[0] == "T" and p[1].isdigit():
            ev.append((int(p[1]), p[2], p[3], kv(p[4]) if len(p) > 4 else {}))
    by_champ: dict[str, list] = {}
    for e in ev:
        by_champ.setdefault(e[1], []).append(e)
    rows = []
    for champ, es in by_champ.items():
        for i, (r, _, name, d) in enumerate(es):
            if name != "ctx":
                continue
            gained = died = lost = 0
            for r2, _, n2, d2 in es[i + 1:]:
                if r2 > r + window:
                    break
                if n2 == "gain":
                    gained += d2.get("gems", 0)
                elif n2 == "death" and not died:
                    died, lost = 1, d2.get("gems", 0)
            rows.append({"game": game, "champ": champ, "round": r, "a": d["a"], "bag": d.get("bag", 0),
                         **{f"f{k}": d.get(f"f{k}", 0) / 1000 for k in range(1, NF)},
                         "gained": gained, "died": died, "lost": lost})
    return rows


def cmd_data(a) -> None:
    out = OUT / a.tag
    out.mkdir(parents=True, exist_ok=True)
    bots = []
    for seed in a.seeds:
        name = f"dev-lx{seed}"
        dst = ROOT / "bots" / name
        shutil.rmtree(dst, ignore_errors=True)
        shutil.copytree(ROOT / "bots" / "main-bot", dst, ignore=shutil.ignore_patterns(".cambc", "build"))
        pg = dst / "src" / "params_gen.hpp"
        pg.write_text(pg.read_text().replace("    return p;", f"    p.leave_mode = 2;\n    p.leave_seed = {seed};\n"
                                             f"    p.leave_explore = {a.explore}f;\n    return p;"))
        harness.build(name)
        bots.append(name)
    for o in dict.fromkeys(a.opps):
        harness.build(o)
    maps = sorted(p.stem for p in (ROOT / "maps").glob("*.map26a"))
    tasks = [(b, o, harness.Game(m, s, 0, out / "games" / f"{b}-{o}-{m}-s{s}"))
             for b in bots for o in a.opps for m in maps for s in (0, 1)]

    def run(t):
        b, o, g = t
        harness.play(g, b, o, None, None, 300, False)
        rep = next(g.outdir.glob("*.repl26a"), None)
        if not g.ok or rep is None:
            return []
        rows = rows_from(harness.read_stdout(rep, "ab"[g.side]), a.window, g.outdir.name)
        for r in rows:
            r["win"] = int(g.outcome == "win")
        return rows

    with ThreadPoolExecutor(max_workers=a.jobs) as pool:
        allrows = [r for rs in pool.map(run, tasks) for r in rs]
    with open(out / "rows.csv", "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=list(allrows[0]))
        w.writeheader()
        w.writerows(allrows)
    print(f"{len(tasks)} games, {len(allrows)} decisions -> {out / 'rows.csv'}")


def solve(A: list[list[float]], b: list[float]) -> list[float]:
    n = len(b)
    M = [row[:] + [b[i]] for i, row in enumerate(A)]
    for c in range(n):
        piv = max(range(c, n), key=lambda r: abs(M[r][c]))
        M[c], M[piv] = M[piv], M[c]
        for r in range(n):
            if r != c and M[c][c] != 0:
                k = M[r][c] / M[c][c]
                M[r] = [x - k * y for x, y in zip(M[r], M[c])]
    return [M[i][n] / M[i][i] if M[i][i] else 0.0 for i in range(n)]


def design(r: dict) -> list[float]:
    f = [1.0] + [r[f"f{k}"] for k in range(1, NF)]
    return f + [r["a"] * x for x in f]


def reward(r: dict, death_cost: float) -> float:
    return r["gained"] - r["died"] * (r["lost"] + death_cost)


def ridge(rows: list[dict], death_cost: float, lam: float) -> list[float]:
    n = 2 * NF
    A = [[0.0] * n for _ in range(n)]
    b = [0.0] * n
    for r in rows:
        x, y = design(r), reward(r, death_cost)
        for i in range(n):
            b[i] += x[i] * y
            xi = x[i]
            Ai = A[i]
            for j in range(n):
                Ai[j] += xi * x[j]
    for i in range(1, n):
        A[i][i] += lam * len(rows) / 1000
    return solve(A, b)


def cmd_fit(a) -> None:
    rows = []
    for tag in a.tag.split("+"):
        with open(OUT / tag / "rows.csv") as fh:
            for r in csv.DictReader(fh):
                rows.append({k: (v if k in ("game", "champ") else float(v)) for k, v in r.items()})
    print(f"{len(rows)} decisions, leave rate {sum(r['a'] for r in rows) / len(rows):.2f}")
    for act in (0, 1):
        rs = [r for r in rows if r["a"] == act]
        print(f"  a={act}: n={len(rs)} mean R={sum(reward(r, a.death_cost) for r in rs) / len(rs):+.2f} "
              f"death {sum(r['died'] for r in rs) / len(rs):.3f} gained {sum(r['gained'] for r in rs) / len(rs):.2f}")
    # Held-out check, split by game: on test rows, compare mean reward where the logged random action
    # agreed with the learned policy vs disagreed (unbiased because the logged action was a coin flip).
    games = sorted({r["game"] for r in rows})
    random.Random(0).shuffle(games)
    folds = 5
    agree = {0: [], 1: []}
    for k in range(folds):
        test = set(games[k::folds])
        w = ridge([r for r in rows if r["game"] not in test], a.death_cost, a.ridge)[NF:]
        for r in rows:
            if r["game"] in test:
                pol = int(sum(wi * xi for wi, xi in zip(w, design(r)[:NF])) > 0)
                agree[int(pol == r["a"])].append((pol, reward(r, a.death_cost)))
    for k, name in ((1, "agree"), (0, "disagree")):
        v = agree[k]
        print(f"  CV {name:<8} n={len(v)} mean R={sum(x[1] for x in v) / max(len(v), 1):+.3f} "
              f"policy leave rate {sum(x[0] for x in v) / max(len(v), 1):.2f}")
    w = ridge(rows, a.death_cost, a.ridge)
    names = ["bias", "hp_frac", "str_share", "enemies", "allies", "nearest/r", "bag/20", "engaged",
             "round/1k", "ttd/10", "ttk/10", "spawn/20"]
    print("leave advantage weights (a*f):")
    for nm, x in zip(names, w[NF:]):
        print(f"  {nm:<10} {x:+.3f}")
    snippet = "".join(f"    p.leave_w[{i}] = {x:.4f}f;\n" for i, x in enumerate(w[NF:]))
    (OUT / a.tag.replace("+", "_")).mkdir(parents=True, exist_ok=True)
    path = OUT / a.tag.replace("+", "_") / f"leave_w_dc{a.death_cost:g}.txt"
    path.write_text("    p.leave_mode = 1;\n" + snippet)
    print(f"-> {path}")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    d = sub.add_parser("data")
    d.add_argument("--tag", required=True)
    d.add_argument("--seeds", type=int, nargs="+", default=[0, 1, 2, 3])
    d.add_argument("--opps", nargs="+", default=OPPS)
    d.add_argument("--explore", type=float, default=0.5)
    d.add_argument("--window", type=int, default=25)
    d.add_argument("--jobs", type=int, default=8)
    f = sub.add_parser("fit")
    f.add_argument("--tag", required=True, help="data tag(s), merge with +")
    f.add_argument("--death-cost", type=float, default=20.0, help="gems-equivalent cost of a death beyond the bag")
    f.add_argument("--ridge", type=float, default=1.0)
    a = ap.parse_args()
    cmd_data(a) if a.cmd == "data" else cmd_fit(a)


if __name__ == "__main__":
    main()
