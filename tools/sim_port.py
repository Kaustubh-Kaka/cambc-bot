"""Python mirror of the fight simulator (bots/hybrid2/src/fight.cpp namespace sim; STRATEGY 8o-8q), used by
tools/sim_calib.py to test forward-model dynamics offline against what happened in games. With the default
dynamics it reproduces the bot's predictions exactly (sim_calib.py validate); keep it in step with fight.cpp.

Dynamics knobs (dict passed to Sim), all off = v33:
  engage_r  : bodies (not me) farther than this from every opponent at the start do not act  (cfg::kSimEngageR)
  budget    : how far beyond my reach I close in under engage (3)                             (cfg::kSimMyBudget)
  ebudget   : the same for other pressing / engaging bodies (3)                                (cfg::kSimOtherBudget)
  spell_cut : damage spells only on targets within reach - this (0)                            (cfg::kSimSpellCut)
  enemy     : 'press' (v33 rule) | 'hold' | 'model1' (top-team tree) | 'model2' (local tree)  (cfg::kSimOppModel)
  ally      : 'hold' (v33) | 'model'                                                           (cfg::kSimAllyModel)
  join      : (R, k) bodies first farther than R from every opponent act from round k
  dmg_mul   : every hit x this
"""
from __future__ import annotations

ENGAGE, HOLD, RETREAT = 0, 1, 2
RYTH, VESPER, VENDETTA, CASSI, ISSAC, STELLAR, PRISM, MARCELLA, WILLOW, REN, VARG, TAVI = range(12)
NAMES = ["ryth", "vesper_vale", "vendetta", "cassi", "issac", "stellar", "prism", "marcella", "willow", "ren", "varg", "tavi"]


class Spell:
    __slots__ = ("valid", "kind", "isdmg", "mod", "range", "radius", "stun", "excl")


class Kits:
    def __init__(self, lines: list[str]):
        self.k = [[None, None] for _ in range(12)]
        for ln in lines:
            p = ln.split()
            if p[0] == "KITENUM":
                self.HEAL, self.SHIELD, self.DASH, self.RESET, self.AOE = map(int, p[1:6])
            elif p[0] == "KIT":
                t, k = int(p[1]), int(p[2])
                s = Spell()
                s.valid, s.kind, s.isdmg = int(p[3]), int(p[4]), int(p[5])
                s.mod, s.range, s.radius = int(p[6]) / 1000, int(p[7]) / 1000, int(p[8]) / 1000
                s.stun, s.excl = int(p[9]), int(p[10])
                self.k[t][k] = s


class U:
    __slots__ = ("team", "type", "x", "y", "hp", "max_hp", "str", "foc", "range", "cd", "value", "acts", "partner", "melee", "alive",
                 "stunned", "shield", "reach", "k_heal", "k_shield", "k_dash", "k_reset", "kit", "hit", "hit_now", "idle")

    def copy(self) -> "U":
        n = U.__new__(U)
        for f in U.__slots__:
            setattr(n, f, getattr(self, f))
        n.cd = list(self.cd)
        return n


def set_kit(u: U, kits: Kits) -> None:
    u.kit = kits.k[u.type]
    u.reach = [-1, -1]
    u.k_heal = u.k_shield = u.k_dash = u.k_reset = -1
    for k in range(2):
        c = u.kit[k]
        if c is None or not c.valid:
            continue
        if c.isdmg and (c.mod > 0 or c.stun):
            u.reach[k] = int(c.range + (c.radius if c.kind == kits.AOE else 0.0))
        elif c.kind == kits.HEAL:
            u.k_heal = k
        elif c.kind == kits.SHIELD:
            u.k_shield = k
        elif c.kind == kits.DASH:
            u.k_dash = k
        elif c.kind == kits.RESET:
            u.k_reset = k


class State:
    __slots__ = ("u", "d", "side", "n", "press", "kits")

    def copy(self) -> "State":
        s = State.__new__(State)
        s.u = [x.copy() for x in self.u]
        s.d = [row[:] for row in self.d]
        s.side, s.n, s.press, s.kits = self.side, self.n, self.press, self.kits
        return s


def parse_sim(line: str, kits: Kits):
    """-> (round, State, dumped press, [score, hp list] per plan)"""
    p = line.split()
    r, n, press = int(p[1]), int(p[2]), int(p[3])
    s = State()
    s.kits = kits
    s.u, s.side = [], [[], []]
    for i in range(n):
        f = list(map(int, p[4 + i].split(",")))
        u = U()
        u.team, u.type, u.x, u.y = f[0], f[1], f[2], f[3]
        u.hp, u.max_hp, u.str, u.foc = f[4] / 10, f[5] / 10, f[6] / 100, f[7] / 100
        u.range, u.cd, u.value, u.acts, u.partner = f[8], [f[9], f[10]], f[11] / 1000, f[12], f[13]
        u.melee = u.range <= 1
        u.alive, u.stunned, u.shield, u.hit, u.hit_now, u.idle = True, False, 0.0, False, False, False
        set_kit(u, kits)
        s.u.append(u)
        s.side[u.team].append(i)
    s.n = n
    s.d = [[min(max(abs(a.x - b.x), abs(a.y - b.y)), 99) for b in s.u] for a in s.u]
    s.press = press_of(s)
    preds = []
    for q in p[4 + n:4 + n + 3]:
        v = q[1:].split(",")
        preds.append((int(v[0]) / 1000, [int(x) / 10 if int(x) >= 0 else -1 for x in v[1:]]))
    return r, s, press, preds


def dpt(u: U) -> float:
    dp = u.str * (1.125 if u.k_reset >= 0 else 1.0)
    for k in range(2):
        if u.reach[k] >= 0:
            dp += u.kit[k].mod * u.foc * 0.125
    return dp


def press_of(s: State) -> bool:
    hp, dp = [0.0, 0.0], [0.0, 0.0]
    for u in s.u:
        hp[u.team] += u.hp
        dp[u.team] += dpt(u)
    return hp[1] * dp[1] >= 0.8 * hp[0] * dp[0]


class Sim:
    def __init__(self, dyn: dict | None = None):
        self.dyn = dyn or {}
        self.dmg_mul = self.dyn.get("dmg_mul", 1.0)
        self.budget = self.dyn.get("budget", 3)          # how far beyond reach a pressing / engaging unit closes in
        self.ebudget = self.dyn.get("ebudget", self.budget)  # same for units other than me
        self.spell_cut = self.dyn.get("spell_cut", 0)    # spells only on targets within reach - cut
        self.join = self.dyn.get("join")                 # (R, k): units first farther than R from every opponent act from round k

    # ---- primitives (fight.cpp) ----
    def kill(self, s, i):
        v = s.u[i]
        if not v.alive:
            return
        v.alive = False
        v.hp = 0
        if v.partner >= 0:
            self.kill(s, v.partner)

    def deal(self, s, src, dst, dmg):
        v = s.u[dst]
        dmg *= self.dmg_mul
        if not v.alive or dmg <= 0:
            return
        if v.shield > 0:
            a = min(v.shield, dmg)
            v.shield -= a
            dmg -= a
        v.hp -= dmg
        v.hit_now = True
        if v.type == REN and s.u[src].alive:
            a = s.u[src]
            a.hp -= 0.2 * v.foc
            if a.hp <= 0:
                self.kill(s, src)
        if v.hp <= 0:
            self.kill(s, dst)

    def stun(self, s, t):
        if s.u[t].alive and s.u[t].type != MARCELLA:
            s.u[t].stunned = True

    def basic(self, s, i, t):
        st = s.u[i].str
        self.deal(s, i, t, st)
        if s.u[i].type == VARG:
            foe = 1 - s.u[i].team
            for j in s.side[foe]:
                if j != t and s.u[j].alive and s.d[t][j] <= 1:
                    self.deal(s, i, j, st)

    def cast(self, s, i, k, t):
        u = s.u[i]
        c = u.kit[k]
        u.cd[k] = 8
        dmg = c.mod * u.foc
        if c.kind == s.kits.AOE:
            r = int(c.radius)
            foe = 1 - u.team
            for j in s.side[foe]:
                if not s.u[j].alive or s.d[t][j] > r:
                    continue
                self.deal(s, i, j, dmg)
                if c.stun:
                    self.stun(s, j)
        else:
            self.deal(s, i, t, dmg)
            if c.stun:
                self.stun(s, t)

    def best_spell(self, u, dd, allow_excl):
        best, bv = -1, 0.0
        for k in range(2):
            if u.reach[k] < 0 or u.cd[k] > 0 or dd > u.reach[k] - self.spell_cut:
                continue
            c = u.kit[k]
            if c.excl and not allow_excl:
                continue
            v = c.mod * u.foc + (50.0 if c.stun else 0.0)
            if v > bv or best < 0:
                bv, best = v, k
        return best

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
                d[i][j] = d[j][i] = dj - 1

    @staticmethod
    def step_away(s, i):
        foe = 1 - s.u[i].team
        d = s.d
        for j in s.side[foe]:
            if d[i][j] <= 8:
                d[i][j] = d[j][i] = d[i][j] + 1

    @staticmethod
    def tick(u):
        if u.cd[0] > 0:
            u.cd[0] -= 1
        if u.cd[1] > 0:
            u.cd[1] -= 1

    def act(self, s, i, plan):
        u = s.u[i]
        if not u.alive or not u.acts:
            return
        if u.stunned:
            u.stunned = False
            self.tick(u)
            return
        foe = 1 - u.team
        budget = 0 if plan == HOLD else (self.budget if i == 0 else self.ebudget)
        rch = u.range
        for k in range(2):
            if u.reach[k] > rch and u.cd[k] <= 0:
                rch = u.reach[k]
        best = weak = -1
        nearest = 99
        bs = 0.0
        d = s.d[i]
        for j in s.side[foe]:
            o = s.u[j]
            if not o.alive:
                continue
            dd = d[j]
            if dd < nearest:
                nearest = dd
            if dd <= u.range and (weak < 0 or o.hp < s.u[weak].hp):
                weak = j
            gap = dd - rch
            if gap > budget:
                continue
            sc = o.value / (max(50.0, o.hp) * (1.0 + 0.35 * (gap if gap > 0 else 0)))
            if sc > bs:
                bs, best = sc, j
        if nearest == 99:
            self.tick(u)
            return
        cast_done = False
        if u.k_heal >= 0 and u.cd[u.k_heal] <= 0:
            c = u.kit[u.k_heal]
            amount = c.mod * u.foc
            h = -1
            miss = amount * 0.5
            for j in s.side[u.team]:
                a = s.u[j]
                if j != i and a.alive and d[j] <= int(c.range) and a.max_hp - a.hp > miss:
                    miss, h = a.max_hp - a.hp, j
            if h >= 0:
                s.u[h].hp = min(s.u[h].max_hp, s.u[h].hp + amount)
                u.cd[u.k_heal] = 8
                cast_done = True
        if not cast_done and u.k_shield >= 0 and u.cd[u.k_shield] <= 0 and nearest <= 2 and u.hp < 0.9 * u.max_hp:
            u.shield = u.kit[u.k_shield].mod * u.foc
            u.cd[u.k_shield] = 8
            cast_done = True
        if plan == RETREAT:
            if u.melee and weak >= 0:
                self.basic(s, i, weak)
            if not cast_done and u.k_dash >= 0 and u.cd[u.k_dash] <= 0 and nearest <= 2:
                self.step_away(s, i)
                self.step_away(s, i)
                u.cd[u.k_dash] = 8
            if nearest <= 4:
                self.step_away(s, i)
            self.tick(u)
            return
        if best < 0:
            if weak >= 0:
                self.basic(s, i, weak)
            self.tick(u)
            return
        t = best
        dd = s.d[i][t]
        sk = -1 if cast_done else self.best_spell(u, dd, True)
        moved = False
        if sk >= 0 and u.kit[sk].excl:
            self.cast(s, i, sk, t)
            cast_done = True
        elif plan == ENGAGE and dd > u.range:
            if not cast_done and u.melee and dd >= 3 and u.k_dash >= 0 and u.cd[u.k_dash] <= 0:
                self.step_toward(s, i, t)
                self.step_toward(s, i, t)
                u.cd[u.k_dash] = 8
                cast_done = True
            self.step_toward(s, i, t)
            moved = True
            dd = s.d[i][t]
        if s.u[t].alive and dd <= u.range:
            bt = t
        elif not moved and weak >= 0 and s.u[weak].alive:
            bt = weak
        else:
            bt = -1
        attacked = False
        if bt >= 0 and (u.melee or not moved):
            self.basic(s, i, bt)
            attacked = True
        if not cast_done and s.u[t].alive:
            k2 = self.best_spell(u, s.d[i][t], not moved)
            if k2 >= 0:
                self.cast(s, i, k2, t)
            elif attacked and u.k_reset >= 0 and u.cd[u.k_reset] <= 0 and s.u[bt].alive:
                self.basic(s, i, bt)
                u.cd[u.k_reset] = 8
        self.tick(u)

    # ---- policies ----
    def plan_of(self, s, i, plan):
        if i == 0:
            return plan
        u = s.u[i]
        dyn = self.dyn
        if u.team == 1 and dyn.get("enemy") in ("model1", "model2"):
            return opp_plan(s, i, 1 if dyn["enemy"] == "model1" else 2)
        if u.team == 0 and dyn.get("ally") == "model":
            return ally_plan(s, i)
        if u.hp < 0.35 * u.max_hp:
            return RETREAT
        if u.team == 0:
            return HOLD
        if dyn.get("enemy") == "hold":
            return HOLD
        return ENGAGE if s.press else HOLD

    def play(self, s, plan, rounds=3):
        no, nt = len(s.side[0]), len(s.side[1])
        m = max(no, nt)
        er = self.dyn.get("engage_r")
        start = [0] * s.n
        for i, u in enumerate(s.u):
            if i == 0:
                continue
            foe = 1 - u.team
            nr = min((s.d[i][j] for j in s.side[foe]), default=99)
            if er is not None and nr > er:
                u.idle = True
            if self.join and nr > self.join[0]:
                start[i] = self.join[1]
        for r in range(rounds):
            for i, u in enumerate(s.u):
                if start[i] and r >= start[i]:
                    u.idle = False
                elif start[i]:
                    u.idle = True
            us_first = (r & 1) == 0
            for k in range(m):
                if us_first:
                    a = s.side[0][k] if k < no else -1
                    b = s.side[1][k] if k < nt else -1
                else:
                    a = s.side[1][k] if k < nt else -1
                    b = s.side[0][k] if k < no else -1
                for x in (a, b):
                    if x >= 0 and not s.u[x].idle:
                        self.act(s, x, self.plan_of(s, x, plan))
            for u in s.u:
                u.hit, u.hit_now = u.hit_now, False

    def tail(self, s):
        hp, dps, val = [0.0, 0.0], [0.0, 0.0], [0.0, 0.0]
        for i, u in enumerate(s.u):
            if not u.alive:
                continue
            foe = 1 - u.team
            if not any(s.u[j].alive and s.d[i][j] <= 4 for j in s.side[foe]):
                continue
            hp[u.team] += u.hp
            dps[u.team] += dpt(u)
            val[u.team] += u.value
        if hp[0] <= 0 or hp[1] <= 0:
            return 0.0
        a, b = hp[0] * dps[0], hp[1] * dps[1]
        if a >= b:
            return val[1] - (1.0 - (1.0 - b / a) ** 0.5) * val[0]
        return (1.0 - (1.0 - a / b) ** 0.5) * val[1] - val[0]

    def score(self, s0, s):
        v = 0.5 * self.tail(s)
        for a, o in zip(s.u, s0.u):
            if not a.alive:
                v += o.value if a.team == 1 else -o.value
            else:
                v += (1 if a.team == 1 else -1) * 0.5 * (o.hp - a.hp) / o.max_hp
        return v

    def run(self, s0, plan):
        s = s0.copy()
        self.play(s, plan)
        return s, self.score(s0, s)


def opp_plan(s, i, model):
    u = s.u[i]
    hf = u.hp / u.max_hp
    nearest = 99
    own = foe = own8 = foe8 = 0.0
    for j, o in enumerate(s.u):
        if not o.alive:
            continue
        dd = 0 if j == i else s.d[i][j]
        st = o.hp * dpt(o)
        if o.team == u.team:
            if dd <= 5: own += st
            if dd <= 8: own8 += st
        else:
            nearest = min(nearest, dd)
            if dd <= 5: foe += st
            if dd <= 8: foe8 += st
    if model == 2:
        ra = own8 / foe8 if foe8 > 0 else 4.0
        if ra <= 0.849:
            if not u.hit: return RETREAT
            if hf <= 0.395: return HOLD if hf <= 0.084 else RETREAT
            return HOLD if nearest <= 1 else RETREAT
        if hf <= 0.295: return RETREAT
        return HOLD if u.hit else ENGAGE
    ratio = own / foe if foe > 0 else 4.0
    if ratio <= 1.14:
        if nearest <= 1: return HOLD
        if hf <= 0.45: return RETREAT
        return RETREAT if u.melee else HOLD
    if hf <= 0.275: return RETREAT
    if hf <= 0.4 or nearest <= 1: return HOLD
    return ENGAGE if u.melee else HOLD


def ally_plan(s, i):
    u = s.u[i]
    nearest, foes5 = 99, 0
    own8 = foe8 = 0.0
    for j, o in enumerate(s.u):
        if not o.alive: continue
        dd = 0 if j == i else s.d[i][j]
        if dd > 8: continue
        st = o.hp * dpt(o)
        if o.team == u.team: own8 += st
        else:
            foe8 += st
            nearest = min(nearest, dd)
            if dd <= 5: foes5 += 1
    ra = own8 / foe8 if foe8 > 0 else 4.0
    if ra <= 1.132: return HOLD if foes5 >= 2 and u.hit else RETREAT
    if u.hp <= 0.309 * u.max_hp: return RETREAT
    return HOLD if nearest <= 1 else ENGAGE


class OracleSim(Sim):
    """Diagnostic: every body holds (hits what is in reach) on the actual positions after each round's moves
    (pos[i] = [(x, y, alive) at rounds r..r+3] or None): the damage model alone, without the movement model."""

    def play_oracle(self, s, pos):
        no, nt = len(s.side[0]), len(s.side[1])
        m = max(no, nt)
        for r in range(3):
            for i in range(s.n):
                for j in range(s.n):
                    pi, pj = pos[i], pos[j]
                    if pi is None or pj is None:
                        continue
                    a, b = pi[r + 1], pj[r + 1]
                    s.d[i][j] = min(max(abs(a[0] - b[0]), abs(a[1] - b[1])), 99)
            us_first = (r & 1) == 0
            for k in range(m):
                if us_first:
                    a = s.side[0][k] if k < no else -1
                    b = s.side[1][k] if k < nt else -1
                else:
                    a = s.side[1][k] if k < nt else -1
                    b = s.side[0][k] if k < no else -1
                for x in (a, b):
                    if x >= 0:
                        self.act(s, x, HOLD)


# Named dynamics (sim_calib.py eval <names>); 'D' = the fitted set (8q).
VARIANTS = {
    'base': {},
    'oracle': {'oracle': True},
    'ehold': {'enemy': 'hold'},
    'em1': {'enemy': 'model1'},
    'em2': {'enemy': 'model2'},
    'amod': {'ally': 'model'},
    'er3': {'engage_r': 3},
    'er4': {'engage_r': 4},
    'er5': {'engage_r': 5},
    'eb1': {'ebudget': 1},
    'sc1': {'spell_cut': 1},
    'sc2': {'spell_cut': 2},
    'j4': {'join': (4, 2)},
    'D': {'engage_r': 4, 'ebudget': 1, 'spell_cut': 1},
    'D_b1': {'engage_r': 4, 'budget': 1, 'ebudget': 1, 'spell_cut': 1},
    'D_em1': {'engage_r': 4, 'ebudget': 1, 'spell_cut': 1, 'enemy': 'model1'},
    'D_em2': {'engage_r': 4, 'ebudget': 1, 'spell_cut': 1, 'enemy': 'model2'},
}
