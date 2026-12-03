// drive_coop.mjs -- end-to-end 2-page WebRTC Online Co-op verification (issue #28).
//
//   node scripts/recomp/web/drive_coop.mjs
//
// Spins up the real zero-dependency signaling server (signal_server.mjs) and a local
// static server for scripts/recomp/web/, opens a Host page (960x540 animated canvas +
// WebAudio master bus + real coop.mjs createCoopHost) and a Guest page running the real
// play.html + play.mjs (?coop=CODE&signal=ws://...), and verifies:
//   1. Guest ?coop=CODE skips Wasm/archive downloads (0 requests for boot.wasm/dist.json).
//   2. WebRTC media stream delivers 960x540 video frames to Guest <video id="coop-video">.
//   3. RTCDataChannel opens and measures live RTT via binary ping/pong.
//   4. Guest keyboard input (Enter, D, ArrowUp) arrives in Host virtual XInput slot 0.
//   5. Host rumble forwards back over the DataChannel to Guest.
//   6. Host Kick disconnects Guest and displays the kicked notice.
import { createRequire } from 'node:module';
import http from 'node:http';
import { readFileSync, existsSync } from 'node:fs';
import { join, dirname, extname } from 'node:path';
import { fileURLToPath } from 'node:url';
import { createSignalServer } from '../coop/signal_server.mjs';

const HERE = dirname(fileURLToPath(import.meta.url));
const require = createRequire(join(HERE, '..', '..', '..', 'package.json'));
const { chromium } = require('playwright');

const MIME = {
  '.html': 'text/html; charset=utf-8',
  '.mjs': 'text/javascript; charset=utf-8',
  '.js': 'text/javascript; charset=utf-8',
  '.css': 'text/css; charset=utf-8',
  '.json': 'application/json; charset=utf-8',
  '.png': 'image/png',
};

const HOST_HARNESS_HTML = `<!doctype html>
<html lang="en">
<head><meta charset="utf-8"><title>Co-op Host Harness</title></head>
<body style="margin:0;background:#000">
<main>
  <div id="stage">
    <canvas id="canvas" width="960" height="540"></canvas>
  </div>
</main>
<script type="module">
  import { createVirtualPadRegistry, createCoopHost } from './coop.mjs';
  const canvas = document.getElementById('canvas');
  const ctx = canvas.getContext('2d');
  let frame = 0;
  function draw() {
    frame++;
    ctx.fillStyle = '#1a1410';
    ctx.fillRect(0, 0, 960, 540);
    ctx.fillStyle = '#e0a842';
    ctx.fillRect((frame * 7) % 880, 220, 80, 80);
    requestAnimationFrame(draw);
  }
  draw();
  const signalUrl = new URLSearchParams(location.search).get('signal');
  const virtualPads = createVirtualPadRegistry();
  window.isaacVirtualPads = virtualPads;
  const host = createCoopHost({
    canvas,
    stage: document.getElementById('stage'),
    signalUrl,
    iceServers: [],
    virtualPads,
  });
  window.isaacCoopHost = host;
  window.startCoopTest = () => host.start(30);
</script>
</body>
</html>`;

function startStaticServer() {
  const guestRequests = [];
  const server = http.createServer((req, res) => {
    const u = new URL(req.url, 'http://127.0.0.1');
    if (req.headers['x-isaac-guest'] || u.searchParams.has('coop')) guestRequests.push(u.pathname);
    if (u.pathname === '/host-harness.html') {
      res.writeHead(200, { 'Content-Type': MIME['.html'] });
      res.end(HOST_HARNESS_HTML);
      return;
    }
    const rel = u.pathname === '/' ? 'play.html' : u.pathname.replace(/^\/+/, '');
    if (rel.includes('..')) { res.writeHead(403); res.end(); return; }
    const full = join(HERE, rel);
    if (!existsSync(full)) {
      guestRequests.push(`404:${rel}`);
      res.writeHead(404);
      res.end('not found');
      return;
    }
    res.writeHead(200, { 'Content-Type': MIME[extname(full)] || 'application/octet-stream' });
    res.end(readFileSync(full));
  });
  return new Promise((resolve) => {
    server.listen(0, '127.0.0.1', () => {
      resolve({ server, port: server.address().port, guestRequests });
    });
  });
}

let failed = 0;
function check(ok, label, detail = '') {
  console.log(`${ok ? '[PASS]' : '[FAIL]'} ${label}${detail ? ` (${detail})` : ''}`);
  if (!ok) failed += 1;
}

const sig = createSignalServer({ host: '127.0.0.1', port: 0, path: '/coop' });
const sigAddr = await sig.listen();
const web = await startStaticServer();
const signalUrl = `ws://127.0.0.1:${sigAddr.port}/coop`;
const baseUrl = `http://127.0.0.1:${web.port}`;

const browser = await chromium.launch({
  headless: true,
  args: ['--use-fake-ui-for-media-stream', '--autoplay-policy=no-user-gesture-required'],
});

try {
  const hostCtx = await browser.newContext({ viewport: { width: 1024, height: 640 } });
  const guestCtx = await browser.newContext({ viewport: { width: 1024, height: 640 } });
  const hostPage = await hostCtx.newPage();
  const guestPage = await guestCtx.newPage();

  const errors = [];
  hostPage.on('pageerror', (e) => errors.push(`host: ${e.message}`));
  guestPage.on('pageerror', (e) => errors.push(`guest: ${e.message}`));

  const guestPaths = [];
  guestPage.on('request', (req) => {
    try { guestPaths.push(new URL(req.url()).pathname); } catch { /* data url */ }
  });

  await hostPage.goto(`${baseUrl}/host-harness.html?signal=${encodeURIComponent(signalUrl)}`, { waitUntil: 'domcontentloaded' });
  const code = await hostPage.evaluate(() => window.startCoopTest());
  check(/^[A-Z2-9]{6}$/.test(code), 'host created 6-char party code', code);

  // Guest opens the REAL play.html?coop=CODE&signal=...
  await guestPage.goto(`${baseUrl}/play.html?coop=${code}&signal=${encodeURIComponent(signalUrl)}`, { waitUntil: 'domcontentloaded' });

  // Wait for WebRTC video + DataChannel open
  await guestPage.waitForFunction(() => {
    const s = window.isaacCoopGuest && window.isaacCoopGuest.state();
    return !!(s && s.connected && s.dcOpen && s.videoWidth === 960 && s.videoHeight === 540);
  }, { timeout: 15000 });

  const gState = await guestPage.evaluate(() => window.isaacCoopGuest.state());
  check(gState.connected && gState.dcOpen, 'WebRTC peer connection & DataChannel established', `slot=${gState.slot}`);
  check(gState.videoWidth === 960 && gState.videoHeight === 540, 'remote canvas stream received on guest <video>', `${gState.videoWidth}x${gState.videoHeight}`);

  const skippedWasm = !guestPaths.some((p) => p.endsWith('boot.wasm') || p.endsWith('dist.json') || p.endsWith('boot_web.mjs'));
  check(skippedWasm, 'guest mode skipped Wasm/dist downloads completely', `requests=${guestPaths.join(',')}`);

  // Wait for at least one ping/pong RTT sample
  await guestPage.waitForFunction(() => {
    const s = window.isaacCoopGuest && window.isaacCoopGuest.state();
    return !!(s && typeof s.rttMs === 'number');
  }, { timeout: 5000 });
  const rtt = await guestPage.evaluate(() => window.isaacCoopGuest.state().rttMs);
  check(typeof rtt === 'number' && rtt >= 0 && rtt < 500, 'live RTT ping/pong measured', `${rtt.toFixed(1)} ms`);

  // Guest presses keyboard keys (Enter -> START, KeyD -> lx=+32767, ArrowUp -> ry=+32767)
  await guestPage.keyboard.down('Enter');
  await guestPage.keyboard.down('KeyD');
  await guestPage.keyboard.down('ArrowUp');
  await hostPage.waitForFunction(() => {
    const st = window.isaacVirtualPads && window.isaacVirtualPads.stateFor(0, 0);
    return !!(st && (st.buttons & 0x0010) && st.lx === 32767 && st.ry === 32767);
  }, { timeout: 5000 });
  const padDown = await hostPage.evaluate(() => window.isaacVirtualPads.stateFor(0, 0));
  check((padDown.buttons & 0x0010) !== 0 && padDown.lx === 32767 && padDown.ry === 32767, 'guest keyboard input reached host XInput slot 0', JSON.stringify(padDown));

  await guestPage.keyboard.up('Enter');
  await guestPage.keyboard.up('KeyD');
  await guestPage.keyboard.up('ArrowUp');
  await hostPage.waitForFunction(() => {
    const st = window.isaacVirtualPads && window.isaacVirtualPads.stateFor(0, 0);
    return !!(st && st.buttons === 0 && st.lx === 0 && st.ry === 0);
  }, { timeout: 5000 });
  check(true, 'guest key release cleared host XInput slot 0');

  // Host forwards rumble to guest
  const peerId = await hostPage.evaluate(() => window.isaacVirtualPads.peers()[0]);
  await hostPage.evaluate((id) => window.isaacCoopHost.forwardRumble(id, 45000, 22000), peerId);
  await guestPage.waitForFunction(() => {
    const s = window.isaacCoopGuest && window.isaacCoopGuest.state();
    return !!(s && s.lastRumble && s.lastRumble.left === 45000 && s.lastRumble.right === 22000);
  }, { timeout: 5000 });
  check(true, 'host rumble forwarded to guest over DataChannel');

  // Host kicks guest -> host frees slot, guest sees kicked card
  await hostPage.evaluate((id) => window.isaacCoopHost.kick(id), peerId);
  await guestPage.waitForFunction(() => {
    const el = document.getElementById('coop-gs-title');
    return !!(el && /Removed|Disconnected/i.test(el.textContent));
  }, { timeout: 5000 });
  const remaining = await hostPage.evaluate(() => window.isaacVirtualPads.count());
  check(remaining === 0, 'host kick removed virtual pad and notified guest', `remaining=${remaining}`);
  check(errors.length === 0, 'zero uncaught page errors', errors.join('; '));

  await hostCtx.close();
  await guestCtx.close();
} finally {
  await browser.close();
  await sig.shutdown();
  await new Promise((r) => web.server.close(r));
}

process.exit(failed ? 1 : 0);
