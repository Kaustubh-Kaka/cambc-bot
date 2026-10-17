#!/usr/bin/env python3
"""Keep the local pool hard: candidate opponents, ranked by how well the live bot does against them; the hardest
ones become the next pool set (tools/pools.json, read by pool_eval.py: `--set latest` or a name).

Candidates:
  - larp's Forge versions (larp/cambc/bots/forge*, read-only: copied to bots/opp-<name>, never edited there);
  - Forge-code archetype replicas (bots/opp-fx-<name>): a frozen hybrid with a platform team's lineup and build
    (SPECS; no per-map table, no caster draft);
  - every frozen bot: bots/hybrid-v*, and main-v22 (the best of the old line).

  python3 tools/make_pool.py candidates [--src bots/hybrid-v23]       # (re)create the copies and replicas
  python3 tools/make_pool.py rank --bot hybrid-v23 [--keep 9] [--shard i/n | --report]
      # plays --bot vs every candidate (17 maps x 2 sides), prints its score per opponent, and with --write appends a
      # new set to tools/pools.json: the --keep opponents it scores lowest against, skipping any it beats in at least
      # --saturated of 34 games. The live bot's own frozen copy is always in the set (every candidate must beat it).

Continuous use: after freezing a new hybrid-vN, run `candidates` (a refreshed --src gives fresher replicas under a new
--prefix) and `rank --bot hybrid-vN --write`; judge candidates with `pool_eval.py <cand> hybrid-vN --paired --set latest`.
Games are cached per (bot, opponent, map, side) in matches/pool/<bot>/, so re-ranking replays only new opponents.
"""
from __future__ import annotations

import argparse
import json
import re
import shutil
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness  # noqa: E402

ROOT = harness.ROOT
POOLS_FILE = ROOT / "tools" / "pools.json"
LARP = ROOT / "larp" / "cambc" / "bots"

# Platform archetypes (STRATEGY 8a/8h, larp ladder notes), as lineups for 3/4/5 picks + a build plan (family*10+stat).
SPECS = {
    # top teams: C&I + Stellar with Varg/Ren, Health emblem by r100-250 then Power
    "meta": dict(picks=["cassi_and_issac", "stellar", "varg", "ren", "ryth"], plan=[40, 62, 22]),
    # varg+ryth+ren (+tavi/prism), durability health first (pool v3/v4 'tank' replicas)
    "tank": dict(picks=["varg", "ryth", "ren", "tavi", "prism"], plan=[22, 12, 40]),
    # Mite: five spell casters everywhere
    "caster": dict(picks=["stellar", "prism", "cassi_and_issac", "tavi", "ryth"], plan=[40, 62, 22]),
    # gankers: ryth+vendetta+stellar+willow(+ren), jungle health, monster
    "gank": dict(picks=["ryth", "vendetta", "stellar", "willow", "ren"], plan=[42, 0, 10]),
}


def copy_bot(src: Path, name: str) -> Path:
    dst = ROOT / "bots" / name
    if dst.exists():
        shutil.rmtree(dst)
    shutil.copytree(src, dst / "src")
    return dst


def replica(src: Path, name: str, spec: dict) -> Path:
    dst = copy_bot(src, name)
    cfg = dst / "src" / "config.h"
    s = cfg.read_text()
    plan = ", ".join(str(c) for c in (spec["plan"] + [-1] * 6)[:6])
    s, n1 = re.subn(r"constexpr int kMeleePlan\[6\] = \{[^}]*\};", f"constexpr int kMeleePlan[6] = {{ {plan} }};", s)
    s, n2 = re.subn(r"constexpr int kCasterPlan\[6\] = \{[^}]*\};", f"constexpr int kCasterPlan[6] = {{ {plan} }};", s)
    s, n3 = re.subn(r"inline constexpr MapRule kMapRules\[\] = \{.*?\n\};",
                    "inline constexpr MapRule kMapRules[] = {\n    { 0u, { kKeepPlan }, -1 },  // replica: no per-map rules\n};",
                    s, flags=re.S)
    s, n4 = re.subn(r"constexpr bool kKiteDraft = true;", "constexpr bool kKiteDraft = false;", s)
    # forge52 bases: its own plan switches would override the replica's build
    s = re.sub(r"constexpr int kBuildPlan = \d+;", "constexpr int kBuildPlan = 0;", s)
    s = re.sub(r"constexpr bool kCassiHealthFirst = true;", "constexpr bool kCassiHealthFirst = false;", s)
    if (n1, n2, n3, n4) != (1, 1, 1, 1):
        raise SystemExit(f"{name}: config.h patterns not found ({n1}, {n2}, {n3}, {n4})")
    cfg.write_text(s)
    dr = dst / "src" / "draft.cpp"
    d = dr.read_text()
    picks = ", ".join(f"D::{c}" for c in spec["picks"])
    anchor = "    // Fallbacks in case the roster or size is unusual.\n"  # Forge 4.6 and forge52 drafts both have it
    if d.count(anchor) != 1:
        raise SystemExit(f"{name}: draft.cpp anchor not found")
    lineup = (f"    plan = {{ {picks} }};  // replica lineup (tools/make_pool.py)\n"
              "    plan.resize(std::min<std::size_t>(plan.size(), std::max<std::uint32_t>(n, 1)));\n")
    dr.write_text(d.replace(anchor, lineup + anchor))
    return dst


def candidates_list() -> list[str]:
    bots = ROOT / "bots"
    out = sorted(p.name for p in bots.glob("opp-forge*") if (p / "src").is_dir())
    out += sorted(p.name for p in bots.glob("opp-larp*") if (p / "src").is_dir())  # larp dev builds (larp/)
    out += sorted(p.name for p in bots.glob("opp-fx*-*") if (p / "src").is_dir())
    out += sorted((p.name for p in bots.glob("hybrid-v*") if (p / "src").is_dir()), key=lambda n: int(n.rsplit("v", 1)[1]))
    out += [n for n in ("main-v22",) if (bots / n / "src").is_dir()]
    return out


def cmd_candidates(args) -> None:
    for p in sorted(LARP.glob("forge*")):
        if (p / "src").is_dir() and p.name != "forge46":  # forge46 = bots/opp-forge46 (kept fixed)
            print("wrote", copy_bot(p / "src", f"opp-{p.name}").relative_to(ROOT))
    src = ROOT / args.src
    for name, spec in SPECS.items():
        print("wrote", replica(src, f"opp-{args.prefix}-{name}", spec).relative_to(ROOT))


def cmd_rank(args) -> None:
    import pool_eval
    opps = [o for o in candidates_list() if o != args.bot]
    print(f"{args.bot} vs {len(opps)} candidates: " + " ".join(opps))
    if not args.report:
        # pool_eval plays and caches the games (matches/pool/<bot>/<opp>-<map>-s<side>); one opponent list, one bot.
        sys.argv = ["pool_eval.py", args.bot, "--pool", *opps, "--shard", args.shard]
        pool_eval.main()
    maps = sorted(p.stem for p in (ROOT / "maps").glob("*.map26a"))
    score = {}
    for o in opps:
        w = n = 0
        for m in maps:
            for s in (0, 1):
                f = harness.find_stats(ROOT / "matches" / "pool" / args.bot / f"{o}-{m}-s{s}")
                if f is None:
                    continue
                st = harness.load_stats(f)
                n += 1
                w += {"teamA": 0, "teamB": 1}.get(st.get("outcome", "")) == s
        score[o] = (w, n)
    print(f"\n{'opponent':<22}{args.bot + ' wins':>16}")
    for o in sorted(opps, key=lambda o: score[o][0] / max(1, score[o][1])):
        print(f"{o:<22}{score[o][0]:>10}/{score[o][1]:<4}")
    full = [o for o in opps if score[o][1] == 2 * len(maps)]
    hard = [o for o in sorted(full, key=lambda o: score[o][0]) if score[o][0] < args.saturated]
    chosen = [args.bot] + hard[:args.keep - 1]
    print(f"\nnext set ({len(chosen)} opponents, {len(chosen) * 2 * len(maps)} games/bot): " + " ".join(chosen))
    if args.write:
        data = json.loads(POOLS_FILE.read_text()) if POOLS_FILE.exists() else {}
        name = f"auto{len([k for k in data if k.startswith('auto')]) + 1}"
        data[name] = {"opponents": chosen, "ranked_by": args.bot, "date": time.strftime("%Y-%m-%d"),
                      "scores": {o: f"{score[o][0]}/{score[o][1]}" for o in chosen if o in score}}
        data["latest"] = name
        POOLS_FILE.write_text(json.dumps(data, indent=1) + "\n")
        print(f"wrote set {name} -> {POOLS_FILE.relative_to(ROOT)} (pool_eval --set latest)")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    c = sub.add_parser("candidates")
    c.add_argument("--src", default="bots/hybrid-v23/src", help="frozen hybrid the replicas are made from")
    c.add_argument("--prefix", default="fx", help="opp-<prefix>-<archetype>; a new prefix = a new generation")
    r = sub.add_parser("rank")
    r.add_argument("--bot", required=True, help="the live bot's frozen copy (e.g. hybrid-v23)")
    r.add_argument("--keep", type=int, default=9)
    r.add_argument("--saturated", type=int, default=33, help="drop opponents the bot beats in at least this many of 34")
    r.add_argument("--shard", default="0/1")
    r.add_argument("--report", action="store_true")
    r.add_argument("--write", action="store_true", help="append the chosen set to tools/pools.json as the latest")
    args = ap.parse_args()
    {"candidates": cmd_candidates, "rank": cmd_rank}[args.cmd](args)


if __name__ == "__main__":
    main()
