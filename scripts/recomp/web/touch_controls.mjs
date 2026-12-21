// touch_controls.mjs -- the phone's way into the game, with nothing on screen
// that the game does not already show.
//
//   - Sticks: the left half moves in eight directions, the right half fires in
//     the game's four, each holding steady (touch_input.mjs
//     createStickDirection). Three modes: floating (base follows a thumb past
//     its rim; fire relands near its previous spot), locked (fixed home rings
//     with zero drift, issue #29), and adaptive (snaps to the exact initial
//     touch coordinate, stays anchored with zero drift while dragging, and
//     resets on lift so the next tap spawns wherever comfortable, issue #55).
//     In landscape floating/adaptive sticks fade when the thumb lifts; in
//     portrait dimmed rings rest in the deck under the picture.
//   - The game's own HUD is the button set: tap the minimap for the big map
//     (hold to peek), the paper pause mark beside it pauses, the trinket and
//     pocket corners swap or use on a tap and drop on a hold. Under the room,
//     the mobile item bar, evenly spaced: the active item with its charge, the
//     pocket item and the bomb with its count, drawn with the game's own art
//     (page_assets.py build_hud). Tap to use; a small second item swaps.
//   - Menus are tapped: rows, files, characters, the game's BACK/SELECT papers.
//     Rows closer together than a thumb are chosen by the first tap and
//     confirmed by a second on the chosen row; a tap between rows does nothing.
//     The game's BACK sticker sits in a corner of the menus that have no back
//     paper of their own; a swipe steps the cursor, two fingers go back, so
//     does Android's back. Upright, a pad under the picture steps the cursor
//     and a tap on it confirms.
//   - A cutscene is skipped by a tap.
//   - The game's rumble (Options > RUMBLE) drives navigator.vibrate.
//
// Every action is one of the game's keyboard keys, paced on native frames by
// touch_input.mjs. Guest state comes from touch_game.mjs, read-only.
import { createTouchInput, twinAction, createStickDirection } from './touch_input.mjs';
import { createTouchKeyboard } from './touch_keyboard.mjs';
import { parseBmfont } from './menu_overlay.mjs';
import {
  GAME_W, GAME_H, MENU, POCKET_ACTIVE, POCKET_PILL, PLAYER_JACOB, PLAYER_ESAU, PLAYER_FORGOTTEN, PLAYER_SOUL,
  readOptions, readRun, readMenu, readPause, createHapticDetector, hapticPattern,
} from './touch_game.mjs';

export const LOCK_STICKS_KEY = 'isaac-touch-lock-sticks';
export const STICK_MODES = Object.freeze(['floating', 'locked', 'adaptive']);
const STICK_RADIUS = 52;        // css px from the base to a full push
const TAP_SLOP = 14;            // css px a tap may wander before it is a drag
const HOLD_MS = 450;            // a press this long is a hold (drop, map peek)
const SWIPE_STEP = 34;          // css px of swipe per menu step
const FINGER = 40;              // css px: rows closer than this are chosen, then confirmed
const RELAND_MS = 1200;         // a stick lifted this recently is picked back up near its base
const PAD_REPEAT = [380, 130];  // ms before a held pad direction repeats, then between repeats

export function normalizeStickMode(value) {
  if (value === true) return 'locked';
  if (value === false) return 'floating';
  if (typeof value !== 'string') return null;
  const v = value.trim().toLowerCase();
  if (v === '1' || v === 'locked' || v === 'on') return 'locked';
  if (v === '0' || v === 'floating' || v === 'off') return 'floating';
  if (v === '2' || v === 'adaptive') return 'adaptive';
  return null;
}

export function nextStickMode(mode) {
  const cur = normalizeStickMode(mode) || 'floating';
  return STICK_MODES[(STICK_MODES.indexOf(cur) + 1) % STICK_MODES.length];
}

export function sticksTagLines(mode) {
  switch (normalizeStickMode(mode) || 'floating') {
    case 'locked': return ['STICKS: LOCKED', 'TAP FOR ADAPTIVE'];
    case 'adaptive': return ['STICKS: ADAPTIVE', 'TAP FOR FLOATING'];
    default: return ['STICKS: FLOATING', 'TAP FOR LOCKED'];
  }
}

// Persisted preference for touch joystick mode: floating | locked | adaptive (issues #29, #55).
export function readStickModePref(search = '', storage = null) {
  try {
    const qs = new URLSearchParams(search || '');
    const fromMode = normalizeStickMode(qs.get('stickmode'));
    if (fromMode) return fromMode;
    const fromLock = normalizeStickMode(qs.get('locksticks'));
    if (fromLock) return fromLock;
  } catch { /* bad query */ }
  try {
    const stored = storage && storage.getItem(LOCK_STICKS_KEY);
    return normalizeStickMode(stored) || 'floating';
  } catch { return 'floating'; }
}

// Backwards-compatible helper (issue #29): true only in fixed-position locked mode.
export function readLockedPref(search = '', storage = null) {
  return readStickModePref(search, storage) === 'locked';
}

// Resting / locked centre of the move or fire stick in viewport css px.
export function computeStickHome(side, {
  width, height, stageBottom, barBottom = stageBottom, radius = STICK_RADIUS,
  insetLeft = 0, insetRight = 0, insetBottom = 0,
}) {
  const portrait = height > width;
  if (portrait) {
    const deckTop = stageBottom, deckH = height - deckTop;
    const below = Math.max(deckTop, barBottom);
    const maxY = Math.max(radius + 8, height - insetBottom - radius - 36);
    const y = Math.min(maxY, Math.max(below + radius + 40, deckTop + deckH * 0.64));
    return {
      x: width * (side === 'move' ? 0.27 : 0.73),
      y: Math.max(radius + 8, Math.min(Math.max(radius + 8, height - insetBottom - radius - 8), y)),
    };
  }
  const edgeX = Math.max(radius + 28, Math.min(width * 0.14, 150));
  const x = side === 'move'
    ? Math.max(insetLeft + radius + 16, edgeX)
    : Math.min(width - insetRight - radius - 16, width - edgeX);
  const maxY = Math.max(radius + 12, height - insetBottom - radius - 34);
  const y = Math.min(maxY, Math.max(radius + 44, height * 0.68));
  return {
    x,
    y: Math.max(radius + 12, Math.min(Math.max(radius + 12, height - insetBottom - radius - 12), y)),
  };
}

// Which stick a new touch claims. Locked and adaptive modes keep each half strictly bound
// to its own stick so a second touch on the left never steals the right shooting stick.
export function pickStick({ cx, width, locked, mode, moveBusy, fireBusy }) {
  const strict = mode !== undefined ? mode !== 'floating' : !!locked;
  const preferred = cx < width / 2 ? 'move' : 'fire';
  if (strict) return preferred === 'move' ? (moveBusy ? null : 'move') : (fireBusy ? null : 'fire');
  if (preferred === 'move') return !moveBusy ? 'move' : (!fireBusy ? 'fire' : null);
  return !fireBusy ? 'fire' : (!moveBusy ? 'move' : null);
}

// Compute the updated base and knob vector for a thumb at (cx, cy). In locked and adaptive
// modes the base never moves (zero thumb drift); in floating mode a thumb past the rim pulls
// the base behind it within `bounds`.
export function stepStick({ bx, by, cx, cy, radius = STICK_RADIUS, locked = false, mode, bounds = null }) {
  const anchored = mode !== undefined ? mode !== 'floating' : !!locked;
  let nbx = bx, nby = by;
  let dx = cx - nbx, dy = cy - nby;
  let length = Math.hypot(dx, dy);
  if (!anchored && length > radius) {
    const pull = (length - radius) / length;
    nbx += dx * pull;
    nby += dy * pull;
    if (bounds) {
      nbx = Math.max(bounds.x0, Math.min(bounds.x1, nbx));
      nby = Math.max(bounds.y0, Math.min(bounds.y1, nby));
    }
    dx = cx - nbx;
    dy = cy - nby;
    length = Math.hypot(dx, dy);
  }
  if (length > radius) { dx *= radius / length; dy *= radius / length; }
  return { bx: nbx, by: nby, dx, dy, nx: dx / radius, ny: dy / radius };
}

// When the mobile stick-mode tag is shown: on Pause mid-run or on Main Menu Options.
export const sticksTagShown = ({ enabled, ready, modalOpen, running, paused, screen, still }) =>
  !!enabled && !!ready && !modalOpen && ((!!running && !!paused) || (!running && screen === MENU.OPTIONS && !!still));

// ---- where the game draws its HUD (480x270 game px) ------------------------
// Measured on this build at Options > HUD OFFSET 1 (the page's default): the
// minimap at 400..452 x 14..50, the active item 28..56 x 14..44 with the
// Schoolbag's second item at 12..26, the trinket around 48..64 x 236..252 and
// the pocket items 418..462 x 226..258. Each corner moves in with the offset as
// the game's own HUD does; the boxes are generous, a thumb is not a cursor.
function hudLayout(offset) {
  const o = offset || 0;
  const right = GAME_W - 20 * o, top = 12 * o, left = 20 * o;
  const map = { x: right - 66, y: top, w: 66 + 20 * o, h: 56 };
  return {
    map,
    // the paper marks are drawn at half their sprite's size: 26x25 game px
    pause: { x: map.x - 29, y: top + 1, w: 26, h: 25 },
    twin: { x: map.x - 57, y: top + 1, w: 26, h: 25 },
    active: { x: Math.max(0, left - 12), y: top, w: 52, h: 40 },
    trinket: { x: left + 4, y: GAME_H - 16 * o - 44, w: 56, h: 44 + 16 * o },
    pocket: { x: GAME_W - 16 * o - 56, y: GAME_H - 6 * o - 50, w: 56 + 16 * o, h: 50 + 6 * o },
  };
}

const inside = (r, x, y, pad = 0) => !!r && x >= r.x - pad && x < r.x + r.w + pad && y >= r.y - pad && y < r.y + r.h + pad;

// What the touch layer is for this frame. A room or floor transition reads as
// "no run" for a few frames; a run that was being played stays 'game' through
// it, so thumbs held while walking through a door keep working on the far side.
export function touchMode(previous, { available, running, transit, paused, dead }) {
  if (!available) return 'off';
  if (paused || dead) return 'menu';
  if (running || (transit && previous === 'game')) return 'game';
  return 'menu';
}

// The bar, the pause mark and the sticks are for a room being played: not for
// a menu, and not for the game's own full-screen moments (a boss's VS card,
// the jump into a trapdoor, the nightmare between floors), which draw no HUD.
export const overlayShown = (mode, cinematic) => mode === 'game' && !cinematic;

// Serializable diagnostic key for a planned bar. The live loop compares the
// readRun snapshots directly, before allocating any plan or pressed set.
export const barDrawKey = (plan, pressed, scale, upright, mode, cinematic) => JSON.stringify([
  plan.items.map((i) => [i.kind, i.who, i.item && i.item.id, i.item && i.item.charge, i.item && i.item.kind,
    i.item?.max, i.item?.timed, i.item?.special, i.badge, i.x, i.y, i.w, i.h,
    i.player && i.player.bombs, i.player && i.player.goldenBomb, i.active && i.active.id]),
  [...pressed], scale, upright, mode, cinematic]);

// The menu screens that get the corner BACK sticker: every screen that has
// somewhere to go back to and no BACK paper of its own (the file screen draws
// one; the title has nowhere to go).
export const BACK_SCREENS = new Set([MENU.GAME, MENU.CHARACTER, MENU.EASTER_EGGS, MENU.CHALLENGES, MENU.STATS, MENU.OPTIONS, MENU.MODS, MENU.ONLINE]);
export const backShown = (mode, state, screen) => mode === 'menu' && !!state && !state.running && !state.cutscene
  && (state.menu === 'edit-file' || (typeof state.menu !== 'string' && BACK_SCREENS.has(screen)));

// Where a tap on Character Select (480x270 game px) lands (issue #49):
//   - top-left [E] Normal <-> Tainted swap (native gx 24..82, gy 26..80, padded clear of carousel)
//   - top-right [Tab] Seed Entry (native gx 330..466, gy 20..109)
//   - mid-right Difficulty list (NORMAL / HARD / GREED / GREEDIER)
//   - bottom-right [Q] Easter Eggs (native gx 368..444, gy 218..258; widens left to ~332 when xN active)
//   - bottom-left Back [Escape], centre Confirm, left/right carousel arrows.
export function characterMenuAction(gx, gy, seedEntry = false) {
  if (seedEntry) {
    return gx >= 140 && gx < 320 && gy < 140 ? { kind: 'keyboard' } : { kind: 'key', key: 'escape' };
  }
  if (gx >= 10 && gx < 110 && gy >= 10 && gy < 100) return { kind: 'key', key: 'e' };
  if (gx >= 340 && gx < 475 && gy >= 25 && gy < 108) return { kind: 'seed' };
  if (gx >= 350 && gx < 480 && gy >= 112 && gy < 208) {
    return { kind: 'difficulty', target: Math.max(0, Math.min(3, Math.round((gy - 136) / 21))) };
  }
  if (gx >= 330 && gx < 466 && gy >= 210 && gy < 268) return { kind: 'key', key: 'q' };
  if (gx < 120 && gy >= 205) return { kind: 'key', key: 'escape' };
  if (gx >= 205 && gx < 275 && gy >= 60 && gy < 175) return { kind: 'confirm' };
  if (gx >= 120 && gx < 205 && gy >= 40 && gy < 200) return { kind: 'key', key: 'left' };
  if (gx >= 275 && gx < 350 && gy >= 40 && gy < 200) return { kind: 'key', key: 'right' };
  return null;
}

// Nearest visible row on the Easter Eggs paper (MENU.EASTER_EGGS = 6) within reach.
export function easterEggsRowAt(rows, gy, reach = 12) {
  if (!Array.isArray(rows) || !rows.length) return null;
  let best = null, distance = Infinity;
  for (const row of rows) {
    if (!row || row.y < 36 || row.y > 256) continue;
    const d = Math.abs(gy - row.y);
    if (d < distance) { best = row; distance = d; }
  }
  return distance <= reach ? best : null;
}

// Corner BACK sticker placement: below the stage upright, top-left in landscape --
// except on Character Select, where top-left holds the [E] Tainted/Normal swap icon,
// so BACK sits in the empty bottom-left corner (matching File Select's native BACK).
export function computeBackRect({ sw, sh, box, innerWidth, portrait, screen }) {
  let w, x, y;
  if (portrait) {
    w = Math.max(60, Math.min(84, innerWidth * 0.18));
    x = 12;
    y = box.y + box.h + 12;
  } else {
    w = Math.max(52, (sw / 2) * box.s);
    x = box.x + 6 * box.s;
    const h = w * sh / sw;
    y = screen === MENU.CHARACTER ? box.y + box.h - h - 6 * box.s : box.y + 6 * box.s;
  }
  return { x: Math.round(x), y: Math.round(y), w: Math.round(w), h: Math.round(w * sh / sw) };
}

// The row a tap at gy is for: the nearest, if it is within reach.
export function nearestRow(rows, gy, reach) {
  let best = -1, distance = Infinity;
  rows.forEach((y, i) => { const d = Math.abs(gy - y); if (d < distance) { best = i; distance = d; } });
  return distance <= reach ? best : -1;
}

// Where a tap on a row leaves the cursor: rows a thumb can tell apart are
// confirmed at once; closer ones are chosen first, and confirmed by a tap on
// the row already chosen.
export const rowTapConfirms = (target, cursor, pitchCss) => target === cursor || pitchCss >= FINGER;

export function createTouchControls({ readState, readFrame, emit, emitMouse, emitKbd, onGesture, guest, assetsUrl, readAsset, onMenuTap, onMenuSwipe, textEntry, onLockChange, onStickModeChange, onEnableChange }) {
  const preference = new URLSearchParams(location.search).get('touch');
  if (preference === '0') {
    return {
      destroy() {},
      isEnabled: () => false,
      getStickMode: () => 'floating',
      setStickMode() { return 'floating'; },
      cycleStickMode() { return 'floating'; },
      isSticksLocked: () => false,
      setSticksLocked() { return false; },
      toggleSticksLocked() { return false; },
      stickState: () => null,
      isKeyboardOpen: () => false,
      openKeyboard() { return false; },
      closeKeyboard() { return false; },
      toggleKeyboard() { return false; },
      isMouseMode: () => false,
      setMouseMode() { return false; },
      getMouseButton: () => 0,
      setMouseButton() { return 0; },
      keyboardState: () => null,
    };
  }
  const coarse = window.matchMedia('(pointer: coarse)');
  const main = document.querySelector('main');
  const stage = document.getElementById('stage');
  const G = () => (guest ? guest() : null);
  const listeners = [];
  const listen = (target, event, handler, options) => {
    target.addEventListener(event, handler, options);
    listeners.push(() => target.removeEventListener(event, handler, options));
  };

  let stickMode = readStickModePref(location.search, typeof localStorage !== 'undefined' ? localStorage : null);
  const root = document.createElement('section');
  root.id = 'touch-controls';
  root.dataset.touchUi = '';
  root.setAttribute('aria-label', 'Touch controls');
  root.hidden = true;
  const syncStickModeClasses = () => {
    root.dataset.stickMode = stickMode;
    root.classList.toggle('is-locked', stickMode === 'locked');
    root.classList.toggle('is-adaptive', stickMode === 'adaptive');
  };
  syncStickModeClasses();
  root.innerHTML = `
    <div class="touch-stick" data-stick="move" aria-hidden="true"><span class="touch-stick-base"></span><span class="touch-stick-knob"></span></div>
    <div class="touch-stick" data-stick="fire" aria-hidden="true"><span class="touch-stick-base"></span><span class="touch-stick-knob"></span></div>
    <div class="touch-stick touch-pad" aria-hidden="true"><span class="touch-stick-base"></span><span class="touch-stick-knob"></span></div>
    <canvas class="touch-bar" aria-hidden="true"></canvas>
    <canvas class="touch-back" aria-hidden="true" hidden></canvas>
    <input class="touch-keys" type="text" inputmode="text" enterkeyhint="done" autocomplete="off" autocapitalize="characters"
      autocorrect="off" spellcheck="false" aria-label="Seed" tabindex="-1">`;
  main.append(root);
  const hud = document.createElement('canvas');
  hud.className = 'touch-hud';
  hud.width = GAME_W * 2; hud.height = GAME_H * 2;
  hud.setAttribute('aria-hidden', 'true');
  stage.append(hud);
  const hudCtx = hud.getContext('2d');
  hudCtx.imageSmoothingEnabled = false;
  const bar = root.querySelector('.touch-bar');
  const barCtx = bar.getContext('2d');
  const keysInput = root.querySelector('.touch-keys');
  const backEl = root.querySelector('.touch-back');
  const backCtx = backEl.getContext('2d');
  const padEl = root.querySelector('.touch-pad');
  const pad = { el: padEl, knob: padEl.querySelector('.touch-stick-knob'), x: 0, y: 0, pointer: null, dir: null, next: 0, moved: false };
  const sticks = Object.fromEntries([...root.querySelectorAll('.touch-stick[data-stick]')].map((el) => [el.dataset.stick, {
    el, knob: el.querySelector('.touch-stick-knob'), pointer: null, bx: 0, by: 0, x: 0, y: 0, last: null,
    dir: createStickDirection({ shooting: el.dataset.stick === 'fire' }),
  }]));

  let state = readState();
  let enabled = preference === '1' || coarse.matches;
  let available = false, blurred = false, destroyed = false, raf = null, timer = null, lastTick = 0;
  let lastFrame = -1, touchDirty = true, lastHidden = false, lastBlurred = false, lastUnavailPoll = -Infinity;
  let lastRootHidden = true, lastCinematic = false, lastDocTouch = null, lastDocReady = null;
  let cachedBox = null, cachedInsets = null, stageObserver = null;
  let hudBoxOffset = NaN;
  let lastKbdVisible = null, lastKbdInRun = null, lastKbdBox = null, lastKbdPauseX = NaN, lastKbdPauseY = NaN, lastKbdTwinX = NaN, lastKbdTwinY = NaN;
  let lastPageMode = '', lastPageScreen = -999, lastPagePause = '', lastPageDead = false;
  const markDirty = () => { touchDirty = true; };
  const invalidateLayout = () => { cachedBox = null; cachedInsets = null; lastKbdVisible = null; touchDirty = true; };
  let mode = 'off';                 // off | game | menu
  let run = null, menu = { screen: -1 }, options = null, hudBox = hudLayout(0);
  let mapLatched = false, lastViewY = NaN, viewSettled = false;
  let fullscreenPending = false, backArmed = false;
  let nav = null;                   // a menu cursor walk in progress
  let shownAt = 0, page = '';       // the frame the current menu or paper came up, and which
  const pointers = new Map();
  const haptics = createHapticDetector();
  const input = createTouchInput({ readFrame: () => state.frame, emit });
  const gesture = () => { if (onGesture) onGesture(); };
  const vibrate = (ms) => { if (ms > 0 && options && options.rumble && navigator.vibrate) { try { navigator.vibrate(ms); } catch { /* not allowed yet */ } } };
  const sendMouse = (gx, gy, btn, down) => {
    if (typeof emitMouse === 'function') emitMouse(gx, gy, btn, down);
    else if (typeof window !== 'undefined' && typeof window.isaacInjectMouse === 'function') window.isaacInjectMouse(gx, gy, btn, down);
  };
  const sendKbdKey = (name, down) => {
    if (typeof emitKbd === 'function') emitKbd(name, down);
    else if (typeof window !== 'undefined' && typeof window.isaacInjectKey === 'function') window.isaacInjectKey(name, down, 'touch-kbd');
    else if (typeof emit === 'function') emit(name, down);
  };
  const keyboard = createTouchKeyboard({
    container: root,
    emitKey: sendKbdKey,
    emitMouse: sendMouse,
    readFrame: () => (typeof readFrame === 'function' ? readFrame()
      : (typeof window !== 'undefined' && typeof window.isaacFrame === 'number' ? window.isaacFrame : state.frame)),
    onGesture: gesture,
    onChange: () => {
      root.classList.toggle('is-mouse-mode', keyboard.isMouseMode());
      root.classList.toggle('is-kbd-open', keyboard.isOpen());
      if (keyboard.isMouseMode()) {
        for (const stick of Object.values(sticks)) {
          if (stick.pointer !== null) releaseStick(stick);
          else restStick(stick);
        }
      } else {
        restSticks();
      }
      markDirty();
    },
  });

  // ---- art ------------------------------------------------------------------
  const art = { ready: false, hud: null, img: {}, font: null };
  let artStarted = false;
  function ensureArt() {
    if (artStarted) return;
    artStarted = true;
    (async () => {
      const fetchBytes = async (name) => {
        if (readAsset) { const bytes = await readAsset(name); if (!bytes) throw new Error(`${name}: not in the payload`); return bytes; }
        const res = await fetch(`${assetsUrl}/${name}`);
        if (!res.ok) throw new Error(`${name}: HTTP ${res.status}`);
        return new Uint8Array(await res.arrayBuffer());
      };
      const image = async (name) => {
        const blob = new Blob([await fetchBytes(name)], { type: 'image/png' });
        if (typeof createImageBitmap === 'function') return createImageBitmap(blob);
        const url = URL.createObjectURL(blob);
        const img = new Image();
        try {
          await new Promise((res, rej) => { img.onload = res; img.onerror = rej; img.src = url; });
        } finally {
          URL.revokeObjectURL(url);
        }
        return img;
      };
      try {
        const spec = JSON.parse(new TextDecoder().decode(await fetchBytes('hud.json')));
        const names = { actives: spec.actives.sheet, pocket: spec.pocket.sheet, bombs: spec.bombs.sheet, marks: spec.marks.sheet, chargebar: spec.chargebar.sheet, font: spec.font.png,
          ...(spec.pocket.fronts ? { fronts: spec.pocket.fronts.sheet } : {}) };
        for (const [key, name] of Object.entries(names)) art.img[key] = await image(name);
        const fnt = await fetchBytes(spec.font.fnt);
        art.font = parseBmfont(fnt.buffer.slice(fnt.byteOffset, fnt.byteOffset + fnt.byteLength));
        art.hud = spec;
        art.ready = true;
        barDirty = true;
        markDirty();
      } catch (error) { console.warn(`[touch] item bar art unavailable: ${error.message || error}`); }
    })();
  }

  // ---- geometry ---------------------------------------------------------------
  const portrait = () => innerHeight > innerWidth;
  function stageBox() {
    if (cachedBox) return cachedBox;
    const r = stage.getBoundingClientRect();
    const box = { x: r.left, y: r.top, w: r.width, h: r.height, s: r.width / GAME_W };
    if (r.width > 0 && r.height > 0) cachedBox = box;
    return box;
  }
  const toGame = (box, cx, cy) => [(cx - box.x) / box.s, (cy - box.y) / box.s];

  // ---- the item bar -------------------------------------------------------------
  // Laid out in game px; drawn 4x into the canvas, shown at the stage's own
  // scale in landscape (it sits on the room's bottom wall, as on the mobile
  // Rebirth) and larger in the portrait deck under the picture. Every item gets
  // the same slot, so the bar is evenly spaced whatever is in it; a second item
  // (Schoolbag, a second pocket slot) is a small badge on its slot's corner.
  let barItems = [], barDirty = true, barScale = 1, barRect = null;
  let barPlan = null, barMain = null, barTwin = null, barMode, barCinematic, barWidth, barHeight, drawnScale;
  const isEsau = (p) => p.type === PLAYER_ESAU;
  const BAR_K = 4, SLOT = 44, SLOT_H = 36, BADGE = 16;

  function players() {
    if (!run || !run.players.length) return [];
    const main = run.players[0];
    const esau = main.type === PLAYER_JACOB ? run.players.find(isEsau) : null;
    return esau ? [main, esau] : [main];
  }

  function chargeFraction(active) {
    if (!active || active.max <= 0) return null;
    return Math.max(0, Math.min(1, active.charge / active.max));
  }

  function planBar() {
    const list = players(), items = [];
    const twins = list.length === 2;
    let slot = 0;
    const place = (item) => { items.push({ ...item, x: slot * SLOT, y: 0, w: SLOT, h: SLOT_H }); return slot++; };
    const badge = (item, at, corner) => items.push({ ...item, badge: true, w: BADGE, h: BADGE,
      x: at * SLOT + (corner === 'left' ? 1 : SLOT - BADGE - 1), y: 0 });
    // A pocket active item lives in the active slots (2, then 3): no item there, nothing to show.
    const shown = (slotItem, player, index) => slotItem && (slotItem.kind !== POCKET_ACTIVE || player.actives[index]);
    list.forEach((player, index) => {
      const who = twins ? (index === 0 ? 'jacob' : 'esau') : null;
      // the twins share their bombs: one bomb, between the brothers
      if (twins && index === 1 && (list[0].bombs > 0 || list[0].goldenBomb)) place({ kind: 'bomb', player: list[0] });
      const active = player.actives[0];
      if (active) {
        const at = place({ kind: 'active', player, item: active, who });
        if (player.actives[1] && !twins) badge({ kind: 'swap-active', player, item: player.actives[1] }, at, 'left');
      }
      const pocket = player.pockets[0];
      if (shown(pocket, player, 2)) {
        const at = place({ kind: 'pocket', player, item: pocket, who, active: pocket.kind === POCKET_ACTIVE ? player.actives[2] : null });
        const second = player.pockets[1];
        if (shown(second, player, 3) && !twins) {
          badge({ kind: 'swap-pocket', player, item: second, active: second.kind === POCKET_ACTIVE ? player.actives[3] : null }, at, 'right');
        }
      }
      if (!twins && (player.bombs > 0 || player.goldenBomb)) place({ kind: 'bomb', player });
    });
    return { items, width: Math.max(0, slot * SLOT), height: SLOT_H };
  }

  // The HUD's number font: white on a black edge, as the game draws its counts.
  function drawText(ctx, text, x, y, k) {
    const font = art.font, img = art.img.font;
    if (!font || !img) return;
    let cx = x;
    for (const ch of text) {
      const c = font.chars.get(ch.codePointAt(0));
      if (!c) { cx += 4; continue; }
      ctx.drawImage(img, c.x, c.y, c.w, c.h, (cx + c.xo) * k, (y + c.yo) * k, c.w * k, c.h * k);
      cx += c.xa;
    }
  }
  function textWidth(text) {
    let w = 0;
    for (const ch of text) { const c = art.font && art.font.chars.get(ch.codePointAt(0)); w += c ? c.xa : 4; }
    return w;
  }

  function drawCollectible(ctx, id, x, y, size, k) {
    const entry = art.hud.actives.items[String(id)];
    if (!entry) return false;
    const cell = art.hud.actives.cell;
    ctx.drawImage(art.img.actives, entry.at[0], entry.at[1], cell, cell, x * k, y * k, size * k, size * k);
    return true;
  }

  function drawChargeBar(ctx, active, x, y, k) {
    const spec = art.hud.chargebar, [w, h] = spec.size, img = art.img.chargebar;
    const fraction = chargeFraction(active);
    if (fraction === null) return;
    ctx.drawImage(img, spec.empty[0], spec.empty[1], w, h, x * k, y * k, w * k, h * k);
    // ui_chargebar fills from the bottom of its 26 px well (rows 3..28)
    const fill = Math.round(26 * fraction);
    if (fill > 0) ctx.drawImage(img, spec.full[0], spec.full[1] + 29 - fill, w, fill, x * k, (y + 29 - fill) * k, w * k, fill * k);
    const notch = spec.overlay[String(active.max)];
    if (notch && !active.timed) ctx.drawImage(img, notch[0], notch[1], w, h, x * k, y * k, w * k, h * k);
  }

  // A held card shows its face, as the game's HUD does (ui_cardfronts, 16x24),
  // half as large again so its pixels stay whole; a badge keeps the small icon.
  function cardFace(item) {
    const fronts = art.hud.pocket.fronts;
    return item.item.kind !== POCKET_PILL && fronts && art.img.fronts ? fronts.cards[String(item.item.id)] || null : null;
  }
  function drawPocket(ctx, item, size, x, y, k) {
    if (item.active) return drawCollectible(ctx, item.active.id, x, y, size, k);
    const face = size >= 24 ? cardFace(item) : null;
    if (face) {
      const [fx, fy, fw, fh] = face, w = fw * 1.5, h = fh * 1.5;
      ctx.drawImage(art.img.fronts, fx, fy, fw, fh, (x + (size - w) / 2) * k, (y + (size - h) / 2) * k, w * k, h * k);
      return true;
    }
    const table = item.item.kind === POCKET_PILL ? art.hud.pocket.pills : art.hud.pocket.cards;
    const frame = table[String(item.item.id)] || art.hud.pocket.cards['1'];
    if (!frame) return false;
    const [sx, sy, sw, sh] = frame;
    ctx.drawImage(art.img.pocket, sx, sy, sw, sh, x * k, y * k, size * k, size * k);
    return true;
  }

  // readRun produces fresh, immutable snapshots. Compare only fields used by
  // planBar and its painters, including pocket actives and charge-bar overlays.
  function sameBarPlayer(a, b) {
    if (a === b) return true;
    if (!a || !b || a.type !== b.type || a.bombs !== b.bombs || a.goldenBomb !== b.goldenBomb) return false;
    for (let i = 0; i < 4; i++) {
      const x = a.actives[i], y = b.actives[i];
      if (x?.id !== y?.id || x?.charge !== y?.charge || x?.max !== y?.max ||
          x?.timed !== y?.timed || x?.special !== y?.special) return false;
    }
    for (let i = 0; i < 2; i++) {
      const x = a.pockets[i], y = b.pockets[i];
      if (x?.id !== y?.id || x?.kind !== y?.kind) return false;
    }
    return true;
  }
  function barPressed(item) {
    for (const p of pointers.values()) {
      if (p.barItem && p.barItem.kind === item.kind && p.barItem.who === item.who) return true;
    }
    return false;
  }
  function drawBar() {
    const main = run?.players[0], twin = main?.type === PLAYER_JACOB ? run.players.find(isEsau) : null;
    if (!barPlan || !sameBarPlayer(main, barMain) || !sameBarPlayer(twin, barTwin)) {
      barMain = main; barTwin = twin;
      barPlan = planBar();
      barItems = barPlan.items;
      barDirty = true;
    }
    // Pointer edges, resize observers and art completion invalidate the paint.
    if (!barDirty && mode === barMode && !!state.cinematic === barCinematic &&
        innerWidth === barWidth && innerHeight === barHeight && drawnScale === barScale) return;
    barDirty = false; barMode = mode; barCinematic = !!state.cinematic;
    barWidth = innerWidth; barHeight = innerHeight; drawnScale = barScale;
    const plan = barPlan;
    const k = BAR_K;
    const width = Math.max(1, plan.width), height = plan.height;
    if (bar.width !== width * k || bar.height !== height * k) { bar.width = width * k; bar.height = height * k; }
    barCtx.imageSmoothingEnabled = false;
    barCtx.clearRect(0, 0, bar.width, bar.height);
    bar.hidden = !art.ready || !plan.items.length || !overlayShown(mode, state.cinematic);
    if (bar.hidden) return;
    for (const item of plan.items) {
      const down = barPressed(item) ? 1 : 0;
      // a slot's art is centred in it; the active item leaves room for its charge
      const cy = item.y + down + (SLOT_H - 32) / 2;
      if (item.kind === 'active') {
        const charged = chargeFraction(item.item) !== null && !item.item.special;
        const x = item.x + (SLOT - (charged ? 42 : 32)) / 2;
        drawCollectible(barCtx, item.item.id, x, cy, 32, k);
        if (charged) drawChargeBar(barCtx, item.item, x + 30, cy, k);
      } else if (item.kind === 'pocket') {
        drawPocket(barCtx, item, 32, item.x + (SLOT - 32) / 2, cy, k);
      } else if (item.kind === 'bomb') {
        // the bomb pickup itself, its count over its lower right as the mobile HUD shows it
        const golden = item.player.goldenBomb && art.hud.bombs.goldenBomb;
        const [sx, sy, sw, sh] = golden || art.hud.bombs.bomb;
        const x = item.x + (SLOT - sw) / 2;
        barCtx.drawImage(art.img.bombs, sx, sy, sw, sh, x * k, cy * k, sw * k, sh * k);
        const count = String(Math.min(99, item.player.bombs)).padStart(2, '0');
        // the pickup's bomb fills 6..26 x 8..30 of its cell: the count overlaps its lower right
        drawText(barCtx, count, x + 26 - Math.round(textWidth(count) / 2), cy + 17, k);
      } else if (item.kind === 'swap-active') {
        drawCollectible(barCtx, item.item.id, item.x, item.y + down, BADGE, k);
      } else if (item.kind === 'swap-pocket') {
        drawPocket(barCtx, item, BADGE, item.x, item.y + down, k);
      }
    }
    positionBar(plan);
    drawnScale = barScale;
  }

  function positionBar(plan = { width: bar.width / BAR_K, height: bar.height / BAR_K }) {
    const box = stageBox();
    if (portrait()) {
      const deckTop = box.y + box.h, deckH = innerHeight - deckTop;
      barScale = Math.max(1.4, Math.min(2.4, Math.min(innerWidth / 260, deckH / 140)));
      const w = plan.width * barScale, h = plan.height * barScale;
      barRect = { x: (innerWidth - w) / 2, y: deckTop + Math.max(8, Math.min(24, deckH * 0.04)), w, h };
    } else {
      barScale = box.s;
      const w = plan.width * barScale, h = plan.height * barScale;
      barRect = { x: box.x + (box.w - w) / 2, y: box.y + box.h - (plan.height + 2) * box.s, w, h };
    }
    Object.assign(bar.style, { left: `${barRect.x}px`, top: `${barRect.y}px`, width: `${barRect.w}px`, height: `${barRect.h}px` });

    restSticks();
  }

  // Badges first: they sit on their slot's corner and take the taps there.
  function barHit(cx, cy) {
    if (bar.hidden || !barRect) return null;
    const s = barScale, pad = Math.max(4, 16 - s * 4);
    const rect = (item) => ({ x: barRect.x + item.x * s, y: barRect.y + item.y * s, w: item.w * s, h: item.h * s });
    for (const item of barItems) if (item.badge && inside(rect(item), cx, cy, pad / 2)) return item;
    for (const item of barItems) if (!item.badge && inside(rect(item), cx, cy, pad)) return item;
    return null;
  }

  // ---- the HUD marks the game does not draw: pause, and the twins' freeze ----
  // Cut from the pause screen's own paper buttons (hud-marks.png) and drawn at
  // half their size, one canvas pixel to a sprite pixel: the overlay is 2x.
  let hudMode = '', hudShown = false, hudArtReady = false, hudTwin = null, hudPauseDown = false, hudTwinDown = false, hudPauseX = NaN, hudPauseY = NaN;
  function drawHud() {
    const twin = mode === 'game' ? twinRole() : null;
    const shown = overlayShown(mode, state.cinematic);
    const pauseDown = pointersHold('pause');
    const twinDown = pointersHold('twin');
    const px = hudBox.pause.x, py = hudBox.pause.y;
    if (mode === hudMode && shown === hudShown && art.ready === hudArtReady && twin === hudTwin
      && pauseDown === hudPauseDown && twinDown === hudTwinDown && px === hudPauseX && py === hudPauseY) return;
    hudMode = mode; hudShown = shown; hudArtReady = art.ready; hudTwin = twin;
    hudPauseDown = pauseDown; hudTwinDown = twinDown; hudPauseX = px; hudPauseY = py;
    hudCtx.clearRect(0, 0, hud.width, hud.height);
    if (!shown || !art.ready) return;
    const draw = (name, at) => {
      const cell = art.hud.marks[name];
      if (!cell) return;
      const [sx, sy, sw, sh] = cell, down = pointersHold(name) ? 2 : 0;
      hudCtx.drawImage(art.img.marks, sx, sy, sw, sh, Math.round(at.x * 2), Math.round(at.y * 2) + down, sw, sh);
    };
    draw('pause', hudBox.pause);
    if (twin) draw('twin', hudBox.twin);
  }
  function drawKeyboard() {
    const inRun = mode === 'game' || (mode === 'menu' && !!state.running && !!state.paused);
    const visible = available && !state.cinematic && !state.cutscene && typeof state.menu !== 'string';
    const box = visible ? stageBox() : null;
    const twin = inRun && twinRole() ? hudBox.twin : null;
    const px = hudBox.pause.x, py = hudBox.pause.y;
    const tx = twin ? twin.x : NaN, ty = twin ? twin.y : NaN;
    if (visible === lastKbdVisible && inRun === lastKbdInRun && box === lastKbdBox
      && px === lastKbdPauseX && py === lastKbdPauseY
      && (tx === lastKbdTwinX || (tx !== tx && lastKbdTwinX !== lastKbdTwinX))
      && (ty === lastKbdTwinY || (ty !== ty && lastKbdTwinY !== lastKbdTwinY))) return;
    lastKbdVisible = visible; lastKbdInRun = inRun; lastKbdBox = box;
    lastKbdPauseX = px; lastKbdPauseY = py; lastKbdTwinX = tx; lastKbdTwinY = ty;
    keyboard.syncLayout({
      visible,
      box,
      pauseBox: hudBox.pause,
      twinBox: twin,
      inRun,
    });
  }
  const pointersHold = (kind) => {
    if (pointers.size) for (const p of pointers.values()) if (kind === 'back' ? p.back : p.hot === kind) return true;
    return false;
  };
  function twinRole() {
    const list = run ? run.players : [];
    const main = list[0];
    if (!main) return null;
    if (main.type === PLAYER_JACOB) return 'freeze';
    if (main.type === PLAYER_FORGOTTEN || main.type === PLAYER_SOUL) return 'switch';
    return null;
  }

  // The small marks grow to a thumb's width (44 css px) however small the picture.
  function hotspotAt(gx, gy, scale) {
    const list = players(), main = list[0], twins = list.length === 2;
    const grow = (r) => Math.max(4, (44 / scale - Math.min(r.w, r.h)) / 2);
    const marks = [['pause', hudBox.pause], ...(twinRole() ? [['twin', hudBox.twin]] : [])]
      .filter(([, r]) => inside(r, gx, gy, grow(r)))
      .sort((a, b) => Math.hypot(a[1].x + a[1].w / 2 - gx, a[1].y + a[1].h / 2 - gy) - Math.hypot(b[1].x + b[1].w / 2 - gx, b[1].y + b[1].h / 2 - gy));
    if (marks.length) return marks[0][0];
    if (inside(hudBox.map, gx, gy, 4)) return 'map';
    // The twins' items are each brother's own: the bar names the actor, a corner cannot.
    if (main && !twins && main.actives[0] && inside(hudBox.active, gx, gy)) return 'active';
    if (main && (main.trinkets[0] || main.trinkets[1]) && inside(hudBox.trinket, gx, gy)) return 'trinket';
    if (main && !twins && main.pockets[0] && inside(hudBox.pocket, gx, gy)) return 'pocket';
    return null;
  }

  // ---- actions ------------------------------------------------------------------
  function twinUse(who, slot) {
    const binding = twinAction(`${who}-${slot}`, !!(options && options.betterTwins));
    return { key: binding.key, control: binding.control };
  }
  // What a press does the moment it lands, and on lift: { down(), tap(), hold(), up() }.
  function behaviour(kind, owner, who) {
    switch (kind) {
      case 'active': {
        const b = who ? twinUse(who, 'item') : { key: 'space', control: false };
        return { down: () => input.press(owner, b.key, b.control) };
      }
      case 'pocket': {
        const b = who ? twinUse(who, 'pocket') : { key: 'q', control: false };
        return { tap: () => input.tap(owner, b.key, b.control), hold: () => input.setKeys(owner, ['ctrl']) };
      }
      case 'swap-active': case 'swap-pocket': return { tap: () => input.tap(owner, 'ctrl') };
      case 'trinket': return { tap: () => input.tap(owner, 'ctrl'), hold: () => input.setKeys(owner, ['ctrl']) };
      case 'bomb': return { down: () => input.tap(owner, 'e') };
      case 'pause': return { tap: () => input.tap(owner, 'escape') };
      case 'twin': return twinRole() === 'freeze' ? { down: () => input.setKeys(owner, ['ctrl']) } : { tap: () => input.tap(owner, 'ctrl') };
      case 'map': return {
        down: () => input.setKeys(owner, ['tab']),
        tap: () => { mapLatched = !mapLatched; input.setKeys('touch:map', mapLatched ? ['tab'] : []); },
      };
    }
    return {};
  }

  // ---- sticks -------------------------------------------------------------------
  // - floating: base goes under the thumb, and a thumb past the rim drags the base
  //   behind it; fire relands near its previous spot on quick re-taps.
  // - locked (issue #29): both sticks stay fixed at their home positions in both
  //   landscape and portrait with zero base drift.
  // - adaptive (issue #55): each touch snaps the stick centre to that exact touch
  //   coordinate, locks the ring there for the entire drag (zero drift), and resets
  //   on lift so the next touch spawns at a new comfortable position.
  const resting = () => mode === 'game' && !keyboard.isMouseMode() && (portrait() || stickMode === 'locked');
  function safeInsets() {
    if (cachedInsets) return cachedInsets;
    try {
      const cs = getComputedStyle(main);
      cachedInsets = {
        insetLeft: parseFloat(cs.paddingLeft) || 0,
        insetRight: parseFloat(cs.paddingRight) || 0,
        insetBottom: parseFloat(cs.paddingBottom) || 0,
      };
      return cachedInsets;
    } catch { return { insetLeft: 0, insetRight: 0, insetBottom: 0 }; }
  }
  function stickHome(stick) {
    const box = stageBox();
    const insets = safeInsets();
    return computeStickHome(stick === sticks.move ? 'move' : 'fire', {
      width: innerWidth,
      height: innerHeight,
      stageBottom: box.y + box.h,
      barBottom: barRect && !bar.hidden ? barRect.y + barRect.h : box.y + box.h,
      radius: STICK_RADIUS,
      ...insets,
    });
  }
  function showStick(stick, held) {
    stick.el.classList.toggle('is-held', held);
    stick.el.classList.toggle('is-shown', held || resting());
  }
  function placeStick(stick, x, y) {
    stick.bx = x; stick.by = y;
    stick.el.style.transform = `translate(${x}px, ${y}px)`;
  }
  const setKnob = (stick, dx, dy) => { stick.knob.style.transform = `translate(calc(-50% + ${dx}px), calc(-50% + ${dy}px))`; };
  // Where a stick's base may sit: on screen, and upright inside the deck under
  // the picture.
  function baseBounds() {
    const margin = STICK_RADIUS + 8;
    const top = portrait() ? stageBox().y + stageBox().h + STICK_RADIUS * 0.6 : margin;
    return { x0: margin, x1: innerWidth - margin, y0: Math.min(top, innerHeight - margin), y1: innerHeight - margin };
  }
  const clampBase = (x, y) => { const b = baseBounds(); return [Math.max(b.x0, Math.min(b.x1, x)), Math.max(b.y0, Math.min(b.y1, y))]; };
  function moveStick(stick, cx, cy) {
    const anchored = stickMode !== 'floating';
    const res = stepStick({
      bx: stick.bx, by: stick.by, cx, cy,
      radius: STICK_RADIUS, locked: anchored, mode: stickMode,
      bounds: anchored ? null : baseBounds(),
    });
    if (!anchored && (res.bx !== stick.bx || res.by !== stick.by)) placeStick(stick, res.bx, res.by);
    stick.x = res.nx; stick.y = res.ny;
    setKnob(stick, res.dx, res.dy);
    const keys = stick.dir.keys(stick.x, stick.y);
    if (keys.length) {
      const p = pointers.get(stick.pointer);
      if (p) p.stickActive = true;
    }
    input.setKeys(stick === sticks.fire ? 'touch:fire' : 'touch:move', keys);
  }
  function restStick(stick) {
    if (resting()) { const home = stickHome(stick); placeStick(stick, home.x, home.y); }
    setKnob(stick, 0, 0);
    showStick(stick, false);
  }
  function releaseStick(stick) {
    stick.pointer = null; stick.x = stick.y = 0;
    stick.last = stickMode === 'floating' ? { x: stick.bx, y: stick.by, at: performance.now() } : null;
    stick.dir.reset();
    input.release(stick === sticks.fire ? 'touch:fire' : 'touch:move');
    restStick(stick);
  }
  // A thumb landing again near a stick it just lifted keeps that stick's base,
  // so the first frame of the new touch already points somewhere.
  function relandBase(stick, cx, cy) {
    const last = stick.last;
    if (!last || performance.now() - last.at > RELAND_MS) return null;
    return Math.hypot(cx - last.x, cy - last.y) <= STICK_RADIUS * 1.25 ? last : null;
  }
  const restSticks = () => { for (const stick of Object.values(sticks)) if (stick.pointer === null) restStick(stick); };
  function setStickMode(nextMode) {
    const next = normalizeStickMode(nextMode);
    if (!next || next === stickMode) return stickMode;
    stickMode = next;
    const stored = stickMode === 'locked' ? '1' : stickMode === 'adaptive' ? 'adaptive' : '0';
    try { localStorage.setItem(LOCK_STICKS_KEY, stored); } catch { /* no storage */ }
    syncStickModeClasses();
    for (const stick of Object.values(sticks)) {
      stick.last = null;
      if (stick.pointer !== null) {
        if (stickMode === 'locked') {
          const home = stickHome(stick);
          placeStick(stick, home.x, home.y);
        }
      } else {
        restStick(stick);
      }
    }
    if (onStickModeChange) { try { onStickModeChange(stickMode); } catch { /* callback */ } }
    if (onLockChange) { try { onLockChange(stickMode === 'locked'); } catch { /* callback */ } }
    markDirty();
    return stickMode;
  }
  function setSticksLocked(on) {
    setStickMode(on ? 'locked' : 'floating');
    return stickMode === 'locked';
  }
  const cycleStickMode = () => setStickMode(nextStickMode(stickMode));

  // ---- menus ---------------------------------------------------------------------
  // A tap names a target; the cursor is walked to it one key at a time, each
  // step confirmed by the game's own cursor, then confirmed if the tap asks.
  function walk(screen, read, target, keyFor, confirm) {
    nav = { screen, read, target, keyFor, confirm, presses: 0, wait: 0, last: null, lastKey: null, limit: 14 };
  }
  const OPPOSITE = { up: 'down', down: 'up', left: 'right', right: 'left' };
  function stepWalk() {
    if (!nav) return;
    if (menu.screen !== nav.screen) { nav = null; return; }
    const cursor = nav.read(menu);
    if (cursor === nav.target) {
      // A paper still sliding in, or a cursor that just moved, ignores a confirm.
      if (nav.confirm && (state.frame < shownAt + 32 || (nav.presses && state.frame < nav.moved + 12))) return;
      if (nav.confirm) input.tap('touch:menu', nav.confirm);
      nav = null;
      return;
    }
    if (state.frame < nav.wait && cursor === nav.last) return;
    if (nav.presses >= nav.limit) { nav = null; return; }
    const key = nav.keyFor(cursor, nav.target);
    // Turning back means the cursor skipped the target: a row the game has
    // disabled (CONTINUE with no run saved). Stop where the game put it.
    if (!key || key === OPPOSITE[nav.lastKey]) { nav = null; return; }
    input.tap('touch:menu', key);
    nav.presses++; nav.last = cursor; nav.lastKey = key; nav.wait = state.frame + 10; nav.moved = state.frame;
  }
  const upDown = (cursor, target) => (cursor > target ? 'up' : 'down');
  // Confirm in place, once the paper has settled.
  const confirm = (key = 'enter') => walk(menu.screen, () => 0, 0, () => null, key);
  const PAPER_BACK = { x: 0, y: 200, w: 76, h: 70 }, PAPER_SELECT = { x: 392, y: 192, w: 88, h: 78 };

  // A tap at game (x, y) on the current screen -> handled?
  function menuTap(gx, gy) {
    const screen = menu.screen;
    if (state.paused && state.running) return pauseTap(gx, gy);
    // In a run the menu manager still names the last menu screen: only the pause is mapped.
    if (state.running) return false;
    if (typeof state.menu === 'string') return false;            // the page's own paper menus: generic
    if (!viewSettled) return true;                              // the menu camera is still travelling
    switch (screen) {
      case MENU.TITLE: confirm(); return true;
      case MENU.SAVES: {
        if (inside(PAPER_BACK, gx, gy)) { input.tap('touch:menu', 'escape'); return true; }
        if (inside(PAPER_SELECT, gx, gy)) { confirm(); return true; }
        const files = [[35, 160], [175, 305], [318, 445]];
        let target = files.findIndex(([a, b]) => gx >= a && gx < b && gy >= 25 && gy < 215);
        if (target < 0 && gx >= 110 && gx < 360 && gy >= 222 && gy < 268) target = 3;
        if (target < 0) return true;
        walk(screen, (m) => m.cursor, target, (c, t) => (t === 3 ? 'down' : c === 3 ? 'up' : c < t ? 'right' : 'left'), 'enter');
        return true;
      }
      case MENU.GAME: {
        // NEW RUN .. OPTIONS, 22 px apart; the MODS paper beside them is Tab
        const rows = [68, 90, 113, 136, 158, 180];
        if (gx >= 330 && gx < 465 && gy >= 150 && gy < 210) { input.tap('touch:menu', 'tab'); return true; }
        if (gx >= 120 && gx < 345 && gy >= 40 && gy < 215) chooseRow(screen, (m) => m.cursor, nearestRow(rows, gy, 15), menu.cursor, 22);
        return true;
      }
      case MENU.OPTIONS: {
        if (gx < 120 || gx >= 365) return true;
        const scroll = (Number.isFinite(menu.viewY) ? menu.viewY : -1080) + 1080;
        const row = Math.round((gy - 72 - scroll) / 20);
        if (row < 0 || row > 22) return true;
        if (row !== menu.cursor) { walk(screen, (m) => m.cursor, row, upDown, null); return true; }
        // The selected row: CONTROLS opens, any other value steps left or right.
        if (row === 0) confirm();
        else input.tap('touch:menu', gx < 262 ? 'left' : 'right');
        return true;
      }
      case MENU.MODS: {
        // the PRESS TAB TO ENABLE MODS paper, top right, is its key; the list
        // paper confirms the row the cursor is on (a swipe moves it)
        if (gx >= 270 && gx < 415 && gy < 80) { input.tap('touch:menu', 'tab'); return true; }
        if (gx >= 70 && gx < 320 && gy >= 20 && gy < 240) confirm();
        return true;
      }
      case MENU.CHARACTER: {
        const action = characterMenuAction(gx, gy, seedEntryOpen());
        if (!action) return true;
        if (action.kind === 'keyboard') summonKeyboard();
        else if (action.kind === 'seed') {
          input.tap('touch:menu', 'tab');
          // A phone shows its keyboard only for a focus made inside the tap.
          summonKeyboard();
        } else if (action.kind === 'difficulty') {
          walk(screen, (m) => m.difficulty, action.target, upDown, null);
        } else if (action.kind === 'confirm') {
          confirm();
        } else if (action.kind === 'key') {
          input.tap('touch:menu', action.key);
        }
        return true;
      }
      case MENU.EASTER_EGGS: {
        // The Easter Eggs paper spans gx 75..410, gy 36..256; taps outside stay inert
        // (the corner BACK sticker, two-finger tap, or Confirm returns to Character Select).
        if (gx < 75 || gx >= 410 || gy < 36 || gy >= 256) return true;
        const target = easterEggsRowAt(menu.rows, gy);
        if (target) {
          const confirmKey = rowTapConfirms(target.index, menu.cursor, 16 * stageBox().s) ? 'enter' : null;
          walk(screen, (m) => m.cursor, target.index, upDown, confirmKey);
          return true;
        }
        if (!menu.rows || !menu.rows.length) confirm();
        return true;
      }
    }
    return false;
  }
  // The pause paper (state 1) sits at the bottom centre: OPTIONS, MY STUFF!,
  // RESUME GAME, EXIT GAME. Its options (state 2) are a second paper whose rows
  // are 23 px apart under a scroll the game eases. A tap on the room goes back.
  function pauseTap(gx, gy) {
    const pause = readPause(G());
    if (!pause) { confirm(); return true; }
    if (pause.state === 2) {
      // well clear of the paper is the room: back to the pause paper
      if (gx < 105 || gx >= 380) { input.tap('touch:menu', 'escape'); return true; }
      if (gx < 135 || gx >= 350) return true;
      const row = Math.round((gy - 72 - pause.optionsScroll) / 23);
      if (row < 0) return true;
      if (row !== pause.optionsCursor) {
        walk(menu.screen, () => { const p = readPause(G()); return p ? p.optionsCursor : -1; }, row, upDown, null);
        return true;
      }
      if (row === 0) confirm();                                  // CHANGE CONTROLLER
      else input.tap('touch:menu', gx < 262 ? 'left' : 'right');
      return true;
    }
    if (pause.state !== 1) { input.tap('touch:menu', 'escape'); return true; }
    // A tap on the room, well clear of the paper, resumes; a near miss does nothing.
    if (gx < 140 || gx >= 365 || gy < 150) { input.tap('touch:menu', 'escape'); return true; }
    if (gx < 165 || gx >= 340) return true;
    const stops = [188, 208, 226, 245];
    chooseRow(menu.screen, () => { const p = readPause(G()); return p ? p.cursor : -1; }, nearestRow(stops, gy, 13), pause.cursor, 19);
    return true;
  }
  // Walk the cursor to row `target` of rows `pitch` game px apart, and confirm
  // it when a thumb can tell those rows apart (or it is already chosen).
  function chooseRow(screen, read, target, cursor, pitch) {
    if (target < 0) return;
    walk(screen, read, target, upDown, rowTapConfirms(target, cursor, pitch * stageBox().s) ? 'enter' : null);
  }

  // ---- the corner BACK sticker --------------------------------------------------------
  // The file screen's own BACK paper (backselectwidget.anm2, hud-marks.png),
  // pinned top-left of the picture on its side and under it upright, where a
  // thumb reaches it without covering the menu.
  let backKey = '';
  const backArt = () => (art.ready && art.hud.marks && art.hud.marks.back) || null;
  const backOn = () => available && !!backArt() && backShown(mode, state, menu.screen);
  function backPlace() {
    const [, , sw, sh] = backArt(), box = stageBox();
    return computeBackRect({ sw, sh, box, innerWidth, portrait: portrait(), screen: menu.screen });
  }
  const backHit = (cx, cy) => backOn() && inside(backPlace(), cx, cy, 10);
  function goBack() {
    nav = null;
    vibrate(10);
    input.tap('touch:menu', 'escape');
  }
  function drawBack() {
    const on = backOn();
    if (!on && backKey === 'off') return;
    const rect = on ? backPlace() : null, down = on && pointersHold('back');
    const key = on ? `${rect.x}:${rect.y}:${rect.w}:${down}` : 'off';
    if (key === backKey) return;
    backKey = key;
    backEl.hidden = !on;
    if (!on) return;
    const [sx, sy, sw, sh] = backArt();
    if (backEl.width !== sw || backEl.height !== sh) { backEl.width = sw; backEl.height = sh; }
    backCtx.imageSmoothingEnabled = false;
    backCtx.clearRect(0, 0, sw, sh);
    backCtx.drawImage(art.img.marks, sx, sy, sw, sh, 0, 0, sw, sh);
    Object.assign(backEl.style, { left: `${rect.x}px`, top: `${rect.y + (down ? 2 : 0)}px`, width: `${rect.w}px`, height: `${rect.h}px` });
  }

  // ---- the upright menu pad -------------------------------------------------------------
  // Upright, the menus leave the deck under the picture empty: one pad in its
  // middle steps the game's cursor (a held direction repeats) and a tap on it
  // confirms, so no row has to be hit with a fingertip.
  const padDirection = () => createStickDirection({ shooting: true, deadzone: 0.4, release: 0.3, hold: 10 });
  pad.steer = padDirection();
  function padHome() {
    const box = stageBox(), deckTop = box.y + box.h, deckH = innerHeight - deckTop;
    if (deckH < STICK_RADIUS * 2 + 60) return null;
    return { x: innerWidth / 2, y: Math.max(deckTop + STICK_RADIUS + 30, Math.min(innerHeight - STICK_RADIUS - 36, deckTop + deckH * 0.5)) };
  }
  // the menus, the pause paper and the death paper; not a cutscene, not the
  // mod browser (it covers the whole screen upright), not the seed keyboard
  const padOn = () => available && mode === 'menu' && portrait() && !state.cutscene
    && state.menu !== 'mods' && !seedEntryOpen() && !!padHome();
  function padHit(cx, cy) {
    if (!padOn()) return false;
    const home = padHome();
    return Math.hypot(cx - home.x, cy - home.y) <= STICK_RADIUS * 1.7;
  }
  function holdPad(pointer, cx, cy) {
    pad.pointer = pointer.id; pad.dir = null; pad.moved = false;
    pad.steer.reset();
    nav = null;
    pad.el.classList.add('is-held');
    movePad(cx, cy);
    vibrate(10);
  }
  function movePad(cx, cy) {
    const home = padHome();
    if (!home) return;
    let dx = cx - home.x, dy = cy - home.y;
    const length = Math.hypot(dx, dy);
    if (length > STICK_RADIUS) { dx *= STICK_RADIUS / length; dy *= STICK_RADIUS / length; }
    pad.knob.style.transform = `translate(calc(-50% + ${dx}px), calc(-50% + ${dy}px))`;
    const [key] = pad.steer.keys(dx / STICK_RADIUS, dy / STICK_RADIUS);
    if ((key || null) === pad.dir) return;
    pad.dir = key || null;
    if (!pad.dir) return;
    pad.moved = true;
    input.tap('touch:menu', pad.dir);
    pad.next = performance.now() + PAD_REPEAT[0];
  }
  function stepPad() {
    if (pad.pointer === null || !pad.dir || performance.now() < pad.next) return;
    input.tap('touch:menu', pad.dir);
    pad.next = performance.now() + PAD_REPEAT[1];
  }
  function releasePad(pointer) {
    const tapped = !pad.moved && !pointer.moved && performance.now() - pointer.at < HOLD_MS;
    pad.pointer = null; pad.dir = null;
    restPad();
    if (tapped && available && mode === 'menu') confirm();
  }
  function restPad() {
    pad.el.classList.remove('is-held');
    pad.knob.style.transform = 'translate(-50%, -50%)';
  }
  let padKey = '';
  function placePad() {
    const on = padOn();
    if (!on && padKey === 'off') return;
    const home = on ? padHome() : null;
    const key = on ? `${Math.round(home.x)}:${Math.round(home.y)}` : 'off';
    if (key === padKey) return;
    padKey = key;
    pad.el.classList.toggle('is-shown', on);
    if (!on) { if (pad.pointer !== null) { pad.pointer = null; pad.dir = null; restPad(); } return; }
    pad.el.style.transform = `translate(${home.x}px, ${home.y}px)`;
  }

  // ---- the soft keyboard for seeds -------------------------------------------------
  let keyboardUntil = 0;
  function summonKeyboard() {
    keyboardUntil = performance.now() + 2000;      // the paper takes a moment to come up
    keysInput.focus({ preventScroll: true });
  }
  const seedEntryOpen = () => menu.screen === MENU.CHARACTER && !!menu.seedEntry && !state.running;

  // ---- state ---------------------------------------------------------------------------
  function reset() {
    nav = null;
    input.reset();
    keyboard.reset();
    for (const pointer of pointers.values()) {
      clearTimeout(pointer.holdTimer);
      try { if (root.hasPointerCapture(pointer.id)) root.releasePointerCapture(pointer.id); } catch { /* gone */ }
    }
    pointers.clear();
    for (const stick of Object.values(sticks)) { stick.pointer = null; stick.last = null; stick.dir.reset(); }
    pad.pointer = null; pad.dir = null;
    restSticks();
    mapLatched = false;
    barDirty = true;
  }
  function refresh() {
    const previousFrame = state.frame;
    state = readState();
    const g = G();
    options = readOptions(g);
    // through a transition the bar keeps the last look at the run
    const crossing = !state.running && !!state.transit && mode === 'game';
    run = state.running ? readRun(g) : crossing ? run : null;
    menu = readMenu(g);
    // Every player dead is the death paper: a menu to tap, not a room to walk.
    const dead = !!run && run.players.length > 0 && run.players.every((p) => p.dead);
    const nextAvailable = enabled && !!state.ready && !state.blocked && !document.hidden && !blurred;
    const nextMode = touchMode(mode, { available: nextAvailable, running: state.running, transit: state.transit, paused: state.paused, dead });
    if (nextMode !== mode || state.frame < previousFrame) {
      reset();
      invalidateLayout();
      mode = nextMode;
      root.dataset.mode = mode;
      shownAt = state.frame;
      restSticks();
    }
    available = nextAvailable;
    const nextHidden = !available;
    if (nextHidden !== lastRootHidden) { lastRootHidden = nextHidden; root.hidden = nextHidden; }
    const nextCinematic = mode === 'game' && !!state.cinematic;
    if (nextCinematic !== lastCinematic) { lastCinematic = nextCinematic; root.classList.toggle('is-cinematic', nextCinematic); }
    if (enabled !== lastDocTouch) { lastDocTouch = enabled; document.documentElement.classList.toggle('isaac-touch', enabled); }
    const nextDocReady = enabled && !!state.ready;
    if (nextDocReady !== lastDocReady) { lastDocReady = nextDocReady; document.documentElement.classList.toggle('isaac-touch-ready', nextDocReady); }
    const pause = state.paused && state.running ? readPause(g) : null;
    const pauseState = pause ? pause.state : '';
    if (mode !== lastPageMode || menu.screen !== lastPageScreen || pauseState !== lastPagePause || dead !== lastPageDead) {
      lastPageMode = mode; lastPageScreen = menu.screen; lastPagePause = pauseState; lastPageDead = dead;
      page = `${mode}:${menu.screen}:${pauseState}:${dead}`;
      shownAt = state.frame;
    }
    viewSettled = menu.viewY === lastViewY;
    lastViewY = menu.viewY;
    const nextHudOffset = options ? options.hudOffset : 0;
    if (nextHudOffset !== hudBoxOffset) {
      hudBoxOffset = nextHudOffset;
      hudBox = hudLayout(nextHudOffset);
    }
  }

  function tick() {
    if (destroyed) return;
    lastTick = performance.now();
    const liveFrame = typeof readFrame === 'function' ? readFrame()
      : (typeof window !== 'undefined' && typeof window.isaacFrame === 'number' ? window.isaacFrame : -1);
    const hidden = typeof document !== 'undefined' && !!document.hidden;
    const idleLocked = !touchDirty && liveFrame >= 0 && liveFrame === lastFrame
      && hidden === lastHidden && blurred === lastBlurred;
    if (idleLocked && available && !nav && pad.pointer === null && pointers.size === 0
      && (typeof document === 'undefined' || document.activeElement !== keysInput)) {
      input.update();
      return;
    }
    if (idleLocked && !available && (hidden || blurred || lastTick - lastUnavailPoll < 200)) {
      input.update();
      return;
    }
    touchDirty = false;
    lastHidden = hidden;
    lastBlurred = blurred;
    refresh();
    if (!available) lastUnavailPoll = lastTick;
    lastFrame = liveFrame >= 0 ? liveFrame : state.frame;
    if (available) {
      if (mode === 'menu') { stepWalk(); stepPad(); }
      // The seed paper holds the keyboard up; a page's search keeps it while it is up.
      const typing = enabled && seedEntryOpen();
      const searching = enabled && !!textEntry && textEntry();
      if (typing && document.activeElement !== keysInput) keysInput.focus({ preventScroll: true });
      else if (!typing && !searching && document.activeElement === keysInput && performance.now() > keyboardUntil) keysInput.blur();
    }
    drawBar();
    drawHud();
    drawKeyboard();
    drawBack();
    placePad();
    // The game's own rumble, whatever drives the run.
    const events = haptics.update(run && options ? { rumble: options.rumble, shake: run.shake, players: run.players } : null);
    vibrate(hapticPattern(events));
    input.update();
  }
  // Animation frames pace the drawing; when the browser withholds them (a
  // throttled or covered page) while the game runs on its timer, a slower timer
  // still releases taps and steps menus, so no key is ever left held.
  function frameLoop() { tick(); raf = requestAnimationFrame(frameLoop); }

  // ---- pointers ----------------------------------------------------------------------
  function shouldTrapBack() { return mode === 'game' || (mode === 'menu' && menu.screen !== MENU.TITLE && menu.screen !== -1) || (state.paused && state.running); }
  function armBack() {
    if (backArmed || !shouldTrapBack()) return;
    try { history.pushState({ isaacTouchBack: true }, ''); backArmed = true; } catch { /* sandboxed */ }
  }
  function requestTouchFullscreen() {
    if (fullscreenPending || !coarse.matches || !main.requestFullscreen || document.fullscreenElement
      || (typeof window.matchMedia === 'function' && window.matchMedia('(display-mode: fullscreen)').matches)) return;
    fullscreenPending = true;
    Promise.resolve(main.requestFullscreen({ navigationUI: 'hide' })).catch(() => {}).finally(() => { fullscreenPending = false; });
  }

  function pointerDown(event) {
    if (event.button !== 0) return;
    if (keyboard.ownsTarget(event.target)) return;
    markDirty();
    refresh();
    if (!available) return;
    event.preventDefault();
    event.stopPropagation();
    gesture();
    armBack();
    const id = event.pointerId, cx = event.clientX, cy = event.clientY;
    const pointer = { id, owner: `touch:pointer:${id}`, sx: cx, sy: cy, x: cx, y: cy, at: performance.now(), moved: false };
    try { root.setPointerCapture(id); } catch { /* synthetic */ }
    pointers.set(id, pointer);
    const box = stageBox();
    const [gx, gy] = toGame(box, cx, cy);
    const onStage = gx >= 0 && gx < GAME_W && gy >= 0 && gy < GAME_H;
    if (keyboard.isMouseMode()) {
      if (onStage) {
        pointer.mouse = { btn: keyboard.getMouseButton(), gx, gy };
        keyboard.mouse.down(gx, gy, pointer.mouse.btn, id);
        vibrate(10);
      } else {
        pointers.delete(id);
      }
      return;
    }
    if (mode === 'menu') {
      if (pointers.size === 1 && backHit(cx, cy)) { pointer.back = true; vibrate(10); return; }
      if (pointers.size === 1 && pad.pointer === null && padHit(cx, cy)) { pointer.pad = true; holdPad(pointer, cx, cy); return; }
      pointer.menu = true;
      pointer.anchorX = cx; pointer.anchorY = cy;
      if (pointers.size === 2) pointer.second = true;
      return;
    }
    const item = barHit(cx, cy);
    const onLockedStick = stickMode === 'locked' && !state.cinematic && Object.values(sticks).some((st) => {
      const h = stickHome(st);
      return Math.hypot(cx - h.x, cy - h.y) <= STICK_RADIUS * 1.15;
    });
    const rawHot = item || state.cinematic ? null : (onStage ? hotspotAt(gx, gy, box.s) : null);
    const hot = onLockedStick && (rawHot === 'trinket' || rawHot === 'pocket') ? null : rawHot;
    if (item || hot) {
      pointer.barItem = item;
      pointer.hot = item ? item.kind : hot;
      pointer.does = behaviour(item ? item.kind : hot, pointer.owner, item ? item.who : null);
      if (pointer.does.down) pointer.does.down();
      if (pointer.does.hold) pointer.holdTimer = setTimeout(() => {
        if (pointers.get(id) !== pointer || !pointer.does) return;
        pointer.held = true; pointer.does.hold(); vibrate(20);
      }, HOLD_MS);
      vibrate(10);
      barDirty = true;
      return;
    }
    // Portrait keeps sticks in the deck below the picture: forward non-HUD stage touches as mouse clicks.
    if (portrait() && cy < box.y + box.h) {
      if (onStage && !state.cinematic) {
        pointer.mouse = { btn: 0, gx, gy };
        keyboard.mouse.down(gx, gy, 0, id);
        vibrate(10);
        return;
      }
      pointers.delete(id);
      return;
    }
    // Landscape locked sticks: taps well clear of both fixed sticks click the stage directly.
    if (stickMode === 'locked' && onStage && !state.cinematic) {
      const nearLocked = Object.values(sticks).some((st) => {
        const h = stickHome(st);
        return Math.hypot(cx - h.x, cy - h.y) <= STICK_RADIUS * 1.65;
      });
      if (!nearLocked) {
        pointer.mouse = { btn: 0, gx, gy };
        keyboard.mouse.down(gx, gy, 0, id);
        vibrate(10);
        return;
      }
    }
    if (onStage && !state.cinematic) pointer.stageTap = { gx, gy };
    startStick(pointer, cx, cy, box);
  }
  function startStick(pointer, cx, cy, box) {
    // Portrait keeps the picture clear: sticks live in the deck under it.
    if (portrait() && cy < box.y + box.h) { pointers.delete(pointer.id); return; }
    const side = pickStick({
      cx, width: innerWidth, locked: stickMode === 'locked', mode: stickMode,
      moveBusy: sticks.move.pointer !== null, fireBusy: sticks.fire.pointer !== null,
    });
    if (!side) { pointers.delete(pointer.id); return; }
    const stick = sticks[side];
    stick.pointer = pointer.id;
    pointer.stick = stick;
    if (stickMode === 'locked') {
      const home = stickHome(stick);
      placeStick(stick, home.x, home.y);
    } else if (stickMode === 'adaptive') {
      // Adaptive (issue #55): snap the joystick centre directly to the exact initial
      // touch coordinate and keep it locked there until the thumb lifts.
      placeStick(stick, cx, cy);
    } else {
      // The base goes under the thumb, upright too (the resting stick is where to
      // look, not a point to steer from: a thumb landing beside it used to send
      // Isaac off at once). Only the fire stick picks its base back up.
      const again = stick === sticks.fire ? relandBase(stick, cx, cy) : null;
      if (again) placeStick(stick, again.x, again.y);
      else placeStick(stick, ...clampBase(cx, cy));
    }
    showStick(stick, true);
    moveStick(stick, cx, cy);
  }

  function pointerMove(event) {
    const pointer = pointers.get(event.pointerId);
    if (!pointer) return;
    event.preventDefault();
    event.stopPropagation();
    pointer.x = event.clientX; pointer.y = event.clientY;
    if (Math.hypot(pointer.x - pointer.sx, pointer.y - pointer.sy) > TAP_SLOP) pointer.moved = true;
    if (pointer.mouse) {
      const [gx, gy] = toGame(stageBox(), pointer.x, pointer.y);
      const cgx = Math.max(0, Math.min(GAME_W, gx));
      const cgy = Math.max(0, Math.min(GAME_H, gy));
      pointer.mouse.gx = cgx; pointer.mouse.gy = cgy;
      keyboard.mouse.move(cgx, cgy, pointer.id);
      return;
    }
    // A held stick only changes which keys are down: the frame the last tick
    // read is good enough, and a phone sends a move every few milliseconds.
    if (pointer.stick) { moveStick(pointer.stick, pointer.x, pointer.y); return; }
    if (pointer.pad) { movePad(pointer.x, pointer.y); return; }
    if (pointer.back) return;
    refresh();                       // a tap paced from here counts from the current frame
    if (pointer.menu) { swipe(pointer); return; }
    // A press that wanders off an icon before its hold becomes a stick.
    if (pointer.does && pointer.moved && !pointer.held && !pointer.does.down) {
      clearTimeout(pointer.holdTimer);
      pointer.does = null; pointer.barItem = null; pointer.hot = null; barDirty = true;
      startStick(pointer, pointer.sx, pointer.sy, stageBox());
      if (pointer.stick) moveStick(pointer.stick, pointer.x, pointer.y);
    }
  }
  function swipe(pointer) {
    const dx = pointer.x - pointer.anchorX, dy = pointer.y - pointer.anchorY;
    if (Math.max(Math.abs(dx), Math.abs(dy)) < SWIPE_STEP) return;
    pointer.swiped = true;
    nav = null;
    const key = Math.abs(dx) > Math.abs(dy) ? (dx < 0 ? 'right' : 'left') : (dy < 0 ? 'down' : 'up');
    // a page's own paper may take the swipe where it started (a description scrolls)
    if (!(onMenuSwipe && onMenuSwipe(pointer.sx, pointer.sy, key))) input.tap('touch:menu', key);
    pointer.anchorX = pointer.x; pointer.anchorY = pointer.y;
  }
  function pointerUp(event) {
    const pointer = pointers.get(event.pointerId);
    if (!pointer) return;
    releasePointer(event, pointer);
    // Touch grants user activation on release. Let the game handle the tap first,
    // since a seed or mod search tap can need that activation for the keyboard.
    if (available && document.activeElement !== keysInput) requestTouchFullscreen();
  }
  function releasePointer(event, pointer) {
    event.preventDefault();
    event.stopPropagation();
    pointers.delete(event.pointerId);
    markDirty();
    try { if (root.hasPointerCapture(pointer.id)) root.releasePointerCapture(pointer.id); } catch { /* gone */ }
    refresh();
    if (pointer.mouse) {
      const [gx, gy] = toGame(stageBox(), pointer.x, pointer.y);
      const cgx = Math.max(0, Math.min(GAME_W, gx));
      const cgy = Math.max(0, Math.min(GAME_H, gy));
      keyboard.mouse.up(cgx, cgy, pointer.id);
      return;
    }
    if (pointer.stick) {
      const quickTap = pointer.stageTap && !pointer.moved && !pointer.stickActive
        && (performance.now() - pointer.at < 260) && !state.cinematic;
      releaseStick(pointer.stick);
      if (quickTap) keyboard.mouse.tap(pointer.stageTap.gx, pointer.stageTap.gy, 0);
      return;
    }
    if (pointer.back) {
      // a press that slid off the sticker is no press
      if (available && mode === 'menu' && backHit(pointer.x, pointer.y)) goBack();
      return;
    }
    if (pointer.pad) { releasePad(pointer); return; }
    if (pointer.menu) {
      if (!available || mode !== 'menu') return;
      if (pointer.second && !pointer.moved && performance.now() - pointer.at < 400) { nav = null; input.tap('touch:menu', 'escape'); return; }
      if (pointer.moved || pointer.swiped || pointers.size) return;
      // A cutscene goes by on a tap, as on a key.
      if (state.cutscene) { nav = null; input.tap('touch:menu', 'enter'); return; }
      const [gx, gy] = toGame(stageBox(), pointer.sx, pointer.sy);
      // The page's own papers (the mods browser, EDIT FILE) answer first.
      const page = onMenuTap ? onMenuTap(gx, gy, pointer.sx, pointer.sy) : false;
      if (page === 'keyboard') { summonKeyboard(); return; }
      if (page) return;
      if (!menuTap(gx, gy)) confirm();
      return;
    }
    clearTimeout(pointer.holdTimer);
    if (pointer.does) {
      const quick = performance.now() - pointer.at < HOLD_MS && !pointer.held;
      if (quick && pointer.does.tap) pointer.does.tap();
      if (pointer.hot === 'map' && !quick && mapLatched) { mapLatched = false; input.setKeys('touch:map', []); }
    }
    input.release(pointer.owner);
    barDirty = true;
    markDirty();
  }
  function pointerCancel(event) {
    const pointer = pointers.get(event.pointerId);
    if (!pointer) return;
    pointers.delete(event.pointerId);
    clearTimeout(pointer.holdTimer);
    if (pointer.mouse) keyboard.mouse.cancel(pointer.id);
    if (pointer.stick) releaseStick(pointer.stick);
    if (pointer.pad) { pad.pointer = null; pad.dir = null; restPad(); }
    // A cancelled final pointer may never get another game poll to finish a
    // twin chord. While other fingers are down, keep their ownership intact.
    if (!pointers.size) { input.reset(); mapLatched = false; }
    else input.release(pointer.owner);
    barDirty = true;
    markDirty();
  }

  // The soft keyboard: letters and digits become the game's keys.
  listen(keysInput, 'input', () => {
    // a search takes spaces too; the seed paper takes letters and digits only
    const spaces = !!(textEntry && textEntry());
    const text = keysInput.value.toLowerCase().replace(spaces ? /[^a-z0-9 ]/g : /[^a-z0-9]/g, '');
    keysInput.value = '';
    for (const ch of text) input.tap('touch:keys', ch === ' ' ? 'space' : ch);
  });
  listen(keysInput, 'keydown', (event) => {
    // Done on a search puts the keyboard away; on the seed paper it confirms the seed.
    if (event.key === 'Enter') { event.preventDefault(); if (seedEntryOpen()) input.tap('touch:keys', 'enter'); else keysInput.blur(); }
    else if (event.key === 'Backspace') { event.preventDefault(); input.tap('touch:keys', 'backspace'); }
  });

  function startLoop() {
    if (destroyed || raf !== null || document.hidden) return;
    ensureArt();
    lastTick = performance.now();
    raf = requestAnimationFrame(frameLoop);
    if (timer === null) timer = setInterval(() => { if (performance.now() - lastTick > 90) tick(); }, 50);
  }
  function stopLoop() {
    if (raf !== null) { cancelAnimationFrame(raf); raf = null; }
    if (timer !== null) { clearInterval(timer); timer = null; }
  }
  function activate() {
    if (enabled) return;
    enabled = true;
    invalidateLayout();
    startLoop();
    if (onEnableChange) { try { onEnableChange(true); } catch { /* callback */ } }
  }

  listen(root, 'pointerdown', pointerDown);
  listen(root, 'pointermove', pointerMove);
  listen(root, 'pointerup', pointerUp);
  listen(root, 'pointercancel', pointerCancel);
  listen(root, 'lostpointercapture', pointerCancel);
  for (const name of ['contextmenu', 'dragstart', 'selectstart']) listen(root, name, (event) => event.preventDefault());
  listen(window, 'popstate', () => {
    if (!backArmed) return;
    backArmed = false;
    refresh();
    if (available && shouldTrapBack()) input.tap('touch:back', 'escape');
  });
  listen(window, 'pointerdown', (event) => {
    // A touch on the page means the page is in front, whichever focus event is late.
    blurred = false;
    if (!enabled && event.pointerType === 'touch') activate();
    if (!enabled) return;
    const wasHidden = root.hidden;
    refresh();
    // The layer was hidden when this touch landed: it is the layer's touch all the same.
    if (wasHidden && available && main.contains(event.target) && !root.contains(event.target)) pointerDown(event);
  }, { capture: true });
  listen(window, 'blur', () => { blurred = true; markDirty(); if (enabled) { reset(); refresh(); } });
  listen(window, 'focus', () => { blurred = false; markDirty(); if (enabled) refresh(); });
  listen(document, 'visibilitychange', () => {
    if (!enabled) return;
    markDirty();
    if (document.hidden) { stopLoop(); reset(); }
    refresh();
    if (!document.hidden) startLoop();
  });
  const resized = () => { invalidateLayout(); if (!enabled) return; reset(); positionBar(); backKey = ''; padKey = ''; };
  listen(window, 'resize', resized);
  listen(window, 'orientationchange', resized);
  listen(document, 'fullscreenchange', resized);
  if (window.visualViewport) listen(window.visualViewport, 'resize', resized);
  if (typeof ResizeObserver === 'function' && stage) {
    try {
      stageObserver = new ResizeObserver(() => { invalidateLayout(); barDirty = true; backKey = ''; padKey = ''; });
      stageObserver.observe(stage);
    } catch { stageObserver = null; }
  }
  listen(coarse, 'change', () => { if (coarse.matches) { activate(); refresh(); } });
  refresh();
  if (enabled) startLoop();
  return {
    isEnabled: () => enabled,
    getStickMode: () => stickMode,
    setStickMode,
    cycleStickMode,
    isSticksLocked: () => stickMode === 'locked',
    setSticksLocked,
    toggleSticksLocked: () => setSticksLocked(stickMode !== 'locked'),
    stickState: () => ({
      stickMode,
      locked: stickMode === 'locked',
      adaptive: stickMode === 'adaptive',
      enabled,
      mode,
      move: { bx: sticks.move.bx, by: sticks.move.by, x: sticks.move.x, y: sticks.move.y, held: sticks.move.pointer !== null, shown: sticks.move.el.classList.contains('is-shown'), home: stickHome(sticks.move) },
      fire: { bx: sticks.fire.bx, by: sticks.fire.by, x: sticks.fire.x, y: sticks.fire.y, held: sticks.fire.pointer !== null, shown: sticks.fire.el.classList.contains('is-shown'), home: stickHome(sticks.fire) },
    }),
    isKeyboardOpen: () => keyboard.isOpen(),
    openKeyboard: () => keyboard.open(),
    closeKeyboard: () => keyboard.close(),
    toggleKeyboard: () => keyboard.toggle(),
    isMouseMode: () => keyboard.isMouseMode(),
    setMouseMode: (on) => keyboard.setMouseMode(on),
    getMouseButton: () => keyboard.getMouseButton(),
    setMouseButton: (btn) => keyboard.setMouseButton(btn),
    keyboardState: () => keyboard.state(),
    destroy() {
      if (destroyed) return;
      destroyed = true;
      stopLoop();
      if (stageObserver) { try { stageObserver.disconnect(); } catch { /* gone */ } stageObserver = null; }
      for (const remove of listeners) remove();
      for (const key of Object.keys(art.img)) {
        const bm = art.img[key];
        if (bm && typeof bm.close === 'function') try { bm.close(); } catch { /* gone */ }
        delete art.img[key];
      }
      reset();
      keyboard.destroy();
      root.remove();
      hud.remove();
      document.documentElement.classList.remove('isaac-touch', 'isaac-touch-ready');
    },
  };
}
