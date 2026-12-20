import assert from 'node:assert/strict';
import { spawnSync } from 'node:child_process';
import { existsSync, mkdirSync, mkdtempSync, rmSync, writeFileSync } from 'node:fs';
import { join, resolve } from 'node:path';
import test from 'node:test';

// Use the actual R45 image builder's retained ranges. A pre-R45 isaac.mem
// omits the three thunks, and a full PE mapped as code would hide that error.
const build = String.raw`
import sys, subprocess, struct
from pathlib import Path
sys.path.insert(0, 'scripts/recomp/host')
import build_selftest as b
import lua_build as lb
from memimage import find_host_lua_text_ranges
from pe import PE
out, mode = Path(sys.argv[1]), sys.argv[2]
pe = PE()
groups = find_host_lua_text_ranges(pe)
ranges = [r for rows in groups.values() for r in rows]
ranges += [(0xb753c8,0xb753cc), (0x4073c0,0x4073c8), (0x6a9c10,0x6a9c22)]
ranges += [(td,td+64) for td in (0xc5d5dc,0xc5d6dc)]  # RTTI compares type names too
with (out/'ranges.bin').open('wb') as f:
    for lo, hi in ranges:
        f.write(struct.pack('<II', lo, hi-lo))
        f.write(pe.read_at_rva(lo-pe.image_base, hi-lo))
src = b.HOST/'src'
lua_lib = lb.build_dir(mode)/'liblua.a'
if not lb.lua_is_fresh(lua_lib, lb.lua_inputs(b.EMCC, mode, lb.SRC_DIR/'src')):
    lua_lib = out/f'lua-{mode}'/'liblua.a'
    subprocess.run([sys.executable, str(b.HOST/'lua_build.py'), '--build', '--sjlj', mode,
                    '--out-dir', str(lua_lib.parent)], check=True)
subprocess.run([b.EMCC, *b.CFLAGS, '-Werror', '-I', str(src), *lb.sjlj_cflags(mode),
                str(out/'bridge.c'), str(src/'host_lua_gcstate.c'), str(src/'host_shims_cxx.c'),
                str(lua_lib), *b.LDFLAGS, str(out/'bridge.cjs')], check=True)
`;

const fixture = String.raw`
#include <assert.h>
#include <string.h>
#define isaac_lua_saved_leaf count_leaf
#define isaac_guest_alloc try_alloc
#include "host_lua.c"
#undef isaac_guest_alloc
#undef isaac_lua_saved_leaf
#include "host_shims_heap.c"
static unsigned scans;
static char *count_scan(const char *s, const char *key) {
    ++scans;
    return strstr(s, key);
}
#define strstr count_scan
#include "host_rgon.c"
#undef strstr
#include "lstate.h"
#include "lgc.h"

static unsigned searches, fail, guest, lifted, finalized, visible;
static uint32_t self, method, answer, last_arg, record;
static lua_State *vm;
uint32_t g_guest_call_esp, g_isaac_snd_scan_all;
void isaac_guest_jmp_save(void *dst) {}
void isaac_guest_jmp_restore(const void *src) {}
void isaac_shutdown(const char *why) { abort(); }
void isaac_stub_report(void) { abort(); }
int isaac_fast_has_collectible(uint32_t p, int32_t id, uint32_t ignore) { abort(); }
static unsigned notified, released;
void isaac_snd_lazy_freed(uint32_t p, uint32_t n) { ++notified; }
void isaac_snd_lazy_release(void) { ++released; }
void isaac_log(const char *fmt, ...) {
    if (strstr(fmt, "REPENTOGON is visible")) ++visible;
}
uint32_t try_alloc(uint32_t n) {
    if (fail) { --fail; return 0; }
    return isaac_guest_alloc(n);
}
const uint8_t *isaac_lua_saved_leaf(uint32_t fn, const uint8_t *live);
const uint8_t *count_leaf(uint32_t fn, const uint8_t *live) {
    ++searches;
    return isaac_lua_saved_leaf(fn, live);
}
static void run(lua_State *L, const char *script) {
    if (luaL_dostring(L, script)) {
        fprintf(stderr, "%s\n", lua_tostring(L,-1));
        abort();
    }
    assert(!lua_gettop(L));
}
static void class_table(lua_State *L, uint32_t key) {
    lua_newtable(L);
    lua_pushboolean(L,1);
    lua_rawsetp(L,-2,isaac_g(ISAAC_LB_CLASSFLAG_VA));
    lua_pushvalue(L,-1);
    lua_setfield(L,-2,"__const");
    lua_pushvalue(L,-1);
    lua_rawsetp(L,LUA_REGISTRYINDEX,isaac_g(key));
}
static void object(lua_State *L, uint32_t key, uint32_t address) {
    uint32_t *u = lua_newuserdata(L,8);
    u[0] = 0xb753c8;
    u[1] = address;
    lua_rawgetp(L,LUA_REGISTRYINDEX,isaac_g(key));
    lua_setmetatable(L,-2);
}
static uint32_t *closure(lua_State *L, uint32_t va, uint32_t fn) {
    lua_CFunction f = native_thunk_for(va);
    assert(f);
    if (!fn) { lua_pushcfunction(L,f); return NULL; }
    uint32_t *uv = lua_newuserdata(L,4);
    *uv = fn;
    lua_pushcclosure(L,f,1);
    return uv;
}
static void check_decode(lua_State *L) {
    uint8_t k = LB_FASTPROP_I32;
    const uint32_t fn = 0x401000, cls = 0xc8297a;
    unsigned before = searches;
    assert(lb_decode_getter(fn,cls,&k) == UINT32_MAX && searches > before);
    before = searches;
    assert(lb_decode_getter(fn,cls,&k) == UINT32_MAX && searches == before);
    isaac_lua_cache_invalidate();
    assert(lb_decode_getter(fn,cls,&k) == UINT32_MAX && searches > before);
    /* Stripped, supported offset zero. A cache hit never re-enters the
       archive's saved-leaf search. */
    k = LB_FASTPROP_U32;
    assert(lb_decode_getter(0x40c3a0,cls,&k) == 0);
    before = searches;
    assert(lb_decode_getter(0x40c3a0,cls,&k) == 0 && searches == before);
    k = LB_FASTPROP_BOOL_U8;
    assert(lb_decode_getter(0x40c3a0,cls,&k) == UINT32_MAX);
    for (int i=0;i<2;i++) {
        k = LB_FASTPROP_I32;
        assert(lb_decode_getter(0x6a9c10,cls,&k)==0x328 && k==LB_FASTPROP_ENT_FC);
    }
    k = LB_FASTPROP_I32;
    assert(lb_decode_getter(0x6a9c10,0xc829c8,&k)==UINT32_MAX);
    uint8_t *tail = isaac_g(0x6a9c21);
    *tail ^= 1;
    assert(lb_decode_getter(0x6a9c10,cls,&k)==UINT32_MAX);
    *tail ^= 1;

    class_table(L,cls);
    lua_newtable(L);
    uint32_t *up = closure(L,0x89de90,0x4073c0);
    lua_setfield(L,-2,"value");
    closure(L,0x89de90,0x6a9c10);
    lua_setfield(L,-2,"fc");
    lua_setfield(L,-2,"__propget");
    lua_setglobal(L,"mt");
    lua_newtable(L);
    lua_pushvalue(L,-1); lua_setglobal(L,"nm");
    lua_pushnil(L);
    lua_pushcclosure(L,lb_endclass_index_native,2);
    lua_setglobal(L,"ec");
    object(L,cls,self); lua_setglobal(L,"obj");
    isaac_w32(self+4,0xfffffffe);
    isaac_w32(self,0x80000000);
    isaac_w32(0xc71678,self);
    isaac_w32(self+0x264f8,4);
    isaac_w32(self+0x328,1);
    run(L,"calls=0 mt.__index=function(o,k) calls=calls+1 return ec(o,k) end "
          "assert(obj.value==-2)");
    unsigned getters=g_ix_n[IX_GETTER], direct=g_ix_n[IX_DIRECT];
    isaac_w32(self+4,73);
    /* Run each pair consecutively, even if Lua's randomized string hashes
       put both keys in the same direct-mapped slot. */
    run(L,"assert(obj.value==73 and calls==2)");
    assert(g_ix_n[IX_DIRECT]==direct+1 && g_ix_n[IX_GETTER]==getters);
    run(L,"assert(obj.fc==3)");
    getters=g_ix_n[IX_GETTER];
    isaac_w32(self+0x264f8,0);
    isaac_w32(self+0x328,2);
    run(L,"assert(obj.fc==-2 and calls==4)");
    assert(g_ix_n[IX_DIRECT]==direct+2 && g_ix_n[IX_GETTER]==getters);
    run(L,"assert(obj.value==73)");
    *up=0x40c3a0;
    run(L,"assert(obj.value==-2147483648) nm.value=17 assert(obj.value==17) "
          "nm.value=false assert(obj.value==-2147483648)");
    *up=0x4073c0;
    run(L,"mt.__propget.value=mt.__propget.fc assert(obj.value==-2)");
    isaac_lua_native_set_mode(0);
    assert(!isaac_lua_vm_cache_enabled());
    isaac_lua_native_set_mode(1);
    puts("decode and wrapped EndClass passed");
}

static int custom_gc(lua_State *L) { ++finalized; return 0; }
static void attach(lua_State *L, uint32_t key, int fast, int mark) {
    if (fast) {
        uint32_t *u = isaac_lua_new_ud_fast(L,8,isaac_g(key),0xb753c8);
        u[0]=0xb753c8;
    } else {
        *(uint32_t *)lua_newuserdata(L,8)=0xb753c8;
        lua_getglobal(L,"gcmt");
        assert(isaac_lua_setmetatable(L,-2));
    }
    assert(!!tofinalize(uvalue(L->top-1))==mark);
    lua_pop(L,1);
}
static void check_finalizers(lua_State *L) {
    const uint32_t gcva = 0x8c2bd0, key = isaac_lua_gc_template_key(gcva);
    assert(key && isaac_lua_trivial_vtable(0xb753c8));
    lua_gc(L,LUA_GCSTOP,0);
    isaac_lua_nofin_set(1);
    class_table(L,key);
    lua_pushcfunction(L,trampoline_for(gcva)); lua_setfield(L,-2,"__gc");
    lua_setglobal(L,"gcmt");
    for (int fast=0;fast<2;++fast) {
        attach(L,key,fast,0);
        attach(L,key,fast,0);
        unsigned epoch=isaac_lua_cache_epoch();
        lua_getglobal(L,"gcmt");
        lua_pushcfunction(L,custom_gc); lua_setfield(L,-2,"__gc");
        lua_pop(L,1);
        assert(isaac_lua_cache_epoch()!=epoch);
        attach(L,key,fast,1);
        lua_gc(L,LUA_GCCOLLECT,0);
        assert(finalized==(unsigned)fast+1);
        lua_getglobal(L,"gcmt");
        lua_pushcfunction(L,trampoline_for(gcva)); lua_setfield(L,-2,"__gc");
        lua_pop(L,1);
        attach(L,key,fast,0);
    }
    const uint32_t dtor=isaac_r32(0xb753c8);
    isaac_w32(0xb753c8,0x401000);
    attach(L,key,1,1);
    isaac_w32(0xb753c8,dtor);
    attach(L,key,0,0);
    lua_newtable(L);
    lua_pushcfunction(L,custom_gc); lua_setfield(L,-2,"__gc");
    lua_rawsetp(L,LUA_REGISTRYINDEX,isaac_g(key));
    attach(L,key,0,1);
    attach(L,key,1,1);
    lua_getglobal(L,"gcmt");
    lua_rawsetp(L,LUA_REGISTRYINDEX,isaac_g(key));
    lua_gc(L,LUA_GCCOLLECT,0);
    assert(finalized==3);
    lua_gc(L,LUA_GCRESTART,0);
    puts("finalizers passed");
}

/* Model only external call boundaries. Fail on a wrong thiscall or on
   a second invocation in comparison mode. */
void isaac_guest_call(uint32_t va, CpuState *cpu) {
    ++guest;
    assert(isaac_r32(cpu->ESP)==0 && cpu->ECX==self);
    if (va==0x6b5e60) {
        if (!isaac_r32(self+0x408)) {
            lua_newtable(vm);
            isaac_w32(record,isaac_va(vm));
            isaac_w32(record+4,luaL_ref(vm,LUA_REGISTRYINDEX));
            isaac_w32(self+0x408,record);
        }
        const uint32_t out=isaac_arg(cpu,0);
        isaac_w32(out,isaac_va(vm));
        lua_rawgeti(vm,LUA_REGISTRYINDEX,isaac_r32(record+4));
        isaac_w32(out+4,luaL_ref(vm,LUA_REGISTRYINDEX));
        return;
    }
    assert(va==method);
    if (va==0x401010) last_arg=isaac_arg(cpu,0);
    cpu->EAX=answer;
}

static int original(lua_State *L,uint32_t va,unsigned slot) {
    ++lifted;
    if (lua_isboolean(L,1)) return luaL_argerror(L,1,"wrong class");
    switch (va) {
    case 0x89c530: lua_pushboolean(L,(uint8_t)answer); break;
    case 0x8b3440:
        last_arg=(uint32_t)luaL_checkinteger(L,2);
        lua_pushinteger(L,(int32_t)answer);
        break;
    case 0x89d610:
        if (answer) object(L,0xc829c8,answer); else lua_pushnil(L);
        break;
    case 0x8ab750:
        lua_rawgeti(L,LUA_REGISTRYINDEX,isaac_r32(record+4));
        break;
    default: abort();
    }
    return 1;
}

static void check_thunks(lua_State *L) {
    const uint32_t ent=0xc8297a, pl=0xc829c8, cls=0xc82a07;
    const uint32_t sites[][2]={{0x89c530,0x44},{0x8b3440,0x5d},{0x89d610,0x31}};
    for (unsigned i=0;i<3;i++) {
        uint32_t va=sites[i][0];
        uint8_t *p=isaac_g(va+sites[i][1]);
        assert(native_thunk_for(va));
        *p^=1;
        assert(!native_thunk_for(va));
        *p^=1;
    }
    class_table(L,ent); lua_pop(L,1);
    class_table(L,pl); lua_setglobal(L,"player");
    class_table(L,cls); lua_pop(L,1);
    isaac_lua_native_set_guest(original);
    const uint32_t eng=self+0x800;
    isaac_w32(0xc71690,eng);
    isaac_w32(eng+0x18,isaac_va(L));
    record=isaac_guest_alloc(12)+4;
    isaac_w32(record-4,12);
    isaac_w32(self+0x408,0);
    closure(L,0x8ab750,0x6b5e60); object(L,ent,self); lua_call(L,1,1);
    assert(guest==1 && lua_istable(L,-1) && isaac_r32(self+0x408)==record);
    lua_rawgeti(L,LUA_REGISTRYINDEX,0);
    const int head=lua_tointeger(L,-1);
    lua_pop(L,1);
    assert(head>LUA_RIDX_LAST);
    closure(L,0x8ab750,0x6b5e60); object(L,ent,self); lua_call(L,1,1);
    assert(lua_rawequal(L,-1,-2) && guest==1 && lifted==0);
    lua_rawgeti(L,LUA_REGISTRYINDEX,0);
    assert(lua_tointeger(L,-1)==head);
    lua_pop(L,3);
    isaac_w32(record,isaac_va(L)+4);
    closure(L,0x8ab750,0x6b5e60); object(L,ent,self); lua_call(L,1,1);
    assert(lifted==1 && guest==1);
    lua_pop(L,1);
    isaac_w32(record,isaac_va(L));

    /* A real LuaBridge const receiver and a change to the same live
       upvalue between two method calls. */
    method=0x401000;
    uint32_t *uv=closure(L,0x89c530,method);
    lua_setglobal(L,"predicate");
    object(L,pl,self);
    lua_newtable(L);
    lua_pushboolean(L,1); lua_rawsetp(L,-2,isaac_g(ISAAC_LB_CLASSFLAG_VA));
    lua_pushvalue(L,-1);
    lua_setmetatable(L,-3);
    lua_getglobal(L,"player"); lua_insert(L,-2);
    lua_setfield(L,-2,"__const"); lua_pop(L,1);
    lua_setglobal(L,"constObj");
    unsigned before=guest;
    answer=0x100;
    run(L,"assert(predicate(constObj)==false)");
    *uv=method=0x401020;
    answer=0x1ff;
    run(L,"assert(predicate(constObj)==true)");
    answer=UINT32_MAX;
    run(L,"assert(predicate(constObj)==true)");
    assert(guest==before+3);

    /* The shim must adjust from the vfptr subobject, and honor a failed
       cast even for a non-null receiver. */
    const uint32_t vt=0xb19000, col=0xb19040, chd=0xb19080;
    isaac_w32(self,vt); isaac_w32(vt-4,col);
    isaac_w32(col+4,16); isaac_w32(col+0x10,chd);
    isaac_w32(chd+8,0); isaac_w32(chd+12,chd+0x40);
    for (int mode=0;mode<=2;++mode) {
        isaac_lua_native_set_mode(mode);
        before=guest;
        unsigned old=lifted, checked=g_lbt_checked;
        method=0x401010;
        answer=0x80000001u;
        last_arg=0;
        closure(L,0x8b3440,method); object(L,cls,self);
        lua_pushstring(L,"4294967299");
        lua_call(L,2,1);
        assert(last_arg==3 && lua_isinteger(L,-1) && lua_tointeger(L,-1)==-2147483647);
        lua_pop(L,1);
        method=0x401000;
        answer=0x100;
        closure(L,0x89c530,method); object(L,pl,self); lua_call(L,1,1);
        assert(lua_isboolean(L,-1) && !lua_toboolean(L,-1)); lua_pop(L,1);
        for (unsigned i=0;i<3;i++) {
            isaac_w32(col+12,i==1 ? 0xc5d5dc : 0xc5d6dc);
            answer=i ? 0 : self-16;
            closure(L,0x89d610,0);
            if (i==2) lua_pushnil(L); else object(L,ent,self);
            lua_call(L,1,1);
            assert(lb_check_pointer(L,pl,1,answer));
            lua_pop(L,1);
        }
        closure(L,0x8ab750,0x6b5e60); object(L,ent,self); lua_call(L,1,1);
        assert(lua_istable(L,-1)); lua_pop(L,1);
        assert(guest==before+(mode==1 ? 2 : 0));
        assert(lifted==old+(mode==1 ? 0 : 6));
        assert(g_lbt_checked==checked+(mode==2 ? 6 : 0) && !g_lbt_bad);
    }
    isaac_lua_native_set_mode(1);
    before=lifted;
    for (unsigned i=0;i<3;i++) {
        closure(L,sites[i][0],i==2 ? 0 : method); lua_pushboolean(L,1);
        assert(lua_pcall(L,1,1,0)!=LUA_OK && strstr(lua_tostring(L,-1),"wrong class"));
        lua_pop(L,1);
    }
    closure(L,0x8b3440,0x401010); object(L,cls,self); lua_pushnumber(L,2.5);
    assert(lua_pcall(L,2,1,0)!=LUA_OK && strstr(lua_tostring(L,-1),"integer"));
    lua_pop(L,1);
    assert(lifted==before+4);
    isaac_guest_free(record-4);
    puts("thunks and LuaRef passed");
}

static void check_gate(lua_State *L) {
    g_L=L;
    hooks_reset(NULL);
    lua_register(L,"gate",l_gate);
    run(L,"setmetatable(_G,{__index=function(t,k) if k=='legacy' then return 82 end end}) "
          "allow={foo=true,bar=false} value={} gate(value,allow) "
          "yes=assert(load('return REPENTOGON','@//mods/FoO/main.lua')) "
          "no=assert(load('return REPENTOGON','@//mods/BAR/main.lua')) "
          "other=assert(load('return REPENTOGON','@//scripts/main.lua')) "
          "assert(legacy==82 and missing==nil)");
    scans=visible=0;
    run(L,"for i=1,10 do assert(yes()==value) end");
    assert(scans==1 && visible==1);
    run(L,"allow.foo=false assert(yes()==nil) allow.foo=true assert(yes()==value)");
    assert(scans==1 && visible==1);
    run(L,"assert(no()==nil and no()==nil)");
    assert(scans==2);
    run(L,"assert(other()==nil and other()==nil)");
    assert(scans==3);
    run(L,"allow.bar=true assert(no()==value) allow.bar=false "
          "assert(coroutine.wrap(yes)()==value) "
          "local nested=assert(load('local a=no() return a,REPENTOGON','@//mods/foo/sub/nested.lua')) "
          "local a,b=nested() assert(a==nil and b==value) "
          "setmetatable(allow,{__index=function(_,k) assert(no()==nil) return k=='foo_222' end}) "
          "assert(load('return REPENTOGON','@//mods/Foo_222/a.lua')()==value) "
          "assert(load('return REPENTOGON','@//mods/foo/'..string.rep('a',300))()==value) "
          "for i=1,160 do local dir=i%2==0 and 'bar' or 'foo' "
          "local chunk=load('return REPENTOGON','@//mods/'..dir..'/a_long_chunk_name_for_the_gate'..i) "
          "assert((chunk()==value)==(dir=='foo')) if i%19==0 then collectgarbage() end end "
          "assert(load('return REPENTOGON')()==nil) "
          "gate(value,true) assert(other()==value and legacy==82) "
          "gate(value,false) assert(yes()==nil and legacy==82)");
    isaac_rgon_on_close(L);
    for (unsigned i=0;i<64;i++) assert(g_gate_cache[i].len==0);
    puts("source gate passed");
}

static void check_regions(void) {
    const uint32_t a=0x20000000, b=a+0x200, c=0xffff0000;
    uint32_t lo,hi;
    g_isaac_ovf[0][0]=a; g_isaac_ovf[0][1]=128;
    g_isaac_ovf[1][0]=b; g_isaac_ovf[1][1]=256;
    g_isaac_ovf[2][0]=c; g_isaac_ovf[2][1]=0xff00;
    g_isaac_ovf_n=3;
    assert(!isaac_is_guest_range(ISAAC_GUEST_LIMIT_VA-1,a-ISAAC_GUEST_LIMIT_VA+2));
    assert(isaac_is_guest_range(ISAAC_GUEST_LIMIT_VA-1,1));
    for (int i=0;i<5;i++) {
        assert(isaac_guest_region_end(a)==a+128 && isaac_is_guest_range(a+127,1));
        assert(!isaac_is_guest_range(a+127,2) && !isaac_is_guest_va(a+128));
        assert(isaac_is_guest_range(b,256) && !isaac_is_guest_range(b-1,2));
        assert(heap_region(b+4,&lo,&hi) && lo==b && hi==b+256);
        assert(isaac_guest_region_end(c)==0xffffff00 && !isaac_is_guest_range(c,0x20000));
        assert(!isaac_is_guest_range(UINT32_MAX,2) && !isaac_is_guest_range(a,UINT32_MAX));
    }
    assert(isaac_is_guest_va(b));
    g_isaac_ovf_n=1;
    assert(!isaac_is_guest_va(b) && !heap_region(b,&lo,&hi));
    g_isaac_ovf[0][0]=b;
    assert(!isaac_guest_region_end(a) && isaac_is_guest_range(b,128));
    g_isaac_ovf_n=0;
    assert(!isaac_is_guest_range(b,0));
    puts("regions passed");
}

static void check_heap(int low) {
    assert(lua_slab_enabled());
    const uint32_t p=isaac_guest_alloc(32), sz=isaac_r32(p-8);
    const uint32_t footer=p-8+sz-4;
    const uint64_t live=g_stat.live;
    isaac_w32(footer,sz);
    isaac_guest_free_lua(p);
    assert(g_stat.live==live && g_stat.corrupt==1);
    isaac_w32(footer,sz|FLAG_USED);
    isaac_w32(p-8,sz+1); isaac_guest_free_lua(p);
    isaac_w32(p-8,UINT32_MAX-7); isaac_guest_free_lua(p);
    isaac_w32(p-8,sz);
    isaac_w32(p-4,FLAG_USED | (36u<<KAGE_SHIFT)); isaac_guest_free_lua(p);
    isaac_w32(p-4,FLAG_USED | FLAG_LAZY); isaac_guest_free_lua(p);
    isaac_w32(p-4,FLAG_USED);
    isaac_guest_free_lua(0); isaac_guest_free_lua(p+1); isaac_guest_free_lua(0xffffffffu);
    assert(g_stat.live==live && !g_tc_total);
    isaac_guest_free_lua(p);
    isaac_guest_free_lua(p);
    assert(!notified && !released);
    assert(g_stat.live==0 && g_tc_total==1 && isaac_guest_alloc(32)==p);
    g_isaac_snd_scan_all=1;
    isaac_guest_free_lua(p);
    assert(notified==1 && released==1 && !g_tc_total);
    g_isaac_snd_scan_all=0;
    tcache_flush();
    assert(!g_stat.live && blk_size(g_arena_lo)==ISAAC_HEAP_SIZE);

    /* Force a real overflow allocation, then flush and coalesce it. */
    uint32_t arena=isaac_guest_alloc(ISAAC_HEAP_SIZE-HDR_BYTES-FTR_BYTES);
    uint32_t over=isaac_guest_alloc(80);
    assert(arena && over>=ISAAC_HOST_BASE_VA && isaac_is_guest_range(over,80));
    assert(g_isaac_ovf_n==1 && isaac_guest_region_end(over)==g_isaac_ovf[0][0]+g_isaac_ovf[0][1]);
    isaac_guest_free_lua(over);
    assert(isaac_guest_alloc(80)==over);
    isaac_guest_free_lua(over);
    tcache_flush();
    assert(blk_size(g_isaac_ovf[0][0])==g_isaac_ovf[0][1]);
    isaac_guest_free(arena);
    assert(!g_stat.live);

    unsigned parked=0;
    for (unsigned i=0;i<LUA_SLAB_CLASSES;i++)
        parked+=lua_slab_cap[i]*((i+1)*16+32);
    assert(parked <= (low>=2 ? 128 : low ? 256 : 1639)*1024u);
    assert(lua_slab_cap[1]==(low>=2 ? 384 : low ? 768 : 12288));
    const unsigned sizes[]={16,32,128,160,320,384,512,768,1024,1025};
    for (unsigned i=0;i<sizeof sizes/sizeof *sizes;i++) {
        const unsigned n=sizes[i];
        void *ptr=isaac_lua_alloc(NULL,NULL,0,n);
        assert(ptr && isaac_is_guest_range(isaac_va(ptr),n));
        memset(ptr,0xa5,n);
        isaac_lua_alloc(NULL,ptr,n,0);
        unsigned hits=g_lua_slab_hits;
        void *again=isaac_lua_alloc(NULL,NULL,0,n);
        const int expect=n<257 || (!low && n<=1024);
        assert(again && g_lua_slab_hits==hits+expect);
        if (expect) assert(again==ptr && ((uint8_t*)again)[n-1]==0xa5);
        isaac_lua_alloc(NULL,again,n,0);
    }
    isaac_lua_slab_flush();
    void *ptr=isaac_lua_alloc(NULL,NULL,0,480);
    memset(ptr,0x5a,480);
    if (!low) {
        fail=2;
        assert(!isaac_lua_alloc(NULL,ptr,480,512) && !fail);
        assert(((uint8_t*)ptr)[479]==0x5a);
    }
    ptr=isaac_lua_alloc(NULL,ptr,480,512);
    assert(ptr && ((uint8_t*)ptr)[479]==0x5a);
    ptr=isaac_lua_alloc(NULL,ptr,512,300);
    assert(ptr && ((uint8_t*)ptr)[299]==0x5a);
    isaac_lua_alloc(NULL,ptr,300,0);
    isaac_lua_slab_flush();
    assert(!g_stat.live && g_stat.corrupt==3);
    puts("Lua heap passed");
}

int main(int argc,char **argv) {
    FILE *fp=fopen(argv[1],"rb");
    uint32_t r[2];
    assert(fp);
    while (fread(r,sizeof r,1,fp)) {
        assert(isaac_is_guest_range(r[0],r[1]));
        assert(fread(isaac_g(r[0]),1,r[1],fp)==r[1]);
    }
    fclose(fp);
    check_regions();
    check_heap(atoi(getenv("ISAAC_LOW_RAM")));
    self=isaac_guest_alloc(0x30000)+16;
    vm=lua_newstate(isaac_lua_alloc,NULL);
    assert(vm);
    luaL_openlibs(vm);
    isaac_lua_native_set_mode(1);
    isaac_lua_keys_init(vm);
    check_decode(vm);
    check_finalizers(vm);
    check_thunks(vm);
    check_gate(vm);
    isaac_lua_keys_reset();
    lua_close(vm);
    isaac_lua_slab_flush();
    isaac_guest_free(self-16);
    assert(!g_stat.live && g_stat.corrupt==3);
    puts("bridge45 passed");
    return 0;
}
`;

function run(command, args, env) {
  const r = spawnSync(command, args, {encoding: 'utf8', timeout: 120000, env});
  assert.ifError(r.error);
  assert.equal(r.status, 0, r.stderr + r.stdout);
  assert.doesNotMatch(r.stderr, /warning:|error:/i);
  return r.stdout;
}

for (const [mode, dir] of [['emscripten', 'lua'], ['wasm', 'lua-wasmsjlj']]) {
  test('R45 compiled Lua bridge and guest heap, ' + mode, async t => {
    if (!existsSync('tools/isaac-ng.unpacked.exe') ||
        !existsSync(join('output/recomp/host', dir, 'liblua.a'))) {
      return t.skip('requires the private PE and the matching Lua 5.3.3 archive');
    }
    const base = resolve('.scratch/perf-r45/pkt-p2');
    mkdirSync(base, {recursive: true});
    const out = mkdtempSync(join(base, 'bridge-'));
    t.after(() => rmSync(out, {recursive: true, force: true}));
    const env = {...process.env, TEMP: out, TMP: out, TMPDIR: out,
                 ISAAC_LUA_SLAB: '1', ISAAC_HEAP_OVERFLOW: '1'};
    writeFileSync(join(out, 'bridge.c'), fixture);
    run(process.env.PYTHON || (process.platform === 'win32' ? 'python' : 'python3'),
        ['-B', '-c', build, out, mode], env);
    for (const level of ['0','1','2']) {
      await t.test('ISAAC_LOW_RAM=' + level, () => {
        const log = run(process.execPath, [join(out, 'bridge.cjs'), join(out, 'ranges.bin')],
                        {...env, ISAAC_LOW_RAM: level});
        assert.match(log, /bridge45 passed/);
      });
    }
  });
}
