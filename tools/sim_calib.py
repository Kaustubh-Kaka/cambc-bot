#!/usr/bin/env python3
"""Calibrate the fight simulator's forward model against what happened (STRATEGY 8q).

The bot's simulator (bots/hybrid2/src/fight.cpp namespace sim) plays engage / hold / retreat forward kSimRounds rounds.
This tool dumps every simulator decision from local games (start state of every body + the bot's own prediction per
plan), joins it with the replay (what each body actually lost / whether it died over the next 3 rounds, my actual
first move) and replays the decision in tools/sim_port.py (an exact Python mirror) under alternative dynamics.

  PY=~/miniconda3/envs/battlecode/bin/python
  $PY tools/sim_calib.py dump [--src hybrid2]            # bots/hyb-dump = <src> + kFightSim on (kSimEngageR 0) + SIM/KIT stdout lines
  $PY tools/sim_calib.py games [--opps opp-larp23,opp-fx2-meta,opp-fx-caster,hybrid-v32] [--variants 0-3] [--maps genc] [--shard i/n]
  $PY tools/sim_calib.py join                            # replays -> dec.pkl per game (matches/simcal/hyb-dump/<opp>/<game>/)
  $PY tools/sim_calib.py validate [--dyn base]           # the port reproduces the dumped predictions (expect 100%)
  $PY tools/sim_calib.py eval base D er4 .. [--every 10] [--opps ..] [--variants 0-3]   # calibration per dynamics (names: sim_port.VARIANTS)

eval prints, per dynamics and subset (all, nearest enemy <= 3, by my actual first move), under the plan I actually took:
predicted / actual health lost by the enemies and by my side (me + allies), the per-decision correlation of each and
of the net swing, predicted / actual deaths, and actual / predicted loss of bodies first 1-2, 3-4 and 5+ tiles from
the nearest opponent. 'oracle' replays the damage model on the true positions (no movement model).
Games are sharded with --shard (matches/ is not synced: each machine joins and evaluates its own games).
"""
from __future__ import annotations

import argparse
import math
import pickle
import re
import shutil
import subprocess
import sys
from concurrent.futures import ProcessPoolExecutor, ThreadPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness  # noqa: E402
import replay_units as ru  # noqa: E402
from sim_port import (ENGAGE, HOLD, NAMES, RETREAT, VARIANTS, Kits, OracleSim, Sim, parse_sim,  # noqa: E402
                      press_of)

ROOT = harness.ROOT
OUT = ROOT / "matches" / "simcal"
DUMP = "hyb-dump"
CONTACT_MAPS = "collision contest corners eight elkring fragment interlock lanes monolith packs pilgrimage rushbait-v2 stampede swirl".split()

# ---------------------------------------------------------------------------------------------------------------
# dump: patch the decide() loop of the three fixed plans

DUMP_HEAD = r'''
    static char sc_buf[8192];
    int sc_bl = 0;
    auto put_s = [&](const char* t) { while (*t && sc_bl < 8100) sc_buf[sc_bl++] = *t++; };
    auto put_i = [&](long long x) {
        char tmp[24]; int n = 0; bool neg = x < 0; if (neg) x = -x;
        do { tmp[n++] = static_cast<char>('0' + x % 10); x /= 10; } while (x && n < 22);
        if (neg && sc_bl < 8100) sc_buf[sc_bl++] = '-';
        while (n && sc_bl < 8100) sc_buf[sc_bl++] = tmp[--n];
    };
    static bool kit_done = false;
    if (!kit_done) {
        kit_done = true;
        put_s("KITENUM "); put_i((int)bc::ability_kind::heal); put_s(" "); put_i((int)bc::ability_kind::shield); put_s(" ");
        put_i((int)bc::ability_kind::dash); put_s(" "); put_i((int)bc::ability_kind::attack_reset); put_s(" "); put_i((int)bc::ability_kind::aoe_damage); put_s("\n");
        for (int t = 0; t < 12; ++t) {
            const Kit* kt = kit_of(static_cast<bc::champion_type>(t));
            if (!kt) continue;
            for (int k = 0; k < 2; ++k) {
                const KitSpell& c = (*kt)[static_cast<std::size_t>(k)];
                put_s("KIT "); put_i(t); put_s(" "); put_i(k); put_s(" "); put_i((int)c.valid); put_s(" "); put_i((int)c.kind); put_s(" ");
                put_i((int)is_damage(c.kind)); put_s(" "); put_i((long long)(c.mod * 1000)); put_s(" "); put_i((long long)(c.range * 1000)); put_s(" ");
                put_i((long long)(c.radius * 1000)); put_s(" "); put_i((int)c.stun); put_s(" "); put_i((int)c.excl); put_s("\n");
            }
        }
        sc_buf[sc_bl] = 0;
        std::fputs(sc_buf, stdout);
        sc_bl = 0;
    }
'''

DUMP_LOOP = r'''State res[3];
for (int p = 0; p < 3; ++p) {
    State s = s0;
    if (!play(s, p)) return v;
    v.score[p] = SCORE;
    res[p] = s;
}
if (bc::fuel_remaining() > 20000) {
    put_s("SIM "); put_i(world.round); put_s(" "); put_i(s0.n); put_s(" "); put_i((int)s0.press);
    for (int i = 0; i < s0.n; ++i) {
        const U& u = s0.u[i];
        put_s(" "); put_i(u.team); put_s(","); put_i((int)u.type); put_s(","); put_i(u.pos.x); put_s(","); put_i(u.pos.y); put_s(",");
        put_i((long long)(u.hp * 10)); put_s(","); put_i((long long)(u.max_hp * 10)); put_s(","); put_i((long long)(u.str * 100)); put_s(",");
        put_i((long long)(u.foc * 100)); put_s(","); put_i(u.range); put_s(","); put_i(u.cd[0]); put_s(","); put_i(u.cd[1]); put_s(",");
        put_i((long long)(u.value * 1000)); put_s(","); put_i((int)u.acts); put_s(","); put_i(u.partner);
    }
    for (int p = 0; p < 3; ++p) {
        put_s(" |"); put_i((long long)(v.score[p] * 1000));
        for (int i = 0; i < s0.n; ++i) { put_s(","); put_i(res[p].u[i].alive ? (long long)(res[p].u[i].hp * 10) : -1); }
    }
    put_s("\n");
    sc_buf[sc_bl] = 0;
    std::fputs(sc_buf, stdout);
}'''


def cmd_dump(a) -> None:
    dst = ROOT / "bots" / DUMP
    shutil.rmtree(dst, ignore_errors=True)
    shutil.copytree(ROOT / "bots" / a.src / "src", dst / "src")
    cfgp = dst / "src" / "config.h"
    c = cfgp.read_text()
    c = re.sub(r"constexpr bool kFightSim = \w+;", "constexpr bool kFightSim = true;", c)
    # dumps carry each body's own `acts`: the engagement cut is applied in the port (eval), not in the data
    c = re.sub(r"constexpr int kSimEngageR = \d+;", "constexpr int kSimEngageR = 0;", c)
    cfgp.write_text(c)
    p = dst / "src" / "fight.cpp"
    s = p.read_text()
    if "#include <cstdio>" not in s:
        s = "#include <cstdio>\n" + s
    head = "    State s0;\n    if (!build(s0)) return v;\n"
    assert s.count(head) == 1, "decide(): build line not found"
    s = s.replace(head, head + DUMP_HEAD, 1)
    m = re.search(r"\n( *)for \(int p = 0; p < 3; \+\+p\) \{\n\s*State s = s0;\n\s*if \(!play\(s, p\)\) return v;\n"
                  r"\s*v\.score\[p\] = (score\(s0, s(?:, p)?\));\n\s*\}", s)
    assert m, "decide(): the loop over the three fixed plans not found"
    ind = m.group(1)
    loop = "\n".join(ind + ln if ln else ln for ln in DUMP_LOOP.replace("SCORE", m.group(2)).splitlines())
    s = s[:m.start()] + "\n" + loop + s[m.end():]
    p.write_text(s)
    harness.build(DUMP)
    print(f"wrote and built bots/{DUMP} from bots/{a.src}")


# ---------------------------------------------------------------------------------------------------------------
# games

def game_dirs(opps: list[str], lo: int, hi: int, maps: list[str] | None = None) -> list[tuple]:
    return [(o, m, v, s) for o in opps for m in (maps or CONTACT_MAPS) for v in range(lo, hi + 1) for s in (0, 1)
            if (ROOT / "maps_var" / m / f"{m}-v{v:02d}.map26a").exists()]


def cmd_games(a) -> None:
    lo, hi = map(int, a.variants.split("-"))
    opps = a.opps.split(",")
    jobs = game_dirs(opps, lo, hi, a.maps.split(",") if a.maps else None)
    if a.shard:
        i, n = map(int, a.shard.split("/"))
        jobs = jobs[i - 1::n]
    harness.build(DUMP)
    for o in opps:
        harness.build(o)

    def one(job):
        o, m, v, side = job
        d = OUT / DUMP / o / f"{m}-v{v}-s{side}"
        if d.exists() and list(d.glob("*.repl26a")):
            return
        shutil.rmtree(d, ignore_errors=True)
        d.mkdir(parents=True)
        A, B = (DUMP, o) if side == 0 else (o, DUMP)
        subprocess.run([str(harness.CAMBC), "run", A, B, "--map", str(ROOT / "maps_var" / m / f"{m}-v{v:02d}.map26a"), "--release", "-o", str(d)],
                       cwd=ROOT, capture_output=True, text=True, timeout=900)

    with ThreadPoolExecutor(8) as ex:
        list(ex.map(one, jobs))
    reps = sorted((OUT / DUMP).glob("*/*/*.repl26a"))
    ru.decode_units(reps, jobs=8)
    print(f"{len(jobs)} games ({len(reps)} on disk)")


# ---------------------------------------------------------------------------------------------------------------
# join

X, Y, HP, AL = 0, 1, 2, 3


def sim_line_ok(p: list[str]) -> bool:
    try:
        n = int(p[2])
        int(p[1])
        if len(p) != 4 + n + 3 or any(len(p[4 + i].split(",")) != 14 for i in range(n)):
            return False
        for i in range(n):
            list(map(int, p[4 + i].split(",")))
        for x in p[4 + n:]:
            if len(x.split(",")) != n + 1:
                return False
            list(map(int, x[1:].split(",")))
        return True
    except (ValueError, IndexError):
        return False


def join_one(args) -> str:
    import json
    f, force = args
    f = Path(f)
    out = f.parent / "dec.pkl"
    if out.exists() and out.stat().st_mtime >= f.stat().st_mtime and not force:
        return str(out)
    side = int(f.parent.name[-1])
    L = harness.read_stdout(f, "ab"[side])
    u = json.loads(ru.cache_path(f).read_text())
    st, ch = u["state"], u["champs"]
    T = len(u["rounds"])
    cheb = lambda a, b: max(abs(a[0] - b[0]), abs(a[1] - b[1]))  # noqa: E731
    recs, bad = [], 0
    for ln in L:
        if not ln.startswith("SIM "):
            continue
        p = ln.split()
        if not sim_line_ok(p):
            bad += 1
            continue
        r, n = int(p[1]), int(p[2])
        if r + 10 >= T:
            continue
        idx = []
        for i in range(n):
            q = p[4 + i].split(",")
            team = side if q[0] == "0" else 1 - side
            ks = [k for k, c in enumerate(ch) if c["team"] == team and c["type"] == NAMES[int(q[1])]]
            idx.append(ks[0] if ks else -1)
        if idx[0] < 0 or not st[idx[0]][r][AL]:
            continue
        act = []
        for k in idx:
            if k < 0:
                act.append(None)
                continue
            died = any(not st[k][i][AL] for i in range(r + 1, r + 4))
            later = []  # (hp at r+h or 0 if died by then, died by r+h) for h = 6, 10
            for h in (6, 10):
                dh = any(not st[k][i][AL] for i in range(r + 1, r + h + 1))
                later.append((0 if dh else st[k][r + h][HP], dh))
            act.append((st[k][r][HP], 0 if died else st[k][r + 3][HP], died, [tuple(st[k][i][:2]) + (st[k][i][AL],) for i in range(r, r + 4)], later))
        me = idx[0]
        foes = [k for k, c in enumerate(ch) if c["team"] != side and st[k][r][AL]]
        s0, n1 = st[me][r], st[me][r + 1]
        mv = HOLD
        if foes and n1[AL] and (n1[0], n1[1]) != (s0[0], s0[1]):
            d0 = min(cheb(s0, st[j][r]) for j in foes)
            d1 = min(cheb(n1, st[j][r]) for j in foes)
            mv = ENGAGE if d1 < d0 else RETREAT if d1 > d0 else HOLD
        recs.append((ln, idx, act, mv))
    kit = [ln for ln in L if ln.startswith("KIT")]
    with open(out, "wb") as fh:
        pickle.dump({"kit": kit, "recs": recs, "side": side, "bad": bad}, fh)
    return str(out)


def cmd_join(a) -> None:
    files = sorted(str(x) for x in (OUT / DUMP).glob("*/*/*.repl26a"))
    with ProcessPoolExecutor(8) as ex:
        res = list(ex.map(join_one, [(f, a.force) for f in files], chunksize=4))
    tot = bad = 0
    for f in res:
        with open(f, "rb") as fh:
            g = pickle.load(fh)
        tot += len(g["recs"])
        bad += g["bad"]
    print(f"{len(res)} games joined: {tot} decisions ({bad} truncated lines skipped)")


def dec_files(a) -> list[str]:
    lo, hi = map(int, a.variants.split("-"))
    out = []
    for p in sorted((OUT / DUMP).glob("*/*/dec.pkl")):
        opp, game = p.parent.parent.name, p.parent.name
        v = int(game.rsplit("-v", 1)[1].split("-")[0])
        if (not a.opps or opp in a.opps.split(",")) and lo <= v <= hi:
            out.append(str(p))
    return out


# ---------------------------------------------------------------------------------------------------------------
# validate

def validate_one(args) -> tuple[int, int, int]:
    path, dyn = args
    with open(path, "rb") as fh:
        g = pickle.load(fh)
    kits = Kits(g["kit"])
    sim = Sim(VARIANTS[dyn])
    tot = ok = okp = 0
    for ln, _idx, _act, _mv in g["recs"]:
        r, s0, press, preds = parse_sim(ln, kits)
        tot += 1
        okp += press_of(s0) == bool(press)
        good = True
        for p in range(3):
            s, sc = sim.run(s0, p)
            hp = [u.hp if u.alive else -1 for u in s.u]
            if abs(sc - preds[p][0]) > 0.002 or any(abs(h - q) > 0.15 for h, q in zip(hp, preds[p][1])):
                good = False
        ok += good
    return tot, ok, okp


def cmd_validate(a) -> None:
    files = dec_files(a)[:: max(1, a.every)]
    T = O = P = 0
    with ProcessPoolExecutor(8) as ex:
        for t, o, p in ex.map(validate_one, [(f, a.dyn) for f in files]):
            T, O, P = T + t, O + o, P + p
    print(f"{len(files)} games, {T} decisions: port reproduces {O} ({O / max(T, 1):.1%}); press flag {P / max(T, 1):.1%}")


# ---------------------------------------------------------------------------------------------------------------
# eval

def corr(xs, ys) -> float:
    n = len(xs)
    if n < 3:
        return float("nan")
    mx, my = sum(xs) / n, sum(ys) / n
    sxy = sum((x - mx) * (y - my) for x, y in zip(xs, ys))
    sxx = sum((x - mx) ** 2 for x in xs)
    syy = sum((y - my) ** 2 for y in ys)
    return sxy / math.sqrt(sxx * syy) if sxx > 0 and syy > 0 else float("nan")


def eval_one(args):
    path, names, every, horizon, rounds = args
    with open(path, "rb") as fh:
        g = pickle.load(fh)
    kits = Kits(g["kit"])
    out = {nm: [] for nm in names}
    for di, (ln, _idx, act, mv) in enumerate(g["recs"]):
        if di % every:
            continue
        r, s0, press, preds = parse_sim(ln, kits)
        near = min((s0.d[0][j] for j in s0.side[1]), default=99)
        if horizon == 3:
            acts = [None if x is None else (x[0] - x[1], x[2]) for x in act]
        else:
            hi = {6: 0, 10: 1}[horizon]
            acts = [None if x is None else (x[0] - x[4][hi][0], x[4][hi][1]) for x in act]
        for nm in names:
            dyn = VARIANTS[nm]
            s = s0.copy()
            if dyn.get("oracle"):
                OracleSim().play_oracle(s, [x[3] if x is not None else None for x in act])
            else:
                Sim(dyn).play(s, mv, rounds)
            pe = po = ae = ao = pde = pdo = ade = ado = 0.0
            bk = [0.0] * 6
            for i, (u, u0) in enumerate(zip(s.u, s0.u)):
                if acts[i] is None:
                    continue
                pl = u0.hp - (u.hp if u.alive else 0.0)
                al, died = acts[i]
                nr = min((s0.d[i][j] for j in s0.side[1 - u0.team]), default=99)
                b = 0 if nr <= 2 else 1 if nr <= 4 else 2
                bk[2 * b] += pl
                bk[2 * b + 1] += max(al, 0.0)
                if u.team == 1:
                    pe += pl; ae += al; pde += not u.alive; ade += died  # noqa: E702
                else:
                    po += pl; ao += al; pdo += not u.alive; ado += died  # noqa: E702
            out[nm].append((mv, near, pe, ae, po, ao, pde, ade, pdo, ado, *bk))
    return out


def cmd_eval(a) -> None:
    names = a.names
    for nm in names:
        if nm not in VARIANTS:
            sys.exit(f"unknown dynamics {nm!r}: {', '.join(VARIANTS)}")
    files = dec_files(a)
    res = {nm: [] for nm in names}
    with ProcessPoolExecutor(8) as ex:
        for out in ex.map(eval_one, [(f, names, a.every, a.horizon, a.rounds) for f in files]):
            for nm in names:
                res[nm].extend(out[nm])
    print(f"{len(files)} games, {len(res[names[0]])} decisions (every {a.every}); under my actual first move: {a.rounds} simulated rounds vs {a.horizon} actual")
    print(f"{'dynamics':<12}{'subset':<9}{'n':>7} | {'enemy loss p/a':>16} {'r':>5} | {'own loss p/a':>15} {'r':>5} | {'net r':>5} | "
          f"{'e deaths p/a':>13} | {'o deaths p/a':>13} | a/p d1-2 d3-4 d5+")
    for subset, cond in [("all", lambda x: True), ("near<=3", lambda x: x[1] <= 3), ("engage", lambda x: x[0] == ENGAGE),
                         ("hold", lambda x: x[0] == HOLD), ("retreat", lambda x: x[0] == RETREAT)]:
        for nm in names:
            R = [x for x in res[nm] if cond(x)]
            if not R:
                continue
            n = len(R)
            m = lambda k: sum(x[k] for x in R) / n  # noqa: E731
            ce = corr([x[2] for x in R], [x[3] for x in R])
            co = corr([x[4] for x in R], [x[5] for x in R])
            cn = corr([x[2] - x[4] for x in R], [x[3] - x[5] for x in R])
            rb = " ".join(f"{m(11 + 2 * b) / max(m(10 + 2 * b), 1e-9):4.2f}" for b in range(3))
            print(f"{nm:<12}{subset:<9}{n:>7} | {m(2):7.0f} /{m(3):7.0f} {ce:5.2f} | {m(4):6.0f} /{m(5):7.0f} {co:5.2f} | {cn:5.2f} | "
                  f"{m(6):5.3f}/{m(7):6.3f} | {m(8):5.3f}/{m(9):6.3f} | {rb}")
        print()


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("dump")
    p.add_argument("--src", default="hybrid2")
    p = sub.add_parser("games")
    p.add_argument("--opps", default="opp-larp23,opp-fx2-meta,opp-fx-caster,hybrid-v32")
    p.add_argument("--variants", default="0-3")
    p.add_argument("--maps", help="map sets under maps_var/ (default: the 14 contact maps; e.g. genc for dense unseen maps)")
    p.add_argument("--shard")
    p = sub.add_parser("join")
    p.add_argument("--force", action="store_true", help="rejoin games already joined")
    for name in ("validate", "eval"):
        p = sub.add_parser(name)
        p.add_argument("--opps")
        p.add_argument("--variants", default="0-19")
        if name == "validate":
            p.add_argument("--dyn", default="base")
            p.add_argument("--every", type=int, default=8, help="every n-th game")
        else:
            p.add_argument("names", nargs="+")
            p.add_argument("--every", type=int, default=10, help="every n-th decision")
            p.add_argument("--horizon", type=int, default=3, choices=(3, 6, 10), help="actual outcome over this many rounds")
            p.add_argument("--rounds", type=int, default=3, help="simulated rounds")
    a = ap.parse_args()
    {"dump": cmd_dump, "games": cmd_games, "join": cmd_join, "validate": cmd_validate, "eval": cmd_eval}[a.cmd](a)


if __name__ == "__main__":
    main()
