// Round 31: saves persist.
//
// The RAM-FS lived for one process: every persistentgamedata*.dat the game
// wrote on a game over was gone at the next boot. The FS shim now hands a
// written file to the host when it is closed (Module.isaacPersist) and
// announces a delete (Module.isaacUnlink); the node driver writes them
// under ISAAC_SAVE_DIR and seeds them back, the browser page keeps them in
// IndexedDB. These pins keep the three parts agreeing; the selftest holds
// the C contract (fclose hands the bytes and the key; DeleteFileA unlinks).
import test from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync, existsSync } from 'node:fs';
import { join, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';
import { Script } from 'node:vm';

const root = join(dirname(fileURLToPath(import.meta.url)), '..');
const rd = (...p) => readFileSync(join(root, ...p), 'utf8');

test('the FS shim persists on fclose of a written file and unlinks on delete, through host hooks or Module callbacks', () => {
  const c = rd('scripts', 'recomp', 'host', 'src', 'host_shims_fs.c');
  assert.ok(c.includes('if (g_file_w[fi]) fs_persist(fs_file_entry(fi));'), 'fclose hands the written entry to the store');
  assert.ok(c.includes('Module.isaacPersist(k, s, data, len)'), 'the browser/node callback carries key, seed path, bytes');
  assert.ok(c.includes('Module.isaacUnlink(k, s)'), 'and deletes are announced');
  assert.equal((c.match(/fs_unpersist\(e\);/g) || []).length, 3, 'remove(), DeleteFileA, and MoveFileExA all announce');
  assert.ok(c.includes('c:/isaac/'), 'isaac_fs_plain_path_arg canonicalises //data paths for direct-disk HasModData/RemoveModData');
  assert.ok(c.includes('if (!e || e->is_dir || e->windowed) return;'), 'directories and windowed archives never persist');
  assert.ok(c.includes('void isaac_fs_set_persist_hooks(isaac_fs_persist_fn p, isaac_fs_unlink_fn u)'), 'the selftest hooks');
});

test('the selftest covers the contract', () => {
  const s = rd('scripts', 'recomp', 'host', 'selftest.c');
  for (const what of ['fclose hands the written bytes to the persist hook', 'with the file\'s key',
    'DeleteFileA reaches the unlink hook', 'nothing reaches the host before the close']) {
    assert.ok(s.includes(what), what);
  }
  const report = join(root, 'output', 'recomp', 'host', 'build-selftest.json');
  if (existsSync(report)) {
    const j = JSON.parse(readFileSync(report, 'utf8'));
    assert.equal(j.failures ?? j.run?.failures ?? 0, 0, 'the last selftest run had no failures');
  }
});

test('one display adapter, monitor and mode are enumerated, so GLFW has a primary monitor for a re-read options.ini', () => {
  // the second load of a persisted profile aborted in the game's VSync
  // setter (0x00925ce0): glfwGetPrimaryMonitor() was NULL because
  // EnumDisplayDevicesW enumerated nothing
  const w = rd('scripts', 'recomp', 'host', 'src', 'host_shims_win.c');
  assert.ok(w.includes('#define ISAAC_ADAPTER_NAME "\\\\\\\\.\\\\DISPLAY1"'), 'the adapter name GLFW keys its monitor by');
  assert.ok(w.includes("put_wstr(out + 4, adapter ? ISAAC_ADAPTER_NAME : ISAAC_MONITOR_NAME, 32);"), 'adapters then monitors, one each');
  assert.ok(w.includes('isaac_w32(dm + 184, 60);            /* dmDisplayFrequency */'), 'a 60 Hz mode');
  assert.ok(w.includes('if (!(mode == 0 || mode == 0xFFFFFFFFu || mode == 0xFFFFFFFEu)'), 'mode 0, ENUM_CURRENT_SETTINGS and ENUM_REGISTRY_SETTINGS answer; nothing else');
  const s = rd('scripts', 'recomp', 'host', 'selftest.c');
  for (const what of ['adapter 0 is a primary display device named \\\\\\\\.\\\\DISPLAY1', 'the adapter has one active monitor',
    'ENUM_CURRENT_SETTINGS is the 1280x720 32-bit 60 Hz mode', 'and mode 1 does not exist']) {
    assert.ok(s.includes(what), what);
  }
});

test('the node driver keeps saves under ISAAC_SAVE_DIR, without the fake cwd root, and seeds them back after the tree', () => {
  const d = rd('scripts', 'recomp', 'lift', 'boot_integration.mjs');
  assert.ok(d.includes("const SAVE_STORE = process.env.ISAAC_SAVE_DIR ?"), 'ISAAC_SAVE_DIR selects the store; unset writes nothing');
  assert.ok(d.includes("const storeRel = (key, src) => src || key.replace(/^c:\\/isaac\\//, '');"),
    'a game-created file drops the c:/isaac/ root the host answers USERPROFILE with; a seeded file keeps its seed path');
  assert.ok(d.includes('m.isaacPersist = (key, src, ptr, len) => {') && d.includes('writeFileSync(abs, m.HEAPU8.subarray(ptr, ptr + len));'),
    'the persist callback writes the guest bytes');
  assert.ok(d.includes('m.isaacUnlink = (key, src) => {'), 'the unlink callback');
  const seed = d.indexOf("stageOk('seed extracted instance tree'");
  const restore = d.indexOf("stageOk('restore saves'");
  const main = d.indexOf("stageOk('main @ 0x00931050'");
  assert.ok(seed > 0 && restore > seed && main > restore, 'restored after the instance tree, before main');
  assert.ok(d.includes("else if (seedFile(r, readFileSync(p))) { n += 1;"), 'restored files are seeded eagerly (they are small)');
});

test('the browser page keeps saves in IndexedDB and restores them before main', () => {
  const w = rd('scripts', 'recomp', 'web', 'boot_web.mjs');
  assert.ok(w.includes("const persistOn = params.get('persist') !== '0';"), 'persist=0 turns the store off');
  assert.ok(w.includes('cfg.isaacPersist = (key, src, ptr, len) => {'), 'the persist callback');
  assert.ok(w.includes('const bytes = m.HEAPU8.slice(ptr, ptr + len);'), 'copies the bytes out of the guest heap');
  assert.ok(w.includes('cfg.isaacUnlink = (key, src) => {'), 'the unlink callback');
  assert.ok(w.includes("st.put({ src: p.src, bytes: p.bytes }, p.key); else st.delete(p.key);"), 'keyed by the FS key');
  const seed = w.indexOf("await stageOk('register instance tree lazily'");
  const restore = w.indexOf("await stageOk('restore saves'");
  const main = w.indexOf('_isaac_run_main');
  assert.ok(seed > 0 && restore > seed && main > restore, 'restored after the instance tree, before main');
  assert.ok(w.includes('const rel = src || key;'), 'a save is seeded under its seed path, else its key');
});

function makeFakeIdb({ initial = new Map(), failRead = false } = {}) {
  const store = new Map(initial);
  let closed = false;
  let versionChanged = false;
  const db = {
    version: 1,
    objectStoreNames: { contains: (n) => n === 'files' },
    close() { closed = true; },
    onversionchange: null,
    triggerVersionChange() { versionChanged = true; if (this.onversionchange) this.onversionchange(); },
    transaction(_name, _mode) {
      if (closed) throw new Error('database is closed');
      const tx = { onerror: null, onabort: null, oncomplete: null };
      tx.objectStore = () => ({
        get(key) {
          const req = { result: store.get(key), onsuccess: null, onerror: null };
          queueMicrotask(() => { if (req.onsuccess) req.onsuccess(); });
          return req;
        },
        put(val, key) { store.set(key, val); },
        delete(key) { store.delete(key); },
        openCursor() {
          const req = { result: null, onsuccess: null, onerror: null, error: null };
          queueMicrotask(() => {
            if (failRead) {
              req.error = new Error('simulated IDB cursor abort');
              if (req.onerror) req.onerror();
              return;
            }
            const entries = [...store.entries()];
            let idx = 0;
            const step = () => {
              if (idx >= entries.length) { req.result = null; if (req.onsuccess) req.onsuccess(); return; }
              const [k, v] = entries[idx++];
              req.result = { key: k, value: v, continue: () => queueMicrotask(step) };
              if (req.onsuccess) req.onsuccess();
            };
            step();
          });
          return req;
        },
      });
      return tx;
    },
  };
  const indexedDB = {
    open() {
      const req = { result: db, onupgradeneeded: null, onsuccess: null, onerror: null };
      queueMicrotask(() => { if (req.onsuccess) req.onsuccess(); });
      return req;
    },
  };
  return { indexedDB, store, db, isClosed: () => closed, versionChanged: () => versionChanged };
}

function makeValidSave(tag) {
  const bytes = new Uint8Array(32);
  const head = `ISAACNGSAVE09R  ${tag}`;
  for (let i = 0; i < Math.min(head.length, bytes.length); i++) bytes[i] = head.charCodeAt(i);
  return bytes;
}

function runSaveSlice({ idb, lsMap, persistCalls, seedFn = () => 1 }) {
  const src = rd('scripts', 'recomp', 'web', 'boot_web.mjs');
  const start = src.indexOf('const persistOn = params.get(\'persist\') !== \'0\';');
  const end = src.indexOf('let preads = 0, preadBytes = 0;');
  const restoreStart = src.indexOf("await stageOk('restore saves'");
  const restoreEnd = src.indexOf("await stageOk('seed mods'");
  assert.ok(start > 0 && end > start && restoreStart > end && restoreEnd > restoreStart, 'save persistence slices located');
  const slice = src.slice(start, end);
  const restoreSlice = src.slice(restoreStart, restoreEnd);

  const logs = [];
  const seeded = [];
  const cfg = {};
  const heap = new Uint8Array(4096);
  const ctx = {
    params: new URLSearchParams(),
    cfg,
    window: {},
    indexedDB: idb.indexedDB,
    localStorage: {
      getItem: (k) => (lsMap.has(k) ? lsMap.get(k) : null),
      setItem: (k, v) => lsMap.set(k, String(v)),
      removeItem: (k) => lsMap.delete(k),
    },
    navigator: {
      storage: {
        persist: async () => { persistCalls.count += 1; return true; },
      },
    },
    btoa: (s) => Buffer.from(s, 'binary').toString('base64'),
    atob: (s) => Buffer.from(s, 'base64').toString('binary'),
    Uint8Array, ArrayBuffer, Map, Set, JSON, Date, Promise, Error, String, Math,
    m: { HEAPU8: heap },
    hooks: {},
    log: (s) => logs.push(String(s)),
    underMods: () => false,
    isImportMark: () => false,
    disableTarget: () => null,
    dropBody: () => {},
    seedFile: (rel, bytes) => { seeded.push({ rel, bytes: new Uint8Array(bytes) }); return seedFn(rel, bytes); },
    stageOk: async (_name, fn) => fn(),
  };
  const run = new Script(`(async () => {\n${slice}\nreturn {\n  runRestore: async () => { ${restoreSlice} },\n  persistBytes: (key, src, bytes) => { m.HEAPU8.set(bytes, 0); return cfg.isaacPersist(key, src, 0, bytes.length); },\n  unlinkKey: (key, src) => cfg.isaacUnlink(key, src),\n  guard: window.isaacSaveGuard,\n};\n})()`).runInNewContext(ctx);
  return run.then((api) => ({ ...api, logs, seeded }));
}

test('R36b #38: fail-closed restore, rolling __backup__ recovery, localStorage mirror recovery, and intentional delete', async () => {
  const KEY1 = 'c:/isaac/documents/my games/binding of isaac repentance+/persistentgamedata1.dat';
  const BAK1 = `__backup__:${KEY1}`;
  const v1 = makeValidSave('SAVE_V1_PROGRESS');
  const v2 = makeValidSave('SAVE_V2_PROGRESS');

  // 1. Failed readSaves() disables saveDb so a blank save CANNOT overwrite existing progress
  {
    const idb = makeFakeIdb({ initial: new Map([[KEY1, { src: '', bytes: v1 }]]), failRead: true });
    const lsMap = new Map();
    const persistCalls = { count: 0 };
    const env = await runSaveSlice({ idb, lsMap, persistCalls });
    await env.runRestore();
    assert.equal(env.guard.saveDbActive(), false, 'failed readSaves() closes and disables saveDb');
    assert.equal(idb.isClosed(), true, 'saveDb closed on failed restore');
    env.persistBytes(KEY1, '', makeValidSave('BLANK_NEW_FILE__'));
    await new Promise((r) => setTimeout(r, 10));
    assert.deepEqual(idb.store.get(KEY1).bytes, v1, 'existing save in IDB is untouched after failed restore');
  }

  // 2. Valid writes create rolling __backup__, mirror to localStorage, request storage.persist(), and refuse corrupt/truncated writes
  {
    const idb = makeFakeIdb();
    const lsMap = new Map();
    const persistCalls = { count: 0 };
    const env = await runSaveSlice({ idb, lsMap, persistCalls });
    await env.runRestore();
    assert.equal(env.guard.saveDbActive(), true);
    assert.equal(env.guard.persistentSaveSlot('c:/isaac/documents/my games/binding of isaac repentance+/save_backups/20261207.rep+persistentgamedata1.dat', ''), null,
      'Isaac save_backups/* files are not treated as primary slot 1');

    env.persistBytes(KEY1, '', v1);
    await new Promise((r) => setTimeout(r, 10));
    assert.deepEqual(idb.store.get(KEY1).bytes, v1);
    assert.ok(lsMap.has('isaac-save-bak-1'), 'mirrors valid slot 1 to localStorage');
    assert.equal(persistCalls.count, 1, 'requests navigator.storage.persist() on first persistent save');

    env.persistBytes(KEY1, '', v2);
    await new Promise((r) => setTimeout(r, 10));
    assert.deepEqual(idb.store.get(KEY1).bytes, v2, 'primary updated to v2');
    assert.deepEqual(idb.store.get(BAK1).bytes, v1, 'previous valid v1 atomically copied to rolling __backup__');

    // Corrupt / 0-byte writes refused
    env.persistBytes(KEY1, '', new Uint8Array(0));
    env.persistBytes(KEY1, '', new Uint8Array([1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16]));
    await new Promise((r) => setTimeout(r, 10));
    assert.deepEqual(idb.store.get(KEY1).bytes, v2, 'corrupt/truncated writes refused without touching primary');

    // 3. Corrupt primary auto-recovers from rolling __backup__ on next boot (and __backup__ is never seeded directly)
    idb.store.set(KEY1, { src: '', bytes: new Uint8Array(0) });
    const env2 = await runSaveSlice({ idb, lsMap: new Map(), persistCalls });
    await env2.runRestore();
    assert.equal(env2.seeded.length, 1, 'only primary key seeded (never __backup__:* key)');
    assert.equal(env2.seeded[0].rel, KEY1);
    assert.deepEqual(env2.seeded[0].bytes, v1, 'corrupt primary auto-recovered from rolling __backup__');
    assert.deepEqual(idb.store.get(KEY1).bytes, v1, 'primary healed in IDB');

    // 4. Full IDB wipe auto-recovers from localStorage mirror
    const wipedIdb = makeFakeIdb();
    const env3 = await runSaveSlice({ idb: wipedIdb, lsMap, persistCalls });
    await env3.runRestore();
    assert.equal(env3.seeded.length, 1);
    assert.deepEqual(env3.seeded[0].bytes, v2, 'full IDB wipe auto-recovered v2 from localStorage mirror');
    assert.deepEqual(wipedIdb.store.get(KEY1).bytes, v2, 'recovered save written back into IDB');

    // 5. Intentional unlink clears primary, __backup__, AND localStorage mirror
    env3.unlinkKey(KEY1, '');
    await new Promise((r) => setTimeout(r, 10));
    assert.equal(wipedIdb.store.has(KEY1), false);
    assert.equal(wipedIdb.store.has(BAK1), false);
    assert.equal(lsMap.has('isaac-save-bak-1'), false, 'intentional delete clears localStorage mirror');

    // onversionchange closes DB cleanly
    wipedIdb.db.triggerVersionChange();
    assert.equal(wipedIdb.isClosed(), true, 'onversionchange closes open IDB handle');
  }

  // 6. play.mjs filters __backup__:* keys, sets onversionchange, and clears localStorage mirrors on Reset
  const play = rd('scripts', 'recomp', 'web', 'play.mjs');
  assert.ok(play.includes('db.onversionchange = () => { try { db.close(); } catch { /* gone */ } };'), 'play.mjs sets onversionchange on openStore');
  assert.ok(play.includes("!key.startsWith('__backup__:')"), 'play.mjs hides internal __backup__:* keys from UI/exports');
  assert.ok(play.includes('localStorage.removeItem(`isaac-save-bak-${slot}`)'), 'play.mjs Reset clears localStorage save mirrors');
});

test('issue #49: play.mjs slotPattern, renumber, and ZIP import handle Repentance+ (rep+) and Repentance (rep_) saves', async () => {
  const { saveFileKind } = await import('../scripts/recomp/web/menu_overlay.mjs');
  const play = rd('scripts', 'recomp', 'web', 'play.mjs');
  const start = play.indexOf("const SAVE_SLOT_DIR = 'c:/isaac/documents/my games/binding of isaac repentance+/';");
  const end = play.indexOf('async function exportSlot(slot)');
  assert.ok(start > 0 && end > start, 'save slot import helpers located in play.mjs');
  const slice = play.slice(start, end);
  const entryName = (key, src) => (src || key.replace(/^c:\/isaac\//i, '')).replace(/^\/+/, '');
  const helpers = new Script(`(() => {\n${slice}\nreturn { slotPattern, renumber, planSlotZipImport, SAVE_SLOT_DIR };\n})()`).runInNewContext({
    saveFileKind, entryName, TextDecoder, JSON, Map, RegExp, String, Number,
  });

  // 1. slotPattern matches plain, rep_, and rep+ saves for the slot (and ignores save_backups dated files)
  assert.equal(helpers.slotPattern(0).test('documents/my games/binding of isaac repentance+/persistentgamedata1.dat'), true);
  assert.equal(helpers.slotPattern(0).test('rep_persistentgamedata1.dat'), true);
  assert.equal(helpers.slotPattern(0).test('rep+persistentgamedata1.dat'), true);
  assert.equal(helpers.slotPattern(1).test('250900/remote/rep+persistentgamedata2.dat'), true);
  assert.equal(helpers.slotPattern(2).test('rep+gamestate3.dat'), true);
  assert.equal(helpers.slotPattern(0).test('save_backups/20261207.rep+persistentgamedata1.dat'), false);
  assert.equal(helpers.slotPattern(0).test('rep+persistentgamedata2.dat'), false);

  // 2. renumber strips rep+/rep_ prefix and moves to the target slot cleanly
  assert.equal(
    helpers.renumber('c:/isaac/documents/my games/binding of isaac repentance+/persistentgamedata1.dat', 1),
    'c:/isaac/documents/my games/binding of isaac repentance+/persistentgamedata2.dat',
  );
  assert.equal(
    helpers.renumber('c:/isaac/documents/my games/binding of isaac repentance+/rep+persistentgamedata1.dat', 2),
    'c:/isaac/documents/my games/binding of isaac repentance+/persistentgamedata3.dat',
  );
  assert.equal(helpers.renumber('rep_gamestate3.dat', 0), 'gamestate1.dat');

  // 3. External Dead God ZIP (no isaac-saves.json) with rep+persistentgamedata1.dat, rep_persistentgamedata1.dat,
  //    a dated save_backups entry, and junk: selects rep+ and writes to native Repentance+ slot path!
  const dgRepPlus = makeValidSave('DEADGOD_REP_PLUS');
  const dgRep = makeValidSave('DEADGOD_REP_OLD_');
  const dgBackup = makeValidSave('DEADGOD_BACKUP__');
  const gsBytes = new TextEncoder().encode('ISAACNG_GSR_RUN_STATE_DUMMY');
  const planned = helpers.planSlotZipImport([
    { name: 'save_backups/20261207.rep+persistentgamedata1.dat', bytes: dgBackup },
    { name: 'DeadGod\\rep_persistentgamedata1.dat', bytes: dgRep },
    { name: 'DeadGod/rep+persistentgamedata1.dat', bytes: dgRepPlus },
    { name: '__MACOSX/._rep+persistentgamedata1.dat', bytes: new Uint8Array([0, 5, 22, 7]) },
    { name: 'DeadGod/rep+gamestate1.dat', bytes: gsBytes },
  ], 1, []);
  assert.equal(planned.length, 2, 'imports both persistentgamedata and gamestate into slot 2');
  const pSave = planned.find((it) => it.key.endsWith('persistentgamedata2.dat'));
  const gSave = planned.find((it) => it.key.endsWith('gamestate2.dat'));
  assert.equal(pSave.key, `${helpers.SAVE_SLOT_DIR}persistentgamedata2.dat`);
  assert.deepEqual(pSave.bytes, dgRepPlus, 'prefers rep+ over rep_ and ignores save_backups/junk');
  assert.equal(gSave.key, `${helpers.SAVE_SLOT_DIR}gamestate2.dat`);
  assert.deepEqual(gSave.bytes, gsBytes);

  // 4. External ZIP containing only rep_persistentgamedata1.dat imports cleanly into slot 1
  const plannedRep = helpers.planSlotZipImport([
    { name: 'rep_persistentgamedata3.dat', bytes: dgRep },
  ], 0, []);
  assert.equal(plannedRep.length, 1);
  assert.equal(plannedRep[0].key, `${helpers.SAVE_SLOT_DIR}persistentgamedata1.dat`);
  assert.deepEqual(plannedRep[0].bytes, dgRep);

  // 5. Exported ZIP with isaac-saves.json preserves existing export/import contract and normalizes rep+
  const meta = {
    format: 'isaac-recomp-saves/1',
    slot: 1,
    files: [{
      key: `${helpers.SAVE_SLOT_DIR}rep+persistentgamedata1.dat`,
      src: 'documents/my games/binding of isaac repentance+/rep+persistentgamedata1.dat',
      name: 'documents/my games/binding of isaac repentance+/rep+persistentgamedata1.dat',
    }],
  };
  const plannedMeta = helpers.planSlotZipImport([
    { name: 'isaac-saves.json', bytes: new TextEncoder().encode(JSON.stringify(meta)) },
    { name: 'documents/my games/binding of isaac repentance+/rep+persistentgamedata1.dat', bytes: dgRepPlus },
  ], 2, []);
  assert.equal(plannedMeta.length, 1);
  assert.equal(plannedMeta[0].key, `${helpers.SAVE_SLOT_DIR}persistentgamedata3.dat`);
  assert.equal(plannedMeta[0].src, 'documents/my games/binding of isaac repentance+/persistentgamedata3.dat');

  // 6. ?saves=1 dialog change handler ignores #import-file events owned by EDIT FILE > IMPORT FILE
  assert.ok(play.includes('if (!savesDialog.open) return;'), 'saves dialog listener skips EDIT FILE import events');
});
