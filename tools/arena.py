#!/usr/bin/env python3
"""Arena: champion lineups and fight micro against each other on small open maps without camps (STRATEGY 8t).

Each arena map (tools/arena_map.js) carries its matchup: team A's and team B's pick masks (bit i = champion_draft i,
harness.DRAFT_PICKS order) as holes on the border rows, so one bot binary plays every pair of lineups. The bots are
hybrid2 copies with `kArena` 1 (brawl: engage the best target in sight, never retreat) or 2 (our real fight rules);
both walk at the enemy otherwise. Games stop after --rounds 70; every body reports its health at round 68
(`kArenaReport`), before anyone killed in the first clash could respawn. Score of a team = health left / health at
the start, summed over its bodies (dead = 0); margin = A's share - B's share.

  python3 tools/src_variant.py hyb-arena 'config.h:constexpr int kArena = 0;=>constexpr int kArena = 1;' --src hybrid2
  python3 tools/arena.py lineups hyb-arena --n 1500 --team 5 --tag l5 [--shard i/n]   # random lineup pairs, both sides
  python3 tools/arena.py micro hyb-arena hyb-arena-t1 --n 200 --team 5 --tag m-t1      # same lineup, micro differs
  python3 tools/arena.py report --tag m-t1                                            # micro: wins / margin, sign test
  ~/miniconda3/envs/battlecode/bin/python tools/arena.py fit --tag l5                 # lineups: champion strength + counters
  python3 tools/arena.py fight hyb-ar-real hyb-ar-x .. --opp hyb-ar-real --n 150 --tag f-x   # fight rules (kArena 2): each bot vs
      # --opp on the same arenas (same lineup both teams), paired vs the first bot
  python3 tools/arena.py game hyb-mg-base hyb-mg-x .. --opp hyb-mg-base --n 150 --tag g-x  # mini-game (8u): arenas with camps and
      # an altar per side, the normal bot (kArena 3, default draft), 450 rounds; value = banked + carried / 2 (decoded from
      # the replay, so any opponent works); every bot meets --opp on the same arenas from both sides, paired vs the first bot
"""
from __future__ import annotations

import argparse
import json
import math
import random
import subprocess
import sys
import zipfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness  # noqa: E402
import replay_stats  # noqa: E402

ROOT = harness.ROOT
PICKS = harness.DRAFT_PICKS          # champion_draft order: bit i of a mask
SHORT = ["Ryth", "Vesp", "Vend", "C&I", "Stel", "Prsm", "Marc", "Will", "Ren", "Varg", "Tavi"]
META = [1 << 3 | 1 << 8 | 1 << 9 | 1 << 0 | 1 << 4,  # our five: C&I, Ren, Varg, Ryth, Stellar
        1 << 3 | 1 << 4 | 1 << 9 | 1 << 8 | 1 << 6,  # C&I, Stellar, Varg, Ren, Marcella (top-team pattern)
        1 << 3 | 1 << 4 | 1 << 9 | 1 << 0 | 1 << 10]  # C&I, Stellar, Varg, Ryth, Tavi
ROUNDS, REPORT = 70, 68


def names(mask: int) -> str:
    return "+".join(SHORT[i] for i in range(11) if mask >> i & 1)


def rand_mask(rng: random.Random, team: int) -> int:
    m = 0
    for i in rng.sample(range(11), team):
        m |= 1 << i
    return m


def make_maps(specs: list[dict]) -> None:
    todo = [s for s in specs if not Path(s["file"]).exists()]
    if not todo:
        return
    r = subprocess.run(["node", str(ROOT / "tools" / "arena_map.js"), str(replay_stats.engine_wasm())],
                       input="".join(json.dumps(s) + "\n" for s in todo), capture_output=True, text=True)
    bad = [json.loads(ln) for ln in r.stdout.splitlines() if "error" in ln]
    if bad or r.returncode:
        sys.exit(f"arena maps failed: {bad[:3]} {r.stderr[-500:]}")


GAME_ROUNDS = 450


def play(a: str, b: str, spec: dict, outdir: Path) -> dict:
    outdir.mkdir(parents=True, exist_ok=True)
    for f in outdir.glob("*.repl26a"):
        f.unlink()
    rounds = GAME_ROUNDS if spec.get("camps") else ROUNDS
    cmd = [str(harness.CAMBC), "run", a, b, "--map", spec["file"], "-o", str(outdir), "--rounds", str(rounds), "--release"]
    subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=600)
    reps = list(outdir.glob("*.repl26a"))
    res = {k: spec[k] for k in ("map", "W", "H", "team", "a", "b")} | {"bot_a": a, "bot_b": b}
    if not reps:
        return res | {"error": "no replay"}
    if spec.get("camps"):
        bare = outdir / "replay.bin"
        with zipfile.ZipFile(reps[0]) as z:  # the bundle is a zip; the decoder reads the bare replay
            bare.write_bytes(z.read("replay.repl26a"))
        r = subprocess.run(["node", str(ROOT / "tools" / "replay_decode.js"), str(replay_stats.engine_wasm()), str(bare), "--units"],
                           capture_output=True, text=True)
        bare.unlink()
        try:
            u = json.loads(r.stdout.splitlines()[0])
            fin = u["final"]
            carried = [0, 0]
            for c, st in zip(u["champs"], fin["state"]):
                carried[c["team"]] += st[4] if st[3] else 0
            res |= {"sub_a": fin["sub"][0], "sub_b": fin["sub"][1], "bag_a": carried[0], "bag_b": carried[1],
                    "dead_a": sum(st[9] for c, st in zip(u["champs"], fin["state"]) if c["team"] == 0),
                    "dead_b": sum(st[9] for c, st in zip(u["champs"], fin["state"]) if c["team"] == 1)}
            va, vb = fin["sub"][0] + carried[0] / 2, fin["sub"][1] + carried[1] / 2
            res |= {"share_a": va, "share_b": vb, "margin": (va - vb) / 1000.0}
        except Exception as e:  # noqa: BLE001
            res["error"] = f"decode: {e}"
        reps[0].unlink()
        return res
    for side in "ab":
        hp = mx = dead = n = 0
        for ln in harness.read_stdout(reps[0], side):
            p = ln.split("|")
            if len(p) < 5 or p[3] != "arena":
                continue
            kv = dict(x.split("=", 1) for x in p[4].split())
            n += 1
            alive = kv["alive"] == "1"
            hp += int(kv["hp"]) if alive else 0
            mx += int(kv["max"])
            dead += 0 if alive else 1
        res[f"share_{side}"] = hp / mx if mx else None
        res[f"dead_{side}"], res[f"bodies_{side}"] = dead, n
    reps[0].unlink()  # results only (the replay is ~3 KB but there are thousands)
    if res["share_a"] is None or res["share_b"] is None:
        res["error"] = "no report"
    else:
        res["margin"] = res["share_a"] - res["share_b"]
    return res


def run(jobs: list[tuple[str, str, dict]], tag: str, workers: int) -> None:
    out = ROOT / "matches" / "arena" / tag
    out.mkdir(parents=True, exist_ok=True)
    path = out / "results.jsonl"
    done = set()
    if path.exists():
        for ln in path.read_text().splitlines():
            r = json.loads(ln)
            done.add((r["bot_a"], r["bot_b"], r["map"]))
    jobs = [j for j in jobs if (j[0], j[1], j[2]["map"]) not in done]
    for bot in sorted({j[0] for j in jobs} | {j[1] for j in jobs}):
        harness.build(bot)
    make_maps([j[2] for j in jobs])
    print(f"{len(jobs)} games ({len(done)} cached) -> {path}", flush=True)
    with open(path, "a") as f, ThreadPoolExecutor(workers) as ex:
        futs = [ex.submit(play, a, b, s, out / "tmp" / f"w{i % (workers * 4)}_{i}") for i, (a, b, s) in enumerate(jobs)]
        for k, fu in enumerate(futs):
            f.write(json.dumps(fu.result()) + "\n")
            f.flush()
            if (k + 1) % 200 == 0:
                print(f"  {k + 1}/{len(jobs)}", flush=True)


def spec_for(tag: str, idx: int, team: int, a: int, b: int, rng: random.Random, camps: bool = False) -> dict:
    W, H = (rng.randint(36, 46), rng.randint(30, 38)) if camps else (rng.randint(30, 36), rng.randint(30, 34))
    mdir = ROOT / "matches" / "arena" / tag / "maps"
    mdir.mkdir(parents=True, exist_ok=True)
    name = f"{tag}-{idx:05d}"
    return {"file": str(mdir / f"{name}.map26a"), "map": name, "W": W, "H": H, "team": team, "a": a, "b": b,
            "seed": idx * 31 + 7, "terrain": 1, "camps": 1 if camps else 0}


def shard_of(jobs: list, shard: str | None) -> list:
    if not shard:
        return jobs
    i, n = (int(x) for x in shard.split("/"))
    return [j for k, j in enumerate(jobs) if k % n == i]


def cmd_lineups(a) -> None:
    rng = random.Random(a.seed)
    jobs = []
    for k in range(a.n):
        la, lb = rand_mask(rng, a.team), rand_mask(rng, a.team)
        s1 = spec_for(a.tag, 2 * k, a.team, la, lb, rng)
        s2 = dict(s1, file=s1["file"].replace(f"{2 * k:05d}", f"{2 * k + 1:05d}"), map=s1["map"].replace(f"{2 * k:05d}", f"{2 * k + 1:05d}"),
                  a=lb, b=la)  # same arena, sides swapped
        jobs += [(a.bot, a.bot, s1), (a.bot, a.bot, s2)]
    run(shard_of(jobs, a.shard), a.tag, a.workers)


def cmd_micro(a) -> None:
    rng = random.Random(a.seed)
    jobs = []
    for k in range(a.n):
        lu = META[k % len(META)] if a.meta and k % 2 == 0 else rand_mask(rng, a.team)
        s = spec_for(a.tag, k, a.team, lu, lu, rng)
        jobs += [(a.cand, a.base, s), (a.base, a.cand, s)]
    run(shard_of(jobs, a.shard), a.tag, a.workers)


def cmd_game(a) -> None:
    rng = random.Random(a.seed)
    jobs = []
    for k in range(a.n):
        team = a.team or rng.choice([3, 4, 5, 5, 5])
        sp = spec_for(a.tag, k, team, 0, 0, rng, camps=True)
        for bot in a.bots:
            jobs += [(bot, a.opp, sp), (a.opp, bot, sp)]
    run(shard_of(jobs, a.shard), a.tag, a.workers)
    game_report(a.tag, a.bots, a.opp)


def cmd_fight(a) -> None:
    rng = random.Random(a.seed)
    jobs = []
    for k in range(a.n):
        lu = META[k % len(META)] if k % 2 == 0 else rand_mask(rng, a.team)
        sp = spec_for(a.tag, k, a.team, lu, lu, rng)
        for bot in a.bots:
            jobs += [(bot, a.opp, sp), (a.opp, bot, sp)]
    run(shard_of(jobs, a.shard), a.tag, a.workers)
    game_report(a.tag, a.bots, a.opp)


def game_report(tag: str, bots: list[str], opp: str) -> None:
    rows = load(tag)
    val = {}  # (bot, map) -> list of margins from the bot's point of view
    for r in rows:
        if r["bot_a"] == opp and r["bot_b"] == opp:
            val[(opp, r["map"])] = [0.0, 0.0]  # the opponent against itself: zero by symmetry
        elif r["bot_b"] == opp and r["bot_a"] in bots:
            val.setdefault((r["bot_a"], r["map"]), []).append(r["margin"])
        elif r["bot_a"] == opp and r["bot_b"] in bots:
            val.setdefault((r["bot_b"], r["map"]), []).append(-r["margin"])
    maps = sorted({m for (_, m) in val})
    base = bots[0]
    print(f"vs {opp}: margin (fight: health share; game: banked + bag/2 per 1000 gems), per arena = both sides")
    for b in bots:
        ms = [sum(val[(b, m)]) for m in maps if len(val.get((b, m), [])) == 2]
        wins = sum(x > 0 for m in maps for x in val.get((b, m), []))
        n = sum(len(val.get((b, m), [])) for m in maps)
        line = f"  {b:22s} games {wins}/{n} won  mean margin {sum(ms) / max(1, len(ms)):+.3f}"
        if b != base:
            pw = pl = 0
            for m in maps:
                if len(val.get((b, m), [])) == 2 and len(val.get((base, m), [])) == 2:
                    d = sum(val[(b, m)]) - sum(val[(base, m)])
                    pw += d > 0.002
                    pl += d < -0.002
            z = (pw - pl) / math.sqrt(pw + pl) if pw + pl else 0
            line += f"  paired vs {base}: {pw}-{pl} (z {z:+.2f})"
        print(line)


def load(tag: str) -> list[dict]:
    rows = []
    for t in tag.split(","):
        p = ROOT / "matches" / "arena" / t / "results.jsonl"
        rows += [json.loads(ln) for ln in p.read_text().splitlines()]
    return [r for r in rows if "margin" in r]


def cmd_report(a) -> None:
    rows = load(a.tag)
    bots = sorted({r["bot_a"] for r in rows} | {r["bot_b"] for r in rows})
    if len(bots) != 2:
        sys.exit(f"report compares two bots; found {bots}")
    by = {}
    for r in rows:
        by.setdefault(r["map"], {})[r["bot_a"]] = r
    for cand in bots:
        base = [b for b in bots if b != cand][0]
        wins = losses = ties = 0
        marg = []
        pair_w = pair_l = 0
        dead_c = dead_b = 0
        for m, d in by.items():
            if cand not in d or base not in d:
                continue
            # cand as A in d[cand], as B in d[base]
            m1, m2 = d[cand]["margin"], -d[base]["margin"]
            for x in (m1, m2):
                wins += x > 0.001
                losses += x < -0.001
                ties += abs(x) <= 0.001
                marg.append(x)
            dead_c += d[cand]["dead_a"] + d[base]["dead_b"]
            dead_b += d[cand]["dead_b"] + d[base]["dead_a"]
            s = m1 + m2
            pair_w += s > 0.001
            pair_l += s < -0.001
        n = pair_w + pair_l
        z = (pair_w - pair_l) / math.sqrt(n) if n else 0
        print(f"{cand} vs {base}: games {wins}-{losses}-{ties}  mean margin {sum(marg) / max(1, len(marg)):+.3f}  "
              f"deaths {dead_c} vs {dead_b}  paired arenas {pair_w}-{pair_l} (z {z:+.2f})")
        break


def cmd_fit(a) -> None:
    import numpy as np
    rows = load(a.tag)
    n = len(rows)
    X1 = np.zeros((n, 11))
    Xi = np.zeros((n, 55))  # A's i against B's j (antisymmetric): +1 for (i in A, j in B), -1 for (j in A, i in B), i < j
    pairs = [(i, j) for i in range(11) for j in range(i + 1, 11)]
    y = np.zeros(n)
    for k, r in enumerate(rows):
        A = [i for i in range(11) if r["a"] >> i & 1]
        B = [i for i in range(11) if r["b"] >> i & 1]
        for i in A:
            X1[k, i] += 1
        for i in B:
            X1[k, i] -= 1
        for p, (i, j) in enumerate(pairs):
            Xi[k, p] = (i in A and j in B) - (j in A and i in B)
        y[k] = r["margin"]
    rng = np.random.default_rng(0)
    idx = rng.permutation(n)
    folds = np.array_split(idx, 5)

    def cv(X, lam):
        err, sgn = 0.0, 0
        for f in folds:
            tr = np.setdiff1d(idx, f)
            w = np.linalg.solve(X[tr].T @ X[tr] + lam * np.eye(X.shape[1]), X[tr].T @ y[tr])
            p = X[f] @ w
            err += ((p - y[f]) ** 2).sum()
            sgn += ((p > 0) == (y[f] > 0)).sum()
        return err / n, sgn / n

    base = ((y - 0) ** 2).mean()
    print(f"{n} games, margin sd {y.std():.3f}, A wins {np.mean(y > 0):.3f}")
    for lam in (1.0, 10.0, 50.0):
        e1, s1 = cv(X1, lam)
        X2 = np.hstack([X1, Xi])
        e2, s2 = cv(X2, lam)
        print(f"  lambda {lam:5.1f}: champions only  R2 {1 - e1 / base:.3f} winner {s1:.3f} | + counters  R2 {1 - e2 / base:.3f} winner {s2:.3f}")
    w1 = np.linalg.solve(X1.T @ X1 + 10 * np.eye(11), X1.T @ y)
    print("champion strength (margin per pick, brawl):")
    for i in np.argsort(-w1):
        print(f"  {SHORT[i]:5s} {w1[i]:+.3f}")
    X2 = np.hstack([X1, Xi])
    w2 = np.linalg.solve(X2.T @ X2 + 10 * np.eye(X2.shape[1]), X2.T @ y)
    top = np.argsort(-np.abs(w2[11:]))[:12]
    print("largest counter terms (A's first vs B's second; + = first beats second beyond strengths):")
    for p in top:
        i, j = pairs[p]
        print(f"  {SHORT[i]:5s} vs {SHORT[j]:5s} {w2[11 + p]:+.3f}")
    np.save(ROOT / "matches" / "arena" / a.tag.split(",")[0] / "fit.npy", w2)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("lineups")
    p.add_argument("bot")
    p.add_argument("--n", type=int, default=500)
    p.add_argument("--team", type=int, default=5)
    p.add_argument("--seed", type=int, default=1)
    p.add_argument("--tag", required=True)
    p.add_argument("--shard")
    p.add_argument("--workers", type=int, default=8)
    p = sub.add_parser("micro")
    p.add_argument("cand")
    p.add_argument("base")
    p.add_argument("--n", type=int, default=200)
    p.add_argument("--team", type=int, default=5)
    p.add_argument("--seed", type=int, default=2)
    p.add_argument("--meta", action="store_true", help="every other arena uses a meta lineup")
    p.add_argument("--tag", required=True)
    p.add_argument("--shard")
    p.add_argument("--workers", type=int, default=8)
    p = sub.add_parser("game")
    p.add_argument("bots", nargs="+")
    p.add_argument("--opp", required=True)
    p.add_argument("--n", type=int, default=150)
    p.add_argument("--team", type=int, default=0, help="0 = mixed 3/4/5 (5 three times as often)")
    p.add_argument("--seed", type=int, default=3)
    p.add_argument("--tag", required=True)
    p.add_argument("--shard")
    p.add_argument("--workers", type=int, default=8)
    p = sub.add_parser("fight")
    p.add_argument("bots", nargs="+")
    p.add_argument("--opp", required=True)
    p.add_argument("--n", type=int, default=150)
    p.add_argument("--team", type=int, default=5)
    p.add_argument("--seed", type=int, default=4)
    p.add_argument("--tag", required=True)
    p.add_argument("--shard")
    p.add_argument("--workers", type=int, default=8)
    p = sub.add_parser("greport")
    p.add_argument("bots", nargs="+")
    p.add_argument("--opp", required=True)
    p.add_argument("--tag", required=True)
    p = sub.add_parser("report")
    p.add_argument("--tag", required=True)
    p = sub.add_parser("fit")
    p.add_argument("--tag", required=True)
    a = ap.parse_args()
    if a.cmd == "greport":
        return game_report(a.tag, a.bots, a.opp)
    {"lineups": cmd_lineups, "micro": cmd_micro, "game": cmd_game, "fight": cmd_fight, "report": cmd_report, "fit": cmd_fit}[a.cmd](a)


if __name__ == "__main__":
    main()
