#!/usr/bin/env python3
"""Generate replica opponents (bots/opp-rep-*) of the team archetypes that beat us on the platform.

Each replica is a copy of a source bot (default bots/main-bot: v8 code with every feature flag)
with its own deck, shard build and parameters, and without the per-map table. The archetypes come
from tools/replay_units.py on the 60 platform matches (STRATEGY 7l); the evidence is in each spec.
A fourth archetype (small-bag farmers: stellar+ryth+cassi&issac) was tried and dropped: main-v8 beat
it 18/18, so it adds nothing to the pool. A big-bag Monster/Power farmer (BigHero6's deck/build/bags,
2026-10-16) also lost 6/34 to v10: platform farmers' speed is in their logic, not their parameters.

  python3 tools/make_replicas.py                 # (re)generate all replicas
  python3 tools/make_replicas.py --only tank     # one of them
  python3 tools/make_replicas.py --list
  python3 tools/make_replicas.py --src bots/main-v12/src --prefix rep2   # stronger generation: opp-rep2-* (pool v4)

Replicas are evaluation opponents: once generated they stay fixed (they are committed), so pool
scores stay comparable. Regenerating one changes it; bump its name (opp-rep-tank2) instead when the
archetype is refreshed from new platform data.
"""
from __future__ import annotations

import argparse
import re
import shutil
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

SPECS = {
    # varg+ryth+ren (+tavi/prism/willow), Durability-on-health first, locks 2-4, bags ~50,
    # 20-45% of the time in our half. 9 platform wins over us.
    "tank": dict(
        deck=["varg", "ryth", "ren", "tavi", "prism"],
        build=["durability_shard_of_health", "power_shard_of_health", "jungle_shard_of_strength"],
        params=dict(bag_cap=48, bank_detour=6, place_locks=1, fight_ratio=0.6, join_radius=5, join_ratio=0.9,
                    hunt_bag=30, hunt_radius=6, disengage_ratio=0.4)),
    # varg+tavi+ryth+vendetta(+ren), Power-on-health first, wards moved every round, bags 45-105,
    # no locks. 7 wins.
    "ward": dict(
        deck=["varg", "tavi", "ryth", "vendetta", "ren"],
        build=["power_shard_of_health", "power_shard_of_strength", "durability_shard_of_health"],
        params=dict(bag_cap=60, bank_detour=4, place_locks=0, ward_mode=1, ward_every=1, hunt_bag=25,
                    hunt_radius=6, join_radius=5, join_ratio=0.9, fight_ratio=0.6)),
    # C&I groups that move together (Rogue Lock Pickers, Magyar modszer: 2026-10-16/17 v12 losses on collision,
    # pilgrimage, rows, lanes): cohesion 0.55-0.76 vs our 0.3, one more body than us, Ren/Vendetta kill carriers.
    # Needs v13+ source code (squad, fight_local).
    "pack": dict(
        deck=["cassi_and_issac", "ren", "vendetta", "stellar", "varg"],
        build=["jungle_shard_of_strength", "monster_shard_of_strength", "power_shard_of_strength"],
        params=dict(squad=1, squad_join=1, squad_radius=7, join_radius=6, join_ratio=0.8, fight_local=0.8,
                    hunt_bag=15, hunt_radius=6, bag_cap=40)),
    # ryth+vendetta+stellar+willow(+ren): 18-31 kills a game, 40-55% of the time in our half, bags 58-72.
    "gank": dict(
        deck=["ryth", "vendetta", "stellar", "willow", "ren"],
        build=["jungle_shard_of_health", "monster_shard_of_strength", "power_shard_of_strength"],
        params=dict(bag_cap=60, bank_detour=6, place_locks=1, hunt_bag=10, hunt_radius=8, hunt_hp=0.4,
                    hunt_share=0.45, join_radius=6, join_ratio=0.8, fight_ratio=0.5, flee_frac=0.35)),
}

BUILD_RE = re.compile(r"(    // 9:.*?\n)(.*?)(\n\}\};)", re.S)


def generate(name: str, spec: dict, src: Path, prefix: str = "rep") -> Path:
    dst = ROOT / "bots" / f"opp-{prefix}-{name}"
    if dst.exists():
        shutil.rmtree(dst)
    (dst / "src").mkdir(parents=True)
    for f in src.iterdir():
        if f.suffix in (".cpp", ".hpp") and f.name not in ("map_table_gen.hpp", "params_gen.hpp", "deck_gen.hpp",
                                                           "deck3_gen.hpp"):
            shutil.copy2(f, dst / "src" / f.name)
    for f in (".gitignore", ".clangd", "compile_commands.json"):
        if (src.parent / f).exists():
            shutil.copy2(src.parent / f, dst / f)
    # The replica's build replaces build 9 in its own config.hpp.
    cfg = (dst / "src" / "config.hpp").read_text()
    items = ", ".join(f"cambc::item_type::{b}" for b in spec["build"])
    cfg, n = BUILD_RE.subn(lambda m: f"    // 9: replica build: {' -> '.join(spec['build'])}\n    {{{items}}},{m.group(3)}",
                           cfg)
    if n != 1:
        raise SystemExit("config.hpp: build 9 block not found")
    (dst / "src" / "config.hpp").write_text(cfg)
    deck = ", ".join(f"cambc::champion_draft::{c}" for c in spec["deck"])
    (dst / "src" / "deck_gen.hpp").write_text(
        f"#pragma once\n// Replica opponent '{name}' (tools/make_replicas.py).\n"
        f"inline constexpr std::array deck{{{deck}}};\n")
    # Start from the source's generated params (v8's), then the replica's overrides.
    base = (src / "params_gen.hpp").read_text() if (src / "params_gen.hpp").exists() else ""
    # build_force (v11+) would override the replica's build: drop it with build_variant.
    stmts = [st.strip() + ";" for ln in base.splitlines() for st in ln.split(";") if st.strip().startswith("p.")]
    lines = [st for st in stmts if not st.startswith(("p.build_variant", "p.build_force"))]
    over = {k: v for k, v in spec["params"].items()}
    lines = [ln for ln in lines if ln.strip()[2:].split(" ")[0] not in over]
    for k, v in over.items():
        lines.append(f"    p.{k} = {v}{'f' if isinstance(v, float) else ''};")
    lines.append("    p.build_variant = 9;")
    (dst / "src" / "params_gen.hpp").write_text(
        "#pragma once\n// Generated by tools/make_replicas.py. Overrides cfg::Params defaults.\n"
        "inline constexpr Params P = [] {\n    Params p;\n" + "\n".join("    " + ln.strip() for ln in lines)
        + "\n    return p;\n}();\n")
    return dst


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--src", default="bots/main-bot/src")
    ap.add_argument("--only", nargs="*", choices=sorted(SPECS))
    ap.add_argument("--list", action="store_true")
    ap.add_argument("--prefix", default="rep", help="opp-<prefix>-<name>: a new generation without touching pool v3's")
    args = ap.parse_args()
    if args.list:
        for k, s in SPECS.items():
            print(f"opp-rep-{k:<6} {'+'.join(s['deck']):<36} {' > '.join(s['build'])}  {s['params']}")
        return
    for name in args.only or SPECS:
        print("wrote", generate(name, SPECS[name], ROOT / args.src, args.prefix).relative_to(ROOT))


if __name__ == "__main__":
    main()
