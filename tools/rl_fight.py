#!/usr/bin/env python3
"""Offline RL for the fight decision (approach / hold / retreat when an enemy champion is within 4), from platform
replays of BOTH teams (the opponents' play is training data too). Compares architectures on held-out games.

  ~/miniconda3/envs/battlecode/bin/python tools/rl_fight.py build            # dataset -> .cache/rl_fight.npz
  ~/miniconda3/envs/battlecode/bin/python tools/rl_fight.py train [--models gbm mlp attn] [--epochs 30]
  ~/miniconda3/envs/battlecode/bin/python tools/rl_fight.py export --kind mlp   # -> bots/main-bot/src/rl_gen.hpp
  ~/miniconda3/envs/battlecode/bin/python tools/rl_fight.py distill --q gbm --support 0.1   # batch-constrained policy -> classifier
  ~/miniconda3/envs/battlecode/bin/python tools/rl_fight.py export --kind pi --bot dev-x      # (torch and sklearn: separate processes)

Sample: every 2nd round, every living champion with an enemy within 4. Inputs: own state (type, HP, bag, distance
home, round) and up to K_ALLY allies / K_ENEMY enemies within 8 as entity tokens (relative position, HP, max HP, bag,
type, C&I flag). Action: intent of the next step relative to where the enemies stood (approach / hold / retreat).
Outcomes over HORIZON rounds: died, killed (an enemy that was within 4 died while we lived), and the gem swing
value = kill * (KILL_GEMS + their bags) - died * (KILL_GEMS + our bag). Models predict P(die) and P(kill) for every
action (Q heads); the policy takes argmax of the expected swing. Everything the model reads is available to the bot
(vision of champions within 8), so it can be exported to C++.
"""
from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import platform_pull as pp  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
DATA = ROOT / ".cache" / "rl_fight.npz"
X_, Y_, HP, ALIVE, GEMS = 0, 1, 2, 3, 4
TYPES = ["ryth", "vesper_vale", "vendetta", "cassi", "issac", "stellar", "prism", "marcella", "willow", "ren", "varg", "tavi"]
ACTIONS = ["approach", "hold", "retreat"]
HORIZON, K_ALLY, K_ENEMY, KILL_GEMS = 12, 4, 5, 30.0
N_SELF = len(TYPES) + 6
N_ENT = 7 + len(TYPES)


def cheb(a, b) -> int:
    return max(abs(a[X_] - b[X_]), abs(a[Y_] - b[Y_]))


def onehot(t: str) -> list[float]:
    v = [0.0] * len(TYPES)
    if t in TYPES:
        v[TYPES.index(t)] = 1.0
    return v


def entity(s, o, maxhp: float, typ: str) -> list[float]:
    return ([(o[X_] - s[X_]) / 8, (o[Y_] - s[Y_]) / 8, cheb(s, o) / 8, o[HP] / maxhp, maxhp / 1000, o[GEMS] / 100,
             float(typ in ("cassi", "issac"))] + onehot(typ))


def game(u: dict, us: int):
    st, ch = u["state"], u["champs"]
    T, n = len(u["rounds"]), len(ch)
    # Max HP per round (items raise it): from the item timeline (inv.max_hp at each change), as the bot reads max_health().
    mh = []
    for k in range(n):
        row, cur, ev = [], max(st[k][0][HP], 1), sorted((r_, inv.get("max_hp", 0)) for r_, inv in u["items"][k])
        j = 0
        for r in range(T):
            while j < len(ev) and ev[j][0] <= u["rounds"][r]:
                cur = ev[j][1] or cur; j += 1
            row.append(float(max(cur, 1)))
        mh.append(row)
    home = {}
    for t in (0, 1):
        ks = [k for k in range(n) if ch[k]["team"] == t]
        home[t] = (sum(st[k][0][X_] for k in ks) / len(ks), sum(st[k][0][Y_] for k in ks) / len(ks))
    for r in range(1, T - 1, 2):
        for k in range(n):
            s = st[k][r]
            if not s[ALIVE]:
                continue
            team = ch[k]["team"]
            foes4 = [j for j in range(n) if ch[j]["team"] != team and st[j][r][ALIVE] and cheb(s, st[j][r]) <= 4]
            if not foes4:
                continue
            near = min(cheb(s, st[j][r]) for j in foes4)
            nxt = st[k][r + 1]
            if not nxt[ALIVE] or (nxt[X_], nxt[Y_]) == (s[X_], s[Y_]):
                act = 1
            else:
                d1 = min(cheb(nxt, st[j][r]) for j in foes4)
                act = 0 if d1 < near else 2 if d1 > near else 1
            end = min(T, r + 1 + HORIZON)
            death_at = next((i for i in range(r + 1, end) if not st[k][i][ALIVE]), None)
            died = death_at is not None
            stop = death_at if died else end
            killed = [j for j in foes4 if any(not st[j][i][ALIVE] for i in range(r + 1, stop))]
            # Our own pickups over the window (farming; the opportunity cost of running or fighting).
            farm = sum(max(0, st[k][i][GEMS] - st[k][i - 1][GEMS]) for i in range(r + 1, stop) if st[k][i - 1][ALIVE])
            value = (KILL_GEMS + sum(st[j][r][GEMS] for j in killed)) * float(bool(killed)) - died * (KILL_GEMS + s[GEMS])
            hx, hy = home[team]
            self_f = onehot(ch[k]["type"]) + [s[HP] / mh[k][r], mh[k][r] / 1000, s[GEMS] / 100,
                                             max(abs(s[X_] - hx), abs(s[Y_] - hy)) / 30, u["rounds"][r] / 1000, float(team == us)]
            mates = sorted((j for j in range(n) if j != k and ch[j]["team"] == team and st[j][r][ALIVE] and cheb(s, st[j][r]) <= 8),
                           key=lambda j: cheb(s, st[j][r]))[:K_ALLY]
            foes = sorted((j for j in range(n) if ch[j]["team"] != team and st[j][r][ALIVE] and cheb(s, st[j][r]) <= 8),
                          key=lambda j: cheb(s, st[j][r]))[:K_ENEMY]
            ents = np.zeros((K_ALLY + K_ENEMY, N_ENT), np.float32)
            mask = np.zeros(K_ALLY + K_ENEMY, bool)
            for i, j in enumerate(mates):
                ents[i] = entity(s, st[j][r], mh[j][r], ch[j]["type"]); mask[i] = True
            for i, j in enumerate(foes):
                ents[K_ALLY + i] = entity(s, st[j][r], mh[j][r], ch[j]["type"]); mask[K_ALLY + i] = True
            yield self_f, ents, mask, act, died, bool(killed), value, farm


def aggregate(selfs: np.ndarray, ents: np.ndarray, mask: np.ndarray) -> np.ndarray:
    """Hand features for the non-entity models: counts and HP sums within 4 / 8, nearest enemy, enemy C&I, bags."""
    d = ents[:, :, 2] * 8
    al, en = mask[:, :K_ALLY], mask[:, K_ALLY:]
    ad, ed = d[:, :K_ALLY], d[:, K_ALLY:]
    ahp = ents[:, :K_ALLY, 3] * ents[:, :K_ALLY, 4]
    ehp = ents[:, K_ALLY:, 3] * ents[:, K_ALLY:, 4]
    a4, e4 = al & (ad <= 4), en & (ed <= 4)
    feats = [a4.sum(1), (ahp * a4).sum(1), al.sum(1), e4.sum(1), (ehp * e4).sum(1), (ehp * en).sum(1),
             np.where(en, ed, 99).min(1) / 8, np.where(e4, ents[:, K_ALLY:, 3], 2).min(1),
             (ents[:, K_ALLY:, 6] * e4).sum(1), (ents[:, K_ALLY:, 5] * e4).sum(1),
             (ahp * a4).sum(1) - (ehp * e4).sum(1)]
    return np.hstack([selfs, np.stack(feats, 1)]).astype(np.float32)


def build(args) -> None:
    S, E, M, A, D, K, V, G, FA = [], [], [], [], [], [], [], [], []
    for gi, d in enumerate(sorted(pp.DIR.iterdir())):
        mf, uf = d / "meta.json", d / "units.json"
        if not mf.exists() or not uf.exists():
            continue
        m = json.loads(mf.read_text())
        if not m.get("side"):
            continue
        u = json.loads(uf.read_text())
        for sf, ents, mask, a, died, kill, v, farm in game(u, "ab".index(m["side"])):
            S.append(sf); E.append(ents); M.append(mask); A.append(a); D.append(died); K.append(kill); V.append(v); G.append(gi)
            FA.append(farm)
    np.savez_compressed(DATA, S=np.array(S, np.float32), E=np.stack(E), M=np.stack(M), A=np.array(A, np.int64),
                        D=np.array(D, np.float32), K=np.array(K, np.float32), V=np.array(V, np.float32), G=np.array(G),
                        F=np.array(FA, np.float32))
    print(f"{len(A)} samples from {len(set(G))} games -> {DATA}; actions {np.bincount(A, minlength=3).tolist()}, "
          f"died {np.mean(D):.3f}, kill {np.mean(K):.3f}, mean swing {np.mean(V):+.2f}")


def load():
    z = np.load(DATA)
    return {k: z[k] for k in z.files}


def split(G: np.ndarray, seed: int = 0):
    games = np.unique(G)
    rng = np.random.default_rng(seed)
    test = np.isin(G, rng.choice(games, len(games) // 5, replace=False))
    return ~test, test


def bce(p, y):
    p = np.clip(p, 1e-6, 1 - 1e-6)
    return float(-np.mean(y * np.log(p) + (1 - y) * np.log(1 - p)))


# ------------------------------------------------------------------------------------------------ models
def torch_models():
    import torch
    import torch.nn as nn

    class MLP(nn.Module):
        """Aggregate features -> P(die), P(kill) for each of the 3 actions (6 logits)."""
        def __init__(self, n_in: int, h: int = 64):
            super().__init__()
            self.net = nn.Sequential(nn.Linear(n_in, h), nn.ReLU(), nn.Linear(h, h), nn.ReLU(), nn.Linear(h, 9))

        def forward(self, agg, ents, mask):
            return self.net(agg).view(-1, 3, 3)

    class Attn(nn.Module):
        """Self token + entity tokens (allies / enemies with a side embedding) -> attention from the self token -> heads."""
        def __init__(self, n_self: int, n_ent: int, n_agg: int, h: int = 48):
            super().__init__()
            self.self_in = nn.Linear(n_self, h)
            self.ent_in = nn.Linear(n_ent, h)
            self.side = nn.Parameter(torch.zeros(2, h))
            self.att = nn.MultiheadAttention(h, 4, batch_first=True)
            self.agg_in = nn.Linear(n_agg, h)
            self.head = nn.Sequential(nn.Linear(3 * h, h), nn.ReLU(), nn.Linear(h, 9))
            self.k_ally = K_ALLY

        def forward(self, agg, ents, mask):
            q = self.self_in(agg[:, :N_SELF]).unsqueeze(1)
            e = self.ent_in(ents)
            side = torch.cat([self.side[0].expand(self.k_ally, -1), self.side[1].expand(ents.shape[1] - self.k_ally, -1)])
            e = torch.relu(e + side)
            keymask = ~mask.clone()
            keymask[:, 0] = keymask[:, 0] & mask.any(1)  # never all-masked
            o, _ = self.att(q, e, e, key_padding_mask=keymask)
            x = torch.cat([q.squeeze(1), o.squeeze(1), self.agg_in(agg)], 1)
            return self.head(torch.relu(x)).view(-1, 3, 3)

    return MLP, Attn


def train_torch(kind: str, data: dict, agg: np.ndarray, tr, te, epochs: int, seed: int = 0, hidden: int = 64):
    import torch
    torch.manual_seed(seed)
    MLP, Attn = torch_models()
    mu, sd = agg[tr].mean(0), agg[tr].std(0) + 1e-6
    A_ = torch.tensor((agg - mu) / sd)
    E_, M_ = torch.tensor(data["E"]), torch.tensor(data["M"])
    act = torch.tensor(data["A"])
    Y = torch.tensor(np.stack([data["D"], data["K"]], 1))
    FY = torch.tensor(data["F"] / 100)
    model = MLP(agg.shape[1], hidden) if kind == "mlp" else Attn(N_SELF, N_ENT, agg.shape[1])
    opt = torch.optim.AdamW(model.parameters(), lr=2e-3, weight_decay=1e-4)
    tri = np.flatnonzero(tr)
    lossf = torch.nn.BCEWithLogitsLoss()
    best, best_state = 1e9, None
    tei = np.flatnonzero(te)
    for ep in range(epochs):
        model.train()
        np.random.default_rng(ep).shuffle(tri)
        for b in range(0, len(tri), 512):
            i = torch.tensor(tri[b:b + 512])
            out = model(A_[i], E_[i], M_[i])
            o = out[torch.arange(len(i)), act[i]]  # only the action taken has a label
            loss = lossf(o[:, :2], Y[i]) + 4 * torch.mean((o[:, 2] - FY[i]) ** 2)
            opt.zero_grad(); loss.backward(); opt.step()
        model.eval()
        with torch.no_grad():
            i = torch.tensor(tei)
            out = model(A_[i], E_[i], M_[i])
            o = out[torch.arange(len(i)), act[i]]
            vl = (lossf(o[:, :2], Y[i]) + 4 * torch.mean((o[:, 2] - FY[i]) ** 2)).item()
        if vl < best:
            best, best_state = vl, {k: v.clone() for k, v in model.state_dict().items()}
    model.load_state_dict(best_state)
    model.eval()
    with torch.no_grad():
        out = model(A_, E_, M_)
        probs = torch.cat([torch.sigmoid(out[:, :, :2]), out[:, :, 2:] * 100], 2).numpy()  # [N, 3, (die, kill, farm)]
    return model, probs, (mu, sd)


def train_gbm(data: dict, agg: np.ndarray, tr):
    from sklearn.ensemble import HistGradientBoostingClassifier
    Xa = np.hstack([agg, np.eye(3, dtype=np.float32)[data["A"]]])
    probs = np.zeros((len(agg), 3, 3), np.float32)
    for c, name in enumerate(("D", "K")):
        clf = HistGradientBoostingClassifier(max_iter=300, learning_rate=0.05, max_leaf_nodes=31)
        clf.fit(Xa[tr], data[name][tr])
        for a in range(3):
            Xc = np.hstack([agg, np.tile(np.eye(3, dtype=np.float32)[a], (len(agg), 1))])
            probs[:, a, c] = clf.predict_proba(Xc)[:, 1]
    from sklearn.ensemble import HistGradientBoostingRegressor
    reg = HistGradientBoostingRegressor(max_iter=300, learning_rate=0.05, max_leaf_nodes=31)
    reg.fit(Xa[tr], data["F"][tr])
    for a in range(3):
        Xc = np.hstack([agg, np.tile(np.eye(3, dtype=np.float32)[a], (len(agg), 1))])
        probs[:, a, 2] = reg.predict(Xc)
    return None, probs, None


def qvalues(data: dict, agg: np.ndarray, probs: np.ndarray) -> np.ndarray:
    """Expected swing per action: kill * (KILL_GEMS + enemy bags within 4) - die * (KILL_GEMS + own bag) + farm."""
    ebag = agg[:, N_SELF + 9] * 100
    obag = data["S"][:, len(TYPES) + 2] * 100
    return probs[:, :, 1] * (KILL_GEMS + ebag[:, None]) - probs[:, :, 0] * (KILL_GEMS + obag[:, None]) + probs[:, :, 2]


def behaviour(agg: np.ndarray, A: np.ndarray, tr) -> np.ndarray:
    """P(action | state) of all teams (the support of the data), for batch-constrained policies and DR estimates."""
    from sklearn.ensemble import HistGradientBoostingClassifier
    clf = HistGradientBoostingClassifier(max_iter=200, learning_rate=0.1)
    clf.fit(agg[tr], A[tr])
    return clf.predict_proba(agg).astype(np.float32)


def dr_gain(data: dict, q: np.ndarray, pol: np.ndarray, prop: np.ndarray, m) -> tuple[float, float]:
    """Doubly robust estimate of policy minus data, gems per decision (weights clipped at 20)."""
    a = data["A"]
    idx = np.arange(len(a))
    G = data["V"] + data["F"]
    w = np.minimum(np.where(pol == a, 1 / np.clip(prop[idx, a], 0.05, 1), 0.0), 20)
    d = q[idx, pol] + w * (G - q[idx, a]) - G
    return float(d[m].mean()), float(d[m].std() / np.sqrt(m.sum()))


def report(name: str, data: dict, agg: np.ndarray, probs: np.ndarray, te, prop: np.ndarray | None = None,
           support: float = 0.0, pol: np.ndarray | None = None) -> None:
    a = data["A"]
    idx = np.arange(len(a))
    pd_, pk = probs[idx, a, 0], probs[idx, a, 1]
    ll = (bce(pd_[te], data["D"][te]) + bce(pk[te], data["K"][te])) / 2
    ll0 = (bce(np.full(te.sum(), data["D"][~te].mean()), data["D"][te]) + bce(np.full(te.sum(), data["K"][~te].mean()), data["K"][te])) / 2
    q = qvalues(data, agg, probs)
    if pol is None:
        qc = np.where((prop >= support) | (np.arange(3)[None, :] == a[:, None]), q, -1e9) if support > 0 else q
        pol = qc.argmax(1)
    ours = data["S"][:, N_SELF - 1] == 1
    m = te & ours
    gain = (q[idx, pol] - q[idx, a])[m].mean()
    agree = (pol == a)[m].mean()
    # Natural experiment (confounded, indicative): realised swing where we happened to do what the policy says vs not.
    realised = data["V"] + data["F"]
    real_same = realised[m & (pol == a)].mean()
    real_diff = realised[m & (pol != a)].mean()
    farm_err = np.abs(probs[idx, a, 2] - data["F"])[te].mean()
    share = np.bincount(pol[m], minlength=3) / m.sum()
    dr = " DR {:+.2f} +- {:.2f},".format(*dr_gain(data, q, pol, prop, m)) if prop is not None else ""
    print(f"{name:<8} held-out log-loss {ll:.4f} (constant {ll0:.4f})  ours: policy agrees {agree:.2f}, model gain "
          f"{gain:+.2f}{dr} realised swing+farm same {real_same:+.2f} vs different {real_diff:+.2f} (farm MAE {farm_err:.1f}); policy "
          f"approach/hold/retreat {share[0]:.2f}/{share[1]:.2f}/{share[2]:.2f}")


def train(args) -> None:
    data = load()
    agg = aggregate(data["S"], data["E"], data["M"])
    tr, te = split(data["G"])
    print(f"{len(agg)} samples, train {tr.sum()} / test {te.sum()} (held-out games)")
    pf = ROOT / ".cache" / "rl_fight_prop.npy"
    if "gbm" in args.models or not pf.exists():
        np.save(pf, behaviour(agg, data["A"], tr))
    prop = np.load(pf)
    out = {}
    for kind in args.models:
        if kind == "gbm":
            model, probs, norm = train_gbm(data, agg, tr)
        else:
            model, probs, norm = train_torch(kind, data, agg, tr, te, args.epochs, hidden=args.hidden)
        np.save(ROOT / ".cache" / f"rl_fight_P{kind}.npy", probs)
        report(kind, data, agg, probs, te, prop)
        for sp in args.support:
            report(f"  s{sp:g}", data, agg, probs, te, prop, sp)
        out[kind] = (model, probs, norm)
    if args.save:
        import torch
        for kind, (model, _, norm) in out.items():
            if model is not None:
                torch.save({"state": model.state_dict(), "mu": norm[0], "sd": norm[1], "n_in": agg.shape[1], "hidden": args.hidden},
                           ROOT / ".cache" / f"rl_fight_{kind}{args.hidden if kind == 'mlp' else ''}.pt")


def distill(args) -> None:
    """The batch-constrained greedy policy of a trained model (train saves rl_fight_P<kind>.npy) -> a small MLP classifier
    over the aggregate inputs (approach / hold / retreat logits): one model in the bot, no behaviour model needed there."""
    import torch
    import torch.nn as nn
    data = load()
    agg = aggregate(data["S"], data["E"], data["M"])
    tr, te = split(data["G"])
    a = data["A"]
    probs = np.load(ROOT / ".cache" / f"rl_fight_P{args.q}.npy")
    prop = np.load(ROOT / ".cache" / "rl_fight_prop.npy")
    q = qvalues(data, agg, probs)
    target = np.where((prop >= args.support) | (np.arange(3)[None, :] == a[:, None]), q, -1e9).argmax(1)
    X = agg.copy()
    X[:, N_SELF - 1] = 1.0  # the bot asks for its own decision
    torch.manual_seed(0)
    mu, sd = X[tr].mean(0), X[tr].std(0) + 1e-6
    sd[N_SELF - 1] = 1.0
    Xt, Yt = torch.tensor((X - mu) / sd), torch.tensor(target)
    h = args.hidden
    net = nn.Sequential(nn.Linear(X.shape[1], h), nn.ReLU(), nn.Linear(h, h), nn.ReLU(), nn.Linear(h, 3))
    opt = torch.optim.AdamW(net.parameters(), lr=2e-3, weight_decay=1e-4)
    tri = np.flatnonzero(tr)
    for ep in range(args.epochs):
        np.random.default_rng(ep).shuffle(tri)
        for b in range(0, len(tri), 512):
            i = torch.tensor(tri[b:b + 512])
            loss = nn.functional.cross_entropy(net(Xt[i]), Yt[i])
            opt.zero_grad(); loss.backward(); opt.step()
    with torch.no_grad():
        pi = net(Xt).argmax(1).numpy()
    print(f"distilled {args.q} (support {args.support}): held-out agreement with the teacher {np.mean(pi[te] == target[te]):.3f}")
    report("student", data, agg, probs, te, prop, pol=pi)
    report("teacher", data, agg, probs, te, prop, pol=target)
    torch.save({"state": net.state_dict(), "mu": mu, "sd": sd, "n_in": X.shape[1], "hidden": h},
               ROOT / ".cache" / f"rl_fight_pi{h}.pt")


def export(args) -> None:
    """MLP weights -> a C++ header (cfg::P.rl_fight): input normalisation, 2 ReLU layers, then 9 outputs [action][die,
    kill, farm] (mlp) or 3 policy logits (pi, from distill)."""
    import torch
    ck = torch.load(ROOT / ".cache" / f"rl_fight_{args.kind}{args.hidden}.pt", weights_only=False)
    st = {"net." + k.removeprefix("net."): v.numpy() for k, v in ck["state"].items()}
    w = [st["net.0.weight"], st["net.2.weight"], st["net.4.weight"]]
    b = [st["net.0.bias"], st["net.2.bias"], st["net.4.bias"]]

    def arr(name, a):
        flat = ", ".join(f"{x:.7e}f" for x in np.asarray(a, np.float32).ravel())
        return f"inline constexpr float {name}[{a.size}] = {{{flat}}};\n"
    n_in, h = w[0].shape[1], w[0].shape[0]
    out = ["#pragma once\n", "// Generated by tools/rl_fight.py export: fight-decision MLP (approach / hold / retreat -> P(die), P(kill), farm/100).\n",
           f"// Inputs ({n_in}): tools/rl_fight.py aggregate() order. Hidden {h}. Do not edit.\n", "namespace rl {\n",
           f"inline constexpr int kIn = {n_in}, kHidden = {h}, kOut = {w[2].shape[0]};\n", arr("kMu", ck["mu"]), arr("kSd", ck["sd"])]
    for i in range(3):
        out += [arr(f"kW{i}", w[i]), arr(f"kB{i}", b[i])]
    out.append("}  // namespace rl\n")
    dst = ROOT / "bots" / args.bot / "src" / "rl_gen.hpp"
    dst.write_text("".join(out))
    print(f"wrote {dst} ({n_in} -> {h} -> {h} -> {w[2].shape[0]}, {sum(x.size for x in w + b)} weights)")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("build")
    t = sub.add_parser("train")
    t.add_argument("--models", nargs="*", default=["gbm", "mlp", "attn"])
    t.add_argument("--epochs", type=int, default=25)
    t.add_argument("--save", action="store_true")
    t.add_argument("--hidden", type=int, default=64)
    t.add_argument("--support", type=float, nargs="*", default=[0.1, 0.25], help="also report batch-constrained policies")
    d = sub.add_parser("distill")
    d.add_argument("--q", default="gbm", help="which saved model outputs (train writes rl_fight_P<kind>.npy)")
    d.add_argument("--support", type=float, default=0.1)
    d.add_argument("--hidden", type=int, default=32)
    d.add_argument("--epochs", type=int, default=10)
    e = sub.add_parser("export")
    e.add_argument("--kind", default="mlp", choices=["mlp", "pi"])
    e.add_argument("--hidden", type=int, default=32)
    e.add_argument("--bot", default="main-bot")
    args = ap.parse_args()
    {"build": build, "train": train, "distill": distill, "export": export}[args.cmd](args)


if __name__ == "__main__":
    main()
