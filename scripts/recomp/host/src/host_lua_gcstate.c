/* host_lua_gcstate.c -- host helpers that read Lua 5.3.3's private state.
 *
 * Round 113 (host_lua.c, isaac_lua_gc): whether the collector is between two
 * cycles. The public API does not say: LUA_GCSTEP answers 1 only when a cycle
 * ended inside that very call, and a cycle the game's steps started is often
 * finished by one of Lua's own steps (luaC_checkGC at an allocation, while
 * the debt is positive). The library is linked statically from the same
 * headers, so the state is read where it is kept (lstate.h global_State
 * .gcstate; lgc.h GCSpause). Its own translation unit, so Lua's internal
 * macros stay out of host_lua.c.
 *
 * Round 114 adds a metatable set without the finalizer mark.
 * Perf pass adds direct read-only table walks (using pre-interned short-string
 * TString* keys anchored in the registry) for luabridge's class check
 * (0x0085c590), __index (0x0085cd40), __newindex (0x0085cf30), and userdata
 * metatable attachment -- eliminating per-call lua_pushstring interning,
 * stack shuffles (lua_rotate), and unnecessary GC-barrier shim entries. */
#if defined(__has_include)
#  if __has_include("lstate.h")
#    define ISAAC_HAVE_LUA_STATE 1
#  endif
#endif

#ifdef ISAAC_HAVE_LUA_STATE
#include <stdlib.h>
#include <string.h>
#include "isaac_host.h"
#include "lua.h"
#include "lstate.h"
#include "ldo.h"
#include "lgc.h"
#include "lobject.h"
#include "lstring.h"
#include "ltable.h"
#include "ltm.h"

#ifndef LUA_TABLE_LB_MONITORED
#define LUA_TABLE_LB_MONITORED 0x80u
#endif
#ifndef LUA_TABLE_LB_REG_MONITORED
#define LUA_TABLE_LB_REG_MONITORED 0x40u
#endif

extern int  isaac_lua_vm_cache_enabled(void);
extern void isaac_lua_classify_getter(lua_CFunction gfn, const void *guv,
                                      uint8_t *fast_prop_out, uint32_t *prop_off_out,
                                      uint32_t *class_key_out);

/* 1 = no cycle is in progress (the collector waits for its next one) */
int isaac_lua_gc_paused(lua_State *L) { return G(L)->gcstate == GCSpause; }

/* The temporary LuaRef in 0x0086ef50 is unobservable only if ref/unref
 * would restore an existing free slot and no GC can run while it is held.
 * A cold free list changes registry[0]. Leave that path to the original. */
int isaac_lua_can_elide_ref(lua_State *L) {
    if (G(L)->GCdebt > -(l_mem)sizeludata(8u)) return 0;
    Table *reg = hvalue(&G(L)->l_registry);
    const TValue *head = luaH_getint(reg, 0);
    if (!ttisinteger(head) || ivalue(head) <= LUA_RIDX_LAST ||
        ivalue(head) > INT32_MAX || reg->metatable) return 0;
    const TValue *next = luaH_getint(reg, ivalue(head));
    return next != luaO_nilobject && (ttisnil(next) || ttisinteger(next));
}

/* FindByType's large snapshots are host-owned. Catch only to release the
 * buffer, then continue unwinding to the original error handler. No Lua
 * function frame, hook, or change to the Lua arguments/results. */
void isaac_lua_with_owned_buffer(lua_State *L, void *buffer, Pfunc fn, void *ctx) {
    const int status = luaD_rawrunprotected(L, fn, ctx);
    free(buffer);
    if (status != LUA_OK) luaD_throw(L, status);
}

/* ---- pre-interned luabridge metadata keys per global_State --------------- */
static global_State *g_lb_g;
static TString *g_lb_propget;
static TString *g_lb_propset;
static TString *g_lb_parent;
static TString *g_lb_const;
static char g_lb_anchor_key;

/* Direct-mapped positive caches for luabridge class checks (mt -> derived from
 * registry[key]), registry[key] -> Table* metatable lookups, and (mt, TString*)
 * __index lookups. Bit 7 watches all class-table writes. Bit 6 watches only
 * registry lightuserdata keys, leaving integer LuaRefs independent. */
#define LB_GCL_CACHE  512u
#define LB_UDMT_CACHE 64u
#define LB_IX_CACHE   2048u
#define LB_EC_CACHE   2048u
#define LB_CLASSFLAG_VA 0x00c7f4b8u

enum {
    LB_IX_VAL    = 1,
    LB_IX_GETTER = 2
};
enum {
    LB_FASTPROP_NONE    = 0,
    LB_FASTPROP_VEC_F32 = 1,
    LB_FASTPROP_I32     = 2,
    LB_FASTPROP_BS_I64  = 3,
    LB_FASTPROP_BOOL_U8 = 4,
    LB_FASTPROP_U32     = 5,
    LB_FASTPROP_ENT_FC  = 6
};

static uint32_t g_lb_cache_epoch = 1u;
static struct {
    const Table *mt;
    const void *key;
    const void *flag;
    uint32_t epoch;
    uint8_t mbc;
} g_lb_gcl_cache[LB_GCL_CACHE];
static struct {
    const void *key;
    Table *mt;
    uint32_t epoch;
} g_lb_udmt_cache[LB_UDMT_CACHE];
static struct {
    Table *mt;
    TString *key;
    uint32_t epoch;
    uint8_t kind;
    uint8_t fast_prop;
    uint32_t prop_off;
    TValue val;
    lua_CFunction gfn;
    void *guv;
} g_lb_ix_cache[LB_IX_CACHE];
/* Release 33: EndClass / luabridge __index cache keyed by (nm, mt, TString*)
 * for classes whose mt0.__index is wrapped by REPENTOGON (or a mod), where
 * lb_tm_matches_ci(L, mt0) is false so g_lb_ix_cache cannot intercept at lvm.c
 * level. Consulted ONLY once control is already inside lb_endclass_index_native
 * or lb_index_native, and auto-invalidated via g_lb_cache_epoch on any mutation
 * or GC free of nm, mt, or __propget. */
static struct {
    const Table *nm;
    const Table *mt;
    const TString *key;
    uint32_t epoch;
    uint8_t kind;
    uint8_t was_ec;
    TValue val;
    lua_CFunction gfn;
    void *guv;
} g_lb_ec_cache[LB_EC_CACHE];
static uint32_t g_lb_ec_hits;

uint32_t isaac_lua_ec_cache_hits(void) { return g_lb_ec_hits; }
uint32_t isaac_lua_cache_epoch(void) { return g_lb_cache_epoch; }

static inline unsigned lb_ix_hash(const Table *mt, const TString *key) {
    return (unsigned)((((uintptr_t)mt >> 4) * 2654435761u ^
                       ((uintptr_t)key >> 3) * 2246822519u ^
                       (unsigned)key->hash) & (LB_IX_CACHE - 1u));
}

static inline unsigned lb_ec_hash(const Table *nm, const Table *mt, const TString *key) {
    return (unsigned)((((uintptr_t)nm >> 4) * 2654435761u ^
                       ((uintptr_t)mt >> 4) * 2246822519u ^
                       ((uintptr_t)key >> 3) * 3266489917u ^
                       (unsigned)key->hash) & (LB_EC_CACHE - 1u));
}

void isaac_lua_cache_invalidate(void) {
    if (++g_lb_cache_epoch == 0u) {
        memset(g_lb_gcl_cache, 0, sizeof g_lb_gcl_cache);
        memset(g_lb_udmt_cache, 0, sizeof g_lb_udmt_cache);
        memset(g_lb_ix_cache, 0, sizeof g_lb_ix_cache);
        memset(g_lb_ec_cache, 0, sizeof g_lb_ec_cache);
        g_lb_cache_epoch = 1u;
    }
}

void isaac_lua_keys_reset(void) {
    g_lb_g = NULL;
    g_lb_propget = g_lb_propset = g_lb_parent = g_lb_const = NULL;
    isaac_lua_cache_invalidate();
}

int isaac_lua_keys_ready(lua_State *L) {
    return L != NULL && g_lb_g == G(L);
}

void isaac_lua_keys_init(lua_State *L) {
    if (!L || g_lb_g == G(L)) return;
    const int top0 = lua_gettop(L);
    if (!lua_checkstack(L, 4)) return;
    /* Anchor the four short strings in a registry table so GC keeps them alive
     * for the lifetime of this global_State and collects them at lua_close. */
    lua_createtable(L, 4, 0);
    lua_pushlstring(L, "__propget", 9);
    TString *s_pg = tsvalue(L->top - 1);
    lua_rawseti(L, -2, 1);
    lua_pushlstring(L, "__propset", 9);
    TString *s_ps = tsvalue(L->top - 1);
    lua_rawseti(L, -2, 2);
    lua_pushlstring(L, "__parent", 8);
    TString *s_pa = tsvalue(L->top - 1);
    lua_rawseti(L, -2, 3);
    lua_pushlstring(L, "__const", 7);
    TString *s_co = tsvalue(L->top - 1);
    lua_rawseti(L, -2, 4);
    lua_rawsetp(L, LUA_REGISTRYINDEX, &g_lb_anchor_key);
    lua_settop(L, top0);
    g_lb_propget = s_pg;
    g_lb_propset = s_ps;
    g_lb_parent  = s_pa;
    g_lb_const   = s_co;
    g_lb_g       = G(L);
    isaac_lua_cache_invalidate();
}

/* Pure read-only luabridge class check (0x0085c590). Precondition:
 * isaac_lua_keys_ready(L) is true. Never allocates, never triggers GC, never
 * touches the Lua stack. Returns 1 and writes *ud_out on match; 0 otherwise. */
int isaac_lua_getclass_fast(lua_State *L, int index, const void *key_ptr,
                            const void *flag_ptr, int may_be_const, void **ud_out) {
    if (index <= 0) return 0;
    const CallInfo *ci = L->ci;
    const TValue *o = ci->func + index;
    if (o >= L->top) return 0;
    Table *mt;
    void *ud;
    if (ttisfulluserdata(o)) {
        if (uvalue(o)->len < 8u) return 0;
        mt = uvalue(o)->metatable;
        ud = getudatamem(uvalue(o));
    } else if (ttislightuserdata(o)) {
        mt = G(L)->mt[LUA_TLIGHTUSERDATA];
        ud = pvalue(o);
        if (!ud || !isaac_is_guest_range(isaac_va(ud), 8u)) return 0;
    } else {
        return 0;
    }
    if (!mt) return 0;
    const uint8_t mbc = (uint8_t)(may_be_const != 0);
    const unsigned ch = (unsigned)((((uintptr_t)mt >> 4) ^ (((uintptr_t)key_ptr >> 2) * 2654435761u) ^ mbc) & (LB_GCL_CACHE - 1u));
    if (g_lb_gcl_cache[ch].epoch == g_lb_cache_epoch &&
        g_lb_gcl_cache[ch].mt == mt &&
        g_lb_gcl_cache[ch].key == key_ptr &&
        g_lb_gcl_cache[ch].flag == flag_ptr &&
        g_lb_gcl_cache[ch].mbc == mbc) {
        *ud_out = ud;
        return 1;
    }
    const Table *const mt0 = mt;
    Table *reg = hvalue(&G(L)->l_registry);
    TValue kv;
    setpvalue(&kv, (void *)key_ptr);
    const TValue *clsv = luaH_get(reg, &kv);
    if (!ttistable(clsv)) return 0;
    Table *cls = hvalue(clsv);
    setpvalue(&kv, (void *)flag_ptr);
    const TValue *fv = luaH_get(mt, &kv);
    if (!ttisboolean(fv)) return 0;
    /* lua_setfield goes through luaV_fastset or invalidateTMcache. Arm
     * every dependency even when this is the first (non-index) class check. */
    reg->flags |= LUA_TABLE_LB_REG_MONITORED;
    cls->flags |= LUA_TABLE_LB_MONITORED;
    const TValue *mc = luaH_getshortstr(mt, g_lb_const);
    const int is_const = ttisnil(mc);
    if (is_const) {
        if (!may_be_const) return 0;
        const TValue *cc = luaH_getshortstr(cls, g_lb_const);
        if (!ttistable(cc)) return 0;
        cls = hvalue(cc);
    }
    for (unsigned depth = 0; depth < 64u; ++depth) {
        mt->flags |= LUA_TABLE_LB_MONITORED;
        if (mt == cls) {
            g_lb_gcl_cache[ch].mt = mt0;
            g_lb_gcl_cache[ch].key = key_ptr;
            g_lb_gcl_cache[ch].flag = flag_ptr;
            g_lb_gcl_cache[ch].epoch = g_lb_cache_epoch;
            g_lb_gcl_cache[ch].mbc = mbc;
            *ud_out = ud;
            return 1;
        }
        const TValue *pv = luaH_getshortstr(mt, g_lb_parent);
        if (!ttistable(pv)) return 0;
        mt = hvalue(pv);
    }
    return 0;
}

/* Verify that mt0's __index metamethod is the exact active C function/closure. */
static inline int lb_tm_matches_ci(lua_State *L, Table *mt0) {
    const TValue *tm = fasttm(L, mt0, TM_INDEX);
    const TValue *fn = L->ci->func;
    if (!tm || ttype(tm) != ttype(fn)) return 0;
    if (ttislcf(fn)) return fvalue(tm) == fvalue(fn);
    if (ttisCclosure(fn)) return clCvalue(tm) == clCvalue(fn);
    return 0;
}

/* Verify that every userdata with metatable mt0 passes luabridge's class check
 * for registry[key_va] (may_be_const = 1), collecting all walked tables for
 * mutation monitoring. */
static int lb_mt_derives_from(lua_State *L, Table *mt0, uint32_t key_va,
                              Table **mon, unsigned *n_mon, unsigned max_mon) {
    if (!isaac_is_guest_va(key_va) || !isaac_is_guest_va(LB_CLASSFLAG_VA)) return 0;
    Table *reg = hvalue(&G(L)->l_registry);
    TValue kv;
    setpvalue(&kv, isaac_g(key_va));
    const TValue *clsv = luaH_get(reg, &kv);
    if (!ttistable(clsv)) return 0;
    Table *cls = hvalue(clsv);
    setpvalue(&kv, isaac_g(LB_CLASSFLAG_VA));
    const TValue *fv = luaH_get(mt0, &kv);
    if (!ttisboolean(fv)) return 0;
    const TValue *mc = luaH_getshortstr(mt0, g_lb_const);
    if (ttisnil(mc)) {
        const TValue *cc = luaH_getshortstr(cls, g_lb_const);
        if (!ttistable(cc)) return 0;
        if (*n_mon >= max_mon) return 0;
        mon[(*n_mon)++] = cls;
        cls = hvalue(cc);
    }
    Table *mt = mt0;
    for (unsigned depth = 0; depth < 64u; ++depth) {
        if (*n_mon >= max_mon) return 0;
        mon[(*n_mon)++] = mt;
        if (mt == cls) {
            reg->flags |= LUA_TABLE_LB_REG_MONITORED;
            return 1;
        }
        const TValue *pv = luaH_getshortstr(mt, g_lb_parent);
        if (!ttistable(pv)) return 0;
        mt = hvalue(pv);
    }
    return 0;
}

/* VM-level monitored userdata __index fastpath (called from lvm.c OP_GETTABLE
 * and OP_SELF BEFORE savepc/luaV_finishget). MUST NEVER allocate, trigger GC,
 * modify L->top, or longjmp. Returns 1 after writing *out on hit, else 0. */
int isaac_lua_vm_ud_index(lua_State *L, Udata *u, TString *key, TValue *out) {
    /* Only mode 1 populates this cache. Changing mode bumps the epoch. */
    if (__builtin_expect(g_lb_g != G(L), 0))
        return 0;
    Table *mt = u->metatable;
    const unsigned ch = lb_ix_hash(mt, key);
    if (__builtin_expect(g_lb_ix_cache[ch].epoch == g_lb_cache_epoch &&
                         g_lb_ix_cache[ch].mt == mt &&
                         g_lb_ix_cache[ch].key == key, 1)) {
        if (g_lb_ix_cache[ch].kind == LB_IX_VAL) {
            setobj2s(L, out, &g_lb_ix_cache[ch].val);
            return 1;
        }
        const uint8_t fp = g_lb_ix_cache[ch].fast_prop;
        if (fp != LB_FASTPROP_NONE && u->len >= 8u) {
            const uint32_t *ud = (const uint32_t *)getudatamem(u);
            const uint32_t self = ud[1];
            const uint32_t off = g_lb_ix_cache[ch].prop_off;
            const uint32_t addr = self + off;
            const uint32_t width = fp == LB_FASTPROP_BS_I64 ? 8u : fp == LB_FASTPROP_BOOL_U8 ? 1u : 4u;
            if (!self || addr < self || !isaac_is_guest_range(addr, width)) return 0;
            if (fp == LB_FASTPROP_BOOL_U8) {
                setbvalue(out, isaac_r8(addr) != 0u);
                return 1;
            }
            if (fp == LB_FASTPROP_VEC_F32) {
                float f;
                memcpy(&f, isaac_g(addr), sizeof f);
                setfltvalue(out, (lua_Number)f);
                return 1;
            }
            if (fp == LB_FASTPROP_I32) {
                int32_t v;
                memcpy(&v, isaac_g(addr), sizeof v);
                setivalue(out, (lua_Integer)v);
                return 1;
            }
            if (fp == LB_FASTPROP_U32) {
                uint32_t v;
                memcpy(&v, isaac_g(addr), sizeof v);
                setivalue(out, (lua_Integer)v);
                return 1;
            }
            if (fp == LB_FASTPROP_ENT_FC) {
                /* The cached displacement is 0x328. Both counters are live. */
                const uint32_t game = isaac_r32(0x00c71678u);
                if (!game || !isaac_is_guest_range(game, 0x264fcu)) return 0;
                setivalue(out, (lua_Integer)(int32_t)(isaac_r32(game + 0x264f8u) - isaac_r32(addr)));
                return 1;
            }
            if (fp == LB_FASTPROP_BS_I64) {
                int64_t v;
                memcpy(&v, isaac_g(addr), sizeof v);
                setivalue(out, (lua_Integer)v);
                return 1;
            }
        }
    }
    return 0;
}

static inline void lb_ix_monitor_and_store(Table *mt0, TString *ks, uint8_t kind,
                                           const TValue *val, lua_CFunction gfn, void *guv,
                                           uint8_t fast_prop, uint32_t prop_off,
                                           Table **mon, unsigned n_mon) {
    for (unsigned i = 0; i < n_mon; ++i)
        mon[i]->flags |= cast_byte(LUA_TABLE_LB_MONITORED);
    const unsigned ch = lb_ix_hash(mt0, ks);
    g_lb_ix_cache[ch].mt = mt0;
    g_lb_ix_cache[ch].key = ks;
    g_lb_ix_cache[ch].epoch = g_lb_cache_epoch;
    g_lb_ix_cache[ch].kind = kind;
    g_lb_ix_cache[ch].fast_prop = fast_prop;
    g_lb_ix_cache[ch].prop_off = prop_off;
    g_lb_ix_cache[ch].val = *val;
    g_lb_ix_cache[ch].gfn = gfn;
    g_lb_ix_cache[ch].guv = guv;
}

static inline void lb_ec_monitor_and_store(const Table *nm, const Table *mt0, const TString *ks,
                                           uint8_t kind, uint8_t was_ec,
                                           const TValue *val, lua_CFunction gfn, void *guv,
                                           Table **mon, unsigned n_mon) {
    for (unsigned i = 0; i < n_mon; ++i)
        mon[i]->flags |= cast_byte(LUA_TABLE_LB_MONITORED);
    const unsigned ch = lb_ec_hash(nm, mt0, ks);
    g_lb_ec_cache[ch].nm = nm;
    g_lb_ec_cache[ch].mt = mt0;
    g_lb_ec_cache[ch].key = ks;
    g_lb_ec_cache[ch].epoch = g_lb_cache_epoch;
    g_lb_ec_cache[ch].kind = kind;
    g_lb_ec_cache[ch].was_ec = was_ec;
    g_lb_ec_cache[ch].val = *val;
    g_lb_ec_cache[ch].gfn = gfn;
    g_lb_ec_cache[ch].guv = guv;
}

/* Direct read-only luabridge __index lookup (0x0085cd40), with optional extra
 * monitored table (EndClass newMeta) and auto-invalidated positive caching.
 * Returns 0=IX_DIRECT, 1=IX_GETTER, 2=IX_NIL, 3=IX_GUEST. */
static int isaac_lua_index_fast_ex(lua_State *L, Table *extra_mon,
                                   lua_CFunction *getter_fn, void **getter_uv0) {
    if (g_lb_g != G(L)) isaac_lua_keys_init(L);
    if (g_lb_g != G(L)) return 3;
    const CallInfo *ci = L->ci;
    const ptrdiff_t nargs = L->top - (ci->func + 1);
    if (nargs < 2 || L->stack_last - L->top < 2) return 3;
    const TValue *obj = ci->func + 1;
    const TValue *key = ci->func + 2;
    Table *mt;
    const int is_ud = ttisfulluserdata(obj);
    switch (ttnov(obj)) {
    case LUA_TUSERDATA: mt = uvalue(obj)->metatable; break;
    case LUA_TTABLE:    mt = hvalue(obj)->metatable; break;
    default:            mt = G(L)->mt[ttnov(obj)];   break;
    }
    if (!mt) return 3;
    const int is_shr = ttisshrstring(key);
    TString *const ks = is_shr ? tsvalue(key) : NULL;
    Table *const mt0 = mt;
    const int allow_cache = (is_ud && is_shr && isaac_lua_vm_cache_enabled());
    if (allow_cache && extra_mon == NULL) {
        const unsigned ec = lb_ec_hash(NULL, mt0, ks);
        if (g_lb_ec_cache[ec].epoch == g_lb_cache_epoch &&
            g_lb_ec_cache[ec].nm == NULL &&
            g_lb_ec_cache[ec].mt == mt0 &&
            g_lb_ec_cache[ec].key == ks) {
            ++g_lb_ec_hits;
            setobj2s(L, L->top, &g_lb_ec_cache[ec].val);
            L->top++;
            if (g_lb_ec_cache[ec].kind == LB_IX_GETTER) {
                if (getter_fn) *getter_fn = g_lb_ec_cache[ec].gfn;
                if (getter_uv0) *getter_uv0 = g_lb_ec_cache[ec].guv;
                return 1; /* IX_GETTER */
            }
            return 0; /* IX_DIRECT */
        }
    }
    Table *mon[24];
    unsigned n_mon = 0u;
    /* Luabridge uses raw lookups even on self-metatable classes. Only
     * EndClass's newMeta[k] can follow another __index. */
    int mon_ok = allow_cache;
    if (mon_ok && extra_mon) {
        if (extra_mon->metatable == NULL) mon[n_mon++] = extra_mon;
        else mon_ok = 0;
    }
    for (unsigned depth = 0; depth < 64u; ++depth) {
        if (mon_ok) {
            if (n_mon < 20u) mon[n_mon++] = mt;
            else mon_ok = 0;
        }
        const TValue *v = is_shr ? luaH_getshortstr(mt, ks) : luaH_get(mt, key);
        if (ttislcf(v) || ttisCclosure(v)) {
            if (mon_ok) {
                lb_ec_monitor_and_store(extra_mon, mt0, ks, LB_IX_VAL, 0u, v, NULL, NULL,
                                        mon, n_mon);
                if (lb_tm_matches_ci(L, mt0))
                    lb_ix_monitor_and_store(mt0, ks, LB_IX_VAL, v, NULL, NULL,
                                            LB_FASTPROP_NONE, 0u, mon, n_mon);
            }
            setobj2s(L, L->top, v);
            L->top++;
            return 0; /* IX_DIRECT */
        }
        if (!ttisnil(v)) return 3; /* "not a cfunction" */
        const TValue *pg = luaH_getshortstr(mt, g_lb_propget);
        if (!ttistable(pg)) return 3; /* "missing __propget table" */
        Table *pgt = hvalue(pg);
        if (mon_ok) {
            if (n_mon < 20u) mon[n_mon++] = pgt;
            else mon_ok = 0;
        }
        v = is_shr ? luaH_getshortstr(pgt, ks) : luaH_get(pgt, key);
        if (ttislcf(v) || ttisCclosure(v)) {
            lua_CFunction gfn = NULL;
            void *guv = NULL;
            if (ttislcf(v)) {
                gfn = fvalue(v);
            } else {
                CClosure *cl = clCvalue(v);
                gfn = cl->f;
                guv = (cl->nupvalues >= 1 && ttisfulluserdata(&cl->upvalue[0]) && uvalue(&cl->upvalue[0])->len >= 4u)
                      ? getudatamem(uvalue(&cl->upvalue[0])) : NULL;
            }
            if (getter_fn) *getter_fn = gfn;
            if (getter_uv0) *getter_uv0 = guv;
            if (mon_ok) {
                lb_ec_monitor_and_store(extra_mon, mt0, ks, LB_IX_GETTER, 0u, v, gfn, guv,
                                        mon, n_mon);
                if (lb_tm_matches_ci(L, mt0)) {
                    uint8_t fp = LB_FASTPROP_NONE;
                    uint32_t prop_off = 0u, cls_key = 0u;
                    isaac_lua_classify_getter(gfn, guv, &fp, &prop_off, &cls_key);
                    if (fp != LB_FASTPROP_NONE) {
                        unsigned saved_n = n_mon;
                        if (!lb_mt_derives_from(L, mt0, cls_key, mon, &n_mon, 24u)) {
                            n_mon = saved_n;
                            fp = LB_FASTPROP_NONE;
                        }
                    }
                    lb_ix_monitor_and_store(mt0, ks, LB_IX_GETTER, v, gfn, guv,
                                            fp, prop_off, mon, n_mon);
                }
            }
            setobj2s(L, L->top, v);
            L->top++;
            return 1; /* IX_GETTER */
        }
        if (!ttisnil(v)) return 3; /* "not a cfunction" */
        const TValue *par = luaH_getshortstr(mt, g_lb_parent);
        if (ttisnil(par)) {
            setnilvalue(L->top);
            L->top++;
            return 2; /* IX_NIL */
        }
        if (!ttistable(par)) return 3; /* "__parent is not a table" */
        mt = hvalue(par);
    }
    return 3;
}

int isaac_lua_index_fast(lua_State *L, lua_CFunction *getter_fn, void **getter_uv0) {
    return isaac_lua_index_fast_ex(L, NULL, getter_fn, getter_uv0);
}

/* Direct lookup in main.lua EndClass() newMeta table (upvalue 1 of
 * lb_endclass_index_native). Matches Lua's `newMeta[k] or oldIndex(self, k)`:
 * pushes the value and returns 1 when truthy (not nil/false), else 0. */
int isaac_lua_endclass_lookup(lua_State *L) {
    const CallInfo *ci = L->ci;
    if (!ttisCclosure(ci->func)) return 0;
    CClosure *cl = clCvalue(ci->func);
    if (cl->nupvalues < 1 || !ttistable(&cl->upvalue[0])) return 0;
    if (L->top - (ci->func + 1) < 2 || L->stack_last - L->top < 1) return 0;
    Table *t = hvalue(&cl->upvalue[0]);
    const TValue *key = ci->func + 2;
    const TValue *v = ttisshrstring(key) ? luaH_getshortstr(t, tsvalue(key)) : luaH_get(t, key);
    if (l_isfalse(v)) return 0;
    setobj2s(L, L->top, v);
    L->top++;
    return 1;
}

/* Combined EndClass + luabridge __index fastpath with unified (nm, mt, TString*)
 * and (mt, TString*) cache hit/population. Returns 0=IX_DIRECT, 1=IX_GETTER,
 * 2=IX_NIL, 3=IX_GUEST. Sets *was_endclass = 1 when served from newMeta. */
int isaac_lua_endclass_index_fast(lua_State *L, lua_CFunction *getter_fn,
                                  void **getter_uv0, int *was_endclass) {
    if (was_endclass) *was_endclass = 0;
    if (g_lb_g != G(L)) isaac_lua_keys_init(L);
    if (g_lb_g != G(L)) return 3;
    const CallInfo *ci = L->ci;
    if (!ttisCclosure(ci->func)) return 3;
    CClosure *cl = clCvalue(ci->func);
    if (cl->nupvalues < 1 || !ttistable(&cl->upvalue[0])) return 3;
    if (L->top - (ci->func + 1) < 2 || L->stack_last - L->top < 2) return 3;
    Table *nm = hvalue(&cl->upvalue[0]);
    if (nm->metatable != NULL) {
        /* newMeta[k] can run Lua and relocate the stack. Reacquire all
         * arguments in index_fast_ex if the result is false or nil. */
        lua_pushvalue(L, 2);
        lua_gettable(L, lua_upvalueindex(1));
        if (lua_toboolean(L, -1)) {
            if (was_endclass) *was_endclass = 1;
            return 0;
        }
        lua_pop(L, 1);
        return isaac_lua_index_fast_ex(L, nm, getter_fn, getter_uv0);
    }
    const TValue *obj = ci->func + 1;
    const TValue *key = ci->func + 2;
    const int is_ud = ttisfulluserdata(obj);
    const int is_shr = ttisshrstring(key);
    TString *const ks = is_shr ? tsvalue(key) : NULL;
    Table *mt0 = is_ud ? uvalue(obj)->metatable : NULL;
    if (mt0 && is_shr && isaac_lua_vm_cache_enabled()) {
        const unsigned ec = lb_ec_hash(nm, mt0, ks);
        if (g_lb_ec_cache[ec].epoch == g_lb_cache_epoch &&
            g_lb_ec_cache[ec].nm == nm &&
            g_lb_ec_cache[ec].mt == mt0 &&
            g_lb_ec_cache[ec].key == ks) {
            ++g_lb_ec_hits;
            setobj2s(L, L->top, &g_lb_ec_cache[ec].val);
            L->top++;
            if (g_lb_ec_cache[ec].kind == LB_IX_GETTER) {
                if (getter_fn) *getter_fn = g_lb_ec_cache[ec].gfn;
                if (getter_uv0) *getter_uv0 = g_lb_ec_cache[ec].guv;
                return 1; /* IX_GETTER */
            }
            if (was_endclass && g_lb_ec_cache[ec].was_ec) *was_endclass = 1;
            return 0; /* IX_DIRECT */
        }
    }
    const TValue *v = is_shr ? luaH_getshortstr(nm, ks) : luaH_get(nm, key);
    if (!l_isfalse(v)) {
        if (mt0 && is_shr && isaac_lua_vm_cache_enabled() && nm->metatable == NULL) {
            Table *ec_mon[2] = { nm, mt0 };
            lb_ec_monitor_and_store(nm, mt0, ks, LB_IX_VAL, 1u, v, NULL, NULL,
                                    ec_mon, 2u);
            if (lb_tm_matches_ci(L, mt0)) {
                lb_ix_monitor_and_store(mt0, ks, LB_IX_VAL, v, NULL, NULL,
                                        LB_FASTPROP_NONE, 0u, ec_mon, 2u);
            }
        }
        setobj2s(L, L->top, v);
        L->top++;
        if (was_endclass) *was_endclass = 1;
        return 0; /* IX_DIRECT */
    }
    return isaac_lua_index_fast_ex(L, nm, getter_fn, getter_uv0);
}

/* Direct read-only luabridge __newindex lookup (0x0085cf30).
 * Returns 1 with the setter pushed on top of L's stack; 0 to fall back to
 * the lifted function (missing metatable, non-table __propset, or missing
 * member error). */
int isaac_lua_newindex_fast(lua_State *L) {
    if (g_lb_g != G(L)) isaac_lua_keys_init(L);
    if (g_lb_g != G(L)) return 0;
    const CallInfo *ci = L->ci;
    const ptrdiff_t nargs = L->top - (ci->func + 1);
    if (nargs < 3 || L->stack_last - L->top < 3) return 0;
    const TValue *obj = ci->func + 1;
    const TValue *key = ci->func + 2;
    Table *mt;
    switch (ttnov(obj)) {
    case LUA_TUSERDATA: mt = uvalue(obj)->metatable; break;
    case LUA_TTABLE:    mt = hvalue(obj)->metatable; break;
    default:            mt = G(L)->mt[ttnov(obj)];   break;
    }
    if (!mt) return 0;
    const int is_shr = ttisshrstring(key);
    TString *const ks = is_shr ? tsvalue(key) : NULL;
    for (unsigned depth = 0; depth < 64u; ++depth) {
        const TValue *ps = luaH_getshortstr(mt, g_lb_propset);
        if (ttistable(ps)) {
            const TValue *v = is_shr ? luaH_getshortstr(hvalue(ps), ks) : luaH_get(hvalue(ps), key);
            if (!ttisnil(v)) {
                setobj2s(L, L->top, v);
                L->top++;
                return 1;
            }
        } else if (!ttisnil(ps)) {
            return 0; /* non-table __propset: let lifted path error as usual */
        }
        const TValue *par = luaH_getshortstr(mt, g_lb_parent);
        if (!ttistable(par)) return 0; /* nil -> "no member named '%s'" in lifted */
        mt = hvalue(par);
    }
    return 0;
}

/* Direct read-only luabridge static/namespace __index lookup (0x0085c810).
 * Unlike 0x0085cd40, returns ANY non-nil value found in mt (not only C
 * functions), calls C getters found in __propget, and returns __parent when it
 * is not a table (typically nil). Returns 0=IX_DIRECT, 1=IX_GETTER, 2=IX_NIL,
 * 3=IX_GUEST. */
int isaac_lua_index_static_fast(lua_State *L, lua_CFunction *getter_fn, void **getter_uv0) {
    if (g_lb_g != G(L)) isaac_lua_keys_init(L);
    if (g_lb_g != G(L)) return 3;
    const CallInfo *ci = L->ci;
    const ptrdiff_t nargs = L->top - (ci->func + 1);
    if (nargs < 2 || L->stack_last - L->top < 2) return 3;
    const TValue *obj = ci->func + 1;
    const TValue *key = ci->func + 2;
    Table *mt;
    switch (ttnov(obj)) {
    case LUA_TUSERDATA: mt = uvalue(obj)->metatable; break;
    case LUA_TTABLE:    mt = hvalue(obj)->metatable; break;
    default:            mt = G(L)->mt[ttnov(obj)];   break;
    }
    if (!mt) return 3;
    const int is_shr = ttisshrstring(key);
    TString *const ks = is_shr ? tsvalue(key) : NULL;
    for (unsigned depth = 0; depth < 64u; ++depth) {
        const TValue *v = is_shr ? luaH_getshortstr(mt, ks) : luaH_get(mt, key);
        if (!ttisnil(v)) {
            setobj2s(L, L->top, v);
            L->top++;
            return 0; /* IX_DIRECT */
        }
        const TValue *pg = luaH_getshortstr(mt, g_lb_propget);
        if (!ttistable(pg)) return 3;
        v = is_shr ? luaH_getshortstr(hvalue(pg), ks) : luaH_get(hvalue(pg), key);
        if (ttislcf(v) || ttisCclosure(v)) {
            if (getter_fn) {
                if (ttislcf(v)) {
                    *getter_fn = fvalue(v);
                    if (getter_uv0) *getter_uv0 = NULL;
                } else {
                    CClosure *cl = clCvalue(v);
                    *getter_fn = cl->f;
                    if (getter_uv0) {
                        *getter_uv0 = (cl->nupvalues >= 1 && ttisfulluserdata(&cl->upvalue[0]) && uvalue(&cl->upvalue[0])->len >= 4u)
                                      ? getudatamem(uvalue(&cl->upvalue[0])) : NULL;
                    }
                }
            }
            setobj2s(L, L->top, v);
            L->top++;
            return 1; /* IX_GETTER */
        }
        const TValue *par = luaH_getshortstr(mt, g_lb_parent);
        if (!ttistable(par)) {
            setobj2s(L, L->top, par);
            L->top++;
            return ttisnil(par) ? 2 : 0; /* IX_NIL or non-table parent value */
        }
        mt = hvalue(par);
    }
    return 3;
}

/* Fast userdata creation with registry[reg_key] metatable attached directly
 * (no finalizer mark when nofin != 0). Falls back to public API if needed. */
void *isaac_lua_new_ud_fast(lua_State *L, size_t sz, const void *reg_key, int nofin) {
    void *ud = lua_newuserdata(L, sz);
    Table *mt = NULL;
    const unsigned ch = (unsigned)((((uintptr_t)reg_key >> 2) * 2654435761u) & (LB_UDMT_CACHE - 1u));
    if (g_lb_g == G(L) &&
        g_lb_udmt_cache[ch].epoch == g_lb_cache_epoch &&
        g_lb_udmt_cache[ch].key == reg_key) {
        mt = g_lb_udmt_cache[ch].mt;
    } else {
        Table *reg = hvalue(&G(L)->l_registry);
        TValue kv;
        setpvalue(&kv, (void *)reg_key);
        const TValue *mtv = luaH_get(reg, &kv);
        if (ttistable(mtv)) {
            mt = hvalue(mtv);
            if (g_lb_g == G(L)) {
                reg->flags |= LUA_TABLE_LB_REG_MONITORED;
                g_lb_udmt_cache[ch].key = reg_key;
                g_lb_udmt_cache[ch].mt = mt;
                g_lb_udmt_cache[ch].epoch = g_lb_cache_epoch;
            }
        }
    }
    if (mt) {
        if (nofin) {
            Udata *u = uvalue(L->top - 1);
            u->metatable = mt;
            luaC_objbarrier(L, u, mt);
        } else {
            lua_rawgetp(L, LUA_REGISTRYINDEX, reg_key);
            lua_setmetatable(L, -2);
        }
    }
    return ud;
}

/* Round 114: lua_setmetatable(L, idx) for a full userdata with a table on top,
 * without marking the object for finalization: lapi.c lua_setmetatable's
 * LUA_TUSERDATA case less its luaC_checkfinalizer call (the index is read as
 * index2addr reads a stack index). For an object whose __gc would do nothing
 * (host_lua.c 1d): it is then collected like any other garbage, in the cycle
 * it dies in, with no finalizer call. 1 = done and the table popped; 0 = not
 * that case, nothing touched. */
int isaac_lua_setmetatable_nofin(lua_State *L, int idx) {
    CallInfo *ci = L->ci;
    TValue *obj;
    if (L->top - (ci->func + 1) < 1) return 0;
    if (idx > 0) {
        obj = ci->func + idx;
        if (obj >= L->top) return 0;
    } else if (idx < 0 && idx > LUA_REGISTRYINDEX && -idx <= L->top - (ci->func + 1)) {
        obj = L->top + idx;
    } else {
        return 0;
    }
    if (!ttisfulluserdata(obj) || !ttistable(L->top - 1)) return 0;
    Table *mt = hvalue(L->top - 1);
    uvalue(obj)->metatable = mt;
    luaC_objbarrier(L, uvalue(obj), mt);
    L->top--;
    return 1;
}
#endif
