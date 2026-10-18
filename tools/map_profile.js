#!/usr/bin/env node
// Profile maps with the engine's MapBuilder: size, symmetry, team size, spawn area, camps, camp groups, altars,
// terrain counts. One JSON line per map.   node tools/map_profile.js <engine.wasm> <map.map26a>..
'use strict';
const fs = require('fs');
const path = require('path');
const { loadEngine } = require('./map_variants.js');
const KIND = ['wolf', 'elk', 'gem', 'gold', 'monolith'];

function profile(E, file) {
  const { x, view, out, check } = E;
  const bytes = fs.readFileSync(file);
  const src = x.Engine_Malloc(bytes.length);
  new Uint8Array(x.memory.buffer, src, bytes.length).set(bytes);
  check(x.MapBuilder_FromFileBytes(src, bytes.length, out), 'load');
  const h = view().getBigUint64(out, true);
  check(x.MapBuilder_GetBitboardMetadata(h, out), 'meta');
  const W = view().getInt32(out, true), H = view().getInt32(out + 4, true);
  check(x.MapBuilder_GetSymmetry(h, out), 'sym');
  const sym = view().getInt32(out, true);
  check(x.MapBuilder_GetNumChampsPerTeam(h, out), 'team');
  const team = view().getUint32(out, true);
  check(x.MapBuilder_GetTeamASpawnArea(h, out), 'spawn');
  const spawn = [0, 4, 8, 12].map(o => view().getInt32(out + o, true));
  const get = (fn, X, Y) => { view().setUint32(out, 0, true); check(fn(h, X, Y, out), 'get'); return view().getUint8(out) !== 0; };
  const rows = [];
  let walls = 0, holes = 0, bushes = 0;
  const altars = [];
  for (let y = 0; y < H; y++) {
    let r = '';
    for (let X = 0; X < W; X++) {
      const c = get(x.MapBuilder_GetWall, X, y) ? 'W' : get(x.MapBuilder_GetHole, X, y) ? 'H' : get(x.MapBuilder_GetAltar, X, y) ? 'A' : get(x.MapBuilder_GetBush, X, y) ? 'B' : '.';
      if (c === 'W') walls++; else if (c === 'H') holes++; else if (c === 'B') bushes++; else if (c === 'A') altars.push([X, y]);
      r += c;
    }
    rows.push(r);
  }
  check(x.MapBuilder_GetNumCamps(h, out), 'ncamps');
  const nc = view().getUint32(out, true);
  const camps = [];
  for (let i = 0; i < nc; i++) {
    check(x.MapBuilder_GetCampHandle(h, i, out), 'camp handle');
    check(x.MapBuilder_GetCamp(h, view().getBigUint64(out, true), out), 'camp');
    camps.push([KIND[view().getInt32(out, true)], view().getInt32(out + 4, true), view().getInt32(out + 8, true)]);
  }
  check(x.MapBuilder_GetNumCampGroups(h, out), 'ngroups');
  const ng = view().getUint32(out, true);
  const groups = [];
  for (let i = 0; i < ng; i++) {
    check(x.MapBuilder_GetCampGroupHandle(h, i, out), 'group handle');
    const gh = view().getBigUint64(out, true);
    check(x.MapBuilder_GetCampGroup(h, gh, out), 'group');
    const g = { gem: view().getUint32(out, true), gold: view().getUint32(out + 4, true), cooldown: view().getUint32(out + 8, true), n: view().getUint32(out + 12, true), camps: [] };
    for (let k = 0; k < g.n; k++) {
      check(x.MapBuilder_GetCampGroupCamp(h, gh, k, out), 'group camp');
      check(x.MapBuilder_GetCamp(h, view().getBigUint64(out, true), out), 'camp');
      g.camps.push([KIND[view().getInt32(out, true)], view().getInt32(out + 4, true), view().getInt32(out + 8, true)]);
    }
    groups.push(g);
  }
  x.MapBuilder_Destroy(h);
  return { map: path.basename(file, '.map26a'), W, H, sym, team, spawn, walls, holes, bushes, altars, camps: camps.length, groups, rows };
}

if (require.main === module) {
  const [wasm, ...files] = process.argv.slice(2);
  const E = loadEngine(wasm);
  for (const f of files) console.log(JSON.stringify(profile(E, f)));
}
module.exports = { profile };
