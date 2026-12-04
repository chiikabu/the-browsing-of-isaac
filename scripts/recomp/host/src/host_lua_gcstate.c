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
#include <string.h>
#include "lua.h"
#include "lstate.h"
#include "lgc.h"
#include "lobject.h"
#include "lstring.h"
#include "ltable.h"

/* 1 = no cycle is in progress (the collector waits for its next one) */
int isaac_lua_gc_paused(lua_State *L) { return G(L)->gcstate == GCSpause; }

/* ---- pre-interned luabridge metadata keys per global_State --------------- */
static global_State *g_lb_g;
static TString *g_lb_propget;
static TString *g_lb_propset;
static TString *g_lb_parent;
static TString *g_lb_const;
static char g_lb_anchor_key;

/* Direct-mapped positive caches for luabridge class checks (mt -> derived from
 * registry[key]) and registry[key] -> Table* metatable lookups. Invalidated in
 * O(1) via epoch bump on lua_close, state change, lua_rawsetp, or metadata
 * lua_rawset. Positive-only caching keeps failure/error paths exact. */
#define LB_GCL_CACHE  256u
#define LB_UDMT_CACHE 64u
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

void isaac_lua_cache_invalidate(void) {
    if (++g_lb_cache_epoch == 0u) {
        memset(g_lb_gcl_cache, 0, sizeof g_lb_gcl_cache);
        memset(g_lb_udmt_cache, 0, sizeof g_lb_udmt_cache);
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
        mt = uvalue(o)->metatable;
        ud = getudatamem(uvalue(o));
    } else if (ttislightuserdata(o)) {
        mt = G(L)->mt[LUA_TLIGHTUSERDATA];
        ud = pvalue(o);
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
    const TValue *mc = luaH_getshortstr(mt, g_lb_const);
    const int is_const = ttisnil(mc);
    if (is_const) {
        if (!may_be_const) return 0;
        const TValue *cc = luaH_getshortstr(cls, g_lb_const);
        if (!ttistable(cc)) return 0;
        cls = hvalue(cc);
    }
    for (unsigned depth = 0; depth < 64u; ++depth) {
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

/* Direct read-only luabridge __index lookup (0x0085cd40).
 * Returns 0=IX_DIRECT, 1=IX_GETTER, 2=IX_NIL, 3=IX_GUEST.
 * On 0/1/2 pushes the resolved value onto L's stack (and on 1 also fills
 * *getter_fn / *getter_uv0 when non-NULL so direct native getters can bypass
 * lua_callk). On 3 leaves L's stack untouched. */
int isaac_lua_index_fast(lua_State *L, lua_CFunction *getter_fn, void **getter_uv0) {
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
        if (ttislcf(v) || ttisCclosure(v)) {
            setobj2s(L, L->top, v);
            L->top++;
            return 0; /* IX_DIRECT */
        }
        if (!ttisnil(v)) return 3; /* "not a cfunction" */
        const TValue *pg = luaH_getshortstr(mt, g_lb_propget);
        if (!ttistable(pg)) return 3; /* "missing __propget table" */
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
                        *getter_uv0 = (cl->nupvalues >= 1 && ttisfulluserdata(&cl->upvalue[0]))
                                      ? getudatamem(uvalue(&cl->upvalue[0])) : NULL;
                    }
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
                        *getter_uv0 = (cl->nupvalues >= 1 && ttisfulluserdata(&cl->upvalue[0]))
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
