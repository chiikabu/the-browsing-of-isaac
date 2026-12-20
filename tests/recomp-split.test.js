// Round 43: split_giants.py turns a giant lifted function into trampolined parts.
// The fixture is a small goto-shaped function with a re-entry guard inside its
// declarations (as patch_reentry leaves it), an entry-first goto, 64-bit
// temporaries after the guard, and jumps in both directions across the cut.
import test from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, writeFileSync, readFileSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';
import { execFileSync, spawnSync } from 'node:child_process';

const root = join(dirname(fileURLToPath(import.meta.url)), '..');
const script = join(root, 'scripts', 'recomp', 'lift', 'split_giants.py');

const fixture = [
  'void sub_00400100(CpuState *restrict s) {',
  '  uint32_t EAX = s->EAX;',
  '  uint32_t ESP = s->ESP;',
  '  uint8_t ZF = s->ZF;',
  '  uint32_t u100_4 = 0;',
  '  if (g_reentry_eip != 0u) {',
  '    uint32_t _rva = g_reentry_eip;',
  '    g_reentry_eip = 0u;',
  '    EAX = s->EAX;',
  '    switch (_rva) {',
  '    case 0x00400130u: goto L_00400130;',
  '    default: break;',
  '    }',
  '  }',
  '  uint64_t u200_8 = 0;',
  '  (void)0;',
  '  goto L_00400100;   /* the entry block is not the lowest address */',
  'L_00400080: ;',
  '  u100_4 = EAX + 1u;',
  '  if (ZF) goto L_00400130;',
  '  goto L_00400100;',
  'L_00400100: ;',
  '  EAX = u100_4;',
  '  RECOMP_VA(0x00400104u);',
  '  goto L_00400080;',
  'L_00400130: ;',
  '  u200_8 = (uint64_t)EAX;',
  '  s->EAX = EAX; s->ESP = ESP;',
  '  return;',
  '}',
  'void sub_00400200(CpuState *restrict s) {',
  '  uint32_t EAX = s->EAX;',
  '  (void)0;',
  '  return;',
  '}',
].join('\r\n') + '\r\n';

function run(dir, args) {
  return execFileSync('python', [script, '--dir', dir, ...args], { encoding: 'utf8' });
}

test('a giant becomes parts and a trampoline; gotos across the cut spill, set the target and return; the small function is untouched', () => {
  const dir = mkdtempSync(join(tmpdir(), 'isaac-split-'));
  writeFileSync(join(dir, 'lifted_000.c'), fixture);
  const report = run(dir, ['--min', '20', '--part', '8']);
  assert.match(report, /split : sub_00400100 in lifted_000\.c -> 2 parts/);
  const out = readFileSync(join(dir, 'lifted_000.c'), 'utf8');
  assert.ok(out.includes('static uint32_t sub_00400100__pend, sub_00400100__next;'), 'the per-function pending/next pair');
  assert.ok(out.includes('static void __attribute__((noinline)) sub_00400100__p0(CpuState *restrict s, uint32_t nb) {'), 'part 0, never inlined back');
  assert.ok(out.includes('static void __attribute__((noinline)) sub_00400100__p1(CpuState *restrict s, uint32_t nb) {'), 'part 1');
  // part 0 holds L_00400080 and L_00400100; part 1 holds L_00400130
  const p0 = out.slice(out.indexOf('sub_00400100__p0('), out.indexOf('sub_00400100__p1('));
  const p1 = out.slice(out.indexOf('sub_00400100__p1('), out.indexOf('void sub_00400100(CpuState'));
  assert.ok(p0.includes('  case 0x00400080u: goto L_00400080;') && p0.includes('  case 0x00400100u: goto L_00400100;'), 'part 0 enters through its own labels');
  assert.ok(p1.includes('  case 0x00400130u: goto L_00400130;'), 'part 1 enters through its label');
  assert.ok(p0.includes('  if (ZF) { s->EAX = EAX; s->ESP = ESP; s->ZF = ZF; sub_00400100__part = 1u; sub_00400100__next = 0x00400130u; sub_00400100__pend = 1u; return; }'),
    'a conditional goto across the cut spills every root, sets the target, flags pending and returns');
  assert.ok(p0.includes('  goto L_00400100;') && p0.includes('  goto L_00400080;'), 'gotos inside a part stay gotos');
  assert.ok(p0.includes('  uint32_t u100_4 = 0;') && !p0.includes('uint64_t u200_8'), 'a part declares only the temporaries it uses');
  assert.ok(p1.includes('  uint64_t u200_8 = 0;') && !p1.includes('u100_4 = 0'), 'the 64-bit temporary after the guard reaches the part that uses it');
  assert.ok(!out.includes('if (g_reentry_eip != 0u) {\r\n    uint32_t _rva'), 'the re-entry guard is gone');
  assert.ok(!out.includes('the entry block is not the lowest address'), 'the entry-first goto is gone');
  const tr = out.slice(out.indexOf('void sub_00400100(CpuState'), out.indexOf('void sub_00400200('));
  assert.ok(tr.includes('/* LIFT-SPLIT v4 sub_00400100: 2 parts'), 'the trampoline is marked with the version');
  assert.ok(p0.includes('  { s->EAX = EAX; s->ESP = ESP; s->ZF = ZF; sub_00400100__part = 1u; sub_00400100__next = 0x00400130u; sub_00400100__pend = 1u; return; }   /* fall-through across the cut */'),
    'a part ends with a jump to the next part: a block that falls through into the next one must not fall off the part');
  assert.ok(!p1.includes('fall-through across the cut'), 'the last part has no tail');
  assert.match(tr, /uint32_t part_id = 0u, nb = 0x00400100u;/);
  assert.match(tr, /switch \(part_id\)/);
  assert.doesNotMatch(tr, /case 0x|switch \(nb\)/);
  assert.match(tr, /case 0u: sub_00400100__p0\(s, nb\); break;/);
  assert.match(tr, /case 1u: sub_00400100__p1\(s, nb\); break;/);
  assert.match(out, /__attribute__\(\(noinline, cold\)\) sub_00400100__resolve_part\(uint32_t va\)/);
  assert.ok(tr.includes('    if (!sub_00400100__pend) return;') && tr.includes('    nb = sub_00400100__next;'), 'a real return ends it; a cross-part jump loops');
  assert.ok(out.includes('void sub_00400200(CpuState *restrict s) {\r\n  uint32_t EAX = s->EAX;\r\n  (void)0;\r\n  return;\r\n}'), 'the small function is byte-identical');
  // idempotent: a second run changes nothing
  const again = run(dir, ['--min', '20', '--part', '8']);
  assert.match(again, /split : 0 file\(s\) changed/);
  assert.equal(readFileSync(join(dir, 'lifted_000.c'), 'utf8'), out);
});

test('--check reports and writes nothing; a function that fits one part is left whole', () => {
  const dir = mkdtempSync(join(tmpdir(), 'isaac-split-'));
  writeFileSync(join(dir, 'lifted_000.c'), fixture);
  const report = run(dir, ['--check', '--min', '20', '--part', '8']);
  assert.match(report, /would change/);
  assert.equal(readFileSync(join(dir, 'lifted_000.c'), 'utf8'), fixture);
  const whole = run(dir, ['--min', '20', '--part', '100']);
  assert.match(whole, /left whole \(fits one part\)/);
  assert.equal(readFileSync(join(dir, 'lifted_000.c'), 'utf8'), fixture);
});

test('an earlier version of a split is unsplit and redone; the current version is left alone', () => {
  const dir = mkdtempSync(join(tmpdir(), 'isaac-split-'));
  writeFileSync(join(dir, 'lifted_000.c'), fixture);
  run(dir, ['--min', '20', '--part', '8']);
  const current = readFileSync(join(dir, 'lifted_000.c'), 'utf8');
  // forge an older version: drop the tails and the noinline, change the marker
  const v1 = current.replace(/  \{ [^\n]*fall-through across the cut \*\/\r\n/g, '').replace(/__attribute__\(\(noinline\)\) /g, '').replace('LIFT-SPLIT v4 ', 'LIFT-SPLIT ');
  assert.notEqual(v1, current);
  writeFileSync(join(dir, 'lifted_000.c'), v1);
  const report = run(dir, ['--min', '20', '--part', '8']);
  assert.match(report, /split : sub_00400100 in lifted_000\.c -> 2 parts/);
  assert.equal(readFileSync(join(dir, 'lifted_000.c'), 'utf8'), current, 'the redo reproduces the current split exactly');
  const again = run(dir, ['--min', '20', '--part', '8']);
  assert.match(again, /split : 0 file\(s\) changed/);
});

// A v3 split subsequently wrapped by lift_patches. The old part 1 contains
// the entry. Part 0 lies below it and a loop visits both in both directions.
const legacyJump = (va) => `{ s->EAX = EAX; s->FS_OFFSET = FS_OFFSET; s->EIP = EIP; sub_00400100__next = 0x${va}u; sub_00400100__pend = 1u; return; }`;
const legacyPart = (id, labels, body) => `static void __attribute__((noinline)) sub_00400100__p${id}(CpuState *restrict s, uint32_t nb) {
  uint32_t EAX = s->EAX;
  uint32_t FS_OFFSET = s->FS_OFFSET;
  uint32_t EIP = s->EIP;
  switch (nb) {
${labels.map(va => `  case 0x${va}u: goto L_${va};`).join('\n')}
  default: recomp_unreachable(s, nb); return;
  }
${body}
}`;
const legacy = `#include <stdint.h>
typedef struct { uint32_t EAX, FS_OFFSET, EIP, limit, wrapped, stop; } CpuState;
uint32_t g_reentry_eip, recomp_jmp_pending, resolves, rgon_go;
void recomp_unreachable(CpuState *s, uint32_t va) { s->stop = va; }
extern uint32_t g_reentry_eip;
static uint32_t sub_00400100__pend, sub_00400100__next;
${legacyPart(0, ['00400080'], `L_00400080: ;
  EAX += 10u;
  if (rgon_go == 0x400150u) ${legacyJump('00400150')}
  ${legacyJump('00400100')}
  ${legacyJump('00400100')}   /* fall-through across the cut */`)}
${legacyPart(1, ['00400100'], `L_00400100: ;
  ++EAX;
  FS_OFFSET ^= 3u;
  ++EIP;
  if (EAX < s->limit) ${legacyJump('00400080')}
  ${legacyJump('00400130')}   /* fall-through across the cut */`)}
${legacyPart(2, ['00400130', '00400150'], `L_00400130: ;
  s->EAX = EAX; s->stop = 130u;
  return;
L_00400150: ;
  s->EAX = EAX; s->stop = 150u;
  recomp_jmp_pending = 1u;
  return;`)}
void sub_00400100__lifted(CpuState *restrict s) {   /* LIFT-SPLIT v3 sub_00400100: 3 parts, 18 lines */
  uint32_t nb = 0x00400100u;
  if (g_reentry_eip != 0u) { nb = g_reentry_eip; g_reentry_eip = 0u; }
  for (;;) {
    sub_00400100__pend = 0u;
    switch (nb) {
    case 0x00400080u: sub_00400100__p0(s, nb); break;
    case 0x00400100u: sub_00400100__p1(s, nb); break;
    case 0x00400130u: case 0x00400150u: sub_00400100__p2(s, nb); break;
    default: recomp_unreachable(s, nb); return;
    }
    if (!sub_00400100__pend) return;
    nb = sub_00400100__next;
  }
}
void sub_00400100(CpuState *restrict s) {
  ++s->wrapped;
  sub_00400100__lifted(s);
}
`;

test('v3 upgrade preserves wrapper, direct entry, live spills, loops, cold re-entry and parked jumps', (t) => {
  const dir = mkdtempSync(join(tmpdir(), 'isaac-split-'));
  t.after(() => rmSync(dir, { recursive: true, force: true }));
  const source = join(dir, 'lifted_000.c');
  writeFileSync(source, legacy);
  // Preserve the old cuts even if a patched v3 body now fits one part.
  assert.match(run(dir, []), /sub_00400100__lifted in lifted_000\.c -> 3 parts/);
  const out = readFileSync(source, 'utf8');
  assert.match(out, /LIFT-SPLIT v4 sub_00400100: 3 parts/);
  assert.match(out, /\{ s->EAX = EAX; sub_00400100__part = 0u; sub_00400100__next = 0x00400100u;/);
  assert.match(out, /s->FS_OFFSET = FS_OFFSET; s->EIP = EIP; sub_00400100__part = 1u;/);
  assert.match(run(dir, []), /0 file\(s\) changed/);
  assert.match(run(dir, ['--check']), /0 file\(s\) would change/);
  assert.equal(readFileSync(source, 'utf8'), out);

  const emcc = process.env.EMCC || 'emcc';
  if (spawnSync(emcc, ['--version']).error?.code === 'ENOENT') {
    t.skip('emcc unavailable for compiled Wasm probe');
    return;
  }
  // Count resolver calls in the isolated copy. An ordinary back-edge must
  // keep taking the dense path even across a very long loop.
  writeFileSync(source, out.replace('__resolve_part(uint32_t va) {', '$& ++resolves;') + `
static CpuState cpu;
uint32_t probe(uint32_t va, uint32_t limit, uint32_t hook) {
  cpu = (CpuState){0u, 8u, 7u, limit, 0u, 0u};
  g_reentry_eip = va; resolves = recomp_jmp_pending = 0u; rgon_go = hook;
  if (va) sub_00400100__lifted(&cpu); else sub_00400100(&cpu);
  return cpu.stop;
}
uint32_t state(uint32_t i) {
  uint32_t fields[] = { cpu.EAX, cpu.FS_OFFSET, cpu.EIP, cpu.wrapped, resolves,
                        g_reentry_eip, sub_00400100__pend, recomp_jmp_pending };
  return fields[i];
}
`);
  const wasm = join(dir, 'split.wasm');
  execFileSync(emcc, ['-O2', '-Werror', '--no-entry', '-Wl,--export=probe',
    '-Wl,--export=state', source, '-o', wasm], { cwd: dir });
  const { probe, state } = new WebAssembly.Instance(new WebAssembly.Module(readFileSync(wasm))).exports;
  const observe = (...args) => [probe(...args) >>> 0, ...Array.from({ length: 8 }, (_, i) => state(i))];
  assert.deepEqual(observe(0, 1100001, 0), [130, 1100001, 11, 100008, 1, 0, 0, 0, 0]);
  assert.deepEqual(observe(0x400080, 1, 0), [130, 11, 11, 8, 0, 1, 0, 0, 0]);
  assert.deepEqual(observe(0x400100, 1, 0), [130, 1, 11, 8, 0, 1, 0, 0, 0]);
  assert.deepEqual(observe(0x400130, 1, 0), [130, 0, 8, 7, 0, 1, 0, 0, 0]);
  assert.deepEqual(observe(0x400150, 1, 0), [150, 0, 8, 7, 0, 1, 0, 0, 1]);
  assert.deepEqual(observe(0, 2, 0x400150), [150, 11, 11, 8, 1, 1, 0, 0, 1]);
  for (const va of [1, 0x400101, 0xffffffff]) {
    assert.deepEqual(observe(va, 1, 0), [va, 0, 8, 7, 0, 1, 0, 0, 0]);
  }
});
