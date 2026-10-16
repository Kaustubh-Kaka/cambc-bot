#!/usr/bin/env python3
"""Generate near-copies of every pool map (tools/map_variants.js: symmetric bush/wall edits away from
camps, altars and spawns, verified by the engine) into maps_var/<map>/<map>-vNN.map26a.

Variants keep camps, altars, spawns and size, so the bot's map id (map_table) still matches them.
They are deterministic from --seed, so maps_var/ is gitignored and regenerated on demand.

  python3 tools/map_variants.py [--n 20] [--seed 1] [--edits 4] [--maps packs corners]
"""
from __future__ import annotations

import argparse
import json
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import replay_stats  # noqa: E402  (engine wasm fetch/cache)

ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / "maps_var"


def variants(map_name: str, n: int) -> list[Path]:
    """Existing variant files of a map (first n)."""
    return sorted((OUT / map_name).glob(f"{map_name}-v*.map26a"))[:n]


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--n", type=int, default=20)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--edits", type=int, default=4)
    ap.add_argument("--maps", nargs="*")
    a = ap.parse_args()
    wasm = replay_stats.engine_wasm()
    maps = a.maps or sorted(p.stem for p in (ROOT / "maps").glob("*.map26a"))

    def gen(m: str) -> tuple[str, list[dict]]:
        r = subprocess.run(["node", str(ROOT / "tools" / "map_variants.js"), str(wasm), str(ROOT / "maps" / f"{m}.map26a"),
                            str(OUT / m), "--n", str(a.n), "--seed", str(a.seed), "--edits", str(a.edits)],
                           capture_output=True, text=True, check=True)
        if r.stderr.strip():
            print(r.stderr.strip(), file=sys.stderr)
        return m, [json.loads(ln) for ln in r.stdout.splitlines() if ln.strip()]

    with ThreadPoolExecutor(max_workers=8) as pool:
        res = dict(pool.map(gen, maps))
    for m, vs in res.items():
        print(f"{m:<10} {len(vs)} variants, {sum(len(v['edits']) for v in vs) / max(len(vs), 1):.1f} edits each")
    idx = OUT / "index.json"  # merge: a --maps run must not drop the other maps' entries
    old = json.loads(idx.read_text()) if idx.exists() else {}
    idx.write_text(json.dumps({**old, **res}, indent=1))


if __name__ == "__main__":
    main()
