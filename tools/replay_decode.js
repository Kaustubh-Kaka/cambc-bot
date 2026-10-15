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

function main() {
  const argv = process.argv.slice(2);
  let tl = 0;
  const ti = argv.indexOf('--timeline');
  if (ti >= 0) { tl = parseInt(argv[ti + 1], 10); argv.splice(ti, 2); }
  const [enginePath, ...files] = argv;
  const E = loadEngine(enginePath);
  for (const f of files) {
    try {
      console.log(JSON.stringify({ file: f, ...decode(E, fs.readFileSync(f), tl) }));
    } catch (e) {
      console.log(JSON.stringify({ file: f, error: String(e.message || e) }));
    }
  }
}

main();
