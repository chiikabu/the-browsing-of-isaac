import test from 'node:test';
import assert from 'node:assert/strict';
import { existsSync, readFileSync } from 'node:fs';
import { join, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';
import { Script, runInNewContext } from 'node:vm';
import { f32, collectibleTotal, readRun } from '../scripts/recomp/web/touch_game.mjs';
import { createTouchControls } from '../scripts/recomp/web/touch_controls.mjs';

const root = join(dirname(fileURLToPath(import.meta.url)), '..');
const bootSrc = readFileSync(join(root, 'scripts', 'recomp', 'web', 'boot_web.mjs'), 'utf8');

function refF32(u) {
  const v = new DataView(new ArrayBuffer(4));
  v.setUint32(0, u >>> 0, true);
  return v.getFloat32(0, true);
}

test('R45 animationTick uses a shared watchdog in steady-state visible play with zero per-frame timer churn', async () => {
  let now = 1000;
  let seq = 0;
  let setCount = 0;
  let clearCount = 0;
  const frames = new Map();
  const timers = new Map();
  const cancelled = [];
  const M = {};
  const info = { env: { __asyncjs__isaac_yield_js: true } };

  const ctx = {
    window: {},
    document: { hidden: false },
    performance: { now: () => now },
    m: M,
    cfg: { ENV: {} },
    info,
    WebAssembly: { Suspending: function (fn) { return fn; } },
    requestAnimationFrame(fn) { frames.set(++seq, fn); return seq; },
    cancelAnimationFrame(id) { cancelled.push(id); frames.delete(id); },
    setTimeout(fn, ms) { setCount++; const id = ++seq; timers.set(id, { fn, ms, due: now + ms }); return id; },
    clearTimeout(id) { if (timers.delete(id)) clearCount++; },
    MessageChannel: class {
      port1 = {};
      port2 = { postMessage: () => this.port1.onmessage() };
    },
  };
  const slice = bootSrc.slice(bootSrc.indexOf('let guestResumeWaiters'), bootSrc.indexOf('const cfg = {'));
  new Script(`${slice}\nwrapYieldImport(info);`).runInNewContext(ctx);
  const run = info.env.__asyncjs__isaac_yield_js;

  const flushDueTimers = () => {
    for (const [id, t] of [...timers]) {
      if (t.due <= now) {
        timers.delete(id);
        t.fn();
      }
    }
  };
  const fireRaf = () => {
    assert.equal(frames.size, 1);
    const [id, fn] = [...frames][0];
    frames.delete(id);
    fn(now);
  };

  // Warm up 4 visible frames so steady-state watchdog engages
  for (let i = 0; i < 4; i++) {
    now += 16;
    const p = run(5);
    fireRaf();
    assert.equal(await p, 1);
  }

  const setsBefore = setCount;
  const clearsBefore = clearCount;

  // Run 60 visible frames (~1 second at 60 FPS): watchdog should re-arm at most ~4 times, NOT 60!
  for (let i = 0; i < 60; i++) {
    now += 16.67;
    flushDueTimers();
    const p = run(5);
    fireRaf();
    assert.equal(await p, 1);
  }
  const steadySets = setCount - setsBefore;
  const steadyClears = clearCount - clearsBefore;
  assert.ok(steadySets <= 6, `expected <= 6 watchdog setTimeout calls over 60 visible frames, got ${steadySets}`);
  assert.equal(steadyClears, 0, `expected 0 per-frame clearTimeout calls in steady-state visible play, got ${steadyClears}`);

  // Stall rAF in steady state: watchdog MUST fire fallback and increment isaacYieldNoRaf
  const noRafBefore = M.isaacYieldNoRaf || 0;
  now += 5;
  const stalled = run(5);
  assert.equal(frames.size, 1);
  const startNow = now;
  let steps = 0;
  while (timers.size > 0 && steps++ < 10) {
    const nextDue = Math.min(...[...timers.values()].map((t) => t.due));
    now = nextDue;
    flushDueTimers();
    await new Promise(setImmediate);
  }
  assert.equal(await stalled, 1);
  assert.equal(frames.size, 0, 'stalled rAF must be cancelled by watchdog');
  assert.equal(M.isaacYieldNoRaf, noRafBefore + 1);
  assert.ok(now - startNow <= 260, `watchdog fired too late: ${now - startNow}ms`);

  // Pause during an outstanding steady-state animationTick MUST keep its watchdog fallback alive
  for (let i = 0; i < 4; i++) {
    now += 16.67;
    const pw = run(5);
    fireRaf();
    assert.equal(await pw, 1);
  }
  const midPauseWait = run(5);
  assert.equal(frames.size, 1);
  ctx.window.isaacSetGuestPaused(true);
  assert.ok(timers.size >= 1, 'pausing during an outstanding wait must NOT strip its fallback timer');
  let pSteps = 0;
  while (timers.size > 0 && pSteps++ < 10) {
    const nextDue = Math.min(...[...timers.values()].map((t) => t.due));
    now = nextDue;
    flushDueTimers();
    await new Promise(setImmediate);
  }
  assert.equal(await midPauseWait, 1);
  ctx.window.isaacSetGuestPaused(false);

  // Pause when idle clears timers cleanly and resume resolves
  ctx.window.isaacSetGuestPaused(true);
  assert.equal(timers.size, 0, 'pausing when idle clears shared watchdog');
  const pausedWait = run(5);
  assert.equal(timers.size + frames.size, 0);
  ctx.window.isaacSetGuestPaused(false);
  assert.equal(await pausedWait, 1);

  // Hidden tab wakes via 250ms fallback timer without scheduling rAF
  ctx.document.hidden = true;
  const hiddenWait = run(5);
  assert.equal(frames.size, 0);
  assert.equal(timers.size, 1);
  const [hid, ht] = [...timers][0];
  assert.equal(ht.ms, 250);
  timers.delete(hid);
  ht.fn();
  assert.equal(await hiddenWait, 1);
});

test('R45 fastStopCandidate rejects routine [isaac] log lines without invoking STOP_LINE regex', () => {
  const start = bootSrc.indexOf('const STOP_LINE =');
  const end = bootSrc.indexOf('let oomLines = 0;');
  const snippet = bootSrc.slice(start, end);
  const stopLineMatch = bootSrc.match(/const STOP_LINE = \/(.+)\/;/);
  assert.ok(stopLineMatch);
  const stopRe = new RegExp(stopLineMatch[1]);
  const ctx = {};
  runInNewContext(snippet + '\nthis.fast = fastStopCandidate;\nthis.re = STOP_LINE;', ctx);

  for (const hit of [
    '[isaac][TRAP] out of bounds',
    '[isaac][c++] _CxxThrowException',
    '[isaac][crt] abort()',
    '[isaac][k32] TerminateProcess(1)',
    '[isaac][heap] OUT OF MEMORY (100)',
    '[isaac][lua] call stack exhausted',
    '[isaac] ==== STOPPING ====',
    '[isaac] reason: bad',
    '[isaac][gl] ok\n[isaac][TRAP] late hit',
  ]) {
    assert.equal(ctx.re.test(hit), true, `STOP_LINE matches: ${hit}`);
    assert.equal(ctx.fast(hit), true, `fastStopCandidate accepts: ${hit}`);
  }
  for (const miss of [
    '',
    'short',
    'no prefix warning',
    '[isaac][gl] frame 120',
    '[isaac][fs] pread 1048576 bytes',
    '[isaac][audio] buffer underrun',
    '[isaac][win] window shown',
  ]) {
    assert.equal(stopRe.test(miss), false);
    assert.equal(ctx.fast(miss), false, `fastStopCandidate rejects: ${miss}`);
  }
});

test('R45 isaacPresent bounds keep=N diagnostic frame retention without unbounded growth or sort', () => {
  const makeHarness = (query) => {
    const heap = new Uint8Array(64);
    for (let i = 0; i < heap.length; i++) heap[i] = i;
    const ctx = {
      params: new URLSearchParams(query),
      KEEP_FRAMES: 6,
      window: { isaacFrames: [] },
      cfg: {},
      m: { HEAPU8: heap },
    };
    const start = bootSrc.indexOf('let presented = 0;');
    const end = bootSrc.indexOf('const interactive = ');
    const presentStart = bootSrc.indexOf('cfg.isaacPresent = (ptr, w, h) => {');
    const presentEnd = bootSrc.indexOf('// ---- scripted input', presentStart);
    const code = bootSrc.slice(start, end) + '\n' + bootSrc.slice(presentStart, presentEnd)
      + '\nthis.setWanted = (n) => { wantedFrame = n; };';
    runInNewContext(code, ctx);
    return ctx;
  };

  // Default cap (64) with keep=1 across 150 frames
  const h1 = makeHarness('keep=1');
  for (let n = 1; n <= 150; n++) {
    h1.setWanted(n);
    h1.cfg.isaacPresent(0, 1, 1);
  }
  assert.equal(h1.window.isaacFrames.length, 64);
  assert.equal(h1.window.isaacFrames[0].n, 87);
  assert.equal(h1.window.isaacFrames[63].n, 150);

  // Explicit keepMax=10 with keep=2: tail keeps last 6 frames (35..40), pinned keeps newest 4 evicted even frames (28..34)
  const h2 = makeHarness('keep=2&keepMax=10');
  for (let n = 1; n <= 40; n++) {
    h2.setWanted(n);
    h2.cfg.isaacPresent(0, 1, 1);
  }
  const ns = Array.from(h2.window.isaacFrames, (f) => f.n);
  assert.equal(ns.length, 10);
  assert.deepEqual(ns, [28, 30, 32, 34, 35, 36, 37, 38, 39, 40]);

  // Small keepMax === KEEP_FRAMES (6) with keep=2 still preserves the final even frame (40)!
  const hSmall = makeHarness('keep=2&keepMax=6');
  for (let n = 1; n <= 40; n++) {
    hSmall.setWanted(n);
    hSmall.cfg.isaacPresent(0, 1, 1);
  }
  assert.deepEqual(Array.from(hSmall.window.isaacFrames, (f) => f.n), [35, 36, 37, 38, 39, 40]);

  // Normal small run (keep=50, frames 1..100) keeps sampled 50 + final 6 frames (95..100)
  const h3 = makeHarness('keep=50');
  for (let n = 1; n <= 100; n++) {
    h3.setWanted(n);
    h3.cfg.isaacPresent(0, 1, 1);
  }
  assert.deepEqual(Array.from(h3.window.isaacFrames, (f) => f.n), [50, 95, 96, 97, 98, 99, 100]);
});

test('R45 touch_game f32 is bit-exact and zero-allocation', () => {
  const cases = [
    0x00000000, // +0
    0x80000000, // -0
    0x3f800000, // 1.0
    0xbf800000, // -1.0
    0x3f000000, // 0.5
    0xc4938000, // -1180.0
    0x7f800000, // +Inf
    0xff800000, // -Inf
    0x7fc00000, // quiet NaN
    0x00000001, // smallest positive subnormal
    0x40490fdb, // ~pi
  ];
  const expected = cases.map(refF32);

  const OrigAB = globalThis.ArrayBuffer;
  const OrigDV = globalThis.DataView;
  try {
    globalThis.ArrayBuffer = function () { throw new Error('unexpected ArrayBuffer alloc'); };
    globalThis.DataView = function () { throw new Error('unexpected DataView alloc'); };
    for (let i = 0; i < cases.length; i++) {
      const got = f32(cases[i]);
      const exp = expected[i];
      if (Number.isNaN(exp)) assert.ok(Number.isNaN(got), `NaN for 0x${cases[i].toString(16)}`);
      else assert.ok(Object.is(got, exp), `bit-exact mismatch for 0x${cases[i].toString(16)}: got ${got}, exp ${exp}`);
    }
  } finally {
    globalThis.ArrayBuffer = OrigAB;
    globalThis.DataView = OrigDV;
  }
});

test('R45 touch_game collectibleTotal matches G.u32 loop using cached Int32Array fast path', () => {
  const makeGuest = (bufBytes) => {
    let heap = new Uint8Array(bufBytes);
    let u32Calls = 0;
    const u32 = (va) => {
      u32Calls++;
      va >>>= 0;
      return (heap[va] | (heap[va + 1] << 8) | (heap[va + 2] << 16) | (heap[va + 3] << 24)) >>> 0;
    };
    const u8 = (va) => heap[va >>> 0] || 0;
    const setI32 = (va, val) => {
      const v = new DataView(heap.buffer);
      v.setInt32(va, val, true);
    };
    const grow = (newBytes) => {
      const next = new Uint8Array(newBytes);
      next.set(heap);
      heap = next;
    };
    return {
      G: { u8, u32, heapU8: () => heap },
      setI32,
      grow,
      resetCalls: () => { u32Calls = 0; },
      calls: () => u32Calls,
    };
  };

  const refSum = (G, begin, end) => {
    let total = 0;
    for (let at = begin; at < end; at += 4) total += (G.u32(at) | 0);
    return total;
  };

  const h = makeGuest(0x10000);
  const player = 0x1000;
  const vec = 0x4000;
  // Dense 4096-word vector (max allowed span = 0x4000)
  h.setI32(player + 0x16c8, vec);
  h.setI32(player + 0x16cc, vec + 0x4000);
  let exp = 0;
  for (let i = 0; i < 4096; i++) {
    const val = (i % 7 === 0) ? (i % 5) : (i === 13 ? -2 : 0);
    h.setI32(vec + i * 4, val);
    exp += val;
  }
  h.resetCalls();
  const got = collectibleTotal(h.G, player);
  assert.equal(got, exp);
  // Only 2 G.u32 calls for begin/end pointers, NOT 4098!
  assert.equal(h.calls(), 2);

  // Over-limit span (> 0x4000) returns 0
  h.setI32(player + 0x16cc, vec + 0x4004);
  assert.equal(collectibleTotal(h.G, player), 0);

  // Buffer growth invalidates cached Int32Array cleanly
  h.setI32(player + 0x16cc, vec + 16);
  h.grow(0x20000);
  h.setI32(vec + 0, 10);
  h.setI32(vec + 4, -3);
  h.setI32(vec + 8, 5);
  h.setI32(vec + 12, 2);
  assert.equal(collectibleTotal(h.G, player), 14);

  // Unaligned vector falls back cleanly to G.u32 loop and stays bit-exact
  const uvec = 0x8002;
  h.setI32(player + 0x16c8, uvec);
  h.setI32(player + 0x16cc, uvec + 12);
  h.setI32(uvec + 0, 7);
  h.setI32(uvec + 4, 8);
  h.setI32(uvec + 8, 9);
  const expUnaligned = refSum(h.G, uvec, uvec + 12);
  h.resetCalls();
  assert.equal(collectibleTotal(h.G, player), expUnaligned);
  assert.equal(h.calls(), 5); // 2 ptr reads + 3 word reads

  // Mock guest without heapU8 still works via readRun
  const mock = new Map([
    [0x00c7169c, 0x1000], [0x00c71678, 0x2000],
    [0x2000 + 0x1baa8, 0x3000], [0x2000 + 0x1baac, 0x3004], [0x3000, 0x4000],
    [0x4000 + 0x16c8, 0x5000], [0x4000 + 0x16cc, 0x5008], [0x5000, 3], [0x5004, 4],
  ]);
  const r = readRun({ u8: () => 0, u32: (va) => mock.get(va) || 0 });
  assert.equal(r.players[0].collectibles, 7);
});

test('R45 touch_controls skips redundant refreshes when unavailable and keeps input/release live', () => {
  const makeClassList = () => {
    const s = new Set();
    return {
      add: (...a) => a.forEach((x) => s.add(x)),
      remove: (...a) => a.forEach((x) => s.delete(x)),
      contains: (x) => s.has(x),
      toggle: (x, f) => { const on = f === undefined ? !s.has(x) : !!f; if (on) s.add(x); else s.delete(x); return on; },
    };
  };
  const makeCtx = () => ({ imageSmoothingEnabled: false, clearRect() {}, drawImage() {}, fillRect() {} });
  const makeEl = (tag) => ({
    tagName: tag.toUpperCase(), id: '', className: '', dataset: {}, style: {}, hidden: false,
    width: 0, height: 0, value: '', classList: makeClassList(), _listeners: new Map(),
    setAttribute() {}, remove() {}, append() {}, focus() {}, blur() {},
    addEventListener(k, fn) { if (!this._listeners.has(k)) this._listeners.set(k, []); this._listeners.get(k).push(fn); },
    removeEventListener(k, fn) { const l = this._listeners.get(k); if (l) this._listeners.set(k, l.filter((x) => x !== fn)); },
    getContext: () => makeCtx(),
    querySelector(sel) {
      if (sel === '.touch-bar') return barEl;
      if (sel === '.touch-keys') return keysEl;
      if (sel === '.touch-back') return backEl;
      if (sel === '.touch-pad') return padEl;
      if (sel === '.touch-stick-knob') return makeEl('span');
      return makeEl('div');
    },
    querySelectorAll() { return [moveEl, fireEl]; },
    set innerHTML(_v) {},
    contains() { return false; },
  });

  const barEl = makeEl('canvas'), keysEl = makeEl('input'), backEl = makeEl('canvas'), padEl = makeEl('div');
  const moveEl = makeEl('div'); moveEl.dataset.stick = 'move';
  const fireEl = makeEl('div'); fireEl.dataset.stick = 'fire';
  const mainEl = makeEl('main'), stageEl = makeEl('div'), docEl = makeEl('html');
  stageEl.getBoundingClientRect = () => ({ left: 0, top: 0, width: 960, height: 540 });

  const rafQueue = [];
  const docListeners = new Map(), winListeners = new Map();
  let now = 0, frame = 5, ready = false, blocked = false, reads = 0;
  const prev = {
    window: globalThis.window, document: globalThis.document, location: globalThis.location,
    requestAnimationFrame: globalThis.requestAnimationFrame, cancelAnimationFrame: globalThis.cancelAnimationFrame,
    innerWidth: globalThis.innerWidth, innerHeight: globalThis.innerHeight,
    getComputedStyle: globalThis.getComputedStyle, ResizeObserver: globalThis.ResizeObserver,
    performance: globalThis.performance, setInterval, clearInterval,
  };
  globalThis.performance = { now: () => now };
  globalThis.setInterval = () => 1;
  globalThis.clearInterval = () => {};
  globalThis.innerWidth = 960;
  globalThis.innerHeight = 540;
  globalThis.getComputedStyle = () => ({ paddingLeft: '0', paddingRight: '0', paddingBottom: '0' });
  globalThis.ResizeObserver = undefined;
  globalThis.location = { search: '?touch=1' };
  let rafSeq = 0;
  const rafMap = new Map();
  globalThis.requestAnimationFrame = (fn) => { const id = ++rafSeq; rafMap.set(id, fn); return id; };
  globalThis.cancelAnimationFrame = (id) => { rafMap.delete(id); };
  globalThis.document = {
    hidden: false, activeElement: null, documentElement: docEl,
    querySelector: (s) => (s === 'main' ? mainEl : null),
    getElementById: (id) => (id === 'stage' ? stageEl : null),
    createElement: (t) => makeEl(t),
    addEventListener(k, fn) { if (!docListeners.has(k)) docListeners.set(k, []); docListeners.get(k).push(fn); },
    removeEventListener(k, fn) { const l = docListeners.get(k); if (l) docListeners.set(k, l.filter((x) => x !== fn)); },
  };
  globalThis.window = {
    isaacFrame: frame,
    matchMedia: () => ({ matches: true, addEventListener() {}, removeEventListener() {} }),
    addEventListener(k, fn) { if (!winListeners.has(k)) winListeners.set(k, []); winListeners.get(k).push(fn); },
    removeEventListener(k, fn) { const l = winListeners.get(k); if (l) winListeners.set(k, l.filter((x) => x !== fn)); },
  };

  try {
    const tc = createTouchControls({
      readFrame: () => frame,
      readState: () => {
        reads++;
        return { ready, running: true, transit: false, cinematic: false, cutscene: false, paused: false, menu: 0, twins: false, better: false, frame, blocked };
      },
      emit() {},
      guest: () => null,
      readAsset: async () => null,
    });
    const stepRaf = (dt = 16) => {
      now += dt;
      const first = rafMap.entries().next();
      if (!first.done) { rafMap.delete(first.value[0]); first.value[1](now); }
    };

    // Initial tick while unavailable (!ready)
    stepRaf(16);
    const r1 = reads;
    // 10 more rAF ticks at 16ms each (< 200ms) while !ready and same frame -> ZERO extra readState!
    for (let i = 0; i < 10; i++) stepRaf(16);
    assert.equal(reads, r1, 'unavailable unchanged frame throttles readState below 60 Hz');

    // After >= 200ms passes, poll picks up ready=true immediately
    ready = true;
    stepRaf(60);
    assert.equal(reads, r1 + 1, 'throttled poll notices ready flip');

    // While hidden, even after 1000ms, unchanged frame does ZERO readState calls
    globalThis.document.hidden = true;
    for (const fn of docListeners.get('visibilitychange') || []) fn();
    const rHidden = reads;
    for (let i = 0; i < 10; i++) stepRaf(100);
    assert.equal(reads, rHidden, 'hidden unavailable state skips all redundant refreshes');

    // Returning visible immediately wakes and refreshes
    globalThis.document.hidden = false;
    for (const fn of docListeners.get('visibilitychange') || []) fn();
    assert.ok(reads > rHidden, 'visibilitychange wakes refresh immediately');

    // Blocked modal flips unavailable (1 settle tick runs after mode->off layout invalidation)
    blocked = true;
    frame = 6;
    stepRaf(16);
    stepRaf(16);
    const rBlocked = reads;
    for (let i = 0; i < 8; i++) stepRaf(16);
    assert.equal(reads, rBlocked, 'blocked modal throttles unchanged-frame refreshes');

    tc.destroy();
  } finally {
    for (const [k, v] of Object.entries(prev)) {
      if (v === undefined) delete globalThis[k];
      else globalThis[k] = v;
    }
  }
});

test('R45 bench_r45 strictly separates unprofiled cadence from V8 profiler attribution', (t) => {
  const benchPath = join(root, '.scratch', 'perf-r45', 'bench_r45.mjs');
  if (!existsSync(benchPath)) {
    return t.skip('optional local scratch harness .scratch/perf-r45/bench_r45.mjs not present');
  }
  const src = readFileSync(benchPath, 'utf8');
  const stopCadIdx = src.indexOf('window.__benchStopCad()');
  const profStartIdx = src.indexOf("cdp.send('Profiler.start')");
  const profStopIdx = src.indexOf("cdp.send('Profiler.stop')");
  assert.ok(stopCadIdx > 0 && profStartIdx > stopCadIdx && profStopIdx > profStartIdx,
    'Profiler.start/stop must execute strictly AFTER __benchStopCad() completes');
  assert.ok(src.includes('cadenceProfiled: false'), 'report explicitly tags cadence as unprofiled');
  assert.ok(src.includes('checkEquivalence('), 'summary includes explicit entity/room/tick equivalence checks');
  assert.ok(src.includes('hashWasm('), 'report hashes boot.wasm for immutable baseline verification');
  for (const id of [
    'van-regular-cpu1', 'van-heavy-cpu4', 'van-low2-cpu4',
    'ff-r3068-cpu1', 'ff-fight50-cpu1', 'ff-fight50-cpu4', 'ff-low1-cpu4',
  ]) {
    assert.ok(src.includes(`'${id}'`), `bench_r45 includes scenario ${id}`);
  }
});
