// touch_keyboard.mjs -- built-in Isaac-styled touch keyboard, mod hotkeys, and
// Mouse Mode controller for touch-only devices (Issue #50).
//
// Designed as a general keyboard + mouse input layer for all mods (Da Rules,
// Mod Config Menu, Dead Sea Scrolls, Encyclopedia, EID, Debug Console, etc.)
// with zero mod-specific hacks:
//   - Hold-safe key presses: stay down while held AND enforce a ~240 ms minimum
//     hold on quick MODS-tab taps so hold-counter mods (e.g. Da Rules
//     Input.IsButtonPressed until poptimer > 100) open reliably on one tap.
//   - Mouse Mode: routes stage touches directly to window.isaacInjectMouse with
//     an explicit LMB / RMB selector and tick-safe ~110 ms minimum hold so
//     30 Hz Input.IsMouseBtnPressed catches every tap.
//   - Full QWERTY tab with one-shot latchable or holdable Shift / Ctrl / Alt.
//   - Customizable pinned mod hotkeys persisted in localStorage.

export const PINNED_KEYS_KEY = 'isaac-touch-pinned-keys';
export const MIN_HOTKEY_HOLD_MS = 240;
export const MIN_HOTKEY_HOLD_FRAMES = 10;
export const MIN_TYPE_HOLD_MS = 85;
export const MIN_TYPE_HOLD_FRAMES = 3;
export const MIN_MOUSE_HOLD_MS = 110;
export const MIN_MOUSE_HOLD_FRAMES = 4;
export const MAX_SYNTHETIC_HOLD_MS = 1200;
export const MAX_PINNED_KEYS = 12;

export const MODIFIER_KEYS = new Set(['shift', 'ctrl', 'alt']);

export const KEY_META = Object.freeze({
  a: { label: 'a', shift: 'A' }, b: { label: 'b', shift: 'B' }, c: { label: 'c', shift: 'C' },
  d: { label: 'd', shift: 'D' }, e: { label: 'e', shift: 'E' }, f: { label: 'f', shift: 'F' },
  g: { label: 'g', shift: 'G' }, h: { label: 'h', shift: 'H' }, i: { label: 'i', shift: 'I' },
  j: { label: 'j', shift: 'J' }, k: { label: 'k', shift: 'K' }, l: { label: 'l', shift: 'L' },
  m: { label: 'm', shift: 'M' }, n: { label: 'n', shift: 'N' }, o: { label: 'o', shift: 'O' },
  p: { label: 'p', shift: 'P' }, q: { label: 'q', shift: 'Q' }, r: { label: 'r', shift: 'R' },
  s: { label: 's', shift: 'S' }, t: { label: 't', shift: 'T' }, u: { label: 'u', shift: 'U' },
  v: { label: 'v', shift: 'V' }, w: { label: 'w', shift: 'W' }, x: { label: 'x', shift: 'X' },
  y: { label: 'y', shift: 'Y' }, z: { label: 'z', shift: 'Z' },
  '0': { label: '0', shift: ')' }, '1': { label: '1', shift: '!' }, '2': { label: '2', shift: '@' },
  '3': { label: '3', shift: '#' }, '4': { label: '4', shift: '$' }, '5': { label: '5', shift: '%' },
  '6': { label: '6', shift: '^' }, '7': { label: '7', shift: '&' }, '8': { label: '8', shift: '*' },
  '9': { label: '9', shift: '(' },
  f1: { label: 'F1' }, f2: { label: 'F2' }, f3: { label: 'F3' }, f4: { label: 'F4' },
  f5: { label: 'F5' }, f6: { label: 'F6' }, f7: { label: 'F7' }, f8: { label: 'F8' },
  f9: { label: 'F9' }, f10: { label: 'F10' }, f11: { label: 'F11' }, f12: { label: 'F12' },
  grave: { label: '`', shift: '~', modLabel: '~' },
  minus: { label: '-', shift: '_' }, equals: { label: '=', shift: '+' },
  lbracket: { label: '[', shift: '{' }, rbracket: { label: ']', shift: '}' },
  backslash: { label: '\\', shift: '|' }, semicolon: { label: ';', shift: ':' },
  quote: { label: "'", shift: '"' }, comma: { label: ',', shift: '<' },
  period: { label: '.', shift: '>' }, slash: { label: '/', shift: '?' },
  tab: { label: 'TAB', wide: 1.3 }, escape: { label: 'ESC', wide: 1.3 },
  backspace: { label: 'BKSP', wide: 1.55 }, enter: { label: 'ENTER', wide: 1.7 },
  space: { label: 'SPACE', wide: 3.2 },
  shift: { label: 'SHIFT', wide: 1.6 }, ctrl: { label: 'CTRL', wide: 1.35 }, alt: { label: 'ALT', wide: 1.25 },
  up: { label: '↑' }, down: { label: '↓' }, left: { label: '←' }, right: { label: '→' },
  insert: { label: 'INS' }, delete: { label: 'DEL' }, home: { label: 'HOME' },
  end: { label: 'END' }, pageup: { label: 'PGUP' }, pagedown: { label: 'PGDN' },
});

export const MOD_ROWS = Object.freeze([
  ['j', 'l', 'c', 'm', 'grave', 'tab', 'escape', 'r', 'e', 'q'],
  ['f1', 'f2', 'f3', 'f4', 'f5', 'f6', 'f7', 'f8', 'f9', 'f10', 'f11', 'f12'],
  ['left', 'down', 'up', 'right', 'backspace', 'enter', 'space'],
]);

export const QWERTY_ROWS = Object.freeze([
  ['grave', '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', 'minus', 'equals', 'backspace'],
  ['q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', 'lbracket', 'rbracket', 'backslash'],
  ['a', 's', 'd', 'f', 'g', 'h', 'j', 'k', 'l', 'semicolon', 'quote', 'enter'],
  ['shift', 'z', 'x', 'c', 'v', 'b', 'n', 'm', 'comma', 'period', 'slash'],
  ['ctrl', 'alt', 'escape', 'tab', 'space', 'delete', 'left', 'down', 'up', 'right'],
]);

export function isKnownKey(name) {
  return typeof name === 'string' && Object.prototype.hasOwnProperty.call(KEY_META, name.toLowerCase());
}

export function keyLabel(name, { shifted = false, mods = false } = {}) {
  const k = String(name || '').toLowerCase();
  const meta = KEY_META[k];
  if (!meta) return k.toUpperCase();
  if (mods) {
    if (meta.modLabel) return meta.modLabel;
    return meta.label.length === 1 ? meta.label.toUpperCase() : meta.label;
  }
  if (shifted && meta.shift) return meta.shift;
  return meta.label;
}

export function readPinnedKeys(storage = null) {
  if (!storage) return [];
  try {
    const raw = storage.getItem(PINNED_KEYS_KEY);
    if (!raw) return [];
    const parsed = JSON.parse(raw);
    if (!Array.isArray(parsed)) return [];
    const out = [], seen = new Set();
    for (const item of parsed) {
      const k = String(item || '').toLowerCase();
      if (!isKnownKey(k) || MODIFIER_KEYS.has(k) || seen.has(k)) continue;
      seen.add(k);
      out.push(k);
      if (out.length >= MAX_PINNED_KEYS) break;
    }
    return out;
  } catch {
    return [];
  }
}

export function writePinnedKeys(keys, storage = null) {
  const clean = [], seen = new Set();
  for (const item of keys || []) {
    const k = String(item || '').toLowerCase();
    if (!isKnownKey(k) || MODIFIER_KEYS.has(k) || seen.has(k)) continue;
    seen.add(k);
    clean.push(k);
    if (clean.length >= MAX_PINNED_KEYS) break;
  }
  if (storage) {
    try {
      if (clean.length) storage.setItem(PINNED_KEYS_KEY, JSON.stringify(clean));
      else if (typeof storage.removeItem === 'function') storage.removeItem(PINNED_KEYS_KEY);
      else storage.setItem(PINNED_KEYS_KEY, '[]');
    } catch { /* storage blocked */ }
  }
  return clean;
}

// Pure hold-safe keyboard state machine:
//   - Physical holds stay down while finger is pressed.
//   - Quick taps stay down for at least `minHoldMs` (~240 ms for mod hotkeys so
//     hold-counter mods like Da Rules `poptimer > 100` trigger on a single tap).
//   - Shift / Ctrl / Alt support both hold-chord and tap-to-latch (one-shot).
export function createKeyController({
  emit,
  readFrame = null,
  now = () => performance.now(),
  setTimeout: schedule = (fn, ms) => globalThis.setTimeout(fn, ms),
  clearTimeout: cancel = (id) => globalThis.clearTimeout(id),
  minHotkeyHoldMs = MIN_HOTKEY_HOLD_MS,
  minHotkeyHoldFrames = MIN_HOTKEY_HOLD_FRAMES,
  minTypeHoldMs = MIN_TYPE_HOLD_MS,
  minTypeHoldFrames = MIN_TYPE_HOLD_FRAMES,
  maxHoldMs = MAX_SYNTHETIC_HOLD_MS,
  onStateChange = null,
} = {}) {
  const held = new Map();      // key -> { downAt, downFrame, minHoldMs, minHoldFrames, mods, releaseTimer, pointerId }
  const heldMods = new Map();  // mod -> { pointerId, usedWithKey }
  const latched = new Set();   // one-shot latched modifiers
  const emittedMods = new Map(); // mod -> refcount of active native holds

  const frameNow = () => {
    if (typeof readFrame !== 'function') return null;
    const f = readFrame();
    return typeof f === 'number' && Number.isFinite(f) ? f : null;
  };
  const notify = () => { if (onStateChange) onStateChange(); };

  function modAcquire(mod) {
    const count = emittedMods.get(mod) || 0;
    emittedMods.set(mod, count + 1);
    if (count === 0 && emit) emit(mod, true);
  }
  function modRelease(mod) {
    const count = emittedMods.get(mod) || 0;
    if (count <= 0) return;
    if (count === 1) {
      emittedMods.delete(mod);
      if (emit) emit(mod, false);
    } else {
      emittedMods.set(mod, count - 1);
    }
  }

  function finishKey(key, entry) {
    if (held.get(key) !== entry) return;
    if (entry.releaseTimer !== null) { cancel(entry.releaseTimer); entry.releaseTimer = null; }
    held.delete(key);
    if (emit) emit(key, false);
    for (const m of entry.mods) modRelease(m);
    notify();
  }

  function press(rawKey, { pointerId = null, minHoldMs = minHotkeyHoldMs, minHoldFrames = minHotkeyHoldFrames } = {}) {
    const key = String(rawKey || '').toLowerCase();
    if (!isKnownKey(key)) return false;
    if (MODIFIER_KEYS.has(key)) {
      if (heldMods.has(key)) return false;
      heldMods.set(key, { pointerId, usedWithKey: false });
      modAcquire(key);
      notify();
      return true;
    }
    const existing = held.get(key);
    if (existing) {
      // Rapid re-tap while a previous quick tap is finishing its minimum hold:
      // release the old hold immediately so the new edge reaches the game.
      if (existing.releaseTimer !== null) finishKey(key, existing);
      else return false;
    }
    for (const info of heldMods.values()) info.usedWithKey = true;
    const mods = [];
    for (const mod of latched) {
      if (!heldMods.has(mod)) {
        mods.push(mod);
        modAcquire(mod);
      }
    }
    if (latched.size) latched.clear();
    if (emit) emit(key, true);
    held.set(key, {
      downAt: now(),
      downFrame: frameNow(),
      minHoldMs: Math.max(0, Number(minHoldMs) || 0),
      minHoldFrames: Math.max(0, Number(minHoldFrames) || 0),
      mods,
      releaseTimer: null,
      pointerId,
    });
    notify();
    return true;
  }

  function release(rawKey, pointerId = null) {
    const key = String(rawKey || '').toLowerCase();
    if (!isKnownKey(key)) return false;
    if (MODIFIER_KEYS.has(key)) {
      const info = heldMods.get(key);
      if (!info || (pointerId !== null && info.pointerId !== pointerId)) return false;
      heldMods.delete(key);
      modRelease(key);
      if (!info.usedWithKey) {
        if (latched.has(key)) latched.delete(key);
        else latched.add(key);
      }
      notify();
      return true;
    }
    const entry = held.get(key);
    if (!entry || entry.releaseTimer !== null) return false;
    if (pointerId !== null && entry.pointerId !== pointerId) return false;
    entry.pointerId = null;
    const settle = () => {
      if (held.get(key) !== entry) return;
      const elapsed = Math.max(0, now() - entry.downAt);
      const remainingMs = entry.minHoldMs - elapsed;
      if (remainingMs > 0) {
        entry.releaseTimer = schedule(() => { entry.releaseTimer = null; settle(); }, remainingMs);
        return;
      }
      const curFrame = frameNow();
      if (entry.downFrame !== null && curFrame !== null && entry.minHoldFrames > 0
        && curFrame - entry.downFrame < entry.minHoldFrames && elapsed < maxHoldMs) {
        const wait = Math.min(32, Math.max(1, maxHoldMs - elapsed));
        entry.releaseTimer = schedule(() => { entry.releaseTimer = null; settle(); }, wait);
        return;
      }
      finishKey(key, entry);
    };
    settle();
    return true;
  }

  function tap(rawKey, minHoldMs = minHotkeyHoldMs, minHoldFrames = minHotkeyHoldFrames) {
    if (!press(rawKey, { pointerId: null, minHoldMs, minHoldFrames })) return false;
    return release(rawKey, null);
  }

  function releaseAll() {
    for (const [key, entry] of [...held.entries()]) finishKey(key, entry);
    for (const mod of [...heldMods.keys()]) {
      heldMods.delete(mod);
      modRelease(mod);
    }
    for (const mod of [...emittedMods.keys()]) {
      emittedMods.delete(mod);
      if (emit) emit(mod, false);
    }
    latched.clear();
    notify();
  }

  return {
    press,
    release,
    tap,
    releaseAll,
    isDown: (k) => held.has(String(k).toLowerCase()) || heldMods.has(String(k).toLowerCase()),
    isModifierActive: (m) => heldMods.has(m) || latched.has(m),
    isShifted: () => heldMods.has('shift') || latched.has('shift'),
    latchedModifiers: () => [...latched],
    activeKeys: () => [...held.keys()],
    minHotkeyHoldMs,
    minTypeHoldMs,
  };
}

// Pure hold-safe synthetic mouse controller for Mouse Mode and stage taps:
// enforces a ~110 ms minimum press duration on quick taps so 30 Hz game ticks
// (Input.IsMouseBtnPressed) reliably observe every touch click.
export function createMouseController({
  emitMouse,
  readFrame = null,
  now = () => performance.now(),
  setTimeout: schedule = (fn, ms) => globalThis.setTimeout(fn, ms),
  clearTimeout: cancel = (id) => globalThis.clearTimeout(id),
  minHoldMs = MIN_MOUSE_HOLD_MS,
  minHoldFrames = MIN_MOUSE_HOLD_FRAMES,
  maxHoldMs = MAX_SYNTHETIC_HOLD_MS,
} = {}) {
  let active = null; // { pointerId, btn, gx, gy, downAt, downFrame, releaseTimer }

  const frameNow = () => {
    if (typeof readFrame !== 'function') return null;
    const f = readFrame();
    return typeof f === 'number' && Number.isFinite(f) ? f : null;
  };

  function finish(entry) {
    if (!entry) return;
    if (entry.releaseTimer !== null) { cancel(entry.releaseTimer); entry.releaseTimer = null; }
    if (active === entry) active = null;
    if (emitMouse) emitMouse(entry.gx, entry.gy, entry.btn, false);
  }

  function down(gx, gy, btn = 0, pointerId = null) {
    if (!Number.isFinite(gx) || !Number.isFinite(gy)) return false;
    if (active) finish(active);
    const button = btn === 2 || btn === 1 ? 2 : 0;
    active = { pointerId, btn: button, gx, gy, downAt: now(), downFrame: frameNow(), releaseTimer: null };
    if (emitMouse) emitMouse(gx, gy, button, true);
    return true;
  }

  function move(gx, gy, pointerId = null) {
    if (!Number.isFinite(gx) || !Number.isFinite(gy)) return false;
    if (active && (pointerId === null || active.pointerId === pointerId)) {
      active.gx = gx;
      active.gy = gy;
      if (emitMouse) emitMouse(gx, gy);
      return true;
    }
    if (pointerId === null && emitMouse) {
      emitMouse(gx, gy);
      return true;
    }
    return false;
  }

  function up(gx, gy, pointerId = null) {
    if (!active || active.releaseTimer !== null) return false;
    if (pointerId !== null && active.pointerId !== pointerId) return false;
    if (Number.isFinite(gx)) active.gx = gx;
    if (Number.isFinite(gy)) active.gy = gy;
    const entry = active;
    entry.pointerId = null;
    const settle = () => {
      if (active !== entry) return;
      const elapsed = Math.max(0, now() - entry.downAt);
      const remainingMs = minHoldMs - elapsed;
      if (remainingMs > 0) {
        entry.releaseTimer = schedule(() => { entry.releaseTimer = null; settle(); }, remainingMs);
        return;
      }
      const curFrame = frameNow();
      if (entry.downFrame !== null && curFrame !== null && minHoldFrames > 0
        && curFrame - entry.downFrame < minHoldFrames && elapsed < maxHoldMs) {
        const wait = Math.min(32, Math.max(1, maxHoldMs - elapsed));
        entry.releaseTimer = schedule(() => { entry.releaseTimer = null; settle(); }, wait);
        return;
      }
      finish(entry);
    };
    settle();
    return true;
  }

  function tap(gx, gy, btn = 0) {
    if (!down(gx, gy, btn, null)) return false;
    return up(gx, gy, null);
  }

  function cancelActive(pointerId = null) {
    if (!active) return;
    if (pointerId !== null && active.pointerId !== pointerId) return;
    finish(active);
  }

  return {
    down,
    move,
    up,
    tap,
    cancel: cancelActive,
    isDown: () => !!active,
    state: () => (active ? { btn: active.btn, gx: active.gx, gy: active.gy, pendingRelease: active.releaseTimer !== null } : null),
  };
}

// Compute HUD placement for the subtle KEYS button (and Mouse Mode pill beside
// it) in viewport CSS pixels so it sits cleanly beside the Pause mark.
export function computeKeysButtonLayout({ box, pauseBox, twinBox = null, inRun = true }) {
  if (!box || !box.w || !box.h) return null;
  const s = box.s || (box.w / 480);
  const h = Math.max(24, Math.min(34, Math.round(23 * s)));
  const w = Math.max(44, Math.min(60, Math.round(30 * s)));
  const gap = Math.max(4, Math.round(3 * s));
  let x, y;
  if (inRun && pauseBox) {
    const anchor = twinBox || pauseBox;
    const anchorLeft = box.x + anchor.x * s;
    x = Math.max(4, Math.round(anchorLeft - w - gap));
    y = Math.max(4, Math.round(box.y + (anchor.y + 1) * s));
  } else {
    // Menu screens: top-right of stage, clear of MENU.MODS (gx 270..415) and MENU.CHARACTER top-right (gy >= 30)
    x = Math.max(4, Math.round(box.x + box.w - w - gap));
    y = Math.max(4, Math.round(box.y + 4 * s));
  }
  return { x, y, w, h };
}

export function createTouchKeyboard({
  container,
  emitKey,
  emitMouse = null,
  readFrame = null,
  onGesture = null,
  onChange = null,
  storage = typeof localStorage !== 'undefined' ? localStorage : null,
  now = () => performance.now(),
  setTimeout: schedule = (fn, ms) => globalThis.setTimeout(fn, ms),
  clearTimeout: cancel = (id) => globalThis.clearTimeout(id),
} = {}) {
  let open = false;
  let tab = 'mods';       // 'mods' | 'qwerty'
  let mouseMode = false;
  let mouseButton = 0;    // 0 = LMB, 2 = RMB
  let pinEditMode = false;
  let pinnedKeys = readPinnedKeys(storage);
  let layoutKey = '';
  let destroyed = false;

  const listeners = [];
  const listen = (target, type, handler, opts) => {
    target.addEventListener(type, handler, opts);
    listeners.push(() => target.removeEventListener(type, handler, opts));
  };
  const keyButtons = []; // { el, key, modsTab }
  const gesture = () => { if (onGesture) onGesture(); };
  const changed = () => { if (onChange) onChange(); };

  const keyCtrl = createKeyController({
    emit: emitKey,
    readFrame,
    now,
    setTimeout: schedule,
    clearTimeout: cancel,
    onStateChange: syncKeyVisuals,
  });
  const mouseCtrl = createMouseController({
    emitMouse,
    readFrame,
    now,
    setTimeout: schedule,
    clearTimeout: cancel,
  });

  function mk(tag, cls, text = '') {
    const el = document.createElement(tag);
    if (cls) el.className = cls;
    if (text) el.textContent = text;
    if (tag === 'button') {
      el.setAttribute('type', 'button');
      el.setAttribute('tabindex', '-1');
    }
    return el;
  }

  function bindAction(btn, handler) {
    listen(btn, 'pointerdown', (ev) => {
      if (typeof ev.button === 'number' && ev.button !== 0) return;
      ev.preventDefault();
      ev.stopPropagation();
      gesture();
      handler(ev);
    });
    listen(btn, 'click', (ev) => {
      ev.preventDefault();
      ev.stopPropagation();
    });
  }

  function bindKeyButton(btn, key, modsTab, bucket = listeners) {
    btn.dataset.kbdKey = key;
    if (modsTab) btn.dataset.kbdMods = '1';
    const meta = KEY_META[key];
    if (meta && meta.wide) btn.style.flex = `${meta.wide} 1 0px`;
    const add = (type, fn) => {
      btn.addEventListener(type, fn);
      bucket.push(() => btn.removeEventListener(type, fn));
    };
    add('pointerdown', (ev) => {
      if (typeof ev.button === 'number' && ev.button !== 0) return;
      ev.preventDefault();
      ev.stopPropagation();
      gesture();
      if (pinEditMode && !MODIFIER_KEYS.has(key)) {
        togglePinnedKey(key);
        return;
      }
      try { if (typeof btn.setPointerCapture === 'function') btn.setPointerCapture(ev.pointerId); } catch { /* synthetic */ }
      keyCtrl.press(key, {
        pointerId: ev.pointerId,
        minHoldMs: modsTab ? MIN_HOTKEY_HOLD_MS : MIN_TYPE_HOLD_MS,
        minHoldFrames: modsTab ? MIN_HOTKEY_HOLD_FRAMES : MIN_TYPE_HOLD_FRAMES,
      });
    });
    const finish = (ev) => {
      ev.preventDefault();
      ev.stopPropagation();
      try {
        if (typeof btn.hasPointerCapture === 'function' && btn.hasPointerCapture(ev.pointerId)) {
          btn.releasePointerCapture(ev.pointerId);
        }
      } catch { /* synthetic */ }
      keyCtrl.release(key, ev.pointerId);
    };
    add('pointerup', finish);
    add('pointercancel', finish);
    add('lostpointercapture', finish);
    add('click', (ev) => { ev.preventDefault(); ev.stopPropagation(); });
    keyButtons.push({ el: btn, key, modsTab });
  }

  // ---- 1. Subtle KEYS HUD button ----
  const toggleBtn = mk('button', 'touch-kbd-ui touch-kbd-toggle', 'KEYS');
  toggleBtn.dataset.touchKbd = 'toggle';
  toggleBtn.setAttribute('aria-label', 'Mod hotkeys and touch keyboard');
  toggleBtn.hidden = true;
  bindAction(toggleBtn, () => setOpen(!open));

  // ---- 2. Floating Mouse Mode pill (always visible while Mouse Mode is ON) ----
  const mousePill = mk('div', 'touch-kbd-ui touch-kbd-mouse-pill');
  mousePill.dataset.touchKbd = 'mouse-pill';
  mousePill.hidden = true;
  const pillTag = mk('span', 'touch-kbd-pill-label', 'MOUSE');
  const pillLmb = mk('button', 'touch-kbd-pill-btn', 'LMB');
  pillLmb.dataset.kbdMouseBtn = '0';
  pillLmb.setAttribute('aria-label', 'Left mouse button');
  const pillRmb = mk('button', 'touch-kbd-pill-btn', 'RMB');
  pillRmb.dataset.kbdMouseBtn = '2';
  pillRmb.setAttribute('aria-label', 'Right mouse button');
  const pillExit = mk('button', 'touch-kbd-pill-btn touch-kbd-pill-exit', '×');
  pillExit.dataset.kbdMouseExit = '1';
  pillExit.setAttribute('aria-label', 'Exit mouse mode');
  mousePill.append(pillTag, pillLmb, pillRmb, pillExit);
  bindAction(pillLmb, () => setMouseButton(0));
  bindAction(pillRmb, () => setMouseButton(2));
  bindAction(pillExit, () => setMouseMode(false));

  // ---- 3. Collapsible Isaac-parchment keyboard drawer ----
  const drawer = mk('section', 'touch-kbd-ui touch-kbd-drawer');
  drawer.dataset.touchKbd = 'drawer';
  drawer.setAttribute('aria-label', 'Touch keyboard');
  drawer.hidden = true;
  listen(drawer, 'pointerdown', (ev) => { ev.stopPropagation(); });
  listen(drawer, 'pointermove', (ev) => { ev.stopPropagation(); });
  listen(drawer, 'pointerup', (ev) => { ev.stopPropagation(); });

  const header = mk('div', 'touch-kbd-header');
  const tabGroup = mk('div', 'touch-kbd-group');
  const modsTabBtn = mk('button', 'touch-kbd-tab', 'MODS');
  modsTabBtn.dataset.kbdTab = 'mods';
  const qwertyTabBtn = mk('button', 'touch-kbd-tab', 'QWERTY');
  qwertyTabBtn.dataset.kbdTab = 'qwerty';
  tabGroup.append(modsTabBtn, qwertyTabBtn);

  const actionGroup = mk('div', 'touch-kbd-group');
  const mouseBtn = mk('button', 'touch-kbd-action', 'MOUSE');
  mouseBtn.dataset.kbdMouse = '1';
  mouseBtn.setAttribute('aria-label', 'Toggle mouse mode');
  const hdrLmb = mk('button', 'touch-kbd-action touch-kbd-subbtn', 'LMB');
  hdrLmb.dataset.kbdHdrMouseBtn = '0';
  const hdrRmb = mk('button', 'touch-kbd-action touch-kbd-subbtn', 'RMB');
  hdrRmb.dataset.kbdHdrMouseBtn = '2';
  const pinBtn = mk('button', 'touch-kbd-action', '★ PIN');
  pinBtn.dataset.kbdPinMode = '1';
  pinBtn.setAttribute('aria-label', 'Customize pinned keys');
  const closeBtn = mk('button', 'touch-kbd-action touch-kbd-close', '✕');
  closeBtn.dataset.kbdClose = '1';
  closeBtn.setAttribute('aria-label', 'Close keyboard');
  actionGroup.append(mouseBtn, hdrLmb, hdrRmb, pinBtn, closeBtn);
  header.append(tabGroup, actionGroup);

  bindAction(modsTabBtn, () => setTab('mods'));
  bindAction(qwertyTabBtn, () => setTab('qwerty'));
  bindAction(mouseBtn, () => {
    const next = !mouseMode;
    setMouseMode(next);
    // Turning Mouse Mode ON from the drawer collapses the drawer so the whole
    // canvas (e.g. Da Rules MY RULES!) is uncovered while the top LMB/RMB pill stays up.
    if (next) setOpen(false);
  });
  bindAction(hdrLmb, () => { setMouseButton(0); if (!mouseMode) setMouseMode(true); });
  bindAction(hdrRmb, () => { setMouseButton(2); if (!mouseMode) setMouseMode(true); });
  bindAction(pinBtn, () => { pinEditMode = !pinEditMode; syncDrawerUi(); });
  bindAction(closeBtn, () => setOpen(false));

  const pinBanner = mk('div', 'touch-kbd-pin-banner', 'Tap any key to pin or unpin it (saved automatically)');
  pinBanner.hidden = true;

  // MODS tab panel
  const modsPanel = mk('div', 'touch-kbd-panel');
  modsPanel.dataset.kbdPanel = 'mods';
  const pinnedRow = mk('div', 'touch-kbd-row touch-kbd-pinned-row');
  pinnedRow.hidden = true;
  modsPanel.append(pinnedRow);
  const pinnedEntries = []; // cleaned up when pinned strip rebuilds

  for (const rowKeys of MOD_ROWS) {
    const row = mk('div', 'touch-kbd-row');
    for (const key of rowKeys) {
      const btn = mk('button', 'touch-kbd-key', keyLabel(key, { mods: true }));
      bindKeyButton(btn, key, true);
      row.append(btn);
    }
    modsPanel.append(row);
  }

  // QWERTY tab panel
  const qwertyPanel = mk('div', 'touch-kbd-panel');
  qwertyPanel.dataset.kbdPanel = 'qwerty';
  qwertyPanel.hidden = true;
  for (const rowKeys of QWERTY_ROWS) {
    const row = mk('div', 'touch-kbd-row');
    for (const key of rowKeys) {
      const btn = mk('button', 'touch-kbd-key', keyLabel(key, { shifted: false, mods: false }));
      if (MODIFIER_KEYS.has(key)) btn.classList.add('is-mod');
      bindKeyButton(btn, key, false);
      row.append(btn);
    }
    qwertyPanel.append(row);
  }

  drawer.append(header, pinBanner, modsPanel, qwertyPanel);
  if (container) container.append(toggleBtn, mousePill, drawer);

  function rebuildPinnedRow() {
    for (const entry of pinnedEntries) {
      for (const off of entry.offs) off();
      const idx = keyButtons.indexOf(entry.ref);
      if (idx >= 0) keyButtons.splice(idx, 1);
      if (entry.el && typeof entry.el.remove === 'function') entry.el.remove();
    }
    pinnedEntries.length = 0;
    pinnedRow.hidden = pinnedKeys.length === 0;
    if (!pinnedKeys.length) return;
    for (const key of pinnedKeys) {
      const btn = mk('button', 'touch-kbd-key is-pinned-chip', keyLabel(key, { mods: true }));
      btn.dataset.kbdPinned = '1';
      const offs = [];
      bindKeyButton(btn, key, true, offs);
      const ref = keyButtons[keyButtons.length - 1];
      pinnedEntries.push({ el: btn, ref, offs });
      pinnedRow.append(btn);
    }
  }

  function syncKeyVisuals() {
    const shifted = keyCtrl.isShifted();
    const pinnedSet = new Set(pinnedKeys);
    for (const entry of keyButtons) {
      const { el, key, modsTab } = entry;
      const isMod = MODIFIER_KEYS.has(key);
      const active = isMod ? keyCtrl.isModifierActive(key) : keyCtrl.isDown(key);
      el.classList.toggle('is-down', active);
      el.classList.toggle('is-pinned', !isMod && pinnedSet.has(key));
      if (!modsTab && !isMod) {
        const lbl = keyLabel(key, { shifted, mods: false });
        if (el.textContent !== lbl) el.textContent = lbl;
      }
    }
  }

  function syncDrawerUi() {
    drawer.hidden = !open;
    toggleBtn.classList.toggle('is-active', open);
    toggleBtn.classList.toggle('is-mouse', mouseMode);
    modsTabBtn.classList.toggle('is-active', tab === 'mods');
    qwertyTabBtn.classList.toggle('is-active', tab === 'qwerty');
    modsPanel.hidden = tab !== 'mods';
    qwertyPanel.hidden = tab !== 'qwerty';
    mouseBtn.classList.toggle('is-active', mouseMode);
    hdrLmb.hidden = !mouseMode;
    hdrRmb.hidden = !mouseMode;
    hdrLmb.classList.toggle('is-active', mouseMode && mouseButton === 0);
    hdrRmb.classList.toggle('is-active', mouseMode && mouseButton === 2);
    pillLmb.classList.toggle('is-active', mouseButton === 0);
    pillRmb.classList.toggle('is-active', mouseButton === 2);
    pinBtn.classList.toggle('is-active', pinEditMode);
    pinBanner.hidden = !pinEditMode;
    drawer.classList.toggle('is-pin-edit', pinEditMode);
    syncKeyVisuals();
  }

  function setOpen(next) {
    const val = !!next;
    if (val === open) return open;
    open = val;
    if (!open) pinEditMode = false;
    syncDrawerUi();
    changed();
    return open;
  }

  function setTab(next) {
    const val = next === 'qwerty' ? 'qwerty' : 'mods';
    if (val === tab) return tab;
    tab = val;
    syncDrawerUi();
    return tab;
  }

  function setMouseMode(next) {
    const val = !!next;
    if (val === mouseMode) return mouseMode;
    mouseMode = val;
    if (!mouseMode) mouseCtrl.cancel();
    layoutKey = '';
    syncDrawerUi();
    changed();
    return mouseMode;
  }

  function setMouseButton(btn) {
    const val = btn === 2 || btn === 1 ? 2 : 0;
    if (val === mouseButton) return mouseButton;
    mouseButton = val;
    syncDrawerUi();
    changed();
    return mouseButton;
  }

  function setPinnedKeys(keys) {
    pinnedKeys = writePinnedKeys(keys, storage);
    rebuildPinnedRow();
    syncKeyVisuals();
    return pinnedKeys.slice();
  }

  function togglePinnedKey(rawKey) {
    const key = String(rawKey || '').toLowerCase();
    if (!isKnownKey(key) || MODIFIER_KEYS.has(key)) return pinnedKeys.slice();
    const next = pinnedKeys.includes(key)
      ? pinnedKeys.filter((k) => k !== key)
      : [...pinnedKeys, key];
    return setPinnedKeys(next);
  }

  function syncLayout({ visible, box, pauseBox, twinBox = null, inRun = true }) {
    const pos = visible ? computeKeysButtonLayout({ box, pauseBox, twinBox, inRun }) : null;
    const showPill = !!pos && mouseMode;
    const key = pos
      ? `${pos.x}:${pos.y}:${pos.w}:${pos.h}:${showPill ? 1 : 0}:${open ? 1 : 0}`
      : `off:${open ? 1 : 0}:${mouseMode ? 1 : 0}`;
    if (key === layoutKey) return;
    layoutKey = key;
    if (!pos) {
      toggleBtn.hidden = true;
      mousePill.hidden = true;
      if (open) { open = false; pinEditMode = false; drawer.hidden = true; }
      return;
    }
    toggleBtn.hidden = false;
    Object.assign(toggleBtn.style, {
      left: `${pos.x}px`,
      top: `${pos.y}px`,
      minWidth: `${pos.w}px`,
      height: `${pos.h}px`,
    });
    mousePill.hidden = !showPill;
    if (showPill) {
      const pillRight = Math.max(8, pos.x - 6);
      Object.assign(mousePill.style, {
        top: `${pos.y}px`,
        right: `${Math.max(4, Math.round((typeof innerWidth === 'number' ? innerWidth : 960) - pillRight))}px`,
        height: `${pos.h}px`,
      });
    }
  }

  function ownsTarget(target) {
    if (!target) return false;
    if (target === toggleBtn || target === mousePill || target === drawer) return true;
    if (typeof toggleBtn.contains === 'function' && toggleBtn.contains(target)) return true;
    if (typeof mousePill.contains === 'function' && mousePill.contains(target)) return true;
    if (typeof drawer.contains === 'function' && drawer.contains(target)) return true;
    return false;
  }

  function reset() {
    keyCtrl.releaseAll();
    mouseCtrl.cancel();
  }

  function destroy() {
    if (destroyed) return;
    destroyed = true;
    reset();
    for (const entry of pinnedEntries) { for (const off of entry.offs) off(); }
    for (const remove of listeners) remove();
    listeners.length = 0;
    keyButtons.length = 0;
    pinnedEntries.length = 0;
    if (typeof toggleBtn.remove === 'function') toggleBtn.remove();
    if (typeof mousePill.remove === 'function') mousePill.remove();
    if (typeof drawer.remove === 'function') drawer.remove();
  }

  rebuildPinnedRow();
  syncDrawerUi();

  return {
    isOpen: () => open,
    open: () => setOpen(true),
    close: () => setOpen(false),
    toggle: () => setOpen(!open),
    getTab: () => tab,
    setTab,
    isMouseMode: () => mouseMode,
    setMouseMode,
    toggleMouseMode: () => setMouseMode(!mouseMode),
    getMouseButton: () => mouseButton,
    setMouseButton,
    getPinnedKeys: () => pinnedKeys.slice(),
    setPinnedKeys,
    togglePinnedKey,
    pressKey: (k, opts) => keyCtrl.press(k, opts),
    releaseKey: (k, pointerId) => keyCtrl.release(k, pointerId),
    tapKey: (k, minHoldMs) => keyCtrl.tap(k, minHoldMs),
    mouse: mouseCtrl,
    syncLayout,
    ownsTarget,
    reset,
    destroy,
    state: () => ({
      open,
      tab,
      mouseMode,
      mouseButton,
      pinEditMode,
      pinnedKeys: pinnedKeys.slice(),
      latchedModifiers: keyCtrl.latchedModifiers(),
      activeKeys: keyCtrl.activeKeys(),
      mouseDown: mouseCtrl.isDown(),
    }),
  };
}
