#!/usr/bin/env python3
"""Portable builds of the shipping dist: one page that carries the game.

Two shapes:

  chunks   a small page plus the payload in a handful of large files, so it can be
           served from any static host -- a GitHub repo through jsDelivr, an object
           store, a directory. The payload is split by how it is read, not by size:

             part A   the module, the memory image and the archives the boot seeds
                      whole. Always read entire, so each piece is stored gzipped and
                      fetched whole (the module alone is 49 MB raw, 7 MB gzipped).
             part B   the four archives the engine reads as 1 MiB windows. Stored
                      raw in a few large chunks and read with HTTP range requests,
                      so a window costs a window however big the chunk is.

           If a host ignores the range and sends the whole chunk the page notices
           (200 rather than 206), slices it itself and stops asking for ranges.

  offline  one .html with the whole payload inline as base64 and no network at all.
           The pieces are small there because the count costs nothing, and they are
           spread over several scripts: V8 will not compile a source longer than
           about 512 MB and says nothing when it declines.

  svg      the offline build as one .svg (round 126): the payload in the SVG's own
           scripts, and the page in an iframe it hands the page to as srcdoc (see
           cmd_svg). Opened directly, it plays like the .html; as an <img> it shows
           nothing, since an image runs no script.

No build changes the engine or the module: the page takes its bytes from
`window.isaacPortable` instead of a server (play.mjs, round 70).

usage:
  portable.py chunks  <dist> <out-dir> [--base URL] [--chunks 12] [--skip videos.a]
  portable.py offline <dist> <out.html>             [--piece-mib 8] [--skip videos.a]
  portable.py svg     <dist> <out.svg>              [--piece-mib 4] [--skip videos.a]
  portable.py svg-wrap <chunked page.html> <out.svg>  (a half-megabyte .svg that fetches the chunks)
"""
from __future__ import annotations

import argparse
import base64
from concurrent.futures import ThreadPoolExecutor
import gzip
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import urllib.parse
import urllib.request

MIB = 1 << 20
PAGE = "play.html"
TOP_FILES = ("boot.wasm", "isaac.segs.bin", "boot-trail.json")
MODULES = ("boot.mjs", "boot_web.mjs", "gamepad.mjs", "menu_overlay.mjs", "zip.mjs", "mod_browser.mjs", "mods.mjs", "touch_input.mjs", "touch_game.mjs", "touch_keyboard.mjs", "touch_controls.mjs", "coop.mjs", "coop_menu.mjs", "play.mjs")
# the archives the engine reads as 1 MiB windows (boot_web.mjs LAZY_ARCHIVES)
WINDOWED = ("resources/packed/music.a", "resources/packed/videos.a",
            "resources/packed/afterbirth.a", "resources/packed/afterbirthp.a")
SCRIPT_BYTES = 48 << 20        # one inline script's worth of base64
WINDOW = MIB                   # the engine's window, and the range granularity
# Window recipes (recipe.py): a window of a version-0 archive shipped as its entries' plain
# bytes, PCM coded losslessly, rebuilt by isaacRecipeDecode. The page defines the function
# globally ahead of the provider, which hands its source text to the reader Worker too.
WEB_DIR = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "web"))
REPO_ROOT = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", ".."))
RECIPE_JS = open(os.path.join(WEB_DIR, "recipe.js"), encoding="utf-8").read()
SW_JS_PATH = os.path.join(WEB_DIR, "sw.js")
SW_JS = open(SW_JS_PATH, encoding="utf-8").read()
MANIFEST_PATH = os.path.join(REPO_ROOT, "manifest.webmanifest")
LOADER_GIF_NAME = "loader-isaac.gif"
LOADER_GIF_CACHE = os.path.abspath(os.path.join(REPO_ROOT, ".scratch", "loader-assets"))


def emit_offline_shell_files(out_dir: str, include_manifest: bool = True) -> list[str]:
    """Emit sw.js (and manifest.webmanifest when available) alongside Option A HTMLs (Issue #48)."""
    os.makedirs(out_dir, exist_ok=True)
    emitted = []
    sw_out = os.path.join(out_dir, "sw.js")
    with open(sw_out, "w", encoding="utf-8", newline="\n") as f:
        f.write(SW_JS)
    emitted.append(sw_out)
    if include_manifest and os.path.isfile(MANIFEST_PATH):
        man_out = os.path.join(out_dir, "manifest.webmanifest")
        shutil.copyfile(MANIFEST_PATH, man_out)
        emitted.append(man_out)
    return emitted


def keystream_key(seed: bytes) -> bytes:
    """A 256-byte table from a build seed. Not a cipher: a way to stop a chunk on
    a CDN from announcing what it is."""
    import hashlib
    out = bytearray()
    h = seed
    while len(out) < 256:
        h = hashlib.sha256(h).digest()
        out += h
    return bytes(out[:256])


def catalogue_script(args) -> str:
    """Round 81: where the mod browser looks.

    `createModsMenu` offers the MOD BROWSER row only when it has a catalogue base,
    which it takes from `?catalogue=` or from `window.isaacModCatalogue`. A built
    page had neither, so the row was never there -- the browser worked and was
    unreachable. `--catalogue` writes the second one in.
    """
    url = getattr(args, "catalogue", None)
    if not url:
        return ""
    return "<script>window.isaacModCatalogue = %s;</script>\n" % json.dumps(url.rstrip("/"))


def scramble(data: bytes, pos: int, key: bytes) -> bytes:
    """XOR `data`, which starts at `pos` in its stream. Reversible from any
    offset, which a range read needs."""
    if not key or not data:
        return data
    try:
        import numpy as np
        at = np.arange(pos, pos + len(data), dtype=np.int64)
        return (
            np.frombuffer(data, np.uint8)
            ^ np.frombuffer(key, np.uint8)[at & 0xFF]
            ^ ((at >> 8) & 0xFF).astype(np.uint8)
        ).tobytes()
    except ImportError:
        out = bytearray(data)
        for i in range(len(out)):
            at = pos + i
            out[i] ^= key[at & 0xFF] ^ ((at >> 8) & 0xFF)
        return bytes(out)


def minify_js(src: str) -> str:
    """Comments and the whitespace between tokens, gone. Nothing renamed.

    A mode stack rather than a regex or a counter: `//` inside a string is not a
    comment, a `/` after a value is division and after an operator is a regular
    expression, and a template substitution may contain an object literal, a
    string with a brace in it, or another template. Counting braces gets that
    wrong; a stack does not.
    """
    ID = set("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_$")
    VALUE_END = ID | set(")]}\"'`")          # after one of these, `/` is division
    out = []
    stack = []                                # 'tpl' = inside a template, 'sub' = inside its ${}
    i, n = 0, len(src)
    prev = ""

    def emit(text, last=None):
        out.append(text)
        return last if last is not None else (text[-1] if text else prev)

    while i < n:
        c = src[i]
        # inside a template literal, everything is verbatim until ` or ${
        if stack and stack[-1] == "tpl":
            if c == "\\":
                prev = emit(src[i:i + 2], "`"); i += 2; continue
            if c == "`":
                stack.pop(); prev = emit(c, "`"); i += 1; continue
            if c == "$" and src[i + 1:i + 2] == "{":
                stack.append("sub"); prev = emit("${", "{"); i += 2; continue
            prev = emit(c, "`"); i += 1; continue
        two = src[i:i + 2]
        if two == "//":
            while i < n and src[i] != "\n":
                i += 1
            continue
        if two == "/*":
            j = src.find("*/", i + 2)
            i = n if j < 0 else j + 2
            continue
        if c in "\"'":
            j = i + 1
            while j < n:
                if src[j] == "\\":
                    j += 2; continue
                if src[j] == c:
                    break
                j += 1
            prev = emit(src[i:j + 1], c); i = j + 1; continue
        if c == "`":
            stack.append("tpl"); prev = emit(c, "`"); i += 1; continue
        if c == "}" and stack and stack[-1] == "sub":
            stack.pop(); prev = emit("}", "}"); i += 1; continue
        if c == "/":
            if prev in VALUE_END:
                prev = emit(c); i += 1; continue
            j, cls = i + 1, False
            while j < n:
                if src[j] == "\\":
                    j += 2; continue
                if src[j] == "[":
                    cls = True
                elif src[j] == "]":
                    cls = False
                elif src[j] == "/" and not cls:
                    break
                elif src[j] == "\n":
                    break
                j += 1
            while j + 1 < n and src[j + 1] in "gimsuyd":
                j += 1
            prev = emit(src[i:j + 1], "/"); i = j + 1; continue
        if c in " \t\r\n":
            j = i
            while j < n and src[j] in " \t\r\n":
                j += 1
            nxt = src[j] if j < n else ""
            if prev in ID and nxt in ID:
                out.append(" ")
            elif "\n" in src[i:j] and prev and nxt and prev not in "{(,;=+-*/%&|!?:<>~^[" and nxt not in "})],;.=+*/%&|?:<>":
                out.append("\n")
            i = j
            continue
        prev = emit(c); i += 1
    return "".join(out)


def _emsdk_node_modules() -> str | None:
    """Locate a node_modules directory carrying terser / clean-css (e.g. emsdk)."""
    candidates = []
    if os.environ.get("EMSDK"):
        candidates.append(os.path.join(os.environ["EMSDK"], "upstream", "emscripten", "node_modules"))
    home = os.path.expanduser("~")
    candidates.extend([
        os.path.join(home, "emsdk", "upstream", "emscripten", "node_modules"),
        r"C:\emsdk\upstream\emscripten\node_modules",
        os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "node_modules"),
    ])
    for path in candidates:
        if os.path.isdir(os.path.join(path, "terser")):
            return os.path.abspath(path)
    return None


def _minify_css_regex(css: str) -> str:
    s = re.sub(r"/\*[\s\S]*?\*/", "", css)
    s = re.sub(r"\s+", " ", s)
    return re.sub(r"\s*([{}:;,>~+])\s*", r"\1", s).strip()


_BATCH_MINIFY_JS = r"""
const fs = require('node:fs');
const path = require('node:path');
const modRoot = process.argv[1];
const terser = require(path.join(modRoot, 'terser'));
let CleanCSS = null;
for (const rel of ['clean-css', path.join('html-minifier-terser', 'node_modules', 'clean-css')]) {
  try { CleanCSS = require(path.join(modRoot, rel)); break; } catch {}
}

function escapeTemplate(code) {
  return code.replace(/\\/g, '\\\\').replace(/`/g, '\\`').replace(/\$\{/g, '\\${');
}

(async () => {
  const input = JSON.parse(fs.readFileSync(0, 'utf8'));
  const out = { modules: {}, scripts: {}, css: input.css ?? null };
  for (const [name, rawSrc] of Object.entries(input.modules || {})) {
    let src = rawSrc;
    if (name === 'boot_web.mjs') {
      const m = /const READER_WORKER = `([\s\S]*?)\r?\n`;/.exec(src);
      if (m) {
        const cooked = new Function('return `' + m[1] + '`')();
        const wres = await terser.minify(cooked, {
          module: false,
          compress: { passes: 2 },
          mangle: { reserved: ['isaacRecipeDecode', 'onmessage', 'postMessage', 'self'] },
        });
        if (wres.code) {
          new Function(wres.code);
          src = src.slice(0, m.index) + 'const READER_WORKER = `' + escapeTemplate(wres.code) + '`;' + src.slice(m.index + m[0].length);
        }
      }
    }
    const res = await terser.minify(src, {
      module: true,
      toplevel: true,
      compress: { passes: 2 },
      mangle: { toplevel: true },
    });
    if (!res.code) throw new Error('terser returned empty code for ' + name);
    out.modules[name] = res.code;
  }
  for (const [name, src] of Object.entries(input.scripts || {})) {
    const isRecipe = name === 'recipe';
    const res = await terser.minify(src, {
      module: false,
      toplevel: false,
      compress: { passes: 2, unused: !isRecipe },
      mangle: isRecipe ? { reserved: ['isaacRecipeDecode'] } : true,
    });
    if (!res.code) throw new Error('terser returned empty code for script ' + name);
    if (isRecipe && !res.code.includes('function isaacRecipeDecode(')) {
      throw new Error('terser dropped function isaacRecipeDecode');
    }
    out.scripts[name] = res.code;
  }
  if (typeof input.css === 'string' && CleanCSS) {
    const cres = new CleanCSS({ level: 2 }).minify(input.css);
    if (!cres.errors.length && cres.styles) out.css = cres.styles;
  }
  process.stdout.write(JSON.stringify(out));
})().catch((err) => { process.stderr.write(String(err && err.stack || err) + '\n'); process.exit(1); });
"""


def minify_assets(modules: dict[str, str], scripts: dict[str, str] | None = None,
                  css: str | None = None) -> tuple[dict[str, str], dict[str, str], str | None]:
    """Option A build-time minification: batched Terser (module+toplevel+READER_WORKER) and
    clean-css level 2 when available, falling back cleanly to minify_js / regex CSS."""
    scripts = scripts or {}
    mod_root = _emsdk_node_modules()
    node = shutil.which("node")
    if mod_root and node:
        payload = json.dumps({"modules": modules, "scripts": scripts, "css": css}, ensure_ascii=False)
        r = subprocess.run([node, "-e", _BATCH_MINIFY_JS, mod_root], input=payload, text=True,
                           encoding="utf-8", capture_output=True)
        if r.returncode != 0:
            raise RuntimeError("minify_assets (terser) failed:\n" + r.stderr)
        res = json.loads(r.stdout)
        out_mods = res["modules"]
        out_scripts = res["scripts"]
        out_css = res["css"] if res.get("css") is not None else (_minify_css_regex(css) if css is not None else None)
    else:
        out_mods = {k: minify_js(v) for k, v in modules.items()}
        out_scripts = {k: minify_js(v) for k, v in scripts.items()}
        out_css = _minify_css_regex(css) if css is not None else None
    for k, v in out_mods.items():
        if "]]>" in v:
            raise RuntimeError(f"minified module {k} contains XML CDATA terminator ]]>")
    for k, v in out_scripts.items():
        if "]]>" in v:
            raise RuntimeError(f"minified script {k} contains XML CDATA terminator ]]>")
    return out_mods, out_scripts, out_css


def minify_html_style(html: str, minified_css: str | None = None) -> str:
    """Replace the first <style>...</style> body with its minified CSS."""
    m = re.search(r"(<style>)([\s\S]*?)(</style>)", html)
    if not m:
        return html
    css = minified_css if minified_css is not None else _minify_css_regex(m.group(2))
    return html[:m.start(2)] + css + html[m.end(2):]


def pack_trail(entries):
    """Dictionary-index a [[path, off, len], ...] trail into {d: [...], r: [...]} (lossless).

    Window-aligned 1 MiB reads become 2-element [dictIdx, off // WIN] pairs; any other read
    stays 3-element [dictIdx, off, len]. PROVIDER_JS expands it in place before play.mjs runs.
    """
    if not isinstance(entries, list) or not entries:
        return entries
    d, idx, rows = [], {}, []
    for item in entries:
        path, off, ln = item[0], item[1], item[2]
        k = idx.get(path)
        if k is None:
            k = len(d)
            idx[path] = k
            d.append(path)
        if ln == WINDOW and off % WINDOW == 0:
            rows.append([k, off // WINDOW])
        else:
            rows.append([k, off, ln])
    return {"d": d, "r": rows}


def slim_manifest(m: dict, keep: set[str] | None = None) -> dict:
    """Keep only the minimal {path, size, sha256[:16]} entries play.mjs reads (boot.wasm,
    isaac.segs.bin, boot-trail.json), dropping build metadata and per-instance entries already
    carried in window.__isaacPortableData.index."""
    top = set(TOP_FILES)
    files = []
    for f in (m.get("files") or []):
        p = f.get("path")
        if p not in top or (keep is not None and p not in keep):
            continue
        entry = {"path": p, "size": f["size"]}
        if f.get("sha256"):
            entry["sha256"] = f["sha256"][:16]
        files.append(entry)
    return {"files": files}


def human(n: int) -> str:
    return "%.1f MB" % (n / 1048576.0) if n >= 1048576 else "%.1f KB" % (n / 1024.0)


def read(path: str) -> bytes:
    with open(path, "rb") as f:
        return f.read()


def plan(dist: str, skip: set[str]) -> list[dict]:
    """Every payload file the page can ask for, keyed by the engine's own name.

    play.mjs strips the `instance/` prefix off a pipeline URL before it asks, so the
    key is `resources/packed/x.a`; dist.json's own path is kept beside it.
    """
    out = []
    for rel in TOP_FILES:
        p = os.path.join(dist, rel)
        if os.path.isfile(p):
            out.append({"rel": rel, "path": p, "size": os.path.getsize(p), "dist": rel})
    index = json.loads(read(os.path.join(dist, "instance_index.json")).decode("utf-8"))
    for e in index:
        if os.path.basename(e["p"]) in skip:
            continue
        p = os.path.join(dist, "instance", e["p"].replace("/", os.sep))
        if os.path.isfile(p):
            out.append({"rel": e["p"], "path": p, "size": os.path.getsize(p),
                        "dist": "instance/" + e["p"], "instance": e["p"]})
    # The menus' own art. ship.py keeps page-assets out of the index on purpose,
    # because the pipeline must not seed the page's files into the guest file
    # system -- but the page still asks for them by name through readAsset, and a
    # build without them has menus that open onto nothing.
    assets = os.path.join(dist, "instance", "page-assets")
    have = {f["rel"] for f in out}
    if os.path.isdir(assets):
        for name in sorted(os.listdir(assets)):
            q = os.path.join(assets, name)
            rel = "page-assets/" + name
            if os.path.isfile(q) and rel not in have:
                out.append({"rel": rel, "path": q, "size": os.path.getsize(q),
                            "dist": "instance/" + rel, "instance": rel})
    return out


def _recipe_windows(windowed: list[dict], b_len: int, rels: list[str], vorbis: float | None = None,
                    source: dict | None = None):
    """window index -> recipe bytes for the windows of the named version-0 archives (None
    for every other window). Files are window-aligned (lay_out), so a window belongs to one
    file; its tail past the file's end is the zero padding before the next one.
    Round 96d: `vorbis` (a libvorbis quality) codes their sound as Vorbis, and `source`
    (rel -> path) reads an archive from a copy with the same layout (the untrimmed one,
    so a lossy code is not stacked on the near-lossless trim)."""
    if not rels:
        return None
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import recipe as R
    want = set(rels)
    missing = want - {f["rel"] for f in windowed}
    if missing:
        raise SystemExit("--recipe names no windowed file: %s" % ", ".join(sorted(missing)))
    spans = []
    for f in windowed:
        if f["rel"] in want:
            arch = R.V0Archive((source or {}).get(f["rel"], f["path"]))
            if arch.size != f["size"]:
                raise SystemExit("%s: archive is %d bytes, the layout says %d" % (f["rel"], arch.size, f["size"]))
            spans.append((f["at"], f["size"], arch, R._KeyCache()))

    def recipe_for(i: int):
        start = i * WINDOW
        for at, size, arch, keys in spans:
            if at <= start < at + size:
                lo = start - at
                hi = min(size, lo + WINDOW)
                tail = min(WINDOW, b_len - start) - (hi - lo)
                return R.window_recipe(arch, arch.a.buf, lo, hi, keys, tail, vorbis=vorbis)
        return None
    return recipe_for


def split_parts(files: list[dict]) -> tuple[list[dict], list[dict]]:
    """(read whole, read as windows)."""
    return ([f for f in files if f["rel"] not in WINDOWED],
            [f for f in files if f["rel"] in WINDOWED])


def lay_out(part: list[dict], table: dict, stream: int, align: int = 1) -> int:
    """Give every file its offset in `stream`'s byte run. Returns the run's length.

    A windowed file is aligned to the window, so a 1 MiB read at a 1 MiB offset is
    always inside one chunk and can be fetched as a plain range. The padding is under
    3 MB across the four archives.
    """
    at = 0
    for f in part:
        if align > 1 and at % align:
            at += align - (at % align)
        f["at"] = at
        table[f["rel"]] = {"size": f["size"], "s": stream, "at": at}
        at += f["size"]
    return at


def cut(part: list[dict], size: int, emit) -> int:
    """Walk the part's byte run and hand it out `size` bytes at a time."""
    buf, n = bytearray(), 0
    at = 0
    for f in part:
        if "at" in f and f["at"] > at:                 # the alignment gap, as zeroes
            buf += b"\0" * (f["at"] - at)
            at = f["at"]
        with open(f["path"], "rb") as fh:
            while True:
                b = fh.read(1 << 20)
                if not b:
                    break
                buf += b
                at += len(b)
                while len(buf) >= size:
                    emit(n, bytes(buf[:size])); n += 1
                    del buf[:size]
    if buf:
        emit(n, bytes(buf)); n += 1
    return n


class WindowPacker:
    """Round 89: a chunk whose windows are each compressed on their own.

    The ranged half shipped raw because a window is a byte range inside a large
    chunk and a range cannot be taken out of a deflate stream. Compressing each
    1 MiB window SEPARATELY keeps both properties: the chunk still holds a whole
    number of windows and still rebuilds to exactly the bytes it used to hold,
    and a single window is still one contiguous range -- just a shorter one.

    What the page needs is the length of each compressed window, in order; every
    offset follows from that. `z` says which of them are really compressed: a
    window of Theora or Vorbis gives back 100.0% of what it is handed, so it is
    stored as it is rather than paying an inflate on every read for nothing.
    """

    def __init__(self, per_chunk: int, key: bytes, out_dir: str, tag: str, gzfn, recipe_for=None):
        self.per_chunk = per_chunk
        self.key = key
        self.out_dir = out_dir
        self.tag = tag
        self.gzfn = gzfn
        # window index -> recipe bytes (recipe.py) for a window of a version-0 archive, or None
        self.recipe_for = recipe_for
        self.lens: list[int] = []          # compressed length of every window, in order
        self.flags: list[str] = []         # '1' where that window really is compressed
        self.chunks = 0
        self._buf = bytearray()
        self._in_chunk = 0
        self._phys = 0                     # where this chunk starts in the stored stream
        self.written = 0

    def add(self, i: int, window: bytes) -> None:
        recipe = self.recipe_for(i) if self.recipe_for else None
        cut = len(window) - (len(window) >> 6)                       # at least 1.6% off
        # a version-0 archive's bytes are XOR noise; its recipe is plain bytes and coded
        # PCM (flag '2', inflated then rebuilt). A window of entries that were already
        # compressed (Ogg, PNG) gains nothing from one and ships as it is, unread.
        packed = self.gzfn(recipe) if recipe is not None else None
        if packed is not None and len(packed) <= cut:
            body, flag = packed, "2"
        else:
            packed = self.gzfn(window)
            body, flag = (packed, "1") if len(packed) <= cut else (window, "0")
        self.lens.append(len(body))
        self.flags.append(flag)
        self._buf += body
        self._in_chunk += 1
        if self._in_chunk == self.per_chunk:
            self.flush()

    def flush(self) -> None:
        if not self._buf:
            return
        body = scramble(bytes(self._buf), self._phys, self.key)
        with open(os.path.join(self.out_dir, "%s%d.bin" % (self.tag, self.chunks)), "wb") as f:
            f.write(body)
        self.written += len(body)
        self._phys += len(self._buf)
        self._buf = bytearray()
        self._in_chunk = 0
        self.chunks += 1


def index_for(dist: str, files: list[dict]) -> list[dict]:
    have = {f["instance"] for f in files if "instance" in f}
    index = json.loads(read(os.path.join(dist, "instance_index.json")).decode("utf-8"))
    return [e for e in index if e["p"] in have]


def _strip_local(node):
    """Anything that names where this was built, gone.

    dist.json records the directories it was assembled from -- the bundle, the
    module, the segs, the web sources -- as absolute paths. Those are useful in
    a build log and have no business in a page served to the public: they carry
    the account name of whoever ran the build. This drops the `sources` block
    and any remaining absolute path, wherever it sits.
    """
    if isinstance(node, dict):
        return {k: _strip_local(v) for k, v in node.items()
                if k not in ("sources", "dir", "root", "cwd", "out")}
    if isinstance(node, list):
        return [_strip_local(v) for v in node]
    if isinstance(node, str) and re.match(r"^(?:[A-Za-z]:[\\/]|[\\/]{1,2}[^\\/])", node):
        return os.path.basename(node.replace("\\", "/").rstrip("/")) or "(path)"
    return node


def manifest_for(dist: str, files: list[dict], slim: bool = True) -> dict:
    try:
        m = json.loads(read(os.path.join(dist, "dist.json")).decode("utf-8"))
    except Exception:
        m = {}
    keep = {f["dist"] for f in files}
    if slim:
        return slim_manifest(_strip_local(m), keep)
    m["files"] = [f for f in (m.get("files") or []) if f.get("path") in keep]
    return _strip_local(m)


def loader_gif_source(html: str):
    """Find only the loader picture's GIF srcset, leaving its static poster alone."""
    picture = re.search(r'<picture\b(?=[^>]*\sid\s*=\s*["\']loader-isaac-picture["\'])'
                        r'[^>]*>.*?</picture\s*>', html, re.I | re.S)
    if picture is None:
        return None
    for source in re.finditer(r'<source\b[^>]*>', html[picture.start():picture.end()], re.I):
        start, end = picture.start() + source.start(), picture.start() + source.end()
        if re.search(r'\stype\s*=\s*(["\'])image/gif\1', html[start:end], re.I):
            return re.compile(r'\ssrcset\s*=\s*(["\'])(.*?)\1', re.I | re.S).search(html, start, end)
    return None


def loader_gif_path(srcset: str, base_dir: str) -> str:
    """Resolve a local GIF or cache its public download outside tracked sources."""
    url = urllib.parse.urlsplit(srcset)
    if url.scheme in ("http", "https"):
        cache = os.path.join(LOADER_GIF_CACHE, hashlib.sha256(srcset.encode("utf-8")).hexdigest() + ".gif")
        if os.path.isfile(cache):
            return cache
        request = urllib.request.Request(srcset, headers={"User-Agent": "Mozilla/5.0",
                                                         "Accept": "image/gif"})
        temporary = None
        try:
            with urllib.request.urlopen(request, timeout=60) as response:
                data = response.read()
            if data[:6] not in (b"GIF87a", b"GIF89a"):
                raise ValueError("response is not a GIF")
            os.makedirs(LOADER_GIF_CACHE, exist_ok=True)
            with tempfile.NamedTemporaryFile(dir=LOADER_GIF_CACHE, suffix=".tmp", delete=False) as f:
                temporary = f.name
                f.write(data)
            os.replace(temporary, cache)
        except (OSError, ValueError) as e:
            raise SystemExit("loader GIF: cannot fetch %s: %s" % (srcset, e)) from e
        finally:
            if temporary and os.path.isfile(temporary):
                os.unlink(temporary)
        return cache
    if url.scheme or url.netloc:
        raise SystemExit("loader GIF: unsupported source %s" % srcset)
    path = os.path.join(base_dir, urllib.parse.unquote(url.path).lstrip("/"))
    if not os.path.isfile(path):
        raise SystemExit("loader GIF: missing local asset %s" % path)
    return path


def page_source(dist: str) -> str:
    html = read(os.path.join(dist, PAGE)).decode("utf-8")
    source = loader_gif_source(html)
    if source is not None and not source.group(2).startswith("data:"):
        data = read(loader_gif_path(source.group(2), dist))
        embedded = "data:image/gif;base64," + base64.b64encode(data).decode("ascii")
        html = html[:source.start(2)] + embedded + html[source.end(2):]
    return html


PROVIDER_JS = r"""
(function () {
  var P = window.__isaacPortableData, S = P.streams;
  var WA = window.WebAssembly !== undefined ? window.WebAssembly : (typeof WebAssembly !== 'undefined' ? WebAssembly : null);
  var hasJSPI = !!(WA && typeof WA.Suspending === 'function' && typeof WA.promising === 'function');
  var isCoopGuest = (function () {
    try {
      var c = new URLSearchParams(location.search).get('coop');
      return !!(c && /^[A-Za-z0-9]{6}$/.test(c.trim()));
    } catch (e) { return false; }
  })();
  var lowRam = (function () {
    try {
      var nav = window.navigator !== undefined ? window.navigator : (typeof navigator !== 'undefined' ? navigator : null);
      var dm = Number(nav && nav.deviceMemory);
      if (dm > 0 && dm <= 2) return true;
      var tier = new URLSearchParams(location.search).get('ISAAC_LOW_RAM');
      if (tier === '0' || tier === '1' || tier === '2') return tier !== '0';
      return (dm > 0 && dm <= 4) || /Android|iPhone|iPad|iPod|Mobile|CrOS/i.test(nav && nav.userAgent || '');
    } catch (e) { return false; }
  })();
  var WIN = 1048576, CACHE_MAX = (lowRam ? 64 : 256) * WIN, AHEAD = lowRam ? 2 : 8, STREAM_WIDTH = lowRam ? 2 : 6;
  function expandTrail(t) {
    if (!t || Array.isArray(t) || !t.d) return t;
    var out = new Array(t.r.length);
    for (var i = 0; i < t.r.length; i++) {
      var e = t.r[i];
      out[i] = e.length === 2 ? [t.d[e[0]], e[1] * WIN, WIN] : [t.d[e[0]], e[1], e[2]];
    }
    return out;
  }
  if (P.trail && !Array.isArray(P.trail)) P.trail = expandTrail(P.trail);
  if (P.runTrail && !Array.isArray(P.runTrail)) P.runTrail = expandTrail(P.runTrail);
  // Whole-read chunks are unwrapped once. Windowed chunks keep their stored,
  // scrambled bytes: only a demanded window is copied, unscrambled and inflated.
  // Stream A chunks belonging solely to boot.wasm stay compressed in `deferred`
  // until streamed one by one into WebAssembly.compileStreaming (R35 #33/#34).
  var cache = new Map(), cacheBytes = 0, flight = new Map();
  var deferred = new Map(), rawFlight = new Map();
  var inline = P.blobs || null, ranges = true;
  var prefetchWanted = false, prefetchStarted = false, rangesReady = false;
  var readOnce = Object.create(null), headLeft = Object.create(null), evicted = [];
  var unread = new Map(), waiting = [];
  function wake() {
    var w = waiting; waiting = [];
    for (var j = 0; j < w.length; j++) w[j]();
  }
  function markRead(k) { if (unread.delete(k)) wake(); }
  function forget(k) {
    var old = cache.get(k);
    if (old) { cacheBytes -= old.length; cache.delete(k); }
    delete readOnce[k];
    markRead(k);
  }
  function evict(k) {
    if (evicted.length < 64) {
      evicted.push(k + (readOnce[k] ? ' read' : headLeft[k] ? ' trail' : ' other')
        + ' @' + (window.isaacFrame || 0));
    }
    forget(k);
  }
  function trim() {
    while (cacheBytes > CACHE_MAX && cache.size > 1) {
      var victim = null;
      for (var k of cache.keys()) if (readOnce[k]) { victim = k; break; }
      // Do not sacrifice the unconsumed engine to archive lookahead.
      if (victim === null) {
        for (var k of cache.keys()) if (!S[Number(k.split(':')[0])].gz) { victim = k; break; }
      }
      if (victim === null) victim = cache.keys().next().value;
      evict(victim);
    }
  }
  function remember(key, u) {
    var old = cache.get(key);
    if (old) { cache.delete(key); cacheBytes -= old.length; }
    cache.set(key, u); cacheBytes += u.length;
    trim();
    return u;
  }
  function touch(key) {
    var v = cache.get(key);
    if (v !== undefined) { cache.delete(key); cache.set(key, v); }
    return v;
  }
  function wasRead(k) {
    if (cache.has(k)) readOnce[k] = 1;
    delete headLeft[k];
    markRead(k);
  }
  var KEY = P.key ? (function () {
    var b = atob(P.key), a = new Uint8Array(b.length);
    for (var i = 0; i < b.length; i++) a[i] = b.charCodeAt(i);
    return a;
  })() : null;
  function unscramble(bytes, pos) {
    if (!KEY) return bytes;
    for (var i = 0; i < bytes.length; i++) {
      var at = pos + i;
      bytes[i] ^= KEY[at & 255] ^ ((at >> 8) & 255);
    }
    return bytes;
  }
  function count(s) { return S[s].stored.length; }
  function chunkLen(s, i) { return S[s].stored[i]; }
  function logicalLen(s, i) {
    var st = S[s];
    return st.bytes ? Math.min(st.size, Math.max(0, st.bytes - i * st.size)) : 0;
  }
  function detach(u) {
    try {
      if (u && u.buffer && typeof u.buffer.transfer === 'function'
          && u.byteOffset === 0 && u.byteLength === u.buffer.byteLength) {
        u.buffer.transfer(0);
      }
    } catch (e) { /* already detached or non-transferable */ }
  }
  function name(s, i, windowRange) {
    var v = S[s].v && S[s].v[i];
    var url = (S[s].base || P.base) + '/' + S[s].tag + i + '.bin' + (v ? '?v=' + v : '');
    // Keep immutable range identities separate in Chromium's HTTP cache.
    return windowRange ? url + (v ? '&' : '?') + 'w=' + windowRange.from + '-' + windowRange.to : url;
  }
  function canonical(url) {
    var u = new URL(url, location.href);
    u.hash = ''; u.searchParams.delete('w');
    return u.href;
  }
  var downloads = [], byURL = new Map(), received = 0, total = 0, chunks = 0;
  var bootReceived = 0, bootTotal = 0;
  var loaded = Object.create(null), loadedN = 0;
  for (var s = 0; s < S.length; s++) {
    downloads[s] = [];
    for (var i = 0; i < count(s); i++) {
      var d = { s: s, i: i, size: chunkLen(s, i), received: 0, spans: [] };
      downloads[s][i] = d;
      total += d.size; chunks++;
      if (S[s].gz) bootTotal += d.size;
      if (P.base) byURL.set(canonical(name(s, i)), d);
      else { d.received = d.size; loaded[s + ':' + i] = 1; loadedN++; }
    }
  }
  if (!P.base) received = total;
  function progress(scope) {
    if (!P.base && scope === 'boot') return { received: 0, total: 0 };
    return scope === 'boot'
      ? { received: bootReceived, total: bootTotal }
      : { received: received, total: total };
  }
  function note(d) {
    var k = d.s + ':' + d.i;
    if (loaded[k] || d.received !== d.size) return;
    loaded[k] = 1; loadedN++;
    if (P.onChunk) { try { P.onChunk(loadedN, chunks); } catch (e) { /* decoration */ } }
  }
  // Union stored-byte intervals, including failed attempts' received prefixes.
  // A retry or a worker's overlapping range cannot count the same bytes twice.
  function record(d, from, to, complete) {
    if (!d || !Number.isSafeInteger(from) || !Number.isSafeInteger(to)
        || from < 0 || to <= from || to > d.size) return;
    var spans = d.spans, a = 0, b, added = to - from;
    while (a < spans.length && spans[a][1] < from) a++;
    b = a;
    while (b < spans.length && spans[b][0] <= to) {
      added -= Math.max(0, Math.min(to, spans[b][1]) - Math.max(from, spans[b][0]));
      from = Math.min(from, spans[b][0]); to = Math.max(to, spans[b][1]);
      b++;
    }
    spans.splice(a, b - a, [from, to]);
    if (added) {
      d.received += added; received += added;
      if (S[d.s].gz) bootReceived += added;
      if (P.onProgress) { try { P.onProgress(progress()); } catch (e) { /* decoration */ } }
    }
    if (complete) note(d);
  }
  function recordDownload(url, from, to) {
    var d;
    try { d = byURL.get(canonical(url)); } catch (e) { return; }
    record(d, from, to, true);
  }
  function lengthHeader(r, size) {
    var h = r.headers.get('content-length');
    return h === null || (/^\d+$/.test(h) && Number(h) === size);
  }
  function wholeHeader(r, size) {
    // Fetch exposes decoded bytes, but encoded responses retain their wire length.
    var encoding = (r.headers.get('content-encoding') || 'identity').trim().toLowerCase();
    return r.status === 200 && !r.headers.get('content-range')
      && (encoding !== 'identity' || lengthHeader(r, size));
  }
  function rangeHeader(r, from, to, size) {
    var m = /^bytes (\d+)-(\d+)\/(\d+)$/.exec(r.headers.get('content-range') || '');
    return r.status === 206 && m && Number(m[1]) === from && Number(m[2]) === to - 1
      && Number(m[3]) === size && lengthHeader(r, to - from);
  }
  async function discard(r) {
    if (!r.body) return;
    try { await r.body.cancel(); } catch (e) { /* retain the original response error */ }
  }
  async function body(r, s, i, from, size) {
    var d = downloads[s][i], u, n = 0;
    if (r.body && r.body.getReader) {
      var reader = r.body.getReader();
      u = new Uint8Array(size);
      try {
        for (;;) {
          var part = await reader.read();
          if (part.done) break;
          if (n + part.value.length > size) throw new Error('piece ' + s + ':' + i + ': wrong body length');
          u.set(part.value, n); n += part.value.length;
          // Do not claim the entire response until EOF validates its length.
          if (n < size) record(d, from, from + n, false);
        }
      } catch (e) {
        try { await reader.cancel(); } catch (ignored) { /* the failed stream is already closed */ }
        throw e;
      } finally { reader.releaseLock(); }
    } else {
      u = new Uint8Array(await r.arrayBuffer()); n = u.length;
    }
    if (n !== size) throw new Error('piece ' + s + ':' + i + ': wrong body length');
    record(d, from, from + size, true);
    return u;
  }
  function decode(b) {
    return (typeof Uint8Array.fromBase64 === 'function')
      ? Uint8Array.fromBase64(b)
      : (function () { var s = atob(b), a = new Uint8Array(s.length); for (var k = 0; k < s.length; k++) a[k] = s.charCodeAt(k); return a; })();
  }
  function span(s, a, b) {
    var st = S[s], parts = [], o = 0;
    for (var pos = a; pos < b;) {
      var i = Math.floor(pos / st.size), within = pos % st.size;
      var take = Math.min(st.size - within, b - pos);
      if (st.wl) take = Math.min(take, st.win - within % st.win);
      parts.push({ s: s, i: i, within: within, take: take, at: o });
      o += take; pos += take;
    }
    return parts;
  }
  function packed(s, i) {
    if (!S[s].gz) return false;
    return S[s].z ? S[s].z.charAt(i) === '1' : true;
  }
  var wasmOnly = Object.create(null);
  (function () {
    var bw = P.files && P.files['boot.wasm'];
    if (!bw || !S[bw.s] || !S[bw.s].gz) return;
    var st = S[bw.s], names = Object.keys(P.files);
    for (var i = 0; i < count(bw.s); i++) {
      if (!packed(bw.s, i)) continue;
      var lo = i * st.size, hi = lo + logicalLen(bw.s, i);
      if (hi <= lo || bw.at > lo || bw.at + bw.size < hi) continue;
      var solo = true;
      for (var j = 0; j < names.length; j++) {
        if (names[j] === 'boot.wasm') continue;
        var g = P.files[names[j]];
        if (g.s === bw.s && g.at < hi && g.at + g.size > lo) { solo = false; break; }
      }
      if (solo) wasmOnly[bw.s + ':' + i] = 1;
    }
  })();
  var WOFF = [];
  function woff(s) {
    if (WOFF[s]) return WOFF[s];
    var wl = S[s].wl, a = new Array(wl.length + 1);
    a[0] = 0;
    for (var k = 0; k < wl.length; k++) a[k + 1] = a[k] + wl[k];
    WOFF[s] = a;
    return a;
  }
  function perChunk(s) { return S[s].size / S[s].win; }
  // Fed into the stream's writer and read back chunk by chunk. `new Response(readable)
  // .arrayBuffer()` here left a native copy of every inflated window and chunk in the
  // renderer that no garbage collection ever freed: 199 calls, 197 MB of the renderer's
  // buffer partition by frame 150 (memory-infra; .scratch/mobile-ui/api-bytes.mjs).
  async function inflate(bytes, expectedSize, freeInput) {
    var ds = new DecompressionStream('gzip'), w = ds.writable.getWriter();
    var wp = w.write(bytes).catch(function () { /* the readable side reports it */ });
    var cp = w.close().catch(function () { /* the readable side reports it */ });
    var out = await drain(ds.readable, expectedSize);
    await wp; await cp;
    if (freeInput) detach(bytes);
    return out;
  }
  async function drain(readable, expectedSize) {
    var rd = readable.getReader();
    if (expectedSize > 0) {
      var out = new Uint8Array(expectedSize), o = 0, extra = null;
      for (;;) {
        var c = await rd.read();
        if (c.done) break;
        var v = c.value;
        if (!extra && o + v.length <= expectedSize) {
          out.set(v, o); o += v.length;
        } else {
          if (!extra) extra = [o ? out.subarray(0, o) : new Uint8Array(0)];
          extra.push(v); o += v.length;
        }
      }
      if (!extra) return o === expectedSize ? out : out.slice(0, o);
      var big = new Uint8Array(o), p = 0;
      for (var j = 0; j < extra.length; j++) { big.set(extra[j], p); p += extra[j].length; }
      return big;
    }
    var parts = [], n = 0;
    for (;;) {
      var c2 = await rd.read();
      if (c2.done) break;
      parts.push(c2.value); n += c2.value.length;
    }
    if (parts.length === 1) return parts[0];
    var flat = new Uint8Array(n), q = 0;
    for (var i = 0; i < parts.length; i++) { flat.set(parts[i], q); q += parts[i].length; }
    return flat;
  }
  async function window1(s, k, stored) {
    var z = S[s].wz.charAt(k);
    // '2': a recipe (recipe.js) -- inflated, then rebuilt into the archive's own bytes
    if (z === '2') return isaacRecipeDecode(await inflate(stored));
    if (z === '1') {
      var wlen = S[s].bytes ? Math.min(S[s].win, Math.max(0, S[s].bytes - k * S[s].win)) : 0;
      return await inflate(stored, wlen, false);
    }
    return stored;
  }
  async function unpackWhole(s, i, raw) {
    if (S[s].wl) return raw;
    unscramble(raw, i * S[s].size);
    return packed(s, i) ? await inflate(raw, logicalLen(s, i), true) : raw;
  }
  var JSDELIVR_RE = /^https:\/\/cdn\.jsdelivr\.net\/gh\/([^/]+)\/([^@]+)@([^/]+)\/([^?#]+)(.*)$/i;
  var JSDELIVR_HOSTS = ['cdn.jsdelivr.net', 'fastly.jsdelivr.net', 'testingcf.jsdelivr.net', 'gcore.jsdelivr.net'];
  var preferredMirror = 0;
  function cdnCandidates(url) {
    var m = JSDELIVR_RE.exec(url);
    if (!m) return [url];
    var out = [];
    for (var k = 0; k < JSDELIVR_HOSTS.length; k++) {
      out.push('https://' + JSDELIVR_HOSTS[k] + '/gh/' + m[1] + '/' + m[2] + '@' + m[3] + '/' + m[4] + m[5]);
    }
    out.push('https://raw.githubusercontent.com/' + m[1] + '/' + m[2] + '/' + m[3] + '/' + m[4]);
    if (preferredMirror > 0 && preferredMirror < out.length) {
      var pref = out.splice(preferredMirror, 1)[0];
      out.unshift(pref);
    }
    return out;
  }
  async function fetchRaw(s, i) {
    var baseUrl = name(s, i), urls = cdnCandidates(baseUrl), size = chunkLen(s, i), lastErr = null;
    for (var k = 0; k < urls.length; k++) {
      var u = urls[k], r;
      try {
        r = await fetch(u);
      } catch (e) {
        lastErr = e;
        if (k + 1 < urls.length) continue;
        throw e;
      }
      if (!r.ok) {
        await discard(r);
        lastErr = new Error('piece ' + s + ':' + i + ': HTTP ' + r.status);
        if (k + 1 < urls.length) continue;
        throw lastErr;
      }
      if (!wholeHeader(r, size)) {
        await discard(r);
        lastErr = new Error('piece ' + s + ':' + i + ': invalid whole response');
        if (k + 1 < urls.length) continue;
        throw lastErr;
      }
      try {
        var bytes = await body(r, s, i, 0, size);
        if (urls.length > 1 && u !== baseUrl) {
          // Map winning URL back to its canonical index (0..4) for subsequent chunks.
          for (var j = 0; j < JSDELIVR_HOSTS.length; j++) {
            if (u.indexOf('https://' + JSDELIVR_HOSTS[j] + '/') === 0) { preferredMirror = j; break; }
          }
          if (u.indexOf('https://raw.githubusercontent.com/') === 0) preferredMirror = JSDELIVR_HOSTS.length;
        }
        return bytes;
      } catch (e) {
        lastErr = e;
        if (k + 1 < urls.length) continue;
        throw e;
      }
    }
    throw lastErr || new Error('piece ' + s + ':' + i + ': download failed');
  }
  function pieceRaw(s, i) {
    var key = s + ':' + i, hit = deferred.get(key);
    if (hit) return Promise.resolve(hit);
    var pr = rawFlight.get(key);
    if (!pr) {
      pr = fetchRaw(s, i).then(function (u) {
        rawFlight.delete(key); deferred.set(key, u); return u;
      }, function (e) { rawFlight.delete(key); throw e; });
      rawFlight.set(key, pr);
    }
    return pr;
  }
  async function takeRaw(s, i) {
    var key = s + ':' + i, hit = deferred.get(key);
    if (hit) { deferred.delete(key); return hit; }
    var raw = await pieceRaw(s, i);
    if (deferred.get(key) === raw) { deferred.delete(key); return raw; }
    return raw.slice();
  }
  function piece(s, i, pre) {
    var key = s + ':' + i, hit = touch(key);
    if (hit) { if (!pre) wasRead(key); return Promise.resolve(hit); }
    var pr = flight.get(key);
    if (!pr) {
      pr = piece1(s, i).then(function (u) { flight.delete(key); return u; },
                             function (e) { flight.delete(key); throw e; });
      flight.set(key, pr);
    }
    return pre ? pr : pr.then(function (u) { wasRead(key); return u; });
  }
  async function piece1(s, i) {
    var key = s + ':' + i;
    var raw = (deferred.has(key) || rawFlight.has(key)) ? await takeRaw(s, i) : await fetchRaw(s, i);
    return remember(key, await unpackWhole(s, i, raw));
  }
  function inWindow(p) {
    var st = S[p.s];
    if (!st.wl) return null;
    var k = p.i * perChunk(p.s) + Math.floor(p.within / st.win);
    var at = p.within % st.win;
    if (at + p.take > st.win) return null;
    var off = woff(p.s), base = off[p.i * perChunk(p.s)];
    return { k: k, at: at, from: off[k] - base, to: off[k + 1] - base - 1, abs: off[k] };
  }
  async function slicePiece(p, u) {
    var w = inWindow(p);
    if (!w) return u.subarray(p.within, p.within + p.take);
    var stored = u.subarray(w.from, w.to + 1);
    // Unscrambling a shared subarray would corrupt every subsequent read.
    if (KEY) stored = unscramble(stored.slice(), w.abs);
    var win = await window1(p.s, w.k, stored);
    return win.subarray(w.at, w.at + p.take);
  }
  async function ranged(p) {
    var key = p.s + ':' + p.i;
    if (!ranges || cache.has(key) || flight.has(key)) return slicePiece(p, await piece(p.s, p.i));
    var w = inWindow(p), cut = w || { from: p.within, to: p.within + p.take - 1 };
    var r = await fetch(name(p.s, p.i, cut), { headers: { Range: 'bytes=' + cut.from + '-' + cut.to } });
    if (!r.ok) {
      await discard(r);
      throw new Error('range ' + key + ': HTTP ' + r.status);
    }
    var u, whole = false;
    try {
      if (rangeHeader(r, cut.from, cut.to + 1, chunkLen(p.s, p.i))) {
        u = await body(r, p.s, p.i, cut.from, cut.to - cut.from + 1);
      } else if (wholeHeader(r, chunkLen(p.s, p.i))) {
        u = await body(r, p.s, p.i, 0, chunkLen(p.s, p.i)); whole = true;
      } else await discard(r);
    } catch (e) { /* a short or failed range must not poison the whole-chunk cache */ }
    if (!u || whole) {
      ranges = false;
      if (whole) {
        u = remember(key, await unpackWhole(p.s, p.i, u));
        wasRead(key);
        return slicePiece(p, u);
      }
      return slicePiece(p, await piece(p.s, p.i));
    }
    unscramble(u, w ? w.abs : p.i * S[p.s].size + p.within);
    if (!w) return u;
    var win = await window1(p.s, w.k, u);
    return win.subarray(w.at, w.at + p.take);
  }
  async function gather(parts) {
    var total = parts.reduce(function (n, p) { return n + p.take; }, 0);
    var out = new Uint8Array(total), next = 0;
    async function worker() {
      for (;;) {
        var k = next++;
        if (k >= parts.length) return;
        var p = parts[k];
        var bytes = S[p.s].gz ? await slicePiece(p, await piece(p.s, p.i)) : await ranged(p);
        if (bytes.length !== p.take) throw new Error('piece ' + p.s + ':' + p.i + ': short decoded read');
        out.set(bytes, p.at);
      }
    }
    var crew = [];
    for (var w = 0; w < Math.min(6, parts.length); w++) crew.push(worker());
    await Promise.all(crew);
    return out;
  }
  function locate(rel, off, len) {
    var f = P.files[rel];
    if (!f) return null;
    var end = len ? Math.min(off + len, f.size) : f.size;
    return span(f.s, f.at + off, f.at + end);
  }
  // This CDN has returned inconsistent, four-byte-short ranges even after a
  // successful probe. Whole immutable chunks are reliable there.
  var NO_RANGES = /(^|\.)jsdelivr\.net$/i;
  function hostOf(u) {
    try { return new URL(u, location.href).hostname; } catch (e) { return ''; }
  }
  async function probeRanges() {
    if (new URLSearchParams(location.search).get('noranges') === '1') {
      ranges = false; P.rangesWhy = 'ranges turned off by ?noranges=1'; return false;
    }
    var b = S.findIndex(function (st) { return !st.gz && st.stored.length; });
    if (b < 0) return ranges;
    if (NO_RANGES.test(hostOf(S[b].base || P.base))) {
      ranges = false;
      P.rangesWhy = 'this CDN answers ranges four bytes short, and not every time (rounds 84, 89d)';
      return false;
    }
    var n = count(b), picks = [0, Math.floor(n / 3), Math.floor((2 * n) / 3), n - 1]
      .filter(function (v, i, a) { return v >= 0 && v < n && a.indexOf(v) === i; });
    var failures = new Array(picks.length);
    var checked = await Promise.all(picks.map(async function (i, k) {
      try {
        var size = chunkLen(b, i), r = await fetch(name(b, i), { headers: { Range: 'bytes=0-1023' } });
        if (!rangeHeader(r, 0, 1024, size)) {
          await discard(r);
          throw new Error('invalid first range response');
        }
        var head = await body(r, b, i, 0, 1024);
        var r2 = await fetch(name(b, i), { headers: { Range: 'bytes=512-1535' } });
        if (!rangeHeader(r2, 512, 1536, size)) {
          await discard(r2);
          throw new Error('invalid overlapping range response');
        }
        var mid = await body(r2, b, i, 512, 1024);
        for (var q = 0; q < 512; q++) {
          if (mid[q] !== head[512 + q]) throw new Error('two ranges over the same bytes disagree at ' + (512 + q));
        }
        return true;
      } catch (e) { failures[k] = 'chunk ' + i + ': ' + (e.message || String(e)); return false; }
    }));
    ranges = checked.every(function (ok) { return ok; });
    if (!ranges) P.rangesWhy = failures.find(function (why) { return why; });
    return ranges;
  }
  async function room(key) {
    while (unread.size >= AHEAD) {
      await new Promise(function (res) {
        var done = false, timer;
        var go = function () {
          if (done) return;
          done = true; clearTimeout(timer);
          var at = waiting.indexOf(go);
          if (at >= 0) waiting.splice(at, 1);
          res();
        };
        waiting.push(go);
        // fetchList wakes us on completion or failure, and markRead wakes
        // us on demand. Pending slots alone have nothing we can evict.
        var evictable = false;
        for (var ready of unread.values()) if (ready) { evictable = true; break; }
        if (!evictable) return;
        timer = setTimeout(function () {
          // An old trail can name chunks this run never reads. Reclaim one
          // completed speculative chunk, never a pending demand, to keep going.
          for (var entry of unread) if (entry[1]) { evict(entry[0]); break; }
          go();
        }, 1000);
      });
    }
    if (!loaded[key]) unread.set(key, false);
  }
  async function fetchList(jobs, width, paced) {
    var next = 0;
    async function worker() {
      for (;;) {
        var k = next++;
        if (k >= jobs.length) return;
        var s = jobs[k][0], i = jobs[k][1], key = s + ':' + i;
        if (loaded[key]) continue;
        if (paced) await room(key);
        if (loaded[key]) { markRead(key); continue; }
        try {
          if (wasmOnly[key]) await pieceRaw(s, i);
          else await piece(s, i, true);
          if (unread.has(key)) { unread.set(key, true); wake(); }
        } catch (e) { markRead(key); /* a later demand retries the cleared flight */ }
      }
    }
    var crew = [];
    for (var w = 0; w < Math.min(width, jobs.length); w++) crew.push(worker());
    await Promise.all(crew);
  }
  function prefetchAll() {
    var jobs = [], seen = Object.create(null), trail = P.trail || [], trailN = 0;
    function add(s, i, fromTrail) {
      var key = s + ':' + i;
      if (seen[key] || S[s].gz || S[s].size <= WIN || i >= count(s)) return;
      seen[key] = 1; jobs.push([s, i]);
      if (fromTrail) { headLeft[key] = 1; trailN++; }
    }
    for (var j = 0; j < trail.length; j++) {
      var f = P.files[trail[j][0]];
      if (!f) continue;
      var a = f.at + trail[j][1], b = a + trail[j][2] - 1;
      for (var i = Math.floor(a / S[f.s].size); i <= Math.floor(b / S[f.s].size); i++) add(f.s, i, true);
    }
    for (var s = 0; s < S.length; s++) for (var i = 0; i < count(s); i++) add(s, i, false);
    P.prefetch = { head: trailN, rest: jobs.length - trailN, of: jobs.length };
    // Observed inside fetchList; failed prefetches remain retryable by demands.
    fetchList(jobs, STREAM_WIDTH, true);
  }
  // After the boot (boot_web calls this at frame 600) the whole-read chunks have done
  // their work -- the engine compiled, the image placed, the archives copied into the
  // engine's file system -- yet stayed cached: 72 MB of a 76 MB stream A, all session.
  // The small files the page and the engine still read later (page-assets, scripts,
  // loose resources: 2.4 MB) are copied out and kept; the chunks go. Anything else read
  // later fetches its chunk again.
  var kept = Object.create(null), KEEP_MAX = WIN;
  function release() {
    var names = Object.keys(P.files), n = 0, freed = 0;
    for (var j = 0; j < names.length; j++) {
      var f = P.files[names[j]];
      if (!S[f.s].gz || f.size > KEEP_MAX || kept[names[j]]) continue;
      var parts = span(f.s, f.at, f.at + f.size), out = new Uint8Array(f.size), ok = true;
      for (var q = 0; q < parts.length; q++) {
        var u = cache.get(parts[q].s + ':' + parts[q].i);
        if (!u) { ok = false; break; }
        out.set(u.subarray(parts[q].within, parts[q].within + parts[q].take), parts[q].at);
      }
      if (ok) { kept[names[j]] = out; n++; }
    }
    var keys = Array.from(cache.keys());
    for (var k = 0; k < keys.length; k++) {
      if (!S[Number(keys[k].split(':')[0])].gz) continue;
      var buf = cache.get(keys[k]);
      freed += buf.length;
      forget(keys[k]);
      detach(buf);
    }
    deferred.forEach(function (u) { freed += u.length; detach(u); });
    deferred.clear();
    return { kept: n, freed: freed };
  }
  function startPrefetch() {
    if (!P.base || !hasJSPI || isCoopGuest) return false;
    prefetchWanted = true;
    if (!rangesReady || ranges || prefetchStarted) return false;
    prefetchStarted = true;
    prefetchAll();
    return true;
  }
  function streamFor(rel) {
    if (!P.base || typeof ReadableStream !== 'function') return null;
    if (window.isaacPortable) window.isaacPortable.lastStreamError = null;
    if (kept[rel]) {
      var kbuf = kept[rel].slice(), sent = false;
      return new ReadableStream({
        pull: function (c) { if (sent) c.close(); else { sent = true; c.enqueue(kbuf); } }
      });
    }
    var parts = locate(rel, 0, 0);
    if (!parts || !parts.length) return null;
    var idx = 0;
    return new ReadableStream({
      async pull(controller) {
        try {
          if (idx >= parts.length) { controller.close(); return; }
          var p = parts[idx++], key = p.s + ':' + p.i, bytes;
          if (S[p.s].gz) {
            if (wasmOnly[key] && !cache.has(key) && p.within === 0 && p.take === logicalLen(p.s, p.i)) {
              var raw = await takeRaw(p.s, p.i);
              unscramble(raw, p.i * S[p.s].size);
              bytes = packed(p.s, p.i) ? await inflate(raw, p.take, true) : raw;
              markRead(key);
            } else {
              bytes = await slicePiece(p, await piece(p.s, p.i));
            }
          } else {
            bytes = await ranged(p);
          }
          if (bytes.length !== p.take) throw new Error('piece ' + p.s + ':' + p.i + ': short decoded read');
          controller.enqueue(bytes);
        } catch (e) {
          if (window.isaacPortable) window.isaacPortable.lastStreamError = (e && e.message) ? e.message : String(e);
          throw e;
        }
      }
    });
  }
  function keptBytes(rel, off, len) {
    var u = kept[rel];
    if (!u) return null;
    return Promise.resolve(u.slice(off, len ? Math.min(off + len, u.length) : u.length));
  }
  window.isaacPortable = {
    release: release,
    // The initial Stream A fetch predates the Wasm reservation. Apply any
    // escalation before the page starts speculative archive reads.
    setLowRamTier: function (tier) {
      if (lowRam || !(tier >= 1)) return;
      lowRam = true; CACHE_MAX = 64 * WIN; AHEAD = 2; STREAM_WIDTH = 2;
      trim();
    },
    startPrefetch: startPrefetch,
    streamFor: streamFor,
    lastStreamError: null,
    manifest: P.manifest,
    index: P.index,
    trail: P.trail || null,
    status: P.status,
    ready: (async function () {
      if (!P.base || !hasJSPI || isCoopGuest) return ranges;
      var required = [];
      for (var s = 0; s < S.length; s++) {
        if (!S[s].gz) continue;
        for (var i = 0; i < count(s); i++) required.push([s, i]);
      }
      fetchList(required, lowRam ? STREAM_WIDTH : 4);
      await probeRanges();
      rangesReady = true;
      if (!ranges && prefetchWanted && !prefetchStarted) {
        prefetchStarted = true;
        prefetchAll();
      }
      return ranges;
    })(),
    ranges: function () { return ranges; },
    prefetch: function () { return P.prefetch || null; },
    key: KEY,
    chunks: chunks,
    rangesWhy: function () { return P.rangesWhy || null; },
    loaded: function () { return loadedN; },
    progress: progress,
    recordDownload: recordDownload,
    cache: function () {
      return { mb: Math.round(cacheBytes / WIN), n: cache.size, maxMB: Math.round(CACHE_MAX / WIN),
               trailUnread: Object.keys(headLeft).length, evicted: evicted.slice() };
    },
    urlFor: P.base ? function (rel, off, len) {
      if (!len || !ranges) return null;
      var parts = locate(rel, off, len);
      if (!parts || parts.length !== 1) return null;
      var p = parts[0];
      if (S[p.s].gz) return null;
      if (S[p.s].wl) {
        var w = P.workerWindows ? inWindow(p) : null;
        if (!w) return null;
        return name(p.s, p.i, w) + '#w=' + w.from + '-' + w.to + '@' + w.abs
          + '!' + (+S[p.s].wz.charAt(w.k) || 0) + '*' + w.at + '-' + p.take;
      }
      var rawRange = { from: p.within, to: p.within + p.take - 1 };
      return name(p.s, p.i, rawRange) + '#r=' + rawRange.from + '-' + rawRange.to
        + '@' + (p.i * S[p.s].size + p.within) + '!' + chunkLen(p.s, p.i);
    } : null,
    bytesFor: P.base
      ? function (rel, off, len) { var p = keptBytes(rel, off, len) || locate(rel, off, len); return p && p.then ? p : p ? gather(p) : null; }
      : function (rel, off, len) {
          var parts = locate(rel, off, len);
          if (!parts) return null;
          var total = parts.reduce(function (n, q) { return n + q.take; }, 0);
          var out = new Uint8Array(total);
          for (var k = 0; k < parts.length; k++) {
            var q = parts[k], key = q.s + ':' + q.i, u = touch(key);
            if (!u) u = remember(key, decode(inline[S[q.s].first + q.i]));
            wasRead(key);
            out.set(u.subarray(q.within, q.within + q.take), q.at);
          }
          return out;
        },
  };
})();
"""

MODULE_LOADER_JS = r"""
(function () {
  // The page's modules import each other by relative path. Inline, each one is a
  // blob URL, and a blob's imports do not resolve relative to the page -- so the
  // sources are rewritten to import from the map before they are turned into blobs.
  var src = window.__isaacModules, url = {};
  var order = ['boot.mjs', 'gamepad.mjs', 'menu_overlay.mjs', 'zip.mjs', 'mod_browser.mjs', 'mods.mjs', 'touch_input.mjs', 'touch_game.mjs', 'touch_keyboard.mjs', 'touch_controls.mjs', 'coop.mjs', 'coop_menu.mjs', 'boot_web.mjs', 'play.mjs'];
  for (var i = 0; i < order.length; i++) {
    var name = order[i];
    var text = src[name].replace(/(["'])\.\/([A-Za-z0-9_.-]+\.mjs)\1/g, function (_m, _q, dep) {
      return JSON.stringify(url[dep] || './' + dep);
    });
    url[name] = URL.createObjectURL(new Blob([text], { type: 'text/javascript' }));
  }
  var s = document.createElement('script');
  s.type = 'module';
  s.src = url['play.mjs'];
  document.body.appendChild(s);
})();
"""


def inject(html: str, head: str) -> str:
    i = html.index('<script type="module"')
    return html[:i] + head + "\n" + html[i:]


def inject_at_end(html: str, tail: str) -> str:
    i = html.rindex("</body>")
    return html[:i] + tail + "\n" + html[i:]


def cmd_chunks(args) -> int:
    # The trail orders bounded background archive prefetch ahead of likely reads.
    has_trail = os.path.isfile(os.path.join(args.dist, "boot-trail.json"))
    if not has_trail and not args.no_trail:
        raise SystemExit("%s has no boot-trail.json: rebuild it with ship.py (which ships "
                         "scripts/recomp/assets/boot-trail.json by default), or pass --no-trail "
                         "to build a page without trail-directed prefetch" % args.dist)
    files = plan(args.dist, set(args.skip or []))
    whole, windowed = split_parts(files)
    table = {}
    a_len = lay_out(whole, table, 0)
    b_len = lay_out(windowed, table, 1, WINDOW)
    out_dir = os.path.abspath(args.out)
    data_dir = os.path.join(out_dir, "c")
    os.makedirs(data_dir, exist_ok=True)
    if not args.html_only:
        for old in os.listdir(data_dir):
            os.remove(os.path.join(data_dir, old))

    # part A is fetched whole, so its pieces may be gzipped; part B is read by
    # range, so its chunks stay raw. The counts land on `--chunks` between them.
    a_pieces = max(1, min(max(1, args.chunks // 4), 4))
    b_pieces = max(1, args.chunks - a_pieces)
    a_size = ((a_len + a_pieces - 1) // a_pieces + MIB - 1) // MIB * MIB
    b_size = ((b_len + b_pieces - 1) // b_pieces + WINDOW - 1) // WINDOW * WINDOW
    if args.part_mib:
        # Round 78: cut part B to a fixed size instead of to a file count. At 1 the
        # chunk IS the window, so nothing is ever fetched by range and a host whose
        # ranges cannot be trusted -- jsDelivr answers them with the wrong bytes --
        # costs nothing extra. The price is a lot of files.
        b_size = max(WINDOW, args.part_mib * MIB // WINDOW * WINDOW)
    # Round 89: a chunk that IS one window can be compressed, because the reader
    # takes it whole and never asks for a range inside it. That is worth 19.3 MB
    # over the ranged half -- the archives are deflate inside, but the windows
    # still hold 5% they never had a chance to remove, and the engine's own
    # inflate is not involved: this layer is unwrapped before the engine sees a
    # byte. It is only offered when the chunk is exactly a window, because a
    # bigger compressed chunk could not be entered at an offset.
    # The chunk keeps its size and its logical contents; only the way it is
    # stored changes, so the file count does not move.
    b_wingz = bool(args.window_gz)
    if getattr(args, "recipe", None) and not b_wingz:
        raise SystemExit("--recipe ships windows of their own, so it needs --window-gz (--part-mib 1)")
    b_gz = False
    written = [0]

    # Round 80: the seed is the two stream lengths, so a build that adds one file
    # to part A re-scrambles part B as well -- half a gigabyte of chunks that
    # differ only in their keystream. --key-b64 takes the key off an earlier
    # build's page instead: part B is then byte for byte what is already
    # uploaded, and only the chunks whose contents really moved need sending
    # again. `chunks --key-of <index.html>` reads it out of one.
    if args.plain:
        key = b""
    elif args.key_b64:
        key = base64.b64decode(args.key_b64)
        if len(key) != 256:
            raise SystemExit("--key-b64: expected 256 bytes, got %d" % len(key))
    else:
        key = keystream_key(
            ("isaac-portable/%d/%d/%d" % (a_len, b_len, args.chunks)).encode("ascii"))

    # Round 88: zopfli emits a gzip stream any decoder reads -- the page still
    # calls DecompressionStream('gzip') and nothing about the runtime changes --
    # it just spends much longer choosing the encoding. Measured on the module,
    # the largest thing in part A: 10.98 -> 10.55 MB, 3.9%, for 282 s. Across
    # part A that is ~0.55 MB for about six minutes of build, which is why it is
    # a flag and not the default.
    def _gzip_fast(b):
        return gzip.compress(b, 9, mtime=0)

    def _gzip_a(b):
        if not args.zopfli:
            return gzip.compress(b, 9, mtime=0)
        try:
            import zopfli.gzip
        except ImportError:
            raise SystemExit("--zopfli needs the zopfli package (pip install zopfli)")
        return zopfli.gzip.compress(b, numiterations=getattr(args, "zopfli_iters", 15))

    # Round 89: which chunks of a compressed stream actually ARE compressed. A
    # window of Theora or Vorbis gives back 100.0% of what it is handed, so
    # compressing it buys nothing and costs an inflate on every read of it --
    # about 150 MB of the payload is exactly that. Such a window is stored raw
    # and marked here, rather than sniffed at read time: a raw window can begin
    # with the gzip magic by chance, and 522 windows make that a 1-in-125 bet.
    zflag = {}

    def emit_for(tag, gz, size, gzfn=_gzip_fast):
        def emit(i, b):
            body = b
            if gz:
                packed = gzfn(b)
                if len(packed) <= len(b) - (len(b) >> 6):      # at least 1.6% off
                    body = packed
                zflag.setdefault(tag, []).append(1 if body is not b else 0)
            body = scramble(body, i * size, key)
            with open(os.path.join(data_dir, "%s%d.bin" % (tag, i)), "wb") as f:
                f.write(body)
            written[0] += len(body)
        return emit

    if args.html_only:
        n_a = (a_len + a_size - 1) // a_size
        n_b = (b_len + b_size - 1) // b_size
        written[0] = sum(os.path.getsize(os.path.join(data_dir, n))
                         for n in os.listdir(data_dir) if n.endswith(".bin"))
    else:
        if args.zopfli:
            a_chunks = []
            cut(whole, a_size, lambda i, b: a_chunks.append((i, b)))
            def _pack_a(pair):
                i, b = pair
                packed = _gzip_a(b)
                is_gz = len(packed) <= len(b) - (len(b) >> 6)
                body = scramble(packed if is_gz else b, i * a_size, key)
                with open(os.path.join(data_dir, "a%d.bin" % i), "wb") as f:
                    f.write(body)
                return i, (1 if is_gz else 0), len(body)
            with ThreadPoolExecutor(max_workers=min(4, max(1, len(a_chunks)))) as ex:
                results = sorted(ex.map(_pack_a, a_chunks))
            n_a = len(results)
            zflag["a"] = [r[1] for r in results]
            written[0] += sum(r[2] for r in results)
        else:
            n_a = cut(whole, a_size, emit_for("a", True, a_size, _gzip_fast))
        if b_wingz:
            vorbis_q = getattr(args, "recipe_vorbis", None)
            packer = WindowPacker(b_size // WINDOW, key, data_dir, "b", _gzip_fast,
                                  recipe_for=_recipe_windows(windowed, b_len, args.recipe or [], vorbis=vorbis_q))
            cut(windowed, WINDOW, packer.add)
            packer.flush()
            n_b = packer.chunks
            written[0] += packer.written
        else:
            n_b = cut(windowed, b_size, emit_for("b", b_gz, b_size, _gzip_fast))
    # Round 86d: a token per chunk, from that chunk's own bytes, which rides in
    # its URL. jsDelivr answers these with `max-age=604800`, so a returning
    # visitor keeps chunks for a week -- and a rebuild that changes only part A
    # leaves that visitor splicing new chunks onto cached old ones. The module
    # spans four of them, and a spliced module is not a module:
    #   WebAssembly.instantiate(): size 8760567 > maximum function size 7654321
    # A per-chunk token (not one per build) is what makes this cheap: a chunk
    # whose bytes did not change keeps its URL and stays cached, so a module-only
    # rebuild re-fetches the four part-A chunks and none of the other 29.
    def chunk_tokens(tag, count):
        out = []
        for i in range(count):
            p = os.path.join(data_dir, "%s%d.bin" % (tag, i))
            h = hashlib.sha256()
            with open(p, "rb") as f:
                for block in iter(lambda: f.read(1 << 20), b""):
                    h.update(block)
            out.append(h.hexdigest()[:8])
        return out

    streams = [{"tag": "a", "size": a_size, "gz": True, "n": n_a, "bytes": a_len,
                "v": chunk_tokens("a", n_a)},
               {"tag": "b", "size": b_size, "gz": b_gz, "n": n_b, "bytes": b_len,
                "v": chunk_tokens("b", n_b)}]
    # a compressed stream carries which of its chunks really are compressed
    for st in streams:
        st["stored"] = [os.path.getsize(os.path.join(data_dir, "%s%d.bin" % (st["tag"], i)))
                        for i in range(st["n"])]
        if st["gz"] and zflag.get(st["tag"]):
            st["z"] = "".join(str(x) for x in zflag[st["tag"]])
    # a window-compressed stream carries the length of every window instead: the
    # chunk still holds `size / WINDOW` of them and still rebuilds to the same
    # bytes, so nothing else about the layout moves
    if b_wingz and not args.html_only:
        streams[1]["wl"] = packer.lens
        streams[1]["wz"] = "".join(packer.flags)
        streams[1]["win"] = WINDOW
    data = {"streams": streams, "files": table, "base": args.base or "./c",
            "index": index_for(args.dist, files), "manifest": manifest_for(args.dist, files),
            "chunks": n_a + n_b, "status": "loading", "workerWindows": True}
    if key:
        data["key"] = base64.b64encode(key).decode("ascii")
    if getattr(args, "base_b", None) and len(streams) > 1:
        streams[1]["base"] = args.base_b.rstrip("/")
    # the boot trail is small and boot_web.mjs asks for it by name: inline it so the
    # page needs nothing beside itself
    trail = os.path.join(args.dist, "boot-trail.json")
    trail_count = 0
    if os.path.isfile(trail):
        raw_trail = json.loads(read(trail).decode("utf-8"))
        trail_count = len(raw_trail)
        data["trail"] = raw_trail if args.plain else pack_trail(raw_trail)
    mods = {rel: read(os.path.join(args.dist, rel)).decode("utf-8") for rel in MODULES}
    html = page_source(args.dist).replace('<script type="module" src="./play.mjs"></script>', "")
    recipe_js, provider_js, loader_js = RECIPE_JS, PROVIDER_JS, MODULE_LOADER_JS
    if not args.plain:
        before = sum(len(v) for v in mods.values())
        style_m = re.search(r"<style>([\s\S]*?)</style>", html)
        css_in = style_m.group(1) if style_m else None
        mods, min_scripts, min_css = minify_assets(
            mods, {"recipe": RECIPE_JS, "provider": PROVIDER_JS, "loader": MODULE_LOADER_JS}, css_in
        )
        recipe_js = min_scripts["recipe"]
        provider_js = min_scripts["provider"]
        loader_js = min_scripts["loader"]
        if min_css is not None:
            html = minify_html_style(html, min_css)
        after = sum(len(v) for v in mods.values())
        print("  modules minified: %s -> %s" % (human(before), human(after)))
    head = ('<script>window.__isaacPortableData = ' + json.dumps(data, separators=(",", ":"), ensure_ascii=False) + ';</script>\n'
            + catalogue_script(args) +
            '<script>' + recipe_js + '\n' + provider_js + '</script>')
    mods_json = json.dumps(mods, separators=(",", ":"), ensure_ascii=False).replace("</script", "<\\/script")
    tail = ('\n<script>window.__isaacModules = ' + mods_json + ';</script>\n'
            '<script>' + loader_js + '</script>')
    html = inject_at_end(inject_at_end(html, head), tail)
    with open(os.path.join(out_dir, "index.html"), "w", encoding="utf-8", newline="\n") as f:
        f.write(html)
    emit_offline_shell_files(out_dir)
    raw = a_len + b_len
    print("chunks: %d files in %s (%s on disk, %s raw)" % (n_a + n_b, data_dir, human(written[0]), human(raw)))
    print("  read whole, gzipped : %d x %s  (%s)" % (n_a, human(a_size), human(a_len)))
    print("  read by range, raw  : %d x %s  (%s)" % (n_b, human(b_size), human(b_len)))
    print("  page %s (%s) -- %s"
          % (os.path.join(out_dir, "index.html"), human(len(html.encode("utf-8"))),
             "the modules and the boot trail (%d reads) are in it, nothing else is needed" % trail_count
             if "trail" in data else "the modules are in it and NO boot trail: archive prefetch uses file order"))
    print("  base URL: %s" % data["base"])
    if n_a + n_b > 64:
        print("  %d files: no range is needed at this size, which suits a host whose ranges cannot be trusted"
              % (n_a + n_b))
    print("  %s" % ("plain: the chunks are the payload as it is"
                    if args.plain else "the chunks are scrambled and the page is minified"))
    if max(a_size, b_size) > 20 * MIB:
        print("  note: jsDelivr refuses a file over 20 MB; --chunks %d keeps every piece under it"
              % ((raw + 20 * MIB - 1) // (20 * MIB) + 2))
    return 0


def cmd_offline(args) -> int:
    files = plan(args.dist, set(args.skip or []))
    whole, windowed = split_parts(files)
    table = {}
    a_len = lay_out(whole, table, 0)
    b_len = lay_out(windowed, table, 1, WINDOW)
    piece = args.piece_mib * MIB
    blobs, stored = [], []

    def emit(_i, b):
        blobs.append(base64.b64encode(b).decode("ascii"))
        stored.append(len(b))

    n_a = cut(whole, piece, emit)
    n_b = cut(windowed, piece, emit)
    streams = [{"tag": "a", "size": piece, "gz": False, "n": n_a, "first": 0,
                "bytes": a_len, "stored": stored[:n_a]},
               {"tag": "b", "size": piece, "gz": False, "n": n_b, "first": n_a,
                "bytes": b_len, "stored": stored[n_a:]}]
    data = {"streams": streams, "files": table, "base": None,
            "index": index_for(args.dist, files), "manifest": manifest_for(args.dist, files),
            "status": "loading"}
    parts = ['<script>window.__isaacPortableData = ' + json.dumps(data, separators=(",", ":")) + ';',
             'window.__isaacPortableData.blobs = [];</script>\n', catalogue_script(args)]
    state = {"budget": 0, "group": [], "groups": 0}

    def flush():
        if not state["group"]:
            return
        parts.append('<script>window.__isaacPortableData.blobs.push('
                     + ",".join('"%s"' % x for x in state["group"]) + ');</script>\n')
        state["groups"] += 1
        state["budget"], state["group"] = 0, []

    for b in blobs:
        state["group"].append(b)
        state["budget"] += len(b) + 3
        if state["budget"] >= SCRIPT_BYTES:
            flush()
    flush()
    parts.append('<script>' + RECIPE_JS + PROVIDER_JS + '</script>')
    mods = {rel: read(os.path.join(args.dist, rel)).decode("utf-8") for rel in MODULES}
    parts.append('\n<script>window.__isaacModules = ' + json.dumps(mods) + ';</script>\n'
                 '<script>' + MODULE_LOADER_JS + '</script>')
    html = page_source(args.dist).replace('<script type="module" src="./play.mjs"></script>', "")
    html = inject_at_end(html, "".join(parts))
    out = os.path.abspath(args.out)
    os.makedirs(os.path.dirname(out), exist_ok=True)
    with open(out, "w", encoding="utf-8", newline="\n") as f:
        f.write(html)
    print("offline: %s (%s), %s of payload in %d pieces across %d scripts"
          % (out, human(os.path.getsize(out)), human(a_len + b_len), n_a + n_b, state["groups"]))
    return 0


# ---- svg: the offline build as one .svg -------------------------------------------
# A browser opens an .svg as a document of its own (image/svg+xml), parsed as XML,
# and runs its <script> elements. The page itself cannot live in it: an SVG document
# makes null-namespace elements from createElement and parses innerHTML as XML. So
# the .svg holds the payload and an iframe, and hands the iframe the page as srcdoc.
# An srcdoc document is a real HTML document that shares the .svg's origin, so the
# page runs unchanged, reads the payload from its parent (window.__isaacPortableData
# is the parent's object, not a copy), and keeps its saves where a page from the same
# folder keeps them. Its location is about:srcdoc, so the page resolves relative URLs
# against document.baseURI (the .svg's), and it has no query string of its own.
#
# The XML rules: no text node may hold "]]>" inside its CDATA (split where it occurs),
# no control character may appear (json.dumps escapes them), and each script is kept
# under libxml2's 10,000,000-byte text-node limit (it is not lifted for an SVG), which
# is why the pieces are 4 MiB here: one piece is one script of 5.6 MB of base64.
SVG_TEXT_MAX = 10_000_000
SVG_FRAME_JS = r"""
(function () {
  var f = document.getElementById('game'), wait = document.getElementById('wait');
  f.addEventListener('load', function () {
    if (wait) wait.setAttribute('display', 'none');
    try { f.contentWindow.focus(); } catch (e) { /* not ours */ }
  });
  // a click anywhere on the picture gives the game the keyboard
  document.documentElement.addEventListener('pointerdown', function () { try { f.contentWindow.focus(); } catch (e) {} });
  f.srcdoc = window.__isaacSvgPage;
})();
"""


def cdata(text: str) -> str:
    """`text` as one CDATA section: a "]]>" in it ends one section and begins the next."""
    return "<![CDATA[" + text.replace("]]>", "]]]]><![CDATA[>") + "]]>"


def svg_script(js: str) -> str:
    body = cdata(js)
    if len(body) > SVG_TEXT_MAX:
        raise SystemExit("svg: a script of %d bytes is over the XML parser's %d-byte text limit" % (len(body), SVG_TEXT_MAX))
    return '<script type="text/javascript">' + body + "</script>\n"


def svg_page(dist: str, args) -> str:
    """The page the iframe is handed: the offline page with the payload left in the parent."""
    html = page_source(dist).replace('<script type="module" src="./play.mjs"></script>', "")
    mods = {rel: read(os.path.join(dist, rel)).decode("utf-8") for rel in MODULES}
    tail = ("<script>window.__isaacPortableData = parent.__isaacPortableData;</script>\n"
            + catalogue_script(args)
            + "<script>" + RECIPE_JS + PROVIDER_JS + "</script>"
            + "\n<script>window.__isaacModules = " + json.dumps(mods) + ";</script>\n"
            + "<script>" + MODULE_LOADER_JS + "</script>")
    return inject_at_end(html, tail)


def svg_head(page: str) -> str:
    """The .svg's opening: its title (the page's), the loading line, and the iframe the page goes into."""
    m = re.search(r"<title>(.*?)</title>", page, re.S)
    title = (m.group(1).strip() if m else "") or "The Binding of Isaac"
    title = title.replace("&", "&amp;").replace("<", "&lt;")
    return ('<?xml version="1.0" encoding="UTF-8"?>\n'
            '<svg xmlns="http://www.w3.org/2000/svg" width="100%" height="100%">\n'
            "<title>" + title + "</title>\n"
            "<style>:root { background: #000; } svg { display: block; }</style>\n"
            '<text id="wait" x="50%" y="50%" fill="#ccc" text-anchor="middle" font-family="sans-serif" font-size="16">'
            "Loading the game into this page...</text>\n"
            '<foreignObject x="0" y="0" width="100%" height="100%">'
            '<iframe xmlns="http://www.w3.org/1999/xhtml" id="game" title="game" allow="fullscreen; autoplay; gamepad" '
            'allowfullscreen="" style="border:0;width:100%;height:100%;display:block;background:#000"></iframe>'
            "</foreignObject>\n")


def cmd_svg(args) -> int:
    files = plan(args.dist, set(args.skip or []))
    whole, windowed = split_parts(files)
    table = {}
    a_len = lay_out(whole, table, 0)
    b_len = lay_out(windowed, table, 1, WINDOW)
    piece = args.piece_mib * MIB
    if (piece + 2) // 3 * 4 + 64 > SVG_TEXT_MAX:
        raise SystemExit("svg: --piece-mib %d makes scripts over the XML parser's text limit; 6 is the most" % args.piece_mib)
    page = svg_page(args.dist, args)
    out = os.path.abspath(args.out)
    os.makedirs(os.path.dirname(out), exist_ok=True)
    stored = []
    with open(out, "w", encoding="utf-8", newline="\n") as f:
        f.write(svg_head(page))
        f.write(svg_script("window.__isaacPortableData = { blobs: [] };"))

        def emit(_i, b):
            stored.append(len(b))
            f.write(svg_script('window.__isaacPortableData.blobs.push("' + base64.b64encode(b).decode("ascii") + '");'))

        n_a = cut(whole, piece, emit)
        n_b = cut(windowed, piece, emit)
        streams = [{"tag": "a", "size": piece, "gz": False, "n": n_a, "first": 0,
                    "bytes": a_len, "stored": stored[:n_a]},
                   {"tag": "b", "size": piece, "gz": False, "n": n_b, "first": n_a,
                    "bytes": b_len, "stored": stored[n_a:]}]
        data = {"streams": streams, "files": table, "base": None,
                "index": index_for(args.dist, files), "manifest": manifest_for(args.dist, files),
                "status": "loading"}
        f.write(svg_script("Object.assign(window.__isaacPortableData, " + json.dumps(data, separators=(",", ":")) + ");"))
        f.write(svg_script("window.__isaacSvgPage = " + json.dumps(page) + ";"))
        f.write(svg_script(SVG_FRAME_JS))
        f.write("</svg>\n")
    print("svg: %s (%s), %s of payload in %d pieces, one script each"
          % (out, human(os.path.getsize(out)), human(a_len + b_len), n_a + n_b))
    return 0


# ---- svg-wrap: a chunked page as a small .svg ---------------------------------------
# The chunked build's page (cmd_chunks, or a release's GitHub Pages page) carries no
# payload: it fetches its chunks from absolute URLs (jsDelivr). Wrapped the same way as
# cmd_svg wraps its page, it is an .svg of half a megabyte that plays from a disk or from
# any host that serves an .svg, fetching the game as the page does. What it needs of the
# page: a payload that lives at absolute URLs (an srcdoc has no folder of its own to fetch
# a relative one from), and modules from round 126 on (they resolve their own URLs against
# document.baseURI; older ones throw on about:srcdoc in their first line).
SVG_WRAP_NEEDS = "document.baseURI"


def svg_wrap_page(html: str) -> str:
    """Check that a built page can run as an srcdoc, and return it."""
    m = re.search(r"window\.__isaacPortableData\s*=\s*", html)
    if not m:
        raise SystemExit("svg-wrap: the page carries no portable data (window.__isaacPortableData)")
    data, _ = json.JSONDecoder().raw_decode(html, m.end())
    if data.get("blobs") is not None or html.find("__isaacPortableData.blobs.push(") >= 0:
        raise SystemExit("svg-wrap: this is an offline page (the payload is inline); build it with `svg` instead")
    bases = [s.get("base") for s in data.get("streams", [])] + [data.get("base")]
    for b in bases:
        if b is not None and not re.match(r"https?://", b):
            raise SystemExit("svg-wrap: the payload is at %r, relative to the page; an .svg has no folder of its own "
                             "to fetch it from (build the page with an absolute --base)" % b)
    i = html.find("window.__isaacModules = ")
    if i < 0:
        raise SystemExit("svg-wrap: the page carries no modules (window.__isaacModules)")
    mods, _ = json.JSONDecoder().raw_decode(html, i + len("window.__isaacModules = "))
    for name in ("play.mjs", "boot_web.mjs"):
        if SVG_WRAP_NEEDS not in mods.get(name, ""):
            raise SystemExit("svg-wrap: the page's %s predates round 126 (no %s): in an srcdoc its first relative "
                             "URL throws; build the page from round 126's modules" % (name, SVG_WRAP_NEEDS))
    return html


def cmd_svg_wrap(args) -> int:
    page = svg_wrap_page(read(args.page).decode("utf-8"))
    out = os.path.abspath(args.out)
    os.makedirs(os.path.dirname(out), exist_ok=True)
    with open(out, "w", encoding="utf-8", newline="\n") as f:
        f.write(svg_head(page))
        f.write(svg_script("window.__isaacSvgPage = " + json.dumps(page) + ";"))
        f.write(svg_script(SVG_FRAME_JS))
        f.write("</svg>\n")
    print("svg-wrap: %s (%s) from %s" % (out, human(os.path.getsize(out)), args.page))
    return 0


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("chunks")
    p.add_argument("dist"); p.add_argument("out")
    p.add_argument("--chunks", type=int, default=12, help="how many files the payload becomes (default 12)")
    p.add_argument("--base", help="where the chunks will be served from (default ./c)")
    p.add_argument("--base-b", help="where part B (the windowed archives) is served from, if not --base: pin it "
                                    "to the commit that last changed part B, and a deploy that only touches part A "
                                    "leaves a returning visitor's cached part B valid (round 90f)")
    p.add_argument("--skip", nargs="*", help="archive file names to leave out")
    p.add_argument("--part-mib", type=int, default=0,
                   help="size of each windowed chunk in MiB instead of a file count; 1 makes a chunk "
                        "one window, so no byte range is ever needed (for hosts whose ranges lie)")
    p.add_argument("--plain", action="store_true",
                   help="leave the chunks as they are and the page readable (the default scrambles both)")
    p.add_argument("--html-only", action="store_true",
                   help="rewrite the page without touching the chunk files (the probe, not the payload)")
    p.add_argument("--window-gz", action="store_true",
                   help="compress the ranged half too, one chunk per window (needs --part-mib 1). "
                        "The reader takes such a chunk whole, so it can be gzipped like part A: "
                        "-19.3 MB, and no byte range is ever asked for (round 89)")
    p.add_argument("--recipe", nargs="*",
                   help="windowed archives (version 0, archive.py repack --version 0) to ship as "
                        "window recipes: plain entry bytes plus losslessly coded 16-bit PCM, "
                        "rebuilt by the page (recipe.py, recipe.js); needs --window-gz")
    p.add_argument("--recipe-vorbis", type=float, default=None,
                   help="libvorbis quality for WAV entries inside --recipe windows (e.g. 4.0)")
    p.add_argument("--zopfli", action="store_true",
                   help="compress the whole-read chunks with parallel zopfli instead of gzip -9 -- "
                        "the same gzip format the page already decodes, ~0.6-0.8 MB smaller")
    p.add_argument("--zopfli-iters", type=int, default=15,
                   help="zopfli iteration count when --zopfli is set (default 15)")
    p.add_argument("--key-b64", help="scramble with this key instead of one derived from the sizes, so "
                                     "chunks that did not change keep the bytes already uploaded")
    p.add_argument("--key-of", help="take --key-b64 out of an earlier build's index.html")
    p.add_argument("--catalogue", help="where modpack.py's catalogue is served from; without one the "
                                       "page offers no MOD BROWSER row")
    p.add_argument("--no-trail", action="store_true",
                   help="build without boot-trail.json; bounded background archive prefetch then uses file order")
    p.set_defaults(fn=cmd_chunks)
    p = sub.add_parser("offline")
    p.add_argument("dist"); p.add_argument("out")
    p.add_argument("--piece-mib", type=int, default=8, help="inline piece size (the count costs nothing here)")
    p.add_argument("--skip", nargs="*", help="archive file names to leave out")
    p.add_argument("--catalogue", help="where modpack.py's catalogue is served from; without one the "
                                       "page offers no MOD BROWSER row")
    p.set_defaults(fn=cmd_offline)
    p = sub.add_parser("svg")
    p.add_argument("dist"); p.add_argument("out")
    p.add_argument("--piece-mib", type=int, default=4, help="inline piece size; each piece is one script, "
                                                             "under the XML parser's 10 MB text limit (6 at most)")
    p.add_argument("--skip", nargs="*", help="archive file names to leave out")
    p.add_argument("--catalogue", help="where modpack.py's catalogue is served from; without one the "
                                       "page offers no MOD BROWSER row")
    p.set_defaults(fn=cmd_svg)
    p = sub.add_parser("svg-wrap")
    p.add_argument("page", help="a chunked build's page (index.html) whose payload is at absolute URLs")
    p.add_argument("out")
    p.set_defaults(fn=cmd_svg_wrap)
    args = ap.parse_args(argv)
    if getattr(args, "key_of", None) and not args.key_b64:
        page = read(args.key_of).decode("utf-8", "replace")
        m = re.search(r'window\.__isaacPortableData\s*=\s*(\{.*?\});', page, re.S)
        if not m:
            raise SystemExit("--key-of: %s carries no portable data" % args.key_of)
        args.key_b64 = json.loads(m.group(1)).get("key")
        if not args.key_b64:
            raise SystemExit("--key-of: %s was built --plain, it has no key" % args.key_of)
    return args.fn(args)


if __name__ == "__main__":
    sys.exit(main())
