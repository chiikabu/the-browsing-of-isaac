// Issue #48: Self-updating Service Worker for offline fresh navigation,
// payload caching (whole 200 + 206 slicing + ?w= slices + release pruning),
// registration guard in play.mjs, offline mod-updater short-circuit,
// portable.py Option A sw.js emission, and real Playwright offline fresh-tab verification.
import test from 'node:test';
import assert from 'node:assert/strict';
import { spawnSync } from 'node:child_process';
import { existsSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { createServer } from 'node:http';
import { tmpdir } from 'node:os';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { Script } from 'node:vm';
import { gzipSync } from 'node:zlib';
import { chromium } from 'playwright';
import { createModUpdater } from '../scripts/recomp/web/mods.mjs';

const root = join(dirname(fileURLToPath(import.meta.url)), '..');
const swSourcePath = join(root, 'scripts', 'recomp', 'web', 'sw.js');
const rootSwPath = join(root, 'sw.js');
const swSource = readFileSync(swSourcePath, 'utf8');
const playSource = readFileSync(join(root, 'scripts', 'recomp', 'web', 'play.mjs'), 'utf8');

function findPython() {
  for (const cmd of process.platform === 'win32' ? ['python', 'py'] : ['python3', 'python']) {
    const r = spawnSync(cmd, ['--version'], { encoding: 'utf8' });
    if (!r.error && r.status === 0 && /Python 3\./.test(r.stdout + r.stderr)) return cmd;
  }
  return null;
}
const python = findPython();

// ---- Realistic ServiceWorkerGlobalScope harness for unit testing sw.js ----
function createMockCaches(initial = {}) {
  const stores = new Map();
  const makeStore = (name) => {
    if (!stores.has(name)) stores.set(name, new Map());
    const map = stores.get(name);
    const keyOf = (reqOrUrl) => (typeof reqOrUrl === 'string' ? reqOrUrl : reqOrUrl.url);
    return {
      async match(reqOrUrl) {
        const entry = map.get(keyOf(reqOrUrl));
        if (!entry) return undefined;
        return new Response(entry.body.slice(), {
          status: entry.status,
          statusText: entry.statusText,
          headers: new Headers(entry.headers),
        });
      },
      async put(reqOrUrl, resp) {
        // Mirror the Cache Storage spec: putting a 206 Partial Content MUST throw TypeError!
        if (resp.status === 206) {
          throw new TypeError('Partial response (status code 206) is unsupported');
        }
        const body = new Uint8Array(await resp.arrayBuffer());
        map.set(keyOf(reqOrUrl), {
          status: resp.status,
          statusText: resp.statusText,
          headers: [...resp.headers.entries()],
          body,
        });
      },
      async delete(reqOrUrl) {
        return map.delete(keyOf(reqOrUrl));
      },
      async keys() {
        return [...map.keys()].map((url) => new Request(url));
      },
    };
  };
  for (const [cacheName, entries] of Object.entries(initial)) {
    const map = new Map();
    for (const [k, v] of Object.entries(entries)) {
      const body = typeof v === 'string' ? new TextEncoder().encode(v) : new Uint8Array(v.body || v);
      map.set(k, {
        status: v.status || 200,
        statusText: v.statusText || 'OK',
        headers: v.headers || [['content-type', 'application/octet-stream']],
        body,
      });
    }
    stores.set(cacheName, map);
  }
  return {
    stores,
    async open(name) { return makeStore(name); },
    async keys() { return [...stores.keys()]; },
    async delete(name) { return stores.delete(name); },
  };
}

function createSwHarness({
  scope = 'https://tboi.online/',
  fetchImpl,
  initialCaches = {},
  windowClients = [],
} = {}) {
  const listeners = new Map();
  const caches = createMockCaches(initialCaches);
  let skippedWaiting = 0;
  let claimed = 0;

  const selfObj = {
    location: new URL('sw.js', scope),
    registration: { scope },
    clients: {
      async claim() { claimed += 1; },
      async matchAll() { return windowClients.slice(); },
    },
    async skipWaiting() { skippedWaiting += 1; },
    addEventListener(type, fn) {
      if (!listeners.has(type)) listeners.set(type, []);
      listeners.get(type).push(fn);
    },
  };

  const sandbox = {
    self: selfObj,
    caches,
    fetch: fetchImpl || (async () => { throw new TypeError('Failed to fetch'); }),
    URL,
    URLSearchParams,
    Headers,
    Request,
    Response,
    AbortController,
    TextEncoder,
    TextDecoder,
    setTimeout,
    clearTimeout,
    console,
  };
  new Script(swSource, { filename: 'sw.js' }).runInNewContext(sandbox);

  async function dispatchLifecycle(type) {
    const waits = [];
    for (const fn of listeners.get(type) || []) {
      fn({ waitUntil: (p) => waits.push(Promise.resolve(p)) });
    }
    await Promise.all(waits);
  }

  async function dispatchFetch(url, { method = 'GET', mode = 'cors', headers = {} } = {}) {
    const req = {
      url,
      method,
      mode,
      headers: new Headers(headers),
    };
    let responded = false;
    let responsePromise = null;
    const waits = [];
    for (const fn of listeners.get('fetch') || []) {
      fn({
        request: req,
        respondWith(p) {
          responded = true;
          responsePromise = Promise.resolve(p);
        },
        waitUntil(p) {
          waits.push(Promise.resolve(p));
        },
      });
    }
    const response = responded ? await responsePromise : null;
    await Promise.all(waits);
    return { responded, response };
  }

  async function dispatchMessage(data) {
    const waits = [];
    for (const fn of listeners.get('message') || []) {
      fn({ data, waitUntil: (p) => waits.push(Promise.resolve(p)) });
    }
    await Promise.all(waits);
  }

  return {
    caches,
    dispatchLifecycle,
    dispatchFetch,
    dispatchMessage,
    get skippedWaiting() { return skippedWaiting; },
    get claimed() { return claimed; },
  };
}

function makeFakeRedirectedResponse(body, { url, status = 200, headers = {} } = {}) {
  const res = new Response(body, { status, headers });
  Object.defineProperty(res, 'redirected', { value: true });
  if (url) Object.defineProperty(res, 'url', { value: url });
  return res;
}

// ---- 1. File integrity & classic SW syntax ----
test('Issue #48: scripts/recomp/web/sw.js and root sw.js are identical classic SW scripts', () => {
  assert.equal(existsSync(rootSwPath), true, 'root sw.js exists for GitHub Pages');
  assert.equal(readFileSync(rootSwPath, 'utf8'), swSource, 'root sw.js stays byte-identical to scripts/recomp/web/sw.js');
  assert.doesNotMatch(swSource, /^\s*export\b/m, 'classic SW must not contain ES module export statements');
  assert.doesNotMatch(swSource, /^\s*import\b/m, 'classic SW must not contain ES module import statements');
  new Script(swSource, { filename: 'sw.js' });
});

// ---- 2. Lifecycle & cache ownership ----
test('Issue #48: install precaches shell + manifest + icons and skipWaits; activate claims and prunes only obsolete SW caches', async () => {
  const manifest = JSON.stringify({
    id: './',
    start_url: './',
    scope: './',
    icons: [{ src: './apple-touch-icon.png', sizes: '180x180', type: 'image/png' }],
  });
  const network = new Map([
    ['https://tboi.online/', new Response('<!doctype html><title>v1</title>', { status: 200, headers: { 'content-type': 'text/html' } })],
    ['https://tboi.online/embed.html', new Response('<!doctype html><title>embed-v1</title>', { status: 200, headers: { 'content-type': 'text/html' } })],
    ['https://tboi.online/manifest.webmanifest', new Response(manifest, { status: 200, headers: { 'content-type': 'application/manifest+json' } })],
    ['https://tboi.online/apple-touch-icon.png', new Response(new Uint8Array([1, 2, 3, 4]), { status: 200, headers: { 'content-type': 'image/png' } })],
  ]);

  const sw = createSwHarness({
    scope: 'https://tboi.online/',
    windowClients: [{ url: 'https://tboi.online/embed.html?stats=1#top' }],
    initialCaches: {
      'isaac-shell-v0': { 'https://tboi.online/': 'old-shell' },
      'isaac-payload-v0': { 'https://tboi.online/payload/old/a0.bin': 'old-payload' },
      'isaac-modpacks-v1': { 'https://modpacks.isaac.invalid/abc.bin': 'keep-modpack' },
      'isaac-win-/payload/isaac-b/c': { 'https://tboi.online/w': 'keep-decoded-window' },
      'unrelated-app-cache': { 'https://tboi.online/x': 'keep-unrelated' },
    },
    fetchImpl: async (input) => {
      const u = typeof input === 'string' ? input : input.url;
      const r = network.get(u);
      return r ? r.clone() : new Response('not found', { status: 404 });
    },
  });

  await sw.dispatchLifecycle('install');
  assert.equal(sw.skippedWaiting, 1, 'install calls skipWaiting()');
  const shellStore = sw.caches.stores.get('isaac-shell-v1');
  assert.ok(shellStore.has('https://tboi.online/'), 'root shell precached');
  assert.ok(shellStore.has('https://tboi.online/embed.html'), 'active client embed.html precached normalized');
  assert.ok(shellStore.has('https://tboi.online/manifest.webmanifest'), 'manifest.webmanifest precached');
  assert.ok(shellStore.has('https://tboi.online/apple-touch-icon.png'), 'manifest icon precached');

  await sw.dispatchLifecycle('activate');
  assert.equal(sw.claimed, 1, 'activate calls clients.claim()');
  assert.equal(sw.caches.stores.has('isaac-shell-v0'), false, 'obsolete isaac-shell-v0 deleted');
  assert.equal(sw.caches.stores.has('isaac-payload-v0'), false, 'obsolete isaac-payload-v0 deleted');
  assert.equal(sw.caches.stores.has('isaac-modpacks-v1'), true, 'mods.mjs isaac-modpacks-v1 preserved');
  assert.equal(sw.caches.stores.has('isaac-win-/payload/isaac-b/c'), true, 'boot_web.mjs isaac-win-* preserved');
  assert.equal(sw.caches.stores.has('unrelated-app-cache'), true, 'unrelated cache preserved');
});

// ---- 3. Navigation: Network-first (3 s timeout) -> cache fallback + pathname normalization ----
test('Issue #48: navigate is network-first with 3 s timeout, pathname normalization, captive-portal guard, and offline cache fallback', async () => {
  let mode = 'v1';
  const sw = createSwHarness({
    scope: 'https://chiikabu.github.io/the-browsing-of-isaac/',
    fetchImpl: async (input, init) => {
      if (mode === 'offline') throw new TypeError('Failed to fetch');
      if (mode === 'hang') {
        return new Promise((_res, rej) => {
          init.signal.addEventListener('abort', () => rej(new DOMException('Aborted', 'AbortError')));
        });
      }
      if (mode === 'captive') {
        return makeFakeRedirectedResponse('<html>captive login</html>', {
          url: 'https://portal.hotel.invalid/login',
          headers: { 'content-type': 'text/html' },
        });
      }
      if (mode === 'same-origin-redirect') {
        return makeFakeRedirectedResponse('<!doctype html><title>redirected-v2</title>', {
          url: 'https://chiikabu.github.io/the-browsing-of-isaac/',
          headers: { 'content-type': 'text/html' },
        });
      }
      return new Response(`<!doctype html><title>${mode}</title>`, {
        status: 200,
        headers: { 'content-type': 'text/html; charset=utf-8' },
      });
    },
  });

  // Online visit with query + hash normalizes to scope root
  const r1 = await sw.dispatchFetch('https://chiikabu.github.io/the-browsing-of-isaac/?stats=1#top', { mode: 'navigate' });
  assert.equal(r1.responded, true);
  assert.equal(await r1.response.text(), '<!doctype html><title>v1</title>');

  // Offline fresh navigations to /, /index.html?autoplay=1, and bare scope path all hit normalized cache
  mode = 'offline';
  for (const url of [
    'https://chiikabu.github.io/the-browsing-of-isaac/',
    'https://chiikabu.github.io/the-browsing-of-isaac/index.html?autoplay=1',
    'https://chiikabu.github.io/the-browsing-of-isaac',
    'https://chiikabu.github.io/the-browsing-of-isaac/play.html',
  ]) {
    const ro = await sw.dispatchFetch(url, { mode: 'navigate' });
    assert.equal(ro.responded, true, `${url} handled`);
    assert.equal(ro.response.status, 200, `${url} returns 200`);
    assert.equal(await ro.response.text(), '<!doctype html><title>v1</title>', `${url} serves cached v1`);
  }

  // Cross-origin captive portal redirect never poisons cache and falls back to cached v1
  mode = 'captive';
  const rc = await sw.dispatchFetch('https://chiikabu.github.io/the-browsing-of-isaac/', { mode: 'navigate' });
  assert.equal(await rc.response.text(), '<!doctype html><title>v1</title>', 'captive portal falls back to cached shell');

  // Same-origin redirect cleans redirected flag and updates cached shell to v2
  mode = 'same-origin-redirect';
  const rr = await sw.dispatchFetch('https://chiikabu.github.io/the-browsing-of-isaac', { mode: 'navigate' });
  assert.equal(rr.response.redirected, false, 'redirected flag stripped before returning');
  assert.equal(await rr.response.text(), '<!doctype html><title>redirected-v2</title>');

  // Hanging network triggers 3 s AbortController timeout and falls back to cached v2
  mode = 'hang';
  const t0 = Date.now();
  const rh = await sw.dispatchFetch('https://chiikabu.github.io/the-browsing-of-isaac/', { mode: 'navigate' });
  const elapsed = Date.now() - t0;
  assert.ok(elapsed >= 2700 && elapsed < 5000, `3 s timeout fired cleanly (${elapsed} ms)`);
  assert.equal(await rh.response.text(), '<!doctype html><title>redirected-v2</title>', 'timeout serves updated v2 from cache');

  // Non-shell same-origin navigate is passed through untouched
  const rother = await sw.dispatchFetch('https://chiikabu.github.io/the-browsing-of-isaac/other.html', { mode: 'navigate' });
  assert.equal(rother.responded, false, 'non-shell page is not intercepted');
});

// ---- 4. Static shell: Stale-while-revalidate ----
test('Issue #48: manifest.webmanifest and icons use stale-while-revalidate', async () => {
  let ver = 1;
  let offline = false;
  const sw = createSwHarness({
    scope: 'https://tboi.online/',
    fetchImpl: async () => {
      if (offline) throw new TypeError('Failed to fetch');
      return new Response(JSON.stringify({ version: ver }), {
        status: 200,
        headers: { 'content-type': 'application/manifest+json' },
      });
    },
  });

  const a = await sw.dispatchFetch('https://tboi.online/manifest.webmanifest');
  assert.equal(a.responded, true);
  assert.deepEqual(await a.response.json(), { version: 1 });

  // Server updates to v2: SWR serves cached v1 immediately and refreshes cache in waitUntil
  ver = 2;
  const b = await sw.dispatchFetch('https://tboi.online/manifest.webmanifest');
  assert.deepEqual(await b.response.json(), { version: 1 }, 'serves cached stale entry immediately');

  // Now go offline: next fetch sees the background-refreshed v2
  offline = true;
  const c = await sw.dispatchFetch('https://tboi.online/manifest.webmanifest');
  assert.deepEqual(await c.response.json(), { version: 2 }, 'background revalidation updated cache for offline launch');
});

// ---- 5. Immutable payload chunks: whole 200, 206 slicing, ?w= slices, mirrors, pruning ----
test('Issue #48: payload cache serves whole chunks, slices exact 206 from whole chunks, caches ?w= and probe 206 as 200, canonicalizes mirrors, and prunes old releases', async () => {
  const chunkA = new Uint8Array(4096);
  const chunkB = new Uint8Array(8192);
  for (let i = 0; i < chunkA.length; i++) chunkA[i] = (i * 17 + 5) & 255;
  for (let i = 0; i < chunkB.length; i++) chunkB[i] = (i * 31 + 13) & 255;

  let offline = false;
  let netCalls = 0;
  let truncateNextRange = false;

  const sw = createSwHarness({
    scope: 'https://tboi.online/',
    fetchImpl: async (input) => {
      netCalls += 1;
      if (offline) throw new TypeError('Failed to fetch');
      const req = typeof input === 'string' ? { url: input, headers: new Headers() } : input;
      const u = new URL(req.url);
      const data = u.pathname.endsWith('a0.bin') ? chunkA : chunkB;
      const range = req.headers.get('Range');
      if (range) {
        const m = /^bytes=(\d+)-(\d+)$/.exec(range);
        const start = Number(m[1]), end = Number(m[2]);
        const slice = truncateNextRange ? data.slice(start, end) : data.slice(start, end + 1);
        truncateNextRange = false;
        return new Response(slice, {
          status: 206,
          headers: {
            'Content-Type': 'application/octet-stream',
            'Content-Range': `bytes ${start}-${end}/${data.length}`,
            'Content-Length': String(slice.length),
          },
        });
      }
      return new Response(data.slice(), {
        status: 200,
        headers: { 'Content-Type': 'application/octet-stream', 'Content-Length': String(data.length) },
      });
    },
  });

  const urlA = 'https://tboi.online/payload/isaac-native-newrel1234/c/a0.bin?v=11112222';
  const urlBOld = 'https://tboi.online/payload/isaac-native-oldrel9999/c/a0.bin?v=99998888';
  const urlB = 'https://tboi.online/payload/isaac-b-same8366/c/b0.bin?v=aaaabbbb';
  const sha40 = '7f2e4eeffffc3d344283a525bed63974ae132673';
  const urlMirrorFastly = `https://fastly.jsdelivr.net/gh/chiikabu/boi-portable@${sha40}/r40a/a0.bin?v=11112222`;
  const urlMirrorCdn = `https://cdn.jsdelivr.net/gh/chiikabu/boi-portable@${sha40}/r40a/a0.bin?v=11112222`;

  // 1) Whole Stream A chunk cached + old release cached
  const a1 = await sw.dispatchFetch(urlA);
  assert.equal(a1.response.status, 200);
  assert.deepEqual(new Uint8Array(await a1.response.arrayBuffer()), chunkA);
  await sw.dispatchFetch(urlBOld);

  // 2) Exact 206 sliced from cached whole chunk without hitting network
  const beforeSliceNet = netCalls;
  const sliced = await sw.dispatchFetch(urlA, { headers: { Range: 'bytes=100-355' } });
  assert.equal(netCalls, beforeSliceNet, '206 sliced directly from cached whole chunk');
  assert.equal(sliced.response.status, 206);
  assert.equal(sliced.response.headers.get('content-range'), `bytes 100-355/${chunkA.length}`);
  assert.equal(sliced.response.headers.get('content-length'), '256');
  assert.deepEqual(new Uint8Array(await sliced.response.arrayBuffer()), chunkA.slice(100, 356));

  // Out-of-bounds range returns 416
  const oob = await sw.dispatchFetch(urlA, { headers: { Range: 'bytes=9000-9999' } });
  assert.equal(oob.response.status, 416);

  // 3) Stream B probeRanges (no ?w=) and ?w=from-to 206 responses cached as status 200 and reconstructed as 206 offline
  const probe1 = await sw.dispatchFetch(urlB, { headers: { Range: 'bytes=0-1023' } });
  assert.equal(probe1.response.status, 206);
  assert.deepEqual(new Uint8Array(await probe1.response.arrayBuffer()), chunkB.slice(0, 1024));

  const win1 = await sw.dispatchFetch(`${urlB}&w=2048-4095`, { headers: { Range: 'bytes=2048-4095' } });
  assert.equal(win1.response.status, 206);
  assert.deepEqual(new Uint8Array(await win1.response.arrayBuffer()), chunkB.slice(2048, 4096));

  // Truncated 206 from network must NEVER poison cache
  truncateNextRange = true;
  await sw.dispatchFetch(`${urlB}&w=4096-5119`, { headers: { Range: 'bytes=4096-5119' } });
  assert.equal(sw.caches.stores.get('isaac-payload-v1').has(`${urlB}&w=4096-5119`), false, 'truncated 206 rejected from cache');

  // 4) Mirror canonicalization: fetch via fastly, hit via cdn offline
  const mf = await sw.dispatchFetch(urlMirrorFastly);
  assert.equal(mf.response.status, 200);
  assert.deepEqual(new Uint8Array(await mf.response.arrayBuffer()), chunkA);

  // Switch completely offline and verify every cached entry serves cleanly with 0 network calls!
  offline = true;
  const offlineStartCalls = netCalls;

  const aOff = await sw.dispatchFetch(urlA);
  assert.equal(aOff.response.status, 200);
  assert.deepEqual(new Uint8Array(await aOff.response.arrayBuffer()), chunkA);

  const probeOff = await sw.dispatchFetch(urlB, { headers: { Range: 'bytes=0-1023' } });
  assert.equal(probeOff.response.status, 206);
  assert.equal(probeOff.response.headers.get('content-range'), `bytes 0-1023/${chunkB.length}`);
  assert.deepEqual(new Uint8Array(await probeOff.response.arrayBuffer()), chunkB.slice(0, 1024));

  const winOff = await sw.dispatchFetch(`${urlB}&w=2048-4095`, { headers: { Range: 'bytes=2048-4095' } });
  assert.equal(winOff.response.status, 206);
  assert.equal(winOff.response.headers.get('content-range'), `bytes 2048-4095/${chunkB.length}`);
  assert.deepEqual(new Uint8Array(await winOff.response.arrayBuffer()), chunkB.slice(2048, 4096));

  const mirrorOff = await sw.dispatchFetch(urlMirrorCdn);
  assert.equal(mirrorOff.response.status, 200);
  assert.deepEqual(new Uint8Array(await mirrorOff.response.arrayBuffer()), chunkA);

  assert.equal(netCalls, offlineStartCalls, 'zero network calls while serving cached chunks and slices offline');

  // 5) ISAAC_SYNC prunes obsolete release IDs while keeping active Stream A + Stream B entries
  await sw.dispatchMessage({
    type: 'ISAAC_SYNC',
    activeBases: [
      'https://tboi.online/payload/isaac-native-newrel1234/c/',
      'https://tboi.online/payload/isaac-b-same8366/c/',
    ],
  });
  const payloadStore = sw.caches.stores.get('isaac-payload-v1');
  assert.equal(payloadStore.has(urlA), true, 'active Stream A kept');
  assert.equal(payloadStore.has(`${urlB}&w=2048-4095`), true, 'active Stream B slice kept');
  assert.equal(payloadStore.has(urlBOld), false, 'obsolete Stream A release pruned');
  assert.equal(payloadStore.has(`https://cdn.jsdelivr.net/gh/chiikabu/boi-portable@${sha40}/r40a/a0.bin`), false, 'unlisted release pruned');
});

// ---- 6. Network-only passthrough ----
test('Issue #48: /coop, /cdn-cgi/, sw.js, non-GET, mods/, and cross-origin APIs bypass SW completely', async () => {
  const sw = createSwHarness({ scope: 'https://tboi.online/' });
  const sha40 = 'a3e8b8dbdf05fd2d3c43a5acdc843def8dbb57fc';
  const passthroughs = [
    ['https://tboi.online/coop', {}],
    ['https://tboi.online/coop/signal', {}],
    ['https://tboi.online/cdn-cgi/trace', {}],
    ['https://tboi.online/sw.js', {}],
    ['https://tboi.online/__stats', {}],
    ['https://tboi.online/payload/isaac-native-x/c/a0.bin', { method: 'POST' }],
    ['https://tboi.online/', { method: 'HEAD', mode: 'navigate' }],
    ['https://api.github.com/repos/chiikabu/the-browsing-of-isaac', {}],
    [`https://cdn.jsdelivr.net/gh/chiikabu/boi-portable@${sha40}/mods/pk/abcdef01234567890123.bin`, {}],
    [`https://cdn.jsdelivr.net/gh/chiikabu/boi-portable@${sha40}/mods/m/repentogon.0.bin`, {}],
    ['https://cdn.jsdelivr.net/gh/chiikabu/boi-portable@main/r40a/a0.bin', {}],
    ['chrome-extension://abcdef/script.js', {}],
  ];
  for (const [url, opts] of passthroughs) {
    const r = await sw.dispatchFetch(url, opts);
    assert.equal(r.responded, false, `${opts.method || 'GET'} ${url} must pass through to network`);
  }
});

// ---- 7. play.mjs SW registration guard & createModUpdater offline short-circuit ----
test('Issue #48: play.mjs registers ./sw.js only on https/localhost (skipping file/about/blob/jsdelivr) with zero errors on failure', async () => {
  const stripped = playSource
    .replace(/^import .+ from '.+';\r?$/gm, '')
    .replace("import('./boot_web.mjs')", '__importBoot()');

  async function runPlayAt(href, opts = {}) {
    const hasSwImpl = Object.prototype.hasOwnProperty.call(opts, 'swImpl');
    const failRegister = !!opts.failRegister;
    const elements = new Map();
    const mk = (id) => ({
      id, hidden: true, textContent: '', title: '', className: '', style: {}, open: false,
      classList: { toggle() {}, add() {}, remove() {}, contains: () => false },
      setAttribute() {}, removeAttribute() {}, addEventListener() {}, focus() {},
      closest: () => null,
    });
    for (const id of ['canvas', 'overlay', 'play', 'status', 'streaming', 'bar', 'bar-fill', 'percentage',
      'stages', 'fps', 'saves-btn', 'saves', 'error', 'error-title', 'error-text', 'errlog',
      'copylog-btn', 'reload-btn', 'dismiss-btn', 'issue-btn', 'nomods-btn', 'clearrun-btn', 'stage']) {
      elements.set(id, mk(id));
    }
    const registered = [];
    const loc = new URL(href);
    const serviceWorker = hasSwImpl ? opts.swImpl : {
      controller: null,
      addEventListener() {},
      ready: new Promise(() => {}),
      async register(url, opts) {
        registered.push({ url, opts });
        if (failRegister) throw new Error('SW blocked');
        return { waiting: null, addEventListener() {} };
      },
    };
    const windowObj = {
      isaacPortable: {
        manifest: { files: [{ path: 'boot.wasm', size: 16 }] },
        index: [],
        ready: Promise.resolve(false),
        ranges: () => false,
        bytesFor: async () => new Uint8Array(),
      },
      __isaacPortableData: { streams: [] },
      addEventListener() {},
      isaacLog: [],
    };
    const context = {
      window: windowObj,
      document: {
        hidden: false,
        baseURI: href.startsWith('about:') ? 'https://tboi.online/index.html' : href,
        documentElement: { classList: { contains: () => false } },
        getElementById: (id) => elements.get(id) || null,
        createElement: () => ({ getContext: (k) => k === 'webgl2' ? { getExtension: () => null } : null }),
        addEventListener() {},
      },
      location: loc,
      navigator: { userAgent: 'Mozilla/5.0', onLine: true, serviceWorker },
      URL, URLSearchParams, TextEncoder, TextDecoder, console,
      performance: { now: () => 0 },
      WebAssembly: { Suspending() {}, promising: (fn) => fn },
      fetch: async () => new Response('{}', { status: 200 }),
      requestAnimationFrame: () => {},
      setInterval: () => {},
      localStorage: { getItem: () => null, setItem() {}, removeItem() {} },
      __importBoot: async () => { throw new Error('stop-after-init'); },
      createEditFileMenu: () => ({ isOpen: () => false, setFps() {}, setScreen() {} }),
      createPaperMenu: () => ({}),
      createModsMenu: () => ({ isOpen: () => false }),
      createMenuTag: () => ({ setShown() {}, hit: () => false }),
      createModBrowser: () => ({ isOpen: () => false }),
      createTouchControls: () => ({ destroy() {} }),
      createPackStore: () => ({}), createPackDownloader: () => ({}), createModUpdater: () => ({ start() {} }),
      normalizeCoopCode: () => null,
      createVirtualPadRegistry: () => ({}),
      createCoopMenu: () => ({ isOpen: () => false }),
      sampleReadout: () => ({ speed: null }),
      buildCrashIssueUrl: () => 'https://example.invalid',
    };
    try {
      await new Script(`(async () => {\n${stripped}\n})()`).runInNewContext(context);
    } catch { /* stopped at __importBoot */ }
    // Allow microtasks from register() rejection catch handlers to settle
    await new Promise((r) => setImmediate(r));
    return { registered, guard: windowObj.isaacShouldRegisterSw };
  }

  // Allowed origins register ./sw.js with updateViaCache: 'none'
  for (const [href, expectedSw] of [
    ['https://tboi.online/', 'https://tboi.online/sw.js'],
    ['https://chiikabu.github.io/the-browsing-of-isaac/index.html', 'https://chiikabu.github.io/the-browsing-of-isaac/sw.js'],
    ['http://localhost:8080/play.html', 'http://localhost:8080/sw.js'],
    ['http://127.0.0.1:8200/', 'http://127.0.0.1:8200/sw.js'],
  ]) {
    const res = await runPlayAt(href);
    assert.equal(res.registered.length, 1, `${href} registers SW once`);
    assert.equal(res.registered[0].url, expectedSw, `${href} resolves ./sw.js cleanly`);
    assert.equal(res.registered[0].opts && res.registered[0].opts.updateViaCache, 'none');
  }

  // Disallowed origins/protocols never register SW
  for (const href of [
    'file:///C:/Users/test/offline.html',
    'about:srcdoc',
    'blob:https://tboi.online/1234-5678',
    'https://cdn.jsdelivr.net/gh/chiikabu/boi-portable@main/index.html',
    'https://fastly.jsdelivr.net/gh/chiikabu/boi-portable@main/index.html',
    'http://insecure.example.com/',
  ]) {
    const res = await runPlayAt(href);
    assert.equal(res.registered.length, 0, `${href} must NOT register SW`);
  }

  // Unavailable or failing SW API causes zero uncaught errors
  const missing = await runPlayAt('https://tboi.online/', { swImpl: undefined });
  assert.equal(missing.registered.length, 0);
  const failed = await runPlayAt('https://tboi.online/', { failRegister: true });
  assert.equal(failed.registered.length, 1);
});

test('Issue #48: createModUpdater.start() short-circuits immediately when navigator.onLine === false (zero IDB / zero 2.5 s stall)', async () => {
  let dbCalls = 0;
  let fetchCalls = 0;
  const lines = [];
  const updater = createModUpdater({
    catalogueBase: 'https://cdn.jsdelivr.net/gh/chiikabu/boi-portable@a3e8b8dbdf05fd2d3c43a5acdc843def8dbb57fc/mods',
    navigator: { onLine: false },
    db: async () => {
      dbCalls += 1;
      // Even a slow/hanging IDB open must never stall offline boot!
      return new Promise(() => {});
    },
    fetch: async () => {
      fetchCalls += 1;
      throw new Error('must not fetch offline');
    },
    log: (line) => lines.push(line),
  });

  const t0 = Date.now();
  updater.start();
  const res = await updater.beforeSeed(2500);
  const elapsed = Date.now() - t0;

  assert.equal(res.done, true, 'beforeSeed resolves immediately without waiting for 2500 ms cap');
  assert.equal(res.state, 'offline');
  assert.equal(updater.stats().state, 'offline');
  assert.equal(dbCalls, 0, 'IDB not even opened when offline');
  assert.equal(fetchCalls, 0, 'zero network requests when offline');
  assert.ok(elapsed < 200, `offline short-circuit took ${elapsed} ms (expected < 200 ms)`);
  assert.ok(lines.some((l) => /\[mods\] offline:/.test(l)), 'logs offline skip');
});

// ---- 8. portable.py Option A sw.js & manifest.webmanifest emission ----
test('Issue #48: portable.py chunks emits sw.js and manifest.webmanifest alongside index.html', (t) => {
  if (!python) { t.skip('no python 3 on PATH'); return; }
  const dir = mkdtempSync(join(tmpdir(), 'isaac-sw-portable-'));
  try {
    const dist = join(dir, 'dist');
    const inst = join(dist, 'instance', 'resources', 'packed');
    const out = join(dir, 'out');
    spawnSync(python, ['-c', `
import os, json, sys
os.makedirs(r"${inst}", exist_ok=True)
open(r"${join(dist, 'boot.wasm')}", "wb").write(b"\\0asm\\x01\\0\\0\\0" + b"\\0" * 64)
open(r"${join(dist, 'isaac.segs.bin')}", "wb").write(b"SEGS" * 64)
open(r"${join(dist, 'boot-trail.json')}", "w").write("[]")
open(r"${join(inst, 'music.a')}", "wb").write(b"MUSC" * 512)
open(r"${join(dist, 'instance_index.json')}", "w").write(json.dumps([{"p": "resources/packed/music.a", "s": 2048}]))
open(r"${join(dist, 'dist.json')}", "w").write(json.dumps({"files": [{"path": "boot.wasm", "size": 72}, {"path": "isaac.segs.bin", "size": 256}]}))
open(r"${join(dist, 'play.html')}", "w").write('<!doctype html><html><head><link rel="manifest" href="./manifest.webmanifest"><style>body{margin:0}</style></head><body><script type="module" src="./play.mjs"></script></body></html>')
sys.path.insert(0, r"${join(root, 'scripts', 'recomp', 'assets')}")
import portable as P
for m in P.MODULES:
    open(os.path.join(r"${dist}", m), "w", encoding="utf-8").write("// " + m + "\\nconst base = document.baseURI;\\n")
rc = P.main(["chunks", r"${dist}", r"${out}", "--plain", "--chunks", "2"])
assert rc == 0, f"portable chunks failed: {rc}"
`], { encoding: 'utf8', stdio: 'pipe' });

    assert.equal(existsSync(join(out, 'index.html')), true, 'index.html emitted');
    assert.equal(existsSync(join(out, 'sw.js')), true, 'sw.js emitted alongside Option A index.html');
    assert.equal(readFileSync(join(out, 'sw.js'), 'utf8'), swSource, 'emitted sw.js matches scripts/recomp/web/sw.js');
    assert.equal(existsSync(join(out, 'manifest.webmanifest')), true, 'manifest.webmanifest emitted alongside index.html');
    const man = JSON.parse(readFileSync(join(out, 'manifest.webmanifest'), 'utf8'));
    assert.equal(man.start_url, './');
    assert.equal(man.scope, './');
  } finally {
    rmSync(dir, { recursive: true, force: true });
  }
});

// ---- 9. Real Playwright Chromium Offline Fresh-Tab Verification ----
test('Issue #48: real Playwright Chromium boots offline in a brand-new tab from SW cache with 0 uncaught errors and auto-updates online', { timeout: 60000 }, async () => {
  // Build a deterministic Stream A chunk (gzipped) + Stream B chunk (raw 8 KiB)
  const chunkADecoded = Buffer.alloc(4096);
  for (let i = 0; i < chunkADecoded.length; i++) chunkADecoded[i] = (i * 29 + 7) & 255;
  const chunkAGz = gzipSync(chunkADecoded);

  const chunkB = Buffer.alloc(8192);
  for (let i = 0; i < chunkB.length; i++) chunkB[i] = (i * 53 + 11) & 255;

  const manifestText = readFileSync(join(root, 'manifest.webmanifest'), 'utf8');
  const iconSvg = readFileSync(join(root, 'app-icon.svg'), 'utf8');

  let shellVersion = 'r41-v1';
  let serverRequests = 0;

  const makePageHtml = (ver) => `<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<title>Isaac Offline Fresh-Tab Test (${ver})</title>
<link rel="manifest" href="./manifest.webmanifest">
</head>
<body>
<div id="app" data-version="${ver}">booting...</div>
<script>
window.__testVersion = ${JSON.stringify(ver)};
window.__isaacPortableData = {
  base: '/payload/isaac-b-testr34/c',
  streams: [
    { tag: 'a', base: '/payload/isaac-native-testr41/c', size: ${chunkADecoded.length}, gz: true, n: 1, bytes: ${chunkADecoded.length}, v: ['a0000001'], z: '1', stored: [${chunkAGz.length}] },
    { tag: 'b', base: '/payload/isaac-b-testr34/c', size: ${chunkB.length}, gz: false, n: 1, bytes: ${chunkB.length}, v: ['b0000001'], stored: [${chunkB.length}] }
  ],
  files: {
    'boot.wasm': { s: 0, at: 0, size: ${chunkADecoded.length} },
    'resources/packed/music.a': { s: 1, at: 0, size: ${chunkB.length} }
  },
  index: [{ p: 'resources/packed/music.a', s: ${chunkB.length} }],
  manifest: { files: [{ path: 'boot.wasm', size: ${chunkADecoded.length} }] },
  chunks: 2,
  status: 'loading',
  workerWindows: true
};
</script>
<script>
(async () => {
  // Register the real sw.js exactly as play.mjs does
  const reg = await navigator.serviceWorker.register('./sw.js', { updateViaCache: 'none' });
  await navigator.serviceWorker.ready;
  if (!navigator.serviceWorker.controller) {
    await new Promise((resolve) => {
      navigator.serviceWorker.addEventListener('controllerchange', resolve, { once: true });
    });
  }
  const ctrl = navigator.serviceWorker.controller;
  if (navigator.onLine && ctrl) {
    ctrl.postMessage({
      type: 'ISAAC_SYNC',
      shellUrl: location.href,
      activeBases: [
        new URL('/payload/isaac-native-testr41/c/', location.href).href,
        new URL('/payload/isaac-b-testr34/c/', location.href).href
      ],
      warmUrls: [new URL('/payload/isaac-native-testr41/c/a0.bin?v=a0000001', location.href).href],
      probeUrls: [
        { url: new URL('/payload/isaac-b-testr34/c/b0.bin?v=b0000001', location.href).href, start: 0, end: 1023 },
        { url: new URL('/payload/isaac-b-testr34/c/b0.bin?v=b0000001', location.href).href, start: 512, end: 1535 }
      ]
    });
  }

  // Exercise Stream A fetch, probeRanges (0-1023 & 512-1535), manifest, and a blob: Worker Range fetch (?w=2048-4095)
  const aResp = await fetch('/payload/isaac-native-testr41/c/a0.bin?v=a0000001');
  const aBuf = new Uint8Array(await aResp.arrayBuffer());

  const p1 = await fetch('/payload/isaac-b-testr34/c/b0.bin?v=b0000001', { headers: { Range: 'bytes=0-1023' } });
  const p1Buf = new Uint8Array(await p1.arrayBuffer());
  const p2 = await fetch('/payload/isaac-b-testr34/c/b0.bin?v=b0000001', { headers: { Range: 'bytes=512-1535' } });
  const p2Buf = new Uint8Array(await p2.arrayBuffer());
  let overlapMatch = p1.status === 206 && p2.status === 206 && p1Buf.length === 1024 && p2Buf.length === 1024;
  for (let i = 0; overlapMatch && i < 512; i++) {
    if (p2Buf[i] !== p1Buf[512 + i]) overlapMatch = false;
  }

  const manResp = await fetch('./manifest.webmanifest');
  const manJson = await manResp.json();

  // Blob Worker Range fetch (mirrors boot_web.mjs READER_WORKER)
  const workerCode = \`self.onmessage = async (e) => {
    try {
      const r = await fetch(e.data.url, { headers: { Range: 'bytes=2048-4095' } });
      const buf = new Uint8Array(await r.arrayBuffer());
      self.postMessage({ status: r.status, cr: r.headers.get('content-range'), len: buf.length, first: buf[0], last: buf[buf.length - 1] });
    } catch (err) {
      self.postMessage({ err: String(err) });
    }
  };\`;
  const wUrl = URL.createObjectURL(new Blob([workerCode], { type: 'text/javascript' }));
  const workerResult = await new Promise((resolve) => {
    const w = new Worker(wUrl);
    w.onmessage = (ev) => { w.terminate(); URL.revokeObjectURL(wUrl); resolve(ev.data); };
    w.postMessage({ url: new URL('/payload/isaac-b-testr34/c/b0.bin?v=b0000001&w=2048-4095', location.href).href });
  });

  window.__bootResult = {
    version: window.__testVersion,
    online: navigator.onLine,
    controlled: !!navigator.serviceWorker.controller,
    aStatus: aResp.status,
    aLen: aBuf.length,
    overlapMatch,
    manifestStart: manJson.start_url,
    workerResult,
  };
  document.getElementById('app').textContent = 'ready:' + window.__testVersion;
})();
</script>
</body>
</html>`;

  const server = createServer((req, res) => {
    serverRequests += 1;
    const u = new URL(req.url, 'http://127.0.0.1');
    if (u.pathname === '/' || u.pathname === '/index.html') {
      const body = Buffer.from(makePageHtml(shellVersion), 'utf8');
      res.writeHead(200, {
        'Content-Type': 'text/html; charset=utf-8',
        'Content-Length': body.length,
        'Cache-Control': 'no-cache',
      });
      res.end(body);
      return;
    }
    if (u.pathname === '/sw.js') {
      const body = Buffer.from(swSource, 'utf8');
      res.writeHead(200, {
        'Content-Type': 'text/javascript; charset=utf-8',
        'Content-Length': body.length,
        'Cache-Control': 'no-cache',
      });
      res.end(body);
      return;
    }
    if (u.pathname === '/manifest.webmanifest') {
      const body = Buffer.from(manifestText, 'utf8');
      res.writeHead(200, {
        'Content-Type': 'application/manifest+json; charset=utf-8',
        'Content-Length': body.length,
        'Cache-Control': 'no-cache',
      });
      res.end(body);
      return;
    }
    if (u.pathname === '/app-icon.svg') {
      const body = Buffer.from(iconSvg, 'utf8');
      res.writeHead(200, { 'Content-Type': 'image/svg+xml', 'Content-Length': body.length, 'Cache-Control': 'no-cache' });
      res.end(body);
      return;
    }
    if (u.pathname === '/coop') {
      const body = Buffer.from('{"ok":true}');
      res.writeHead(200, { 'Content-Type': 'application/json', 'Content-Length': body.length, 'Cache-Control': 'no-store' });
      res.end(body);
      return;
    }
    if (u.pathname === '/payload/isaac-native-testr41/c/a0.bin') {
      res.writeHead(200, {
        'Content-Type': 'application/octet-stream',
        'Content-Length': chunkAGz.length,
        'Cache-Control': 'public, max-age=31536000, immutable',
      });
      res.end(chunkAGz);
      return;
    }
    if (u.pathname === '/payload/isaac-b-testr34/c/b0.bin') {
      const rh = req.headers.range;
      if (rh) {
        const m = /^bytes=(\d+)-(\d+)$/.exec(rh);
        const start = Number(m[1]), end = Number(m[2]);
        const slice = chunkB.subarray(start, end + 1);
        res.writeHead(206, {
          'Content-Type': 'application/octet-stream',
          'Content-Range': `bytes ${start}-${end}/${chunkB.length}`,
          'Content-Length': slice.length,
          'Accept-Ranges': 'bytes',
          'Cache-Control': 'public, max-age=31536000, immutable',
        });
        res.end(slice);
        return;
      }
      res.writeHead(200, {
        'Content-Type': 'application/octet-stream',
        'Content-Length': chunkB.length,
        'Accept-Ranges': 'bytes',
        'Cache-Control': 'public, max-age=31536000, immutable',
      });
      res.end(chunkB);
      return;
    }
    res.writeHead(404);
    res.end('not found');
  });

  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  const { port } = server.address();
  const origin = `http://127.0.0.1:${port}`;
  let browser = null;

  try {
    browser = await chromium.launch({ headless: true });
    const context = await browser.newContext();

    // ---- Phase 1: Online first visit -> wait for SW controller + payload cache ----
    const page1 = await context.newPage();
    const errors1 = [];
    page1.on('pageerror', (err) => errors1.push(String(err)));
    page1.on('console', (msg) => { if (msg.type() === 'error') errors1.push(msg.text()); });

    await page1.goto(`${origin}/`, { waitUntil: 'load' });
    await page1.waitForFunction(() => Boolean(window.__bootResult), { timeout: 15000 });
    const r1 = await page1.evaluate(() => window.__bootResult);
    assert.equal(r1.version, 'r41-v1');
    assert.equal(r1.controlled, true, 'SW controller active on visit 1');
    assert.equal(r1.aStatus, 200);
    assert.equal(r1.aLen, chunkAGz.length);
    assert.equal(r1.overlapMatch, true, 'online probeRanges passed');
    assert.equal(r1.manifestStart, './');
    assert.equal(r1.workerResult.status, 206, 'online blob Worker Range returned 206');
    assert.equal(r1.workerResult.len, 2048);
    assert.equal(r1.workerResult.first, chunkB[2048]);
    assert.equal(r1.workerResult.last, chunkB[4095]);
    assert.deepEqual(errors1, [], `online visit had 0 errors: ${errors1.join('; ')}`);

    // Wait briefly for SW background waitUntil cache puts to finish before closing tab
    await page1.waitForFunction(async () => {
      const pc = await caches.open('isaac-payload-v1');
      const keys = await pc.keys();
      return keys.length >= 4;
    }, { timeout: 10000 });

    // Close original tab completely!
    await page1.close();

    // ---- Phase 2: Go OFFLINE & open a BRAND-NEW tab (fresh navigation!) ----
    await context.setOffline(true);
    const reqsBeforeOffline = serverRequests;

    const page2 = await context.newPage();
    const errors2 = [];
    page2.on('pageerror', (err) => errors2.push(String(err)));
    page2.on('console', (msg) => { if (msg.type() === 'error') errors2.push(msg.text()); });

    await page2.goto(`${origin}/?fresh_offline=1`, { waitUntil: 'load' });
    await page2.waitForFunction(() => Boolean(window.__bootResult), { timeout: 15000 });
    const r2 = await page2.evaluate(() => window.__bootResult);

    assert.equal(r2.version, 'r41-v1', 'fresh offline tab rendered cached shell');
    assert.equal(r2.controlled, true, 'fresh offline tab controlled by SW');
    assert.equal(r2.aStatus, 200, 'Stream A served 200 from isaac-payload-v1');
    assert.equal(r2.aLen, chunkAGz.length, 'Stream A bytes intact offline');
    assert.equal(r2.overlapMatch, true, 'probeRanges 206 served offline from SW cache');
    assert.equal(r2.manifestStart, './', 'manifest.webmanifest served cleanly offline');
    assert.equal(r2.workerResult.status, 206, 'blob Worker Range served 206 offline from SW cache');
    assert.equal(r2.workerResult.cr, `bytes 2048-4095/${chunkB.length}`);
    assert.equal(r2.workerResult.len, 2048);
    assert.equal(r2.workerResult.first, chunkB[2048]);
    assert.equal(r2.workerResult.last, chunkB[4095]);
    assert.equal(serverRequests, reqsBeforeOffline, 'server received ZERO requests during offline fresh tab');
    assert.deepEqual(errors2, [], `offline fresh tab had 0 uncaught errors: ${errors2.join('; ')}`);

    // Verify browser is genuinely offline and /coop passes through to network (fails offline, never cached!)
    const coopFailedOffline = await page2.evaluate(async () => {
      try { await fetch('/coop'); return false; } catch { return true; }
    });
    assert.equal(coopFailedOffline, true, 'network is genuinely offline and /coop is network-only passthrough');
    assert.equal(serverRequests, reqsBeforeOffline, 'even uncached /coop never reached server while offline');
    await page2.close();

    // ---- Phase 3: Come back ONLINE -> auto-update to r41-v2 -> verify offline serves r41-v2 ----
    shellVersion = 'r41-v2';
    await context.setOffline(false);

    const page3 = await context.newPage();
    await page3.goto(`${origin}/`, { waitUntil: 'load' });
    await page3.waitForFunction(() => Boolean(window.__bootResult), { timeout: 15000 });
    const r3 = await page3.evaluate(() => window.__bootResult);
    assert.equal(r3.version, 'r41-v2', 'network-first online launch auto-updated shell to r41-v2');
    await page3.close();

    await context.setOffline(true);
    const page4 = await context.newPage();
    await page4.goto(`${origin}/index.html`, { waitUntil: 'load' });
    await page4.waitForFunction(() => Boolean(window.__bootResult), { timeout: 15000 });
    const r4 = await page4.evaluate(() => window.__bootResult);
    assert.equal(r4.version, 'r41-v2', 'subsequent offline fresh tab on /index.html serves auto-updated r41-v2');
    await page4.close();

    await context.close();
  } finally {
    await browser?.close();
    await new Promise((resolve) => server.close(resolve));
  }
});

// ---- 10. Real portable.py Option A build (real play.html + play.mjs + PROVIDER_JS + sw.js) offline fresh tab ----
test('Issue #48: real portable.py Option A index.html + play.mjs + PROVIDER_JS + sw.js boots offline in a fresh Playwright tab', { timeout: 60000 }, async (t) => {
  if (!python) { t.skip('no python 3 on PATH'); return; }
  const dir = mkdtempSync(join(tmpdir(), 'isaac-sw-e2e-'));
  let browser = null;
  let server = null;
  try {
    const dist = join(dir, 'dist');
    const inst = join(dist, 'instance', 'resources', 'packed');
    const out = join(dir, 'out');
    const webDir = join(root, 'scripts', 'recomp', 'web');

    // Build a real minified Option A output using portable.py chunks with real play.html,
    // real play.mjs, real mods.mjs, real sw.js, and a lightweight boot_web.mjs stub that
    // exercises PROVIDER_JS bytesFor('boot.wasm') + probeRanges() + modUpdates.beforeSeed().
    const build = spawnSync(python, ['-c', `
import os, json, shutil, sys
os.makedirs(r"${inst}", exist_ok=True)
wasm = b"\\0asm\\x01\\0\\0\\0"
open(r"${join(dist, 'boot.wasm')}", "wb").write(wasm)
open(r"${join(dist, 'isaac.segs.bin')}", "wb").write(b"SEGS" * 64)
open(r"${join(dist, 'boot-trail.json')}", "w").write("[]")
# 4 KiB windowed archive so PROVIDER_JS probeRanges (0-1023 & 512-1535) runs for real!
open(r"${join(inst, 'music.a')}", "wb").write(bytes((i * 37 + 3) & 255 for i in range(4096)))
open(r"${join(dist, 'instance_index.json')}", "w").write(json.dumps([{"p": "resources/packed/music.a", "s": 4096}]))
open(r"${join(dist, 'dist.json')}", "w").write(json.dumps({"files": [{"path": "boot.wasm", "size": len(wasm)}, {"path": "isaac.segs.bin", "size": 256}]}))
shutil.copyfile(r"${join(webDir, 'play.html')}", r"${join(dist, 'play.html')}")
sys.path.insert(0, r"${join(root, 'scripts', 'recomp', 'assets')}")
import portable as P
for m in P.MODULES:
    src_path = os.path.join(r"${webDir}", m)
    dst_path = os.path.join(r"${dist}", m)
    if m == "boot.mjs":
        open(dst_path, "w", encoding="utf-8").write("export default async function () { return {}; }\\n")
    elif m == "boot_web.mjs":
        open(dst_path, "w", encoding="utf-8").write("""
const _b = new URL('.', document.baseURI);
const hooks = window.isaacPageHooks || {};
(async () => {
  const wasmBytes = await hooks.fetchBytes('/boot.wasm');
  const modRes = hooks.modUpdates ? await hooks.modUpdates.beforeSeed(2500) : null;
  window.__realOptionABoot = {
    wasmLen: wasmBytes ? wasmBytes.length : 0,
    wasmMagic: wasmBytes ? Array.from(wasmBytes.slice(0, 4)) : [],
    ranges: !!(window.isaacPortable && window.isaacPortable.ranges && window.isaacPortable.ranges()),
    modState: modRes ? modRes.state : null,
    modWaitedMs: modRes ? modRes.waitedMs : null,
  };
})();
""")
    else:
        shutil.copyfile(src_path, dst_path)
rc = P.main(["chunks", r"${dist}", r"${out}", "--chunks", "2", "--catalogue", "https://cdn.jsdelivr.net/gh/chiikabu/boi-portable@a3e8b8dbdf05fd2d3c43a5acdc843def8dbb57fc/mods"])
assert rc == 0, f"portable chunks failed: {rc}"
`], { encoding: 'utf8', stdio: 'pipe' });
    assert.equal(build.status, 0, `portable.py chunks failed: ${build.stderr}\n${build.stdout}`);

    let serverHits = 0;
    server = createServer((req, res) => {
      serverHits += 1;
      const u = new URL(req.url, 'http://127.0.0.1');
      const rel = u.pathname === '/' ? 'index.html' : u.pathname.replace(/^\/+/, '');
      const full = join(out, rel);
      if (!existsSync(full)) { res.writeHead(404); res.end('not found'); return; }
      const buf = readFileSync(full);
      const ct = rel.endsWith('.html') ? 'text/html; charset=utf-8'
        : rel.endsWith('.js') ? 'text/javascript; charset=utf-8'
          : rel.endsWith('.webmanifest') ? 'application/manifest+json; charset=utf-8'
            : 'application/octet-stream';
      const cc = rel.endsWith('.bin') ? 'public, max-age=31536000, immutable' : 'no-cache';
      const rh = req.headers.range;
      if (rh && rel.endsWith('.bin')) {
        const m = /^bytes=(\d+)-(\d+)$/.exec(rh);
        const start = Number(m[1]), end = Number(m[2]);
        const slice = buf.subarray(start, end + 1);
        res.writeHead(206, {
          'Content-Type': ct,
          'Content-Range': `bytes ${start}-${end}/${buf.length}`,
          'Content-Length': slice.length,
          'Accept-Ranges': 'bytes',
          'Cache-Control': cc,
        });
        res.end(slice);
        return;
      }
      res.writeHead(200, { 'Content-Type': ct, 'Content-Length': buf.length, 'Accept-Ranges': 'bytes', 'Cache-Control': cc });
      res.end(buf);
    });

    await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
    const origin = `http://127.0.0.1:${server.address().port}`;
    browser = await chromium.launch({ headless: true });
    const context = await browser.newContext();

    // Visit 1 online: real minified play.mjs registers ./sw.js, caches shell + Stream A + probe ranges!
    const p1 = await context.newPage();
    const errs1 = [];
    p1.on('pageerror', (e) => errs1.push(String(e)));
    await p1.goto(`${origin}/`, { waitUntil: 'load' });
    await p1.waitForFunction(() => Boolean(window.__realOptionABoot && navigator.serviceWorker.controller), { timeout: 15000 });
    await p1.waitForFunction(async () => {
      const sc = await caches.open('isaac-shell-v1');
      const pc = await caches.open('isaac-payload-v1');
      const sKeys = await sc.keys();
      const pKeys = await pc.keys();
      return sKeys.length >= 2 && pKeys.length >= 3;
    }, { timeout: 15000 });
    const b1 = await p1.evaluate(() => window.__realOptionABoot);
    assert.deepEqual(b1.wasmMagic, [0, 0x61, 0x73, 0x6d], 'online Option A unpacked boot.wasm');
    assert.equal(b1.ranges, true, 'online Option A probeRanges succeeded');
    assert.deepEqual(errs1, [], `online Option A had 0 pageerrors: ${errs1.join('; ')}`);
    await p1.close();

    // Visit 2 OFFLINE in a brand-new tab!
    await context.setOffline(true);
    const hitsBeforeOffline = serverHits;

    const p2 = await context.newPage();
    const errs2 = [];
    p2.on('pageerror', (e) => errs2.push(String(e)));
    await p2.goto(`${origin}/`, { waitUntil: 'load' });
    await p2.waitForFunction(() => Boolean(window.__realOptionABoot), { timeout: 15000 });
    const b2 = await p2.evaluate(() => ({
      boot: window.__realOptionABoot,
      hasCanvas: !!document.getElementById('canvas'),
      hasOverlay: !!document.getElementById('overlay'),
      controlled: !!navigator.serviceWorker.controller,
    }));
    assert.equal(b2.controlled, true, 'fresh offline tab controlled by SW');
    assert.equal(b2.hasCanvas, true, 'real play.html #canvas rendered offline');
    assert.equal(b2.hasOverlay, true, 'real play.html #overlay rendered offline');
    assert.deepEqual(b2.boot.wasmMagic, [0, 0x61, 0x73, 0x6d], 'fresh offline tab decoded boot.wasm from isaac-payload-v1');
    assert.equal(b2.boot.ranges, true, 'fresh offline tab probeRanges succeeded from isaac-payload-v1');
    assert.equal(serverHits, hitsBeforeOffline, '0 server hits during real Option A offline fresh tab');
    assert.deepEqual(errs2, [], `real Option A offline fresh tab had 0 pageerrors: ${errs2.join('; ')}`);
    await p2.close();

    await context.close();
  } finally {
    await browser?.close();
    if (server) await new Promise((resolve) => server.close(resolve));
    rmSync(dir, { recursive: true, force: true });
  }
});
﻿
test('R44 cached whole ranges slice a Blob without materializing the whole buffer', async () => {
  const slice = new Script(swSource.slice(swSource.indexOf('async function sliceWholeResponse'), swSource.indexOf('async function rebuild206FromSlice')) +
    '\nsliceWholeResponse').runInNewContext({ Response });
  const whole = {
    headers: new Headers({ 'Content-Type': 'application/test' }),
    arrayBuffer: () => assert.fail('whole cache hit copied'),
    blob: async () => new Blob([Uint8Array.of(1, 2, 3, 4)]),
  };
  for (const end of [null, 100, 3]) {
    const r = await slice(whole, { start: 2, end });
    assert.equal(r.status, 206);
    assert.equal(r.headers.get('content-range'), 'bytes 2-3/4');
    assert.equal(r.headers.get('content-length'), '2');
    assert.equal(r.headers.get('content-type'), 'application/test');
    assert.deepEqual([...new Uint8Array(await r.arrayBuffer())], [3, 4]);
  }
  const err = await slice(whole, { start: 4, end: null });
  assert.equal(err.status, 416);
  assert.equal(err.headers.get('content-range'), 'bytes */4');
  assert.equal(err.headers.get('content-length'), '0');
  assert.deepEqual(readFileSync(rootSwPath), readFileSync(swSourcePath));
});
