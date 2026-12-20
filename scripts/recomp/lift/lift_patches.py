"""Source-level overrides applied to the GENERATED lifted C after every lift.

Why this exists: the canonical target `tools/isaac-ng.unpacked.exe` carries
19 runs / 172 bytes of this project's own emulator-era hand patches (diff it
against `tools/isaac-ng.unpacked.exe.pre-coinit`). Round 10 believed one of
them fatal for the recompiled boot -- `0x009ab970`, the KAGE function that
mounts the "resources/" VFS root, has its prologue `push ebp; mov ebp, esp`
(55 8b ec) overwritten with `xor eax, eax; ret` (33 c0 c3); the lifter
faithfully lifts the stub and Ghidra keeps the orphaned body as
FUN_009ab973 -- and restored the prologue from here. Round 11 showed the
patch is load-bearing for THIS instance (a ResourceExtractor dump; see the
PATCHES comment) and removed the override again; the mechanism stays for
the other patches (recomp-architecture.md §19.5, §21).

Re-lifting from a re-patched binary would change the canonical hash that
every decomp tool pins, so the fix is applied HERE: build_boot.py rewrites
the affected function body in the lifted TU (idempotent; a marker comment
prevents double application) and drops that TU's object so it recompiles.
Each entry documents the pristine bytes it restores.

Usage (build_boot.py calls apply_lift_patches automatically):
    python scripts/recomp/lift/lift_patches.py --dir output/recomp/lift/gu [--check]
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

MARKER = "/* LIFT-PATCH"

# va -> (reason, replacement function body text). The replacement MUST keep a
# RECOMP_VA(<va>u) marker: mkdispatch.py / patch_reentry.py scan the lifted C
# for those markers to build the dispatch table.
PATCHES: dict[int, tuple[str, str]] = {
    # Round 10 restored 0x009ab970's pristine prologue here so a "resources/"
    # mount root was created. Round 11 REVERTED that: the instance is a
    # ResourceExtractor dump with the archives' contents at the install
    # ROOT, and KAGE's resolver (0x00a16c60) tries the archive index before a
    # root's loose map, so a "resources/" root made the stale small archives
    # (config.a = Afterbirth+ players.xml) shadow the extracted Repentance+
    # files. With only the "" root, relative keys miss the archive index
    # (keyed "resources/...") and resolve through the root scan.
    #
    # Round 24e brings it BACK, because that same miss is why the port was
    # silent: the sound effects and the music exist only inside the archives
    # (the dump has no sfx/ or music/ tree), and the archive index is keyed
    # "resources/<path>" -- with no "resources/" root nothing ever hits it.
    # The shadowing that round 11 saw is gone with it: the instance now
    # mounts the whole archive set (afterbirth.a, afterbirthp.a,
    # repentance.a; boot_integration.mjs LAZY_ARCHIVES), and the mount loop
    # (0x00a179c0) overwrites an equal-hash entry, so the last-mounted
    # archive -- repentance.a -- wins, exactly as it does in the real game.
    0x009ab970: (
        "restore `push ebp; mov ebp, esp` (pristine 55 8b ec; project patch 33 c0 c3 = "
        "xor eax,eax; ret) so the resources/ mount root is created and scanned",
        """void sub_009ab970(CpuState *restrict s) {
  /* LIFT-PATCH 0x009ab970: the canonical exe carries an emulator-era hand patch
     that turned this function's prologue into `xor eax, eax; ret`; the pristine
     bytes (tools/isaac-ng.unpacked.exe.pre-coinit) are `push ebp; mov ebp, esp`
     and the rest of the body is lifted as sub_009ab973 (Ghidra's orphaned
     FUN_009ab973). Emulate the two lost instructions and fall into the body,
     which ends with the function's own `mov esp, ebp; pop ebp; ret`. */
  RECOMP_VA(0x9ab970u);
  {
    uint32_t ESP = s->ESP;
    ESP = (uint32_t)(ESP - ((uint32_t)0x4u));
    MEMW32(ESP, s->EBP);
    s->ESP = ESP;
    s->EBP = ESP;
  }
  sub_009ab973(s);
}
""",
    ),
}

# --- block-level overrides ---------------------------------------------
# A PATCHES entry replaces a whole lifted function. Some of the project's
# hand patches (recomp-architecture.md §19.5) sit in the MIDDLE of a function
# whose body is far too big to re-express by hand; these rewrite one block.
# Each entry: (marker, old text, new text). `marker` names the entry for the
# log and the idempotence check (the new text must contain "LIFT-PATCH
# <marker>"); the old text is matched with either line ending.
#
# Round 24e: 0x00a2b5c2, the "branch forced" patch in the sound manager's
# create-source function (0x00a2b1e0, mixer vtable slot +0x24). Pristine bytes
# 80 7d 14 00 74 19 = `cmp byte [ebp+0x14], 0; je 0xa2b5e1`; the patch wrote
# e9 17 01 00 00 = `jmp 0xa2b6de` over the first five and left the je's rel8
# (0x19) as an orphan byte. The skipped code is the open of every sound
# source right after its construction (vt+0x20 preload probe, then
# vt+0x1c Open(path), "Failed to open %s \"%s\"" on failure) -- the reason
# the WAV loader and the ogg opener were never called in rounds 16-24.
# Ghidra saw the orphaned tail as its own function starting at the orphan
# byte (FUN_00a2b5c7: `sbb` swallowing `mov ecx, [ebp+0x10]; test ecx, ecx`),
# so the fix is three edits: the branch becomes a tail jump into that
# function, its first block is re-decoded from 0xa2b5c8, and both targets
# get a case in its re-entry switch.
BLOCK_PATCHES: list[tuple[str, str, str]] = [
    # Round 93: main's render call. The in-between render (the pass after a
    # tick, which Manager::Update spent doing nothing) is skipped when drawing
    # it would make the next tick late (host_shims_win.c isaac_render_gate);
    # the frame's audio iteration and thread slices still run. Nothing is
    # pushed, and nothing from 0x009312f6 on reads what the render returns.
    ("0x009312f1",
     "L_009312f1: ;\n  RECOMP_VA(0x9312f1u);\n  ESP = (uint32_t)(ESP - ((uint32_t)0x4u));\n  MEMW32(ESP, ((uint32_t)0x9312f6u));\n",
     """L_009312f1: ;
  RECOMP_VA(0x9312f1u);
  /* LIFT-PATCH 0x009312f1 (round 93): main's Manager render. Skipped on the
     in-between pass after a tick when the next tick is already due, so a
     device too slow for both passes keeps the game's speed; the skipped
     frame's other duties run on the state a call would see. */
  if (isaac_render_gate()) {
    s->EBP = EBP; s->ESP = ESP; s->FS_OFFSET = FS_OFFSET; s->EAX = EAX; s->EBX = EBX;
    s->ESI = ESI; s->EDI = EDI; s->ECX = ECX; s->EDX = EDX;
    s->FPUInstructionPointer = FPUInstructionPointer; s->EIP = EIP;
    isaac_render_skipped(s);
    EBP = s->EBP; ESP = s->ESP; FS_OFFSET = s->FS_OFFSET; EAX = s->EAX; EBX = s->EBX;
    ESI = s->ESI; EDI = s->EDI; ECX = s->ECX; EDX = s->EDX;
    FPUInstructionPointer = s->FPUInstructionPointer; EIP = s->EIP;
    goto L_009312f6;
  }
  ESP = (uint32_t)(ESP - ((uint32_t)0x4u));
  MEMW32(ESP, ((uint32_t)0x9312f6u));
"""),
    # Release 33: main()'s Win32 software frame limiter + 0x00931438 busy-spin
    # loop. In interactive browser mode (ISAAC_YIELD=1), isaac_yield_js already
    # locks presentation cleanly to 60 Hz VSync (including >66 Hz displays);
    # running Sleep(setTimeout) + busy-spin after rAF causes +-6 ms sawtooth
    # judder on VSync=0 / high-refresh displays and burns ~5.6% CPU spinning on
    # performance.now(). Node / ISAAC_YIELD=0 returns 0 (untouched).
    ("0x0093134d",
     "  RECOMP_VA(0x93134du);\nL_0093134d: ;\n",
     """  RECOMP_VA(0x93134du);
L_0093134d: ;
  /* LIFT-PATCH 0x0093134d (Release 33): skip Win32 Sleep + busy-spin limiter
     when interactive web VSync pacing owns the 60 Hz cadence. */
  {
    extern int isaac_web_frame_limiter_skip(void);
    if (isaac_web_frame_limiter_skip()) {
      goto L_00931231;
    }
  }
"""),
    # The lifter keeps this CMP's flags only in locals and omits them from
    # the return spill. Materialize the real flags on this one no-change
    # exit so mode 2 compares CPU state, not stale entry flags.
    ("0x00a14de7",
     "  RECOMP_VA(0xa14de7u);\n  if (ZF) {\n    goto L_00a14ef9;\n  }\n",
     """  RECOMP_VA(0xa14de7u);
  if (ZF) {
    /* LIFT-PATCH 0x00a14de7: expose the matched CMP(-4,-4) flags. */
    s->CF = CF; s->PF = PF; s->ZF = ZF; s->SF = SF; s->OF = OF;
    s->AF = 0u;
    goto L_00a14ef9;
  }
"""),
    # Initialize before the re-entry switch. Re-entry at any setter or
    # the release sequence has no prediction to check at 0x683175.
    ("0x00683060", "void sub_00683060(CpuState *restrict s) {\n",
     """void sub_00683060(CpuState *restrict s) {
  void *uniform_prediction = NULL; /* LIFT-PATCH 0x00683060 */
"""),
    # The original has built all six stack words at this branch.
    ("0x00683114",
     "  RECOMP_VA(0x683114u);\n  if (ZF) {\n    goto L_0068313c;\n  }\n",
     """  RECOMP_VA(0x683114u);
  /* LIFT-PATCH 0x00683114: fuse three or five unchanged uniform calls. */
  {
    extern int isaac_fast_683060_uniforms(CpuState *, uint32_t, uint32_t, uint32_t, uint32_t);
    int mode = isaac_fastpath_mode();
    if (mode == 1 && isaac_fast_683060_uniforms(s, ESP, ESI, EDI, !ZF)) {
      EAX = s->EAX;
      ECX = s->ECX;
      EDX = s->EDX;
      EIP = s->EIP;
      goto L_00683175;
    }
    if (mode == 2) {
      extern void *isaac_fast_683060_predict(const CpuState *, uint32_t, uint32_t, uint32_t, uint32_t);
      uniform_prediction = isaac_fast_683060_predict(s, ESP, ESI, EDI, !ZF);
    }
  }
  if (ZF) {
    goto L_0068313c;
  }
"""),
    ("0x00683175", "  RECOMP_VA(0x683175u);\n",
     """  RECOMP_VA(0x683175u);
  /* LIFT-PATCH 0x00683175: compare before release or callback. */
  if (uniform_prediction) {
    extern void isaac_fast_683060_verify(void *, const CpuState *);
    isaac_fast_683060_verify(uniform_prediction, s);
  }
"""),
    # The lifter keeps arithmetic flags in locals. Expose the PE's final
    # CMP/TEST and ADD/XOR flags for the full-CPU comparisons below.
    # Logical instructions leave AF undefined; use zero as for 0xa14de7.
    ("0x009431d8",
     "  RECOMP_VA(0x9431d8u);\n  EBX = (uint32_t)recomp_trunc_f32_32(recomp_rd32(&s->ZMM0[0]));\n",
     """  RECOMP_VA(0x9431d8u);
  /* LIFT-PATCH 0x009431d8: CVTTSS2SI invalid returns integer indefinite.
     Do not cast a NaN or out-of-range float to int in the reference. */
  {
    uint32_t bits = recomp_rd32(&s->ZMM0[0]);
    EBX = (bits & 0x7fffffffu) >= 0x4f000000u ? 0x80000000u : recomp_trunc_f32_32(bits);
  }
"""),
    *[(f"0x{va:08x}", f"  RECOMP_VA(0x{va:x}u);\n",
       f"""  RECOMP_VA(0x{va:x}u);
  /* LIFT-PATCH 0x{va:08x}: publish the leaf's exit flags. */
  s->CF = CF; s->OF = OF; s->SF = SF; s->PF = PF; s->ZF = ZF; s->AF = {af};
""") for va, af in (
        (0x009432e9, "0u"),
        (0x00a648ee, "0u"), (0x00a6490e, "0u"), (0x00a64951, "0u"),
        (0x00a64960, "(uint8_t)((EAX & 15u) < 4u)"))],
    # The import argument is on top of the stack. Consume only the matching
    # one-shot verification replay and resume at the existing cdecl cleanup.
    *[(f"0x{va:08x}", f"  RECOMP_VA(0x{va:x}u);\n",
       f"""  RECOMP_VA(0x{va:x}u);
  /* LIFT-PATCH 0x{va:08x}: replay one KAGE heap import. */
  {{
    extern int isaac_fast_kage_replay(const CpuState *, uint32_t, uint32_t, uint32_t *);
    if (isaac_fast_kage_replay(s, {op}u, MEMR32(ESP), &EAX)) goto L_{va+6:08x};
  }}
""") for va, op in ((0x00a64900, 1), (0x00a64934, 0))],
    # Pure non-sequential pair accumulation; packet reads and scalar edges
    # stay lifted. Put the guard before the backedge label, as for packing.
    ("0x00aa27b0",
     "  RECOMP_VA(0xaa27b0u);\nL_00aa27b0: ;\n",
     """  RECOMP_VA(0xaa27b0u);
  /* LIFT-PATCH 0x00aa27b0: the no-call pair loop in 0x00aa2580. Modes
     0 and 2 retain the original; mode 2 is not a verify-both path here.
     Rejection leaves memory and CpuState untouched. Preserve the exact
     loop exit registers, CMP flags and legacy MOVSS upper-lane behavior. */
  {
    uint32_t audio_last = 0u;
    uint32_t audio_pairs = isaac_fastpath_mode() == 1
      ? isaac_fast_aa2580_pairs(EBP, ECX, EDX, EBX,
                                recomp_rd32(&s->ZMM1[0]), &audio_last) : 0u;
    if (audio_pairs) {
      uint32_t audio_limit = MEMR32(EBP - 8u);
      EBX += audio_pairs * 2u;
      ESI += audio_pairs * 2u;
      EDI += audio_pairs;
      EDX += audio_pairs * 8u;
      ECX += audio_pairs * 4u;
      EAX = MEMR32(MEMR32(EBP - 4u) + 0x1cu);
      uint32_t audio_difference = EBX - audio_limit;  /* guarded to 0 or 1 */
      CF = OF = SF = 0u;
      ZF = PF = (uint8_t)(audio_difference == 0u);
      /* This lifted function has no AF local; keep the machine flag in s. */
      s->AF = (uint8_t)(((EBX ^ audio_limit ^ audio_difference) & 0x10u) != 0u);
      recomp_wr32(&s->ZMM0[0], audio_last);
      recomp_wr32(&s->ZMM0[4], 0u);
      recomp_wr32(&s->ZMM0[8], 0u);
      recomp_wr32(&s->ZMM0[12], 0u);
      goto L_00aa27f6;
    }
  }
L_00aa27b0: ;
"""),
    ("0x00aa27f6",
     "  RECOMP_VA(0xaa27f6u);\n  u3300_4 = (uint32_t)(EBP + ((uint32_t)0xfffffff4u));\n",
     "L_00aa27f6: ;\n  /* LIFT-PATCH 0x00aa27f6: pair-loop join, before the original register reloads. */\n  RECOMP_VA(0xaa27f6u);\n  u3300_4 = (uint32_t)(EBP + ((uint32_t)0xfffffff4u));\n"),
    # Release 30 Wave 2: RoomDescriptor constructor 448-iteration init loop (0x006ef660..0x006ef69a).
    ("0x006ef660",
     "  RECOMP_VA(0x6ef660u);\nL_006ef660: ;\n",
     """  RECOMP_VA(0x6ef660u);
  /* LIFT-PATCH 0x006ef660: RoomDescriptor 32-byte array init loop in C (host_fastpath.c). */
  {
    extern int isaac_fast_roomdesc_init(uint32_t, uint32_t);
    if (isaac_fastpath_mode() == 1 && isaac_fast_roomdesc_init(EAX, ECX)) {
      EAX = (uint32_t)(EAX + ECX * 0x20u);
      ECX = 0u;
      CF = OF = SF = 0u;
      ZF = PF = 1u;
      goto L_006ef69c;
    }
  }
L_006ef660: ;
"""),
    ("0x006ef69c",
     "  RECOMP_VA(0x6ef69cu);\n  u3300_4 = (uint32_t)(EDI + ((uint32_t)0x6cu));\n",
     "L_006ef69c: ;\n  /* LIFT-PATCH 0x006ef69c: RoomDescriptor init-loop exit landing pad. */\n  RECOMP_VA(0x6ef69cu);\n  u3300_4 = (uint32_t)(EDI + ((uint32_t)0x6cu));\n"),
    # Read the post-allocation layout once the original offsets are selected.
    # The guard precedes the label: rejected backedges must not retry it.
    ("0x00a678d1",
     "  RECOMP_VA(0xa678d1u);\nL_00a678d1: ;\n",
     """  RECOMP_VA(0xa678d1u);
  /* LIFT-PATCH 0x00a678d1: guarded attribute packing only. Allocation,
     preparation, offset selection and cleanup remain lifted. Modes 0 and 2
     keep this original block; mode 2 is NOT a verify-both path for this
     patch. Rejection performs no writes and preserves the logger path.
     Materialize the documented pack-block liveouts before cleanup, including
     XMM0 depth and conditional XMM1 scratch. No verify count is recorded. */
  int pack_result = isaac_fastpath_mode() == 1
    ? isaac_fast_entity_quad_pack(EBP, EAX, EDI, ESI, EDX,
                                  recomp_rd32(&s->ZMM2[0]), recomp_rd32(&s->ZMM3[0])) : 0;
  if (pack_result & 1) {
    uint32_t pack_quad_end = MEMR32(EBP - 0x14u);
    EDI += ((pack_quad_end - EAX) / 112u) * 36u;
    EAX = pack_quad_end;
    ESI = MEMR32(EBP - 0x3cu);
    ECX = ESI - 4u * EDX;  /* EDX already holds the validated saved stride. */
    CF = OF = SF = AF = 0u;
    ZF = PF = 1u;
    recomp_wr32(&s->ZMM0[0], MEMR32(0x00c798fcu));
    recomp_wr32(&s->ZMM0[4], 0u);
    recomp_wr32(&s->ZMM0[8], 0u);
    recomp_wr32(&s->ZMM0[12], 0u);
    if (pack_result & 2) {
      memcpy(&s->ZMM1[0], &s->ZMM2[0], 16u);
      recomp_wr32(&s->ZMM1[0], MEMR32(EBP - 0x50u));
    }
    goto L_00a67af5;
  }
L_00a678d1: ;
"""),
    # Round 92: the vertex packer's per-quad scale. Eight divs and eight muls,
    # lifted one SSE instruction at a time, once per tear quad.
    ("0x00a67435",
     "  RECOMP_VA(0xa67435u);\n  u3300_4 = (uint32_t)(EDI + ((uint32_t)0xfffffffcu));\n  ub900_1 = MEMR8(u3300_4);\n",
     "  RECOMP_VA(0xa67435u);\n  /* LIFT-PATCH 0x00a67435 (round 92): the eight-float viewport scale in the\n     vertex packer. EDI is one past the 0x24-byte element, EDX is the scale\n     object. The lifted SSE from here to 0x00a6756c is that scale; jump to\n     the flag test that follows it. ZF is [ebp-0x38] == 0, as the cmp at\n     0x00a674ec leaves it, and EAX/EDX are the scale pointer the mul loop\n     reloads. */\n  isaac_fast_entity_quad_scale(EDI, EDX);\n  EDX = MEMR32((uint32_t)(ECX + ((uint32_t)0x8u)));\n  EAX = EDX;\n  u3300_4 = MEMR32((uint32_t)(EBP + ((uint32_t)0xffffffc8u)));\n  ZF = (uint8_t)(u3300_4 == ((uint32_t)0x0u));\n  goto L_00a67571;\n  u3300_4 = (uint32_t)(EDI + ((uint32_t)0xfffffffcu));\n  ub900_1 = MEMR8(u3300_4);\n"),
    ("0x00a676fd",
     "  RECOMP_VA(0xa676fdu);\n  u3300_4 = (uint32_t)(ESI + ((uint32_t)0x2cu));\n  u5280_4 = MEMR32(u3300_4);\n",
     "  RECOMP_VA(0xa676fdu);\n  /* LIFT-PATCH 0x00a676fd (round 92): the four-corner tint. Each corner's\n     scalar multiplies its three floats and the dword after the corner is\n     cleared. ESI is the 112-byte quad. The join reloads ESI itself. */\n  isaac_fast_entity_quad_tint(ESI);\n  goto L_00a677fd;\n  u3300_4 = (uint32_t)(ESI + ((uint32_t)0x2cu));\n  u5280_4 = MEMR32(u3300_4);\n"),
    ("0x00a67571",
     "  RECOMP_VA(0xa67571u);\n  if (ZF) {\n    goto L_00a676f3;\n  }\n",
     "L_00a67571: ;\n  /* LIFT-PATCH 0x00a67571 (round 92): landing pad for the quad-scale patch. */\n  RECOMP_VA(0xa67571u);\n  if (ZF) {\n    goto L_00a676f3;\n  }\n"),
    # Round 85: mods. The leading slashes on every mod path (see the marker).
    ("0x00a171a5",
     '  RECOMP_VA(0xa171a5u);\n  u3300_4 = (uint32_t)(EBP + ((uint32_t)0x8u));\n  uba00_4 = MEMR32(u3300_4);\n  ESI = uba00_4;\n',
     "  RECOMP_VA(0xa171a5u);\n  u3300_4 = (uint32_t)(EBP + ((uint32_t)0x8u));\n  uba00_4 = MEMR32(u3300_4);\n  ESI = uba00_4;\n  /* LIFT-PATCH 0x00a171a5 (round 85): mods, all of them.\n     This is the resolver every mod file goes through -- metadata, main.lua,\n     every sprite and sound -- and it answers from an index of strings, never\n     from a filesystem. This port builds a mod's path off an empty base, so it\n     asks for //mods/<id>/... while the index holds mods/<id>/... . Two\n     characters, and nothing of any mod was ever found: the loader saw no\n     main.lua and skipped every mod whole. Step over the leading slashes. */\n  while (ESI && MEMR8(ESI) == (uint8_t)0x2fu) ESI = (uint32_t)(ESI + 1u);\n"),
    # Round 81: achievements keep unlocking with mods on (see the marker text).
    ("0x009299e4",
     '  RECOMP_VA(0x9299e4u);\n  u3300_4 = (uint32_t)(EBP + ((uint32_t)0x8u));\n  ub900_1 = MEMR8(u3300_4);\n',
     '  RECOMP_VA(0x9299e4u);\n  /* LIFT-PATCH 0x009299e4 (round 81): PersistentGameData::SetReadOnly reads its\n     argument here and stores it at [this+1]. That byte is the whole achievement\n     gate: TryUnlock (0x00929a20) tests it first and returns, and past it the\n     next thing it does is record the unlock. The game sets it while mods are\n     loaded, which is why a modded run earns nothing. Read the argument as\n     false: the flag is recorded, the log line still says what happened, and\n     nothing else about the save changes. */\n  u3300_4 = (uint32_t)(EBP + ((uint32_t)0x8u));\n  ub900_1 = ((uint8_t)0x0u);\n'),
    # Round 124: mods and the debug console do not make a new save read-only (see the marker text).
    ("0x00959618",
     '  RECOMP_VA(0x959618u);\n  ubf00_1 = (uint8_t)(!ZF);\n  if (ubf00_1) {\n    goto L_00959622;\n  }\n',
     '  RECOMP_VA(0x959618u);\n  /* LIFT-PATCH 0x00959618 (round 124): this is the game\'s "achievement unlocks\n     are disallowed" (0x009595e0, 17 direct callers, no other call form). Offline\n     it answers yes when a mod is enabled (the call just made, 0x008f8cd0) or the\n     debug console is (Options+0x5c, the byte tested next), unless achievement 4\n     is on the save -- and Game::Start and the other run starts store that answer\n     into the save\'s read-only flag INLINE (0x006f5544 and four more), not through\n     SetReadOnly, so the round-81 patch at 0x009299e4 never saw it. Measured on a\n     new save: the flag is 0 in a plain run and 1 with one mod enabled or with the\n     console enabled, and with it 1 nothing is ever unlocked, counted or recorded,\n     achievement 4 included, so such a save can never leave that state. This port\n     keeps achievements with mods (round 81); the same now holds here, and for\n     the console the page can switch on. The offline answer is no: the exit the\n     function takes when neither is enabled. The netplay branch (0x0095965b) is\n     not touched, and a seeded run or a debug start still makes the save read-only\n     through the other terms of the callers\' test. */\n  goto L_00959652;\n'),
    # Round 52: the save-select screen's EDIT FILE menu (see the marker text).
    ("0x009d9d59",
     '  RECOMP_VA(0x9d9d59u);\n  u43f80_4 = ((uint32_t)0x0u);\n  ESP = (uint32_t)(ESP - ((uint32_t)0x4u));\n  MEMW32(ESP, u43f80_4);\n  RECOMP_VA(0x9d9d5bu);\n  u44180_4 = ((uint32_t)0xb7fb20u);\n  ESP = (uint32_t)(ESP - ((uint32_t)0x4u));\n  MEMW32(ESP, u44180_4);\n  RECOMP_VA(0x9d9d60u);\n  u5280_4 = ((uint32_t)0x2u);\n  MEMW32(EDI, u5280_4);\n',
     '  RECOMP_VA(0x9d9d59u);\n  /* LIFT-PATCH 0x009d9d59 (round 52): the EDIT FILE menu. The confirm on a\n     file in delete mode is about to play "DeleteConfirmationAppear" and set\n     state 2; the page\'s menu opens instead (isaac_editfile_gate), and the\n     engine\'s own prompt runs only once that menu chose Delete. Skipping is\n     the exit the other branches take, with nothing pushed and no register\n     changed; the node build has no page, so the gate always says go. */\n  if (!isaac_editfile_gate(EDI)) {\n    goto L_009da447;\n  }\n  u43f80_4 = ((uint32_t)0x0u);\n  ESP = (uint32_t)(ESP - ((uint32_t)0x4u));\n  MEMW32(ESP, u43f80_4);\n  RECOMP_VA(0x9d9d5bu);\n  u44180_4 = ((uint32_t)0xb7fb20u);\n  ESP = (uint32_t)(ESP - ((uint32_t)0x4u));\n  MEMW32(ESP, u44180_4);\n  RECOMP_VA(0x9d9d60u);\n  u5280_4 = ((uint32_t)0x2u);\n  MEMW32(EDI, u5280_4);\n'),
    ("0x00a2b5c2",
     """  RECOMP_VA(0xa2b5c2u);
L_00a2b5c2: ;
  goto L_00a2b6de;
""",
     """  RECOMP_VA(0xa2b5c2u);
L_00a2b5c2: ;
  /* LIFT-PATCH 0x00a2b5c2: pristine `cmp byte [ebp+0x14], 0; je 0xa2b5e1`
     (80 7d 14 00 74 19). The project's emulator-era patch forced `jmp 0xa2b6de`
     here, skipping the open of every sound source after its construction.
     Both successors live in sub_00a2b5c7 (Ghidra split the tail off as its own
     function), so this is a tail jump through that function's re-entry switch. */
  u24d00_4 = (uint32_t)MEMR8((uint32_t)(EBP + ((uint32_t)0x14u)));
  ZF = (uint8_t)(u24d00_4 == ((uint32_t)0x0u));
  CF = ((uint8_t)0x0u);
  OF = ((uint8_t)0x0u);
  SF = ((uint8_t)0x0u);
  PF = (uint8_t)(ZF ? 0x1u : 0x0u);
  s->EBP = EBP;
  s->ESP = ESP;
  s->FS_OFFSET = FS_OFFSET;
  s->EAX = EAX;
  s->EBX = EBX;
  s->ESI = ESI;
  s->EDI = EDI;
  s->ECX = ECX;
  s->CF = CF;
  s->OF = OF;
  s->SF = SF;
  s->ZF = ZF;
  s->PF = PF;
  recomp_jmp_target = ZF ? 0xa2b5e1u : 0xa2b5c8u; recomp_jmp_pending = 1u; return;
"""),
    # Round 86b: this used to anchor on `RECOMP_VA(0xa2b5c7u);`. Adding the 117
    # code-pointer-only functions (orphan_starts.py) repartitioned the TUs, and
    # 0xa2b5c7 gained an `L_00a2b5c7: ;` label between that line and the body --
    # so the match failed and the build stopped. The anchor is the sbb sequence
    # itself now, which is unmistakable and carries no label of its own; what
    # the lifter emits before it is left alone.
    ("0x00a2b5c8",
     """  u3400_4 = (uint32_t)(EBX + ((uint32_t)0xc985104du));
  u24700_4 = (uint32_t)CF;
  u5280_4 = MEMR32(u3400_4);
  CF = (uint8_t)(u5280_4 < ECX);
  u5280_4 = MEMR32(u3400_4);
  OF = (uint8_t)recomp_sborrow32(u5280_4, ECX);
  u5280_4 = MEMR32(u3400_4);
  u24900_4 = (uint32_t)(u5280_4 - ECX);
  u24980_1 = (uint8_t)(u24900_4 < u24700_4);
  CF = (uint8_t)((CF) | (u24980_1));
  u24a80_1 = (uint8_t)recomp_sborrow32(u24900_4, u24700_4);
  OF = (uint8_t)((OF) ^ (u24a80_1));
  u5280_4 = (uint32_t)(u24900_4 - u24700_4);
  MEMW32(u3400_4, u5280_4);
  u5280_4 = MEMR32(u3400_4);
  SF = (uint8_t)(((int32_t)u5280_4) < ((int32_t)((uint32_t)0x0u)));
  u5280_4 = MEMR32(u3400_4);
  ZF = (uint8_t)(u5280_4 == ((uint32_t)0x0u));
  u5280_4 = MEMR32(u3400_4);
  u24d00_4 = (uint32_t)(u5280_4 & ((uint32_t)0xffu));
  u24d80_1 = (uint8_t)recomp_popcount32(u24d00_4);
  u24e00_1 = (uint8_t)(u24d80_1 & ((uint8_t)0x1u));
  PF = (uint8_t)(u24e00_1 == ((uint8_t)0x0u));
  RECOMP_VA(0xa2b5cdu);
""",
     """  /* LIFT-PATCH 0x00a2b5c8: Ghidra started this orphaned tail one byte early
     (0x19 is the rel8 of the pristine `je` at 0xa2b5c6) and decoded an `sbb`
     that swallowed `mov ecx, [ebp+0x10]; test ecx, ecx`. Re-decoded from
     0xa2b5c8, which sub_00a2b1e0's restored branch enters. */
L_00a2b5c8: ;
  RECOMP_VA(0xa2b5c8u);
  u3300_4 = (uint32_t)(EBP + ((uint32_t)0x10u));
  ECX = MEMR32(u3300_4);
  RECOMP_VA(0xa2b5cbu);
  CF = ((uint8_t)0x0u);
  OF = ((uint8_t)0x0u);
  u57480_4 = (uint32_t)(ECX & ECX);
  SF = (uint8_t)(((int32_t)u57480_4) < ((int32_t)((uint32_t)0x0u)));
  ZF = (uint8_t)(u57480_4 == ((uint32_t)0x0u));
  u24d00_4 = (uint32_t)(u57480_4 & ((uint32_t)0xffu));
  u24d80_1 = (uint8_t)recomp_popcount32(u24d00_4);
  u24e00_1 = (uint8_t)(u24d80_1 & ((uint8_t)0x1u));
  PF = (uint8_t)(u24e00_1 == ((uint8_t)0x0u));
  RECOMP_VA(0xa2b5cdu);
"""),
    ("0x00a2b5c7-reentry",
     """    switch (_rva) {
    case 0x00a2b5ddu: goto L_00a2b5dd;
""",
     """    switch (_rva) {
    case 0x00a2b5c8u: goto L_00a2b5c8;   /* LIFT-PATCH 0x00a2b5c7-reentry */
    case 0x00a2b5e1u: goto L_00a2b5e1;
    case 0x00a2b5ddu: goto L_00a2b5dd;
"""),
    # The dispatcher's index holds function entries and CALL continuations
    # only (mkdispatch.py, call_cont.txt); a block another function jumps
    # INTO must be declared, or the tail jump above dies as "resolves to
    # neither a host shim nor a lifted function" (round 24e, first run).
    # mkdispatch.py treats a RECOMP_VA line carrying this marker as a
    # re-entry block. These two apply on top of the block above, so a fresh
    # lift and an already-patched tree end up identical.
    ("REENTRY 0x00a2b5c8",
     """  RECOMP_VA(0xa2b5c8u);
""",
     """  RECOMP_VA(0xa2b5c8u); /* LIFT-PATCH REENTRY 0x00a2b5c8 */
"""),
    ("REENTRY 0x00a2b5e1",
     """  RECOMP_VA(0xa2b5e1u);
""",
     """  RECOMP_VA(0xa2b5e1u); /* LIFT-PATCH REENTRY 0x00a2b5e1 */
"""),
    # Round 26: the archive mount (0x00a179c0) verifies every entry at mount
    # -- it reads each entry's whole payload through the entry stream in
    # 0x200-byte chunks and folds a checksum (0x00a17cee..0x00a17d8b) before
    # inserting the entry into the hash table at 0x00a17dc1. With the DLC set
    # that is 1.5 GB through the RAM-FS windows before the first frame (~65 s
    # in the debug profile, and every byte of it over HTTP in the browser).
    # The archives are verified offline (scripts/recomp/assets), so the
    # runtime skips the pass unless ISAAC_ARCHIVE_VERIFY=1: the skip does
    # what the skipped instructions would have left behind for 0x00a17dc1 --
    # the memset's cdecl purge (`add esp, 0xc` at 0x00a17cf4) and
    # `mov edi, [ebp-0xe6c]` (0x00a17d91, the entry record).
    # Round 26 diagnostic (ISAAC_PROBE=1 only): the .sta loader (0x00a26f20)
    # reads the whole stream into a NUL-terminated buffer, then parses it.
    # With the resources/ root back the table comes from afterbirthp.a and the
    # parse returns 0 although the offline decoder yields the loose file
    # byte-for-byte. Print the buffer's head and tail right after the
    # terminator is written (0x00a26fac), buffer at [ebp-0x10090], size in esi.
    ("0x00a26fb0-probe",
     """  RECOMP_VA(0xa26fb0u);
  uba00_4 = MEMR32(EDI);
""",
     """  RECOMP_VA(0xa26fb0u);
  { /* LIFT-PATCH 0x00a26fb0-probe */
    extern int isaac_probe_on(void);
    extern void isaac_probe_str(uint32_t tag, const char *label, uint32_t p);
    extern void isaac_probe_hit(uint32_t tag, uint32_t a, uint32_t b, uint32_t c);
    if (isaac_probe_on()) {
      uint32_t b_ = MEMR32((uint32_t)(EBP + ((uint32_t)0xfffefe70u)));
      isaac_probe_hit(0xa26fb0u, b_, ESI, MEMR32(b_));
      isaac_probe_str(0xa26fb0u, "sta buffer head", b_);
      isaac_probe_str(0xa26fb1u, "sta buffer tail", (uint32_t)(b_ + ESI - 48u));
    } }
  uba00_4 = MEMR32(EDI);
"""),
    # ... and the stream object itself (edi): its address, vtable and read
    # position, to see whether it overlaps the buffer.
    # After the .sta parse: the parser's error message (a static string in
    # [0xc7de4c], NULL when the parse succeeded) and the cursor it stopped at
    # (the callee-cleaned argument slot, still intact below ESP), as an offset
    # into the buffer (esi) with the 64 bytes before it.
    ("0x00a26fe0-probe",
     """L_00a26fe0: ;
  RECOMP_VA(0xa26fe0u);
  EAX = MEMR32(0xc7de4cu);
""",
     """L_00a26fe0: ;
  RECOMP_VA(0xa26fe0u);
  EAX = MEMR32(0xc7de4cu);
  { /* LIFT-PATCH 0x00a26fe0-probe */
    extern int isaac_probe_on(void);
    extern void isaac_probe_str(uint32_t tag, const char *label, uint32_t p);
    extern void isaac_probe_hit(uint32_t tag, uint32_t a, uint32_t b, uint32_t c);
    if (isaac_probe_on()) {
      uint32_t cur_ = MEMR32((uint32_t)(ESP - 4u));
      isaac_probe_hit(0xa26fe0u, EAX, cur_, (uint32_t)(cur_ - ESI));
      if (EAX) isaac_probe_str(0xa26fe0u, "sta parse error", EAX);
      isaac_probe_str(0xa26fe1u, "sta cursor-64", cur_ > ESI + 64u ? cur_ - 64u : ESI);
    } }
"""),
    # The 0x00a26fb0 probe read [ebp-0x10190] (a typo for the buffer's slot
    # [ebp-0x10090]) and showed a spilled stream pointer as "the buffer";
    # this corrects the slot in the applied text.
    ("0x00a26fb0-probe-fix",
     """      uint32_t b_ = MEMR32((uint32_t)(EBP + ((uint32_t)0xfffefe70u)));
""",
     """      uint32_t b_ = MEMR32((uint32_t)(EBP + ((uint32_t)0xfffeff70u)));   /* LIFT-PATCH 0x00a26fb0-probe-fix: [ebp-0x10090] */
"""),
    ("0x00a26fb0-probe2",
     """      isaac_probe_str(0xa26fb1u, "sta buffer tail", (uint32_t)(b_ + ESI - 48u));
""",
     """      isaac_probe_str(0xa26fb1u, "sta buffer tail", (uint32_t)(b_ + ESI - 48u));
      isaac_probe_hit(0xa26fb2u, EDI, MEMR32(EDI), MEMR32((uint32_t)(EDI + 0x18u)));   /* LIFT-PATCH 0x00a26fb0-probe2: stream, vtable, pos */
      { uint32_t q_; for (q_ = 0u; q_ < 48u; q_ += 12u)
          isaac_probe_hit(0xa26fb3u, MEMR32(b_ + q_), MEMR32(b_ + q_ + 4u), MEMR32(b_ + q_ + 8u));
        for (q_ = 0u; q_ < 48u; q_ += 12u)
          isaac_probe_hit(0xa26fb4u, MEMR32(EDI + q_), MEMR32(EDI + q_ + 4u), MEMR32(EDI + q_ + 8u)); }
"""),
    ("0x00a17cee",
     """L_00a17cee: ;
  RECOMP_VA(0xa17ceeu);
  u3400_4 = (uint32_t)(EBP + ((uint32_t)0xfffff1c8u));
""",
     """L_00a17cee: ;
  RECOMP_VA(0xa17ceeu);
  /* LIFT-PATCH 0x00a17cee: skip the mount's per-entry checksum pass unless
     ISAAC_ARCHIVE_VERIFY=1 (host_shims_fs.c). Leaves esp and edi as
     0x00a17dc1 expects them. */
  { extern int isaac_archive_verify_on(void);
    if (!isaac_archive_verify_on()) {
      ESP = (uint32_t)(ESP + ((uint32_t)0xcu));
      EDI = MEMR32((uint32_t)(EBP + ((uint32_t)0xfffff194u)));
      goto L_00a17dc1;
    } }
  u3400_4 = (uint32_t)(EBP + ((uint32_t)0xfffff1c8u));
"""),
    # Round 98: a sound sample's PCM is read when it is first played
    # (host_snd_lazy.c). KAGE::Sound::SampleSourceWav's loader 0x00a7b6a0:
    # pass 1 (0x00a9f630, header only) sizes the data chunk into [ebp-0x30],
    # 0x00a230b0 allocates it into [edi+0x50], pass 2 (0x00a7b7f6) reads the
    # PCM. The parser stores the fmt chunk and the size in either mode and
    # only skips the read; every shipped WAV has its fmt before its data.
    ("0x00a7b7f0",
     "  RECOMP_VA(0xa7b7f0u);\n  u43f80_4 = ((uint32_t)0x0u);\n",
     """  RECOMP_VA(0xa7b7f0u);
  /* LIFT-PATCH 0x00a7b7f0 (round 98): pass 2's header-only flag. 1 when the
     buffer is recorded to be filled on its first alBufferData; 0 (the PCM is
     read now) when lazy samples are off, in a fill, or not recorded. */
  { extern uint32_t isaac_snd_lazy_begin(uint32_t this_va, uint32_t path_va, uint32_t size);
    u43f80_4 = isaac_snd_lazy_begin(EDI, EBX, MEMR32((uint32_t)(EBP + ((uint32_t)0xffffffd0u)))); }
"""),
    ("0x00a7b7dc",
     "  RECOMP_VA(0xa7b7dcu);\n  ESP = (uint32_t)(ESP - ((uint32_t)0x4u));\n  MEMW32(ESP, ((uint32_t)0xa7b7e1u));\n",
     """  RECOMP_VA(0xa7b7dcu);
  /* LIFT-PATCH 0x00a7b7dc (round 98): in a fill the buffer is the one
     recorded at load. 0x00a230b0 is stdcall (ret 8): its two arguments are
     popped as the call would have. */
  { extern uint32_t isaac_snd_fill_target(void);
    if (isaac_snd_fill_target()) {
      EAX = isaac_snd_fill_target();
      ESP = (uint32_t)(ESP + ((uint32_t)0x8u));
      goto L_00a7b7e1;
    } }
  ESP = (uint32_t)(ESP - ((uint32_t)0x4u));
  MEMW32(ESP, ((uint32_t)0xa7b7e1u));
"""),
    ("0x00a7b806",
     "L_00a7b806: ;\n  RECOMP_VA(0xa7b806u);\n",
     """L_00a7b806: ;
  RECOMP_VA(0xa7b806u);
  /* LIFT-PATCH 0x00a7b806 (round 98): a fill returns once pass 2 has read
     the PCM and the stream is deleted. The sample objects using the buffer
     already hold its shared record; nothing after this is for a fill. */
  { extern uint32_t isaac_snd_fill_target(void);
    if (isaac_snd_fill_target()) goto L_00a7b81c; }
"""),
    # Issue #31: GameState::Load (0x009cc1a0) ignores the bool return of
    # ItemPool::LoadState (0x009ce720) at 0x009cda14. When a mod that added
    # custom collectibles or trinkets is later disabled, ItemPool::LoadState
    # returns false early leaving the file cursor mid-stream inside ItemPool's
    # 0x01 availability bytes; GameState::Load kept reading from the wrong
    # offset (0x01010101 -> 33.7M freads to EOF), then ReadVectorU32
    # (0x009d8580) passed an uninitialized stack pointer (0x19feabd8) to
    # std::vector::resize -> operator new(1.62 GiB) -> NULL ->
    # _invalid_parameter_noinfo_noreturn, permanently hard-locking the save.
    # Propagate the false returns of ItemPool::LoadState, RoomSaveState::Load,
    # and RerunState::Load's PlayerSaveState::Load, and validate vector counts
    # + 4-byte read results so corrupt/modded run saves cleanly fail load
    # (preserving persistentgamedata*.dat).
    ("0x009cda19",
     "L_009cda19: ;\n  RECOMP_VA(0x9cda19u);\n  uba00_4 = MEMR32(ESI);\n",
     """L_009cda19: ;
  RECOMP_VA(0x9cda19u);
  /* LIFT-PATCH 0x009cda19 (issue #31): ItemPool::LoadState (0x009ce720)
     returns false on collectible/trinket count mismatch (disabled content mod).
     Propagate failure cleanly instead of reading from a misaligned stream. */
  if ((EAX & 0xffu) == 0u) {
    isaac_gamestate_load_reject(0x009cda19u, "ItemPool::LoadState");
    goto L_009cc342;
  }
  uba00_4 = MEMR32(ESI);
"""),
    ("0x009ce344",
     "L_009ce344: ;\n  RECOMP_VA(0x9ce344u);\n  u3400_4 = (uint32_t)(EBP + ((uint32_t)0xfffff97bu));\n",
     """L_009ce344: ;
  RECOMP_VA(0x9ce344u);
  /* LIFT-PATCH 0x009ce344 (issue #31): propagate RoomSaveState::Load failure. */
  if ((EAX & 0xffu) == 0u) {
    isaac_gamestate_load_reject(0x009ce344u, "RoomSaveState::Load");
    goto L_009cc342;
  }
  u3400_4 = (uint32_t)(EBP + ((uint32_t)0xfffff97bu));
"""),
    ("0x009ce3d3",
     "L_009ce3d3: ;\n  RECOMP_VA(0x9ce3d3u);\n  u3400_4 = (uint32_t)(EBP + ((uint32_t)0xfffff97bu));\n",
     """L_009ce3d3: ;
  RECOMP_VA(0x9ce3d3u);
  /* LIFT-PATCH 0x009ce3d3 (issue #31): propagate RoomSaveState::Load failure. */
  if ((EAX & 0xffu) == 0u) {
    isaac_gamestate_load_reject(0x009ce3d3u, "RoomSaveState::Load");
    goto L_009cc342;
  }
  u3400_4 = (uint32_t)(EBP + ((uint32_t)0xfffff97bu));
"""),
    ("0x009cdd58",
     "L_009cdd58: ;\n  RECOMP_VA(0x9cdd58u);\n  u3400_4 = (uint32_t)(EBP + ((uint32_t)0xfffff980u));\n",
     """L_009cdd58: ;
  RECOMP_VA(0x9cdd58u);
  /* LIFT-PATCH 0x009cdd58 (issue #31): guard GameState::Load vector<pair> count
     against EOF or corrupt/misaligned counts before 0x009d88a0 resize + loop. */
  if (!isaac_gamestate_count_ok(0x009cdd58u, EAX, MEMR32((uint32_t)(EBP + ((uint32_t)0xfffff980u))), 8u)) {
    goto L_009cc342;
  }
  u3400_4 = (uint32_t)(EBP + ((uint32_t)0xfffff980u));
"""),
    ("0x009ce781",
     "L_009ce781: ;\n  RECOMP_VA(0x9ce781u);\n  u3300_4 = (uint32_t)(EBP + ((uint32_t)0xffffffe8u));\n",
     """L_009ce781: ;
  RECOMP_VA(0x9ce781u);
  /* LIFT-PATCH 0x009ce781 (issue #31): guard ItemPool::LoadState pool-weights
     vector count against EOF (uninitialized [ebp-0x18]) or corrupt count. */
  if (!isaac_gamestate_count_ok(0x009ce781u, EAX, MEMR32((uint32_t)(EBP + ((uint32_t)0xffffffe8u))), 4u)) {
    goto L_009cec69;
  }
  u3300_4 = (uint32_t)(EBP + ((uint32_t)0xffffffe8u));
"""),
    ("0x009d8096",
     "  RECOMP_VA(0x9d8096u);\n  CF = ((uint8_t)0x0u);\n",
     """L_009d8096: ;
  /* LIFT-PATCH 0x009d8096 (issue #31): clean false-return target for RerunState::Load. */
  RECOMP_VA(0x9d8096u);
  CF = ((uint8_t)0x0u);
"""),
    ("0x009d8070",
     "L_009d8070: ;\n  RECOMP_VA(0x9d8070u);\n  goto L_009d810d;\n",
     """L_009d8070: ;
  RECOMP_VA(0x9d8070u);
  /* LIFT-PATCH 0x009d8070 (issue #31): propagate PlayerSaveState::Load failure in RerunState::Load. */
  if ((EAX & 0xffu) == 0u) {
    isaac_gamestate_load_reject(0x009d8070u, "PlayerSaveState::Load");
    goto L_009d8096;
  }
  goto L_009d810d;
"""),
    ("0x009d80f8",
     "L_009d80f8: ;\n  RECOMP_VA(0x9d80f8u);\n  u3300_4 = (uint32_t)(EBP + ((uint32_t)0xffffffc8u));\n",
     """L_009d80f8: ;
  RECOMP_VA(0x9d80f8u);
  /* LIFT-PATCH 0x009d80f8 (issue #31): propagate PlayerSaveState::Load failure in RerunState::Load. */
  if ((EAX & 0xffu) == 0u) {
    isaac_gamestate_load_reject(0x009d80f8u, "PlayerSaveState::Load");
    goto L_009d8096;
  }
  u3300_4 = (uint32_t)(EBP + ((uint32_t)0xffffffc8u));
"""),
    ("0x009d859c",
     "L_009d859c: ;\n  RECOMP_VA(0x9d859cu);\n  u3300_4 = (uint32_t)(EBP + ((uint32_t)0xfffffffcu));\n",
     """L_009d859c: ;
  RECOMP_VA(0x9d859cu);
  /* LIFT-PATCH 0x009d859c (issue #31): ReadVectorU32 leaves [ebp-4] uninitialized
     on EOF (holding a stale guest stack pointer such as 0x19feabd8) and never
     checks count before std::vector<u32>::resize. Clamp bogus/EOF counts to 0 so
     resize succeeds cleanly and the final checksum/EOF check rejects the save. */
  if (!isaac_gamestate_count_ok(0x009d859cu, EAX, MEMR32((uint32_t)(EBP + ((uint32_t)0xfffffffcu))), 4u)) {
    MEMW32((uint32_t)(EBP + ((uint32_t)0xfffffffcu)), 0u);
  }
  u3300_4 = (uint32_t)(EBP + ((uint32_t)0xfffffffcu));
"""),
    # ---- Release 30 Wave 3 block patches ------------------------------------
    # Vertex packer pixel-snap (0x00a6758a..0x00a676f3 inside 0x00a671b0):
    # replaces 4-8 indirect roundf calls + x87 fdiv/fstp with native C roundf.
    ("0x00a6758a",
     "  RECOMP_VA(0xa6758au);\nL_00a6758a: ;\n  u5280_4 = MEMR32(ESI);\n",
     """  RECOMP_VA(0xa6758au);
L_00a6758a: ;
  /* LIFT-PATCH 0x00a6758a (R30 Wave 3): native C quad pixel-snap (host_fastpath.c). */
  if (isaac_fastpath_mode() == 1) {
    extern void isaac_fast_entity_quad_snap(uint32_t, uint32_t, uint32_t);
    isaac_fast_entity_quad_snap(ESI, MEMR32((uint32_t)(EBP - 0x14u)), MEMR32((uint32_t)(EBP - 0x18u)));
    goto L_00a676f3;
  }
  u5280_4 = MEMR32(ESI);
"""),
    # EntityList::Add render-Z sorted insertion scan (0x004185a6..0x004185d4):
    # hoists new_ent->GetRenderZ() out of the O(N) loop and calls C directly.
    ("0x004185a6",
     "  RECOMP_VA(0x4185a6u);\n  u3300_4 = (uint32_t)(ESI + ((uint32_t)0x5cu));\n",
     """  RECOMP_VA(0x4185a6u);
  /* LIFT-PATCH 0x004185a6 (R30 Wave 3): C render-Z insertion scan (host_fastpath.c). */
  if (isaac_fastpath_mode() == 1) {
    extern int isaac_fast_entitylist_find_z_slot(uint32_t, uint32_t, uint32_t *);
    uint32_t zslot_ = 0u;
    if (isaac_fast_entitylist_find_z_slot(ESI, EBX, &zslot_)) {
      EDI = zslot_;
      MEMW32((uint32_t)(EBP + 8u), zslot_);
      goto L_004185d4;
    }
  }
  u3300_4 = (uint32_t)(ESI + ((uint32_t)0x5cu));
"""),
    # EntityList::QueryRadius (0x0041a790) & QueryType (0x0041af60) dead debug
    # profiler timer (accumulates into 0x00c79c48, only printed in ~EntityList).
    ("0x0041a855",
     "  RECOMP_VA(0x41a855u);\n  CF = ((uint8_t)0x0u);\n",
     """L_0041a855: ;
  /* LIFT-PATCH 0x0041a855 (R30 Wave 3): landing pad after QueryRadius start timer. */
  RECOMP_VA(0x41a855u);
  CF = ((uint8_t)0x0u);
"""),
    ("0x0041a7ce",
     "  RECOMP_VA(0x41a7ceu);\n  ESP = (uint32_t)(ESP - ((uint32_t)0x4u));\n  MEMW32(ESP, ((uint32_t)0x41a7d3u));\n",
     """  RECOMP_VA(0x41a7ceu);
  /* LIFT-PATCH 0x0041a7ce (R30 Wave 3): skip QueryRadius start debug timer (0xc79c48). */
  if (isaac_fastpath_mode() == 1) {
    uint32_t r_ = MEMR32((uint32_t)(EBP - 0x14u));
    EBX = MEMR32((uint32_t)(EBP - 0x28u));
    ESI = MEMR32((uint32_t)(EBP + 0xcu));
    MEMW32((uint32_t)(EBP - 0x2cu), r_);
    MEMW32((uint32_t)(EBP - 0x28u), r_);
    MEMW32((uint32_t)(EBX + 0x7cu), 0u);
    EDI = (uint32_t)(EBX + 0x70u);
    EAX = MEMR32((uint32_t)(EBP + 0x10u));
    goto L_0041a855;
  }
  ESP = (uint32_t)(ESP - ((uint32_t)0x4u));
  MEMW32(ESP, ((uint32_t)0x41a7d3u));
"""),
    ("0x0041ab37",
     "  RECOMP_VA(0x41ab37u);\n  u3300_4 = (uint32_t)(EBP + ((uint32_t)0xfffffff4u));\n",
     """L_0041ab37: ;
  /* LIFT-PATCH 0x0041ab37 (R30 Wave 3): landing pad after QueryRadius end timer. */
  RECOMP_VA(0x41ab37u);
  u3300_4 = (uint32_t)(EBP + ((uint32_t)0xfffffff4u));
"""),
    ("0x0041aabe",
     "  RECOMP_VA(0x41aabeu);\n  ESP = (uint32_t)(ESP - ((uint32_t)0x4u));\n  MEMW32(ESP, ((uint32_t)0x41aac3u));\n",
     """  RECOMP_VA(0x41aabeu);
  /* LIFT-PATCH 0x0041aabe (R30 Wave 3): skip QueryRadius end debug timer (0xc79c48). */
  if (isaac_fastpath_mode() == 1) {
    EAX = MEMR32((uint32_t)(EBP + 8u));
    goto L_0041ab37;
  }
  ESP = (uint32_t)(ESP - ((uint32_t)0x4u));
  MEMW32(ESP, ((uint32_t)0x41aac3u));
"""),
    ("0x0041b142",
     "  RECOMP_VA(0x41b142u);\n  if (ZF) {\n",
     """L_0041b142: ;
  /* LIFT-PATCH 0x0041b142 (R30 Wave 3): landing pad after QueryType start timer. */
  RECOMP_VA(0x41b142u);
  if (ZF) {
"""),
    ("0x0041b0b9",
     "  RECOMP_VA(0x41b0b9u);\nL_0041b0b9: ;\n  ESP = (uint32_t)(ESP - ((uint32_t)0x4u));\n  MEMW32(ESP, ((uint32_t)0x41b0beu));\n",
     """  RECOMP_VA(0x41b0b9u);
L_0041b0b9: ;
  /* LIFT-PATCH 0x0041b0b9 (R30 Wave 3): skip QueryType start debug timer (0xc79c48). */
  if (isaac_fastpath_mode() == 1) {
    EDX = MEMR32((uint32_t)(EBP + 0x10u));
    MEMW32((uint32_t)(EBP - 0x40u), EDX);
    EBX = MEMR32((uint32_t)(EBP + 0x14u));
    ECX = MEMR32((uint32_t)(EBP + 0xcu));
    MEMW32((uint32_t)(EBP - 0x44u), ECX);
    MEMW32((uint32_t)(EBP - 0x3cu), EBX);
    ZF = (uint8_t)(MEMR8((uint32_t)(EBP + 0x18u)) == 0u);
    goto L_0041b142;
  }
  ESP = (uint32_t)(ESP - ((uint32_t)0x4u));
  MEMW32(ESP, ((uint32_t)0x41b0beu));
"""),
    ("0x0041b4a3",
     "  RECOMP_VA(0x41b4a3u);\n  u3300_4 = (uint32_t)(EBP + ((uint32_t)0xffffffd8u));\n",
     """L_0041b4a3: ;
  /* LIFT-PATCH 0x0041b4a3 (R30 Wave 3): landing pad after QueryType end timer. */
  RECOMP_VA(0x41b4a3u);
  u3300_4 = (uint32_t)(EBP + ((uint32_t)0xffffffd8u));
"""),
    ("0x0041b418",
     "  RECOMP_VA(0x41b418u);\nL_0041b418: ;\n  ESP = (uint32_t)(ESP - ((uint32_t)0x4u));\n  MEMW32(ESP, ((uint32_t)0x41b41du));\n",
     """  RECOMP_VA(0x41b418u);
L_0041b418: ;
  /* LIFT-PATCH 0x0041b418 (R30 Wave 3): skip QueryType end debug timer (0xc79c48). */
  if (isaac_fastpath_mode() == 1) {
    ESI = MEMR32((uint32_t)(EBP + 8u));
    MEMW8(ESI, 1u);
    MEMW32((uint32_t)(ESI + 8u), MEMR32((uint32_t)(EBP - 0x20u)));
    EAX = MEMR32((uint32_t)(EBP + 0xcu));
    MEMW32((uint32_t)(ESI + 0xcu), EAX);
    ECX = MEMR32((uint32_t)(EBP - 0x24u));
    goto L_0041b4a3;
  }
  ESP = (uint32_t)(ESP - ((uint32_t)0x4u));
  MEMW32(ESP, ((uint32_t)0x41b41du));
"""),
    # ---- Release 31 block patches -------------------------------------------
    # Resource lookup (0x0040db90) dead debug profiler timer (accumulates into
    # 0x00c79c40..0x00c79c44, only read by destructor 0x006f4170 on exit).
    ("0x0040dc97",
     "  RECOMP_VA(0x40dc97u);\n  ECX = MEMR32(0xc798bcu);\n",
     """L_0040dc97: ;
  /* LIFT-PATCH 0x0040dc97 (R31): landing pad after 0x0040db90 start debug timer. */
  RECOMP_VA(0x40dc97u);
  ECX = MEMR32(0xc798bcu);
"""),
    ("0x0040dbed",
     "  RECOMP_VA(0x40dbedu);\n  ESP = (uint32_t)(ESP - ((uint32_t)0x4u));\n  MEMW32(ESP, ((uint32_t)0x40dbf2u));\n",
     """  RECOMP_VA(0x40dbedu);
  /* LIFT-PATCH 0x0040dbed (R31): skip 0x0040db90 start debug timer (0xc79c40). */
  if (isaac_fastpath_mode() == 1) {
    EDI = MEMR32(0xc798b8u);
    MEMW32((uint32_t)(EBP + ((uint32_t)0xfffffedcu)), 0u);
    goto L_0040dc97;
  }
  ESP = (uint32_t)(ESP - ((uint32_t)0x4u));
  MEMW32(ESP, ((uint32_t)0x40dbf2u));
"""),
    ("0x0040e036",
     "  RECOMP_VA(0x40e036u);\nL_0040e036: ;\n  ESP = (uint32_t)(ESP - ((uint32_t)0x4u));\n  MEMW32(ESP, ((uint32_t)0x40e03bu));\n",
     """  RECOMP_VA(0x40e036u);
L_0040e036: ;
  /* LIFT-PATCH 0x0040e036 (R31): skip 0x0040db90 end debug timer (0xc79c40). */
  if (isaac_fastpath_mode() == 1) {
    goto L_0040e0e2;
  }
  ESP = (uint32_t)(ESP - ((uint32_t)0x4u));
  MEMW32(ESP, ((uint32_t)0x40e03bu));
"""),
    # ---- Release 43 block patches (issue #53) -------------------------------
    # ModManager::LoadShaders (0x008f4a30) initializes each parsed mod shader's
    # render-target Image SmartPointer ([shader+0x68]) to NULL via 0x00709150,
    # and only 0x008f7c40 allocates it. Two of its four callers -- Lua reset
    # (0x008f8c00) and the Mods-menu reset path (0x009b23a0) -- never call
    # 0x008f7c40 (nor set game+0x26534 = 1). Then on the next rendered frame:
    # 0x008f7420 pushes NULL (safe: 0x00a18300 checks for NULL), and 0x008f74c0
    # pops it and calls [ecx]->vtable+0x14 with ecx == 0 -> indirect call to
    # 0x00000000 from 0x008f7688.
    # Fix at all three points: create missing shader RTs right after
    # 0x008f4a30 in 0x008f8c00 and 0x009b23a0, lazily before 0x008f7420 pushes
    # RTs, and guard the virtual call in 0x008f74c0 (callee 0x00a128f0 is ret 0xc).
    ("0x008f742e",
     "  RECOMP_VA(0x8f742eu);\n  uba00_4 = MEMR32(EAX);\n  EDI = uba00_4;\n",
     """  RECOMP_VA(0x8f742eu);
  /* LIFT-PATCH 0x008f742e (issue #53): lazily allocate missing mod shader RT images via 0x008f7c40 before pushing RTs. */
  if (EAX != 0u && MEMR32(0xc79110u) != 0u && MEMR32(0xc79114u) != 0u) {
    uint32_t _m_it = MEMR32(EAX);
    uint32_t _m_end = MEMR32((uint32_t)(EAX + 4u));
    int _need_rt = 0;
    while (_m_it != 0u && _m_it != _m_end && !_need_rt) {
      uint32_t _mod = MEMR32(_m_it);
      if (_mod != 0u && MEMR8((uint32_t)(_mod + 0xfdu)) != 0u) {
        uint32_t _head = MEMR32((uint32_t)(_mod + 0xe4u));
        uint32_t _node = _head ? MEMR32(_head) : 0u;
        while (_node != 0u && _node != _head) {
          uint32_t _sh = MEMR32((uint32_t)(_node + 8u));
          if (_sh != 0u && MEMR32((uint32_t)(_sh + 0x68u)) == 0u) {
            _need_rt = 1;
            break;
          }
          _node = MEMR32(_node);
        }
      }
      _m_it = (uint32_t)(_m_it + 4u);
    }
    if (_need_rt) {
      extern void sub_008f7c40(CpuState *restrict);
      uint32_t _mod_mgr = EAX;
      ESP = (uint32_t)(ESP - ((uint32_t)0x4u));
      MEMW32(ESP, ((uint32_t)0x8f742eu));
      s->EBP = EBP;
      s->ESP = ESP;
      s->ECX = _mod_mgr;
      s->EAX = _mod_mgr;
      s->EBX = EBX;
      s->ESI = ESI;
      s->EDI = EDI;
      s->EDX = EDX;
      sub_008f7c40(s); if (recomp_jmp_pending) recomp_run_pending(s);
      EBP = s->EBP;
      ESP = s->ESP;
      ECX = s->ECX;
      EBX = s->EBX;
      ESI = s->ESI;
      EDI = s->EDI;
      EDX = s->EDX;
      EAX = _mod_mgr;
    }
  }
  uba00_4 = MEMR32(EAX);
  EDI = uba00_4;
"""),
    ("0x008f7681",
     "  RECOMP_VA(0x8f7681u);\n  uba00_4 = MEMR32(ECX);\n  EAX = uba00_4;\n",
     """  RECOMP_VA(0x8f7681u);
  /* LIFT-PATCH 0x008f7681 (issue #53): never indirect-call through a NULL shader RT image; 0x00a128f0 is ret 0xc. */
  if (ECX == 0u) {
    ESP = (uint32_t)(ESP + ((uint32_t)0xcu));
    EAX = 0u;
    goto L_008f7688;
  }
  uba00_4 = MEMR32(ECX);
  EAX = uba00_4;
"""),
    ("0x008f8c55",
     "L_008f8c55: ;\n  RECOMP_VA(0x8f8c55u);\n  ESP = (uint32_t)(ESP - ((uint32_t)0x4u));\n  MEMW32(ESP, ((uint32_t)0x8f8c5au));\n",
     """L_008f8c55: ;
  RECOMP_VA(0x8f8c55u);
  /* LIFT-PATCH 0x008f8c55 (issue #53): allocate mod shader RT images after Lua reset reloads shaders.xml (0x008f4a30). */
  if (EDI != 0u && MEMR32(0xc79110u) != 0u && MEMR32(0xc79114u) != 0u) {
    extern void sub_008f7c40(CpuState *restrict);
    ESP = (uint32_t)(ESP - ((uint32_t)0x4u));
    MEMW32(ESP, ((uint32_t)0x8f8c55u));
    s->ECX = EDI;
    s->ESP = ESP;
    s->ESI = ESI;
    s->EDI = EDI;
    s->EAX = EAX;
    sub_008f7c40(s); if (recomp_jmp_pending) recomp_run_pending(s);
    ECX = s->ECX;
    ESP = s->ESP;
    ESI = s->ESI;
    EDI = s->EDI;
    EAX = s->EAX;
  }
  ESP = (uint32_t)(ESP - ((uint32_t)0x4u));
  MEMW32(ESP, ((uint32_t)0x8f8c5au));
"""),
    ("0x009b24fa",
     "L_009b24fa: ;\n  RECOMP_VA(0x9b24fau);\n  ESP = (uint32_t)(ESP - ((uint32_t)0x4u));\n  MEMW32(ESP, ((uint32_t)0x9b24ffu));\n",
     """L_009b24fa: ;
  RECOMP_VA(0x9b24fau);
  /* LIFT-PATCH 0x009b24fa (issue #53): allocate mod shader RT images after Mods-menu reset reloads shaders.xml (0x008f4a30). */
  if (ESI != 0u && MEMR32(0xc79110u) != 0u && MEMR32(0xc79114u) != 0u) {
    extern void sub_008f7c40(CpuState *restrict);
    ESP = (uint32_t)(ESP - ((uint32_t)0x4u));
    MEMW32(ESP, ((uint32_t)0x9b24fau));
    s->EBP = EBP;
    s->ESP = ESP;
    s->EAX = EAX;
    s->EBX = EBX;
    s->ESI = ESI;
    s->EDI = EDI;
    s->ECX = ESI;
    s->EDX = EDX;
    sub_008f7c40(s); if (recomp_jmp_pending) recomp_run_pending(s);
    EBP = s->EBP;
    ESP = s->ESP;
    EAX = s->EAX;
    EBX = s->EBX;
    ESI = s->ESI;
    EDI = s->EDI;
    ECX = s->ECX;
    EDX = s->EDX;
  }
  ESP = (uint32_t)(ESP - ((uint32_t)0x4u));
  MEMW32(ESP, ((uint32_t)0x9b24ffu));
"""),
]


def apply_block_patches(lift_dir: Path, check_only: bool = False) -> list[Path]:
    """Apply BLOCK_PATCHES (idempotent: the marker in the new text). Returns the
    TUs modified. A missing old text with no marker present is fatal -- a
    re-lift that changed the block must be re-read, not silently skipped."""
    touched: list[Path] = []
    tus = sorted(lift_dir.glob("lifted_*.c"))
    for marker, old, new in BLOCK_PATCHES:
        tag = "LIFT-PATCH %s" % marker
        if tag not in new:
            raise SystemExit("block patch %s: new text lacks its marker" % marker)
        hit = None
        for tu in tus:
            text = tu.read_text(encoding="utf-8")
            if tag in text:
                hit = (tu, None)
                break
            crlf = "\r\n" in text
            old_t = old.replace("\n", "\r\n") if crlf else old
            if old_t in text:
                hit = (tu, (text, old_t, new.replace("\n", "\r\n") if crlf else new))
                break
        if hit is None:
            raise SystemExit("block patch %s: old text not found in any TU of %s" % (marker, lift_dir))
        tu, todo = hit
        if todo is None:
            print("block-patch %s: already applied in %s" % (marker, tu.name))
            continue
        text, old_t, new_t = todo
        if text.count(old_t) != 1:
            raise SystemExit("block patch %s: old text occurs %d times in %s" % (marker, text.count(old_t), tu.name))
        if check_only:
            touched.append(tu)
            continue
        tu.write_text(text.replace(old_t, new_t, 1), encoding="utf-8", newline="")
        print("block-patch %s: applied in %s" % (marker, tu.name))
        touched.append(tu)
    return touched
# --- baked host-import stack purges to correct ---------------------------
# The lifter bakes each direct host-import call's stack purge INTO THE CALLER
# at lift time, read from the shim table: `imp_X(s); s->EIP = MEMR32(s->ESP);
# s->ESP += 4u + <purge>u;`. When a purge is corrected in gen_shims.py after
# the lift (the push-count sweep miscounts __thiscall ctors whose args are set
# inline at the caller), the baked value is stale and the caller over- or
# under-pops -- corrupting the guest stack for the NEXT call. Re-lifting the
# whole image to change a 4-byte constant per call site is wasteful, so
# build_boot.py rewrites the baked constant in place, per call site, and drops
# the touched TU's object.
#
# Each entry: imp_ C identifier -> (wrong baked purge, correct purge). Verify a
# value with `pequery.py`/the decorated name (bytes popped by the callee's ret;
# 0 for a @@XZ no-arg thiscall; 4 per pointer/int/bool arg). Measured wrong
# values come from output/recomp/host/shim-table.json BEFORE the gen_shims fix.
PURGE_PATCHES: dict[str, tuple[int, int]] = {
    # __thiscall msvcp140 ctors: the sweep counted the caller's inlined arg
    # setup as pushes (boot round 10, recomp-architecture.md).
    "imp_msvcp140____0__basic_ios_DU__char_traits_D_std___std__IAE_XZ": (32, 0),
    # Round 10b mis-curated these two as the decorated-name sum and patched the
    # (correct) measured 8 / 12 down to 4 / 8; constructors of classes with a
    # virtual base pop a hidden trailing `most_derived` int as well. These
    # entries undo that on a tree lifted before the correction (a fresh lift
    # bakes 8 / 12 from gen_shims.py and matches nothing here).
    "imp_msvcp140____0__basic_iostream_DU__char_traits_D_std___std__QAE_PAV__basic_streambuf_DU__char_traits_D_std___1__Z": (4, 8),
    "imp_msvcp140____0__basic_ostream_DU__char_traits_D_std___std__QAE_PAV__basic_streambuf_DU__char_traits_D_std___1__N_Z": (8, 12),
    "imp_msvcp140____0_Lockit_std__QAE_H_Z": (36, 4),
    "imp_msvcp140___widen___basic_ios_DU__char_traits_D_std___std__QBEDD_Z": (12, 4),
}


# --- host fastpath wrappers ---------------------------------------------
# The boot profile (recomp-architecture.md §21.12) is dominated by three
# deterministic leaf functions: libpng's row unfilter (37%), zlib's adler32
# (8.7%) and the engine's texture premultiply (8%). host_fastpath.c
# re-implements them exactly on guest memory. Rather than replace the lifted
# bodies, each is RENAMED to sub_X__lifted and a wrapper sub_X takes its
# place: it runs the host version (default), the lifted one (ISAAC_FASTPATH=0)
# or both with a byte compare of the touched range (ISAAC_FASTPATH_VERIFY=1),
# so the equivalence is measured on the game's own data, not assumed.
# Each entry: va -> wrapper body text; the wrapper owns the callee's ret.
WRAP_PATCHES: dict[int, str] = {
    # 0x00a14c00: native unchanged-value exit only. Every change, missing slot
    # and invalid type keeps the original allocation/version/snapshot path.
    # Verification compares full CPU state and the live uniform graph; the
    # original's dead stack scratch is deliberately not a compared range.
    0x00a14c00: """void sub_00a14c00(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00a14c00: unchanged shader uniform (host_fastpath.c) */
  RECOMP_VA(0xa14c00u);
  int mode = isaac_fastpath_mode();
  if (mode == 2 && !g_reentry_eip) {
    void *snapshot = isaac_fast_shader_uniform_snapshot(s);
    if (snapshot) {
      CpuState host = *s;
      int handled = isaac_fast_shader_uniform(&host);
      if (!isaac_fast_shader_uniform_verify(snapshot, 1))
        isaac_fastpath_mismatch("shader_uniform_host_write", s->ECX, 0u);
      if (handled) {
        sub_00a14c00__lifted(s);
        if (recomp_jmp_pending) recomp_run_pending(s);
        if (memcmp(s, &host, sizeof host) || !isaac_fast_shader_uniform_verify(snapshot, 0))
          isaac_fastpath_mismatch("shader_uniform", s->EAX, host.EAX);
        free(snapshot);
        isaac_fastpath_count(0xa14c00u, 2);
        return;
      }
      if (memcmp(s, &host, sizeof host))
        isaac_fastpath_mismatch("shader_uniform_reject_cpu", s->EAX, host.EAX);
      free(snapshot);
    }
  } else if (mode != 0 && !g_reentry_eip && isaac_fast_shader_uniform(s)) {
    return;  /* The helper owns the exact ret 0x10 and all CPU outputs. */
  }
  isaac_fastpath_count(0xa14c00u, 1);
  sub_00a14c00__lifted(s);
}
""",
    # The CRT's x87 float->int64 (round 90e): ST0 in, EDX:EAX out, ST0 popped,
    # plain ret, ECX left holding the entry ESP. Not a speed wrapper -- a
    # correctness one. Its fisttp fast path is gated on the ISA cell 0xc7162c,
    # which reads 0 in this build, and the fallback it takes instead tests an
    # 80-bit exponent word the lifter models as zero, so every result was 0.
    # That zeroed the Item Info panel's last-line widths and collapsed its wrap
    # limit ("The / Sad / Onion"). Two callers: 0x009f0290 (that layout) and
    # 0x00acc8f0. There is no verify mode here on purpose: the lifted body IS
    # the defect, so comparing against it would only report the bug. ISAAC_
    # FASTPATH=0 still runs it, for the A/B.
    0x00af0800: """void sub_00af0800(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00af0800: x87 ST0 -> int64 truncation (host_fastpath.c) */
  /* no verify path, on purpose: the lifted body IS the defect (round 90e) */
  RECOMP_VA(0xaf0800u);
  if (isaac_fastpath_mode() == 0) { sub_00af0800__lifted(s); return; }
  int64_t v = isaac_fast_x87_trunc_i64(recomp_get80(&s->ST0[0]));
  s->EAX = (uint32_t)(uint64_t)v;
  s->EDX = (uint32_t)((uint64_t)v >> 32);
  s->ECX = s->ESP;                                 /* the entry ESP, as the fast path leaves it */
  /* fisttp pops ST0: the stack shifts down, exactly as the lifted fast path does */
  memcpy(&s->ST0[0], &s->ST1[0], 10);
  memcpy(&s->ST1[0], &s->ST2[0], 10);
  memcpy(&s->ST2[0], &s->ST3[0], 10);
  memcpy(&s->ST3[0], &s->ST4[0], 10);
  memcpy(&s->ST4[0], &s->ST5[0], 10);
  memcpy(&s->ST5[0], &s->ST6[0], 10);
  memcpy(&s->ST6[0], &s->ST7[0], 10);
  s->EIP = MEMR32(s->ESP);
  s->ESP += 4u;
}
""",
    # The CRT's x87 float->int32 (round 91), 0x00af0800's twin: ST0 in, EAX
    # out, ST0 popped, plain ret; the fast path it stands for (`sub esp,4;
    # fisttp dword [esp]; pop eax; ret`) leaves ECX and EDX alone. Same gate,
    # same zero exponent word, same "every result is 0". Reached through the
    # jmp thunk 0x00af0770, which parks recomp_jmp_target and whose ten
    # callers (eight floor, two ceil) all run the pending trampoline. No
    # verify mode, for the same reason as 0x00af0800.
    # Round 118: the game's image loader (the lookup of the live images by
    # name, then the load: 0x00a118d0(result, path, arg), ret 0xc). Not a
    # stand-in: the lifted body runs as it is, and afterwards the host takes a
    # counted reference of its own to the image it returned, so that the next
    # room finds it alive (host_img_keep.c). ISAAC_IMG_KEEP=0 takes none.
    0x00a118d0: """void sub_00a118d0(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00a118d0: a loaded image is kept past its last user (host_img_keep.c) */
  extern uint64_t isaac_img_keep_enter(void);
  extern void isaac_img_keep_loaded(const CpuState *, uint32_t, uint32_t, uint64_t);
  RECOMP_VA(0xa118d0u);
  if (g_reentry_eip) { sub_00a118d0__lifted(s); return; }
  const uint32_t out = MEMR32(s->ESP + 4u), path = MEMR32(s->ESP + 8u);
  const uint64_t before = isaac_img_keep_enter();
  sub_00a118d0__lifted(s);
  if (recomp_jmp_pending) recomp_run_pending(s);
  if (s->EAX == out) isaac_img_keep_loaded(s, out, path, before);
}
""",
    # Round 121: luabridge's class check, asked by every bound method and
    # property (937 call sites; ECX = L, EDX = index, [esp+4] the class's key,
    # [esp+8] "may be const", plain ret). The host answers when the answer is
    # yes (host_lua.c 1f: the same raw reads, the stack put back); everything
    # that ends in an error is the lifted body's. ISAAC_LUA_NATIVE=0 / 2.
    0x0085c590: """void sub_0085c590(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x0085c590: luabridge's class check, natively when it passes (host_lua.c) */
  extern int isaac_lua_getclass(CpuState *restrict);
  extern void isaac_lua_getclass_verify(const CpuState *);
  RECOMP_VA(0x85c590u);
  if (g_reentry_eip) { sub_0085c590__lifted(s); return; }
  const int r = isaac_lua_getclass(s);
  if (r == 1) return;   /* answered: EAX and the ret are the host's */
  sub_0085c590__lifted(s);
  if (r == 2) { if (recomp_jmp_pending) recomp_run_pending(s); isaac_lua_getclass_verify(s); }
}
""",
    0x00af0780: """void sub_00af0780(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00af0780: x87 ST0 -> int32 truncation (host_fastpath.c) */
  /* no verify path, on purpose: the lifted body IS the defect (round 91) */
  RECOMP_VA(0xaf0780u);
  if (isaac_fastpath_mode() == 0) { sub_00af0780__lifted(s); return; }
  s->EAX = (uint32_t)isaac_fast_x87_trunc_i32(recomp_get80(&s->ST0[0]));
  memcpy(&s->ST0[0], &s->ST1[0], 10);
  memcpy(&s->ST1[0], &s->ST2[0], 10);
  memcpy(&s->ST2[0], &s->ST3[0], 10);
  memcpy(&s->ST3[0], &s->ST4[0], 10);
  memcpy(&s->ST4[0], &s->ST5[0], 10);
  memcpy(&s->ST5[0], &s->ST6[0], 10);
  memcpy(&s->ST6[0], &s->ST7[0], 10);
  s->EIP = MEMR32(s->ESP);
  s->ESP += 4u;
}
""",
    # 0x00a112a0 and 0x00a11210 are the same 36-byte copy (round 92). The
    # second writes constants and then copies over all of them. 24 callers
    # of the first sit in the room render; the second is the packer's
    # per-quad call.
    0x00a112a0: """void sub_00a112a0(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00a112a0: host 36-byte copy (host_fastpath.c) */
  RECOMP_VA(0xa112a0u);
  uint32_t self = s->ECX, src = MEMR32(s->ESP + 4u);
  int mode = isaac_fastpath_mode();
  if (mode == 0 || !isaac_fast_copy36_ok(self, src)) { isaac_fastpath_count(0xa112a0u, 1); sub_00a112a0__lifted(s); return; }
  if (mode == 2) {
    uint8_t snap[36], host[36];
    memcpy(snap, RECOMP_PTR(self), 36u);
    isaac_fast_copy36(self, src);
    memcpy(host, RECOMP_PTR(self), 36u);
    memcpy(RECOMP_PTR(self), snap, 36u);
    sub_00a112a0__lifted(s);
    if (!isaac_fast_verify_equal(host, self, 36u)) isaac_fastpath_mismatch("copy36", 36u, 0u);
    isaac_fastpath_count(0xa112a0u, 2);
    return;
  }
  isaac_fast_copy36(self, src);
  s->EAX = self;
  s->EIP = MEMR32(s->ESP);
  s->ESP += 4u + 4u;
}
""",
    0x00a11210: """void sub_00a11210(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00a11210: host 36-byte copy (host_fastpath.c) */
  RECOMP_VA(0xa11210u);
  uint32_t self = s->ECX, src = MEMR32(s->ESP + 4u);
  int mode = isaac_fastpath_mode();
  if (mode == 0 || !isaac_fast_copy36_ok(self, src)) { isaac_fastpath_count(0xa11210u, 1); sub_00a11210__lifted(s); return; }
  if (mode == 2) {
    uint8_t snap[36], host[36];
    memcpy(snap, RECOMP_PTR(self), 36u);
    isaac_fast_copy36(self, src);
    memcpy(host, RECOMP_PTR(self), 36u);
    memcpy(RECOMP_PTR(self), snap, 36u);
    sub_00a11210__lifted(s);
    if (!isaac_fast_verify_equal(host, self, 36u)) isaac_fastpath_mismatch("copy36b", 36u, 0u);
    isaac_fastpath_count(0xa11210u, 2);
    return;
  }
  isaac_fast_copy36(self, src);
  s->EAX = self;
  s->EIP = MEMR32(s->ESP);
  s->ESP += 4u + 4u;
}
""",
    # 0x004071c0 (round 92): 44-byte copy, thiscall, ret 4, EAX = this.
    # Seventy call sites, five of them in the per-layer sprite draw and
    # thirteen in the per-entity render. Two movups, a movq and a dword.
    0x004071c0: """void sub_004071c0(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x004071c0: host 44-byte copy (host_fastpath.c) */
  RECOMP_VA(0x4071c0u);
  uint32_t self = s->ECX, src = MEMR32(s->ESP + 4u);
  int mode = isaac_fastpath_mode();
  if (mode == 0 || !isaac_fast_copy44_ok(self, src)) { isaac_fastpath_count(0x4071c0u, 1); sub_004071c0__lifted(s); return; }
  if (mode == 2) {
    uint8_t snap[44], host[44];
    memcpy(snap, RECOMP_PTR(self), 44u);
    isaac_fast_copy44(self, src);
    memcpy(host, RECOMP_PTR(self), 44u);
    memcpy(RECOMP_PTR(self), snap, 44u);
    sub_004071c0__lifted(s);
    if (!isaac_fast_verify_equal(host, self, 44u)) isaac_fastpath_mismatch("copy44", 44u, 0u);
    isaac_fastpath_count(0x4071c0u, 2);
    return;
  }
  isaac_fast_copy44(self, src);
  s->EAX = self;
  /* ret 4: the return address and the source pointer */
  s->EIP = MEMR32(s->ESP);
  s->ESP += 4u + 4u;
}
""",
    # The vertex-quad copy constructor (round 90d): `this` in ecx, the source
    # on the stack, `ret 4`, and EAX = this on the way out (MSVC ctor). 2.2% of
    # a loaded frame's self time goes here and every byte of it is overwritten
    # before the function returns -- see host_fastpath.c for why the prologue
    # is dead. What is left is a 112-byte copy.
    0x00a10fa0: """void sub_00a10fa0(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00a10fa0: host vertex-quad copy (host_fastpath.c) */
  RECOMP_VA(0xa10fa0u);
  uint32_t self = s->ECX, src = MEMR32(s->ESP + 4u);
  int mode = isaac_fastpath_mode();
  if (mode == 0 || !isaac_fast_quad_copy_ok(self, src)) { isaac_fastpath_count(0xa10fa0u, 1); sub_00a10fa0__lifted(s); return; }
  if (mode == 2) {
    uint8_t snap[112], host[112];
    memcpy(snap, RECOMP_PTR(self), 112u);
    isaac_fast_quad_copy(self, src);
    memcpy(host, RECOMP_PTR(self), 112u);
    memcpy(RECOMP_PTR(self), snap, 112u);
    sub_00a10fa0__lifted(s);
    if (!isaac_fast_verify_equal(host, self, 112u)) isaac_fastpath_mismatch("quad_copy", 112u, 0u);
    isaac_fastpath_count(0xa10fa0u, 2);
    return;
  }
  isaac_fast_quad_copy(self, src);
  s->EAX = self;                 /* the ctor hands `this` back in EAX */
  /* ret 4: the return address and the argument */
  s->EIP = MEMR32(s->ESP);
  s->ESP += 4u + 4u;
}
""",
    # libvorbis mdct_bitreverse (round 90): init in ecx, x in edx, plain ret.
    # Every cutscene with a Vorbis audio track trapped inside this with
    # "memory access out of bounds" -- the ONE ending video with no audio is
    # the only one that has ever played. It indexes x[(n>>1) + bitrev[k]] with
    # no clamp of its own, so a lookup that is not the one mdct_init filled
    # walks out of the arena and ends the run. This is not a speed wrapper:
    # it checks the lookup, and when it is wrong it reports the values once
    # and skips the block instead of trapping. Wrong audio for a moment beats
    # a dead run, and the report is what identifies the real bug from a log.
    # ISAAC_FASTPATH=0 runs the lifted body unguarded, for the A/B.
    0x00abb750: """void sub_00abb750(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00abb750: guard mdct_bitreverse (host_fastpath.c) */
  /* no verify path, on purpose: a guard, with no host result to compare (round 90) */
  RECOMP_VA(0xabb750u);
  if (isaac_fastpath_mode() == 0 || isaac_fast_vorbis_bitrev_ok(s->ECX, s->EDX)) { sub_00abb750__lifted(s); return; }
  /* a lookup mdct_init did not fill: skip the block rather than trap */
  s->EIP = MEMR32(s->ESP);
  s->ESP += 4u;
}
""",
    # stb_vorbis inverse_mdct (round 50): buffer in ecx, n in edx, (f,
    # blocktype) on the stack, plain ret; writes the n floats at buffer.
    0x00aa38a0: """void sub_00aa38a0(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00aa38a0: host inverse_mdct (host_fastpath.c) */
  RECOMP_VA(0xaa38a0u);
  uint32_t buf = s->ECX, n = s->EDX, f = MEMR32(s->ESP + 4u), bt = MEMR32(s->ESP + 8u);
  int mode = isaac_fastpath_mode();
  if (mode == 0 || !isaac_fast_inverse_mdct_ok(buf, n, f, bt)) { isaac_fastpath_count(0xaa38a0u, 1); sub_00aa38a0__lifted(s); return; }
  if (mode == 2) {
    uint32_t len = n * 4u;
    uint8_t *snap = (uint8_t *)malloc(len);
    uint8_t *host = (uint8_t *)malloc(len);
    if (!snap || !host) { free(snap); free(host); isaac_fastpath_count(0xaa38a0u, 1); sub_00aa38a0__lifted(s); return; }
    memcpy(snap, RECOMP_PTR(buf), len);
    isaac_fast_inverse_mdct(buf, n, f, bt);
    memcpy(host, RECOMP_PTR(buf), len);
    memcpy(RECOMP_PTR(buf), snap, len);
    sub_00aa38a0__lifted(s);
    if (!isaac_fast_verify_equal(host, buf, len)) isaac_fastpath_mismatch("inverse_mdct", n, bt);
    isaac_fastpath_count(0xaa38a0u, 2);
    free(snap); free(host);
    return;
  }
  isaac_fast_inverse_mdct(buf, n, f, bt);
  s->EIP = MEMR32(s->ESP);
  s->ESP += 4u;
}
""",
    # stb_vorbis imdct_step3_inner_r_loop (round 49): lim in ecx, e in edx,
    # (d0, k_off, A, k1) on the stack, plain ret. Touches two runs of
    # 8 * (lim >> 2) floats (host_fastpath.c has the exact range).
    0x00aa3270: """void sub_00aa3270(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00aa3270: host imdct butterfly (host_fastpath.c) */
  RECOMP_VA(0xaa3270u);
  uint32_t lim = s->ECX, e = s->EDX, d0 = MEMR32(s->ESP + 4u), koff = MEMR32(s->ESP + 8u),
           a = MEMR32(s->ESP + 12u), k1 = MEMR32(s->ESP + 16u);
  int mode = isaac_fastpath_mode();
  uint32_t lo = 0u, len = 0u;
  if (mode == 0 || !isaac_fast_imdct_r_loop_ok(lim, e, d0, koff, a, k1, &lo, &len)) {
    isaac_fastpath_count(0xaa3270u, 1); sub_00aa3270__lifted(s); return;
  }
  if (mode == 2) {
    uint8_t *snap = (uint8_t *)malloc(len);
    uint8_t *host = (uint8_t *)malloc(len);
    if (!snap || !host) { free(snap); free(host); isaac_fastpath_count(0xaa3270u, 1); sub_00aa3270__lifted(s); return; }
    memcpy(snap, RECOMP_PTR(lo), len);
    isaac_fast_imdct_r_loop(lim, e, d0, koff, a, k1);
    memcpy(host, RECOMP_PTR(lo), len);
    memcpy(RECOMP_PTR(lo), snap, len);
    sub_00aa3270__lifted(s);
    if (!isaac_fast_verify_equal(host, lo, len)) isaac_fastpath_mismatch("imdct_r_loop", lim, len);
    isaac_fastpath_count(0xaa3270u, 2);
    free(snap); free(host);
    return;
  }
  isaac_fast_imdct_r_loop(lim, e, d0, koff, a, k1);
  s->EIP = MEMR32(s->ESP);
  s->ESP += 4u;
}
""",
    # the engine's path hash: thiscall, string in ecx, hash in eax. The hot
    # leaf of resource lookup (round 18).
    0x00a159d0: """void sub_00a159d0(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00a159d0: host path hash (host_fastpath.c) */
  RECOMP_VA(0xa159d0u);
  uint32_t str = s->ECX;
  int mode = isaac_fastpath_mode();
  if (mode == 0) { sub_00a159d0__lifted(s); return; }
  uint32_t r = isaac_fast_pathhash(str);
  if (mode == 2) {
    sub_00a159d0__lifted(s);
    if (s->EAX != r) isaac_fastpath_mismatch("pathhash", s->EAX, r);
    return;
  }
  s->EAX = r;
  s->EIP = MEMR32(s->ESP);
  s->ESP += 4u;
}
""",
    # png_read_filter_row (SSE2 build): edx = png_row_info*, stack = (row,
    # prev_row, filter); caller cleans (plain ret). Touches rowbytes bytes at
    # row.
    0x00ab2d80: """void sub_00ab2d80(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00ab2d80: host PNG unfilter (host_fastpath.c) */
  RECOMP_VA(0xab2d80u);
  uint32_t info = s->EDX, row = MEMR32(s->ESP + 4u), prev = MEMR32(s->ESP + 8u),
           filter = MEMR32(s->ESP + 12u);
  int mode = isaac_fastpath_mode();
  if (mode == 0 || filter > 4u) { sub_00ab2d80__lifted(s); return; }
  if (mode == 2) {
    uint32_t rb = MEMR32(info + 4u);
    uint8_t *snap = (uint8_t *)malloc(rb ? rb : 1u);
    if (snap && rb) memcpy(snap, RECOMP_PTR(row), rb);
    isaac_fast_unfilter(info, row, prev, filter);
    uint8_t *host = (uint8_t *)malloc(rb ? rb : 1u);
    if (host && rb) memcpy(host, RECOMP_PTR(row), rb);
    if (snap && rb) memcpy(RECOMP_PTR(row), snap, rb);
    sub_00ab2d80__lifted(s);
    if (host && rb && !isaac_fast_verify_equal(host, row, rb))
      isaac_fastpath_mismatch("unfilter", filter, rb);
    free(snap); free(host);
    return;
  }
  isaac_fast_unfilter(info, row, prev, filter);
  s->EIP = MEMR32(s->ESP);
  s->ESP += 4u;
}
""",
    # zlib adler32(adler, buf, len): cdecl, result in eax.
    0x00aaddd0: """void sub_00aaddd0(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00aaddd0: host adler32 (host_fastpath.c) */
  RECOMP_VA(0xaaddd0u);
  uint32_t adler = MEMR32(s->ESP + 4u), buf = MEMR32(s->ESP + 8u), len = MEMR32(s->ESP + 12u);
  int mode = isaac_fastpath_mode();
  if (mode == 0) { sub_00aaddd0__lifted(s); return; }
  uint32_t r = isaac_fast_adler32(adler, buf, len);
  if (mode == 2) {
    sub_00aaddd0__lifted(s);
    if (s->EAX != r) isaac_fastpath_mismatch("adler32", s->EAX, r);
    return;
  }
  s->EAX = r;
  s->EIP = MEMR32(s->ESP);
  s->ESP += 4u;
}
""",
    # texture premultiply: ecx = pixels, edx = rows, stack = (width); count =
    # rows * width; caller cleans; table chosen by [0x00c798e4] & 8.
    0x00a663c0: """void sub_00a663c0(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00a663c0: host premultiply (host_fastpath.c) */
  RECOMP_VA(0xa663c0u);
  uint32_t pixels = s->ECX, count = s->EDX * MEMR32(s->ESP + 4u);
  uint32_t table = (MEMR8(0x00c798e4u) & 8u) ? 0x00c13640u : 0x00c23640u;
  int mode = isaac_fastpath_mode();
  if (mode == 0) { sub_00a663c0__lifted(s); return; }
  if (mode == 2) {
    uint32_t n = count * 4u;
    uint8_t *snap = (uint8_t *)malloc(n ? n : 1u);
    if (snap && n) memcpy(snap, RECOMP_PTR(pixels), n);
    isaac_fast_premultiply(pixels, count, table);
    uint8_t *host = (uint8_t *)malloc(n ? n : 1u);
    if (host && n) memcpy(host, RECOMP_PTR(pixels), n);
    if (snap && n) memcpy(RECOMP_PTR(pixels), snap, n);
    sub_00a663c0__lifted(s);
    if (host && n && !isaac_fast_verify_equal(host, pixels, n))
      isaac_fastpath_mismatch("premultiply", count, table);
    free(snap); free(host);
    return;
  }
  isaac_fast_premultiply(pixels, count, table);
  s->EIP = MEMR32(s->ESP);
  s->ESP += 4u;
}
""",
    # ---- round 27: the leaves of the fast profile's dispatch census -------
    # (recomp-architecture.md 21.42). Two rules on top of the round-12 contract,
    # pinned by tests/recomp-fastpath.test.js: the host path's purge equals the
    # callee's `ret N`, and a verify path runs the trampoline after the lifted
    # body, because these bodies end in tail jumps (the ISAAC core's jump-table
    # cases, AddRef's jump into Unlock) that are only parked when the body
    # returns. Every wrapper decides host-or-lifted BEFORE any side effect.
    #
    # Bob Jenkins' isaac() -- the v2 archive keystream refill: thiscall, ecx =
    # the 0x810-byte context, no arguments, plain ret; ebx/esi/edi saved and
    # restored, ecx untouched (its caller relies on that). Its per-iteration
    # `switch (i & 3)` is a jump table, so each of its 256 iterations was one
    # dispatch: 71 M of the 93 M dispatches of a 3,000-frame run.
    0x00aa94a0: """void sub_00aa94a0(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00aa94a0: host ISAAC keystream refill (host_fastpath.c) */
  RECOMP_VA(0xaa94a0u);
  uint32_t ctx = s->ECX, edx = 0u;
  int mode = isaac_fastpath_mode();
  if (mode == 0 || !isaac_fast_guest_range(ctx, 0x810u)) { isaac_fastpath_count(0xaa94a0u, 1); sub_00aa94a0__lifted(s); return; }
  if (mode == 2) {
    uint8_t *snap = (uint8_t *)malloc(0x810u), *host = (uint8_t *)malloc(0x810u);
    if (snap) memcpy(snap, RECOMP_PTR(ctx), 0x810u);
    isaac_fast_isaac(ctx, &edx);
    if (host) memcpy(host, RECOMP_PTR(ctx), 0x810u);
    if (snap) memcpy(RECOMP_PTR(ctx), snap, 0x810u);
    sub_00aa94a0__lifted(s);
    if (recomp_jmp_pending) recomp_run_pending(s);     /* the jump-table cases are parked tail jumps */
    isaac_fastpath_count(0xaa94a0u, 2);
    if (host && !isaac_fast_verify_equal(host, ctx, 0x810u)) isaac_fastpath_mismatch("isaac", ctx, MEMR32(ctx + 0x804u));
    if (s->EAX != MEMR32(ctx + 0x808u) || s->EDX != edx) isaac_fastpath_mismatch("isaac regs", s->EAX, s->EDX);
    free(snap); free(host);
    return;
  }
  isaac_fast_isaac(ctx, &edx);
  s->EAX = MEMR32(ctx + 0x808u);   /* the loop's last b, as the lifted body leaves it */
  s->EDX = edx;
  s->EIP = MEMR32(s->ESP);
  s->ESP += 4u;
}
""",
    # The keystream consumer above it: thiscall, [ecx] -> the context, stack =
    # (buf, len); ret 8. XORs len bytes with the r[] words and calls isaac()
    # when r[255] is taken. Its byte loop runs over every stored piece of the
    # DLC archives (a 3,000-frame run decodes ~280 MB of PCM through it).
    # The archive stream's inflate_fast (round 57): ecx = lenbits, edx =
    # distbits, stack = (lcode, dcode, st, in), plain ret, the result in eax.
    # The verify mode snapshots the whole ring window, the state and the
    # input struct, and compares eax as well.
    # miniz tinfl_decompress (round 58): ecx = r, edx = pIn_buf_next, stack =
    # (pIn_buf_size, pOut_buf_start, pOut_buf_next, pOut_buf_size, flags),
    # plain ret (the caller drops 0x14), the status in eax. The verify mode
    # snapshots the whole decompressor, the output window (the ring, or the
    # buffer when the caller says it does not wrap), both sizes, and eax.
    0x00a85710: """void sub_00a85710(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00a85710: host miniz tinfl_decompress (host_fastpath.c) */
  RECOMP_VA(0xa85710u);
  uint32_t r = s->ECX, in_next = s->EDX, in_size = MEMR32(s->ESP + 4u), out_start = MEMR32(s->ESP + 8u),
           out_next = MEMR32(s->ESP + 12u), out_size = MEMR32(s->ESP + 16u), flags = MEMR32(s->ESP + 20u);
  int mode = isaac_fastpath_mode();
  if (mode == 0 || !isaac_fast_tinfl_ok(r, in_next, in_size, out_start, out_next, out_size, flags)) { isaac_fastpath_count(0xa85710u, 1); sub_00a85710__lifted(s); return; }
  if (mode == 2) {
    uint32_t obase = (flags & 4u) ? out_next : out_start;
    uint32_t olen = (flags & 4u) ? MEMR32(out_size) : (out_next - out_start) + MEMR32(out_size);
    uint32_t total = 0x2aedu + olen + 8u;
    uint8_t *snap = (uint8_t *)malloc(total), *host = (uint8_t *)malloc(total);
    if (!snap || !host) { free(snap); free(host); isaac_fastpath_count(0xa85710u, 1); sub_00a85710__lifted(s); return; }
    memcpy(snap, RECOMP_PTR(r), 0x2aedu); memcpy(snap + 0x2aedu, RECOMP_PTR(obase), olen); memcpy(snap + 0x2aedu + olen, RECOMP_PTR(in_size), 4u); memcpy(snap + 0x2aedu + olen + 4u, RECOMP_PTR(out_size), 4u);
    int hr = isaac_fast_tinfl(r, in_next, in_size, out_start, out_next, out_size, flags);
    memcpy(host, RECOMP_PTR(r), 0x2aedu); memcpy(host + 0x2aedu, RECOMP_PTR(obase), olen); memcpy(host + 0x2aedu + olen, RECOMP_PTR(in_size), 4u); memcpy(host + 0x2aedu + olen + 4u, RECOMP_PTR(out_size), 4u);
    memcpy(RECOMP_PTR(r), snap, 0x2aedu); memcpy(RECOMP_PTR(obase), snap + 0x2aedu, olen); memcpy(RECOMP_PTR(in_size), snap + 0x2aedu + olen, 4u); memcpy(RECOMP_PTR(out_size), snap + 0x2aedu + olen + 4u, 4u);
    sub_00a85710__lifted(s);
    if (recomp_jmp_pending) recomp_run_pending(s);
    isaac_fastpath_count(0xa85710u, 2);
    if ((int)s->EAX != hr || !isaac_fast_verify_equal(host, r, 0x2aedu) || !isaac_fast_verify_equal(host + 0x2aedu, obase, olen)
        || !isaac_fast_verify_equal(host + 0x2aedu + olen, in_size, 4u) || !isaac_fast_verify_equal(host + 0x2aedu + olen + 4u, out_size, 4u))
      isaac_fastpath_mismatch("tinfl", (uint32_t)hr, s->EAX);
    free(snap); free(host);
    return;
  }
  s->EAX = (uint32_t)isaac_fast_tinfl(r, in_next, in_size, out_start, out_next, out_size, flags);
  s->EIP = MEMR32(s->ESP);
  s->ESP += 4u;
}
""",
    0x00adb9c0: """void sub_00adb9c0(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00adb9c0: host archive inflate_fast (host_fastpath.c) */
  RECOMP_VA(0xadb9c0u);
  uint32_t lenbits = s->ECX, distbits = s->EDX, lcode = MEMR32(s->ESP + 4u), dcode = MEMR32(s->ESP + 8u),
           st = MEMR32(s->ESP + 12u), in = MEMR32(s->ESP + 16u);
  int mode = isaac_fastpath_mode();
  if (mode == 0 || !isaac_fast_inflate_ring_ok(lenbits, distbits, lcode, dcode, st, in)) { isaac_fastpath_count(0xadb9c0u, 1); sub_00adb9c0__lifted(s); return; }
  if (mode == 2) {
    uint32_t base = MEMR32(st + 0x28u), wlen = MEMR32(st + 0x2cu) - base, total = wlen + 0x38u + 0x1cu;
    uint8_t *snap = (uint8_t *)malloc(total), *host = (uint8_t *)malloc(total);
    if (!snap || !host) { free(snap); free(host); isaac_fastpath_count(0xadb9c0u, 1); sub_00adb9c0__lifted(s); return; }
    memcpy(snap, RECOMP_PTR(base), wlen); memcpy(snap + wlen, RECOMP_PTR(st), 0x38u); memcpy(snap + wlen + 0x38u, RECOMP_PTR(in), 0x1cu);
    int hr = isaac_fast_inflate_ring(lenbits, distbits, lcode, dcode, st, in);
    memcpy(host, RECOMP_PTR(base), wlen); memcpy(host + wlen, RECOMP_PTR(st), 0x38u); memcpy(host + wlen + 0x38u, RECOMP_PTR(in), 0x1cu);
    memcpy(RECOMP_PTR(base), snap, wlen); memcpy(RECOMP_PTR(st), snap + wlen, 0x38u); memcpy(RECOMP_PTR(in), snap + wlen + 0x38u, 0x1cu);
    sub_00adb9c0__lifted(s);
    if (recomp_jmp_pending) recomp_run_pending(s);
    isaac_fastpath_count(0xadb9c0u, 2);
    if ((int)s->EAX != hr || !isaac_fast_verify_equal(host, base, wlen) || !isaac_fast_verify_equal(host + wlen, st, 0x38u)
        || !isaac_fast_verify_equal(host + wlen + 0x38u, in, 0x1cu))
      isaac_fastpath_mismatch("inflate_ring", (uint32_t)hr, s->EAX);
    free(snap); free(host);
    return;
  }
  s->EAX = (uint32_t)isaac_fast_inflate_ring(lenbits, distbits, lcode, dcode, st, in);
  s->EIP = MEMR32(s->ESP);
  s->ESP += 4u;
}
""",
    0x00a89d70: """void sub_00a89d70(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00a89d70: host archive keystream XOR (host_fastpath.c) */
  RECOMP_VA(0xa89d70u);
  uint32_t self = s->ECX, buf = MEMR32(s->ESP + 4u), len = MEMR32(s->ESP + 8u);
  int mode = isaac_fastpath_mode();
  if (mode == 0 || !isaac_fast_keystream_ok(self, buf, len)) { isaac_fastpath_count(0xa89d70u, 1); sub_00a89d70__lifted(s); return; }
  if (mode == 2) {
    uint32_t ctx = MEMR32(self);
    uint8_t *snap = (uint8_t *)malloc(len + 0x810u), *host = (uint8_t *)malloc(len + 0x810u);
    if (snap) { memcpy(snap, RECOMP_PTR(buf), len); memcpy(snap + len, RECOMP_PTR(ctx), 0x810u); }
    isaac_fast_keystream_xor(self, buf, len);
    if (host) { memcpy(host, RECOMP_PTR(buf), len); memcpy(host + len, RECOMP_PTR(ctx), 0x810u); }
    if (snap) { memcpy(RECOMP_PTR(buf), snap, len); memcpy(RECOMP_PTR(ctx), snap + len, 0x810u); }
    sub_00a89d70__lifted(s);
    if (recomp_jmp_pending) recomp_run_pending(s);
    isaac_fastpath_count(0xa89d70u, 2);
    if (host && (!isaac_fast_verify_equal(host, buf, len) || !isaac_fast_verify_equal(host + len, ctx, 0x810u)))
      isaac_fastpath_mismatch("keystream", len, MEMR32(ctx));
    free(snap); free(host);
    return;
  }
  isaac_fast_keystream_xor(self, buf, len);
  s->EIP = MEMR32(s->ESP);
  s->ESP += 4u + 8u;
}
""",
    # ArchivedFile::read: thiscall, stack = (buf, size, count); ret 0xc; bytes
    # read in eax. The host serves the window (no refill needed, or eof); a
    # request that needs the refill 0x00a68cf0 runs the lifted body whole.
    0x00a69510: """void sub_00a69510(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00a69510: host ArchivedFile::read window copy (host_fastpath.c) */
  RECOMP_VA(0xa69510u);
  uint32_t self = s->ECX, buf = MEMR32(s->ESP + 4u), n = MEMR32(s->ESP + 8u) * MEMR32(s->ESP + 12u), take = 0u;
  int mode = isaac_fastpath_mode();
  if (mode == 0 || !isaac_fast_read_plan(self, buf, n, &take)) { isaac_fastpath_count(0xa69510u, 1); sub_00a69510__lifted(s); return; }
  if (mode == 2) {
    uint32_t pos = MEMR32(self + 0xc1cu), spos = MEMR32(self + 0x18u), esp0 = s->ESP;
    uint8_t *host = (uint8_t *)malloc(take ? take : 1u);
    if (host && take) memcpy(host, RECOMP_PTR(self + 0x81cu + pos), take);   /* what the host copy delivers */
    sub_00a69510__lifted(s);
    if (recomp_jmp_pending) recomp_run_pending(s);
    isaac_fastpath_count(0xa69510u, 2);
    if (s->EAX != take || MEMR32(self + 0xc1cu) != pos + take || MEMR32(self + 0x18u) != spos + take ||
        s->ESP != esp0 + 16u || (host && take && !isaac_fast_verify_equal(host, buf, take)))
      isaac_fastpath_mismatch("archive_read", s->EAX, take);
    free(host);
    return;
  }
  isaac_fast_read_window(self, buf, take);
  s->EAX = take;
  s->EIP = MEMR32(s->ESP);
  s->ESP += 4u + 12u;
}
""",
    # Mutex::Lock(timeout): thiscall, ecx = the mutex, stack = (timeout); ret 4;
    # eax = 1. Host: the uncontended INFINITE wait only (EnterCriticalSection's
    # report to the thread slicer, then the locked byte); a set byte or a
    # finite timeout is the lifted body's (Sleep spin / QPC deadline).
    0x00a157f0: """void sub_00a157f0(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00a157f0: host Mutex::Lock, uncontended INFINITE (host_fastpath.c) */
  RECOMP_VA(0xa157f0u);
  uint32_t self = s->ECX, timeout = MEMR32(s->ESP + 4u);
  int mode = isaac_fastpath_mode();
  if (mode == 0 || timeout != 0xffffffffu || !isaac_fast_mutex_free(self)) { isaac_fastpath_count(0xa157f0u, 1); sub_00a157f0__lifted(s); return; }
  if (mode == 2) {
    uint32_t cs = MEMR32(self + 8u), esp0 = s->ESP;
    sub_00a157f0__lifted(s);
    if (recomp_jmp_pending) recomp_run_pending(s);
    isaac_fastpath_count(0xa157f0u, 2);
    if (s->EAX != 1u || MEMR8(cs + 0x18u) != 1u || s->ESP != esp0 + 8u) isaac_fastpath_mismatch("mutex_lock", s->EAX, s->ESP - esp0);
    return;
  }
  isaac_fast_mutex_take(self);
  s->EAX = 1u;
  s->EIP = MEMR32(s->ESP);
  s->ESP += 4u + 4u;
}
""",
    # Mutex::Unlock: thiscall, no arguments, plain ret; the locked byte cleared,
    # then LeaveCriticalSection (eax = 0 here).
    0x00a159a0: """void sub_00a159a0(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00a159a0: host Mutex::Unlock (host_fastpath.c) */
  RECOMP_VA(0xa159a0u);
  uint32_t self = s->ECX;
  int mode = isaac_fastpath_mode();
  if (mode == 0 || !isaac_fast_mutex_init(self)) { isaac_fastpath_count(0xa159a0u, 1); sub_00a159a0__lifted(s); return; }
  if (mode == 2) {
    uint32_t cs = MEMR32(self + 8u), esp0 = s->ESP;
    sub_00a159a0__lifted(s);
    if (recomp_jmp_pending) recomp_run_pending(s);
    isaac_fastpath_count(0xa159a0u, 2);
    if (s->EAX != 0u || MEMR8(cs + 0x18u) != 0u || s->ESP != esp0 + 4u) isaac_fastpath_mismatch("mutex_unlock", s->EAX, s->ESP - esp0);
    return;
  }
  isaac_fast_mutex_drop(self);
  s->EAX = 0u;
  s->EIP = MEMR32(s->ESP);
  s->ESP += 4u;
}
""",
    # The refcount handle {vtable, u16 count at +4, an embedded Mutex at +8,
    # owner at +0x14} and its three helpers, each dispatched through a vtable
    # and each locking through the mutex's own vtable (+0xc Lock, +0x10
    # Unlock): AddRef (lock, ++count, tail-jump into Unlock), TryAddRef (lock,
    # unlock, then vt+8 -- which is AddRef -- when the count is nonzero: six
    # dispatches per acquire) and Release (lock, --count, unlock; the count
    # reaching zero disposes through two virtuals and stays lifted). All
    # thiscall, no arguments, plain ret.
    0x0040c690: """void sub_0040c690(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x0040c690: host handle AddRef (host_fastpath.c) */
  RECOMP_VA(0x40c690u);
  uint32_t self = s->ECX, mtx = self + 8u;
  int mode = isaac_fastpath_mode();
  if (mode == 0 || !isaac_fast_guest_range(self, 0x18u) || !isaac_fast_mutex_std(mtx)) { isaac_fastpath_count(0x40c690u, 1); sub_0040c690__lifted(s); return; }
  if (mode == 2) {
    uint32_t cs = MEMR32(mtx + 8u), esp0 = s->ESP, want = (MEMR16(self + 4u) + 1u) & 0xffffu;
    sub_0040c690__lifted(s);
    if (recomp_jmp_pending) recomp_run_pending(s);     /* the tail jump into Unlock */
    isaac_fastpath_count(0x40c690u, 2);
    if (MEMR16(self + 4u) != want || MEMR8(cs + 0x18u) != 0u || s->EAX != 0u || s->ESP != esp0 + 4u)
      isaac_fastpath_mismatch("addref", MEMR16(self + 4u), want);
    return;
  }
  isaac_fast_mutex_take(mtx);
  MEMW16(self + 4u, (uint16_t)(MEMR16(self + 4u) + 1u));
  isaac_fast_mutex_drop(mtx);
  s->EAX = 0u;   /* Unlock's LeaveCriticalSection result, returned through the tail jump */
  s->EIP = MEMR32(s->ESP);
  s->ESP += 4u;
}
""",
    0x0040c6b0: """void sub_0040c6b0(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x0040c6b0: host handle TryAddRef (host_fastpath.c) */
  RECOMP_VA(0x40c6b0u);
  uint32_t self = s->ECX, mtx = self + 8u, count = 0u, vt = 0u;
  int mode = isaac_fastpath_mode();
  if (mode == 0 || !isaac_fast_guest_range(self, 0x18u) || !isaac_fast_mutex_std(mtx)) { isaac_fastpath_count(0x40c6b0u, 1); sub_0040c6b0__lifted(s); return; }
  count = MEMR16(self + 4u);
  vt = MEMR32(self);
  if (count != 0u && (!isaac_fast_guest_range(vt, 0xcu) || MEMR32(vt + 8u) != 0x0040c690u)) { isaac_fastpath_count(0x40c6b0u, 1); sub_0040c6b0__lifted(s); return; }
  if (mode == 2) {
    uint32_t cs = MEMR32(mtx + 8u), esp0 = s->ESP, want = count ? (count + 1u) & 0xffffu : 0u;
    sub_0040c6b0__lifted(s);
    if (recomp_jmp_pending) recomp_run_pending(s);
    isaac_fastpath_count(0x40c6b0u, 2);
    if (MEMR16(self + 4u) != want || MEMR8(cs + 0x18u) != 0u || s->EAX != (count ? 1u : 0u) || s->ESP != esp0 + 4u)
      isaac_fastpath_mismatch("tryaddref", MEMR16(self + 4u), s->EAX);
    return;
  }
  isaac_fast_mutex_take(mtx);
  isaac_fast_mutex_drop(mtx);
  if (count) {                                         /* vt+8 == AddRef: its own lock, increment, unlock */
    isaac_fast_mutex_take(mtx);
    MEMW16(self + 4u, (uint16_t)(MEMR16(self + 4u) + 1u));
    isaac_fast_mutex_drop(mtx);
  }
  s->EAX = count ? 1u : 0u;
  s->EIP = MEMR32(s->ESP);
  s->ESP += 4u;
}
""",
    0x0040c630: """void sub_0040c630(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x0040c630: host handle Release, count not reaching zero (host_fastpath.c) */
  RECOMP_VA(0x40c630u);
  uint32_t self = s->ECX, mtx = self + 8u, count = 0u;
  int mode = isaac_fastpath_mode();
  if (mode == 0 || !isaac_fast_guest_range(self, 0x18u) || !isaac_fast_mutex_std(mtx) || MEMR16(self + 4u) == 1u) { isaac_fastpath_count(0x40c630u, 1); sub_0040c630__lifted(s); return; }
  count = MEMR16(self + 4u);
  if (mode == 2) {
    uint32_t cs = MEMR32(mtx + 8u), esp0 = s->ESP, want = count ? count - 1u : 0u;
    sub_0040c630__lifted(s);
    if (recomp_jmp_pending) recomp_run_pending(s);
    isaac_fastpath_count(0x40c630u, 2);
    if (MEMR16(self + 4u) != want || MEMR8(cs + 0x18u) != 0u || s->EAX != 1u || s->ESP != esp0 + 4u)
      isaac_fastpath_mismatch("release", MEMR16(self + 4u), want);
    return;
  }
  isaac_fast_mutex_take(mtx);
  if (count) MEMW16(self + 4u, (uint16_t)(count - 1u));
  isaac_fast_mutex_drop(mtx);
  s->EAX = 1u;
  s->EIP = MEMR32(s->ESP);
  s->ESP += 4u;
}
""",
    # The owner check over a handle holder {ptr, handle*}: cdecl (holder on the
    # stack), plain ret. Locks the handle's mutex, reads the count, unlocks,
    # and calls 0x00a121b0 on the pointer when the count is exactly 1 -- that
    # case, and a NULL handle's early return, are the lifted body's.
    0x00a12240: """void sub_00a12240(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00a12240: host handle owner check (host_fastpath.c) */
  RECOMP_VA(0xa12240u);
  uint32_t holder = MEMR32(s->ESP + 4u), obj = 0u;
  int mode = isaac_fastpath_mode();
  if (mode == 0 || !isaac_fast_guest_range(holder, 8u)) { isaac_fastpath_count(0xa12240u, 1); sub_00a12240__lifted(s); return; }
  obj = MEMR32(holder + 4u);
  if (obj == 0u || !isaac_fast_guest_range(obj, 0x18u) || !isaac_fast_mutex_std(obj + 8u) || MEMR16(obj + 4u) == 1u) { isaac_fastpath_count(0xa12240u, 1); sub_00a12240__lifted(s); return; }
  if (mode == 2) {
    uint32_t cs = MEMR32(obj + 0x10u), esp0 = s->ESP, count = MEMR16(obj + 4u);
    sub_00a12240__lifted(s);
    if (recomp_jmp_pending) recomp_run_pending(s);
    isaac_fastpath_count(0xa12240u, 2);
    if (MEMR16(obj + 4u) != count || MEMR8(cs + 0x18u) != 0u || s->EAX != 0u || s->ESP != esp0 + 4u)
      isaac_fastpath_mismatch("ownercheck", obj, count);
    return;
  }
  isaac_fast_mutex_take(obj + 8u);
  isaac_fast_mutex_drop(obj + 8u);
  s->EAX = 0u;
  s->EIP = MEMR32(s->ESP);
  s->ESP += 4u;
}
""",
    # std::map<uint32_t, ...>::find (27 insns): ECX = map*, [esp+4] = out_ptr,
    # [esp+8] = key_ptr, ret 8. Pure read-only RB-tree walk; falls back to
    # lifted on invalid address or cyclic tree.
    0x00a12280: """void sub_00a12280(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00a12280: host std::map<u32>::find (host_fastpath.c) */
  RECOMP_VA(0xa12280u);
  int mode = isaac_fastpath_mode();
  uint32_t out_ptr = MEMR32(s->ESP + 4u), key_ptr = MEMR32(s->ESP + 8u);
  uint32_t node = (mode && isaac_fast_guest_range(out_ptr, 4u))
    ? isaac_fast_rbtree_find_u32(s->ECX, key_ptr) : 0u;
  if (!node) { isaac_fastpath_count(0xa12280u, 1); sub_00a12280__lifted(s); return; }
  if (mode == 2) {
    uint32_t esp0 = s->ESP;
    sub_00a12280__lifted(s);
    if (recomp_jmp_pending) recomp_run_pending(s);
    isaac_fastpath_count(0xa12280u, 2);
    if (MEMR32(out_ptr) != node || s->EAX != out_ptr || s->ESP != esp0 + 12u)
      isaac_fastpath_mismatch("rbtree_find_u32", node, MEMR32(out_ptr));
    return;
  }
  MEMW32(out_ptr, node);
  s->EAX = out_ptr;
  s->EIP = MEMR32(s->ESP);
  s->ESP += 12u;
}
""",
    # stb_vorbis codebook_decode_deinterleave_repeat (ch=2): ECX = vorb*,
    # EDX = Codebook*, [esp+4..20] = (outputs, c_inter_p, p_inter_p, len, total_decode),
    # plain ret. Runs the fast-Huffman + in-memory refill loop in C and falls
    # back to lifted on slow codes, segment boundaries, or end-of-buffer clamp.
    0x00aa2580: """void sub_00aa2580(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00aa2580: host stb_vorbis codebook decode (host_fastpath.c) */
  RECOMP_VA(0xaa2580u);
  int mode = isaac_fastpath_mode();
  if (mode == 0) { isaac_fastpath_count(0xaa2580u, 1); sub_00aa2580__lifted(s); return; }
  uint32_t outputs = MEMR32(s->ESP + 4u), c_ip = MEMR32(s->ESP + 8u), p_ip = MEMR32(s->ESP + 12u);
  int32_t len = (int32_t)MEMR32(s->ESP + 16u), rem = (int32_t)MEMR32(s->ESP + 20u);
  if (mode == 2) {
    void *before = isaac_fast_aa2580_snap(s->ECX, outputs, c_ip, p_ip, len);
    int done = before ? isaac_fast_aa2580_decode(s->ECX, s->EDX, outputs, c_ip, p_ip, len, &rem) : 0;
    void *after = done ? isaac_fast_aa2580_snap(s->ECX, outputs, c_ip, p_ip, len) : NULL;
    if (before) isaac_fast_aa2580_restore(before);
    uint32_t esp0 = s->ESP;
    sub_00aa2580__lifted(s);
    if (recomp_jmp_pending) recomp_run_pending(s);
    if (after) {
      isaac_fastpath_count(0xaa2580u, 2);
      if (s->EAX != 1u || s->ESP != esp0 + 4u || !isaac_fast_aa2580_equal(after))
        isaac_fastpath_mismatch("aa2580", s->EAX, 1u);
      free(after);
    } else {
      isaac_fastpath_count(0xaa2580u, 1);
    }
    free(before);
    return;
  }
  if (isaac_fast_aa2580_decode(s->ECX, s->EDX, outputs, c_ip, p_ip, len, &rem)) {
    s->EAX = 1u;
    s->EIP = MEMR32(s->ESP);
    s->ESP += 4u;
    return;
  }
  MEMW32(s->ESP + 20u, (uint32_t)rem);
  isaac_fastpath_count(0xaa2580u, 1);
  sub_00aa2580__lifted(s);
}
""",
    # ---- Release 30 Wave 2 fastpaths ----------------------------------------
    # Entity_Player::HasCollectible(int id, bool ignoreModifiers): thiscall, ret 8.
    0x007706e0: """void sub_007706e0(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x007706e0: host Entity_Player::HasCollectible (host_fastpath.c) */
  extern int isaac_fast_has_collectible(uint32_t, int32_t, uint32_t);
  RECOMP_VA(0x7706e0u);
  int mode = isaac_fastpath_mode();
  if (mode == 0) { isaac_fastpath_count(0x7706e0u, 1); sub_007706e0__lifted(s); return; }
  int32_t id = (int32_t)MEMR32(s->ESP + 4u);
  uint32_t ign = MEMR8(s->ESP + 8u);
  int r = isaac_fast_has_collectible(s->ECX, id, ign);
  if (r < 0) { isaac_fastpath_count(0x7706e0u, 1); sub_007706e0__lifted(s); return; }
  if (mode == 2) {
    uint32_t esp0 = s->ESP;
    sub_007706e0__lifted(s);
    if (recomp_jmp_pending) recomp_run_pending(s);
    isaac_fastpath_count(0x7706e0u, 2);
    if ((s->EAX & 0xffu) != (uint32_t)r || s->ESP != esp0 + 12u)
      isaac_fastpath_mismatch("has_collectible", (uint32_t)id, ((s->EAX & 0xffu) << 8) | (uint32_t)r);
    return;
  }
  s->EAX = (s->EAX & ~0xffu) | (uint32_t)r;
  s->EIP = MEMR32(s->ESP);
  s->ESP += 12u;
}
""",
    # Pure leaf predictions give mode 2 the full post-return CPU and live
    # outputs without writing the guest before the lifted comparison.
    0x00943190: """void sub_00943190(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00943190: weighted ring (host_fastpath.c) */
  extern int isaac_fast_943190(CpuState *, uint32_t *);
  RECOMP_VA(0x943190u);
  int mode = isaac_fastpath_mode();
  if (!g_reentry_eip && mode == 1 && isaac_fast_943190(s, NULL)) return;
  if (!g_reentry_eip && mode == 2) {
    CpuState host = *s;
    uint32_t expected[4], weight = s->ESP + 4u;
    if (isaac_fast_943190(&host, expected)) {
      sub_00943190__lifted(s);
      if (recomp_jmp_pending) recomp_run_pending(s);
      isaac_fastpath_count(0x943190u, 2);
      if (memcmp(s, &host, sizeof host) || MEMR32(weight) != expected[3]
          || memcmp(RECOMP_PTR(expected[0]), expected + 1, 8u))
        isaac_fastpath_mismatch("943190", expected[0], s->EAX);
      return;
    }
  }
  isaac_fastpath_count(0x943190u, 1);
  sub_00943190__lifted(s);
}
""",
    # KAGE allocator helper (0x00a648b0): CL=0 alloc, CL=1 free, CL=2 transfer; plain ret.
    0x00a648b0: """void sub_00a648b0(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00a648b0: direct heap path, differential replay only in mode 2. */
  extern int isaac_fast_kage_alloc(CpuState *);
  extern int isaac_fast_a648b0(CpuState *, int, void (*)(CpuState *));
  RECOMP_VA(0xa648b0u);
  int mode = isaac_fastpath_mode();
  if (mode == 1 && !g_reentry_eip && isaac_fast_kage_alloc(s)) return;
  if (mode == 2 && !g_reentry_eip && isaac_fast_a648b0(s, mode, sub_00a648b0__lifted)) return;
  if (mode == 1 && !g_reentry_eip && !(s->ECX & 0xffu)) {
    extern void isaac_fast_kage_alloc_failed(const CpuState *);
    isaac_fast_kage_alloc_failed(s);
  }
  isaac_fastpath_count(0xa648b0u, 1);
  sub_00a648b0__lifted(s);
}
""",
    # Render Z float->u32 helper (0x006a8120): XMM0 in, EAX out, plain ret.
    0x006a8120: """void sub_006a8120(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x006a8120: host render-Z floor+clamp (host_fastpath.c) */
  extern int isaac_fast_6a8120(float, uint32_t *);
  RECOMP_VA(0x6a8120u);
  int mode = isaac_fastpath_mode();
  uint32_t xb = recomp_rd32(&s->ZMM0[0]), z = 0u;
  float x; memcpy(&x, &xb, 4);
  if (mode == 0 || !isaac_fast_6a8120(x, &z)) { isaac_fastpath_count(0x6a8120u, 1); sub_006a8120__lifted(s); return; }
  if (mode == 2) {
    uint32_t esp0 = s->ESP;
    sub_006a8120__lifted(s);
    if (recomp_jmp_pending) recomp_run_pending(s);
    isaac_fastpath_count(0x6a8120u, 2);
    if (s->EAX != z || s->ESP != esp0 + 4u)
      isaac_fastpath_mismatch("6a8120", s->EAX, z);
    return;
  }
  s->EAX = z;
  s->EIP = MEMR32(s->ESP);
  s->ESP += 4u;
}
""",
    # Entity::GetRenderZ (0x006b1000): thiscall, plain ret, EAX out.
    0x006b1000: """void sub_006b1000(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x006b1000: host Entity::GetRenderZ (host_fastpath.c) */
  extern int isaac_fast_get_render_z(uint32_t, uint32_t *);
  RECOMP_VA(0x6b1000u);
  int mode = isaac_fastpath_mode();
  uint32_t z = 0u;
  if (mode == 0 || !isaac_fast_get_render_z(s->ECX, &z)) { isaac_fastpath_count(0x6b1000u, 1); sub_006b1000__lifted(s); return; }
  if (mode == 2) {
    uint32_t esp0 = s->ESP;
    sub_006b1000__lifted(s);
    if (recomp_jmp_pending) recomp_run_pending(s);
    isaac_fastpath_count(0x6b1000u, 2);
    if (s->EAX != z || s->ESP != esp0 + 4u)
      isaac_fastpath_mismatch("get_render_z", s->EAX, z);
    return;
  }
  s->EAX = z;
  s->EIP = MEMR32(s->ESP);
  s->ESP += 4u;
}
""",
    # KAGE SmartPointer copy-construct (0x0040c550): ECX = dst, [esp+4] = src, ret 4.
    0x0040c550: """void sub_0040c550(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x0040c550: host SmartPointer copy (host_fastpath.c) */
  extern int isaac_fast_sp_copy(uint32_t, uint32_t);
  RECOMP_VA(0x40c550u);
  int mode = isaac_fastpath_mode();
  uint32_t dst = s->ECX, src = MEMR32(s->ESP + 4u);
  if (mode == 0) { isaac_fastpath_count(0x40c550u, 1); sub_0040c550__lifted(s); return; }
  if (mode == 2) {
    uint32_t esp0 = s->ESP;
    uint32_t d0 = 0, d1 = 0, h = 0; uint16_t cnt0 = 0;
    int can_snap = isaac_fast_guest_range(dst, 8u) && isaac_fast_guest_range(src, 8u);
    if (can_snap) {
      d0 = MEMR32(dst); d1 = MEMR32(dst + 4u); h = MEMR32(src + 4u);
      if (h && isaac_fast_guest_range(h, 0x18u)) cnt0 = MEMR16(h + 4u);
    }
    int ok = can_snap ? isaac_fast_sp_copy(dst, src) : 0;
    uint32_t hd0 = ok ? MEMR32(dst) : 0, hd1 = ok ? MEMR32(dst + 4u) : 0;
    uint16_t hcnt = (ok && h) ? MEMR16(h + 4u) : 0;
    if (ok) { MEMW32(dst, d0); MEMW32(dst + 4u, d1); if (h) MEMW16(h + 4u, cnt0); }
    sub_0040c550__lifted(s);
    if (recomp_jmp_pending) recomp_run_pending(s);
    if (ok) {
      isaac_fastpath_count(0x40c550u, 2);
      if (s->EAX != dst || s->ESP != esp0 + 8u || MEMR32(dst) != hd0 || MEMR32(dst + 4u) != hd1
          || (h && MEMR16(h + 4u) != hcnt))
        isaac_fastpath_mismatch("sp_copy", MEMR32(dst + 4u), hd1);
    } else {
      isaac_fastpath_count(0x40c550u, 1);
    }
    return;
  }
  if (isaac_fast_sp_copy(dst, src)) {
    s->EAX = dst;
    s->EIP = MEMR32(s->ESP);
    s->ESP += 8u;
    return;
  }
  isaac_fastpath_count(0x40c550u, 1);
  sub_0040c550__lifted(s);
}
""",
    # KAGE SmartPointer dtor (0x0040c440): ECX = self, plain ret.
    0x0040c440: """void sub_0040c440(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x0040c440: host SmartPointer dtor (host_fastpath.c) */
  extern int isaac_fast_sp_dtor(uint32_t);
  RECOMP_VA(0x40c440u);
  int mode = isaac_fastpath_mode();
  uint32_t self = s->ECX;
  if (mode == 0) { isaac_fastpath_count(0x40c440u, 1); sub_0040c440__lifted(s); return; }
  if (mode == 2) {
    uint32_t esp0 = s->ESP, h = 0; uint16_t cnt0 = 0;
    int can_snap = isaac_fast_guest_range(self, 8u);
    if (can_snap) { h = MEMR32(self + 4u); if (h && isaac_fast_guest_range(h, 0x18u)) cnt0 = MEMR16(h + 4u); }
    int ok = can_snap ? isaac_fast_sp_dtor(self) : 0;
    uint16_t hcnt = (ok && h) ? MEMR16(h + 4u) : 0;
    if (ok && h) MEMW16(h + 4u, cnt0);
    sub_0040c440__lifted(s);
    if (recomp_jmp_pending) recomp_run_pending(s);
    if (ok) {
      isaac_fastpath_count(0x40c440u, 2);
      if (s->ESP != esp0 + 4u || (h && MEMR16(h + 4u) != hcnt))
        isaac_fastpath_mismatch("sp_dtor", h ? MEMR16(h + 4u) : 0u, hcnt);
    } else {
      isaac_fastpath_count(0x40c440u, 1);
    }
    return;
  }
  if (isaac_fast_sp_dtor(self)) {
    s->EIP = MEMR32(s->ESP);
    s->ESP += 4u;
    return;
  }
  isaac_fastpath_count(0x40c440u, 1);
  sub_0040c440__lifted(s);
}
""",
    # KAGE::GetTimeNs (0x00a68490): plain ret, EDX:EAX = nanoseconds.
    0x00a68490: """void sub_00a68490(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00a68490: host KAGE::GetTimeNs (host_shims_forward.c) */
  extern uint64_t isaac_time_qpc_ns(void);
  RECOMP_VA(0xa68490u);
  if (isaac_fastpath_mode() == 1) {
    uint64_t ns = isaac_time_qpc_ns();
    s->EAX = (uint32_t)ns;
    s->EDX = (uint32_t)(ns >> 32);
    s->EIP = MEMR32(s->ESP);
    s->ESP += 4u;
    return;
  }
  isaac_fastpath_count(0xa68490u, 1);
  sub_00a68490__lifted(s);
}
""",
    # ---- Release 30 Wave 3 fastpaths ----------------------------------------
    # ANM2::SpriteSheet::GetTexture (0x00408590): ECX = self, [esp+4] = out, ret 4.
    0x00408590: """void sub_00408590(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00408590: host ANM2::GetTexture (host_fastpath.c) */
  extern int isaac_fast_anm2_get_tex(uint32_t, uint32_t);
  RECOMP_VA(0x408590u);
  int mode = isaac_fastpath_mode();
  uint32_t self = s->ECX, out = MEMR32(s->ESP + 4u);
  if (mode == 0) { isaac_fastpath_count(0x408590u, 1); sub_00408590__lifted(s); return; }
  if (mode == 2) {
    uint32_t esp0 = s->ESP, d0 = 0, d1 = 0, h = 0; uint16_t cnt0 = 0;
    int can_snap = isaac_fast_guest_range(out, 8u) && isaac_fast_guest_range(self, 0xa0u);
    if (can_snap) {
      d0 = MEMR32(out); d1 = MEMR32(out + 4u); h = MEMR32(self + 0x9cu);
      if (h && isaac_fast_guest_range(h, 0x18u)) cnt0 = MEMR16(h + 4u);
    }
    int ok = can_snap ? isaac_fast_anm2_get_tex(self, out) : 0;
    uint32_t hd0 = ok ? MEMR32(out) : 0, hd1 = ok ? MEMR32(out + 4u) : 0;
    uint16_t hcnt = (ok && h) ? MEMR16(h + 4u) : 0;
    if (ok) { MEMW32(out, d0); MEMW32(out + 4u, d1); if (h) MEMW16(h + 4u, cnt0); }
    sub_00408590__lifted(s);
    if (recomp_jmp_pending) recomp_run_pending(s);
    if (ok) {
      isaac_fastpath_count(0x408590u, 2);
      if (s->EAX != out || s->ESP != esp0 + 8u || MEMR32(out) != hd0 || MEMR32(out + 4u) != hd1
          || (h && MEMR16(h + 4u) != hcnt))
        isaac_fastpath_mismatch("anm2_get_tex", MEMR32(out), hd0);
    } else {
      isaac_fastpath_count(0x408590u, 1);
    }
    return;
  }
  if (isaac_fast_anm2_get_tex(self, out)) {
    s->EAX = out;
    s->EIP = MEMR32(s->ESP);
    s->ESP += 8u;
    return;
  }
  isaac_fastpath_count(0x408590u, 1);
  sub_00408590__lifted(s);
}
""",
    # ANM2::RenderLayer early exit (0x00409120): ECX = layer, 5 args, ret 0x14.
    0x00409120: """void sub_00409120(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00409120: host ANM2::RenderLayer early skip (host_fastpath.c) */
  extern int isaac_fast_anm2_render_layer_skip(uint32_t, uint32_t, uint32_t);
  RECOMP_VA(0x409120u);
  int mode = isaac_fastpath_mode();
  if (mode != 0 && !g_reentry_eip) {
    uint32_t layer = s->ECX, frame = MEMR32(s->ESP + 8u), anm2 = MEMR32(s->ESP + 0x14u);
    if (isaac_fast_anm2_render_layer_skip(layer, frame, anm2)) {
      if (mode == 1) {
        s->EIP = MEMR32(s->ESP);
        s->ESP += 0x18u;
        return;
      }
      uint32_t esp0 = s->ESP;
      sub_00409120__lifted(s);
      if (recomp_jmp_pending) recomp_run_pending(s);
      isaac_fastpath_count(0x409120u, 2);
      if (s->ESP != esp0 + 0x18u)
        isaac_fastpath_mismatch("anm2_render_skip", s->ESP - esp0, 0x18u);
      return;
    }
  }
  isaac_fastpath_count(0x409120u, 1);
  sub_00409120__lifted(s);
}
""",
    # stb_vorbis copy_samples (0x00aa7e80): fastcall(ECX=channels, EDX=buf), cdecl stack, plain ret.
    0x00aa7e80: """void sub_00aa7e80(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00aa7e80: host stb_vorbis copy_samples (host_fastpath.c) */
  extern int isaac_fast_vorbis_interleave(int32_t, uint32_t, int32_t, uint32_t, int32_t, int32_t);
  RECOMP_VA(0xaa7e80u);
  int mode = isaac_fastpath_mode();
  if (mode == 0) { isaac_fastpath_count(0xaa7e80u, 1); sub_00aa7e80__lifted(s); return; }
  int32_t ch = (int32_t)s->ECX, num_c = (int32_t)MEMR32(s->ESP + 4u);
  uint32_t buf = s->EDX, data_pp = MEMR32(s->ESP + 8u);
  int32_t doff = (int32_t)MEMR32(s->ESP + 12u), len = (int32_t)MEMR32(s->ESP + 16u);
  if (mode == 2) {
    uint32_t esp0 = s->ESP;
    uint32_t nbytes = (len > 0 && ch > 0 && ch <= 8) ? (uint32_t)len * (uint32_t)ch * 2u : 0u;
    uint8_t *snap = NULL, *host = NULL;
    if (nbytes && nbytes <= 0x100000u && isaac_fast_guest_range(buf, nbytes)) {
      snap = (uint8_t *)malloc(nbytes);
      host = (uint8_t *)malloc(nbytes);
      if (snap && host) memcpy(snap, RECOMP_PTR(buf), nbytes);
    }
    int ok = isaac_fast_vorbis_interleave(ch, buf, num_c, data_pp, doff, len);
    if (ok && host && nbytes) {
      memcpy(host, RECOMP_PTR(buf), nbytes);
      memcpy(RECOMP_PTR(buf), snap, nbytes);
    }
    sub_00aa7e80__lifted(s);
    if (recomp_jmp_pending) recomp_run_pending(s);
    if (ok) {
      isaac_fastpath_count(0xaa7e80u, 2);
      if (s->ESP != esp0 + 4u || (host && nbytes && !isaac_fast_verify_equal(host, buf, nbytes)))
        isaac_fastpath_mismatch("vorbis_interleave", (uint32_t)len, (uint32_t)ch);
    } else {
      isaac_fastpath_count(0xaa7e80u, 1);
    }
    free(snap); free(host);
    return;
  }
  if (isaac_fast_vorbis_interleave(ch, buf, num_c, data_pp, doff, len)) {
    s->EIP = MEMR32(s->ESP);
    s->ESP += 4u;
    return;
  }
  isaac_fastpath_count(0xaa7e80u, 1);
  sub_00aa7e80__lifted(s);
}
""",
    # ---- Release 31 Vorbis pipeline fastpaths -------------------------------
    # stb_vorbis vorbis_finish_frame (0x00aa4f20): fastcall(ECX=f, EDX=len),
    # stack=(left, right), plain ret -> EAX.
    0x00aa4f20: """void sub_00aa4f20(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00aa4f20: host stb_vorbis vorbis_finish_frame (host_fastpath.c) */
  extern int isaac_fast_vorbis_finish_frame(uint32_t, int32_t, int32_t, int32_t, int32_t *);
  RECOMP_VA(0xaa4f20u);
  int mode = isaac_fastpath_mode();
  if (mode == 0 || g_reentry_eip) { isaac_fastpath_count(0xaa4f20u, 1); sub_00aa4f20__lifted(s); return; }
  uint32_t f = s->ECX;
  int32_t len = (int32_t)s->EDX, left = (int32_t)MEMR32(s->ESP + 4u), right = (int32_t)MEMR32(s->ESP + 8u);
  int32_t hret = 0;
  if (mode == 2) {
    uint32_t esp0 = s->ESP;
    int32_t ch = isaac_fast_guest_range(f, 0x59cu) ? (int32_t)MEMR32(f + 4u) : -1;
    int32_t prev = (ch > 0 && ch <= 16) ? (int32_t)MEMR32(f + 0x3f0u) : -1;
    int32_t copy_n = len > right ? (len - right) : 0;
    int32_t max_cb = (left + prev > len) ? (left + prev) : len;
    int32_t need_pw = prev > copy_n ? prev : copy_n;
    uint32_t cb_b = (max_cb > 0 && max_cb <= 16384) ? (uint32_t)max_cb * 4u : 0u;
    uint32_t pw_b = (need_pw > 0 && need_pw <= 16384) ? (uint32_t)need_pw * 4u : 0u;
    uint32_t tot = (ch > 0 && ch <= 16) ? (uint32_t)ch * (cb_b + pw_b) : 0u;
    uint8_t *snap = NULL, *host = NULL;
    int ok = 0;
    uint32_t prev0 = 0u, sout0 = 0u, hprev = 0u, hsout = 0u;
    if (ch > 0 && ch <= 16 && prev >= 0 && len >= 0 && left >= 0 && right >= 0 && tot <= 0x200000u) {
      snap = (uint8_t *)malloc(tot ? tot : 1u);
      host = (uint8_t *)malloc(tot ? tot : 1u);
      if (snap && host) {
        prev0 = MEMR32(f + 0x3f0u); sout0 = MEMR32(f + 0x598u);
        int rng_ok = 1;
        for (int32_t c = 0; c < ch; ++c) {
          uint32_t cbv = MEMR32(f + 0x330u + (uint32_t)c * 4u), pwv = MEMR32(f + 0x3b0u + (uint32_t)c * 4u);
          if ((cb_b && !isaac_fast_guest_range(cbv, cb_b)) || (pw_b && !isaac_fast_guest_range(pwv, pw_b))) { rng_ok = 0; break; }
          if (cb_b) memcpy(snap + (uint32_t)c * (cb_b + pw_b), RECOMP_PTR(cbv), cb_b);
          if (pw_b) memcpy(snap + (uint32_t)c * (cb_b + pw_b) + cb_b, RECOMP_PTR(pwv), pw_b);
        }
        if (rng_ok) ok = isaac_fast_vorbis_finish_frame(f, len, left, right, &hret);
        if (ok) {
          hprev = MEMR32(f + 0x3f0u); hsout = MEMR32(f + 0x598u);
          for (int32_t c = 0; c < ch; ++c) {
            uint32_t cbv = MEMR32(f + 0x330u + (uint32_t)c * 4u), pwv = MEMR32(f + 0x3b0u + (uint32_t)c * 4u);
            if (cb_b) { memcpy(host + (uint32_t)c * (cb_b + pw_b), RECOMP_PTR(cbv), cb_b); memcpy(RECOMP_PTR(cbv), snap + (uint32_t)c * (cb_b + pw_b), cb_b); }
            if (pw_b) { memcpy(host + (uint32_t)c * (cb_b + pw_b) + cb_b, RECOMP_PTR(pwv), pw_b); memcpy(RECOMP_PTR(pwv), snap + (uint32_t)c * (cb_b + pw_b) + cb_b, pw_b); }
          }
          MEMW32(f + 0x3f0u, prev0); MEMW32(f + 0x598u, sout0);
        }
      }
    }
    sub_00aa4f20__lifted(s);
    if (recomp_jmp_pending) recomp_run_pending(s);
    if (ok) {
      isaac_fastpath_count(0xaa4f20u, 2);
      int eq = (s->ESP == esp0 + 4u && (int32_t)s->EAX == hret && MEMR32(f + 0x3f0u) == hprev && MEMR32(f + 0x598u) == hsout);
      for (int32_t c = 0; eq && c < ch; ++c) {
        uint32_t cbv = MEMR32(f + 0x330u + (uint32_t)c * 4u), pwv = MEMR32(f + 0x3b0u + (uint32_t)c * 4u);
        if (cb_b && !isaac_fast_verify_equal(host + (uint32_t)c * (cb_b + pw_b), cbv, cb_b)) eq = 0;
        if (pw_b && !isaac_fast_verify_equal(host + (uint32_t)c * (cb_b + pw_b) + cb_b, pwv, pw_b)) eq = 0;
      }
      if (!eq) isaac_fastpath_mismatch("vorbis_finish_frame", s->EAX, (uint32_t)hret);
    } else {
      isaac_fastpath_count(0xaa4f20u, 1);
    }
    free(snap); free(host);
    return;
  }
  if (isaac_fast_vorbis_finish_frame(f, len, left, right, &hret)) {
    s->EAX = (uint32_t)hret;
    s->EIP = MEMR32(s->ESP);
    s->ESP += 4u;
    return;
  }
  isaac_fastpath_count(0xaa4f20u, 1);
  sub_00aa4f20__lifted(s);
}
""",
    # stb_vorbis compute_floor1 (0x00aa40e0): fastcall(ECX=f, EDX=map),
    # stack=(ch, n, output, finalY), plain ret -> EAX.
    0x00aa40e0: """void sub_00aa40e0(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00aa40e0: host stb_vorbis compute_floor1 (host_fastpath.c) */
  extern int isaac_fast_vorbis_compute_floor1(uint32_t, uint32_t, int32_t, int32_t, uint32_t, uint32_t, int32_t *);
  RECOMP_VA(0xaa40e0u);
  int mode = isaac_fastpath_mode();
  if (mode == 0 || g_reentry_eip) { isaac_fastpath_count(0xaa40e0u, 1); sub_00aa40e0__lifted(s); return; }
  uint32_t f = s->ECX, map = s->EDX;
  int32_t ch = (int32_t)MEMR32(s->ESP + 4u), n = (int32_t)MEMR32(s->ESP + 8u), hret = 0;
  uint32_t output = MEMR32(s->ESP + 12u), finalY = MEMR32(s->ESP + 16u);
  if (mode == 2) {
    uint32_t esp0 = s->ESP;
    int32_t n2 = n >> 1;
    uint32_t nb = (n2 > 0 && n2 <= 8192) ? (uint32_t)n2 * 4u : 0u;
    uint8_t *snap = NULL, *host = NULL;
    uint32_t err0 = 0u, herr = 0u;
    int ok = 0;
    if (nb && output && isaac_fast_guest_range(output, nb) && isaac_fast_guest_range(f, 0x118u)) {
      snap = (uint8_t *)malloc(nb); host = (uint8_t *)malloc(nb);
      if (snap && host) {
        memcpy(snap, RECOMP_PTR(output), nb); err0 = MEMR32(f + 0x74u);
        ok = isaac_fast_vorbis_compute_floor1(f, map, ch, n, output, finalY, &hret);
        if (ok) {
          memcpy(host, RECOMP_PTR(output), nb); herr = MEMR32(f + 0x74u);
          memcpy(RECOMP_PTR(output), snap, nb); MEMW32(f + 0x74u, err0);
        }
      }
    }
    sub_00aa40e0__lifted(s);
    if (recomp_jmp_pending) recomp_run_pending(s);
    if (ok) {
      isaac_fastpath_count(0xaa40e0u, 2);
      if (s->ESP != esp0 + 4u || (int32_t)s->EAX != hret || MEMR32(f + 0x74u) != herr
          || !isaac_fast_verify_equal(host, output, nb))
        isaac_fastpath_mismatch("vorbis_compute_floor1", s->EAX, (uint32_t)hret);
    } else {
      isaac_fastpath_count(0xaa40e0u, 1);
    }
    free(snap); free(host);
    return;
  }
  if (isaac_fast_vorbis_compute_floor1(f, map, ch, n, output, finalY, &hret)) {
    s->EAX = (uint32_t)hret;
    s->EIP = MEMR32(s->ESP);
    s->ESP += 4u;
    return;
  }
  isaac_fastpath_count(0xaa40e0u, 1);
  sub_00aa40e0__lifted(s);
}
""",
    # stb_vorbis decode_residue (0x00aa2850): fastcall(ECX=f, EDX=res_bufs),
    # stack=(ch, n2, rn, do_not_decode), plain ret.
    0x00aa2850: """void sub_00aa2850(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00aa2850: host stb_vorbis decode_residue (host_fastpath.c) */
  extern int isaac_vorbis_guest_get8(CpuState *, uint32_t);
  extern int isaac_fast_vorbis_decode_residue(uint32_t, uint32_t, int32_t, int32_t, uint32_t, uint32_t,
                                              CpuState *, int (*)(CpuState *, uint32_t));
  extern void *isaac_fast_vorbis_res_snap(uint32_t, uint32_t, uint32_t, int32_t);
  extern void isaac_fast_vorbis_res_restore(const void *);
  extern int isaac_fast_vorbis_res_equal(const void *);
  RECOMP_VA(0xaa2850u);
  int mode = isaac_fastpath_mode();
  if (mode == 0 || g_reentry_eip) { isaac_fastpath_count(0xaa2850u, 1); sub_00aa2850__lifted(s); return; }
  uint32_t f = s->ECX, rbufs = s->EDX;
  int32_t ch = (int32_t)MEMR32(s->ESP + 4u), n2 = (int32_t)MEMR32(s->ESP + 8u);
  uint32_t rn = MEMR32(s->ESP + 12u), dnd = MEMR32(s->ESP + 16u);
  if (mode == 2) {
    uint32_t esp0 = s->ESP;
    uint32_t o0 = (ch == 2 && isaac_fast_guest_range(rbufs, 8u)) ? MEMR32(rbufs) : 0u;
    uint32_t o1 = (ch == 2 && isaac_fast_guest_range(rbufs, 8u)) ? MEMR32(rbufs + 4u) : 0u;
    void *before = (ch == 2) ? isaac_fast_vorbis_res_snap(f, o0, o1, n2) : NULL;
    int ok = before ? isaac_fast_vorbis_decode_residue(f, rbufs, ch, n2, rn, dnd, NULL, NULL) : 0;
    void *after = ok ? isaac_fast_vorbis_res_snap(f, o0, o1, n2) : NULL;
    if (before) isaac_fast_vorbis_res_restore(before);
    sub_00aa2850__lifted(s);
    if (recomp_jmp_pending) recomp_run_pending(s);
    if (after) {
      isaac_fastpath_count(0xaa2850u, 2);
      if (s->ESP != esp0 + 4u || !isaac_fast_vorbis_res_equal(after))
        isaac_fastpath_mismatch("vorbis_decode_residue", rn, (uint32_t)n2);
      free(after);
    } else {
      isaac_fastpath_count(0xaa2850u, 1);
    }
    free(before);
    return;
  }
  if (isaac_fast_vorbis_decode_residue(f, rbufs, ch, n2, rn, dnd, s, isaac_vorbis_guest_get8)) {
    s->EIP = MEMR32(s->ESP);
    s->ESP += 4u;
    return;
  }
  isaac_fastpath_count(0xaa2850u, 1);
  sub_00aa2850__lifted(s);
}
""",
    # stb_vorbis vorbis_decode_packet_rest (0x00aa44d0): fastcall(ECX=f, EDX=len_p),
    # stack=(m, left_start, left_end, right_start, right_end, p_left), plain ret -> EAX.
    0x00aa44d0: """void sub_00aa44d0(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00aa44d0: host stb_vorbis vorbis_decode_packet_rest (host_fastpath.c) */
  extern int isaac_vorbis_guest_get8(CpuState *, uint32_t);
  extern int isaac_fast_vorbis_decode_packet_rest(uint32_t, uint32_t, uint32_t, int32_t, int32_t,
                                                  int32_t, int32_t, uint32_t, CpuState *,
                                                  int (*)(CpuState *, uint32_t), int32_t *);
  extern void *isaac_fast_vorbis_pkt_snap(uint32_t, uint32_t, uint32_t, uint32_t);
  extern void isaac_fast_vorbis_pkt_restore(const void *);
  extern int isaac_fast_vorbis_pkt_equal(const void *);
  RECOMP_VA(0xaa44d0u);
  int mode = isaac_fastpath_mode();
  if (mode == 0 || g_reentry_eip) { isaac_fastpath_count(0xaa44d0u, 1); sub_00aa44d0__lifted(s); return; }
  uint32_t f = s->ECX, len_p = s->EDX, m = MEMR32(s->ESP + 4u);
  int32_t ls = (int32_t)MEMR32(s->ESP + 8u), le = (int32_t)MEMR32(s->ESP + 12u);
  int32_t rs = (int32_t)MEMR32(s->ESP + 16u), re = (int32_t)MEMR32(s->ESP + 20u);
  uint32_t p_left = MEMR32(s->ESP + 24u);
  int32_t hret = 0;
  if (mode == 2) {
    uint32_t esp0 = s->ESP;
    void *before = isaac_fast_vorbis_pkt_snap(f, len_p, p_left, m);
    int ok = before ? isaac_fast_vorbis_decode_packet_rest(f, len_p, m, ls, le, rs, re, p_left, NULL, NULL, &hret) : 0;
    void *after = ok ? isaac_fast_vorbis_pkt_snap(f, len_p, p_left, m) : NULL;
    if (before) isaac_fast_vorbis_pkt_restore(before);
    sub_00aa44d0__lifted(s);
    if (recomp_jmp_pending) recomp_run_pending(s);
    if (after) {
      isaac_fastpath_count(0xaa44d0u, 2);
      if (s->ESP != esp0 + 4u || (int32_t)s->EAX != hret || !isaac_fast_vorbis_pkt_equal(after))
        isaac_fastpath_mismatch("vorbis_decode_packet_rest", s->EAX, (uint32_t)hret);
      free(after);
    } else {
      isaac_fastpath_count(0xaa44d0u, 1);
    }
    free(before);
    return;
  }
  if (isaac_fast_vorbis_decode_packet_rest(f, len_p, m, ls, le, rs, re, p_left, s, isaac_vorbis_guest_get8, &hret)) {
    s->EAX = (uint32_t)hret;
    s->EIP = MEMR32(s->ESP);
    s->ESP += 4u;
    return;
  }
  isaac_fastpath_count(0xaa44d0u, 1);
  sub_00aa44d0__lifted(s);
}
""",
    # KAGE SmartPointer::operator= (0x0040c3b0): ECX = dst, [esp+4] = src, ret 4.
    0x0040c3b0: """void sub_0040c3b0(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x0040c3b0: host SmartPointer::operator= (host_fastpath.c) */
  extern int isaac_fast_sp_assign(uint32_t, uint32_t);
  RECOMP_VA(0x40c3b0u);
  int mode = isaac_fastpath_mode();
  uint32_t dst = s->ECX, src = MEMR32(s->ESP + 4u);
  if (mode == 0 || g_reentry_eip) { isaac_fastpath_count(0x40c3b0u, 1); sub_0040c3b0__lifted(s); return; }
  if (mode == 2) {
    uint32_t esp0 = s->ESP, d0 = 0, d1 = 0, oh = 0, nh = 0;
    uint16_t ocnt0 = 0, ncnt0 = 0;
    int can_snap = isaac_fast_guest_range(dst, 8u) && isaac_fast_guest_range(src, 8u);
    if (can_snap) {
      d0 = MEMR32(dst); d1 = MEMR32(dst + 4u); oh = d1; nh = MEMR32(src + 4u);
      if (oh && isaac_fast_guest_range(oh, 0x18u)) ocnt0 = MEMR16(oh + 4u);
      if (nh && isaac_fast_guest_range(nh, 0x18u)) ncnt0 = MEMR16(nh + 4u);
    }
    int ok = can_snap ? isaac_fast_sp_assign(dst, src) : 0;
    uint32_t hd0 = ok ? MEMR32(dst) : 0, hd1 = ok ? MEMR32(dst + 4u) : 0;
    uint16_t hocnt = (ok && oh) ? MEMR16(oh + 4u) : 0, hncnt = (ok && nh) ? MEMR16(nh + 4u) : 0;
    if (ok) {
      MEMW32(dst, d0); MEMW32(dst + 4u, d1);
      if (oh) MEMW16(oh + 4u, ocnt0);
      if (nh && nh != oh) MEMW16(nh + 4u, ncnt0);
    }
    sub_0040c3b0__lifted(s);
    if (recomp_jmp_pending) recomp_run_pending(s);
    if (ok) {
      isaac_fastpath_count(0x40c3b0u, 2);
      if (s->EAX != dst || s->ESP != esp0 + 8u || MEMR32(dst) != hd0 || MEMR32(dst + 4u) != hd1
          || (oh && MEMR16(oh + 4u) != hocnt) || (nh && MEMR16(nh + 4u) != hncnt))
        isaac_fastpath_mismatch("sp_assign", MEMR32(dst + 4u), hd1);
    } else {
      isaac_fastpath_count(0x40c3b0u, 1);
    }
    return;
  }
  if (isaac_fast_sp_assign(dst, src)) {
    s->EAX = dst;
    s->EIP = MEMR32(s->ESP);
    s->ESP += 8u;
    return;
  }
  isaac_fastpath_count(0x40c3b0u, 1);
  sub_0040c3b0__lifted(s);
}
""",
    # QuadBatch::SetTexture/State (0x00a66e30): ECX = self, [esp+4] = tex_ptr, ret 4.
    0x00a66e30: """void sub_00a66e30(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00a66e30: host texture-map O(1) cache + batch state (host_fastpath.c) */
  extern int isaac_fast_a66e30(uint32_t, uint32_t);
  RECOMP_VA(0xa66e30u);
  int mode = isaac_fastpath_mode();
  uint32_t self = s->ECX, tex = MEMR32(s->ESP + 4u);
  if (mode == 0 || g_reentry_eip) { isaac_fastpath_count(0xa66e30u, 1); sub_00a66e30__lifted(s); return; }
  if (mode == 2) {
    uint32_t esp0 = s->ESP;
    uint8_t snap_self[0x38], host_self[0x38];
    uint32_t oh = 0u, nh = 0u, dbeg = 0u, dbytes = 0u;
    uint16_t ocnt0 = 0u, ncnt0 = 0u, hocnt = 0u, hncnt = 0u;
    uint8_t *snap_v = NULL, *host_v = NULL;
    int ok = 0;
    if (isaac_fast_guest_range(self, 0x38u)) {
      memcpy(snap_self, RECOMP_PTR(self), 0x38u);
      oh = MEMR32(self + 0xcu);
      if (oh && isaac_fast_guest_range(oh, 0x18u)) ocnt0 = MEMR16(oh + 4u);
      uint32_t shader = MEMR32(0x00c379b8u);
      if (shader && isaac_fast_guest_range(shader, 0x4cu)) {
        uint32_t sb = MEMR32(shader + 0x40u), se = MEMR32(shader + 0x44u);
        dbeg = MEMR32(self + 0x28u);
        uint32_t dcap = MEMR32(self + 0x30u);
        if (se >= sb && dcap >= dbeg && se - sb <= dcap - dbeg) {
          /* An oversized vector must not be mistaken for an empty snapshot. */
          dbytes = se - sb;
          if (dbytes && dbytes <= 0x10000u && isaac_fast_guest_range(dbeg, dbytes)) {
            snap_v = (uint8_t *)malloc(dbytes); host_v = (uint8_t *)malloc(dbytes);
            if (snap_v && host_v) memcpy(snap_v, RECOMP_PTR(dbeg), dbytes);
          }
        }
      }
      if (!dbytes || (snap_v && host_v)) {
        ok = isaac_fast_a66e30(self, tex);
        if (ok) {
          memcpy(host_self, RECOMP_PTR(self), 0x38u);
          nh = MEMR32(self + 0xcu);
          if (oh) hocnt = MEMR16(oh + 4u);
          if (nh) { hncnt = MEMR16(nh + 4u); ncnt0 = (nh == oh) ? ocnt0 : (uint16_t)(hncnt - 1u); }
          if (dbytes) { memcpy(host_v, RECOMP_PTR(dbeg), dbytes); memcpy(RECOMP_PTR(dbeg), snap_v, dbytes); }
          memcpy(RECOMP_PTR(self), snap_self, 0x38u);
          if (oh) MEMW16(oh + 4u, ocnt0);
          if (nh && nh != oh) MEMW16(nh + 4u, ncnt0);
        }
      }
    }
    sub_00a66e30__lifted(s);
    if (recomp_jmp_pending) recomp_run_pending(s);
    if (ok) {
      isaac_fastpath_count(0xa66e30u, 2);
      if (s->ESP != esp0 + 8u || memcmp(RECOMP_PTR(self), host_self, 0x38u) != 0
          || (oh && MEMR16(oh + 4u) != hocnt) || (nh && MEMR16(nh + 4u) != hncnt)
          || (dbytes && !isaac_fast_verify_equal(host_v, dbeg, dbytes)))
        isaac_fastpath_mismatch("a66e30", tex, MEMR32(self + 8u));
    } else {
      isaac_fastpath_count(0xa66e30u, 1);
    }
    free(snap_v); free(host_v);
    return;
  }
  if (isaac_fast_a66e30(self, tex)) {
    s->EIP = MEMR32(s->ESP);
    s->ESP += 8u;
    return;
  }
  isaac_fastpath_count(0xa66e30u, 1);
  sub_00a66e30__lifted(s);
}
""",
    # ---- Release 31 Hog #2 WebGL + QuadBatch fastpaths (host_gl_fast.c) ----
    # QuadBatch::PackQuads (0x00a671b0): ECX=self, [ESP+4]=uvs, [ESP+8]=quads, [ESP+12]=count, ret 0x10.
    0x00a671b0: """void sub_00a671b0(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00a671b0: zero-alloc native QuadBatch vertex packer (host_gl_fast.c) */
  extern int isaac_fast_quad_pack_all(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t *);
  extern int isaac_fast_quad_pack_verify_run(uint32_t, uint32_t, uint32_t, uint32_t);
  extern void isaac_fast_quad_pack_verify_check(uint32_t);
  RECOMP_VA(0xa671b0u);
  int mode = isaac_fastpath_mode();
  if (mode != 0 && !g_reentry_eip) {
    uint32_t self = s->ECX, uvs = MEMR32(s->ESP + 4u), quads = MEMR32(s->ESP + 8u), count = MEMR32(s->ESP + 12u);
    if (mode == 1) {
      uint32_t dst = 0u;
      if (isaac_fast_quad_pack_all(self, uvs, quads, count, &dst)) {
        s->EAX = dst;
        s->EIP = MEMR32(s->ESP);
        s->ESP += 0x14u;
        return;
      }
    } else {
      int vok = isaac_fast_quad_pack_verify_run(self, uvs, quads, count);
      sub_00a671b0__lifted(s);
      if (recomp_jmp_pending) recomp_run_pending(s);
      if (vok) isaac_fast_quad_pack_verify_check(s->EAX);
      else isaac_fastpath_count(0xa671b0u, 1);
      return;
    }
  }
  isaac_fastpath_count(0xa671b0u, 1);
  sub_00a671b0__lifted(s);
}
""",
    # QuadBatch::Flush (0x00a67bd0): ECX=self, plain ret, returns EAX=nbytes.
    0x00a67bd0: """void sub_00a67bd0(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00a67bd0: direct WebGL2 QuadBatch::Flush (host_gl_fast.c) */
  extern int isaac_fast_quad_flush(uint32_t, uint32_t *);
  RECOMP_VA(0xa67bd0u);
  if (isaac_fastpath_mode() == 1 && !g_reentry_eip) {
    uint32_t nbytes = 0u;
    if (isaac_fast_quad_flush(s->ECX, &nbytes)) {
      s->EAX = nbytes;
      s->EIP = MEMR32(s->ESP);
      s->ESP += 4u;
      return;
    }
  }
  isaac_fastpath_count(0xa67bd0u, 1);
  sub_00a67bd0__lifted(s);
}
""",
    # OpenGLShader::BindVertexAttribs (0x00a24ca0): ECX=shader, [ESP+4]=base_ptr, [ESP+12]=stride, ret 0xc.
    0x00a24ca0: """void sub_00a24ca0(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00a24ca0: cached vertex attrib bind (host_gl_fast.c) */
  extern int isaac_fast_shader_bind_attribs(uint32_t, uint32_t, uint32_t);
  RECOMP_VA(0xa24ca0u);
  if (isaac_fastpath_mode() == 1 && !g_reentry_eip) {
    if (isaac_fast_shader_bind_attribs(s->ECX, MEMR32(s->ESP + 4u), MEMR32(s->ESP + 12u))) {
      s->EIP = MEMR32(s->ESP);
      s->ESP += 0x10u;
      return;
    }
  }
  isaac_fastpath_count(0xa24ca0u, 1);
  sub_00a24ca0__lifted(s);
}
""",
    # OpenGLShader::UnbindVertexAttribs (0x00a24dd0): ECX=shader, ret 0xc.
    0x00a24dd0: """void sub_00a24dd0(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00a24dd0: cached vertex attrib unbind (host_gl_fast.c) */
  extern int isaac_fast_shader_unbind_attribs(uint32_t);
  RECOMP_VA(0xa24dd0u);
  if (isaac_fastpath_mode() == 1 && !g_reentry_eip) {
    if (isaac_fast_shader_unbind_attribs(s->ECX)) {
      s->EIP = MEMR32(s->ESP);
      s->ESP += 0x10u;
      return;
    }
  }
  isaac_fastpath_count(0xa24dd0u, 1);
  sub_00a24dd0__lifted(s);
}
""",
}


# Observe-only wrappers. Contract, pinned by tests/recomp-fastpath.test.js:
# each calls its lifted body exactly once and touches neither EIP nor ESP, so
# the guest cannot tell a probed function from an unprobed one. Logging is off
# unless ISAAC_PROBE=1.
#
# --- hooks of the REPENTOGON-compatible layer (round 102) -------------------
# A callback of that layer is a handler before and after a game function
# (host_rgon.c): each function below is wrapped the way the fast paths are,
# and its wrapper tests one byte -- is a handler installed in this slot --
# before it does anything else, so a function nobody hooked costs that test.
# The slot numbers are the layer's (scripts/recomp/rgon/rgon.lua names them);
# a slot is never reused for another function. Addresses are this
# executable's (v1.9.7.17), read off the game's own Lua registration
# (0x00866960: `push <method>; push <"Name">; call addFunction`), not found by
# REPENTOGON's signatures, most of which do not match this build.
# Round 103: the list is generated and checked by
# scripts/recomp/rgon/tools/hook_table.py (each address against the Lua
# registration, the signatures that still match, or the class's virtual table
# found through RTTI); edit it there.
RGON_HOOKS: list[tuple[int, int, str]] = [
    (0, 0x0075f0e0, "Entity_Player::AddCollectible"),    # ret 0x18; reg EntityPlayer.AddCollectible
    (1, 0x00771d30, "Entity_Player::AddTrinket"),    # ret 0x8; reg EntityPlayer.AddTrinket
    (2, 0x006e30a0, "Entity_Pickup::Morph"),    # ret 0x18; reg EntityPickup.Morph
    (3, 0x009a3eb0, "HUD::Render"),    # ret 0x0; reg HUD.Render
    (4, 0x009a2990, "HUD::Update"),    # ret 0x0; reg HUD.Update
    (5, 0x009a2b30, "HUD::PostUpdate"),    # ret 0x0; reg HUD.PostUpdate; sig HUD::PostUpdate
    (6, 0x007466d0, "Level::SetStage"),    # ret 0x8; reg Level.SetStage; sig Level::SetStage
    (7, 0x007e1d50, "MusicManager::Play"),    # ret 0x8; reg MusicManager.Play; sig Music::Play
    (8, 0x007e1e70, "MusicManager::Crossfade"),    # ret 0x8; reg MusicManager.Crossfade
    (9, 0x0092dc30, "SFXManager::Play"),    # ret 0x18; reg SFXManager.Play; sig SoundEffects::Play
    (10, 0x006f9770, "Game::End"),    # ret 0x4; reg Game.End; sig Game::End
    (11, 0x008f30d0, "ModManager::LoadConfigs"),    # ret 0x0; asm
    (13, 0x007ad860, "Entity_Player::TriggerTrinketAdded"),    # ret 0x8; sig Entity_Player::TriggerTrinketAdded
    (14, 0x007adb30, "Entity_Player::TriggerTrinketRemoved"),    # ret 0x4; sig Entity_Player::TriggerTrinketRemoved
    (15, 0x0099b520, "Entity_Player::InitPreLevelInitStats"),    # ret ?; sig Entity_Player::InitPreLevelInitStats
    (16, 0x00612970, "Entity_Familiar::GetFollowerPriority"),    # ret 0x0; sig Entity_Familiar::GetFollowerPriority
    (17, 0x0073fc80, "Level::ChangeRoom"),    # ret 0x8; reg Level.ChangeRoom; sig Level::ChangeRoom
    (18, 0x00959e70, "Manager::SetSaveSlot"),    # ret 0x4; sig Manager::SetSaveSlot
    (19, 0x0075d1d0, "Entity_Player::AddCostume"),    # ret 0x8; reg EntityPlayer.AddCostume; sig Entity_Player::AddCostume
    (20, 0x0075d850, "Entity_Player::RemoveCostume"),    # ret 0x4; reg EntityPlayer.RemoveCostume; sig Entity_Player::RemoveCostume
    (21, 0x006bb790, "Game::RestoreState"),    # ret 0x0; sig Game::RestoreState
    (22, 0x007ebca0, "Room::SpawnGridEntity"),    # ret 0x14; reg Room.SpawnGridEntity; sig Room::SpawnGridEntity
    (23, 0x00709db0, "GridEntity::Init"),    # ret 0x4; sig GridEntity::Init
    (24, 0x0082f1c0, "RoomTransition::StartBossIntro"),    # ret 0x8; sig RoomTransition::StartBossIntro
    (25, 0x0078dff0, "Entity_Player::RenderHead"),    # ret 0x4; reg EntityPlayer.RenderHead; sig Entity_Player::RenderHead
    (26, 0x0078dde0, "Entity_Player::RenderBody"),    # ret 0x4; reg EntityPlayer.RenderBody; sig Entity_Player::RenderBody
    (27, 0x007a2220, "Entity_Player::Revive"),    # ret 0x0; reg EntityPlayer.Revive; sig Entity_Player::Revive
    (28, 0x009ad210, "ItemOverlay::Show"),    # ret 0xc; sig ItemOverlay::Show
    (29, 0x007cafe0, "Entity_Player::GetHealthType"),    # ret 0x0; sig Entity_Player::GetHealthType
    (30, 0x007cae60, "Entity_Player::GetHeartLimit"),    # ret 0x4; reg EntityPlayer.GetHeartLimit
    (31, 0x00929a20, "PersistentGameData::TryUnlock"),    # ret 0x4; sig PersistentGameData::TryUnlock
    (32, 0x007b2230, "Entity_Player::UseCard"),    # ret 0x8; reg EntityPlayer.UseCard
    (33, 0x007c4180, "Entity_Player::UsePill"),    # ret 0xc; reg EntityPlayer.UsePill
    (34, 0x00758a70, "Entity_Player::AddHearts"),    # ret 0xc; reg EntityPlayer.AddHearts; sig Entity_Player::AddHearts
    (35, 0x007588a0, "Entity_Player::AddMaxHearts"),    # ret 0x8; reg EntityPlayer.AddMaxHearts; sig Entity_Player::AddMaxHearts
    (36, 0x00758d00, "Entity_Player::AddSoulHearts"),    # ret 0x8; reg EntityPlayer.AddSoulHearts
    (37, 0x00758f90, "Entity_Player::AddBlackHearts"),    # ret 0x4; reg EntityPlayer.AddBlackHearts; sig Entity_Player::AddBlackHearts
    (38, 0x007ca840, "Entity_Player::AddBoneHearts"),    # ret 0x4; reg EntityPlayer.AddBoneHearts; sig Entity_Player::AddBoneHearts
    (39, 0x007d2fc0, "Entity_Player::AddRottenHearts"),    # ret 0x8; reg EntityPlayer.AddRottenHearts; sig Entity_Player::AddRottenHearts
    (40, 0x00758c20, "Entity_Player::AddEternalHearts"),    # ret 0x4; reg EntityPlayer.AddEternalHearts; sig Entity_Player::AddEternalHearts
    (41, 0x007c9d10, "Entity_Player::AddGoldenHearts"),    # ret 0x8; reg EntityPlayer.AddGoldenHearts; sig Entity_Player::AddGoldenHearts
    (42, 0x007d2a40, "Entity_Player::AddBrokenHearts"),    # ret 0x4; reg EntityPlayer.AddBrokenHearts; sig Entity_Player::AddBrokenHearts
    (43, 0x006ad500, "Entity::AddPoison"),    # ret 0x10; reg Entity.AddPoison; sig Entity::AddPoison
    (44, 0x006ad3c0, "Entity::AddFreeze"),    # ret 0xc; reg Entity.AddFreeze; sig Entity::AddFreeze
    (45, 0x006ae280, "Entity::AddBurn"),    # ret 0x10; reg Entity.AddBurn; sig Entity::AddBurn
    (46, 0x006ad870, "Entity::AddCharmed"),    # ret 0x10; reg Entity.AddCharmed; sig Entity::AddCharmed
    (47, 0x006add70, "Entity::AddConfusion"),    # ret 0xc; reg Entity.AddConfusion; sig Entity::AddConfusion
    (48, 0x006ae0a0, "Entity::AddFear"),    # ret 0xc; reg Entity.AddFear
    (49, 0x006adf40, "Entity::AddMidasFreeze"),    # ret 0xc; reg Entity.AddMidasFreeze; sig Entity::AddMidasFreeze
    (50, 0x006b5c10, "Entity::AddShrink"),    # ret 0x10; reg Entity.AddShrink; sig Entity::AddShrink
    (51, 0x006ad750, "Entity::AddSlowing"),    # ret 0x3c; reg Entity.AddSlowing; sig Entity::AddSlowing
    (52, 0x006b7a80, "Entity::AddKnockback"),    # ret 0x10; sig Entity::AddKnockback
    (53, 0x007ac7e0, "Entity_Player::DischargeActiveItem"),    # ret 0x8; reg EntityPlayer.DischargeActiveItem
    (54, 0x00771800, "Entity_Player::DropTrinket"),    # ret 0x8; reg EntityPlayer.DropTrinket
    (55, 0x006e6e40, "Entity_Pickup::TryOpenChest"),    # ret 0x4; reg EntityPickup.TryOpenChest
    (56, 0x006ff2a0, "Game::BombDamage"),    # ret 0x30; reg Game.BombDamage
    (57, 0x007009a0, "Game::BombTearflagEffects"),    # ret 0x20; reg Game.BombTearflagEffects
    (58, 0x006c0f30, "Entity_NPC::Morph"),    # ret 0x10; reg EntityNPC.Morph; sig Entity_NPC::Morph
    (59, 0x008068f0, "Room::TriggerClear"),    # ret 0x4; reg Room.TriggerClear; sig Room::TriggerClear
    (60, 0x0078f840, "Entity_Player::RemoveCollectible"),    # ret 0x10; reg EntityPlayer.RemoveCollectible
    (61, 0x007bf6c0, "Entity_Player::GetTearHitParams"),    # ret ?; reg EntityPlayer.GetTearHitParams
    (62, 0x006fadc0, "Game::Update"),    # ret 0x0; reg Game.Update
    (63, 0x00790af0, "Entity_Player::FireTear"),    # ret 0x18; reg EntityPlayer.FireTear
    (64, 0x007a0970, "Entity_Player::FireBomb"),    # ret 0xc; reg EntityPlayer.FireBomb
    (65, 0x007a0f50, "Entity_Player::FireBrimstone"),    # ret 0xc; reg EntityPlayer.FireBrimstone
    (66, 0x007aab70, "Entity_Player::FireTechLaser"),    # ret 0x1c; reg EntityPlayer.FireTechLaser; sig Entity_Player::FireTechLaser
    (67, 0x007cb230, "Entity_Player::FireTechXLaser"),    # ret 0x14; reg EntityPlayer.FireTechXLaser; sig Entity_Player::FireTechXLaser
    (68, 0x007aded0, "Entity_Player::FireKnife"),    # ret 0x14; reg EntityPlayer.FireKnife; sig Entity_Player::FireKnife
    (69, 0x007ae1d0, "Entity_Player::FireBrimstoneBall"),    # ret 0x18; sig Entity_Player::FireBrimstoneBall
    (70, 0x005b39d0, "Entity_Player::UseActiveItem"),    # ret 0x14; reg EntityPlayer.UseActiveItem
    (71, 0x00781b90, "Entity_Player::GetMultiShotParams"),    # ret 0x8; reg EntityPlayer.GetMultiShotParams; sig Entity_Player::GetMultiShotParams
    (72, 0x00802980, "Room::Update"),    # ret ?; reg Room.Update
    (73, 0x0080f200, "Room::Render"),    # ret 0x0; reg Room.Render
    (74, 0x00763570, "Entity_Player::EvaluateItems"),    # ret 0x0; reg EntityPlayer.EvaluateItems
    (75, 0x00771f60, "Entity_Player::TryRemoveTrinket"),    # ret 0x4; reg EntityPlayer.TryRemoveTrinket
    (76, 0x006fd7c0, "Game::StartRoomTransition"),    # ret 0x14; reg Game.StartRoomTransition
    (77, 0x00639750, "Entity_Familiar::FireProjectile"),    # ret 0x8; reg EntityFamiliar.FireProjectile
    (78, 0x006cb2e0, "Entity_NPC::FireProjectiles"),    # ret 0x10; reg EntityNPC.FireProjectiles; sig Entity_NPC::FireProjectiles
    (79, 0x006fbc10, "Game::Render"),    # ret ?; reg Game.Render
    (80, 0x0078ff90, "Entity_Player::TriggerCollectibleRemoved"),    # ret 0x4; asm
    (81, 0x007a6680, "Entity_Player::TriggerRoomExit"),    # ret 0x4; asm
    (82, 0x007bc740, "Entity_Player::InitPostLevelInitStats"),    # ret 0x0; asm
    (83, 0x008453c0, "PlayerHUD::RenderActiveItem"),    # ret 0x18; asm
    (84, 0x009555c0, "Manager::Render"),    # ret 0x0; asm
    (85, 0x00930220, "TemporaryEffects::AddEffect"),    # ret 0xc; asm
    (86, 0x00793970, "Entity_Player::TriggerEffectRemoved"),    # ret 0x8; asm
    (87, 0x007911f0, "Entity_Player::GetActiveMaxCharge"),    # ret 0xc; asm
    (88, 0x00791380, "Entity_Player::GetActiveMinUsableCharge"),    # ret 0x4; asm
    (89, 0x007f2800, "Room::Init"),    # ret 0x8; asm
    (90, 0x00744940, "Level::Init"),    # ret 0x4; asm
    (91, 0x0067af60, "Entity_Tear::ApplyTearFlagEffects"),    # ret 0x0; sig Entity_Tear::ApplyTearFlagEffects; asm
    (92, 0x007a8fd0, "Entity_Player::TriggerRoomClear"),    # ret 0x0; asm
    (93, 0x007a8350, "Entity_Player::TriggerNewRoom_TemporaryEffects"),    # ret 0x0; asm
    (94, 0x007a4ba0, "Entity_Player::TriggerNewStage"),    # ret 0x4; asm
    (95, 0x006acb00, "Entity::Remove"),    # ret 0x0; sig Remove; asm
    (96, 0x00846ff0, "PlayerHUD::RenderTrinket"),    # ret 0x14; asm
    (97, 0x007ebd50, "Room::SpawnGridEntityDesc"),    # ret 0x8; sig Room::SpawnGridEntityDesc
    (98, 0x004199d0, "Room::RenderEntityPass_004199d0"),    # ret 0x8; asm
    (99, 0x008151e0, "Room::GetShopItemPrice"),    # ret 0x10; asm
    (169, 0x0094d500, "Menu_Character::UpdateRotations"),    # ret 0x0; sig Menu_Character::UpdateRotations
    (100, 0x006a93a0, "Entity::Init"),    # ret 0x10; sig Init; vtable 0x00b6730c slot 1
    (101, 0x00755470, "Entity_Player::Init"),    # ret 0x10; vtable 0x00b6bdd0 slot 1
    (102, 0x006b8b20, "Entity_NPC::Init"),    # ret 0x10; vtable 0x00b67468 slot 1
    (103, 0x006e02f0, "Entity_Pickup::Init"),    # ret 0x10; vtable 0x00b67f24 slot 1
    (104, 0x006660a0, "Entity_Tear::Init"),    # ret 0x10; vtable 0x00b64eac slot 1
    (105, 0x0060de70, "Entity_Familiar::Init"),    # ret 0x10; sig Init#EntityFamiliar.zhl#173; vtable 0x00b6491c slot 1
    (106, 0x005cdb20, "Entity_Effect::Init"),    # ret 0x10; vtable 0x00b63bdc slot 1
    (107, 0x006a2050, "Entity_Bomb::Init"),    # ret 0x10; vtable 0x00b670f4 slot 1
    (108, 0x0096f590, "Entity_Laser::Init"),    # ret 0x10; sig Init#EntityLaser.zhl#189; vtable 0x00b7cd40 slot 1
    (109, 0x00960c10, "Entity_Knife::Init"),    # ret 0x10; vtable 0x00b7cb4c slot 1
    (110, 0x00652b90, "Entity_Projectile::Init"),    # ret 0x10; vtable 0x00b64990 slot 1
    (111, 0x0065d200, "Entity_Slot::Init"),    # ret 0x10; vtable 0x00b64c50 slot 1
    (112, 0x006ae820, "Entity::Update"),    # ret 0x0; vtable 0x00b6730c slot 3
    (113, 0x00782af0, "Entity_Player::Update"),    # ret 0x0; vtable 0x00b6bdd0 slot 3
    (114, 0x006c4b30, "Entity_NPC::Update"),    # ret 0x0; vtable 0x00b67468 slot 3
    (115, 0x006e3940, "Entity_Pickup::Update"),    # ret 0x0; vtable 0x00b67f24 slot 3
    (116, 0x006670f0, "Entity_Tear::Update"),    # ret 0x0; vtable 0x00b64eac slot 3
    (117, 0x0061da10, "Entity_Familiar::Update"),    # ret 0x0; vtable 0x00b6491c slot 3
    (118, 0x005d4380, "Entity_Effect::Update"),    # ret 0x0; vtable 0x00b63bdc slot 3
    (119, 0x006a24d0, "Entity_Bomb::Update"),    # ret 0x0; vtable 0x00b670f4 slot 3
    (120, 0x00977cc0, "Entity_Laser::Update"),    # ret 0x0; vtable 0x00b7cd40 slot 3
    (121, 0x00961b00, "Entity_Knife::Update"),    # ret 0x0; vtable 0x00b7cb4c slot 3
    (122, 0x00653070, "Entity_Projectile::Update"),    # ret 0x0; vtable 0x00b64990 slot 3
    (123, 0x0065d950, "Entity_Slot::Update"),    # ret 0x0; vtable 0x00b64c50 slot 3
    (124, 0x006b10f0, "Entity::Render"),    # ret 0x4; vtable 0x00b6730c slot 5
    (125, 0x0078ca00, "Entity_Player::Render"),    # ret 0x4; vtable 0x00b6bdd0 slot 5
    (126, 0x006d2e50, "Entity_NPC::Render"),    # ret 0x4; vtable 0x00b67468 slot 5
    (127, 0x006e69b0, "Entity_Pickup::Render"),    # ret 0x4; vtable 0x00b67f24 slot 5
    (128, 0x006790c0, "Entity_Tear::Render"),    # ret 0x4; sig Entity_Tear::Render; vtable 0x00b64eac slot 5
    (129, 0x00624e10, "Entity_Familiar::Render"),    # ret 0x4; vtable 0x00b6491c slot 5
    (130, 0x00607620, "Entity_Effect::Render"),    # ret 0x4; vtable 0x00b63bdc slot 5
    (131, 0x006a5a60, "Entity_Bomb::Render"),    # ret 0x4; sig Entity_Bomb::Render; vtable 0x00b670f4 slot 5
    (132, 0x009785d0, "Entity_Laser::Render"),    # ret 0x4; vtable 0x00b7cd40 slot 5
    (133, 0x00965d30, "Entity_Knife::Render"),    # ret 0x4; vtable 0x00b7cb4c slot 5
    (134, 0x0065cb60, "Entity_Projectile::Render"),    # ret 0x4; sig Entity_Projectile::Render; vtable 0x00b64990 slot 5
    (135, 0x00665370, "Entity_Slot::Render"),    # ret 0x4; sig Entity_Slot::Render; vtable 0x00b64c50 slot 5
    (136, 0x006ace60, "Entity::TakeDamage"),    # ret 0x14; sig TakeDamage; vtable 0x00b6730c slot 8
    (137, 0x007729d0, "Entity_Player::TakeDamage"),    # ret 0x14; vtable 0x00b6bdd0 slot 8
    (138, 0x006d60a0, "Entity_NPC::TakeDamage"),    # ret 0x14; vtable 0x00b67468 slot 8
    (139, 0x006edda0, "Entity_Pickup::TakeDamage"),    # ret 0x14; vtable 0x00b67f24 slot 8
    (141, 0x0062cdc0, "Entity_Familiar::TakeDamage"),    # ret 0x14; vtable 0x00b6491c slot 8
    (147, 0x00664560, "Entity_Slot::TakeDamage"),    # ret 0x14; vtable 0x00b64c50 slot 8
    (149, 0x0078e1f0, "Entity_Player::HandleCollision"),    # ret 0x8; vtable 0x00b6bdd0 slot 23
    (150, 0x006cd410, "Entity_NPC::HandleCollision"),    # ret 0x8; vtable 0x00b67468 slot 23
    (151, 0x006e8ae0, "Entity_Pickup::HandleCollision"),    # ret 0x8; vtable 0x00b67f24 slot 23
    (152, 0x00673660, "Entity_Tear::HandleCollision"),    # ret 0x8; vtable 0x00b64eac slot 23
    (153, 0x006261f0, "Entity_Familiar::HandleCollision"),    # ret 0x8; vtable 0x00b6491c slot 23
    (154, 0x005ccc20, "Entity_Effect::HandleCollision"),    # ret 0x8; vtable 0x00b63bdc slot 23
    (155, 0x006a5f00, "Entity_Bomb::HandleCollision"),    # ret 0x8; sig Entity_Bomb::HandleCollision; vtable 0x00b670f4 slot 23
    (157, 0x009666f0, "Entity_Knife::HandleCollision"),    # ret 0x8; sig Entity_Knife::HandleCollision; vtable 0x00b7cb4c slot 23
    (158, 0x0065b670, "Entity_Projectile::HandleCollision"),    # ret 0x8; vtable 0x00b64990 slot 23
    (159, 0x006627e0, "Entity_Slot::HandleCollision"),    # ret 0x8; vtable 0x00b64c50 slot 23
]
RGON_WRAP = """void sub_%(va)08x(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x%(va)08x: REPENTOGON-layer hook %(slot)d, %(what)s (host_rgon.c) */
  extern uint8_t g_rgon_hook_on[];
  extern int isaac_rgon_hook_pre(int, CpuState *restrict, void *);
  extern void isaac_rgon_hook_post(int, CpuState *restrict, void *);
  RECOMP_VA(0x%(va)xu);
  if (!g_rgon_hook_on[%(slot)d] || g_reentry_eip) { sub_%(va)08x__lifted(s); return; }
  uint32_t frame[4];
  if (isaac_rgon_hook_pre(%(slot)d, s, frame)) return;   /* the handler answered for it */
  sub_%(va)08x__lifted(s);
  if (recomp_jmp_pending) recomp_run_pending(s);
  isaac_rgon_hook_post(%(slot)d, s, frame);
}
"""
for _slot, _va, _what in RGON_HOOKS:
    if _va in WRAP_PATCHES:
        raise SystemExit("rgon hook %d: 0x%08x already has a wrapper" % (_slot, _va))
    WRAP_PATCHES[_va] = RGON_WRAP % {"va": _va, "slot": _slot, "what": _what}
if len({_s for _s, _, _ in RGON_HOOKS}) != len(RGON_HOOKS) or len({_v for _, _v, _ in RGON_HOOKS}) != len(RGON_HOOKS):
    raise SystemExit("rgon hooks: a slot or an address is listed twice")


# --- instruction hooks of the REPENTOGON-compatible layer (round 110) --------
# Most of REPENTOGON's callbacks that are left sit in the MIDDLE of a game
# function, on a value in a register or a stack slot, with no call there to
# wrap (the stat values inside EvaluateItems, the bomb a player places). An
# instruction hook is a few lines of C put into the lifted body right after one
# instruction's `RECOMP_VA(0x<va>u);` marker (and after that instruction's own
# `L_<va>: ;` label when it follows the marker, so a jump to the instruction
# runs the hook too):
#
#   { extern uint8_t g_rgon_hook_on[];
#     if (g_rgon_hook_on[slot]) {                 <- the only cost when nobody listens
#       spill the function's register locals to the CpuState;
#       go = isaac_rgon_insn_hook(slot, s, va, targets);   (host_rgon.c)
#       reload them;
#       if (go == <target>) goto L_<target>;      <- one line per allowed target
#     } }
#
# The handler sees the CpuState as it is at that instruction: the eight
# registers (the spilled locals), the SSE registers (always in the CpuState in
# lifted code), the flags are left in their locals and are neither read nor
# written. It can change a register, an xmm register or memory ([ebp-disp] is
# memory) and the instruction then runs on what it left. It redirects control
# only by answering one of the entry's `targets`, each of which must already be
# a label (`L_<va>: ;`) of the same function -- the address a jump of the game's
# own goes to -- and the host refuses any other answer. A target inside another
# part of a split function (split_giants.py) is reached the way the split itself
# reaches it: spill, set the trampoline's next block, return.
#
# Each entry: (slot, function VA, instruction VA, name, (redirect targets...)).
# The slot space is RGON_HOOKS's (host_rgon.c's 192), shared and never reused.
# The table is checked by scripts/recomp/rgon/tools/hook_table.py, which prints
# it (`--write`); edit it there. A build error, never a silent skip: the
# function not in exactly one TU, the marker not exactly once in it, a target
# with no label in it, a slot or an address listed twice or used by RGON_HOOKS.
RGON_INSN_HOOKS: list[tuple[int, int, int, str, tuple[int, ...]]] = [
    (160, 0x00763570, 0x00764864, "Entity_Player::EvaluateItems@TearsUp", ()),    # 0x00764864  mulss xmm1, dword ptr [0xbaa4cc]
    (161, 0x00763570, 0x00764f2e, "Entity_Player::EvaluateItems@FlatTears", ()),    # 0x00764f2e  mov ecx, dword ptr [ebp - 0x458]
    (162, 0x00763570, 0x007662a9, "Entity_Player::EvaluateItems@DamageUp", ()),    # 0x007662a9  mov ecx, dword ptr [ebp - 0x458]
    (163, 0x00763570, 0x00766ad0, "Entity_Player::EvaluateItems@FlatDamage", ()),    # 0x00766ad0  push 0
    (164, 0x00780f40, 0x00781266, "Entity_Player::control_bombs@PreUseBomb", (0x00781b84,)),    # 0x00781266  push 0
    (165, 0x00780f40, 0x00781b6b, "Entity_Player::control_bombs@PostUseBomb", ()),    # 0x00781b6b  mov eax, dword ptr [esp + 0x30]
    (166, 0x006670f0, 0x006697ba, "Entity_Tear::Update@CricketsBodySplit", ()),    # 0x006697ba  mov eax, dword ptr [ebp - 0x890]
    (167, 0x00676be0, 0x006770c2, "Entity_Tear::Collision_00676be0@ParasiteSplit", ()),    # 0x006770c2  mov eax, dword ptr [ebp - 0x64]
    (168, 0x00676be0, 0x00677498, "Entity_Tear::Collision_00676be0@BoneSplit", ()),    # 0x00677498  mov eax, dword ptr [ebp - 0x60]
    (170, 0x008f8860, 0x008f89c4, "ModManager::RenderCharacterPortrait_008f8860@Frame", ()),    # 0x008f89c4  mov edx, dword ptr [edi + 0x138]
]
RGON_SLOTS = 192            # host_rgon.c RGON_HOOKS
INSN_REGS = ("EAX", "ECX", "EDX", "EBX", "ESP", "EBP", "ESI", "EDI")
_RE_INSN_BLOCK = re.compile(
    r"^[ \t]*/\* LIFT-PATCH insn 0x([0-9a-f]{8}) slot (\d+) begin[^\n]*\n.*?"
    r"^[ \t]*/\* LIFT-PATCH insn 0x\1 end \*/[ \t]*\r?\n", re.M | re.S)
# a split part: sub_X__pN, or sub_X__lifted__pN when the wrapper went on before the split
_RE_PART_HEAD = re.compile(r"^static void __attribute__\(\(noinline\)\) (sub_[0-9a-f]{8}(?:__lifted)?)__p(\d+)\(CpuState \*restrict s, uint32_t nb\) \{\r?$", re.M)
_RE_ROOT = re.compile(r"^  (uint(?:8|16|32|64)_t) ([A-Za-z_]\w*) = s->\2;\r?$")
_RE_FN_END = re.compile(r"^\}\r?\n", re.M)


def check_insn_table(hooks=None, wrap_hooks=None) -> None:
    """The table's own rules, before any TU is read."""
    hooks = RGON_INSN_HOOKS if hooks is None else hooks
    wrap_hooks = RGON_HOOKS if wrap_hooks is None else wrap_hooks
    taken = {s for s, _, _ in wrap_hooks}
    seen_slot, seen_va = {}, {}
    for slot, fva, iva, what, targets in hooks:
        if not (0 <= slot < RGON_SLOTS):
            raise SystemExit("insn hook %s: slot %d is outside 0..%d" % (what, slot, RGON_SLOTS - 1))
        if slot in taken:
            raise SystemExit("insn hook %s: slot %d is a function hook's (RGON_HOOKS)" % (what, slot))
        if slot in seen_slot:
            raise SystemExit("insn hooks %s and %s: both on slot %d" % (seen_slot[slot], what, slot))
        if iva in seen_va:
            raise SystemExit("insn hooks %s and %s: both at 0x%08x" % (seen_va[iva], what, iva))
        if iva == fva:
            raise SystemExit("insn hook %s: 0x%08x is the function's entry (that is a function hook)" % (what, iva))
        if len(set(targets)) != len(targets) or iva in targets or 0 in targets:
            raise SystemExit("insn hook %s: its targets are listed twice, include 0 or the hook's own address" % what)
        if "*/" in what or "\n" in what:
            raise SystemExit("insn hook %s: the name cannot go in a C comment" % what)
        seen_slot[slot] = what
        seen_va[iva] = what


def _fn_spans(text: str, fva: int) -> list[tuple[str, int, int]]:
    """Every body of function fva in one TU: (name, start, end) of `void
    sub_X(` (when no __lifted body exists: otherwise that one is the wrapper),
    `void sub_X__lifted(` and the split parts `sub_X__pN(`."""
    name = "sub_%08x" % fva
    out = []

    def span(n, head):
        found = [m for m in re.finditer(head, text, re.M)]
        if len(found) > 1:
            raise SystemExit("insn hook: %s is defined %d times in one TU" % (n, len(found)))
        if not found:
            return None
        e = _RE_FN_END.search(text, found[0].end())
        if not e:
            raise SystemExit("insn hook: %s has no closing brace" % n)
        return (n, found[0].start(), e.end())

    lifted = span(name + "__lifted", r"^void %s__lifted\(CpuState \*restrict s\) \{[^\n]*\n" % name)
    plain = span(name, r"^void %s\(CpuState \*restrict s\) \{[^\n]*\n" % name)
    if lifted:
        out.append(lifted)
    elif plain:
        out.append(plain)
    for m in _RE_PART_HEAD.finditer(text):
        if m.group(1) in (name, name + "__lifted"):
            e = _RE_FN_END.search(text, m.end())
            if not e:
                raise SystemExit("insn hook: %s__p%s has no closing brace" % (m.group(1), m.group(2)))
            out.append(("%s__p%s" % (m.group(1), m.group(2)), m.start(), e.end()))
    return out


def _roots(text: str, start: int) -> list[str]:
    """The register locals a lifted body (or split part) declares at its top."""
    roots = []
    for line in text[start:start + 20000].split("\n")[1:]:
        m = _RE_ROOT.match(line)
        if not m:
            break
        roots.append(m.group(2))
    return roots


def insn_hook_text(slot: int, iva: int, what: str, targets, regs, jumps, nl: str = "\n") -> str:
    """The C put after the instruction's marker. `regs` are the register locals
    to spill and reload; `jumps` maps each target to its C (a goto, or the
    split trampoline's cross-part form)."""
    spill = " ".join("s->%s = %s;" % (r, r) for r in regs)
    reload = " ".join("%s = s->%s;" % (r, r) for r in regs)
    to = ", ".join("0x%xu" % t for t in targets) + (", " if targets else "") + "0u"
    lines = [
        "  /* LIFT-PATCH insn 0x%08x slot %d begin: %s (host_rgon.c isaac_rgon_insn_hook) */" % (iva, slot, what),
        "  { extern uint8_t g_rgon_hook_on[];",
        "    if (g_rgon_hook_on[%d]) {" % slot,
        "      extern uint32_t isaac_rgon_insn_hook(int, CpuState *restrict, uint32_t, const uint32_t *);",
        "      static const uint32_t rgon_to[] = { %s };" % to,
    ]
    if spill:
        lines.append("      " + spill)
    lines.append("      %suint32_t rgon_go = isaac_rgon_insn_hook(%d, s, 0x%xu, rgon_to);" % ("const " if targets else "", slot, iva))
    if reload:
        lines.append("      " + reload)
    for t in targets:
        lines.append("      if (rgon_go == 0x%xu) %s" % (t, jumps[t]))
    if not targets:
        lines.append("      (void)rgon_go;")
    lines += ["    } }", "  /* LIFT-PATCH insn 0x%08x end */" % iva]
    return nl.join(lines) + nl


def _read_tu(tu: Path) -> str:
    with open(tu, encoding="utf-8", errors="surrogateescape", newline="") as f:
        return f.read()


def _write_tu(tu: Path, text: str) -> None:
    with open(tu, "w", encoding="utf-8", errors="surrogateescape", newline="") as f:
        f.write(text)


def apply_insn_hooks(lift_dir: Path, check_only: bool = False, hooks=None) -> list[Path]:
    """Install, update and retire RGON_INSN_HOOKS in the lifted C (idempotent:
    each block is between its own begin and end markers and is rewritten when
    the entry's text changes). Returns the TUs modified; with check_only, the
    TUs that would be (and says why)."""
    hooks = RGON_INSN_HOOKS if hooks is None else hooks
    check_insn_table(hooks)
    live = {iva for _, _, iva, _, _ in hooks}
    texts: dict[Path, str] = {}
    changed: set[Path] = set()
    tus = sorted(lift_dir.glob("lifted_*.c"))

    def text_of(tu):
        if tu not in texts:
            texts[tu] = _read_tu(tu)
        return texts[tu]

    # where the hooked functions are (one read of every TU)
    want = {"sub_%08x" % fva for _, fva, _, _, _ in hooks}
    where: dict[str, list[Path]] = {n: [] for n in want}
    for tu in tus:
        t = text_of(tu)
        has_blocks = "LIFT-PATCH insn 0x" in t
        hit = False
        for n in want:
            if re.search(r"^(?:void|static void __attribute__\(\(noinline\)\)) %s(?:__lifted|__p\d+)?\(CpuState \*restrict s(?:, uint32_t nb)?\) \{" % n, t, re.M):
                where[n].append(tu)
                hit = True
        if not hit and not has_blocks:
            del texts[tu]                        # nothing of ours: do not keep 14 MB per TU around
    # retire the blocks no entry asks for any more
    for tu in list(texts):
        t = texts[tu]
        for m in reversed(list(_RE_INSN_BLOCK.finditer(t))):
            if int(m.group(1), 16) not in live:
                print("insn-hook 0x%s (slot %s): retired, %s %s" % (m.group(1), m.group(2), "would be removed from" if check_only else "removed from", tu.name))
                t = t[:m.start()] + t[m.end():]
                changed.add(tu)
        texts[tu] = t
    for slot, fva, iva, what, targets in hooks:
        name = "sub_%08x" % fva
        if len(where[name]) != 1:
            raise SystemExit("insn hook %s: %s is in %d TU(s) of %s (needs exactly one)" % (what, name, len(where[name]), lift_dir))
        tu = where[name][0]
        t = texts[tu]
        nl = "\r\n" if t.count("\r\n") * 2 > t.count("\n") else "\n"
        # the block already there (if any) goes first, so that the marker search sees the lifted text
        old = None
        for m in _RE_INSN_BLOCK.finditer(t):
            if int(m.group(1), 16) == iva:
                if old is not None:
                    raise SystemExit("insn hook %s: two blocks for 0x%08x in %s" % (what, iva, tu.name))
                old = (m.start(), m.end(), m.group(0))
        if old:
            t = t[:old[0]] + t[old[1]:]
        spans = _fn_spans(t, fva)
        if not spans:
            raise SystemExit("insn hook %s: %s has no body in %s" % (what, name, tu.name))
        marker = re.compile(r"^  RECOMP_VA\(0x%xu\);[ \t]*\r?\n" % iva, re.M)
        hits = [(sn, a, b, m) for sn, a, b in spans for m in marker.finditer(t, a, b)]
        if len(hits) != 1:
            raise SystemExit("insn hook %s: RECOMP_VA(0x%xu) occurs %d time(s) in %s (needs exactly one)" % (what, iva, len(hits), name))
        sn, a, b, m = hits[0]
        at = m.end()
        # The instruction's own label, when a jump goes to it, is where the block goes
        # (after it): the lifter writes the marker and then the label, and the split
        # of a giant may cut between the two, leaving the marker at the end of one part
        # and the label at the head of the next. Only when the label comes first
        # (`L_x: ;` then the marker, after a call) does the block follow the marker.
        lre = re.compile(r"^L_%08x: ;[ \t]*\r?\n" % iva, re.M)
        lhits = [(sn2, a2, b2, lm) for sn2, a2, b2 in spans for lm in lre.finditer(t, a2, b2)]
        if len(lhits) > 1:
            raise SystemExit("insn hook %s: the label L_%08x occurs %d times in %s" % (what, iva, len(lhits), name))
        if lhits and not t.startswith("  RECOMP_VA(0x%xu);" % iva, lhits[0][3].end()):
            sn, a, b, lm = lhits[0]
            at = lm.end()
        roots = _roots(t, a)
        if not roots:
            raise SystemExit("insn hook %s: %s declares no register locals (a dispatch-shaped or hand-written body)" % (what, sn))
        regs = [r for r in roots if r in INSN_REGS]
        jumps = {}
        for tgt in targets:
            tl = "\nL_%08x: ;" % tgt
            if t.find(tl, a, b) >= 0:
                jumps[tgt] = "goto L_%08x;" % tgt
                continue
            other = [(on, oa, ob) for on, oa, ob in spans if on != sn and t.find(tl, oa, ob) >= 0 and "__p" in on]
            if "__p" in sn and len(other) == 1:
                # split_giants.py's own cross-part form, character for character (its
                # unsplit turns it back into a goto)
                base = sn.rsplit("__p", 1)[0]
                spill_all = "".join("s->%s = %s; " % (r, r) for r in roots)
                jumps[tgt] = "{ %s%s__next = 0x%08xu; %s__pend = 1u; return; }" % (spill_all, base, tgt, base)
                continue
            raise SystemExit("insn hook %s: its target 0x%08x has no label L_%08x in %s" % (what, tgt, tgt, name))
        block = insn_hook_text(slot, iva, what, targets, regs, jumps, nl)
        if old and old[0] == at and old[2] == block:
            continue                                # current, and where it belongs
        t = t[:at] + block + t[at:]
        texts[tu] = t
        changed.add(tu)
        print("insn-hook 0x%08x (slot %d, %s): %s in %s" % (
            iva, slot, what, ("would be " if check_only else "") + ("replaced" if old else "installed"), tu.name))
    for tu in sorted(changed):
        if not check_only:
            _write_tu(tu, texts[tu])
            _drop_objects(tu)
    if hooks:
        print("insn-hooks: %d in the table, %d TU(s) %s" % (len(hooks), len(changed), "to change" if check_only else "changed"))
    return sorted(changed)


# These two answer the standing audio question. The dispatch watch says the WAV
# loader is never dispatched, but its callers reach it directly, so "never
# dispatched" and "never called" are not the same claim -- and the same is true
# of the sounds.xml catalogue reader above it.
PROBE_PATCHES: dict[int, str] = {
    # SFX catalogue: reads sounds.xml and builds the sound records
    0x00952df0: """void sub_00952df0(CpuState *restrict s) {
  RECOMP_VA(0x952df0u);
  if (isaac_probe_on()) isaac_probe_hit(0x952df0u, s->ECX, s->EDX, MEMR32(s->ESP + 4u));
  sub_00952df0__lifted(s);
}
""",
    # the sound class's slot +0x1c: load a WAV by path and attach the sample
    0x00a7b6a0: """void sub_00a7b6a0(CpuState *restrict s) {
  RECOMP_VA(0xa7b6a0u);
  if (isaac_probe_on()) isaac_probe_hit(0xa7b6a0u, s->ECX, MEMR32(s->ESP + 4u), 0u);
  sub_00a7b6a0__lifted(s);
}
""",
    # Round 24d: the ogg stream's slot +0x0c, Queue(path, flag) -- the one
    # call the sound path makes after creating a stream. It resolves the path,
    # opens it in the archive (disk fallback), probes it with stb_vorbis and
    # pushes the decoder on the stream's ring; the watch says the probe is
    # never reached, so one of the two lookups hands back nothing.
    0x00a7c760: """void sub_00a7c760(CpuState *restrict s) {
  RECOMP_VA(0xa7c760u);
  if (isaac_probe_on()) {
    isaac_probe_hit(0xa7c760u, s->ECX, MEMR32(s->ESP + 4u), MEMR32(s->ESP + 8u));
    isaac_probe_str(0xa7c760u, "queue path", MEMR32(s->ESP + 4u));
  }
  sub_00a7c760__lifted(s);
  if (isaac_probe_on()) isaac_probe_hit(0xa7c761u, s->EAX & 0xffu, 0u, 0u);   /* its bool result */
}
""",
    # the path resolver the stream asks first (this = the global at 0xc379e0)
    # Round 103: not only observed any more. A path the game built on its
    # current directory starts "//" here ("/" + "/mods/..."), which is neither
    # absolute by this function's own test nor a name its index holds, so no
    # mod's metadata.xml could be opened (host_shims_fs.c
    # isaac_fs_plain_path_arg has the whole story). The path argument is
    # rewritten before the body runs; ESP and EIP are not touched.
    0x00a17180: """void sub_00a17180(CpuState *restrict s) {
  /* LIFT-PATCH wrap 0x00a17180: "//mods/..." as the file layer can find it (host_shims_fs.c), and the resolver's probe */
  extern void isaac_fs_plain_path_arg(CpuState *restrict);
  RECOMP_VA(0xa17180u);
  if (!g_reentry_eip) isaac_fs_plain_path_arg(s);
  int on = isaac_probe_on();
  if (on) isaac_probe_str(0xa17180u, "resolve in", MEMR32(s->ESP + 4u));
  sub_00a17180__lifted(s);
  if (on) isaac_probe_str(0xa17181u, "resolve out", s->EAX);
}
""",
    # Round 26: the string table. With the resources/ root back the game reads
    # stringtable.sta out of afterbirthp.a instead of the loose file, and the
    # HUD then shows raw keys (#BASEMENT_NAME). The .sta parser and the
    # by-path stream open it uses, with their results.
    0x00a26f20: """void sub_00a26f20(CpuState *restrict s) {
  RECOMP_VA(0xa26f20u);
  int on = isaac_probe_on();
  if (on) isaac_probe_str(0xa26f20u, "sta parse", MEMR32(s->ESP + 4u));
  sub_00a26f20__lifted(s);
  if (on) isaac_probe_hit(0xa26f21u, s->EAX & 0xffu, 0u, 0u);   /* parse result */
}
""",
    # StringTable::GetString(category, language, key, &error): the lookup
    # behind every '#KEY' in the HUD. Prints its inputs, the options language
    # (Manager+0x4a920) and the string it returns (or its
    # "StringTable::Invalid..." reason).
    0x00a26af0: """void sub_00a26af0(CpuState *restrict s) {
  RECOMP_VA(0xa26af0u);
  int on = isaac_probe_on();
  uint32_t cat_ = MEMR32(s->ESP + 4u), lang_ = MEMR32(s->ESP + 8u), key_ = MEMR32(s->ESP + 12u);
  if (on) {
    uint32_t mgr_ = MEMR32(0x00c7169cu);
    isaac_probe_str(0xa26af0u, "lookup category", cat_);
    isaac_probe_str(0xa26af1u, "lookup key", key_);
    isaac_probe_hit(0xa26af0u, lang_, mgr_ ? MEMR32(mgr_ + 0x4a920u) : 0xffffffffu, s->ECX);
    isaac_probe_hit(0xa26af3u, MEMR32(s->ECX + 4u), MEMR32(s->ECX + 8u), MEMR32(s->ECX + 0xcu));   /* langmap head, size, categories */
  }
  sub_00a26af0__lifted(s);
  if (on) isaac_probe_str(0xa26af2u, "lookup result", s->EAX);
}
""",
    # XmlNode::FirstChild(name) (thiscall: ecx = node, [esp+4] = name): the
    # string-table loader walks "stringtable" / "languages" / "language" /
    # "category" / "key" with it. Prints the name, the node and the answer.
    0x00413c70: """void sub_00413c70(CpuState *restrict s) {
  RECOMP_VA(0x413c70u);
  int on = isaac_probe_on();
  uint32_t node_ = s->ECX, name_ = MEMR32(s->ESP + 4u);
  if (on) isaac_probe_str(0x413c70u, "find child", name_);
  sub_00413c70__lifted(s);
  if (on) isaac_probe_hit(0x413c70u, node_, name_, s->EAX);
}
""",
    0x00a178d0: """void sub_00a178d0(CpuState *restrict s) {
  RECOMP_VA(0xa178d0u);
  int on = isaac_probe_on();
  if (on) isaac_probe_str(0xa178d0u, "stream open", MEMR32(s->ESP + 4u));
  sub_00a178d0__lifted(s);
  if (on) isaac_probe_hit(0xa178d1u, s->EAX, s->EAX ? MEMR32(s->EAX) : 0u, s->EAX ? MEMR32(s->EAX + 0x10u) : 0u);   /* stream, vtable, +0x10 */
}
""",
    # the archive open (this = the global at 0xc37a10): out-pointer gets the stream
    0x00a17f40: """void sub_00a17f40(CpuState *restrict s) {
  RECOMP_VA(0xa17f40u);
  int on = isaac_probe_on();
  uint32_t out = MEMR32(s->ESP + 8u);
  if (on) isaac_probe_str(0xa17f40u, "archive open", MEMR32(s->ESP + 4u));
  sub_00a17f40__lifted(s);
  if (on) isaac_probe_hit(0xa17f41u, s->EAX, out, out ? MEMR32(out) : 0xffffffffu);
}
""",
    # Release 31: invalidate the host 0x00c37988 texture-map cache across all 5
    # functions in the binary that mutate 0x00c37988 (no registers/ESP/EIP touched).
    0x00a11f30: """void sub_00a11f30(CpuState *restrict s) {
  extern void isaac_fast_texmap_invalidate(void);
  RECOMP_VA(0xa11f30u);
  isaac_fast_texmap_invalidate();
  sub_00a11f30__lifted(s);
  if (recomp_jmp_pending) recomp_run_pending(s);
  isaac_fast_texmap_invalidate();
}
""",
    0x00a120f0: """void sub_00a120f0(CpuState *restrict s) {
  extern void isaac_fast_texmap_invalidate(void);
  RECOMP_VA(0xa120f0u);
  isaac_fast_texmap_invalidate();
  sub_00a120f0__lifted(s);
  if (recomp_jmp_pending) recomp_run_pending(s);
  isaac_fast_texmap_invalidate();
}
""",
    0x00a121b0: """void sub_00a121b0(CpuState *restrict s) {
  extern void isaac_fast_texmap_invalidate(void);
  RECOMP_VA(0xa121b0u);
  isaac_fast_texmap_invalidate();
  sub_00a121b0__lifted(s);
  if (recomp_jmp_pending) recomp_run_pending(s);
  isaac_fast_texmap_invalidate();
}
""",
    0x00a12c00: """void sub_00a12c00(CpuState *restrict s) {
  extern void isaac_fast_texmap_invalidate(void);
  RECOMP_VA(0xa12c00u);
  isaac_fast_texmap_invalidate();
  sub_00a12c00__lifted(s);
  if (recomp_jmp_pending) recomp_run_pending(s);
  isaac_fast_texmap_invalidate();
}
""",
    0x00a13060: """void sub_00a13060(CpuState *restrict s) {
  extern void isaac_fast_texmap_invalidate(void);
  RECOMP_VA(0xa13060u);
  isaac_fast_texmap_invalidate();
  sub_00a13060__lifted(s);
  if (recomp_jmp_pending) recomp_run_pending(s);
  isaac_fast_texmap_invalidate();
}
""",
}


_both = sorted(set(WRAP_PATCHES) & set(PROBE_PATCHES))
if _both:
    # the second table would silently replace the first one's wrapper (round 103 lost a build to it)
    raise SystemExit("lift patches: wrapped twice: " + ", ".join("0x%08x" % v for v in _both))

def _drop_objects(tu: Path) -> None:
    """A TU whose text changed must be recompiled in every profile."""
    obj = tu.with_suffix(".o")
    if obj.exists():
        obj.unlink()
    for fast in tu.parent.glob(tu.stem + ".fast.o"):
        fast.unlink()


def apply_wrap_patches(lift_dir: Path, check_only: bool = False) -> list[Path]:
    """Install the fastpath wrappers: rename `void sub_X(` to `void sub_X__lifted(`
    (definition only; call sites keep calling sub_X = the wrapper) and append
    the wrapper after the lifted body. Idempotent via the __lifted name; a
    wrapper whose text changed since it was installed is replaced in place
    (round 27: before that, an edited WRAP_PATCHES entry silently kept the
    stale wrapper in the tree)."""
    touched: list[Path] = []
    tus = sorted(lift_dir.glob("lifted_*.c"))
    all_wraps = list(WRAP_PATCHES.items()) + list(PROBE_PATCHES.items())
    wrap_map = dict(all_wraps)
    live = set(wrap_map)
    found_vas: set[int] = set()
    fn_re = re.compile(r"^void (sub_([0-9a-f]{8}))(__lifted)?\(CpuState \*restrict s\) \{", re.M)
    for tu in tus:
        text = tu.read_text(encoding="utf-8")
        present_lifted: set[int] = set()
        present_plain: set[int] = set()
        for m in fn_re.finditer(text):
            va = int(m.group(2), 16)
            if m.group(3):
                present_lifted.add(va)
            else:
                present_plain.add(va)
        tu_vas = present_lifted | present_plain
        changed = False
        # R45 Wave 1 installed three flag spills inside the layer body.
        # Retiring the wrapper alone would leave those on incremental builds.
        if 0x00408b90 in tu_vas:
            text, removed = re.subn(
                r"^  AF = 0u; /\* LIFT-PATCH 0x00408bdb \*/\n"
                r"|^  /\* LIFT-PATCH 0x00408be4:[^\n]*\*/\n  AF = [^\n]*;\n"
                r"|^  /\* LIFT-PATCH 0x00408c05:[^\n]*\*/\n  s->CF = [^\n]*;\n",
                "", text, flags=re.M)
            changed = removed != 0
        for va in sorted(tu_vas & live):
            found_vas.add(va)
            name = "sub_%08x" % va
            body = wrap_map[va]
            if ("void %s__lifted(CpuState *restrict s) {" % name) in text:
                cur = find_function(text, name)         # already wrapped: is the wrapper current?
                if cur is None:
                    raise SystemExit("wrap-patch %s: lifted body renamed but no wrapper found in %s" % (name, tu.name))
                if text[cur[0]:cur[1]] != body:
                    if not check_only:
                        text = text[:cur[0]] + body + text[cur[1]:]
                        print("wrap-patch %s: wrapper text changed, replaced in %s" % (name, tu.name))
                    changed = True
                continue
            span = find_function(text, name, split_too=True)
            if span is None:
                continue
            if check_only:
                changed = True
                continue
            start, end = span
            lifted = text[start:end].replace("void %s(CpuState *restrict s) {" % name,
                                             "void %s__lifted(CpuState *restrict s) {" % name, 1)
            decl = "void %s__lifted(CpuState *restrict s);\n" % name
            text = text[:start] + decl + lifted + "\n" + body + text[end:]
            changed = True
            print("wrap-patch %s: lifted body kept as %s__lifted, host wrapper installed in %s"
                  % (name, name, tu.name))
        # a retired wrapper (round 51): a TU still holding sub_X__lifted for an X
        # no longer in WRAP_PATCHES / PROBE_PATCHES gets its lifted body back under
        # its own name; the wrapper and its forward declaration go (the retired
        # wrapper's host function went with it, and the TU would not compile)
        for va in sorted(present_lifted - live):
            name = "sub_%08x" % va
            span = find_function(text, name)
            if span is None:
                raise SystemExit("wrap-patch %s: retired, but its wrapper was not found in %s" % (name, tu.name))
            text = text[:span[0]] + text[span[1]:]
            text = text.replace("void %s__lifted(CpuState *restrict s);\n" % name, "", 1)
            text = text.replace("void %s__lifted(CpuState *restrict s) {" % name,
                                "void %s(CpuState *restrict s) {" % name, 1)
            changed = True
            print("wrap-patch %s: retired, the lifted body is %s again in %s" % (name, name, tu.name))
        if changed:
            touched.append(tu)
            if not check_only:
                tu.write_text(text, encoding="utf-8")
                _drop_objects(tu)
    if tus:
        for va, _ in all_wraps:
            if va not in found_vas:
                print("wrap-patch sub_%08x: NOT INSTALLED, no such function in %s" % (va, lift_dir))
    return touched


def apply_purge_patches(lift_dir: Path, check_only: bool = False) -> list[Path]:
    """Correct stale baked import purges in the generated C. Returns the TUs
    modified (their objects must be recompiled)."""
    touched: set[Path] = set()
    tus = sorted(lift_dir.glob("lifted_*.c"))
    for name, (wrong, right) in PURGE_PATCHES.items():
        old = "%s(s);\n  s->EIP = MEMR32(s->ESP);\n  s->ESP += 4u + %du;" % (name, wrong)
        new = "%s(s);\n  s->EIP = MEMR32(s->ESP);\n  s->ESP += 4u + %du;" % (name, right)
        total = 0
        for tu in tus:
            text = tu.read_text(encoding="utf-8")
            n = text.count(old)
            if not n:
                continue
            total += n
            if check_only:
                touched.add(tu)
                continue
            tu.write_text(text.replace(old, new), encoding="utf-8")
            obj = tu.with_suffix(".o")
            if obj.exists():
                obj.unlink()
            touched.add(tu)
        if total:
            print("purge-patch %s: %d call site(s) %d->%d%s" % (name, total, wrong, right,
                  " (would fix)" if check_only else " corrected"))
    return sorted(touched)


# ---- entry-first (round 26) ------------------------------------------------
# A lifted function whose Ghidra body absorbed a block BELOW its entry (a
# shared epilogue, the target of a jump) was emitted in address order, so the
# goto-shaped C function fell into that lower block first. The string-table
# loader's second half, sub_00a27038, ran the loader's epilogue at 0x00a2701b
# and returned 0 for every '#KEY' -- the HUD's raw "#BASEMENT_NAME". lift.py
# now emits `goto L_<entry>;` itself; this pass gives the already-lifted tree
# the same goto without a re-lift. Dispatch-loop functions (`pc_ = entry`)
# are immune and skipped.
ENTRY_FIRST_MARK = "LIFT-PATCH entry-first"
_RE_ENTRY_FN = re.compile(r"^void sub_([0-9a-f]{8})(?:__lifted)?\(CpuState \*restrict s\) \{$", re.M)
_RE_ENTRY_RV = re.compile(r"RECOMP_VA\(0x([0-9a-f]+)u\);")


def entry_first_text(text: str) -> tuple[str, int, int]:
    """Return (new_text, fixed_now, below_entry): every goto-shaped function
    whose first block is not its entry gets `goto L_<entry>;` as its first
    statement (and the label, if no jump targeted the entry before)."""
    out: list[str] = []
    pos = 0
    fixed = 0
    below = 0
    anchor = "\n  (void)0;\n"
    for m in _RE_ENTRY_FN.finditer(text):
        entry = int(m.group(1), 16)
        end = text.find("\n}\n", m.end())
        if end < 0:
            break
        span = text[m.end():end]
        if "  uint32_t pc_ = " in span:          # dispatch-loop shape
            continue
        a = span.find(anchor)
        if a < 0:                                 # hand-written body
            continue
        rv = _RE_ENTRY_RV.search(span, a)
        if not rv or int(rv.group(1), 16) == entry:
            continue
        below += 1
        if ENTRY_FIRST_MARK in span:
            continue
        entry_line = "\n  RECOMP_VA(0x%xu);\n" % entry
        e = span.find(entry_line, a)
        if e < 0:
            raise SystemExit("entry-first: sub_%08x has no RECOMP_VA line for its entry" % entry)
        label = "L_%08x: ;" % entry
        new_span = span
        if ("\n" + label + "\n") not in span:
            at = e + len(entry_line)              # the lifter's order: trace line, then label
            new_span = new_span[:at] + label + "\n" + new_span[at:]
        new_span = new_span.replace(
            anchor,
            anchor + "  goto L_%08x;   /* %s: the entry block is not the lowest address */\n" % (entry, ENTRY_FIRST_MARK),
            1)
        out.append(text[pos:m.end()])
        out.append(new_span)
        pos = end
        fixed += 1
    out.append(text[pos:])
    return "".join(out), fixed, below


def apply_entry_first(lift_dir: Path, check_only: bool = False) -> list[Path]:
    """Run entry_first_text over every TU. Returns the TUs modified (their
    objects are dropped so the build recompiles them)."""
    touched: list[Path] = []
    total_fixed = total_below = 0
    for tu in sorted(lift_dir.glob("lifted_*.c")):
        text = tu.read_text(encoding="utf-8")
        new_text, fixed, below = entry_first_text(text)
        total_fixed += fixed
        total_below += below
        if not fixed:
            continue
        if check_only:
            print("entry-first: %d function(s) NOT fixed in %s" % (fixed, tu.name))
            touched.append(tu)
            continue
        tu.write_text(new_text, encoding="utf-8")
        obj = tu.with_suffix(".o")
        if obj.exists():
            obj.unlink()
        touched.append(tu)
        print("entry-first: %d function(s) fixed in %s; %s dropped for recompile" % (fixed, tu.name, obj.name))
    print("entry-first: %d goto-shaped function(s) start below their entry, %d fixed now" % (total_below, total_fixed))
    return touched


# --- the call boundary without EIP and FS_OFFSET (round 96) ----------------
# Every call site stores the function's register locals into CpuState and
# reloads them after (131,789 sites). Two of those registers never need it:
#
#   EIP        the local is only ever stored: `EIP = MEMR32(ESP)` at a ret and
#              `s->EIP = EIP` / `EIP = s->EIP` in spills. Nothing in the lifted
#              code reads it. The host does read s->EIP after a ret, though:
#              see apply_ret_eip below, which must run after this pass.
#   FS_OFFSET  read-only in lifted code (the TEB base for fs: addressing). The
#              host sets it when it creates a CpuState and nothing writes it
#              after, so a reload returns the value the local already holds.
#
# The pass deletes the standalone spill and reload lines of those two (the
# entry `uint32_t EIP = s->EIP;` declarations stay; clang drops them). The
# one-line continuation exits are left alone. It runs after every other
# patch, because a block patch's old text may contain these lines; applied
# patches are found by their marker, so the deletion inside them is harmless.
# It refuses to run if any lifted line uses either register in another way.
# ISAAC_CALL_SLIM=0 skips it (the rewrite is in place: use a fresh tree).
SLIM_LINE = re.compile(rb"^[ \t]*(?:s->EIP = EIP;|EIP = s->EIP;|s->FS_OFFSET = FS_OFFSET;|FS_OFFSET = s->FS_OFFSET;)[ \t]*\r?\n", re.M)
SLIM_REG = re.compile(rb"\b(?:EIP|FS_OFFSET)\b")
SLIM_ALLOWED = re.compile(
    rb"s->EIP = EIP;|EIP = s->EIP;|s->FS_OFFSET = FS_OFFSET;|FS_OFFSET = s->FS_OFFSET;"
    rb"|uint32_t (?:EIP|FS_OFFSET) = s->(?:EIP|FS_OFFSET);|\bEIP = MEMR32\(ESP\);|s->EIP = MEMR32\(s->ESP\);"
    rb"|\(uint32_t\)\(FS_OFFSET \+ \(\(uint32_t\)0x[0-9a-f]+u\)\)")


def slim_violations(text: bytes) -> list[bytes]:
    """Lines that use EIP or FS_OFFSET other than as a spill, a reload, an
    entry declaration, a ret's `EIP = MEMR32(ESP)` or an fs: address."""
    bad = []
    for line in text.splitlines():
        if not SLIM_REG.search(line):
            continue
        code = line.split(b"/*", 1)[0]
        if SLIM_REG.search(SLIM_ALLOWED.sub(b"", code)):
            bad.append(line.strip())
    return bad


def slim_call_text(text: bytes) -> tuple[bytes, int]:
    return SLIM_LINE.subn(b"", text)


def apply_call_slim(lift_dir: Path, check_only: bool = False) -> list[Path]:
    """Drop the EIP and FS_OFFSET spill/reload lines from every TU. Returns
    the TUs modified (their objects recompile by source hash)."""
    import os
    if os.environ.get("ISAAC_CALL_SLIM") == "0":
        print("call-slim: skipped (ISAAC_CALL_SLIM=0)")
        return []
    touched: list[Path] = []
    total = 0
    for tu in sorted(lift_dir.glob("lifted_*.c")):
        raw = tu.read_bytes()
        bad = slim_violations(raw)
        if bad:
            raise SystemExit("call-slim: %s uses EIP/FS_OFFSET outside a spill: %s"
                             % (tu.name, b" | ".join(bad[:3]).decode(errors="replace")))
        new, n = slim_call_text(raw)
        if not n:
            continue
        total += n
        touched.append(tu)
        if not check_only:
            tu.write_bytes(new)
    print("call-slim: %d EIP/FS_OFFSET spill or reload line(s) %s in %d TU(s)"
          % (total, "to drop" if check_only else "dropped", len(touched)))
    return touched


# --- the return address a ret leaves in CpuState (round 101) ----------------
# Call-slim's claim about EIP was wrong in one place, and it cost every mod
# that ever raises a Lua error. The replay loop in isaac_guest_call_inner
# (mkdispatch.py) -- where a guest longjmp and a C++ catch carried out by
# host_shims_eh.c resume -- re-enters the abandoned guest frames one at a time:
# it dispatches cpu->EIP, and when that frame returns it dispatches cpu->EIP
# again, expecting the ret to have left the return address there. A function
# that keeps its registers in locals wrote it with the exit spill
# `s->EIP = EIP;`, and call-slim deleted that line along with the call-site
# spills: 18,372 rets (the other 18,515 are the direct form
# `s->EIP = MEMR32(s->ESP);`, which it left alone). After the first resumed
# frame the loop therefore dispatched the same address again, on a stack that
# had already been popped: the caught Lua error of a mod's callback ran the
# catch, logged `Error in "PostNPCUpdate" call`, returned once, and then
# executed garbage -- "memory access out of bounds", or a quiet exit(1).
# Releases 14 to 18 shipped that way.
#
# This pass puts the store back on the ret's own line, where call-slim (which
# only takes standalone lines) leaves it, on a fresh tree and on one that was
# already slimmed in place alike. One store per return of those functions; the
# 357,000 call-site lines stay gone.
RET_EIP_LINE = re.compile(rb"^([ \t]*)EIP = MEMR32\(ESP\);([ \t]*\r?\n)", re.M)


def ret_eip_text(text: bytes) -> tuple[bytes, int]:
    return RET_EIP_LINE.subn(rb"\1EIP = MEMR32(ESP); s->EIP = EIP;\2", text)


def ret_eip_missing(text: bytes) -> int:
    """Rets whose return address would not reach CpuState."""
    return len(RET_EIP_LINE.findall(text))


def apply_ret_eip(lift_dir: Path, check_only: bool = False) -> list[Path]:
    """Every local-register ret stores its return address into CpuState.
    Returns the TUs modified (their objects recompile by source hash)."""
    touched: list[Path] = []
    total = 0
    for tu in sorted(lift_dir.glob("lifted_*.c")):
        raw = tu.read_bytes()
        new, n = ret_eip_text(raw)
        if not n:
            continue
        total += n
        touched.append(tu)
        if not check_only:
            tu.write_bytes(new)
    print("ret-eip: %d ret(s) %s the return address into CpuState in %d TU(s)"
          % (total, "do not store" if check_only else "now store", len(touched)))
    return touched


# --- Release 34: dead recomp_jmp_pending elimination ------------------------
# Every direct call emits `sub_X(s); if (recomp_jmp_pending) recomp_run_pending(s);`
# so cross-function parked tail jumps execute without growing the Wasm stack.
# Because every call to a parking function drains `recomp_jmp_pending` back to
# 0 before returning, a callee can ONLY return with `recomp_jmp_pending != 0`
# if its own body (or a split part / unchecked bare callee / hand-written body)
# parks a jump. Fixed-point induction proves ~83% (~117k) of direct call checks
# are statically dead; removing them cuts ~2.5 MiB raw / ~680 KB deflate-9 AND
# speeds up lifted calls. ISAAC_DEAD_PENDING=0 skips the pass.
DEAD_PEND_DEF = re.compile(
    r"^(?:static )?void (?:__attribute__\(\(noinline\)\) )?(sub_[0-9a-f]{8}[A-Za-z0-9_]*)\(",
    re.M,
)
DEAD_PEND_CALL = re.compile(
    r"(sub_[0-9a-f]{8}[A-Za-z0-9_]*)\(s\); if \(recomp_jmp_pending\) recomp_run_pending\(s\);"
)
DEAD_PEND_BARE = re.compile(
    r"\b(sub_[0-9a-f]{8}[A-Za-z0-9_]*)\(s\);(?!\s*if\s*\(recomp_jmp_pending\))"
)


def _mark_owner_parks(fn: str, parks: set[str]) -> bool:
    added = False
    if fn not in parks:
        parks.add(fn)
        added = True
    if "__p" in fn:
        base = fn.split("__p", 1)[0]
        if base not in parks:
            parks.add(base)
            added = True
        if base.endswith("__lifted"):
            pub = base[:-len("__lifted")]
            if pub not in parks:
                parks.add(pub)
                added = True
    elif fn.endswith("__lifted"):
        pub = fn[:-len("__lifted")]
        if pub not in parks:
            parks.add(pub)
            added = True
    return added


def apply_dead_pending(lift_dir: Path, check_only: bool = False) -> list[Path]:
    """Strip provably-dead `if (recomp_jmp_pending) recomp_run_pending(s);`
    checks after direct calls to non-parking functions. Idempotent."""
    import os
    if os.environ.get("ISAAC_DEAD_PENDING") == "0":
        print("dead-pending: skipped (ISAAC_DEAD_PENDING=0)")
        return []
    tus = sorted(lift_dir.glob("lifted_*.c"))
    if not tus:
        return []
    texts: dict[Path, str] = {}
    defined_funcs: set[str] = set()
    parks: set[str] = set()
    bare_callees: dict[str, set[str]] = {}
    for tu in tus:
        txt = _read_tu(tu)
        texts[tu] = txt
        parts = DEAD_PEND_DEF.split(txt)
        for i in range(1, len(parts), 2):
            fn, body = parts[i], parts[i + 1]
            defined_funcs.add(fn)
            if "recomp_jmp_pending =" in body or "recomp_jump_indirect" in body:
                _mark_owner_parks(fn, parks)
            bcs = set(DEAD_PEND_BARE.findall(body))
            if bcs:
                bare_callees.setdefault(fn, set()).update(bcs)
    # Conservatively mark hand-written guest bodies (missing_fns.c) as may-park.
    mf = Path(__file__).resolve().parent.parent / "host" / "src" / "missing_fns.c"
    if mf.exists():
        for m in DEAD_PEND_DEF.finditer(mf.read_text(encoding="utf-8", errors="ignore")):
            _mark_owner_parks(m.group(1), parks)
    # Fixed-point propagation: any function with an unchecked bare call to a
    # parking callee could itself return with recomp_jmp_pending != 0.
    changed = True
    while changed:
        changed = False
        for fn, callees in bare_callees.items():
            if fn not in parks and (callees & parks):
                if _mark_owner_parks(fn, parks):
                    changed = True
    touched: list[Path] = []
    total = 0
    for tu in tus:
        txt = texts[tu]
        n_tu = 0

        def _repl(m: re.Match[str]) -> str:
            nonlocal n_tu
            callee = m.group(1)
            if callee in defined_funcs and callee not in parks:
                n_tu += 1
                return callee + "(s);"
            return m.group(0)

        new = DEAD_PEND_CALL.sub(_repl, txt)
        if not n_tu:
            continue
        total += n_tu
        touched.append(tu)
        if not check_only:
            _write_tu(tu, new)
            _drop_objects(tu)
    print("dead-pending: %d provably-dead pending check(s) %s in %d TU(s) (%d parking funcs)"
          % (total, "to drop" if check_only else "dropped", len(touched), len(parks)))
    return touched


# --- Release 34: profile-guided cold-function __attribute__((minsize)) ------
# Across 7 V8 CPU profiles (boot, vanilla, heavy vanilla, rooms vanilla, heavy
# Fiend Folio, rooms Fiend Folio, world Fiend Folio, Room 3068 — 74 s active /
# 25.8 s lifted), only 1,253 of 26,578 lifted functions were ever touched.
# Keeping all 1,391 hot/wrapped/patched/main functions at full -O3 while
# tagging the remaining ~25,300 cold functions (and cold split parts) with
# __attribute__((minsize)) on their own preceding line (preserving column-0
# `void sub_...` markers for check_lifted/mkdispatch/mkstubs) cuts ~3+ MiB raw
# / ~1.0+ MiB deflate-9 with 0% FPS regression (paired with -mllvm
# -inline-threshold=45 in build_boot.py so 1-instruction recomp_rt.h helpers
# stay inlined). ISAAC_COLD_MINSIZE=0 skips the pass.
HOT_LIFTED_VAS: frozenset[int] = frozenset({
    0x00407170, 0x004071c0, 0x00407240, 0x00407250, 0x00407270, 0x00407280, 0x004072e0, 0x004073c0, 0x004073d0, 0x00407420,
    0x004074c0, 0x00407a60, 0x00407f10, 0x004081d0, 0x00408310, 0x00408590, 0x00408640, 0x00408830, 0x00408b90, 0x00408c10,
    0x00408c90, 0x00408d00, 0x00408e00, 0x00409030, 0x00409100, 0x00409120, 0x004098a0, 0x00409c08, 0x00409cb0, 0x0040a030,
    0x0040a080, 0x0040a0d0, 0x0040a140, 0x0040a1b0, 0x0040a220, 0x0040a380, 0x0040a5d0, 0x0040a690, 0x0040a6e0, 0x0040a780,
    0x0040a7e0, 0x0040aaf0, 0x0040ace0, 0x0040add0, 0x0040ae70, 0x0040b1d0, 0x0040b200, 0x0040b220, 0x0040b430, 0x0040b590,
    0x0040bcd0, 0x0040bd50, 0x0040bec0, 0x0040bf20, 0x0040bf30, 0x0040c000, 0x0040c1e0, 0x0040c200, 0x0040c210, 0x0040c3b0,
    0x0040c440, 0x0040c4a0, 0x0040c550, 0x0040c5c0, 0x0040c630, 0x0040c690, 0x0040c6b0, 0x0040c7f0, 0x0040cae0, 0x0040cb50,
    0x0040cc10, 0x0040ccd0, 0x0040cf00, 0x0040cf50, 0x0040d040, 0x0040d850, 0x0040db90, 0x0040dbed, 0x0040dc97, 0x0040e036,
    0x0040e110, 0x0040e2b0, 0x0040e520, 0x0040e910, 0x0040ed50, 0x00413b90, 0x00413c70, 0x00414050, 0x00414330, 0x00414440,
    0x00414550, 0x00414730, 0x00414a80, 0x00414e00, 0x00415170, 0x004155d0, 0x00415800, 0x00415bd0, 0x00415d20, 0x00415f80,
    0x00415fe0, 0x00416040, 0x00416440, 0x00416510, 0x004165a0, 0x00416770, 0x00416b70, 0x00416e80, 0x00417100, 0x00417170,
    0x004171b0, 0x00417200, 0x00417210, 0x00417260, 0x00417270, 0x00417280, 0x00417290, 0x00417320, 0x00417370, 0x00417430,
    0x00417480, 0x00417540, 0x00417630, 0x00417850, 0x00417870, 0x004178d0, 0x00418230, 0x00418500, 0x004185a6, 0x004186c0,
    0x00419750, 0x004199d0, 0x00419b50, 0x00419e70, 0x0041a790, 0x0041a7ce, 0x0041a855, 0x0041aabe, 0x0041ab37, 0x0041af60,
    0x0041b0b9, 0x0041b142, 0x0041b418, 0x0041b4a3, 0x0041b570, 0x0041b7b0, 0x0041bb50, 0x0041bdf0, 0x0041c070, 0x0041c2a0,
    0x0041c490, 0x0041c770, 0x0041ca00, 0x0041cb90, 0x0041ce30, 0x0041d030, 0x0041d150, 0x0041d1b0, 0x0041d390, 0x0041d4d0,
    0x0041d510, 0x0041d520, 0x0041d540, 0x0041e420, 0x0041fe80, 0x00420170, 0x00420a80, 0x004212c0, 0x00421400, 0x00421620,
    0x00421680, 0x00421770, 0x00422f80, 0x00423480, 0x004235c0, 0x00423950, 0x00423cc0, 0x00424130, 0x00424220, 0x00424420,
    0x00424510, 0x00424540, 0x004253b0, 0x004257b0, 0x004288a0, 0x00428b20, 0x004291c0, 0x0042a260, 0x0042a2f0, 0x0042c770,
    0x0042c880, 0x0042c8e0, 0x0042c920, 0x0042d030, 0x0042d7e0, 0x0042d9b0, 0x0042dbb0, 0x0042f430, 0x0042f7a0, 0x0042fba0,
    0x004303e0, 0x004305c0, 0x00431070, 0x00431310, 0x00431570, 0x00431640, 0x004358b0, 0x00435a50, 0x00435ad0, 0x00435c60,
    0x00435dd0, 0x0043eec0, 0x00440e50, 0x0044bfb0, 0x00452bf0, 0x00456370, 0x004563c0, 0x0046a0f0, 0x0046e290, 0x004855b0,
    0x00499380, 0x004997f0, 0x00499d20, 0x00499d60, 0x004a5d00, 0x004b0f50, 0x004b11a2, 0x004cdcf0, 0x004cdd20, 0x004cf210,
    0x004cf3c0, 0x004d3130, 0x004d6f80, 0x004d7190, 0x004d7250, 0x004d7340, 0x004d74a0, 0x004d7530, 0x004e45c0, 0x004e46d0,
    0x004e47c0, 0x00505cc0, 0x00508f40, 0x005111b0, 0x00512110, 0x00557bd0, 0x0056ff90, 0x0059c4c0, 0x005b1500, 0x005b1750,
    0x005b35b6, 0x005b39d0, 0x005ca593, 0x005ccc00, 0x005ccc20, 0x005cdb20, 0x005d2420, 0x005d2520, 0x005d4380, 0x00607620,
    0x0060abb0, 0x0060c620, 0x0060c700, 0x0060c800, 0x0060d6a0, 0x0060dc40, 0x0060de70, 0x00612970, 0x00612af0, 0x00612bb0,
    0x00612f36, 0x006139b0, 0x00613df0, 0x006146e0, 0x00614b10, 0x006174c0, 0x0061da10, 0x00624a80, 0x00624e10, 0x006250e2,
    0x006261f0, 0x0062cdc0, 0x006324d0, 0x00639750, 0x00651b10, 0x00652210, 0x006523e0, 0x00652a30, 0x00652b90, 0x00653070,
    0x0065b670, 0x0065cb60, 0x0065d200, 0x0065d950, 0x006627e0, 0x00664560, 0x00665370, 0x00665c60, 0x006660a0, 0x00666d40,
    0x006670f0, 0x00673660, 0x00676020, 0x00677780, 0x00678b7e, 0x006790c0, 0x00679400, 0x0067af60, 0x0067d1f0, 0x0067efe0,
    0x0067f070, 0x0067f104, 0x0067f1d0, 0x0067f260, 0x0067f310, 0x0067f420, 0x0067f670, 0x00682280, 0x00682740, 0x006828b0,
    0x00683060, 0x006831c0, 0x006832e0, 0x00683680, 0x006836c0, 0x00684cb0, 0x00684ce0, 0x006856c0, 0x006858b0, 0x00685a20,
    0x00685bc0, 0x0068b260, 0x0068bba0, 0x0068c2e0, 0x0068cdc0, 0x00692630, 0x00694fb0, 0x006950c0, 0x00698b40, 0x0069ba90,
    0x0069da00, 0x0069dac0, 0x0069e0c0, 0x0069e8c0, 0x0069ea30, 0x006a0150, 0x006a0d30, 0x006a2050, 0x006a2122, 0x006a24d0,
    0x006a5a60, 0x006a5f00, 0x006a69e0, 0x006a6f10, 0x006a80f0, 0x006a8120, 0x006a8db0, 0x006a8fa0, 0x006a9140, 0x006a93a0,
    0x006a98b0, 0x006a9c90, 0x006ab240, 0x006ab440, 0x006ac2a0, 0x006ac530, 0x006ac560, 0x006ac6e0, 0x006ac710, 0x006acb00,
    0x006acb60, 0x006acd10, 0x006ace60, 0x006ad3c0, 0x006ad500, 0x006ad750, 0x006ad870, 0x006add70, 0x006adf40, 0x006ae0a0,
    0x006ae280, 0x006ae7d0, 0x006ae820, 0x006b0a5d, 0x006b0eb0, 0x006b1000, 0x006b10d0, 0x006b10f0, 0x006b1260, 0x006b2000,
    0x006b2410, 0x006b2940, 0x006b2fa0, 0x006b5b90, 0x006b5c10, 0x006b5e60, 0x006b5fd0, 0x006b62b0, 0x006b7250, 0x006b7a80,
    0x006b7cc0, 0x006b7e00, 0x006b84e0, 0x006b8b20, 0x006b8f30, 0x006b99e0, 0x006baf40, 0x006bb790, 0x006bbdc0, 0x006be840,
    0x006c0f30, 0x006c1100, 0x006c1330, 0x006c2220, 0x006c2990, 0x006c4ac0, 0x006c4b30, 0x006cb2a0, 0x006cb2e0, 0x006cd410,
    0x006d18d0, 0x006d2b50, 0x006d2e50, 0x006d4840, 0x006d60a0, 0x006d7010, 0x006d7230, 0x006d7df0, 0x006d8b20, 0x006d90e0,
    0x006da710, 0x006de6bf, 0x006e02f0, 0x006e10cd, 0x006e21f0, 0x006e2570, 0x006e30a0, 0x006e3940, 0x006e69b0, 0x006e6c52,
    0x006e6dc8, 0x006e6e40, 0x006e8ae0, 0x006ed690, 0x006edda0, 0x006eef60, 0x006ef590, 0x006ef660, 0x006ef69c, 0x006f0090,
    0x006f4740, 0x006f6260, 0x006f8120, 0x006f8d60, 0x006f9000, 0x006f9400, 0x006f95a0, 0x006f9770, 0x006fa540, 0x006fadc0,
    0x006fbc10, 0x006fbf42, 0x006fd350, 0x006fd3f0, 0x006fd7c0, 0x006fe2f0, 0x006fe410, 0x006ff2a0, 0x00700060, 0x007009a0,
    0x00701a93, 0x00703190, 0x00703470, 0x00703950, 0x00705080, 0x00705ee0, 0x007069a0, 0x007078f0, 0x00708250, 0x00708630,
    0x00708e20, 0x00708eb0, 0x00708f90, 0x00709280, 0x007095c0, 0x00709770, 0x00709a30, 0x00709bc0, 0x00709cb0, 0x00709db0,
    0x00709e50, 0x0070c5c0, 0x0070d1e0, 0x0070d360, 0x0070f5e0, 0x00710dd0, 0x00710fa0, 0x00712180, 0x00713310, 0x00713440,
    0x00714770, 0x007151e0, 0x00718fe0, 0x007197d0, 0x00719ad0, 0x0071e9b0, 0x00720fe0, 0x00721310, 0x00722c80, 0x00724790,
    0x00727430, 0x00728780, 0x0072cff0, 0x0072fd10, 0x007307b0, 0x007308d0, 0x00731e00, 0x00733610, 0x007367d0, 0x00738040,
    0x00738470, 0x007387d0, 0x0073b06b, 0x0073e72e, 0x0073fc80, 0x00740bc0, 0x00740da0, 0x00740db0, 0x00740df0, 0x00741202,
    0x00744940, 0x007466d0, 0x00747360, 0x0074777e, 0x00747e10, 0x00748490, 0x00749fd6, 0x0074bae0, 0x0074e9b0, 0x0074f090,
    0x007507d0, 0x00753c30, 0x00755470, 0x00757ab0, 0x007588a0, 0x00758a70, 0x00758c20, 0x00758d00, 0x00758f90, 0x0075bf00,
    0x0075d1d0, 0x0075d850, 0x0075d900, 0x0075d9c0, 0x0075ea40, 0x0075f0e0, 0x00763570, 0x007706e0, 0x00770ca0, 0x00771200,
    0x00771550, 0x00771800, 0x00771d30, 0x00771f60, 0x007729d0, 0x00779320, 0x00779360, 0x00779620, 0x00779900, 0x00779a20,
    0x00779b40, 0x0077b020, 0x00780560, 0x00780f40, 0x00781b90, 0x00782160, 0x007826d0, 0x00782a60, 0x00782af0, 0x0078b350,
    0x0078b640, 0x0078bf18, 0x0078ca00, 0x0078dc20, 0x0078dc60, 0x0078dde0, 0x0078dff0, 0x0078e130, 0x0078e190, 0x0078e1f0,
    0x0078f840, 0x0078ff90, 0x00790af0, 0x007910f0, 0x007911f0, 0x00791380, 0x00791a40, 0x00793970, 0x00794e50, 0x0079f3c0,
    0x0079fa87, 0x007a0970, 0x007a0f50, 0x007a2220, 0x007a3d30, 0x007a42b0, 0x007a4ba0, 0x007a50ce, 0x007a6680, 0x007a6f12,
    0x007a7926, 0x007a8350, 0x007a8fd0, 0x007a91cb, 0x007aab70, 0x007ac7e0, 0x007ad860, 0x007adb30, 0x007aded0, 0x007ae1d0,
    0x007afc20, 0x007b0be0, 0x007b2230, 0x007b8cb0, 0x007b9940, 0x007b9aa0, 0x007b9b50, 0x007b9f60, 0x007bc740, 0x007bf490,
    0x007bf6c0, 0x007bfa0b, 0x007bfbdf, 0x007c299e, 0x007c3100, 0x007c32c0, 0x007c3a60, 0x007c4180, 0x007c7960, 0x007c7b10,
    0x007c9d10, 0x007ca7c0, 0x007ca840, 0x007cae60, 0x007cafe0, 0x007cb230, 0x007cb580, 0x007cb6e0, 0x007d2a40, 0x007d2fc0,
    0x007d4390, 0x007da770, 0x007db700, 0x007db860, 0x007db8d0, 0x007dba30, 0x007dc7b0, 0x007dd3b0, 0x007df600, 0x007df8e0,
    0x007dfaf0, 0x007e15a0, 0x007e17b0, 0x007e1d50, 0x007e1e70, 0x007e2c90, 0x007e3260, 0x007e33c0, 0x007e9042, 0x007e9080,
    0x007ea3e0, 0x007eb010, 0x007ebca0, 0x007ebd50, 0x007ec0a0, 0x007ec100, 0x007ec199, 0x007ed72b, 0x007ed8ee, 0x007eeeb0,
    0x007ef420, 0x007efa50, 0x007f01c0, 0x007f0780, 0x007f0800, 0x007f0df0, 0x007f2800, 0x007f3237, 0x007f5c81, 0x007f68b5,
    0x007fb250, 0x00800500, 0x00801ee0, 0x008020d0, 0x008024f0, 0x00802980, 0x00802e25, 0x00803327, 0x00803854, 0x00803b1d,
    0x0080608e, 0x008068f0, 0x00806c20, 0x0080bd20, 0x0080c1c6, 0x0080c810, 0x0080ea80, 0x0080f200, 0x00812d00, 0x00812f00,
    0x00812f50, 0x00813b30, 0x00813ce0, 0x0081456c, 0x00814980, 0x008151e0, 0x00816250, 0x00817830, 0x0081e250, 0x0081e520,
    0x0081f8b0, 0x008207a0, 0x00820fd0, 0x008242f0, 0x00824800, 0x00824a70, 0x00825de0, 0x00826ac6, 0x00828180, 0x0082ce40,
    0x0082d030, 0x0082f1c0, 0x00830950, 0x008318a0, 0x00832850, 0x00834fa0, 0x00837ab0, 0x00837fe0, 0x00838210, 0x00839840,
    0x008399a0, 0x0083a080, 0x0083c8d0, 0x0083d6e0, 0x00840ce0, 0x00841e20, 0x00842230, 0x00843df0, 0x008453c0, 0x00846ff0,
    0x008471c0, 0x0084c170, 0x0084c2c0, 0x0084f780, 0x00850480, 0x00851b20, 0x00856650, 0x008569a0, 0x008576c0, 0x00858050,
    0x0085bfd0, 0x0085bff0, 0x0085c270, 0x0085c590, 0x0085e2f0, 0x0085f0f0, 0x0085fcc0, 0x008607a0, 0x00860960, 0x00860ac0,
    0x00860ba0, 0x00860e8d, 0x00860f00, 0x00860fe0, 0x008610d0, 0x00861330, 0x00861410, 0x008614f0, 0x00861c0a, 0x00861ea0,
    0x00861f80, 0x00862060, 0x00862250, 0x00862fe0, 0x008630c0, 0x00863340, 0x00863680, 0x00863be0, 0x00864130, 0x00864210,
    0x00864300, 0x008646e0, 0x00864c30, 0x00864d80, 0x00865490, 0x008657c0, 0x00866060, 0x00866960, 0x0086ef50, 0x0086f090,
    0x0086f520, 0x0086f5b0, 0x0086f6e0, 0x0086fab0, 0x0086fc70, 0x0086fca0, 0x0086fd10, 0x0086fd40, 0x0086fdb0, 0x0086ffa0,
    0x008707b0, 0x00870b40, 0x00872090, 0x00872910, 0x00872980, 0x00872a20, 0x00872b10, 0x00872c60, 0x00872e90, 0x00872ff0,
    0x008730e0, 0x00873650, 0x00873740, 0x00874120, 0x00874400, 0x008746b0, 0x00874910, 0x0087a320, 0x00896ec0, 0x00897770,
    0x00897930, 0x00898140, 0x008983e0, 0x00898e00, 0x00899140, 0x008991a0, 0x00899710, 0x00899ef0, 0x0089b280, 0x0089c530,
    0x0089c650, 0x0089d390, 0x0089d610, 0x0089dab0, 0x0089dc20, 0x0089dc90, 0x0089e020, 0x0089e0b0, 0x0089e300, 0x0089e530,
    0x0089e8e0, 0x0089f2b0, 0x0089f500, 0x008a8810, 0x008a8970, 0x008a8fc0, 0x008a9440, 0x008a9520, 0x008a96d0, 0x008a9740,
    0x008aae80, 0x008ab3b0, 0x008ab750, 0x008abac0, 0x008abfe0, 0x008ac0b0, 0x008ac850, 0x008ae040, 0x008afd70, 0x008b0f80,
    0x008b2740, 0x008b3320, 0x008b3440, 0x008b3580, 0x008b3860, 0x008b4230, 0x008b47c0, 0x008b54a0, 0x008b5aa0, 0x008b5b40,
    0x008b5cf0, 0x008b6590, 0x008b70c0, 0x008b7240, 0x008b8370, 0x008b84b0, 0x008b8740, 0x008b88e0, 0x008b8980, 0x008b9820,
    0x008ba1e0, 0x008ba6d0, 0x008ba890, 0x008baa50, 0x008baab0, 0x008bb070, 0x008bb260, 0x008bb340, 0x008bb3b0, 0x008bb4f0,
    0x008bccf0, 0x008bcdb0, 0x008bda60, 0x008bf3a0, 0x008bf5b0, 0x008bf610, 0x008c1c30, 0x008c2000, 0x008c20d0, 0x008c2130,
    0x008c3330, 0x008c5910, 0x008caa30, 0x008d2450, 0x008ef990, 0x008efe10, 0x008f2d20, 0x008f30d0, 0x008f4a30, 0x008f5ad0,
    0x008f7420, 0x008f74c0, 0x008f8cd0, 0x00902cb0, 0x00902d60, 0x0090b150, 0x0090b900, 0x0090f760, 0x00910650, 0x00911120,
    0x00912560, 0x00916770, 0x0091e650, 0x00923920, 0x009299e4, 0x00929a20, 0x0092aea0, 0x0092cf10, 0x0092cfb0, 0x0092d140,
    0x0092dc30, 0x0092dd51, 0x0092e050, 0x0092e230, 0x0092e300, 0x0092e560, 0x0092e620, 0x0092eb00, 0x0092ef90, 0x0092ffc0,
    0x00930160, 0x00930220, 0x009305f0, 0x00930680, 0x00930980, 0x00930a70, 0x00931220, 0x009312f1, 0x0093134d, 0x00937720,
    0x00937dfc, 0x00937e5a, 0x0093da00, 0x0093e770, 0x0093ea00, 0x0093f1d0, 0x00940d30, 0x009428d0, 0x00942f20, 0x00943190,
    0x009432f0, 0x00943610, 0x009439d0, 0x00945130, 0x00949bc0, 0x0094d500, 0x009548d0, 0x00954cd0, 0x009555c0, 0x00956110,
    0x009561e0, 0x009562d0, 0x009563b0, 0x00956780, 0x009568e0, 0x009588a0, 0x00959618, 0x00959720, 0x00959e70, 0x0095b310,
    0x00960c10, 0x00961b00, 0x00965d30, 0x009666f0, 0x0096ce30, 0x0096f590, 0x0096fc70, 0x009704a0, 0x00971590, 0x00971810,
    0x009737b0, 0x00973c60, 0x00977cc0, 0x009785d0, 0x0097e3c0, 0x0097fe60, 0x0098b5e0, 0x0098dba0, 0x0098e170, 0x0098e4d0,
    0x00990cba, 0x00990e42, 0x009922c3, 0x00993a70, 0x00994670, 0x009947b0, 0x009948f0, 0x009956e0, 0x00995e00, 0x00996580,
    0x009979e0, 0x00997de0, 0x00997e70, 0x00998270, 0x00998880, 0x0099a8e0, 0x0099ac00, 0x0099acc0, 0x0099b182, 0x0099b520,
    0x009a2990, 0x009a2b30, 0x009a3eb0, 0x009a6140, 0x009a6570, 0x009a6a70, 0x009a6fe0, 0x009a7c90, 0x009a8230, 0x009a9250,
    0x009ab6d0, 0x009ab970, 0x009acfe0, 0x009ad210, 0x009af620, 0x009b5d20, 0x009b7650, 0x009b9310, 0x009b9380, 0x009b9480,
    0x009bac40, 0x009bb5d0, 0x009bb840, 0x009bba30, 0x009bd150, 0x009be080, 0x009be750, 0x009bea80, 0x009beba0, 0x009bfa70,
    0x009c34f0, 0x009c3890, 0x009c3990, 0x009c3ab0, 0x009c63a0, 0x009c6860, 0x009c79a0, 0x009cda19, 0x009cdd58, 0x009ce344,
    0x009ce3d3, 0x009ce781, 0x009cf000, 0x009cf050, 0x009d8070, 0x009d8096, 0x009d80f8, 0x009d859c, 0x009d9d59, 0x009e2830,
    0x009e2f20, 0x009e31b0, 0x009e9b50, 0x009f3140, 0x009f3360, 0x009f3540, 0x009f5890, 0x009f9b60, 0x009fa1b0, 0x00a0a720,
    0x00a0d870, 0x00a0d8e0, 0x00a0f4c0, 0x00a0f4e0, 0x00a0f500, 0x00a0f550, 0x00a0fed0, 0x00a0ff90, 0x00a0ffc0, 0x00a10030,
    0x00a102e0, 0x00a10350, 0x00a10390, 0x00a10420, 0x00a10480, 0x00a104e0, 0x00a10570, 0x00a105a0, 0x00a10600, 0x00a10760,
    0x00a10950, 0x00a10d00, 0x00a10dd0, 0x00a10e70, 0x00a10fa0, 0x00a11080, 0x00a11160, 0x00a11210, 0x00a112a0, 0x00a112c0,
    0x00a11780, 0x00a118d0, 0x00a120f0, 0x00a121b0, 0x00a12240, 0x00a12280, 0x00a122d0, 0x00a12650, 0x00a12720, 0x00a12820,
    0x00a128f0, 0x00a129a0, 0x00a12c00, 0x00a12d50, 0x00a12ea0, 0x00a13510, 0x00a13750, 0x00a139f0, 0x00a13cd0, 0x00a14050,
    0x00a140c0, 0x00a14200, 0x00a14250, 0x00a14270, 0x00a143f0, 0x00a14c00, 0x00a14de7, 0x00a15040, 0x00a150d0, 0x00a15770,
    0x00a157f0, 0x00a159a0, 0x00a159d0, 0x00a16c60, 0x00a16ec0, 0x00a16f50, 0x00a17180, 0x00a171a5, 0x00a172e0, 0x00a178d0,
    0x00a179c0, 0x00a17cee, 0x00a17ea0, 0x00a17f40, 0x00a18230, 0x00a18300, 0x00a18530, 0x00a18750, 0x00a18a20, 0x00a19180,
    0x00a19bc0, 0x00a1a730, 0x00a1ad90, 0x00a1ae80, 0x00a1af90, 0x00a1b050, 0x00a1b140, 0x00a1b410, 0x00a1b4a0, 0x00a1b580,
    0x00a1b8e0, 0x00a1bb10, 0x00a1bd80, 0x00a1dfd0, 0x00a1e8d0, 0x00a1e970, 0x00a1ea20, 0x00a1eed0, 0x00a1f280, 0x00a1fc00,
    0x00a20240, 0x00a20390, 0x00a205a0, 0x00a20730, 0x00a207d0, 0x00a20940, 0x00a209e0, 0x00a20ab0, 0x00a20fb0, 0x00a230b0,
    0x00a23160, 0x00a23260, 0x00a24960, 0x00a24a20, 0x00a24a50, 0x00a24ab0, 0x00a24ca0, 0x00a24dd0, 0x00a24e10, 0x00a25770,
    0x00a266a0, 0x00a26af0, 0x00a26f20, 0x00a26fb0, 0x00a26fe0, 0x00a27980, 0x00a280b0, 0x00a28f60, 0x00a29b10, 0x00a2a990,
    0x00a2aa60, 0x00a2ab40, 0x00a2ac90, 0x00a2ae60, 0x00a2b5c2, 0x00a2b5c7, 0x00a2b5c8, 0x00a2b5e1, 0x00a2bb10, 0x00a2bd90,
    0x00a2bfe0, 0x00a523e0, 0x00a52410, 0x00a52540, 0x00a52820, 0x00a55a50, 0x00a55d60, 0x00a55e20, 0x00a55ef0, 0x00a561f0,
    0x00a56c30, 0x00a5a7a0, 0x00a5e660, 0x00a5f090, 0x00a62e10, 0x00a62f10, 0x00a62f90, 0x00a648b0, 0x00a64a50, 0x00a663c0,
    0x00a66e30, 0x00a670c0, 0x00a671b0, 0x00a67435, 0x00a67571, 0x00a6758a, 0x00a676fd, 0x00a678d1, 0x00a67bd0, 0x00a68320,
    0x00a68490, 0x00a68790, 0x00a687f0, 0x00a68a50, 0x00a68b50, 0x00a68b80, 0x00a68c40, 0x00a68c50, 0x00a68cf0, 0x00a69090,
    0x00a69510, 0x00a69760, 0x00a69b30, 0x00a6c510, 0x00a6c540, 0x00a6c580, 0x00a6c650, 0x00a6dab0, 0x00a6de60, 0x00a6fe70,
    0x00a714e0, 0x00a722c0, 0x00a7b6a0, 0x00a7b7dc, 0x00a7b7f0, 0x00a7b806, 0x00a7b930, 0x00a7b940, 0x00a7c2c0, 0x00a7c760,
    0x00a7cba0, 0x00a7d120, 0x00a7da80, 0x00a7fb00, 0x00a80ef0, 0x00a812f0, 0x00a83fd0, 0x00a85710, 0x00a89c90, 0x00a89d70,
    0x00a8b7d0, 0x00a90f30, 0x00a96800, 0x00a96980, 0x00a96cc0, 0x00a97100, 0x00a973a0, 0x00a97450, 0x00a976e0, 0x00a97730,
    0x00a9e720, 0x00a9e950, 0x00a9f630, 0x00a9fb80, 0x00a9fde0, 0x00a9ff10, 0x00a9ff90, 0x00aa0050, 0x00aa0490, 0x00aa0640,
    0x00aa08f0, 0x00aa0990, 0x00aa0c20, 0x00aa0c40, 0x00aa0f40, 0x00aa13a0, 0x00aa13f0, 0x00aa1610, 0x00aa1830, 0x00aa1a40,
    0x00aa1b10, 0x00aa1c60, 0x00aa2580, 0x00aa27b0, 0x00aa27f6, 0x00aa2850, 0x00aa3270, 0x00aa38a0, 0x00aa40e0, 0x00aa4340,
    0x00aa44d0, 0x00aa4f20, 0x00aa5250, 0x00aa7670, 0x00aa7e80, 0x00aa93e0, 0x00aa94a0, 0x00aaad10, 0x00aaae20, 0x00aaaf50,
    0x00aab120, 0x00aaddd0, 0x00aaf6b0, 0x00aaf700, 0x00aaf7e0, 0x00aaf9d0, 0x00aafdb0, 0x00aafed0, 0x00ab00b0, 0x00ab2040,
    0x00ab2d80, 0x00ab3120, 0x00ab33f0, 0x00abb750, 0x00abd900, 0x00ad3b30, 0x00ad41d0, 0x00ad42e0, 0x00adb9c0, 0x00aef12b,
    0x00aef15c, 0x00aef5c4, 0x00aef624, 0x00aef638, 0x00aef6ad, 0x00aefe20, 0x00af0210, 0x00af05df, 0x00af05e5, 0x00af05f1,
    0x00af0770, 0x00af0780, 0x00af0800, 0x00af08b1, 0x00af08bd, 0x00af08c3, 0x00af08c9, 0x00af08ff, 0x00af0905, 0x00af0911,
    0x00af0917,
})
MINSIZE_ATTR_LINE = "__attribute__((minsize))"
COLD_MINSIZE_DEF = re.compile(
    r"^(?:void sub_([0-9a-f]{8})[A-Za-z0-9_]*\(CpuState \*restrict s\) \{|"
    r"static void (?:__attribute__\(\(noinline\)\) )?sub_([0-9a-f]{8})[A-Za-z0-9_]*__p[0-9]+\(CpuState \*restrict s, uint32_t nb\) \{)"
)


def apply_cold_minsize(lift_dir: Path, check_only: bool = False) -> list[Path]:
    """Tag cold lifted functions (and cold split parts) with
    __attribute__((minsize)) on their own preceding line. Idempotent."""
    import os
    if os.environ.get("ISAAC_COLD_MINSIZE") == "0":
        print("cold-minsize: skipped (ISAAC_COLD_MINSIZE=0)")
        return []
    touched: list[Path] = []
    total = 0
    for tu in sorted(lift_dir.glob("lifted_*.c")):
        txt = _read_tu(tu)
        lines = txt.splitlines(keepends=True)
        out: list[str] = []
        n_tu = 0
        prev_stripped = ""
        for line in lines:
            m = COLD_MINSIZE_DEF.match(line)
            if m and prev_stripped != MINSIZE_ATTR_LINE:
                va_hex = m.group(1) or m.group(2)
                if int(va_hex, 16) not in HOT_LIFTED_VAS:
                    nl = "\r\n" if line.endswith("\r\n") else "\n"
                    out.append(MINSIZE_ATTR_LINE + nl)
                    n_tu += 1
            out.append(line)
            prev_stripped = line.rstrip("\r\n")
        if not n_tu:
            continue
        total += n_tu
        touched.append(tu)
        if not check_only:
            _write_tu(tu, "".join(out))
            _drop_objects(tu)
    print("cold-minsize: %d cold function(s) %s __attribute__((minsize)) in %d TU(s)"
          % (total, "to tag" if check_only else "tagged", len(touched)))
    return touched


COLD_IC_SITE = re.compile(r"(?<!\()\brecomp_call_indirect\(s, ")


def apply_cold_no_ic(lift_dir: Path, check_only: bool = False) -> list[Path]:
    """Suppress per-site RECOMP_CALL_IC macro expansion in cold functions by
    parenthesizing `recomp_call_indirect(s, ...)` -> `(recomp_call_indirect)(s, ...)`.
    Hot functions (HOT_LIFTED_VAS) keep full monomorphic inline caches; cold
    functions call the shared `recomp_call_indirect` helper directly, removing
    ~17.9k cold IC expansions (35.7k unique .bss addresses). Idempotent."""
    import os
    if os.environ.get("ISAAC_COLD_NO_IC") == "0":
        print("cold-no-ic: skipped (ISAAC_COLD_NO_IC=0)")
        return []
    touched: list[Path] = []
    total = 0
    for tu in sorted(lift_dir.glob("lifted_*.c")):
        txt = _read_tu(tu)
        ms = list(DEAD_PEND_DEF.finditer(txt))
        if not ms:
            continue
        out: list[str] = []
        pos = 0
        n_tu = 0
        for idx, m in enumerate(ms):
            end = ms[idx + 1].start() if idx + 1 < len(ms) else len(txt)
            out.append(txt[pos:m.start()])
            seg = txt[m.start():end]
            va = int(m.group(1)[4:12], 16)
            if va not in HOT_LIFTED_VAS and "recomp_call_indirect(s, " in seg:
                seg, k = COLD_IC_SITE.subn("(recomp_call_indirect)(s, ", seg)
                n_tu += k
            out.append(seg)
            pos = end
        out.append(txt[pos:])
        if not n_tu:
            continue
        total += n_tu
        touched.append(tu)
        if not check_only:
            _write_tu(tu, "".join(out))
            _drop_objects(tu)
    print("cold-no-ic: %d cold indirect call site(s) %s IC in %d TU(s)"
          % (total, "to drop" if check_only else "dropped", len(touched)))
    return touched


# --- round 124 (issue 18): MMX intrinsics at their real width -------------
# The lifter's by-value CALLOTHER path is uint32_t-shaped: an MMX op with
# 64-bit operands is emitted as
#     recomp_wr64(&s->ST4[0], (uint64_t)recomp_other_paddsw(s, (uint32_t)(A), (uint32_t)(B)));
# so lanes 2..3 (bytes 4..7) of every such op are lost (recomp_rt.c's header
# note 1). The census of the lift says where that matters: every one of the
# 200 sites of these seven names is in libtheora's MMX kernels -- frag recon
# 0x00ae4630 / 0x00ae46e0 / 0x00ae4750, the iDCTs 0x00ae4830 / 0x00ae4bf0 and
# the loop filter 0x00ae53b0 -- so every decoded Theora plane came out with
# the upper half of each dword zero (2 of every 4 bytes), and every ending
# video was green stripes once its frames reached the screen. Each site is
# rewritten to the 64-bit helper (recomp_rt.c recomp_other64_*): same
# operands, uint64_t casts. Idempotent: a rewritten site no longer matches.
MMX64_OPS = ("paddsw", "pmulhw", "psraw", "psllw", "paddusb", "psubusb", "packsswb")
MMX64_SITE = re.compile(r"\(uint64_t\)recomp_other_(%s)\(s, " % "|".join(MMX64_OPS))
MMX64_DECLS_MARK = "/* LIFT-PATCH mmx64: the 64-bit MMX helpers (recomp_rt.c) */"
MMX64_DECLS = MMX64_DECLS_MARK + "\n" + "".join(
    "uint64_t recomp_other64_%s(CpuState *restrict s, uint64_t a, uint64_t b);\n" % op for op in MMX64_OPS)


def mmx64_text(text: str) -> tuple[str, int]:
    """Rewrite every 64-bit-result MMX CALLOTHER site in one TU's text."""
    out, pos, n = [], 0, 0
    for m in MMX64_SITE.finditer(text):
        if m.start() < pos:
            continue
        i, depth, args, cur = m.end(), 1, [], m.end()
        while depth:                                   # the argument list, to its closing parenthesis
            c = text[i]
            if c == "(":
                depth += 1
            elif c == ")":
                depth -= 1
            elif c == "," and depth == 1:
                args.append(text[cur:i]); cur = i + 1
            i += 1
        args.append(text[cur:i - 1])
        args = [a.strip() for a in args]
        if len(args) != 2 or not all(a.startswith("(uint32_t)(") for a in args):
            raise SystemExit("mmx64: unexpected site shape at offset %d: %s" % (m.start(), text[m.start():i][:200]))
        out.append(text[pos:m.start()])
        out.append("(uint64_t)recomp_other64_%s(s, %s)" % (m.group(1), ", ".join("(uint64_t)" + a[len("(uint32_t)"):] for a in args)))
        pos, n = i, n + 1
    out.append(text[pos:])
    return "".join(out), n


def apply_mmx64(lift_dir: Path, check_only: bool = False) -> list[Path]:
    """Every 64-bit MMX CALLOTHER site calls the 64-bit helper. Returns the TUs modified."""
    touched: list[Path] = []
    total = 0
    for tu in sorted(lift_dir.glob("lifted_*.c")):
        text = _read_tu(tu)
        new, n = mmx64_text(text)
        if not n:
            continue
        total += n
        touched.append(tu)
        if check_only:
            continue
        if MMX64_DECLS_MARK not in new:
            inc = '#include "lifted_decls.h"'
            at = new.find(inc)
            if at < 0:
                raise SystemExit("mmx64: %s has no %s line to put the declarations after" % (tu.name, inc))
            eol = new.find("\n", at) + 1
            nl = "\r\n" if new[eol - 2:eol] == "\r\n" else "\n"
            new = new[:eol] + MMX64_DECLS.replace("\n", nl) + new[eol:]
        _write_tu(tu, new)
        _drop_objects(tu)
    print("mmx64: %d MMX site(s) %s the 64-bit helpers in %d TU(s)"
          % (total, "do not call" if check_only else "now call", len(touched)))
    return touched


def find_function(text: str, name: str, split_too: bool = False) -> tuple[int, int] | None:
    """Return (start, end) of `void <name>(CpuState *restrict s) { ... }` at
    column 0, matching the closing brace at column 0 (the lifter's layout).

    split_too: also a function the lifter split into parts. Its opening line
    carries a comment (`{   /* LIFT-SPLIT v2 ... */`) and its body is the
    dispatcher over the parts; a wrapper goes around that dispatcher like around
    any other body. Round 103's hooks were silently not installed on seven of
    the largest functions because the plain pattern does not match that line."""
    tail = r"[^\n]*\n" if split_too else r"\n"
    m = re.search(r"^void %s\(CpuState \*restrict s\) \{%s" % (re.escape(name), tail), text, re.M)
    if not m:
        return None
    end = text.find("\n}\n", m.start())
    if end < 0:
        return None
    return m.start(), end + 3


def apply_lift_patches(lift_dir: Path, check_only: bool = False) -> list[Path]:
    """Apply every patch whose function lives in lift_dir. Returns the TUs
    that were modified (their objects must be recompiled)."""
    touched: list[Path] = []
    tus = sorted(lift_dir.glob("lifted_*.c"))
    for va, (reason, body) in PATCHES.items():
        name = "sub_%08x" % va
        if ("RECOMP_VA(0x%xu);" % va) not in body:
            raise SystemExit("lift patch %s lacks its RECOMP_VA marker" % name)
        hit = None
        for tu in tus:
            text = tu.read_text(encoding="utf-8")
            span = find_function(text, name)
            if span:
                hit = (tu, text, span)
                break
        if not hit:
            print("lift-patch %s: function not found in %s (nothing to do)" % (name, lift_dir))
            continue
        tu, text, (a, b) = hit
        current = text[a:b]
        if current.startswith(body.split("\n", 1)[0]) and MARKER in current:
            print("lift-patch %s: already applied in %s" % (name, tu.name))
            continue
        if check_only:
            print("lift-patch %s: NOT applied in %s (%s)" % (name, tu.name, reason))
            touched.append(tu)
            continue
        new_text = text[:a] + body + text[b:]
        tu.write_text(new_text, encoding="utf-8")
        obj = tu.with_suffix(".o")
        if obj.exists():
            obj.unlink()
        touched.append(tu)
        print("lift-patch %s: applied in %s (%s); %s dropped for recompile" % (
            name, tu.name, reason, obj.name))
    # round 110: the REPENTOGON layer's instruction hooks (RGON_INSN_HOOKS). They
    # go in here, before the wrappers and the split of the giants: both carry the
    # text along (a wrapped body is renamed, a split one cut at labels), and on a
    # tree already wrapped or split the pass finds the body under its new name.
    touched += [tu for tu in apply_insn_hooks(lift_dir, check_only=check_only) if tu not in touched]
    # round 124: MMX ops at 64 bits (the Theora decoder's kernels)
    touched += [tu for tu in apply_mmx64(lift_dir, check_only=check_only) if tu not in touched]
    return touched


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--dir", type=Path, required=True, help="lift output dir (lifted_*.c)")
    ap.add_argument("--check", action="store_true", help="report only; exit 1 if any patch is missing")
    ap.add_argument("--entry-first", action="store_true",
                    help="run only the entry-first pass (every goto-shaped function starts at its entry block)")
    args = ap.parse_args()
    if args.entry_first:
        touched = apply_entry_first(args.dir, check_only=args.check)
        if args.check:
            return 1 if touched else 0
        return 0
    touched = apply_lift_patches(args.dir, check_only=args.check)
    touched += apply_purge_patches(args.dir, check_only=args.check)
    touched += apply_call_slim(args.dir, check_only=args.check)
    touched += apply_ret_eip(args.dir, check_only=args.check)
    touched += apply_dead_pending(args.dir, check_only=args.check)
    touched += apply_cold_minsize(args.dir, check_only=args.check)
    touched += apply_cold_no_ic(args.dir, check_only=args.check)
    if args.check:
        return 1 if touched else 0
    return 0


if __name__ == "__main__":
    sys.exit(main())
