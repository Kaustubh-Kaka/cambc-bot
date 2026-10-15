#!/usr/bin/env python3
"""Round-2 deck list for the roster model: focus games around each map's strongest teams.

Random decks (round 1) spend most games on weak champions. Here the round-1 model ranks every
team per (map, side) and we keep, per map:
  * the top --top teams,
  * the best --swaps one-champion swaps of the top 2 teams (local refinement),
plus --random uniformly random decks so the model keeps seeing the whole space.
A team of size t becomes a 5-deck: the team (best member first) then greedy fill, so the first t
picks reproduce the team on every map with that team size.

  python3 tools/round2_decks.py --model-tag data1 --out matches/roster/data2/decks-in.json
  python3 tools/roster_data.py --tag data2 --decks-file matches/roster/data2/decks-in.json
"""
from __future__ import annotations

import argparse
import itertools
import json
import random
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import fit_draft as fd  # noqa: E402

ROOT = fd.ROOT


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--model-tag", default="data1")
    ap.add_argument("--top", type=int, default=10)
    ap.add_argument("--swaps", type=int, default=8)
    ap.add_argument("--random", type=int, default=40)
    ap.add_argument("--seed", type=int, default=2027)
    ap.add_argument("--out", default="matches/roster/data2/decks-in.json")
    args = ap.parse_args()

    d = ROOT / "matches" / "roster" / args.model_tag
    model = json.loads((d / "model.json").read_text())
    _, feats = fd.load(args.model_tag)
    w = model["weights"][2:]
    syn = model.get("synergy") or [0.0] * len(fd.PAIRS)
    mu, sd = model["mu"], model["sd"]

    def mvec(f: dict) -> list[float]:
        r = fd.map_features(f)
        return [(r[k] - mu[k]) / sd[k] for k in fd.MAP_FEATURES]

    def value(team, m) -> float:
        return fd.dot(w, fd.team_vector(list(team), m)) + fd.dot(syn, fd.synergy_vector(list(team)))

    def to_deck(team, m) -> tuple[str, ...]:
        rest = list(team)
        deck: list[str] = []
        while rest:  # order members so each prefix is as strong as possible
            c = max(rest, key=lambda c: value(deck + [c], m))
            deck.append(c)
            rest.remove(c)
        while len(deck) < 5:
            c = max((c for c in fd.CHAMPS if c not in deck), key=lambda c: value(deck + [c], m))
            deck.append(c)
        return tuple(deck)

    decks: dict[tuple[str, ...], str] = {}
    for k in sorted(feats):
        t, m = feats[k]["team"], mvec(feats[k])
        ranked = sorted(itertools.combinations(fd.CHAMPS, t), key=lambda tm: -value(tm, m))
        for team in ranked[:args.top]:
            decks.setdefault(to_deck(team, m), f"top:{k}")
        nbrs = set()
        for team in ranked[:2]:
            for out in team:
                for inn in fd.CHAMPS:
                    if inn not in team:
                        nbrs.add(tuple(sorted(set(team) - {out} | {inn})))
        nbrs -= set(ranked[:args.top])
        for team in sorted(nbrs, key=lambda tm: -value(tm, m))[:args.swaps]:
            decks.setdefault(to_deck(team, m), f"swap:{k}")
    rng = random.Random(args.seed)
    while sum(v == "random" for v in decks.values()) < args.random:
        decks.setdefault(tuple(rng.sample(fd.CHAMPS, 5)), "random")

    items = list(decks.items())
    rng.shuffle(items)  # mix origins so batch rivals are not near-duplicates
    out = ROOT / args.out
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps([list(dk) for dk, _ in items]))
    (out.with_suffix(".why.json")).write_text(json.dumps([why for _, why in items]))
    kinds = {}
    for _, why in items:
        kinds[why.split(":")[0]] = kinds.get(why.split(":")[0], 0) + 1
    print(f"{len(items)} decks -> {out.relative_to(ROOT)}  ({kinds})")


if __name__ == "__main__":
    main()
