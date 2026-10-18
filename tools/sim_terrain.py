#!/usr/bin/env python3
"""Terrain for the fight simulator (STRATEGY 8s): does the map (walls, holes, bushes) explain where the simulator's
forecasts go wrong, and do terrain-aware dynamics forecast better? Works offline on the decisions tools/sim_calib.py
dumped and joined (matches/simcal/hyb-dump/<opp>/<map>-v<v>-s<side>/dec.pkl), with each game's map file.

The simulator (fight.cpp namespace sim, mirrored in tools/sim_port.py) sees space as pairwise Chebyshev distances
only. Terrain facts used here (SUMMARY.md: walls block movement and line of sight; holes block walking but not
sight; bushes are walkable and block sight, a unit inside one is seen only from its own bush cluster):
  walk(a, b)   BFS steps over tiles that are not wall / hole (8-neighbour, as the engine moves)
  los(a, b)    no wall tile on the ray between a and b, and no bush tile on it outside the viewer's own cluster
  seen(a, b)   b within 8 of a (Chebyshev), los(a, b), and b not in a bush unless a is in the same bush cluster

  PY=~/miniconda3/envs/battlecode/bin/python
  $PY tools/sim_terrain.py diag [--every 5] [--horizon 6] [--opps ..]   # forecast error of the base simulator by terrain
"""
from __future__ import annotations

import argparse
import collections
import json
import pickle
import subprocess
import sys
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import replay_stats  # noqa: E402
from sim_port import ENGAGE, HOLD, RETREAT, VARG, VARIANTS, Kits, Sim, State, dpt, parse_sim  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
DUMP = ROOT / "matches" / "simcal" / "hyb-dump"
CACHE = ROOT / "matches" / "simcal" / "terrain"
SIGHT = 8


def map_file(game_dir: Path) -> Path:
    m, rest = game_dir.name.rsplit("-v", 1)
    v = int(rest.split("-")[0])
    return ROOT / "maps_var" / m / f"{m}-v{v:02d}.map26a"


def profiles(files: list[Path]) -> dict[str, dict]:
    """Map rows ('.' floor, 'W' wall, 'H' hole, 'B' bush, ...) per map file, cached as JSON."""
    CACHE.mkdir(parents=True, exist_ok=True)
    out, todo = {}, []
    for f in files:
        c = CACHE / (f.stem + ".json")
        if c.exists():
            out[str(f)] = json.loads(c.read_text())
        else:
            todo.append(f)
    if todo:
        txt = subprocess.run(["node", str(ROOT / "tools" / "map_profile.js"), str(replay_stats.engine_wasm())] + [str(f) for f in todo],
                             capture_output=True, text=True, check=True).stdout
        for f, ln in zip(todo, [x for x in txt.splitlines() if x.strip()]):
            d = json.loads(ln)
            keep = {"W": d["W"], "H": d["H"], "rows": d["rows"]}
            (CACHE / (f.stem + ".json")).write_text(json.dumps(keep))
            out[str(f)] = keep
    return out


class Terrain:
    def __init__(self, prof: dict):
        self.W, self.H, rows = prof["W"], prof["H"], prof["rows"]
        self.block = [[c in "WHA" for c in r] for r in rows]  # no walking (altars too)
        self.wall = [[c == "W" for c in r] for r in rows]     # no walking, no sight
        self.bush = [[c == "B" for c in r] for r in rows]
        # bush clusters (8-connected), -1 outside bushes
        self.cluster = [[-1] * self.W for _ in range(self.H)]
        k = 0
        for y in range(self.H):
            for x in range(self.W):
                if self.bush[y][x] and self.cluster[y][x] < 0:
                    q = [(x, y)]
                    self.cluster[y][x] = k
                    while q:
                        a, b = q.pop()
                        for dx in (-1, 0, 1):
                            for dy in (-1, 0, 1):
                                u, v = a + dx, b + dy
                                if 0 <= u < self.W and 0 <= v < self.H and self.bush[v][u] and self.cluster[v][u] < 0:
                                    self.cluster[v][u] = k
                                    q.append((u, v))
                    k += 1

    def inb(self, x, y) -> bool:
        return 0 <= x < self.W and 0 <= y < self.H

    def walk_from(self, src: tuple[int, int], radius: int = 16) -> dict:
        """BFS steps from src over walkable tiles within Chebyshev radius (the start tile counts even if blocked)."""
        dist = {src: 0}
        q = collections.deque([src])
        sx, sy = src
        while q:
            p = q.popleft()
            dp = dist[p]
            for dx in (-1, 0, 1):
                for dy in (-1, 0, 1):
                    n = (p[0] + dx, p[1] + dy)
                    if (dx or dy) and n not in dist and self.inb(*n) and max(abs(n[0] - sx), abs(n[1] - sy)) <= radius \
                            and not self.block[n[1]][n[0]]:
                        dist[n] = dp + 1
                        q.append(n)
        return dist

    def walk(self, field: dict, b: tuple[int, int]) -> int:
        """Steps to stand next to b (b itself is occupied by a unit): min over b's neighbours, 99 if unreachable."""
        best = field.get(b, 99)
        for dx in (-1, 0, 1):
            for dy in (-1, 0, 1):
                v = field.get((b[0] + dx, b[1] + dy))
                if v is not None:
                    best = min(best, v + 1)
        return best

    def ray(self, a, b):
        """Tiles strictly between a and b on a supercover-free Bresenham line."""
        (x0, y0), (x1, y1) = a, b
        dx, dy = abs(x1 - x0), abs(y1 - y0)
        sx, sy = (1 if x1 > x0 else -1), (1 if y1 > y0 else -1)
        err = dx - dy
        x, y = x0, y0
        out = []
        while (x, y) != (x1, y1):
            e2 = 2 * err
            if e2 > -dy:
                err -= dy
                x += sx
            if e2 < dx:
                err += dx
                y += sy
            if (x, y) != (x1, y1):
                out.append((x, y))
        return out

    def los(self, a, b) -> bool:
        own = self.cluster[a[1]][a[0]] if self.inb(*a) else -1
        for x, y in self.ray(a, b):
            if self.wall[y][x]:
                return False
            c = self.cluster[y][x]
            if c >= 0 and c != own:
                return False
        return True

    def seen(self, a, b) -> bool:
        if max(abs(a[0] - b[0]), abs(a[1] - b[1])) > SIGHT:
            return False
        cb = self.cluster[b[1]][b[0]] if self.inb(*b) else -1
        if cb >= 0 and cb != (self.cluster[a[1]][a[0]] if self.inb(*a) else -1) and max(abs(a[0] - b[0]), abs(a[1] - b[1])) > 1:
            return False
        return self.los(a, b)


# ---------------------------------------------------------------------------------------------------------------
# terrain-aware dynamics (a subclass: tools/sim_port.py stays the exact mirror of fight.cpp)

class TState(State):
    """State + terrain: vis[i][j] (i can target j), room[i] (steps i can still back away)."""
    __slots__ = ("vis", "room")

    @staticmethod
    def of(s: State) -> "TState":
        t = TState.__new__(TState)
        t.u, t.d, t.side, t.n, t.press, t.kits = s.u, s.d, s.side, s.n, s.press, s.kits
        t.vis = [[True] * s.n for _ in range(s.n)]
        t.room = [99] * s.n
        return t

    def copy(self) -> "TState":
        t = TState.of(State.copy(self))
        t.vis = [r[:] for r in self.vis]
        t.room = list(self.room)
        return t


class TerrainSim(Sim):
    """Sim with terrain, from the start geometry (the simulator keeps no positions while it plays):
      walls  d[i][j] = how far attacker i is from hitting j: melee walking distance (steps to stand next to j, + 1),
             ranged Chebyshev when the ray is clear (shooting over holes), else walking distance. Asymmetric; steps
             change both directions as before.
      vis    i targets j only if i sees j at the start (bush clusters, walls, sight 8) or they are adjacent; area
             spells still hit everything in the area.
      room   steps each unit can back away (greedy ascent on the walking-distance field of its opponents, <= 3):
             a cornered unit cannot step away.
    """

    def __init__(self, dyn: dict | None = None, walls=True, vis=True, room=True):
        super().__init__(dyn)
        self.use_walls, self.use_vis, self.use_room = walls, vis, room

    def prepare(self, s0: State, T: Terrain) -> TState:
        s = TState.of(s0.copy())
        n = s.n
        pos = [(u.x, u.y) for u in s.u]
        fields = [T.walk_from(p, 14) for p in pos] if self.use_walls else None
        for i in range(n):
            for j in range(n):
                if i == j:
                    continue
                c = max(abs(pos[i][0] - pos[j][0]), abs(pos[i][1] - pos[j][1]))
                if self.use_walls and c <= 14:
                    w = T.walk(fields[i], pos[j])
                    if s.u[i].melee or not T.los(pos[i], pos[j]):
                        s.d[i][j] = min(max(c, w), 99)
                if self.use_vis and s.u[i].team != s.u[j].team and c > 1:
                    s.vis[i][j] = T.seen(pos[i], pos[j])
        if self.use_room:
            for team in (0, 1):
                foes = [pos[j] for j in s.side[1 - team] if s.u[j].alive]
                if not foes:
                    continue
                # multi-source walking distance from the opponents
                dist = {p: 0 for p in foes}
                q = collections.deque(foes)
                cx = sum(p[0] for p in foes) // len(foes)
                cy = sum(p[1] for p in foes) // len(foes)
                while q:
                    p = q.popleft()
                    for dx in (-1, 0, 1):
                        for dy in (-1, 0, 1):
                            nb = (p[0] + dx, p[1] + dy)
                            if (dx or dy) and nb not in dist and T.inb(*nb) and not T.block[nb[1]][nb[0]] \
                                    and max(abs(nb[0] - cx), abs(nb[1] - cy)) <= 16:
                                dist[nb] = dist[p] + 1
                                q.append(nb)
                for i in s.side[team]:
                    p, k = pos[i], 0
                    while k < 3:
                        cur = dist.get(p, 99)
                        best = None
                        for dx in (-1, 0, 1):
                            for dy in (-1, 0, 1):
                                nb = (p[0] + dx, p[1] + dy)
                                if (dx or dy) and T.inb(*nb) and not T.block[nb[1]][nb[0]] and dist.get(nb, 99) > cur:
                                    if best is None or dist.get(nb, 99) > dist.get(best, 99):
                                        best = nb
                        if best is None:
                            break
                        p, k = best, k + 1
                    s.room[i] = k
        return s

    @staticmethod
    def step_toward(s, i, t):
        d = s.d
        if d[i][t] <= 1:
            return
        for j in range(s.n):
            if j == i:
                continue
            dj = d[i][j]
            if j == t or (d[t][j] < dj and dj > 1):
                d[i][j] = dj - 1
                if d[j][i] > 1:
                    d[j][i] -= 1

    @staticmethod
    def step_away(s, i):
        if s.room[i] <= 0:
            return
        s.room[i] -= 1
        foe = 1 - s.u[i].team
        d = s.d
        for j in s.side[foe]:
            if d[i][j] <= 8:
                d[i][j] += 1
                d[j][i] += 1

    def basic(self, s, i, t):
        st = s.u[i].str
        self.deal(s, i, t, st)
        if s.u[i].type == VARG:
            foe = 1 - s.u[i].team
            for j in s.side[foe]:
                if j != t and s.u[j].alive and min(s.d[t][j], s.d[j][t]) <= 1:
                    self.deal(s, i, j, st)

    def act(self, s, i, plan):
        # Hidden targets: shown to the base act() as out of reach (distance 99) unless adjacent, then restored.
        if not self.use_vis:
            return super().act(s, i, plan)
        row = s.d[i]
        hid = [(j, row[j]) for j in s.side[1 - s.u[i].team] if not s.vis[i][j] and row[j] > 1]
        for j, _ in hid:
            row[j] = 99
        try:
            super().act(s, i, plan)
        finally:
            for j, v in hid:  # steps moved the masked entry by 99 - row[j]: apply that to the true distance
                row[j] = max(1, v - (99 - row[j]))
                if row[j] <= 1:
                    s.vis[i][j] = True


# Fog prior (fitted from replays, `fog`): expected enemies within sight of me that the simulator does not know =
# (enemies not accounted for) x rate(share of the tiles within 8 that I cannot see).
FOG_OCC = [0.075, 0.225, 0.375, 0.525, 0.675]
FOG_RATE = [0.05, 0.09, 0.12, 0.175, 0.375]


def fog_rate(occ: float) -> float:
    if occ <= FOG_OCC[0]:
        return FOG_RATE[0] * occ / FOG_OCC[0] if FOG_OCC[0] else FOG_RATE[0]
    for k in range(1, len(FOG_OCC)):
        if occ <= FOG_OCC[k]:
            t = (occ - FOG_OCC[k - 1]) / (FOG_OCC[k] - FOG_OCC[k - 1])
            return FOG_RATE[k - 1] + t * (FOG_RATE[k] - FOG_RATE[k - 1])
    return FOG_RATE[-1]


def add_phantom(s, expect: float, dist: int = 4, cap: float = 1.5, min_e: float = 0.1):
    """One phantom enemy standing in for the expected unseen ones: a copy of the strongest known enemy (else of me)
    with damage and health scaled by the expected count (<= cap), `dist` from each of my bodies, pressing in."""
    if expect < min_e:
        return s
    e = min(expect, cap)
    foes = [s.u[j] for j in s.side[1]]
    proto = max(foes, key=dpt) if foes else s.u[0]
    p = proto.copy()
    p.team = 1
    p.hp = p.max_hp = proto.max_hp * min(e, 1.0)
    p.str, p.foc = proto.str * e, proto.foc * e
    p.cd = [0, 0]
    p.value = 1.0 * min(e, 1.0)
    p.acts, p.partner, p.alive, p.stunned, p.shield, p.hit, p.hit_now, p.idle = True, -1, True, False, 0.0, False, False, False
    k = s.n
    s.u.append(p)
    s.side = [list(s.side[0]), list(s.side[1]) + [k]]
    s.n += 1
    for row in s.d:
        row.append(99)
    s.d.append([99] * s.n)
    for i in range(k):
        if s.u[i].team == 0:
            s.d[i][k] = s.d[k][i] = dist
        else:
            s.d[i][k] = s.d[k][i] = 2
    s.d[k][k] = 0
    if hasattr(s, "vis"):
        for r_ in s.vis:
            r_.append(True)
        s.vis.append([True] * s.n)
        s.room.append(99)
    return s


def terrain_variants():
    return {"t_walls": dict(walls=True, vis=False, room=False), "t_vis": dict(walls=False, vis=True, room=False),
            "t_room": dict(walls=False, vis=False, room=True), "t_all": dict(walls=True, vis=True, room=True)}


# ---------------------------------------------------------------------------------------------------------------
# diag

def terrain_of_state(T: Terrain, s0) -> dict:
    """Terrain facts of a decision's start state: per cross-team pair within 10, walk vs Chebyshev and sight."""
    me = s0.u[0]
    fields = {i: T.walk_from((s0.u[i].x, s0.u[i].y)) for i in s0.side[0]}
    det, nolos, hidden, pairs = 0, 0, 0, 0
    near = (99, 0, True)  # (cheb, detour, sight) of my nearest opponent
    for i in s0.side[0]:
        a = s0.u[i]
        for j in s0.side[1]:
            b = s0.u[j]
            d = max(abs(a.x - b.x), abs(a.y - b.y))
            if d > 10:
                continue
            w = T.walk(fields[i], (b.x, b.y))
            sg = T.seen((a.x, a.y), (b.x, b.y)) or T.seen((b.x, b.y), (a.x, a.y))
            pairs += 1
            det += w - d >= 3
            nolos += not T.los((a.x, a.y), (b.x, b.y))
            hidden += not sg
            if i == 0 and d < near[0]:
                near = (d, w - d, sg)
    bush_me = T.inb(me.x, me.y) and T.bush[me.y][me.x]
    bush_any = any(T.inb(u.x, u.y) and T.bush[u.y][u.x] for u in s0.u)
    return {"pairs": pairs, "detour": det, "nolos": nolos, "hidden": hidden, "near_d": near[0], "near_det": near[1],
            "near_seen": near[2], "bush_me": bush_me, "bush_any": bush_any}


def diag_one(args):
    path, every, horizon, prof = args
    with open(path, "rb") as fh:
        g = pickle.load(fh)
    T = Terrain(prof)
    kits = Kits(g["kit"])
    sim = Sim(VARIANTS["base"])
    hi = {6: 0, 10: 1}[horizon]
    out = []
    for di, (ln, _idx, act, mv) in enumerate(g["recs"]):
        if di % every:
            continue
        r, s0, press, preds = parse_sim(ln, kits)
        tf = terrain_of_state(T, s0)
        s = s0.copy()
        sim.play(s, mv, 3)
        pe = ae = po = ao = 0.0
        pd = ad = 0
        for i, (u, u0) in enumerate(zip(s.u, s0.u)):
            x = act[i]
            if x is None:
                continue
            pl = u0.hp - (u.hp if u.alive else 0.0)
            al = x[0] - x[4][hi][0]
            if u0.team == 1:
                pe += pl
                ae += al
            else:
                po += pl
                ao += al
                pd += not u.alive
                ad += x[4][hi][1]
        out.append((tf, mv, pe, ae, po, ao, pd, ad))
    return out


def fog_params(name: str) -> dict | None:
    """fog[_dN][_xM][_cC]: phantom at distance N (4), rate x M (1), expected count capped at C (1.5)."""
    if not name.startswith("fog"):
        return None
    out = {"dist": 4, "mul": 1.0, "cap": 1.5}
    for part in name.split("_")[1:]:
        if part[0] == "d":
            out["dist"] = int(part[1:])
        elif part[0] == "x":
            out["mul"] = float(part[1:].replace("p", "."))
        elif part[0] == "c":
            out["cap"] = float(part[1:].replace("p", "."))
    return out


def make_sim(name: str):
    tv = terrain_variants()
    if name in tv:
        return TerrainSim(VARIANTS["base"], **tv[name])
    if name.startswith("fog"):
        return Sim(VARIANTS["base"])
    return Sim(VARIANTS[name])


def eval_one(args):
    path, every, horizon, prof, names = args
    with open(path, "rb") as fh:
        g = pickle.load(fh)
    T = Terrain(prof)
    kits = Kits(g["kit"])
    sims = {nm: make_sim(nm) for nm in names}
    hi = {6: 0, 10: 1}[horizon]
    st = ch = None
    if any(fog_params(nm) for nm in names):
        import replay_units as ru
        rep = next(Path(path).parent.glob("*.repl26a"))
        u = json.loads(ru.cache_path(rep).read_text())
        st, ch = u["state"], u["champs"]
    out = []
    for di, (ln, idx, act, mv) in enumerate(g["recs"]):
        if di % every:
            continue
        r, s0, press, preds = parse_sim(ln, kits)
        tf = terrain_of_state(T, s0)
        expect = 0.0
        if st is not None:
            # what the bot can know: enemies alive that are not in its state (draft + deaths), its own vision
            foes = sum(1 for k, c in enumerate(ch) if c["team"] != g["side"] and st[k][r][3])
            ua = max(0, foes - len(s0.side[1]))
            expect = ua * fog_rate(occlusion(T, (s0.u[0].x, s0.u[0].y))[0])
        tf["expect"] = expect
        per = {}
        for nm, sim in sims.items():
            s1 = sim.prepare(s0, T) if isinstance(sim, TerrainSim) else s0.copy()
            fp = fog_params(nm)
            if fp:
                s1 = add_phantom(s1, expect * fp["mul"], dist=fp["dist"], cap=fp["cap"])
            sim.play(s1, mv, 3)
            pe = ae = po = ao = 0.0
            pd = ad = 0
            for i, (u, u0) in enumerate(zip(s1.u, s0.u)):
                x = act[i]
                if x is None:
                    continue
                pl = u0.hp - (u.hp if u.alive else 0.0)
                al = x[0] - x[4][hi][0]
                if u0.team == 1:
                    pe += pl
                    ae += al
                else:
                    po += pl
                    ao += al
                    pd += not u.alive
                    ad += x[4][hi][1]
            per[nm] = (tf, mv, pe, ae, po, ao, pd, ad)
        out.append(per)
    return out


def subsets():
    return [("all", lambda x: True),
            ("  engage", lambda x: x[1] == ENGAGE), ("  hold", lambda x: x[1] == HOLD), ("  retreat", lambda x: x[1] == RETREAT),
            ("no terrain effect", lambda x: x[0]["detour"] == 0 and x[0]["hidden"] == 0),
            ("some pair detour >= 3", lambda x: x[0]["detour"] > 0),
            ("some pair hidden", lambda x: x[0]["hidden"] > 0),
            ("nearest opp hidden", lambda x: not x[0]["near_seen"]),
            ("someone in a bush", lambda x: x[0]["bush_any"]),
            ("fog expect < 0.1", lambda x: x[0].get("expect", 0) < 0.1),
            ("fog expect 0.1-0.4", lambda x: 0.1 <= x[0].get("expect", 0) < 0.4),
            ("fog expect >= 0.4", lambda x: x[0].get("expect", 0) >= 0.4)]


def cmd_eval(a) -> None:
    files = dec_files(a.opps, a.maps)
    profs = profiles(sorted({map_file(p.parent) for p in files}))
    res = []
    with ProcessPoolExecutor(8) as ex:
        for out in ex.map(eval_one, [(str(p), a.every, a.horizon, profs[str(map_file(p.parent))], a.names) for p in files], chunksize=2):
            res.extend(out)
    print(f"{len(files)} games, {len(res)} decisions (every {a.every}); 3 simulated rounds vs {a.horizon} actual, under my actual move")
    print(f"{'subset':<24}{'dynamics':<9}{'n':>7} | {'enemy loss p/a':>15} {'r':>5} | {'own loss p/a':>15} {'r':>5} | {'net r':>5} | {'own deaths p/a':>14}")
    for name, cond in subsets():
        for nm in a.names:
            R = [x[nm] for x in res if cond(x[nm])]
            if len(R) < 30:
                continue
            n = len(R)
            m = lambda k: sum(x[k] for x in R) / n  # noqa: E731
            ce = corr([x[2] for x in R], [x[3] for x in R])
            co = corr([x[4] for x in R], [x[5] for x in R])
            cn = corr([x[2] - x[4] for x in R], [x[3] - x[5] for x in R])
            print(f"{name:<24}{nm:<9}{n:>7} | {m(2):6.0f} /{m(3):6.0f} {ce:5.2f} | {m(4):6.0f} /{m(5):6.0f} {co:5.2f} | {cn:5.2f} | {m(6):5.3f} /{m(7):6.3f}")
        print()


def occlusion(T: Terrain, p: tuple[int, int], r: int = SIGHT) -> tuple[float, int, int]:
    """Around p: share of the tiles within r that p cannot see (walls / bushes), bush tiles and wall tiles within r."""
    tot = hid = bush = wall = 0
    for dx in range(-r, r + 1):
        for dy in range(-r, r + 1):
            q = (p[0] + dx, p[1] + dy)
            if (dx or dy) and T.inb(*q):
                tot += 1
                bush += T.bush[q[1]][q[0]]
                wall += T.wall[q[1]][q[0]]
                if not T.block[q[1]][q[0]] and not T.seen(p, q):
                    hid += 1
    return hid / max(tot, 1), bush, wall


def fog_one(args):
    """Per decision: enemies near me that the simulator did not know (from the replay), local occlusion, and the
    base forecast vs what happened (6 rounds)."""
    path, every, prof = args
    import replay_units as ru
    with open(path, "rb") as fh:
        g = pickle.load(fh)
    T = Terrain(prof)
    kits = Kits(g["kit"])
    side = g["side"]
    rep = next(Path(path).parent.glob("*.repl26a"))
    u = json.loads(ru.cache_path(rep).read_text())
    st, ch = u["state"], u["champs"]
    sim = Sim(VARIANTS["base"])
    out = []
    for di, (ln, idx, act, mv) in enumerate(g["recs"]):
        if di % every:
            continue
        r, s0, press, preds = parse_sim(ln, kits)
        me = idx[0]
        mx, my = st[me][r][0], st[me][r][1]
        known = set(k for k in idx if k >= 0)
        foes = [k for k, c in enumerate(ch) if c["team"] != side and st[k][r][3]]
        near = [k for k in foes if max(abs(st[k][r][0] - mx), abs(st[k][r][1] - my)) <= SIGHT]
        unseen_now = sum(1 for k in near if k not in known)
        # enemies that come within 4 of me over the next 6 rounds without being in the state
        arrive = sum(1 for k in foes if k not in known and any(
            st[k][q][3] and max(abs(st[k][q][0] - st[me][q][0]), abs(st[k][q][1] - st[me][q][1])) <= 4
            for q in range(r + 1, min(r + 7, len(st[k])))))
        occ, bush, wall = occlusion(T, (mx, my))
        s = s0.copy()
        sim.play(s, mv, 3)
        pd = sum(1 for i, (a, b) in enumerate(zip(s.u, s0.u)) if b.team == 0 and act[i] is not None and not a.alive)
        ad = sum(1 for i, b in enumerate(s0.u) if b.team == 0 and act[i] is not None and act[i][4][0][1])
        me_died = act[0][4][0][1] if act[0] is not None else 0
        out.append({"unseen": unseen_now, "arrive": arrive, "occ": occ, "bush": bush, "wall": wall, "pd": pd, "ad": ad,
                    "me_p": int(not s.u[0].alive), "me_a": int(me_died), "known_foes": len(s0.side[1]), "foes": len(foes)})
    return out


def cmd_fog(a) -> None:
    files = dec_files(a.opps, a.maps)
    profs = profiles(sorted({map_file(p.parent) for p in files}))
    res = []
    with ProcessPoolExecutor(8) as ex:
        for out in ex.map(fog_one, [(str(p), a.every, profs[str(map_file(p.parent))]) for p in files], chunksize=2):
            res.extend(out)
    print(f"{len(files)} games, {len(res)} decisions (every {a.every}); deaths over 6 rounds (base forecast: 3 simulated)")
    print(f"{'subset':<34}{'n':>7} {'unseen<=8':>9} {'arrive<=4':>9} | {'my death p/a':>13} | {'own deaths p/a':>14}")

    def row(name, R):
        if len(R) < 30:
            return
        n = len(R)
        m = lambda k: sum(x[k] for x in R) / n  # noqa: E731
        print(f"{name:<34}{n:>7} {m('unseen'):9.2f} {m('arrive'):9.2f} | {m('me_p'):5.3f} /{m('me_a'):6.3f} | {m('pd'):5.3f} /{m('ad'):6.3f}")

    row("all", res)
    for lo, hi in ((0, 0.1), (0.1, 0.25), (0.25, 0.4), (0.4, 1.01)):
        row(f"occluded share around me [{lo},{hi})", [x for x in res if lo <= x["occ"] < hi])
    for lo, hi in ((0, 1), (1, 6), (6, 99)):
        row(f"bush tiles within 8 [{lo},{hi})", [x for x in res if lo <= x["bush"] < hi])
    row("no unseen enemy within 8", [x for x in res if x["unseen"] == 0])
    row("1 unseen enemy within 8", [x for x in res if x["unseen"] == 1])
    row("2+ unseen enemies within 8", [x for x in res if x["unseen"] >= 2])
    row("no unseen arrival within 4", [x for x in res if x["arrive"] == 0])
    row("unseen arrival(s) within 4", [x for x in res if x["arrive"] > 0])
    row("known foes < alive foes - 2", [x for x in res if x["known_foes"] < x["foes"] - 2])
    if a.pickle:
        with open(a.pickle, "wb") as fh:
            pickle.dump(res, fh)


def corr(xs, ys) -> float:
    n = len(xs)
    if n < 3:
        return float("nan")
    mx, my = sum(xs) / n, sum(ys) / n
    sxy = sum((x - mx) * (y - my) for x, y in zip(xs, ys))
    sxx = sum((x - mx) ** 2 for x in xs)
    syy = sum((y - my) ** 2 for y in ys)
    return sxy / (sxx * syy) ** 0.5 if sxx > 0 and syy > 0 else float("nan")


def dec_files(opps: str | None, maps: str | None = None) -> list[Path]:
    ms = maps.split(",") if maps else None
    return [p for p in sorted(DUMP.glob("*/*/dec.pkl")) if (not opps or p.parent.parent.name in opps.split(","))
            and (not ms or p.parent.name.rsplit("-v", 1)[0] in ms)]


def cmd_diag(a) -> None:
    files = dec_files(a.opps, a.maps)
    profs = profiles(sorted({map_file(p.parent) for p in files}))
    res = []
    with ProcessPoolExecutor(8) as ex:
        for out in ex.map(diag_one, [(str(p), a.every, a.horizon, profs[str(map_file(p.parent))]) for p in files], chunksize=2):
            res.extend(out)
    print(f"{len(files)} games, {len(res)} decisions (every {a.every}); base simulator, 3 rounds vs {a.horizon} actual, under my actual move")
    print(f"{'subset':<34}{'n':>7} | {'enemy loss p/a':>15} {'r':>5} | {'own loss p/a':>15} {'r':>5} | {'net r':>5} | {'own deaths p/a':>14}")

    def row(name, R):
        if len(R) < 30:
            return
        n = len(R)
        m = lambda k: sum(x[k] for x in R) / n  # noqa: E731
        ce = corr([x[2] for x in R], [x[3] for x in R])
        co = corr([x[4] for x in R], [x[5] for x in R])
        cn = corr([x[2] - x[4] for x in R], [x[3] - x[5] for x in R])
        print(f"{name:<34}{n:>7} | {m(2):6.0f} /{m(3):6.0f} {ce:5.2f} | {m(4):6.0f} /{m(5):6.0f} {co:5.2f} | {cn:5.2f} | {m(6):5.3f} /{m(7):6.3f}")

    row("all", res)
    for mvn, mvv in (("engage", ENGAGE), ("hold", HOLD), ("retreat", RETREAT)):
        row(f"  my move {mvn}", [x for x in res if x[1] == mvv])
    row("nearest opp: walk = cheb (+0-2)", [x for x in res if x[0]["near_det"] < 3])
    row("nearest opp: wall detour 3-9", [x for x in res if 3 <= x[0]["near_det"] < 10])
    row("nearest opp: detour 10+ / unreachable", [x for x in res if x[0]["near_det"] >= 10])
    row("nearest opp: in sight", [x for x in res if x[0]["near_seen"]])
    row("nearest opp: hidden (los/bush)", [x for x in res if not x[0]["near_seen"]])
    row("no pair with terrain effect", [x for x in res if x[0]["detour"] == 0 and x[0]["hidden"] == 0])
    row("some pair detour >= 3", [x for x in res if x[0]["detour"] > 0])
    row("some pair hidden", [x for x in res if x[0]["hidden"] > 0])
    row("half+ pairs detour or hidden", [x for x in res if x[0]["pairs"] and (x[0]["detour"] + x[0]["hidden"]) * 2 >= x[0]["pairs"]])
    row("I stand in a bush", [x for x in res if x[0]["bush_me"]])
    row("someone stands in a bush", [x for x in res if x[0]["bush_any"]])
    if a.pickle:
        with open(a.pickle, "wb") as fh:
            pickle.dump(res, fh)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("diag")
    p.add_argument("--every", type=int, default=5)
    p.add_argument("--horizon", type=int, default=6, choices=(6, 10))
    p.add_argument("--opps")
    p.add_argument("--maps", help="map names / sets (game dir prefix), e.g. genc")
    p.add_argument("--pickle")
    p = sub.add_parser("eval")
    p.add_argument("names", nargs="+", help="base / sim_port.VARIANTS names, t_walls, t_vis, t_room, t_all")
    p.add_argument("--every", type=int, default=10)
    p.add_argument("--horizon", type=int, default=6, choices=(6, 10))
    p.add_argument("--opps")
    p.add_argument("--maps", help="map names / sets (game dir prefix), e.g. genc")
    p = sub.add_parser("fog")
    p.add_argument("--every", type=int, default=10)
    p.add_argument("--opps")
    p.add_argument("--maps")
    p.add_argument("--pickle")
    a = ap.parse_args()
    {"diag": cmd_diag, "eval": cmd_eval, "fog": cmd_fog}[a.cmd](a)


if __name__ == "__main__":
    main()
