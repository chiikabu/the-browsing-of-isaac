// Window recipes: recipe.py writes them, recipe.js (the page and its reader Worker)
// rebuilds the version-0 archive bytes. A synthetic archive (no game data) is cut into
// awkward pieces -- mid-dword, mid-frame, mid-entry -- and every piece must come back
// byte for byte through the page's own decoder.
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync, mkdtempSync, rmSync } from 'node:fs';
import { spawnSync } from 'node:child_process';
import { join, dirname } from 'node:path';
import { tmpdir } from 'node:os';
import { fileURLToPath } from 'node:url';
import { createHash } from 'node:crypto';

const root = join(dirname(fileURLToPath(import.meta.url)), '..');
const tool = join(root, 'scripts', 'recomp', 'assets', 'recipe.py');
const decode = new Function(readFileSync(join(root, 'scripts', 'recomp', 'web', 'recipe.js'), 'utf8') + '\nreturn isaacRecipeDecode;')();

const PYTHONS = [
  join(process.env.LOCALAPPDATA ?? '', 'hermes', 'hermes-agent', 'venv', 'Scripts', 'python.exe'),
  'python3',
  'python',
];
function findPython() {
  for (const p of PYTHONS) {
    if (!p) continue;
    const r = spawnSync(p, ['-c', 'import numpy, json'], { stdio: 'pipe' });
    if (r.status === 0) return p;
  }
  return null;
}
const python = findPython();

let fixture = null;
function getFixture() {
  if (fixture) return fixture;
  const dir = mkdtempSync(join(tmpdir(), 'recipe-'));
  const r = spawnSync(python, [tool, 'fixture', dir], { cwd: root, encoding: 'utf8', stdio: 'pipe', timeout: 300000 });
  assert.equal(r.status, 0, `recipe.py fixture failed:\n${r.stdout}\n${r.stderr}`);
  const meta = JSON.parse(readFileSync(join(dir, 'pieces.json'), 'utf8'));
  fixture = { dir, archive: new Uint8Array(readFileSync(join(dir, meta.archive))), pieces: meta.pieces, modes: meta.stereoModes, shifted: meta.shifted };
  return fixture;
}
process.on('exit', () => { if (fixture) rmSync(fixture.dir, { recursive: true, force: true }); });

// segments and parts of one recipe, read the way recipe.js reads them
function inspect(r) {
  const dv = new DataView(r.buffer, r.byteOffset, r.byteLength);
  let p = 3 + 4;
  const nseg = dv.getUint16(p, true); p += 2;
  const seen = { raw: 0, v0: 0, lit: 0, pcm: 0, channels: new Set() };
  for (let s = 0; s < nseg; s++) {
    const kind = r[p++];
    if (kind === 0) { seen.raw++; p += 4 + dv.getUint32(p, true); continue; }
    seen.v0++;
    p += 4 + 4 + 1;
    const nparts = dv.getUint16(p, true); p += 2;
    for (let i = 0; i < nparts; i++) {
      const pk = r[p++];
      if (pk === 0) { seen.lit++; p += 4 + dv.getUint32(p, true); continue; }
      seen.pcm++; seen.channels.add(r[p]);
      if (pk === 2) seen.aligned = (seen.aligned || 0) + 1;
      p += 1 + 4 + 4 + 4;
      const coded = dv.getUint32(p, true);
      p += 4 + (pk === 2 ? 4 : 0) + coded;
      if (pk === 1) seen.whole = (seen.whole || 0) + 1;
    }
  }
  return seen;
}

test('every piece of a version-0 archive comes back exactly through the page decoder', { skip: !python && 'needs python with numpy' }, () => {
  const { dir, archive, pieces } = getFixture();
  assert.ok(pieces.length > 20, `${pieces.length} pieces`);
  for (const pc of pieces) {
    const r = new Uint8Array(readFileSync(join(dir, pc.file)));
    const out = decode(r);
    const want = new Uint8Array(pc.hi - pc.lo + pc.tail);
    want.set(archive.subarray(pc.lo, pc.hi));
    assert.equal(out.length, want.length, `${pc.file} length`);
    assert.ok(out.every((v, i) => v === want[i]), `${pc.file} [${pc.lo}, ${pc.hi}) differs`);
  }
});

test('the fixture really codes PCM, mono and stereo, beside plain bytes', { skip: !python && 'needs python with numpy' }, () => {
  const { dir, pieces } = getFixture();
  const all = { raw: 0, v0: 0, lit: 0, pcm: 0, channels: new Set() };
  for (const pc of pieces) {
    const s = inspect(new Uint8Array(readFileSync(join(dir, pc.file))));
    for (const k of ['raw', 'v0', 'lit', 'pcm']) all[k] += s[k];
    s.channels.forEach((c) => all.channels.add(c));
  }
  assert.ok(all.pcm >= 6, `${all.pcm} coded PCM parts`);
  assert.ok(all.channels.has(1) && all.channels.has(2), 'both mono and stereo PCM are coded');
  assert.ok(all.lit > 0 && all.v0 > 0 && all.raw > 0, JSON.stringify({ ...all, channels: [...all.channels] }));
  const { modes } = getFixture();
  assert.ok(modes.every((n) => n > 0), `every stereo mode is coded at least once (left/right, left/side, right/side): ${modes}`);
  const { shifted } = getFixture();
  assert.ok(shifted >= 4, `blocks coded with wasted bits (predictor 5): ${shifted}`);
  const aligned = pieces.reduce((n, pc) => n + (inspect(new Uint8Array(readFileSync(join(dir, pc.file)))).aligned || 0), 0);
  assert.ok(aligned >= 3, `PCM parts with their own block grid (part 2): ${aligned}`);
  const whole = pieces.reduce((n, pc) => n + (inspect(new Uint8Array(readFileSync(join(dir, pc.file)))).whole || 0), 0);
  assert.ok(whole >= 1, `PCM parts in 4096-frame blocks from their first frame (part 1): ${whole}`);
});

test('a damaged recipe never rebuilds the archive bytes silently', { skip: !python && 'needs python with numpy' }, () => {
  const { dir, archive, pieces } = getFixture();
  let checked = 0;
  for (const pc of pieces) {
    const r = new Uint8Array(readFileSync(join(dir, pc.file)));
    if (inspect(r).pcm === 0) continue;
    const bad = r.slice();
    bad[bad.length - 7] ^= 0x5a;                 // inside the last coded PCM bytes
    let out = null;
    try { out = decode(bad); } catch { out = null; }
    const want = archive.subarray(pc.lo, pc.hi);
    const same = out && out.length >= want.length && want.every((v, i) => v === out[i]);
    assert.ok(!same, `${pc.file}: a flipped coded byte still gave the original bytes`);
    checked++;
  }
  assert.ok(checked >= 3, `${checked} PCM pieces damaged`);
});

test('the page and its reader Worker both decode recipe windows (flag 2)', () => {
  const portable = readFileSync(join(root, 'scripts', 'recomp', 'assets', 'portable.py'), 'utf8');
  const hasChunked = portable.includes("'<script>' + recipe_js + '\\n' + provider_js + '</script>'")
    && portable.includes('recipe_js, provider_js, loader_js = RECIPE_JS, PROVIDER_JS, MODULE_LOADER_JS');
  const hasInline = portable.includes("'<script>' + RECIPE_JS + PROVIDER_JS + '</script>'");
  assert.ok(hasChunked && hasInline, 'both page builders define the decoder ahead of the provider');
  assert.ok(portable.includes("if (z === '2') return isaacRecipeDecode(await inflate(stored));"), 'the main-thread window path rebuilds a recipe');
  assert.ok(portable.includes("+ '!' + (+S[p.s].wz.charAt(w.k) || 0) + '*'"), 'the Worker URL carries the flag as 0, 1 or 2');
  const boot = readFileSync(join(root, 'scripts', 'recomp', 'web', 'boot_web.mjs'), 'utf8');
  assert.ok(boot.includes('return Promise.resolve(packed === 2 ? isaacRecipeDecode(out) : out).then('), 'the Worker (or its decode helper, round 96) rebuilds a recipe window after inflating it, synchronous or not (round 96d)');
  assert.ok(boot.includes("String(window.isaacRecipeDecode)") && boot.includes('new Blob([READER_WORKER + recipeSrc]'), 'the decoder source goes to the Worker');
});

// The packer's rule for a recipe is gzip's: at least 1.6% off the window, or the window
// ships as it is (a window of Ogg or PNG entries gains nothing and would only cost a decode).
const PACKER = [
  'import gzip, json, os, random, sys, tempfile',
  'sys.path.insert(0, os.path.join(sys.argv[1], "scripts", "recomp", "assets"))',
  'import portable',
  'random.seed(7)',
  'noise = bytes(random.getrandbits(8) for _ in range(65536))',
  'recipes = {0: bytes(65536), 1: noise, 2: None}',
  'with tempfile.TemporaryDirectory() as d:',
  '    p = portable.WindowPacker(3, b"", d, "b", lambda b: gzip.compress(b, 9, mtime=0), recipe_for=recipes.get)',
  '    for i, w in enumerate([noise, noise, bytes(65536)]):',
  '        p.add(i, w)',
  '    p.flush()',
  '    print(json.dumps({"flags": p.flags, "lens": p.lens}))',
].join('\n');
test('a recipe ships only where it shrinks the window, else the window as it is', { skip: !python && 'needs python with numpy' }, () => {
  const r = spawnSync(python, ['-c', PACKER, root], { cwd: root, encoding: 'utf8', stdio: 'pipe', timeout: 120000 });
  assert.equal(r.status, 0, r.stderr);
  const { flags, lens } = JSON.parse(r.stdout.trim());
  assert.deepEqual(flags, ['2', '0', '1'], 'shrinking recipe -> 2; incompressible recipe of noise -> the raw window; no recipe -> gzip');
  assert.equal(lens[1], 65536);
  assert.ok(lens[0] < 1000 && lens[2] < 1000);
});

// Near-lossless sound (lossy.py): low bits under a sound's own noise floor are rounded
// away in place; nothing else in the archive moves, and silence keeps every bit.
test('lossy.py trims only sound under its own floor and leaves the archive otherwise intact', { skip: !python && 'needs python with numpy' }, () => {
  const r = spawnSync(python, [join(root, 'scripts', 'recomp', 'assets', 'lossy.py'), 'selftest'], { cwd: root, encoding: 'utf8', stdio: 'pipe', timeout: 300000 });
  assert.equal(r.status, 0, r.stderr);
  const o = JSON.parse(r.stdout.trim());
  assert.ok(o.checksums, 'every rewritten entry carries its new mount checksum');
  assert.ok(o.otherUnchanged, 'an entry that is not 16-bit PCM is byte for byte the same');
  for (const n of ['sfx/tone.wav', 'sfx/gap.wav', 'sfx/stereo.wav']) {
    assert.ok(o[n].headerSame, `${n}: the WAV header is untouched`);
    assert.ok(o[n].changed > 0, `${n}: a loud sound over a noise floor loses low bits`);
    assert.ok(o[n].snrDb > 70, `${n}: and stays at ${o[n].snrDb} dB SNR`);
  }
  assert.ok(o['sfx/gap.wav'].silenceUntouched, 'digital silence keeps every bit');
  assert.ok(o.stats.bitsPerSample > 0.3 && o.stats.bitsPerSample < 4, JSON.stringify(o.stats));
});

// Round 96d: sound as Vorbis (recipe version 2, part 3). The browser decodes it
// (WebCodecs), so a version 2 recipe answers with a Promise; node has no AudioDecoder,
// so the test decodes each stream into the very samples it was coded from (vorbis.json,
// by the sha1 of its packets) and the pieces must then come back byte for byte. That
// pins everything but the codec itself: the head table, the packets' framing, the
// context dropped before a share and the cut after it, the 16-bit rounding, and the
// entries' permute and XOR done only once every share has its samples.
const hasFfmpeg = spawnSync('ffmpeg', ['-version'], { stdio: 'pipe' }).status === 0;
let vfix = null;
function getVorbisFixture() {
  if (vfix) return vfix;
  const dir = mkdtempSync(join(tmpdir(), 'recipe-vorbis-'));
  const r = spawnSync(python, [tool, 'vorbis-fixture', dir], { cwd: root, encoding: 'utf8', stdio: 'pipe', timeout: 600000 });
  assert.equal(r.status, 0, `recipe.py vorbis-fixture failed:\n${r.stdout}\n${r.stderr}`);
  const meta = JSON.parse(readFileSync(join(dir, 'vorbis.json'), 'utf8'));
  vfix = { dir, archive: new Uint8Array(readFileSync(join(dir, 'fixture.a'))), pieces: meta.pieces, planes: meta.planes };
  return vfix;
}
process.on('exit', () => { if (vfix) rmSync(vfix.dir, { recursive: true, force: true }); });
function oracle(planes, calls) {
  return (head, packets) => {
    const h = createHash('sha1');
    for (const p of packets) h.update(p);
    const got = planes[h.digest('hex')];
    assert.ok(got, 'a stream the fixture coded');
    calls.push({ ch: head.ch, rate: head.rate, desc: head.desc.length });
    return got.map((b) => { const u = Buffer.from(b, 'base64'); return new Float32Array(u.buffer, u.byteOffset, u.length / 4); });
  };
}
const vskip = (!python || !hasFfmpeg) && 'needs python with numpy and ffmpeg';

test('version 2: every piece comes back exactly when each Vorbis stream decodes to its own samples', { skip: vskip }, async () => {
  const { dir, archive, pieces, planes } = getVorbisFixture();
  const calls = [];
  let v2 = 0;
  for (const pc of pieces) {
    const r = new Uint8Array(readFileSync(join(dir, pc.file)));
    let out = decode(r, oracle(planes, calls));
    if (pc.version === 2) { v2++; assert.ok(out instanceof Promise, `${pc.file}: a version 2 recipe answers with a Promise`); out = await out; }
    else assert.ok(out instanceof Uint8Array, `${pc.file}: a version 1 recipe still answers at once`);
    const want = new Uint8Array(pc.hi - pc.lo + pc.tail);
    want.set(archive.subarray(pc.lo, pc.hi));
    assert.equal(out.length, want.length, `${pc.file} length`);
    assert.ok(out.every((v, i) => v === want[i]), `${pc.file} [${pc.lo}, ${pc.hi}) differs`);
  }
  assert.ok(v2 >= 40, `${v2} version 2 pieces`);
  assert.ok(calls.some((c) => c.ch === 1) && calls.some((c) => c.ch === 2), 'mono and stereo Vorbis');
  assert.ok(new Set(calls.map((c) => c.rate)).size >= 3, 'several rates, each with its head');
  assert.ok(calls.every((c) => c.desc > 3000), 'the head carries the setup header');
});

test('version 2: a stream one frame short, other samples, or a cut recipe never rebuilds the archive silently', { skip: vskip }, async () => {
  const { dir, archive, pieces, planes } = getVorbisFixture();
  const pc = pieces.find((p) => p.version === 2);
  const r = new Uint8Array(readFileSync(join(dir, pc.file)));
  const good = oracle(planes, []);
  // every share is coded with 2048 frames after it (recipe.py VORBIS_CONTEXT), so 2049
  // fewer is one frame short of the share: rejected with the count, never padded
  const short = (head, packets) => good(head, packets).map((x) => x.subarray(0, x.length - 2049));
  await assert.rejects(Promise.resolve(decode(r, short)), (e) => {
    const m = /Vorbis gave (\d+) frames, the share needs (\d+)/.exec(e.message);
    return m && Number(m[2]) - Number(m[1]) === 1;
  });
  // the samples a little off: the bytes are not the archive's (the decode is used, not skipped)
  const off = (head, packets) => good(head, packets).map((x) => x.map((v) => v + 0.001));
  const out = await decode(r, off);
  const want = archive.subarray(pc.lo, pc.hi);
  assert.ok(!want.every((v, i) => v === out[i]), 'other samples, other bytes');
  // a decoder's overshoot saturates: 2.0 and 0.99999 both make 32767, so the same bytes
  const level = (v) => (head, packets) => good(head, packets).map((x) => new Float32Array(x.length).fill(v));
  const loud = await decode(r, level(2)), full = await decode(r, level(0.99999));
  assert.ok(loud.every((v, i) => v === full[i]), 'an overshooting sample is clamped to 16 bits');
  const quiet = await decode(r, level(-2)), floor = await decode(r, level(-1));
  assert.ok(quiet.every((v, i) => v === floor[i]), 'and so is an undershooting one');
  // a packet length that runs past its part
  const bad = r.slice();
  const at = bad.indexOf(3, 12);
  assert.ok(at > 0);
  let threw = false;
  try { const x = decode(bad.subarray(0, bad.length - 1), good); if (x instanceof Promise) await x; } catch { threw = true; }
  assert.ok(threw, 'a truncated version 2 recipe throws or rejects');
});
﻿
function vorbisParts(n) {
  const bytes = [82, 87, 2];
  const word = (x) => bytes.push(x & 255, (x >>> 8) & 255, 0, 0);
  word(n * 4); bytes.push(1, 0, 1, 1); word(44100); word(1); bytes.push(0);
  bytes.push(1); word(n * 4); word(0); bytes.push(0, n, 0);
  for (let i = 0; i < n; i++) {
    bytes.push(3, 1); word(2); word(0); word(4); word(0); bytes.push(0);
    word(1); word(2); bytes.push(1, i);
  }
  return Uint8Array.from(bytes);
}

function codecHarness(failure) {
  const counts = { active: 0, peak: 0, closed: 0, released: 0 };
  const fail = (where) => { if (failure === where) throw new Error(where); };
  class Decoder {
    constructor(callbacks) {
      fail('constructor');
      counts.peak = Math.max(counts.peak, ++counts.active);
      this.callbacks = callbacks;
    }
    configure() { fail('configure'); }
    decode() {
      fail('decode');
      this.callbacks.output({
        numberOfFrames: 2,
        copyTo(view) { fail('copy'); view.set([0.25, -0.5]); },
        close() { counts.released++; fail('release'); },
      });
    }
    flush() {
      fail('flush');
      if (failure === 'callback') {
        queueMicrotask(() => this.callbacks.error(new Error('callback')));
        return Promise.reject(new Error('second error'));
      }
      if (failure === 'reject') return Promise.reject(new Error('reject'));
      return new Promise(setImmediate);
    }
    close() { counts.active--; counts.closed++; }
  }
  // Round-trip the exact self-contained source used by helper Workers.
  const run = new Function('AudioDecoder', 'EncodedAudioChunk', 'return ' + String(decode))(Decoder, class {});
  return { run, counts };
}

test('R44 AudioData and AudioDecoder ownership survives synchronous and asynchronous failures', async () => {
  for (const where of ['constructor', 'configure', 'decode', 'copy', 'release', 'flush', 'reject', 'callback']) {
    const { run, counts } = codecHarness(where);
    await assert.rejects(run(vorbisParts(1)), new RegExp(where));
    assert.equal(counts.active, 0, where);
    assert.equal(counts.closed, where === 'constructor' ? 0 : 1, where);
    assert.equal(counts.released, ['constructor', 'configure', 'decode'].includes(where) ? 0 : 1, where);
  }
});

test('R44 simultaneous recipe windows share decoder capacity and keep PCM byte order', async () => {
  const { run, counts } = codecHarness();
  const results = await Promise.all([run(vorbisParts(7)), run(vorbisParts(11)), run(vorbisParts(2))]);
  assert.ok(counts.peak >= 2 && counts.peak <= 4);
  assert.deepEqual(counts, { active: 0, peak: 3, closed: 20, released: 20 });
  for (const result of results) for (let i = 0; i < result.length; i += 4) {
    assert.deepEqual([...result.subarray(i, i + 4)], [0, 32, 0, 192]);
  }
});
