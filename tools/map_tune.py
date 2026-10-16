#!/usr/bin/env python3
"""Per-map tuning: one separable CMA-ES per pool map, run in lockstep, scored on that map's variants.

The platform's maps are fixed, so a deck/parameter set only has to work on its own map. A single
(map, side, opponent) game is deterministic, so the score of a candidate on map m is averaged over
generated variants of m (tools/map_variants.py: bush/wall edits, same camps) to avoid fitting one
game trajectory. Candidate k of every map's ES is packed into one bot (bots/mt-<k>) through
map_table_gen.hpp, so a generation costs lam builds, not lam x maps.

Validation: each map's best is re-scored against the defaults on held-out variants and the original
map, with a different opponent set. Only maps where it wins by --accept-delta are written to the final
table: matches/maptune/<tag>/map_table_gen.hpp (copy into bots/main-bot/src to adopt).

Speed: racing (stage 1 = --race-variants variants vs the first opponent for every candidate; only the
--race-top best per map get the full set), a per-game cache shared by both stages and validation, and
per-map early stopping (--patience). Sharding: run disjoint --maps subsets (other machines, or here with
distinct --cand-prefix), then --merge their tags.

  python3 tools/map_variants.py --n 20                         # once
  ~/miniconda3/envs/battlecode/bin/python tools/map_tune.py --tag mt2 [--gens 12] [--resume]
  ... --tag mt2a --maps collision corners elkring expanse packs   # shard A (machine 1)
  ... --tag mt2b --maps interlock lanes monolith rows             # shard B (machine 2)

mt1 (main-v8's table) used decks 0-5, builds 8/4/7/0 and opponents meta2/meta1/main-v6. mt2 adds four
platform decks, build 6, and trains against the replica opponents (defaults below).
  ... --tag mt2 --merge mtA mtB                                   # join shard tables
"""
from __future__ import annotations

import argparse
import json
import shutil
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness  # noqa: E402
from train_es import SepCMA, Spec  # noqa: E402

ROOT = harness.ROOT
SRC = ROOT / "bots" / "main-bot" / "src"

# Map ids (mapcache::Cache::id(), logged as `mapid` telemetry; identical on all variants of a map).
MAP_IDS = {"collision": 240243781, "corners": 974809704, "elkring": 2888846047, "expanse": 1345376091,
           "interlock": 1783284733, "lanes": 2820246473, "monolith": 1619486347, "packs": 809668671,
           "rows": 1041958751,
           # map pool update 2026-10-16
           "ambush": 3282922483, "contest": 3310487349, "eight": 3365212933, "fragment": 1742898123,
           "pilgrimage": 3528230813, "rushbait-v2": 4224382511, "stampede": 3414070736, "swirl": 1674900157}

# Deck options (index = the `deck` choice). 3-champion maps play the first three picks.
DECKS = [
    "tavi stellar ryth prism varg",          # main-v5..v7
    "varg stellar ryth tavi prism",
    "tavi stellar vesper_vale varg prism",   # opp-k1
    "vendetta stellar ryth varg willow",     # opp-meta1 (platform meta)
    "cassi_and_issac stellar varg tavi ryth",  # opp-meta2 (platform meta)
    "varg stellar tavi ryth prism",
    # mt2: decks of platform teams that beat us (replay_units.py, STRATEGY 7l); on 3-champion maps
    # (collision, packs, expanse) only the first three play.
    "varg tavi ryth stellar prism",          # varg+tavi+ryth trio
    "vendetta stellar ryth varg tavi",       # vendetta+stellar+ryth trio
    "varg ryth ren tavi prism",              # opp-rep-tank
    "varg tavi ryth vendetta ren",           # opp-rep-ward
]
# build options (index = the `build` choice), written as p.build_force (v11+ code; overrides the generic build).
# 12 = Jungle -> Power main stat -> Durability hp (v11 default), 13/10 = damage first, 8/4/7 = health builds.
BUILDS = [12, 8, 4, 13, 10, 7]

SPACE = [
    Spec("deck", 0, len(DECKS) - 1, 0, "choice"),
    Spec("build", 0, len(BUILDS) - 1, 0, "choice"),
    Spec("bag_cap", 5, 60, 16, "int"),
    Spec("bank_detour", 0, 20, 4, "int"),
    Spec("coop_bonus", 1.0, 4.0, 2.1199),
    Spec("recall_frac", 0.15, 0.90, 0.6851),
    Spec("retreat_frac", 0.02, 0.50, 0.1398),
    Spec("fight_ratio", 0.05, 1.6, 0.4),
    Spec("flee_frac", 0.0, 0.8, 0.5426),
    Spec("threat_radius", 3, 9, 5, "int"),
    Spec("disengage_ratio", 0.0, 1.2, 0.6),
    Spec("bag_cap_safe", 0, 100, 70, "int"),   # v11: bank threshold while no enemy seen recently
    Spec("gold_weight", 0.0, 0.6, 0.1),        # v11: value of gold vs gems in target choice
]
DEFAULTS = {s.name: s.default for s in SPACE}


def load_defaults() -> None:
    """Start every map's search from the generic bot: values from SRC/params_gen.hpp where present."""
    import dataclasses
    import re
    pg = SRC / "params_gen.hpp"
    vals = dict(re.findall(r"p\.(\w+) = ([-\d.]+)f?;", pg.read_text())) if pg.exists() else {}
    for i, sp in enumerate(SPACE):
        if sp.name == "build":
            b = int(vals.get("build_force", -1))
            b = b if b >= 0 else int(vals.get("build_variant", BUILDS[0]))
            if b in BUILDS:
                SPACE[i] = dataclasses.replace(sp, default=BUILDS.index(b))
        elif sp.name in vals:
            v = float(vals[sp.name])
            SPACE[i] = dataclasses.replace(sp, default=v if sp.kind == "float" else int(v))
    DEFAULTS.clear()
    DEFAULTS.update({sp.name: sp.default for sp in SPACE})


def decode(u) -> dict:
    return {s.name: s.decode(x) for s, x in zip(SPACE, u)}


def entry(map_name: str, p: dict) -> str:
    sets = [f"p.build_force = {BUILDS[p['build']]};"]
    for s in SPACE[2:]:
        v = p[s.name]
        sets.append(f"p.{s.name} = {v}f;" if s.kind == "float" else f"p.{s.name} = {int(v)};")
    deck = ", ".join(f"cambc::champion_draft::{c}" for c in DECKS[p["deck"]].split())
    return (f"    {{{MAP_IDS[map_name]}u, [](Params& p) {{ {' '.join(sets)} }},  // {map_name}\n"
            f"     {{{deck}}}, 5}},\n")


def table(params: dict[str, dict]) -> str:
    body = "".join(entry(m, p) for m, p in sorted(params.items()))
    return ("#pragma once\n// Generated by tools/map_tune.py: per-map parameter overrides and decks.\n"
            "inline constexpr MapEntry map_table[] = {\n" + (body or "    {0u, nullptr, {}, 0},\n") + "};\n")


CAND_PREFIX = "mt"  # --cand-prefix: lets several shards run on one machine
_built: dict[str, str] = {}  # bot name -> table text it was built with (skip identical rebuilds)


def prepare(name: str, params: dict[str, dict]) -> str:
    text = table(params)
    if _built.get(name) == text:
        return name
    dst = ROOT / "bots" / name / "src"
    dst.mkdir(parents=True, exist_ok=True)
    for f in SRC.iterdir():
        if f.is_file() and f.name != "map_table_gen.hpp":
            shutil.copy2(f, dst / f.name)
    (dst / "map_table_gen.hpp").write_text(text)
    cc = SRC.parent / "compile_commands.json"  # cambc detects the bot's language from it
    if cc.exists() and not (dst.parent / cc.name).exists():
        shutil.copy2(cc, dst.parent / cc.name)
    harness.build(name)
    _built[name] = text
    return name


def pkey(m: str, p: dict) -> str:
    return m + "|" + json.dumps(p, sort_keys=True)


class Scorer:
    """Per-game cache keyed by (map, params, map file, opponent, side): racing stage-1 games are reused
    by the full evaluation, and validation games by later runs. Games are deterministic."""

    def __init__(self, out: Path, jobs: int, cache: dict):
        self.out, self.jobs, self.cache = out, jobs, cache

    @staticmethod
    def gkey(m, p, f, o, s) -> str:
        return f"{pkey(m, p)}|{Path(f).name}|{o}|{s}"

    def ensure(self, cands: list[dict[str, dict]], plan: list[tuple[int, str, list, list]]) -> None:
        """Play every uncached game of plan = [(k, map, files, opps)] with bot <prefix>-k (built from cands[k])."""
        games = [(k, m, o, f, s) for k, m, files, opps in plan for o in opps for f in files for s in (0, 1)
                 if self.gkey(m, cands[k][m], f, o, s) not in self.cache]
        need = sorted({g[0] for g in games})
        with ThreadPoolExecutor(max_workers=self.jobs) as pool:
            list(pool.map(lambda k: prepare(f"{CAND_PREFIX}-{k}", cands[k]), need))

        def play(t):
            k, m, o, f, s = t
            g = harness.play(harness.Game(str(f), s, 0, self.out / "games" / f"{k}-{Path(f).stem}-{o}-s{s}"),
                             f"{CAND_PREFIX}-{k}", o, None, None, 300, False)
            for r in g.outdir.glob("*.repl26a"):
                r.unlink()
            return t, g

        with ThreadPoolExecutor(max_workers=self.jobs) as pool:
            for (k, m, o, f, s), g in pool.map(play, games):
                self.cache[self.gkey(m, cands[k][m], f, o, s)] = (
                    [int(g.outcome == "win"), g.our_gems - g.opp_gems] if g.ok else None)

    def score(self, m: str, p: dict, files: list, opps: list) -> dict:
        rs = [self.cache.get(self.gkey(m, p, f, o, s)) for o in opps for f in files for s in (0, 1)]
        rs = [r for r in rs if r]
        if not rs:
            return {"fitness": -1.0, "win": 0.0, "margin": -1000.0, "n": 0}
        a = np.array(rs, dtype=float)
        win, margin = a[:, 0].mean(), a[:, 1].mean()
        return {"fitness": float(win + 0.5 * margin / 1000), "win": float(win), "margin": float(margin), "n": len(rs)}


def merge(tags: list[str], out: Path) -> None:
    """Shards (--maps subsets, possibly on other machines): join their accepted maps into one table."""
    best, val, accepted = {}, [{}, {}], {}
    for t in tags:
        b = json.loads((ROOT / "matches" / "maptune" / t / "best.json").read_text())
        best.update(b["best"])
        for i in (0, 1):
            val[i].update(b["val"][i])
        for m in b["accepted"]:
            accepted[m] = b["best"][m]["params"]
    out.mkdir(parents=True, exist_ok=True)
    (out / "map_table_gen.hpp").write_text(table(accepted))
    (out / "best.json").write_text(json.dumps({"best": best, "val": val, "accepted": sorted(accepted)}, indent=1))
    print(f"merged {tags}: accepted {sorted(accepted)} -> {out / 'map_table_gen.hpp'}")


def main() -> None:
    global SRC, CAND_PREFIX
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--tag", default="mt1")
    ap.add_argument("--gens", type=int, default=12)
    ap.add_argument("--lam", type=int, default=8)
    ap.add_argument("--sigma", type=float, default=0.2)
    ap.add_argument("--maps", nargs="*", default=sorted(MAP_IDS), help="shard: a subset of maps (see --merge)")
    ap.add_argument("--train-variants", type=int, default=8, help="variants v00.. used for search")
    ap.add_argument("--val-variants", type=int, default=8, help="next variants (plus the original) for validation")
    ap.add_argument("--opponents", nargs="*", default=["opp-rep-ward", "main-v10", "opp-rep-tank"],
                    help="training opponents; the first is the racing opponent")
    ap.add_argument("--val-opponents", nargs="*",
                    default=["opp-meta4", "opp-rep-gank", "opp-hunter", "opp-locker", "main-v7"])
    ap.add_argument("--accept-delta", type=float, default=0.03)
    ap.add_argument("--race-variants", type=int, default=3,
                    help="racing stage 1: every candidate plays this many variants vs the first opponent (0 = off)")
    ap.add_argument("--race-top", type=int, default=3, help="racing: fully evaluate this many candidates per map")
    ap.add_argument("--patience", type=int, default=3, help="stop a map after this many gens without a new best")
    ap.add_argument("--jobs", type=int, default=8)
    ap.add_argument("--resume", action="store_true")
    ap.add_argument("--cand-prefix", default="mt", help="candidate bots bots/<prefix>-k (one per shard on a machine)")
    ap.add_argument("--merge", nargs="+", metavar="TAG", help="join the best.json of these shard tags into --tag")
    ap.add_argument("--src", default=str(SRC), help="bot dir or its src/ to copy (needs the map_table code)")
    a = ap.parse_args()
    out = ROOT / "matches" / "maptune" / a.tag
    if a.merge:
        merge(a.merge, out)
        return
    CAND_PREFIX = a.cand_prefix
    SRC = Path(a.src) / "src" if (Path(a.src) / "src").is_dir() else Path(a.src)
    load_defaults()
    print("defaults from", SRC / "params_gen.hpp", DEFAULTS, flush=True)

    out.mkdir(parents=True, exist_ok=True)
    for o in dict.fromkeys(a.opponents + a.val_opponents):
        harness.build(o)
    var = {m: sorted((ROOT / "maps_var" / m).glob(f"{m}-v*.map26a")) for m in a.maps}
    for m, v in var.items():
        if len(v) < a.train_variants + a.val_variants:
            sys.exit(f"{m}: only {len(v)} variants; run tools/map_variants.py --n {a.train_variants + a.val_variants}")
    train = {m: v[:a.train_variants] for m, v in var.items()}
    val = {m: v[a.train_variants:a.train_variants + a.val_variants] + [ROOT / "maps" / f"{m}.map26a"] for m, v in var.items()}

    cache_path, state_path = out / "games.json", out / "state.json"
    cache = json.loads(cache_path.read_text()) if cache_path.exists() else {}
    sc = Scorer(out, a.jobs, cache)
    es = {m: SepCMA([s.encode(s.default) for s in SPACE], a.sigma, a.lam, seed=i + 1) for i, m in enumerate(a.maps)}
    stale = {m: 0 for m in a.maps}
    start = 0
    full = lambda m, p: sc.score(m, p, train[m], a.opponents)  # noqa: E731
    if a.resume and state_path.exists():
        st = json.loads(state_path.read_text())
        for m in a.maps:
            es[m].load(st["es"][m])
        best, start = st["best"], st["gen"]
        stale.update(st.get("stale", {}))
    else:
        dflt = [{m: DEFAULTS for m in a.maps}]
        sc.ensure(dflt, [(0, m, train[m], a.opponents) for m in a.maps])
        best = {m: {**full(m, DEFAULTS), "params": DEFAULTS} for m in a.maps}
        print("defaults: " + "  ".join(f"{m[:5]} {best[m]['fitness']:.2f}" for m in a.maps), flush=True)

    for gen in range(start, a.gens):
        active = [m for m in a.maps if stale[m] < a.patience]
        if not active:
            print("all maps stopped (patience)", flush=True)
            break
        t0 = time.time()
        asks = {m: es[m].ask() for m in active}
        # Inactive maps keep their best in every candidate bot, so those entries never trigger games.
        cands = [{m: (decode(asks[m][0][k]) if m in asks else best[m]["params"]) for m in a.maps} for k in range(a.lam)]
        race = 0 < a.race_variants < a.train_variants
        if race:  # stage 1: a few variants vs the hardest opponent, every candidate
            r_files = {m: train[m][:a.race_variants] for m in active}
            sc.ensure(cands, [(k, m, r_files[m], a.opponents[:1]) for k in range(a.lam) for m in active])
            stage1 = {m: [sc.score(m, cands[k][m], r_files[m], a.opponents[:1])["fitness"] for k in range(a.lam)]
                      for m in active}
            finalists = {m: list(np.argsort(stage1[m])[::-1][:a.race_top]) for m in active}
        else:
            finalists = {m: list(range(a.lam)) for m in active}
        sc.ensure(cands, [(int(k), m, train[m], a.opponents) for m in active for k in finalists[m]])
        n_games = 0
        for m in active:
            res = {int(k): full(m, cands[int(k)][m]) for k in finalists[m]}
            # Ranking only matters to CMA: non-finalists rank below finalists, in stage-1 order.
            scores = [res[k]["fitness"] if k in res else stage1[m][k] - 10.0 for k in range(a.lam)]
            es[m].tell(asks[m][1], scores)
            kb = max(res, key=lambda k: res[k]["fitness"])
            if res[kb]["fitness"] > best[m]["fitness"]:
                best[m] = {**res[kb], "params": cands[kb][m]}
                stale[m] = 0
            else:
                stale[m] += 1
            n_games += sum(r["n"] for r in res.values())
        cache_path.write_text(json.dumps(cache))
        state_path.write_text(json.dumps({"es": {m: es[m].state() for m in a.maps}, "best": best, "gen": gen + 1,
                                          "stale": stale}))
        print(f"gen {gen + 1:2d} {time.time() - t0:4.0f}s  " + "  ".join(
            f"{m[:5]} {best[m]['fitness']:.2f}{'' if stale[m] < a.patience else '*'}" for m in a.maps), flush=True)

    # Validation: best vs defaults on held-out variants + original, other opponents.
    vc = [{m: best[m]["params"] for m in a.maps}, {m: DEFAULTS for m in a.maps}]
    sc.ensure(vc, [(k, m, val[m], a.val_opponents) for k in (0, 1) for m in a.maps])
    cache_path.write_text(json.dumps(cache))
    rv = [{m: sc.score(m, vc[k][m], val[m], a.val_opponents) for m in a.maps} for k in (0, 1)]
    accepted = {}
    print(f"{'map':<10} {'train best':>10} {'val best':>9} {'val dflt':>9}  verdict  params")
    for m in a.maps:
        vb, vd = rv[0][m], rv[1][m]
        ok = vb["fitness"] > vd["fitness"] + a.accept_delta
        if ok:
            accepted[m] = best[m]["params"]
        p = best[m]["params"]
        print(f"{m:<10} {best[m]['fitness']:>10.3f} {vb['fitness']:>9.3f} {vd['fitness']:>9.3f}  {'ACCEPT' if ok else 'reject':<7} "
              f"deck={p['deck']} build={BUILDS[p['build']]} " + " ".join(f"{s.name}={p[s.name]}" for s in SPACE[2:]))
    (out / "map_table_gen.hpp").write_text(table(accepted))
    (out / "best.json").write_text(json.dumps({"best": best, "val": rv, "accepted": sorted(accepted)}, indent=1))
    print(f"-> {out / 'map_table_gen.hpp'} ({len(accepted)} maps)")


if __name__ == "__main__":
    main()
