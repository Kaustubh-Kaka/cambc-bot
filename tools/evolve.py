#!/usr/bin/env python3
"""Island-model genetic search over main-bot parameters, with a CMA-ES fallback and paired validation.

Genome: the GENES table (flags, ints, floats, choices) in blocks of related parameters. A candidate is
bots/<prefix>-k = main-bot source + params_gen.hpp (main-bot's own values, then the genome's).
Genes never include keys of the per-map table (map_table_gen.hpp), which would override them.

Each generation (both algorithms share this):
  * every individual is scored on the same games: each map's variant for this generation (a different one
    each generation, so nothing fits one fixed game) x both sides x the opponents;
  * racing: everyone plays the first --race-opps opponents; only the top --race-top fraction play the rest;
  * opponents = --opponents + this island's hall of fame (the last --hof generation winners, as bots).
GA (--algo ga): elitism, tournament selection, uniform crossover per gene block, mutation (Gaussian for
numbers with a shrinking step, flips for flags, a new value for choices).
CMA (--algo cma): separable CMA-ES on the normalised genome (flags and choices binned), as train_es.

Islands (two machines that only share the git repo): each machine runs its own island (--island, a
different --seed). Every --migrate-every generations an island writes its best genomes to
search/<run>/<island>/migrants.json and imports the other islands' migrants.json files, if git has
brought any. Islands never wait for each other. Only the island's own directory is written, so commits
never conflict.

Validation (paired, shardable): the candidate and the baseline play the same held-out games
(validation variants + original maps, both sides, --val-opponents). Each game is paired; the decision
uses the discordant pairs (candidate won where the baseline lost, and vice versa) with a sign test.
Shards write search/<run>/validate/<name>-shard<i>of<n>.json; --report merges whatever shards exist.

  python3 tools/evolve.py search --run ev1 --island mac --seed 1 [--gens 15] [--algo ga|cma] [--resume]
  python3 tools/evolve.py search --run ev1 --island win --seed 2 ...
  python3 tools/evolve.py best --run ev1                              # best genome per island
  python3 tools/evolve.py validate --run ev1 --from mac --shard 0/2   # candidate = island mac's best
  python3 tools/evolve.py validate --run ev1 --from mac --report
  python3 tools/evolve.py export --run ev1 --from mac > params_snippet.txt
Standard library only (runs on the Windows laptop with plain python).
"""
from __future__ import annotations

import argparse
import hashlib
import json
import math
import random
import re
import shutil
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass, field
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness  # noqa: E402
from train_es import SepCMA  # noqa: E402

ROOT = harness.ROOT
SRC = ROOT / "bots" / "main-bot" / "src"
SEARCH = ROOT / "search"             # tracked in git: island state, migrants, validation results
LOCAL = ROOT / "matches" / "evolve"  # gitignored: per-game cache, game directories


@dataclass(frozen=True)
class Gene:
    name: str
    kind: str            # flag | int | float | choice
    lo: float = 0
    hi: float = 1
    default: float = 0
    block: str = ""
    values: tuple = ()   # choice values

    def clip(self, v):
        if self.kind == "flag":
            return int(bool(v))
        if self.kind == "choice":
            return v if v in self.values else self.default
        v = min(self.hi, max(self.lo, v))
        return int(round(v)) if self.kind == "int" else round(float(v), 4)

    def random(self, rng: random.Random):
        if self.kind == "flag":
            return rng.randint(0, 1)
        if self.kind == "choice":
            return rng.choice(self.values)
        return self.clip(rng.uniform(self.lo, self.hi))

    def mutate(self, v, rng: random.Random, step: float):
        if self.kind == "flag":
            return 1 - v
        if self.kind == "choice":
            others = [x for x in self.values if x != v]
            return rng.choice(others) if others else v
        return self.clip(v + rng.gauss(0, step * (self.hi - self.lo)))

    # Normalised [0, 1] encoding for CMA-ES.
    def encode(self, v) -> float:
        if self.kind == "flag":
            return 0.25 + 0.5 * v
        if self.kind == "choice":
            return (self.values.index(v) + 0.5) / len(self.values)
        return (v - self.lo) / (self.hi - self.lo)

    def decode(self, u: float):
        u = min(1.0, max(0.0, u))
        if self.kind == "flag":
            return int(u >= 0.5)
        if self.kind == "choice":
            return self.values[min(len(self.values) - 1, int(u * len(self.values)))]
        return self.clip(self.lo + u * (self.hi - self.lo))

    def literal(self, v) -> str:
        return f"{v}f" if self.kind == "float" or (self.kind == "choice" and isinstance(v, float)) else str(int(v))


# Defaults = main-v8 behaviour (every new feature off). Excludes map-table keys (bag_cap, bank_detour,
# coop_bonus, recall/retreat_frac, fight_ratio, flee_frac, threat_radius, disengage_ratio, build, deck).
GENES = [
    Gene("ward_mode", "flag", block="ward"),
    Gene("ward_every", "int", 1, 5, 2, "ward"),
    Gene("share_danger", "flag", block="danger"),
    Gene("danger_radius", "int", 3, 10, 6, "danger"),
    Gene("danger_fresh", "int", 2, 7, 4, "danger"),
    Gene("danger_min_enemies", "int", 1, 2, 2, "danger"),
    Gene("danger_penalty", "float", 0.0, 1.0, 0.5, "danger"),
    Gene("danger_leave", "flag", block="danger"),
    Gene("danger_allies", "int", 0, 3, 1, "danger"),
    Gene("fire_tribute", "flag", block="fire"),
    Gene("fire_margin", "float", 0.5, 2.0, 1.0, "fire"),
    Gene("fire_stun_ticks", "int", 0, 3, 1, "fire"),
    Gene("aggro_redirect", "flag", block="aggro"),
    Gene("aggro_min_str", "choice", default=60.0, block="aggro", values=(20.0, 60.0, 200.0)),
    Gene("endgame_bank", "flag", block="endgame"),
    Gene("endgame_guard", "flag", block="endgame"),
    Gene("hunt_bag", "int", 0, 40, 0, "hunt"),
    Gene("hunt_share", "float", 0.4, 0.9, 0.55, "hunt"),
    Gene("hunt_hp", "float", 0.3, 0.9, 0.5, "hunt"),
    Gene("hunt_radius", "int", 3, 8, 6, "hunt"),
    Gene("disengage_min_dist", "int", 2, 6, 3, "pvp"),
    Gene("join_radius", "int", 0, 6, 0, "pvp"),
    Gene("join_ratio", "float", 0.6, 1.5, 1.0, "pvp"),
]
GBY = {g.name: g for g in GENES}
DEFAULT = {g.name: g.default for g in GENES}
BLOCKS = sorted({g.block for g in GENES})

OPPONENTS = ["opp-rep-ward", "opp-meta4", "main-v10", "opp-rep-tank", "opp-meta3", "opp-hunter", "opp-locker", "main-v8"]
VAL_OPPONENTS = ["main-v6", "main-v7", "main-v8", "opp-locker", "opp-hunter", "opp-meta3", "opp-meta4", "opp-k2",
                 "opp-rep-tank", "opp-rep-ward", "opp-rep-gank"]   # = pool v3


def gkey(genome: dict) -> str:
    return json.dumps({k: genome[k] for k in sorted(genome)}, sort_keys=True)


def gid(genome: dict) -> str:
    return hashlib.sha1(gkey(genome).encode()).hexdigest()[:10]


# ---------------------------------------------------------------- bots

def base_lines() -> list[str]:
    """main-bot's own params_gen.hpp assignments (genes are appended after, so they win)."""
    pg = SRC / "params_gen.hpp"
    return [ln.rstrip() for ln in pg.read_text().splitlines() if ln.strip().startswith("p.")] if pg.exists() else []


def params_header(genome: dict) -> str:
    lines = ["#pragma once", "// Generated by tools/evolve.py: main-bot params + genome.",
             "inline constexpr Params P = [] {", "    Params p;"] + base_lines()
    lines += [f"    p.{n} = {GBY[n].literal(v)};" for n, v in sorted(genome.items())]
    return "\n".join(lines + ["    return p;", "}();", ""])


_built: dict[str, str] = {}


def build_bot(name: str, genome: dict) -> str:
    text = params_header(genome)
    if _built.get(name) == text and (ROOT / "bots" / name / ".cambc").exists():
        return name
    dst = ROOT / "bots" / name
    (dst / "src").mkdir(parents=True, exist_ok=True)
    for f in SRC.iterdir():
        if f.is_file() and f.name != "params_gen.hpp":
            shutil.copy2(f, dst / "src" / f.name)
    (dst / "src" / "params_gen.hpp").write_text(text)
    cc = SRC.parent / "compile_commands.json"  # cambc detects the bot's language from it
    if cc.exists():
        shutil.copy2(cc, dst / cc.name)
    harness.build(name)  # always build before playing: cambc run builds on demand and races in parallel
    _built[name] = text
    return name


# ---------------------------------------------------------------- games

def map_files(kind: str, gen: int, seed: int, n_train: int) -> dict[str, Path]:
    """One map file per map. train: variant (seed*7 + gen) % n_train; val handled by val_files()."""
    out = {}
    for m in sorted(p.stem for p in (ROOT / "maps").glob("*.map26a")):
        vs = sorted((ROOT / "maps_var" / m).glob(f"{m}-v*.map26a"))
        if len(vs) < n_train:
            sys.exit(f"maps_var/{m} has {len(vs)} variants; run tools/map_variants.py --n 20 (or git pull)")
        out[m] = vs[(seed * 7 + gen) % n_train]
    return out


def val_files(n_train: int, n_val: int) -> list[Path]:
    files = []
    for m in sorted(p.stem for p in (ROOT / "maps").glob("*.map26a")):
        vs = sorted((ROOT / "maps_var" / m).glob(f"{m}-v*.map26a"))
        files += vs[n_train:n_train + n_val] + [ROOT / "maps" / f"{m}.map26a"]
    return files


class Games:
    """Per-game result cache keyed by (bot params, map file, opponent, side): deterministic games."""

    def __init__(self, path: Path, jobs: int):
        self.path, self.jobs = path, jobs
        self.cache = json.loads(path.read_text()) if path.exists() else {}

    def save(self):
        self.path.parent.mkdir(parents=True, exist_ok=True)
        self.path.write_text(json.dumps(self.cache))

    @staticmethod
    def key(sig: str, f: Path, opp: str, side: int) -> str:
        return f"{sig}|{f.parent.name}/{f.name}|{opp}|{side}"

    def play(self, jobs: list[tuple[str, str, Path, str, int]], outdir: Path) -> None:
        """jobs = [(signature, bot, map file, opponent, side)]; plays uncached ones."""
        todo = [j for j in jobs if self.key(j[0], j[2], j[3], j[4]) not in self.cache]

        def run(j):
            sig, bot, f, opp, side = j
            d = outdir / f"{bot}-{f.stem}-{opp}-s{side}"
            g = harness.play(harness.Game(str(f), side, 0, d), bot, opp, None, None, 300, False)
            for r in d.glob("*.repl26a"):
                r.unlink()
            return j, g

        with ThreadPoolExecutor(max_workers=self.jobs) as pool:
            for (sig, bot, f, opp, side), g in pool.map(run, todo):
                self.cache[self.key(sig, f, opp, side)] = (
                    [int(g.outcome == "win"), g.our_gems - g.opp_gems] if g.ok else None)

    def result(self, sig: str, f: Path, opp: str, side: int):
        return self.cache.get(self.key(sig, f, opp, side))


def fitness(rs: list) -> dict:
    rs = [r for r in rs if r]
    if not rs:
        return {"fitness": -1.0, "win": 0.0, "margin": -1000.0, "n": 0}
    win = sum(r[0] for r in rs) / len(rs)
    margin = sum(r[1] for r in rs) / len(rs)
    return {"fitness": win + 0.5 * margin / 1000, "win": win, "margin": margin, "n": len(rs)}


# ---------------------------------------------------------------- search

@dataclass
class Island:
    run: str
    name: str
    seed: int
    algo: str
    pop: list = field(default_factory=list)       # genomes
    gen: int = 0
    hof: list = field(default_factory=list)       # [{"genome", "fitness", "gen"}]
    history: list = field(default_factory=list)   # per-gen summary
    imported: list = field(default_factory=list)  # ids of migrants already taken
    cma: dict | None = None

    @property
    def dir(self) -> Path:
        return SEARCH / self.run / self.name

    def save(self):
        self.dir.mkdir(parents=True, exist_ok=True)
        st = {k: getattr(self, k) for k in ("run", "name", "seed", "algo", "pop", "gen", "hof", "history", "imported", "cma")}
        (self.dir / "state.json").write_text(json.dumps(st, indent=1))

    @classmethod
    def load(cls, run: str, name: str):
        st = json.loads((SEARCH / run / name / "state.json").read_text())
        return cls(**st)


def tournament(scored: list, rng: random.Random, k: int = 3) -> dict:
    return max(rng.sample(scored, min(k, len(scored))), key=lambda s: s[1])[0]


def crossover(a: dict, b: dict, rng: random.Random) -> dict:
    pick = {blk: rng.random() < 0.5 for blk in BLOCKS}
    return {g.name: (a if pick[g.block] else b)[g.name] for g in GENES}


def mutate(x: dict, rng: random.Random, step: float, rate: float) -> dict:
    y = dict(x)
    for g in GENES:
        if rng.random() < rate:
            y[g.name] = g.mutate(y[g.name], rng, step)
    return y


def initial_population(n: int, rng: random.Random) -> list[dict]:
    pop = [dict(DEFAULT)]
    # One individual per feature block switched on (with defaults), then heavier random mutations.
    for blk in BLOCKS:
        g = dict(DEFAULT)
        for gene in GENES:
            if gene.block == blk and gene.kind == "flag":
                g[gene.name] = 1
        if blk == "hunt":
            g["hunt_bag"] = 25
        pop.append(g)
    while len(pop) < n:
        pop.append(mutate(dict(DEFAULT), rng, 0.3, 0.35))
    return pop[:n]


def migrate(isl: Island, rng: random.Random, k: int, scored: list) -> None:
    """Write our top k; import other islands' migrants (replacing our worst non-elites)."""
    top = [{"genome": g, "fitness": f, "id": gid(g), "gen": isl.gen} for g, f in scored[:k]]
    isl.dir.mkdir(parents=True, exist_ok=True)
    (isl.dir / "migrants.json").write_text(json.dumps({"island": isl.name, "gen": isl.gen, "migrants": top}, indent=1))
    incoming = []
    for p in sorted((SEARCH / isl.run).glob("*/migrants.json")):
        if p.parent.name == isl.name:
            continue
        try:
            data = json.loads(p.read_text())
        except json.JSONDecodeError:
            continue
        for m in data.get("migrants", []):
            if m["id"] not in isl.imported and m["id"] not in {gid(g) for g in isl.pop}:
                incoming.append(m)
    for i, m in enumerate(incoming[:k]):
        isl.pop[-1 - i] = {g.name: GBY[g.name].clip(m["genome"].get(g.name, g.default)) for g in GENES}
        isl.imported.append(m["id"])
    if incoming:
        print(f"  migration: imported {min(k, len(incoming))} genome(s) from other islands", flush=True)


def evaluate_generation(isl: Island, a, games: Games) -> list[tuple[dict, float, dict]]:
    """Score isl.pop on this generation's games (racing). Returns [(genome, fitness, stats)] sorted best first."""
    files = map_files("train", isl.gen, isl.seed, a.train_variants)
    hof_bots = []
    for h in isl.hof[-a.hof:] if a.hof else []:  # named by genome id: cached results stay valid
        hof_bots.append(build_bot(f"{a.prefix}-{isl.name}-h{h['id']}", h["genome"]))
    opps = list(a.opponents) + hof_bots
    race_opps = opps[:a.race_opps]
    names = [f"{a.prefix}-{isl.name}-{k}" for k in range(len(isl.pop))]
    with ThreadPoolExecutor(max_workers=a.jobs) as pool:
        list(pool.map(lambda k: build_bot(names[k], isl.pop[k]), range(len(isl.pop))))
    sigs = [gkey(g) for g in isl.pop]
    outdir = LOCAL / isl.run / isl.name / "games"

    def jobs_for(k, opp_list):
        return [(sigs[k], names[k], f, o, s) for o in opp_list for f in files.values() for s in (0, 1)]

    def score(k, opp_list):
        return fitness([games.result(sigs[k], f, o, s) for o in opp_list for f in files.values() for s in (0, 1)])

    n = len(isl.pop)
    games.play([j for k in range(n) for j in jobs_for(k, race_opps)], outdir)
    stage1 = [score(k, race_opps)["fitness"] for k in range(n)]
    n_final = max(2, int(round(a.race_top * n)))
    finalists = sorted(range(n), key=lambda k: -stage1[k])[:n_final]
    games.play([j for k in finalists for j in jobs_for(k, opps)], outdir)
    games.save()
    out = []
    for k in range(n):
        if k in finalists:
            st = score(k, opps)
            out.append((isl.pop[k], st["fitness"], st))
        else:  # ranked below every finalist, in stage-1 order
            out.append((isl.pop[k], stage1[k] - 10.0, {"stage1": stage1[k]}))
    return sorted(out, key=lambda t: -t[1])


def cmd_search(a) -> None:
    rng = random.Random(a.seed * 1_000_003 + 17)
    if a.resume and (SEARCH / a.run / a.island / "state.json").exists():
        isl = Island.load(a.run, a.island)
        for _ in range(isl.gen * 1000):
            rng.random()  # deterministic-ish continuation
        print(f"resumed {a.run}/{a.island} at gen {isl.gen}", flush=True)
    else:
        isl = Island(a.run, a.island, a.seed, a.algo)
        isl.pop = initial_population(a.pop, rng)
    cma = None
    if isl.algo == "cma":
        cma = SepCMA([g.encode(DEFAULT[g.name]) for g in GENES], a.sigma, a.pop, a.seed)
        if isl.cma:
            cma.load(isl.cma)
    for o in dict.fromkeys(a.opponents):
        harness.build(o)
    games = Games(LOCAL / a.run / a.island / "games.json", a.jobs)
    step = a.step * (0.93 ** isl.gen)

    while isl.gen < a.gens:
        t0 = time.time()
        zs = None
        if cma is not None:
            xs, zs = cma.ask()
            isl.pop = [{g.name: g.decode(x[i]) for i, g in enumerate(GENES)} for x in xs]
        scored_full = evaluate_generation(isl, a, games)
        scored = [(g, f) for g, f, _ in scored_full]
        best_g, best_f, best_st = scored_full[0]
        isl.hof.append({"genome": best_g, "fitness": best_f, "gen": isl.gen, "id": gid(best_g), "stats": best_st})
        isl.history.append({"gen": isl.gen, "best": best_f, "best_id": gid(best_g), "win": best_st.get("win"),
                            "margin": best_st.get("margin"), "seconds": round(time.time() - t0)})
        on = [g.name for g in GENES if g.kind == "flag" and best_g[g.name]]
        print(f"gen {isl.gen + 1:2d} {time.time() - t0:4.0f}s  best {best_f:.3f} (win {best_st.get('win', 0):.2f} "
              f"margin {best_st.get('margin', 0):+.0f})  on={on}" + (f" hunt_bag={best_g['hunt_bag']}" if best_g['hunt_bag'] else ""),
              flush=True)
        isl.gen += 1
        if cma is not None:
            order = {gkey(g): f for g, f in scored}
            cma.tell(zs, [order[gkey(g)] for g in isl.pop])
            isl.cma = cma.state()
        else:
            nxt = [g for g, _ in scored[:a.elite]]
            while len(nxt) < a.pop:
                p1, p2 = tournament(scored, rng), tournament(scored, rng)
                child = crossover(p1, p2, rng) if rng.random() < 0.9 else dict(p1)
                child = mutate(child, rng, step, a.mutation)
                if gkey(child) not in {gkey(x) for x in nxt}:
                    nxt.append(child)
            isl.pop = nxt
            step = max(0.03, step * 0.93)
        if a.migrate_every and isl.gen % a.migrate_every == 0 and cma is None:
            migrate(isl, rng, a.migrants, scored)
        isl.save()
    best = max(isl.hof, key=lambda h: h["fitness"]) if isl.hof else None
    print(f"done: {isl.gen} generations; best so far gen {best['gen'] + 1} fitness {best['fitness']:.3f} id {best['id']}"
          if best else "done")


def recent_best(isl: Island, last: int = 3) -> dict:
    """The candidate to validate: the most frequent winner over the last generations (robust to luck),
    falling back to the latest winner."""
    hof = isl.hof[-last:]
    counts = {}
    for h in hof:
        counts.setdefault(h["id"], [0, h])[0] += 1
    return max(counts.values(), key=lambda c: (c[0], c[1]["gen"]))[1]


def cmd_best(a) -> None:
    for p in sorted((SEARCH / a.run).glob("*/state.json")):
        isl = Island.load(a.run, p.parent.name)
        if not isl.hof:
            continue
        b = recent_best(isl)
        diff = {k: v for k, v in b["genome"].items() if v != DEFAULT[k]}
        print(f"{isl.name:<8} gen {isl.gen:2d}  candidate {b['id']} (gen {b['gen'] + 1}, fitness {b['fitness']:.3f})  {diff}")


def candidate_genome(a) -> tuple[str, dict]:
    if a.genome:
        g = json.loads(Path(a.genome).read_text())
        return Path(a.genome).stem, {x.name: x.clip(g.get(x.name, x.default)) for x in GENES}
    isl = Island.load(a.run, a.from_island)
    b = recent_best(isl)
    return f"{a.from_island}-{b['id']}", b["genome"]


def cmd_validate(a) -> None:
    name, genome = candidate_genome(a)
    vdir = SEARCH / a.run / "validate"
    files = val_files(a.train_variants, a.val_variants)
    tasks = [(f, o, s) for f in files for o in a.val_opponents for s in (0, 1)]
    si, sn = map(int, a.shard.split("/"))
    if not a.report:
        cand = build_bot(f"{a.prefix}-val", genome)
        harness.build(a.baseline)
        for o in dict.fromkeys(a.val_opponents):
            harness.build(o)
        mine = tasks[si::sn]
        games = Games(LOCAL / a.run / "validate-games.json", a.jobs)
        csig = gkey(genome)
        jobs = [(csig, cand, f, o, s) for f, o, s in mine] + [("baseline:" + a.baseline, a.baseline, f, o, s) for f, o, s in mine]
        t0 = time.time()
        games.play(jobs, LOCAL / a.run / "validate")
        games.save()
        rows = [{"map": f"{f.parent.name}/{f.name}", "opp": o, "side": s,
                 "cand": games.result(csig, f, o, s), "base": games.result("baseline:" + a.baseline, f, o, s)}
                for f, o, s in mine]
        vdir.mkdir(parents=True, exist_ok=True)
        (vdir / f"{name}-vs-{a.baseline}-shard{si}of{sn}.json").write_text(
            json.dumps({"candidate": name, "genome": genome, "baseline": a.baseline, "rows": rows}, indent=0))
        print(f"played {len(jobs)} games (shard {si}/{sn}) in {time.time() - t0:.0f}s -> {vdir}")
    # Report: merge every shard file present for this candidate/baseline.
    rows = []
    for p in sorted(vdir.glob(f"{name}-vs-{a.baseline}-shard*.json")):
        rows += json.loads(p.read_text())["rows"]
    pairs = [(r["cand"], r["base"]) for r in rows if r["cand"] and r["base"]]
    n_total = len(tasks)
    if not pairs:
        print("no results yet")
        return
    cw = sum(c[0] for c, _ in pairs)
    bw = sum(b[0] for _, b in pairs)
    up = sum(1 for c, b in pairs if c[0] and not b[0])
    down = sum(1 for c, b in pairs if b[0] and not c[0])
    dm = sum(c[1] - b[1] for c, b in pairs) / len(pairs)
    nd = up + down
    # Two-sided sign test on discordant pairs.
    p = min(1.0, 2 * sum(math.comb(nd, i) for i in range(0, min(up, down) + 1)) / 2 ** nd) if nd else 1.0
    print(f"{name} vs {a.baseline}: {len(pairs)}/{n_total} paired games")
    print(f"  wins: candidate {cw}  baseline {bw}  | candidate-only {up}  baseline-only {down}  | "
          f"margin diff {dm:+.1f}/game  | sign-test p = {p:.3f}")
    verdict = "ADOPT" if up > down and p < a.alpha and len(pairs) == n_total else (
        "incomplete (missing shards)" if len(pairs) < n_total else "not significant")
    print(f"  verdict: {verdict} (alpha {a.alpha})")


def cmd_export(a) -> None:
    name, genome = candidate_genome(a)
    print(f"// {name}: append to bots/main-bot/src/params_gen.hpp (before 'return p;') to adopt")
    for n, v in sorted(genome.items()):  # every gene: some gene defaults differ from config.hpp's
        print(f"    p.{n} = {GBY[n].literal(v)};")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    def common(p):
        p.add_argument("--run", required=True)
        p.add_argument("--jobs", type=int, default=8)
        p.add_argument("--prefix", default="evo", help="candidate bot dir prefix (bots/<prefix>-...)")
        p.add_argument("--train-variants", type=int, default=14, help="variants v00.. used by the search")
        p.add_argument("--val-variants", type=int, default=6, help="next variants (+ original maps) for validation")

    s = sub.add_parser("search")
    common(s)
    s.add_argument("--island", required=True)
    s.add_argument("--seed", type=int, required=True)
    s.add_argument("--algo", choices=["ga", "cma"], default="ga")
    s.add_argument("--gens", type=int, default=15)
    s.add_argument("--pop", type=int, default=16)
    s.add_argument("--elite", type=int, default=2)
    s.add_argument("--mutation", type=float, default=0.15, help="per-gene mutation probability")
    s.add_argument("--step", type=float, default=0.2, help="initial Gaussian step (fraction of range)")
    s.add_argument("--sigma", type=float, default=0.2, help="CMA initial step")
    s.add_argument("--opponents", nargs="*", default=OPPONENTS, help="the first --race-opps are the racing stage")
    s.add_argument("--race-opps", type=int, default=2)
    s.add_argument("--race-top", type=float, default=0.4, help="fraction of the population fully evaluated")
    s.add_argument("--hof", type=int, default=2, help="last generation winners added as opponents")
    s.add_argument("--migrate-every", type=int, default=3)
    s.add_argument("--migrants", type=int, default=2)
    s.add_argument("--resume", action="store_true")

    b = sub.add_parser("best")
    b.add_argument("--run", required=True)

    for nm in ("validate", "export"):
        v = sub.add_parser(nm)
        common(v)
        v.add_argument("--from", dest="from_island", help="island whose candidate to use")
        v.add_argument("--genome", help="JSON file with a genome instead of --from")
        if nm == "validate":
            v.add_argument("--baseline", default="main-v8")
            v.add_argument("--val-opponents", nargs="*", default=VAL_OPPONENTS)
            v.add_argument("--shard", default="0/1")
            v.add_argument("--report", action="store_true", help="only merge and print existing shard results")
            v.add_argument("--alpha", type=float, default=0.05)
    a = ap.parse_args()
    {"search": cmd_search, "best": cmd_best, "validate": cmd_validate, "export": cmd_export}[a.cmd](a)


if __name__ == "__main__":
    main()
