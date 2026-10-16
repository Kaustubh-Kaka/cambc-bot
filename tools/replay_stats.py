#!/usr/bin/env python3
"""Decode .repl26a replays (final round, winner, both scores, both drafts, score timeline) with the
game engine's own WebAssembly build, run headlessly in Node (tools/replay_decode.js).

The engine wasm ships inside the cambc binary's web assets; it is fetched once from a temporary
`cambc mapeditor --no-browser` server and cached in .cache/ (gitignored). Validated 18/18 exact
(round, gems, winner) against local stats.json.

  python3 tools/replay_stats.py replays/platform              # decode every platform replay
  python3 tools/replay_stats.py some/replay.repl26a --print   # just print
"""
from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
import time
import urllib.request
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CACHE = ROOT / ".cache"
DECODER = ROOT / "tools" / "replay_decode.js"
CAMBC = ROOT / ("cambc.exe" if sys.platform == "win32" else "cambc")


def engine_wasm() -> Path:
    """Path to the cached engine wasm, fetching it from a local cambc web server if missing."""
    version = subprocess.run([str(CAMBC), "--version"], capture_output=True, text=True).stdout.split()[-1]
    dst = CACHE / f"engine-{version}.wasm"
    if dst.exists():
        return dst
    CACHE.mkdir(exist_ok=True)
    proc = subprocess.Popen([str(CAMBC), "mapeditor", "--no-browser"], cwd=ROOT,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    try:
        url = None
        t0 = time.time()
        while url is None and time.time() - t0 < 20:
            line = proc.stdout.readline()
            m = re.search(r"(http://127\.0\.0\.1:\d+)", line)
            url = m.group(1) if m else None
        if not url:
            raise RuntimeError("cambc mapeditor did not report a URL")
        html = urllib.request.urlopen(url + "/").read().decode()
        entry = re.search(r'src="\./(assets/index-[^"]+\.js)"', html).group(1)
        js = urllib.request.urlopen(f"{url}/{entry}").read().decode()
        # The bundle may ship several engine builds (v0_0_1, v0_0_2, ...): newer replay formats need the newest.
        wasm = sorted(set(re.findall(r"(v\d+_\d+_\d+-[A-Za-z0-9_-]+\.wasm)", js)))[-1]
        dst.write_bytes(urllib.request.urlopen(f"{url}/assets/{wasm}").read())
    finally:
        proc.terminate()
        proc.wait(timeout=10)
    return dst


def inner_replay(p: Path) -> Path:
    """The engine reads the bare replay; local match outputs wrap it in a zip."""
    if zipfile.is_zipfile(p):
        out = CACHE / "inner" / (p.parent.name + "-" + p.stem + ".repl26a")
        out.parent.mkdir(parents=True, exist_ok=True)
        with zipfile.ZipFile(p) as z:
            out.write_bytes(z.read("replay.repl26a"))
        return out
    return p


# Replay format (byte 10 of the bare replay) -> the cambc release whose engine reads it. Each engine reads only its own
# format (2.2.4's cannot decode 2.2.2 replays), so keep the older .cache/engine-<version>.wasm files.
FORMAT_ENGINE = {1: "2.1.6", 2: "2.2.2", 3: "2.2.4"}


def wasm_for(f: Path) -> Path:
    """The engine wasm matching this replay's format (the current one for an unknown, newer format)."""
    with open(inner_replay(f), "rb") as fh:
        fmt = fh.read(11)[10]
    old = CACHE / f"engine-{FORMAT_ENGINE.get(fmt, '')}.wasm"
    return old if old.exists() else engine_wasm()


def group_by_engine(files: list[Path]) -> dict[Path, list[Path]]:
    groups: dict[Path, list[Path]] = {}
    for f in files:
        groups.setdefault(wasm_for(f), []).append(f)
    return groups


def decode(files: list[Path], timeline: int = 10) -> list[dict]:
    by_file = {}
    for wasm, fs in group_by_engine(files).items():
        args = ["node", str(DECODER), str(wasm)] + [str(inner_replay(f)) for f in fs] + ["--timeline", str(timeline)]
        out = subprocess.run(args, capture_output=True, text=True, check=True).stdout
        for r, f in zip([json.loads(ln) for ln in out.splitlines() if ln.strip()], fs):
            r["file"] = str(f)
            r["winner"] = {1: "a", 2: "b"}.get(r.get("outcome"), None)
            by_file[f] = r
    return [by_file[f] for f in files]


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("paths", nargs="+", help="replay files, or a directory of <match>/replay.repl26a")
    ap.add_argument("--print", action="store_true", help="print instead of writing result.json")
    ap.add_argument("--force", action="store_true", help="re-decode even if result.json exists")
    args = ap.parse_args()
    files = []
    for p in map(Path, args.paths):
        if p.is_dir():
            files += [r for r in sorted(p.glob("*/replay.repl26a"))
                      if args.force or args.print or not (r.parent / "result.json").exists()]
        else:
            files.append(p)
    for r in decode(files):
        if args.print or Path(r["file"]).name != "replay.repl26a":
            print(json.dumps(r))
        else:
            (Path(r["file"]).parent / "result.json").write_text(json.dumps(r, indent=1))
    if not args.print:
        print(f"decoded {len(files)} replays")


if __name__ == "__main__":
    main()
