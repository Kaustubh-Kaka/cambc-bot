#!/usr/bin/env python3
"""Paired comparison of two bots on held-out map variants (maps_var/<map>/<map>-vNN.map26a, never used for
training when NN >= 15: map_tune trains on v00.. and validates on the next few) against a set of opponents.

  python3 tools/heldout.py dev-x main-v14 [--variants 15-19] [--opps opp-rep2-ward ..] [--shard 0/2]
"""
from __future__ import annotations

import argparse
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness  # noqa: E402
import pool_eval  # noqa: E402

ROOT = harness.ROOT


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("cand")
    ap.add_argument("base")
    ap.add_argument("--variants", default="15-19")
    ap.add_argument("--opps", nargs="*", default=["opp-rep2-ward", "opp-rep2-tank", "main-v12", "opp-meta4"])  # hardest of pool v4
    ap.add_argument("--maps", nargs="*", help="only these maps (default: all)")
    ap.add_argument("--originals", action="store_true", help="also play the original maps/<map>.map26a")
    ap.add_argument("--jobs", type=int, default=8)
    ap.add_argument("--shard", default="0/1", help="i/n: play every n-th game (split across machines)")
    args = ap.parse_args()
    lo, hi = map(int, args.variants.split("-"))
    si, sn = map(int, args.shard.split("/"))
    maps = sorted(p for d in sorted((ROOT / "maps_var").iterdir()) if d.is_dir()
                  for p in d.glob("*.map26a") if lo <= int(p.stem.rsplit("-v", 1)[1]) <= hi
                  and (not args.maps or d.name in args.maps))
    if args.originals:
        maps += [ROOT / "maps" / f"{m}.map26a" for m in (args.maps or sorted(d.name for d in (ROOT / "maps_var").iterdir()))]
    for b in (args.cand, args.base):
        harness.fresh_results(b, ROOT / "matches" / "heldout" / b)
    for b in {args.cand, args.base, *args.opps}:
        harness.build(b)
    games = [(b, o, m, s) for m in maps for o in args.opps for s in (0, 1) for b in (args.cand, args.base)]
    games = games[si::sn]
    out = ROOT / "matches" / "heldout"

    def run(t):
        b, o, m, s = t
        g = harness.Game(str(m), s, 0, out / b / f"{o}-{m.stem}-s{s}")
        if harness.find_stats(g.outdir) is None:
            harness.play(g, b, o, None, None, 900, False)
        return t, pool_eval.read_game(g.outdir, s)

    with ThreadPoolExecutor(args.jobs) as ex:
        res = dict(ex.map(run, games))
    win = {t: bool(r and r["win"]) for t, r in res.items()}
    keys = {(o, m, s) for _, o, m, s in games}
    a = sum(win.get((args.cand, *k), False) for k in keys)
    b = sum(win.get((args.base, *k), False) for k in keys)
    aw = sum(win.get((args.cand, *k), False) and not win.get((args.base, *k), False) for k in keys)
    bw = sum(win.get((args.base, *k), False) and not win.get((args.cand, *k), False) for k in keys)
    print(f"{len(keys)} held-out (opponent, variant, side) games: {args.cand} {a}  {args.base} {b}  "
          f"discordant {aw}/{bw}  sign test p = {pool_eval.sign_test(aw, bw):.3f}")


if __name__ == "__main__":
    main()
