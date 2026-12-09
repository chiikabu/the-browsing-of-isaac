// Release 32: Zero-Wait Opportunistic Seed/Floor Preloader unit tests.
// Exercises stagePrefetchBudget, createStageTrails, matchFloorPacks,
// packDownloader.prioritize, packedMods.warmFloor, READER_WORKER stagePrefetch
// (prior-floor eviction, urgent abort/yield, in-flight promotion, 32-slot LRU
// mirror), and boot_web.mjs Module.isaacFloorHint / window.isaacPreloadStats.
import test from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { join, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';
import { Script } from 'node:vm';
import { createHash } from 'node:crypto';
import {
  stagePrefetchBudget, packedBudget, createStageTrails, buildFloorIndex, matchFloorPacks, STAGE_TRAILS_KEY,
  createPackStore, createPackedMods, createPackDownloader,
} from '../scripts/recomp/web/mods.mjs';

const root = join(dirname(fileURLToPath(import.meta.url)), '..');
const bootSrc = () => readFileSync(join(root, 'scripts', 'recomp', 'web', 'boot_web.mjs'), 'utf8');

function extractReaderWorkerSource() {
  const b = bootSrc();
  const mark = b.indexOf('const READER_WORKER = `');
  assert.ok(mark >= 0, 'READER_WORKER template present');
  const open = b.indexOf('`', mark);
  let end = -1, depth = 0;
  for (let i = open + 1; i < b.length; i++) {
    const c = b[i];
    if (c === '\\') { i++; continue; }
    if (depth === 0 && c === '`') { end = i; break; }
    if (c === '$' && b[i + 1] === '{') { depth++; i++; continue; }
    if (depth > 0 && c === '}') depth--;
  }
  assert.ok(end > open, 'READER_WORKER template closes');
  const raw = b.slice(open + 1, end);
  assert.ok(!raw.includes('\\'), 'READER_WORKER must contain zero backslashes');
  assert.ok(!raw.includes('`'), 'READER_WORKER must contain zero backticks');
  return new Function('return `' + raw + '`')();
}

function makeWorkerSandbox() {
  const requests = [], messages = [], stageStats = [], downloads = [], timers = [];
  const worker = {
    Blob, Response, DecompressionStream, AbortController,
    fetch(url, init) {
      return new Promise((resolve, reject) => {
        const req = { url, init, resolve, reject, aborted: false };
        if (init && init.signal) {
          const onAbort = () => {
            req.aborted = true;
            reject(Object.assign(new Error('Aborted'), { name: 'AbortError' }));
          };
          if (init.signal.aborted) { onAbort(); return; }
          init.signal.addEventListener('abort', onAbort, { once: true });
        }
        requests.push(req);
      });
    },
    setTimeout(fn) { timers.push(fn); },
    postMessage(msg) {
      if (msg.download) downloads.push({ ...msg.download });
      else if (msg.stageStat) stageStats.push({ ...msg.stageStat });
      else messages.push(msg);
    },
  };
  new Script(extractReaderWorkerSource()).runInNewContext(worker);
  return { worker, requests, messages, stageStats, downloads, timers };
}

function makeMemoryStorage() {
  const m = new Map();
  return {
    m,
    getItem: (k) => (m.has(k) ? m.get(k) : null),
    setItem: (k, v) => { m.set(k, String(v)); },
    removeItem: (k) => { m.delete(k); },
  };
}

function makeFakeCacheApi(initial = {}) {
  const map = new Map();
  for (const [k, v] of Object.entries(initial)) map.set(`https://modpacks.isaac.invalid/${k}`, v);
  return {
    map,
    open: async () => ({
      match: async (k) => (map.has(k) ? new Response(map.get(k)) : undefined),
      put: async (k, res) => { map.set(k, new Uint8Array(await res.arrayBuffer())); },
      delete: async (k) => map.delete(k),
      keys: async () => [...map.keys()].map((url) => ({ url })),
    }),
  };
}

function fakePack(tag, len = 4096) {
  const bytes = new Uint8Array(len);
  // ISPK\0\0\0\0 header expected by pack store magicOk()
  bytes.set([0x49, 0x53, 0x50, 0x4b, 0, 0, 0, 0], 0);
  bytes.fill(tag & 0xff, 8);
  const name = createHash('sha256').update(bytes).digest('hex').slice(0, 16) + '.pack';
  return { name, bytes };
}

test('R32: stagePrefetchBudget enforces strict Chromebook/phone (<8 GB), parallel=1, and desktop (>=8 GB) guardrails', () => {
  const desk8 = stagePrefetchBudget(8, false);
  assert.equal(desk8.budgetBytes, 24 << 20);
  assert.equal(desk8.maxWindows, 24);
  assert.equal(desk8.firstVisitMax, 6);
  assert.equal(desk8.parallel, 1, 'speculative stage prefetch capped to 1 concurrent fetch');
  assert.equal(desk8.modWarmBytes, 8 << 20);
  assert.equal(desk8.modWarmMaxPacks, 4);

  const cb4 = stagePrefetchBudget(4, false);
  assert.equal(cb4.budgetBytes, 8 << 20, 'deviceMemory=4 Chromebook caps Worker prefetch at 8 MiB');
  assert.equal(cb4.maxWindows, 8);
  assert.equal(cb4.parallel, 1);
  assert.ok(cb4.modWarmBytes <= (4 << 20));

  const phone2 = stagePrefetchBudget(2, true);
  assert.equal(phone2.budgetBytes, 4 << 20, '2 GB tablet halves Worker prefetch budget to 4 MiB');
  assert.equal(phone2.maxWindows, 4);
  assert.equal(phone2.firstVisitMax, 3);
  assert.equal(phone2.parallel, 1);
  assert.equal(phone2.modWarmBytes, 0, '2 GB phone disables mod RAM warm');
  assert.equal(phone2.modWarmMaxPacks, 0);

  const pack2 = packedBudget(2);
  assert.equal(pack2.holdBytes, 24 << 20, '2 GB tablet caps packed mod RAM hold at 24 MiB');
  assert.equal(pack2.fileBytes, 8 << 20, '2 GB tablet caps packed mod decoded file cache at 8 MiB');
  assert.equal(pack2.warmBytes, 0);
  assert.equal(packedBudget(8).holdBytes, 192 << 20, '8 GB desktop packed budget unchanged');

  const unknownMobile = stagePrefetchBudget(0, true);
  assert.equal(unknownMobile.budgetBytes, 8 << 20);
  assert.equal(unknownMobile.modWarmBytes, 0);

  const unknownDesk = stagePrefetchBudget(0, false);
  assert.equal(unknownDesk.budgetBytes, 16 << 20);
  assert.equal(unknownDesk.parallel, 1);
});

test('R32: createStageTrails prioritizes recorded empirical trails exclusively on repeat visits and caps cold first visits to <= 6', () => {
  const store = makeMemoryStorage();
  const tr = createStageTrails(store, { maxPerStage: 3, maxStages: 2 });

  // Before enter(), record is ignored; non-.a paths are ignored
  assert.equal(tr.record('resources/packed/afterbirthp.a', 0, 1024), false);
  tr.enter('1:0');
  assert.equal(tr.record('mods/fiendfolio/room.stb', 0, 1024), false, 'mod files excluded from vanilla .a trail');
  assert.equal(tr.record('resources/packed/afterbirthp.a', 1048576, 1048576), true);
  assert.equal(tr.record('resources/packed/afterbirthp.a', 1048576, 1048576), false, 'duplicate window ignored');
  assert.equal(tr.record('resources/packed/music.a', 2097152, 1048576), true);
  assert.equal(tr.record('resources/packed/afterbirthp.a', 3145728, 1048576), true);
  assert.equal(tr.record('resources/packed/afterbirthp.a', 4194304, 1048576), false, 'respects maxPerStage=3');

  // deferFlush=true skips synchronous localStorage write until flush()
  tr.enter('2:0', { deferFlush: true });
  assert.equal(store.m.has(STAGE_TRAILS_KEY), false, 'deferFlush skips sync localStorage.setItem');
  tr.flush();
  assert.ok(store.m.has(STAGE_TRAILS_KEY), 'explicit flush writes persisted stage trails');
  tr.record('resources/packed/afterbirthp.a', 5242880, 1048576);
  // Entering stage 3:0 evicts oldest untouched stage (1:0) when maxStages=2
  tr.enter('3:0');
  tr.record('resources/packed/music.a', 6291456, 1048576);
  tr.flush();
  assert.equal(tr.stats().stages, 2);
  assert.equal(tr.get('1:0').length, 0, 'oldest stage evicted by maxStages LRU');
  assert.equal(tr.get('2:0').length, 1);
  assert.equal(tr.get('3:0').length, 1);

  // Repeat visit (stage 2:0 has recorded trail): skips speculative explicitWindows completely!
  const tr2 = createStageTrails(store, { maxPerStage: 10, maxStages: 4 });
  const repeatPlan = tr2.mergePlan('2:0', [
    ['resources/packed/music.a', 0, 1048576],
    ['resources/packed/afterbirthp.a', 9437184, 1048576],
  ], 10, 6);
  assert.deepEqual(repeatPlan, [
    ['resources/packed/afterbirthp.a', 5242880, 1048576],
  ], 'repeat visit uses ONLY recorded empirical stageTrails (zero speculative guesses)');

  // Cold Visit 1 (unseen stage 7:0): uses explicitWindows capped strictly to firstVisitMax=6
  const coldHints = Array.from({ length: 12 }, (_, i) => ['resources/packed/music.a', i * 1048576, 1048576]);
  const coldPlan = tr2.mergePlan('7:0', coldHints, 24, 6);
  assert.equal(coldPlan.length, 6, 'cold Visit 1 caps speculative hints to firstVisitMax=6');
  assert.deepEqual(coldPlan[0], ['resources/packed/music.a', 0, 1048576]);

  // Corrupt storage never throws
  store.setItem(STAGE_TRAILS_KEY, '{not-json');
  const tr3 = createStageTrails(store);
  assert.equal(tr3.stats().stages, 0);
});

test('R32: buildFloorIndex + matchFloorPacks is O(1) per floor, ranks .stb > .anm2/.png > .wav, and caps stb to <= 4', () => {
  const modsList = [{
    id: 'fiendfolio',
    index: {
      packs: [
        ['eager_0.pk', 1000, 'eager'],
        ['lazy_unrelated.pk', 2000, 'lazy'],
        ['lazy_basement_stb.pk', 3000, 'lazy'],
        ['lazy_boss_anm2.pk', 2500, 'lazy'],
        ['lazy_monster_png.pk', 2200, 'lazy'],
        ['wav_basement_sfx.pk', 9000, 'wav'],
      ],
      f: [
        ['resources/rooms/01.basement.stb', 100, 2, 0, 100, 0],
        ['resources/gfx/bosses/boss_01_monstro.anm2', 100, 3, 0, 100, 0],
        ['resources/gfx/monsters/010.000_gaper.png', 100, 4, 0, 100, 0],
        ['resources/gfx/monsters/999.000_other.png', 100, 1, 0, 100, 0],
        ['resources/sfx/basement_hit.wav', 100, 5, 0, 100, 0],
        ['resources/rooms/01.basement_eager.stb', 100, 0, 0, 100, 0],
      ],
    },
  }];
  const hint = {
    v: 1, gen: 1, stage: 1, stageType: 0, stageKey: '1:0',
    entities: [[10, 0]],
    modHints: ['basement', 'boss_01'],
  };
  const idx = buildFloorIndex(modsList[0]);
  assert.ok(idx && idx.stbRows.length === 2 && idx.tokens.size > 0, 'pre-built inverted token index populated');
  const { all, lazy, stb } = matchFloorPacks(modsList, hint);
  assert.ok(!all.includes('eager_0.pk'), 'eager packs never queued');
  assert.ok(!all.includes('lazy_unrelated.pk'), 'unrelated packs excluded');
  assert.equal(all[0], 'lazy_basement_stb.pk', '.stb room pack ranks #1');
  assert.equal(all[1], 'lazy_boss_anm2.pk', '.anm2 boss pack ranks above .png');
  assert.equal(all[2], 'lazy_monster_png.pk', 'entity 010.000 .png matched via O(1) index');
  assert.equal(all[all.length - 1], 'wav_basement_sfx.pk', 'wav pack included last in download priority list');
  assert.ok(!lazy.includes('wav_basement_sfx.pk'), 'wav pack excluded from RAM warmFloor lazy list');
  assert.deepEqual(lazy, ['lazy_basement_stb.pk', 'lazy_boss_anm2.pk', 'lazy_monster_png.pk']);
  assert.deepEqual(stb, ['lazy_basement_stb.pk'], 'stb list holds ONLY matched .stb room packs (<= 4)');
});

test('R32: packDownloader.prioritize reorders uncached floor packs ahead of others without touching active fetches', async () => {
  const caches = makeFakeCacheApi();
  const asked = [];
  let releaseFirst;
  const firstPending = new Promise((r) => { releaseFirst = r; });
  const p0 = fakePack(1, 2048), p1 = fakePack(2, 2048), p2 = fakePack(3, 2048), p3 = fakePack(4, 2048);
  const bytesByName = { [p0.name]: p0.bytes, [p1.name]: p1.bytes, [p2.name]: p2.bytes, [p3.name]: p3.bytes };
  const store = createPackStore({
    caches,
    fetch: async (url) => {
      const name = url.split('/').pop();
      asked.push(name);
      if (name === p0.name) await firstPending;
      return new Response(bytesByName[name], { status: 200 });
    },
    retries: 0, backoffMs: [10],
  });
  const dl = createPackDownloader({
    store, concurrency: 1, smallDevice: () => false, storage: null, events: null,
    sleep: (ms) => new Promise((r) => { const t = setTimeout(r, Math.min(ms, 20)); if (t.unref) t.unref(); }),
    mods: async () => [{ id: 'ff', name: 'FF', packed: { base: 'https://cdn.example/pk', index: 'ix.gz', indexBytes: 10 } }],
    packsOf: async () => [[p0.name, 2048, 'lazy'], [p1.name, 2048, 'lazy'], [p2.name, 2048, 'lazy'], [p3.name, 2048, 'lazy']],
  });

  await dl.start();
  for (let i = 0; i < 20 && asked.length === 0; i++) await new Promise((r) => setTimeout(r, 5));
  assert.deepEqual(asked, [p0.name], 'p0 is active in flight');

  const moved = dl.prioritize([p3.name, p2.name]);
  assert.equal(moved, 2, 'moved both non-active priority packs to the front');
  assert.deepEqual(dl.queue().slice(0, 3), [p3.name, p2.name, p0.name]);
  assert.equal(dl.stats().prioritized, 2);

  releaseFirst();
  for (let i = 0; i < 100 && dl.stats().state !== 'complete'; i++) await new Promise((r) => setTimeout(r, 10));
  dl.stop();
  assert.equal(dl.stats().state, 'complete');
  assert.deepEqual(asked, [p0.name, p3.name, p2.name, p1.name], 'prioritized floor packs downloaded next in exact order');
});

test('R32: packedMods.warmFloor is strictly cache-only, evicts prior floor, bails on urgent, and cancels on floor change', async () => {
  const eager = fakePack(1, 2048);
  const f1a = fakePack(2, 4096);
  const f1b = fakePack(3, 4096);
  const f1miss = fakePack(6, 4096);
  const f2a = fakePack(4, 4096);
  const f2wav = fakePack(5, 4096);
  const caches = makeFakeCacheApi({
    [eager.name]: eager.bytes,
    [f1a.name]: f1a.bytes,
    [f1b.name]: f1b.bytes,
    [f2a.name]: f2a.bytes,
    [f2wav.name]: f2wav.bytes,
  });
  let netCalls = 0;
  const store = createPackStore({
    caches,
    fetch: async () => { netCalls += 1; throw new Error('warmFloor must never touch network'); },
    retries: 0,
  });
  const pm = createPackedMods({ store, holdBytes: 32768, fileBytes: 8192 });
  await pm.add('ff', 'https://cdn.example/pk', {
    packs: [
      [eager.name, eager.bytes.length, 'eager'],
      [f1a.name, f1a.bytes.length, 'lazy'],
      [f1b.name, f1b.bytes.length, 'lazy'],
      [f1miss.name, f1miss.bytes.length, 'lazy'], // NOT in cache
      [f2a.name, f2a.bytes.length, 'lazy'],
      [f2wav.name, f2wav.bytes.length, 'wav'],
    ],
    f: [
      ['eager.xml', 16, 0, 8, 16, 0],
      ['f1a.stb', 16, 1, 8, 16, 0],
      ['f1b.stb', 16, 2, 8, 16, 0],
      ['f1miss.stb', 16, 3, 8, 16, 0],
      ['f2a.stb', 16, 4, 8, 16, 0],
      ['f2.wav', 16, 5, 8, 16, 0],
    ],
  });

  // Floor 1 warm: skips uncached f1miss with ZERO network calls
  const r1 = await pm.warmFloor([f1a.name, f1miss.name, f1b.name], { maxBytes: 16384, delayMs: 0 });
  assert.equal(r1.packs, 2);
  assert.equal(netCalls, 0, 'strictly cache-only: zero network fetches');
  assert.ok(pm.readNow('mods/ff/f1a.stb'), 'f1a warmed in RAM');
  assert.ok(pm.readNow('mods/ff/f1b.stb'), 'f1b warmed in RAM');

  // Floor 2 warm: evicts f1a & f1b first, keeps eager, skips wav pack, loads f2a
  const r2 = await pm.warmFloor([f2a.name, f2wav.name], { maxBytes: 16384, delayMs: 0 });
  assert.equal(r2.evicted, 2, 'prior-floor warmed packs evicted immediately');
  assert.equal(r2.packs, 1, 'wav pack skipped, f2a loaded');
  assert.equal(pm.readNow('mods/ff/f1a.stb'), null, 'f1a evicted');
  assert.equal(pm.readNow('mods/ff/f1b.stb'), null, 'f1b evicted');
  assert.ok(pm.readNow('mods/ff/eager.xml'), 'pinned eager pack untouched');
  assert.ok(pm.readNow('mods/ff/f2a.stb'), 'f2a warmed in RAM');
  assert.equal(pm.readNow('mods/ff/f2.wav'), null, 'wav pack not warmed into RAM');

  // Urgent read guard: bails immediately without loading
  pm.stats.pending = 1;
  const rUrg = await pm.warmFloor([f1a.name], { maxBytes: 16384, delayMs: 0 });
  assert.equal(rUrg.bailed, 'urgent');
  assert.equal(pm.floorStats().bailedUrgent, 1);
  pm.stats.pending = 0;

  // Floor change mid-delay cancels prior floor's in-flight warm cleanly
  const pSlow = pm.warmFloor([f1a.name, f1b.name], { maxBytes: 16384, delayMs: 60 });
  await new Promise((r) => setTimeout(r, 10));
  const pFast = pm.warmFloor([f2a.name], { maxBytes: 16384, delayMs: 0 });
  const [resSlow, resFast] = await Promise.all([pSlow, pFast]);
  assert.equal(resSlow.bailed, 'cancelled', 'rapid floor change cancels stale warmFloor');
  assert.equal(resFast.packs, 1);
  assert.equal(pm.readNow('mods/ff/f1a.stb'), null, 'cancelled floor pack evicted');
  assert.equal(pm.readNow('mods/ff/f1b.stb'), null);
  assert.ok(pm.readNow('mods/ff/f2a.stb'));
  assert.equal(netCalls, 0);
});

test('R32: READER_WORKER stagePrefetch serves hits, evicts prior floor, aborts/yields on urgent reads, and mirrors 32-slot LRU', async () => {
  const { worker, requests, messages, stageStats } = makeWorkerSandbox();
  worker.onmessage({ data: { jobs: [], budget: 1024, parallel: 2 } });

  const b1 = Uint8Array.from([1, 2, 3, 4]);
  const b2 = Uint8Array.from([5, 6, 7, 8]);
  const b3 = Uint8Array.from([9, 10, 11, 12]);
  const bUrg = Uint8Array.from([99, 98, 97, 96]);

  // 1. Floor 1 prefetch: enforces single-flight concurrency (parallel=1) & budget=8 bytes
  worker.onmessage({
    data: {
      stagePrefetch: {
        gen: 1, budget: 8, parallel: 3, // Worker enforces stageParallel=1 even if caller passes >1
        jobs: [
          ['a.a@0@4', '/a0', 4],
          ['a.a@4@4', '/a4', 4],
          ['a.a@8@4', '/a8', 4],
        ],
      },
    },
  });
  assert.deepEqual(requests.map((r) => r.url), ['/a0'], 'enforces single-flight stageParallel=1');
  requests[0].resolve({ ok: true, status: 200, arrayBuffer: async () => b1.buffer.slice(0) });
  await new Promise(setImmediate);
  assert.deepEqual(requests.map((r) => r.url), ['/a0', '/a4'], 'advances to 2nd window once 1st lands');

  // Urgent want for already-cached a0 -> immediate hit, stageHit=true, zero extra fetch
  worker.onmessage({ data: { want: 1, key: 'a.a@0@4', url: '/a0', len: 4 } });
  assert.equal(messages.length, 1);
  assert.equal(messages[0].hit, true);
  assert.equal(messages[0].stageHit, true);
  assert.deepEqual(Array.from(new Uint8Array(messages[0].buf)), [1, 2, 3, 4]);

  // 2. Urgent want for a DIFFERENT uncached window aborts in-flight stage fetch (/a4) & yields until urgent completes!
  assert.equal(requests[1].aborted, false);
  worker.onmessage({ data: { want: 2, key: 'b.a@0@4', url: '/urg', len: 4 } });
  assert.equal(requests[1].aborted, true, 'in-flight stage fetch aborted immediately on urgent miss');
  assert.equal(requests[requests.length - 1].url, '/urg');
  const countDuringUrgent = requests.length;
  await new Promise(setImmediate);
  assert.equal(requests.length, countDuringUrgent, 'stagePrefetch launches zero fetches while urgent read is active');

  // Resolve urgent read -> stage fetch (/a4) resumes cleanly!
  requests[countDuringUrgent - 1].resolve({ ok: true, status: 200, arrayBuffer: async () => bUrg.buffer.slice(0) });
  await new Promise(setImmediate);
  await new Promise(setImmediate);
  assert.equal(messages.length, 2);
  assert.equal(messages[1].want, 2);
  assert.equal(messages[1].hit, false);
  const resumed = requests.slice(countDuringUrgent);
  assert.ok(resumed.some((r) => r.url === '/a4'), 'aborted stage window resumes after urgent completes');

  // 3. Promoting an in-flight stage window to an urgent want does NOT abort it!
  const a4Req = resumed.find((r) => r.url === '/a4');
  assert.equal(a4Req.aborted, false);
  worker.onmessage({ data: { want: 3, key: 'a.a@4@4', url: '/a4', len: 4 } });
  assert.equal(a4Req.aborted, false, 'promoted in-flight stage window must NOT be aborted');
  a4Req.resolve({ ok: true, status: 200, arrayBuffer: async () => b2.buffer.slice(0) });
  await new Promise(setImmediate);
  const m3 = messages.find((m) => m.want === 3);
  assert.ok(m3 && m3.hit === true && m3.stageHit === true, 'promoted stage window counts as a stage hit');

  // 4. Floor 2 stagePrefetch evicts Floor 1 cached windows & aborts stale in-flight Floor 1 fetches
  // Let /a8 finish into Floor 1 cache first (if launched after /a4 freed budget)
  await new Promise(setImmediate);
  const a8Req = requests.find((r) => r.url === '/a8' && !r.aborted);
  if (a8Req) {
    a8Req.resolve({ ok: true, status: 200, arrayBuffer: async () => b3.buffer.slice(0) });
    await new Promise(setImmediate);
  }
  const f2Start = requests.length;
  worker.onmessage({
    data: {
      stagePrefetch: {
        gen: 2, budget: 8, parallel: 2,
        jobs: [['c.a@0@4', '/c0', 4]],
      },
    },
  });
  const lastStat = stageStats[stageStats.length - 1];
  assert.equal(lastStat.cached, 0, 'prior floor cached windows evicted before Floor 2 fetches');
  assert.ok(lastStat.evicted >= 1, 'eviction counter incremented');
  assert.equal(requests[f2Start].url, '/c0');

  // 5. Per-file 32-slot recentByFile LRU mirror:
  // Resolve /c0 and deliver 33 distinct reads of 'a.a' so 'a.a@0@4' falls past the 32-slot LRU.
  requests[f2Start].resolve({ ok: true, status: 200, arrayBuffer: async () => b1.buffer.slice(0) });
  await new Promise(setImmediate);
  for (let i = 1; i <= 33; i++) {
    const idx = requests.length;
    worker.onmessage({ data: { want: 100 + i, key: `a.a@${i * 4}@4`, url: `/seq${i}`, len: 4 } });
    requests[idx].resolve({ ok: true, status: 200, arrayBuffer: async () => b1.buffer.slice(0) });
    await new Promise(setImmediate);
  }
  const beforeRevisit = requests.length;
  worker.onmessage({
    data: {
      stagePrefetch: {
        gen: 3, budget: 16, parallel: 2,
        jobs: [
          ['a.a@132@4', '/seq33', 4], // still in C 32-slot LRU -> skip!
          ['a.a@0@4', '/a0-revisit', 4], // evicted from C 32-slot LRU -> DO prefetch!
        ],
      },
    },
  });
  const revisitUrls = requests.slice(beforeRevisit).map((r) => r.url);
  assert.ok(!revisitUrls.includes('/seq33'), 'hot window still in C 32-slot LRU is skipped');
  assert.ok(revisitUrls.includes('/a0-revisit'), 'evicted window on revisited floor IS prefetched');
});

test('R32: boot_web.mjs wires Module.isaacFloorHint, window.isaacPreloadStats, and CDATA-safe Worker', () => {
  const b = bootSrc();
  assert.ok(!b.includes(']]>'), 'boot_web.mjs contains no XML CDATA terminator');
  assert.ok(b.includes('cfg.isaacFloorHint = (hint) => {'), 'Module.isaacFloorHint consumer wired');
  assert.ok(b.includes('window.isaacPreloadStats = () => {'), 'window.isaacPreloadStats telemetry exposed');
  assert.ok(b.includes('stageTrails.record(src, off, len)'), 'vanilla .a preads record into per-stage trails');
  assert.ok(b.includes('stageTrails.flush()'), 'stage trails flushed on pagehide');
  assert.ok(b.includes('stageTrails.enter(stageKey, { deferFlush: true })'), 'defers localStorage flush off isaac_web_present()');
  assert.ok(b.includes('floorHintTimer = setTimeout(() => {') && b.includes('}, 200);'), 'defers floor prefetch & mod warm 200 ms off transition frame');
  assert.ok(b.includes('bg.prioritize(matched.all)'), 'packDownloader.prioritize wired on floor hint');
  assert.ok(b.includes('packedMods.warmFloor(matched.lazy, { maxBytes: pb.modWarmBytes, maxPacks: pb.modWarmMaxPacks, delayMs: 150 })'), 'packedMods.warmFloor caps to <= 4 floor-ranked lazy packs with 150 ms spacing');
  assert.ok(b.includes('_isaacGlDripStats'), 'glDrip telemetry surfaced from host_preload.c');
  assert.ok(b.includes('const TRAIL_STREAM_KEY = \'isaac-trail-stream\';'), 'boot_web.mjs keys persisted trails by Stream B identity');
  assert.ok(b.includes('createStageTrails(undefined, { stream: streamBId })'), 'stageTrails keyed by Stream B ID');
});

test('R34: createStageTrails invalidates stale r14b trails automatically when Stream B release ID changes', () => {
  const store = makeMemoryStorage();
  // Simulate a returning R32/R33 player with unversioned r14b stage trails in localStorage
  store.setItem(STAGE_TRAILS_KEY, JSON.stringify({
    v: 1,
    stages: { '1:0': [['resources/packed/afterbirthp.a', 440000000, 1048576]] },
  }));

  // Opening with R34 Stream B ID discards stale unversioned r14b trails
  const r34 = createStageTrails(store, { stream: 'r34b:abc123' });
  assert.deepEqual(r34.get('1:0'), [], 'unversioned r14b trail discarded on r34b upgrade');
  assert.equal(r34.stats().stream, 'r34b:abc123');

  // Recording & flushing persists the r34b stream tag and reloads on next r34b visit
  r34.enter('1:0');
  r34.record('resources/packed/afterbirthp.a', 1048576, 1048576);
  assert.equal(r34.flush(), true);
  const saved = JSON.parse(store.getItem(STAGE_TRAILS_KEY));
  assert.equal(saved.stream, 'r34b:abc123');

  const r34Again = createStageTrails(store, { stream: 'r34b:abc123' });
  assert.deepEqual(r34Again.get('1:0'), [['resources/packed/afterbirthp.a', 1048576, 1048576]], 'matching Stream B ID preserves trails');

  // Future Stream B change (r36b) automatically invalidates r34b trails
  const r36 = createStageTrails(store, { stream: 'r36b:def456' });
  assert.deepEqual(r36.get('1:0'), [], 'new Stream B ID discards stale r34b trails');
});
