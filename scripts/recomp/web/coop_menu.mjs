// coop_menu.mjs -- native Isaac parchment Multiplayer Tab UI (Issue #28).
//
// Drawn exclusively over the game's own ONLINE / Multiplayer tab (ONLINE_SCREEN = 19)
// using the game's torn parchment paper, Team Meat 16-bold bitmap font, arrow cursor,
// and menu sound effects shared from menu_overlay.mjs. Never adds any button to the
// ESC pause menu or floating HTML badge during gameplay.
import { acquireMenuAssets } from './menu_overlay.mjs';
import { normalizeCoopCode } from './coop.mjs';

const GAME_W = 480, GAME_H = 270, SCALE = 2;
const PANEL_W = 396, PANEL_H = 236;
const SIDE = 38, RIGHT = 38, TOP_PAD = 18;
const TITLE_ZOOM = 0.92, CODE_ZOOM = 0.90, ROSTER_ZOOM = 0.64, ROW_ZOOM = 0.78, FOOT_ZOOM = 0.58;
const ROW_H_IDLE = 20, ROW_H_HOST = 16;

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

function formatPeerSlot(slot, peers) {
  const p = peers.find((x) => (x.slot | 0) === slot);
  if (!p) return `P${slot + 1} OPEN`;
  if (p.state === 'connected') {
    const rtt = Number.isFinite(p.rttMs) ? ` ${Math.round(p.rttMs)}MS` : ' OK';
    return `P${slot + 1}${rtt}`;
  }
  if (p.state === 'reconnecting') return `P${slot + 1} RETRY`;
  if (String(p.state || '').startsWith('failed')) return `P${slot + 1} NAT!`;
  return `P${slot + 1} JOINING`;
}

// Pure view-model builder for unit testing and deterministic canvas layout.
export function buildCoopMenuModel({ snap, joinCode = '', feedback = '', touch = false }) {
  const s = snap || { hosting: false, connecting: false, code: null, inviteUrl: '', status: '', error: '', fps: 60, peers: [] };
  const peers = Array.isArray(s.peers) ? s.peers : [];
  const fps = s.fps === 30 ? 30 : 60;
  const draft = sanitizeJoinDraft(joinCode);
  const readyCode = draft.length === 6 ? draft : null;

  if (s.hosting && s.code) {
    const spaced = String(s.code).split('').join(' ');
    const roster = [
      'P1 HOST',
      formatPeerSlot(1, peers),
      formatPeerSlot(2, peers),
      formatPeerSlot(3, peers),
    ];
    const rows = [
      { id: 'copy-link', label: 'COPY INVITE LINK', note: `${peers.length}/3 GUESTS`, detail: 'SHARE LINK - FRIENDS JOIN IN <1S (NO DOWNLOAD)' },
      { id: 'copy-code', label: 'COPY PARTY CODE', note: s.code, detail: 'GIVE FRIENDS THIS 6-CHAR CODE TO ENTER' },
      { id: 'quality', label: 'STREAM QUALITY', note: `${fps} FPS`, detail: '60 FPS FOR CRISP MOTION - 30 FPS LOW BANDWIDTH' },
    ];
    for (const p of peers) {
      const rtt = p.state === 'connected' && Number.isFinite(p.rttMs) ? `${Math.round(p.rttMs)}MS` : String(p.state || 'JOINING').toUpperCase();
      rows.push({
        id: `kick:${p.id}`,
        peerId: p.id,
        label: `KICK PLAYER ${(p.slot | 0) + 1}`,
        note: rtt,
        detail: `DISCONNECT PLAYER ${(p.slot | 0) + 1} FROM YOUR PARTY`,
      });
    }
    rows.push(
      { id: 'stop', label: 'STOP HOSTING', note: '', detail: 'CLOSE THE PARTY AND DISCONNECT GUESTS' },
      { id: 'back', label: 'BACK TO PLAY', note: 'KEEP HOSTING', detail: 'START A RUN - GUESTS PRESS START IN ROOM 1' },
    );
    return {
      title: 'ONLINE MULTIPLAYER',
      codeBanner: `CODE:  ${spaced}`,
      roster,
      rows,
      message: s.error || feedback || 'START A RUN - GUESTS PRESS START IN ROOM 1',
      error: !!s.error,
      footer: touch ? 'TAP AN OPTION - BACK KEEPS PARTY LIVE' : 'ARROWS MOVE  ENTER SELECT  ESC BACK TO PLAY',
    };
  }

  const hostNote = s.connecting ? 'CONNECTING...' : '2-4 PLAYERS';
  const joinLabel = draft ? `JOIN CODE: ${draft}` : 'JOIN CODE: ______';
  const joinNote = readyCode ? 'ENTER TO JOIN' : (touch ? 'TAP TO TYPE' : 'TYPE / PASTE');
  const rows = [
    {
      id: 'host',
      label: s.connecting ? 'STARTING PARTY...' : 'HOST PARTY',
      note: hostNote,
      dim: !!s.connecting,
      detail: 'HOST YOUR RUN + MODS FOR 2-4 REAL PLAYERS',
    },
    {
      id: 'join',
      label: joinLabel,
      note: joinNote,
      editable: true,
      detail: readyCode ? `PRESS ENTER TO JOIN PARTY ${readyCode}` : 'TYPE A 6-CHAR CODE OR CTRL+V AN INVITE LINK',
    },
    {
      id: 'quality',
      label: 'STREAM QUALITY',
      note: `${fps} FPS`,
      detail: '60 FPS FOR CRISP MOTION - 30 FPS LOW BANDWIDTH',
    },
    {
      id: 'back',
      label: 'BACK',
      note: '',
      detail: 'RETURN TO THE MAIN MENU',
    },
  ];
  return {
    title: 'ONLINE MULTIPLAYER',
    codeBanner: '',
    roster: null,
    rows,
    message: s.error || feedback || (s.connecting ? 'CONNECTING TO MULTIPLAYER LOBBY...' : ''),
    error: !!s.error,
    footer: touch ? 'TAP AN OPTION - TAP JOIN CODE TO TYPE' : 'ARROWS MOVE  TYPE CODE  CTRL+V PASTE  ESC BACK',
  };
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
    touch = () => false,
    log = () => {},
  } = opts;

  const M = acquireMenuAssets({ assetsUrl, readAsset, audioContext, log });
  const { A, load, play, measure, surface } = M;
  const { el: overlay, ctx: g } = surface(stage, 'coop-menu', GAME_W * SCALE, GAME_H * SCALE);
  overlay.style.zIndex = '4';

  function measureScaled(text, zoom = 1) { return measure(text) * zoom; }
  function clipScaled(text, width, zoom = 1) {
    if (measureScaled(text, zoom) <= width) return text;
    let t = text;
    while (t.length > 1 && measureScaled(t + '...', zoom) > width) t = t.slice(0, -1);
    return t + '...';
  }
  function drawScaled(ctx, text, x, y, atlas, zoom = 1) {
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

  const st = {
    open: false,
    cursor: 0,
    top: 0,
    joinCode: '',
    feedback: '',
    feedbackTimer: 0,
    caret: true,
    caretTimer: 0,
    model: null,
    geom: null,
  };

  function setFeedback(text, ms = 2400) {
    st.feedback = String(text || '').toUpperCase();
    if (st.feedbackTimer) clearTimeout(st.feedbackTimer);
    st.feedbackTimer = ms > 0 ? setTimeout(() => { st.feedback = ''; st.feedbackTimer = 0; redraw(); }, ms) : 0;
    redraw();
  }

  function copyToClipboard(text, okLabel) {
    if (!text) return;
    if (navigator.clipboard && navigator.clipboard.writeText) {
      navigator.clipboard.writeText(text).then(
        () => setFeedback(okLabel),
        () => { try { window.prompt('Copy:', text); } catch { /* headless */ } setFeedback(okLabel); },
      );
    } else {
      try { window.prompt('Copy:', text); } catch { /* headless */ }
      setFeedback(okLabel);
    }
  }

  function refreshModel() {
    const snap = coopHost && typeof coopHost.snapshot === 'function' ? coopHost.snapshot() : null;
    st.model = buildCoopMenuModel({
      snap,
      joinCode: st.joinCode,
      feedback: st.feedback,
      touch: !!touch(),
    });
    const n = st.model.rows.length;
    if (st.cursor >= n) st.cursor = Math.max(0, n - 1);
    if (st.cursor < 0) st.cursor = 0;
  }

  function draw() {
    if (!st.open || !M.isReady()) return;
    refreshModel();
    const model = st.model;
    const rows = model.rows;
    const px = Math.round((GAME_W - PANEL_W) / 2);
    const py = Math.round((GAME_H - PANEL_H) / 2);

    g.clearRect(0, 0, overlay.width, overlay.height);
    // Subtle dark scrim over the dead EOS screen so the Isaac parchment sits cleanly centered
    g.fillStyle = 'rgba(0, 0, 0, 0.42)';
    g.fillRect(0, 0, overlay.width, overlay.height);

    // Hand-drawn Isaac parchment sheet
    g.drawImage(A.paper, 0, 0, A.paper.width, A.paper.height, px * SCALE, py * SCALE, PANEL_W * SCALE, PANEL_H * SCALE);

    // Title
    const titleY = py + TOP_PAD;
    drawScaled(g, model.title, px + Math.round((PANEL_W - measureScaled(model.title, TITLE_ZOOM)) / 2), titleY, A.atlas, TITLE_ZOOM);

    // Subtle ink rule under title
    const ruleY = titleY + 17;
    g.fillStyle = 'rgba(54, 47, 45, 0.28)';
    g.fillRect((px + SIDE) * SCALE, ruleY * SCALE, (PANEL_W - SIDE * 2) * SCALE, SCALE);

    let y = ruleY + 5;
    if (model.codeBanner) {
      drawScaled(g, model.codeBanner, px + Math.round((PANEL_W - measureScaled(model.codeBanner, CODE_ZOOM)) / 2), y, A.atlas, CODE_ZOOM);
      y += 17;
    }
    if (model.roster && model.roster.length) {
      const colW = Math.floor((PANEL_W - SIDE * 2) / 4);
      for (let i = 0; i < model.roster.length; i++) {
        const txt = clipScaled(model.roster[i], colW - 4, ROSTER_ZOOM);
        const rx = px + SIDE + i * colW + Math.round((colW - measureScaled(txt, ROSTER_ZOOM)) / 2);
        const active = !txt.endsWith('OPEN');
        drawScaled(g, txt, rx, y, active ? A.atlas : A.atlasLight, ROSTER_ZOOM);
      }
      y += 14;
      g.fillStyle = 'rgba(54, 47, 45, 0.18)';
      g.fillRect((px + SIDE) * SCALE, (y - 2) * SCALE, (PANEL_W - SIDE * 2) * SCALE, SCALE);
      y += 3;
    } else {
      y += 3;
    }

    const rowH = model.codeBanner ? ROW_H_HOST : ROW_H_IDLE;
    // Keep both footer lines comfortably inside the parchment paper's bottom torn margin
    const footLine1Y = py + PANEL_H - 59;
    const footLine2Y = py + PANEL_H - 47;
    const availH = footLine1Y - 6 - y;
    const span = Math.max(1, Math.min(rows.length, Math.floor(availH / rowH)));
    if (st.cursor < st.top) st.top = st.cursor;
    if (st.cursor >= st.top + span) st.top = st.cursor - span + 1;
    if (st.top > Math.max(0, rows.length - span)) st.top = Math.max(0, rows.length - span);
    if (st.top < 0) st.top = 0;

    const [cx, cy, cw, ch] = A.menu.rects.cursor;
    const curW = Math.round(cw * ROW_ZOOM), curH = Math.round(ch * ROW_ZOOM);
    const textX = px + SIDE + 12;
    const rowsY = y;
    for (let i = st.top; i < Math.min(rows.length, st.top + span); i++) {
      const row = rows[i];
      const ry = rowsY + (i - st.top) * rowH;
      const selected = i === st.cursor;
      let label = row.label;
      if (row.editable && selected && st.joinCode.length < 6 && st.caret) {
        label = `JOIN CODE: ${st.joinCode}_`;
      }
      const noteW = row.note ? measureScaled(row.note, ROW_ZOOM) : 0;
      const maxLabelW = PANEL_W - SIDE - RIGHT - 14 - (noteW ? noteW + 10 : 0);
      drawScaled(g, clipScaled(label, maxLabelW, ROW_ZOOM), textX, ry, selected ? A.atlas : (row.dim ? A.atlasLight : A.atlas), ROW_ZOOM);
      if (row.note) {
        drawScaled(g, row.note, px + PANEL_W - RIGHT - noteW, ry, selected ? A.atlas : A.atlasLight, ROW_ZOOM);
      }
      if (selected) {
        g.drawImage(A.sheet, cx, cy, cw, ch, Math.round((textX - curW - 3) * SCALE), Math.round((ry + (rowH - curH) / 2 - 2) * SCALE), curW * SCALE, curH * SCALE);
      }
    }

    // Subtle divider above footer, then 2 crisp lines well inside the parchment
    g.fillStyle = 'rgba(54, 47, 45, 0.16)';
    g.fillRect((px + SIDE) * SCALE, (footLine1Y - 4) * SCALE, (PANEL_W - SIDE * 2) * SCALE, SCALE);
    const cur = rows[st.cursor];
    const line1 = model.message || (cur && cur.detail) || '';
    const line2 = model.footer || '';
    const maxFootW = PANEL_W - SIDE * 2;
    if (line1) drawScaled(g, clipScaled(line1, maxFootW, FOOT_ZOOM), px + SIDE, footLine1Y, model.message ? A.atlas : A.atlasLight, FOOT_ZOOM);
    if (line2) drawScaled(g, clipScaled(line2, maxFootW, FOOT_ZOOM), px + SIDE, footLine2Y, A.atlasLight, FOOT_ZOOM);

    st.geom = { px, py, w: PANEL_W, h: PANEL_H, rowsY, span, rowH };
  }

  function redraw() {
    if (st.open) draw();
  }

  function toggleQuality() {
    if (!coopHost) return;
    const snap = coopHost.snapshot();
    const next = snap.fps === 30 ? 60 : 30;
    if (typeof coopHost.setFps === 'function') coopHost.setFps(next);
    setFeedback(`STREAM QUALITY: ${next} FPS`, 1800);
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
    close(null, false);
    if (onJoinCode) onJoinCode(code);
  }

  function executeRow(row) {
    if (!row || row.dim) return;
    if (row.id === 'host') {
      if (!coopHost) return;
      const snap = coopHost.snapshot();
      coopHost.start(snap.fps || 60).then(
        (code) => setFeedback(`PARTY ${code} READY - COPY LINK!`, 3200),
        (err) => setFeedback((err && err.message) || 'COULD NOT START PARTY', 3500),
      );
      return;
    }
    if (row.id === 'join') { triggerJoin(); return; }
    if (row.id === 'quality') { toggleQuality(); return; }
    if (row.id === 'copy-link') {
      const snap = coopHost && coopHost.snapshot();
      if (snap && snap.inviteUrl) copyToClipboard(snap.inviteUrl, 'INVITE LINK COPIED!');
      return;
    }
    if (row.id === 'copy-code') {
      const snap = coopHost && coopHost.snapshot();
      if (snap && snap.code) copyToClipboard(snap.code, `CODE ${snap.code} COPIED!`);
      return;
    }
    if (row.id === 'stop') {
      if (coopHost) coopHost.stop();
      setFeedback('PARTY CLOSED', 2000);
      return;
    }
    if (row.id === 'back') {
      close('back', true);
      return;
    }
    if (row.peerId && coopHost) {
      coopHost.kick(row.peerId);
      setFeedback('PLAYER REMOVED', 2000);
    }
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

  async function open() {
    if (st.open) return;
    st.cursor = 0;
    st.top = 0;
    st.feedback = '';
    try { await load(); } catch (e) { log(`[coop-menu] art: ${e.message}`); return; }
    st.open = true;
    overlay.hidden = false;
    play('open');
    if (st.caretTimer) clearInterval(st.caretTimer);
    st.caretTimer = setInterval(() => { st.caret = !st.caret; redraw(); }, 500);
    draw();
  }

  function close(sound = 'back', exitScreen = false) {
    if (!st.open) return;
    st.open = false;
    overlay.hidden = true;
    if (st.caretTimer) { clearInterval(st.caretTimer); st.caretTimer = 0; }
    if (st.feedbackTimer) { clearTimeout(st.feedbackTimer); st.feedbackTimer = 0; }
    try { softInput.blur(); } catch { /* gone */ }
    if (sound) play(sound);
    if (exitScreen && typeof onExitScreen === 'function') onExitScreen();
  }

  function onKey(ev, down) {
    if (!st.open) return false;
    if (!down) return true;
    refreshModel();
    const rows = st.model.rows;
    const n = rows.length;
    const cur = rows[st.cursor];
    const code = ev.code;
    const key = ev.key || '';

    // Allow Ctrl+V / Cmd+V to flow to the browser paste event
    if ((ev.ctrlKey || ev.metaKey) && (code === 'KeyV' || key.toLowerCase() === 'v')) {
      return false;
    }

    const onJoinRow = !!(cur && cur.editable);

    // Direct 6-char code typing when on the JOIN CODE row (or when typing digits anywhere in idle mode)
    if (onJoinRow && !ev.ctrlKey && !ev.metaKey && !ev.altKey && /^[a-zA-Z0-9]$/.test(key)) {
      if (st.joinCode.length < 6) {
        st.joinCode += key.toUpperCase();
        softInput.value = st.joinCode;
        play('move');
        redraw();
      }
      return true;
    }
    if (onJoinRow && code === 'Backspace' && st.joinCode.length > 0) {
      st.joinCode = st.joinCode.slice(0, -1);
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
    if ((code === 'ArrowLeft' || code === 'ArrowRight') && cur && cur.id === 'quality') {
      play('select');
      toggleQuality();
      return true;
    }
    if (code === 'Enter' || (code === 'Space' && !onJoinRow)) {
      if (cur && !cur.dim) { play('select'); executeRow(cur); }
      return true;
    }
    if (code === 'Escape' || (code === 'Backspace' && !onJoinRow)) {
      close('back', true);
      return true;
    }
    return true;
  }

  function hit(gx, gy) {
    if (!st.open || !st.model || !st.geom) return null;
    const m = st.geom;
    if (gx < m.px || gx >= m.px + m.w || gy < m.py || gy >= m.py + m.h) return { outside: true };
    const relY = gy - m.rowsY;
    if (relY >= 0 && relY < m.span * m.rowH) {
      const i = st.top + Math.floor(relY / m.rowH);
      if (i >= 0 && i < st.model.rows.length) return { row: i };
    }
    return {};
  }

  function hover(gx, gy) {
    const h = hit(gx, gy);
    if (!h || typeof h.row !== 'number') return;
    if (h.row !== st.cursor) { st.cursor = h.row; play('move'); redraw(); }
  }

  function tapRow(i) {
    if (!st.open || !st.model) return;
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
    if (!row.dim) { play('select'); executeRow(row); }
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
    destroy,
    onKey,
    hit,
    hover,
    tapRow,
    redraw,
    isOpen: () => st.open,
    cursor: () => st.cursor,
    joinCode: () => st.joinCode,
    setJoinCode: (v) => { st.joinCode = sanitizeJoinDraft(v); softInput.value = st.joinCode; redraw(); },
    element: () => overlay,
    preload: load,
  };
}
