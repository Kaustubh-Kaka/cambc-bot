#!/usr/bin/env python3
"""Per-map seed table for Forge-based bots (larp's kSeedTable idea, rebuilt for our own build). A race without contact
replays on the ladder exactly as the solo game against opp-idle, and Forge's target-score jitter seed (+-2%) moves that
trajectory by tens of rounds; any code change moves it too, so the table is rebuilt for every version.

  python3 tools/seed_table.py run hybrid2 [--seeds 0-19] [--shard i/n]   # bots/hyb-<bot>-seedK copies (kSeed = K; K = 0: no
                                                                        # jitter, table off) vs opp-idle, 17 maps x 2 sides;
                                                                        # forge52 v23+: --seeds 0-29,1000-1009,..,11000-11009
                                                                        # (K = 1000 x parameter variant + jitter seed)
  python3 tools/seed_table.py run hybrid2 --maps lanes rows ..           # only these maps; then write --keep-other
  python3 tools/seed_table.py write hybrid2 [--seeds 0-19] [--min-gain 3] [--dry] [--keep-other]   # fastest seed per (layout key, side)
                                                                        # -> kSeedTable/kSeeds in bots/<bot>/src/config.h
  python3 tools/seed_table.py check hybrid2                             # replay the bot vs idle: each tabled game must
                                                                        # finish exactly as its seed's game did

Keys and sides come from the bot's own `mapid` line (`key=%08x side=%d`, tools/port_hybrid.py), so the table matches
Forge's map_key()/map_side().
"""
from __future__ import annotations

import argparse
import re
import shutil
import statistics
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import farm_speed  # noqa: E402
import harness  # noqa: E402

ROOT = harness.ROOT
OUT = ROOT / "matches" / "farmspeed"


def seeds(spec: str) -> list[int]:
    """'0-29' or '0-29,1000-1009,2000-2009': a value 1000 x v + s = farming-parameter variant v (forge52 pvar()) + jitter seed s."""
    out = []
    for part in spec.split(","):
        lo, hi = map(int, part.split("-")) if "-" in part else (int(part), int(part))
        out += range(lo, hi + 1)
    return out


def variant(bot: str, k: int) -> str:
    name = f"hyb-{bot}-seed{k}"  # hyb-*: gitignored
    dst = ROOT / "bots" / name
    if dst.exists():
        shutil.rmtree(dst)
    shutil.copytree(ROOT / "bots" / bot / "src", dst / "src")
    cfg = dst / "src" / "config.h"
    s = cfg.read_text()
    s, n = re.subn(r"constexpr unsigned kSeed = \d+u?;", f"constexpr unsigned kSeed = {k}u;", s)
    s, m = re.subn(r"constexpr bool kSeedTable = (true|false);", "constexpr bool kSeedTable = false;", s)
    if (n, m) != (1, 1):
        raise SystemExit(f"{name}: kSeed/kSeedTable not found")
    cfg.write_text(s)
    return name


def games(bot: str) -> dict[tuple[str, int], dict]:
    """(map, team side) -> {end, key, side} from the bot's finished games vs opp-idle on the original maps."""
    out = {}
    for d in sorted((OUT / bot).glob("*-s[01]")):
        stem, s = d.name.rsplit("-s", 1)
        if re.search(r"-v\d\d$", stem):
            continue
        r = farm_speed.read(d, int(s))
        rep = next(d.glob("*.repl26a"), None)
        if not r or rep is None:
            continue
        txt = str(harness.read_stdout(rep, "ab"[int(s)]))
        m = re.search(r"mapid\|id=\d+ ver=\d+ key=([0-9a-f]+) side=(\d)", txt)
        if m:
            out[(stem, int(s))] = {"end": r["end"], "key": m.group(1), "side": int(m.group(2))}
    return out


def cmd_run(a) -> None:
    names = [variant(a.bot, k) for k in seeds(a.seeds)]
    subprocess.run([sys.executable, str(ROOT / "tools" / "farm_speed.py"), *names, "--variants", "99-99", "--shard", a.shard,
                    *(["--maps", *a.maps] if a.maps else [])], check=True)


def cmd_write(a) -> None:
    runs = {k: games(f"hyb-{a.bot}-seed{k}") for k in seeds(a.seeds)}
    base = runs[0]
    table, before, after = [], [], []
    for key in sorted(base):
        cand = [(runs[k][key]["end"], k) for k in runs if key in runs[k]]
        best_end, best = min(cand)
        b = base[key]["end"]
        pick = best if b - best_end >= a.min_gain else 0
        end = best_end if pick else b
        before.append(b)
        after.append(end)
        if pick:
            table.append((base[key]["key"], base[key]["side"], pick, key, b, end))
        print(f"{key[0]:<13} s{key[1]}  key {base[key]['key']} side {base[key]['side']}  seed0 {b:5d}  best {best_end:5d} (seed {best})"
              f"{'  -> table' if pick else ''}")
    print(f"\nsolo mean {statistics.mean(before):.1f} -> {statistics.mean(after):.1f} ({len(table)} entries)")
    if a.dry:
        return
    cfg = ROOT / "bots" / a.bot / "src" / "config.h"
    s = cfg.read_text()
    if a.keep_other:  # entries of maps this run did not search stay as they are (run --maps)
        run_keys = {(g["key"], g["side"]) for g in base.values()}
        old = re.search(r"constexpr SeedEntry kSeeds\[\] = \{(.*?)\};", s).group(1)
        kept = [(k, int(sd), int(seed)) for k, sd, seed in re.findall(r"\{ 0x([0-9a-f]+)u, (\d), (\d+)u \}", old)
                if (k, int(sd)) not in run_keys]
        print(f"kept {len(kept)} entries of other maps")
        table = [(k, sd, seed) for k, sd, seed in kept] + table
    entries = ", ".join(f"{{ 0x{k}u, {s}, {seed}u }}" for k, s, seed, *_ in table) or "{ 0u, -1, 0u }"
    s, n = re.subn(r"constexpr bool kSeedTable = (true|false);", "constexpr bool kSeedTable = true;", s)
    s, m = re.subn(r"constexpr SeedEntry kSeeds\[\] = \{.*?\};", f"constexpr SeedEntry kSeeds[] = {{ {entries} }};", s)
    if (n, m) != (1, 1):
        raise SystemExit("config.h: kSeedTable/kSeeds not found")
    cfg.write_text(s)
    print(f"wrote {len(table)} entries -> {cfg.relative_to(ROOT)}")


def cmd_check(a) -> None:
    subprocess.run([sys.executable, str(ROOT / "tools" / "farm_speed.py"), a.bot, "--variants", "99-99"], check=True)
    got = games(a.bot)
    cfg = (ROOT / "bots" / a.bot / "src" / "config.h").read_text()
    tab = {(k, int(s)): int(seed) for k, s, seed in re.findall(r"\{ 0x([0-9a-f]+)u, (\d), (\d+)u \}", cfg)}
    bad = 0
    for key, g in sorted(got.items()):
        k = tab.get((g["key"], g["side"]), 0)
        ref = games(f"hyb-{a.bot}-seed{k}").get(key)
        ok = ref is not None and ref["end"] == g["end"]
        bad += not ok
        print(f"{key[0]:<13} s{key[1]} seed {k:2d}: {g['end']} vs {ref['end'] if ref else '-'}{'' if ok else '  MISMATCH'}")
    print(f"{len(got) - bad}/{len(got)} replay their seed's game")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("run")
    r.add_argument("bot")
    r.add_argument("--seeds", default="0-19")
    r.add_argument("--shard", default="0/1")
    r.add_argument("--maps", nargs="*", help="only these maps (then write --keep-other)")
    w = sub.add_parser("write")
    w.add_argument("bot")
    w.add_argument("--seeds", default="0-19")
    w.add_argument("--min-gain", type=int, default=3)
    w.add_argument("--dry", action="store_true")
    w.add_argument("--keep-other", action="store_true", help="keep the config's entries for maps this run did not search")
    c = sub.add_parser("check")
    c.add_argument("bot")
    a = ap.parse_args()
    {"run": cmd_run, "write": cmd_write, "check": cmd_check}[a.cmd](a)


if __name__ == "__main__":
    main()
