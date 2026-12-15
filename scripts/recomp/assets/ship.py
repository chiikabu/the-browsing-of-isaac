#!/usr/bin/env python3
"""The shipping dist: one folder somebody can host, assembled from the bundle, the fast web module and the memory image.

  build  [--bundle DIR] [--module DIR] [--segs FILE] [--web DIR] [--dist DIR] [--copy]
         [--keep-wasm-names] [--no-compress] [--no-brotli] [--brotli-quality N] [--gzip-level N] [--window-min BYTES]
         assemble DIST (default .scratch/game-dist): play.html + play.mjs + boot_web.mjs at the root,
         boot.mjs / boot.wasm / isaac.segs.bin (copied, never linked: build_boot.py relinks the module
         in place while a dist may be in use; only the copied Wasm's name custom section is stripped
         unless --keep-wasm-names is set), the bundle's files under instance/ (hard links, or
         copies with --copy), instance_index.json in the shape boot_web.mjs consumes, precompressed
         siblings (.br / .gz) for files of at least 1 KiB that compress, dist.json (every file
         with its size, sha256 and encodings) and the size table
  check  DIST [--quick]   re-verify a dist against dist.json: every file present with its size and
         hash, every sibling present and decoding to its source (--quick: sizes only), nothing extra,
         the index matching instance/, the totals adding up
  table  DIST             the size table from dist.json

What ships and why (docs/recomp-architecture.md 21.49): the page (play.html, play.mjs) and the
pipeline it imports (boot_web.mjs) are the three files of scripts/recomp/web the browser needs; the
module is build_boot.py --web --fast (boot.mjs + boot.wasm); the memory image is the guest's
.data/.rdata (isaac.segs.bin); the instance is the round-28 bundle (bundle.py), served under
instance/ exactly as run_web.mjs serves an instance dir, with the same index (a JSON array of
{p, s}: relative path, size) the page registers lazily.

Precompression: a file the page fetches whole (the module, the memory image, the eagerly seeded
archives, the Lua) is worth a brotli/gzip sibling when it compresses; a lazy file of
ISAAC_FS_WINDOW_MIN MiB (32) or more under instance/ is windowed by the host -- read as 1 MB byte
slices (?off=&len=), never whole -- so a sibling of it would never be served and none is made. A
candidate is probed on three 1 MB samples first (zlib level 6); whole-file compression runs only
when the samples shrink by at least 5 %, and a sibling is kept only when it does too. Nothing
game-derived enters the repository through this tool: the dist lives under .scratch/ or output/.
"""
from __future__ import annotations

import argparse
import codecs
import gzip
import hashlib
import json
import os
import re
import shutil
import sys
import time
import zlib

try:
    import brotli  # type: ignore
except ImportError:  # pragma: no cover - depends on the machine
    brotli = None

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import bundle as bundle_tool  # noqa: E402  (the sibling tool: its manifest and check)
import portable as portable_tool  # noqa: E402

ROOT = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", ".."))
MANIFEST_NAME = "dist.json"
MANIFEST_FORMAT = "isaac-recomp-dist/1"
INDEX_NAME = "instance_index.json"
INSTANCE_DIR = "instance"
PAGE_FILES = ("play.html", "play.mjs", "boot_web.mjs", "gamepad.mjs", "menu_overlay.mjs", "zip.mjs", "mod_browser.mjs", "mods.mjs", "touch_input.mjs", "touch_game.mjs", "touch_keyboard.mjs", "touch_controls.mjs", "coop.mjs", "coop_menu.mjs")
TRAIL_NAME = "boot-trail.json"       # round 59: the boot trail a drive_boot.mjs run left, shipped for first visits (--trail)
MODULE_FILES = ("boot.mjs", "boot.wasm")
SEGS_NAME = "isaac.segs.bin"
MIN_COMPRESS = 1 << 10            # small text and archives benefit too; probe and final size still gate siblings
BIG_ROW = 5_000_000               # the size table lists every file above this on its own row
WINDOW_MIN_DEFAULT = 32 << 20     # ISAAC_FS_WINDOW_MIN MiB: a lazy file this big is served as slices, never whole
KEEP_RATIO = 0.95                 # a sibling (and a probe) must save at least 5 %
PROBE_WINDOW = 1 << 20
ENCODINGS = ("br", "gz")
SIBLING_SUFFIX = {"br": ".br", "gz": ".gz"}
DEFAULTS = {
    "bundle": os.path.join(ROOT, ".scratch", "game-bundle"),
    "module": os.path.join(ROOT, "output", "recomp", "lift", "boot-web-fast"),
    "segs": os.path.join(ROOT, "output", "recomp", "host", SEGS_NAME),
    "web": os.path.join(ROOT, "scripts", "recomp", "web"),
    "dist": os.path.join(ROOT, ".scratch", "game-dist"),
    # round 90f: the trail this payload's archive layout was recorded with.
    # Rounds 90 to 90e built without --trail, and the chunked page then
    # prefetched the whole payload before its first frame; a default makes that
    # impossible to forget.
    "trail": os.path.join(ROOT, "scripts", "recomp", "assets", TRAIL_NAME),
}

# The index policy of run_web.mjs, mirrored: skip exe/dll/so/ogv, the top-level packed/ and
# mods/, and dot files; the archives under resources/packed/ are in (the page seeds six of them
# eagerly by name and registers the rest lazily).
SKIP_DIRS = {"packed", "mods"}
PAGE_DIRS = {"page-assets"}   # round 52: the page's own files in the bundle, not the engine's -- out of the index too
SKIP_EXT = re.compile(r"\.(exe|dll|so|ogv)$", re.IGNORECASE)


def fmt(n) -> str:
    return "-" if n is None else format(n, ",")


def sha256_file(path: str) -> str:
    return bundle_tool.sha256_file(path)


def walk_files(root: str) -> dict[str, int]:
    """{relative forward-slash path: size} for every regular file under root."""
    return bundle_tool.walk_tree(root)


def instance_index(instance_root: str, exclude: set[str] | None = None) -> list[dict]:
    out = []
    root = os.path.abspath(instance_root)
    for dp, dn, fn in os.walk(root):
        rel_dir = os.path.relpath(dp, root).replace("\\", "/")
        rel_dir = "" if rel_dir == "." else rel_dir
        dn[:] = sorted(d for d in dn if (rel_dir + "/" + d if rel_dir else d) not in SKIP_DIRS
                       and (rel_dir + "/" + d if rel_dir else d) not in PAGE_DIRS)
        for f in sorted(fn):
            if SKIP_EXT.search(f) or f.startswith("."):
                continue
            rel = rel_dir + "/" + f if rel_dir else f
            if exclude and rel in exclude:
                continue
            out.append({"p": rel, "s": os.stat(os.path.join(dp, f)).st_size})
    out.sort(key=lambda e: e["p"])
    return out


def _wasm_u32(f, end: int) -> int:
    """Read a Wasm unsigned LEB128 without crossing its enclosing boundary."""
    value = 0
    for shift in range(0, 35, 7):
        if f.tell() >= end:
            raise ValueError("truncated unsigned LEB128")
        byte = f.read(1)
        if not byte:
            raise ValueError("truncated unsigned LEB128")
        b = byte[0]
        if shift == 28 and b & 0x70:
            raise ValueError("unsigned LEB128 exceeds 32 bits")
        value |= (b & 0x7f) << shift
        if not b & 0x80:
            return value
    raise ValueError("unsigned LEB128 exceeds five bytes")


def strip_wasm_names(path: str, keep_names: bool = False) -> None:
    """Validate section framing, then remove only `name` custom sections from a copied module."""
    with open(path, "r+b") as f:
        size = os.fstat(f.fileno()).st_size
        if f.read(8) != b"\0asm\x01\0\0\0":
            raise ValueError("expected a WebAssembly version 1 header")
        removed: list[tuple[int, int]] = []
        while f.tell() < size:
            start = f.tell()
            section_id = f.read(1)[0]
            if section_id > 13:
                raise ValueError("unknown section id %d" % section_id)
            section_size = _wasm_u32(f, size)
            end = f.tell() + section_size
            if end > size:
                raise ValueError("section payload extends past the end of the module")
            if section_id == 0:
                name_size = _wasm_u32(f, end)
                if name_size > end - f.tell():
                    raise ValueError("custom section name extends past its payload")
                decoder = codecs.getincrementaldecoder("utf-8")()
                remaining = name_size
                is_name = False
                while remaining:
                    chunk = f.read(min(remaining, 64 << 10))
                    if not chunk:
                        raise ValueError("truncated custom section name")
                    remaining -= len(chunk)
                    decoder.decode(chunk, final=remaining == 0)
                    if name_size == 4:
                        is_name = chunk == b"name"
                if is_name:
                    removed.append((start, end))
            f.seek(end)
        if keep_names or not removed:
            return
        # Parse the entire module before changing it. Move retained spans verbatim,
        # including their original LEB encodings; never rewrite executable sections.
        write_pos = removed[0][0]
        for i, (_, read_pos) in enumerate(removed):
            end = removed[i + 1][0] if i + 1 < len(removed) else size
            while read_pos < end:
                f.seek(read_pos)
                chunk = f.read(min(1 << 20, end - read_pos))
                if not chunk:
                    raise ValueError("truncated section payload")
                f.seek(write_pos)
                f.write(chunk)
                read_pos += len(chunk)
                write_pos += len(chunk)
        f.truncate(write_pos)



# ---------------------------------------------------------------------------
# compression
# ---------------------------------------------------------------------------

def probe_ratio(path: str, size: int) -> float:
    """Compressed/raw over up to three 1 MB samples (start, middle, end) at zlib level 6."""
    offsets = sorted({0, max(0, size // 2 - PROBE_WINDOW // 2), max(0, size - PROBE_WINDOW)})
    raw = comp = 0
    with open(path, "rb") as f:
        for off in offsets:
            f.seek(off)
            chunk = f.read(PROBE_WINDOW)
            if not chunk:
                continue
            raw += len(chunk)
            comp += len(zlib.compress(chunk, 6))
    return comp / raw if raw else 1.0


def make_siblings(path: str, size: int, want_brotli: bool, brotli_quality: int, gzip_level: int) -> dict[str, int]:
    """Write path.gz (and path.br when the module is importable); keep each only when it saves 5 %."""
    with open(path, "rb") as f:
        data = f.read()
    out: dict[str, int] = {}
    gz = gzip.compress(data, compresslevel=gzip_level, mtime=0)
    if len(gz) < KEEP_RATIO * size:
        with open(path + ".gz", "wb") as f:
            f.write(gz)
        out["gz"] = len(gz)
    else:
        _unlink(path + ".gz")
    if want_brotli and brotli is not None:
        br = brotli.compress(data, quality=brotli_quality, lgwin=24)
        if len(br) < KEEP_RATIO * size:
            with open(path + ".br", "wb") as f:
                f.write(br)
            out["br"] = len(br)
        else:
            _unlink(path + ".br")
    else:
        _unlink(path + ".br")
    return out


def decode_sibling(path: str, enc: str) -> bytes | None:
    with open(path, "rb") as f:
        data = f.read()
    if enc == "gz":
        return gzip.decompress(data)
    if brotli is None:
        return None
    return brotli.decompress(data)


def _unlink(path: str) -> None:
    try:
        os.unlink(path)
    except FileNotFoundError:
        pass


# ---------------------------------------------------------------------------
# the size table
# ---------------------------------------------------------------------------

def best_transfer(entry: dict) -> tuple[str, int]:
    enc, size = "raw", entry["size"]
    for e, s in entry.get("encodings", {}).items():
        if s < size:
            enc, size = e, s
    return enc, size


def totals_of(files: list[dict]) -> dict:
    raw = sum(f["size"] for f in files)
    transfer = sum(best_transfer(f)[1] for f in files)
    sib_files = sum(len(f.get("encodings", {})) for f in files)
    sib_bytes = sum(sum(f.get("encodings", {}).values()) for f in files)
    return {"files": len(files), "bytes": raw, "transfer": transfer,
            "siblings": {"files": sib_files, "bytes": sib_bytes}, "on_disk": raw + sib_bytes}


def print_table(files: list[dict], out=sys.stdout) -> None:
    w = 44
    head = "%-*s  %14s  %14s  %14s  %14s  %s" % (w, "file", "raw", "gzip", "brotli", "transfer", "encoding")
    print(head, file=out)
    print("-" * len(head), file=out)
    small = [f for f in files if f["size"] <= BIG_ROW]
    for f in sorted((f for f in files if f["size"] > BIG_ROW), key=lambda f: -f["size"]):
        enc, size = best_transfer(f)
        note = enc if enc != "raw" else ("raw (windowed: served as 1 MB slices)" if f.get("windowed")
                                          else "raw (does not compress)" if f.get("probed") else "raw")
        print("%-*s  %14s  %14s  %14s  %14s  %s" % (w, f["path"][:w], fmt(f["size"]),
                                                     fmt(f.get("encodings", {}).get("gz")),
                                                     fmt(f.get("encodings", {}).get("br")), fmt(size), note), file=out)
    if small:
        t = totals_of(small)
        print("%-*s  %14s  %14s  %14s  %14s  %s" % (w, "(%d files of 5 MB or less)" % len(small), fmt(t["bytes"]), "-", "-",
                                                     fmt(t["transfer"]), ""), file=out)
    print("-" * len(head), file=out)
    t = totals_of(files)
    print("dist: %d files, %s bytes raw; %d precompressed sibling(s), %s bytes; %s bytes on disk" % (
        t["files"], fmt(t["bytes"]), t["siblings"]["files"], fmt(t["siblings"]["bytes"]), fmt(t["on_disk"])), file=out)
    print("transfer with the best encoding: %s bytes = %.2f%% of raw" % (
        fmt(t["transfer"]), 100.0 * t["transfer"] / t["bytes"] if t["bytes"] else 0.0), file=out)


# ---------------------------------------------------------------------------
# build
# ---------------------------------------------------------------------------

def place(src: str, dst: str, link: bool) -> str:
    return bundle_tool.link_or_copy(os.path.realpath(src), dst, copy=not link)


def cmd_build(args) -> int:
    t0 = time.time()
    bundle_dir = os.path.abspath(args.bundle)
    module_dir = os.path.abspath(args.module)
    segs = os.path.abspath(args.segs)
    web = os.path.abspath(args.web)
    dist = os.path.abspath(args.dist)
    for d in (bundle_dir, module_dir, web):
        if dist == d or dist.startswith(d + os.sep):
            print("refusing to build the dist inside one of its sources (%s)" % d, file=sys.stderr)
            return 2
    if getattr(args, "no_trail", False):
        args.trail = ""
    elif args.trail and not os.path.isfile(args.trail):
        print("no boot trail at %s: pass --trail <file>, or --no-trail to ship a dist without one "
              "(a chunked page built from it prefetches the whole payload before its first frame)"
              % args.trail, file=sys.stderr)
        return 2
    # --- inputs
    problems, bman = bundle_tool.check_bundle(bundle_dir, quick=True)
    if problems:
        print("the bundle at %s does not pass bundle.py check --quick:" % bundle_dir)
        for p in problems[:20]:
            print("   %s" % p)
        return 1
    missing = [os.path.join(module_dir, f) for f in MODULE_FILES if not os.path.isfile(os.path.join(module_dir, f))]
    missing += [] if os.path.isfile(segs) else [segs]
    missing += [os.path.join(web, f) for f in PAGE_FILES if not os.path.isfile(os.path.join(web, f))]
    if missing:
        print("missing input(s):")
        for m in missing:
            print("   %s" % m)
        return 1
    with open(os.path.join(web, "play.html"), encoding="utf-8") as f:
        page = f.read()
    loader_source = portable_tool.loader_gif_source(page)
    loader_path = None
    if loader_source is not None and not loader_source.group(2).startswith("data:"):
        loader_path = portable_tool.loader_gif_path(loader_source.group(2), web)
        page = (page[:loader_source.start(2)] + "./" + portable_tool.LOADER_GIF_NAME
                + page[loader_source.end(2):])
    os.makedirs(dist, exist_ok=True)
    previous: dict[str, dict] = {}
    previous_manifest: dict = {}
    prev_path = os.path.join(dist, MANIFEST_NAME)
    if os.path.isfile(prev_path):
        try:
            with open(prev_path, encoding="utf-8") as f:
                previous_manifest = json.load(f)
                previous = {e["path"]: e for e in previous_manifest.get("files", [])}
        except (OSError, ValueError, KeyError):
            previous = {}
            previous_manifest = {}

    # --- the plan: what lands where
    files: list[dict] = []
    how = {"link": 0, "copy": 0}

    def add(rel: str, src: str, kind: str, link: bool) -> dict:
        dst = os.path.join(dist, rel)
        how[place(src, dst, link)] += 1
        if rel == "boot.wasm":
            strip_wasm_names(dst, keep_names=args.keep_wasm_names)
        e = {"path": rel, "size": os.stat(dst).st_size, "sha256": sha256_file(dst), "kind": kind, "linked": link}
        files.append(e)
        return e

    for f in PAGE_FILES:
        add(f, os.path.join(web, f), "page", link=False)
    if loader_path is not None:
        add(portable_tool.LOADER_GIF_NAME, loader_path, "page", link=False)
        page_path = os.path.join(dist, "play.html")
        with open(page_path, "w", encoding="utf-8", newline="\n") as f:
            f.write(page)
        page_entry = next(e for e in files if e["path"] == "play.html")
        page_entry.update(size=os.stat(page_path).st_size, sha256=sha256_file(page_path))
    if getattr(args, "trail", ""):
        add(TRAIL_NAME, os.path.abspath(args.trail), "trail", link=False)
    try:
        for f in MODULE_FILES:
            add(f, os.path.join(module_dir, f), "module", link=False)
    except ValueError as ex:
        print("invalid WebAssembly module: %s" % ex, file=sys.stderr)
        return 1
    add(SEGS_NAME, segs, "image", link=False)
    bundle_files = walk_files(bundle_dir)
    for rel in sorted(bundle_files):
        kind = "bundle-manifest" if rel == bundle_tool.MANIFEST_NAME else "instance"
        add(INSTANCE_DIR + "/" + rel, os.path.join(bundle_dir, rel), kind, link=not args.copy)
    index = instance_index(bundle_dir)
    index_path = os.path.join(dist, INDEX_NAME)
    with open(index_path, "w", encoding="utf-8") as f:
        json.dump(index, f, separators=(",", ":"))
    files.append({"path": INDEX_NAME, "size": os.stat(index_path).st_size, "sha256": sha256_file(index_path),
                  "kind": "index", "linked": False})
    planned = {e["path"] for e in files}

    # --- stale files from an earlier build: anything not planned and not a sibling of a planned file
    for rel in walk_files(dist):
        if rel == MANIFEST_NAME or rel in planned:
            continue
        base = rel[:-3] if rel.endswith((".br", ".gz")) else None
        if base in planned:
            continue            # a sibling; the compression step decides whether it stays
        os.unlink(os.path.join(dist, rel))
    for dp, dn, fn in os.walk(dist, topdown=False):
        if dp != dist and not dn and not fn:
            os.rmdir(dp)

    # --- precompressed siblings
    want_brotli = not args.no_brotli
    if want_brotli and brotli is None:
        print("brotli: the python module is not importable -- skipping .br siblings (pip install brotli)")
        want_brotli = False
    brotli_settings = {"available": True, "quality": args.brotli_quality} if want_brotli else {"available": False}
    same_compression = (previous_manifest.get("brotli") == brotli_settings
                        and previous_manifest.get("gzip_level") == args.gzip_level)
    notes = []
    for e in files:
        rel, size, full = e["path"], e["size"], os.path.join(dist, e["path"])
        e["encodings"] = {}
        if args.no_compress or size < MIN_COMPRESS:
            for enc in ENCODINGS:
                _unlink(full + SIBLING_SUFFIX[enc])
            continue
        if rel.startswith(INSTANCE_DIR + "/") and size >= args.window_min:
            e["windowed"] = True
            for enc in ENCODINGS:
                _unlink(full + SIBLING_SUFFIX[enc])
            notes.append("%s: windowed (%s bytes >= %s): served as byte slices, no sibling" % (rel, fmt(size), fmt(args.window_min)))
            continue
        # A skipped file is not a negative compression verdict. Reuse only a completed
        # probe under the same encoding policy, with every advertised sibling still present.
        prev = previous.get(rel)
        reuse = (same_compression and prev is not None and prev.get("probed") is True
                 and prev.get("sha256") == e["sha256"] and isinstance(prev.get("encodings"), dict)
                 and all(k in ENCODINGS and (want_brotli or k != "br")
                         and os.path.isfile(full + SIBLING_SUFFIX[k]) and os.stat(full + SIBLING_SUFFIX[k]).st_size == v
                         for k, v in prev["encodings"].items()))
        if reuse:
            e["encodings"] = dict(prev["encodings"])
            e["probed"] = bool(prev.get("probed"))
            for enc in ENCODINGS:
                if enc not in e["encodings"]:
                    _unlink(full + SIBLING_SUFFIX[enc])
            notes.append("%s: siblings reused (unchanged since the last build)" % rel)
            continue
        e["probed"] = True
        ratio = probe_ratio(full, size)
        if ratio >= KEEP_RATIO:
            for enc in ENCODINGS:
                _unlink(full + SIBLING_SUFFIX[enc])
            notes.append("%s: does not compress (sampled ratio %.3f), no sibling" % (rel, ratio))
            continue
        t1 = time.time()
        e["encodings"] = make_siblings(full, size, want_brotli, args.brotli_quality, args.gzip_level)
        made = ", ".join("%s %s" % (k, fmt(v)) for k, v in e["encodings"].items()) or "none kept (saved under 5 %)"
        notes.append("%s: %s bytes -> %s (%.1f s)" % (rel, fmt(size), made, time.time() - t1))

    # --- the manifest
    build_json = os.path.join(module_dir, "build_boot.json")
    module_build = None
    if os.path.isfile(build_json):
        try:
            with open(build_json, encoding="utf-8") as f:
                b = json.load(f)
            module_build = {k: b.get(k) for k in ("emccVersion", "wasmBytes", "mjsBytes", "link_s", "ok")}
        except (OSError, ValueError):
            module_build = None
    manifest = {
        "format": MANIFEST_FORMAT,
        "created": time.strftime("%Y-%m-%dT%H:%M:%S", time.gmtime()) + "Z",
        "page": "play.html",
        "sources": {
            "bundle": {"dir": bundle_dir.replace("\\", "/"), "format": bman.get("format"), "created": bman.get("created"),
                       "totals": bman.get("totals")},
            "module": {"dir": module_dir.replace("\\", "/"), "build": module_build},
            "segs": segs.replace("\\", "/"),
            "web": web.replace("\\", "/"),
        },
        "window_min": args.window_min,
        "brotli": brotli_settings,
        "gzip_level": args.gzip_level,
        "files": files,
        "totals": totals_of(files),
        "linked": how["link"], "copied": how["copy"],
    }
    with open(os.path.join(dist, MANIFEST_NAME), "w", encoding="utf-8") as f:
        json.dump(manifest, f, indent=1)
        f.write("\n")
    for n in notes:
        print("   " + n)
    print_table(files)
    print("built %s: %d files (%d hard-linked, %d copied), index %s (%d entries), manifest %s, %.1f s" % (
        dist, len(files), how["link"], how["copy"], INDEX_NAME, len(index), MANIFEST_NAME, time.time() - t0))
    return 0


# ---------------------------------------------------------------------------
# check
# ---------------------------------------------------------------------------

def check_dist(dist: str, quick: bool = False) -> tuple[list[str], list[str], dict]:
    """Return (problems, notes, manifest). An empty problem list is a pass."""
    problems: list[str] = []
    notes: list[str] = []
    mpath = os.path.join(dist, MANIFEST_NAME)
    if not os.path.isfile(mpath):
        return ["no %s in %s" % (MANIFEST_NAME, dist)], notes, {}
    with open(mpath, encoding="utf-8") as f:
        manifest = json.load(f)
    if manifest.get("format") != MANIFEST_FORMAT:
        problems.append("manifest format %r, expected %r" % (manifest.get("format"), MANIFEST_FORMAT))
    listed: set[str] = {MANIFEST_NAME}
    files = manifest.get("files", [])
    for e in files:
        rel = e["path"]
        listed.add(rel)
        full = os.path.join(dist, rel)
        if not os.path.isfile(full):
            problems.append("missing: %s" % rel)
            continue
        size = os.stat(full).st_size
        if size != e["size"]:
            problems.append("size: %s is %d bytes, manifest says %d" % (rel, size, e["size"]))
            continue
        if not quick and sha256_file(full) != e["sha256"]:
            problems.append("hash: %s does not match its manifest sha256" % rel)
        for enc, ssize in (e.get("encodings") or {}).items():
            srel = rel + SIBLING_SUFFIX.get(enc, "." + enc)
            listed.add(srel)
            sfull = os.path.join(dist, srel)
            if not os.path.isfile(sfull):
                problems.append("missing sibling: %s" % srel)
                continue
            if os.stat(sfull).st_size != ssize:
                problems.append("size: sibling %s is %d bytes, manifest says %d" % (srel, os.stat(sfull).st_size, ssize))
                continue
            if quick:
                continue
            try:
                decoded = decode_sibling(sfull, enc)
            except Exception as ex:  # noqa: BLE001 - any decoder error is the finding
                problems.append("sibling: %s does not decode (%s)" % (srel, ex.__class__.__name__))
                continue
            if decoded is None:
                notes.append("sibling: %s not verified (no brotli module here)" % srel)
            elif hashlib.sha256(decoded).hexdigest() != e["sha256"]:
                problems.append("sibling: %s does not decode to its source" % srel)
    for f in PAGE_FILES + MODULE_FILES + (SEGS_NAME, INDEX_NAME):
        if f not in listed:
            problems.append("not listed: %s" % f)
    for rel in walk_files(dist):
        if rel not in listed:
            problems.append("extra: %s is not in the manifest" % rel)
    # the index against instance/
    ipath = os.path.join(dist, INDEX_NAME)
    if os.path.isfile(ipath):
        try:
            with open(ipath, encoding="utf-8") as f:
                index = json.load(f)
            ok_shape = isinstance(index, list) and all(isinstance(x, dict) and set(x) == {"p", "s"} for x in index)
            if not ok_shape:
                problems.append("index: %s is not an array of {p, s}" % INDEX_NAME)
            else:
                siblings = {p for p in listed if p.endswith((".br", ".gz"))}
                exclude = {p[len(INSTANCE_DIR) + 1:] for p in siblings if p.startswith(INSTANCE_DIR + "/")}
                expected = instance_index(os.path.join(dist, INSTANCE_DIR), exclude=exclude) if os.path.isdir(os.path.join(dist, INSTANCE_DIR)) else []
                got = sorted((x["p"], x["s"]) for x in index)
                want = sorted((x["p"], x["s"]) for x in expected)
                if got != want:
                    gs, ws = set(got), set(want)
                    for p, s in sorted(ws - gs)[:20]:
                        problems.append("index: %s (%d bytes) is under instance/ but not in %s" % (p, s, INDEX_NAME))
                    for p, s in sorted(gs - ws)[:20]:
                        problems.append("index: %s (%d bytes) is in %s but not under instance/ with that size" % (p, s, INDEX_NAME))
        except ValueError:
            problems.append("index: %s is not JSON" % INDEX_NAME)
    t = manifest.get("totals") or {}
    want_t = totals_of(files)
    if t.get("files") != want_t["files"] or t.get("bytes") != want_t["bytes"] or t.get("transfer") != want_t["transfer"]:
        problems.append("totals: the manifest's totals do not add up to its file list")
    return problems, notes, manifest


def cmd_check(args) -> int:
    dist = os.path.abspath(args.dist)
    problems, notes, manifest = check_dist(dist, quick=args.quick)
    for n in notes:
        print("   note: %s" % n)
    if problems:
        print("dist check FAILED: %d problem(s)" % len(problems))
        for p in problems[:100]:
            print("   %s" % p)
        return 1
    t = manifest.get("totals", {})
    print("dist check OK: %d files, %s bytes raw, %s bytes transfer with the best encoding%s" % (
        t.get("files", 0), fmt(t.get("bytes", 0)), fmt(t.get("transfer", 0)),
        " (sizes only)" if args.quick else ", every sha256 matches, every sibling decodes to its source"))
    return 0


def cmd_table(args) -> int:
    with open(os.path.join(os.path.abspath(args.dist), MANIFEST_NAME), encoding="utf-8") as f:
        manifest = json.load(f)
    print_table(manifest.get("files", []))
    return 0


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0], formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("build", help="assemble a dist")
    p.add_argument("--bundle", default=DEFAULTS["bundle"], help="the bundle dir (bundle.py build), default .scratch/game-bundle")
    p.add_argument("--module", default=DEFAULTS["module"], help="the fast web module dir, default output/recomp/lift/boot-web-fast")
    p.add_argument("--segs", default=DEFAULTS["segs"], help="the memory image, default output/recomp/host/isaac.segs.bin")
    p.add_argument("--web", default=DEFAULTS["web"], help="where play.html, play.mjs and boot_web.mjs live")
    p.add_argument("--dist", default=DEFAULTS["dist"], help="the output folder, default .scratch/game-dist")
    p.add_argument("--copy", action="store_true", help="copy the bundle's files instead of hard-linking them")
    p.add_argument("--keep-wasm-names", action="store_true",
                   help="retain the Wasm name custom section for profiling/debugging (the build artifact is always unchanged)")
    p.add_argument("--trail", default=DEFAULTS["trail"], help="a boot trail (drive_boot.mjs writes <out>/boot-trail.json) shipped as /boot-trail.json: "
                   "when explicitly requested with ?trail=1, a first visit's reader fetches the windows it names ahead of the engine "
                   "(default: scripts/recomp/assets/boot-trail.json, recorded against this archive layout)")
    p.add_argument("--no-trail", action="store_true", help="ship no boot trail at all (a chunked page built from "
                   "such a dist prefetches the whole payload before its first frame)")
    p.add_argument("--no-compress", action="store_true", help="no precompressed siblings at all")
    p.add_argument("--no-brotli", action="store_true", help="gzip siblings only")
    p.add_argument("--brotli-quality", type=int, default=11)
    p.add_argument("--gzip-level", type=int, default=9)
    p.add_argument("--window-min", type=int, default=WINDOW_MIN_DEFAULT,
                   help="ISAAC_FS_WINDOW_MIN in bytes: an instance file this big is windowed and gets no sibling")
    p.set_defaults(fn=cmd_build)
    p = sub.add_parser("check", help="verify a dist against dist.json")
    p.add_argument("dist")
    p.add_argument("--quick", action="store_true", help="sizes only, no hashing or decoding")
    p.set_defaults(fn=cmd_check)
    p = sub.add_parser("table", help="print the size table of a dist")
    p.add_argument("dist")
    p.set_defaults(fn=cmd_table)
    args = ap.parse_args(argv)
    return args.fn(args)


if __name__ == "__main__":
    sys.exit(main())
