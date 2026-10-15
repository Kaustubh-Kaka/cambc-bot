#!/usr/bin/env python3
"""Honest test of the draft model: leave-one-map-out, in real games.

For each map X: fit the roster model on data WITHOUT map X, build bots/lomo-<X> (main-bot src +
the model-driven draft from bots/main-dev/src/draft.hpp + that model), and play it on map X only,
both sides, against each opponent. This is what drafting on an unseen tournament map looks like.

  python3 tools/draft_lomo.py --tag data1 --opponents main-v3 d-tsr main-v2
  python3 tools/draft_lomo.py --tag data1 --in-sample      # also: one model fit on ALL maps
"""
from __future__ import annotations

import argparse
import shutil
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import fit_draft as fd  # noqa: E402
import harness  # noqa: E402

ROOT = harness.ROOT
SRC = ROOT / "bots" / "main-bot" / "src"
DRAFT_SRC = ROOT / "bots" / "main-dev" / "src" / "draft.hpp"


def fit_model(rows: list[dict], feats: dict, lam: float, synergy: bool, matchups: bool) -> dict:
    raw = {k: fd.map_features(v) for k, v in feats.items()}
    std = fd.Standardizer(list(raw.values()))
    mvec = {k: std(v) for k, v in raw.items()}
    X = [fd.game_vector(r["picks"].split("+"), r["opp_picks"].split("+"), int(r["side"]),
                        mvec[f"{r['map']}|{r['side']}"], synergy, matchups) for r in rows]
    y = [float(r["margin"]) / 1000.0 for r in rows]
    w = fd.ridge(X, y, lam)
    base = fd.n_weights()
    extra = w[base:]
    P = len(fd.PAIRS)
    return {"lambda": lam, "cv_r2": float("nan"), "champs": fd.CHAMPS, "map_features": fd.MAP_FEATURES,
            "mu": std.mu, "sd": std.sd, "weights": w[:base], "pairs": fd.PAIRS,
            "synergy": extra[:P] if synergy else None,
            "matchups": (extra[P:] if synergy else extra) if matchups else None}


def make_bot(name: str, model: dict) -> str:
    dst = ROOT / "bots" / name / "src"
    dst.mkdir(parents=True, exist_ok=True)
    for f in SRC.iterdir():
        if f.is_file() and f.name not in ("draft_model_gen.hpp", "draft.hpp"):
            shutil.copy2(f, dst / f.name)
    shutil.copy2(DRAFT_SRC, dst / "draft.hpp")
    (dst / "draft_model_gen.hpp").write_text(fd.export_header(model))
    harness.build(name)
    return name


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--tag", default="data1")
    ap.add_argument("--opponents", nargs="*", default=["main-v3", "d-tsr", "main-v2"])
    ap.add_argument("--lam", type=float, default=1000)
    ap.add_argument("--no-synergy", action="store_true")
    ap.add_argument("--no-matchups", action="store_true")
    ap.add_argument("--jobs", type=int, default=8)
    ap.add_argument("--in-sample", action="store_true", help="also test one model fit on all maps")
    args = ap.parse_args()

    rows, feats = fd.load(args.tag)
    maps = sorted({r["map"] for r in rows})
    syn, mat = not args.no_synergy, not args.no_matchups
    print(f"{len(rows)} games; lambda {args.lam}, synergy {syn}, matchups {mat}")

    variants = {}
    for m in maps:
        held = [r for r in rows if r["map"] != m]
        hfeats = {k: v for k, v in feats.items() if not k.startswith(m + "|")}
        variants[f"lomo-{m}"] = (fit_model(held, hfeats, args.lam, syn, mat), [m])
    if args.in_sample:
        variants["lomo-all"] = (fit_model(rows, feats, args.lam, syn, mat), maps)

    with ThreadPoolExecutor(max_workers=4) as pool:
        list(pool.map(lambda kv: make_bot(kv[0], kv[1][0]), variants.items()))
    for opp in args.opponents:
        harness.build(opp)

    out = ROOT / "matches" / "lomo" / args.tag
    games = []
    for name, (_, test_maps) in variants.items():
        for opp in args.opponents:
            for m in test_maps:
                for side in (0, 1):
                    games.append((name, opp, harness.Game(m, side, 0, out / f"{name}-{opp}-{m}-s{side}")))
    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        results = list(pool.map(lambda t: (t[0], t[1], harness.play(t[2], t[0], t[1], None, None, 300, False)), games))

    def report(label: str, sel):
        rs = [g for n, o, g in results if sel(n, o) and g.ok]
        if not rs:
            return
        w = sum(g.outcome == "win" for g in rs)
        mg = sum(g.our_gems - g.opp_gems for g in rs) / len(rs)
        print(f"{label:<34} {w:>3}/{len(rs):<3} {100 * w / len(rs):5.1f}%  margin {mg:+7.1f}")

    print("\nleave-one-map-out draft (each map uses a model that never saw it):")
    for opp in args.opponents:
        report(f"  vs {opp}", lambda n, o, opp=opp: o == opp and n != "lomo-all")
    for m in maps:
        report(f"    {m}", lambda n, o, m=m: n == f"lomo-{m}")
    if args.in_sample:
        print("in-sample draft (one model fit on all maps):")
        for opp in args.opponents:
            report(f"  vs {opp}", lambda n, o, opp=opp: o == opp and n == "lomo-all")
    picks: dict = {}
    for n, o, g in results:
        if g.ok and n != "lomo-all":
            picks.setdefault(g.map, set()).add(g.our_draft)
    print("\npicked teams per map:")
    for m in sorted(picks):
        print(f"  {m:<10} " + " | ".join(sorted(picks[m])))


if __name__ == "__main__":
    main()
