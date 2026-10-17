// Tunable constants for Forge 4.6. Every threshold the strategy uses lives here so it
// can be tuned without touching the logic. Values come from seeded local sweeps
// against Forge, Forge 2, Forge 3, Gemforge 3, 4, 6, 7, 9 and 10 and the user's v3
// and v4 (432 games per test; see the writeup).
// Knobs marked "off" measured neutral or worse and are kept only for experiments.
#pragma once

namespace cfg {

// ---- Fuel -----------------------------------------------------------------------
constexpr unsigned long long kFirstTurnMinFuel = 70000; // after map setup, act only with this much left
constexpr unsigned long long kChooseMinFuel = 25000;    // Forge 4.1: target choice and the heal-recall check stop scoring camp
                                                        //   groups below this much fuel and keep the best so far (lanes overran)

// ---- Testing -------------------------------------------------------------------
constexpr unsigned kSeed = 0;               // nonzero: jitter target scores (+-2%) for local A/B sampling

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
constexpr bool kWards = true;
constexpr int kWardEvery = 6;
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

// ---- Hybrid identity: platform tools read `T|round|champion|mapid|id=<map hash> ver=<n>` (tools/platform_pull.py).
constexpr int kBotVersion = 24;

// ---- Hybrid additions (bots/hybrid = Forge 4.6 + invisibleAgain ideas) ------------------
// Spell kiting (top platform teams on stampede, larp/cambc ladder notes): camps strike only within 3 and never chase,
// spells reach 4. Against a group dealing at least kKiteMinDps, a body with a damage spell of range >= 4 stands exactly
// 4 tiles from the nearest damaging member, casts, and basic-attacks harmless members (gem clusters) in reach.
constexpr bool kSpellKite = true;
constexpr float kKiteMinDps = 300.0f;       // stampede's block 360, plus every monolith group (200); swirl's 4-elk group (240)
                                            //   and elk triples kited from afar lost swirl 6 -> 2 of 12 vs Forge (brawl map)
constexpr bool kKiteDraft = true;           // gold race without monoliths (stampede): five spell casters (Mite's lineup)

// ---- Health management ----------------------------------------------------------
constexpr float kRecallHpFrac = 0.30f;      // recall below this fraction of max HP
constexpr float kLinkedRecallHpFrac = 0.38f; // Cassi & Issac die together: recall earlier
constexpr float kCampMarginFrac = 0.20f;    // keep this much HP after a planned camp fight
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
constexpr float kCaptureRecallHp = 0.9f;    // home is wanted below this HP fraction (0.6 -> 0.9: +3.7 / +1.6)
constexpr int kCaptureRecallBag = 20;       // ... or with this many gems when the home altar is the shorter trip
constexpr bool kCaptureHoldLowHp = false;   // off (neutral): low HP on a reward tile finishes the capture first

// ---- Gems / tribute -------------------------------------------------------------
constexpr int kTributeAlways = 110;         // carrying this many gems: go tribute now
constexpr int kTributeNearbyDist = 7;       // tribute small bags if an altar is this close
constexpr int kTributeNearbyMin = 20;       // ... and we carry at least this many gems
constexpr int kTributeDetourSlack = 6;      // altar counts as "on the way" within this detour
constexpr float kTributeBase = 1000.0f;     // tribute when gems >= base + per_tile x altar distance
constexpr float kTributePerTile = 3.0f;     //   (base 1000 = off; distance-scaled bags measured worse)
constexpr bool kSafeTribute = false;        // off: skip tributes a stun / lethal burst could break
constexpr bool kTributeBail = true;         // cancel a tribute the damage being taken would not let finish

// ---- Shopping -------------------------------------------------------------------
constexpr int kShopGoldBase = 150;          // recall to shop with this much gold ...
constexpr int kShopGoldPerTile = 3;         // ... plus this per tile of distance to spawn
constexpr int kShopGoldWhenLow = 60;        // when already low on HP, shop with less
constexpr int kAltarLockMinRound = 40;      // start carrying an altar lock after this round
constexpr int kEndgameLockScore = 750;      // enemy score at which we pre-lock altars on their side
// Build order: emblems as family * 10 + stat (stat 0 = main stat, 2 = health), -1 ends.
// Families: 0 monster, 1 power, 2 durability, 3 treasure, 4 jungle, 5 home, 6 bruiser.
// Hybrid: Health first (top ladder teams buy a Health emblem by r100-250, larp ladder notes): jungle, bruiser health,
// durability health. vs Forge over map variants 0-9: 245/408 vs Forge's own plan 213/408, deaths 6.1 vs 7.4 (STRATEGY 8h).
// Forge 4.6's plan was { 40, 0, 30, 20 }: jungle, monster, treasure, durability (kept per map in kMapRules).
constexpr int kMeleePlan[6] = { 40, 62, 22, -1, -1, -1 };
constexpr int kCasterPlan[6] = { 40, 62, 22, -1, -1, -1 };
constexpr int kMeleeRepeat = 10;            // then power emblems of the main stat, forever
constexpr int kCasterRepeat = 10;
// ---- Per-map rules (hybrid) -------------------------------------------------------
// Keyed by World::map_id (tools/harness.py MAP_IDS). maps_var/ variants only move walls, so they keep their map's id
// and the rules apply to them too.
// plan: build order for both roles (as above; plan[0] == kKeepPlan keeps kMeleePlan/kCasterPlan); kite: -1 keeps
// kSpellKite, 0 off, 1 on; casters: 1 drafts the five-caster lineup (as on stampede), 0 keeps the draft logic.
struct MapRule { std::uint32_t id; int plan[6]; int kite; int casters = 0; };
constexpr int kKeepPlan = -2;
// Chosen per map from whole-bot variants vs Forge over map variants 0-4 and 5-9 (12 + 12 games), kept only where both
// samples agree; with the table, vs Forge on variants 0-9: 246/374 (Health first everywhere 216; corners 20/22 vs 9,
// expanse 11 vs 1, rows 11 vs 9). Turning kiting off changes nothing but stampede (22/22 -> 10/22): no kite overrides.
inline constexpr MapRule kMapRules[] = {
    { 58553523u, { 40, 0, 30, 20, -1, -1 }, -1 },    // expanse: Forge plan (Health first 1/12 and 0/12; Forge plan 6 + 6)
    { 1041958751u, { 40, 0, 30, 20, -1, -1 }, -1 },  // rows: Forge plan (Health first 5 + 5 vs 6 + 6)
    { 4224382511u, { 40, 0, 30, 20, -1, -1 }, -1 },  // rushbait-v2: Forge plan (Health first 0/2 twice; no variants)
    { 465933332u, { 22, 40, -1, -1, -1, -1 }, -1 },  // corners: durability health, jungle (11/12 and 11/12; h4 5 + 6)
    { 3310487349u, { kKeepPlan }, 0, 1 },          // contest: five casters, no kiting (vs fx-caster/forge46/fx-meta/forge45
                                                   //   68/88 vs 44; deaths -40%; caster draft + kiting 68 with more deaths)
};
constexpr bool kShopPlanGF = false;         // off (-1.6 points): Gemforge 3/4 order (Power early, Bruiser Health)

// ---- Target selection (brain.cpp score_group) -------------------------------------
constexpr float kGoldWeightEarly = 0.25f;   // value of 1 gold relative to 1 gem (early)
constexpr float kGoldWeightLate = 0.10f;    // ... late game
constexpr int kGoldWeightSwitchRound = 350;
constexpr float kTargetStickiness = 1.25f;  // a new target must score this much better
constexpr float kHealTripWeight = 0.5f;     // camp damage costs (damage / max HP) x (recall + walk back)
constexpr float kContestedPenalty = 0.85f;  // score multiplier near recent enemy sightings (your v4: 0.45 -> 0.85; see below)
constexpr int kEnemyMemoryRounds = 12;      // remember enemy sightings this long
constexpr float kMonolithMinDps = 330.0f;   // only farm monoliths with this much DPS
constexpr float kRewardBonus = 1.0f;        // off: extra multiplier for a reward waiting to be captured
constexpr float kPartnerBonusCassi = 1.0f;  // off (Gemforge 3 pairing, -3 points with the swap below):
constexpr float kPartnerBonusIssac = 1.0f;  //   Cassi / Issac prefer each other's camp
constexpr bool kLinkedCaptureSwap = false;  // off: Issac leaves a shared kill's capture to Cassi

// ---- Squads for dangerous camps ---------------------------------------------------
constexpr float kRecruitCost = 6.0f;        // turns charged per missing helper (an ally already claims it)
constexpr float kRecruitCostAlone = 15.0f;  // ... when nobody else claims it yet
constexpr int kRallyEarlyEta = 6;           // a melee tank may open if helpers are this many turns out
constexpr int kRallyMaxWait = 15;           // wait this long for helpers at a dangerous camp ...
constexpr int kRallyMaxWaitCaster = 6;      // ... ranged bodies, which cannot open the fight (15 -> 6: +4.2)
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
constexpr float kAssistAdv = 1.0f;          // join an ally already in a fight at this advantage
constexpr float kCasterEngageAdv = 1.4f;    // ranged bodies (never engaging cost 7 points)
constexpr float kCasterAssistAdv = 1.0f;
constexpr float kEngageGap = 3.0f;          // chase engage targets at most this many tiles beyond my range
constexpr float kEngageGapCaster = 3.0f;
constexpr float kRetreatAdv = 0.7f;         // back off when the advantage is below this
constexpr int kRetreatRadius = 6;           // ... and an enemy is this close
constexpr float kDangerFrac = 0.85f;        // retreat if next-turn enemy burst >= this x my HP
constexpr float kLinkedDangerFrac = 0.6f;   // Cassi / Issac (they die together)
constexpr int kRichGems = 50;               // carrying this many gems: avoid even fights
constexpr bool kNoFreeHits = true;          // even fight: fight back or leave range, never ignore hits
constexpr bool kCampThreatInFights = false; // off: count awake camps in danger / battle checks
constexpr int kGhostRounds = 0;             // off (fewer deaths, fewer wins): remember unseen enemies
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
constexpr int kEndgameFlushScore = 800;     // once the team has banked this much, bank every bag ... (900: +1.4, 800: +1.9)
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
constexpr float kRecallHealHp = 0.7f;       // below this HP with no gems, recall to heal when the best target from home
constexpr float kRecallHealGain = 1.25f;    //   at full HP scores this much better than the best target now
constexpr unsigned long long kRecallHealMinFuel = 20000; // skip the heal-recall check on a turn with less fuel left than this
constexpr bool kRallyWalkEta = true;        // rally: count helpers as near / coming by walking distance, not Chebyshev
                                            //   (+1.3 on Forge 3, -1.8 on the 0.85 base: neutral; kept as tested)
constexpr bool kRecallTravel = false;       // off (-5.1): recall when home is clearly the shorter way to a far target ...
constexpr int kRecallTravelSlack = 4;       // ... by more than the 5-turn recall plus this many tiles
constexpr bool kUrgencyPriority = false;    // off (+3.0, not significant; rows -10 of 48): Gemforge 8's turn order -- a
                                            //   finishing tribute acts first, then bodies below 45% HP, then melee
constexpr int kPressureFlushEnemy = 0;      // off (untested here; Gemforge 10: 900): the flush also runs once the enemy
constexpr int kPressureFlushOurs = 650;     //   has banked this much and we have banked at least this much
constexpr bool kLethalSpellFirst = false;   // off (no winner changed in 432 games): Gemforge 11 -- first cast a targeted
                                            //   spell the engine predicts will kill a visible enemy

// ---- Correctness fixes (found while comparing with Gemforge 4) ------------------------
constexpr bool kFixReset = true;            // an attack reset clears the "attacked" flag, so the second
                                            //   swing actually happens (Forge bug; +6 points)
constexpr bool kFixActions = true;          // live-target checks, stun restrictions and channel guards
                                            //   on every action (no measurable effect; kept for safety)

} // namespace cfg
