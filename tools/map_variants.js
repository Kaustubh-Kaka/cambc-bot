#!/usr/bin/env node
// Generate near-copies of a map with the engine's own MapBuilder (the map editor's wasm, headless):
// a few symmetric bush/wall edits away from camps, altars and spawns, checked by VerifyIntegrity.
// A deterministic game is one sample per (map, side, opponent); variants of the same map give many
// samples of "this map" for per-map tuning without fitting one exact game trajectory.
//
//   node tools/map_variants.js <engine.wasm> <in.map26a> <out_dir> [--n 20] [--seed 1] [--edits 4]
//
// Edits are mirrored by the builder itself (Add/Remove* apply the map's symmetry). Prints one JSON line
// per variant: {file, edits:[[kind,x,y],...]}. tools/map_variants.py wraps this.
'use strict';
const fs = require('fs');
const path = require('path');

function loadEngine(wasmPath) {
  let memory;
  const view = () => new DataView(memory.buffer);
  const wasi = {
    random_get(p, n) { const b = new Uint8Array(memory.buffer, p, n); for (let i = 0; i < n; i++) b[i] = (i * 131 + 7) & 255; return 0; },
    environ_sizes_get(a, b) { view().setUint32(a, 0, true); view().setUint32(b, 0, true); return 0; },
    environ_get() { return 0; },
    fd_close(fd) { return fd <= 2 ? 0 : 8; },
    fd_fdstat_get(fd, p) { if (fd > 2) return 8; const v = view(); v.setUint8(p, 2); v.setUint16(p + 2, 0, true); v.setBigUint64(p + 8, 0n, true); v.setBigUint64(p + 16, 0n, true); return 0; },
    fd_prestat_get() { return 8; },
    fd_prestat_dir_name() { return 8; },
    fd_read(fd, iov, n, out) { view().setUint32(out, 0, true); return 0; },
    fd_seek(fd) { return fd <= 2 ? 70 : 8; },
    fd_write(fd, iov, n, out) { let c = 0; const v = view(); for (let i = 0; i < n; i++) c += v.getUint32(iov + i * 8 + 4, true); v.setUint32(out, c, true); return 0; },
    proc_exit(code) { throw new Error(`engine exited ${code}`); },
  };
  const inst = new WebAssembly.Instance(new WebAssembly.Module(fs.readFileSync(wasmPath)), { wasi_snapshot_preview1: wasi });
  memory = inst.exports.memory;
  const x = inst.exports;
  x._initialize();
  const out = x.Engine_Malloc(64);
  const cstr = p => { const b = new Uint8Array(memory.buffer); let e = p; while (b[e]) e++; return Buffer.from(b.subarray(p, e)).toString(); };
  const rc = r => (r === 0 ? null : cstr(x.GetLastErrorMsg()));
  const check = (r, what) => { const e = rc(r); if (e) throw new Error(`${what}: ${e}`); };
  return { x, view, out, check, rc };
}

function mulberry32(a) {
  return () => { a |= 0; a = (a + 0x6D2B79F5) | 0; let t = Math.imul(a ^ (a >>> 15), 1 | a); t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t; return ((t ^ (t >>> 14)) >>> 0) / 4294967296; };
}

function main() {
  const argv = process.argv.slice(2);
  const opt = (k, d) => { const i = argv.indexOf(k); if (i < 0) return d; const v = argv[i + 1]; argv.splice(i, 2); return Number(v); };
  const n = opt('--n', 20), seed = opt('--seed', 1), nEdits = opt('--edits', 4);
  const [wasmPath, inPath, outDir] = argv;
  const E = loadEngine(wasmPath);
  const { x, view, out, check, rc } = E;
  const bytes = fs.readFileSync(inPath);
  const src = x.Engine_Malloc(bytes.length);
  new Uint8Array(x.memory.buffer, src, bytes.length).set(bytes);
  const load = () => { check(x.MapBuilder_FromFileBytes(src, bytes.length, out), 'load'); return view().getBigUint64(out, true); };

  // Static layout from the original: tile kinds, protected tiles (near camps, altars, spawn).
  let h = load();
  check(x.MapBuilder_GetBitboardMetadata(h, out), 'meta');
  const W = view().getInt32(out, true), H = view().getInt32(out + 4, true);
  const get = (fn, X, Y) => { view().setUint32(out, 0, true); check(fn(h, X, Y, out), 'get'); return view().getUint8(out) !== 0; };
  const kind = [];
  for (let y = 0; y < H; y++) for (let X = 0; X < W; X++)
    kind.push(get(x.MapBuilder_GetWall, X, y) ? 'W' : get(x.MapBuilder_GetHole, X, y) ? 'H'
      : get(x.MapBuilder_GetAltar, X, y) ? 'A' : get(x.MapBuilder_GetBush, X, y) ? 'B' : '.');
  const key = [];
  check(x.MapBuilder_GetNumCamps(h, out), 'ncamps');
  const nc = view().getUint32(out, true);
  for (let i = 0; i < nc; i++) {
    check(x.MapBuilder_GetCampHandle(h, i, out), 'camp handle');
    check(x.MapBuilder_GetCamp(h, view().getBigUint64(out, true), out), 'camp');
    key.push([view().getInt32(out + 4, true), view().getInt32(out + 8, true)]);
  }
  for (let y = 0; y < H; y++) for (let X = 0; X < W; X++) if (kind[y * W + X] === 'A') key.push([X, y]);
  check(x.MapBuilder_GetTeamASpawnArea(h, out), 'spawn');
  const sp = [0, 4, 8, 12].map(o => view().getInt32(out + o, true));
  for (let y = sp[1]; y <= sp[3]; y++) for (let X = sp[0]; X <= sp[2]; X++) { key.push([X, y]); key.push([W - 1 - X, H - 1 - y]); key.push([W - 1 - X, y]); key.push([X, H - 1 - y]); }
  const near = (X, Y) => key.some(([a, b]) => Math.max(Math.abs(a - X), Math.abs(b - Y)) <= 2);
  x.MapBuilder_Destroy(h);

  fs.mkdirSync(outDir, { recursive: true });
  const base = path.basename(inPath, '.map26a');
  const rnd = mulberry32(seed * 7919 + 13);
  const pick = pred => { for (let t = 0; t < 400; t++) { const X = (rnd() * W) | 0, Y = (rnd() * H) | 0; if (pred(kind[Y * W + X]) && !near(X, Y)) return [X, Y]; } return null; };
  const ops = {
    bush_add: () => { const p = pick(k => k === '.'); return p && [['AddBush', ...p]]; },
    bush_blob: () => { const p = pick(k => k === '.'); if (!p) return null; const r = [];
      for (const [dx, dy] of [[0, 0], [1, 0], [0, 1], [1, 1]]) { const X = p[0] + dx, Y = p[1] + dy; if (X < W && Y < H && kind[Y * W + X] === '.' && !near(X, Y)) r.push(['AddBush', X, Y]); } return r; },
    bush_del: () => { const p = pick(k => k === 'B'); return p && [['RemoveBush', ...p]]; },
    wall_add: () => { const p = pick(k => k === '.'); return p && [['AddWall', ...p]]; },
    wall_del: () => { const p = pick(k => k === 'W'); return p && [['RemoveWall', ...p]]; },
  };
  const names = Object.keys(ops);
  let made = 0;
  for (let attempt = 0; made < n && attempt < n * 30; attempt++) {
    h = load();
    const edits = [];
    for (let e = 0; e < nEdits; e++) {
      const r = ops[names[(rnd() * names.length) | 0]]();
      if (!r) continue;
      for (const [fn, X, Y] of r) if (!rc(x[`MapBuilder_${fn}`](h, X, Y))) edits.push([fn, X, Y]);
    }
    if (edits.length && !rc(x.MapBuilder_VerifyIntegrity(h)) && !rc(x.MapBuilder_Encode(h, out, out + 4))) {
      const p = view().getUint32(out, true), len = view().getUint32(out + 4, true);
      const file = path.join(outDir, `${base}-v${String(made).padStart(2, '0')}.map26a`);
      fs.writeFileSync(file, Buffer.from(new Uint8Array(x.memory.buffer, p, len)));
      console.log(JSON.stringify({ file, edits }));
      made++;
    }
    x.MapBuilder_Destroy(h);
  }
  if (made < n) console.error(`only ${made}/${n} variants for ${base}`);
}

if (require.main === module) main();
module.exports = { loadEngine };
