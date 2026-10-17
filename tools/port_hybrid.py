#!/usr/bin/env python3
"""Rebuild our hybrid on a newer let's larp Forge: bots/<dst> = their source (+ an optional config snapshot) with our
additions patched in. Rerun after pulling larp/ (`git -C larp/cambc pull`, the one git exception) to carry the
additions onto their latest bot; then re-judge each per-map rule (tools/farm_speed.py --opp .. --variants 0-9).

  python3 tools/port_hybrid.py [--src larp/cambc/dev/forge52/src --config larp/cambc/dev/forge52/v21_config.h]
                               [--dst hybrid2] [--version 25]

Additions (each marked "Hybrid" in the code):
  - World::map_id (main-bot's FNV layout hash = tools/harness.py MAP_IDS; computed on a champion's 2nd turn, ambush's
    first turn has no fuel to spare) and the `T|round|champion|mapid|id=<hash> ver=<n>` line our platform tools read;
  - cfg::kMapRules: per map, a build plan (both roles), a kite switch and a five-caster draft;
  - the rules themselves (contest: five casters; STRATEGY 8h).
"""
from __future__ import annotations

import argparse
import shutil
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

MAP_RULES = """// ---- Hybrid: per-map rules (tools/port_hybrid.py) -------------------------------------
// Keyed by World::map_id (tools/harness.py MAP_IDS); maps_var/ variants only move walls and keep their map's id.
// plan: build order for both roles (family * 10 + stat; plan[0] == kKeepPlan keeps Forge's plans); kite: -1 keeps Forge's
// kiting, 0 off; casters: 1 drafts five spell casters (Prism, Stellar, C&I, Ryth, Tavi).
struct MapRule { std::uint32_t id; int plan[6]; int kite; int casters = 0; };
constexpr int kKeepPlan = -2;
inline constexpr MapRule kMapRules[] = {
    { 3310487349u, { kKeepPlan }, -1, 1 },  // contest: five casters (hybrid-v24 vs fx-caster/forge46/fx-meta/forge45: 68/88 vs 44)
    // Health first (jungle, bruiser health, durability health) where it beat Forge's plans vs larp21 AND fx-caster over
    // variants 0-9 (22 + 22 games; STRATEGY 8i); it loses expanse 11 -> 0, rows 11 -> 5, lanes, eight.
    { 545614139u, { 40, 62, 22, -1, -1, -1 }, -1 },   // interlock 11 -> 17, 21 -> 22
    { 465933332u, { 40, 62, 22, -1, -1, -1 }, -1 },   // corners 5 -> 9, 13 -> 18
    { 3528230813u, { 40, 62, 22, -1, -1, -1 }, -1 },  // pilgrimage 13 -> 16, 7 -> 13
    { 809668671u, { 40, 62, 22, -1, -1, -1 }, -1 },   // packs 11 -> 13, 5 -> 8
    { 1619486347u, { 40, 62, 22, -1, -1, -1 }, -1 },  // monolith 9 -> 9, 19 -> 21
    { 3414070736u, { 40, 62, 22, -1, -1, -1 }, -1 },  // stampede 11 -> 12, 13 -> 15
    { 4224382511u, { 40, 62, 22, -1, -1, -1 }, -1 },  // rushbait-v2 1 -> 2, 0 -> 1 (2 games each)
};
"""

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
    ap.add_argument("--config", default="larp/cambc/dev/forge52/v21_config.h", help="config snapshot ('' = src's)")
    ap.add_argument("--dst", default="hybrid2")
    ap.add_argument("--version", type=int, default=25)
    a = ap.parse_args()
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
                  f"constexpr int kBotVersion = {a.version};\n\n" + MAP_RULES, 1)
    cfg.write_text(s)
    f = d / "forge.h"
    edit(f, "    bool initialised = false;\n", "    bool initialised = false;\n    std::uint32_t map_id = 0;     // Hybrid: layout hash, compute_map_id()\n")
    edit(f, "    int spawn_walk_now();\n", "    int spawn_walk_now();\n    void compute_map_id();        // Hybrid\n")
    edit(f, "bool kite_capable();", "const cfg::MapRule* map_rule();           // Hybrid: this map's entry in cfg::kMapRules, or null\nbool kite_capable();")
    w = d / "world.cpp"
    edit(w, "    initialised = true;\n}\n\nvoid World::compute_fields", "    initialised = true;\n}\n" + HASH + "\nvoid World::compute_fields")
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
        std::printf("T|%d|%s|mapid|id=%u ver=%d key=%08x side=%d seed=%u\\n", world.round, bc::to_string(me.type).c_str(), world.map_id,
                    cfg::kBotVersion, map_key(), map_side(), run_seed());
    }
""")
    dr = d / "draft.cpp"
    edit(dr, "            world.init();\n", "            world.init();\n            world.compute_map_id();\n")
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
    print(f"wrote bots/{a.dst} (version {a.version})")


if __name__ == "__main__":
    main()
