#!/usr/bin/env python3
"""Thompson sampling over per-map variants ("arms"), judged by platform games: which variant each map should run next,
and which scrims to spend the quota on (30 groups per rolling hour) to tell the variants apart.

Why per map: a per-map change (port_hybrid OVERRIDES/--ovr, a seed-table entry) leaves every other map's games
identical (checked: hyb-c2 = v27 + corners:kCarryCapture=2 replays 32/32 solo games off corners exactly), and the
opponents are deterministic too, so one submission can carry several maps' experiments and the scrims only need the
maps that changed.

Model (Bayesian logistic regression, Laplace posterior): P(we win) = sigmoid(theta[map, arm] - strength[team] - matchup[team, map]).
  - root arms (a code base, e.g. "v27", on every map): theta ~ N(0, 2^2);
  - a child arm (a per-map change on top of a parent arm): theta = theta[parent] + delta, delta ~ N(prior, 1) (v28 corners moved ~1.2 logits), so its
    posterior is about the change itself and a new arm starts near its parent, not at a coin flip;
  - strength[team] ~ N(0.1 x (our rank - their rank), 1), the ladder cached in replays/ladder.json;
  - matchup[team, map] ~ N(0, 1): the same team on the same map shares it, so a paired A/B (same games before and after)
    informs delta through the flips, not through the raw win rate.
Each deterministic game counts once: per (team, map, arm, side) only the latest game, weighted 0.5^(age / half-life)
(opponents resubmit); games of a team from before its latest detected resubmission (`opp_changes`, written by
scrim_ab compare when their units diverge first) are dropped. Games come from replays/platform (ranked + scrims), versions mapped to arms by `assign`.

  python3 tools/scrim_bandit.py ladder                                   # refresh replays/ladder.json (1 request)
  python3 tools/scrim_bandit.py add corners cc2 --parent v27 --ovr corners:kCarryCapture=2 --note ".."
  python3 tools/scrim_bandit.py assign 28 corners=cc2 --from 27          # what each map ran in bot version 28 (kBotVersion = meta ver)
  python3 tools/scrim_bandit.py assign 27 --root v27                     # a new code base: every map runs root arm v27
  python3 tools/scrim_bandit.py posterior [--maps corners lanes]         # per arm: cells, wins, theta, P(best), P(delta > 0)
  python3 tools/scrim_bandit.py propose [--seed 1]                       # one Thompson draw: the arm per map + port flags
  python3 tools/scrim_bandit.py plan --maps corners lanes [--groups 8]   # scrim seed record for an A/B on those maps

A/B flow: plan -> `scrim_ab.py rerun <seed> --ver <live>` (baseline) -> submit -> `scrim_ab.py run <baseline record>
--ver <new>` -> `assign <new> ..` -> posterior. State (arms, version map) lives in search/bandit.json (git-tracked).
"""
from __future__ import annotations

import argparse
import collections
import datetime
import json
import math
import random
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import platform_pull as pp  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
STATE = ROOT / "search" / "bandit.json"
LADDER = ROOT / "replays" / "ladder.json"
OUR_NAME = "invisibleAgain"
ROOT_SD, CHILD_SD, TEAM_SD, MATCHUP_SD, RANK_SLOPE = 2.0, 1.0, 1.0, 1.0, 0.1


def load_state() -> dict:
    return json.loads(STATE.read_text()) if STATE.exists() else {"arms": {}, "versions": {}}


def save_state(s: dict) -> None:
    STATE.parent.mkdir(parents=True, exist_ok=True)
    STATE.write_text(json.dumps(s, indent=1, ensure_ascii=False) + "\n")


def maps() -> list[str]:
    return sorted(p.stem for p in (ROOT / "maps").glob("*.map26a"))


def arm_of(s: dict, ver, mp: str) -> str | None:
    v = s["versions"].get(str(ver))
    return None if v is None else v["maps"].get(mp, v["root"])


def chain(s: dict, mp: str, arm: str) -> list[str]:
    """arm, its parent, ..., the root arm."""
    out = [arm]
    while (p := s["arms"].get(mp, {}).get(out[-1], {}).get("parent")):
        out.append(p)
    return out


def ladder() -> tuple[dict[str, int], int]:
    if not LADDER.exists():
        raise SystemExit("no replays/ladder.json: run `scrim_bandit.py ladder` (1 request)")
    lad = json.loads(LADDER.read_text())
    rank = {t["name"]: t["rank"] for t in lad["teams"]}
    return rank, rank.get(OUR_NAME, 30)


def cmd_ladder(a) -> None:
    d = json.loads(pp.cli("ladder", "--json", "--limit", str(a.limit)))
    d["fetchedAt"] = datetime.datetime.now(datetime.timezone.utc).isoformat()
    LADDER.write_text(json.dumps(d, indent=1, ensure_ascii=False))
    us = next((t["rank"] for t in d["teams"] if t["name"] == OUR_NAME), None)
    print(f"{len(d['teams'])} teams -> {LADDER.relative_to(ROOT)}; we are rank {us}")


def observations(s: dict, half_life: float) -> list[dict]:
    """The latest game per (team, map, arm, side) of every version in the version map, vs ladder teams."""
    rank, _ = ladder()
    now = datetime.datetime.now(datetime.timezone.utc)
    cells = {}
    for p in pp.DIR.glob("*/meta.json"):
        m = json.loads(p.read_text())
        mp = m["map"].replace("_", "-")
        arm = arm_of(s, m.get("ver"), mp)
        if arm is None:
            continue
        us = next((t for t in m["teams"] if t["side"] == m.get("side")), None)
        them = next((t for t in m["teams"] if t["side"] != m.get("side")), None)
        if not us or not them or them["name"] not in rank or us.get("result") not in ("win", "loss"):
            continue
        if m["createdAt"] < s.get("opp_changes", {}).get(them["name"], ""):
            continue  # their bot changed since (scrim_ab compare): this game says nothing about the current one
        key = (them["name"], mp, arm, m["side"])
        if key not in cells or m["createdAt"] > cells[key]["at"]:
            cells[key] = {"team": them["name"], "map": mp, "arm": arm, "side": m["side"], "at": m["createdAt"],
                          "win": us["result"] == "win", "ver": m.get("ver"), "source": m.get("source")}
    for c in cells.values():
        age = (now - datetime.datetime.fromisoformat(c["at"].replace("Z", "+00:00"))).total_seconds() / 3600
        c["w"] = 0.5 ** (max(age, 0) / half_life)
    return list(cells.values())


class Model:
    """MAP fit + Laplace posterior of theta (root arms), delta (child arms) and team strengths."""

    def __init__(self, s: dict, obs: list[dict]):
        rank, our = ladder()
        self.s, self.obs = s, obs
        idx, mu, sd = {}, [], []
        for c in obs:  # every arm seen, with its chain
            for a in chain(s, c["map"], c["arm"]):
                idx.setdefault(("arm", c["map"], a), None)
        for mp, arms in s["arms"].items():
            for a in arms:
                for x in chain(s, mp, a):
                    idx.setdefault(("arm", mp, x), None)
        for k in list(idx):
            idx[k] = len(mu)
            info = s["arms"].get(k[1], {}).get(k[2], {})
            child = bool(info.get("parent"))
            mu.append(info.get("prior", 0.0) if child else 0.0)
            sd.append(CHILD_SD if child else ROOT_SD)
        for t in sorted({c["team"] for c in obs}):
            idx[("team", t)] = len(mu)
            mu.append(RANK_SLOPE * (our - rank[t]))
            sd.append(TEAM_SD)
        for t, mp in sorted({(c["team"], c["map"]) for c in obs}):
            idx[("matchup", t, mp)] = len(mu)
            mu.append(0.0)
            sd.append(MATCHUP_SD)
        self.idx, self.mu, self.prec = idx, np.array(mu), 1.0 / np.array(sd) ** 2
        X = np.zeros((len(obs), len(mu)))
        for i, c in enumerate(obs):
            for a in chain(s, c["map"], c["arm"]):
                X[i, idx[("arm", c["map"], a)]] = 1.0
            X[i, idx[("team", c["team"])]] = -1.0
            X[i, idx[("matchup", c["team"], c["map"])]] = -1.0
        self.X = X
        self.y = np.array([float(c["win"]) for c in obs])
        self.w = np.array([c["w"] for c in obs])
        self.fit()

    def fit(self) -> None:
        x = self.mu.copy()
        for _ in range(50):
            p = 1 / (1 + np.exp(-(self.X @ x)))
            g = self.X.T @ (self.w * (self.y - p)) - self.prec * (x - self.mu)
            H = (self.X.T * (self.w * p * (1 - p))) @ self.X + np.diag(self.prec)
            step = np.linalg.solve(H, g)
            x += step
            if np.abs(step).max() < 1e-8:
                break
        p = 1 / (1 + np.exp(-(self.X @ x)))
        H = (self.X.T * (self.w * p * (1 - p))) @ self.X + np.diag(self.prec)
        self.x, self.cov = x, np.linalg.inv(H)
        self.L = np.linalg.cholesky(self.cov + 1e-12 * np.eye(len(x)))

    def draws(self, n: int, rng: np.random.Generator) -> np.ndarray:
        return self.x + rng.standard_normal((n, len(self.x))) @ self.L.T

    def theta(self, v: np.ndarray, mp: str, arm: str):
        """theta of an arm (sum along its chain) for one parameter vector or a matrix of draws."""
        return sum(v[..., self.idx[("arm", mp, a)]] for a in chain(self.s, mp, arm))

    def strength(self, team: str, mp: str | None = None) -> float:
        rank, our = ladder()
        k = ("team", team)
        s = float(self.x[self.idx[k]]) if k in self.idx else RANK_SLOPE * (our - rank.get(team, our))
        return s + (float(self.x[self.idx[("matchup", team, mp)]]) if ("matchup", team, mp) in self.idx else 0.0)


def map_arms(s: dict, model: Model, mp: str) -> list[str]:
    return sorted({k[2] for k in model.idx if k[0] == "arm" and k[1] == mp})


def live_version(s: dict) -> str:
    return max(s["versions"], key=int)


def cmd_add(a) -> None:
    s = load_state()
    arms = s["arms"].setdefault(a.map, {})
    if a.parent:
        arms.setdefault(a.parent, {"parent": None})
    arms[a.arm] = {"parent": a.parent, "ovr": a.ovr, "seeds": a.seeds, "prior": a.prior, "note": a.note}
    save_state(s)
    print(f"{a.map}: arm {a.arm} (parent {a.parent}) added")


def cmd_assign(a) -> None:
    s = load_state()
    if a.root:
        v = {"root": a.root, "maps": {}}
    elif a.base:
        v = json.loads(json.dumps(s["versions"][str(a.base)]))
    else:
        raise SystemExit("give --root (new code base) or --from (an earlier version)")
    for kv in a.pairs:
        mp, arm = kv.split("=", 1)
        if arm not in s["arms"].get(mp, {}):
            raise SystemExit(f"{mp}: no arm {arm} (add it first)")
        v["maps"][mp] = arm
    s["versions"][str(a.ver)] = v
    save_state(s)
    print(f"version {a.ver}: root {v['root']}, per-map arms {v['maps'] or '-'}")


def cmd_posterior(a) -> None:
    s = load_state()
    obs = observations(s, a.half_life)
    m = Model(s, obs)
    rng = np.random.default_rng(0)
    D = m.draws(4000, rng)
    live = live_version(s)
    n = collections.Counter((c["map"], c["arm"]) for c in obs)
    w = collections.Counter((c["map"], c["arm"]) for c in obs if c["win"])
    print(f"{len(obs)} cells (latest game per team/map/arm/side), {len({c['team'] for c in obs})} teams; live version {live}")
    print(f"{'map':<12}{'arm':<10}{'cells':>6}{'wins':>6}{'theta':>8}{'sd':>6}{'P(best)':>9}{'P(d>0)':>8}  live")
    for mp in a.maps or maps():
        arms = map_arms(s, m, mp)
        if not arms:
            continue
        th = np.stack([m.theta(D, mp, x) for x in arms], axis=1)
        best = collections.Counter(th.argmax(axis=1))
        for j, x in enumerate(arms):
            par = s["arms"].get(mp, {}).get(x, {}).get("parent")
            pd = f"{(th[:, j] > m.theta(D, mp, par)).mean():8.2f}" if par else " " * 8
            print(f"{mp:<12}{x:<10}{n[(mp, x)]:>6}{w[(mp, x)]:>6}{float(m.theta(m.x, mp, x)):>8.2f}{th[:, j].std():>6.2f}"
                  f"{best[j] / len(D):>9.2f}{pd}  {'*' if arm_of(s, live, mp) == x else ''}")


def port_flags(s: dict, mp: str, arm: str) -> tuple[list[str], list[str]]:
    ovr, seeds = [], []
    for x in reversed(chain(s, mp, arm)):
        info = s["arms"].get(mp, {}).get(x, {})
        ovr += info.get("ovr") or []
        seeds += info.get("seeds") or []
    return ovr, seeds


def cmd_propose(a) -> None:
    s = load_state()
    m = Model(s, observations(s, a.half_life))
    rng = np.random.default_rng(a.seed if a.seed is not None else random.randrange(1 << 30))
    v = m.draws(1, rng)[0]
    live = live_version(s)
    pick, changed, ovr, seeds = {}, [], [], []
    root = s["versions"][live]["root"]
    for mp in maps():  # only arms buildable on the live code base: its root arm and the changes on top of it
        arms = [x for x in map_arms(s, m, mp) if chain(s, mp, x)[-1] == root]
        if len(arms) < 2:
            continue
        pick[mp] = max(arms, key=lambda x: float(m.theta(v, mp, x)))
        if pick[mp] != arm_of(s, live, mp):
            changed.append(mp)
        o, sd = port_flags(s, mp, pick[mp])
        ovr += o
        seeds += sd
    print("Thompson draw: " + ", ".join(f"{mp}={x}" for mp, x in pick.items()))
    print(f"changed vs live version {live}: {changed or 'none (nothing to test: scrims would replay identically)'}")
    if changed:
        print(f"port_hybrid.py --ovr {' '.join(ovr)}" if ovr else "port_hybrid.py (no --ovr)")
        if seeds:
            print(f"seed-table entries (key:side:seed): {' '.join(seeds)}")
        print(f"then: scrim_bandit.py plan --maps {' '.join(changed)}")


def cmd_plan(a) -> None:
    """Teams at or above our rank whose games on the changed maps are the least certain (p(1 - p) under the live arm:
    a near-certain win or loss rarely flips), five maps each: the changed maps first, then one unchanged control map
    (shows an opponent's resubmission), then the most uncertain other maps."""
    s = load_state()
    m = Model(s, observations(s, a.half_life))
    rank, our = ladder()
    lad = {t["name"]: t for t in json.loads(LADDER.read_text())["teams"]}
    live = live_version(s)
    peers = [t for t, r in rank.items() if t != OUR_NAME and r <= our + a.rank_slack and t not in a.exclude]

    def p_win(team, mp):
        arm = arm_of(s, live, mp) or s["versions"][live]["root"]
        k = ("arm", mp, chain(s, mp, arm)[-1])
        th = float(m.theta(m.x, mp, arm)) if k in m.idx else 0.0
        return 1 / (1 + math.exp(-(th - m.strength(team, mp))))

    others = [mp for mp in maps() if mp not in a.maps]
    scored = []
    for t in peers:
        info = {mp: p_win(t, mp) * (1 - p_win(t, mp)) for mp in maps()}
        chosen = sorted(a.maps, key=lambda mp: -info[mp])[:5]
        rest = sorted(others, key=lambda mp: -info[mp])
        chosen += rest[:5 - len(chosen)]
        scored.append((sum(info[mp] for mp in a.maps), t, chosen))
    scored.sort(reverse=True)
    rec = {}
    for sc, t, chosen in scored[:a.groups]:
        rec[t] = {"teamId": lad[t]["teamId"], "rank": rank[t], "maps": ",".join(mp.replace("-", "_") for mp in chosen)}  # platform names
        print(f"#{rank[t]:<3} {t[:24]:<25} info {sc:5.2f}  " + ", ".join(f"{mp} {p_win(t, mp):.2f}" for mp in chosen))
    out = Path(a.out) if a.out else ROOT / "replays" / f"seed-bandit-{'-'.join(a.maps)}.json"
    out.write_text(json.dumps(rec, indent=1, ensure_ascii=False))
    rel = out.resolve().relative_to(ROOT) if out.resolve().is_relative_to(ROOT) else out
    print(f"{len(rec)} groups -> {rel}  (baseline: scrim_ab.py rerun {rel} --ver {live};"
          f" after submitting: scrim_ab.py run <that record> --ver <new>)")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("ladder")
    p.add_argument("--limit", type=int, default=100)
    p = sub.add_parser("add")
    p.add_argument("map")
    p.add_argument("arm")
    p.add_argument("--parent", required=True)
    p.add_argument("--ovr", nargs="*", default=[], help="port_hybrid --ovr strings map:kName=value")
    p.add_argument("--seeds", nargs="*", default=[], help="seed-table entries key:side:seed")
    p.add_argument("--prior", type=float, default=0.0, help="prior mean of the change (logit; local screens: small)")
    p.add_argument("--note", default="")
    p = sub.add_parser("assign")
    p.add_argument("ver", type=int)
    p.add_argument("pairs", nargs="*", help="map=arm")
    p.add_argument("--root")
    p.add_argument("--from", dest="base", type=int)
    for name in ("posterior", "propose", "plan"):
        p = sub.add_parser(name)
        p.add_argument("--half-life", type=float, default=24.0, help="hours")
        if name == "posterior":
            p.add_argument("--maps", nargs="*")
        if name == "propose":
            p.add_argument("--seed", type=int)
        if name == "plan":
            p.add_argument("--maps", nargs="+", required=True)
            p.add_argument("--groups", type=int, default=8)
            p.add_argument("--rank-slack", type=int, default=0, help="also teams up to this many ranks below us")
            p.add_argument("--exclude", nargs="*", default=[])
            p.add_argument("--out")
    a = ap.parse_args()
    {"ladder": cmd_ladder, "add": cmd_add, "assign": cmd_assign, "posterior": cmd_posterior, "propose": cmd_propose,
     "plan": cmd_plan}[a.cmd](a)


if __name__ == "__main__":
    main()
