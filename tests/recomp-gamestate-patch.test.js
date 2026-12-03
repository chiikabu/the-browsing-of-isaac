// tests/recomp-gamestate-patch.test.js -- Issue #31 GameState load-guard lift
// patches and exit(1)/OOM diagnostic checks.
import { describe, it } from 'node:test';
import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, resolve } from 'node:path';

const ROOT = resolve(import.meta.dirname, '..');
const LIFT_PATCHES = join(ROOT, 'scripts/recomp/lift/lift_patches.py');
const HEAP_C = join(ROOT, 'scripts/recomp/host/src/host_shims_heap.c');
const CRT_C = join(ROOT, 'scripts/recomp/host/src/host_shims_crt.c');
const BOOT_WEB = join(ROOT, 'scripts/recomp/web/boot_web.mjs');

const ISSUE31_MARKERS = [
  '0x009cda19',
  '0x009ce344',
  '0x009ce3d3',
  '0x009cdd58',
  '0x009ce781',
  '0x009d8096',
  '0x009d8070',
  '0x009d80f8',
  '0x009d859c',
];

function runPy(code, args = []) {
  return execFileSync('python', ['-c', code, ...args], {
    cwd: ROOT,
    encoding: 'utf8',
  });
}

describe('Issue #31 GameState load-guard block patches', () => {
  it('registers all 9 Issue #31 block patches with unique anchors and idempotent application', () => {
    const dir = mkdtempSync(join(tmpdir(), 'isaac-gs-patch-'));
    try {
      // Synthetic TUs mirroring the exact lifted C blocks from sub_009cc1a0,
      // sub_009ce720, sub_009d7d50, and sub_009d8580.
      const tu30 = [
        'void sub_009cc1a0(CpuState *restrict s) {',
        'L_009cc342: ;',
        '  return;',
        'L_009cda19: ;',
        '  RECOMP_VA(0x9cda19u);',
        '  uba00_4 = MEMR32(ESI);',
        'L_009cdd58: ;',
        '  RECOMP_VA(0x9cdd58u);',
        '  u3400_4 = (uint32_t)(EBP + ((uint32_t)0xfffff980u));',
        'L_009ce344: ;',
        '  RECOMP_VA(0x9ce344u);',
        '  u3400_4 = (uint32_t)(EBP + ((uint32_t)0xfffff97bu));',
        'L_009ce3d3: ;',
        '  RECOMP_VA(0x9ce3d3u);',
        '  u3400_4 = (uint32_t)(EBP + ((uint32_t)0xfffff97bu));',
        '}',
        'void sub_009ce720(CpuState *restrict s) {',
        'L_009ce781: ;',
        '  RECOMP_VA(0x9ce781u);',
        '  u3300_4 = (uint32_t)(EBP + ((uint32_t)0xffffffe8u));',
        'L_009cec69: ;',
        '  return;',
        '}',
        '',
      ].join('\n');
      const tu31 = [
        'void sub_009d7d50(CpuState *restrict s) {',
        'L_009d8070: ;',
        '  RECOMP_VA(0x9d8070u);',
        '  goto L_009d810d;',
        '  RECOMP_VA(0x9d8096u);',
        '  CF = ((uint8_t)0x0u);',
        'L_009d80f8: ;',
        '  RECOMP_VA(0x9d80f8u);',
        '  u3300_4 = (uint32_t)(EBP + ((uint32_t)0xffffffc8u));',
        'L_009d810d: ;',
        '  return;',
        '}',
        'void sub_009d8580(CpuState *restrict s) {',
        'L_009d859c: ;',
        '  RECOMP_VA(0x9d859cu);',
        '  u3300_4 = (uint32_t)(EBP + ((uint32_t)0xfffffffcu));',
        '}',
        '',
      ].join('\n');
      writeFileSync(join(dir, 'lifted_030.c'), tu30);
      writeFileSync(join(dir, 'lifted_031.c'), tu31);

      // Apply ONLY the Issue #31 subset of BLOCK_PATCHES against the fixture
      // and verify check_only -> apply -> idempotent re-apply.
      const out = runPy(`
import json, sys
from pathlib import Path
sys.path.insert(0, "scripts/recomp/lift")
import lift_patches as lp

markers = set(json.loads(sys.argv[1]))
found = [e for e in lp.BLOCK_PATCHES if e[0] in markers]
assert len(found) == len(markers), f"expected {len(markers)} markers, got {len(found)}"
lp.BLOCK_PATCHES = found
d = Path(sys.argv[2])
pre = lp.apply_block_patches(d, check_only=True)
applied = lp.apply_block_patches(d, check_only=False)
post_check = lp.apply_block_patches(d, check_only=True)
reapplied = lp.apply_block_patches(d, check_only=False)
print(json.dumps({
    "pre": len(pre),
    "applied": len(applied),
    "post_check": len(post_check),
    "reapplied": len(reapplied),
}))
`, [JSON.stringify(ISSUE31_MARKERS), dir]);
      const res = JSON.parse(out.trim().split('\n').at(-1));
      assert.equal(res.pre, 9);
      assert.equal(res.applied, 9);
      assert.equal(res.post_check, 0);
      assert.equal(res.reapplied, 0);

      const p30 = readFileSync(join(dir, 'lifted_030.c'), 'utf8');
      const p31 = readFileSync(join(dir, 'lifted_031.c'), 'utf8');
      // Behavioral checks on generated C
      assert.match(p30, /L_009cda19:[\s\S]*if \(\(EAX & 0xffu\) == 0u\)[\s\S]*isaac_gamestate_load_reject\(0x009cda19u, "ItemPool::LoadState"\);[\s\S]*goto L_009cc342;/);
      assert.match(p30, /L_009ce344:[\s\S]*goto L_009cc342;/);
      assert.match(p30, /L_009ce3d3:[\s\S]*goto L_009cc342;/);
      assert.match(p30, /L_009cdd58:[\s\S]*isaac_gamestate_count_ok\(0x009cdd58u, EAX, MEMR32\(\(uint32_t\)\(EBP \+ \(\(uint32_t\)0xfffff980u\)\)\), 8u\)[\s\S]*goto L_009cc342;/);
      assert.match(p30, /L_009ce781:[\s\S]*isaac_gamestate_count_ok\(0x009ce781u, EAX, MEMR32\(\(uint32_t\)\(EBP \+ \(\(uint32_t\)0xffffffe8u\)\)\), 4u\)[\s\S]*goto L_009cec69;/);
      assert.match(p31, /L_009d8096: ;/);
      assert.match(p31, /L_009d8070:[\s\S]*if \(\(EAX & 0xffu\) == 0u\)[\s\S]*goto L_009d8096;/);
      assert.match(p31, /L_009d80f8:[\s\S]*if \(\(EAX & 0xffu\) == 0u\)[\s\S]*goto L_009d8096;/);
      assert.match(p31, /L_009d859c:[\s\S]*isaac_gamestate_count_ok\(0x009d859cu, EAX, MEMR32\(\(uint32_t\)\(EBP \+ \(\(uint32_t\)0xfffffffcu\)\)\), 4u\)[\s\S]*MEMW32\(\(uint32_t\)\(EBP \+ \(\(uint32_t\)0xfffffffcu\)\), 0u\);/);
    } finally {
      rmSync(dir, { recursive: true, force: true });
    }
  });

  it('keeps Issue #31 patches compatible with call-slim (zero EIP/FS_OFFSET spill lines)', () => {
    const src = readFileSync(LIFT_PATCHES, 'utf8');
    const blockStart = src.indexOf('# Issue #31: GameState::Load');
    assert.ok(blockStart > 0);
    const slice = src.slice(blockStart, src.indexOf('\n]\n', blockStart));
    assert.doesNotMatch(slice, /s->EIP|s->FS_OFFSET/);
  });
});

describe('exit(1) and OOM crash diagnostic coverage', () => {
  it('oversized guest_malloc OOM line matches boot_web.mjs STOP_LINE', () => {
    const boot = readFileSync(BOOT_WEB, 'utf8');
    const m = boot.match(/const STOP_LINE = \/(.+)\/;/);
    assert.ok(m, 'STOP_LINE regex present in boot_web.mjs');
    const stopRe = new RegExp(m[1]);
    const heap = readFileSync(HEAP_C, 'utf8');
    const hm = heap.match(/"(\[isaac\]\[heap\] [^"]*is past anything this heap serves[^"]*)"/);
    assert.ok(hm, 'oversized malloc log present in host_shims_heap.c');
    assert.ok(stopRe.test(hm[1]), `oversized malloc log must match STOP_LINE: ${hm[1]}`);
  });

  it('uncaught _CxxThrowException dumps trap context and reports uncaught C++ exception', () => {
    const crt = readFileSync(CRT_C, 'utf8');
    const fn = crt.slice(crt.indexOf('void imp_vcruntime140___CxxThrowException'));
    const body = fn.slice(0, fn.indexOf('\n}\n'));
    assert.match(body, /isaac_dump_trap_context\(cpu, "_CxxThrowException"\)/);
    assert.match(body, /isaac_shutdown\("uncaught C\+\+ exception"\)/);
    assert.doesNotMatch(body, /isaac_trap\(/);
  });
});
