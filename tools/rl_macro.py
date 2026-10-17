#!/usr/bin/env python3
"""Offline RL for the macro decision outside fights: keep farming, go home (recall or walk), or go bank now. Learned
from platform replays of BOTH teams, compared across model families on held-out games, with an off-policy estimate
of what each policy would gain over the play in the data.

  ~/miniconda3/envs/battlecode/bin/python tools/rl_macro.py build                  # -> .cache/rl_macro.npz
  ~/miniconda3/envs/battlecode/bin/python tools/rl_macro.py train --models ridge gbm tree mlp ens [--save]
  ~/miniconda3/envs/battlecode/bin/python tools/rl_macro.py distill --q gbm --support 0.1   # policy -> small MLP classifier
  ~/miniconda3/envs/battlecode/bin/python tools/rl_macro.py export [--bot main-bot]  # distilled policy -> rl_macro_gen.hpp

Q models are trained per action; the greedy policy is batch-constrained (BCQ: an action is allowed only where the
behaviour model of all teams gives it probability >= support), otherwise every model extrapolates "go home" into states
nobody recalls in. train needs sklearn, distill/export torch: run them in separate processes (macOS OpenMP deadlock).

Sample: every 3rd round, every living champion that is not channelling, not on its spawn and has no enemy champion
within 4 (those are fight states: tools/rl_fight.py). Action = intent over the next rounds: HOME if a recall starts
within 2 rounds; BANK if a tribute starts about as fast as the path to an altar allows; FARM otherwise. Samples that
walk onto their spawn soon are dropped (walking home and passing the spawn on the way to a camp look alike: the first
version labelled them HOME and every model then wanted to go home in most states). Return over HORIZON rounds: gems this champion tributed +
LAMBDA * the bag it still carries at the end (0 if dead) - its bag now; plus P(died). Inputs are things the bot
reads each turn (path distances to its spawn / an altar, team scores, champions within 8), so models export to C++.
Map layouts come from tools/map_layout.js (cached in .cache/map_layout.json).
"""
from __future__ import annotations

import argparse
import json
import subprocess
import sys
from collections import deque
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import platform_pull as pp  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
DATA = ROOT / ".cache" / "rl_macro.npz"
LAYOUT = ROOT / ".cache" / "map_layout.json"
X_, Y_, HP, ALIVE, GEMS, GOLD, CH = range(7)
TYPES = ["ryth", "vesper_vale", "vendetta", "cassi", "issac", "stellar", "prism", "marcella", "willow", "ren", "varg", "tavi"]
ACTIONS = ["farm", "home", "bank"]
HORIZON, LAMBDA, STRIDE, SLACK = 80, 0.9, 3, 3
FEATS = TYPES + ["hp", "maxhp", "bag", "gold", "dspawn", "daltar", "round", "score_us", "score_them", "ours",
                 "e8", "ehp8", "enear", "ebag8", "a8", "dead_mates"]


def cheb(a, b) -> int:
    return max(abs(a[X_] - b[X_]), abs(a[Y_] - b[Y_]))


# ------------------------------------------------------------------------------------------------ map layouts
def layouts() -> dict:
    if LAYOUT.exists():
        return json.loads(LAYOUT.read_text())
    wasm = sorted((ROOT / ".cache").glob("engine-*.wasm"))[-1]
    out = subprocess.run(["node", str(ROOT / "tools" / "map_layout.js"), str(wasm)] + [str(p) for p in sorted((ROOT / "maps").glob("*.map26a"))],
                         capture_output=True, text=True, check=True).stdout
    lay = {}
    for ln in out.splitlines():
        r = json.loads(ln)
        lay[r["map"]] = r
    LAYOUT.write_text(json.dumps(lay))
    return lay


def bfs(W: int, H: int, blocked: np.ndarray, roots: list[int]) -> np.ndarray:
    """8-neighbour path distance (the engine's distance_field), 255 = unreachable."""
    d = np.full(W * H, 255, np.int32)
    q = deque()
    for i in roots:
        if not blocked[i] and d[i] == 255:
            d[i] = 0
            q.append(i)
    while q:
        i = q.popleft()
        x, y = i % W, i // W
        for dx in (-1, 0, 1):
            for dy in (-1, 0, 1):
                nx, ny = x + dx, y + dy
                if (dx or dy) and 0 <= nx < W and 0 <= ny < H:
                    j = ny * W + nx
                    if not blocked[j] and d[j] == 255:
                        d[j] = d[i] + 1
                        q.append(j)
    return d


def fields(lay: dict, starts: dict[int, list]) -> dict:
    """Per team: spawn tiles, path distance to its spawn and to any tile in tribute range (1) of an altar, walls as the bot
    sees them (walls, holes, altars, the enemy spawn). Team B's spawn is the mirror of A's that holds its start tiles."""
    W, H = lay["W"], lay["H"]
    x0, y0, x1, y1 = lay["spawnA"]
    rect = {(x, y) for x in range(x0, x1 + 1) for y in range(y0, y1 + 1)}
    mirrors = [{(W - 1 - x, H - 1 - y) for x, y in rect}, {(W - 1 - x, y) for x, y in rect}, {(x, H - 1 - y) for x, y in rect}]
    spawn = {0: rect if all(tuple(p) in rect for p in starts[0]) else None}
    other = next((m for m in mirrors if all(tuple(p) in m for p in starts[1])), mirrors[0])
    if spawn[0] is None:  # side a started in the mirrored rectangle (should not happen)
        spawn = {0: next((m for m in [rect] + mirrors if all(tuple(p) in m for p in starts[0])), rect)}
    spawn[1] = other if spawn[0] == rect else rect
    base = np.zeros(W * H, bool)
    for i in lay["walls"] + lay["holes"]:
        base[i] = True
    for x, y in lay["altars"]:
        base[y * W + x] = True
    out = {}
    for t in (0, 1):
        blocked = base.copy()
        for x, y in spawn[1 - t]:
            blocked[y * W + x] = True
        roots = [(y + dy) * W + x + dx for x, y in lay["altars"] for dx in (-1, 0, 1) for dy in (-1, 0, 1)
                 if 0 <= x + dx < W and 0 <= y + dy < H]
        out[t] = {"spawn": {y * W + x for x, y in spawn[t]}, "dspawn": bfs(W, H, blocked, [y * W + x for x, y in spawn[t]]),
                  "daltar": bfs(W, H, blocked, roots)}
    return out


# ------------------------------------------------------------------------------------------------ samples
def tributes(rows: list) -> list[tuple[int, int]]:
    """(round index the channel started, gems) for every tribute that landed: the channel ends alive with an empty bag."""
    out, start = [], None
    for r in range(1, len(rows)):
        if rows[r][CH] == 2 and rows[r - 1][CH] != 2:
            start = r
        if start is not None and rows[r][CH] != 2:
            if rows[r][ALIVE] and rows[r][GEMS] == 0 and rows[start][GEMS] > 0:
                out.append((start, rows[start][GEMS]))
            start = None
    return out


def game(u: dict, us: int, lay: dict):
    st, ch = u["state"], u["champs"]
    T, n, W = len(u["rounds"]), len(ch), lay["W"]
    team = [c["team"] for c in ch]
    fl = fields(lay, {t: [st[k][0][:2] for k in range(n) if team[k] == t] for t in (0, 1)})
    mh = []
    for k in range(n):
        row, cur, ev = [], max(st[k][0][HP], 1), sorted((r_, inv.get("max_hp", 0)) for r_, inv in u["items"][k])
        j = 0
        for r in range(T):
            while j < len(ev) and ev[j][0] <= u["rounds"][r]:
                cur = ev[j][1] or cur; j += 1
            row.append(float(max(cur, 1)))
        mh.append(row)
    trib = [tributes(st[k]) for k in range(n)]
    sub = u["sub"]
    for k in range(n):
        t, rows, f = team[k], st[k], fl[team[k]]
        recall_start = [r for r in range(1, T) if rows[r][CH] == 1 and rows[r - 1][CH] != 1]
        for r in range(1, T - 1, STRIDE):
            s = rows[r]
            pos = s[Y_] * W + s[X_]
            if not s[ALIVE] or s[CH] or pos in f["spawn"]:
                continue
            if any(team[j] != t and st[j][r][ALIVE] and cheb(s, st[j][r]) <= 4 for j in range(n)):
                continue
            ds, da = int(f["dspawn"][pos]), int(f["daltar"][pos])
            act = 0
            if any(r < q <= r + 2 for q in recall_start):
                act = 1
            else:
                tb = next((q for q, _ in trib[k] if q > r), None)
                if s[GEMS] > 0 and tb is not None and tb - r <= da + SLACK:
                    act = 2
                elif any(rows[q][Y_] * W + rows[q][X_] in f["spawn"] for q in range(r + 1, min(T, r + ds + SLACK + 1))):
                    continue  # walked onto the spawn: going home, or passing it on the way to a camp (ambiguous: dropped)
            end = min(T - 1, r + HORIZON)
            banked = sum(g for q, g in trib[k] if r < q <= end)
            died = any(not rows[q][ALIVE] for q in range(r + 1, end + 1))
            G = banked + LAMBDA * (rows[end][GEMS] if rows[end][ALIVE] else 0) - s[GEMS]
            foes = [j for j in range(n) if team[j] != t and st[j][r][ALIVE] and cheb(s, st[j][r]) <= 8]
            mates = [j for j in range(n) if j != k and team[j] == t and st[j][r][ALIVE] and cheb(s, st[j][r]) <= 8]
            x = [0.0] * len(TYPES)
            if ch[k]["type"] in TYPES:
                x[TYPES.index(ch[k]["type"])] = 1.0
            x += [s[HP] / mh[k][r], mh[k][r] / 1000, s[GEMS] / 100, s[GOLD] / 100, min(ds, 60) / 30, min(da, 60) / 30,
                  u["rounds"][r] / 1000, sub[r][t] / 1000, sub[r][1 - t] / 1000, float(t == us),
                  len(foes), sum(st[j][r][HP] for j in foes) / 1000,
                  min((cheb(s, st[j][r]) for j in foes), default=9) / 8, sum(st[j][r][GEMS] for j in foes) / 100,
                  len(mates), sum(1 for j in range(n) if team[j] == t and not st[j][r][ALIVE])]
            yield x, act, G, died


def one(d: Path):
    m = json.loads((d / "meta.json").read_text())
    u = json.loads((d / "units.json").read_text())
    lay = layouts().get(m["map"].replace("_", "-"))
    if lay is None:
        return []
    return list(game(u, "ab".index(m["side"]), lay))


def build(args) -> None:
    layouts()
    dirs = [d for d in sorted(pp.DIR.iterdir()) if (d / "units.json").exists() and (d / "meta.json").exists()
            and json.loads((d / "meta.json").read_text()).get("side")]
    X, A, G, D, GI = [], [], [], [], []
    with ProcessPoolExecutor(8) as ex:
        for gi, rows in enumerate(ex.map(one, dirs, chunksize=4)):
            for x, a, g, died in rows:
                X.append(x); A.append(a); G.append(g); D.append(died); GI.append(gi)
    A = np.array(A, np.int64)
    np.savez_compressed(DATA, X=np.array(X, np.float32), A=A, G=np.array(G, np.float32), D=np.array(D, np.float32), GI=np.array(GI))
    ours = np.array(X)[:, FEATS.index("ours")] == 1
    print(f"{len(A)} samples from {len(set(GI))} games -> {DATA}")
    for name, m in (("all", np.ones(len(A), bool)), ("ours", ours), ("theirs", ~ours)):
        print(f"  {name:<6} farm/home/bank {np.bincount(A[m], minlength=3) / m.sum()}, mean return "
              + ", ".join(f"{ACTIONS[a]} {np.mean(np.array(G)[m & (A == a)]):+.1f}" for a in range(3)))


# ------------------------------------------------------------------------------------------------ models
def load():
    z = np.load(DATA)
    return {k: z[k] for k in z.files}


def split(GI: np.ndarray, seed: int = 0):
    games = np.unique(GI)
    rng = np.random.default_rng(seed)
    test = np.isin(GI, rng.choice(games, len(games) // 5, replace=False))
    return ~test, test


def fit_ridge(X, A, G, D, tr):
    from sklearn.linear_model import Ridge
    Q = np.zeros((len(X), 3), np.float32)
    for a in range(3):
        m = tr & (A == a)
        Q[:, a] = Ridge(alpha=1.0).fit(X[m], G[m]).predict(X)
    return Q, None


def fit_gbm(X, A, G, D, tr, monotone: bool = False):
    from sklearn.ensemble import HistGradientBoostingRegressor
    Q = np.zeros((len(X), 3), np.float32)
    cst = None
    if monotone:  # more HP -> never worse; a longer way home -> never better
        cst = [0] * X.shape[1]
        cst[FEATS.index("hp")] = 1
    for a in range(3):
        m = tr & (A == a)
        reg = HistGradientBoostingRegressor(max_iter=300, learning_rate=0.05, max_leaf_nodes=31, min_samples_leaf=100,
                                            monotonic_cst=cst)
        Q[:, a] = reg.fit(X[m], G[m]).predict(X)
    return Q, None


def fit_tree(X, A, G, D, tr, depth: int = 4):
    from sklearn.tree import DecisionTreeRegressor
    Q = np.zeros((len(X), 3), np.float32)
    trees = []
    for a in range(3):
        m = tr & (A == a)
        t = DecisionTreeRegressor(max_depth=depth, min_samples_leaf=500).fit(X[m], G[m])
        Q[:, a] = t.predict(X)
        trees.append(t)
    return Q, trees


def fit_mlp(X, A, G, D, tr, hidden: int = 32, seed: int = 0, epochs: int = 12):
    """Shared trunk -> per action (return, P(die) logit); loss only on the action taken."""
    import torch
    import torch.nn as nn
    torch.manual_seed(seed)
    mu, sd = X[tr].mean(0), X[tr].std(0) + 1e-6
    Xt = torch.tensor((X - mu) / sd)
    At, Gt, Dt = torch.tensor(A), torch.tensor(G / 10), torch.tensor(D)
    net = nn.Sequential(nn.Linear(X.shape[1], hidden), nn.ReLU(), nn.Linear(hidden, hidden), nn.ReLU(), nn.Linear(hidden, 6))
    opt = torch.optim.AdamW(net.parameters(), lr=2e-3, weight_decay=1e-4)
    tri = np.flatnonzero(tr)
    for ep in range(epochs):
        np.random.default_rng(seed * 100 + ep).shuffle(tri)
        for b in range(0, len(tri), 1024):
            i = torch.tensor(tri[b:b + 1024])
            o = net(Xt[i]).view(-1, 3, 2)[torch.arange(len(i)), At[i]]
            loss = torch.nn.functional.huber_loss(o[:, 0], Gt[i], delta=3.0) + 0.5 * nn.functional.binary_cross_entropy_with_logits(o[:, 1], Dt[i])
            opt.zero_grad(); loss.backward(); opt.step()
    with torch.no_grad():
        o = net(Xt).view(-1, 3, 2)
    return o[:, :, 0].numpy() * 10, {"net": net, "mu": mu, "sd": sd, "hidden": hidden}


def policy_report(name: str, data: dict, Q: np.ndarray, te, prop: np.ndarray, margin: float = 0.0, support: float = 0.0,
                  pol: np.ndarray | None = None) -> dict:
    """Held-out fit of the taken action's return; the greedy policy on OUR held-out states: action shares, agreement with
    our play, and a doubly robust off-policy estimate of its value minus the value of our play (gems per decision,
    propensities from a behaviour model of all teams, weights clipped at 20)."""
    X, A, G = data["X"], data["A"], data["G"]
    idx = np.arange(len(A))
    qa = Q[idx, A]
    r2 = 1 - np.mean((qa[te] - G[te]) ** 2) / np.var(G[te])
    ours = te & (X[:, FEATS.index("ours")] == 1)
    if support > 0:  # batch-constrained (BCQ): only actions some team takes in such states, plus the one taken
        Q = np.where((prop >= support) | (np.arange(3)[None, :] == A[:, None]), Q, -1e9)
    if pol is None:
        pol = Q.argmax(1)
    if margin > 0:  # conservative: leave the data's action unless another beats it by `margin` gems
        pol = np.where(Q[idx, pol] - Q[idx, A] > margin, pol, A)
    w = np.where(pol == A, 1 / np.clip(prop[idx, A], 0.05, 1), 0.0)
    w = np.minimum(w, 20)
    dr = Q[idx, pol] + w * (G - qa)
    gain = float((dr - G)[ours].mean())
    Q = np.where(Q < -1e8, 0, Q)
    se = float((dr - G)[ours].std() / np.sqrt(ours.sum()))
    share = np.bincount(pol[ours], minlength=3) / ours.sum()
    agree = float((pol == A)[ours].mean())
    print(f"{name:<10} held-out R2 {r2:.3f}  ours: agrees {agree:.2f}, DR gain {gain:+.2f} +- {se:.2f} gems/decision, "
          f"model gain {float((Q[idx, pol] - qa)[ours].mean()):+.2f}; farm/home/bank {share[0]:.2f}/{share[1]:.2f}/{share[2]:.2f}")
    return {"r2": r2, "gain": gain, "se": se, "agree": agree}


def behaviour(X, A, tr):
    from sklearn.ensemble import HistGradientBoostingClassifier
    clf = HistGradientBoostingClassifier(max_iter=200, learning_rate=0.1)
    clf.fit(X[tr], A[tr])
    return clf.predict_proba(X)


def train(args) -> None:
    data = load()
    X, A, G, D = data["X"], data["A"], data["G"], data["D"]
    tr, te = split(data["GI"])
    print(f"{len(A)} samples, train {tr.sum()} / test {te.sum()} (held-out games); actions {np.bincount(A) / len(A)}")
    if any(m in args.models for m in ("ridge", "gbm", "mgbm", "tree")) or not (ROOT / ".cache" / "rl_macro_prop.npy").exists():
        prop = behaviour(X, A, tr)
        np.save(ROOT / ".cache" / "rl_macro_prop.npy", prop)
    else:
        prop = np.load(ROOT / ".cache" / "rl_macro_prop.npy")
    ours = te & (X[:, FEATS.index("ours")] == 1)
    print(f"behaviour model: held-out accuracy {np.mean(prop.argmax(1)[te] == A[te]):.3f}; our held-out decisions {ours.sum()}")
    for kind in args.models:
        if kind == "ridge":
            Q, _ = fit_ridge(X, A, G, D, tr)
        elif kind == "gbm":
            Q, _ = fit_gbm(X, A, G, D, tr)
        elif kind == "mgbm":
            Q, _ = fit_gbm(X, A, G, D, tr, monotone=True)
        elif kind == "tree":
            Q, trees = fit_tree(X, A, G, D, tr, args.depth)
        elif kind in ("mlp", "ens"):
            seeds = range(5) if kind == "ens" else [0]
            outs = [fit_mlp(X, A, G, D, tr, args.hidden, s, args.epochs) for s in seeds]
            Qs = np.stack([o[0] for o in outs])
            Q = Qs.mean(0) - (args.pessimism * Qs.std(0) if kind == "ens" else 0)
            if args.save:
                import torch
                o = outs[0][1]
                torch.save({"state": o["net"].state_dict(), "mu": o["mu"], "sd": o["sd"], "hidden": o["hidden"]},
                           ROOT / ".cache" / f"rl_macro_mlp{args.hidden}.pt")
        else:
            raise SystemExit(f"unknown model {kind}")
        np.save(ROOT / ".cache" / f"rl_macro_Q{kind}.npy", Q)
        policy_report(kind, data, Q, te, prop)
        for mg in args.margins:
            policy_report(f"  m{mg:g}", data, Q, te, prop, mg)
        for sp in args.support:
            for mg in [0.0] + args.margins:
                policy_report(f"  s{sp:g}m{mg:g}", data, Q, te, prop, mg, sp)
        if kind == "tree" and args.show:
            from sklearn.tree import export_text
            for a, t in enumerate(trees):
                print(f"--- {ACTIONS[a]}\n" + export_text(t, feature_names=FEATS, decimals=2))


def distill(args) -> None:
    """The batch-constrained greedy policy of a trained Q model (saved by train as rl_macro_Q<kind>.npy) -> a small MLP
    classifier (features -> farm / home / bank logits) the bot can afford; fit on every sample with ours = 1, since the
    bot asks for its own decision. Reports held-out agreement and the classifier's DR gain."""
    import torch
    import torch.nn as nn
    data = load()
    X, A = data["X"].copy(), data["A"]
    tr, te = split(data["GI"])
    Q = np.load(ROOT / ".cache" / f"rl_macro_Q{args.q}.npy")
    prop = np.load(ROOT / ".cache" / "rl_macro_prop.npy")
    Qc = np.where((prop >= args.support) | (np.arange(3)[None, :] == A[:, None]), Q, -1e9)
    target = Qc.argmax(1)
    if args.margin > 0:
        idx = np.arange(len(A))
        target = np.where(Qc[idx, target] - Q[idx, A] > args.margin, target, A)
    X[:, FEATS.index("ours")] = 1.0
    torch.manual_seed(0)
    mu, sd = X[tr].mean(0), X[tr].std(0) + 1e-6
    sd[FEATS.index("ours")] = 1.0
    Xt, Yt = torch.tensor((X - mu) / sd), torch.tensor(target)
    h = args.hidden
    net = nn.Sequential(nn.Linear(X.shape[1], h), nn.ReLU(), nn.Linear(h, h), nn.ReLU(), nn.Linear(h, 3))
    opt = torch.optim.AdamW(net.parameters(), lr=2e-3, weight_decay=1e-4)
    tri = np.flatnonzero(tr)
    for ep in range(args.epochs):
        np.random.default_rng(ep).shuffle(tri)
        for b in range(0, len(tri), 1024):
            i = torch.tensor(tri[b:b + 1024])
            loss = nn.functional.cross_entropy(net(Xt[i]), Yt[i])
            opt.zero_grad(); loss.backward(); opt.step()
    with torch.no_grad():
        pi = net(Xt).argmax(1).numpy()
    print(f"distilled {args.q} (support {args.support}, margin {args.margin}): held-out agreement with the teacher {np.mean(pi[te] == target[te]):.3f}")
    policy_report("student", data, Q, te, prop, pol=pi)
    policy_report("teacher", data, Q, te, prop, pol=target)
    torch.save({"state": {f"net.{k}": v for k, v in net.state_dict().items()}, "mu": mu, "sd": sd, "hidden": h},
               ROOT / ".cache" / f"rl_macro_pi{h}.pt")


def export(args) -> None:
    """MLP weights -> C++ header (cfg::P.rl_macro): input normalisation, 2 ReLU layers, outputs = the policy's
    farm / home / bank logits (pi, from distill) or [action][return/10, die] (mlp)."""
    import torch
    ck = torch.load(ROOT / ".cache" / f"rl_macro_{args.kind}{args.hidden}.pt", weights_only=False)
    st = {k.removeprefix("net."): v.numpy() for k, v in ck["state"].items()}
    w = [st["0.weight"], st["2.weight"], st["4.weight"]]
    b = [st["0.bias"], st["2.bias"], st["4.bias"]]

    def arr(name, a):
        return f"inline constexpr float {name}[{a.size}] = {{{', '.join(f'{x:.7e}f' for x in np.asarray(a, np.float32).ravel())}}};\n"
    n_in, h = w[0].shape[1], w[0].shape[0]
    n_out = w[2].shape[0]
    out = ["#pragma once\n", f"// Generated by tools/rl_macro.py export --kind {args.kind}: macro-decision MLP (farm / home / bank).\n",
           f"// Inputs ({n_in}): tools/rl_macro.py FEATS order. Hidden {h}. Outputs {n_out}. Do not edit.\n", "namespace rlm {\n",
           f"inline constexpr int kIn = {n_in}, kHidden = {h}, kOut = {n_out};\n", arr("kMu", ck["mu"]), arr("kSd", ck["sd"])]
    for i in range(3):
        out += [arr(f"kW{i}", w[i]), arr(f"kB{i}", b[i])]
    out.append("}  // namespace rlm\n")
    dst = ROOT / "bots" / args.bot / "src" / "rl_macro_gen.hpp"
    dst.write_text("".join(out))
    print(f"wrote {dst} ({n_in} -> {h} -> {h} -> {n_out})")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("build")
    t = sub.add_parser("train")
    t.add_argument("--models", nargs="*", default=["ridge", "gbm", "tree"])
    t.add_argument("--hidden", type=int, default=32)
    t.add_argument("--epochs", type=int, default=12)
    t.add_argument("--depth", type=int, default=4)
    t.add_argument("--pessimism", type=float, default=1.0, help="ens: Q = mean - k * std over 5 seeds")
    t.add_argument("--margins", type=float, nargs="*", default=[2.0], help="also report conservative policies")
    t.add_argument("--support", type=float, nargs="*", default=[0.1, 0.25], help="also report batch-constrained policies")
    t.add_argument("--show", action="store_true", help="tree: print the fitted trees")
    t.add_argument("--save", action="store_true")
    d = sub.add_parser("distill")
    d.add_argument("--q", default="gbm", help="which saved Q (train writes rl_macro_Q<kind>.npy)")
    d.add_argument("--support", type=float, default=0.1)
    d.add_argument("--margin", type=float, default=0.0)
    d.add_argument("--hidden", type=int, default=32)
    d.add_argument("--epochs", type=int, default=8)
    e = sub.add_parser("export")
    e.add_argument("--kind", default="pi", choices=["pi", "mlp"])
    e.add_argument("--hidden", type=int, default=32)
    e.add_argument("--bot", default="main-bot")
    args = ap.parse_args()
    {"build": build, "train": train, "distill": distill, "export": export}[args.cmd](args)


if __name__ == "__main__":
    main()
