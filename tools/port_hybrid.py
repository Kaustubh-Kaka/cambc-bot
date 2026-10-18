#!/usr/bin/env python3
"""Rebuild our hybrid on a newer let's larp Forge: bots/<dst> = their source (+ an optional config snapshot) with our
additions patched in. Rerun after pulling larp/ (`git -C larp/cambc pull`, the one git exception) to carry the
additions onto their latest bot; then re-judge each per-map rule (tools/farm_speed.py --opp .. --variants 0-9).

  python3 tools/port_hybrid.py [--src larp/cambc/dev/forge52/src --config larp/cambc/dev/forge52/v23_config.h]
                               [--dst hybrid2] [--version 27] [--drop-rule contest ..] [--ovr contest:kSquadMonoRounds=400 ..]

Additions (each marked "Hybrid" in the code):
  - World::map_id (main-bot's FNV layout hash = tools/harness.py MAP_IDS; computed on a champion's 2nd turn, ambush's
    first turn has no fuel to spare) and the `T|round|champion|mapid|id=<hash> ver=<n>` line our platform tools read;
  - cfg::kMapRules: per map, a build plan (both roles), a kite switch and a five-caster draft (RULES; STRATEGY 8h/8i);
  - per-map values of Forge switches (OVERRIDABLE become mutable; OVERRIDES / --ovr set them once the map is hashed).
"""
from __future__ import annotations

import argparse
import re
import shutil
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# Per-map rules: (map, plan, kite, casters, comment). plan: build order for both roles (family * 10 + stat), "kKeepPlan" keeps
# Forge's plans; kite: -1 keeps Forge's kiting, 0 off; casters: 1 drafts five spell casters (Prism, Stellar, C&I, Ryth, Tavi).
RULES = [
    # contest five casters (Prism, Stellar, C&I, Ryth, Tavi): won locally (68/88), lost the platform (v24 2/9, v26 0/9 vs the
    # strong batch; no top team drafts it): replaced by OVERRIDES below in v27.
    # Health first (jungle, bruiser health, durability health) where it beat Forge's plans vs larp21 AND fx-caster over
    # variants 0-9 (22 + 22 games; STRATEGY 8i); it loses expanse 11 -> 0, rows 11 -> 5, lanes, eight.
    # v31: pilgrimage and stampede take the fight build instead (CONFIG_SET kFightBuildMaps, STRATEGY 8m).
    ("interlock", "40, 62, 22", -1, 0, "11 -> 17, 21 -> 22"),
    ("corners", "40, 62, 22", -1, 0, "5 -> 9, 13 -> 18"),
    ("packs", "40, 62, 22", -1, 0, "11 -> 13, 5 -> 8"),
    ("monolith", "40, 62, 22", -1, 0, "9 -> 9, 19 -> 21"),
    ("rushbait-v2", "40, 62, 22", -1, 0, "1 -> 2, 0 -> 1 (2 games each)"),
]

# Forge switches a map may override (config.h `constexpr` -> mutable `inline`, set once the map is hashed: a champion's
# 2nd turn, the draft's 1st). Per-map values: OVERRIDES = [(map, switch, C++ value, comment)], or --ovr map:kName=value.
OVERRIDABLE = ["kSquadMonoRounds", "kSquadRounds", "kSquadMaxWalk", "kSquadSplit", "kUnseenEngageWeight", "kEngageMemoryRounds",
               "kUnseenOpening", "kUnseenMaxAge", "kRecallMemoryRounds", "kRecallSafeDist", "kGhostRounds", "kDmg5CdWindow",
               "kBurstCdReady", "kWards", "kWardEvery", "kCarryCapture", "kKillTwoTurns", "kLethalSpellFirst"]
# Farming constants searched per map by tools/forge_tune.py (CMA-ES vs opp-idle, STRATEGY 8l).
FARM = ["kGoldWeightEarly", "kGoldWeightLate", "kGoldWeightSwitchRound", "kCampMarginFrac", "kHealTripWeight", "kRecruitCost",
        "kRecruitCostAlone", "kTargetStickiness", "kRallyEarlyEta", "kRallyMaxWait", "kEndgameFlushScore", "kTributeAlways",
        "kTributeNearbyDist", "kTributeNearbyMin", "kRecallHealHp", "kRecallHealGain", "kCaptureRecallHp", "kShopGoldBase",
        "kFreshBonus", "kRecallHpFrac"]
OVERRIDABLE += FARM
OVERRIDES: list[tuple[str, str, str, str]] = [
    # contest (v27): Forge's draft + every body follows the squad leader's camp + cooldown-aware fight estimate; 42/66 vs
    # the casters' 41 over larp23/fx2-meta/fx-caster, deaths 23 vs 36 a game vs larp23 (STRATEGY 8j)
    ("contest", "kSquadMonoRounds", "2000", "squad all game"),
    ("contest", "kDmg5CdWindow", "4", "enemy spells back within 4 turns count"),
    # swirl/fragment (v27): the cooldown-aware estimate (v26 engaged deaths at a median estimated advantage of 3.1);
    # swirl 22 -> 25, fragment 32 -> 36 of 66 (eight 40 -> 39 and worse as team A: left out)
    ("swirl", "kDmg5CdWindow", "4", ""),
    ("fragment", "kDmg5CdWindow", "4", ""),
    # corners (v28): v21's carry capture (Cassi) instead of v22's 3 (Cassi and Stellar): v27 lost corners 4 -> 1 in scrims;
    # with corners seed 3009 (side A) solo 366 -> 343 rounds (v26 348); local 40 vs 38/66 (STRATEGY 8k)
    ("corners", "kCarryCapture", "2", "Cassi takes the captures"),
]

# Per-map FARM values from tools/forge_tune.py picks (STRATEGY 8l): (pick.json, maps). Kept only where the local contact test
# agreed with the solo gain: ambush/expanse/interlock/rows (v30). Values equal to the defaults are left out, as forge_tune port does.
FARM_PICKS = [("search/forge_tune/ft1/pick.json", ["ambush", "expanse", "interlock", "rows"])]


def farm_overrides() -> list[tuple[str, str, str, str]]:
    import json
    sys.path.insert(0, str(ROOT / "tools"))
    import forge_tune
    base = forge_tune.defaults()
    out = []
    for f, mps in FARM_PICKS:
        pick = json.loads((ROOT / f).read_text())
        for mp in mps:
            out += [(mp, k, forge_tune.lit(k, v), "") for k, v in pick[mp]["params"].items() if v != base[k]]
    return out


# Forge map_key() (layout FNV over size and camp groups; maps_var/ variants keep it; from the `mapid ... key=` line of our
# platform games) of every map but ambush, expanse and rows (no contact there).
MAP_KEYS = {"collision": "0211ba23", "contest": "dfd81fa1", "corners": "e00847c8", "eight": "32ea8db5", "elkring": "857145ae",
            "fragment": "0ecfec72", "interlock": "2fcb4061", "lanes": "1bf91842", "monolith": "988ee882", "packs": "4735a6c6",
            "pilgrimage": "308b755f", "rushbait-v2": "a1ee89eb", "stampede": "c0e4b8a4", "swirl": "539f961f"}
# v31: the fight build on every contact map lost locally on the races (variants 0-9 vs larp23/fx2-meta/fx-caster, 66 games a
# map: lanes 52 -> 32, monolith 49 -> 36, corners 41 -> 32, interlock 61 -> 55, packs 43 -> 42, rushbait 33 -> 30) and won on
# pilgrimage 36 -> 49 and stampede 42 -> 45; maps already within 46 tiles (collision, contest, eight, elkring, fragment,
# swirl) have it anyway.
FIGHT_BUILD = ["pilgrimage", "stampede"]

# Global config changes on top of the snapshot: (switch, C++ value, comment).
CONFIG_SET = [
    # v27: once banked + carried reaches the win every bag banks (11 v25/v26 platform losses had banked + carried >= 1000
    # first; rushbait vs Still Testing: 948 banked + 130 carried for 40 rounds); vs idle 29 faster / 1 slower
    ("kTeamGems", "true", "Hybrid v27: team carried gems, bank once the team can win"),
    # v31 (STRATEGY 8m): Forge's fight build (Power main + Durability Health; Ren/Ryth Bruiser + Durability Health first; then
    # Power main forever; Ren/Tavi Focus) as Intercontinental Fish buys it, on FIGHT_BUILD maps beyond 46 tiles.
    ("kFightBuildMapTable", "true", "Hybrid v31: fight build on FIGHT_BUILD maps"),
    ("kFightBuildMaps", "{ " + ", ".join(f"0x{MAP_KEYS[m]}u" for m in FIGHT_BUILD) + " }", "Hybrid v31: " + ", ".join(FIGHT_BUILD)),
]


def map_rules(drop: set[str]) -> str:
    sys.path.insert(0, str(ROOT / "tools"))
    from harness import MAP_IDS
    lines = [f"    {{ {MAP_IDS[m]}u, {{ {plan}{'' if plan == 'kKeepPlan' else ', -1, -1, -1'} }}, {kite}{f', {c}' if c else ''} }},  // {m}: {note}"
             for m, plan, kite, c, note in RULES if m not in drop]
    return ("// ---- Hybrid: per-map rules (tools/port_hybrid.py RULES) -----------------------------------\n"
            "// Keyed by World::map_id (tools/harness.py MAP_IDS); maps_var/ variants only move walls and keep their map's id.\n"
            "// plan: build order for both roles (family * 10 + stat; plan[0] == kKeepPlan keeps Forge's plans); kite: -1 keeps Forge's\n"
            "// kiting, 0 off; casters: 1 drafts five spell casters (Prism, Stellar, C&I, Ryth, Tavi).\n"
            "struct MapRule { std::uint32_t id; int plan[6]; int kite; int casters = 0; };\n"
            "constexpr int kKeepPlan = -2;\n"
            "inline constexpr MapRule kMapRules[] = {\n" + "\n".join(lines or ["    { 0u, { kKeepPlan }, -1 },"]) + "\n};\n")


def apply_overrides(ovr: list[tuple[str, str, str, str]]) -> str:
    sys.path.insert(0, str(ROOT / "tools"))
    from harness import MAP_IDS
    by = {}
    for m, name, val, note in ovr:
        if name not in OVERRIDABLE:
            raise SystemExit(f"{name}: not in OVERRIDABLE")
        by.setdefault(m, []).append(f"cfg::{name} = {val};" + (f"  // {note}" if note else ""))
    cases = "".join(f"    case {MAP_IDS[m]}u:  // {m}\n" + "".join(f"        {x}\n" for x in xs) + "        break;\n" for m, xs in by.items())
    return ("\n// Hybrid: per-map switch overrides (tools/port_hybrid.py OVERRIDES), once the map is hashed.\n"
            "void apply_map_overrides() {\n    switch (world.map_id) {\n" + cases + "    default: break;\n    }\n}\n")


HASH = """
// Hybrid: layout hash (FNV-1a over size, altars and camp-group tiles, each sorted by (y, x); groups by their first tile):
// the id main-bot's mapcache computes, so per-map rules and our platform tools agree. Not part of init(): on ambush a
// champion's first turn has only ~450 fuel above kFirstTurnMinFuel.
void World::compute_map_id() {
    std::uint32_t h = 2166136261u;
    auto mix = [&](int v) { h = (h ^ static_cast<std::uint32_t>(v & 0xffff)) * 16777619u; };
    auto yx = [](vec2 a, vec2 b) { return a.y != b.y ? a.y < b.y : a.x < b.x; };
    mix(W);
    mix(H);
    std::vector<vec2> al = altars;
    std::sort(al.begin(), al.end(), yx);
    for (auto a : al) { mix(a.x); mix(a.y); }
    std::vector<std::vector<vec2>> gs;
    for (const auto& g : groups) {
        std::vector<vec2> t;
        for (const auto& m : g.members) t.push_back(m.pos);
        std::sort(t.begin(), t.end(), yx);
        gs.push_back(t);
    }
    std::sort(gs.begin(), gs.end(), [&](const auto& a, const auto& b) { return yx(a.front(), b.front()); });
    for (const auto& t : gs) for (auto p : t) { mix(p.x); mix(p.y); }
    map_id = h;
}

const cfg::MapRule* map_rule() {
    if (world.map_id == 0) return nullptr;  // champions: not hashed before turn 2
    for (const auto& r : cfg::kMapRules)
        if (r.id == world.map_id) return &r;
    return nullptr;
}
"""


def edit(p: Path, old: str, new: str) -> None:
    s = p.read_text()
    if s.count(old) != 1:
        raise SystemExit(f"{p.name}: anchor found {s.count(old)}x: {old[:80]!r}")
    p.write_text(s.replace(old, new))


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--src", default="larp/cambc/dev/forge52/src")
    ap.add_argument("--config", default="larp/cambc/dev/forge52/v23_config.h", help="config snapshot ('' = src's)")
    ap.add_argument("--dst", default="hybrid2")
    ap.add_argument("--version", type=int, default=27)
    ap.add_argument("--drop-rule", nargs="*", default=[], help="maps whose RULES entry is left out")
    ap.add_argument("--no-farm", action="store_true", help="leave out FARM_PICKS (forge_tune candidates bring their own)")
    ap.add_argument("--ovr", nargs="*", default=[], help="extra overrides map:kName=value (variants for testing)")
    a = ap.parse_args()
    ovr = list(OVERRIDES) + ([] if a.no_farm else farm_overrides())
    for o in a.ovr:
        m, kv = o.split(":", 1)
        k, v = kv.split("=", 1)
        ovr.append((m, k, v, "--ovr"))
    d = ROOT / "bots" / a.dst / "src"
    if d.parent.exists():
        shutil.rmtree(d.parent)
    shutil.copytree(ROOT / a.src, d)
    if a.config:
        shutil.copy2(ROOT / a.config, d / "config.h")
    cfg = d / "config.h"
    s = cfg.read_text()
    # v21's snapshot predates two switches the source reads: add them, off (= v21's behaviour).
    for name, decl in (("kStellarHealthFirst", "constexpr bool kStellarHealthFirst = false;"),
                       ("kFightBuildMapTable", "constexpr bool kFightBuildMapTable = false;\n"
                                               "constexpr unsigned kFightBuildMaps[] = { 0x988ee882u, 0x1bf91842u };")):
        if name not in s:
            s = s.replace("namespace cfg {\n", "namespace cfg {\n" + decl + "  // (added by port_hybrid: newer than the snapshot)\n", 1)
    s = s.replace("namespace cfg {\n", f"namespace cfg {{\n\n// Hybrid identity: platform tools read `T|round|champion|mapid|id=<map hash> ver=<n>`.\n"
                  f"constexpr int kBotVersion = {a.version};\n\n" + map_rules(set(a.drop_rule)), 1)
    for name, val, note in CONFIG_SET:
        s, n = re.subn(rf"(constexpr [\w:<>]+ {name}(?:\[\])? = )[^;]+;", rf"\g<1>{val};  // {note}. Forge:", s)
        if n != 1:
            raise SystemExit(f"config.h: {name} found {n}x")
    for name in OVERRIDABLE:  # Hybrid: per-map overridable switches become mutable
        s, n = re.subn(rf"constexpr ([\w:<>]+) {name} = ", rf"inline \1 {name} = ", s)
        if n != 1:
            raise SystemExit(f"config.h: {name} found {n}x")
    cfg.write_text(s)
    f = d / "forge.h"
    edit(f, "    bool initialised = false;\n", "    bool initialised = false;\n    std::uint32_t map_id = 0;     // Hybrid: layout hash, compute_map_id()\n")
    edit(f, "    int spawn_walk_now();\n", "    int spawn_walk_now();\n    void compute_map_id();        // Hybrid\n")
    edit(f, "bool kite_capable();", "const cfg::MapRule* map_rule();           // Hybrid: this map's entry in cfg::kMapRules, or null\n"
                                    "void apply_map_overrides();               // Hybrid: per-map switch values\nbool kite_capable();")
    w = d / "world.cpp"
    edit(w, "    initialised = true;\n}\n\nvoid World::compute_fields", "    initialised = true;\n}\n" + HASH + apply_overrides(ovr) + "\nvoid World::compute_fields")
    b = d / "brain.cpp"
    edit(b, """        if (left < cfg::kFirstTurnMinFuel) return;
    }
""", """        if (left < cfg::kFirstTurnMinFuel) return;
    }
    // Hybrid: hash the map (per-map rules) and report it with the bot version once.
    static bool id_sent = false;
    if (!fresh && !id_sent) {
        id_sent = true;
        world.compute_map_id();
        apply_map_overrides();
        std::printf("T|%d|%s|mapid|id=%u ver=%d key=%08x side=%d seed=%u\\n", world.round, bc::to_string(me.type).c_str(), world.map_id,
                    cfg::kBotVersion, map_key(), map_side(), run_seed());
    }
""")
    dr = d / "draft.cpp"
    edit(dr, "            world.init();\n", "            world.init();\n            world.compute_map_id();\n            apply_map_overrides();\n")
    edit(dr, "    // Fallbacks in case the roster or size is unusual.\n",
         """    // Hybrid: per-map five-caster draft.
    if (const cfg::MapRule* r = map_rule(); r && r->casters == 1) {
        plan = { D::prism, D::stellar, D::cassi_and_issac, D::ryth, D::tavi };
        plan.resize(std::min<std::size_t>(plan.size(), std::max<std::uint32_t>(n, 1)));
    }
    // Fallbacks in case the roster or size is unusual.
""")
    sh = d / "shop.cpp"
    edit(sh, "    const auto& plan = plan_buf;\n", """    // Hybrid: per-map build plan.
    if (const cfg::MapRule* r = map_rule(); r && r->plan[0] != cfg::kKeepPlan)
        for (std::size_t i = 0; i < 6; ++i) plan_buf[i] = r->plan[i];
    const auto& plan = plan_buf;
""")
    cb = d / "combat.cpp"
    s = cb.read_text()
    old = "bool kite_worthy(const Group& g) {\n"
    if s.count(old) != 1:
        raise SystemExit("combat.cpp: kite_worthy not found")
    cb.write_text(s.replace(old, old + "    if (const cfg::MapRule* r = map_rule(); r && r->kite == 0) return false;  // Hybrid: per-map kite switch\n"))
    for src in d.glob("*.cpp"):  # `if constexpr` on a now-mutable switch -> plain if
        t = src.read_text()
        t2 = re.sub(r"if constexpr \(([^\n]*cfg::(?:" + "|".join(OVERRIDABLE) + r")\b)", r"if (\1", t)
        if t2 != t:
            src.write_text(t2)
    print(f"wrote bots/{a.dst} (version {a.version}; {len(ovr)} overrides, rules without {sorted(a.drop_rule)})")


if __name__ == "__main__":
    main()
