// coop.mjs -- browser-native Online Co-op via WebRTC ("Remote Play Together", issue #28).
//
// Host runs the game (Wasm + WebGL2 + WebAudio) and streams the 960x540 canvas and
// master audio bus over peer-to-peer WebRTC to up to 3 Guests matched by a 6-character
// party code or invite link (?coop=XXXXXX). Guests skip downloading Wasm/archives
// entirely (<1s join, works on phones/Chromebooks without JSPI) and send 60 Hz virtual
// XInput controller state (from keyboard, physical gamepad, or touch controls) back over
// an unordered RTCDataChannel. The host injects those into free XInput slots (0..3) so
// Repentance+ True Co-op works natively -- including with mods!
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

// ---- pure helpers (unit-testable without DOM / WebRTC) -------------------------

export function normalizeCoopCode(raw) {
  const s = String(raw == null ? '' : raw).trim().toUpperCase().replace(/[^A-Z0-9]/g, '');
  return s.length === 6 ? s : null;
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
// Remote peers occupy XInput slots after any connected local physical pads (up to 4 total).
export function createVirtualPadRegistry({ maxSlots = 4, staleMs = 2500, now = () => performance.now() } = {}) {
  const entries = new Map(); // peerId -> { peerId, state, lastKey, packet, lastSeq, updatedAt }
  const order = [];          // stable insertion order of connected remote peers

  function attach(peerId) {
    const id = String(peerId);
    if (entries.has(id)) return entries.get(id);
    const rec = { peerId: id, state: { ...NEUTRAL_PAD }, lastKey: padStateKey(NEUTRAL_PAD), packet: 1, lastSeq: -1, updatedAt: now() };
    entries.set(id, rec);
    order.push(id);
    return rec;
  }

  function detach(peerId) {
    const id = String(peerId);
    if (!entries.delete(id)) return false;
    const idx = order.indexOf(id);
    if (idx >= 0) order.splice(idx, 1);
    return true;
  }

  function clear() {
    entries.clear();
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
    const idx = (slot | 0) - Math.max(0, localCount | 0);
    if (idx < 0 || slot >= maxSlots || idx >= order.length) return null;
    return entries.get(order[idx]) || null;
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
    count: () => order.length,
    peers: () => order.slice(),
  };
}

// ---- Host WebRTC + UI controller -----------------------------------------------

export function createCoopHost(opts) {
  const {
    canvas,
    stage,
    signalUrl = DEFAULT_SIGNAL_URL,
    iceServers = DEFAULT_ICE_SERVERS,
    getAudio = () => null,
    virtualPads,
    onWakePads = () => {},
    onJoinCode = null,
    log = (line) => console.log(line),
  } = opts;

  let ws = null;
  let roomCode = null;
  let statusText = 'Not hosting';
  let errorText = '';
  let fps = 60;
  let mediaStream = null;
  let audioDest = null;
  let audioTappedMaster = null;
  const peers = new Map(); // peerId -> { id, slot, name, pc, dc, state, rttMs, iceTimer }
  const listeners = new Set();

  const notify = () => {
    const snap = snapshot();
    for (const fn of [...listeners]) { try { fn(snap); } catch { /* listener error */ } }
  };

  function snapshot() {
    return {
      hosting: !!roomCode,
      connecting: !!ws && !roomCode && ws.readyState === WebSocket.CONNECTING,
      code: roomCode,
      inviteUrl: roomCode ? coopInviteUrl(roomCode) : '',
      status: statusText,
      error: errorText,
      fps,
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

  function ensureStream() {
    if (mediaStream) return mediaStream;
    if (!canvas || typeof canvas.captureStream !== 'function') {
      throw new Error('This browser cannot capture the game canvas for WebRTC streaming.');
    }
    const stream = canvas.captureStream(fps);
    const audioTrack = attachAudioTrack();
    if (audioTrack) stream.addTrack(audioTrack);
    mediaStream = stream;
    return mediaStream;
  }

  // If WebAudio initializes after hosting starts, add the audio track to existing peers.
  function syncAudio() {
    if (!mediaStream) return;
    if (mediaStream.getAudioTracks().length) return;
    const track = attachAudioTrack();
    if (!track) return;
    mediaStream.addTrack(track);
    for (const p of peers.values()) {
      try { p.pc.addTrack(track, mediaStream); } catch { /* peer closed */ }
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
    const p = peers.get(peerId);
    if (!p) return;
    peers.delete(peerId);
    if (p.iceTimer) clearTimeout(p.iceTimer);
    try { if (p.dc) p.dc.close(); } catch { /* gone */ }
    try { if (p.pc) p.pc.close(); } catch { /* gone */ }
    if (virtualPads) virtualPads.detach(peerId);
    onWakePads();
    notify();
  }

  async function onPeerJoined(peerId, slot, name) {
    dropPeer(peerId);
    let stream;
    try { stream = ensureStream(); } catch (e) {
      errorText = e.message;
      notify();
      return;
    }
    syncAudio();

    const pc = new RTCPeerConnection({ iceServers });
    const rec = { id: peerId, slot, name: name || `Player ${slot + 1}`, pc, dc: null, state: 'connecting', rttMs: null, iceTimer: null };
    peers.set(peerId, rec);
    if (virtualPads) virtualPads.attach(peerId);
    onWakePads();
    notify();

    for (const track of stream.getTracks()) {
      const sender = pc.addTrack(track, stream);
      if (track.kind === 'video' && typeof sender.getParameters === 'function' && typeof sender.setParameters === 'function') {
        try {
          const params = sender.getParameters();
          if (!params.encodings || !params.encodings.length) params.encodings = [{}];
          params.encodings[0].maxBitrate = fps >= 60 ? 2800000 : 1800000;
          params.encodings[0].maxFramerate = fps;
          params.degradationPreference = 'maintain-framerate';
          sender.setParameters(params).catch(() => {});
        } catch { /* optional */ }
      }
    }

    const dc = pc.createDataChannel('pad', { ordered: false, maxRetransmits: 0 });
    dc.binaryType = 'arraybuffer';
    rec.dc = dc;
    dc.onopen = () => {
      rec.state = 'connected';
      if (rec.iceTimer) { clearTimeout(rec.iceTimer); rec.iceTimer = null; }
      log(`[coop] ${rec.name} (${peerId}) connected on virtual controller`);
      onWakePads();
      notify();
    };
    dc.onclose = () => {
      if (peers.get(peerId) === rec) { rec.state = 'disconnected'; notify(); }
    };
    dc.onmessage = (ev) => {
      const raw = ev.data;
      const pad = decodePadPacket(raw);
      if (pad) {
        if (virtualPads) virtualPads.update(peerId, pad.seq, pad.state);
        return;
      }
      const ping = decodePingPacket(raw);
      if (ping && !ping.pong && dc.readyState === 'open') {
        try { dc.send(encodePingPacket(ping.ts, true)); } catch { /* gone */ }
      }
    };

    pc.onicecandidate = (ev) => {
      if (ev.candidate) sendSignal({ type: 'signal', to: peerId, data: { candidate: ev.candidate } });
    };
    pc.onconnectionstatechange = () => {
      const st = pc.connectionState;
      if (st === 'connected') {
        rec.state = 'connected';
        if (rec.iceTimer) { clearTimeout(rec.iceTimer); rec.iceTimer = null; }
      } else if (st === 'failed') {
        rec.state = 'failed (NAT/firewall)';
        log(`[coop] peer ${peerId} WebRTC connection failed (likely strict NAT/firewall)`);
      } else if (st === 'disconnected') {
        rec.state = 'reconnecting';
      } else if (st === 'closed') {
        dropPeer(peerId);
        return;
      }
      notify();
    };
    rec.iceTimer = setTimeout(() => {
      if (peers.get(peerId) === rec && rec.state === 'connecting') {
        rec.state = 'slow (NAT/firewall?)';
        notify();
      }
    }, 12000);

    try {
      const offer = await pc.createOffer();
      await pc.setLocalDescription(offer);
      sendSignal({ type: 'signal', to: peerId, data: { sdp: pc.localDescription } });
    } catch (e) {
      log(`[coop] offer failed for ${peerId}: ${e.message}`);
      dropPeer(peerId);
    }
  }

  async function onRemoteSignal(from, data) {
    const rec = peers.get(from);
    if (!rec || !data) return;
    try {
      if (data.sdp) await rec.pc.setRemoteDescription(new RTCSessionDescription(data.sdp));
      else if (data.candidate) await rec.pc.addIceCandidate(new RTCIceCandidate(data.candidate));
    } catch (e) {
      log(`[coop] signal error from ${from}: ${e.message}`);
    }
  }

  function start(targetFps) {
    if (targetFps === 30 || targetFps === 60) fps = targetFps;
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
          errorText = 'Co-op lobby server did not answer in time.';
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
        for (const id of [...peers.keys()]) dropPeer(id);
        if (wasHosting && !errorText) statusText = 'Co-op lobby disconnected';
        notify();
        if (!settled) { settled = true; reject(new Error(errorText || 'Disconnected')); }
      };
    });
  }

  function stop(keepError = false) {
    if (ws) {
      const s = ws;
      ws = null;
      try { if (s.readyState === WebSocket.OPEN) s.send(JSON.stringify({ type: 'close' })); } catch { /* gone */ }
      try { s.close(); } catch { /* gone */ }
    }
    for (const id of [...peers.keys()]) dropPeer(id);
    if (virtualPads) virtualPads.clear();
    if (mediaStream) {
      for (const t of mediaStream.getTracks()) { try { t.stop(); } catch { /* gone */ } }
      mediaStream = null;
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
    sendSignal({ type: 'kick', peerId });
    dropPeer(peerId);
  }

  function forwardRumble(peerId, left, right) {
    const rec = peers.get(String(peerId));
    if (!rec || !rec.dc || rec.dc.readyState !== 'open') return false;
    try { rec.dc.send(encodeRumblePacket(left, right)); return true; } catch { return false; }
  }

  // ---- Host UI dialog + live badge ---------------------------------------------
  const dialog = document.createElement('dialog');
  dialog.id = 'coop-dialog';
  dialog.innerHTML = `
    <h3>Online Co-op</h3>
    <div class="note">Share a party code or link so up to 3 friends join your run over WebRTC (works with mods; guests do not need to download the game).</div>
    <div id="coop-host-box" class="coop-box">
      <div class="row">
        <button id="coop-start-btn" type="button">Host Co-op Room</button>
        <label class="coop-fps"><input id="coop-fps30" type="checkbox"> 30 fps (lower bandwidth)</label>
      </div>
      <div id="coop-active" hidden>
        <div class="coop-code-row">
          <span class="note">Party code:</span>
          <strong id="coop-code">------</strong>
          <button id="coop-copy-code" type="button">Copy code</button>
          <button id="coop-copy-link" type="button">Copy invite link</button>
        </div>
        <div class="note">Start a run, then guests press <b>Enter</b> (or <b>Start</b> on a controller) in the starting room to join as P2–P4.</div>
        <div id="coop-peers" class="coop-peers"></div>
        <div class="row"><button id="coop-stop-btn" type="button">Stop Hosting</button></div>
      </div>
      <div id="coop-status" class="note"></div>
    </div>
    <hr class="coop-sep">
    <div id="coop-join-box" class="coop-box">
      <div class="note">Or join a friend's room:</div>
      <div class="row">
        <input id="coop-join-input" type="text" maxlength="8" placeholder="6-char code" autocomplete="off" autocapitalize="characters" spellcheck="false">
        <button id="coop-join-btn" type="button">Join Room</button>
      </div>
    </div>
    <div class="row"><button id="coop-close-btn" type="button">Close</button></div>`;
  const main = stage && stage.parentNode ? stage.parentNode : document.body;
  main.appendChild(dialog);

  const badge = document.createElement('button');
  badge.id = 'coop-badge';
  badge.type = 'button';
  badge.hidden = true;
  badge.title = 'Open Online Co-op menu';
  main.appendChild(badge);

  const q = (sel) => dialog.querySelector(sel);
  const startBtn = q('#coop-start-btn'), stopBtn = q('#coop-stop-btn'), fps30 = q('#coop-fps30');
  const activeBox = q('#coop-active'), codeEl = q('#coop-code'), peersEl = q('#coop-peers'), statusEl = q('#coop-status');
  const copyCodeBtn = q('#coop-copy-code'), copyLinkBtn = q('#coop-copy-link');
  const joinInput = q('#coop-join-input'), joinBtn = q('#coop-join-btn'), closeBtn = q('#coop-close-btn');

  function copyText(text, btn, doneLabel) {
    const prev = btn.textContent;
    const ok = () => { btn.textContent = doneLabel; setTimeout(() => { btn.textContent = prev; }, 1400); };
    if (navigator.clipboard && navigator.clipboard.writeText) {
      navigator.clipboard.writeText(text).then(ok, () => { window.prompt('Copy:', text); });
    } else {
      window.prompt('Copy:', text);
    }
  }

  function renderUi(snap) {
    startBtn.hidden = snap.hosting;
    startBtn.disabled = snap.connecting;
    fps30.disabled = snap.hosting || snap.connecting;
    activeBox.hidden = !snap.hosting;
    if (snap.code) codeEl.textContent = snap.code;
    statusEl.textContent = snap.error || (snap.hosting ? '' : snap.status);
    statusEl.style.color = snap.error ? 'var(--err)' : '';

    peersEl.innerHTML = '';
    if (snap.hosting) {
      if (!snap.peers.length) {
        const empty = document.createElement('div');
        empty.className = 'note';
        empty.textContent = 'Waiting for guests (0 / 3)...';
        peersEl.appendChild(empty);
      } else {
        for (const p of snap.peers) {
          const row = document.createElement('div');
          row.className = 'coop-peer-row';
          const lbl = document.createElement('span');
          lbl.textContent = `${p.name} (Slot ${p.slot + 1}) — ${p.state}`;
          const kb = document.createElement('button');
          kb.type = 'button';
          kb.textContent = 'Kick';
          kb.addEventListener('click', () => kick(p.id));
          row.append(lbl, kb);
          peersEl.appendChild(row);
        }
      }
      badge.hidden = false;
      badge.textContent = `CO-OP ${snap.code} · ${snap.peers.length}/3`;
    } else {
      badge.hidden = true;
    }
  }

  listeners.add(renderUi);
  renderUi(snapshot());

  startBtn.addEventListener('click', () => { start(fps30.checked ? 30 : 60).catch(() => {}); });
  stopBtn.addEventListener('click', () => stop());
  copyCodeBtn.addEventListener('click', () => { if (roomCode) copyText(roomCode, copyCodeBtn, 'Copied!'); });
  copyLinkBtn.addEventListener('click', () => { if (roomCode) copyText(coopInviteUrl(roomCode), copyLinkBtn, 'Link copied!'); });
  closeBtn.addEventListener('click', () => dialog.close());
  badge.addEventListener('click', () => open());

  function doJoin() {
    const code = normalizeCoopCode(joinInput.value);
    if (!code) { statusEl.textContent = 'Enter a 6-character party code.'; statusEl.style.color = 'var(--err)'; return; }
    if (onJoinCode) { dialog.close(); onJoinCode(code); return; }
    location.href = coopInviteUrl(code);
  }
  joinBtn.addEventListener('click', doJoin);
  joinInput.addEventListener('keydown', (ev) => { if (ev.key === 'Enter') { ev.preventDefault(); doJoin(); } });

  function open() {
    renderUi(snapshot());
    if (!dialog.open) dialog.showModal();
  }
  function close() { if (dialog.open) dialog.close(); }

  return {
    start,
    stop,
    kick,
    open,
    close,
    syncAudio,
    forwardRumble,
    snapshot,
    isOpen: () => dialog.open,
    isHosting: () => !!roomCode,
    code: () => roomCode,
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
    <div id="coop-guest-banner" hidden>Click or tap to enable sound &amp; controls</div>
    <div id="coop-guest-hud">
      <span id="coop-guest-pill">CO-OP ${code || ''}</span>
      <button id="coop-guest-help-btn" type="button">Controls</button>
      <button id="coop-guest-leave-btn" type="button">Leave</button>
    </div>
    <div id="coop-guest-controls">WASD Move · Arrows Shoot · Enter Join/Start · Z Confirm (A) · X Back (B) · Space Item · E Bomb · Q Card · Ctrl Drop · Tab Map · Gamepad supported</div>
    <div id="coop-guest-status">
      <h3 id="coop-gs-title">Joining Online Co-op</h3>
      <div id="coop-gs-text" class="note">Connecting to party ${code || ''}...</div>
      <div id="coop-gs-hint" class="note" hidden></div>
      <div class="row">
        <button id="coop-gs-retry" type="button" hidden>Retry</button>
        <button id="coop-gs-solo" type="button">Play Solo</button>
      </div>
    </div>`;
  stage.appendChild(root);

  const video = root.querySelector('#coop-video');
  const banner = root.querySelector('#coop-guest-banner');
  const pill = root.querySelector('#coop-guest-pill');
  const helpBtn = root.querySelector('#coop-guest-help-btn');
  const leaveBtn = root.querySelector('#coop-guest-leave-btn');
  const controlsBar = root.querySelector('#coop-guest-controls');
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
  let seq = 0, lastSentKey = '', lastSentAt = 0;
  let rafId = 0, pingTimer = 0, iceTimer = 0, helpTimer = 0;

  function setStatus(title, text, { hint = '', retry = false } = {}) {
    statusTitle.textContent = title;
    statusText.textContent = text;
    statusHint.textContent = hint;
    statusHint.hidden = !hint;
    retryBtn.hidden = !retry;
    statusCard.hidden = false;
  }

  function leaveToSolo() {
    destroy();
    if (onExitSolo) { onExitSolo(); return; }
    try {
      const u = new URL(document.baseURI);
      u.searchParams.delete('coop');
      location.replace(u.href);
    } catch { location.reload(); }
  }

  function unlockMedia() {
    banner.hidden = true;
    video.muted = false;
    video.play().catch(() => { video.muted = true; video.play().catch(() => {}); });
  }

  banner.addEventListener('click', unlockMedia);
  root.addEventListener('pointerdown', () => { if (!banner.hidden) unlockMedia(); });
  helpBtn.addEventListener('click', () => { controlsBar.hidden = !controlsBar.hidden; });
  leaveBtn.addEventListener('click', leaveToSolo);
  soloBtn.addEventListener('click', leaveToSolo);
  retryBtn.addEventListener('click', () => connect());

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
    };
    btn.addEventListener('pointerdown', (ev) => { ev.preventDefault(); if (!banner.hidden) unlockMedia(); heldTouchBtns.add(id); btn.classList.add('is-held'); syncTouchBtns(); });
    const up = () => { heldTouchBtns.delete(id); btn.classList.remove('is-held'); syncTouchBtns(); };
    btn.addEventListener('pointerup', up);
    btn.addEventListener('pointercancel', up);
    btn.addEventListener('lostpointercapture', up);
  }

  // Keyboard listeners
  const GAME_CODES = new Set([
    'KeyW', 'KeyA', 'KeyS', 'KeyD', 'ArrowUp', 'ArrowDown', 'ArrowLeft', 'ArrowRight',
    'Enter', 'Escape', 'Space', 'Tab', 'Backspace', 'KeyE', 'KeyQ', 'KeyZ', 'KeyX', 'KeyJ', 'KeyK',
    'ShiftLeft', 'ShiftRight', 'ControlLeft', 'ControlRight',
  ]);
  const onKeyDown = (ev) => {
    if (!banner.hidden) unlockMedia();
    if (!GAME_CODES.has(ev.code)) return;
    heldKeys.add(ev.code);
    ev.preventDefault();
  };
  const onKeyUp = (ev) => {
    if (heldKeys.delete(ev.code)) ev.preventDefault();
  };
  const onBlur = () => heldKeys.clear();
  const onTouchReveal = (ev) => { if (ev.pointerType === 'touch' && !touchOn) { touchOn = true; touchRoot.hidden = false; } };
  window.addEventListener('keydown', onKeyDown);
  window.addEventListener('keyup', onKeyUp);
  window.addEventListener('blur', onBlur);
  window.addEventListener('pointerdown', onTouchReveal, { capture: true });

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

  function pumpInput() {
    if (destroyed) return;
    rafId = requestAnimationFrame(pumpInput);
    if (!dc || dc.readyState !== 'open') return;
    const st = currentPadState();
    const k = padStateKey(st);
    const now = performance.now();
    if (k !== lastSentKey || now - lastSentAt >= 50) {
      lastSentKey = k;
      lastSentAt = now;
      seq = (seq + 1) & 0xff;
      try { dc.send(encodePadPacket(seq, st)); } catch { /* closing */ }
    }
  }

  function updatePill() {
    const rtt = rttMs != null ? ` · ${Math.round(rttMs)}ms` : '';
    pill.textContent = `CO-OP ${code || ''} · P${slot + 1}${rtt}`;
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
              await pc.setLocalDescription(answer);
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
      setStatus('Server Unreachable', `Could not reach the co-op signaling server (${signalUrl}).`, { retry: true });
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
    pc.ontrack = (ev) => {
      const stream = (ev.streams && ev.streams[0]) || new MediaStream([ev.track]);
      if (video.srcObject !== stream) video.srcObject = stream;
      statusCard.hidden = true;
      connected = true;
      updatePill();
      video.muted = false;
      video.play().catch(() => {
        video.muted = true;
        video.play().catch(() => {});
        banner.hidden = false;
      });
      if (!helpTimer) helpTimer = setTimeout(() => { controlsBar.hidden = true; }, 9000);
    };
    pc.ondatachannel = (ev) => {
      dc = ev.channel;
      dc.binaryType = 'arraybuffer';
      dc.onopen = () => {
        log('[coop-guest] input channel open');
        lastSentKey = '';
        if (pingTimer) clearInterval(pingTimer);
        pingTimer = setInterval(() => {
          if (dc && dc.readyState === 'open') {
            try { dc.send(encodePingPacket(performance.now(), false)); } catch { /* gone */ }
          }
        }, 2000);
      };
      dc.onmessage = (mev) => {
        const pong = decodePingPacket(mev.data);
        if (pong && pong.pong) {
          rttMs = Math.max(0, performance.now() - pong.ts);
          updatePill();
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
    if (helpTimer) clearTimeout(helpTimer);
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
    }),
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
