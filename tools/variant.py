#!/usr/bin/env python3
"""Make a candidate bot: a copy of a source bot's src/ with extra parameter lines (and optionally another
deck or no per-map table), as bots/dev-<name> (gitignored, disposable).

  python3 tools/variant.py safe70 "p.bag_cap_safe = 70;"                 # bots/dev-safe70 from bots/main-bot
  python3 tools/variant.py ci "p.buddy = 1;" --deck cassi_and_issac stellar varg tavi ryth --no-table
  python3 tools/variant.py x "p.prio_mode = 3;" --src main-v11
Then compare: python3 tools/pool_eval.py dev-safe70 main-bot --paired
"""
from __future__ import annotations

import argparse
import shutil
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def make(name: str, lines: list[str], src: str = "main-bot", deck: list[str] | None = None,
         no_table: bool = False) -> Path:
    dst = ROOT / "bots" / f"dev-{name}"
    if dst.exists():
        shutil.rmtree(dst)
    shutil.copytree(ROOT / "bots" / src / "src", dst / "src")
    pg = dst / "src" / "params_gen.hpp"
    if lines:
        text = pg.read_text()
        add = f"    // variant {name}\n" + "".join(f"    {ln.strip()}\n" for ln in lines)
        pg.write_text(text.replace("    return p;\n", add + "    return p;\n", 1))
    if deck:
        picks = ", ".join(f"cambc::champion_draft::{c}" for c in deck)
        (dst / "src" / "deck_gen.hpp").write_text(f"#pragma once\ninline constexpr std::array deck{{{picks}}};\n")
    if no_table:
        (dst / "src" / "map_table_gen.hpp").unlink(missing_ok=True)
    return dst


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("name")
    ap.add_argument("lines", nargs="*", help='parameter lines, e.g. "p.bag_cap_safe = 70;"')
    ap.add_argument("--src", default="main-bot")
    ap.add_argument("--deck", nargs="+")
    ap.add_argument("--no-table", action="store_true", help="drop map_table_gen.hpp (generic play on every map)")
    args = ap.parse_args()
    print("wrote", make(args.name, args.lines, args.src, args.deck, args.no_table).relative_to(ROOT))


if __name__ == "__main__":
    main()
