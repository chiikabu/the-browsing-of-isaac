import test from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';

// Run the actual JSPI import. The fake event loop also traps runaway chains.
const source = readFileSync(new URL('../scripts/recomp/host/src/host_shims_win.c', import.meta.url), 'utf8');
const body = source.match(/EM_ASYNC_JS\(int, isaac_wait_js, [^\n]+\{\r?\n([\s\S]*?)\r?\n\}\);/)[1];
const AsyncFunction = Object.getPrototypeOf(async function () {}).constructor;
const wait = new AsyncFunction('Module', 'performance', 'document', 'MessageChannel',
  'setTimeout', 'ms', 'mode', 'low_ram', body);

function clock(lead = 0) {
  const module = { isaacWaitLate: lead, isaacWaitDev: 0, isaacWaitLast: 100 };
  const doc = { hidden: false };
  let now = 100, events, options, hops;
  const performance = { now: () => now };
  function schedule(kind, delay, callback) {
    if (events.length > 100) throw new Error('unbounded wait');
    events.push([kind, delay]);
    const index = events.length;
    if (!options.frozen) now += Math.max(0, delay + (options.errors?.[index - 1] ?? 0));
    if (options.hideAt === index) doc.hidden = true;
    if (options.resumeAt === index) doc.hidden = false;
    queueMicrotask(callback);
  }
  class Channel {
    port1 = {};
    port2 = { postMessage: () => {
      ++hops;
      schedule('hop', options.step ?? 0.25, this.port1.onmessage);
    } };
  }
  return {
    module, doc,
    async run(ms, opts = {}) {
      options = opts;
      now += opts.gap ?? 0;
      const start = now;
      events = [];
      hops = 0;
      const result = await wait(module, performance, doc, Channel,
        (cb, delay) => schedule('timer', delay, cb), ms, opts.mode ?? 4, opts.ram ?? 0);
      assert.equal(result, hops);
      assert.equal(module.isaacWaitResolve ?? null, null);
      return { hops, elapsed: now - start, timers: events.filter(([k]) => k === 'timer').map(([, d]) => d) };
    },
  };
}

test('legacy plain timer, fixed lead, mean and deviation modes keep their timing', async () => {
  const c = clock(2);
  c.module.isaacWaitDev = 1;
  assert.deepEqual(await c.run(12, { mode: 0 }), { timers: [12], hops: 0, elapsed: 12 });
  assert.deepEqual(await c.run(12, { mode: 1 }), { timers: [], hops: 47, elapsed: 11.75 });
  assert.deepEqual(await c.run(13, { mode: 1 }), { timers: [3], hops: 39, elapsed: 12.75 });
  assert.deepEqual(await c.run(10, { mode: 3 }), { timers: [6], hops: 15, elapsed: 9.75 });
  assert.deepEqual(await clock(2).run(10, { mode: 2 }), { timers: [8], hops: 7, elapsed: 9.75 });
});

test('late timers teach a bounded lead and on-time timers decay it', async () => {
  const c = clock();
  assert.deepEqual(await c.run(12, { errors: [8] }), { timers: [12], hops: 0, elapsed: 20 });
  assert.deepEqual(await c.run(12), { timers: [10], hops: 8, elapsed: 12 });
  for (let i = 0; i < 30; ++i) await c.run(12, { errors: [9] });
  assert.deepEqual(await c.run(12, { step: 0.5 }), { timers: [9], hops: 6, elapsed: 12 });
  for (let i = 0; i < 60; ++i) await c.run(12);
  assert.deepEqual(await c.run(12), { timers: [12], hops: 0, elapsed: 12 });
});

test('short waits never use or train the lead, even after severe lateness', async () => {
  const c = clock(25);
  for (const [ms, ram] of [[0.1, 0], [4, 0], [0.1, 1], [4, 2]]) {
    assert.deepEqual(await c.run(ms, { ram }), { timers: [Math.ceil(ms)], hops: 0, elapsed: Math.ceil(ms) });
  }
  assert.equal(c.module.isaacWaitChannel, undefined);
  assert.equal(c.module.isaacWaitLate, 25);
  assert.deepEqual(await c.run(10.5, { step: 0.5 }), { timers: [8], hops: 5, elapsed: 10.5 });
});

test('both low-RAM tiers learn the timer mean and round once without hops or a second timer', async () => {
  for (const ram of [1, 2]) {
    const c = clock();
    const opts = { ram, errors: [3.25] };
    assert.deepEqual(await c.run(33.25, opts), { timers: [33], hops: 0, elapsed: 36.25 });
    assert.equal(c.module.isaacWaitLate, 3.25 / 8);
    assert.equal(c.module.isaacWaitDev, 3.25 / 8);
    for (let i = 0; i < 32; ++i) assert.equal((await c.run(33.25, opts)).hops, 0);
    assert.deepEqual(await c.run(33.25, opts), { timers: [30], hops: 0, elapsed: 33.25 });
    c.module.isaacWaitDev = 8;
    assert.deepEqual(await c.run(33.25, { ram, errors: [3] }), { timers: [30], hops: 0, elapsed: 33 });
    assert.equal(c.module.isaacWaitChannel, undefined);
    assert.deepEqual(await clock(25).run(10.5, { ram }), { timers: [7], hops: 0, elapsed: 7 });
    assert.deepEqual(await clock(4).run(4.1, { ram, errors: [4] }), { timers: [0], hops: 0, elapsed: 4 });
  }
});

test('low-RAM timers forget hidden and stale samples and resume without a lead', async () => {
  for (const opts of [{ hidden: true }, { hideAt: 1 }, { errors: [51] }, { gap: 51 }]) {
    const c = clock(3);
    c.module.isaacWaitDev = 1;
    c.doc.hidden = !!opts.hidden;
    const result = await c.run(12.25, { ram: 2, ...opts });
    assert.equal(result.hops, 0);
    assert.deepEqual(result.timers, opts.hidden ? [13] : opts.hideAt ? [9, 4] : opts.gap ? [12] : [9]);
    assert.equal(c.module.isaacWaitLate, 0);
    assert.equal(c.module.isaacWaitDev, 0);
    c.doc.hidden = false;
    assert.deepEqual(await c.run(12, { ram: 2 }), { timers: [12], hops: 0, elapsed: 12 });
  }
  const c = clock();
  await c.run(12, { ram: 1, errors: [50] });
  assert.equal(c.module.isaacWaitLate, 50 / 8);
});

test('early timers respect the deadline, using a timer again outside the lead window', async () => {
  assert.deepEqual(await clock().run(9, { errors: [-1.5] }), { timers: [9], hops: 6, elapsed: 9 });
  assert.deepEqual(await clock().run(9, { errors: [-6] }), { timers: [9, 6], hops: 0, elapsed: 9 });
  assert.deepEqual(await clock(2).run(9, { step: 1.25 }), { timers: [7], hops: 2, elapsed: 9.5 });
});

test('a stalled or coarse clock exhausts its budget once, then yields to a timer', async () => {
  assert.deepEqual(await clock(3).run(12, { step: 0 }), { timers: [9, 3], hops: 8, elapsed: 12 });
  assert.deepEqual(await clock(2).run(9, { frozen: true }), { timers: [7, 9], hops: 0, elapsed: 0 });
  assert.deepEqual(await clock(3).run(12, { step: 0.125 }), { timers: [9, 2], hops: 8, elapsed: 12 });
});

test('hidden before or during a timer or hop switches to plain timers and forgets history', async () => {
  for (const hideAt of [0, 1, 3]) {
    const c = clock(2);
    c.module.isaacWaitDev = 1;
    c.doc.hidden = hideAt === 0;
    const result = await c.run(10, { hideAt, step: 0.5 });
    assert.deepEqual(result.timers, [[10], [7, 3], null, [7, 2]][hideAt]);
    assert.equal(result.hops, hideAt === 3 ? 2 : 0);
    assert.equal(c.module.isaacWaitLate, 0);
    assert.equal(c.module.isaacWaitDev, 0);
    c.doc.hidden = false;
    assert.deepEqual(await c.run(10), { timers: [10], hops: 0, elapsed: 10 });
  }
});

test('suspension inside a timer, between waits, or during a task discards stale estimates', async () => {
  for (const opts of [{ errors: [80] }, { gap: 200 }, { step: 100 }]) {
    const c = clock(2);
    c.module.isaacWaitDev = 1;
    const result = await c.run(14, opts);
    assert.equal(result.timers[0], opts.gap ? 14 : 11);
    assert.equal(c.module.isaacWaitLate, 0);
    assert.equal(c.module.isaacWaitDev, 0);
    assert.deepEqual(await c.run(14), { timers: [14], hops: 0, elapsed: 14 });
  }
});
