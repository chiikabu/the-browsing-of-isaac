"""Verify the built flat and segmented linear-memory images byte for byte.

A memory image that is subtly wrong produces a lift that fails thousands of
instructions later with no clue why, so this checks the whole thing rather than
spot-checking: every section's raw bytes must appear at its VA, every BSS tail
byte must be zero, and the boot-critical structures must be readable at the
addresses host_boot.c hard-codes. The browser's segmented image must reconstruct
the same bytes as the zero-extended flat image.

Writes output/recomp/host/memimage-verify.json.

Run:  python scripts/recomp/host/verify_memimage.py
"""

import json
import sqlite3
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from pe import PE, OUT_DIR, REPO_ROOT, hexva  # noqa: E402
from memimage import (  # noqa: E402
    DROP_SECTIONS,
    find_rdata_strip_ranges,
    find_text_keep_ranges,
)

# Constants host_boot.c hard-codes. If the image and the header disagree the
# boot path reads garbage, so they are checked against the PE here.
EXPECT = {
    "ISAAC_IMAGE_BASE": 0x00400000,
    "ISAAC_IMAGE_SIZE": 0x008FE000,
    "ISAAC_ENTRY_VA": 0x00AEFC46,
    "ISAAC_MAIN_VA": 0x00931050,
    "ISAAC_XI_START_VA": 0x00B18C10,
    "ISAAC_XI_END_VA": 0x00B18C24,
    "ISAAC_XC_START_VA": 0x00B18A2C,
    "ISAAC_XC_END_VA": 0x00B18C04,
    "ISAAC_TLS_CB_VA": 0x00B18C2C,
    "ISAAC_TLS_INDEX_VA": 0x00C71628,
    "ISAAC_IAT_VA": 0x00B18000,
    "ISAAC_STACK_SIZE": 0x00100000,
}


def main():
    pe = PE()
    img_path = OUT_DIR / "isaac.mem"
    if not img_path.exists():
        print("no isaac.mem; run memimage.py first")
        return 1
    img = img_path.read_bytes()
    base = pe.image_base
    failures = []
    checks = []

    # The flat image is trimmed of trailing zeros -- shipping them is waste,
    # and wasm linear memory is zero-initialised, so any byte past the end of
    # the blob is already 0. Reads therefore zero-extend rather than fail;
    # `isaac.mem` is a prefix of the full image, not the whole of it.
    def rd(va, n):
        off = va - base
        if off < 0 or off + n > EXPECT["ISAAC_IMAGE_SIZE"]:
            return None
        got = img[off:off + n]
        if len(got) < n:
            got = got + b"\0" * (n - len(got))
        return got

    # The browser loads ISMG segments, not the flat image checked below.
    segmented_check = {"check": "segmented image matches flat image",
                       "bytes": pe.size_of_image, "ok": False}
    try:
        packed = (OUT_DIR / "isaac.segs.bin").read_bytes()
        if len(packed) < 16:
            raise ValueError("truncated ISMG header")
        magic, version, count, segment_base = struct.unpack_from("<4sIII", packed)
        if magic != b"ISMG" or version != 1:
            raise ValueError("expected ISMG version 1")
        if segment_base != base:
            raise ValueError("ISMG image base %s differs from PE base %s" %
                             (hexva(segment_base), hexva(base)))
        payload = 16 + count * 8
        if payload > len(packed):
            raise ValueError("truncated ISMG segment table")
        segmented_check["segmentCount"] = count
        restored = bytearray(pe.size_of_image)
        for i in range(count):
            va, size = struct.unpack_from("<II", packed, 16 + i * 8)
            offset = va - base
            if offset < 0 or offset + size > pe.size_of_image:
                raise ValueError("ISMG segment %d lies outside PE image" % i)
            if payload + size > len(packed):
                raise ValueError("truncated ISMG segment %d payload" % i)
            restored[offset:offset + size] = packed[payload:payload + size]
            payload += size
        if payload != len(packed):
            raise ValueError("ISMG has %d bytes beyond declared payload" %
                             (len(packed) - payload))
        if len(img) > pe.size_of_image:
            raise ValueError("flat image exceeds PE SizeOfImage")
        flat_image = img + b"\0" * (pe.size_of_image - len(img))
        if restored != flat_image:
            first = next(i for i, (got, want) in
                         enumerate(zip(restored, flat_image)) if got != want)
            segmented_check["firstMismatchVa"] = hexva(base + first)
            raise ValueError("ISMG bytes differ from flat image at %s" %
                             hexva(base + first))
        segmented_check["ok"] = True
    except (OSError, ValueError, struct.error) as e:
        segmented_check["error"] = str(e)
        failures.append("segmented image: %s" % e)
    checks.append(segmented_check)

    # 1. every section's expected bytes appear at its VA (and stripped/dropped spans are zero)
    text_keep, text_groups = find_text_keep_ranges(pe)
    rdata_strip = find_rdata_strip_ranges(pe)
    for s in pe.sections:
        if s.name in DROP_SECTIONS:
            got = rd(base + s.rva, s.raw_size)
            ok = got is not None and not any(got)
            checks.append({"check": "dropped section is absent/zero",
                           "section": s.name, "bytes": s.raw_size, "ok": ok})
            if not ok:
                failures.append("%s should have been dropped" % s.name)
            continue
        if s.name == ".text":
            want = bytearray(s.raw_size)
            slo = base + s.rva
            shi = slo + s.raw_size
            kept = 0
            for a, b in text_keep:
                ca, cb = max(a, slo), min(b, shi)
                if cb > ca:
                    off = ca - slo
                    want[off:off + (cb - ca)] = pe.data[s.raw_offset + off:s.raw_offset + off + (cb - ca)]
                    kept += cb - ca
            got = rd(base + s.rva, s.raw_size)
            ok = got is not None and got == bytes(want)
            checks.append({"check": "stripped .text matches carve-out mask",
                           "section": s.name, "keptBytes": kept,
                           "keptSpans": len(text_keep), "ok": ok})
            if not ok:
                failures.append(".text bytes differ from expected carve-out mask")
            # Cross-check against pe-index.sqlite jtabs when available
            sql_hits = list((REPO_ROOT / "output" / "decomp").rglob("pe-index.sqlite"))
            if sql_hits:
                con = sqlite3.connect(str(sql_hits[0]))
                jtabs = con.execute("SELECT start, end FROM seg WHERE kind='jtab' ORDER BY start").fetchall()
                con.close()
                jbad = 0
                for ja, jb in jtabs:
                    want_j = pe.read_at_rva(ja - base, jb - ja)
                    got_j = rd(ja, jb - ja)
                    if got_j != want_j:
                        jbad += 1
                checks.append({"check": "pe-index jtabs preserved verbatim",
                               "section": s.name, "tables": len(jtabs), "bad": jbad, "ok": jbad == 0})
                if jbad:
                    failures.append("%d pe-index jtabs corrupted in stripped .text" % jbad)
            continue
        if s.name == ".rdata":
            want = bytearray(pe.data[s.raw_offset:s.raw_offset + s.raw_size])
            slo = base + s.rva
            shi = slo + s.raw_size
            zeroed = 0
            for a, b in rdata_strip:
                ca, cb = max(a, slo), min(b, shi)
                if cb > ca:
                    off = ca - slo
                    want[off:off + (cb - ca)] = b"\0" * (cb - ca)
                    zeroed += cb - ca
            got = rd(base + s.rva, s.raw_size)
            ok = got is not None and got == bytes(want)
            checks.append({"check": ".rdata live bytes intact & loader tail zeroed",
                           "section": s.name, "bytes": s.raw_size - zeroed,
                           "loaderStrippedBytes": zeroed, "ok": ok})
            if not ok:
                failures.append(".rdata bytes differ from expected live+zeroed mask")
            continue
        want = pe.data[s.raw_offset:s.raw_offset + s.raw_size]
        got = rd(base + s.rva, s.raw_size)
        ok = got is not None and got == want
        checks.append({"check": "section bytes at VA", "section": s.name,
                       "bytes": s.raw_size, "ok": ok})
        if not ok:
            failures.append("%s raw bytes mismatch" % s.name)

    # 2. BSS tails are zero
    for s in pe.sections:
        if s.name in DROP_SECTIONS or not s.bss_tail:
            continue
        got = rd(base + s.rva + s.raw_size, s.bss_tail)
        ok = got is not None and not any(got)
        checks.append({"check": "BSS tail zeroed", "section": s.name,
                       "bytes": s.bss_tail, "ok": ok})
        if not ok:
            failures.append("%s BSS tail not zero" % s.name)

    # 3. PE headers present (__scrt_is_managed_app dereferences __ImageBase)
    ok = rd(base, 2) == b"MZ"
    checks.append({"check": "'MZ' at image base", "ok": ok})
    if not ok:
        failures.append("no MZ at image base")

    # 4. host_boot.c constants agree with the PE
    got = {
        "ISAAC_IMAGE_BASE": pe.image_base,
        "ISAAC_IMAGE_SIZE": pe.size_of_image,
        "ISAAC_ENTRY_VA": pe.entry_va,
        "ISAAC_STACK_SIZE": pe.stack_reserve,
    }
    boot = json.loads((OUT_DIR / "boot-tables.json").read_text(encoding="utf-8"))
    tabs = {t["startVa"]: t for t in boot["startup"]["initTermTables"]}
    xi = min(tabs.values(), key=lambda t: t["nonNull"])
    xc = max(tabs.values(), key=lambda t: t["nonNull"])
    got.update({
        "ISAAC_MAIN_VA": boot["startup"]["mainVa"],
        "ISAAC_XI_START_VA": xi["startVa"], "ISAAC_XI_END_VA": xi["endVa"],
        "ISAAC_XC_START_VA": xc["startVa"], "ISAAC_XC_END_VA": xc["endVa"],
        "ISAAC_TLS_CB_VA": boot["tls"]["callbacksAddrVa"],
        "ISAAC_TLS_INDEX_VA": boot["tls"]["indexAddrVa"],
        "ISAAC_IAT_VA": base + boot["iat"]["iatDirRva"],
    })
    for k, want in EXPECT.items():
        ok = got.get(k) == want
        checks.append({"check": "header constant", "name": k,
                       "expected": hexva(want), "actual": hexva(got.get(k)),
                       "ok": ok})
        if not ok:
            failures.append("%s: header says %s, PE says %s" % (
                k, hexva(want), hexva(got.get(k))))

    # 5. the boot-critical tables are readable IN THE IMAGE
    for name, va, n in (("XI table", EXPECT["ISAAC_XI_START_VA"],
                         EXPECT["ISAAC_XI_END_VA"] - EXPECT["ISAAC_XI_START_VA"]),
                        ("XC table", EXPECT["ISAAC_XC_START_VA"],
                         EXPECT["ISAAC_XC_END_VA"] - EXPECT["ISAAC_XC_START_VA"]),
                        ("IAT", EXPECT["ISAAC_IAT_VA"], 2600)):
        blob = rd(va, n)
        ok = blob is not None and len(blob) == n
        checks.append({"check": "readable in image", "name": name,
                       "va": hexva(va), "bytes": n, "ok": ok})
        if not ok:
            failures.append("%s not readable in image" % name)

    # 6. initialiser targets, read out of the IMAGE, all land in .text
    tlo, thi = pe.text_bounds_va()
    bad = 0
    total = 0
    for start, end in ((EXPECT["ISAAC_XI_START_VA"], EXPECT["ISAAC_XI_END_VA"]),
                       (EXPECT["ISAAC_XC_START_VA"], EXPECT["ISAAC_XC_END_VA"])):
        for p in range(start, end, 4):
            v = struct.unpack("<I", rd(p, 4))[0]
            if not v:
                continue
            total += 1
            if not (tlo <= v < thi):
                bad += 1
    checks.append({"check": "initialiser targets in .text",
                   "count": total, "outside": bad, "ok": bad == 0})
    if bad:
        failures.append("%d initialiser targets outside .text" % bad)
    if total != 121:
        failures.append("expected 121 initialisers, image has %d" % total)
    checks.append({"check": "initialiser count", "expected": 121,
                   "actual": total, "ok": total == 121})

    # 7. TLS callback readable and inside .text
    cb = struct.unpack("<I", rd(EXPECT["ISAAC_TLS_CB_VA"], 4))[0]
    ok = cb == 0x00AEFEC1 and tlo <= cb < thi
    checks.append({"check": "TLS callback", "actual": hexva(cb), "ok": ok})
    if not ok:
        failures.append("TLS callback wrong: %s" % hexva(cb))

    # The trim is only safe if every trimmed byte really was zero.
    trimmed = EXPECT["ISAAC_IMAGE_SIZE"] - len(img)
    checks.append({"check": "flat image is a zero-trimmed prefix",
                   "trimmedBytes": trimmed,
                   "note": "consumer must zero-fill to SizeOfImage",
                   "ok": trimmed >= 0})
    result = {"imageBytes": len(img),
              "sizeOfImage": EXPECT["ISAAC_IMAGE_SIZE"],
              "trailingZeroBytesTrimmed": trimmed,
              "consumerContract": "place isaac.mem at 0x00400000 in zero-filled "
                                  "linear memory; bytes past its end are zero "
                                  "by construction",
              "checks": checks, "failures": failures, "pass": not failures}
    (OUT_DIR / "memimage-verify.json").write_text(
        json.dumps(result, indent=1), encoding="utf-8")

    width = max(len(c.get("name") or c.get("section") or "") for c in checks)
    for c in checks:
        label = c.get("name") or c.get("section") or ""
        print("  [%s] %-32s %-*s %s" % (
            "ok" if c["ok"] else "FAIL", c["check"], width, label,
            "" if c["ok"] else "expected %s actual %s" % (
                c.get("expected"), c.get("actual"))))
    print()
    print("image %d bytes, %d checks, %d failures -> %s" % (
        len(img), len(checks), len(failures), "PASS" if not failures else "FAIL"))
    for f in failures:
        print("  FAIL:", f)
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
