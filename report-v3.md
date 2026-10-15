# CAMBC 2026a: Verified Notes from report-v3

This is a trimmed copy of report-v3 that keeps only the parts that hold up against `GameRules.md` and `BotAPICpp.md`. The full original is in `report-v3.original.md`.

What was removed and why:
- **Early-game timing tables (§3.2–3.4):** the numbers are wrong. The Cassi and Issac duo does not survive a solo Elk, and Tavi's Wolf clear with +3 Str shards takes about 16 turns, not 14.
- **Meta decks (§4):** speculative. The Monolith deck is inefficient.
- **Draft-memory layout (§5.1):** several fields overflow, for example gem counts and BFS distances above 255.
- **Shared-memory broadcast bytes 6–7:** the definition contradicts itself.
- **Architecture (§7):** replaced by `STRATEGY.md`.
- **Part 2:** a verbatim copy of `GameRules.md`.
- **Range-4 stun-kite loop:** illegal under the rules.
- **Tavi's late-game respec:** speculative.

Tags used below:
- **⚠ UNVERIFIED** marks a claim that still needs an engine probe (see SUMMARY §12).
- **✓** marks a claim that follows directly from the rules text.

---

## 1. Mechanics

### 1.1 Standing still: basic attack plus an "Excludes walking" spell ✓ VERIFIED in the engine (SUMMARY §12.1)
- **Claim:** "Excludes walking" blocks only ordinary movement, so a champion that stands still can make 1 basic attack and cast 1 "excludes walking" spell in the same turn.
- **Engine result:** a stationary Stellar made a basic attack and cast her 2×F nuke in the same turn, for 35 + 200 damage.
- **Holds either way ✓:** attack resets are walking-compatible and restore the attack allowance. So a ranged champion with a reset can do:
  - walk → reset → attack, or
  - attack → reset → attack.

### 1.2 Cooldown cycle ✓
- An 8 turn-end cooldown means a spell cast on turn 1 can be cast again on turns 9, 17, 25, and so on. That is a period of 8.
- If the engine counts it differently, the period is 9, which changes damage per turn by about 1.2%.
- **Read `ability.cooldown()` / `is_ready()` live and never hardcode turn counters.**

### 1.3 First hit is free; Varg shield timing ✓
- **Round order:** camp respawns → spell and ward updates → camp captures → **camp actions** → **champion turns**.
- **First hit free:** a sleeping camp can't act in the round you first hit it. If the kill takes N turns, the camp gets **N−1 attack phases**, fewer if it is stunned (✓ verified: a stunned camp skips its attack) or nobody is in range.
- **Varg's shield:** cast on turn 2, it covers the camp attack phases of rounds 3–7 and expires at the start of Varg's turn 7.
  - Against a Wolf (20 Str) it absorbs about 100 damage per cast.
  - Against an Elk (60 Str) or Monolith (200 Str), the whole 250 HP shield is used up before it expires.

### 1.4 Range-4 poke ✓ (low DPS; use it to finish kills)
- Monsters have range 3 and never chase.
- These champions have range-4 damaging spells: Stellar (both slots), Prism (both), Tavi (slot 1), Cassi (slot 0), Ryth (slot 0, ground AoE), Marcella (slot 1), and Ren (slot 0).
- Standing at Chebyshev distance 4 lets them hit a camp **without taking damage**.
- With only about 1–2 casts per 8 turns, this is slow. Use it to finish off a camp or to hit one without taking damage, not as the main way to clear.
- The radius-1 ground AoEs (Stellar slot 1, Prism slot 1, Ryth slot 0) reach targets up to distance 5.

### 1.5 Tavi: instant heal mid-turn ✓ (plausible; A/B test it)
- Buying Health shards on spawn heals by the max HP gained, and Tavi can sell at full refund on spawn.
- So **selling and rebuying Health shards on spawn heals Tavi immediately during the turn**. He can then step off spawn, or survive burst damage before turn end, without waiting for the turn-end spawn heal.
- **Constraint:** Tavi can `sell` only once per turn (from the API).

---

## 2. Champion damage-per-turn table ✓ (arithmetic re-derived)

**Formula:** DPT = Str × (1 + 1/8 if the champion has a reset) + Σ(multiplier × Focus)/8. This counts single-target damage only and ignores range and allowance limits. Shard gain is the increase in DPT per shard of that stat.

| Champion | Class | Base HP / Str / Foc | Growth (HP / Str / Foc) | Base DPT | DPT per Str shard | DPT per Foc shard | Niche |
|---|---|---|---|---|---|---|---|
| Vendetta | Melee | 800 / 70 / 100 | 100 / 5 / 10 | **78.8** | +5.63 | 0 | Any kill, including clusters, resets her cooldowns. Highest base Str. |
| Cassi + Issac | Ranged + Melee | 700/30/70 & 900/40/100 | 71/3.5/15 & 95/4.75/10 | **92.5** combined | +8.84 split | +3.75 (Cassi) | 2 bodies, 2 wards, 2 bags. **If either dies, both die.** |
| Stellar | Ranged | 750 / 35 / 100 | 75 / 3.5 / 10 | **77.5** | +3.50 | **+4.25** | Fastest at clearing with no shards. Scales off Focus. |
| Ryth | Melee | 1200 / 50 / 100 | 100 (+1 Str) / 5 / 10 | **68.8** | +5.63 | +1.25 | +1% of bonus HP as Str. AoE stun plus reset. |
| Tavi | Ranged | 750 / 35 / 100 | 75 / 5 / 10 | **66.9** | +5.63 | +2.75 | Buys shards in the field. 2.2×F stun at range 4. |
| Marcella | Melee | 1200 / 45 / 50 | 100 / 5 / 10 | **63.1** | +5.63 | +2.50 | Stun immune, so channels can't be stunned off. Tanky. |
| Prism | Ranged | 700 / 35 / 80 | 75 / 3.5 / 10 | **60.0** | +3.50 | +3.13 | +0.2 F per carried gem. Stun plus AoE. |
| Varg | Melee | 1000 / 50 / 100 | 100 / 5 / 10 | **56.3** (168.8 against 3) | +5.63 (+16.9 against 3) | +3.13 (shield) | Splash on a 3×3 area shreds grouped camps. 250 HP shield every 8 turns. |
| Ren | Melee | 900 / 40 / 100 | 100 / 5 / 10 | **55.6** (+20 per hit taken) | +5.00 | +1.56 | Reflects 0.2×F damage when hit. Stun at range 4 plus dash. |
| Vesper Vale | Ranged | 900 / 45 / 100 | 100 / 5 / 10 | **50.6** | +5.63 | 0 | +20% gold (+40% with Treasure). Tanky for a ranged champion; has a dash. |
| Willow | Ranged | 700 / 45 / 105 | 50 / 3 / 5 | **50.6** | +3.38 | +1.88 (heal) | Heals an ally for 3×F (about 315 HP). |

---

## 3. Camp efficiency ✓

| Node | HP | Str | Gold | Gems | Respawn | Gold / 1000 HP | Gems / 1000 HP | Damage taken per 100 gold (at 75 DPT) |
|---|---|---|---|---|---|---|---|---|
| Gem cluster | 500 | 0 | 0 | 24 | 50 | 0 | **48.0** | 0 |
| Gold cluster | 500 | 0 | 35 | 0 | 50 | **70.0** | 0 | 0 |
| Wolf | 1350 | 20 | 90 | 22 | 40 | 66.7 | 16.3 | ~378 |
| Elk | 2400 | 60 | 160 | 36 | 60 | 66.7 | 15.0 | ~1163 |
| Monolith | 20000 | 200 | 300 | 200 | 150 | 15.0 | 10.0 | ~17,700 |

- **Clusters are free tempo.** They give about 3× the gems per HP of Wolves or Elks and deal no damage.
- **Elk trap:** an Elk gives the same gold per HP as a Wolf but costs about **3.1× the damage per gold**. Skip Elks until you have built some items.
- **Kill order in mixed groups:** hitting any member wakes the whole group, so **kill the damaging monster first and the cluster last**. Vendetta gets two cooldown resets this way, one per kill.

---

## 4. Shared memory: per-bot slots ✓ (bytes 0–5 only)

- **Six bot instances:** Cassi and Issac take 1 draft pick but run as 2 bots. A 5-pick team that includes them therefore has **6 bot instances**.
- **One byte per bot:** give each bot its own byte, `shared_memory[idx]` for idx 0–5. Each byte is written by only one bot, so there are no write races.
  - Bits 0–1 hold the intent.
  - Bits 2–7 hold a 6-bit node id: camp groups 0–47, altars 48–55, sectors 56–63.
- **Bytes 6–7:** the report's own definition of these contradicts itself. STRATEGY.md §2.4 has the replacement layout.

---

## 5. Exploits and micro tricks

1. **Capture + 1-tick tribute ✓**
   - **Rule:** "Completion tributes your whole bag, including gems gained since. Captures resolve before channels."
   - **Setup:** a camp spawn tile lies within Chebyshev distance 1 of an altar. Stand on that tile carrying 1–10 gems.
   - **Trigger:** start a 1-tick tribute on capture tick 4.
   - **Result:** next round the capture resolves first and adds the camp's gems to the bag. Then the tribute completes and banks the whole combined bag at once.
   - ⚠ **Ren variant:** Ren's reflect kills an attacker in the middle of a tribute, and the victim's gems then get tributed with Ren's bag. This depends on reflect kills transferring the victim's gems, which is unverified (SUMMARY §12 Q7).
2. **Bump scouting ✓**
   - Moving, dashing or crystal-teleporting onto a tile with a hidden occupant returns `false`. It reveals the tile and costs nothing.
   - **Caveat:** if the tile is actually empty, you do move there, and a ranged champion then loses its attack for the turn.
3. **Aggro redirection ✓**
   - Awake monsters attack the nearest champion in range.
   - When an enemy stands closer to a sleeping Elk or Monolith than we do, hit the monster from range 3–4. It wakes and hits the enemy for 60–200 per round.
4. **Respawn blocking ✓**
   - "Any occupied spawn tile delays the entire group."
   - Park a tank on a spawn tile of an enemy-side camp to deny it.
   - Always step off **your own** camp's spawn tiles once the capture completes.
