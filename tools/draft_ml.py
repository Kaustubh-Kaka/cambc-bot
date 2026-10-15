#!/usr/bin/env python3
"""Draft-model lab (numpy): compare model families with leave-one-map-out CV.

Needs numpy + scikit-learn: run with the conda env, e.g.
  ~/miniconda3/envs/battlecode/bin/python tools/draft_ml.py --tag data1+data2
  ~/miniconda3/envs/battlecode/bin/python tools/draft_ml.py --tag data1+data2 --models setnet fm --seeds 3

Every model predicts margin/1000 for (our team A, their team B, map m, side s) and is antisymmetric:
f(A,B) = g(A,m) - g(B,m) + match(A,B) + side(s,m), with match(A,B) = -match(B,A). The team value
g(A,m) plus the matchup term is what the runtime draft enumerates, so every deployable model keeps
that separable form. Models:
  ridge     linear champion values x map features, + all synergy pairs, + antisymmetric matchup pairs
  logistic  same features, trained on win/loss (reports sign accuracy; R2 from the logit scale)
  fm        factorization machine: low-rank champion embeddings for synergy and matchups
  setnet    MLP over (sum of champion embeddings, map features) + linear base + matchup matrix
  gbm       gradient boosting on symmetrized raw features (diagnostic ceiling, not deployable)
"""
from __future__ import annotations

import argparse
import sys
import time
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import fit_draft as fd  # noqa: E402

C = len(fd.CHAMPS)
IDX = {c: i for i, c in enumerate(fd.CHAMPS)}
PI, PJ = np.triu_indices(C, 1)  # unordered pair index -> (i, j), same order as fd.PAIRS


# ---------------------------------------------------------------- data

def load(tag: str):
    rows, feats = fd.load(tag)
    raw = {k: fd.map_features(v) for k, v in feats.items()}
    keys = sorted(raw)
    M_all = np.array([[raw[k][f] for f in fd.MAP_FEATURES] for k in keys])
    mk = {k: i for i, k in enumerate(keys)}
    n = len(rows)
    A = np.zeros((n, C)); B = np.zeros((n, C))
    m_idx = np.zeros(n, int); side = np.zeros(n); y = np.zeros(n); maps = []
    for r_i, r in enumerate(rows):
        for c in r["picks"].split("+"):
            A[r_i, IDX[c]] = 1
        for c in r["opp_picks"].split("+"):
            B[r_i, IDX[c]] = 1
        m_idx[r_i] = mk[f"{r['map']}|{r['side']}"]
        side[r_i] = 1.0 if r["side"] == "0" else -1.0
        y[r_i] = float(r["margin"]) / 1000.0
        maps.append(r["map"])
    return dict(A=A, B=B, M_all=M_all, m_idx=m_idx, side=side, y=y, maps=np.array(maps), keys=keys)


def standardize(M_all, train_rows_m_idx):
    used = np.unique(train_rows_m_idx)
    mu = M_all[used].mean(0)
    sd = M_all[used].std(0)
    sd[sd == 0] = 1
    return (M_all - mu) / sd, mu, sd


def pairs(T):
    """Multi-hot team -> unordered pair indicators (n, P)."""
    return T[:, PI] * T[:, PJ]


def matchup(A, B):
    """Antisymmetric: +1 for (i in A, j in B) with i<j, -1 for i>j (same convention as fit_draft)."""
    return A[:, PI] * B[:, PJ] - A[:, PJ] * B[:, PI]


def design(A, B, m, side, syn=True, mat=True):
    """Feature matrix of the linear model (matches fit_draft.game_vector)."""
    def team(T):
        return np.concatenate([T[:, :, None], T[:, :, None] * m[:, None, :]], axis=2).reshape(len(T), -1)
    X = [side[:, None], (side * m[:, 0])[:, None], team(A) - team(B)]
    if syn:
        X.append(pairs(A) - pairs(B))
    if mat:
        X.append(matchup(A, B))
    return np.hstack(X)


# ---------------------------------------------------------------- models

class Ridge:
    def __init__(self, lam=3000.0, syn=True, mat=True):
        self.lam, self.syn, self.mat = lam, syn, mat

    def fit(self, D):
        X = design(D["A"], D["B"], D["m"], D["side"], self.syn, self.mat)
        self.w = np.linalg.solve(X.T @ X + self.lam * np.eye(X.shape[1]), X.T @ D["y"])
        return self

    def predict(self, D):
        return design(D["A"], D["B"], D["m"], D["side"], self.syn, self.mat) @ self.w


class Logistic:
    def __init__(self, C_reg=0.05):
        self.C_reg = C_reg

    def fit(self, D):
        from sklearn.linear_model import LogisticRegression
        X = design(D["A"], D["B"], D["m"], D["side"])
        self.clf = LogisticRegression(C=self.C_reg, max_iter=2000, fit_intercept=False)
        self.clf.fit(X, (D["y"] > 0).astype(int))
        # Calibrate logit -> margin scale with a least-squares slope (for R2 comparability).
        z = X @ self.clf.coef_[0]
        self.k = float(z @ D["y"] / max(z @ z, 1e-9))
        return self

    def predict(self, D):
        return self.k * (design(D["A"], D["B"], D["m"], D["side"]) @ self.clf.coef_[0])


class Adam:
    def __init__(self, params, lr=0.01):
        self.p, self.lr = params, lr
        self.m = {k: np.zeros_like(v) for k, v in params.items()}
        self.v = {k: np.zeros_like(v) for k, v in params.items()}
        self.t = 0

    def step(self, grads):
        self.t += 1
        for k, g in grads.items():
            self.m[k] = 0.9 * self.m[k] + 0.1 * g
            self.v[k] = 0.999 * self.v[k] + 0.001 * g * g
            mh = self.m[k] / (1 - 0.9 ** self.t)
            vh = self.v[k] / (1 - 0.999 ** self.t)
            self.p[k] -= self.lr * mh / (np.sqrt(vh) + 1e-8)


class GradModel:
    """Shared minibatch training loop: subclasses define init_params, forward (pred + cache), backward."""
    epochs, batch, lr, l2 = 60, 256, 0.01, 1e-3

    def fit(self, D, seed=0):
        rng = np.random.default_rng(seed)
        self.P = self.init_params(rng, D["m"].shape[1])
        opt = Adam(self.P, self.lr)
        n = len(D["y"])
        for ep in range(self.epochs):
            perm = rng.permutation(n)
            for s in range(0, n, self.batch):
                b = perm[s:s + self.batch]
                Db = {k: D[k][b] for k in ("A", "B", "m", "side", "y")}
                pred, cache = self.forward(Db)
                dpred = 2 * (pred - Db["y"]) / len(b)
                grads = self.backward(Db, cache, dpred)
                for k in grads:
                    grads[k] += self.l2 * self.P[k]
                opt.step(grads)
        return self

    def predict(self, D):
        return self.forward(D)[0]


class FM(GradModel):
    """g(T,m) = sum_c (a_c + b_c.m) + 0.5*(|sum V_c|^2 - sum |V_c|^2);  match = (A U)(B W)^T - (B U)(A W)^T."""

    def __init__(self, k=4, l2=3e-3, epochs=60):
        self.k, self.l2, self.epochs = k, l2, epochs

    def init_params(self, rng, nm):
        s = 0.05
        return {"a": np.zeros(C), "b": np.zeros((C, nm)), "V": rng.normal(0, s, (C, self.k)),
                "U": rng.normal(0, s, (C, self.k)), "W": rng.normal(0, s, (C, self.k)), "side": np.zeros(2)}

    def g(self, T, m):
        P = self.P
        lin = T @ P["a"] + ((T @ P["b"]) * m).sum(1)
        sv = T @ P["V"]
        syn = 0.5 * ((sv * sv).sum(1) - T @ (P["V"] ** 2).sum(1))
        return lin + syn, sv

    def forward(self, D):
        P = self.P
        gA, svA = self.g(D["A"], D["m"])
        gB, svB = self.g(D["B"], D["m"])
        AU, BW, BU, AW = D["A"] @ P["U"], D["B"] @ P["W"], D["B"] @ P["U"], D["A"] @ P["W"]
        mat = (AU * BW).sum(1) - (BU * AW).sum(1)
        sd = D["side"] * (P["side"][0] + P["side"][1] * D["m"][:, 0])
        return gA - gB + mat + sd, (svA, svB, AU, BW, BU, AW)

    def backward(self, D, cache, d):
        svA, svB, AU, BW, BU, AW = cache
        A, B, m, P = D["A"], D["B"], D["m"], self.P
        G = {}
        dA, dB = d, -d
        G["a"] = A.T @ dA + B.T @ dB
        G["b"] = A.T @ (dA[:, None] * m) + B.T @ (dB[:, None] * m)
        # d syn / dV_c = T_c * (sv - V_c)
        G["V"] = (A.T @ (dA[:, None] * svA) + B.T @ (dB[:, None] * svB)
                  - (A.T @ dA + B.T @ dB)[:, None] * P["V"])
        G["U"] = A.T @ (d[:, None] * BW) - B.T @ (d[:, None] * AW)
        G["W"] = B.T @ (d[:, None] * AU) - A.T @ (d[:, None] * BU)
        G["side"] = np.array([(d * D["side"]).sum(), (d * D["side"] * m[:, 0]).sum()])
        return G


class SetNet(GradModel):
    """g(T,m) = a.T + sum_c b_c.m + w2 . tanh(W1 [T E ; m] + b1);  match = A (K - K^T) B^T."""

    def __init__(self, d=8, h=16, l2=1e-3, epochs=60):
        self.d, self.h, self.l2, self.epochs = d, h, l2, epochs

    def init_params(self, rng, nm):
        return {"a": np.zeros(C), "b": np.zeros((C, nm)), "E": rng.normal(0, 0.3, (C, self.d)),
                "W1": rng.normal(0, 0.3, (self.d + nm, self.h)), "b1": np.zeros(self.h),
                "w2": rng.normal(0, 0.05, self.h), "K": np.zeros((C, C)), "side": np.zeros(2)}

    def g(self, T, m):
        P = self.P
        z = np.hstack([T @ P["E"], m])
        u = np.tanh(z @ P["W1"] + P["b1"])
        return T @ P["a"] + ((T @ P["b"]) * m).sum(1) + u @ P["w2"], (z, u)

    def forward(self, D):
        P = self.P
        gA, cA = self.g(D["A"], D["m"])
        gB, cB = self.g(D["B"], D["m"])
        Ma = P["K"] - P["K"].T
        mat = ((D["A"] @ Ma) * D["B"]).sum(1)
        sd = D["side"] * (P["side"][0] + P["side"][1] * D["m"][:, 0])
        return gA - gB + mat + sd, (cA, cB, Ma)

    def backward(self, D, cache, d):
        (zA, uA), (zB, uB), Ma = cache
        A, B, m, P = D["A"], D["B"], D["m"], self.P
        G = {k: np.zeros_like(v) for k, v in P.items()}
        for T, z, u, s in ((A, zA, uA, 1.0), (B, zB, uB, -1.0)):
            dg = s * d
            G["a"] += T.T @ dg
            G["b"] += T.T @ (dg[:, None] * m)
            G["w2"] += u.T @ dg
            du = dg[:, None] * P["w2"] * (1 - u * u)
            G["W1"] += z.T @ du
            G["b1"] += du.sum(0)
            dz = du @ P["W1"].T
            G["E"] += T.T @ dz[:, :self.d]
        dM = A.T @ (d[:, None] * B)          # d mat / d Ma
        G["K"] = dM - dM.T
        G["side"] = np.array([(d * D["side"]).sum(), (d * D["side"] * m[:, 0]).sum()])
        return G


class GBM:
    """Diagnostic: boosted trees on [A, B, m, side], trained on both orientations (y, -y)."""

    def fit(self, D, seed=0):
        from sklearn.ensemble import HistGradientBoostingRegressor
        X, y = self._x(D["A"], D["B"], D["m"], D["side"]), D["y"]
        X2 = self._x(D["B"], D["A"], D["m"], -D["side"])
        self.r = HistGradientBoostingRegressor(max_iter=400, learning_rate=0.05, max_leaf_nodes=15,
                                               l2_regularization=1.0, random_state=seed)
        self.r.fit(np.vstack([X, X2]), np.concatenate([y, -y]))
        return self

    def _x(self, A, B, m, side):
        return np.hstack([A, B, m, side[:, None]])

    def predict(self, D):
        p1 = self.r.predict(self._x(D["A"], D["B"], D["m"], D["side"]))
        p2 = self.r.predict(self._x(D["B"], D["A"], D["m"], -D["side"]))
        return (p1 - p2) / 2  # exact antisymmetry


class NoMap:
    """Wrap a model so it never sees map features (champion values become map-independent)."""

    def __init__(self, inner):
        self.inner = inner

    def _d(self, D):
        return {**D, "m": np.zeros_like(D["m"])}

    def fit(self, D, seed=0):
        if isinstance(self.inner, (GradModel, GBM)):
            self.inner.fit(self._d(D), seed=seed)
        else:
            self.inner.fit(self._d(D))
        return self

    def predict(self, D):
        return self.inner.predict(self._d(D))


MODELS = {
    "ridge": lambda: Ridge(3000.0),
    "ridge-lin": lambda: Ridge(3000.0, syn=False, mat=False),
    "logistic": lambda: Logistic(),
    "fm": lambda: FM(k=4),
    "setnet": lambda: SetNet(d=8, h=16),
    "gbm": lambda: GBM(),
    # map-free and more strongly regularized variants
    "ridge-nomap": lambda: NoMap(Ridge(300.0)),
    "fm-nomap": lambda: NoMap(FM(k=4)),
    "setnet-nomap": lambda: NoMap(SetNet(d=8, h=16)),
    "gbm-nomap": lambda: NoMap(GBM()),
    "fm-reg": lambda: FM(k=2, l2=3e-2, epochs=30),
    "setnet-reg": lambda: SetNet(d=4, h=8, l2=1e-2, epochs=30),
}


# ---------------------------------------------------------------- CV

def subset(data, mask, mstd):
    return {"A": data["A"][mask], "B": data["B"][mask], "m": mstd[data["m_idx"][mask]],
            "side": data["side"][mask], "y": data["y"][mask]}


def lomo(data, make, seeds=1):
    maps = sorted(set(data["maps"]))
    pred = np.zeros(len(data["y"]))
    for held in maps:
        tr = data["maps"] != held
        mstd, _, _ = standardize(data["M_all"], data["m_idx"][tr])
        Dtr, Dte = subset(data, tr, mstd), subset(data, ~tr, mstd)
        p = 0
        for s in range(seeds):
            mdl = make()
            mdl.fit(Dtr, seed=s) if isinstance(mdl, (GradModel, GBM, NoMap)) else mdl.fit(Dtr)
            p = p + mdl.predict(Dte)
        pred[~tr] = p / seeds
    y = data["y"]
    r2 = 1 - ((pred - y) ** 2).sum() / (y ** 2).sum()
    acc = ((pred > 0) == (y > 0)).mean()
    per_map = {m: ((pred[data["maps"] == m] > 0) == (y[data["maps"] == m] > 0)).mean() for m in maps}
    return r2, acc, per_map


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--tag", default="data1+data2")
    ap.add_argument("--models", nargs="*", default=list(MODELS))
    ap.add_argument("--seeds", type=int, default=1, help="ensemble size for stochastic models")
    args = ap.parse_args()

    data = load(args.tag)
    print(f"{len(data['y'])} games, {len(set(data['maps']))} maps\n")
    print(f"{'model':<11}{'LOMO R2':>9}{'sign acc':>10}{'secs':>7}   per-map sign accuracy")
    for name in args.models:
        t0 = time.time()
        r2, acc, per = lomo(data, MODELS[name], args.seeds)
        pm = " ".join(f"{m[:5]} {v:.2f}" for m, v in per.items())
        print(f"{name:<11}{r2:>+9.3f}{acc:>10.3f}{time.time() - t0:>7.1f}   {pm}", flush=True)


if __name__ == "__main__":
    main()
