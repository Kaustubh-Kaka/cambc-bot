// Tunable constants for Forge 4.6. Every threshold the strategy uses lives here so it
// can be tuned without touching the logic. Values come from seeded local sweeps
// against Forge, Forge 2, Forge 3, Gemforge 3, 4, 6, 7, 9 and 10 and the user's v3
// and v4 (432 games per test; see the writeup).
// Knobs marked "off" measured neutral or worse and are kept only for experiments.
#pragma once
#define FORGE_BLACKBOX 1

namespace cfg {

// Hybrid identity: platform tools read `T|round|champion|mapid|id=<map hash> ver=<n>`.
constexpr int kBotVersion = 39;

// Map-agnostic mode (STRATEGY 8r): no table keyed by map id or layout key applies (map rules, per-map overrides,
// seed table, Stellar / four-Stellar maps, kite / fight-build / disengage / team-fight / skip maps); decisions
// come from the draft's map features instead (plan.cpp classify_map; feature rules in apply_feature_rules()).
// What every bot does on a map it has never seen; off = the sprint bot's tables on known maps.
inline bool kMapAgnostic = false;          // set by World::init from kAgnosticMode
constexpr int kAgnosticMode = 1;           // 0: tables everywhere (v32), 1: agnostic everywhere (bots/agnostic), 2: agnostic on every
                                            //   layout not in kKnownLayouts (the sprint's new maps), tables on the known ones
// The 17 platform maps of 2026-10-16..18 by layout key (map_key(); maps_var variants keep it): ambush, collision, contest,
// corners, eight, elkring, expanse, fragment, interlock, lanes, monolith, packs, pilgrimage, rows, rushbait-v2, stampede, swirl.
constexpr unsigned kKnownLayouts[] = { 0xd8e0183au, 0x0211ba23u, 0xdfd81fa1u, 0xe00847c8u, 0x32ea8db5u, 0x857145aeu, 0x06fde0a1u, 0x0ecfec72u, 0x2fcb4061u, 0x1bf91842u, 0x988ee882u, 0x4735a6c6u, 0x308b755fu, 0x76970a3fu, 0xa1ee89ebu, 0xc0e4b8a4u, 0x539f961fu };
// Feature rules of the map-agnostic mode (used only with kMapAgnostic):
constexpr int kAgnHealthPlan = 0;          // health-first build (jungle, bruiser health, durability health: the table's plan on
                                            //   interlock, corners, packs, monolith, rushbait): 0 off, 1 where the spawns are at
                                            //   most kAgnHealthPlanWalk apart on foot, 2 everywhere
constexpr int kAgnHealthPlanWalk = 50;
constexpr bool kAgnTeamFight = true;       // the team fight layer on every map (off: on none, as hybrid2 on an unknown map)
constexpr float kAgnKiteDps = 100.0f;      // > 0: ranged bodies kite groups dealing at least this much (the table's 100 on expanse,
constexpr int kAgnKiteWalk = 0;            //   ambush, collision) where the spawns are more than kAgnKiteWalk apart on foot (0 = everywhere).
                                            //   8r: 100 everywhere vs off: unseen maps +43/600 (dev) and +62/480 (held out), real maps 356 vs 359
constexpr int kAgnCdWindow = -1;           // >= 0: kDmg5CdWindow everywhere (the table's 4 on contest, swirl, fragment)
constexpr int kAgnFifthStellarWalk = 100;  // the fifth pick is Stellar where the spawns are at most this far apart (pilgrimage's table: always)
constexpr int kAgnBuildPlanWalk = 46;      // the fight build where the spawns are at most this far apart (= kBuildPlanMaxWalk)
constexpr bool kAgnSim = false;            // the fight simulator (namespace sim) in agnostic mode only, i.e. on unknown maps under
                                            //   kAgnosticMode 2 (8s: dev maps +25/800 and +31/800 vs agnostic)

// ---- Hybrid: per-map rules (tools/port_hybrid.py RULES) -----------------------------------
// Keyed by World::map_id (tools/harness.py MAP_IDS); maps_var/ variants only move walls and keep their map's id.
// plan: build order for both roles (family * 10 + stat; plan[0] == kKeepPlan keeps Forge's plans); kite: -1 keeps Forge's
// kiting, 0 off; casters: 1 drafts five spell casters (Prism, Stellar, C&I, Ryth, Tavi).
struct MapRule { std::uint32_t id; int plan[6]; int kite; int casters = 0; };
constexpr int kKeepPlan = -2;
inline constexpr MapRule kMapRules[] = {
    { 545614139u, { 40, 62, 22, -1, -1, -1 }, -1 },  // interlock: 11 -> 17, 21 -> 22
    { 465933332u, { 40, 62, 22, -1, -1, -1 }, -1 },  // corners: 5 -> 9, 13 -> 18
    { 809668671u, { 40, 62, 22, -1, -1, -1 }, -1 },  // packs: 11 -> 13, 5 -> 8
    { 1619486347u, { 40, 62, 22, -1, -1, -1 }, -1 },  // monolith: 9 -> 9, 19 -> 21
    { 4224382511u, { 40, 62, 22, -1, -1, -1 }, -1 },  // rushbait-v2: 1 -> 2, 0 -> 1 (2 games each)
};

// ---- Fuel -----------------------------------------------------------------------
constexpr unsigned long long kFirstTurnMinFuel = 70000; // after map setup, act only with this much left
constexpr unsigned long long kChooseMinFuel = 25000;    // Forge 4.1: target choice and the heal-recall check stop scoring camp
                                                        //   groups below this much fuel and keep the best so far (lanes overran)

// ---- Testing -------------------------------------------------------------------
constexpr unsigned kSeed = 0;               // nonzero: jitter target scores (+-2%) for local A/B sampling
// Seed table: per map (layout key) and side, the jitter seed whose solo game finished first
// (tools/seedtable.py). Used only when kSeed is 0.
struct SeedEntry { unsigned key; int side; unsigned seed; };
constexpr bool kSeedTable = true;
constexpr SeedEntry kSeeds[] = { { 0xa1ee89ebu, 1, 5u }, { 0x0211ba23u, 0, 3004u }, { 0x0211ba23u, 1, 7u }, { 0xdfd81fa1u, 0, 17u }, { 0xdfd81fa1u, 1, 15u }, { 0xe00847c8u, 0, 3009u }, { 0x32ea8db5u, 0, 1000u }, { 0x32ea8db5u, 1, 2006u }, { 0x857145aeu, 0, 2006u }, { 0x857145aeu, 1, 14u }, { 0x0ecfec72u, 0, 1u }, { 0x0ecfec72u, 1, 1006u }, { 0x988ee882u, 0, 3007u }, { 0x988ee882u, 1, 3001u }, { 0x4735a6c6u, 0, 4009u }, { 0x4735a6c6u, 1, 2004u }, { 0x308b755fu, 0, 1002u }, { 0x308b755fu, 1, 12u }, { 0xa1ee89ebu, 0, 22u }, { 0xc0e4b8a4u, 1, 2001u }, { 0x539f961fu, 0, 20u }, { 0xd8e0183au, 0, 8009u }, { 0xd8e0183au, 1, 11007u }, { 0x06fde0a1u, 1, 6001u }, { 0x2fcb4061u, 0, 2u }, { 0x2fcb4061u, 1, 26u }, { 0x76970a3fu, 0, 7u }, { 0x76970a3fu, 1, 5003u }, { 0x1bf91842u, 0, 3004u }, { 0x1bf91842u, 1, 7012u } };

// ---- Team / memory layout -------------------------------------------------------
// Shared memory (8 bytes): bytes [0, kMaxBodies) hold each body's claimed camp group
// (index + 1, 0 = none). Byte 6 holds the round (mod 256) of the latest enemy
// sighting and byte 7 the sighting zone (x/8 + 13 * (y/8)).
constexpr int kMaxBodies = 6;
constexpr int kSightRoundByte = 6;
constexpr int kSightZoneByte = 7;

// ---- Draft (draft.cpp) ------------------------------------------------------------
// 3 picks: Cassi & Issac, Ren, X.  4 picks: Cassi & Issac, Ren, Varg, Ryth.
// 5 picks: Cassi & Issac, Ren, Varg, Ryth, Y.  X = Stellar (Ryth / Varg / Marcella / Vendetta
// measured equal or worse there); Y = Marcella.
constexpr int kDraftThree = -1;             // -1 = Stellar; else a champion_draft id (0 ryth, 2 vendetta, 6 marcella, 9 varg, 10 tavi)
constexpr int kDraftFifth = 6;             // Marcella (+6.5 points vs Stellar over 384 five-pick games); -1 = Stellar
constexpr bool kStellarFifthMapTable = true;  // Stellar fifth (not Marcella) on the listed maps (layout key)
constexpr unsigned kStellarFifthMaps[] = { 0x308b755fu }; // pilgrimage
constexpr bool kDraftTavi = false;          // off (-8 points): Tavi instead of Stellar, as Gemforge 3/4 draft

// ---- Draft plan (draft.cpp, plan.cpp): Forge 4.2 -----------------------------------
// The draft bot sees the whole map and its first turn has 10x fuel. It classifies the
// map, adapts the picks and writes the plan into the 1,024-byte draft memory before each
// pick (the engine refuses the write after it); every champion reads the plan at startup
// and classifies the map itself only if the memory holds none.
constexpr float kEasyGemDps = 200.0f;       // a gem camp group without a monolith is takeable below this total camp damage
constexpr int kGoldRaceVesper = 4;          // gold race (no takeable gem camp) without monolith gem camps (stampede): draft
                                            //   Vesper Vale (+20% gold) as this pick; stampede 32 -> 45 of 48 on fresh seeds
constexpr int kFifthStellarMaxWalk = 100;   // Forge 4.4: the fifth pick is Stellar (not Marcella) when our spawn is at most this
                                            //   many tiles from the enemy's on foot (Marcella kept on the long maps: ambush, pilgrimage)
constexpr int kFourStellar = 0;             // four-pick maps: Stellar instead of 1 Ryth, 2 Varg, 3 Ren (0 = off)
constexpr bool kFourStellarMapTable = true; // ... only on the listed maps (layout key)
constexpr unsigned kFourStellarMaps[] = { 0x539f961fu, 0x2fcb4061u };  // swirl, interlock (58 of 62 top-16 drafts there have Stellar)
constexpr bool kSpawnFightIgnore = true;    // touching spawns (rushbait_v2): ignore enemies standing on their own spawn,
                                            //   where they heal; ends the border stalemate (28 -> 48 of 48 on fresh seeds)
constexpr bool kSpawnFightIgnoreAll = true;  // Forge 4.6: ... on every map, not only where spawns touch. Against a passive bot 2 of
                                            //   16 swirl games stalled: bodies with gems swapped between banking at the altar 3 tiles
                                            //   from the enemy spawn and backing off from the enemies resting there. Full pool: +8, +2,
                                            //   +8 (4-pick maps) and +6 (over Forge 4.5, seeds 29-32); swirl +8, -1, +5, +4

// ---- Wards (vision.cpp) -------------------------------------------------------------
// Idea from cambc-bot (Kaustubh-Kaka), our own code: Forge never placed its ward. A ward
// adds 6 tiles of vision for its owner only. Every kWardEvery rounds (staggered by slot)
// a body moves its ward to the legal tile in one of the 8 directions that reveals the most
// tiles it cannot see now, bush tiles counting extra and the side towards the enemy 1.5x.
inline bool kWards = true;
inline int kWardEvery = 6;
constexpr unsigned long long kWardMinFuel = 40000;
constexpr float kWardMinGain = 5.0f;
constexpr float kWardBushWeight = 1.0f;     // extra score per newly seen bush tile
constexpr float kWardEnemyBias = 1.0f;      // no lean towards the enemy spawn (1.5 with open-ground scoring lost farming races)
constexpr bool kWardBushOnly = true;        // Forge 4.3: place the ward to reveal bush tiles (ambush cover) only, not open ground
constexpr bool kWardNoContest = false;      // enemies more than 8 tiles away (seen through the ward) do not mark camps as contested

// ---- Candidates for Forge 4.3 (off) ------------------------------------------------
constexpr bool kLiveCampState = false;      // Gemforge 14: a camp is awake when the engine says so, not by "hit within 2 rounds or damaged"
constexpr bool kFastCapture = false;        // Gemforge 15: after the final kill, a body that can still move steps onto the reward
constexpr int kFastCaptureTeamSize = 3;     // Forge 4.5: ... but only on maps with this many picks a team (0 = never). Fast capture
                                            //   splits by map (expanse +12/+30/+12, collision +6/+5/+6, fragment +7/+1/+4, packs
                                            //   -4/-3/-2; rows -54, eight -11 over seeds 9-20); on the 3-pick maps it won all six seed
                                            //   sets (+21, +33, +20, +11, +6 of 192 games; +12 of 224 on seeds 29-32 with Gemforge 15)
constexpr float kClusterBrawl = 1.0f;       // on monolith gold races (contest), a body's score for its buddy's camp (slots 0-1, 2-3,
                                            //   4-5) is multiplied by this: grouping won contest 10/12 from 1/12 on tuning seeds

// ---- Health management ----------------------------------------------------------
inline float kRecallHpFrac = 0.30f;      // recall below this fraction of max HP
constexpr float kLinkedRecallHpFrac = 0.38f; // Cassi & Issac die together: recall earlier
inline int kRecallSafeDist = 7;           // a recall starts only with no visible enemy this close (17 Oct ladder: 10;
                                             //   casters reach 4 tiles and walk 5 during the channel)
inline int kRecallMemoryRounds = 0;       // ... nor one seen this many rounds ago that could be this close by now (0 = off)
constexpr int kRacePlanAlt = 0;             // race-build plan: 0 default (Jungle, Monster, Treasure, Durability), 1 Power first, 2 Treasure first,
                                             //   3 Jungle + Monster Health + Power + Durability Health, 4 Jungle, Monster, Power, Treasure
constexpr bool kTeamGems = true;  // Hybrid v27: team carried gems, bank once the team can win. Forge:          // bytes 6-7 carry the team's total carried gems (instead of the unused sighting);
                                             //   once banked + carried reaches the win, every bag banks
constexpr bool kCassiHealthFirst = true;   // Cassi's first emblem is Bruiser Health (1,056 HP) on every map
inline float kUnseenEngageWeight = 0.0f;  // engage decisions count each enemy out of sight that could have walked into the fight
                                             //   with this weight (1 if seen within kEngageMemoryRounds); 0 = off
constexpr bool kCampModel2 = false;        // camp fights: splash and radius-1 spells hit every member next to the target, Varg's shield soaks
inline int kSquadMonoRounds = 0;         // monolith races (contest): every body follows the squad leader's camp for this many rounds
                                             //   (ladder: the opening fight in the middle decides contest; we arrived one by one)
inline int kUnseenOpening = 0;           // ... never-seen enemies count only up to this round (0 = always)
inline int kUnseenMaxAge = 0;            // ... seen ones only this many rounds after their last sighting (0 = always)
inline int kEngageMemoryRounds = 0;       // engage decisions also count enemies seen this many rounds ago, out of sight now (0 = off)
// Fog prior (STRATEGY 8s; tools/sim_terrain.py fog): enemies near me that I cannot see, expected = (enemies not accounted
// for) x rate(share of the walkable tiles within 8 my vision misses), fitted on 45k simulator decisions with the replays'
// true positions (rate 0.05 per enemy in the open .. 0.375 at 60%+ hidden; 2+ unseen enemies within 8: our deaths over
// 6 rounds 0.20 vs the simulator's 0.08). Both off.
constexpr bool kFogEngage = false;        // the engage rule counts each enemy out of sight that could be in the fight with
constexpr float kFogEngageMul = 1.0f;     //   weight min(1, rate x kFogEngageMul) (kUnseenEngageWeight's slot, by terrain)
constexpr bool kSimFog = false;           // the simulator adds one phantom enemy: the strongest one it knows, damage and health
constexpr float kFogMul = 0.5f;           //   x the expected count x kFogMul (capped at kFogCap), kFogDist tiles from my bodies
constexpr float kFogCap = 1.5f;           //   (offline, x0.5 at 4 tiles: deaths calibrated where fog is high, net r 0.18 -> 0.19)
constexpr int kFogDist = 4;
constexpr int kShareByBodies = 0;           // target value is shared by every body claiming the group, not only the ones the
                                            //   fight needs: 0 off, 1 everywhere, 2 race maps only (spawn walk > kBuildPlanMaxWalk)
inline float kCampMarginFrac = 0.20f;    // keep this much HP after a planned camp fight
constexpr int kLowHpFarmDist = 12;          // low HP: keep farming harmless camps this close
constexpr bool kRecallAwakeOnly = false;    // off: recall evasion steers only from camps hit lately
constexpr bool kFixEscape = true;           // low-HP escape steers from camps that can hit (awake / damaged
                                            // attackers), never from clusters or sleepers (+1.9 points)

// ---- Capture-overlap recall (idea from Gemforge 3) ----------------------------------
// The 5-round capture and the 5-turn recall can run at the same time. A body that
// wants to go home after a capture starts the recall one turn after first standing on
// the reward, and cancels it the turn before it lands if the reward is still pending.
// Worth +13 points on its own against the original Forge.
constexpr bool kCaptureRecall = true;
inline float kCaptureRecallHp = 0.9f;    // home is wanted below this HP fraction (0.6 -> 0.9: +3.7 / +1.6)
constexpr int kCaptureRecallBag = 20;       // ... or with this many gems when the home altar is the shorter trip
constexpr bool kCaptureHoldLowHp = false;   // off (neutral): low HP on a reward tile finishes the capture first

// ---- Gems / tribute -------------------------------------------------------------
inline int kTributeAlways = 110;         // carrying this many gems: go tribute now
inline int kTributeNearbyDist = 7;       // tribute small bags if an altar is this close
inline int kTributeNearbyMin = 20;       // ... and we carry at least this many gems
constexpr int kTributeDetourSlack = 6;      // altar counts as "on the way" within this detour
constexpr bool kStickyTribute = true;      // ... and stays on the way while I walk there (no target / tribute flip-flop)
constexpr float kTributeBase = 1000.0f;     // tribute when gems >= base + per_tile x altar distance
constexpr float kTributePerTile = 3.0f;     //   (base 1000 = off; distance-scaled bags measured worse)
constexpr bool kSafeTribute = false;        // off: skip tributes a stun / lethal burst could break
constexpr bool kTributeBail = true;         // cancel a tribute the damage being taken would not let finish

// ---- Shopping -------------------------------------------------------------------
inline int kShopGoldBase = 150;          // recall to shop with this much gold ...
constexpr int kShopGoldPerTile = 3;         // ... plus this per tile of distance to spawn
constexpr int kShopGoldWhenLow = 60;        // when already low on HP, shop with less
constexpr int kAltarLockMinRound = 40;      // start carrying an altar lock after this round
constexpr int kEndgameLockScore = 750;      // enemy score at which we pre-lock altars on their side
// Build order: emblems as family * 10 + stat (stat 0 = main stat, 2 = health), -1 ends.
// Families: 0 monster, 1 power, 2 durability, 3 treasure, 4 jungle, 5 home, 6 bruiser.
constexpr int kMeleePlan[6] = { 40, 0, 30, 20, -1, -1 };   // jungle, monster, treasure, durability
constexpr int kCasterPlan[6] = { 40, 0, 30, 20, -1, -1 };
constexpr int kMeleeRepeat = 10;            // then power emblems of the main stat, forever
constexpr int kCasterRepeat = 10;
constexpr bool kShopPlanGF = false;         // off (-1.6 points): Gemforge 3/4 order (Power early, Bruiser Health)
// Ladder builds (17 Oct, from the item inventories of the top six teams' replays): every top
// team buys Health (a Durability or Bruiser emblem of Health) and Power emblems of the main
// stat; none buys Monster or Treasure early, and nobody went without Health as we do.
// 0: the plan above. 1 (Intercontinental Fish): Power emblem of the main stat, Durability
// emblem of Health, then Power forever; Ren, Ryth and Marcella open with a Bruiser emblem of
// Health instead of Power. 2 (Mite): Jungle and Durability emblems of the main stat, a Bruiser
// emblem of Health, then Power.
constexpr int kBuildPlan = 1;
constexpr bool kFocusRenTavi = true;       // Ren and Tavi build Focus (their stun nukes and Ren's retaliation scale with it)
constexpr int kRepeatHealthEvery = 0;       // after the plan: an emblem of Health after every this many of the main stat (0 = never; Quantom, Shawn: 1)
constexpr int kBuildPlanMaxWalk = 46;        // the build plan only where the spawns are at most this far apart on foot (0 = everywhere):
                                            //   locally it won the fight maps (swirl, fragment, elkring, collision) and lost the race maps
// Kiting (17 Oct, how Mite, procless and Sneaky Bush Campers clear stampede's block and the
// top teams farm contest's monoliths): spells reach 4 tiles, camps strike only within 3. A body
// with a ranged damaging spell stands at distance 4 or more from every live attacker of the
// group, casts from there and basic-attacks only harmless members in reach: no camp damage.
constexpr bool kKite = true;
constexpr float kKiteMinGroupDps = 300.0f;  // groups dealing at least this much (three elks, a monolith, stampede's block)
constexpr bool kKiteMonolith = false;       // ... monoliths included
constexpr bool kKiteRangedOnly = false;     // ... by ranged bodies only, except on the kiting project (expanse: a lone Stellar kites
                                            //   the 120-gem elk groups as Sneaky Bush Campers' does; Ryth and Marcella must not)
// kKiteMapTable: on the listed maps (layout key, as in the seed table) ranged bodies kite every group
// dealing at least min_dps. Kiting groups of 100+ by ranged bodies everywhere (k100r): solo expanse
// 551 -> 465, ambush 624 -> 576; local pool 795 against 820: collision +10, ambush +5, expanse +3, but
// pilgrimage -20, swirl -7, eight -5, packs -5, corners -4. Elsewhere kKiteMinGroupDps applies.
struct KiteMap { unsigned key; float min_dps; };
constexpr bool kKiteMapTable = true;
constexpr int kKiteOwnHalfSlack = -1;        // >= 0: no kiting of groups this much closer to the enemy spawn than to ours (-1 = off)
constexpr KiteMap kKiteMaps[] = { { 0x06fde0a1u, 100.0f }, { 0xd8e0183au, 100.0f }, { 0x0211ba23u, 100.0f } }; // expanse, ambush, collision
// kFightBuildMapTable: maps (layout key) that get the fight build (kBuildPlan, Ren / Tavi Focus,
// kCassiHealthFightOnly's Health) although their spawns are far apart on foot: race maps where the
// ladder games are decided in contact (v20 against the top 15: solo pace would have won 13 of 15 on
// monolith and 14 of 15 on lanes; the contact games went 2 and 5 of 15; pilgrimage: contact by round
// 70-98 in the middle with nothing banked, 129 deaths against their 50 in nine games, 1 won of 10).
constexpr bool kFightBuildMapTable = true;  // Hybrid v31: fight build on FIGHT_BUILD maps. Forge:
constexpr unsigned kFightBuildMaps[] = { 0x308b755fu, 0xc0e4b8a4u };  // Hybrid v31: pilgrimage, stampede. Forge: // monolith, lanes, pilgrimage
constexpr bool kKiteProject = true;        // stampede-like maps (gold race, no monolith): kiting bodies take the big gem group
constexpr bool kKiteDraft = true;          // ... and the draft picks five spell casters there (Mite: Prism, Stellar, C&I, Ryth, Tavi)
constexpr bool kKiteSplit = true;          // ... every kiting body joins its capture (360 gems: 72 each, 8-turn tributes instead of one 36-turn one)
constexpr int kKiteBankGems = 50;            // ... and a kiting body carrying this many gems goes to tribute (0 = off)
constexpr bool kKiteFocus = true;          // ... and kiting bodies there build Focus

// ---- Target selection (brain.cpp score_group) -------------------------------------
inline float kGoldWeightEarly = 0.25f;   // value of 1 gold relative to 1 gem (early)
inline float kGoldWeightLate = 0.10f;    // ... late game
inline int kGoldWeightSwitchRound = 350;
inline float kFreshBonus = 1.0f;          // score multiplier for groups not killed yet ...
constexpr int kFreshBonusRounds = 200;      // ... before this round
inline float kTargetStickiness = 1.25f;  // a new target must score this much better
constexpr bool kFastAoe = true;             // area-spell tile search by stamping each target's 3x3 area once (was ~70,000 fuel on big groups)
inline float kHealTripWeight = 0.5f;     // camp damage costs (damage / max HP) x (recall + walk back)
constexpr float kContestedPenalty = 0.85f;  // score multiplier near recent enemy sightings (your v4: 0.45 -> 0.85; see below)
constexpr int kEnemyMemoryRounds = 12;      // remember enemy sightings this long
constexpr float kMonolithMinDps = 330.0f;   // only farm monoliths with this much DPS
constexpr float kRewardBonus = 1.0f;        // off: extra multiplier for a reward waiting to be captured
constexpr float kPartnerBonusCassi = 1.0f;  // off (Gemforge 3 pairing, -3 points with the swap below):
constexpr float kPartnerBonusIssac = 1.0f;  //   Cassi / Issac prefer each other's camp
constexpr bool kLinkedCaptureSwap = false;  // off: Issac leaves a shared kill's capture to Cassi
constexpr bool kCassiFollow = false;        // Cassi farms the group Issac claims (the pair meets enemies together)
constexpr bool kCassiNoInitiate = false;    // Cassi only joins fights allies are already in
inline int kCarryCapture = 3;            // other bodies leave a capture to the carry fighting the group: 1 Varg, else Stellar; 2 Cassi; 3 Cassi and Stellar
                                            //   (splash and area spells turn gold into camp damage); 2 Cassi (700 HP, no gold otherwise)
constexpr int kCarryCaptureDist = 3;        // ... when it stands this close to the group
constexpr int kCarryCaptureMaxWalk = 46;     // ... only where the spawns are at most this far apart on foot (0 = everywhere; local pool:
                                            //   Cassi's captures and Health won the fight maps and lost the races)
constexpr bool kStellarHealthFirst = false;  // Stellar too (750 HP; 62 of our 244 deaths in 45 v20 top-team games, 42 in our own half)
constexpr bool kCassiHealthFightOnly = true; // kCassiHealthFirst only where the build plan applies (kBuildPlanMaxWalk)

// ---- Squads for dangerous camps ---------------------------------------------------
inline float kRecruitCost = 6.0f;        // turns charged per missing helper (an ally already claims it)
inline float kRecruitCostAlone = 15.0f;  // ... when nobody else claims it yet
constexpr int kRallyNearDist = 6;          // an ally this close (on foot) to the group counts as present (ranged bodies hold
                                            //   at their range + 1 = 5, so at 4 they never counted: rows, three bodies rallied
                                            //   15 rounds at a wolf group and gave up)
inline int kRallyEarlyEta = 6;           // a melee tank may open if helpers are this many turns out
inline int kRallyMaxWait = 15;           // wait this long for helpers at a dangerous camp ...
constexpr int kRallyMaxWaitCaster = 10;      // ... ranged bodies, which cannot open the fight (15 -> 6: +4.2)
constexpr bool kRallyTimerOnArrival = true; // the rally wait counts from arrival at the group, not from choosing it
constexpr bool kRallyNeedMin = true;       // rally and front-line checks need the bodies the fight needs, not every claimant
constexpr int kRallyMaxApproach = 60;       // ... and a rally (walk included) gives up after this many rounds
constexpr int kRallyGiveUpRounds = 30;      // ... then skip that camp for this long
constexpr int kRangedNoTank = 2;            // wait for a front line on squad camps: 0 off, 1 Cassi, 2 all ranged
constexpr bool kNoTankTies = false;         // ... an ally at equal distance also counts as the front
constexpr float kNoTankMinStrength = 50.0f; // ... only against hard hitters (elk 60, monolith 200; wolves 20)
constexpr float kRangedShare = 1.0f;        // off (-6 points at 0.3): ranged share of camp damage beside allies
constexpr bool kIdleRecall = false;         // off (-3.7): go home while waiting out a long respawn
constexpr int kIdleRecallGold = 60;

// ---- Fighting champions (fight.cpp) ---------------------------------------------
// Local battle advantage = (our HP x our 5-turn damage) / (their HP x their damage),
// counting allies within 6 tiles (or already in contact) and enemies within 8.
constexpr float kEngageAdv = 1.4f;          // engage when the advantage is at least this
constexpr float kEngageMinHp = 0.4f;        // ... and I have this much HP left
constexpr float kAssistAdv = 0.8f;          // join an ally already in a fight at this advantage (v39: 1.0 -> 0.8, 8u)
constexpr float kCasterEngageAdv = 1.4f;    // ranged bodies (never engaging cost 7 points)
constexpr float kCasterAssistAdv = 0.8f;
constexpr float kEngageGap = 3.0f;          // chase engage targets at most this many tiles beyond my range
constexpr float kEngageGapCaster = 3.0f;
constexpr float kRetreatAdv = 0.5f;         // back off when the advantage is below this (v39: 0.7 -> 0.5, arena self-play 8u)
constexpr int kRetreatRadius = 6;           // ... and an enemy is this close
inline int kDmg5CdWindow = -1;          // >= 0: in the 5-turn exchange estimate, spells back within this many turns count in full ...
constexpr float kDmg5CdFrac = 0.5f;        // ... and spells further away with this weight (-1 = only ready spells count)
inline int kBurstCdReady = 0;           // next-turn burst counts enemy spells with at most this cooldown left
inline bool kKillTwoTurns = true;      // secure kills that take two turns (basic attack the second) if I survive both
constexpr float kDangerFrac = 0.85f;        // retreat if next-turn enemy burst >= this x my HP
constexpr float kLinkedDangerFrac = 0.6f;   // Cassi / Issac (they die together)
constexpr int kRichGems = 50;               // carrying this many gems: avoid even fights
constexpr bool kNoFreeHits = true;          // even fight: fight back or leave range, never ignore hits
constexpr bool kCampThreatInFights = false; // off: count awake camps in danger / battle checks
inline int kGhostRounds = 0;             // off (fewer deaths, fewer wins): remember unseen enemies
constexpr int kKillChaseLimit = 2;          // give up "secure kill" on one enemy after this many turns (+1.4)
constexpr bool kRetreatHitFirst = true;     // melee retreat: strike an adjacent enemy before stepping away
constexpr bool kRetreatDash = true;         // retreat: dash (+ walk) when that lands somewhere clearly safer
constexpr bool kRetreatCampAware = true;    // retreat tile choice also avoids awake camps' reach
                                            //   (the three retreat changes together: +2.3, deaths -15%)
constexpr bool kSafeMoves = true;           // never walk / dash onto a tile where the visible enemies'
                                            //   next-turn burst nearly kills me (+1.4, deaths -18%)
constexpr unsigned long long kRetreatMinFuel = 12000; // retreat tiles are only scored while this much fuel is left
constexpr bool kCasterNoPoke = false;       // off (-2.3): ranged bodies leave poke range instead of trading
constexpr float kSquishyAwayHp = 0.0f;      // off (-3.4 at 0.6): wounded ranged bodies keep away from enemies ...
constexpr int kSquishyAwayDist = 5;         // ... closer than this
constexpr int kStandoffRounds = 10;         // Forge 4.1: stop backing off from enemies that hover this long (the rushbait_v2
                                            //   stalemate: spawns touch, both sides back off for 2,000 rounds; no game changed on the rest)
constexpr bool kStandoffTouchingOnly = false; // the standoff breaker only where the spawns touch (rushbait_v2, what it was made for):
                                            //   on contest it walked our bodies into the enemy's five-stack (ladder replays, 17 Oct)
constexpr bool kMonoRaceHalf = false;       // monolith races (contest; ladder replays: 63-92 of our deaths a game, two thirds within
                                            //   8 tiles of the middle): skip camp groups nearer the enemy spawn than ours ...
constexpr int kMonoRaceHalfSlack = 0;       // ... by more than this
// Squad mode (cambc-bot / top-team clustering, ported from dev bot f49): until kSquadRounds every
// body farms the camp its squad leader claims, so the team fights together. Off when 0.
inline int kSquadRounds = 0;             // squad mode lasts until this round
inline int kSquadMaxWalk = 45;           // ... on maps whose spawns are at most this far apart on foot
constexpr bool kSquadNoLinked = true;       // the leader is the first Ren / Varg / Ryth body (not Cassi & Issac)
inline bool kSquadSplit = false;         // ... and every body joins the squad's captures (the gold is split, so everyone shops)

// ---- Ideas from Gemforge 6 and its parent, the user's v3 ---------------------------------
// Measured on Forge 2 against Gemforge 6, the user's v3 and Gemforge 4 (432 games each):
// stepped banking +10.0 points, the stall guard +6.0, both together +12.1; distress
// calls add nothing to the win rate on top of those two but raise the average gem
// margin by 28 and do best against Gemforge 6 (+4.9 there).
constexpr bool kBankSteps = true;           // also bank 40 gems within 10 tiles, 60 within 20, 100 within 35
constexpr bool kStallGuard = true;          // 3 idle farming turns next to an unseen live target: skip it 15 rounds
constexpr bool kDistress = true;            // a body retreating from a lost fight flags its claim byte (bit 7) ...
constexpr int kDistressRange = 10;          // ... and visible allies within this range walk to it
constexpr int kDistressRounds = 6;          // ... for at most this many consecutive rounds
constexpr float kDistressMinHp = 0.5f;      // ... if they have this much health and carry < kRichGems
constexpr bool kFirstEmblemShop = false;    // off (neutral): flat kShopGoldBase until the first emblem

// ---- Ideas from Gemforge 7, and what Forge 3 adds on top ------------------------------------
// Measured against Gemforge 7, Gemforge 6 and the user's v3 (432 games each): scouting
// plus camp casts (Gemforge 7's selected pair) +1.4 points; adding champion casts, which
// Gemforge 7 tested but left out, another +3.7 (Stellar: kills 0.70 -> 1.33 a game,
// deaths 0.60 -> 0.34); the endgame flush another +1.9.
constexpr bool kScoutHidden = true;         // approach an unseen camp to 1 tile, not attack range (walls / bushes hide it)
constexpr bool kCampCastFirst = true;       // ranged body outside basic range: cast a ready spell that reaches the camp instead of stepping
constexpr bool kChampCastFirst = true;      // ... the same against enemy champions
constexpr bool kStandFight = true;          // fighting champions: no step while something can be hit from here (ranged: a basic
                                            //   attack on any listed enemy; anyone: a ready walk-excluded damage spell; melee: an
                                            //   adjacent enemy). Engage turns chased the primary: 57% hit nothing (local, eight)
constexpr int kShopMaxBag = 100000;          // carrying at least this many gems: no shopping trip (bank first)
inline int kEndgameFlushScore = 800;     // once the team has banked this much, bank every bag ... (900: +1.4, 800: +1.9)
constexpr int kEndgameFlushMinGems = 10;    // ... of at least this many gems ...
constexpr int kEndgameFlushDist = 30;       // ... within this many tiles of an altar
constexpr bool kOneResponder = false;       // off (-1.4): distress answered only by the nearest healthy visible ally
constexpr bool kActiveAllies = false;       // off (-2.3): battle estimate ignores allies that are channelling
constexpr float kPokeTolerance = 0.0f;      // off (-2.5 at 0.15): healthy melee bodies ignore small pokes
constexpr bool kPowerFirstNoElk = false;    // off (-0.7; rows got worse): Power before Jungle on maps without elk
constexpr int kNoElkPlan[6] = { 10, 40, 0, 30, 20, -1 };   // power, jungle, monster, treasure, durability

// ---- Ideas from your v4 and Gemforge 8-11, and what Forge 4 adds -------------------------
// Measured on Forge 3 against Gemforge 9, 7 and 6 (432 games each): v4's contested-camp
// penalty 0.85 (above) plus no shared-zone penalty (Gemforge 9) +7.9 points; the heal
// recall on top another +6.7 (rows from side A, elkring, monolith and interlock gained most).
constexpr float kSharedSightPenalty = 1.0f; // off (Gemforge 9): no extra 0.8 near the team's coarse shared enemy sighting
inline float kRecallHealHp = 0.7f;       // below this HP with no gems, recall to heal when the best target from home
inline float kRecallHealGain = 1.25f;    //   at full HP scores this much better than the best target now
constexpr unsigned long long kRecallHealMinFuel = 20000; // skip the heal-recall check on a turn with less fuel left than this
constexpr bool kRallyWalkEta = true;        // rally: count helpers as near / coming by walking distance, not Chebyshev
                                            //   (+1.3 on Forge 3, -1.8 on the 0.85 base: neutral; kept as tested)
constexpr bool kRecallTravel = false;       // off (-5.1): recall when home is clearly the shorter way to a far target ...
constexpr int kRecallTravelSlack = 4;       // ... by more than the 5-turn recall plus this many tiles
constexpr bool kUrgencyPriority = false;    // off (+3.0, not significant; rows -10 of 48): Gemforge 8's turn order -- a
                                            //   finishing tribute acts first, then bodies below 45% HP, then melee
constexpr int kPressureFlushEnemy = 0;      // off (untested here; Gemforge 10: 900): the flush also runs once the enemy
constexpr int kPressureFlushOurs = 650;     //   has banked this much and we have banked at least this much
inline bool kLethalSpellFirst = false;   // off (no winner changed in 432 games): Gemforge 11 -- first cast a targeted
                                            //   spell the engine predicts will kill a visible enemy

// ---- Correctness fixes (found while comparing with Gemforge 4) ------------------------
constexpr bool kFixReset = true;            // an attack reset clears the "attacked" flag, so the second
                                            //   swing actually happens (Forge bug; +6 points)
constexpr bool kFixActions = true;          // live-target checks, stun restrictions and channel guards
                                            //   on every action (no measurable effect; kept for safety)

// ---- Team fight layer (invisibleAgain, STRATEGY 8m) ------------------------------------
// The top team wins fights 5-6 kills per death however they start; Forge's bodies decide alone and back off
// mid-fight (v29: 0.41-1.11). On the listed maps every body follows one shared fight record in bytes 6-7
// (focus enemy type, round stamp, fight zone): bodies near a live fight commit to it (engage down to
// kTeamCommitAdv, retreat only from near-lethal burst), hit and stun the shared focus, and healthy bodies out
// of sight walk to it. The team's carried gems (kTeamGems) are then read from the allies' bags directly.
constexpr bool kTeamFight = true;
constexpr unsigned kTeamFightMaps[] = { 0x0211ba23u, 0xdfd81fa1u, 0xe00847c8u, 0x32ea8db5u, 0x857145aeu, 0x0ecfec72u, 0x2fcb4061u,
                                        0x1bf91842u, 0x988ee882u, 0x4735a6c6u, 0x308b755fu, 0xa1ee89ebu, 0xc0e4b8a4u, 0x539f961fu };
                                            // every map but ambush, expanse and rows (no contact there)
constexpr bool kTeamShare = false;         // share the fight record in bytes 6-7 (off: each body focuses on its own; team gems and
                                            //   distress as before)
constexpr unsigned kTeamShareSkipMaps[] = { 0u };  // kTeamShare stays off on these maps (layout key; 0 = none)
constexpr bool kTeamCommit = false;         // off (local vs larp23: deaths 7.0 -> 12.5 a game, wins 168 -> 138/308)
constexpr float kTeamCommitAdv = 0.5f;      // in a live team fight: keep engaging down to this advantage
constexpr float kTeamDangerFrac = 0.98f;    // ... and retreat only when the next enemy turn could kill (C&I: kLinkedDangerFrac)
constexpr int kTeamFightAge = 3;            // a posted fight stays live this many rounds
constexpr bool kTeamJoin = false;           // healthy bodies out of sight of a live fight walk to it
constexpr int kTeamJoinDist = 12;           // bodies within this many tiles of a live fight join it
constexpr float kTeamJoinMinHp = 0.4f;      // ... with at least this much health
constexpr int kTeamJoinMaxGems = 80;        // ... and fewer gems than this
constexpr float kFocusLinkedBonus = 1.7f;   // focus choice: Cassi / Issac count this much more (one kill takes both)
// Target value (damage study 2026-10-18, summaries v30+: our damage per kill 3.4k vs Fish 1.3k; we hit Issac (900 HP)
// 2.4x more than Cassi (700) and put 23% of our damage into Ren, whose passive reflects it). kTargetScore orders every
// target choice (engage order, basic attack, spells, answer poke, leftover attacks) by kill value per health:
// (1 + gems/30) / health, channellers x3, Cassi / Issac x kLinkedTargetMul (the lower one of the pair comes first),
// Ren x kRenTargetMul.
constexpr bool kTargetScore = false;
constexpr float kLinkedTargetMul = 2.0f;
constexpr float kRenTargetMul = 0.6f;
// Arena micro switches (tools/arena.py, STRATEGY 8t; 0 = the code as before). kTargetRule replaces the target value in
// every target choice (engage pick, focus pick, the order of attacks and spells, leftover attacks): 1 damage per health
// (threat / health: remove the most damage per hit), 2 lowest health, 3 nearest, 4 ranged bodies first (then lowest
// health); Cassi / Issac count double in 1, 2 and 4 (one kill takes both bodies), channellers x3 and gems as before.
constexpr int kTargetRule = 0;
// kPriorityRule: the team's turn order (set_priority; off = draft order): 1 melee first, 2 ranged first, 3 bodies with a
// stun ready first.
constexpr int kPriorityRule = 0;
// kSpellOrder: 1 single-target damage before the stun, 2 the area spell first when it hits 2+ champions.
constexpr int kSpellOrder = 0;
// kArena (tools/arena.py only, never on a real map): the draft reads both lineups from the arena map (pick masks as holes
// on the border rows) and the champions fight: 1 brawl (engage the best target in sight, never retreat), 2 our real
// fight rules (handle_champions), both walking at the enemy otherwise; each body reports its health at kArenaReport.
// 3 = the mini-game: the normal bot on an arena map with camps (default draft when the map carries no lineup), reporting
// the team's banked gems and its own bag at kArenaGameReport.
constexpr int kArena = 0;
constexpr int kArenaReport = 68;
constexpr int kArenaGameReport = 448;
// kFightPolicy 1: in contact (nearest enemy within 5) the top-10 teams' movement tree (kSimOppModel 1, tools/opp_model.py,
// 8p) decides engage / hold / retreat instead of the threshold rules: strength = health x damage per turn within 5;
// even or behind (own / foe <= 1.14): adjacent hold, below 45% retreat, melee retreat, ranged hold; ahead: below 27.5%
// retreat, below 40% or adjacent hold, melee engage, ranged hold. A kill in reach is still taken first.
constexpr int kFightPolicy = 0;
// kDraftSwap (arena 8t: brawl strength per pick is additive, no counters; Stellar > Ryth > Varg > Willow > Prism ~ Marcella ~
// Tavi > Ren > Vesper > C&I > Vendetta): champion_draft kDraftSwapFrom is replaced by kDraftSwapTo in every lineup (two slots;
// -1 = off; ryth 0, vesper 1, vendetta 2, C&I 3, stellar 4, prism 5, marcella 6, willow 7, ren 8, varg 9, tavi 10).
constexpr int kDraftSwapFrom = -1, kDraftSwapTo = -1;
constexpr int kDraftSwap2From = -1, kDraftSwap2To = -1;
// kDangerPlace (tools/aggro.py, 8t): platform contact and PvP deaths peak where a cell's Chebyshev distance to the enemy
// spawn is ~0.45 of the spawn separation (5.2 deaths / 1000 champion-rounds vs 0.6 on our side); danger(r) = tent around
// 0.45 (zero beyond +-0.35). Group score x (1 - kDangerPlaceK * danger * frag): 1 frag = 1 ranged, -0.5 durable melee
// (Varg, Ryth, Ren, Marcella), 0 others; 2 frag = 1 for everyone; 3 frag = 1 ranged, -1 durable melee.
constexpr int kDangerPlace = 0;
constexpr float kDangerPlaceK = 0.3f;
// kCasterRange4: ranged bodies with a damage spell of range 4 approach their target only to 4 tiles (spell range),
// never to 3 for a basic attack (our Cassi / Stellar are the frontmost body in 25-30% of contact rounds, Fish's 16-17%).
constexpr int kCasterRange4 = 0;
// kPokeStand: under poke while even or ahead (own advantage >= kPokeStandAdv) and above half health, engage the nearest
// enemy instead of leaving poke range.
constexpr bool kPokeStand = false;
constexpr float kPokeStandAdv = 1.0f;

constexpr bool kDisengage = true;           // after backing off from champions, keep away: for kDisengageRounds no camp target
constexpr int kDisengageRounds = 10;        //   within kDisengageRadius of where the enemies were (bodies stepped out of reach, lost
constexpr int kDisengageRadius = 9;         //   sight of the enemy and walked straight back to their camp: chip damage, deaths)
constexpr unsigned kDisengageMaps[] = { 0x539f961fu };  // swirl only (variants 0-9 x 3 opponents: swirl 21 -> 38 of 66; on the
                                            //   other 13 contact maps 487 -> 417: stepping away hands the camps over)

// ---- Fight simulator (invisibleAgain, STRATEGY 8o) -------------------------------------
// Replaces the advantage-ratio thresholds (engage / back off / danger retreat) with a forward simulation of
// the local fight: me, allies near it and remembered enemies, played for kSimRounds rounds under three plans
// for our side (engage the best target, hold and hit what is in reach, retreat), the enemies always pressing
// in. The best-scoring plan is taken. Kits come from the engine designs (fight.cpp kits), so a new champion
// is simulated without code changes.
constexpr bool kFightSim = false;          // v33 lost its A/B (fight 11 -> 11, mixed 26 -> 21; 8o): off, code kept for variants
constexpr int kSimMode = 3;                 // bit 1: the simulation decides engaging, bit 2: retreating / backing off
constexpr int kSimRounds = 3;               // rounds played forward
constexpr int kSimMaxUnits = 12;
constexpr int kSimRadius = 8;               // units within this many tiles of me take part
constexpr float kSimGemValue = 100.0f;      // a body carrying this many gems is worth two bodies
constexpr float kSimLossWeight = 1.0f;      // our deaths count this much against kills
constexpr float kSimHpWeight = 0.5f;        // health lost (fraction of max, both sides) per body-equivalent
constexpr float kSimTailWeight = 0.5f;      // weight of the square-law projection of the fight left at the horizon
constexpr float kSimWoundedHp = 0.35f;      // other bodies (both teams) below this share of their health back off
constexpr float kSimPressRatio = 0.8f;      // the enemies press in if their strength (health x damage) is at least this x ours
constexpr float kSimEngageMargin = 0.05f;   // engage only if it beats holding by this much
constexpr float kSimRetreatMargin = 0.05f;  // retreat only if it beats holding by this much
constexpr float kSimDecisive = 0.15f;       // the simulation overrides the threshold rules only when its plan beats both
                                            //   others by this much
constexpr int kSimMinFuel = 45000;          // below this much fuel left: the old threshold rules decide
constexpr int kSimFuelFloor = 30000;        // ... and the simulation stops (verdict dropped) below this much
// Learned enemy behaviour (tools/opp_model.py, 348k contact samples of the top-10 teams, v30+ games; held-out
// accuracy: hand rule 0.37, this tree 0.47): not ahead locally (strength within 5 <= 1.14 x ours): adjacent hold,
// below 45% retreat, else melee retreat / ranged hold; ahead: below 27% retreat, below 40% or adjacent hold, else
// melee approach / ranged hold. Off: wounded retreat, press at kSimPressRatio.
constexpr int kSimOppModel = 0;            // 1 = the top-10 tree above, 2 = a tree fitted on the local opponents (a local check of the method)
// Plan search: my first-round plan, then a continuation for the remaining rounds (engage -> engage | retreat,
// hold -> hold | engage, retreat -> retreat | hold: two each, or the max favours the plans with more options); a
// first plan is worth its best continuation (15 simulated rounds instead of 9). 2 = one round of my plan, then I
// follow the top teams' policy (the kSimOppModel 1 tree) for the remaining rounds (9 simulated rounds). 0 = three fixed plans.
constexpr int kSimSearch = 0;
constexpr bool kSimCalib = false;          // per-plan calibration of predicted damage / deaths (fight.cpp kCalFoe / kCalOwn)
constexpr bool kSimAllyModel = false;      // allies follow how our bodies actually move (opp_model.py --ours tree) instead of holding
constexpr unsigned kSimSkipMaps[] = { 0u };  // the simulator stays off on these maps (layout key; 0 = none)
// Dynamics fitted on v33's decisions vs local opponents joined with what happened over the next 3 rounds (tools/sim_calib.py,
// 450k decisions; 8q): v33 overstated every exchange 2-4x (with the true positions too) because bodies 5+ tiles from
// every opponent rarely take part within 3 rounds and spells rarely land at full reach. 0 / 3 / 3 / 0 = v33.
constexpr int kSimEngageR = 0;             // bodies (not me) farther than this from every opponent at the start sit the horizon out (0 = all act)
constexpr int kSimMyBudget = 3;            // under engage I close in on targets up to this far beyond my reach
constexpr int kSimOtherBudget = 3;         // ... and so do the other pressing / engaging bodies
constexpr int kSimSpellCut = 0;            // damage spells only on targets within reach - this

} // namespace cfg
