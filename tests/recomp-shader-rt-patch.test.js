// tests/recomp-shader-rt-patch.test.js -- Issue #53 mod-shader NULL RT-image
// lift patches (0x008f742e, 0x008f7681, 0x008f8c55, 0x009b24fa).
import { describe, it } from 'node:test';
import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, resolve } from 'node:path';

const ROOT = resolve(import.meta.dirname, '..');

const ISSUE53_MARKERS = [
  '0x008f742e',
  '0x008f7681',
  '0x008f8c55',
  '0x009b24fa',
];

function runPy(code, args = []) {
  return execFileSync('python', ['-c', code, ...args], {
    cwd: ROOT,
    encoding: 'utf8',
  });
}

describe('Issue #53 mod-shader RT-image block patches', () => {
  it('registers all 4 Issue #53 block patches with unique anchors, idempotence, and zero slim-call violations', () => {
    const dir = mkdtempSync(join(tmpdir(), 'isaac-shader-rt-'));
    try {
      const tu26 = [
        'void sub_008f7420(CpuState *restrict s) {',
        '  RECOMP_VA(0x8f742eu);',
        '  uba00_4 = MEMR32(EAX);',
        '  EDI = uba00_4;',
        '}',
        'void sub_008f74c0(CpuState *restrict s) {',
        '  RECOMP_VA(0x8f7681u);',
        '  uba00_4 = MEMR32(ECX);',
        '  EAX = uba00_4;',
        'L_008f7688: ;',
        '  ESI = EAX;',
        '}',
        'void sub_008f8c00(CpuState *restrict s) {',
        'L_008f8c55: ;',
        '  RECOMP_VA(0x8f8c55u);',
        '  ESP = (uint32_t)(ESP - ((uint32_t)0x4u));',
        '  MEMW32(ESP, ((uint32_t)0x8f8c5au));',
        '}',
        '',
      ].join('\n');
      const tu30 = [
        'void sub_009b23a0(CpuState *restrict s) {',
        'L_009b24fa: ;',
        '  RECOMP_VA(0x9b24fau);',
        '  ESP = (uint32_t)(ESP - ((uint32_t)0x4u));',
        '  MEMW32(ESP, ((uint32_t)0x9b24ffu));',
        '}',
        '',
      ].join('\n');
      writeFileSync(join(dir, 'lifted_026.c'), tu26);
      writeFileSync(join(dir, 'lifted_030.c'), tu30);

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
v26 = len(lp.slim_violations((d / "lifted_026.c").read_bytes()))
v30 = len(lp.slim_violations((d / "lifted_030.c").read_bytes()))
print(json.dumps({
    "pre": len(pre),
    "applied": len(applied),
    "post_check": len(post_check),
    "reapplied": len(reapplied),
    "slim26": v26,
    "slim30": v30,
}))
`, [JSON.stringify(ISSUE53_MARKERS), dir]);
      const res = JSON.parse(out.trim().split('\n').at(-1));
      assert.equal(res.pre, 4);
      assert.equal(res.applied, 4);
      assert.equal(res.post_check, 0);
      assert.equal(res.reapplied, 0);
      assert.equal(res.slim26, 0);
      assert.equal(res.slim30, 0);

      const p26 = readFileSync(join(dir, 'lifted_026.c'), 'utf8');
      const p30 = readFileSync(join(dir, 'lifted_030.c'), 'utf8');
      // 0x008f7681 guard pops the 3 args matching 0x00a128f0's ret 0xc and jumps to L_008f7688 with EAX = 0.
      assert.match(p26, /if \(ECX == 0u\) \{[\s\S]*?ESP = \(uint32_t\)\(ESP \+ \(\(uint32_t\)0xcu\)\);[\s\S]*?EAX = 0u;[\s\S]*?goto L_008f7688;/);
      // 0x008f742e and 0x008f8c55 call sub_008f7c40 when RT dimensions are non-zero.
      assert.equal((p26.match(/sub_008f7c40\(s\);/g) || []).length, 2);
      assert.equal((p30.match(/sub_008f7c40\(s\);/g) || []).length, 1);
      assert.match(p26, /s->ECX = _mod_mgr;/);
      assert.match(p26, /s->ECX = EDI;/);
      assert.match(p30, /s->ECX = ESI;/);
      // 0x008f742e checks enabled mod flag (+0xfd), shader list (+0xe4), shader node (+8), and RT Image (+0x68).
      assert.match(p26, /_mod \+ 0xfdu/);
      assert.match(p26, /_mod \+ 0xe4u/);
      assert.match(p26, /_sh \+ 0x68u/);
    } finally {
      rmSync(dir, { recursive: true, force: true });
    }
  });
});
