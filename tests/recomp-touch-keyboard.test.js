// recomp-touch-keyboard.test.js -- Issue #50: built-in Isaac touch keyboard,
// mod hotkeys, hold-safe press timing, Mouse Mode LMB/RMB routing, and stage tap forwarding.
import test from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { join, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';
import {
  PINNED_KEYS_KEY,
  MIN_HOTKEY_HOLD_MS,
  MIN_TYPE_HOLD_MS,
  MIN_MOUSE_HOLD_MS,
  MAX_PINNED_KEYS,
  MOD_ROWS,
  QWERTY_ROWS,
  isKnownKey,
  keyLabel,
  readPinnedKeys,
  writePinnedKeys,
  createKeyController,
  createMouseController,
  computeKeysButtonLayout,
  createTouchKeyboard,
} from '../scripts/recomp/web/touch_keyboard.mjs';

const root = join(dirname(fileURLToPath(import.meta.url)), '..');

function makeFakeClock() {
  let time = 1000, nextId = 1;
  const timers = new Map();
  return {
    now: () => time,
    setTimeout(fn, ms) {
      const id = nextId++;
      timers.set(id, { at: time + Math.max(0, ms), fn });
      return id;
    },
    clearTimeout(id) { timers.delete(id); },
    advance(ms) {
      const target = time + ms;
      while (true) {
        let earliestId = null, earliestAt = Infinity;
        for (const [id, t] of timers) {
          if (t.at <= target && t.at < earliestAt) { earliestAt = t.at; earliestId = id; }
        }
        if (earliestId === null) break;
        const t = timers.get(earliestId);
        timers.delete(earliestId);
        time = t.at;
        t.fn();
      }
      time = target;
    },
    pendingCount: () => timers.size,
  };
}

test('Issue #50: every key in MOD_ROWS and QWERTY_ROWS is known and backed by boot_web.mjs KEYS', () => {
  const boot = readFileSync(join(root, 'scripts', 'recomp', 'web', 'boot_web.mjs'), 'utf8');
  const keysBlock = boot.slice(boot.indexOf('const KEYS = {'), boot.indexOf('\nconst timeline = [];'));
  const bootKeys = new Set();
  for (const m of keysBlock.matchAll(/(?:^|[,{\s])(?:'([a-z0-9]+)'|([a-z][a-z0-9]*))\s*:\s*\[/g)) {
    bootKeys.add(m[1] || m[2]);
  }

  const modFlat = MOD_ROWS.flat();
  const qwertyFlat = QWERTY_ROWS.flat();
  for (const k of [...modFlat, ...qwertyFlat]) {
    assert.equal(isKnownKey(k), true, `${k} is known in touch_keyboard.mjs`);
    assert.equal(bootKeys.has(k), true, `${k} exists in boot_web.mjs KEYS`);
  }

  // Required MODS tab keys
  for (const req of ['j', 'l', 'c', 'm', 'f1', 'f2', 'f3', 'f4', 'f5', 'f6', 'f7', 'f8', 'f9', 'f10', 'f11', 'f12',
    'tab', 'escape', 'grave', 'e', 'q', 'r', 'enter', 'backspace', 'left', 'down', 'up', 'right']) {
    assert.ok(modFlat.includes(req), `MODS tab includes ${req}`);
  }

  // Required QWERTY tab keys: full A-Z, 0-9, punctuation, modifiers
  for (const ch of 'abcdefghijklmnopqrstuvwxyz0123456789') {
    assert.ok(qwertyFlat.includes(ch), `QWERTY tab includes ${ch}`);
  }
  for (const sym of ['grave', 'minus', 'equals', 'lbracket', 'rbracket', 'backslash', 'semicolon', 'quote', 'comma', 'period', 'slash', 'shift', 'ctrl', 'alt']) {
    assert.ok(qwertyFlat.includes(sym), `QWERTY tab includes ${sym}`);
  }

  // Key labels reflect shift & MODS conventions
  assert.equal(keyLabel('grave', { mods: true }), '~');
  assert.equal(keyLabel('grave', { shifted: false }), '`');
  assert.equal(keyLabel('grave', { shifted: true }), '~');
  assert.equal(keyLabel('1', { shifted: true }), '!');
  assert.equal(keyLabel('a', { shifted: false }), 'a');
  assert.equal(keyLabel('a', { shifted: true }), 'A');
  assert.equal(keyLabel('j', { mods: true }), 'J');
});

test('Issue #50: hold-safe key controller enforces ~220-250 ms minimum hold on quick taps and preserves long holds', () => {
  assert.ok(MIN_HOTKEY_HOLD_MS >= 220 && MIN_HOTKEY_HOLD_MS <= 250, `MIN_HOTKEY_HOLD_MS=${MIN_HOTKEY_HOLD_MS} in [220,250]`);
  const clock = makeFakeClock();
  const events = [];
  const ctrl = createKeyController({
    emit: (k, down) => events.push({ k, down, t: clock.now() }),
    now: clock.now,
    setTimeout: clock.setTimeout,
    clearTimeout: clock.clearTimeout,
  });

  // 1. Quick 20 ms tap on 'j' (e.g. Da Rules open hotkey) holds until MIN_HOTKEY_HOLD_MS
  ctrl.press('j', { pointerId: 1, minHoldMs: MIN_HOTKEY_HOLD_MS });
  clock.advance(20);
  ctrl.release('j', 1);
  assert.deepEqual(events, [{ k: 'j', down: true, t: 1000 }], 'still held right after quick tap lift');
  assert.equal(ctrl.isDown('j'), true);

  clock.advance(MIN_HOTKEY_HOLD_MS - 21);
  assert.equal(events.length, 1, 'still held 1 ms before minimum hold finishes');
  clock.advance(1);
  assert.deepEqual(events, [
    { k: 'j', down: true, t: 1000 },
    { k: 'j', down: false, t: 1000 + MIN_HOTKEY_HOLD_MS },
  ], 'releases exactly at MIN_HOTKEY_HOLD_MS');
  assert.equal(ctrl.isDown('j'), false);

  // 2. Long hold on 'r' (quick restart) stays down while finger is pressed and releases immediately on lift
  events.length = 0;
  const start = clock.now();
  ctrl.press('r', { pointerId: 2, minHoldMs: MIN_HOTKEY_HOLD_MS });
  clock.advance(1200);
  assert.deepEqual(events, [{ k: 'r', down: true, t: start }], 'stays held across 1200 ms finger hold');
  ctrl.release('r', 2);
  assert.deepEqual(events, [
    { k: 'r', down: true, t: start },
    { k: 'r', down: false, t: start + 1200 },
  ], 'releases immediately after long hold without extra delay');
  assert.equal(clock.pendingCount(), 0);

  // 3. Rapid double-tap flushes pending release cleanly so no repeated letter is lost
  events.length = 0;
  ctrl.press('o', { pointerId: 3, minHoldMs: MIN_TYPE_HOLD_MS });
  clock.advance(10);
  ctrl.release('o', 3);
  clock.advance(20);
  ctrl.press('o', { pointerId: 4, minHoldMs: MIN_TYPE_HOLD_MS });
  assert.deepEqual(events.map((e) => [e.k, e.down]), [['o', true], ['o', false], ['o', true]]);
  ctrl.release('o', 4);
  clock.advance(MIN_TYPE_HOLD_MS);
  assert.deepEqual(events.map((e) => [e.k, e.down]), [['o', true], ['o', false], ['o', true], ['o', false]]);

  // 4. Slow framerate: frame-aware hold stretches past MIN_HOTKEY_HOLD_MS until minHoldFrames elapse, capped at maxHoldMs
  events.length = 0;
  let curFrame = 100;
  const slowCtrl = createKeyController({
    emit: (k, down) => events.push({ k, down, t: clock.now(), f: curFrame }),
    readFrame: () => curFrame,
    now: clock.now,
    setTimeout: clock.setTimeout,
    clearTimeout: clock.clearTimeout,
    maxHoldMs: 600,
  });
  slowCtrl.tap('j', MIN_HOTKEY_HOLD_MS, 8);
  clock.advance(MIN_HOTKEY_HOLD_MS);
  assert.equal(events.length, 1, 'still held when only 0 frames advanced');
  curFrame = 108;
  clock.advance(32);
  assert.equal(events.length, 2, 'releases once minHoldFrames elapsed');
  assert.equal(events[1].down, false);

  // Frozen game safety cap: releases at maxHoldMs even if frames stop advancing
  events.length = 0;
  slowCtrl.tap('j', MIN_HOTKEY_HOLD_MS, 8);
  clock.advance(600);
  assert.equal(events.length, 2, 'safety cap prevents stuck key if game pauses/freezes');
  assert.equal(events[1].down, false);
});

test('Issue #50: Shift / Ctrl / Alt support both one-shot tap latch and two-finger hold chords', () => {
  const clock = makeFakeClock();
  const events = [];
  const ctrl = createKeyController({
    emit: (k, down) => events.push([k, down]),
    now: clock.now,
    setTimeout: clock.setTimeout,
    clearTimeout: clock.clearTimeout,
  });

  // One-shot latch: tap Shift -> idle native shift is UP -> press '1' wraps shift around '1' and unlatches
  ctrl.press('shift', { pointerId: 1 });
  ctrl.release('shift', 1);
  assert.equal(ctrl.isShifted(), true);
  assert.deepEqual(events, [['shift', true], ['shift', false]], 'latched modifier does not stay stuck down while idle');

  events.length = 0;
  ctrl.press('1', { pointerId: 2, minHoldMs: 80 });
  assert.equal(ctrl.isShifted(), false, 'one-shot latch consumed on keydown');
  assert.deepEqual(events, [['shift', true], ['1', true]], 'latched shift presses ahead of key');
  ctrl.release('1', 2);
  clock.advance(80);
  assert.deepEqual(events, [['shift', true], ['1', true], ['1', false], ['shift', false]], 'shift releases right after key');

  // Two-finger hold chord: hold Ctrl + tap C -> no latch left behind
  events.length = 0;
  ctrl.press('ctrl', { pointerId: 10 });
  ctrl.press('c', { pointerId: 11, minHoldMs: 80 });
  ctrl.release('c', 11);
  clock.advance(80);
  ctrl.release('ctrl', 10);
  assert.equal(ctrl.isModifierActive('ctrl'), false, 'held chord does not latch ctrl');
  assert.deepEqual(events, [['ctrl', true], ['c', true], ['c', false], ['ctrl', false]]);

  // releaseAll cleans up pending holds cleanly
  events.length = 0;
  ctrl.press('j', { pointerId: 20, minHoldMs: 240 });
  ctrl.release('j', 20);
  ctrl.releaseAll();
  assert.deepEqual(events, [['j', true], ['j', false]]);
  assert.equal(clock.pendingCount(), 0);
});

test('Issue #50: mouse controller enforces tick-safe ~100-120 ms hold for LMB (0) and RMB (2) and supports dragging', () => {
  assert.ok(MIN_MOUSE_HOLD_MS >= 100 && MIN_MOUSE_HOLD_MS <= 120, `MIN_MOUSE_HOLD_MS=${MIN_MOUSE_HOLD_MS} in [100,120]`);
  const clock = makeFakeClock();
  const mouseEvents = [];
  const mc = createMouseController({
    emitMouse: (gx, gy, btn, down) => mouseEvents.push({ gx, gy, btn, down, t: clock.now() }),
    now: clock.now,
    setTimeout: clock.setTimeout,
    clearTimeout: clock.clearTimeout,
  });

  // Quick LMB tap (15 ms finger contact) stays down for MIN_MOUSE_HOLD_MS
  mc.down(240, 135, 0, 1);
  clock.advance(15);
  mc.up(240, 135, 1);
  assert.equal(mouseEvents.length, 1);
  assert.deepEqual(mouseEvents[0], { gx: 240, gy: 135, btn: 0, down: true, t: 1000 });
  clock.advance(MIN_MOUSE_HOLD_MS - 15);
  assert.equal(mouseEvents.length, 2);
  assert.deepEqual(mouseEvents[1], { gx: 240, gy: 135, btn: 0, down: false, t: 1000 + MIN_MOUSE_HOLD_MS });

  // Quick RMB tap (btn = 2) holds MIN_MOUSE_HOLD_MS
  mouseEvents.length = 0;
  const t0 = clock.now();
  mc.tap(120, 68, 2);
  assert.deepEqual(mouseEvents, [{ gx: 120, gy: 68, btn: 2, down: true, t: t0 }]);
  clock.advance(MIN_MOUSE_HOLD_MS);
  assert.deepEqual(mouseEvents, [
    { gx: 120, gy: 68, btn: 2, down: true, t: t0 },
    { gx: 120, gy: 68, btn: 2, down: false, t: t0 + MIN_MOUSE_HOLD_MS },
  ]);

  // Dragging moves cursor continuously and releases immediately after long hold
  mouseEvents.length = 0;
  const t1 = clock.now();
  mc.down(100, 100, 0, 5);
  clock.advance(60);
  mc.move(180, 120, 5);
  clock.advance(100);
  mc.up(200, 140, 5);
  assert.deepEqual(mouseEvents, [
    { gx: 100, gy: 100, btn: 0, down: true, t: t1 },
    { gx: 180, gy: 120, btn: undefined, down: undefined, t: t1 + 60 },
    { gx: 200, gy: 140, btn: 0, down: false, t: t1 + 160 },
  ]);
  assert.equal(clock.pendingCount(), 0);
});

test('Issue #50: pinned keys validate, deduplicate, cap, and persist in localStorage safely', () => {
  const map = new Map();
  const storage = {
    getItem: (k) => (map.has(k) ? map.get(k) : null),
    setItem: (k, v) => map.set(k, String(v)),
    removeItem: (k) => map.delete(k),
  };

  assert.deepEqual(readPinnedKeys(storage), []);
  const saved = writePinnedKeys(['J', 'f2', 'j', 'shift', 'notakey', 'grave', 'f12'], storage);
  assert.deepEqual(saved, ['j', 'f2', 'grave', 'f12']);
  assert.deepEqual(readPinnedKeys(storage), ['j', 'f2', 'grave', 'f12']);

  // Capped at MAX_PINNED_KEYS
  const many = Array.from({ length: 20 }, (_, i) => String.fromCharCode(97 + i));
  assert.equal(writePinnedKeys(many, storage).length, MAX_PINNED_KEYS);

  // Clearing removes key
  assert.deepEqual(writePinnedKeys([], storage), []);
  assert.equal(map.has(PINNED_KEYS_KEY), false);

  // Throwing / corrupt storage degrades safely
  assert.deepEqual(readPinnedKeys({ getItem() { throw new Error('blocked'); } }), []);
  assert.deepEqual(readPinnedKeys({ getItem: () => '{bad json' }), []);
});

test('Issue #50: KEYS button sits cleanly to the left of Pause/Twin marks without overlap across viewports', () => {
  const pauseBox = { x: 365, y: 13, w: 26, h: 25 };
  const twinBox = { x: 337, y: 13, w: 26, h: 25 };
  for (const [label, box] of [
    ['960x540 desktop', { x: 0, y: 0, w: 960, h: 540, s: 2 }],
    ['844x390 landscape phone', { x: 75.5, y: 0, w: 693, h: 390, s: 693 / 480 }],
    ['390x844 portrait phone', { x: 0, y: 34, w: 390, h: 219.375, s: 390 / 480 }],
  ]) {
    const pos = computeKeysButtonLayout({ box, pauseBox, twinBox: null, inRun: true });
    const pauseLeft = box.x + pauseBox.x * box.s;
    assert.ok(pos.x >= 4 && pos.x + pos.w < pauseLeft, `${label}: KEYS (${pos.x}..${pos.x + pos.w}) clears pause (${pauseLeft})`);

    const posTwin = computeKeysButtonLayout({ box, pauseBox, twinBox, inRun: true });
    const twinLeft = box.x + twinBox.x * box.s;
    assert.ok(posTwin.x >= 4 && posTwin.x + posTwin.w < twinLeft, `${label}: KEYS clears twin (${twinLeft})`);
  }
});

test('Issue #50: createTouchControls wires Mouse Mode LMB/RMB routing and portrait/landscape stage taps without breaking sticks', async () => {
  const { createTouchControls } = await import('../scripts/recomp/web/touch_controls.mjs');
  const makeClassList = () => {
    const s = new Set();
    return {
      add: (...a) => { for (const x of a) s.add(x); },
      remove: (...a) => { for (const x of a) s.delete(x); },
      contains: (x) => s.has(x),
      toggle: (x, f) => { const on = f === undefined ? !s.has(x) : !!f; if (on) s.add(x); else s.delete(x); return on; },
    };
  };
  const makeCtx = () => ({ imageSmoothingEnabled: false, clearRect() {}, drawImage() {}, fillRect() {} });
  const makeEl = (tag) => {
    const children = [];
    const el = {
      tagName: tag.toUpperCase(), id: '', className: '', dataset: {}, style: {}, hidden: false,
      width: 0, height: 0, value: '', textContent: '',
      classList: makeClassList(),
      _listeners: new Map(),
      _children: children,
      setAttribute() {},
      remove() {},
      append(...nodes) { for (const n of nodes) children.push(n); },
      focus() {}, blur() {},
      addEventListener(k, fn) { if (!this._listeners.has(k)) this._listeners.set(k, []); this._listeners.get(k).push(fn); },
      removeEventListener(k, fn) { const l = this._listeners.get(k); if (l) this._listeners.set(k, l.filter((x) => x !== fn)); },
      dispatch(k, ev) { for (const fn of (this._listeners.get(k) || []).slice()) fn(ev); },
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
      contains(target) {
        if (target === el) return true;
        return children.some((c) => c === target || (c && typeof c.contains === 'function' && c.contains(target)));
      },
    };
    return el;
  };

  const barEl = makeEl('canvas'), keysEl = makeEl('input'), backEl = makeEl('canvas'), padEl = makeEl('div');
  const moveEl = makeEl('div'); moveEl.dataset.stick = 'move';
  const fireEl = makeEl('div'); fireEl.dataset.stick = 'fire';
  const mainEl = makeEl('main');
  const stageEl = makeEl('div');
  let stageRect = { left: 0, top: 0, width: 960, height: 540 };
  stageEl.getBoundingClientRect = () => stageRect;
  const docEl = makeEl('html');
  let rootEl = null;

  const prev = {
    window: globalThis.window, document: globalThis.document, location: globalThis.location,
    requestAnimationFrame: globalThis.requestAnimationFrame, cancelAnimationFrame: globalThis.cancelAnimationFrame,
    innerWidth: globalThis.innerWidth, innerHeight: globalThis.innerHeight,
    getComputedStyle: globalThis.getComputedStyle, ResizeObserver: globalThis.ResizeObserver,
  };

  let frame = 1;
  globalThis.innerWidth = 960;
  globalThis.innerHeight = 540;
  globalThis.getComputedStyle = () => ({ paddingLeft: '0', paddingRight: '0', paddingBottom: '0' });
  globalThis.ResizeObserver = undefined;
  globalThis.location = { search: '?touch=1' };
  globalThis.requestAnimationFrame = () => 1;
  globalThis.cancelAnimationFrame = () => {};
  globalThis.document = {
    hidden: false, activeElement: null, documentElement: docEl,
    querySelector: (s) => (s === 'main' ? mainEl : null),
    getElementById: (id) => (id === 'stage' ? stageEl : null),
    createElement: (t) => {
      const el = makeEl(t);
      if (t === 'section' && !rootEl) rootEl = el;
      return el;
    },
    addEventListener() {}, removeEventListener() {},
  };
  globalThis.window = {
    isaacFrame: frame,
    matchMedia: () => ({ matches: true, addEventListener() {}, removeEventListener() {} }),
    addEventListener() {}, removeEventListener() {},
  };

  const keyEvents = [];
  const mouseEvents = [];
  let tc = null, tcPort = null;
  try {
    tc = createTouchControls({
      readFrame: () => frame,
      readState: () => ({ ready: true, running: true, transit: false, cinematic: false, cutscene: false, paused: false, menu: 0, twins: false, better: false, frame: ++frame, blocked: false }),
      emit: (k, down) => keyEvents.push(['touch', k, down]),
      emitKbd: (k, down) => keyEvents.push(['kbd', k, down]),
      emitMouse: (gx, gy, btn, down) => mouseEvents.push({ gx: Math.round(gx), gy: Math.round(gy), btn, down }),
      guest: () => null,
      readAsset: async () => null,
    });

    const ptr = (type, id, x, y) => rootEl.dispatch(type, {
      pointerId: id, clientX: x, clientY: y, button: 0, target: rootEl,
      preventDefault() {}, stopPropagation() {},
    });

    // 1. Mouse Mode ON: stage drag/click routes via emitMouse (LMB then RMB) with ZERO virtual stick keys!
    tc.setMouseMode(true);
    tc.setMouseButton(0);
    ptr('pointerdown', 1, 480, 270); // game (240, 135)
    ptr('pointermove', 1, 520, 270); // game (260, 135)
    ptr('pointerup', 1, 520, 270);
    assert.deepEqual(keyEvents, [], 'Mouse Mode emits zero virtual stick keys');
    assert.deepEqual(mouseEvents.slice(0, 2), [
      { gx: 240, gy: 135, btn: 0, down: true },
      { gx: 260, gy: 135, btn: undefined, down: undefined },
    ]);

    mouseEvents.length = 0;
    tc.setMouseButton(2); // RMB
    ptr('pointerdown', 2, 240, 135); // game (120, 68) -- flushes pointer 1's pending LMB hold first!
    assert.deepEqual(mouseEvents[0], { gx: 260, gy: 135, btn: 0, down: false }, 'prior quick LMB release flushes before RMB press');
    assert.deepEqual(mouseEvents[1], { gx: 120, gy: 68, btn: 2, down: true }, 'Mouse Mode RMB forwards btn=2');
    ptr('pointercancel', 2, 240, 135);
    assert.deepEqual(mouseEvents[2], { gx: 120, gy: 68, btn: 2, down: false }, 'Mouse Mode RMB releases btn=2');

    // 2. Mouse Mode OFF: landscape quick-tap on open stage forwards a mouse tap without stick keys
    tc.setMouseMode(false);
    keyEvents.length = 0;
    mouseEvents.length = 0;
    ptr('pointerdown', 3, 480, 270);
    ptr('pointerup', 3, 480, 270);
    assert.deepEqual(keyEvents, [], 'quick tap without drag emits no walk/shoot keys');
    assert.equal(mouseEvents.length, 1);
    assert.deepEqual(mouseEvents[0], { gx: 240, gy: 135, btn: 0, down: true });

    // 3. Mouse Mode OFF: landscape drag uses stick and emits ZERO mouse events
    mouseEvents.length = 0;
    keyEvents.length = 0;
    ptr('pointerdown', 4, 200, 270);
    ptr('pointermove', 4, 280, 270);
    ptr('pointerup', 4, 280, 270);
    assert.ok(keyEvents.some(([, k, d]) => k === 'd' && d === true), 'landscape drag walks right');
    assert.deepEqual(mouseEvents, [], 'stick drag emits zero mouse clicks');

    // 3b. Landscape locked sticks: tapping open stage well clear of both fixed sticks routes to mouse without stick keys
    tc.setSticksLocked(true);
    mouseEvents.length = 0;
    keyEvents.length = 0;
    ptr('pointerdown', 5, 480, 200); // center-top of 960x540, far from both locked sticks
    ptr('pointercancel', 5, 480, 200);
    assert.deepEqual(keyEvents, [], 'open-stage tap in locked mode emits no stick keys');
    assert.ok(mouseEvents.some((e) => e.gx === 240 && e.gy === 100 && e.btn === 0 && e.down === true), 'open-stage tap in locked mode clicks stage');
    assert.ok(mouseEvents.some((e) => e.gx === 240 && e.gy === 100 && e.btn === 0 && e.down === false), 'open-stage tap releases cleanly');

    // 4. Portrait stage touch (above deck) forwards directly to emitMouse
    globalThis.innerWidth = 390;
    globalThis.innerHeight = 844;
    stageRect = { left: 0, top: 34, width: 390, height: 219.375 };
    tc.setSticksLocked(false);
    tc.destroy();
    tc = null;

    // Fresh portrait instance
    rootEl = null;
    mouseEvents.length = 0;
    keyEvents.length = 0;
    tcPort = createTouchControls({
      readFrame: () => frame,
      readState: () => ({ ready: true, running: true, transit: false, cinematic: false, cutscene: false, paused: false, menu: 0, twins: false, better: false, frame: ++frame, blocked: false }),
      emit: (k, down) => keyEvents.push(['touch', k, down]),
      emitMouse: (gx, gy, btn, down) => mouseEvents.push({ gx: Math.round(gx), gy: Math.round(gy), btn, down }),
      guest: () => null,
      readAsset: async () => null,
    });
    rootEl.dispatch('pointerdown', { pointerId: 9, clientX: 195, clientY: 34 + 109.6875, button: 0, target: rootEl, preventDefault() {}, stopPropagation() {} });
    rootEl.dispatch('pointercancel', { pointerId: 9, clientX: 195, clientY: 34 + 109.6875, button: 0, target: rootEl, preventDefault() {}, stopPropagation() {} });
    assert.deepEqual(keyEvents, [], 'portrait stage tap emits zero stick keys');
    assert.deepEqual(mouseEvents, [
      { gx: 240, gy: 135, btn: 0, down: true },
      { gx: 240, gy: 135, btn: 0, down: false },
    ], 'portrait stage touch routes to mouse click');
    tcPort.destroy();
    tcPort = null;
  } finally {
    if (tc) tc.destroy();
    if (tcPort) tcPort.destroy();
    for (const [k, v] of Object.entries(prev)) {
      if (v === undefined) delete globalThis[k];
      else globalThis[k] = v;
    }
  }
});
