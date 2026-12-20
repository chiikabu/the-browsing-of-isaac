import test from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { xinputState, createPads, XI } from '../scripts/recomp/web/gamepad.mjs';

const pad = (index, { buttons = {}, axes = [0, 0, 0, 0], connected = true } = {}) => ({
  index, connected, mapping: 'standard', axes,
  buttons: Array.from({ length: 17 }, (_, i) => (i in buttons ? { pressed: buttons[i] > 0.5, value: buttons[i] } : { pressed: false, value: 0 })),
});

test('a standard-mapped pad becomes XInput buttons', () => {
  const each = [[0, XI.A], [1, XI.B], [2, XI.X], [3, XI.Y], [4, XI.LB], [5, XI.RB], [8, XI.BACK], [9, XI.START],
    [10, XI.LTHUMB], [11, XI.RTHUMB], [12, XI.UP], [13, XI.DOWN], [14, XI.LEFT], [15, XI.RIGHT]];
  for (const [i, bit] of each) assert.equal(xinputState(pad(0, { buttons: { [i]: 1 } })).buttons, bit, `button ${i}`);
  assert.equal(xinputState(pad(0, { buttons: { 0: 1, 9: 1, 13: 1 } })).buttons, XI.A | XI.START | XI.DOWN);
  assert.equal(xinputState(pad(0, { buttons: { 16: 1 } })).buttons, 0, 'the home button is the browser\'s, not the game\'s');
});

test('triggers are 0..255, thumbs are signed 16 bits with up positive', () => {
  const st = xinputState(pad(0, { buttons: { 6: 0.5, 7: 1 }, axes: [1, -1, -1, 1] }));
  assert.equal(st.lt, 128);
  assert.equal(st.rt, 255);
  assert.equal(st.lx, 32767);
  assert.equal(st.ly, 32767, 'the browser\'s up is -1; XInput\'s is +');
  assert.equal(st.rx, -32768);
  assert.equal(st.ry, -32768);
  const mid = xinputState(pad(0, { axes: [0, 0, 0.5, -0.5] }));
  assert.deepEqual([mid.lx, mid.ly, mid.rx, mid.ry], [0, 0, 16384, 16384]);
  assert.equal(xinputState(pad(0, { axes: [3, -9, NaN, undefined] })).lx, 32767, 'out of range clamps');
});

test('slots follow the browser\'s order, skip the gaps, and count packets on change', () => {
  let list = [null, pad(2, { buttons: { 0: 1 } }), pad(1)];
  const pads = createPads(() => list);
  assert.equal(pads.count(), 2);
  const a = pads.state(0), b = pads.state(1);
  assert.equal(a.buttons, 0, 'slot 0 is the lowest index (1)');
  assert.equal(b.buttons, XI.A, 'slot 1 is index 2');
  assert.equal(pads.state(2), null, 'no third pad: not connected');
  const p0 = pads.state(1).packet;
  assert.equal(pads.state(1).packet, p0, 'unchanged state, unchanged packet');
  list = [null, pad(2, { buttons: { 1: 1 } }), pad(1)];
  assert.equal(pads.state(1).packet, p0 + 1, 'a change moves the packet on');
  list = [pad(1, { connected: false })];
  assert.equal(pads.state(0), null, 'a disconnected pad is no pad');
  assert.equal(createPads(() => { throw new Error('no API'); }).state(0), null, 'no Gamepad API: nothing connected');
});

test('the game\'s rumble plays on the pad, and both motors off stops it', async () => {
  const { rumble } = await import('../scripts/recomp/web/gamepad.mjs');
  const calls = [];
  const act = { playEffect: (type, p) => { calls.push(['play', type, p.strongMagnitude, p.weakMagnitude]); return Promise.resolve(); },
    reset: () => { calls.push(['reset']); return Promise.resolve(); } };
  assert.equal(rumble({ vibrationActuator: act }, 65535, 32768), true);
  assert.equal(rumble({ vibrationActuator: act }, 0, 0), true);
  assert.equal(rumble({}, 65535, 65535), false, 'a pad with no motors');
  assert.equal(rumble(null, 1, 1), false);
  assert.deepEqual(calls, [['play', 'dual-rumble', 1, 32768 / 65535], ['reset']]);
});

test('a page menu with the pad shows the game a resting pad, and the press that closed it stays hidden', async () => {
  const { createPadGate } = await import('../scripts/recomp/web/gamepad.mjs');
  const gate = createPadGate();
  const st = (buttons, lx = 0) => ({ packet: 1, buttons, lt: 0, rt: 9, lx, ly: 0, rx: 0, ry: 0 });
  assert.deepEqual(gate(st(XI.A, 500), false), st(XI.A, 500), 'no menu: the pad as it is');
  const held = gate(st(XI.A | XI.B, 900), true);
  assert.deepEqual([held.buttons, held.lx, held.rt], [0, 0, 0], 'a menu has it: at rest, and connected');
  assert.ok(held, 'still connected (a null would remove the device)');
  assert.equal(gate(st(XI.A | XI.B), false).buttons, 0, 'the menu closed under held A and B: both hidden');
  assert.equal(gate(st(XI.A | XI.X), false).buttons, XI.X, 'A still held since the menu: hidden; X pressed since: the game\'s');
  assert.equal(gate(st(XI.X), false).buttons, XI.X, 'A let go');
  assert.equal(gate(st(XI.A | XI.X), false).buttons, XI.A | XI.X, 'and a new A is the game\'s again');
  assert.equal(gate(null, false), null, 'no pad stays no pad');
});

test('the menu keys: edges of A, B, Y, Start, directions with a held repeat, and settle', async () => {
  const { createPadKeys } = await import('../scripts/recomp/web/gamepad.mjs');
  const keys = createPadKeys({ delay: 300, every: 100 });
  const st = (buttons, lx = 0, ly = 0) => ({ buttons, lx, ly, rx: 0, ry: 0, lt: 0, rt: 0 });
  assert.deepEqual(keys.read(st(0), 0), []);
  assert.deepEqual(keys.read(st(XI.A), 10), ['a']);
  assert.deepEqual(keys.read(st(XI.A), 20), [], 'held: one press');
  assert.deepEqual(keys.read(st(XI.DOWN), 30), ['down']);
  assert.deepEqual(keys.read(st(XI.DOWN), 200), [], 'not yet repeating');
  assert.deepEqual(keys.read(st(XI.DOWN), 331), ['down'], 'repeats after the delay');
  assert.deepEqual(keys.read(st(XI.DOWN), 440), ['down'], 'then every interval');
  assert.deepEqual(keys.read(st(0, 0, 30000), 450), ['up'], 'the left stick counts, up positive');
  assert.deepEqual(keys.read(st(0, -30000, 0), 460), ['left']);
  assert.deepEqual(keys.read(st(0, 10000, 0), 470), [], 'under half way: nothing');
  keys.settle(st(XI.A | XI.Y, 0, 0), 480);
  assert.deepEqual(keys.read(st(XI.A | XI.Y), 490), [], 'what was held when a menu opened is not its press');
  assert.deepEqual(keys.read(st(XI.Y | XI.B | XI.START), 500), ['b', 'start']);
  assert.deepEqual(keys.read(null, 510), []);
});

test('round 93: with memoMs, the slots of one frame share one Gamepad API read', () => {
  let reads = 0, t = 0;
  let list = [pad(0, { buttons: { 0: 1 } })];
  const pads = createPads(() => { reads++; return list; }, { memoMs: 2, now: () => t });
  for (let s = 0; s < 4; s++) pads.state(s);
  pads.count();
  assert.equal(reads, 1, 'four slots and a count inside the window: one read');
  list = [pad(0, { buttons: { 1: 1 } })];
  assert.equal(pads.state(0).buttons, XI.A, 'inside the window the frame keeps the state it read');
  t = 2.5;
  assert.equal(pads.state(0).buttons, XI.B, 'past the window the change is read');
  assert.equal(reads, 2);
  let plain = 0;
  const unmemo = createPads(() => { plain++; return list; });
  unmemo.state(0); unmemo.state(1);
  assert.equal(plain, 2, 'without memoMs every ask reads');
});

test('round 94: with no pad, a read holds for idleMs; wake() and a found pad end the hold', () => {
  let reads = 0, t = 0;
  let list = [];
  const pads = createPads(() => { reads++; return list; }, { memoMs: 2, idleMs: 500, now: () => t });
  assert.equal(pads.state(0), null);
  t = 100; pads.state(0); pads.count();
  t = 499; pads.state(3);
  assert.equal(reads, 1, 'no pad: one read serves the next 500 ms, not just 2');
  list = [pad(0, { buttons: { 0: 1 } })];
  assert.equal(pads.state(0), null, 'a pad that appears inside the hold is not seen yet');
  t = 500.5;
  assert.equal(pads.state(0).buttons, XI.A, 'past idleMs it is');
  assert.equal(reads, 2);
  t = 501; pads.state(0);
  t = 503; pads.state(0);
  assert.equal(reads, 3, 'with a pad the hold is memoMs again');
  list = [];
  t = 506; pads.state(0);
  assert.equal(reads, 4);
  list = [pad(1, { buttons: { 1: 1 } })];
  t = 507; assert.equal(pads.state(0), null, 'the pad went away: idle again');
  pads.wake();
  assert.equal(pads.state(0).buttons, XI.B, 'wake() reads at once (gamepadconnected)');
  assert.equal(reads, 5);
  const memoOnly = createPads(() => { reads++; return []; }, { memoMs: 2, now: () => t });
  const before = reads;
  memoOnly.state(0); t = 510; memoOnly.state(0);
  assert.equal(reads - before, 2, 'without idleMs an empty read holds memoMs only');
});

test('round 94: the page wakes the pad reader on gamepadconnected and holds idle reads 500 ms', () => {
  const page = readFileSync(new URL('../scripts/recomp/web/boot_web.mjs', import.meta.url), 'utf8');
  assert.ok(page.includes('{ memoMs: 2, idleMs: 500 }'), 'the page reader holds an empty read 500 ms');
  assert.ok(page.includes("window.addEventListener('gamepadconnected', (e) => { pads.wake();"), 'a connect wakes it');
  assert.ok(page.includes("window.addEventListener('gamepaddisconnected', (e) => { pads.wake();"), 'so does a disconnect');
});
﻿
test('R44 stable pad snapshots, in-place changes and reordered hotplug lists', async () => {
  const { createPadKeys, createPadGate } = await import('../scripts/recomp/web/gamepad.mjs');
  const raw = [5, 3, 4, 7, 2, 0].map((i) => pad(i));
  const pads = createPads(() => raw);
  assert.deepEqual([0, 1, 2, 3].map((s) => pads.pad(s).index), [0, 2, 3, 4]);
  const first = pads.state(0);
  assert.equal(first.packet, 1);
  for (let i = 0; i < 20; i++) assert.equal(pads.state(0), first);
  raw.reverse();
  const gp = raw[0];
  for (let i = 0; i < 4; i++) gp.axes[i] = 1;
  gp.buttons[0].pressed = true;
  gp.buttons[6].value = 0.75;
  const next = pads.state(0);
  assert.equal(first.buttons, 0);
  assert.equal(first.lx, 0);
  assert.equal(next.packet, 2);
  assert.equal(next.buttons, XI.A);
  assert.equal(next.lt, 191);
  const gate = createPadGate(), keys = createPadKeys();
  assert.equal(gate(next, true), gate(next, true));
  assert.equal(gate(next, false).buttons, 0);
  assert.deepEqual(keys.read(next, 0), ['a', 'down']);
  assert.equal(keys.read(next, 1), keys.read(next, 379));
  assert.deepEqual(keys.read(next, 380), ['down']);
  gp.buttons[6].value = 0.7505;
  assert.equal(pads.state(0), next, 'quantized state is unchanged');
  gp.buttons[6].value = 0.751;
  assert.equal(pads.state(0).lt, 192);
  assert.equal(pads.state(0).packet, 3);
  raw.length = 0;
  assert.equal(pads.state(0), null);
  raw.push(gp);
  assert.equal(pads.state(0).packet, 4);
});
