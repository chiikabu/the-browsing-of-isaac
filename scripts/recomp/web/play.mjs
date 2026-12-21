// play.mjs -- the shipping page. This script draws the native-style loader,
// Play button, canvas chrome, saves menu and error panel around boot_web.mjs.
// Early presentations stay covered until a loaded native cutscene, stable menu or
// live room is ready. The page hands the pipeline hooks before importing it:
//   url(u)            every synchronous fetch the RAM-FS makes (the windowed
//                     archive reads during play) is rewritten: the page's own
//                     directory as the root, ?v=<sha256 prefix> from dist.json
//                     so the server may answer `immutable`
//   fetchBytes(u)     the boot stages (memory image, index, the six eagerly
//                     seeded archives, the Lua) fetched asynchronously with
//                     byte counts for the bootstrap progress phase
//   instantiateWasm   the module streamed through a counting ReadableStream
//   onLog(line)       the stage markers and the error triggers
//   beforeMain(m)     awaited right before main: the Play click (a user gesture,
//                     so the AudioContext the AL shim creates starts running)
//   onAudioReady(A)   holds the output gain closed until native readiness,
//                     without muting the mixer or suspending its context
// Defaults: ISAAC_YIELD=1 (live page, JSPI) and no frame budget, handed to the
// pipeline as hooks.params rather than written into the URL. ?frames=N ends the run after N
// frames (the drivers), ?autoplay=1 skips the Play button (headless runs),
// ?persist=0 turns the save store off, ISAAC_*=... goes into the module's ENV.
const $ = (id) => document.getElementById(id);
import { createEditFileMenu, createPaperMenu, createMenuTag, sampleReadout, saveFileKind, setIniOption, consoleRowStep, rowFramesState, isRunSaveKey, buildCrashIssueUrl } from './menu_overlay.mjs';
import { zipStore, unzip } from './zip.mjs';
import { createModsMenu, openModDb, listMods, setModEnabled, MODS_DB } from './mods.mjs';
import { createPackStore, createPackDownloader, createModUpdater, effectiveLowRamTier } from './mods.mjs';
import { createModBrowser } from './mod_browser.mjs';
import { createPadKeys } from './gamepad.mjs';
import { createTouchControls, sticksTagShown, sticksTagLines } from './touch_controls.mjs';
import { normalizeCoopCode, coopInviteUrl, resolveSignalUrl, createVirtualPadRegistry, createCoopHost, startCoopGuest, ALL_UNLOCKED_MASK, isCharUnlocked, buildUnlockMask } from './coop.mjs';
import { createCoopMenu } from './coop_menu.mjs';
await (async () => {
// The page's own folder. Relative to document.baseURI, not location.href: inside the
// .svg build the page is an iframe's srcdoc, whose location is about:srcdoc (not a
// base any URL can be resolved against) and whose base URL is the .svg's.
const ROOT = new URL('.', document.baseURI).pathname.replace(/\/$/, '');
const params = new URLSearchParams(location.search);
// Issue #28: Online Multiplayer guest fast-path (?coop=XXXXXX). Joins the host's
// WebRTC stream directly in <1s without JSPI/WebGL2 checks or Wasm/archive downloads.
const coopGuestCode = typeof normalizeCoopCode === 'function' ? normalizeCoopCode(params.get('coop')) : null;
if (coopGuestCode && typeof startCoopGuest === 'function') {
  if (typeof window !== 'undefined' && window.__isaacPortableData) window.__isaacPortableData.onProgress = null;
  startCoopGuest({
    code: coopGuestCode,
    stage: $('stage'),
    signalUrl: resolveSignalUrl(params),
    touchPreferred: params.get('touch') === '1' || (typeof matchMedia === 'function' && matchMedia('(pointer: coarse)').matches),
  });
  return;
}
// The pipeline's defaults: ISAAC_YIELD=1 selects the live page and, with no
// frames=, an unlimited budget. Applied through hooks.params (round 76) rather
// than by rewriting the address bar, which used to leave ?ISAAC_YIELD=1 in a
// URL nobody asked for.
const pageDefaults = {};
if (!params.has('ISAAC_YIELD')) { params.set('ISAAC_YIELD', '1'); pageDefaults.ISAAC_YIELD = '1'; }
const AUTOPLAY = params.get('autoplay') !== '0';   // the page starts on its own; autoplay=0 keeps the Play button (a gesture before any audio)
const PERSIST = params.get('persist') !== '0';

// the six archives boot_web.mjs seeds eagerly (its `seed packed archives`
// stage); the rest of resources/packed is registered lazily and read as
// slices once the game runs.
const EAGER_ARCHIVES = ['graphics.a', 'config.a', 'fonts.a', 'animations.a', 'rooms.a', 'sfx.a'];
const SAVE_DB = 'isaac-saves', SAVE_STORE = 'files';      // the pipeline's IndexedDB store (boot_web.mjs)

const canvas = $('canvas'), overlay = $('overlay'), playBtn = $('play'), statusEl = $('status'), streamingEl = $('streaming');
// opt-in chrome (round 51): ?stats=1 shows the live status line, ?saves=1 the
// saves button; the page is otherwise the game alone, and a click anywhere
// gives the canvas the keyboard
// Stage names, byte counts and machine details are opt-in instruments. The
// loader covers blank frames until a native cutscene, menu or room is ready.
const STATS = params.get('stats') === '1';
if (STATS) { $('fps').hidden = false; $('stages').hidden = false; overlay.classList.add('stats'); }
let moduleReady = false, bootReady = false, mainStarted = false, gameReady = false, audioOutput = null;
let errorShown = false, lastError = null, lastEnabledMods = null;
let coopHost = null, coopMenu = null, coopDismissedOnOnline = false, activeCoopGuest = null, savedGuestAudioGain = null;
const coopOpen = () => !!(coopMenu && coopMenu.isOpen());
const coopGuestActive = () => !!activeCoopGuest;
let sticksTag = null, touchControls = null, lastStill = false;
overlay.setAttribute('aria-busy', 'true');
$('bar').setAttribute('aria-label', 'Startup progress');
if (params.get('saves') === '1') $('saves-btn').hidden = false;
const pageInputTarget = (target) => target && (target.isContentEditable
  || (target.closest && target.closest('input, textarea, select, [data-touch-ui]')));
document.addEventListener('pointerdown', (ev) => { if (!$('saves').open && !coopGuestActive() && !pageInputTarget(ev.target)) canvas.focus(); });
// Fullscreen contains the game and touch controls, including letterbox controls.
const toggleFullscreen = async () => {
  if (document.fullscreenElement) { await document.exitFullscreen(); return false; }
  const main = canvas.closest('main');
  if (!main || !main.requestFullscreen) throw new Error('Fullscreen is not available in this browser.');
  await main.requestFullscreen();
  canvas.focus();
  return true;
};
// Escape is the game's own back key, and the browser takes it to leave
// fullscreen. Keyboard Lock is the sanctioned way to ask for it back: while
// fullscreen, the key reaches the page, and a HELD Escape still leaves, so the
// way out is still there. Chrome and Edge have it; elsewhere nothing changes.
document.addEventListener('fullscreenchange', () => {
  const kb = navigator.keyboard;
  if (!kb || !kb.lock) return;
  if (document.fullscreenElement) kb.lock(['Escape']).catch(() => {});
  else try { kb.unlock(); } catch { /* not held */ }
});
// The game's debug console, when it is open, takes every key as text: the page's own
// keys (F, N) must not act on a letter of a command (`goto s.default.1` has an f).
// Console is Game+0x68d78 and its state its first dword -- 0 closed, 1 opening, 2 open,
// 4 closing (docs/recomp-architecture.md, "The way in without WM_CHAR"; the same
// offsets explore.mjs drives it by). Two reads of guest memory, on an F or N press only.
const GAME_PTR = 0x00c71678, CONSOLE_OFF = 0x68d78;
const consoleOpen = () => {
  const G = window.isaacGuest;
  if (!G) return false;
  try { const game = G.u32(GAME_PTR); return !!game && G.u32(game + CONSOLE_OFF) !== 0; } catch { return false; }
};
window.isaacConsoleOpen = consoleOpen;                    // the drivers look at it
window.addEventListener('keydown', (ev) => {
  if (pageInputTarget(ev.target)) return;
  if ((ev.code === 'KeyF' || ev.code === 'KeyN') && consoleOpen()) return;
  if (ev.code === 'KeyF' && !ev.repeat && !ev.ctrlKey && !ev.altKey && !ev.metaKey && !$('saves').open && !coopOpen() && !coopGuestActive() && !(window.isaacEditFileMenu && window.isaacEditFileMenu.isOpen())
    && !(window.isaacModsMenu && window.isaacModsMenu.isOpen())) toggleFullscreen().catch(() => {});
  // N flips the FPS readout (round 52c-e; unbound in the game's default keys); the key still reaches the game
  if (ev.code === 'KeyN' && !ev.repeat && !ev.ctrlKey && !ev.altKey && !ev.metaKey && !$('saves').open && !coopOpen() && !coopGuestActive() && window.isaacEditFileMenu && !window.isaacEditFileMenu.isOpen()
    && !(window.isaacModsMenu && window.isaacModsMenu.isOpen())) window.isaacEditFileMenu.toggleFps();
});
const mb = (n) => (n / 1048576).toFixed(1);
const fmtBytes = (n) => n >= 1048576 ? `${mb(n)} MB` : n >= 1024 ? `${(n / 1024).toFixed(0)} KB` : `${n} B`;

// ---- the loading screen -------------------------------------------------------
const stages = {
  module: { total: 0, received: 0, done: false },
  image: { total: 0, received: 0, done: false },
  archives: { total: 0, received: 0, done: false },
  // round 78: a chunked build fetches the same bytes out of three dozen files.
  // Counted here, and the row stays hidden on a build with no chunks.
  chunks: { total: 0, received: 0, done: false, unit: 'count' },
  boot: { total: 1, received: 0, done: false },
};
let renderQueued = false;
function render() {
  if (renderQueued) return;
  renderQueued = true;
  requestAnimationFrame(() => {
    renderQueued = false;
    for (const [name, s] of Object.entries(stages)) {
      const p = $(`p-${name}`), b = $(`b-${name}`), n = $(`n-${name}`);
      if (!p || !b || !n) continue;
      if (s.unit === 'count' && !s.total) { p.hidden = n.hidden = b.hidden = true; continue; }
      if (s.unit === 'count') p.hidden = n.hidden = b.hidden = false;
      if (s.total) { p.max = s.total; p.value = s.done ? s.total : Math.min(s.received, s.total); }
      else if (s.done) { p.max = 1; p.value = 1; } else p.removeAttribute('value');
      b.textContent = name === 'boot' ? (s.done ? 'done' : s.received ? 'running' : '')
        : s.unit === 'count' ? `${s.received} / ${s.total}`
        : s.total ? `${mb(s.done ? s.total : s.received)} / ${mb(s.total)} MB` : (s.received ? `${mb(s.received)} MB` : '');
      n.className = 'name' + (s.done ? ' done' : s.received ? ' active' : '');
    }
    renderProgress();
  });
}
// A first visit spends most of its wait after the module has started: the boot
// reads archive windows as it needs them, and a build that ships its boot trail
// names exactly those (measured on tboi.online: 177 windows, 175.1 MB read, the
// trail's 177 windows and 175.1 MB). With the trail, the whole bar is bytes --
// the startup download, then the boot's reads -- plus a little for the two
// steps that are work rather than download. Without one, the boot shows activity.
function trailBytes() {
  try {
    const t = window.__isaacPortableData && window.__isaacPortableData.trail;
    return Array.isArray(t) ? t.reduce((sum, w) => sum + (Number(w && w[2]) || 0), 0) : 0;
  } catch { return 0; }
}
function startupPercent({ delivered, deliveredTotal, read, trail, moduleReady, bootReady, gameReady }) {
  if (gameReady) return 100;
  const bytes = deliveredTotal + trail;
  const share = bytes > 0 ? (Math.min(delivered, deliveredTotal) + Math.min(read, trail)) / bytes : 0;
  return Math.min(99, Math.floor(100 * (0.9 * share + 0.05 * Number(!!moduleReady) + 0.05 * Number(!!bootReady))));
}
let progressShown = 0;
function renderProgress() {
  const bar = $('bar'), fill = $('bar-fill'), percentage = $('percentage');
  const trail = trailBytes();
  const stats = trail && typeof window.isaacLazyStats === 'function' ? window.isaacLazyStats() : null;
  if (trail && !errorShown) return renderMeasured(bar, fill, percentage, trail, stats);
  const indeterminate = mainStarted && !gameReady && !errorShown && !window.isaacDone;
  bar.classList.toggle('indeterminate', indeterminate);
  percentage.hidden = indeterminate;
  if (indeterminate) {
    fill.style.width = '';
    bar.removeAttribute('aria-valuenow');
    bar.setAttribute('aria-valuetext', 'Initializing game');
    return;
  }
  // Measured preparation covers bootstrap delivery, WebAssembly instantiation
  // and filesystem/CRT setup. Native initialization has no measurable remainder;
  // show activity until the existing stable-readiness gate completes startup.
  // Background archives do not count toward preparation.
  const download = portable && typeof portable.progress === 'function' ? portable.progress('boot') : null;
  let total = 0, received = 0;
  if (download) { total = download.total; received = download.received; }
  else for (const name of ['module', 'image', 'archives']) {
    const s = stages[name];
    total += s.total;
    received += Math.min(s.received, s.total);
  }
  const delivered = total ? Math.max(0, Math.min(1, received / total)) : download ? 1 : 0;
  const pct = gameReady ? 100 : Math.floor(25 * (delivered + Number(moduleReady) + Number(bootReady)));
  const text = `${pct}%`;
  fill.style.width = text;
  bar.setAttribute('aria-valuenow', String(pct));
  bar.setAttribute('aria-valuetext', `${text} startup complete`);
  percentage.textContent = text;
  // Each 50x18 cell is a pre-rendered label in the game's Team Meat 16-bold.
  percentage.style.backgroundPosition = `${-pct * 50}px 0px`;
}
// The bar with a trail: never indeterminate, never backwards.
function renderMeasured(bar, fill, percentage, trail, stats) {
  const download = portable && typeof portable.progress === 'function' ? portable.progress('boot') : null;
  let total = 0, received = 0;
  if (download) { total = download.total; received = download.received; }
  else for (const name of ['module', 'image', 'archives']) { total += stages[name].total; received += Math.min(stages[name].received, stages[name].total); }
  const pct = Math.max(progressShown, startupPercent({ delivered: received, deliveredTotal: total, read: stats ? stats.windowBytes : 0,
    trail, moduleReady, bootReady, gameReady }));
  progressShown = pct;
  bar.classList.remove('indeterminate');
  percentage.hidden = false;
  const text = `${pct}%`;
  fill.style.width = text;
  bar.setAttribute('aria-valuenow', String(pct));
  bar.setAttribute('aria-valuetext', `${text} startup complete`);
  percentage.textContent = text;
  percentage.style.backgroundPosition = `${-pct * 50}px 0px`;
}
// Technical preparation details are visible only with ?stats=1.
function setStatus(text, detail) {
  const next = STATS ? (detail || text)
    : gameReady || overlay.classList.contains('ready-to-play') ? '' : 'Loading...';
  const nextTitle = STATS ? (detail || text) : '';
  if (statusEl.textContent !== next) statusEl.textContent = next;
  if (statusEl.title !== nextTitle) statusEl.title = nextTitle;
}

// ---- the portable provider (round 70) ----------------------------------------
// A build with no server sets window.isaacPortable before this module runs: it
// carries the manifest and the index, and answers a window either with a URL (the
// chunked build, so the reader Worker still fetches in parallel) or with bytes (the
// single-file build, which has them inline). Absent, everything below is unchanged.
const portable = (typeof window !== 'undefined' && window.isaacPortable) || null;

// Wire basic error-panel buttons before the capability check so an early
// unsupported-browser notice has working Reload / Copy log / Dismiss controls.
if ($('copylog-btn')) $('copylog-btn').addEventListener('click', () => {
  const text = (window.isaacLog || []).join('\n');
  const done = () => { $('copylog-btn').textContent = 'Copied'; };
  if (navigator.clipboard && navigator.clipboard.writeText) navigator.clipboard.writeText(text).then(done, () => {});
});
if ($('reload-btn')) $('reload-btn').addEventListener('click', () => location.reload());
if ($('dismiss-btn')) $('dismiss-btn').addEventListener('click', () => { $('error').hidden = true; });

// Check actual APIs before starting the pipeline, not browser names or versions.
// The native engine still requires JSPI and a WebGL 2 context.
let runtimeError = '';
let gpuRenderer = 'gpu?';   // read off the probe context below, for the frame-rate line's machine note
if (typeof WebAssembly === 'undefined' || typeof WebAssembly.Suspending !== 'function'
  || typeof WebAssembly.promising !== 'function') {
  runtimeError = 'This game requires WebAssembly JavaScript Promise Integration (JSPI), which this browser does not support yet (iOS 18 Safari does not support JSPI). Use Chrome 137+, Edge 137+, Firefox 153+, or Safari 27 / iOS 27+.';
} else {
  let gl = null;
  try { gl = document.createElement('canvas').getContext('webgl2'); } catch { /* unsupported or disabled */ }
  if (!gl) runtimeError = 'WebGL 2 is unavailable. Enable hardware graphics acceleration or use a browser and device that support WebGL 2.';
  else {
    try {
      const ext = gl.getExtension('WEBGL_debug_renderer_info');
      if (ext) gpuRenderer = gl.getParameter(ext.UNMASKED_RENDERER_WEBGL);
    } catch { /* the renderer string is only a note */ }
    const lose = gl.getExtension('WEBGL_lose_context');
    if (lose) lose.loseContext();
  }
}
if (runtimeError) {
  if (window.__isaacPortableData) window.__isaacPortableData.onProgress = null;
  for (const id of ['bar', 'percentage', 'loader-isaac', 'status']) { const el = $(id); if (el) el.hidden = true; }
  showError('Browser not supported', runtimeError, false, { unsupported: true });
  return;
}
if (portable && typeof portable.progress === 'function' && window.__isaacPortableData)
  window.__isaacPortableData.onProgress = render;

// ---- Issue #48: self-updating Service Worker for offline fresh navigation ----
function shouldRegisterServiceWorker(loc) {
  if (!loc) return false;
  const proto = String(loc.protocol || '').toLowerCase();
  const host = String(loc.hostname || '').toLowerCase();
  if (proto === 'file:' || proto === 'about:' || proto === 'blob:' || proto === 'data:') return false;
  if (host === 'cdn.jsdelivr.net' || host.endsWith('.jsdelivr.net')) return false;
  if (proto === 'https:') return !!host;
  if (proto === 'http:') return host === 'localhost' || host === '127.0.0.1' || host === '[::1]';
  return false;
}
if (typeof window !== 'undefined') window.isaacShouldRegisterSw = shouldRegisterServiceWorker;

function registerOfflineServiceWorker() {
  try {
    if (typeof navigator === 'undefined' || !navigator || !navigator.serviceWorker
      || typeof navigator.serviceWorker.register !== 'function') return;
    if (!shouldRegisterServiceWorker(location)) return;
    if (params.get('sw') === '0') return;
    const swUrl = new URL('./sw.js', document.baseURI);
    if (location.origin && swUrl.origin !== location.origin) return;
    let synced = false;
    const syncPayload = () => {
      if (synced) return;
      const ctrl = navigator.serviceWorker.controller;
      if (!ctrl || typeof ctrl.postMessage !== 'function') return;
      synced = true;
      const pdata = typeof window !== 'undefined' && window.__isaacPortableData;
      const activeBases = [];
      const warmUrls = [];
      const probeUrls = [];
      if (pdata && Array.isArray(pdata.streams)) {
        for (let s = 0; s < pdata.streams.length; s++) {
          const st = pdata.streams[s];
          const base = st && (st.base || pdata.base);
          if (!base) continue;
          try {
            const resolved = new URL(base.replace(/\/+$/, '') + '/', document.baseURI).href;
            if (!activeBases.includes(resolved)) activeBases.push(resolved);
            if (st.gz && Array.isArray(st.stored)) {
              for (let i = 0; i < st.stored.length; i++) {
                const v = st.v && st.v[i];
                warmUrls.push(resolved + st.tag + i + '.bin' + (v ? '?v=' + v : ''));
              }
            } else if (!st.gz && Array.isArray(st.stored) && st.stored.length && portable && portable.ranges && portable.ranges()) {
              const n = st.stored.length;
              const picks = [0, Math.floor(n / 3), Math.floor((2 * n) / 3), n - 1]
                .filter((val, idx, arr) => val >= 0 && val < n && arr.indexOf(val) === idx);
              for (const i of picks) {
                const v = st.v && st.v[i];
                const u = resolved + st.tag + i + '.bin' + (v ? '?v=' + v : '');
                probeUrls.push({ url: u, start: 0, end: 1023 }, { url: u, start: 512, end: 1535 });
              }
            }
          } catch { /* ignore invalid base */ }
        }
      }
      try {
        ctrl.postMessage({
          type: 'ISAAC_SYNC',
          shellUrl: location.href,
          activeBases,
          warmUrls,
          probeUrls,
        });
      } catch { /* SW gone */ }
    };
    const scheduleSync = () => {
      const readyP = portable && portable.ready ? portable.ready.catch(() => {}) : Promise.resolve();
      readyP.then(() => {
        if (typeof navigator !== 'undefined' && navigator.onLine === false) return;
        syncPayload();
      });
    };
    if (typeof navigator.serviceWorker.addEventListener === 'function') {
      navigator.serviceWorker.addEventListener('controllerchange', scheduleSync, { once: true });
    }
    navigator.serviceWorker.register(swUrl.href, { updateViaCache: 'none' }).then((reg) => {
      if (!reg) return;
      if (reg.waiting && typeof reg.waiting.postMessage === 'function') {
        try { reg.waiting.postMessage({ type: 'SKIP_WAITING' }); } catch { /* ignore */ }
      }
      if (typeof reg.addEventListener === 'function') {
        reg.addEventListener('updatefound', () => {
          const nw = reg.installing;
          if (!nw || typeof nw.addEventListener !== 'function') return;
          nw.addEventListener('statechange', () => {
            if (nw.state === 'installed' && navigator.serviceWorker.controller) {
              try { nw.postMessage({ type: 'SKIP_WAITING' }); } catch { /* ignore */ }
            }
          });
        });
      }
      if (navigator.serviceWorker.controller) scheduleSync();
      else if (navigator.serviceWorker.ready && typeof navigator.serviceWorker.ready.then === 'function') {
        navigator.serviceWorker.ready.then(scheduleSync).catch(() => {});
      }
    }).catch(() => { /* SW unavailable or blocked */ });
  } catch { /* zero errors when Service Worker API is unavailable */ }
}
registerOfflineServiceWorker();

// ---- manifest + index: the totals, the versions ------------------------------
let manifest = null;
if (portable) manifest = portable.manifest || null;
else try { manifest = await (await fetch(`${ROOT}/dist.json`, { cache: 'no-cache' })).json(); } catch { manifest = null; }
const fileInfo = new Map((manifest && manifest.files || []).map((f) => [f.path, f]));
const sizeOf = (rel) => { const f = fileInfo.get(rel); return f ? f.size : 0; };
const versionOf = (rel) => { const f = fileInfo.get(rel); return f && f.sha256 ? f.sha256.slice(0, 16) : null; };
// a pipeline URL ('/instance/x?off=1&len=2') -> the served URL under this page's directory, versioned
function rewrite(url) {
  const [path, query] = url.split('?');
  const rel = path.replace(/^\//, '');
  const v = versionOf(rel);
  const q = (query ? query + '&' : '') + (v && !/(^|&)v=/.test(query || '') ? `v=${v}` : '');
  return `${ROOT}/${rel}${q ? '?' + q.replace(/&$/, '') : ''}`;
}
let indexBytes = null, index = [];
if (portable) {
  index = portable.index || [];
  indexBytes = new TextEncoder().encode(JSON.stringify(index));
} else try {
  indexBytes = new Uint8Array(await (await fetch(rewrite('/instance_index.json'), { cache: 'no-cache' })).arrayBuffer());
  index = JSON.parse(new TextDecoder().decode(indexBytes));
} catch (e) { setStatus('loading', `instance_index.json: ${e.message}`); }
const indexSize = new Map(index.map((e) => [e.p, e.s]));
stages.module.total = sizeOf('boot.wasm');
stages.image.total = sizeOf('isaac.segs.bin');
stages.archives.total = EAGER_ARCHIVES.reduce((s, n) => s + (indexSize.get(`resources/packed/${n}`) || 0), 0)
  + index.filter((e) => e.p.startsWith('resources/scripts/')).reduce((s, e) => s + e.s, 0);
const stageFor = (rel) => rel === 'isaac.segs.bin' ? stages.image
  : rel.startsWith('instance/resources/packed/') || rel.startsWith('instance/resources/scripts/') ? stages.archives : null;
render();
if (portable) setStatus(portable.status || 'loading');
else if (location.protocol === 'file:') setStatus('needs a server', 'this page needs a server (node scripts/recomp/web/serve_dist.mjs <dist>): the game reads its archives as byte slices');
else setStatus('loading', manifest ? null : 'no dist.json: sizes unknown');

// ---- the hooks -----------------------------------------------------------------
let streamed = 0, streamedRequests = 0;
const hooks = {};
hooks.params = pageDefaults;
if (portable && typeof portable.recordDownload === 'function')
  hooks.onDownload = (url, from, to) => portable.recordDownload(url, from, to);
// Called before the output is connected, including delayed audio initialization
// and context recreation. Only the destination is muted; the mixer stays live.
// Round 107: a packed mod's file the game has waited on for a moment (boot_web.mjs:
// its pack is being fetched) is said in a corner, so a pause is not taken for a hang.
let packWaitEl = null;
hooks.onModPackWait = (waiting) => {
  if (!packWaitEl) {
    if (!waiting) return;
    packWaitEl = document.createElement('div');
    packWaitEl.id = 'modpack-wait';
    packWaitEl.textContent = 'Loading mod files...';
    packWaitEl.style.cssText = 'position:fixed;left:12px;bottom:12px;z-index:30;padding:4px 10px;border-radius:4px;'
      + 'background:rgba(0,0,0,.7);color:#eee;font:13px/1.4 sans-serif;pointer-events:none';
    document.body.appendChild(packWaitEl);
  }
  packWaitEl.hidden = !waiting;
};
hooks.onAudioReady = (A) => {
  audioOutput = A.outputGain;
  audioOutput.gain.value = gameReady && !document.hidden && !coopGuestActive() ? 1 : 0;
  if (coopHost && typeof coopHost.syncAudio === 'function') coopHost.syncAudio();
};
// a single-file build answers with bytes, not URLs: the reader Worker would have
// nothing to fetch, so it is not started
hooks.noReader = !!(portable && !portable.urlFor);
// Chunk counts remain an opt-in diagnostic, separate from stored-byte progress.
if (portable && portable.chunks) {
  stages.chunks.total = portable.chunks;
  // round 82: the grid is an instrument. It used to be shown here, which put all
  // five rows and their byte counts back on the loading screen of every chunked
  // build -- the one build that is not a development one.
  render();
  window.__isaacPortableData.onChunk = (got, total) => {
    stages.chunks.received = got;
    stages.chunks.total = total || stages.chunks.total;
    stages.chunks.done = got >= stages.chunks.total;
    if (!gameReady)
      setStatus('loading', `${got} / ${stages.chunks.total} chunk(s) fetched`);
    render();
  };
}
// a chunked build asks its host whether it does byte ranges before the first read:
// without them a 1 MiB window would drag a whole chunk behind it
if (portable && portable.ready) {
  try { await portable.ready; } catch (e) { throw new Error(`portable chunks: ${e && e.message || e}`); }
  // round 78: a host whose byte ranges cannot be trusted (jsDelivr answers 206
  // with the wrong bytes) must not be asked for a range. The Worker is the
  // thing that sends Range, so it stays off and every window is a whole GET.
  if (portable.ranges && !portable.ranges()) {
    hooks.noReader = true;
    const why = portable.rangesWhy && portable.rangesWhy();
    if (why) console.warn(`[isaac] byte ranges are off: ${why}. Whole chunks instead.`);
  }
}
// the reads once the engine runs, when there is no Worker to make them
hooks.preadBytes = portable ? (rel, off, len) => portable.bytesFor(rel, off, len) : null;
hooks.trail = (portable && portable.trail) || null;
// the windows a first run reads, when the build ships them (boot_web.mjs, the run's trail)
hooks.runTrail = (typeof window !== 'undefined' && window.__isaacPortableData && Array.isArray(window.__isaacPortableData.runTrail))
  ? window.__isaacPortableData.runTrail : null;
hooks.chunkKey = (portable && portable.key) || null;
const partsOf = (url) => {
  const [path, query] = url.split('?');
  const q = new URLSearchParams(query || '');
  const off = q.has('off') ? Number(q.get('off')) : 0;
  const rel = path.replace(/^\//, '');
  const inInstance = rel.startsWith('instance/');
  return { rel: inInstance ? rel.slice('instance/'.length) : rel, inInstance,
           off, len: q.has('len') ? Number(q.get('len')) : 0 };
};
hooks.url = (url) => {
  // the windowed reads once the game runs: count what the engine streams
  const m = /[?&]len=(\d+)/.exec(url);
  if (m) streamed += Number(m[1]); else { const rel = url.split('?')[0].replace(/^\/instance\//, ''); streamed += indexSize.get(rel) || 0; }
  streamedRequests += 1;
  if (portable) {
    // a portable build has no server behind it: for a window the provider either
    // gives a URL or says null, and the caller reads the bytes instead. Anything
    // else (there is only the shipped trail, which a portable build carries inline)
    // keeps the served spelling so nothing downstream sees a surprise.
    const { rel, off, len } = partsOf(url);
    if (len) return (portable.urlFor && portable.urlFor(rel, off, len)) || null;
  }
  return rewrite(url);
};
hooks.fetchBytes = async (url) => {
  const rel = url.split('?')[0].replace(/^\//, '');
  if (rel === 'instance_index.json' && indexBytes) return indexBytes;
  if (portable) {
    const q = partsOf(url);
    const bytes = await portable.bytesFor(q.rel, q.off, q.len);
    if (bytes) {
      const st0 = stageFor(rel);
      if (st0) { st0.received += bytes.length; render(); }
      return bytes;
    }
  }
  const st = stageFor(rel);
  const res = await fetch(rewrite(url));
  if (!res.ok) throw new Error(`${url}: HTTP ${res.status}`);
  const expected = rel.startsWith('instance/') ? (indexSize.get(rel.slice('instance/'.length)) || 0) : sizeOf(rel);
  const chunks = [];
  let got = 0;
  const reader = res.body.getReader();
  for (;;) {
    const { done, value } = await reader.read();
    if (done) break;
    chunks.push(value); got += value.length;
    if (st) { st.received += value.length; render(); }
  }
  const out = new Uint8Array(got);
  let o = 0;
  for (const c of chunks) { out.set(c, o); o += c.length; }
  if (expected && got !== expected) console.warn(`${rel}: ${got} bytes, the index says ${expected}`);
  return out;
};
function lowRamTier() {
  return effectiveLowRamTier(params.get('ISAAC_LOW_RAM'));
}
function moduleImportsMemory(mod) {
  try {
    return !!(mod && typeof WebAssembly !== 'undefined' && typeof WebAssembly.Module === 'function'
      && typeof WebAssembly.Module.imports === 'function'
      && WebAssembly.Module.imports(mod).some((imp) => imp && imp.kind === 'memory'));
  } catch { return false; }
}
function createAdaptiveWasmMemory() {
  const tier = lowRamTier();
  const lowRam = tier >= 1;
  // R39/R42 (#41/#52): cascade every tier smoothly all the way down to
  // 128/128 MiB (2048/2048 pages, the exact module min) so 4 GB ARM Chromebooks
  // and 2 GB Android tablets with constrained 32-bit VA space never OOM on
  // WebAssembly.Memory(), while desktop (> 4 GB) stays at 384/2047 MiB.
  const lowTail = [
    { initial: 2560, maximum: 8192 },  // 160 / 512 MiB
    { initial: 2304, maximum: 6144 },  // 144 / 384 MiB
    { initial: 2048, maximum: 5120 },  // 128 / 320 MiB
    { initial: 2048, maximum: 4096 },  // 128 / 256 MiB
    { initial: 2048, maximum: 3584 },  // 128 / 224 MiB
    { initial: 2048, maximum: 3072 },  // 128 / 192 MiB
    { initial: 2048, maximum: 2560 },  // 128 / 160 MiB
    { initial: 2048, maximum: 2304 },  // 128 / 144 MiB
    { initial: 2048, maximum: 2048 },  // 128 / 128 MiB
  ];
  const tiers = tier >= 2
    ? lowTail
    : tier === 1
      ? [{ initial: 2560, maximum: 12288 }, ...lowTail]
      : [{ initial: 6144, maximum: 32767 }, { initial: 3584, maximum: 16384 }, { initial: 3072, maximum: 12288 }, ...lowTail];
  let lastErr = null;
  for (let i = 0; i < tiers.length; i++) {
    const t = tiers[i];
    try {
      const mem = new WebAssembly.Memory(t);
      const maxMiB = Math.floor(t.maximum / 16);
      const effTier = effectiveLowRamTier(params.get('ISAAC_LOW_RAM'), { maximumMiB: maxMiB });
      window.isaacWasmMemoryStats = {
        initialPages: t.initial, maximumPages: t.maximum,
        initialMiB: t.initial / 16, maximumMiB: maxMiB,
        lowRam: lowRam || effTier >= 1, lowRamTier: effTier, retries: i,
      };
      return mem;
    } catch (e) {
      lastErr = e;
      const msg = (e && e.message) ? String(e.message) : '';
      const retryable = e instanceof RangeError || (e && e.name === 'RangeError') || /could not allocate|out of memory/i.test(msg);
      if (!retryable) throw e;
    }
  }
  const hi = tiers[0], lo = tiers[tiers.length - 1];
  const baseMsg = (lastErr && lastErr.message) || 'WebAssembly.Memory allocation failed';
  throw new RangeError(`${baseMsg} (tried ${hi.initial / 16}/${Math.floor(hi.maximum / 16)} down to ${lo.initial / 16}/${Math.floor(lo.maximum / 16)} MiB; try closing other tabs and reloading)`);
}
let compiledWasm = null;
async function compilePortableWasm() {
  const st = stages.module;
  st.received = 0; render();
  if (typeof portable.streamFor === 'function' && typeof WebAssembly.compileStreaming === 'function' && typeof Response === 'function') {
    const stream = portable.streamFor('boot.wasm');
    if (stream) {
      try {
        const mod = await WebAssembly.compileStreaming(new Response(stream, { headers: { 'Content-Type': 'application/wasm' } }));
        st.received = st.total || st.received; st.done = true; render();
        window.isaacWasmStreamed = true;
        return mod;
      } catch (streamErr) {
        // Issue #36: Blink collapses ReadableStream pull() failures into an opaque
        // "Network error: Failed to read from a ReadableStream." message; log the
        // real underlying provider error and fall back to buffered compile.
        const detail = (portable && portable.lastStreamError) || (streamErr && streamErr.message) || String(streamErr);
        console.warn(`[wasm] streaming compile failed (${detail}); falling back to buffered compile`);
        if (Array.isArray(window.isaacLog)) window.isaacLog.push(`[wasm] streaming compile failed: ${detail}`);
      }
    }
  }
  if (typeof WebAssembly.compile === 'function') {
    let bytes = await portable.bytesFor('boot.wasm', 0, 0);
    st.received = bytes.length; st.done = true; render();
    const mod = await WebAssembly.compile(bytes);
    try { if (bytes.buffer && typeof bytes.buffer.transfer === 'function' && !bytes.buffer.detached) bytes.buffer.transfer(0); } catch { /* GC reclaims */ }
    bytes = null;
    window.isaacWasmStreamed = false;
    return mod;
  }
  return null;
}
hooks.prepareWasm = async (cfg) => {
  if (!portable) return;
  try {
    // Issue #52: reserve contiguous WebAssembly.Memory BEFORE compiling the
    // 45 MB boot.wasm so Liftoff machine-code buffers cannot fragment constrained
    // 32-bit ChromeOS / Android virtual address space first.
    let preMem = null;
    if (!cfg.wasmMemory && typeof WebAssembly.Memory === 'function') {
      preMem = createAdaptiveWasmMemory();
    }
    compiledWasm = await compilePortableWasm();
    if (compiledWasm && !cfg.wasmMemory && preMem && moduleImportsMemory(compiledWasm)) {
      cfg.wasmMemory = preMem;
    } else if (compiledWasm && !cfg.wasmMemory && typeof WebAssembly.Memory === 'function' && moduleImportsMemory(compiledWasm)) {
      cfg.wasmMemory = createAdaptiveWasmMemory();
    } else if (preMem && (!compiledWasm || !moduleImportsMemory(compiledWasm))) {
      preMem = null;
    }
    const tier = lowRamTier();
    if (cfg.ENV) cfg.ENV.ISAAC_LOW_RAM = String(tier);
    portable.setLowRamTier?.(tier);
    syncAmbient();
  } catch (e) {
    const rawMsg = (e && e.message) || String(e);
    const detail = /Failed to read from a ReadableStream/i.test(rawMsg) && portable && portable.lastStreamError
      ? portable.lastStreamError : rawMsg;
    showError('The module failed to load', detail);
    throw e;
  }
};
hooks.instantiateWasm = (info, receive) => {
  (async () => {
    const st = stages.module;
    if (compiledWasm) {
      const mod = compiledWasm;
      compiledWasm = null;
      const res = await WebAssembly.instantiate(mod, info);
      const instance = res && res.instance ? res.instance : res;
      moduleReady = true; st.done = true; render();
      setStatus('loading');
      receive(instance, mod);
      return;
    }
    st.received = 0; render();
    if (portable) {
      // Stream-compile when available so no 45 MB contiguous Uint8Array is allocated
      // (#33), and detach bytes before WebAssembly.instantiate allocates linear memory (#34).
      const mod = await compilePortableWasm();
      if (mod) {
        if (info && info.env && !info.env.memory && typeof WebAssembly.Memory === 'function' && moduleImportsMemory(mod)) {
          info.env.memory = createAdaptiveWasmMemory();
        }
        const res = await WebAssembly.instantiate(mod, info);
        const instance = res && res.instance ? res.instance : res;
        moduleReady = true; render();
        setStatus('loading');
        receive(instance, mod);
        return;
      }
      const bytes = await portable.bytesFor('boot.wasm', 0, 0);
      st.received = bytes.length; st.done = true; render();
      const { instance, module } = await WebAssembly.instantiate(bytes, info);
      moduleReady = true; render();
      setStatus('loading');
      receive(instance, module);
      return;
    }
    const res = await fetch(rewrite('/boot.wasm'));
    if (!res.ok) throw new Error(`boot.wasm: HTTP ${res.status}`);
    // Round 40: the fetch's own Response goes to instantiateStreaming. V8 keeps
    // the optimised machine code of a module in the HTTP cache entry of the
    // response it was compiled from (a cacheable URL, >= 128 KB, streaming);
    // a synthetic `new Response(stream)` has no cache entry, so every visit
    // compiled 50 MB with the baseline tier and ran slower for minutes while
    // the optimiser caught up. The progress bar reads a clone of the body.
    const counted = res.clone().body.getReader();
    (async () => {
      for (;;) {
        const { done, value } = await counted.read();
        if (done) return;
        st.received += value.length; render();
      }
    })().catch(() => {});
    const { instance, module } = await WebAssembly.instantiateStreaming(res, info);
    moduleReady = true; st.done = true; render();
    setStatus('loading');
    receive(instance, module);
  })().catch((e) => showError('The module failed to load', e.message));
  return {};
};
// Only presentation and menu sampling use this. Readiness and save flushing
// must keep working while the tab is hidden.
function visibleInterval(fn, ms, resume, enabled = true) {
  let timer = null;
  const sync = () => {
    if (!enabled || document.hidden) {
      if (timer != null) clearInterval(timer);
      timer = null;
    } else if (timer === null) {
      if (resume) resume();
      timer = setInterval(fn, ms);
    }
  };
  document.addEventListener('visibilitychange', sync);
  sync();
  return (active) => { enabled = active; sync(); };
}

let moduleRef = null;
hooks.beforeMain = (m) => new Promise((resolve) => {
  bootReady = true;
  if (portable && typeof portable.startPrefetch === 'function') portable.startPrefetch();
  moduleRef = m;
  stages.boot.done = true; render();
  const start = () => {
    unlockAudio(m);
    mainStarted = true;
    overlay.hidden = false;
    overlay.classList.remove('ready-to-play');
    overlay.classList.add('preparing');
    overlay.setAttribute('aria-busy', 'true');
    playBtn.hidden = true;
    $('stages').hidden = true;
    streamingEl.hidden = !STATS;
    updateStreaming();
    setStatus('Loading...');
    renderProgress();
    resolve();
    // Round 46: a frame-rate readout in the status line once the engine runs --
    // the host's frame counter sampled each second, the median of the last
    // ten -- so a test on the target machine reports numbers without tooling.
    let last = window.isaacFrame || 0, lastT = performance.now(), first = true;
    let lastNoRaf = 0;   // round 49: frames the yield ticked on its timer (no animation frames)
    const recent = [];
    const readout = {};   // the game's speed beside the frame count (menu_overlay.mjs, sampleReadout)
    // the machine, once: cores, memory (Chrome rounds it), the GPU renderer --
    // what a report from the target has to say alongside the frame rate
    // Round 107: the renderer comes from the start-up probe's own context. Asking
    // #canvas here created the game's context before the engine did, with the
    // browser's default attributes (antialias and alpha on, no stencil, no
    // preserved drawing buffer), and the engine's own request was then ignored.
    const machine = ` -- ${navigator.hardwareConcurrency || '?'} cores, ${navigator.deviceMemory || '?'} GB, ${gpuRenderer}`;
    const fpsEl = $('fps');
    visibleInterval(() => {
      const f = window.isaacFrame || 0, t = performance.now();
      if (f <= 0) return;
      const nr = window.isaacYieldNoRaf || 0, nrDelta = nr - lastNoRaf; lastNoRaf = nr;
      const fps = (f - last) * 1000 / Math.max(1, t - lastT);
      last = f; lastT = t;
      if (first) { first = false; render(); }
      // the game's logic counter (Game+0x264f8): 30 a second at full speed, whatever the frame count says
      let ticks = null;
      try { const G = window.isaacGuest, game = G && G.u32(0x00c71678); if (game) ticks = G.u32(game + 0x264f8); } catch { /* the guest is not up */ }
      const { speed } = sampleReadout(readout, { frames: f, ticks, ms: t });
      if (STATS) {
        recent.push(fps); if (recent.length > 10) recent.shift();
        const med = [...recent].sort((a, b) => a - b)[Math.floor(recent.length / 2)];
        const note = document.hidden ? ' -- paused while hidden' : (nrDelta > 0 ? ` -- no animation frames (${nrDelta} timer tick(s) this second: occluded?)` : '');
        const slow = speed == null ? '' : `, the game at ${Math.round(speed * 100)}% speed`;
        const line = `${fps.toFixed(0)} fps${slow} (median of the last ${recent.length} s: ${med.toFixed(0)}) -- frame ${f}${note}`;
        if (gameReady) setStatus('running', line + machine);
        fpsEl.textContent = line; fpsEl.title = line + machine;   // the header's, live during play
      }
      editMenu.setFps(fps, speed);                                                          // the in-game FPS VIEWER, when on
    }, 1000, () => {
      last = window.isaacFrame || 0; lastT = performance.now();
      lastNoRaf = window.isaacYieldNoRaf || 0;
      readout.ms = null; readout.low = false;
    });
    watchScreen();
  };
  if (AUTOPLAY) { start(); return; }
  overlay.classList.add('ready-to-play');
  overlay.setAttribute('aria-busy', 'false');
  setStatus('');
  playBtn.hidden = false;
  playBtn.focus();
  playBtn.addEventListener('click', start, { once: true });
});
const FATAL_LOG = /^\s*TRAP in |^RESULT: aborted|module instantiation failed|lazy (read|pread) FAILED/;
hooks.onLog = (line) => {
  if (!line) return;
  if (line.charCodeAt(0) === 61 && line.startsWith('=== ')) {
    const name = line.slice(4, -4);
    if (name === 'layout') { stages.image.done = true; }
    else if (name === 'host boot (IAT + TEB + TLS + _initterm)') { stages.archives.done = true; stages.boot.received = 1; }
    else if (name.startsWith('main @')) { stages.boot.done = true; }
    // the engine's own stage names are the detail, not the line
    setStatus('loading', name);
    render();
    return;
  }
  if (!stages.boot.done && line.indexOf('isaac_boot_init -> ') >= 0 && /^\s*isaac_boot_init -> /.test(line)) { stages.boot.done = true; render(); }
  if ((line.indexOf('TRAP') >= 0 || line.indexOf('RESULT') >= 0 || line.indexOf('failed') >= 0 || line.indexOf('FAILED') >= 0) && FATAL_LOG.test(line)) showError('The module stopped', line.trim());
};
window.isaacPageHooks = hooks;

// The click is the user gesture: an AudioContext created inside it starts
// running, so the AL shim's lazily created context (host_audio_web.c) is
// created here first, and resumed if the browser still has it suspended.
function unlockAudio(m, focus = true) {
  try {
    const C = window.AudioContext || window.webkitAudioContext;
    if (!C) return;
    if (!m.isaacAudio) m.isaacAudio = { ctx: null, buffers: new Map(), sources: new Map() };
    if (!m.isaacAudio.ctx) m.isaacAudio.ctx = new C();
    if (m.isaacAudio.ctx.state === 'suspended') m.isaacAudio.ctx.resume();
    if (coopHost && typeof coopHost.syncAudio === 'function') coopHost.syncAudio();
  } catch (e) { /* audio never blocks the game */ }
  if (focus) canvas.focus();
}

// ---- the error / ended panel ----------------------------------------------------
// Issue #42: distinguish offline/network load failures from mod crashes so an
// offline launch never blames mods or shows "Reload without mods".
function isOfflineError(title, text) {
  const s = `${title || ''} ${text || ''}`;
  if (/lazy (?:read|pread) FAILED/i.test(s)) {
    try { if (typeof navigator !== 'undefined' && navigator.onLine === false) return true; } catch { /* ignore */ }
    return /offline|Failed to fetch|NetworkError|Load failed|no bytes|reader had no bytes/i.test(s);
  }
  if (/\b(?:offline|ERR_INTERNET_DISCONNECTED|ERR_NETWORK_CHANGED|ERR_NAME_NOT_RESOLVED)\b|Failed to fetch|NetworkError|Load failed|fetch failed|portable chunks|could not be fetched|unavailable offline/i.test(s)) {
    return true;
  }
  try {
    if (typeof navigator !== 'undefined' && navigator.onLine === false
      && !/^\s*TRAP in |Aborted\(|OUT OF MEMORY/i.test(String(text || ''))) return true;
  } catch { /* ignore */ }
  return false;
}
window.isaacIsOfflineError = isOfflineError;

function showError(title, text, ended = false, opts = null) {
  if (errorShown && !ended) return;
  const unsupported = !!(opts && opts.unsupported);
  const offline = !ended && !unsupported && isOfflineError(title, text);
  if (offline) {
    try { localStorage.removeItem(BOOT_MARK); } catch { /* no storage */ }
  }
  errorShown = true;
  const shownTitle = offline ? 'You appear to be offline' : title;
  const shownText = offline
    ? (text ? `Check your internet connection and reload. (${text})` : 'Check your internet connection and reload.')
    : (text || '');
  lastError = { title: shownTitle, text: shownText, ended: !!ended, offline };
  if (!unsupported) renderProgress();
  overlay.setAttribute('aria-busy', 'false');
  const panel = $('error');
  panel.className = ended ? 'ended' : '';
  if (panel.style) panel.style.maxHeight = unsupported ? '92%' : '';
  $('error-title').textContent = shownTitle;
  $('error-text').textContent = shownText;
  if ($('errlog')) {
    $('errlog').textContent = unsupported ? '' : crashExcerpt(window.isaacLog || []).join('\n');
    $('errlog').hidden = unsupported || offline;
  }
  if ($('copylog-btn')) $('copylog-btn').hidden = unsupported || offline;
  if ($('issue-btn')) $('issue-btn').hidden = !!ended || unsupported || offline;
  if (offline && $('nomods-btn')) $('nomods-btn').hidden = true;
  if (offline && $('clearrun-btn')) $('clearrun-btn').hidden = true;
  panel.hidden = false;
  // a stop with mods on or a corrupt suspended run: both ways out are on the panel
  if (!ended && !unsupported && !offline) { offerNoMods(); offerClearRun(); }
}

// ---- starting without mods (round 101) -------------------------------------------
// A mod that stops the game during the boot left no way back in: the only place
// to turn a mod off was the game's own MODS screen, behind the boot that the mod
// had just broken (a player cleared the whole site, saves included, to get out).
// Three ways out now, all the same move -- every mod is switched off in the
// store, where a mod that is off is simply not seeded, and nothing is deleted:
//   ?mods=0 in the address; the "Reload without mods" button on the error panel;
//   and the question asked before the boot when the last boot with mods on never
//   reached the game (a hang shows no panel at all, so the page has to notice).
const BOOT_MARK = 'isaac-boot-with-mods';
async function modsThatAreOn() {
  if (typeof indexedDB === 'undefined') return [];
  const dbs = (indexedDB.databases ? await indexedDB.databases().catch(() => null) : null);
  if (dbs && !dbs.some((d) => d.name === MODS_DB)) return [];
  let db = null;
  try { db = await openModDb(); } catch { return []; }
  if (!db) return [];
  try { return (await listMods(db)).filter((m) => m.enabled !== false); } catch { return []; } finally { try { db.close(); } catch { /* gone */ } }
}
async function turnModsOff() {
  let db = null, n = 0;
  try { db = await openModDb(); } catch { return 0; }
  if (!db) return 0;
  try {
    for (const mod of await listMods(db)) {
      if (mod.enabled === false) continue;
      await setModEnabled(db, mod.id, false);
      n += 1;
    }
  } finally { try { db.close(); } catch { /* gone */ } }
  try { localStorage.removeItem(BOOT_MARK); } catch { /* no storage */ }
  console.log(`[mods] ${n} mod(s) turned off`);
  return n;
}
window.isaacTurnModsOff = turnModsOff;
function offerNoMods() {
  const btn = $('nomods-btn');
  modsThatAreOn().then((on) => {
    lastEnabledMods = on;
    // Re-arm BOOT_MARK on fatal modded crashes so even a manual browser reload
    // offers one-click safe-mode recovery without wiping saves.
    if (on.length) { try { localStorage.setItem(BOOT_MARK, String(Date.now())); } catch { /* no storage */ } }
    if (!btn || !btn.hidden || !on.length) return;
    btn.textContent = on.length === 1 ? 'Reload without the mod' : `Reload without the ${on.length} mods`;
    btn.hidden = false;
  }, () => {});
}
// Issue #31 safeguard: a suspended run (gamestate*.dat / rerunstate*.dat) left over from
// a removed mod can crash on load. Deleting only those keys recovers the game while
// preserving persistentgamedata*.dat, save_backups/* and options.ini.
async function runSavesInStore() {
  if (typeof indexedDB === 'undefined' || typeof isRunSaveKey !== 'function') return [];
  const dbs = (indexedDB.databases ? await indexedDB.databases().catch(() => null) : null);
  if (dbs && !dbs.some((d) => d.name === SAVE_DB)) return [];
  let db = null;
  try { db = await openStore(); } catch { return []; }
  if (!db) return [];
  try {
    return (await readAllSaves(db)).filter((it) => isRunSaveKey(it.key, it.src));
  } catch { return []; } finally { try { db.close(); } catch { /* gone */ } }
}
async function clearSavedRuns() {
  if (typeof isRunSaveKey !== 'function') return 0;
  let db = null;
  try { db = await openStore(); } catch { return 0; }
  if (!db) return 0;
  try {
    const victims = (await readAllSaves(db)).filter((it) => isRunSaveKey(it.key, it.src));
    if (!victims.length) return 0;
    await new Promise((resolve, reject) => {
      const tx = db.transaction(SAVE_STORE, 'readwrite'), st = tx.objectStore(SAVE_STORE);
      for (const it of victims) st.delete(it.key);
      tx.oncomplete = () => resolve();
      tx.onerror = () => reject(tx.error);
    });
    console.log(`[saves] cleared ${victims.length} suspended run file(s); persistent progress preserved`);
    return victims.length;
  } finally { try { db.close(); } catch { /* gone */ } }
}
window.isaacClearSavedRuns = clearSavedRuns;
function offerClearRun() {
  const btn = $('clearrun-btn');
  if (!btn || !btn.hidden) return;
  runSavesInStore().then((runs) => {
    if (!runs.length) return;
    btn.hidden = false;
  }, () => {});
}
// The question before the boot. Resolves when the player has chosen to try again;
// choosing to start without mods reloads and never comes back here.
function askAboutLastBoot(on) {
  return new Promise((resolve) => {
    const panel = $('error');
    panel.className = '';
    $('error-title').textContent = 'The game did not finish starting last time';
    $('error-text').textContent = on.length === 1
      ? `One mod is on (${on[0].name || on[0].id}). If the game stops or hangs again, start without it; it stays installed and can be turned back on.`
      : `${on.length} mods are on. If the game stops or hangs again, start without them; they stay installed and can be turned back on.`;
    $('errlog').textContent = on.map((m) => m.name || m.id).join('\n');
    const btn = $('nomods-btn'), again = $('dismiss-btn'), was = again.textContent;
    btn.textContent = on.length === 1 ? 'Start without the mod' : 'Start without mods';
    btn.hidden = false;
    again.textContent = 'Try again';
    $('reload-btn').hidden = true; $('copylog-btn').hidden = true;
    if ($('issue-btn')) $('issue-btn').hidden = true;
    panel.hidden = false;
    again.addEventListener('click', () => {
      again.textContent = was; btn.hidden = true;
      $('reload-btn').hidden = false; $('copylog-btn').hidden = false;
      if ($('issue-btn')) $('issue-btn').hidden = false;
      resolve();
    }, { once: true });
  });
}
// What the panel shows: the lines that led up to the stop, not the end of the
// engine's report. A stop prints a long report (dispatch, fast paths, audio,
// input...) after its cause, so the last lines of the log are the report and
// the cause had scrolled out of the panel. The excerpt is the 18 lines before
// the first line of a stop, and the stop's own lines; Copy log has the rest.
function crashExcerpt(lines) {
  const stop = /\[isaac\]\[(?:crt|TRAP|c\+\+|k32)\]|\[isaac\]\[heap\] (?:OUT OF MEMORY|double free)|\[isaac\] =+ STOPPING|\[isaac\] reason:|\bnot found in (?!the XInput DLL\b)|Unable to interpret GL_VERSION|No provider of|^\s*TRAP in |RESULT:\s*(?:aborted|main trapped|boot trapped)|Aborted\(|lazy (?:read|pread) FAILED|module instantiation failed/;
  const report = /^\[isaac\]\[(?:dispatch|fastpath|audio|audio-web|threads|input|web-gl|gl|profile|heap|stub|mod)\]|^\[isaac\]\s+\d+ x |stub report|^\s+\d+ x sub_/;
  const first = lines.findIndex((l) => stop.test(l));
  if (first < 0) return lines.slice(-24);
  let last = first;
  for (let i = lines.length - 1; i > first; i--) if (stop.test(lines[i])) { last = i; break; }
  const anchor = last > first + 24 ? last : first;
  const before = lines.slice(Math.max(0, anchor - 18), anchor);
  const after = lines.slice(anchor).filter((l) => stop.test(l) || !report.test(l)).slice(0, 12);
  return before.concat(after);
}
window.isaacCrashExcerpt = crashExcerpt;

// Portrait touch play: the black around the picture takes the room's colours.
// A 48x27 copy of the picture, sampled synchronously inside hooks.onPresent
// (right before WebGL yields its drawing buffer, so preserveDrawingBuffer:false
// works seamlessly on portrait phones too). Zero rAF loop; zero work on desktop
// and landscape.
let syncAmbient = () => {};
(function ambientLight() {
  try {
    if (typeof matchMedia !== 'function') return;
    const upright = matchMedia('(orientation: portrait)');
    const el = document.createElement('canvas');
    el.id = 'ambient'; el.width = 48; el.height = 27; el.hidden = true;
    el.setAttribute('aria-hidden', 'true');
    $('stage').parentNode.insertBefore(el, $('stage'));
    const g = el.getContext('2d');
    if (!g) return;
    const srcCanvas = $('canvas');
    let on = false, dirty = false;
    const wanted = () => lowRamTier() < 2 && gameReady && upright.matches && document.documentElement.classList.contains('isaac-touch-ready');
    syncAmbient = () => {
      on = wanted();
      if (on) dirty = true;
      if (el.hidden === on) el.hidden = !on;
    };
    hooks.onPresent = (n) => {
      if (typeof syncOnlineMenu === 'function') syncOnlineMenu();
      if (coopHost && typeof coopHost.onPresent === 'function') coopHost.onPresent();
      if (!on) return;
      const ambStep = lowRamTier() === 1 ? 24 : 8;
      if (dirty || (ambStep === 8 ? (n & 7) === 0 : (n % ambStep) === 0)) {
        dirty = false;
        try { g.drawImage(srcCanvas, 0, 0, el.width, el.height); } catch { /* not drawable yet */ }
      }
    };
    if (typeof upright.addEventListener === 'function') upright.addEventListener('change', syncAmbient);
    if (typeof MutationObserver === 'function') {
      new MutationObserver(syncAmbient).observe(document.documentElement, { attributes: true, attributeFilter: ['class'] });
    }
    syncAmbient();
  } catch { /* decoration */ }
})();
if (!hooks.onPresent) hooks.onPresent = () => {
  if (typeof syncOnlineMenu === 'function') syncOnlineMenu();
  if (coopHost && typeof coopHost.onPresent === 'function') coopHost.onPresent();
};
// a page whose markup was built before round 101 has no such button: made here
if (!$('nomods-btn')) {
  const b = document.createElement('button');
  b.id = 'nomods-btn'; b.type = 'button'; b.hidden = true; b.textContent = 'Reload without mods';
  $('reload-btn').insertAdjacentElement('afterend', b);
}
if (!$('clearrun-btn')) {
  const b = document.createElement('button');
  b.id = 'clearrun-btn'; b.type = 'button'; b.hidden = true; b.textContent = 'Clear saved run & reload';
  $('nomods-btn').insertAdjacentElement('afterend', b);
}
if (!$('issue-btn') && $('copylog-btn')) {
  const b = document.createElement('button');
  b.id = 'issue-btn'; b.type = 'button'; b.textContent = 'Add issue to GitHub';
  $('copylog-btn').insertAdjacentElement('afterend', b);
}
function crashBuildTag() {
  const parts = [];
  const pdata = typeof window !== 'undefined' && window.__isaacPortableData;
  if (pdata && pdata.base) parts.push(String(pdata.base));
  const wasmV = versionOf('boot.wasm');
  if (wasmV) parts.push(`wasm:${wasmV}`);
  const cat = params.get('catalogue') || (typeof window !== 'undefined' && window.isaacModCatalogue) || '';
  const cm = /@([0-9a-f]{7,40})/i.exec(String(cat));
  if (cm) parts.push(`mods@${cm[1].slice(0, 7)}`);
  return parts.join(', ');
}
function currentCrashIssue() {
  if (typeof buildCrashIssueUrl !== 'function') return null;
  const err = lastError || {
    title: $('error-title') ? $('error-title').textContent : 'Crash',
    text: $('error-text') ? $('error-text').textContent : '',
  };
  let enabledMods = Array.isArray(lastEnabledMods) ? lastEnabledMods : null;
  if (!enabledMods && window.isaacGuest) {
    try {
      const gm = readGameMods(window.isaacGuest);
      if (gm) enabledMods = gm.filter((x) => x.enabled && x.dir).map((x) => ({ id: x.dir, name: x.dir }));
    } catch { /* guest not available */ }
  }
  const isTouch = coarsePointer || !!(document.documentElement && document.documentElement.classList && document.documentElement.classList.contains('isaac-touch'));
  const vw = typeof innerWidth === 'number' ? innerWidth : 0;
  const vh = typeof innerHeight === 'number' ? innerHeight : 0;
  return buildCrashIssueUrl({
    errorTitle: err.title,
    errorText: err.text,
    logs: Array.isArray(window.isaacLog) ? window.isaacLog : [],
    pageUrl: location.protocol === 'about:' ? document.baseURI : location.href,
    build: crashBuildTag(),
    userAgent: typeof navigator !== 'undefined' ? navigator.userAgent : '',
    device: isTouch ? 'mobile' : 'desktop',
    viewport: vw && vh ? `${vw}x${vh}` : '',
    deviceMemory: typeof navigator !== 'undefined' ? navigator.deviceMemory : undefined,
    cores: typeof navigator !== 'undefined' ? navigator.hardwareConcurrency : undefined,
    gpu: gpuRenderer,
    frame: window.isaacFrame || 0,
    mods: enabledMods || [],
  });
}
window.isaacCrashIssueUrl = currentCrashIssue;
if ($('issue-btn')) {
  $('issue-btn').addEventListener('click', () => {
    const built = currentCrashIssue();
    if (!built) return;
    if (built.truncated && navigator.clipboard && navigator.clipboard.writeText) {
      navigator.clipboard.writeText((window.isaacLog || []).join('\n')).catch(() => {});
    }
    if (typeof window.open === 'function') window.open(built.url, '_blank', 'noopener,noreferrer');
  });
}
$('nomods-btn').addEventListener('click', async () => {
  $('nomods-btn').disabled = true;
  try { await turnModsOff(); } catch (e) { console.warn('[mods] could not turn the mods off:', e.message); }
  // the .svg build's page is an srcdoc (about:srcdoc): it has no query to clear, so a reload does
  if (location.protocol === 'about:') { location.reload(); return; }
  const u = new URL(location.href);
  u.searchParams.delete('mods');
  location.replace(u.href);
});
$('clearrun-btn').addEventListener('click', async () => {
  $('clearrun-btn').disabled = true;
  try { await clearSavedRuns(); } catch (e) { console.warn('[saves] could not clear saved run:', e.message); }
  location.reload();
});
window.addEventListener('error', (ev) => {
  const message = String(ev.message || ev.error?.message || 'Unknown window error');
  // Boot imports, host logs and onDone have their own failure paths. A
  // decoration or extension throwing must not latch the startup error panel.
  if (FATAL_LOG.test(message) || /\b(?:TRAP in |Aborted\(|WebAssembly\.(?:instantiate|compile)|OUT OF MEMORY)/i.test(message)
      || /\b(?:engine|boot|wasm|module) (?:failed|aborted|trapped)\b/i.test(message)
      || /^(?:RuntimeError|CompileError|LinkError)$/.test(ev.error?.name)
      || /(?:^|\/)boot(?:_web)?\.mjs(?:[?#]|$)/.test(ev.filename || '') || window.isaacDone?.error) {
    showError('A script error', message);
    return;
  }
  console.warn('[isaac] window error', ev.error || message);
  if (Array.isArray(window.isaacLog) && window.isaacLog.length < 5000) window.isaacLog.push('[window] ' + message);
});
window.addEventListener('unhandledrejection', (ev) => showError('The pipeline failed', String(ev.reason && ev.reason.message || ev.reason)));

// ---- which screen the engine is on (round 87) --------------------------------------
// The credit belongs on the menu paper and nowhere else -- not in a room, not
// over the intro. In this port a guest VA is a wasm address (isaac_g is the
// identity), so the page can read the engine's own state: boot_web's
// window.isaacGuest.
//
// `MenuManager*` is stored at 0x00c72a20 -- the caller writes it there in the
// instruction before `call MenuManager::Init` (0x00987450, the function that
// logs every "Menu X Init" line) -- and the menu it is showing is the dword at
// +0x40, which is the field the engine's own code tests on the next line
// (`mov ecx,[0xc72a20]; cmp dword ptr [ecx+0x40], 0`). Before the manager
// exists the pointer is null, which is the intro cutscene.
//
//   -1 no manager yet (the intro)   3 THE MENU PAPER    9 stats    16 mods
//    1 title                        5 character select 10 options  19 online
//    2 file select                  7 challenges
//
// The first attempt at this read a loose word of .data that had tracked the
// screen for a whole session -- and reported a different number on somebody
// else's machine, because the index says it has exactly one read and one write
// in the binary, both against 0. It was a flag some pointer write landed near.
// A correlate found by diffing is not a variable; this one is anchored on an
// object the code names and a field the code tests.
const MENU_MGR_PTR = 0x00c72a20, MENU_SCREEN_OFF = 0x40;
const readMenuId = () => {
  const G = window.isaacGuest;
  if (!G) return -1;
  try {
    const mgr = G.u32(MENU_MGR_PTR);
    return mgr ? (G.u32(mgr + MENU_SCREEN_OFF) | 0) : -1;
  } catch (e) { return -1; }
};
// MenuManager's pending menu-transition queue std::vector<int> sits at [mgr+0x00..+0x04).
// Detecting ONLINE_SCREEN (19) here intercepts the click BEFORE OnlineMenu paints a
// single frame, guaranteeing 0 frames of "FAILED TO CONNECT TO STEAM" (R37 #28).
const pendingMenuContains = (id) => {
  const G = window.isaacGuest;
  if (!G) return false;
  try {
    const mgr = G.u32(MENU_MGR_PTR);
    if (!mgr) return false;
    const begin = G.u32(mgr), end = G.u32(mgr + 4);
    if (begin < 0x10000 || end < begin || (end - begin) > 64 || ((end - begin) & 3) !== 0) return false;
    for (let p = begin; p < end; p += 4) {
      if ((G.u32(p) | 0) === id) return true;
    }
  } catch { /* guest memory not ready */ }
  return false;
};
// four bytes every 200 ms: the credit appears within a frame or two of the
// paper and is gone the moment a run starts
// The menu camera's position: the tag waits for the MODS screen to stop sliding in.
let lastVx = -1, lastVy = -1, lastVstr = '';
const menuView = () => {
  const G = window.isaacGuest;
  try {
    const mgr = G && G.u32(MENU_MGR_PTR);
    if (!mgr) return '';
    const x = G.u32(mgr + 0x44), y = G.u32(mgr + 0x48);
    if (x !== lastVx || y !== lastVy) { lastVx = x; lastVy = y; lastVstr = `${x}:${y}`; }
    return lastVstr;
  } catch { return ''; }
};
let lastView = '', stillPolls = 0;
const watchScreen = () => visibleInterval(() => {
  // still for two polls running: a pan can hold one position across a single poll
  const screen = readMenuId(), view = menuView();
  stillPolls = view === lastView ? stillPolls + 1 : 0;
  const still = stillPolls >= 2;
  lastStill = still;
  lastView = view;
  editMenu.setScreen(screen);
  modsTag.setShown(screen === MODS_SCREEN && still && !modsMenu.isOpen() && gameReady && modsBrowsable());
  syncOnlineMenu();
  syncCoopRunState(false);
  refreshPageTags(screen, still);
  tendConsoleRow();
  syncPadPolling(screen);
  if (screen === MODS_SCREEN && gameReady) syncGameMods();
}, 200);

// ---- a mod turned back on in the game's own list ----------------------------------------
// The game writes mods/<dir>/disable.it to turn a mod off, and the page keeps
// that flag (boot_web.mjs). Turning it back on first asks the game's file index
// whether disable.it exists (0x008e3a27 -> 0x00a17860), and that index never
// saw a file written this session, so remove() is never called and the page
// never hears of it. So while the MODS screen is up the page reads the list
// itself: ModManager at Manager+0x2a6c0 (0x00952788 and 0x009b2474 pass it to
// ListMods 0x008f61d0), a vector of ModEntry* at +0, each entry's folder as a
// std::string at +0 and its enabled byte at +0xfc (0x008e3a12 tests that byte
// to choose between writing and removing disable.it).
const MOD_MANAGER_OFF = 0x2a6c0, MOD_ENABLED_OFF = 0xfc;
function guestString(G, at) {
  const size = G.u32(at + 0x10), capacity = G.u32(at + 0x14);
  if (size > 260) return '';
  const data = capacity >= 16 ? G.u32(at) : at;
  let s = '';
  for (let i = 0; i < size; i++) s += String.fromCharCode(G.u8(data + i));
  return s;
}
function readGameMods(G) {
  const manager = G.u32(0x00c7169c);
  if (!manager) return null;
  const begin = G.u32(manager + MOD_MANAGER_OFF), end = G.u32(manager + MOD_MANAGER_OFF + 4);
  if (!begin || end < begin || end - begin > 4 * 1024 || (end - begin) % 4) return null;
  const out = [];
  for (let at = begin; at < end; at += 4) {
    const entry = G.u32(at);
    if (entry) out.push({ dir: guestString(G, entry).split(/[\\/]/).filter(Boolean).pop() || '', enabled: G.u8(entry + MOD_ENABLED_OFF) !== 0 });
  }
  return out;
}
let gameModsOn = '', gameModsBusy = false;
async function syncGameMods() {
  if (gameModsBusy || !window.isaacGuest) return;
  let list = null;
  try { list = readGameMods(window.isaacGuest); } catch { return; }
  if (!list) return;
  const on = list.filter((m) => m.enabled && m.dir).map((m) => m.dir.toLowerCase()).sort().join('/');
  if (on === gameModsOn) return;
  gameModsOn = on;
  const enabled = new Set(on.split('/'));
  gameModsBusy = true;
  let db = null;
  try {
    db = await openModDb();
    if (!db) return;
    for (const mod of await listMods(db)) {
      if (mod.enabled !== false || !enabled.has(String(mod.id).toLowerCase())) continue;
      await setModEnabled(db, mod.id, true);
      console.log(`[mods] ${mod.id} turned back on in the game's list`);
    }
  } catch (e) { console.warn(`[mods] the game's list could not be read back: ${e.message}`); } finally {
    if (db) try { db.close(); } catch { /* gone */ }
    gameModsBusy = false;
  }
}

function updateStreaming() {
  streamingEl.textContent = `requested ${mb(streamed)} MB of archives in ${streamedRequests} reads`;
}
// A present alone can still be white. Read a loaded native cutscene or menu, or
// validate a live player and room, then require advancing stable presentations.
function readReadyState() {
  const G = window.isaacGuest;
  if (!G) return null;
  try {
    // Offsets are bound to tools/isaac-ng.unpacked.exe, SHA-256
    // 5129DF723E645DAAEA59514394195F3EA1DCE1671BB0433D724648A845017200.
    // Update 0x00954cd0 passes [0x00c7169c]+0x20dd0 at 0x00954d90 to
    // exact-ZHL Cutscene::Show (0x0095e7c0), then sets shell+8=3 at 0x00954da6.
    // Show writes cutscene+0x808=id at 0x0095e82f, but sets cutscene+0=1 only
    // after entryLoad at 0x0095e937. Renderer 0x0095573d tests that loaded flag.
    // ID 0 has no visual entry. The loaded ID at shell+0x215d8 anchors stability.
    const shell = G.u32(0x00c7169c);
    if (shell && G.u32(shell + 8) === 3) {
      if (G.u32(shell + 0x20dd0) !== 1) return null;
      const cutsceneId = G.u32(shell + 0x215d8);
      return cutsceneId !== 0 ? { key: `cutscene:${shell}:${cutsceneId}`, run: false } : null;
    }
    const mgr = G.u32(MENU_MGR_PTR), screen = mgr ? (G.u32(mgr + MENU_SCREEN_OFF) | 0) : -1;
    const game = G.u32(0x00c71678);
    const transitioning = !!game && (G.u32(game + 0x1b83c) !== 0 || G.u32(game + 0x68d78) !== 0);
    const gameFrame = game ? G.u32(game + 0x264f8) : 0;
    const begin = game ? G.u32(game + 0x1baa8) : 0, end = game ? G.u32(game + 0x1baac) : 0;
    const hasPlayers = begin !== 0 && end > begin;
    // Game is allocated before a run, and screen 5 can be character selection.
    // Only native run activity takes precedence over the retained menu state.
    const inRun = transitioning || gameFrame > 0 || hasPlayers;
    if (!inRun) return screen >= 1 ? { key: `menu:${mgr}:${screen}`, run: false } : null;
    if (!game || transitioning) return null;
    const room = G.u32(game + 0x18300), player = hasPlayers ? G.u32(begin) : 0;
    if (!room || !player || G.u32(player + 0x28) !== 1 || G.u8(player + 0x173) !== 0) return null;
    const width = G.u32(room + 0xc), height = G.u32(room + 0x10);
    if (!width || width >= 64 || !height || height >= 64 || !gameFrame) return null;
    return { key: `run:${game}:${G.u32(game)}:${G.u32(game + 4)}:${G.u32(game + 0x18304)}:${room}:${player}`,
      run: true, gameFrame, game, player };
  } catch { return null; }
}

function readTouchState() {
  const ready = gameReady && !errorShown && !window.isaacDone;
  const paper = coopGuestActive() ? 'coop-guest' : modsMenu.isOpen() ? 'mods' : editMenu.isOpen() ? 'edit-file' : coopOpen() ? 'coop' : null;
  const native = ready && !paper ? readReadyState() : null;
  const running = !!(native && native.run);
  let paused = false, twins = false, better = false, transit = false, cinematic = false;
  const G = window.isaacGuest;
  try {
    if (G) {
      // A room or floor transition: the same two words readReadyState tests,
      // inside a run that has started (logic frame nonzero).
      const game = ready && !paper ? G.u32(0x00c71678) : 0;
      transit = !running && !!game && G.u32(game + 0x264f8) > 0 && (G.u32(game + 0x1b83c) !== 0 || G.u32(game + 0x68d78) !== 0);
      // The game's own full-screen moments, which draw no HUD: the room
      // transition in its boss-intro mode (Game+0x1b83c == 2: the VS card; a
      // door slide is mode 3), and a stage transition (Game+0x1ba78 1 while
      // Isaac jumps into the trapdoor, 2 through the nightmare).
      if (game && G.u32(game + 0x264f8) > 0) {
        const stageStep = G.u32(game + 0x1ba78);
        cinematic = G.u32(game + 0x1b83c) === 2 || stageStep === 1 || stageStep === 2;
      }
      // Same PE as readReadyState: 0x0095273f forms Manager+0x2a33c for
      // options loader 0x00924440. Its "JacobEsauControls" lookup at
      // 0x0092498f stores receiver+0x98 at 0x009249a9. Read the live option.
      const manager = G.u32(0x00c7169c);
      better = !!manager && G.u32(manager + 0x2a3d4) === 1;
      if (running) {
        // 0x006fd3b8 passes Game+0x23a74 to 0x009b7650: a nonzero pause
        // state is open only with zero or one manager participant entries.
        // Do not use all of Game::IsPaused, which also covers transitions.
        if (manager && G.u32(native.game + 0x23a74) !== 0) {
          const begin = G.u32(manager + 0x4b3d8), end = G.u32(manager + 0x4b3dc);
          paused = begin === end || (((end - begin) >>> 0) & 0xfffffffc) === 4;
        }
        // The PE getter at 0x004253b0 reads player+0x13c0, not the older
        // ZHL's +0x13bc (this binary's damage cooldown). No twin-pointer guess.
        const type = G.u32(native.player + 0x13c0);
        twins = type === 19 || type === 20;
      }
    }
  } catch { /* state can disappear while the native run is closing */ }
  // a cutscene playing (readReadyState's shell+8 == 3 with one loaded): a tap skips it
  const cutscene = !!(native && !native.run && typeof native.key === 'string' && native.key.startsWith('cutscene:'));
  return { ready, running, transit, cinematic, cutscene, paused, menu: paper || readMenuId(), twins, better,
    frame: window.isaacFrame || 0, blocked: !ready || $('saves').open || coopGuestActive() };
}
let readyCandidate = null;
function checkReady() {
  if (!mainStarted || gameReady) return;
  const f = window.isaacFrame || 0;
  const state = !errorShown && !window.isaacDone && f > 0 ? readReadyState() : null;
  if (!state) { readyCandidate = null; return; }
  if (!readyCandidate || readyCandidate.key !== state.key || f < readyCandidate.lastFrame) {
    readyCandidate = { ...state, frame: f, lastFrame: f };
    return;
  }
  if (f === readyCandidate.lastFrame) return;
  if (state.run && state.gameFrame <= readyCandidate.gameFrame) { readyCandidate = null; return; }
  readyCandidate.lastFrame = f;
  readyCandidate.gameFrame = state.gameFrame;
  if (f < readyCandidate.frame + 2) return;
  gameReady = true;
  syncAmbient();
  if (coopMenu && typeof coopMenu.preload === 'function') coopMenu.preload().catch(() => {});
  try { localStorage.removeItem(BOOT_MARK); } catch { /* no storage */ }
  readyCandidate = null;
  renderProgress();
  overlay.hidden = true;
  overlay.classList.remove('preparing');
  overlay.setAttribute('aria-busy', 'false');
  if (audioOutput) audioOutput.gain.value = document.hidden ? 0 : 1;
  setStatus('running');
  canvas.focus();
}

// ---- the EDIT FILE menu (round 52) -----------------------------------------------------
// The save-select screen's DELETE FILE strip reads EDIT FILE (page_assets.py
// patched the sheet in the bundle's afterbirthp.a); confirming on a file in
// that mode asks the host gate, which calls window.isaacEditFile(slot): the
// menu opens over the game with the game's own art, font and sounds
// (menu_overlay.mjs). Export and import work the saves store for that file's
// persistentgamedata / gamestate; Delete hands the flow back to the engine.
const SAVE_SLOT_DIR = 'c:/isaac/documents/my games/binding of isaac repentance+/';
const slotPattern = (slot) => new RegExp(`(^|/)(rep[+_])?(persistentgamedata|gamestate)${slot + 1}\\.dat$`, 'i');
const renumber = (name, slot) => name.replace(/(^|\/)(?:rep[+_])?(persistentgamedata|gamestate)\d(\.dat)$/i, (m, p, a, b) => `${p}${a}${slot + 1}${b}`);
function planSlotZipImport(entries, slot, existing) {
  const metaEntry = entries.find((e) => e.name === 'isaac-saves.json');
  const meta = metaEntry ? JSON.parse(new TextDecoder().decode(metaEntry.bytes)) : null;
  const byName = new Map(((meta && meta.files) || []).map((f) => [f.name, f]));
  const zipSaveRe = /(^|\/)(rep[+_])?(persistentgamedata|gamestate)(\d)\.dat$/i;
  const items = [];
  const external = new Map();
  for (const e of entries) {
    const norm = String(e.name || '').replace(/\\/g, '/');
    if (norm === 'isaac-saves.json' || /(^|\/)save_backups\//i.test(norm)) continue;
    const m = zipSaveRe.exec(norm);
    if (!m) continue;
    const f = byName.get(e.name) || byName.get(norm);
    if (f) {
      // whatever file number the export carried, it lands in THIS file's slot
      items.push({ key: renumber(f.key || norm, slot), src: renumber(f.src || norm, slot), bytes: e.bytes });
      continue;
    }
    // External ZIP (e.g. Steam Repentance/Rep+ Dead God archive without isaac-saves.json):
    // map into the active slot's native Repentance+ save path, preferring rep+/unprefixed over rep_.
    const kind = saveFileKind(e.bytes);
    if (!kind) continue;
    const prefix = (m[2] || '').toLowerCase();
    const score = (prefix === 'rep_' ? 1 : 2) * 10 + (Number(m[4]) === slot + 1 ? 2 : Number(m[4]) === 1 ? 1 : 0);
    const prev = external.get(kind);
    if (!prev || score > prev.score) external.set(kind, { score, bytes: e.bytes });
  }
  for (const [kind, pick] of external) {
    const hit = existing.find((it) => new RegExp(`(^|/)${kind}${slot + 1}\\.dat$`, 'i').test(entryName(it.key, it.src)));
    items.push({ key: hit ? hit.key : `${SAVE_SLOT_DIR}${kind}${slot + 1}.dat`, src: hit ? hit.src : '', bytes: pick.bytes });
  }
  return items;
}
async function exportSlot(slot) {
  const db = await openStore();
  if (!db) throw new Error('NO SAVE STORE HERE');
  let items;
  try {
    items = (await readAllSaves(db)).filter((it) => slotPattern(slot).test(entryName(it.key, it.src)));
  } finally { try { db.close(); } catch { /* gone */ } }
  if (!items.length) throw new Error('NO SAVE IN THIS FILE');
  const meta = { format: 'isaac-recomp-saves/1', exported: new Date().toISOString(), slot: slot + 1,
    files: items.map((it) => ({ key: it.key, src: it.src, name: entryName(it.key, it.src) })) };
  const entries = items.map((it) => ({ name: entryName(it.key, it.src), bytes: it.bytes }));
  entries.push({ name: 'isaac-saves.json', bytes: new TextEncoder().encode(JSON.stringify(meta, null, 1)) });
  download(zipStore(entries), `isaac-file${slot + 1}-${stamp()}.zip`);
  return `EXPORTED ${items.length} FILE${items.length === 1 ? '' : 'S'}`;
}
async function importSlot(slot) {
  const input = $('import-file');
  const file = await new Promise((resolve, reject) => {
    const cleanup = () => {
      input.removeEventListener('change', onChange);
      input.removeEventListener('cancel', onCancel);
      input.value = '';
    };
    const onChange = () => { const selected = input.files && input.files[0]; cleanup(); resolve(selected); };
    const onCancel = () => { cleanup(); resolve(null); };
    input.addEventListener('change', onChange);
    input.addEventListener('cancel', onCancel);
    try { input.click(); } catch (e) { cleanup(); reject(e); return; }
    console.log('[menu] the file chooser was asked for');
  });
  if (!file) return 'NO FILE CHOSEN';
  const db = await openStore();
  if (!db) throw new Error('NO SAVE STORE HERE');
  try {
    const existing = (await readAllSaves(db)).filter((it) => slotPattern(slot).test(entryName(it.key, it.src)));
    const buf = new Uint8Array(await file.arrayBuffer());
    const items = [];
    if (buf.length > 4 && buf[0] === 0x50 && buf[1] === 0x4b) {
      const entries = await unzip(buf.buffer);
      items.push(...planSlotZipImport(entries, slot, existing));
    } else {
      // a bare .dat: this file's persistentgamedata (or gamestate), told by its first
      // bytes. The picker has no accept list (an iPhone's would grey a .dat out), so
      // whatever else is chosen stops here instead of being written over a save.
      const kind = saveFileKind(buf);
      if (!kind) throw new Error('NOT A SAVE FILE');
      const hit = existing.find((it) => new RegExp(`(^|/)${kind}${slot + 1}\\.dat$`, 'i').test(entryName(it.key, it.src)));
      items.push({ key: hit ? hit.key : `${SAVE_SLOT_DIR}${kind}${slot + 1}.dat`, src: hit ? hit.src : '', bytes: buf });
    }
    if (!items.length) throw new Error('NOTHING TO IMPORT');
    await writeSaves(db, items, false);
  } finally { try { db.close(); } catch { /* gone */ } }
  setTimeout(() => location.reload(), 1500);               // the engine holds the old data: a reload applies the import
  return 'IMPORTED. RELOADING...';
}
// round 70: with no server the overlays read their own files out of the payload;
// one shared reader lets menu_overlay.mjs share one decoded sheet/font pool
const readPageAsset = portable ? (name) => portable.bytesFor(`page-assets/${name}`, 0, 0) : null;
const editMenu = createEditFileMenu({
  stage: $('stage'), canvas, assetsUrl: `${ROOT}/instance/page-assets`,
  readAsset: readPageAsset,
  audioContext: () => (moduleRef && moduleRef.isaacAudio && moduleRef.isaacAudio.ctx) || null,
  injectKey: (name, down) => { if (typeof window.isaacInjectKey === 'function') window.isaacInjectKey(name, down); },
  log: (line) => console.log(line),
  // The mods live on the game's own MODS screen now (its BROWSE MODS paper,
  // below), not on the file's paper.
  actions: { export: exportSlot, import: importSlot },
});
window.isaacEditFile = (slot) => { editMenu.open(slot); };
window.isaacEditFileDelete = -1;
window.isaacKeyCapture = (ev, down) => {
  if (coopMenu && coopMenu.isOpen()) return coopMenu.onKey(ev, down);
  if (modsMenu.isOpen()) return modsMenu.onKey(ev, down);
  // B on the game's MODS screen: the browser, as its paper says (the game has no B there)
  if (ev.code === 'KeyB' && readMenuId() === MODS_SCREEN && modsBrowsable()) {
    if (down && !ev.repeat) openModBrowser();
    return true;
  }
  return editMenu.onKey(ev, down);
};
window.isaacEditFileMenu = editMenu;                      // the drivers look at it

// ---- mods (round 74) ---------------------------------------------------------------
// On a page with no catalogue, the game's own mods list carries a row named IMPORT
// MOD, a mod seeded by the pipeline with nothing in it but a name. (With one, the
// MOD BROWSER paper below is the way in and the row is left out.) Enter on that
// row makes the game write a disable.it into its folder; the pipeline claims that
// write instead of storing it and calls this. So the button is the game's, and the
// menu is ours.
// Drawn on the game's own paper, in the game's own font, with the game's own
// cursor and menu sounds (menu_overlay.mjs) -- the browser's chrome has no place
// on top of the game. The catalogue the browser reads is a URL the build carries
// or the query names; without one the MOD BROWSER row is not offered.
const modsPaper = createPaperMenu({
  stage: $('stage'), assetsUrl: `${ROOT}/instance/page-assets`,
  readAsset: readPageAsset,
  audioContext: () => (moduleRef && moduleRef.isaacAudio && moduleRef.isaacAudio.ctx) || null,
  log: (line) => console.log(line),
});
// The browser proper: two pages of the MODS screen's own paper, the list and
// the chosen mod with its description (mod_browser.mjs). A build without its
// art keeps the paper above.
const modBrowser = createModBrowser({
  stage: $('stage'), assetsUrl: `${ROOT}/instance/page-assets`,
  readAsset: readPageAsset,
  audioContext: () => (moduleRef && moduleRef.isaacAudio && moduleRef.isaacAudio.ctx) || null,
  log: (line) => console.log(line),
  touch: () => document.documentElement.classList.contains('isaac-touch'),
});
// Round 108: one pack store for the page -- the game's reads of a packed mod and the
// background download of the rest of it share it (and so share a download both
// want) -- and that download, started once a packed mod is installed and again by
// every boot (boot_web.mjs) until every pack is kept. ?packbg=0 leaves it off.
// Their lines go where boot_web.mjs's own store put them too: the game's log, once there is one.
const packLog = (line) => { console.log(line); if (Array.isArray(window.isaacLog)) window.isaacLog.push(String(line)); };
const packStore = createPackStore({ log: packLog });
const packDownloader = params.get('packbg') === '0' ? null
  : createPackDownloader({ store: packStore, log: packLog });
hooks.packStore = packStore;
hooks.packDownloader = packDownloader;
// Round 116: the mods installed from the catalogue follow the catalogue this page pins
// (mods.mjs createModUpdater): checked from here on, in parallel with the boot, which
// waits for it just before it reads the mods -- at most ?modupdatewait= ms (2500); what
// is not done by then is written after the game has read its mods, for the next start.
// No mod from the catalogue installed: nothing is fetched. ?modupdate=0 leaves it off.
// Its lines are held until the boot's log exists (boot_web.mjs makes it) and go there.
const modCatalogue = params.get('catalogue') || (typeof window !== 'undefined' ? window.isaacModCatalogue : null) || null;
let modUpdateLines = [];
const modUpdateLog = (line) => {
  console.log(line);
  if (modUpdateLines) modUpdateLines.push(String(line)); else if (Array.isArray(window.isaacLog)) window.isaacLog.push(String(line));
};
const modUpdates = params.get('modupdate') === '0' || params.get('mods') === '0' || !modCatalogue ? null
  : createModUpdater({ catalogueBase: modCatalogue, store: packStore, log: modUpdateLog });
if (modUpdates) {
  hooks.modUpdates = modUpdates;
  hooks.modUpdateWaitMs = Number(params.get('modupdatewait') || 2500);
  hooks.modUpdateLines = () => { const held = modUpdateLines || []; modUpdateLines = null; return held; };
  modUpdates.start();
}
const modsMenu = createModsMenu({
  paper: modsPaper,
  browser: modBrowser,
  store: packStore,
  packs: packDownloader,
  updates: modUpdates,
  log: (line) => console.log(line),
  catalogueBase: params.get('catalogue') || (typeof window !== 'undefined' ? window.isaacModCatalogue : null) || null,
  onInstalled: enableModsInOptions,
});
hooks.onModImport = () => { modsMenu.open(); };
// The browser's place is the game's own MODS screen (16, MenuManager+0x40): a hint
// paper like its PRESS TAB TO ENABLE MODS one, below it, opens it -- B, or a tap.
const MODS_SCREEN = 16;
const ONLINE_SCREEN = 19;
// ---- Online Multiplayer inside the ONLINE tab (R38 #28; ZERO ESC pause button!) ----
const virtualPads = typeof createVirtualPadRegistry === 'function' ? createVirtualPadRegistry({ minSlot: 1, maxSlots: 4 }) : null;
if (virtualPads) window.isaacVirtualPads = virtualPads;
let coopOverlayActive = false, lastCoopMode = -1, lastCoopInRun = false, lastCoopUnlockKey = '';
let coopLaunchingRun = false, coopLaunchTimer = 0;
const coopSpawnedInRun = new Set();
const coopLobbyPeers = new Set();
const coopPendingLaunchPicks = new Map(); // slot -> unlocked charId queued by PLAY NOW
const coopPeerLastActive = new Map();
function coopInRun() {
  return !!(moduleRef && typeof moduleRef._isaac_coop_in_run === 'function' && moduleRef._isaac_coop_in_run());
}
function coopSlotActive(slot) {
  return !!(moduleRef && typeof moduleRef._isaac_coop_slot_active === 'function' && moduleRef._isaac_coop_slot_active(slot));
}
function readCoopUnlockMask() {
  if (moduleRef && typeof moduleRef._isaac_coop_char_unlocked === 'function' && typeof buildUnlockMask === 'function') {
    return buildUnlockMask((id) => !!moduleRef._isaac_coop_char_unlocked(id));
  }
  return ALL_UNLOCKED_MASK || { lo: 0xffffffff, hi: 0xffffffff };
}
function queueCoopSpawn(slot, charId) {
  if (!moduleRef || typeof moduleRef._isaac_coop_queue_spawn !== 'function') return false;
  const cid = Math.max(0, Math.min(255, charId | 0));
  if (cid > 0 && typeof isCharUnlocked === 'function' && !isCharUnlocked(readCoopUnlockMask(), cid)) {
    console.log(`[coop] blocked spawn of locked character playerType=${cid} on slot=${slot}`);
    return false;
  }
  const s = Math.max(1, Math.min(3, slot | 0));
  moduleRef._isaac_coop_queue_spawn(cid, s);
  coopSpawnedInRun.add(s);
  console.log(`[coop] queued native player spawn slot=${s} playerType=${cid}`);
  return true;
}
function launchCoopRun({ p1CharId = 0, difficulty = 0, picks = [] } = {}) {
  const mask = readCoopUnlockMask();
  const safeP1 = (typeof isCharUnlocked === 'function' && !isCharUnlocked(mask, p1CharId)) ? 0 : (p1CharId | 0);
  coopPendingLaunchPicks.clear();
  for (const p of picks) {
    if (!p || p.slot < 1 || p.slot > 3) continue;
    const cid = (typeof isCharUnlocked === 'function' && !isCharUnlocked(mask, p.charId)) ? 0 : (p.charId | 0);
    coopPendingLaunchPicks.set(p.slot | 0, cid);
  }
  if (!moduleRef || typeof moduleRef._isaac_coop_start_run !== 'function') {
    return false;
  }
  coopDismissedOnOnline = true;
  coopLaunchingRun = true;
  coopSpawnedInRun.clear();
  if (coopLaunchTimer) clearTimeout(coopLaunchTimer);
  coopLaunchTimer = setTimeout(() => {
    coopLaunchingRun = false;
    coopLaunchTimer = 0;
    if (coopMenu && typeof coopMenu.finishExit === 'function') coopMenu.finishExit();
    syncCoopStreamSource();
  }, 3500);
  moduleRef._isaac_coop_start_run(safeP1, difficulty ? 1 : 0);
  console.log(`[coop] launching run directly from lobby: p1=${safeP1} difficulty=${difficulty ? 1 : 0}`);
  syncCoopStreamSource();
  return true;
}
function currentCoopMode() {
  if (coopMenu && coopMenu.isOpen()) return 1;
  return coopInRun() ? 2 : 0;
}
function syncCoopStreamSource() {
  if (!coopHost || typeof coopHost.setOverlaySource !== 'function') return;
  const covering = coopMenu && (typeof coopMenu.isCovering === 'function' ? coopMenu.isCovering() : coopMenu.isOpen());
  const wantOverlay = !!(covering && coopHost.isHosting());
  if (wantOverlay !== coopOverlayActive) {
    coopOverlayActive = wantOverlay;
    coopHost.setOverlaySource(wantOverlay ? coopMenu.element() : null);
    if (wantOverlay && coopMenu) coopMenu.redraw();
    syncCoopRunState(true);
  }
}
function syncOnlineMenu() {
  if (!coopMenu || !gameReady || errorShown || coopGuestActive()) return;
  if (coopLaunchingRun) {
    if (coopInRun()) {
      coopLaunchingRun = false;
      if (coopLaunchTimer) { clearTimeout(coopLaunchTimer); coopLaunchTimer = 0; }
      if (typeof coopMenu.finishExit === 'function') coopMenu.finishExit();
      syncCoopStreamSource();
      syncCoopRunState(true);
    }
    return;
  }
  const screen = readMenuId();
  const onOnline = screen === ONLINE_SCREEN || pendingMenuContains(ONLINE_SCREEN);
  if (!onOnline) {
    coopDismissedOnOnline = false;
    if (typeof coopMenu.finishExit === 'function') coopMenu.finishExit();
    if (coopMenu.isOpen()) coopMenu.close(null, false);
  } else if (!coopDismissedOnOnline && !(typeof coopMenu.isCovering === 'function' ? coopMenu.isCovering() : coopMenu.isOpen())
    && !modsMenu.isOpen() && !editMenu.isOpen() && !$('saves').open) {
    coopMenu.open();
  }
  syncCoopStreamSource();
}
function syncCoopRunState(forceBroadcast = false) {
  if (!coopHost || !coopHost.isHosting()) {
    coopSpawnedInRun.clear();
    coopLobbyPeers.clear();
    coopPendingLaunchPicks.clear();
    coopPeerLastActive.clear();
    lastCoopInRun = false;
    lastCoopMode = -1;
    lastCoopUnlockKey = '';
    return;
  }
  const inRun = coopInRun();
  if (!inRun && lastCoopInRun) coopSpawnedInRun.clear();
  lastCoopInRun = inRun;
  const mode = currentCoopMode();
  const mask = readCoopUnlockMask();
  const unlockKey = `${mask.lo}:${mask.hi}`;
  let changed = forceBroadcast || mode !== lastCoopMode || unlockKey !== lastCoopUnlockKey;
  lastCoopMode = mode;
  lastCoopUnlockKey = unlockKey;
  const snap = coopHost.snapshot();
  const peers = (snap && Array.isArray(snap.peers)) ? snap.peers : [];
  const liveIds = new Set();
  for (const p of peers) {
    liveIds.add(p.id);
    if (p.state !== 'connected') continue;
    const slot = p.slot | 0;
    if (mode === 1) coopLobbyPeers.add(p.id);
    const active = inRun && coopSlotActive(slot) ? 1 : 0;
    if (inRun && !active && !coopSpawnedInRun.has(slot)) {
      const pick = coopMenu && typeof coopMenu.getSlotPick === 'function' ? coopMenu.getSlotPick(slot) : null;
      if (coopPendingLaunchPicks.has(slot) || coopLobbyPeers.has(p.id) || (pick && (pick.hasPicked || pick.ready))) {
        const chosen = coopPendingLaunchPicks.has(slot) ? coopPendingLaunchPicks.get(slot) : (pick ? pick.charId : 0);
        const safeChar = (typeof isCharUnlocked === 'function' && !isCharUnlocked(mask, chosen)) ? 0 : chosen;
        queueCoopSpawn(slot, safeChar);
      }
    }
    if (coopPeerLastActive.get(p.id) !== active) {
      coopPeerLastActive.set(p.id, active);
      changed = true;
    }
  }
  if (inRun) coopPendingLaunchPicks.clear();
  for (const id of Array.from(coopPeerLastActive.keys())) {
    if (!liveIds.has(id)) { coopPeerLastActive.delete(id); coopLobbyPeers.delete(id); }
  }
  if (changed && typeof coopHost.broadcastState === 'function') coopHost.broadcastState();
}
if (typeof createCoopHost === 'function') {
  coopHost = createCoopHost({
    canvas,
    signalUrl: resolveSignalUrl(params),
    getAudio: () => (moduleRef && moduleRef.isaacAudio) || null,
    virtualPads,
    onWakePads: () => { if (typeof window.isaacPadWake === 'function') window.isaacPadWake(); },
    onPeerPad: (slot, pad) => {
      if (coopMenu && coopMenu.isOpen() && typeof coopMenu.handlePeerPad === 'function') {
        coopMenu.handlePeerPad(slot, pad);
      }
    },
    onPeerPick: (slot, charId, pick) => {
      if (coopMenu && typeof coopMenu.handlePeerPick === 'function') coopMenu.handlePeerPick(slot, charId, pick);
      const wantSpawn = (pick && typeof pick === 'object') ? !!pick.spawn : !!(pick & 2);
      if (wantSpawn && coopInRun() && !coopSlotActive(slot)) {
        queueCoopSpawn(slot, charId);
      }
      syncCoopRunState(true);
    },
    getPeerState: (slot) => {
      const mask = readCoopUnlockMask();
      return {
        mode: currentCoopMode(),
        slotActive: (coopInRun() && coopSlotActive(slot)) ? 1 : 0,
        hostCharId: coopMenu && typeof coopMenu.getSlotPick === 'function' ? coopMenu.getSlotPick(0).charId : 0,
        unlockLo: mask.lo,
        unlockHi: mask.hi,
      };
    },
    log: (line) => console.log(line),
  });
  coopHost.onChange(() => { syncCoopStreamSource(); syncCoopRunState(false); });
  window.isaacCoopHost = coopHost;
  window.isaacVirtualPadRumble = (peerId, left, right) => { if (coopHost) coopHost.forwardRumble(peerId, left, right); };
}
if (coopHost && typeof createCoopMenu === 'function') {
  coopMenu = createCoopMenu({
    stage: $('stage'),
    assetsUrl: `${ROOT}/instance/page-assets`,
    readAsset: readPageAsset,
    audioContext: () => (moduleRef && moduleRef.isaacAudio && moduleRef.isaacAudio.ctx) || null,
    coopHost,
    getUnlockMask: readCoopUnlockMask,
    onPlayNow: (args) => launchCoopRun(args),
    touch: () => touchLayer(),
    log: (line) => console.log(line),
    onJoinCode: (code, signalOverride = null) => {
      if (typeof startCoopGuest !== 'function') return;
      if (coopHost) coopHost.stop();
      if (activeCoopGuest) { try { activeCoopGuest.destroy(); } catch { /* gone */ } activeCoopGuest = null; }
      if (coopMenu) coopMenu.close(null, false);
      if (typeof window.isaacSetGuestPaused === 'function') window.isaacSetGuestPaused(true);
      else window.isaacGuestPaused = true;
      const amb = $('ambient');
      if (amb) amb.hidden = true;
      const A = moduleRef && moduleRef.isaacAudio;
      if (A && A.master && A.master.gain) {
        savedGuestAudioGain = A.master.gain.value;
        A.master.gain.value = 0;
      }
      if (audioOutput) audioOutput.gain.value = 0;
      activeCoopGuest = startCoopGuest({
        code,
        stage: $('stage'),
        signalUrl: (signalOverride && /^wss?:\/\//i.test(signalOverride)) ? signalOverride : resolveSignalUrl(params),
        touchPreferred: touchLayer(),
        onExitSolo: () => {
          activeCoopGuest = null;
          if (window.isaacCoopGuest) window.isaacCoopGuest = null;
          if (canvas) canvas.hidden = false;
          const A2 = moduleRef && moduleRef.isaacAudio;
          if (A2 && A2.master && A2.master.gain && savedGuestAudioGain !== null) {
            A2.master.gain.value = savedGuestAudioGain;
            savedGuestAudioGain = null;
          }
          if (audioOutput) audioOutput.gain.value = gameReady && !document.hidden ? 1 : 0;
          if (typeof window.isaacSetGuestPaused === 'function') window.isaacSetGuestPaused(false);
          else window.isaacGuestPaused = false;
          syncAmbient();
          if (canvas) canvas.focus();
          if (coopMenu && !errorShown) {
            coopDismissedOnOnline = false;
            coopMenu.open();
          }
        },
      });
    },
    onExitScreen: () => {
      coopDismissedOnOnline = true;
      syncCoopStreamSource();
      const pulseEsc = () => {
        if (typeof window.isaacInjectKey !== 'function') return;
        window.isaacInjectKey('Escape', true);
        setTimeout(() => { try { window.isaacInjectKey('Escape', false); } catch { /* gone */ } }, 60);
      };
      pulseEsc();
      setTimeout(() => {
        if (readMenuId() === ONLINE_SCREEN) pulseEsc();
      }, 170);
    },
  });
  window.isaacCoopMenu = coopMenu;
}
const coarsePointer = typeof matchMedia === 'function' && matchMedia('(pointer: coarse)').matches;
const modsTag = createMenuTag({
  stage: $('stage'), assetsUrl: `${ROOT}/instance/page-assets`, id: 'mods-tag', at: [312, 150],
  readAsset: readPageAsset,
  // a pad that has been used reads X (its B is the game's back, its Y the game's on/off)
  lines: () => ['MOD BROWSER', coarsePointer || params.get('touch') === '1' ? 'TAP HERE' : padSeen ? 'PRESS X' : 'PRESS B'],
});
const modsBrowsable = () => !!(params.get('catalogue') || (typeof window !== 'undefined' && window.isaacModCatalogue));
const openModBrowser = () => { modsTag.setShown(false); modsMenu.open('browse'); };

// ---- mobile stick-mode tag (issues #29, #55) -----------------------------------------
sticksTag = createMenuTag({
  stage: $('stage'), assetsUrl: `${ROOT}/instance/page-assets`, id: 'sticks-tag', at: [334, 150],
  audioContext: () => (moduleRef && moduleRef.isaacAudio && moduleRef.isaacAudio.ctx) || null,
  readAsset: readPageAsset,
  lines: () => sticksTagLines(
    touchControls && typeof touchControls.getStickMode === 'function'
      ? touchControls.getStickMode()
      : (touchControls && typeof touchControls.isSticksLocked === 'function' && touchControls.isSticksLocked() ? 'locked' : 'floating'),
  ),
});
function cycleTouchStickMode() {
  if (!touchControls) return 'floating';
  const next = typeof touchControls.cycleStickMode === 'function'
    ? touchControls.cycleStickMode()
    : (typeof touchControls.toggleSticksLocked === 'function' ? (touchControls.toggleSticksLocked() ? 'locked' : 'floating') : 'floating');
  if (sticksTag && typeof sticksTag.play === 'function') sticksTag.play('select');
  refreshPageTags();
  return next;
}
function refreshPageTags(screen = readMenuId(), still = lastStill) {
  if (!sticksTag || typeof sticksTagShown !== 'function') return;
  const touchOn = !!(touchControls && typeof touchControls.isEnabled === 'function' && touchControls.isEnabled()) || touchLayer();
  if (!touchOn) { sticksTag.setShown(false); return; }
  const ts = readTouchState();
  const modalOpen = modsMenu.isOpen() || editMenu.isOpen() || coopOpen() || $('saves').open;
  sticksTag.setShown(sticksTagShown({
    enabled: touchOn, ready: ts.ready, modalOpen,
    running: ts.running, paused: ts.paused, screen, still,
  }));
}

// ---- the game's debug console: a row of its OPTIONS list (rounds 124, 125) ----------------
// The console is the game's own (the key left of 1, in a run) and the game keeps it off:
// EnableDebugConsole in options.ini, which a player of the desktop game edits by hand and
// a player here cannot. The OPTIONS list has no row for it -- but the game's own options
// art has the word (OptionsExtra.png: a hand-lettered CONSOLE at 0,160, which no animation
// of OptionsMenu.anm2 draws), and the list has a row that means nothing here: STREAMER MODE
// (row id 22), which masks other players' names in online play. So that row becomes the
// console's, natively:
//   its name   The menu draws a row by playing the animation of that name in its sprite
//              (Render 0x009b31c0). The page rewrites two frames of the loaded "StreamerMode"
//              animation, in the game's memory: the name layer's crop moves from the words
//              STREAMER MODE to the word CONSOLE, and the cursor moves in beside the shorter
//              word. The game then draws the row itself -- its lettering, its ON/OFF, its
//              cursor, its filter -- and scrolls, selects and toggles it as any other row.
//   its value  The row toggles Options.StreamerMode; the page keeps Options.EnableDebugConsole
//              equal to it (boot_web.mjs isaacOption), the console's byte being the one that
//              counts at a start. Console::Update reads that byte every frame, so the row
//              takes effect at once, and the stored options.ini line is rewritten so the
//              choice survives a reload whether or not the game saved its options.
// Off until asked for: an open console redraws its whole backlog every frame. A new save
// keeps earning with it on (the lift patch at 0x00959618). Typing needs keys, so on a
// touch-only device the row is left as the game has it.
// Round 124 had a hint paper beside the screen and the C key instead; the row replaces both.
//
// Where things are (each read from the binary and then from the running game): the main
// menu's options object is MenuManager+0xcecc, its selected row +0x8, its sprite (an ANM2)
// +0x24; a sprite's animation table is at +0x74 and its count at +0x78; an animation is
// 0x13c bytes -- its name (a std::string) first, its layer array at +0x18, the layer count
// at +0x1c; a layer is 0x10 bytes -- its id, its frame array at +4, the frame count at +8;
// a frame begins with ten floats: crop x, crop y, width, height, x, y, scale x, scale y,
// pivot x, pivot y. The values below are OptionsMenu.anm2's own, as they stand in memory.
const OPTIONS_SCREEN = 10;
const MENU_OPTIONS_OFF = 0xcecc, OPTIONS_SPRITE_OFF = 0x24;
const CONSOLE_ROW_ANIM = 'StreamerMode';
const CONSOLE_ROW_FRAMES = [
  { layer: 13, was: [128, 64, 112, 16, -54, 19, 1, 1, 16, 16], now: [0, 160, 96, 32, -38, 12, 1, 1, 16, 16] },   // the name
  { layer: 5, was: [235, 24, 18, 22, -69, 18, 1, 1, 16, 16], now: [235, 24, 18, 22, -57, 17, 1, 1, 16, 16] },     // the cursor
];
// Issue #50: touch devices now ship a built-in keyboard (touch_keyboard.mjs),
// so the native CONSOLE Options row is usable on desktop and touch alike.
const consoleUsable = true;
const consoleOn = () => !!(window.isaacOption && window.isaacOption.get('console'));
async function storeConsoleOption(on) {
  const db = await openStore();
  if (!db) return 'no store';
  try {
    const cur = await new Promise((resolve) => {
      try { const req = db.transaction(SAVE_STORE, 'readonly').objectStore(SAVE_STORE).get(OPTIONS_KEY); req.onsuccess = () => resolve(req.result || null); req.onerror = () => resolve(null); }
      catch { resolve(null); }
    });
    if (!cur || !cur.bytes) return 'no options yet';
    const text = new TextDecoder().decode(cur.bytes), next = setIniOption(text, 'EnableDebugConsole', on ? 1 : 0);
    if (next === text) return 'kept';
    await writeSaves(db, [{ key: OPTIONS_KEY, src: cur.src || null, bytes: new TextEncoder().encode(next) }], false);
    return 'written';
  } finally { try { db.close(); } catch { /* gone */ } }
}
const guestFloats = (G, va, n) => { const u = new Uint32Array(n); for (let i = 0; i < n; i++) u[i] = G.u32(va + i * 4); return Array.from(new Float32Array(u.buffer)); };
// The row's name, in the sprite the menu has loaded now. The table's address is remembered:
// a menu built again (after a run) loads its sprite again, and is looked at again. Nothing
// is written unless both frames hold exactly the game's own values (or already the new ones).
let rowTable = 0, rowState = 'waiting';
function relabelConsoleRow() {
  const G = window.isaacGuest;
  if (!G || typeof G.swapFloats !== 'function') return rowState;
  let mgr = 0;
  try { mgr = G.u32(MENU_MGR_PTR); } catch { return rowState; }
  if (!mgr) return rowState;
  const sprite = mgr + MENU_OPTIONS_OFF + OPTIONS_SPRITE_OFF;
  const table = G.u32(sprite + 0x74), count = G.u32(sprite + 0x78);
  if (!table || table === rowTable || count < 1 || count > 256) return rowState;
  rowTable = table;
  rowState = 'no such row';
  for (let i = 0; i < count; i++) {
    const anim = table + i * 0x13c;
    if (guestString(G, anim) !== CONSOLE_ROW_ANIM) continue;
    const layers = G.u32(anim + 0x18), n = Math.min(G.u32(anim + 0x1c), 64);
    const found = CONSOLE_ROW_FRAMES.map((f) => {
      for (let k = 0; k < n; k++) {
        const layer = layers + k * 0x10;
        if (G.u32(layer) === f.layer && G.u32(layer + 8) >= 1) return G.u32(layer + 4);
      }
      return 0;
    });
    const have = found.map((va) => (va ? guestFloats(G, va, 10) : null));
    const plan = rowFramesState(have, CONSOLE_ROW_FRAMES);
    if (plan === 'differs') { rowState = 'not the frames expected'; break; }
    const done = CONSOLE_ROW_FRAMES.map((f, k) => G.swapFloats(found[k], f.was, f.now));
    rowState = done.every((r) => r === 'swapped' || r === 'already') ? 'console' : 'not the frames expected';
    break;
  }
  if (rowState === 'console') console.log('[isaac] OPTIONS: the STREAMER MODE row is the debug console\'s (CONSOLE), in the game\'s own lettering');
  else console.warn(`[isaac] OPTIONS: the console row was not set up (${rowState}); the list is left as the game has it`);
  return rowState;
}
// The row's value and the console's switch, kept equal (menu_overlay.mjs consoleRowStep
// decides: the row at first sight takes the console's value; afterwards whichever of the
// two changed is followed, and a change made on the row is stored).
const rowSeen = { seen: false, console: false, row: false };
function syncConsoleRow() {
  const O = window.isaacOption;
  if (!O) return;
  const step = consoleRowStep(rowSeen, O.get('console'), O.get('streamer'));
  if (step.write) O.set(step.write.name, step.write.value);
  if (step.store === null) return;
  console.log(`[isaac] debug console ${step.store ? 'on: the key left of 1 opens it in a run' : 'off'}`);
  storeConsoleOption(step.store).then((r) => { if (r !== 'written' && r !== 'kept') console.warn(`[isaac] the debug console choice was not stored (${r})`); })
    .catch((e) => console.warn('[isaac] the debug console choice was not stored:', e.message));
}
const tendConsoleRow = () => { if (consoleUsable && gameReady && relabelConsoleRow() === 'console') syncConsoleRow(); };
window.isaacConsoleRow = { state: () => rowState, on: consoleOn, tend: tendConsoleRow };   // the drivers look at it

// ---- a controller in the page's own menus ------------------------------------------------
// The game reads the pad itself (XInput, boot_web.mjs). The page's own papers --
// EDIT FILE, the mods menus, the mod browser -- read keys: while one is open the
// pad is theirs (the game is shown a resting pad), its d-pad or left stick, A and
// B become the arrows, Enter and Escape. On the MODS screen, X opens the browser
// (the game's own Y there turns a mod on or off).
window.isaacPadCaptured = () => modsMenu.isOpen() || editMenu.isOpen() || coopOpen() || coopGuestActive();
const padKeys = typeof createPadKeys === 'function' ? createPadKeys() : null;
let padSeen = false, padHadPaper = false, padWasMods = false;
if (typeof window.addEventListener === 'function') {
  window.addEventListener('gamepadconnected', () => { padSeen = true; syncPadPolling(readMenuId()); });
}
const PAD_CODES = { up: 'ArrowUp', down: 'ArrowDown', left: 'ArrowLeft', right: 'ArrowRight', a: 'Enter', b: 'Escape' };
// watchScreen also discovers menu changes on browsers without hotplug events.
function syncPadPolling(screen) {
  setPadPolling(!!(padKeys && gameReady && !errorShown && !coopGuestActive() &&
    (padHadPaper || padWasMods || window.isaacPadCaptured() || (screen === MODS_SCREEN && modsBrowsable()))));
}
const setPadPolling = visibleInterval(() => {
  const reader = window.isaacPadReader;
  if (!padKeys || !reader || !gameReady || errorShown || coopGuestActive()) return;
  const paper = window.isaacPadCaptured();
  const onMods = !paper && readMenuId() === MODS_SCREEN && modsBrowsable();
  if (!paper && !padHadPaper && !onMods) {
    if (padWasMods) { padWasMods = false; padKeys.settle(null, 0); }
    return;
  }
  padWasMods = onMods;
  const st = reader.state(0), now = performance.now();
  if (st) padSeen = true;
  // a paper that just opened (A on a file, under a held A) starts from what is held
  if (paper !== padHadPaper) { padHadPaper = paper; padKeys.settle(st, now); return; }
  for (const k of padKeys.read(st, now)) {
    if (paper) {
      const code = PAD_CODES[k];
      if (!code || typeof window.isaacKeyCapture !== 'function') continue;
      const ev = { code, key: code, repeat: false, ctrlKey: false, metaKey: false, altKey: false, preventDefault() {} };
      window.isaacKeyCapture(ev, true);
      window.isaacKeyCapture(ev, false);
    } else if (k === 'x' && onMods) openModBrowser();
  }
}, 50, null, false);
// Touch: the page's own papers take their taps here, before the game's screens.
// (gx, gy) is the tap in game pixels, (cx, cy) in client pixels: the browser
// can cover the whole screen, so it takes the latter.
function pageMenuTap(gx, gy, cx, cy) {
  if (coopMenu && coopMenu.isOpen()) {
    const at = coopMenu.hit(gx, gy);
    if (!at) return false;
    if (at.outside) { coopMenu.close('back', true); return true; }
    if (at.zone) { coopMenu.tapZone(at.zone); return true; }
    if (at.row !== undefined) coopMenu.tapRow(at.row);
    return true;
  }
  if (modsMenu.inBrowser()) return cx === undefined ? true : modsMenu.tapClient(cx, cy);
  if (modsMenu.isOpen()) {
    const at = modsMenu.hit(gx, gy);
    if (!at) return false;
    if (at.outside) { modsMenu.close(); return true; }
    if (at.search) return 'keyboard';
    if (at.row !== undefined) modsMenu.tapRow(at.row);
    return true;
  }
  if (editMenu.isOpen()) {
    // a row: chosen, or done when it is the chosen one; anywhere else, nothing
    // (the corner BACK sticker and two fingers go back)
    const at = editMenu.hit(gx, gy);
    if (typeof at === 'number' && at >= 0) editMenu.tapRow(at, $('stage').getBoundingClientRect().width / 480);
    return true;
  }
  if (readMenuId() === MODS_SCREEN && modsTag.hit(gx, gy)) { openModBrowser(); return true; }
  if (sticksTag && sticksTag.hit(gx, gy)) { cycleTouchStickMode(); return true; }
  return false;
}
window.isaacModsMenu = modsMenu;                          // the drivers look at it too
// A mouse: the MOD BROWSER paper is a button on the MODS screen, and the browser
// takes clicks and the wheel. (A touch layer, when there is one, routes its own.)
const touchLayer = () => document.documentElement.classList.contains('isaac-touch');
window.addEventListener('pointerdown', (ev) => {
  if (coopGuestActive() || ev.pointerType === 'touch' || ev.button !== 0 || touchLayer()) return;
  if (modsMenu.inBrowser()) { modsMenu.tapClient(ev.clientX, ev.clientY); ev.preventDefault(); return; }
  const r = $('stage').getBoundingClientRect();
  if (!r.width) return;
  const gx = (ev.clientX - r.left) / r.width * 480, gy = (ev.clientY - r.top) / r.height * 270;
  if (coopMenu && coopMenu.isOpen()) {
    const at = coopMenu.hit(gx, gy);
    if (at && at.outside) { coopMenu.close('back', true); ev.preventDefault(); }
    else if (at && at.zone) { coopMenu.tapZone(at.zone); ev.preventDefault(); }
    else if (at && typeof at.row === 'number') { coopMenu.tapRow(at.row); ev.preventDefault(); }
    return;
  }
  // the EDIT FILE paper's rows answer a click
  if (editMenu.isOpen()) {
    const at = editMenu.hit(gx, gy);
    if (typeof at === 'number' && at >= 0) { editMenu.tapRow(at); ev.preventDefault(); }
    return;
  }
  if (!modsMenu.isOpen() && sticksTag && sticksTag.hit(gx, gy)) { cycleTouchStickMode(); ev.preventDefault(); return; }
  if (modsMenu.isOpen() || readMenuId() !== MODS_SCREEN || !modsBrowsable()) return;
  if (modsTag.hit(gx, gy)) { openModBrowser(); ev.preventDefault(); }
}, true);
window.addEventListener('pointermove', (ev) => {
  if (ev.pointerType === 'touch' || !coopOpen()) return;
  const r = $('stage').getBoundingClientRect();
  if (!r.width) return;
  coopMenu.hover((ev.clientX - r.left) / r.width * 480, (ev.clientY - r.top) / r.height * 270);
}, { passive: true });
window.addEventListener('wheel', (ev) => { if (modsMenu.inBrowser()) { modsMenu.wheel(ev.deltaY, ev.clientX, ev.clientY); ev.preventDefault(); } }, { passive: false });

// ---- chrome: fullscreen, fps, the live status --------------------------------------
let finished = false, readyTimer = null;
const stopReadyTimer = () => {
  if (readyTimer != null) {
    if (typeof clearInterval === 'function') clearInterval(readyTimer);
    readyTimer = null;
  }
};
const handleDone = (done) => {
  if (!done || finished) return;
  finished = true;
  stopReadyTimer();
  $('fps').textContent = '';
  if (done.error || done.mainRc !== 0) showError('The run ended with an error', done.error || `main returned ${done.mainRc}`);
  else showError('The run ended', `main returned 0 after ${done.presented} frames (the frames= budget). Reload to play again.`, true);
};
hooks.onDone = handleDone;
readyTimer = setInterval(() => {
  if (mainStarted && !gameReady) { updateStreaming(); checkReady(); if (!gameReady) renderProgress(); }
  if (window.isaacDone) handleDone(window.isaacDone);
  if (gameReady) stopReadyTimer();
}, 500);

// ---- the options the game opens with -------------------------------------------------
// Round 73: the public-beta notice and the data-collection disclaimer are both
// options.ini flags, so a first visit gets a file with them already accepted rather
// than two confirm screens. Written only when the store has none: a returning
// player's settings, and every save beside them, are left exactly as they are.
const OPTIONS_KEY = 'c:/isaac/documents/my games/binding of isaac repentance+/options.ini';
const DEFAULT_OPTIONS = ['[Options]', 'Language=0', 'MusicVolume=0.7000', 'MusicEnabled=1',
  'SFXVolume=0.7000', 'MapOpacity=0.3000', 'Fullscreen=0', 'Filter=0', 'Exposure=1.0000',
  'Gamma=1.0000', 'ControllerHotplug=1', 'PopUps=1', 'CameraStyle=1', 'ShowRecentItems=0',
    // EnableMods: off in round 76 because a modded run earned no achievements
  // until Mom was beaten, and that is not a trade to make on someone's behalf.
  // Round 81 took the gate out of the engine (lift_patches 0x009299e4: the
  // readonly byte TryUnlock tests is never set), so the reason is gone and mods
  // are on. TAB on the mods screen still flips it either way.
  'HudOffset=1.0000', 'TryImportSave=0', 'FoundHUD=0', 'EnableMods=1', 'RumbleEnabled=1',
  'ChargeBars=0', 'BulletVisibility=0', 'TouchMode=1', 'AimLock=1', 'JacobEsauControls=0',
  'AscentVoiceOver=1', 'OnlineHud=0', 'StreamerMode=0', 'OnlinePlayerVolume=6',
  'OnlinePlayerOpacity=10', 'OnlineChatEnabled=1', 'OnlineChatFilterEnabled=1',
  'MultiplayerColorSet=0', 'OnlineInputDelay=3', 'ItemInfoDisplayEnabled=0',
  'AcceptedPublicBeta_v1.9.7.17=1',        // the beta notice
  'AcceptedDataCollectionDisclaimer=1',    // the data-collection prompt; nothing here collects any
  // VSync=1: see the one-time flip below for why
  'EnableDebugConsole=0', 'MaxScale=99', 'MaxRenderScale=2', 'VSync=1', 'PauseOnFocusLost=1',
  'SteamCloud=0', 'MouseControl=0', 'BossHpOnBottom=1', 'AnnouncerVoiceMode=0', 'ConsoleFont=0',
  'FadedConsoleDisplay=0', 'SaveCommandHistory=1', 'WindowWidth=960', 'WindowHeight=540',
  'WindowPosX=8', 'WindowPosY=32', 'UseExclusiveFullscreen=0', 'EnableEpicOverlay=0',
  'EosCrossplay=0', ''].join('\r\n');
async function seedDefaultOptions() {
  let db = null;
  try { db = await openStore(); } catch { return 'no store'; }
  if (!db) return 'no store';
  try {
    const have = await new Promise((resolve) => {
      try {
        const req = db.transaction(SAVE_STORE, 'readonly').objectStore(SAVE_STORE).getKey(OPTIONS_KEY);
        req.onsuccess = () => resolve(req.result !== undefined);
        req.onerror = () => resolve(true);          // unsure: leave it alone
      } catch { resolve(true); }
    });
    if (have) return 'kept';
    // A phone plays with the mobile item bar on the room's bottom wall, where the
    // boss's health bar would sit: as on the mobile Rebirth, the boss bar goes on top.
    const bytes = new TextEncoder().encode(coarsePointer ? DEFAULT_OPTIONS.replace('BossHpOnBottom=1', 'BossHpOnBottom=0') : DEFAULT_OPTIONS);
    try { await writeSaves(db, [{ key: OPTIONS_KEY, src: null, bytes }], false); } catch { return 'write failed'; }
    return 'written';
  } finally { try { db.close(); } catch { /* gone */ } }
}

// Round 82: installing a mod turns EnableMods on, once. A page that visited
// before round 81 wrote EnableMods=0 into its options and kept it: the mod is
// seeded, the engine lists it and nothing happens, which is the least obvious
// failure there is. Choosing to install one is choosing to have mods on. The
// game's own TAB on the mods screen still wins afterwards -- this only ever
// fires on an install.
// Is there a mod in the store at all? Read-only, and it does not open the mods
// database if the browser has none.
async function anyModInstalled() {
  if (typeof indexedDB === 'undefined') return false;
  const dbs = (indexedDB.databases ? await indexedDB.databases().catch(() => null) : null);
  if (dbs && !dbs.some((d) => d.name === MODS_DB)) return false;
  let db = null;
  try { db = await openModDb(); } catch { return false; }
  if (!db) return false;
  try { return (await listMods(db)).length > 0; } finally { try { db.close(); } catch { /* gone */ } }
}

// The one-time flip, remembered in localStorage: turning mods off in the game's
// own options afterwards has to stick, so this fires once per browser and not at
// every boot.
async function enableModsOnce() {
  try { if (localStorage.getItem('isaac-mods-enabled-once') === '1') return 'done before'; } catch { /* no storage */ }
  const r = await enableModsInOptions();
  try { localStorage.setItem('isaac-mods-enabled-once', '1'); } catch { /* no storage */ }
  return r;
}

async function enableModsInOptions() {
  let db = null;
  try { db = await openStore(); } catch { return 'no store'; }
  if (!db) return 'no store';
  try {
    const cur = await new Promise((resolve) => {
      try {
        const req = db.transaction(SAVE_STORE, 'readonly').objectStore(SAVE_STORE).get(OPTIONS_KEY);
        req.onsuccess = () => resolve(req.result || null);
        req.onerror = () => resolve(null);
      } catch { resolve(null); }
    });
    if (!cur || !cur.bytes) return 'no options yet';       // seedDefaultOptions writes EnableMods=1
    const text = new TextDecoder().decode(cur.bytes);
    if (!/^EnableMods=0\s*$/m.test(text)) return 'already on';
    const next = text.replace(/^EnableMods=0[ \t]*$/m, 'EnableMods=1');
    try { await writeSaves(db, [{ key: OPTIONS_KEY, src: null, bytes: new TextEncoder().encode(next) }], false); }
    catch { return 'write failed'; }
    console.log('[mods] EnableMods was off in this browser\'s options; a mod was installed, so it is on now');
    return 'turned on';
  } finally { try { db.close(); } catch { /* gone */ } }
}

// ---- the saves menu ------------------------------------------------------------------
// Round 86c: same self-heal as boot_web's openSaveDb -- a database that exists
// at this version without its store never gets one from `open(name, 1)`.
function openStore() {
  // versionless first: whatever is there, at whatever version it is at
  const open = (version) => new Promise((resolve, reject) => {
    const req = version ? indexedDB.open(SAVE_DB, version) : indexedDB.open(SAVE_DB);
    req.onupgradeneeded = () => {
      const db = req.result;
      if (!db.objectStoreNames.contains(SAVE_STORE)) db.createObjectStore(SAVE_STORE);
    };
    req.onsuccess = () => {
      const db = req.result;
      db.onversionchange = () => { try { db.close(); } catch { /* gone */ } };
      resolve(db);
    };
    req.onerror = () => reject(req.error);
  });
  return new Promise((resolve, reject) => {
    if (typeof indexedDB === 'undefined') { resolve(null); return; }
    open(0).then((db) => {
      if (db.objectStoreNames.contains(SAVE_STORE)) { resolve(db); return; }
      const next = db.version + 1;
      db.close();
      open(next).then(resolve, reject);
    }, reject);
  });
}
function readAllSaves(db) {
  return new Promise((resolve, reject) => {
    const out = [];
    const req = db.transaction(SAVE_STORE, 'readonly').objectStore(SAVE_STORE).openCursor();
    req.onsuccess = () => {
      const c = req.result;
      if (!c) { resolve(out); return; }
      const key = String(c.key);
      if (!key.startsWith('__backup__:')) out.push({ key, src: (c.value && c.value.src) || '', bytes: c.value && c.value.bytes });
      c.continue();
    };
    req.onerror = () => reject(req.error);
  });
}
function writeSaves(db, items, clear) {
  return new Promise((resolve, reject) => {
    const tx = db.transaction(SAVE_STORE, 'readwrite'), st = tx.objectStore(SAVE_STORE);
    if (clear) st.clear();
    for (const it of items) st.put({ src: it.src, bytes: it.bytes }, it.key);
    tx.oncomplete = () => resolve(items.length);
    tx.onerror = () => reject(tx.error);
  });
}
// the name a save travels under: its seed path, else its FS key without the
// fake cwd root the host answers USERPROFILE with (the node driver's rule)
const entryName = (key, src) => (src || key.replace(/^c:\/isaac\//i, '')).replace(/^\/+/, '');
const b64enc = (bytes) => { let s = ''; for (let i = 0; i < bytes.length; i += 8192) s += String.fromCharCode.apply(null, bytes.subarray(i, i + 8192)); return btoa(s); };
const b64dec = (s) => { const bin = atob(s), out = new Uint8Array(bin.length); for (let i = 0; i < bin.length; i++) out[i] = bin.charCodeAt(i); return out; };
function download(blob, name) {
  const a = document.createElement('a');
  a.href = URL.createObjectURL(blob); a.download = name;
  document.body.appendChild(a); a.click(); a.remove();
  setTimeout(() => URL.revokeObjectURL(a.href), 10000);
}
const stamp = () => new Date().toISOString().replace(/[:.]/g, '-').slice(0, 19);

const savesDialog = $('saves');
canvas.closest('main').appendChild(savesDialog);
async function refreshSaves() {
  const list = $('saves-list');
  list.innerHTML = '';
  let db = null;
  try {
    db = await openStore();
    const items = db ? await readAllSaves(db) : [];
    if (!items.length) list.innerHTML = '<tr><td class="note">nothing saved yet</td></tr>';
    for (const it of items) {
      const tr = document.createElement('tr');
      const a = document.createElement('td'), b = document.createElement('td');
      a.textContent = entryName(it.key, it.src); b.textContent = fmtBytes(it.bytes.length); b.className = 'n';
      tr.append(a, b); list.appendChild(tr);
    }
    return items;
  } catch (e) { list.innerHTML = `<tr><td class="note">save store unavailable: ${e.message}</td></tr>`; return []; }
  finally { if (db) try { db.close(); } catch { /* gone */ } }
}
$('saves-btn').addEventListener('click', async () => { $('saves-status').textContent = PERSIST ? '' : 'persist=0: the store is off for this load'; await refreshSaves(); savesDialog.showModal(); });
$('saves-close').addEventListener('click', () => savesDialog.close());
$('saves-reload').addEventListener('click', () => location.reload());
$('export-zip').addEventListener('click', async () => {
  const items = await refreshSaves();
  const meta = { format: 'isaac-recomp-saves/1', exported: new Date().toISOString(), files: items.map((it) => ({ key: it.key, src: it.src, name: entryName(it.key, it.src), size: it.bytes.length })) };
  const entries = items.map((it) => ({ name: entryName(it.key, it.src), bytes: it.bytes }));
  entries.push({ name: 'isaac-saves.json', bytes: new TextEncoder().encode(JSON.stringify(meta, null, 1)) });
  download(zipStore(entries), `isaac-saves-${stamp()}.zip`);
  $('saves-status').textContent = `${items.length} file(s) exported`;
});
$('export-json').addEventListener('click', async () => {
  const items = await refreshSaves();
  const doc = { format: 'isaac-recomp-saves/1', exported: new Date().toISOString(), files: items.map((it) => ({ key: it.key, src: it.src, name: entryName(it.key, it.src), size: it.bytes.length, base64: b64enc(it.bytes) })) };
  download(new Blob([JSON.stringify(doc, null, 1)], { type: 'application/json' }), `isaac-saves-${stamp()}.json`);
  $('saves-status').textContent = `${items.length} file(s) exported`;
});
$('import-btn').addEventListener('click', () => $('import-file').click());
$('import-file').addEventListener('change', async (ev) => {
  // EDIT FILE > IMPORT FILE shares #import-file while the ?saves=1 dialog is closed;
  // do not double-import raw ZIP entries when importSlot() owns the chooser.
  if (!savesDialog.open) return;
  const file = ev.target.files && ev.target.files[0];
  if (!file) return;
  try {
    let items = [];
    if (/\.json$/i.test(file.name)) {
      const doc = JSON.parse(await file.text());
      if (!doc || !Array.isArray(doc.files)) throw new Error('not a saves export');
      items = doc.files.map((f) => ({ key: f.key || f.name, src: f.src || (f.key ? '' : f.name), bytes: b64dec(f.base64) }));
    } else {
      const entries = await unzip(await file.arrayBuffer());
      const metaEntry = entries.find((e) => e.name === 'isaac-saves.json');
      const meta = metaEntry ? JSON.parse(new TextDecoder().decode(metaEntry.bytes)) : null;
      const byName = new Map(((meta && meta.files) || []).map((f) => [f.name, f]));
      for (const e of entries) {
        if (e.name === 'isaac-saves.json') continue;
        const f = byName.get(e.name);
        // an entry the export did not describe (a file added by hand) is seeded under its own name
        items.push(f ? { key: f.key, src: f.src, bytes: e.bytes } : { key: e.name, src: e.name, bytes: e.bytes });
      }
    }
    const db = await openStore();
    if (!db) throw new Error('no IndexedDB here');
    try { await writeSaves(db, items, false); } finally { try { db.close(); } catch { /* gone */ } }
    await refreshSaves();
    $('saves-status').textContent = `${items.length} file(s) imported; they are seeded before main at the next boot`;
    $('saves-reload').hidden = false;
  } catch (e) {
    $('saves-status').textContent = `import failed: ${e.message}`;
  }
  ev.target.value = '';
});
$('reset-saves').addEventListener('click', async () => {
  if (!window.confirm('Delete every saved file this browser keeps for the game?')) return;
  try {
    const db = await openStore();
    if (db) { try { await writeSaves(db, [], true); } finally { try { db.close(); } catch { /* gone */ } } }
    for (const slot of ['1', '2', '3']) {
      try { localStorage.removeItem(`isaac-save-bak-${slot}`); } catch { /* no storage */ }
    }
    await refreshSaves();
    $('saves-status').textContent = 'the store is empty; the game starts fresh at the next boot';
    $('saves-reload').hidden = false;
  } catch (e) { $('saves-status').textContent = `reset failed: ${e.message}`; }
});

// Touch play reads the HUD, menus and rumble out of the engine (touch_game.mjs)
// and draws the mobile item bar with the HUD's own art (page-assets/hud.json).
touchControls = createTouchControls({
  readState: readTouchState,
  emit: (name, down) => { if (window.isaacInjectKey) window.isaacInjectKey(name, down, 'touch'); },
  emitKbd: (name, down) => { if (window.isaacInjectKey) window.isaacInjectKey(name, down, 'touch-kbd'); },
  emitMouse: (gx, gy, btn, down) => { if (window.isaacInjectMouse) window.isaacInjectMouse(gx, gy, btn, down); },
  onGesture: () => { if (moduleRef) unlockAudio(moduleRef, false); },
  guest: () => window.isaacGuest || null,
  onMenuTap: pageMenuTap,
  onMenuSwipe: (cx, cy, key) => modsMenu.inBrowser() && modsMenu.swipeClient(cx, cy, key),
  textEntry: () => (modsMenu.isOpen() && modsMenu.browsing()) || coopOpen(),
  onLockChange: () => refreshPageTags(),
  onStickModeChange: () => refreshPageTags(),
  onEnableChange: () => refreshPageTags(),
  assetsUrl: `${ROOT}/instance/page-assets`,
  readAsset: readPageAsset,
});
window.isaacTouchSticks = {
  mode: () => (touchControls && typeof touchControls.getStickMode === 'function' ? touchControls.getStickMode() : 'floating'),
  setMode: (m) => (touchControls && typeof touchControls.setStickMode === 'function' ? touchControls.setStickMode(m) : 'floating'),
  cycle: () => cycleTouchStickMode(),
  locked: () => !!(touchControls && typeof touchControls.isSticksLocked === 'function' && touchControls.isSticksLocked()),
  setLocked: (on) => (touchControls && typeof touchControls.setSticksLocked === 'function' ? touchControls.setSticksLocked(on) : false),
  toggle: () => cycleTouchStickMode(),
  state: () => (touchControls && typeof touchControls.stickState === 'function' ? touchControls.stickState() : null),
};
window.isaacTouchKeyboard = {
  open: () => (touchControls && typeof touchControls.openKeyboard === 'function' ? touchControls.openKeyboard() : false),
  close: () => (touchControls && typeof touchControls.closeKeyboard === 'function' ? touchControls.closeKeyboard() : false),
  toggle: () => (touchControls && typeof touchControls.toggleKeyboard === 'function' ? touchControls.toggleKeyboard() : false),
  isOpen: () => !!(touchControls && typeof touchControls.isKeyboardOpen === 'function' && touchControls.isKeyboardOpen()),
  isMouseMode: () => !!(touchControls && typeof touchControls.isMouseMode === 'function' && touchControls.isMouseMode()),
  setMouseMode: (on) => (touchControls && typeof touchControls.setMouseMode === 'function' ? touchControls.setMouseMode(on) : false),
  getMouseButton: () => (touchControls && typeof touchControls.getMouseButton === 'function' ? touchControls.getMouseButton() : 0),
  setMouseButton: (btn) => (touchControls && typeof touchControls.setMouseButton === 'function' ? touchControls.setMouseButton(btn) : 0),
  state: () => (touchControls && typeof touchControls.keyboardState === 'function' ? touchControls.keyboardState() : null),
};
window.addEventListener('pagehide', (ev) => {
  if (!ev.persisted) {
    touchControls.destroy();
    if (coopHost) coopHost.stop();
    if (activeCoopGuest) { try { activeCoopGuest.destroy(); } catch { /* gone */ } activeCoopGuest = null; }
  }
});

// ---- another tab in front: the run waits on its pause paper -----------------------------
// A hidden tab keeps the game on a slow tick (the yield's timer), so a run left
// behind another tab played on. Escape opens the game's own pause paper instead,
// and the speakers rest until the tab is back. Nothing restarts: the player
// comes back to RESUME GAME. Menus and cutscenes are left as they are.
function pauseHiddenRun() {
  if (typeof window.isaacInjectKey !== 'function') return false;
  const st = readTouchState();
  if (!st.ready || !st.running || st.paused || st.cinematic) return false;
  const from = window.isaacFrame || 0, since = Date.now();
  window.isaacInjectKey('escape', true);
  // released once the engine has polled it, however slowly a hidden tab ticks
  const release = () => {
    if ((window.isaacFrame || 0) - from < 2 && Date.now() - since < 10000) { setTimeout(release, 50); return; }
    window.isaacInjectKey('escape', false);
  };
  setTimeout(release, 50);
  console.log('[isaac] the tab went to the background: the run is paused');
  return true;
}
document.addEventListener('visibilitychange', () => {
  if (document.hidden && !coopGuestActive()) pauseHiddenRun();
  if (audioOutput) audioOutput.gain.value = document.hidden || !gameReady || coopGuestActive() ? 0 : 1;
});

// ---- a first visit starts at the title, not at two confirm screens (round 73).
// Before the pipeline, which restores the store into the engine's file system.
try {
  const seeded = await seedDefaultOptions();
  if (seeded === 'written') console.log('[isaac] options.ini written with the opening prompts accepted');
} catch (e) { console.warn('[isaac] default options not written:', e.message); }

// Round 84: a browser that already had a mod when round 82 landed never hit the
// install path, so its EnableMods=0 -- round 76's default, kept because options
// are written once -- was still there and the mod it had was listed and never
// run. Once, at the first boot that finds a mod in the store.
try {
  if (await anyModInstalled()) {
    const done = await enableModsOnce();
    if (done === 'turned on') console.log('[isaac] a mod is installed and this browser had mods off; turned on');
  }
} catch (e) { console.warn('[isaac] could not check the mods:', e.message); }

// The same move, once, for a phone whose options were written before the item
// bar existed. Remembered per browser, so a later change in the file stands.
try {
  if (coarsePointer && !(() => { try { return localStorage.getItem('isaac-touch-bossbar-once') === '1'; } catch { return true; } })()) {
    const db = await openStore();
    if (db) {
      try {
        const cur = await new Promise((resolve) => {
          try { const req = db.transaction(SAVE_STORE, 'readonly').objectStore(SAVE_STORE).get(OPTIONS_KEY); req.onsuccess = () => resolve(req.result || null); req.onerror = () => resolve(null); }
          catch { resolve(null); }
        });
        const text = cur && cur.bytes ? new TextDecoder().decode(cur.bytes) : '';
        if (/^BossHpOnBottom=1[ \t]*$/m.test(text)) {
          await writeSaves(db, [{ key: OPTIONS_KEY, src: cur.src || null, bytes: new TextEncoder().encode(text.replace(/^BossHpOnBottom=1[ \t]*$/m, 'BossHpOnBottom=0')) }], false);
          console.log('[isaac] touch: the boss health bar moves to the top, clear of the item bar');
        }
      } finally { try { db.close(); } catch { /* gone */ } }
    }
    try { localStorage.setItem('isaac-touch-bossbar-once', '1'); } catch { /* no storage */ }
  }
} catch (e) { console.warn('[isaac] could not move the boss bar:', e.message); }

// VSync on, once. With VSync=0 the game's own frame limiter (main, 0x0093134d) sleeps
// and then spins on QueryPerformanceCounter to its 1/60 s, while the browser presents
// on its vsync: the two clocks drift, and every ~25 frames one missed its vsync (56 fps
// in play, a 33 ms frame each time, 2,500 clock reads a frame). With VSync=1
// (SetVSync, 0x00925ce0) the game skips the limiter and paces on SwapBuffers, which
// already waits for the browser's frame; the game's own guard (over 66 fps for 30
// frames) turns the limiter back on for a faster display. DEFAULT_OPTIONS wrote VSync=0
// until now, so a returning browser has it: flipped once, remembered, so a player who
// turns it off in the game's options keeps it off.
try {
  if (!(() => { try { return localStorage.getItem('isaac-vsync-once') === '1'; } catch { return true; } })()) {
    const db = await openStore();
    if (db) {
      try {
        const cur = await new Promise((resolve) => {
          try { const req = db.transaction(SAVE_STORE, 'readonly').objectStore(SAVE_STORE).get(OPTIONS_KEY); req.onsuccess = () => resolve(req.result || null); req.onerror = () => resolve(null); }
          catch { resolve(null); }
        });
        const text = cur && cur.bytes ? new TextDecoder().decode(cur.bytes) : '';
        if (/^VSync=0[ \t]*$/m.test(text)) {
          await writeSaves(db, [{ key: OPTIONS_KEY, src: cur.src || null, bytes: new TextEncoder().encode(text.replace(/^VSync=0[ \t]*$/m, 'VSync=1')) }], false);
          console.log('[isaac] VSync on: the game paces on the browser\'s frames');
        }
      } finally { try { db.close(); } catch { /* gone */ } }
    }
    try { localStorage.setItem('isaac-vsync-once', '1'); } catch { /* no storage */ }
  }
} catch (e) { console.warn('[isaac] could not turn VSync on:', e.message); }

// Issue #42: arm BOOT_MARK only right before mods actually seed (inside boot_web.mjs
// `seed mods`), never before Wasm/network boot — so an offline launch never leaves
// a stale mark that blames mods on the next start.
hooks.onModsSeeding = async () => {
  try {
    const on = await modsThatAreOn();
    if (on.length) localStorage.setItem(BOOT_MARK, String(Date.now()));
    else localStorage.removeItem(BOOT_MARK);
  } catch { /* no storage */ }
};

// ---- mods: off on request, and a question after a boot that never arrived (round 101)
try {
  if (params.get('mods') === '0') {
    const n = await turnModsOff();
    console.log(`[isaac] ?mods=0: starting without mods (${n} turned off; they stay installed)`);
  } else {
    const on = await modsThatAreOn();
    let unfinished = false;
    try { unfinished = !!localStorage.getItem(BOOT_MARK); } catch { /* no storage */ }
    if (on.length && unfinished && params.get('modsask') !== '0') await askAboutLastBoot(on);
    // Clear any stale mark before Wasm/network boot; hooks.onModsSeeding arms it
    // once Wasm & core assets succeed and mods are actually seeded.
    try { localStorage.removeItem(BOOT_MARK); } catch { /* no storage */ }
  }
} catch (e) { console.warn('[isaac] could not check the last boot:', e.message); }

// ---- go: the pipeline runs to the end of main; this import resolves when it does
setStatus('loading');
stages.module.received = 0;
import('./boot_web.mjs').catch((e) => showError('The pipeline failed', e.message));
})();
