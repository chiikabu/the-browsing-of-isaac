// menu_overlay.mjs -- the save-select screen's EDIT FILE menu, drawn by the
// page with the game's own art, font and sounds (page-assets/, see
// scripts/recomp/assets/page_assets.py), driven by the game's own keys.
// Round 52.
//
// The engine's Menu_Save::Update is about to show its "ARE YOU SURE?" prompt
// for the file the cursor is on; the lifted block at 0x9d9d59 asks the host
// gate first, which asks window.isaacEditFile(slot): this module opens the
// menu instead. Its entries: EXPORT FILE, IMPORT FILE, DELETE FILE, BACK.
// The FPS readout is a key, not an entry: N flips it (play.mjs), a corner
// text in the same font, remembered by this browser only. Delete asks first
// (DELETE FILE N? with NO under the cursor); YES hands the flow back to the
// engine: the page sets window.isaacEditFileDelete and presses confirm again,
// the game's own prompt comes up through the gate, and the page answers it,
// so the deletion itself runs untouched. Export and import are the
// page's saves store; the fps viewer is a corner readout in the same font.
//
// Drawing: one canvas over the game's, 960x540 (the game's 480x270 at 2x,
// pixelated), the prompt paper crop of the save-select sheet where the
// engine draws its own prompt, the Team Meat 16-bold bitmap font (BMFont v3
// binary, the atlas tinted with the strip's ink), the sheet's cursor, and
// the engine's menu sounds through the page's AudioContext.

const GAME_W = 480, GAME_H = 270, SCALE = 2;
const FINGER_CSS = 40;            // rows closer than this on screen are chosen, then confirmed
const ROW_MID = 7;                // a row's text centre below its top, in game px
const PROMPT_WAIT_MS = 3000;      // how long the engine has to take the delete through its gate
const PROMPT_SETTLE_FRAMES = 20;  // frames the engine's prompt is given before it is answered
const PROMPT_STEP_FRAMES = 8;     // frames between choosing YES on it and confirming
// the credit on the menu paper (round 87)
const CREDIT_TEXT = 'ported by chiikabu';

export function parseBmfont(buf) {
  const b = new Uint8Array(buf), dv = new DataView(buf);
  if (!(b[0] === 66 && b[1] === 77 && b[2] === 70 && b[3] === 3)) throw new Error('not a BMFont v3 binary');
  const font = { chars: new Map(), kern: new Map(), lineHeight: 0, base: 0, pages: [] };
  let i = 4;
  while (i < b.length) {
    const t = b[i], n = dv.getUint32(i + 1, true), at = i + 5;
    if (t === 2) { font.lineHeight = dv.getUint16(at, true); font.base = dv.getUint16(at + 2, true); }
    else if (t === 4) {
      for (let k = 0; k + 20 <= n; k += 20) {
        const p = at + k;
        font.chars.set(dv.getUint32(p, true), { x: dv.getUint16(p + 4, true), y: dv.getUint16(p + 6, true), w: dv.getUint16(p + 8, true), h: dv.getUint16(p + 10, true),
          xo: dv.getInt16(p + 12, true), yo: dv.getInt16(p + 14, true), xa: dv.getInt16(p + 16, true) });
      }
    } else if (t === 5) {
      for (let k = 0; k + 10 <= n; k += 10) { const p = at + k; font.kern.set(dv.getUint32(p, true) * 4294967296 + dv.getUint32(p + 4, true), dv.getInt16(p + 8, true)); }
    }
    i = at + n;
  }
  return font;
}

function tintAtlas(img, ink) {
  const c = document.createElement('canvas'); c.width = img.width; c.height = img.height;
  const g = c.getContext('2d');
  g.drawImage(img, 0, 0);
  g.globalCompositeOperation = 'source-in';
  g.fillStyle = `rgb(${ink[0]},${ink[1]},${ink[2]})`;
  g.fillRect(0, 0, c.width, c.height);
  return c;
}

// ---- the shared half: the game's own art, font and sounds -------------------
// Both menus below draw with these. opts: { assetsUrl, readAsset(name), log,
// audioContext() }. readAsset (round 70) is how a build with no server hands
// over its own files. Callers sharing the same asset source share one decoded
// copy of the sheets, tinted canvases and sounds instead of decoding four sets.
const menuAssetsByUrl = new Map();
const menuAssetsByReader = new WeakMap();
function sharedMenuPool(assetsUrl, readAsset) {
  const key = String(assetsUrl || '');
  if (typeof readAsset === 'function') {
    let byUrl = menuAssetsByReader.get(readAsset);
    if (!byUrl) { byUrl = new Map(); menuAssetsByReader.set(readAsset, byUrl); }
    if (!byUrl.has(key)) byUrl.set(key, createMenuAssetPool(assetsUrl, readAsset));
    return byUrl.get(key);
  }
  if (!menuAssetsByUrl.has(key)) menuAssetsByUrl.set(key, createMenuAssetPool(assetsUrl, null));
  return menuAssetsByUrl.get(key);
}
function createMenuAssetPool(assetsUrl, readAsset) {
  const A = { menu: null, sheet: null, paper: null, cursor: null, font: null, atlas: null, sounds: new Map() };
  const st = { ready: false, loading: null, soundsLoading: null };

  const fetchAsset = async (name, kind) => {
    let blob = null;
    if (readAsset) {
      const bytes = await readAsset(name);
      if (!bytes) throw new Error(`${name}: not in the payload`);
      if (kind === 'json') return JSON.parse(new TextDecoder().decode(bytes));
      if (kind === 'buffer') return bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + bytes.byteLength);
      blob = new Blob([bytes]);
    }
    if (!blob) {
      const r = await fetch(`${assetsUrl}/${name}`);
      if (!r.ok) throw new Error(`${name}: ${r.status}`);
      if (kind === 'json') return r.json();
      if (kind === 'buffer') return r.arrayBuffer();
      blob = await r.blob();
    }
    const url = URL.createObjectURL(blob);
    const img = new Image();
    try {
      await new Promise((res, rej) => { img.onload = res; img.onerror = () => rej(new Error(`${name}: not an image`)); img.src = url; });
    } finally {
      URL.revokeObjectURL(url);
    }
    return img;
  };
  const loadSounds = (audioContext, log) => {
    if (!A.menu || !A.menu.sounds || A.sounds.size > 0 || st.soundsLoading) return st.soundsLoading || Promise.resolve();
    const ctx = audioContext && audioContext();
    if (!ctx) return Promise.resolve();
    st.soundsLoading = (async () => {
      for (const [role, file] of Object.entries(A.menu.sounds)) {
        try { A.sounds.set(role, await ctx.decodeAudioData(await fetchAsset(file, 'buffer'))); } catch (e) { log(`[menu] sound ${file}: ${e.message}`); }
      }
    })().finally(() => { st.soundsLoading = null; });
    return st.soundsLoading;
  };
  const load = (audioContext, log) => {
    if (!st.loading) {
      st.loading = (async () => {
        A.menu = await fetchAsset('menu.json', 'json');
        [A.sheet, A.paper, A.cursor, A.atlasImg] = await Promise.all([
          fetchAsset(A.menu.sheet, 'image'), fetchAsset(A.menu.paper, 'image'), fetchAsset(A.menu.cursor, 'image'), fetchAsset(A.menu.font.png, 'image')]);
        A.font = parseBmfont(await fetchAsset(A.menu.font.fnt, 'buffer'));
        A.atlas = tintAtlas(A.atlasImg, A.menu.colours.ink);
        A.atlasLight = tintAtlas(A.atlasImg, [140, 120, 120]);
        A.atlasWhite = tintAtlas(A.atlasImg, [255, 255, 255]);
        // the hint papers' blank sheet (a build without it simply has no tags)
        if (A.menu.widget) { try { A.widget = await fetchAsset(A.menu.widget, 'image'); } catch (e) { log(`[menu] ${e.message}`); } }
        // Repentance+ Steam Online Lobby cards & 36 character portraits (R37 #28)
        if (A.menu.online && A.menu.online.sheet && A.menu.online.chars) {
          try {
            [A.onlineSheet, A.onlineChars] = await Promise.all([
              fetchAsset(A.menu.online.sheet, 'image'),
              fetchAsset(A.menu.online.chars, 'image'),
            ]);
          } catch (e) { log(`[menu] online art: ${e.message}`); }
        }
        st.ready = true;
      })().catch((e) => { log(`[menu] assets: ${e.message}`); st.loading = null; throw e; });
    }
    // the sounds decode lazily on the first open (the AudioContext exists once the engine runs)
    return st.loading.then(() => loadSounds(audioContext, log));
  };
  // text in the font at game scale: returns the width drawn (game px)
  const measure = (text) => { let w = 0, prev = null; for (const ch of text) { const c = A.font.chars.get(ch.codePointAt(0)); if (!c) { w += 6; prev = null; continue; } if (prev !== null) w += A.font.kern.get(prev * 4294967296 + ch.codePointAt(0)) || 0; w += c.xa; prev = ch.codePointAt(0); } return w; };
  const drawText = (ctx, text, x, y, atlas) => {
    let cx = x, prev = null;
    for (const ch of text) {
      const cp = ch.codePointAt(0), c = A.font.chars.get(cp);
      if (!c) { cx += 6; prev = null; continue; }
      if (prev !== null) cx += A.font.kern.get(prev * 4294967296 + cp) || 0;
      ctx.drawImage(atlas, c.x, c.y, c.w, c.h, (cx + c.xo) * SCALE, (y + c.yo) * SCALE, c.w * SCALE, c.h * SCALE);
      cx += c.xa; prev = cp;
    }
    return cx - x;
  };
  // a line clipped to a width, with an ellipsis where it was cut
  const clip = (text, width) => {
    if (measure(text) <= width) return text;
    let t = text;
    while (t.length > 1 && measure(t + '...') > width) t = t.slice(0, -1);
    return t + '...';
  };
  const surface = (stage, id, w, h) => {
    const el = document.createElement('canvas');
    el.id = id;
    el.width = w; el.height = h;
    el.style.cssText = 'position:absolute;inset:0;width:100%;height:100%;pointer-events:none;image-rendering:pixelated;image-rendering:crisp-edges;';
    el.hidden = true;
    stage.appendChild(el);
    const ctx = el.getContext('2d');
    ctx.imageSmoothingEnabled = false;
    return { el, ctx };
  };
  return { A, st, load, loadSounds, measure, drawText, clip, surface };
}
function menuAssets(opts) {
  const log = opts.log || (() => {});
  const pool = sharedMenuPool(opts.assetsUrl, opts.readAsset);
  const { A, st, measure, drawText, clip, surface } = pool;
  const load = () => pool.load(opts.audioContext, log);
  const play = (role) => {
    try {
      const ctx = opts.audioContext && opts.audioContext();
      if (!ctx) return;
      const buf = A.sounds.get(role);
      if (!buf) { if (st.ready) pool.loadSounds(opts.audioContext, log); return; }
      const src = ctx.createBufferSource(); src.buffer = buf; src.connect(ctx.destination);
      src.onended = () => { try { src.disconnect(); } catch {} };
      src.start();
    } catch (e) { /* sound is decoration */ }
  };
  return { A, load, play, measure, drawText, clip, surface, isReady: () => st.ready };
}

export function acquireMenuAssets(opts) { return menuAssets(opts); }

export function createEditFileMenu(opts) {
  // opts: { stage, canvas, assetsUrl, readAsset(name), audioContext(), actions: { export(slot), import(slot), delete(slot) }, injectKey(name, down), log }
  // readAsset (round 70) is how a build with no server hands over its own files
  const { stage, canvas, assetsUrl, readAsset, actions, injectKey } = opts;
  const log = opts.log || (() => {});
  const state = { open: false, slot: 0, cursor: 0, message: null, fps: null, speed: null, fpsText: '', fpsOn: false, closing: false, creditOn: false, confirm: false };
  const M = menuAssets(opts);
  const { A, load, play, measure, drawText } = M;
  // Off on every load. N flips it for this visit only: it used to be remembered,
  // so one press left a readout over the game for good.

  const overlay = document.createElement('canvas');
  overlay.id = 'menu-overlay';
  overlay.width = GAME_W * SCALE; overlay.height = GAME_H * SCALE;
  overlay.style.cssText = 'position:absolute;inset:0;width:100%;height:100%;pointer-events:none;image-rendering:pixelated;image-rendering:crisp-edges;';
  overlay.hidden = true;
  stage.appendChild(overlay);
  const g = overlay.getContext('2d');
  g.imageSmoothingEnabled = false;

  const fpsEl = document.createElement('canvas');
  fpsEl.id = 'fps-viewer';
  fpsEl.width = 120 * SCALE; fpsEl.height = 28 * SCALE;
  fpsEl.style.cssText = 'position:absolute;left:1%;top:1.5%;width:12.5%;height:auto;pointer-events:none;image-rendering:pixelated;image-rendering:crisp-edges;';
  fpsEl.hidden = true;
  stage.appendChild(fpsEl);

  // Round 87: the credit, bottom-left of the picture, in the game's own font --
  // on the menu paper and nowhere else. #stage is the 16:9 picture itself and
  // the canvas fills it, so the letterbox is outside this box: 1% from the left
  // edge here is 1% into the game, not into the black.
  // CREDIT_ZOOM is the only knob: 1 is the size of the game's own menu text,
  // which reads as loud for a credit. The canvas keeps its game-pixel geometry
  // either way -- only the box it is shown in shrinks, so the text stays crisp.
  const CREDIT_W = 200, CREDIT_H = 28, CREDIT_ZOOM = 0.72;   // game px, and the size it is shown at
  const creditEl = document.createElement('canvas');
  creditEl.id = 'credit';
  creditEl.width = CREDIT_W * SCALE; creditEl.height = CREDIT_H * SCALE;
  creditEl.style.cssText = `position:absolute;left:1%;bottom:1.2%;width:${(CREDIT_W / GAME_W * 100 * CREDIT_ZOOM).toFixed(2)}%;`
    + 'height:auto;pointer-events:none;image-rendering:pixelated;image-rendering:crisp-edges;';
  creditEl.hidden = true;
  stage.appendChild(creditEl);

  // MODS is here because the import row in the game's own list is a mod, and a
  // mod loaded makes the run a modded one. This menu is the page's already.
  const items = () => (actions.mods ? ['EXPORT FILE', 'IMPORT FILE', 'DELETE FILE', 'MODS', 'BACK']
                                    : ['EXPORT FILE', 'IMPORT FILE', 'DELETE FILE', 'BACK']);
  // the FPS readout is a key, not a setting: N flips it (play.mjs), this browser remembers it
  const toggleFps = () => {
    state.fpsOn = !state.fpsOn;
    if (fpsEl.hidden === state.fpsOn) fpsEl.hidden = !state.fpsOn;
    if (state.fpsOn && !M.isReady()) load().then(() => { if (fpsEl.hidden === state.fpsOn) fpsEl.hidden = !state.fpsOn; if (state.fpsOn) drawFps(); }).catch(() => {});
    else if (state.fpsOn) drawFps();
    return state.fpsOn;
  };
  // DELETE FILE asks first, here, NO under the cursor: the rows become NO and
  // YES on the same paper.
  const rows = () => (state.confirm ? ['NO', 'YES'] : items());
  // the seed paper (blank) where the engine draws its own prompt, the prompt
  // paper's width and taller by however many entries there are: a title, the
  // rows at LINE_H, and room under them for the message
  const LINE_H = 17;
  const paper = () => {
    const R = A.menu.rects, [px, py0] = R.prompt_at, [, , sw, sh0] = R.prompt_paper;
    return { x: px, y: py0 - 12, w: sw, h: sh0 + 24 + (items().length - 4) * LINE_H, top: py0 - 12 + 40 };
  };
  const draw = () => {
    if (!state.open || !M.isReady()) return;
    const R = A.menu.rects, P = paper(), sw = P.w, sh = P.h, px = P.x, py = P.y;
    g.clearRect(0, 0, overlay.width, overlay.height);
    g.drawImage(A.paper, 0, 0, A.paper.width, A.paper.height, px * SCALE, py * SCALE, sw * SCALE, sh * SCALE);
    const title = state.confirm ? `DELETE FILE ${state.slot + 1}?` : `FILE ${state.slot + 1}`;
    drawText(g, title, px + (sw - measure(title)) / 2, py + 10, A.atlas);
    const list = rows();
    const lineH = LINE_H, top = P.top;
    list.forEach((label, i) => {
      const y = top + i * lineH, w = measure(label), x = px + (sw - w) / 2;
      drawText(g, label, x, y, i === state.cursor ? A.atlas : A.atlasLight);
      if (i === state.cursor) {
        const [cx, cy, cw, ch] = R.cursor;
        g.drawImage(A.sheet, cx, cy, cw, ch, (x - cw - 4) * SCALE, (y - 4) * SCALE, cw * SCALE, ch * SCALE);
      }
    });
    // the question's warning sits under its two rows, on the paper's face
    if (state.confirm) drawText(g, 'THERE IS NO UNDO', px + (sw - measure('THERE IS NO UNDO')) / 2, top + 2 * lineH + 10, A.atlas);
    else if (state.message) drawText(g, state.message, px + (sw - measure(state.message)) / 2, py + sh - 24, A.atlas);
  };
  let fpsCtx = null;
  const drawFps = () => {
    if (!M.isReady()) return;
    const text = state.fps == null ? '' : readoutText(state.fps, state.speed);
    if (text === state.fpsText) return;
    state.fpsText = text;
    const gg = fpsCtx || (fpsCtx = fpsEl.getContext('2d'));
    gg.imageSmoothingEnabled = false;
    gg.clearRect(0, 0, fpsEl.width, fpsEl.height);
    if (!text) return;
    // the number (and the game's speed when it runs slow), white, in the game's font, a dark shadow a
    // pixel down-right for the light rooms
    drawText(gg, text, 3, 3, A.atlas);
    drawText(gg, text, 2, 2, A.atlasWhite);
  };

  // The screen the engine says is up: play.mjs reads MenuManager+0x40 out of
  // guest memory and hands it over. 3 is the menu paper -- NEW RUN / CONTINUE /
  // ONLINE / CHALLENGES / STATS / OPTIONS -- and the credit follows the rows
  // off it: 7 challenges, 9 stats, 10 options, 19 online. Not 5 (a run), not
  // 16 (the mods sheet), not -1 (the intro, before the manager exists).
  const CREDIT_ON = new Set([3, 7, 9, 10, 19]);
  const drawCredit = () => {
    if (!M.isReady()) return;
    const gg = creditEl.getContext('2d');
    gg.imageSmoothingEnabled = false;
    gg.clearRect(0, 0, creditEl.width, creditEl.height);
    // a dark shadow a pixel down-right, then the white: the same two passes the
    // fps readout uses, so it sits on light paper and dark rooms alike
    drawText(gg, CREDIT_TEXT, 3, 3, A.atlas);
    drawText(gg, CREDIT_TEXT, 2, 2, A.atlasWhite);
  };
  const setScreen = (id) => {
    const want = CREDIT_ON.has(id | 0);
    if (want === state.creditOn) return;
    state.creditOn = want;
    if (!want) { creditEl.hidden = true; return; }
    if (!M.isReady()) { load().then(() => { if (state.creditOn) { creditEl.hidden = false; drawCredit(); } }).catch(() => {}); return; }
    creditEl.hidden = false;
    drawCredit();
  };

  const open = async (slot) => {
    if (state.open) return;
    state.slot = slot; state.cursor = 0; state.message = null; state.open = true; state.closing = false; state.confirm = false;
    try { await load(); } catch (e) { state.open = false; return; }
    if (!state.open) return;
    overlay.hidden = false;
    play('open');
    draw();
    log(`[menu] EDIT FILE open for file ${slot + 1}`);
  };
  const close = (sound) => {
    if (!state.open) return;
    state.open = false; overlay.hidden = true;
    if (sound) play(sound);
    log('[menu] EDIT FILE closed');
  };
  const press = (name) => { injectKey(name, true); setTimeout(() => injectKey(name, false), 80); };
  // YES: the engine's own prompt and deletion run untouched. The gate lets the
  // prompt through for the slot the page names and consumes the name; once it
  // has, the prompt is up, and its confirm is pressed for the player (the
  // question was asked here). A gate that never asks deletes nothing.
  const deleteSlot = () => {
    const slot = state.slot;
    play('delete');
    close(null);
    log(`[menu] DELETE FILE ${slot + 1}: yes`);
    window.isaacEditFileDelete = slot;
    press('enter');
    const asked = Date.now();
    const answer = () => {
      if (window.isaacEditFileDelete === slot) {
        if (Date.now() - asked < PROMPT_WAIT_MS) { setTimeout(answer, 30); return; }
        window.isaacEditFileDelete = -1;
        log('[menu] the engine did not ask; nothing deleted');
        return;
      }
      // The prompt reads ARE YOU SURE? over YES and NO, with NO chosen: its
      // paper takes a few frames to come up before it listens, then Left
      // chooses YES and confirm answers it.
      const after = (frames, then) => {
        const from = window.isaacFrame || 0, since = Date.now();
        const wait = () => {
          if ((window.isaacFrame || 0) - from < frames && Date.now() - since < 4000) { setTimeout(wait, 30); return; }
          then();
        };
        wait();
      };
      after(PROMPT_SETTLE_FRAMES, () => { press('left'); after(PROMPT_STEP_FRAMES, () => press('enter')); });
    };
    setTimeout(answer, 30);
  };
  const select = async () => {
    const label = rows()[state.cursor];
    if (state.confirm) {
      if (label === 'YES') { state.confirm = false; deleteSlot(); return; }
      cancelConfirm();
      return;
    }
    if (label === 'BACK') { close('back'); return; }
    if (label === 'MODS') { play('select'); close(null); actions.mods(); return; }
    if (label === 'DELETE FILE') {
      state.confirm = true; state.cursor = 0; state.message = null;
      play('select');
      draw();
      return;
    }
    const exporting = label === 'EXPORT FILE';
    play('select');
    state.message = exporting ? 'EXPORTING...' : 'CHOOSE A FILE...';
    log(`[menu] ${label} for file ${state.slot + 1}`);
    draw();
    try {
      const r = await (exporting ? actions.export(state.slot) : actions.import(state.slot));
      state.message = r || (exporting ? 'EXPORTED' : 'IMPORTED');
    } catch (e) { state.message = (e && e.message ? e.message : 'FAILED').toUpperCase().slice(0, 28); }
    log(`[menu] ${state.message}`);
    draw();
  };
  // NO, or back: the file's own rows again, the cursor on DELETE FILE
  const cancelConfirm = () => {
    state.confirm = false;
    state.cursor = Math.max(0, items().indexOf('DELETE FILE'));
    play('back');
    draw();
  };
  const back = () => { if (state.confirm) cancelConfirm(); else close('back'); };
  const onKey = (ev, down) => {
    if (!state.open) return false;
    // key-ups always reach the engine: the confirm that opened this menu went
    // down in the engine's eyes, and its release must follow (a held confirm
    // would swallow the press the Delete entry makes for the player)
    if (!down) return false;
    const code = ev.code, n = rows().length;
    if (code === 'ArrowUp' || code === 'KeyW') { state.cursor = (state.cursor + n - 1) % n; play('move'); draw(); }
    else if (code === 'ArrowDown' || code === 'KeyS') { state.cursor = (state.cursor + 1) % n; play('move'); draw(); }
    else if (code === 'Enter' || code === 'Space' || code === 'KeyE') { select(); }
    else if (code === 'Escape' || code === 'Backspace') { back(); }
    return true;
  };
  // A tap or a click at game (gx, gy): the row it is for, the nearest within
  // half a row's reach; -1 between rows or on the paper; 'outside' off it.
  const hit = (gx, gy) => {
    if (!state.open || !M.isReady()) return -1;
    const P = paper();
    if (gx < P.x - 12 || gx >= P.x + P.w + 12 || gy < P.y - 12 || gy >= P.y + P.h + 12) return 'outside';
    let best = -1, distance = Infinity;
    rows().forEach((_, i) => { const d = Math.abs(gy - (P.top + i * LINE_H + ROW_MID)); if (d < distance) { best = i; distance = d; } });
    return distance <= LINE_H * 0.75 ? best : -1;
  };
  // A tap on row i: a mouse, or a finger on rows it can tell apart, does it at
  // once; rows closer than a fingertip are chosen first and done by a second
  // tap on the chosen row. cssPerGamePx is how large the game is drawn.
  const tapRow = (i, cssPerGamePx = Infinity) => {
    const n = rows().length;
    if (!state.open || !(i >= 0 && i < n)) return;
    if (i !== state.cursor && LINE_H * cssPerGamePx < FINGER_CSS) { state.cursor = i; play('move'); draw(); return; }
    state.cursor = i;
    select();
  };

  return {
    open, close, onKey, draw, toggleFps,
    isOpen: () => state.open,
    message: () => state.message,
    fpsViewer: () => state.fpsOn,
    // what the menu is showing, so a driver can walk to a row by name rather
    // than by counting presses (the entries are not always the same four)
    rows: () => rows(),
    current: () => rows()[state.cursor] || null,
    confirming: () => state.confirm,
    hit, tapRow, back,
    setFps: (fps, speed = null) => {
      state.fps = fps; state.speed = speed;
      if (!state.fpsOn) return;
      if (!M.isReady()) load().then(() => { if (!state.fpsOn) return; if (fpsEl.hidden) fpsEl.hidden = false; drawFps(); }).catch(() => {});
      else { if (fpsEl.hidden) fpsEl.hidden = false; drawFps(); }
    },
    // the screen the engine is on, so the credit knows whether to be there
    setScreen,
    creditShown: () => state.creditOn,
    preload: load,
    element: overlay,
  };
}

// ---- a hint paper, like the game's own PRESS TAB TO ... papers ------------------
// seedwidget.png's paper leans: its top edge climbs 20 px over 120, and its face
// is about 124x46 game px around (69, 39) of the widget rect.
export const TAG_TILT = Math.atan2(20, 120), TAG_FACE = [69, 39], TAG_ROOM = [104, 40];
// How the lines go on it: a common zoom (at most 4/5 of the menu font) that fits
// the widest line and the stack into the face's room, and the first line's top
// relative to the face's centre so the glyphs' ink is centred.
export function tagLayout(lines, measure, font) {
  const pitch = 18;
  let lo = Infinity, hi = -Infinity;
  for (const text of lines) for (const ch of text) {
    const c = font && font.chars.get(ch.codePointAt(0));
    if (c) { lo = Math.min(lo, c.yo); hi = Math.max(hi, c.yo + c.h); }
  }
  if (!Number.isFinite(lo)) { lo = 0; hi = pitch; }
  const wide = Math.max(1, ...lines.map((t) => measure(t)));
  const tall = (lines.length - 1) * pitch + (hi - lo);
  const zoom = Math.min(0.8, TAG_ROOM[0] / wide, TAG_ROOM[1] / tall);
  return { zoom, pitch, top: -((lines.length - 1) * pitch + lo + hi) / 2, wide, tall };
}
// The blank widget paper the game's menus print their hints on (seedwidget.png),
// with two lines of our own in the menu font. opts: { stage, assetsUrl, readAsset,
// audioContext, log, at: [x, y] (game px), lines: () => [first, second] }.
export function createMenuTag(opts) {
  const M = menuAssets(opts);
  const { A, load, measure, drawText } = M;
  const { el, ctx } = M.surface(opts.stage, opts.id || 'menu-tag', GAME_W * SCALE, GAME_H * SCALE);
  const st = { shown: false, key: '' };
  const atPos = () => (typeof opts.at === 'function' ? opts.at() : opts.at);
  const rect = () => { const [w, h] = A.menu && A.menu.rects.widget ? A.menu.rects.widget.slice(2) : [144, 96]; const [x, y] = atPos(); return { x, y, w, h }; };
  const draw = () => {
    if (!st.shown || !M.isReady() || !A.widget) { if (!el.hidden) el.hidden = true; return; }
    const [x, y] = atPos();
    const lines = opts.lines(), key = `${x}:${y}|${lines.join('|')}`;
    if (el.hidden) el.hidden = false;
    if (key === st.key) return;
    st.key = key;
    const [sx, sy, sw, sh] = A.menu.rects.widget;
    ctx.clearRect(0, 0, el.width, el.height);
    ctx.drawImage(A.widget, sx, sy, sw, sh, x * SCALE, y * SCALE, sw * SCALE, sh * SCALE);
    // The paper leans (its top edge climbs 20 px over 120) and its face is about
    // 124x46 around (69, 39): the words lean with it, centred on the face, the
    // game's own hint papers' way, small enough that the widest fits with room.
    const { zoom, top, pitch } = tagLayout(lines, measure, A.font);
    ctx.save();
    ctx.translate((x + TAG_FACE[0]) * SCALE, (y + TAG_FACE[1]) * SCALE);
    ctx.rotate(TAG_TILT);
    ctx.scale(zoom, zoom);
    ctx.imageSmoothingEnabled = true;
    lines.forEach((text, i) => drawText(ctx, text, -measure(text) / 2, top + i * pitch, A.atlas));
    ctx.restore();
  };
  return {
    // the screen the engine is on; `when(id)` decides
    setShown(on) {
      const next = !!on;
      if (!next && !st.shown) return;
      st.shown = next;
      if (st.shown && !M.isReady()) { load().then(draw).catch(() => {}); return; }
      draw();
    },
    hit: (gx, gy) => st.shown && !el.hidden && gx >= rect().x && gx < rect().x + rect().w && gy >= rect().y && gy < rect().y + rect().h,
    play: (role) => M.play(role),
    element: el,
  };
}

// ---- a paper menu of arbitrary rows (round 76) --------------------------------
// The mods menus use this. opts: { stage, assetsUrl, readAsset, audioContext,
// log }. open(model, { onKey }) takes a function returning the model, so the
// caller can change what it shows and call redraw().
export function createPaperMenu(opts) {
  const M = menuAssets(opts);
  const { A, load, play, measure, drawText, clip } = M;
  const log = opts.log || (() => {});
  const { el: overlay, ctx: g } = M.surface(opts.stage, 'paper-menu', GAME_W * SCALE, GAME_H * SCALE);
  const st = { open: false, cursor: 0, top: 0, model: null, get: null, onKey: null };

  // Everything below is in game pixels (480x270) and comes off the font: a row
  // is one line of it, and the panel is the header, the rows and the two lines
  // under them. PAD is the paper's own torn margin, which nothing is drawn in.
  // The paper is a torn sheet with a soft edge, so the margin the text keeps is
  // wider than the rect it is drawn into -- SIDE at the sides, TAIL under the
  // last line, both found by looking at it.
  // Round 84: the sheet is torn, and its right corner is torn further in than its
  // left, so anything right-aligned to SIDE sat on the tear or past it -- the
  // browser's "3/33" was drawn outside the paper entirely. RIGHT is the margin
  // that side keeps; it is wider than SIDE by exactly what the tear takes.
  const PANEL_W = 392, PAD = 16, SIDE = 26, RIGHT = 46, TAIL = 30, MAX_ROWS = 7;
  const metrics = () => {
    const lh = Math.max(12, (A.font && A.font.lineHeight) || 16);
    const head = PAD + lh + 4;
    const foot = lh * 2 + TAIL;
    return { lh, head, foot };
  };
  const rowsOf = () => (st.model && st.model.rows) || [];
  const visible = () => {
    const { lh } = metrics();
    return Math.max(1, Math.min(MAX_ROWS, rowsOf().length, Math.floor((GAME_H - 24 - metrics().head - metrics().foot) / lh)));
  };

  const draw = () => {
    if (!st.open || !M.isReady()) return;
    const rows = rowsOf(), { lh, head, foot } = metrics();
    const hasSearch = !!(st.model && st.model.search !== undefined && st.model.search !== null);
    const span = visible();
    const panelH = head + (hasSearch ? lh : 0) + span * lh + foot + PAD;
    const px = Math.round((GAME_W - PANEL_W) / 2), py = Math.round((GAME_H - panelH) / 2);
    g.clearRect(0, 0, overlay.width, overlay.height);
    g.drawImage(A.paper, 0, 0, A.paper.width, A.paper.height, px * SCALE, py * SCALE, PANEL_W * SCALE, panelH * SCALE);

    const title = (st.model && st.model.title) || '';
    drawText(g, title, px + (PANEL_W - measure(title)) / 2, py + PAD, A.atlas);
    // Round 84: there was a "3/33" up here beside the title. The sheet's top-right
    // corner is torn away, so it was drawn on nothing and read as a number
    // floating outside the menu -- and the list already says how long it is on the
    // line at the bottom.
    const n = rows.length;

    let top = py + head;
    if (hasSearch) {
      const q = st.model.search ? `> ${st.model.search}` : `> ${st.model.searchHint || ''}`;
      drawText(g, clip(q, PANEL_W - SIDE * 2), px + SIDE, top, st.model.search ? A.atlas : A.atlasLight);
      top += lh;
    }
    // the window of rows around the cursor
    if (st.cursor < st.top) st.top = st.cursor;
    if (st.cursor >= st.top + span) st.top = st.cursor - span + 1;
    if (st.top > Math.max(0, n - span)) st.top = Math.max(0, n - span);
    if (st.top < 0) st.top = 0;
    const [cx, cy, cw, ch] = A.menu.rects.cursor;
    const textX = px + SIDE + 10;
    for (let i = st.top; i < Math.min(n, st.top + span); i++) {
      const row = rows[i], y = top + (i - st.top) * lh;
      const noteW = row.note ? measure(row.note) : 0;
      const label = clip(row.label, PANEL_W - SIDE - RIGHT - 14 - (noteW ? noteW + 10 : 0));
      drawText(g, label, textX, y, i === st.cursor ? A.atlas : (row.dim ? A.atlasLight : A.atlas));
      if (row.note) drawText(g, row.note, px + PANEL_W - RIGHT - noteW, y, A.atlasLight);
      if (i === st.cursor) g.drawImage(A.sheet, cx, cy, cw, ch, (textX - cw - 3) * SCALE, (y + (lh - ch) / 2 - 2) * SCALE, cw * SCALE, ch * SCALE);
    }
    const msg = st.model && st.model.message;
    const footY = py + panelH - TAIL - lh;
    // The two lines under the list: a message first, else the row's own words
    // (a mod's description), else the footer hint.
    const detail = rows[st.cursor] && rows[st.cursor].detail;
    const lines = msg ? [msg, st.model.footer || ''] : detail ? wrap(detail, PANEL_W - SIDE * 2, 2) : ['', (st.model && st.model.footer) || ''];
    if (lines[0]) drawText(g, clip(lines[0], PANEL_W - SIDE * 2), px + SIDE, footY - lh, msg ? A.atlas : A.atlasLight);
    if (lines[1]) drawText(g, clip(lines[1], PANEL_W - SIDE * 2), px + SIDE, footY, A.atlasLight);
    geom = { px, py, h: panelH, lh, rowsY: top, span, searchY: hasSearch ? top - lh : null };
  };
  let geom = null;
  // Words into lines no wider than `width`; the last line ends in ... if the words run out of room.
  const wrap = (text, width, max) => {
    const words = String(text).toUpperCase().replace(/\s+/g, ' ').trim().split(' ');
    const lines = [];
    let line = '';
    for (const word of words) {
      const next = line ? `${line} ${word}` : word;
      if (measure(next) <= width) { line = next; continue; }
      if (line) lines.push(line);
      line = word;
      if (lines.length === max) break;
    }
    if (lines.length < max && line) lines.push(line);
    if (lines.length === max && words.join(' ').length > lines.join(' ').length) lines[max - 1] = clip(lines[max - 1] + ' ...', width);
    return lines.concat(['', '']).slice(0, max);
  };
  // Where a tap at game (x, y) lands: { row }, { search }, { outside } or {}.
  const hit = (gx, gy) => {
    if (!st.open || !st.model || !geom) return null;
    if (gx < geom.px || gx >= geom.px + PANEL_W || gy < geom.py || gy >= geom.py + geom.h) return { outside: true };
    if (geom.searchY !== null && gy >= geom.searchY && gy < geom.searchY + geom.lh) return { search: true };
    const i = st.top + Math.floor((gy - geom.rowsY) / geom.lh);
    if (gy >= geom.rowsY && i < Math.min(rowsOf().length, st.top + geom.span)) return { row: i };
    return {};
  };
  // A tapped row: the first tap points at it, the second does it.
  const tapRow = (i) => {
    if (!st.open || !st.model) return;
    const row = rowsOf()[i];
    if (!row) return;
    if (i !== st.cursor) { st.cursor = i; play('move'); redraw(); return; }
    if (row.action) { play('select'); Promise.resolve(row.action()).then(redraw, redraw); }
  };

  const redraw = () => { st.model = st.get ? st.get() : st.model; draw(); };

  const open = async (get, o) => {
    st.get = get; st.onKey = (o && o.onKey) || null; st.onClose = (o && o.onClose) || null;
    st.cursor = 0; st.top = 0; st.model = null;
    // The art is fetched, and on a served page that takes long enough for a key
    // to arrive in between. Nothing calls itself open until it has rows to show:
    // a keypress in the gap would have found an empty list and done nothing.
    try { await load(); } catch (e) { log(`[mods] the menu art: ${e.message}`); return; }
    st.open = true;
    overlay.hidden = false;
    play('open');
    redraw();
  };
  const close = (sound) => {
    if (!st.open) return;
    st.open = false; overlay.hidden = true;
    if (sound) play(sound);
    if (st.onClose) st.onClose();
  };
  const onKey = (ev, down) => {
    if (!st.open) return false;
    if (!down) return true;                      // the menu owns the keys while it is up
    if (!st.model) return true;                  // drawn but not yet filled: swallow, do not guess
    const rows = rowsOf(), n = rows.length;
    const code = ev.code;
    if (st.onKey && st.onKey(code, ev.key)) return true;
    if (code === 'ArrowUp' || code === 'KeyW') { if (n) { st.cursor = (st.cursor + n - 1) % n; play('move'); redraw(); } }
    else if (code === 'ArrowDown' || code === 'KeyS') { if (n) { st.cursor = (st.cursor + 1) % n; play('move'); redraw(); } }
    else if (code === 'Enter' || code === 'Space') {
      const row = rows[st.cursor];
      if (row && row.action) { play('select'); Promise.resolve(row.action()).then(redraw, redraw); }
    } else if (code === 'Escape' || code === 'Backspace') { close('back'); }
    return true;
  };
  return {
    open, close, onKey, redraw, hit, tapRow,
    isOpen: () => st.open,
    currentRow: () => rowsOf()[st.cursor] || null,
    cursor: () => st.cursor,
    element: () => overlay,
    preload: load,
  };
}

// ---- what the FPS readout says ------------------------------------------------
//
// The number alone was the frames the game handed to the browser in the last
// second. That stays high while the game itself falls behind: the game steps
// its logic 30 times a second and draws twice per step, so a step that takes
// 40 ms still gives 50 "fps" while everything on screen moves at 83% of its
// speed. The readout therefore also says how fast the game is running, when
// it is not running at full speed: "50 83%".
//
// ticks: the game's logic counter (Game+0x264f8), 30 a second at full speed.
// It stands still in menus and while paused, and for part of a second across
// a room change, so a low second counts only once the one before it was low
// too, and a second without a single step says nothing.

export const TICKS_PER_SECOND = 30;
export const SLOW_BELOW = 0.95;

// One sample per second. `state` is the caller's own object, kept between calls
// ({} to begin with); returns { fps, speed } with speed null when there is
// nothing to say (not in a run, paused, or running at full speed).
export function sampleReadout(state, { frames, ticks, ms }) {
  const dt = ms - (state.ms ?? ms);
  const out = { fps: null, speed: null };
  if (state.ms != null && dt > 0) {
    out.fps = (frames - state.frames) * 1000 / dt;
    // (a counter that went back, a new run's, gives a negative count: nothing is said)
    const stepped = ticks != null && state.ticks != null ? ticks - state.ticks : 0;
    const speed = stepped > 0 ? Math.min(1, stepped * 1000 / dt / TICKS_PER_SECOND) : null;
    const low = speed != null && speed < SLOW_BELOW;
    if (low && state.low) out.speed = speed;
    state.low = low;
  }
  state.ms = ms; state.frames = frames; state.ticks = ticks;
  return out;
}

// "58", or "50 83%" when the game is running slow
export function readoutText(fps, speed) {
  if (fps == null) return '';
  const n = `${Math.round(fps)}`;
  return speed == null ? n : `${n} ${Math.round(speed * 100)}%`;
}

// ---- the OPTIONS list's console row: its two decisions, apart from the game (round 125) ----
//
// The row's value (the game's StreamerMode byte, which the row toggles) and the console's
// switch (EnableDebugConsole) are kept equal by play.mjs, which looks at both five times a
// second and asks here what to do. `st` is what was seen last: { seen, console, row }.
//   first sight            the row takes the console's value (options.ini is trusted for the
//                          console's), nothing is stored
//   the row changed        the player turned it: the console follows, and the choice is stored
//   the console changed    something else set it (a mod's Options.DebugConsoleEnabled): the
//                          row follows, nothing is stored
// Both changed at once: the row wins (it is the one a player's hand is on).
// Returns { write: null | { name: 'streamer' | 'console', value }, store: null | boolean }.
export function consoleRowStep(st, con, row) {
  if (typeof con !== 'boolean' || typeof row !== 'boolean') return { write: null, store: null };
  if (!st.seen) {
    st.seen = true; st.console = con; st.row = con;
    return { write: row !== con ? { name: 'streamer', value: con } : null, store: null };
  }
  if (row !== st.row) {
    st.row = row; st.console = row;
    return { write: con !== row ? { name: 'console', value: row } : null, store: row };
  }
  if (con !== st.console) {
    st.console = con; st.row = con;
    return { write: { name: 'streamer', value: con }, store: null };
  }
  return { write: null, store: null };
}
// The frames of the row's animation, as read from the game, against what they are expected
// to be: 'swap' when every one holds the game's own values or already the new ones and at
// least one is still the game's, 'done' when all are the new ones, 'differs' otherwise
// (another build, another sprite: nothing is to be written).
export function rowFramesState(have, frames) {
  const same = (a, b) => Array.isArray(a) && a.length === b.length && a.every((v, i) => v === b[i]);
  let old = 0;
  for (let i = 0; i < frames.length; i++) {
    if (same(have[i], frames[i].was)) old++;
    else if (!same(have[i], frames[i].now)) return 'differs';
  }
  return old ? 'swap' : 'done';
}

// ---- the files the page keeps for the game: two small readers -------------------
//
// What a file handed to IMPORT FILE is, by its first bytes and not by its name
// (a phone's picker lets any file through, and may rename what it hands over):
// the game's saved progress begins "ISAACNGSAVE0" (0x00b7ab6c "ISAACNGSAVE09R  "
// and the older versions its loader still reads), a saved run "ISAACNG_GSR"
// (0x00b7f218). Anything else is not a save, and is not written over one.
const startsWith = (bytes, text) => {
  if (!bytes) return false;
  for (let i = 0; i < text.length; i++) if (bytes[i] !== text.charCodeAt(i)) return false;   // past a short file's end: undefined, no match
  return true;
};
export function saveFileKind(bytes) {
  if (startsWith(bytes, 'ISAACNGSAVE0')) return 'persistentgamedata';
  if (startsWith(bytes, 'ISAACNG_GSR')) return 'gamestate';
  return null;
}

// Saved suspended-run files (gamestate*.dat / rep+rerunstate*.dat) vs persistent
// save progress (persistentgamedata*.dat, save_backups/*, options.ini). Used by
// the crash recovery button (issue #31) so a corrupt modded run can be cleared
// without losing persistent save progress.
export function isRunSaveKey(key, src = '') {
  const name = String(src || key || '').replace(/\\/g, '/');
  return /(^|\/)(rep_)?(gamestate|rep\+rerunstate|rerunstate)\d*\.dat$/i.test(name);
}

// options.ini, one option: its value as the file has it (the last line that sets
// it, as a reader that takes each line in turn ends up with), or null.
const iniLine = (name) => new RegExp(`^[ \\t]*${name}[ \\t]*=[ \\t]*([^\\r\\n]*?)[ \\t]*$`, 'gm');
export function getIniOption(text, name) {
  let value = null;
  for (const m of String(text || '').matchAll(iniLine(name))) value = m[1];
  return value;
}
// ...and the file with that option set: every line that sets it is rewritten (a
// file with the line twice must not keep an old value in the second), a file
// without it gains the line right under [Options] (or at its end when it has no
// such header), and the line endings the file uses are kept. The same string
// comes back when nothing changes, so a caller can tell there is nothing to write.
export function setIniOption(text, name, value) {
  const src = String(text || ''), line = `${name}=${value}`;
  if (iniLine(name).test(src)) {
    const out = src.replace(iniLine(name), line);
    return out === src ? src : out;
  }
  const nl = src.includes('\r\n') ? '\r\n' : '\n';
  const head = /^﻿?[ \t]*\[Options\][^\r\n]*(?:\r\n|\n|$)/im.exec(src);
  if (head) {
    const at = head.index + head[0].length, before = src.slice(0, at);
    return `${before}${/\n$/.test(before) ? '' : nl}${line}${nl}${src.slice(at)}`;
  }
  return `${src}${src && !/\n$/.test(src) ? nl : ''}${line}${nl}`;
}

// ---- crash report GitHub issue link (Release 30c) ------------------------------
export const CRASH_ISSUE_REPO_URL = 'https://github.com/chiikabu/the-browsing-of-isaac/issues/new';
export const CRASH_ISSUE_MAX_URL = 7200;

const CRASH_STOP_RE = /\[isaac\]\[(?:crt|TRAP|c\+\+|k32)\]|\[isaac\]\[heap\] (?:OUT OF MEMORY|double free)|\[isaac\] =+ STOPPING|\[isaac\] reason:|\bnot found in (?!the XInput DLL\b)|Unable to interpret GL_VERSION|No provider of|^\s*TRAP in |RESULT:\s*(?:aborted|main trapped|boot trapped)|Aborted\(|lazy (?:read|pread) FAILED|module instantiation failed/i;
const CRASH_SUMMARY_RE = /^\[isaac\]\[(?:dispatch|heap|gl|web-gl|audio|mod|va_ring)\]|^\[mods\]|^\s*frames presented:/i;
const CRASH_NOISE_RE = /^\[isaac\]\[(?:fastpath|audio-web|threads|input|profile|stub)\]|^\[isaac\]\s+\d+ x |stub report|^\s+\d+ x sub_/;

function sanitizeOneLine(s, maxLen = 200) {
  const clean = String(s == null ? '' : s)
    .replace(/[\x00-\x1f\x7f]+/g, ' ')
    .replace(/(https?:\/\/[^\s?#]+)\?[^\s#]*/gi, '$1')
    .replace(/\s+/g, ' ')
    .trim();
  if (clean.length <= maxLen) return clean;
  return maxLen > 3 ? `${clean.slice(0, maxLen - 3).trimEnd()}...` : clean.slice(0, maxLen);
}

function sanitizePageUrl(raw) {
  const s = String(raw || '').trim();
  if (!s) return 'unknown';
  try {
    const u = new URL(s);
    if (u.protocol === 'http:' || u.protocol === 'https:') return `${u.origin}${u.pathname}`;
    if (u.protocol === 'file:') return 'file://<local>';
    return u.protocol.replace(/:$/, '') || 'unknown';
  } catch {
    return sanitizeOneLine(s.split(/[?#]/)[0], 120) || 'unknown';
  }
}

function escapeFence(s) {
  return String(s).replace(/```/g, '` ` `').replace(/\r\n?/g, '\n');
}

function pickStopLine(logs) {
  for (const raw of logs) {
    const line = String(raw || '').trim();
    if (CRASH_STOP_RE.test(line)) return line;
  }
  return '';
}

function formatModList(mods) {
  if (!Array.isArray(mods) || !mods.length) return 'None';
  const names = mods.map((m) => {
    if (typeof m === 'string') return sanitizeOneLine(m, 64);
    const name = sanitizeOneLine(m && (m.name || m.id || m.dir), 64);
    const id = sanitizeOneLine(m && (m.id || m.dir), 48);
    const ver = sanitizeOneLine(m && m.version, 20);
    if (!name) return '';
    const tag = id && id.toLowerCase() !== name.toLowerCase() ? ` (${id})` : '';
    return `${name}${ver ? ` v${ver}` : ''}${tag}`;
  }).filter(Boolean);
  return names.length ? names.join(', ') : 'None';
}

function prioritizeCrashLogs(logs) {
  if (!Array.isArray(logs) || !logs.length) return [];
  const all = logs.map((l) => String(l == null ? '' : l));
  const firstStop = all.findIndex((l) => CRASH_STOP_RE.test(l));
  let lastStop = -1;
  for (let i = all.length - 1; i >= 0; i--) if (CRASH_STOP_RE.test(all[i])) { lastStop = i; break; }
  const picked = [];
  const seen = new Set();
  const add = (idx) => {
    if (idx < 0 || idx >= all.length || seen.has(idx)) return;
    seen.add(idx);
    picked.push(idx);
  };
  if (firstStop >= 0) {
    for (let i = Math.max(0, firstStop - 18); i < firstStop; i++) add(i);
    let stopAdded = 0;
    for (let i = firstStop; i < all.length && stopAdded < 28; i++) {
      if (CRASH_STOP_RE.test(all[i]) || !CRASH_NOISE_RE.test(all[i])) { add(i); stopAdded++; }
    }
    if (lastStop > firstStop + 28) {
      for (let i = Math.max(firstStop, lastStop - 12); i <= Math.min(all.length - 1, lastStop + 12); i++) {
        if (CRASH_STOP_RE.test(all[i]) || !CRASH_NOISE_RE.test(all[i])) add(i);
      }
    }
    let summaryAdded = 0;
    for (let i = firstStop; i < all.length && summaryAdded < 8; i++) {
      if (CRASH_SUMMARY_RE.test(all[i])) { add(i); summaryAdded++; }
    }
  }
  for (let i = Math.max(0, all.length - 16); i < all.length; i++) add(i);
  picked.sort((a, b) => a - b);
  return picked.map((i) => all[i]);
}

// Build a prefilled GitHub new-issue URL for a crash, guaranteed <= maxUrl chars
// after URL encoding (never triggers HTTP 414 Request-URI Too Long).
export function buildCrashIssueUrl(opts) {
  const o = opts || {};
  const baseUrl = o.repoUrl || CRASH_ISSUE_REPO_URL;
  const maxUrl = Math.max(256, Number(o.maxUrl) || CRASH_ISSUE_MAX_URL);
  const logs = Array.isArray(o.logs) ? o.logs.map((l) => String(l == null ? '' : l)) : [];
  const stopLine = pickStopLine(logs);
  const errTitle = sanitizeOneLine(o.errorTitle || 'Crash', 120);
  const errText = sanitizeOneLine(o.errorText || '', 260);
  const genericText = !errText || /^main returned \d+$/i.test(errText) || /^RESULT:\s*aborted$/i.test(errText);
  const rawHead = (!genericText ? errText : (stopLine || errText || errTitle)) || 'Unexpected crash';
  const cleanHead = sanitizeOneLine(rawHead, 92);
  let issueTitle = /^crash\s*:/i.test(cleanHead) ? cleanHead : `Crash: ${cleanHead}`;
  if (issueTitle.length > 100) issueTitle = `${issueTitle.slice(0, 97).trimEnd()}...`;

  const page = sanitizePageUrl(o.pageUrl);
  const build = sanitizeOneLine(o.build || '', 120);
  let ua = sanitizeOneLine(o.userAgent || '', 220);
  const deviceParts = [];
  if (o.device) deviceParts.push(sanitizeOneLine(o.device, 32));
  if (o.viewport) deviceParts.push(sanitizeOneLine(o.viewport, 32));
  if (o.deviceMemory) deviceParts.push(`${o.deviceMemory} GB RAM`);
  if (o.cores) deviceParts.push(`${o.cores} cores`);
  const gpu = sanitizeOneLine(o.gpu && o.gpu !== 'gpu?' ? o.gpu : '', 120);
  const frame = Number.isFinite(Number(o.frame)) && Number(o.frame) > 0 ? Math.floor(Number(o.frame)) : 0;
  let modsStr = formatModList(o.mods);
  let msgStr = errText;
  let stopStr = stopLine && sanitizeOneLine(stopLine, 220) !== msgStr ? sanitizeOneLine(stopLine, 220) : '';

  const truncNote = '\n> _Log truncated to fit GitHub\'s URL limit. Full log copied to clipboard if you\'d like to attach/paste more._';

  const makeBody = (logText, truncated) => {
    const summary = [`### Crash Summary`, `- **Headline:** ${errTitle}`];
    if (msgStr) summary.push(`- **Error:** \`${msgStr.replace(/`/g, '\'')}\``);
    if (stopStr) summary.push(`- **Stop / Trap:** \`${stopStr.replace(/`/g, '\'')}\``);

    const env = [`### Environment`, `- **Page:** \`${page}\``];
    if (build) env.push(`- **Build:** \`${build}\``);
    if (ua) env.push(`- **Browser:** ${ua}`);
    if (deviceParts.length) env.push(`- **Device:** ${deviceParts.join(', ')}`);
    if (gpu) env.push(`- **GPU:** ${gpu}`);
    if (frame) env.push(`- **Frame:** ${frame}`);
    env.push(`- **Enabled mods:** ${modsStr}`);

    const steps = [
      '### Steps to Reproduce',
      '<!-- Optional: what room, boss, item, or action triggered this? -->',
      '1. ',
    ];
    const logBlock = logText
      ? ['### Crash Log', '```text', escapeFence(logText), '```' + (truncated ? truncNote : '')]
      : ['### Crash Log', '_No log lines captured._' + (truncated ? truncNote : '')];
    return `${summary.join('\n')}\n\n${env.join('\n')}\n\n${steps.join('\n')}\n\n${logBlock.join('\n')}\n`;
  };

  const encode = (t, b) => {
    const q = new URLSearchParams({ labels: 'bug', title: t, body: b });
    return `${baseUrl}?${q.toString()}`;
  };

  const fullText = logs.join('\n');
  if (fullText) {
    const fullBody = makeBody(fullText, false);
    const fullUrl = encode(issueTitle, fullBody);
    if (fullUrl.length <= maxUrl) {
      return { url: fullUrl, title: issueTitle, body: fullBody, truncated: false };
    }
  } else {
    const emptyBody = makeBody('', false);
    const emptyUrl = encode(issueTitle, emptyBody);
    if (emptyUrl.length <= maxUrl) {
      return { url: emptyUrl, title: issueTitle, body: emptyBody, truncated: false };
    }
  }

  // Fit prioritized excerpt within maxUrl using exact encoded URL length binary search.
  const prioText = prioritizeCrashLogs(logs).join('\n');
  const fitText = (text, truncated) => {
    let lo = 0, hi = text.length, best = '';
    while (lo <= hi) {
      const mid = (lo + hi) >>> 1;
      // Keep the tail of the prioritized excerpt so the stop/trap + final lines always survive,
      // or prefer the start when stop is near the top; since prioritizeCrashLogs puts stop + tail
      // tightly together, taking from start up to mid preserves the crash cause first.
      let slice = text.slice(0, mid);
      if (mid < text.length) {
        const nl = slice.lastIndexOf('\n');
        if (nl > mid * 0.6) slice = slice.slice(0, nl);
      }
      const u = encode(issueTitle, makeBody(slice, truncated));
      if (u.length <= maxUrl) { best = slice; lo = mid + 1; } else hi = mid - 1;
    }
    return best;
  };

  // First verify whether even an empty log with truncation note fits; if not, trim env fields.
  const trimToFit = () => {
    if (encode(issueTitle, makeBody('', true)).length <= maxUrl) return;
    modsStr = sanitizeOneLine(modsStr, 120);
    if (encode(issueTitle, makeBody('', true)).length <= maxUrl) return;
    ua = sanitizeOneLine(ua, 80);
    msgStr = sanitizeOneLine(msgStr, 100);
    stopStr = '';
    if (encode(issueTitle, makeBody('', true)).length <= maxUrl) return;
    issueTitle = sanitizeOneLine(issueTitle, 64);
  };
  trimToFit();

  const kept = prioText ? fitText(prioText, true) : '';
  let body = makeBody(kept, logs.length > 0);
  let url = encode(issueTitle, body);
  // Final hard safety net if maxUrl was extremely small
  if (url.length > maxUrl) {
    body = makeBody('', true);
    url = encode(issueTitle, body);
    if (url.length > maxUrl) {
      let lo = 0, hi = body.length, bestBody = '';
      while (lo <= hi) {
        const mid = (lo + hi) >>> 1;
        const cand = body.slice(0, mid);
        if (encode(issueTitle, cand).length <= maxUrl) { bestBody = cand; lo = mid + 1; } else hi = mid - 1;
      }
      body = bestBody;
      url = encode(issueTitle, body);
    }
  }
  return { url, title: issueTitle, body, truncated: logs.length > 0 };
}
