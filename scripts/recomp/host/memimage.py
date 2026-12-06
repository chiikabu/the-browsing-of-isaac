"""Build the initial wasm linear-memory image from the PE.

Addressing model is IDENTITY: guest VA == wasm linear-memory byte offset. The
image therefore occupies [imageBase, imageBase+SizeOfImage) of linear memory and
nothing has to be relocated or marshalled.

Produces three shippable forms so the size/complexity tradeoff is a measurement
rather than an opinion:

  A. flat      isaac.mem            one contiguous span, memcpy'd at boot
  B. segmented isaac.segs.bin       zero runs >= threshold elided, + index
  C. wasm data isaac.data.wasm      segments wrapped in a passive-data wasm module

Each is also compressed with gzip and brotli, because what ships is the
compressed bytes, not the raw ones.

Release 34 size optimisation:
  - Drop `.reloc` (unused at preferred base) and `.rsrc` (zero runtime/host
    reads; Win32 icon/image imports are stubbed).
  - Zero PE loader-only `.rdata` tail (`EXPORT` + `IMPORT` descriptors/ILTs/
    Hint-Name/DLL strings; `host_boot.c` & `GetProcAddress` use `isaac_imports[]`,
    never the PE directories).
  - Strip unread x86 machine code from `.text` (compiled to Wasm in `boot.wasm`)
    while dynamically carving out 100% of runtime-read `.text` bytes directly
    from the PE `.reloc` table + `host_lua.c`:
      1. 4-byte switch jump tables (runs of >=2 consecutive 4-byte .text->.text relocs)
      2. 1-byte switch index tables (movzx/mov r8 [reg + disp32] in .text)
      3. MSVC __ehhandler$* thunks (read by host_shims_eh.c:isaac_eh_funcinfo)
      4. .reloc-referenced adjustor/jmp thunks (host_trap.c:isaac_decode_thunk)
      5. host_lua.c .text pattern readers (gc_template_key, gc_trivial_dtor,
         and every lb_pe_match() call parsed directly from host_lua.c)
      6. selftest.c _set_app_type call-site decode probe (0x00aefa02..0x00aefa07)

Run:  python scripts/recomp/host/memimage.py
"""

import bisect
import gzip
import json
import re
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from pe import PE, OUT_DIR, REPO_ROOT, hexva  # noqa: E402

# Default threshold for segment(): a zero run shorter than this costs more in
# index bytes than it saves on dense data. Kept at 256 for API/test stability.
ZERO_RUN_THRESHOLD = 256
# Packing threshold used in main() for the sparse stripped image: elides 64..255 B
# zero gaps between adjacent carved-out .text islands.
PACK_ZERO_RUN_THRESHOLD = 64

# .reloc is 379,392 bytes unused at preferred base; .rsrc is 15,360 bytes with
# zero references in lifted code or host shims (LoadIcon/LoadImage/LoadCursor
# are stubs).
DROP_SECTIONS = {".reloc", ".rsrc"}

HOST_LUA_C = REPO_ROOT / "scripts" / "recomp" / "host" / "src" / "host_lua.c"

# selftest.c:3830 checks isaac_call_site_from_return(0x00aefa07u) == 0x00aefa02u
# (the 5-byte `call _set_app_type` instruction in CRT startup).
SELFTEST_TEXT_RANGES = ((0x00AEFA02, 0x00AEFA07),)


def merge_ranges(ranges):
    """Merge overlapping or adjacent [start, end) VA intervals."""
    clean = [(a, b) for a, b in ranges if b > a]
    if not clean:
        return []
    clean.sort()
    out = [list(clean[0])]
    for a, b in clean[1:]:
        if a <= out[-1][1]:
            if b > out[-1][1]:
                out[-1][1] = b
        else:
            out.append([a, b])
    return [(a, b) for a, b in out]


def _rd32(pe, va):
    b = pe.read_at_rva(va - pe.image_base, 4)
    return struct.unpack("<I", b)[0] if b is not None and len(b) == 4 else None


def _iter_highlow_relocs(pe):
    """Yield (site_va, target_va) for every IMAGE_REL_BASED_HIGHLOW entry."""
    reloc_rva, reloc_sz = pe.dirs.get("BASERELOC", (0, 0))
    if not reloc_rva or not reloc_sz:
        return
    off = pe.rva_to_off(reloc_rva)
    if off is None:
        return
    d = pe.data
    base = pe.image_base
    p = off
    end = min(len(d), off + reloc_sz)
    while p + 8 <= end:
        page_rva, blk_sz = struct.unpack_from("<II", d, p)
        if blk_sz < 8 or p + blk_sz > end:
            break
        n_ent = (blk_sz - 8) // 2
        for i in range(n_ent):
            ent = struct.unpack_from("<H", d, p + 8 + i * 2)[0]
            if (ent >> 12) == 3:  # IMAGE_REL_BASED_HIGHLOW
                site_va = base + page_rva + (ent & 0xFFF)
                tgt_va = _rd32(pe, site_va)
                if tgt_va is not None:
                    yield site_va, tgt_va
        p += blk_sz


def find_rdata_strip_ranges(pe):
    """Return merged [va_start, va_end) spans in .rdata holding dead PE loader
    metadata (EXPORT table + IMPORT descriptors/ILTs/Hint-Name/DLL strings).

    Never overlaps the IAT, TLS, or LOAD_CONFIG directories.
    """
    rdata = next((s for s in pe.sections if s.name == ".rdata"), None)
    if rdata is None:
        return []
    base = pe.image_base
    rlo = base + rdata.rva
    rhi = rlo + rdata.raw_size
    d = pe.data
    spans = []

    # 1. PE EXPORT directory (3,226 unused libepoxy exports in isaac-ng)
    exp_rva, exp_sz = pe.dirs.get("EXPORT", (0, 0))
    if exp_rva and exp_sz:
        a, b = base + exp_rva, base + exp_rva + exp_sz
        if rlo <= a < b <= rhi:
            spans.append((a, b))

    # 2. PE IMPORT directory: descriptors + DLL names + ILT + Hint/Name strings.
    # The IAT itself (pe.dirs["IAT"]) is deliberately NOT included.
    imp_rva, imp_sz = pe.dirs.get("IMPORT", (0, 0))
    if imp_rva and imp_sz:
        imp_va = base + imp_rva
        if rlo <= imp_va < imp_va + imp_sz <= rhi:
            spans.append((imp_va, imp_va + imp_sz))
        idx = 0
        while True:
            desc_off = pe.rva_to_off(imp_rva + idx * 20)
            if desc_off is None or desc_off + 20 > len(d):
                break
            ilt_rva, _ts, _fwd, name_rva, iat_rva = struct.unpack_from("<IIIII", d, desc_off)
            if ilt_rva == 0 and name_rva == 0 and iat_rva == 0:
                break
            if name_rva:
                no = pe.rva_to_off(name_rva)
                if no is not None:
                    nend = d.index(b"\0", no) + 1
                    a, b = base + name_rva, base + name_rva + (nend - no)
                    if rlo <= a < b <= rhi:
                        spans.append((a, b))
            if ilt_rva:
                k = 0
                while True:
                    entry = _rd32(pe, base + ilt_rva + k * 4)
                    if entry is None:
                        break
                    if entry == 0:
                        k += 1
                        break
                    if not (entry & 0x80000000):
                        ho = pe.rva_to_off(entry)
                        if ho is not None:
                            hend = d.index(b"\0", ho + 2) + 1
                            a, b = base + entry, base + entry + (hend - ho)
                            if rlo <= a < b <= rhi:
                                spans.append((a, b))
                    k += 1
                a, b = base + ilt_rva, base + ilt_rva + k * 4
                if rlo <= a < b <= rhi:
                    spans.append((a, b))
            idx += 1

    merged = merge_ranges(spans)

    # Safety invariant: never overlap IAT, TLS, or LOAD_CONFIG directories.
    for protected in ("IAT", "TLS", "LOAD_CONFIG"):
        prva, psz = pe.dirs.get(protected, (0, 0))
        if prva and psz:
            pa, pb = base + prva, base + prva + psz
            for a, b in merged:
                if a < pb and pa < b:
                    raise ValueError(
                        ".rdata strip span %s..%s overlaps %s (%s..%s)"
                        % (hexva(a), hexva(b), protected, hexva(pa), hexva(pb))
                    )
    return merged


def find_host_lua_text_ranges(pe, host_lua_path=HOST_LUA_C):
    """Derive all .text byte ranges read by host_lua.c at runtime:
      1. isaac_lua_gc_template_key (31 B at every luabridge __gc template fn)
      2. isaac_lua_gc_trivial_dtor (39 B at every trivial deleting destructor)
      3. lb_pe_match(va, off, pat, sizeof pat) parsed straight from host_lua.c
    """
    text = next(s for s in pe.sections if s.name == ".text")
    base = pe.image_base
    tlo = base + text.rva
    tb = pe.data[text.raw_offset:text.raw_offset + text.raw_size]

    # 1. isaac_lua_gc_template_key (host_lua.c:1291, 31 bytes)
    head1 = bytes((0x55, 0x8B, 0xEC, 0x8B, 0x4D, 0x08, 0x68))
    tail1 = bytes((0x83, 0xC4, 0x04, 0x8B, 0xC8, 0x8B, 0x10,
                   0x6A, 0x00, 0xFF, 0x12, 0x33, 0xC0, 0x5D, 0xC3))
    gc_tpl = []
    i = 0
    while True:
        i = tb.find(head1, i)
        if i < 0 or i + 31 > len(tb):
            break
        if tb[i + 11] == 0xE8 and tb[i + 16:i + 31] == tail1:
            rel = struct.unpack_from("<i", tb, i + 12)[0]
            if ((tlo + i + 16 + rel) & 0xFFFFFFFF) == 0x0085C3E0:
                gc_tpl.append((tlo + i, tlo + i + 31))
        i += 1

    # 2. isaac_lua_gc_trivial_dtor (host_lua.c:1303, 39 bytes)
    head2 = bytes((0x55, 0x8B, 0xEC, 0xF6, 0x45, 0x08, 0x01, 0x56, 0x8B, 0xF1, 0xC7, 0x06))
    tail2 = bytes((0x83, 0xC4, 0x08, 0x8B, 0xC6, 0x5E, 0x5D, 0xC2, 0x04, 0x00))
    gc_dtor = []
    i = 0
    while True:
        i = tb.find(head2, i)
        if i < 0 or i + 39 > len(tb):
            break
        if tb[i + 16] == 0x74:
            at = 20 if tb[i + 18] == 0x6A else (23 if tb[i + 18] == 0x68 else 0)
            if (at and tb[i + 17] == at - 18 + 9 and tb[i + at] == 0x56
                    and tb[i + at + 1] == 0xE8 and tb[i + at + 6:i + at + 16] == tail2):
                rel = struct.unpack_from("<i", tb, i + at + 2)[0]
                if ((tlo + i + at + 6 + rel) & 0xFFFFFFFF) == 0x00AEF15C:
                    gc_dtor.append((tlo + i, tlo + i + 39))
        i += 1

    # 3. lb_pe_match() fingerprint checks parsed directly from host_lua.c
    hl_text = Path(host_lua_path).read_text(encoding="utf-8")
    pats = {}
    for m in re.finditer(r"static\s+const\s+uint8_t\s+(\w+)\s*\[\s*\]\s*=\s*\{([^}]+)\}", hl_text):
        pats[m.group(1)] = bytes(int(x, 0) for x in re.findall(r"0x[0-9a-fA-F]+|\d+", m.group(2)))

    pe_matches = []
    cur_case = None
    for line in hl_text.splitlines():
        mc = re.search(r"\bcase\s+(0x[0-9a-fA-F]+)u?\s*:", line)
        if mc:
            cur_case = int(mc.group(1), 16)
        elif "default:" in line:
            cur_case = None
        for m in re.finditer(
            r"lb_pe_match\(\s*([^,]+?)\s*,\s*(0x[0-9a-fA-F]+|\d+)u?\s*,\s*(\w+)\s*,\s*sizeof\s+(\w+)\s*\)",
            line,
        ):
            arg0, off_s, pat_name, sz_name = m.groups()
            if pat_name != sz_name or pat_name not in pats:
                raise ValueError("unrecognised lb_pe_match pattern in host_lua.c: %s" % line.strip())
            va = cur_case if arg0 == "va" else int(arg0.rstrip("uU"), 0)
            if va is None:
                raise ValueError("lb_pe_match(va, ...) outside case block: %s" % line.strip())
            off = int(off_s, 0)
            pat = pats[pat_name]
            got = pe.read_at_rva((va + off) - base, len(pat))
            if got != pat:
                raise ValueError(
                    "host_lua.c lb_pe_match(%s + %#x, %s) does not match PE bytes"
                    % (hexva(va), off, pat_name)
                )
            pe_matches.append((va + off, va + off + len(pat)))

    # Guard against any new lb_pe_match() syntax silently escaping the regex.
    total_calls = len(re.findall(r"\blb_pe_match\(", hl_text)) - 1
    if len(pe_matches) != total_calls:
        raise ValueError(
            "host_lua.c has %d lb_pe_match calls, but parser matched %d"
            % (total_calls, len(pe_matches))
        )

    return {
        "gc_template_key": merge_ranges(gc_tpl),
        "gc_trivial_dtor": merge_ranges(gc_dtor),
        "lb_pe_match": merge_ranges(pe_matches),
    }


def find_text_keep_ranges(pe, host_lua_path=HOST_LUA_C):
    """Derive every [va_start, va_end) span inside .text that can be read at
    runtime by lifted code, host C++ EH, host thunk decoding, or host_lua.c.

    Returns (merged_spans, groups_dict).
    """
    text = next(s for s in pe.sections if s.name == ".text")
    rdata = next(s for s in pe.sections if s.name == ".rdata")
    base = pe.image_base
    tlo = base + text.rva
    thi = tlo + text.raw_size
    rlo = base + rdata.rva
    rhi = rlo + rdata.raw_size
    tb = pe.data[text.raw_offset:text.raw_offset + text.raw_size]

    # Collect all .text->.text relocs and all reloc targets in .text
    text_to_text = {}
    all_text_targets = set()
    for site_va, tgt_va in _iter_highlow_relocs(pe):
        if tlo <= tgt_va < thi:
            all_text_targets.add(tgt_va)
            if tlo <= site_va < thi:
                text_to_text[site_va] = tgt_va

    # 1. 4-byte switch jump tables: runs of >=2 consecutive 4-byte-spaced
    # .text->.text reloc sites (no x86 instruction with a 4-byte disp/imm32 is
    # shorter than 5 bytes, so 4-byte spacing uniquely identifies pointer tables).
    sorted_sites = sorted(text_to_text)
    jtabs = []
    jtab_slots = set()
    i = 0
    while i < len(sorted_sites):
        j = i
        while j + 1 < len(sorted_sites) and sorted_sites[j + 1] == sorted_sites[j] + 4:
            j += 1
        if j > i:
            a, b = sorted_sites[i], sorted_sites[j] + 4
            jtabs.append((a, b))
            for slot in range(a, b, 4):
                jtab_slots.add(slot)
        i = j + 1

    # 2. 1-byte switch index tables (movzx/mov r8 [reg + disp32] in .text).
    idx_starts = set()
    for site_va, tgt_va in text_to_text.items():
        if site_va in jtab_slots or tgt_va in jtab_slots:
            continue
        so = site_va - tlo
        pre = tb[max(0, so - 4):so]
        if (
            (len(pre) >= 3 and pre[-3] == 0x0F and pre[-2] == 0xB6)
            or (len(pre) >= 4 and pre[-4] == 0x0F and pre[-3] == 0xB6)
            or (len(pre) >= 2 and pre[-2] in (0x8A, 0x8B))
            or (len(pre) >= 3 and pre[-3] == 0xFF and pre[-2] == 0x24)
        ):
            idx_starts.add(tgt_va)

    # Pure-PE conservative end boundaries for byte-index tables:
    # next 16B-aligned entry preceded by 0xCC, call rel32 target, reloc target,
    # jtab start, or other index table start.
    call_targets = set()
    k = 0
    while True:
        k = tb.find(b"\xE8", k)
        if k < 0 or k + 5 > len(tb):
            break
        rel = struct.unpack_from("<i", tb, k + 1)[0]
        dst = (tlo + k + 5 + rel) & 0xFFFFFFFF
        if tlo <= dst < thi and (dst & 0xF) == 0:
            prev = tb[dst - tlo - 1] if dst > tlo else 0xCC
            if prev in (0xCC, 0xC3, 0x90):
                call_targets.add(dst)
        k += 1
    cc16 = (tlo + o for o in range(16, len(tb), 16) if tb[o - 1] == 0xCC)
    bounds = sorted(all_text_targets | {a for a, _ in jtabs} | idx_starts | call_targets | set(cc16) | {thi})

    idxtabs = []
    for tgt in sorted(idx_starts):
        nb = bounds[bisect.bisect_right(bounds, tgt)]
        to, eo = tgt - tlo, nb - tlo
        while eo > to and tb[eo - 1] in (0xCC, 0x90):
            eo -= 1
        if eo > to:
            idxtabs.append((tgt, tlo + eo))

    # 3. MSVC __ehhandler$* thunks read by host_shims_eh.c:isaac_eh_funcinfo()
    # (scans first 64 bytes of handler for `B8 <FuncInfo>; E9/FF 25` with FuncInfo
    # magic 0x19930520..0x19930522). EH handlers are installed from .text code
    # (`push handler` / `mov [ebp-8], handler`); rejecting `CC CC` before `B8`
    # avoids cross-function false matches from preceding unwind stubs.
    eh_spans = []
    code_targets = sorted(set(text_to_text.values()))
    for tgt in code_targets:
        o = tgt - tlo
        if o + 75 > len(tb):
            continue
        for d in range(64):
            if tb[o + d] == 0xB8:
                op = tb[o + d + 5]
                if op == 0xE9 or (op == 0xFF and tb[o + d + 6] == 0x25):
                    fi = struct.unpack_from("<I", tb, o + d + 1)[0]
                    if rlo <= fi < rhi - 20:
                        m = _rd32(pe, fi)
                        if m is not None and 0x19930520 <= m <= 0x19930522:
                            if b"\xCC\xCC" not in tb[o:o + d]:
                                eh_spans.append((tgt, tgt + d + (11 if op == 0xFF else 10)))
                            break
    idx = 0
    while True:
        idx = tb.find(b"\xB8", idx)
        if idx < 0 or idx + 7 > len(tb):
            break
        op = tb[idx + 5]
        if op == 0xE9 or (op == 0xFF and tb[idx + 6] == 0x25):
            fi = struct.unpack_from("<I", tb, idx + 1)[0]
            if rlo <= fi < rhi - 20:
                m = _rd32(pe, fi)
                if m is not None and 0x19930520 <= m <= 0x19930522:
                    eh_spans.append((tlo + idx, tlo + idx + (11 if op == 0xFF else 10)))
        idx += 1

    # 4. .reloc-referenced adjustor / jump thunks decoded by host_trap.c:isaac_decode_thunk()
    thunks = []
    for tgt in sorted(all_text_targets):
        o = tgt - tlo
        if o + 11 > len(tb):
            continue
        if tb[o] == 0x83 and tb[o + 1] == 0xC1 and tb[o + 3] == 0xE9:
            thunks.append((tgt, tgt + 8))
        elif tb[o] == 0x81 and tb[o + 1] == 0xC1 and tb[o + 6] == 0xE9:
            thunks.append((tgt, tgt + 11))
        elif tb[o] == 0xE9:
            thunks.append((tgt, tgt + 5))

    # 5. host_lua.c runtime .text pattern readers
    lua_groups = find_host_lua_text_ranges(pe, host_lua_path)

    # 6. selftest.c call-site probe
    st_spans = [(a, b) for a, b in SELFTEST_TEXT_RANGES if tlo <= a < b <= thi]

    groups = {
        "jtab": merge_ranges(jtabs),
        "idxtab": merge_ranges(idxtabs),
        "eh_thunks": merge_ranges(eh_spans),
        "adjustor_thunks": merge_ranges(thunks),
        "lua_gc_template_key": lua_groups["gc_template_key"],
        "lua_gc_trivial_dtor": lua_groups["gc_trivial_dtor"],
        "lua_lb_pe_match": lua_groups["lb_pe_match"],
        "selftest": merge_ranges(st_spans),
    }
    all_spans = []
    for sp in groups.values():
        all_spans.extend(sp)
    return merge_ranges(all_spans), groups


def try_brotli(data, quality=11):
    try:
        import brotli  # type: ignore
        return brotli.compress(data, quality=quality)
    except ImportError:
        pass
    # Fall back to node, which has brotli in core.
    import subprocess
    import tempfile
    with tempfile.TemporaryDirectory() as td:
        src = Path(td) / "in.bin"
        dst = Path(td) / "out.br"
        src.write_bytes(data)
        js = (
            "const fs=require('fs'),z=require('zlib');"
            "const b=fs.readFileSync(process.argv[1]);"
            "fs.writeFileSync(process.argv[2], z.brotliCompressSync(b,{params:{"
            "[z.constants.BROTLI_PARAM_QUALITY]:11,"
            "[z.constants.BROTLI_PARAM_SIZE_HINT]:b.length}}));"
        )
        r = subprocess.run(["node", "-e", js, str(src), str(dst)],
                           capture_output=True, text=True)
        if r.returncode != 0:
            return None
        return dst.read_bytes()


def build_image(pe, drop=DROP_SECTIONS, strip_text=True, strip_rdata_loader=True,
                host_lua_path=HOST_LUA_C):
    """Materialise the loader's view of the image into one bytearray.

    Mirrors what the Windows loader does: zero the whole reservation, then copy
    each section's required bytes to its RVA. Bytes beyond a section's raw size
    (the BSS-like tail) and stripped/dropped spans stay zero.
    """
    size = pe.size_of_image
    base = pe.image_base
    img = bytearray(size)
    placed = []

    # PE headers. __scrt_is_managed_app() dereferences __ImageBase and reads the
    # COM descriptor directory out of the optional header, so the headers are
    # load-bearing, not decoration.
    hdr = min(pe.size_of_headers, len(pe.data))
    img[0:hdr] = pe.data[0:hdr]
    placed.append({"name": "(headers)", "rva": 0, "bytes": hdr, "zeroTail": 0})

    text_keep = None
    rdata_strip = None
    if strip_text:
        text_keep, _ = find_text_keep_ranges(pe, host_lua_path)
    if strip_rdata_loader:
        rdata_strip = find_rdata_strip_ranges(pe)

    for s in pe.sections:
        if s.name in drop:
            placed.append({"name": s.name, "rva": s.rva, "bytes": 0,
                           "zeroTail": s.virtual_span, "dropped": True})
            continue
        n = min(s.raw_size, s.virtual_span)
        if s.name == ".text" and text_keep is not None:
            copied = 0
            slo, shi = base + s.rva, base + s.rva + n
            for a, b in text_keep:
                ca, cb = max(a, slo), min(b, shi)
                if cb > ca:
                    off = s.raw_offset + (ca - slo)
                    img[ca - base:cb - base] = pe.data[off:off + (cb - ca)]
                    copied += cb - ca
            placed.append({"name": s.name, "rva": s.rva, "bytes": copied,
                           "zeroTail": s.virtual_span - copied,
                           "dropped": False, "stripped": True,
                           "keptSpans": len(text_keep)})
            continue
        if n:
            img[s.rva:s.rva + n] = pe.data[s.raw_offset:s.raw_offset + n]
        zeroed = 0
        if s.name == ".rdata" and rdata_strip:
            slo, shi = base + s.rva, base + s.rva + n
            for a, b in rdata_strip:
                ca, cb = max(a, slo), min(b, shi)
                if cb > ca:
                    img[ca - base:cb - base] = b"\0" * (cb - ca)
                    zeroed += cb - ca
        row = {"name": s.name, "rva": s.rva, "bytes": n - zeroed,
               "zeroTail": s.virtual_span - (n - zeroed), "dropped": False}
        if zeroed:
            row["loaderStrippedBytes"] = zeroed
        placed.append(row)
    return img, placed


def segment(img, threshold=ZERO_RUN_THRESHOLD):
    """Split into non-zero segments, eliding zero runs >= threshold."""
    segs = []
    i, n = 0, len(img)
    while i < n:
        while i < n and img[i] == 0:
            i += 1
        if i >= n:
            break
        start = i
        run0 = 0
        j = i
        while j < n:
            if img[j] == 0:
                run0 += 1
                if run0 >= threshold:
                    break
            else:
                run0 = 0
            j += 1
        end = j - run0 + 1 if run0 >= threshold else j
        segs.append((start, bytes(img[start:end])))
        i = j
    return segs


def pack_segments(segs, image_base):
    """Simple self-describing container:
         magic 'ISMG' u32 | version u32 | count u32 | imageBase u32
         then count * (vaddr u32, len u32) then the payloads back to back.
    """
    head = bytearray()
    head += b"ISMG"
    head += struct.pack("<III", 1, len(segs), image_base)
    for rva, blob in segs:
        head += struct.pack("<II", image_base + rva, len(blob))
    body = b"".join(blob for _, blob in segs)
    return bytes(head) + body


# --- wasm passive-data module ------------------------------------------------
def uleb(n):
    out = bytearray()
    while True:
        b = n & 0x7F
        n >>= 7
        if n:
            out.append(b | 0x80)
        else:
            out.append(b)
            return bytes(out)


def sleb(n):
    out = bytearray()
    while True:
        b = n & 0x7F
        n >>= 7
        done = (n == 0 and not (b & 0x40)) or (n == -1 and (b & 0x40))
        out.append(b | (0 if done else 0x80))
        if done:
            return bytes(out)


def build_data_wasm(segs, image_base, mem_pages):
    """Emit a wasm module whose only job is to carry the image as ACTIVE data
    segments against an imported memory. Instantiating it against the runtime's
    memory places every byte at its guest VA with no JS-side copy loop.
    """
    def section(sid, payload):
        return bytes([sid]) + uleb(len(payload)) + payload

    # type: () -> ()
    types = uleb(1) + b"\x60" + uleb(0) + uleb(0)
    # import: (memory "env" "memory" min=mem_pages)
    imp = bytearray()
    imp += uleb(1)
    imp += uleb(3) + b"env" + uleb(6) + b"memory" + b"\x02" + b"\x00" + uleb(mem_pages)
    # data section: active, memidx 0, offset i32.const VA
    data = bytearray()
    data += uleb(len(segs))
    for rva, blob in segs:
        data += uleb(0)                                   # active, memory 0
        data += b"\x41" + sleb(image_base + rva) + b"\x0b"  # i32.const VA; end
        data += uleb(len(blob)) + blob
    mod = bytearray(b"\x00asm\x01\x00\x00\x00")
    mod += section(1, types)
    mod += section(2, bytes(imp))
    mod += section(11, bytes(data))
    return bytes(mod)


def fmt(n):
    return "{:,}".format(n)


def main():
    pe = PE()
    OUT_DIR.mkdir(parents=True, exist_ok=True)

    text_keep, text_groups = find_text_keep_ranges(pe)
    rdata_strip = find_rdata_strip_ranges(pe)

    img, placed = build_image(pe)
    full, placed_full = build_image(pe, drop=set(), strip_text=False, strip_rdata_loader=False)

    # Trim the trailing zeros of the flat form -- shipping them is pure waste.
    end = len(img)
    while end > 0 and img[end - 1] == 0:
        end -= 1
    flat = bytes(img[:end])

    segs = segment(img, threshold=PACK_ZERO_RUN_THRESHOLD)
    packed = pack_segments(segs, pe.image_base)
    mem_pages = (pe.image_base + pe.size_of_image + 0xFFFF) // 0x10000
    dwasm = build_data_wasm(segs, pe.image_base, mem_pages)

    variants = {}
    for name, blob in (("flat", flat), ("segmented", packed), ("data-wasm", dwasm),
                       ("flat-with-reloc", bytes(full))):
        gz = gzip.compress(blob, 9)
        br = try_brotli(blob)
        variants[name] = {
            "raw": len(blob),
            "gzip": len(gz),
            "brotli": len(br) if br else None,
            "gzipRatio": round(len(gz) / len(blob), 4),
            "brotliRatio": round(len(br) / len(blob), 4) if br else None,
        }
        if name == "flat":
            (OUT_DIR / "isaac.mem").write_bytes(blob)
            if br:
                (OUT_DIR / "isaac.mem.br").write_bytes(br)
        elif name == "segmented":
            (OUT_DIR / "isaac.segs.bin").write_bytes(blob)
            if br:
                (OUT_DIR / "isaac.segs.bin.br").write_bytes(br)
        elif name == "data-wasm":
            (OUT_DIR / "isaac.data.wasm").write_bytes(blob)
            if br:
                (OUT_DIR / "isaac.data.wasm.br").write_bytes(br)

    nonzero = sum(1 for b in img if b)
    seg_bytes = sum(len(b) for _, b in segs)

    meta = {
        "addressingModel": "identity: guest VA == wasm linear memory offset",
        "imageBase": pe.image_base,
        "imageBaseHex": hexva(pe.image_base),
        "sizeOfImage": pe.size_of_image,
        "imageSpanVa": [hexva(pe.image_base),
                        hexva(pe.image_base + pe.size_of_image)],
        "minimumWasmMemoryPages": mem_pages,
        "minimumWasmMemoryBytes": mem_pages * 65536,
        "droppedSections": sorted(DROP_SECTIONS),
        "zeroRunThreshold": PACK_ZERO_RUN_THRESHOLD,
        "textStripped": True,
        "textKeepSummary": {
            "totalSpans": len(text_keep),
            "totalBytes": sum(b - a for a, b in text_keep),
            "groups": {
                k: {"spans": len(v), "bytes": sum(b - a for a, b in v)}
                for k, v in text_groups.items()
            },
        },
        "rdataLoaderStripped": {
            "spans": len(rdata_strip),
            "bytes": sum(b - a for a, b in rdata_strip),
            "ranges": [[hexva(a), hexva(b)] for a, b in rdata_strip],
        },
        "materialisedBytesNonZero": nonzero,
        "flatTrimmedLength": len(flat),
        "segmentCount": len(segs),
        "segmentPayloadBytes": seg_bytes,
        "placement": placed,
        "placementWithReloc": placed_full,
        "variants": variants,
        "segments": [{"va": hexva(pe.image_base + rva), "len": len(b)}
                     for rva, b in segs],
    }
    (OUT_DIR / "memimage.json").write_text(json.dumps(meta, indent=1), encoding="utf-8")

    print("addressing      : identity (guest VA == linear-memory offset)")
    print("image span      : %s .. %s  (SizeOfImage %s)" % (
        hexva(pe.image_base), hexva(pe.image_base + pe.size_of_image),
        fmt(pe.size_of_image)))
    print("wasm memory min : %d pages = %s bytes" % (mem_pages, fmt(mem_pages * 65536)))
    print()
    print("placement:")
    for p in placed:
        tag = "  <-- DROPPED" if p.get("dropped") else (
            "  <-- STRIPPED (%d kept spans)" % p["keptSpans"] if p.get("stripped") else (
                "  <-- loader tail zeroed (-%s B)" % fmt(p["loaderStrippedBytes"])
                if p.get("loaderStrippedBytes") else ""
            )
        )
        print("  %-10s rva 0x%06x  copied %10s  zero-tail %9s%s" % (
            p["name"], p["rva"], fmt(p["bytes"]), fmt(p["zeroTail"]), tag))
    print()
    print(".text kept groups (%d merged spans, %s B):" % (
        len(text_keep), fmt(sum(b - a for a, b in text_keep))))
    for k, v in text_groups.items():
        print("  %-22s %5d spans  %8s B" % (k, len(v), fmt(sum(b - a for a, b in v))))
    print()
    print("non-zero bytes in materialised image: %s" % fmt(nonzero))
    print("segments (zero runs >= %d elided): %d, payload %s" % (
        PACK_ZERO_RUN_THRESHOLD, len(segs), fmt(seg_bytes)))
    print()
    print("%-18s %12s %12s %12s" % ("variant", "raw", "gzip", "brotli"))
    for k, v in variants.items():
        print("  %-16s %12s %12s %12s   (br %.1f%% of raw)" % (
            k, fmt(v["raw"]), fmt(v["gzip"]),
            fmt(v["brotli"]) if v["brotli"] else "n/a",
            100.0 * v["brotliRatio"] if v["brotliRatio"] else 0))
    print()
    print("wrote %s" % (OUT_DIR / "isaac.mem"))
    print("wrote %s" % (OUT_DIR / "isaac.segs.bin"))
    print("wrote %s" % (OUT_DIR / "isaac.data.wasm"))
    print("wrote %s" % (OUT_DIR / "memimage.json"))


if __name__ == "__main__":
    main()
