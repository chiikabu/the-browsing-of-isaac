// mods.mjs -- mods imported from this device, kept in the browser (round 74),
// with the enabled state owned by the page (round 76).
//
// The game looks for mods in `mods/` beside its executable and scans that
// directory itself (FindFirstFileA/W over the shim's own table,
// host_shims_fs.c). Nothing in that scan cares where the bytes came from, so a
// mod seeded before main is a mod on disk as far as the engine is concerned --
// which is the whole trick here. No patching, no menu surgery.
//
// Four pieces:
//
//   the store    a database of its own, `isaac-mods`. The saves live in
//                `isaac-saves` and the two never touch: importing, removing or
//                resetting mods cannot reach a save file, and a corrupt or
//                half-written mod cannot make the save store unreadable.
//
//   the import   a .zip or a folder. Both are read in the browser: zips through
//                DecompressionStream, folders through the directory picker. The
//                bytes are copied into the store, so deleting the file afterwards
//                changes nothing -- the mod is in the browser now, not on disk.
//                RAR and 7z are named and refused rather than half-read.
//
//   the browser  a catalogue on a CDN, searched and installed from the menu.
//                Nothing is bundled: the page fetches the catalogue when it is
//                opened, and a mod only when it is asked for.
//                scripts/recomp/assets/modpack.py builds both from a folder.
//
//   the button   a mod of our own, `mods/ import mod/`, listed as IMPORT MOD.
//                It shows up in the game's own mods list like any other, and the
//                menu's Enter toggles it -- which writes a `disable.it` into its
//                folder. That write comes back to the page through the FS shim's
//                persist hook, and the page opens this menu instead.
//
//                Round 82: it is seeded only once the player has a mod of their
//                own. A mod loaded is a modded run, and a modded run is one the
//                game will not give achievements for -- so a row that existed to
//                offer an import was quietly costing the unlocks of a player who
//                had installed nothing. With no mods the way in is the EDIT FILE
//                menu's MODS row, which is the page's own and costs nothing.
//
//                And only on a page with no catalogue: where there is one, the
//                MODS screen carries the MOD BROWSER paper, whose browser adds a
//                .zip as well, so the row is left out (seedMods' sentinel: false).
//
// On enabled and disabled: the engine writes `disable.it` when a mod is toggled
// off in its own list and greys the row, but it does not read that file back at
// the next start -- measured, with the fs layer tracing, under both of the mods
// roots it scans: the listing hands back `main.lua metadata.xml disable.it` and
// the mod loads anyway. So the page keeps the flag itself. A disable.it write
// flips it, an unlink flips it back, and a mod that is off is simply not seeded,
// which the engine cannot argue with.

import { unzip, archiveKind } from './zip.mjs';
import { cleanModName, cleanModText, EXPERIMENTAL_TAG, EXPERIMENTAL_NOTE } from './mod_browser.mjs';

export const MODS_DB = 'isaac-mods', F_STORE = 'files', M_STORE = 'mods', S_STORE = 'state';
// The two places the engine looks. `c:/isaac/mods/` is what the resource layer
// mounts and lists; the Documents one is where the mod manager scans.
export const GUEST_ROOT = 'c:/isaac/mods/';       // fs_key() normalises to this
export const USER_ROOT = 'c:/isaac/documents/my games/binding of isaac repentance+/mods/';
export const GUEST_ROOTS = [GUEST_ROOT, USER_ROOT];
// round 122: the REPENTOGON-compatible layer is the mod of this folder; the page writes
// one generated file into it at every start (seedMods, createModScan)
export const RGON_LAYER_ID = 'repentogon';
export const MODSCAN_FILE = 'modscan.lua';
export const underMods = (key) => GUEST_ROOTS.find((r) => String(key).startsWith(r)) || null;
// The game's mods list prints the folder name, not the <name> in the metadata,
// so the folder is what has to read right -- and the list is sorted by it, which
// is why the name starts with a space: the import row stays at the top however
// many mods are installed.
export const IMPORT_DIR = ' import mod';
export const IMPORT_MARKS = GUEST_ROOTS.map((r) => `${r}${IMPORT_DIR}/disable.it`);
export const IMPORT_MARK = IMPORT_MARKS[0];
export const isImportMark = (key) => IMPORT_MARKS.includes(String(key));
export const SEED_BUDGET = 96 << 20;              // what the guest arena can spare for mods

// A disable.it under a mods root names the mod it belongs to, or null.
export function disableTarget(key) {
  const root = underMods(key);
  if (!root || isImportMark(key)) return null;
  const rel = String(key).slice(root.length);
  const cut = rel.lastIndexOf('/');
  if (cut < 0 || rel.slice(cut + 1).toLowerCase() !== 'disable.it') return null;
  const id = rel.slice(0, cut);
  return id.includes('/') ? null : id;
}

// The sentinel is a mod with nothing in it but a name. The game lists it, the
// menu selects it, and Enter on it is the import.
export const IMPORT_METADATA = `<?xml version="1.0" encoding="UTF-8"?>
<metadata>
  <name>IMPORT MOD</name>
  <directory>${IMPORT_DIR}</directory>
  <description>Add a mod from this device, or from the browser.</description>
  <version>1</version>
</metadata>
`;

// ---- the store ---------------------------------------------------------------

// Round 86c: a database can exist at this version WITHOUT the stores in it.
// `indexedDB.open(name)` with no version creates an empty database at version
// 1, and an upgrade that is interrupted can leave one behind too; after that
// `open(name, 1)` sees a current version and never fires onupgradeneeded, so
// the stores are never made and every import fails for the life of the origin
// with "One of the specified object stores was not found" -- with no way out
// but clearing site data. So the stores are checked after opening, and a
// database missing any of them is reopened one version up to create them.
const STORES = [F_STORE, M_STORE, S_STORE];
const makeStores = (db) => {
  for (const s of STORES) if (!db.objectStoreNames.contains(s)) db.createObjectStore(s);
};
export function openModDb() {
  // The first open names no version on purpose: it opens whatever is there at
  // whatever version it is at (asking for 1 fails outright on a database that
  // has been repaired to 2), and creates it at version 1 if it is absent. The
  // store check below is what makes that safe.
  const open = (version) => new Promise((resolve, reject) => {
    const req = version ? indexedDB.open(MODS_DB, version) : indexedDB.open(MODS_DB);
    req.onupgradeneeded = () => makeStores(req.result);   // '<id>/<rel>' -> {bytes}, '<id>' -> {...}, fs key -> {bytes}
    req.onsuccess = () => {
      const db = req.result;
      db.onversionchange = () => db.close();
      resolve(db);
    };
    req.onerror = () => reject(req.error);
  });
  return new Promise((resolve, reject) => {
    if (typeof indexedDB === 'undefined') { resolve(null); return; }
    open(0).then((db) => {
      if (STORES.every((s) => db.objectStoreNames.contains(s))) { resolve(db); return; }
      const next = db.version + 1;
      db.close();
      open(next).then(resolve, reject);
    }, reject);
  });
}

const keyRangeForPrefix = (prefix) => (typeof IDBKeyRange !== 'undefined' && IDBKeyRange && typeof IDBKeyRange.bound === 'function'
  ? IDBKeyRange.bound(prefix, `${prefix}\uffff`) : null);

const cursorAll = (db, store, range = null) => new Promise((resolve, reject) => {
  let settled = false;
  const ok = (v) => { if (!settled) { settled = true; resolve(v); } };
  const fail = (e) => { if (!settled) { settled = true; reject(e || new Error('IndexedDB read failed')); } };
  try {
    const tx = db.transaction(store, 'readonly');
    const st = tx.objectStore(store);
    const req = range != null ? st.openCursor(range) : st.openCursor();
    const out = [];
    req.onsuccess = () => {
      try {
        const c = req.result;
        if (!c) { ok(out); return; }
        out.push({ key: c.key, value: c.value });
        c.continue();
      } catch (e) { fail(e); }
    };
    req.onerror = () => fail(req.error);
    if (tx) {
      tx.onerror = () => fail(tx.error || req.error);
      tx.onabort = () => fail(tx.error || req.error);
    }
  } catch (e) { fail(e); }
});

// Reads ONLY lightweight keys (never deserializes large external blobs, so a single
// corrupt Chromium LevelDB blob cannot abort the transaction).
const readStoreKeys = (db, store, range = null) => new Promise((resolve, reject) => {
  let settled = false;
  const ok = (v) => { if (!settled) { settled = true; resolve(v); } };
  const fail = (e) => { if (!settled) { settled = true; reject(e || new Error('IndexedDB key scan failed')); } };
  try {
    const tx = db.transaction(store, 'readonly');
    const st = tx.objectStore(store);
    if (typeof st.openKeyCursor === 'function') {
      const req = range != null ? st.openKeyCursor(range) : st.openKeyCursor();
      const keys = [];
      req.onsuccess = () => {
        try {
          const c = req.result;
          if (!c) { ok(keys); return; }
          keys.push(c.key);
          c.continue();
        } catch (e) { fail(e); }
      };
      req.onerror = () => fail(req.error);
      if (tx) { tx.onerror = () => fail(tx.error || req.error); tx.onabort = () => fail(tx.error || req.error); }
      return;
    }
    if (typeof st.getAllKeys === 'function') {
      const req = range != null ? st.getAllKeys(range) : st.getAllKeys();
      req.onsuccess = () => ok(Array.isArray(req.result) ? req.result : []);
      req.onerror = () => fail(req.error);
      if (tx) { tx.onerror = () => fail(tx.error || req.error); tx.onabort = () => fail(tx.error || req.error); }
      return;
    }
    fail(new Error('key cursor unavailable'));
  } catch (e) { fail(e); }
});

const readStoreOne = (db, store, key) => new Promise((resolve) => {
  let settled = false;
  const done = (r) => { if (!settled) { settled = true; resolve(r); } };
  try {
    const tx = db.transaction(store, 'readonly');
    const st = tx.objectStore(store);
    if (typeof st.get !== 'function') { done({ ok: false, error: new Error('get unavailable') }); return; }
    const req = st.get(key);
    req.onsuccess = () => done({ ok: true, value: req.result });
    req.onerror = () => done({ ok: false, error: req.error || new Error('IndexedDB get failed') });
    if (tx) {
      tx.onerror = () => done({ ok: false, error: tx.error || req.error || new Error('IndexedDB transaction error') });
      tx.onabort = () => done({ ok: false, error: tx.error || req.error || new Error('IndexedDB transaction aborted') });
    }
  } catch (e) { done({ ok: false, error: e }); }
});

// Issue #39: resilient IndexedDB store reader. Uses the fast openCursor() path on
// healthy databases and automatically falls back to openKeyCursor() + isolated
// per-key get() when a large external blob fails ("Failed to read large IndexedDB
// value"), skipping only the unreadable record(s) instead of aborting the whole read.
export async function readStoreResilient(db, store, opts = null) {
  const o = opts || {};
  const range = o.range != null ? o.range : null;
  const onError = typeof o.onError === 'function' ? o.onError : null;
  try {
    return await cursorAll(db, store, range);
  } catch (cursorErr) {
    let keys;
    try {
      keys = await readStoreKeys(db, store, range);
    } catch {
      if (onError) onError(null, cursorErr);
      return [];
    }
    const out = [];
    for (const key of keys) {
      const res = await readStoreOne(db, store, key);
      if (res.ok && res.value !== undefined) out.push({ key, value: res.value });
      else if (onError) onError(key, res.error || cursorErr);
    }
    return out;
  }
}

const knownCorruptSet = () => {
  const arr = typeof window !== 'undefined' && Array.isArray(window.isaacCorruptMods) ? window.isaacCorruptMods : null;
  return arr && arr.length ? new Set(arr) : null;
};

// a mod written before round 76 has no `enabled`, and an absent flag means on
const withDefaults = (m) => {
  const corrupt = !!(m && m.corrupt) || !!(knownCorruptSet() && m && knownCorruptSet().has(m.id));
  return Object.assign({}, m, { enabled: corrupt ? false : m.enabled !== false, corrupt });
};
export async function listMods(db, opts = null) {
  const o = opts || {};
  const bad = [];
  const rows = await readStoreResilient(db, M_STORE, {
    onError: (key, err) => {
      if (key != null) bad.push({ id: String(key), name: String(key), files: 0, bytes: 0, added: 0, enabled: false, corrupt: true });
      if (typeof o.onError === 'function') o.onError(key, err);
    },
  });
  const list = rows.filter((x) => x && x.value).map((x) => withDefaults(x.value));
  const seen = new Set(list.map((m) => m.id));
  for (const b of bad) if (!seen.has(b.id)) list.push(b);
  return list.sort((a, b) => String(a.name || a.id || '').localeCompare(String(b.name || b.id || '')));
}
export const listModFiles = (db, opts = null) => readStoreResilient(db, F_STORE, opts);
export const listModState = (db, opts = null) => readStoreResilient(db, S_STORE, opts);

export const getMod = (db, id) => new Promise((resolve) => {
  try {
    const req = db.transaction(M_STORE, 'readonly').objectStore(M_STORE).get(id);
    req.onsuccess = () => resolve(req.result ? withDefaults(req.result) : null);
    req.onerror = () => resolve(null);
  } catch { resolve(null); }
});

// Importing over a mod that is already there replaces it. The old files go
// first, in the same transaction: a version that dropped a file would otherwise
// leave it behind for the seed to find.
export function putMod(db, mod, files) {
  return new Promise((resolve, reject) => {
    const tx = db.transaction([F_STORE, M_STORE], 'readwrite');
    const fs = tx.objectStore(F_STORE), ms = tx.objectStore(M_STORE);
    fs.delete(IDBKeyRange.bound(`${mod.id}/`, `${mod.id}/\uffff`));
    for (const f of files) fs.put({ bytes: f.bytes }, `${mod.id}/${f.name}`);
    ms.put(mod, mod.id);
    tx.oncomplete = () => resolve(mod);
    tx.onerror = () => reject(tx.error);
    tx.onabort = () => reject(tx.error || new Error('the mod store refused the write (out of space?)'));
  });
}

// Removing a mod takes its files, its index row and any state the game wrote for
// it. Everything is keyed by the id, so nothing outside it can be caught up.
// Operates strictly by key/key-range (never calls get(id)) so corrupt records
// whose blobs fail to read can always be cleanly deleted.
export function deleteMod(db, id) {
  return new Promise((resolve, reject) => {
    const tx = db.transaction([F_STORE, M_STORE, S_STORE], 'readwrite');
    const fRange = keyRangeForPrefix(`${id}/`);
    if (fRange) tx.objectStore(F_STORE).delete(fRange);
    tx.objectStore(M_STORE).delete(id);
    for (const r of GUEST_ROOTS) {
      const sRange = keyRangeForPrefix(`${r}${id}/`);
      if (sRange) tx.objectStore(S_STORE).delete(sRange);
    }
    tx.oncomplete = () => {
      if (typeof window !== 'undefined' && Array.isArray(window.isaacCorruptMods)) {
        window.isaacCorruptMods = window.isaacCorruptMods.filter((x) => x !== id);
      }
      resolve(true);
    };
    tx.onerror = () => reject(tx.error);
    tx.onabort = () => reject(tx.error || new Error('delete aborted'));
  });
}

export function putModState(db, key, bytes) {
  return new Promise((resolve, reject) => {
    const tx = db.transaction(S_STORE, 'readwrite');
    if (bytes) tx.objectStore(S_STORE).put({ bytes }, key); else tx.objectStore(S_STORE).delete(key);
    tx.oncomplete = () => resolve(true);
    tx.onerror = () => reject(tx.error);
    tx.onabort = () => reject(tx.error || new Error('update aborted'));
  });
}

// The flag the engine will not keep for us.
export function setModEnabled(db, id, enabled) {
  return new Promise((resolve, reject) => {
    const tx = db.transaction(M_STORE, 'readwrite'), st = tx.objectStore(M_STORE);
    const want = String(id || '').toLowerCase();
    const req = st.get(id);
    req.onsuccess = () => {
      const m = req.result;
      if (m) {
        m.enabled = !!enabled;
        st.put(m, id);
        return;
      }
      // fs_key() lowercases disable.it paths; fall back to case-insensitive key match (#43).
      if (!want || typeof st.openCursor !== 'function') return;
      const cur = st.openCursor();
      cur.onsuccess = () => {
        const c = cur.result;
        if (!c) return;
        if (String(c.key).toLowerCase() === want) {
          const rec = c.value;
          if (rec) { rec.enabled = !!enabled; c.update(rec); }
          return;
        }
        c.continue();
      };
    };
    tx.oncomplete = () => resolve(true);
    tx.onerror = () => reject(tx.error);
    tx.onabort = () => reject(tx.error || new Error('update aborted'));
  });
}

// ---- what a mod may be called ------------------------------------------------

// A path out of an archive is not to be trusted: `..`, a drive letter or a
// leading slash would all seed outside mods/, and one of those lands on a save.
export function safeRel(p) {
  const s = String(p == null ? '' : p).replace(/\\/g, '/').replace(/^\/+/, '');
  if (!s || s.length > 240) return null;
  if (/^[A-Za-z]:/.test(s)) return null;
  const parts = s.split('/');
  for (const seg of parts) {
    if (!seg || seg === '.' || seg === '..') return null;
    // eslint-disable-next-line no-control-regex
    if (/[\u0000-\u001f:*?"<>|]/.test(seg)) return null;
  }
  return parts.join('/');
}

// The import row's folder, and the id an import would have to produce to collide
// with it. modId() turns a space into a dash, so the second is the one that can
// actually happen; both are refused.
const RESERVED = new Set([IMPORT_DIR, IMPORT_DIR.trim().replace(/\s+/g, '-')]);

export function modId(name) {
  const s = String(name == null ? '' : name).toLowerCase().replace(/[^a-z0-9._-]+/g, '-').replace(/^[-.]+|[-.]+$/g, '');
  return s.slice(0, 64) || null;
}

// Archives are packed with the mod folder inside them as often as not, and a mod
// whose metadata.xml sits one level down does not load. Peel single roots off
// until the metadata is at the top, or until there is nothing single about it.
export function stripRoots(entries) {
  let e = entries, peeled = null;
  for (let i = 0; i < 4; i++) {
    if (e.some((x) => x.name.toLowerCase() === 'metadata.xml')) break;
    const roots = new Set(e.map((x) => x.name.split('/')[0] + (x.name.includes('/') ? '' : '\u0000')));
    if (roots.size !== 1) break;
    const root = e[0].name.split('/')[0];
    if (!e.every((x) => x.name.startsWith(root + '/'))) break;
    peeled = root;
    e = e.map((x) => ({ name: x.name.slice(root.length + 1), bytes: x.bytes }));
  }
  return { entries: e, root: peeled };
}

const textOf = (bytes) => new TextDecoder('utf-8', { fatal: false }).decode(bytes);

export function readMetadata(bytes) {
  const text = textOf(bytes);
  const pick = (tag) => {
    const m = new RegExp(`<${tag}\\s*>([\\s\\S]*?)</${tag}\\s*>`, 'i').exec(text);
    const t = m ? m[1].replace(/<!\[CDATA\[([\s\S]*?)\]\]>/g, '$1').trim() : '';
    return t && t.length <= 120 ? t : null;
  };
  return { name: pick('name'), directory: pick('directory') };
}

// Entries in, a mod out: the id it will live under, the name the menu shows, and
// the files as they will be seeded. A mod with no metadata.xml gets one, because
// the game skips a folder without it and "nothing happened" is a bad answer.
export function planMod(rawEntries, fallback) {
  const dropped = [];
  const cleaned = [];
  for (const e of rawEntries) {
    const rel = safeRel(e.name);
    if (!rel) { dropped.push(e.name); continue; }
    cleaned.push({ name: rel, bytes: e.bytes });
  }
  if (!cleaned.length) throw new Error('nothing in it that could be a mod file');
  const { entries, root } = stripRoots(cleaned);
  const meta = entries.find((x) => x.name.toLowerCase() === 'metadata.xml');
  const m = meta ? readMetadata(meta.bytes) : { name: null, directory: null };
  const name = m.name || root || fallback || 'mod';
  const id = modId(m.directory) || modId(root) || modId(fallback) || modId(name);
  if (!id) throw new Error('no usable name for this mod');
  if (RESERVED.has(id)) throw new Error(`"${id}" is the name of the import row itself`);
  const files = entries.slice();
  let added = false;
  if (!meta) {
    files.push({ name: 'metadata.xml', bytes: new TextEncoder().encode(
      `<?xml version="1.0" encoding="UTF-8"?>\n<metadata>\n  <name>${name.replace(/[<>&]/g, '')}</name>\n`
      + `  <directory>${id}</directory>\n  <description>imported</description>\n  <version>1</version>\n</metadata>\n`) });
    added = true;
  }
  const bytes = files.reduce((n, f) => n + f.bytes.length, 0);
  return { mod: { id, name, files: files.length, bytes, added: Date.now(), enabled: true }, files, dropped, madeMetadata: added };
}

// ---- reading what the picker handed over -------------------------------------

// One archive, or a directory's worth of files. A File carries
// webkitRelativePath when it came from the directory picker, which is the only
// way the browser tells us the shape of what was chosen.
// A drop carries either: `webkitGetAsEntry` walks a folder, and a lone file
// comes back as one entry with no slash in its name, which is how the caller
// tells the two apart. A browser without the API answers null and the caller
// falls back to the plain file list.
export async function entriesFromDrop(dt) {
  const items = dt && dt.items ? Array.from(dt.items) : [];
  const roots = items.map((it) => (it.webkitGetAsEntry ? it.webkitGetAsEntry() : null)).filter(Boolean);
  if (!roots.length) return null;
  const readDir = (dir) => new Promise((res, rej) => {
    const r = dir.createReader(), acc = [];
    const step = () => r.readEntries((batch) => { if (!batch.length) { res(acc); return; } acc.push(...batch); step(); }, rej);
    step();
  });
  const asFile = (e) => new Promise((res, rej) => e.file(res, rej));
  const out = [];
  const walk = async (entry, prefix) => {
    if (entry.isFile) {
      const f = await asFile(entry);
      out.push({ name: prefix + entry.name, bytes: new Uint8Array(await f.arrayBuffer()) });
      return;
    }
    for (const child of await readDir(entry)) await walk(child, `${prefix}${entry.name}/`);
  };
  for (const r of roots) await walk(r, '');
  return out;
}

export async function importFrom(fileList) {
  const files = Array.from(fileList || []);
  if (!files.length) throw new Error('nothing chosen');
  const dir = files.find((f) => f.webkitRelativePath);
  if (dir || files.length > 1) {
    const entries = [];
    for (const f of files) {
      const rel = f.webkitRelativePath || f.name;
      entries.push({ name: rel, bytes: new Uint8Array(await f.arrayBuffer()) });
    }
    const top = (dir && dir.webkitRelativePath.split('/')[0]) || null;
    return { entries, fallback: top };
  }
  const f = files[0];
  return archiveEntries(new Uint8Array(await f.arrayBuffer()), f.name);
}

// One archive, whatever it arrived as.
export async function archiveEntries(bytes, name) {
  const kind = archiveKind(bytes.subarray(0, Math.min(16, bytes.length)));
  if (kind === 'rar' || kind === '7z') {
    throw new Error(`this is a .${kind}, and nothing in a browser can open one. `
      + 'Extract it and drop the folder instead.');
  }
  if (kind !== 'zip') throw new Error('not a zip archive, and not a folder');
  const buf = bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + bytes.byteLength);
  return { entries: await unzip(buf), fallback: String(name).replace(/\.[^.]+$/, '') };
}

// ---- the browser: a catalogue on a CDN ---------------------------------------

// Pinned jsDelivr GitHub URL -> immediate fallback origins when jsDelivr answers
// a cold 403 or 5xx: GitHub Raw first (CORS *, no 60s cold-403), then Fastly
// jsDelivr (alternate CDN edge if raw.githubusercontent.com is firewalled).
// Only matches pinned 40-hex commit SHAs; packs and indexes remain sha256-verified.
export function jsdelivrFallbacks(url) {
  const m = /^https:\/\/cdn\.jsdelivr\.net\/gh\/([^/@]+)\/([^/@]+)@([0-9a-f]{40})\/(.+)$/i.exec(String(url || ''));
  if (!m) return [];
  const [, owner, repo, sha, rest] = m;
  return [
    `https://raw.githubusercontent.com/${owner}/${repo}/${sha}/${rest}`,
    `https://fastly.jsdelivr.net/gh/${owner}/${repo}@${sha}/${rest}`,
  ];
}
async function fetchWithFallback(url, init, fetchFn) {
  const get = fetchFn || ((u, i) => fetch(u, i));
  let firstErr = null;
  let r = null;
  try {
    r = await get(url, init);
    if (r.ok || (r.status !== 403 && r.status < 500)) return r;
  } catch (e) { firstErr = e; }
  for (const alt of jsdelivrFallbacks(url)) {
    try {
      const r2 = await get(alt, init);
      if (r2.ok) return r2;
    } catch { /* try next origin */ }
  }
  if (r) return r;
  throw firstErr;
}

// modpack.py writes `catalogue.json` and the parts beside it. Nothing is in the
// build: the catalogue is fetched when the browser is opened, and a mod's parts
// only when it is asked for.
export async function fetchCatalogue(base) {
  if (!base) throw new Error('no catalogue is configured for this build');
  const root = String(base).replace(/\/$/, '');
  const r = await fetchWithFallback(`${root}/catalogue.json`, { cache: 'no-cache' });
  if (!r.ok) throw new Error(`the catalogue answered ${r.status}`);
  const j = await r.json();
  if (!j || !Array.isArray(j.mods)) throw new Error('that is not a catalogue');
  // A catalogue built before modpack.py kept whole descriptions cut them at 400
  // characters; a descriptions.json beside it, when there is one, has them whole.
  try {
    const d = await fetchWithFallback(`${root}/descriptions.json`, { cache: 'no-cache' });
    const full = d.ok ? await d.json() : null;
    mergeDescriptions(j, full);
  } catch { /* the short ones stand */ }
  return j;
}
// Round 95: what installing `id` downloads. A catalogue entry may carry `requires`
// (catalogue ids, from its Steam Workshop page's Required items, modpack.py): those
// come first, each after its own, and the mod last. Anything already in `installed`
// is skipped along with what it needs; a cycle is cut where it closes; a requirement
// the catalogue does not list is named in `missing`, and nothing is installed then.
export function requiredChain(entries, id, installed = new Set()) {
  const byId = new Map((entries || []).map((e) => [e.id, e]));
  const order = [], missing = [], done = new Set();
  const visit = (x, open) => {
    if (done.has(x) || open.has(x)) return;
    if (installed.has(x)) return;
    const e = byId.get(x);
    if (!e) { if (!missing.includes(x)) missing.push(x); return; }
    open.add(x);
    for (const r of Array.isArray(e.requires) ? e.requires : []) visit(r, open);
    open.delete(x);
    done.add(x);
    order.push(e);
  };
  visit(id, new Set());
  return { order, missing };
}

// The whole description for every catalogue entry the file names, marked as whole.
export function mergeDescriptions(catalogue, full) {
  const texts = full && full.descriptions && typeof full.descriptions === 'object' ? full.descriptions : null;
  if (!texts) return 0;
  let n = 0;
  for (const m of catalogue.mods) {
    const t = texts[m.id];
    if (typeof t === 'string' && t.length >= String(m.description || '').length) { m.description = t; m.whole = true; n++; }
  }
  return n;
}

// The parts of one mod, joined back into the zip they were cut from. Each part
// is under jsDelivr's 20 MB ceiling, which is why there is more than one.
export async function fetchMod(base, entry, onProgress, fetchFn) {
  const root = String(base).replace(/\/$/, '');
  const get = fetchFn || ((url) => fetch(url));
  const parts = [];
  // Round 82: in bytes, not in parts. A mod that is one 19 MB part reported
  // nothing until it had arrived, which is a menu that looks hung. The body is
  // read as a stream and every chunk moves the number; the total is the size the
  // catalogue already carries, so it is known before the first byte.
  let got = 0;
  const want = entry.bytes || 0;
  for (let i = 0; i < entry.parts; i++) {
    const r = await fetchWithFallback(`${root}/m/${entry.id}.${i}.bin`, undefined, get);
    if (!r.ok) throw Object.assign(new Error(`part ${i + 1} of ${entry.parts} answered ${r.status}`), { status: r.status });
    if (!r.body || !r.body.getReader) {                 // no streams: one lump, one report
      const b = new Uint8Array(await r.arrayBuffer());
      parts.push(b); got += b.length;
      if (onProgress) onProgress(got, want);
      continue;
    }
    const reader = r.body.getReader(), piece = [];
    for (;;) {
      const { done, value } = await reader.read();
      if (done) break;
      piece.push(value); got += value.length;
      if (onProgress) onProgress(got, want);
    }
    const n = piece.reduce((a, p) => a + p.length, 0), one = new Uint8Array(n);
    let at0 = 0;
    for (const p of piece) { one.set(p, at0); at0 += p.length; }
    parts.push(one);
  }
  const total = parts.reduce((n, p) => n + p.length, 0);
  const out = new Uint8Array(total);
  let at = 0;
  for (const p of parts) { out.set(p, at); at += p.length; }
  return out;
}

// ---- packed mods (round 107) ---------------------------------------------------
// A mod too big to be seeded (Fiend Folio: 20,814 files, 667 MB) is shipped as
// content-addressed packs and an index (modpack.py --packed): `pk/<hash>.idx`, a
// gzip'd JSON index, and `pk/<hash>.bin`, packs of whole files (raw or raw
// deflate) behind an "IMPK" magic, every one a name that is the start of its own
// sha256. A catalogue entry says so with `packed: {base, index, indexBytes,
// eagerBytes, storedBytes}` and `parts: 0`.
//
// Installing one downloads the index and the eager lane (every .lua, the XML,
// what the boot reads, and a blob of every WAV's header) into the Cache API,
// nothing else; the mods store gets a row with `packed` and no files. At boot
// the files are registered by name and size (boot_web.mjs), the engine reads
// them in place at the offsets it asks for (host_shims_fs.c ranged entries), and
// the page answers each read from the header blob or a pack it holds at once,
// or from a pack it fetches (Cache API, then the network) by suspending it.
// No range requests: jsDelivr's cannot be trusted (portable.py), and a pack is
// small enough to fetch whole.
export const PACK_CACHE = 'isaac-modpacks-v1';
const PACK_KEY = 'https://modpacks.isaac.invalid/';          // the cache's key space: a pack is its name, wherever it came from
export const isPacked = (m) => !!(m && m.packed && m.packed.index);
// A packed mod is a very large one: with Fiend Folio the game's memory goes from
// 640 MiB to about 1.2 GB, which a phone's browser does not give a page. A
// touch-first device that does not report 8 GB is told so in the list, rather
// than let run out of memory in the middle of a boot. (deviceMemory is Chrome's
// and stops at 8; a browser without it is judged by its pointer alone.)
export const smallDevice = (env = globalThis) => {
  const coarse = typeof env.matchMedia === 'function' && !!env.matchMedia('(pointer: coarse)').matches;
  const mem = env.navigator ? env.navigator.deviceMemory : undefined;
  return coarse && !(mem >= 8);
};
export const NEEDS_COMPUTER = 'NEEDS A COMPUTER';
const hexOf = (buf) => Array.from(new Uint8Array(buf), (b) => b.toString(16).padStart(2, '0')).join('');
export async function sha256Hex(bytes) { return hexOf(await crypto.subtle.digest('SHA-256', bytes)); }
// a pack or an index is named after its bytes: the name (less its extension) is
// the start of their sha256
export async function namedRight(name, bytes) {
  const want = String(name).replace(/\.[a-z]+$/i, '').toLowerCase();
  return /^[0-9a-f]{16,64}$/.test(want) && (await sha256Hex(bytes)).startsWith(want);
}
// Drain a ReadableStream chunk-by-chunk without Response.arrayBuffer(), which in
// Chromium retains a native renderer copy outside V8 GC (cf. boot_web.mjs drain()).
async function drainReadable(readable) {
  const rd = readable.getReader(), parts = [];
  let n = 0;
  for (;;) {
    const c = await rd.read();
    if (c.done) break;
    parts.push(c.value); n += c.value.length;
  }
  if (parts.length === 1) return parts[0];
  const out = new Uint8Array(n);
  let o = 0;
  for (const p of parts) { out.set(p, o); o += p.length; }
  return out;
}
async function responseBytes(r) {
  return r.body && typeof r.body.getReader === 'function' ? drainReadable(r.body) : new Uint8Array(await r.arrayBuffer());
}
async function streamed(bytes, format) {
  const ds = new DecompressionStream(format), w = ds.writable.getWriter();
  const outP = drainReadable(ds.readable);
  w.write(bytes).catch(() => {});
  w.close().catch(() => {});
  return outP;
}
export const gunzipBytes = (bytes) => streamed(bytes, 'gzip');
export const inflateRawBytes = (bytes) => streamed(bytes, 'deflate-raw');

// IMPK codec 2: compressed 16-bit PCM WAV body (stored as u32 LE trailerLen |
// trailer | encodedAudio, e.g. MP3 VBR -q:a 4 or lossless FLAC -8), rehydrated
// back to exact RIFF/WAVE bytes using the WAV header already held in `mod.heads`
// and off-main-thread OfflineAudioContext.decodeAudioData() (universal across
// Chrome, Edge, Firefox, Safari/iOS, file://, and about:srcdoc .svg builds).
const IS_LITTLE_ENDIAN = new Uint8Array(new Uint16Array([1]).buffer)[0] === 1;
const audioDecodeCtxs = new Map();         // sampleRate -> OfflineAudioContext (four most recently used rates)
function parseWavFmt(hdr) {
  if (!hdr || hdr.length < 28 || hdr[0] !== 0x52 || hdr[1] !== 0x49 || hdr[2] !== 0x46 || hdr[3] !== 0x46) {
    throw new Error('bad WAV header');
  }
  let p = 12;
  while (p + 8 <= hdr.length) {
    const sz = (hdr[p + 4] | (hdr[p + 5] << 8) | (hdr[p + 6] << 16) | (hdr[p + 7] << 24)) >>> 0;
    if (hdr[p] === 0x66 && hdr[p + 1] === 0x6d && hdr[p + 2] === 0x74 && hdr[p + 3] === 0x20 && p + 24 <= hdr.length) {
      const afmt = hdr[p + 8] | (hdr[p + 9] << 8);
      const ch = hdr[p + 10] | (hdr[p + 11] << 8);
      const rate = (hdr[p + 12] | (hdr[p + 13] << 8) | (hdr[p + 14] << 16) | (hdr[p + 15] << 24)) >>> 0;
      const bps = hdr[p + 22] | (hdr[p + 23] << 8);
      return { afmt, ch, rate, bps };
    }
    p += 8 + sz + (sz & 1);
  }
  throw new Error('WAV header missing fmt chunk');
}
function decodeAudioBrowser(audioBytes, ch, rate) {
  const Ctx = (typeof OfflineAudioContext === 'function' && OfflineAudioContext)
    || (typeof webkitOfflineAudioContext === 'function' && webkitOfflineAudioContext)
    || null;
  if (!Ctx) throw new Error('OfflineAudioContext unavailable for packed audio');
  let ctx = audioDecodeCtxs.get(rate);
  if (ctx) audioDecodeCtxs.delete(rate);
  else {
    ctx = new Ctx(Math.max(1, ch), 1, rate);
    if (audioDecodeCtxs.size >= 4) {
      const oldest = audioDecodeCtxs.keys().next().value;
      const old = audioDecodeCtxs.get(oldest);
      audioDecodeCtxs.delete(oldest);
      // OfflineAudioContext normally has no close method. Drop our reference
      // even on implementations where optional cleanup throws or rejects.
      if (typeof old.close === 'function') {
        try { Promise.resolve(old.close()).catch(() => {}); } catch { /* already closed */ }
      }
    }
  }
  audioDecodeCtxs.set(rate, ctx);
  // Always copy audioBytes into its own ArrayBuffer: decodeAudioData detaches its input.
  return ctx.decodeAudioData(new Uint8Array(audioBytes).buffer);
}
export async function decodeAudioWav(hdr, stored, size, decodeAudio) {
  if (!stored || stored.length < 5) throw new Error('truncated codec 2 audio');
  const trailerLen = (stored[0] | (stored[1] << 8) | (stored[2] << 16) | (stored[3] << 24)) >>> 0;
  if (4 + trailerLen >= stored.length) throw new Error('invalid codec 2 trailer');
  if (!hdr || !hdr.length || hdr.length + trailerLen > size) throw new Error('codec 2 requires WAV header');
  const { afmt, ch, rate, bps } = parseWavFmt(hdr);
  if (afmt !== 1 || bps !== 16 || (ch !== 1 && ch !== 2) || !rate) {
    throw new Error(`unsupported codec 2 WAV format (${afmt}/${ch}/${rate}/${bps})`);
  }
  const audioBytes = stored.subarray(4 + trailerLen);
  const ab = decodeAudio ? await decodeAudio(audioBytes, { channels: ch, sampleRate: rate })
    : await decodeAudioBrowser(audioBytes, ch, rate);
  const out = new Uint8Array(size);
  out.set(hdr, 0);
  const pcmOff = hdr.length, pcmBytes = size - pcmOff - trailerLen;
  const wantFrames = Math.floor(pcmBytes / (ch * 2));
  const gotFrames = Math.min(wantFrames, ab.length | 0);
  const srcCh = ab.numberOfChannels | 0;
  const direct = IS_LITTLE_ENDIAN && (pcmOff & 1) === 0;
  const s16 = direct ? new Int16Array(out.buffer, pcmOff, wantFrames * ch) : new Int16Array(wantFrames * ch);
  for (let c = 0; c < ch; c++) {
    const plane = ab.getChannelData(c < srcCh ? c : 0);
    for (let f = 0, k = c; f < gotFrames; f++, k += ch) {
      const x = plane[f];
      const v = Math.round(x < 0 ? x * 32768 : x * 32767);
      s16[k] = v > 32767 ? 32767 : v < -32768 ? -32768 : v;
    }
  }
  if (!direct) {
    for (let i = 0; i < s16.length; i++) {
      const v = s16[i];
      out[pcmOff + i * 2] = v & 0xff;
      out[pcmOff + i * 2 + 1] = (v >> 8) & 0xff;
    }
  }
  if (trailerLen) out.set(stored.subarray(4, 4 + trailerLen), size - trailerLen);
  return out;
}

// where an entry's packs are: `packed.base` absolute, or relative to the catalogue
export function packBase(catalogueBase, entry) {
  const b = String((entry && entry.packed && entry.packed.base) || 'pk');
  if (/^[a-z][a-z0-9+.-]*:\/\//i.test(b)) return b.replace(/\/+$/, '');
  return `${String(catalogueBase || '').replace(/\/+$/, '')}/${b.replace(/^\/+|\/+$/g, '')}`;
}
// index rows: [path, size, pack (or a list of packs for a split file), offset,
// stored length (or a list), codec 0 raw / 1 raw deflate / 2 audio-decoded WAV,
// sha256 prefix, WAV header length]; packs: [name, stored bytes, lane]; heads: [pack, offset, length]
export function parseIndex(text) {
  const ix = JSON.parse(text);
  if (!ix || ix.v !== 1 || !Array.isArray(ix.packs) || !Array.isArray(ix.f)) throw new Error('not a pack index');
  for (const row of ix.f) {
    const p = Array.isArray(row[2]) ? row[2] : [row[2]];
    const codec = row[5];
    if (typeof row[0] !== 'string' || !safeRel(row[0]) || p.some((i) => !ix.packs[i])) throw new Error(`a bad index row: ${row[0]}`);
    if (codec !== 0 && codec !== 1 && codec !== 2) throw new Error(`unsupported pack codec ${codec}: ${row[0]}`);
    if (codec === 2 && (!(row[7] > 0) || !ix.heads)) throw new Error(`codec 2 requires WAV header: ${row[0]}`);
  }
  for (const [path, i] of ix.alias || []) if (!safeRel(path) || !ix.f[i]) throw new Error(`a bad alias: ${path}`);
  return ix;
}

// Packs, wherever they are: the Cache API first, then `<base>/<name>` (retried,
// then given up on), each checked against its name before it is used or kept.
export function createPackStore(opts) {
  const o = opts || {};
  const fetchFn = o.fetch || ((url, init) => fetch(url, init));
  const cacheApi = o.caches !== undefined ? o.caches : (typeof caches !== 'undefined' ? caches : null);
  const retries = o.retries == null ? 3 : o.retries;
  const backoff = o.backoffMs || [1000, 3000, 9000];
  const coldWaitMs = o.coldWaitMs || 22000, coldTries = o.coldTries == null ? 3 : o.coldTries;
  const sleep = o.sleep || ((ms) => new Promise((r) => setTimeout(r, ms)));
  const log = o.log || (() => {});
  const isOnline = o.isOnline || (() => typeof navigator === 'undefined' || navigator.onLine !== false);
  const stats = { cacheHits: 0, fetched: 0, fetchedBytes: 0, retried: 0, rejected: 0, kept: 0, shared: 0 };
  // a pack being downloaded, by name: a second asker (the game and the background
  // download, say) waits on the same download rather than starting another
  const inflight = new Map();
  // the reads the game waits on that are on the network now, and who to tell when
  // there are none (the background download starts nothing while there are some)
  let urgent = 0;
  const idle = new Set(), keptBy = new Set(), wantedBy = new Set();
  const wanted = new Map();                  // name -> how many such reads want it
  const tell = (set, ...a) => { for (const f of [...set]) { try { f(...a); } catch { /* a listener's own trouble */ } } };
  let cacheP = null;
  const cache = () => {
    if (!cacheApi) return Promise.resolve(null);
    if (!cacheP) cacheP = Promise.resolve().then(() => cacheApi.open(PACK_CACHE)).catch(() => null);
    return cacheP;
  };
  async function cached(name) {
    const c = await cache();
    if (!c) return null;
    try { const r = await c.match(PACK_KEY + name); return r ? await responseBytes(r) : null; } catch { return null; }
  }
  async function keep(name, bytes) {
    const c = await cache();
    if (!c) return false;
    try {
      await c.put(PACK_KEY + name, new Response(bytes, { headers: { 'content-type': 'application/octet-stream' } }));
      stats.kept += 1;
      tell(keptBy, name, bytes.length);
      return true;
    } catch (e) { log(`[mods] ${name} could not be kept: ${e.message}`); return false; }
  }
  const magicOk = (name, b) => !/\.bin$/i.test(name) || (b.length >= 8 && b[0] === 0x49 && b[1] === 0x4d && b[2] === 0x50 && b[3] === 0x4b);
  // a failure says what kind it was: `status` the HTTP answer, `refused` bytes that are not the pack's
  const failure = (msg, extra) => Object.assign(new Error(msg), extra);
  async function download(base, name, size, tries, signal, quiet) {
    if (!isOnline()) throw failure(`${name} unavailable offline`, { offline: true, network: true });
    const n = tries == null ? retries : tries;
    const url0 = `${base}/${name}`;
    const alts = jsdelivrFallbacks(url0);
    const fetchVerified = async (url) => {
      const r = await fetchFn(url, signal ? { signal } : undefined);
      if (!r.ok) throw failure(`HTTP ${r.status}`, { status: r.status });
      const b = await responseBytes(r);
      if (size != null && b.length !== size) throw failure(`${b.length} bytes where ${size} were expected`, { refused: true });
      if (!magicOk(name, b) || !(await namedRight(name, b))) { stats.rejected += 1; throw failure('its bytes are not the ones its name stands for', { refused: true }); }
      stats.fetched += 1; stats.fetchedBytes += b.length;
      return b;
    };
    // A 403 is its own count: jsDelivr answers the first request for a file it has not
    // served with a 403 it then repeats for a minute. For pinned jsDelivr URLs we
    // immediately try GitHub Raw and Fastly jsDelivr before sleeping; only if every
    // origin fails do we wait and retry (starting shorter than 22 s).
    const coldMax = n > 0 ? coldTries : 0;
    const coldSchedule = alts.length && o.coldWaitMs == null ? [3000, 10000, 22000] : null;
    let last = null, plain = 0, cold = 0;
    for (;;) {
      if (last) {
        stats.retried += 1;
        const waitMs = last.status === 403
          ? (coldSchedule ? coldSchedule[Math.min(cold - 1, coldSchedule.length - 1)] : coldWaitMs)
          : backoff[Math.min(plain - 1, backoff.length - 1)];
        await sleep(waitMs);
      }
      try {
        try {
          return await fetchVerified(url0);
        } catch (e) {
          if (signal && signal.aborted) throw e;
          if (!alts.length || (e.status !== 403 && !(e.status >= 500) && (e.status || e.refused))) throw e;
          let refusedAlt = null;
          for (const alt of alts) {
            if (signal && signal.aborted) throw failure(`${name}: called off`, { aborted: true });
            try { return await fetchVerified(alt); }
            catch (ae) {
              if (signal && signal.aborted) throw ae;
              if (ae.refused) refusedAlt = ae;
              if (!quiet) log(`[mods] ${name}: fallback failed (${ae.message})`);
            }
          }
          throw (refusedAlt && e.status !== 403) ? refusedAlt : e;
        }
      } catch (e) {
        last = e;
        // called off (the background download, for a read the game waits on): no retry
        if (signal && signal.aborted) throw failure(`${name}: called off`, { aborted: true });
        // Issue #42: offline browser cannot succeed on retries — fail fast without sleeping
        if (!isOnline()) {
          if (!quiet) log(`[mods] ${name}: offline`);
          throw failure(`${name} unavailable offline`, { offline: true, network: true });
        }
        const more = e.status === 403 ? (cold += 1) <= coldMax : (plain += 1) <= n;
        const nextWait = e.status === 403
          ? (coldSchedule ? coldSchedule[Math.min(cold - 1, coldSchedule.length - 1)] : coldWaitMs)
          : 0;
        if (!quiet) log(`[mods] ${name}: ${e.message}${more ? (e.status === 403 ? `; trying again in ${Math.round(nextWait / 1000)} s` : '; trying again') : ''}`);
        if (!more) break;
      }
    }
    throw failure(`${name} could not be fetched (${last ? last.message : 'no answer'})`,
      { status: last && last.status, refused: !!(last && last.refused), network: !!last && !last.status && !last.refused });
  }
  // The bytes of `name` and where they came from ('cache' or 'net'), and whether
  // they were kept. how: { keep: false, or a function of the name saying whether
  // to keep it; retries: this call's own count; background: true for a fetch
  // nobody is waiting on (it does not count as urgent, and a failed download it
  // joined is not tried again for it, and its failures are its own to say);
  // signal: an AbortSignal that calls it off }.
  async function getFrom(base, name, size, how) {
    const h = how || {};
    const hit = await cached(name);
    if (hit && (size == null || hit.length === size) && magicOk(name, hit)) { stats.cacheHits += 1; return { bytes: hit, from: 'cache', kept: true }; }
    const bg = !!h.background;
    if (!bg) { urgent += 1; wanted.set(name, (wanted.get(name) || 0) + 1); tell(wantedBy, name); }
    try {
      const was = inflight.get(name);
      if (was) {
        try { const r = await was; stats.shared += 1; return { bytes: r.bytes, from: 'net', kept: r.kept }; }
        catch (e) { if (bg) throw e; }            // the game's read tries again on its own count
      }
      const p = download(base, name, size, h.retries, h.signal, bg).then(async (b) => {
        const want = typeof h.keep === 'function' ? h.keep(name) : h.keep !== false;
        return { bytes: b, kept: want ? await keep(name, b) : false };
      });
      inflight.set(name, p);
      p.then(() => {}, () => {}).then(() => { if (inflight.get(name) === p) inflight.delete(name); });
      const r = await p;
      return { bytes: r.bytes, from: 'net', kept: r.kept };
    } finally {
      if (!bg) {
        if (wanted.get(name) > 1) wanted.set(name, wanted.get(name) - 1); else wanted.delete(name);
        if (--urgent === 0) tell(idle);
      }
    }
  }
  // the bytes of `name`; `keep: false` fetches without keeping
  async function get(base, name, size, how) { return (await getFrom(base, name, size, how)).bytes; }
  // strictly cache-only read (never fetches from network, never marks urgent)
  async function getCached(name, size) {
    const hit = await cached(name);
    if (hit && (size == null || hit.length === size) && magicOk(name, hit)) { stats.cacheHits += 1; return hit; }
    return null;
  }
  // whether `name` is kept, without reading it
  async function has(name) {
    const c = await cache();
    if (!c) return false;
    try { return !!(await c.match(PACK_KEY + name)); } catch { return false; }
  }
  // the names of every pack and index kept (one listing, no bodies read)
  async function names() {
    const c = await cache(), out = new Set();
    if (!c || typeof c.keys !== 'function') return out;
    try { for (const req of await c.keys()) { const u = typeof req === 'string' ? req : req.url; if (u.startsWith(PACK_KEY)) out.add(u.slice(PACK_KEY.length)); } }
    catch { /* an unreadable cache lists nothing: every pack is fetched again, and checked */ }
    return out;
  }
  async function drop(names) {
    const c = await cache();
    let n = 0;
    if (c) for (const name of names) { try { if (await c.delete(PACK_KEY + name)) n += 1; } catch { /* gone */ } }
    return n;
  }
  return { get, getFrom, getCached, has, names, drop, stats,
           urgent: () => urgent,
           // whether a read the game waits on wants `name` from the network now; and
           // who to tell, with the name, when such a read starts
           wants: (name) => wanted.has(name),
           onWanted: (f) => { wantedBy.add(f); return () => wantedBy.delete(f); },
           onIdle: (f) => { idle.add(f); return () => idle.delete(f); },
           onKept: (f) => { keptBy.add(f); return () => keptBy.delete(f); } };
}

// Shared by the Wasm reservation, host ENV and both speculative caches.
// A real reservation ceiling and a <=2 GB device are hard safety limits.
// Explicit tiers override heuristics (including the mobile user agent).
export function effectiveLowRamTier(requested, stats = globalThis.window?.isaacWasmMemoryStats,
  nav = globalThis.navigator, memory = Number(nav?.deviceMemory)) {
  if ((stats?.maximumMiB > 0 && stats.maximumMiB <= 320) || (memory > 0 && memory <= 2)) return 2;
  if (requested === '0' || requested === '1' || requested === '2') return Number(requested);
  if (stats?.lowRamTier != null) return stats.lowRamTier;
  return (memory > 0 && memory <= 4) || /Android|iPhone|iPad|iPod|Mobile|CrOS/i.test(nav?.userAgent || '') ? 1 : 0;
}
function budgetMemory(memGb) {
  const m = memGb == null ? Number(globalThis.navigator?.deviceMemory) : Number(memGb);
  const search = globalThis.location?.search;
  const requested = search ? new URLSearchParams(search).get('ISAAC_LOW_RAM') : null;
  const tier = effectiveLowRamTier(requested, undefined, globalThis.navigator, m);
  if (tier >= 2) return 2;
  if (tier === 1) return m > 0 ? Math.min(m, 4) : 3;
  return m;
}

// Memory budgets for packed mods: desktop browsers hold Fiend Folio's full lazy
// lane (~165 MB) in RAM so room transitions never stall on Cache API re-reads.
export function packedBudget(memGb) {
  const m = budgetMemory(memGb);
  if (m >= 8) return { holdBytes: 192 << 20, fileBytes: 64 << 20, warmBytes: 16 << 20 };
  if (m >= 4 || (!(m > 0) && !smallDevice())) return { holdBytes: 96 << 20, fileBytes: 32 << 20, warmBytes: 16 << 20 };
  if (m > 0 && m <= 2) return { holdBytes: 24 << 20, fileBytes: 8 << 20, warmBytes: 0 };
  return { holdBytes: 48 << 20, fileBytes: 16 << 20, warmBytes: 0 };
}

// Release 32/39: device-memory guarded budgets for per-floor opportunistic preloading.
// Desktop (>= 8 GB): up to 24 MiB Worker prefetch (parallel=1, <= 6 first-visit windows) + <= 8 MiB (<= 4 .stb packs) mod warm.
// Low-RAM / Chromebook (4 GB): strictly <= 8 MiB Worker prefetch (parallel=1) + <= 4 MiB mod warm.
// Ultra-low-RAM (<= 2 GB): strictly <= 4 MiB Worker prefetch (parallel=1, <= 3 first-visit) + 0 mod warm.
export function stagePrefetchBudget(memGb, mobile) {
  const m = budgetMemory(memGb);
  if (m >= 8) return { budgetBytes: 24 << 20, maxWindows: 24, firstVisitMax: 6, parallel: 1, modWarmBytes: 8 << 20, modWarmMaxPacks: 4 };
  if (m > 0 && m <= 2) return { budgetBytes: 4 << 20, maxWindows: 4, firstVisitMax: 3, parallel: 1, modWarmBytes: 0, modWarmMaxPacks: 0 };
  if (m > 0 && m < 8) return { budgetBytes: 8 << 20, maxWindows: 8, firstVisitMax: 6, parallel: 1, modWarmBytes: m >= 4 ? (4 << 20) : 0, modWarmMaxPacks: 4 };
  const isMobile = mobile == null ? smallDevice() : !!mobile;
  if (isMobile) return { budgetBytes: 8 << 20, maxWindows: 8, firstVisitMax: 6, parallel: 1, modWarmBytes: 0, modWarmMaxPacks: 0 };
  return { budgetBytes: 16 << 20, maxWindows: 16, firstVisitMax: 6, parallel: 1, modWarmBytes: 8 << 20, modWarmMaxPacks: 4 };
}

// Release 32: per-stage lazy .a archive window trail recorder & persistence
// (localStorage 'isaac-stage-trails'). Captures exact [src, off, len] 1 MiB
// windows touched on each `${stage}:${stageType}` floor and merges them with
// host_preload.c's explicit first-visit lookup windows on future floor entries.
export const STAGE_TRAILS_KEY = 'isaac-stage-trails';
export function createStageTrails(storage, opts) {
  const o = opts || {};
  const key = o.key || STAGE_TRAILS_KEY;
  const stream = o.stream ? String(o.stream) : '';
  const maxPerStage = o.maxPerStage == null ? 32 : o.maxPerStage;
  const maxStages = o.maxStages == null ? 40 : o.maxStages;
  const store = storage !== undefined ? storage : (typeof localStorage !== 'undefined' ? localStorage : null);
  const stages = new Map();                 // stageKey -> [[src, off, len], ...] (MRU order)
  const seenByStage = new Map();            // stageKey -> Set(`${src}@${off}@${len}`)
  let currentKey = null, dirty = false, recordedThisSession = 0;

  // Load persisted stage trails safely; discard stale trails when Stream B changes
  if (store && typeof store.getItem === 'function') {
    try {
      const raw = JSON.parse(store.getItem(key) || 'null');
      const streamMatch = raw && (raw.stream || '') === stream;
      const entries = raw && raw.v === 1 && streamMatch && raw.stages && typeof raw.stages === 'object' ? Object.entries(raw.stages) : [];
      for (const [sk, list] of entries) {
        if (!sk || !Array.isArray(list)) continue;
        const clean = [], seen = new Set();
        for (const w of list) {
          if (!Array.isArray(w) || w.length !== 3) continue;
          const src = String(w[0] || ''), off = Number(w[1]), len = Number(w[2]);
          if (!src || !(off >= 0) || !(len > 0)) continue;
          const k = `${src}@${off}@${len}`;
          if (seen.has(k) || clean.length >= maxPerStage) continue;
          seen.add(k); clean.push([src, off, len]);
        }
        if (clean.length) { stages.set(sk, clean); seenByStage.set(sk, seen); }
      }
      while (stages.size > maxStages) {
        const oldest = stages.keys().next().value;
        stages.delete(oldest); seenByStage.delete(oldest);
      }
    } catch { /* corrupt or blocked storage: start fresh */ }
  }

  function touchStage(sk) {
    if (!stages.has(sk)) return;
    const v = stages.get(sk);
    stages.delete(sk); stages.set(sk, v);
  }
  function flush() {
    if (!dirty || !store || typeof store.setItem !== 'function') return false;
    dirty = false;
    try {
      const obj = {};
      for (const [sk, list] of stages) if (list.length) obj[sk] = list;
      const payload = stream ? { v: 1, stream, stages: obj } : { v: 1, stages: obj };
      store.setItem(key, JSON.stringify(payload));
      return true;
    } catch { return false; }
  }
  function enter(stageKey, enterOpts) {
    if (dirty && !(enterOpts && enterOpts.deferFlush)) flush();
    const sk = stageKey ? String(stageKey) : null;
    currentKey = sk;
    if (!sk) return [];
    touchStage(sk);
    const list = stages.get(sk);
    return list ? list.map((w) => w.slice()) : [];
  }
  function record(src, off, len) {
    if (!currentKey || !src || !String(src).endsWith('.a') || !(off >= 0) || !(len > 0)) return false;
    let list = stages.get(currentKey), seen = seenByStage.get(currentKey);
    if (!list) {
      list = []; seen = new Set();
      stages.set(currentKey, list); seenByStage.set(currentKey, seen);
      while (stages.size > maxStages) {
        const oldest = stages.keys().next().value;
        if (oldest === currentKey) break;
        stages.delete(oldest); seenByStage.delete(oldest);
      }
    } else touchStage(currentKey);
    const wk = `${src}@${off}@${len}`;
    if (seen.has(wk) || list.length >= maxPerStage) return false;
    seen.add(wk);
    list.push([String(src), off | 0, len | 0]);
    recordedThisSession += 1;
    dirty = true;
    return true;
  }
  // Always prioritize recorded empirical stageTrails FIRST: when a stage already
  // has recorded windows, skip speculative first-visit hints completely so repeat
  // visits achieve ~100% precision with zero wasted bandwidth. On a brand-new cold
  // first visit (no trail yet), cap speculative hints to `firstVisitMax` (<= 6).
  function mergePlan(stageKey, explicitWindows, maxWindows = maxPerStage, firstVisitMax = 6) {
    const out = [], seen = new Set();
    const cap = Math.max(0, maxWindows | 0);
    const add = (w, limit) => {
      if (!Array.isArray(w) || w.length !== 3 || out.length >= limit) return;
      const src = String(w[0] || ''), off = Number(w[1]), len = Number(w[2]);
      if (!src || !(off >= 0) || !(len > 0)) return;
      const wk = `${src}@${off}@${len}`;
      if (seen.has(wk)) return;
      seen.add(wk); out.push([src, off, len]);
    };
    const stored = stageKey ? stages.get(String(stageKey)) : null;
    if (stored && stored.length) {
      for (const w of stored) add(w, cap);
      return out;
    }
    const coldCap = Math.min(cap, Math.max(0, firstVisitMax | 0));
    if (Array.isArray(explicitWindows)) for (const w of explicitWindows) add(w, coldCap);
    return out;
  }
  function stats() {
    let totalWindows = 0;
    for (const list of stages.values()) totalWindows += list.length;
    return { stages: stages.size, totalWindows, currentKey, recordedThisSession, stream };
  }
  return { enter, record, mergePlan, flush, stats, get: (sk) => (stages.get(String(sk)) || []).map((w) => w.slice()) };
}

// Canonical stage room .stb & name tokens keyed by `${chapter}:${stageType}`
// (floors 2/4/6/8 map to chapters 1/3/5/7).
const STAGE_MOD_TOKENS = {
  '1:0': ['01.basement', 'basement'], '1:1': ['02.cellar', 'cellar'], '1:2': ['03.burning basement', 'burning_basement'],
  '1:4': ['27.downpour', 'downpour'], '1:5': ['28.dross', 'dross'],
  '3:0': ['04.caves', 'caves'], '3:1': ['05.catacombs', 'catacombs'], '3:2': ['06.flooded caves', 'flooded_caves'],
  '3:4': ['29.mines', 'mines'], '3:5': ['30.ashpit', 'ashpit'],
  '5:0': ['07.depths', 'depths'], '5:1': ['08.necropolis', 'necropolis'], '5:2': ['09.dank depths', 'dank_depths'],
  '5:4': ['31.mausoleum', 'mausoleum'], '5:5': ['32.gehenna', 'gehenna'],
  '7:0': ['10.womb', 'womb'], '7:1': ['11.utero', 'utero'], '7:2': ['12.scarred womb', 'scarred_womb'],
  '7:4': ['33.corpse', 'corpse'], '7:5': ['34.mortis', 'mortis'],
  '9:0': ['13.blue womb', 'blue_womb'],
  '10:0': ['14.sheol', 'sheol'], '10:1': ['15.cathedral', 'cathedral'],
  '11:0': ['16.dark room', 'darkroom'], '11:1': ['17.chest', 'chest'],
  '12:0': ['26.the void', 'void'], '13:0': ['35.home', 'home'],
};

// Release 32: pre-build an O(1) inverted token -> pack-score index ONCE per
// packed mod (at add() time, or lazily) so matchFloorPacks() never scans 17,000+
// mod paths on a floor transition. Tiny .stb room rows (~30-100 files) keep exact
// substring matching while .anm2/.png/.xml/.wav use O(1) token lookups.
export function buildFloorIndex(mod) {
  if (!mod || !mod.index || !Array.isArray(mod.index.packs) || !Array.isArray(mod.index.f)) return null;
  if (mod._floorIdx && mod._floorIdx.len === mod.index.f.length) return mod._floorIdx;
  const packsArr = mod.index.packs;
  const stbRows = [];
  const tokens = new Map();                 // token -> Map(packIdx -> weight)
  const addHit = (tok, pi, w) => {
    if (!tok || tok.length < 3) return;
    let m = tokens.get(tok);
    if (!m) { m = new Map(); tokens.set(tok, m); }
    m.set(pi, (m.get(pi) || 0) + w);
  };
  const indexRowTokens = (path, p, w) => {
    const slash = path.lastIndexOf('/');
    const base = slash >= 0 ? path.slice(slash + 1) : path;
    const dot = base.lastIndexOf('.');
    const stem = dot > 0 ? base.slice(0, dot) : base;
    const parts = path.split(/[^a-z0-9]+/).filter(Boolean);
    const seen = new Set();
    const emit = (tok) => {
      if (!tok || tok.length < 3 || seen.has(tok)) return;
      seen.add(tok);
      if (Array.isArray(p)) {
        for (let j = 0; j < p.length; j++) {
          const pi = p[j];
          if (pi >= 0 && pi < packsArr.length && packsArr[pi][2] !== 'eager') addHit(tok, pi, w);
        }
      } else if (p >= 0 && p < packsArr.length && packsArr[p][2] !== 'eager') {
        addHit(tok, p, w);
      }
    };
    emit(stem);
    if (/^\d{3}\.\d{3}/.test(stem)) emit(stem.slice(0, 7));
    for (let i = 0; i < parts.length; i++) {
      emit(parts[i]);
      if (i + 1 < parts.length) {
        emit(`${parts[i]}_${parts[i + 1]}`);
        emit(`${parts[i]}.${parts[i + 1]}`);
      }
    }
  };
  for (let i = 0; i < mod.index.f.length; i++) {
    const row = mod.index.f[i];
    const path = String(row[0] || '').toLowerCase();
    const p = row[2];
    if (path.endsWith('.stb')) {
      stbRows.push({ path, p });
      continue;
    }
    const w = path.endsWith('.anm2') ? 120
      : path.endsWith('.png') ? 80
      : path.endsWith('.xml') ? 60
      : (path.endsWith('.wav') || path.endsWith('.ogg')) ? 20 : 10;
    indexRowTokens(path, p, w);
  }
  mod._floorIdx = { len: mod.index.f.length, stbRows, tokens };
  return mod._floorIdx;
}

// Release 32: match a Module.isaacFloorHint payload against loaded packed mods'
// pre-built O(1) floor indexes (rooms .stb > .anm2 > .png > .xml > .wav).
// Returns { all, lazy, stb }: `all` for packDownloader.prioritize(), `lazy`
// excluding wav-lane packs, and `stb` (top <= 4 .stb room packs) for warmFloor().
export function matchFloorPacks(modsList, hint, maxPacks = 24) {
  if (!Array.isArray(modsList) || !modsList.length || !hint || typeof hint !== 'object') {
    return { all: [], lazy: [], stb: [] };
  }
  const tokens = [];
  const seenTok = new Set();
  const addTok = (t) => {
    const s = String(t || '').trim().toLowerCase();
    if (s.length < 3 || seenTok.has(s)) return;
    seenTok.add(s); tokens.push(s);
    const norm = s.replace(/[\s-]+/g, '_');
    if (norm !== s && !seenTok.has(norm)) { seenTok.add(norm); tokens.push(norm); }
  };
  if (Array.isArray(hint.modHints)) for (const t of hint.modHints) addTok(t);
  const stage = Number(hint.stage) | 0, stType = Number(hint.stageType) | 0;
  const chap = (stage >= 1 && stage <= 8) ? (stage % 2 === 0 ? stage - 1 : stage) : stage;
  const stageToks = STAGE_MOD_TOKENS[`${chap}:${stType}`];
  if (stageToks) for (const t of stageToks) addTok(t);
  addTok('00.special rooms');
  if (Array.isArray(hint.entities)) {
    for (const pair of hint.entities) {
      if (!Array.isArray(pair) || pair.length < 2) continue;
      const ty = Number(pair[0]) | 0, va = Number(pair[1]) | 0;
      if (ty > 0) addTok(`${String(ty).padStart(3, '0')}.${String(Math.max(0, va)).padStart(3, '0')}`);
    }
  }
  if (!tokens.length) return { all: [], lazy: [], stb: [] };

  const scored = new Map();                 // packName -> { name, lane, size, score, hasStb }
  for (const mod of modsList) {
    const idx = buildFloorIndex(mod);
    if (!idx) continue;
    const packsArr = mod.index.packs;
    const scores = new Int32Array(packsArr.length);
    const stbFlag = new Uint8Array(packsArr.length);
    // Exact substring match on tiny .stb list
    for (let i = 0; i < idx.stbRows.length; i++) {
      const { path, p } = idx.stbRows[i];
      let hit = false;
      for (let k = 0; k < tokens.length; k++) {
        if (path.indexOf(tokens[k]) >= 0) { hit = true; break; }
      }
      if (!hit) continue;
      if (Array.isArray(p)) {
        for (let j = 0; j < p.length; j++) if (p[j] >= 0 && p[j] < scores.length) { scores[p[j]] += 1000; stbFlag[p[j]] = 1; }
      } else if (p >= 0 && p < scores.length) { scores[p] += 1000; stbFlag[p] = 1; }
    }
    // O(1) inverted lookup for all non-.stb assets
    for (let k = 0; k < tokens.length; k++) {
      const hits = idx.tokens.get(tokens[k]);
      if (!hits) continue;
      for (const [pi, w] of hits) scores[pi] += w;
    }
    for (let pi = 0; pi < packsArr.length; pi++) {
      const sc = scores[pi];
      if (!(sc > 0)) continue;
      const [name, size, lane] = packsArr[pi];
      if (lane === 'eager') continue;
      const prev = scored.get(name);
      const hasStb = !!stbFlag[pi] || !!(prev && prev.hasStb);
      if (!prev || sc > prev.score) scored.set(name, { name, lane: lane || 'lazy', size: size || 0, score: sc, hasStb });
      else if (hasStb) prev.hasStb = true;
    }
  }
  const ranked = [...scored.values()].sort((a, b) =>
    ((a.lane === 'wav') - (b.lane === 'wav')) || (b.score - a.score) || (a.size - b.size)
  );
  const all = ranked.slice(0, maxPacks).map((x) => x.name);
  const lazy = ranked.filter((x) => x.lane !== 'wav').slice(0, maxPacks).map((x) => x.name);
  const stb = ranked.filter((x) => x.lane !== 'wav' && x.hasStb).slice(0, 4).map((x) => x.name);
  return { all, lazy, stb };
}

// The packed mods of one boot: which engine paths are theirs, and the bytes of a
// read. `pread` answers a Uint8Array when it can at once (a WAV header out of the
// header blob, a file decoded already, a raw file in a pack held) and a Promise
// of one otherwise. The eager lane is held until unpin()/release(); then the packs
// a read needs are held up to `holdBytes`, and decoded files up to `fileBytes`.
export function createPackedMods(opts) {
  const o = opts || {};
  const store = o.store;
  const holdBytes = o.holdBytes == null ? (48 << 20) : o.holdBytes;
  const fileBytes = o.fileBytes == null ? (16 << 20) : o.fileBytes;
  const onWait = o.onWait || (() => {});
  const decodeAudio = typeof o.decodeAudio === 'function' ? o.decodeAudio : null;
  const clock = o.now || (() => (typeof performance !== 'undefined' ? performance.now() : Date.now()));
  const files = new Map();                 // engine path -> { mod, row, i }
  const mods = new Map();                  // id -> { id, base, index, heads, headAt }
  const packs = new Map(), pinned = new Set(), floorWarmed = new Set(), decoded = new Map(), loading = new Map(), decoding = new Map(), cameFrom = new Map();
  let warmFloorGen = 0;
  // Streamed-once audio (.wav): decoded once and copied into OpenAL/WebAudio, so
  // keeping multi-MB WAVs in `decoded` only evicts hot .anm2/.xml/.stb/.png files.
  // A 1-slot buffer serves sequential chunked preads synchronously and clears at EOF.
  const isStreamOnce = (e) => /\.wav$/i.test(e.row[0]);
  let lastStream = null;
  // A read the game waited on: how many, for how long in all (ms), the longest, how
  // many over 50 ms; and the same by what it waited for -- a pack off the network
  // ('net'), a pack out of the Cache API ('cache'), or only the decoding of a file
  // whose pack was held ('decode').
  const waitKind = () => ({ n: 0, ms: 0, max: 0 });
  const stats = { heads: 0, held: 0, waited: 0, packLoads: 0, bytes: 0, pending: 0, failed: 0,
                  waitMs: 0, waitMax: 0, waitOver50: 0, waitBy: { net: waitKind(), cache: waitKind(), decode: waitKind() } };
  const floorStats = { runs: 0, packs: 0, bytes: 0, evicted: 0, evictedBytes: 0, bailedUrgent: 0, bailedBudget: 0, cancelled: 0, matched: 0 };
  function waitedFor(kind, ms) {
    stats.waitMs += ms; if (ms > stats.waitMax) stats.waitMax = ms; if (ms > 50) stats.waitOver50 += 1;
    const k = stats.waitBy[kind];
    k.n += 1; k.ms += ms; if (ms > k.max) k.max = ms;
  }
  const lru = (map, k) => { const v = map.get(k); if (v !== undefined) { map.delete(k); map.set(k, v); } return v; };
  let packBytes = 0, decodedBytes = 0;
  const putPack = (k, b) => { const prev = packs.get(k); if (prev) packBytes -= prev.length; packs.set(k, b); packBytes += b.length; };
  const delPack = (k) => { const prev = packs.get(k); if (!prev) return; packs.delete(k); floorWarmed.delete(k); packBytes -= prev.length; };
  const putDecoded = (k, b) => { const prev = decoded.get(k); if (prev) decodedBytes -= prev.length; decoded.set(k, b); decodedBytes += b.length; };
  const delDecoded = (k) => { const prev = decoded.get(k); if (!prev) return; decoded.delete(k); decodedBytes -= prev.length; };
  function trim() {
    for (const [k] of packs) { if (packBytes <= holdBytes) break; if (pinned.has(k)) continue; delPack(k); }
    for (const [k] of decoded) { if (decodedBytes <= fileBytes) break; delDecoded(k); }
  }
  function pack(mod, p, bg = false) {
    const [name, size] = mod.index.packs[p];
    const have = lru(packs, name);
    if (have) return have;
    if (!loading.has(name)) {
      stats.packLoads += 1;
      loading.set(name, store.getFrom(mod.base, name, size, bg ? { background: true } : undefined)
        .then((r) => { cameFrom.set(name, r.from); putPack(name, r.bytes); trim(); return r.bytes; })
        .finally(() => loading.delete(name)));
    }
    return loading.get(name);
  }
  async function packCached(mod, p) {
    const [name, size] = mod.index.packs[p];
    if (packs.has(name) || loading.has(name)) return false;
    if (!store || typeof store.getCached !== 'function') return false;
    const bytes = await store.getCached(name, size);
    if (!bytes || packs.has(name)) return false;
    cameFrom.set(name, 'cache');
    putPack(name, bytes);
    trim();
    return true;
  }
  async function add(id, base, index) {
    const mod = { id, base, index, heads: null, headAt: new Map() };
    let at = 0;
    index.f.forEach((row, i) => { if (row[7]) { mod.headAt.set(i, at); at += row[7]; } });
    const eager = [];
    index.packs.forEach((p, i) => { if (p[2] === 'eager') { pinned.add(p[0]); eager.push(i); } });
    if (eager.length) await Promise.all(eager.map((i) => pack(mod, i)));
    if (index.heads) {
      const [p, off, len] = index.heads;
      mod.heads = (await pack(mod, p)).slice(off, off + len);
    }
    mods.set(id, mod);
    index.f.forEach((row, i) => files.set(`mods/${id}/${row[0]}`, { mod, row, i }));
    for (const [path, i] of index.alias || []) files.set(`mods/${id}/${path}`, { mod, row: index.f[i], i });
    // Pre-build O(1) inverted token index once during boot loading screen
    buildFloorIndex(mod);
    return mod;
  }
  function remove(id) {
    for (const [k, e] of files) if (e.mod.id === id) files.delete(k);
    if (lastStream && lastStream.k.startsWith(`${id}#`)) lastStream = null;
    mods.delete(id);
  }
  // the engine paths and sizes of one mod, for registration
  function* paths(id) { for (const [k, e] of files) if (e.mod.id === id) yield [k, e.row[1]]; }
  const key = (e) => `${e.mod.id}#${e.i}`;
  function bodyNow(e) {
    const k = key(e);
    if (lastStream && lastStream.k === k) return lastStream.bytes;
    const d = lru(decoded, k);
    if (d) return d;
    const [, , p, off, ln, codec] = e.row;
    if (codec === 0 && !Array.isArray(p)) {
      const b = lru(packs, e.mod.index.packs[p][0]);
      if (b) return b.subarray(off, off + ln);
    }
    return null;
  }
  // `why`, when given, is told what the read waited for: 'net' over 'cache' over 'decode'
  async function body(e, why, cache = true) {
    const now = bodyNow(e);
    if (now) return now;
    const k = key(e);
    const inflight = decoding.get(k);
    if (inflight) {
      const out = await inflight.promise;
      if (why && inflight.from) why.from = inflight.from;
      return out;
    }
    const slot = { from: 'decode', promise: null };
    slot.promise = (async () => {
      const [path, size, p, off, ln, codec] = e.row;
      const names = (Array.isArray(p) ? p : [p]).map((pi) => e.mod.index.packs[pi][0]);
      const away = names.filter((n) => !packs.has(n));
      let stored;
      if (Array.isArray(p)) {
        const parts = await Promise.all(p.map((pi) => pack(e.mod, pi)));
        stored = new Uint8Array(ln.reduce((a, b) => a + b, 0));
        let at = 0;
        parts.forEach((b, k2) => { stored.set(b.subarray(8, 8 + ln[k2]), at); at += ln[k2]; });
      } else stored = (await pack(e.mod, p)).subarray(off, off + ln);
      if (away.length) slot.from = away.some((n) => cameFrom.get(n) === 'net') ? 'net' : 'cache';
      let out;
      if (codec === 0) out = stored;
      else if (codec === 1) out = await inflateRawBytes(stored);
      else if (codec === 2) {
        const hl = e.row[7], hAt = e.mod.headAt.get(e.i);
        const hdr = hl && hAt != null && e.mod.heads ? e.mod.heads.subarray(hAt, hAt + hl) : null;
        out = await decodeAudioWav(hdr, stored, size, decodeAudio);
      } else throw new Error(`${path}: unsupported pack codec ${codec}`);
      if (out.length !== size) throw new Error(`${path}: ${out.length} bytes out of its pack, ${size} in the index`);
      if (cache && (codec !== 0 || Array.isArray(p))) {
        if (isStreamOnce(e)) lastStream = { k, bytes: out };
        else { putDecoded(k, out); trim(); }
      }
      return out;
    })().finally(() => { if (decoding.get(k) === slot) decoding.delete(k); });
    decoding.set(k, slot);
    const out = await slot.promise;
    if (why && slot.from) why.from = slot.from;
    return out;
  }
  function pread(src, off, len) {
    const e = files.get(src);
    if (!e) return null;
    const size = e.row[1], end = Math.min(size, off + len);
    if (off >= end) return new Uint8Array(0);
    const hl = e.row[7];
    if (hl && end <= hl && e.mod.heads) {
      stats.heads += 1; stats.bytes += end - off;
      const h = e.mod.headAt.get(e.i);
      return e.mod.heads.subarray(h + off, h + end);
    }
    const k = key(e);
    const dropStream = () => { if (end >= size && lastStream && lastStream.k === k && !decoding.has(k)) lastStream = null; };
    const now = bodyNow(e);
    if (now) {
      stats.held += 1; stats.bytes += end - off;
      const slice = now.subarray(off, end);
      dropStream();
      return slice;
    }
    stats.waited += 1; stats.pending += 1;
    onWait(stats.pending, src);
    const t0 = clock(), why = { from: 'decode' };
    return body(e, why).then((b) => {
      stats.bytes += end - off; waitedFor(why.from, clock() - t0);
      const slice = b.subarray(off, end);
      dropStream();
      return slice;
    }, (err) => { stats.failed += 1; throw err; })
      .finally(() => { stats.pending -= 1; onWait(stats.pending, src); });
  }
  // a whole file, only if it is at hand (the engine's whole-file read cannot wait)
  function readNow(src) { const e = files.get(src); return e ? bodyNow(e) : null; }
  // the mod's Lua, for MEMFS: [relative path, bytes]. Decoded concurrently without
  // caching in `decoded` (MEMFS keeps its own copy, and caching 1,900+ Lua files
  // would evict eager assets and churn the LRU).
  async function lua(id) {
    const prefix = `mods/${id}/`, jobs = [];
    for (const [k, e] of files) if (e.mod.id === id && /\.lua$/i.test(k)) jobs.push([k.slice(prefix.length), e]);
    if (!jobs.length) return [];
    const out = new Array(jobs.length);
    let next = 0;
    const workers = Math.min(24, jobs.length);
    await Promise.all(Array.from({ length: workers }, async () => {
      while (next < jobs.length) {
        const i = next++;
        out[i] = [jobs[i][0], await body(jobs[i][1], null, false)];
      }
    }));
    return out;
  }
  // Pre-load already-cached lazy room (.stb) packs from Cache API into `packs` RAM
  // so first room transitions never stall on Cache API reads. Strictly cache-only
  // (never hits the network, never increments urgent / aborts packDownloader),
  // yields between packs, and bails immediately if the game has a pending/urgent read.
  async function warm(warmOpts) {
    const wo = warmOpts || {};
    const budget = wo.maxBytes == null ? Math.min(16 << 20, Math.floor(holdBytes / 3)) : wo.maxBytes;
    const delayMs = wo.delayMs == null ? 80 : wo.delayMs;
    const stbOnly = wo.stbOnly !== false;
    if (!(budget > 0) || !store || typeof store.getCached !== 'function') return { packs: 0, bytes: 0 };
    if (stats.pending > 0 || (typeof store.urgent === 'function' && store.urgent() > 0)) return { packs: 0, bytes: 0 };
    const kept = typeof store.names === 'function' ? await store.names() : null;
    if (kept && kept.size === 0) return { packs: 0, bytes: 0 };
    const cand = [];
    for (const mod of mods.values()) {
      const score = new Int32Array(mod.index.packs.length);
      for (const row of mod.index.f) {
        const p = row[2];
        if (Array.isArray(p)) continue;
        const path = row[0];
        if (/\.stb$/i.test(path)) score[p] += 1000;
        else if (!stbOnly && /\.xml$/i.test(path)) score[p] += 100;
        else if (!stbOnly && /\.anm2$/i.test(path)) score[p] += 10;
      }
      mod.index.packs.forEach(([name, size, lane], pi) => {
        if (lane === 'lazy' && score[pi] > 0 && !packs.has(name) && !loading.has(name) && (!kept || kept.has(name))) {
          cand.push({ mod, pi, name, size, score: score[pi] });
        }
      });
    }
    cand.sort((a, b) => b.score - a.score || a.size - b.size);
    let loaded = 0, bytes = 0;
    for (const c of cand) {
      if (bytes + c.size > budget || packBytes + c.size > holdBytes) continue;
      if (packs.has(c.name) || loading.has(c.name)) continue;
      if (stats.pending > 0 || (typeof store.urgent === 'function' && store.urgent() > 0)) break;
      if (loaded > 0 && delayMs > 0) {
        await new Promise((r) => setTimeout(r, delayMs));
        if (stats.pending > 0 || (typeof store.urgent === 'function' && store.urgent() > 0)) break;
      }
      try {
        if (await packCached(c.mod, c.pi)) { loaded += 1; bytes += c.size; }
      } catch { /* best effort */ }
    }
    return { packs: loaded, bytes };
  }
  // Release 32: strictly cache-only per-floor pack warmer. Evicts prior-floor
  // warmed packs first (Chromebook memcap=660 safety), cancels any previous
  // in-flight floor warm, spaces Cache API reads by 80 ms, and bails immediately
  // if the game has a pending/urgent read. Never touches the network.
  async function warmFloor(packNames, warmOpts) {
    const wo = warmOpts || {};
    const gen = ++warmFloorGen;
    floorStats.runs += 1;
    const list = Array.isArray(packNames) ? packNames.filter(Boolean) : [];
    const wantSet = new Set(list);
    let evictedNow = 0;
    for (const prev of [...floorWarmed]) {
      if (wantSet.has(prev) || pinned.has(prev)) continue;
      const b = packs.get(prev);
      if (b) { floorStats.evicted += 1; floorStats.evictedBytes += b.length; evictedNow += 1; delPack(prev); }
      else floorWarmed.delete(prev);
    }
    const budget = wo.maxBytes == null ? Math.min(8 << 20, Math.floor(holdBytes / 3)) : wo.maxBytes;
    const maxPacks = wo.maxPacks == null ? 4 : Math.max(0, wo.maxPacks | 0);
    const delayMs = wo.delayMs == null ? 150 : wo.delayMs;
    if (!list.length || !(budget > 0) || !(maxPacks > 0) || !store || typeof store.getCached !== 'function') {
      return { packs: 0, bytes: 0, evicted: evictedNow };
    }
    if (stats.pending > 0 || (typeof store.urgent === 'function' && store.urgent() > 0)) {
      floorStats.bailedUrgent += 1;
      return { packs: 0, bytes: 0, evicted: evictedNow, bailed: 'urgent' };
    }
    const includeWav = !!wo.includeWav;
    const byName = new Map();
    for (const mod of mods.values()) {
      mod.index.packs.forEach(([name, size, lane], pi) => {
        if (!byName.has(name) && (includeWav || lane !== 'wav')) byName.set(name, { mod, pi, size, lane });
      });
    }
    // packCached targets just this floor's names with store.getCached. A miss
    // is harmless and never falls through to a network download.
    let loaded = 0, bytes = 0;
    for (const name of list) {
      if (loaded >= maxPacks) break;
      if (gen !== warmFloorGen) { floorStats.cancelled += 1; return { packs: loaded, bytes, evicted: evictedNow, bailed: 'cancelled' }; }
      const info = byName.get(name);
      if (!info || packs.has(name) || loading.has(name)) continue;
      if (bytes + info.size > budget || packBytes + info.size > holdBytes) { floorStats.bailedBudget += 1; continue; }
      if (stats.pending > 0 || (typeof store.urgent === 'function' && store.urgent() > 0)) {
        floorStats.bailedUrgent += 1;
        return { packs: loaded, bytes, evicted: evictedNow, bailed: 'urgent' };
      }
      if (loaded > 0 && delayMs > 0) {
        await new Promise((r) => setTimeout(r, delayMs));
        if (gen !== warmFloorGen) { floorStats.cancelled += 1; return { packs: loaded, bytes, evicted: evictedNow, bailed: 'cancelled' }; }
        if (stats.pending > 0 || (typeof store.urgent === 'function' && store.urgent() > 0)) {
          floorStats.bailedUrgent += 1;
          return { packs: loaded, bytes, evicted: evictedNow, bailed: 'urgent' };
        }
      }
      try {
        if (await packCached(info.mod, info.pi)) {
          if (gen !== warmFloorGen) {
            if (!pinned.has(name)) delPack(name);
            floorStats.cancelled += 1;
            return { packs: loaded, bytes, evicted: evictedNow, bailed: 'cancelled' };
          }
          if (!pinned.has(name)) floorWarmed.add(name);
          loaded += 1; bytes += info.size;
          floorStats.packs += 1; floorStats.bytes += info.size;
        }
      } catch { /* best effort */ }
    }
    return { packs: loaded, bytes, evicted: evictedNow };
  }
  function unpin() { pinned.clear(); trim(); }
  function release() { warmFloorGen += 1; pinned.clear(); floorWarmed.clear(); decoded.clear(); decodedBytes = 0; lastStream = null; trim(); }
  return { add, remove, paths, pread, readNow, lua, warm, warmFloor, unpin, release, owns: (src) => files.has(src), stats,
           floorStats: () => Object.assign({}, floorStats, { heldWarmed: floorWarmed.size }),
           modsList: () => [...mods.values()],
           held: () => ({ packs: packs.size, packBytes, files: decoded.size, fileBytes: decodedBytes }) };
}

// An installed packed mod's index, from the Cache API (or its base again)
export async function packedIndex(store, mod) {
  const p = mod.packed;
  const gz = await store.get(p.base, p.index, p.indexBytes == null ? null : p.indexBytes);
  return parseIndex(new TextDecoder().decode(await gunzipBytes(gz)));
}
// What deleting `mod` frees: its index and every pack no other installed packed
// mod's index names
export async function packsOnlyOf(store, mod, others) {
  const keep = new Set();
  for (const m of others) {
    if (!isPacked(m) || m.id === mod.id) continue;
    try { const ix = await packedIndex(store, m); keep.add(m.packed.index); for (const [n] of ix.packs) keep.add(n); } catch { /* unreadable: it keeps nothing */ }
  }
  const mine = [mod.packed.index];
  try { for (const [n] of (await packedIndex(store, mod)).packs) mine.push(n); } catch { /* its index is gone: drop what we can name */ }
  return mine.filter((n) => !keep.has(n));
}

// The installed packed mods that are on, from the mods store
export async function installedPacked(db) {
  const d = db || await openModDb();
  return d ? (await listMods(d)).filter((m) => m.enabled !== false && isPacked(m)) : [];
}

// Round 108: every pack of an installed packed mod, fetched into the pack cache in
// the background, so that once it is done no read of the mod waits on the network
// (measured on the live site: 399 reads waited during one tour, ten of them on a
// pack fetch, each a freeze as long as the fetch).
//
//  - What is fetched: the packs of `mods()` (the installed packed mods that are on)
//    the cache does not list (store.names(): one listing, no bodies read), the lazy
//    lane before the WAV bodies; so a later boot carries on where the last stopped
//    and nothing kept is fetched twice.
//  - How: `concurrency` (2) at a time (pace(n) changes that: one at a time while the
//    game boots), through the same store the game reads with, which shares a
//    download two askers want. A read the game is waiting on jumps the
//    queue: when one goes to the network (store.onWanted), the downloads under way for
//    other packs are called off (they go back to the front, and start again later),
//    nothing new starts until no such read is left (store.urgent()), and the packs
//    either side of the one it wanted (`near`, in the same mod and lane: modpack.py
//    packs files in path order, so they hold the files next to it) move to the front.
//  - When it fails: a 403 (jsDelivr's answer, cached for 60 s, to the first request
//    for a file it has not served) is tried again after `wait403` (65 s); any other
//    failure after `backoffMs`, growing; the pack goes to the back of the queue in
//    the meantime. Three failures in a row pause the whole queue (offline, or the
//    host down), as does the browser saying it is offline, until it says it is
//    online again or the pause runs out. A pack the host does not have (404) or whose
//    bytes are not the ones its name stands for is given up on after `giveUpAfter`
//    tries, for this visit: the game still fetches it as it is played.
//  - Room: before anything is fetched, storage.estimate() must leave room for what
//    is left (plus a margin); persist() is asked for. Without room nothing is
//    fetched, it is said once, and the mod is fetched as it is played, as before.
// State: 'idle', 'checking', 'running', 'waiting' (everything left is backing off),
// 'paused' (offline, or failing), 'noroom', 'phone', 'complete', 'incomplete' (some
// packs given up on), 'stopped'.
export function createPackDownloader(opts) {
  const o = opts || {};
  const store = o.store;
  const log = o.log || (() => {});
  const concurrency = Math.max(1, o.concurrency || 2);
  const backoffMs = o.backoffMs || [5000, 20000, 60000, 120000, 300000];
  const wait403 = o.wait403 == null ? 65000 : o.wait403;
  const pauseMs = o.pauseMs || [15000, 60000, 300000];
  const giveUpAfter = o.giveUpAfter || 4;
  const near = o.near == null ? 2 : o.near;
  const margin = o.marginBytes == null ? (64 << 20) : o.marginBytes;
  const now = o.now || (() => Date.now());
  const nav = o.navigator !== undefined ? o.navigator : (typeof navigator !== 'undefined' ? navigator : null);
  const storage = o.storage !== undefined ? o.storage : (nav && nav.storage) || null;
  const online = o.online || (() => !(nav && nav.onLine === false));
  const small = o.smallDevice || (() => smallDevice());
  // a mod's packs, read out of its index once per mod (a plan again later costs no parse)
  const packsMemo = new Map();
  const packsOf = async (mod) => {
    if (!packsMemo.has(mod.id)) packsMemo.set(mod.id, await (o.packsOf ? o.packsOf(mod) : packedIndex(store, mod).then((ix) => ix.packs)));
    return packsMemo.get(mod.id);
  };
  let limit = concurrency;
  const modsNow = o.mods || (() => installedPacked());
  const events = o.events !== undefined ? o.events : (typeof window !== 'undefined' ? window : null);
  const listeners = new Set();
  const st = { state: 'idle', packs: 0, packsHave: 0, bytes: 0, bytesHave: 0, fetched: 0, fetchedBytes: 0, fromGame: 0,
               failures: 0, refused403: 0, pauses: 0, gaveUp: 0, calledOff: 0, active: 0, startedAt: null, ms: null, need: null, free: null, lastError: null,
               prioritized: 0, priorityCalls: 0 };
  let jobs = [];                            // { name, base, size, lane, mods: [rec], tries, notBefore, active }
  let priorityNames = [];                   // Release 32: current floor's prioritized pack names
  let recs = new Map();                     // mod id -> { id, name, total, have, packs, packsHave }
  let where = new Map();                    // pack name -> { mod, i, lane }: its place in its mod's index
  const done = new Set(), forgotten = new Set();
  let running = null, again = false, stopped = false, said = false, inARow = 0, pausedUntil = 0, wakeUp = null;
  const changed = () => { for (const f of listeners) { try { f(); } catch { /* a listener's own trouble */ } } };
  const setState = (s) => { if (st.state !== s) { st.state = s; changed(); } };
  const wake = () => { const w = wakeUp; wakeUp = null; if (w) w(); };
  const nap = (ms) => new Promise((resolve, reject) => {
    let timer;
    const finish = () => {
      if (timer != null) clearTimeout(timer);
      if (wakeUp === finish) wakeUp = null;
      resolve();
    };
    wakeUp = finish;
    if (o.sleep) o.sleep(Math.max(1, ms)).then(finish, reject);
    else timer = setTimeout(finish, Math.max(1, ms));
  });
  // a pack kept by anyone (the game's own read, say) counts at once
  function have(name) {
    if (done.has(name)) return;
    const j = jobs.find((x) => x.name === name);
    if (!j || j.active) return;
    finish(j, false);
  }
  if (store && store.onKept) store.onKept((name) => { have(name); });
  if (store && store.onIdle) store.onIdle(wake);
  // a read the game waits on went to the network for `name`: it has the line to itself
  if (store && store.onWanted) store.onWanted((name) => {
    for (const j of jobs) if (j.active && j.ctl && !j.ctl.signal.aborted && !store.wants(j.name)) { j.calledOff = true; j.ctl.abort(); }
    const at = where.get(name);
    if (!at || !near) return;
    const dist = (j) => Math.abs(j.i - at.i);
    const close = jobs.filter((j) => !j.active && j.mod === at.mod && j.lane === at.lane && dist(j) <= near).sort((a, b) => dist(a) - dist(b));
    if (close.length) { jobs = close.concat(jobs.filter((j) => !close.includes(j))); changed(); }
  });
  if (events && typeof events.addEventListener === 'function') {
    events.addEventListener('online', () => { pausedUntil = 0; inARow = 0; for (const j of jobs) if (!j.was403) j.notBefore = 0; wake(); });
    events.addEventListener('offline', () => wake());
  }
  function finish(j, fetched) {
    jobs = jobs.filter((x) => x !== j);
    if (done.has(j.name)) return;
    done.add(j.name);
    for (const r of j.mods) { r.have += j.size; r.packsHave += 1; }
    st.packsHave += 1; st.bytesHave += j.size;
    if (fetched) { st.fetched += 1; st.fetchedBytes += j.size; } else st.fromGame += 1;
    changed();
  }
  async function plan() {
    // what the store lists now is what is wanted (a mod removed is gone from it; one
    // installed again is wanted again)
    const list = await modsNow();
    for (const m of list) forgotten.delete(m.id);
    const kept = await store.names();
    const byName = new Map(), active = new Map(jobs.filter((j) => j.active).map((j) => [j.name, j]));
    recs = new Map(); where = new Map();
    const order = { eager: 0, lazy: 1, wav: 2 };
    for (const mod of list) {
      let packs;
      try { packs = await packsOf(mod); } catch (e) { log(`[mods] ${mod.name || mod.id}: its index could not be read (${e.message}); it is fetched as it is played`); continue; }
      const ib = (mod.packed && mod.packed.indexBytes) || 0;
      const r = { id: mod.id, name: mod.name || mod.id, total: ib, have: ib, packs: packs.length, packsHave: 0 };
      recs.set(mod.id, r);
      packs.forEach(([name, , lane], i) => { if (!where.has(name)) where.set(name, { mod: mod.id, i, lane }); });
      for (const [name, size, lane] of packs) {
        r.total += size;
        if (kept.has(name) || done.has(name)) { r.have += size; r.packsHave += 1; continue; }
        if (byName.has(name)) { byName.get(name).mods.push(r); continue; }
        // one being fetched stays the one being fetched
        const was = active.get(name);
        if (was) { was.mods = [r]; byName.set(name, was); continue; }
        const at = where.get(name);
        byName.set(name, { name, base: mod.packed.base, size, lane, mod: at.mod, i: at.i, mods: [r], tries: 0, notBefore: 0, active: false });
      }
    }
    jobs = [...byName.values()].map((j, i) => [j, i]).sort((a, b) => ((order[a[0].lane] ?? 1) - (order[b[0].lane] ?? 1)) || a[1] - b[1]).map(([j]) => j);
    if (priorityNames.length) applyPriority(priorityNames);
    st.packs = 0; st.packsHave = 0; st.bytes = 0; st.bytesHave = 0;
    for (const r of recs.values()) { st.packs += r.packs; st.packsHave += r.packsHave; st.bytes += r.total; st.bytesHave += r.have; }
  }
  async function roomFor(need) {
    if (!storage) return true;
    try { if (storage.persist) await storage.persist(); } catch { /* best effort */ }
    if (!storage.estimate) return true;
    let e;
    try { e = await storage.estimate(); } catch { return true; }
    if (!e || !(e.quota > 0)) return true;
    st.free = Math.max(0, e.quota - (e.usage || 0)); st.need = need;
    return st.free >= need + margin;
  }
  function launch(j) {
    j.active = true; st.active += 1;
    j.ctl = typeof AbortController !== 'undefined' ? new AbortController() : null;
    (async () => {
      // the game may have fetched it since the plan
      if (await store.has(j.name)) return { from: 'cache', kept: true };
      return store.getFrom(j.base, j.name, j.size, { background: true, retries: 0, signal: j.ctl ? j.ctl.signal : undefined,
                                                       keep: () => !j.mods.every((r) => forgotten.has(r.id)) });
    })().then((r) => {
      j.active = false; st.active -= 1;
      if (r.from === 'net' && !r.kept && !j.mods.every((rr) => forgotten.has(rr.id))) {
        // fetched and not kept: the storage is full after all
        st.lastError = `${j.name} could not be kept`;
        if (!said) { said = true; log(`[mods] there is no room left to keep the rest of the mod's files: they are fetched as they are played`); }
        stopped = true; setState('noroom');
        return;
      }
      inARow = 0;
      finish(j, r.from === 'net');
    }, (e) => {
      j.active = false; st.active -= 1;
      // called off for the game's read: not a failure, and it keeps its place
      if (j.calledOff) { j.calledOff = false; st.calledOff += 1; changed(); return; }
      st.failures += 1; j.tries += 1; inARow += 1;
      st.lastError = `${j.name}: ${e.message}`;
      j.was403 = e.status === 403;
      if (j.was403) st.refused403 += 1;
      const hopeless = (e.status === 404 || e.status === 410 || e.refused) && j.tries >= giveUpAfter;
      if (hopeless) {
        jobs = jobs.filter((x) => x !== j);
        st.gaveUp += 1;
        log(`[mods] ${j.name}: given up on after ${j.tries} tries (${e.message}); it is fetched when the game needs it`);
      } else {
        j.notBefore = now() + (j.was403 ? wait403 : backoffMs[Math.min(j.tries - 1, backoffMs.length - 1)]);
        // to the back of the queue meanwhile
        jobs = jobs.filter((x) => x !== j).concat([j]);
        if (inARow >= 3 && !j.was403) { pausedUntil = now() + pauseMs[Math.min(st.pauses, pauseMs.length - 1)]; st.pauses += 1; inARow = 0; }
      }
      changed();
    }).finally(wake);
  }
  async function loop() {
    for (;;) {
      if (stopped) { if (st.state !== 'noroom') setState('stopped'); return; }
      if (again) { again = false; await plan(); changed(); }
      if (!jobs.length && !st.active) {
        st.ms = now() - st.startedAt;
        setState(st.gaveUp ? 'incomplete' : 'complete');
        log(`[mods] ${st.gaveUp ? `every pack but ${st.gaveUp} is kept` : 'every pack is kept'}: ${st.fetched} fetched (${(st.fetchedBytes / 1048576).toFixed(1)} MB) in ${(st.ms / 1000).toFixed(1)} s`);
        return;
      }
      const t = now();
      if (!online()) { setState('paused'); await nap(30000); continue; }
      if (pausedUntil > t) { setState('paused'); await nap(pausedUntil - t); continue; }
      // a read the game is waiting on is on the network: it has the line to itself
      if (store.urgent && store.urgent() > 0) { await nap(1000); continue; }
      if (st.active < limit) {
        const j = jobs.find((x) => !x.active && x.notBefore <= t);
        if (j) { setState('running'); launch(j); continue; }
      }
      const soonest = jobs.filter((x) => !x.active).reduce((m, x) => Math.min(m, x.notBefore), Infinity);
      if (!st.active) setState('waiting');
      await nap(st.active ? Math.min(30000, Math.max(0, soonest - t)) || 30000 : Math.max(0, soonest - t));
    }
  }
  // Starts (or, running, looks again at what is installed). The promise settles
  // once the plan is made and the room checked; the queue then runs on its own.
  async function start() {
    if (running) { again = true; wake(); return st.state; }
    stopped = false;
    if (small()) { setState('phone'); return st.state; }
    setState('checking');
    try { await plan(); } catch (e) { st.lastError = e.message; setState('idle'); log(`[mods] the background download could not start: ${e.message}`); return st.state; }
    if (!jobs.length) { st.ms = st.ms || 0; setState(st.gaveUp ? 'incomplete' : (st.packs ? 'complete' : 'idle')); return st.state; }
    const need = jobs.reduce((n, j) => n + j.size, 0);
    if (!(await roomFor(need))) {
      if (!said) {
        said = true;
        log(`[mods] not enough room to keep every file of the packed mods (${(need / 1048576).toFixed(0)} MB to come, ${(st.free / 1048576).toFixed(0)} MB free): they are fetched as they are played`);
      }
      setState('noroom');
      return st.state;
    }
    st.startedAt = now(); st.ms = null;
    log(`[mods] fetching the rest of the packed mods in the background: ${jobs.length} pack(s), ${(need / 1048576).toFixed(1)} MB`);
    setState('running');
    running = loop().catch((e) => { st.lastError = e.message; setState('stopped'); log(`[mods] the background download stopped: ${e.message}`); })
      .finally(() => { running = null; });
    return st.state;
  }
  // a mod removed: its packs are no longer wanted (one another mod names still is)
  function forget(id) {
    forgotten.add(id);
    packsMemo.delete(id);
    jobs = jobs.filter((j) => !j.mods.every((r) => forgotten.has(r.id)));
    recs.delete(id);
    done.clear();                           // its packs leave the cache: the next plan asks the cache again
    changed();
  }
  function applyPriority(names) {
    if (!names || !names.length || !jobs.length) return 0;
    const rank = new Map();
    for (let i = 0; i < names.length; i++) {
      const n = names[i];
      if (n && !rank.has(n)) rank.set(n, i);
    }
    if (!rank.size) return 0;
    const front = [], rest = [];
    for (const j of jobs) {
      if (!j.active && rank.has(j.name)) front.push(j);
      else rest.push(j);
    }
    if (!front.length) return 0;
    front.sort((a, b) => rank.get(a.name) - rank.get(b.name));
    jobs = front.concat(rest);
    return front.length;
  }
  function prioritize(packNames) {
    const list = Array.isArray(packNames) ? packNames.filter(Boolean) : [];
    priorityNames = list;
    st.priorityCalls += 1;
    const moved = applyPriority(list);
    if (moved) { st.prioritized += moved; changed(); wake(); }
    return moved;
  }
  function progress(id) {
    const r = recs.get(id);
    return r ? { have: r.have, total: r.total, packs: r.packs, packsHave: r.packsHave, state: r.have >= r.total ? 'complete' : st.state } : null;
  }
  return {
    start, forget, progress, prioritize,
    stop: () => { stopped = true; wake(); },
    // how many at a time from now on (0: `concurrency`); the boot asks for one while it loads
    pace: (n) => { limit = n > 0 ? n : concurrency; wake(); },
    stats: () => Object.assign({}, st, { queued: jobs.length }),
    onChange: (f) => { listeners.add(f); return () => listeners.delete(f); },
    // what the queue holds, in order (for tests and drivers)
    queue: () => jobs.map((j) => j.name),
  };
}

// ---- round 116: installed mods follow the catalogue -----------------------------
// A mod installed from the catalogue was never refreshed: a release that pins a newer
// catalogue in which the mod changed left the player with the old files until they
// removed it and installed it again. That matters for the REPENTOGON-compatible
// layer (`repentogon`), which changes with nearly every release, keeps version "1",
// and is what Fiend Folio requires.
//
//  - Identity, never the version string: what the catalogue entry already carries.
//    A packed entry is its index's name, which is the start of the index's sha256,
//    and the index names every pack by its own sha256: exact. An unpacked entry is
//    its zip's size, the size it unpacks to, its file count and part count -- and
//    its zip's sha256 when the catalogue carries one (`sha256`, modpack.py does not
//    write it yet; the page records the sha256 of the zip it installed, so the day
//    the catalogue carries it the comparison is exact with no refresh needed).
//  - Remembered at install (`source`, `cat` in the mod's record). A record from
//    before: a packed one has its index name (exact); an unpacked one has nothing
//    the catalogue's sizes can be checked against (the zip's size is not kept), so
//    it is checked once by downloading it -- byte-identical files only get the
//    identity written; different ones are replaced for the layer only
//    (`legacyFollow`), and for any other mod are the player's own zip under an id
//    the catalogue also lists: left as it is and remembered as from the device.
//    A mod added from the device (`source: 'device'`) is never touched.
//  - Atomic per mod: everything is downloaded and checked first, then one
//    transaction replaces the files and merges the record as it is at that moment
//    (its enabled flag and when it was added are kept; a mod removed meanwhile is
//    not brought back). A failure writes nothing and is tried again at a later
//    start. The mod's save data is not in this store at all (c:/isaac/data/<id>/,
//    the save store), nor is what the game wrote under mods/ (S_STORE): neither is
//    in the transaction's reach.
//  - When: small unpacked mods (the layer, 140 KB) before the game reads its mods,
//    if they are done within the boot's wait (beforeSeed); otherwise, and for
//    big and packed mods always, after the boot has read them, for the next start.

// what a catalogue entry says its content is
export function entryIdentity(entry, sha256) {
  if (!entry) return null;
  if (isPacked(entry)) return { id: entry.id, index: entry.packed.index };
  const c = { id: entry.id, bytes: entry.bytes || 0, unpacked: entry.unpacked || 0, files: entry.files || 0, parts: entry.parts || 0 };
  const sha = sha256 || entry.sha256;
  if (sha) c.sha256 = String(sha).toLowerCase();
  return c;
}
// whether two identities are the same content (an index name is exact; a sha256 on
// both sides is exact; otherwise every size must agree)
export function sameContent(a, b) {
  if (!a || !b) return false;
  if (a.index || b.index) return !!a.index && a.index === b.index;
  if (a.sha256 && b.sha256) return a.sha256 === b.sha256;
  return a.bytes === b.bytes && a.unpacked === b.unpacked && a.files === b.files && a.parts === b.parts;
}
// what an installed mod's record says it is: remembered at install, or for a packed
// mod from before round 116 its index (exact); null when nothing exact is known
export function installedIdentity(mod) {
  if (!mod) return null;
  if (mod.cat) return mod.cat;
  if (isPacked(mod)) return { id: mod.id, index: mod.packed.index };
  return null;
}
// What to do with one installed mod, given the catalogue:
//   'device'  added from this device: never touched
//   'absent'  the catalogue does not list it: kept as it is
//   'kind'    the catalogue has it packed where it is unpacked here, or the other way
//   'same'    the same content
//   'refresh' different content: replaced
//   'verify'  installed before round 116 with nothing exact to compare: fetched once,
//             written only if its files differ
export function planUpdate(mod, entries) {
  if (!mod || mod.source === 'device') return { action: 'device', entry: null };
  const id = (mod.cat && mod.cat.id) || mod.id;
  const entry = (entries || []).find((e) => e && e.id === id) || null;
  if (!entry) return { action: 'absent', entry: null };
  if (isPacked(entry) !== isPacked(mod)) return { action: 'kind', entry };
  const have = installedIdentity(mod);
  if (!have) return { action: 'verify', entry };
  return { action: sameContent(have, entryIdentity(entry)) ? 'same' : 'refresh', entry };
}

// One transaction: the record as it is now handed to `update` (which returns the new
// record, or null to leave everything), and the mod's files replaced by `files`
// (null: its files are not touched). Resolves the record written, or null when the
// mod is gone or `update` declined.
export function replaceMod(db, id, update, files) {
  return new Promise((resolve, reject) => {
    const tx = db.transaction([F_STORE, M_STORE], 'readwrite');
    const fs = tx.objectStore(F_STORE), ms = tx.objectStore(M_STORE);
    let out = null, declined = false;
    const req = ms.get(id);
    req.onsuccess = () => {
      const cur = req.result;
      const next = cur ? update(cur) : null;
      if (!next) { declined = true; tx.abort(); return; }
      if (files) {
        fs.delete(IDBKeyRange.bound(`${id}/`, `${id}/\uffff`));
        for (const f of files) fs.put({ bytes: f.bytes }, `${id}/${f.name}`);
      }
      // what the player chose stays: on or off, and when it was added
      out = Object.assign({}, next, { id, enabled: cur.enabled, added: cur.added });
      if (cur.enabled === undefined) delete out.enabled;
      ms.put(out, id);
    };
    tx.oncomplete = () => resolve(out);
    tx.onerror = tx.onabort = (ev) => {
      if (declined) resolve(null);
      else reject(tx.error || ev?.target?.error || new Error('the mod store refused the write (out of space?)'));
    };
  });
}

// the stored files of one mod: [rel, bytes]
export async function modFilesOf(db, id, opts = null) {
  const o = opts || {};
  const prefix = `${id}/`;
  const rows = await readStoreResilient(db, F_STORE, {
    range: keyRangeForPrefix(prefix),
    onError: o.onError,
  });
  const out = [];
  for (const { key, value } of rows) {
    const k = String(key);
    if (!k.startsWith(prefix) || !value || !value.bytes) continue;
    out.push([k.slice(prefix.length), value.bytes]);
  }
  return out;
}
const sameFiles = (stored, files) => {
  if (stored.length !== files.length) return false;
  const by = new Map(stored);
  for (const f of files) {
    const b = by.get(f.name);
    if (!b || b.length !== f.bytes.length) return false;
    for (let i = 0; i < b.length; i++) if (b[i] !== f.bytes[i]) return false;
  }
  return true;
};

// the catalogue for the check: a base pinned to a commit (`@<40 hex>`, what a release
// names) cannot change, so the browser's cache answers it; anything else is asked again
export const pinnedBase = (base) => /@[0-9a-f]{40}(\/|$)/i.test(String(base || ''));
export async function fetchCatalogueList(base, fetchFn) {
  const root = String(base).replace(/\/$/, '');
  const get = fetchFn || ((url, init) => fetch(url, init));
  const r = await fetchWithFallback(`${root}/catalogue.json`, { cache: pinnedBase(base) ? 'default' : 'no-cache' }, get);
  if (!r.ok) throw Object.assign(new Error(`the catalogue answered ${r.status}`), { status: r.status });
  const j = await r.json();
  if (!j || !Array.isArray(j.mods)) throw new Error('that is not a catalogue');
  return j;
}

// Packs only an earlier index of a packed mod named: its index and every pack in it
// that no installed packed mod's index (the mod's own current one included) names.
export async function stalePacks(store, prev, base, installed) {
  if (!(await store.has(prev))) return [];               // not kept: nothing of it can be named
  let old;
  try { old = await packedIndex(store, { packed: { base, index: prev } }); } catch { return []; }
  const keep = new Set();
  for (const m of installed) {
    if (!isPacked(m)) continue;
    keep.add(m.packed.index);
    const ix = await packedIndex(store, m);                // a failure here throws: nothing is dropped
    for (const [n] of ix.packs) keep.add(n);
  }
  return [prev, ...old.packs.map((p) => p[0])].filter((n) => !keep.has(n));
}

// The words for a mod's row (`short`) and its description (`long`).
export function updateWords(u) {
  if (!u) return null;
  const kb = (n) => mib(n || 0);
  if (u.state === 'now') return { short: 'UPDATED', long: `UPDATED ${kb(u.from)} TO ${kb(u.to)}` };
  if (u.state === 'next') return { short: 'NEW ON RELOAD', long: `UPDATED ${kb(u.from)} TO ${kb(u.to)}, LOADS AT THE NEXT START` };
  if (u.state === 'failed') return { short: null, long: 'AN UPDATE COULD NOT BE FETCHED, TRIED AGAIN NEXT START' };
  if (u.state === 'kind') return { short: null, long: 'THE CATALOGUE HAS ANOTHER KIND OF IT: REMOVE AND INSTALL TO UPDATE' };
  return null;
}

// opts: { catalogueBase, db() -> Promise<db>, store (the page's pack store), log,
//         fetch, now, sleep, bootBytes (an unpacked mod's zip up to this is fetched
//         while the game boots; 4 MB), wait403 (65 s), tries403 (2) }
// start() runs the pass; beforeSeed(capMs) is the boot's wait (up to capMs) for
// what can still be in this start, after which a write waits for afterSeed() (the
// boot has read its mods) and counts for the next start.
export function createModUpdater(opts) {
  const o = opts || {};
  const log = o.log || (() => {});
  const fetchFn = o.fetch || ((url, init) => fetch(url, init));
  const now = o.now || (() => (typeof performance !== 'undefined' ? performance.now() : Date.now()));
  const sleep = o.sleep || ((ms) => new Promise((r) => setTimeout(r, ms)));
  const bootBytes = o.bootBytes == null ? (4 << 20) : o.bootBytes;
  const wait403 = o.wait403 == null ? 65000 : o.wait403;
  const tries403 = o.tries403 == null ? 2 : o.tries403;
  const getDb = o.db || (() => openModDb());
  const store = o.store || null;
  const notes = new Map();                        // id -> { state, from, to }
  // the mods that follow the catalogue even when installed before round 116 with other
  // files than the catalogue's: the layer, which the engine release expects to match
  const legacyFollow = new Set(o.legacyFollow || ['repentogon']);
  const st = { state: 'idle', mods: 0, checked: 0, same: 0, refreshed: 0, verified: 0, own: 0, failed: 0, later: 0,
               catalogueMs: null, waitedMs: null, fetches: 0, droppedPacks: 0 };
  let gate = 'open';                              // 'open' -> 'seeding' (writes wait) -> 'late'
  let openLate = null;
  const late = new Promise((r) => { openLate = r; });
  let running = null;
  const t0 = now();
  const ms = (t) => `${Math.round(t)} ms`;

  // one write; its transaction made before the boot's wait ended is in this start
  async function write(db, id, update, files) {
    if (gate === 'seeding') await late;
    const inThisStart = gate === 'open';
    const rec = await replaceMod(db, id, update, files);
    return { rec, inThisStart };
  }
  const counted = async (url, init) => { st.fetches += 1; return fetchFn(url, init); };

  async function refreshUnpacked(db, mod, entry, verify) {
    const t = now();
    let zip, tries = 0;
    for (;;) {
      try { zip = await fetchMod(o.catalogueBase, entry, null, counted); break; }
      catch (e) {
        // jsDelivr's 403 for a file it has not served yet lasts a minute: while the game
        // boots it is left for after the boot (the boot does not wait a minute), then
        // asked again past the minute; anything else is for a later start
        if (e.status === 403 && gate !== 'late') throw Object.assign(new Error(e.message), { defer: true });
        if (e.status === 403 && tries < tries403) { tries += 1; log(`[mods] ${mod.name}: the update answered 403; asked again in ${Math.round(wait403 / 1000)} s`); await sleep(wait403); continue; }
        throw e;
      }
    }
    const sha = await sha256Hex(zip);
    const plan = planMod(await unzip(zip.buffer.slice(zip.byteOffset, zip.byteOffset + zip.byteLength)), entry.name);
    if (plan.mod.bytes > SEED_BUDGET) throw new Error(`it is ${mib(plan.mod.bytes)} now, over the ${mib(SEED_BUDGET)} the game is given for mods`);
    const ident = entryIdentity(entry, sha);
    const before = installedIdentity(mod);
    const expect = (cur) => JSON.stringify(installedIdentity(cur)) === JSON.stringify(before) && cur.source !== 'device';
    if (verify && sameFiles(await modFilesOf(db, mod.id), plan.files)) {
      // installed before round 116 and the same as the catalogue's: only remembered
      const { rec } = await write(db, mod.id, (cur) => (expect(cur) ? Object.assign({}, cur, { source: 'catalogue', cat: ident }) : null), null);
      if (rec) { st.verified += 1; log(`[mods] ${mod.name}: the same as the catalogue's (${mib(entry.bytes)}), remembered, ${ms(now() - t)}`); }
      return;
    }
    if (verify && !legacyFollow.has(mod.id)) {
      // installed before round 116 and not what the catalogue has. Between the releases
      // that had a catalogue only the layer's entry ever changed, so this is not an old
      // catalogue install: it is a zip the player added themself under an id the
      // catalogue also lists (their own newer copy of a mod, say). It is theirs: left
      // as it is, and remembered as from this device so it is not looked at again.
      const { rec } = await write(db, mod.id, (cur) => (expect(cur) ? Object.assign({}, cur, { source: 'device' }) : null), null);
      if (rec) { st.own += 1; log(`[mods] ${mod.name}: not the catalogue's copy (added from this device before the page kept track): left as it is`); }
      return;
    }
    const from = mod.bytes || 0;
    const { rec, inThisStart } = await write(db, mod.id, (cur) => (expect(cur) ? Object.assign({}, cur, {
      name: plan.mod.name, files: plan.files.length, bytes: plan.mod.bytes, source: 'catalogue', cat: ident,
      updated: Date.now(), was: before || { bytes: cur.bytes, files: cur.files } }) : null), plan.files);
    if (!rec) { log(`[mods] ${mod.name}: changed or removed meanwhile; not updated`); return; }
    st.refreshed += 1;
    notes.set(mod.id, { state: inThisStart ? 'now' : 'next', from, to: plan.mod.bytes });
    log(`[mods] ${rec.name}: updated from the catalogue, ${mib(from)} -> ${mib(plan.mod.bytes)} `
      + `(${mod.files || '?'} -> ${plan.files.length} files, zip ${mib(entry.bytes)}), ${ms(now() - t)}; `
      + (inThisStart ? 'in this start' : 'from the next start'));
  }

  async function refreshPacked(db, mod, entry) {
    const t = now();
    if (!store) throw new Error('no pack store');
    const base = packBase(o.catalogueBase, entry), p = entry.packed;
    const kept = await store.names();
    const gz = await store.get(base, p.index, p.indexBytes == null ? null : p.indexBytes);
    const index = parseIndex(new TextDecoder().decode(await gunzipBytes(gz)));
    let eager = 0, fetched = 0, fetchedBytes = 0;
    for (const [name, size, lane] of index.packs) {
      if (lane !== 'eager') continue;
      if (!kept.has(name)) { fetched += 1; fetchedBytes += size; }
      await store.get(base, name, size);                // the Cache API first: a pack kept is not fetched
      eager += size;
    }
    const stored = index.packs.reduce((n, x) => n + x[1], 0);
    const changed = index.packs.filter(([n]) => !kept.has(n));
    const before = installedIdentity(mod);
    const { rec, inThisStart } = await write(db, mod.id, (cur) => {
      if (JSON.stringify(installedIdentity(cur)) !== JSON.stringify(before) || !isPacked(cur)) return null;
      return Object.assign({}, cur, { name: entry.name || index.name || cur.name, files: index.files, bytes: index.bytes,
        version: entry.version || index.version || cur.version || '', source: 'catalogue', cat: entryIdentity(entry), updated: Date.now(),
        packed: { base, index: p.index, indexBytes: gz.length, eagerBytes: eager, storedBytes: stored, prev: cur.packed.index } });
    }, null);
    if (!rec) { log(`[mods] ${mod.name}: changed or removed meanwhile; not updated`); return; }
    st.refreshed += 1;
    notes.set(mod.id, { state: inThisStart ? 'now' : 'next', from: mod.packed.storedBytes || mod.bytes, to: stored });
    log(`[mods] ${rec.name}: updated from the catalogue, index ${mod.packed.index} -> ${p.index}; ${changed.length} of ${index.packs.length} packs `
      + `are new (${mib(changed.reduce((n, x) => n + x[1], 0))}), ${fetched} of them fetched now (${mib(fetchedBytes)} with the index), `
      + `the rest in the background; ${ms(now() - t)}; ${inThisStart ? 'in this start' : 'from the next start'}`);
  }

  // an earlier start's update left the old index's packs: those no index names go
  async function dropStale(db, list) {
    for (const mod of list) {
      const prev = isPacked(mod) && mod.packed.prev;
      if (!prev || !store) continue;
      try {
        const gone = await stalePacks(store, prev, mod.packed.base, list);
        const n = gone.length ? await store.drop(gone) : 0;
        st.droppedPacks += n;
        await replaceMod(db, mod.id, (cur) => {
          if (!isPacked(cur) || cur.packed.prev !== prev) return null;
          const packed = Object.assign({}, cur.packed); delete packed.prev;
          return Object.assign({}, cur, { packed });
        }, null);
        if (n) log(`[mods] ${mod.name}: ${n} pack(s) of its earlier version freed`);
      } catch (e) { log(`[mods] ${mod.name}: the packs of its earlier version stay for now (${e.message})`); }
    }
  }

  // true when it is to be tried again after the boot
  async function one(db, mod, plan) {
    try {
      if (plan.action === 'refresh' && isPacked(mod)) await refreshPacked(db, mod, plan.entry);
      else await refreshUnpacked(db, mod, plan.entry, plan.action === 'verify');
      if (notes.has(mod.id) && notes.get(mod.id).state === 'failed') notes.delete(mod.id);
    } catch (e) {
      if (e.defer) { log(`[mods] ${mod.name}: the update answered 403 (a file the CDN has not served yet); asked again after the boot`); return true; }
      st.failed += 1;
      notes.set(mod.id, { state: 'failed' });
      log(`[mods] ${mod.name}: the catalogue has another version but it could not be fetched (${e.message}); the installed files stay, tried again at the next start`);
    }
    return false;
  }

  let earlyDone = null;
  const early = new Promise((r) => { earlyDone = r; });
  async function pass() {
    const db = await getDb();
    if (!db) { st.state = 'nodb'; return; }
    const list = await listMods(db);
    // nothing from the catalogue (or nothing that could be): no request at all
    const candidates = list.filter((m) => m.source !== 'device');
    st.mods = candidates.length;
    if (!candidates.length) { st.state = 'nothing'; return; }
    await dropStale(db, list);
    // a browser that says it is offline is not asked to wait for a request that cannot answer
    const nav = o.navigator !== undefined ? o.navigator : (typeof navigator !== 'undefined' ? navigator : null);
    if (nav && nav.onLine === false) { st.state = 'offline'; log('[mods] offline: the installed mods are not checked against the catalogue this start'); return; }
    st.state = 'catalogue';
    const tc = now();
    let cat;
    try { cat = await fetchCatalogueList(o.catalogueBase, counted); }
    catch (e) { st.state = 'offline'; log(`[mods] the catalogue could not be read to check the installed mods (${e.message}); they stay as they are`); return; }
    st.catalogueMs = now() - tc;
    const work = [];
    for (const mod of candidates) {
      const plan = planUpdate(mod, cat.mods);
      // Issue #39: if a catalogue mod's IndexedDB record was corrupt/unreadable,
      // automatically schedule a clean refresh from the catalogue to heal it.
      if (mod.corrupt && plan.entry && plan.action === 'same' && !isPacked(plan.entry)) {
        plan.action = 'refresh';
      }
      st.checked += plan.action === 'absent' ? 0 : 1;
      if (plan.action === 'same') st.same += 1;
      if (plan.action === 'kind') {
        notes.set(mod.id, { state: 'kind' });
        log(`[mods] ${mod.name}: the catalogue has it ${isPacked(plan.entry) ? 'packed' : 'as a zip'} now; remove it and install it again to update`);
      }
      if (plan.action === 'refresh' || plan.action === 'verify') work.push({ mod, plan });
    }
    if (!work.length) {
      st.state = 'done';
      log(`[mods] ${st.same} installed mod(s) match the catalogue (checked in ${ms(now() - t0)})`);
      return;
    }
    // small unpacked ones now, the layer first among them (others require it); the
    // rest once the boot has read its mods
    const small = (w) => !isPacked(w.mod) && (w.plan.entry.bytes || 0) <= bootBytes;
    const rank = (w) => (w.plan.entry.id === 'repentogon' ? 0 : 1);
    const now1 = work.filter(small).sort((a, b) => rank(a) - rank(b) || (a.plan.entry.bytes || 0) - (b.plan.entry.bytes || 0));
    const later = work.filter((w) => !small(w));
    st.state = 'updating';
    log(`[mods] ${work.length} installed mod(s) differ from the catalogue: ${work.map((w) => w.mod.name).join(', ')}`);
    for (const w of now1) if (await one(db, w.mod, w.plan)) { w.refusedAt = now(); later.unshift(w); }
    if (later.length) {
      st.later = later.length;
      earlyDone();                              // the boot does not wait for what is left
      if (gate !== 'late') await late;
      for (const w of later) {
        // a 403 while the game booted: the CDN repeats it for a minute, so not before then
        if (w.refusedAt != null) { const left = wait403 - (now() - w.refusedAt); if (left > 0) await sleep(left); }
        await one(db, w.mod, w.plan);
      }
    }
    st.state = 'done';
  }

  function start() {
    if (running) return running;
    // Issue #48: short-circuit immediately when offline so boot never opens IDB
    // or waits on the 2.5 s modUpdateWaitMs cap before seeding local mods.
    const nav = o.navigator !== undefined ? o.navigator : (typeof navigator !== 'undefined' ? navigator : null);
    if (nav && nav.onLine === false) {
      st.state = 'offline';
      log('[mods] offline: the installed mods are not checked against the catalogue this start');
      earlyDone();
      running = Promise.resolve();
      return running;
    }
    running = pass().catch((e) => { st.state = 'error'; log(`[mods] the update check stopped: ${e.message}`); })
      .finally(() => earlyDone());
    return running;
  }

  // The boot, just before it reads the mods: waits for this start's part of the pass,
  // up to capMs; then any write still to come waits for afterSeed().
  async function beforeSeed(capMs) {
    if (!running) start();
    const t = now();
    let timer = null;
    const done = await Promise.race([early.then(() => true), new Promise((r) => { timer = setTimeout(() => r(false), Math.max(0, capMs)); })]);
    if (timer) clearTimeout(timer);
    st.waitedMs = now() - t;
    if (gate === 'open') gate = 'seeding';
    return { done, waitedMs: st.waitedMs, state: st.state };
  }
  function afterSeed() { if (gate !== 'late') { gate = 'late'; openLate(); } }

  return { start, beforeSeed, afterSeed, stats: () => Object.assign({}, st, { gate }),
           note: (id) => updateWords(notes.get(id)), notes: () => new Map(notes),
           done: () => running || Promise.resolve() };
}

// ---- seeding, before the game looks ------------------------------------------

// `seed(path, bytes)` is the pipeline's isaac_fs_seed. Every path is built here,
// under a mods root, from an id and a relative name that have both already been
// through safeRel/modId -- so nothing a mod carries can decide where it lands.
// A mod that is off is not seeded at all: the engine will not keep that flag for
// us, so the page keeps it by leaving the mod out.
export async function seedMods(db, seed, log, opts) {
  const o = opts || {};
  const out = { mods: 0, files: 0, bytes: 0, skipped: 0, state: 0, off: 0, corrupt: [] };
  const corruptIds = new Set();
  const index = db ? await listMods(db, {
    onError: (key, err) => {
      if (key != null) corruptIds.add(String(key));
      log && log(`[mods] skipped unreadable IndexedDB entry ${key || 'mods'}: ${err && err.message || err}`);
    },
  }) : [];
  for (const m of index) if (m.corrupt) corruptIds.add(m.id);
  const on = index.filter((m) => m.enabled !== false && !m.corrupt);
  // Round 82: the import row is a mod, and a mod loaded is a modded run -- which
  // turned the achievement indicator on for a player who had installed nothing.
  // It is seeded only once there is a mod of the player's own, by which point the
  // run is modded anyway. With none, the way in is the EDIT FILE menu.
  if (o.sentinel !== false && on.length) {
    const meta = new TextEncoder().encode(IMPORT_METADATA);
    for (const root of GUEST_ROOTS) if (seed(`${root}${IMPORT_DIR}/metadata.xml`, meta)) out.files += 1;
  }
  if (!db) return out;
  const known = new Set(on.map((x) => x.id));
  out.off = index.length - on.length;
  // Issue #39 & #47: read ONLY enabled unpacked mods, one mod range at a time,
  // seeding each mod immediately before reading the next so all mods' blobs are
  // never held in JS RAM simultaneously.
  const budget = o.budget == null ? SEED_BUDGET : o.budget;
  let hasRgonLayer = false;
  const seedOneMod = (mod, files) => {
    if (!files || !files.length) return;
    const size = files.reduce((n, f) => n + f.bytes.length, 0);
    if (out.bytes + size > budget) {
      log && log(`  ${mod.name}: skipped, ${(size / 1048576).toFixed(1)} MB over the ${(budget / 1048576) | 0} MB budget`);
      out.skipped += files.length;
      return;
    }
    let n = 0;
    for (const f of files) for (const root of GUEST_ROOTS) if (seed(`${root}${mod.id}/${f.rel}`, f.bytes)) n += 1;
    out.mods += 1; out.files += n; out.bytes += size;
    if (mod.id === RGON_LAYER_ID) hasRgonLayer = true;
    log && log(`  ${mod.name} (${mod.id}): ${n} file(s), ${(size / 1048576).toFixed(2)} MB`);
    // round 122: what this mod's Lua says about REPENTOGON, for the layer's own decision (createModScan below)
    if (o.scan && mod.id !== RGON_LAYER_ID) {
      try { o.scan.add(mod.id, files); } catch (e) { log && log(`  ${mod.name}: its Lua was not read for the REPENTOGON layer (${e.message})`); }
    }
    // round 95: a seed the engine's file table refused is a file the mod will miss
    // (the table overflowed at 16,384 entries before, dropping a big mod's last folders)
    if (n < files.length * GUEST_ROOTS.length) {
      log && log(`  ${mod.name}: ${files.length * GUEST_ROOTS.length - n} of ${files.length * GUEST_ROOTS.length} file(s) did not fit in the game's file table`);
    }
  };
  const usePerModRange = typeof IDBKeyRange !== 'undefined' && IDBKeyRange && typeof IDBKeyRange.bound === 'function';
  if (usePerModRange) {
    for (const mod of on) {
      if (isPacked(mod) || RESERVED.has(mod.id)) continue;
      const prefix = `${mod.id}/`;
      let hadError = false;
      const rows = await readStoreResilient(db, F_STORE, {
        range: keyRangeForPrefix(prefix),
        onError: (key, err) => {
          hadError = true;
          log && log(`[mods] skipped unreadable IndexedDB entry ${key || mod.id}: ${err && err.message || err}`);
        },
      });
      if (hadError) {
        corruptIds.add(mod.id);
        known.delete(mod.id);
        out.skipped += 1;
        log && log(`[mods] ${mod.name} (${mod.id}): unreadable mod data skipped; remove or reinstall in the Mods menu`);
        continue;
      }
      const files = [];
      for (const { key, value } of rows) {
        const k = String(key);
        if (!k.startsWith(prefix)) continue;
        const rel = safeRel(k.slice(prefix.length));
        if (!rel || !value || !value.bytes) { out.skipped += 1; continue; }
        files.push({ rel, bytes: value.bytes });
      }
      seedOneMod(mod, files);
    }
  } else {
    const byId = new Map();
    const brokenMods = new Set();
    const rows = await listModFiles(db, {
      onError: (key, err) => {
        const k = String(key || '');
        const cut = k.indexOf('/');
        if (cut > 0) brokenMods.add(k.slice(0, cut));
        log && log(`[mods] skipped unreadable IndexedDB entry ${k || 'files'}: ${err && err.message || err}`);
      },
    });
    for (const id of brokenMods) {
      corruptIds.add(id);
      known.delete(id);
      out.skipped += 1;
    }
    for (const { key, value } of rows) {
      const cut = String(key).indexOf('/');
      if (cut <= 0) continue;
      const id = key.slice(0, cut), rel = safeRel(key.slice(cut + 1));
      if (!rel || !known.has(id) || RESERVED.has(id) || !value || !value.bytes) { out.skipped += 1; continue; }
      if (!byId.has(id)) byId.set(id, []);
      byId.get(id).push({ rel, bytes: value.bytes });
    }
    for (const mod of on) {
      if (!known.has(mod.id)) continue;
      seedOneMod(mod, byId.get(mod.id) || []);
      byId.delete(mod.id);
    }
  }
  // round 122: the layer's mod is installed and on: it gets the facts about the others,
  // as a file of its own folder (the layer loads its siblings by name)
  if (o.scan && known.has(RGON_LAYER_ID) && hasRgonLayer) {
    const body = new TextEncoder().encode(o.scan.lua());
    let n = 0;
    for (const root of GUEST_ROOTS) if (seed(`${root}${RGON_LAYER_ID}/${MODSCAN_FILE}`, body)) n += 1;
    out.scanned = o.scan.size();
    log && log(`  REPENTOGON layer: ${out.scanned} mod(s) name REPENTOGON in their code; ${MODSCAN_FILE} ${n ? 'written' : 'NOT written'} for the layer`);
  }
  // and on. A disable.it is never seeded back: the flag it stands for lives in
  // the index, and a mod that is off is absent rather than marked.
  for (const { key, value } of await listModState(db, {
    onError: (key, err) => { log && log(`[mods] skipped unreadable mod state ${key || ''}: ${err && err.message || err}`); },
  })) {
    const k = String(key), root = underMods(k);
    if (!root || isImportMark(k) || disableTarget(k) || !value || !value.bytes) continue;
    const rel = k.slice(root.length);
    if (!known.has(rel.split('/')[0])) continue;
    for (const r of GUEST_ROOTS) if (seed(r + rel, value.bytes)) out.state += 1;
  }
  out.corrupt = [...corruptIds];
  if (typeof window !== 'undefined') window.isaacCorruptMods = out.corrupt.slice();
  return out;
}

// ---- round 122: what an installed mod's Lua says about REPENTOGON -----------------
//
// The REPENTOGON-compatible layer (scripts/recomp/rgon) shows the global
// `REPENTOGON` only to mods whose use of it it covers; a mod that reads nil keeps
// its own code for a game without it. Until this round the mods it showed it to
// were a list written by hand, one mod at a time. Now the page reads every
// installed mod's Lua as it seeds it and hands the layer the facts it needs to
// decide for itself, in one generated file, `mods/repentogon/modscan.lua` (seedMods
// above writes it). Per mod:
//
//   says    how many times the code (not a comment, not a string) names REPENTOGON
//   quits   how many tests of `not REPENTOGON` at the top level of main.lua end the
//           file or raise: the mark of a mod that does not run without it. (The
//           same test at the top of another file is a part of the mod that is
//           for REPENTOGON only: External Item Descriptions has one.)
//   yields  how many times `if REPENTOGON then return [true|false|nil] end` stands
//           anywhere: the mod steps aside where REPENTOGON does the job natively,
//           which the layer does not
//   names   every name that could be one of REPENTOGON's: what is called after a
//           `.` or `:`, every MC_ name, every capitalised name used as a table or
//           called -- less the function names the mod defines itself (Mantle
//           Rework's own GetPlayerIndex is not REPENTOGON's). Which of them are
//           REPENTOGON's, and which of those the layer has, only the layer knows.
//
// Only a mod that names REPENTOGON at all is listed: nothing is decided about
// the others (they never read the global). Nothing here is fetched or stored:
// it is computed from the bytes the page seeds, at every start.

// Lua source with comments and string contents blanked (newlines kept), so that
// what is read afterwards is code.
export function stripLua(src) {
  const s = String(src);
  const n = s.length;
  const parts = [];
  let i = 0, from = 0;
  const blank = (a, b) => { let t = ''; for (let k = a; k < b; k++) t += s[k] === '\n' ? '\n' : ' '; return t; };
  const longAt = (p) => {                       // "[[" or "[==[" at p: its level, or -1
    if (s[p] !== '[') return -1;
    let q = p + 1;
    while (s[q] === '=') q++;
    return s[q] === '[' ? q - p - 1 : -1;
  };
  const longEnd = (p, level) => {               // the index after the bracket that closes the one opened at p
    const close = ']' + '='.repeat(level) + ']';
    const e = s.indexOf(close, p + level + 2);
    return e < 0 ? n : e + close.length;
  };
  const cut = (a, b, quote) => {                // [a, b) becomes blanks, between quotes when it was a string
    parts.push(s.slice(from, a));
    parts.push(quote ? '"' + blank(a + 1, Math.max(a + 1, b - 1)) + (b - 1 > a ? '"' : '') : blank(a, b));
    from = b;
  };
  while (i < n) {
    const c = s[i];
    if (c === '-' && s[i + 1] === '-') {
      const level = longAt(i + 2);
      const nlAt = s.indexOf('\n', i);
      const e = level >= 0 ? longEnd(i + 2, level) : (nlAt < 0 ? n : nlAt);
      cut(i, e, false); i = e;
    } else if (c === '"' || c === "'") {
      let e = i + 1;
      while (e < n && s[e] !== c && s[e] !== '\n') e += s[e] === '\\' ? 2 : 1;
      e = Math.min(n, e + 1);
      cut(i, e, true); i = e;
    } else if (c === '[' && longAt(i) >= 0) {
      const e = longEnd(i, longAt(i));
      cut(i, e, true); i = e;
    } else i++;
  }
  parts.push(s.slice(from));
  return parts.join('');
}

const SCAN_OPEN = new Set(['function', 'if', 'do', 'repeat']);
const SCAN_CLOSE = new Set(['end', 'until']);
// three passes, not one alternation: `ImGui.Show(` is a table and a call, and a match of the
// table would swallow the dot the call starts at
const SCAN_CALLS = /[.:]\s*([A-Za-z_][A-Za-z0-9_]*)\s*\(/g;
const SCAN_CALLBACKS = /\bMC_[A-Z0-9_]+\b/g;
const SCAN_TABLES = /(?:^|[^.:\w])([A-Z][A-Za-z0-9_]*)\s*[.:(]/g;
const SCAN_DEFINED = /\bfunction\s+(?:[A-Za-z_][A-Za-z0-9_]*\s*[.:]\s*)*([A-Za-z_][A-Za-z0-9_]*)\s*\(|[.:]\s*([A-Za-z_][A-Za-z0-9_]*)\s*=\s*function\b/g;

// One file's facts: { says, quits, yields, names, defined }.
// `quits` counts, at the top level of the file (inside no function):
//   if not REPENTOGON [or ...] then ... return | error(...) ... end
//   if REPENTOGON == nil [or ...] then ... (the same)
//   the else branch of  if REPENTOGON then ... else ... return | error(...) ... end
//   assert(REPENTOGON ...)
// `yields` counts  if REPENTOGON then return [true|false|nil] end  at any depth.
export function scanLua(src) {
  const code = stripLua(src);
  const names = new Set(), defined = new Set();
  for (const m of code.matchAll(SCAN_CALLS)) names.add(m[1]);
  for (const m of code.matchAll(SCAN_CALLBACKS)) names.add(m[0]);
  for (const m of code.matchAll(SCAN_TABLES)) names.add(m[1]);
  for (const m of code.matchAll(SCAN_DEFINED)) defined.add(m[1] || m[2]);
  names.delete('REPENTOGON');
  const says = (code.match(/\bREPENTOGON\b/g) || []).length;
  if (!says) return { says: 0, quits: 0, yields: 0, names, defined };

  const tok = code.match(/[A-Za-z_][A-Za-z0-9_]*|==|~=|[()]|[^\sA-Za-z_0-9()]/g) || [];
  let quits = 0, yields = 0, fdepth = 0;
  const stack = [];                              // the open blocks
  const guards = [];                             // the top-level tests being read: { depth, live, hit }
  for (let i = 0; i < tok.length; i++) {
    const t = tok[i];
    if (t === 'assert' && fdepth === 0 && tok[i + 1] === '(' && tok[i + 2] === 'REPENTOGON') quits++;
    if (t === 'if') {
      // the condition, without its brackets, up to `then`
      const cond = [];
      let j = i + 1;
      for (; j < tok.length && tok[j] !== 'then' && cond.length < 40; j++) if (tok[j] !== '(' && tok[j] !== ')') cond.push(tok[j]);
      const present = cond.length === 1 && cond[0] === 'REPENTOGON';
      if (present && tok[j + 1] === 'return') {
        const k = (tok[j + 2] === 'true' || tok[j + 2] === 'false' || tok[j + 2] === 'nil') ? j + 3 : j + 2;
        if (tok[k] === 'end') yields++;
      }
      stack.push('if');
      if (fdepth === 0) {
        const absent = (cond[0] === 'not' && cond[1] === 'REPENTOGON' && (cond.length === 2 || cond[2] === 'or'))
          || (cond[0] === 'REPENTOGON' && cond[1] === '==' && cond[2] === 'nil' && (cond.length === 3 || cond[3] === 'or'))
          || (cond[0] === 'nil' && cond[1] === '==' && cond[2] === 'REPENTOGON' && (cond.length === 3 || cond[3] === 'or'));
        if (absent || present) guards.push({ depth: stack.length, live: absent, hit: false });
      }
      continue;
    }
    if (SCAN_OPEN.has(t)) { stack.push(t); if (t === 'function') fdepth++; continue; }
    if (SCAN_CLOSE.has(t)) {
      const g = guards[guards.length - 1];
      if (g && g.depth === stack.length) { if (g.hit) quits++; guards.pop(); }
      if (stack.pop() === 'function') fdepth--;
      continue;
    }
    const g = guards[guards.length - 1];
    if (!g) continue;
    if ((t === 'else' || t === 'elseif') && g.depth === stack.length) {
      // the branch for a game without REPENTOGON is over; or, of `if REPENTOGON then`, it begins at a plain else
      if (g.live) { if (g.hit) quits++; guards.pop(); } else if (t === 'else') g.live = true; else guards.pop();
      continue;
    }
    if (g.live && fdepth === 0 && (t === 'return' || (t === 'error' && (tok[i + 1] === '(' || tok[i + 1] === '"')))) g.hit = true;
  }
  return { says, quits, yields, names, defined };
}

const SCAN_NAMES_MAX = 8000;                     // per mod; External Item Descriptions has about 2,000

// The page's side: add each mod's files as they are seeded, then ask for the file.
export function createModScan() {
  const mods = new Map();
  const dec = new TextDecoder('utf-8');
  return {
    // files: [{ rel, bytes }]. Only .lua is read, and only if some file has the word at all.
    // Returns the mod's row, or null when its code never names REPENTOGON.
    add(id, files) {
      const lua = (files || []).filter((f) => /\.lua$/i.test(f.rel));
      const texts = lua.map((f) => [String(f.rel).replace(/\\/g, '/').toLowerCase(), dec.decode(f.bytes)]);
      if (!texts.some(([, t]) => t.includes('REPENTOGON'))) return null;
      const row = { says: 0, quits: 0, yields: 0, files: lua.length, names: new Set() };
      const defined = new Set();
      for (const [rel, t] of texts) {
        const r = scanLua(t);
        row.says += r.says; row.yields += r.yields;
        if (rel === 'main.lua') row.quits += r.quits;
        for (const nm of r.names) row.names.add(nm);
        for (const nm of r.defined) defined.add(nm);
      }
      if (!row.says) return null;                // named only in comments and strings
      for (const nm of defined) row.names.delete(nm);
      mods.set(String(id).toLowerCase(), row);
      return row;
    },
    size() { return mods.size; },
    // the file the layer loads (B.load("modscan.lua")): a Lua table
    lua() {
      const q = (s) => '"' + String(s).replace(/[^A-Za-z0-9_ .!+-]/g, '_') + '"';
      const rows = [...mods].sort((a, b) => (a[0] < b[0] ? -1 : 1)).map(([id, r]) => {
        const names = [...r.names].filter((nm) => /^[A-Za-z_][A-Za-z0-9_]*$/.test(nm)).sort().slice(0, SCAN_NAMES_MAX);
        return `  [${q(id)}] = { says = ${r.says}, quits = ${r.quits}, yields = ${r.yields}, files = ${r.files}, names = ${q(names.join(' '))} },`;
      });
      return '-- generated by the page at this start (mods.mjs createModScan): what the Lua of each installed mod says about REPENTOGON\n'
        + `return { version = 1, mods = {\n${rows.join('\n')}\n} }\n`;
    },
  };
}

// ---- the menu, drawn like the game's own -------------------------------------

const mib = (n) => (n >= 1048576 ? `${(n / 1048576).toFixed(1)} MB` : `${Math.max(1, Math.round(n / 1024))} KB`);
// Round 108: a packed mod's download in words -- `short` for a row's note (a per cent,
// or INSTALLED once whole), `note` for the remove list, `long` for its description
export function packedWords(have, total, state) {
  const mb = (n) => Math.round(n / 1048576);
  if (have >= total) return { short: 'INSTALLED', note: `${mb(total)} MB`, long: `ALL ${mb(total)} MB DOWNLOADED`, pct: 100 };
  const pct = Math.min(99, Math.floor(100 * have / total));
  // the description's line is narrow: a few words for why it is not moving
  const why = state === 'noroom' ? ', NO ROOM FOR MORE' : state === 'paused' ? ', PAUSED' : '';
  return { short: `${pct}%`, note: `${mb(have)} OF ${mb(total)} MB`, long: `${mb(have)} OF ${mb(total)} MB DOWNLOADED${why}`, pct };
}

// opts: { paper, log, catalogueBase, onInstalled() }
// `paper` is createPaperMenu(...) from menu_overlay.mjs: the game's own paper,
// font, cursor and sounds. The two file inputs are the only DOM here, because a
// file picker cannot be opened from a canvas.
export function createModsMenu(opts) {
  const o = opts || {};
  const log = o.log || (() => {});
  const paper = o.paper;
  // the browser (mod_browser.mjs) when the build carries its art; the paper otherwise
  const browser = o.browser || null;
  // round 108: the page's one pack store and background download (play.mjs), shared
  // with the game; a menu on its own makes a store of its own
  const packs = o.packs || null;
  const packStore = () => o.store || createPackStore({ log });
  let db = null, mods = [], catalogue = null, message = null, dirty = false, busy = false;
  let catalogueLoading = false, catalogueError = null, phase = null, catalogueRevision = 0;
  const fresh = new Set();                     // installed during this visit: they load on close
  const redraw = () => { paper.redraw(); if (browser && browser.isOpen()) browser.redraw(); };
  let progress = null, busyId = null;        // per cent of the mod being downloaded, and which
  let step = null;                             // round 95: { at, of, name } while a chain installs
  let view = 'installed';                      // or 'browse'
  let search = '';

  const hiddenInput = (id, setup) => {
    const el = document.createElement('input');
    el.type = 'file'; el.id = id; el.hidden = true;
    setup(el);
    document.body.appendChild(el);
    return el;
  };
  const fileInput = hiddenInput('mods-file', (el) => { el.accept = '.zip,application/zip'; });
  const dirInput = hiddenInput('mods-folder', (el) => {
    el.setAttribute('webkitdirectory', ''); el.setAttribute('directory', ''); el.multiple = true;
  });

  // round 108: how much of an installed packed mod is kept (createPackDownloader), in
  // words for its row: `short` for a list's note, `long` for its description
  const keptWords = (id) => {
    const p = packs && packs.progress(id);
    if (!p || !(p.total > 0)) return null;
    return packedWords(p.have, p.total, packs.stats().state);
  };
  // round 116: what the catalogue check did to an installed mod (createModUpdater)
  const updateNote = (id) => (o.updates ? o.updates.note(id) : null);
  // an installed row's note: corrupt data first, then packed download progress or update status
  const installedNote = (m) => {
    if (m && m.corrupt) return 'CORRUPT - REMOVE';
    const kept = isPacked(m) ? keptWords(m.id) : null;
    if (kept && kept.short !== 'INSTALLED') return kept.short;
    return (updateNote(m.id) || {}).short || (kept ? kept.short : null);
  };
  // the menus show it as it moves, a few times a second at most
  let redrawSoon = null;
  if (packs) packs.onChange(() => {
    if (redrawSoon || !(paper.isOpen() || (browser && browser.isOpen()))) return;
    redrawSoon = setTimeout(() => { redrawSoon = null; catalogueRevision++; redraw(); }, 250);
  });

  const say = (text, changed) => {
    message = text ? String(text).toUpperCase().slice(0, 64) : null;
    if (changed) dirty = true;
    log(`[mods] ${text}`);
    redraw();
  };

  async function refresh() {
    try { db = db || await openModDb(); mods = db ? await listMods(db) : []; }
    catch (e) { mods = []; say(`the mod store is unavailable: ${e.message}`); }
    finally { catalogueRevision++; }
  }

  // round 116: where the next install comes from -- set by add() for a catalogue mod
  // (with what it is: entryIdentity), so that it can follow the catalogue; anything
  // else is from this device and is never touched by an update
  let origin = null;
  async function install(entries, fallback) {
    const from = origin || { source: 'device' };
    origin = null;
    const { mod, files, dropped, madeMetadata } = planMod(entries, fallback);
    Object.assign(mod, from);
    if (mod.bytes > SEED_BUDGET) {
      throw new Error(`${mod.name} is ${mib(mod.bytes)}; the game is given ${mib(SEED_BUDGET)} for mods`);
    }
    db = db || await openModDb();
    if (!db) throw new Error('this browser keeps no database, so a mod could not be kept');
    const already = await getMod(db, mod.id);
    if (already) throw new Error(`${already.name} is already installed`);
    await putMod(db, mod, files);
    const notes = [];
    if (madeMetadata) notes.push('metadata written');
    if (dropped.length) notes.push(`${dropped.length} path(s) dropped`);
    await refresh();
    // round 107: a packed mod is never seeded, so it takes nothing of the budget
    if (mods.filter((x) => !isPacked(x)).reduce((n, x) => n + x.bytes, 0) > SEED_BUDGET) notes.push(`over the ${mib(SEED_BUDGET)} budget`);
    // Round 82: installing a mod is choosing to have mods on. A page that ran
    // before round 81 wrote EnableMods=0 and kept it, so the mod was seeded, the
    // engine listed it, and nothing happened -- the quietest failure there is.
    if (o.onInstalled) { try { await o.onInstalled(); } catch (e) { log(`[mods] the options: ${e.message}`); } }
    say(`${mod.name}: ${files.length} file(s)${notes.length ? ', ' + notes.join(', ') : ''}`, true);
  }

  async function take(input) {
    if (busy) return;
    busy = true;
    try {
      say('reading...');
      const { entries, fallback } = await importFrom(input.files);
      await install(entries, fallback);
    } catch (e) { say(`import failed: ${e.message}`); }
    input.value = '';
    busy = false;
  }

  // A folder or an archive dropped on the window, which is the one way in that
  // takes either -- the two pickers cannot.
  async function drop(dt) {
    if (busy) return;
    busy = true;
    try {
      say('reading...');
      let entries = await entriesFromDrop(dt);
      if (!entries) { const r = await importFrom(dt.files); entries = r.entries; await install(entries, r.fallback); return; }
      if (!entries.length) throw new Error('nothing in what was dropped');
      if (entries.length === 1 && !entries[0].name.includes('/')) {
        const one = entries[0];
        const r = await archiveEntries(one.bytes, one.name);
        await install(r.entries, r.fallback);
        return;
      }
      const top = entries[0].name.split('/')[0];
      await install(entries, entries.every((e) => e.name.startsWith(`${top}/`)) ? top : null);
    } catch (e) { say(`import failed: ${e.message}`); }
    busy = false;
  }

  async function toggle(mod) {
    if (busy) return;
    busy = true;
    try {
      await setModEnabled(db, mod.id, !mod.enabled);
      await refresh();
      say(`${mod.name} ${mod.enabled ? 'off' : 'on'}`, true);
    } catch (e) { say(`could not change ${mod.name}: ${e.message}`); }
    busy = false;
  }

  // Round 107: a packed mod installed from the catalogue -- its index and eager
  // lane into the Cache API, a row in the mods store with no files.
  async function installPacked(entry, onProgress) {
    db = db || await openModDb();
    if (!db) throw new Error('this browser keeps no database, so a mod could not be kept');
    if (smallDevice()) throw new Error(`${entry.name} needs more memory than a phone's browser gives the game`);
    const already = await getMod(db, entry.id);
    if (already) throw new Error(`${already.name} is already installed`);
    const store = packStore();
    const base = packBase(o.catalogueBase, entry);
    const p = entry.packed;
    const want = (p.indexBytes || 0) + (p.eagerBytes || 0);
    let got = 0;
    const gz = await store.get(base, p.index, p.indexBytes == null ? null : p.indexBytes);
    got += gz.length; if (onProgress) onProgress(got, want);
    const index = parseIndex(new TextDecoder().decode(await gunzipBytes(gz)));
    let eager = 0;
    for (const [name, size, lane] of index.packs) {
      if (lane !== 'eager') continue;
      await store.get(base, name, size);
      got += size; eager += size;
      if (onProgress) onProgress(got, want);
    }
    // the rest is fetched as it is played, so the browser is asked not to clear it under pressure
    try { if (typeof navigator !== 'undefined' && navigator.storage && navigator.storage.persist) await navigator.storage.persist(); } catch { /* best effort */ }
    const mod = { id: entry.id, name: entry.name || index.name || entry.id, files: index.files, bytes: index.bytes,
                  version: entry.version || index.version || '', added: Date.now(), enabled: true,
                  source: 'catalogue', cat: entryIdentity(entry),
                  packed: { base, index: p.index, indexBytes: gz.length, eagerBytes: eager,
                            storedBytes: index.packs.reduce((n, x) => n + x[1], 0) } };
    await putMod(db, mod, []);
    await refresh();
    if (o.onInstalled) { try { await o.onInstalled(); } catch (e) { log(`[mods] the options: ${e.message}`); } }
    say(`${mod.name}: ${mod.files} file(s), ${mib(got)} now, the rest as it is played`, true);
    // round 108: and the rest from now on, in the background, while the player is still here
    if (packs) packs.start().catch((e) => log(`[mods] the background download: ${e.message}`));
  }

  async function remove(mod) {
    if (busy) return;
    busy = true;
    try {
      // round 107: a packed mod takes its packs with it, except any another installed one names
      let freed = 0;
      if (isPacked(mod)) {
        if (packs) packs.forget(mod.id);
        const store = packStore();
        freed = await store.drop(await packsOnlyOf(store, mod, mods));
        // round 116: and those of the version an update replaced, if they are still kept
        if (mod.packed.prev) {
          try { freed += await store.drop(await stalePacks(store, mod.packed.prev, mod.packed.base, mods.filter((x) => x.id !== mod.id))); }
          catch { /* kept: another start's check frees them */ }
        }
      }
      await deleteMod(db, mod.id); await refresh();
      say(`${mod.name} removed${freed ? `, ${freed} pack(s) freed` : ''}`, true);
    }
    catch (e) { say(`could not remove ${mod.name}: ${e.message}`); }
    busy = false;
  }

  async function loadCatalogue() {
    if (catalogue || catalogueLoading) return;
    catalogueLoading = true; catalogueError = null;
    redraw();
    try {
      catalogue = await fetchCatalogue(o.catalogueBase);
      catalogueRevision++;
      log(`[mods] ${catalogue.mods.length} mod(s) to choose from`);
    } catch (e) { catalogueError = `the catalogue: ${e.message}`; log(`[mods] ${catalogueError}`); }
    catalogueLoading = false;
    redraw();
  }

  async function openBrowse() {
    view = 'browse'; search = ''; message = null;
    paper.redraw();
    if (catalogue) return;
    say('fetching the catalogue...');
    await loadCatalogue();
    message = catalogueError ? String(catalogueError).toUpperCase() : null;
    paper.redraw();
  }

  // an older modpack.py kept the first 400 characters of a description: one that
  // long, and not known to be whole, was cut
  const describe = (raw, whole) => { const t = cleanModText(raw); return !whole && String(raw || '').length >= 398 && t ? `${t.replace(/[\s.,;:-]+$/, '')}...` : t; };
  // What the browser lists: the catalogue, cleaned of its BBCode, plus the mods
  // added from this device that the catalogue does not have (so they can go).
  function browserItems() {
    const have = new Map(mods.map((m) => [m.id, m]));
    const byId = new Map(((catalogue && catalogue.mods) || []).map((m) => [m.id, m]));
    const list = ((catalogue && catalogue.mods) || []).map((m) => ({
      id: m.id, name: cleanModName(m.name), desc: describe(m.description, m.whole), version: m.version || '',
      bytes: m.bytes || 0, files: m.files || 0, installed: have.has(m.id), big: !isPacked(m) && (m.bytes || 0) > SEED_BUDGET,
      // a packed mod on a phone: not offered (smallDevice above)
      needsComputer: isPacked(m) && smallDevice(),
      // round 107: a packed mod downloads its eager lane now and the rest as it is played;
      // round 108: installed, how much of it is kept by now
      // round 116: an installed mod the catalogue updated says so first
      sizeNote: (have.has(m.id) && (updateNote(m.id) || {}).long) || (isPacked(m) ? ((have.has(m.id) && keptWords(m.id)) || {}).long
        || `${mib((m.packed.eagerBytes || 0) + (m.packed.indexBytes || 0))} NOW, UP TO ${mib(m.bytes || 0)}` : null),
      rowNote: have.has(m.id) ? installedNote(m) : null,
      // round 123: the catalogue marks a mod that runs here with known gaps (modpack.py --experimental)
      experimental: m.experimental === true,
      // round 95: what installing it brings along, by name
      requires: (Array.isArray(m.requires) ? m.requires : []).map((r) => (byId.has(r) ? cleanModName(byId.get(r).name) : r)),
    }));
    const listed = new Set(list.map((m) => m.id));
    for (const m of mods) {
      if (listed.has(m.id)) continue;
      list.push({ id: m.id, name: cleanModName(m.name), desc: 'Added from this device.', version: m.version || '',
        bytes: m.bytes || 0, files: m.files || 0, installed: true, big: false, requires: [] });
    }
    return list.sort((a, b) => a.name.localeCompare(b.name, undefined, { sensitivity: 'base' }));
  }

  async function openBrowser() {
    await refresh();
    if (!browser || !(await browser.supported())) return false;
    message = null;
    await browser.open({
      items: browserItems,
      revision: () => catalogueRevision,
      status: () => ({ loading: catalogueLoading, error: catalogueError, busyId, progress, phase, message, fresh, step }),
      install: (id) => { const entry = catalogue && catalogue.mods.find((m) => m.id === id); return entry ? add(entry) : null; },
      remove: async (id) => { const mod = mods.find((m) => m.id === id); if (mod) await remove(mod); },
      addFromDevice: () => fileInput.click(),
      onClose: () => reloadIfNew(),
    });
    loadCatalogue();
    return true;
  }

  // Round 95: a mod that needs others brings them: its required mods are downloaded
  // and installed first (requiredChain), each once, under the one row the player
  // chose, which counts them off (1 OF 2 ...).
  async function add(entry) {
    if (busy) return;
    busy = true;
    try {
      db = db || await openModDb();
      if (db && await getMod(db, entry.id)) throw new Error('already installed');
      await refresh();
      const { order, missing } = requiredChain((catalogue && catalogue.mods) || [entry], entry.id, new Set(mods.map((m) => m.id)));
      if (missing.length) throw new Error(`it needs ${missing.join(', ')}, which the browser does not have`);
      // a phone is refused before anything is fetched: the paper list's row still takes Enter, and
      // without this the mods it needs were installed first and then the mod itself refused
      const heavy = smallDevice() && order.find((e) => isPacked(e));
      if (heavy) throw new Error(`${heavy.id === entry.id ? 'it' : cleanModName(heavy.name)} needs more memory than a phone's browser gives the game`);
      // the row carries the percentage while it downloads, the line says what for
      busyId = entry.id;
      for (let i = 0; i < order.length; i++) {
        const e = order[i];
        step = order.length > 1 ? { at: i + 1, of: order.length, name: cleanModName(e.name) } : null;
        progress = 0;
        phase = 'download';
        message = browser && browser.isOpen() ? null : (step ? `DOWNLOADING ${step.at} OF ${step.of}...` : 'DOWNLOADING...');
        redraw();
        const onProgress = (n, total) => {
          const pct = total ? Math.min(100, Math.round(100 * n / total)) : 0;
          if (pct === progress) return;                    // a redraw a frame is plenty
          progress = pct;
          redraw();
        };
        // round 107: a packed mod is its index and eager lane now, the rest as it is played
        if (isPacked(e)) { await installPacked(e, onProgress); fresh.add(e.id); continue; }
        const zip = await fetchMod(o.catalogueBase, e, onProgress);
        // round 116: what was installed, kept in its record (the catalogue's sizes and the zip's sha256)
        const cat = entryIdentity(e, await sha256Hex(zip));
        progress = null;
        phase = 'unpack';
        message = browser && browser.isOpen() ? null : 'UNPACKING...';
        redraw();
        const entries = await unzip(zip.buffer.slice(zip.byteOffset, zip.byteOffset + zip.byteLength));
        origin = { source: 'catalogue', cat };
        await install(entries, e.name);
        fresh.add(e.id);
      }
      if (order.length > 1) say(`${cleanModName(entry.name)} and ${order.length - 1} mod(s) it needs`, true);
      if (browser && browser.isOpen()) message = null;
    } catch (e) { say(`${entry.name}: ${e.message}`); }
    busyId = null; progress = null; phase = null; step = null;
    busy = false;
    redraw();
  }

  // ---- what the paper shows
  function model() {
    if (view === 'browse') {
      const have = new Set(mods.map((m) => m.id));
      const q = search.trim().toLowerCase();
      const list = ((catalogue && catalogue.mods) || []).filter((m) =>
        !q || m.name.toLowerCase().includes(q) || (m.description || '').toLowerCase().includes(q));
      const rows = list.map((m) => ({
        label: m.name.replace(/^[!\s]+/, ''),
        note: busyId === m.id && progress != null ? `${progress}%`
          : have.has(m.id) ? installedNote(m) || 'INSTALLED' : (!isPacked(m) && m.bytes > SEED_BUDGET ? 'TOO BIG'
            : isPacked(m) && smallDevice() ? NEEDS_COMPUTER
              : mib(isPacked(m) ? (m.packed.eagerBytes || 0) + (m.packed.indexBytes || 0) : m.bytes)),
        dim: have.has(m.id) || (!isPacked(m) && m.bytes > SEED_BUDGET) || (isPacked(m) && smallDevice()),
        // what the mod does, under the list, as the game's own mods screen shows it
        // round 123: a mod the catalogue marks experimental says so first
        detail: [m.experimental === true ? `${EXPERIMENTAL_TAG}: ${EXPERIMENTAL_NOTE}` : '',
          m.version ? `V${m.version}` : '', have.has(m.id) ? ((updateNote(m.id) || {}).long || '') : '',
          have.has(m.id) && isPacked(m) ? ((keptWords(m.id) || {}).long || '') : '',
          m.description || 'NO DESCRIPTION'].filter(Boolean).join(' - '),
        action: () => (have.has(m.id) ? say(`${m.name} is already installed`) : add(m)),
      }));
      rows.push({ label: 'FROM THIS DEVICE', detail: 'A .ZIP OR A FOLDER OF A MOD YOU ALREADY HAVE', action: () => fileInput.click() });
      if (mods.length) rows.push({ label: 'REMOVE A MOD', detail: `${mods.length} INSTALLED`, action: () => { view = 'remove'; message = null; paper.redraw(); } });
      rows.push({ label: 'BACK', action: () => paper.close('back') });
      return { title: 'MOD BROWSER', rows, search, searchHint: 'SEARCH', message,
        footer: catalogue ? `${list.length} OF ${catalogue.mods.length} MODS` : null };
    }
    // Round 84: what is installed belongs on the game's own mods screen, which
    // lists it, greys it and toggles it already. This menu is what that screen
    // cannot do: bring a mod in, and take one out again.
    if (view === 'remove') {
      const rows = mods.map((m) => ({
        label: m.name,
        note: m.corrupt ? 'CORRUPT' : ((isPacked(m) && (keptWords(m.id) || {}).note) || mib(m.bytes)),
        action: () => remove(m),
        remove: () => remove(m),
      }));
      rows.push({ label: 'BACK', action: () => { view = 'installed'; message = null; paper.redraw(); } });
      return { title: 'REMOVE MOD', rows, message: message || (mods.length ? null : 'NO MODS') };
    }
    const rows = [];
    rows.push({ label: 'IMPORT MOD', action: () => fileInput.click() });
    if (o.catalogueBase) rows.push({ label: 'MOD BROWSER', action: () => openBrowse() });
    if (mods.length) rows.push({ label: 'REMOVE MOD', action: () => { view = 'remove'; message = null; paper.redraw(); } });
    rows.push({ label: 'BACK', action: () => paper.close('back') });
    return { title: 'MODS', rows, message: message || 'OR DROP A FOLDER OR .ZIP HERE' };
  }

  fileInput.addEventListener('change', () => take(fileInput));
  dirInput.addEventListener('change', () => take(dirInput));
  // the window takes a drop while the menu is up, and only then: the game has the
  // page to itself otherwise
  const acceptsDrop = () => paper.isOpen() || (browser && browser.isOpen());
  const overDrop = (ev) => { if (acceptsDrop()) { ev.preventDefault(); ev.dataTransfer.dropEffect = 'copy'; } };
  window.addEventListener('dragover', overDrop);
  window.addEventListener('drop', (ev) => {
    if (!acceptsDrop()) return;
    ev.preventDefault();
    drop(ev.dataTransfer);
  });

  // The engine scans mods/ once, before main. So a mod that arrived during this
  // visit is in the page's store and not in the game's list, and the only way
  // into that list is another boot: closing the menu after an import reloads.
  // R still does it early, for anyone who wants it before closing.
  const reloadIfNew = () => { if (dirty) location.reload(); };

  // 'browse' opens straight onto the catalogue (the MODS screen's BROWSE MODS
  // paper); with no catalogue configured it is the import menu.
  const open = async (start) => {
    view = 'installed'; search = ''; message = null;
    if (start === 'browse' && o.catalogueBase && await openBrowser()) return;
    await refresh();
    if (start === 'browse' && o.catalogueBase) openBrowse();
    await paper.open(model, {
      onClose: reloadIfNew,
      onKey: (code, key) => {
        if (code === 'KeyR' && dirty) { location.reload(); return true; }
        if (view === 'browse') {
          if (code === 'Backspace') { search = search.slice(0, -1); paper.redraw(); return true; }
          if (key && key.length === 1 && /[ -~]/.test(key)) { search += key; paper.redraw(); return true; }
        }
        // X and not Delete: the page is handed the keys the input shim forwards,
        // and Delete is not one of them, so a row bound to it never went
        if (code === 'KeyX' && view === 'remove') {
          const row = paper.currentRow();
          if (row && row.remove) { row.remove(); return true; }
        }
        return false;
      },
    });
  };
  return {
    open,
    close: () => { if (browser && browser.isOpen()) browser.close(); else paper.close('back'); },
    isOpen: () => paper.isOpen() || !!(browser && browser.isOpen()),
    refresh,
    // touch: where a tap lands on the paper, and acting on a row
    hit: (gx, gy) => paper.hit(gx, gy), tapRow: (i) => paper.tapRow(i),
    // the browser takes taps and clicks in client pixels (it may cover the whole screen)
    inBrowser: () => !!(browser && browser.isOpen()),
    tapClient: (cx, cy) => (browser && browser.isOpen() ? browser.tapClient(cx, cy) : false),
    wheel: (dy, cx, cy) => { if (browser && browser.isOpen()) browser.wheel(dy, cx, cy); },
    // a swipe that starts on the chosen mod's description scrolls it; true when it did
    swipeClient: (cx, cy, key) => (browser && browser.isOpen() && browser.swipeClient ? browser.swipeClient(cx, cy, key) : false),
    browsing: () => (browser && browser.isOpen()) || view === 'browse',
    onKey: (ev, down) => (browser && browser.isOpen() ? browser.onKey(ev, down) : paper.onKey(ev, down)),
    element: () => (browser && browser.isOpen() ? browser.element() : paper.element()),
    // What a driver can see: the same model the paper draws, flattened. Rows are
    // labels rather than the rows themselves, so nothing outside can call an
    // action -- a driver has to press the key a player would.
    state: () => {
      if (browser && browser.isOpen()) {
        const b = browser.state();
        return { view: 'browser', dirty, message, search: b.query, title: 'MOD BROWSER', rows: b.shown, current: b.current,
                 browser: b, mods: mods.map((x) => ({ id: x.id, name: x.name, enabled: x.enabled })) };
      }
      const m = model();
      return { view, dirty, message, search, title: m.title, rows: m.rows.map((r) => r.label),
               current: (paper.currentRow() || {}).label || null,
               mods: mods.map((x) => ({ id: x.id, name: x.name, enabled: x.enabled })) };
    },
  };
}
