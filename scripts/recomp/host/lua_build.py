"""Build upstream Lua 5.3.3 as wasm with the ABI the shipped DLL actually has.

WHY THIS IS A SCRIPT AND NOT A README
-------------------------------------
The flags are not defaults, and one of them is an active trap:

  * Upstream's own Makefile ships **-DLUA_COMPAT_5_2**. The shipped
    Lua5.3.3r.dll was built WITHOUT it, and it changes the exported surface.
    Following upstream's default breaks the ABI.
  * **LUA_32BITS must stay off** -- it switches lua_Integer to int and
    lua_Number to float, silently halving both. LUAL_NUMSIZES = 136 in the DLL
    proves Integer 8 / Number 8.
  * **LUA_C89_NUMBERS must stay off.** LUA_USE_C89 *was* on in the DLL; the two
    are different switches and only the latter applies.
  * Build as **C, not C++** -- lua.hpp changes error handling to exceptions.

Getting any of these wrong produces a library that links and runs and corrupts
values, which is the worst failure mode available.

FETCHING THE SOURCE
-------------------
This script does NOT download anything on its own. Downloading is an action
that needs the operator's explicit go-ahead, so the tarball must be placed at
  tools/lua-5.3.3.tar.gz
(or a directory at tools/lua-5.3.3/) before running with --build. tools/ is a
gitignored private root -- the tarball and the extracted source are build
inputs, never tracked source (the same rule that keeps the game binary there).

  source : https://www.lua.org/ftp/lua-5.3.3.tar.gz
  size   : 294,290 bytes (measured)
  sha256 : 5113c06884f7de453ce57702abaac1d618307f33f6789fa870e87a59d772aca2
           (published on the lua.org/ftp index, verified against the download)
  sha1   : a0341bc3d1415b814cc738b2ec01ae56045d64ef  (same file, cross-check)

Run `python scripts/recomp/host/lua_build.py` with no arguments to print the
exact command line and verify the environment without touching the network.
After `--build`, run `python scripts/recomp/host/build_selftest.py` with NO
extra flags: it auto-detects tools/lua-5.3.3/src/lua.h, adds the include
path itself, links output/recomp/host/lua/liblua.a, and the selftest then
executes the 15 Lua runtime checks (ABI round-trips, VM execution, trampolines).
"""

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tarfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from pe import OUT_DIR, REPO_ROOT, PE, TARGET  # noqa: E402
from build_selftest import find_emcc  # noqa: E402

INPUT_DIR = REPO_ROOT / "tools"      # private input root (gitignored), like the game binary
SRC_DIR = INPUT_DIR / "lua-5.3.3"
TARBALL = INPUT_DIR / "lua-5.3.3.tar.gz"
BUILD = OUT_DIR / "lua"
# Round 25: the JSPI web profile links with -sSUPPORT_LONGJMP=wasm (Wasm-EH
# setjmp/longjmp: no invoke_* JS trampolines on the stack, which a JSPI
# suspension cannot cross), and an archive compiled the emscripten way cannot
# be mixed into that link. lua_pcall is a setjmp, so Lua gets its own build.
BUILD_WASM_SJLJ = OUT_DIR / "lua-wasmsjlj"


def build_dir(sjlj):
    return BUILD_WASM_SJLJ if sjlj == "wasm" else BUILD


def sjlj_cflags(sjlj):
    return ["-sSUPPORT_LONGJMP=wasm"] if sjlj == "wasm" else []

# Core VM/runtime files compiled together in one translation unit (upstream
# Lua's one.c amalgamation pattern) so clang at -O3 inlines luaH_get,
# luaH_getshortstr, luaD_precall, luaD_poscall, luaV_equalobj, and GC helpers
# directly into luaV_execute while keeping LUAI_FUNC extern for host_lua_gcstate.
VM_UNITY = """lzio lctype lopcodes lmem lundump ldump lstate lgc llex lcode
lparser ldebug lfunc lobject ltm lstring ltable ldo lvm lapi""".split()

# Standard libraries compiled separately (avoids static helper name collisions
# across lauxlib/lbaselib/liolib/loslib).
STDLIBS = """lauxlib lbaselib lbitlib lcorolib ldblib liolib lmathlib loslib
lstrlib ltablib lutf8lib loadlib linit""".split()

# The core + libraries, minus lua.c and luac.c which are the standalone
# interpreter and compiler front ends.
CORE = VM_UNITY + STDLIBS

# Defines, each with the reason it is here rather than the default.
DEFINES = [
    ("LUA_USE_POSIX", "the DLL was built with LUA_USE_C89 semantics; POSIX is "
                      "the closest emscripten equivalent for os/io"),
    ("LUA_USE_LONGJMP", "build as C, not C++: error handling must be longjmp, "
                        "not exceptions"),
]
FORBIDDEN = [
    ("LUA_COMPAT_5_2", "upstream's Makefile ships this ON; the DLL was built "
                       "without it and it changes the exported surface"),
    ("LUA_32BITS", "would make lua_Integer int and lua_Number float; "
                   "LUAL_NUMSIZES=136 proves both are 8 bytes"),
    ("LUA_C89_NUMBERS", "distinct from LUA_USE_C89; would change the numeric "
                        "types"),
]

CFLAGS = ["-O3", "-std=gnu99", "-fno-strict-aliasing",
          "-Wall", "-Wextra", "-Wno-unused-parameter",
          "-Wno-string-plus-int", "-Wno-empty-body"]


def _sha(path):
    digest = hashlib.sha256()
    with path.open("rb") as f:
        for block in iter(lambda: f.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def _leaf_index(sha):
    return REPO_ROOT / "output" / "decomp" / sha[:12] / "index" / "pe-index.sqlite"


def lua_inputs(emcc, sjlj, csrc):
    """Fingerprint the inputs to this build, independent of output path and mtimes."""
    pe_hash = _sha(TARGET) if TARGET.is_file() else None
    index = _leaf_index(pe_hash) if pe_hash else None
    return {
        "builder": _sha(Path(__file__)),
        "sources": {p.relative_to(csrc).as_posix(): _sha(p)
                    for p in sorted(csrc.rglob("*")) if p.is_file()},
        "compiler": subprocess.check_output([emcc, "--version"], text=True).strip(),
        "flags": CFLAGS + sjlj_cflags(sjlj) + ["-D" + d for d, _ in DEFINES],
        "emcc_cflags": os.environ.get("EMCC_CFLAGS", ""),
        "sjlj": sjlj,
        "pe": pe_hash,
        "reader": _sha(REPO_ROOT / "scripts/recomp/host/pe.py") if pe_hash else None,
        "index": _sha(index) if index and index.is_file() else None,
        "query": _sha(REPO_ROOT / "scripts/decomp/tools/pequery.py") if index and index.is_file() else None,
    }


def lua_receipt(lib, inputs):
    # Bind both the generated getter metadata and the finished archive to the
    # same inputs. Never accept a partial archive from an interrupted build.
    leaves = lib.with_name("lb_leaves.c")
    data = dict(inputs, leaves=_sha(leaves), archive=_sha(lib))
    encoded = json.dumps(data, sort_keys=True, separators=(",", ":")).encode()
    return {"sha256": hashlib.sha256(encoded).hexdigest(), "data": data}


def lua_is_fresh(lib, inputs):
    try:
        saved = json.loads(lib.with_suffix(".receipt.json").read_text(encoding="utf-8"))
        return saved == lua_receipt(lib, inputs)
    except (OSError, ValueError):
        return False


def expected_abi():
    """The measurements the built library has to reproduce."""
    return {
        "LUAL_NUMSIZES": 136,
        "sizeof(lua_Number)": 8,
        "sizeof(lua_Integer)": 8,
        "sizeof(TValue)": 16,
        "sizeof(LG)": 824,
        "sizeof(lua_Debug)": 100,
        "LUAI_MAXSTACK": 1000000,
        "LUA_IDSIZE": 60,
        "LUA_EXTRASPACE": 4,
    }


def _patch_exact(text, old, new, label):
    n = text.count(old)
    if n != 1:
        raise SystemExit("lua_build patch %s failed: expected 1 match, found %d" % (label, n))
    return text.replace(old, new, 1)


def _write_leaf_bytes(dst: Path) -> None:
    """Keep the small getter bodies which memimage strips from .text.

    Query the hash-checked PE for candidate signatures. The host validates
    opcode, ModRM, displacement and ret at the actual upvalue address.
    Standalone Lua builds without the private inputs can decode live bytes.
    """
    bodies = {}
    if TARGET.is_file():
        pe = PE()
        sha = hashlib.sha256(pe.data).hexdigest()
        index = _leaf_index(sha)
        if index.is_file():
            patterns = [op + operand + "c3" for op in ("8b", "8a", "0fb6", "d9")
                        for operand in ("01", "41??", "81????????")]
            query = REPO_ROOT / "scripts" / "decomp" / "tools" / "pequery.py"
            result = subprocess.check_output(
                [sys.executable, str(query), "batch", " ;; ".join("sig " + p for p in patterns)],
                text=True)
            if "stopping at" in result:
                raise SystemExit("truncated PE getter signature query")
            for line in result.splitlines():
                if line.startswith("== sig "):
                    size = len(line.split()[-1]) // 2
                elif line.startswith("0x"):
                    # The inferred containing function can include other
                    # registered entries (e.g. 0x456740 within 0x456720).
                    va = int(line.split()[0], 16)
                    bodies[va] = pe.read_at_va(va, size)
            bodies[0x006a9c10] = pe.read_at_va(0x006a9c10, 18)
        else:
            print("PE index absent, using live getter bytes only (npm run decomp:index)")
    print("saved Lua getter candidates:", len(bodies))
    rows = [f"  {{0x{va:08x}u, {len(code)}, {{{', '.join(map(str, code))}}}}},"
            for va, code in sorted(bodies.items())]
    dst.write_text("""/* Generated for stripped guest images. */
#include <stdint.h>
#include <string.h>
static const struct { uint32_t va; uint8_t size, code[18]; } leaves[] = {
""" + "\n".join(rows) + """
  {0xffffffffu, 0, {0}}
};
const uint8_t *isaac_lua_saved_leaf(uint32_t fn, const uint8_t *live) {
  static const uint8_t zero[18] = {0};
  unsigned lo = 0, hi = sizeof leaves / sizeof leaves[0] - 1;
  while (lo < hi) {
    unsigned mid = (lo + hi) / 2;
    if (leaves[mid].va < fn) lo = mid + 1;
    else hi = mid;
  }
  if (leaves[lo].va != fn || memcmp(live, zero, leaves[lo].size)) return NULL;
  return leaves[lo].code;
}
""", encoding="utf-8")


def _generate_patched_src(csrc: Path, psrc: Path) -> None:
    """Copy upstream Lua 5.3.3 sources into build/src/ and apply VM/runtime
    hot-path patches. Leaves tools/lua-5.3.3/ completely untouched and
    preserves 100% of Lua 5.3.3's ABI and semantics."""
    psrc.mkdir(parents=True, exist_ok=True)
    for src in csrc.iterdir():
        if src.is_file() and src.suffix in (".c", ".h"):
            dst = psrc / src.name
            if not dst.exists() or dst.read_bytes() != src.read_bytes():
                shutil.copy2(src, dst)

    # 1. TM_INDEX..TM_EQ occupy bits 0..5. Luabridge depends on every
    #    class-table write, but only lightuserdata keys in the registry.
    t = (csrc / "ltable.h").read_text(encoding="utf-8")
    t = _patch_exact(
        t,
        "#define invalidateTMcache(t)\t((t)->flags = 0)",
        """#define LUA_TABLE_LB_MONITORED 0x80u
#define LUA_TABLE_LB_REG_MONITORED 0x40u
extern void isaac_lua_cache_invalidate(void);
static inline void isaac_lua_check_lb_mutate(Table *t) {
  if (__builtin_expect((t->flags & LUA_TABLE_LB_MONITORED) != 0u, 0)) {
    t->flags &= cast_byte(~LUA_TABLE_LB_MONITORED);
    isaac_lua_cache_invalidate();
  }
}
static inline void isaac_lua_check_lb_mutate_key(Table *t, const TValue *key) {
  if (__builtin_expect((t->flags & (LUA_TABLE_LB_MONITORED | LUA_TABLE_LB_REG_MONITORED)) != 0u, 0)) {
    if (ttislightuserdata(key)) {
      t->flags &= cast_byte(~(LUA_TABLE_LB_MONITORED | LUA_TABLE_LB_REG_MONITORED));
      isaac_lua_cache_invalidate();
    }
    else isaac_lua_check_lb_mutate(t);
  }
}
static inline void isaac_lua_check_lb_free(Table *t) {
  if (t->flags & (LUA_TABLE_LB_MONITORED | LUA_TABLE_LB_REG_MONITORED))
    isaac_lua_cache_invalidate();
}
#define invalidateTMcache(t) (isaac_lua_check_lb_mutate(t), (t)->flags &= LUA_TABLE_LB_REG_MONITORED)""",
        "ltable.h:invalidateTMcache",
    )
    (psrc / "ltable.h").write_text(t, encoding="utf-8")

    # 2. Start fresh tables with both monitors clear.
    t = (csrc / "ltable.c").read_text(encoding="utf-8")
    t = _patch_exact(
        t,
        "  t->flags = cast_byte(~0);\n",
        "  t->flags = cast_byte(0x3fu);\n",
        "ltable.c:luaH_new_flags",
    )
    t = _patch_exact(
        t,
        "void luaH_free (lua_State *L, Table *t) {\n",
        "void luaH_free (lua_State *L, Table *t) {\n  isaac_lua_check_lb_free(t);\n",
        "ltable.c:luaH_free",
    )
    # A growing luaL_ref array can rehash every existing registry key.
    # Relocating the same hash entries must bypass the write monitor.
    resize = "void luaH_resize (lua_State *L, Table *t, unsigned int nasize,"
    setter = "TValue *luaH_set (lua_State *L, Table *t, const TValue *key)"
    slot = "static " + setter.replace("luaH_set", "lb_setslot")
    t = _patch_exact(t, resize, slot + ";\n\n" + resize, "ltable.c:slot_decl")
    t = _patch_exact(t, "luaH_set(L, t, gkey(old))", "lb_setslot(L, t, gkey(old))",
                     "ltable.c:rehash")
    t = _patch_exact(t, setter + " {", setter + """ {
  isaac_lua_check_lb_mutate_key(t, key);
  return lb_setslot(L, t, key);
}

""" + slot + " {", "ltable.c:luaH_set")
    t = _patch_exact(
        t,
        "void luaH_setint (lua_State *L, Table *t, lua_Integer key, TValue *value) {\n",
        "void luaH_setint (lua_State *L, Table *t, lua_Integer key, TValue *value) {\n  isaac_lua_check_lb_mutate(t);\n",
        "ltable.c:luaH_setint",
    )
    (psrc / "ltable.c").write_text(t, encoding="utf-8")

    # 3. lvm.h: check monitored-table mutation on luaV_fastset (overwriting an
    #    existing key like `mt.__propget = nil` via OP_SETTABLE / lua_settable).
    t = (csrc / "lvm.h").read_text(encoding="utf-8")
    t = _patch_exact(
        t,
        """#define luaV_fastset(L,t,k,slot,f,v) \\
  (!ttistable(t) \\
   ? (slot = NULL, 0) \\
   : (slot = f(hvalue(t), k), \\
     ttisnil(slot) ? 0 \\
     : (luaC_barrierback(L, hvalue(t), v), \\
        setobj2t(L, cast(TValue *,slot), v), \\
        1)))""",
        """#define luaV_fastset(L,t,k,slot,f,v) \\
  luaV_fastset_checked(L,t,k,slot,f,v,isaac_lua_check_lb_mutate_key(hvalue(t), k))
#define luaV_fastset_nonptr(L,t,k,slot,f,v) \\
  luaV_fastset_checked(L,t,k,slot,f,v,isaac_lua_check_lb_mutate(hvalue(t)))
#define luaV_fastset_checked(L,t,k,slot,f,v,check) \\
  (!ttistable(t) \\
   ? (slot = NULL, 0) \\
   : (slot = f(hvalue(t), k), \\
     ttisnil(slot) ? 0 \\
     : (check, \\
        luaC_barrierback(L, hvalue(t), v), \\
        setobj2t(L, cast(TValue *,slot), v), \\
        1)))""",
        "lvm.h:luaV_fastset",
    )
    (psrc / "lvm.h").write_text(t, encoding="utf-8")

    # 4. lstring.c: check ts->hash == h before memcmp in internshrstr, and start
    #    the string table at 2048 slots (8 KB) to avoid repeated early rehashes.
    t = (csrc / "lstring.c").read_text(encoding="utf-8")
    t = _patch_exact(
        t,
        "  luaS_resize(L, MINSTRTABSIZE);  /* initial size of string table */\n",
        "  luaS_resize(L, MINSTRTABSIZE < 4096 ? 4096 : MINSTRTABSIZE);  /* initial size of string table */\n",
        "lstring.c:luaS_init",
    )
    t = _patch_exact(
        t,
        """  for (ts = *list; ts != NULL; ts = ts->u.hnext) {
    if (l == ts->shrlen &&
        (memcmp(str, getstr(ts), l * sizeof(char)) == 0)) {""",
        """  for (ts = *list; ts != NULL; ts = ts->u.hnext) {
    if (ts->hash == h && l == ts->shrlen &&
        (memcmp(str, getstr(ts), l * sizeof(char)) == 0)) {""",
        "lstring.c:internshrstr",
    )
    (psrc / "lstring.c").write_text(t, encoding="utf-8")

    # 5. lgc.c: avoid -fno-strict-aliasing reloads inside traversestrongtable
    #    and inline fast marking of short strings (80%+ of Fiend Folio table keys).
    t = (csrc / "lgc.c").read_text(encoding="utf-8")
    # Raw lookups also cache tables with metatables. Weak values can be
    # removed without going through any of the ordinary Lua setters.
    clear = "if (!ttisnil(gval(n)) && iscleared(g, gval(n))) {"
    t = _patch_exact(t, clear, clear + "\n        isaac_lua_check_lb_mutate_key(h, gkey(n));",
                     "lgc.c:clearvalues")
    t = _patch_exact(
        t,
        """static void traversestrongtable (global_State *g, Table *h) {
  Node *n, *limit = gnodelast(h);
  unsigned int i;
  for (i = 0; i < h->sizearray; i++)  /* traverse array part */
    markvalue(g, &h->array[i]);
  for (n = gnode(h, 0); n < limit; n++) {  /* traverse hash part */
    checkdeadkey(n);
    if (ttisnil(gval(n)))  /* entry is empty? */
      removeentry(n);  /* remove it */
    else {
      lua_assert(!ttisnil(gkey(n)));
      markvalue(g, gkey(n));  /* mark key */
      markvalue(g, gval(n));  /* mark value */
    }
  }
}""",
        """static void traversestrongtable (global_State *g, Table *h) {
  Node *n = gnode(h, 0), *limit = gnodelast(h);
  TValue *arr = h->array;
  unsigned int i, asize = h->sizearray;
  lu_mem str_trav = 0;
  for (i = 0; i < asize; ) {
    TValue *v = &arr[i];
    /* Test four tags together. Mixed runs still visit every collectable
       object in the original order, including the last partial group. */
    if (!iscollectable(v)) {
      if (asize - i >= 4 &&
          !((rttype(v+1) | rttype(v+2) | rttype(v+3)) & BIT_ISCOLLECTABLE))
        i += 4;
      else
        i++;
      continue;
    }
    i++;
    if (iswhite(gcvalue(v))) {
      GCObject *o = gcvalue(v);
      if (o->tt == LUA_TSHRSTR) {
        o->marked = cast_byte((o->marked & ~WHITEBITS) | bitmask(BLACKBIT));
        str_trav += sizelstring(gco2ts(o)->shrlen);
      } else {
        reallymarkobject(g, o);
      }
    }
  }
  for (; n < limit; n++) {  /* traverse hash part */
    checkdeadkey(n);
    TValue *val = gval(n);
    if (ttisnil(val))  /* entry is empty? */
      removeentry(n);  /* remove it */
    else {
      const TValue *key = gkey(n);
      lua_assert(!ttisnil(key));
      if (valiswhite(key)) {
        GCObject *ko = gcvalue(key);
        if (ko->tt == LUA_TSHRSTR) {
          ko->marked = cast_byte((ko->marked & ~WHITEBITS) | bitmask(BLACKBIT));
          str_trav += sizelstring(gco2ts(ko)->shrlen);
        } else {
          reallymarkobject(g, ko);
        }
      }
      if (valiswhite(val)) {
        GCObject *vo = gcvalue(val);
        if (vo->tt == LUA_TSHRSTR) {
          vo->marked = cast_byte((vo->marked & ~WHITEBITS) | bitmask(BLACKBIT));
          str_trav += sizelstring(gco2ts(vo)->shrlen);
        } else {
          reallymarkobject(g, vo);
        }
      }
    }
  }
  if (str_trav) g->GCmemtrav += str_trav;
}""",
        "lgc.c:traversestrongtable",
    )
    t = _patch_exact(
        t,
        """static GCObject **sweeplist (lua_State *L, GCObject **p, lu_mem count) {
  global_State *g = G(L);
  int ow = otherwhite(g);
  int white = luaC_white(g);  /* current white */
  while (*p != NULL && count-- > 0) {
    GCObject *curr = *p;
    int marked = curr->marked;
    if (isdeadm(ow, marked)) {  /* is 'curr' dead? */
      *p = curr->next;  /* remove 'curr' from list */
      freeobj(L, curr);  /* erase 'curr' */
    }
    else {  /* change mark to 'white' */
      curr->marked = cast_byte((marked & maskcolors) | white);
      p = &curr->next;  /* go to next element */
    }
  }
  return (*p == NULL) ? NULL : p;
}""",
        """static GCObject **sweeplist (lua_State *L, GCObject **p, lu_mem count) {
  global_State *g = G(L);
  int ow = otherwhite(g);
  int white = luaC_white(g);  /* current white */
  GCObject *curr;
  while ((curr = *p) != NULL && count-- > 0) {
    int marked = curr->marked;
    if (__builtin_expect(isdeadm(ow, marked), 0)) {  /* is 'curr' dead? */
      *p = curr->next;  /* remove 'curr' from list */
      if (curr->tt == LUA_TUSERDATA && !tofinalize(curr)) {
        Udata *u = gco2u(curr);
        luaM_freemem(L, u, sizeudata(u));
      }
      else
        freeobj(L, curr);
    }
    else {  /* change mark to 'white' */
      curr->marked = cast_byte((marked & maskcolors) | white);
      p = &curr->next;  /* go to next element */
    }
  }
  return (*p == NULL) ? NULL : p;
}""",
        "lgc.c:sweeplist",
    )
    # Marking links objects and updates colors, but cannot resize the
    # traversed object. Snapshot loop bounds/pointers only until marking
    # finishes (in particular, read stacksize again after shrinkstack).
    t = _patch_exact(t, "  markobjectN(g, f->source);", """  const int nk = f->sizek, nu = f->sizeupvalues;
  const int np = f->sizep, nl = f->sizelocvars;
  TValue *k = f->k;
  Upvaldesc *up = f->upvalues;
  Proto **p = f->p;
  LocVar *vars = f->locvars;
  markobjectN(g, f->source);""", "lgc.c:proto_arrays")
    for field, bound, array, local in (
        ("sizek", "nk", "k", "k"), ("sizeupvalues", "nu", "upvalues", "up"),
        ("sizep", "np", "p", "p"), ("sizelocvars", "nl", "locvars", "vars"),
    ):
        t = _patch_exact(t, f"i < f->{field};", f"i < {bound};", "lgc.c:" + field)
        t = _patch_exact(t, f"f->{array}[i]", f"{local}[i]", "lgc.c:" + array)
    for kind in ("C", "L"):
        head = f"static lu_mem traverse{kind}closure (global_State *g, {kind}Closure *cl) {{\n"
        start, end = t.index(head), t.index("\n}", t.index(head))
        body = t[start:end]
        if body.count("cl->nupvalues") != 2:
            raise SystemExit(f"unexpected traverse{kind}closure upvalue bounds")
        updated = body.replace("cl->nupvalues", "count")
        locals_ = "  const int count = cl->nupvalues;\n"
        if kind == "L":
            updated = _patch_exact(updated, "g->gcstate != GCSinsideatomic", "!atomic_phase",
                                   "lgc.c:upvalue_phase")
            locals_ += "  const int atomic_phase = g->gcstate == GCSinsideatomic;\n"
        t = _patch_exact(t, body, updated.replace(head, head + locals_), "lgc.c:" + kind)
    t = _patch_exact(t, "  for (; o < th->top; o++)", """  StkId top = th->top;
  for (; o < top; o++)""", "lgc.c:thread_top")

    # One gray object per debt check, just like singlestep. Keep runtilstate's
    # phase checks and the atomic/sweep/finalizer paths unchanged.
    head = "static lu_mem singlestep (lua_State *L) {"
    t = _patch_exact(t, head, """static inline lu_mem propagatestep (global_State *g) {
  g->GCmemtrav = 0;
  lua_assert(g->gray);
  propagatemark(g);
  if (g->gray == NULL) g->gcstate = GCSatomic;
  return g->GCmemtrav;
}

""" + head, "lgc.c:propagatestep")
    t = _patch_exact(t, """    case GCSpropagate: {
      g->GCmemtrav = 0;
      lua_assert(g->gray);
      propagatemark(g);
       if (g->gray == NULL)  /* no more gray objects? */
        g->gcstate = GCSatomic;  /* finish propagate phase */
      return g->GCmemtrav;  /* memory traversed in this step */
    }""", "    case GCSpropagate: return propagatestep(g);", "lgc.c:propagate")
    t = _patch_exact(t, "    lu_mem work = singlestep(L);",
                     "    lu_mem work = g->gcstate == GCSpropagate ? propagatestep(g) : singlestep(L);",
                     "lgc.c:step")
    (psrc / "lgc.c").write_text(t, encoding="utf-8")

    # luaV_concat and lua_pushfstring("%I") both use luaO_tostring.
    # Fill backwards and intern the slice directly. Unsigned subtraction
    # also represents abs(LUA_MININTEGER) without signed overflow.
    t = (csrc / "lobject.c").read_text(encoding="utf-8")
    t = _patch_exact(t, """  if (ttisinteger(obj))
    len = lua_integer2str(buff, sizeof(buff), ivalue(obj));""", """  if (ttisinteger(obj)) {
    lua_Integer n = ivalue(obj);
    lua_Unsigned u = l_castS2U(n);
    char *end = buff + sizeof(buff), *digits = end;
    if (n < 0) u = 0u - u;
    do {
      lua_Unsigned q = u / 10u;
      *--digits = cast(char, '0' + (u - q * 10u));
      u = q;
    } while (u);
    if (n < 0) *--digits = '-';
    setsvalue2s(L, obj, luaS_newlstr(L, digits, cast(size_t, end - digits)));
    return;
  }""", "lobject.c:integer_digits")
    (psrc / "lobject.c").write_text(t, encoding="utf-8")

    # The unity build puts ldo.c before lvm.c and lapi.c. Reuse the actual
    # 5.3.3 vararg shuffle and leave CI allocation, stack growth and hooks
    # to luaD_precall. The capacity test mirrors luaD_checkstackaux (<=).
    t = (csrc / "ldo.c").read_text(encoding="utf-8")
    # Keep the argument shuffle out of each inlined frame setup. In 5.3.3
    # is_vararg == 2 means declared but unused, which takes the fixed path.
    t = _patch_exact(t, "static StkId adjust_varargs (",
                     "static __attribute__((noinline)) StkId adjust_varargs (",
                     "ldo.c:out_of_line_varargs")
    head = "/*\n** Prepares a function call:"
    t = _patch_exact(t, head, """static __attribute__((always_inline)) inline int
vm_try_lua_frame(lua_State *L, StkId func, int wanted) {
  CallInfo *next = L->ci->next;
  if (next && !L->hookmask && ttisLclosure(func)) {
    Proto *p = clLvalue(func)->p;
    if (L->stack_last - L->top > p->maxstacksize) {
      int n = cast_int(L->top - func) - 1;
      StkId base = func + 1;
      if (__builtin_expect(p->is_vararg == 1, 0))
        base = adjust_varargs(L, p, n);
      else
        for (; n < p->numparams; n++)
          setnilvalue(L->top++);
      next->nresults = wanted;
      next->func = func;
      next->u.l.base = base;
      L->top = next->top = base + p->maxstacksize;
      next->u.l.savedpc = p->code;
      next->callstatus = CIST_LUA;
      L->ci = next;
      return 1;
    }
  }
  return 0;
}

""" + head, "ldo.c:lua_frame")
    t = _patch_exact(t, "  if (!luaD_precall(L, func, nResults))",
                     "  if (vm_try_lua_frame(L, func, nResults) || !luaD_precall(L, func, nResults))",
                     "ldo.c:direct_lua_call")

    # Specialize the conventional pcall at generation time. Fuse the real
    # recovery and setjmp bodies, replacing the indirect Pfunc/CallS thunk
    # with a direct luaD_callnoyield. It still owns nny and nCcalls, and
    # luaV_execute still marks this external invocation CIST_FRESH.
    raw_head = "int luaD_rawrunprotected (lua_State *L, Pfunc f, void *ud) {"
    start = t.index(raw_head) + len(raw_head)
    raw = t[start:t.index("\n}", start)]
    raw = _patch_exact(raw, "(*f)(L, ud);", "luaD_callnoyield(L, func, nresults);",
                       "ldo.c:direct_protected")
    raw = _patch_exact(raw, "return lj.status;", "status = lj.status;", "ldo.c:protected_status")
    start = t.index("int luaD_pcall (")
    end = t.index("\n}", start) + 2
    protected = t[start:end]
    direct = _patch_exact(protected, "int luaD_pcall (lua_State *L, Pfunc func, void *u,",
                          "static int vm_pcall (lua_State *L, StkId func, int nresults,",
                          "ldo.c:pcall_signature")
    direct = _patch_exact(direct, "  status = luaD_rawrunprotected(L, func, u);", raw.lstrip("\n"),
                          "ldo.c:pcall_body")
    t = t[:end] + "\n\n" + direct + t[end:]
    (psrc / "ldo.c").write_text(t, encoding="utf-8")

    # In the unity build, inlining the arithmetic metamethod fallback
    # duplicates luaD_call's frame setup across the numeric opcodes. Share
    # that slow path, keeping the OP_CALL and OP_TAILCALL setups inline.
    t = (csrc / "ltm.c").read_text(encoding="utf-8")
    t = _patch_exact(t, "void luaT_trybinTM (",
                     "__attribute__((noinline)) void luaT_trybinTM (",
                     "ltm.c:shared_arithmetic_fallback")
    (psrc / "ltm.c").write_text(t, encoding="utf-8")

    # 6. lvm.c: local pc register, inline short-string/array-int table get/set,
    #    VM-level monitored userdata __index fastpath, inline OP_EQ/OP_LT/OP_LE,
    #    inline fast OP_CALL (Lua-to-Lua & Lua-to-C), OP_RETURN, and OP_TFORCALL.
    t = (csrc / "lvm.c").read_text(encoding="utf-8")
    t = _patch_exact(t, "        invalidateTMcache(h);",
                     "        isaac_lua_check_lb_mutate_key(h, key);\n        invalidateTMcache(h);",
                     "lvm.c:luaV_finishset")
    t = _patch_exact(
        t,
        """/* execute a jump instruction */
#define dojump(ci,i,e) \\
  { int a = GETARG_A(i); \\
    if (a != 0) luaF_close(L, ci->u.l.base + a - 1); \\
    ci->u.l.savedpc += GETARG_sBx(i) + e; }

/* for test instructions, execute the jump instruction that follows it */
#define donextjump(ci)	{ i = *ci->u.l.savedpc; dojump(ci, i, 1); }


#define Protect(x)	{ {x;}; base = ci->u.l.base; }

#define checkGC(L,c)  \\
	{ luaC_condGC(L, L->top = (c),  /* limit of live values */ \\
                         Protect(L->top = ci->top));  /* restore top */ \\
           luai_threadyield(L); }


/* fetch an instruction and prepare its execution */
#define vmfetch()	{ \\
  i = *(ci->u.l.savedpc++); \\
  if (L->hookmask & (LUA_MASKLINE | LUA_MASKCOUNT)) \\
    Protect(luaG_traceexec(L)); \\
  ra = RA(i); /* WARNING: any stack reallocation invalidates 'ra' */ \\
  lua_assert(base == ci->u.l.base); \\
  lua_assert(base <= L->top && L->top < L->stack + L->stacksize); \\
}

#define vmdispatch(o)	switch(o)
#define vmcase(l)	case l:
#define vmbreak		break


/*
** copy of 'luaV_gettable', but protecting the call to potential
** metamethod (which can reallocate the stack)
*/
#define gettableProtected(L,t,k,v)  { const TValue *slot; \\
  if (luaV_fastget(L,t,k,slot,luaH_get)) { setobj2s(L, v, slot); } \\
  else Protect(luaV_finishget(L,t,k,v,slot)); }


/* same for 'luaV_settable' */
#define settableProtected(L,t,k,v) { const TValue *slot; \\
  if (!luaV_fastset(L,t,k,slot,luaH_get,v)) \\
    Protect(luaV_finishset(L,t,k,v,slot)); }



void luaV_execute (lua_State *L) {
  CallInfo *ci = L->ci;
  LClosure *cl;
  TValue *k;
  StkId base;
  ci->callstatus |= CIST_FRESH;  /* fresh invocation of 'luaV_execute" */
 newframe:  /* reentry point when frame changes (call/return) */
  lua_assert(ci == L->ci);
  cl = clLvalue(ci->func);  /* local reference to function's closure */
  k = cl->p->k;  /* local reference to function's constant table */
  base = ci->u.l.base;  /* local copy of function's base */""",
        """extern int isaac_lua_vm_ud_index(lua_State *L, Udata *u, TString *key, TValue *out);
extern lua_CFunction isaac_lua_ipairsaux_fn;
extern lua_CFunction isaac_lua_next_fn;

/* res precedes first and may overlap it. Move forward, then pad. A C
 * function may have moved the stack, so callers reload both addresses. */
static inline void vm_fixed_results(lua_State *L, StkId res, StkId first, int n, int wanted) {
  if (wanted) {
    if (n > 0) { setobjs2s(L, res, first); }
    else { setnilvalue(res); }
    if (wanted == 2) {
      if (n > 1) { setobjs2s(L, res + 1, first + 1); }
      else { setnilvalue(res + 1); }
    }
  }
}

static __attribute__((noinline)) const TValue *vm_getshortstr_chain(Node *n, TString *key) {
  for (;;) {
    const TValue *gk = gkey(n);
    if (ttisshrstring(gk) && eqshrstr(tsvalue(gk), key))
      return gval(n);
    int nx = gnext(n);
    if (nx == 0)
      return luaO_nilobject;
    n += nx;
  }
}

static __attribute__((always_inline)) inline const TValue *vm_fast_getshortstr(Table *t, TString *key) {
  Node *n = hashstr(t, key);
  const TValue *gk = gkey(n);
  if (__builtin_expect(ttisshrstring(gk) && eqshrstr(tsvalue(gk), key), 1))
    return gval(n);
  int nx = gnext(n);
  if (__builtin_expect(nx == 0, 1))
    return luaO_nilobject;
  n += nx;
  gk = gkey(n);
  if (ttisshrstring(gk) && eqshrstr(tsvalue(gk), key))
    return gval(n);
  nx = gnext(n);
  if (!nx) return luaO_nilobject;
  return vm_getshortstr_chain(n + nx, key);
}

/* RK fields are C for reads/SELF and B for writes. Register keys also
 * include array indices; avoid the generic hash dispatch for both forms. */
static __attribute__((always_inline)) inline const TValue *vm_fast_getrk(Table *t, const TValue *key) {
  if (__builtin_expect(ttisshrstring(key), 1))
    return vm_fast_getshortstr(t, tsvalue(key));
  if (ttisinteger(key)) {
    lua_Integer ik = ivalue(key);
    if (__builtin_expect(l_castS2U(ik) - 1u < t->sizearray, 1))
      return &t->array[ik - 1];
    Node *n = hashint(t, ik);
    if (ttisinteger(gkey(n)) && ivalue(gkey(n)) == ik)
      return gval(n);
    if (!gnext(n)) return luaO_nilobject;
    return luaH_getint(t, ik);
  }
  return luaH_get(t, key);
}

/* sync local pc register back to ci->u.l.savedpc before any call/error/GC/hook */
#define savepc() (ci->u.l.savedpc = pc)

/* execute a jump instruction */
#define dojump(ci,i,e) \\
  { int a = GETARG_A(i); \\
    if (a != 0) { savepc(); luaF_close(L, base + a - 1); } \\
    pc += GETARG_sBx(i) + e; }

/* for test instructions, execute the jump instruction that follows it */
#define donextjump(ci)	{ i = *pc; dojump(ci, i, 1); }


#define Protect(x)	{ savepc(); {x;}; base = ci->u.l.base; }

#define checkGC(L,c)  \\
	{ if (__builtin_expect(G(L)->GCdebt > 0, 0)) { \\
            savepc(); L->top = (c); luaC_step(L); L->top = ci->top; base = ci->u.l.base; \\
          } \\
          luai_threadyield(L); }


/* fetch an instruction and prepare its execution */
#define vmfetch()	{ \\
  i = *pc++; \\
  if (__builtin_expect((L->hookmask & (LUA_MASKLINE | LUA_MASKCOUNT)) != 0, 0)) { \\
    savepc(); luaG_traceexec(L); base = ci->u.l.base; pc = ci->u.l.savedpc; \\
  } \\
  ra = RA(i); /* WARNING: any stack reallocation invalidates 'ra' */ \\
  lua_assert(base == ci->u.l.base); \\
  lua_assert(base <= L->top && L->top < L->stack + L->stacksize); \\
}

#define vmdispatch(o)	switch(o)
#define vmcase(l)	case l:
#define vmbreak		break


/*
** copy of 'luaV_gettable', with inlined short-string/array-int probe and
** monitored luabridge userdata direct hit.
*/
#define gettableProtected(L,t,k,v)  { const TValue *slot; \\
  if (__builtin_expect(ttistable(t), 1)) { \\
    slot = vm_fast_getrk(hvalue(t), k); \\
    if (__builtin_expect(!ttisnil(slot), 1)) { setobj2s(L, v, slot); } \\
    else Protect(luaV_finishget(L,t,k,v,slot)); \\
  } else if (ttisfulluserdata(t) && ttisshrstring(k) && L->hookmask == 0 && \\
             uvalue(t)->metatable && (uvalue(t)->metatable->flags & LUA_TABLE_LB_MONITORED) && \\
             (savepc(), isaac_lua_vm_ud_index(L, uvalue(t), tsvalue(k), v))) { \\
    /* served directly from monitored luabridge cache */ \\
  } else { \\
    Protect(luaV_finishget(L,t,k,v,NULL)); \\
  } }


/* same for 'luaV_settable' */
#define settableProtected(L,t,k,v) { const TValue *slot; \\
  if (!luaV_fastset(L,t,k,slot,vm_fast_getrk,v)) \\
    Protect(luaV_finishset(L,t,k,v,slot)); }



void luaV_execute (lua_State *L) {
  CallInfo *ci = L->ci;
  LClosure *cl;
  TValue *k;
  StkId base;
  const Instruction *pc;
  ci->callstatus |= CIST_FRESH;  /* fresh invocation of 'luaV_execute" */
 newframe:  /* reentry point when frame changes (call/return) */
  lua_assert(ci == L->ci);
  cl = clLvalue(ci->func);  /* local reference to function's closure */
  k = cl->p->k;  /* local reference to function's constant table */
  base = ci->u.l.base;  /* local copy of function's base */
  pc = ci->u.l.savedpc;""",
        "lvm.c:header_and_fastget",
    )

    t = _patch_exact(
        t,
        """      vmcase(OP_LOADKX) {
        TValue *rb;
        lua_assert(GET_OPCODE(*ci->u.l.savedpc) == OP_EXTRAARG);
        rb = k + GETARG_Ax(*ci->u.l.savedpc++);
        setobj2s(L, ra, rb);
        vmbreak;
      }
      vmcase(OP_LOADBOOL) {
        setbvalue(ra, GETARG_B(i));
        if (GETARG_C(i)) ci->u.l.savedpc++;  /* skip next instruction (if C) */
        vmbreak;
      }""",
        """      vmcase(OP_LOADKX) {
        TValue *rb;
        lua_assert(GET_OPCODE(*pc) == OP_EXTRAARG);
        rb = k + GETARG_Ax(*pc++);
        setobj2s(L, ra, rb);
        vmbreak;
      }
      vmcase(OP_LOADBOOL) {
        setbvalue(ra, GETARG_B(i));
        if (GETARG_C(i)) pc++;  /* skip next instruction (if C) */
        vmbreak;
      }""",
        "lvm.c:loadkx_loadbool",
    )

    t = _patch_exact(
        t,
        """      vmcase(OP_NEWTABLE) {
        int b = GETARG_B(i);
        int c = GETARG_C(i);
        Table *t = luaH_new(L);
        sethvalue(L, ra, t);
        if (b != 0 || c != 0)
          luaH_resize(L, t, luaO_fb2int(b), luaO_fb2int(c));
        checkGC(L, ra + 1);
        vmbreak;
      }
      vmcase(OP_SELF) {
        const TValue *aux;
        StkId rb = RB(i);
        TValue *rc = RKC(i);
        TString *key = tsvalue(rc);  /* key must be a string */
        setobjs2s(L, ra + 1, rb);
        if (luaV_fastget(L, rb, key, aux, luaH_getstr)) {
          setobj2s(L, ra, aux);
        }
        else Protect(luaV_finishget(L, rb, rc, ra, aux));
        vmbreak;
      }""",
        """      vmcase(OP_NEWTABLE) {
        int b = GETARG_B(i);
        int c = GETARG_C(i);
        savepc();
        Table *t = luaH_new(L);
        sethvalue(L, ra, t);
        if (b != 0 || c != 0)
          luaH_resize(L, t, luaO_fb2int(b), luaO_fb2int(c));
        checkGC(L, ra + 1);
        vmbreak;
      }
      vmcase(OP_SELF) {
        StkId rb = RB(i);
        TValue *rc = RKC(i);
        setobjs2s(L, ra + 1, rb);
        gettableProtected(L, rb, rc, ra);
        vmbreak;
      }""",
        "lvm.c:newtable_self",
    )

    t = _patch_exact(
        t,
        """      vmcase(OP_MOD) {
        TValue *rb = RKB(i);
        TValue *rc = RKC(i);
        lua_Number nb; lua_Number nc;
        if (ttisinteger(rb) && ttisinteger(rc)) {
          lua_Integer ib = ivalue(rb); lua_Integer ic = ivalue(rc);
          setivalue(ra, luaV_mod(L, ib, ic));
        }
        else if (tonumber(rb, &nb) && tonumber(rc, &nc)) {
          lua_Number m;
          luai_nummod(L, nb, nc, m);
          setfltvalue(ra, m);
        }
        else { Protect(luaT_trybinTM(L, rb, rc, ra, TM_MOD)); }
        vmbreak;
      }
      vmcase(OP_IDIV) {  /* floor division */
        TValue *rb = RKB(i);
        TValue *rc = RKC(i);
        lua_Number nb; lua_Number nc;
        if (ttisinteger(rb) && ttisinteger(rc)) {
          lua_Integer ib = ivalue(rb); lua_Integer ic = ivalue(rc);
          setivalue(ra, luaV_div(L, ib, ic));
        }""",
        """      vmcase(OP_MOD) {
        TValue *rb = RKB(i);
        TValue *rc = RKC(i);
        lua_Number nb; lua_Number nc;
        if (ttisinteger(rb) && ttisinteger(rc)) {
          lua_Integer ib = ivalue(rb); lua_Integer ic = ivalue(rc);
          if (__builtin_expect(ic == 0, 0)) savepc();
          setivalue(ra, luaV_mod(L, ib, ic));
        }
        else if (tonumber(rb, &nb) && tonumber(rc, &nc)) {
          lua_Number m;
          luai_nummod(L, nb, nc, m);
          setfltvalue(ra, m);
        }
        else { Protect(luaT_trybinTM(L, rb, rc, ra, TM_MOD)); }
        vmbreak;
      }
      vmcase(OP_IDIV) {  /* floor division */
        TValue *rb = RKB(i);
        TValue *rc = RKC(i);
        lua_Number nb; lua_Number nc;
        if (ttisinteger(rb) && ttisinteger(rc)) {
          lua_Integer ib = ivalue(rb); lua_Integer ic = ivalue(rc);
          if (__builtin_expect(ic == 0, 0)) savepc();
          setivalue(ra, luaV_div(L, ib, ic));
        }""",
        "lvm.c:mod_idiv_savepc",
    )

    t = _patch_exact(
        t,
        """      vmcase(OP_EQ) {
        TValue *rb = RKB(i);
        TValue *rc = RKC(i);
        Protect(
          if (luaV_equalobj(L, rb, rc) != GETARG_A(i))
            ci->u.l.savedpc++;
          else
            donextjump(ci);
        )
        vmbreak;
      }
      vmcase(OP_LT) {
        Protect(
          if (luaV_lessthan(L, RKB(i), RKC(i)) != GETARG_A(i))
            ci->u.l.savedpc++;
          else
            donextjump(ci);
        )
        vmbreak;
      }
      vmcase(OP_LE) {
        Protect(
          if (luaV_lessequal(L, RKB(i), RKC(i)) != GETARG_A(i))
            ci->u.l.savedpc++;
          else
            donextjump(ci);
        )
        vmbreak;
      }
      vmcase(OP_TEST) {
        if (GETARG_C(i) ? l_isfalse(ra) : !l_isfalse(ra))
            ci->u.l.savedpc++;
          else
          donextjump(ci);
        vmbreak;
      }
      vmcase(OP_TESTSET) {
        TValue *rb = RB(i);
        if (GETARG_C(i) ? l_isfalse(rb) : !l_isfalse(rb))
          ci->u.l.savedpc++;
        else {
          setobjs2s(L, ra, rb);
          donextjump(ci);
        }
        vmbreak;
      }
      vmcase(OP_CALL) {
        int b = GETARG_B(i);
        int nresults = GETARG_C(i) - 1;
        if (b != 0) L->top = ra+b;  /* else previous instruction set top */
        if (luaD_precall(L, ra, nresults)) {  /* C function? */
          if (nresults >= 0)
            L->top = ci->top;  /* adjust results */
          Protect((void)0);  /* update 'base' */
        }
        else {  /* Lua function */
          ci = L->ci;
          goto newframe;  /* restart luaV_execute over new Lua function */
        }
        vmbreak;
      }
      vmcase(OP_TAILCALL) {
        int b = GETARG_B(i);
        if (b != 0) L->top = ra+b;  /* else previous instruction set top */
        lua_assert(GETARG_C(i) - 1 == LUA_MULTRET);
        if (luaD_precall(L, ra, LUA_MULTRET)) {  /* C function? */
          Protect((void)0);  /* update 'base' */
        }""",
        """      vmcase(OP_EQ) {
        TValue *rb = RKB(i);
        TValue *rc = RKC(i);
        int eq;
        if (ttisinteger(rb) && ttisinteger(rc)) eq = (ivalue(rb) == ivalue(rc));
        else if (ttisshrstring(rb) && ttisshrstring(rc)) eq = eqshrstr(tsvalue(rb), tsvalue(rc));
        else if (ttisnil(rb) || ttisnil(rc)) eq = (ttisnil(rb) && ttisnil(rc));
        else if (ttisboolean(rb) && ttisboolean(rc)) eq = (bvalue(rb) == bvalue(rc));
        else if (ttisfloat(rb) && ttisfloat(rc)) eq = luai_numeq(fltvalue(rb), fltvalue(rc));
        else if (ttnov(rb) != ttnov(rc)) eq = 0;
        else if (ttisfulluserdata(rb) && ttisfulluserdata(rc) && uvalue(rb) == uvalue(rc)) eq = 1;
        else if (ttistable(rb) && ttistable(rc) && hvalue(rb) == hvalue(rc)) eq = 1;
        else { Protect(eq = luaV_equalobj(L, rb, rc)); }
        if (eq != GETARG_A(i))
          pc++;
        else
          donextjump(ci);
        vmbreak;
      }
      vmcase(OP_LT) {
        TValue *rb = RKB(i);
        TValue *rc = RKC(i);
        int lt;
        if (ttisinteger(rb) && ttisinteger(rc)) lt = (ivalue(rb) < ivalue(rc));
        else if (ttisfloat(rb) && ttisfloat(rc)) lt = luai_numlt(fltvalue(rb), fltvalue(rc));
        else { Protect(lt = luaV_lessthan(L, rb, rc)); }
        if (lt != GETARG_A(i))
          pc++;
        else
          donextjump(ci);
        vmbreak;
      }
      vmcase(OP_LE) {
        TValue *rb = RKB(i);
        TValue *rc = RKC(i);
        int le;
        if (ttisinteger(rb) && ttisinteger(rc)) le = (ivalue(rb) <= ivalue(rc));
        else if (ttisfloat(rb) && ttisfloat(rc)) le = luai_numle(fltvalue(rb), fltvalue(rc));
        else { Protect(le = luaV_lessequal(L, rb, rc)); }
        if (le != GETARG_A(i))
          pc++;
        else
          donextjump(ci);
        vmbreak;
      }
      vmcase(OP_TEST) {
        if (GETARG_C(i) ? l_isfalse(ra) : !l_isfalse(ra))
          pc++;
        else
          donextjump(ci);
        vmbreak;
      }
      vmcase(OP_TESTSET) {
        TValue *rb = RB(i);
        if (GETARG_C(i) ? l_isfalse(rb) : !l_isfalse(rb))
          pc++;
        else {
          setobjs2s(L, ra, rb);
          donextjump(ci);
        }
        vmbreak;
      }
      vmcase(OP_CALL) {
        int b = GETARG_B(i);
        int nresults = GETARG_C(i) - 1;
        if (b != 0) L->top = ra+b;  /* else previous instruction set top */
        savepc();
        if (vm_try_lua_frame(L, ra, nresults)) {
          ci = L->ci;
          goto newframe;
        }
        if (__builtin_expect(L->hookmask == 0 && ci->next != NULL, 1)) {
          int tt = ttype(ra);
          if (tt == LUA_TLCF || tt == LUA_TCCL) {
            if (__builtin_expect((L->stack_last - L->top) > LUA_MINSTACK, 1)) {
              lua_CFunction f = (tt == LUA_TLCF) ? fvalue(ra) : clCvalue(ra)->f;
              CallInfo *nci = ci->next;
              nci->nresults = nresults;
              nci->func = ra;
              nci->top = L->top + LUA_MINSTACK;
              nci->callstatus = 0;
              L->ci = nci;
              int n = (*f)(L);
              if (__builtin_expect(L->hookmask == 0 && nresults >= 0 && nresults <= 2, 1)) {
                vm_fixed_results(L, nci->func, L->top - n, n, nresults);
                L->ci = ci;
                L->top = ci->top;
                base = ci->u.l.base;
                vmbreak;
              }
              luaD_poscall(L, nci, L->top - n, n);
              if (nresults >= 0) L->top = ci->top;
              base = ci->u.l.base;
              vmbreak;
            }
          }
        }
        if (luaD_precall(L, ra, nresults)) {  /* C function? */
          if (nresults >= 0)
            L->top = ci->top;  /* adjust results */
          base = ci->u.l.base;
        }
        else {  /* Lua function */
          ci = L->ci;
          goto newframe;  /* restart luaV_execute over new Lua function */
        }
        vmbreak;
      }
      vmcase(OP_TAILCALL) {
        int b = GETARG_B(i);
        if (b != 0) L->top = ra+b;  /* else previous instruction set top */
        lua_assert(GETARG_C(i) - 1 == LUA_MULTRET);
        savepc();
        /* Both Lua paths enter the original close/copy/CI reuse block. */
        if (!vm_try_lua_frame(L, ra, LUA_MULTRET) &&
            luaD_precall(L, ra, LUA_MULTRET)) {  /* C function? */
          base = ci->u.l.base;
        }""",
        "lvm.c:eq_lt_le_call",
    )

    t = _patch_exact(
        t,
        """      vmcase(OP_RETURN) {
        int b = GETARG_B(i);
        if (cl->p->sizep > 0) luaF_close(L, base);
        b = luaD_poscall(L, ci, ra, (b != 0 ? b - 1 : cast_int(L->top - ra)));
        if (ci->callstatus & CIST_FRESH)  /* local 'ci' still from callee */
          return;  /* external invocation: return */
        else {  /* invocation via reentry: continue execution */
          ci = L->ci;
          if (b) L->top = ci->top;
          lua_assert(isLua(ci));
          lua_assert(GET_OPCODE(*((ci)->u.l.savedpc - 1)) == OP_CALL);
          goto newframe;  /* restart luaV_execute over new Lua function */
        }
      }
      vmcase(OP_FORLOOP) {
        if (ttisinteger(ra)) {  /* integer loop? */
          lua_Integer step = ivalue(ra + 2);
          lua_Integer idx = intop(+, ivalue(ra), step); /* increment index */
          lua_Integer limit = ivalue(ra + 1);
          if ((0 < step) ? (idx <= limit) : (limit <= idx)) {
            ci->u.l.savedpc += GETARG_sBx(i);  /* jump back */
            chgivalue(ra, idx);  /* update internal index... */
            setivalue(ra + 3, idx);  /* ...and external index */
          }
        }
        else {  /* floating loop */
          lua_Number step = fltvalue(ra + 2);
          lua_Number idx = luai_numadd(L, fltvalue(ra), step); /* inc. index */
          lua_Number limit = fltvalue(ra + 1);
          if (luai_numlt(0, step) ? luai_numle(idx, limit)
                                  : luai_numle(limit, idx)) {
            ci->u.l.savedpc += GETARG_sBx(i);  /* jump back */
            chgfltvalue(ra, idx);  /* update internal index... */
            setfltvalue(ra + 3, idx);  /* ...and external index */
          }
        }
        vmbreak;
      }
      vmcase(OP_FORPREP) {
        TValue *init = ra;
        TValue *plimit = ra + 1;
        TValue *pstep = ra + 2;
        lua_Integer ilimit;
        int stopnow;
        if (ttisinteger(init) && ttisinteger(pstep) &&
            forlimit(plimit, &ilimit, ivalue(pstep), &stopnow)) {
          /* all values are integer */
          lua_Integer initv = (stopnow ? 0 : ivalue(init));
          setivalue(plimit, ilimit);
          setivalue(init, intop(-, initv, ivalue(pstep)));
        }
        else {  /* try making all values floats */
          lua_Number ninit; lua_Number nlimit; lua_Number nstep;
          if (!tonumber(plimit, &nlimit))
            luaG_runerror(L, "'for' limit must be a number");
          setfltvalue(plimit, nlimit);
          if (!tonumber(pstep, &nstep))
            luaG_runerror(L, "'for' step must be a number");
          setfltvalue(pstep, nstep);
          if (!tonumber(init, &ninit))
            luaG_runerror(L, "'for' initial value must be a number");
          setfltvalue(init, luai_numsub(L, ninit, nstep));
        }
        ci->u.l.savedpc += GETARG_sBx(i);
        vmbreak;
      }
      vmcase(OP_TFORCALL) {
        StkId cb = ra + 3;  /* call base */
        setobjs2s(L, cb+2, ra+2);
        setobjs2s(L, cb+1, ra+1);
        setobjs2s(L, cb, ra);
        L->top = cb + 3;  /* func. + 2 args (state and index) */
        Protect(luaD_call(L, cb, GETARG_C(i)));
        L->top = ci->top;
        i = *(ci->u.l.savedpc++);  /* go to next instruction */
        ra = RA(i);
        lua_assert(GET_OPCODE(i) == OP_TFORLOOP);
        goto l_tforloop;
      }
      vmcase(OP_TFORLOOP) {
        l_tforloop:
        if (!ttisnil(ra + 1)) {  /* continue loop? */
          setobjs2s(L, ra, ra + 1);  /* save control variable */
           ci->u.l.savedpc += GETARG_sBx(i);  /* jump back */
        }
        vmbreak;
      }
      vmcase(OP_SETLIST) {
        int n = GETARG_B(i);
        int c = GETARG_C(i);
        unsigned int last;
        Table *h;
        if (n == 0) n = cast_int(L->top - ra) - 1;
        if (c == 0) {
          lua_assert(GET_OPCODE(*ci->u.l.savedpc) == OP_EXTRAARG);
          c = GETARG_Ax(*ci->u.l.savedpc++);
        }
        h = hvalue(ra);
        last = ((c-1)*LFIELDS_PER_FLUSH) + n;
        if (last > h->sizearray)  /* needs more space? */
          luaH_resizearray(L, h, last);  /* preallocate it at once */
        for (; n > 0; n--) {
          TValue *val = ra+n;
          luaH_setint(L, h, last--, val);
          luaC_barrierback(L, h, val);
        }
        L->top = ci->top;  /* correct top (in case of previous open call) */
        vmbreak;
      }
      vmcase(OP_CLOSURE) {
        Proto *p = cl->p->p[GETARG_Bx(i)];
        LClosure *ncl = getcached(p, cl->upvals, base);  /* cached closure */
        if (ncl == NULL)  /* no match? */
          pushclosure(L, p, cl->upvals, base, ra);  /* create a new one */""",
        """      vmcase(OP_RETURN) {
        int b = GETARG_B(i);
        if (__builtin_expect(!(ci->callstatus & CIST_FRESH) && L->hookmask == 0 && cl->p->sizep == 0, 1)) {
          int wanted = ci->nresults;
          if (wanted == 0 || wanted == 1 ||
              (wanted == 2 && !cl->p->is_vararg && !(ci->callstatus & CIST_TAIL))) {
            int nres = (b != 0 ? b - 1 : cast_int(L->top - ra));
            vm_fixed_results(L, ci->func, ra, nres, wanted);
            ci = L->ci = ci->previous;
            L->top = ci->top;
            goto newframe;
          }
        }
        savepc();
        if (cl->p->sizep > 0) luaF_close(L, base);
        b = luaD_poscall(L, ci, ra, (b != 0 ? b - 1 : cast_int(L->top - ra)));
        if (ci->callstatus & CIST_FRESH)  /* local 'ci' still from callee */
          return;  /* external invocation: return */
        else {  /* invocation via reentry: continue execution */
          ci = L->ci;
          if (b) L->top = ci->top;
          lua_assert(isLua(ci));
          lua_assert(GET_OPCODE(*((ci)->u.l.savedpc - 1)) == OP_CALL);
          goto newframe;  /* restart luaV_execute over new Lua function */
        }
      }
      vmcase(OP_FORLOOP) {
        if (ttisinteger(ra)) {  /* integer loop? */
          lua_Integer step = ivalue(ra + 2);
          lua_Integer idx = intop(+, ivalue(ra), step); /* increment index */
          lua_Integer limit = ivalue(ra + 1);
          if ((0 < step) ? (idx <= limit) : (limit <= idx)) {
            pc += GETARG_sBx(i);  /* jump back */
            chgivalue(ra, idx);  /* update internal index... */
            setivalue(ra + 3, idx);  /* ...and external index */
          }
        }
        else {  /* floating loop */
          lua_Number step = fltvalue(ra + 2);
          lua_Number idx = luai_numadd(L, fltvalue(ra), step); /* inc. index */
          lua_Number limit = fltvalue(ra + 1);
          if (luai_numlt(0, step) ? luai_numle(idx, limit)
                                  : luai_numle(limit, idx)) {
            pc += GETARG_sBx(i);  /* jump back */
            chgfltvalue(ra, idx);  /* update internal index... */
            setfltvalue(ra + 3, idx);  /* ...and external index */
          }
        }
        vmbreak;
      }
      vmcase(OP_FORPREP) {
        TValue *init = ra;
        TValue *plimit = ra + 1;
        TValue *pstep = ra + 2;
        lua_Integer ilimit;
        int stopnow;
        if (ttisinteger(init) && ttisinteger(pstep) &&
            forlimit(plimit, &ilimit, ivalue(pstep), &stopnow)) {
          /* all values are integer */
          lua_Integer initv = (stopnow ? 0 : ivalue(init));
          setivalue(plimit, ilimit);
          setivalue(init, intop(-, initv, ivalue(pstep)));
        }
        else {  /* try making all values floats */
          lua_Number ninit; lua_Number nlimit; lua_Number nstep;
          savepc();
          if (!tonumber(plimit, &nlimit))
            luaG_runerror(L, "'for' limit must be a number");
          setfltvalue(plimit, nlimit);
          if (!tonumber(pstep, &nstep))
            luaG_runerror(L, "'for' step must be a number");
          setfltvalue(pstep, nstep);
          if (!tonumber(init, &ninit))
            luaG_runerror(L, "'for' initial value must be a number");
          setfltvalue(init, luai_numsub(L, ninit, nstep));
        }
        pc += GETARG_sBx(i);
        vmbreak;
      }
      vmcase(OP_TFORCALL) {
        StkId cb = ra + 3;  /* call base */
        int nresults = GETARG_C(i);
        if (__builtin_expect(ttislcf(ra) && L->hookmask == 0 && nresults == 2 && ttistable(ra + 1), 1)) {
          lua_CFunction f = fvalue(ra);
          Table *t = hvalue(ra + 1);
          if (f == isaac_lua_ipairsaux_fn && t->metatable == NULL && ttisinteger(ra + 2)) {
            lua_Integer idx = intop(+, ivalue(ra + 2), 1);
            const TValue *v = (l_castS2U(idx) - 1u < t->sizearray) ? &t->array[idx - 1] : luaH_getint(t, idx);
            if (!ttisnil(v)) { setivalue(cb, idx); setobj2s(L, cb + 1, v); }
            else { setnilvalue(cb); setnilvalue(cb + 1); }
            i = *pc++;
            ra = RA(i);
            lua_assert(GET_OPCODE(i) == OP_TFORLOOP);
            goto l_tforloop;
          }
          if (f == isaac_lua_next_fn) {
            savepc();
            setobjs2s(L, cb, ra + 2);
            if (!luaH_next(L, t, cb)) { setnilvalue(cb); setnilvalue(cb + 1); }
            i = *pc++;
            ra = RA(i);
            lua_assert(GET_OPCODE(i) == OP_TFORLOOP);
            goto l_tforloop;
          }
        }
        setobjs2s(L, cb+2, ra+2);
        setobjs2s(L, cb+1, ra+1);
        setobjs2s(L, cb, ra);
        L->top = cb + 3;  /* func. + 2 args (state and index) */
        savepc();
        if (__builtin_expect((ttislcf(cb) || ttisCclosure(cb)) && L->hookmask == 0 && ci->next != NULL &&
                             (L->stack_last - L->top) >= LUA_MINSTACK, 1)) {
          lua_CFunction f = ttislcf(cb) ? fvalue(cb) : clCvalue(cb)->f;
          CallInfo *nci = ci->next;
          nci->nresults = nresults;
          nci->func = cb;
          nci->top = L->top + LUA_MINSTACK;
          nci->callstatus = 0;
          L->ci = nci;
          int n = (*f)(L);
          if (__builtin_expect(L->hookmask == 0 && nresults == 2, 1)) {
            StkId res = nci->func;
            StkId first = L->top - n;
            if (n >= 2) { setobjs2s(L, res, first); setobjs2s(L, res + 1, first + 1); }
            else if (n == 1) { setobjs2s(L, res, first); setnilvalue(res + 1); }
            else { setnilvalue(res); setnilvalue(res + 1); }
            L->ci = ci;
          } else {
            luaD_poscall(L, nci, L->top - n, n);
          }
          base = ci->u.l.base;
        } else {
          luaD_call(L, cb, nresults);
          base = ci->u.l.base;
        }
        L->top = ci->top;
        i = *pc++;  /* go to next instruction */
        ra = RA(i);
        lua_assert(GET_OPCODE(i) == OP_TFORLOOP);
        goto l_tforloop;
      }
      vmcase(OP_TFORLOOP) {
        l_tforloop:
        if (!ttisnil(ra + 1)) {  /* continue loop? */
          setobjs2s(L, ra, ra + 1);  /* save control variable */
          pc += GETARG_sBx(i);  /* jump back */
        }
        vmbreak;
      }
      vmcase(OP_SETLIST) {
        int n = GETARG_B(i);
        int c = GETARG_C(i);
        unsigned int last;
        Table *h;
        if (n == 0) n = cast_int(L->top - ra) - 1;
        if (c == 0) {
          lua_assert(GET_OPCODE(*pc) == OP_EXTRAARG);
          c = GETARG_Ax(*pc++);
        }
        savepc();
        h = hvalue(ra);
        last = ((c-1)*LFIELDS_PER_FLUSH) + n;
        if (last > h->sizearray)  /* needs more space? */
          luaH_resizearray(L, h, last);  /* preallocate it at once */
        for (; n > 0; n--) {
          TValue *val = ra+n;
          luaH_setint(L, h, last--, val);
          luaC_barrierback(L, h, val);
        }
        L->top = ci->top;  /* correct top (in case of previous open call) */
        vmbreak;
      }
      vmcase(OP_CLOSURE) {
        Proto *p = cl->p->p[GETARG_Bx(i)];
        LClosure *ncl = getcached(p, cl->upvals, base);  /* cached closure */
        if (ncl == NULL) {  /* no match? */
          savepc();
          pushclosure(L, p, cl->upvals, base, ra);  /* create a new one */
        }""",
        "lvm.c:return_for_tfor_setlist_closure",
    )
    (psrc / "lvm.c").write_text(t, encoding="utf-8")

    # 7. lstrlib.c: 256-entry LUT for match_class + memchr fastpaths for
    #    [^X]*, .*, %c*, [...]* (256-bit bitmap), non-greedy `.-` + literal,
    #    and unanchored literal-prefix str_find_aux (~8.9% of FF world entry).
    t = (csrc / "lstrlib.c").read_text(encoding="utf-8")
    t = _patch_exact(
        t,
        """static int match_class (int c, int cl) {
  int res;
  switch (tolower(cl)) {
    case 'a' : res = isalpha(c); break;
    case 'c' : res = iscntrl(c); break;
    case 'd' : res = isdigit(c); break;
    case 'g' : res = isgraph(c); break;
    case 'l' : res = islower(c); break;
    case 'p' : res = ispunct(c); break;
    case 's' : res = isspace(c); break;
    case 'u' : res = isupper(c); break;
    case 'w' : res = isalnum(c); break;
    case 'x' : res = isxdigit(c); break;
    case 'z' : res = (c == 0); break;  /* deprecated option */
    default: return (cl == c);
  }
  return (islower(cl) ? res : !res);
}""",
        """static unsigned short s_pat_lut[256];
static unsigned char s_pat_lut_ready = 0;
static void pat_lut_init(void) {
  for (int c = 0; c < 256; ++c) {
    unsigned short m = 0;
    if (isalpha(c)) m |= (1u << 0);
    if (iscntrl(c)) m |= (1u << 1);
    if (isdigit(c)) m |= (1u << 2);
    if (isgraph(c)) m |= (1u << 3);
    if (islower(c)) m |= (1u << 4);
    if (ispunct(c)) m |= (1u << 5);
    if (isspace(c)) m |= (1u << 6);
    if (isupper(c)) m |= (1u << 7);
    if (isalnum(c)) m |= (1u << 8);
    if (isxdigit(c)) m |= (1u << 9);
    if (c == 0)      m |= (1u << 10);
    s_pat_lut[c] = m;
  }
  s_pat_lut_ready = 1;
}

static inline unsigned short pat_class_bit(int cl) {
  switch (cl | 32) {
    case 'a': return (1u << 0);
    case 'c': return (1u << 1);
    case 'd': return (1u << 2);
    case 'g': return (1u << 3);
    case 'l': return (1u << 4);
    case 'p': return (1u << 5);
    case 's': return (1u << 6);
    case 'u': return (1u << 7);
    case 'w': return (1u << 8);
    case 'x': return (1u << 9);
    case 'z': return (1u << 10);
    default:  return 0u;
  }
}

static inline int pat_is_plain_lit(int ch) {
  switch (ch) {
    case '^': case '$': case '*': case '+': case '?':
    case '.': case '(': case ')': case '[': case '%': case '-':
      return 0;
    default:
      return 1;
  }
}

static int match_class (int c, int cl) {
  if (!s_pat_lut_ready) pat_lut_init();
  unsigned short bit = pat_class_bit(cl);
  if (!bit) return (cl == c);
  int res = (s_pat_lut[(unsigned char)c] & bit) != 0;
  return (cl >= 'a' && cl <= 'z') ? res : !res;
}""",
        "lstrlib.c:match_class_lut",
    )
    t = _patch_exact(
        t,
        """static const char *max_expand (MatchState *ms, const char *s,
                                 const char *p, const char *ep) {
  ptrdiff_t i = 0;  /* counts maximum expand for item */
  while (singlematch(ms, s + i, p, ep))
    i++;
  /* keeps trying to match with the maximum repetitions */
  while (i>=0) {
    const char *res = match(ms, (s+i), ep+1);
    if (res) return res;
    i--;  /* else didn't match; reduce 1 repetition to try again */
  }
  return NULL;
}


static const char *min_expand (MatchState *ms, const char *s,
                                 const char *p, const char *ep) {
  for (;;) {
    const char *res = match(ms, s, ep+1);
    if (res != NULL)
      return res;
    else if (singlematch(ms, s, p, ep))
      s++;  /* try with one more repetition */
    else return NULL;
  }
}""",
        """static const char *max_expand (MatchState *ms, const char *s,
                                 const char *p, const char *ep) {
  ptrdiff_t i = 0;  /* counts maximum expand for item */
  ptrdiff_t rem = ms->src_end - s;
  if (*p == '.') {
    i = rem;
  } else if (ep - p == 4 && p[0] == '[' && p[1] == '^' && p[2] != L_ESC && p[3] == ']') {
    const char *hit = rem > 0 ? (const char *)memchr(s, uchar(p[2]), (size_t)rem) : NULL;
    i = hit ? (hit - s) : rem;
  } else if (*p == L_ESC) {
    if (!s_pat_lut_ready) pat_lut_init();
    int cl = uchar(p[1]);
    unsigned short bit = pat_class_bit(cl);
    if (bit) {
      int want = (cl >= 'a' && cl <= 'z') ? 1 : 0;
      while (i < rem && (((s_pat_lut[uchar(s[i])] & bit) != 0) == want)) i++;
    } else {
      while (i < rem && uchar(s[i]) == cl) i++;
    }
  } else if (*p == '[' && rem >= 8) {
    unsigned int bm[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    for (int c = 0; c < 256; ++c)
      if (matchbracketclass(c, p, ep - 1)) bm[c >> 5] |= (1u << (c & 31));
    while (i < rem && ((bm[uchar(s[i]) >> 5] >> (uchar(s[i]) & 31)) & 1u)) i++;
  } else {
    while (singlematch(ms, s + i, p, ep))
      i++;
  }
  /* keeps trying to match with the maximum repetitions */
  while (i>=0) {
    const char *res = match(ms, (s+i), ep+1);
    if (res) return res;
    i--;  /* else didn't match; reduce 1 repetition to try again */
  }
  return NULL;
}


static const char *min_expand (MatchState *ms, const char *s,
                                 const char *p, const char *ep) {
  if (*p == '.' && ep + 1 < ms->p_end) {
    int stop_ch = -1;
    if (pat_is_plain_lit(uchar(ep[1])) &&
        (ep + 2 == ms->p_end || (ep[2] != '*' && ep[2] != '?' && ep[2] != '-'))) {
      stop_ch = uchar(ep[1]);
    } else if (ep[1] == ')' && ep + 2 < ms->p_end && pat_is_plain_lit(uchar(ep[2])) &&
               (ep + 3 == ms->p_end || (ep[3] != '*' && ep[3] != '?' && ep[3] != '-'))) {
      for (int lv = ms->level - 1; lv >= 0; --lv) {
        if (ms->capture[lv].len == CAP_UNFINISHED) { stop_ch = uchar(ep[2]); break; }
      }
    }
    if (stop_ch >= 0) {
      while (s < ms->src_end) {
        const char *hit = (const char *)memchr(s, stop_ch, (size_t)(ms->src_end - s));
        if (!hit) return NULL;
        const char *res = match(ms, hit, ep + 1);
        if (res != NULL) return res;
        s = hit + 1;
      }
      return NULL;
    }
  }
  for (;;) {
    const char *res = match(ms, s, ep+1);
    if (res != NULL)
      return res;
    else if (singlematch(ms, s, p, ep))
      s++;  /* try with one more repetition */
    else return NULL;
  }
}""",
        "lstrlib.c:max_min_expand",
    )
    t = _patch_exact(
        t,
        """    prepstate(&ms, L, s, ls, p, lp);
    do {
      const char *res;
      reprepstate(&ms);
      if ((res=match(&ms, s1, p)) != NULL) {""",
        """    prepstate(&ms, L, s, ls, p, lp);
    int lead_ch = (!anchor && lp > 0 && pat_is_plain_lit(uchar(p[0])) &&
                   (lp == 1 || (p[1] != '*' && p[1] != '?' && p[1] != '-')))
                  ? uchar(p[0]) : -1;
    do {
      const char *res;
      if (lead_ch >= 0) {
        if (s1 >= ms.src_end) break;
        s1 = (const char *)memchr(s1, lead_ch, (size_t)(ms.src_end - s1));
        if (!s1) break;
      }
      reprepstate(&ms);
      if ((res=match(&ms, s1, p)) != NULL) {""",
        "lstrlib.c:str_find_aux_lead",
    )
    t = _patch_exact(
        t,
        """static int gmatch_aux (lua_State *L) {
  GMatchState *gm = (GMatchState *)lua_touserdata(L, lua_upvalueindex(3));
  const char *src;
  gm->ms.L = L;
  for (src = gm->src; src <= gm->ms.src_end; src++) {
    const char *e;
    reprepstate(&gm->ms);
    if ((e = match(&gm->ms, src, gm->p)) != NULL && e != gm->lastmatch) {
      gm->src = gm->lastmatch = e;
      return push_captures(&gm->ms, src, e);
    }
  }
  return 0;  /* not found */
}""",
        """static int gmatch_aux (lua_State *L) {
  GMatchState *gm = (GMatchState *)lua_touserdata(L, lua_upvalueindex(3));
  const char *src;
  const char *p = gm->p;
  size_t lp = (size_t)(gm->ms.p_end - p);
  int lead_ch = (lp > 0 && pat_is_plain_lit(uchar(p[0])) &&
                 (lp == 1 || (p[1] != '*' && p[1] != '?' && p[1] != '-')))
                ? uchar(p[0]) : -1;
  gm->ms.L = L;
  for (src = gm->src; src <= gm->ms.src_end; src++) {
    const char *e;
    if (lead_ch >= 0) {
      if (src >= gm->ms.src_end) break;
      src = (const char *)memchr(src, lead_ch, (size_t)(gm->ms.src_end - src));
      if (!src) break;
    }
    reprepstate(&gm->ms);
    if ((e = match(&gm->ms, src, p)) != NULL && e != gm->lastmatch) {
      gm->src = gm->lastmatch = e;
      return push_captures(&gm->ms, src, e);
    }
  }
  return 0;  /* not found */
}""",
        "lstrlib.c:gmatch_aux_lead",
    )
    t = _patch_exact(
        t,
        """  prepstate(&ms, L, src, srcl, p, lp);
  while (n < max_s) {
    const char *e;
    reprepstate(&ms);  /* (re)prepare state for new match */""",
        """  prepstate(&ms, L, src, srcl, p, lp);
  int lead_ch = (!anchor && lp > 0 && pat_is_plain_lit(uchar(p[0])) &&
                 (lp == 1 || (p[1] != '*' && p[1] != '?' && p[1] != '-')))
                ? uchar(p[0]) : -1;
  while (n < max_s) {
    const char *e;
    if (lead_ch >= 0) {
      if (src >= ms.src_end) break;
      const char *hit = (const char *)memchr(src, lead_ch, (size_t)(ms.src_end - src));
      if (!hit) break;
      if (hit > src) { luaL_addlstring(&b, src, (size_t)(hit - src)); src = hit; }
    }
    reprepstate(&ms);  /* (re)prepare state for new match */""",
        "lstrlib.c:str_gsub_lead",
    )
    (psrc / "lstrlib.c").write_text(t, encoding="utf-8")

    # 8b. lbaselib.c: expose ipairsaux and luaB_next function pointers so
    #     lvm.c OP_TFORCALL can inline standard ipairs/pairs table traversal.
    t = (csrc / "lbaselib.c").read_text(encoding="utf-8")
    t = _patch_exact(
        t,
        """static int luaB_ipairs (lua_State *L) {""",
        """lua_CFunction isaac_lua_ipairsaux_fn = ipairsaux;
lua_CFunction isaac_lua_next_fn = luaB_next;

static int luaB_ipairs (lua_State *L) {""",
        "lbaselib.c:export_iter_fns",
    )
    (psrc / "lbaselib.c").write_text(t, encoding="utf-8")

    # 8. lapi.c: invalidate monitored-table cache if lua_setmetatable attaches
    #    a metatable to a monitored table (e.g. making it weak via __mode).
    t = (csrc / "lapi.c").read_text(encoding="utf-8")
    t = _patch_exact(t, "    if (owner) { luaC_barrier(L, owner, L->top); }",
                     """    if (owner) {  /* aux_upvalue returns owner only for LUA_TCCL */
      isaac_lua_cache_invalidate();
      luaC_barrier(L, owner, L->top);
    }""", "lapi.c:setupvalue")
    # Only the non-yieldable arm used the f_call thunk. Keep the continuation
    # arm, saved error handler and post-call adjustment in lua_pcallk intact.
    start = t.index("struct CallS {")
    end = t.index("LUA_API int lua_pcallk", start)
    t = t[:start] + t[end:]
    t = _patch_exact(t, "  struct CallS c;", "  StkId callee;", "lapi.c:callee")
    t = _patch_exact(t, """    c.nresults = nresults;  /* do a 'conventional' protected call */
    status = luaD_pcall(L, f_call, &c, savestack(L, c.func), func);""",
                     "    status = vm_pcall(L, callee, nresults, savestack(L, callee), func);",
                     "lapi.c:pcall")
    for old in ("c.func = L->top - (nargs+1);", "ci->extra = savestack(L, c.func);",
                "luaD_call(L, c.func, nresults);"):
        t = _patch_exact(t, old, old.replace("c.func", "callee"), "lapi.c:callee_reference")
    # auxsetstr and lua_seti pass a TString* and lua_Integer respectively,
    # so neither can be tested as a TValue* or change a registry pointer key.
    for key in ("str", "n"):
        t = _patch_exact(t, f"luaV_fastset(L, t, {key},", f"luaV_fastset_nonptr(L, t, {key},",
                         "lapi.c:fastset_" + key)
    t = _patch_exact(
        t,
        """    case LUA_TTABLE: {
      hvalue(obj)->metatable = mt;""",
        """    case LUA_TTABLE: {
      isaac_lua_check_lb_mutate(hvalue(obj));
      hvalue(obj)->metatable = mt;""",
        "lapi.c:lua_setmetatable",
    )
    (psrc / "lapi.c").write_text(t, encoding="utf-8")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out-dir", type=Path, help="override archive and generated source directory")
    ap.add_argument("--build", action="store_true",
                    help="compile (requires the source to be present already)")
    ap.add_argument("--sjlj", choices=("emscripten", "wasm"), default="emscripten",
                    help="setjmp/longjmp implementation: 'emscripten' (default, output in lua/) "
                         "or 'wasm' (Wasm EH, no invoke_* JS frames; what the JSPI web profile "
                         "links, output in lua-wasmsjlj/)")
    args = ap.parse_args()

    emcc = find_emcc()
    print("emcc              : %s" % (emcc or "NOT FOUND"))
    print("source directory  : %s  %s" % (
        SRC_DIR, "present" if SRC_DIR.exists() else "ABSENT"))
    print("tarball           : %s  %s" % (
        TARBALL, "present" if TARBALL.exists() else "ABSENT"))
    print()
    print("defines that MUST be set:")
    for d, why in DEFINES:
        print("   -D%-18s %s" % (d, why))
    print("defines that MUST NOT be set:")
    for d, why in FORBIDDEN:
        print("   %-19s %s" % (d, why))
    print()
    print("ABI the build has to reproduce (measured from the shipped DLL):")
    for k, v in expected_abi().items():
        print("   %-22s %s" % (k, v))
    print()
    print("The static assertions in src/host_lua.c enforce these at compile "
          "time, so a mismatched build fails to compile rather than corrupting "
          "values at runtime.")
    print()

    if not SRC_DIR.exists() and TARBALL.exists():
        # the tarball's top-level directory is lua-5.3.3/, so extracting into
        # the input root gives SRC_DIR, where build_selftest.py and
        # build_boot.py look for lua.h (tools/lua-5.3.3/src)
        print("extracting %s ..." % TARBALL.name)
        with tarfile.open(TARBALL) as tf:
            if hasattr(tarfile, "data_filter"):
                tf.extractall(SRC_DIR.parent, filter="data")
            else:
                tf.extractall(SRC_DIR.parent)
        if not SRC_DIR.exists():
            print("cannot use %s: it has no top-level %s/" % (TARBALL, SRC_DIR.name))
            return 2

    if not args.build:
        print("Dry run. Place the source and re-run with --build.")
        print("  source: https://www.lua.org/ftp/lua-5.3.3.tar.gz (~303 KB)")
        print("  NOTE: this script does not download it. Fetching is an action "
              "that needs the operator's explicit go-ahead.")
        return 0

    if not SRC_DIR.exists():
        print("cannot build: %s is absent" % SRC_DIR)
        return 2
    if not emcc:
        print("cannot build: emcc not found")
        return 2

    csrc = SRC_DIR / "src"
    build = args.out_dir or build_dir(args.sjlj)
    build.mkdir(parents=True, exist_ok=True)
    objs, errors = [], 0
    for name in CORE:
        f = csrc / (name + ".c")
        if not f.exists():
            print("missing source: %s" % f)
            errors += 1
    if errors:
        print("\n%d source files missing" % errors)
        return 1

    inputs = lua_inputs(emcc, args.sjlj, csrc)
    # Generate patched hot-path Lua sources into build/src/ (leaves tools/ untouched).
    psrc = build / "src"
    _generate_patched_src(csrc, psrc)

    # Generate the unity core TU in the build directory (leaves tools/ untouched).
    unity_c = build / "lua_core.c"
    unity_lines = ["/* Generated by lua_build.py -- Lua 5.3.3 core amalgamation for -O3 inlining. */\n"]
    for name in VM_UNITY:
        unity_lines.append('#include "%s.c"\n' % name)
    unity_c.write_text("".join(unity_lines), encoding="utf-8")

    # Separate archive object with weak fallback definitions for the host_lua_gcstate
    # hooks so standalone liblua.a links cleanly without risking intra-TU inlining.
    weak_c = build / "lua_hooks_weak.c"
    weak_c.write_text(
        """/* Generated by lua_build.py -- weak defaults overridden by host_lua_gcstate.c. */
#include "lstate.h"
__attribute__((weak)) void isaac_lua_cache_invalidate(void) {}
__attribute__((weak)) int isaac_lua_vm_ud_index(lua_State *L, Udata *u, TString *key, TValue *out) {
  (void)L; (void)u; (void)key; (void)out;
  return 0;
}
__attribute__((weak)) lua_CFunction isaac_lua_ipairsaux_fn = NULL;
__attribute__((weak)) lua_CFunction isaac_lua_next_fn = NULL;
""",
        encoding="utf-8",
    )

    leaves_c = build / "lb_leaves.c"
    _write_leaf_bytes(leaves_c)
    units = [("lua_core", unity_c), ("lua_hooks_weak", weak_c), ("lb_leaves", leaves_c)] + [
        (name, psrc / (name + ".c")) for name in STDLIBS
    ]
    for name, src_file in units:
        obj = build / (name + ".o")
        cmd = [emcc, "-c"] + CFLAGS + sjlj_cflags(args.sjlj) + ["-I", str(psrc)]
        for d, _ in DEFINES:
            cmd += ["-D" + d]
        cmd += [str(src_file), "-o", str(obj)]
        r = subprocess.run(cmd, capture_output=True, text=True)
        msg = (r.stderr or "") + (r.stdout or "")
        if r.returncode != 0:
            errors += 1
            print("%s: FAILED" % name)
            for line in msg.splitlines():
                if "error:" in line:
                    print("   ", line)
        else:
            for line in msg.splitlines():
                if "warning:" in line:
                    print("%s: %s" % (name, line))
            objs.append(str(obj))
    if errors:
        print("\n%d source files failed" % errors)
        return 1

    lib = build / "liblua.a"
    if lib.exists():
        lib.unlink()
    ar = str(Path(emcc).with_name("emar.exe"))
    if not Path(ar).exists():
        ar = str(Path(emcc).with_name("emar"))
    r = subprocess.run([ar, "rcs", str(lib)] + objs, capture_output=True, text=True)
    if r.returncode != 0:
        print("archive failed:", (r.stderr or "")[:400])
        return 1
    receipt = lib.with_suffix(".receipt.json")
    receipt.write_text(json.dumps(lua_receipt(lib, inputs), indent=2, sort_keys=True) + "\n",
                       encoding="utf-8")
    print("built %s (%d objects, %d bytes)" % (lib, len(objs), lib.stat().st_size))
    print()
    print("Now rebuild the host layer; host_lua.c picks up lua.h automatically:")
    print("   EMCC_CFLAGS='-I%s' python scripts/recomp/host/build_selftest.py"
          % csrc)
    return 0


if __name__ == "__main__":
    sys.exit(main())
