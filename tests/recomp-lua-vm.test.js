import assert from 'node:assert/strict';
import { spawnSync } from 'node:child_process';
import { existsSync, mkdirSync, mkdtempSync, rmSync, writeFileSync } from 'node:fs';
import { join, resolve } from 'node:path';
import test from 'node:test';

// Recompile the host bindings against each real archive. The guest stub validates the actual
// cdecl/thiscall frames, including scratch returns and upvalue dispatch.
const build = String.raw`
import sys, subprocess
from pathlib import Path
sys.path.insert(0, 'scripts/recomp/host')
sys.path.insert(0, 'scripts/recomp/lift')
import build_selftest as b
import lua_build as lb
import build_boot as boot
out, sjlj = Path(sys.argv[1]), sys.argv[2]
lib = out.parent / sjlj / 'liblua.a'
assert boot.ensure_lua_archive(lib, b.EMCC, sjlj)
assert lb.lua_is_fresh(lib, lb.lua_inputs(b.EMCC, sjlj, b.LUA_SRC))
# Match the module shim's longjmp ABI and the current Lua allocator.
objs = [str(p if p.stem in ('host_shims_module', 'host_shims_heap') else b.BUILD / (p.stem + '.o'))
        for p in b.SOURCES
        if p.stem not in ('host_lua', 'host_lua_gcstate', 'host_rgon', 'selftest')]
subprocess.run([b.EMCC, *b.CFLAGS, '-Werror', '-I', str(b.HOST/'src'),
                *lb.sjlj_cflags(sjlj), str(out/'fixture.c'),
                str(b.HOST/'src/host_lua_gcstate.c'), str(b.HOST/'src/host_rgon.c'),
                *objs, str(lib), '-sNODE_HOST_ENV=1', *b.LDFLAGS,
                str(out/'vm44.cjs')], check=True)
`;

const fixture = String.raw`
// Inject failures at the allocator boundary and deterministic clock readings.
// All successful allocations still use the real guest heap.
#define isaac_guest_alloc fixture_alloc
#define emscripten_get_now fixture_now
#include "host_lua.c"
#undef emscripten_get_now
#undef isaac_guest_alloc
extern uint32_t isaac_guest_alloc(uint32_t);
static unsigned reject, ticks;
uint32_t fixture_alloc(uint32_t n) {
    if (reject) { --reject; return 0; }
    return isaac_guest_alloc(n);
}
double fixture_now(void) { return 0.4 * ticks++; }
#include <assert.h>
#include <malloc.h>
#include "lstate.h"
#include "lstring.h"

void isaac_rgon_push_bridge(lua_State *);
int isaac_rgon_hook_pre(int, CpuState *, void *);
void isaac_rgon_hook_post(int, CpuState *, void *);
uint32_t isaac_rgon_insn_hook(int, CpuState *, uint32_t, const uint32_t *);
int isaac_lua_vm_ud_index(lua_State *, Udata *, TString *, TValue *);
uint32_t isaac_lua_cache_epoch(void);
uint32_t isaac_lua_ec_cache_hits(void);
uint64_t isaac_heap_live(void);
int isaac_image_is_loaded(void) { return 1; }
int isaac_lifted_dispatch(uint32_t va, CpuState *cpu) { return 0; }
void isaac_guest_longjmp(CpuState *cpu) { abort(); }

static int fail_alloc;
static unsigned misses[25], requests[25];
static struct { void *ptr; size_t bytes; } tracked[64];
static unsigned pending, finalized;
static void *meter(void *ud, void *p, size_t old, size_t n) {
    if (fail_alloc && n && (!p || n > old)) return NULL;
    if (pending && p && !n) {
        for (unsigned i=0; i<64; ++i) if (tracked[i].ptr==p) {
            assert(old==tracked[i].bytes);
            tracked[i].ptr=NULL;
            --pending;
            break;
        }
    }
    uint32_t hits = g_lua_slab_hits;
    void *q = isaac_lua_alloc(ud, p, old, n);
    if (n && (!p || (old-1)/16 != (n-1)/16)) {
        unsigned i = n > 384 ? 24 : (n-1)/16;
        requests[i]++;
        misses[i] += hits == g_lua_slab_hits;
    }
    return q;
}
static int count_gc(lua_State *L) {
    assert(lua_isuserdata(L,1));
    ++finalized;
    return 0;
}
static void check_sweep(lua_State *L) {
    lua_gc(L,LUA_GCSTOP,0);
    for (unsigned i=0; i<64; ++i) {
        size_t size=i*i;
        lua_newuserdata(L,size);
        Udata *u=uvalue(L->top-1);
        tracked[i].ptr=u;
        tracked[i].bytes=sizeudata(u);
        ++pending;
        if (i%4==0) {
            lua_newtable(L);
            lua_pushcfunction(L,count_gc);
            lua_setfield(L,-2,"__gc");
            lua_setmetatable(L,-2);
        }
        lua_pop(L,1);
    }
    lua_gc(L,LUA_GCCOLLECT,0);
    assert(pending==16 && finalized==16);
    lua_gc(L,LUA_GCCOLLECT,0);
    assert(!pending && finalized==16);
    lua_gc(L,LUA_GCRESTART,0);
    puts("userdata sweep sizes and finalization PASS");
}

static void check_protected(lua_State *L) {
    CallInfo *ci=L->ci;
    unsigned short calls=L->nCcalls, depth=L->nny;
    ptrdiff_t ef=L->errfunc;
    struct lua_longjmp *jump=L->errorJmp;
    for (int pass=0;pass<16;++pass) {
        assert(luaL_loadstring(L,"local msg=... return 'handled:'..msg")==LUA_OK);
        assert(luaL_loadstring(L,"local x=17; saved=function() return x end; "
                                  "error('inner',0)")==LUA_OK);
        assert(lua_pcall(L,0,1,1)==LUA_ERRRUN);
        assert(lua_gettop(L)==2 && !strcmp(lua_tostring(L,-1),"handled:inner"));
        assert(L->ci==ci && L->nCcalls==calls && L->nny==depth && L->allowhook);
        assert(L->errfunc==ef && L->errorJmp==jump);
        lua_settop(L,0);
        assert(luaL_loadstring(L,"return saved()")==LUA_OK);
        assert(lua_pcall(L,0,LUA_MULTRET,0)==LUA_OK);
        assert(lua_gettop(L)==1 && lua_tointeger(L,1)==17);
        lua_pop(L,1);
    }
    lua_pushnil(L); lua_setglobal(L,"saved");
    assert(luaL_loadstring(L,"error('handler failed')")==LUA_OK);
    assert(luaL_loadstring(L,"error('original')")==LUA_OK);
    assert(lua_pcall(L,0,0,1)==LUA_ERRERR);
    assert(!strcmp(lua_tostring(L,-1),"error in error handling"));
    assert(L->ci==ci && L->nCcalls==calls && L->nny==depth && L->errfunc==ef);
    lua_settop(L,0);
    puts("protected recovery PASS");
}
static void hist(void) {
    printf("size/request/miss");
    for (int i=0; i<25; ++i)
        if (requests[i]) printf(" %d/%u/%u", (i+1)*16, requests[i], misses[i]);
    puts("");
}
static void new_class(lua_State *L, uint32_t key) {
    lua_newtable(L);
    lua_pushboolean(L, 1);
    lua_rawsetp(L, -2, isaac_g(ISAAC_LB_CLASSFLAG_VA));
    lua_pushvalue(L, -1);
    lua_setfield(L, -2, "__const");
    lua_pushcfunction(L, lb_index_native);
    lua_setfield(L, -2, "__index");
    lua_newtable(L);
    lua_pushvalue(L, -1);
    lua_setmetatable(L, -2);
    lua_setfield(L, -2, "__propget");
    /* beginClass (0x85d2c0) makes the class its own metatable. */
    lua_pushvalue(L, -1);
    lua_setmetatable(L, -2);
    lua_rawsetp(L, LUA_REGISTRYINDEX, isaac_g(key));
}
static int words(lua_State *L) {
    uint64_t lo,hi;
    assert(bs_read_at(L,1,0,&lo,&hi));
    lua_pushinteger(L,lo);
    lua_pushinteger(L,hi);
    return 2;
}
static int bits(lua_State *L) {
    bs_push(L,lua_tointeger(L,1),lua_tointeger(L,2));
    return 1;
}
static int shift(lua_State *L) {
    isaac_lua_native_set_mode((int)lua_tointeger(L,1));
    lua_pushvalue(L,4);  // original main.lua formula
    lua_pushcclosure(L,lua_toboolean(L,3) ? lb_bs_shl_native : lb_bs_shr_native,1);
    lua_pushvalue(L,2);
    lua_pushvalue(L,5);
    lua_call(L,2,1);
    assert(!g_main_bad);
    isaac_lua_native_set_mode(1);
    return 1;
}
static int grow(lua_State *L) {
    luaL_checkstack(L, 5000, "grow");
    lua_pushinteger(L,31);
    lua_pushinteger(L,32);
    return 2;
}
static int multret(lua_State *L) {
    int n = (int)luaL_checkinteger(L,1);
    if (n == 5) luaL_checkstack(L, 6000, "multret");
    for (int i=1;i<=n;i++) {
        if (i==2 || i==5) lua_pushnil(L);
        else lua_pushinteger(L,100+i);
    }
    return n;
}
static void check_calls(lua_State *L) {
    lua_pushcfunction(L,multret); lua_setglobal(L,"light");
    lua_pushinteger(L,1); lua_pushcclosure(L,multret,1); lua_setglobal(L,"closed");
    int status = luaL_dostring(L,
        "local function f(n) if n==0 then return elseif n==1 then return 101 "
        "elseif n==2 then return 101,nil elseif n==3 then return 101,nil,103 "
        "else return 101,nil,103,104,nil end end "
        "local function tail(fn,...) return fn(...) end "
        "local function g(...) return table.pack(...) end "
        "local function prefix(fn,n) return 17,fn(n) end "
        "for rep=1,12 do for _,fn in ipairs{f,light,closed} do "
        "for _,n in ipairs{0,1,2,3,5} do "
        "local x,y,z=g(fn(n)),g(tail(fn,n)),g(prefix(fn,n)) "
        "assert(x.n==n and y.n==n and z.n==n+1 and z[1]==17) "
        "for j=1,n do local v if j~=2 and j~=5 then v=100+j end "
        "assert(x[j]==v and y[j]==v and z[j+1]==v) end "
        "local a,b,c,d=fn(n) assert(a==x[1] and b==nil and c==x[3] and d==x[4]) "
        "end end end "
        "local t={key=13,29} function t:method() return self.key end "
        "for _,k in ipairs{'key',1,1.0} do local v=t[k] t[k]=v+1 end "
        "assert(t:method()==14 and t[1]==31) light,closed=nil");
    if (status) fprintf(stderr,"MULTRET: %s\n",lua_tostring(L,-1));
    assert(status==LUA_OK && lua_gettop(L)==0);
    puts("MULTRET PASS");
}
static int run_hook(lua_State *L, int slot, int insn) {
    CpuState s = {0};
    s.EAX = 17;
    s.ESP = ISAAC_STACK_TOP_VA - 4096u;
    uint32_t frame[4], to[] = {0};
    int top = lua_gettop(L);
    if (insn) assert(!isaac_rgon_insn_hook(slot,&s,0x401000u,to));
    else {
        assert(!isaac_rgon_hook_pre(slot,&s,frame));
        isaac_rgon_hook_post(slot,&s,frame);
        assert((int)frame[3] == LUA_NOREF);
    }
    assert(lua_gettop(L) == top);
    lua_pushinteger(L,s.EAX);
    return 1;
}
static int nested(lua_State *L) { return run_hook(L,191,0); }
static int outer(lua_State *L) { return run_hook(L,190,lua_toboolean(L,1)); }

static uint32_t game, eng, room, entries, objects;
static unsigned queries, methods;
static uint32_t arr, count, cached, answer, expected_self;
static lua_State *active;

void isaac_guest_call(uint32_t va, CpuState *cpu) {
    assert(isaac_r32(cpu->ESP) == 0);
    if (va == 0x41af60) {
        ++queries;
        assert(cpu->ECX == room + 0x1218);
        assert(isaac_r32(cpu->ESP+8) == 7);
        assert(isaac_r32(cpu->ESP+20) == 1);
        uint32_t out = isaac_r32(cpu->ESP+4);
        isaac_w32(out,cached);
        isaac_w32(out+4,arr);
        isaac_w32(out+12,count);
        return;
    }
    assert(cpu->ECX == expected_self);
    ++methods;
    if (va == 0x6b5e60) {
        uint32_t out = isaac_r32(cpu->ESP+4);
        uint32_t source = isaac_r32(cpu->ECX+0x408);
        lua_rawgeti(active,LUA_REGISTRYINDEX,isaac_r32(source+4));
        isaac_w32(out,isaac_va(active));
        isaac_w32(out+4,luaL_ref(active,LUA_REGISTRYINDEX));
        return;
    }
    assert(va == 0x401000);
    cpu->EAX = answer;
    const double st0 = -1.5;
    memcpy(cpu->ST0,&st0,sizeof st0);
}

static void push_object(lua_State *L, uint32_t key, uint32_t self) {
    uint32_t *u = lua_newuserdata(L,8);
    u[0] = 0xb753c8;
    u[1] = self;
    lua_rawgetp(L,LUA_REGISTRYINDEX,isaac_g(key));
    lua_setmetatable(L,-2);
}
static void check_object(lua_State *L, int idx, uint32_t key, uint32_t self) {
    if (!self) { assert(lua_isnil(L,idx)); return; }
    assert(lua_type(L,idx) == LUA_TUSERDATA && lua_rawlen(L,idx) == 8);
    uint32_t *u = lua_touserdata(L,idx);
    assert(u[0] == 0xb753c8 && u[1] == self);
    assert(lua_getmetatable(L,idx));
    lua_rawgetp(L,LUA_REGISTRYINDEX,isaac_g(key));
    assert(lua_rawequal(L,-1,-2));
    lua_pop(L,2);
}
static void set_layout(lua_State *L) {
    game = isaac_guest_alloc(0x200000);
    assert(game);
    memset(isaac_g(game),0,0x200000);
    eng = game+0x20000;
    room = game+0x21000;
    entries = game+0x24000;
    objects = game+0x30000;
    isaac_w32(0xc71690,eng);
    isaac_w32(eng+0x18,isaac_va(L));
    isaac_w32(0xc71678,game);
    isaac_w32(game+0x18300,room);
    isaac_w32(room+0x1218+0x44,entries);
    isaac_w32(room+0x1218+0x94,entries);
    for (unsigned i=0; i<4100; ++i) {
        uint32_t e = objects+i*0x180;
        isaac_w32(entries+i*4,e);
        isaac_w32(e+0x28,7);
        isaac_w32(e+0x2c,4);
        isaac_w32(e+0x30,2);
    }
    new_class(L,0xc8297a);
    isaac_w32(0xc7de78,0);
}
static void query(lua_State *L, int special, int cache, int oom, int filter) {
    lua_pushcfunction(L,lb_findbytype_native);
    lua_pushinteger(L,special ? 3 : 7);
    lua_pushinteger(L,special ? 206 : 4);
    lua_pushinteger(L,filter ? 2 : -1);
    lua_pushboolean(L,cache);
    lua_pushboolean(L,filter);
    fail_alloc = oom;
    int status = lua_pcall(L,5,1,0);
    fail_alloc = 0;
    assert(status == (oom ? LUA_ERRMEM : LUA_OK));
    if (oom) { lua_pop(L,1); return; }
    assert(lua_istable(L,-1));
    unsigned k = 0;
    for (unsigned i=0; i<count; i++) {
        if (filter && (i == 3 || (!special && i < 5))) continue;
        lua_rawgeti(L,-1,++k);
        check_object(L,-1,0xc8297a,objects+i*0x180);
        lua_pop(L,1);
    }
    assert(lua_rawlen(L,-1) == k);
    lua_pop(L,1);
}
static void check_lists(lua_State *L) {
    const unsigned ns[] = {0,1,255,256,257,2048,4096};
    for (unsigned i=0;i<sizeof ns/sizeof *ns;i++) {
        count = ns[i];
        isaac_w32(room+0x1218+0x4c,count);
        isaac_w32(room+0x1218+0x9c,count);
        query(L,0,0,0,0);
        query(L,1,1,0,0);
        assert(!queries);
    }
    isaac_w32(objects+0x28,9);
    isaac_w32(objects+0x180+0x2c,5);
    isaac_w32(objects+2*0x180+0x16c,0x4000);
    isaac_w32(objects+3*0x180+0x30,3);
    isaac_w32(objects+4*0x180+0x168,0x20000000);
    query(L,0,0,0,1);
    query(L,1,1,0,1);
    assert(!queries);

    // Special-list wildcard is exactly -1. Negative -2 is a real filter.
    lua_pushcfunction(L,lb_findbytype_native);
    lua_pushinteger(L,3); lua_pushinteger(L,206); lua_pushinteger(L,-2);
    lua_call(L,3,1);
    assert(lua_rawlen(L,-1)==0 && !queries);
    lua_pop(L,1);

    const uint32_t lens[] = {0,1,256,257,4097};
    for (unsigned i=0;i<sizeof lens/sizeof *lens;i++)
    for (cached=0;cached<=1;cached++)
    for (int oom=0;oom<=1;oom++) {
        count = lens[i];
        const uint32_t size = 4+4*count;
        arr = isaac_guest_alloc(size)+4;
        isaac_w32(arr-4,size);
        memcpy(isaac_g(arr),isaac_g(entries),4*count);
        uint32_t ctr = i%2 ? eng+0x30 : 0xc7f618;
        isaac_w32(0xc7de78,i%2 ? eng : 0);
        uint64_t before = 0x100000003ull + size, after;
        memcpy(isaac_g(ctr),&before,8);
        unsigned q = queries;
        const size_t live_before = mallinfo().uordblks;
        query(L,0,1,oom,0);
        if (oom) assert((size_t)mallinfo().uordblks == live_before);
        assert(queries == q+1);
        memcpy(&after,isaac_g(ctr),8);
        assert(after == before - (cached ? 0 : size));
        if (cached) {
            assert(isaac_r32(arr-4)==size && !memcmp(isaac_g(arr),isaac_g(entries),count*4));
            isaac_guest_free(arr-4);
        }
    }
    isaac_w32(0xc7de78,0);
    count = arr = cached = 0;
    query(L,0,1,0,0);
    assert(lua_gettop(L)==0);
    puts("FindByType snapshots PASS");
}

static int constant(lua_State *L) { lua_pushinteger(L,81); return 1; }
static void property(lua_State *L, uint32_t key, lua_CFunction getter, uint32_t off) {
    lua_rawgetp(L,LUA_REGISTRYINDEX,isaac_g(key));
    lua_getfield(L,-1,"__propget");
    *(uint32_t*)lua_newuserdata(L,4) = off;
    lua_pushcclosure(L,getter,1);
    lua_setfield(L,-2,"value");
    lua_pop(L,2);
}

static void check_registry(lua_State *L) {
    const uint32_t key = 0xc8297a;
    lua_gc(L,LUA_GCSTOP,0);
    new_class(L,key);
    property(L,key,lb_thunk_89de30_native,0x4073c0);
    push_object(L,key,objects);
    lua_pushvalue(L,1); lua_setglobal(L,"obj");
    lua_pushliteral(L,"value");
    Udata *u = uvalue(L->top-2);
    TString *ks = tsvalue(L->top-1);
    TValue result;
    lua_getmetatable(L,1);
    lua_pushvalue(L,-1); lua_setglobal(L,"mt");
    lua_newtable(L);
    lua_pushvalue(L,-1); lua_setglobal(L,"nm");
    lua_pushcclosure(L,lb_endclass_index_native,1);
    lua_setfield(L,-2,"__index");
    lua_pop(L,1);
    lua_pushvalue(L,LUA_REGISTRYINDEX); lua_setglobal(L,"reg");
    lua_pushlightuserdata(L,isaac_g(key)); lua_setglobal(L,"classkey");
    lua_pushlightuserdata(L,isaac_g(key+1000)); lua_setglobal(L,"extra");
    isaac_w32(objects+4,41);
    assert(luaL_dostring(L,"assert(getmetatable(mt)==mt and obj.value==41)")==LUA_OK);
    assert(isaac_lua_vm_ud_index(L,u,ks,&result) && ivalue(&result)==41);
    uint32_t epoch = isaac_lua_cache_epoch(), hits = isaac_lua_ec_cache_hits();
    int refs[1024];
    for (int i=0;i<1024;i++) {
        lua_pushboolean(L,1);
        refs[i]=luaL_ref(L,LUA_REGISTRYINDEX);
    }
    for (int i=1023;i>=0;i--) luaL_unref(L,LUA_REGISTRYINDEX,refs[i]);
    lua_rawgeti(L,LUA_REGISTRYINDEX,1); lua_seti(L,LUA_REGISTRYINDEX,1);
    assert(luaL_dostring(L,"reg[1]=reg[1] reg.note=1 rawset(reg,'note',2)")==LUA_OK);
    lua_pushinteger(L,3); lua_setfield(L,LUA_REGISTRYINDEX,"note");
    assert(isaac_lua_cache_epoch()==epoch);
    isaac_w32(objects+4,42);
    assert(isaac_lua_vm_ud_index(L,u,ks,&result) && ivalue(&result)==42);
    lua_getfield(L,1,"value"); /* C API enters the closure, hitting EC. */
    assert(lua_tointeger(L,-1)==42 && isaac_lua_ec_cache_hits()==hits+1);
    lua_pop(L,1);
    unsigned calls = g_ix_n[IX_GETTER];
    assert(luaL_dostring(L,"assert(obj.value==42)")==LUA_OK && g_ix_n[IX_GETTER]==calls);

    /* Mutate the getter itself, without a class-table write. A failed
     * index and an ordinary Lua closure must leave the epoch alone. */
    lua_getglobal(L,"mt"); lua_getfield(L,-1,"__propget"); lua_getfield(L,-1,"value");
    assert(lua_iscfunction(L,-1));
    epoch=isaac_lua_cache_epoch();
    lua_pushnil(L);
    assert(!lua_setupvalue(L,-2,2));
    lua_pop(L,1);
    assert(luaL_dostring(L,"local x=1 local f=function() return x end "
                           "debug.setupvalue(f,1,2) assert(f()==2)")==LUA_OK);
    assert(isaac_lua_cache_epoch()==epoch);
    isaac_w32(objects,87);
    for (int j=0;j<2;j++) {
        *(uint32_t*)lua_newuserdata(L,4)=j ? 0x4073c0 : 0x40c3a0;
        assert(lua_setupvalue(L,-2,1));
        assert(isaac_lua_cache_epoch()==++epoch);
        assert(!isaac_lua_vm_ud_index(L,u,ks,&result));
        assert(luaL_dostring(L,"return obj.value")==LUA_OK);
        assert(lua_tointeger(L,-1)==(j ? 42 : 87));
        lua_pop(L,1);
        assert(isaac_lua_vm_ud_index(L,u,ks,&result) && ivalue(&result)==(j ? 42 : 87));
    }
    lua_pop(L,3);
    puts("getter upvalue replacement PASS");

    /* Re-arm both caches between writes. Exercise an existing key, a new
     * key, a nil slot and a non-nil overwrite through the VM. */
    const char *writes[] = {
        "rawset(reg,classkey,mt)", "reg[extra]=1", "reg[extra]=nil",
        "reg[extra]=2", "reg[classkey]=mt", "rawset(mt,'new',true)",
        "mt.new=false", "mt.__propget.value=mt.__propget.value",
        "setmetatable(nm,{__index={value=73}})"
    };
    for (unsigned i=0;i<sizeof writes/sizeof *writes;i++) {
        assert(isaac_lua_vm_ud_index(L,u,ks,&result));
        epoch = isaac_lua_cache_epoch();
        assert(luaL_dostring(L,writes[i])==LUA_OK);
        assert(isaac_lua_cache_epoch()==epoch+1);
        assert(!isaac_lua_vm_ud_index(L,u,ks,&result));
        if (i+1 < sizeof writes/sizeof *writes)
            assert(luaL_dostring(L,"assert(obj.value==42)")==LUA_OK);
    }
    assert(luaL_dostring(L,"assert(obj.value==73) getmetatable(nm).__index.value=74 "
                           "assert(obj.value==74) setmetatable(nm,nil)")==LUA_OK);
    assert(!isaac_lua_vm_ud_index(L,u,ks,&result));
    assert(luaL_dostring(L,"assert(obj.value==42)")==LUA_OK);
    /* lua_settable and rawsetp also go through the key monitor. */
    epoch=isaac_lua_cache_epoch();
    lua_pushlightuserdata(L,isaac_g(key));
    lua_getmetatable(L,1);
    lua_settable(L,LUA_REGISTRYINDEX);
    assert(isaac_lua_cache_epoch()==epoch+1 && !isaac_lua_vm_ud_index(L,u,ks,&result));
    isaac_lua_new_ud_fast(L,8,isaac_g(key),1);
    assert(uvalue(L->top-1)->metatable==u->metatable);
    lua_pop(L,1);
    epoch=isaac_lua_cache_epoch();
    lua_pushboolean(L,1);
    luaL_unref(L,LUA_REGISTRYINDEX,luaL_ref(L,LUA_REGISTRYINDEX));
    assert(isaac_lua_cache_epoch()==epoch);
    lua_pushnil(L); lua_rawsetp(L,LUA_REGISTRYINDEX,isaac_g(key));
    assert(isaac_lua_cache_epoch()==epoch+1);
    isaac_lua_new_ud_fast(L,8,isaac_g(key),1);
    assert(uvalue(L->top-1)->metatable==NULL);
    lua_pop(L,1);
    lua_getmetatable(L,1); lua_rawsetp(L,LUA_REGISTRYINDEX,isaac_g(key));
    lua_gc(L,LUA_GCCOLLECT,0);
    assert(luaL_dostring(L,"setmetatable(mt.__propget,{__mode='v'}) assert(obj.value==42)")==LUA_OK);
    assert(isaac_lua_vm_ud_index(L,u,ks,&result));
    lua_gc(L,LUA_GCCOLLECT,0);
    assert(!isaac_lua_vm_ud_index(L,u,ks,&result));
    assert(luaL_dostring(L,"assert(obj.value==nil) reg[extra]=nil reg.note=nil "
                           "obj,mt,nm,reg,classkey,extra=nil")==LUA_OK);
    lua_settop(L,0);
    lua_gc(L,LUA_GCRESTART,0);
    puts("registry and self-metatable caches PASS");
}

static void check_cache(lua_State *L) {
    const uint32_t keys[] = {0xc82980,0xc829e3,0xc8299b};
    const lua_CFunction getters[] = {lb_prop_vec_f32_native,lb_prop_c829e3_i32_native,lb_prop_bs_i64_native};
    for (unsigned i=0;i<3;i++) {
        uint32_t key = keys[i], off = 8;
        new_class(L,key);
        property(L,key,getters[i],off);
        push_object(L,key,objects);
        uint32_t *ud = lua_touserdata(L,1);
        lua_pushvalue(L,1);
        lua_setglobal(L,"obj");
        uint64_t bits = i ? 0xfedcba9880000001ull : 0x3fc00000;
        memcpy(isaac_g(objects+off),&bits,8);
        assert(luaL_dostring(L,"return obj.value, obj.value") == LUA_OK);
        if (!i) assert(lua_tonumber(L,-1)==1.5);
        else assert(lua_tointeger(L,-1)==(i==1 ? -2147483647LL : (int64_t)bits));
        lua_settop(L,1);
        lua_pushliteral(L,"value");
        Udata *u = uvalue(L->top-2);
        TString *ks = tsvalue(L->top-1);
        TValue result;
        assert(isaac_lua_vm_ud_index(L,u,ks,&result));
        lua_newtable(L);
        lua_pushinteger(L,1); lua_setfield(L,-2,"ordinary");
        lua_pushinteger(L,2); lua_setfield(L,-2,"ordinary");
        lua_pop(L,1);
        assert(isaac_lua_vm_ud_index(L,u,ks,&result));
        ud[1] = 0xfffffffcu;
        assert(!isaac_lua_vm_ud_index(L,u,ks,&result));
        uint32_t split = ISAAC_GUEST_LIMIT_VA;
        assert(!g_isaac_ovf_n);
        g_isaac_ovf[0][0] = split; g_isaac_ovf[0][1] = 32; g_isaac_ovf_n = 1;
        ud[1] = split-off-2;
        assert(!isaac_lua_vm_ud_index(L,u,ks,&result));
        g_isaac_ovf_n = 0;
        ud[1] = objects;
        lua_getmetatable(L,1);
        lua_getfield(L,-1,"__propget");
        lua_pushcfunction(L,constant); lua_setfield(L,-2,"value");
        lua_pop(L,2);
        assert(!isaac_lua_vm_ud_index(L,u,ks,&result));
        assert(luaL_dostring(L,"assert(obj.value == 81)") == LUA_OK);
        lua_settop(L,0);
    }
    new_class(L,0xc829c8);
    new_class(L,0xc82a04);
    new_class(L,0xc82a01);
    const uint32_t off = 8;
    push_object(L,0xc8299b,0xfffffffcu);
    assert(!impl_prop_bs_i64(L,&off));
    lua_settop(L,0);
    push_object(L,0xc829c8,0xfffffffcu);
    assert(!impl_prop_player_bs(L,&off));
    lua_settop(L,0);
    push_object(L,0xc82a04,0xfffffffcu);
    assert(!impl_prop_c82a04_ptr_a00(L,&off));
    lua_settop(L,0);
    push_object(L,0xc82a01,0xfffffffcu);
    assert(!impl_prop_c82a01_stdstr(L,&off));
    lua_settop(L,0);

    /* A positive class check alone must monitor all parent tables. */
    new_class(L,0xc82980);
    push_object(L,0xc82980,objects);
    lua_getmetatable(L,1);
    lua_rawgetp(L,LUA_REGISTRYINDEX,isaac_g(0xc829c8));
    lua_setfield(L,-2,"__parent");
    uint32_t self;
    assert(lb_get_self(L,0xc829c8,1,&self) && self==objects);
    lua_pushnil(L); lua_setfield(L,-2,"__parent");
    assert(!lb_get_self(L,0xc829c8,1,&self));
    assert(lb_get_self(L,0xc82980,1,&self));
    new_class(L,0xc82980);
    assert(!lb_get_self(L,0xc82980,1,&self));
    lua_settop(L,0);
    // A previously absent derived field shadows an inherited property.
    new_class(L,0xc82980);
    new_class(L,0xc829c8);
    property(L,0xc82980,lb_prop_vec_f32_native,8);
    push_object(L,0xc829c8,objects);
    lua_pushvalue(L,1); lua_setglobal(L,"obj");
    lua_getmetatable(L,1);
    lua_rawgetp(L,LUA_REGISTRYINDEX,isaac_g(0xc82980));
    lua_setfield(L,-2,"__parent");
    assert(luaL_dostring(L,"return obj.value")==LUA_OK);
    lua_pop(L,1);
    lua_getfield(L,-1,"__propget");
    lua_pushcfunction(L,constant); lua_setfield(L,-2,"value");
    assert(luaL_dostring(L,"assert(obj.value==81)")==LUA_OK);
    lua_settop(L,0);
    puts("userdata bounds and cache PASS");
}

/* Independent reference shapes for the single-call verifier. */
static const struct { uint32_t va, key, cnst, ret; } ptrs[] = {
    {0x8ac850,0xc8297a,0,0xc8298f}, {0x8b8370,0xc82a13,0,0xc82a0a},
    {0x8b5aa0,0xc82a0a,0,0xc82a03}, {0x8ae040,0xc829c8,0,0xc829b9},
    {0x89c650,0xc829c8,1,0xc8297f}, {0x8afd70,0xc829c8,0,0xc829c8},
    {0x8b0f80,0xc829d7,0,0xc8297a}, {0x8b47c0,0xc82a07,1,0xc8297f},
    {0x8b88e0,0xc82a13,0,0xc82978}, {0x8b8980,0xc82a13,0,0xc82a0d}
};
static unsigned lifted;
static int original(lua_State *L, uint32_t va, unsigned slot) {
    ++lifted;
    if (va == 0x8707b0) { lua_newtable(L); return 1; }
    if (va == 0x86ef50) {
        lua_pushvalue(L,1);
        int ref = luaL_ref(L,LUA_REGISTRYINDEX);
        int n = 0;
        if (isaac_r32(0xc71678) && count) {
            uint32_t i = 0;
            if (ref != LUA_REFNIL) {
                lua_rawgeti(L,LUA_REGISTRYINDEX,ref);
                i = (uint32_t)luaL_checkinteger(L,lua_gettop(L));
                lua_pop(L,1);
            }
            uint32_t ptr = isaac_r32(entries+(i<count ? i : 0)*4);
            if (ptr) push_object(L,0xc829c8,ptr); else lua_pushnil(L);
            n = 1;
        }
        luaL_unref(L,LUA_REGISTRYINDEX,ref);
        return n;
    }
    if (va == 0x89dc90) lua_pushboolean(L,(uint8_t)answer);
    else if (va == 0x899710 || va == 0x89de90 || va == 0x89c460)
        lua_pushinteger(L,(int32_t)answer);
    else if (va == 0x89de30 || va == 0x89bf10) lua_pushinteger(L,answer);
    else if (va == 0x89f590) {
        float n;
        memcpy(&n,&answer,4);
        lua_pushnumber(L,n);
    }
    else if (va == 0x89d760 || va == 0x89bac0) {
        if (answer) push_object(L,va==0x89d760 ? 0xc8297a : 0xc829c8,answer);
        else lua_pushnil(L);
    }
    else if (va == 0x8ab750) lua_rawgeti(L,LUA_REGISTRYINDEX,isaac_r32(eng+0x84));
    else {
        for (unsigned i=0; i<10; i++) if (va == ptrs[i].va) {
            if (answer) push_object(L,ptrs[i].ret,answer); else lua_pushnil(L);
            return 1;
        }
        abort();
    }
    return 1;
}
static void call_method(lua_State *L,uint32_t va,uint32_t key,uint32_t fn,int is_const) {
    lua_CFunction f = native_thunk_for(va);
    assert(f);
    *(uint32_t*)lua_newuserdata(L,4) = fn;
    lua_pushcclosure(L,f,1);
    push_object(L,key,expected_self);
    if (is_const) {
        lua_getmetatable(L,-1);
        lua_newtable(L);
        lua_pushboolean(L,1);
        lua_rawsetp(L,-2,isaac_g(ISAAC_LB_CLASSFLAG_VA));
        lua_pushvalue(L,-1);
        lua_setfield(L,-3,"__const");
        lua_setmetatable(L,-3);
        lua_pop(L,1);
    }
    lua_call(L,1,1);
}
static void check_methods(lua_State *L) {
    expected_self = objects;
    isaac_lua_native_set_guest(original);
    const uint32_t fns[] = {0x435dd0,0x4361c0,0x424530,0x4178e0,0x42a340,0x753930};
    const uint32_t deltas[] = {0x48,0x1508,0,0x1da04,0x1bb84,0x164c};
    lua_newtable(L);
    int ref = luaL_ref(L,LUA_REGISTRYINDEX);
    isaac_w32(expected_self+0x408,eng+0x80);
    isaac_w32(eng+0x80,isaac_va(L));
    isaac_w32(eng+0x84,ref);
    for (int mode=0;mode<=2;mode++) {
        isaac_lua_native_set_mode(mode);
        unsigned checked = g_lbt_checked;
        for (unsigned i=0;i<10;i++) {
            uint32_t va = ptrs[i].va;
            new_class(L,ptrs[i].key);
            new_class(L,ptrs[i].ret);
            for (int off=0;off<3;off++) {
                uint8_t *p = isaac_g(va+(off==0 ? 0x1d : off==1 ? 0x48 : 0x5a));
                *p ^= 1;
                assert(!native_thunk_for(va));
                *p ^= 1;
            }
            for (int j=0;j<2;j++) {
                answer = j ? objects+128 : 0;
                unsigned before = lifted+methods;
                call_method(L,va,ptrs[i].key,0x401000,0);
                assert(lifted+methods==before+1);
                check_object(L,-1,ptrs[i].ret,answer);
                lua_pop(L,1);
            }
            if (mode==1) {
                unsigned before = lifted;
                call_method(L,va,ptrs[i].key,0x401000,1);
                assert(lifted == before+!ptrs[i].cnst);
                lua_pop(L,1);
            }
        }
        new_class(L,0xc8297a);
        new_class(L,0xc82a0a);
        for (unsigned i=0;i<6;i++) {
            answer = expected_self+deltas[i];
            unsigned calls = methods;
            call_method(L,0x8ac850,0xc8297a,fns[i],0);
            assert(methods==calls);
            check_object(L,-1,0xc8298f,answer);
            lua_pop(L,1);
        }
        const uint32_t values[] = {0x100,0x1ff,0xffffffff,0x80000000};
        for (unsigned i=0;i<4;i++) {
            answer = values[i];
            unsigned before = methods+lifted;
            call_method(L,0x89dc90,0xc8297a,0x401000,0);
            assert(lua_isboolean(L,-1) && lua_toboolean(L,-1)==(int)(i==1 || i==2));
            lua_pop(L,1);
            call_method(L,0x899710,0xc82a0a,0x401000,0);
            assert(lua_isinteger(L,-1) && lua_tointeger(L,-1)==(int32_t)answer);
            lua_pop(L,1);
            assert(methods+lifted==before+2);
        }
        unsigned before = methods+lifted;
        call_method(L,0x8ab750,0xc8297a,0x6b5e60,0);
        lua_rawgeti(L,LUA_REGISTRYINDEX,ref);
        assert(lua_istable(L,-1) && lua_rawequal(L,-1,-2) && methods+lifted==before+1);
        lua_pop(L,2);
        if (mode==1) {
            lua_rawgeti(L,LUA_REGISTRYINDEX,0);
            assert(lua_isinteger(L,-1) && lua_tointeger(L,-1)!=ref);
            lua_pop(L,1);
        }
        const uint32_t leaves[][2] = {
            {0x417480,0x171},
            {0x85dca0,0x148},
            {0x665a80,0x190},
            {0x417460,0x172},
            {0x417470,0x173},
            {0x5b1580,0x3b0},
            {0x5b16d0,0x18308},
            {0x4360e0,0x18304},
            {0x56ff80,0x182cc},
            {0x505c70,0x182d0},
            {0x4d3380,0x18314},
            {0x4b70b0,0x1831c},
            {0x6ef880,0x18318},
            {0x5cd680,0x18328},
            {0x4073c0,0x4},
        };
        for (unsigned i=0;i<15;i++) {
            uint32_t va = i<6 ? 0x89dc90 : 0x899710;
            uint32_t key = i<6 ? 0xc8297a : 0xc82a0a;
            uint32_t fn = leaves[i][0], addr = objects+leaves[i][1];
            answer = 0x80000001;
            memcpy(isaac_g(addr),&answer,4);
            unsigned calls = methods;
            call_method(L,va,key,fn,0);
            assert(methods==calls);
            if (i<6) assert(lua_isboolean(L,-1) && lua_toboolean(L,-1));
            else assert(lua_isinteger(L,-1) && lua_tointeger(L,-1)==-2147483647LL);
            lua_pop(L,1);
            if (mode==1) {
                property(L,key,native_thunk_for(va),fn);
                push_object(L,key,objects);
                lua_pushvalue(L,1); lua_setglobal(L,"obj");
                assert(luaL_dostring(L,"return obj.value")==LUA_OK);
                lua_pop(L,1);
                lua_pushliteral(L,"value");
                TValue result;
                answer = 0x12345600;
                memcpy(isaac_g(addr),&answer,4);
                assert(isaac_lua_vm_ud_index(L,uvalue(L->top-2),tsvalue(L->top-1),&result));
                if (i<6) assert(ttisboolean(&result) && !bvalue(&result));
                else assert(ttisinteger(&result) && ivalue(&result)==answer);
                lua_settop(L,0);
            }
        }
        if (mode==2) assert(g_lbt_checked==checked+50 && !g_lbt_bad);
    }
    luaL_unref(L,LUA_REGISTRYINDEX,ref);
    assert(lua_native_mode()==2);
    count = arr = cached = 0;
    unsigned old_queries = queries, old_lifted = lifted;
    query(L,0,1,0,0);
    assert(lifted==old_lifted+1 && queries==old_queries);
    puts("single-call bindings PASS");
}
static void check_decoder(lua_State *L) {
    /* The PE registers this entry even though the inferred function starts
     * at 0x456720. Lookup must use the upvalue's exact address. */
    assert(lb_decode_mov_eax_ecx_disp(0x456740)==0x73c);
    const uint32_t fn = 0x401000;
    uint8_t *p = isaac_g(fn), saved[18];
    memcpy(saved,p,sizeof saved);
    uint32_t (*decoders[])(uint32_t) = {
        lb_decode_mov_eax_ecx_disp, lb_decode_fld_ecx_disp, lb_decode_mov_al_ecx_disp
    };
    const uint8_t op[] = {0x8b,0xd9,0x8a};
    for (unsigned i=0;i<3;i++) {
        p[0]=op[i]; p[1]=0x01; p[2]=0xc3;
        assert(decoders[i](fn)==0 && decoders[(i+1)%3](fn)==UINT32_MAX);
        p[1]=0x41; p[2]=0x7f; p[3]=0xc3;
        assert(decoders[i](fn)==127);
        p[2]=0x80;
        assert(decoders[i](fn)==UINT32_MAX);
        p[1]=0x81; p[2]=0xff; p[3]=0xff; p[4]=0x0f; p[5]=0; p[6]=0xc3;
        assert(decoders[i](fn)==0xfffff);
        p[4]=0x10; p[2]=p[3]=0;
        assert(decoders[i](fn)==UINT32_MAX);
        p[4]=0; p[6]=0xc2;
        assert(decoders[i](fn)==UINT32_MAX);
        p[1]=0x82; p[6]=0xc3;
        assert(decoders[i](fn)==UINT32_MAX);
        assert(decoders[i](ISAAC_IMAGE_END-2)==UINT32_MAX);
        assert(decoders[i](0xfffffffcu)==UINT32_MAX);
    }
    const uint8_t fc[] = {0xa1,0x78,0x16,0xc7,0,0x8b,0x80,0xf8,0x64,2,0,0x2b,0x81,0x28,3,0,0,0xc3};
    memcpy(p,fc,sizeof fc);
    assert(lb_is_entity_framecount(fn) && lb_is_entity_framecount(0x6a9c10));
    for (unsigned i=0;i<sizeof fc;i++) {
        p[i]^=1;
        assert(!lb_is_entity_framecount(fn));
        p[i]^=1;
    }
    uint8_t kind;
    uint32_t off,cls;
    isaac_lua_classify_getter(lb_thunk_89c460_native,&fn,&kind,&off,&cls);
    assert(!kind && !off && !cls); /* wrong receiver class for FrameCount */
    p[0]=0x8b; p[1]=0x41; p[2]=8; p[3]=0x40; p[4]=0xc3;
    isaac_lua_classify_getter(lb_thunk_89de30_native,&fn,&kind,&off,&cls);
    assert(!kind && !off && !cls);
    unsigned before=methods;
    answer=0x87654321;
    push_object(L,0xc8297a,objects);
    assert(impl_thunk_89de30(L,&fn) && methods==before+1 && lua_tointeger(L,-1)==answer);
    lua_settop(L,0);
    memcpy(p,saved,sizeof saved);
    /* A partly overwritten stripped body must never use the saved copy. */
    p=isaac_g(0x6a9c10);
    memcpy(saved,p,sizeof saved);
    memset(p,0,sizeof saved);
    assert(lb_is_entity_framecount(0x6a9c10));
    p[17]=0x90;
    assert(!lb_is_entity_framecount(0x6a9c10));
    memcpy(p,saved,sizeof saved);
}

static void check_leaf_result(lua_State *L, uint32_t va, uint32_t value) {
    switch (va) {
    case 0x89d760: check_object(L,-1,0xc8297a,value); break;
    case 0x89bac0: check_object(L,-1,0xc829c8,value); break;
    case 0x89dc90:
        assert(lua_isboolean(L,-1) && lua_toboolean(L,-1)==((value&255)!=0));
        break;
    case 0x89f590:
        assert(lua_type(L,-1)==LUA_TNUMBER && !lua_isinteger(L,-1));
        assert(lua_tonumber(L,-1)==(value==0xbfc00000u ? -1.5 : 0.25));
        break;
    case 0x89de30: case 0x89bf10:
        assert(lua_isinteger(L,-1) && lua_tointeger(L,-1)==(lua_Integer)value);
        break;
    default:
        assert(lua_isinteger(L,-1) && lua_tointeger(L,-1)==(int32_t)value);
        break;
    }
    lua_pop(L,1);
}

static void check_leaves(lua_State *L) {
    /* Real PE leaf addresses and independently specified inputs. No getter
     * bytes are injected into the stripped image for these cases. */
    const struct { uint32_t va, cls, fn, off, first, second; } cases[] = {
        {0x89de30,0xc8297a,0x40c3a0,0,0x80000000,0xffffffff},
        {0x89de90,0xc8297a,0x4073c0,4,0x80000000,0x7fffffff},
        {0x89bf10,0xc829c8,0x407480,0x18300,0x80000000,0xfedcba98},
        {0x89c460,0xc829c8,0x40c3a0,0,0xffffffff,0x80000000},
        {0x899710,0xc82a0a,0x407480,0x18300,0x80000001,33},
        {0x89f590,0xc8298c,0x407250,4,0xbfc00000,0x3e800000},
        {0x89dc90,0xc8297a,0x6b83d0,0,0x100,0x1ff},
        {0x89dc90,0xc8297a,0xa9eca0,0x2c,0xffffffff,0x80000000},
        {0x89de90,0xc8297a,0x6a9c10,0x328,0x80000000,3},
        {0x89d760,0xc8297a,0x4073c0,4,0,objects+32},
        {0x89bac0,0xc829d1,0x407480,0x18300,objects+64,0}
    };
    isaac_lua_native_set_mode(1);
    check_decoder(L);
    unsigned invocations=methods;
    for (unsigned i=0;i<sizeof cases/sizeof *cases;i++) {
        const uint32_t va=cases[i].va, key=cases[i].cls, fn=cases[i].fn, off=cases[i].off;
        int ptr=va==0x89d760 || va==0x89bac0;
        lua_CFunction f=native_thunk_for(va);
        assert(f);
        new_class(L,key);
        property(L,key,f,fn);
        push_object(L,key,objects);
        /* Unknown bodies preserve the original thiscall and return ABI. */
        const uint32_t opaque=0x401000;
        answer=ptr ? objects+64 : va==0x89f590 ? 0xbfc00000 : 0x80000100;
        assert(lb_try_direct_getter(L,f,&opaque));
        check_leaf_result(L,va,answer);
        ++invocations;
        assert(methods==invocations);
        uint32_t *ud=lua_touserdata(L,1);
        lua_pushvalue(L,1); lua_setglobal(L,"obj");
        lua_pushliteral(L,"value");
        Udata *u=uvalue(L->top-2);
        TString *ks=tsvalue(L->top-1);
        TValue out;
        for (int j=0;j<2;j++) {
            uint32_t value=j ? cases[i].second : cases[i].first;
            isaac_w32(objects+off,value);
            answer=value;
            if (fn==0x6a9c10) {
                isaac_w32(game+0x264f8,j ? 1 : 0);
                answer=j ? 0xfffffffe : 0x80000000;
            }
            assert(lb_try_direct_getter(L,f,&fn));
            check_leaf_result(L,va,answer);
            unsigned entries_before=g_ix_n[IX_GETTER];
            assert(luaL_dostring(L,"return obj.value")==LUA_OK);
            check_leaf_result(L,va,answer);
            assert(g_ix_n[IX_GETTER]==entries_before+(!j || ptr));
            int top=lua_gettop(L);
            int hit=isaac_lua_vm_ud_index(L,u,ks,&out);
            assert(hit==!ptr && lua_gettop(L)==top);
            if (hit) {
                *L->top++=out;
                check_leaf_result(L,va,answer);
            }
            if (ptr) {
                /* Allocating pointer wrappers stay outside the VM probe. */
                assert(luaL_dostring(L,"return obj.value")==LUA_OK);
                check_leaf_result(L,va,answer);
            }
        }
        if (fn==0x6a9c10) {
            const uint32_t invalid[]={0,ISAAC_GUEST_LIMIT_VA-0x264fb};
            for (unsigned j=0;j<2;j++) {
                isaac_w32(0xc71678,invalid[j]);
                assert(!isaac_lua_vm_ud_index(L,u,ks,&out));
                assert(!impl_thunk_89de90(L,&fn));
            }
            isaac_w32(0xc71678,game);
        }
        const uint32_t invalid[]={0,0xffffffffu,ISAAC_GUEST_LIMIT_VA-off};
        for (unsigned j=0;j<3;j++) {
            ud[1]=invalid[j];
            assert(!isaac_lua_vm_ud_index(L,u,ks,&out));
            assert(!lb_try_direct_getter(L,f,&fn) && lua_gettop(L)==2);
        }
        ud[1]=objects;
        isaac_lua_native_set_mode(2);
        assert(!isaac_lua_vm_ud_index(L,u,ks,&out));
        lua_settop(L,0);
        unsigned checked=g_lbt_checked, original_calls=lifted;
        call_method(L,va,key,fn,0);
        assert(lifted==original_calls+1 && g_lbt_checked==checked+1 && !g_lbt_bad);
        check_leaf_result(L,va,answer);
        assert(methods==invocations);
        isaac_lua_native_set_mode(1);
    }
    puts("decoded getters and verification PASS");
}

static void check_registry_free(void) {
    lua_State *L=luaL_newstate();
    assert(L);
    isaac_lua_keys_init(L);
    lua_newtable(L);
    assert(hvalue(L->top-1)->flags==0x3fu);
    lua_rawsetp(L,LUA_REGISTRYINDEX,isaac_g(0xc8297a));
    isaac_lua_new_ud_fast(L,8,isaac_g(0xc8297a),1);
    /* Only the registry carries a monitor in this state. */
    assert((hvalue(&G(L)->l_registry)->flags & 0xc0u)==0x40u);
    uint32_t epoch=isaac_lua_cache_epoch();
    lua_close(L);
    assert(isaac_lua_cache_epoch()==epoch+1);
    isaac_lua_keys_reset();
}

static void check_players(lua_State *L) {
    new_class(L,0xc829c8);
    lua_CFunction f = native_thunk_for(0x86ef50);
    assert(f);
    for (int mode=0; mode<=2; mode++) {
        isaac_lua_native_set_mode(mode);
        count = 0;
        isaac_w32(game+0x1baa8,entries);
        isaac_w32(game+0x1baac,entries);
        lua_pushcfunction(L,f);
        lua_pushboolean(L,1);
        lua_call(L,1,LUA_MULTRET);
        assert(lua_gettop(L)==0);
        count = 3;
        isaac_w32(game+0x1baac,entries+12);
        isaac_w32(entries+8,0);
        lua_gc(L,LUA_GCCOLLECT,0);
        assert(isaac_lua_can_elide_ref(L));
        unsigned before = lifted;
        const lua_Integer inputs[] = {1,-1,2,3,0x100000001LL,0,0,0};
        for (int i=0;i<8;i++) {
            lua_pushcfunction(L,f);
            if (i==5) lua_pushstring(L,"1");
            else if (i==6) lua_pushnil(L);
            else if (i!=7) lua_pushinteger(L,inputs[i]);
            lua_call(L,i==7 ? 0 : 1,LUA_MULTRET);
            assert(lua_gettop(L)==1);
            uint32_t result = i==2 ? 0 : (i==0 || i==4 || i==5 ? objects+0x180 : objects);
            check_object(L,1,0xc829c8,result);
            lua_pop(L,1);
        }
        assert(lifted==before+(mode==1 ? 0 : 8));
        lua_pushcfunction(L,f);
        lua_pushnumber(L,1.5);
        lua_pushnil(L);
        assert(lua_pcall(L,2,1,0)==LUA_ERRRUN);
        assert(strstr(lua_tostring(L,-1),"#3"));
        lua_pop(L,1);
        lua_pushboolean(L,1);
        int tmp = luaL_ref(L,LUA_REGISTRYINDEX);
        luaL_unref(L,LUA_REGISTRYINDEX,tmp);
        assert(!g_lbt_bad);
    }
    isaac_lua_native_set_guest(NULL);
    isaac_lua_native_set_mode(1);
    puts("0x0086ef50 PASS");
}

static void check_pressure(lua_State *L) {
    isaac_lua_slab_flush();
    const int lr = atoi(getenv("ISAAC_LOW_RAM"));
    size_t bytes = 0;
    for (unsigned i=0;i<LUA_SLAB_CLASSES;++i) {
        size_t size = (i+1)*16;
        void *slots[3200];
        for (unsigned j=0;j<3200;j++) {
            slots[j] = isaac_lua_alloc(NULL,NULL,0,size);
            assert(slots[j]);
        }
        for (unsigned j=0;j<3200;j++) isaac_lua_alloc(NULL,slots[j],size,0);
        bytes += g_lua_slab_len[i]*(size+32);
    }
    assert(bytes > 0 && bytes <= (lr >= 2 ? 128u : lr ? 256u : 1024u)*1024);
    assert(g_lua_slab_len[1] >= (lr ? 384 : 3000));
    assert(g_lua_slab_len[9] >= (lr ? 100 : 850));
    reject = 1;
    void *p = isaac_lua_alloc(NULL,NULL,0,4096);
    uint32_t stats[3];
    isaac_lua_slab_counts(stats);
    assert(p && !stats[2] && !reject);
    memset(p,0xab,160);
    size_t n = 4096;
    while (n > 32) {
        reject = 2;
        size_t smaller = n>160 ? 160 : 32;
        p = isaac_lua_alloc(NULL,p,n,smaller);
        assert(p && !reject && ((uint8_t*)p)[smaller-1]==0xab);
        n = smaller;
    }
    isaac_lua_alloc(NULL,p,32,0);
    isaac_lua_slab_flush();

    // A full step at the 2x threshold retains its KB target. Clock
    // readings at 0, .4, .8, 1.2 stop it after slices 1, 3, 4.
    assert(luaL_dostring(L,"local a={} for i=1,25000 do a[i]={i} end return a")==LUA_OK);
    lua_gc(L,LUA_GCCOLLECT,0);
    isaac_lua_gc_set_pct(50);
    g_gc_phase=GC_PUSH;
    g_gc_base_kb=lua_gc(L,LUA_GCCOUNT,0)/2;
    isaac_lua_gc_set_budget(1.0);
    ticks=0;
    isaac_lua_gc(L,LUA_GCSTEP,10000);
    assert(g_gc_last_step==10000 && g_gc_last_slices==4 && ticks==4);
    lua_settop(L,0);
    puts("slab pressure and pacing PASS");
}

static int detach(lua_State *L) {
    isaac_rgon_on_close(L);
    lua_pushinteger(L,456);
    return 1;
}
static void check_detach(lua_State *L) {
    isaac_rgon_push_bridge(L);
    lua_setglobal(L,"bridge");
    lua_pushcfunction(L,detach);
    lua_setglobal(L,"detach");
    assert(luaL_dostring(L,"bridge.hook(189, function() return 'retained' end, detach)")==LUA_OK);
    CpuState s = {0};
    s.ESP = ISAAC_STACK_TOP_VA-4096;
    uint32_t frame[4];
    assert(!isaac_rgon_hook_pre(189,&s,frame));
    int ref = frame[3];
    assert(ref >= 0);
    isaac_rgon_hook_post(189,&s,frame);
    assert(s.EAX==0 && (int)frame[3]==LUA_NOREF);
    // Simulate the close notification while the old state is still
    // inspectable. Post must not use its registry after detach.
    lua_rawgeti(L,LUA_REGISTRYINDEX,ref);
    assert(lua_isstring(L,-1) && !strcmp(lua_tostring(L,-1),"retained"));
    lua_settop(L,0);
}

int main(int argc, char **argv) {
    FILE *image = fopen(argv[1],"rb");
    assert(image && fread(isaac_g(ISAAC_IMAGE_BASE),1,ISAAC_IMAGE_SIZE,image) > 0x1000);
    fclose(image);
    lua_State *L = lua_newstate(meter,NULL);
    assert(L);
    luaL_openlibs(L);
    isaac_lua_keys_init(L);
    new_class(L,0xc8299b);
    assert(luaL_loadfile(L,argv[2]) == LUA_OK);
    lua_newtable(L);
    isaac_rgon_push_bridge(L);
    lua_setfield(L,-2,"bridge");
    lua_pushcfunction(L,shift); lua_setfield(L,-2,"shift");
    lua_pushcfunction(L,bits); lua_setfield(L,-2,"bits");
    lua_pushcfunction(L,words); lua_setfield(L,-2,"words");
    lua_pushcfunction(L,nested); lua_setfield(L,-2,"nested");
    lua_pushcfunction(L,outer); lua_setfield(L,-2,"outer");
    lua_pushcfunction(L,grow); lua_setfield(L,-2,"grow");
    if (lua_pcall(L,1,1,0) != LUA_OK) {
        fprintf(stderr,"vm44: %s\n",lua_tostring(L,-1));
        return 1;
    }
    assert(lua_toboolean(L,-1) && g_main_checked && g_main_fallback && g_main_native);
    lua_settop(L,0);
    hist();
    check_protected(L);
    check_sweep(L);
    active = L;
    set_layout(L);
    check_calls(L);
    check_registry(L);
    check_cache(L);
    check_lists(L);
    assert(!methods);
    check_methods(L);
    check_leaves(L);
    check_players(L);
    check_pressure(L);
    check_detach(L);
    isaac_guest_free(game);
    isaac_rgon_on_close(L);
    isaac_lua_keys_reset();
    lua_close(L);
    isaac_lua_slab_flush();
    assert(isaac_heap_live() == 0);
    check_registry_free();
    puts("vm44 PASS");
    return 0;
}
`;

const root = resolve('output/recomp/host');
const scratch = resolve('.scratch/perf-r45/pkt-p1-w2');
function run(command, args, env = {}) {
  const result = spawnSync(command, args, {
    encoding: 'utf8', timeout: 180000, env: { ...process.env, PYTHONDONTWRITEBYTECODE: '1', ...env },
  });
  assert.ifError(result.error);
  assert.equal(result.status, 0, result.stdout + result.stderr);
  return result.stdout;
}

test('boot verifies Lua input and output receipts before linking', t => {
  mkdirSync(scratch, { recursive: true });
  const out = mkdtempSync(join(scratch, 'receipt-'));
  t.after(() => rmSync(out, { recursive: true, force: true }));
  // Drive the real boot decision on a small tree. Stub only the compiler
  // and archive command. The binding tests below also build real archives.
  run('python', ['-c', String.raw`
import os, sys
from pathlib import Path
from types import SimpleNamespace
sys.path[:0] = ['scripts/recomp/host', 'scripts/recomp/lift']
import lua_build as lb
import build_boot as boot
out = Path(sys.argv[1])
lib = out / 'liblua.a'
receipt = out / 'liblua.receipt.json'
leaves = out / 'lb_leaves.c'
src = boot.LUA_SRC = out / 'src'
src.mkdir()
source, header = src/'lvm.c', src/'lua.h'
builder = out / 'lua_build.py'
lb.__file__ = str(builder)
lb.TARGET = out / 'private-input'
lb._leaf_index = lambda sha: out / 'index'
for f in (source, header, builder):
    f.write_bytes(b'first')
compiler = 'test compiler'
lb.subprocess.check_output = lambda *args, **kwargs: compiler
calls = []
def compile_lua(argv):
    calls.append(argv)
    assert argv[argv.index('--out-dir')+1] == str(out)
    assert argv[argv.index('--sjlj')+1] == mode
    lib.write_bytes(b'archive')
    leaves.write_bytes(b'metadata')
    inputs = lb.lua_inputs('emcc', mode, src)
    receipt.write_text(lb.json.dumps(lb.lua_receipt(lib, inputs)))
    return SimpleNamespace(returncode=0)
boot.run = compile_lua
def check(rebuild):
    n = len(calls)
    assert boot.ensure_lua_archive(lib, 'emcc', mode)
    assert len(calls) == n + int(rebuild)
    assert boot.ensure_lua_archive(lib, 'emcc', mode)
    assert len(calls) == n + int(rebuild)
mode = 'emscripten'
check(True)
source.touch()
check(False)
for f in (source, header, builder, leaves, lib, receipt, lb.TARGET, out/'index'):
    f.write_bytes(b'other')
    check(True)
for f in (leaves, lib, receipt):
    f.unlink()
    check(True)
compiler += ' new'
check(True)
lb.CFLAGS.append('-g')
check(True)
os.environ['EMCC_CFLAGS'] = '-DNEW'
check(True)
mode = 'wasm'
check(True)
receipt.write_text('{}')
boot.run = lambda argv: SimpleNamespace(returncode=1, stdout='', stderr='')
assert not boot.ensure_lua_archive(lib, 'emcc', mode)
boot.run = lambda argv: SimpleNamespace(returncode=0)
assert not boot.ensure_lua_archive(lib, 'emcc', mode)
`, out]);
});

for (const sjlj of ['emscripten', 'wasm']) {
  test('Lua 5.3.3 VM and compiled host bindings, ' + sjlj, t => {
    if (!existsSync('tools/lua-5.3.3/src/lua.h') || !existsSync(join(root, 'selftest/selftest.o')) ||
        !existsSync(join(root, 'isaac.mem'))) {
      return t.skip('requires Lua sources, memimage.py and build_selftest.py');
    }
    mkdirSync(scratch, { recursive: true });
    const out = mkdtempSync(join(scratch, 'vm44-'));
    t.after(() => rmSync(out, { recursive: true, force: true }));
    writeFileSync(join(out, 'fixture.c'), fixture);
    run('python', ['-c', build, out, sjlj], { EMCC_CFLAGS: '-Werror' });
    for (const level of ['0', '1', '2']) {
      const result = run(process.execPath, [join(out, 'vm44.cjs'), join(root, 'isaac.mem'),
        resolve('scripts/recomp/rgon/test_vm44.lua')], {
        ISAAC_LUA_NATIVE: '1', ISAAC_LUA_SLAB: '1', ISAAC_LOW_RAM: level,
      });
      if (level === '0')
        t.diagnostic(result.split('\n').find(l => l.startsWith('size/request/miss')));
      assert.match(result, /protected recovery PASS/);
      assert.match(result, /userdata sweep sizes and finalization PASS/);
      assert.match(result, /getter upvalue replacement PASS/);
      const current = result.split('\n').find(l => l.startsWith('vm45 trace '));
      // Lua 5.3.3 compiled directly from the unpatched sources.
      assert.equal(current?.trim(), 'vm45 trace 11,0,0,25,25,25');
      assert.match(result, /MULTRET PASS/);
      assert.match(result, /registry and self-metatable caches PASS/);
      assert.match(result, /decoded getters and verification PASS/);
      assert.match(result, /vm44 PASS/);
    }
  });
}
