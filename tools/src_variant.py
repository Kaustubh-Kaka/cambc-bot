#!/usr/bin/env python3
"""Variant of any bot by source edits (tools/variant.py covers main-bot params): bots/<name> = a copy of bots/<src>/src
with exact string replacements in its files. Names starting with hyb- are gitignored like dev-*.

  python3 tools/src_variant.py hyb-h1 'config.h:constexpr int kMeleePlan[6] = { 40, 0, 30, 20, -1, -1 };=>constexpr int kMeleePlan[6] = { 40, 22, -1, -1, -1, -1 };' [--src hybrid]
Each edit is FILE:OLD=>NEW; OLD must occur exactly once.
"""
import argparse
import shutil
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
ap = argparse.ArgumentParser()
ap.add_argument("name")
ap.add_argument("edits", nargs="*")
ap.add_argument("--src", default="hybrid")
a = ap.parse_intermixed_args()
dst = ROOT / "bots" / a.name
if dst.exists():
    shutil.rmtree(dst)
shutil.copytree(ROOT / "bots" / a.src / "src", dst / "src")
for e in a.edits:
    f, rest = e.split(":", 1)
    old, new = rest.split("=>", 1)
    p = dst / "src" / f
    s = p.read_text()
    if s.count(old) != 1:
        sys.exit(f"{a.name}: {f}: found {s.count(old)}x: {old!r}")
    p.write_text(s.replace(old, new))
print(f"wrote bots/{a.name}")
