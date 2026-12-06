#!/usr/bin/env python3
"""Lossless PNG optimizer for KAGE packed archives and mod packs (Release 34).

Designed to work with zero external binaries (uses Pillow + NumPy + zlib + optional
zopfli) while strictly enforcing Isaac's KAGE libpng loader invariants:

  - Ancillary chunk stripping: drops non-rendering metadata (`iCCP`, `iTXt`,
    `tEXt`, `zTXt`, `cHRM`, `pHYs`, `gAMA`, `sRGB`, `tIME`, `bKGD`, etc.) while
    preserving critical rendering chunks (`IHDR`, `PLTE`, `IDAT`, `IEND`, `tRNS`).
    Isaac's GL texture loader performs zero ICC color management and uploads raw
    RGBA8 bytes directly.
  - Transparent-pixel RGB zeroing (`optimize_alpha=True`): zeroes RGB channels
    wherever `alpha == 0`. Isaac's premultiply fastpath (`isaac_fast_premultiply`,
    `0x00a663c0`) unconditionally clears RGB where `alpha == 0`, so the resulting
    GPU RGBA8 texture is 100% bit-exact identical.
  - Vectorized 6-filter search (`None`, `Sub`, `Up`, `Average`, `Paeth`, and
    per-row `MinSum` adaptive) + `zlib` level 9 + optional `zopfli` on compact
    scanline buffers, always taking `min(orig, strip_only, recompressed_idat,
    refiltered)`.
  - Strict verification (`verify_png_rgba`): re-decodes every modified PNG and
    proves exact dimensions, loader invariants, and bit-exact (premultiplied)
    RGBA parity before accepting it.

Public API for `optimize.py` and `modpack.py`:
  - `optimize_png_bytes(data, ...)` -> `(out_bytes, status)`
  - `optimize_png_many(items, jobs=0, ...)` -> `{key: (out_bytes, status)}`
  - `verify_png_rgba(orig, new, ...)` -> `"ok"` or error string
  - `strip_ancillary_chunks(data)` -> `bytes`
"""
from __future__ import annotations

import argparse
import io
import os
import struct
import sys
import zlib
from concurrent.futures import ProcessPoolExecutor
from typing import Any

PNG_MAGIC = b"\x89PNG\r\n\x1a\n"
CRITICAL_CHUNKS = frozenset((b"IHDR", b"PLTE", b"IDAT", b"IEND", b"tRNS"))
IEND_CHUNK = b"\x00\x00\x00\x00IEND\xaeB`\x82"

try:
    import zopfli.zlib as _zopfli_zlib  # type: ignore
except ImportError:  # pragma: no cover - optional dependency
    _zopfli_zlib = None


def is_png(data: bytes) -> bool:
    return len(data) >= 33 and data[:8] == PNG_MAGIC


def _parse_chunks(data: bytes) -> list[tuple[bytes, bytes, bytes]] | None:
    """Return [(tag, body, full_chunk_bytes), ...] or None if framing is invalid."""
    if not is_png(data):
        return None
    chunks: list[tuple[bytes, bytes, bytes]] = []
    pos = 8
    n = len(data)
    saw_iend = False
    while pos + 12 <= n:
        clen = struct.unpack_from(">I", data, pos)[0]
        end = pos + 12 + clen
        if end > n:
            return None
        tag = data[pos + 4 : pos + 8]
        body = data[pos + 8 : pos + 8 + clen]
        chunks.append((tag, body, data[pos:end]))
        pos = end
        if tag == b"IEND":
            saw_iend = True
            break
    if not saw_iend or not chunks or chunks[0][0] != b"IHDR" or len(chunks[0][1]) != 13:
        return None
    return chunks


def _make_chunk(tag: bytes, body: bytes) -> bytes:
    crc = zlib.crc32(tag)
    crc = zlib.crc32(body, crc) & 0xFFFFFFFF
    return struct.pack(">I", len(body)) + tag + body + struct.pack(">I", crc)


def strip_ancillary_chunks(data: bytes) -> bytes:
    """Drop all non-critical PNG chunks (`iCCP`, `iTXt`, `tEXt`, `cHRM`, `pHYs`, `gAMA`, etc.)."""
    chunks = _parse_chunks(data)
    if not chunks:
        return data
    out = bytearray(PNG_MAGIC)
    changed = False
    for tag, _body, raw in chunks:
        if tag in CRITICAL_CHUNKS:
            out += raw
        else:
            changed = True
    if not changed and len(out) == len(data):
        return data
    return bytes(out)


def _rebuild_with_idat(
    chunks: list[tuple[bytes, bytes, bytes]],
    idat_payload: bytes,
    strip_ancillary: bool,
) -> bytes:
    out = bytearray(PNG_MAGIC)
    inserted_idat = False
    for tag, _body, raw in chunks:
        if strip_ancillary and tag not in CRITICAL_CHUNKS:
            continue
        if tag == b"IDAT":
            if not inserted_idat:
                out += _make_chunk(b"IDAT", idat_payload)
                inserted_idat = True
            continue
        if tag == b"IEND":
            if not inserted_idat:
                out += _make_chunk(b"IDAT", idat_payload)
                inserted_idat = True
            out += IEND_CHUNK
            continue
        out += raw
    return bytes(out)


def _filter_candidates(raw_2d, bpp: int) -> list[bytes]:
    """Generate PNG scanlines for filters 0..4 + per-row MinSum adaptive using NumPy."""
    import numpy as np

    h, w = raw_2d.shape
    a = np.zeros_like(raw_2d)
    if bpp < w:
        a[:, bpp:] = raw_2d[:, :-bpp]
    b = np.zeros_like(raw_2d)
    if h > 1:
        b[1:, :] = raw_2d[:-1, :]
    c = np.zeros_like(raw_2d)
    if h > 1 and bpp < w:
        c[1:, bpp:] = raw_2d[:-1, :-bpp]

    ri = raw_2d.astype(np.int16)
    ai = a.astype(np.int16)
    bi = b.astype(np.int16)
    ci = c.astype(np.int16)

    f0 = raw_2d
    f1 = (ri - ai).astype(np.uint8)
    f2 = (ri - bi).astype(np.uint8)
    f3 = (ri - ((ai + bi) >> 1)).astype(np.uint8)

    # Paeth predictor (RFC 2083 section 6.6)
    p = ai + bi - ci
    pa = np.abs(p - ai)
    pb = np.abs(p - bi)
    pc = np.abs(p - ci)
    pr = np.where((pa <= pb) & (pa <= pc), ai, np.where(pb <= pc, bi, ci))
    f4 = (ri - pr).astype(np.uint8)

    cands = (f0, f1, f2, f3, f4)
    packed: list[bytes] = []
    for fid, arr in enumerate(cands):
        buf = np.empty((h, w + 1), dtype=np.uint8)
        buf[:, 0] = fid
        buf[:, 1:] = arr
        packed.append(buf.tobytes())

    # Per-row MinSum heuristic (signed abs sum of filtered residuals)
    scores = np.stack(
        [np.abs(arr.view(np.int8).astype(np.int16)).sum(axis=1) for arr in cands],
        axis=0,
    )
    best_f = np.argmin(scores, axis=0)
    abuf = np.empty((h, w + 1), dtype=np.uint8)
    abuf[:, 0] = best_f
    for fid in range(5):
        m = best_f == fid
        if m.any():
            abuf[m, 1:] = cands[fid][m]
    packed.append(abuf.tobytes())
    return packed


def _compress_scanlines(
    scan: bytes,
    use_zopfli: bool,
    zopfli_iters: int,
    zopfli_max_bytes: int,
) -> bytes:
    best = zlib.compress(scan, 9)
    if use_zopfli and _zopfli_zlib is not None and len(scan) <= zopfli_max_bytes:
        zdat = _zopfli_zlib.compress(scan, numiterations=zopfli_iters)
        if len(zdat) < len(best):
            best = zdat
    return best


def verify_png_rgba(
    orig: bytes,
    new: bytes,
    *,
    optimize_alpha: bool = False,
    kage_strict: bool = False,
    allow_color_change: bool = False,
    check_gamma: bool = False,
) -> str:
    """Verify `new` decodes identically to `orig` under the chosen strictness rules."""
    import numpy as np
    from PIL import Image

    if not is_png(new):
        return "invalid PNG header"
    if kage_strict:
        if new[24] != 8:
            return "bit depth %d: KAGE loader requires 8-bit components" % new[24]
        if new[25] not in (2, 6):
            return "colour type %d: KAGE loader requires RGB or RGBA" % new[25]

    if not allow_color_change and orig[8:33] != new[8:33]:
        return "IHDR differs"

    try:
        i1 = Image.open(io.BytesIO(orig))
        i2 = Image.open(io.BytesIO(new))
        i1.load()
        i2.load()
    except Exception as ex:
        return "PIL decode error: %s" % ex

    if i1.size != i2.size:
        return "size differs"
    if check_gamma and i1.info.get("gamma") != i2.info.get("gamma"):
        return "gamma differs"

    if not allow_color_change and i1.mode != i2.mode:
        return "mode differs"

    if i1.mode == "P":
        if i1.getpalette() != i2.getpalette():
            return "palette differs"
        if i1.info.get("transparency") != i2.info.get("transparency"):
            return "palette transparency differs"
        if i1.tobytes() != i2.tobytes():
            return "indexed pixels differ"

    r1 = np.frombuffer(i1.convert("RGBA").tobytes(), dtype=np.uint8).reshape(-1, 4)
    r2 = np.frombuffer(i2.convert("RGBA").tobytes(), dtype=np.uint8).reshape(-1, 4)
    if r1.shape != r2.shape:
        return "rgba shape differs"
    if not optimize_alpha:
        if not np.array_equal(r1, r2):
            return "rgba differs"
    else:
        # Alpha must match everywhere; RGB must match everywhere alpha > 0
        # (bit-exact premultiplied RGBA after isaac_fast_premultiply).
        if not np.array_equal(r1[:, 3], r2[:, 3]):
            return "alpha differs"
        vis = r1[:, 3] != 0
        if vis.any() and not np.array_equal(r1[vis, :3], r2[vis, :3]):
            return "visible rgb differs"
    return "ok"


def optimize_png_bytes(
    data: bytes,
    *,
    strip_ancillary: bool = True,
    optimize_alpha: bool = True,
    use_zopfli: bool = True,
    zopfli_iters: int = 5,
    zopfli_max_bytes: int = 16384,
    kage_strict: bool = False,
    allow_drop_opaque_alpha: bool = False,
    verify: bool = True,
) -> tuple[bytes, str]:
    """Losslessly optimize a single PNG in memory.

    Returns `(best_bytes, status)`:
      - `status == "ok"`: returned bytes are strictly smaller and verified.
      - `status == "not smaller"`: returned `data` unchanged (already optimal).
      - any other string: validation/decode issue; returned `data` unchanged.
    """
    chunks = _parse_chunks(data)
    if chunks is None:
        return data, "invalid png"

    ihdr = chunks[0][1]
    w, h, bd, ct, comp, filt, interlace = struct.unpack(">IIBBBBB", ihdr)
    if w == 0 or h == 0 or comp != 0 or filt != 0:
        return data, "unsupported ihdr"

    if kage_strict and (bd != 8 or ct not in (2, 6)):
        return data, "non-kage format bd=%d ct=%d" % (bd, ct)

    best = strip_ancillary_chunks(data) if strip_ancillary else data
    best_scan_for_zopfli: tuple[list[tuple[bytes, bytes, bytes]], bytes, int] | None = None

    # Candidate A: recompress existing IDAT scanlines verbatim with zlib-9 (works for
    # ALL bit depths, color types, and interlaced images without changing pixel data).
    orig_idat = b"".join(body for tag, body, _raw in chunks if tag == b"IDAT")
    if orig_idat:
        try:
            raw_scan = zlib.decompress(orig_idat)
        except zlib.error:
            raw_scan = None
        if raw_scan is not None:
            z9_a = zlib.compress(raw_scan, 9)
            best_scan_for_zopfli = (chunks, raw_scan, min(len(orig_idat), len(z9_a)))
            if len(z9_a) < len(orig_idat):
                cand_a = _rebuild_with_idat(chunks, z9_a, strip_ancillary)
                if len(cand_a) < len(best):
                    best = cand_a

    # Candidate B: decode 8-bit non-interlaced image, optionally zero A==0 RGB,
    # and search all 6 PNG scanline filters.
    can_refilter = interlace == 0 and bd == 8 and (
        ct in (2, 6) or (not kage_strict and ct in (0, 3, 4))
    )
    if can_refilter:
        try:
            import numpy as np
            from PIL import Image

            im = Image.open(io.BytesIO(data))
            im.load()
            raw_2d = None
            bpp = 0
            target_chunks = chunks

            if ct == 6 and im.mode == "RGBA":
                arr = np.array(im, dtype=np.uint8, copy=True)
                if arr.shape == (h, w, 4):
                    if allow_drop_opaque_alpha and int(arr[:, :, 3].min()) == 255:
                        # Drop fully opaque alpha channel (stays 8-bit RGB, ct=2).
                        rgb = np.ascontiguousarray(arr[:, :, :3])
                        raw_2d = rgb.reshape(h, w * 3)
                        bpp = 3
                        new_ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
                        target_chunks = [(b"IHDR", new_ihdr, _make_chunk(b"IHDR", new_ihdr))] + [
                            c for c in chunks[1:] if c[0] != b"tRNS"
                        ]
                    else:
                        if optimize_alpha:
                            m = arr[:, :, 3] == 0
                            if m.any():
                                arr[m, 0] = 0
                                arr[m, 1] = 0
                                arr[m, 2] = 0
                        raw_2d = arr.reshape(h, w * 4)
                        bpp = 4
            elif ct == 2 and im.mode == "RGB":
                arr = np.array(im, dtype=np.uint8, copy=False)
                if arr.shape == (h, w, 3):
                    raw_2d = arr.reshape(h, w * 3)
                    bpp = 3
            elif ct == 3 and im.mode == "P":
                raw_bytes = im.tobytes()
                if len(raw_bytes) == h * w:
                    raw_2d = np.frombuffer(raw_bytes, dtype=np.uint8).reshape(h, w)
                    bpp = 1
            elif ct == 0 and im.mode == "L":
                raw_bytes = im.tobytes()
                if len(raw_bytes) == h * w:
                    raw_2d = np.frombuffer(raw_bytes, dtype=np.uint8).reshape(h, w)
                    bpp = 1
            elif ct == 4 and im.mode == "LA":
                arr = np.array(im, dtype=np.uint8, copy=True)
                if arr.shape == (h, w, 2):
                    if optimize_alpha:
                        m = arr[:, :, 1] == 0
                        if m.any():
                            arr[m, 0] = 0
                    raw_2d = arr.reshape(h, w * 2)
                    bpp = 2

            if raw_2d is not None and bpp > 0:
                cands = _filter_candidates(raw_2d, bpp)
                score_lvl = 1 if raw_2d.size > 4_000_000 else 6
                best_scan = min(cands, key=lambda s: len(zlib.compress(s, score_lvl)))
                z9_b = zlib.compress(best_scan, 9)
                cand_b = _rebuild_with_idat(target_chunks, z9_b, strip_ancillary)
                if len(cand_b) < len(best):
                    best = cand_b
                if best_scan_for_zopfli is None or len(z9_b) <= best_scan_for_zopfli[2]:
                    best_scan_for_zopfli = (target_chunks, best_scan, len(z9_b))
        except Exception:
            # Keep Candidate A / strip_only if PIL/NumPy hits a malformed stream.
            pass

    # Run zopfli AT MOST ONCE on the single winning scanline candidate.
    if (
        use_zopfli
        and _zopfli_zlib is not None
        and best_scan_for_zopfli is not None
        and len(best_scan_for_zopfli[1]) <= zopfli_max_bytes
    ):
        z_chunks, z_scan, _z9_len = best_scan_for_zopfli
        zdat = _zopfli_zlib.compress(z_scan, numiterations=zopfli_iters)
        cand_z = _rebuild_with_idat(z_chunks, zdat, strip_ancillary)
        if len(cand_z) < len(best):
            best = cand_z

    if len(best) >= len(data):
        return data, "not smaller"

    if verify:
        status = verify_png_rgba(
            data,
            best,
            optimize_alpha=optimize_alpha,
            kage_strict=kage_strict,
            allow_color_change=allow_drop_opaque_alpha,
            check_gamma=not strip_ancillary,
        )
        if status != "ok":
            return data, status

    return best, "ok"


_POOL_OPTS: dict[str, Any] = {}


def _pool_init(opts: dict[str, Any]) -> None:
    global _POOL_OPTS
    _POOL_OPTS = opts


def _pool_worker(item: tuple[Any, bytes]) -> tuple[Any, bytes, str]:
    key, data = item
    out, status = optimize_png_bytes(data, **_POOL_OPTS)
    return key, out, status


def optimize_png_many(
    items: list[tuple[Any, bytes]],
    *,
    jobs: int = 0,
    strip_ancillary: bool = True,
    optimize_alpha: bool = True,
    use_zopfli: bool = True,
    zopfli_iters: int = 5,
    zopfli_max_bytes: int = 16384,
    kage_strict: bool = False,
    allow_drop_opaque_alpha: bool = False,
    verify: bool = True,
) -> dict[Any, tuple[bytes, str]]:
    """Optimize a batch of `(key, png_bytes)` items in parallel across CPU cores."""
    opts = {
        "strip_ancillary": strip_ancillary,
        "optimize_alpha": optimize_alpha,
        "use_zopfli": use_zopfli,
        "zopfli_iters": zopfli_iters,
        "zopfli_max_bytes": zopfli_max_bytes,
        "kage_strict": kage_strict,
        "allow_drop_opaque_alpha": allow_drop_opaque_alpha,
        "verify": verify,
    }
    if not items:
        return {}
    workers = jobs if jobs > 0 else min(len(items), os.cpu_count() or 8)
    if workers <= 1 or len(items) < 8:
        return {k: optimize_png_bytes(d, **opts) for k, d in items}

    # On Windows, ProcessPoolExecutor spawn re-imports __main__; fall back to
    # in-process execution when called from <stdin> / interactive sessions.
    main_file = getattr(sys.modules.get("__main__"), "__file__", None)
    if os.name == "nt" and (not main_file or not os.path.isfile(main_file)):
        return {k: optimize_png_bytes(d, **opts) for k, d in items}

    results: dict[Any, tuple[bytes, str]] = {}
    with ProcessPoolExecutor(max_workers=workers, initializer=_pool_init, initargs=(opts,)) as ex:
        for key, out, status in ex.map(_pool_worker, items, chunksize=8):
            results[key] = (out, status)
    return results


def _selftest() -> int:
    import numpy as np
    from PIL import Image

    # 1) RGBA with noisy dirty RGB under A==0 + fake 3 KB iCCP chunk
    rng = np.random.default_rng(42)
    arr = rng.integers(0, 256, size=(32, 32, 4), dtype=np.uint8)
    arr[:, :, 3] = 0
    arr[8:24, 8:24, 0] = 200
    arr[8:24, 8:24, 1] = 100
    arr[8:24, 8:24, 2] = 50
    arr[8:24, 8:24, 3] = 255
    arr[10:22, 10:22, 3] = 128
    buf = io.BytesIO()
    Image.fromarray(arr, "RGBA").save(buf, format="PNG", compress_level=1)
    raw = buf.getvalue()
    # Inject fake iCCP + tEXt chunks right after IHDR
    chunks = _parse_chunks(raw)
    assert chunks is not None
    fake_iccp = _make_chunk(b"iCCP", b"Photoshop ICC\x00\x00" + zlib.compress(b"ICC" * 1000))
    fake_text = _make_chunk(b"tEXt", b"Software\x00Photoshop")
    bloated = PNG_MAGIC + chunks[0][2] + fake_iccp + fake_text + b"".join(c[2] for c in chunks[1:])

    out_strict, st1 = optimize_png_bytes(bloated, kage_strict=True, optimize_alpha=True)
    assert st1 == "ok", st1
    assert len(out_strict) < len(raw), (len(out_strict), len(raw))
    assert b"iCCP" not in out_strict and b"tEXt" not in out_strict
    assert verify_png_rgba(bloated, out_strict, optimize_alpha=True, kage_strict=True) == "ok"

    # Strict raw RGBA (optimize_alpha=False) must preserve dirty RGB under A==0
    out_raw, st2 = optimize_png_bytes(bloated, kage_strict=True, optimize_alpha=False)
    assert st2 == "ok", st2
    assert verify_png_rgba(bloated, out_raw, optimize_alpha=False, kage_strict=True) == "ok"
    assert len(out_strict) < len(out_raw), "zeroing A==0 RGB should compress strictly smaller"

    # 2) Palette (ct=3) PNG must be preserved in mod mode and rejected in kage_strict mode
    pal_img = Image.fromarray(np.tile(np.arange(16, dtype=np.uint8), (16, 1)), mode="P")
    pal_img.putpalette([i % 256 for i in range(768)])
    pbuf = io.BytesIO()
    pal_img.save(pbuf, format="PNG", compress_level=1, transparency=0)
    pal_raw = pbuf.getvalue()
    pchunks = _parse_chunks(pal_raw)
    assert pchunks is not None
    pal_bloated = PNG_MAGIC + pchunks[0][2] + fake_iccp + b"".join(c[2] for c in pchunks[1:])

    out_mod, st3 = optimize_png_bytes(pal_bloated, kage_strict=False)
    assert st3 == "ok", st3
    assert out_mod[25] == 3 and b"PLTE" in out_mod and b"tRNS" in out_mod
    assert verify_png_rgba(pal_bloated, out_mod, kage_strict=False) == "ok"

    out_kage_pal, st4 = optimize_png_bytes(pal_bloated, kage_strict=True)
    assert out_kage_pal == pal_bloated and st4.startswith("non-kage"), st4

    # 3) RGB (ct=2) PNG
    rgb = np.zeros((24, 24, 3), dtype=np.uint8)
    rgb[:, :, 0] = np.arange(24, dtype=np.uint8)[:, None] * 10
    rgb[:, :, 2] = 200
    rbuf = io.BytesIO()
    Image.fromarray(rgb, "RGB").save(rbuf, format="PNG", compress_level=1)
    out_rgb, st5 = optimize_png_bytes(rbuf.getvalue(), kage_strict=True)
    assert st5 == "ok", st5
    assert out_rgb[25] == 2 and out_rgb[24] == 8
    assert verify_png_rgba(rbuf.getvalue(), out_rgb, kage_strict=True) == "ok"

    # 4) Parallel batch check
    res = optimize_png_many([("a", bloated), ("b", pal_bloated), ("c", rbuf.getvalue())], jobs=2, kage_strict=False)
    assert all(st == "ok" for _out, st in res.values()), {k: st for k, (_o, st) in res.items()}

    print("png_opt selftest PASSED (RGBA+iCCP+A=0, strict RGBA, palette ct=3+tRNS, RGB ct=2, batch)")
    return 0


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("src", nargs="?", help="input PNG file")
    ap.add_argument("dst", nargs="?", help="output PNG file")
    ap.add_argument("--selftest", action="store_true", help="run built-in self-tests")
    ap.add_argument("--keep-ancillary", action="store_true", help="keep non-critical metadata chunks")
    ap.add_argument("--keep-alpha-rgb", action="store_true", help="do not zero RGB under alpha==0")
    ap.add_argument("--no-zopfli", action="store_true", help="disable zopfli IDAT pass")
    ap.add_argument("--zopfli-iters", type=int, default=5)
    ap.add_argument("--zopfli-max-bytes", type=int, default=16384)
    ap.add_argument("--kage-strict", action="store_true", help="enforce 8-bit RGB/RGBA only")
    args = ap.parse_args(argv)
    if args.selftest:
        return _selftest()
    if not args.src or not args.dst:
        ap.error("provide src and dst, or --selftest")
    data = open(args.src, "rb").read()
    out, status = optimize_png_bytes(
        data,
        strip_ancillary=not args.keep_ancillary,
        optimize_alpha=not args.keep_alpha_rgb,
        use_zopfli=not args.no_zopfli,
        zopfli_iters=args.zopfli_iters,
        zopfli_max_bytes=args.zopfli_max_bytes,
        kage_strict=args.kage_strict,
    )
    with open(args.dst, "wb") as f:
        f.write(out)
    print("%s -> %s: %d -> %d B (%.1f%%) [%s]" % (
        args.src, args.dst, len(data), len(out), 100.0 * len(out) / max(1, len(data)), status))
    return 0


if __name__ == "__main__":
    sys.exit(main())
