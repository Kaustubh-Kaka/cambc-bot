#!/usr/bin/env python3
"""Fit the roster (draft) model from tools/roster_data.py output. Pure Python.

Model: team value V(team, map) = sum over champions c in team of (a_c + sum_j b_cj * m_j),
where m_j are standardized map features (computed from the draft bot's mapfeat telemetry).
Predicted margin(us vs them) = V(us) - V(them) + side terms. Fit by ridge regression on
margin/1000. Antisymmetric, so both teams of every game train the same weights, and the draft
only needs V to rank candidate teams.

Validation is leave-one-map-out: train on 8 maps, predict the 9th. That is the question the
draft actually faces (unseen tournament maps).

  python3 tools/fit_draft.py --tag data1
  python3 tools/fit_draft.py --tag data1 --lambdas 0.3 1 3 10 30

Outputs matches/roster/<tag>/model.json and prints CV quality + best team per map.
"""
from __future__ import annotations

import argparse
import csv
import itertools
import json
import math
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CHAMPS = ["ryth", "vesper_vale", "vendetta", "cassi_and_issac", "stellar", "prism",
          "marcella", "willow", "ren", "varg", "tavi"]
MAP_FEATURES = ["area", "elk_share", "easy_share", "contested", "near_share", "mean_da", "spawn_altar",
                "bush_density", "hole_density", "mono"]


# ---------------------------------------------------------------- features

def map_features(f: dict) -> dict:
    groups = f.get("group_list", [])
    tiles = max(1, f["w"] * f["h"])
    rate = lambda g: g["gems"] / max(1, g["resp"])
    total = sum(rate(g) for g in groups) or 1.0
    easy = sum(rate(g) for g in groups if g["elk"] == 0 and g["mono"] == 0)
    near = sum(rate(g) for g in groups if g["da"] <= 20)
    reach = [g for g in groups if g["da"] < 60000]
    return {
        "area": tiles / 10000.0,
        "elk_share": sum(g["elk"] > 0 for g in groups) / max(1, len(groups)),
        "easy_share": easy / total,
        "contested": sum(g["de"] < g["da"] for g in reach) / max(1, len(reach)),
        "near_share": near / total,
        "mean_da": sum(rate(g) * min(g["da"], 200) for g in reach) / total / 50.0,
        "spawn_altar": min(f.get("spawn_altar", 0), 200) / 50.0,
        "bush_density": f.get("bushes", 0) / tiles,
        "hole_density": f.get("holes", 0) / tiles,
        "mono": float(any(g["mono"] > 0 for g in groups)),
    }


class Standardizer:
    def __init__(self, rows: list[dict]):
        self.mu = {k: sum(r[k] for r in rows) / len(rows) for k in MAP_FEATURES}
        self.sd = {k: math.sqrt(sum((r[k] - self.mu[k]) ** 2 for r in rows) / len(rows)) or 1.0
                   for k in MAP_FEATURES}

    def __call__(self, r: dict) -> list[float]:
        return [(r[k] - self.mu[k]) / self.sd[k] for k in MAP_FEATURES]


def n_weights() -> int:
    return 2 + len(CHAMPS) * (1 + len(MAP_FEATURES))  # side bias, side*area, per-champion block


def team_vector(team: list[str], m: list[float]) -> list[float]:
    """Contribution of a team to the per-champion weight block."""
    v = [0.0] * (len(CHAMPS) * (1 + len(MAP_FEATURES)))
    stride = 1 + len(MAP_FEATURES)
    for c in team:
        i = CHAMPS.index(c) * stride
        v[i] += 1.0
        for j, x in enumerate(m):
            v[i + 1 + j] += x
    return v


PAIRS = [(a, b) for i, a in enumerate(CHAMPS) for b in CHAMPS[i + 1:]]  # 55 unordered pairs
PAIR_INDEX = {p: k for k, p in enumerate(PAIRS)}


def synergy_vector(team: list[str]) -> list[float]:
    v = [0.0] * len(PAIRS)
    for i, a in enumerate(team):
        for b in team[i + 1:]:
            k = PAIR_INDEX.get((a, b), PAIR_INDEX.get((b, a)))
            v[k] += 1.0
    return v


def matchup_vector(ours: list[str], theirs: list[str]) -> list[float]:
    """Antisymmetric: weight for (a beats b) with a before b in CHAMPS; mirrored pairs subtract."""
    v = [0.0] * len(PAIRS)
    for a in ours:
        for b in theirs:
            if a == b:
                continue
            if (a, b) in PAIR_INDEX:
                v[PAIR_INDEX[(a, b)]] += 1.0
            else:
                v[PAIR_INDEX[(b, a)]] -= 1.0
    return v


def game_vector(ours: list[str], theirs: list[str], side: int, m: list[float],
                synergy: bool = False, matchups: bool = False) -> list[float]:
    s = 1.0 if side == 0 else -1.0
    a, b = team_vector(ours, m), team_vector(theirs, m)
    x = [s, s * m[0]] + [p - q for p, q in zip(a, b)]
    if synergy:
        x += [p - q for p, q in zip(synergy_vector(ours), synergy_vector(theirs))]
    if matchups:
        x += matchup_vector(ours, theirs)
    return x


# ---------------------------------------------------------------- ridge (pure Python)

def solve(A: list[list[float]], b: list[float]) -> list[float]:
    n = len(b)
    M = [row[:] + [bb] for row, bb in zip(A, b)]
    for c in range(n):
        p = max(range(c, n), key=lambda r: abs(M[r][c]))
        M[c], M[p] = M[p], M[c]
        piv = M[c][c]
        if abs(piv) < 1e-12:
            continue
        inv = 1.0 / piv
        for r in range(n):
            if r != c and M[r][c] != 0.0:
                f = M[r][c] * inv
                Mr, Mc = M[r], M[c]
                for k in range(c, n + 1):
                    Mr[k] -= f * Mc[k]
    return [M[i][n] / M[i][i] if abs(M[i][i]) > 1e-12 else 0.0 for i in range(n)]


def ridge(X: list[list[float]], y: list[float], lam: float) -> list[float]:
    n = len(X[0])
    A = [[0.0] * n for _ in range(n)]
    b = [0.0] * n
    for x, t in zip(X, y):
        nz = [(i, v) for i, v in enumerate(x) if v != 0.0]
        for i, vi in nz:
            b[i] += vi * t
            Ai = A[i]
            for j, vj in nz:
                Ai[j] += vi * vj
    for i in range(n):
        A[i][i] += lam
    return solve(A, b)


def dot(w: list[float], x: list[float]) -> float:
    return sum(a * b for a, b in zip(w, x))


# ---------------------------------------------------------------- data

def load(tag: str) -> tuple[list[dict], dict]:
    """tag may join several datasets with '+', e.g. data1+data2."""
    rows = []
    feats: dict = {}
    for t in tag.split("+"):
        d = ROOT / "matches" / "roster" / t
        for p in sorted(d.glob("games*.csv")):
            with open(p) as fh:
                rows += list(csv.DictReader(fh))
        for p in sorted(d.glob("mapfeat*.json")):
            feats.update(json.loads(p.read_text()))
    rows = [r for r in rows if f"{r['map']}|{r['side']}" in feats and r["picks"] and r["opp_picks"]]
    return rows, feats


def export_header(model: dict) -> str:
    """C++ header consumed by bots/*/src/draft.hpp (HAVE_DRAFT_MODEL)."""
    F = len(model["map_features"])
    stride = 1 + F
    w = model["weights"]
    rows = []
    for k, c in enumerate(model["champs"]):
        block = w[2 + k * stride: 2 + (k + 1) * stride]
        rows.append("    {" + ", ".join(f"{x:.6f}f" for x in block) + "},  // " + c)
    fl = lambda xs: ", ".join(f"{x:.6f}f" for x in xs)
    return "\n".join([
        "#pragma once",
        f"// Generated by tools/fit_draft.py (lambda {model['lambda']}, leave-one-map-out R2 {model['cv_r2']:.3f}).",
        "// Features: " + ", ".join(model["map_features"]),
        "#include <array>",
        "namespace draft_model {",
        f"inline constexpr int n_features = {F};",
        "inline constexpr std::array champs{" + ", ".join(f"cambc::champion_draft::{c}" for c in model["champs"]) + "};",
        f"inline constexpr float mu[{F}] = {{{fl(model['mu'][k] for k in model['map_features'])}}};",
        f"inline constexpr float sd[{F}] = {{{fl(model['sd'][k] for k in model['map_features'])}}};",
        f"inline constexpr float weights[{len(model['champs'])}][{stride}] = {{",
        *rows,
        "};",
        "// Pair terms over unordered champion pairs (i<j in champs order), row-major upper triangle.",
        f"inline constexpr bool has_synergy = {'true' if model.get('synergy') else 'false'};",
        f"inline constexpr bool has_matchups = {'true' if model.get('matchups') else 'false'};",
        f"inline constexpr float synergy[{len(model['pairs'])}] = {{{fl(model.get('synergy') or [0.0] * len(model['pairs']))}}};",
        f"inline constexpr float matchups[{len(model['pairs'])}] = {{{fl(model.get('matchups') or [0.0] * len(model['pairs']))}}};",
        "} // namespace draft_model",
        "",
    ])


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--tag", default="data1")
    ap.add_argument("--lambdas", nargs="*", type=float, default=[1, 3, 10, 30, 100])
    ap.add_argument("--export", default=None, help="write draft_model_gen.hpp into this bot src dir")
    ap.add_argument("--synergy", action="store_true", help="add within-team pair terms")
    ap.add_argument("--matchups", action="store_true", help="add our-vs-their pair terms")
    args = ap.parse_args()

    rows, feats = load(args.tag)
    if not rows:
        raise SystemExit("no data yet")
    raw = {k: map_features(v) for k, v in feats.items()}
    std = Standardizer(list(raw.values()))
    mvec = {k: std(v) for k, v in raw.items()}
    maps = sorted({r["map"] for r in rows})

    def xy(rs):
        X, y = [], []
        for r in rs:
            X.append(game_vector(r["picks"].split("+"), r["opp_picks"].split("+"), int(r["side"]),
                                 mvec[f"{r['map']}|{r['side']}"], args.synergy, args.matchups))
            y.append(float(r["margin"]) / 1000.0)
        return X, y

    print(f"{len(rows)} games, {len({r['deck_id'] for r in rows})} decks, maps: {', '.join(maps)}")
    best_lam, best_score = None, -1e9
    for lam in args.lambdas:
        sse = sst = 0.0
        hits = n = 0
        for held in maps:
            Xtr, ytr = xy([r for r in rows if r["map"] != held])
            Xte, yte = xy([r for r in rows if r["map"] == held])
            w = ridge(Xtr, ytr, lam)
            for x, t in zip(Xte, yte):
                p = dot(w, x)
                sse += (p - t) ** 2
                sst += t * t
                hits += (p > 0) == (t > 0)
                n += 1
        r2 = 1 - sse / sst
        print(f"lambda {lam:>6}: leave-one-map-out R2 {r2:+.3f}  sign accuracy {hits / n:.3f}")
        if r2 > best_score:
            best_lam, best_score = lam, r2

    X, y = xy(rows)
    w = ridge(X, y, best_lam)
    stride = 1 + len(MAP_FEATURES)
    print(f"\nfitted on all data, lambda {best_lam}. champion base values (margin/1000 per member):")
    for c in sorted(CHAMPS, key=lambda c: -w[2 + CHAMPS.index(c) * stride]):
        i = 2 + CHAMPS.index(c) * stride
        top = sorted(zip(MAP_FEATURES, w[i + 1:i + stride]), key=lambda t: -abs(t[1]))[:2]
        print(f"  {c:<16}{w[i]:+.3f}   strongest map effects: " + ", ".join(f"{k} {v:+.3f}" for k, v in top))

    print("\nbest team per map (side 0), vs main-v3's deck:")
    v3 = ["tavi", "stellar", "varg", "cassi_and_issac", "ryth"]
    for k in sorted(k for k in mvec if k.endswith("|0")):
        team = feats[k]["team"]
        m = mvec[k]
        val = lambda t: dot(w[2:], team_vector(list(t), m))
        best = max(itertools.combinations(CHAMPS, team), key=val)
        print(f"  {k[:-2]:<10} team {team}: {'+'.join(best):<55} {val(best):+.3f}  (v3 {val(v3[:team]):+.3f})")

    base_len = n_weights()
    extra = w[base_len:]
    model = {"lambda": best_lam, "cv_r2": best_score, "champs": CHAMPS, "map_features": MAP_FEATURES,
             "mu": std.mu, "sd": std.sd, "weights": w[:base_len], "pairs": PAIRS,
             "synergy": extra[:len(PAIRS)] if args.synergy else None,
             "matchups": (extra[len(PAIRS):] if args.synergy else extra) if args.matchups else None}
    if args.synergy:
        top = sorted(zip(PAIRS, model["synergy"]), key=lambda t: -t[1])
        print("\nbest / worst synergies:", [f"{a}+{b} {v:+.3f}" for (a, b), v in top[:3]],
              [f"{a}+{b} {v:+.3f}" for (a, b), v in top[-3:]])
    if args.matchups:
        top = sorted(zip(PAIRS, model["matchups"]), key=lambda t: -abs(t[1]))[:6]
        print("strongest matchups (first beats second if +):", [f"{a}>{b} {v:+.3f}" for (a, b), v in top])
    out = ROOT / "matches" / "roster" / args.tag / "model.json"
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(model, indent=1))
    print(f"\nmodel -> {out.relative_to(ROOT)}")
    if args.export:
        hdr = Path(args.export) / "draft_model_gen.hpp"
        hdr.write_text(export_header(model))
        print(f"header -> {hdr}")


if __name__ == "__main__":
    main()
