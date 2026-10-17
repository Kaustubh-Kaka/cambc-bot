// Tunable constants for the Forge bot. Every threshold the strategy uses lives here
// so it can be tuned without touching the logic. Values were tuned with local
// self-play sweeps (see the writeup); knobs marked "off" measured neutral or worse.
#pragma once

namespace cfg {

// ---- Fuel -----------------------------------------------------------------------
constexpr unsigned long long kFirstTurnMinFuel = 70000; // after map setup, act only with this much left

// ---- Testing -------------------------------------------------------------------
constexpr unsigned kSeed = 0;               // nonzero: jitter target scores (+-2%) for local A/B sampling

// ---- Team / memory layout -------------------------------------------------------
// Shared memory (8 bytes): bytes [0, kMaxBodies) hold each body's claimed camp group
// (index + 1, 0 = none). Byte 6 holds the round (mod 256) of the latest enemy
// sighting and byte 7 the sighting zone (x/8 + 13 * (y/8)).
constexpr int kMaxBodies = 6;
constexpr int kSightRoundByte = 6;
constexpr int kSightZoneByte = 7;

// ---- Health management ----------------------------------------------------------
constexpr float kRecallHpFrac = 0.30f;      // recall below this fraction of max HP
constexpr float kLinkedRecallHpFrac = 0.38f; // Cassi & Issac die together: recall earlier
constexpr float kCampMarginFrac = 0.20f;    // keep this much HP after a planned camp fight
constexpr int kLowHpFarmDist = 12;          // low HP: keep farming harmless camps this close
constexpr bool kRecallAwakeOnly = false;    // recall evasion steers only from awake camps / enemies

// ---- Gems / tribute -------------------------------------------------------------
constexpr int kTributeAlways = 110;         // carrying this many gems: go tribute now
constexpr int kTributeNearbyDist = 7;       // tribute small bags if an altar is this close
constexpr int kTributeNearbyMin = 20;       // ... and we carry at least this many gems
constexpr int kTributeDetourSlack = 6;      // altar counts as "on the way" within this detour
constexpr float kTributeBase = 1000.0f;     // tribute when gems >= base + per_tile x altar distance
constexpr float kTributePerTile = 3.0f;     //   (base 1000 = off; distance-scaled bags measured worse)
constexpr bool kSafeTribute = false;        // off: skip tributes a stun / lethal burst could break

// ---- Shopping -------------------------------------------------------------------
constexpr int kShopGoldBase = 150;          // recall to shop with this much gold ...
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

// ---- Target selection (brain.cpp score_group) -------------------------------------
constexpr float kGoldWeightEarly = 0.25f;   // value of 1 gold relative to 1 gem (early)
constexpr float kGoldWeightLate = 0.10f;    // ... late game
constexpr int kGoldWeightSwitchRound = 350;
constexpr float kTargetStickiness = 1.25f;  // a new target must score this much better
constexpr float kHealTripWeight = 0.5f;     // camp damage costs (damage / max HP) x (recall + walk back)
constexpr float kContestedPenalty = 0.45f;  // score multiplier near recent enemy sightings
constexpr int kEnemyMemoryRounds = 12;      // remember enemy sightings this long
constexpr float kMonolithMinDps = 330.0f;   // only farm monoliths with this much DPS

// ---- Squads for dangerous camps ---------------------------------------------------
constexpr float kRecruitCost = 6.0f;        // turns charged per missing helper (an ally already claims it)
constexpr float kRecruitCostAlone = 15.0f;  // ... when nobody else claims it yet
constexpr int kRallyEarlyEta = 6;           // a melee tank may open if helpers are this many turns out
constexpr int kRallyMaxWait = 15;           // wait this long for helpers at a dangerous camp ...
constexpr int kRallyGiveUpRounds = 30;      // ... then skip that camp for this long
constexpr int kRangedNoTank = 2;            // wait for a front line on squad camps: 0 off, 1 Cassi, 2 all ranged
constexpr bool kNoTankTies = false;         // ... an ally at equal distance also counts as the front
constexpr float kNoTankMinStrength = 50.0f; // ... only against hard hitters (elk 60, monolith 200; wolves 20)

// ---- Fighting champions (fight.cpp) ---------------------------------------------
// Local battle advantage = (our HP x our 5-turn damage) / (their HP x their damage),
// counting allies within 6 tiles (or already in contact) and enemies within 8.
constexpr float kEngageAdv = 1.4f;          // engage when the advantage is at least this
constexpr float kEngageMinHp = 0.4f;        // ... and I have this much HP left
constexpr float kAssistAdv = 1.0f;          // join an ally already in a fight at this advantage
constexpr float kRetreatAdv = 0.7f;         // back off when the advantage is below this
constexpr int kRetreatRadius = 6;           // ... and an enemy is this close
constexpr float kDangerFrac = 0.85f;        // retreat if next-turn enemy burst >= this x my HP
constexpr float kLinkedDangerFrac = 0.6f;   // Cassi / Issac (they die together)
constexpr int kRichGems = 50;               // carrying this many gems: avoid even fights
constexpr bool kNoFreeHits = true;          // even fight: fight back or leave range, never ignore hits
constexpr bool kCampThreatInFights = false; // off: count awake camps in danger / battle checks
constexpr int kGhostRounds = 0;             // off: remember unseen enemies this many rounds

} // namespace cfg
