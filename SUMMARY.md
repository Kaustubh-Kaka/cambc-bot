# CAMBC 2026a — Condensed Reference

This file condenses `GameRules.md`, `BotAPICpp.md` and `report-v3.md`. Use it as the working reference and check the source docs only for edge cases.

## 1. Game in one paragraph
This is a MOBA-style game on a grid. Each team drafts **3–5 champions**, depending on the map. Champions kill neutral **camps**, capture them for **gold** and **gems**, and **tribute** the gems at **altars**.
- **Win:** the first team to tribute **1000 gems** wins.
- **Round limit:** 2000 rounds. Tiebreaks, in order:
  1. Tributed gems.
  2. **Lifetime gold earned**. Tavi's sell refunds don't count.
  3. Champion kills.
  4. Team B, the team that acted second in round 1.
- **Gem safety:** carried gems are at risk. A champion kill gives the killer your bag plus 50g. A camp kill destroys the gems.

## 2. Map
- Size is 30×30 to 100×100. Distances use **Chebyshev** distance.
- Tiles:
  - **Wall:** blocks movement and line of sight.
  - **Hole:** blocks walking, but you can dash over it and see across it.
  - **Bush:** walkable and blocks line of sight. From inside you see your own cluster and out of it, but not into other bushes.
  - **Altar:** not walkable.
  - **Spawn:** enemies can't enter it. It heals at turn end and is where you shop.
- Maps in `maps/`: the platform pool of 17 (since 2026-10-16): ambush, collision, contest, corners, eight, elkring, expanse, fragment, interlock, lanes, monolith, packs, pilgrimage, rows, rushbait-v2 (`rushbait_v2` on the platform), stampede, swirl. `./cambc maps pull` refreshes them; generated unseen-map sets live in `maps_var/gen*` (MERGE.md §4).
- Maps are symmetric. `map::symmetry()` returns horizontal, vertical or rotational180.

## 3. Turn structure
- **Round order:** camp respawns → spell and ward updates → camp captures → camp attacks → champion turns.
  - Champion turns alternate between teams, and **the starting team swaps every round**.
  - Within a team, higher `priority` goes first, then draft order. `set_priority` takes effect next round.
- **Per turn:** 1 move (1 tile, 8 directions), 1 basic attack, and **1 successful ability cast** shared across both slots.
  - Each slot has an **8 turn-end cooldown**.
  - "Excludes walking" spells can't be cast on a turn when you walked.
- **Ranged champions** (attack range 3) **can't both move and basic attack** in one turn. Melee (range 1) can. Attack-reset abilities restore the attack allowance.
- **Channels** block other actions while they run. They tick down at turn end and resolve at your next turn start.

| Channel | Ticks | Damage cancels? | Stun or death cancels? |
|---|---|---|---|
| Recall | 5 (3 with Home emblem) | yes | yes |
| Tribute | max(1, ceil(gems/10)) | **no** | yes, and so does a new enemy altar lock |
| Teleport crystal (range 3) | 3 | no | enemy stun |

- **Tribute:** stand within Chebyshev distance 1 of an altar. The duration is fixed by the bag size when you start, but the **whole bag at completion** is tributed.
- **Captures resolve before channels.** A 1-tick tribute started while a capture is finishing banks the captured gems too.

## 4. Camps
| Monster | HP | Str | Range | Gold | Gems | Respawn |
|---|---|---|---|---|---|---|
| Wolf | 1350 | 20 | 3 | 90 | 22 | 40 |
| Elk | 2400 | 60 | 3 | 160 | 36 | 60 |
| Gem cluster | 500 | 0 | – | 0 | 24 | 50 |
| Gold cluster | 500 | 0 | – | 35 | 0 | 50 |
| Monolith | 20000 | 200 | 3 | 300 | 200 | 150 |

- **Groups:** cardinally connected monsters form one group. Rewards add up across the group.
- **Behaviour:**
  - Damaging any monster wakes the whole group.
  - Awake monsters attack the **nearest champion** each round. They never chase.
  - They sleep again after about 2 rounds without damage or without a champion in range.
  - Monsters see 8 tiles and see through bushes.
- **Capture:**
  - All monsters in the group must be dead.
  - An ally stands on a group spawn tile with no enemy there.
  - A **5-round** timer runs. It resets if the region empties or an enemy enters.
  - The reward is split among allies present. The lowest ID gets the remainder.
- **Respawn:** uses the longest member cooldown and starts after rewards are claimed. **Any occupied spawn tile delays it**, so step off after capturing. Parking on an enemy camp's spawn tile blocks that camp.
- **Efficiency per 1000 HP:**
  - Clusters: 48 gems or 70 gold, and they deal no damage.
  - Wolf: 16.3 gems, 66.7 gold.
  - Elk: 15.0 gems, 66.7 gold, but about 3× the damage taken per gold compared with a Wolf.
  - Monolith: 10 gems, 15 gold.
- **First hit is free:** camps act before champions, so a camp that takes N turns to kill gets only N−1 attacks.

## 5. Death and recovery
- **Respawn:** after **60 turn-end ticks**, with full HP and cooldowns reset. Dead champions can still shop.
- **Recall:** 5 ticks. Damage cancels it. You keep your gems.
- **Spawn heal:** happens at turn end. After a recall, stay on spawn until the turn ends.
- **Cassi and Issac:** one pick, two bodies, two bots. **If either dies, both die.** The killer gets one reward: 50g plus both bags.

## 6. Items (shop on own spawn or while dead; Tavi can buy shards anywhere)
- **Shards:** 30g each. A shard adds the champion's growth value for its stat: `power_shard_of_strength`, `treasure_shard_of_focus`, and so on. That gives 7 families × 3 stats.
- **Emblems:** 5 matching shards (same family and stat) auto-combine into an emblem, for 150g total. Only the emblem gives the passive.
- **Stacking:** duplicate emblem passives don't stack, and gold bonuses add.

| Family | Passive |
|---|---|
| Monster | +10% damage to camps |
| Power | counts as 6 shards of stat |
| Durability | −10% incoming damage |
| Treasure | +20% gold |
| Jungle | −30% damage from camps |
| Home | recall takes 3 ticks |
| Bruiser | 5 of the chosen stat + 1 of each other stat |

- **Consumables:** 10g each, carry at most 1 of each.
  - `altar_lock`: place on an altar within 2 tiles. It blocks enemy tributes, cancels their channels, and breaks after 3 basic attacks.
    - It costs 10g and you carry at most 1. There is **one lock per altar** (`invalid_action_altar_lock_already_locked`, error 120), and the owner's team can still tribute through its own lock.
    - So our own lock on an altar keeps it usable for us, unusable for the enemy, and unlockable by them until they break it.
    - API:
      - `me.buy(cambc::consumable_type::altar_lock)` at spawn;
      - `me.consumables()[altar_lock].use(altar)` to place it;
      - `vision::altar_locks(team)` / `vision::altar_lock_tiles()` to see locks;
      - `me.attack(lock)` to break one.
    - GameRules says a tribute into a locked altar is "converted to an attack". The SDK nevertheless has `invalid_action_submit_gems_altar_locked` (error 125), so we attack the lock explicitly.
    - **Platform opponents use locks heavily.** A bot that skips locked altars, as main-v3 did, is locked out of banking for the rest of the game.
  - `tp_crystal`: teleport within range 3 after a 3-tick channel.
- **Selling:** only Tavi can sell, on spawn, at full price.
- **Health shards:** bought on spawn they heal by the amount gained. Tavi's field purchases raise max HP without healing.

## 7. Champion roster (all: vision 8, walk 1; ability ranges are Chebyshev)
"Excl. walk" means the ability can't be cast on a turn when you walked.

| Champion | Type | HP(g) | Str(g) | Foc(g) | Slot 0 | Slot 1 | Passive | Base DPT* |
|---|---|---|---|---|---|---|---|---|
| Cassi | R | 700(71) | 30(3.5) | 70(15) | 2×F nuke, range 4, excl. walk | 1-round stun, range 4 | dies with Issac | 92.5 with Issac |
| Issac | M | 900(95) | 40(4.75) | 100(10) | attack reset | dash 2 | dies with Cassi | |
| Ryth | M | 1200(100) | 50(5) | 100(10) | 1×F damage + stun in radius 1, range 4, excl. walk | attack reset | +1% of bonus HP as Str | 68.8 |
| Vesper Vale | R | 900(100) | 45(5) | 100(10) | attack reset | dash 2 | +20% gold | 50.6 |
| Prism | R | 700(75) | 35(3.5) | 80(10) | 1.5×F damage + stun, range 4, excl. walk | 1×F damage in radius 1, range 4, excl. walk | +0.2 F per carried gem | 60.0 |
| Stellar | R | 750(75) | 35(3.5) | 100(10) | 2×F nuke, range 4, excl. walk | 1.4×F damage in radius 1, range 4, excl. walk | – | 77.5 |
| Vendetta | M | 800(100) | 70(5) | 100(10) | attack reset | dash 2 | a kill (camps too) resets cooldowns | 78.8 |
| Marcella | M | 1200(100) | 45(5) | 50(10) | reset; next attack stuns | 2×F nuke, range 4, excl. walk | stun immune | 63.1 |
| Tavi | R | 750(75) | 35(5) | 100(10) | attack reset | 2.2×F damage + stun, range 4, excl. walk | shops anywhere, sells | 66.9 |
| Willow | R | 700(50) | 45(3) | 105(5) | heal ally 3×F, range 4 | attack reset | – | 50.6 |
| Ren | M | 900(100) | 40(5) | 100(10) | 1.25×F damage + stun, range 4, excl. walk | dash 2 | reflects 0.2×F damage | 55.6 |
| Varg | M | 1000(100) | 50(5) | 100(10) | attack reset | shield 2.5×F for 5 turns | basic attacks splash Str in radius 1 | 56.3 (168.8 against 3 targets) |

\*DPT = damage per turn. The formula is Str × (1 + 1/8 if the champion has a reset) + Σ(multiplier × F)/8, ignoring range and allowance limits. This comes from report-v3, and the arithmetic was verified.

## 8. Vision and communication
- **Champion vision:** radius 8, using shadowcasting.
- **Vision is not shared between allies.** Each champion sees only its own view plus its own ward.
- **Ward:** one free ward per champion with radius 6. Place it within 2 tiles. It is permanent and can be moved once per round.
- **Shared memory: 8 bytes** per team, read/write for the whole match. Writes are visible to allies whose turns come later.
- **Draft memory: 1024 bytes.** Written during the draft, read-only in the match.
- There is no other channel.

## 9. Compute
- **Fuel:** 100k per turn (Wasmtime, deterministic). First draft turn ×10, first play turn ×2. Unused fuel doesn't carry over.
- **Running out of fuel** suspends the bot **mid-execution**. It resumes there next round, so any action after that point runs on a stale world view.
- **Randomness:** WASI RNG is always 0. Seed your own RNG.

## 10. API essentials (C++, `namespace cambc`)
- **Lifecycle:** one persistent process per champion, plus one for the draft (the same binary). `main` loops `{ is_draft() ? play_draft() : bot.play_turn(); end_turn(); }` inside try/catch. Globals persist between turns.
- **Global calls:** `self()`, `champions([team])` (all handles, including hidden ones), `round_number()`, `fuel_remaining()`, `global_submitted_gems(team)` (both teams' scores are visible), `resign()`.
- **Map (`map::`):** `walls()`, `bushes()`, `holes()`, `altars()`, `spawn_region(team)` (cached bitboards), `width()`, `height()`, `symmetry()`, `reflect_*` / `rotate_180`, `camp_groups()` (an engine query; cache it), and `camp(spawn_pos)`.
  - `camp_group`: `camps()`, `gem_value()`, `gold_value()`, `max_respawn_timer()`, `spawn_tiles()`, and `state()`, which is alive, reward_available or respawning{timer}. **State is live only while in vision.**
- **Vision (`vision::`):** `champions([team])`, `camps()`, `camp_groups()`, `wards()`, `teleports()`, `altar_locks()`, `visible_tiles()`, and the `*_at` / `has_*` / `*_tiles` forms.
  - Calling live getters on hidden units throws `api_not_in_vision`. Check `is_visible()` first.
- **Self (champion):**
  - Movement: `move(delta)`, `move_absolute(dest)`, `move_towards(target)`. `move_towards` runs a full BFS, which is expensive.
  - Combat and channels: `attack(unit|altar_lock)`, `abilities()[i].use(...)`, `recall()` / `cancel_recall()`, `submit_gems(altar)` / `cancel_submit_gems()`.
  - Shop and utility: `buy(item|consumable)`, `can_buy`, `sell` (Tavi only), `place_ward`, `set_priority`.
  - State: `gold_count()`, `gem_count()`, `state()` flags (`can_move`, `can_attack`, `can_cast`, `is_recalling`, and so on), `buffs()`.
- **Ability:** `info()` returns a variant with kind, range, modifier and `exclusive_with_movement`. Also `cooldown()`, `is_ready()`, `damage_amount(target)` (a mitigated prediction), and `valid_tiles()`. Read champion data from these instead of hardcoding it.
- **Pathing:** `bitboard` (engine-accelerated: `reachable_tiles`, `shadow_cast`, `draw_chebyshev`, bit ops) and `distance_field::compute` / `compute_to` / `next_move_from`. Cache one distance field per static target (altars, spawn, camp groups).
- **Errors:**
  - Illegal actions throw `cambc::error` with a `code()`.
  - A move or cast onto a tile with a hidden occupant returns `false`, costs nothing and reveals the tile.
  - Check `can_*` before acting.
- **Draft (`draft::`):** `current_draft(team)`, `pick(champion_draft)`, `team_size()`. Both teams may pick the same champion. Your own team can't pick a duplicate.
- **Debug:** `debug::draw_dot` / `draw_line` show in the replay. `std::cout` goes to `.cambc/match-*/team-X.stdout`.

## 11. Tooling
```
./cambc build <bot>
./cambc build <bot> --release                       # platform build (no debug_block / fuel-pause imports); tools always use it
./cambc run <A> <B> --map <m> --release [--rounds N] [--fuel N] [--statistics out.json --json] [--view] [-o dir]
./cambc run-batch manifest.txt --jobs N --release [--json]   # rows: botA botB map out.repl26a [--statistics path] [--json]
./cambc ladder|matches|match-groups ...             # platform data (needs `cambc login`); see CLAUDE.md
./cambc view [replay]
python3 tools/harness.py <A> <B> [--maps ..] [--tag t] [--telemetry]   # our harness (all maps, both sides)
```
- Bots live in `bots/<name>/src/*.cpp` and build as C++20 to wasm32-wasip1. Exceptions work. Create a new bot with `./cambc new <name> --lang cpp`.
- Bot directories and their roles are listed in CLAUDE.md. The current state is in the "Current status" block of STRATEGY.md §4.
- **Run `cambc` from inside the project**, because it needs `cambc.toml`. Manifest paths are relative to the manifest file.
- **cambc 2.2.2 (2026-10-16):** `--statistics` is binary unless `--json`, and the JSON schema changed (read it with `harness.load_stats`). Use `--release` everywhere. **2.2.4 (2026-10-17):** same game logic, replay format 3 (each engine decodes only its own format), draft errors for a double pick / no pick, champion type and team readable without vision. Details: CLAUDE.md "Engine version".
- **A match takes about 1–2 s.** 18 games (9 maps × 2 sides) run in about 7 s with 8 jobs.
- **Matches are fully deterministic.** The same bots, map and side always give the same result, so one (map, side) pair is one sample. Variance has to come from seeds chosen inside the bot.
- **`--statistics` JSON** (schema v2) gives `outcome` (teamA/teamB), `round`, `botFaults[2]`, and `teams[]` with `submittedGems` and `draftPicks`. `champions[]` gives per champion: `type`, `team`, `deaths`, `kills`, `collectedGems`, `submittedGems`, `earnedGold`, `spentGold`, `monsterDamageDone`, `monsterDamageTaken`, `championDamageDone`, `championDamageTaken`, `healingDone`, `shieldingDone`, `items[42]`, `consumables`. `run-batch` gives no statistics, which is why the harness launches parallel `run` processes. Benchmarked 2026-10-16 on 54 games with 8 jobs: run-batch 16.8 s vs harness 18.5 s (CPU time 114 vs 119 s, so simulation dominates). Not worth switching: replay decoding to recover results would eat the ~9% gain. Use run-batch only for replay-only bulk runs (analysed with replay_units.py).
- **A replay `.repl26a` is a zip** containing `replay.repl26a` (binary), `team-{a,b}.stdout` and `team-{a,b}.debug`. The stdout is padded with NUL bytes, so strip them. Each line does not say which champion wrote it; our telemetry lines `T|round|champ|event|k=v` carry that.
- **Decoding replays:** the inner `replay.repl26a` is the engine's own input/event log (header `a62per`, a version, then the map file embedded at byte 14, which gives an exact map match). It holds no stored score.
  - The platform visualiser's engine wasm (served by `cambc mapeditor --no-browser` as `assets/v0_0_1-*.wasm`) decodes it.
  - Procedure:
    1. `Game_FromReplayFileBytes` on the bare replay (not the zip);
    2. `Timeline_GetMain` / `Timeline_Info` (gives `size`);
    3. `Timeline_Seek(size)`, since `size-1` stops before the winning tribute;
    4. `Game_Visualiser_ReadState` with the observer perspective {team 2, champion 0xFFFFFFFF} into a 184,696-byte snapshot.
  - Snapshot fields: ABI value 1 at offset 0, round at 8, outcome at 28 (1 = team A, 2 = team B), team gems as u64 at 32 and 40, drafts at 179516 (counts at +4 and +8, picks as int32 at +12 + team·20, in the draft order of `harness.DRAFT_PICKS`).
  - Implemented in `tools/replay_decode.js` and `tools/replay_stats.py`.
- **Platform match downloads** come as `<id>.zip` (replay plus our stdout) and `<id>-logs.zip` (our stdout only). **Only our team's stdout is included**, and the draft process's stdout is dropped. The opponent's logs are hidden by design. The winner, scores and both drafts come from decoding the replay.
- **Baseline:** starter vs starter reaches 1000 gems in about 500–1450 rounds depending on the map (mean 894). Almost every death is to camps.

## 11b. API changes (BotAPICpp.md replaced 2026-10-17 with the 2.2.4 doc; GameRules unchanged)
- `champion_name()` (type) and `team()` of live champions are readable **without vision**; health and position still need it.
- New draft errors `draft_already_picked` (134), `draft_no_champion_selected` (135).
- Every function is tagged gameplay-only or draft-only (no behaviour change).

## 12. Engine-verified rules (probe bot, 2026-10-14)
1. **Stationary ranged champions can basic attack and cast an "excl. walk" damaging spell in the same turn. ✓ YES.** Stellar's attack (35) plus her 2×F nuke (200) took a camp from 1350 to 1115 in one turn, and `can_cast` was still true after the attack.
2. **A stunned camp skips its attack phase. ✓ YES.** It dealt 0 damage the round after Tavi's stun.
3. **Camps don't regenerate. ✓** A Wolf left at 955 HP was still at 955 after 25–29 rounds away.
4. **Sleep depends on range, not damage. ✓** An awake camp kept hitting a champion that stood in range without attacking for 7+ rounds. Damage stopped the round the champion walked out of range. So a camp sleeps only after no champion has been in range for a while. Pulling out of range is the way to reset aggro.
5. **Fuel costs** on expanse, 80×80 (corners, 71×71, in brackets). The noop overhead is 18.

| Call | Fuel |
|---|---|
| `map::camp_groups()` / `vision::camp_groups()` | **31k / 34k** (28k / 32k). Never call these per turn. |
| `group.state()` | **3.9k** each (it runs a vision query internally) |
| `distance_field::compute` (full map) / `compute_to` | 12k / 12k (7k / 8k) |
| `vision::champions()` | 4.0k (4.8k) |
| global `champions(team)` | **25–40k** (measured on lanes, 2026-10-15). Use `vision::champions(team::ally)`: allies are always visible |
| `move_towards(far)` | 3.7k, cheaper than our own full field |
| `std::ostringstream` log line | 4.3k. Replaced with a `to_chars` buffer. |
| `bitboard::positions()` | 3.0k |
| `vision::champion_tiles()` / `camps()` | 1.2k / 1.1k (1.5k / 1.8k) |
| `shadow_cast(r8)` / `reachable_tiles` / bitboard copy or OR / `visible_tiles()` | about 0.7–0.9k each |
| `self().position()` / `health()` / `ability.info()` / `item.cost()` | 30–110 |
| main-bot map cache build (30 groups) | 103k (88k), on the 2× first turn |

5b. **Hidden host calls:** every SDK accessor that reaches the engine costs about **70 fuel**. That includes `bitboard::is_set`, `distance_field::get`, the `shared_memory[i]` byte proxy, `unit::health()` / `position()` / `is_visible()`, and `fuel_remaining()`. A loop over 40 groups × tiles × slots easily burns 50–100k this way.
   - For bitboards, call `export_linear_buffer()` once per turn and read bits locally. The buffer is **packed bits, LSB first, index `y*width + x`** (verified in the engine; the SDK comment wrongly says one byte per tile).
   - `distance_field::export_linear_buffer()` gives one `uint16` per tile, row-major `y*width + x` (verified).
   - Read all 8 bytes of `shared_memory` in a single `read()` call.
   - Avoid heap allocation in hot loops; reuse scratch vectors.
5c. **First play turn:** building the map cache costs about 100k. If the bot also chooses a target and builds a distance field, it can exceed even the 2× budget (200k) and spill into round 2. **Do only setup on turn 1.**
6. **Wards:** `ward_cooldown = 1`, `ward_lifetime = -1` (unlimited), `active_wards = 1`. A ward can be re-placed every round.
7. Ren retaliation kills transferring gems: untested, deferred to M3.
8. **A visible enemy's `gem_count()` is readable. ✓** It returned 24 for an enemy Prism. Hidden enemies throw, as with any live getter.
9. **More API facts (2026-10-15):**
   - `champion` has no id accessor; use `champion_name()` (a `champion_type`) as identity within a team.
   - `place_ward(vec2)` places within 2 tiles, can be repeated every round, and returns false for a newly revealed obstruction.
   - `global_submitted_gems(team)` gives both teams' tributed totals.
   - `cambc::draft::team_size()` works in the draft.
   - A camp killed earlier in the same turn has left vision, so its getters throw error 97. Use the start-of-turn snapshot.
10. **Map builder (engine wasm, headless):** `MapBuilder_FromFileBytes/Add|Remove{Wall,Bush,Hole,Altar}/AddCamp/VerifyIntegrity/Encode`. Edits are mirrored by the map's symmetry. `GetCamp` takes a handle from `GetCampHandle(h, i)`. `VerifyIntegrity` rejects obstructions in spawn regions. `cambc run --map <path>` plays any map file. See `tools/map_variants.js`.
11. **`cambc run` builds unbuilt bots on demand.** Parallel games on a fresh bot directory race on that build and corrupt it, so always build first.
12. **Throughput:** about 6 games/s on an 8-core Mac (a full game is about 0.15 s of one core plus overhead).

## 13. report-v3 verdict
`report-v3.md` has been trimmed to its verified parts, about 190 lines. The untrimmed original was deleted. Lines 299–1092 of the original were a verbatim copy of GameRules, and the report has **no data or training plan**.

**Useful parts:**
- DPT and camp-efficiency tables.
- The first-hit-free timing.
- The 1-gem tribute + capture exploit.
- Bump scouting with failed moves.
- Respawn blocking.
- Stepping off a camp spawn tile after capturing.
- The per-bot byte slots in shared memory.

**Wrong parts:**
- The stun-kite loop is illegal: the stuns exclude walking, and ranged moves consume the attack.
- "Cassi and Issac solo an Elk" is wrong. Issac tanks the Elk alone and dies, which also kills Cassi.
- Several timing numbers are off. For example, Tavi's Wolf clear with +3 Str shards takes about 16 turns, not 14.
- The draft memory packing overflows its fields.
- The Monolith-melter deck is inefficient.
- The plan ignores the risk of running out of fuel during the draft, and rebuilds BFS and grouping by hand when the API already provides them.
