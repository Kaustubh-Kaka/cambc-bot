#!/usr/bin/env node
// Random new maps with the engine's own MapBuilder (the map editor's wasm, headless), checked by VerifyIntegrity:
// an unseen-map test set for map-agnostic bots (sizes, symmetries, team sizes, spawns, altars, camp groups and terrain
// drawn around the ranges of the platform's maps). Features are placed in team A's half; the builder mirrors them.
//
//   node tools/map_gen.js <engine.wasm> <out_dir> [--n 40] [--seed 1] [--prefix gen] [--dense]
//
// Prints one JSON line per map: {file, W, H, sym, team, groups, altars}. tools/map_gen.py wraps this.
'use strict';
const fs = require('fs');
const path = require('path');
const { loadEngine } = require('./map_variants.js');

const WOLF = 0, ELK = 1, GEM = 2, GOLD = 3, MONO = 4;
let DENSE = false;

function mulberry32(a) {
  return () => { a |= 0; a = (a + 0x6D2B79F5) | 0; let t = Math.imul(a ^ (a >>> 15), 1 | a); t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t; return ((t ^ (t >>> 14)) >>> 0) / 4294967296; };
}

// Camp group templates: [kind, dx, dy] offsets (adjacent camps form one group).
const TEMPLATES = [
  { w: 6, camps: [[WOLF, 0, 0]] },
  { w: 4, camps: [[ELK, 0, 0]] },
  { w: 5, camps: [[GOLD, 0, 0]] },
  { w: 4, camps: [[WOLF, 0, 0], [WOLF, 0, 1]] },
  { w: 3, camps: [[ELK, 0, 0], [ELK, 1, 0]] },
  { w: 3, camps: [[GOLD, 0, 0], [GOLD, 0, 1]] },
  { w: 3, camps: [[GOLD, 0, 0], [WOLF, 1, 0], [WOLF, 0, 1]] },
  { w: 3, camps: [[ELK, 0, 0], [ELK, 1, 0], [GOLD, 0, 1], [GOLD, 1, 1]] },
  { w: 2, camps: [[GEM, 0, 0], [GEM, 1, 0], [GOLD, 0, 1], [GOLD, 1, 1]] },
  { w: 2, camps: [[WOLF, 0, 0], [WOLF, 1, 0], [ELK, 0, 1], [GEM, 0, 2], [GEM, 1, 2], [WOLF, 1, 1]] },
  { w: 2, camps: [[ELK, 0, 0], [ELK, 1, 0], [ELK, 2, 0], [GEM, 0, 2], [GEM, 1, 2], [GEM, 2, 2]] },
  { w: 1, camps: [[GEM, 0, 0], [ELK, 1, 0], [ELK, 0, 1], [GEM, 1, 1]] },
];
const MONO_TEMPLATES = [
  [[MONO, 0, 0]],
  [[MONO, 1, 1], [GEM, 0, 0], [GEM, 1, 0], [GEM, 2, 0], [GEM, 0, 1], [GEM, 2, 1], [GEM, 0, 2], [GEM, 1, 2], [GEM, 2, 2]],
  [[MONO, 0, 0], [WOLF, 2, 0], [WOLF, 0, 2]],
];

function gen(E, rnd, file) {
  const { x, view, out, rc } = E;
  const ri = (a, b) => a + Math.floor(rnd() * (b - a + 1));
  const pickw = arr => { const t = arr.reduce((s, o) => s + o.w, 0); let r = rnd() * t; for (const o of arr) { r -= o.w; if (r < 0) return o; } return arr[arr.length - 1]; };
  const big = rnd() < 0.15;
  const W = big ? ri(70, 100) : ri(30, 70), H = big ? ri(60, 100) : ri(30, 70);
  const sym = ri(0, 2);
  const team = [3, 4, 4, 5, 5][ri(0, 4)];
  // Team A's half: sym 0 (mirror in x) and 2 (rotation): x < W/2; sym 1 (mirror in y): y < H/2.
  const inHalf = (X, Y) => X >= 0 && Y >= 0 && X < W && Y < H && (sym === 1 ? Y < Math.floor(H / 2) - 1 : X < Math.floor(W / 2) - 1);
  check(x.MapBuilder_Create(W, H, sym, out), 'create');
  const h = view().getBigUint64(out, true);
  check(x.MapBuilder_SetNumChampsPerTeam(h, team), 'team');
  function check(r, what) { const e = rc(r); if (e) throw new Error(`${what}: ${e}`); }
  const used = [];  // [x, y, radius] keep-out discs
  const free = (X, Y, r) => inHalf(X, Y) && used.every(([a, b, q]) => Math.max(Math.abs(a - X), Math.abs(b - Y)) > Math.max(r, q));
  // Spawn: a 4x4 block near a corner or an edge of the half.
  const spots = sym === 1
    ? [[ri(0, 3), ri(0, 3)], [ri(Math.floor(W / 2) - 6, Math.floor(W / 2) - 2), ri(0, 3)], [ri(0, 3), ri(Math.floor(H / 4), Math.floor(H / 2) - 6)]]
    : [[ri(0, 3), ri(0, 3)], [ri(0, 3), ri(Math.floor(H / 2) - 4, Math.floor(H / 2))], [ri(0, 3), ri(H - 7, H - 4)], [ri(Math.floor(W / 4), Math.floor(W / 2) - 6), ri(0, 3)]];
  const [sx, sy] = spots[ri(0, spots.length - 1)];
  if (!inHalf(sx + 3, sy + 3)) throw new Error('spawn outside half');
  view().setInt32(out, sx, true); view().setInt32(out + 4, sy, true); view().setInt32(out + 8, sx + 3, true); view().setInt32(out + 12, sy + 3, true);
  check(x.MapBuilder_SetTeamASpawnArea(h, out), 'spawn');
  used.push([sx + 1.5, sy + 1.5, 5]);
  const tryPlace = (r, n = 300) => { for (let t = 0; t < n; t++) { const X = ri(0, W - 1), Y = ri(0, H - 1); if (free(X, Y, r)) return [X, Y]; } return null; };
  // Altars.
  const area = W * H;
  const nAlt = Math.max(1, Math.min(6, Math.round(area / 1400) + ri(-1, 2)));
  const altars = [];
  for (let i = 0; i < nAlt; i++) {
    const p = tryPlace(3);
    if (!p || rc(x.MapBuilder_AddAltar(h, p[0], p[1]))) continue;
    altars.push(p); used.push([p[0], p[1], 3]);
  }
  // Camp groups.
  const nGroups = Math.max(2, Math.min(12, Math.round(area / 450) + ri(-1, 2)));
  const groups = [];
  const placeGroup = camps => {
    for (let t = 0; t < 200; t++) {
      const X = ri(1, W - 4), Y = ri(1, H - 4);
      if (!camps.every(([, dx, dy]) => free(X + dx, Y + dy, 3))) continue;
      const added = [];
      let ok = true;
      for (const [k, dx, dy] of camps) {
        if (rc(x.MapBuilder_AddCamp(h, k, X + dx, Y + dy, out))) { ok = false; break; }
        added.push(view().getBigUint64(out, true));
      }
      if (!ok) { for (const c of added) x.MapBuilder_RemoveCamp(h, c); continue; }
      for (const [, dx, dy] of camps) used.push([X + dx, Y + dy, 3]);
      return [X, Y];
    }
    return null;
  };
  if (rnd() < 0.2) {
    const tpl = MONO_TEMPLATES[ri(0, MONO_TEMPLATES.length - 1)];
    const p = placeGroup(tpl);
    if (p) groups.push(tpl.map(c => c[0]).join(''));
  }
  for (let i = 0; i < nGroups; i++) {
    const tpl = pickw(TEMPLATES).camps;
    if (placeGroup(tpl)) groups.push(tpl.map(c => c[0]).join(''));
  }
  // Terrain: wall segments, hole blobs, bush strips, away from camps, altars and the spawn.
  const style = rnd();  // < 0.25 open, < 0.6 walls, < 0.85 holes, else mixed
  const k = DENSE ? Math.max(1, area / 900) : 1;  // --dense: obstacles scale with the area (real maps: 62-98% walkable)
  const nWalls = Math.round(k * (style < 0.25 ? ri(0, 3) : style < 0.6 ? ri(6, 16) : ri(2, 8))) + (DENSE ? ri(4, 10) : 0);
  const nHoles = Math.round(k * (style < 0.25 ? ri(0, 2) : style < 0.6 ? ri(0, 4) : ri(5, 14))) + (DENSE ? ri(3, 10) : 0);
  const nBush = Math.round(k * ri(2, 10));
  const stroke = (fn, len, blob) => {
    let X = ri(0, W - 1), Y = ri(0, H - 1);
    const dx = ri(-1, 1), dy = dx === 0 ? (rnd() < 0.5 ? -1 : 1) : ri(-1, 1);
    for (let s = 0; s < len; s++) {
      for (let bx = 0; bx < (blob ? 2 : 1); bx++) for (let by = 0; by < (blob ? 2 : 1); by++) {
        const a = X + bx, b = Y + by;
        if (free(a, b, 1)) x[`MapBuilder_${fn}`](h, a, b);
      }
      X += dx; Y += dy;
      if (blob && rnd() < 0.3) { X += ri(-1, 1); Y += ri(-1, 1); }
    }
  };
  for (let i = 0; i < nWalls; i++) stroke('AddWall', ri(3, DENSE ? 14 : 10), false);
  for (let i = 0; i < nHoles; i++) stroke('AddHole', ri(2, DENSE ? 10 : 6), true);
  for (let i = 0; i < nBush; i++) stroke('AddBush', ri(3, 8), rnd() < 0.5);
  const bad = rc(x.MapBuilder_VerifyIntegrity(h)) || rc(x.MapBuilder_Encode(h, out, out + 4));
  if (bad) { x.MapBuilder_Destroy(h); return { error: bad }; }
  const p = view().getUint32(out, true), len = view().getUint32(out + 4, true);
  fs.writeFileSync(file, Buffer.from(new Uint8Array(x.memory.buffer, p, len)));
  x.MapBuilder_Destroy(h);
  return { file, W, H, sym, team, groups, altars: altars.length, spawn: [sx, sy] };
}

function main() {
  const argv = process.argv.slice(2);
  const opt = (k, d) => { const i = argv.indexOf(k); if (i < 0) return d; const v = argv[i + 1]; argv.splice(i, 2); return v; };
  const di = argv.indexOf('--dense');
  if (di >= 0) { DENSE = true; argv.splice(di, 1); }
  const n = Number(opt('--n', 40)), seed = Number(opt('--seed', 1)), prefix = opt('--prefix', 'gen');
  const [wasmPath, outDir] = argv;
  const E = loadEngine(wasmPath);
  fs.mkdirSync(outDir, { recursive: true });
  const rnd = mulberry32(seed * 104729 + 7);
  let made = 0, tries = 0;
  const errors = {};
  while (made < n && tries < n * 40) {
    tries++;
    const file = path.join(outDir, `${prefix}-v${String(made).padStart(2, '0')}.map26a`);
    let r;
    try { r = gen(E, rnd, file); } catch (e) { r = { error: String(e.message || e) }; }
    if (r.error) { errors[r.error] = (errors[r.error] || 0) + 1; continue; }
    console.log(JSON.stringify(r));
    made++;
  }
  if (made < n) console.error(`only ${made}/${n} maps`);
  if (Object.keys(errors).length) console.error('rejected:', JSON.stringify(errors));
}

if (require.main === module) main();
