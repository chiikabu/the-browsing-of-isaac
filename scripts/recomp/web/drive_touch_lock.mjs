// drive_touch_lock.mjs -- headless Playwright verification for:
//   - Issue #29: Locked vs floating touch joysticks (landscape + portrait + reload persistence)
//   - Issue #55: Adaptive touch joysticks (snap to initial touch, locked drag with zero drift, reset on lift, reload + URL persistence)
//   - Perf fix: Desktop touch_controls idle-rAF check (0 ticks when touch disabled)
//   - Issue #31: Clear saved run IndexedDB recovery (deletes gamestate*/rerunstate*, keeps persistentgamedata*)
//
//   node scripts/recomp/web/drive_touch_lock.mjs
import { createRequire } from 'node:module';
import http from 'node:http';
import { readFileSync, existsSync } from 'node:fs';
import { join, dirname, extname } from 'node:path';
import { fileURLToPath } from 'node:url';

const HERE = dirname(fileURLToPath(import.meta.url));
const require = createRequire(join(HERE, '..', '..', '..', 'package.json'));
const { chromium } = require('playwright');

const MIME = {
  '.html': 'text/html; charset=utf-8',
  '.mjs': 'text/javascript; charset=utf-8',
  '.js': 'text/javascript; charset=utf-8',
  '.css': 'text/css; charset=utf-8',
};

const HARNESS_HTML = `<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1, viewport-fit=cover">
<title>Touch Lock Harness</title>
<style>
  html, body { height: 100%; margin: 0; background: #000; overflow: hidden; }
  [hidden] { display: none !important; }
  main { position: fixed; inset: 0; display: flex; align-items: center; justify-content: center; background: #000; }
  #stage { position: relative; width: min(100vw, calc(100vh * 16 / 9)); aspect-ratio: 16 / 9; background: #111; }
  #canvas { display: block; width: 100%; height: 100%; }
  .touch-hud { position: absolute; inset: 0; width: 100%; height: 100%; pointer-events: none; }
  .touch-bar { position: fixed; pointer-events: none; }
  #touch-controls { position: fixed; inset: 0; z-index: 5; touch-action: none; }
  .touch-stick { position: absolute; left: 0; top: 0; width: 0; height: 0; pointer-events: none; opacity: 0; }
  .touch-stick.is-shown { opacity: .55; }
  .touch-stick.is-held { opacity: 1; }
  .touch-stick-base { position: absolute; left: -52px; top: -52px; width: 104px; height: 104px; border: 2px solid rgba(255,255,255,.22); border-radius: 50%; }
  .touch-stick-knob { position: absolute; left: 0; top: 0; width: 44px; height: 44px; border-radius: 50%; background: rgba(255,255,255,.26); transform: translate(-50%,-50%); }
  #touch-controls.is-locked .touch-stick-base, #touch-controls.is-adaptive .touch-stick-base { border-color: rgba(255,255,255,.3); }
  #touch-controls.is-locked .touch-stick-base::after, #touch-controls.is-adaptive .touch-stick-base::after { content: ""; position: absolute; left: 50%; top: 50%; width: 8px; height: 8px; margin: -4px 0 0 -4px; border-radius: 50%; background: rgba(255,255,255,.28); }
  @media (orientation: portrait) {
    html.isaac-touch-ready main { align-items: flex-start; padding-top: 4dvh; }
  }
</style>
</head>
<body>
<main><div id="stage"><canvas id="canvas" width="960" height="540"></canvas></div></main>
<script type="module">
  import { createTouchControls, LOCK_STICKS_KEY } from './touch_controls.mjs';
  import { isRunSaveKey } from './menu_overlay.mjs';

  window.__rafCount = 0;
  const origRaf = window.requestAnimationFrame.bind(window);
  window.requestAnimationFrame = (fn) => { window.__rafCount += 1; return origRaf(fn); };

  const heldKeys = new Set();
  // Spy on requestFullscreen so we verify PR #30 release timing, retry, keyboard preservation,
  // and PWA display-mode skip without entering OS fullscreen mid-test.
  window.__fsCalls = 0;
  window.__fsRejectNext = false;
  window.__pwaFullscreen = false;
  const origMatchMedia = window.matchMedia.bind(window);
  window.matchMedia = (q) => (q === '(display-mode: fullscreen)' ? { matches: window.__pwaFullscreen, addEventListener() {}, removeEventListener() {} } : origMatchMedia(q));
  document.querySelector('main').requestFullscreen = (opts) => {
    window.__fsCalls += 1;
    window.__fsLastOpts = opts;
    if (window.__fsRejectNext) { window.__fsRejectNext = false; return Promise.reject(new Error('not allowed')); }
    return Promise.resolve();
  };
  let menuTapMode = false;
  window.__setMenuTapResult = (r) => { menuTapMode = r; };
  const state = { ready: true, running: true, transit: false, cinematic: false, cutscene: false, paused: false, menu: -1, twins: false, better: false, frame: 1, blocked: false };
  const tc = createTouchControls({
    readState: () => ({ ...state, frame: ++state.frame }),
    emit: (key, down) => { if (down) heldKeys.add(key); else heldKeys.delete(key); },
    onMenuTap: () => menuTapMode,
    assetsUrl: './nonexistent-for-harness',
  });
  window.__tc = tc;
  window.__heldKeys = () => [...heldKeys].sort();
  window.__LOCK_KEY = LOCK_STICKS_KEY;
  window.__setRunning = (running, paused = false) => { state.running = running; state.paused = paused; };
  window.__dispatchPtr = (type, pointerId, x, y, pointerType = 'touch') => {
    const target = document.getElementById('touch-controls');
    const ev = new PointerEvent(type, { pointerId, clientX: x, clientY: y, button: 0, buttons: type === 'pointerup' ? 0 : 1, pointerType, bubbles: true, cancelable: true });
    target.dispatchEvent(ev);
  };
  window.__testClearRunIdb = async () => {
    const DB = 'isaac-saves', ST = 'files';
    const open = () => new Promise((res, rej) => {
      const r = indexedDB.open(DB, 1);
      r.onupgradeneeded = () => { if (!r.result.objectStoreNames.contains(ST)) r.result.createObjectStore(ST); };
      r.onsuccess = () => res(r.result);
      r.onerror = () => rej(r.error);
    });
    const db = await open();
    const base = 'c:/isaac/documents/my games/binding of isaac repentance+/';
    const sample = [
      [base + 'persistentgamedata1.dat', new Uint8Array([1, 2, 3])],
      [base + 'save_backups/20260101.rep+persistentgamedata1.dat', new Uint8Array([4, 5])],
      [base + 'options.ini', new Uint8Array([6, 7])],
      [base + 'gamestate1.dat', new Uint8Array([8, 9])],
      [base + 'rep+rerunstate1.dat', new Uint8Array([10, 11])],
    ];
    await new Promise((res, rej) => {
      const tx = db.transaction(ST, 'readwrite'), st = tx.objectStore(ST);
      st.clear();
      for (const [k, b] of sample) st.put({ src: '', bytes: b }, k);
      tx.oncomplete = res; tx.onerror = () => rej(tx.error);
    });
    const all = await new Promise((res, rej) => {
      const out = [], r = db.transaction(ST, 'readonly').objectStore(ST).openCursor();
      r.onsuccess = () => { const c = r.result; if (!c) return res(out); out.push({ key: String(c.key), src: c.value.src || '' }); c.continue(); };
      r.onerror = () => rej(r.error);
    });
    const victims = all.filter((it) => isRunSaveKey(it.key, it.src));
    await new Promise((res, rej) => {
      const tx = db.transaction(ST, 'readwrite'), st = tx.objectStore(ST);
      for (const it of victims) st.delete(it.key);
      tx.oncomplete = res; tx.onerror = () => rej(tx.error);
    });
    const kept = await new Promise((res, rej) => {
      const out = [], r = db.transaction(ST, 'readonly').objectStore(ST).openCursor();
      r.onsuccess = () => { const c = r.result; if (!c) return res(out); out.push(String(c.key).slice(base.length)); c.continue(); };
      r.onerror = () => rej(r.error);
    });
    db.close();
    return { deleted: victims.length, kept: kept.sort() };
  };
</script>
</body>
</html>`;

function startServer() {
  const server = http.createServer((req, res) => {
    const u = new URL(req.url, 'http://127.0.0.1');
    if (u.pathname === '/harness.html') {
      res.writeHead(200, { 'Content-Type': MIME['.html'] });
      res.end(HARNESS_HTML);
      return;
    }
    const rel = u.pathname.replace(/^\/+/, '');
    const full = join(HERE, rel);
    if (rel.includes('..') || !existsSync(full)) { res.writeHead(404); res.end(); return; }
    res.writeHead(200, { 'Content-Type': MIME[extname(full)] || 'application/octet-stream' });
    res.end(readFileSync(full));
  });
  return new Promise((resolve) => server.listen(0, '127.0.0.1', () => resolve({ server, port: server.address().port })));
}

let failed = 0;
function check(ok, label, detail = '') {
  console.log(`${ok ? '[PASS]' : '[FAIL]'} ${label}${detail ? ` (${detail})` : ''}`);
  if (!ok) failed += 1;
}

const srv = await startServer();
const baseUrl = `http://127.0.0.1:${srv.port}`;
const browser = await chromium.launch({ headless: true });

try {
  // 1. Desktop idle-rAF verification
  const deskCtx = await browser.newContext({ viewport: { width: 1280, height: 720 }, hasTouch: false });
  const deskPage = await deskCtx.newPage();
  await deskPage.goto(`${baseUrl}/harness.html`, { waitUntil: 'load' });
  await deskPage.waitForTimeout(250);
  const deskInfo = await deskPage.evaluate(() => ({ enabled: window.__tc.isEnabled(), rafs: window.__rafCount }));
  check(deskInfo.enabled === false && deskInfo.rafs === 0, 'desktop touch_controls stays idle with 0 rAFs', JSON.stringify(deskInfo));

  // Issue #31 IndexedDB safeguard verification
  const idbRes = await deskPage.evaluate(() => window.__testClearRunIdb());
  check(
    idbRes.deleted === 2 && JSON.stringify(idbRes.kept) === JSON.stringify(['options.ini', 'persistentgamedata1.dat', 'save_backups/20260101.rep+persistentgamedata1.dat']),
    'issue #31 clear-run removes only gamestate*/rerunstate* and preserves persistent saves',
    JSON.stringify(idbRes),
  );
  await deskCtx.close();

  // 2. Landscape phone (844x390): floating vs locked + reload persistence + dual stick + no cross-steal
  const mobCtx = await browser.newContext({ viewport: { width: 844, height: 390 }, hasTouch: true, isMobile: true });
  const page = await mobCtx.newPage();
  await page.goto(`${baseUrl}/harness.html?touch=1`, { waitUntil: 'load' });
  await page.waitForTimeout(100);

  // Floating mode drag pulls base
  await page.evaluate(() => {
    window.__dispatchPtr('pointerdown', 1, 120, 260);
    window.__dispatchPtr('pointermove', 1, 280, 260);
  });
  const floatMove = await page.evaluate(() => ({ st: window.__tc.stickState(), keys: window.__heldKeys() }));
  check(floatMove.st.locked === false && floatMove.st.move.bx > 200 && floatMove.keys.includes('d'),
    'floating mode follows thumb past rim and moves right', `bx=${Math.round(floatMove.st.move.bx)} keys=${floatMove.keys}`);
  await page.evaluate(() => window.__dispatchPtr('pointerup', 1, 280, 260));
  const floatRest = await page.evaluate(() => window.__tc.stickState());
  check(floatRest.move.shown === false, 'floating landscape stick fades on lift');

  // Toggle locked ON, verify localStorage persistence across reload
  await page.evaluate(() => window.__tc.setSticksLocked(true));
  const stored = await page.evaluate(() => localStorage.getItem(window.__LOCK_KEY));
  check(stored === '1', 'locked joystick preference persisted in localStorage', `value=${stored}`);

  await page.reload({ waitUntil: 'load' });
  await page.waitForTimeout(100);
  const afterReload = await page.evaluate(() => window.__tc.stickState());
  check(afterReload.locked === true && afterReload.move.shown === true && afterReload.fire.shown === true,
    'locked mode persists across reload and shows fixed sticks in landscape', JSON.stringify({ move: afterReload.move.home, fire: afterReload.fire.home }));

  // Drag far past rim right, then left: base MUST stay pinned at home
  const home = afterReload.move.home;
  await page.evaluate(({ hx, hy }) => {
    window.__dispatchPtr('pointerdown', 10, hx, hy);
    window.__dispatchPtr('pointermove', 10, hx + 260, hy);
  }, { hx: home.x, hy: home.y });
  const lockRight = await page.evaluate(() => ({ st: window.__tc.stickState(), keys: window.__heldKeys() }));
  const driftRight = Math.hypot(lockRight.st.move.bx - home.x, lockRight.st.move.by - home.y);
  check(driftRight < 0.5 && lockRight.keys.includes('d'), 'locked move stick has zero base drift dragging right', `drift=${driftRight.toFixed(2)} keys=${lockRight.keys}`);

  // Second touch on left half must NOT steal right fire stick
  await page.evaluate(({ hx, hy }) => window.__dispatchPtr('pointerdown', 11, hx + 20, hy - 30), { hx: home.x, hy: home.y });
  const noSteal = await page.evaluate(() => window.__tc.stickState());
  check(noSteal.fire.held === false, 'second left-half touch does not steal locked fire stick');

  // Reverse thumb left of fixed base + simultaneously aim fire stick up
  const fHome = afterReload.fire.home;
  await page.evaluate(({ hx, hy, fx, fy }) => {
    window.__dispatchPtr('pointermove', 10, 10, hy);
    window.__dispatchPtr('pointerdown', 12, fx, fy);
    window.__dispatchPtr('pointermove', 12, fx, fy - 180);
  }, { hx: home.x, hy: home.y, fx: fHome.x, fy: fHome.y });
  const dual = await page.evaluate(() => ({ st: window.__tc.stickState(), keys: window.__heldKeys() }));
  const driftLeft = Math.hypot(dual.st.move.bx - home.x, dual.st.move.by - home.y);
  const driftFire = Math.hypot(dual.st.fire.bx - fHome.x, dual.st.fire.by - fHome.y);
  check(driftLeft < 0.5 && driftFire < 0.5 && dual.keys.includes('a') && dual.keys.includes('up'),
    'dual locked sticks reverse move left and fire up with zero base drift', `keys=${dual.keys}`);
  await page.evaluate(({ hy, fx, fy }) => {
    window.__dispatchPtr('pointerup', 10, 10, hy);
    window.__dispatchPtr('pointerup', 12, fx, fy - 180);
  }, { hy: home.y, fx: fHome.x, fy: fHome.y });

  // 3. Issue #55: Adaptive mode (landscape Fold 5-style viewport + reload persistence + immediate reset/respawn + portrait)
  await page.setViewportSize({ width: 1088, height: 906 });
  await page.waitForTimeout(100);
  const cycled = await page.evaluate(() => window.__tc.cycleStickMode());
  const adaptiveStored = await page.evaluate(() => localStorage.getItem(window.__LOCK_KEY));
  check(cycled === 'adaptive' && adaptiveStored === 'adaptive',
    'issue #55 cycleStickMode switches locked -> adaptive and persists in localStorage',
    `mode=${cycled} stored=${adaptiveStored}`);

  await page.reload({ waitUntil: 'load' });
  await page.waitForTimeout(100);
  const adaptReload = await page.evaluate(() => ({
    st: window.__tc.stickState(),
    cls: document.getElementById('touch-controls').className,
    dm: document.getElementById('touch-controls').dataset.stickMode,
  }));
  check(adaptReload.st.stickMode === 'adaptive' && adaptReload.st.adaptive === true && adaptReload.st.locked === false
    && adaptReload.st.move.shown === false && adaptReload.st.fire.shown === false && adaptReload.dm === 'adaptive' && adaptReload.cls.includes('is-adaptive'),
    'issue #55 adaptive mode persists across reload and stays hidden until touched in landscape',
    JSON.stringify({ dm: adaptReload.dm, cls: adaptReload.cls, shown: [adaptReload.st.move.shown, adaptReload.st.fire.shown] }));

  // Touch near left edge (x=30, y=760): snaps to exact coordinate with zero initial movement, zero drift dragging far right, no accidental reversal on partial pullback, clean reversal crossing anchor
  await page.evaluate(() => window.__dispatchPtr('pointerdown', 40, 30, 760));
  const adaptDown = await page.evaluate(() => ({ st: window.__tc.stickState(), keys: window.__heldKeys() }));
  check(adaptDown.st.move.bx === 30 && adaptDown.st.move.by === 760 && adaptDown.st.move.shown === true && adaptDown.keys.length === 0,
    'issue #55 adaptive initial touch snaps to exact coordinate with zero drift or unintended movement',
    JSON.stringify({ bx: adaptDown.st.move.bx, by: adaptDown.st.move.by, keys: adaptDown.keys }));

  await page.evaluate(() => {
    window.__dispatchPtr('pointermove', 40, 380, 760);
    window.__dispatchPtr('pointerdown', 41, 140, 700); // second left-half touch must NOT steal fire stick
  });
  const adaptFar = await page.evaluate(() => ({ st: window.__tc.stickState(), keys: window.__heldKeys() }));
  check(adaptFar.st.move.bx === 30 && adaptFar.st.move.by === 760 && adaptFar.st.fire.held === false && adaptFar.keys.includes('d'),
    'issue #55 adaptive drag stays anchored with zero drift and never steals opposite stick',
    JSON.stringify({ bx: adaptFar.st.move.bx, by: adaptFar.st.move.by, fireHeld: adaptFar.st.fire.held, keys: adaptFar.keys }));

  // Pull back partially (still right of anchor 30 at x=120): must stay moving right (no chasing reversal)
  await page.evaluate(() => window.__dispatchPtr('pointermove', 40, 120, 760));
  const adaptPullback = await page.evaluate(() => ({ st: window.__tc.stickState(), keys: window.__heldKeys() }));
  check(adaptPullback.st.move.bx === 30 && adaptPullback.keys.includes('d') && !adaptPullback.keys.includes('a'),
    'issue #55 adaptive partial pullback keeps direction without accidental reversal',
    JSON.stringify({ bx: adaptPullback.st.move.bx, keys: adaptPullback.keys }));

  // Cross anchor to x=8 + simultaneously use adaptive fire stick at (820, 680) dragged up
  await page.evaluate(() => {
    window.__dispatchPtr('pointermove', 40, 8, 760);
    window.__dispatchPtr('pointerdown', 42, 820, 680);
    window.__dispatchPtr('pointermove', 42, 820, 420);
  });
  const adaptDual = await page.evaluate(() => ({ st: window.__tc.stickState(), keys: window.__heldKeys() }));
  check(adaptDual.st.move.bx === 30 && adaptDual.st.fire.bx === 820 && adaptDual.st.fire.by === 680
    && adaptDual.keys.includes('a') && adaptDual.keys.includes('up'),
    'issue #55 dual adaptive sticks anchor independently and reverse cleanly across anchor',
    JSON.stringify({ move: [adaptDual.st.move.bx, adaptDual.st.move.by], fire: [adaptDual.st.fire.bx, adaptDual.st.fire.by], keys: adaptDual.keys }));

  // Lift both -> fades out and resets; immediate new fire touch within old reland radius spawns at NEW exact touch point
  await page.evaluate(() => {
    window.__dispatchPtr('pointerup', 40, 8, 760);
    window.__dispatchPtr('pointerup', 42, 820, 420);
  });
  const adaptReset = await page.evaluate(() => ({ st: window.__tc.stickState(), keys: window.__heldKeys() }));
  check(adaptReset.st.move.shown === false && adaptReset.st.fire.shown === false && adaptReset.keys.length === 0,
    'issue #55 lifting adaptive sticks fades and resets keys');

  await page.evaluate(() => window.__dispatchPtr('pointerdown', 43, 852, 695));
  const adaptRespawn = await page.evaluate(() => ({ st: window.__tc.stickState(), keys: window.__heldKeys() }));
  check(adaptRespawn.st.fire.bx === 852 && adaptRespawn.st.fire.by === 695 && adaptRespawn.keys.length === 0,
    'issue #55 next tap immediately spawns adaptive stick at new comfortable position',
    JSON.stringify({ fire: [adaptRespawn.st.fire.bx, adaptRespawn.st.fire.by], keys: adaptRespawn.keys }));
  await page.evaluate(() => window.__dispatchPtr('pointerup', 43, 852, 695));

  // Portrait adaptive (390x844): snaps to exact deck touch, zero drift, resets to deck home on lift
  await page.setViewportSize({ width: 390, height: 844 });
  await page.waitForTimeout(100);
  await page.evaluate(() => {
    window.__dispatchPtr('pointerdown', 44, 92, 650);
    window.__dispatchPtr('pointermove', 44, 340, 790);
  });
  const adaptPort = await page.evaluate(() => ({ st: window.__tc.stickState(), keys: window.__heldKeys() }));
  check(adaptPort.st.move.bx === 92 && adaptPort.st.move.by === 650 && adaptPort.keys.includes('d') && adaptPort.keys.includes('s'),
    'issue #55 portrait adaptive stick snaps to exact deck touch with zero drift',
    JSON.stringify({ bx: adaptPort.st.move.bx, by: adaptPort.st.move.by, keys: adaptPort.keys }));
  await page.evaluate(() => window.__dispatchPtr('pointerup', 44, 340, 790));

  // URL override ?stickmode=adaptive works even when localStorage holds locked ('1')
  await page.evaluate(() => window.__tc.setSticksLocked(true));
  await page.goto(`${baseUrl}/harness.html?touch=1&stickmode=adaptive`, { waitUntil: 'load' });
  await page.waitForTimeout(100);
  const urlOverride = await page.evaluate(() => window.__tc.getStickMode());
  check(urlOverride === 'adaptive', 'issue #55 ?stickmode=adaptive overrides stored locked preference', `mode=${urlOverride}`);

  // Restore locked mode for section 3b portrait locked test
  await page.goto(`${baseUrl}/harness.html?touch=1`, { waitUntil: 'load' });
  await page.waitForTimeout(100);

  // 3b. Portrait phone (390x844) locked mode
  await page.setViewportSize({ width: 390, height: 844 });
  await page.waitForTimeout(100);
  const port = await page.evaluate(() => window.__tc.stickState());
  await page.evaluate(({ hx, hy }) => {
    window.__dispatchPtr('pointerdown', 20, hx, hy);
    window.__dispatchPtr('pointermove', 20, 380, hy + 150);
  }, { hx: port.move.home.x, hy: port.move.home.y });
  const portDrag = await page.evaluate(() => ({ st: window.__tc.stickState(), keys: window.__heldKeys() }));
  const portDrift = Math.hypot(portDrag.st.move.bx - port.move.home.x, portDrag.st.move.by - port.move.home.y);
  check(portDrift < 0.5 && portDrag.keys.includes('d') && portDrag.keys.includes('s'),
    'portrait locked stick stays pinned with zero base drift on diagonal drag', `drift=${portDrift.toFixed(2)} keys=${portDrag.keys}`);
  await page.evaluate(({ hy }) => window.__dispatchPtr('pointerup', 20, 380, hy + 150), { hy: port.move.home.y });

  // 4. PR #30 Android touch fullscreen: release timing, retry after rejection, soft-keyboard preservation, PWA display-mode skip
  const fsCheck = await page.evaluate(async () => {
    window.__setRunning(false, false);
    window.__setMenuTapResult(false);
    await new Promise((r) => setTimeout(r, 40));
    window.__fsCalls = 0;
    window.__fsRejectNext = true;
    // Pointer down must NOT request fullscreen yet
    window.__dispatchPtr('pointerdown', 30, 180, 120);
    const afterDown = window.__fsCalls;
    // Pointer up requests fullscreen (and rejects once)
    window.__dispatchPtr('pointerup', 30, 180, 120);
    const afterFirstUp = window.__fsCalls;
    await new Promise((r) => setTimeout(r, 20));
    // Next tap must retry after rejection
    window.__dispatchPtr('pointerdown', 31, 180, 120);
    window.__dispatchPtr('pointerup', 31, 180, 120);
    const afterRetryUp = window.__fsCalls;
    await new Promise((r) => setTimeout(r, 20));
    // Menu tap returning 'keyboard' focuses .touch-keys and must NOT steal gesture with fullscreen
    window.__setMenuTapResult('keyboard');
    window.__dispatchPtr('pointerdown', 32, 180, 120);
    window.__dispatchPtr('pointerup', 32, 180, 120);
    const afterKeyboardUp = window.__fsCalls;
    const focusedKeys = document.activeElement && document.activeElement.classList.contains('touch-keys');
    if (document.activeElement) document.activeElement.blur();
    // Already-fullscreen PWA skips requestFullscreen
    window.__setMenuTapResult(false);
    window.__pwaFullscreen = true;
    window.__dispatchPtr('pointerdown', 33, 180, 120);
    window.__dispatchPtr('pointerup', 33, 180, 120);
    const afterPwaUp = window.__fsCalls;
    return { afterDown, afterFirstUp, afterRetryUp, afterKeyboardUp, focusedKeys, afterPwaUp };
  });
  check(fsCheck.afterDown === 0 && fsCheck.afterFirstUp === 1, 'PR #30 requests fullscreen on pointer release, not pointerdown', JSON.stringify(fsCheck));
  check(fsCheck.afterRetryUp === 2, 'PR #30 retries fullscreen on next touch after rejection', JSON.stringify(fsCheck));
  check(fsCheck.focusedKeys && fsCheck.afterKeyboardUp === 2, 'PR #30 preserves soft-keyboard focus on menu keyboard tap', JSON.stringify(fsCheck));
  check(fsCheck.afterPwaUp === 2, 'PR #30 skips requestFullscreen when display-mode: fullscreen is active', JSON.stringify(fsCheck));

  await mobCtx.close();
} finally {
  await browser.close();
  await new Promise((r) => srv.server.close(r));
}

process.exit(failed ? 1 : 0);
