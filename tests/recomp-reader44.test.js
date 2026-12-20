import test from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { runInNewContext } from 'node:vm';
import { effectiveLowRamTier } from '../scripts/recomp/web/mods.mjs';

const boot = readFileSync(new URL('../scripts/recomp/web/boot_web.mjs', import.meta.url), 'utf8');
const section = (start, end) => {
  const a = boot.indexOf(start), b = boot.indexOf(end, a + 1);
  assert.ok(a !== -1 && b > a);
  return boot.slice(a, b);
};
const workerSource = runInNewContext(section('const READER_WORKER = ', 'let reader = null') + 'READER_WORKER');
const settle = () => new Promise(setImmediate);
const job = (key, len = 4) => [key, '/' + key, len];

function reader({ abortable = true, budget = 16, parallel = 4 } = {}) {
  const requests = [], answers = [], stats = [];
  const sandbox = {
    AbortController: abortable ? AbortController : undefined,
    setTimeout, clearTimeout,
    fetch(url, init) {
      return new Promise((resolve, reject) => {
        const signal = init?.signal;
        requests.push({ url, signal, reject, finish(size = 4, byte = 1) {
          resolve({ ok: true, status: 200, arrayBuffer: async () => new Uint8Array(size).fill(byte).buffer });
        } });
      });
    },
    postMessage(msg) {
      if (msg.want) answers.push(msg);
      if (msg.stageStat) stats.push(msg.stageStat);
    },
  };
  runInNewContext(workerSource + `
    selfCheck = () => ({ held, inflightBytes, stageHeld, stageInflightBytes, fetching, urgentActive,
      stageGen, queued: stageJobs.length - sji, cached: Array.from(cache.keys()) });
  `, sandbox);
  const send = (data) => sandbox.onmessage({ data });
  const state = () => {
    const s = sandbox.selfCheck();
    for (const [name, n] of Object.entries(s)) if (name !== 'cached') assert.ok(n >= 0, name + ' must not underflow');
    return { ...s, cached: Array.from(s.cached) };
  };
  const trail = (...jobs) => send({ jobs, budget, parallel });
  const stage = (...jobs) => send({ stagePrefetch: { jobs, budget: 16 } });
  const want = (key, id, ahead = [], len = 4) => send({ want: id, key, len, url: '/' + key, ahead });
  const clear = () => send({ clear: true, budget });
  trail();
  return { requests, answers, stats, state, trail, stage, want, clear, sandbox };
}

test('reader clear retires stale trail, ahead and queued stage jobs, preserving direct and promoted reads', async () => {
  const r = reader({ budget: 64, parallel: 8 });
  r.stage(job('stage'), job('queued'));
  r.trail(job('promote'), job('stale'));
  r.want('promote', 1, [job('ahead')]);
  r.want('direct', 2);
  const [stage, promoted, stale, ahead, direct] = r.requests;
  assert.ok(stage.signal.aborted, 'urgent promotion interrupts stage');
  r.clear();
  r.clear();
  assert.equal(r.state().stageGen, 3);
  assert.equal(r.state().queued, 0);
  assert.equal(r.state().held, 20);
  assert.ok(!promoted.signal.aborted && !direct.signal?.aborted);
  assert.ok(stale.signal.aborted && ahead.signal.aborted);
  stage.reject(new Error('abort'));
  stale.finish();
  ahead.finish();
  await settle();
  assert.equal(r.state().held, 8);
  assert.equal(r.state().stageHeld, 0);
  assert.deepEqual(r.state().cached, []);
  promoted.finish(4, 5);
  direct.finish(4, 6);
  await settle();
  assert.deepEqual(r.answers.map((a) => [a.want, a.hit, new Uint8Array(a.buf)[0]]), [[1, true, 5], [2, false, 6]]);
  assert.equal(r.requests.length, 5);
  assert.equal(r.state().held, 0);
  assert.equal(r.state().urgentActive, 0);
});

for (const abortable of [true, false]) {
  test('reader clear detaches stage even if fetch ignores abort, immediate same-key demand works, AbortController=' + abortable, async () => {
    const r = reader({ abortable });
    r.stage(job('a'), job('b'));
    r.clear();
    assert.equal(r.stats.at(-1).queued, 0);
    if (abortable) assert.ok(r.requests[0].signal.aborted);
    r.want('a', 7);
    assert.equal(r.requests.length, 2);
    r.requests[0].finish(4, 1);
    await settle();
    assert.equal(r.state().held, 4);
    assert.equal(r.state().stageHeld, 0);
    assert.deepEqual(r.state().cached, []);
    r.requests[1].finish(4, 2);
    await settle();
    assert.equal(new Uint8Array(r.answers[0].buf)[0], 2);
    assert.equal(r.state().held, 0);
    assert.equal(r.requests.length, 2);
  });
}

test('promoted stage survives floor replacement and clear, retaining a single reservation', async () => {
  const r = reader();
  r.stage(job('a'), job('b'));
  r.want('a', 42);
  r.stage(job('other'));
  r.clear();
  assert.equal(r.state().stageHeld, 4);
  assert.equal(r.requests[0].signal.aborted, false);
  r.requests[0].finish();
  await settle();
  assert.equal(r.answers[0].want, 42);
  assert.equal(r.answers[0].stageHit, true);
  assert.equal(r.requests.length, 1);
  assert.equal(r.state().held, 0);
  assert.equal(r.state().stageInflightBytes, 0);
});

test('a late decode cannot replace a new same-key window or release its reservation twice', async () => {
  const r = reader();
  let finishDecode;
  r.sandbox.decodeWin = () => new Promise((res) => { finishDecode = res; });
  r.trail(['window', '/old#w=0-3@0!1*0-4', 4]);
  r.requests[0].finish();
  await settle();
  assert.equal(r.state().fetching, 0);
  r.clear();
  r.trail(job('window'));
  r.requests[1].finish(4, 8);
  await settle();
  assert.equal(r.state().held, 8);
  finishDecode(new ArrayBuffer(6));
  await settle();
  assert.equal(r.state().held, 4);
  r.want('window', 3);
  assert.equal(new Uint8Array(r.answers[0].buf)[0], 8);
  assert.equal(r.state().held, 0);
});

test('trail and ahead skip oversized jobs and reconcile measured sizes, demand bypasses both caps', async () => {
  const r = reader({ budget: 10, parallel: 4 });
  r.trail(job('oversize', 11), job('fits', 6), job('over', 5), job('small', 3));
  assert.deepEqual(r.requests.map((q) => q.url), ['/fits', '/small']);
  r.requests[0].finish(8);
  await settle();
  assert.equal(r.state().held, 3, 'decoded bytes would overflow with another reservation');
  r.requests[1].finish(2);
  await settle();
  assert.equal(r.state().held, 2);
  r.want('now', 1, [job('over', 5), job('ok', 4)]);
  assert.deepEqual(r.requests.slice(2).map((q) => q.url), ['/now', '/ok']);
  r.requests[3].finish(6);
  await settle();
  assert.equal(r.state().held, 6);
  r.want('huge', 2, [], 100);
  assert.equal(r.requests[4].url, '/huge');
  r.requests[4].finish(100);
  r.requests[2].finish();
  await settle();
  assert.deepEqual(r.state().cached, ['small']);
  assert.equal(r.state().held, 2);
  assert.equal(r.state().inflightBytes, 0);
});

test('tier 2 overlaps two reads while counting both reservations against 8 MiB', async () => {
  const MiB = 1 << 20;
  const limits = runInNewContext(section('function readerLimits(', 'let readerPolicy;') + 'readerLimits(2)');
  assert.equal(limits.parallel, 2);
  assert.equal(limits.budget, 8 * MiB);
  const r = reader(limits);
  r.trail(job('first', 5 * MiB), job('over', 3 * MiB + 1), job('fits', 3 * MiB), job('queued', 1));
  assert.deepEqual(r.requests.map(q => q.url), ['/first', '/fits']);
  assert.equal(r.state().inflightBytes, limits.budget);
  r.requests[1].finish(3 * MiB);
  await settle();
  assert.equal(r.state().held, limits.budget);
  assert.equal(r.requests.length, 2);
  r.requests[0].finish(5 * MiB);
  await settle();
  assert.equal(r.state().held, limits.budget);
  assert.equal(r.state().inflightBytes, 0);
});

test('reader policy applies to initial, armed and run trails and returns to play while idle on the menu', () => {
  const MiB = 1 << 20;
  for (const [requested, cap, tier, budget, parallel, run, helpers] of [
    [null, 2047, 0, 128, 6, 16, 4], ['1', 2047, 1, 32, 2, 4, 1], ['2', 2047, 2, 8, 2, 0, 0],
    [null, 320, 2, 8, 2, 0, 0], ['0', 128, 2, 8, 2, 0, 0], ['0', 2047, 0, 128, 6, 16, 4],
  ]) {
    const sent = [], params = new URLSearchParams();
    if (requested != null) params.set('ISAAC_LOW_RAM', requested);
    if (tier === 2) params.set('decoders', '8');
    const window = { __isaacPortableData: { base: 'one' }, isaacWasmMemoryStats: { maximumMiB: cap } };
    const trail = Array.from({ length: 48 }, (_, i) => ['a', i * MiB, MiB]);
    const ctx = {
      window, navigator: { deviceMemory: 16, hardwareConcurrency: 8 }, params, caches: {}, URL, Blob, READER_WORKER: workerSource,
      document: { baseURI: 'https://game.invalid/' },
      localStorage: {
        getItem: (key) => JSON.stringify(key === 'isaac-run-trail' ? [['oversized', 0, 64 * MiB], ...trail] : trail),
        setItem() {},
      },
      Worker: class { postMessage(m) { sent.push(m); } },
      hooks: {}, cfg: {}, packedMods: null, interactive: true, keepEvery: 0, packDownloader: null, releasePortableBoot() {},
    };
    runInNewContext(effectiveLowRamTier.toString() + '\n' +
      section("const TRAIL_KEY = ", '// Round 56: the windows') +
      section('let reader = null', '// ---- Release 32/34:') +
      section('cfg.isaacWantsFrame = ', '\n};') + '\n};\n' +
      section('  readerPolicy = readerLimits(', '  m = await Module(cfg);') + 'startReader();', ctx);
    assert.equal(window.isaacReaderDecoders, helpers);
    assert.equal(sent.some((m) => !!m.decodedCache), tier < 2);
    assert.equal(sent.at(-1).budget, budget * MiB);
    assert.equal(sent.at(-1).parallel, parallel);
    ctx.cfg.isaacWantsFrame(1);
    assert.equal(sent.at(-1).budget, budget * MiB);
    assert.equal(sent.at(-1).parallel, parallel);
    ctx.cfg.isaacWantsFrame(300);
    assert.equal(sent.at(-1).budget, (8 + run) * MiB);
    assert.equal(window.isaacRunTrail().prefetched, run);
    ctx.cfg.isaacWantsFrame(600);
    assert.equal(sent.at(-1).clear, true);
    assert.equal(sent.at(-1).budget, 8 * MiB);
    assert.equal(window.isaacRunTrail().recording, true);
    const count = sent.length;
    runInNewContext('armTrail([["late", "/late", 4]])', ctx);
    assert.equal(sent.length, count);
  }
});
﻿
test('coincident wants joining a speculative fetch both receive bytes after a clear', async () => {
  const r = reader();
  r.trail(job('one'));
  r.want('one', 1);
  r.want('one', 2);
  r.clear();
  assert.equal(r.requests.length, 1);
  assert.equal(r.state().held, 4);
  r.requests[0].finish(4, 9);
  await settle();
  assert.deepEqual(r.answers.map((a) => a.want).sort(), [1, 2]);
  for (const a of r.answers) assert.equal(new Uint8Array(a.buf)[0], 9);
  assert.equal(r.state().held, 0);
  assert.equal(r.state().urgentActive, 0);
});
﻿
test('desktop Wasm reservation falls back before the host and portable prefetch select a tier', async () => {
  const play = readFileSync(new URL('../scripts/recomp/web/play.mjs', import.meta.url), 'utf8');
  const setup = play.slice(play.indexOf('function lowRamTier()'), play.indexOf('hooks.instantiateWasm ='));
  for (const query of ['', '0', '1', '2']) {
    const attempts = [], tiers = [];
    const ctx = {
      navigator: { deviceMemory: 16 }, window: {}, hooks: {}, params: new URLSearchParams('ISAAC_LOW_RAM=' + query),
      document: { getElementById() {} }, log() {}, rawInstantiateWasm: null, render() {}, syncAmbient() {},
      stages: { module: {} },
      portable: { bytesFor: async () => new Uint8Array(8), setLowRamTier: (tier) => tiers.push(tier) },
      WebAssembly: {
        Module: class { static imports() { return [{ kind: 'memory' }]; } },
        Memory: class {
          constructor({ maximum }) {
            attempts.push(maximum);
            if (maximum > 5120) throw new RangeError('out of memory');
          }
        },
        compile: async () => ({}),
      },
    };
    const run = runInNewContext(effectiveLowRamTier.toString() + '\n' + setup +
      section('const cfg = {', '// ---- controllers') +
      section('const TRAIL_KEY = ', '// Round 56: the windows') +
      section('function readerLimits(', 'let trailJobs =') +
      '(async () => {\n' + section("  if (typeof hooks.prepareWasm === 'function')", '  m = await Module(cfg);') +
      'cfg.ENV = {}; cfg.preRun[0](); return cfg.ENV.ISAAC_LOW_RAM; })()', ctx);
    assert.equal(await run, '2');
    assert.equal(attempts[0], query === '1' ? 12288 : query === '2' ? 8192 : 32767);
    assert.equal(attempts.at(-1), 5120);
    assert.equal(ctx.window.isaacWasmMemoryStats.lowRamTier, 2);
    assert.deepEqual(tiers, [2]);
  }
});
