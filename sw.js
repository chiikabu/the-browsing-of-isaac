// sw.js -- self-updating offline Service Worker for The Binding of Isaac: Repentance+ (Issue #48).
// Deployed alongside index.html on tboi.online (Cache-Control: no-cache on sw.js) and
// GitHub Pages (chiikabu.github.io/the-browsing-of-isaac/sw.js, boi-portable/sw.js).
//
// Cache ownership: ONLY `isaac-shell-*` and `isaac-payload-*`.
// Never touches `isaac-modpacks-v1` (mods.mjs) or `isaac-win-*` (boot_web.mjs).
'use strict';

const SHELL_CACHE = 'isaac-shell-v1';
const SHELL_PREFIX = 'isaac-shell-';
const PAYLOAD_CACHE = 'isaac-payload-v1';
const PAYLOAD_PREFIX = 'isaac-payload-';
const NAVIGATE_TIMEOUT_MS = 3000;

const SHELL_DOCS = new Set(['', 'index.html', 'embed.html', 'play.html']);
const STATIC_SHELL_RE = /\.(?:webmanifest|svg|png|ico|webp)$/i;
const PAYLOAD_BIN_RE = /\/payload\/.+\.bin$/i;
const LOCAL_CHUNK_RE = /\/[ab]\d+\.bin$/i;
const PINNED_HEX_RE = /@[0-9a-f]{40}\/.+\.bin$/i;
const RAW_GH_HEX_RE = /^\/([^/]+)\/([^/]+)\/([0-9a-f]{40})\/(.+\.bin)$/i;
const JSDELIVR_GH_RE = /^\/gh\/([^/]+)\/([^@]+)@([0-9a-f]{40})\/(.+)$/i;
const JSDELIVR_HOSTS = new Set([
  'cdn.jsdelivr.net',
  'fastly.jsdelivr.net',
  'testingcf.jsdelivr.net',
  'gcore.jsdelivr.net',
]);
const MODS_PATH_RE = /\/mods\//i;
const FALLBACK_ICONS = ['apple-touch-icon.png', 'app-icon.svg', 'favicon-32.png', 'favicon.ico'];

function scopeUrl() {
  const raw = (self.registration && self.registration.scope) || (self.location && self.location.href) || '/';
  const u = new URL('./', raw);
  u.search = '';
  u.hash = '';
  return u;
}

function relativeInScope(url, scope) {
  if (url.origin !== scope.origin) return null;
  const sp = scope.pathname;
  if (url.pathname === sp) return '';
  if (sp.length > 1 && url.pathname + '/' === sp) return '';
  if (!url.pathname.startsWith(sp)) return null;
  return url.pathname.slice(sp.length);
}

function isNetworkOnlyPassthrough(req, url, scope) {
  if (req.method !== 'GET') return true;
  if (url.protocol !== 'https:' && url.protocol !== 'http:') return true;
  if (url.origin === scope.origin) {
    const p = url.pathname;
    if (p === '/coop' || p.startsWith('/coop/')) return true;
    if (p.startsWith('/cdn-cgi/')) return true;
    if (p === '/__stats') return true;
    const rel = relativeInScope(url, scope);
    if (rel === 'sw.js') return true;
  }
  return false;
}

function isShellNavigation(url, scope) {
  const rel = relativeInScope(url, scope);
  return rel !== null && SHELL_DOCS.has(rel);
}

function shellCacheKey(url, scope) {
  const rel = relativeInScope(url, scope);
  if (rel === null) return null;
  const normRel = (rel === '' || rel === 'index.html') ? '' : rel;
  return new URL(normRel, scope).href;
}

function isStaticShellAsset(url, scope) {
  const rel = relativeInScope(url, scope);
  if (!rel || rel === 'sw.js') return false;
  if (rel.includes('/')) return false;
  return rel === 'manifest.webmanifest' || STATIC_SHELL_RE.test(rel);
}

function staticAssetKey(url) {
  return url.origin + url.pathname;
}

function isImmutablePayloadUrl(url, origin) {
  if (url.protocol !== 'https:' && url.protocol !== 'http:') return false;
  if (MODS_PATH_RE.test(url.pathname)) return false;
  if (url.origin === origin) {
    if (PAYLOAD_BIN_RE.test(url.pathname)) return true;
    if (LOCAL_CHUNK_RE.test(url.pathname) && url.searchParams.has('v')) return true;
  }
  if (PINNED_HEX_RE.test(url.pathname)) return true;
  if (url.hostname === 'raw.githubusercontent.com' && RAW_GH_HEX_RE.test(url.pathname)) return true;
  return false;
}

function canonicalPayloadWholeUrl(url) {
  // Collapse jsDelivr mirror hosts and raw.githubusercontent.com for the same
  // content-addressed @<40-hex> commit into one canonical cache key so mirror
  // fallbacks hit the same cached entry offline.
  if (JSDELIVR_HOSTS.has(url.hostname)) {
    const m = JSDELIVR_GH_RE.exec(url.pathname);
    if (m) {
      return `https://cdn.jsdelivr.net/gh/${m[1]}/${m[2]}@${m[3].toLowerCase()}/${m[4]}`;
    }
  }
  if (url.hostname === 'raw.githubusercontent.com') {
    const m = RAW_GH_HEX_RE.exec(url.pathname);
    if (m) {
      return `https://cdn.jsdelivr.net/gh/${m[1]}/${m[2]}@${m[3].toLowerCase()}/${m[4]}`;
    }
  }
  const u = new URL(url.href);
  u.hash = '';
  u.searchParams.delete('w');
  return u.href;
}

function canonicalBasePrefix(rawBase) {
  const u = new URL(rawBase);
  u.search = '';
  u.hash = '';
  const path = u.pathname.replace(/\/+$/, '') + '/';
  if (JSDELIVR_HOSTS.has(u.hostname)) {
    const m = JSDELIVR_GH_RE.exec(path);
    if (m) {
      return `https://cdn.jsdelivr.net/gh/${m[1]}/${m[2]}@${m[3].toLowerCase()}/${m[4]}`;
    }
  }
  if (u.hostname === 'raw.githubusercontent.com') {
    const m = /^\/([^/]+)\/([^/]+)\/([0-9a-f]{40})\/(.*)$/i.exec(path);
    if (m) {
      return `https://cdn.jsdelivr.net/gh/${m[1]}/${m[2]}@${m[3].toLowerCase()}/${m[4]}`;
    }
  }
  return u.origin + path;
}

function withWParam(wholeUrl, start, end) {
  const u = new URL(wholeUrl);
  u.searchParams.set('w', `${start}-${end}`);
  return u.href;
}

function parseByteRange(header) {
  if (!header) return null;
  const m = /^bytes=(\d+)-(\d*)$/i.exec(String(header).trim());
  if (!m) return null;
  const start = Number(m[1]);
  const end = m[2] === '' ? null : Number(m[2]);
  if (!Number.isSafeInteger(start) || start < 0) return null;
  if (end !== null && (!Number.isSafeInteger(end) || end < start)) return null;
  return { start, end };
}

function parseWParam(val) {
  if (!val) return null;
  const m = /^(\d+)-(\d+)$/.exec(String(val).trim());
  if (!m) return null;
  const start = Number(m[1]);
  const end = Number(m[2]);
  if (!Number.isSafeInteger(start) || !Number.isSafeInteger(end) || start < 0 || end < start) return null;
  return { start, end };
}

function parseContentRange(header) {
  if (!header) return null;
  const m = /^bytes\s+(\d+)-(\d+)\/(\d+)$/i.exec(String(header).trim());
  if (!m) return null;
  const start = Number(m[1]);
  const end = Number(m[2]);
  const total = Number(m[3]);
  if (!Number.isSafeInteger(start) || !Number.isSafeInteger(end) || !Number.isSafeInteger(total)) return null;
  if (start < 0 || end < start || total <= end) return null;
  return { start, end, total };
}

async function cleanResponse(res) {
  if (!res || !res.redirected) return res;
  const body = await res.arrayBuffer();
  return new Response(body, {
    status: res.status,
    statusText: res.statusText,
    headers: new Headers(res.headers),
  });
}

function isCacheableWholeResponse(res) {
  return !!(res && res.status === 200 && res.type !== 'opaque' && !res.headers.get('Content-Range'));
}

function isSafeSameOriginShellResponse(res, scope) {
  if (!isCacheableWholeResponse(res)) return false;
  if (res.url) {
    try {
      if (new URL(res.url).origin !== scope.origin) return false;
    } catch { /* ignore */ }
  }
  return true;
}

async function fetchWithTimeout(input, init, timeoutMs) {
  if (typeof AbortController === 'undefined') return fetch(input, init);
  const ctl = new AbortController();
  const timer = setTimeout(() => { try { ctl.abort(); } catch { /* ignore */ } }, timeoutMs);
  try {
    return await fetch(input, Object.assign({}, init || {}, { signal: ctl.signal }));
  } finally {
    clearTimeout(timer);
  }
}

async function sliceWholeResponse(wholeResp, range) {
  const buf = await wholeResp.arrayBuffer();
  const total = buf.byteLength;
  const start = range.start;
  const end = range.end === null ? total - 1 : Math.min(range.end, total - 1);
  if (start >= total || start > end) {
    return new Response(null, {
      status: 416,
      statusText: 'Range Not Satisfiable',
      headers: {
        'Content-Range': `bytes */${total}`,
        'Content-Length': '0',
      },
    });
  }
  const slice = buf.slice(start, end + 1);
  return new Response(slice, {
    status: 206,
    statusText: 'Partial Content',
    headers: {
      'Content-Type': wholeResp.headers.get('Content-Type') || 'application/octet-stream',
      'Content-Range': `bytes ${start}-${end}/${total}`,
      'Content-Length': String(slice.byteLength),
      'Accept-Ranges': 'bytes',
    },
  });
}

async function rebuild206FromSlice(sliceResp, range) {
  const cr = parseContentRange(sliceResp.headers.get('X-Isaac-Content-Range'));
  if (!cr || cr.start !== range.start || cr.end !== range.end) return null;
  const buf = await sliceResp.arrayBuffer();
  const expected = range.end - range.start + 1;
  if (buf.byteLength !== expected) return null;
  return new Response(buf, {
    status: 206,
    statusText: 'Partial Content',
    headers: {
      'Content-Type': sliceResp.headers.get('Content-Type') || 'application/octet-stream',
      'Content-Range': `bytes ${cr.start}-${cr.end}/${cr.total}`,
      'Content-Length': String(buf.byteLength),
      'Accept-Ranges': 'bytes',
    },
  });
}

async function storeRangeSlice(cache, rangeKey, rangeResp, start, end) {
  const cr = parseContentRange(rangeResp.headers.get('Content-Range'));
  if (!cr || cr.start !== start || cr.end !== end) return false;
  const buf = await rangeResp.arrayBuffer();
  if (buf.byteLength !== end - start + 1) return false;
  const headers = new Headers({
    'Content-Type': rangeResp.headers.get('Content-Type') || 'application/octet-stream',
    'Content-Length': String(buf.byteLength),
    'X-Isaac-Content-Range': `bytes ${cr.start}-${cr.end}/${cr.total}`,
  });
  await cache.put(rangeKey, new Response(buf, { status: 200, headers }));
  return true;
}

async function precacheShell() {
  const scope = scopeUrl();
  const cache = await caches.open(SHELL_CACHE);

  const docUrls = new Set([scope.href]);
  try {
    if (self.clients && typeof self.clients.matchAll === 'function') {
      const list = await self.clients.matchAll({ type: 'window', includeUncontrolled: true });
      for (const client of list || []) {
        if (!client || !client.url) continue;
        try {
          const u = new URL(client.url);
          if (isShellNavigation(u, scope)) {
            const key = shellCacheKey(u, scope);
            if (key) docUrls.add(key);
          }
        } catch { /* ignore invalid client URL */ }
      }
    }
  } catch { /* ignore */ }

  for (const docUrl of docUrls) {
    try {
      const res = await fetchWithTimeout(docUrl, { cache: 'no-cache', credentials: 'same-origin', redirect: 'follow' }, NAVIGATE_TIMEOUT_MS);
      if (isSafeSameOriginShellResponse(res, scope)) {
        const cleaned = await cleanResponse(res);
        await cache.put(docUrl, cleaned);
      }
    } catch { /* best-effort; never fail install */ }
  }

  const iconUrls = new Set();
  const manifestUrl = new URL('manifest.webmanifest', scope).href;
  try {
    const mRes = await fetchWithTimeout(manifestUrl, { cache: 'no-cache', credentials: 'same-origin', redirect: 'follow' }, NAVIGATE_TIMEOUT_MS);
    if (isSafeSameOriginShellResponse(mRes, scope)) {
      const cleaned = await cleanResponse(mRes);
      const copy = cleaned.clone();
      await cache.put(manifestUrl, cleaned);
      try {
        const json = await copy.json();
        if (json && Array.isArray(json.icons)) {
          for (const ic of json.icons) {
            if (ic && typeof ic.src === 'string') {
              const u = new URL(ic.src, scope);
              if (isStaticShellAsset(u, scope)) iconUrls.add(staticAssetKey(u));
            }
          }
        }
      } catch { /* ignore malformed manifest JSON */ }
    }
  } catch { /* manifest optional */ }

  for (const name of FALLBACK_ICONS) {
    iconUrls.add(new URL(name, scope).href);
  }
  await Promise.all(Array.from(iconUrls, async (iconUrl) => {
    try {
      const res = await fetchWithTimeout(iconUrl, { credentials: 'same-origin', redirect: 'follow' }, NAVIGATE_TIMEOUT_MS);
      if (isSafeSameOriginShellResponse(res, scope)) {
        await cache.put(iconUrl, await cleanResponse(res));
      }
    } catch { /* optional icon */ }
  }));
}

async function handleNavigate(req, url, scope, event) {
  const cache = await caches.open(SHELL_CACHE);
  const key = shellCacheKey(url, scope);
  const fallbackKey = scope.href;

  let netErr = null;
  let netResp = null;
  try {
    netResp = await fetchWithTimeout(
      url.href,
      { cache: 'no-cache', credentials: 'same-origin', redirect: 'follow' },
      NAVIGATE_TIMEOUT_MS,
    );
    if (isSafeSameOriginShellResponse(netResp, scope)) {
      const cleaned = await cleanResponse(netResp);
      if (key) {
        const toStore = cleaned.clone();
        event.waitUntil(cache.put(key, toStore).catch(() => {}));
      }
      return cleaned;
    }
  } catch (e) {
    netErr = e;
  }

  const cached = (key && await cache.match(key))
    || (fallbackKey && fallbackKey !== key && await cache.match(fallbackKey));
  if (cached) return cached;

  if (netResp) return netResp;
  if (netErr) throw netErr;
  return new Response('Offline', { status: 503, statusText: 'Offline' });
}

async function handleStaticShell(req, url, scope, event) {
  const cache = await caches.open(SHELL_CACHE);
  const key = staticAssetKey(url);
  const cached = await cache.match(key);

  const revalidate = (async () => {
    try {
      const net = await fetch(req);
      if (isSafeSameOriginShellResponse(net, scope)) {
        const cleaned = await cleanResponse(net);
        await cache.put(key, cleaned.clone()).catch(() => {});
        return cleaned;
      }
      return net;
    } catch {
      return null;
    }
  })();

  if (cached) {
    event.waitUntil(revalidate);
    return cached;
  }
  const fresh = await revalidate;
  if (fresh) return fresh;
  return new Response('', { status: 503, statusText: 'Offline' });
}

async function handlePayload(req, url, event) {
  const cache = await caches.open(PAYLOAD_CACHE);
  const wholeKey = canonicalPayloadWholeUrl(url);
  const parsedRange = parseByteRange(req.headers.get('Range'));

  if (parsedRange) {
    const wholeHit = await cache.match(wholeKey);
    if (wholeHit && wholeHit.status === 200) {
      return sliceWholeResponse(wholeHit, parsedRange);
    }

    const rangeKey = parsedRange.end !== null
      ? withWParam(wholeKey, parsedRange.start, parsedRange.end)
      : null;

    if (rangeKey) {
      const sliceHit = await cache.match(rangeKey);
      if (sliceHit && sliceHit.status === 200) {
        const rebuilt = await rebuild206FromSlice(sliceHit, parsedRange);
        if (rebuilt) return rebuilt;
        event.waitUntil(cache.delete(rangeKey).catch(() => {}));
      }
    }

    const net = await fetch(req);
    if (net.status === 206 && rangeKey) {
      const copy = net.clone();
      event.waitUntil(
        storeRangeSlice(cache, rangeKey, copy, parsedRange.start, parsedRange.end).catch(() => {}),
      );
      return net;
    }
    if (isCacheableWholeResponse(net)) {
      const copy = net.clone();
      event.waitUntil(cache.put(wholeKey, copy).catch(() => {}));
      return net;
    }
    return net;
  }

  const wParam = parseWParam(url.searchParams.get('w'));
  if (wParam) {
    const sliceKey = withWParam(wholeKey, wParam.start, wParam.end);
    const sliceHit = await cache.match(sliceKey);
    if (sliceHit && sliceHit.status === 200) return sliceHit;

    const wholeHit = await cache.match(wholeKey);
    if (wholeHit && wholeHit.status === 200) return wholeHit;

    const net = await fetch(req);
    if (isCacheableWholeResponse(net)) {
      const copy = net.clone();
      event.waitUntil(cache.put(sliceKey, copy).catch(() => {}));
    }
    return net;
  }

  const wholeHit = await cache.match(wholeKey);
  if (wholeHit && wholeHit.status === 200) return wholeHit;

  const net = await fetch(req);
  if (isCacheableWholeResponse(net)) {
    const copy = net.clone();
    event.waitUntil(cache.put(wholeKey, copy).catch(() => {}));
  }
  return net;
}

async function pruneObsoletePayloads(activeBases) {
  if (!Array.isArray(activeBases) || !activeBases.length) return 0;
  const prefixes = [];
  for (const b of activeBases) {
    if (typeof b !== 'string' || !b) continue;
    try { prefixes.push(canonicalBasePrefix(b)); } catch { /* ignore invalid URL */ }
  }
  if (!prefixes.length) return 0;
  const cache = await caches.open(PAYLOAD_CACHE);
  const keys = await cache.keys();
  let deleted = 0;
  await Promise.all(keys.map(async (req) => {
    try {
      const canon = canonicalPayloadWholeUrl(new URL(req.url));
      const keep = prefixes.some((p) => canon.startsWith(p));
      if (!keep) {
        if (await cache.delete(req)) deleted += 1;
      }
    } catch { /* ignore */ }
  }));
  return deleted;
}

async function syncFromClient(msg) {
  const scope = scopeUrl();

  if (typeof msg.shellUrl === 'string' && msg.shellUrl) {
    try {
      const u = new URL(msg.shellUrl);
      if (isShellNavigation(u, scope)) {
        const key = shellCacheKey(u, scope);
        if (key) {
          const shellCache = await caches.open(SHELL_CACHE);
          if (!(await shellCache.match(key))) {
            const res = await fetchWithTimeout(key, { cache: 'no-cache', credentials: 'same-origin', redirect: 'follow' }, NAVIGATE_TIMEOUT_MS);
            if (isSafeSameOriginShellResponse(res, scope)) {
              await shellCache.put(key, await cleanResponse(res));
            }
          }
        }
      }
    } catch { /* best-effort */ }
  }

  if (Array.isArray(msg.activeBases) && msg.activeBases.length) {
    await pruneObsoletePayloads(msg.activeBases).catch(() => {});
  }

  const payloadCache = await caches.open(PAYLOAD_CACHE);
  if (Array.isArray(msg.warmUrls)) {
    for (const raw of msg.warmUrls) {
      if (typeof raw !== 'string' || !raw) continue;
      try {
        const u = new URL(raw);
        if (!isImmutablePayloadUrl(u, scope.origin)) continue;
        const wholeKey = canonicalPayloadWholeUrl(u);
        if (await payloadCache.match(wholeKey)) continue;
        const res = await fetch(u.href);
        if (isCacheableWholeResponse(res)) {
          await payloadCache.put(wholeKey, res);
        }
      } catch { /* best-effort; never interrupt active play */ }
    }
  }

  if (Array.isArray(msg.probeUrls)) {
    for (const item of msg.probeUrls) {
      if (!item || typeof item.url !== 'string') continue;
      const start = Number(item.start);
      const end = Number(item.end);
      if (!Number.isSafeInteger(start) || !Number.isSafeInteger(end) || start < 0 || end < start) continue;
      try {
        const u = new URL(item.url);
        if (!isImmutablePayloadUrl(u, scope.origin)) continue;
        const wholeKey = canonicalPayloadWholeUrl(u);
        if (await payloadCache.match(wholeKey)) continue;
        const rangeKey = withWParam(wholeKey, start, end);
        if (await payloadCache.match(rangeKey)) continue;
        const res = await fetch(u.href, { headers: { Range: `bytes=${start}-${end}` } });
        if (res.status === 206) {
          await storeRangeSlice(payloadCache, rangeKey, res, start, end);
        } else if (isCacheableWholeResponse(res)) {
          await payloadCache.put(wholeKey, res);
        }
      } catch { /* best-effort */ }
    }
  }
}

self.addEventListener('install', (event) => {
  event.waitUntil((async () => {
    await precacheShell();
    if (typeof self.skipWaiting === 'function') await self.skipWaiting();
  })());
});

self.addEventListener('activate', (event) => {
  event.waitUntil((async () => {
    try {
      const names = await caches.keys();
      await Promise.all(names.map((name) => {
        const obsoleteShell = name.startsWith(SHELL_PREFIX) && name !== SHELL_CACHE;
        const obsoletePayload = name.startsWith(PAYLOAD_PREFIX) && name !== PAYLOAD_CACHE;
        return (obsoleteShell || obsoletePayload) ? caches.delete(name) : Promise.resolve(false);
      }));
    } catch { /* ignore */ }
    if (self.clients && typeof self.clients.claim === 'function') {
      await self.clients.claim();
    }
  })());
});

self.addEventListener('fetch', (event) => {
  const req = event.request;
  if (!req) return;
  let url;
  try { url = new URL(req.url); } catch { return; }
  const scope = scopeUrl();

  if (isNetworkOnlyPassthrough(req, url, scope)) return;

  if (req.mode === 'navigate') {
    if (isShellNavigation(url, scope)) {
      event.respondWith(handleNavigate(req, url, scope, event));
    }
    return;
  }

  if (isStaticShellAsset(url, scope)) {
    event.respondWith(handleStaticShell(req, url, scope, event));
    return;
  }

  if (isImmutablePayloadUrl(url, scope.origin)) {
    event.respondWith(handlePayload(req, url, event));
  }
});

self.addEventListener('message', (event) => {
  const msg = event && event.data;
  if (!msg || typeof msg !== 'object') return;
  if (msg.type === 'SKIP_WAITING' && typeof self.skipWaiting === 'function') {
    event.waitUntil(self.skipWaiting());
    return;
  }
  if (msg.type === 'ISAAC_SYNC') {
    event.waitUntil(syncFromClient(msg).catch(() => {}));
  }
});
