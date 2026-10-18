#!/usr/bin/env python3
"""Per-map CMA-ES over Forge's farming constants against opp-idle (ML idea 1, STRATEGY 8l).

Why it is exact: a race without contact replays on the ladder exactly as the solo game against opp-idle, so the rounds
to 1000 gems vs idle are our platform farm pace. The seed table picks the fastest of ~100 random trajectories per map
and side; this moves the whole distribution first: CMA-ES per map over the port_hybrid FARM constants (per-map values
via OVERRIDES / --ovr), fitness = mean rounds to 1000 over the real map + maps_var variants (default 0-9) x both sides
(22 games; variants keep the map's id, so the map's overrides apply to them). Then `validate` re-scores the finalists
on held-out variants (10-19: the search's best is optimistically biased), and the seed table is rebuilt on top
(tools/seed_table.py run/write/check on the `port` output). Contact maps still need scrims: scrim_bandit arms.

Candidates run in lockstep: candidate k of a generation carries the k-th sample of every map's search (a map's
overrides only act on its own games), so one build per candidate serves all maps. Shard by maps across machines
(different --tag per machine, `best/validate --tags a b` merge them); state is in search/forge_tune/<tag>/ (git-tracked).

  python3 tools/forge_tune.py search --tag ft1 [--maps rows lanes ..] [--gens 15] [--pop 12] [--variants 0-9] [--resume]
  python3 tools/forge_tune.py best --tags ft1 [ft1b]            # per map: defaults vs best, exact real-map games per side
  python3 tools/forge_tune.py validate --tags ft1 [--top 3] [--variants 10-19]   # finalists on held-out variants -> pick.json
  python3 tools/forge_tune.py status [--tags ft1]                # running?, generations done, ETA, best so far per map
  python3 tools/forge_tune.py port --tags ft1 --dst hyb-ftp [--maps ..]          # port_hybrid with the picked --ovr flags
                                                                                # (then seed_table.py run/write/check hyb-ftp)
"""
from __future__ import annotations

import argparse
import hashlib
import json
import math
import re
import shutil
import statistics
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import farm_speed  # noqa: E402
import harness  # noqa: E402
import port_hybrid  # noqa: E402

ROOT = harness.ROOT
OUT = ROOT / "search" / "forge_tune"
GAMES = ROOT / "matches" / "forgetune"
OPP = "opp-idle"
PORT = ["--src", "bots/opp-larp23/src", "--config", ""]  # the live line's frozen source (CLAUDE.md)
# Race maps: contact maps (contest, rushbait-v2, swirl, eight, fragment) are decided in fights, not by the solo pace.
RACE_MAPS = ["ambush", "collision", "corners", "elkring", "expanse", "interlock", "lanes", "monolith", "packs", "pilgrimage",
             "rows", "stampede"]
# (name, lo, hi, int?): the search box; defaults come from the ported config.h.
SPACE = [
    ("kGoldWeightEarly", 0.0, 0.6, False),
    ("kGoldWeightLate", 0.0, 0.4, False),
    ("kGoldWeightSwitchRound", 150, 700, True),
    ("kCampMarginFrac", 0.0, 0.45, False),
    ("kHealTripWeight", 0.0, 1.2, False),
    ("kRecruitCost", 0.0, 15.0, False),
    ("kRecruitCostAlone", 3.0, 30.0, False),
    ("kTargetStickiness", 1.0, 1.6, False),
    ("kRallyEarlyEta", 0, 12, True),
    ("kRallyMaxWait", 4, 30, True),
    ("kEndgameFlushScore", 550, 950, True),
    ("kTributeAlways", 60, 200, True),
    ("kTributeNearbyDist", 0, 15, True),
    ("kTributeNearbyMin", 5, 60, True),
    ("kRecallHealHp", 0.4, 0.95, False),
    ("kRecallHealGain", 1.0, 2.0, False),
    ("kCaptureRecallHp", 0.5, 1.0, False),
    ("kShopGoldBase", 80, 300, True),
    ("kFreshBonus", 1.0, 1.6, False),
    ("kRecallHpFrac", 0.15, 0.45, False),
]
assert [s[0] for s in SPACE] == [n for n in port_hybrid.FARM if n in {s[0] for s in SPACE}]


# ---- search space -------------------------------------------------------------------------------------------------
def defaults() -> dict:
    """FARM defaults from the live line's config (the frozen source port_hybrid starts from)."""
    s = (ROOT / "bots" / "opp-larp23" / "src" / "config.h").read_text()
    out = {}
    for name, lo, hi, is_int in SPACE:
        m = re.search(rf"constexpr (?:float|int) {name} = ([-\d.]+)f?;", s)
        if not m:
            raise SystemExit(f"config.h: {name} not found")
        out[name] = int(m.group(1)) if is_int else float(m.group(1))
    return out


def decode(u) -> dict:
    out = {}
    for (name, lo, hi, is_int), x in zip(SPACE, u):
        v = lo + min(1.0, max(0.0, float(x))) * (hi - lo)
        out[name] = int(round(v)) if is_int else round(v, 3)
    return out


def encode(p: dict) -> np.ndarray:
    return np.array([(p[name] - lo) / (hi - lo) for name, lo, hi, _ in SPACE])


def lit(name: str, v) -> str:
    is_int = next(s[3] for s in SPACE if s[0] == name)
    return str(int(v)) if is_int else repr(round(float(v), 4)) + "f"


def pkey(p: dict) -> str:
    return json.dumps([p[s[0]] for s in SPACE])


# ---- CMA-ES (full covariance, Hansen's default parameters; bounded by clipping the samples to [0, 1]) ---------------
class CMA:
    def __init__(self, x0, sigma: float, lam: int):
        n = len(x0)
        self.n, self.lam, self.mu = n, lam, lam // 2
        w = np.log(self.mu + 0.5) - np.log(np.arange(1, self.mu + 1))
        self.w = w / w.sum()
        self.mueff = 1 / (self.w ** 2).sum()
        self.cc = (4 + self.mueff / n) / (n + 4 + 2 * self.mueff / n)
        self.cs = (self.mueff + 2) / (n + self.mueff + 5)
        self.c1 = 2 / ((n + 1.3) ** 2 + self.mueff)
        self.cmu = min(1 - self.c1, 2 * (self.mueff - 2 + 1 / self.mueff) / ((n + 2) ** 2 + self.mueff))
        self.damps = 1 + 2 * max(0, math.sqrt((self.mueff - 1) / (n + 1)) - 1) + self.cs
        self.chin = math.sqrt(n) * (1 - 1 / (4 * n) + 1 / (21 * n * n))
        self.m, self.sigma = np.array(x0, float), sigma
        self.C, self.ps, self.pc, self.gen = np.eye(n), np.zeros(n), np.zeros(n), 0

    def ask(self, rng: np.random.Generator) -> list[np.ndarray]:
        vals, B = np.linalg.eigh(self.C)
        A = B * np.sqrt(np.maximum(vals, 1e-20))
        return [np.clip(self.m + self.sigma * (A @ rng.standard_normal(self.n)), 0.0, 1.0) for _ in range(self.lam)]

    def tell(self, xs: list[np.ndarray], fs: list[float]) -> None:
        order = np.argsort(fs)
        X = np.array([xs[i] for i in order[:self.mu]])
        old = self.m
        self.m = self.w @ X
        yw = (self.m - old) / self.sigma
        vals, B = np.linalg.eigh(self.C)
        inv_sqrt = B @ np.diag(1 / np.sqrt(np.maximum(vals, 1e-20))) @ B.T
        self.ps = (1 - self.cs) * self.ps + math.sqrt(self.cs * (2 - self.cs) * self.mueff) * (inv_sqrt @ yw)
        hsig = np.linalg.norm(self.ps) / math.sqrt(1 - (1 - self.cs) ** (2 * (self.gen + 1))) / self.chin < 1.4 + 2 / (self.n + 1)
        self.pc = (1 - self.cc) * self.pc + hsig * math.sqrt(self.cc * (2 - self.cc) * self.mueff) * yw
        Y = (X - old) / self.sigma
        self.C = ((1 - self.c1 - self.cmu) * self.C
                  + self.c1 * (np.outer(self.pc, self.pc) + (1 - hsig) * self.cc * (2 - self.cc) * self.C)
                  + self.cmu * (Y.T * self.w) @ Y)
        self.C = (self.C + self.C.T) / 2
        self.sigma *= math.exp(self.cs / self.damps * (np.linalg.norm(self.ps) / self.chin - 1))
        self.gen += 1

    def to_dict(self) -> dict:
        return {"m": self.m.tolist(), "sigma": self.sigma, "C": self.C.tolist(), "ps": self.ps.tolist(), "pc": self.pc.tolist(),
                "gen": self.gen, "lam": self.lam}

    @classmethod
    def from_dict(cls, d: dict) -> "CMA":
        c = cls(d["m"], d["sigma"], d["lam"])
        c.C, c.ps, c.pc, c.gen = np.array(d["C"]), np.array(d["ps"]), np.array(d["pc"]), d["gen"]
        return c


# ---- games ----------------------------------------------------------------------------------------------------------
def map_files(mp: str, variants: str) -> list[Path]:
    lo, hi = map(int, variants.split("-"))
    out = [ROOT / "maps" / f"{mp}.map26a"] if lo == 0 else []
    return out + [p for p in sorted((ROOT / "maps_var" / mp).glob("*.map26a")) if lo <= int(p.stem.rsplit("-v", 1)[1]) <= hi]


def make_bot(name: str, ovr: list[str]) -> str:
    """bots/<name> = port of the live line + per-map FARM overrides, seed table off (kSeed 0: no jitter, pvar 0)."""
    r = subprocess.run([sys.executable, str(ROOT / "tools" / "port_hybrid.py"), *PORT, "--no-farm", "--dst", name, "--version", "30",
                        *(["--ovr", *ovr] if ovr else [])], cwd=ROOT, capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit(f"port failed for {name}:\n{r.stdout}{r.stderr}")
    cfg = ROOT / "bots" / name / "src" / "config.h"
    s, n = re.subn(r"constexpr bool kSeedTable = (true|false);", "constexpr bool kSeedTable = false;", cfg.read_text())
    if n != 1:
        raise SystemExit("config.h: kSeedTable not found")
    cfg.write_text(s)
    return name


def ovr_flags(per_map: dict[str, dict], base: dict) -> list[str]:
    return [f"{mp}:{k}={lit(k, v)}" for mp, p in per_map.items() for k, v in p.items() if v != base[k]]


def play_all(jobs: list[tuple[str, Path, int]], n_jobs: int) -> dict[tuple[str, str, int], int]:
    """(bot, map file, side) -> rounds to 1000 gems vs idle (2000: never)."""
    def run(t):
        bot, mf, side = t
        d = GAMES / bot / f"{mf.stem}-s{side}"
        if harness.find_stats(d) is None:
            harness.play(harness.Game(str(mf), side, 0, d), bot, OPP, None, None, 900, False)
        r = farm_speed.read(d, side)
        return (bot, mf.stem, side), (r["end"] if r else 2000)
    with ThreadPoolExecutor(n_jobs) as ex:
        return dict(ex.map(run, jobs))


def evaluate(cands: list[tuple[str, dict[str, dict]]], base: dict, variants: str, n_jobs: int, keep: bool) -> dict:
    """cands: (bot name, {map: params}) -> {(bot, map): {stem-side: end}}; builds, plays, cleans up."""
    with ThreadPoolExecutor(4) as ex:
        list(ex.map(lambda c: harness.build(make_bot(c[0], ovr_flags(c[1], base))), cands))
    harness.build(OPP)
    jobs = [(name, mf, side) for name, pm in cands for mp in pm for mf in map_files(mp, variants) for side in (0, 1)]
    ends = play_all(jobs, n_jobs)
    out = {}
    for name, pm in cands:
        for mp in pm:
            out[(name, mp)] = {f"{mf.stem}-s{side}": ends[(name, mf.stem, side)] for mf in map_files(mp, variants) for side in (0, 1)}
        if not keep:
            shutil.rmtree(ROOT / "bots" / name, ignore_errors=True)
            shutil.rmtree(GAMES / name, ignore_errors=True)
    return out


# ---- state ------------------------------------------------------------------------------------------------------------
def load_evals(tags: list[str]) -> dict[str, list[dict]]:
    by = {}
    for t in tags:
        f = OUT / t / "evals.jsonl"
        for ln in (f.read_text().splitlines() if f.exists() else []):
            e = json.loads(ln)
            by.setdefault(e["map"], []).append(e)
    return by


def rng_for(tag: str, mp: str, gen: int) -> np.random.Generator:
    return np.random.default_rng(int(hashlib.sha1(f"{tag}/{mp}/{gen}".encode()).hexdigest()[:12], 16))


def cmd_search(a) -> None:
    d = OUT / a.tag
    d.mkdir(parents=True, exist_ok=True)
    sf, ef = d / "state.json", d / "evals.jsonl"
    base = defaults()
    if a.resume and sf.exists():
        st = json.loads(sf.read_text())
        mps = list(st["maps"])
        a.variants = st["variants"]
    else:
        if sf.exists() and not a.resume:
            raise SystemExit(f"{sf.relative_to(ROOT)} exists: --resume or a new --tag")
        mps = a.maps or RACE_MAPS
        st = {"variants": a.variants, "maps": {mp: CMA(encode(base), a.sigma, a.pop).to_dict() for mp in mps}}
    cache = {mp: {pkey(e["params"]): e for e in es} for mp, es in load_evals([a.tag]).items()}

    def log(e: dict) -> None:
        with ef.open("a") as f:
            f.write(json.dumps(e) + "\n")
        cache.setdefault(e["map"], {})[pkey(e["params"])] = e

    if not any(pkey(base) in cache.get(mp, {}) for mp in mps):  # the defaults: the bar every map must beat
        res = evaluate([(f"hyb-ft-{a.tag}-base", {mp: base for mp in mps})], base, a.variants, a.jobs, a.keep)
        for mp in mps:
            ends = res[(f"hyb-ft-{a.tag}-base", mp)]
            log({"map": mp, "gen": -1, "k": -1, "params": base, "fit": statistics.mean(ends.values()), "ends": ends})
    for mp in mps:
        print(f"{mp:<12} defaults {cache[mp][pkey(base)]['fit']:.1f}")
    cmas = {mp: CMA.from_dict(st["maps"][mp]) for mp in mps}
    while min(c.gen for c in cmas.values()) < a.gens:
        gen = min(c.gen for c in cmas.values())
        todo = [mp for mp in mps if cmas[mp].gen == gen]
        xs = {mp: cmas[mp].ask(rng_for(a.tag, mp, gen)) for mp in todo}
        ps = {mp: [decode(x) for x in xs[mp]] for mp in todo}
        cands = []
        for k in range(a.pop):
            pm = {mp: ps[mp][k] for mp in todo if pkey(ps[mp][k]) not in cache.get(mp, {})}
            if pm:
                cands.append((f"hyb-ft-{a.tag}-g{gen}-k{k}", pm))
        res = evaluate(cands, base, a.variants, a.jobs, a.keep) if cands else {}
        for name, pm in cands:
            k = int(name.rsplit("-k", 1)[1])
            for mp, p in pm.items():
                ends = res[(name, mp)]
                log({"map": mp, "gen": gen, "k": k, "params": p, "fit": statistics.mean(ends.values()), "ends": ends})
        line = []
        for mp in todo:
            fs = [cache[mp][pkey(p)]["fit"] for p in ps[mp]]
            cmas[mp].tell(xs[mp], fs)
            st["maps"][mp] = cmas[mp].to_dict()
            best = min(e["fit"] for e in cache[mp].values())
            line.append(f"{mp} {min(fs):.0f}/{best:.0f}")
        sf.write_text(json.dumps(st) + "\n")
        print(f"gen {gen}: {len(cands)} builds; gen best/all-time best: " + ", ".join(line), flush=True)


def finalists(evs: list[dict], top: int) -> list[dict]:
    seen, out = set(), []
    for e in sorted(evs, key=lambda e: e["fit"]):
        if pkey(e["params"]) not in seen:
            seen.add(pkey(e["params"]))
            out.append(e)
        if len(out) == top:
            break
    return out


def cmd_best(a) -> None:
    base = defaults()
    by = load_evals(a.tags)
    for mp in sorted(by):
        evs = by[mp]
        b0 = next((e for e in evs if e["params"] == base), None)
        if b0 is None:
            continue
        print(f"\n{mp}: {len(evs)} evaluations; defaults {b0['fit']:.1f} (real map A {b0['ends'].get(mp + '-s0')}, B {b0['ends'].get(mp + '-s1')})")
        for e in finalists(evs, a.top):
            diff = ", ".join(f"{k} {base[k]}->{v}" for k, v in e["params"].items() if v != base[k])
            faster = sum(e["ends"][g] < b0["ends"][g] for g in e["ends"] if g in b0["ends"])
            print(f"  {e['fit']:7.1f} ({e['fit'] - b0['fit']:+.1f}, faster in {faster}/{len(e['ends'])}; real A {e['ends'].get(mp + '-s0')}"
                  f", B {e['ends'].get(mp + '-s1')}) gen {e['gen']}: {diff}")


def cmd_validate(a) -> None:
    """Finalists (the K best distinct parameter sets per map) and the defaults on held-out variants: the search's best is
    the best of ~200 noisy draws, so its own fitness is biased; the held-out gain is not."""
    base = defaults()
    by = load_evals(a.tags)
    mps = [mp for mp in (a.maps or sorted(by)) if mp in by]
    fin = {mp: finalists([e for e in by[mp] if e["params"] != base], a.top) for mp in mps}
    tag = a.tags[0]
    cands = [(f"hyb-ft-{tag}-val-base", {mp: base for mp in mps})]
    cands += [(f"hyb-ft-{tag}-val{k}", {mp: fin[mp][k]["params"] for mp in mps if len(fin[mp]) > k}) for k in range(a.top)]
    res = evaluate(cands, base, a.variants, a.jobs, a.keep)
    pick = {}
    for mp in mps:
        b = res[(cands[0][0], mp)]
        bm = statistics.mean(b.values())
        print(f"\n{mp}: held-out variants {a.variants}: defaults {bm:.1f}")
        best = None
        for k in range(len(fin[mp])):
            r = res[(cands[k + 1][0], mp)]
            m = statistics.mean(r.values())
            fast = sum(r[g] < b[g] for g in r)
            slow = sum(r[g] > b[g] for g in r)
            print(f"  finalist {k}: search {fin[mp][k]['fit']:.1f}  held-out {m:.1f} ({m - bm:+.1f}; faster {fast}, slower {slow})")
            if best is None or m < best[0]:
                best = (m, k, fast, slow)
        if best and bm - best[0] >= a.min_gain:
            e = fin[mp][best[1]]
            pick[mp] = {"params": e["params"], "search": e["fit"], "held_out": best[0], "held_base": bm,
                        "faster": best[2], "slower": best[3], "search_base": next(x["fit"] for x in by[mp] if x["params"] == base)}
            print(f"  -> pick finalist {best[1]} ({best[0] - bm:+.1f} rounds held out)")
        else:
            print("  -> keep defaults")
    out = OUT / tag / "pick.json"
    out.write_text(json.dumps(pick, indent=1) + "\n")
    print(f"\n{len(pick)} maps picked -> {out.relative_to(ROOT)}")


def cmd_port(a) -> None:
    base = defaults()
    pick = json.loads((OUT / a.tags[0] / "pick.json").read_text())
    pm = {mp: v["params"] for mp, v in pick.items() if not a.maps or mp in a.maps}
    flags = ovr_flags(pm, base)
    for mp in pm:
        print(f"{mp}: " + " ".join(f for f in flags if f.startswith(mp + ":")))
    if a.dst:
        r = subprocess.run([sys.executable, str(ROOT / "tools" / "port_hybrid.py"), *PORT, "--no-farm", "--dst", a.dst, "--version", str(a.version),
                            *(["--ovr", *flags] if flags else [])], cwd=ROOT, check=True)
        print(f"bots/{a.dst}: live port + {len(flags)} overrides (seed table: larp's; rebuild with seed_table.py run/write/check {a.dst})")


def cmd_status(a) -> None:
    """Progress of a search: running or not, generation, games of the current generation, best so far per map."""
    import time
    for tag in a.tags:
        d = OUT / tag
        st = json.loads((d / "state.json").read_text()) if (d / "state.json").exists() else None
        evs = load_evals([tag])
        running = subprocess.run(["pgrep", "-f", f"forge_tune.py search --tag {tag}"], capture_output=True).returncode == 0
        gen = min(m["gen"] for m in st["maps"].values()) if st else 0
        saved = time.strftime("%H:%M", time.localtime((d / "state.json").stat().st_mtime)) if st else "-"
        print(f"== {tag}: {'RUNNING' if running else 'not running'}; generations done {gen} (state saved {saved})")
        cur = sorted(GAMES.glob(f"hyb-ft-{tag}-g*"))
        if cur:
            done = sum(1 for g in cur for x in g.glob("*/stats.json*"))
            per = 2 * len(map_files("rows", (st or {}).get("variants", "0-9")))
            print(f"   current generation: {len(cur)} candidates, {done} games finished of ~{12 * per * len(evs)} (pop 12)")
        start = (d / "evals.jsonl").stat().st_ctime if (d / "evals.jsonl").exists() else None
        if st and gen and start:
            per_gen = (time.time() - start) / gen
            print(f"   ~{per_gen / 60:.0f} min per generation; ETA {time.strftime('%H:%M', time.localtime(time.time() + per_gen * (a.gens - gen)))} for {a.gens}")
        base = defaults()
        print(f"   {'map':<12}{'defaults':>9}{'best':>8}{'gain':>7}  evals")
        for mp in sorted(evs):
            b0 = next((e['fit'] for e in evs[mp] if e['params'] == base), None)
            best = min(e['fit'] for e in evs[mp])
            print(f"   {mp:<12}{b0 if b0 is None else round(b0, 1):>9}{best:8.1f}{(best - b0) if b0 else 0:7.1f}  {len(evs[mp])}")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("search")
    p.add_argument("--tag", required=True)
    p.add_argument("--maps", nargs="*")
    p.add_argument("--gens", type=int, default=15)
    p.add_argument("--pop", type=int, default=12)
    p.add_argument("--sigma", type=float, default=0.15)
    p.add_argument("--variants", default="0-9")
    p.add_argument("--resume", action="store_true")
    q = sub.add_parser("status")
    q.add_argument("--tags", nargs="+", default=["ft1"])
    q.add_argument("--gens", type=int, default=15)
    for name in ("best", "validate", "port"):
        q = sub.add_parser(name)
        q.add_argument("--tags", nargs="+", required=True)
        q.add_argument("--maps", nargs="*")
        if name == "best":
            q.add_argument("--top", type=int, default=3)
        if name == "validate":
            q.add_argument("--top", type=int, default=3)
            q.add_argument("--variants", default="10-19")
            q.add_argument("--min-gain", type=float, default=3.0)
        if name == "port":
            q.add_argument("--dst")
            q.add_argument("--version", type=int, default=30)
    for q in (p, sub.choices["validate"]):
        q.add_argument("--jobs", type=int, default=8)
        q.add_argument("--keep", action="store_true", help="keep candidate bots and game dirs")
    a = ap.parse_args()
    {"search": cmd_search, "best": cmd_best, "validate": cmd_validate, "port": cmd_port, "status": cmd_status}[a.cmd](a)


if __name__ == "__main__":
    main()
