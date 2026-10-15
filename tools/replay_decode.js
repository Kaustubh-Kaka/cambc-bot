#!/usr/bin/env node
// Decode .repl26a replays with the game engine's own WebAssembly build (the one the visualiser uses),
// headlessly: final round, outcome, both teams' tributed gems, both drafts, and a score timeline.
//
//   node tools/replay_decode.js <engine.wasm> <replay.zip|replay.repl26a> [...more] [--timeline N]
//
// Prints one JSON object per replay. The engine wasm is served by `cambc mapeditor --no-browser`
// (assets/v0_0_1-*.wasm); tools/replay_stats.py fetches and caches it. Struct offsets come from the
// visualiser bundle (snapshot ABI 1, size 184696; header fields at fixed offsets; drafts at 179516).
'use strict';
const fs = require('fs');

const CHAMPS = ['ryth', 'vesper_vale', 'vendetta', 'cassi_and_issac', 'stellar', 'prism', 'marcella',
                'willow', 'ren', 'varg', 'tavi'];
const SNAPSHOT_SIZE = 184696, SNAPSHOT_ABI = 1, DRAFT_OFF = 179516;
const OBSERVER = { team: 2, champion: 0xFFFFFFFF };

function loadEngine(path) {
  let memory;
  const view = () => new DataView(memory.buffer);
  const wasi = {
    random_get(p, n) { const b = new Uint8Array(memory.buffer, p, n); for (let i = 0; i < n; i++) b[i] = (Math.random() * 256) | 0; return 0; },
    environ_sizes_get(a, b) { view().setUint32(a, 0, true); view().setUint32(b, 0, true); return 0; },
    environ_get() { return 0; },
    fd_close(fd) { return fd <= 2 ? 0 : 8; },
    fd_fdstat_get(fd, p) { if (fd > 2) return 8; const v = view(); v.setUint8(p, 2); v.setUint16(p + 2, 0, true); v.setBigUint64(p + 8, 0n, true); v.setBigUint64(p + 16, 0n, true); return 0; },
    fd_prestat_get() { return 8; },
    fd_prestat_dir_name() { return 8; },
    fd_read(fd, iov, n, out) { if (fd !== 0) return 8; view().setUint32(out, 0, true); return 0; },
    fd_seek(fd) { return fd <= 2 ? 70 : 8; },
    fd_write(fd, iov, n, out) {  // swallow engine logging, report bytes written
      let c = 0; const v = view();
      for (let i = 0; i < n; i++) c += v.getUint32(iov + i * 8 + 4, true);
      v.setUint32(out, c, true); return 0;
    },
    proc_exit(code) { throw new Error(`engine exited ${code}`); },
  };
  const inst = new WebAssembly.Instance(new WebAssembly.Module(fs.readFileSync(path)), { wasi_snapshot_preview1: wasi });
  memory = inst.exports.memory;
  const x = inst.exports;
  x._initialize();
  const outBuf = x.Engine_Malloc(32);
  const cstr = p => { const b = new Uint8Array(memory.buffer); let e = p; while (b[e]) e++; return Buffer.from(b.subarray(p, e)).toString(); };
  const check = rc => { if (rc !== 0) throw new Error(`engine error ${rc}: ${cstr(x.GetLastErrorMsg())}`); };
  if (x.Game_Visualiser_SnapshotSize() !== SNAPSHOT_SIZE) throw new Error('unsupported snapshot layout (engine version changed)');
  return { x, view, check, outBuf };
}

function decode(E, bytes, timelinePoints) {
  const { x, view, check, outBuf } = E;
  const src = x.Engine_Malloc(bytes.length);
  new Uint8Array(x.memory.buffer, src, bytes.length).set(bytes);
  try { check(x.Game_FromReplayFileBytes(src, bytes.length, outBuf)); } finally { x.Engine_Free(src); }
  const game = view().getBigUint64(outBuf, true);
  const snap = x.Engine_Malloc(SNAPSHOT_SIZE), args = x.Engine_Malloc(128);
  try {
    check(x.Game_Visualiser_Timeline_GetMain(game, outBuf));
    const main = view().getBigUint64(outBuf, true);
    check(x.Game_Visualiser_Timeline_Info(game, main, args, args + 8, args + 16));
    const size = view().getUint32(args, true);
    const persp = args + 48;
    const read = () => {
      view().setUint32(persp, OBSERVER.team, true); view().setUint32(persp + 4, OBSERVER.champion, true);
      check(x.Game_Visualiser_ReadState(game, persp, snap));
      const v = view(), u = o => v.getUint32(snap + o, true), i = o => v.getInt32(snap + o, true);
      if (u(0) !== SNAPSHOT_ABI) throw new Error('unsupported snapshot ABI');
      const drafts = [0, 1].map(t => [0, 1, 2, 3, 4].map(k => i(DRAFT_OFF + 12 + t * 20 + k * 4))
        .slice(0, u(DRAFT_OFF + 4 + t * 4)).map(c => CHAMPS[c] ?? `#${c}`));
      return { round: u(8), outcome: u(28), gems: [Number(v.getBigUint64(snap + 32, true)), Number(v.getBigUint64(snap + 40, true))], drafts };
    };
    const timeline = [];
    if (timelinePoints > 0) {
      for (let k = 1; k <= timelinePoints; k++) {
        check(x.Game_Visualiser_Timeline_Seek(game, main, Math.floor((size - 1) * k / timelinePoints), 0));
        const s = read();
        timeline.push([s.round, s.gems[0], s.gems[1]]);
      }
    }
    // Seeking to position `size` (one past the last recorded input) applies the final resolution,
    // e.g. the winning tribute; size-1 can stop just short of it. Fall back to stepping if refused.
    let fin;
    if (x.Game_Visualiser_Timeline_Seek(game, main, size, 0) === 0) {
      fin = read();
    } else {
      check(x.Game_Visualiser_Timeline_Seek(game, main, size - 1, 0));
      fin = read();
      for (let k = 0; k < 64 && fin.outcome === 0; k++) {
        if (x.Game_Visualiser_Timeline_ReplayNext(game, 1) !== 0) break;
        fin = read();
      }
    }
    return { ...fin, steps: size, timeline };
  } finally {
    x.Engine_Free(snap); x.Engine_Free(args); x.Game_Destroy(game);
  }
}

// --- per-round unit state (--units) ---------------------------------------------------------------
// Snapshot record layouts (visualiser bundle, table `Nt` and reader `Jt`):
//   champions: count @120, records @140 stride 456 (16 max); per-entity extras: kda @184504 + idx*12
//   camps:     count @124, records @7436 stride 232;  groups: count @128, records @123436 stride 20
//   wards:     count @132, records @133436 stride 40
// Champion record: entity idx @4, team @8 (0 = side a), type @12 (UNIT_TYPES), pos @20/24, hp f32 @28,
// max hp @32, alive @224, respawn @228, gold @232, gems @236, item counts @240 (ITEMS order),
// consumables @412 (CONSUMABLES order), channel timer @436, channel type @440 (1 recall, 2 tribute).
const UNIT_TYPES = ['ryth', 'vesper_vale', 'vendetta', 'cassi', 'issac', 'stellar', 'prism', 'marcella',
                    'willow', 'ren', 'varg', 'tavi'];
const CAMP_TYPES = ['wolf', 'elk', 'gem_cluster', 'gold_cluster', 'monolith'];
const ITEMS = [];
for (const fam of ['monster', 'power', 'durability', 'treasure', 'jungle', 'home', 'bruiser'])
  for (const stat of ['strength', 'focus', 'health'])
    ITEMS.push(`${fam}_shard_of_${stat}`, `${fam}_emblem_of_${stat}`);
const CONSUMABLES = ['crystal', 'control_ward', 'altar_lock', 'teleport'];

// Walks the main timeline one engine step at a time (a whole game takes ~2 s; seeking per position is
// quadratic) and records the state at the start of every round.
//   champs[k] = {idx, team, type}; rounds[r] = round number; sub[r] = [gems a, gems b]
//   state[k][r] = [x, y, hp, alive, gems, gold, channel type, channel timer, kills, deaths, assists]
//   items[k] = [[round, {item: count}], ...] whenever item or consumable counts change
//   camps = [{group, type, x, y}]; groups[r] = [[state, capture team], ...] per group
//   wards = [[round, team, owner idx, x, y], ...] when a ward appears; locks[r] = [[x, y, team, hits]]
//   final = {round, outcome, sub, state[k]} after the last resolution (the winning tribute)
function units(E, bytes) {
  const { x, view, check, outBuf } = E;
  const src = x.Engine_Malloc(bytes.length);
  new Uint8Array(x.memory.buffer, src, bytes.length).set(bytes);
  try { check(x.Game_FromReplayFileBytes(src, bytes.length, outBuf)); } finally { x.Engine_Free(src); }
  const game = view().getBigUint64(outBuf, true);
  const snap = x.Engine_Malloc(SNAPSHOT_SIZE), args = x.Engine_Malloc(128), LOCK_CAP = 64;
  const lockBuf = x.Engine_Malloc(LOCK_CAP * 28);
  try {
    check(x.Game_Visualiser_Timeline_GetMain(game, outBuf));
    const main = view().getBigUint64(outBuf, true);
    check(x.Game_Visualiser_Timeline_Seek(game, main, 0, 0));
    const persp = args + 48;
    const setPersp = () => { view().setUint32(persp, OBSERVER.team, true); view().setUint32(persp + 4, OBSERVER.champion, true); };
    const out = { champs: [], rounds: [], sub: [], state: [], items: [], camps: [], groups: [], wards: [], locks: [] };
    const lastItems = [], seenWards = new Set();
    let last = -1;
    for (;;) {
      setPersp();
      check(x.Game_Visualiser_ReadState(game, persp, snap));
      const v = view(), u = o => v.getUint32(snap + o, true), i = o => v.getInt32(snap + o, true);
      const round = u(8), phase = u(24);
      if (round !== last && phase !== 12) {  // 12 = draft
        last = round;
        out.rounds.push(round);
        out.sub.push([Number(v.getBigUint64(snap + 32, true)), Number(v.getBigUint64(snap + 40, true))]);
        const n = u(120);
        for (let k = 0; k < n; k++) {
          const b = 140 + k * 456, idx = u(b + 4);
          if (!out.champs[k]) {
            out.champs[k] = { idx, team: u(b + 8), type: UNIT_TYPES[u(b + 12)] ?? `#${u(b + 12)}` };
            out.state[k] = []; out.items[k] = []; lastItems[k] = '';
          }
          const kda = [0, 1, 2].map(j => u(184504 + idx * 12 + j * 4));
          out.state[k].push([i(b + 20), i(b + 24), Math.round(v.getFloat32(snap + b + 28, true)), u(b + 224),
                             u(b + 236), u(b + 232), u(b + 440), i(b + 436), ...kda]);
          const inv = {};
          ITEMS.forEach((name, j) => { const c = u(b + 240 + j * 4); if (c) inv[name] = c; });
          CONSUMABLES.forEach((name, j) => { const c = u(b + 412 + j * 4); if (c) inv[name] = c; });
          inv.max_hp = Math.round(v.getFloat32(snap + b + 32, true));
          const key = JSON.stringify(inv);
          if (key !== lastItems[k]) { out.items[k].push([round, inv]); lastItems[k] = key; }
        }
        if (!out.camps.length) {
          for (let k = 0; k < u(124); k++) {
            const b = 7436 + k * 232;
            out.camps.push({ group: u(b + 224), type: CAMP_TYPES[u(b + 12)] ?? `#${u(b + 12)}`, x: i(b + 20), y: i(b + 24) });
          }
        }
        const groups = [];
        for (let k = 0; k < u(128); k++) groups.push([u(123436 + k * 20), u(123436 + k * 20 + 8)]);
        out.groups.push(groups);
        for (let k = 0; k < u(132); k++) {
          const b = 133436 + k * 40, key = `${u(b + 4)}:${i(b + 20)}:${i(b + 24)}`;
          if (!seenWards.has(key)) { seenWards.add(key); out.wards.push([round, u(b + 16), u(b + 12), i(b + 20), i(b + 24)]); }
        }
        setPersp();
        const locks = [];
        if (x.Game_API_GetAltarLocks(game, persp, lockBuf, LOCK_CAP, args) === 0) {
          const w = view(), cnt = Math.min(w.getUint32(args, true), LOCK_CAP);
          for (let k = 0; k < cnt; k++) {
            const b = lockBuf + k * LOCK_STRIDE;
            locks.push([w.getInt32(b + 12, true), w.getInt32(b + 16, true), w.getUint32(b + 8, true), w.getUint32(b + 20, true)]);
          }
        }
        out.locks.push(locks);
      }
      if (u(28) !== 0) break;  // outcome decided
      if (x.Game_Visualiser_Timeline_ReplayNext(game, 1) !== 0) break;
    }
    // Final resolution (the winning tribute lands after the last round start), as in decode().
    check(x.Game_Visualiser_Timeline_Info(game, main, args, args + 8, args + 16));
    const size = view().getUint32(args, true);
    if (x.Game_Visualiser_Timeline_Seek(game, main, size, 0) !== 0) check(x.Game_Visualiser_Timeline_Seek(game, main, size - 1, 0));
    setPersp();
    check(x.Game_Visualiser_ReadState(game, persp, snap));
    const v = view(), u = o => v.getUint32(snap + o, true), i = o => v.getInt32(snap + o, true);
    out.final = { round: u(8), outcome: u(28),
                  sub: [Number(v.getBigUint64(snap + 32, true)), Number(v.getBigUint64(snap + 40, true))],
                  state: out.champs.map((c, k) => {
                    const b = 140 + k * 456;
                    return [i(b + 20), i(b + 24), Math.round(v.getFloat32(snap + b + 28, true)), u(b + 224), u(b + 236),
                            u(b + 232), u(b + 440), i(b + 436), ...[0, 1, 2].map(j => u(184504 + c.idx * 12 + j * 4))];
                  }) };
    return out;
  } finally {
    x.Engine_Free(snap); x.Engine_Free(args); x.Engine_Free(lockBuf); x.Game_Destroy(game);
  }
}
const LOCK_STRIDE = 24;

function main() {
  const argv = process.argv.slice(2);
  let tl = 0;
  const ti = argv.indexOf('--timeline');
  if (ti >= 0) { tl = parseInt(argv[ti + 1], 10); argv.splice(ti, 2); }
  const ui = argv.indexOf('--units');
  if (ui >= 0) argv.splice(ui, 1);
  const [enginePath, ...files] = argv;
  const E = loadEngine(enginePath);
  for (const f of files) {
    try {
      const bytes = fs.readFileSync(f);
      console.log(JSON.stringify({ file: f, ...(ui >= 0 ? units(E, bytes) : decode(E, bytes, tl)) }));
    } catch (e) {
      console.log(JSON.stringify({ file: f, error: String(e.message || e) }));
    }
  }
}

main();
