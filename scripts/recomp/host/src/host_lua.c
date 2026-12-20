/* host_lua.c -- the 59-symbol Lua binding.
 *
 * 14,011 call sites, 62.2% of all IAT traffic, and 95% of the remaining
 * unwired exposure. The ABI groundwork is settled (stock upstream 5.3.3,
 * default numeric config, cdecl throughout), so this is construction.
 *
 * THREE THINGS THAT WOULD SILENTLY CORRUPT EVERYTHING IF GOT WRONG
 *
 * 1. C FUNCTIONS FLOW BOTH WAYS. lua_pushcclosure (1,064 sites) hands Lua a
 *    GUEST function pointer -- a lifted-code VA. Lua would later call it as a
 *    host `int (*)(lua_State *)`, which is not what it is. Every guest
 *    lua_CFunction therefore goes through a TRAMPOLINE that builds a CpuState
 *    and re-enters guest code properly.
 *
 *    The obvious trampoline design -- one shared host function plus an extra
 *    upvalue holding the guest VA -- is WRONG here. Prepending an upvalue
 *    shifts every lua_upvalueindex(i) the guest computes (the macro is
 *    LUA_REGISTRYINDEX - i, expanded inside guest code, so it cannot be
 *    intercepted), and appending one cannot be located without knowing the
 *    upvalue count. So instead there is a POOL of distinct trampolines, each
 *    hard-coding its own slot. Upvalue indices are left exactly as the guest
 *    expects, and pool exhaustion is loud rather than silent.
 *
 * 2. LUA MUST ALLOCATE IN THE GUEST ARENA. Lua's objects are reachable from
 *    guest pointers (lua_State*, userdata, string bodies), so they have to be
 *    guest-addressable. Routing Lua's allocator to the host allocator would
 *    put every Lua object above the guard -- the same correctness bug already
 *    caught with guest malloc, but affecting 14,011 call sites instead of one.
 *
 * 3. THE RETURN CONVENTIONS DIFFER BY TYPE. lua_Number (double) returns in
 *    st(0); lua_Integer (long long) returns in EDX:EAX; and a 64-bit by-value
 *    argument occupies TWO stack slots, which is why lua_rawgeti(L,int,int64)
 *    has a 16-byte argument area. These are encoded once, below, rather than
 *    per symbol.
 *
 * Build: see scripts/recomp/host/lua_build.py. Compiles to a loud stub layer
 * when lua.h is absent, so the host module still links.
 */

#include "isaac_host.h"
#include "shim_decls.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__has_include)
#  if __has_include("lua.h")
#    define ISAAC_HAVE_LUA 1
#  endif
#endif

#ifdef ISAAC_HAVE_LUA
#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"

/* ---- the ABI gate ------------------------------------------------------
 * Measured from the shipped DLL. A silent mismatch here corrupts everything
 * downstream and is very hard to trace back, so it is a compile error.
 * LUAL_NUMSIZES = sizeof(lua_Integer)*16 + sizeof(lua_Number) = 8*16+8 = 136.
 * The only combination yielding 136 is Integer 8 / Number 8. */
_Static_assert(sizeof(lua_Number) == 8, "lua_Number must be double (no LUA_32BITS)");
_Static_assert(sizeof(lua_Integer) == 8, "lua_Integer must be long long");
_Static_assert(LUAL_NUMSIZES == 136, "LUAL_NUMSIZES must be 0x88 = 136");
_Static_assert(LUAI_MAXSTACK == 1000000, "LUAI_MAXSTACK must be 1000000");
_Static_assert(LUA_IDSIZE == 60, "LUA_IDSIZE must be 60");
_Static_assert(LUA_EXTRASPACE == 4, "LUA_EXTRASPACE must be 4 (32-bit build)");
/* LUA_COMPAT_5_2 changes the exported surface. Upstream's own Makefile ships
 * it ON; this DLL was built with it OFF, so following upstream's default
 * breaks the ABI. */
#ifdef LUA_COMPAT_5_2
#error "LUA_COMPAT_5_2 must NOT be defined: the shipped DLL was built without it"
#endif
#ifdef LUA_32BITS
#error "LUA_32BITS must NOT be defined"
#endif

/* ---- guest pointer plumbing -------------------------------------------- */

#define L_ARG(n)   ((lua_State *)isaac_g(isaac_arg(cpu, (n))))
#define I_ARG(n)   ((int)isaac_arg(cpu, (n)))
#define S_ARG(n)   (isaac_is_guest_va(isaac_arg(cpu, (n)))                     \
                        ? (const char *)isaac_g(isaac_arg(cpu, (n))) : NULL)
#define P_ARG(n)   ((void *)isaac_g(isaac_arg(cpu, (n))))

/* A 64-bit by-value argument occupies two stack slots. */
static lua_Integer i64_arg(const CpuState *cpu, unsigned slot) {
    uint64_t lo = isaac_arg(cpu, slot), hi = isaac_arg(cpu, slot + 1);
    return (lua_Integer)(lo | (hi << 32));
}
static lua_Number num_arg(const CpuState *cpu, unsigned slot) {
    uint64_t lo = isaac_arg(cpu, slot), hi = isaac_arg(cpu, slot + 1);
    uint64_t b = lo | (hi << 32);
    lua_Number d;
    memcpy(&d, &b, 8);
    return d;
}
/* lua_Number returns in st(0); the lifter models x87 as a double in the low
 * 8 bytes, so this is a plain 8-byte store. */
static void ret_num(CpuState *cpu, lua_Number v) { memcpy(cpu->ST0, &v, 8); }
/* lua_Integer returns in EDX:EAX. */
static void ret_int(CpuState *cpu, lua_Integer v) {
    cpu->EAX = (uint32_t)(uint64_t)v;
    cpu->EDX = (uint32_t)((uint64_t)v >> 32);
}
static void ret_ptr(CpuState *cpu, const void *p) {
    cpu->EAX = p ? isaac_va(p) : 0;
}

/* ---- 2. the allocator --------------------------------------------------- */

extern uint32_t isaac_guest_alloc(uint32_t n);
extern void     isaac_guest_free(uint32_t p);
extern uint32_t isaac_guest_realloc(uint32_t p, uint32_t n);

/* Exact 16-byte slots. Keep the original quarter/eighth low-RAM caps
 * and bypass the medium bins there. On desktop the bursty 32-byte class
 * gets most of the extra space. Including 32 bytes per slot for guest
 * headers, rounding and unsplittable tails, parked bytes stay below 1.6 MiB. */
#define LUA_SLAB_CLASSES 64u
#define LUA_SLAB_MAX     (LUA_SLAB_CLASSES * 16u)
static uint16_t lua_slab_cap[LUA_SLAB_CLASSES];
static void lua_slab_init(int level) {
    static const uint16_t base[] = {
        384, 3072, 1024, 512, 192, 192, 128, 1024,
         96,  896,   64, 128,  64,  64,  64,  256
    };
    const unsigned shift = level >= 2 ? 3u : level > 0 ? 2u : 0u;
    for (unsigned c = 0; c < sizeof base / sizeof base[0]; ++c)
        lua_slab_cap[c] = base[c] >> shift;
    if (!shift) {
        lua_slab_cap[0] = 768;
        lua_slab_cap[1] = 12288;
        lua_slab_cap[320 / 16 - 1] = 16;
        lua_slab_cap[384 / 16 - 1] = 16;
        lua_slab_cap[512 / 16 - 1] = 64;
        lua_slab_cap[768 / 16 - 1] = 8;
        lua_slab_cap[1024 / 16 - 1] = 32;
    }
}

static inline int lua_slab_size(size_t n) {
    return n - 1u < LUA_SLAB_MAX && lua_slab_cap[(n - 1u) >> 4] != 0;
}

static void    *g_lua_slab_head[LUA_SLAB_CLASSES];
static uint16_t g_lua_slab_len[LUA_SLAB_CLASSES];
static int      g_lua_slab_mode = -1;
static uint32_t g_lua_slab_hits, g_lua_slab_misses;

static inline int lua_slab_enabled(void) {
    if (__builtin_expect(g_lua_slab_mode < 0, 0)) {
        const char *e = getenv("ISAAC_LUA_SLAB");
        g_lua_slab_mode = (e && *e == '0') ? 0 : 1;
        const char *lr = getenv("ISAAC_LOW_RAM");
        lua_slab_init(lr ? atoi(lr) : 0);
    }
    return g_lua_slab_mode;
}

void isaac_lua_slab_flush(void) {
    for (unsigned c = 0; c < LUA_SLAB_CLASSES; ++c) {
        void *p = g_lua_slab_head[c];
        g_lua_slab_head[c] = NULL;
        g_lua_slab_len[c] = 0u;
        while (p) {
            void *next;
            memcpy(&next, p, sizeof next);
            isaac_guest_free_lua(isaac_va(p));
            p = next;
        }
    }
}

void isaac_lua_slab_counts(uint32_t out[3]) {
    uint32_t parked = 0u;
    for (unsigned c = 0; c < LUA_SLAB_CLASSES; ++c) parked += g_lua_slab_len[c];
    out[0] = g_lua_slab_hits;
    out[1] = g_lua_slab_misses;
    out[2] = parked;
}

static inline void *lua_slab_pop(unsigned c) {
    void *p = g_lua_slab_head[c];
    if (__builtin_expect(p != NULL, 1)) {
        void *next;
        memcpy(&next, p, sizeof next);
        g_lua_slab_head[c] = next;
        --g_lua_slab_len[c];
        ++g_lua_slab_hits;
        return p;
    }
    ++g_lua_slab_misses;
    uint32_t va = isaac_guest_alloc((c + 1u) << 4);
    if (__builtin_expect(!va, 0)) {
        isaac_lua_slab_flush();
        va = isaac_guest_alloc((c + 1u) << 4);
    }
    return va ? isaac_g(va) : NULL;
}

static inline void lua_slab_push(void *ptr, unsigned c) {
    if (__builtin_expect(g_lua_slab_len[c] < lua_slab_cap[c], 1)) {
        void *head = g_lua_slab_head[c];
        memcpy(ptr, &head, sizeof head);
        g_lua_slab_head[c] = ptr;
        ++g_lua_slab_len[c];
    } else {
        isaac_guest_free_lua(isaac_va(ptr));
    }
}

static void *isaac_lua_alloc(void *ud, void *ptr, size_t osize, size_t nsize) {
    (void)ud;
    if (__builtin_expect(!lua_slab_enabled(), 0)) {
        if (nsize == 0) {
            if (ptr) isaac_guest_free_lua(isaac_va(ptr));
            return NULL;
        }
        uint32_t p = ptr ? isaac_guest_realloc(isaac_va(ptr), (uint32_t)nsize)
                         : isaac_guest_alloc((uint32_t)nsize);
        return p ? isaac_g(p) : NULL;
    }
    if (nsize == 0) {
        if (ptr) {
            if (lua_slab_size(osize))
                lua_slab_push(ptr, (unsigned)((osize - 1u) >> 4));
            else
                isaac_guest_free_lua(isaac_va(ptr));
        }
        return NULL;
    }
    if (ptr == NULL) {
        if (lua_slab_size(nsize))
            return lua_slab_pop((unsigned)((nsize - 1u) >> 4));
        uint32_t va = isaac_guest_alloc((uint32_t)nsize);
        if (__builtin_expect(!va, 0)) {
            isaac_lua_slab_flush();
            va = isaac_guest_alloc((uint32_t)nsize);
        }
        return va ? isaac_g(va) : NULL;
    }
    /* Realloc path: Lua always passes the exact previous allocation size in osize. */
    const int old_small = lua_slab_size(osize);
    const int new_small = lua_slab_size(nsize);
    if (old_small && new_small) {
        const unsigned oc = (unsigned)((osize - 1u) >> 4);
        const unsigned nc = (unsigned)((nsize - 1u) >> 4);
        if (oc == nc) return ptr; /* fits in existing slab slot */
        void *np = lua_slab_pop(nc);
        if (!np) {
            if (nc > oc) return NULL;
            /* Lua forbids a failed shrink. The old block fits even if a
             * fresh allocation failed after draining every freelist. */
            uint32_t va = isaac_guest_realloc(isaac_va(ptr), (nc + 1u) << 4);
            return va ? isaac_g(va) : ptr;
        }
        memcpy(np, ptr, osize < nsize ? osize : nsize);
        lua_slab_push(ptr, oc);
        return np;
    }
    /* The desktop medium bins are sparse. Either direction can now be a
     * shrink, and a failed growth must leave the original block intact. */
    if (old_small && nsize > osize) {
        uint32_t va = isaac_guest_alloc((uint32_t)nsize);
        if (__builtin_expect(!va, 0)) {
            isaac_lua_slab_flush();
            va = isaac_guest_alloc((uint32_t)nsize);
        }
        if (!va) return NULL;
        void *np = isaac_g(va);
        memcpy(np, ptr, osize);
        lua_slab_push(ptr, (unsigned)((osize - 1u) >> 4));
        return np;
    }
    if (new_small) {
        const unsigned nc = (unsigned)((nsize - 1u) >> 4);
        void *np = lua_slab_pop(nc);
        if (np) {
            memcpy(np, ptr, nsize < osize ? nsize : osize);
            isaac_guest_free_lua(isaac_va(ptr));
            return np;
        }
        if (nsize > osize) return NULL;
        /* Shrinking must never fail in Lua: fall back to in-place guest realloc
         * sized to the target slab class so later frees still match class nc. */
        uint32_t va = isaac_guest_realloc(isaac_va(ptr), (nc + 1u) << 4);
        return va ? isaac_g(va) : ptr;
    }
    uint32_t va = isaac_guest_realloc(isaac_va(ptr), (uint32_t)nsize);
    if (__builtin_expect(!va, 0)) {
        isaac_lua_slab_flush();
        va = isaac_guest_realloc(isaac_va(ptr), (uint32_t)nsize);
    }
    return va ? isaac_g(va) : NULL;
}

/* ---- 1. the trampoline pool --------------------------------------------- */

#define LUA_TRAMPOLINES 2048

typedef void (*isaac_lifted_fn_t)(CpuState *restrict);
__attribute__((weak)) isaac_lifted_fn_t isaac_lifted_lookup(uint32_t va) { (void)va; return NULL; }
__attribute__((weak)) void isaac_guest_call_fn(isaac_lifted_fn_t fn, CpuState *restrict cpu, const void *saved_jmp) {
    (void)fn; (void)cpu; (void)saved_jmp;
}
extern void isaac_lua_keys_reset(void);
extern void isaac_lua_cache_invalidate(void);
extern int  isaac_lua_keys_ready(lua_State *L);
extern void isaac_lua_keys_init(lua_State *L);
extern int  isaac_lua_getclass_fast(lua_State *L, int index, const void *key_ptr,
                                    const void *flag_ptr, int may_be_const, void **ud_out);
extern int  isaac_lua_index_fast(lua_State *L, lua_CFunction *getter_fn, void **getter_uv0);
extern int  isaac_lua_endclass_lookup(lua_State *L);
extern int  isaac_lua_endclass_index_fast(lua_State *L, lua_CFunction *getter_fn,
                                          void **getter_uv0, int *was_endclass);
extern int  isaac_lua_index_static_fast(lua_State *L, lua_CFunction *getter_fn, void **getter_uv0);
extern int  isaac_lua_newindex_fast(lua_State *L);
extern void *isaac_lua_new_ud_fast(lua_State *L, size_t sz, const void *reg_key, uint32_t vt);
extern uint32_t isaac_lua_cache_epoch(void);

static uint32_t g_tramp_va[LUA_TRAMPOLINES];   /* guest lua_CFunction VA */
static uint32_t g_tramp_gckey[LUA_TRAMPOLINES]; /* round 114: the key, when the function is a luabridge __gc (1d) */
static isaac_lifted_fn_t g_tramp_fn[LUA_TRAMPOLINES]; /* cached lifted entry for direct call */
static unsigned g_tramp_n;

/* Direct-mapped cache for guest functions invoked via isaac_lua_guest_invoke
 * and native luabridge method thunks. */
#define INVOKE_CACHE 256u
static struct { uint32_t va; isaac_lifted_fn_t fn; } g_invoke_cache[INVOKE_CACHE];
static inline isaac_lifted_fn_t lookup_cached_lifted(uint32_t va) {
    const unsigned h = ((va >> 2) ^ (va >> 10)) & (INVOKE_CACHE - 1u);
    if (g_invoke_cache[h].va == va) return g_invoke_cache[h].fn;
    isaac_lifted_fn_t fn = isaac_lifted_lookup(va);
    if (fn) { g_invoke_cache[h].va = va; g_invoke_cache[h].fn = fn; }
    return fn;
}

/* Initialise only the CpuState prefix a cdecl/thiscall guest entry can read
 * (GPRs, flags incl. DF=0, segment/FS_OFFSET, EIP, x87/FPU state) instead of
 * zeroing all ~2.7 KB including ZMM0..31 / DR / CR / BND registers. */
static inline void cpu_init_fast(CpuState *cpu) {
    memset(cpu, 0, offsetof(CpuState, EIP) + sizeof(cpu->EIP));
    memset(cpu->ST0, 0, 8);
#ifdef ISAAC_HAVE_LIFTER_STATE
    memset(&cpu->C0, 0, offsetof(CpuState, xmmTmp1) - offsetof(CpuState, C0));
#endif
    cpu->FS_OFFSET = ISAAC_TEB_VA;
}

/* ---- 1b. where a guest C function's frame goes ---------------------------
 *
 * Round 100. Each trampoline used to run its guest function on a stack window
 * fixed by its slot (TOP - 0x8000 - slot * 0x400), whatever the guest stack
 * already held. A guest C function that re-enters itself through Lua then
 * starts on its own live frame: the game's `include` (0x00860000) runs a mod
 * file, and a file that calls `include` again (StageAPI's library.lua,
 * room.lua and reimpl.lua; More Special Rooms in Greed's lib.lua) overwrote
 * the outer include's locals, return address and saved registers. Its
 * std::strings were then freed twice ("[heap] double free"), the guest heap
 * corrupted and the boot hung.
 *
 * Every other host->guest call goes just below the caller's live ESP; this now
 * does too. Each Lua shim records the guest ESP it was called with (the
 * innermost guest code inside Lua), and a trampoline starts LUA_GUEST_GAP
 * below the innermost record. Any shim can reach a trampoline -- a __gc
 * finalizer, a metamethod, an error handler -- so every shim records.
 *
 * A Lua error longjmps past these records, and past the epilogue of the
 * trampoline's isaac_guest_call, which would have put g_guest_call_esp and the
 * guest jmp_buf back (round 95's C++ catch reads both). A record is therefore
 * dropped once the host stack is back at or above it -- a live record encloses
 * the current host frame, so it sits strictly above it -- and the oldest
 * dropped trampoline's entry state is the state of the call control is back
 * in. Missing a dead record only leaves a frame lower than needed. */
#include <setjmp.h>
#include <stdint.h>
#include <stdlib.h>
extern uint32_t g_guest_call_esp;
extern void isaac_guest_jmp_save(void *dst);
extern void isaac_guest_jmp_restore(const void *src);

#define LUA_NEST_MAX   512u      /* Lua stops C nesting at LUAI_MAXCCALLS = 200 */
#define LUA_GUEST_GAP  0x400u

static struct { uintptr_t host; uint32_t esp; } g_shim_rec[LUA_NEST_MAX];
static unsigned g_shim_n;
static struct { uintptr_t host; uint32_t call_esp; jmp_buf jmp; } g_call_rec[LUA_NEST_MAX];
static unsigned g_call_n;

static void lua_nest_prune(uintptr_t here) {
    while (g_shim_n && g_shim_rec[g_shim_n - 1].host <= here) --g_shim_n;
    if (g_call_n && g_call_rec[g_call_n - 1].host <= here) {
        unsigned i = g_call_n - 1;
        while (i && g_call_rec[i - 1].host <= here) --i;
        g_guest_call_esp = g_call_rec[i].call_esp;
        isaac_guest_jmp_restore(g_call_rec[i].jmp);
        g_call_n = i;
    }
}

/* A shim's own record sits at its own frame, so the prune on its way out
 * drops it along with whatever its Lua call abandoned. */
static void lua_shim_enter(uintptr_t here, uint32_t esp) {
    lua_nest_prune(here);
    const unsigned n = g_shim_n;
    if (n >= LUA_NEST_MAX) { isaac_shutdown("Lua shims nested deeper than LUA_NEST_MAX"); abort(); }
    g_shim_rec[n].host = here;
    g_shim_rec[n].esp = esp;
    g_shim_n = n + 1;
}

static int call_guest_fn(lua_State *L, uint32_t fn, unsigned slot) {
    volatile char anchor = 0;
    const uintptr_t here = (uintptr_t)&anchor;
    CpuState cpu;
    lua_nest_prune(here);
    cpu_init_fast(&cpu);
    if (g_shim_n) {
        cpu.ESP = (g_shim_rec[g_shim_n - 1].esp - LUA_GUEST_GAP) & ~0xFu;
    } else {
        /* Lua entered by host code, not through a shim: no guest frame to
         * stay below (only the selftest does this) */
        static int said;
        if (!said++) isaac_log("[isaac][lua] a guest C function called with no guest caller: the slot window");
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x8000 - slot * 0x400;
    }
    cpu.ESP -= 4;
    isaac_w32(cpu.ESP, isaac_va(L));      /* the sole argument, cdecl */
    cpu.ESP -= 4;
    isaac_w32(cpu.ESP, 0);                /* return address */
    const unsigned d = g_call_n;
    if (d >= LUA_NEST_MAX) { isaac_shutdown("guest C functions nested deeper than LUA_NEST_MAX"); abort(); }
    g_call_rec[d].host = here;
    g_call_rec[d].call_esp = g_guest_call_esp;
    isaac_guest_jmp_save(g_call_rec[d].jmp);
    g_call_n = d + 1;
    isaac_lifted_fn_t lfn = NULL;
    if (slot < LUA_TRAMPOLINES && g_tramp_va[slot] == fn) {
        lfn = g_tramp_fn[slot];
        if (!lfn) { lfn = isaac_lifted_lookup(fn); if (lfn) g_tramp_fn[slot] = lfn; }
    }
    if (lfn) isaac_guest_call_fn(lfn, &cpu, g_call_rec[d].jmp);
    else     isaac_guest_call(fn, &cpu);
    g_call_n = d;                         /* isaac_guest_call put the state back itself */
    return (int)cpu.EAX;                  /* number of results */
}
static int lb_gc_native(lua_State *L, unsigned slot);     /* 1d */
static int call_guest_cfunction(lua_State *L, unsigned slot) {
    if (g_tramp_gckey[slot]) return lb_gc_native(L, slot);
    return call_guest_fn(L, g_tramp_va[slot], slot);
}

/* Round 102: the same two things for host code that is not a trampoline
 * (host_rgon.c).
 *
 * A host function Lua called -- a native of the REPENTOGON-compatible layer --
 * calls a guest function: the frame goes where a trampoline's would, the
 * arguments are pushed right to left over a return address of 0, and the call
 * is recorded so a Lua error raised below it puts the guest-call state back.
 * The caller sets the registers (ECX for a thiscall) and reads the results
 * out of the same CpuState. */
void isaac_lua_guest_invoke(uint32_t fn, CpuState *cpu, const uint32_t *args, unsigned nargs) {
    volatile char anchor = 0;
    const uintptr_t here = (uintptr_t)&anchor;
    lua_nest_prune(here);
    cpu->FS_OFFSET = ISAAC_TEB_VA;
    cpu->ESP = g_shim_n ? (g_shim_rec[g_shim_n - 1].esp - LUA_GUEST_GAP) & ~0xFu
                        : ISAAC_STACK_TOP_VA - 0x8000u;
    for (unsigned i = nargs; i > 0; --i) { cpu->ESP -= 4; isaac_w32(cpu->ESP, args[i - 1]); }
    cpu->ESP -= 4;
    isaac_w32(cpu->ESP, 0);               /* return address */
    const unsigned d = g_call_n;
    if (d >= LUA_NEST_MAX) { isaac_shutdown("guest C functions nested deeper than LUA_NEST_MAX"); abort(); }
    g_call_rec[d].host = here;
    g_call_rec[d].call_esp = g_guest_call_esp;
    isaac_guest_jmp_save(g_call_rec[d].jmp);
    g_call_n = d + 1;
    isaac_lifted_fn_t lfn = lookup_cached_lifted(fn);
    if (lfn) isaac_guest_call_fn(lfn, cpu, g_call_rec[d].jmp);
    else     isaac_guest_call(fn, cpu);
    g_call_n = d;
}

/* Same as isaac_lua_guest_invoke, also reserving `scratch_bytes` (16-byte
 * aligned) above the call frame on the guest stack and passing its guest VA
 * as the first stack argument (for struct-returning calls like Vector* out
 * and EntityList::QueryType). */
static uint32_t lua_guest_invoke_with_scratch(uint32_t fn, CpuState *cpu,
                                              uint32_t scratch_bytes,
                                              const uint32_t *extra_args, unsigned n_extra) {
    volatile char anchor = 0;
    const uintptr_t here = (uintptr_t)&anchor;
    lua_nest_prune(here);
    cpu->FS_OFFSET = ISAAC_TEB_VA;
    uint32_t sp = g_shim_n ? (g_shim_rec[g_shim_n - 1].esp - LUA_GUEST_GAP) & ~0xFu
                           : ISAAC_STACK_TOP_VA - 0x8000u;
    uint32_t scratch_va = (sp - ((scratch_bytes + 15u) & ~15u)) & ~0xFu;
    cpu->ESP = scratch_va;
    for (unsigned i = n_extra; i > 0; --i) { cpu->ESP -= 4; isaac_w32(cpu->ESP, extra_args[i - 1]); }
    cpu->ESP -= 4;
    isaac_w32(cpu->ESP, scratch_va);      /* first stack arg: out pointer */
    cpu->ESP -= 4;
    isaac_w32(cpu->ESP, 0);               /* return address */
    const unsigned d = g_call_n;
    if (d >= LUA_NEST_MAX) { isaac_shutdown("guest C functions nested deeper than LUA_NEST_MAX"); abort(); }
    g_call_rec[d].host = here;
    g_call_rec[d].call_esp = g_guest_call_esp;
    isaac_guest_jmp_save(g_call_rec[d].jmp);
    g_call_n = d + 1;
    isaac_lifted_fn_t lfn = lookup_cached_lifted(fn);
    if (lfn) isaac_guest_call_fn(lfn, cpu, g_call_rec[d].jmp);
    else     isaac_guest_call(fn, cpu);
    g_call_n = d;
    return scratch_va;
}

/* Variant reserving `scratch_bytes`, copying `in_bytes` from `in_buf` to
 * `scratch_va + in_off`, and pushing `nargs` pointers `scratch_va + arg_offs[i]`
 * right-to-left (for by-value Vector* argument copies like Sprite:Render and
 * Vector binary operators). */
static uint32_t lua_guest_invoke_scratch_ptrs(uint32_t fn, CpuState *cpu,
                                              uint32_t scratch_bytes,
                                              uint32_t in_off, const void *in_buf, uint32_t in_bytes,
                                              const uint32_t *arg_offs, unsigned nargs) {
    volatile char anchor = 0;
    const uintptr_t here = (uintptr_t)&anchor;
    lua_nest_prune(here);
    cpu->FS_OFFSET = ISAAC_TEB_VA;
    uint32_t sp = g_shim_n ? (g_shim_rec[g_shim_n - 1].esp - LUA_GUEST_GAP) & ~0xFu
                           : ISAAC_STACK_TOP_VA - 0x8000u;
    uint32_t scratch_va = (sp - ((scratch_bytes + 15u) & ~15u)) & ~0xFu;
    if (in_bytes && in_buf) memcpy(isaac_g(scratch_va + in_off), in_buf, in_bytes);
    cpu->ESP = scratch_va;
    for (unsigned i = nargs; i > 0; --i) {
        cpu->ESP -= 4;
        isaac_w32(cpu->ESP, scratch_va + arg_offs[i - 1]);
    }
    cpu->ESP -= 4;
    isaac_w32(cpu->ESP, 0);               /* return address */
    const unsigned d = g_call_n;
    if (d >= LUA_NEST_MAX) { isaac_shutdown("guest C functions nested deeper than LUA_NEST_MAX"); abort(); }
    g_call_rec[d].host = here;
    g_call_rec[d].call_esp = g_guest_call_esp;
    isaac_guest_jmp_save(g_call_rec[d].jmp);
    g_call_n = d + 1;
    isaac_lifted_fn_t lfn = lookup_cached_lifted(fn);
    if (lfn) isaac_guest_call_fn(lfn, cpu, g_call_rec[d].jmp);
    else     isaac_guest_call(fn, cpu);
    g_call_n = d;
    return scratch_va;
}

/* Variant reserving `scratch_bytes`, copying `in_bytes` into scratch[0..],
 * passing &scratch as arg 0, and pushing `extra_args` after it (e.g.
 * Sprite::SetFrame(const std::string&, int32)). */
static void lua_guest_invoke_scratch_in(uint32_t fn, CpuState *cpu,
                                        uint32_t scratch_bytes,
                                        const void *in_buf, uint32_t in_bytes,
                                        const uint32_t *extra_args, unsigned n_extra) {
    volatile char anchor = 0;
    const uintptr_t here = (uintptr_t)&anchor;
    lua_nest_prune(here);
    cpu->FS_OFFSET = ISAAC_TEB_VA;
    uint32_t sp = g_shim_n ? (g_shim_rec[g_shim_n - 1].esp - LUA_GUEST_GAP) & ~0xFu
                           : ISAAC_STACK_TOP_VA - 0x8000u;
    uint32_t scratch_va = (sp - ((scratch_bytes + 15u) & ~15u)) & ~0xFu;
    if (in_bytes && in_buf) memcpy(isaac_g(scratch_va), in_buf, in_bytes);
    cpu->ESP = scratch_va;
    for (unsigned i = n_extra; i > 0; --i) { cpu->ESP -= 4; isaac_w32(cpu->ESP, extra_args[i - 1]); }
    cpu->ESP -= 4;
    isaac_w32(cpu->ESP, scratch_va);
    cpu->ESP -= 4;
    isaac_w32(cpu->ESP, 0);
    const unsigned d = g_call_n;
    if (d >= LUA_NEST_MAX) { isaac_shutdown("guest C functions nested deeper than LUA_NEST_MAX"); abort(); }
    g_call_rec[d].host = here;
    g_call_rec[d].call_esp = g_guest_call_esp;
    isaac_guest_jmp_save(g_call_rec[d].jmp);
    g_call_n = d + 1;
    isaac_lifted_fn_t lfn = lookup_cached_lifted(fn);
    if (lfn) isaac_guest_call_fn(lfn, cpu, g_call_rec[d].jmp);
    else     isaac_guest_call(fn, cpu);
    g_call_n = d;
}

/* Guest code that enters Lua WITHOUT a shim: a hook of the layer runs inside
 * a lifted function and calls a Lua handler itself. The guest frames live at
 * that moment are below every record the shims made, so a trampoline placed
 * from those records would land on them; the hook records its own guest ESP
 * for as long as its Lua call lasts, exactly as a shim does. */
void isaac_lua_host_enter(uintptr_t here, uint32_t guest_esp) { lua_shim_enter(here, guest_esp); }
void isaac_lua_host_leave(uintptr_t here) { lua_nest_prune(here); }

/* The selftest's view of the records: the innermost shim's guest ESP (0 when
 * none) and the two depths. */
uint32_t isaac_lua_nest_probe(unsigned *shims, unsigned *calls) {
    if (shims) *shims = g_shim_n;
    if (calls) *calls = g_call_n;
    return g_shim_n ? g_shim_rec[g_shim_n - 1].esp : 0u;
}

/* 512 DISTINCT static functions. Lua compares closure identities by the
 * lua_CFunction pointer, so two different guest functions must never share
 * one host address. The calls below use single tokens ONLY: passing `b+0`
 * into TRAMP (whose body pastes `isaac_lua_tramp_##n`) is undefined
 * behaviour -- clang pastes the first token and leaks the rest
 * (`isaac_lua_tramp_0+0 +0`), corrupting every entry. This cost one round
 * trip when the binding was first compiled for real. */
#define TRAMP(n) static int isaac_lua_tramp_##n(lua_State *L) { \
    return call_guest_cfunction(L, n); }
    TRAMP(0) TRAMP(1) TRAMP(2) TRAMP(3) TRAMP(4) TRAMP(5) TRAMP(6) TRAMP(7)
    TRAMP(8) TRAMP(9) TRAMP(10) TRAMP(11) TRAMP(12) TRAMP(13) TRAMP(14) TRAMP(15)
    TRAMP(16) TRAMP(17) TRAMP(18) TRAMP(19) TRAMP(20) TRAMP(21) TRAMP(22) TRAMP(23)
    TRAMP(24) TRAMP(25) TRAMP(26) TRAMP(27) TRAMP(28) TRAMP(29) TRAMP(30) TRAMP(31)
    TRAMP(32) TRAMP(33) TRAMP(34) TRAMP(35) TRAMP(36) TRAMP(37) TRAMP(38) TRAMP(39)
    TRAMP(40) TRAMP(41) TRAMP(42) TRAMP(43) TRAMP(44) TRAMP(45) TRAMP(46) TRAMP(47)
    TRAMP(48) TRAMP(49) TRAMP(50) TRAMP(51) TRAMP(52) TRAMP(53) TRAMP(54) TRAMP(55)
    TRAMP(56) TRAMP(57) TRAMP(58) TRAMP(59) TRAMP(60) TRAMP(61) TRAMP(62) TRAMP(63)
    TRAMP(64) TRAMP(65) TRAMP(66) TRAMP(67) TRAMP(68) TRAMP(69) TRAMP(70) TRAMP(71)
    TRAMP(72) TRAMP(73) TRAMP(74) TRAMP(75) TRAMP(76) TRAMP(77) TRAMP(78) TRAMP(79)
    TRAMP(80) TRAMP(81) TRAMP(82) TRAMP(83) TRAMP(84) TRAMP(85) TRAMP(86) TRAMP(87)
    TRAMP(88) TRAMP(89) TRAMP(90) TRAMP(91) TRAMP(92) TRAMP(93) TRAMP(94) TRAMP(95)
    TRAMP(96) TRAMP(97) TRAMP(98) TRAMP(99) TRAMP(100) TRAMP(101) TRAMP(102) TRAMP(103)
    TRAMP(104) TRAMP(105) TRAMP(106) TRAMP(107) TRAMP(108) TRAMP(109) TRAMP(110) TRAMP(111)
    TRAMP(112) TRAMP(113) TRAMP(114) TRAMP(115) TRAMP(116) TRAMP(117) TRAMP(118) TRAMP(119)
    TRAMP(120) TRAMP(121) TRAMP(122) TRAMP(123) TRAMP(124) TRAMP(125) TRAMP(126) TRAMP(127)
    TRAMP(128) TRAMP(129) TRAMP(130) TRAMP(131) TRAMP(132) TRAMP(133) TRAMP(134) TRAMP(135)
    TRAMP(136) TRAMP(137) TRAMP(138) TRAMP(139) TRAMP(140) TRAMP(141) TRAMP(142) TRAMP(143)
    TRAMP(144) TRAMP(145) TRAMP(146) TRAMP(147) TRAMP(148) TRAMP(149) TRAMP(150) TRAMP(151)
    TRAMP(152) TRAMP(153) TRAMP(154) TRAMP(155) TRAMP(156) TRAMP(157) TRAMP(158) TRAMP(159)
    TRAMP(160) TRAMP(161) TRAMP(162) TRAMP(163) TRAMP(164) TRAMP(165) TRAMP(166) TRAMP(167)
    TRAMP(168) TRAMP(169) TRAMP(170) TRAMP(171) TRAMP(172) TRAMP(173) TRAMP(174) TRAMP(175)
    TRAMP(176) TRAMP(177) TRAMP(178) TRAMP(179) TRAMP(180) TRAMP(181) TRAMP(182) TRAMP(183)
    TRAMP(184) TRAMP(185) TRAMP(186) TRAMP(187) TRAMP(188) TRAMP(189) TRAMP(190) TRAMP(191)
    TRAMP(192) TRAMP(193) TRAMP(194) TRAMP(195) TRAMP(196) TRAMP(197) TRAMP(198) TRAMP(199)
    TRAMP(200) TRAMP(201) TRAMP(202) TRAMP(203) TRAMP(204) TRAMP(205) TRAMP(206) TRAMP(207)
    TRAMP(208) TRAMP(209) TRAMP(210) TRAMP(211) TRAMP(212) TRAMP(213) TRAMP(214) TRAMP(215)
    TRAMP(216) TRAMP(217) TRAMP(218) TRAMP(219) TRAMP(220) TRAMP(221) TRAMP(222) TRAMP(223)
    TRAMP(224) TRAMP(225) TRAMP(226) TRAMP(227) TRAMP(228) TRAMP(229) TRAMP(230) TRAMP(231)
    TRAMP(232) TRAMP(233) TRAMP(234) TRAMP(235) TRAMP(236) TRAMP(237) TRAMP(238) TRAMP(239)
    TRAMP(240) TRAMP(241) TRAMP(242) TRAMP(243) TRAMP(244) TRAMP(245) TRAMP(246) TRAMP(247)
    TRAMP(248) TRAMP(249) TRAMP(250) TRAMP(251) TRAMP(252) TRAMP(253) TRAMP(254) TRAMP(255)
    TRAMP(256) TRAMP(257) TRAMP(258) TRAMP(259) TRAMP(260) TRAMP(261) TRAMP(262) TRAMP(263)
    TRAMP(264) TRAMP(265) TRAMP(266) TRAMP(267) TRAMP(268) TRAMP(269) TRAMP(270) TRAMP(271)
    TRAMP(272) TRAMP(273) TRAMP(274) TRAMP(275) TRAMP(276) TRAMP(277) TRAMP(278) TRAMP(279)
    TRAMP(280) TRAMP(281) TRAMP(282) TRAMP(283) TRAMP(284) TRAMP(285) TRAMP(286) TRAMP(287)
    TRAMP(288) TRAMP(289) TRAMP(290) TRAMP(291) TRAMP(292) TRAMP(293) TRAMP(294) TRAMP(295)
    TRAMP(296) TRAMP(297) TRAMP(298) TRAMP(299) TRAMP(300) TRAMP(301) TRAMP(302) TRAMP(303)
    TRAMP(304) TRAMP(305) TRAMP(306) TRAMP(307) TRAMP(308) TRAMP(309) TRAMP(310) TRAMP(311)
    TRAMP(312) TRAMP(313) TRAMP(314) TRAMP(315) TRAMP(316) TRAMP(317) TRAMP(318) TRAMP(319)
    TRAMP(320) TRAMP(321) TRAMP(322) TRAMP(323) TRAMP(324) TRAMP(325) TRAMP(326) TRAMP(327)
    TRAMP(328) TRAMP(329) TRAMP(330) TRAMP(331) TRAMP(332) TRAMP(333) TRAMP(334) TRAMP(335)
    TRAMP(336) TRAMP(337) TRAMP(338) TRAMP(339) TRAMP(340) TRAMP(341) TRAMP(342) TRAMP(343)
    TRAMP(344) TRAMP(345) TRAMP(346) TRAMP(347) TRAMP(348) TRAMP(349) TRAMP(350) TRAMP(351)
    TRAMP(352) TRAMP(353) TRAMP(354) TRAMP(355) TRAMP(356) TRAMP(357) TRAMP(358) TRAMP(359)
    TRAMP(360) TRAMP(361) TRAMP(362) TRAMP(363) TRAMP(364) TRAMP(365) TRAMP(366) TRAMP(367)
    TRAMP(368) TRAMP(369) TRAMP(370) TRAMP(371) TRAMP(372) TRAMP(373) TRAMP(374) TRAMP(375)
    TRAMP(376) TRAMP(377) TRAMP(378) TRAMP(379) TRAMP(380) TRAMP(381) TRAMP(382) TRAMP(383)
    TRAMP(384) TRAMP(385) TRAMP(386) TRAMP(387) TRAMP(388) TRAMP(389) TRAMP(390) TRAMP(391)
    TRAMP(392) TRAMP(393) TRAMP(394) TRAMP(395) TRAMP(396) TRAMP(397) TRAMP(398) TRAMP(399)
    TRAMP(400) TRAMP(401) TRAMP(402) TRAMP(403) TRAMP(404) TRAMP(405) TRAMP(406) TRAMP(407)
    TRAMP(408) TRAMP(409) TRAMP(410) TRAMP(411) TRAMP(412) TRAMP(413) TRAMP(414) TRAMP(415)
    TRAMP(416) TRAMP(417) TRAMP(418) TRAMP(419) TRAMP(420) TRAMP(421) TRAMP(422) TRAMP(423)
    TRAMP(424) TRAMP(425) TRAMP(426) TRAMP(427) TRAMP(428) TRAMP(429) TRAMP(430) TRAMP(431)
    TRAMP(432) TRAMP(433) TRAMP(434) TRAMP(435) TRAMP(436) TRAMP(437) TRAMP(438) TRAMP(439)
    TRAMP(440) TRAMP(441) TRAMP(442) TRAMP(443) TRAMP(444) TRAMP(445) TRAMP(446) TRAMP(447)
    TRAMP(448) TRAMP(449) TRAMP(450) TRAMP(451) TRAMP(452) TRAMP(453) TRAMP(454) TRAMP(455)
    TRAMP(456) TRAMP(457) TRAMP(458) TRAMP(459) TRAMP(460) TRAMP(461) TRAMP(462) TRAMP(463)
    TRAMP(464) TRAMP(465) TRAMP(466) TRAMP(467) TRAMP(468) TRAMP(469) TRAMP(470) TRAMP(471)
    TRAMP(472) TRAMP(473) TRAMP(474) TRAMP(475) TRAMP(476) TRAMP(477) TRAMP(478) TRAMP(479)
    TRAMP(480) TRAMP(481) TRAMP(482) TRAMP(483) TRAMP(484) TRAMP(485) TRAMP(486) TRAMP(487)
    TRAMP(488) TRAMP(489) TRAMP(490) TRAMP(491) TRAMP(492) TRAMP(493) TRAMP(494) TRAMP(495)
    TRAMP(496) TRAMP(497) TRAMP(498) TRAMP(499) TRAMP(500) TRAMP(501) TRAMP(502) TRAMP(503)
    TRAMP(504) TRAMP(505) TRAMP(506) TRAMP(507) TRAMP(508) TRAMP(509) TRAMP(510) TRAMP(511)
    TRAMP(512) TRAMP(513) TRAMP(514) TRAMP(515) TRAMP(516) TRAMP(517) TRAMP(518) TRAMP(519)
    TRAMP(520) TRAMP(521) TRAMP(522) TRAMP(523) TRAMP(524) TRAMP(525) TRAMP(526) TRAMP(527)
    TRAMP(528) TRAMP(529) TRAMP(530) TRAMP(531) TRAMP(532) TRAMP(533) TRAMP(534) TRAMP(535)
    TRAMP(536) TRAMP(537) TRAMP(538) TRAMP(539) TRAMP(540) TRAMP(541) TRAMP(542) TRAMP(543)
    TRAMP(544) TRAMP(545) TRAMP(546) TRAMP(547) TRAMP(548) TRAMP(549) TRAMP(550) TRAMP(551)
    TRAMP(552) TRAMP(553) TRAMP(554) TRAMP(555) TRAMP(556) TRAMP(557) TRAMP(558) TRAMP(559)
    TRAMP(560) TRAMP(561) TRAMP(562) TRAMP(563) TRAMP(564) TRAMP(565) TRAMP(566) TRAMP(567)
    TRAMP(568) TRAMP(569) TRAMP(570) TRAMP(571) TRAMP(572) TRAMP(573) TRAMP(574) TRAMP(575)
    TRAMP(576) TRAMP(577) TRAMP(578) TRAMP(579) TRAMP(580) TRAMP(581) TRAMP(582) TRAMP(583)
    TRAMP(584) TRAMP(585) TRAMP(586) TRAMP(587) TRAMP(588) TRAMP(589) TRAMP(590) TRAMP(591)
    TRAMP(592) TRAMP(593) TRAMP(594) TRAMP(595) TRAMP(596) TRAMP(597) TRAMP(598) TRAMP(599)
    TRAMP(600) TRAMP(601) TRAMP(602) TRAMP(603) TRAMP(604) TRAMP(605) TRAMP(606) TRAMP(607)
    TRAMP(608) TRAMP(609) TRAMP(610) TRAMP(611) TRAMP(612) TRAMP(613) TRAMP(614) TRAMP(615)
    TRAMP(616) TRAMP(617) TRAMP(618) TRAMP(619) TRAMP(620) TRAMP(621) TRAMP(622) TRAMP(623)
    TRAMP(624) TRAMP(625) TRAMP(626) TRAMP(627) TRAMP(628) TRAMP(629) TRAMP(630) TRAMP(631)
    TRAMP(632) TRAMP(633) TRAMP(634) TRAMP(635) TRAMP(636) TRAMP(637) TRAMP(638) TRAMP(639)
    TRAMP(640) TRAMP(641) TRAMP(642) TRAMP(643) TRAMP(644) TRAMP(645) TRAMP(646) TRAMP(647)
    TRAMP(648) TRAMP(649) TRAMP(650) TRAMP(651) TRAMP(652) TRAMP(653) TRAMP(654) TRAMP(655)
    TRAMP(656) TRAMP(657) TRAMP(658) TRAMP(659) TRAMP(660) TRAMP(661) TRAMP(662) TRAMP(663)
    TRAMP(664) TRAMP(665) TRAMP(666) TRAMP(667) TRAMP(668) TRAMP(669) TRAMP(670) TRAMP(671)
    TRAMP(672) TRAMP(673) TRAMP(674) TRAMP(675) TRAMP(676) TRAMP(677) TRAMP(678) TRAMP(679)
    TRAMP(680) TRAMP(681) TRAMP(682) TRAMP(683) TRAMP(684) TRAMP(685) TRAMP(686) TRAMP(687)
    TRAMP(688) TRAMP(689) TRAMP(690) TRAMP(691) TRAMP(692) TRAMP(693) TRAMP(694) TRAMP(695)
    TRAMP(696) TRAMP(697) TRAMP(698) TRAMP(699) TRAMP(700) TRAMP(701) TRAMP(702) TRAMP(703)
    TRAMP(704) TRAMP(705) TRAMP(706) TRAMP(707) TRAMP(708) TRAMP(709) TRAMP(710) TRAMP(711)
    TRAMP(712) TRAMP(713) TRAMP(714) TRAMP(715) TRAMP(716) TRAMP(717) TRAMP(718) TRAMP(719)
    TRAMP(720) TRAMP(721) TRAMP(722) TRAMP(723) TRAMP(724) TRAMP(725) TRAMP(726) TRAMP(727)
    TRAMP(728) TRAMP(729) TRAMP(730) TRAMP(731) TRAMP(732) TRAMP(733) TRAMP(734) TRAMP(735)
    TRAMP(736) TRAMP(737) TRAMP(738) TRAMP(739) TRAMP(740) TRAMP(741) TRAMP(742) TRAMP(743)
    TRAMP(744) TRAMP(745) TRAMP(746) TRAMP(747) TRAMP(748) TRAMP(749) TRAMP(750) TRAMP(751)
    TRAMP(752) TRAMP(753) TRAMP(754) TRAMP(755) TRAMP(756) TRAMP(757) TRAMP(758) TRAMP(759)
    TRAMP(760) TRAMP(761) TRAMP(762) TRAMP(763) TRAMP(764) TRAMP(765) TRAMP(766) TRAMP(767)
    TRAMP(768) TRAMP(769) TRAMP(770) TRAMP(771) TRAMP(772) TRAMP(773) TRAMP(774) TRAMP(775)
    TRAMP(776) TRAMP(777) TRAMP(778) TRAMP(779) TRAMP(780) TRAMP(781) TRAMP(782) TRAMP(783)
    TRAMP(784) TRAMP(785) TRAMP(786) TRAMP(787) TRAMP(788) TRAMP(789) TRAMP(790) TRAMP(791)
    TRAMP(792) TRAMP(793) TRAMP(794) TRAMP(795) TRAMP(796) TRAMP(797) TRAMP(798) TRAMP(799)
    TRAMP(800) TRAMP(801) TRAMP(802) TRAMP(803) TRAMP(804) TRAMP(805) TRAMP(806) TRAMP(807)
    TRAMP(808) TRAMP(809) TRAMP(810) TRAMP(811) TRAMP(812) TRAMP(813) TRAMP(814) TRAMP(815)
    TRAMP(816) TRAMP(817) TRAMP(818) TRAMP(819) TRAMP(820) TRAMP(821) TRAMP(822) TRAMP(823)
    TRAMP(824) TRAMP(825) TRAMP(826) TRAMP(827) TRAMP(828) TRAMP(829) TRAMP(830) TRAMP(831)
    TRAMP(832) TRAMP(833) TRAMP(834) TRAMP(835) TRAMP(836) TRAMP(837) TRAMP(838) TRAMP(839)
    TRAMP(840) TRAMP(841) TRAMP(842) TRAMP(843) TRAMP(844) TRAMP(845) TRAMP(846) TRAMP(847)
    TRAMP(848) TRAMP(849) TRAMP(850) TRAMP(851) TRAMP(852) TRAMP(853) TRAMP(854) TRAMP(855)
    TRAMP(856) TRAMP(857) TRAMP(858) TRAMP(859) TRAMP(860) TRAMP(861) TRAMP(862) TRAMP(863)
    TRAMP(864) TRAMP(865) TRAMP(866) TRAMP(867) TRAMP(868) TRAMP(869) TRAMP(870) TRAMP(871)
    TRAMP(872) TRAMP(873) TRAMP(874) TRAMP(875) TRAMP(876) TRAMP(877) TRAMP(878) TRAMP(879)
    TRAMP(880) TRAMP(881) TRAMP(882) TRAMP(883) TRAMP(884) TRAMP(885) TRAMP(886) TRAMP(887)
    TRAMP(888) TRAMP(889) TRAMP(890) TRAMP(891) TRAMP(892) TRAMP(893) TRAMP(894) TRAMP(895)
    TRAMP(896) TRAMP(897) TRAMP(898) TRAMP(899) TRAMP(900) TRAMP(901) TRAMP(902) TRAMP(903)
    TRAMP(904) TRAMP(905) TRAMP(906) TRAMP(907) TRAMP(908) TRAMP(909) TRAMP(910) TRAMP(911)
    TRAMP(912) TRAMP(913) TRAMP(914) TRAMP(915) TRAMP(916) TRAMP(917) TRAMP(918) TRAMP(919)
    TRAMP(920) TRAMP(921) TRAMP(922) TRAMP(923) TRAMP(924) TRAMP(925) TRAMP(926) TRAMP(927)
    TRAMP(928) TRAMP(929) TRAMP(930) TRAMP(931) TRAMP(932) TRAMP(933) TRAMP(934) TRAMP(935)
    TRAMP(936) TRAMP(937) TRAMP(938) TRAMP(939) TRAMP(940) TRAMP(941) TRAMP(942) TRAMP(943)
    TRAMP(944) TRAMP(945) TRAMP(946) TRAMP(947) TRAMP(948) TRAMP(949) TRAMP(950) TRAMP(951)
    TRAMP(952) TRAMP(953) TRAMP(954) TRAMP(955) TRAMP(956) TRAMP(957) TRAMP(958) TRAMP(959)
    TRAMP(960) TRAMP(961) TRAMP(962) TRAMP(963) TRAMP(964) TRAMP(965) TRAMP(966) TRAMP(967)
    TRAMP(968) TRAMP(969) TRAMP(970) TRAMP(971) TRAMP(972) TRAMP(973) TRAMP(974) TRAMP(975)
    TRAMP(976) TRAMP(977) TRAMP(978) TRAMP(979) TRAMP(980) TRAMP(981) TRAMP(982) TRAMP(983)
    TRAMP(984) TRAMP(985) TRAMP(986) TRAMP(987) TRAMP(988) TRAMP(989) TRAMP(990) TRAMP(991)
    TRAMP(992) TRAMP(993) TRAMP(994) TRAMP(995) TRAMP(996) TRAMP(997) TRAMP(998) TRAMP(999)
    TRAMP(1000) TRAMP(1001) TRAMP(1002) TRAMP(1003) TRAMP(1004) TRAMP(1005) TRAMP(1006) TRAMP(1007)
    TRAMP(1008) TRAMP(1009) TRAMP(1010) TRAMP(1011) TRAMP(1012) TRAMP(1013) TRAMP(1014) TRAMP(1015)
    TRAMP(1016) TRAMP(1017) TRAMP(1018) TRAMP(1019) TRAMP(1020) TRAMP(1021) TRAMP(1022) TRAMP(1023)
    TRAMP(1024) TRAMP(1025) TRAMP(1026) TRAMP(1027) TRAMP(1028) TRAMP(1029) TRAMP(1030) TRAMP(1031)
    TRAMP(1032) TRAMP(1033) TRAMP(1034) TRAMP(1035) TRAMP(1036) TRAMP(1037) TRAMP(1038) TRAMP(1039)
    TRAMP(1040) TRAMP(1041) TRAMP(1042) TRAMP(1043) TRAMP(1044) TRAMP(1045) TRAMP(1046) TRAMP(1047)
    TRAMP(1048) TRAMP(1049) TRAMP(1050) TRAMP(1051) TRAMP(1052) TRAMP(1053) TRAMP(1054) TRAMP(1055)
    TRAMP(1056) TRAMP(1057) TRAMP(1058) TRAMP(1059) TRAMP(1060) TRAMP(1061) TRAMP(1062) TRAMP(1063)
    TRAMP(1064) TRAMP(1065) TRAMP(1066) TRAMP(1067) TRAMP(1068) TRAMP(1069) TRAMP(1070) TRAMP(1071)
    TRAMP(1072) TRAMP(1073) TRAMP(1074) TRAMP(1075) TRAMP(1076) TRAMP(1077) TRAMP(1078) TRAMP(1079)
    TRAMP(1080) TRAMP(1081) TRAMP(1082) TRAMP(1083) TRAMP(1084) TRAMP(1085) TRAMP(1086) TRAMP(1087)
    TRAMP(1088) TRAMP(1089) TRAMP(1090) TRAMP(1091) TRAMP(1092) TRAMP(1093) TRAMP(1094) TRAMP(1095)
    TRAMP(1096) TRAMP(1097) TRAMP(1098) TRAMP(1099) TRAMP(1100) TRAMP(1101) TRAMP(1102) TRAMP(1103)
    TRAMP(1104) TRAMP(1105) TRAMP(1106) TRAMP(1107) TRAMP(1108) TRAMP(1109) TRAMP(1110) TRAMP(1111)
    TRAMP(1112) TRAMP(1113) TRAMP(1114) TRAMP(1115) TRAMP(1116) TRAMP(1117) TRAMP(1118) TRAMP(1119)
    TRAMP(1120) TRAMP(1121) TRAMP(1122) TRAMP(1123) TRAMP(1124) TRAMP(1125) TRAMP(1126) TRAMP(1127)
    TRAMP(1128) TRAMP(1129) TRAMP(1130) TRAMP(1131) TRAMP(1132) TRAMP(1133) TRAMP(1134) TRAMP(1135)
    TRAMP(1136) TRAMP(1137) TRAMP(1138) TRAMP(1139) TRAMP(1140) TRAMP(1141) TRAMP(1142) TRAMP(1143)
    TRAMP(1144) TRAMP(1145) TRAMP(1146) TRAMP(1147) TRAMP(1148) TRAMP(1149) TRAMP(1150) TRAMP(1151)
    TRAMP(1152) TRAMP(1153) TRAMP(1154) TRAMP(1155) TRAMP(1156) TRAMP(1157) TRAMP(1158) TRAMP(1159)
    TRAMP(1160) TRAMP(1161) TRAMP(1162) TRAMP(1163) TRAMP(1164) TRAMP(1165) TRAMP(1166) TRAMP(1167)
    TRAMP(1168) TRAMP(1169) TRAMP(1170) TRAMP(1171) TRAMP(1172) TRAMP(1173) TRAMP(1174) TRAMP(1175)
    TRAMP(1176) TRAMP(1177) TRAMP(1178) TRAMP(1179) TRAMP(1180) TRAMP(1181) TRAMP(1182) TRAMP(1183)
    TRAMP(1184) TRAMP(1185) TRAMP(1186) TRAMP(1187) TRAMP(1188) TRAMP(1189) TRAMP(1190) TRAMP(1191)
    TRAMP(1192) TRAMP(1193) TRAMP(1194) TRAMP(1195) TRAMP(1196) TRAMP(1197) TRAMP(1198) TRAMP(1199)
    TRAMP(1200) TRAMP(1201) TRAMP(1202) TRAMP(1203) TRAMP(1204) TRAMP(1205) TRAMP(1206) TRAMP(1207)
    TRAMP(1208) TRAMP(1209) TRAMP(1210) TRAMP(1211) TRAMP(1212) TRAMP(1213) TRAMP(1214) TRAMP(1215)
    TRAMP(1216) TRAMP(1217) TRAMP(1218) TRAMP(1219) TRAMP(1220) TRAMP(1221) TRAMP(1222) TRAMP(1223)
    TRAMP(1224) TRAMP(1225) TRAMP(1226) TRAMP(1227) TRAMP(1228) TRAMP(1229) TRAMP(1230) TRAMP(1231)
    TRAMP(1232) TRAMP(1233) TRAMP(1234) TRAMP(1235) TRAMP(1236) TRAMP(1237) TRAMP(1238) TRAMP(1239)
    TRAMP(1240) TRAMP(1241) TRAMP(1242) TRAMP(1243) TRAMP(1244) TRAMP(1245) TRAMP(1246) TRAMP(1247)
    TRAMP(1248) TRAMP(1249) TRAMP(1250) TRAMP(1251) TRAMP(1252) TRAMP(1253) TRAMP(1254) TRAMP(1255)
    TRAMP(1256) TRAMP(1257) TRAMP(1258) TRAMP(1259) TRAMP(1260) TRAMP(1261) TRAMP(1262) TRAMP(1263)
    TRAMP(1264) TRAMP(1265) TRAMP(1266) TRAMP(1267) TRAMP(1268) TRAMP(1269) TRAMP(1270) TRAMP(1271)
    TRAMP(1272) TRAMP(1273) TRAMP(1274) TRAMP(1275) TRAMP(1276) TRAMP(1277) TRAMP(1278) TRAMP(1279)
    TRAMP(1280) TRAMP(1281) TRAMP(1282) TRAMP(1283) TRAMP(1284) TRAMP(1285) TRAMP(1286) TRAMP(1287)
    TRAMP(1288) TRAMP(1289) TRAMP(1290) TRAMP(1291) TRAMP(1292) TRAMP(1293) TRAMP(1294) TRAMP(1295)
    TRAMP(1296) TRAMP(1297) TRAMP(1298) TRAMP(1299) TRAMP(1300) TRAMP(1301) TRAMP(1302) TRAMP(1303)
    TRAMP(1304) TRAMP(1305) TRAMP(1306) TRAMP(1307) TRAMP(1308) TRAMP(1309) TRAMP(1310) TRAMP(1311)
    TRAMP(1312) TRAMP(1313) TRAMP(1314) TRAMP(1315) TRAMP(1316) TRAMP(1317) TRAMP(1318) TRAMP(1319)
    TRAMP(1320) TRAMP(1321) TRAMP(1322) TRAMP(1323) TRAMP(1324) TRAMP(1325) TRAMP(1326) TRAMP(1327)
    TRAMP(1328) TRAMP(1329) TRAMP(1330) TRAMP(1331) TRAMP(1332) TRAMP(1333) TRAMP(1334) TRAMP(1335)
    TRAMP(1336) TRAMP(1337) TRAMP(1338) TRAMP(1339) TRAMP(1340) TRAMP(1341) TRAMP(1342) TRAMP(1343)
    TRAMP(1344) TRAMP(1345) TRAMP(1346) TRAMP(1347) TRAMP(1348) TRAMP(1349) TRAMP(1350) TRAMP(1351)
    TRAMP(1352) TRAMP(1353) TRAMP(1354) TRAMP(1355) TRAMP(1356) TRAMP(1357) TRAMP(1358) TRAMP(1359)
    TRAMP(1360) TRAMP(1361) TRAMP(1362) TRAMP(1363) TRAMP(1364) TRAMP(1365) TRAMP(1366) TRAMP(1367)
    TRAMP(1368) TRAMP(1369) TRAMP(1370) TRAMP(1371) TRAMP(1372) TRAMP(1373) TRAMP(1374) TRAMP(1375)
    TRAMP(1376) TRAMP(1377) TRAMP(1378) TRAMP(1379) TRAMP(1380) TRAMP(1381) TRAMP(1382) TRAMP(1383)
    TRAMP(1384) TRAMP(1385) TRAMP(1386) TRAMP(1387) TRAMP(1388) TRAMP(1389) TRAMP(1390) TRAMP(1391)
    TRAMP(1392) TRAMP(1393) TRAMP(1394) TRAMP(1395) TRAMP(1396) TRAMP(1397) TRAMP(1398) TRAMP(1399)
    TRAMP(1400) TRAMP(1401) TRAMP(1402) TRAMP(1403) TRAMP(1404) TRAMP(1405) TRAMP(1406) TRAMP(1407)
    TRAMP(1408) TRAMP(1409) TRAMP(1410) TRAMP(1411) TRAMP(1412) TRAMP(1413) TRAMP(1414) TRAMP(1415)
    TRAMP(1416) TRAMP(1417) TRAMP(1418) TRAMP(1419) TRAMP(1420) TRAMP(1421) TRAMP(1422) TRAMP(1423)
    TRAMP(1424) TRAMP(1425) TRAMP(1426) TRAMP(1427) TRAMP(1428) TRAMP(1429) TRAMP(1430) TRAMP(1431)
    TRAMP(1432) TRAMP(1433) TRAMP(1434) TRAMP(1435) TRAMP(1436) TRAMP(1437) TRAMP(1438) TRAMP(1439)
    TRAMP(1440) TRAMP(1441) TRAMP(1442) TRAMP(1443) TRAMP(1444) TRAMP(1445) TRAMP(1446) TRAMP(1447)
    TRAMP(1448) TRAMP(1449) TRAMP(1450) TRAMP(1451) TRAMP(1452) TRAMP(1453) TRAMP(1454) TRAMP(1455)
    TRAMP(1456) TRAMP(1457) TRAMP(1458) TRAMP(1459) TRAMP(1460) TRAMP(1461) TRAMP(1462) TRAMP(1463)
    TRAMP(1464) TRAMP(1465) TRAMP(1466) TRAMP(1467) TRAMP(1468) TRAMP(1469) TRAMP(1470) TRAMP(1471)
    TRAMP(1472) TRAMP(1473) TRAMP(1474) TRAMP(1475) TRAMP(1476) TRAMP(1477) TRAMP(1478) TRAMP(1479)
    TRAMP(1480) TRAMP(1481) TRAMP(1482) TRAMP(1483) TRAMP(1484) TRAMP(1485) TRAMP(1486) TRAMP(1487)
    TRAMP(1488) TRAMP(1489) TRAMP(1490) TRAMP(1491) TRAMP(1492) TRAMP(1493) TRAMP(1494) TRAMP(1495)
    TRAMP(1496) TRAMP(1497) TRAMP(1498) TRAMP(1499) TRAMP(1500) TRAMP(1501) TRAMP(1502) TRAMP(1503)
    TRAMP(1504) TRAMP(1505) TRAMP(1506) TRAMP(1507) TRAMP(1508) TRAMP(1509) TRAMP(1510) TRAMP(1511)
    TRAMP(1512) TRAMP(1513) TRAMP(1514) TRAMP(1515) TRAMP(1516) TRAMP(1517) TRAMP(1518) TRAMP(1519)
    TRAMP(1520) TRAMP(1521) TRAMP(1522) TRAMP(1523) TRAMP(1524) TRAMP(1525) TRAMP(1526) TRAMP(1527)
    TRAMP(1528) TRAMP(1529) TRAMP(1530) TRAMP(1531) TRAMP(1532) TRAMP(1533) TRAMP(1534) TRAMP(1535)
    TRAMP(1536) TRAMP(1537) TRAMP(1538) TRAMP(1539) TRAMP(1540) TRAMP(1541) TRAMP(1542) TRAMP(1543)
    TRAMP(1544) TRAMP(1545) TRAMP(1546) TRAMP(1547) TRAMP(1548) TRAMP(1549) TRAMP(1550) TRAMP(1551)
    TRAMP(1552) TRAMP(1553) TRAMP(1554) TRAMP(1555) TRAMP(1556) TRAMP(1557) TRAMP(1558) TRAMP(1559)
    TRAMP(1560) TRAMP(1561) TRAMP(1562) TRAMP(1563) TRAMP(1564) TRAMP(1565) TRAMP(1566) TRAMP(1567)
    TRAMP(1568) TRAMP(1569) TRAMP(1570) TRAMP(1571) TRAMP(1572) TRAMP(1573) TRAMP(1574) TRAMP(1575)
    TRAMP(1576) TRAMP(1577) TRAMP(1578) TRAMP(1579) TRAMP(1580) TRAMP(1581) TRAMP(1582) TRAMP(1583)
    TRAMP(1584) TRAMP(1585) TRAMP(1586) TRAMP(1587) TRAMP(1588) TRAMP(1589) TRAMP(1590) TRAMP(1591)
    TRAMP(1592) TRAMP(1593) TRAMP(1594) TRAMP(1595) TRAMP(1596) TRAMP(1597) TRAMP(1598) TRAMP(1599)
    TRAMP(1600) TRAMP(1601) TRAMP(1602) TRAMP(1603) TRAMP(1604) TRAMP(1605) TRAMP(1606) TRAMP(1607)
    TRAMP(1608) TRAMP(1609) TRAMP(1610) TRAMP(1611) TRAMP(1612) TRAMP(1613) TRAMP(1614) TRAMP(1615)
    TRAMP(1616) TRAMP(1617) TRAMP(1618) TRAMP(1619) TRAMP(1620) TRAMP(1621) TRAMP(1622) TRAMP(1623)
    TRAMP(1624) TRAMP(1625) TRAMP(1626) TRAMP(1627) TRAMP(1628) TRAMP(1629) TRAMP(1630) TRAMP(1631)
    TRAMP(1632) TRAMP(1633) TRAMP(1634) TRAMP(1635) TRAMP(1636) TRAMP(1637) TRAMP(1638) TRAMP(1639)
    TRAMP(1640) TRAMP(1641) TRAMP(1642) TRAMP(1643) TRAMP(1644) TRAMP(1645) TRAMP(1646) TRAMP(1647)
    TRAMP(1648) TRAMP(1649) TRAMP(1650) TRAMP(1651) TRAMP(1652) TRAMP(1653) TRAMP(1654) TRAMP(1655)
    TRAMP(1656) TRAMP(1657) TRAMP(1658) TRAMP(1659) TRAMP(1660) TRAMP(1661) TRAMP(1662) TRAMP(1663)
    TRAMP(1664) TRAMP(1665) TRAMP(1666) TRAMP(1667) TRAMP(1668) TRAMP(1669) TRAMP(1670) TRAMP(1671)
    TRAMP(1672) TRAMP(1673) TRAMP(1674) TRAMP(1675) TRAMP(1676) TRAMP(1677) TRAMP(1678) TRAMP(1679)
    TRAMP(1680) TRAMP(1681) TRAMP(1682) TRAMP(1683) TRAMP(1684) TRAMP(1685) TRAMP(1686) TRAMP(1687)
    TRAMP(1688) TRAMP(1689) TRAMP(1690) TRAMP(1691) TRAMP(1692) TRAMP(1693) TRAMP(1694) TRAMP(1695)
    TRAMP(1696) TRAMP(1697) TRAMP(1698) TRAMP(1699) TRAMP(1700) TRAMP(1701) TRAMP(1702) TRAMP(1703)
    TRAMP(1704) TRAMP(1705) TRAMP(1706) TRAMP(1707) TRAMP(1708) TRAMP(1709) TRAMP(1710) TRAMP(1711)
    TRAMP(1712) TRAMP(1713) TRAMP(1714) TRAMP(1715) TRAMP(1716) TRAMP(1717) TRAMP(1718) TRAMP(1719)
    TRAMP(1720) TRAMP(1721) TRAMP(1722) TRAMP(1723) TRAMP(1724) TRAMP(1725) TRAMP(1726) TRAMP(1727)
    TRAMP(1728) TRAMP(1729) TRAMP(1730) TRAMP(1731) TRAMP(1732) TRAMP(1733) TRAMP(1734) TRAMP(1735)
    TRAMP(1736) TRAMP(1737) TRAMP(1738) TRAMP(1739) TRAMP(1740) TRAMP(1741) TRAMP(1742) TRAMP(1743)
    TRAMP(1744) TRAMP(1745) TRAMP(1746) TRAMP(1747) TRAMP(1748) TRAMP(1749) TRAMP(1750) TRAMP(1751)
    TRAMP(1752) TRAMP(1753) TRAMP(1754) TRAMP(1755) TRAMP(1756) TRAMP(1757) TRAMP(1758) TRAMP(1759)
    TRAMP(1760) TRAMP(1761) TRAMP(1762) TRAMP(1763) TRAMP(1764) TRAMP(1765) TRAMP(1766) TRAMP(1767)
    TRAMP(1768) TRAMP(1769) TRAMP(1770) TRAMP(1771) TRAMP(1772) TRAMP(1773) TRAMP(1774) TRAMP(1775)
    TRAMP(1776) TRAMP(1777) TRAMP(1778) TRAMP(1779) TRAMP(1780) TRAMP(1781) TRAMP(1782) TRAMP(1783)
    TRAMP(1784) TRAMP(1785) TRAMP(1786) TRAMP(1787) TRAMP(1788) TRAMP(1789) TRAMP(1790) TRAMP(1791)
    TRAMP(1792) TRAMP(1793) TRAMP(1794) TRAMP(1795) TRAMP(1796) TRAMP(1797) TRAMP(1798) TRAMP(1799)
    TRAMP(1800) TRAMP(1801) TRAMP(1802) TRAMP(1803) TRAMP(1804) TRAMP(1805) TRAMP(1806) TRAMP(1807)
    TRAMP(1808) TRAMP(1809) TRAMP(1810) TRAMP(1811) TRAMP(1812) TRAMP(1813) TRAMP(1814) TRAMP(1815)
    TRAMP(1816) TRAMP(1817) TRAMP(1818) TRAMP(1819) TRAMP(1820) TRAMP(1821) TRAMP(1822) TRAMP(1823)
    TRAMP(1824) TRAMP(1825) TRAMP(1826) TRAMP(1827) TRAMP(1828) TRAMP(1829) TRAMP(1830) TRAMP(1831)
    TRAMP(1832) TRAMP(1833) TRAMP(1834) TRAMP(1835) TRAMP(1836) TRAMP(1837) TRAMP(1838) TRAMP(1839)
    TRAMP(1840) TRAMP(1841) TRAMP(1842) TRAMP(1843) TRAMP(1844) TRAMP(1845) TRAMP(1846) TRAMP(1847)
    TRAMP(1848) TRAMP(1849) TRAMP(1850) TRAMP(1851) TRAMP(1852) TRAMP(1853) TRAMP(1854) TRAMP(1855)
    TRAMP(1856) TRAMP(1857) TRAMP(1858) TRAMP(1859) TRAMP(1860) TRAMP(1861) TRAMP(1862) TRAMP(1863)
    TRAMP(1864) TRAMP(1865) TRAMP(1866) TRAMP(1867) TRAMP(1868) TRAMP(1869) TRAMP(1870) TRAMP(1871)
    TRAMP(1872) TRAMP(1873) TRAMP(1874) TRAMP(1875) TRAMP(1876) TRAMP(1877) TRAMP(1878) TRAMP(1879)
    TRAMP(1880) TRAMP(1881) TRAMP(1882) TRAMP(1883) TRAMP(1884) TRAMP(1885) TRAMP(1886) TRAMP(1887)
    TRAMP(1888) TRAMP(1889) TRAMP(1890) TRAMP(1891) TRAMP(1892) TRAMP(1893) TRAMP(1894) TRAMP(1895)
    TRAMP(1896) TRAMP(1897) TRAMP(1898) TRAMP(1899) TRAMP(1900) TRAMP(1901) TRAMP(1902) TRAMP(1903)
    TRAMP(1904) TRAMP(1905) TRAMP(1906) TRAMP(1907) TRAMP(1908) TRAMP(1909) TRAMP(1910) TRAMP(1911)
    TRAMP(1912) TRAMP(1913) TRAMP(1914) TRAMP(1915) TRAMP(1916) TRAMP(1917) TRAMP(1918) TRAMP(1919)
    TRAMP(1920) TRAMP(1921) TRAMP(1922) TRAMP(1923) TRAMP(1924) TRAMP(1925) TRAMP(1926) TRAMP(1927)
    TRAMP(1928) TRAMP(1929) TRAMP(1930) TRAMP(1931) TRAMP(1932) TRAMP(1933) TRAMP(1934) TRAMP(1935)
    TRAMP(1936) TRAMP(1937) TRAMP(1938) TRAMP(1939) TRAMP(1940) TRAMP(1941) TRAMP(1942) TRAMP(1943)
    TRAMP(1944) TRAMP(1945) TRAMP(1946) TRAMP(1947) TRAMP(1948) TRAMP(1949) TRAMP(1950) TRAMP(1951)
    TRAMP(1952) TRAMP(1953) TRAMP(1954) TRAMP(1955) TRAMP(1956) TRAMP(1957) TRAMP(1958) TRAMP(1959)
    TRAMP(1960) TRAMP(1961) TRAMP(1962) TRAMP(1963) TRAMP(1964) TRAMP(1965) TRAMP(1966) TRAMP(1967)
    TRAMP(1968) TRAMP(1969) TRAMP(1970) TRAMP(1971) TRAMP(1972) TRAMP(1973) TRAMP(1974) TRAMP(1975)
    TRAMP(1976) TRAMP(1977) TRAMP(1978) TRAMP(1979) TRAMP(1980) TRAMP(1981) TRAMP(1982) TRAMP(1983)
    TRAMP(1984) TRAMP(1985) TRAMP(1986) TRAMP(1987) TRAMP(1988) TRAMP(1989) TRAMP(1990) TRAMP(1991)
    TRAMP(1992) TRAMP(1993) TRAMP(1994) TRAMP(1995) TRAMP(1996) TRAMP(1997) TRAMP(1998) TRAMP(1999)
    TRAMP(2000) TRAMP(2001) TRAMP(2002) TRAMP(2003) TRAMP(2004) TRAMP(2005) TRAMP(2006) TRAMP(2007)
    TRAMP(2008) TRAMP(2009) TRAMP(2010) TRAMP(2011) TRAMP(2012) TRAMP(2013) TRAMP(2014) TRAMP(2015)
    TRAMP(2016) TRAMP(2017) TRAMP(2018) TRAMP(2019) TRAMP(2020) TRAMP(2021) TRAMP(2022) TRAMP(2023)
    TRAMP(2024) TRAMP(2025) TRAMP(2026) TRAMP(2027) TRAMP(2028) TRAMP(2029) TRAMP(2030) TRAMP(2031)
    TRAMP(2032) TRAMP(2033) TRAMP(2034) TRAMP(2035) TRAMP(2036) TRAMP(2037) TRAMP(2038) TRAMP(2039)
    TRAMP(2040) TRAMP(2041) TRAMP(2042) TRAMP(2043) TRAMP(2044) TRAMP(2045) TRAMP(2046) TRAMP(2047)
#define TREF(n) isaac_lua_tramp_##n
static const lua_CFunction g_tramp[LUA_TRAMPOLINES] = {
    TREF(0), TREF(1), TREF(2), TREF(3), TREF(4), TREF(5), TREF(6), TREF(7),
    TREF(8), TREF(9), TREF(10), TREF(11), TREF(12), TREF(13), TREF(14), TREF(15),
    TREF(16), TREF(17), TREF(18), TREF(19), TREF(20), TREF(21), TREF(22), TREF(23),
    TREF(24), TREF(25), TREF(26), TREF(27), TREF(28), TREF(29), TREF(30), TREF(31),
    TREF(32), TREF(33), TREF(34), TREF(35), TREF(36), TREF(37), TREF(38), TREF(39),
    TREF(40), TREF(41), TREF(42), TREF(43), TREF(44), TREF(45), TREF(46), TREF(47),
    TREF(48), TREF(49), TREF(50), TREF(51), TREF(52), TREF(53), TREF(54), TREF(55),
    TREF(56), TREF(57), TREF(58), TREF(59), TREF(60), TREF(61), TREF(62), TREF(63),
    TREF(64), TREF(65), TREF(66), TREF(67), TREF(68), TREF(69), TREF(70), TREF(71),
    TREF(72), TREF(73), TREF(74), TREF(75), TREF(76), TREF(77), TREF(78), TREF(79),
    TREF(80), TREF(81), TREF(82), TREF(83), TREF(84), TREF(85), TREF(86), TREF(87),
    TREF(88), TREF(89), TREF(90), TREF(91), TREF(92), TREF(93), TREF(94), TREF(95),
    TREF(96), TREF(97), TREF(98), TREF(99), TREF(100), TREF(101), TREF(102), TREF(103),
    TREF(104), TREF(105), TREF(106), TREF(107), TREF(108), TREF(109), TREF(110), TREF(111),
    TREF(112), TREF(113), TREF(114), TREF(115), TREF(116), TREF(117), TREF(118), TREF(119),
    TREF(120), TREF(121), TREF(122), TREF(123), TREF(124), TREF(125), TREF(126), TREF(127),
    TREF(128), TREF(129), TREF(130), TREF(131), TREF(132), TREF(133), TREF(134), TREF(135),
    TREF(136), TREF(137), TREF(138), TREF(139), TREF(140), TREF(141), TREF(142), TREF(143),
    TREF(144), TREF(145), TREF(146), TREF(147), TREF(148), TREF(149), TREF(150), TREF(151),
    TREF(152), TREF(153), TREF(154), TREF(155), TREF(156), TREF(157), TREF(158), TREF(159),
    TREF(160), TREF(161), TREF(162), TREF(163), TREF(164), TREF(165), TREF(166), TREF(167),
    TREF(168), TREF(169), TREF(170), TREF(171), TREF(172), TREF(173), TREF(174), TREF(175),
    TREF(176), TREF(177), TREF(178), TREF(179), TREF(180), TREF(181), TREF(182), TREF(183),
    TREF(184), TREF(185), TREF(186), TREF(187), TREF(188), TREF(189), TREF(190), TREF(191),
    TREF(192), TREF(193), TREF(194), TREF(195), TREF(196), TREF(197), TREF(198), TREF(199),
    TREF(200), TREF(201), TREF(202), TREF(203), TREF(204), TREF(205), TREF(206), TREF(207),
    TREF(208), TREF(209), TREF(210), TREF(211), TREF(212), TREF(213), TREF(214), TREF(215),
    TREF(216), TREF(217), TREF(218), TREF(219), TREF(220), TREF(221), TREF(222), TREF(223),
    TREF(224), TREF(225), TREF(226), TREF(227), TREF(228), TREF(229), TREF(230), TREF(231),
    TREF(232), TREF(233), TREF(234), TREF(235), TREF(236), TREF(237), TREF(238), TREF(239),
    TREF(240), TREF(241), TREF(242), TREF(243), TREF(244), TREF(245), TREF(246), TREF(247),
    TREF(248), TREF(249), TREF(250), TREF(251), TREF(252), TREF(253), TREF(254), TREF(255),
    TREF(256), TREF(257), TREF(258), TREF(259), TREF(260), TREF(261), TREF(262), TREF(263),
    TREF(264), TREF(265), TREF(266), TREF(267), TREF(268), TREF(269), TREF(270), TREF(271),
    TREF(272), TREF(273), TREF(274), TREF(275), TREF(276), TREF(277), TREF(278), TREF(279),
    TREF(280), TREF(281), TREF(282), TREF(283), TREF(284), TREF(285), TREF(286), TREF(287),
    TREF(288), TREF(289), TREF(290), TREF(291), TREF(292), TREF(293), TREF(294), TREF(295),
    TREF(296), TREF(297), TREF(298), TREF(299), TREF(300), TREF(301), TREF(302), TREF(303),
    TREF(304), TREF(305), TREF(306), TREF(307), TREF(308), TREF(309), TREF(310), TREF(311),
    TREF(312), TREF(313), TREF(314), TREF(315), TREF(316), TREF(317), TREF(318), TREF(319),
    TREF(320), TREF(321), TREF(322), TREF(323), TREF(324), TREF(325), TREF(326), TREF(327),
    TREF(328), TREF(329), TREF(330), TREF(331), TREF(332), TREF(333), TREF(334), TREF(335),
    TREF(336), TREF(337), TREF(338), TREF(339), TREF(340), TREF(341), TREF(342), TREF(343),
    TREF(344), TREF(345), TREF(346), TREF(347), TREF(348), TREF(349), TREF(350), TREF(351),
    TREF(352), TREF(353), TREF(354), TREF(355), TREF(356), TREF(357), TREF(358), TREF(359),
    TREF(360), TREF(361), TREF(362), TREF(363), TREF(364), TREF(365), TREF(366), TREF(367),
    TREF(368), TREF(369), TREF(370), TREF(371), TREF(372), TREF(373), TREF(374), TREF(375),
    TREF(376), TREF(377), TREF(378), TREF(379), TREF(380), TREF(381), TREF(382), TREF(383),
    TREF(384), TREF(385), TREF(386), TREF(387), TREF(388), TREF(389), TREF(390), TREF(391),
    TREF(392), TREF(393), TREF(394), TREF(395), TREF(396), TREF(397), TREF(398), TREF(399),
    TREF(400), TREF(401), TREF(402), TREF(403), TREF(404), TREF(405), TREF(406), TREF(407),
    TREF(408), TREF(409), TREF(410), TREF(411), TREF(412), TREF(413), TREF(414), TREF(415),
    TREF(416), TREF(417), TREF(418), TREF(419), TREF(420), TREF(421), TREF(422), TREF(423),
    TREF(424), TREF(425), TREF(426), TREF(427), TREF(428), TREF(429), TREF(430), TREF(431),
    TREF(432), TREF(433), TREF(434), TREF(435), TREF(436), TREF(437), TREF(438), TREF(439),
    TREF(440), TREF(441), TREF(442), TREF(443), TREF(444), TREF(445), TREF(446), TREF(447),
    TREF(448), TREF(449), TREF(450), TREF(451), TREF(452), TREF(453), TREF(454), TREF(455),
    TREF(456), TREF(457), TREF(458), TREF(459), TREF(460), TREF(461), TREF(462), TREF(463),
    TREF(464), TREF(465), TREF(466), TREF(467), TREF(468), TREF(469), TREF(470), TREF(471),
    TREF(472), TREF(473), TREF(474), TREF(475), TREF(476), TREF(477), TREF(478), TREF(479),
    TREF(480), TREF(481), TREF(482), TREF(483), TREF(484), TREF(485), TREF(486), TREF(487),
    TREF(488), TREF(489), TREF(490), TREF(491), TREF(492), TREF(493), TREF(494), TREF(495),
    TREF(496), TREF(497), TREF(498), TREF(499), TREF(500), TREF(501), TREF(502), TREF(503),
    TREF(504), TREF(505), TREF(506), TREF(507), TREF(508), TREF(509), TREF(510), TREF(511),
    TREF(512), TREF(513), TREF(514), TREF(515), TREF(516), TREF(517), TREF(518), TREF(519),
    TREF(520), TREF(521), TREF(522), TREF(523), TREF(524), TREF(525), TREF(526), TREF(527),
    TREF(528), TREF(529), TREF(530), TREF(531), TREF(532), TREF(533), TREF(534), TREF(535),
    TREF(536), TREF(537), TREF(538), TREF(539), TREF(540), TREF(541), TREF(542), TREF(543),
    TREF(544), TREF(545), TREF(546), TREF(547), TREF(548), TREF(549), TREF(550), TREF(551),
    TREF(552), TREF(553), TREF(554), TREF(555), TREF(556), TREF(557), TREF(558), TREF(559),
    TREF(560), TREF(561), TREF(562), TREF(563), TREF(564), TREF(565), TREF(566), TREF(567),
    TREF(568), TREF(569), TREF(570), TREF(571), TREF(572), TREF(573), TREF(574), TREF(575),
    TREF(576), TREF(577), TREF(578), TREF(579), TREF(580), TREF(581), TREF(582), TREF(583),
    TREF(584), TREF(585), TREF(586), TREF(587), TREF(588), TREF(589), TREF(590), TREF(591),
    TREF(592), TREF(593), TREF(594), TREF(595), TREF(596), TREF(597), TREF(598), TREF(599),
    TREF(600), TREF(601), TREF(602), TREF(603), TREF(604), TREF(605), TREF(606), TREF(607),
    TREF(608), TREF(609), TREF(610), TREF(611), TREF(612), TREF(613), TREF(614), TREF(615),
    TREF(616), TREF(617), TREF(618), TREF(619), TREF(620), TREF(621), TREF(622), TREF(623),
    TREF(624), TREF(625), TREF(626), TREF(627), TREF(628), TREF(629), TREF(630), TREF(631),
    TREF(632), TREF(633), TREF(634), TREF(635), TREF(636), TREF(637), TREF(638), TREF(639),
    TREF(640), TREF(641), TREF(642), TREF(643), TREF(644), TREF(645), TREF(646), TREF(647),
    TREF(648), TREF(649), TREF(650), TREF(651), TREF(652), TREF(653), TREF(654), TREF(655),
    TREF(656), TREF(657), TREF(658), TREF(659), TREF(660), TREF(661), TREF(662), TREF(663),
    TREF(664), TREF(665), TREF(666), TREF(667), TREF(668), TREF(669), TREF(670), TREF(671),
    TREF(672), TREF(673), TREF(674), TREF(675), TREF(676), TREF(677), TREF(678), TREF(679),
    TREF(680), TREF(681), TREF(682), TREF(683), TREF(684), TREF(685), TREF(686), TREF(687),
    TREF(688), TREF(689), TREF(690), TREF(691), TREF(692), TREF(693), TREF(694), TREF(695),
    TREF(696), TREF(697), TREF(698), TREF(699), TREF(700), TREF(701), TREF(702), TREF(703),
    TREF(704), TREF(705), TREF(706), TREF(707), TREF(708), TREF(709), TREF(710), TREF(711),
    TREF(712), TREF(713), TREF(714), TREF(715), TREF(716), TREF(717), TREF(718), TREF(719),
    TREF(720), TREF(721), TREF(722), TREF(723), TREF(724), TREF(725), TREF(726), TREF(727),
    TREF(728), TREF(729), TREF(730), TREF(731), TREF(732), TREF(733), TREF(734), TREF(735),
    TREF(736), TREF(737), TREF(738), TREF(739), TREF(740), TREF(741), TREF(742), TREF(743),
    TREF(744), TREF(745), TREF(746), TREF(747), TREF(748), TREF(749), TREF(750), TREF(751),
    TREF(752), TREF(753), TREF(754), TREF(755), TREF(756), TREF(757), TREF(758), TREF(759),
    TREF(760), TREF(761), TREF(762), TREF(763), TREF(764), TREF(765), TREF(766), TREF(767),
    TREF(768), TREF(769), TREF(770), TREF(771), TREF(772), TREF(773), TREF(774), TREF(775),
    TREF(776), TREF(777), TREF(778), TREF(779), TREF(780), TREF(781), TREF(782), TREF(783),
    TREF(784), TREF(785), TREF(786), TREF(787), TREF(788), TREF(789), TREF(790), TREF(791),
    TREF(792), TREF(793), TREF(794), TREF(795), TREF(796), TREF(797), TREF(798), TREF(799),
    TREF(800), TREF(801), TREF(802), TREF(803), TREF(804), TREF(805), TREF(806), TREF(807),
    TREF(808), TREF(809), TREF(810), TREF(811), TREF(812), TREF(813), TREF(814), TREF(815),
    TREF(816), TREF(817), TREF(818), TREF(819), TREF(820), TREF(821), TREF(822), TREF(823),
    TREF(824), TREF(825), TREF(826), TREF(827), TREF(828), TREF(829), TREF(830), TREF(831),
    TREF(832), TREF(833), TREF(834), TREF(835), TREF(836), TREF(837), TREF(838), TREF(839),
    TREF(840), TREF(841), TREF(842), TREF(843), TREF(844), TREF(845), TREF(846), TREF(847),
    TREF(848), TREF(849), TREF(850), TREF(851), TREF(852), TREF(853), TREF(854), TREF(855),
    TREF(856), TREF(857), TREF(858), TREF(859), TREF(860), TREF(861), TREF(862), TREF(863),
    TREF(864), TREF(865), TREF(866), TREF(867), TREF(868), TREF(869), TREF(870), TREF(871),
    TREF(872), TREF(873), TREF(874), TREF(875), TREF(876), TREF(877), TREF(878), TREF(879),
    TREF(880), TREF(881), TREF(882), TREF(883), TREF(884), TREF(885), TREF(886), TREF(887),
    TREF(888), TREF(889), TREF(890), TREF(891), TREF(892), TREF(893), TREF(894), TREF(895),
    TREF(896), TREF(897), TREF(898), TREF(899), TREF(900), TREF(901), TREF(902), TREF(903),
    TREF(904), TREF(905), TREF(906), TREF(907), TREF(908), TREF(909), TREF(910), TREF(911),
    TREF(912), TREF(913), TREF(914), TREF(915), TREF(916), TREF(917), TREF(918), TREF(919),
    TREF(920), TREF(921), TREF(922), TREF(923), TREF(924), TREF(925), TREF(926), TREF(927),
    TREF(928), TREF(929), TREF(930), TREF(931), TREF(932), TREF(933), TREF(934), TREF(935),
    TREF(936), TREF(937), TREF(938), TREF(939), TREF(940), TREF(941), TREF(942), TREF(943),
    TREF(944), TREF(945), TREF(946), TREF(947), TREF(948), TREF(949), TREF(950), TREF(951),
    TREF(952), TREF(953), TREF(954), TREF(955), TREF(956), TREF(957), TREF(958), TREF(959),
    TREF(960), TREF(961), TREF(962), TREF(963), TREF(964), TREF(965), TREF(966), TREF(967),
    TREF(968), TREF(969), TREF(970), TREF(971), TREF(972), TREF(973), TREF(974), TREF(975),
    TREF(976), TREF(977), TREF(978), TREF(979), TREF(980), TREF(981), TREF(982), TREF(983),
    TREF(984), TREF(985), TREF(986), TREF(987), TREF(988), TREF(989), TREF(990), TREF(991),
    TREF(992), TREF(993), TREF(994), TREF(995), TREF(996), TREF(997), TREF(998), TREF(999),
    TREF(1000), TREF(1001), TREF(1002), TREF(1003), TREF(1004), TREF(1005), TREF(1006), TREF(1007),
    TREF(1008), TREF(1009), TREF(1010), TREF(1011), TREF(1012), TREF(1013), TREF(1014), TREF(1015),
    TREF(1016), TREF(1017), TREF(1018), TREF(1019), TREF(1020), TREF(1021), TREF(1022), TREF(1023),
    TREF(1024), TREF(1025), TREF(1026), TREF(1027), TREF(1028), TREF(1029), TREF(1030), TREF(1031),
    TREF(1032), TREF(1033), TREF(1034), TREF(1035), TREF(1036), TREF(1037), TREF(1038), TREF(1039),
    TREF(1040), TREF(1041), TREF(1042), TREF(1043), TREF(1044), TREF(1045), TREF(1046), TREF(1047),
    TREF(1048), TREF(1049), TREF(1050), TREF(1051), TREF(1052), TREF(1053), TREF(1054), TREF(1055),
    TREF(1056), TREF(1057), TREF(1058), TREF(1059), TREF(1060), TREF(1061), TREF(1062), TREF(1063),
    TREF(1064), TREF(1065), TREF(1066), TREF(1067), TREF(1068), TREF(1069), TREF(1070), TREF(1071),
    TREF(1072), TREF(1073), TREF(1074), TREF(1075), TREF(1076), TREF(1077), TREF(1078), TREF(1079),
    TREF(1080), TREF(1081), TREF(1082), TREF(1083), TREF(1084), TREF(1085), TREF(1086), TREF(1087),
    TREF(1088), TREF(1089), TREF(1090), TREF(1091), TREF(1092), TREF(1093), TREF(1094), TREF(1095),
    TREF(1096), TREF(1097), TREF(1098), TREF(1099), TREF(1100), TREF(1101), TREF(1102), TREF(1103),
    TREF(1104), TREF(1105), TREF(1106), TREF(1107), TREF(1108), TREF(1109), TREF(1110), TREF(1111),
    TREF(1112), TREF(1113), TREF(1114), TREF(1115), TREF(1116), TREF(1117), TREF(1118), TREF(1119),
    TREF(1120), TREF(1121), TREF(1122), TREF(1123), TREF(1124), TREF(1125), TREF(1126), TREF(1127),
    TREF(1128), TREF(1129), TREF(1130), TREF(1131), TREF(1132), TREF(1133), TREF(1134), TREF(1135),
    TREF(1136), TREF(1137), TREF(1138), TREF(1139), TREF(1140), TREF(1141), TREF(1142), TREF(1143),
    TREF(1144), TREF(1145), TREF(1146), TREF(1147), TREF(1148), TREF(1149), TREF(1150), TREF(1151),
    TREF(1152), TREF(1153), TREF(1154), TREF(1155), TREF(1156), TREF(1157), TREF(1158), TREF(1159),
    TREF(1160), TREF(1161), TREF(1162), TREF(1163), TREF(1164), TREF(1165), TREF(1166), TREF(1167),
    TREF(1168), TREF(1169), TREF(1170), TREF(1171), TREF(1172), TREF(1173), TREF(1174), TREF(1175),
    TREF(1176), TREF(1177), TREF(1178), TREF(1179), TREF(1180), TREF(1181), TREF(1182), TREF(1183),
    TREF(1184), TREF(1185), TREF(1186), TREF(1187), TREF(1188), TREF(1189), TREF(1190), TREF(1191),
    TREF(1192), TREF(1193), TREF(1194), TREF(1195), TREF(1196), TREF(1197), TREF(1198), TREF(1199),
    TREF(1200), TREF(1201), TREF(1202), TREF(1203), TREF(1204), TREF(1205), TREF(1206), TREF(1207),
    TREF(1208), TREF(1209), TREF(1210), TREF(1211), TREF(1212), TREF(1213), TREF(1214), TREF(1215),
    TREF(1216), TREF(1217), TREF(1218), TREF(1219), TREF(1220), TREF(1221), TREF(1222), TREF(1223),
    TREF(1224), TREF(1225), TREF(1226), TREF(1227), TREF(1228), TREF(1229), TREF(1230), TREF(1231),
    TREF(1232), TREF(1233), TREF(1234), TREF(1235), TREF(1236), TREF(1237), TREF(1238), TREF(1239),
    TREF(1240), TREF(1241), TREF(1242), TREF(1243), TREF(1244), TREF(1245), TREF(1246), TREF(1247),
    TREF(1248), TREF(1249), TREF(1250), TREF(1251), TREF(1252), TREF(1253), TREF(1254), TREF(1255),
    TREF(1256), TREF(1257), TREF(1258), TREF(1259), TREF(1260), TREF(1261), TREF(1262), TREF(1263),
    TREF(1264), TREF(1265), TREF(1266), TREF(1267), TREF(1268), TREF(1269), TREF(1270), TREF(1271),
    TREF(1272), TREF(1273), TREF(1274), TREF(1275), TREF(1276), TREF(1277), TREF(1278), TREF(1279),
    TREF(1280), TREF(1281), TREF(1282), TREF(1283), TREF(1284), TREF(1285), TREF(1286), TREF(1287),
    TREF(1288), TREF(1289), TREF(1290), TREF(1291), TREF(1292), TREF(1293), TREF(1294), TREF(1295),
    TREF(1296), TREF(1297), TREF(1298), TREF(1299), TREF(1300), TREF(1301), TREF(1302), TREF(1303),
    TREF(1304), TREF(1305), TREF(1306), TREF(1307), TREF(1308), TREF(1309), TREF(1310), TREF(1311),
    TREF(1312), TREF(1313), TREF(1314), TREF(1315), TREF(1316), TREF(1317), TREF(1318), TREF(1319),
    TREF(1320), TREF(1321), TREF(1322), TREF(1323), TREF(1324), TREF(1325), TREF(1326), TREF(1327),
    TREF(1328), TREF(1329), TREF(1330), TREF(1331), TREF(1332), TREF(1333), TREF(1334), TREF(1335),
    TREF(1336), TREF(1337), TREF(1338), TREF(1339), TREF(1340), TREF(1341), TREF(1342), TREF(1343),
    TREF(1344), TREF(1345), TREF(1346), TREF(1347), TREF(1348), TREF(1349), TREF(1350), TREF(1351),
    TREF(1352), TREF(1353), TREF(1354), TREF(1355), TREF(1356), TREF(1357), TREF(1358), TREF(1359),
    TREF(1360), TREF(1361), TREF(1362), TREF(1363), TREF(1364), TREF(1365), TREF(1366), TREF(1367),
    TREF(1368), TREF(1369), TREF(1370), TREF(1371), TREF(1372), TREF(1373), TREF(1374), TREF(1375),
    TREF(1376), TREF(1377), TREF(1378), TREF(1379), TREF(1380), TREF(1381), TREF(1382), TREF(1383),
    TREF(1384), TREF(1385), TREF(1386), TREF(1387), TREF(1388), TREF(1389), TREF(1390), TREF(1391),
    TREF(1392), TREF(1393), TREF(1394), TREF(1395), TREF(1396), TREF(1397), TREF(1398), TREF(1399),
    TREF(1400), TREF(1401), TREF(1402), TREF(1403), TREF(1404), TREF(1405), TREF(1406), TREF(1407),
    TREF(1408), TREF(1409), TREF(1410), TREF(1411), TREF(1412), TREF(1413), TREF(1414), TREF(1415),
    TREF(1416), TREF(1417), TREF(1418), TREF(1419), TREF(1420), TREF(1421), TREF(1422), TREF(1423),
    TREF(1424), TREF(1425), TREF(1426), TREF(1427), TREF(1428), TREF(1429), TREF(1430), TREF(1431),
    TREF(1432), TREF(1433), TREF(1434), TREF(1435), TREF(1436), TREF(1437), TREF(1438), TREF(1439),
    TREF(1440), TREF(1441), TREF(1442), TREF(1443), TREF(1444), TREF(1445), TREF(1446), TREF(1447),
    TREF(1448), TREF(1449), TREF(1450), TREF(1451), TREF(1452), TREF(1453), TREF(1454), TREF(1455),
    TREF(1456), TREF(1457), TREF(1458), TREF(1459), TREF(1460), TREF(1461), TREF(1462), TREF(1463),
    TREF(1464), TREF(1465), TREF(1466), TREF(1467), TREF(1468), TREF(1469), TREF(1470), TREF(1471),
    TREF(1472), TREF(1473), TREF(1474), TREF(1475), TREF(1476), TREF(1477), TREF(1478), TREF(1479),
    TREF(1480), TREF(1481), TREF(1482), TREF(1483), TREF(1484), TREF(1485), TREF(1486), TREF(1487),
    TREF(1488), TREF(1489), TREF(1490), TREF(1491), TREF(1492), TREF(1493), TREF(1494), TREF(1495),
    TREF(1496), TREF(1497), TREF(1498), TREF(1499), TREF(1500), TREF(1501), TREF(1502), TREF(1503),
    TREF(1504), TREF(1505), TREF(1506), TREF(1507), TREF(1508), TREF(1509), TREF(1510), TREF(1511),
    TREF(1512), TREF(1513), TREF(1514), TREF(1515), TREF(1516), TREF(1517), TREF(1518), TREF(1519),
    TREF(1520), TREF(1521), TREF(1522), TREF(1523), TREF(1524), TREF(1525), TREF(1526), TREF(1527),
    TREF(1528), TREF(1529), TREF(1530), TREF(1531), TREF(1532), TREF(1533), TREF(1534), TREF(1535),
    TREF(1536), TREF(1537), TREF(1538), TREF(1539), TREF(1540), TREF(1541), TREF(1542), TREF(1543),
    TREF(1544), TREF(1545), TREF(1546), TREF(1547), TREF(1548), TREF(1549), TREF(1550), TREF(1551),
    TREF(1552), TREF(1553), TREF(1554), TREF(1555), TREF(1556), TREF(1557), TREF(1558), TREF(1559),
    TREF(1560), TREF(1561), TREF(1562), TREF(1563), TREF(1564), TREF(1565), TREF(1566), TREF(1567),
    TREF(1568), TREF(1569), TREF(1570), TREF(1571), TREF(1572), TREF(1573), TREF(1574), TREF(1575),
    TREF(1576), TREF(1577), TREF(1578), TREF(1579), TREF(1580), TREF(1581), TREF(1582), TREF(1583),
    TREF(1584), TREF(1585), TREF(1586), TREF(1587), TREF(1588), TREF(1589), TREF(1590), TREF(1591),
    TREF(1592), TREF(1593), TREF(1594), TREF(1595), TREF(1596), TREF(1597), TREF(1598), TREF(1599),
    TREF(1600), TREF(1601), TREF(1602), TREF(1603), TREF(1604), TREF(1605), TREF(1606), TREF(1607),
    TREF(1608), TREF(1609), TREF(1610), TREF(1611), TREF(1612), TREF(1613), TREF(1614), TREF(1615),
    TREF(1616), TREF(1617), TREF(1618), TREF(1619), TREF(1620), TREF(1621), TREF(1622), TREF(1623),
    TREF(1624), TREF(1625), TREF(1626), TREF(1627), TREF(1628), TREF(1629), TREF(1630), TREF(1631),
    TREF(1632), TREF(1633), TREF(1634), TREF(1635), TREF(1636), TREF(1637), TREF(1638), TREF(1639),
    TREF(1640), TREF(1641), TREF(1642), TREF(1643), TREF(1644), TREF(1645), TREF(1646), TREF(1647),
    TREF(1648), TREF(1649), TREF(1650), TREF(1651), TREF(1652), TREF(1653), TREF(1654), TREF(1655),
    TREF(1656), TREF(1657), TREF(1658), TREF(1659), TREF(1660), TREF(1661), TREF(1662), TREF(1663),
    TREF(1664), TREF(1665), TREF(1666), TREF(1667), TREF(1668), TREF(1669), TREF(1670), TREF(1671),
    TREF(1672), TREF(1673), TREF(1674), TREF(1675), TREF(1676), TREF(1677), TREF(1678), TREF(1679),
    TREF(1680), TREF(1681), TREF(1682), TREF(1683), TREF(1684), TREF(1685), TREF(1686), TREF(1687),
    TREF(1688), TREF(1689), TREF(1690), TREF(1691), TREF(1692), TREF(1693), TREF(1694), TREF(1695),
    TREF(1696), TREF(1697), TREF(1698), TREF(1699), TREF(1700), TREF(1701), TREF(1702), TREF(1703),
    TREF(1704), TREF(1705), TREF(1706), TREF(1707), TREF(1708), TREF(1709), TREF(1710), TREF(1711),
    TREF(1712), TREF(1713), TREF(1714), TREF(1715), TREF(1716), TREF(1717), TREF(1718), TREF(1719),
    TREF(1720), TREF(1721), TREF(1722), TREF(1723), TREF(1724), TREF(1725), TREF(1726), TREF(1727),
    TREF(1728), TREF(1729), TREF(1730), TREF(1731), TREF(1732), TREF(1733), TREF(1734), TREF(1735),
    TREF(1736), TREF(1737), TREF(1738), TREF(1739), TREF(1740), TREF(1741), TREF(1742), TREF(1743),
    TREF(1744), TREF(1745), TREF(1746), TREF(1747), TREF(1748), TREF(1749), TREF(1750), TREF(1751),
    TREF(1752), TREF(1753), TREF(1754), TREF(1755), TREF(1756), TREF(1757), TREF(1758), TREF(1759),
    TREF(1760), TREF(1761), TREF(1762), TREF(1763), TREF(1764), TREF(1765), TREF(1766), TREF(1767),
    TREF(1768), TREF(1769), TREF(1770), TREF(1771), TREF(1772), TREF(1773), TREF(1774), TREF(1775),
    TREF(1776), TREF(1777), TREF(1778), TREF(1779), TREF(1780), TREF(1781), TREF(1782), TREF(1783),
    TREF(1784), TREF(1785), TREF(1786), TREF(1787), TREF(1788), TREF(1789), TREF(1790), TREF(1791),
    TREF(1792), TREF(1793), TREF(1794), TREF(1795), TREF(1796), TREF(1797), TREF(1798), TREF(1799),
    TREF(1800), TREF(1801), TREF(1802), TREF(1803), TREF(1804), TREF(1805), TREF(1806), TREF(1807),
    TREF(1808), TREF(1809), TREF(1810), TREF(1811), TREF(1812), TREF(1813), TREF(1814), TREF(1815),
    TREF(1816), TREF(1817), TREF(1818), TREF(1819), TREF(1820), TREF(1821), TREF(1822), TREF(1823),
    TREF(1824), TREF(1825), TREF(1826), TREF(1827), TREF(1828), TREF(1829), TREF(1830), TREF(1831),
    TREF(1832), TREF(1833), TREF(1834), TREF(1835), TREF(1836), TREF(1837), TREF(1838), TREF(1839),
    TREF(1840), TREF(1841), TREF(1842), TREF(1843), TREF(1844), TREF(1845), TREF(1846), TREF(1847),
    TREF(1848), TREF(1849), TREF(1850), TREF(1851), TREF(1852), TREF(1853), TREF(1854), TREF(1855),
    TREF(1856), TREF(1857), TREF(1858), TREF(1859), TREF(1860), TREF(1861), TREF(1862), TREF(1863),
    TREF(1864), TREF(1865), TREF(1866), TREF(1867), TREF(1868), TREF(1869), TREF(1870), TREF(1871),
    TREF(1872), TREF(1873), TREF(1874), TREF(1875), TREF(1876), TREF(1877), TREF(1878), TREF(1879),
    TREF(1880), TREF(1881), TREF(1882), TREF(1883), TREF(1884), TREF(1885), TREF(1886), TREF(1887),
    TREF(1888), TREF(1889), TREF(1890), TREF(1891), TREF(1892), TREF(1893), TREF(1894), TREF(1895),
    TREF(1896), TREF(1897), TREF(1898), TREF(1899), TREF(1900), TREF(1901), TREF(1902), TREF(1903),
    TREF(1904), TREF(1905), TREF(1906), TREF(1907), TREF(1908), TREF(1909), TREF(1910), TREF(1911),
    TREF(1912), TREF(1913), TREF(1914), TREF(1915), TREF(1916), TREF(1917), TREF(1918), TREF(1919),
    TREF(1920), TREF(1921), TREF(1922), TREF(1923), TREF(1924), TREF(1925), TREF(1926), TREF(1927),
    TREF(1928), TREF(1929), TREF(1930), TREF(1931), TREF(1932), TREF(1933), TREF(1934), TREF(1935),
    TREF(1936), TREF(1937), TREF(1938), TREF(1939), TREF(1940), TREF(1941), TREF(1942), TREF(1943),
    TREF(1944), TREF(1945), TREF(1946), TREF(1947), TREF(1948), TREF(1949), TREF(1950), TREF(1951),
    TREF(1952), TREF(1953), TREF(1954), TREF(1955), TREF(1956), TREF(1957), TREF(1958), TREF(1959),
    TREF(1960), TREF(1961), TREF(1962), TREF(1963), TREF(1964), TREF(1965), TREF(1966), TREF(1967),
    TREF(1968), TREF(1969), TREF(1970), TREF(1971), TREF(1972), TREF(1973), TREF(1974), TREF(1975),
    TREF(1976), TREF(1977), TREF(1978), TREF(1979), TREF(1980), TREF(1981), TREF(1982), TREF(1983),
    TREF(1984), TREF(1985), TREF(1986), TREF(1987), TREF(1988), TREF(1989), TREF(1990), TREF(1991),
    TREF(1992), TREF(1993), TREF(1994), TREF(1995), TREF(1996), TREF(1997), TREF(1998), TREF(1999),
    TREF(2000), TREF(2001), TREF(2002), TREF(2003), TREF(2004), TREF(2005), TREF(2006), TREF(2007),
    TREF(2008), TREF(2009), TREF(2010), TREF(2011), TREF(2012), TREF(2013), TREF(2014), TREF(2015),
    TREF(2016), TREF(2017), TREF(2018), TREF(2019), TREF(2020), TREF(2021), TREF(2022), TREF(2023),
    TREF(2024), TREF(2025), TREF(2026), TREF(2027), TREF(2028), TREF(2029), TREF(2030), TREF(2031),
    TREF(2032), TREF(2033), TREF(2034), TREF(2035), TREF(2036), TREF(2037), TREF(2038), TREF(2039),
    TREF(2040), TREF(2041), TREF(2042), TREF(2043), TREF(2044), TREF(2045), TREF(2046), TREF(2047),
};

/* ---- 1c. round 111: luabridge's __index, native --------------------------
 *
 * 0x0085cd40 is the __index metamethod of every class the game binds
 * (luabridge's instance lookup). With Fiend Folio loaded it was about 15% of
 * the game's busy time inclusive, each `entity.Position` or `player:Method`
 * a dozen Lua shims called from lifted code. Here it is the same sequence of
 * Lua API calls made directly, translated from the instruction stream
 * (indices as the code has them; [1] the object, [2] the key):
 *
 *   0x0085cd4c  lua_getmetatable(L, 1)          (the result is not tested)
 *   0x0085cd55  pushvalue(2); rawget(-2)        mt[key]
 *   0x0085cd67  iscfunction(-1) -> 0x0085ce85: rotate(-2, -1); settop(-2); return 1
 *   loop 0x0085cd87:
 *     lua_type(-1) != nil                       -> 0x0085ceb0 "not a cfunction" (C++ throw)
 *     settop(-2); t = absindex(-1); pushstring "__propget"; rawget(t)
 *     lua_type(-1) != table (5)                 -> 0x0085cef4 "missing __propget table"
 *     pushvalue(2); rawget(-2); rotate(-2, -1); settop(-2)
 *     iscfunction(-1) -> 0x0085cebf: rotate(-2, -1); settop(-2); pushvalue(1);
 *                        lua_callk(L, 1, 1, 0, 0); return 1
 *     lua_type(-1) != nil                       -> "not a cfunction"
 *     settop(-2); t = absindex(-1); pushstring "__parent"; rawget(t)
 *     lua_type(-1) != table: nil -> 0x0085ce98 return 1 (the nil);
 *                            else -> 0x0085cf03 "__parent is not a table"
 *     rotate(-2, -1); settop(-2); pushvalue(2); rawget(-2)
 *     iscfunction(-1) -> 0x0085ce85 (as above); else back to the loop
 *
 * Everything up to a result is a raw read (rawget runs no metamethod,
 * pushstring only interns), so on the ways that end in a throw -- and when
 * [1] has no metatable, where the guest goes on with a stack it did not
 * expect -- the stack is put back as it came and the lifted function runs
 * instead: errors stay the game's own. The getter call is the one thing
 * with effects, and it is the same lua_callk the guest makes.
 *
 * ISAAC_LUA_NATIVE=0 keeps the trampoline (the lifted function); =2 runs the
 * lifted function for the result and checks the native lookup against it
 * (a getter is then called twice, once by each). */
#define ISAAC_LB_INDEX_VA 0x0085cd40u
enum { IX_DIRECT = 0, IX_GETTER = 1, IX_NIL = 2, IX_GUEST = 3 };
static int g_native_mode = -1;
static int lua_native_mode(void) {
    int v = g_native_mode;
    if (v < 0) {
        const char *e = getenv("ISAAC_LUA_NATIVE");
        v = (e && *e >= '0' && *e <= '2') ? *e - '0' : 1;
        isaac_log("[isaac][lua] round 111: luabridge __index (0x%08x) %s", ISAAC_LB_INDEX_VA,
                  v == 0 ? "runs as lifted code (ISAAC_LUA_NATIVE=0)" :
                  v == 1 ? "runs natively" : "runs as lifted code and natively, compared (ISAAC_LUA_NATIVE=2)");
        g_native_mode = v;
    }
    return v;
}
/* Direct native getter fast-path (forward decl; defined in 1e-native below). */
static int lb_try_direct_getter(lua_State *L, lua_CFunction gfn, const void *uv0);

static int lb_single_call_getter(lua_CFunction f);

/* The lookup without the getter's call: leaves one value above top0 (the
 * function found, the getter, or the nil that ends the chain) and says which;
 * IX_GUEST leaves the stack at top0. */
static int lb_index_resolve(lua_State *L, lua_CFunction *gfn, void **guv) {
    return isaac_lua_index_fast(L, gfn, guv);
}
/* the lifted function, for the ways the native one does not take (the
 * selftest, which has no lifted code, puts its own here) */
static int (*g_lb_guest)(lua_State *L, uint32_t fn, unsigned slot) = call_guest_fn;
static uint32_t g_ix_n[4], g_ix_checked, g_ix_bad;
/* two results the same: raw-equal, or two NaNs, or two userdata with one
 * metatable and the same bytes (a getter makes a new Vector each call), or
 * two tables (a getter that makes a new table) */
static int lb_same(lua_State *L, int a, int b) {
    if (lua_rawequal(L, a, b)) return 1;
    int ta = lua_type(L, a), tb = lua_type(L, b);
    if (ta != tb) return 0;
    if (ta == LUA_TNUMBER) { lua_Number x = lua_tonumber(L, a), y = lua_tonumber(L, b); return x != x && y != y; }
    if (ta == LUA_TTABLE) return 1;
    if (ta == LUA_TUSERDATA) {
        /* luabridge's value userdata (a Vector a getter returns) keeps a
         * pointer to its own storage inside the block: a word that differs
         * is the same if it points the same distance into each block */
        size_t n = lua_rawlen(L, a), i = 0;
        if (n != lua_rawlen(L, b)) return 0;
        const unsigned char *pa = lua_touserdata(L, a), *pb = lua_touserdata(L, b);
        for (; i + 4u <= n; i += 4u) {
            uint32_t wa, wb;
            memcpy(&wa, pa + i, 4); memcpy(&wb, pb + i, 4);
            if (wa == wb) continue;
            uint32_t ra = wa - (uint32_t)(uintptr_t)pa, rb = wb - (uint32_t)(uintptr_t)pb;
            if (ra != rb || ra >= n) return 0;
        }
        if (memcmp(pa + i, pb + i, n - i)) return 0;
        int ma = lua_getmetatable(L, a), mb = lua_getmetatable(L, b);
        int same = ma == mb && (!ma || lua_rawequal(L, -1, -2));
        lua_settop(L, -1 - ma - mb);
        return same;
    }
    return 0;
}
static int lb_index_native(lua_State *L) {
    const int mode = lua_native_mode();
    if (mode == 0) return g_lb_guest(L, ISAAC_LB_INDEX_VA, 0);
    if (mode == 1) {
        lua_CFunction gfn = NULL;
        void *guv = NULL;
        const int kind = lb_index_resolve(L, &gfn, &guv);
        ++g_ix_n[kind];
        if (kind == IX_GUEST) return g_lb_guest(L, ISAAC_LB_INDEX_VA, 0);
        if (kind == IX_GETTER) {
            if (gfn && lb_try_direct_getter(L, gfn, guv)) return 1;
            lua_pushvalue(L, 1);
            lua_callk(L, 1, 1, 0, NULL);
        }
        return 1;
    }
    const int top0 = lua_gettop(L);
    const int kind = lb_index_resolve(L, NULL, NULL);
    ++g_ix_n[kind];
    /* verify: the lifted function's answer is the one returned */
    if (kind == IX_GUEST) return g_lb_guest(L, ISAAC_LB_INDEX_VA, 0);
    if (kind == IX_GETTER && lb_single_call_getter(lua_tocfunction(L, -1))) {
        lua_settop(L, top0);
        return g_lb_guest(L, ISAAC_LB_INDEX_VA, 0);
    }
    const int found = top0 + 1;
    int nres = g_lb_guest(L, ISAAC_LB_INDEX_VA, 0);
    const int res = lua_gettop(L);
    int ok = nres == 1 && res > found;
    if (ok && kind == IX_GETTER) {
        lua_pushvalue(L, found);
        lua_pushvalue(L, 1);
        lua_callk(L, 1, 1, 0, NULL);
        ok = lb_same(L, -1, res);
        lua_settop(L, -2);
    } else if (ok) {
        ok = lb_same(L, found, res);
    }
    ++g_ix_checked;
    if (!ok) {
        ++g_ix_bad;
        if (g_ix_bad <= 20u)
            isaac_log("[isaac][lua] __index MISMATCH #%u: key %s (%s) on a %s: native %s %s, lifted %d result(s) %s",
                      g_ix_bad, lua_type(L, 2) == LUA_TSTRING ? lua_tostring(L, 2) : "?", luaL_typename(L, 2),
                      luaL_typename(L, 1), kind == IX_DIRECT ? "found" : kind == IX_GETTER ? "getter" : "nil",
                      luaL_typename(L, found), nres, res > found ? luaL_typename(L, res) : "-");
    }
    if (g_ix_checked == 1000u || g_ix_checked == 10000u || g_ix_checked % 200000u == 0u)
        isaac_log("[isaac][lua] __index verify: %u lookups compared, %u mismatch(es); native kinds found %u, getter %u, nil %u, lifted %u",
                  g_ix_checked, g_ix_bad, g_ix_n[IX_DIRECT], g_ix_n[IX_GETTER], g_ix_n[IX_NIL], g_ix_n[IX_GUEST]);
    return nres;
}
/* the selftest's handles */
lua_CFunction isaac_lua_native_index(void) { return lb_index_native; }
void isaac_lua_native_set_mode(int mode) { g_native_mode = mode; isaac_lua_cache_invalidate(); }
int  isaac_lua_vm_cache_enabled(void) { return g_native_mode == 1; }
void isaac_lua_native_set_guest(int (*fn)(lua_State *L, uint32_t va, unsigned slot)) { g_lb_guest = fn ? fn : call_guest_fn; }
void isaac_lua_native_counts(uint32_t out[6]) {
    for (int i = 0; i < 4; ++i) out[i] = g_ix_n[i];
    out[4] = g_ix_checked; out[5] = g_ix_bad;
}

/* ---- 1d. round 114: luabridge's __gc, native for a destructor that does nothing
 *
 * Every class the game binds gets a __gc: 66 functions of one 31-byte shape
 * (0x008c2bd0..0x008c32b0 and 0x008c5b90..0x008c5cb0, differing in the key
 * they push), each
 *     ud = sub_0085c3e0(L, key);     the exact-class check; returns the block
 *     ud->vtable[0](0);              the object's destructor, without delete
 *     return 0;
 * A collection finalizes one userdata per call, and with a big mod that is
 * hundreds of thousands of calls into lifted code per cycle, run by Lua in
 * batches that double (lgc.c runafewfinalizers): one batch was 100 to 400 ms.
 *
 * 36 luabridge Userdata vtables exist (RTTI), each with the one slot. For 29
 * of them -- UserdataPtr (every pointer to a game object), Vector, Color,
 * KColor, EntityRef, RNG, the params and the enum and proxy values -- slot 0
 * is one 36- or 39-byte body that, called with 0, only stores the base
 * vtable 0x00b753c0 into the object:
 *     push ebp; mov ebp, esp; test byte [ebp+8], 1; push esi; mov esi, ecx
 *     mov dword [esi], 0x00b753c0
 *     jz +N; push size; push esi; call 0x00aef15c; add esp, 8
 *     mov eax, esi; pop esi; pop ebp; ret 4
 * Here a __gc of that shape, for an object whose slot 0 is that body, is the
 * check and that one store, made by host code. The check is 0x0085c3e0's own
 * sequence (0x0085c3e0..0x0085c4c4): the class table registry[key], the
 * object's metatable, mt[0x00c7f4b8] a boolean, the two tables raw-equal or
 * class["__const"] raw-equal to the metatable. Anything else -- another
 * destructor (EntityPtr, Sprite, Font, PathFinder, EntityList, HomingLaser,
 * FontRenderSettings), no metatable, a mismatch (the game raises
 * luaL_argerror) -- runs the lifted function as before.
 *
 * Both shapes are read off the guest image when a __gc is first registered
 * or a vtable first seen; a build whose bytes differ takes the lifted path.
 * ISAAC_LUA_NATIVE=0 keeps the lifted function for everything; =2 runs the
 * lifted function too and checks that it left the store the native path
 * would have made. */
#define ISAAC_LB_GETEXACT_VA   0x0085c3e0u
#define ISAAC_LB_DELETE_VA     0x00aef15cu
#define ISAAC_LB_CLASSFLAG_VA  0x00c7f4b8u
static uint32_t g_gcn_native, g_gcn_guest, g_gcn_checked, g_gcn_bad;
/* the key a __gc of the template's shape pushes, or 0 */
uint32_t isaac_lua_gc_template_key(uint32_t va) {
    static const uint8_t head[7] = { 0x55, 0x8b, 0xec, 0x8b, 0x4d, 0x08, 0x68 };
    static const uint8_t tail[15] = { 0x83, 0xc4, 0x04, 0x8b, 0xc8, 0x8b, 0x10, 0x6a, 0x00, 0xff, 0x12, 0x33, 0xc0, 0x5d, 0xc3 };
    if (!isaac_is_guest_range(va, 31u)) return 0u;
    const uint8_t *p = (const uint8_t *)isaac_g(va);
    if (memcmp(p, head, sizeof head) || p[11] != 0xe8 || memcmp(p + 16, tail, sizeof tail)) return 0u;
    uint32_t key, rel;
    memcpy(&key, p + 7, 4); memcpy(&rel, p + 12, 4);
    if (va + 16u + rel != ISAAC_LB_GETEXACT_VA) return 0u;
    return key;
}
/* the vtable a destructor body of the trivial shape stores, or 0 */
uint32_t isaac_lua_gc_trivial_dtor(uint32_t fn) {
    static const uint8_t head[12] = { 0x55, 0x8b, 0xec, 0xf6, 0x45, 0x08, 0x01, 0x56, 0x8b, 0xf1, 0xc7, 0x06 };
    static const uint8_t tail[10] = { 0x83, 0xc4, 0x08, 0x8b, 0xc6, 0x5e, 0x5d, 0xc2, 0x04, 0x00 };
    if (!isaac_is_guest_range(fn, 39u)) return 0u;
    const uint8_t *p = (const uint8_t *)isaac_g(fn);
    if (memcmp(p, head, sizeof head) || p[16] != 0x74) return 0u;
    unsigned at;                                  /* the offset of `push esi` */
    if (p[18] == 0x6a) at = 20u;                  /* push imm8 */
    else if (p[18] == 0x68) at = 23u;             /* push imm32 */
    else return 0u;
    if (p[17] != at - 18u + 9u) return 0u;        /* jz over the push, push, call, add: to `mov eax, esi` */
    if (p[at] != 0x56 || p[at + 1u] != 0xe8 || memcmp(p + at + 6u, tail, sizeof tail)) return 0u;
    uint32_t rel, vt;
    memcpy(&rel, p + at + 2u, 4);
    if (fn + at + 6u + rel != ISAAC_LB_DELETE_VA) return 0u;
    memcpy(&vt, p + 12, 4);
    return vt;
}
/* a vtable's verdict, remembered: what its destructor stores, or 0 */
#define GCN_CACHE 64u
static struct { uint32_t vt, fn, stores; } g_gcn_cache[GCN_CACHE];
static __attribute__((always_inline)) inline uint32_t gcn_vtable(uint32_t vt) {
    if (!vt || (vt & 3u) || !isaac_is_guest_range(vt, 4u)) return 0u;
    const unsigned h = (vt >> 2) & (GCN_CACHE - 1u);
    const uint32_t fn = isaac_r32(vt);
    if (g_gcn_cache[h].vt == vt && g_gcn_cache[h].fn == fn) return g_gcn_cache[h].stores;
    const uint32_t stores = isaac_lua_gc_trivial_dtor(fn);
    g_gcn_cache[h].fn = fn;
    g_gcn_cache[h].vt = vt; g_gcn_cache[h].stores = stores;
    return stores;
}
/* 0x0085c3e0's way to "this is an object of the class": 1 = it is; the stack is left as it came */
static int gcn_exact(lua_State *L, uint32_t key) {
    const int top0 = lua_gettop(L);
    int ok = 0;
    lua_rawgetp(L, LUA_REGISTRYINDEX, isaac_g(key));
    if (lua_isuserdata(L, 1) && lua_getmetatable(L, 1)) {
        lua_rawgetp(L, -1, isaac_g(ISAAC_LB_CLASSFLAG_VA));
        if (lua_type(L, -1) == LUA_TBOOLEAN) {
            lua_settop(L, -2);
            if (lua_rawequal(L, -1, -2)) ok = 1;
            else if (lua_type(L, top0 + 1) == LUA_TTABLE) {
                lua_pushstring(L, "__const");
                lua_rawget(L, top0 + 1);
                ok = lua_rawequal(L, -1, -2);
            }
        }
    }
    lua_settop(L, top0);
    return ok;
}
/* a trampoline whose guest function is a __gc of the template's shape */
static int lb_gc_native(lua_State *L, unsigned slot) {
    const uint32_t key = g_tramp_gckey[slot];
    const int mode = lua_native_mode();
    uint32_t stores = 0u, *ud = NULL;
    if (mode != 0 && lua_type(L, 1) == LUA_TUSERDATA && lua_rawlen(L, 1) >= 4u) {
        ud = (uint32_t *)lua_touserdata(L, 1);
        stores = gcn_vtable(ud[0]);
        if (stores && !gcn_exact(L, key)) stores = 0u;
    }
    if (stores && mode == 1) {
        ud[0] = stores;                           /* the destructor's one effect */
        ++g_gcn_native;
        return 0;
    }
    ++g_gcn_guest;
    const int n = g_lb_guest(L, g_tramp_va[slot], slot);
    if (stores && mode == 2) {                    /* verify: the lifted function made that store, and returned nothing */
        ++g_gcn_checked;
        if (n != 0 || ud[0] != stores) {
            ++g_gcn_bad;
            if (g_gcn_bad <= 20u)
                isaac_log("[isaac][lua] __gc MISMATCH #%u: key 0x%08x, lifted returned %d and left vtable 0x%08x (native would store 0x%08x)",
                          g_gcn_bad, key, n, ud[0], stores);
        }
        if (g_gcn_checked == 1000u || g_gcn_checked % 500000u == 0u)
            isaac_log("[isaac][lua] __gc verify: %u finalizers compared, %u mismatch(es); %u went to the game alone",
                      g_gcn_checked, g_gcn_bad, g_gcn_guest - g_gcn_checked);
    }
    return n;
}
void isaac_lua_gc_native_counts(uint32_t out[4]) {
    out[0] = g_gcn_native; out[1] = g_gcn_guest; out[2] = g_gcn_checked; out[3] = g_gcn_bad;
}

/* ---- 1e. round 114: such an object is not marked for finalization at all ---
 *
 * Lua marks a userdata for finalization when it is given a metatable that
 * has a __gc (lapi.c lua_setmetatable, luaC_checkfinalizer): a dead one is
 * then kept for a cycle, its __gc called, and freed in the next. With the
 * destructor above that call does one store into a block that is about to be
 * freed and that nothing reads again (the vtable has the one slot, and every
 * use of a block goes through [block+4]: 21.143). So when the game sets a
 * class table on an object whose destructor is that trivial one, and the
 * table's __gc is one of the template's for that very class, the metatable
 * is set without the mark (host_lua_gcstate.c). The object is collected like
 * a string: no finalizer call, and its memory back in the cycle it died in.
 * An object the game constructs after setting its metatable, or of another
 * destructor, keeps the mark and takes 1d's way.
 * ISAAC_LUA_NOFIN=0 marks everything as Lua does; ISAAC_LUA_NATIVE=0 and =2
 * do too (they are for comparing against the lifted __gc). */
extern int isaac_lua_setmetatable_nofin(lua_State *L, int idx, uint32_t vt);
static int g_nofin = -1;
static uint32_t g_nofin_n, g_nofin_marked;

uint32_t isaac_lua_gc_class_key(lua_CFunction f) {
    for (unsigned i = 0; i < g_tramp_n; ++i)
        if (g_tramp[i] == f) return g_tramp_gckey[i];
    return 0u;
}

int isaac_lua_trivial_vtable(uint32_t vt) {
    return gcn_vtable(vt) == 0x00b753c0u;
}

void isaac_lua_nofin_set(int on) { g_nofin = on; isaac_lua_cache_invalidate(); }
void isaac_lua_nofin_counts(uint32_t out[2]) { out[0] = g_nofin_n; out[1] = g_nofin_marked; }
/* the game's lua_setmetatable */
int isaac_lua_setmetatable(lua_State *L, int idx) {
    if (g_nofin < 0) {
        const char *e = getenv("ISAAC_LUA_NOFIN");
        g_nofin = (e && *e == '0') ? 0 : 1;
        if (!g_nofin) isaac_log("[isaac][lua] ISAAC_LUA_NOFIN=0: every object with a __gc is marked for finalization");
    }
    if (g_nofin && lua_native_mode() == 1 && lua_type(L, -1) == LUA_TTABLE && lua_type(L, idx) == LUA_TUSERDATA && lua_rawlen(L, idx) >= 4u) {
        uint32_t vt;
        memcpy(&vt, lua_touserdata(L, idx), 4);
        if (isaac_lua_setmetatable_nofin(L, idx, vt)) {
            ++g_nofin_n;
            return 1;
        }
        ++g_nofin_marked;
    }
    return lua_setmetatable(L, idx);
}

/* ---- 1e-native. perf pass: hottest luabridge thunks & Isaac.FindByType ----
 *
 * Wall-time Fiend Folio profiling (60-Host fight & idle) put 13%+ of busy time
 * in these ~15 luabridge template thunks and Isaac.FindByType, each doing 6-30
 * Lua IAT shim calls (and 6 luaL_ref/luaL_unref calls in FindByType) around
 * either a single memory read or one C++ method call. Each native replacement
 * checks its PE byte fingerprint at registration time, respects ISAAC_LUA_NATIVE
 * (0=lifted, 1=native, 2=verify against lifted), and falls back to the lifted
 * function on any type/argument error so Lua error messages stay the game's. */
static uint32_t g_lbt_native, g_lbt_guest, g_lbt_checked, g_lbt_bad;

static inline int nofin_enabled(void) {
    if (g_nofin < 0) {
        const char *e = getenv("ISAAC_LUA_NOFIN");
        g_nofin = (e && *e == '0') ? 0 : 1;
        if (!g_nofin) isaac_log("[isaac][lua] ISAAC_LUA_NOFIN=0: every object with a __gc is marked for finalization");
    }
    return g_nofin && lua_native_mode() == 1;
}

/* Use one vtable value for the finalizer proof and the actual object. */
static inline uint32_t *lb_new_ud(lua_State *L, size_t size, uint32_t key, uint32_t vt) {
    uint32_t *u = isaac_lua_new_ud_fast(L, size, isaac_g(key), nofin_enabled() ? vt : 0u);
    u[0] = vt;
    return u;
}

static inline int lb_pe_match(uint32_t va, uint32_t off, const uint8_t *pat, size_t n) {
    return isaac_in_image(va) && isaac_in_image(va + off + (uint32_t)n - 1u) &&
           memcmp(isaac_g(va + off), pat, n) == 0;
}

static inline int lb_get_self_at(lua_State *L, int idx, uint32_t key_va, int may_be_const, uint32_t *self_out) {
    if (lua_type(L, idx) == LUA_TNIL) { *self_out = 0u; return 1; }
    if (!isaac_lua_keys_ready(L)) isaac_lua_keys_init(L);
    void *ud = NULL;
    if (!isaac_lua_getclass_fast(L, idx, isaac_g(key_va), isaac_g(ISAAC_LB_CLASSFLAG_VA), may_be_const, &ud))
        return 0;
    *self_out = isaac_r32(isaac_va(ud) + 4u);
    return 1;
}

static inline int lb_get_self(lua_State *L, uint32_t key_va, int may_be_const, uint32_t *self_out) {
    return lb_get_self_at(L, 1, key_va, may_be_const, self_out);
}

/* Matches 0x008baa50 (const Vector& argument extractor): rejects nil and null
 * userdata pointer (falls back to lifted so "nil passed to reference" runs). */
static inline int lb_get_vec_nonnull(lua_State *L, int idx, uint32_t *vec_out) {
    if (lua_type(L, idx) == LUA_TNIL) return 0;
    if (!isaac_lua_keys_ready(L)) isaac_lua_keys_init(L);
    void *ud = NULL;
    if (!isaac_lua_getclass_fast(L, idx, isaac_g(0x00c82980u), isaac_g(ISAAC_LB_CLASSFLAG_VA), 1, &ud))
        return 0;
    const uint32_t p = isaac_r32(isaac_va(ud) + 4u);
    if (!p || !isaac_is_guest_range(p, 8u)) return 0;
    *vec_out = p;
    return 1;
}

static inline const void *lb_uv0_ud(lua_State *L) {
    return lua_type(L, lua_upvalueindex(1)) == LUA_TUSERDATA &&
           lua_rawlen(L, lua_upvalueindex(1)) >= 4u ? lua_touserdata(L, lua_upvalueindex(1)) : NULL;
}

static int lb_same_deep(lua_State *L, int a, int b) {
    if (lua_type(L, a) == LUA_TTABLE && lua_type(L, b) == LUA_TTABLE) {
        lua_Integer na = (lua_Integer)lua_rawlen(L, a), nb = (lua_Integer)lua_rawlen(L, b);
        if (na != nb) return 0;
        for (lua_Integer i = 1; i <= na; ++i) {
            lua_rawgeti(L, a, i);
            lua_rawgeti(L, b, i);
            int eq = lb_same(L, -2, -1);
            lua_pop(L, 2);
            if (!eq) return 0;
        }
        return 1;
    }
    return lb_same(L, a, b);
}

static char g_lb_verify_tmp_key[16];
static unsigned g_lb_verify_depth;

static int lb_thunk_run(lua_State *L, uint32_t va, const char *name,
                        int (*impl)(lua_State *L, const void *uv0), const void *uv0, int verify_double) {
    const int mode = lua_native_mode();
    if (mode == 0) { ++g_lbt_guest; return g_lb_guest(L, va, LUA_TRAMPOLINES); }
    if (mode == 1) {
        if (impl(L, uv0)) { ++g_lbt_native; return 1; }
        ++g_lbt_guest;
        return g_lb_guest(L, va, LUA_TRAMPOLINES);
    }
    if (!verify_double) { ++g_lbt_guest; return g_lb_guest(L, va, LUA_TRAMPOLINES); }
    const int top0 = lua_gettop(L);
    if (!impl(L, uv0)) { lua_settop(L, top0); ++g_lbt_guest; return g_lb_guest(L, va, LUA_TRAMPOLINES); }
    /* Stash native result out of the argument stack so g_lb_guest sees exact
     * top0 (prevents optional args like FindByType's arg 4 `cache` from reading
     * the stashed native return value as truthy). */
    const unsigned vslot = (g_lb_verify_depth++) & 15u;
    lua_rawsetp(L, LUA_REGISTRYINDEX, &g_lb_verify_tmp_key[vslot]);
    const int nres = g_lb_guest(L, va, LUA_TRAMPOLINES);
    const int res = lua_gettop(L);
    lua_rawgetp(L, LUA_REGISTRYINDEX, &g_lb_verify_tmp_key[vslot]);
    const int nat = lua_gettop(L);
    const int ok = (nres == 1 && res > top0 && lb_same_deep(L, nat, res));
    ++g_lbt_checked;
    if (!ok && ++g_lbt_bad <= 20u)
        isaac_log("[isaac][lua] native thunk MISMATCH #%u (%s 0x%08x): native %s, lifted %d result(s) %s",
                  g_lbt_bad, name, va, luaL_typename(L, nat), nres, res > top0 ? luaL_typename(L, res) : "-");
    if (g_lbt_checked == 1000u || g_lbt_checked == 10000u || g_lbt_checked % 200000u == 0u)
        isaac_log("[isaac][lua] native thunk verify: %u calls compared, %u mismatch(es)", g_lbt_checked, g_lbt_bad);
    lua_pop(L, 1); /* pop nat */
    lua_pushnil(L);
    lua_rawsetp(L, LUA_REGISTRYINDEX, &g_lb_verify_tmp_key[vslot]);
    if (g_lb_verify_depth > 0u) --g_lb_verify_depth;
    if (nres <= 0) lua_settop(L, top0);
    return nres;
}

/* 0x0085cf30: luabridge __newindex */
static int lb_newindex_native(lua_State *L) {
    const int mode = lua_native_mode();
    if (mode == 1) {
        if (isaac_lua_newindex_fast(L)) {
            ++g_lbt_native;
            lua_pushvalue(L, 1);
            lua_pushvalue(L, 3);
            lua_callk(L, 2, 0, 0, NULL);
            return 0;
        }
    }
    ++g_lbt_guest;
    return g_lb_guest(L, 0x0085cf30u, LUA_TRAMPOLINES);
}

/* 0x008603d0: GetPtrHash(ud) -> u32(seed ^ ud[1]) */
static int impl_getptrhash(lua_State *L, const void *uv0) {
    (void)uv0;
    if (!lua_isuserdata(L, 1)) return 0;
    const uint32_t *ud = (const uint32_t *)lua_touserdata(L, 1);
    const uint32_t eng = isaac_r32(0x00c71690u);
    if (!eng || !isaac_is_guest_range(eng, 0x24u)) return 0;
    const uint32_t h = isaac_r32(eng + 0x20u) ^ ud[1];
    lua_pushinteger(L, (lua_Integer)h);
    return 1;
}
static int lb_getptrhash_native(lua_State *L) {
    return lb_thunk_run(L, 0x008603d0u, "GetPtrHash", impl_getptrhash, NULL, 1);
}

/* 0x008bb260: Vector(x, y) __call constructor */
static int impl_vec_ctor(lua_State *L, const void *uv0) {
    (void)uv0;
    int ok3 = 0, ok2 = 0;
    const lua_Number y = lua_tonumberx(L, 3, &ok3);
    const lua_Number x = lua_tonumberx(L, 2, &ok2);
    if (!ok2 || !ok3) return 0;
    uint32_t *u = lb_new_ud(L, 0x10u, 0x00c82980u, 0x00b73574u);
    u[1] = isaac_va(u) + 8u;
    const float fx = (float)x, fy = (float)y;
    memcpy(u + 2, &fx, 4);
    memcpy(u + 3, &fy, 4);
    return 1;
}
static int lb_vec_ctor_native(lua_State *L) {
    return lb_thunk_run(L, 0x008bb260u, "Vector()", impl_vec_ctor, NULL, 1);
}

/* 0x008bb2e0: Vector float property getter (.X, .Y) */
static int impl_prop_vec_f32(lua_State *L, const void *uv0) {
    if (!uv0) return 0;
    uint32_t self = 0;
    if (!lb_get_self(L, 0x00c82980u, 1, &self) || !self) return 0;
    const uint32_t off = *(const uint32_t *)uv0;
    const uint32_t addr = self + off;
    if (addr < self || !isaac_is_guest_range(addr, 4u)) return 0;
    float f;
    memcpy(&f, isaac_g(addr), 4);
    lua_pushnumber(L, (lua_Number)f);
    return 1;
}
static int lb_prop_vec_f32_native(lua_State *L) {
    return lb_thunk_run(L, 0x008bb2e0u, "Vector.f32", impl_prop_vec_f32, lb_uv0_ud(L), 1);
}

/* 0x008c05c0: 0xc829e3 int32 property getter */
static int impl_prop_c829e3_i32(lua_State *L, const void *uv0) {
    if (!uv0) return 0;
    uint32_t self = 0;
    if (!lb_get_self(L, 0x00c829e3u, 1, &self) || !self) return 0;
    const uint32_t off = *(const uint32_t *)uv0;
    const uint32_t addr = self + off;
    if (addr < self || !isaac_is_guest_range(addr, 4u)) return 0;
    lua_pushinteger(L, (lua_Integer)(int32_t)isaac_r32(addr));
    return 1;
}
static int lb_prop_c829e3_i32_native(lua_State *L) {
    return lb_thunk_run(L, 0x008c05c0u, "c829e3.i32", impl_prop_c829e3_i32, lb_uv0_ud(L), 1);
}

/* 0x008c07b0: 0xc82a1e 32-byte value property getter (returns 0x28B userdata, key 0xc829e3) */
static int impl_prop_entity_color32(lua_State *L, const void *uv0) {
    if (!uv0) return 0;
    uint32_t self = 0;
    if (!lb_get_self(L, 0x00c82a1eu, 1, &self) || !self) return 0;
    const uint32_t off = *(const uint32_t *)uv0;
    const uint32_t addr = self + off;
    if (addr < self || !isaac_is_guest_range(addr, 0x20u)) return 0;
    uint32_t *u = lb_new_ud(L, 0x28u, 0x00c829e3u, 0x00b7301cu);
    u[1] = isaac_va(u) + 8u;
    memcpy(u + 2, isaac_g(addr), 0x20u);
    return 1;
}
static int lb_prop_entity_color32_native(lua_State *L) {
    return lb_thunk_run(L, 0x008c07b0u, "Entity.Color32", impl_prop_entity_color32, lb_uv0_ud(L), 1);
}

extern void isaac_lua_with_owned_buffer(lua_State *, void *, void (*)(lua_State *, void *), void *);

typedef struct {
    uint32_t *ents;
    uint32_t count;
} lb_entity_snapshot;

static void lb_push_entities(lua_State *L, void *ctx) {
    const lb_entity_snapshot *snap = ctx;
    lua_createtable(L, (int)snap->count, 0);
    int k = 1;
    for (uint32_t i = 0; i < snap->count; ++i) {
        const uint32_t ent = snap->ents[i];
        if (!ent) continue;
        uint32_t *u = lb_new_ud(L, 8u, 0x00c8297au, 0x00b753c8u);
        u[1] = ent;
        lua_rawseti(L, -2, k++);
    }
}

/* 0x008707b0: Isaac.FindByType(type, variant, subtype, cache, ignoreFriendly) */
static int impl_findbytype(lua_State *L, const void *uv0) {
    (void)uv0;
    const uint32_t eng = isaac_r32(0x00c71690u);
    if (!eng || !isaac_is_guest_range(eng, 0x1cu) || isaac_r32(eng + 0x18u) != isaac_va(L)) return 0;
    const uint32_t game = isaac_r32(0x00c71678u);
    if (!game) { lua_createtable(L, 0, 0); return 1; }
    int ok = 0;
    const lua_Integer type_i = lua_tointegerx(L, 1, &ok);
    if (!ok) return 0;
    int32_t var_i = -1, sub_i = -1;
    if (!lua_isnoneornil(L, 2)) {
        const lua_Integer v = lua_tointegerx(L, 2, &ok);
        if (!ok) return 0;
        var_i = (int32_t)v;
    }
    if (!lua_isnoneornil(L, 3)) {
        const lua_Integer s = lua_tointegerx(L, 3, &ok);
        if (!ok) return 0;
        sub_i = (int32_t)s;
    }
    const uint32_t cache_b = lua_toboolean(L, 4) ? 1u : 0u;
    const uint32_t ign_b   = lua_toboolean(L, 5) ? 1u : 0u;
    if (!isaac_is_guest_range(game, 0x18304u)) return 0;
    const uint32_t room = isaac_r32(game + 0x18300u);
    if (!room || !isaac_is_guest_range(room, 0x121cu)) return 0;
    enum { LOCAL_ENTS = 256, DIRECT_LIMIT = 4096 };
    uint32_t stack_buf[LOCAL_ENTS];
    lb_entity_snapshot snap = { stack_buf, 0u };
    const uint32_t elist = room + 0x1218u;
    const int special = (int32_t)type_i == 3 && var_i == 206;
    /* 0x0041afa4 compares exactly -1. The ordinary list uses JNS. */
    const int filter_sub = special ? sub_i != -1 : sub_i >= 0;
    int direct_ok = 0;
    if ((special || !cache_b) && isaac_is_guest_range(elist, special ? 0xa4u : 0x54u)) {
        const uint32_t list = elist + (special ? 0x94u : 0x44u);
        const uint32_t src = isaac_r32(list), n = isaac_r32(list + 8u);
        if (!n || (src && n <= DIRECT_LIMIT && isaac_is_guest_range(src, n * 4u))) {
            direct_ok = 1;
            for (uint32_t i = 0; i < n; ++i) {
                const uint32_t e = isaac_r32(src + i * 4u);
                if (!special || filter_sub) {
                    if (!e || !isaac_is_guest_range(e, special ? 0x34u : 0x170u)) {
                        direct_ok = 0;
                        break;
                    }
                    if (filter_sub && (int32_t)isaac_r32(e + 0x30u) != sub_i) continue;
                }
                if (!special) {
                    if ((int32_t)isaac_r32(e + 0x28u) != (int32_t)type_i) continue;
                    if (var_i >= 0 && (int32_t)isaac_r32(e + 0x2cu) != var_i) continue;
                    if (isaac_r32(e + 0x16cu) & 0x4000u) continue;
                    if (ign_b && (isaac_r32(e + 0x168u) & 0x20000000u)) continue;
                }
                /* Pay for the spill only on the 257th match. Each reentrant
                 * invocation owns its snapshot, including across finalizers. */
                if (snap.count == LOCAL_ENTS) {
                    uint32_t *spill = malloc(n * sizeof *spill);
                    if (!spill) { direct_ok = 0; break; }
                    memcpy(spill, stack_buf, sizeof stack_buf);
                    snap.ents = spill;
                }
                snap.ents[snap.count++] = e;
            }
        }
    }
    if (!direct_ok) {
        if (snap.ents != stack_buf) free(snap.ents);
        /* The query may populate the guest cache. In verification mode
         * let the lifted binding perform that stateful operation once. */
        if (lua_native_mode() == 2) return 0;
        CpuState cpu;
        cpu_init_fast(&cpu);
        cpu.ECX = elist;
        const uint32_t extra[5] = { (uint32_t)type_i, (uint32_t)var_i, (uint32_t)sub_i, cache_b, ign_b };
        const uint32_t out_va = lua_guest_invoke_with_scratch(0x0041af60u, &cpu, 16u, extra, 5u);
        const int cached = isaac_r8(out_va);
        const uint32_t arr = isaac_r32(out_va + 4u);
        snap.count = isaac_r32(out_va + 12u);
        if (!cached && arr && (arr < 4u || !isaac_is_guest_range(arr - 4u, 4u)))
            return luaL_error(L, "invalid FindByType allocation");
        const int valid = !snap.count || (arr && snap.count <= UINT32_MAX / 4u &&
                                          isaac_is_guest_range(arr, snap.count * 4u));
        snap.ents = !valid ? NULL : snap.count <= LOCAL_ENTS ? stack_buf :
                    malloc(snap.count * sizeof *snap.ents);
        if (snap.count && snap.ents) memcpy(snap.ents, isaac_g(arr), snap.count * 4u);
        /* No Lua allocation, error, or GC until KAGE ownership is settled.
         * Even a zero-length vector may own storage. Cached storage is borrowed. */
        if (!cached && arr) {
            const uint32_t mgr = isaac_r32(0x00c7de78u);
            const uint32_t ctr = mgr ? mgr + 0x30u : 0x00c7f618u;
            const uint32_t blk = arr - 4u;
            uint64_t tot;
            memcpy(&tot, isaac_g(ctr), sizeof tot);
            tot -= isaac_r32(blk);
            memcpy(isaac_g(ctr), &tot, sizeof tot);
            isaac_guest_free(blk);
        }
        if (!valid) return luaL_error(L, "invalid FindByType vector");
        if (!snap.ents) return luaL_error(L, "out of memory taking FindByType snapshot");
    }
    if (snap.ents == stack_buf) lb_push_entities(L, &snap);
    else isaac_lua_with_owned_buffer(L, snap.ents, lb_push_entities, &snap);
    return 1;
}
static int lb_findbytype_native(lua_State *L) {
    return lb_thunk_run(L, 0x008707b0u, "FindByType", impl_findbytype, NULL, 1);
}

/* 0x008ac850 and nine siblings. All 155 bytes agree except for the
 * may-be-const byte, class immediate, rel32 to 0x0085c590 and result key.
 * The upvalue is a four-byte userdata containing a zero-argument thiscall.
 * Keep the original closure layout, including for the lifted fallback. */
enum lb_result { LB_POINTER, LB_BOOL, LB_INT, LB_REF, LB_INT_ARG };
typedef struct {
    uint32_t va, receiver, may_const, result_key;
    enum lb_result kind;
} lb_method;

static void lb_push_pointer(lua_State *L, uint32_t key, uint32_t ptr) {
    if (!ptr) { lua_pushnil(L); return; }
    uint32_t *u = lb_new_ud(L, 8u, key, 0x00b753c8u);
    u[1] = ptr;
}

/* Single-instruction leaf upvalues (mov/lea eax,[ecx+disp]; ret).
 * Never guess from the class: the same trampoline handles other methods. */
static int lb_pointer_leaf(uint32_t fn, uint32_t self, uint32_t *out) {
    switch (fn) {
    case 0x00435dd0u: *out = self + 0x48u; return 1;
    case 0x004361c0u: *out = self + 0x1508u; return 1;
    case 0x00424530u: *out = self; return 1;
    case 0x004178e0u: *out = self + 0x1da04u; return 1;
    case 0x0042a340u: *out = self + 0x1bb84u; return 1;
    case 0x00753930u: *out = self + 0x164cu; return 1;
    default: return 0;
    }
}

/* Matches host_lua_gcstate.c's VM property codes. Pointer results always
 * stay in the direct getter because allocating userdata can run the GC. */
enum {
    LB_FASTPROP_NONE    = 0,
    LB_FASTPROP_VEC_F32 = 1,
    LB_FASTPROP_I32     = 2,
    LB_FASTPROP_BS_I64  = 3,
    LB_FASTPROP_BOOL_U8 = 4,
    LB_FASTPROP_U32     = 5,
    LB_FASTPROP_ENT_FC  = 6
};

/* The compact memimage omits most .text. Only a wholly stripped body may
 * use the indexed copy from lua_build.py. Never mask a live code change. */
extern const uint8_t *isaac_lua_saved_leaf(uint32_t fn, const uint8_t *live);
static inline const uint8_t *lb_leaf_code(uint32_t fn, uint32_t size) {
    if (!isaac_in_image(fn) || size > ISAAC_IMAGE_END - fn ||
        !isaac_is_guest_range(fn, size)) return NULL;
    const uint8_t *code = isaac_g(fn);
    return *code ? code : isaac_lua_saved_leaf(fn, code);
}

/* Exact load from ECX followed immediately by a plain ret. Zero is a
 * valid displacement. Reject sign-extended negatives, SIB and other bases. */
static uint32_t lb_decode_ecx_disp(uint32_t fn, uint8_t opcode) {
    const uint8_t *p = lb_leaf_code(fn, 3u);
    if (!p) return UINT32_MAX;
    unsigned prefix = 0;
    if (opcode == 0x8a && p[0] == 0x0f && p[1] == 0xb6) prefix = 1; /* movzx eax,byte */
    else if (p[0] != opcode) return UINT32_MAX;
    const uint8_t modrm = p[prefix + 1];
    const unsigned size = modrm == 0x01 ? 3u : modrm == 0x41 ? 4u : modrm == 0x81 ? 7u : 0u;
    if (!size || size + prefix > ISAAC_IMAGE_END - fn ||
        !isaac_is_guest_range(fn, size + prefix) || p[prefix + size - 1] != 0xc3)
        return UINT32_MAX;
    if (size == 3u) return 0u;
    if (size == 4u) return p[prefix + 2] < 0x80u ? p[prefix + 2] : UINT32_MAX;
    uint32_t off;
    memcpy(&off, p + prefix + 2, sizeof off);
    return off < 0x100000u ? off : UINT32_MAX;
}

static uint32_t lb_decode_mov_eax_ecx_disp(uint32_t fn) { return lb_decode_ecx_disp(fn, 0x8b); }
static uint32_t lb_decode_fld_ecx_disp(uint32_t fn) { return lb_decode_ecx_disp(fn, 0xd9); }
static uint32_t lb_decode_mov_al_ecx_disp(uint32_t fn) { return lb_decode_ecx_disp(fn, 0x8a); }

static int lb_is_entity_framecount(uint32_t fn) {
    /* 0x006a9c10: mov eax,[game]; mov eax,[eax+264f8]; sub eax,[ecx+328]; ret */
    static const uint8_t body[] = {
        0xa1, 0x78, 0x16, 0xc7, 0x00, 0x8b, 0x80, 0xf8, 0x64,
        0x02, 0x00, 0x2b, 0x81, 0x28, 0x03, 0x00, 0x00, 0xc3
    };
    const uint8_t *p = lb_leaf_code(fn, sizeof body);
    return p && !memcmp(p, body, sizeof body);
}

static uint32_t lb_decode_getter_uncached(uint32_t fn, uint32_t cls, uint8_t *kind) {
    if (*kind == LB_FASTPROP_BOOL_U8) return lb_decode_mov_al_ecx_disp(fn);
    if (*kind == LB_FASTPROP_VEC_F32) return lb_decode_fld_ecx_disp(fn);
    const uint32_t off = lb_decode_mov_eax_ecx_disp(fn);
    if (off == UINT32_MAX && *kind == LB_FASTPROP_I32 && cls == 0x00c8297au &&
        lb_is_entity_framecount(fn)) {
        *kind = LB_FASTPROP_ENT_FC;
        return 0x328u;
    }
    return off;
}

/* The saved-leaf binary search also runs on unknown stripped thiscalls.
 * Cache misses as well as hits. The same fn can be bound with different
 * receiver and result types. Only the decode is reusable, never the value.
 * Guard the full longest recognized body (including a stripped zero tail)
 * so a patch to live code immediately forces a fresh decode. */
#define LB_DECODE_CACHE 256u
typedef struct {
    uint32_t fn, cls, off, epoch;
    uint8_t requested, decoded;
    uint8_t live[18];
} lb_getter_decode;
static lb_getter_decode g_lb_decode_cache[LB_DECODE_CACHE];
void isaac_lua_clear_decodes(void) {
    memset(g_lb_decode_cache, 0, sizeof g_lb_decode_cache);
}

static inline uint32_t lb_decode_getter(uint32_t fn, uint32_t cls, uint8_t *kind) {
    const uint8_t requested = *kind;
    const unsigned slot = ((fn >> 4) ^ (fn >> 12) ^ cls ^ (requested * 53u)) &
                          (LB_DECODE_CACHE - 1u);
    lb_getter_decode *entry = &g_lb_decode_cache[slot];
    if (!isaac_in_image(fn) || ISAAC_IMAGE_END - fn < sizeof entry->live)
        return lb_decode_getter_uncached(fn, cls, kind);
    const void *live = isaac_g(fn);
    const uint32_t epoch = isaac_lua_cache_epoch();
    if (entry->epoch == epoch && entry->fn == fn && entry->cls == cls && entry->requested == requested &&
        !memcmp(entry->live, live, sizeof entry->live)) {
        *kind = entry->decoded;
        return entry->off;
    }
    const uint32_t off = lb_decode_getter_uncached(fn, cls, kind);
    entry->fn = fn;
    entry->epoch = epoch;
    entry->cls = cls;
    entry->requested = requested;
    entry->decoded = *kind;
    entry->off = off;
    memcpy(entry->live, live, sizeof entry->live);
    return off;
}

static int lb_read_leaf(uint32_t self, uint32_t off, uint8_t kind, uint32_t *value) {
    const uint32_t addr = self + off;
    const uint32_t width = kind == LB_FASTPROP_BOOL_U8 ? 1u : 4u;
    if (!self || addr < self || !isaac_is_guest_range(addr, width)) return 0;
    if (width == 1u) *value = isaac_r8(addr);
    else memcpy(value, isaac_g(addr), sizeof *value);
    if (kind == LB_FASTPROP_ENT_FC) {
        const uint32_t game = isaac_r32(0x00c71678u);
        if (!game || !isaac_is_guest_range(game, 0x264fcu)) return 0;
        *value = isaac_r32(game + 0x264f8u) - *value;
    }
    return 1;
}

/* Keep the CpuState frame off the decoded path. Unknown thiscalls retain
 * their guest ABI, including the x87 result for float getters. */
static __attribute__((noinline)) uint32_t lb_invoke_getter(uint32_t fn, uint32_t self, uint8_t kind) {
    CpuState cpu;
    cpu_init_fast(&cpu);
    cpu.ECX = self;
    isaac_lua_guest_invoke(fn, &cpu, NULL, 0u);
    if (kind == LB_FASTPROP_VEC_F32) {
        double st0;
        memcpy(&st0, cpu.ST0, sizeof st0);
        float f = (float)st0;
        uint32_t bits;
        memcpy(&bits, &f, sizeof bits);
        return bits;
    }
    return cpu.EAX;
}

static int lb_const_getter(lua_State *L, const void *uv0, uint32_t cls,
                           uint8_t kind, uint32_t ptr_key) {
    if (!uv0) return 0;
    const uint32_t fn = *(const uint32_t *)uv0;
    uint32_t self, value;
    if (!isaac_in_image(fn) || !lb_get_self(L, cls, 1, &self) || !self) return 0;
    const uint32_t off = lb_decode_getter(fn, cls, &kind);
    if (off == UINT32_MAX) value = lb_invoke_getter(fn, self, kind);
    else if (!lb_read_leaf(self, off, kind, &value)) return 0;
    if (ptr_key) lb_push_pointer(L, ptr_key, value);
    else if (kind == LB_FASTPROP_VEC_F32) {
        float f;
        memcpy(&f, &value, sizeof f);
        lua_pushnumber(L, (lua_Number)f);
    }
    else if (kind == LB_FASTPROP_BOOL_U8) lua_pushboolean(L, (value & 0xffu) != 0);
    else if (kind == LB_FASTPROP_U32) lua_pushinteger(L, (lua_Integer)value);
    else lua_pushinteger(L, (lua_Integer)(int32_t)value);
    return 1;
}

static int impl_thunk_89dc90(lua_State *L, const void *uv0) {
    return lb_const_getter(L, uv0, 0x00c8297au, LB_FASTPROP_BOOL_U8, 0u);
}
static int impl_thunk_899710(lua_State *L, const void *uv0) {
    return lb_const_getter(L, uv0, 0x00c82a0au, LB_FASTPROP_I32, 0u);
}

static int lb_check_pointer(lua_State *L, uint32_t key, int known, uint32_t expected) {
    if (lua_isnil(L, -1)) return !known || !expected;
    if (lua_type(L, -1) != LUA_TUSERDATA || lua_rawlen(L, -1) != 8u) return 0;
    const uint32_t *u = lua_touserdata(L, -1);
    if (u[0] != 0x00b753c8u || !u[1] || (known && u[1] != expected)) return 0;
    if (!lua_getmetatable(L, -1)) lua_pushnil(L);
    lua_rawgetp(L, LUA_REGISTRYINDEX, isaac_g(key));
    const int same = lua_rawequal(L, -1, -2);
    lua_pop(L, 2);
    return same;
}

static void lb_check_method(uint32_t va, int ok) {
    ++g_lbt_checked;
    if (!ok && ++g_lbt_bad <= 20u)
        isaac_log("[isaac][lua] native thunk MISMATCH #%u (0x%08x)", g_lbt_bad, va);
}

extern int isaac_lua_push_existing_ref(lua_State *L, int32_t id);

static int lb_method_run(lua_State *L, const lb_method *m) {
    const int mode = lua_native_mode();
    uint32_t self, value = 0;
    if (!mode || !lb_get_self(L, m->receiver, m->may_const, &self)) goto lifted;
    /* Initializing class keys can run the GC. Resolve the live upvalue
     * after that work, on every call, even for a previously decoded leaf. */
    const uint32_t *uv = lb_uv0_ud(L);
    if (!uv || !isaac_in_image(*uv)) goto lifted;
    uint32_t arg = 0;
    if (m->kind == LB_INT_ARG) {
        /* 0x008b348d checks integer #2 and pushes only EAX. Let the
         * original raise conversion errors with its exact argument name. */
        int ok;
        arg = (uint32_t)lua_tointegerx(L, 2, &ok);
        if (!ok) goto lifted;
    }
    const uint32_t fn = *uv;
    int known = m->kind == LB_POINTER && lb_pointer_leaf(fn, self, &value);
    if (m->kind == LB_BOOL || m->kind == LB_INT) {
        uint8_t kind = m->kind == LB_BOOL ? LB_FASTPROP_BOOL_U8 : LB_FASTPROP_I32;
        const uint32_t off = lb_decode_getter(fn, m->receiver, &kind);
        if (off != UINT32_MAX) {
            if (!lb_read_leaf(self, off, kind, &value)) goto lifted;
            known = 1;
        }
    }
    /* 0x008ab750's only registration uses 0x006b5e60. It can lazily
     * create a table and copies a LuaRef into the hidden return buffer.
     * Prove the owner before doing any work that cannot be replayed. */
    if (m->kind == LB_REF) {
        if (fn != 0x006b5e60u || !self || !isaac_is_guest_range(self, 0x40cu)) goto lifted;
        const uint32_t ref = isaac_r32(self + 0x408u);
        const uint32_t engine = isaac_r32(0x00c71690u);
        if (ref ? (!isaac_is_guest_range(ref, 8u) || isaac_r32(ref) != isaac_va(L))
                : (!engine || !isaac_is_guest_range(engine, 0x1cu) ||
                   isaac_r32(engine + 0x18u) != isaac_va(L))) goto lifted;
        /* Only accelerate the standalone 8-byte record created at 0x006b5e77.
         * 0x00a0f4c0 -> 0x00a6492d includes its 4-byte charge in the prefix.
         * Embedded refs and the lazy constructor retain the guest call. */
        if (mode == 1 && ref >= 4u && isaac_is_guest_range(ref - 4u, 12u) &&
            isaac_r32(ref - 4u) == 12u &&
            isaac_lua_push_existing_ref(L, (int32_t)isaac_r32(ref + 4u))) {
            ++g_lbt_native;
            return 1;
        }
    }
    if (mode == 2) {
        /* The lifted thunk owns the only call. Compare exact leaf results
         * and the persisted LuaRef, and check ABI/shape for opaque callees. */
        const int top = lua_gettop(L);
        const int n = g_lb_guest(L, m->va, LUA_TRAMPOLINES);
        int ok = n == 1 && lua_gettop(L) == top + 1;
        if (ok) switch (m->kind) {
        case LB_POINTER: ok = lb_check_pointer(L, m->result_key, known, value); break;
        case LB_BOOL:
            ok = lua_isboolean(L, -1) && (!known || lua_toboolean(L, -1) == (value != 0));
            break;
        case LB_INT_ARG:
        case LB_INT:
            ok = lua_isinteger(L, -1) && lua_tointeger(L, -1) ==
                 (known ? (int32_t)value : (int32_t)lua_tointeger(L, -1));
            break;
        case LB_REF: {
            const uint32_t ref = isaac_r32(self + 0x408u);
            ok = ref && isaac_is_guest_range(ref, 8u) && isaac_r32(ref) == isaac_va(L);
            if (ok) {
                lua_rawgeti(L, LUA_REGISTRYINDEX, (int32_t)isaac_r32(ref + 4u));
                ok = lua_rawequal(L, -1, -2);
                lua_pop(L, 1);
            }
            break;
        }
        }
        lb_check_method(m->va, ok);
        return n;
    }
    if (!known) {
        CpuState cpu;
        cpu_init_fast(&cpu);
        cpu.ECX = self;
        if (m->kind == LB_REF) {
            const uint32_t out = lua_guest_invoke_with_scratch(fn, &cpu, 8u, NULL, 0u);
            const int ref = (int32_t)isaac_r32(out + 4u);
            lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
            luaL_unref((lua_State *)isaac_g(isaac_r32(out)), LUA_REGISTRYINDEX, ref);
            ++g_lbt_native;
            return 1;
        }
        isaac_lua_guest_invoke(fn, &cpu, &arg, m->kind == LB_INT_ARG ? 1u : 0u);
        value = cpu.EAX;
    }
    if (m->kind == LB_BOOL) lua_pushboolean(L, (value & 0xffu) != 0);
    else if (m->kind == LB_INT || m->kind == LB_INT_ARG) lua_pushinteger(L, (int32_t)value);
    else lb_push_pointer(L, m->result_key, value);
    ++g_lbt_native;
    return 1;
lifted:
    ++g_lbt_guest;
    return g_lb_guest(L, m->va, LUA_TRAMPOLINES);
}

#define LB_METHOD(id, cls, mbc, key, kind) \
    static int lb_thunk_##id##_native(lua_State *L) { \
        static const lb_method method = { 0x00##id##u, cls, mbc, key, kind }; \
        return lb_method_run(L, &method); \
    }
LB_METHOD(8ac850, 0x00c8297au, 0, 0x00c8298fu, LB_POINTER)
LB_METHOD(8b8370, 0x00c82a13u, 0, 0x00c82a0au, LB_POINTER)
LB_METHOD(8b5aa0, 0x00c82a0au, 0, 0x00c82a03u, LB_POINTER)
LB_METHOD(8ae040, 0x00c829c8u, 0, 0x00c829b9u, LB_POINTER)
LB_METHOD(89c650, 0x00c829c8u, 1, 0x00c8297fu, LB_POINTER)
LB_METHOD(8afd70, 0x00c829c8u, 0, 0x00c829c8u, LB_POINTER)
LB_METHOD(8b0f80, 0x00c829d7u, 0, 0x00c8297au, LB_POINTER)
LB_METHOD(8b47c0, 0x00c82a07u, 1, 0x00c8297fu, LB_POINTER)
LB_METHOD(8b88e0, 0x00c82a13u, 0, 0x00c82978u, LB_POINTER)
LB_METHOD(8b8980, 0x00c82a13u, 0, 0x00c82a0du, LB_POINTER)
LB_METHOD(89dc90, 0x00c8297au, 1, 0, LB_BOOL)
LB_METHOD(89c530, 0x00c829c8u, 1, 0, LB_BOOL)
LB_METHOD(8b3440, 0x00c82a07u, 1, 0, LB_INT_ARG)
LB_METHOD(899710, 0x00c82a0au, 1, 0, LB_INT)
LB_METHOD(8ab750, 0x00c8297au, 0, 0, LB_REF)
#undef LB_METHOD

/* 0x0089d641..55 calls the import thunk 0x00af08b1. The host shim reads
 * this five-argument cdecl frame synchronously. Keep its full RTTI walk,
 * including subobject adjustment, and allocate at most one result. */
static int lb_thunk_89d610_native(lua_State *L) {
    const int mode = lua_native_mode();
    uint32_t self;
    if (!mode || !lb_get_self(L, 0x00c8297au, 0, &self) ||
        (self && !isaac_is_guest_range(self, 4u))) {
        ++g_lbt_guest;
        return g_lb_guest(L, 0x0089d610u, LUA_TRAMPOLINES);
    }
    const uint32_t frame[] = { 0x0089d655u, self, 0u, 0x00c5d5dcu, 0x00c5d6dcu, 0u };
    CpuState cpu;
    cpu_init_fast(&cpu);
    cpu.ESP = isaac_va(frame);
    imp_vcruntime140____RTDynamicCast(&cpu);
    if (mode == 2) {
        const int top = lua_gettop(L);
        const int n = g_lb_guest(L, 0x0089d610u, LUA_TRAMPOLINES);
        lb_check_method(0x0089d610u, n == 1 && lua_gettop(L) == top + 1 &&
                        lb_check_pointer(L, 0x00c829c8u, 1, cpu.EAX));
        return n;
    }
    lb_push_pointer(L, 0x00c829c8u, cpu.EAX);
    ++g_lbt_native;
    return 1;
}

/* The outer __index verifier must not call a getter a second time. */
static int lb_single_call_getter(lua_CFunction f) {
    return f == lb_thunk_8ac850_native ||
           f == lb_thunk_8b8370_native ||
           f == lb_thunk_8b5aa0_native ||
           f == lb_thunk_8ae040_native ||
           f == lb_thunk_89c650_native ||
           f == lb_thunk_8afd70_native ||
           f == lb_thunk_8b0f80_native ||
           f == lb_thunk_8b47c0_native ||
           f == lb_thunk_8b88e0_native ||
           f == lb_thunk_8b8980_native ||
           f == lb_thunk_89dc90_native ||
           f == lb_thunk_89c530_native ||
           f == lb_thunk_8b3440_native ||
           f == lb_thunk_89d610_native ||
           f == lb_thunk_899710_native ||
           f == lb_thunk_8ab750_native;
}

extern int isaac_lua_can_elide_ref(lua_State *L);

/* 0x0086ef50 -> 0x00897500 (checkinteger at the duplicated top argument)
 * -> 0x00417870. An empty vector returns NO results. An out-of-bounds
 * unsigned index selects slot zero. Invalid conversions retain the original
 * stack, registry side effects and argument number via the lifted path. */
static int lb_thunk_86ef50_native(lua_State *L) {
    const int mode = lua_native_mode();
    if (!mode) goto lifted;
    const uint32_t game = isaac_r32(0x00c71678u);
    uint32_t ptr = 0u;
    int n = 0;
    if (game) {
        if (!isaac_is_guest_range(game, 0x1bab0u)) goto lifted;
        const uint32_t first = isaac_r32(game + 0x1baa8u);
        const uint32_t last = isaac_r32(game + 0x1baacu);
        if (last < first || ((last - first) & 3u)) goto lifted;
        const uint32_t count = (last - first) >> 2;
        if (count) {
            if (!first || !isaac_is_guest_range(first, last - first)) goto lifted;
            uint32_t index = 0;
            if (!lua_isnoneornil(L, 1)) {
                int ok;
                index = (uint32_t)lua_tointegerx(L, 1, &ok);
                if (!ok) goto lifted;
            }
            ptr = isaac_r32(first + (index < count ? index * 4u : 0u));
            n = 1;
        }
    }
    if (mode == 2) {
        const int top = lua_gettop(L);
        const int actual = g_lb_guest(L, 0x0086ef50u, LUA_TRAMPOLINES);
        lb_check_method(0x0086ef50u, actual == n && lua_gettop(L) == top + n &&
                        (!n || lb_check_pointer(L, 0x00c829c8u, 1, ptr)));
        return actual;
    }
    if (!lua_isnoneornil(L, 1) && !isaac_lua_can_elide_ref(L)) goto lifted;
    if (n) lb_push_pointer(L, 0x00c829c8u, ptr);
    ++g_lbt_native;
    return n;
lifted:
    ++g_lbt_guest;
    return g_lb_guest(L, 0x0086ef50u, LUA_TRAMPOLINES);
}

/* 0x008adb50: Vector thiscall(self:0xc829c8 const=0, Vector* out) */
static int impl_thunk_8adb50(lua_State *L, const void *uv0) {
    if (!uv0) return 0;
    const uint32_t fn = *(const uint32_t *)uv0;
    if (!isaac_in_image(fn)) return 0;
    uint32_t self = 0;
    if (!lb_get_self(L, 0x00c829c8u, 0, &self)) return 0;
    CpuState cpu;
    cpu_init_fast(&cpu);
    cpu.ECX = self;
    const uint32_t out_va = lua_guest_invoke_with_scratch(fn, &cpu, 16u, NULL, 0u);
    uint32_t w0 = isaac_r32(out_va), w1 = isaac_r32(out_va + 4u);
    uint32_t *u = lb_new_ud(L, 0x10u, 0x00c82980u, 0x00b73574u);
    u[1] = isaac_va(u) + 8u;
    u[2] = w0;
    u[3] = w1;
    return 1;
}
static int lb_thunk_8adb50_native(lua_State *L) {
    return lb_thunk_run(L, 0x008adb50u, "thunk_8adb50", impl_thunk_8adb50, lb_uv0_ud(L), 0);
}

/* 0x008ad980: bool thiscall(self:0xc829c8 const=1, int arg2, bool arg3) */
static int impl_thunk_8ad980(lua_State *L, const void *uv0) {
    if (!uv0) return 0;
    const uint32_t fn = *(const uint32_t *)uv0;
    if (!isaac_in_image(fn)) return 0;
    uint32_t self = 0;
    if (!lb_get_self(L, 0x00c829c8u, 1, &self)) return 0;
    const uint32_t b3 = lua_toboolean(L, 3) ? 1u : 0u;
    int ok2 = 0;
    const lua_Integer a2 = lua_tointegerx(L, 2, &ok2);
    if (!ok2) return 0;
    if (fn == 0x007706e0u) {
        const int r = isaac_fast_has_collectible(self, (int32_t)a2, b3);
        if (r >= 0) { lua_pushboolean(L, r != 0); return 1; }
    }
    CpuState cpu;
    cpu_init_fast(&cpu);
    cpu.ECX = self;
    const uint32_t args[2] = { (uint32_t)(int32_t)a2, b3 };
    isaac_lua_guest_invoke(fn, &cpu, args, 2u);
    lua_pushboolean(L, (cpu.EAX & 0xffu) != 0u);
    return 1;
}
static int lb_thunk_8ad980_native(lua_State *L) {
    return lb_thunk_run(L, 0x008ad980u, "thunk_8ad980", impl_thunk_8ad980, lb_uv0_ud(L), 1);
}

/* 0x008b40a0: ptr* thiscall(self:0xc82a07 const=1, int arg2) -> UserdataPtr(0xc82a1e) | nil */
static int impl_thunk_8b40a0(lua_State *L, const void *uv0) {
    if (!uv0) return 0;
    const uint32_t fn = *(const uint32_t *)uv0;
    if (!isaac_in_image(fn)) return 0;
    uint32_t self = 0;
    if (!lb_get_self(L, 0x00c82a07u, 1, &self)) return 0;
    int ok2 = 0;
    const lua_Integer a2 = lua_tointegerx(L, 2, &ok2);
    if (!ok2) return 0;
    uint32_t res_ptr = 0u;
    if (fn == 0x00436060u && self) {
        /* Room::GetGridEntity(int idx): idx <= 0x1bf ? self->grid[idx] : NULL */
        const uint32_t idx = (uint32_t)(int32_t)a2;
        if (idx <= 0x1bfu) {
            const uint32_t slot_va = self + idx * 4u + 0x24u;
            if (slot_va < self || !isaac_is_guest_range(slot_va, 4u)) return 0;
            res_ptr = isaac_r32(slot_va);
        }
    } else {
        CpuState cpu;
        cpu_init_fast(&cpu);
        cpu.ECX = self;
        const uint32_t args[1] = { (uint32_t)(int32_t)a2 };
        isaac_lua_guest_invoke(fn, &cpu, args, 1u);
        res_ptr = cpu.EAX;
    }
    if (!res_ptr) { lua_pushnil(L); return 1; }
    uint32_t *u = lb_new_ud(L, 8u, 0x00c82a1eu, 0x00b753c8u);
    u[1] = res_ptr;
    return 1;
}
static int lb_thunk_8b40a0_native(lua_State *L) {
    return lb_thunk_run(L, 0x008b40a0u, "thunk_8b40a0", impl_thunk_8b40a0, lb_uv0_ud(L), 1);
}

/* 0x008978d0: bool cdecl(int arg1, int arg2) */
static int impl_thunk_8978d0(lua_State *L, const void *uv0) {
    if (!uv0) return 0;
    const uint32_t fn = *(const uint32_t *)uv0;
    if (!isaac_in_image(fn)) return 0;
    int ok2 = 0, ok1 = 0;
    const lua_Integer a2 = lua_tointegerx(L, 2, &ok2);
    const lua_Integer a1 = lua_tointegerx(L, 1, &ok1);
    if (!ok1 || !ok2) return 0;
    CpuState cpu;
    cpu_init_fast(&cpu);
    const uint32_t args[2] = { (uint32_t)(int32_t)a1, (uint32_t)(int32_t)a2 };
    isaac_lua_guest_invoke(fn, &cpu, args, 2u);
    lua_pushboolean(L, (cpu.EAX & 0xffu) != 0u);
    return 1;
}
static int lb_thunk_8978d0_native(lua_State *L) {
    return lb_thunk_run(L, 0x008978d0u, "thunk_8978d0", impl_thunk_8978d0, lb_uv0_ud(L), 1);
}

/* 0x0089c460: int32 thiscall(self:0xc829c8 const=1) */
static int impl_thunk_89c460(lua_State *L, const void *uv0) {
    return lb_const_getter(L, uv0, 0x00c829c8u, LB_FASTPROP_I32, 0u);
}
static int lb_thunk_89c460_native(lua_State *L) {
    return lb_thunk_run(L, 0x0089c460u, "thunk_89c460", impl_thunk_89c460, lb_uv0_ud(L), 1);
}

/* 0x008afcf0: int32 thiscall(self:0xc829c8 const=1, bool arg2) */
static int impl_thunk_8afcf0(lua_State *L, const void *uv0) {
    if (!uv0) return 0;
    const uint32_t fn = *(const uint32_t *)uv0;
    if (!isaac_in_image(fn)) return 0;
    uint32_t self = 0;
    if (!lb_get_self(L, 0x00c829c8u, 1, &self)) return 0;
    const uint32_t b2 = lua_toboolean(L, 2) ? 1u : 0u;
    CpuState cpu;
    cpu_init_fast(&cpu);
    cpu.ECX = self;
    const uint32_t args[1] = { b2 };
    isaac_lua_guest_invoke(fn, &cpu, args, 1u);
    lua_pushinteger(L, (lua_Integer)(int32_t)cpu.EAX);
    return 1;
}
static int lb_thunk_8afcf0_native(lua_State *L) {
    return lb_thunk_run(L, 0x008afcf0u, "thunk_8afcf0", impl_thunk_8afcf0, lb_uv0_ud(L), 1);
}

/* 0x0089de30: uint32 thiscall(self:0xc8297a const=1) */
static int impl_thunk_89de30(lua_State *L, const void *uv0) {
    return lb_const_getter(L, uv0, 0x00c8297au, LB_FASTPROP_U32, 0u);
}
static int lb_thunk_89de30_native(lua_State *L) {
    return lb_thunk_run(L, 0x0089de30u, "thunk_89de30", impl_thunk_89de30, lb_uv0_ud(L), 1);
}

/* 0x0089de90: int32 thiscall(self:0xc8297a const=1) */
static int impl_thunk_89de90(lua_State *L, const void *uv0) {
    return lb_const_getter(L, uv0, 0x00c8297au, LB_FASTPROP_I32, 0u);
}
static int lb_thunk_89de90_native(lua_State *L) {
    return lb_thunk_run(L, 0x0089de90u, "thunk_89de90", impl_thunk_89de90, lb_uv0_ud(L), 1);
}

/* 0x008b8410: ptr* thiscall(self:0xc82a13 const=0) -> UserdataPtr(0xc82a07) | nil */
static int impl_thunk_8b8410(lua_State *L, const void *uv0) {
    if (!uv0) return 0;
    const uint32_t fn = *(const uint32_t *)uv0;
    if (!isaac_in_image(fn)) return 0;
    uint32_t self = 0;
    if (!lb_get_self(L, 0x00c82a13u, 0, &self)) return 0;
    uint32_t res_ptr = 0u;
    if (fn == 0x00407480u && self && isaac_is_guest_range(self, 0x18304u)) {
        /* Game::GetRoom(): mov eax, [ecx + 0x18300]; ret */
        res_ptr = isaac_r32(self + 0x18300u);
    } else {
        CpuState cpu;
        cpu_init_fast(&cpu);
        cpu.ECX = self;
        isaac_lua_guest_invoke(fn, &cpu, NULL, 0u);
        res_ptr = cpu.EAX;
    }
    if (!res_ptr) { lua_pushnil(L); return 1; }
    uint32_t *u = lb_new_ud(L, 8u, 0x00c82a07u, 0x00b753c8u);
    u[1] = res_ptr;
    return 1;
}
static int lb_thunk_8b8410_native(lua_State *L) {
    return lb_thunk_run(L, 0x008b8410u, "thunk_8b8410", impl_thunk_8b8410, lb_uv0_ud(L), 1);
}

/* 0x0085c810: luabridge static/namespace __index */
static int lb_index_static_native(lua_State *L) {
    const int mode = lua_native_mode();
    if (mode == 0) { ++g_lbt_guest; return g_lb_guest(L, 0x0085c810u, LUA_TRAMPOLINES); }
    if (mode == 1) {
        lua_CFunction gfn = NULL;
        void *guv = NULL;
        const int kind = isaac_lua_index_static_fast(L, &gfn, &guv);
        if (kind == IX_GUEST) { ++g_lbt_guest; return g_lb_guest(L, 0x0085c810u, LUA_TRAMPOLINES); }
        ++g_lbt_native;
        if (kind == IX_GETTER) {
            if (gfn && lb_try_direct_getter(L, gfn, guv)) return 1;
            lua_pushvalue(L, 1);
            lua_callk(L, 1, 1, 0, NULL);
        }
        return 1;
    }
    const int top0 = lua_gettop(L);
    const int kind = isaac_lua_index_static_fast(L, NULL, NULL);
    if (kind == IX_GUEST) { ++g_lbt_guest; return g_lb_guest(L, 0x0085c810u, LUA_TRAMPOLINES); }
    if (kind == IX_GETTER && lb_single_call_getter(lua_tocfunction(L, -1))) {
        lua_settop(L, top0);
        return g_lb_guest(L, 0x0085c810u, LUA_TRAMPOLINES);
    }
    const int found = top0 + 1;
    const int nres = g_lb_guest(L, 0x0085c810u, LUA_TRAMPOLINES);
    const int res = lua_gettop(L);
    int ok = (nres == 1 && res > found);
    if (ok && kind == IX_GETTER) {
        lua_pushvalue(L, found);
        lua_pushvalue(L, 1);
        lua_callk(L, 1, 1, 0, NULL);
        ok = lb_same(L, -1, res);
        lua_settop(L, -2);
    } else if (ok) {
        ok = lb_same(L, found, res);
    }
    ++g_lbt_checked;
    if (!ok && ++g_lbt_bad <= 20u)
        isaac_log("[isaac][lua] native thunk MISMATCH #%u (static __index 0x0085c810): kind=%d native %s, lifted %d %s",
                  g_lbt_bad, kind, luaL_typename(L, found), nres, res > found ? luaL_typename(L, res) : "-");
    if (g_lbt_checked == 1000u || g_lbt_checked == 10000u || g_lbt_checked % 200000u == 0u)
        isaac_log("[isaac][lua] native thunk verify: %u calls compared, %u mismatch(es)", g_lbt_checked, g_lbt_bad);
    if (nres > 0) lua_remove(L, found);
    else lua_settop(L, top0);
    return nres;
}

/* 0x008a8740: Vector thiscall(const Vector* self:0xc82980, Vector* out, const Vector* arg2) */
static int impl_thunk_8a8740(lua_State *L, const void *uv0) {
    if (!uv0) return 0;
    const uint32_t fn = *(const uint32_t *)uv0;
    if (!isaac_in_image(fn)) return 0;
    uint32_t self = 0, v2_va = 0;
    if (!lb_get_self(L, 0x00c82980u, 1, &self)) return 0;
    if (!lb_get_vec_nonnull(L, 2, &v2_va)) return 0;
    uint32_t w0, w1;
    if ((fn == 0x00a10420u || fn == 0x00a10480u) && self && isaac_is_guest_range(self, 8u)) {
        /* 0x00a10420 Vector::__add (movss [edx]; addss [ecx]),
         * 0x00a10480 Vector::__sub (movss [ecx]; subss [edx]). */
        float ax, ay, bx, by, rx, ry;
        memcpy(&ax, isaac_g(self), 4);
        memcpy(&ay, isaac_g(self + 4u), 4);
        memcpy(&bx, isaac_g(v2_va), 4);
        memcpy(&by, isaac_g(v2_va + 4u), 4);
        if (fn == 0x00a10420u) { rx = bx + ax; ry = by + ay; }
        else                   { rx = ax - bx; ry = ay - by; }
        memcpy(&w0, &rx, 4);
        memcpy(&w1, &ry, 4);
    } else {
        uint32_t v2_copy[2];
        memcpy(v2_copy, isaac_g(v2_va), 8u);
        CpuState cpu;
        cpu_init_fast(&cpu);
        cpu.ECX = self;
        /* scratch[0..7] = out Vector, scratch[8..15] = v2 copy; args = (&out, &v2) */
        const uint32_t offs[2] = { 0u, 8u };
        const uint32_t out_va = lua_guest_invoke_scratch_ptrs(fn, &cpu, 16u, 8u, v2_copy, 8u, offs, 2u);
        w0 = isaac_r32(out_va);
        w1 = isaac_r32(out_va + 4u);
    }
    uint32_t *u = lb_new_ud(L, 0x10u, 0x00c82980u, 0x00b73574u);
    u[1] = isaac_va(u) + 8u;
    u[2] = w0;
    u[3] = w1;
    return 1;
}
static int lb_thunk_8a8740_native(lua_State *L) {
    return lb_thunk_run(L, 0x008a8740u, "Vector_binop", impl_thunk_8a8740, lb_uv0_ud(L), 1);
}

/* 0x008a9790: void thiscall(Sprite* self:0xc8298f, const Vector* v2, const Vector* v3, const Vector* v4) */
static int impl_thunk_8a9790(lua_State *L, const void *uv0) {
    if (!uv0) return 0;
    const uint32_t fn = *(const uint32_t *)uv0;
    if (!isaac_in_image(fn)) return 0;
    uint32_t self = 0, v2_va = 0, v3_va = 0, v4_va = 0;
    if (!lb_get_self(L, 0x00c8298fu, 0, &self)) return 0;
    if (!lb_get_vec_nonnull(L, 4, &v4_va)) return 0;
    if (!lb_get_vec_nonnull(L, 3, &v3_va)) return 0;
    if (!lb_get_vec_nonnull(L, 2, &v2_va)) return 0;
    uint32_t vecs[6];
    memcpy(vecs + 0, isaac_g(v2_va), 8u);
    memcpy(vecs + 2, isaac_g(v3_va), 8u);
    memcpy(vecs + 4, isaac_g(v4_va), 8u);
    CpuState cpu;
    cpu_init_fast(&cpu);
    cpu.ECX = self;
    const uint32_t offs[3] = { 0u, 8u, 16u };
    (void)lua_guest_invoke_scratch_ptrs(fn, &cpu, 32u, 0u, vecs, 24u, offs, 3u);
    return 1;
}
static int lb_thunk_8a9790_native(lua_State *L) {
    const int mode = lua_native_mode();
    if (mode == 1) {
        if (impl_thunk_8a9790(L, lb_uv0_ud(L))) { ++g_lbt_native; return 0; }
    }
    ++g_lbt_guest;
    return g_lb_guest(L, 0x008a9790u, LUA_TRAMPOLINES);
}

/* ---- Release 30 Wave 3 native LuaBridge thunks --------------------------- */

/* 0x008bb5c0: Color(r, g, b, a, ro, go, bo) constructor -> UserdataValue(0xc8298c, 0x34 B).
 * Pure C, zero guest calls. Falls back if any argument 2..8 is non-numeric. */
static int impl_color_ctor(lua_State *L, const void *uv0) {
    (void)uv0;
    float vals[7];
    for (int i = 0; i < 7; ++i) {
        int ok = 0;
        lua_Number n = lua_tonumberx(L, 2 + i, &ok);
        if (!ok) return 0;
        vals[i] = (float)n;
    }
    uint32_t *u = lb_new_ud(L, 0x34u, 0x00c8298cu, 0x00b73634u);
    u[1] = isaac_va(u) + 8u;
    float *f = (float *)(u + 2);
    f[0] = vals[0]; f[1] = vals[1]; f[2] = vals[2]; f[3] = vals[3];
    f[4] = 0.0f;    f[5] = 0.0f;    f[6] = 0.0f;    f[7] = 0.0f;
    f[8] = vals[4]; f[9] = vals[5]; f[10] = vals[6];
    return 1;
}
static int lb_color_ctor_native(lua_State *L) {
    return lb_thunk_run(L, 0x008bb5c0u, "Color_ctor", impl_color_ctor, NULL, 1);
}

/* 0x008a95f0: void thiscall(Sprite* self:0xc8298f const=0, const std::string& anim, int32 frame).
 * Builds an MSVC SSO std::string directly on guest scratch when len <= 15,
 * skipping 5 guest string alloc/copy/dtor calls per call. */
static int impl_thunk_8a95f0(lua_State *L, const void *uv0) {
    if (!uv0) return 0;
    const uint32_t fn = *(const uint32_t *)uv0;
    if (!isaac_in_image(fn)) return 0;
    uint32_t self = 0;
    if (!lb_get_self(L, 0x00c8298fu, 0, &self)) return 0;
    int ok = 0;
    const lua_Integer a3 = lua_tointegerx(L, 3, &ok);
    if (!ok) return 0;
    if (lua_type(L, 2) != LUA_TSTRING) return 0;
    size_t len = 0;
    const char *str = lua_tolstring(L, 2, &len);
    if (!str || len > 15u) return 0; /* long strings fall back to guest heap string */
    uint8_t sso[24];
    memset(sso, 0, sizeof sso);
    if (len) memcpy(sso, str, len);
    const uint32_t ulen = (uint32_t)len, ucap = 15u;
    memcpy(sso + 16, &ulen, 4);
    memcpy(sso + 20, &ucap, 4);
    CpuState cpu;
    cpu_init_fast(&cpu);
    cpu.ECX = self;
    const uint32_t extra[1] = { (uint32_t)a3 };
    lua_guest_invoke_scratch_in(fn, &cpu, 32u, sso, 24u, extra, 1u);
    return 1;
}
static int lb_thunk_8a95f0_native(lua_State *L) {
    const int mode = lua_native_mode();
    if (mode == 1) {
        if (impl_thunk_8a95f0(L, lb_uv0_ud(L))) { ++g_lbt_native; return 0; }
    }
    ++g_lbt_guest;
    return g_lb_guest(L, 0x008a95f0u, LUA_TRAMPOLINES);
}

/* 0x008a8ec0: uint32 thiscall(const Font* self:0xc82989 const=1, const char* s) -> lua_Integer (unsigned). */
static int impl_thunk_8a8ec0(lua_State *L, const void *uv0) {
    if (!uv0) return 0;
    const uint32_t fn = *(const uint32_t *)uv0;
    if (!isaac_in_image(fn)) return 0;
    uint32_t self = 0;
    if (!lb_get_self(L, 0x00c82989u, 1, &self)) return 0;
    uint32_t s_va = 0u;
    const int ty = lua_type(L, 2);
    if (ty == LUA_TNIL) {
        s_va = 0u;
    } else if (ty == LUA_TSTRING) {
        const char *s = lua_tolstring(L, 2, NULL);
        if (!s) return 0;
        s_va = isaac_va(s);
        if (!isaac_is_guest_va(s_va)) return 0;
    } else {
        return 0;
    }
    CpuState cpu;
    cpu_init_fast(&cpu);
    cpu.ECX = self;
    uint32_t args[1] = { s_va };
    isaac_lua_guest_invoke(fn, &cpu, args, 1u);
    lua_pushinteger(L, (lua_Integer)(uint32_t)cpu.EAX);
    return 1;
}
static int lb_thunk_8a8ec0_native(lua_State *L) {
    return lb_thunk_run(L, 0x008a8ec0u, "thunk_8a8ec0", impl_thunk_8a8ec0, lb_uv0_ud(L), 1);
}

/* 0x0089e6b0: void thiscall(Sprite* self:0xc8298f const=0, const Color& col:0xc8298c). */
static int impl_thunk_89e6b0(lua_State *L, const void *uv0) {
    if (!uv0) return 0;
    const uint32_t fn = *(const uint32_t *)uv0;
    if (!isaac_in_image(fn)) return 0;
    uint32_t self = 0, col_va = 0;
    if (!lb_get_self(L, 0x00c8298fu, 0, &self)) return 0;
    if (lua_type(L, 2) == LUA_TNIL) return 0;
    if (!lb_get_self_at(L, 2, 0x00c8298cu, 1, &col_va) || !col_va) return 0;
    if (!isaac_is_guest_range(col_va, 0x2cu)) return 0;
    uint8_t col_copy[0x2c];
    memcpy(col_copy, isaac_g(col_va), 0x2cu);
    CpuState cpu;
    cpu_init_fast(&cpu);
    cpu.ECX = self;
    const uint32_t offs[1] = { 0u };
    (void)lua_guest_invoke_scratch_ptrs(fn, &cpu, 48u, 0u, col_copy, 0x2cu, offs, 1u);
    return 1;
}
static int lb_thunk_89e6b0_native(lua_State *L) {
    const int mode = lua_native_mode();
    if (mode == 1) {
        if (impl_thunk_89e6b0(L, lb_uv0_ud(L))) { ++g_lbt_native; return 0; }
    }
    ++g_lbt_guest;
    return g_lb_guest(L, 0x0089e6b0u, LUA_TRAMPOLINES);
}

/* 0x00898e70: ptr* cdecl() -> UserdataPtr(0xc82a13, vtable 0xb753c8) | nil. */
static int impl_thunk_898e70(lua_State *L, const void *uv0) {
    if (!uv0) return 0;
    const uint32_t fn = *(const uint32_t *)uv0;
    if (!isaac_in_image(fn)) return 0;
    uint32_t res_ptr = 0u;
    if (fn == 0x0086fc60u) {
        /* Game(): mov eax, [0x00c71678]; ret */
        res_ptr = isaac_r32(0x00c71678u);
    } else {
        CpuState cpu;
        cpu_init_fast(&cpu);
        isaac_lua_guest_invoke(fn, &cpu, NULL, 0u);
        res_ptr = cpu.EAX;
    }
    if (!res_ptr) { lua_pushnil(L); return 1; }
    uint32_t *u = lb_new_ud(L, 8u, 0x00c82a13u, 0x00b753c8u);
    u[1] = res_ptr;
    return 1;
}
static int lb_thunk_898e70_native(lua_State *L) {
    return lb_thunk_run(L, 0x00898e70u, "thunk_898e70", impl_thunk_898e70, lb_uv0_ud(L), 1);
}

/* 0x008ad660: int32 thiscall(const Entity* self:0xc829c8 const=1, int32 a2). */
static int impl_thunk_8ad660(lua_State *L, const void *uv0) {
    if (!uv0) return 0;
    const uint32_t fn = *(const uint32_t *)uv0;
    if (!isaac_in_image(fn)) return 0;
    uint32_t self = 0;
    if (!lb_get_self(L, 0x00c829c8u, 1, &self)) return 0;
    int ok = 0;
    const lua_Integer a2 = lua_tointegerx(L, 2, &ok);
    if (!ok) return 0;
    CpuState cpu;
    cpu_init_fast(&cpu);
    cpu.ECX = self;
    uint32_t args[1] = { (uint32_t)a2 };
    isaac_lua_guest_invoke(fn, &cpu, args, 1u);
    lua_pushinteger(L, (lua_Integer)(int32_t)cpu.EAX);
    return 1;
}
static int lb_thunk_8ad660_native(lua_State *L) {
    return lb_thunk_run(L, 0x008ad660u, "thunk_8ad660", impl_thunk_8ad660, lb_uv0_ud(L), 1);
}

/* 0x008ada20: int32 thiscall(const Entity* self:0xc829c8 const=1, int32 a2, bool a3). */
static int impl_thunk_8ada20(lua_State *L, const void *uv0) {
    if (!uv0) return 0;
    const uint32_t fn = *(const uint32_t *)uv0;
    if (!isaac_in_image(fn)) return 0;
    uint32_t self = 0;
    if (!lb_get_self(L, 0x00c829c8u, 1, &self)) return 0;
    const uint32_t b3 = lua_toboolean(L, 3) ? 1u : 0u;
    int ok = 0;
    const lua_Integer a2 = lua_tointegerx(L, 2, &ok);
    if (!ok) return 0;
    CpuState cpu;
    cpu_init_fast(&cpu);
    cpu.ECX = self;
    uint32_t args[2] = { (uint32_t)a2, b3 };
    isaac_lua_guest_invoke(fn, &cpu, args, 2u);
    lua_pushinteger(L, (lua_Integer)(int32_t)cpu.EAX);
    return 1;
}
static int lb_thunk_8ada20_native(lua_State *L) {
    return lb_thunk_run(L, 0x008ada20u, "thunk_8ada20", impl_thunk_8ada20, lb_uv0_ud(L), 1);
}

/* ---- Release 31 native property getters (top lb_index_native -> lua_callk) ---- */

/* 0x0089f590: float thiscall(const Color* self:0xc8298c const=1) -> lua_pushnumber */
static int impl_thunk_89f590(lua_State *L, const void *uv0) {
    return lb_const_getter(L, uv0, 0x00c8298cu, LB_FASTPROP_VEC_F32, 0u);
}
static int lb_thunk_89f590_native(lua_State *L) {
    return lb_thunk_run(L, 0x0089f590u, "thunk_89f590", impl_thunk_89f590, lb_uv0_ud(L), 1);
}

/* 0x0089bf10: uint32 thiscall(const EntityPlayer* self:0xc829c8 const=1) -> lua_pushinteger (u32) */
static int impl_thunk_89bf10(lua_State *L, const void *uv0) {
    return lb_const_getter(L, uv0, 0x00c829c8u, LB_FASTPROP_U32, 0u);
}
static int lb_thunk_89bf10_native(lua_State *L) {
    return lb_thunk_run(L, 0x0089bf10u, "thunk_89bf10", impl_thunk_89bf10, lb_uv0_ud(L), 1);
}

/* 0x0089a5d0: Vector thiscall(const GridEntity* self:0xc82a1e const=1, Vector* out) */
static int impl_thunk_89a5d0(lua_State *L, const void *uv0) {
    if (!uv0) return 0;
    const uint32_t fn = *(const uint32_t *)uv0;
    if (!isaac_in_image(fn)) return 0;
    uint32_t self = 0;
    if (!lb_get_self(L, 0x00c82a1eu, 1, &self)) return 0;
    CpuState cpu;
    cpu_init_fast(&cpu);
    cpu.ECX = self;
    const uint32_t out_va = lua_guest_invoke_with_scratch(fn, &cpu, 16u, NULL, 0u);
    uint32_t w0 = isaac_r32(out_va), w1 = isaac_r32(out_va + 4u);
    uint32_t *u = lb_new_ud(L, 0x10u, 0x00c82980u, 0x00b73574u);
    u[1] = isaac_va(u) + 8u;
    u[2] = w0;
    u[3] = w1;
    return 1;
}
static int lb_thunk_89a5d0_native(lua_State *L) {
    return lb_thunk_run(L, 0x0089a5d0u, "thunk_89a5d0", impl_thunk_89a5d0, lb_uv0_ud(L), 1);
}

/* 0x0089bac0: ptr* thiscall(const EntityFamiliar* self:0xc829d1 const=1) -> UserdataPtr(0xc829c8) | nil */
static int impl_thunk_89bac0(lua_State *L, const void *uv0) {
    return lb_const_getter(L, uv0, 0x00c829d1u, LB_FASTPROP_U32, 0x00c829c8u);
}
static int lb_thunk_89bac0_native(lua_State *L) {
    return lb_thunk_run(L, 0x0089bac0u, "thunk_89bac0", impl_thunk_89bac0, lb_uv0_ud(L), 1);
}

/* 0x0089d760: ptr* thiscall(const Entity* self:0xc8297a const=1) -> UserdataPtr(0xc8297a) | nil */
static int impl_thunk_89d760(lua_State *L, const void *uv0) {
    return lb_const_getter(L, uv0, 0x00c8297au, LB_FASTPROP_U32, 0x00c8297au);
}
static int lb_thunk_89d760_native(lua_State *L) {
    return lb_thunk_run(L, 0x0089d760u, "thunk_89d760", impl_thunk_89d760, lb_uv0_ud(L), 1);
}

/* 0x008c2470: 0xc82a04 pointer property getter -> UserdataPtr(0xc82a00) | nil (zero guest calls) */
static int impl_prop_c82a04_ptr_a00(lua_State *L, const void *uv0) {
    if (!uv0) return 0;
    uint32_t self = 0;
    if (!lb_get_self(L, 0x00c82a04u, 1, &self) || !self) return 0;
    const uint32_t off = *(const uint32_t *)uv0;
    if (self + off < self || !isaac_is_guest_range(self + off, 4u)) return 0;
    const uint32_t ptr = isaac_r32(self + off);
    if (!ptr) { lua_pushnil(L); return 1; }
    uint32_t *u = lb_new_ud(L, 8u, 0x00c82a00u, 0x00b753c8u);
    u[1] = ptr;
    return 1;
}
static int lb_prop_c82a04_ptr_a00_native(lua_State *L) {
    return lb_thunk_run(L, 0x008c2470u, "c82a04.ptr_a00", impl_prop_c82a04_ptr_a00, lb_uv0_ud(L), 1);
}

/* 0x008c2220: 0xc82a01 MSVC std::string property getter -> lua_pushlstring (zero guest calls) */
static int impl_prop_c82a01_stdstr(lua_State *L, const void *uv0) {
    if (!uv0) return 0;
    uint32_t self = 0;
    if (!lb_get_self(L, 0x00c82a01u, 1, &self) || !self) return 0;
    const uint32_t off = *(const uint32_t *)uv0;
    const uint32_t s_va = self + off;
    if (s_va < self || !isaac_is_guest_range(s_va, 0x18u)) return 0;
    const uint32_t len = isaac_r32(s_va + 0x10u);
    const uint32_t cap = isaac_r32(s_va + 0x14u);
    const uint32_t buf_va = (cap >= 0x10u) ? isaac_r32(s_va) : s_va;
    if (len > 0u && (!buf_va || len > cap || !isaac_is_guest_range(buf_va, len))) return 0;
    lua_pushlstring(L, len ? (const char *)isaac_g(buf_va) : "", (size_t)len);
    return 1;
}
static int lb_prop_c82a01_stdstr_native(lua_State *L) {
    return lb_thunk_run(L, 0x008c2220u, "c82a01.stdstr", impl_prop_c82a01_stdstr, lb_uv0_ud(L), 1);
}

/* Direct getter dispatch from lb_index_native (skips lua_callk/luaD_precall/poscall). */
static int impl_prop_bs_i64(lua_State *L, const void *uv0);
static int lb_prop_bs_i64_native(lua_State *L);
static int impl_prop_player_bs(lua_State *L, const void *uv0);
static int lb_prop_player_bs_native(lua_State *L);
static int impl_prop_tear_bs(lua_State *L, const void *uv0);
static int lb_prop_tear_bs_native(lua_State *L);
static int impl_prop_bomb_bs(lua_State *L, const void *uv0);
static int lb_prop_bomb_bs_native(lua_State *L);
static int impl_prop_laser_bs(lua_State *L, const void *uv0);
static int lb_prop_laser_bs_native(lua_State *L);
static int impl_prop_knife_bs(lua_State *L, const void *uv0);
static int lb_prop_knife_bs_native(lua_State *L);
static int lb_bs_ctor_native(lua_State *L);

/* ---- 1e-main. native BitSet128 / Vector.__mul / TearFlags / EndClass ----
 *
 * Wall-time Fiend Folio heavy profiling put 30.9% of total runtime (4,750 ms)
 * in luaT_callTM + ~1,200 ms in resulting userdata alloc/GC: resources/scripts/
 * main.lua implements BitSet128 metamethods (__band/__bor/__bxor/__bnot/__shl/
 * __shr/__eq/__lt/__le/__call), Vector.__mul, Entity*:HasTearFlags, and the
 * EndClass() __index wrapper across 19 core classes in pure Lua. Each
 * HasTearFlags() did 10 metamethod/__index calls and 2 BitSet128 allocations.
 * Installing native C equivalents right after main.lua completes (respecting
 * ISAAC_LUA_NATIVE=0/1/2) keeps exact semantics with zero Lua VM bounce. */
static uint32_t g_main_native, g_main_fallback, g_main_checked, g_main_bad;
static char g_main_natives_key;
static lua_State *g_main_lua_pending;

static inline int bs_read_at(lua_State *L, int idx, int allow_num, uint64_t *l_out, uint64_t *h_out) {
    if (allow_num && lua_type(L, idx) == LUA_TNUMBER) {
        int ok = 0;
        lua_Integer v = lua_tointegerx(L, idx, &ok);
        if (!ok) return 0;
        *l_out = (uint64_t)v;
        *h_out = 0ull;
        return 1;
    }
    uint32_t ptr = 0u;
    if (lua_type(L, idx) == LUA_TNIL) return 0;
    if (!lb_get_self_at(L, idx, 0x00c8299bu, 1, &ptr) || !ptr) return 0;
    if (!isaac_is_guest_range(ptr, 16u)) return 0;
    memcpy(l_out, isaac_g(ptr), 8);
    memcpy(h_out, isaac_g(ptr + 8u), 8);
    return 1;
}

static inline void bs_push(lua_State *L, uint64_t l, uint64_t h) {
    uint32_t *u = lb_new_ud(L, 0x18u, 0x00c8299bu, 0x00b7364cu);
    u[1] = isaac_va(u) + 8u;
    memcpy(u + 2, &l, 8);
    memcpy(u + 4, &h, 8);
}

static inline uint64_t lua_shl64(uint64_t x, int64_t y) {
    if (y <= -64 || y >= 64) return 0ull;
    return y < 0 ? (x >> (uint64_t)(-y)) : (x << (uint64_t)y);
}
static inline uint64_t lua_shr64(uint64_t x, int64_t y) {
    return lua_shl64(x, -y);
}

/* 0x008bc330: BitSet128(l, h) C++ __call constructor */
static int impl_bs_ctor(lua_State *L, const void *uv0) {
    (void)uv0;
    int ok3 = 0, ok2 = 0;
    const lua_Integer h = lua_tointegerx(L, 3, &ok3);
    const lua_Integer l = lua_tointegerx(L, 2, &ok2);
    if (!ok2 || !ok3) return 0;
    bs_push(L, (uint64_t)l, (uint64_t)h);
    return 1;
}
static int lb_bs_ctor_native(lua_State *L) {
    return lb_thunk_run(L, 0x008bc330u, "BitSet128()", impl_bs_ctor, NULL, 1);
}

/* 0x008bc3c0: BitSet128 int64 property getter (.l, .h) */
static int impl_prop_bs_i64(lua_State *L, const void *uv0) {
    if (!uv0) return 0;
    uint32_t self = 0u;
    if (!lb_get_self(L, 0x00c8299bu, 1, &self) || !self) return 0;
    const uint32_t off = *(const uint32_t *)uv0;
    if (self + off < self || !isaac_is_guest_range(self + off, 8u)) return 0;
    int64_t v;
    memcpy(&v, isaac_g(self + off), 8);
    lua_pushinteger(L, (lua_Integer)v);
    return 1;
}
static int lb_prop_bs_i64_native(lua_State *L) {
    return lb_thunk_run(L, 0x008bc3c0u, "BitSet128.i64", impl_prop_bs_i64, lb_uv0_ud(L), 1);
}

/* 0x008be780: EntityPlayer BitSet128 value property getter (.TearFlags) */
static int impl_prop_player_bs(lua_State *L, const void *uv0) {
    if (!uv0) return 0;
    uint32_t self = 0u;
    if (!lb_get_self(L, 0x00c829c8u, 1, &self) || !self) return 0;
    const uint32_t off = *(const uint32_t *)uv0;
    if (self + off < self || !isaac_is_guest_range(self + off, 16u)) return 0;
    uint64_t l, h;
    memcpy(&l, isaac_g(self + off), 8);
    memcpy(&h, isaac_g(self + off + 8u), 8);
    bs_push(L, l, h);
    return 1;
}
static int lb_prop_player_bs_native(lua_State *L) {
    return lb_thunk_run(L, 0x008be780u, "Player.BitSet128", impl_prop_player_bs, lb_uv0_ud(L), 1);
}

static int impl_prop_entity_bs_fn(lua_State *L, uint32_t class_key, const void *uv0) {
    if (!uv0) return 0;
    const uint32_t fn = *(const uint32_t *)uv0;
    uint32_t off = 0u;
    if (fn == 0x004177c0u) off = 0x428u;
    else if (fn == 0x005cd560u) off = 0x438u;
    else if (fn == 0x0085de90u) off = 0x410u;
    else return 0;
    uint32_t self = 0u;
    if (!lb_get_self(L, class_key, 1, &self) || !self) return 0;
    if (self + off < self || !isaac_is_guest_range(self + off, 16u)) return 0;
    uint64_t l, h;
    memcpy(&l, isaac_g(self + off), 8);
    memcpy(&h, isaac_g(self + off + 8u), 8);
    bs_push(L, l, h);
    return 1;
}
static int impl_prop_tear_bs(lua_State *L, const void *uv0)  { return impl_prop_entity_bs_fn(L, 0x00c829c5u, uv0); }
static int impl_prop_bomb_bs(lua_State *L, const void *uv0)  { return impl_prop_entity_bs_fn(L, 0x00c829dau, uv0); }
static int impl_prop_laser_bs(lua_State *L, const void *uv0) { return impl_prop_entity_bs_fn(L, 0x00c829ddu, uv0); }
static int impl_prop_knife_bs(lua_State *L, const void *uv0) { return impl_prop_entity_bs_fn(L, 0x00c829e0u, uv0); }
static int lb_prop_tear_bs_native(lua_State *L)  { return lb_thunk_run(L, 0x0089c890u, "Tear.TearFlags",  impl_prop_tear_bs,  lb_uv0_ud(L), 1); }
static int lb_prop_bomb_bs_native(lua_State *L)  { return lb_thunk_run(L, 0x0089aff0u, "Bomb.Flags",      impl_prop_bomb_bs,  lb_uv0_ud(L), 1); }
static int lb_prop_laser_bs_native(lua_State *L) { return lb_thunk_run(L, 0x0089abf0u, "Laser.TearFlags", impl_prop_laser_bs, lb_uv0_ud(L), 1); }
static int lb_prop_knife_bs_native(lua_State *L) { return lb_thunk_run(L, 0x0089a810u, "Knife.TearFlags", impl_prop_knife_bs, lb_uv0_ud(L), 1); }

/* Dispatch wrapper for main.lua overrides (upvalue 1 = original Lua closure). */
static int lb_main_fallback(lua_State *L, int nargs) {
    ++g_main_fallback;
    lua_pushvalue(L, lua_upvalueindex(1));
    lua_insert(L, 1);
    lua_callk(L, nargs, LUA_MULTRET, 0, NULL);
    return lua_gettop(L);
}
static int lb_main_run1(lua_State *L, const char *name, int (*impl)(lua_State *L)) {
    const int mode = lua_native_mode();
    const int nargs = lua_gettop(L);
    if (mode == 0) return lb_main_fallback(L, nargs);
    if (mode == 1) {
        if (impl(L)) { ++g_main_native; return 1; }
        lua_settop(L, nargs);
        return lb_main_fallback(L, nargs);
    }
    if (!impl(L)) { lua_settop(L, nargs); return lb_main_fallback(L, nargs); }
    const int nat = lua_gettop(L);
    lua_pushvalue(L, lua_upvalueindex(1));
    for (int i = 1; i <= nargs; ++i) lua_pushvalue(L, i);
    lua_callk(L, nargs, 1, 0, NULL);
    const int res = lua_gettop(L);
    const int ok = (res > nat && lb_same_deep(L, nat, res));
    ++g_main_checked;
    if (!ok && ++g_main_bad <= 20u)
        isaac_log("[isaac][lua] main.lua native MISMATCH #%u (%s): native %s, lua %s",
                  g_main_bad, name, luaL_typename(L, nat), res > nat ? luaL_typename(L, res) : "-");
    if (g_main_checked == 1000u || g_main_checked % 200000u == 0u)
        isaac_log("[isaac][lua] main.lua native verify: %u calls compared, %u mismatch(es)", g_main_checked, g_main_bad);
    lua_remove(L, nat);
    return 1;
}
static int lb_main_run0(lua_State *L, int (*impl)(lua_State *L)) {
    const int mode = lua_native_mode();
    const int nargs = lua_gettop(L);
    if (mode == 1) {
        if (impl(L)) { ++g_main_native; return 0; }
        lua_settop(L, nargs);
    }
    return lb_main_fallback(L, nargs);
}

/* BitSet128 main.lua metamethods + __call wrapper */
static int impl_bs_call_wrap(lua_State *L) {
    int ok2 = 1, ok3 = 1;
    lua_Integer l = 0, h = 0;
    if (!lua_isnoneornil(L, 2) && !(lua_isboolean(L, 2) && !lua_toboolean(L, 2)))
        l = lua_tointegerx(L, 2, &ok2);
    if (!lua_isnoneornil(L, 3) && !(lua_isboolean(L, 3) && !lua_toboolean(L, 3)))
        h = lua_tointegerx(L, 3, &ok3);
    if (!ok2 || !ok3) return 0;
    bs_push(L, (uint64_t)l, (uint64_t)h);
    return 1;
}
static int impl_bs_bnot(lua_State *L) {
    uint64_t al, ah;
    if (!bs_read_at(L, 1, 0, &al, &ah)) return 0;
    bs_push(L, ~al, ~ah);
    return 1;
}
static int impl_bs_bor(lua_State *L) {
    uint64_t al, ah, bl, bh;
    if (!bs_read_at(L, 1, 1, &al, &ah) || !bs_read_at(L, 2, 1, &bl, &bh)) return 0;
    bs_push(L, al | bl, ah | bh);
    return 1;
}
static int impl_bs_band(lua_State *L) {
    uint64_t al, ah, bl, bh;
    if (!bs_read_at(L, 1, 1, &al, &ah) || !bs_read_at(L, 2, 1, &bl, &bh)) return 0;
    bs_push(L, al & bl, ah & bh);
    return 1;
}
static int impl_bs_bxor(lua_State *L) {
    uint64_t al, ah, bl, bh;
    if (!bs_read_at(L, 1, 1, &al, &ah) || !bs_read_at(L, 2, 1, &bl, &bh)) return 0;
    bs_push(L, al ^ bl, ah ^ bh);
    return 1;
}
static int impl_bs_shl(lua_State *L) {
    uint64_t al, ah;
    int ok = 0;
    lua_Integer b = lua_tointegerx(L, 2, &ok);
    if (!ok || b < -128 || b > 128 || !bs_read_at(L, 1, 0, &al, &ah)) return 0;
    bs_push(L, lua_shl64(al, b), lua_shl64(ah, b) | lua_shr64(al, 64 - b));
    return 1;
}
static int impl_bs_shr(lua_State *L) {
    uint64_t al, ah;
    int ok = 0;
    lua_Integer b = lua_tointegerx(L, 2, &ok);
    if (!ok || b < -128 || b > 128 || !bs_read_at(L, 1, 0, &al, &ah)) return 0;
    bs_push(L, lua_shr64(al, b) | lua_shl64(ah, 64 - b), lua_shr64(ah, b));
    return 1;
}
static int impl_bs_eq(lua_State *L) {
    uint64_t al, ah, bl, bh;
    if (!bs_read_at(L, 1, 1, &al, &ah) || !bs_read_at(L, 2, 1, &bl, &bh)) return 0;
    lua_pushboolean(L, al == bl && ah == bh);
    return 1;
}
static int impl_bs_lt(lua_State *L) {
    uint64_t al, ah, bl, bh;
    if (!bs_read_at(L, 1, 1, &al, &ah) || !bs_read_at(L, 2, 1, &bl, &bh)) return 0;
    lua_pushboolean(L, (int64_t)ah < (int64_t)bh || (ah == bh && (int64_t)al < (int64_t)bl));
    return 1;
}
static int impl_bs_le(lua_State *L) {
    uint64_t al, ah, bl, bh;
    if (!bs_read_at(L, 1, 1, &al, &ah) || !bs_read_at(L, 2, 1, &bl, &bh)) return 0;
    lua_pushboolean(L, (int64_t)ah < (int64_t)bh || (ah == bh && (int64_t)al <= (int64_t)bl));
    return 1;
}
static int lb_bs_call_wrap_native(lua_State *L) { return lb_main_run1(L, "BitSet128.__call", impl_bs_call_wrap); }
static int lb_bs_bnot_native(lua_State *L)      { return lb_main_run1(L, "BitSet128.__bnot", impl_bs_bnot); }
static int lb_bs_bor_native(lua_State *L)       { return lb_main_run1(L, "BitSet128.__bor",  impl_bs_bor); }
static int lb_bs_band_native(lua_State *L)      { return lb_main_run1(L, "BitSet128.__band", impl_bs_band); }
static int lb_bs_bxor_native(lua_State *L)      { return lb_main_run1(L, "BitSet128.__bxor", impl_bs_bxor); }
static int lb_bs_shl_native(lua_State *L)       { return lb_main_run1(L, "BitSet128.__shl",  impl_bs_shl); }
static int lb_bs_shr_native(lua_State *L)       { return lb_main_run1(L, "BitSet128.__shr",  impl_bs_shr); }
static int lb_bs_eq_native(lua_State *L)        { return lb_main_run1(L, "BitSet128.__eq",   impl_bs_eq); }
static int lb_bs_lt_native(lua_State *L)        { return lb_main_run1(L, "BitSet128.__lt",   impl_bs_lt); }
static int lb_bs_le_native(lua_State *L)        { return lb_main_run1(L, "BitSet128.__le",   impl_bs_le); }

/* Vector.__mul (main.lua:242-248): Vector*Vector, Vector*number, number*Vector */
static int impl_vec_mul(lua_State *L) {
    uint32_t pa = 0u, pb = 0u;
    int a_vec = (lua_type(L, 1) == LUA_TUSERDATA) && lb_get_self_at(L, 1, 0x00c82980u, 0, &pa) && pa && isaac_is_guest_range(pa, 8u);
    int b_vec = (lua_type(L, 2) == LUA_TUSERDATA) && lb_get_self_at(L, 2, 0x00c82980u, 0, &pb) && pb && isaac_is_guest_range(pb, 8u);
    float rx, ry;
    if (a_vec) {
        float ax, ay;
        memcpy(&ax, isaac_g(pa), 4); memcpy(&ay, isaac_g(pa + 4u), 4);
        if (b_vec) {
            float bx, by;
            memcpy(&bx, isaac_g(pb), 4); memcpy(&by, isaac_g(pb + 4u), 4);
            rx = (float)((double)ax * (double)bx);
            ry = (float)((double)ay * (double)by);
        } else if (lua_type(L, 2) == LUA_TNUMBER) {
            double s = (double)lua_tonumber(L, 2);
            rx = (float)((double)ax * s);
            ry = (float)((double)ay * s);
        } else {
            return 0;
        }
    } else if (b_vec && lua_type(L, 1) == LUA_TNUMBER) {
        float bx, by;
        memcpy(&bx, isaac_g(pb), 4); memcpy(&by, isaac_g(pb + 4u), 4);
        double s = (double)lua_tonumber(L, 1);
        rx = (float)(s * (double)bx);
        ry = (float)(s * (double)by);
    } else {
        return 0;
    }
    uint32_t *u = lb_new_ud(L, 0x10u, 0x00c82980u, 0x00b73574u);
    u[1] = isaac_va(u) + 8u;
    memcpy(u + 2, &rx, 4);
    memcpy(u + 3, &ry, 4);
    return 1;
}
static int lb_vec_mul_native(lua_State *L) { return lb_main_run1(L, "Vector.__mul", impl_vec_mul); }

/* Zero-allocation Entity{Tear,Bomb,Laser,Knife}:{Has,Add,Clear}TearFlags */
static int impl_ent_has_tf(lua_State *L, uint32_t class_key, uint32_t off) {
    uint32_t self = 0u;
    uint64_t fl, fh, sl, sh;
    if (lua_type(L, 1) == LUA_TNIL || !lb_get_self_at(L, 1, class_key, 1, &self) || !self) return 0;
    if (self + off < self || !isaac_is_guest_range(self + off, 16u)) return 0;
    if (!bs_read_at(L, 2, 1, &fl, &fh)) return 0;
    memcpy(&sl, isaac_g(self + off), 8);
    memcpy(&sh, isaac_g(self + off + 8u), 8);
    lua_pushboolean(L, ((sl & fl) | (sh & fh)) != 0ull);
    return 1;
}
static int impl_ent_mod_tf(lua_State *L, uint32_t class_key, uint32_t off, uint32_t dirty_off, int is_clear) {
    uint32_t self = 0u;
    uint64_t fl, fh, sl, sh;
    if (lua_type(L, 1) == LUA_TNIL || !lb_get_self_at(L, 1, class_key, 0, &self) || !self) return 0;
    if (self + off < self || !isaac_is_guest_range(self + off, 16u)) return 0;
    if (dirty_off && (self + dirty_off < self || !isaac_is_guest_range(self + dirty_off, 1u))) return 0;
    if (!bs_read_at(L, 2, 1, &fl, &fh)) return 0;
    memcpy(&sl, isaac_g(self + off), 8);
    memcpy(&sh, isaac_g(self + off + 8u), 8);
    if (is_clear) { sl &= ~fl; sh &= ~fh; }
    else          { sl |=  fl; sh |=  fh; }
    memcpy(isaac_g(self + off), &sl, 8);
    memcpy(isaac_g(self + off + 8u), &sh, 8);
    if (dirty_off) *(uint8_t *)isaac_g(self + dirty_off) = 1u;
    return 1;
}
static int impl_tear_has_tf(lua_State *L)    { return impl_ent_has_tf(L, 0x00c829c5u, 0x428u); }
static int impl_bomb_has_tf(lua_State *L)    { return impl_ent_has_tf(L, 0x00c829dau, 0x438u); }
static int impl_bomb_add_tf(lua_State *L)    { return impl_ent_mod_tf(L, 0x00c829dau, 0x438u, 0x463u, 0); }
static int impl_bomb_clr_tf(lua_State *L)    { return impl_ent_mod_tf(L, 0x00c829dau, 0x438u, 0x463u, 1); }
static int impl_laser_has_tf(lua_State *L)   { return impl_ent_has_tf(L, 0x00c829ddu, 0x428u); }
static int impl_laser_add_tf(lua_State *L)   { return impl_ent_mod_tf(L, 0x00c829ddu, 0x428u, 0u, 0); }
static int impl_laser_clr_tf(lua_State *L)   { return impl_ent_mod_tf(L, 0x00c829ddu, 0x428u, 0u, 1); }
static int impl_knife_has_tf(lua_State *L)   { return impl_ent_has_tf(L, 0x00c829e0u, 0x410u); }
static int impl_knife_add_tf(lua_State *L)   { return impl_ent_mod_tf(L, 0x00c829e0u, 0x410u, 0u, 0); }
static int impl_knife_clr_tf(lua_State *L)   { return impl_ent_mod_tf(L, 0x00c829e0u, 0x410u, 0u, 1); }

static int lb_tear_has_tf_native(lua_State *L)  { return lb_main_run1(L, "EntityTear:HasTearFlags",  impl_tear_has_tf); }
static int lb_bomb_has_tf_native(lua_State *L)  { return lb_main_run1(L, "EntityBomb:HasTearFlags",  impl_bomb_has_tf); }
static int lb_bomb_add_tf_native(lua_State *L)  { return lb_main_run0(L, impl_bomb_add_tf); }
static int lb_bomb_clr_tf_native(lua_State *L)  { return lb_main_run0(L, impl_bomb_clr_tf); }
static int lb_laser_has_tf_native(lua_State *L) { return lb_main_run1(L, "EntityLaser:HasTearFlags", impl_laser_has_tf); }
static int lb_laser_add_tf_native(lua_State *L) { return lb_main_run0(L, impl_laser_add_tf); }
static int lb_laser_clr_tf_native(lua_State *L) { return lb_main_run0(L, impl_laser_clr_tf); }
static int lb_knife_has_tf_native(lua_State *L) { return lb_main_run1(L, "EntityKnife:HasTearFlags", impl_knife_has_tf); }
static int lb_knife_add_tf_native(lua_State *L) { return lb_main_run0(L, impl_knife_add_tf); }
static int lb_knife_clr_tf_native(lua_State *L) { return lb_main_run0(L, impl_knife_clr_tf); }

/* Native EndClass() __index (upvalue 1 = newMeta table, upvalue 2 = orig Lua closure). */
static int lb_endclass_index_native(lua_State *L) {
    const int mode = lua_native_mode();
    if (mode == 1) {
        lua_CFunction gfn = NULL;
        void *guv = NULL;
        int was_ec = 0;
        const int kind = isaac_lua_endclass_index_fast(L, &gfn, &guv, &was_ec);
        if (was_ec) { ++g_main_native; return 1; }
        ++g_ix_n[kind];
        if (kind == IX_GUEST) return g_lb_guest(L, ISAAC_LB_INDEX_VA, 0);
        if (kind == IX_GETTER) {
            if (gfn && lb_try_direct_getter(L, gfn, guv)) return 1;
            lua_pushvalue(L, 1);
            lua_callk(L, 1, 1, 0, NULL);
        }
        return 1;
    }
    if (mode == 0) {
        ++g_main_fallback;
        lua_pushvalue(L, lua_upvalueindex(2));
        lua_insert(L, 1);
        lua_callk(L, lua_gettop(L) - 1, 1, 0, NULL);
        return 1;
    }
    /* mode == 2: verify against original Lua EndClass closure */
    const int top0 = lua_gettop(L);
    if (isaac_lua_endclass_lookup(L)) {
        const int nat = lua_gettop(L);
        lua_pushvalue(L, lua_upvalueindex(2));
        for (int i = 1; i <= top0; ++i) lua_pushvalue(L, i);
        lua_callk(L, top0, 1, 0, NULL);
        const int res = lua_gettop(L);
        ++g_main_checked;
        if (!(res > nat && lb_same_deep(L, nat, res)) && ++g_main_bad <= 20u)
            isaac_log("[isaac][lua] EndClass.__index MISMATCH #%u", g_main_bad);
        lua_remove(L, nat);
        return 1;
    }
    return lb_index_native(L);
}

static void main_wrap_lua_field(lua_State *L, int tbl_idx, const char *field, lua_CFunction fn) {
    tbl_idx = lua_absindex(L, tbl_idx);
    lua_pushstring(L, field);
    lua_rawget(L, tbl_idx);
    if (lua_type(L, -1) == LUA_TFUNCTION && !lua_iscfunction(L, -1)) {
        lua_pushcclosure(L, fn, 1); /* upvalue 1 = original Lua closure */
        lua_pushstring(L, field);
        lua_insert(L, -2);
        lua_rawset(L, tbl_idx);
    } else {
        lua_pop(L, 1);
    }
}

static int main_try_upgrade_endclass(lua_State *L, int mt_idx, const char *cls_name) {
    mt_idx = lua_absindex(L, mt_idx);
    lua_pushliteral(L, "__index");
    lua_rawget(L, mt_idx);
    if (lua_type(L, -1) != LUA_TFUNCTION || lua_iscfunction(L, -1)) {
        lua_pop(L, 1);
        return 0;
    }
    const int fn_idx = lua_gettop(L);
    /* EndClass() creates a 2-upvalue closure: (newMeta table, oldIndex == lb_index_native) */
    const char *u1 = lua_getupvalue(L, fn_idx, 1);
    if (!u1 || lua_type(L, -1) != LUA_TTABLE) { lua_settop(L, fn_idx - 1); return 0; }
    const int nm_idx = lua_gettop(L);
    const char *u2 = lua_getupvalue(L, fn_idx, 2);
    if (!u2 || lua_tocfunction(L, -1) != lb_index_native) { lua_settop(L, fn_idx - 1); return 0; }
    lua_pop(L, 1); /* drop u2 */
    const char *u3 = lua_getupvalue(L, fn_idx, 3);
    if (u3) { lua_settop(L, fn_idx - 1); return 0; }
    /* Upgrade hot TearFlags methods inside newMeta before closing over it */
    if (cls_name) {
        if (strcmp(cls_name, "EntityTear") == 0) {
            main_wrap_lua_field(L, nm_idx, "HasTearFlags", lb_tear_has_tf_native);
        } else if (strcmp(cls_name, "EntityBomb") == 0) {
            main_wrap_lua_field(L, nm_idx, "HasTearFlags",   lb_bomb_has_tf_native);
            main_wrap_lua_field(L, nm_idx, "AddTearFlags",   lb_bomb_add_tf_native);
            main_wrap_lua_field(L, nm_idx, "ClearTearFlags", lb_bomb_clr_tf_native);
        } else if (strcmp(cls_name, "EntityLaser") == 0) {
            main_wrap_lua_field(L, nm_idx, "HasTearFlags",   lb_laser_has_tf_native);
            main_wrap_lua_field(L, nm_idx, "AddTearFlags",   lb_laser_add_tf_native);
            main_wrap_lua_field(L, nm_idx, "ClearTearFlags", lb_laser_clr_tf_native);
        } else if (strcmp(cls_name, "EntityKnife") == 0) {
            main_wrap_lua_field(L, nm_idx, "HasTearFlags",   lb_knife_has_tf_native);
            main_wrap_lua_field(L, nm_idx, "AddTearFlags",   lb_knife_add_tf_native);
            main_wrap_lua_field(L, nm_idx, "ClearTearFlags", lb_knife_clr_tf_native);
        }
    }
    lua_pushvalue(L, nm_idx);   /* upvalue 1 = newMeta */
    lua_pushvalue(L, fn_idx);   /* upvalue 2 = original Lua closure */
    lua_pushcclosure(L, lb_endclass_index_native, 2);
    lua_pushliteral(L, "__index");
    lua_insert(L, -2);
    lua_rawset(L, mt_idx);
    lua_settop(L, fn_idx - 1);
    return 1;
}

static void isaac_lua_install_main_natives(lua_State *L) {
    if (!L || lua_native_mode() == 0) return;
    static const uint8_t p_bs_ctor[] = { 0x68, 0x9b, 0x29, 0xc8, 0x00, 0x68, 0xd8, 0xb9, 0xf0, 0xff };
    static const uint8_t p_vec_ctor[] = { 0x68, 0x80, 0x29, 0xc8, 0x00 };
    if (!lb_pe_match(0x008bc330u, 0x38u, p_bs_ctor, sizeof p_bs_ctor) ||
        !lb_pe_match(0x008bb260u, 0x34u, p_vec_ctor, sizeof p_vec_ctor))
        return;
    const int top0 = lua_gettop(L);
    if (!lua_checkstack(L, 12)) return;
    lua_pushlightuserdata(L, &g_main_natives_key);
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (!lua_isnil(L, -1)) { lua_settop(L, top0); return; }
    lua_pop(L, 1);

    /* Wait until BitSet128 exists (i.e. main.lua / bindings have run) */
    lua_getglobal(L, "BitSet128");
    if (lua_isnil(L, -1) || !lua_getmetatable(L, -1)) { lua_settop(L, top0); return; }
    const int bs_mt = lua_gettop(L);
    lua_pushliteral(L, "__class");
    lua_rawget(L, bs_mt);
    if (lua_type(L, -1) != LUA_TTABLE) { lua_settop(L, top0); return; }
    const int bs_cls = lua_gettop(L);
    /* Verify main.lua has already installed its Lua __band before marking done */
    lua_pushliteral(L, "__band");
    lua_rawget(L, bs_cls);
    const int main_ran = (lua_type(L, -1) == LUA_TFUNCTION && !lua_iscfunction(L, -1));
    lua_pop(L, 1);
    if (!main_ran) { lua_settop(L, top0); return; }

    /* Mark installed for this lua_State */
    lua_pushlightuserdata(L, &g_main_natives_key);
    lua_pushboolean(L, 1);
    lua_rawset(L, LUA_REGISTRYINDEX);

    /* 1. BitSet128 metamethods & __call */
    main_wrap_lua_field(L, bs_mt,  "__call", lb_bs_call_wrap_native);
    main_wrap_lua_field(L, bs_cls, "__bnot", lb_bs_bnot_native);
    main_wrap_lua_field(L, bs_cls, "__bor",  lb_bs_bor_native);
    main_wrap_lua_field(L, bs_cls, "__band", lb_bs_band_native);
    main_wrap_lua_field(L, bs_cls, "__bxor", lb_bs_bxor_native);
    main_wrap_lua_field(L, bs_cls, "__shl",  lb_bs_shl_native);
    main_wrap_lua_field(L, bs_cls, "__shr",  lb_bs_shr_native);
    main_wrap_lua_field(L, bs_cls, "__eq",   lb_bs_eq_native);
    main_wrap_lua_field(L, bs_cls, "__lt",   lb_bs_lt_native);
    main_wrap_lua_field(L, bs_cls, "__le",   lb_bs_le_native);
    lua_settop(L, top0);

    /* 2. Vector.__mul */
    lua_getglobal(L, "Vector");
    if (!lua_isnil(L, -1) && lua_getmetatable(L, -1)) {
        lua_pushliteral(L, "__class");
        lua_rawget(L, -2);
        if (lua_type(L, -1) == LUA_TTABLE)
            main_wrap_lua_field(L, -1, "__mul", lb_vec_mul_native);
    }
    lua_settop(L, top0);

    /* 3. Upgrade all main.lua EndClass() __index closures + TearFlags methods */
    unsigned upgraded = 0u;
    lua_pushglobaltable(L);
    const int glob = lua_gettop(L);
    lua_pushnil(L);
    while (lua_next(L, glob)) {
        const char *gname = (lua_type(L, -2) == LUA_TSTRING) ? lua_tostring(L, -2) : NULL;
        if ((lua_type(L, -1) == LUA_TTABLE || lua_type(L, -1) == LUA_TUSERDATA) && lua_getmetatable(L, -1)) {
            const int omt = lua_gettop(L);
            lua_pushliteral(L, "__class");
            lua_rawget(L, omt);
            if (lua_type(L, -1) == LUA_TTABLE)
                upgraded += (unsigned)main_try_upgrade_endclass(L, -1, gname);
            lua_pop(L, 1);
            lua_pushliteral(L, "__const");
            lua_rawget(L, omt);
            if (lua_type(L, -1) == LUA_TTABLE)
                upgraded += (unsigned)main_try_upgrade_endclass(L, -1, gname);
            lua_pop(L, 2); /* __const + omt */
        }
        lua_pop(L, 1); /* value; keep key for lua_next */
    }
    lua_settop(L, top0);
    isaac_log("[isaac][lua] main.lua native accelerators installed (BitSet128, Vector.__mul, TearFlags, %u EndClass __index)", upgraded);
}

/* Classify pure non-allocating native property getters for host_lua_gcstate's
 * VM-level OP_GETTABLE fastpath (must never allocate/GC/longjmp). */
void isaac_lua_classify_getter(lua_CFunction gfn, const void *guv,
                               uint8_t *fast_prop_out, uint32_t *prop_off_out,
                               uint32_t *class_key_out) {
    uint8_t kind = LB_FASTPROP_NONE;
    uint32_t cls = 0, off = 0;
    if (guv) {
        const uint32_t value = *(const uint32_t *)guv;
        if (gfn == lb_prop_vec_f32_native) {
            kind = LB_FASTPROP_VEC_F32;
            cls = 0x00c82980u;
            off = value;
        } else if (gfn == lb_prop_c829e3_i32_native) {
            kind = LB_FASTPROP_I32;
            cls = 0x00c829e3u;
            off = value;
        } else if (gfn == lb_prop_bs_i64_native) {
            kind = LB_FASTPROP_BS_I64;
            cls = 0x00c8299bu;
            off = value;
        } else {
            if (gfn == lb_thunk_89c460_native) { kind = LB_FASTPROP_I32; cls = 0x00c829c8u; }
            else if (gfn == lb_thunk_89de30_native) { kind = LB_FASTPROP_U32; cls = 0x00c8297au; }
            else if (gfn == lb_thunk_89de90_native) { kind = LB_FASTPROP_I32; cls = 0x00c8297au; }
            else if (gfn == lb_thunk_89f590_native) { kind = LB_FASTPROP_VEC_F32; cls = 0x00c8298cu; }
            else if (gfn == lb_thunk_89bf10_native) { kind = LB_FASTPROP_U32; cls = 0x00c829c8u; }
            else if (gfn == lb_thunk_89dc90_native) { kind = LB_FASTPROP_BOOL_U8; cls = 0x00c8297au; }
            else if (gfn == lb_thunk_89c530_native) { kind = LB_FASTPROP_BOOL_U8; cls = 0x00c829c8u; }
            else if (gfn == lb_thunk_899710_native) { kind = LB_FASTPROP_I32; cls = 0x00c82a0au; }
            if (kind != LB_FASTPROP_NONE) {
                off = lb_decode_getter(value, cls, &kind);
                if (off == UINT32_MAX) {
                    kind = LB_FASTPROP_NONE;
                    cls = off = 0;
                }
            }
        }
    }
    *fast_prop_out = kind;
    *prop_off_out = off;
    *class_key_out = cls;
}

static int lb_try_direct_getter(lua_State *L, lua_CFunction gfn, const void *uv0) {
    if (gfn == lb_thunk_89c530_native)         return lb_const_getter(L, uv0, 0x00c829c8u, LB_FASTPROP_BOOL_U8, 0u);
    if (gfn == lb_thunk_89dc90_native)         return impl_thunk_89dc90(L, uv0);
    if (gfn == lb_thunk_899710_native)         return impl_thunk_899710(L, uv0);
    if (gfn == lb_prop_vec_f32_native)         return impl_prop_vec_f32(L, uv0);
    if (gfn == lb_prop_c829e3_i32_native)      return impl_prop_c829e3_i32(L, uv0);
    if (gfn == lb_prop_entity_color32_native)  return impl_prop_entity_color32(L, uv0);
    if (gfn == lb_prop_c82a04_ptr_a00_native)  return impl_prop_c82a04_ptr_a00(L, uv0);
    if (gfn == lb_prop_c82a01_stdstr_native)   return impl_prop_c82a01_stdstr(L, uv0);
    if (gfn == lb_prop_bs_i64_native)          return impl_prop_bs_i64(L, uv0);
    if (gfn == lb_prop_player_bs_native)       return impl_prop_player_bs(L, uv0);
    if (gfn == lb_prop_tear_bs_native)         return impl_prop_tear_bs(L, uv0);
    if (gfn == lb_prop_bomb_bs_native)         return impl_prop_bomb_bs(L, uv0);
    if (gfn == lb_prop_laser_bs_native)        return impl_prop_laser_bs(L, uv0);
    if (gfn == lb_prop_knife_bs_native)        return impl_prop_knife_bs(L, uv0);
    if (gfn == lb_thunk_89f590_native)         return impl_thunk_89f590(L, uv0);
    if (gfn == lb_thunk_89bf10_native)         return impl_thunk_89bf10(L, uv0);
    if (gfn == lb_thunk_89a5d0_native)         return impl_thunk_89a5d0(L, uv0);
    if (gfn == lb_thunk_89bac0_native)         return impl_thunk_89bac0(L, uv0);
    if (gfn == lb_thunk_89d760_native)         return impl_thunk_89d760(L, uv0);
    if (gfn == lb_thunk_89c460_native)         return impl_thunk_89c460(L, uv0);
    if (gfn == lb_thunk_89de30_native)         return impl_thunk_89de30(L, uv0);
    if (gfn == lb_thunk_89de90_native)         return impl_thunk_89de90(L, uv0);
    if (gfn == lb_thunk_8adb50_native)         return impl_thunk_8adb50(L, uv0);
    if (gfn == lb_thunk_8b8410_native)         return impl_thunk_8b8410(L, uv0);
    return 0;
}

void isaac_lua_thunk_native_counts(uint32_t out[4]) {
    out[0] = g_lbt_native; out[1] = g_lbt_guest; out[2] = g_lbt_checked; out[3] = g_lbt_bad;
}

static lua_CFunction native_thunk_for(uint32_t va) {
    static const uint8_t p_newix[]   = { 0x68, 0x38, 0xea, 0xb6, 0x00 };
    static const uint8_t p_statix0[] = { 0x55, 0x8b, 0xec, 0x53, 0x56, 0x8b, 0x75, 0x08, 0x57, 0x6a, 0x01, 0x56, 0xff, 0x15, 0xb8, 0x83, 0xb1, 0x00 };
    static const uint8_t p_statix1[] = { 0x68, 0x94, 0xe9, 0xb6, 0x00 };
    static const uint8_t p_ptrhash[] = { 0x8b, 0x0d, 0x90, 0x16, 0xc7, 0x00, 0x6a, 0x00, 0x8b, 0x49, 0x20, 0x33, 0x48, 0x04 };
    static const uint8_t p_fbt[]     = { 0xe8, 0x5a, 0xa5, 0xba, 0xff };
    static const uint8_t p_8978d0[]  = { 0x68, 0xd7, 0xb9, 0xf0, 0xff, 0x56, 0xff };
    static const uint8_t p_c829c8_1[]= { 0x6a, 0x01, 0x68, 0xc8, 0x29, 0xc8, 0x00 };
    static const uint8_t p_c829c8_0[]= { 0x6a, 0x00, 0x68, 0xc8, 0x29, 0xc8, 0x00 };
    static const uint8_t p_c8297a_1[]= { 0x6a, 0x01, 0x68, 0x7a, 0x29, 0xc8, 0x00 };
    static const uint8_t p_c82a07_1[]= { 0x6a, 0x01, 0x68, 0x07, 0x2a, 0xc8, 0x00 };
    static const uint8_t p_c82a13_0[]= { 0x6a, 0x00, 0x68, 0x13, 0x2a, 0xc8, 0x00 };
    static const uint8_t p_vecctor[] = { 0x68, 0x80, 0x29, 0xc8, 0x00 };
    static const uint8_t p_c82980_1[]= { 0x6a, 0x01, 0x68, 0x80, 0x29, 0xc8, 0x00 };
    static const uint8_t p_vecvt[]   = { 0xc7, 0x07, 0x74, 0x35, 0xb7, 0x00 };
    static const uint8_t p_8a9790[]  = { 0x6a, 0x00, 0x68, 0x8f, 0x29, 0xc8, 0x00, 0xba, 0x01, 0x00, 0x00, 0x00 };
    static const uint8_t p_8a9790b[] = { 0xe8, 0x54, 0x12, 0x01, 0x00 };
    static const uint8_t p_c829e3_1[]= { 0x6a, 0x01, 0x68, 0xe3, 0x29, 0xc8, 0x00 };
    static const uint8_t p_c82a1e_1[]= { 0x6a, 0x01, 0x68, 0x1e, 0x2a, 0xc8, 0x00 };
    static const uint8_t p_bsctor[]  = { 0x68, 0x9b, 0x29, 0xc8, 0x00, 0x68, 0xd8, 0xb9, 0xf0, 0xff };
    static const uint8_t p_c8299b_1[]= { 0x6a, 0x01, 0x68, 0x9b, 0x29, 0xc8, 0x00 };
    static const uint8_t p_c829c5_1[]= { 0x6a, 0x01, 0x68, 0xc5, 0x29, 0xc8, 0x00 };
    static const uint8_t p_c829da_1[]= { 0x6a, 0x01, 0x68, 0xda, 0x29, 0xc8, 0x00 };
    static const uint8_t p_c829dd_1[]= { 0x6a, 0x01, 0x68, 0xdd, 0x29, 0xc8, 0x00 };
    static const uint8_t p_c829e0_1[]= { 0x6a, 0x01, 0x68, 0xe0, 0x29, 0xc8, 0x00 };
    static const uint8_t p_colctor[] = { 0x68, 0x8c, 0x29, 0xc8, 0x00 };
    static const uint8_t p_colvt[]   = { 0xc7, 0x06, 0x34, 0x36, 0xb7, 0x00 };
    static const uint8_t p_8a95f0b[] = { 0xe8, 0x7b, 0x0f, 0x01, 0x00 };
    static const uint8_t p_c82989_1[]= { 0x6a, 0x01, 0x68, 0x89, 0x29, 0xc8, 0x00 };
    static const uint8_t p_c8298f_0[]= { 0x6a, 0x00, 0x68, 0x8f, 0x29, 0xc8, 0x00 };
    static const uint8_t p_89e6b0b[] = { 0xe8, 0xf7, 0xc1, 0x01, 0x00 };
    static const uint8_t p_898e70[]  = { 0x68, 0xd7, 0xb9, 0xf0, 0xff, 0x56, 0xff, 0x15, 0xb0, 0x83, 0xb1, 0x00 };
    static const uint8_t p_898e70b[] = { 0x68, 0x13, 0x2a, 0xc8, 0x00 };
    static const uint8_t p_ad660b[]  = { 0x99, 0x52, 0x50, 0x57, 0xff, 0x15, 0xf8, 0x83, 0xb1, 0x00 };
    static const uint8_t p_ada20b[]  = { 0xff, 0x15, 0xe8, 0x83, 0xb1, 0x00 };
    static const uint8_t p_c8298c_1[]= { 0x6a, 0x01, 0x68, 0x8c, 0x29, 0xc8, 0x00 };
    static const uint8_t p_89f590b[] = { 0xd9, 0x5d, 0xfc, 0xf3, 0x0f, 0x10, 0x4d, 0xfc, 0x8b, 0xce, 0xe8, 0x62, 0xca, 0xfb, 0xff };
    static const uint8_t p_89bf10b[] = { 0x8b, 0xd0, 0x8b, 0xce, 0xe8, 0x8d, 0x00, 0xfc, 0xff };
    static const uint8_t p_89a5d0b[] = { 0x8d, 0x47, 0x08, 0xc7, 0x07, 0x74, 0x35, 0xb7, 0x00 };
    static const uint8_t p_c829d1_1[]= { 0x6a, 0x01, 0x68, 0xd1, 0x29, 0xc8, 0x00 };
    static const uint8_t p_89bac0b[] = { 0x68, 0xc8, 0x29, 0xc8, 0x00, 0x68, 0xd8, 0xb9, 0xf0, 0xff, 0x56, 0xc7, 0x00, 0xc8, 0x53, 0xb7 };
    static const uint8_t p_89d760b[] = { 0x68, 0x7a, 0x29, 0xc8, 0x00, 0x68, 0xd8, 0xb9, 0xf0, 0xff, 0x56, 0xc7, 0x00, 0xc8, 0x53, 0xb7 };
    static const uint8_t p_c82a04_1[]= { 0x6a, 0x01, 0x68, 0x04, 0x2a, 0xc8, 0x00 };
    static const uint8_t p_8c2470b[] = { 0x68, 0x00, 0x2a, 0xc8, 0x00, 0x68, 0xd8, 0xb9, 0xf0, 0xff, 0x56, 0xc7, 0x00, 0xc8, 0x53, 0xb7 };
    static const uint8_t p_c82a01_1[]= { 0x6a, 0x01, 0x68, 0x01, 0x2a, 0xc8, 0x00 };
    static const uint8_t p_8c2220b[] = { 0x8b, 0x08, 0x03, 0xcf, 0x83, 0x79, 0x14, 0x10, 0x8b, 0x51, 0x10, 0x72, 0x02, 0x8b, 0x09 };
    static const uint8_t p_ud_call[] = { 0x8b, 0xcf, 0x8b, 0x00, 0xff, 0xd0, 0x8b, 0xf8 };
    static const uint8_t p_luaref[] = { 0x8d, 0x4d, 0xf8, 0x8b, 0x00, 0x51, 0x8b, 0xcf, 0xff, 0xd0 };
    static const uint8_t p_al_bool[] = { 0x8b, 0xcf, 0x8b, 0x10, 0xff, 0xd2, 0x33, 0xc9, 0x84, 0xc0, 0x0f, 0x95, 0xc1 };
    static const uint8_t p_check_i2[] = { 0x6a, 0x02, 0x57, 0x8b, 0xf0, 0xff, 0x15, 0xf4, 0x83, 0xb1, 0x00 };
    static const uint8_t p_call_i32[] = { 0x8b, 0x4c, 0x24, 0x0c, 0x50, 0xff, 0xd2, 0x99, 0x52, 0x50, 0x57 };
    static const uint8_t p_cast_types[] = { 0x6a, 0x00, 0x68, 0xdc, 0xd6, 0xc5, 0x00, 0x68, 0xdc, 0xd5, 0xc5, 0x00, 0x6a, 0x00, 0x50, 0xe8, 0x5c, 0x32, 0x25, 0x00 };
    static const uint8_t p_edx_i32[] = { 0x8b, 0xcf, 0x8b, 0x10, 0xff, 0xd2, 0x8b, 0xd0, 0x8b, 0xce, 0xe8, 0x6d, 0x28, 0xfc, 0xff };
    static const uint8_t p_players[] = { 0x8b, 0x81, 0xac, 0xba, 0x01, 0x00, 0x2b, 0x81, 0xa8, 0xba, 0x01, 0x00 };
    static const uint8_t p_getplayer[] = { 0x50, 0xe8, 0x62, 0x88, 0xba, 0xff, 0x8b, 0xf0 };
    static const uint8_t p_c8297a_0[] = { 0x6a, 0x00, 0x68, 0x7a, 0x29, 0xc8, 0x00 };
    static const uint8_t p_c82a0a_0[] = { 0x6a, 0x00, 0x68, 0x0a, 0x2a, 0xc8, 0x00 };
    static const uint8_t p_c82a0a_1[] = { 0x6a, 0x01, 0x68, 0x0a, 0x2a, 0xc8, 0x00 };
    static const uint8_t p_c829d7_0[] = { 0x6a, 0x00, 0x68, 0xd7, 0x29, 0xc8, 0x00 };
    static const uint8_t p_ret_c8298f[] = { 0x68, 0x8f, 0x29, 0xc8, 0x00 };
    static const uint8_t p_ret_c82a0a[] = { 0x68, 0x0a, 0x2a, 0xc8, 0x00 };
    static const uint8_t p_ret_c82a03[] = { 0x68, 0x03, 0x2a, 0xc8, 0x00 };
    static const uint8_t p_ret_c829b9[] = { 0x68, 0xb9, 0x29, 0xc8, 0x00 };
    static const uint8_t p_ret_c8297f[] = { 0x68, 0x7f, 0x29, 0xc8, 0x00 };
    static const uint8_t p_ret_c829c8[] = { 0x68, 0xc8, 0x29, 0xc8, 0x00 };
    static const uint8_t p_ret_c8297a[] = { 0x68, 0x7a, 0x29, 0xc8, 0x00 };
    static const uint8_t p_ret_c82978[] = { 0x68, 0x78, 0x29, 0xc8, 0x00 };
    static const uint8_t p_ret_c82a0d[] = { 0x68, 0x0d, 0x2a, 0xc8, 0x00 };
    switch (va) {
    case 0x008ac850u: return (lb_pe_match(va, 0x1cu, p_c8297a_0, sizeof p_c8297a_0) &&
                              lb_pe_match(va, 0x44u, p_ud_call, sizeof p_ud_call) &&
                              lb_pe_match(va, 0x59u, p_ret_c8298f, sizeof p_ret_c8298f)) ? lb_thunk_8ac850_native : NULL;
    case 0x008b8370u: return (lb_pe_match(va, 0x1cu, p_c82a13_0, sizeof p_c82a13_0) &&
                              lb_pe_match(va, 0x44u, p_ud_call, sizeof p_ud_call) &&
                              lb_pe_match(va, 0x59u, p_ret_c82a0a, sizeof p_ret_c82a0a)) ? lb_thunk_8b8370_native : NULL;
    case 0x008b5aa0u: return (lb_pe_match(va, 0x1cu, p_c82a0a_0, sizeof p_c82a0a_0) &&
                              lb_pe_match(va, 0x44u, p_ud_call, sizeof p_ud_call) &&
                              lb_pe_match(va, 0x59u, p_ret_c82a03, sizeof p_ret_c82a03)) ? lb_thunk_8b5aa0_native : NULL;
    case 0x008ae040u: return (lb_pe_match(va, 0x1cu, p_c829c8_0, sizeof p_c829c8_0) &&
                              lb_pe_match(va, 0x44u, p_ud_call, sizeof p_ud_call) &&
                              lb_pe_match(va, 0x59u, p_ret_c829b9, sizeof p_ret_c829b9)) ? lb_thunk_8ae040_native : NULL;
    case 0x0089c650u: return (lb_pe_match(va, 0x1cu, p_c829c8_1, sizeof p_c829c8_1) &&
                              lb_pe_match(va, 0x44u, p_ud_call, sizeof p_ud_call) &&
                              lb_pe_match(va, 0x59u, p_ret_c8297f, sizeof p_ret_c8297f)) ? lb_thunk_89c650_native : NULL;
    case 0x008afd70u: return (lb_pe_match(va, 0x1cu, p_c829c8_0, sizeof p_c829c8_0) &&
                              lb_pe_match(va, 0x44u, p_ud_call, sizeof p_ud_call) &&
                              lb_pe_match(va, 0x59u, p_ret_c829c8, sizeof p_ret_c829c8)) ? lb_thunk_8afd70_native : NULL;
    case 0x008b0f80u: return (lb_pe_match(va, 0x1cu, p_c829d7_0, sizeof p_c829d7_0) &&
                              lb_pe_match(va, 0x44u, p_ud_call, sizeof p_ud_call) &&
                              lb_pe_match(va, 0x59u, p_ret_c8297a, sizeof p_ret_c8297a)) ? lb_thunk_8b0f80_native : NULL;
    case 0x008b47c0u: return (lb_pe_match(va, 0x1cu, p_c82a07_1, sizeof p_c82a07_1) &&
                              lb_pe_match(va, 0x44u, p_ud_call, sizeof p_ud_call) &&
                              lb_pe_match(va, 0x59u, p_ret_c8297f, sizeof p_ret_c8297f)) ? lb_thunk_8b47c0_native : NULL;
    case 0x008b88e0u: return (lb_pe_match(va, 0x1cu, p_c82a13_0, sizeof p_c82a13_0) &&
                              lb_pe_match(va, 0x44u, p_ud_call, sizeof p_ud_call) &&
                              lb_pe_match(va, 0x59u, p_ret_c82978, sizeof p_ret_c82978)) ? lb_thunk_8b88e0_native : NULL;
    case 0x008b8980u: return (lb_pe_match(va, 0x1cu, p_c82a13_0, sizeof p_c82a13_0) &&
                              lb_pe_match(va, 0x44u, p_ud_call, sizeof p_ud_call) &&
                              lb_pe_match(va, 0x59u, p_ret_c82a0d, sizeof p_ret_c82a0d)) ? lb_thunk_8b8980_native : NULL;
    case 0x0086ef50u: return (lb_pe_match(va, 0x60u, p_players, sizeof p_players) &&
                              lb_pe_match(va, 0xb8u, p_getplayer, sizeof p_getplayer)) ? lb_thunk_86ef50_native : NULL;
    case 0x0089dc90u: return (lb_pe_match(va, 0x1cu, p_c8297a_1, sizeof p_c8297a_1) &&
                              lb_pe_match(va, 0x44u, p_al_bool, sizeof p_al_bool)) ? lb_thunk_89dc90_native : NULL;
    case 0x0089c530u: return (lb_pe_match(va, 0x1cu, p_c829c8_1, sizeof p_c829c8_1) &&
                              lb_pe_match(va, 0x44u, p_al_bool, sizeof p_al_bool)) ? lb_thunk_89c530_native : NULL;
    case 0x008b3440u: return (lb_pe_match(va, 0x24u, p_c82a07_1, sizeof p_c82a07_1) &&
                              lb_pe_match(va, 0x4du, p_check_i2, sizeof p_check_i2) &&
                              lb_pe_match(va, 0x5du, p_call_i32, sizeof p_call_i32)) ? lb_thunk_8b3440_native : NULL;
    case 0x0089d610u: return (lb_pe_match(va, 0x18u, p_c8297a_0, sizeof p_c8297a_0) &&
                              lb_pe_match(va, 0x31u, p_cast_types, sizeof p_cast_types) &&
                              lb_pe_match(va, 0x57u, p_89bac0b, sizeof p_89bac0b)) ? lb_thunk_89d610_native : NULL;
    case 0x00899710u: return (lb_pe_match(va, 0x1cu, p_c82a0a_1, sizeof p_c82a0a_1) &&
                              lb_pe_match(va, 0x44u, p_edx_i32, sizeof p_edx_i32)) ? lb_thunk_899710_native : NULL;
    case 0x008ab750u: return (lb_pe_match(va, 0x1fu, p_c8297a_0, sizeof p_c8297a_0) &&
                              lb_pe_match(va, 0x47u, p_luaref, sizeof p_luaref)) ? lb_thunk_8ab750_native : NULL;
    case 0x0085c810u: return (lb_pe_match(va, 0x00u, p_statix0, sizeof p_statix0) &&
                              lb_pe_match(va, 0x4eu, p_statix1, sizeof p_statix1)) ? lb_index_static_native : NULL;
    case 0x0085cf30u: return lb_pe_match(va, 0x29u, p_newix, sizeof p_newix)     ? lb_newindex_native           : NULL;
    case 0x008603d0u: return lb_pe_match(va, 0x41u, p_ptrhash, sizeof p_ptrhash) ? lb_getptrhash_native         : NULL;
    case 0x008707b0u: return lb_pe_match(va, 0x251u, p_fbt, sizeof p_fbt)        ? lb_findbytype_native         : NULL;
    case 0x008978d0u: return lb_pe_match(va, 0x09u, p_8978d0, sizeof p_8978d0)   ? lb_thunk_8978d0_native       : NULL;
    case 0x00898e70u: return (lb_pe_match(va, 0x08u, p_898e70, sizeof p_898e70) &&
                              lb_pe_match(va, 0x2au, p_898e70b, sizeof p_898e70b)) ? lb_thunk_898e70_native     : NULL;
    case 0x0089a5d0u: return (lb_pe_match(va, 0x1fu, p_c82a1e_1, sizeof p_c82a1e_1) &&
                              lb_pe_match(va, 0x67u, p_89a5d0b, sizeof p_89a5d0b)) ? lb_thunk_89a5d0_native     : NULL;
    case 0x0089a810u: return lb_pe_match(va, 0x1fu, p_c829e0_1, sizeof p_c829e0_1) ? lb_prop_knife_bs_native    : NULL;
    case 0x0089abf0u: return lb_pe_match(va, 0x1fu, p_c829dd_1, sizeof p_c829dd_1) ? lb_prop_laser_bs_native    : NULL;
    case 0x0089aff0u: return lb_pe_match(va, 0x1fu, p_c829da_1, sizeof p_c829da_1) ? lb_prop_bomb_bs_native     : NULL;
    case 0x0089bac0u: return (lb_pe_match(va, 0x1cu, p_c829d1_1, sizeof p_c829d1_1) &&
                              lb_pe_match(va, 0x59u, p_89bac0b, sizeof p_89bac0b)) ? lb_thunk_89bac0_native     : NULL;
    case 0x0089bf10u: return (lb_pe_match(va, 0x1cu, p_c829c8_1, sizeof p_c829c8_1) &&
                              lb_pe_match(va, 0x4au, p_89bf10b, sizeof p_89bf10b)) ? lb_thunk_89bf10_native     : NULL;
    case 0x0089c460u: return lb_pe_match(va, 0x1cu, p_c829c8_1, sizeof p_c829c8_1) ? lb_thunk_89c460_native     : NULL;
    case 0x0089c890u: return lb_pe_match(va, 0x1fu, p_c829c5_1, sizeof p_c829c5_1) ? lb_prop_tear_bs_native     : NULL;
    case 0x0089d760u: return (lb_pe_match(va, 0x1cu, p_c8297a_1, sizeof p_c8297a_1) &&
                              lb_pe_match(va, 0x59u, p_89d760b, sizeof p_89d760b)) ? lb_thunk_89d760_native     : NULL;
    case 0x0089de30u: return lb_pe_match(va, 0x1cu, p_c8297a_1, sizeof p_c8297a_1) ? lb_thunk_89de30_native     : NULL;
    case 0x0089de90u: return lb_pe_match(va, 0x1cu, p_c8297a_1, sizeof p_c8297a_1) ? lb_thunk_89de90_native     : NULL;
    case 0x0089e6b0u: return (lb_pe_match(va, 0x23u, p_c8298f_0, sizeof p_c8298f_0) &&
                              lb_pe_match(va, 0x54u, p_89e6b0b, sizeof p_89e6b0b)) ? lb_thunk_89e6b0_native     : NULL;
    case 0x0089f590u: return (lb_pe_match(va, 0x1du, p_c8298c_1, sizeof p_c8298c_1) &&
                              lb_pe_match(va, 0x4fu, p_89f590b, sizeof p_89f590b)) ? lb_thunk_89f590_native     : NULL;
    case 0x008a8740u: return (lb_pe_match(va, 0x20u, p_c82980_1, sizeof p_c82980_1) &&
                              lb_pe_match(va, 0x9bu, p_vecvt, sizeof p_vecvt))   ? lb_thunk_8a8740_native       : NULL;
    case 0x008a8ec0u: return lb_pe_match(va, 0x23u, p_c82989_1, sizeof p_c82989_1) ? lb_thunk_8a8ec0_native     : NULL;
    case 0x008a95f0u: return (lb_pe_match(va, 0x42u, p_8a9790, sizeof p_8a9790) &&
                              lb_pe_match(va, 0x70u, p_8a95f0b, sizeof p_8a95f0b)) ? lb_thunk_8a95f0_native     : NULL;
    case 0x008a9790u: return (lb_pe_match(va, 0x33u, p_8a9790, sizeof p_8a9790) &&
                              lb_pe_match(va, 0x67u, p_8a9790b, sizeof p_8a9790b)) ? lb_thunk_8a9790_native     : NULL;
    case 0x008ad660u: return (lb_pe_match(va, 0x24u, p_c829c8_1, sizeof p_c829c8_1) &&
                              lb_pe_match(va, 0x64u, p_ad660b, sizeof p_ad660b)) ? lb_thunk_8ad660_native       : NULL;
    case 0x008ad980u: return lb_pe_match(va, 0x24u, p_c829c8_1, sizeof p_c829c8_1) ? lb_thunk_8ad980_native     : NULL;
    case 0x008ada20u: return (lb_pe_match(va, 0x24u, p_c829c8_1, sizeof p_c829c8_1) &&
                              lb_pe_match(va, 0x52u, p_ada20b, sizeof p_ada20b)) ? lb_thunk_8ada20_native       : NULL;
    case 0x008adb50u: return lb_pe_match(va, 0x1fu, p_c829c8_0, sizeof p_c829c8_0) ? lb_thunk_8adb50_native     : NULL;
    case 0x008afcf0u: return lb_pe_match(va, 0x1eu, p_c829c8_1, sizeof p_c829c8_1) ? lb_thunk_8afcf0_native     : NULL;
    case 0x008b40a0u: return lb_pe_match(va, 0x24u, p_c82a07_1, sizeof p_c82a07_1) ? lb_thunk_8b40a0_native     : NULL;
    case 0x008b8410u: return lb_pe_match(va, 0x1cu, p_c82a13_0, sizeof p_c82a13_0) ? lb_thunk_8b8410_native     : NULL;
    case 0x008bb260u: return lb_pe_match(va, 0x34u, p_vecctor, sizeof p_vecctor)   ? lb_vec_ctor_native         : NULL;
    case 0x008bb2e0u: return lb_pe_match(va, 0x1cu, p_c82980_1, sizeof p_c82980_1) ? lb_prop_vec_f32_native     : NULL;
    case 0x008bb5c0u: return (lb_pe_match(va, 0xb0u, p_colctor, sizeof p_colctor) &&
                              lb_pe_match(va, 0xb8u, p_colvt, sizeof p_colvt))   ? lb_color_ctor_native         : NULL;
    case 0x008bc330u: return lb_pe_match(va, 0x38u, p_bsctor, sizeof p_bsctor)     ? lb_bs_ctor_native          : NULL;
    case 0x008bc3c0u: return lb_pe_match(va, 0x1cu, p_c8299b_1, sizeof p_c8299b_1) ? lb_prop_bs_i64_native      : NULL;
    case 0x008be780u: return lb_pe_match(va, 0x1du, p_c829c8_1, sizeof p_c829c8_1) ? lb_prop_player_bs_native   : NULL;
    case 0x008c05c0u: return lb_pe_match(va, 0x1cu, p_c829e3_1, sizeof p_c829e3_1) ? lb_prop_c829e3_i32_native  : NULL;
    case 0x008c07b0u: return lb_pe_match(va, 0x1du, p_c82a1e_1, sizeof p_c82a1e_1) ? lb_prop_entity_color32_native : NULL;
    case 0x008c2220u: return (lb_pe_match(va, 0x1cu, p_c82a01_1, sizeof p_c82a01_1) &&
                              lb_pe_match(va, 0x44u, p_8c2220b, sizeof p_8c2220b)) ? lb_prop_c82a01_stdstr_native : NULL;
    case 0x008c2470u: return (lb_pe_match(va, 0x1cu, p_c82a04_1, sizeof p_c82a04_1) &&
                              lb_pe_match(va, 0x56u, p_8c2470b, sizeof p_8c2470b)) ? lb_prop_c82a04_ptr_a00_native : NULL;
    default: return NULL;
    }
}

/* Distinct guest functions are deduplicated, so a game registering the same
 * method repeatedly does not exhaust the pool. Round 111: luabridge's
 * __index is the native function above (one host address, as the
 * trampoline was; its upvalues, if any, are the closure's as before). */
static lua_CFunction trampoline_for(uint32_t guest_va) {
    if (!guest_va) return NULL;
    if (guest_va == ISAAC_LB_INDEX_VA) return lb_index_native;
    lua_CFunction nat = native_thunk_for(guest_va);
    if (nat) return nat;
    for (unsigned i = 0; i < g_tramp_n; ++i)
        if (g_tramp_va[i] == guest_va) return g_tramp[i];
    if (g_tramp_n >= LUA_TRAMPOLINES) {
        isaac_log("[isaac][lua] trampoline pool exhausted at %d distinct guest "
                  "C functions; 0x%08x cannot be registered.",
                  LUA_TRAMPOLINES, guest_va);
        isaac_shutdown("Lua trampoline pool exhausted");
        return NULL;
    }
    g_tramp_va[g_tramp_n] = guest_va;
    g_tramp_gckey[g_tramp_n] = isaac_lua_gc_template_key(guest_va);
    g_tramp_fn[g_tramp_n] = NULL;
    return g_tramp[g_tramp_n++];
}

unsigned isaac_lua_trampolines_used(void) { return g_tramp_n; }

/* ---- the 59 bindings ---------------------------------------------------- */

/* Round 100: each shim that can allocate (trigger GC/finalizers), raise a Lua
 * error, or invoke metamethods/Lua code records its guest ESP for trampolines.
 * Pure read-only / stack-only leaf shims (verified against Lua 5.3.3 lapi.c:
 * zero allocations, zero luaC_checkGC, zero metamethods, zero longjmp) use
 * LEAF_LUA_SHIM to skip the volatile anchor and nest record push/pop. */
#define LUA_SHIM(name) \
    static void lua_shim_##name(CpuState *restrict cpu); \
    void imp_lua5_3_3r__##name(CpuState *restrict cpu) { \
        volatile char anchor_ = 0; \
        lua_shim_enter((uintptr_t)&anchor_, cpu->ESP); \
        lua_shim_##name(cpu); \
        lua_nest_prune((uintptr_t)&anchor_); \
    } \
    static void lua_shim_##name(CpuState *restrict cpu)

#define LEAF_LUA_SHIM(name) \
    void imp_lua5_3_3r__##name(CpuState *restrict cpu)

/* state */
LUA_SHIM(luaL_newstate) {
    /* luaL_newstate uses the default allocator; we must not. lua_newstate with
     * our guest-arena allocator is the equivalent that keeps Lua's objects
     * guest-addressable. */
    lua_State *L = lua_newstate(isaac_lua_alloc, NULL);
    ret_ptr(cpu, L);
}
LUA_SHIM(lua_newstate) {
    /* The game installs its own cdecl 4-arg lua_Alloc. Honouring it would call
     * back into guest code for every allocation; ours already allocates from
     * the guest arena, which is what that allocator exists to guarantee. */
    uint32_t guest_alloc = isaac_arg(cpu, 0);
    if (guest_alloc)
        isaac_log("[isaac][lua] lua_newstate: the guest's lua_Alloc 0x%08x is "
                  "replaced by the host guest-arena allocator, which already "
                  "satisfies the same requirement (allocations must be "
                  "guest-addressable).", guest_alloc);
    ret_ptr(cpu, lua_newstate(isaac_lua_alloc, NULL));
}
/* round 102: the layer's hooks hold references into a state that is going away */
void isaac_rgon_on_close(lua_State *L);
void isaac_rgon_before_chunk(lua_State *L, const char *chunkname);
static void isaac_lua_gc_reset_on_close(void);
LUA_SHIM(lua_close)      {
    lua_State *L = L_ARG(0);
    if (g_main_lua_pending == L) g_main_lua_pending = NULL;
    g_lb_verify_depth = 0u;
    isaac_rgon_on_close(L);
    isaac_lua_keys_reset();
    isaac_lua_clear_decodes();
    isaac_lua_gc_reset_on_close();
    lua_close(L);
    isaac_lua_slab_flush();
    cpu->EAX = 0;
}
LUA_SHIM(luaL_openlibs)  { luaL_openlibs(L_ARG(0)); cpu->EAX = 0; }
LUA_SHIM(lua_atpanic)    {
    ret_ptr(cpu, (const void *)(uintptr_t)0);
    (void)trampoline_for(isaac_arg(cpu, 1));   /* recorded, not installed */
}

/* stack (pure leaf operations in lapi.c: no GC, no metamethods, no longjmp) */
LEAF_LUA_SHIM(lua_absindex)   { cpu->EAX = (uint32_t)lua_absindex(L_ARG(0), I_ARG(1)); }
LEAF_LUA_SHIM(lua_gettop)     { cpu->EAX = (uint32_t)lua_gettop(L_ARG(0)); }
LEAF_LUA_SHIM(lua_settop)     { lua_settop(L_ARG(0), I_ARG(1)); cpu->EAX = 0; }
LEAF_LUA_SHIM(lua_rotate)     { lua_rotate(L_ARG(0), I_ARG(1), I_ARG(2)); cpu->EAX = 0; }
LEAF_LUA_SHIM(lua_copy)       { lua_copy(L_ARG(0), I_ARG(1), I_ARG(2)); cpu->EAX = 0; }
LEAF_LUA_SHIM(lua_pushvalue)  { lua_pushvalue(L_ARG(0), I_ARG(1)); cpu->EAX = 0; }

/* push (scalar pushes are pure leaf; string/closure/fstring can allocate/GC) */
LEAF_LUA_SHIM(lua_pushnil)     { lua_pushnil(L_ARG(0)); cpu->EAX = 0; }
LEAF_LUA_SHIM(lua_pushboolean) { lua_pushboolean(L_ARG(0), I_ARG(1)); cpu->EAX = 0; }
LEAF_LUA_SHIM(lua_pushnumber)  { lua_pushnumber(L_ARG(0), num_arg(cpu, 1)); cpu->EAX = 0; }
LEAF_LUA_SHIM(lua_pushinteger) { lua_pushinteger(L_ARG(0), i64_arg(cpu, 1)); cpu->EAX = 0; }
LUA_SHIM(lua_pushstring)  { ret_ptr(cpu, lua_pushstring(L_ARG(0), S_ARG(1))); }
LUA_SHIM(lua_pushlstring) {
    ret_ptr(cpu, lua_pushlstring(L_ARG(0), S_ARG(1), (size_t)isaac_arg(cpu, 2)));
}
LUA_SHIM(lua_pushcclosure) {
    lua_CFunction f = trampoline_for(isaac_arg(cpu, 1));
    lua_pushcclosure(L_ARG(0), f, I_ARG(2));
    cpu->EAX = 0;
}
/* lua_pushfstring and luaL_error take their arguments off the guest stack:
 * cdecl varargs, where an int, a char and a pointer take one 4-byte slot and
 * a lua_Integer (%I) and a lua_Number (%f) take two. The conversions are
 * exactly lua_pushvfstring's (lobject.c, Lua 5.3.3): %% %s %c %d %I %f %p %U.
 * The message is built here and pushed as one string, so no guest-shaped
 * va_list ever reaches the host's own formatting.
 *
 * These used to pass the format through unformatted. The game's `require`
 * raises "module '%s' not found:%s" through luaL_error, so a failed require
 * answered with that literal text -- and mods that find their own folder from
 * that message (External Item Descriptions, and every mod copying its trick)
 * failed to load. */
static int utf8_esc(char *out, unsigned long x) {
    if (x < 0x80) { out[0] = (char)x; return 1; }
    if (x < 0x800) { out[0] = (char)(0xC0 | (x >> 6)); out[1] = (char)(0x80 | (x & 0x3F)); return 2; }
    if (x < 0x10000) { out[0] = (char)(0xE0 | (x >> 12)); out[1] = (char)(0x80 | ((x >> 6) & 0x3F));
                       out[2] = (char)(0x80 | (x & 0x3F)); return 3; }
    out[0] = (char)(0xF0 | ((x >> 18) & 0x07)); out[1] = (char)(0x80 | ((x >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((x >> 6) & 0x3F)); out[3] = (char)(0x80 | (x & 0x3F));
    return 4;
}
static const char *push_guest_fstring(lua_State *L, const CpuState *cpu, const char *fmt, unsigned slot) {
    luaL_Buffer b;
    char buf[64];
    luaL_buffinit(L, &b);
    for (const char *p = fmt; *p; ++p) {
        if (*p != '%' || !p[1]) { luaL_addchar(&b, *p); continue; }
        switch (*++p) {
        case 's': {
            uint32_t va = isaac_arg(cpu, slot++);
            const char *s = va && isaac_is_guest_va(va) ? (const char *)isaac_g(va) : NULL;
            luaL_addstring(&b, s ? s : "(null)");
            break;
        }
        case 'c': luaL_addchar(&b, (char)isaac_arg(cpu, slot++)); break;
        case 'd': snprintf(buf, sizeof buf, "%d", (int)isaac_arg(cpu, slot++)); luaL_addstring(&b, buf); break;
        case 'I': snprintf(buf, sizeof buf, LUA_INTEGER_FMT, (LUAI_UACINT)i64_arg(cpu, slot)); slot += 2;
                  luaL_addstring(&b, buf); break;
        case 'f': snprintf(buf, sizeof buf, LUA_NUMBER_FMT, (LUAI_UACNUMBER)num_arg(cpu, slot)); slot += 2;
                  if (buf[strspn(buf, "-0123456789")] == '\0') strcat(buf, ".0");   /* looks like an int */
                  luaL_addstring(&b, buf); break;
        case 'p': snprintf(buf, sizeof buf, "0x%08x", isaac_arg(cpu, slot++)); luaL_addstring(&b, buf); break;
        case 'U': { int n = utf8_esc(buf, (unsigned long)isaac_arg(cpu, slot++)); luaL_addlstring(&b, buf, (size_t)n); break; }
        case '%': luaL_addchar(&b, '%'); break;
        default:  luaL_addchar(&b, '%'); luaL_addchar(&b, *p); break;
        }
    }
    luaL_pushresult(&b);
    return lua_tostring(L, -1);
}

LUA_SHIM(lua_pushfstring) {
    const char *fmt = S_ARG(1);
    ret_ptr(cpu, push_guest_fstring(L_ARG(0), cpu, fmt ? fmt : "", 2));
}

/* get / to (pure leaf except lua_compare [metamethod] and lua_tolstring [num->str GC]) */
LEAF_LUA_SHIM(lua_type)        { cpu->EAX = (uint32_t)lua_type(L_ARG(0), I_ARG(1)); }
LEAF_LUA_SHIM(lua_typename)    { ret_ptr(cpu, lua_typename(L_ARG(0), I_ARG(1))); }
LEAF_LUA_SHIM(lua_toboolean)   { cpu->EAX = (uint32_t)lua_toboolean(L_ARG(0), I_ARG(1)); }
LEAF_LUA_SHIM(lua_touserdata)  { ret_ptr(cpu, lua_touserdata(L_ARG(0), I_ARG(1))); }
LEAF_LUA_SHIM(lua_isstring)    { cpu->EAX = (uint32_t)lua_isstring(L_ARG(0), I_ARG(1)); }
LEAF_LUA_SHIM(lua_isuserdata)  { cpu->EAX = (uint32_t)lua_isuserdata(L_ARG(0), I_ARG(1)); }
LEAF_LUA_SHIM(lua_iscfunction) { cpu->EAX = (uint32_t)lua_iscfunction(L_ARG(0), I_ARG(1)); }
LEAF_LUA_SHIM(lua_rawequal)    { cpu->EAX = (uint32_t)lua_rawequal(L_ARG(0), I_ARG(1), I_ARG(2)); }
LUA_SHIM(lua_compare)     { cpu->EAX = (uint32_t)lua_compare(L_ARG(0), I_ARG(1), I_ARG(2), I_ARG(3)); }
LUA_SHIM(lua_tolstring)   {
    uint32_t lenp = isaac_arg(cpu, 2);
    size_t n = 0;
    const char *s = lua_tolstring(L_ARG(0), I_ARG(1), &n);
    if (lenp && isaac_is_guest_va(lenp)) isaac_w32(lenp, (uint32_t)n);
    ret_ptr(cpu, s);
}

/* tables */
LUA_SHIM(lua_createtable) { lua_createtable(L_ARG(0), I_ARG(1), I_ARG(2)); cpu->EAX = 0; }
LUA_SHIM(lua_gettable)    { cpu->EAX = (uint32_t)lua_gettable(L_ARG(0), I_ARG(1)); }
LUA_SHIM(lua_getfield)    { cpu->EAX = (uint32_t)lua_getfield(L_ARG(0), I_ARG(1), S_ARG(2)); }
LUA_SHIM(lua_setfield)    { lua_setfield(L_ARG(0), I_ARG(1), S_ARG(2)); cpu->EAX = 0; }
LEAF_LUA_SHIM(lua_rawget)      { cpu->EAX = (uint32_t)lua_rawget(L_ARG(0), I_ARG(1)); }
LUA_SHIM(lua_rawset)      {
    lua_State *L = L_ARG(0);
    const int idx = I_ARG(1);
    if (idx == LUA_REGISTRYINDEX) {
        isaac_lua_cache_invalidate();
    } else if (lua_type(L, -2) == LUA_TSTRING) {
        const char *k = lua_tostring(L, -2);
        if (k && (strcmp(k, "__parent") == 0 || strcmp(k, "__const") == 0))
            isaac_lua_cache_invalidate();
    }
    lua_rawset(L, idx);
    cpu->EAX = 0;
}
LEAF_LUA_SHIM(lua_rawgetp)     { cpu->EAX = (uint32_t)lua_rawgetp(L_ARG(0), I_ARG(1), P_ARG(2)); }
LUA_SHIM(lua_rawsetp)     { lua_rawsetp(L_ARG(0), I_ARG(1), P_ARG(2)); isaac_lua_cache_invalidate(); cpu->EAX = 0; }
/* lua_rawgeti(L, int idx, lua_Integer n): 4 + 4 + 8 = 16-byte argument area. */
LEAF_LUA_SHIM(lua_rawgeti)     { cpu->EAX = (uint32_t)lua_rawgeti(L_ARG(0), I_ARG(1), i64_arg(cpu, 2)); }
LUA_SHIM(lua_len)         { lua_len(L_ARG(0), I_ARG(1)); cpu->EAX = 0; }
LUA_SHIM(lua_getglobal)   { cpu->EAX = (uint32_t)lua_getglobal(L_ARG(0), S_ARG(1)); }
LUA_SHIM(lua_setglobal)   { lua_setglobal(L_ARG(0), S_ARG(1)); cpu->EAX = 0; }
LEAF_LUA_SHIM(lua_getmetatable){ cpu->EAX = (uint32_t)lua_getmetatable(L_ARG(0), I_ARG(1)); }
LUA_SHIM(lua_setmetatable){ cpu->EAX = (uint32_t)isaac_lua_setmetatable(L_ARG(0), I_ARG(1)); }   /* 1e */
LUA_SHIM(lua_newuserdata) { ret_ptr(cpu, lua_newuserdata(L_ARG(0), (size_t)isaac_arg(cpu, 1))); }

/* calls */
LUA_SHIM(lua_callk) {
    /* The continuation form is only meaningful across a yield; this binary
     * never yields across a C boundary, so ctx/k are inert. */
    lua_callk(L_ARG(0), I_ARG(1), I_ARG(2), 0, NULL);
    cpu->EAX = 0;
}
LUA_SHIM(lua_pcallk) {
    lua_State *L = L_ARG(0);
    int r = lua_pcallk(L, I_ARG(1), I_ARG(2), I_ARG(3), 0, NULL);
    if (r == 0 && g_main_lua_pending == L) {
        g_main_lua_pending = NULL;
        isaac_lua_install_main_natives(L);
    }
    cpu->EAX = (uint32_t)r;
}
/* ---- 1f. round 121: luabridge's class check (0x0085c590), natively -------
 *
 * Every bound method and property the game gives Lua starts by asking
 * 0x0085c590 whether the value at a stack index is an object of the class
 * it was written for (937 call sites). ECX = L, EDX = the index, [esp+4] the
 * class's registry key, [esp+8] a byte "may be a const object"; EAX = the
 * userdata's block, plain ret. The body, from its instructions:
 *
 *   rawgetp(REGISTRY, key)                           the class's table
 *   isuserdata(index) == 0                           -> the error below
 *   getmetatable(index); rawgetp(-1, 0x00c7f4b8)
 *   type(-1) != boolean                              -> the error below
 *   settop(-2)
 *   rawget(metatable, "__const"); is_const = (its type is nil); settop(-2)
 *   is_const: the class's table is replaced by its "__const" table
 *   loop: rawequal(metatable, class)
 *           yes: settop(-3); is_const and not "may be const"
 *                -> luaL_argerror("cannot be const"); else
 *                EAX = touserdata(index)
 *           no:  rawget(metatable, "__parent"): nil -> the error below;
 *                else it takes the metatable's place, and again
 *   error: luaL_argerror("<__type of the class> expected, got <...>")
 *
 * In a Fiend Folio fight the lifted function and the Lua calls under it are
 * 10% of the busy time (perf-run-ff.mjs on engine n8, inclusive): some
 * twenty calls of the Lua API through the import shims for every method a
 * mod calls. Here the way to "yes" is walked with the same raw reads on the
 * host's side, the stack is put back as it came, and the answer is given
 * only when it is yes and nothing is raised; every other way (not a
 * userdata, no metatable, not a class of luabridge's, another class, a const
 * object where none may be, an index that is not a plain positive one) the
 * stack is put back and the lifted function runs, so the errors stay the
 * game's own. ISAAC_LUA_NATIVE=0 keeps the lifted function; =2 runs it for
 * the result and compares the native answer with it (a lifted run that is
 * unwound by a Lua error before it returns is counted apart). */
#define ISAAC_LB_GETCLASS_VA 0x0085c590u
static uint32_t g_gcl_native, g_gcl_guest, g_gcl_mismatch, g_gcl_unreturned;
/* mode 2: the calls whose lifted run is awaited, innermost last (a class
 * check can run inside another's lifted body: its Lua calls may step the
 * collector, and a finalizer is guest code). A call is known by the stack
 * pointer it was entered with. */
#define GCL_NEST 32u
static struct { uint32_t esp, expect, ret; } g_gcl_wait[GCL_NEST];
static unsigned g_gcl_depth;
/* the awaited calls entered at or below `esp` did not return: they were
 * unwound (a Lua error went through them) */
static void gcl_unwound(uint32_t esp, int inclusive) {
    while (g_gcl_depth && (g_gcl_wait[g_gcl_depth - 1u].esp < esp || (inclusive && g_gcl_wait[g_gcl_depth - 1u].esp == esp))) {
        --g_gcl_depth;
        if (++g_gcl_unreturned <= 5u)
            isaac_log("[isaac][lua] class check: the lifted function called from 0x%08x did not return where the native way said yes (0x%08x); #%u",
                      g_gcl_wait[g_gcl_depth].ret, g_gcl_wait[g_gcl_depth].expect, g_gcl_unreturned);
    }
}
/* 1 and the userdata's guest address if the value at `index` is an object of
 * the class of `key` (or of one derived from it) and may be handed out; 0
 * for everything else. The stack is left as it came. */
int isaac_lua_getclass_native(lua_State *L, int index, uint32_t key, int may_be_const, uint32_t *ud) {
    if (index <= 0 || !isaac_is_guest_va(key)) return 0;
    if (!isaac_lua_keys_ready(L)) isaac_lua_keys_init(L);
    if (!isaac_lua_keys_ready(L)) return 0;
    void *p = NULL;
    if (!isaac_lua_getclass_fast(L, index, isaac_g(key), isaac_g(ISAAC_LB_CLASSFLAG_VA), may_be_const, &p))
        return 0;
    *ud = isaac_va(p);
    return 1;
}
/* the selftest's look at the records while the check runs */
static void (*g_gcl_probe)(void);
void isaac_lua_getclass_set_probe(void (*fn)(void)) { g_gcl_probe = fn; }
/* answered natively (mode 2: compared), left to the lifted function, answers that differed, lifted runs that did not return */
void isaac_lua_getclass_counts(uint32_t out[4]) { out[0] = g_gcl_native; out[1] = g_gcl_guest; out[2] = g_gcl_mismatch; out[3] = g_gcl_unreturned; }
/* The wrapper of 0x0085c590 (lift_patches.py) asks here first. 1 = answered:
 * EAX and the ret are made. 0 = the lifted function runs. 2 = the lifted
 * function runs and isaac_lua_getclass_verify is called after it (mode 2). */
int isaac_lua_getclass(CpuState *restrict cpu) {
    const int mode = lua_native_mode();
    if (!mode) return 0;
    if (mode == 2) gcl_unwound(cpu->ESP, 1);         /* a call awaited from this stack depth or deeper never came back */
    uint32_t ud = 0;
    const uint32_t key = isaac_r32(cpu->ESP + 4u);
    const int may_be_const = (isaac_r32(cpu->ESP + 8u) & 0xffu) != 0u;       /* a byte: `cmp byte ptr [ebp+0xc], 0` */
    int yes = 0;
    if (isaac_is_guest_va(cpu->ECX)) {
        lua_State *L = (lua_State *)isaac_g(cpu->ECX);
        if (!g_gcl_probe && isaac_lua_keys_ready(L) && isaac_is_guest_va(key)) {
            /* Pure read-only fast path: zero allocations, zero GC, zero Lua
             * stack mutations, so no finalizer can run and no nest record is needed. */
            void *p = NULL;
            if (isaac_lua_getclass_fast(L, (int)cpu->EDX, isaac_g(key), isaac_g(ISAAC_LB_CLASSFLAG_VA), may_be_const, &p)) {
                ud = isaac_va(p);
                yes = 1;
            }
        } else {
            /* First call on a new lua_State (interns the 4 metadata keys, which
             * may step GC) or selftest probe: record the caller's guest ESP. */
            volatile char anchor = 0;
            lua_shim_enter((uintptr_t)&anchor, cpu->ESP);
            if (g_gcl_probe) g_gcl_probe();
            yes = isaac_lua_getclass_native(L, (int)cpu->EDX, key, may_be_const, &ud);
            lua_nest_prune((uintptr_t)&anchor);
        }
    }
    if (!yes) {
        ++g_gcl_guest;
        return 0;
    }
    if (mode == 2) {
        if (g_gcl_depth >= GCL_NEST) return 0;       /* deeper than is kept track of: not compared */
        g_gcl_wait[g_gcl_depth].esp = cpu->ESP; g_gcl_wait[g_gcl_depth].expect = ud; g_gcl_wait[g_gcl_depth].ret = isaac_r32(cpu->ESP);
        ++g_gcl_depth;
        return 2;
    }
    ++g_gcl_native;
    cpu->EAX = ud;
    cpu->EIP = isaac_r32(cpu->ESP);
    cpu->ESP += 4u;
    return 1;
}
void isaac_lua_getclass_verify(const CpuState *cpu) {
    const uint32_t entered = cpu->ESP - 4u;          /* the lifted function made its plain ret */
    gcl_unwound(entered, 0);
    if (!g_gcl_depth || g_gcl_wait[g_gcl_depth - 1u].esp != entered) return;   /* not one that was awaited */
    const uint32_t expect = g_gcl_wait[--g_gcl_depth].expect;
    ++g_gcl_native;
    if (cpu->EAX != expect && ++g_gcl_mismatch <= 5u)
        isaac_log("[isaac][lua] class check MISMATCH #%u: native 0x%08x, lifted 0x%08x", g_gcl_mismatch, expect, cpu->EAX);
    if (g_gcl_native == 1000u || g_gcl_native == 100000u || g_gcl_native % 1000000u == 0u)
        isaac_log("[isaac][lua] class check verify: %u answers compared, %u mismatch(es), %u lifted run(s) that did not return; "
                  "%u left to the lifted function alone", g_gcl_native, g_gcl_mismatch, g_gcl_unreturned, g_gcl_guest);
}

/* ---- round 113: the game's collector steps, deferred between cycles ------
 *
 * Once per pass of its main loop the game steps the collector by n KB
 * (0x008657c0: lua_gc(L, LUA_GCSTEP, n) at 0x008658b0, n = [engine+0x24]),
 * and raises n, up to 10,000, whenever the heap grew over ten passes without
 * shrinking in any. With a big mod that is always: with Fiend Folio n sat at
 * 10,000 from the first seconds of a run (lab_gc.lua), a 91 MB heap was
 * marked and swept about every 28 passes to free 7 MB, and the collector was
 * 31% of the game's busy time.
 *
 * LUA_GCSTEP adds n KB to the collector's debt, so the game's steps also
 * burn through the pause Lua leaves after a cycle. Here:
 *  - between two cycles a step the game asks for is not made until the heap
 *    has grown by pct percent of what it was when the last cycle ended
 *    (ISAAC_GC_DEFAULT_PCT, or ISAAC_LUA_GC=<pct>; at most
 *    ISAAC_GC_ROOM_CAP_KB of growth). Lua's own pause is set to 100 + pct,
 *    so its allocation-driven steps begin the next cycle at about that point;
 *  - from there the game's steps are made until the cycle ends, whoever ends
 *    it (Lua's own steps at an allocation often do: host_lua_gcstate.c), but
 *    each smaller than asked: a 128th of the heap plus three times what the
 *    heap grew by since the last pass. The cycle's work is then spread over
 *    a second or two of passes; made as asked, it came as a burst of slow
 *    frames every few seconds;
 *  - a step is made in slices of ISAAC_GC_SLICE_KB and stops when the pass
 *    has spent ISAAC_GC_BUDGET_MS on it (ISAAC_LUA_GC_MS=<ms>): Lua counts a
 *    swept object as a few bytes of work, so a step of a megabyte sweeps the
 *    whole heap in one pass;
 *  - a heap that has outgrown twice the allowance is stepped by as much as
 *    the game asks. Its time allowance ramps up to 2.5x at four times
 *    the growth allowance.
 * Nothing in the game's own state changes (it keeps counting and asking);
 * what changes is how much garbage is waited for before the heap is walked,
 * and so when a finalizer runs and how big the heap gets.
 * ISAAC_LUA_GC=0 makes every step as asked and leaves Lua's pause alone.
 *
 * Round 117: the whole collection the game asks for at every room entry.
 * The game calls lua_gc(L, LUA_GCCOLLECT, 0) and logs "Lua mem usage" at
 * 0x007f769f (at every room entry: its log has that line after each
 * "Room %d.%d(%s)" and "SpawnRNG seed") and at 0x0086ee91 (the Lua engine's
 * start); no other call site passes LUA_GCCOLLECT. In the plain game the
 * heap is under a MB and that is a millisecond. With Fiend Folio it marks
 * and sweeps 90 to 110 MB in the frame the room appears in: about 110 ms of
 * a 250 ms frame at every door (perf-rooms.mjs). So over
 * ISAAC_GC_FULL_NOW_KB of heap the collection is not made in that call.
 * ISAAC_LUA_GC_ROOM says what is done instead:
 *   2 (the default) nothing: the collector keeps the pace described above,
 *     and the garbage of the room left goes in the cycle the heap's growth
 *     brings next;
 *   1 a cycle is owed: the game's steps are made from the next pass on,
 *     without the wait for growth, spread and time-boxed as above, until a
 *     cycle has ended (one already running when the game asks counts; one
 *     that ended unseen since the game's last step does not). Measured
 *     against 2 on a walk with a door every two seconds: the same frames,
 *     and a tenth more of the main thread busy, because a cycle is then
 *     always running;
 *   0 the collection is made in the call, as the game asks.
 * What changes for a mod under 1 and 2: the garbage of the room just left
 * is freed, and its finalizers run, seconds after the room appears and not
 * before its first frame, and "Lua mem usage" reports the heap as it is.
 * At or under the threshold the collection is always made as asked. */
#define ISAAC_GC_DEFAULT_PCT 40
#define ISAAC_GC_FULL_NOW_KB 4096
#define ISAAC_GC_ROOM_CAP_KB (32 * 1024)
#define ISAAC_GC_SPREAD      128
#define ISAAC_GC_STEP_MIN_KB 64
#define ISAAC_GC_SLICE_KB     16
#define ISAAC_GC_BUDGET_MS    1.4
extern int isaac_lua_gc_paused(lua_State *L);     /* host_lua_gcstate.c */
#ifdef __EMSCRIPTEN__
extern double emscripten_get_now(void);
static double gc_now_ms(void) { return emscripten_get_now(); }
#else
#include <time.h>
static double gc_now_ms(void) { return (double)clock() * 1000.0 / CLOCKS_PER_SEC; }
#endif
static double g_gc_budget_ms = ISAAC_GC_BUDGET_MS;
static int g_gc_last_slices;
static uint32_t g_gc_heavy_deferred;
/* the time one pass's steps may take, in ms (the selftest sets it out of the way) */
void isaac_lua_gc_set_budget(double ms) { g_gc_budget_ms = ms; }
int isaac_lua_gc_last_slices(void) { return g_gc_last_slices; }
uint32_t isaac_lua_gc_heavy_deferred(void) { return g_gc_heavy_deferred; }
/* where the collector is, as the game's steps see it: GC_RUN a cycle is in
 * progress (or nothing has been seen yet), GC_WAIT between cycles and the
 * game's steps are not made, GC_PUSH between cycles and they are made again
 * (the cycle has not begun) */
enum { GC_RUN = 0, GC_WAIT = 1, GC_PUSH = 2 };
static int g_gc_pct = -1, g_gc_phase = GC_RUN, g_gc_base_kb, g_gc_last_kb, g_gc_last_step, g_gc_pause_set;
static uint32_t g_gc_asked, g_gc_deferred, g_gc_cycles;
/* round 117: a whole collection the game asked for and has not had (see above) */
static int g_gc_full_mode = -1, g_gc_owed;
static uint32_t g_gc_full_asked, g_gc_full_paced;
/* 1 = a whole collection asked for with this heap is spread over the passes to come */
int isaac_lua_gc_full_paced(int count_kb, int pct, int mode) {
    return pct > 0 && mode != 0 && count_kb > ISAAC_GC_FULL_NOW_KB;
}
void isaac_lua_gc_set_full(int mode) { g_gc_full_mode = mode; g_gc_owed = 0; g_gc_full_asked = g_gc_full_paced = 0u; }
void isaac_lua_gc_full_counts(uint32_t out[3]) { out[0] = g_gc_full_asked; out[1] = g_gc_full_paced; out[2] = (uint32_t)g_gc_owed; }
/* the growth waited for: pct percent of the heap at the last cycle end, capped */
int isaac_lua_gc_room(int base_kb, int pct) {
    int64_t room = (int64_t)base_kb * pct / 100;
    if (room > ISAAC_GC_ROOM_CAP_KB) room = ISAAC_GC_ROOM_CAP_KB;
    return (int)room;
}
/* 1 = the step is not made now */
int isaac_lua_gc_defer(int count_kb, int base_kb, int in_cycle, int pct) {
    if (pct <= 0 || in_cycle || base_kb <= 0) return 0;
    return (int64_t)count_kb - base_kb < isaac_lua_gc_room(base_kb, pct);
}
/* the size of a step that is made: asked, the game's n; grew_kb, the heap's
 * growth since the last pass */
int isaac_lua_gc_step_kb(int asked, int count_kb, int base_kb, int grew_kb, int pct) {
    if (pct <= 0 || base_kb <= 0) return asked;
    if ((int64_t)count_kb - base_kb >= 2 * (int64_t)isaac_lua_gc_room(base_kb, pct)) return asked;
    int64_t s = (int64_t)base_kb / ISAAC_GC_SPREAD + 3 * (int64_t)(grew_kb > 0 ? grew_kb : 0);
    if (s < ISAAC_GC_STEP_MIN_KB) s = ISAAC_GC_STEP_MIN_KB;
    return s < asked ? (int)s : asked;
}
static void isaac_lua_gc_reset_on_close(void) {
    g_gc_phase = GC_RUN;
    g_gc_base_kb = g_gc_last_kb = g_gc_last_step = g_gc_pause_set = g_gc_owed = 0;
}
void isaac_lua_gc_set_pct(int pct) {
    g_gc_pct = pct; g_gc_phase = GC_RUN; g_gc_base_kb = g_gc_last_kb = g_gc_last_step = g_gc_pause_set = 0;
    g_gc_asked = g_gc_deferred = g_gc_cycles = 0u;
}
void isaac_lua_gc_counts(uint32_t out[4]) { out[0] = g_gc_asked; out[1] = g_gc_deferred; out[2] = g_gc_cycles; out[3] = (uint32_t)g_gc_base_kb; }
int isaac_lua_gc_last_step(void) { return g_gc_last_step; }
static void gc_cycle_ended(lua_State *L) {
    g_gc_phase = GC_WAIT; g_gc_base_kb = lua_gc(L, LUA_GCCOUNT, 0); ++g_gc_cycles;
    g_gc_owed = 0;
    if (g_gc_cycles <= 3u || g_gc_cycles % 200u == 0u)
        isaac_log("[isaac][lua] collector: cycle %u ended at %d KB; %u step(s) asked, %u deferred",
                  g_gc_cycles, g_gc_base_kb, g_gc_asked, g_gc_deferred);
}
int isaac_lua_gc(lua_State *L, int what, int data) {
    if (g_gc_pct < 0) {
        const char *e = getenv("ISAAC_LUA_GC");
        int v = (e && *e) ? atoi(e) : ISAAC_GC_DEFAULT_PCT;
        g_gc_pct = v < 0 ? 0 : v > 400 ? 400 : v;
        const char *b = getenv("ISAAC_LUA_GC_MS");
        if (b && *b) { double ms = atof(b); if (ms >= 0.1 && ms <= 1000.0) g_gc_budget_ms = ms; }
        isaac_log(g_gc_pct ? "[isaac][lua] round 113: a collector step between cycles waits for %d%% of heap growth (ISAAC_LUA_GC)"
                           : "[isaac][lua] round 113: every collector step is made as the game asks (ISAAC_LUA_GC=%d)", g_gc_pct);
    }
    if (!g_gc_pct) return lua_gc(L, what, data);
    if (!g_gc_pause_set) { g_gc_pause_set = 1; lua_gc(L, LUA_GCSETPAUSE, 100 + g_gc_pct); }
    if (what == LUA_GCCOLLECT) {
        if (g_gc_full_mode < 0) {
            const char *e = getenv("ISAAC_LUA_GC_ROOM");
            g_gc_full_mode = (e && *e == '0') ? 0 : (e && *e == '1') ? 1 : 2;
        }
        ++g_gc_full_asked;
        if (isaac_lua_gc_full_paced(lua_gc(L, LUA_GCCOUNT, 0), g_gc_pct, g_gc_full_mode)) {
            if (!g_gc_full_paced++)
                isaac_log(g_gc_full_mode == 2
                          ? "[isaac][lua] round 117: a whole collection the game asks for over %d KB of heap is left to the "
                            "collector's own pace (ISAAC_LUA_GC_ROOM=0 makes it at once, 1 owes a cycle)"
                          : "[isaac][lua] round 117: a whole collection the game asks for over %d KB of heap is spread over "
                            "the passes after it (ISAAC_LUA_GC_ROOM=0 makes it at once, 2 leaves it to the collector's pace)",
                          ISAAC_GC_FULL_NOW_KB);
            if (g_gc_full_mode == 2) return 0;
            /* a cycle that ended since the game's last step is not the one owed */
            if (g_gc_phase == GC_RUN && isaac_lua_gc_paused(L)) gc_cycle_ended(L);
            g_gc_owed = 1;
            return 0;
        }
    }
    /* anything else (a count, a whole collection asked for outright) is made
     * as asked; the next step sees for itself where the collector is */
    if (what != LUA_GCSTEP || data <= 0) return lua_gc(L, what, data);
    ++g_gc_asked;
    /* what happened since the last step the game asked for: Lua's own steps
     * (at an allocation, while a cycle runs) may have ended the cycle, and
     * Lua or a mod may have begun one */
    if (!isaac_lua_gc_paused(L)) g_gc_phase = GC_RUN;
    else if (g_gc_phase == GC_RUN) gc_cycle_ended(L);
    const int kb = lua_gc(L, LUA_GCCOUNT, 0);
    if (g_gc_phase == GC_WAIT) {
        if (kb < g_gc_base_kb) g_gc_base_kb = kb;         /* a collection someone asked for outright shrank it */
        if (!g_gc_owed && isaac_lua_gc_defer(kb, g_gc_base_kb, 0, g_gc_pct)) {
            g_gc_last_kb = kb;
            ++g_gc_deferred;
            g_gc_last_step = 0;
            return 0;
        }
    }
    /* Release 33: main() runs 0x009312ff Lua GC right after SwapBuffers/rAF
     * (at the start of the NEXT frame). When the upcoming frame is a heavy
     * EVEN 30 Hz game-tick frame and heap growth is under 2x allowance, defer
     * this incremental step by 16.7 ms onto the light ODD frame (which has
     * ~11 ms of headroom) so GC never pushes a heavy tick past VSync. */
    const int over_2x = (g_gc_base_kb > 0 &&
                         (int64_t)kb - g_gc_base_kb >= 2 * (int64_t)isaac_lua_gc_room(g_gc_base_kb, g_gc_pct));
    if (!over_2x && isaac_render_gate_next_is_heavy()) {
        ++g_gc_heavy_deferred;
        g_gc_last_step = 0;
        g_gc_last_slices = 0;
        return 0;
    }
    const int grew = g_gc_last_kb ? kb - g_gc_last_kb : 0;
    g_gc_last_kb = kb;
    if (g_gc_phase == GC_WAIT) g_gc_phase = GC_PUSH;
    g_gc_last_step = isaac_lua_gc_step_kb(data, kb, g_gc_base_kb, grew, g_gc_pct);
    /* made in slices, and no further than the pass's time: Lua counts a
     * swept object as a few bytes of work, so one step of a megabyte sweeps
     * the whole heap -- 40 MB freed in one pass, 150 to 200 ms (lab_gc.lua) */
    /* Resume every frame at 2x. Ramp the extra time continuously to the
     * old emergency budget by 4x, instead of a 150% jump on one frame. */
    double budget = g_gc_budget_ms;
    if (over_2x) {
        const double room = isaac_lua_gc_room(g_gc_base_kb, g_gc_pct);
        const double excess = room > 0 ? (kb - g_gc_base_kb) / room - 2.0 : 2.0;
        budget *= 1.0 + (excess < 2.0 ? 0.75 * excess : 1.5);
    }
    const double until = gc_now_ms() + budget;
    int check_in = 1;
    int r = 0, left = g_gc_last_step;
    g_gc_last_slices = 0;
    while (left > 0) {
        const int slice = left < ISAAC_GC_SLICE_KB ? left : ISAAC_GC_SLICE_KB;
        r = lua_gc(L, LUA_GCSTEP, slice);
        left -= slice; ++g_gc_last_slices;
        if (r) break;                                     /* the cycle ended in this slice */
        if (left > 0 && --check_in == 0) {
            const double remaining = until - gc_now_ms();
            if (remaining <= 0.0) break;
            /* Sample the first slice and every slice near the deadline.
             * Pair only inexpensive work with plenty of time remaining. */
            check_in = remaining > 0.5 * budget && remaining > 0.25 ? 2 : 1;
        }
    }
    if (!isaac_lua_gc_paused(L)) g_gc_phase = GC_RUN;
    else if (g_gc_phase == GC_RUN || r) gc_cycle_ended(L);   /* it ended in this step (r: begun and ended in it) */
    return r;
}
LUA_SHIM(lua_gc)      { cpu->EAX = (uint32_t)isaac_lua_gc(L_ARG(0), I_ARG(1), I_ARG(2)); }
LUA_SHIM(lua_getinfo) { cpu->EAX = (uint32_t)lua_getinfo(L_ARG(0), S_ARG(1), (lua_Debug *)P_ARG(2)); }
/* Register-held only (0x00930b63, the debug-hook path): the call-site census
 * saw 0 sites, so it had no binding and would have trapped. */
LUA_SHIM(lua_getstack) { cpu->EAX = (uint32_t)lua_getstack(L_ARG(0), I_ARG(1), (lua_Debug *)P_ARG(2)); }

/* auxiliary */
LUA_SHIM(luaL_checkinteger) { ret_int(cpu, luaL_checkinteger(L_ARG(0), I_ARG(1))); }
LUA_SHIM(luaL_checknumber)  { ret_num(cpu, luaL_checknumber(L_ARG(0), I_ARG(1))); }
LUA_SHIM(luaL_checklstring) {
    uint32_t lenp = isaac_arg(cpu, 2);
    size_t n = 0;
    const char *s = luaL_checklstring(L_ARG(0), I_ARG(1), &n);
    if (lenp && isaac_is_guest_va(lenp)) isaac_w32(lenp, (uint32_t)n);
    ret_ptr(cpu, s);
}
LUA_SHIM(luaL_tolstring) {
    uint32_t lenp = isaac_arg(cpu, 2);
    size_t n = 0;
    const char *s = luaL_tolstring(L_ARG(0), I_ARG(1), &n);
    if (lenp && isaac_is_guest_va(lenp)) isaac_w32(lenp, (uint32_t)n);
    ret_ptr(cpu, s);
}
LUA_SHIM(luaL_ref)   { cpu->EAX = (uint32_t)luaL_ref(L_ARG(0), I_ARG(1)); }
LUA_SHIM(luaL_unref) { luaL_unref(L_ARG(0), I_ARG(1), I_ARG(2)); cpu->EAX = 0; }
LUA_SHIM(luaL_error) {
    /* Varargs; noreturn. lauxlib's own body: where, the formatted message,
     * concatenated, raised -- with the message marshalled off the guest stack. */
    lua_State *L = L_ARG(0);
    const char *fmt = S_ARG(1);
    luaL_where(L, 1);
    push_guest_fstring(L, cpu, fmt ? fmt : "error", 2);
    lua_concat(L, 2);
    cpu->EAX = (uint32_t)lua_error(L);
}
LUA_SHIM(luaL_argerror) {
    const char *m = S_ARG(2);
    cpu->EAX = (uint32_t)luaL_argerror(L_ARG(0), I_ARG(1), m ? m : "bad argument");
}
/* round 103: a file name as Windows would take it. A mod's script names its
 * other files in whatever case its author typed (Fiend Folio asks for
 * resources/luarooms/thelab.lua; the file is TheLab.lua), which a PC's file
 * system does not mind and the one these files sit in here does. The name is
 * tried as given; failing that, each part of it is looked for in its directory
 * without regard to case. */
#include <dirent.h>
#include <strings.h>
#include <unistd.h>
static const char *lua_file_any_case(const char *path, char *out, size_t cap) {
    if (!path || access(path, F_OK) == 0) return path;
    size_t n = 0;
    const char *p = path;
    out[0] = 0;
    while (*p == '/') { if (n + 1 >= cap) return path; out[n++] = '/'; out[n] = 0; ++p; }
    if (!n) return path;                      /* a relative name: not a mod's file */
    while (*p) {
        const char *e = strchr(p, '/');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len == 0) { p = e + 1; continue; }
        if (n + len + 2 >= cap) return path;
        DIR *d = opendir(out);
        if (!d) return path;
        int found = 0;
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (strlen(de->d_name) == len && strncasecmp(de->d_name, p, len) == 0) {
                if (out[n - 1] != '/') out[n++] = '/';
                memcpy(out + n, de->d_name, len); n += len; out[n] = 0;
                found = 1;
                break;
            }
        }
        closedir(d);
        if (!found) return path;
        p += len;
        while (*p == '/') ++p;
    }
    return out;
}
static int is_game_main_lua(const char *s) {
    if (!s) return 0;
    size_t n = strlen(s);
    if (n < 8u || strcasecmp(s + n - 8u, "main.lua") != 0) return 0;
    if (strstr(s, "mods/") || strstr(s, "mods\\")) return 0;
    return 1;
}
LUA_SHIM(luaL_loadfilex) {
    /* round 102: this is the loader the game runs a mod's files with (three
     * sites; the buffer loader below has one, the console's). The layer boots
     * before the first of them that is a mod's. */
    lua_State *L = L_ARG(0);
    const char *fn = S_ARG(1);
    if (fn && strstr(fn, "mods/")) isaac_lua_install_main_natives(L);
    isaac_rgon_before_chunk(L, fn);
    char real[512];
    int r = luaL_loadfilex(L, lua_file_any_case(fn, real, sizeof real), S_ARG(2));
    if (r == 0 && is_game_main_lua(fn)) g_main_lua_pending = L;
    cpu->EAX = (uint32_t)r;
}
LUA_SHIM(luaL_loadbufferx) {
    /* round 102: the REPENTOGON-compatible layer, if its mod is installed and
     * on, runs once per state before the first mod's own chunk is loaded */
    lua_State *L = L_ARG(0);
    const char *name = S_ARG(3);
    if (name && strstr(name, "mods/")) isaac_lua_install_main_natives(L);
    isaac_rgon_before_chunk(L, name);
    int r = luaL_loadbufferx(L, S_ARG(1),
                             (size_t)isaac_arg(cpu, 2),
                             name, S_ARG(4));
    if (r == 0 && is_game_main_lua(name)) g_main_lua_pending = L;
    cpu->EAX = (uint32_t)r;
}
LUA_SHIM(luaL_requiref) {
    lua_CFunction f = trampoline_for(isaac_arg(cpu, 2));
    luaL_requiref(L_ARG(0), S_ARG(1), f, I_ARG(3));
    cpu->EAX = 0;
}

/* luaopen_* -- the shipped DLL's openers are reached ONLY through
 * luaL_requiref's trampoline: the game's .rdata library table holds the
 * import-thunk addresses, so the direct-call census counts 0 sites and the
 * rows are marked NEVER_CALLED.  That verdict is about decoded CALLS; these
 * ARE reachable through the trampoline (measured run 22: luaL_requiref(L,
 * "_G", luaopen_base, 1) fired the weak stub).  A stub here is NOT inert:
 * it returns 0 with the module-name argument still on the stack, host
 * luaL_requiref then treats the name STRING as the returned module table,
 * the host stack drifts one slot per requiref, and the game's next
 * lua_rawset dies in luaH_newkey with a wasm OOB (measured run 22).  The
 * real openers pop the argument, push the library table and return 1. */
#define LUAOPEN_SHIM(name) \
LUA_SHIM(luaopen_##name) { \
    cpu->EAX = (uint32_t)luaopen_##name(L_ARG(0)); \
}
LUAOPEN_SHIM(base)
LUAOPEN_SHIM(coroutine)
LUAOPEN_SHIM(table)
LUAOPEN_SHIM(string)
LUAOPEN_SHIM(math)
LUAOPEN_SHIM(utf8)
LUAOPEN_SHIM(debug)

void isaac_lua_report(void) {
    isaac_log("[isaac][lua] upstream 5.3.3 linked; %u/%d trampoline slots used "
              "for guest C functions", g_tramp_n, LUA_TRAMPOLINES);
    if (g_gcl_native + g_gcl_guest)
        isaac_log("[isaac][lua] luabridge class check (0x%08x): %u answered natively, %u left to the lifted function, %u mismatch(es)",
                  ISAAC_LB_GETCLASS_VA, g_gcl_native, g_gcl_guest, g_gcl_mismatch);
    if (g_lbt_native + g_lbt_guest)
        isaac_log("[isaac][lua] native luabridge thunks: %u native, %u fallback, %u verified, %u mismatch(es)",
                  g_lbt_native, g_lbt_guest, g_lbt_checked, g_lbt_bad);
    if (g_main_native + g_main_fallback + g_main_checked)
        isaac_log("[isaac][lua] native main.lua accelerators: %u native, %u fallback, %u verified, %u mismatch(es)",
                  g_main_native, g_main_fallback, g_main_checked, g_main_bad);
}
void isaac_lua_main_native_counts(uint32_t out[4]) {
    out[0] = g_main_native; out[1] = g_main_fallback; out[2] = g_main_checked; out[3] = g_main_bad;
}

#else   /* ------------------------------------------------------------------ */

/* lua.h absent: the host module still links, and any Lua call says exactly
 * what is missing instead of failing as a generic unimplemented import. */
void isaac_lua_report(void) {
    isaac_log("[isaac][lua] NOT LINKED. Build upstream Lua 5.3.3 with "
              "scripts/recomp/host/lua_build.py; 59 symbols / 14,011 call "
              "sites are unavailable until then.");
}
unsigned isaac_lua_trampolines_used(void) { return 0; }

#endif  /* ISAAC_HAVE_LUA */
