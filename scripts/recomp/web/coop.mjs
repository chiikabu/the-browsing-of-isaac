// coop.mjs -- browser-native True 2-4P Online Co-op via WebRTC (issue #28, Arch B).
//
// Host runs native Repentance+ (Wasm + WebGL2 + WebAudio) and streams crisp 960x540
// video (present-synced via captureStream(0) + requestFrame() when supported, detail
// contentHint, maintain-resolution, hardware H.264/VP9 preference, high start bitrate)
// and 10 ms stereo Opus audio over peer-to-peer WebRTC to up to 3 Guests matched by a
// 6-character party code or invite link (?coop=XXXXXX).
//
// Guests skip downloading Wasm/archives entirely (<1 s join, works on phones/iOS Safari
// without JSPI) and flush 14-byte binary XInput snapshots immediately on key/touch edges
// (plus 60 Hz gamepad poll) over an unordered, zero-retransmit RTCDataChannel.
// Host reserves XInput slot 0 for its local gamepad and injects remote guests P2..P4
// strictly into XInput slots 1..3 so Repentance's native True Co-op Character Select
// Wheel spawns real independent EntityPlayers -- including with all mods!
import { XI, xinputState, rumble } from './gamepad.mjs';

export const DEFAULT_SIGNAL_URL = 'wss://tboi.online/coop';
export const DEFAULT_ICE_SERVERS = [
  { urls: ['stun:stun.l.google.com:19302', 'stun:stun1.l.google.com:19302'] },
  { urls: 'stun:stun.cloudflare.com:3478' },
];
const FALLBACK_PUBLIC_ORIGIN = 'https://tboi.online/';

const PKT_PAD = 1;
const PKT_RUMBLE = 2;
const PKT_PING = 3;
const PKT_PONG = 4;
const PKT_PICK = 5;
const PKT_STATE = 6;

// All 34 playable Repentance+ characters mapped to native PlayerType IDs and
// OnlineLobbyCharacters.png frame indices (1..17 Normal, 19..35 Tainted).
export const COOP_CHARACTERS = Object.freeze([
  { id: 0,  name: 'ISAAC',         frame: 1,  tainted: false },
  { id: 1,  name: 'MAGDALENE',     frame: 2,  tainted: false },
  { id: 2,  name: 'CAIN',          frame: 3,  tainted: false },
  { id: 3,  name: 'JUDAS',         frame: 4,  tainted: false },
  { id: 4,  name: '???',           frame: 5,  tainted: false },
  { id: 5,  name: 'EVE',           frame: 6,  tainted: false },
  { id: 6,  name: 'SAMSON',        frame: 7,  tainted: false },
  { id: 7,  name: 'AZAZEL',        frame: 8,  tainted: false },
  { id: 8,  name: 'LAZARUS',       frame: 9,  tainted: false },
  { id: 9,  name: 'EDEN',          frame: 10, tainted: false },
  { id: 10, name: 'THE LOST',      frame: 11, tainted: false },
  { id: 13, name: 'LILITH',        frame: 12, tainted: false },
  { id: 14, name: 'KEEPER',        frame: 13, tainted: false },
  { id: 15, name: 'APOLLYON',      frame: 14, tainted: false },
  { id: 16, name: 'THE FORGOTTEN', frame: 15, tainted: false },
  { id: 18, name: 'BETHANY',       frame: 16, tainted: false },
  { id: 19, name: 'JACOB & ESAU',  frame: 17, tainted: false },
  { id: 21, name: 'T. ISAAC',      frame: 19, tainted: true },
  { id: 22, name: 'T. MAGDALENE',  frame: 20, tainted: true },
  { id: 23, name: 'T. CAIN',       frame: 21, tainted: true },
  { id: 24, name: 'T. JUDAS',      frame: 22, tainted: true },
  { id: 25, name: 'T. ???',        frame: 23, tainted: true },
  { id: 26, name: 'T. EVE',        frame: 24, tainted: true },
  { id: 27, name: 'T. SAMSON',     frame: 25, tainted: true },
  { id: 28, name: 'T. AZAZEL',     frame: 26, tainted: true },
  { id: 29, name: 'T. LAZARUS',    frame: 27, tainted: true },
  { id: 30, name: 'T. EDEN',       frame: 28, tainted: true },
  { id: 31, name: 'T. LOST',       frame: 29, tainted: true },
  { id: 32, name: 'T. LILITH',     frame: 30, tainted: true },
  { id: 33, name: 'T. KEEPER',     frame: 31, tainted: true },
  { id: 34, name: 'T. APOLLYON',   frame: 32, tainted: true },
  { id: 35, name: 'T. FORGOTTEN',  frame: 33, tainted: true },
  { id: 36, name: 'T. BETHANY',    frame: 34, tainted: true },
  { id: 37, name: 'T. JACOB',      frame: 35, tainted: true },
]);

export function findCoopCharacter(id) {
  const n = Number(id);
  return COOP_CHARACTERS.find((c) => c.id === n) || COOP_CHARACTERS[0];
}

// ---- pure helpers (unit-testable without DOM / WebRTC) -------------------------

export function normalizeCoopCode(raw) {
  const s = String(raw == null ? '' : raw).trim().toUpperCase().replace(/[^A-Z0-9]/g, '');
  return s.length === 6 ? s : null;
}

export function isHttpOrigin(baseHref = typeof document !== 'undefined' ? document.baseURI : FALLBACK_PUBLIC_ORIGIN) {
  try {
    const p = new URL(baseHref).protocol;
    return p === 'http:' || p === 'https:';
  } catch {
    return false;
  }
}

export function extractJoinSignal(raw) {
  const s = String(raw == null ? '' : raw).trim();
  if (!s) return null;
  try {
    const u = new URL(s);
    const sig = u.searchParams.get('signal');
    if (sig && /^wss?:\/\//i.test(sig)) return sig;
  } catch { /* not a URL */ }
  const m = /[?&]signal=([^&#]+)/i.exec(s);
  if (m) {
    try {
      const dec = decodeURIComponent(m[1]);
      if (/^wss?:\/\//i.test(dec)) return dec;
    } catch { /* malformed */ }
  }
  return null;
}

export function coopInviteUrl(code, baseHref = typeof document !== 'undefined' ? document.baseURI : FALLBACK_PUBLIC_ORIGIN) {
  const clean = normalizeCoopCode(code);
  if (!clean) return '';
  let url;
  try {
    url = new URL(baseHref);
    if (url.protocol !== 'http:' && url.protocol !== 'https:') url = new URL(FALLBACK_PUBLIC_ORIGIN);
  } catch {
    url = new URL(FALLBACK_PUBLIC_ORIGIN);
  }
  url.search = '';
  url.hash = '';
  url.searchParams.set('coop', clean);
  return url.href;
}

export function coopSharePayload(code, baseHref = typeof document !== 'undefined' ? document.baseURI : FALLBACK_PUBLIC_ORIGIN) {
  const clean = normalizeCoopCode(code);
  if (!clean) return { mode: 'code', label: 'COPY CODE', text: '', copiedMsg: '' };
  if (isHttpOrigin(baseHref)) {
    return { mode: 'link', label: 'COPY LINK', text: coopInviteUrl(clean, baseHref), copiedMsg: 'INVITE LINK COPIED!' };
  }
  return { mode: 'code', label: 'COPY CODE', text: clean, copiedMsg: `CODE ${clean} COPIED!` };
}

export function resolveSignalUrl(params, fallback = DEFAULT_SIGNAL_URL) {
  const override = params && typeof params.get === 'function' ? params.get('signal') : null;
  if (override && /^wss?:\/\//i.test(override)) return override;
  if (typeof window !== 'undefined' && typeof window.isaacCoopSignalUrl === 'string' && /^wss?:\/\//i.test(window.isaacCoopSignalUrl)) {
    return window.isaacCoopSignalUrl;
  }
  return fallback;
}

export function isNewerSeq(next, prev) {
  if (prev < 0) return true;
  const diff = (next - prev) & 0xff;
  return diff > 0 && diff < 128;
}

export function encodePadPacket(seq, st) {
  const buf = new ArrayBuffer(14);
  const dv = new DataView(buf);
  dv.setUint8(0, PKT_PAD);
  dv.setUint8(1, seq & 0xff);
  dv.setUint16(2, (st.buttons | 0) & 0xffff, true);
  dv.setUint8(4, Math.max(0, Math.min(255, st.lt | 0)));
  dv.setUint8(5, Math.max(0, Math.min(255, st.rt | 0)));
  dv.setInt16(6, Math.max(-32768, Math.min(32767, st.lx | 0)), true);
  dv.setInt16(8, Math.max(-32768, Math.min(32767, st.ly | 0)), true);
  dv.setInt16(10, Math.max(-32768, Math.min(32767, st.rx | 0)), true);
  dv.setInt16(12, Math.max(-32768, Math.min(32767, st.ry | 0)), true);
  return buf;
}

export function decodePadPacket(raw) {
  const buf = raw instanceof ArrayBuffer ? raw : (ArrayBuffer.isView(raw) ? raw.buffer.slice(raw.byteOffset, raw.byteOffset + raw.byteLength) : null);
  if (!buf || buf.byteLength < 14) return null;
  const dv = new DataView(buf);
  if (dv.getUint8(0) !== PKT_PAD) return null;
  return {
    seq: dv.getUint8(1),
    state: {
      buttons: dv.getUint16(2, true),
      lt: dv.getUint8(4),
      rt: dv.getUint8(5),
      lx: dv.getInt16(6, true),
      ly: dv.getInt16(8, true),
      rx: dv.getInt16(10, true),
      ry: dv.getInt16(12, true),
    },
  };
}

export function encodeRumblePacket(left, right) {
  const buf = new ArrayBuffer(5);
  const dv = new DataView(buf);
  dv.setUint8(0, PKT_RUMBLE);
  dv.setUint16(1, Math.max(0, Math.min(65535, left | 0)), true);
  dv.setUint16(3, Math.max(0, Math.min(65535, right | 0)), true);
  return buf;
}

export function decodeRumblePacket(raw) {
  const buf = raw instanceof ArrayBuffer ? raw : (ArrayBuffer.isView(raw) ? raw.buffer.slice(raw.byteOffset, raw.byteOffset + raw.byteLength) : null);
  if (!buf || buf.byteLength < 5) return null;
  const dv = new DataView(buf);
  if (dv.getUint8(0) !== PKT_RUMBLE) return null;
  return { left: dv.getUint16(1, true), right: dv.getUint16(3, true) };
}

export function encodePingPacket(ts, pong = false) {
  const buf = new ArrayBuffer(9);
  const dv = new DataView(buf);
  dv.setUint8(0, pong ? PKT_PONG : PKT_PING);
  dv.setFloat64(1, Number(ts) || 0, true);
  return buf;
}

export function decodePingPacket(raw) {
  const buf = raw instanceof ArrayBuffer ? raw : (ArrayBuffer.isView(raw) ? raw.buffer.slice(raw.byteOffset, raw.byteOffset + raw.byteLength) : null);
  if (!buf || buf.byteLength < 9) return null;
  const dv = new DataView(buf);
  const kind = dv.getUint8(0);
  if (kind !== PKT_PING && kind !== PKT_PONG) return null;
  return { pong: kind === PKT_PONG, ts: dv.getFloat64(1, true) };
}

export function encodePickPacket(charId, flags = 0) {
  const buf = new ArrayBuffer(3);
  const dv = new DataView(buf);
  dv.setUint8(0, PKT_PICK);
  dv.setUint8(1, (charId | 0) & 0xff);
  dv.setUint8(2, (flags | 0) & 0xff);
  return buf;
}

export function decodePickPacket(raw) {
  const buf = raw instanceof ArrayBuffer ? raw : (ArrayBuffer.isView(raw) ? raw.buffer.slice(raw.byteOffset, raw.byteOffset + raw.byteLength) : null);
  if (!buf || buf.byteLength < 3) return null;
  const dv = new DataView(buf);
  if (dv.getUint8(0) !== PKT_PICK) return null;
  const flags = dv.getUint8(2);
  return { charId: dv.getUint8(1), ready: !!(flags & 1), spawn: !!(flags & 2), flags };
}

// Character unlock 64-bit mask helpers (PlayerTypes 0..63; Isaac = 0 is always unlocked).
export const ALL_UNLOCKED_MASK = Object.freeze({ lo: 0xffffffff, hi: 0xffffffff });
export const DEFAULT_UNLOCKED_MASK = Object.freeze({ lo: 1, hi: 0 });

export function isCharUnlocked(mask, charId) {
  const id = charId | 0;
  if (id === 0) return true;
  if (id < 0 || id >= 64) return false;
  if (!mask) return true;
  return id < 32 ? Boolean(((mask.lo >>> 0) >>> id) & 1) : Boolean(((mask.hi >>> 0) >>> (id - 32)) & 1);
}

export function buildUnlockMask(isUnlockedFn) {
  let lo = 1, hi = 0; // bit 0 (Isaac) always unlocked
  if (typeof isUnlockedFn === 'function') {
    for (const ch of COOP_CHARACTERS) {
      if (ch.id === 0) continue;
      let ok = false;
      try { ok = !!isUnlockedFn(ch.id); } catch { ok = false; }
      if (!ok) continue;
      if (ch.id < 32) lo = (lo | (1 << ch.id)) >>> 0;
      else if (ch.id < 64) hi = (hi | (1 << (ch.id - 32))) >>> 0;
    }
  }
  return { lo: lo >>> 0, hi: hi >>> 0 };
}

// Host -> Guest session state packet (12 bytes; decoder stays compatible with legacy 4-byte packets):
// mode: 0 = menu/idle, 1 = 4P Steam-style lobby, 2 = active run
export function encodeStatePacket(mode, slotActive, hostCharId = 0, unlockLo = 0xffffffff, unlockHi = 0xffffffff) {
  const buf = new ArrayBuffer(12);
  const dv = new DataView(buf);
  dv.setUint8(0, PKT_STATE);
  dv.setUint8(1, (mode | 0) & 0xff);
  dv.setUint8(2, slotActive ? 1 : 0);
  dv.setUint8(3, (hostCharId | 0) & 0xff);
  dv.setUint32(4, unlockLo >>> 0, true);
  dv.setUint32(8, unlockHi >>> 0, true);
  return buf;
}

export function decodeStatePacket(raw) {
  const buf = raw instanceof ArrayBuffer ? raw : (ArrayBuffer.isView(raw) ? raw.buffer.slice(raw.byteOffset, raw.byteOffset + raw.byteLength) : null);
  if (!buf || buf.byteLength < 4) return null;
  const dv = new DataView(buf);
  if (dv.getUint8(0) !== PKT_STATE) return null;
  const unlockLo = buf.byteLength >= 12 ? dv.getUint32(4, true) : 0xffffffff;
  const unlockHi = buf.byteLength >= 12 ? dv.getUint32(8, true) : 0xffffffff;
  return { mode: dv.getUint8(1), slotActive: dv.getUint8(2) !== 0, hostCharId: dv.getUint8(3), unlockLo, unlockHi };
}

// Stream quality presets: exact integer multiples of Isaac's 480x270 internal resolution so
// YUV 4:2:0 chroma subsampling stays razor-sharp (1080p = 4x -> full 960x540 chroma!).
export const COOP_QUALITIES = Object.freeze([
  Object.freeze({ id: '1080p60', label: '1080P 60', width: 1920, height: 1080, fps: 60, bitrates: [10000000, 7000000, 5000000], startKbps: 6000, minKbps: 2500 }),
  Object.freeze({ id: '1080p30', label: '1080P 30', width: 1920, height: 1080, fps: 30, bitrates: [6000000, 4500000, 3500000], startKbps: 4000, minKbps: 1800 }),
  Object.freeze({ id: '540p60', label: '540P 60', width: 960, height: 540, fps: 60, bitrates: [5500000, 4000000, 3000000], startKbps: 3500, minKbps: 1500 }),
  Object.freeze({ id: '540p30', label: '540P 30', width: 960, height: 540, fps: 30, bitrates: [3500000, 2600000, 2000000], startKbps: 2500, minKbps: 1000 }),
]);

export function findCoopQuality(idOrFps) {
  if (typeof idOrFps === 'string') {
    const hit = COOP_QUALITIES.find((q) => q.id === idOrFps);
    if (hit) return hit;
  }
  if (idOrFps === 30) return COOP_QUALITIES[3];
  return COOP_QUALITIES[0];
}

// Adaptive per-peer video bitrate (bps) for crisp pixel art across 1..3 guests.
export function adaptiveVideoBitrate(peerCount = 1, fpsOrQuality = 60) {
  const n = Math.max(1, peerCount | 0);
  if (typeof fpsOrQuality === 'string') {
    const q = findCoopQuality(fpsOrQuality);
    return q.bitrates[Math.min(q.bitrates.length - 1, n - 1)];
  }
  if (fpsOrQuality < 60) return n === 1 ? 3500000 : n === 2 ? 2600000 : 2000000;
  return n === 1 ? 5500000 : n === 2 ? 4000000 : 3000000;
}

// Enhance SDP for immediate sharp 960x540 pixel art (bypassing WebRTC's 300 kbps ramp-up)
// and 10 ms stereo Opus audio (cutting audio playout latency and keeping music crisp).
export function mungeSdp(sdp, { maxBitrateKbps = 5500, startBitrateKbps = 3500, minBitrateKbps = 1500 } = {}) {
  if (typeof sdp !== 'string' || !sdp) return sdp;
  const nl = sdp.includes('\r\n') ? '\r\n' : '\n';
  const lines = sdp.split(/\r?\n/);
  const maxK = Math.max(1000, Math.round(maxBitrateKbps));
  const startK = Math.min(maxK, Math.max(1000, Math.round(startBitrateKbps)));
  const minK = Math.min(startK, Math.max(500, Math.round(minBitrateKbps)));

  // Collect Opus and video codec payload types per media section.
  const opusPts = new Set();
  const videoPts = new Set();
  const rtxPts = new Set();
  let section = '';
  for (let i = 0; i < lines.length; i++) {
    const ln = lines[i];
    if (ln.startsWith('m=')) {
      section = ln.startsWith('m=video') ? 'video' : ln.startsWith('m=audio') ? 'audio' : 'other';
      continue;
    }
    const rm = /^a=rtpmap:(\d+)\s+([^\s/]+)/i.exec(ln);
    if (!rm) continue;
    const pt = rm[1], codec = rm[2].toLowerCase();
    if (section === 'audio' && codec === 'opus') opusPts.add(pt);
    else if (section === 'video') {
      if (codec === 'rtx' || codec === 'red' || codec === 'ulpfec' || codec === 'flexfec-03') rtxPts.add(pt);
      else videoPts.add(pt);
    }
  }

  const upsertFmtpParams = (existing, pairs) => {
    const parts = existing ? existing.split(';').map((s) => s.trim()).filter(Boolean) : [];
    const seen = new Map();
    for (let i = 0; i < parts.length; i++) {
      const eq = parts[i].indexOf('=');
      if (eq > 0) seen.set(parts[i].slice(0, eq).trim().toLowerCase(), i);
    }
    for (const [k, v] of pairs) {
      const kl = k.toLowerCase();
      if (seen.has(kl)) parts[seen.get(kl)] = `${k}=${v}`;
      else parts.push(`${k}=${v}`);
    }
    return parts.join(';');
  };

  const out = [];
  const seenVideoFmtp = new Set();
  const seenOpusFmtp = new Set();
  let cur = '';
  let insertedVideoBw = false;
  for (let i = 0; i < lines.length; i++) {
    let ln = lines[i];
    if (ln.startsWith('m=')) {
      if (cur === 'video') {
        for (const pt of videoPts) {
          if (!seenVideoFmtp.has(pt)) {
            out.push(`a=fmtp:${pt} x-google-start-bitrate=${startK};x-google-min-bitrate=${minK};x-google-max-bitrate=${maxK}`);
          }
        }
      } else if (cur === 'audio') {
        for (const pt of opusPts) {
          if (!seenOpusFmtp.has(pt)) {
            out.push(`a=fmtp:${pt} stereo=1;sprop-stereo=1;maxaveragebitrate=128000;usedtx=0;useinbandfec=1;minptime=10`);
          }
        }
      }
      cur = ln.startsWith('m=video') ? 'video' : ln.startsWith('m=audio') ? 'audio' : 'other';
      insertedVideoBw = false;
      out.push(ln);
      if (cur === 'audio') out.push('a=ptime:10');
      continue;
    }
    if (cur === 'video') {
      if (ln.startsWith('c=')) {
        out.push(ln);
        if (!insertedVideoBw) { out.push(`b=AS:${maxK}`); insertedVideoBw = true; }
        continue;
      }
      if (ln.startsWith('b=AS:')) {
        if (!insertedVideoBw) { out.push(`b=AS:${maxK}`); insertedVideoBw = true; }
        continue;
      }
      const fm = /^a=fmtp:(\d+)\s+(.*)$/.exec(ln);
      if (fm && videoPts.has(fm[1]) && !rtxPts.has(fm[1])) {
        seenVideoFmtp.add(fm[1]);
        ln = `a=fmtp:${fm[1]} ${upsertFmtpParams(fm[2], [
          ['x-google-start-bitrate', startK],
          ['x-google-min-bitrate', minK],
          ['x-google-max-bitrate', maxK],
        ])}`;
      }
    } else if (cur === 'audio') {
      if (ln.startsWith('a=ptime:')) continue;
      const fm = /^a=fmtp:(\d+)\s+(.*)$/.exec(ln);
      if (fm && opusPts.has(fm[1])) {
        seenOpusFmtp.add(fm[1]);
        ln = `a=fmtp:${fm[1]} ${upsertFmtpParams(fm[2], [
          ['stereo', 1],
          ['sprop-stereo', 1],
          ['maxaveragebitrate', 128000],
          ['usedtx', 0],
          ['useinbandfec', 1],
          ['minptime', 10],
        ])}`;
      }
    }
    out.push(ln);
  }
  if (cur === 'video') {
    for (const pt of videoPts) {
      if (!seenVideoFmtp.has(pt)) {
        out.push(`a=fmtp:${pt} x-google-start-bitrate=${startK};x-google-min-bitrate=${minK};x-google-max-bitrate=${maxK}`);
      }
    }
  } else if (cur === 'audio') {
    for (const pt of opusPts) {
      if (!seenOpusFmtp.has(pt)) {
        out.push(`a=fmtp:${pt} stereo=1;sprop-stereo=1;maxaveragebitrate=128000;usedtx=0;useinbandfec=1;minptime=10`);
      }
    }
  }
  return out.join(nl);
}

export const NEUTRAL_PAD = Object.freeze({ buttons: 0, lt: 0, rt: 0, lx: 0, ly: 0, rx: 0, ry: 0 });

// Guest keyboard -> standard Repentance XInput layout:
//   WASD: left stick (move / character wheel)
//   Arrows: right stick (4-way tear aiming)
//   Enter / Escape: START (join co-op / pause)
//   Z / J: A (confirm character)      X / K / Backspace: B (back / cancel)
//   Space: LT (active item)           Q: RT (card / pill)
//   E / Shift: LB (bomb)              Ctrl: RB (drop / swap)
//   Tab: BACK (map)
export function keyboardToXInput(held) {
  const has = (code) => !!held && (typeof held.has === 'function' ? held.has(code) : !!held[code]);
  let buttons = 0, lt = 0, rt = 0, lx = 0, ly = 0, rx = 0, ry = 0;
  if (has('KeyA')) lx -= 32768;
  if (has('KeyD')) lx += 32767;
  if (has('KeyW')) ly += 32767;
  if (has('KeyS')) ly -= 32768;
  if (lx < -32768) lx = -32768;
  if (lx > 32767) lx = 32767;
  if (ly < -32768) ly = -32768;
  if (ly > 32767) ly = 32767;

  if (has('ArrowLeft')) rx -= 32768;
  if (has('ArrowRight')) rx += 32767;
  if (has('ArrowUp')) ry += 32767;
  if (has('ArrowDown')) ry -= 32768;
  if (rx < -32768) rx = -32768;
  if (rx > 32767) rx = 32767;
  if (ry < -32768) ry = -32768;
  if (ry > 32767) ry = 32767;

  if (has('Enter') || has('Escape')) buttons |= XI.START;
  if (has('Tab')) buttons |= XI.BACK;
  if (has('KeyE') || has('ShiftLeft') || has('ShiftRight')) buttons |= XI.LB;
  if (has('ControlLeft') || has('ControlRight')) buttons |= XI.RB;
  if (has('KeyZ') || has('KeyJ')) buttons |= XI.A;
  if (has('KeyX') || has('KeyK') || has('Backspace')) buttons |= XI.B;
  if (has('Space')) lt = 255;
  if (has('KeyQ')) rt = 255;
  return { buttons, lt, rt, lx, ly, rx, ry };
}

export function mergeXInput(...states) {
  let buttons = 0, lt = 0, rt = 0, lx = 0, ly = 0, rx = 0, ry = 0;
  for (const s of states) {
    if (!s) continue;
    buttons |= (s.buttons | 0) & 0xffff;
    if ((s.lt | 0) > lt) lt = s.lt | 0;
    if ((s.rt | 0) > rt) rt = s.rt | 0;
    if (Math.abs(s.lx | 0) > Math.abs(lx)) lx = s.lx | 0;
    if (Math.abs(s.ly | 0) > Math.abs(ly)) ly = s.ly | 0;
    if (Math.abs(s.rx | 0) > Math.abs(rx)) rx = s.rx | 0;
    if (Math.abs(s.ry | 0) > Math.abs(ry)) ry = s.ry | 0;
  }
  return { buttons, lt, rt, lx, ly, rx, ry };
}

export const padStateKey = (s) => `${s.buttons}|${s.lt}|${s.rt}|${s.lx}|${s.ly}|${s.rx}|${s.ry}`;

// Virtual remote controller registry on the Host.
// By default (reserveSlot0=true / minSlot=1), XInput slot 0 stays reserved for Host's
// local gamepad and remote guests P2..P4 occupy dedicated XInput slots 1, 2, 3 without
// colliding with Host or shifting slots when another peer disconnects.
export function createVirtualPadRegistry({ maxSlots = 4, minSlot, reserveSlot0 = true, staleMs = 2500, now = () => performance.now() } = {}) {
  const firstSlot = typeof minSlot === 'number' ? Math.max(0, minSlot | 0) : (reserveSlot0 ? 1 : 0);
  const entries = new Map();  // peerId -> { peerId, slot, state, lastKey, packet, lastSeq, updatedAt }
  const slotMap = new Map();  // slot -> peerId
  const order = [];           // insertion order of connected remote peers

  function pickFreeSlot(hint) {
    const h = typeof hint === 'number' ? (hint | 0) : -1;
    if (h >= firstSlot && h < maxSlots && !slotMap.has(h)) return h;
    for (let s = firstSlot; s < maxSlots; s++) {
      if (!slotMap.has(s)) return s;
    }
    return -1;
  }

  function attach(peerId, slotHint) {
    const id = String(peerId);
    if (entries.has(id)) return entries.get(id);
    const slot = pickFreeSlot(slotHint);
    if (slot < 0) return null;
    const rec = {
      peerId: id,
      slot,
      state: { ...NEUTRAL_PAD },
      lastKey: padStateKey(NEUTRAL_PAD),
      packet: 1,
      lastSeq: -1,
      updatedAt: now(),
    };
    entries.set(id, rec);
    slotMap.set(slot, id);
    order.push(id);
    return rec;
  }

  function detach(peerId) {
    const id = String(peerId);
    const rec = entries.get(id);
    if (!rec) return false;
    entries.delete(id);
    if (slotMap.get(rec.slot) === id) slotMap.delete(rec.slot);
    const idx = order.indexOf(id);
    if (idx >= 0) order.splice(idx, 1);
    return true;
  }

  function clear() {
    entries.clear();
    slotMap.clear();
    order.length = 0;
  }

  function update(peerId, seq, nextState) {
    const rec = entries.get(String(peerId));
    if (!rec || !nextState) return false;
    if (typeof seq === 'number' && !isNewerSeq(seq, rec.lastSeq)) return false;
    if (typeof seq === 'number') rec.lastSeq = seq & 0xff;
    rec.updatedAt = now();
    const k = padStateKey(nextState);
    if (k !== rec.lastKey) {
      rec.lastKey = k;
      rec.state = {
        buttons: (nextState.buttons | 0) & 0xffff,
        lt: Math.max(0, Math.min(255, nextState.lt | 0)),
        rt: Math.max(0, Math.min(255, nextState.rt | 0)),
        lx: Math.max(-32768, Math.min(32767, nextState.lx | 0)),
        ly: Math.max(-32768, Math.min(32767, nextState.ly | 0)),
        rx: Math.max(-32768, Math.min(32767, nextState.rx | 0)),
        ry: Math.max(-32768, Math.min(32767, nextState.ry | 0)),
      };
      rec.packet = (rec.packet + 1) >>> 0;
    }
    return true;
  }

  function peerAt(slot, localCount = 0) {
    const s = slot | 0;
    if (s < firstSlot || s >= maxSlots) return null;
    if (firstSlot === 0 && localCount > 0) {
      const idx = s - Math.max(0, localCount | 0);
      if (idx < 0 || idx >= order.length) return null;
      return entries.get(order[idx]) || null;
    }
    const id = slotMap.get(s);
    return id != null ? (entries.get(id) || null) : null;
  }

  function stateFor(slot, localCount = 0) {
    const rec = peerAt(slot, localCount);
    if (!rec) return null;
    if (staleMs > 0 && now() - rec.updatedAt > staleMs) {
      return { packet: rec.packet, ...NEUTRAL_PAD };
    }
    return { packet: rec.packet, ...rec.state };
  }

  return {
    attach,
    detach,
    clear,
    update,
    peerAt,
    stateFor,
    slotOf: (peerId) => { const r = entries.get(String(peerId)); return r ? r.slot : -1; },
    hasAny: () => entries.size > 0,
    count: () => entries.size,
    peers: () => order.slice(),
    firstSlot,
  };
}

// ---- WebRTC codec/sender/receiver helpers --------------------------------------

function preferCrispVideoCodecs(pc) {
  try {
    if (typeof RTCRtpReceiver === 'undefined' || typeof RTCRtpReceiver.getCapabilities !== 'function') return;
    const caps = RTCRtpReceiver.getCapabilities('video');
    if (!caps || !Array.isArray(caps.codecs) || !caps.codecs.length) return;
    const rank = (c) => {
      const mime = String(c.mimeType || '').toLowerCase();
      const fmtp = String(c.sdpFmtpLine || '').toLowerCase();
      if (mime === 'video/h264') {
        if (fmtp.includes('profile-level-id=42e0')) return 0;
        if (fmtp.includes('profile-level-id=4d00') || fmtp.includes('profile-level-id=6400')) return 1;
        return 2;
      }
      if (mime === 'video/vp9') return 3;
      if (mime === 'video/av1') return 4;
      if (mime === 'video/vp8') return 5;
      return 6; // rtx / red / ulpfec preserved after primary codecs
    };
    const ordered = caps.codecs.slice().sort((a, b) => rank(a) - rank(b));
    for (const tr of pc.getTransceivers ? pc.getTransceivers() : []) {
      const kind = tr.sender && tr.sender.track ? tr.sender.track.kind : (tr.receiver && tr.receiver.track ? tr.receiver.track.kind : '');
      if (kind === 'video' && typeof tr.setCodecPreferences === 'function') {
        try { tr.setCodecPreferences(ordered); } catch { /* browser rejected subset */ }
      }
    }
  } catch { /* optional optimization */ }
}

function applyVideoSenderParams(sender, peerCount, qualityOrFps) {
  if (!sender || typeof sender.getParameters !== 'function' || typeof sender.setParameters !== 'function') return;
  try {
    const params = sender.getParameters();
    if (!params.encodings || !params.encodings.length) params.encodings = [{}];
    const q = typeof qualityOrFps === 'string' ? findCoopQuality(qualityOrFps) : null;
    params.encodings[0].maxBitrate = adaptiveVideoBitrate(peerCount, qualityOrFps);
    params.encodings[0].maxFramerate = q ? q.fps : qualityOrFps;
    params.encodings[0].scaleResolutionDownBy = 1;
    try { params.encodings[0].priority = 'high'; params.encodings[0].networkPriority = 'high'; } catch { /* optional */ }
    params.degradationPreference = 'maintain-resolution';
    sender.setParameters(params).catch(() => {});
  } catch { /* optional */ }
}

function applyLowLatencyReceiver(receiver) {
  if (!receiver) return;
  try { if ('playoutDelayHint' in receiver) receiver.playoutDelayHint = 0; } catch { /* optional */ }
  try { if ('jitterBufferTarget' in receiver) receiver.jitterBufferTarget = 0; } catch { /* optional */ }
}

// ---- Host WebRTC controller (programmatic; UI lives in coop_menu.mjs) ----------

export function createCoopHost(opts) {
  const {
    canvas,
    signalUrl = DEFAULT_SIGNAL_URL,
    iceServers = DEFAULT_ICE_SERVERS,
    getAudio = () => null,
    virtualPads,
    onWakePads = () => {},
    onPeerPad = null,
    onPeerPick = null,
    getPeerState = null,
    log = (line) => console.log(line),
  } = opts;

  let ws = null;
  let roomCode = null;
  let statusText = 'Not hosting';
  let errorText = '';
  const defaultMobileHost = typeof navigator !== 'undefined' && /Android|iPhone|iPad|iPod|Mobile/i.test(String(navigator.userAgent || ''));
  let qualityId = defaultMobileHost ? '540p60' : '1080p60';
  let fps = findCoopQuality(qualityId).fps;
  let mediaStream = null;
  let videoTrack = null;
  let manualFrame = false;
  let hdCanvas = null;
  let hdCtx = null;
  let overlayStream = null;
  let overlayTrack = null;
  let overlayManual = false;
  let overlayCanvas = null;
  let forceOverlayFrame = false;
  let presentParity = false;
  let forceNextPresent = false;
  let audioDest = null;
  let audioTappedMaster = null;
  let pingTimer = 0;
  const peers = new Map(); // peerId -> { id, slot, name, pc, dc, videoSender, state, rttMs, iceTimer, iceRetries, negotiating }
  const listeners = new Set();

  const notify = () => {
    const snap = snapshot();
    for (const fn of [...listeners]) { try { fn(snap); } catch { /* listener error */ } }
  };

  function currentQuality() { return findCoopQuality(qualityId); }

  function snapshot() {
    const q = currentQuality();
    return {
      hosting: !!roomCode,
      connecting: !!ws && !roomCode && ws.readyState === WebSocket.CONNECTING,
      code: roomCode,
      inviteUrl: roomCode ? coopInviteUrl(roomCode) : '',
      status: statusText,
      error: errorText,
      fps: q.fps,
      quality: q.id,
      qualityLabel: q.label,
      width: q.width,
      height: q.height,
      streamWidth: q.width,
      streamHeight: q.height,
      peers: [...peers.values()].map((p) => ({
        id: p.id,
        slot: p.slot,
        name: p.name,
        state: p.state,
        rttMs: p.rttMs,
      })),
    };
  }

  function attachAudioTrack() {
    try {
      const A = getAudio && getAudio();
      if (!A || !A.ctx || !A.master || typeof A.ctx.createMediaStreamDestination !== 'function') return null;
      if (!audioDest || audioTappedMaster !== A.master) {
        if (audioDest && audioTappedMaster) { try { audioTappedMaster.disconnect(audioDest); } catch { /* gone */ } }
        audioDest = A.ctx.createMediaStreamDestination();
        A.master.connect(audioDest);
        audioTappedMaster = A.master;
      }
      return audioDest.stream.getAudioTracks()[0] || null;
    } catch {
      return null;
    }
  }

  function useHdBlit() {
    const q = currentQuality();
    return q.width > 960 && typeof document !== 'undefined';
  }

  function blitHdFrame(src) {
    if (!hdCanvas || !hdCtx || !src) return false;
    try {
      hdCtx.imageSmoothingEnabled = false;
      hdCtx.drawImage(src, 0, 0, hdCanvas.width, hdCanvas.height);
      return true;
    } catch {
      return false;
    }
  }

  function captureSourceCanvas(srcEl) {
    let stream = null;
    let vt = null;
    let manual = false;
    try {
      const s0 = srcEl.captureStream(0);
      const t0 = s0.getVideoTracks()[0] || null;
      if (t0 && typeof t0.requestFrame === 'function') {
        stream = s0;
        vt = t0;
        manual = true;
      } else {
        for (const t of s0.getTracks()) { try { t.stop(); } catch { /* gone */ } }
      }
    } catch { /* fall back to timed capture */ }
    if (!stream) {
      stream = srcEl.captureStream(fps);
      vt = stream.getVideoTracks()[0] || null;
      manual = false;
    }
    if (vt) {
      try { vt.contentHint = 'detail'; } catch { /* optional */ }
    }
    return { stream, vt, manual };
  }

  function ensureStream() {
    if (mediaStream) return mediaStream;
    if (!canvas || typeof canvas.captureStream !== 'function') {
      throw new Error('This browser cannot capture the game canvas for WebRTC streaming.');
    }
    const q = currentQuality();
    let captureTarget = canvas;
    if (useHdBlit()) {
      const c = document.createElement('canvas');
      c.width = q.width;
      c.height = q.height;
      const ctx = c.getContext('2d', { alpha: false, desynchronized: true }) || c.getContext('2d');
      if (ctx && typeof c.captureStream === 'function') {
        ctx.imageSmoothingEnabled = false;
        hdCanvas = c;
        hdCtx = ctx;
        blitHdFrame(overlayCanvas || canvas);
        captureTarget = c;
      }
    }
    // Prefer captureStream(0) + synchronous requestFrame() inside hooks.onPresent
    // so every captured frame aligns 1:1 with WebGL2 present (preserveDrawingBuffer: false).
    const cap = captureSourceCanvas(captureTarget);
    const audioTrack = attachAudioTrack();
    if (audioTrack) cap.stream.addTrack(audioTrack);
    mediaStream = cap.stream;
    videoTrack = cap.vt;
    manualFrame = cap.manual;
    return mediaStream;
  }

  function stopStreamTracks(s) {
    if (!s) return;
    for (const t of s.getTracks()) { try { t.stop(); } catch { /* gone */ } }
  }

  function stopOverlayStream() {
    const old = overlayStream;
    overlayStream = null;
    overlayTrack = null;
    overlayManual = false;
    overlayCanvas = null;
    forceOverlayFrame = false;
    stopStreamTracks(old);
  }

  // Swap peers' video source to stream the live Steam-style 4P Lobby canvas while in
  // the lobby, then swap cleanly back to gameplay. In HD (1080p/810p) mode both lobby
  // and gameplay blit integer-nearest into the same HD canvas with zero replaceTrack hitch!
  let overlayTick = 0;
  function setOverlaySource(srcCanvas) {
    if (srcCanvas === overlayCanvas) return;
    const prevStream = overlayStream;
    overlayStream = null;
    overlayTrack = null;
    overlayManual = false;
    overlayCanvas = srcCanvas || null;
    forceOverlayFrame = !!srcCanvas;
    overlayTick = 0;

    if (hdCanvas && hdCtx) {
      stopStreamTracks(prevStream);
      if (srcCanvas) {
        if (blitHdFrame(srcCanvas) && videoTrack && typeof videoTrack.requestFrame === 'function') {
          try { videoTrack.requestFrame(); } catch { /* not ready */ }
        }
      } else {
        forceNextPresent = true;
      }
      return;
    }

    if (!srcCanvas) {
      const swaps = [];
      for (const rec of peers.values()) {
        if (rec.videoSender && videoTrack && typeof rec.videoSender.replaceTrack === 'function') {
          swaps.push(rec.videoSender.replaceTrack(videoTrack).catch(() => {}));
        }
      }
      forceNextPresent = true;
      Promise.all(swaps).finally(() => {
        stopStreamTracks(prevStream);
        forceNextPresent = true;
      });
      return;
    }
    if (typeof srcCanvas.captureStream !== 'function') {
      stopStreamTracks(prevStream);
      return;
    }
    // 2D lobby canvas has no WebGL preserveDrawingBuffer hazard: prefer continuous 15 fps
    // capture so WebRTC always receives a fresh keyframe as soon as ICE/DTLS connects.
    let s = null, t = null, man = false;
    try {
      s = srcCanvas.captureStream(15);
      t = s.getVideoTracks()[0] || null;
      man = false;
    } catch { /* fallback to manual */ }
    if (!t) {
      stopStreamTracks(s);
      s = null;
      try {
        const s0 = srcCanvas.captureStream(0);
        const t0 = s0.getVideoTracks()[0] || null;
        if (t0 && typeof t0.requestFrame === 'function') { s = s0; t = t0; man = true; }
        else stopStreamTracks(s0);
      } catch { /* unavailable */ }
    }
    if (!t) {
      stopStreamTracks(prevStream);
      return;
    }
    try { t.contentHint = 'detail'; } catch { /* optional */ }
    overlayStream = s;
    overlayTrack = t;
    overlayManual = man;
    overlayCanvas = srcCanvas;
    forceOverlayFrame = true;
    const swaps = [];
    for (const rec of peers.values()) {
      if (rec.videoSender && typeof rec.videoSender.replaceTrack === 'function') {
        swaps.push(rec.videoSender.replaceTrack(t).catch(() => {}));
      }
    }
    Promise.all(swaps).finally(() => {
      stopStreamTracks(prevStream);
      if (overlayTrack === t && typeof t.requestFrame === 'function') {
        try { t.requestFrame(); } catch { /* not ready */ }
      }
    });
    if (typeof t.requestFrame === 'function') {
      try { t.requestFrame(); } catch { /* not ready */ }
    }
  }

  function notifyOverlayFrame() {
    if (!overlayCanvas || !peers.size) return;
    forceOverlayFrame = true;
    if (hdCanvas && hdCtx) {
      if (blitHdFrame(overlayCanvas) && videoTrack && typeof videoTrack.requestFrame === 'function') {
        try { videoTrack.requestFrame(); } catch { /* ended */ }
      }
      return;
    }
    if (overlayTrack && typeof overlayTrack.requestFrame === 'function') {
      try { overlayTrack.requestFrame(); } catch { /* ended */ }
    }
  }

  function sendPeerState(rec) {
    if (!rec || !rec.dc || rec.dc.readyState !== 'open' || typeof getPeerState !== 'function') return;
    try {
      const info = getPeerState(rec.slot, rec.id);
      if (!info) return;
      const ul = info.unlockLo !== undefined ? info.unlockLo : 0xffffffff;
      const uh = info.unlockHi !== undefined ? info.unlockHi : 0xffffffff;
      rec.dc.send(encodeStatePacket(info.mode | 0, !!info.slotActive, info.hostCharId | 0, ul, uh));
    } catch { /* closing */ }
  }

  function broadcastState() {
    for (const rec of peers.values()) sendPeerState(rec);
  }

  // Hot-path frame capture invoked synchronously by hooks.onPresent (zero-cost when idle).
  function onPresent() {
    if (!peers.size) return;
    if (hdCanvas && hdCtx) {
      if (overlayCanvas) {
        if (forceOverlayFrame || ((overlayTick++ & 3) === 0)) {
          forceOverlayFrame = false;
          if (blitHdFrame(overlayCanvas) && manualFrame && videoTrack) {
            try { videoTrack.requestFrame(); } catch { /* ended */ }
          }
        }
        return;
      }
      if (forceNextPresent) {
        forceNextPresent = false;
        presentParity = false;
      } else if (fps < 60) {
        presentParity = !presentParity;
        if (!presentParity) return;
      }
      if (blitHdFrame(canvas) && manualFrame && videoTrack) {
        try { videoTrack.requestFrame(); } catch { /* track ended */ }
      }
      return;
    }
    if (overlayTrack) {
      if (typeof overlayTrack.requestFrame === 'function' && (forceOverlayFrame || (overlayManual && ((overlayTick++ & 3) === 0)))) {
        forceOverlayFrame = false;
        try { overlayTrack.requestFrame(); } catch { /* ended */ }
      }
      return;
    }
    if (!manualFrame || !videoTrack) return;
    if (forceNextPresent) {
      forceNextPresent = false;
      presentParity = false;
    } else if (fps < 60) {
      presentParity = !presentParity;
      if (!presentParity) return;
    }
    try { videoTrack.requestFrame(); } catch { /* track ended */ }
  }

  function retuneAllPeers() {
    const count = Math.max(1, peers.size);
    for (const rec of peers.values()) {
      if (rec.videoSender) applyVideoSenderParams(rec.videoSender, count, qualityId);
    }
  }

  function rebuildVideoPipeline() {
    if (!mediaStream) return;
    const q = currentQuality();
    const prevHd = !!hdCanvas;
    const wantHd = useHdBlit();
    if (prevHd && wantHd && hdCanvas) {
      if (hdCanvas.width !== q.width || hdCanvas.height !== q.height) {
        hdCanvas.width = q.width;
        hdCanvas.height = q.height;
        if (hdCtx) hdCtx.imageSmoothingEnabled = false;
      }
      blitHdFrame(overlayCanvas || canvas);
      forceNextPresent = true;
      forceOverlayFrame = true;
      return;
    }
    const oldVideoTrack = videoTrack;
    const oldOverlayStream = overlayStream;
    overlayStream = null;
    overlayTrack = null;
    overlayManual = false;
    let captureTarget = canvas;
    if (wantHd) {
      const c = document.createElement('canvas');
      c.width = q.width;
      c.height = q.height;
      const ctx = c.getContext('2d', { alpha: false, desynchronized: true }) || c.getContext('2d');
      if (ctx && typeof c.captureStream === 'function') {
        ctx.imageSmoothingEnabled = false;
        hdCanvas = c;
        hdCtx = ctx;
        blitHdFrame(overlayCanvas || canvas);
        captureTarget = c;
      }
    } else {
      hdCanvas = null;
      hdCtx = null;
    }
    const cap = captureSourceCanvas(captureTarget);
    const nextBaseTrack = cap.vt;
    if (!nextBaseTrack) return;
    for (const t of mediaStream.getVideoTracks()) { try { mediaStream.removeTrack(t); } catch { /* gone */ } }
    mediaStream.addTrack(nextBaseTrack);
    videoTrack = nextBaseTrack;
    manualFrame = cap.manual;
    let activeTrack = nextBaseTrack;
    if (!wantHd && overlayCanvas && typeof overlayCanvas.captureStream === 'function') {
      try {
        const s = overlayCanvas.captureStream(15);
        const t = s.getVideoTracks()[0] || null;
        if (t) {
          try { t.contentHint = 'detail'; } catch { /* optional */ }
          overlayStream = s;
          overlayTrack = t;
          overlayManual = false;
          activeTrack = t;
        }
      } catch { /* fallback to base */ }
    }
    const swaps = [];
    for (const rec of peers.values()) {
      if (rec.videoSender && typeof rec.videoSender.replaceTrack === 'function') {
        swaps.push(rec.videoSender.replaceTrack(activeTrack).catch(() => {}));
      }
    }
    forceNextPresent = true;
    forceOverlayFrame = true;
    Promise.all(swaps).finally(() => {
      if (oldVideoTrack && oldVideoTrack !== nextBaseTrack) { try { oldVideoTrack.stop(); } catch { /* gone */ } }
      stopStreamTracks(oldOverlayStream);
      forceNextPresent = true;
      forceOverlayFrame = true;
    });
  }

  function setQuality(nextId) {
    const q = findCoopQuality(nextId);
    if (qualityId === q.id && fps === q.fps) return q;
    qualityId = q.id;
    fps = q.fps;
    rebuildVideoPipeline();
    retuneAllPeers();
    notify();
    return q;
  }

  function setFps(targetFps) {
    const next = targetFps === 30 ? '540p30' : '540p60';
    return setQuality(next);
  }

  async function sendOffer(rec, { iceRestart = false } = {}) {
    if (!rec || !rec.pc || rec.negotiating) return;
    rec.negotiating = true;
    try {
      preferCrispVideoCodecs(rec.pc);
      const offer = await rec.pc.createOffer(iceRestart ? { iceRestart: true } : undefined);
      const q = currentQuality();
      const maxK = Math.round(adaptiveVideoBitrate(Math.max(1, peers.size), qualityId) / 1000);
      const munged = {
        type: offer.type,
        sdp: mungeSdp(offer.sdp, {
          maxBitrateKbps: maxK,
          startBitrateKbps: Math.min(maxK, q.startKbps),
          minBitrateKbps: Math.min(maxK, q.minKbps),
        }),
      };
      await rec.pc.setLocalDescription(munged);
      sendSignal({ type: 'signal', to: rec.id, data: { sdp: rec.pc.localDescription } });
    } catch (e) {
      log(`[coop] offer failed for ${rec.id}: ${e.message}`);
      if (!iceRestart) dropPeer(rec.id);
    } finally {
      rec.negotiating = false;
    }
  }

  // If WebAudio initializes after hosting starts, add the audio track and renegotiate.
  function syncAudio() {
    if (!mediaStream) return;
    if (mediaStream.getAudioTracks().length) return;
    const track = attachAudioTrack();
    if (!track) return;
    mediaStream.addTrack(track);
    for (const rec of peers.values()) {
      try {
        rec.pc.addTrack(track, mediaStream);
        sendOffer(rec);
      } catch { /* peer closed */ }
    }
  }

  function sendSignal(obj) {
    if (ws && ws.readyState === WebSocket.OPEN) {
      ws.send(JSON.stringify(obj));
      return true;
    }
    return false;
  }

  function dropPeer(peerId) {
    const id = String(peerId);
    const p = peers.get(id);
    if (!p) return;
    peers.delete(id);
    if (p.iceTimer) clearTimeout(p.iceTimer);
    if (p.restartTimer) clearTimeout(p.restartTimer);
    try { if (p.dc) p.dc.close(); } catch { /* gone */ }
    try { if (p.pc) p.pc.close(); } catch { /* gone */ }
    if (virtualPads) virtualPads.detach(id);
    retuneAllPeers();
    onWakePads();
    notify();
  }

  async function onPeerJoined(peerId, slot, name) {
    const id = String(peerId);
    dropPeer(id);
    let stream;
    try { stream = ensureStream(); } catch (e) {
      errorText = e.message;
      notify();
      return;
    }
    syncAudio();

    const assignedSlot = virtualPads
      ? ((virtualPads.attach(id, slot) || {}).slot ?? slot)
      : slot;

    const pc = new RTCPeerConnection({ iceServers });
    const rec = {
      id,
      slot: assignedSlot >= 1 ? assignedSlot : 1,
      name: name || `Player ${(assignedSlot >= 1 ? assignedSlot : 1) + 1}`,
      pc,
      dc: null,
      videoSender: null,
      state: 'connecting',
      rttMs: null,
      iceTimer: null,
      restartTimer: null,
      iceRetries: 0,
      negotiating: false,
    };
    peers.set(id, rec);
    onWakePads();
    notify();

    const activeVideo = overlayTrack || videoTrack;
    if (activeVideo) {
      // Always bind video and audio to the same MediaStream (`stream`) so the Guest's
      // audio ontrack event never replaces the video MediaStream with an audio-only one.
      const sender = pc.addTrack(activeVideo, stream);
      rec.videoSender = sender;
      applyVideoSenderParams(sender, peers.size, qualityId);
    }
    for (const track of stream.getAudioTracks()) {
      pc.addTrack(track, stream);
    }
    retuneAllPeers();

    const dc = pc.createDataChannel('pad', { ordered: false, maxRetransmits: 0 });
    dc.binaryType = 'arraybuffer';
    rec.dc = dc;
    dc.onopen = () => {
      rec.state = 'connected';
      rec.iceRetries = 0;
      if (rec.iceTimer) { clearTimeout(rec.iceTimer); rec.iceTimer = null; }
      if (rec.restartTimer) { clearTimeout(rec.restartTimer); rec.restartTimer = null; }
      log(`[coop] ${rec.name} (${id}) connected on XInput slot ${rec.slot}`);
      // Schedule an immediate synchronous capture on the next WebGL2 present (never async with preserveDrawingBuffer: false).
      forceNextPresent = true;
      forceOverlayFrame = true;
      sendPeerState(rec);
      onWakePads();
      notify();
    };
    dc.onclose = () => {
      if (peers.get(id) === rec) { rec.state = 'disconnected'; notify(); }
    };
    dc.onmessage = (ev) => {
      const raw = ev.data;
      const pad = decodePadPacket(raw);
      if (pad) {
        if (virtualPads) virtualPads.update(id, pad.seq, pad.state);
        if (typeof onPeerPad === 'function') {
          try { onPeerPad(rec.slot, pad.state, id); } catch { /* listener error */ }
        }
        return;
      }
      const pick = decodePickPacket(raw);
      if (pick) {
        if (typeof onPeerPick === 'function') {
          try { onPeerPick(rec.slot, pick.charId, pick, id); } catch { /* listener error */ }
        }
        return;
      }
      const ping = decodePingPacket(raw);
      if (ping) {
        if (!ping.pong && dc.readyState === 'open') {
          try { dc.send(encodePingPacket(ping.ts, true)); } catch { /* gone */ }
        } else if (ping.pong) {
          rec.rttMs = Math.max(0, Math.round(performance.now() - ping.ts));
          notify();
        }
      }
    };

    pc.onicecandidate = (ev) => {
      if (ev.candidate) sendSignal({ type: 'signal', to: id, data: { candidate: ev.candidate } });
    };
    pc.onconnectionstatechange = () => {
      if (peers.get(id) !== rec) return;
      const st = pc.connectionState;
      if (st === 'connected') {
        rec.state = 'connected';
        rec.iceRetries = 0;
        if (rec.iceTimer) { clearTimeout(rec.iceTimer); rec.iceTimer = null; }
        if (rec.restartTimer) { clearTimeout(rec.restartTimer); rec.restartTimer = null; }
        forceNextPresent = true;
      } else if (st === 'disconnected' || st === 'failed') {
        if (rec.iceRetries < 2) {
          rec.iceRetries += 1;
          rec.state = 'reconnecting';
          if (rec.restartTimer) clearTimeout(rec.restartTimer);
          rec.restartTimer = setTimeout(() => {
            if (peers.get(id) === rec && (rec.pc.connectionState === 'disconnected' || rec.pc.connectionState === 'failed')) {
              log(`[coop] ICE restart #${rec.iceRetries} for ${id}`);
              sendOffer(rec, { iceRestart: true });
            }
          }, st === 'failed' ? 500 : 1500);
        } else {
          rec.state = 'failed (NAT/firewall)';
          log(`[coop] peer ${id} WebRTC connection failed (likely strict NAT/firewall)`);
        }
      } else if (st === 'closed') {
        dropPeer(id);
        return;
      }
      notify();
    };
    rec.iceTimer = setTimeout(() => {
      if (peers.get(id) === rec && rec.state === 'connecting') {
        rec.state = 'slow (NAT/firewall?)';
        notify();
      }
    }, 12000);

    await sendOffer(rec);
  }

  async function onRemoteSignal(from, data) {
    const rec = peers.get(String(from));
    if (!rec || !data) return;
    try {
      if (data.sdp) await rec.pc.setRemoteDescription(new RTCSessionDescription(data.sdp));
      else if (data.candidate) await rec.pc.addIceCandidate(new RTCIceCandidate(data.candidate));
    } catch (e) {
      log(`[coop] signal error from ${from}: ${e.message}`);
    }
  }

  function start(targetQualityOrFps) {
    if (typeof targetQualityOrFps === 'string') {
      const q = findCoopQuality(targetQualityOrFps);
      qualityId = q.id;
      fps = q.fps;
    } else if (targetQualityOrFps === 30) {
      qualityId = '540p30';
      fps = 30;
    }
    if (ws) stop();
    errorText = '';
    statusText = 'Connecting to co-op lobby...';
    notify();

    try { ensureStream(); } catch (e) {
      errorText = e.message;
      statusText = 'Unavailable';
      notify();
      return Promise.reject(e);
    }

    return new Promise((resolve, reject) => {
      let settled = false;
      let sock;
      try { sock = new WebSocket(signalUrl); } catch (e) {
        errorText = `Could not connect to ${signalUrl}: ${e.message}`;
        statusText = 'Connection failed';
        notify();
        reject(e);
        return;
      }
      ws = sock;
      const timeout = setTimeout(() => {
        if (!settled) {
          settled = true;
          errorText = `Lobby server unreachable (${signalUrl}). Tip: use ?signal=wss://... for a custom relay.`;
          statusText = 'Timed out';
          stop(true);
          reject(new Error(errorText));
        }
      }, 10000);

      sock.onopen = () => {
        if (ws !== sock) return;
        sock.send(JSON.stringify({ type: 'host' }));
      };
      sock.onmessage = (ev) => {
        if (ws !== sock) return;
        let msg;
        try { msg = JSON.parse(ev.data); } catch { return; }
        if (msg.type === 'hosted' && msg.code) {
          clearTimeout(timeout);
          roomCode = msg.code;
          statusText = `Hosting party ${roomCode}`;
          errorText = '';
          if (!pingTimer) {
            pingTimer = setInterval(() => {
              const now = performance.now();
              for (const rec of peers.values()) {
                if (rec.dc && rec.dc.readyState === 'open') {
                  try { rec.dc.send(encodePingPacket(now, false)); } catch { /* gone */ }
                }
              }
            }, 2000);
          }
          log(`[coop] hosting party ${roomCode} (${coopInviteUrl(roomCode)})`);
          notify();
          if (!settled) { settled = true; resolve(roomCode); }
        } else if (msg.type === 'peer-joined') {
          onPeerJoined(msg.peerId, msg.slot, msg.name);
        } else if (msg.type === 'peer-left') {
          dropPeer(msg.peerId);
        } else if (msg.type === 'signal') {
          onRemoteSignal(msg.from, msg.data);
        } else if (msg.type === 'error') {
          errorText = msg.message || msg.code || 'Signaling error';
          log(`[coop] error: ${errorText}`);
          notify();
          if (!settled) { clearTimeout(timeout); settled = true; reject(new Error(errorText)); }
        }
      };
      sock.onerror = () => {
        if (ws !== sock) return;
        errorText = `Could not reach co-op signaling server (${signalUrl}).`;
        statusText = 'Server unreachable';
        notify();
        if (!settled) { clearTimeout(timeout); settled = true; reject(new Error(errorText)); }
      };
      sock.onclose = () => {
        if (ws !== sock) return;
        clearTimeout(timeout);
        const wasHosting = !!roomCode;
        ws = null;
        roomCode = null;
        if (pingTimer) { clearInterval(pingTimer); pingTimer = 0; }
        for (const id of [...peers.keys()]) dropPeer(id);
        if (wasHosting && !errorText) statusText = 'Co-op lobby disconnected';
        notify();
        if (!settled) { settled = true; reject(new Error(errorText || 'Disconnected')); }
      };
    });
  }

  function stop(keepError = false) {
    if (pingTimer) { clearInterval(pingTimer); pingTimer = 0; }
    if (ws) {
      const s = ws;
      ws = null;
      try { if (s.readyState === WebSocket.OPEN) s.send(JSON.stringify({ type: 'close' })); } catch { /* gone */ }
      try { s.close(); } catch { /* gone */ }
    }
    for (const id of [...peers.keys()]) dropPeer(id);
    if (virtualPads) virtualPads.clear();
    stopOverlayStream();
    hdCanvas = null;
    hdCtx = null;
    if (mediaStream) {
      for (const t of mediaStream.getTracks()) { try { t.stop(); } catch { /* gone */ } }
      mediaStream = null;
      videoTrack = null;
      manualFrame = false;
    }
    if (audioDest && audioTappedMaster) {
      try { audioTappedMaster.disconnect(audioDest); } catch { /* gone */ }
      audioDest = null;
      audioTappedMaster = null;
    }
    roomCode = null;
    if (!keepError) { statusText = 'Not hosting'; errorText = ''; }
    onWakePads();
    notify();
  }

  function kick(peerId) {
    sendSignal({ type: 'kick', peerId: String(peerId) });
    dropPeer(peerId);
  }

  function forwardRumble(peerId, left, right) {
    const rec = peers.get(String(peerId));
    if (!rec || !rec.dc || rec.dc.readyState !== 'open') return false;
    try { rec.dc.send(encodeRumblePacket(left, right)); return true; } catch { return false; }
  }

  return {
    start,
    stop,
    kick,
    setFps,
    setQuality,
    syncAudio,
    onPresent,
    setOverlaySource,
    notifyOverlayFrame,
    broadcastState,
    forwardRumble,
    snapshot,
    getState: snapshot,
    isHosting: () => !!roomCode,
    code: () => roomCode,
    hasRemotePads: () => !!(virtualPads && virtualPads.count() > 0),
    onChange: (fn) => { listeners.add(fn); return () => listeners.delete(fn); },
  };
}

// ---- Lightweight Guest Mode (skips Wasm/archive downloads completely!) ---------

export function startCoopGuest(opts) {
  const {
    code: rawCode,
    stage,
    signalUrl = DEFAULT_SIGNAL_URL,
    iceServers = DEFAULT_ICE_SERVERS,
    touchPreferred = false,
    onExitSolo = null,
    onStateChange = null,
    log = (line) => console.log(line),
  } = opts;

  const code = normalizeCoopCode(rawCode);
  const overlayEl = document.getElementById('overlay');
  if (overlayEl) overlayEl.hidden = true;
  const gameCanvas = document.getElementById('canvas');
  if (gameCanvas) gameCanvas.hidden = true;

  const root = document.createElement('div');
  root.id = 'coop-guest';
  root.innerHTML = `
    <video id="coop-video" autoplay playsinline muted></video>
    <div id="coop-guest-banner" hidden>Click or press any key for sound</div>
    <div id="coop-guest-hud">
      <span id="coop-guest-pill">P2</span>
      <button id="coop-guest-help-btn" type="button" title="Controls (F1)">?</button>
      <button id="coop-guest-leave-btn" type="button" title="Leave Party">&times;</button>
    </div>
    <div id="coop-guest-lobby-hint" hidden>A / D OR ARROWS: CHOOSE CHARACTER &middot; E: TAINTED &middot; ENTER / Z: READY</div>
    <div id="coop-guest-controls" hidden>
      <div class="coop-help-title">CONTROLS <span class="coop-help-sub">(F1 / ? TO CLOSE)</span></div>
      <div class="coop-help-grid">
        <span><b>WASD</b> Move</span><span><b>Arrows</b> Shoot</span>
        <span><b>Enter</b> Join / Pause</span><span><b>Z / J</b> Confirm (A)</span>
        <span><b>X / K</b> Back (B)</span><span><b>Space</b> Active Item</span>
        <span><b>E / Shift</b> Bomb</span><span><b>Q</b> Card / Pill</span>
        <span><b>Ctrl</b> Drop / Swap</span><span><b>Tab</b> Map</span>
      </div>
      <div class="coop-help-foot">Xbox / PlayStation / Switch controllers supported automatically</div>
    </div>
    <div id="coop-guest-picker" hidden>
      <h3>CHOOSE YOUR CHARACTER</h3>
      <div class="coop-pick-row">
        <button id="coop-pick-prev" type="button" aria-label="Previous character">&lsaquo;</button>
        <div class="coop-pick-center">
          <div id="coop-pick-name">ISAAC</div>
          <div id="coop-pick-kind" class="note">NORMAL</div>
        </div>
        <button id="coop-pick-next" type="button" aria-label="Next character">&rsaquo;</button>
      </div>
      <div class="row coop-pick-actions">
        <button id="coop-pick-tainted" type="button">Tainted (E)</button>
        <button id="coop-pick-go" type="button">Join as Isaac</button>
      </div>
      <div class="note coop-pick-hint">A / D or Arrows to browse &middot; E for Tainted &middot; Enter to drop in</div>
    </div>
    <div id="coop-guest-status">
      <h3 id="coop-gs-title">Joining Party</h3>
      <div id="coop-gs-text" class="note">Connecting to party ${code || ''}...</div>
      <div id="coop-gs-hint" class="note" hidden></div>
      <div class="row">
        <button id="coop-gs-retry" type="button" hidden>Retry</button>
        <button id="coop-gs-solo" type="button">Play Solo</button>
      </div>
    </div>`;
  stage.appendChild(root);

  const video = root.querySelector('#coop-video');
  video.style.imageRendering = 'pixelated';
  const banner = root.querySelector('#coop-guest-banner');
  const hud = root.querySelector('#coop-guest-hud');
  const pill = root.querySelector('#coop-guest-pill');
  const helpBtn = root.querySelector('#coop-guest-help-btn');
  const leaveBtn = root.querySelector('#coop-guest-leave-btn');
  const lobbyHint = root.querySelector('#coop-guest-lobby-hint');
  const controlsBar = root.querySelector('#coop-guest-controls');
  const pickerCard = root.querySelector('#coop-guest-picker');
  const pickPrevBtn = root.querySelector('#coop-pick-prev');
  const pickNextBtn = root.querySelector('#coop-pick-next');
  const pickNameEl = root.querySelector('#coop-pick-name');
  const pickKindEl = root.querySelector('#coop-pick-kind');
  const pickTaintedBtn = root.querySelector('#coop-pick-tainted');
  const pickGoBtn = root.querySelector('#coop-pick-go');
  const statusCard = root.querySelector('#coop-guest-status');
  const statusTitle = root.querySelector('#coop-gs-title');
  const statusText = root.querySelector('#coop-gs-text');
  const statusHint = root.querySelector('#coop-gs-hint');
  const retryBtn = root.querySelector('#coop-gs-retry');
  const soloBtn = root.querySelector('#coop-gs-solo');

  // Mobile touch overlay for phone guests
  const touchState = { buttons: 0, lt: 0, rt: 0, lx: 0, ly: 0, rx: 0, ry: 0 };
  const touchRoot = document.createElement('div');
  touchRoot.id = 'coop-guest-touch';
  const coarse = typeof matchMedia === 'function' && matchMedia('(pointer: coarse)').matches;
  let touchOn = !!(touchPreferred || coarse);
  touchRoot.hidden = !touchOn;
  touchRoot.innerHTML = `
    <div class="coop-tstick" data-side="left"><span class="coop-tbase"></span><span class="coop-tknob"></span></div>
    <div class="coop-tstick" data-side="right"><span class="coop-tbase"></span><span class="coop-tknob"></span></div>
    <div class="coop-tbtns">
      <button type="button" data-btn="start">START</button>
      <button type="button" data-btn="a">A</button>
      <button type="button" data-btn="b">B</button>
      <button type="button" data-btn="item">ITEM</button>
      <button type="button" data-btn="bomb">BOMB</button>
      <button type="button" data-btn="card">CARD</button>
      <button type="button" data-btn="drop">DROP</button>
    </div>`;
  (stage.parentNode || document.body).appendChild(touchRoot);

  const heldKeys = new Set();
  const heldTouchBtns = new Set();
  const stickDrag = new Map();
  let ws = null, pc = null, dc = null;
  let peerId = null, slot = 1, rttMs = null, lastRumble = null, connected = false, destroyed = false;
  let hostMode = 0, slotActive = false, pickerOpen = false, pickIdx = 0, pickTainted = false, pickSubmitted = false;
  let unlockMask = { lo: 0xffffffff, hi: 0xffffffff };
  let audioBlocked = false;
  let appliedPlayoutDelay = null;
  let seq = 0, lastSentKey = '', lastSentAt = 0;
  let rafId = 0, pingTimer = 0, iceTimer = 0, hudFadeTimer = 0;

  function syncSoundBanner() {
    // Never overlap the Steam-style 4P lobby canvas footer with an HTML sound banner!
    banner.hidden = !(audioBlocked && hostMode !== 1);
  }

  function peekHud(ms = 3000) {
    hud.classList.remove('is-idle');
    if (hudFadeTimer) clearTimeout(hudFadeTimer);
    if (connected && statusCard.hidden && controlsBar.hidden && !pickerOpen) {
      hudFadeTimer = setTimeout(() => {
        if (connected && statusCard.hidden && controlsBar.hidden && !pickerOpen) hud.classList.add('is-idle');
      }, ms);
    }
  }

  function pickerList() {
    return COOP_CHARACTERS.filter((c) => c.tainted === pickTainted);
  }

  function renderPicker() {
    const list = pickerList();
    if (pickIdx < 0 || pickIdx >= list.length) pickIdx = 0;
    const ch = list[pickIdx] || COOP_CHARACTERS[0];
    const unlocked = isCharUnlocked(unlockMask, ch.id);
    pickNameEl.textContent = ch.name;
    pickKindEl.textContent = unlocked
      ? (pickTainted ? 'TAINTED' : 'NORMAL')
      : `${pickTainted ? 'TAINTED' : 'NORMAL'} · LOCKED`;
    pickKindEl.classList.toggle('is-locked', !unlocked);
    pickTaintedBtn.textContent = pickTainted ? 'Normal (E)' : 'Tainted (E)';
    pickGoBtn.disabled = !unlocked;
    pickGoBtn.textContent = unlocked ? `Join as ${ch.name}` : 'Locked on Host Save';
  }

  function stepPicker(delta) {
    const list = pickerList();
    pickIdx = (pickIdx + delta + list.length) % list.length;
    renderPicker();
  }

  function submitMidRunPick() {
    const list = pickerList();
    const ch = list[pickIdx] || COOP_CHARACTERS[0];
    if (!isCharUnlocked(unlockMask, ch.id)) return;
    if (!dc || dc.readyState !== 'open') return;
    pickSubmitted = true;
    pickerOpen = false;
    pickerCard.hidden = true;
    try { dc.send(encodePickPacket(ch.id, 3)); } catch { /* closing */ }
    peekHud(2500);
    emitState();
  }

  function applyHostState(st) {
    hostMode = st.mode;
    slotActive = st.slotActive;
    if (typeof st.unlockLo === 'number' && typeof st.unlockHi === 'number') {
      unlockMask = { lo: st.unlockLo >>> 0, hi: st.unlockHi >>> 0 };
    }
    // Streamed lobby canvas renders its own native Isaac footer; never overlap it with HTML bars!
    lobbyHint.hidden = true;
    syncSoundBanner();
    if (connected && hostMode === 2 && !slotActive && !pickSubmitted && statusCard.hidden) {
      pickerOpen = true;
      renderPicker();
      pickerCard.hidden = false;
      hud.classList.remove('is-idle');
    } else if (slotActive || hostMode !== 2) {
      if (slotActive) pickSubmitted = false;
      pickerOpen = false;
      pickerCard.hidden = true;
      if (hostMode === 2 && slotActive) peekHud(3000);
    }
    emitState();
  }

  pickPrevBtn.addEventListener('click', () => stepPicker(-1));
  pickNextBtn.addEventListener('click', () => stepPicker(1));
  pickTaintedBtn.addEventListener('click', () => { pickTainted = !pickTainted; renderPicker(); });
  pickGoBtn.addEventListener('click', submitMidRunPick);
  renderPicker();

  function emitState() {
    if (typeof onStateChange === 'function') {
      try { onStateChange(api.state()); } catch { /* listener error */ }
    }
  }

  function setStatus(title, text, { hint = '', retry = false } = {}) {
    statusTitle.textContent = title;
    statusText.textContent = text;
    statusHint.textContent = hint;
    statusHint.hidden = !hint;
    retryBtn.hidden = !retry;
    statusCard.hidden = false;
    emitState();
  }

  function leaveToSolo() {
    destroy();
    if (onExitSolo) { onExitSolo(); return; }
    try {
      const base = (typeof location !== 'undefined' && location.protocol !== 'about:' && location.href)
        ? location.href
        : (typeof document !== 'undefined' ? document.baseURI : '');
      const u = new URL(base);
      u.searchParams.delete('coop');
      location.replace(u.href);
    } catch { location.reload(); }
  }

  function unlockMedia() {
    audioBlocked = false;
    banner.hidden = true;
    video.muted = false;
    video.play().catch(() => { video.muted = true; audioBlocked = true; video.play().catch(() => {}); syncSoundBanner(); });
  }

  banner.addEventListener('click', unlockMedia);
  root.addEventListener('pointerdown', () => { if (!banner.hidden || video.muted) unlockMedia(); });
  root.addEventListener('pointermove', (ev) => {
    if (!connected || !statusCard.hidden) return;
    const r = root.getBoundingClientRect();
    if (!r.width) return;
    const y = ev.clientY - r.top;
    const dx = Math.abs((ev.clientX - r.left) - r.width / 2);
    if (y <= 54 && dx <= 180) peekHud(3000);
  }, { passive: true });
  helpBtn.addEventListener('click', () => {
    controlsBar.hidden = !controlsBar.hidden;
    if (!controlsBar.hidden) hud.classList.remove('is-idle');
    else peekHud(2500);
  });
  leaveBtn.addEventListener('click', leaveToSolo);
  soloBtn.addEventListener('click', leaveToSolo);
  retryBtn.addEventListener('click', () => connect());

  function firstGamepad() {
    try {
      const list = navigator.getGamepads ? Array.from(navigator.getGamepads()) : [];
      return list.find((g) => g && g.connected !== false) || null;
    } catch { return null; }
  }

  function currentPadState() {
    const kb = keyboardToXInput(heldKeys);
    const gp = xinputState(firstGamepad());
    return mergeXInput(kb, gp, touchOn ? touchState : null);
  }

  // Event-driven immediate flush eliminates 0..16.7 ms rAF wait on button edges.
  function flushInput(force = false) {
    if (destroyed || !dc || dc.readyState !== 'open') return;
    const st = currentPadState();
    const k = padStateKey(st);
    const now = performance.now();
    if (force || k !== lastSentKey || now - lastSentAt >= 50) {
      lastSentKey = k;
      lastSentAt = now;
      seq = (seq + 1) & 0xff;
      try { dc.send(encodePadPacket(seq, st)); } catch { /* closing */ }
    }
  }

  // Touch sticks + buttons for mobile guests
  const T_RADIUS = 46;
  for (const el of touchRoot.querySelectorAll('.coop-tstick')) {
    const side = el.dataset.side;
    const knob = el.querySelector('.coop-tknob');
    const apply = (cx, cy) => {
      const r = el.getBoundingClientRect();
      let dx = cx - (r.left + r.width / 2), dy = cy - (r.top + r.height / 2);
      const d = Math.hypot(dx, dy);
      if (d > T_RADIUS) { dx *= T_RADIUS / d; dy *= T_RADIUS / d; }
      knob.style.transform = `translate(calc(-50% + ${dx}px), calc(-50% + ${dy}px))`;
      const nx = Math.max(-1, Math.min(1, dx / T_RADIUS));
      const ny = Math.max(-1, Math.min(1, -dy / T_RADIUS));
      const tx = nx < 0 ? Math.round(nx * 32768) : Math.round(nx * 32767);
      const ty = ny < 0 ? Math.round(ny * 32768) : Math.round(ny * 32767);
      if (side === 'left') { touchState.lx = tx; touchState.ly = ty; }
      else { touchState.rx = tx; touchState.ry = ty; }
      flushInput(false);
    };
    el.addEventListener('pointerdown', (ev) => {
      ev.preventDefault();
      if (!banner.hidden) unlockMedia();
      try { el.setPointerCapture(ev.pointerId); } catch { /* synthetic */ }
      stickDrag.set(ev.pointerId, side);
      apply(ev.clientX, ev.clientY);
    });
    el.addEventListener('pointermove', (ev) => {
      if (stickDrag.get(ev.pointerId) !== side) return;
      ev.preventDefault();
      apply(ev.clientX, ev.clientY);
    });
    const end = (ev) => {
      if (stickDrag.get(ev.pointerId) !== side) return;
      stickDrag.delete(ev.pointerId);
      knob.style.transform = 'translate(-50%, -50%)';
      if (side === 'left') { touchState.lx = 0; touchState.ly = 0; }
      else { touchState.rx = 0; touchState.ry = 0; }
      flushInput(false);
    };
    el.addEventListener('pointerup', end);
    el.addEventListener('pointercancel', end);
  }
  for (const btn of touchRoot.querySelectorAll('.coop-tbtns button')) {
    const id = btn.dataset.btn;
    const syncTouchBtns = () => {
      let b = 0;
      if (heldTouchBtns.has('start')) b |= XI.START;
      if (heldTouchBtns.has('a')) b |= XI.A;
      if (heldTouchBtns.has('b')) b |= XI.B;
      if (heldTouchBtns.has('bomb')) b |= XI.LB;
      if (heldTouchBtns.has('drop')) b |= XI.RB;
      touchState.buttons = b;
      touchState.lt = heldTouchBtns.has('item') ? 255 : 0;
      touchState.rt = heldTouchBtns.has('card') ? 255 : 0;
      flushInput(false);
    };
    btn.addEventListener('pointerdown', (ev) => { ev.preventDefault(); if (!banner.hidden) unlockMedia(); heldTouchBtns.add(id); btn.classList.add('is-held'); syncTouchBtns(); });
    const up = () => { heldTouchBtns.delete(id); btn.classList.remove('is-held'); syncTouchBtns(); };
    btn.addEventListener('pointerup', up);
    btn.addEventListener('pointercancel', up);
    btn.addEventListener('lostpointercapture', up);
  }

  // Keyboard listeners with immediate DataChannel flush on every press/release edge
  const GAME_CODES = new Set([
    'KeyW', 'KeyA', 'KeyS', 'KeyD', 'ArrowUp', 'ArrowDown', 'ArrowLeft', 'ArrowRight',
    'Enter', 'Escape', 'Space', 'Tab', 'Backspace', 'KeyE', 'KeyQ', 'KeyZ', 'KeyX', 'KeyJ', 'KeyK',
    'ShiftLeft', 'ShiftRight', 'ControlLeft', 'ControlRight',
  ]);
  const onKeyDown = (ev) => {
    if (!banner.hidden || video.muted) unlockMedia();
    if (ev.code === 'F1') {
      ev.preventDefault();
      controlsBar.hidden = !controlsBar.hidden;
      if (!controlsBar.hidden) hud.classList.remove('is-idle');
      else peekHud(2500);
      return;
    }
    if (!controlsBar.hidden && ev.code === 'Escape') {
      ev.preventDefault();
      controlsBar.hidden = true;
      peekHud(2500);
      return;
    }
    if (pickerOpen) {
      if (ev.code === 'ArrowLeft' || ev.code === 'KeyA') { ev.preventDefault(); stepPicker(-1); return; }
      if (ev.code === 'ArrowRight' || ev.code === 'KeyD') { ev.preventDefault(); stepPicker(1); return; }
      if (ev.code === 'ArrowUp' || ev.code === 'ArrowDown' || ev.code === 'KeyW' || ev.code === 'KeyS' || ev.code === 'KeyE' || ev.code === 'ShiftLeft' || ev.code === 'ShiftRight') {
        ev.preventDefault();
        pickTainted = !pickTainted;
        renderPicker();
        return;
      }
      if (ev.code === 'Enter' || ev.code === 'Space' || ev.code === 'KeyZ' || ev.code === 'KeyJ') { ev.preventDefault(); submitMidRunPick(); return; }
      return;
    }
    if (!GAME_CODES.has(ev.code)) return;
    ev.preventDefault();
    if (!heldKeys.has(ev.code)) {
      heldKeys.add(ev.code);
      flushInput(false);
    }
  };
  const onKeyUp = (ev) => {
    if (heldKeys.delete(ev.code)) {
      ev.preventDefault();
      flushInput(false);
    }
  };
  const onBlur = () => {
    if (heldKeys.size) {
      heldKeys.clear();
      flushInput(true);
    }
  };
  const onTouchReveal = (ev) => { if (ev.pointerType === 'touch' && !touchOn) { touchOn = true; touchRoot.hidden = false; } };
  window.addEventListener('keydown', onKeyDown);
  window.addEventListener('keyup', onKeyUp);
  window.addEventListener('blur', onBlur);
  window.addEventListener('pointerdown', onTouchReveal, { capture: true });

  function pumpInput() {
    if (destroyed) return;
    rafId = requestAnimationFrame(pumpInput);
    flushInput(false);
  }

  function updatePill() {
    const rtt = rttMs != null ? ` · ${Math.round(rttMs)}ms` : '';
    pill.textContent = `P${slot + 1}${rtt}`;
  }

  function cleanupConn() {
    connected = false;
    if (pingTimer) { clearInterval(pingTimer); pingTimer = 0; }
    if (iceTimer) { clearTimeout(iceTimer); iceTimer = 0; }
    if (dc) { try { dc.close(); } catch { /* gone */ } dc = null; }
    if (pc) { try { pc.close(); } catch { /* gone */ } pc = null; }
    if (ws) { try { ws.close(); } catch { /* gone */ } ws = null; }
    video.srcObject = null;
  }

  function connect() {
    cleanupConn();
    if (!code) {
      setStatus('Invalid Party Code', 'That invite link does not carry a valid 6-character party code.', { retry: false });
      return;
    }
    setStatus('Joining Online Co-op', `Connecting to party ${code}...`);

    let sock;
    try { sock = new WebSocket(signalUrl); } catch (e) {
      setStatus('Co-op Unavailable', `Could not connect to ${signalUrl}: ${e.message}`, { retry: true });
      return;
    }
    ws = sock;

    const sendSig = (obj) => { if (ws === sock && sock.readyState === WebSocket.OPEN) sock.send(JSON.stringify(obj)); };

    sock.onopen = () => {
      if (ws !== sock) return;
      sendSig({ type: 'join', code });
    };

    sock.onmessage = async (ev) => {
      if (ws !== sock) return;
      let msg;
      try { msg = JSON.parse(ev.data); } catch { return; }

      if (msg.type === 'joined') {
        peerId = msg.peerId;
        slot = msg.slot || 1;
        updatePill();
        setStatus('Joining Online Co-op', `Joined party ${code} as Player ${slot + 1}. Connecting peer-to-peer stream...`);
        setupPeerConnection(sendSig);
      } else if (msg.type === 'signal' && pc && msg.data) {
        try {
          if (msg.data.sdp) {
            await pc.setRemoteDescription(new RTCSessionDescription(msg.data.sdp));
            if (msg.data.sdp.type === 'offer') {
              const answer = await pc.createAnswer();
              const munged = { type: answer.type, sdp: mungeSdp(answer.sdp) };
              await pc.setLocalDescription(munged);
              sendSig({ type: 'signal', to: 'host', data: { sdp: pc.localDescription } });
            }
          } else if (msg.data.candidate) {
            await pc.addIceCandidate(new RTCIceCandidate(msg.data.candidate));
          }
        } catch (e) {
          log(`[coop-guest] signal error: ${e.message}`);
        }
      } else if (msg.type === 'error') {
        setStatus('Could Not Join Party', msg.message || msg.code || 'Unable to join.', { retry: true });
      } else if (msg.type === 'room-closed') {
        cleanupConn();
        setStatus('Host Left', 'The host ended this co-op session.', { retry: false });
      } else if (msg.type === 'kicked') {
        cleanupConn();
        setStatus('Removed From Party', msg.reason || 'The host removed you from this room.', { retry: false });
      }
    };

    sock.onerror = () => {
      if (ws !== sock) return;
      setStatus('Server Unreachable', `Could not reach multiplayer relay (${signalUrl}).`, {
        hint: 'If your network blocks the default relay, append ?signal=wss://your-relay/coop to the page URL or paste an invite link with ?signal=.',
        retry: true,
      });
    };
    sock.onclose = () => {
      if (ws !== sock) return;
      ws = null;
      if (!connected && statusCard.hidden === false && retryBtn.hidden) {
        setStatus('Disconnected', 'Connection to the co-op lobby closed.', { retry: true });
      }
    };
  }

  function setupPeerConnection(sendSig) {
    pc = new RTCPeerConnection({ iceServers });
    pc.onicecandidate = (ev) => {
      if (ev.candidate) sendSig({ type: 'signal', to: 'host', data: { candidate: ev.candidate } });
    };
    let remoteStream = null;
    pc.ontrack = (ev) => {
      applyLowLatencyReceiver(ev.receiver);
      if (ev.receiver && 'playoutDelayHint' in ev.receiver) appliedPlayoutDelay = ev.receiver.playoutDelayHint;
      if (typeof MediaStream === 'function') {
        if (!remoteStream) remoteStream = new MediaStream();
        if (ev.track && !remoteStream.getTrackById(ev.track.id)) remoteStream.addTrack(ev.track);
        if (video.srcObject !== remoteStream) video.srcObject = remoteStream;
      } else {
        const stream = (ev.streams && ev.streams[0]) || null;
        if (stream && video.srcObject !== stream) video.srcObject = stream;
      }
      statusCard.hidden = true;
      connected = true;
      updatePill();
      emitState();
      video.muted = false;
      audioBlocked = false;
      syncSoundBanner();
      video.play().catch(() => {
        video.muted = true;
        audioBlocked = true;
        video.play().catch(() => {});
        syncSoundBanner();
      });
      lobbyHint.hidden = true;
      peekHud(3000);
    };
    pc.ondatachannel = (ev) => {
      dc = ev.channel;
      dc.binaryType = 'arraybuffer';
      dc.onopen = () => {
        log('[coop-guest] input channel open');
        lastSentKey = '';
        flushInput(true);
        if (pingTimer) clearInterval(pingTimer);
        pingTimer = setInterval(() => {
          if (dc && dc.readyState === 'open') {
            try { dc.send(encodePingPacket(performance.now(), false)); } catch { /* gone */ }
          }
        }, 2000);
        emitState();
      };
      dc.onmessage = (mev) => {
        const st = decodeStatePacket(mev.data);
        if (st) {
          applyHostState(st);
          return;
        }
        const ping = decodePingPacket(mev.data);
        if (ping) {
          if (!ping.pong && dc && dc.readyState === 'open') {
            try { dc.send(encodePingPacket(ping.ts, true)); } catch { /* gone */ }
          } else if (ping.pong) {
            rttMs = Math.max(0, performance.now() - ping.ts);
            updatePill();
          }
          return;
        }
        const rmb = decodeRumblePacket(mev.data);
        if (rmb) {
          lastRumble = rmb;
          const gp = firstGamepad();
          if (gp) rumble(gp, rmb.left, rmb.right);
          else if (touchOn && (rmb.left > 4000 || rmb.right > 4000) && navigator.vibrate) {
            try { navigator.vibrate(Math.min(120, Math.round(Math.max(rmb.left, rmb.right) / 655))); } catch { /* not allowed */ }
          }
        }
      };
    };
    pc.onconnectionstatechange = () => {
      if (!pc) return;
      const st = pc.connectionState;
      if (st === 'connected') {
        if (iceTimer) { clearTimeout(iceTimer); iceTimer = 0; }
        statusCard.hidden = true;
        connected = true;
        emitState();
      } else if (st === 'failed') {
        setStatus('Peer-to-Peer Connection Failed', 'Could not establish a direct WebRTC stream with the host.', {
          hint: 'One of you may be behind a strict firewall or symmetric NAT (such as school or corporate Wi-Fi). Try a different network or mobile hotspot.',
          retry: true,
        });
      } else if (st === 'disconnected') {
        setStatus('Reconnecting...', 'Lost stream from host; waiting for connection to recover.', { retry: true });
      }
    };
    iceTimer = setTimeout(() => {
      if (!connected && pc) {
        setStatus('Taking Longer Than Usual...', `Still negotiating direct peer-to-peer connection to party ${code}.`, {
          hint: 'Strict NAT or school/corporate firewalls can block direct WebRTC connections.',
          retry: true,
        });
      }
    }, 12000);
  }

  function destroy() {
    if (destroyed) return;
    destroyed = true;
    cancelAnimationFrame(rafId);
    if (hudFadeTimer) clearTimeout(hudFadeTimer);
    cleanupConn();
    window.removeEventListener('keydown', onKeyDown);
    window.removeEventListener('keyup', onKeyUp);
    window.removeEventListener('blur', onBlur);
    window.removeEventListener('pointerdown', onTouchReveal, { capture: true });
    root.remove();
    touchRoot.remove();
    if (gameCanvas) gameCanvas.hidden = false;
  }

  rafId = requestAnimationFrame(pumpInput);
  connect();

  const api = {
    destroy,
    reconnect: connect,
    state: () => ({
      code,
      peerId,
      slot,
      connected,
      rttMs,
      lastRumble,
      dcOpen: !!(dc && dc.readyState === 'open'),
      videoPlaying: !!(video && video.srcObject && video.videoWidth > 0),
      videoWidth: video ? video.videoWidth : 0,
      videoHeight: video ? video.videoHeight : 0,
      playoutDelayHint: appliedPlayoutDelay,
      hostMode,
      slotActive,
      pickerOpen,
      unlockMask: { ...unlockMask },
    }),
    pickCharacter(charId) {
      if (!isCharUnlocked(unlockMask, charId)) return false;
      if (!dc || dc.readyState !== 'open') return false;
      pickSubmitted = true;
      pickerOpen = false;
      pickerCard.hidden = true;
      dc.send(encodePickPacket(charId, 3));
      return true;
    },
    // Allow automated tests to send a synthetic pad snapshot directly over the DataChannel
    sendPad(padState) {
      if (!dc || dc.readyState !== 'open') return false;
      seq = (seq + 1) & 0xff;
      lastSentKey = padStateKey(padState);
      lastSentAt = performance.now();
      dc.send(encodePadPacket(seq, padState));
      return true;
    },
  };
  if (typeof window !== 'undefined') window.isaacCoopGuest = api;
  return api;
}
