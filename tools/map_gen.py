#!/usr/bin/env python3
"""Unseen-map test sets for map-agnostic bots: random new maps from the engine's MapBuilder (tools/map_gen.js:
sizes 30-100, all three symmetries, team sizes 3-5, random spawns, altars, camp groups incl. monoliths, terrain),
written as maps_var/<name>/<name>-vNN.map26a so every variant-based tool takes them (`--maps <name> --variants a-b`).

  python3 tools/map_gen.py [--name gen] [--n 60] [--seed 1]      # development set
  python3 tools/map_gen.py --name genc --n 40 --seed 3 --dense     # development set with corridors and water
  python3 tools/map_gen.py --name genb --n 40 --seed 2             # held-out set: judge only, never tune on it
  python3 tools/map_gen.py --name gend --n 40 --seed 4 --dense     # held-out dense set
"""
import argparse
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import replay_stats  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent

ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument("--name", default="gen")
ap.add_argument("--n", type=int, default=60)
ap.add_argument("--seed", type=int, default=1)
ap.add_argument("--dense", action="store_true", help="obstacles scale with the area (walls, water, bushes)")
a = ap.parse_args()
out = ROOT / "maps_var" / a.name
out.mkdir(parents=True, exist_ok=True)
for f in out.glob("*.map26a"):
    f.unlink()
r = subprocess.run(["node", str(ROOT / "tools" / "map_gen.js"), str(replay_stats.engine_wasm()), str(out), "--n", str(a.n),
                    "--seed", str(a.seed), "--prefix", a.name] + (["--dense"] if a.dense else []), capture_output=True, text=True)
(out / "maps.jsonl").write_text(r.stdout)
print(f"{len(r.stdout.splitlines())} maps -> {out}" + (f"\n{r.stderr.strip()}" if r.stderr.strip() else ""))
