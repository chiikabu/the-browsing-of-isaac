// Issue #28 (Online Co-op WebRTC signaling + virtual XInput protocol) and
// Issue #31 (clear saved run recovery filter).
import test from 'node:test';
import assert from 'node:assert/strict';
import http from 'node:http';
import { randomBytes, createHash } from 'node:crypto';
import { readFileSync } from 'node:fs';
import { join, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';
import { createSignalServer, normalizeCode, generateCode, encodeWsFrame } from '../scripts/recomp/coop/signal_server.mjs';
import {
  DEFAULT_SIGNAL_URL, normalizeCoopCode, coopInviteUrl, resolveSignalUrl, isNewerSeq,
  encodePadPacket, decodePadPacket, encodeRumblePacket, decodeRumblePacket,
  encodePingPacket, decodePingPacket, NEUTRAL_PAD, keyboardToXInput, mergeXInput,
  createVirtualPadRegistry,
} from '../scripts/recomp/web/coop.mjs';
import { XI } from '../scripts/recomp/web/gamepad.mjs';
import { isRunSaveKey } from '../scripts/recomp/web/menu_overlay.mjs';

const root = join(dirname(fileURLToPath(import.meta.url)), '..');
const webSrc = (name) => readFileSync(join(root, 'scripts', 'recomp', 'web', name), 'utf8');

// Minimal RFC 6455 masked client for Node 20 (zero external dependencies).
function encodeClientFrame(opcode, payloadBuf) {
  const payload = Buffer.isBuffer(payloadBuf) ? payloadBuf : Buffer.from(payloadBuf || '');
  const len = payload.length;
  const mask = randomBytes(4);
  let header;
  if (len < 126) {
    header = Buffer.alloc(6);
    header[0] = 0x80 | (opcode & 0x0f);
    header[1] = 0x80 | len;
    mask.copy(header, 2);
  } else if (len < 65536) {
    header = Buffer.alloc(8);
    header[0] = 0x80 | (opcode & 0x0f);
    header[1] = 0x80 | 126;
    header.writeUInt16BE(len, 2);
    mask.copy(header, 4);
  } else {
    header = Buffer.alloc(14);
    header[0] = 0x80 | (opcode & 0x0f);
    header[1] = 0x80 | 127;
    header.writeBigUInt64BE(BigInt(len), 2);
    mask.copy(header, 10);
  }
  const masked = Buffer.allocUnsafe(len);
  for (let i = 0; i < len; i++) masked[i] = payload[i] ^ mask[i & 3];
  return Buffer.concat([header, masked]);
}

function connectWs(port, path = '/coop') {
  return new Promise((resolve, reject) => {
    const key = randomBytes(16).toString('base64');
    const expectAccept = createHash('sha1').update(key + '258EAFA5-E914-47DA-95CA-C5AB0DC85B11').digest('base64');
    const req = http.request({
      host: '127.0.0.1',
      port,
      path,
      headers: {
        Connection: 'Upgrade',
        Upgrade: 'websocket',
        'Sec-WebSocket-Version': '13',
        'Sec-WebSocket-Key': key,
      },
    });
    req.on('error', reject);
    req.on('upgrade', (res, socket, head) => {
      if (res.headers['sec-websocket-accept'] !== expectAccept) {
        socket.destroy();
        reject(new Error('bad sec-websocket-accept'));
        return;
      }
      let buf = head && head.length ? Buffer.from(head) : Buffer.alloc(0);
      const queue = [];
      const waiters = [];
      let closed = false;

      const pushMsg = (obj) => {
        if (waiters.length) waiters.shift().resolve(obj);
        else queue.push(obj);
      };

      const drain = () => {
        while (buf.length >= 2) {
          const b0 = buf[0], b1 = buf[1];
          const opcode = b0 & 0x0f;
          const masked = (b1 & 0x80) !== 0;
          let len = b1 & 0x7f;
          let off = 2;
          if (len === 126) { if (buf.length < 4) return; len = buf.readUInt16BE(2); off = 4; }
          else if (len === 127) { if (buf.length < 10) return; len = Number(buf.readBigUInt64BE(2)); off = 10; }
          const need = off + (masked ? 4 : 0) + len;
          if (buf.length < need) return;
          const payload = buf.subarray(off + (masked ? 4 : 0), need);
          buf = buf.subarray(need);
          if (opcode === 0x01) {
            pushMsg(JSON.parse(payload.toString('utf8')));
          } else if (opcode === 0x09) {
            socket.write(encodeClientFrame(0x0a, payload));
          } else if (opcode === 0x08) {
            closed = true;
            socket.end();
          }
        }
      };

      socket.on('data', (chunk) => { buf = Buffer.concat([buf, chunk]); drain(); });
      socket.on('error', () => { closed = true; });
      socket.on('close', () => {
        closed = true;
        while (waiters.length) waiters.shift().reject(new Error('ws closed'));
      });
      drain();

      resolve({
        send(obj) { socket.write(encodeClientFrame(0x01, Buffer.from(JSON.stringify(obj), 'utf8'))); },
        next(timeoutMs = 2000) {
          if (queue.length) return Promise.resolve(queue.shift());
          if (closed) return Promise.reject(new Error('ws closed'));
          return new Promise((res, rej) => {
            const t = setTimeout(() => {
              const i = waiters.findIndex((w) => w.resolve === wrappedRes);
              if (i >= 0) waiters.splice(i, 1);
              rej(new Error('timed out waiting for ws message'));
            }, timeoutMs);
            const wrappedRes = (v) => { clearTimeout(t); res(v); };
            const wrappedRej = (e) => { clearTimeout(t); rej(e); };
            waiters.push({ resolve: wrappedRes, reject: wrappedRej });
          });
        },
        close() {
          if (!closed) {
            closed = true;
            try { socket.write(encodeClientFrame(0x08, Buffer.alloc(0))); } catch { /* gone */ }
            socket.destroy();
          }
        },
      });
    });
    req.end();
  });
}

function httpGetJson(port, path) {
  return new Promise((resolve, reject) => {
    http.get({ host: '127.0.0.1', port, path }, (res) => {
      let body = '';
      res.setEncoding('utf8');
      res.on('data', (c) => { body += c; });
      res.on('end', () => resolve({ status: res.statusCode, json: JSON.parse(body) }));
    }).on('error', reject);
  });
}

test('party code normalization, generation, invite URLs, and signal URL resolution', () => {
  assert.equal(normalizeCode(' abcd23 '), 'ABCD23');
  assert.equal(normalizeCode('ab-cd 23'), 'ABCD23');
  assert.equal(normalizeCode('SHORT'), null);
  assert.equal(normalizeCode('TOOLONG1'), null);
  assert.equal(normalizeCoopCode('xy78kp'), 'XY78KP');
  assert.equal(normalizeCoopCode(''), null);

  const taken = new Set();
  for (let i = 0; i < 40; i++) {
    const c = generateCode(taken);
    assert.match(c, /^[A-Z2-9]{6}$/);
    assert.ok(!taken.has(c));
    taken.add(c);
  }

  assert.equal(coopInviteUrl('ab23cd', 'https://tboi.online/index.html?stats=1#top'), 'https://tboi.online/index.html?coop=AB23CD');
  assert.equal(coopInviteUrl('ab23cd', 'about:srcdoc'), 'https://tboi.online/?coop=AB23CD', 'srcdoc falls back to public origin');
  assert.equal(coopInviteUrl('bad', 'https://tboi.online/'), '');

  assert.equal(resolveSignalUrl(new URLSearchParams('')), DEFAULT_SIGNAL_URL);
  assert.equal(resolveSignalUrl(new URLSearchParams('signal=ws://127.0.0.1:8082/coop')), 'ws://127.0.0.1:8082/coop');
  assert.equal(resolveSignalUrl(new URLSearchParams('signal=https://evil.invalid')), DEFAULT_SIGNAL_URL, 'non-ws schemes rejected');
});

test('binary WebRTC DataChannel codecs round-trip pad, rumble, and ping packets', () => {
  const sample = {
    buttons: XI.START | XI.A | XI.LB | XI.UP,
    lt: 255,
    rt: 128,
    lx: -32768,
    ly: 32767,
    rx: -12345,
    ry: 23456,
  };
  const buf = encodePadPacket(254, sample);
  assert.equal(buf.byteLength, 14);
  const dec = decodePadPacket(buf);
  assert.equal(dec.seq, 254);
  assert.deepEqual(dec.state, sample);
  assert.equal(decodePadPacket(new ArrayBuffer(8)), null);

  const rmb = decodeRumblePacket(encodeRumblePacket(65535, 12345));
  assert.deepEqual(rmb, { left: 65535, right: 12345 });
  assert.equal(decodePadPacket(encodeRumblePacket(1, 2)), null, 'packet tag distinguishes types');

  const ping = decodePingPacket(encodePingPacket(1234.5, false));
  assert.deepEqual(ping, { pong: false, ts: 1234.5 });
  const pong = decodePingPacket(encodePingPacket(1234.5, true));
  assert.deepEqual(pong, { pong: true, ts: 1234.5 });

  // Wrap-around sequence comparisons
  assert.equal(isNewerSeq(0, -1), true);
  assert.equal(isNewerSeq(1, 0), true);
  assert.equal(isNewerSeq(0, 255), true);
  assert.equal(isNewerSeq(5, 250), true);
  assert.equal(isNewerSeq(250, 5), false);
  assert.equal(isNewerSeq(10, 10), false);

  // Server WS frame encoder handles small and medium payloads
  const small = encodeWsFrame(0x01, Buffer.from('hi'));
  assert.equal(small[0], 0x81);
  assert.equal(small[1], 2);
  const medium = encodeWsFrame(0x01, Buffer.alloc(300, 0x41));
  assert.equal(medium[1], 126);
  assert.equal(medium.readUInt16BE(2), 300);
});

test('keyboardToXInput and mergeXInput map Isaac guest controls accurately', () => {
  const st = keyboardToXInput(new Set(['KeyW', 'KeyA', 'ArrowRight', 'Enter', 'KeyZ', 'Space', 'KeyE', 'KeyQ', 'ControlLeft', 'Tab']));
  assert.equal(st.lx, -32768);
  assert.equal(st.ly, 32767);
  assert.equal(st.rx, 32767);
  assert.equal(st.ry, 0);
  assert.equal(st.lt, 255);
  assert.equal(st.rt, 255);
  assert.ok(st.buttons & XI.START);
  assert.ok(st.buttons & XI.A);
  assert.ok(st.buttons & XI.LB);
  assert.ok(st.buttons & XI.RB);
  assert.ok(st.buttons & XI.BACK);

  const merged = mergeXInput(
    { ...NEUTRAL_PAD, buttons: XI.A, lx: 10000, lt: 50 },
    { ...NEUTRAL_PAD, buttons: XI.B, lx: -32768, lt: 255 },
  );
  assert.equal(merged.buttons, XI.A | XI.B);
  assert.equal(merged.lx, -32768);
  assert.equal(merged.lt, 255);
});

test('createVirtualPadRegistry assigns free slots, drops out-of-order packets, and neutralizes stale peers', () => {
  let t = 1000;
  const reg = createVirtualPadRegistry({ staleMs: 500, now: () => t });
  reg.attach('g1');
  reg.attach('g2');
  assert.equal(reg.count(), 2);

  // With 1 local pad, guests occupy slots 1 and 2
  assert.equal(reg.peerAt(0, 1), null);
  assert.equal(reg.peerAt(1, 1).peerId, 'g1');
  assert.equal(reg.peerAt(2, 1).peerId, 'g2');
  assert.equal(reg.peerAt(3, 1), null);

  // Packet counter increments on state change, old seq rejected
  const s0 = reg.stateFor(0, 0);
  assert.equal(s0.packet, 1);
  assert.equal(reg.update('g1', 10, { ...NEUTRAL_PAD, buttons: XI.START }), true);
  assert.equal(reg.stateFor(0, 0).buttons, XI.START);
  assert.equal(reg.stateFor(0, 0).packet, 2);
  assert.equal(reg.update('g1', 9, { ...NEUTRAL_PAD, buttons: XI.B }), false, 'stale seq rejected');
  assert.equal(reg.stateFor(0, 0).buttons, XI.START);

  // Staleness resets outputs to neutral so a lag spike does not hold movement forever
  t += 600;
  assert.equal(reg.stateFor(0, 0).buttons, 0);
  reg.detach('g1');
  assert.equal(reg.count(), 1);
  assert.equal(reg.peerAt(0, 0).peerId, 'g2');
});

test('signal_server.mjs handles host, 3-guest cap, signal relay, kick, health, and host disconnect', async () => {
  const srv = createSignalServer({ host: '127.0.0.1', port: 0, wsPath: '/coop', heartbeatMs: 60000 });
  const addr = await srv.listen();
  const sockets = [];
  const open = async () => { const s = await connectWs(addr.port, '/coop'); sockets.push(s); return s; };

  try {
    const h0 = await httpGetJson(addr.port, '/coop/health');
    assert.equal(h0.status, 200);
    assert.equal(h0.json.ok, true);
    assert.equal(h0.json.rooms, 0);

    const host = await open();
    host.send({ type: 'host' });
    const hosted = await host.next();
    assert.equal(hosted.type, 'hosted');
    assert.match(hosted.code, /^[A-Z2-9]{6}$/);

    // Invalid and nonexistent codes
    const bad = await open();
    bad.send({ type: 'join', code: 'ZZ' });
    assert.equal((await bad.next()).code, 'invalid-code');
    bad.send({ type: 'join', code: 'AAAAAA' });
    assert.equal((await bad.next()).code, 'not-found');

    // Join 3 guests (max capacity)
    const g1 = await open(), g2 = await open(), g3 = await open();
    g1.send({ type: 'join', code: hosted.code, name: 'Maggy' });
    const j1 = await g1.next();
    const hj1 = await host.next();
    assert.equal(j1.type, 'joined');
    assert.equal(j1.slot, 1);
    assert.equal(hj1.type, 'peer-joined');
    assert.equal(hj1.peerId, j1.peerId);
    assert.equal(hj1.name, 'Maggy');

    g2.send({ type: 'join', code: hosted.code });
    const j2 = await g2.next();
    await host.next();
    assert.equal(j2.slot, 2);

    g3.send({ type: 'join', code: hosted.code });
    const j3 = await g3.next();
    await host.next();
    assert.equal(j3.slot, 3);

    // 4th guest rejected with room-full
    const g4 = await open();
    g4.send({ type: 'join', code: hosted.code });
    const full = await g4.next();
    assert.equal(full.type, 'error');
    assert.equal(full.code, 'room-full');

    // Bidirectional signal relay
    host.send({ type: 'signal', to: j1.peerId, data: { sdp: { type: 'offer', sdp: 'v=0' } } });
    const sigToGuest = await g1.next();
    assert.equal(sigToGuest.type, 'signal');
    assert.equal(sigToGuest.from, 'host');
    assert.equal(sigToGuest.data.sdp.type, 'offer');

    g1.send({ type: 'signal', to: 'host', data: { sdp: { type: 'answer', sdp: 'v=0' } } });
    const sigToHost = await host.next();
    assert.equal(sigToHost.type, 'signal');
    assert.equal(sigToHost.from, j1.peerId);
    assert.equal(sigToHost.data.sdp.type, 'answer');

    // Kick frees a slot
    host.send({ type: 'kick', peerId: j2.peerId });
    assert.equal((await g2.next()).type, 'kicked');
    const leftMsg = await host.next();
    assert.equal(leftMsg.type, 'peer-left');
    assert.equal(leftMsg.peerId, j2.peerId);

    // Health reflects 1 active room
    const h1 = await httpGetJson(addr.port, '/health');
    assert.equal(h1.json.rooms, 1);

    // Host close notifies remaining guests and cleans up room
    host.send({ type: 'close' });
    assert.equal((await g1.next()).type, 'room-closed');
    assert.equal((await g3.next()).type, 'room-closed');
    const h2 = await httpGetJson(addr.port, '/health');
    assert.equal(h2.json.rooms, 0);
  } finally {
    for (const s of sockets) s.close();
    await srv.close();
  }
});

test('issue #31: isRunSaveKey targets only suspended run files and preserves persistent saves', () => {
  assert.equal(isRunSaveKey('c:/isaac/documents/my games/binding of isaac repentance+/gamestate1.dat'), true);
  assert.equal(isRunSaveKey('c:/isaac/documents/my games/binding of isaac repentance+/rep_gamestate2.dat'), true);
  assert.equal(isRunSaveKey('c:/isaac/documents/my games/binding of isaac repentance+/rep+rerunstate1.dat'), true);
  assert.equal(isRunSaveKey('c:/isaac/documents/my games/binding of isaac repentance+/rerunstate3.dat'), true);
  assert.equal(isRunSaveKey('slot', 'documents/gamestate1.dat'), true);

  // Must NEVER match persistent saves, backups, or options.ini
  assert.equal(isRunSaveKey('c:/isaac/documents/my games/binding of isaac repentance+/persistentgamedata1.dat'), false);
  assert.equal(isRunSaveKey('c:/isaac/documents/my games/binding of isaac repentance+/rep_persistentgamedata1.dat'), false);
  assert.equal(isRunSaveKey('c:/isaac/documents/my games/binding of isaac repentance+/save_backups/20260101.rep+persistentgamedata1.dat'), false);
  assert.equal(isRunSaveKey('c:/isaac/documents/my games/binding of isaac repentance+/options.ini'), false);
});

test('web integration contracts: guest fast-path precedes JSPI/WebGL2, virtual pads wired, clearrun-btn wired', () => {
  const play = webSrc('play.mjs');
  const boot = webSrc('boot_web.mjs');
  const html = webSrc('play.html');

  const guestAt = play.indexOf('startCoopGuest(');
  const jspiAt = play.indexOf('WebAssembly.Suspending');
  const wasmAt = play.indexOf("import('./boot_web.mjs')");
  assert.ok(guestAt > 0 && jspiAt > guestAt && wasmAt > jspiAt, 'guest ?coop= fast-path executes before JSPI/WebGL2 and Wasm boot');

  assert.ok(boot.includes('window.isaacVirtualPads'), 'boot_web merges virtual co-op pads');
  assert.ok(boot.includes('window.isaacVirtualPadRumble'), 'boot_web forwards rumble to virtual co-op peers');
  assert.ok(boot.includes("document.getElementById('coop-dialog')"), 'boot_web yields keyboard input while coop-dialog is open');

  assert.ok(html.includes('id="clearrun-btn"'), 'play.html provides Clear saved run recovery button');
  assert.ok(play.includes('offerClearRun()') && play.includes('window.isaacClearSavedRuns = clearSavedRuns'), 'play.mjs exposes Issue #31 clear-run safeguard');
});
