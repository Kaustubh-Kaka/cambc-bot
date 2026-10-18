#!/usr/bin/env node
// Arena maps for champion-vs-champion tests (tools/arena.py): a small open map mirrored in x, no camps, spawns facing
// each other, a little random terrain in the middle, and the matchup written into the map itself so one bot binary
// (hybrid2 with kArena) plays any pair of lineups: bit i of team A's pick mask is a hole at (i, 0), bit i of team B's at
// (i, H-1) (left half; the builder mirrors it, the bot reads x = 0..10). Holes on the border rows block nothing.
//
//   node tools/arena_map.js <engine.wasm> < specs.jsonl      # one JSON spec per line: {file, W, H, team, a, b, seed, terrain}
//
// Prints one JSON line per map: {file, ok | error}.
'use strict';
const fs = require('fs');
const { loadEngine } = require('./map_variants.js');

function mulberry32(a) {
  return () => { a |= 0; a = (a + 0x6D2B79F5) | 0; let t = Math.imul(a ^ (a >>> 15), 1 | a); t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t; return ((t ^ (t >>> 14)) >>> 0) / 4294967296; };
}

function make(E, s) {
  const { x, view, out, rc } = E;
  const check = (r, what) => { const e = rc(r); if (e) throw new Error(`${what}: ${e}`); };
  const { W, H, team, a, b } = s;
  const rnd = mulberry32((s.seed || 1) * 7919 + 13);
  const ri = (lo, hi) => lo + Math.floor(rnd() * (hi - lo + 1));
  check(x.MapBuilder_Create(W, H, 0, out), 'create');
  const h = view().getBigUint64(out, true);
  try {
    check(x.MapBuilder_SetNumChampsPerTeam(h, team), 'team');
    const sy = Math.floor(H / 2) - 2;
    view().setInt32(out, 1, true); view().setInt32(out + 4, sy, true); view().setInt32(out + 8, 4, true); view().setInt32(out + 12, sy + 3, true);
    check(x.MapBuilder_SetTeamASpawnArea(h, out), 'spawn');
    for (let i = 0; i < 11; i++) {
      if ((a >> i) & 1) check(x.MapBuilder_AddHole(h, i, 0), 'hole a');
      if ((b >> i) & 1) check(x.MapBuilder_AddHole(h, i, H - 1), 'hole b');
    }
    const used = [];
    const free = (X, Y, r) => X >= 1 && Y >= 2 && Y <= H - 3 && X <= Math.floor(W / 2) - 2 && !(X <= 6 && Math.abs(Y - H / 2) <= 4) &&
      used.every(([a, b]) => Math.max(Math.abs(a - X), Math.abs(b - Y)) > r);
    if (s.camps) {
      // Mini-game: an altar and four camp groups per side (wolves near home, elks, gold, gems toward the middle line).
      const WOLF = 0, ELK = 1, GEM = 2, GOLD = 3;
      const place = (camps, xr, r) => {
        for (let t = 0; t < 300; t++) {
          const X = ri(xr[0], xr[1]), Y = ri(2, H - 4);
          if (!camps.every(([, dx, dy]) => free(X + dx, Y + dy, r))) continue;
          let ok = true;
          for (const [k, dx, dy] of camps) if (rc(x.MapBuilder_AddCamp(h, k, X + dx, Y + dy, out))) { ok = false; break; }
          if (!ok) continue;
          for (const [, dx, dy] of camps) used.push([X + dx, Y + dy]);
          return true;
        }
        return false;
      };
      for (let t = 0; t < 200; t++) {
        const X = ri(6, 10), Y = ri(3, H - 4);
        if (free(X, Y, 3) && !rc(x.MapBuilder_AddAltar(h, X, Y))) { used.push([X, Y]); break; }
      }
      const xm = Math.floor(W / 2) - 2;
      place([[WOLF, 0, 0], [WOLF, 0, 1]], [6, 10], 3);
      place([[ELK, 0, 0], [ELK, 1, 0]], [8, xm - 2], 3);
      place([[GOLD, 0, 0], [GOLD, 0, 1]], [8, xm - 1], 3);
      place([[GEM, 0, 0], [GEM, 1, 0]], [xm - 2, xm - 1], 2);
      if (rnd() < 0.5) place([[WOLF, 0, 0]], [xm - 4, xm], 3);
    } else {
      // One altar per side, out of the way (the engine may want one).
      check(x.MapBuilder_AddAltar(h, 2, 2), 'altar');
    }
    // Terrain in the middle band (x 7 .. W/2-2, y 3 .. H-4): bush blobs and short walls, mirrored by the builder.
    const xMax = Math.floor(W / 2) - 2;
    const blobs = s.terrain === 0 ? 0 : ri(0, 4);
    for (let k = 0; k < blobs; k++) {
      const wall = rnd() < 0.4;
      let X = ri(7, xMax), Y = ri(3, H - 4);
      const len = ri(2, 5), dx = ri(-1, 1), dy = dx === 0 ? 1 : ri(-1, 1);
      for (let t = 0; t < len; t++) {
        if (X >= 7 && X <= xMax && Y >= 3 && Y <= H - 4 && used.every(([a, b]) => Math.max(Math.abs(a - X), Math.abs(b - Y)) > 1))
          x[wall ? 'MapBuilder_AddWall' : 'MapBuilder_AddBush'](h, X, Y);
        X += dx; Y += dy;
      }
    }
    const bad = rc(x.MapBuilder_VerifyIntegrity(h)) || rc(x.MapBuilder_Encode(h, out, out + 4));
    if (bad) return { file: s.file, error: bad };
    const p = view().getUint32(out, true), len = view().getUint32(out + 4, true);
    fs.writeFileSync(s.file, Buffer.from(new Uint8Array(x.memory.buffer, p, len)));
    return { file: s.file, ok: true };
  } finally {
    x.MapBuilder_Destroy(h);
  }
}

function main() {
  const [wasmPath] = process.argv.slice(2);
  const E = loadEngine(wasmPath);
  const lines = fs.readFileSync(0, 'utf8').split('\n').filter(Boolean);
  for (const line of lines) {
    let r;
    try { r = make(E, JSON.parse(line)); } catch (e) { r = { file: JSON.parse(line).file, error: String(e.message || e) }; }
    process.stdout.write(JSON.stringify(r) + '\n');
  }
}

main();
