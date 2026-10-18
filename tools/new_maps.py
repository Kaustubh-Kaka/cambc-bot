#!/usr/bin/env python3
"""New maps in the pool: find maps in maps/ the tools do not know yet, read each one's map id (harness.MAP_IDS) and
hybrid layout key (port_hybrid.MAP_KEYS, the key the bot's map tables use) from a 3-round game, and print or write
the table entries. Then optionally generate the map variants (needs node).

  ./cambc maps pull                                   # first: refresh maps/ with the platform's pool
  python3 tools/new_maps.py                           # list unknown maps with their id and key
  python3 tools/new_maps.py --write [--variants]      # add them to harness.MAP_IDS / port_hybrid.MAP_KEYS (+ maps_var/)

An unknown map is played by the hybrid with the default rules (no seed, map rule or per-map switch fires), so the
bot works on it as is; the tables only matter for map-specific experiments and for naming platform games.
"""
from __future__ import annotations

import argparse
import re
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness  # noqa: E402
import port_hybrid  # noqa: E402

ROOT = harness.ROOT


def read_ids(bot: str, map_name: str) -> tuple[int, str] | None:
    """(map id, layout key) from the bot's `mapid` telemetry line in a short game against opp-idle."""
    with tempfile.TemporaryDirectory() as tmp:
        cmd = [str(harness.CAMBC), "run", bot, "opp-idle", "--map", map_name, "--rounds", "3", "--release", "-o", tmp]
        subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=300)
        reps = list(Path(tmp).glob("*.repl26a"))
        if not reps:
            return None
        for line in harness.read_stdout(reps[0], "a"):
            m = re.search(r"\|mapid\|id=(\d+) ver=\d+ key=([0-9a-f]{8})", line)
            if m:
                return int(m.group(1)), m.group(2)
    return None


def write_entry(path: Path, table: str, name: str, value: str) -> None:
    """Insert `"name": value,` as the first entry of the dict literal `table = {` in a tool's source."""
    src = path.read_text()
    head = f"{table} = {{"
    i = src.index(head) + len(head)
    path.write_text(src[:i] + f'"{name}": {value}, ' + src[i:])


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bot", default="hybrid2", help="bot whose telemetry gives the id and key (a hybrid)")
    ap.add_argument("--write", action="store_true", help="add the entries to harness.py and port_hybrid.py")
    ap.add_argument("--variants", action="store_true", help="also run map_variants.py --maps <new maps>")
    a = ap.parse_args()
    maps = sorted(p.stem for p in (ROOT / "maps").glob("*.map26a"))
    new = [m for m in maps if m not in harness.MAP_IDS or m not in port_hybrid.MAP_KEYS]
    gone = sorted(set(harness.MAP_IDS) - set(maps))
    print(f"{len(maps)} maps in maps/; unknown to the tools: {', '.join(new) or 'none'}")
    if gone:
        print(f"in harness.MAP_IDS but no longer in maps/ (left in place for old games): {', '.join(gone)}")
    if not new:
        return
    harness.build(a.bot) if hasattr(harness, "build") else None
    for m in new:
        ids = read_ids(a.bot, m)
        if ids is None:
            print(f"  {m}: no mapid line (did the game run?)")
            continue
        mid, key = ids
        print(f'  {m}: MAP_IDS "{m}": {mid}   MAP_KEYS "{m}": "{key}"   (C++ layout key 0x{key}u)')
        if a.write:
            if m not in harness.MAP_IDS:
                write_entry(ROOT / "tools/harness.py", "MAP_IDS", m, str(mid))
            if m not in port_hybrid.MAP_KEYS:
                write_entry(ROOT / "tools/port_hybrid.py", "MAP_KEYS", m, f'"{key}"')
    if a.write:
        print("written: tools/harness.py MAP_IDS, tools/port_hybrid.py MAP_KEYS")
    if a.variants:
        subprocess.run([sys.executable, str(ROOT / "tools/map_variants.py"), "--maps", *new], cwd=ROOT, check=False)
    print("next: farm_speed.py hybrid2 --maps <new> --variants 99-99 (solo speed), then --opp opp-larp23 on variants 0-9 "
          "(contact), then a scrim batch on the new maps (seed record + scrim_ab.py rerun)")


if __name__ == "__main__":
    main()
