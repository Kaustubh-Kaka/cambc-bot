#!/usr/bin/env python3
"""Aggression map: where on a map the fights happen, from both teams' positions in platform replays, and whether a map-only
model predicts it on maps it has never seen (leave one map out). STRATEGY 8t.

Every champion-round of every platform game (units.json caches of tools/replay_units.py, both teams) is put in its own
team's frame (team B mirrored onto team A's side) and counted per cell: presence, contact (an enemy champion within 4),
champion deaths with an enemy within 5 (PvP deaths) and kills. Cell features a draft can compute: walking distance to our
and the enemy spawn over the spawn walk (front = (own - enemy) / walk, detour from the spawn-to-spawn path), nearest camp
group and its gems, gems within 6, nearest altar, open / wall / bush share within 3 and 6.

  ~/miniconda3/envs/battlecode/bin/python tools/aggro.py build [--jobs 6]     # -> matches/aggro/counts.npz
  ~/miniconda3/envs/battlecode/bin/python tools/aggro.py fit                  # leave-one-map-out: model vs front-only baseline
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
import map_features  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / "matches" / "aggro"
X, Y, HP, ALIVE = 0, 1, 2, 3
CONTACT, KILLR = 4, 5


def layouts() -> dict[str, dict]:
    cache = OUT / "layouts.json"
    if cache.exists():
        return json.loads(cache.read_text())
    files = sorted((ROOT / "maps").glob("*.map26a"))
    profs = map_features.profiles(files)
    d = {p["map"]: p for p in profs}
    for p, f in zip(profs, files):
        p["bytes_len"] = f.stat().st_size
    OUT.mkdir(parents=True, exist_ok=True)
    cache.write_text(json.dumps(d))
    return d


def mirror_xy(L: dict, x: np.ndarray, y: np.ndarray):
    W, H = L["W"], L["H"]
    if L["sym"] == 0:
        return W - 1 - x, y
    if L["sym"] == 1:
        return x, H - 1 - y
    return W - 1 - x, H - 1 - y


def one_game(args):
    d, L, mapbytes = args
    try:
        if mapbytes not in (Path(d) / "replay.repl26a").read_bytes()[:20000]:
            return None  # an older version of the map
        u = json.loads((Path(d) / "units.json").read_text())
    except Exception:
        return None
    st = np.array(u["state"], dtype=np.int32)  # champs x rounds x 11
    if st.ndim != 3 or st.shape[1] < 50:
        return None
    team = np.array([c["team"] for c in u["champs"]])
    W, H = L["W"], L["H"]
    pres = np.zeros((H, W)); cont = np.zeros((H, W)); death = np.zeros((H, W)); kill = np.zeros((H, W))
    x, y, alive = st[:, :, X], st[:, :, Y], st[:, :, ALIVE] > 0
    # own-frame coordinates
    fx, fy = x.copy(), y.copy()
    for k in range(len(team)):
        if team[k] == 1:
            fx[k], fy[k] = mirror_xy(L, x[k], y[k])
    ok = alive & (x >= 0) & (y >= 0) & (x < W) & (y < H)
    for k in range(len(team)):
        enemies = np.where(team != team[k])[0]
        dx = np.abs(x[enemies] - x[k][None, :])
        dy = np.abs(y[enemies] - y[k][None, :])
        dist = np.where(ok[enemies], np.maximum(dx, dy), 99).min(axis=0)
        m = ok[k]
        np.add.at(pres, (fy[k][m], fx[k][m]), 1)
        c = m & (dist <= CONTACT)
        np.add.at(cont, (fy[k][c], fx[k][c]), 1)
        # death: alive at r, dead at r+1, an enemy within 5 at r
        dies = np.zeros_like(m)
        dies[:-1] = m[:-1] & ~alive[k][1:]
        pv = dies & (dist <= KILLR)
        np.add.at(death, (fy[k][pv], fx[k][pv]), 1)
        # the kill credited to the nearest enemy's cell (in the enemy's own frame)
        for r in np.where(pv)[0]:
            e = enemies[np.argmin(np.where(ok[enemies, r], np.maximum(dx[:, r], dy[:, r]), 99))]
            kill[fy[e][r], fx[e][r]] += 1
    return pres, cont, death, kill


def cmd_build(a) -> None:
    Ls = layouts()
    maps = {}
    for m, L in Ls.items():
        maps[m] = (ROOT / "maps" / f"{m}.map26a").read_bytes()
    alias = {"rushbait_v2": "rushbait-v2"}
    jobs = []
    for meta in sorted((ROOT / "replays" / "platform").glob("*/meta.json")):
        d = meta.parent
        if not (d / "units.json").exists() or not (d / "replay.repl26a").exists():
            continue
        mm = json.loads(meta.read_text()).get("map")
        mm = alias.get(mm, mm)
        if mm not in Ls:
            continue
        jobs.append((str(d), Ls[mm], maps[mm]))
    print(f"{len(jobs)} games", flush=True)
    acc = {}
    ng = collections.Counter()
    with ProcessPoolExecutor(a.jobs) as ex:
        for (d, L, _), r in zip(jobs, ex.map(one_game, jobs, chunksize=8)):
            if r is None:
                continue
            m = L["map"]
            ng[m] += 1
            if m not in acc:
                acc[m] = [np.zeros_like(r[0]) for _ in range(4)]
            for i in range(4):
                acc[m][i] += r[i]
    OUT.mkdir(parents=True, exist_ok=True)
    np.savez_compressed(OUT / "counts.npz", **{f"{m}__{k}": acc[m][i] for m in acc for i, k in enumerate(("pres", "cont", "death", "kill"))})
    print("games per map:", dict(ng))


def box(a: np.ndarray, r: int) -> np.ndarray:
    p = np.pad(a, r)
    c = p.cumsum(0).cumsum(1)
    c = np.pad(c, ((1, 0), (1, 0)))
    n = 2 * r + 1
    return c[n:, n:] - c[:-n, n:] - c[n:, :-n] + c[:-n, :-n]


def cell_features(L: dict) -> tuple[np.ndarray, np.ndarray, list[str]]:
    W, H, rows = L["W"], L["H"], L["rows"]
    walk = np.array([[rows[yy][xx] not in "WH" and rows[yy][xx] != "A" for xx in range(W)] for yy in range(H)])
    wall = np.array([[rows[yy][xx] == "W" for xx in range(W)] for yy in range(H)], dtype=float)
    bush = np.array([[rows[yy][xx] == "B" for xx in range(W)] for yy in range(H)], dtype=float)
    x0, y0, x1, y1 = L["spawn"]
    sa = [(xx, yy) for xx in range(x0, x1 + 1) for yy in range(y0, y1 + 1)]
    sb = [map_features.mirror(L, xx, yy) for xx, yy in sa]
    da, db = map_features.bfs(L, sa), map_features.bfs(L, sb)
    D = max(1, min((da.get(t, 1 << 20) for t in sb), default=1))
    camps = set()
    for g in L["groups"]:
        for k, cx, cy in g["camps"]:
            camps.add((k, cx, cy, g["gem"] / max(1, g["n"])))
            mx, my = map_features.mirror(L, cx, cy)
            camps.add((k, mx, my, g["gem"] / max(1, g["n"])))
    camp_list = list(camps)
    altars = [tuple(t) for t in L["altars"]] + [map_features.mirror(L, *t) for t in L["altars"]]
    gem_grid = np.zeros((H, W))
    for k, cx, cy, gem in camp_list:
        gem_grid[cy, cx] += gem
    gem6 = box(gem_grid, 6)
    open3, open6 = box(walk.astype(float), 3) / 49.0, box(walk.astype(float), 6) / 169.0
    wall3, bush3 = box(wall, 3) / 49.0, box(bush, 3) / 49.0
    names = ["own", "enemy", "front", "detour", "camp_d", "camp_gem", "gem6", "altar_d", "open3", "open6", "wall3", "bush3",
             "walkD", "area", "team"]
    feats, cells = [], []
    for yy in range(H):
        for xx in range(W):
            if not walk[yy, xx] or (xx, yy) not in da or (xx, yy) not in db:
                continue
            a_, b_ = da[(xx, yy)], db[(xx, yy)]
            cd, cg = 99, 0.0
            for k, cx, cy, gem in camp_list:
                dd = max(abs(cx - xx), abs(cy - yy))
                if dd < cd:
                    cd, cg = dd, gem
            ad = min((max(abs(ax - xx), abs(ay - yy)) for ax, ay in altars), default=99)
            feats.append([a_ / D, b_ / D, (a_ - b_) / D, (a_ + b_ - D) / D, min(cd, 30), cg, gem6[yy, xx], min(ad, 40),
                          open3[yy, xx], open6[yy, xx], wall3[yy, xx], bush3[yy, xx], D, W * H, L["team"]])
            cells.append((yy, xx))
    return np.array(feats), np.array(cells), names


def wspearman(p, y, w):
    rp = np.argsort(np.argsort(p)).astype(float)
    ry = np.argsort(np.argsort(y)).astype(float)
    mp, my = np.average(rp, weights=w), np.average(ry, weights=w)
    cov = np.average((rp - mp) * (ry - my), weights=w)
    return cov / np.sqrt(np.average((rp - mp) ** 2, weights=w) * np.average((ry - my) ** 2, weights=w))


def cmd_fit(a) -> None:
    from sklearn.ensemble import HistGradientBoostingRegressor
    Ls = layouts()
    z = np.load(OUT / "counts.npz")
    maps = sorted({k.split("__")[0] for k in z.files})
    data = {}
    for m in maps:
        F, cells, names = cell_features(Ls[m])
        pres, cont, death, kill = (box(z[f"{m}__{k}"], a.smooth) for k in ("pres", "cont", "death", "kill"))
        P = pres[cells[:, 0], cells[:, 1]]
        keep = P >= a.min_pres
        data[m] = dict(F=F[keep], P=P[keep], cont=cont[cells[:, 0], cells[:, 1]][keep] / P[keep],
                       death=1000 * death[cells[:, 0], cells[:, 1]][keep] / P[keep],
                       kill=1000 * kill[cells[:, 0], cells[:, 1]][keep] / P[keep], share=P[keep] / P[keep].sum())
    print(f"{len(maps)} maps; cells kept (presence >= {a.min_pres} within radius {a.smooth}): " +
          ", ".join(f"{m} {len(data[m]['P'])}" for m in maps))
    for target in ("cont", "death", "kill"):
        print(f"\n== {target} rate per cell (weighted Spearman on the held-out map) ==")
        rows = []
        for m in maps:
            tr = [k for k in maps if k != m]
            Xtr = np.vstack([data[k]["F"] for k in tr])
            ytr = np.concatenate([data[k][target] for k in tr])
            wtr = np.concatenate([data[k]["P"] / data[k]["P"].sum() for k in tr])  # every map weighs the same
            g = HistGradientBoostingRegressor(max_iter=200, learning_rate=0.05, max_leaf_nodes=15, min_samples_leaf=40)
            g.fit(Xtr, ytr, sample_weight=wtr)
            te = data[m]
            p = g.predict(te["F"])
            s_model = wspearman(p, te[target], te["P"])
            s_front = wspearman(te["F"][:, 2], te[target], te["P"])        # nearer the enemy = more
            s_detour = wspearman(-np.abs(te["F"][:, 2]) - te["F"][:, 3], te[target], te["P"])  # middle of the main path
            rows.append((m, s_model, s_front, s_detour))
        for m, s1, s2, s3 in rows:
            print(f"  {m:12s} model {s1:+.2f}   front {s2:+.2f}   mid-path {s3:+.2f}")
        arr = np.array([r[1:] for r in rows])
        print(f"  {'mean':12s} model {arr[:, 0].mean():+.2f}   front {arr[:, 1].mean():+.2f}   mid-path {arr[:, 2].mean():+.2f}")
    # feature importance on all maps (permutation, contact target)
    from sklearn.inspection import permutation_importance
    Xall = np.vstack([data[k]["F"] for k in maps])
    yall = np.concatenate([data[k]["cont"] for k in maps])
    wall_ = np.concatenate([data[k]["P"] / data[k]["P"].sum() for k in maps])
    g = HistGradientBoostingRegressor(max_iter=200, learning_rate=0.05, max_leaf_nodes=15, min_samples_leaf=40).fit(Xall, yall, sample_weight=wall_)
    imp = permutation_importance(g, Xall, yall, sample_weight=wall_, n_repeats=3, random_state=0)
    print("\ncontact model, permutation importance:", ", ".join(f"{names[i]} {imp.importances_mean[i]:.3f}" for i in np.argsort(-imp.importances_mean)))


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("build")
    p.add_argument("--jobs", type=int, default=6)
    p = sub.add_parser("fit")
    p.add_argument("--smooth", type=int, default=2)
    p.add_argument("--min-pres", type=float, default=200)
    a = ap.parse_args()
    {"build": cmd_build, "fit": cmd_fit}[a.cmd](a)


if __name__ == "__main__":
    main()
