#!/usr/bin/env node
// Static layout of map files for the Python tools (tools/rl_macro.py): size, walls, holes, altars, bushes, camps and team A's
// spawn rectangle, read with the engine's MapBuilder. One JSON line per map.
//
//   node tools/map_layout.js <engine.wasm> <map.map26a> ..
'use strict';
const fs = require('fs');
const path = require('path');
const { loadEngine } = require('./map_variants.js');

const [wasmPath, ...files] = process.argv.slice(2);
const { x, view, out, check } = loadEngine(wasmPath);
for (const f of files) {
  const bytes = fs.readFileSync(f);
  const src = x.Engine_Malloc(bytes.length);
  new Uint8Array(x.memory.buffer, src, bytes.length).set(bytes);
  check(x.MapBuilder_FromFileBytes(src, bytes.length, out), 'load');
  const h = view().getBigUint64(out, true);
  check(x.MapBuilder_GetBitboardMetadata(h, out), 'meta');
  const W = view().getInt32(out, true), H = view().getInt32(out + 4, true);
  const get = (fn, X, Y) => { view().setUint32(out, 0, true); check(fn(h, X, Y, out), 'get'); return view().getUint8(out) !== 0; };
  const r = { map: path.basename(f, '.map26a'), W, H, walls: [], holes: [], altars: [], bushes: [] };
  for (let y = 0; y < H; y++) for (let X = 0; X < W; X++) {
    if (get(x.MapBuilder_GetWall, X, y)) r.walls.push(y * W + X);
    else if (get(x.MapBuilder_GetHole, X, y)) r.holes.push(y * W + X);
    else if (get(x.MapBuilder_GetAltar, X, y)) r.altars.push([X, y]);
    else if (get(x.MapBuilder_GetBush, X, y)) r.bushes.push(y * W + X);
  }
  r.camps = [];  // [kind, x, y] (the first int of the engine's camp record)
  check(x.MapBuilder_GetNumCamps(h, out), 'ncamps');
  const nc = view().getUint32(out, true);
  for (let i = 0; i < nc; i++) {
    check(x.MapBuilder_GetCampHandle(h, i, out), 'camp handle');
    check(x.MapBuilder_GetCamp(h, view().getBigUint64(out, true), out), 'camp');
    r.camps.push([view().getInt32(out, true), view().getInt32(out + 4, true), view().getInt32(out + 8, true)]);
  }
  check(x.MapBuilder_GetTeamASpawnArea(h, out), 'spawn');
  r.spawnA = [0, 4, 8, 12].map(o => view().getInt32(out + o, true));
  x.MapBuilder_Destroy(h);
  console.log(JSON.stringify(r));
}
