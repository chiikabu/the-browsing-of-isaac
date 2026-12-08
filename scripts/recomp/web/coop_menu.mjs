// coop_menu.mjs -- Steam-style 4-Player Character-Select Lobby & Multiplayer UI (R38 #28).
//
// Drawn exclusively over the game's own ONLINE / Multiplayer tab (ONLINE_SCREEN = 19)
// using Repentance+'s native online_lobby.png cards, OnlineLobbyCharacters.png portraits,
// torn parchment paper, Team Meat 16-bold bitmap font, and menu SFX from menu_overlay.mjs.
// Covers the entire 960x540 stage with an opaque cellar backdrop so the dead Steam/EOS
// "FAILED TO CONNECT TO STEAM" screen never flashes for even a single frame.
import { acquireMenuAssets } from './menu_overlay.mjs';
import {
  COOP_CHARACTERS, COOP_QUALITIES, ALL_UNLOCKED_MASK,
  findCoopCharacter, findCoopQuality, isCharUnlocked, normalizeCoopCode,
  isHttpOrigin, extractJoinSignal, coopSharePayload,
} from './coop.mjs';

const GAME_W = 480, GAME_H = 270, SCALE = 2;
const IDLE_W = 356, IDLE_H = 204;
const IDLE_SIDE = 34, IDLE_RIGHT = 34;
const TITLE_ZOOM = 0.94, ROW_ZOOM = 0.80, FOOT_ZOOM = 0.56;
const ROW_H_IDLE = 25;

// Partition COOP_CHARACTERS into the 17 normal and 17 tainted characters for E-swap browsing
const NORMAL_CHARS = COOP_CHARACTERS.filter((c) => !c.tainted);
const TAINTED_CHARS = COOP_CHARACTERS.filter((c) => c.tainted);

// XInput bitmask constants (matching coop.mjs)
const PAD_UP = 0x0001, PAD_DOWN = 0x0002, PAD_LEFT = 0x0004, PAD_RIGHT = 0x0008, PAD_START = 0x0010;
const PAD_LB = 0x0100, PAD_RB = 0x0200, PAD_A = 0x1000, PAD_B = 0x2000, PAD_Y = 0x8000;

// 2D keyboard navigation grid in the Steam-style 4P Lobby (Rows 0, 1, 2)
const LOBBY_NAV = [
  ['copy-link', 'difficulty', 'quality', 'stop'],
  ['p1-card'],
  ['swap-tainted', 'play-now', 'p1-ready'],
];

// Accept either a raw 6-character party code ("ab3k9p", "AB3-K9P") or a full
// invite URL ("https://tboi.online/?coop=AB3K9P") and return the normalized code.
export function extractCoopCode(raw) {
  const s = String(raw == null ? '' : raw).trim();
  if (!s) return null;
  const direct = normalizeCoopCode(s);
  if (direct) return direct;
  const m = /[?&]coop=([A-Za-z0-9]{6})(?:[&#]|$)/i.exec(s);
  if (m) return normalizeCoopCode(m[1]);
  try {
    const u = new URL(s);
    return normalizeCoopCode(u.searchParams.get('coop'));
  } catch {
    return null;
  }
}

export function sanitizeJoinDraft(raw) {
  const full = extractCoopCode(raw);
  if (full) return full;
  return String(raw == null ? '' : raw).toUpperCase().replace(/[^A-Z0-9]/g, '').slice(0, 6);
}

function charForSlotState(slotState) {
  const pool = slotState && slotState.tainted ? TAINTED_CHARS : NORMAL_CHARS;
  if (!pool.length) return COOP_CHARACTERS[0];
  const idx = ((slotState && slotState.idx) || 0) % pool.length;
  return pool[(idx + pool.length) % pool.length];
}

// Pure predicate: 5-second auto-start countdown runs iff >= 1 guest is connected AND
// P1 + every occupied guest are connected, unlocked, and READY.
export function shouldAutoStartLobby(cards) {
  if (!Array.isArray(cards) || cards.length < 4) return false;
  const p1 = cards[0];
  if (!p1 || !p1.ready || p1.unlocked === false) return false;
  const guests = cards.slice(1).filter((c) => c && c.occupied);
  if (!guests.length) return false;
  return guests.every((c) => c.state === 'connected' && c.ready && c.unlocked !== false);
}

// Pure view-model builder for unit testing and deterministic canvas layout.
export function buildCoopMenuModel({
  snap,
  joinCode = '',
  feedback = '',
  touch = false,
  slots = null,
  unlockMask = ALL_UNLOCKED_MASK,
  difficulty = 0,
  countdownSec = 0,
  baseHref = typeof document !== 'undefined' ? document.baseURI : undefined,
}) {
  const s = snap || { hosting: false, connecting: false, code: null, inviteUrl: '', status: '', error: '', fps: 60, quality: '1080p60', peers: [] };
  const peers = Array.isArray(s.peers) ? s.peers : [];
  const q = findCoopQuality(s.quality || s.fps || 60);
  const fps = q.fps;
  const draft = sanitizeJoinDraft(joinCode);
  const readyCode = draft.length === 6 ? draft : null;
  const share = s.code ? coopSharePayload(s.code, baseHref) : { mode: isHttpOrigin(baseHref) ? 'link' : 'code', label: isHttpOrigin(baseHref) ? 'COPY LINK' : 'COPY CODE', text: '', copiedMsg: '' };

  if (s.hosting && s.code) {
    const spaced = String(s.code).split('').join(' ');
    const cards = [];
    for (let i = 0; i < 4; i++) {
      const slotSt = (Array.isArray(slots) && slots[i]) || { idx: 0, tainted: false, ready: false };
      const ch = charForSlotState(slotSt);
      const unlocked = isCharUnlocked(unlockMask, ch.id);
      if (i === 0) {
        cards.push({
          slot: 0,
          occupied: true,
          host: true,
          peerId: null,
          state: 'connected',
          rttMs: null,
          character: ch,
          unlocked,
          ready: unlocked && !!slotSt.ready,
          label: 'HOST',
        });
      } else {
        const peer = peers.find((p) => (p.slot | 0) === i) || null;
        cards.push({
          slot: i,
          occupied: !!peer,
          host: false,
          peerId: peer ? peer.id : null,
          state: peer ? (peer.state || 'joining') : 'open',
          rttMs: peer && Number.isFinite(peer.rttMs) ? Math.round(peer.rttMs) : null,
          character: ch,
          unlocked,
          ready: !!(peer && unlocked && slotSt.ready),
          label: peer ? (peer.state === 'connected' && Number.isFinite(peer.rttMs) ? `${Math.round(peer.rttMs)}MS` : String(peer.state || 'JOINING').toUpperCase()) : 'OPEN',
        });
      }
    }
    const cd = Math.max(0, countdownSec | 0);
    return {
      mode: 'lobby',
      title: 'ONLINE LOBBY',
      code: s.code,
      codeBanner: `PARTY  ${spaced}`,
      shareMode: share.mode,
      shareLabel: share.label,
      shareText: share.text,
      fps,
      quality: q.id,
      qualityLabel: q.label,
      difficulty: difficulty ? 1 : 0,
      countdownSec: cd,
      allReady: shouldAutoStartLobby(cards),
      cards,
      rows: [],
      message: s.error || feedback || (cd > 0 ? `ALL READY! STARTING IN ${cd}...` : ''),
      error: !!s.error,
      footer: touch
        ? 'TAP ARROWS TO PICK CHARACTER  -  TAP PLAY NOW TO START'
        : 'ARROWS NAVIGATE / PICK  -  E TAINTED  -  ENTER SELECT / READY',
    };
  }

  const hostNote = s.connecting ? 'STARTING...' : '2-4 PLAYERS';
  const joinLabel = draft ? `JOIN: ${draft}` : 'JOIN: ______';
  const joinNote = readyCode ? 'PRESS ENTER' : (touch ? 'TAP TO TYPE' : 'TYPE / PASTE');
  const rows = [
    {
      id: 'host',
      label: s.connecting ? 'CREATING PARTY...' : 'HOST A PARTY',
      note: hostNote,
      dim: !!s.connecting,
      detail: 'START A 4-PLAYER LOBBY WITH YOUR MODS & SAVE',
    },
    {
      id: 'join',
      label: joinLabel,
      note: joinNote,
      editable: true,
      detail: readyCode ? `PRESS ENTER TO JOIN PARTY ${readyCode}` : 'TYPE A 6-CHAR CODE OR CTRL+V AN INVITE LINK',
    },
    {
      id: 'back',
      label: 'BACK',
      note: '',
      detail: 'RETURN TO THE MAIN MENU',
    },
  ];
  return {
    mode: 'idle',
    title: 'MULTIPLAYER',
    code: null,
    codeBanner: '',
    fps,
    quality: q.id,
    qualityLabel: q.label,
    difficulty: difficulty ? 1 : 0,
    countdownSec: 0,
    allReady: false,
    cards: null,
    rows,
    message: s.error || feedback || (s.connecting ? 'CONNECTING TO MULTIPLAYER LOBBY...' : ''),
    error: !!s.error,
    footer: 'CO-OP WITH FRIENDS & MODS - INSTANT JOIN',
  };
}

function tintCanvas(src, rgb) {
  if (!src || typeof document === 'undefined') return src;
  const c = document.createElement('canvas');
  c.width = src.width;
  c.height = src.height;
  const x = c.getContext('2d');
  if (!x) return src;
  x.drawImage(src, 0, 0);
  x.globalCompositeOperation = 'source-in';
  x.fillStyle = rgb;
  x.fillRect(0, 0, c.width, c.height);
  return c;
}

export function createCoopMenu(opts) {
  const {
    stage,
    assetsUrl,
    readAsset,
    audioContext,
    coopHost,
    onJoinCode,
    onExitScreen,
    onPlayNow,
    getUnlockMask = () => ALL_UNLOCKED_MASK,
    touch = () => false,
    log = () => {},
  } = opts;

  const M = acquireMenuAssets({ assetsUrl, readAsset, audioContext, log });
  const { A, load, play, measure, surface } = M;
  const { el: overlay, ctx: g } = surface(stage, 'coop-menu', GAME_W * SCALE, GAME_H * SCALE);
  overlay.style.zIndex = '4';

  let atlasCream = null;
  let atlasMuted = null;
  let atlasCrimson = null;
  let atlasGold = null;
  function ensureTints() {
    if (!A.atlas) return;
    if (!atlasCream) atlasCream = tintCanvas(A.atlas, '#eee3cc');
    if (!atlasMuted) atlasMuted = tintCanvas(A.atlas, '#9f907c');
    if (!atlasCrimson) atlasCrimson = tintCanvas(A.atlas, '#d95443');
    if (!atlasGold) atlasGold = tintCanvas(A.atlas, '#f0be5b');
  }

  function measureScaled(text, zoom = 1) { return measure(text) * zoom; }
  function clipScaled(text, width, zoom = 1) {
    if (measureScaled(text, zoom) <= width) return text;
    let t = text;
    while (t.length > 1 && measureScaled(t + '...', zoom) > width) t = t.slice(0, -1);
    return t + '...';
  }
  function drawScaled(ctx, text, x, y, atlas, zoom = 1) {
    if (!atlas || !A.font) return 0;
    let cx = x, prev = null;
    for (const ch of text) {
      const cp = ch.codePointAt(0), c = A.font.chars.get(cp);
      if (!c) { cx += 6 * zoom; prev = null; continue; }
      if (prev !== null) cx += (A.font.kern.get(prev * 4294967296 + cp) || 0) * zoom;
      ctx.drawImage(
        atlas, c.x, c.y, c.w, c.h,
        Math.round((cx + c.xo * zoom) * SCALE),
        Math.round((y + c.yo * zoom) * SCALE),
        Math.max(1, Math.round(c.w * zoom * SCALE)),
        Math.max(1, Math.round(c.h * zoom * SCALE)),
      );
      cx += c.xa * zoom;
      prev = cp;
    }
    return cx - x;
  }

  // Hidden soft-keyboard input so phone/tablet users can type or paste a party code.
  const softInput = document.createElement('input');
  softInput.id = 'coop-code-input';
  softInput.type = 'text';
  softInput.maxLength = 64;
  softInput.autocomplete = 'off';
  softInput.autocapitalize = 'characters';
  softInput.spellcheck = false;
  softInput.setAttribute('aria-label', 'Party code');
  softInput.setAttribute('data-touch-ui', '1');
  softInput.style.cssText = 'position:fixed;left:0;bottom:0;width:1px;height:1px;padding:0;border:0;opacity:0;font-size:16px;pointer-events:none;';
  (stage.parentNode || document.body).appendChild(softInput);

  const slots = [0, 1, 2, 3].map(() => ({
    idx: 0,
    tainted: false,
    ready: false,
    hasPicked: false,
    peerId: null,
    flashDir: 0,
    flashUntil: 0,
    lockFlashUntil: 0,
  }));
  const prevPadEdge = [0, 1, 2, 3].map(() => ({ left: false, right: false, swap: false, ready: false, unready: false }));

  const st = {
    open: false,
    exiting: false,
    exitTimer: 0,
    cursor: 0,
    focusRow: 1, // 0 = top bar, 1 = P1 card, 2 = bottom bar
    focusCol: 0,
    difficulty: 0, // 0 = Normal, 1 = Hard
    countdownEndsAt: 0,
    countdownSec: 0,
    countdownTimer: 0,
    joinCode: '',
    joinSignal: null,
    feedback: '',
    feedbackTimer: 0,
    copiedUntil: 0,
    caret: true,
    caretTimer: 0,
    model: null,
    geom: null,
    hitZones: [],
    hoverId: '',
  };

  function currentFocusId() {
    const row = LOBBY_NAV[st.focusRow] || LOBBY_NAV[1];
    return row[Math.max(0, Math.min(row.length - 1, st.focusCol))] || 'p1-card';
  }

  function currentUnlockMask() {
    try { return (typeof getUnlockMask === 'function' && getUnlockMask()) || ALL_UNLOCKED_MASK; } catch { return ALL_UNLOCKED_MASK; }
  }

  function isSlotCharUnlocked(slot) {
    const ch = charForSlotState(slots[slot]);
    return isCharUnlocked(currentUnlockMask(), ch.id);
  }

  function setFeedback(text, ms = 2400) {
    st.feedback = String(text || '').toUpperCase();
    if (st.feedbackTimer) clearTimeout(st.feedbackTimer);
    st.feedbackTimer = ms > 0 ? setTimeout(() => { st.feedback = ''; st.feedbackTimer = 0; redraw(); }, ms) : 0;
    redraw();
  }

  function copyToClipboard(text, okLabel, markCopied = false) {
    if (!text) return;
    const finish = () => {
      if (markCopied) {
        st.copiedUntil = Date.now() + 2000;
        setTimeout(() => redraw(), 2050);
      }
      setFeedback(okLabel, 2200);
    };
    if (navigator.clipboard && navigator.clipboard.writeText) {
      navigator.clipboard.writeText(text).then(
        finish,
        () => { try { window.prompt('Copy:', text); } catch { /* headless */ } finish(); },
      );
    } else {
      try { window.prompt('Copy:', text); } catch { /* headless */ }
      finish();
    }
  }

  function cancelCountdown() {
    if (st.countdownTimer) { clearInterval(st.countdownTimer); st.countdownTimer = 0; }
    const had = st.countdownEndsAt > 0 || st.countdownSec > 0;
    st.countdownEndsAt = 0;
    st.countdownSec = 0;
    return had;
  }

  function syncCountdown() {
    if (!st.open || !st.model || st.model.mode !== 'lobby') {
      cancelCountdown();
      return;
    }
    const readyAll = shouldAutoStartLobby(st.model.cards);
    if (!readyAll) {
      if (cancelCountdown()) st.model.countdownSec = 0;
      return;
    }
    if (st.countdownEndsAt > 0) return;
    st.countdownEndsAt = Date.now() + 5000;
    st.countdownSec = 5;
    st.model.countdownSec = 5;
    if (st.countdownTimer) clearInterval(st.countdownTimer);
    st.countdownTimer = setInterval(() => {
      if (!st.open || !st.countdownEndsAt) { cancelCountdown(); return; }
      const remMs = st.countdownEndsAt - Date.now();
      if (remMs <= 0) {
        cancelCountdown();
        triggerPlayNow();
        return;
      }
      const nextSec = Math.max(1, Math.ceil(remMs / 1000));
      if (nextSec !== st.countdownSec) {
        st.countdownSec = nextSec;
        play('move');
        redraw();
      }
    }, 100);
  }

  function syncPeersToSlots(snap) {
    const peers = (snap && Array.isArray(snap.peers)) ? snap.peers : [];
    const mask = currentUnlockMask();
    // Ensure locked characters can never stay ready (e.g. after switching save slots)
    if (slots[0].ready && !isCharUnlocked(mask, charForSlotState(slots[0]).id)) slots[0].ready = false;
    for (let i = 1; i < 4; i++) {
      const peer = peers.find((p) => (p.slot | 0) === i) || null;
      if (!peer) {
        if (slots[i].peerId !== null) {
          slots[i].peerId = null;
          slots[i].idx = 0;
          slots[i].tainted = false;
          slots[i].ready = false;
          slots[i].hasPicked = false;
          prevPadEdge[i] = { left: false, right: false, swap: false, ready: false, unready: false };
        }
      } else {
        if (slots[i].peerId !== peer.id) {
          slots[i].peerId = peer.id;
          slots[i].idx = 0;
          slots[i].tainted = false;
          slots[i].ready = false;
          slots[i].hasPicked = false;
        }
        if (slots[i].ready && !isCharUnlocked(mask, charForSlotState(slots[i]).id)) {
          slots[i].ready = false;
        }
      }
    }
  }

  function refreshModel() {
    const snap = coopHost && typeof coopHost.snapshot === 'function' ? coopHost.snapshot() : null;
    syncPeersToSlots(snap);
    st.model = buildCoopMenuModel({
      snap,
      joinCode: st.joinCode,
      feedback: st.feedback,
      touch: !!touch(),
      slots,
      unlockMask: currentUnlockMask(),
      difficulty: st.difficulty,
      countdownSec: st.countdownSec,
    });
    syncCountdown();
    if (st.model.mode === 'lobby') {
      st.model.countdownSec = st.countdownSec;
      if (st.countdownSec > 0 && !st.model.error && !st.feedback) {
        st.model.message = `ALL READY! STARTING IN ${st.countdownSec}...`;
      }
    } else {
      const n = st.model.rows.length;
      if (st.cursor >= n) st.cursor = Math.max(0, n - 1);
      if (st.cursor < 0) st.cursor = 0;
    }
  }

  function drawBackdrop() {
    // Opaque warm cellar backdrop covering 100% of 960x540 so Steam's error never bleeds through
    const grad = g.createRadialGradient(
      overlay.width * 0.5, overlay.height * 0.44, 40,
      overlay.width * 0.5, overlay.height * 0.5, overlay.width * 0.65,
    );
    grad.addColorStop(0, '#221a17');
    grad.addColorStop(0.65, '#15100e');
    grad.addColorStop(1, '#0c0908');
    g.fillStyle = grad;
    g.fillRect(0, 0, overlay.width, overlay.height);
  }

  function drawOnlineSprite(name, dx, dy, dw, dh) {
    const sheet = A.onlineSheet;
    const rect = A.menu && A.menu.online && A.menu.online.rects && A.menu.online.rects[name];
    if (!sheet || !rect) return false;
    g.drawImage(sheet, rect[0], rect[1], rect[2], rect[3], Math.round(dx * SCALE), Math.round(dy * SCALE), Math.round(dw * SCALE), Math.round(dh * SCALE));
    return true;
  }

  // Hand-drawn pixel-crisp Isaac padlock icon centered at (cx, cy) in game pixels
  function drawPadlock(cx, cy) {
    const x = Math.round(cx - 8);
    const y = Math.round(cy - 9);
    g.save();
    // Shackle arch (dark outline + bone highlight)
    g.strokeStyle = '#e9dec8';
    g.lineWidth = 4 * SCALE;
    g.beginPath();
    g.arc(cx * SCALE, (y + 6) * SCALE, 5 * SCALE, Math.PI, 0, false);
    g.stroke();
    g.strokeStyle = '#2b2421';
    g.lineWidth = 2.2 * SCALE;
    g.beginPath();
    g.arc(cx * SCALE, (y + 6) * SCALE, 5 * SCALE, Math.PI, 0, false);
    g.stroke();
    // Padlock body
    g.fillStyle = '#e9dec8';
    g.fillRect((x - 1) * SCALE, (y + 6) * SCALE, 18 * SCALE, 13 * SCALE);
    g.fillStyle = '#2b2421';
    g.fillRect(x * SCALE, (y + 7) * SCALE, 16 * SCALE, 11 * SCALE);
    // Keyhole
    g.fillStyle = '#e9dec8';
    g.fillRect((cx - 1.5) * SCALE, (y + 9.5) * SCALE, 3 * SCALE, 3 * SCALE);
    g.fillRect((cx - 1) * SCALE, (y + 12) * SCALE, 2 * SCALE, 3.5 * SCALE);
    g.restore();
  }

  function drawCharacterPortrait(charEntry, cx, cy, maxH = 54, unlocked = true) {
    const sheet = A.onlineChars;
    const frames = A.menu && A.menu.online && A.menu.online.charFrames;
    const fr = sheet && Array.isArray(frames) ? frames[charEntry.frame] : null;
    if (!fr || fr[2] <= 0 || fr[3] <= 0) {
      g.save();
      if (!unlocked) g.globalAlpha = 0.3;
      const label = clipScaled(charEntry.name, 78, 0.72);
      drawScaled(g, label, cx - measureScaled(label, 0.72) / 2, cy - 8, A.atlas, 0.72);
      g.restore();
      if (!unlocked) drawPadlock(cx, cy);
      return;
    }
    const [xc, yc, w, h] = fr;
    const fit = Math.min(1.0, maxH / h);
    const dw = Math.round(w * fit);
    const dh = Math.round(h * fit);
    g.save();
    g.imageSmoothingEnabled = false;
    if (!unlocked) g.globalAlpha = 0.24;
    g.drawImage(
      sheet, xc, yc, w, h,
      Math.round((cx - dw / 2) * SCALE),
      Math.round((cy - dh / 2) * SCALE),
      Math.round(dw * SCALE),
      Math.round(dh * SCALE),
    );
    g.restore();
    if (!unlocked) drawPadlock(cx, cy);
  }

  function drawPill(id, label, x, y, w, h, optsPill = {}) {
    const hovered = st.hoverId === id;
    const focused = currentFocusId() === id;
    const active = hovered || focused;
    const primary = !!optsPill.primary;
    const countdown = !!optsPill.countdown;
    const danger = !!optsPill.danger;
    const fill = countdown
      ? (active ? '#c94333' : '#a83427')
      : primary
        ? (active ? '#f7ecd8' : '#e6d8be')
        : danger
          ? (active ? '#6c2b24' : '#3d1915')
          : (active ? '#463830' : '#28201c');
    const border = focused
      ? '#f5e8cc'
      : primary
        ? '#362f2d'
        : (danger || countdown ? '#c45849' : '#6c5a4d');
    const textAtlas = (primary && !countdown) ? A.atlas : atlasCream;

    g.fillStyle = fill;
    g.fillRect(Math.round(x * SCALE), Math.round(y * SCALE), Math.round(w * SCALE), Math.round(h * SCALE));
    g.strokeStyle = border;
    g.lineWidth = (focused ? 2 : 1) * SCALE;
    g.strokeRect(Math.round(x * SCALE) + 0.5, Math.round(y * SCALE) + 0.5, Math.round(w * SCALE) - 1, Math.round(h * SCALE) - 1);

    const zoom = optsPill.zoom || 0.62;
    const tw = measureScaled(label, zoom);
    const tx = x + (w - tw) / 2;
    const ty = y + (h - 14 * zoom) / 2 - 1;
    drawScaled(g, label, tx, ty, textAtlas || A.atlas, zoom);

    // Subtle Isaac arrow indicator on keyboard-focused bottom/top buttons
    if (focused && A.sheet && A.menu && A.menu.rects && A.menu.rects.cursor) {
      const [cx, cy, cw, ch] = A.menu.rects.cursor;
      const cz = 0.55, curW = Math.round(cw * cz), curH = Math.round(ch * cz);
      g.drawImage(
        A.sheet, cx, cy, cw, ch,
        Math.round((x - curW - 1) * SCALE),
        Math.round((y + (h - curH) / 2) * SCALE),
        curW * SCALE, curH * SCALE,
      );
    }

    st.hitZones.push({ id, x, y, w, h, action: optsPill.action });
  }

  function drawIdle(model) {
    const rows = model.rows;
    const px = Math.round((GAME_W - IDLE_W) / 2);
    const py = Math.round((GAME_H - IDLE_H) / 2);

    g.drawImage(A.paper, 0, 0, A.paper.width, A.paper.height, px * SCALE, py * SCALE, IDLE_W * SCALE, IDLE_H * SCALE);

    // Title
    const titleY = py + 21;
    drawScaled(g, model.title, px + Math.round((IDLE_W - measureScaled(model.title, TITLE_ZOOM)) / 2), titleY, A.atlas, TITLE_ZOOM);

    // Subtle ink divider
    const ruleY = titleY + 19;
    g.fillStyle = 'rgba(54, 47, 45, 0.25)';
    g.fillRect((px + IDLE_SIDE) * SCALE, ruleY * SCALE, (IDLE_W - IDLE_SIDE * 2) * SCALE, SCALE);

    const [cx, cy, cw, ch] = A.menu.rects.cursor;
    const curW = Math.round(cw * ROW_ZOOM), curH = Math.round(ch * ROW_ZOOM);
    const textX = px + IDLE_SIDE + 14;
    const rowsY = ruleY + 13;

    for (let i = 0; i < rows.length; i++) {
      const row = rows[i];
      const ry = rowsY + i * ROW_H_IDLE;
      const selected = i === st.cursor;
      let label = row.label;
      if (row.editable && selected && st.joinCode.length < 6 && st.caret) {
        label = `JOIN: ${st.joinCode}_`;
      }
      const noteW = row.note ? measureScaled(row.note, 0.64) : 0;
      const maxLabelW = IDLE_W - IDLE_SIDE - IDLE_RIGHT - 16 - (noteW ? noteW + 8 : 0);
      drawScaled(g, clipScaled(label, maxLabelW, ROW_ZOOM), textX, ry, row.dim ? A.atlasLight : A.atlas, ROW_ZOOM);
      if (row.note) {
        drawScaled(g, row.note, px + IDLE_W - IDLE_RIGHT - noteW, ry + 2, selected ? A.atlas : A.atlasLight, 0.64);
      }
      if (selected) {
        g.drawImage(A.sheet, cx, cy, cw, ch, Math.round((textX - curW - 4) * SCALE), Math.round((ry + (ROW_H_IDLE - curH) / 2 - 4) * SCALE), curW * SCALE, curH * SCALE);
      }
    }

    // Calm single footer line cleanly inside parchment
    const footY = py + IDLE_H - 44;
    g.fillStyle = 'rgba(54, 47, 45, 0.16)';
    g.fillRect((px + IDLE_SIDE) * SCALE, (footY - 6) * SCALE, (IDLE_W - IDLE_SIDE * 2) * SCALE, SCALE);
    const maxFootW = IDLE_W - IDLE_SIDE * 2;
    const footText = model.message || model.footer;
    const footAtlas = model.error ? (atlasCrimson || A.atlas) : (model.message ? A.atlas : A.atlasLight);
    const clipped = clipScaled(footText, maxFootW, FOOT_ZOOM);
    drawScaled(g, clipped, px + Math.round((IDLE_W - measureScaled(clipped, FOOT_ZOOM)) / 2), footY, footAtlas, FOOT_ZOOM);

    st.geom = { mode: 'idle', px, py, w: IDLE_W, h: IDLE_H, rowsY, span: rows.length, rowH: ROW_H_IDLE };
  }

  function drawLobby(model) {
    ensureTints();
    const now = Date.now();
    const focusId = currentFocusId();

    // ---- Top Header Strip (y = 8..34) ----
    g.fillStyle = 'rgba(26, 20, 17, 0.94)';
    g.fillRect(14 * SCALE, 8 * SCALE, 452 * SCALE, 26 * SCALE);
    g.strokeStyle = 'rgba(130, 110, 94, 0.45)';
    g.lineWidth = SCALE;
    g.strokeRect(14 * SCALE + 0.5, 8 * SCALE + 0.5, 452 * SCALE - 1, 26 * SCALE - 1);

    // Party code hero on left
    drawScaled(g, model.codeBanner, 22, 15, atlasCream || A.atlas, 0.74);

    // Header right pills: COPY LINK / COPY CODE, NORMAL/HARD, QUALITY, END
    const copyLabel = now < st.copiedUntil ? 'COPIED!' : (model.shareLabel || 'COPY LINK');
    drawPill('copy-link', copyLabel, 226, 12, 68, 18, { zoom: 0.52, primary: now < st.copiedUntil, action: () => copyInviteLink() });
    drawPill('difficulty', model.difficulty ? 'HARD' : 'NORMAL', 298, 12, 54, 18, { zoom: 0.52, danger: !!model.difficulty, action: () => toggleDifficulty() });
    drawPill('quality', model.qualityLabel, 356, 12, 64, 18, { zoom: 0.52, action: () => cycleQuality() });
    drawPill('stop', 'END', 424, 12, 36, 18, { zoom: 0.52, danger: true, action: () => stopParty() });

    // ---- 4 Side-by-Side Taped Parchment Cards (y = 42..194) ----
    const cardW = 106, cardH = 152, gap = 8, startX = 16, cardY = 42;
    for (let i = 0; i < 4; i++) {
      const card = model.cards[i];
      const cx = startX + i * (cardW + gap);
      const cy = cardY;
      const slotSt = slots[i];

      // Subtle warm focus outline around P1 card when keyboard focus is on Row 1
      if (card.host && focusId === 'p1-card') {
        g.strokeStyle = 'rgba(245, 232, 204, 0.75)';
        g.lineWidth = 2 * SCALE;
        g.strokeRect((cx - 2) * SCALE, (cy + 4) * SCALE, (cardW + 4) * SCALE, (cardH - 4) * SCALE);
      }

      g.save();
      if (!card.occupied) g.globalAlpha = 0.42;
      if (!drawOnlineSprite('card', cx, cy, cardW, cardH)) {
        g.drawImage(A.paper, 0, 0, A.paper.width, A.paper.height, cx * SCALE, cy * SCALE, cardW * SCALE, cardH * SCALE);
      }
      g.restore();

      // Player tag sprite (P1..P4) top-left, tucked neatly left of tape
      const pTag = `p${i + 1}`;
      g.save();
      if (!card.occupied) g.globalAlpha = 0.65;
      if (!drawOnlineSprite(pTag, cx + 8, cy + 14, 22, 11)) {
        drawScaled(g, `P${i + 1}`, cx + 9, cy + 14, A.atlas, 0.62);
      }
      g.restore();

      if (!card.occupied) {
        const openTxt = 'OPEN SLOT';
        drawScaled(g, openTxt, cx + (cardW - measureScaled(openTxt, 0.64)) / 2, cy + 68, atlasCream || A.atlasLight, 0.64);
        const shareTxt = 'CLICK TO INVITE';
        drawScaled(g, shareTxt, cx + (cardW - measureScaled(shareTxt, 0.48)) / 2, cy + 88, atlasMuted || A.atlasLight, 0.48);
        st.hitZones.push({ id: `open-${i}`, x: cx, y: cy, w: cardW, h: cardH, action: () => copyInviteLink() });
        continue;
      }

      // Top-right badge & sub-tape status line (clear of masking tape and card edges!)
      if (card.host) {
        const hTxt = 'HOST';
        drawScaled(g, hTxt, cx + (cardW - measureScaled(hTxt, 0.50)) / 2, cy + 29, A.atlasLight, 0.50);
      } else {
        const kx = cx + cardW - 21, ky = cy + 13, kw = 12, kh = 12;
        const kHover = st.hoverId === `kick-${i}`;
        g.fillStyle = kHover ? '#b3382c' : 'rgba(54, 47, 45, 0.14)';
        g.fillRect(kx * SCALE, ky * SCALE, kw * SCALE, kh * SCALE);
        drawScaled(g, 'X', kx + 3, ky + 1, kHover ? (atlasCream || A.atlas) : A.atlas, 0.50);
        st.hitZones.push({ id: `kick-${i}`, x: kx - 2, y: ky - 2, w: kw + 4, h: kh + 4, action: () => kickSlot(card.peerId, i) });

        const barName = card.state !== 'connected' ? 'bar1'
          : (card.rttMs != null && card.rttMs < 60 ? 'bar3' : (card.rttMs != null && card.rttMs < 140 ? 'bar2' : 'bar1'));
        const pingTxt = card.rttMs != null ? `${card.rttMs}MS` : '...';
        const pingW = measureScaled(pingTxt, 0.48);
        const totalW = 11 + 3 + pingW;
        const bx = cx + (cardW - totalW) / 2;
        drawOnlineSprite(barName, bx, cy + 28, 11, 11);
        drawScaled(g, pingTxt, bx + 14, cy + 29, A.atlasLight, 0.48);
      }

      // Portrait in card center (silhouetted + padlock when locked on host save!)
      const portraitCenterY = cy + 72;
      drawCharacterPortrait(card.character, cx + cardW / 2, portraitCenterY, 54, card.unlocked);

      // Left/Right arrows (interactive on P1, subtle flash indicator on P2-P4)
      const arrowY = cy + 59;
      const flashing = now < slotSt.flashUntil;
      if (card.host) {
        const lHover = st.hoverId === 'p1-prev' || (flashing && slotSt.flashDir < 0);
        const rHover = st.hoverId === 'p1-next' || (flashing && slotSt.flashDir > 0);
        g.save();
        g.globalAlpha = lHover ? 1 : (focusId === 'p1-card' ? 0.92 : 0.72);
        if (!drawOnlineSprite('arrowL', cx + 8, arrowY, 12, 24)) drawScaled(g, '<', cx + 10, arrowY + 5, A.atlas, 0.8);
        g.globalAlpha = rHover ? 1 : (focusId === 'p1-card' ? 0.92 : 0.72);
        if (!drawOnlineSprite('arrowR', cx + cardW - 20, arrowY, 12, 24)) drawScaled(g, '>', cx + cardW - 18, arrowY + 5, A.atlas, 0.8);
        g.restore();
        st.hitZones.push({ id: 'p1-prev', x: cx + 4, y: arrowY - 4, w: 22, h: 32, action: () => { st.focusRow = 1; st.focusCol = 0; stepSlotChar(0, -1, true); } });
        st.hitZones.push({ id: 'p1-next', x: cx + cardW - 26, y: arrowY - 4, w: 22, h: 32, action: () => { st.focusRow = 1; st.focusCol = 0; stepSlotChar(0, 1, true); } });
        st.hitZones.push({ id: 'p1-card', x: cx + 26, y: cy + 36, w: cardW - 52, h: cardH - 44, action: () => { st.focusRow = 1; st.focusCol = 0; toggleSlotReady(0, true); } });
      } else {
        g.save();
        g.globalAlpha = (flashing && slotSt.flashDir < 0) ? 0.95 : 0.30;
        drawOnlineSprite('arrowL', cx + 8, arrowY + 2, 10, 20);
        g.globalAlpha = (flashing && slotSt.flashDir > 0) ? 0.95 : 0.30;
        drawOnlineSprite('arrowR', cx + cardW - 18, arrowY + 2, 10, 20);
        g.restore();
      }

      // Character Name
      const charName = clipScaled(card.character.name, cardW - 18, 0.64);
      drawScaled(g, charName, cx + (cardW - measureScaled(charName, 0.64)) / 2, cy + 104, card.unlocked ? A.atlas : A.atlasLight, 0.64);

      // Locked badge, Ready blood-splatter stamp, or calm prompt
      if (!card.unlocked) {
        const lTxt = now < slotSt.lockFlashUntil ? 'LOCKED!' : 'LOCKED';
        drawScaled(g, lTxt, cx + (cardW - measureScaled(lTxt, 0.62)) / 2, cy + 124, atlasCrimson || A.atlas, 0.62);
      } else if (card.ready) {
        drawOnlineSprite('ready', cx + 8, cy + 108, cardW - 16, 42);
        const rTxt = 'READY!';
        drawScaled(g, rTxt, cx + (cardW - measureScaled(rTxt, 0.68)) / 2, cy + 125, atlasCrimson || A.atlas, 0.68);
      } else {
        const sub = card.host
          ? (touch() ? 'TAP TO READY' : 'ENTER READY')
          : 'ENTER / A READY';
        drawScaled(g, sub, cx + (cardW - measureScaled(sub, 0.44)) / 2, cy + 126, A.atlasLight, 0.44);
      }
    }

    // ---- Bottom Action Bar (y = 204..232) ----
    const p1Tainted = !!slots[0].tainted;
    const p1Ready = !!(model.cards[0] && model.cards[0].ready);
    const playLabel = model.countdownSec > 0 ? `STARTING IN ${model.countdownSec}` : 'PLAY NOW';
    drawPill('swap-tainted', p1Tainted ? 'NORMAL (E)' : 'TAINTED (E)', 40, 205, 108, 24, { zoom: 0.60, action: () => toggleSlotTainted(0, true) });
    drawPill('play-now', playLabel, 160, 202, 160, 30, {
      zoom: model.countdownSec > 0 ? 0.72 : 0.82,
      primary: true,
      countdown: model.countdownSec > 0,
      action: () => triggerPlayNow(),
    });
    drawPill('p1-ready', p1Ready ? 'UNREADY' : 'READY (ENT)', 332, 205, 108, 24, { zoom: 0.60, action: () => toggleSlotReady(0, true) });

    // ---- Single Calm Footer / Feedback Line (y = 245) ----
    const footText = model.message || model.footer;
    const footAtlas = model.error
      ? (atlasCrimson || atlasCream)
      : (model.countdownSec > 0 ? (atlasGold || atlasCream) : (model.message ? atlasCream : atlasMuted));
    const clipped = clipScaled(footText, 452, 0.56);
    drawScaled(g, clipped, Math.round((GAME_W - measureScaled(clipped, 0.56)) / 2), 245, footAtlas || A.atlas, 0.56);

    st.geom = { mode: 'lobby' };
  }

  function draw() {
    if (st.exiting && !st.open) {
      drawBackdrop();
      return;
    }
    if (!st.open || !M.isReady()) return;
    ensureTints();
    refreshModel();
    st.hitZones = [];
    g.clearRect(0, 0, overlay.width, overlay.height);
    drawBackdrop();
    if (st.model.mode === 'lobby') drawLobby(st.model);
    else drawIdle(st.model);
    if (coopHost && typeof coopHost.notifyOverlayFrame === 'function') coopHost.notifyOverlayFrame();
  }

  function redraw() {
    if (st.open || st.exiting) draw();
  }

  function stepSlotChar(slot, delta, sfx = true) {
    const s = slots[slot];
    if (!s) return;
    const pool = s.tainted ? TAINTED_CHARS : NORMAL_CHARS;
    if (!pool.length) return;
    s.idx = (s.idx + delta + pool.length) % pool.length;
    s.ready = false;
    s.hasPicked = true;
    s.flashDir = delta;
    s.flashUntil = Date.now() + 260;
    cancelCountdown();
    if (sfx) play('move');
    redraw();
  }

  function toggleSlotTainted(slot, sfx = true) {
    const s = slots[slot];
    if (!s) return;
    s.tainted = !s.tainted;
    const pool = s.tainted ? TAINTED_CHARS : NORMAL_CHARS;
    if (s.idx >= pool.length) s.idx = 0;
    s.ready = false;
    s.hasPicked = true;
    cancelCountdown();
    if (sfx) play('select');
    redraw();
  }

  function toggleSlotReady(slot, sfx = true) {
    const s = slots[slot];
    if (!s) return;
    if (!s.ready && !isSlotCharUnlocked(slot)) {
      s.lockFlashUntil = Date.now() + 900;
      if (sfx) play('back');
      setFeedback('CHARACTER LOCKED ON THIS SAVE!', 1800);
      return;
    }
    s.ready = !s.ready;
    s.hasPicked = true;
    if (!s.ready) cancelCountdown();
    if (sfx) play(s.ready ? 'select' : 'back');
    redraw();
  }

  function copyInviteLink() {
    const snap = coopHost && coopHost.snapshot();
    if (!snap || !snap.code) return;
    const share = coopSharePayload(snap.code);
    const text = share.mode === 'link' ? (snap.inviteUrl || share.text) : share.text;
    if (text) {
      play('select');
      copyToClipboard(text, share.copiedMsg || 'COPIED!', true);
    }
  }

  function toggleDifficulty() {
    st.difficulty = st.difficulty ? 0 : 1;
    play('select');
    setFeedback(st.difficulty ? 'DIFFICULTY: HARD MODE' : 'DIFFICULTY: NORMAL MODE', 1800);
  }

  function cycleQuality() {
    if (!coopHost) return;
    const snap = coopHost.snapshot();
    const curId = snap.quality || (snap.fps === 30 ? '540p30' : '1080p60');
    const idx = COOP_QUALITIES.findIndex((q) => q.id === curId);
    const next = COOP_QUALITIES[(idx + 1) % COOP_QUALITIES.length];
    if (typeof coopHost.setQuality === 'function') coopHost.setQuality(next.id);
    else if (typeof coopHost.setFps === 'function') coopHost.setFps(next.fps);
    play('select');
    setFeedback(`STREAM: ${next.label} (${next.width}X${next.height})`, 1800);
  }

  function stopParty() {
    cancelCountdown();
    if (coopHost) coopHost.stop();
    play('back');
    for (let i = 0; i < 4; i++) {
      slots[i].ready = false;
      slots[i].peerId = null;
      slots[i].hasPicked = false;
    }
    setFeedback('PARTY CLOSED', 2000);
  }

  function kickSlot(peerId, slot) {
    if (!peerId || !coopHost) return;
    cancelCountdown();
    coopHost.kick(peerId);
    play('back');
    setFeedback(`PLAYER ${slot + 1} REMOVED`, 2000);
  }

  function triggerPlayNow() {
    if (!isSlotCharUnlocked(0)) {
      slots[0].lockFlashUntil = Date.now() + 900;
      play('back');
      setFeedback('PICK AN UNLOCKED CHARACTER FIRST!', 2200);
      return;
    }
    cancelCountdown();
    const mask = currentUnlockMask();
    const picks = [0, 1, 2, 3].map((i) => {
      const p = getSlotPick(i);
      return isCharUnlocked(mask, p.charId) ? p : { ...p, charId: 0, name: 'ISAAC', tainted: false };
    });
    const launched = typeof onPlayNow === 'function'
      ? onPlayNow({ p1CharId: picks[0].charId, difficulty: st.difficulty, picks })
      : false;
    beginExit('select', { launching: !!launched });
  }

  function triggerJoin() {
    const code = extractCoopCode(st.joinCode);
    if (!code) {
      if (touch()) {
        softInput.value = st.joinCode;
        softInput.focus();
      }
      setFeedback('ENTER A 6-CHAR PARTY CODE', 2200);
      return;
    }
    const sig = st.joinSignal;
    close(null, false);
    if (onJoinCode) onJoinCode(code, sig);
  }

  function executeIdleRow(row) {
    if (!row || row.dim) return;
    if (row.id === 'host') {
      if (!coopHost) return;
      const snap = coopHost.snapshot();
      coopHost.start(snap.quality || snap.fps || 60).then(
        (code) => {
          st.focusRow = 1;
          st.focusCol = 0;
          const cur = coopHost.snapshot();
          const share = coopSharePayload(code);
          const text = share.mode === 'link' ? ((cur && cur.inviteUrl) || share.text) : share.text;
          const okMsg = share.mode === 'link' ? `PARTY ${code} READY - LINK COPIED!` : `PARTY ${code} READY - CODE COPIED!`;
          if (text) copyToClipboard(text, okMsg, true);
          else setFeedback(`PARTY ${code} READY!`, 2600);
        },
        (err) => setFeedback((err && err.message) || 'COULD NOT START PARTY', 3500),
      );
      return;
    }
    if (row.id === 'join') { triggerJoin(); return; }
    if (row.id === 'back') { beginExit('back'); }
  }

  function activateFocusedLobbyItem() {
    const id = currentFocusId();
    if (id === 'p1-card') { toggleSlotReady(0, true); return; }
    if (id === 'copy-link') { copyInviteLink(); return; }
    if (id === 'difficulty') { toggleDifficulty(); return; }
    if (id === 'quality') { cycleQuality(); return; }
    if (id === 'stop') { stopParty(); return; }
    if (id === 'swap-tainted') { toggleSlotTainted(0, true); return; }
    if (id === 'play-now') { triggerPlayNow(); return; }
    if (id === 'p1-ready') { toggleSlotReady(0, true); }
  }

  // Live per-guest virtual gamepad browsing inside the Steam-style 4P lobby:
  // Supports BOTH WASD (left stick) AND Arrow keys (right stick) + Gamepads + E/Enter/Z/Space!
  function handlePeerPad(slot, pad) {
    if (!st.open || !st.model || st.model.mode !== 'lobby') return false;
    if (slot < 1 || slot > 3 || !pad) return false;
    const prev = prevPadEdge[slot];
    const btns = pad.buttons | 0;
    const lx = pad.lx | 0, ly = pad.ly | 0;
    const rx = pad.rx | 0, ry = pad.ry | 0;
    const lt = pad.lt | 0;
    const left = !!(btns & PAD_LEFT) || lx < -16000 || rx < -16000;
    const right = !!(btns & PAD_RIGHT) || lx > 16000 || rx > 16000;
    const swap = !!(btns & (PAD_RB | PAD_Y | PAD_UP | PAD_DOWN)) || lt > 128
      || ly > 16000 || ly < -16000 || ry > 16000 || ry < -16000;
    const ready = !!(btns & (PAD_A | PAD_START | PAD_LB));
    const unready = !!(btns & PAD_B);

    if (left && !prev.left) stepSlotChar(slot, -1, true);
    else if (right && !prev.right) stepSlotChar(slot, 1, true);
    if (swap && !prev.swap) toggleSlotTainted(slot, true);
    if (ready && !prev.ready) toggleSlotReady(slot, true);
    else if (unready && !prev.unready && slots[slot].ready) {
      slots[slot].ready = false;
      cancelCountdown();
      play('back');
      redraw();
    }

    prev.left = left;
    prev.right = right;
    prev.swap = swap;
    prev.ready = ready;
    prev.unready = unready;
    return true;
  }

  function handlePeerPick(slot, charId, pick) {
    if (slot < 1 || slot > 3) return;
    const ch = findCoopCharacter(charId);
    const unlocked = isCharUnlocked(currentUnlockMask(), ch.id);
    const pool = ch.tainted ? TAINTED_CHARS : NORMAL_CHARS;
    const idx = Math.max(0, pool.findIndex((c) => c.id === ch.id));
    slots[slot].tainted = !!ch.tainted;
    slots[slot].idx = idx;
    slots[slot].hasPicked = true;
    const wantReady = (pick && typeof pick === 'object') ? !!(pick.ready || pick.spawn) : !!(pick & 1);
    slots[slot].ready = unlocked && wantReady;
    if (!slots[slot].ready) cancelCountdown();
    if (st.open) redraw();
  }

  function getSlotPick(slot) {
    const s = slots[slot] || slots[0];
    const ch = charForSlotState(s);
    const unlocked = isCharUnlocked(currentUnlockMask(), ch.id);
    return {
      slot,
      charId: ch.id,
      name: ch.name,
      tainted: !!ch.tainted,
      unlocked,
      ready: unlocked && !!s.ready,
      hasPicked: !!s.hasPicked,
    };
  }

  function onPaste(ev) {
    if (!st.open) return;
    const snap = coopHost && coopHost.snapshot();
    if (snap && snap.hosting) return;
    const text = ev.clipboardData && ev.clipboardData.getData('text');
    const code = sanitizeJoinDraft(text);
    if (!code) return;
    ev.preventDefault();
    st.joinCode = code;
    st.joinSignal = extractJoinSignal(text);
    softInput.value = code;
    refreshModel();
    const joinIdx = st.model.rows.findIndex((r) => r.id === 'join');
    if (joinIdx >= 0) st.cursor = joinIdx;
    play('move');
    setFeedback(code.length === 6 ? `CODE ${code} READY - PRESS ENTER` : `CODE: ${code}`, 2400);
  }
  window.addEventListener('paste', onPaste);

  softInput.addEventListener('input', () => {
    if (!st.open) return;
    st.joinCode = sanitizeJoinDraft(softInput.value);
    softInput.value = st.joinCode;
    redraw();
  });
  softInput.addEventListener('keydown', (ev) => {
    if (!st.open) return;
    if (ev.key === 'Enter') { ev.preventDefault(); softInput.blur(); triggerJoin(); }
    else if (ev.key === 'Escape') { ev.preventDefault(); softInput.blur(); }
  });

  let unsubHost = null;
  if (coopHost && typeof coopHost.onChange === 'function') {
    unsubHost = coopHost.onChange(() => { if (st.open) redraw(); });
  }

  // Immediately cover the stage with opaque backdrop so ZERO frames of Steam's error ever paint.
  function open() {
    if (st.open) return Promise.resolve();
    if (st.exitTimer) { clearTimeout(st.exitTimer); st.exitTimer = 0; }
    st.exiting = false;
    st.open = true;
    st.cursor = 0;
    st.focusRow = 1;
    st.focusCol = 0;
    st.feedback = '';
    st.hoverId = '';
    cancelCountdown();
    overlay.hidden = false;
    drawBackdrop();
    if (M.isReady()) {
      play('open');
      if (st.caretTimer) clearInterval(st.caretTimer);
      st.caretTimer = setInterval(() => { st.caret = !st.caret; redraw(); }, 500);
      draw();
      return Promise.resolve();
    }
    return load().then(() => {
      if (!st.open) return;
      play('open');
      if (st.caretTimer) clearInterval(st.caretTimer);
      st.caretTimer = setInterval(() => { st.caret = !st.caret; redraw(); }, 500);
      draw();
    }, (e) => {
      log(`[coop-menu] art: ${e && e.message || e}`);
      close(null, false);
    });
  }

  // Smooth exit: keeps opaque cellar backdrop up while Isaac exits ONLINE_SCREEN = 19
  // or launches directly into Basement I, preventing any 1-frame Steam-error flash.
  function beginExit(sound = 'back', { launching = false } = {}) {
    if (!st.open && !st.exiting) return;
    cancelCountdown();
    st.open = false;
    st.exiting = true;
    if (st.caretTimer) { clearInterval(st.caretTimer); st.caretTimer = 0; }
    if (st.feedbackTimer) { clearTimeout(st.feedbackTimer); st.feedbackTimer = 0; }
    try { softInput.blur(); } catch { /* gone */ }
    if (sound) play(sound);
    overlay.hidden = false;
    drawBackdrop();
    if (st.exitTimer) clearTimeout(st.exitTimer);
    st.exitTimer = setTimeout(() => finishExit(), launching ? 3200 : 450);
    if (!launching && typeof onExitScreen === 'function') onExitScreen();
  }

  function finishExit() {
    if (st.exitTimer) { clearTimeout(st.exitTimer); st.exitTimer = 0; }
    if (!st.exiting) return;
    st.exiting = false;
    if (!st.open) overlay.hidden = true;
  }

  function close(sound = 'back', exitScreen = false) {
    if (exitScreen) { beginExit(sound); return; }
    cancelCountdown();
    if (st.exitTimer) { clearTimeout(st.exitTimer); st.exitTimer = 0; }
    st.exiting = false;
    if (!st.open) { overlay.hidden = true; return; }
    st.open = false;
    overlay.hidden = true;
    if (st.caretTimer) { clearInterval(st.caretTimer); st.caretTimer = 0; }
    if (st.feedbackTimer) { clearTimeout(st.feedbackTimer); st.feedbackTimer = 0; }
    try { softInput.blur(); } catch { /* gone */ }
    if (sound) play(sound);
  }

  function onKey(ev, down) {
    if (!st.open) return false;
    if (!down) return true;
    refreshModel();
    const code = ev.code;
    const key = ev.key || '';

    // Allow Ctrl+V / Cmd+V to reach browser paste handler in idle mode
    if (st.model.mode === 'idle' && (ev.ctrlKey || ev.metaKey) && (code === 'KeyV' || key.toLowerCase() === 'v')) {
      return false;
    }

    if (st.model.mode === 'lobby') {
      if (code === 'ArrowUp' || code === 'KeyW') {
        if (st.focusRow > 0) {
          st.focusRow -= 1;
          st.focusCol = st.focusRow === 1 ? 0 : Math.min(st.focusCol, LOBBY_NAV[st.focusRow].length - 1);
          play('move');
          redraw();
        }
        return true;
      }
      if (code === 'ArrowDown' || code === 'KeyS') {
        if (st.focusRow < LOBBY_NAV.length - 1) {
          const prevRow = st.focusRow;
          st.focusRow += 1;
          // Moving down from P1 card lands squarely on PLAY NOW (col 1)!
          st.focusCol = (prevRow === 1 && st.focusRow === 2) ? 1 : (st.focusRow === 1 ? 0 : Math.min(st.focusCol, LOBBY_NAV[st.focusRow].length - 1));
          play('move');
          redraw();
        }
        return true;
      }
      if (code === 'ArrowLeft' || code === 'KeyA') {
        if (st.focusRow === 1) {
          stepSlotChar(0, -1, true);
        } else {
          const len = LOBBY_NAV[st.focusRow].length;
          st.focusCol = (st.focusCol + len - 1) % len;
          play('move');
          redraw();
        }
        return true;
      }
      if (code === 'ArrowRight' || code === 'KeyD') {
        if (st.focusRow === 1) {
          stepSlotChar(0, 1, true);
        } else {
          const len = LOBBY_NAV[st.focusRow].length;
          st.focusCol = (st.focusCol + 1) % len;
          play('move');
          redraw();
        }
        return true;
      }
      if (code === 'KeyE' || code === 'KeyT') { toggleSlotTainted(0, true); return true; }
      if (code === 'KeyC') { copyInviteLink(); return true; }
      if (code === 'KeyH') { toggleDifficulty(); return true; }
      if (code === 'KeyQ') { cycleQuality(); return true; }
      if (code === 'Enter' || code === 'Space') {
        activateFocusedLobbyItem();
        return true;
      }
      if (code === 'Escape' || code === 'Backspace') {
        beginExit('back');
        return true;
      }
      return true;
    }

    const rows = st.model.rows;
    const n = rows.length;
    const cur = rows[st.cursor];
    const onJoinRow = !!(cur && cur.editable);

    if (onJoinRow && !ev.ctrlKey && !ev.metaKey && !ev.altKey && /^[a-zA-Z0-9]$/.test(key)) {
      if (st.joinCode.length < 6) {
        st.joinCode += key.toUpperCase();
        st.joinSignal = null;
        softInput.value = st.joinCode;
        play('move');
        redraw();
      }
      return true;
    }
    if (onJoinRow && code === 'Backspace' && st.joinCode.length > 0) {
      st.joinCode = st.joinCode.slice(0, -1);
      st.joinSignal = null;
      softInput.value = st.joinCode;
      play('move');
      redraw();
      return true;
    }
    if (code === 'ArrowUp' || (!onJoinRow && code === 'KeyW')) {
      if (n) { st.cursor = (st.cursor + n - 1) % n; play('move'); redraw(); }
      return true;
    }
    if (code === 'ArrowDown' || (!onJoinRow && code === 'KeyS')) {
      if (n) { st.cursor = (st.cursor + 1) % n; play('move'); redraw(); }
      return true;
    }
    if (code === 'Enter' || (code === 'Space' && !onJoinRow)) {
      if (cur && !cur.dim) { play('select'); executeIdleRow(cur); }
      return true;
    }
    if (code === 'Escape' || (code === 'Backspace' && !onJoinRow)) {
      beginExit('back');
      return true;
    }
    return true;
  }

  function findHitZone(gx, gy) {
    for (let i = st.hitZones.length - 1; i >= 0; i--) {
      const z = st.hitZones[i];
      if (gx >= z.x && gx <= z.x + z.w && gy >= z.y && gy <= z.y + z.h) return z;
    }
    return null;
  }

  function hit(gx, gy) {
    if (!st.open || !st.model || !st.geom) return null;
    if (st.model.mode === 'lobby') {
      const z = findHitZone(gx, gy);
      return z ? { zone: z } : {};
    }
    const m = st.geom;
    if (gx < m.px || gx >= m.px + m.w || gy < m.py || gy >= m.py + m.h) return { outside: true };
    const relY = gy - m.rowsY;
    if (relY >= 0 && relY < m.span * m.rowH) {
      const i = Math.floor(relY / m.rowH);
      if (i >= 0 && i < st.model.rows.length) return { row: i };
    }
    return {};
  }

  function hover(gx, gy) {
    const h = hit(gx, gy);
    if (st.model && st.model.mode === 'lobby') {
      const nextId = h && h.zone ? h.zone.id : '';
      if (nextId !== st.hoverId) {
        st.hoverId = nextId;
        overlay.style.cursor = nextId ? 'pointer' : '';
        redraw();
      }
      return;
    }
    overlay.style.cursor = (h && typeof h.row === 'number') ? 'pointer' : '';
    if (!h || typeof h.row !== 'number') return;
    if (h.row !== st.cursor) { st.cursor = h.row; play('move'); redraw(); }
  }

  function tapZone(z) {
    if (z && typeof z.action === 'function') z.action();
  }

  function tapRow(i) {
    if (!st.open || !st.model || st.model.mode !== 'idle') return;
    const row = st.model.rows[i];
    if (!row) return;
    st.cursor = i;
    if (row.editable && st.joinCode.length < 6) {
      play('select');
      softInput.value = st.joinCode;
      softInput.focus();
      redraw();
      return;
    }
    if (!row.dim) { play('select'); executeIdleRow(row); }
  }

  function destroy() {
    close(null, false);
    if (unsubHost) { unsubHost(); unsubHost = null; }
    window.removeEventListener('paste', onPaste);
    softInput.remove();
    overlay.remove();
  }

  return {
    open,
    close,
    beginExit,
    finishExit,
    destroy,
    onKey,
    hit,
    hover,
    tapRow,
    tapZone,
    redraw,
    handlePeerPad,
    handlePeerPick,
    getSlotPick,
    triggerPlayNow,
    isOpen: () => st.open,
    isCovering: () => st.open || st.exiting,
    mode: () => (st.model ? st.model.mode : 'idle'),
    focusId: () => currentFocusId(),
    difficulty: () => st.difficulty,
    countdownSec: () => st.countdownSec,
    cursor: () => st.cursor,
    joinCode: () => st.joinCode,
    setJoinCode: (v) => { st.joinCode = sanitizeJoinDraft(v); softInput.value = st.joinCode; redraw(); },
    element: () => overlay,
    preload: load,
  };
}
