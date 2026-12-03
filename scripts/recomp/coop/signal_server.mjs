#!/usr/bin/env node
// signal_server.mjs -- zero-dependency WebSocket signaling server for Online Co-op (#28).
//
// Relays WebRTC SDP offers/answers and ICE candidates between one Host (running the
// Isaac Wasm engine) and up to 3 Guests (lightweight remote viewers/controllers)
// matched by a short 6-character party code. Media and gamepad inputs flow directly
// peer-to-peer over WebRTC; this server touches only tiny JSON signaling messages.
//
// Usage:
//   node scripts/recomp/coop/signal_server.mjs [--host 127.0.0.1] [--port 8082] [--path /coop]
//   BIND=127.0.0.1 PORT=8082 WS_PATH=/coop node scripts/recomp/coop/signal_server.mjs
import http from 'node:http';
import crypto from 'node:crypto';
import { pathToFileURL } from 'node:url';

const WS_GUID = '258EAFA5-E914-47DA-95CA-C5AB0DC85B11';
const CODE_ALPHABET = 'ABCDEFGHJKLMNPQRSTUVWXYZ23456789'; // 32 unambiguous chars (no 0/O/1/I/L)
const CODE_LEN = 6;

const DEFAULT_MAX_ROOMS = 500;
const DEFAULT_MAX_GUESTS = 3;
const DEFAULT_MAX_FRAME_BYTES = 65536;
const DEFAULT_MAX_CONNS_PER_IP = 16;
const DEFAULT_RATE_WINDOW_MS = 5000;
const DEFAULT_RATE_MAX_MSGS = 80;
const DEFAULT_HEARTBEAT_MS = 25000;
const DEFAULT_ROOM_TTL_MS = 6 * 60 * 60 * 1000;

export function normalizeCode(raw) {
  const s = String(raw == null ? '' : raw).trim().toUpperCase().replace(/[^A-Z0-9]/g, '');
  return s.length === CODE_LEN ? s : null;
}

export function generateCode(existing) {
  for (let tries = 0; tries < 64; tries++) {
    const bytes = crypto.randomBytes(CODE_LEN);
    let code = '';
    for (let i = 0; i < CODE_LEN; i++) code += CODE_ALPHABET[bytes[i] & 31];
    if (!existing || !existing.has(code)) return code;
  }
  throw new Error('could not allocate a unique party code');
}

// ---- minimal RFC 6455 WebSocket codec (server side) ----------------------------

export function encodeWsFrame(opcode, payload) {
  const body = Buffer.isBuffer(payload) ? payload : Buffer.from(payload || '', 'utf8');
  const len = body.length;
  let header;
  if (len < 126) {
    header = Buffer.allocUnsafe(2);
    header[0] = 0x80 | (opcode & 0x0f);
    header[1] = len;
  } else if (len < 65536) {
    header = Buffer.allocUnsafe(4);
    header[0] = 0x80 | (opcode & 0x0f);
    header[1] = 126;
    header.writeUInt16BE(len, 2);
  } else {
    header = Buffer.allocUnsafe(10);
    header[0] = 0x80 | (opcode & 0x0f);
    header[1] = 127;
    header.writeBigUInt64BE(BigInt(len), 2);
  }
  return Buffer.concat([header, body]);
}

function closeFrame(code, reason = '') {
  const r = Buffer.from(String(reason).slice(0, 120), 'utf8');
  const body = Buffer.allocUnsafe(2 + r.length);
  body.writeUInt16BE(code, 0);
  r.copy(body, 2);
  return encodeWsFrame(0x8, body);
}

function attachWebSocket(socket, { maxFrameBytes, onText, onClose }) {
  let buf = Buffer.alloc(0);
  let closed = false;
  let fragChunks = null;
  let fragBytes = 0;

  const client = {
    alive: true,
    sendJson(obj) {
      if (closed || !socket.writable) return false;
      try {
        socket.write(encodeWsFrame(0x1, JSON.stringify(obj)));
        return true;
      } catch {
        return false;
      }
    },
    ping() {
      if (closed || !socket.writable) return false;
      try {
        socket.write(encodeWsFrame(0x9, Buffer.alloc(0)));
        return true;
      } catch {
        return false;
      }
    },
    close(code = 1000, reason = '') {
      if (closed) return;
      closed = true;
      try { if (socket.writable) socket.end(closeFrame(code, reason)); } catch { /* gone */ }
      try { socket.destroy(); } catch { /* gone */ }
      if (onClose) onClose();
    },
    terminate() {
      if (closed) return;
      closed = true;
      try { socket.destroy(); } catch { /* gone */ }
      if (onClose) onClose();
    },
  };

  socket.on('data', (chunk) => {
    if (closed) return;
    buf = buf.length ? Buffer.concat([buf, chunk]) : chunk;
    while (buf.length >= 2 && !closed) {
      const b0 = buf[0], b1 = buf[1];
      const fin = (b0 & 0x80) !== 0;
      const rsv = b0 & 0x70;
      const opcode = b0 & 0x0f;
      const masked = (b1 & 0x80) !== 0;
      if (rsv !== 0) { client.close(1002, 'reserved bits set'); return; }
      if (!masked) { client.close(1002, 'client frames must be masked'); return; }

      let len = b1 & 0x7f;
      let off = 2;
      if (len === 126) {
        if (buf.length < 4) return;
        len = buf.readUInt16BE(2);
        off = 4;
      } else if (len === 127) {
        if (buf.length < 10) return;
        const big = buf.readBigUInt64BE(2);
        if (big > BigInt(maxFrameBytes)) { client.close(1009, 'frame too large'); return; }
        len = Number(big);
        off = 10;
      }
      if (len > maxFrameBytes) { client.close(1009, 'frame too large'); return; }
      if (buf.length < off + 4 + len) return;

      const mask = buf.subarray(off, off + 4);
      const data = Buffer.allocUnsafe(len);
      for (let i = 0; i < len; i++) data[i] = buf[off + 4 + i] ^ mask[i & 3];
      buf = buf.subarray(off + 4 + len);

      // Control frames (may appear between fragments)
      if (opcode === 0x8) { client.close(1000); return; }
      if (opcode === 0x9) {
        if (len > 125 || !fin) { client.close(1002, 'invalid ping'); return; }
        try { if (socket.writable) socket.write(encodeWsFrame(0xA, data)); } catch { /* gone */ }
        continue;
      }
      if (opcode === 0xA) {
        if (len > 125 || !fin) { client.close(1002, 'invalid pong'); return; }
        client.alive = true;
        continue;
      }

      if (opcode === 0x1) {
        if (fragChunks !== null) { client.close(1002, 'unexpected text frame during fragment'); return; }
        if (fin) {
          onText(data.toString('utf8'));
        } else {
          fragChunks = [data];
          fragBytes = len;
        }
      } else if (opcode === 0x0) {
        if (fragChunks === null) { client.close(1002, 'unexpected continuation frame'); return; }
        fragBytes += len;
        if (fragBytes > maxFrameBytes) { client.close(1009, 'message too large'); return; }
        fragChunks.push(data);
        if (fin) {
          const whole = Buffer.concat(fragChunks, fragBytes);
          fragChunks = null;
          fragBytes = 0;
          onText(whole.toString('utf8'));
        }
      } else {
        client.close(1003, 'unsupported opcode');
        return;
      }
    }
  });

  socket.on('close', () => {
    if (closed) return;
    closed = true;
    if (onClose) onClose();
  });
  socket.on('error', () => client.terminate());
  return client;
}

// ---- signaling server ----------------------------------------------------------

export function createSignalServer(opts = {}) {
  const wsPath = (opts.path || opts.wsPath || '/coop').replace(/\/+$/, '') || '/coop';
  const defaultPort = opts.port == null ? 8082 : Number(opts.port);
  const defaultHost = opts.host || '127.0.0.1';
  const maxRooms = opts.maxRooms || DEFAULT_MAX_ROOMS;
  const maxGuests = opts.maxGuests || DEFAULT_MAX_GUESTS;
  const maxFrameBytes = opts.maxFrameBytes || DEFAULT_MAX_FRAME_BYTES;
  const maxConnsPerIp = opts.maxConnsPerIp || DEFAULT_MAX_CONNS_PER_IP;
  const rateWindowMs = opts.rateWindowMs || DEFAULT_RATE_WINDOW_MS;
  const rateMaxMsgs = opts.rateMaxMsgs || DEFAULT_RATE_MAX_MSGS;
  const heartbeatMs = opts.heartbeatMs == null ? DEFAULT_HEARTBEAT_MS : opts.heartbeatMs;
  const roomTtlMs = opts.roomTtlMs == null ? DEFAULT_ROOM_TTL_MS : opts.roomTtlMs;
  const allowedOrigins = Array.isArray(opts.origins) && opts.origins.length ? new Set(opts.origins) : null;
  const log = opts.log || (() => {});

  const startedAt = Date.now();
  const rooms = new Map();     // code -> { code, host, guests: Map<peerId, peer>, nextSeq, createdAt, lastAt }
  const peers = new Set();     // active peer records
  const ipConns = new Map();   // ip -> count

  const clientIp = (req) => {
    const xff = req.headers['x-forwarded-for'];
    if (typeof xff === 'string' && xff.trim()) return xff.split(',')[0].trim();
    return (req.socket && req.socket.remoteAddress) || 'unknown';
  };

  const freeSlot = (room) => {
    const used = new Set([...room.guests.values()].map((g) => g.slot));
    for (let s = 1; s <= maxGuests; s++) if (!used.has(s)) return s;
    return -1;
  };

  function closeRoom(room, reason = 'host-left') {
    if (!room || rooms.get(room.code) !== room) return;
    rooms.delete(room.code);
    for (const guest of [...room.guests.values()]) {
      guest.room = null;
      guest.ws.sendJson({ type: 'room-closed', code: room.code, reason });
      guest.ws.close(1000, reason);
    }
    room.guests.clear();
    if (room.host) room.host.room = null;
    log(`[coop-signal] room ${room.code} closed (${reason}; ${rooms.size} active)`);
  }

  function removePeer(peer) {
    if (peer.removed) return;
    peer.removed = true;
    peers.delete(peer);
    const n = (ipConns.get(peer.ip) || 1) - 1;
    if (n > 0) ipConns.set(peer.ip, n); else ipConns.delete(peer.ip);

    const room = peer.room;
    peer.room = null;
    if (!room) return;
    if (peer.role === 'host') {
      closeRoom(room, 'host-left');
    } else if (peer.role === 'guest' && room.guests.has(peer.id)) {
      room.guests.delete(peer.id);
      room.lastAt = Date.now();
      if (room.host) room.host.ws.sendJson({ type: 'peer-left', peerId: peer.id, slot: peer.slot });
      log(`[coop-signal] guest ${peer.id} left room ${room.code}`);
    }
  }

  function handleMessage(peer, raw) {
    const now = Date.now();
    if (now - peer.rateStart > rateWindowMs) { peer.rateStart = now; peer.rateCount = 0; }
    if (++peer.rateCount > rateMaxMsgs) {
      peer.ws.sendJson({ type: 'error', code: 'rate-limit', message: 'Too many signaling messages.' });
      peer.ws.close(1008, 'rate limit');
      return;
    }

    let msg;
    try { msg = JSON.parse(raw); } catch {
      peer.ws.sendJson({ type: 'error', code: 'bad-json', message: 'Invalid JSON message.' });
      return;
    }
    if (!msg || typeof msg !== 'object' || typeof msg.type !== 'string') return;

    if (msg.type === 'ping') {
      peer.ws.sendJson({ type: 'pong', t: msg.t || now });
      return;
    }

    if (msg.type === 'host') {
      if (peer.room) {
        if (peer.role === 'host') { peer.ws.sendJson({ type: 'hosted', code: peer.room.code, maxGuests }); return; }
        peer.ws.sendJson({ type: 'error', code: 'already-in-room', message: 'Already connected to a room.' });
        return;
      }
      if (rooms.size >= maxRooms) {
        peer.ws.sendJson({ type: 'error', code: 'server-full', message: 'Co-op lobby capacity reached. Try again shortly.' });
        return;
      }
      const code = generateCode(rooms);
      const room = { code, host: peer, guests: new Map(), nextSeq: 1, createdAt: now, lastAt: now };
      rooms.set(code, room);
      peer.role = 'host';
      peer.id = 'host';
      peer.room = room;
      peer.ws.sendJson({ type: 'hosted', code, maxGuests });
      log(`[coop-signal] room ${code} hosted (${rooms.size} active)`);
      return;
    }

    if (msg.type === 'join') {
      if (peer.room) {
        peer.ws.sendJson({ type: 'error', code: 'already-in-room', message: 'Already connected to a room.' });
        return;
      }
      const code = normalizeCode(msg.code);
      if (!code) {
        peer.ws.sendJson({ type: 'error', code: 'invalid-code', message: 'Enter a 6-character party code.' });
        return;
      }
      const room = rooms.get(code);
      if (!room) {
        peer.ws.sendJson({ type: 'error', code: 'not-found', message: `Party ${code} was not found or has closed.` });
        return;
      }
      const slot = freeSlot(room);
      if (slot < 0) {
        peer.ws.sendJson({ type: 'error', code: 'room-full', message: `Party ${code} is full (${maxGuests + 1} players max).` });
        return;
      }
      const id = `g${room.nextSeq++}`;
      const name = typeof msg.name === 'string' ? msg.name.trim().slice(0, 24) : '';
      peer.role = 'guest';
      peer.id = id;
      peer.slot = slot;
      peer.name = name || `Player ${slot + 1}`;
      peer.room = room;
      room.guests.set(id, peer);
      room.lastAt = now;
      peer.ws.sendJson({ type: 'joined', code, peerId: id, slot, name: peer.name });
      room.host.ws.sendJson({ type: 'peer-joined', peerId: id, slot, name: peer.name });
      log(`[coop-signal] ${id} (slot ${slot}) joined room ${code}`);
      return;
    }

    if (msg.type === 'signal') {
      const room = peer.room;
      if (!room || !msg.data || typeof msg.data !== 'object') return;
      room.lastAt = now;
      if (peer.role === 'host') {
        const target = room.guests.get(String(msg.to || ''));
        if (target) target.ws.sendJson({ type: 'signal', from: 'host', data: msg.data });
      } else if (peer.role === 'guest') {
        if (room.host) room.host.ws.sendJson({ type: 'signal', from: peer.id, data: msg.data });
      }
      return;
    }

    if (msg.type === 'kick') {
      const room = peer.room;
      if (!room || peer.role !== 'host') return;
      const target = room.guests.get(String(msg.peerId || ''));
      if (!target) return;
      room.guests.delete(target.id);
      target.room = null;
      target.ws.sendJson({ type: 'kicked', reason: 'Removed by host.' });
      target.ws.close(1000, 'kicked');
      peer.ws.sendJson({ type: 'peer-left', peerId: target.id, slot: target.slot });
      return;
    }

    if (msg.type === 'close') {
      if (peer.room && peer.role === 'host') closeRoom(peer.room, 'host-closed');
    }
  }

  const server = http.createServer((req, res) => {
    const pathname = new URL(req.url || '/', 'http://localhost').pathname.replace(/\/+$/, '') || '/';
    if (req.method === 'GET' && (pathname === '/health' || pathname === `${wsPath}/health`)) {
      const body = JSON.stringify({
        ok: true,
        rooms: rooms.size,
        peers: peers.size,
        uptimeSec: Math.floor((Date.now() - startedAt) / 1000),
      });
      res.writeHead(200, {
        'Content-Type': 'application/json; charset=utf-8',
        'Cache-Control': 'no-store',
        'Access-Control-Allow-Origin': '*',
      });
      res.end(body);
      return;
    }
    res.writeHead(426, { 'Content-Type': 'text/plain; charset=utf-8' });
    res.end('WebSocket upgrade required\n');
  });

  server.on('upgrade', (req, socket) => {
    const pathname = new URL(req.url || '/', 'http://localhost').pathname.replace(/\/+$/, '') || '/';
    if (pathname !== wsPath && pathname !== '/') {
      socket.write('HTTP/1.1 404 Not Found\r\nConnection: close\r\n\r\n');
      socket.destroy();
      return;
    }
    const upgrade = String(req.headers.upgrade || '').toLowerCase();
    const key = req.headers['sec-websocket-key'];
    if (upgrade !== 'websocket' || typeof key !== 'string' || !key.trim()) {
      socket.write('HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n');
      socket.destroy();
      return;
    }
    if (allowedOrigins) {
      const origin = String(req.headers.origin || '');
      if (!allowedOrigins.has(origin)) {
        socket.write('HTTP/1.1 403 Forbidden\r\nConnection: close\r\n\r\n');
        socket.destroy();
        return;
      }
    }
    const ip = clientIp(req);
    const cur = ipConns.get(ip) || 0;
    if (cur >= maxConnsPerIp) {
      socket.write('HTTP/1.1 429 Too Many Requests\r\nConnection: close\r\n\r\n');
      socket.destroy();
      return;
    }
    ipConns.set(ip, cur + 1);

    const accept = crypto.createHash('sha1').update(key.trim() + WS_GUID).digest('base64');
    socket.setNoDelay(true);
    socket.write(
      'HTTP/1.1 101 Switching Protocols\r\n'
      + 'Upgrade: websocket\r\n'
      + 'Connection: Upgrade\r\n'
      + `Sec-WebSocket-Accept: ${accept}\r\n\r\n`,
    );

    const peer = {
      ws: null,
      ip,
      role: null,
      id: null,
      slot: -1,
      name: '',
      room: null,
      removed: false,
      rateStart: Date.now(),
      rateCount: 0,
    };
    peer.ws = attachWebSocket(socket, {
      maxFrameBytes,
      onText: (txt) => handleMessage(peer, txt),
      onClose: () => removePeer(peer),
    });
    peers.add(peer);
  });

  const beatTimer = heartbeatMs > 0 ? setInterval(() => {
    const now = Date.now();
    for (const peer of [...peers]) {
      if (!peer.ws.alive) { peer.ws.terminate(); continue; }
      peer.ws.alive = false;
      peer.ws.ping();
    }
    if (roomTtlMs > 0) {
      for (const room of [...rooms.values()]) {
        if (now - room.lastAt > roomTtlMs) closeRoom(room, 'expired');
      }
    }
  }, heartbeatMs) : null;
  if (beatTimer && beatTimer.unref) beatTimer.unref();

  function shutdown() {
    if (beatTimer) clearInterval(beatTimer);
    for (const room of [...rooms.values()]) closeRoom(room, 'server-shutdown');
    for (const peer of [...peers]) peer.ws.close(1001, 'server shutting down');
    return new Promise((resolve) => server.close(() => resolve()));
  }

  return {
    server,
    rooms,
    peers,
    shutdown,
    close: shutdown,
    listen(port = defaultPort, host = defaultHost) {
      return new Promise((resolve, reject) => {
        server.once('error', reject);
        server.listen(port, host, () => {
          server.off('error', reject);
          const addr = server.address();
          resolve({ host: addr.address, port: addr.port, path: wsPath });
        });
      });
    },
  };
}

// ---- CLI entrypoint ------------------------------------------------------------

function parseArgs(argv) {
  const out = {
    host: process.env.BIND || process.env.HOST || '127.0.0.1',
    port: Number(process.env.PORT || 8082),
    path: process.env.WS_PATH || '/coop',
    origins: process.env.COOP_ORIGINS ? process.env.COOP_ORIGINS.split(',').map((s) => s.trim()).filter(Boolean) : null,
  };
  for (let i = 0; i < argv.length; i++) {
    const a = argv[i];
    if ((a === '--host' || a === '--bind') && argv[i + 1]) out.host = argv[++i];
    else if (a === '--port' && argv[i + 1]) out.port = Number(argv[++i]);
    else if (a === '--path' && argv[i + 1]) out.path = argv[++i];
    else if (a === '--origins' && argv[i + 1]) out.origins = argv[++i].split(',').map((s) => s.trim()).filter(Boolean);
  }
  return out;
}

if (process.argv[1] && import.meta.url === pathToFileURL(process.argv[1]).href) {
  const cfg = parseArgs(process.argv.slice(2));
  const sig = createSignalServer({
    path: cfg.path,
    origins: cfg.origins,
    log: (line) => console.log(line),
  });
  sig.listen(cfg.port, cfg.host).then(({ host, port, path }) => {
    console.log(`[coop-signal] listening on ws://${host}:${port}${path} (health: http://${host}:${port}/health)`);
  }).catch((err) => {
    console.error(`[coop-signal] failed to listen: ${err.message}`);
    process.exit(1);
  });
  let stopping = false;
  const stop = (name) => {
    if (stopping) return;
    stopping = true;
    console.log(`[coop-signal] ${name} received, shutting down...`);
    sig.shutdown().then(() => process.exit(0), () => process.exit(1));
    setTimeout(() => process.exit(0), 3000).unref();
  };
  process.on('SIGTERM', () => stop('SIGTERM'));
  process.on('SIGINT', () => stop('SIGINT'));
}
