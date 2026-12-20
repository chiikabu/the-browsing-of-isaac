/* selftest.c -- link-and-run check for the host layer.
 *
 * Compiling every translation unit proves syntax. This proves the things that
 * only appear at link and run time:
 *
 *   1. All 622 weak stubs and the 13 strong hand-written shims link together
 *      with no duplicate-symbol error.
 *   2. The strong shims ACTUALLY OVERRIDE the weak ones. A typo in an
 *      identifier would compile and link happily, leaving the trap in place --
 *      the failure would only show up as a mysterious abort at runtime.
 *   3. The IAT binding writes a token into all 650 slots and every token
 *      round-trips back to its import through isaac_resolve_shim().
 *   4. A STUB returns 0 loudly rather than silently.
 *   5. Host static data really does live below the guest image base.
 *
 * Build + run:  python scripts/recomp/host/build_selftest.py
 */

#include "isaac_host.h"
#include "shim_decls.h"   /* the 622 imp_* declarations */
#include "rtti_cases.h"   /* real RTTI chains from the image */
uint32_t isaac_frames_presented(void);   /* host_shims_win.c frame counter */
/* Override missing_fns.c's weak aborting stub so selftest can verify
 * imp_vcruntime140__longjmp's restored CpuState directly (Issue #45). */
void isaac_guest_longjmp(CpuState *restrict cpu) { (void)cpu; }

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __EMSCRIPTEN__
#include <malloc.h>   /* dlmalloc's live-byte census for ownership checks */
#endif
/* the client-array emulation's entry points (host_gl_clientarrays.c; GL types spelt out) -- round 53 */
void isaac_gl_reset_state(void);
void isaac_gl_enable_vertex_attrib_array(unsigned index);
void isaac_gl_disable_vertex_attrib_array(unsigned index);
void isaac_gl_vertex_attrib_pointer(unsigned index, int size, unsigned type, unsigned char normalized, int stride, uint32_t pointer_va);
void isaac_gl_draw_elements(unsigned mode, int count, unsigned type, uint32_t indices_va);

/* Upstream Lua 5.3.3 is linked into the selftest when present (see
 * build_selftest.py: it adds -I third_party/lua-5.3.3/src and liblua.a).
 * The runtime checks below then prove the 59-symbol binding actually
 * executes against the real VM; without the header the same section is
 * compiled out and the stub layer is what the selftest exercises. */
#if defined(__has_include)
#  if __has_include("lua.h")
#    define ISAAC_SELFTEST_HAVE_LUA 1
#    include "lua.h"
#    include "lauxlib.h"
#  endif
#endif

#ifdef ISAAC_SELFTEST_HAVE_LUA
extern uint32_t isaac_lua_cache_epoch(void);
static int selftest_multret(lua_State *L) {
    int n = (int)luaL_checkinteger(L, 1);
    for (int i = 1; i <= n; ++i) lua_pushinteger(L, 10 * i);
    return n;
}
static void vm44_probe(lua_State *L, void *out) {
    extern int isaac_lua_can_elide_ref(lua_State *);
    *(int *)out = isaac_lua_can_elide_ref(L);
}
/* Round 111: a luabridge-shaped class for the native __index (host_lua.c). */
static int selftest_ix_cf(lua_State *L) { (void)L; return 0; }
static int selftest_ix_getter(lua_State *L) {
    lua_pushvalue(L, 1);
    lua_setglobal(L, "__ix_last");
    lua_pushstring(L, "got");
    return 1;
}
static int selftest_ix_getter2(lua_State *L) {
    (void)L;
    lua_pushstring(L, "got2");
    return 1;
}
static unsigned selftest_ec_calls;
static int selftest_ec_index_helper(lua_State *L) {
    ++selftest_ec_calls;
    extern int isaac_lua_endclass_index_fast(lua_State *L, lua_CFunction *getter_fn,
                                             void **getter_uv0, int *was_endclass);
    lua_CFunction gfn = NULL;
    void *guv = NULL;
    int was_ec = 0;
    int kind = isaac_lua_endclass_index_fast(L, &gfn, &guv, &was_ec);
    if (kind == 1) {
        lua_pushvalue(L, 1);
        lua_call(L, 1, 1);
        return 1;
    }
    if (kind == 0 || kind == 2) return 1;
    lua_pushnil(L);
    return 1;
}
/* a getter that makes a new value userdata the way luabridge does: a pointer
 * to its own storage first, then the value */
static int selftest_ix_selfptr(lua_State *L) {
    unsigned char *u = lua_newuserdata(L, 12);
    uint32_t self = (uint32_t)(uintptr_t)(u + 4), v = 0x3f800000u;
    memcpy(u, &self, 4); memcpy(u + 4, &v, 4); memcpy(u + 8, &v, 4);
    return 1;
}
static int selftest_ix_newobj(lua_State *L) {
    void *u = lua_newuserdata(L, 8);
    memset(u, 0x5a, 8);
    lua_pushvalue(L, 1);
    lua_setmetatable(L, -2);
    return 1;
}
/* Round 114 (native __gc): an object with a vtable word, and the stand-in for the lifted __gc */
static unsigned g_gcn_calls;
static uint32_t g_gcn_va, g_gcn_store;
static int g_gcn_top;
static int selftest_gcn_new(lua_State *L) {            /* (metatable, vtable) -> a 16-byte object */
    uint32_t vt = (uint32_t)lua_tointeger(L, 2);
    unsigned char *u = lua_newuserdata(L, 16);
    memset(u, 0x5a, 16);
    memcpy(u, &vt, 4);
    lua_pushvalue(L, 1);
    lua_setmetatable(L, -2);
    return 1;
}
/* the same through the game's lua_setmetatable (host_lua.c 1e) */
extern int isaac_lua_setmetatable(lua_State *L, int idx);
static int selftest_gcn_newgame(lua_State *L) {
    uint32_t vt = (uint32_t)lua_tointeger(L, 2);
    unsigned char *u = lua_newuserdata(L, 16);
    memset(u, 0x5a, 16);
    memcpy(u, &vt, 4);
    lua_pushvalue(L, 1);
    isaac_lua_setmetatable(L, -2);
    return 1;
}
static int selftest_gcn_vt(lua_State *L) {
    uint32_t vt;
    memcpy(&vt, lua_touserdata(L, 1), 4);
    lua_pushinteger(L, (lua_Integer)vt);
    return 1;
}
static int selftest_gcn_guest(lua_State *L, uint32_t va, unsigned slot) {
    (void)slot;
    ++g_gcn_calls; g_gcn_va = va; g_gcn_top = lua_gettop(L);
    if (g_gcn_store && lua_type(L, 1) == LUA_TUSERDATA) memcpy(lua_touserdata(L, 1), &g_gcn_store, 4);
    return 0;
}
static unsigned g_ix_lifted;
static int g_ix_top, g_ix_ref_wrong;
/* the stand-in for the lifted function on the ways the native one leaves */
static int selftest_ix_lifted(lua_State *L, uint32_t va, unsigned slot) {
    (void)slot;
    ++g_ix_lifted;
    g_ix_top = lua_gettop(L);
    lua_pushstring(L, va == 0x0085cd40u ? "LIFTED" : "WRONG VA");
    return 1;
}
/* the lifted function's answer for verify mode, by a lookup written in Lua
 * (absolute indices only: verify calls it with the native find above [2]) */
static int selftest_ix_reference(lua_State *L, uint32_t va, unsigned slot) {
    (void)va; (void)slot;
    if (g_ix_ref_wrong) { lua_pushstring(L, "wrong"); return 1; }
    if (luaL_dostring(L,
            "__ix_ref = __ix_ref or function(o, k)\n"
            "  local c = getmetatable(o)\n"
            "  while true do\n"
            "    local v = rawget(c, k) if v ~= nil then return v end\n"
            "    local pg = rawget(c, '__propget') local g = pg and rawget(pg, k) if g then return g(o) end\n"
            "    c = rawget(c, '__parent') if c == nil then return nil end\n"
            "  end\n"
            "end") != LUA_OK) { lua_pushnil(L); return 1; }
    lua_getglobal(L, "__ix_ref");
    lua_pushvalue(L, 1);
    lua_pushvalue(L, 2);
    lua_call(L, 2, 1);
    return 1;
}
/* luaL_error raises, so it is called from inside a protected call: a C
 * function that sets up the guest frame the game's require would, and calls
 * the shim. The upvalues are the guest addresses of the format and its two
 * string arguments. */
void imp_lua5_3_3r__luaL_error(CpuState *restrict cpu);
static int selftest_raise_through_shim(lua_State *L) {
    CpuState c;
    memset(&c, 0, sizeof c);
    c.ESP = ISAAC_STACK_TOP_VA - 0x2000;
    isaac_w32(c.ESP, 0xDEADBEEF);
    isaac_w32(c.ESP + 4, isaac_va(L));
    isaac_w32(c.ESP + 8, (uint32_t)lua_tointegerx(L, lua_upvalueindex(1), NULL));
    isaac_w32(c.ESP + 12, (uint32_t)lua_tointegerx(L, lua_upvalueindex(2), NULL));
    isaac_w32(c.ESP + 16, (uint32_t)lua_tointegerx(L, lua_upvalueindex(3), NULL));
    imp_lua5_3_3r__luaL_error(&c);
    return 0;
}

/* Round 100: guest C functions that re-enter Lua, reached through the
 * trampolines. NEST fills its frame with its own marker and calls itself once
 * through lua_getglobal + lua_callk, the way the game's include runs a file
 * that calls include; RAISE raises through luaL_error. Both keep
 * g_guest_call_esp the way the real isaac_guest_call does. */
#define SELFTEST_LUA_NEST  0xDEAD0010u
#define SELFTEST_LUA_RAISE 0xDEAD0011u
void imp_lua5_3_3r__lua_getglobal(CpuState *restrict cpu);
void imp_lua5_3_3r__lua_callk(CpuState *restrict cpu);
uint32_t isaac_lua_nest_probe(unsigned *shims, unsigned *calls);
extern uint32_t g_guest_call_esp;
static uint32_t g_nest_name, g_nest_esp[4], g_raise_fmt, g_raise_esp[8];
static unsigned g_nest_calls, g_raise_calls;
static int g_nest_frame_intact = -1;
static void selftest_lua_guest(uint32_t va, CpuState *cpu) {
    const uint32_t L = isaac_r32(cpu->ESP + 4);
    CpuState c;
    memset(&c, 0, sizeof c);
    if (va == SELFTEST_LUA_RAISE) {
        if (g_raise_calls < 8) g_raise_esp[g_raise_calls] = cpu->ESP;
        ++g_raise_calls;
        c.ESP = cpu->ESP - 0x100u;
        isaac_w32(c.ESP, 0xDEADBEEF);
        isaac_w32(c.ESP + 4, L);
        isaac_w32(c.ESP + 8, g_raise_fmt);
        imp_lua5_3_3r__luaL_error(&c);             /* raises: does not return */
        return;
    }
    const unsigned me = g_nest_calls++;
    if (me < 4) g_nest_esp[me] = cpu->ESP;
    for (uint32_t a = cpu->ESP - 0x80u; a < cpu->ESP; a += 4) isaac_w32(a, 0xC0DE0000u | me);
    if (me == 0) {
        c.ESP = cpu->ESP - 0xC0u;                  /* below its locals */
        isaac_w32(c.ESP, 0xDEADBEEF);
        isaac_w32(c.ESP + 4, L);
        isaac_w32(c.ESP + 8, g_nest_name);
        imp_lua5_3_3r__lua_getglobal(&c);
        for (unsigned k = 2; k <= 5; ++k) isaac_w32(c.ESP + 4u * k, 0);   /* nargs nresults ctx k */
        imp_lua5_3_3r__lua_callk(&c);
        g_nest_frame_intact = 1;
        for (uint32_t a = cpu->ESP - 0x80u; a < cpu->ESP; a += 4)
            if (isaac_r32(a) != 0xC0DE0000u) g_nest_frame_intact = 0;
    }
    cpu->EAX = 0;
}
#endif

/* Provided by the host layer TUs under test. */
void     isaac_heap_report(void);
uint64_t isaac_heap_peak(void);
void     isaac_cxx_report(void);
void     isaac_module_report(void);
unsigned isaac_stub_record_count(void);
uint32_t isaac_call_site_from_return(uint32_t ret);

/* Externs the host layer expects from the lifted module. The standalone
 * dispatcher exposes only the real native destructor used by the thunk test. */
void sub_00a67fd0(CpuState *restrict cpu);
int isaac_lifted_dispatch(uint32_t va, CpuState *restrict cpu) {
    if (va != 0x00a67fd0u) return 0;
    sub_00a67fd0(cpu);
    return 1;
}
/* Section 17 (msvcp140) points fake streambuf vtable slots at these marker
 * VAs; a "virtual call" into the guest then answers like the base class:
 * EOF from underflow/uflow/overflow, 0 from sync. */
#define SELFTEST_VCALL_EOF  0xDEAD0001u
#define SELFTEST_VCALL_ZERO 0xDEAD0002u
static unsigned g_vcalls;
static uint32_t g_coop_mock_ep;
static uint32_t g_coop_mock_game;
static uint32_t g_coop_mock_log[8];
static unsigned g_coop_mock_n;
static int32_t  g_coop_mock_spawn_type = -1;
static int32_t  g_coop_mock_set_slot = -1;
static int32_t  g_coop_mock_start_ptype = -1;
static int32_t  g_coop_mock_start_diff = -1;
static uint32_t g_coop_mock_start_chal = 0xFFFFFFFFu;
void isaac_guest_call(uint32_t va, CpuState *restrict cpu) {
    ++g_vcalls;
    if (!cpu) return;
#ifdef ISAAC_SELFTEST_HAVE_LUA
    if (va == SELFTEST_LUA_NEST || va == SELFTEST_LUA_RAISE) {
        const uint32_t esp_saved = g_guest_call_esp;
        g_guest_call_esp = cpu->ESP;
        selftest_lua_guest(va, cpu);
        g_guest_call_esp = esp_saved;
        return;
    }
#endif
    if (g_coop_mock_ep && (va == 0x009b9cd0u || va == 0x007a6450u || va == 0x009a8620u || va == 0x007bc740u || va == 0x009e9320u || va == 0x00958aa0u)) {
        if (g_coop_mock_n < 8u) g_coop_mock_log[g_coop_mock_n++] = va;
        if (va == 0x009b9cd0u) {
            g_coop_mock_spawn_type = (int32_t)isaac_r32(cpu->ESP + 4u);
            uint32_t pe = isaac_r32(g_coop_mock_game + 0x1baacu);
            isaac_w32(pe, g_coop_mock_ep);
            isaac_w32(g_coop_mock_game + 0x1baacu, pe + 4u);
            cpu->EAX = g_coop_mock_ep;
            return;
        }
        if (va == 0x007a6450u) {
            g_coop_mock_set_slot = (int32_t)isaac_r32(cpu->ESP + 4u);
            isaac_w32(cpu->ECX + 0x1618u, (uint32_t)g_coop_mock_set_slot);
            cpu->EAX = 0u;
            return;
        }
        if (va == 0x00958aa0u) {
            g_coop_mock_start_ptype = (int32_t)isaac_r32(cpu->ESP + 4u);
            g_coop_mock_start_chal  = isaac_r32(cpu->ESP + 8u);
            g_coop_mock_start_diff  = (int32_t)isaac_r32(cpu->ESP + 0x68u);
            cpu->EAX = 0u;
            return;
        }
        cpu->EAX = 0u;
        return;
    }
    if (va == SELFTEST_VCALL_EOF) { cpu->EAX = 0xFFFFFFFFu; return; }
    cpu->EAX = 0;
}
static int g_image_loaded;
int isaac_image_is_loaded(void) { return g_image_loaded; }

/* Load the real memory image so the RTTI walk runs on real descriptors.
 * Built with -sNODERAWFS=1, so fopen reaches the actual filesystem. */
static void load_image(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { printf("      image: cannot open %s\n", path); return; }
    size_t n = fread(isaac_g(ISAAC_IMAGE_BASE), 1, ISAAC_IMAGE_SIZE, f);
    fclose(f);
    g_image_loaded = (n > 0x1000 && isaac_r16(ISAAC_IMAGE_BASE) == 0x5A4D);
    printf("      image: %zu bytes at 0x%08x, MZ=%s\n", n, ISAAC_IMAGE_BASE,
           g_image_loaded ? "yes" : "NO");
}

static int g_fail;
static void check(int cond, const char *what) {
    if (!cond) {
        printf("FAIL  %s\n", what);
        ++g_fail;
    } else {
        printf("ok    %s\n", what);
    }
}

/* Round 93: the render gate (host_shims_win.c), driven with exact instants. */
void isaac_render_gate_reset(void);
void isaac_render_gate_resumed(double now_ms);
void isaac_render_gate_slept(double ms);
double isaac_render_gate_update_ms(void);
double isaac_yield_take_slept(void);
double isaac_yield_work_ms(double now_ms, double resumed_ms, double slept_ms);
void isaac_render_gate_presenting(double now_ms);
int isaac_render_gate_decide(double now_ms, int have_game, uint32_t game_ticks);
uint32_t isaac_render_gate_skipped(void);
double isaac_render_gate_wait_ms(void);
double isaac_render_gate_carry_ms(void);
double isaac_render_gate_pace_ms(double now_ms);
uint32_t isaac_render_gate_intervals(int cls, double *mean_ms, double *max_ms);
/* Round 111: an in-between pass that holds a new press is drawn */
int isaac_render_gate_decide_input(double now_ms, int have_game, uint32_t game_ticks, int input_edge);
uint32_t isaac_render_gate_kept(void);
uint32_t isaac_render_gate_drawn(void);
int isaac_input_keyboard_edge(const uint8_t *cur, const uint8_t *prev, uint32_t n);
int isaac_input_pad_edge(const uint32_t w[8]);
int isaac_input_edge_now(void);
/* Round 95: the C++ catch the host carries out (host_shims_eh.c), on tables
 * laid out the way MSVC lays them out, in a scratch corner of the guest. */
static void eh_str(uint32_t va, const char *s) { for (; *s; ++s, ++va) *(uint8_t *)isaac_g(va) = (uint8_t)*s; *(uint8_t *)isaac_g(va) = 0; }
static void eh_thunk(uint32_t va, uint32_t fi, int indirect) {
    uint8_t *b = (uint8_t *)isaac_g(va);
    b[0] = 0xB8; memcpy(b + 1, &fi, 4);
    if (indirect) { b[5] = 0xFF; b[6] = 0x25; memset(b + 7, 0, 4); } else { b[5] = 0xE9; memset(b + 6, 0, 4); }
}
/* the /GS form this image uses (0x00b04ecd): nop nop, a cookie check, then the pair */
static void eh_thunk_gs(uint32_t va, uint32_t fi) {
    static const uint8_t pre[] = {0x90, 0x90, 0x8b, 0x54, 0x24, 0x08, 0x8d, 0x42, 0x0c, 0x8b, 0x4a, 0xcc,
                                  0x33, 0xc8, 0xe8, 0x00, 0x00, 0x00, 0x00};
    memcpy(isaac_g(va), pre, sizeof pre);
    eh_thunk(va + (uint32_t)sizeof pre, fi, 0);
}
static void eh_w(uint32_t va, const uint32_t *v, unsigned n) { for (unsigned i = 0; i < n; ++i) isaac_w32(va + 4u * i, v[i]); }
static void test_eh(void) {
    const uint32_t S = ISAAC_STACK_TOP_VA - 0x30000u;
    const uint32_t TD_LUA = S, TD_STD = S + 0x40u, TD_OTHER = S + 0x80u, TD_STD2 = S + 0xc0u;
    eh_str(TD_LUA + 8u, ".?AVLuaException@luabridge@@");
    eh_str(TD_STD + 8u, ".?AVexception@std@@");
    eh_str(TD_OTHER + 8u, ".?AVother@@");
    eh_str(TD_STD2 + 8u, ".?AVexception@std@@");                 /* the same type, another descriptor */
    const uint32_t CT1 = S + 0x100u, CT2 = S + 0x120u, CTA = S + 0x140u, TI = S + 0x150u;
    { const uint32_t v[] = {0, TD_LUA, 0, 0xFFFFFFFFu, 0, 0x28, 0}; eh_w(CT1, v, 7); }
    { const uint32_t v[] = {0, TD_STD, 4, 0xFFFFFFFFu, 0, 0x0c, 0}; eh_w(CT2, v, 7); }
    { const uint32_t v[] = {2, CT1, CT2}; eh_w(CTA, v, 3); }
    { const uint32_t v[] = {0, 0x0085c1d0u, 0, CTA}; eh_w(TI, v, 4); }
    const uint32_t FI0 = S + 0x300u, FI1 = S + 0x380u, FI2 = S + 0x440u;
    const uint32_t H0 = S + 0x200u, H1 = S + 0x220u;
    { const uint32_t v[] = {0x19930522u, 1, S + 0x340u, 0, 0}; eh_w(FI0, v, 5); }
    { const uint32_t v[] = {0x19930522u, 1, S + 0x360u, 1, S + 0x3c0u}; eh_w(FI1, v, 5); }
    { const uint32_t v[] = {0, 0, 1, 1, S + 0x400u}; eh_w(S + 0x3c0u, v, 5); }                  /* try 0..0 */
    { const uint32_t v[] = {9, TD_OTHER, 0xFFFFFFE8u, 0x00111111u}; eh_w(S + 0x400u, v, 4); }   /* catch (const other &) */
    { const uint32_t v[] = {0x19930522u, 4, S + 0x420u, 1, S + 0x480u}; eh_w(FI2, v, 5); }
    { const uint32_t v[] = {1, 2, 3, 2, S + 0x4c0u}; eh_w(S + 0x480u, v, 5); }                  /* try 1..2, two catches */
    { const uint32_t v[] = {9, TD_OTHER, 0xFFFFFFE4u, 0x00222222u,
                            9, TD_STD2, 0xFFFFFFE4u, 0x00860826u}; eh_w(S + 0x4c0u, v, 8); }
    const uint32_t H2 = S + 0x260u;
    eh_thunk(H0, FI0, 0); eh_thunk(H1, FI1, 1); eh_thunk_gs(H2, FI2);
    const uint32_t N0 = S + 0x1000u, N1 = S + 0x1100u, N2 = S + 0x1200u;
    { const uint32_t v[] = {N1, H0, 0}; eh_w(N0, v, 3); }
    { const uint32_t v[] = {N2, H1, 0}; eh_w(N1, v, 3); }
    { const uint32_t v[] = {0xFFFFFFFFu, H2, 1}; eh_w(N2, v, 3); }

    isaac_eh_plan_t p;
    check(isaac_eh_funcinfo(H0) == FI0 && isaac_eh_funcinfo(H1) == FI1, "eh: an __ehhandler thunk names its FuncInfo (jmp rel32 or jmp [slot])");
    check(isaac_eh_funcinfo(H2) == FI2, "eh: past the /GS cookie check this image's thunks open with");
    check(isaac_eh_funcinfo(S + 0x150u) == 0u, "eh: anything else is not a C++ frame");
    check(isaac_eh_plan(N0, TI, 0xFFFFFFFFu, &p) == 1 && p.node == N2 && p.ebp == N2 + 0xcu,
          "eh: the third frame catches it");
    check(p.handler == 0x00860826u && p.disp == 0xFFFFFFE4u && p.adjectives == 9u,
          "eh: by its second handler (the first is for another type)");
    check(p.mdisp == 4u && p.ptype == TD_STD2, "eh: as std::exception, matched by the decorated name, at that base's displacement");
    check(p.state == 1 && p.try_low == 1 && p.try_high == 2, "eh: the try block covering state 1");
    check(p.n_nested == 2u && p.nested_node[0] == N0 && p.nested_node[1] == N1 && p.nested_funcinfo[1] == FI1,
          "eh: the thrower and the frame whose catch did not match are unwound first");
    check(isaac_eh_plan(N0, TI, N2 + 0xcu, &p) == 0, "eh: a catching frame outside the innermost guest call is not taken");
    isaac_w32(N2 + 8u, 0u);
    check(isaac_eh_plan(N0, TI, 0xFFFFFFFFu, &p) == 0, "eh: a frame in a state no try covers does not catch");
    isaac_w32(N2 + 8u, 3u);
    check(isaac_eh_plan(N0, TI, 0xFFFFFFFFu, &p) == 0, "eh: nor one past the try (state 3, the catch's own)");
    isaac_w32(N2 + 8u, 1u);
    isaac_w32(S + 0x4c0u + 16u + 4u, 0u);                           /* the second handler becomes catch (...) */
    check(isaac_eh_plan(N0, TI, 0xFFFFFFFFu, &p) == 1 && p.ptype == 0u && p.mdisp == 0u, "eh: catch (...) takes anything");
    { const uint32_t v[] = {0, TD_LUA, 0xFFFFFFE4u, 0x00860826u}; eh_w(S + 0x4c0u + 16u, v, 4); }
    check(isaac_eh_plan(N0, TI, 0xFFFFFFFFu, &p) == 0, "eh: a catch by value is not carried out");
    { const uint32_t v[] = {8, TD_LUA, 0xFFFFFFE4u, 0x00860826u}; eh_w(S + 0x4c0u + 16u, v, 4); }
    isaac_w32(N1 + 4u, S + 0x150u);                                 /* the middle frame is not C++ */
    check(isaac_eh_plan(N0, TI, 0xFFFFFFFFu, &p) == 0, "eh: a frame that is not C++ stops the walk");
    isaac_w32(N1 + 4u, H1);
    isaac_w32(FI2, 0x19930519u);
    check(isaac_eh_plan(N0, TI, 0xFFFFFFFFu, &p) == 0, "eh: a FuncInfo without the magic is not read");
    isaac_w32(FI2, 0x19930522u);
    check(isaac_eh_plan(N0, TI, 0xFFFFFFFFu, &p) == 1 && p.mdisp == 0u && p.ptype == TD_LUA, "eh: and with it, LuaException itself");

    /* the continuation epilogues, on a frame built by hand */
    CpuState c; memset(&c, 0, sizeof c);
    const uint32_t F = S + 0x2000u;
    isaac_w32(F, 0x0BADF00Du); isaac_w32(F + 4u, 0x00ABCDEFu);       /* saved ebp, return address */
    isaac_w32(F - 0xcu, 0x01234560u); isaac_w32(F - 0x14u, 0x00001234u);
    const uint32_t sp = F - 0x40u;                                  /* the pushes, below the locals */
    { const uint32_t v[] = {0xEC, 0xED, 0xE5, 0xEB}; eh_w(sp, v, 4); }   /* ecx edi esi ebx */
    c.EBP = F; c.ESP = sp; c.EAX = 0x00865d9eu;
    check(isaac_eh_tail(0x00865d9eu, &c) == 1 && c.EAX == 0x1234u && c.EIP == 0x00ABCDEFu && c.ESP == F + 8u + 8u,
          "eh: GetPill's continuation returns its local and pops 8");
    check(c.EBX == 0xEBu && c.ESI == 0xE5u && c.EDI == 0xEDu && c.ECX == 0xECu && c.EBP == 0x0BADF00Du,
          "eh: and restores the registers its prologue saved");
    check(isaac_r32(ISAAC_TEB_VA) == 0x01234560u, "eh: and fs:[0] from [ebp-0xc]");
    isaac_w32(F - 0x11u, 0x000000A5u);
    c.EBP = F; c.ESP = sp; c.EAX = 0x00864d61u;
    check(isaac_eh_tail(0x00864d61u, &c) == 1 && c.EAX == 0x00864da5u && c.ESP == F + 8u + 0x10u,
          "eh: the bool action hook returns the byte it held, in AL only");
    /* the aligned frame: ebx holds the pre-alignment esp */
    const uint32_t G = F + 0x100u;
    isaac_w32(G - 0x14u, 0x00000000u);
    isaac_w32(G - 0x1cu, 0x00007777u);
    isaac_w32(G, 0x0BADBEEFu);
    const uint32_t outer = G + 0x40u;
    isaac_w32(G - 0x14u, outer);
    isaac_w32(outer, 0x0000EB0Bu); isaac_w32(outer + 4u, 0x00FEDCBAu);
    { const uint32_t v[] = {0xEC, 0xED, 0xE5}; eh_w(G - 0x40u, v, 3); }
    c.EBP = G; c.ESP = G - 0x40u; c.EAX = 0x008659f9u;
    check(isaac_eh_tail(0x008659f9u, &c) == 1 && c.EAX == 0x7777u && c.EBX == 0xEB0Bu && c.EIP == 0x00FEDCBAu
          && c.ESP == outer + 8u + 8u && c.EBP == 0x0BADBEEFu && c.ESI == 0xE5u,
          "eh: GetTrinket's aligned frame returns its local through mov esp,ebx");
    /* PreEntitySpawn (0x00864abc), the tail a mod's error in MC_PRE_ENTITY_SPAWN takes
     * (angels-drop-items in every Secret Exit room): mov ebx,[ebp-0x14]; fs:[0] from
     * [ebp-0xc]; pop ecx/edi/esi; mov esp,ebp; pop ebp; mov esp,ebx; pop ebx; ret 0x1c.
     * The function returns nothing (its results go out through pointers): EAX stays. */
    isaac_w32(G - 0xcu, 0x0FEDC0C0u);
    { const uint32_t v[] = {0xEC, 0xED, 0xE5}; eh_w(G - 0x40u, v, 3); }
    c.EBP = G; c.ESP = G - 0x40u; c.EAX = 0x00864abcu; c.EBX = 0u;
    check(isaac_eh_tail(0x00864abcu, &c) == 1 && c.EAX == 0x00864abcu && c.EBX == 0xEB0Bu && c.EIP == 0x00FEDCBAu
          && c.ESP == outer + 8u + 0x1cu && c.EBP == 0x0BADBEEFu && c.ESI == 0xE5u && c.EDI == 0xEDu && c.ECX == 0xECu
          && isaac_r32(ISAAC_TEB_VA) == 0x0FEDC0C0u,
          "eh: PreEntitySpawn's aligned frame restores fs:[0] and its registers and returns with ret 0x1c");
    /* Round 101: GetShaderParams. The arm a thrown callback takes (no table
     * referenced yet: [ebp-0x20] still -1) writes {L, LUA_NOREF} through the
     * result pointer at [ebp+8], returns it and pops 8; the arm with a
     * reference runs calls and stays untranslated. */
    {
        const uint32_t out = S + 0x2400u, L0 = 0x00123450u;
        isaac_w32(F + 8u, out); isaac_w32(out, 0xAAAAAAAAu); isaac_w32(out + 4u, 0xBBBBBBBBu);
        isaac_w32(F - 0x24u, L0);
        isaac_w32(F - 0x20u, 7u);                                    /* a reference was taken */
        c.EBP = F; c.ESP = sp; c.EAX = 0x00865602u;
        check(isaac_eh_tail(0x00865602u, &c) == 0 && isaac_r32(out) == 0xAAAAAAAAu && c.ESP == sp,
              "eh: GetShaderParams with a table already referenced is left alone, untouched");
        isaac_w32(F - 0x20u, 0xFFFFFFFFu);
        c.EBP = F; c.ESP = sp; c.EAX = 0x00865602u;
        check(isaac_eh_tail(0x00865602u, &c) == 1 && c.EAX == out && isaac_r32(out) == L0 && isaac_r32(out + 4u) == 0xFFFFFFFFu,
              "eh: GetShaderParams after a thrown callback answers {L, LUA_NOREF} through its result pointer");
        check(c.EIP == 0x00ABCDEFu && c.ESP == F + 8u + 8u && c.EBX == 0xEBu && c.ESI == 0xE5u && c.EDI == 0xEDu && c.EBP == 0x0BADF00Du,
              "eh: and returns through its own epilogue, ret 8");
    }
}

/* Round 124 (issue 18): the ending videos' frames are GL_RGB rows written into
 * a GL_RGBA texture, which WebGL2 refuses; the web glTexSubImage2D widens them.
 * What it decides from: the level-0 internal format per texture name (exact,
 * forgotten on delete), the one mismatch it widens, and the widening itself
 * (source rows padded to the unpack alignment, alpha 0xff). */
uint32_t isaac_glc_tex_ifmt(uint32_t name);
int isaac_gl_sub_rgb_into_rgba(uint32_t ifmt, uint32_t format, uint32_t type);
size_t isaac_gl_rgb_rows_to_rgba(const uint8_t *src, uint32_t w, uint32_t rows, uint32_t align, uint8_t *dst);
static void test_gl_rgb_widen(void) {
    isaac_glc_reset();
    isaac_glc_tex_active(0x84C0u);
    isaac_glc_tex_bind(0x0DE1u, 9); isaac_glc_tex_image(0x0DE1u); isaac_glc_tex_shape(0x0DE1u, 0, 0x1908u, 1024, 1024);
    isaac_glc_tex_bind(0x0DE1u, 4105); isaac_glc_tex_image(0x0DE1u); isaac_glc_tex_shape(0x0DE1u, 0, 0x1907u, 64, 64);   /* 9 + 4096: the shape table's same slot */
    isaac_glc_tex_bind(0x0DE1u, 9); isaac_glc_tex_image(0x0DE1u); isaac_glc_tex_shape(0x0DE1u, 1, 0x1907u, 512, 512);   /* level 1 says nothing about level 0 */
    check(isaac_glc_tex_ifmt(9) == 0x1908u && isaac_glc_tex_ifmt(4105) == 0x1907u,
          "rgb widen: each texture's level-0 internal format is kept by name, a colliding name included");
    check(isaac_glc_tex_ifmt(10) == 0u && isaac_glc_tex_ifmt(0) == 0u && isaac_glc_tex_ifmt(0x7fffffffu) == 0u,
          "rgb widen: a name never given an image is not known");
    isaac_glc_tex_delete(9);
    check(isaac_glc_tex_ifmt(9) == 0u && isaac_glc_tex_ifmt(4105) == 0x1907u, "rgb widen: a deleted texture is forgotten, the other kept");
    check(isaac_gl_sub_rgb_into_rgba(0x1908u, 0x1907u, 0x1401u) && isaac_gl_sub_rgb_into_rgba(0x8058u, 0x1907u, 0x1401u),
          "rgb widen: GL_RGB / UNSIGNED_BYTE rows into an RGBA or RGBA8 texture are widened (the video frame upload)");
    check(!isaac_gl_sub_rgb_into_rgba(0x1908u, 0x1908u, 0x1401u) && !isaac_gl_sub_rgb_into_rgba(0x1907u, 0x1907u, 0x1401u)
          && !isaac_gl_sub_rgb_into_rgba(0u, 0x1907u, 0x1401u) && !isaac_gl_sub_rgb_into_rgba(0x1908u, 0x1907u, 0x1406u)
          && !isaac_gl_sub_rgb_into_rgba(0x1908u, 0x11907u, 0x1401u),
          "rgb widen: matching formats, an unknown texture, another type or a wide format word are forwarded as they are");
    {
        /* 3x2 RGB, rows of 9 bytes padded to 12 at alignment 4; the pad bytes must not leak */
        const uint8_t src[24] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 0xee, 0xee, 0xee,  10, 11, 12, 13, 14, 15, 16, 17, 18, 0xee, 0xee, 0xee };
        uint8_t dst[26];
        memset(dst, 0x55, sizeof dst);
        size_t n = isaac_gl_rgb_rows_to_rgba(src, 3, 2, 4, dst);
        const uint8_t want[24] = { 1, 2, 3, 255, 4, 5, 6, 255, 7, 8, 9, 255,  10, 11, 12, 255, 13, 14, 15, 255, 16, 17, 18, 255 };
        check(n == 24u && !memcmp(dst, want, 24) && dst[24] == 0x55 && dst[25] == 0x55,
              "rgb widen: RGB rows padded to the unpack alignment come out as packed RGBA with alpha 255, nothing written past");
        uint8_t two[16];
        n = isaac_gl_rgb_rows_to_rgba(src, 2, 2, 1, two);   /* alignment 1: rows of 6 bytes back to back */
        check(n == 16u && two[0] == 1 && two[4] == 4 && two[7] == 255 && two[8] == 7 && two[9] == 8 && two[10] == 9 && two[12] == 0xee,
              "rgb widen: at alignment 1 the second row starts at byte 6");
    }
    isaac_glc_reset();
}

/* Round 94: a sliced job asleep until wake_ms sits out a frame at now_ms. */
int isaac_threads_napping(double wake_ms, double now_ms);
/* Round 97: textures that reach the GPU when first used (host_gl_lazy.c). The
 * codec gives back exactly what it kept; the table keeps, gives back and drops. */
static uint32_t g_up_calls, g_up_args[8], g_up_allocs, g_up_bands, g_up_bad, g_up_w, g_up_h;
static uint8_t *g_up_px;
/* the GL side, as a picture: a level allocated (no pixels) or uploaded whole,
 * and bands of rows written into the level allocated before them */
static void lazy_capture(uint32_t target, uint32_t level, uint32_t ifmt, uint32_t w, uint32_t h,
                         uint32_t border, uint32_t format, uint32_t type, uint32_t y, uint32_t rows, const uint8_t *px) {
    uint32_t a[8] = { target, level, ifmt, w, h, border, format, type };
    memcpy(g_up_args, a, sizeof a);
    ++g_up_calls;
    if (!px || (y == 0 && rows == h)) {
        free(g_up_px);
        g_up_px = (uint8_t *)calloc((size_t)w * h, 4u);
        g_up_w = w; g_up_h = h;
        if (!px) { ++g_up_allocs; return; }
    } else {
        ++g_up_bands;
        if (!g_up_px || w != g_up_w || h != g_up_h || y + rows > h) { ++g_up_bad; return; }   /* a band with no level */
    }
    if (g_up_px) memcpy(g_up_px + (size_t)y * w * 4u, px, (size_t)rows * w * 4u);
}
static void test_lazy_textures(void) {
    enum { W = 256, H = 256, N = W * H };
    uint8_t *glyph = (uint8_t *)calloc(N, 4), *sprite = (uint8_t *)calloc(N, 4), *noise = (uint8_t *)malloc(N * 4);
    uint8_t *back = (uint8_t *)malloc(N * 4), *code = (uint8_t *)malloc(N * 8);
    uint32_t seed = 12345u;
    for (int i = 0; i < N * 4; ++i) { seed = seed * 1103515245u + 12345u; noise[i] = (uint8_t)(seed >> 16); }
    /* a glyph page: premultiplied white, antialiased edges, rows of nothing between */
    for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) {
        int cell = ((y % 32) < 24 && (x % 16) < 12 && ((x / 16 + y / 32) % 3));
        uint8_t a = cell ? (uint8_t)(((x * 37 + y * 11) % 255) | 1) : 0;
        memset(glyph + (y * W + x) * 4, a, 4);
    }
    /* a sprite sheet: colour, mostly transparent */
    for (int y = 40; y < 90; ++y) for (int x = 30; x < 120; ++x) {
        uint8_t *p = sprite + (y * W + x) * 4;
        p[0] = (uint8_t)(x * 2); p[1] = (uint8_t)(y * 3); p[2] = 77; p[3] = 255;
    }
    check(isaac_lazy_gray(glyph, N) && !isaac_lazy_gray(sprite, N) && !isaac_lazy_gray(noise, N),
          "lazy textures: a premultiplied white glyph page is gray, a colour sprite and noise are not");
    size_t lg = isaac_lazy_encode(glyph, N, 1, NULL), ls = isaac_lazy_encode(sprite, N, 0, NULL), ln = isaac_lazy_encode(noise, N, 0, NULL);
    check(lg < (size_t)N * 2 && ls < (size_t)N && ln > (size_t)N * 2,
          "lazy textures: the glyph page and the sprite code under half their RGBA, noise does not");
    check(isaac_lazy_encode(glyph, N, 1, code) == lg && isaac_lazy_decode(code, lg, 1, back, N) && !memcmp(back, glyph, N * 4),
          "lazy textures: the glyph page comes back exactly (one byte per pixel)");
    check(isaac_lazy_encode(sprite, N, 0, code) == ls && isaac_lazy_decode(code, ls, 0, back, N) && !memcmp(back, sprite, N * 4),
          "lazy textures: the sprite comes back exactly (whole pixels)");
    check(isaac_lazy_encode(noise, N, 0, code) == ln && isaac_lazy_decode(code, ln, 0, back, N) && !memcmp(back, noise, N * 4),
          "lazy textures: noise comes back exactly too (literal runs)");
    {   /* round 117: coded in one pass into a buffer of a given size */
        extern size_t isaac_lazy_encode_cap(const uint8_t *px, uint32_t npix, int gray, uint8_t *out, size_t cap);
        uint8_t *one = (uint8_t *)malloc(N * 8);
        memset(one, 0xA5, N * 8);
        check(isaac_lazy_encode_cap(sprite, N, 0, one, ls + 8) == ls && isaac_lazy_encode(sprite, N, 0, code) == ls && !memcmp(one, code, ls)
              && one[ls] == 0xA5,
              "lazy textures: coded into a buffer with room, the code is the same bytes and nothing more is written");
        memset(one, 0xA5, N * 8);
        int over = isaac_lazy_encode_cap(sprite, N, 0, one, ls - 1) == (size_t)-1, clean = 1;
        for (size_t k = ls - 1; k < ls + 64; ++k) if (one[k] != 0xA5) clean = 0;
        check(over && clean, "lazy textures: a buffer one byte short is refused, and nothing is written past it");
        memset(one, 0xA5, N * 8);
        over = isaac_lazy_encode_cap(noise, N, 0, one, (size_t)N * 2) == (size_t)-1; clean = 1;
        for (size_t k = (size_t)N * 2; k < (size_t)N * 2 + 64; ++k) if (one[k] != 0xA5) clean = 0;
        check(over && clean, "lazy textures: noise into half its RGBA is refused the same way");
        check(isaac_lazy_encode_cap(glyph, N, 1, one, lg + 8) == lg && isaac_lazy_decode(one, lg, 1, back, N) && !memcmp(back, glyph, N * 4),
              "lazy textures: and a gray page coded in one pass comes back exactly");
        free(one);
    }
    {   /* runs at both ends, of every length around the repeat threshold */
        uint8_t edge[64 * 4];
        for (int i = 0; i < 64; ++i) { uint8_t v = (uint8_t)(i < 3 ? 9 : i < 5 ? 1 : i < 13 ? 2 : i < 20 ? i : 200); memset(edge + i * 4, v, 4); }
        size_t le = isaac_lazy_encode(edge, 64, 1, code);
        uint8_t eb[64 * 4];
        check(isaac_lazy_decode(code, le, 1, eb, 64) && !memcmp(eb, edge, sizeof edge), "lazy textures: short and long runs at both ends");
        size_t lc = isaac_lazy_encode(edge, 64, 0, code);
        check(isaac_lazy_decode(code, lc, 0, eb, 64) && !memcmp(eb, edge, sizeof edge), "lazy textures: the same as whole pixels");
        check(!isaac_lazy_decode(code, lc - 1, 0, eb, 64) && !isaac_lazy_decode(code, lc, 0, eb, 63) && !isaac_lazy_decode(code, lc, 0, eb, 65),
              "lazy textures: a cut code, or a code for another size, is refused");
        /* a code for more pixels than the buffer holds is refused before it writes past it */
        uint8_t small[48 * 4 + 16];
        memset(small, 0xA5, sizeof small);
        size_t lw = isaac_lazy_encode(edge, 64, 0, code);
        int ok = isaac_lazy_decode(code, lw, 0, small, 48), guard = 1;
        for (size_t g = 48 * 4; g < sizeof small; ++g) guard &= small[g] == 0xA5;
        check(!ok && guard, "lazy textures: a code longer than the texture never writes past it");
    }
    /* the table */
    uint32_t pending, deferred, materialized, refused;
    uint64_t held, raw;
    check(isaac_lazy_tex_defer(7, 0x0DE1, 0, 0x1908, W, H, 0, 0x1908, 0x1401, glyph), "lazy textures: a 256 KB glyph page is kept");
    check(isaac_lazy_tex_pending(7) && !isaac_lazy_tex_pending(8), "lazy textures: it is pending under its name");
    isaac_lazy_tex_stats(&pending, &deferred, &materialized, &refused, &held, &raw);
    check(pending == 1 && held == lg && raw == (uint64_t)N * 4, "lazy textures: its code is what is held");
    check(!isaac_lazy_tex_defer(9, 0x0DE1, 0, 0x1908, W, H, 0, 0x1908, 0x1401, noise), "lazy textures: noise is uploaded at once");
    check(!isaac_lazy_tex_defer(10, 0x0DE1, 0, 0x1908, 64, 64, 0, 0x1908, 0x1401, glyph), "lazy textures: under 64 KB too");
    {   /* round 117: five eighths noise codes to more than half and less than the whole RGBA */
        uint8_t *mixed = (uint8_t *)calloc(N, 4);
        memcpy(mixed, noise, (size_t)N * 4 * 5 / 8);
        size_t lm = isaac_lazy_encode(mixed, N, 0, NULL);
        uint32_t ref0 = 0, ref1 = 0;
        isaac_lazy_tex_stats(NULL, NULL, NULL, &ref0, NULL, NULL);
        int kept = isaac_lazy_tex_defer(21, 0x0DE1, 0, 0x1908, W, H, 0, 0x1908, 0x1401, mixed);
        isaac_lazy_tex_stats(NULL, NULL, NULL, &ref1, NULL, NULL);
        check(lm > (size_t)N * 2 && lm < (size_t)N * 4 && !kept && ref1 == ref0 + 1u && !isaac_lazy_tex_pending(21),
              "lazy textures: a code between half and the whole RGBA is uploaded at once");
        free(mixed);
    }
    check(!isaac_lazy_tex_defer(11, 0x0DE1, 1, 0x1908, W, H, 0, 0x1908, 0x1401, glyph) &&
          !isaac_lazy_tex_defer(11, 0x0DE1, 0, 0x1907, W, H, 0, 0x1907, 0x1401, glyph) &&
          !isaac_lazy_tex_defer(0, 0x0DE1, 0, 0x1908, W, H, 0, 0x1908, 0x1401, glyph) &&
          !isaac_lazy_tex_defer(11, 0x0DE1, 0, 0x1908, W, H, 0, 0x1908, 0x1401, NULL),
          "lazy textures: another level, RGB, the default texture or no pixels are uploaded at once");
    g_up_calls = 0;
    check(isaac_lazy_tex_materialize(7, lazy_capture) && g_up_calls == 1 && !isaac_lazy_tex_pending(7),
          "lazy textures: on first use the upload is made once and the copy is freed");
    check(g_up_args[0] == 0x0DE1 && g_up_args[1] == 0 && g_up_args[2] == 0x1908 && g_up_args[3] == W && g_up_args[4] == H &&
          g_up_args[5] == 0 && g_up_args[6] == 0x1908 && g_up_args[7] == 0x1401 && g_up_px && !memcmp(g_up_px, glyph, N * 4),
          "lazy textures: with the kept call's arguments and exactly its pixels");
    check(!isaac_lazy_tex_materialize(7, lazy_capture) && g_up_calls == 1, "lazy textures: a second use uploads nothing");
    check(isaac_lazy_tex_defer(12, 0x0DE1, 0, 0x1908, W, H, 0, 0x1908, 0x1401, glyph) &&
          isaac_lazy_tex_defer(12, 0x0DE1, 0, 0x1908, W, H, 0, 0x1908, 0x1401, sprite), "lazy textures: a name uploaded twice keeps the second");
    isaac_lazy_tex_stats(&pending, NULL, NULL, NULL, &held, NULL);
    check(pending == 1 && held == ls, "lazy textures: and holds only the second");
    check(isaac_lazy_tex_materialize(12, lazy_capture) && !memcmp(g_up_px, sprite, N * 4), "lazy textures: whose pixels it gives back");
    check(isaac_lazy_tex_defer(13, 0x0DE1, 0, 0x1908, W, H, 0, 0x1908, 0x1401, sprite), "lazy textures: kept again");
    isaac_lazy_tex_drop(13);
    isaac_lazy_tex_stats(&pending, NULL, NULL, NULL, &held, &raw);
    check(!isaac_lazy_tex_pending(13) && pending == 0 && held == 0 && raw == 0, "lazy textures: a deleted texture's copy is dropped");

    /* round 97d: LEB128 token headers -- count << 1 | repeat, a byte up to a count of 63 */
    {
        uint8_t *run = (uint8_t *)malloc(16384 * 4), *rb = (uint8_t *)malloc(16384 * 4);
        memset(run, 5, 64 * 4);
        size_t l63 = isaac_lazy_encode(run, 63, 1, code), l64 = isaac_lazy_encode(run, 64, 1, code);
        check(l63 == 2 && l64 == 3 && code[0] == 0x81 && code[1] == 0x01 && code[2] == 5,
              "lazy textures: a gray run of 63 codes in 2 bytes, of 64 in 3 (header 0x81 0x01, then the value)");
        for (int i = 0; i < 16384; ++i) memset(run + i * 4, i < 8191 ? 1 : 2, 4);
        size_t lb = isaac_lazy_encode(run, 16384, 1, code);
        check(lb == 7 && isaac_lazy_decode(code, lb, 1, rb, 16384) && !memcmp(rb, run, 16384 * 4),
              "lazy textures: runs of 8191 and 8193 take 2- and 3-byte headers and come back exactly");
        for (int i = 0; i < 16384; ++i) { uint8_t *p = run + i * 4; p[0] = (uint8_t)(i / 3); p[1] = 9; p[2] = (uint8_t)(i & 1); p[3] = 255; }
        size_t lr = isaac_lazy_encode(run, 16384, 0, code);
        check(isaac_lazy_decode(code, lr, 0, rb, 16384) && !memcmp(rb, run, 16384 * 4),
              "lazy textures: whole pixels in runs of 3 and literals come back exactly");
        free(run); free(rb);
    }
    {   /* a decode resumed anywhere gives the same pixels: chunks of 1,000 pixels */
        size_t lg2 = isaac_lazy_encode(glyph, N, 1, code);
        isaac_lazy_cursor c = {0};
        int ok = 1;
        memset(back, 0xA5, N * 4);
        for (uint32_t at = 0; at < (uint32_t)N && ok; at += 1000u)
            ok = isaac_lazy_decode_next(code, lg2, 1, &c, back + (size_t)at * 4u, (uint32_t)N - at < 1000u ? (uint32_t)N - at : 1000u);
        check(ok && !c.left && c.p == lg2 && !memcmp(back, glyph, N * 4),
              "lazy textures: the glyph page decoded 1,000 pixels at a time is the same, and the code is used up");
    }
    {   /* malformed codes are refused */
        uint8_t px4[8 * 4];
        /* each is otherwise a whole, valid code for the pixels asked, so only the rule named refuses it */
        static const uint8_t zero_count[] = { 0x01, 0x05, 0x03, 0x07 }, cut_head[] = { 0x81 },
                             wide_head[] = { 0x83, 0x80, 0x80, 0x80, 0x10, 0x05 }, long_head[] = { 0x80, 0x80, 0x80, 0x80, 0x80, 0x01, 0x05 },
                             cut_literal[] = { 0x0a, 1, 2, 3 };
        check(!isaac_lazy_decode(zero_count, sizeof zero_count, 1, px4, 1) && !isaac_lazy_decode(cut_head, sizeof cut_head, 1, px4, 1),
              "lazy textures: a run of nothing (before a good run of 1), or a header cut short, is refused");
        check(!isaac_lazy_decode(wide_head, sizeof wide_head, 1, px4, 1) && !isaac_lazy_decode(long_head, sizeof long_head, 1, px4, 1),
              "lazy textures: a header wider than 32 bits (its low bits a good run of 1), or longer than 5 bytes, is refused");
        isaac_lazy_cursor cl = {0};
        check(!isaac_lazy_decode_next(cut_literal, sizeof cut_literal, 1, &cl, px4, 5),
              "lazy textures: a literal of 5 with 3 bytes left is refused before it is read, even mid-stream");
        /* the run thresholds, which the code's size shows: gray repeats from 3, whole pixels from 2 */
        static const uint8_t g7[] = { 1, 1, 1, 2, 9, 9, 4 };
        uint8_t gp[7 * 4], cp[3 * 4];
        for (int i = 0; i < 7; ++i) memset(gp + i * 4, g7[i], 4);
        check(isaac_lazy_encode(gp, 7, 1, NULL) == 7, "lazy textures: gray 1 1 1 2 9 9 4 is a repeat of 3 and a literal of 4 (7 bytes)");
        static const uint32_t aab[] = { 0x11223344u, 0x11223344u, 0x55667788u }, abc[] = { 1u, 2u, 3u };
        memcpy(cp, aab, sizeof cp);
        size_t laab = isaac_lazy_encode(cp, 3, 0, NULL);
        memcpy(cp, abc, sizeof cp);
        check(laab == 10 && isaac_lazy_encode(cp, 3, 0, NULL) == 13,
              "lazy textures: pixels A A B are a repeat of 2 and a literal (10 bytes), A B C one literal (13)");
        uint8_t tail[64 * 4];
        for (int i = 0; i < 64; ++i) memset(tail + i * 4, i < 63 ? 7 : 9, 4);
        size_t lt = isaac_lazy_encode(tail, 64, 1, code);
        check(isaac_lazy_decode(code, lt, 1, back, 64) && !isaac_lazy_decode(code, lt, 1, back, 63),
              "lazy textures: a code with a whole token left after the pixels asked for is refused");
    }
    {   /* bands: a texture larger than a band is allocated, then filled band by band */
        g_up_calls = g_up_allocs = g_up_bands = g_up_bad = 0;
        isaac_lazy_set_band(16u * W * 4u);
        check(isaac_lazy_tex_defer(14, 0x0DE1, 0, 0x1908, W, H, 0, 0x1908, 0x1401, glyph) &&
              isaac_lazy_tex_materialize(14, lazy_capture) && g_up_allocs == 1 && g_up_bands == 16 && g_up_calls == 17 &&
              !g_up_bad && !memcmp(g_up_px, glyph, N * 4),
              "lazy textures: 16-row bands -- one allocation, 16 bands, exactly the pixels");
        g_up_calls = g_up_allocs = g_up_bands = g_up_bad = 0;
        isaac_lazy_set_band(10u * W * 4u + 7u);
        check(isaac_lazy_tex_defer(15, 0x0DE1, 0, 0x1908, W, H, 0, 0x1908, 0x1401, sprite) &&
              isaac_lazy_tex_materialize(15, lazy_capture) && g_up_allocs == 1 && g_up_bands == 26 && !g_up_bad &&
              !memcmp(g_up_px, sprite, N * 4),
              "lazy textures: 10-row bands over 256 rows -- 25 of 10 and the last of 6");
        isaac_lazy_set_band(0);
        g_up_calls = g_up_allocs = g_up_bands = 0;
        check(isaac_lazy_tex_defer(16, 0x0DE1, 0, 0x1908, W, H, 0, 0x1908, 0x1401, glyph) &&
              isaac_lazy_tex_materialize(16, lazy_capture) && g_up_calls == 1 && !g_up_allocs && !g_up_bands,
              "lazy textures: a texture within the 4 MB band is one whole upload");
    }
    free(glyph); free(sprite); free(noise); free(back); free(code); free(g_up_px); g_up_px = NULL;
}
/* Round 118: an image the game's loader returned is kept past its last user
 * (host_img_keep.c). The table is driven here with stand-ins for the two
 * guest calls: a reference taken into a slot, a slot let go. */
static uint32_t g_ik_held[256], g_ik_holds, g_ik_drops, g_ik_last_drop, g_ik_next;
static int g_ik_refuse, g_ik_inside;
static double g_ik_now;
static void ik_drop(void *ctx, uint32_t i);
static int ik_hold(void *ctx, uint32_t i) {
    (void)ctx;
    if (g_ik_refuse) return 0;
    g_ik_held[i] = g_ik_next; ++g_ik_holds;
    return 1;
}
static void ik_drop(void *ctx, uint32_t i) {
    g_ik_last_drop = g_ik_held[i]; g_ik_held[i] = 0u; ++g_ik_drops;
    /* a load made from inside the game's destructor: the slot being let go is left alone */
    if (g_ik_inside) { g_ik_inside = 0; g_ik_next = 0x9000u; isaac_img_keep_note(0x9000u, 200u, g_ik_now, ik_hold, ik_drop, ctx); g_ik_next = 0xd00u; }
}
static int ik_note(uint32_t img, uint64_t bytes) { g_ik_next = img; return isaac_img_keep_note(img, bytes, g_ik_now, ik_hold, ik_drop, NULL); }
static int ik_holds(uint32_t img) { for (int i = 0; i < 256; ++i) if (g_ik_held[i] == img) return 1; return 0; }
/* Round 121: what the nesting records say while the native class check runs */
static uint32_t g_gcl_probe_esp;
static unsigned g_gcl_probe_shims;
static void selftest_gcl_probe(void) {
    extern uint32_t isaac_lua_nest_probe(unsigned *shims, unsigned *calls);
    g_gcl_probe_esp = isaac_lua_nest_probe(&g_gcl_probe_shims, NULL);
}
static void test_img_keep(void) {
    uint32_t c[6]; uint64_t bytes;
    memset(g_ik_held, 0, sizeof g_ik_held); g_ik_holds = g_ik_drops = g_ik_last_drop = 0u; g_ik_refuse = g_ik_inside = 0;
    isaac_img_keep_reset(1000u, 0.0);
    check(ik_note(0x100u, 400u) == 1 && ik_note(0x200u, 400u) == 1 && ik_holds(0x100u) && ik_holds(0x200u) && g_ik_holds == 2u,
          "image keep: an image the loader returns is taken, once each");
    isaac_img_keep_counts(c, &bytes);
    check(c[0] == 2u && c[1] == 2u && c[2] == 0u && c[3] == 0u && bytes == 800u, "image keep: what is held is counted in images and bytes");
    check(ik_note(0x100u, 0u) == 0 && ik_note(0x100u, 999999u) == 0 && g_ik_holds == 2u && (isaac_img_keep_counts(c, &bytes), c[2] == 2u && bytes == 800u),
          "image keep: an image held already is not taken again, whatever size comes with it");
    /* 0x100 was asked for last: 0x200 is the one to go */
    check(ik_note(0x300u, 300u) == 1 && g_ik_drops == 1u && g_ik_last_drop == 0x200u && ik_holds(0x100u) && ik_holds(0x300u) && !ik_holds(0x200u),
          "image keep: past the budget the least recently asked-for image is let go, not the oldest taken");
    isaac_img_keep_counts(c, &bytes);
    check(c[0] == 2u && c[3] == 1u && bytes == 700u, "image keep: and its bytes are no longer counted");
    check(ik_note(0x400u, 300u) == 1 && g_ik_drops == 1u && (isaac_img_keep_counts(c, &bytes), bytes == 1000u),
          "image keep: an image that fits exactly lets nothing go");
    check(ik_note(0x500u, 1000u) == 1 && g_ik_drops == 4u && ik_holds(0x500u) && (isaac_img_keep_counts(c, &bytes), c[0] == 1u && bytes == 1000u),
          "image keep: an image of the whole budget lets everything else go");
    check(ik_note(0x600u, 1001u) == 0 && g_ik_drops == 4u && ik_holds(0x500u) && !ik_holds(0x600u) && (isaac_img_keep_counts(c, &bytes), c[4] == 1u),
          "image keep: an image larger than the budget is not taken and lets nothing go");
    check(ik_note(0u, 10u) == 0 && g_ik_holds == 5u, "image keep: no image is nothing");
    /* a size not known counts as 256 KB */
    isaac_img_keep_reset(600u * 1024u, 0.0);
    memset(g_ik_held, 0, sizeof g_ik_held); g_ik_holds = g_ik_drops = 0u;
    check(ik_note(0x700u, 0u) == 1 && ik_note(0x800u, 0u) == 1 && (isaac_img_keep_counts(c, &bytes), bytes == 2u * 256u * 1024u)
          && ik_note(0x900u, 0u) == 1 && g_ik_drops == 1u && !ik_holds(0x700u),
          "image keep: an image of unknown size counts as 256 KB");
    /* a reference that could not be taken leaves the table as it was */
    isaac_img_keep_reset(1000u, 0.0);
    memset(g_ik_held, 0, sizeof g_ik_held); g_ik_holds = g_ik_drops = 0u;
    g_ik_refuse = 1;
    check(ik_note(0xa00u, 100u) == 0 && (isaac_img_keep_counts(c, &bytes), c[0] == 0u && c[1] == 0u && bytes == 0u),
          "image keep: a reference that is not taken is not counted");
    g_ik_refuse = 0;
    check(ik_note(0xa00u, 100u) == 1 && (isaac_img_keep_counts(c, &bytes), c[0] == 1u && bytes == 100u), "image keep: and the image can be taken later");
    /* no more slots than 256: the 257th lets the first go */
    isaac_img_keep_reset(1u << 30, 0.0);
    memset(g_ik_held, 0, sizeof g_ik_held); g_ik_holds = g_ik_drops = 0u;
    int all = 1;
    for (uint32_t k = 1; k <= 256u; ++k) all &= ik_note(0x1000u + k, 10u);
    check(all && g_ik_drops == 0u && ik_note(0x5000u, 10u) == 1 && g_ik_drops == 1u && g_ik_last_drop == 0x1001u && (isaac_img_keep_counts(c, &bytes), c[0] == 256u),
          "image keep: 256 images at most; the next lets the least recent go");
    /* a load made while a slot is being let go (the game's destructor loads
     * another image, of 200 bytes, which itself needs room): the slot being
     * let go is neither handed out nor let go a second time. 0xb00 goes for
     * 0xd00; inside that, 0xc00 goes for 0x9000; then 0x9000 goes for 0xd00. */
    isaac_img_keep_reset(250u, 0.0);
    memset(g_ik_held, 0, sizeof g_ik_held); g_ik_holds = g_ik_drops = 0u;
    ik_note(0xb00u, 100u); ik_note(0xc00u, 100u);
    g_ik_inside = 1;
    int took = ik_note(0xd00u, 100u);
    isaac_img_keep_counts(c, &bytes);
    check(took == 1 && ik_holds(0xd00u) && !ik_holds(0x9000u) && !ik_holds(0xb00u) && !ik_holds(0xc00u) && g_ik_drops == 3u && g_ik_holds == 4u
          && c[0] == 1u && c[1] == 4u && c[3] == 3u && bytes == 100u,
          "image keep: a load made from inside a let-go leaves that slot alone, and the books still balance");
    isaac_img_keep_reset(0u, 0.0);
    check(ik_note(0xe00u, 10u) == 0 && (isaac_img_keep_counts(c, &bytes), c[0] == 0u), "image keep: with no budget nothing is taken");
    /* an image nobody asked for within the idle time is let go at the next load */
    isaac_img_keep_reset(1000u, 5000.0);
    memset(g_ik_held, 0, sizeof g_ik_held); g_ik_holds = g_ik_drops = 0u;
    g_ik_now = 1000.0; ik_note(0xf10u, 100u); ik_note(0xf20u, 100u);
    g_ik_now = 4000.0; ik_note(0xf10u, 0u);                       /* asked for again at 4 s */
    g_ik_now = 6000.0;
    check(ik_note(0xf30u, 100u) == 1 && g_ik_drops == 0u && ik_holds(0xf20u),
          "image keep: an image asked for exactly the idle time ago is still held");
    g_ik_now = 6001.0;
    check(ik_note(0xf40u, 100u) == 1 && g_ik_drops == 1u && g_ik_last_drop == 0xf20u && ik_holds(0xf10u) && ik_holds(0xf30u)
          && (isaac_img_keep_counts(c, &bytes), c[0] == 3u && c[3] == 0u && c[5] == 1u && bytes == 300u),
          "image keep: past the idle time it is let go, and one asked for again since is not");
    g_ik_now = 9500.0;
    check(ik_note(0xf10u, 0u) == 0 && g_ik_drops == 1u && ik_holds(0xf10u) && (isaac_img_keep_counts(c, &bytes), c[0] == 3u),
          "image keep: an image asked for after its idle time, and still held, is the most recent again and stays");
    g_ik_now = 14400.0;
    check(ik_note(0xf10u, 0u) == 0 && g_ik_drops == 3u && ik_holds(0xf10u) && !ik_holds(0xf30u) && !ik_holds(0xf40u)
          && (isaac_img_keep_counts(c, &bytes), c[0] == 1u && c[5] == 3u && bytes == 100u),
          "image keep: a load of a held image lets the idle others go too");
    isaac_img_keep_reset(1000u, 0.0);
    memset(g_ik_held, 0, sizeof g_ik_held); g_ik_holds = g_ik_drops = 0u;
    g_ik_now = 0.0; ik_note(0xf50u, 100u);
    g_ik_now = 1e12;
    check(ik_note(0xf60u, 100u) == 1 && g_ik_drops == 0u && ik_holds(0xf50u), "image keep: with no idle time nothing is let go for being idle");
    g_ik_now = 0.0;
}
/* Round 98: a sound sample's PCM is read when it is first played (host_snd_lazy.c).
 * The guest call that fills is replaced: the table, the fill's choice of buffers,
 * the loader's fill mode and the forgetting on free are what is driven here. */
static uint32_t g_sf_calls, g_sf_ptr, g_sf_size, g_sf_ok = 1, g_sf_begin, g_sf_target, g_sf_self, g_sf_path;
static int g_sf_overlay = -1;
static char g_sf_name[64];
extern int isaac_fs_overlay_allowed(void);
static int fake_sound_fill(CpuState *cpu, uint32_t ptr, uint32_t size, const char *path) {
    (void)cpu;
    ++g_sf_calls; g_sf_ptr = ptr; g_sf_size = size;
    strncpy(g_sf_name, path, sizeof g_sf_name - 1);
    g_sf_overlay = isaac_fs_overlay_allowed();                   /* round 99: a fill reads through the windows */
    g_sf_target = isaac_snd_fill_target();                       /* what the loader's patches see */
    g_sf_begin = isaac_snd_lazy_begin(g_sf_self, g_sf_path, size);
    if (g_sf_ok) memset(isaac_g(ptr), 0x5A, size);
    return (int)g_sf_ok;
}
static void test_lazy_sound(void) {
    const uint32_t S = ISAAC_STACK_TOP_VA - 0x80000u, self = S, path = S + 0x200u;
    const uint32_t b1 = S + 0x1000u, b2 = S + 0x3000u, b3 = S + 0x5000u;
    static const char p1[] = "sfx/tear fire 0.wav";
    CpuState c; memset(&c, 0, sizeof c);
    memset(isaac_g(S), 0, 0x8000);
    memcpy(isaac_g(path), p1, sizeof p1);
    g_sf_self = self; g_sf_path = path;
    isaac_snd_lazy_set_mode(1);
    isaac_snd_lazy_set_filler(fake_sound_fill);
    isaac_w32(self + 0x50u, b1);
    uint32_t sz = 0;
    check(isaac_snd_lazy_begin(self, path, 0x800u) == 1u && isaac_snd_lazy_pending() == 1u && isaac_snd_lazy_find(b1, &sz) && sz == 0x800u,
          "lazy sound: a loaded sample's buffer is recorded with pass 1's size, and pass 2 reads the header only");
    isaac_snd_lazy_set_mode(0);
    isaac_w32(self + 0x50u, b2);
    check(isaac_snd_lazy_begin(self, path, 0x1000u) == 0u && isaac_snd_lazy_pending() == 1u,
          "lazy sound: ISAAC_SND_LAZY=0 reads the PCM at load, as the game does");
    isaac_snd_verify_set_mode(1);
    check(isaac_snd_lazy_begin(self, path, 0x1000u) == 0u && isaac_snd_lazy_pending() == 1u,
          "lazy sound: ISAAC_SND_VERIFY=1 with lazy samples off remembers the sample but still reads it at load");
    isaac_snd_verify_set_mode(0);
    isaac_snd_lazy_set_mode(1);
    check(isaac_snd_lazy_begin(self, path, 0u) == 0u && isaac_snd_lazy_pending() == 1u, "lazy sound: an empty data chunk is read as the game does");
    check(!isaac_snd_lazy_record(b1 + 0x100u, 0x100u, p1) && !isaac_snd_lazy_record(b1 - 0x10u, 0x20u, p1) && isaac_snd_lazy_pending() == 1u,
          "lazy sound: a buffer overlapping a recorded one is refused");
    check(isaac_snd_lazy_record(b2, 0x1000u, "sfx/b2.wav") && isaac_snd_lazy_record(b3, 0x800u, "sfx/b3.wav") && isaac_snd_lazy_pending() == 3u,
          "lazy sound: three recorded");
    memset(isaac_g(b1), 0xEE, 0x800u);
    g_sf_calls = 0;
    isaac_snd_lazy_fill(&c, b1, 0x800u);
    check(g_sf_calls == 1u && g_sf_ptr == b1 && g_sf_size == 0x800u && !strcmp(g_sf_name, p1) && isaac_r32(b1 + 0x7fcu) == 0x5A5A5A5Au &&
          !isaac_snd_lazy_find(b1, NULL) && isaac_snd_lazy_pending() == 2u,
          "lazy sound: its first upload fills it once, through the loader, from its path");
    check(g_sf_target == b1 && g_sf_begin == 0u && isaac_snd_fill_target() == 0u && isaac_snd_lazy_pending() == 2u,
          "lazy sound: in the fill the loader allocates the recorded buffer and reads the PCM; after it, no fill");
    check(g_sf_overlay == 0 && isaac_fs_overlay_allowed() == 1,
          "lazy sound: a fill reads the archive through its windows, never a header overlay (round 99); outside one the overlay may answer");
    isaac_snd_lazy_fill(&c, b1, 0x800u);
    check(g_sf_calls == 1u, "lazy sound: later uploads find it filled");
    isaac_snd_lazy_fill(&c, b2 + 0x10u, 0x20u);
    check(g_sf_calls == 2u && g_sf_ptr == b2 && isaac_snd_lazy_pending() == 1u, "lazy sound: an upload inside a recorded buffer fills it");
    g_sf_ok = 0;
    memset(isaac_g(b3), 0xEE, 0x800u);
    isaac_snd_lazy_fill(&c, b3, 0x800u);
    check(g_sf_calls == 3u && isaac_r32(b3) == 0u && isaac_r32(b3 + 0x7fcu) == 0u && isaac_snd_lazy_pending() == 0u,
          "lazy sound: a fill that fails leaves silence, not stale bytes, and is not tried again");
    g_sf_ok = 1;
    isaac_snd_lazy_record(b1, 0x800u, p1);
    isaac_snd_lazy_record(b2, 0x1000u, p1);
    isaac_snd_lazy_freed(b1 - 0x8u, 0x900u);
    check(!isaac_snd_lazy_find(b1, NULL) && isaac_snd_lazy_find(b2, NULL), "lazy sound: a buffer freed unwritten is forgotten, its neighbour kept");
    isaac_snd_lazy_fill(&c, b1, 0x800u);
    check(g_sf_calls == 3u, "lazy sound: and its reused address is not filled");
    isaac_snd_lazy_record(b3, 0x800u, p1);
    isaac_snd_lazy_fill(&c, b2, 0x2800u);
    check(g_sf_calls == 5u && isaac_snd_lazy_pending() == 0u, "lazy sound: an upload over two recorded buffers fills both");
    memset(isaac_g(path), 'a', 0x800u);
    isaac_w32(self + 0x50u, b1);
    check(isaac_snd_lazy_begin(self, path, 0x800u) == 0u && isaac_snd_lazy_pending() == 0u,
          "lazy sound: a path without its end within 1 KB is not recorded (its PCM is read at load)");
    isaac_snd_lazy_set_filler(NULL);
}
/* Round 127: a recorded buffer in the game heap gives its space back until it is
 * played (host_snd_lazy.c, isaac_guest_shrink); the buffers above are not heap
 * blocks, so they stayed whole. */
extern uint64_t isaac_heap_live(void);
static void test_lazy_detach(void) {
    const uint32_t S = ISAAC_STACK_TOP_VA - 0x80000u, self = S, path = S + 0x200u;
    static const char p1[] = "sfx/detached.wav";
    CpuState c; memset(&c, 0, sizeof c);
    memset(isaac_g(S), 0, 0x400);
    memcpy(isaac_g(path), p1, sizeof p1);
    g_sf_self = self; g_sf_path = path; g_sf_ok = 1; g_sf_calls = 0;
    isaac_snd_lazy_set_mode(1);
    isaac_snd_lazy_set_detach(1);
    isaac_snd_lazy_set_filler(fake_sound_fill);
    const uint32_t N = 0x10000u;
    const uint32_t before_left = isaac_guest_alloc(64), buf = isaac_guest_alloc(N), after_right = isaac_guest_alloc(64);
    check(before_left && buf && after_right && buf > before_left && after_right > buf, "detach: a sample buffer between two others in the heap");
    const uint64_t live0 = isaac_heap_live();
    const uint32_t det0 = isaac_snd_lazy_detached();
    isaac_w32(self + 0x50u, buf);
    uint32_t sz = 0;
    check(isaac_snd_lazy_begin(self, path, N) == 1u && isaac_snd_lazy_find(buf, &sz) && sz == N && isaac_snd_lazy_detached() == det0 + 1u,
          "detach: the buffer is recorded with its whole size, and detached");
    check(isaac_heap_live() + N - 0x40u <= live0 && isaac_heap_live() < live0,
          "detach: its heap space, all but a stub, is free again");
    uint32_t t = isaac_guest_alloc(N - 0x100u);
    check(t > buf && t + N - 0x100u <= after_right, "detach: and the next allocation of that size is served from it");
    memset(isaac_g(t), 0xC3, N - 0x100u);
    isaac_w32(buf, 0x11111111u);                                  /* the stub is the game's: its bytes stay */
    /* an upload of the block that now lives in the old tail is that block's, not the sample's */
    check(isaac_snd_lazy_source(&c, t, 0x100u) == t && g_sf_calls == 0u, "detach: an upload of another buffer in the old space is left alone");
    uint32_t real = isaac_snd_lazy_source(&c, buf, N);
    check(real && real != buf && g_sf_calls == 1u && g_sf_ptr == real && g_sf_size == N && g_sf_target == real &&
          !strcmp(g_sf_name, p1) && isaac_r32(real) == 0x5A5A5A5Au && isaac_r32(real + N - 4u) == 0x5A5A5A5Au,
          "detach: its first upload reads the PCM into a block of its own, through the loader, and plays from there");
    check(isaac_r32(t) == 0xC3C3C3C3u && isaac_r32(t + N - 0x104u) == 0xC3C3C3C3u && isaac_r32(buf) == 0x11111111u,
          "detach: and nothing of the old space or the stub was written");
    check(isaac_snd_lazy_source(&c, buf, N) == real && isaac_snd_lazy_source(&c, buf + 8u, 0x10u) == real + 8u && g_sf_calls == 1u,
          "detach: later uploads, from anywhere in the stub, read the same block, without reading the file again");
    check(isaac_snd_lazy_source(&c, buf + 16u, 0x10u) == buf + 16u, "detach: past the stub's 16 bytes is not the sample's");
    const uint64_t live1 = isaac_heap_live();
    isaac_guest_free(buf);
    check(!isaac_snd_lazy_find(buf, NULL) && isaac_heap_live() + N <= live1,
          "detach: the game frees the stub, and the block it played from goes with it");
    isaac_guest_free(t);
    /* a fill that fails: silence, and not read again */
    g_sf_ok = 0;
    const uint32_t b2 = isaac_guest_alloc(N);
    isaac_w32(self + 0x50u, b2);
    check(isaac_snd_lazy_begin(self, path, N) == 1u, "detach: a second sample recorded");
    const uint32_t r2 = isaac_snd_lazy_source(&c, b2, N);
    check(r2 && isaac_r32(r2) == 0u && isaac_r32(r2 + N - 4u) == 0u && g_sf_calls == 2u, "detach: a fill that fails plays silence");
    check(isaac_snd_lazy_source(&c, b2, N) == r2 && g_sf_calls == 2u, "detach: and is not tried again");
    g_sf_ok = 1;
    isaac_guest_free(b2);
    /* switched off: the buffer stays whole */
    isaac_snd_lazy_set_detach(0);
    const uint32_t b3 = isaac_guest_alloc(N);
    isaac_w32(self + 0x50u, b3);
    const uint64_t live3 = isaac_heap_live();
    check(isaac_snd_lazy_begin(self, path, N) == 1u && isaac_heap_live() == live3 && isaac_snd_lazy_source(&c, b3, N) == b3 && g_sf_ptr == b3,
          "detach: ISAAC_SND_DETACH=0 keeps the buffer whole and fills it where it is (round 98)");
    isaac_guest_free(b3);
    isaac_snd_lazy_set_detach(1);
    /* under ISAAC_SND_VERIFY every buffer stays where the game put it */
    isaac_snd_verify_set_mode(1);
    const uint32_t b4 = isaac_guest_alloc(N);
    isaac_w32(self + 0x50u, b4);
    const uint64_t live4 = isaac_heap_live();
    check(isaac_snd_lazy_begin(self, path, N) == 1u && isaac_heap_live() == live4, "detach: not under ISAAC_SND_VERIFY");
    isaac_snd_verify_set_mode(0);
    isaac_guest_free(b4);
    /* shrink itself: only the start of a used block of the heap */
    const uint32_t s5 = isaac_guest_alloc(0x400u);
    check(!isaac_guest_shrink(S, 16u) && !isaac_guest_shrink(s5, 0x3f0u) && !isaac_guest_shrink(s5 + 0x3e8u, 16u) &&
          isaac_guest_shrink(s5, 16u),
          "shrink: refuses a pointer outside the heap, or a tail too small to be a block (from the start or from inside)");
    isaac_guest_free(s5);
    check(!isaac_guest_shrink(s5, 16u), "shrink: refuses a freed block");
    {   /* a pointer inside its block (what a heap object's allocator returns): the block is
         * found behind it, and everything up to p + keep stays. A payload that holds a
         * header and footer of its own, but no block before it, is not taken for a block. */
        const uint32_t s7 = isaac_guest_alloc(0x2000u), fake = s7 + 0x200u;
        isaac_w32(fake, 0x40u); isaac_w32(fake + 4u, 1u); isaac_w32(fake + 0x3cu, 0x41u);
        isaac_w32(fake - 4u, 0x99u);
        const uint32_t q = fake + 0x10u;
        check(isaac_guest_shrink(q, 16u) && (isaac_r32(s7 - 8u) & ~7u) == 0x230u && isaac_r32(fake) == 0x40u &&
              !(isaac_r32(s7 - 8u + 0x230u + 4u) & 1u),
              "shrink: a pointer 0x210 into its block keeps 0x210 + 16 bytes of it (block 0x230), past a look-alike header");
        isaac_guest_free(s7);
        const uint32_t s8 = isaac_guest_alloc(0x2000u);
        check(isaac_guest_shrink(s8 + 0x40u, 16u) && (isaac_r32(s8 - 8u) & ~7u) == 0x60u,
              "shrink: and a pointer 0x40 in, block 0x60 (0x40 + 16 + header + footer)");
        isaac_guest_free(s8);
        const uint32_t s9 = isaac_guest_alloc(0x4000u);
        check(!isaac_guest_shrink(s9 + 0x1100u, 16u), "shrink: a pointer more than 4 KB into its block is refused");
        isaac_guest_free(s9);
    }
    /* the freed tail joins a free block right after it: one block, not two side by side.
     * Shrinking one block twice puts the second tail right before the first, which is free.
     * Block headers: {size, flags at +4}, payload 8 bytes in, footer the last dword. */
    {
        const uint32_t a6 = isaac_guest_alloc(N), ab = a6 - 8u;
        check(a6 && isaac_guest_shrink(a6, 0x8000u), "shrink: a block shrinks to half");
        const uint32_t t1 = ab + (isaac_r32(ab) & ~7u), end1 = t1 + (isaac_r32(t1) & ~7u);
        check(isaac_guest_shrink(a6, 16u), "shrink: and again, to a stub, its first tail free after it");
        const uint32_t t2 = ab + (isaac_r32(ab) & ~7u), ts = isaac_r32(t2) & ~7u;
        check((isaac_r32(ab) & ~7u) == 32u && t2 < t1 && !(isaac_r32(t2 + 4u) & 1u) && t2 + ts == end1 &&
              (isaac_r32(t2 + ts - 4u) & ~7u) == ts,
              "shrink: one free block runs from the stub's end to where the first tail ended, footer and all");
        isaac_guest_free(a6);
    }
    isaac_guest_free(before_left); isaac_guest_free(after_right);
    isaac_snd_lazy_set_filler(NULL);
    isaac_snd_lazy_set_mode(0);
}

/* Release 32: passive KAGE archive index + floor preloader + idle GL drip tests. */
static char     g_r32_last_json[8192];
static uint32_t g_r32_hint_count;
static double   g_r32_devmem_gb = 16.0;
static void r32_hint_cb(const char *json) {
    ++g_r32_hint_count;
    snprintf(g_r32_last_json, sizeof g_r32_last_json, "%s", json ? json : "");
}
static double r32_devmem_cb(void) { return g_r32_devmem_gb; }
static void r32_kage_hash(const char *full_path, uint32_t *h1_out, uint32_t *h2_out) {
    uint32_t h1 = 0x1505u, h2 = 0x5bb2220eu;
    for (const char *p = full_path; *p; ++p) {
        uint8_t c = (uint8_t)*p;
        if (c >= 'A' && c <= 'Z') c = (uint8_t)(c + 32u);
        if (c == '\\') c = '/';
        h1 = h1 * 33u + c;
        h2 = (h2 ^ c) * 0x01000193u;
    }
    *h1_out = h1; *h2_out = h2;
}
static void r32_put32(uint8_t *b, uint32_t off, uint32_t v) {
    b[off + 0] = (uint8_t)(v & 0xffu);
    b[off + 1] = (uint8_t)((v >> 8) & 0xffu);
    b[off + 2] = (uint8_t)((v >> 16) & 0xffu);
    b[off + 3] = (uint8_t)((v >> 24) & 0xffu);
}
static void r32_put_slice(uint8_t *dst, uint32_t win_off, uint32_t win_len,
                          uint32_t at, const uint8_t *src, uint32_t n) {
    uint64_t lo = (uint64_t)win_off > (uint64_t)at ? (uint64_t)win_off : (uint64_t)at;
    uint64_t hi = (uint64_t)win_off + win_len < (uint64_t)at + n ? (uint64_t)win_off + win_len : (uint64_t)at + n;
    if (lo < hi) memcpy(dst + (lo - win_off), src + (lo - at), (size_t)(hi - lo));
}
static int r32_arch_preader(const char *src, uint8_t *dst, uint32_t off, uint32_t len) {
    memset(dst, 0, len);
    if (strcmp(src, "resources/packed/r32_afterbirth.a") == 0) {
        /* 2 MiB + 4096 B archive with 2-record table split across the 1 MiB boundary */
        uint8_t hdr[14], tbl[40];
        uint32_t toff = (1u << 20) - 20u;
        memcpy(hdr, "ARCH000", 7); hdr[7] = 2u; r32_put32(hdr, 8u, toff); hdr[12] = 2u; hdr[13] = 0u;
        uint32_t h1 = 0, h2 = 0;
        r32_kage_hash("resources/gfx/backdrop/01_basement.png", &h1, &h2);
        r32_put32(tbl, 0u, h1); r32_put32(tbl, 4u, h2); r32_put32(tbl, 8u, 0x1000u); r32_put32(tbl, 12u, 1234u); r32_put32(tbl, 16u, 0u);
        r32_kage_hash("resources/music/diptera sonata(basement).ogg", &h1, &h2);
        r32_put32(tbl, 20u, h1); r32_put32(tbl, 24u, h2); r32_put32(tbl, 28u, 0x100200u); r32_put32(tbl, 32u, 1500000u); r32_put32(tbl, 36u, 0u);
        r32_put_slice(dst, off, len, 0u, hdr, sizeof hdr);
        r32_put_slice(dst, off, len, toff, tbl, sizeof tbl);
        return (int)len;
    }
    if (strcmp(src, "resources/packed/r32_afterbirthp.a") == 0) {
        /* 2 MiB + 4096 B archive: table in window 1, downpour.ogg in un-resident window 2 */
        uint8_t hdr[14], tbl[40];
        uint32_t toff = (1u << 20) + 128u;
        memcpy(hdr, "ARCH000", 7); hdr[7] = 2u; r32_put32(hdr, 8u, toff); hdr[12] = 2u; hdr[13] = 0u;
        uint32_t h1 = 0, h2 = 0;
        r32_kage_hash("resources/gfx/backdrop/01_basement.png", &h1, &h2);
        r32_put32(tbl, 0u, h1); r32_put32(tbl, 4u, h2); r32_put32(tbl, 8u, 0x2000u); r32_put32(tbl, 12u, 5678u); r32_put32(tbl, 16u, 0u);
        r32_kage_hash("resources/music/repentance/downpour.ogg", &h1, &h2);
        r32_put32(tbl, 20u, h1); r32_put32(tbl, 24u, h2); r32_put32(tbl, 28u, (2u << 20) + 64u); r32_put32(tbl, 32u, 1024u); r32_put32(tbl, 36u, 0u);
        r32_put_slice(dst, off, len, 0u, hdr, sizeof hdr);
        r32_put_slice(dst, off, len, toff, tbl, sizeof tbl);
        return (int)len;
    }
    return -1;
}
static void r32_read_win_at(const char *path, uint32_t off1, uint32_t off2) {
    uint32_t scratch = isaac_guest_alloc(512u);
    uint32_t pbuf = scratch, mbuf = scratch + 256u, rbuf = scratch + 320u;
    memcpy(isaac_g(pbuf), path, strlen(path) + 1u);
    memcpy(isaac_g(mbuf), "rb", 3u);
    CpuState cpu;
    memset(&cpu, 0, sizeof cpu);
    cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000u;
    isaac_w32(cpu.ESP, 0xDEADBEEFu); isaac_w32(cpu.ESP + 4u, pbuf); isaac_w32(cpu.ESP + 8u, mbuf);
    imp_api_ms_win_crt_stdio__fopen(&cpu);
    uint32_t fh = cpu.EAX;
    if (fh) {
        uint32_t offs[2] = { off1, off2 };
        for (unsigned i = 0; i < 2u; ++i) {
            memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000u;
            isaac_w32(cpu.ESP, 0xDEADBEEFu); isaac_w32(cpu.ESP + 4u, fh);
            isaac_w32(cpu.ESP + 8u, offs[i]); isaac_w32(cpu.ESP + 12u, 0u);
            imp_api_ms_win_crt_stdio__fseek(&cpu);
            memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000u;
            isaac_w32(cpu.ESP, 0xDEADBEEFu); isaac_w32(cpu.ESP + 4u, rbuf);
            isaac_w32(cpu.ESP + 8u, 1u); isaac_w32(cpu.ESP + 12u, 16u); isaac_w32(cpu.ESP + 16u, fh);
            imp_api_ms_win_crt_stdio__fread(&cpu);
        }
        memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000u;
        isaac_w32(cpu.ESP, 0xDEADBEEFu); isaac_w32(cpu.ESP + 4u, fh);
        imp_api_ms_win_crt_stdio__fclose(&cpu);
    }
    isaac_guest_free(scratch);
}
static void test_r32_preload(void) {
    extern void isaac_fs_set_lazy_preader(int (*fn)(const char *, uint8_t *, uint32_t, uint32_t));
    extern void isaac_fs_set_window_min(uint32_t bytes);
    extern void isaac_preload_set_hint_cb(void (*cb)(const char *json));
    extern void isaac_gl_lazy_set_drip_hooks(int (*exec_fn)(uint32_t, double *), double (*devmem_fn)(void));
    extern void isaac_gl_lazy_set_settled(void);
    extern void isaac_gl_lazy_drip_reset(void);

    /* 1. Passive KAGE archive index (split-window out-of-order + DLC priority) */
    const uint32_t ab_sz  = (2u << 20) + 4096u;
    const uint32_t abp_sz = (2u << 20) + 4096u;
    isaac_fs_set_lazy_preader(r32_arch_preader);
    isaac_fs_set_window_min(1u);
    check(isaac_fs_seed_lazy("resources/packed/r32_afterbirth.a", ab_sz) == 1
          && isaac_fs_seed_lazy("resources/packed/r32_afterbirthp.a", abp_sz) == 1,
          "r32 arch: seeded two synthetic windowed KAGE archives");
    /* Read window 1 BEFORE window 0 on afterbirth.a to verify split-table assembly */
    r32_read_win_at("resources/packed/r32_afterbirth.a", (1u << 20), 0u);
    const char *src = NULL; uint32_t off = 0u, sz = 0u;
    check(isaac_fs_archive_lookup("GFX\\Backdrop\\01_Basement.PNG", &src, &off, &sz) == 1
          && strcmp(src, "resources/packed/r32_afterbirth.a") == 0
          && off == 0x1000u && sz == 1234u,
          "r32 arch: split-window table indexed out-of-order with case/slash folding");
    /* Now mount afterbirthp.a (higher DLC priority) and confirm override */
    r32_read_win_at("resources/packed/r32_afterbirthp.a", 0u, (1u << 20) + 128u);
    check(isaac_fs_archive_lookup("resources/gfx/backdrop/01_basement.png", &src, &off, &sz) == 1
          && strcmp(src, "resources/packed/r32_afterbirthp.a") == 0
          && off == 0x2000u && sz == 5678u
          && isaac_fs_archive_file_size(src) == abp_sz,
          "r32 arch: afterbirthp.a overrides afterbirth.a and reports exact archive size");
    check(isaac_fs_archive_lookup("music/does_not_exist.ogg", &src, &off, &sz) == 0,
          "r32 arch: missing path returns 0");

    /* 2. Floor preloader tick (Game/Level/RoomDescriptor/Spawn walk + idle_ok guard) */
    uint32_t saved_game = isaac_r32(0x00c71678u);
    isaac_preload_reset();
    isaac_gl_lazy_drip_reset();
    g_r32_hint_count = 0u; g_r32_last_json[0] = '\0';
    isaac_preload_set_hint_cb(r32_hint_cb);

    isaac_w32(0x00c71678u, 0u);
    check(isaac_preload_tick() == 0 && g_r32_hint_count == 0u,
          "r32 preload: Game==0 is a safe no-op");

    uint32_t game  = isaac_guest_alloc(0x26500u);
    uint32_t room  = isaac_guest_alloc(0x01d20u);
    uint32_t cfgs  = isaac_guest_alloc(0x400u);
    memset(isaac_g(game), 0, 0x26500u);
    memset(isaac_g(room), 0, 0x01d20u);
    memset(isaac_g(cfgs), 0, 0x400u);

    uint32_t cfg0 = cfgs, cfg1 = cfgs + 0x80u, cfg2 = cfgs + 0x100u, cfg2_ov = cfgs + 0x180u;
    uint32_t sp0  = cfgs + 0x200u, ent0 = cfgs + 0x280u;
    /* Room 0: start room (Type=1) */
    isaac_w32(cfg0 + 0x8u, 1u);
    /* Room 1: Boss room (Type=5, Subtype=20 Monstro) with 1 spawn: Monstro (20,0) + Pickup (5,10) */
    isaac_w32(cfg1 + 0x8u, 5u);
    isaac_w32(cfg1 + 0x10u, 20u);
    isaac_w32(cfg1 + 0x40u, sp0);
    isaac_w16(cfg1 + 0x44u, 1u);
    isaac_w32(sp0 + 0x4u, ent0);
    *(uint8_t *)isaac_g(sp0 + 0x8u) = 2u;
    isaac_w32(ent0 + 0x0u, 20u); isaac_w16(ent0 + 0x4u, 0u);     /* enemy: kept */
    isaac_w32(ent0 + 0xcu, 5u);  isaac_w16(ent0 + 0x10u, 10u);   /* pickup (<10): filtered */
    /* Room 2: Data=Normal(1), OverrideData=Shop(2) */
    isaac_w32(cfg2 + 0x8u, 1u);
    isaac_w32(cfg2_ov + 0x8u, 2u);

    isaac_w32(game + 0x0u, 1u);             /* Stage 1 (Basement I) */
    isaac_w32(game + 0x4u, 0u);             /* StageType 0 */
    isaac_w32(game + 0x14u + 0u * 0xb8u + 0x10u, cfg0);
    isaac_w32(game + 0x14u + 1u * 0xb8u + 0x10u, cfg1);
    isaac_w32(game + 0x14u + 2u * 0xb8u + 0x10u, cfg2);
    isaac_w32(game + 0x14u + 2u * 0xb8u + 0x14u, cfg2_ov);
    isaac_w32(game + 0x182ccu, 3u);         /* m_RoomCount = 3 */
    isaac_w32(game + 0x18300u, room);       /* m_Room */
    isaac_w32(game + 0x1b83cu, 0u);         /* RoomTransition idle */
    isaac_w32(game + 0x1bb88u, 0x12345678u);/* StartSeed */
    isaac_w32(room + 0x1264u, 10u);         /* EntityList.count = 10 */
    isaac_w32(room + 0x1d18u, 1u);          /* Backdrop = 1 (Basement) */
    isaac_w32(0x00c71678u, game);

    int idle1 = isaac_preload_tick();
    check(isaac_fs_window_resident("resources/packed/r32_afterbirthp.a", 0u) == 1
          && isaac_fs_window_resident("resources/packed/r32_afterbirth.a", 2097152u) == 0,
          "r32 arch: window residency accurately distinguishes resident vs un-resident windows");
    check(g_r32_hint_count == 1u && idle1 == 0
          && strstr(g_r32_last_json, "\"gen\":1") != NULL
          && strstr(g_r32_last_json, "\"stageKey\":\"1:0:basement\"") != NULL
          && strstr(g_r32_last_json, "\"isNewRun\":true") != NULL
          && strstr(g_r32_last_json, "\"bossIds\":[20]") != NULL
          && strstr(g_r32_last_json, "\"entities\":[[20,0]]") != NULL
          && strstr(g_r32_last_json, "\"shop\"") != NULL
          && strstr(g_r32_last_json, "\"boss_20\"") != NULL
          && strstr(g_r32_last_json, "\"020.000\"") != NULL
          && strstr(g_r32_last_json, "[\"resources/packed/r32_afterbirthp.a\",0,1048576]") == NULL
          && strstr(g_r32_last_json, "[\"resources/packed/r32_afterbirth.a\",1048576,1048576]") == NULL
          && strstr(g_r32_last_json, "[\"resources/packed/r32_afterbirth.a\",2097152,4096]") != NULL,
          "r32 preload: floor 1 skips resident windows and emits un-resident continuation + boss/spawn/modHints");

    /* Frame 2: steady-state does not re-emit; still within 2-frame settle guard */
    check(isaac_preload_tick() == 0 && g_r32_hint_count == 1u,
          "r32 preload: steady frame 2 does not re-emit and keeps idle_ok=0");
    /* Frame 3: mid-transition blocks idle drip */
    isaac_w32(game + 0x1b83cu, 2u);
    check(isaac_preload_tick() == 0, "r32 preload: RoomTransition active -> idle_ok=0");
    /* Frame 4: heavy combat (> 48 entities) blocks idle drip */
    isaac_w32(game + 0x1b83cu, 0u);
    isaac_w32(room + 0x1264u, 60u);
    check(isaac_preload_tick() == 0, "r32 preload: heavy combat (60 entities) -> idle_ok=0");
    /* Frame 5: calm room allows idle drip */
    isaac_w32(room + 0x1264u, 12u);
    check(isaac_preload_tick() == 1, "r32 preload: calm settled room -> idle_ok=1");

    /* Stage 2 Downpour (same seed -> isNewRun:false, hits un-resident afterbirthp.a downpour.ogg) */
    isaac_w32(game + 0x0u, 2u);
    isaac_w32(game + 0x4u, 4u);
    int idle_f2 = isaac_preload_tick();
    check(g_r32_hint_count == 2u && idle_f2 == 0
          && strstr(g_r32_last_json, "\"gen\":2") != NULL
          && strstr(g_r32_last_json, "\"stageKey\":\"2:4:downpour\"") != NULL
          && strstr(g_r32_last_json, "\"isNewRun\":false") != NULL
          && strstr(g_r32_last_json, "[\"resources/packed/r32_afterbirthp.a\",2097152,4096]") != NULL,
          "r32 preload: stage 2 Downpour increments gen, sets isNewRun=false & resets settle guard");

    /* New seed + wild guest pointers in RoomDescriptor[1] must never trap */
    isaac_w32(game + 0x0u, 1u);
    isaac_w32(game + 0x4u, 0u);
    isaac_w32(game + 0x1bb88u, 0xdeadbeefu);
    isaac_w32(game + 0x14u + 1u * 0xb8u + 0x10u, 0xdead0000u);
    isaac_preload_tick();
    check(g_r32_hint_count == 3u
          && strstr(g_r32_last_json, "\"gen\":3") != NULL
          && strstr(g_r32_last_json, "\"isNewRun\":true") != NULL,
          "r32 preload: new seed sets isNewRun=true and ignores wild guest RoomDescriptor pointers");

    /* 3. Idle GL texture drip integration (low-RAM skip, busy skip, floor-first priority) */
    {
        uint32_t w = 128u, h = 128u; /* 64 KiB RGBA (>= LAZY_MIN) */
        uint8_t *rgba_color = (uint8_t *)malloc(w * h * 4u);
        uint8_t *rgba_gray  = (uint8_t *)malloc(w * h * 4u);
        if (rgba_color && rgba_gray) {
            for (uint32_t i = 0; i < w * h; ++i) {
                rgba_color[i * 4 + 0] = 200u; rgba_color[i * 4 + 1] = 40u;
                rgba_color[i * 4 + 2] = 20u;  rgba_color[i * 4 + 3] = 255u;
                rgba_gray[i * 4 + 0] = 255u;  rgba_gray[i * 4 + 1] = 255u;
                rgba_gray[i * 4 + 2] = 255u;  rgba_gray[i * 4 + 3] = 255u;
            }
            isaac_gl_lazy_set_settled();
            int d1 = isaac_lazy_tex_defer(9101u, 0x0DE1u, 0u, 0x1908u, w, h, 0u, 0x1908u, 0x1401u, rgba_color);
            int d2 = isaac_lazy_tex_defer(9102u, 0x0DE1u, 0u, 0x1908u, w, h, 0u, 0x1908u, 0x1401u, rgba_gray);
            isaac_lazy_drip_stats st;
            g_r32_devmem_gb = 4.0;
            isaac_gl_lazy_set_drip_hooks(NULL, r32_devmem_cb);
            int r_low = isaac_gl_lazy_drip(5.0);
            isaac_gl_lazy_drip_stats(&st);
            check(d1 == 1 && d2 == 1 && r_low == 0 && st.drip_skipped_lowram == 1u && st.drip_count == 0u,
                  "r32 gl drip: deviceMemory < 8 GB skips drip and counts drip_skipped_lowram");
            g_r32_devmem_gb = 16.0;
            isaac_gl_lazy_set_drip_hooks(NULL, r32_devmem_cb);
            int r_busy = isaac_gl_lazy_drip(0.0);
            isaac_gl_lazy_drip_stats(&st);
            check(r_busy == 0 && st.drip_skipped_busy == 1u && st.drip_count == 0u,
                  "r32 gl drip: zero frame budget skips drip and counts drip_skipped_busy");
            int r_ok = isaac_gl_lazy_drip(5.0);
            isaac_gl_lazy_drip_stats(&st);
            check(r_ok == 1 && st.drip_count == 1u && !isaac_lazy_tex_pending(9101u),
                  "r32 gl drip: idle desktop frame drips current-floor color texture");
            isaac_lazy_tex_drop(9101u);
            isaac_lazy_tex_drop(9102u);
        }
        free(rgba_color);
        free(rgba_gray);
    }

    /* Clean up test fixtures */
    isaac_w32(0x00c71678u, saved_game);
    isaac_guest_free(cfgs);
    isaac_guest_free(room);
    isaac_guest_free(game);
    isaac_preload_set_hint_cb(NULL);
    isaac_preload_reset();
    isaac_gl_lazy_drip_reset();
    isaac_gl_lazy_set_drip_hooks(NULL, NULL);
    /* Drop synthetic windowed archive entries via empty seed replacement */
    isaac_fs_seed("resources/packed/r32_afterbirth.a", NULL, 0u);
    isaac_fs_seed("resources/packed/r32_afterbirthp.a", NULL, 0u);
    isaac_fs_set_lazy_preader(NULL);
    isaac_fs_set_window_min(0u);
}

static void test_thread_naps(void) {
    check(!isaac_threads_napping(0.0, 100.0), "thread naps: a job that never slept runs every frame");
    check(isaac_threads_napping(150.0, 100.0), "thread naps: a job whose Sleep ends at 150 sits out the frame at 100");
    check(!isaac_threads_napping(100.0, 100.0), "thread naps: and runs on the frame its sleep ends");
    check(!isaac_threads_napping(99.5, 100.0), "thread naps: or any frame after");
}
static void test_render_gate(void) {
    isaac_render_gate_reset();
    check(isaac_render_gate_decide(0.0, 0, 0u) == 0, "render gate: no Game, the frame is drawn");
    isaac_render_gate_resumed(0.0);
    check(isaac_render_gate_decide(10.0, 1, 100u) == 0, "render gate: a frame counter seen first is not a tick");
    isaac_render_gate_presenting(20.0);                  /* render 10 ms */
    isaac_render_gate_resumed(30.0);                     /* 10 ms waiting for the browser's frame: not cost */
    check(isaac_render_gate_decide(40.0, 1, 101u) == 0, "render gate: a tick's own frame is drawn (update 10 ms)");
    isaac_render_gate_presenting(50.0);
    isaac_render_gate_resumed(52.0);
    check(isaac_render_gate_decide(53.0, 1, 101u) == 0,
          "render gate: the in-between frame is drawn when the next tick stays on time (53 - 40 + render 10 + update 10 = 33)");
    isaac_render_gate_presenting(63.0);
    isaac_render_gate_resumed(65.0);
    check(isaac_render_gate_decide(75.0, 1, 102u) == 0, "render gate: the next tick is drawn");
    isaac_render_gate_presenting(95.0);                  /* a 20 ms render: the estimate rises to 12.5 */
    isaac_render_gate_resumed(96.0);
    check(isaac_render_gate_decide(97.0, 1, 102u) == 1,
          "render gate: an in-between frame that would make the next tick late is skipped (97 - 75 + 12.5 + 10 >= 33.3)");
    check(isaac_render_gate_wait_ms() == 0.0,
          "render gate: the skip's wait, 33.33 - (97 - 75 + 10) = 1.33 ms, is less than the 1.67 ms the tick at 75 came late (due 73.33): none");
    check(isaac_render_gate_decide(98.0, 1, 102u) == 0, "render gate: one skip per tick at most");
    check(isaac_render_gate_decide(130.0, 1, 102u) == 0 && isaac_render_gate_decide(200.0, 1, 102u) == 0,
          "render gate: a paused game (no tick) is always drawn");
    check(isaac_render_gate_decide(210.0, 0, 0u) == 0 && isaac_render_gate_decide(220.0, 1, 103u) == 0,
          "render gate: leaving and re-entering a Game forgets the last tick");
    isaac_render_gate_presenting(230.0);
    isaac_render_gate_resumed(231.0);
    check(isaac_render_gate_decide(241.0, 1, 104u) == 0, "render gate: a tick after a long frame");
    isaac_render_gate_presenting(281.0);                 /* a 40 ms render */
    isaac_render_gate_resumed(282.0);
    check(isaac_render_gate_decide(283.0, 1, 104u) == 1 && isaac_render_gate_wait_ms() == 0.0,
          "render gate: a tick already late is not waited for (283 - 241 + update > 33.3)");
    check(isaac_render_gate_skipped() == 2u, "render gate: exactly two frames skipped");

    /* the waits on a schedule: update 5 ms, render 15 ms, every in-between skipped */
    isaac_render_gate_reset();
    check(isaac_render_gate_decide(100.0, 1, 1u) == 0, "render gate (schedule): first sighting");
    isaac_render_gate_resumed(100.0);
    check(isaac_render_gate_decide(105.0, 1, 2u) == 0, "render gate (schedule): a tick, due again at 138.33");
    isaac_render_gate_presenting(120.0);
    isaac_render_gate_resumed(121.0);
    check(isaac_render_gate_decide(122.0, 1, 2u) == 1 && isaac_render_gate_wait_ms() > 11.33 && isaac_render_gate_wait_ms() < 11.34,
          "render gate (schedule): skipped (122 - 105 + 15 + 5 = 37), waiting 138.33 - 122 - 5 = 11.33 ms");
    isaac_render_gate_resumed(137.0);                    /* the timer fired 3.67 ms late */
    check(isaac_render_gate_decide(142.0, 1, 3u) == 0 && isaac_render_gate_carry_ms() > 3.66 && isaac_render_gate_carry_ms() < 3.68,
          "render gate (schedule): the tick at 142 came 3.67 ms after its due 138.33");
    isaac_render_gate_presenting(157.0);
    isaac_render_gate_resumed(158.0);
    check(isaac_render_gate_decide(159.0, 1, 3u) == 1 && isaac_render_gate_wait_ms() > 7.66 && isaac_render_gate_wait_ms() < 7.68,
          "render gate (schedule): so the next wait is 3.67 ms shorter (171.67 - 159 - 5 = 7.67, not 11.33)");
    isaac_render_gate_resumed(200.0);                    /* a long stall */
    check(isaac_render_gate_decide(205.0, 1, 4u) == 0 && isaac_render_gate_carry_ms() == 8.0,
          "render gate (schedule): a tick 33 ms late is made up by 8 ms at most");
    isaac_render_gate_presenting(220.0);
    isaac_render_gate_resumed(221.0);
    check(isaac_render_gate_decide(222.0, 1, 4u) == 1 && isaac_render_gate_wait_ms() > 3.33 && isaac_render_gate_wait_ms() < 3.34,
          "render gate (schedule): the capped catch-up still waits 230.33 - 222 - 5 = 3.33 ms");
    isaac_render_gate_resumed(223.0);                    /* the timer fired 2.33 ms early */
    check(isaac_render_gate_decide(228.0, 1, 5u) == 0 && isaac_render_gate_carry_ms() == 0.0,
          "render gate (schedule): the tick at 228 came 2.33 ms before its due 230.33, which is not made up");
    isaac_render_gate_presenting(243.0);
    isaac_render_gate_resumed(244.0);
    check(isaac_render_gate_decide(245.0, 1, 5u) == 1 && isaac_render_gate_wait_ms() > 11.33 && isaac_render_gate_wait_ms() < 11.34,
          "render gate (schedule): so the next wait is the plain 261.33 - 245 - 5 = 11.33 ms");
    {
        double mean, mx;
        uint32_t n = isaac_render_gate_intervals(2, &mean, &mx);
        check(n == 3u && mean > 40.99 && mean < 41.01 && mx == 63.0,
              "render gate (schedule): three tick intervals after a skip, 37, 63 and 23 ms (mean 41, max 63)");
        check(isaac_render_gate_intervals(2, &mean, &mx) == 0u, "render gate (schedule): and the intervals are forgotten once read");
    }

    /* a drawn in-between frame paces the next tick: update 5 ms, render 5 ms */
    isaac_render_gate_reset();
    check(isaac_render_gate_decide(300.0, 1, 1u) == 0, "render gate (pace): first sighting");
    isaac_render_gate_resumed(300.0);
    check(isaac_render_gate_decide(305.0, 1, 2u) == 0, "render gate (pace): a tick, due again at 338.33");
    check(isaac_render_gate_pace_ms(306.0) == 0.0, "render gate (pace): a tick's own present does not pace");
    isaac_render_gate_presenting(310.0);
    isaac_render_gate_resumed(311.0);
    check(isaac_render_gate_decide(312.0, 1, 2u) == 0, "render gate (pace): the in-between frame is drawn (312 - 305 + 5 + 5 = 17)");
    isaac_render_gate_presenting(317.0);
    check(isaac_render_gate_pace_ms(318.0) > 15.33 && isaac_render_gate_pace_ms(318.0) == 0.0,
          "render gate (pace): its present waits 338.33 - 5 - 318 = 15.33 ms for the next tick, asked once");
    isaac_render_gate_resumed(334.0);
    check(isaac_render_gate_decide(339.0, 1, 3u) == 0 && isaac_render_gate_carry_ms() > 0.66 && isaac_render_gate_carry_ms() < 0.68,
          "render gate (pace): the tick at 339 came 0.67 ms late");
    isaac_render_gate_presenting(344.0);
    isaac_render_gate_resumed(345.0);
    check(isaac_render_gate_decide(346.0, 1, 3u) == 0, "render gate (pace): drawn again");
    isaac_render_gate_resumed(355.0);
    check(isaac_render_gate_decide(360.0, 1, 4u) == 0 && isaac_render_gate_pace_ms(361.0) == 0.0,
          "render gate (pace): a tick drops the pace of an in-between frame that never presented");
    isaac_render_gate_presenting(365.0);
    isaac_render_gate_resumed(366.0);
    check(isaac_render_gate_decide(367.0, 1, 4u) == 0, "render gate (pace): drawn once more");
    check(isaac_render_gate_decide(370.0, 0, 0u) == 0 && isaac_render_gate_pace_ms(371.0) == 0.0,
          "render gate (pace): leaving the Game drops a pending pace");

    /* round 97: on a display faster than 66 Hz the game's own frame limiter
     * (main, 0x0093134d) pads each pass to 1/60 s with Sleep after the present,
     * between the resume and the next update: waiting, not update work */
    isaac_render_gate_reset();
    isaac_render_gate_slept(995.0);                      /* no resume yet: nothing to move */
    check(isaac_render_gate_decide(1000.0, 1, 1u) == 0, "render gate (limiter): first sighting");
    check(isaac_render_gate_decide(1005.0, 1, 2u) == 0 && isaac_render_gate_update_ms() == 0.0,
          "render gate (limiter): a sleep before any resume measures no update");
    isaac_render_gate_resumed(1010.0);
    isaac_render_gate_slept(9.0);                        /* the limiter's Sleep */
    check(isaac_render_gate_decide(1024.0, 1, 3u) == 0 && isaac_render_gate_update_ms() == 5.0,
          "render gate (limiter): the tick's update is 1024 - 1010 - 9 slept = 5 ms, not 14");
    isaac_render_gate_presenting(1027.0);                /* render 3 ms */
    isaac_render_gate_resumed(1030.0);
    isaac_render_gate_slept(7.0);
    check(isaac_render_gate_decide(1041.0, 1, 3u) == 0,
          "render gate (limiter): the in-between frame is drawn (1041 - 1024 + render 3 + update 5 = 25; with the sleep, 34: skipped)");
    /* the present's yield: a pass under 15 ms of work waits for the browser's frame */
    (void)isaac_yield_take_slept();
    isaac_render_gate_slept(4.0);
    isaac_render_gate_slept(5.0);
    isaac_render_gate_slept(-3.0);                       /* a clock that stepped back slept nothing */
    check(isaac_yield_take_slept() == 9.0 && isaac_yield_take_slept() == 0.0,
          "yield (limiter): the main thread's sleeps since the last present add up to 9 ms, taken once");
    check(isaac_yield_work_ms(120.0, 100.0, 9.0) == 11.0,
          "yield (limiter): the pass worked 120 - 100 - 9 slept = 11 ms, under 15: it waits for the browser's frame");
    check(isaac_yield_work_ms(120.0, 0.0, 9.0) == 1e9, "yield: before any present resumed, a pass reads as long");
}

/* Round 111: the render gate draws an in-between pass that holds a newly
 * triggered key or pad button (host_shims_win.c isaac_input_edge_now). */
static void test_input_edges(void) {
    uint8_t cur[0x15d], prev[0x15d];
    memset(cur, 0, sizeof cur); memset(prev, 0, sizeof prev);
    check(!isaac_input_keyboard_edge(cur, prev, 0x15d), "input edge: no key down, no edge");
    cur[5] = 1; prev[5] = 1;
    check(!isaac_input_keyboard_edge(cur, prev, 0x15d), "input edge: a key held since the last update is no edge");
    cur[5] = 0;
    check(!isaac_input_keyboard_edge(cur, prev, 0x15d), "input edge: a key released is no edge");
    cur[0x15c] = 1;
    check(isaac_input_keyboard_edge(cur, prev, 0x15d), "input edge: the last key (0x15c) down now and not before is one");
    cur[0x15c] = 0; cur[0] = 2;
    check(isaac_input_keyboard_edge(cur, prev, 0x15d), "input edge: any nonzero current byte over a zero previous one (key 0, value 2)");
    {
        uint32_t w[8] = {0};
        check(!isaac_input_pad_edge(w), "input edge (pad): nothing down");
        static const char *const what[4] = {
            "input edge (pad): a raw button 0..31 down now, not before ([+0x20] & ~[+0x28])",
            "input edge (pad): a raw button 32..63 ([+0x24] & ~[+0x2c])",
            "input edge (pad): an axis direction 0..31 ([+0x30] & ~[+0x38])",
            "input edge (pad): an axis direction 32..63 ([+0x34] & ~[+0x3c])" };
        static const int at[4] = { 0, 1, 4, 5 };
        for (int k = 0; k < 4; ++k) {
            memset(w, 0, sizeof w);
            w[at[k]] = 0x00010000u;
            int on = isaac_input_pad_edge(w);
            w[at[k] + 2] = 0x00010000u;                   /* the same bit held since the last update */
            check(on && !isaac_input_pad_edge(w), what[k]);
        }
        memset(w, 0, sizeof w);
        w[0] = 0x3u; w[2] = 0x1u;
        check(isaac_input_pad_edge(w), "input edge (pad): one new bit beside one held one");
        w[2] = 0x7u;
        check(!isaac_input_pad_edge(w), "input edge (pad): a bit released (previous set, current clear) is no edge");
    }

    /* the decision: update 5 ms, render 15 ms, so every in-between pass would be skipped */
    isaac_render_gate_reset();
    check(isaac_render_gate_decide_input(100.0, 1, 1u, 1) == 0, "render gate (press): first sighting");
    isaac_render_gate_resumed(100.0);
    check(isaac_render_gate_decide_input(105.0, 1, 2u, 1) == 0 && isaac_render_gate_kept() == 0u,
          "render gate (press): a tick's own pass is drawn anyway, and is not counted as kept for a press");
    isaac_render_gate_presenting(120.0);
    isaac_render_gate_resumed(121.0);
    check(isaac_render_gate_decide_input(122.0, 1, 2u, 0) == 1,
          "render gate (press): an in-between pass with no press is skipped (122 - 105 + 15 + 5 = 37)");
    isaac_render_gate_resumed(137.0);
    check(isaac_render_gate_decide_input(142.0, 1, 3u, 0) == 0, "render gate (press): the next tick");
    isaac_render_gate_presenting(157.0);
    isaac_render_gate_resumed(158.0);
    uint32_t drawn = isaac_render_gate_drawn();
    check(isaac_render_gate_decide_input(159.0, 1, 3u, 1) == 0 && isaac_render_gate_kept() == 1u
          && isaac_render_gate_drawn() == drawn + 1u && isaac_render_gate_skipped() == 1u,
          "render gate (press): the same pass holding a press is drawn, counted as drawn and as kept, not as skipped");
    check(isaac_render_gate_pace_ms(160.0) > 6.66 && isaac_render_gate_pace_ms(160.0) == 0.0,
          "render gate (press): and its present is paced like any drawn in-between frame (asked once)");
    check(isaac_render_gate_decide_input(161.0, 1, 3u, 1) == 0 && isaac_render_gate_kept() == 1u,
          "render gate (press): a later pass before the next tick is drawn anyway and keeps nothing more");
    /* Release 33: heavy-frame phase hint for Lua GC + Node limiter-skip default */
    {
        isaac_render_gate_reset();
        check(isaac_web_frame_limiter_skip() == 0,
              "frame limiter skip: off on non-web builds");
        check(isaac_render_gate_next_is_heavy() == 0,
              "render gate next_is_heavy: 0 after reset");
        isaac_render_gate_resumed(0.0);
        isaac_render_gate_decide_input(5.0, 1, 1u, 0);        /* first sighting */
        isaac_render_gate_presenting(8.0);
        isaac_render_gate_resumed(16.0);
        isaac_render_gate_decide_input(21.0, 1, 2u, 0);       /* tick (update 5 ms) */
        check(isaac_render_gate_next_is_heavy() == 0,
              "render gate next_is_heavy: 0 after tick (upcoming pass is light odd frame)");
        isaac_render_gate_presenting(24.0);                   /* render 3 ms */
        isaac_render_gate_resumed(32.0);
        check(isaac_render_gate_decide_input(33.0, 1, 2u, 0) == 0 && isaac_render_gate_next_is_heavy() == 1,
              "render gate next_is_heavy: 1 after drawn odd frame (upcoming pass is heavy tick)");
        check(isaac_render_gate_decide_input(49.0, 1, 2u, 0) == 0 && isaac_render_gate_next_is_heavy() == 0,
              "render gate next_is_heavy: 0 on paused/repeated non-tick pass (no GC starvation)");
        isaac_render_gate_resumed(50.0);
        isaac_render_gate_decide_input(65.0, 1, 3u, 0);       /* heavy tick */
        isaac_render_gate_presenting(85.0);                   /* 20 ms render -> forces odd skip */
        isaac_render_gate_resumed(86.0);
        check(isaac_render_gate_decide_input(87.0, 1, 3u, 0) == 1 && isaac_render_gate_next_is_heavy() == 0,
              "render gate next_is_heavy: 0 after skipped odd frame (30 fps fallback never starves GC)");
        isaac_render_gate_reset();
    }

    /* off the devices: the input manager's vector at [0x00c57b18 + 8, + 0xc) */
    {
        enum { SAVE = 0x200 };
        static uint8_t save_mgr[16], save_cur[0x15d], save_prev[0x15d], save_area[SAVE];
        const uint32_t mgr = 0x00c57b18u, area = ISAAC_STACK_TOP_VA - 0x30000u;
        const uint32_t vec = area, kbd = area + 0x40u, pad = area + 0x100u;
        memcpy(save_mgr, isaac_g(mgr), 16);
        memcpy(save_cur, isaac_g(0x00c78c10u), 0x15d);
        memcpy(save_prev, isaac_g(0x00c78950u), 0x15d);
        memcpy(save_area, isaac_g(area), SAVE);
        memset(isaac_g(area), 0, SAVE);
        memset(isaac_g(0x00c78c10u), 0, 0x15d);
        memset(isaac_g(0x00c78950u), 0, 0x15d);
        isaac_w32(kbd, 0x00ba1678u);
        isaac_w32(pad, 0x00b82c80u);
        isaac_w32(vec + 0, kbd); isaac_w32(vec + 8, pad);
        isaac_w32(mgr + 8, vec); isaac_w32(mgr + 0xc, vec + 16);
        check(isaac_input_edge_now() == 0, "input edge (devices): a keyboard and a pad, nothing down");
        *(uint8_t *)isaac_g(0x00c78c10u + 0x2cu) = 1;
        check(isaac_input_edge_now() == 1, "input edge (devices): a key down now and not before ([0x00c78c10] over [0x00c78950])");
        *(uint8_t *)isaac_g(0x00c78950u + 0x2cu) = 1;
        check(isaac_input_edge_now() == 0, "input edge (devices): the same key held");
        isaac_w32(pad + 0x30u, 0x8u);
        check(isaac_input_edge_now() == 2, "input edge (devices): a pad axis direction new in [pad+0x30]");
        isaac_w32(pad + 0x38u, 0x8u);
        check(isaac_input_edge_now() == 0, "input edge (devices): and held");
        isaac_w32(pad + 0x24u, 0x1u);
        isaac_w32(mgr + 0xc, vec + 8);                    /* the pad no longer in the vector */
        check(isaac_input_edge_now() == 0, "input edge (devices): a device outside [+8, +0xc) is not read");
        isaac_w32(mgr + 0xc, vec + 16);
        check(isaac_input_edge_now() == 2, "input edge (devices): back in the vector, its new button is read");
        isaac_w32(pad, 0x00b78030u);                      /* NetInputDevice's vtable */
        check(isaac_input_edge_now() == 0, "input edge (devices): another device class is not read as a pad");
        isaac_w32(kbd, 0x00b78030u);
        *(uint8_t *)isaac_g(0x00c78950u + 0x2cu) = 0;
        check(isaac_input_edge_now() == 0, "input edge (devices): the key arrays are read only when a keyboard device is there");
        isaac_w32(kbd, 0x00ba1678u);
        check(isaac_input_edge_now() == 1, "input edge (devices): and are read again with the keyboard back");
        isaac_w32(mgr + 0xc, vec + 12);
        check(isaac_input_edge_now() == 0, "input edge (devices): a vector whose size is not a multiple of 8 is not read");
        memcpy(isaac_g(mgr), save_mgr, 16);
        memcpy(isaac_g(0x00c78c10u), save_cur, 0x15d);
        memcpy(isaac_g(0x00c78950u), save_prev, 0x15d);
        memcpy(isaac_g(area), save_area, SAVE);
    }
}

/* Round 36: the OpenAL model (host_audio.c) advances on THIS clock in the
 * selftest -- its isaac_audio_clock_ms is weak -- so the retire rules are
 * checked at exact instants; and its backend hooks (weak no-ops in the node
 * profile, WebAudio in the web build) are counted here, which pins the
 * contract the web backend is written against. */
static double g_audio_ms;
double isaac_audio_clock_ms(void) { return g_audio_ms; }
static unsigned g_be_plays, g_be_queued, g_be_unqueued, g_be_stops, g_be_clears;
static int g_be_stream;
static uint32_t g_be_head;
static float g_be_offset;
void isaac_audio_backend_play(uint32_t src, uint32_t buffer, float gain, float pitch,
                              int looping, int streaming, uint32_t head, float offset_sec) {
    (void)src; (void)buffer; (void)gain; (void)pitch; (void)looping;
    ++g_be_plays; g_be_stream = streaming; g_be_head = head; g_be_offset = offset_sec;
}
void isaac_audio_backend_queue(uint32_t src, uint32_t buffer) { (void)src; (void)buffer; ++g_be_queued; }
void isaac_audio_backend_unqueue(uint32_t src, uint32_t n) { (void)src; g_be_unqueued += n; }
void isaac_audio_backend_stop(uint32_t src) { (void)src; ++g_be_stops; }
void isaac_audio_backend_clear(uint32_t src) { (void)src; ++g_be_clears; }

/* Round 12f lazy-FS reader for the selftest: records the path it was asked
 * for and fills the buffer with a fixed pattern. */
static unsigned g_lazy_calls;
static char g_lazy_src[128];
static int selftest_lazy_reader(const char *src, uint8_t *dst, uint32_t len) {
    ++g_lazy_calls;
    strncpy(g_lazy_src, src, sizeof g_lazy_src - 1);
    for (uint32_t i = 0; i < len; i++) dst[i] = (uint8_t)"LAZY!!"[i % 6];
    return 1;
}
/* Round 24e/26: a positional reader for a windowed lazy file. The bytes are a
 * function of the absolute offset, so a read served from the wrong window
 * or the wrong place in it is visible. */
#define WIN_FILE_SIZE 3000000u
static unsigned g_pread_calls;
static uint8_t win_byte(uint32_t off) { return (uint8_t)(off * 7u + 3u); }
/* Round 31: the persist/unlink hooks the FS shim calls for written and
 * deleted files (the node driver / the browser page stand here at run time). */
static int g_persist_calls, g_unlink_calls;
static uint32_t g_persist_len;
static char g_persist_key[256];
static char g_unlink_key[256];
static uint8_t g_persist_data[64];
static uintptr_t g_persist_pointer;
static int selftest_persist(const char *key, const char *src, const uint8_t *data, uint32_t len) {
    (void)src;
    ++g_persist_calls;
    g_persist_len = len;
    g_persist_pointer = (uintptr_t)data;
    snprintf(g_persist_key, sizeof g_persist_key, "%s", key);
    if (len) memcpy(g_persist_data, data, len < sizeof g_persist_data ? len : sizeof g_persist_data);
    return 1;
}
static int selftest_unlink(const char *key, const char *src) {
    (void)src;
    ++g_unlink_calls;
    snprintf(g_unlink_key, sizeof g_unlink_key, "%s", key);
    return 1;
}

static int selftest_preader(const char *src, uint8_t *dst, uint32_t off, uint32_t len) {
    (void)src;
    ++g_pread_calls;
    if (off >= WIN_FILE_SIZE) return 0;
    if (len > WIN_FILE_SIZE - off) len = WIN_FILE_SIZE - off;
    for (uint32_t i = 0; i < len; i++) dst[i] = win_byte(off + i);
    return (int)len;
}

/* Round 107: a reader that always fails, and the page's "is this file ranged" */
static int selftest_preader_fail(const char *src, uint8_t *dst, uint32_t off, uint32_t len) {
    (void)src; (void)dst; (void)off; (void)len;
    ++g_pread_calls;
    return -1;
}
static int selftest_ranged_test(const char *src) { return strstr(src, "mods/packed/") != NULL; }

/* Read through the guest API, including EOF. A writable close also lets the
 * persist hook observe which allocation backs the file, without exposing
 * private FS entries to the tests. These fixtures fit in the supplied scratch. */
static int selftest_fs_read_is(uint32_t scratch, const char *path,
                              const uint8_t *expected, uint32_t len) {
    uint32_t mode = scratch + 256u, dst = scratch + 272u;
    memcpy(isaac_g(scratch), path, strlen(path) + 1u);
    memcpy(isaac_g(mode), "a+b", 4u);
    memset(isaac_g(dst), 0xa5, len + 1u);
    CpuState cpu = {0};
    cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000u;
    isaac_w32(cpu.ESP, 0xDEADBEEF);
    isaac_w32(cpu.ESP + 4u, scratch);
    imp_kernel32__GetFileAttributesA(&cpu);
    if (cpu.EAX == 0xFFFFFFFFu || (cpu.EAX & 0x10u)) return 0;
    isaac_w32(cpu.ESP + 8u, mode);
    imp_api_ms_win_crt_stdio__fopen(&cpu);
    uint32_t fh = cpu.EAX;
    if (!fh) return 0;
    /* Append mode preserves the seed; read it from the beginning. */
    isaac_w32(cpu.ESP + 4u, fh);
    isaac_w32(cpu.ESP + 8u, 0u);
    isaac_w32(cpu.ESP + 12u, 0u);  /* SEEK_SET */
    imp_api_ms_win_crt_stdio__fseek(&cpu);
    int seek_ok = cpu.EAX == 0u;
    isaac_w32(cpu.ESP + 4u, dst);
    isaac_w32(cpu.ESP + 8u, 1u);
    isaac_w32(cpu.ESP + 12u, len + 1u);
    isaac_w32(cpu.ESP + 16u, fh);
    imp_api_ms_win_crt_stdio__fread(&cpu);
    int exact = cpu.EAX == len && (!len || memcmp(isaac_g(dst), expected, len) == 0);
    isaac_w32(cpu.ESP + 4u, fh);
    imp_api_ms_win_crt_stdio__fclose(&cpu);
    return seek_ok && exact && cpu.EAX == 0u;
}


/* Issue #31: GameState / ItemPool / RerunState deserialization guards. */
static void test_gamestate_guard(void) {
    isaac_gamestate_reset_rejects();
    check(isaac_gamestate_rejects() == 0u, "gamestate guard: reject counter starts at 0");
    /* valid 4-byte reads at zero, typical, and boundary element counts */
    check(isaac_gamestate_count_ok(0x009d859cu, 4u, 0u, 4u) == 1,
          "gamestate guard: empty u32 vector accepted");
    check(isaac_gamestate_count_ok(0x009d859cu, 4u, 1024u, 4u) == 1,
          "gamestate guard: normal u32 vector accepted");
    check(isaac_gamestate_count_ok(0x009d859cu, 4u, ISAAC_GAMESTATE_MAX_ELEMS, 4u) == 1,
          "gamestate guard: max-elems u32 vector accepted");
    check(isaac_gamestate_count_ok(0x009cdd58u, 4u, ISAAC_GAMESTATE_MAX_ELEMS, 8u) == 1,
          "gamestate guard: max-elems pair vector (8 MiB <= 16 MiB) accepted");
    check(isaac_gamestate_rejects() == 0u, "gamestate guard: valid reads record 0 rejects");
    /* EOF / short reads -- including Issue #31's exact stale guest stack pointer 0x19feabd8 */
    check(isaac_gamestate_count_ok(0x009d859cu, 0u, 0x19feabd8u, 4u) == 0,
          "gamestate guard: EOF with stale stack pointer 0x19feabd8 rejected");
    check(isaac_gamestate_count_ok(0x009d859cu, 0u, 1u, 4u) == 0,
          "gamestate guard: EOF rejected even if uninitialized slot holds small count");
    check(isaac_gamestate_count_ok(0x009ce781u, 2u, 4u, 4u) == 0,
          "gamestate guard: short 2-byte read rejected");
    /* Issue #31's exact misaligned ItemPool bool array count 0x01010101 (16,843,009) */
    check(isaac_gamestate_count_ok(0x009cdd58u, 4u, 0x01010101u, 8u) == 0,
          "gamestate guard: misaligned 0x01010101 pair count rejected");
    /* boundary, byte-budget, overflow, and zero elem_bytes rejections */
    check(isaac_gamestate_count_ok(0x009d859cu, 4u, ISAAC_GAMESTATE_MAX_ELEMS + 1u, 4u) == 0,
          "gamestate guard: count > MAX_ELEMS rejected");
    check(isaac_gamestate_count_ok(0x009cdd58u, 4u, ISAAC_GAMESTATE_MAX_ELEMS, 20u) == 0,
          "gamestate guard: count * elem_bytes > MAX_BYTES rejected");
    check(isaac_gamestate_count_ok(0x009d859cu, 4u, 0x40000000u, 4u) == 0,
          "gamestate guard: 32-bit multiply-wrap count 0x40000000 rejected");
    check(isaac_gamestate_count_ok(0x009d859cu, 4u, 1u, 0u) == 0,
          "gamestate guard: elem_bytes == 0 rejected");
    check(isaac_gamestate_rejects() == 8u, "gamestate guard: 8 bad reads counted");
    isaac_gamestate_load_reject(0x009cda19u, "ItemPool::LoadState");
    check(isaac_gamestate_rejects() == 9u, "gamestate guard: load_reject increments counter");
    isaac_gamestate_reset_rejects();
}

/* Performance optimizations selftest: heap O(1) bin bitmask + in-place realloc
 * + FLAG_LAZY/scan_all, single-pass GL location cache, RB-tree find fastpath,
 * and stb_vorbis codebook decode fastpath. */
static void test_perf_optimizations(void) {
    /* 1. Heap: in-place realloc (fit, shrink, forward-coalesce grow, fallback) & O(1) bins */
    {
        extern uint32_t isaac_guest_alloc(uint32_t n);
        extern void     isaac_guest_free(uint32_t p);
        extern uint32_t isaac_guest_realloc(uint32_t p, uint32_t n);
        uint32_t a = isaac_guest_alloc(128u);
        uint32_t b = isaac_guest_alloc(128u);
        uint32_t c = isaac_guest_alloc(128u); /* fence after b */
        check(a && b && c, "perf heap: three adjacent 128-byte blocks allocated");
        memset(isaac_g(a), 0x42, 128u);
        memset(isaac_g(b), 0x77, 128u);
        /* shrink a in place from 128 -> 32 */
        uint64_t live0 = isaac_heap_live();
        uint32_t a2 = isaac_guest_realloc(a, 32u);
        uint64_t live1 = isaac_heap_live();
        check(a2 == a && live1 < live0 && ((const uint8_t *)isaac_g(a2))[31] == 0x42,
              "perf heap: realloc shrink keeps pointer, bytes, and returns tail to heap");
        /* free b -> a2 can now forward-coalesce grow past its original 128 bytes into b's space! */
        isaac_guest_free(b);
        uint32_t a3 = isaac_guest_realloc(a2, 192u);
        check(a3 == a2 && ((const uint8_t *)isaac_g(a3))[0] == 0x42 && ((const uint8_t *)isaac_g(a3))[31] == 0x42,
              "perf heap: realloc forward-coalesce grows in place without copying");
        /* grow a3 past c (blocked by c) -> must relocate cleanly and keep bytes */
        ((uint8_t *)isaac_g(a3))[191] = 0x99;
        uint32_t a4 = isaac_guest_realloc(a3, 4096u);
        check(a4 && a4 != a3 && ((const uint8_t *)isaac_g(a4))[0] == 0x42 && ((const uint8_t *)isaac_g(a4))[191] == 0x99,
              "perf heap: realloc relocates when next block is busy and preserves payload");
        isaac_guest_free(a4);
        isaac_guest_free(c);

        /* O(1) bin bitmask across exact (<512) and power-of-two (>=512) classes */
        uint32_t ps[20];
        static const uint32_t sizes[20] = { 16, 24, 32, 48, 64, 96, 128, 256, 480, 504,
                                            512, 768, 1024, 2048, 4096, 8192, 16384, 32768, 65536, 131072 };
        int all_ok = 1;
        for (int i = 0; i < 20; ++i) { ps[i] = isaac_guest_alloc(sizes[i]); if (!ps[i]) all_ok = 0; }
        for (int i = 0; i < 20; i += 2) isaac_guest_free(ps[i]);
        for (int i = 0; i < 20; i += 2) { ps[i] = isaac_guest_alloc(sizes[i]); if (!ps[i]) all_ok = 0; }
        for (int i = 0; i < 20; ++i) isaac_guest_free(ps[i]);
        check(all_ok, "perf heap: O(1) bin bitmask serves exact and power-of-two size classes");

        /* FLAG_LAZY + g_isaac_snd_scan_all invariant */
        uint32_t scan0 = g_isaac_snd_scan_all;
        uint32_t sbuf = isaac_guest_alloc(4096u);
        check(isaac_snd_lazy_record(sbuf, 4096u, "sfx/perf_lazy.wav") == 1 && g_isaac_snd_scan_all == scan0,
              "perf heap: heap-backed lazy sound marks FLAG_LAZY without bumping scan_all");
        check(isaac_guest_shrink(sbuf, 16u) == 1, "perf heap: shrink preserves FLAG_LAZY on stub");
        isaac_guest_free(sbuf);
        check(!isaac_snd_lazy_find(sbuf, NULL),
              "perf heap: freeing FLAG_LAZY stub notifies host_snd_lazy and removes record");
        /* Non-heap address must bump scan_all and clear it on removal */
        uint32_t fake_va = 0x00e01234u;
        check(isaac_snd_lazy_record(fake_va, 64u, "sfx/perf_unmarked.wav") == 1 && g_isaac_snd_scan_all == scan0 + 1u,
              "perf heap: non-heap lazy sound sets scan_all fallback");
        isaac_snd_lazy_freed(fake_va, 64u);
        check(g_isaac_snd_scan_all == scan0 && !isaac_snd_lazy_find(fake_va, NULL),
              "perf heap: removing unmarked lazy sound restores scan_all");
    }

    /* 2. GL location cache: single-pass hash+len, prefix distinction, max-length & flush */
    {
        isaac_glc_reset();
        int32_t loc = -99;
        isaac_glc_loc_put(7u, 0u, "u", 1);
        isaac_glc_loc_put(7u, 0u, "u0", 2);
        isaac_glc_loc_put(7u, 0u, "u00", 3);
        isaac_glc_loc_put(7u, 1u, "u", 11);
        char max47[48], over48[49];
        memset(max47, 'a', 47); max47[47] = 0;
        memset(over48, 'b', 48); over48[48] = 0;
        isaac_glc_loc_put(7u, 0u, max47, 47);
        isaac_glc_loc_put(7u, 0u, over48, 48);
        check(isaac_glc_loc_get(7u, 0u, "u", &loc) && loc == 1 &&
              isaac_glc_loc_get(7u, 0u, "u0", &loc) && loc == 2 &&
              isaac_glc_loc_get(7u, 0u, "u00", &loc) && loc == 3 &&
              isaac_glc_loc_get(7u, 1u, "u", &loc) && loc == 11,
              "perf glc: single-pass loc cache distinguishes prefixes and kinds");
        check(isaac_glc_loc_get(7u, 0u, max47, &loc) && loc == 47 &&
              !isaac_glc_loc_get(7u, 0u, over48, &loc) && !isaac_glc_loc_get(7u, 0u, NULL, &loc),
              "perf glc: 47-byte name cached, >=48-byte and NULL safely miss");
        isaac_glc_loc_put(7u, 0u, "u0", 22);
        check(isaac_glc_loc_get(7u, 0u, "u0", &loc) && loc == 22,
              "perf glc: overwrite updates existing entry");
        isaac_glc_loc_flush(7u);
        check(!isaac_glc_loc_get(7u, 0u, "u", &loc), "perf glc: flush clears program locations");
    }

    /* 3. Fastpath: std::map<u32>::find (0x00a12280) */
    {
        extern uint32_t isaac_guest_alloc(uint32_t n);
        extern void     isaac_guest_free(uint32_t p);
        extern uint32_t isaac_fast_rbtree_find_u32(uint32_t self_va, uint32_t key_ptr_va);
        uint32_t arena = isaac_guest_alloc(512u);
        memset(isaac_g(arena), 0, 512u);
        uint32_t map_va = arena, key_va = arena + 16u;
        uint32_t sent = arena + 32u, n1 = arena + 64u, n2 = arena + 96u, n3 = arena + 128u;
        /* sentinel: isnil=1, parent=root */
        isaac_w32(map_va, sent);
        isaac_w32(sent + 4u, sent);
        *(uint8_t *)isaac_g(sent + 0xdu) = 1u;
        isaac_w32(key_va, 100u);
        check(isaac_fast_rbtree_find_u32(map_va, key_va) == sent,
              "perf rbtree: empty tree returns sentinel");
        /* 3-node BST: n2(0x80000000) root, left=n1(10), right=n3(0xffffffff) */
        isaac_w32(sent + 4u, n2);
        isaac_w32(n2 + 0u, n1); isaac_w32(n2 + 8u, n3); isaac_w32(n2 + 0x10u, 0x80000000u);
        isaac_w32(n1 + 0u, sent); isaac_w32(n1 + 8u, sent); isaac_w32(n1 + 0x10u, 10u);
        isaac_w32(n3 + 0u, sent); isaac_w32(n3 + 8u, sent); isaac_w32(n3 + 0x10u, 0xffffffffu);
        isaac_w32(key_va, 10u);
        uint32_t r1 = isaac_fast_rbtree_find_u32(map_va, key_va);
        isaac_w32(key_va, 0x80000000u);
        uint32_t r2 = isaac_fast_rbtree_find_u32(map_va, key_va);
        isaac_w32(key_va, 0xffffffffu);
        uint32_t r3 = isaac_fast_rbtree_find_u32(map_va, key_va);
        isaac_w32(key_va, 11u);
        uint32_t rmiss = isaac_fast_rbtree_find_u32(map_va, key_va);
        check(r1 == n1 && r2 == n2 && r3 == n3 && rmiss == sent,
              "perf rbtree: hits unsigned keys (10, 0x80000000, 0xffffffff) and misses return sentinel");
        /* cyclic tree guard: n1->left = n2 -> must return 0 (fallback to lifted) */
        isaac_w32(n1 + 0u, n2);
        isaac_w32(key_va, 5u);
        check(isaac_fast_rbtree_find_u32(map_va, key_va) == 0u,
              "perf rbtree: cyclic tree safely rejects (returns 0)");
        isaac_guest_free(arena);
    }

    /* 4. Fastpath: stb_vorbis codebook_decode_deinterleave_repeat (0x00aa2580) */
    {
        extern uint32_t isaac_guest_alloc(uint32_t n);
        extern void     isaac_guest_free(uint32_t p);
        extern int      isaac_fast_aa2580_decode(uint32_t f_va, uint32_t c_va, uint32_t outputs_va,
                                                 uint32_t c_inter_p, uint32_t p_inter_p,
                                                 int32_t len, int32_t *total_decode_io);
        extern void    *isaac_fast_aa2580_snap(uint32_t f_va, uint32_t outputs_va, uint32_t c_inter_p,
                                               uint32_t p_inter_p, int32_t len);
        extern void     isaac_fast_aa2580_restore(const void *vp);
        extern int      isaac_fast_aa2580_equal(const void *vp);
        uint32_t mem = isaac_guest_alloc(8192u);
        memset(isaac_g(mem), 0, 8192u);
        uint32_t f_va = mem;
        uint32_t c_va = mem + 0x600u;
        uint32_t cwlen_va = mem + 0x1000u;
        uint32_t mult_va = mem + 0x1040u;
        uint32_t outs_va = mem + 0x1100u;
        uint32_t out0_va = mem + 0x1200u;
        uint32_t out1_va = mem + 0x1300u;
        uint32_t stream_va = mem + 0x1400u;
        uint32_t cip_va = mem + 0x1500u;
        uint32_t pip_va = mem + 0x1504u;
        /* Codebook: dims=3, entries=2, 1-bit codes: bit 0 -> entry 0, bit 1 -> entry 1 */
        isaac_w32(c_va + 0x00u, 3u);
        isaac_w32(c_va + 0x04u, 2u);
        isaac_w32(c_va + 0x08u, cwlen_va);
        *(uint8_t *)isaac_g(c_va + 0x15u) = 1u; /* lookup_type */
        *(uint8_t *)isaac_g(c_va + 0x16u) = 0u; /* sequence_p = 0 */
        isaac_w32(c_va + 0x1cu, mult_va);
        *(uint8_t *)isaac_g(cwlen_va + 0u) = 1u;
        *(uint8_t *)isaac_g(cwlen_va + 1u) = 1u;
        for (unsigned k = 0; k < 1024u; ++k) {
            int16_t z = (int16_t)(k & 1u);
            memcpy(isaac_g(c_va + 0x24u + k * 2u), &z, 2u);
        }
        const float mv[6] = { 1.0f, 2.0f, 3.0f, 10.0f, 20.0f, 30.0f };
        memcpy(isaac_g(mult_va), mv, sizeof mv);
        isaac_w32(outs_va, out0_va);
        isaac_w32(outs_va + 4u, out1_va);
        /* Stream: 8 bytes, first byte 0b00000010 -> bits 0, 1 (entry 0 then entry 1) */
        *(uint8_t *)isaac_g(stream_va) = 0x02u;
        isaac_w32(f_va + 0x20u, stream_va);
        isaac_w32(f_va + 0x28u, stream_va + 8u);
        *(uint8_t *)isaac_g(f_va + 0x570u) = 8u; /* bytes_in_seg */
        isaac_w32(f_va + 0x580u, 0u);
        isaac_w32(f_va + 0x584u, 0u);
        isaac_w32(cip_va, 0u);
        isaac_w32(pip_va, 0u);
        void *sn = isaac_fast_aa2580_snap(f_va, outs_va, cip_va, pip_va, 8);
        int32_t rem = 6;
        int ok1 = isaac_fast_aa2580_decode(f_va, c_va, outs_va, cip_va, pip_va, 8, &rem);
        float o0[4], o1[4];
        memcpy(o0, isaac_g(out0_va), sizeof o0);
        memcpy(o1, isaac_g(out1_va), sizeof o1);
        /* Entry 0 {1,2,3} -> o0[0]=1, o1[0]=2, o0[1]=3 (c_inter=1, p_inter=1);
         * Entry 1 {10,20,30} -> o1[1]=10, o0[2]=20, o1[2]=30 (c_inter=0, p_inter=3) */
        check(ok1 == 1 && rem == 0 && isaac_r32(cip_va) == 0u && isaac_r32(pip_va) == 3u &&
              o0[0] == 1.0f && o1[0] == 2.0f && o0[1] == 3.0f &&
              o1[1] == 10.0f && o0[2] == 20.0f && o1[2] == 30.0f,
              "perf aa2580: sequence_p=0 dims=3 decodes and deinterleaves across channels");
        check(sn && !isaac_fast_aa2580_equal(sn), "perf aa2580: snap detects state change");
        isaac_fast_aa2580_restore(sn);
        check(isaac_fast_aa2580_equal(sn), "perf aa2580: restore returns exact pre-call state");
        /* sequence_p = 1: entry 0 {1,2,3} -> cumulative {1, 3, 6}; entry 1 {10,20,30} -> {10, 30, 60} */
        *(uint8_t *)isaac_g(c_va + 0x16u) = 1u;
        rem = 6;
        int ok2 = isaac_fast_aa2580_decode(f_va, c_va, outs_va, cip_va, pip_va, 8, &rem);
        memcpy(o0, isaac_g(out0_va), sizeof o0);
        memcpy(o1, isaac_g(out1_va), sizeof o1);
        check(ok2 == 1 && rem == 0 && o0[0] == 1.0f && o1[0] == 3.0f && o0[1] == 6.0f &&
              o1[1] == 10.0f && o0[2] == 30.0f && o1[2] == 60.0f,
              "perf aa2580: sequence_p=1 accumulates running sums identically");
        /* bytes_in_seg < 4 stops cleanly without modifying valid_bits=0 */
        isaac_fast_aa2580_restore(sn);
        *(uint8_t *)isaac_g(f_va + 0x570u) = 2u;
        rem = 6;
        int ok3 = isaac_fast_aa2580_decode(f_va, c_va, outs_va, cip_va, pip_va, 8, &rem);
        check(ok3 == 0 && rem == 6 && isaac_r32(f_va + 0x584u) == 0u,
              "perf aa2580: segment boundary (bytes_in_seg < 4) falls back cleanly");
        free(sn);

        /* File-backed ArchivedFile path (stream == 0, vtable[+0x14] == 0x00a69510) */
        {
            uint32_t af_mem = isaac_guest_alloc(0x1000u);
            memset(isaac_g(af_mem), 0, 0x1000u);
            uint32_t af_va = af_mem;
            uint32_t vt_va = af_mem + 0xd00u;
            isaac_w32(vt_va + 0x14u, 0x00a69510u);
            isaac_w32(af_va, vt_va);
            isaac_w32(af_va + 0x18u, 100u);        /* stream_pos */
            isaac_w32(af_va + 0xc1cu, 4u);         /* window pos */
            isaac_w32(af_va + 0xc20u, 16u);        /* window fill */
            memcpy(isaac_g(af_va + 0x81cu + 4u), isaac_g(stream_va), 8u);
            isaac_w32(f_va + 0x14u, af_va);
            isaac_w32(f_va + 0x20u, 0u);           /* stream == 0 -> file-backed */
            *(uint8_t *)isaac_g(f_va + 0x570u) = 8u;
            isaac_w32(f_va + 0x580u, 0u);
            isaac_w32(f_va + 0x584u, 0u);
            isaac_w32(f_va + 0x588u, 0u);
            isaac_w32(cip_va, 0u);
            isaac_w32(pip_va, 0u);
            memset(isaac_g(out0_va), 0, 32u);
            memset(isaac_g(out1_va), 0, 32u);
            *(uint8_t *)isaac_g(c_va + 0x16u) = 0u;
            void *sn2 = isaac_fast_aa2580_snap(f_va, outs_va, cip_va, pip_va, 8);
            rem = 6;
            int ok4 = isaac_fast_aa2580_decode(f_va, c_va, outs_va, cip_va, pip_va, 8, &rem);
            memcpy(o0, isaac_g(out0_va), sizeof o0);
            memcpy(o1, isaac_g(out1_va), sizeof o1);
            check(ok4 == 1 && rem == 0 && isaac_r32(af_va + 0xc1cu) == 8u &&
                  isaac_r32(af_va + 0x18u) == 104u &&
                  o0[0] == 1.0f && o1[0] == 2.0f && o0[1] == 3.0f &&
                  o1[1] == 10.0f && o0[2] == 20.0f && o1[2] == 30.0f,
                  "perf aa2580: file-backed ArchivedFile window decodes and advances pos/spos");
            check(sn2 && !isaac_fast_aa2580_equal(sn2),
                  "perf aa2580: ArchivedFile snap detects window pos change");
            isaac_fast_aa2580_restore(sn2);
            check(isaac_fast_aa2580_equal(sn2) && isaac_r32(af_va + 0xc1cu) == 4u &&
                  isaac_r32(af_va + 0x18u) == 100u,
                  "perf aa2580: ArchivedFile restore restores exact window pos/spos");
            /* Window near refill (fill - pos < 4) stops cleanly */
            isaac_w32(af_va + 0xc1cu, 14u);
            rem = 6;
            int ok5 = isaac_fast_aa2580_decode(f_va, c_va, outs_va, cip_va, pip_va, 8, &rem);
            check(ok5 == 0 && rem == 6 && isaac_r32(af_va + 0xc1cu) == 14u,
                  "perf aa2580: ArchivedFile window boundary (< 4 bytes) falls back cleanly");
            free(sn2);
            isaac_guest_free(af_mem);
        }
        isaac_guest_free(mem);
    }
}

int main(int argc, char **argv) {
    test_render_gate();
    test_input_edges();
    test_thread_naps();
    test_lazy_textures();
    test_gl_rgb_widen();
    test_img_keep();
    test_lazy_sound();
    test_lazy_detach();
    test_eh();
    test_gamestate_guard();
    test_perf_optimizations();
    printf("--- isaac host layer selftest ---\n");
    if (argc > 1) load_image(argv[1]);

    /* 5. THE BLAST-RADIUS INVARIANT: host state must be unreachable by a
     * wild guest pointer. The lifter saw one wild write corrupt the
     * dispatch table and cascade into 1,429 bogus downstream failures. */
    static const char probe = 0;
    uint32_t hva = isaac_va(&probe);
    printf("      host static 0x%08x | guest limit 0x%08x | host base 0x%08x\n",
           hva, ISAAC_GUEST_LIMIT_VA, ISAAC_HOST_BASE_VA);
    check(hva >= ISAAC_HOST_BASE_VA,
          "host static data is above the host base");
    check(!isaac_is_guest_va(hva),
          "host static data is outside the guest-reachable range");
    void *hp = malloc(4096);
    printf("      host malloc 0x%08x\n", isaac_va(hp));
    check(isaac_va(hp) >= ISAAC_HOST_BASE_VA,
          "host malloc also lands above the host base");
    free(hp);
    check(isaac_is_guest_va(ISAAC_IMAGE_END - 1) &&
          isaac_is_guest_va(ISAAC_HEAP_VA + ISAAC_HEAP_SIZE - 1) &&
          isaac_is_guest_va(ISAAC_STACK_TOP_VA - 1) &&
          isaac_is_guest_va(ISAAC_SHIM_BASE + (isaac_import_count - 1) * ISAAC_SHIM_STRIDE),
          "image, heap, stack and shim tokens are all below the guest limit");
    check(ISAAC_HEAP_VA >= ISAAC_IMAGE_END,
          "guest heap is above the image, so a .data overrun hits guest memory");
    check(ISAAC_GUARD_VA + ISAAC_GUARD_SIZE == ISAAC_HOST_BASE_VA,
          "the guard region abuts the host base with no gap");
    { extern uint32_t isaac_fs_slot_cap(void);
      check(isaac_fs_slot_cap() == 0u,
            "r35 dynamic g_fs: zero host RAM allocated before first FS entry"); }

    /* 1. table shape: 622 static IAT imports + the dynamic (LoadLibrary/
     * GetProcAddress) exports the game resolves at runtime (RtlVerifyVersionInfo,
     * wgl*, gl*, xinput, steam ctx, ...). The exact total is a canary that
     * moves only when gen_shims.py's DYNAMIC_EXPORTS changes. */
    /* 106 since round 22 (the five ALC_SOFT_system_events / reopen / pause /
     * resume entry points the mixer asks alcGetProcAddress for); 109 with the
     * three XInput exports Gamepad_init resolves (controllers). */
    check(isaac_import_count == 731, "622 IAT + 109 dynamic imports linked");

    /* 3. tokens are unique and round-trip */
    unsigned round = 0, uniq = 1;
    for (unsigned i = 0; i < isaac_import_count; ++i) {
        isaac_import *imp = &isaac_imports[i];
        if (isaac_resolve_shim(imp->shim_va) == imp) ++round;
        if (i && isaac_imports[i].shim_va <= isaac_imports[i - 1].shim_va)
            uniq = 0;
    }
    check(round == isaac_import_count, "every shim token resolves to its import");
    check(uniq, "shim tokens are strictly increasing (hence unique)");
    check(isaac_resolve_shim(ISAAC_IMAGE_BASE) == NULL,
          "an ordinary guest VA does not resolve to a shim");
    check(isaac_resolve_shim(ISAAC_SHIM_BASE + 1) == NULL,
          "a misaligned token does not resolve");

    /* 3b. IAT binding: needs the .rdata IAT page to be addressable memory. */
    memset(isaac_g(ISAAC_IAT_VA), 0, ISAAC_IAT_SLOTS * 4);
    isaac_boot_bind_iat();
    unsigned bound = 0, slotted = 0;
    for (unsigned i = 0; i < isaac_import_count; ++i) {
        /* Dynamic (LoadLibrary/GetProcAddress) exports have no IAT slot
         * (iat_slot_va == 0) and are bound at resolve time, not here. */
        if (!isaac_imports[i].iat_slot_va) continue;
        ++slotted;
        if (isaac_r32(isaac_imports[i].iat_slot_va) == isaac_imports[i].shim_va)
            ++bound;
    }
    printf("      %u/%u IAT slots hold their shim token (%u dynamic exports unslotted)\n",
           bound, slotted, isaac_import_count - slotted);
    check(bound == slotted, "IAT binding wrote every slotted import");

    /* 2. THE OVERRIDE CHECK.
     * imp_..._errno is hand-written and must return the errno cell VA. The weak
     * fallback for a REAL verdict calls isaac_trap(), which aborts -- so if the
     * override failed to take, this test does not merely fail, it terminates.
     * Reaching the line after the call is itself part of the assertion. */
    CpuState cpu;
    memset(&cpu, 0, sizeof cpu);
    cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
    isaac_w32(cpu.ESP, 0xDEADBEEF);          /* return address */
    imp_api_ms_win_crt_runtime___errno(&cpu);
    printf("      _errno returned 0x%08x\n", cpu.EAX);
    check(cpu.EAX != 0, "strong shim _errno overrode the weak trap");

    /* _set_errno / _errno agree */
    memset(&cpu, 0, sizeof cpu);
    cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
    isaac_w32(cpu.ESP, 0xDEADBEEF);
    isaac_w32(cpu.ESP + 4, 42);
    imp_api_ms_win_crt_runtime___set_errno(&cpu);
    memset(&cpu, 0, sizeof cpu);
    cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
    isaac_w32(cpu.ESP, 0xDEADBEEF);
    imp_api_ms_win_crt_runtime___errno(&cpu);
    check(isaac_r32(cpu.EAX) == 42, "_set_errno(42) then _errno reads back 42");

    /* __acrt_iob_func must hand out three distinct guest-visible blocks */
    uint32_t iob[3];
    for (unsigned i = 0; i < 3; ++i) {
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, i);
        imp_api_ms_win_crt_stdio____acrt_iob_func(&cpu);
        iob[i] = cpu.EAX;
    }
    check(iob[0] && iob[1] && iob[2] && iob[0] != iob[1] && iob[1] != iob[2],
          "__acrt_iob_func returns 3 distinct non-null streams");
    check(isaac_r32(iob[2] + 0x10) == 2, "stderr block carries fd 2 at +0x10");

    /* 4. a STUB is inert but loud, and returns 0 */
    isaac_import *stub = NULL;
    for (unsigned i = 0; i < isaac_import_count; ++i) {
        if (isaac_imports[i].verdict == ISAAC_V_STUB &&
            isaac_imports[i].call_sites > 0) { stub = &isaac_imports[i]; break; }
    }
    check(stub != NULL, "found a STUB import to exercise");
    if (stub) {
        printf("      exercising stub %s!%s (purge %u)\n",
               stub->dll, stub->symbol, stub->arg_bytes);
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0x00401234);
        uint32_t esp0 = cpu.ESP;
        int handled = isaac_indirect_call(stub->shim_va, &cpu);
        check(handled == 1, "isaac_indirect_call handled the shim token");
        check(cpu.EAX == 0, "stub returned 0");
        check(cpu.ESP == esp0 + 4u + stub->arg_bytes,
              "stub popped return address + its stdcall purge");
        check(cpu.EIP == 0x00401234, "stub returned to the caller VA");
        /* PROVES OUR weak definitions won the link. Both this layer and the
         * lifter emitted weak imp_* definitions for the same 591 imports; two
         * weak symbols do not collide, so the linker silently picks one. The
         * lifter's stub returns without recording anything, so a non-zero
         * record count is only possible if ours survived. Neither layer's own
         * tests could catch this, because the bug exists only in the pair. */
        check(isaac_stub_record_count() > 0,
              "this layer's weak stub definitions are the ones linked in");
    }

    /* 6. THE GUEST ALLOCATOR must hand out GUEST addresses.
     * Forwarding guest malloc to the host allocator would return pointers
     * above the guard -- write access to the runtime. This is the check that
     * catches that regression. */
    uint32_t ptrs[8];
    for (unsigned i = 0; i < 8; ++i) {
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, 1024u << i);
        imp_api_ms_win_crt_heap__malloc(&cpu);
        ptrs[i] = cpu.EAX;
    }
    int all_guest = 1, all_distinct = 1;
    for (unsigned i = 0; i < 8; ++i) {
        if (!ptrs[i] || !isaac_is_guest_va(ptrs[i])) all_guest = 0;
        if (ptrs[i] < ISAAC_HEAP_VA ||
            ptrs[i] >= ISAAC_HEAP_VA + ISAAC_HEAP_SIZE) all_guest = 0;
        for (unsigned j = i + 1; j < 8; ++j)
            if (ptrs[i] == ptrs[j]) all_distinct = 0;
    }
    printf("      guest malloc[0] 0x%08x  peak %llu bytes\n",
           ptrs[0], (unsigned long long)isaac_heap_peak());
    check(all_guest, "guest malloc returns pointers inside the GUEST arena");
    check(all_distinct, "guest malloc returns distinct blocks");
    check(isaac_heap_peak() > 0, "heap high-water meter is recording");

    /* the blocks must be writable and not overlap */
    for (unsigned i = 0; i < 8; ++i)
        memset(isaac_g(ptrs[i]), (int)(i + 1), 1024u << i);
    int intact = 1;
    for (unsigned i = 0; i < 8; ++i) {
        const uint8_t *q = (const uint8_t *)isaac_g(ptrs[i]);
        for (uint32_t k = 0; k < (1024u << i); ++k)
            if (q[k] != (uint8_t)(i + 1)) { intact = 0; break; }
    }
    check(intact, "guest heap blocks do not overlap after writing all of them");

    /* free then reallocate: the arena must be reusable */
    uint64_t peak_before = isaac_heap_peak();
    for (unsigned i = 0; i < 8; ++i) {
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, ptrs[i]);
        imp_api_ms_win_crt_heap__free(&cpu);
    }
    memset(&cpu, 0, sizeof cpu);
    cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
    isaac_w32(cpu.ESP, 0xDEADBEEF);
    isaac_w32(cpu.ESP + 4, 4096);
    imp_api_ms_win_crt_heap__malloc(&cpu);
    check(cpu.EAX && isaac_is_guest_va(cpu.EAX),
          "arena is reusable after free (coalescing works)");
    check(isaac_heap_peak() == peak_before,
          "peak is a high-water mark, not the live figure");

    /* Round 12d allocator (segregated free lists, two-way coalescing): the
     * first-fit walk it replaced was 95% of a 470 s boot. */
    {
        extern uint32_t isaac_guest_alloc(uint32_t n);
        extern void     isaac_guest_free(uint32_t p);
        extern uint32_t isaac_guest_realloc(uint32_t p, uint32_t n);
        extern uint32_t isaac_heap_free_blocks(void);
        extern uint32_t isaac_heap_largest_free(void);
        /* coalescing: three neighbours freed middle-last must fold back into
         * one block (backward AND forward merge), leaving the largest free
         * block and the free-block count as they were */
        uint32_t before_largest = isaac_heap_largest_free();
        uint32_t before_blocks = isaac_heap_free_blocks();
        uint32_t a = isaac_guest_alloc(100), b = isaac_guest_alloc(200), c = isaac_guest_alloc(300);
        check(a && b && c && a < b && b < c, "three consecutive blocks come out ascending");
        isaac_guest_free(a);
        isaac_guest_free(c);
        isaac_guest_free(b);
        check(isaac_heap_largest_free() == before_largest && isaac_heap_free_blocks() == before_blocks,
              "freeing neighbours (ends first, middle last) coalesces both ways back to one block");
        /* churn: 4000 random-sized blocks written with their own pattern, freed
         * in a different order, must never overlap or lose their bytes */
        enum { NCH = 4000 };
        static uint32_t ptr[NCH]; static uint32_t len[NCH];
        uint32_t seed = 0x9e3779b9u;
        int churn_ok = 1;
        for (int i = 0; i < NCH; i++) {
            seed = seed * 1664525u + 1013904223u;
            len[i] = 1u + (seed >> 8) % 700u;
            ptr[i] = isaac_guest_alloc(len[i]);
            if (!ptr[i] || (ptr[i] & 7u)) { churn_ok = 0; break; }
            memset(isaac_g(ptr[i]), (int)(i & 0xff), len[i]);
            if (i % 3 == 2) {                 /* free an earlier one to fragment */
                int j = (int)((seed >> 4) % (uint32_t)i);
                if (ptr[j]) { isaac_guest_free(ptr[j]); ptr[j] = 0; }
            }
        }
        for (int i = 0; i < NCH && churn_ok; i++) {
            if (!ptr[i]) continue;
            const uint8_t *q = (const uint8_t *)isaac_g(ptr[i]);
            for (uint32_t k = 0; k < len[i]; k++)
                if (q[k] != (uint8_t)(i & 0xff)) { churn_ok = 0; break; }
        }
        check(churn_ok, "4000-block churn: every surviving block still holds its own pattern (no overlap)");
        /* realloc keeps the bytes */
        uint32_t r = isaac_guest_alloc(40);
        memset(isaac_g(r), 0x5a, 40);
        r = isaac_guest_realloc(r, 4000);
        check(r && ((const uint8_t *)isaac_g(r))[39] == 0x5a, "realloc to a larger block keeps the old bytes");
        isaac_guest_free(r);
        for (int i = 0; i < NCH; i++) if (ptr[i]) isaac_guest_free(ptr[i]);
        check(isaac_heap_largest_free() == before_largest && isaac_heap_free_blocks() == before_blocks,
              "after freeing everything the arena is one block again (no leaked fragments)");
        /* the guards: a double free and a foreign pointer are refused, not acted on */
        uint32_t d = isaac_guest_alloc(64);
        isaac_guest_free(d);
        isaac_guest_free(d);
        isaac_guest_free(ISAAC_STACK_TOP_VA - 0x100);
        uint32_t e = isaac_guest_alloc(64);
        check(e == d, "a double free is ignored and the block is reused exactly once");
        isaac_guest_free(e);
    }

    /* Round 101: a full arena overflows into segments from the host heap instead
     * of answering NULL (a long run, or a mod's Lua heap, ended the game there).
     * Five 96 MiB blocks cannot all lie in a 384 MiB arena: the ones that do not
     * fit must come from above the host base, be guest memory to every check,
     * hold their bytes, and go back on the same lists when freed. */
    {
        extern uint32_t isaac_guest_alloc(uint32_t n);
        extern void     isaac_guest_free(uint32_t p);
        extern uint32_t isaac_guest_realloc(uint32_t p, uint32_t n);
        extern uint32_t isaac_heap_overflow_segments(void);
        extern uint32_t isaac_heap_largest_free(void);
        extern uint32_t isaac_heap_free_blocks(void);
        extern uint64_t isaac_heap_live(void);
        enum { NBIG = 5 };
        const uint32_t CH = 48u << 20;
        const uint32_t arena_largest = isaac_heap_largest_free(), arena_blocks = isaac_heap_free_blocks();
        const uint64_t live0 = isaac_heap_live();
        uint32_t big[NBIG], above = 0, below = 0;
        int all = 1, guest = 1, bytes_ok = 1;
        check(isaac_heap_overflow_segments() == 0, "no overflow segment while the arena has room");
        check(!isaac_is_guest_va(ISAAC_HOST_BASE_VA + 0x40u), "host memory is not guest memory before any overflow");
        for (int i = 0; i < NBIG; ++i) {
            big[i] = isaac_guest_alloc(CH);
            if (!big[i]) { all = 0; continue; }
            if (big[i] >= ISAAC_HOST_BASE_VA) ++above; else ++below;
            guest &= isaac_is_guest_va(big[i]) && isaac_is_guest_va(big[i] + CH - 1u);
            memset(isaac_g(big[i]), 0xA0 + i, 64);
            memset(isaac_g(big[i] + CH - 64u), 0xB0 + i, 64);
        }
        printf("      five 48 MiB blocks: %u in the arena, %u in %u overflow segment(s)\n",
               below, above, isaac_heap_overflow_segments());
        check(all, "five 48 MiB blocks are all served although the arena holds 96 MiB");
        check(above >= 2 && below >= 1 && isaac_heap_overflow_segments() == above,
              "the blocks the arena cannot hold come from overflow segments above the host base");
        check(guest, "an overflow block is guest memory to isaac_is_guest_va, first byte to last");
        check(!isaac_is_guest_va(ISAAC_HOST_BASE_VA + 0x40u), "host memory outside the segments is still not guest memory");
        for (int i = 0; i < NBIG && all; ++i) {
            const uint8_t *q = (const uint8_t *)isaac_g(big[i]);
            for (unsigned k = 0; k < 64u; ++k)
                if (q[k] != (uint8_t)(0xA0 + i) || q[CH - 64u + k] != (uint8_t)(0xB0 + i)) bytes_ok = 0;
        }
        check(bytes_ok, "every block still holds its own bytes at both ends (no overlap across regions)");
        {   /* small blocks while the arena is full: coalescing inside a segment, and the guards */
            const uint32_t segs = isaac_heap_overflow_segments();
            uint32_t a = isaac_guest_alloc(1000), b = isaac_guest_alloc(2000), c = isaac_guest_alloc(3000);
            check(a && b && c, "small blocks are served while the arena is full");
            uint32_t r = isaac_guest_alloc(48);
            memset(isaac_g(r), 0x5a, 48);
            r = isaac_guest_realloc(r, 70000);
            check(r && ((const uint8_t *)isaac_g(r))[47] == 0x5a, "realloc keeps the old bytes with overflow in play");
            isaac_guest_free(r);
            isaac_guest_free(a); isaac_guest_free(c); isaac_guest_free(b);
            isaac_guest_free(b);                                   /* a double free in whichever region */
            check(isaac_heap_overflow_segments() <= segs + 1u, "small blocks do not take a segment each");
        }
        for (int i = 0; i < NBIG; ++i) if (big[i]) isaac_guest_free(big[i]);
        isaac_guest_free(big[NBIG - 1]);                           /* double free of an overflow block: refused */
        check(isaac_heap_live() == live0, "freeing everything returns the live count to where it was");
        check(isaac_heap_largest_free() >= arena_largest && isaac_heap_free_blocks() <= arena_blocks + isaac_heap_overflow_segments(),
              "the arena is one block again and each segment is one block (no coalescing across a region's end)");
        {   /* the segments are reused, not multiplied */
            const uint32_t segs = isaac_heap_overflow_segments();
            for (int i = 0; i < NBIG; ++i) big[i] = isaac_guest_alloc(CH);
            check(big[NBIG - 1] && isaac_heap_overflow_segments() == segs, "a second fill reuses the segments it already has");
            for (int i = 0; i < NBIG; ++i) if (big[i]) isaac_guest_free(big[i]);
        }
    }

    /* VirtualAlloc must also stay inside the guest range and zero its memory */
    memset(&cpu, 0, sizeof cpu);
    cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
    isaac_w32(cpu.ESP, 0xDEADBEEF);
    isaac_w32(cpu.ESP + 4, 0);        /* lpAddress  */
    isaac_w32(cpu.ESP + 8, 65536);    /* dwSize     */
    isaac_w32(cpu.ESP + 12, 0x1000);  /* MEM_COMMIT */
    isaac_w32(cpu.ESP + 16, 0x04);
    imp_kernel32__VirtualAlloc(&cpu);
    uint32_t va = cpu.EAX;
    int zeroed = 1;
    if (va) {
        const uint8_t *q = (const uint8_t *)isaac_g(va);
        for (uint32_t k = 0; k < 65536; ++k) if (q[k]) { zeroed = 0; break; }
    }
    check(va && isaac_is_guest_va(va), "VirtualAlloc returns a guest address");
    check(zeroed, "VirtualAlloc zeroes its memory (malloc does not)");

    /* the TEB must be installable and give fs:[0] an empty SEH chain */
    isaac_boot_install_teb();
    check(isaac_r32(ISAAC_TEB_VA + 0x00) == 0xFFFFFFFFu,
          "TEB ExceptionList is an empty SEH chain");
    check(isaac_r32(ISAAC_TEB_VA + 0x18) == ISAAC_TEB_VA, "TEB Self is correct");
    check(isaac_r32(ISAAC_PEB_VA + 0x08) == ISAAC_IMAGE_BASE,
          "PEB ImageBaseAddress is the image base");

    /* 7. __RTDynamicCast against REAL RTTI.
     * Validating a dynamic_cast implementation against a mock proves only that
     * the mock agrees with the implementation. These are genuine MSVC
     * descriptor chains read out of the shipped .rdata, so the shim is
     * exercised on the same bytes the game will hand it. Requires the memory
     * image; skipped if it could not be loaded. */
    if (g_image_loaded && G_NRTTI > 0) {
        unsigned ok_up = 0, ok_neg = 0;
        for (unsigned i = 0; i < G_NRTTI; ++i) {
            const RttiCase *rc = &g_rtti[i];
            /* Synthesise an object: first dword is the vfptr. Put it in the
             * guest heap so it is a realistic address. */
            uint32_t obj = ISAAC_HEAP_VA + 0x10000 + i * 64;
            isaac_w32(obj, rc->vftable);

            /* upcast to a real base in the hierarchy */
            memset(&cpu, 0, sizeof cpu);
            cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
            isaac_w32(cpu.ESP, 0xDEADBEEF);
            isaac_w32(cpu.ESP + 4, obj);
            isaac_w32(cpu.ESP + 8, 0);
            isaac_w32(cpu.ESP + 12, rc->typeDescriptor);
            isaac_w32(cpu.ESP + 16, rc->baseTypeDescriptor);
            isaac_w32(cpu.ESP + 20, 0);
            imp_vcruntime140____RTDynamicCast(&cpu);
            uint32_t got = cpu.EAX;
            uint32_t want = obj + (uint32_t)rc->mdisp;
            if (got == want) ++ok_up;
            else printf("      RTTI[%u] %s -> %s: got 0x%08x want 0x%08x\n",
                        i, rc->name, rc->baseName, got, want);

            /* negative: a type descriptor that is not in this hierarchy at all */
            memset(&cpu, 0, sizeof cpu);
            cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
            isaac_w32(cpu.ESP, 0xDEADBEEF);
            isaac_w32(cpu.ESP + 4, obj);
            isaac_w32(cpu.ESP + 8, 0);
            isaac_w32(cpu.ESP + 12, rc->typeDescriptor);
            isaac_w32(cpu.ESP + 16, ISAAC_IMAGE_BASE + 0x1000);  /* not a TD */
            isaac_w32(cpu.ESP + 20, 0);
            imp_vcruntime140____RTDynamicCast(&cpu);
            if (cpu.EAX == 0) ++ok_neg;
        }
        printf("      RTTI cases: %u/%u upcasts, %u/%u correct nulls\n",
               ok_up, G_NRTTI, ok_neg, G_NRTTI);
        check(ok_up == G_NRTTI,
              "__RTDynamicCast resolves real upcasts through real RTTI");
        check(ok_neg == G_NRTTI,
              "__RTDynamicCast returns null for a type not in the hierarchy");

        /* null in, null out -- and it must not walk anything */
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, 0);
        imp_vcruntime140____RTDynamicCast(&cpu);
        check(cpu.EAX == 0, "__RTDynamicCast(nullptr) is nullptr");
        isaac_cxx_report();
    } else {
        printf("      (RTTI cases skipped: memory image not loaded)\n");
    }

    /* 8. The 16 imports on the critical path to main() must all be real. */
    {
        static const char *boot16[] = {
            "_set_app_type", "_set_fmode", "__p__commode", "_crt_atexit",
            "_configure_narrow_argv", "InitializeSListHead", "_controlfp_s",
            "_configthreadlocale", "_initialize_narrow_environment",
            "InitializeCriticalSectionAndSpinCount", "GetModuleHandleW",
            "IsProcessorFeaturePresent", "memset", "IsDebuggerPresent",
            "SetUnhandledExceptionFilter", "UnhandledExceptionFilter",
        };
        unsigned found = 0, real = 0;
        for (unsigned i = 0; i < sizeof boot16 / sizeof boot16[0]; ++i)
            for (unsigned j = 0; j < isaac_import_count; ++j)
                if (!strcmp(isaac_imports[j].symbol, boot16[i])) {
                    ++found;
                    if (isaac_imports[j].verdict == ISAAC_V_REAL ||
                        isaac_imports[j].verdict == ISAAC_V_PROVIDED) ++real;
                    break;
                }
        printf("      boot-critical: %u/16 present, %u REAL/PROVIDED\n",
               found, real);
        check(found == 16, "all 16 boot-critical imports are in the table");
        check(real == 16, "all 16 are REAL or PROVIDED, none left a stub");
    }

    /* They must EXECUTE, not trap. A weak fallback for a REAL verdict aborts,
     * so reaching the line after each call is part of the assertion. */
    memset(&cpu, 0, sizeof cpu);
    cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
    isaac_w32(cpu.ESP, 0xDEADBEEF);
    imp_kernel32__IsDebuggerPresent(&cpu);
    check(cpu.EAX == 0, "IsDebuggerPresent returns 0 without trapping");

    memset(&cpu, 0, sizeof cpu);
    cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
    isaac_w32(cpu.ESP, 0xDEADBEEF);
    imp_api_ms_win_crt_stdio____p__commode(&cpu);
    check(cpu.EAX && isaac_is_guest_va(cpu.EAX),
          "__p__commode returns a guest-visible cell the CRT writes through");

    memset(&cpu, 0, sizeof cpu);
    cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
    isaac_w32(cpu.ESP, 0xDEADBEEF);
    isaac_w32(cpu.ESP + 4, 10);          /* PF_XMMI64 (SSE2) */
    imp_kernel32__IsProcessorFeaturePresent(&cpu);
    check(cpu.EAX == 1, "IsProcessorFeaturePresent reports SSE2 available");

    memset(&cpu, 0, sizeof cpu);
    cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
    isaac_w32(cpu.ESP, 0xDEADBEEF);
    isaac_w32(cpu.ESP + 4, 0);
    imp_kernel32__GetModuleHandleW(&cpu);
    check(cpu.EAX == ISAAC_IMAGE_BASE,
          "GetModuleHandleW(NULL) returns the image base");

    /* Unlifted thunk decoding (boot round 12): the static-destructor pass
     * calls adjustor thunks (`add ecx, imm8; jmp rel32`) and bare `jmp rel32`
     * thunks that no function-start scan recorded. The indirect-call fallback
     * decodes them from the image bytes instead of trapping. */
    {
        extern int isaac_decode_thunk(uint32_t va, int32_t *ecx_delta, uint32_t *dest);
        /* 0x0069d1f0: 83 C1 04 E9 48 FE D6 FF  -> add ecx,4; jmp 0x0040d040 */
        int32_t d = 0; uint32_t dest = 0;
        int ok = isaac_decode_thunk(0x0069d1f0u, &d, &dest);
        check(ok && d == 4 && dest == 0x0040d040u, "adjustor thunk 0x0069d1f0 decodes to add ecx,4; jmp 0x0040d040");
        /* 0x007df3e0: E9 5B B7 24 00 -> jmp 0x00a2ab40 */
        ok = isaac_decode_thunk(0x007df3e0u, &d, &dest);
        check(ok && d == 0 && dest == 0x00a2ab40u, "jump thunk 0x007df3e0 decodes to jmp 0x00a2ab40");
        /* a real function prologue is not a thunk */
        ok = isaac_decode_thunk(0x0040ccd0u, &d, &dest);
        check(!ok, "a push ebp prologue is not decoded as a thunk");
    }

    /* Follow two adjustor thunks through the public dispatcher into a real
     * destructor, including its guest write and RET stack effects. */
    {
        extern void recomp_call_indirect(CpuState *restrict s, uint32_t target);
        const uint32_t first = 0x00401000u, second = 0x00401010u;
        const uint32_t stack = ISAAC_STACK_TOP_VA - 0x1000;
        const uint32_t return_va = 0x0040ccd0u;
        const uint8_t first_code[8] = {0x83, 0xc1, 0xfc, 0xe9, 0, 0, 0, 0};
        const uint8_t second_code[11] = {
            0x81, 0xc1, 0x04, 0x01, 0x00, 0x00, 0xe9, 0, 0, 0, 0
        };
        uint8_t saved_first[sizeof first_code], saved_second[sizeof second_code];
        uint32_t object = isaac_guest_alloc(0x10cu);
        check(object != 0, "allocate a guest object for chained adjustor thunks");
        if (object) {
            const uint32_t receiver = object + 0x104u;
            memcpy(saved_first, isaac_g(first), sizeof saved_first);
            memcpy(saved_second, isaac_g(second), sizeof saved_second);
            memcpy(isaac_g(first), first_code, sizeof first_code);
            memcpy(isaac_g(second), second_code, sizeof second_code);
            isaac_w32(first + 4, second - (first + sizeof first_code));
            isaac_w32(second + 7, 0x00a67fd0u - (second + sizeof second_code));

            isaac_w32(receiver - 4, 0x13579bdfu);
            isaac_w32(receiver, 0x11223344u);
            isaac_w32(receiver + 4, 0x2468ace0u);
            memset(&cpu, 0, sizeof cpu);
            cpu.ECX = receiver - 0x100u;
            cpu.ESP = stack;
            cpu.EIP = second;
            isaac_w32(stack, return_va);
            recomp_call_indirect(&cpu, first);

            check(isaac_r32(receiver) == 0x00ba04acu,
                  "chained adjustor thunks execute the real destructor vtable store");
            check(cpu.ECX == receiver,
                  "chained adjustor thunks apply signed imm8 and imm32 ECX adjustments");
            check(cpu.ESP == stack + 4,
                  "chained adjustor thunk callee RET pops exactly one stack word");
            check(cpu.EIP == return_va,
                  "chained adjustor thunk callee RET loads the guest return address");
            check(isaac_r32(receiver - 4) == 0x13579bdfu &&
                  isaac_r32(receiver + 4) == 0x2468ace0u,
                  "chained adjustor thunk destructor preserves adjacent guest words");

            memcpy(isaac_g(first), saved_first, sizeof saved_first);
            memcpy(isaac_g(second), saved_second, sizeof saved_second);
            isaac_guest_free(object);
        }
    }

    /* Host fastpath (boot round 12): exact re-implementations of the three
     * leaf functions that dominate the boot. Spec vectors here; the boot's
     * ISAAC_FASTPATH_VERIFY=1 mode compares against the lifted bodies on
     * real data. */
    {
        extern uint32_t isaac_fast_adler32(uint32_t, uint32_t, uint32_t);
        extern void isaac_fast_unfilter(uint32_t, uint32_t, uint32_t, uint32_t);
        extern void isaac_fast_premultiply(uint32_t, uint32_t, uint32_t);
        uint32_t buf = ISAAC_STACK_TOP_VA - 0x3000;
        const char *w = "Wikipedia";
        for (int i = 0; i < 9; i++) *(uint8_t *)isaac_g(buf + i) = (uint8_t)w[i];
        check(isaac_fast_adler32(1u, buf, 9u) == 0x11E60398u, "adler32(\"Wikipedia\") == 0x11E60398 (RFC 1950)");
        check(isaac_fast_adler32(1u, 0u, 9u) == 1u, "adler32 of a NULL buffer is 1, as zlib defines it");
        /* 6000 bytes: crosses the NMAX (5552) chunk boundary and drives both
         * sums past 65521, so the modulus and the chunking are both pinned
         * (expected value from Python's zlib.adler32 on the same bytes). */
        uint32_t big = ISAAC_STACK_TOP_VA - 0x20000;
        for (uint32_t i = 0; i < 6000u; i++) *(uint8_t *)isaac_g(big + i) = (uint8_t)(i * 7u + 3u);
        check(isaac_fast_adler32(1u, big, 6000u) == 0x26A8AC6Eu, "adler32 over 6000 bytes (past NMAX and the modulus) == 0x26A8AC6E");
        /* all 0xff: without the NMAX chunking s2 overflows 32 bits before the
         * modulus is applied, so this also pins the chunk size. */
        for (uint32_t i = 0; i < 6000u; i++) *(uint8_t *)isaac_g(big + i) = 0xffu;
        check(isaac_fast_adler32(1u, big, 6000u) == 0xA49759EAu, "adler32 over 6000 x 0xff (s2 would overflow unchunked) == 0xA49759EA");
        /* png_row_info: rowbytes 6, pixel_depth 24 (bpp 3) */
        uint32_t info = ISAAC_STACK_TOP_VA - 0x3100, row = ISAAC_STACK_TOP_VA - 0x3200,
                 prev = ISAAC_STACK_TOP_VA - 0x3300;
        isaac_w32(info + 0, 2); isaac_w32(info + 4, 6);
        *(uint8_t *)isaac_g(info + 0xb) = 24;
        const uint8_t prow[6] = {10, 20, 30, 40, 50, 60};
        for (int i = 0; i < 6; i++) *(uint8_t *)isaac_g(prev + i) = prow[i];
        const uint8_t sub[6] = {1, 2, 3, 4, 5, 6};
        for (int i = 0; i < 6; i++) *(uint8_t *)isaac_g(row + i) = sub[i];
        isaac_fast_unfilter(info, row, prev, 1);        /* Sub: row[i] += row[i-3] */
        check(*(uint8_t *)isaac_g(row + 3) == 5 && *(uint8_t *)isaac_g(row + 5) == 9, "PNG Sub filter");
        for (int i = 0; i < 6; i++) *(uint8_t *)isaac_g(row + i) = sub[i];
        isaac_fast_unfilter(info, row, prev, 2);        /* Up */
        check(*(uint8_t *)isaac_g(row + 0) == 11 && *(uint8_t *)isaac_g(row + 5) == 66, "PNG Up filter");
        for (int i = 0; i < 6; i++) *(uint8_t *)isaac_g(row + i) = sub[i];
        isaac_fast_unfilter(info, row, prev, 3);        /* Avg: [0]=1+10/2=6, [3]=4+(6+40)/2=27 */
        check(*(uint8_t *)isaac_g(row + 0) == 6 && *(uint8_t *)isaac_g(row + 3) == 27, "PNG Average filter");
        for (int i = 0; i < 6; i++) *(uint8_t *)isaac_g(row + i) = sub[i];
        isaac_fast_unfilter(info, row, prev, 4);        /* Paeth: [0]=1+10=11; [3]: a=11 b=40 c=10 p=41 pa=30 pb=1 pc=31 -> b -> 44 */
        check(*(uint8_t *)isaac_g(row + 0) == 11 && *(uint8_t *)isaac_g(row + 3) == 44, "PNG Paeth filter");
        /* Paeth tie-break: pb == pc must pick b (the spec's order a, b, c).
         * bpp 1, prev [4, 0], raw [2, 10]: [0] = 2+4 = 6; [1]: a=6 b=0 c=4
         * p=2 pa=4 pb=2 pc=2 -> b -> 10; choosing c would produce 14. */
        isaac_w32(info + 4, 2); *(uint8_t *)isaac_g(info + 0xb) = 8;
        *(uint8_t *)isaac_g(prev + 0) = 4; *(uint8_t *)isaac_g(prev + 1) = 0;
        *(uint8_t *)isaac_g(row + 0) = 2; *(uint8_t *)isaac_g(row + 1) = 10;
        isaac_fast_unfilter(info, row, prev, 4);
        check(*(uint8_t *)isaac_g(row + 0) == 6 && *(uint8_t *)isaac_g(row + 1) == 10, "PNG Paeth tie-break prefers b over c");
        {
            static const struct { unsigned a, b, c, pred; } cases[] = {
                { 0u, 3u, 1u, 3u }, { 3u, 0u, 2u, 0u },
                { 0u, 255u, 85u, 255u }, { 255u, 0u, 170u, 0u },
                { 0u, 255u, 127u, 127u }, { 255u, 0u, 128u, 128u }
            };
            isaac_w32(info + 4u, 2u);
            *(uint8_t *)isaac_g(info + 0xbu) = 8u;
            for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
                unsigned a = cases[i].a, b = cases[i].b, c = cases[i].c;
                uint8_t raw = (uint8_t)(251u + i);
                uint8_t guarded_row[4] = { 0x6du, (uint8_t)(a - c), raw, 0xa7u };
                const uint8_t guarded_prev[4] = { 0xb3u, (uint8_t)c, (uint8_t)b, 0x4eu };
                uint8_t expected_info[16];
                char label[144];
                memcpy(isaac_g(row - 1u), guarded_row, sizeof guarded_row);
                memcpy(isaac_g(prev - 1u), guarded_prev, sizeof guarded_prev);
                memcpy(expected_info, isaac_g(info), sizeof expected_info);
                /* Updating byte zero produces a. Byte one then sees the
                 * chosen (a,b,c), including modulo-256 sample addition. */
                guarded_row[1] = (uint8_t)a;
                guarded_row[2] = (uint8_t)(raw + cases[i].pred);
                isaac_fast_unfilter(info, row, prev, 4u);
                snprintf(label, sizeof label, "PNG Paeth (%u,%u,%u) selects %u in a guarded row update", a, b, c, cases[i].pred);
                check(memcmp(isaac_g(row - 1u), guarded_row, sizeof guarded_row) == 0
                      && memcmp(isaac_g(prev - 1u), guarded_prev, sizeof guarded_prev) == 0
                      && memcmp(isaac_g(info), expected_info, sizeof expected_info) == 0,
                      label);
            }
        }
        isaac_w32(info + 4, 6); *(uint8_t *)isaac_g(info + 0xb) = 24;
        /* premultiply with an identity-free table: table[(a<<8)|v] = v/2 */
        uint32_t tbl = ISAAC_STACK_TOP_VA - 0x14000;   /* 64 KB in the guest stack scratch */
        for (uint32_t a = 0; a < 256; a++) for (uint32_t v = 0; v < 256; v++)
            *(uint8_t *)isaac_g(tbl + (a << 8) + v) = (uint8_t)(v / 2);
        uint32_t px = ISAAC_STACK_TOP_VA - 0x3400;
        const uint8_t pix[12] = {200, 100, 50, 0xff,  200, 100, 50, 0,  200, 100, 50, 0x80};
        for (int i = 0; i < 12; i++) *(uint8_t *)isaac_g(px + i) = pix[i];
        isaac_fast_premultiply(px, 3, tbl);
        check(*(uint8_t *)isaac_g(px + 0) == 200 && *(uint8_t *)isaac_g(px + 3) == 0xff,
              "premultiply leaves alpha 0xff pixels alone");
        check(isaac_r32(px + 4) == 0, "premultiply zeroes alpha 0 pixels");
        check(*(uint8_t *)isaac_g(px + 8) == 100 && *(uint8_t *)isaac_g(px + 10) == 25 && *(uint8_t *)isaac_g(px + 11) == 0x80,
              "premultiply maps R,G,B through the alpha table and keeps alpha");
    }

    /* 0x00aa2580, pair accumulation only. Packet/refill behavior stays in
     * the original decoder; every rejected block must remain untouched. */
    {
        uint32_t arena = ISAAC_STACK_TOP_VA - 0x18000u;
        uint32_t frame = arena + 0x80u, book = arena + 0x100u;
        uint32_t table = arena + 0x200u, left = arena + 0x300u, right = arena + 0x400u;
        uint8_t baseline[0x500], expected[0x500], snapshot[0x500];
        uint32_t last = 0x12345678u;
        memset(isaac_g(arena), 0xa5, sizeof baseline);
        isaac_w32(frame - 4u, book);
        isaac_w32(frame - 8u, 6u);
        isaac_w32(frame - 0x14u, left - right);
        isaac_w32(book + 0x1cu, table);
        {
            const float source[] = { 999.0f, 1.0f, -2.0f, 3.0f, 4.0f, -5.0f, 6.0f };
            const float l[] = { 10.0f, 20.0f, 30.0f }, r[] = { 100.0f, 200.0f, 300.0f };
            const float want_l[] = { 11.0f, 23.0f, 25.0f }, want_r[] = { 98.0f, 204.0f, 306.0f };
            memcpy(isaac_g(table), source, sizeof source);
            memcpy(isaac_g(left), l, sizeof l);
            memcpy(isaac_g(right), r, sizeof r);
            memcpy(baseline, isaac_g(arena), sizeof baseline);
            memcpy(expected, baseline, sizeof expected);
            memcpy(expected + (left - arena), want_l, sizeof want_l);
            memcpy(expected + (right - arena), want_r, sizeof want_r);
            check(isaac_fast_aa2580_pairs(frame, right, 4u, 1u, 0u, &last) == 3u
                  && last == 0x43990000u
                  && memcmp(isaac_g(arena), expected, sizeof expected) == 0,
                  "audio pairs: interleaved source offset, left/right order and odd terminal index preserve all other bytes");
        }
        memcpy(isaac_g(arena), baseline, sizeof baseline);
        isaac_w32(frame - 8u, 5u);
        memcpy(expected, isaac_g(arena), sizeof expected);
        {
            const float want_l[] = { 11.0f, 23.0f }, want_r[] = { 98.0f, 204.0f };
            memcpy(expected + (left - arena), want_l, sizeof want_l);
            memcpy(expected + (right - arena), want_r, sizeof want_r);
        }
        check(isaac_fast_aa2580_pairs(frame, right, 4u, 1u, 0u, &last) == 2u
              && last == 0x434c0000u && memcmp(isaac_g(arena), expected, sizeof expected) == 0,
              "audio pairs: equality with the signed loop limit stops before the trailing samples");
        {
            /* ADDSS register destination plus m32 source, MXCSR=0x1f80.
             * Each row is source L/R, destination L/R, expected L/R. */
            static const uint32_t vectors[][6] = {
                { 0x80000000u, 0x80000000u, 0x80000000u, 0u, 0u, 0u },
                { 0x3f800000u, 0x3f800001u, 0x33800000u, 0x33800000u, 0x3f800000u, 0x3f800002u },
                { 1u, 0x007fffffu, 1u, 1u, 2u, 0x00800000u },
                { 0x7f812345u, 0x7f800000u, 0xffcabcdeu, 0xff800000u, 0x7fc12345u, 0xffc00000u },
                { 0xffc12345u, 0x3f800000u, 0x7f856789u, 0xff812345u, 0xffc12345u, 0xffc12345u },
                { 0x7f7fffffu, 0xff7fffffu, 0x7f7fffffu, 0xff7fffffu, 0x7f800000u, 0xff800000u }
            };
            static const char *const names[] = {
                "audio pairs: the first positive-zero add is observable for negative-zero samples",
                "audio pairs: halfway sums round to even in float32",
                "audio pairs: subnormal sums retain gradual underflow",
                "audio pairs: source SNaN priority and opposite infinities match scalar SSE",
                "audio pairs: source QNaN priority and destination SNaN sign/payload match scalar SSE",
                "audio pairs: finite overflow produces the correctly signed infinity"
            };
            for (unsigned i = 0; i < sizeof vectors / sizeof vectors[0]; ++i) {
                const uint32_t *v = vectors[i];
                memcpy(isaac_g(arena), baseline, sizeof baseline);
                isaac_w32(frame - 8u, 2u);
                memcpy(isaac_g(table), v, 8u);
                memcpy(isaac_g(left), v + 2, 4u);
                memcpy(isaac_g(right), v + 3, 4u);
                memcpy(expected, isaac_g(arena), sizeof expected);
                memcpy(expected + (left - arena), v + 4, 4u);
                memcpy(expected + (right - arena), v + 5, 4u);
                check(isaac_fast_aa2580_pairs(frame, right, 0u, 1u, 0u, &last) == 1u
                      && last == v[5] && memcmp(isaac_g(arena), expected, sizeof expected) == 0,
                      names[i]);
            }
        }
        {
            const uint32_t source[] = { 0x3fa00000u, 0x40200000u };
            const uint32_t l = 0x41200000u, r = 0x41a00000u;
            const uint32_t want_l = 0x41340000u, want_r = 0x41b40000u;
            memcpy(isaac_g(arena), baseline, sizeof baseline);
            isaac_w32(frame - 8u, 4u);
            memcpy(isaac_g(table + 1u), source, sizeof source);
            memcpy(isaac_g(left + 1u), &l, 4u);
            memcpy(isaac_g(right + 1u), &r, 4u);
            memcpy(expected, isaac_g(arena), sizeof expected);
            memcpy(expected + (left + 1u - arena), &want_l, 4u);
            memcpy(expected + (right + 1u - arena), &want_r, 4u);
            check(isaac_fast_aa2580_pairs(frame, right + 1u, 1u, 2u, 0u, &last) == 1u
                  && last == want_r && memcmp(isaac_g(arena), expected, sizeof expected) == 0,
                  "audio pairs: unaligned samples and an even starting index follow the x86 loads and stores");
        }
        {
            static const char *const rejection[] = {
                "audio pairs: nonzero full-width XMM1 scalar rejects without writes",
                "audio pairs: frame subtraction reaching zero rejects without writes",
                "audio pairs: frame crossing the guest limit rejects without writes",
                "audio pairs: null codebook rejects without writes",
                "audio pairs: codebook crossing the guest limit rejects without writes",
                "audio pairs: null sample table rejects without writes",
                "audio pairs: wrapped sample-table addition rejects without writes",
                "audio pairs: source span crossing the guest limit rejects without writes",
                "audio pairs: right span crossing the guest limit rejects without writes",
                "audio pairs: left span crossing the guest limit rejects without writes",
                "audio pairs: negative starting index rejects without writes",
                "audio pairs: negative signed limit rejects without writes",
                "audio pairs: an already finished loop rejects without writes",
                "audio pairs: zero loop limit rejects without writes",
                "audio pairs: signed terminal-index wrap rejects without writes",
                "audio pairs: source-byte-count overflow rejects without writes",
                "audio pairs: partially overlapping channel outputs reject without writes",
                "audio pairs: left output aliasing unread source rejects without writes",
                "audio pairs: right output aliasing unread source rejects without writes",
                "audio pairs: left output aliasing the frame rejects without writes",
                "audio pairs: right output aliasing frame arguments rejects without writes",
                "audio pairs: left output aliasing the codebook pointer rejects without writes",
                "audio pairs: right output aliasing the codebook rejects without writes",
                "audio pairs: null right output rejects without writes",
                "audio pairs: null left output rejects without writes",
                "audio pairs: negative-zero XMM1 rejects without writes"
            };
            for (unsigned i = 0; i < sizeof rejection / sizeof rejection[0]; ++i) {
                uint32_t test_frame = frame, test_right = right, offset = 4u, index = 1u, zero = 0u;
                memcpy(isaac_g(arena), baseline, sizeof baseline);
                switch (i) {
                case 0: zero = 0x100u; break;
                case 1: test_frame = 0x20u; break;
                case 2: test_frame = ISAAC_GUEST_LIMIT_VA - 0x18u; break;
                case 3: isaac_w32(frame - 4u, 0u); break;
                case 4: isaac_w32(frame - 4u, ISAAC_GUEST_LIMIT_VA - 0x1cu); break;
                case 5: isaac_w32(book + 0x1cu, 0u); break;
                case 6: offset = UINT32_MAX - table + 1u; break;
                case 7: isaac_w32(book + 0x1cu, ISAAC_GUEST_LIMIT_VA - 8u); offset = 0u; break;
                case 8: test_right = ISAAC_GUEST_LIMIT_VA - 8u; break;
                case 9: isaac_w32(frame - 0x14u, ISAAC_GUEST_LIMIT_VA - 8u - right); break;
                case 10: index = 0x80000000u; break;
                case 11: isaac_w32(frame - 8u, 0x80000000u); break;
                case 12: index = 6u; break;
                case 13: isaac_w32(frame - 8u, 0u); break;
                case 14: index = INT32_MAX - 1u; isaac_w32(frame - 8u, INT32_MAX); break;
                case 15: index = 0u; isaac_w32(frame - 8u, 0x40000000u); break;
                case 16: isaac_w32(frame - 0x14u, 4u); break;
                case 17: isaac_w32(frame - 0x14u, table + 4u - right); break;
                case 18: test_right = table + 4u; isaac_w32(frame - 0x14u, left - test_right); break;
                case 19: isaac_w32(frame - 0x14u, frame - 0x20u - right); break;
                case 20: test_right = frame + 0x18u; isaac_w32(frame - 0x14u, left - test_right); break;
                case 21: isaac_w32(frame - 0x14u, book + 0x1cu - right); break;
                case 22: test_right = book; isaac_w32(frame - 0x14u, left - test_right); break;
                case 23: test_right = 0u; break;
                case 24: isaac_w32(frame - 0x14u, 0u - right); break;
                case 25: zero = 0x80000000u; break;
                }
                memcpy(snapshot, isaac_g(arena), sizeof snapshot);
                last = 0x12345678u;
                check(isaac_fast_aa2580_pairs(test_frame, test_right, offset, index, zero, &last) == 0u
                      && last == 0x12345678u && memcmp(isaac_g(arena), snapshot, sizeof snapshot) == 0,
                      rejection[i]);
            }
        }
    }

    /* Host fastpath, round 27 (recomp-architecture.md 21.42): the ISAAC
     * keystream core and its consumer, ArchivedFile::read's window
     * arithmetic and the engine Mutex predicates. The boot's
     * ISAAC_FASTPATH_VERIFY=1 compares each against its lifted body on the
     * game's own data; these pin the host code by itself. */
    {
        extern int isaac_fast_guest_range(uint32_t, uint32_t);
        extern int isaac_fast_isaac(uint32_t, uint32_t *);
        extern int isaac_fast_keystream_ok(uint32_t, uint32_t, uint32_t);
        extern void isaac_fast_keystream_xor(uint32_t, uint32_t, uint32_t);
        extern int isaac_fast_read_plan(uint32_t, uint32_t, uint32_t, uint32_t *);
        extern void isaac_fast_read_window(uint32_t, uint32_t, uint32_t);
        extern int isaac_fast_mutex_init(uint32_t), isaac_fast_mutex_free(uint32_t), isaac_fast_mutex_std(uint32_t);
        extern void isaac_fast_mutex_take(uint32_t), isaac_fast_mutex_drop(uint32_t);
        check(isaac_fast_guest_range(0x1000u, 0x10u) && !isaac_fast_guest_range(ISAAC_GUEST_LIMIT_VA - 8u, 0x10u)
              && !isaac_fast_guest_range(0xfffffff0u, 0x20u),
              "fast guest_range: inside the guest, straddling the limit, wrapping around");
        /* isaac(): Jenkins' own two-half-loop formulation (rand.c, RANDSIZL
         * 8) on a host copy of the context is the reference for the merged
         * single loop the engine compiled (mm[(i + 128) & 255] as the second
         * pointer). Same layout: r at +4, mm at +0x404, a/b/c at +0x804. */
        uint32_t ctx = ISAAC_STACK_TOP_VA - 0x40000u, ctx2 = ISAAC_STACK_TOP_VA - 0x3f000u;
        for (uint32_t i = 0; i < 256u; i++) {
            isaac_w32(ctx + 4u + 4u * i, 0u);
            isaac_w32(ctx + 0x404u + 4u * i, i * 0x9e3779b9u + 1u);
        }
        isaac_w32(ctx, 77u); isaac_w32(ctx + 0x804u, 0x12345678u);
        isaac_w32(ctx + 0x808u, 0x9abcdef0u); isaac_w32(ctx + 0x80cu, 3u);
        uint32_t ref[0x204], ax = 0u;
        memcpy(ref, isaac_g(ctx), 0x810u);
        {
            uint32_t *mm = ref + 0x101, *r = ref + 1, *m, *m2, *mend, x, y;
            uint32_t a = ref[0x201], b = ref[0x202] + (++ref[0x203]);
#define IND(mm, x) (*(uint32_t *)((uint8_t *)(mm) + ((x) & (255u << 2))))
#define RNGSTEP(mix) { x = *m; ax = a ^ (mix); a = ax + *(m2++); *(m++) = y = IND(mm, x) + a + b; *(r++) = b = IND(mm, y >> 8) + x; }
            for (m = mm, mend = m2 = mm + 128; m < mend; ) { RNGSTEP(a << 13) RNGSTEP(a >> 6) RNGSTEP(a << 2) RNGSTEP(a >> 16) }
            for (m2 = mm; m2 < mend; ) { RNGSTEP(a << 13) RNGSTEP(a >> 6) RNGSTEP(a << 2) RNGSTEP(a >> 16) }
#undef RNGSTEP
#undef IND
            ref[0x202] = b; ref[0x201] = a;
        }
        uint32_t edx = 0u;
        check(isaac_fast_isaac(ctx, &edx) == 1, "isaac(): a guest context is accepted");
        check(memcmp(ref, isaac_g(ctx), 0x810u) == 0, "isaac(): r[], mm[], a, b and c match Jenkins' two-half-loop reference");
        check(isaac_r32(ctx + 0x80cu) == 4u && isaac_r32(ctx) == 77u, "isaac(): c is incremented once; the consumer's index word is untouched");
        check(edx == ax, "isaac(): EDX is the last iteration's a after its xor step, as the lifted loop leaves it");
        check(isaac_fast_isaac(ISAAC_GUEST_LIMIT_VA - 0x100u, &edx) == 0, "isaac(): a context past the guest limit is refused untouched");
        /* the consumer: r[254], r[255], then the refill, then r[0] of the new block */
        uint32_t holder = ISAAC_STACK_TOP_VA - 0x3e000u, buf = ISAAC_STACK_TOP_VA - 0x3df00u;
        isaac_w32(holder, ctx);
        isaac_w32(ctx, 254u);
        memcpy(isaac_g(ctx2), isaac_g(ctx), 0x810u);
        uint32_t r254 = isaac_r32(ctx + 4u + 4u * 254u), r255 = isaac_r32(ctx + 4u + 4u * 255u);
        isaac_fast_isaac(ctx2, NULL);                        /* what the refill inside the XOR will produce */
        /* 40 bytes from r[254]: two words to the refill, then eight of the new block
         * (two sixteen-byte blocks where the build has SIMD, round 62) */
        for (uint32_t i = 0; i < 40u; i++) *(uint8_t *)isaac_g(buf + i) = (uint8_t)(0x40u + i);
        check(isaac_fast_keystream_ok(holder, buf, 40u), "keystream: a guest holder, context and buffer are accepted");
        isaac_fast_keystream_xor(holder, buf, 40u);
        int ks_ok = 1;
        for (uint32_t i = 0; i < 40u; i++) {
            uint32_t w = i < 4u ? r254 : i < 8u ? r255 : isaac_r32(ctx2 + 4u + 4u * ((i - 8u) / 4u));
            if (*(uint8_t *)isaac_g(buf + i) != (uint8_t)((0x40u + i) ^ (w >> (8u * (i & 3u))))) ks_ok = 0;
        }
        check(ks_ok, "keystream: each byte XORs r[idx], least significant byte first, across the refill");
        check(isaac_r32(ctx) == 8u, "keystream: taking r[255] refills at once and the index goes on from 0 (eight words of the new block taken)");
        check(memcmp(isaac_g(ctx + 4u), isaac_g(ctx2 + 4u), 0x80cu) == 0, "keystream: the refilled block is isaac() of the old one, c included");
        isaac_w32(ctx, 0x100u);
        check(!isaac_fast_keystream_ok(holder, buf, 12u), "keystream: an index past r[] is left to the lifted body");
        isaac_w32(ctx, 5u);
        isaac_fast_keystream_xor(holder, buf, 0u);
        check(isaac_r32(ctx) == 5u && isaac_fast_keystream_ok(holder, buf, 0u), "keystream: a zero-length XOR consumes nothing");
        /* Round 57: the archive stream's inflate_fast (0x00adb9c0) on a
         * hand-made table -- code 0 = 'a' (1 bit), 01 = length 3 (2 bits),
         * 11 = end of block; distances 0 = 1, 1 = 2 (1 bit each) -- and a
         * 1 KB ring window. Bits are taken least significant first. */
        {
            extern int isaac_fast_inflate_ring_ok(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
            extern int isaac_fast_inflate_ring(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
            uint32_t win = ISAAC_STACK_TOP_VA - 0x3d000u, ist = win + 0x400u, in = win + 0x500u, lc = win + 0x600u, dc = win + 0x700u, ib = win + 0x800u;
#define ENT(va, op, nb, val) do { *(uint8_t *)isaac_g(va) = (uint8_t)(op); *(uint8_t *)isaac_g((va) + 1u) = (uint8_t)(nb); isaac_w16((va) + 2u, 0u); isaac_w32((va) + 4u, (val)); } while (0)
#define INFLATE_RESET(byte0, avail) do { memset(isaac_g(win), 0, 0x400u); memset(isaac_g(ib), 0, 16u); *(uint8_t *)isaac_g(ib) = (uint8_t)(byte0); \
            isaac_w32(ist + 0x1cu, 0u); isaac_w32(ist + 0x20u, 0u); isaac_w32(ist + 0x28u, win); isaac_w32(ist + 0x2cu, win + 0x400u); \
            isaac_w32(ist + 0x30u, win); isaac_w32(ist + 0x34u, win); \
            isaac_w32(in, ib); isaac_w32(in + 4u, (avail)); isaac_w32(in + 8u, 100u); isaac_w32(in + 0x18u, 0u); } while (0)
            ENT(lc, 0, 1, 'a'); ENT(lc + 8u, 0x10, 2, 3u); ENT(lc + 16u, 0, 1, 'a'); ENT(lc + 24u, 0x60, 2, 0u);
            ENT(dc, 0x10, 1, 1u); ENT(dc + 8u, 0x10, 1, 2u);
            INFLATE_RESET(0x64u, 16u);                      /* 0, 0, 01, 0, 11: a a <3,1> eob */
            check(isaac_fast_inflate_ring_ok(2u, 1u, lc, dc, ist, in), "inflate: a guest window, tables and input are accepted");
            int r = isaac_fast_inflate_ring(2u, 1u, lc, dc, ist, in);
            check(r == 1 && memcmp(isaac_g(win), "aaaaa", 5) == 0 && isaac_r32(ist + 0x34u) == win + 5u,
                  "inflate: two literals, a length-3 distance-1 copy, end of block -> 1");
            check(isaac_r32(ist + 0x1cu) == 1u && isaac_r32(ist + 0x20u) == 0u && isaac_r32(in) == ib + 1u && isaac_r32(in + 4u) == 15u && isaac_r32(in + 8u) == 101u,
                  "inflate: the whole bytes left in the bit buffer go back to the input (bits 1, next +1, avail 15, total +1)");
            INFLATE_RESET(0x3au, 16u); *(uint8_t *)isaac_g(win + 0x3ffu) = 'z';   /* 0, 01, 1, 11: a <3,2> eob */
            r = isaac_fast_inflate_ring(2u, 1u, lc, dc, ist, in);
            check(r == 1 && memcmp(isaac_g(win), "azaz", 4) == 0 && isaac_r32(ist + 0x34u) == win + 4u && isaac_r32(ist + 0x1cu) == 2u,
                  "inflate: a distance past the window's start wraps to its end (one byte from the end, the rest from the start)");
            INFLATE_RESET(0x64u, 12u);
            r = isaac_fast_inflate_ring(2u, 1u, lc, dc, ist, in);
            check(r == 0 && isaac_r32(ist + 0x34u) == win + 1u && isaac_r32(ist + 0x1cu) == 7u && isaac_r32(ist + 0x20u) == 0x32u
                  && isaac_r32(in) == ib + 1u && isaac_r32(in + 4u) == 11u,
                  "inflate: fewer than 10 input bytes after a symbol -> 0, the position and the bit buffer kept");
            ENT(lc, 0x40, 1, 0u);
            INFLATE_RESET(0x00u, 16u);
            r = isaac_fast_inflate_ring(2u, 1u, lc, dc, ist, in);
            check(r == -3 && isaac_r32(in + 0x18u) == 0xba9ec0u && isaac_r32(in) == ib + 1u && isaac_r32(ist + 0x1cu) == 7u,
                  "inflate: an invalid literal/length code -> -3 with the engine's own message");
            ENT(lc, 0, 1, 'a');
            INFLATE_RESET(0x64u, 16u);
            check(!isaac_fast_inflate_ring_ok(16u, 1u, lc, dc, ist, in), "inflate: more than 15 index bits is left to the lifted body");
            isaac_w32(in + 4u, 9u);
            check(!isaac_fast_inflate_ring_ok(2u, 1u, lc, dc, ist, in), "inflate: fewer than 10 input bytes is left to the lifted body");
            isaac_w32(in + 4u, 16u); isaac_w32(ist + 0x30u, win + 100u);
            check(!isaac_fast_inflate_ring_ok(2u, 1u, lc, dc, ist, in), "inflate: under 258 bytes of room before the reader is left to the lifted body");
            {
                static const uint32_t lengths[] = { 3u, 15u, 16u, 17u, 257u, 258u };
                static const char *const kinds[] = {
                    "nonuniform disjoint", "exact adjacency", "distance-one repeat",
                    "short-period overlap", "source wrap split", "source wrap contiguous",
                    "distance-one wrap"
                };
                for (unsigned kind = 0; kind < sizeof kinds / sizeof kinds[0]; ++kind) {
                    for (unsigned li = 0; li < sizeof lengths / sizeof lengths[0]; ++li) {
                        uint32_t length = lengths[li], at = 384u + (li & 3u), distance;
                        uint8_t expected_window[0x420u], expected_stream[16u];
                        uint32_t expected_state[0x38u / 4u], expected_input[0x1cu / 4u];
                        char label[160];
                        switch (kind) {
                        case 0: distance = length + 37u; break;
                        case 1: distance = length; break;
                        case 2: distance = 1u; break;
                        case 3: distance = 2u; break;
                        case 4: at = 1u; distance = 3u; break;
                        case 5: at = 1u; distance = length + 9u; break;
                        default: at = 0u; distance = 1u; break;
                        }
                        memset(isaac_g(ist), 0x53, 0x38u);
                        memset(isaac_g(in), 0xa7, 0x1cu);
                        /* LSB first: length (01), distance (0), end (11).
                         * Nonzero lookahead must remain in hold after put-back. */
                        INFLATE_RESET(0xd9u, 16u);
                        *(uint8_t *)isaac_g(ib + 1u) = 0xb6u;
                        *(uint8_t *)isaac_g(ib + 2u) = 0x92u;
                        memset(isaac_g(win - 16u), 0x6d, 16u);
                        for (uint32_t i = 0; i < 0x400u; ++i)
                            *(uint8_t *)isaac_g(win + i) = (uint8_t)(i * 37u + (i >> 3u) * 11u + 0x93u);
                        isaac_w32(ist + 0x34u, win + at);
                        isaac_w32(in + 0x18u, 0xa65c39e7u);
                        ENT(lc, 0, 1, 'a'); ENT(lc + 8u, 0x10, 2, length);
                        ENT(lc + 16u, 0, 1, 'a'); ENT(lc + 24u, 0x60, 2, 0u);
                        ENT(dc, 0x10, 1, distance); ENT(dc + 8u, 0x10, 1, 2u);
                        /* The trailing guard is the unchanged first 16 bytes
                         * of ist, immediately after this fixture's window. */
                        memcpy(expected_window, isaac_g(win - 16u), sizeof expected_window);
                        memcpy(expected_state, isaac_g(ist), sizeof expected_state);
                        memcpy(expected_input, isaac_g(in), sizeof expected_input);
                        memcpy(expected_stream, isaac_g(ib), sizeof expected_stream);
                        /* Independent scalar ring model: earlier output bytes
                         * become source bytes for overlapping matches. */
                        for (uint32_t i = 0; i < length; ++i)
                            expected_window[16u + at + i] = expected_window[16u + ((at + i + 0x400u - distance) % 0x400u)];
                        expected_state[0x1cu / 4u] = 3u;
                        expected_state[0x20u / 4u] = 0x000495b6u;
                        expected_state[0x34u / 4u] = win + at + length;
                        expected_input[0] = ib + 1u;
                        expected_input[1] = 15u;
                        expected_input[2] = 101u;
                        int accepted = isaac_fast_inflate_ring_ok(2u, 1u, lc, dc, ist, in);
                        r = isaac_fast_inflate_ring(2u, 1u, lc, dc, ist, in);
                        snprintf(label, sizeof label, "inflate: %s length %u preserves bytes, guards, status, state and input", kinds[kind], length);
                        check(accepted && r == 1
                              && memcmp(isaac_g(win - 16u), expected_window, sizeof expected_window) == 0
                              && memcmp(isaac_g(ist), expected_state, sizeof expected_state) == 0
                              && memcmp(isaac_g(in), expected_input, sizeof expected_input) == 0
                              && memcmp(isaac_g(ib), expected_stream, sizeof expected_stream) == 0,
                              label);
                    }
                }
            }
#undef INFLATE_RESET
#undef ENT
        }
        /* Round 58: miniz tinfl_decompress (0x00a85710) on raw deflate streams
         * zlib made: a stored block, a fixed-Huffman block, a dynamic one over
         * a 2880-byte text, decoded whole (flag 4: the buffer does not wrap), and
         * a 512-byte-window stream decoded through a 512-byte ring the way the
         * archive stream reader calls it (out_start == out_next, one window at
         * a time, HAS_MORE_OUTPUT until DONE). */
        {
            extern int isaac_fast_tinfl_ok(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
            extern int isaac_fast_tinfl(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
            static const uint8_t tf_stored[33] = { 0x01, 0x1c, 0x00, 0xe3, 0xff, 0x53, 0x74, 0x6f, 0x72, 0x65, 0x64, 0x20, 0x62, 0x6c, 0x6f, 0x63, 0x6b, 0x2c, 0x20, 0x6b, 0x65, 0x70, 0x74, 0x20, 0x61, 0x73, 0x20, 0x69, 0x74, 0x20, 0x69, 0x73, 0x2e };
            static const uint8_t tf_fixed[6] = { 0x4b, 0x4c, 0x24, 0x0e, 0x00, 0x00 };
            static const uint8_t tf_dyn[63] = { 0xed, 0xca, 0xc1, 0x0d, 0xc0, 0x20, 0x0c, 0x03, 0xc0, 0x55, 0xbc, 0x5a, 0xa0, 0x06, 0x22, 0x55, 0x29, 0x0a, 0xe9, 0xfe, 0x1d, 0xa4, 0xbe, 0xf7, 0xd5, 0x22, 0x9a, 0xc7, 0xe5, 0x31, 0xf1, 0x0c, 0xf8, 0x31, 0xeb, 0xb0, 0x51, 0xcc, 0xe6, 0x59, 0x0b, 0xfb, 0x7e, 0x0f, 0x92, 0x9b, 0x51, 0x16, 0x9d, 0x28, 0x7d, 0x7d, 0x7d, 0x7d, 0x7d, 0x7d, 0x7d, 0x7d, 0x7d, 0xfd, 0x1f, 0xff, 0x0f };
            static const uint8_t tf_ring[60] = { 0xed, 0xcc, 0xab, 0x0d, 0x00, 0x20, 0x0c, 0x40, 0xc1, 0x55, 0x3a, 0x07, 0xdb, 0x00, 0xe5, 0x67, 0x4a, 0x42, 0x48, 0xca, 0xf8, 0xec, 0x80, 0x42, 0x3c, 0x75, 0xee, 0xd6, 0xb0, 0x26, 0x3e, 0x4c, 0xa7, 0xcb, 0x2e, 0x67, 0x07, 0x89, 0x29, 0x6b, 0xa9, 0xad, 0xbf, 0x2a, 0x8b, 0x92, 0x92, 0x92, 0x92, 0x92, 0x92, 0x92, 0x92, 0x92, 0x92, 0x92, 0xf2, 0xa7, 0xf2, 0x02 };
            static const char tf_text[] = "the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance the binding of isaac afterbirth plus repentance ";
            static const char tf_ring_text[] = "ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ring window text: abcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh ";
            uint32_t tr = ISAAC_STACK_TOP_VA - 0x30000u, tin = tr + 0x3000u, tout = tr + 0x4000u, tsz = tr + 0x6000u;
            int st;
            /* the stored block */
            memset(isaac_g(tr), 0xee, 0x2af0u); isaac_w32(tr, 0u);
            memcpy(isaac_g(tin), tf_stored, sizeof(tf_stored)); isaac_w32(tsz, sizeof(tf_stored)); isaac_w32(tsz + 4u, 0x1000u);
            check(isaac_fast_tinfl_ok(tr, tin, tsz, tout, tout, tsz + 4u, 4u), "tinfl: a guest decompressor, input and output are accepted");
            st = isaac_fast_tinfl(tr, tin, tsz, tout, tout, tsz + 4u, 4u);
            check(st == 0 && isaac_r32(tsz + 4u) == 28u && memcmp(isaac_g(tout), "Stored block, kept as it is.", 28) == 0 && isaac_r32(tsz) == sizeof(tf_stored),
                  "tinfl: a stored block copies through (DONE, the input consumed whole)");
            /* the fixed block */
            isaac_w32(tr, 0u);
            memcpy(isaac_g(tin), tf_fixed, sizeof(tf_fixed)); isaac_w32(tsz, sizeof(tf_fixed)); isaac_w32(tsz + 4u, 0x1000u);
            st = isaac_fast_tinfl(tr, tin, tsz, tout, tout, tsz + 4u, 4u);
            check(st == 0 && isaac_r32(tsz + 4u) == 40u && memcmp(isaac_g(tout), "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", 40) == 0,
                  "tinfl: a fixed-Huffman block with a run decodes (DONE)");
            /* the dynamic block, whole */
            isaac_w32(tr, 0u);
            memcpy(isaac_g(tin), tf_dyn, sizeof(tf_dyn)); isaac_w32(tsz, sizeof(tf_dyn)); isaac_w32(tsz + 4u, 0x1000u);
            st = isaac_fast_tinfl(tr, tin, tsz, tout, tout, tsz + 4u, 4u);
            check(st == 0 && isaac_r32(tsz + 4u) == sizeof(tf_text) - 1u && memcmp(isaac_g(tout), tf_text, sizeof(tf_text) - 1u) == 0 && isaac_r32(tsz) == sizeof(tf_dyn),
                  "tinfl: a dynamic-Huffman block over a 2880-byte text decodes byte for byte (DONE)");
            check(isaac_r32(tr) == 34u && isaac_r32(tr + 0x14u) == 5u, "tinfl: the decompressor rests in state 34 with the final block's header");
            /* the same, one byte of input at a time: NEEDS_MORE_INPUT until the last */
            isaac_w32(tr, 0u);
            {
                uint32_t off = 0u, produced = 0u; int ok = 1;
                memset(isaac_g(tout), 0, 0x1000u);
                while (off < sizeof(tf_dyn)) {
                    isaac_w32(tsz, 1u); isaac_w32(tsz + 4u, 0x1000u - produced);
                    st = isaac_fast_tinfl(tr, tin + off, tsz, tout, tout + produced, tsz + 4u, 4u | 2u);
                    off += isaac_r32(tsz); produced += isaac_r32(tsz + 4u);
                    if (st < 0 || st == 2) { ok = 0; break; }
                    if (off < sizeof(tf_dyn) && st != 1) { ok = 0; break; }
                }
                check(ok && st == 0 && produced == sizeof(tf_text) - 1u && memcmp(isaac_g(tout), tf_text, sizeof(tf_text) - 1u) == 0,
                      "tinfl: the same stream a byte at a time resumes at every state and ends DONE");
            }
            /* the 512-byte ring, the archive reader's way */
            isaac_w32(tr, 0u);
            {
                uint32_t off = 0u, produced = 0u, in_left = sizeof(tf_ring); int ok = 1, rounds = 0;
                uint8_t *assembled = (uint8_t *)malloc(sizeof(tf_ring_text));
                memcpy(isaac_g(tin), tf_ring, sizeof(tf_ring));
                memset(isaac_g(tout), 0, 0x200u);
                for (;;) {
                    isaac_w32(tsz, in_left); isaac_w32(tsz + 4u, 0x200u);
                    st = isaac_fast_tinfl(tr, tin + off, tsz, tout, tout, tsz + 4u, 0u);
                    off += isaac_r32(tsz); in_left -= isaac_r32(tsz);
                    if (assembled && produced + isaac_r32(tsz + 4u) <= sizeof(tf_ring_text) - 1u) memcpy(assembled + produced, isaac_g(tout), isaac_r32(tsz + 4u));
                    else ok = 0;
                    produced += isaac_r32(tsz + 4u); rounds++;
                    if (st == 0) break;
                    if (st != 2 || rounds > 64) { ok = 0; break; }
                }
                check(ok && st == 0 && produced == sizeof(tf_ring_text) - 1u && assembled && memcmp(assembled, tf_ring_text, sizeof(tf_ring_text) - 1u) == 0,
                      "tinfl: a 512-byte-window stream through a 512-byte ring (out_start == out_next) reassembles byte for byte over HAS_MORE_OUTPUT rounds");
                free(assembled);
            }
            /* the gate */
            isaac_w32(tsz + 4u, 0x300u);
            check(!isaac_fast_tinfl_ok(tr, tin, tsz, tout, tout, tsz + 4u, 0u), "tinfl: a ring that is not a power of two is left to the lifted body");
            check(!isaac_fast_tinfl_ok(tr, tin, tsz, tout + 4u, tout, tsz + 4u, 4u), "tinfl: out_next before out_start is left to the lifted body");
            isaac_w32(tsz + 4u, 0x200u);
            check(isaac_fast_tinfl_ok(tr, tin, tsz, tout, tout, tsz + 4u, 0u), "tinfl: a power-of-two ring is accepted");
        }
        /* ArchivedFile::read: window at +0x81c, pos +0xc1c, fill +0xc20, eof +0xc28, stream position +0x18 */
        uint32_t af = ISAAC_STACK_TOP_VA - 0x3d000u, dst = ISAAC_STACK_TOP_VA - 0x3c000u, take = 0xdeadu;
        memset(isaac_g(af), 0, 0xc2cu);
        for (uint32_t i = 0; i < 0x400u; i++) *(uint8_t *)isaac_g(af + 0x81cu + i) = (uint8_t)(i * 3u);
        isaac_w32(af + 0x18u, 0x1000u); isaac_w32(af + 0xc1cu, 0x100u); isaac_w32(af + 0xc20u, 0x400u);
        check(isaac_fast_read_plan(af, dst, 0x10u, &take) && take == 0x10u, "read: a request inside the window is taken whole");
        isaac_fast_read_window(af, dst, take);
        check(memcmp(isaac_g(dst), isaac_g(af + 0x81cu + 0x100u), 0x10u) == 0 && isaac_r32(af + 0xc1cu) == 0x110u && isaac_r32(af + 0x18u) == 0x1010u,
              "read: the window bytes at pos are copied; pos and the stream position advance by the byte count");
        check(!isaac_fast_read_plan(af, dst, 0x2f1u, &take), "read: one byte past the fill with no eof is a refill, left to the lifted body");
        check(isaac_fast_read_plan(af, dst, 0x2f0u, &take) && take == 0x2f0u, "read: a request that exactly drains the window needs no refill");
        *(uint8_t *)isaac_g(af + 0xc28u) = 1u;
        check(isaac_fast_read_plan(af, dst, 0x400u, &take) && take == 0x2f0u, "read: at eof a larger request is cut to what the window holds");
        isaac_w32(af + 0xc1cu, 0x500u);                      /* pos past fill: nothing available */
        check(isaac_fast_read_plan(af, dst, 4u, &take) && take == 0u, "read: pos past fill at eof serves zero bytes");
        *(uint8_t *)isaac_g(af + 0xc28u) = 0u;
        check(!isaac_fast_read_plan(af, dst, 4u, &take), "read: pos past fill without eof is a refill");
        check(isaac_fast_read_plan(af, dst, 0u, &take) && take == 0u, "read: a zero-byte request is served without a refill");
        /* the engine Mutex: {vtable, flags, cs*}, the locked byte past the 24-byte section */
        uint32_t mtx = ISAAC_STACK_TOP_VA - 0x3bf00u, vt = ISAAC_STACK_TOP_VA - 0x3be00u, cs = ISAAC_STACK_TOP_VA - 0x3bd00u;
        memset(isaac_g(cs), 0, 0x1cu);
        isaac_w32(mtx, vt); *(uint8_t *)isaac_g(mtx + 4u) = 1u; isaac_w32(mtx + 8u, cs);
        isaac_w32(vt + 0xcu, 0x00a157f0u); isaac_w32(vt + 0x10u, 0x00a159a0u);
        check(isaac_fast_mutex_init(mtx) && isaac_fast_mutex_free(mtx) && isaac_fast_mutex_std(mtx),
              "mutex: initialised, free, and the engine's own Lock/Unlock in its vtable");
        isaac_fast_mutex_take(mtx);
        check(isaac_r8(cs + 0x18u) == 1u && !isaac_fast_mutex_free(mtx) && !isaac_fast_mutex_std(mtx) && isaac_fast_mutex_init(mtx),
              "mutex: take sets the locked byte past the CRITICAL_SECTION; a held mutex is not free");
        isaac_fast_mutex_drop(mtx);
        check(isaac_r8(cs + 0x18u) == 0u && isaac_fast_mutex_free(mtx), "mutex: drop clears the byte");
        isaac_w32(vt + 0x10u, 0x00a15730u);
        check(isaac_fast_mutex_free(mtx) && !isaac_fast_mutex_std(mtx), "mutex: another Unlock in the vtable is not the standard pair");
        isaac_w32(vt + 0x10u, 0x00a159a0u);
        *(uint8_t *)isaac_g(mtx + 4u) = 0u;
        check(!isaac_fast_mutex_init(mtx) && !isaac_fast_mutex_free(mtx) && !isaac_fast_mutex_std(mtx),
              "mutex: flag bit 0 clear (not initialised) is left to the lifted body");
        *(uint8_t *)isaac_g(mtx + 4u) = 1u; isaac_w32(mtx + 8u, 0u);
        check(!isaac_fast_mutex_init(mtx), "mutex: a NULL section pointer is refused");
    }

    /* Input (round 14a): scripted events become Win32 messages for GLFW's
     * pump, with the lParam layout its WndProc decodes. */
    {
        extern void isaac_input_key(uint32_t vk, uint32_t scancode, int extended, int down);
        extern void isaac_input_mouse_move(int32_t x, int32_t y);
        extern void isaac_input_mouse_button(int button, int down);
        extern uint32_t isaac_input_queued(void);
        uint32_t msgbuf = ISAAC_STACK_TOP_VA - 0x3800;
        #define PEEK() do { memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000; \
            isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, msgbuf); \
            isaac_w32(cpu.ESP + 8, 0); isaac_w32(cpu.ESP + 12, 0); isaac_w32(cpu.ESP + 16, 0); \
            isaac_w32(cpu.ESP + 20, 1); imp_user32__PeekMessageW(&cpu); } while (0)
        PEEK();
        check(cpu.EAX == 0, "an empty queue peeks as no message");
        isaac_input_key(0x0D, 0x1C, 0, 1);           /* Enter down */
        isaac_input_key(0x28, 0x50, 1, 1);           /* Down arrow (extended) down */
        isaac_input_key(0x0D, 0x1C, 0, 0);           /* Enter up */
        check(isaac_input_queued() == 3, "three events queue three messages");
        PEEK();
        check(cpu.EAX == 1 && isaac_r32(msgbuf + 4) == 0x100 && isaac_r32(msgbuf + 8) == 0x0D &&
              isaac_r32(msgbuf + 12) == ((0x1Cu << 16) | 1u),
              "first message: WM_KEYDOWN Enter, lParam = scancode 0x1C << 16 | repeat 1");
        PEEK();
        check(cpu.EAX == 1 && isaac_r32(msgbuf + 4) == 0x100 && isaac_r32(msgbuf + 8) == 0x28 &&
              isaac_r32(msgbuf + 12) == ((0x50u << 16) | (1u << 24) | 1u),
              "second message: WM_KEYDOWN Down with the extended bit (24) set");
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, 0x28);
        imp_user32__GetKeyState(&cpu);
        check((cpu.EAX & 0x8000u) != 0, "GetKeyState reports Down as held while its key-up is not yet queued");
        PEEK();
        check(cpu.EAX == 1 && isaac_r32(msgbuf + 4) == 0x101 &&
              (isaac_r32(msgbuf + 12) & ((1u << 30) | (1u << 31))) == ((1u << 30) | (1u << 31)),
              "third message: WM_KEYUP Enter with the previous-state and transition bits");
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, 0x0D);
        imp_user32__GetKeyState(&cpu);
        check((cpu.EAX & 0x8000u) == 0, "GetKeyState reports Enter released after its key-up");
        PEEK();
        check(cpu.EAX == 0, "the queue is empty again (messages are delivered once, in order)");
        isaac_input_mouse_move(480, 270);
        isaac_input_mouse_button(0, 1);
        PEEK();
        check(cpu.EAX == 1 && isaac_r32(msgbuf + 4) == 0x200 && isaac_r32(msgbuf + 12) == ((270u << 16) | 480u),
              "mouse move: WM_MOUSEMOVE with y << 16 | x");
        PEEK();
        check(cpu.EAX == 1 && isaac_r32(msgbuf + 4) == 0x201 && isaac_r32(msgbuf + 8) == 1u,
              "left button: WM_LBUTTONDOWN with MK_LBUTTON");
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, msgbuf);
        imp_user32__GetCursorPos(&cpu);
        check(isaac_r32(msgbuf) == 480 && isaac_r32(msgbuf + 4) == 270, "GetCursorPos follows the last mouse move");
        isaac_input_mouse_button(0, 0);
        PEEK();
        #undef PEEK
        /* the queue targets GLFW's main window, never the helper or the
         * DirectInput "Message" window that is created last */
        {
            uint32_t wcx = msgbuf + 0x100, cname = msgbuf + 0x200;
            uint32_t hwnds[3] = {0, 0, 0};
            const char *classes[3] = {"GLFW3 Helper", "GLFW30", "Message"};
            for (int k = 0; k < 3; ++k) {
                for (unsigned i = 0; ; ++i) { isaac_w16(cname + 2 * i, (uint16_t)classes[k][i]); if (!classes[k][i]) break; }
                for (unsigned i = 0; i < 0x30; i += 4) isaac_w32(wcx + i, 0);
                isaac_w32(wcx + 0, 0x30);                 /* cbSize */
                isaac_w32(wcx + 8, 0x00500000u + k);      /* lpfnWndProc (fake) */
                isaac_w32(wcx + 0x28, cname);             /* lpszClassName */
                memset(&cpu, 0, sizeof cpu);
                cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, wcx);
                imp_user32__RegisterClassExW(&cpu);
                uint32_t atom = cpu.EAX;
                memset(&cpu, 0, sizeof cpu);
                cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                isaac_w32(cpu.ESP, 0xDEADBEEF);
                isaac_w32(cpu.ESP + 4, 0);                /* exstyle */
                isaac_w32(cpu.ESP + 8, atom);             /* class atom */
                isaac_w32(cpu.ESP + 12, cname);           /* title (reuse) */
                isaac_w32(cpu.ESP + 16, 0);               /* style */
                isaac_w32(cpu.ESP + 20, 0); isaac_w32(cpu.ESP + 24, 0);
                /* the Message window is the biggest (the real one is created with
                 * CW_USEDEFAULT and lands on the 1280x720 display size) */
                isaac_w32(cpu.ESP + 28, k == 1 ? 960 : k == 2 ? 1280 : 1); isaac_w32(cpu.ESP + 32, k == 1 ? 540 : k == 2 ? 720 : 1);
                imp_user32__CreateWindowExW(&cpu);
                hwnds[k] = cpu.EAX;
            }
            check(hwnds[0] && hwnds[1] && hwnds[2] && hwnds[2] > hwnds[1], "three windows created, the Message window last");
            isaac_input_key(0x1B, 0x01, 0, 1);
            memset(&cpu, 0, sizeof cpu);
            cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
            isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, msgbuf);
            isaac_w32(cpu.ESP + 8, 0); isaac_w32(cpu.ESP + 12, 0); isaac_w32(cpu.ESP + 16, 0); isaac_w32(cpu.ESP + 20, 1);
            imp_user32__PeekMessageW(&cpu);
            /* the first pump also queues the focus messages ahead of the key */
            uint32_t first_hwnd = isaac_r32(msgbuf), first_msg = isaac_r32(msgbuf + 4);
            check(cpu.EAX == 1 && first_hwnd == hwnds[1] && (first_msg == 0x1C || first_msg == 0x100),
                  "messages are addressed to the GLFW30 window, not the last-created Message window");
            for (int n = 0; n < 8 && cpu.EAX; ++n) {
                memset(&cpu, 0, sizeof cpu);
                cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, msgbuf);
                isaac_w32(cpu.ESP + 8, 0); isaac_w32(cpu.ESP + 12, 0); isaac_w32(cpu.ESP + 16, 0); isaac_w32(cpu.ESP + 20, 1);
                imp_user32__PeekMessageW(&cpu);
            }
            isaac_input_key(0x1B, 0x01, 0, 0);
            memset(&cpu, 0, sizeof cpu);
            cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
            isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, msgbuf);
            isaac_w32(cpu.ESP + 8, 0); isaac_w32(cpu.ESP + 12, 0); isaac_w32(cpu.ESP + 16, 0); isaac_w32(cpu.ESP + 20, 1);
            imp_user32__PeekMessageW(&cpu);
        }
        /* window properties: GLFW's WndProc finds its window via GetPropW */
        uint32_t wname = msgbuf + 0x40;
        const char *nm = "GLFW";
        for (unsigned i = 0; ; ++i) { isaac_w16(wname + 2 * i, (uint16_t)nm[i]); if (!nm[i]) break; }
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, 0x20007); isaac_w32(cpu.ESP + 8, wname);
        isaac_w32(cpu.ESP + 12, 0x0BADF00D);
        imp_user32__SetPropW(&cpu);
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, 0x20007); isaac_w32(cpu.ESP + 8, wname);
        imp_user32__GetPropW(&cpu);
        check(cpu.EAX == 0x0BADF00D, "GetPropW returns what SetPropW stored for that window and name");
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, 0x20008); isaac_w32(cpu.ESP + 8, wname);
        imp_user32__GetPropW(&cpu);
        check(cpu.EAX == 0, "a different window has no such property");
    }

    /* Round 32: TranslateMessage synthesises the WM_CHAR Windows would post
     * for the WM_KEYDOWN of a printable key -- ahead of everything queued,
     * to the key-down's window, wParam the character, lParam the key-down's
     * -- under the synchronous modifier state (the key messages removed so
     * far), on the US layout; a non-printable key adds nothing. */
    {
        extern void isaac_input_key(uint32_t vk, uint32_t scancode, int extended, int down);
        extern void isaac_input_mouse_move(int32_t x, int32_t y);
        extern uint32_t isaac_input_queued(void);
        extern uint32_t isaac_input_chars_posted(void);
        uint32_t msgbuf = ISAAC_STACK_TOP_VA - 0x3800;
        #define NOCH 0xFFFFu
        #define PEEK() do { memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000; \
            isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, msgbuf); \
            isaac_w32(cpu.ESP + 8, 0); isaac_w32(cpu.ESP + 12, 0); isaac_w32(cpu.ESP + 16, 0); \
            isaac_w32(cpu.ESP + 20, 1); imp_user32__PeekMessageW(&cpu); } while (0)
        #define XLATE() do { memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000; \
            isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, msgbuf); imp_user32__TranslateMessage(&cpu); } while (0)
        #define KEYSTATE(v) do { memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000; \
            isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, (v)); imp_user32__GetKeyState(&cpu); } while (0)
        #define MSG_ID() isaac_r32(msgbuf + 4)
        #define MSG_W()  isaac_r32(msgbuf + 8)
        #define MSG_L()  isaac_r32(msgbuf + 12)
        for (int n = 0; n < 16; ++n) { PEEK(); if (!cpu.EAX) break; }      /* whatever the block above left */
        uint32_t chars0 = isaac_input_chars_posted();
        /* 'a': the WM_KEYDOWN, then the WM_CHAR ahead of the already queued key-up */
        isaac_input_key(0x41, 0x1E, 0, 1);
        isaac_input_key(0x41, 0x1E, 0, 0);
        PEEK();
        uint32_t kd_hwnd = isaac_r32(msgbuf), kd_lp = MSG_L();
        check(cpu.EAX == 1 && MSG_ID() == 0x100 && MSG_W() == 0x41 && kd_lp == ((0x1Eu << 16) | 1u),
              "WM_KEYDOWN A comes out first, lParam = scancode 0x1E << 16 | repeat 1");
        XLATE();
        check(cpu.EAX == 1 && isaac_input_queued() == 2 && isaac_input_chars_posted() == chars0 + 1,
              "TranslateMessage(WM_KEYDOWN A) returns nonzero and posts one message");
        PEEK();
        check(cpu.EAX == 1 && MSG_ID() == 0x102 && MSG_W() == 'a' && MSG_L() == kd_lp && isaac_r32(msgbuf) == kd_hwnd,
              "the next message is WM_CHAR 'a' with the key-down's lParam, to the key-down's window, ahead of the queued key-up");
        XLATE();
        check(cpu.EAX == 0 && isaac_input_queued() == 1, "TranslateMessage(WM_CHAR) returns 0 and posts nothing");
        PEEK();
        check(cpu.EAX == 1 && MSG_ID() == 0x101 && MSG_W() == 0x41, "then the WM_KEYUP");
        XLATE();
        check(cpu.EAX == 1 && isaac_input_queued() == 0, "TranslateMessage(WM_KEYUP) returns nonzero (a key message) and posts nothing");
        PEEK();
        check(cpu.EAX == 0, "the queue is empty after a");
        /* Shift+a queued as one batch: the physical Shift is already up when
         * the A key-down is translated; the synchronous state (Shift's
         * key-down removed, its key-up not yet) says Shift, so 'A' */
        isaac_input_key(0x10, 0x2A, 0, 1);
        isaac_input_key(0x41, 0x1E, 0, 1);
        isaac_input_key(0x41, 0x1E, 0, 0);
        isaac_input_key(0x10, 0x2A, 0, 0);
        KEYSTATE(0x10);
        check((cpu.EAX & 0x8000u) == 0, "GetKeyState(VK_SHIFT) is up while Shift's key-down is still queued (synchronous state)");
        PEEK(); XLATE();
        check(cpu.EAX == 1 && MSG_ID() == 0x100 && MSG_W() == 0x10 && isaac_input_queued() == 3, "Shift's key-down translates to nothing");
        KEYSTATE(0x10);
        check((cpu.EAX & 0x8000u) != 0, "GetKeyState(VK_SHIFT) is down once its key-down is removed");
        KEYSTATE(0xA0);
        check((cpu.EAX & 0x8000u) != 0, "GetKeyState(VK_LSHIFT) follows the VK_SHIFT message with the left scancode 0x2A");
        KEYSTATE(0xA1);
        check((cpu.EAX & 0x8000u) == 0, "GetKeyState(VK_RSHIFT) does not");
        PEEK(); XLATE(); PEEK();
        check(cpu.EAX == 1 && MSG_ID() == 0x102 && MSG_W() == 'A', "Shift + a posts WM_CHAR 'A'");
        PEEK(); XLATE(); PEEK(); XLATE(); PEEK();
        check(cpu.EAX == 0, "the batch drained: the key-up, Shift's key-up, then nothing");
        KEYSTATE(0xA0);
        check((cpu.EAX & 0x8000u) == 0, "VK_LSHIFT released by the VK_SHIFT key-up");
        /* CapsLock: a toggle, flipped by a fresh key-down, not by a repeat */
        isaac_input_key(0x14, 0x3A, 0, 1); isaac_input_key(0x14, 0x3A, 0, 0);
        PEEK(); XLATE(); PEEK(); XLATE(); PEEK();
        KEYSTATE(0x14);
        check((cpu.EAX & 1u) == 1u && isaac_input_chars_posted() == chars0 + 2, "CapsLock's key-down sets GetKeyState bit 0 and posts no character");
        isaac_input_key(0x42, 0x30, 0, 1); isaac_input_key(0x42, 0x30, 0, 0);
        PEEK(); XLATE(); PEEK();
        check(cpu.EAX == 1 && MSG_ID() == 0x102 && MSG_W() == 'B', "CapsLock: b posts 'B'");
        PEEK(); XLATE(); PEEK();
        isaac_input_key(0x10, 0x2A, 0, 1); isaac_input_key(0x42, 0x30, 0, 1); isaac_input_key(0x42, 0x30, 0, 0); isaac_input_key(0x10, 0x2A, 0, 0);
        PEEK(); XLATE(); PEEK(); XLATE(); PEEK();
        check(cpu.EAX == 1 && MSG_ID() == 0x102 && MSG_W() == 'b', "CapsLock + Shift: b posts 'b' (the case swaps back)");
        PEEK(); XLATE(); PEEK(); XLATE(); PEEK();
        isaac_input_key(0x32, 0x03, 0, 1); isaac_input_key(0x32, 0x03, 0, 0);
        PEEK(); XLATE(); PEEK();
        check(cpu.EAX == 1 && MSG_ID() == 0x102 && MSG_W() == '2', "CapsLock leaves '2' alone");
        PEEK(); XLATE(); PEEK();
        isaac_input_key(0x14, 0x3A, 0, 1); isaac_input_key(0x14, 0x3A, 0, 1); isaac_input_key(0x14, 0x3A, 0, 0);
        PEEK(); XLATE(); PEEK(); XLATE(); PEEK(); XLATE(); PEEK();
        KEYSTATE(0x14);
        check((cpu.EAX & 1u) == 0u, "the next fresh CapsLock key-down toggles it off; the repeat (bit 30) did not toggle it back");
        /* the rest of the map, one key at a time: modifiers down, the key
         * down and up, modifiers up; a WM_CHAR must follow its key-down at once */
        struct { uint32_t vk, sc, ext, shift, ctrl, want; const char *what; } cases[] = {
            { 0xC0, 0x29, 0, 0, 0, '`',  "grave posts '`'" },
            { 0xC0, 0x29, 0, 1, 0, '~',  "Shift+grave posts '~'" },
            { 0x0D, 0x1C, 0, 0, 0, '\r', "Enter posts CR" },
            { 0x08, 0x0E, 0, 0, 0, '\b', "Backspace posts BS" },
            { 0x09, 0x0F, 0, 0, 0, '\t', "Tab posts TAB" },
            { 0x1B, 0x01, 0, 0, 0, 0x1B, "Escape posts 0x1b" },
            { 0x20, 0x39, 0, 0, 0, ' ',  "space posts ' '" },
            { 0x39, 0x0A, 0, 0, 0, '9',  "9 posts '9'" },
            { 0x32, 0x03, 0, 1, 0, '@',  "Shift+2 posts '@'" },
            { 0x30, 0x0B, 0, 1, 0, ')',  "Shift+0 posts ')'" },
            { 0xBE, 0x34, 0, 0, 0, '.',  "period posts '.'" },
            { 0xBE, 0x34, 0, 1, 0, '>',  "Shift+period posts '>'" },
            { 0xBD, 0x0C, 0, 0, 0, '-',  "minus posts '-'" },
            { 0xBD, 0x0C, 0, 1, 0, '_',  "Shift+minus posts '_'" },
            { 0xBB, 0x0D, 0, 1, 0, '+',  "Shift+equals posts '+'" },
            { 0xDB, 0x1A, 0, 1, 0, '{',  "Shift+lbracket posts '{'" },
            { 0xDD, 0x1B, 0, 0, 0, ']',  "rbracket posts ']'" },
            { 0xDE, 0x28, 0, 0, 0, '\'', "quote posts the apostrophe" },
            { 0xDE, 0x28, 0, 1, 0, '"',  "Shift+quote posts the double quote" },
            { 0xBA, 0x27, 0, 1, 0, ':',  "Shift+semicolon posts ':'" },
            { 0xBC, 0x33, 0, 0, 0, ',',  "comma posts ','" },
            { 0xBF, 0x35, 0, 1, 0, '?',  "Shift+slash posts '?'" },
            { 0xDC, 0x2B, 0, 0, 0, '\\', "backslash posts the backslash" },
            { 0xDC, 0x2B, 0, 1, 0, '|',  "Shift+backslash posts '|'" },
            { 0x43, 0x2E, 0, 0, 1, 0x03, "Ctrl+c posts 0x03" },
            { 0x5A, 0x2C, 0, 1, 1, 0x1A, "Ctrl+Shift+z posts 0x1a too" },
            { 0x0D, 0x1C, 0, 0, 1, '\n', "Ctrl+Enter posts LF" },
            { 0xDB, 0x1A, 0, 0, 1, 0x1B, "Ctrl+lbracket posts 0x1b" },
            { 0x32, 0x03, 0, 1, 1, NOCH, "Ctrl+Shift+2 posts nothing (no Shift+Ctrl column)" },
            { 0x70, 0x3B, 0, 0, 0, NOCH, "F1 posts nothing" },
            { 0x26, 0x48, 1, 0, 0, NOCH, "Up posts nothing" },
            { 0x25, 0x4B, 1, 1, 0, NOCH, "Shift+Left posts nothing" },
            { 0x10, 0x2A, 0, 0, 0, NOCH, "Shift itself posts nothing" },
            { 0x2E, 0x53, 1, 0, 0, NOCH, "Delete posts nothing" },
        };
        for (size_t ci = 0; ci < sizeof cases / sizeof cases[0]; ++ci) {
            uint32_t got = NOCH, nchars = 0, prev_msg = 0, prev_w = 0, ordered = 1;
            if (cases[ci].shift) isaac_input_key(0x10, 0x2A, 0, 1);
            if (cases[ci].ctrl) isaac_input_key(0x11, 0x1D, 0, 1);
            isaac_input_key(cases[ci].vk, cases[ci].sc, (int)cases[ci].ext, 1);
            isaac_input_key(cases[ci].vk, cases[ci].sc, (int)cases[ci].ext, 0);
            if (cases[ci].ctrl) isaac_input_key(0x11, 0x1D, 0, 0);
            if (cases[ci].shift) isaac_input_key(0x10, 0x2A, 0, 0);
            for (int n = 0; n < 16; ++n) {
                PEEK();
                if (!cpu.EAX) break;
                if (MSG_ID() == 0x102u) {
                    ++nchars; got = MSG_W();
                    if (!(prev_msg == 0x100u && prev_w == cases[ci].vk)) ordered = 0;
                }
                prev_msg = MSG_ID(); prev_w = MSG_W();
                XLATE();
            }
            check(cases[ci].want == NOCH ? nchars == 0 : (nchars == 1 && got == cases[ci].want && ordered), cases[ci].what);
        }
        isaac_input_mouse_move(10, 10);
        PEEK(); XLATE();
        check(cpu.EAX == 0 && isaac_input_queued() == 0, "TranslateMessage(WM_MOUSEMOVE) returns 0 and posts nothing");
        #undef MSG_L
        #undef MSG_W
        #undef MSG_ID
        #undef KEYSTATE
        #undef XLATE
        #undef PEEK
        #undef NOCH
    }

    /* x87 register-convention CRT helpers (round 14e): first argument in
     * ST(1), second in ST(0), result in ST(0) with the stack popped once. */
    {
        memset(&cpu, 0, sizeof cpu);
        double x = 7.5, y = 2.0, deeper = 42.0;
        memcpy(cpu.ST1, &x, 8); memcpy(cpu.ST0, &y, 8); memcpy(cpu.ST2, &deeper, 8);
        imp_api_ms_win_crt_math___CIfmod(&cpu);
        double r0, r1;
        memcpy(&r0, cpu.ST0, 8); memcpy(&r1, cpu.ST1, 8);
        check(r0 == 1.5, "_CIfmod: fmod(ST1, ST0) = fmod(7.5, 2) = 1.5 in ST0");
        check(r1 == 42.0, "_CIfmod pops the x87 stack once (old ST2 becomes ST1)");
        memset(&cpu, 0, sizeof cpu);
        double yy = 1.0, xx = -1.0;
        memcpy(cpu.ST1, &yy, 8); memcpy(cpu.ST0, &xx, 8);
        imp_api_ms_win_crt_math___CIatan2(&cpu);
        memcpy(&r0, cpu.ST0, 8);
        check(r0 > 2.356 && r0 < 2.357, "_CIatan2: atan2(ST1, ST0) = atan2(1, -1) = 3pi/4");
    }

    /* Gap shims (round 14f): imports the table promised with only a weak
     * trap body, found by the link-level audit (audit_shims.py). */
    {
        uint32_t sb = ISAAC_STACK_TOP_VA - 0x3c00;
        /* strerror returns a guest-readable string */
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, 2);
        imp_api_ms_win_crt_runtime__strerror(&cpu);
        check(cpu.EAX && isaac_is_guest_va(cpu.EAX) && *(const char *)isaac_g(cpu.EAX) != 0,
              "strerror(2) hands back a non-empty guest string");
        /* __stdio_common_vsnprintf_s formats with the count limit */
        uint32_t fmt = sb, ap = sb + 0x40, out = sb + 0x80;
        const char *f = "%d-%s";
        for (unsigned i = 0; ; ++i) { *(uint8_t *)isaac_g(fmt + i) = (uint8_t)f[i]; if (!f[i]) break; }
        const char *arg = "abc";
        for (unsigned i = 0; ; ++i) { *(uint8_t *)isaac_g(sb + 0x60 + i) = (uint8_t)arg[i]; if (!arg[i]) break; }
        isaac_w32(ap, 42); isaac_w32(ap + 4, sb + 0x60);
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, 0); isaac_w32(cpu.ESP + 8, 0);     /* options (int64) */
        isaac_w32(cpu.ESP + 12, out); isaac_w32(cpu.ESP + 16, 64); /* buf, n */
        isaac_w32(cpu.ESP + 20, 0xFFFFFFFFu);                      /* count = _TRUNCATE */
        isaac_w32(cpu.ESP + 24, fmt); isaac_w32(cpu.ESP + 28, 0); isaac_w32(cpu.ESP + 32, ap);
        imp_api_ms_win_crt_stdio____stdio_common_vsnprintf_s(&cpu);
        check(cpu.EAX == 6 && memcmp(isaac_g(out), "42-abc", 7) == 0, "__stdio_common_vsnprintf_s formats into the guest buffer");
        /* GetStartupInfoW fills cb and zeroes the rest */
        isaac_w32(sb + 0x100, 0x11111111u); isaac_w32(sb + 0x100 + 64, 0x22222222u);
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, sb + 0x100);
        imp_kernel32__GetStartupInfoW(&cpu);
        check(isaac_r32(sb + 0x100) == 68 && isaac_r32(sb + 0x100 + 64) == 0, "GetStartupInfoW writes cb=68 and zeroes the struct");
        /* _access on a seeded file and a missing one */
        static const uint8_t one[1] = {7};
        check(isaac_fs_seed("data/access_probe.txt", one, 1) == 1, "seed a file for _access");
        { extern uint32_t isaac_fs_slot_cap(void);
          check(isaac_fs_slot_cap() == 1024u,
                "r35 dynamic g_fs: starts at 1024 slots instead of 65536 static .bss"); }
        const char *ap1 = "data/access_probe.txt", *ap2 = "data/no_such_file.txt";
        for (unsigned i = 0; ; ++i) { *(uint8_t *)isaac_g(sb + 0x200 + i) = (uint8_t)ap1[i]; if (!ap1[i]) break; }
        for (unsigned i = 0; ; ++i) { *(uint8_t *)isaac_g(sb + 0x240 + i) = (uint8_t)ap2[i]; if (!ap2[i]) break; }
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, sb + 0x200); isaac_w32(cpu.ESP + 8, 0);
        imp_api_ms_win_crt_filesystem___access(&cpu);
        int present = (cpu.EAX == 0);
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, sb + 0x240); isaac_w32(cpu.ESP + 8, 0);
        imp_api_ms_win_crt_filesystem___access(&cpu);
        check(present && cpu.EAX == 0xFFFFFFFFu, "_access: 0 for a RAM-FS file, -1 for a missing one");
        /* __std_exception_copy duplicates the message into guest memory; destroy frees it */
        const char *msg = "boom";
        for (unsigned i = 0; ; ++i) { *(uint8_t *)isaac_g(sb + 0x300 + i) = (uint8_t)msg[i]; if (!msg[i]) break; }
        isaac_w32(sb + 0x310, sb + 0x300); *(uint8_t *)isaac_g(sb + 0x314) = 0;   /* from: {what, doFree=0} */
        isaac_w32(sb + 0x320, 0); *(uint8_t *)isaac_g(sb + 0x324) = 0;             /* to */
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, sb + 0x310); isaac_w32(cpu.ESP + 8, sb + 0x320);
        imp_vcruntime140____std_exception_copy(&cpu);
        uint32_t copy = isaac_r32(sb + 0x320);
        check(copy && copy != sb + 0x300 && strcmp((const char *)isaac_g(copy), "boom") == 0 && *(uint8_t *)isaac_g(sb + 0x324) == 1,
              "__std_exception_copy duplicates the message into a fresh guest buffer with doFree set");
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, sb + 0x320);
        imp_vcruntime140____std_exception_destroy(&cpu);
        check(isaac_r32(sb + 0x320) == 0 && *(uint8_t *)isaac_g(sb + 0x324) == 0, "__std_exception_destroy clears the copy");
    }

    /* Adopted threads (boot round 12): _beginthreadex through the engine's
     * trampoline 0x00a7f130 must leave the thread struct's done flag set, or
     * ~Thread() calls std::terminate() at shutdown. Round 24 runs adopted
     * jobs as per-frame slices and sets the flag when the loop returns (or
     * at the join, isaac_threads_join); the at-adoption contract tested here
     * is the slices-off one, so slices are switched off for this process. */
    {
        uint32_t block = ISAAC_STACK_TOP_VA - 0x3600, tobj = ISAAC_STACK_TOP_VA - 0x3700;
        setenv("ISAAC_THREADS", "0", 1);
        isaac_w32(block + 0, 0x00a5a760u); isaac_w32(block + 4, 0); isaac_w32(block + 8, tobj);
        *(uint8_t *)isaac_g(tobj + 0x20) = 0;
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, 0); isaac_w32(cpu.ESP + 8, 0);
        isaac_w32(cpu.ESP + 12, 0x00a7f130u); isaac_w32(cpu.ESP + 16, block);
        isaac_w32(cpu.ESP + 20, 0); isaac_w32(cpu.ESP + 24, 0);
        imp_api_ms_win_crt_runtime___beginthreadex(&cpu);
        check(cpu.EAX != 0, "_beginthreadex hands out a handle");
        check(*(uint8_t *)isaac_g(tobj + 0x20) == 1,
              "an adopted (never-run) thread is marked done so ~Thread does not terminate()");
    }

    /* Frame cap (boot round 12): after ISAAC_MAX_FRAMES presented frames,
     * PeekMessageW hands GLFW's pump one WM_QUIT. The selftest runs with the
     * cap unset, so the pump must stay silent however many frames pass. */
    {
        uint32_t msgbuf = ISAAC_STACK_TOP_VA - 0x2300;
        for (int f = 0; f < 3; ++f) {
            memset(&cpu, 0, sizeof cpu);
            cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
            isaac_w32(cpu.ESP, 0xDEADBEEF);
            isaac_w32(cpu.ESP + 4, 0x10001);            /* HDC */
            imp_gdi32__SwapBuffers(&cpu);
        }
        check(isaac_frames_presented() == 3, "SwapBuffers counts presented frames");
        isaac_w32(msgbuf + 4, 0xFFFFFFFF);
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, msgbuf); isaac_w32(cpu.ESP + 8, 0);
        isaac_w32(cpu.ESP + 12, 0); isaac_w32(cpu.ESP + 16, 0); isaac_w32(cpu.ESP + 20, 1);
        imp_user32__PeekMessageW(&cpu);
        check(cpu.EAX == 0 && isaac_r32(msgbuf + 4) == 0xFFFFFFFF,
              "PeekMessageW stays silent while no frame cap is set");
    }

    /* GL renderbuffer book-keeping (boot round 12): the game re-validates a
     * render target every frame by reading back GL_RENDERBUFFER_WIDTH/HEIGHT
     * of the bound renderbuffer; a 0 answer re-creates the target each frame. */
    {
        uint32_t ids = ISAAC_STACK_TOP_VA - 0x2100, out = ISAAC_STACK_TOP_VA - 0x2200;
        isaac_w32(ids, 0);
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, 1); isaac_w32(cpu.ESP + 8, ids);
        imp_opengl32__glGenRenderbuffers(&cpu);
        uint32_t rb = isaac_r32(ids);
        check(rb != 0, "glGenRenderbuffers hands out a name");
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, 0x8D41); isaac_w32(cpu.ESP + 8, rb);
        imp_opengl32__glBindRenderbuffer(&cpu);
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, 0x8D41); isaac_w32(cpu.ESP + 8, 0x8058 /* GL_RGBA8 */);
        isaac_w32(cpu.ESP + 12, 1024); isaac_w32(cpu.ESP + 16, 768);
        imp_opengl32__glRenderbufferStorage(&cpu);
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, 0x8D41); isaac_w32(cpu.ESP + 8, 0x8D42 /* WIDTH */);
        isaac_w32(cpu.ESP + 12, out); isaac_w32(out, 0xFFFFFFFF);
        imp_opengl32__glGetRenderbufferParameteriv(&cpu);
        check(isaac_r32(out) == 1024, "GL_RENDERBUFFER_WIDTH reads back the stored width");
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, 0x8D41); isaac_w32(cpu.ESP + 8, 0x8D43 /* HEIGHT */);
        isaac_w32(cpu.ESP + 12, out); isaac_w32(out, 0xFFFFFFFF);
        imp_opengl32__glGetRenderbufferParameteriv(&cpu);
        check(isaac_r32(out) == 768, "GL_RENDERBUFFER_HEIGHT reads back the stored height");
        /* delete forgets: the query on a dead name answers 0 */
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, 1); isaac_w32(cpu.ESP + 8, ids);
        imp_opengl32__glDeleteRenderbuffers(&cpu);
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, 0x8D41); isaac_w32(cpu.ESP + 8, 0x8D42);
        isaac_w32(cpu.ESP + 12, out); isaac_w32(out, 0xFFFFFFFF);
        imp_opengl32__glGetRenderbufferParameteriv(&cpu);
        check(isaac_r32(out) == 0, "a deleted renderbuffer no longer reports a size");
    }

    /* The OpenAL model (host_audio.c, round 36): the streaming rules the music
     * path relies on, on the settable clock above, with the backend hooks
     * counted here so the contract the web backend is written against is
     * pinned: every queued buffer reaches the backend, a play says whether
     * the source streams and from which entry. 4000 bytes of stereo16 at
     * 1000 Hz is exactly one second per buffer. */
    {
        extern void isaac_audio_gen_sources(uint32_t n, uint32_t out_va);
        extern void isaac_audio_gen_buffers(uint32_t n, uint32_t out_va);
        extern void isaac_audio_delete_sources(uint32_t n, uint32_t va);
        extern void isaac_audio_delete_buffers(uint32_t n, uint32_t va);
        extern void isaac_audio_buffer_data(uint32_t buf, uint32_t format, uint32_t data_va,
                                            uint32_t bytes, uint32_t freq);
        extern void isaac_audio_source_i(uint32_t src, uint32_t param, int32_t value);
        extern int32_t isaac_audio_get_source_i(uint32_t src, uint32_t param);
        extern void isaac_audio_play(uint32_t src);
        extern void isaac_audio_stop(uint32_t src);
        extern void isaac_audio_pause(uint32_t src);
        extern void isaac_audio_queue(uint32_t src, uint32_t n, uint32_t bufs_va);
        extern uint32_t isaac_audio_unqueue(uint32_t src, uint32_t n, uint32_t out_va);
        extern uint32_t isaac_guest_alloc(uint32_t n);
        extern void isaac_guest_free(uint32_t p);
        enum { STATE = 0x1010, PLAYING = 0x1012, PAUSED = 0x1013, STOPPED = 0x1014,
               QUEUED = 0x1015, PROCESSED = 0x1016, BUFFER = 0x1009, LOOPING = 0x1007,
               SAMPLE_OFFSET = 0x1025, BYTE_OFFSET = 0x1026,
               SRC_TYPE = 0x1027, UNDETERMINED = 0x1030, STEREO16 = 0x1103 };
        uint32_t ids = isaac_guest_alloc(64), out = isaac_guest_alloc(64), pcm = isaac_guest_alloc(4000);
        uint32_t src, b[4];
        unsigned k;
        memset(isaac_g(pcm), 0x40, 4000);
        isaac_audio_gen_sources(1, ids); src = isaac_r32(ids);
        isaac_audio_gen_buffers(4, ids);
        for (k = 0; k < 4; ++k) b[k] = isaac_r32(ids + 4u * k);
        for (k = 0; k < 3; ++k) isaac_audio_buffer_data(b[k], STEREO16, pcm, 4000, 1000);
        g_audio_ms = 1000.0;
        isaac_audio_play(src);
        check(isaac_audio_get_source_i(src, STATE) == STOPPED && g_be_plays == 0,
              "audio: a play with nothing queued stops at once and never reaches the backend");
        for (k = 0; k < 3; ++k) isaac_w32(ids + 4u * k, b[k]);
        isaac_audio_queue(src, 3, ids);
        check(g_be_queued == 3 && isaac_audio_get_source_i(src, QUEUED) == 3 &&
              isaac_audio_get_source_i(src, STATE) == STOPPED,
              "audio: queueing hands each buffer to the backend and does not start the source");
        isaac_audio_play(src);
        check(isaac_audio_get_source_i(src, STATE) == PLAYING && g_be_plays == 1 && g_be_stream == 1 &&
              g_be_head == 0 && isaac_audio_get_source_i(src, PROCESSED) == 0,
              "audio: the play reaches the backend as a stream from entry 0");
        g_audio_ms = 2500.0;
        check(isaac_audio_get_source_i(src, PROCESSED) == 1 && isaac_audio_get_source_i(src, QUEUED) == 3,
              "audio: a chunk retires when its second has elapsed; AL_BUFFERS_QUEUED still counts the whole queue");
        check(isaac_audio_unqueue(src, 2, out) == 0 && isaac_audio_get_source_i(src, QUEUED) == 3 &&
              isaac_audio_get_source_i(src, PROCESSED) == 1 && g_be_unqueued == 0,
              "audio: an unqueue asking past the processed count takes nothing");
        check(isaac_audio_unqueue(src, 1, out) == 1 && isaac_r32(out) == b[0] &&
              isaac_audio_get_source_i(src, QUEUED) == 2 && isaac_audio_get_source_i(src, PROCESSED) == 0 &&
              g_be_unqueued == 1,
              "audio: the unqueue returns the oldest buffer and tells the backend");
        isaac_w32(ids, b[0]);
        isaac_audio_queue(src, 1, ids);                       /* the refill, as the game does it */
        g_audio_ms = 4100.0;
        check(isaac_audio_get_source_i(src, PROCESSED) == 2 && isaac_audio_get_source_i(src, STATE) == PLAYING,
              "audio: the re-queued chunk plays at the chain's end (two retired at 4.1 s, still playing)");
        g_audio_ms = 5100.0;
        check(isaac_audio_get_source_i(src, STATE) == STOPPED && isaac_audio_get_source_i(src, PROCESSED) == 3,
              "audio: a drained queue stops the source with everything processed");
        isaac_audio_play(src);
        check(isaac_audio_get_source_i(src, STATE) == PLAYING && isaac_audio_get_source_i(src, PROCESSED) == 0 &&
              g_be_head == 0 && g_be_stream == 1,
              "audio: a play from stopped restarts at the head of the queue");
        isaac_audio_stop(src);
        check(isaac_audio_get_source_i(src, STATE) == STOPPED && isaac_audio_get_source_i(src, PROCESSED) == 3 &&
              g_be_stops == 1,
              "audio: a stop marks every queued buffer processed");
        check(isaac_audio_unqueue(src, 3, out) == 3 && isaac_audio_get_source_i(src, QUEUED) == 0,
              "audio: so the game can unqueue the whole queue after a stop");
        isaac_w32(ids, b[0]);
        isaac_audio_queue(src, 1, ids);
        g_audio_ms = 6000.0;
        isaac_audio_play(src);
        isaac_audio_source_i(src, BUFFER, 0);
        check(isaac_audio_get_source_i(src, QUEUED) == 1 && isaac_audio_get_source_i(src, STATE) == PLAYING,
              "audio: AL_BUFFER 0 is refused on a playing source");
        isaac_audio_stop(src);
        isaac_audio_source_i(src, BUFFER, 0);
        check(isaac_audio_get_source_i(src, QUEUED) == 0 && isaac_audio_get_source_i(src, SRC_TYPE) == UNDETERMINED &&
              g_be_clears == 1,
              "audio: AL_BUFFER 0 on a stopped source drops the queue and clears the backend");
        isaac_w32(ids, b[0]); isaac_w32(ids + 4, b[1]);
        isaac_audio_queue(src, 2, ids);
        g_audio_ms = 7000.0;
        isaac_audio_play(src);
        g_audio_ms = 7400.0;
        isaac_audio_pause(src);
        check(isaac_audio_get_source_i(src, STATE) == PAUSED, "audio: pause");
        g_audio_ms = 9000.0;
        isaac_audio_play(src);
        check(isaac_audio_get_source_i(src, STATE) == PLAYING && g_be_head == 0 &&
              g_be_offset > 0.39f && g_be_offset < 0.41f,
              "audio: a play from paused resumes the current entry at its offset (0.4 s)");
        g_audio_ms = 9500.0;
        check(isaac_audio_get_source_i(src, PROCESSED) == 0, "audio: 0.5 s after the resume the chunk is still playing");
        g_audio_ms = 9700.0;
        check(isaac_audio_get_source_i(src, PROCESSED) == 1, "audio: it retires 0.6 s after the resume, when its second is up");
        isaac_audio_stop(src);
        isaac_audio_unqueue(src, 2, out);
        /* the static case: a bound buffer plays once, or loops */
        isaac_audio_source_i(src, BUFFER, (int32_t)b[2]);
        g_audio_ms = 10000.0;
        isaac_audio_play(src);
        check(isaac_audio_get_source_i(src, STATE) == PLAYING && g_be_stream == 0,
              "audio: a static source plays its bound buffer (the backend sees a static play)");
        g_audio_ms = 11100.0;
        check(isaac_audio_get_source_i(src, STATE) == STOPPED, "audio: and stops when the buffer has played out");
        isaac_audio_source_i(src, LOOPING, 1);
        isaac_audio_play(src);
        g_audio_ms = 13500.0;
        check(isaac_audio_get_source_i(src, STATE) == PLAYING, "audio: a looping static source keeps playing");
        isaac_audio_stop(src);
        isaac_audio_source_i(src, LOOPING, 0);

        /* Playback uses metadata only, including sample/byte offsets and the
         * existing byte-count duration for a partial terminal frame. */
        isaac_audio_source_i(src, BUFFER, (int32_t)b[3]);
        for (k = 0; k < 4; ++k) {
            static const uint32_t formats[] = { 0x1100, 0x1101, 0x1102, 0x1103 };
            static const uint32_t frame_bytes[] = { 1, 2, 2, 4 };
            double start = 20000.0 + 10000.0 * k;
            double end = start + 4000.0 / frame_bytes[k];
            isaac_audio_buffer_data(b[3], formats[k], pcm, 4000, 1000);
            g_audio_ms = start;
            isaac_audio_play(src);
            g_audio_ms = start + 500.0;
            check(isaac_audio_get_source_i(src, STATE) == PLAYING &&
                  isaac_audio_get_source_i(src, SAMPLE_OFFSET) == 500 &&
                  isaac_audio_get_source_i(src, BYTE_OFFSET) == (int32_t)(500u * frame_bytes[k]),
                  "audio: mono/stereo 8/16-bit formats retain sample and byte offsets");
            g_audio_ms = end - 0.25;
            check(isaac_audio_get_source_i(src, STATE) == PLAYING,
                  "audio: each PCM format remains playing immediately before its duration");
            g_audio_ms = end;
            check(isaac_audio_get_source_i(src, STATE) == STOPPED,
                  "audio: each PCM format stops exactly at its duration");
        }
        isaac_audio_buffer_data(b[3], STEREO16, ISAAC_GUEST_LIMIT_VA, 4097, 1024);
        g_audio_ms = 60000.0;
        isaac_audio_play(src);
        g_audio_ms = 61000.0;
        check(isaac_audio_get_source_i(src, STATE) == PLAYING,
              "audio: unavailable PCM still uses byte-count duration, including a partial frame");
        g_audio_ms = 61000.244140625;
        check(isaac_audio_get_source_i(src, STATE) == STOPPED,
              "audio: a partial terminal frame expires at its fractional duration");
        isaac_audio_buffer_data(b[3], STEREO16, pcm, 0, 1000);
        isaac_audio_play(src);
        check(isaac_audio_get_source_i(src, STATE) == STOPPED,
              "audio: an empty replacement cannot play the preceding buffer duration");
        isaac_audio_buffer_data(b[3], STEREO16, pcm, 4000, 0);
        isaac_audio_play(src);
        check(isaac_audio_get_source_i(src, STATE) == STOPPED,
              "audio: a zero-rate replacement cannot play the preceding buffer duration");

        /* The model keeps queued ids, not sample storage. Replacing an id
         * updates its duration; deleting it leaves an immediately retired
         * entry that can still be unqueued in the original order. */
        isaac_audio_source_i(src, BUFFER, 0);
        for (k = 0; k < 3; ++k) isaac_w32(ids + 4u * k, b[k]);
        isaac_audio_queue(src, 3, ids);
        g_audio_ms = 70000.0;
        isaac_audio_play(src);
        g_audio_ms = 70500.0;
        isaac_audio_buffer_data(b[0], STEREO16, pcm, 4000, 500);
        memset(isaac_g(pcm), 0xff, 4000);
        check(isaac_audio_get_source_i(src, STATE) == PLAYING &&
              isaac_audio_get_source_i(src, QUEUED) == 3 &&
              isaac_audio_get_source_i(src, PROCESSED) == 0 &&
              isaac_audio_get_source_i(src, SAMPLE_OFFSET) == 250 &&
              isaac_audio_get_source_i(src, BYTE_OFFSET) == 1000,
              "audio: replacing a queued buffer updates its format without restarting the source");
        g_audio_ms = 71999.0;
        check(isaac_audio_get_source_i(src, PROCESSED) == 0,
              "audio: replacing a queued buffer keeps its extended duration after guest overwrite");
        g_audio_ms = 72000.0;
        check(isaac_audio_get_source_i(src, PROCESSED) == 1 &&
              isaac_audio_get_source_i(src, BUFFER) == (int32_t)b[1],
              "audio: the replaced queue head retires exactly at the new duration");
        isaac_w32(ids, b[0]); isaac_w32(ids + 4, b[1]);
        isaac_audio_delete_buffers(2, ids);
        check(isaac_audio_get_source_i(src, STATE) == PLAYING &&
              isaac_audio_get_source_i(src, QUEUED) == 3 &&
              isaac_audio_get_source_i(src, PROCESSED) == 2 &&
              isaac_audio_get_source_i(src, BUFFER) == (int32_t)b[2],
              "audio: deleting processed and current buffers preserves queued ids and retires the deleted head");
        g_audio_ms = 72500.0;
        check(isaac_audio_get_source_i(src, SAMPLE_OFFSET) == 500 &&
              isaac_audio_get_source_i(src, BYTE_OFFSET) == 2000,
              "audio: buffer-table compaction keeps the surviving queue entry's format and start time");
        check(isaac_audio_unqueue(src, 2, out) == 2 &&
              isaac_r32(out) == b[0] && isaac_r32(out + 4) == b[1] &&
              isaac_audio_get_source_i(src, QUEUED) == 1 &&
              isaac_audio_get_source_i(src, PROCESSED) == 0,
              "audio: deleted buffers are still returned in queue order without losing the survivor");
        g_audio_ms = 73000.0;
        check(isaac_audio_get_source_i(src, STATE) == STOPPED &&
              isaac_audio_get_source_i(src, PROCESSED) == 1 &&
              isaac_audio_unqueue(src, 1, out) == 1 && isaac_r32(out) == b[2],
              "audio: the surviving queue entry stops and unqueues at its original duration");
        isaac_w32(ids, src);
        isaac_audio_delete_sources(1, ids);
        isaac_w32(ids, b[2]); isaac_w32(ids + 4, b[3]);
        isaac_audio_delete_buffers(2, ids);
        isaac_guest_free(pcm); isaac_guest_free(out); isaac_guest_free(ids);
    }

    /* Steam accessor policy (boot round 11): SteamInternal_ContextInit is
     * every SteamXxx() accessor's inline body. Only the two init-dance slots
     * receive the fake CSteamAPIContext; any other slot must read NULL, the
     * game's own "Steam not running" arm -- a fake vtable answering a real
     * interface pops the wrong byte count (ISteamApps::BIsDlcInstalled at
     * +0x1c vs CSteamAPIContext_ReleaseInterface) and drifts the guest stack. */
    {
        uint32_t slot_unknown = ISAAC_STACK_TOP_VA - 0x2000;   /* a guest cell */
        isaac_w32(slot_unknown, 0xCAFEBABE);                   /* stale garbage */
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, slot_unknown);
        imp_steam_api__SteamInternal_ContextInit(&cpu);
        check(cpu.EAX == slot_unknown,
              "SteamInternal_ContextInit returns the slot address");
        check(isaac_r32(slot_unknown) == 0,
              "a non-init-dance accessor slot reads NULL (no Steam)");

        uint32_t slot_init = 0x00c5c510u;                      /* verified init-dance slot */
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, slot_init);
        imp_steam_api__SteamInternal_ContextInit(&cpu);
        check(isaac_r32(slot_init) != 0 && isaac_r32(isaac_r32(slot_init)) != 0,
              "the init-dance slot receives the fake context with a vtable");
    }

    /* memset must refuse a destination on the HOST side of the guard. */
    memset(&cpu, 0, sizeof cpu);
    cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
    isaac_w32(cpu.ESP, 0xDEADBEEF);
    isaac_w32(cpu.ESP + 4, ISAAC_HOST_BASE_VA);
    isaac_w32(cpu.ESP + 8, 0xAA);
    isaac_w32(cpu.ESP + 12, 64);
    uint32_t host_canary = *(volatile uint32_t *)isaac_g(ISAAC_HOST_BASE_VA);
    imp_vcruntime140__memset(&cpu);
    check(*(volatile uint32_t *)isaac_g(ISAAC_HOST_BASE_VA) == host_canary,
          "memset refuses a host-range destination and leaves it untouched");

    /* 9. The trap message must name the CALL SITE, not the return address.
     * The lifter observed _set_app_type demanded from return address
     * 0x00aefa07; the call is at 0x00aefa02. */
    if (g_image_loaded) {
        uint32_t site = isaac_call_site_from_return(0x00aefa07u);
        printf("      call-site decode: ret 0x00aefa07 -> 0x%08x\n", site);
        check(site == 0x00aefa02u,
              "call site recovered from the return address (off-by-one fixed)");
    }

    /* 10. THE MODULE-HANDLE STORY, and the specific decision that unblocks the
     * boot. FUN_00aef191 treats a NULL kernel32 handle as fatal (je at
     * 0x00aef1c3 -> STATUS_FATAL_APP_EXIT) while handling a NULL api-set
     * handle by design, so these two answers must differ. */
    {
        /* build UTF-16 names in guest memory */
        uint32_t nbuf = ISAAC_HEAP_VA + 0x40000;
        const char *k32 = "kernel32.dll";
        const char *apiset = "api-ms-win-core-synch-l1-2-0.dll";
        uint32_t n1 = nbuf, n2 = nbuf + 256;
        for (unsigned i = 0; ; ++i) { isaac_w32(n1 + 2u * i, k32[i]); if (!k32[i]) break; }
        for (unsigned i = 0; ; ++i) { isaac_w32(n2 + 2u * i, apiset[i]); if (!apiset[i]) break; }

        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, n1);
        imp_kernel32__GetModuleHandleW(&cpu);
        uint32_t hk32 = cpu.EAX;
        printf("      GetModuleHandleW(kernel32.dll) -> 0x%08x\n", hk32);
        check(hk32 != 0,
              "GetModuleHandleW(kernel32.dll) is non-NULL (the boot blocker)");
        check(isaac_is_guest_va(hk32), "module handle is a guest-side token");

        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, n2);
        imp_kernel32__GetModuleHandleW(&cpu);
        check(cpu.EAX == 0,
              "GetModuleHandleW(api-set) is NULL, which the caller handles");

        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, 0);
        imp_kernel32__GetModuleHandleW(&cpu);
        check(cpu.EAX == ISAAC_IMAGE_BASE,
              "GetModuleHandleW(NULL) is the image base, as on Windows");

        /* GetProcAddress must return THE SHIM TOKEN -- the same value the IAT
         * holds -- so a dynamically resolved pointer and a statically bound
         * one are the same thing. */
        uint32_t sbuf = nbuf + 512;
        const char *sym = "CreateEventW";
        for (unsigned i = 0; ; ++i) {
            *(uint8_t *)isaac_g(sbuf + i) = (uint8_t)sym[i];
            if (!sym[i]) break;
        }
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, hk32);
        isaac_w32(cpu.ESP + 8, sbuf);
        imp_kernel32__GetProcAddress(&cpu);
        uint32_t proc = cpu.EAX;
        isaac_import *viaproc = isaac_resolve_shim(proc);
        printf("      GetProcAddress(kernel32, CreateEventW) -> 0x%08x\n", proc);
        check(proc != 0, "GetProcAddress resolves a symbol we implement");
        check(viaproc && !strcmp(viaproc->symbol, "CreateEventW"),
              "GetProcAddress returns the SAME shim token the IAT holds");
        check(viaproc && isaac_r32(viaproc->iat_slot_va) == proc,
              "that token is bit-identical to the bound IAT slot");

        /* A DYNAMIC export (not in the static IAT) must ALSO resolve: the game
         * probes ntdll!RtlVerifyVersionInfo via GetProcAddress and calls the
         * result unconditionally, so a NULL here is the boot fault at
         * 0x00a8102c. gen_shims.py emits these dynamic rows into the C table;
         * this proves GetProcAddress finds one. */
        uint32_t hntdll = 0;
        {
            const char *nt = "ntdll.dll";
            uint32_t nbuf16 = nbuf + 800;
            for (unsigned i = 0; ; ++i) { isaac_w32(nbuf16 + 2u * i, nt[i]); if (!nt[i]) break; }
            memset(&cpu, 0, sizeof cpu);
            cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
            isaac_w32(cpu.ESP, 0xDEADBEEF);
            isaac_w32(cpu.ESP + 4, nbuf16);
            imp_kernel32__GetModuleHandleW(&cpu);
            hntdll = cpu.EAX;
        }
        const char *rtl = "RtlVerifyVersionInfo";
        for (unsigned i = 0; ; ++i) {
            *(uint8_t *)isaac_g(sbuf + i) = (uint8_t)rtl[i];
            if (!rtl[i]) break;
        }
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, hntdll);
        isaac_w32(cpu.ESP + 8, sbuf);
        imp_kernel32__GetProcAddress(&cpu);
        isaac_import *rtlimp = isaac_resolve_shim(cpu.EAX);
        check(cpu.EAX != 0 && rtlimp && !strcmp(rtlimp->symbol, "RtlVerifyVersionInfo"),
              "GetProcAddress resolves the dynamic ntdll!RtlVerifyVersionInfo export");

        /* A symbol we do not have must be NULL -- callers probe deliberately. */
        const char *absent = "SleepConditionVariableCS";
        for (unsigned i = 0; ; ++i) {
            *(uint8_t *)isaac_g(sbuf + i) = (uint8_t)absent[i];
            if (!absent[i]) break;
        }
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, hk32);
        isaac_w32(cpu.ESP + 8, sbuf);
        imp_kernel32__GetProcAddress(&cpu);
        check(cpu.EAX == 0,
              "GetProcAddress returns NULL for a symbol we do not provide");

        /* Controllers: Gamepad_init's first probe, LoadLibraryA("XInput1_4.dll"),
         * must load, and all three names it resolves must resolve (none is
         * NULL-checked before the call). With no page to ask, every slot is
         * empty: ERROR_DEVICE_NOT_CONNECTED from all three, and nothing written. */
        {
            const char *xi = "XInput1_4.dll";
            for (unsigned i = 0; ; ++i) { *(uint8_t *)isaac_g(sbuf + i) = (uint8_t)xi[i]; if (!xi[i]) break; }
            memset(&cpu, 0, sizeof cpu);
            cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
            isaac_w32(cpu.ESP, 0xDEADBEEF);
            isaac_w32(cpu.ESP + 4, sbuf);
            imp_kernel32__LoadLibraryA(&cpu);
            uint32_t hxi = cpu.EAX;
            check(hxi != 0, "LoadLibraryA(\"XInput1_4.dll\") loads: the game polls XInput");
            const char *names[] = { "XInputGetState", "XInputSetState", "XInputGetCapabilities" };
            int found = 0;
            for (unsigned n = 0; n < 3; ++n) {
                for (unsigned i = 0; ; ++i) { *(uint8_t *)isaac_g(sbuf + i) = (uint8_t)names[n][i]; if (!names[n][i]) break; }
                memset(&cpu, 0, sizeof cpu);
                cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                isaac_w32(cpu.ESP, 0xDEADBEEF);
                isaac_w32(cpu.ESP + 4, hxi);
                isaac_w32(cpu.ESP + 8, sbuf);
                imp_kernel32__GetProcAddress(&cpu);
                isaac_import *xiimp = isaac_resolve_shim(cpu.EAX);
                if (cpu.EAX && xiimp && !strcmp(xiimp->symbol, names[n]) && !strcmp(xiimp->dll, "xinput1_4.dll")) ++found;
            }
            check(found == 3, "XInputGetState, XInputSetState and XInputGetCapabilities all resolve");
            uint32_t xbuf = sbuf + 64;
            for (unsigned i = 0; i < 20; ++i) *(uint8_t *)isaac_g(xbuf + i) = 0xa5;
            memset(&cpu, 0, sizeof cpu);
            cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
            isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, 0); isaac_w32(cpu.ESP + 8, xbuf);
            imp_xinput1_4__XInputGetState(&cpu);
            uint32_t r_state = cpu.EAX;
            memset(&cpu, 0, sizeof cpu);
            cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
            isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, 0); isaac_w32(cpu.ESP + 8, 0); isaac_w32(cpu.ESP + 12, xbuf);
            imp_xinput1_4__XInputGetCapabilities(&cpu);
            uint32_t r_caps = cpu.EAX;
            memset(&cpu, 0, sizeof cpu);
            cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
            isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, 0); isaac_w32(cpu.ESP + 8, xbuf);
            imp_xinput1_4__XInputSetState(&cpu);
            uint32_t r_set = cpu.EAX;
            check(r_state == 1167u && r_caps == 1167u && r_set == 1167u,
                  "with no page, every XInput slot answers ERROR_DEVICE_NOT_CONNECTED");
            check(*(uint8_t *)isaac_g(xbuf) == 0xa5 && *(uint8_t *)isaac_g(xbuf + 19) == 0xa5,
                  "and a slot with nothing in it writes nothing");
        }
    }

    /* 11. CreateEventW must be non-NULL or the same fatal branch fires one
     * step later, and the event has to actually behave. */
    memset(&cpu, 0, sizeof cpu);
    cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
    isaac_w32(cpu.ESP, 0xDEADBEEF);
    isaac_w32(cpu.ESP + 4, 0);        /* attrs        */
    isaac_w32(cpu.ESP + 8, 1);        /* manual reset */
    isaac_w32(cpu.ESP + 12, 0);       /* initial      */
    isaac_w32(cpu.ESP + 16, 0);       /* name         */
    imp_kernel32__CreateEventW(&cpu);
    uint32_t ev = cpu.EAX;
    printf("      CreateEventW -> 0x%08x\n", ev);
    check(ev != 0, "CreateEventW is non-NULL (the intended CRT fallback)");

    memset(&cpu, 0, sizeof cpu);
    cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
    isaac_w32(cpu.ESP, 0xDEADBEEF);
    isaac_w32(cpu.ESP + 4, ev);
    isaac_w32(cpu.ESP + 8, 0);        /* zero timeout */
    imp_kernel32__WaitForSingleObject(&cpu);
    check(cpu.EAX == 0x102u,
          "wait on an unsignalled event with 0 timeout returns WAIT_TIMEOUT");

    memset(&cpu, 0, sizeof cpu);
    cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
    isaac_w32(cpu.ESP, 0xDEADBEEF);
    isaac_w32(cpu.ESP + 4, ev);
    imp_kernel32__SetEvent(&cpu);
    memset(&cpu, 0, sizeof cpu);
    cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
    isaac_w32(cpu.ESP, 0xDEADBEEF);
    isaac_w32(cpu.ESP + 4, ev);
    isaac_w32(cpu.ESP + 8, 0xFFFFFFFFu);
    imp_kernel32__WaitForSingleObject(&cpu);
    check(cpu.EAX == 0, "after SetEvent, an INFINITE wait returns WAIT_OBJECT_0");

#ifdef ISAAC_SELFTEST_HAVE_LUA
    /* 12. LUA -- the 59-symbol binding against a REAL upstream 5.3.3 module.
     * The compile-time ABI gates live in host_lua.c (LUAL_NUMSIZES == 136,
     * no LUA_COMPAT_5_2, no LUA_32BITS); these checks prove the linked module
     * executes and every marshalling convention round-trips THROUGH THE SHIMS:
     * doubles cross two stack slots, 64-bit integers cross EDX:EAX/st(0) on
     * the way out, Lua allocates inside the guest arena, and guest
     * lua_CFunction pointers ride pooled trampolines. */
    extern uint32_t isaac_guest_alloc(uint32_t n);
    extern void     isaac_guest_free(uint32_t p);
    extern unsigned isaac_lua_trampolines_used(void);
    extern void     isaac_lua_report(void);

    uint32_t scratch = isaac_guest_alloc(1024);
    CpuState lc;
    lua_State *L;
    int isnum = 0;
    double dbl;
    lua_Integer lint, lgot;
    size_t slen;
    const char *sret;
    unsigned tl;

#  define LFRAME() do { \
        memset(&lc, 0, sizeof lc); \
        lc.ESP = ISAAC_STACK_TOP_VA - 0x1000; \
        isaac_w32(lc.ESP, 0xDEADBEEF); \
    } while (0)
#  define LARG(n, v) isaac_w32(lc.ESP + 4u + 4u * (n), (uint32_t)(v))
#  define LARG64(n, v) do { \
        uint64_t _u; memcpy(&_u, &(v), 8); \
        isaac_w32(lc.ESP + 4u + 4u * (n), (uint32_t)_u); \
        isaac_w32(lc.ESP + 4u + 4u * (n) + 4u, (uint32_t)(_u >> 32)); \
    } while (0)

    /* luaL_newstate must return a guest-addressable state: the binding
     * supplies the guest-arena allocator, so L and every object it owns land
     * below the guard. */
    memcpy(isaac_g(scratch), "sync", 5);
    memcpy(isaac_g(scratch + 16), "return 2+3", 11);
    LFRAME();
    imp_lua5_3_3r__luaL_newstate(&lc);
    L = (lua_State *)isaac_g(lc.EAX);
    printf("      luaL_newstate -> 0x%08x\n", lc.EAX);
    check(lc.EAX != 0 && isaac_is_guest_va(lc.EAX),
          "luaL_newstate returns a guest-addressable lua_State");

    LFRAME();
    LARG(0, isaac_va(L));
    imp_lua5_3_3r__luaL_openlibs(&lc);
    LFRAME();
    LARG(0, isaac_va(L));
    LARG(1, LUA_GCCOUNT);
    LARG(2, 0);
    imp_lua5_3_3r__lua_gc(&lc);
    printf("      lua_gc LUA_GCCOUNT -> %u KB\n", lc.EAX);
    check(lc.EAX > 0, "the Lua VM really allocated after openlibs");

    /* doubles: two stack slots in, round-trip out without narrowing. */
    dbl = 1.5;
    LFRAME();
    LARG(0, isaac_va(L));
    LARG64(1, dbl);
    imp_lua5_3_3r__lua_pushnumber(&lc);
    dbl = lua_tonumberx(L, -1, NULL);
    check(dbl == 1.5 && lua_type(L, -1) == LUA_TNUMBER,
          "lua_pushnumber shim round-trips a double");

    /* 64-bit integers: the high dword must not be dropped. A silent 32-bit
     * truncation would turn 0x123456789ABCDEF0 into 0x789ABCDEF0. */
    lint = (lua_Integer)0x123456789ABCDEF0ULL;
    LFRAME();
    LARG(0, isaac_va(L));
    LARG64(1, lint);
    imp_lua5_3_3r__lua_pushinteger(&lc);
    lgot = lua_tointegerx(L, -1, &isnum);
    check(isnum && memcmp(&lgot, &lint, 8) == 0,
          "lua_pushinteger shim round-trips a 64-bit lua_Integer");

    /* strings: the pointer argument is guest memory and must be read as-is. */
    LFRAME();
    LARG(0, isaac_va(L));
    LARG(1, scratch);
    imp_lua5_3_3r__lua_pushstring(&lc);
    sret = lua_tolstring(L, -1, &slen);
    check(slen == 4 && sret && memcmp(sret, "sync", 4) == 0,
          "lua_pushstring shim round-trips a guest string");

    /* the actual VM: compile and run a chunk through the load/pcall shims. */
    LFRAME();
    LARG(0, isaac_va(L));
    LARG(1, scratch + 16);
    LARG(2, 10);
    LARG(3, scratch + 16);
    LARG(4, 0);
    imp_lua5_3_3r__luaL_loadbufferx(&lc);
    check(lc.EAX == LUA_OK, "luaL_loadbufferx compiles a chunk (LUA_OK)");
    LFRAME();
    LARG(0, isaac_va(L));
    LARG(1, 0);
    LARG(2, 1);
    LARG(3, 0);
    imp_lua5_3_3r__lua_pcallk(&lc);
    check(lc.EAX == LUA_OK, "lua_pcallk runs the chunk (LUA_OK)");
    lgot = lua_tointegerx(L, -1, &isnum);
    check(isnum && lgot == 5,
          "upstream Lua VM computes 2+3 inside the wasm module");

    /* guest lua_CFunction pointers must ride distinct pooled trampolines and
     * deduplicate; calling one fires the inert isaac_guest_call (nothing here
     * transfers control to guest code) and must still come back LUA_OK. */
    LFRAME();
    LARG(0, isaac_va(L));
    LARG(1, 0x01234567u);
    LARG(2, 0);
    imp_lua5_3_3r__lua_pushcclosure(&lc);
    tl = isaac_lua_trampolines_used();
    check(tl == 1, "lua_pushcclosure registers the first trampoline");
    LFRAME();
    LARG(0, isaac_va(L));
    LARG(1, 0x07654321u);
    LARG(2, 0);
    imp_lua5_3_3r__lua_pushcclosure(&lc);
    check(isaac_lua_trampolines_used() == 2,
          "distinct guest C functions get distinct trampolines");
    LFRAME();
    LARG(0, isaac_va(L));
    LARG(1, 0x01234567u);
    LARG(2, 0);
    imp_lua5_3_3r__lua_pushcclosure(&lc);
    check(isaac_lua_trampolines_used() == 2,
          "re-registering the same guest C function reuses its trampoline");
    LFRAME();
    LARG(0, isaac_va(L));
    LARG(1, (uint32_t)-1);
    imp_lua5_3_3r__lua_iscfunction(&lc);
    check(lc.EAX == 1, "the trampoline closure reads back as a C function");
    LFRAME();
    LARG(0, isaac_va(L));
    LARG(1, 0);
    LARG(2, 1);
    LARG(3, 0);
    imp_lua5_3_3r__lua_pcallk(&lc);
    check(lc.EAX == LUA_OK,
          "calling the trampoline closure yields LUA_OK (inert guest call)");

    /* return-convention checks: luaL_checknumber returns in st(0),
     * luaL_checkinteger in EDX:EAX. */
    dbl = 7.25;
    LFRAME();
    LARG(0, isaac_va(L));
    LARG64(1, dbl);
    imp_lua5_3_3r__lua_pushnumber(&lc);
    LFRAME();
    LARG(0, isaac_va(L));
    LARG(1, (uint32_t)-1);
    imp_lua5_3_3r__luaL_checknumber(&lc);
    memcpy(&dbl, lc.ST0, 8);
    check(dbl == 7.25, "luaL_checknumber returns the double in st(0)");
    lint = 42;
    LFRAME();
    LARG(0, isaac_va(L));
    LARG64(1, lint);
    imp_lua5_3_3r__lua_pushinteger(&lc);
    LFRAME();
    LARG(0, isaac_va(L));
    LARG(1, (uint32_t)-1);
    imp_lua5_3_3r__luaL_checkinteger(&lc);
    check(lc.EAX == 42 && lc.EDX == 0,
          "luaL_checkinteger returns in EDX:EAX");

    /* lua_pushfstring and luaL_error take varargs off the guest stack. The
     * game's require raises "module '%s' not found:%s"; a mod that finds its
     * own folder in that message (External Item Descriptions) needs it
     * formatted, which it was not. */
    {
        uint32_t g = isaac_guest_alloc(256);
        char *gs = (char *)isaac_g(g);
        strcpy(gs + 0, "module '%s' not found:%s");
        strcpy(gs + 64, "");
        strcpy(gs + 80, "\n\tno file 'mods/eid/.lua'");
        strcpy(gs + 128, "%d|%c|%I|%f|%f|%p|%%|%U|%s");
        LFRAME();
        LARG(0, isaac_va(L));
        LARG(1, g);
        LARG(2, g + 64);
        LARG(3, g + 80);
        imp_lua5_3_3r__lua_pushfstring(&lc);
        sret = lua_tolstring(L, -1, &slen);
        check(lc.EAX == isaac_va(sret) && sret && strcmp(sret, "module '' not found:\n\tno file 'mods/eid/.lua'") == 0,
              "lua_pushfstring formats guest %s arguments (the require message)");
        lua_pop(L, 1);

        /* every conversion lua_pushvfstring has, in its slots: an int, a
         * char, a 64-bit integer (two), two doubles (two each), a pointer,
         * %%, a code point and a NULL string */
        lint = (lua_Integer)-1234567890123LL;
        dbl = 1.5;
        LFRAME();
        LARG(0, isaac_va(L));
        LARG(1, g + 128);
        LARG(2, (uint32_t)-7);
        LARG(3, 'Q');
        LARG64(4, lint);
        LARG64(6, dbl);
        dbl = 2.0;
        LARG64(8, dbl);
        LARG(10, 0x00c0ffee);
        LARG(11, 0x20AC);
        LARG(12, 0);
        imp_lua5_3_3r__lua_pushfstring(&lc);
        sret = lua_tolstring(L, -1, &slen);
        printf("      lua_pushfstring -> \"%s\"\n", sret ? sret : "(null)");
        check(sret && strcmp(sret, "-7|Q|-1234567890123|1.5|2.0|0x00c0ffee|%|\xE2\x82\xAC|(null)") == 0,
              "lua_pushfstring marshals %d %c %I %f %p %% %U and a NULL %s");
        lua_pop(L, 1);

        /* luaL_error: the formatted message, raised */
        lua_pushinteger(L, (lua_Integer)g);
        lua_pushinteger(L, (lua_Integer)(g + 64));
        lua_pushinteger(L, (lua_Integer)(g + 80));
        lua_pushcclosure(L, selftest_raise_through_shim, 3);
        {
            int rc = lua_pcall(L, 0, 0, 0);
            const char *msg = lua_tostring(L, -1);
            printf("      luaL_error -> %d \"%s\"\n", rc, msg ? msg : "(null)");
            check(rc == LUA_ERRRUN && msg && strstr(msg, "module '' not found:\n\tno file 'mods/eid/.lua'") != NULL,
                  "luaL_error raises its formatted message");
            lua_pop(L, 1);
        }
        isaac_guest_free(g);
    }

    /* Round 100: a guest C function that re-enters itself through Lua must not
     * start on its own live frame (StageAPI's nested include freed the outer
     * include's strings twice), and a Lua error raised out of a guest function
     * must leave the guest-call state, and the next call's frame, where they
     * were when Lua was entered. */
    {
        uint32_t g = isaac_guest_alloc(64);
        const uint32_t call_esp0 = g_guest_call_esp;
        const uint32_t top = ISAAC_STACK_TOP_VA - 0x1000;   /* LFRAME's guest ESP */
        unsigned shims = 99, calls = 99, k;
        int same = 1;
        strcpy((char *)isaac_g(g), "nest");
        strcpy((char *)isaac_g(g + 16), "boom");
        g_nest_name = g;
        g_raise_fmt = g + 16;
        LFRAME();
        LARG(0, isaac_va(L));
        LARG(1, SELFTEST_LUA_NEST);
        LARG(2, 0);
        imp_lua5_3_3r__lua_pushcclosure(&lc);
        lua_setglobal(L, "nest");
        LFRAME();
        LARG(0, isaac_va(L));
        LARG(1, SELFTEST_LUA_RAISE);
        LARG(2, 0);
        imp_lua5_3_3r__lua_pushcclosure(&lc);
        lua_setglobal(L, "raise");

        lua_getglobal(L, "nest");
        LFRAME();
        LARG(0, isaac_va(L));
        LARG(1, 0);
        LARG(2, 0);
        LARG(3, 0);
        imp_lua5_3_3r__lua_pcallk(&lc);
        printf("      nested guest call: outer ESP 0x%08x, inner ESP 0x%08x\n", g_nest_esp[0], g_nest_esp[1]);
        check(lc.EAX == LUA_OK && g_nest_calls == 2,
              "a guest C function re-enters itself through Lua (the nested include)");
        check(g_nest_esp[0] < top && g_nest_esp[1] < g_nest_esp[0] - 0xC0u,
              "each guest call starts below the guest code that entered Lua");
        check(g_nest_frame_intact == 1, "the outer call's frame survives the nested call");

        luaL_loadstring(L, "for i = 1, 6 do pcall(raise) end");
        LFRAME();
        LARG(0, isaac_va(L));
        LARG(1, 0);
        LARG(2, 0);
        LARG(3, 0);
        imp_lua5_3_3r__lua_pcallk(&lc);
        for (k = 1; k < 6; ++k) same &= g_raise_esp[k] == g_raise_esp[0];
        printf("      six caught errors: first ESP 0x%08x, last 0x%08x\n", g_raise_esp[0], g_raise_esp[5]);
        check(lc.EAX == LUA_OK && g_raise_calls == 6,
              "six Lua errors raised out of a guest C function, each caught in Lua");
        check(same && g_raise_esp[0] < top,
              "a caught error leaves the next call's frame where the first one was");
        check(g_guest_call_esp == call_esp0,
              "the guest-call state is back to what it was when Lua was entered");
        (void)isaac_lua_nest_probe(&shims, &calls);
        check(shims == 0 && calls == 0, "no shim or call record outlives the calls");
        isaac_guest_free(g);
    }

    /* Round 102: the bridge of the REPENTOGON-compatible layer (host_rgon.c),
     * on this state: guest memory both ways, a std::string, a Lua function
     * that passes for a C one, a userdata for a game object, a guest call with
     * a `this`, and the gate that shows REPENTOGON to the mods named and to
     * nobody else. */
    {
        extern void isaac_rgon_push_bridge(lua_State *L);
        uint32_t g = isaac_guest_alloc(128);
        memset(isaac_g(g), 0, 128);
        isaac_w32(g, 0x11223344u);
        strcpy((char *)isaac_g(g + 8), "short");             /* an inline std::string */
        isaac_w32(g + 8 + 16, 5u); isaac_w32(g + 8 + 20, 15u);
        isaac_rgon_push_bridge(L);
        lua_setglobal(L, "B");
        lua_pushinteger(L, (lua_Integer)g);
        lua_setglobal(L, "G");
        lua_pushinteger(L, (lua_Integer)SELFTEST_LUA_NEST);
        lua_setglobal(L, "NESTVA");
        lua_pushinteger(L, (lua_Integer)(ISAAC_HOST_BASE_VA + 0x40u));
        lua_setglobal(L, "HOSTVA");
        static const char *script =
            "local r = {}\n"
            "r[1] = B.r32(G) == 0x11223344 and B.r8(G) == 0x44 and B.r16(G + 2) == 0x1122\n"
            "B.w32(G + 4, 0xCAFEF00D) B.wf32(G + 40, 1.5) B.w8(G + 44, true)\n"
            "r[2] = B.r32(G + 4) == 0xCAFEF00D and B.rf32(G + 40) == 1.5 and B.r8(G + 44) == 1 and B.i2f(B.f2i(0.25)) == 0.25\n"
            "r[3] = B.stdstr(G + 8) == 'short' and B.str(G + 8) == 'short' and B.str(G + 8, 3) == 'sho'\n"
            "r[4] = not pcall(B.r32, 0x10) and not pcall(B.r32, HOSTVA) and not pcall(B.w32, 0xFFFFFFF0, 1)\n"
            "local f = B.cfn(function(a, b) return a + b, 'x' end)\n"
            "local a, b = f(2, 3)\n"
            "r[5] = a == 5 and b == 'x'\n"
            "local mt = { __index = { hello = function() return 'hi' end } }\n"
            "local o = B.obj(mt, G, 0x00401000)\n"
            "r[6] = type(o) == 'userdata' and B.ptr(o) == G and B.r32(B.ud(o)) == 0x00401000 and o.hello() == 'hi' and B.obj(mt, 0, 0x00401000) == nil\n"
            "r[7] = B.ptr(nil) == 0 and B.ptr(true) == 1 and B.ptr(7) == 7\n"
            "r[8] = not pcall(B.call, 0x10, nil)\n"
            "local p = B.alloc(64) r[9] = p ~= 0 and B.r32(p) == 0 B.free(p)\n"
            "return r[1] and r[2] and r[3] and r[4] and r[5] and r[6] and r[7] and r[8] and r[9],\n"
            "  (r[1] and '' or '1')..(r[2] and '' or '2')..(r[3] and '' or '3')..(r[4] and '' or '4')..(r[5] and '' or '5')..(r[6] and '' or '6')..(r[7] and '' or '7')..(r[8] and '' or '8')..(r[9] and '' or '9')\n";
        int ok = luaL_loadstring(L, script) == LUA_OK && lua_pcall(L, 0, 2, 0) == LUA_OK;
        if (!ok) printf("      rgon bridge script: %s\n", lua_tostring(L, -1));
        else if (!lua_toboolean(L, -2)) printf("      rgon bridge: failed part(s) %s\n", lua_tostring(L, -1));
        check(ok && lua_toboolean(L, -2), "rgon bridge: memory, strings, cfn, obj and the refusals");
        lua_settop(L, 0);
        check(isaac_r32(g + 4) == 0xCAFEF00Du, "rgon bridge: a write lands in guest memory");

        /* the gate: REPENTOGON is a global only for chunks under mods/<a named folder>/ */
        static const char *gate = "B.gate({ id = 'layer' }, { ['allowed-mod'] = true })";
        static const char *probe = "return REPENTOGON and REPENTOGON.id";
        ok = luaL_loadstring(L, gate) == LUA_OK && lua_pcall(L, 0, 0, 0) == LUA_OK;
        check(ok, "rgon gate: installs");
        ok = luaL_loadbufferx(L, probe, strlen(probe), "@//mods/allowed-mod/main.lua", "t") == LUA_OK && lua_pcall(L, 0, 1, 0) == LUA_OK;
        check(ok && lua_isstring(L, -1) && strcmp(lua_tostring(L, -1), "layer") == 0, "rgon gate: a named mod reads the table");
        lua_settop(L, 0);
        ok = luaL_loadbufferx(L, probe, strlen(probe), "@//mods/Allowed-Mod/lib/x.lua", "t") == LUA_OK && lua_pcall(L, 0, 1, 0) == LUA_OK;
        check(ok && lua_isstring(L, -1), "rgon gate: by folder, whatever the case or the file");
        lua_settop(L, 0);
        ok = luaL_loadbufferx(L, probe, strlen(probe), "@//mods/other-mod/main.lua", "t") == LUA_OK && lua_pcall(L, 0, 1, 0) == LUA_OK;
        check(ok && lua_isnil(L, -1), "rgon gate: any other mod reads nil");
        lua_settop(L, 0);
        ok = luaL_loadbufferx(L, probe, strlen(probe), "@resources/scripts/main.lua", "t") == LUA_OK && lua_pcall(L, 0, 1, 0) == LUA_OK;
        check(ok && lua_isnil(L, -1), "rgon gate: and so does the game's own script");
        lua_settop(L, 0);
        ok = luaL_loadstring(L, "B.gate({ id = 'all' }, true) return REPENTOGON.id") == LUA_OK && lua_pcall(L, 0, 1, 0) == LUA_OK;
        check(ok && lua_isstring(L, -1), "rgon gate: true lets every chunk in");
        lua_settop(L, 0);

        /* perf: B.vec_at, B.hook_filter, B.hook_post_if_kept */
        {
            extern int isaac_rgon_hook_pre(int slot, CpuState *restrict s, void *f);
            extern void isaac_rgon_hook_post(int slot, CpuState *restrict s, void *f);
            extern void isaac_rgon_on_close(lua_State *L);
            float vf[2] = { 3.5f, -7.25f };
            memcpy(isaac_g(g + 64u), vf, 8u);
            static const char *perf_rgon =
                "local vmt = {}\n"
                "local v = B.vec_at(vmt, G + 64, 0x00401000)\n"
                "local vu = B.ud(v)\n"
                "local ok1 = type(v) == 'userdata' and B.r32(vu) == 0x00401000 and B.r32(vu + 4) == vu + 8 and B.rf32(vu + 8) == 3.5 and B.rf32(vu + 12) == -7.25\n"
                "__rgon_pre_n, __rgon_post_n = 0, 0\n"
                "B.hook(190, function(ecx) __rgon_pre_n = __rgon_pre_n + 1 if B.r32(ecx + 0x2c) == 77 then return 'kept' end end,\n"
                "            function(ecx, esp, eax, k) __rgon_post_n = __rgon_post_n + 1 end)\n"
                "B.hook_post_if_kept(190, true)\n"
                "B.hook_filter(190, 0x2c, false, { [42] = true, [77] = true, [5000] = true })\n"
                "return ok1\n";
            ok = luaL_loadstring(L, perf_rgon) == LUA_OK && lua_pcall(L, 0, 1, 0) == LUA_OK;
            check(ok && lua_toboolean(L, -1), "rgon perf: B.vec_at builds UserdataValue<Vector> directly");
            lua_settop(L, 0);
            /* Exercise isaac_rgon_hook_pre + isaac_rgon_hook_post across:
             * (a) non-matching param (99): filtered in C -> pre=0, post=0
             * (b) matching param (42) returning nil: pre=1, post skipped via post_if_kept -> post=0
             * (c) matching param (77) returning 'kept': pre=2, post=1
             * (d) matching overflow param (>2048: 5000) returning nil: pre=3, post=1 */
            CpuState hc; memset(&hc, 0, sizeof hc);
            hc.ESP = ISAAC_STACK_TOP_VA - 0x2000u; hc.ECX = g;
            uint32_t hframe[4];
            isaac_w32(g + 0x2cu, 99u);
            isaac_rgon_hook_pre(190, &hc, hframe); isaac_rgon_hook_post(190, &hc, hframe);
            isaac_w32(g + 0x2cu, 42u);
            isaac_rgon_hook_pre(190, &hc, hframe); isaac_rgon_hook_post(190, &hc, hframe);
            isaac_w32(g + 0x2cu, 77u);
            isaac_rgon_hook_pre(190, &hc, hframe); isaac_rgon_hook_post(190, &hc, hframe);
            isaac_w32(g + 0x2cu, 5000u);
            isaac_rgon_hook_pre(190, &hc, hframe); isaac_rgon_hook_post(190, &hc, hframe);
            ok = luaL_dostring(L, "return __rgon_pre_n == 3 and __rgon_post_n == 1") == LUA_OK;
            check(ok && lua_toboolean(L, -1),
                  "rgon perf: C-side hook_filter skips non-matches and hook_post_if_kept skips nil-kept post");
            lua_settop(L, 0);
            /* Wildcard filter lets 99 through */
            ok = luaL_dostring(L, "B.hook_filter(190, 0x2c, true, nil)") == LUA_OK;
            isaac_w32(g + 0x2cu, 99u);
            isaac_rgon_hook_pre(190, &hc, hframe); isaac_rgon_hook_post(190, &hc, hframe);
            ok = ok && luaL_dostring(L, "return __rgon_pre_n == 4 and __rgon_post_n == 1") == LUA_OK;
            check(ok && lua_toboolean(L, -1), "rgon perf: wildcard hook_filter passes all params through");
            lua_settop(L, 0);
            ok = luaL_dostring(L, "B.hook_filter(190, nil) B.hook_post_if_kept(190, false) B.hook(190, nil, nil)") == LUA_OK;
            check(ok, "rgon perf: hook_filter / hook_post_if_kept disable and cleanup cleanly");
            isaac_rgon_on_close(L);
        }
        /* perf: isaac_lua_newindex_fast */
        {
            extern int isaac_lua_newindex_fast(lua_State *L);
            extern int isaac_lua_keys_ready(lua_State *L);
            extern void isaac_lua_keys_init(lua_State *L);
            if (!isaac_lua_keys_ready(L)) isaac_lua_keys_init(L);
            int ok_ni = luaL_dostring(L,
                "__ni_set = function() end\n"
                "local base = { __propset = { PBase = __ni_set } }\n"
                "local mt = { __propset = { PSub = __ni_set }, __parent = base }\n"
                "__ni_obj = setmetatable({}, mt)\n") == LUA_OK;
            lua_settop(L, 0);
            lua_getglobal(L, "__ni_obj"); lua_pushliteral(L, "PBase"); lua_pushinteger(L, 9);
            int f1 = isaac_lua_newindex_fast(L);
            lua_getglobal(L, "__ni_set");
            int eq1 = f1 == 1 && lua_rawequal(L, -1, -2);
            lua_settop(L, 0);
            lua_getglobal(L, "__ni_obj"); lua_pushliteral(L, "Missing"); lua_pushinteger(L, 9);
            int f2 = isaac_lua_newindex_fast(L);
            lua_settop(L, 0);
            check(ok_ni && eq1 && f2 == 0,
                  "perf lua_gcstate: isaac_lua_newindex_fast resolves inherited __propset and misses cleanly");
            luaL_dostring(L, "__ni_set = nil __ni_obj = nil __rgon_pre_n = nil __rgon_post_n = nil");
            lua_settop(L, 0);
        }

        luaL_dostring(L, "B = nil G = nil NESTVA = nil B = nil setmetatable(_G, nil)");
        lua_settop(L, 0);
        isaac_guest_free(g);
    }

    /* Round 111: luabridge's __index (0x0085cd40) as a native lua_CFunction
     * (host_lua.c lb_index_native). A class built the way luabridge builds
     * one: methods in the metatable, getters in its __propget table, the
     * base class's metatable in __parent. The lifted function is not in the
     * selftest, so the ways that end in a throw go to a stand-in here, which
     * answers "LIFTED" and counts. */
    {
        extern lua_CFunction isaac_lua_native_index(void);
        extern void isaac_lua_native_set_guest(int (*fn)(lua_State *L, uint32_t va, unsigned slot));
        extern void isaac_lua_native_set_mode(int mode);
        extern void isaac_lua_native_counts(uint32_t out[6]);
        lua_CFunction ix = isaac_lua_native_index();
        uint32_t before = isaac_lua_trampolines_used();
        LFRAME();
        LARG(0, isaac_va(L));
        LARG(1, 0x0085cd40u);
        LARG(2, 0);
        imp_lua5_3_3r__lua_pushcclosure(&lc);
        check(lua_tocfunction(L, -1) == ix && isaac_lua_trampolines_used() == before,
              "native __index: a closure the game makes of 0x0085cd40 is the native function, and takes no trampoline");
        lua_settop(L, 0);
        lua_pushcfunction(L, ix); lua_setglobal(L, "__ix");
        lua_pushcfunction(L, selftest_ix_cf); lua_setglobal(L, "__ix_cf");
        lua_pushcfunction(L, selftest_ix_getter); lua_setglobal(L, "__ix_getter");
        lua_pushcfunction(L, selftest_ix_newobj); lua_setglobal(L, "__ix_newobj");
        lua_pushcfunction(L, selftest_ix_selfptr); lua_setglobal(L, "__ix_selfptr");
        isaac_lua_native_set_mode(1);
        isaac_lua_native_set_guest(selftest_ix_lifted);
        int ok = luaL_dostring(L,
            "local base = { BaseMethod = __ix_cf, __propget = { BaseProp = __ix_getter } }\n"
            "local mt = { Method = __ix_cf, __propget = { Prop = __ix_getter, Self = __ix_selfptr, Lua = function() end }, __parent = base }\n"
            "mt.__index = __ix\n"
            "__ix_mt, __ix_base = mt, base\n"
            "__ix_obj = __ix_newobj(mt)\n") == LUA_OK;
        check(ok, "native __index: the class is built");
        g_ix_lifted = 0;
        ok = luaL_dostring(L,
            "local o = __ix_obj\n"
            "assert(o.Method == __ix_cf, 'method')\n"
            "assert(o.Prop == 'got', 'getter')\n"
            "assert(__ix_last == o, 'the getter is handed the object')\n"
            "assert(o.BaseMethod == __ix_cf, 'inherited method')\n"
            "assert(o.BaseProp == 'got', 'inherited getter')\n"
            "assert(o.Nothing == nil, 'a key no class in the chain has')\n"
            "assert(o[7] == nil, 'a number key')\n"
            "assert(select('#', __ix(o, 'Nothing')) == 1, 'one result')\n") == LUA_OK;
        if (!ok) printf("      %s\n", lua_tostring(L, -1));
        check(ok && g_ix_lifted == 0,
              "native __index: method, getter (called with the object), inherited method and getter, a missing key, all native");
        lua_settop(L, 0);
        static const struct { const char *setup, *what; } fall[] = {
            { "__ix_mt.Odd = function() end", "a Lua function where a method would be (\"not a cfunction\")" },
            { "__ix_mt.Odd = 5", "a number where a method would be" },
            { "__ix_base.__propget = nil", "a base class without a __propget table" },
            { "__ix_base.__parent = 3", "a __parent that is not a table" },
            { "__ix_mt.__propget.Odd = {}", "a getter that is not a C function" },
        };
        for (unsigned i = 0; i < sizeof fall / sizeof fall[0]; ++i) {
            luaL_dostring(L, "__ix_mt.Odd = nil __ix_mt.__propget.Odd = nil __ix_base.__propget = { BaseProp = __ix_getter } __ix_base.__parent = nil");
            lua_settop(L, 0);
            luaL_dostring(L, fall[i].setup);
            lua_settop(L, 0);
            g_ix_lifted = 0;
            ok = luaL_dostring(L, "return __ix_obj.Odd, 'end'") == LUA_OK;
            char msg[200];
            snprintf(msg, sizeof msg, "native __index: %s goes to the lifted function, the stack as it came", fall[i].what);
            check(ok && g_ix_lifted == 1 && g_ix_top == 2 && lua_gettop(L) == 2 && lua_type(L, 1) == LUA_TSTRING
                  && strcmp(lua_tostring(L, 1), "LIFTED") == 0, msg);
            lua_settop(L, 0);
        }
        luaL_dostring(L, "__ix_mt.Odd = nil __ix_mt.__propget.Odd = nil __ix_base.__propget = { BaseProp = __ix_getter } __ix_base.__parent = nil");
        lua_settop(L, 0);
        g_ix_lifted = 0;
        ok = luaL_dostring(L, "return __ix({}, 'Method')") == LUA_OK;
        check(ok && g_ix_lifted == 1, "native __index: an object without a metatable goes to the lifted function");
        lua_settop(L, 0);
        /* verify mode: the lifted answer is returned, and checked */
        uint32_t c0[6], c1[6];
        isaac_lua_native_counts(c0);
        isaac_lua_native_set_mode(2);
        isaac_lua_native_set_guest(selftest_ix_reference);
        ok = luaL_dostring(L, "local o = __ix_obj return o.Method, o.Prop, o.BaseProp, o.Nothing, o.Self") == LUA_OK;
        isaac_lua_native_counts(c1);
        check(ok && lua_gettop(L) == 5 && lua_tocfunction(L, 1) == selftest_ix_cf && lua_isstring(L, 2) && lua_isstring(L, 3)
              && lua_isnil(L, 4) && lua_type(L, 5) == LUA_TUSERDATA && c1[4] - c0[4] == 5u && c1[5] == c0[5],
              "native __index (verify): five lookups compared (a value userdata pointing into itself among them), no mismatch");
        lua_settop(L, 0);
        g_ix_ref_wrong = 1;                              /* a lifted answer that differs */
        ok = luaL_dostring(L, "return __ix_obj.Prop") == LUA_OK;
        isaac_lua_native_counts(c1);
        check(ok && c1[5] == c0[5] + 1u && lua_type(L, -1) == LUA_TSTRING && strcmp(lua_tostring(L, -1), "wrong") == 0,
              "native __index (verify): a differing lifted answer is counted, and is the one returned");
        g_ix_ref_wrong = 0;
        lua_settop(L, 0);
        isaac_lua_native_set_mode(1);
        isaac_lua_native_set_guest(NULL);
        luaL_dostring(L, "__ix, __ix_cf, __ix_getter, __ix_newobj, __ix_selfptr, __ix_mt, __ix_base, __ix_obj, __ix_last, __ix_ref = nil");
        lua_settop(L, 0);
    }

    /* Round 114: luabridge's __gc for an object whose destructor does nothing
     * (host_lua.c 1d). The two shapes are written into guest memory as the
     * image has them: a __gc of the template's shape with its key, the
     * trivial destructor in its two forms (push imm8, push imm32), and a
     * destructor that is not it. The lifted function is a stand-in that
     * counts. */
    {
        extern uint32_t isaac_lua_gc_template_key(uint32_t va);
        extern uint32_t isaac_lua_gc_trivial_dtor(uint32_t fn);
        extern void isaac_lua_gc_native_counts(uint32_t out[4]);
        extern void isaac_lua_native_set_guest(int (*fn)(lua_State *L, uint32_t va, unsigned slot));
        extern void isaac_lua_native_set_mode(int mode);
        extern uint32_t isaac_guest_alloc(uint32_t n);
        static const uint8_t gc_t[31] = { 0x55, 0x8b, 0xec, 0x8b, 0x4d, 0x08, 0x68, 0, 0, 0, 0, 0xe8, 0, 0, 0, 0,
                                          0x83, 0xc4, 0x04, 0x8b, 0xc8, 0x8b, 0x10, 0x6a, 0x00, 0xff, 0x12, 0x33, 0xc0, 0x5d, 0xc3 };
        static const uint8_t dt8[36] = { 0x55, 0x8b, 0xec, 0xf6, 0x45, 0x08, 0x01, 0x56, 0x8b, 0xf1, 0xc7, 0x06, 0xc0, 0x53, 0xb7, 0x00,
                                         0x74, 0x0b, 0x6a, 0x10, 0x56, 0xe8, 0, 0, 0, 0, 0x83, 0xc4, 0x08, 0x8b, 0xc6, 0x5e, 0x5d, 0xc2, 0x04, 0x00 };
        static const uint8_t dt32[39] = { 0x55, 0x8b, 0xec, 0xf6, 0x45, 0x08, 0x01, 0x56, 0x8b, 0xf1, 0xc7, 0x06, 0xc0, 0x53, 0xb7, 0x00,
                                          0x74, 0x0e, 0x68, 0xb0, 0x00, 0x00, 0x00, 0x56, 0xe8, 0, 0, 0, 0, 0x83, 0xc4, 0x08, 0x8b, 0xc6, 0x5e, 0x5d, 0xc2, 0x04, 0x00 };
        const uint32_t code = isaac_guest_alloc(0x100), data = isaac_guest_alloc(0x20);
        const uint32_t fgc = code, f8 = code + 0x40, f32 = code + 0x80, fbad = code + 0xc0;
        const uint32_t vt8 = data, vt32 = data + 4, vtbad = data + 8, key = data + 12, key2 = data + 16;
        uint8_t *pgc = (uint8_t *)isaac_g(fgc), *p8 = (uint8_t *)isaac_g(f8);
        memcpy(pgc, gc_t, sizeof gc_t);
        isaac_w32(fgc + 7u, key);
        isaac_w32(fgc + 12u, 0x0085c3e0u - (fgc + 16u));
        memcpy(p8, dt8, sizeof dt8);
        isaac_w32(f8 + 22u, 0x00aef15cu - (f8 + 26u));
        memcpy(isaac_g(f32), dt32, sizeof dt32);
        isaac_w32(f32 + 25u, 0x00aef15cu - (f32 + 29u));
        memcpy(isaac_g(fbad), dt8, sizeof dt8);                    /* the same body calling something else */
        isaac_w32(fbad + 22u, 0x00424540u - (fbad + 26u));
        isaac_w32(vt8, f8); isaac_w32(vt32, f32); isaac_w32(vtbad, fbad);

        check(isaac_lua_gc_template_key(fgc) == key, "__gc shape: a function of the template's shape is known, with the key it pushes");
        isaac_w32(fgc + 12u, 0x0085c590u - (fgc + 16u));
        check(isaac_lua_gc_template_key(fgc) == 0u, "__gc shape: the same bytes calling another function are not it");
        isaac_w32(fgc + 12u, 0x0085c3e0u - (fgc + 16u));
        pgc[24] = 0x01;                                            /* push 1: the deleting destructor */
        check(isaac_lua_gc_template_key(fgc) == 0u, "__gc shape: a destructor call with another flag is not it");
        pgc[24] = 0x00;
        check(isaac_lua_gc_template_key(f8) == 0u && isaac_lua_gc_template_key(0u) == 0u, "__gc shape: other code, and no address, are not it");

        check(isaac_lua_gc_trivial_dtor(f8) == 0x00b753c0u && isaac_lua_gc_trivial_dtor(f32) == 0x00b753c0u,
              "trivial destructor: both forms are known, with the vtable they store");
        check(isaac_lua_gc_trivial_dtor(fbad) == 0u, "trivial destructor: the same body calling another function is not it");
        p8[17] = 0x0c;
        check(isaac_lua_gc_trivial_dtor(f8) == 0u, "trivial destructor: a jump to somewhere else is not it");
        p8[17] = 0x0b; p8[11] = 0x46;                              /* mov [esi+disp8], ... */
        check(isaac_lua_gc_trivial_dtor(f8) == 0u, "trivial destructor: a store somewhere else is not it");
        p8[11] = 0x06; p8[3] = 0xf7;
        check(isaac_lua_gc_trivial_dtor(f8) == 0u && isaac_lua_gc_trivial_dtor(fgc) == 0u, "trivial destructor: other code is not it");
        p8[3] = 0xf6;
        check(isaac_lua_gc_trivial_dtor(f8) == 0x00b753c0u, "trivial destructor: (the body is whole again)");

        /* the class as luabridge leaves it: registry[key] = the class table, flagged with the
         * boolean at 0x00c7f4b8, its "__const" table flagged too, both with the __gc */
        LFRAME();
        LARG(0, isaac_va(L));
        LARG(1, fgc);
        LARG(2, 0);
        imp_lua5_3_3r__lua_pushcclosure(&lc);
        lua_setglobal(L, "__gcn_gc");
        lua_newtable(L);                                           /* class */
        lua_newtable(L);                                           /* const */
        for (int i = -2; i <= -1; ++i) {
            lua_pushboolean(L, 1); lua_rawsetp(L, i - 1, isaac_g(0x00c7f4b8u));
            lua_getglobal(L, "__gcn_gc"); lua_setfield(L, i - 1, "__gc");
        }
        lua_pushvalue(L, -1); lua_setfield(L, -3, "__const");
        lua_setglobal(L, "__gcn_const");
        lua_pushvalue(L, -1); lua_rawsetp(L, LUA_REGISTRYINDEX, isaac_g(key));
        lua_setglobal(L, "__gcn_class");
        lua_newtable(L);                                           /* another class: flagged, its own key */
        lua_pushboolean(L, 1); lua_rawsetp(L, -2, isaac_g(0x00c7f4b8u));
        lua_pushvalue(L, -1); lua_rawsetp(L, LUA_REGISTRYINDEX, isaac_g(key2));
        lua_setglobal(L, "__gcn_other");
        lua_pushcfunction(L, selftest_gcn_new); lua_setglobal(L, "__gcn_new");
        lua_pushcfunction(L, selftest_gcn_vt); lua_setglobal(L, "__gcn_vt");
        lua_pushinteger(L, (lua_Integer)vt8); lua_setglobal(L, "__gcn_vt8");
        lua_pushinteger(L, (lua_Integer)vt32); lua_setglobal(L, "__gcn_vt32");
        lua_pushinteger(L, (lua_Integer)vtbad); lua_setglobal(L, "__gcn_vtbad");
        isaac_lua_native_set_mode(1);
        isaac_lua_native_set_guest(selftest_gcn_guest);
        lua_gc(L, LUA_GCSTOP, 0);                                  /* only the collections asked for here finalize */
        uint32_t n0[4], n1[4];
        g_gcn_calls = 0; g_gcn_store = 0;

        isaac_lua_gc_native_counts(n0);
        int ok = luaL_dostring(L, "__gcn_a = __gcn_new(__gcn_class, __gcn_vt8) __gcn_gc(__gcn_a) return __gcn_vt(__gcn_a)") == LUA_OK;
        isaac_lua_gc_native_counts(n1);
        check(ok && lua_tointeger(L, -1) == 0x00b753c0 && n1[0] == n0[0] + 1u && n1[1] == n0[1] && g_gcn_calls == 0u,
              "native __gc: an object of the class with the trivial destructor gets its one store, and the game is not called");
        lua_settop(L, 0);
        isaac_lua_gc_native_counts(n0);
        ok = luaL_dostring(L, "local a = __gcn_new(__gcn_const, __gcn_vt32) __gcn_gc(a) return __gcn_vt(a)") == LUA_OK;
        isaac_lua_gc_native_counts(n1);
        check(ok && lua_tointeger(L, -1) == 0x00b753c0 && n1[0] == n0[0] + 1u && g_gcn_calls == 0u,
              "native __gc: so does one with the class's const table, and the destructor's other form");
        lua_settop(L, 0);

        isaac_lua_gc_native_counts(n0);
        ok = luaL_dostring(L, "local a = __gcn_new(__gcn_class, __gcn_vtbad) __gcn_gc(a) return __gcn_vt(a)") == LUA_OK;
        isaac_lua_gc_native_counts(n1);
        check(ok && lua_tointeger(L, -1) == (lua_Integer)vtbad && n1[0] == n0[0] && n1[1] == n0[1] + 1u && g_gcn_calls == 1u
              && g_gcn_va == fgc && g_gcn_top == 1,
              "native __gc: another destructor runs in the game (the lifted __gc, the object alone on the stack), and nothing is stored");
        lua_settop(L, 0);
        g_gcn_calls = 0;
        isaac_lua_gc_native_counts(n0);
        ok = luaL_dostring(L, "local a = __gcn_new(__gcn_other, __gcn_vt8) __gcn_gc(a) local b = __gcn_new({}, __gcn_vt8) __gcn_gc(b) "
                              "__gcn_gc(5) __gcn_gc({}) return __gcn_vt(a), __gcn_vt(b)") == LUA_OK;
        isaac_lua_gc_native_counts(n1);
        check(ok && lua_tointeger(L, -2) == (lua_Integer)vt8 && lua_tointeger(L, -1) == (lua_Integer)vt8
              && n1[0] == n0[0] && n1[1] == n0[1] + 4u && g_gcn_calls == 4u && g_gcn_top == 1,
              "native __gc: an object of another class, one with an unflagged metatable, a number and a table all go to the game (it raises its own error)");
        lua_settop(L, 0);

        /* the collector's own calls */
        luaL_dostring(L, "__gcn_a = nil collectgarbage() collectgarbage()");
        g_gcn_calls = 0;
        isaac_lua_gc_native_counts(n0);
        ok = luaL_dostring(L, "for i = 1, 100 do __gcn_new(__gcn_class, i % 2 == 0 and __gcn_vt8 or __gcn_vt32) end "
                              "for i = 1, 7 do __gcn_new(__gcn_class, __gcn_vtbad) end collectgarbage() collectgarbage()") == LUA_OK;
        isaac_lua_gc_native_counts(n1);
        check(ok && n1[0] == n0[0] + 100u && n1[1] == n0[1] + 7u && g_gcn_calls == 7u,
              "native __gc: a collection finalizes 100 trivial objects natively and 7 others in the game");

        /* 1e: set by the game on a trivial object, a class table's __gc never runs */
        {
            extern void isaac_lua_nofin_set(int on);
            extern void isaac_lua_nofin_counts(uint32_t out[2]);
            uint32_t f0[2], f1[2];
            lua_pushcfunction(L, selftest_gcn_newgame); lua_setglobal(L, "__gcn_newg");
            isaac_lua_nofin_set(1);
            /* a table with the class's __gc that is not the class (nor its const table) */
            luaL_dostring(L, "__gcn_other.__gc = __gcn_gc collectgarbage() collectgarbage()");
            g_gcn_calls = 0;
            isaac_lua_nofin_counts(f0); isaac_lua_gc_native_counts(n0);
            ok = luaL_dostring(L, "__gcn_newg(__gcn_other, __gcn_vt8) collectgarbage() collectgarbage()") == LUA_OK;
            isaac_lua_nofin_counts(f1); isaac_lua_gc_native_counts(n1);
            check(ok && f1[0] == f0[0] && f1[1] == f0[1] + 1u && n1[0] == n0[0] && n1[1] == n0[1] + 1u && g_gcn_calls == 1u,
                  "no-finalizer: a table that only borrows a class's __gc keeps the mark, and its object is finalized in the game");
            g_gcn_calls = 0;
            isaac_lua_nofin_counts(f0); isaac_lua_gc_native_counts(n0);
            ok = luaL_dostring(L, "local a = __gcn_newg(__gcn_class, __gcn_vt8) local b = __gcn_newg(__gcn_const, __gcn_vt32) "
                                  "local same = getmetatable(a) == __gcn_class and getmetatable(b) == __gcn_const a, b = nil, nil "
                                  "for i = 1, 50 do __gcn_newg(__gcn_class, i % 2 == 0 and __gcn_vt8 or __gcn_vt32) end "
                                  "for i = 1, 3 do __gcn_newg(__gcn_class, __gcn_vtbad) end "
                                  "__gcn_newg({}, __gcn_vt8) "
                                  "collectgarbage() collectgarbage() return same") == LUA_OK;
            isaac_lua_nofin_counts(f1); isaac_lua_gc_native_counts(n1);
            check(ok && lua_toboolean(L, -1) && f1[0] == f0[0] + 52u && f1[1] == f0[1] + 4u,
                  "no-finalizer: 52 trivial objects get the class table (or its const table) unmarked; 3 of another destructor and one with a plain table are set as Lua sets them");
            check(n1[0] == n0[0] && n1[1] == n0[1] + 3u && g_gcn_calls == 3u,
                  "no-finalizer: the collection calls no __gc for the 52, and the game's for the 3");
            lua_settop(L, 0);
            isaac_lua_nofin_set(0);
            g_gcn_calls = 0;
            isaac_lua_nofin_counts(f0); isaac_lua_gc_native_counts(n0);
            ok = luaL_dostring(L, "__gcn_newg(__gcn_class, __gcn_vt8) collectgarbage() collectgarbage()") == LUA_OK;
            isaac_lua_nofin_counts(f1); isaac_lua_gc_native_counts(n1);
            check(ok && f1[0] == f0[0] && n1[0] == n0[0] + 1u && g_gcn_calls == 0u,
                  "no-finalizer (off): the object is marked as Lua marks it, and finalized natively");
            isaac_lua_nofin_set(1);
            isaac_lua_native_set_mode(0);
            isaac_lua_nofin_counts(f0);
            ok = luaL_dostring(L, "__gcn_newg(__gcn_class, __gcn_vt8) collectgarbage() collectgarbage()") == LUA_OK;
            isaac_lua_nofin_counts(f1);
            check(ok && f1[0] == f0[0] && g_gcn_calls == 1u,
                  "no-finalizer: with the lifted __gc asked for (mode 0) nothing is left unmarked");
            isaac_lua_native_set_mode(1);
            isaac_lua_nofin_set(-1);
            luaL_dostring(L, "__gcn_newg = nil __gcn_other.__gc = nil");
        }

        /* the lifted function only (ISAAC_LUA_NATIVE=0), and both compared (=2) */
        isaac_lua_native_set_mode(0);
        g_gcn_calls = 0;
        isaac_lua_gc_native_counts(n0);
        ok = luaL_dostring(L, "local a = __gcn_new(__gcn_class, __gcn_vt8) __gcn_gc(a) return __gcn_vt(a)") == LUA_OK;
        isaac_lua_gc_native_counts(n1);
        check(ok && lua_tointeger(L, -1) == (lua_Integer)vt8 && n1[0] == n0[0] && n1[1] == n0[1] + 1u && g_gcn_calls == 1u,
              "native __gc (mode 0): everything goes to the game");
        lua_settop(L, 0);
        isaac_lua_native_set_mode(2);
        g_gcn_store = 0x00b753c0u;                                 /* the stand-in does what the lifted destructor does */
        isaac_lua_gc_native_counts(n0);
        ok = luaL_dostring(L, "local a = __gcn_new(__gcn_class, __gcn_vt8) __gcn_gc(a)") == LUA_OK;
        isaac_lua_gc_native_counts(n1);
        check(ok && n1[2] == n0[2] + 1u && n1[3] == n0[3], "native __gc (verify): the lifted function's store is the one expected");
        g_gcn_store = 0;                                           /* a lifted destructor that stored nothing */
        ok = luaL_dostring(L, "local a = __gcn_new(__gcn_class, __gcn_vt8) __gcn_gc(a)") == LUA_OK;
        isaac_lua_gc_native_counts(n0);
        check(ok && n0[2] == n1[2] + 1u && n0[3] == n1[3] + 1u, "native __gc (verify): a lifted function that left another vtable is counted");
        g_gcn_store = 0x00b753c0u;
        luaL_dostring(L, "collectgarbage() collectgarbage()");     /* what is left is finalized in verify mode, by a stand-in that stores */
        isaac_lua_native_set_mode(1);

        /* Round 121: luabridge's class check (0x0085c590) answered natively
         * when the answer is yes (host_lua.c 1f). The classes above, plus one
         * derived from __gcn_class (with its const table) and one derived
         * from that. */
        {
            extern int isaac_lua_getclass_native(lua_State *L, int index, uint32_t key, int may_be_const, uint32_t *ud);
            extern int isaac_lua_getclass(CpuState *restrict cpu);
            extern void isaac_lua_getclass_verify(const CpuState *cpu);
            extern void isaac_lua_getclass_counts(uint32_t out[4]);
            luaL_dostring(L, "__gcl_dc = { __parent = __gcn_const } __gcl_d = { __parent = __gcn_class, __const = __gcl_dc } "
                             "__gcl_d2 = { __parent = __gcl_d, __const = {} } __gcl_plain = {} __gcl_odd = { __parent = 3, __const = {} }");
            static const char *const flagged[] = { "__gcl_dc", "__gcl_d", "__gcl_d2", "__gcl_odd" };
            for (unsigned i = 0; i < 4; ++i) {
                lua_getglobal(L, flagged[i]); lua_pushboolean(L, 1); lua_rawsetp(L, -2, isaac_g(0x00c7f4b8u)); lua_pop(L, 1);
            }
#  define GCL_OBJ(mt) (lua_settop(L, 0), lua_getglobal(L, "__gcn_new"), lua_getglobal(L, (mt)), lua_getglobal(L, "__gcn_vt8"), lua_call(L, 2, 1))
#  define GCL_YES(may) (ud = 0u, isaac_lua_getclass_native(L, 1, key, (may), &ud) == 1 && ud == isaac_va(lua_touserdata(L, 1)) && lua_gettop(L) == 1)
#  define GCL_NO(k, may) (ud = 0x77u, isaac_lua_getclass_native(L, 1, (k), (may), &ud) == 0 && ud == 0x77u && lua_gettop(L) == 1)
            uint32_t ud = 0;
            GCL_OBJ("__gcn_class");
            check(GCL_YES(0) && GCL_YES(1), "class check: an object of the class is one, whether const objects may pass or not; the stack is as it came");
            check(isaac_lua_getclass_native(L, -1, key, 1, &ud) == 0 && isaac_lua_getclass_native(L, 0, key, 1, &ud) == 0
                  && isaac_lua_getclass_native(L, 2, key, 1, &ud) == 0 && lua_gettop(L) == 1,
                  "class check: an index that is not a plain one within the stack is left to the game");
            GCL_OBJ("__gcn_const");
            check(GCL_YES(1), "class check: a const object passes where const objects may");
            check(GCL_NO(key, 0), "class check: a const object where none may be is left to the game (it raises 'cannot be const')");
            GCL_OBJ("__gcl_d");
            check(GCL_YES(0), "class check: an object of a derived class is one of its base");
            GCL_OBJ("__gcl_d2");
            check(GCL_YES(0), "class check: so is one of a class derived from that");
            GCL_OBJ("__gcl_dc");
            check(GCL_YES(1) && GCL_NO(key, 0), "class check: a const object of a derived class, as a const object of the base");
            GCL_OBJ("__gcn_other");
            check(GCL_NO(key, 1), "class check: an object of another class is left to the game");
            GCL_OBJ("__gcn_class");
            check(GCL_NO(key2, 1), "class check: and an object of this class is not one of the other");
            GCL_OBJ("__gcl_plain");
            check(GCL_NO(key, 1), "class check: a userdata whose metatable is not one of luabridge's is left to the game");
            GCL_OBJ("__gcl_odd");
            check(GCL_NO(key, 1), "class check: a __parent that is not a table ends the walk without a fault");
            lua_settop(L, 0); lua_newuserdata(L, 8);
            check(GCL_NO(key, 1), "class check: a userdata with no metatable is left to the game");
            lua_settop(L, 0); lua_newtable(L);
            check(GCL_NO(key, 1), "class check: a table is left to the game");
            lua_settop(L, 0); lua_pushinteger(L, 5);
            check(GCL_NO(key, 1), "class check: a number is left to the game");
            GCL_OBJ("__gcn_class");
            check(GCL_NO(scratch, 1) && GCL_NO(0u, 1), "class check: a key with no class behind it, and no key, are left to the game");
            /* a metatable that names the class as its parent but is not one of luabridge's */
            luaL_dostring(L, "__gcl_fake = { __parent = __gcn_class, __const = {} }");
            GCL_OBJ("__gcl_fake");
            check(GCL_NO(key, 1), "class check: a metatable without luabridge's mark is not a class, whatever its __parent says");
            /* a table that was given the class's metatable is not an object */
            lua_settop(L, 0);
            luaL_dostring(L, "return setmetatable({}, __gcl_d)");
            check(lua_istable(L, 1) && GCL_NO(key, 1), "class check: a table with a class's metatable is left to the game (it is not a userdata)");
            /* a negative index: with an object of another class under an object
             * of this one, -2 is the other object now and this one after a push */
            GCL_OBJ("__gcn_other");
            lua_getglobal(L, "__gcn_new"); lua_getglobal(L, "__gcn_class"); lua_getglobal(L, "__gcn_vt8"); lua_call(L, 2, 1);
            ud = 0x77u;
            check(lua_gettop(L) == 2 && isaac_lua_getclass_native(L, -2, key, 1, &ud) == 0 && ud == 0x77u && lua_gettop(L) == 2
                  && isaac_lua_getclass_native(L, 2, key, 1, &ud) == 1 && ud == isaac_va(lua_touserdata(L, 2)),
                  "class check: a negative index is left to the game; the plain index of the same object is answered");
            luaL_dostring(L, "__gcl_fake = nil");

            /* Registry references may grow the array and relocate lightuserdata keys. */
            {
                extern int isaac_lua_index_static_fast(lua_State *L, lua_CFunction *getter_fn, void **getter_uv0);
                GCL_OBJ("__gcl_d2");
                check(GCL_YES(0) && GCL_YES(0), "class check cache: repeated positive check hits cleanly");
                lua_gc(L, LUA_GCSTOP, 0);
                uint32_t epoch = isaac_lua_cache_epoch();
                int refs[256];
                for (int j = 0; j < 256; ++j) {
                    lua_pushinteger(L, j);
                    refs[j] = luaL_ref(L, LUA_REGISTRYINDEX);
                }
                for (int j = 255; j >= 0; --j) luaL_unref(L, LUA_REGISTRYINDEX, refs[j]);
                check(isaac_lua_cache_epoch() == epoch && GCL_YES(0),
                      "class check cache: registry growth and 256 ref/unref pairs preserve the epoch");
                lua_pushlightuserdata(L, isaac_g(key));
                lua_getglobal(L, "__gcn_class");
                lua_rawset(L, LUA_REGISTRYINDEX);
                check(isaac_lua_cache_epoch() == epoch + 1u && GCL_YES(0),
                      "class check cache: raw registry lightuserdata write invalidates once");
                luaL_dostring(L, "__gcl_d2.__parent = __gcl_plain");
                check(GCL_NO(key, 0), "class check cache: invalidate reflects __parent mutation");
                luaL_dostring(L, "__gcl_d2.__parent = __gcl_d");
                check(GCL_YES(0), "class check cache: re-matches after restoring __parent");
                lua_gc(L, LUA_GCRESTART, 0);

                /* static __index (0x0085c810): returns non-cfunction values directly, getters, parent, nil */
                lua_settop(L, 0);
                lua_pushcfunction(L, selftest_ix_getter);
                lua_setglobal(L, "__six_getter");
                luaL_dostring(L,
                    "local base = { BaseVal = 42, __propget = { BaseGet = __six_getter } }\n"
                    "local mt = { ConstNum = 99, __propget = { OwnGet = __six_getter }, __parent = base }\n"
                    "__six_obj = setmetatable({}, mt)");
                lua_getglobal(L, "__six_obj");
                lua_pushliteral(L, "ConstNum");
                int k1 = isaac_lua_index_static_fast(L, NULL, NULL);
                int ok_v1 = (k1 == 0 && lua_isinteger(L, -1) && lua_tointeger(L, -1) == 99);
                lua_pop(L, 2);
                lua_pushliteral(L, "BaseVal");
                int k2 = isaac_lua_index_static_fast(L, NULL, NULL);
                int ok_v2 = (k2 == 0 && lua_isinteger(L, -1) && lua_tointeger(L, -1) == 42);
                lua_pop(L, 2);
                lua_pushliteral(L, "OwnGet");
                lua_CFunction gfn = NULL;
                int k3 = isaac_lua_index_static_fast(L, &gfn, NULL);
                int ok_v3 = (k3 == 1 && gfn == selftest_ix_getter);
                lua_pop(L, 2);
                lua_pushliteral(L, "MissingKey");
                int k4 = isaac_lua_index_static_fast(L, NULL, NULL);
                int ok_v4 = (k4 == 2 && lua_isnil(L, -1));
                lua_settop(L, 0);
                luaL_dostring(L, "__six_obj, __six_getter = nil");
                check(ok_v1 && ok_v2 && ok_v3 && ok_v4,
                      "static __index fast (0x0085c810): direct non-cfunction, parent walk, __propget getter, and nil");
            }

            /* the entry the lifted callers reach: registers and stack in, EAX and a plain ret out */
            CpuState gc;
            uint32_t g0[4], g1[4];
#  define GCL_CPU(maybyte) do { memset(&gc, 0, sizeof gc); gc.ECX = isaac_va(L); gc.EDX = 1u; gc.EAX = 0xAAAAAAAAu; \
                gc.ESP = ISAAC_STACK_TOP_VA - 0x2000u; isaac_w32(gc.ESP, 0x00401234u); isaac_w32(gc.ESP + 4u, key); isaac_w32(gc.ESP + 8u, (maybyte)); } while (0)
            GCL_OBJ("__gcn_const");
            const uint32_t want = isaac_va(lua_touserdata(L, 1));
            isaac_lua_getclass_counts(g0);
            GCL_CPU(0xFFFFFF01u);
            int ra = isaac_lua_getclass(&gc);
            isaac_lua_getclass_counts(g1);
            check(ra == 1 && gc.EAX == want && gc.EIP == 0x00401234u && gc.ESP == ISAAC_STACK_TOP_VA - 0x2000u + 4u && g1[0] == g0[0] + 1u && g1[1] == g0[1],
                  "class check (entry): answered: EAX is the userdata, the return address is taken and only it is popped");
            GCL_CPU(0x00000100u);                                  /* the flag is a byte: 0x100 is 'may not be const' */
            ra = isaac_lua_getclass(&gc);
            isaac_lua_getclass_counts(g0);
            check(ra == 0 && gc.EAX == 0xAAAAAAAAu && gc.EIP == 0u && gc.ESP == ISAAC_STACK_TOP_VA - 0x2000u && g0[1] == g1[1] + 1u && g0[0] == g1[0],
                  "class check (entry): the 'may be const' flag is its low byte only; left to the game, the registers are untouched");
            /* while the check's Lua calls run, the caller's guest ESP is on record, as under an
             * import shim: a finalizer the collector runs then is placed below it (host_lua.c 1b) */
            {
                extern void isaac_lua_getclass_set_probe(void (*fn)(void));
                extern uint32_t isaac_lua_nest_probe(unsigned *shims, unsigned *calls);
                unsigned sh0 = 0, sh1 = 0;
                const uint32_t before = isaac_lua_nest_probe(&sh0, NULL);
                g_gcl_probe_esp = 0u; g_gcl_probe_shims = 0u;
                isaac_lua_getclass_set_probe(selftest_gcl_probe);
                GCL_CPU(1u);
                ra = isaac_lua_getclass(&gc);
                isaac_lua_getclass_set_probe(NULL);
                const uint32_t after = isaac_lua_nest_probe(&sh1, NULL);
                check(ra == 1 && g_gcl_probe_esp == ISAAC_STACK_TOP_VA - 0x2000u && g_gcl_probe_shims == sh0 + 1u && sh1 == sh0 && after == before,
                      "class check (entry): the caller's guest ESP is on record while the check runs, and is dropped after it");
                isaac_lua_getclass_counts(g0);
            }
            isaac_lua_native_set_mode(0);
            GCL_CPU(1u);
            check(isaac_lua_getclass(&gc) == 0 && gc.EAX == 0xAAAAAAAAu && (isaac_lua_getclass_counts(g1), g1[0] == g0[0] && g1[1] == g0[1]),
                  "class check (mode 0): the lifted function is asked for everything");
            isaac_lua_native_set_mode(2);
            /* the lifted function's side is played here: it returns with a plain ret (ESP + 4) and its answer in EAX */
            const uint32_t e0 = ISAAC_STACK_TOP_VA - 0x2000u;
#  define GCL_LIFTED(esp_in, answer) do { gc.ESP = (esp_in) + 4u; gc.EAX = (answer); isaac_lua_getclass_verify(&gc); } while (0)
            GCL_CPU(1u);
            ra = isaac_lua_getclass(&gc);
            GCL_LIFTED(e0, want);
            isaac_lua_getclass_counts(g1);
            check(ra == 2 && g1[0] == g0[0] + 1u && g1[2] == g0[2] && g1[3] == g0[3], "class check (verify): the lifted function's answer is the native one: no mismatch");
            GCL_CPU(1u);
            ra = isaac_lua_getclass(&gc);
            GCL_LIFTED(e0, want + 8u);                              /* a lifted function that answered something else */
            isaac_lua_getclass_counts(g0);
            check(ra == 2 && g0[2] == g1[2] + 1u && g0[3] == g1[3], "class check (verify): another answer from the lifted function is counted");
            GCL_CPU(1u);
            ra = isaac_lua_getclass(&gc);                           /* ... and one that never came back (a Lua error unwound it) */
            GCL_CPU(1u);
            int rb = isaac_lua_getclass(&gc);
            GCL_LIFTED(e0, want);
            isaac_lua_getclass_counts(g1);
            check(ra == 2 && rb == 2 && g1[3] == g0[3] + 1u && g1[2] == g0[2] && g1[0] == g0[0] + 1u,
                  "class check (verify): a lifted run that did not return is counted as that, at the next call from that depth, and is not a mismatch");
            /* a check inside another's lifted run (a finalizer run by one of its Lua calls): both are compared, nothing is miscounted */
            GCL_CPU(1u);
            ra = isaac_lua_getclass(&gc);
            GCL_CPU(1u); gc.ESP = e0 - 0x100u; isaac_w32(gc.ESP, 0x00401234u); isaac_w32(gc.ESP + 4u, key); isaac_w32(gc.ESP + 8u, 1u);
            rb = isaac_lua_getclass(&gc);
            GCL_LIFTED(e0 - 0x100u, want);
            GCL_LIFTED(e0, want);
            isaac_lua_getclass_counts(g0);
            check(ra == 2 && rb == 2 && g0[0] == g1[0] + 2u && g0[2] == g1[2] && g0[3] == g1[3],
                  "class check (verify): a check made inside another's lifted run, and the outer one after it, are both compared");
            /* the inner one unwound, the outer one returning */
            GCL_CPU(1u);
            ra = isaac_lua_getclass(&gc);
            GCL_CPU(1u); gc.ESP = e0 - 0x100u; isaac_w32(gc.ESP, 0x00401234u); isaac_w32(gc.ESP + 4u, key); isaac_w32(gc.ESP + 8u, 1u);
            rb = isaac_lua_getclass(&gc);
            GCL_LIFTED(e0, want + 8u);
            isaac_lua_getclass_counts(g1);
            check(ra == 2 && rb == 2 && g1[3] == g0[3] + 1u && g1[2] == g0[2] + 1u && g1[0] == g0[0] + 1u,
                  "class check (verify): an inner run that did not return is counted when the outer one does, whose own answer is still compared");
            /* a return nobody waits for is not compared */
            GCL_LIFTED(e0, want);
            isaac_lua_getclass_counts(g0);
            check(g0[0] == g1[0] && g0[2] == g1[2] && g0[3] == g1[3], "class check (verify): a return that was not awaited is nothing");
            /* ... also a deeper one while an outer call is awaited: the outer one stays awaited and is compared when it returns */
            GCL_CPU(1u);
            ra = isaac_lua_getclass(&gc);
            GCL_LIFTED(e0 - 0x200u, want + 8u);
            isaac_lua_getclass_counts(g1);
            GCL_LIFTED(e0, want);
            isaac_lua_getclass_counts(g0);
            check(ra == 2 && g1[0] == g0[0] - 1u && g1[2] == g0[2] && g0[3] == g1[3],
                  "class check (verify): a deeper return nobody awaited leaves the outer call awaited, and it is compared when it returns");
            /* 32 calls awaited inside one another are kept track of; the 33rd is left to the lifted function, uncompared */
            {
                int all2 = 1, r33;
                for (unsigned d = 0; d < 32u; ++d) {
                    GCL_CPU(1u); gc.ESP = e0 - 0x40u * d; isaac_w32(gc.ESP, 0x00401234u); isaac_w32(gc.ESP + 4u, key); isaac_w32(gc.ESP + 8u, 1u);
                    all2 &= isaac_lua_getclass(&gc) == 2;
                }
                GCL_CPU(1u); gc.ESP = e0 - 0x40u * 32u; isaac_w32(gc.ESP, 0x00401234u); isaac_w32(gc.ESP + 4u, key); isaac_w32(gc.ESP + 8u, 1u);
                r33 = isaac_lua_getclass(&gc);
                isaac_lua_getclass_counts(g1);
                for (unsigned d = 32u; d-- > 0u; ) GCL_LIFTED(e0 - 0x40u * d, want);
                isaac_lua_getclass_counts(g0);
                check(all2 && r33 == 0 && g0[0] == g1[0] + 32u && g0[2] == g1[2] && g0[3] == g1[3],
                      "class check (verify): 32 nested calls are awaited and compared; a 33rd is left to the lifted function alone");
            }
#  undef GCL_LIFTED
            isaac_lua_native_set_mode(1);
            lua_settop(L, 0);
            luaL_dostring(L, "__gcl_dc, __gcl_d, __gcl_d2, __gcl_plain, __gcl_odd = nil");
#  undef GCL_OBJ
#  undef GCL_YES
#  undef GCL_NO
#  undef GCL_CPU
        }
        luaL_dostring(L, "__gcn_gc, __gcn_class, __gcn_const, __gcn_other, __gcn_new, __gcn_vt, __gcn_vt8, __gcn_vt32, __gcn_vtbad, __gcn_a = nil collectgarbage()");
        lua_pushnil(L); lua_rawsetp(L, LUA_REGISTRYINDEX, isaac_g(key));
        lua_pushnil(L); lua_rawsetp(L, LUA_REGISTRYINDEX, isaac_g(key2));
        isaac_lua_native_set_guest(NULL);
        g_gcn_store = 0;
        lua_gc(L, LUA_GCRESTART, 0);
        lua_settop(L, 0);
    }

    /* Round 113: a collector step the game asks for between two cycles waits
     * for the heap to grow (host_lua.c isaac_lua_gc). First the decision,
     * then the wrapper on this state with Lua's own collector stopped, so
     * only the steps made here collect. */
    {
        extern int isaac_lua_gc_defer(int count_kb, int base_kb, int in_cycle, int pct);
        extern int isaac_lua_gc(lua_State *L, int what, int data);
        extern void isaac_lua_gc_set_pct(int pct);
        extern void isaac_lua_gc_counts(uint32_t out[4]);
        extern int isaac_lua_gc_paused(lua_State *L);
        extern int isaac_lua_gc_step_kb(int asked, int count_kb, int base_kb, int grew_kb, int pct);
        extern int isaac_lua_gc_last_step(void);
        extern void isaac_lua_gc_set_budget(double ms);
        extern int isaac_lua_gc_last_slices(void);
        uint32_t g0[4], g1[4];
        check(isaac_lua_gc_defer(1000, 1000, 0, 25) == 1 && isaac_lua_gc_defer(1249, 1000, 0, 25) == 1,
              "gc defer: a step between cycles waits while the heap has grown by less than pct");
        check(isaac_lua_gc_defer(1250, 1000, 0, 25) == 0 && isaac_lua_gc_defer(5000, 1000, 0, 25) == 0,
              "gc defer: at pct of growth the step is made");
        check(isaac_lua_gc_defer(1000, 1000, 1, 25) == 0, "gc defer: a step inside a cycle is always made");
        check(isaac_lua_gc_defer(1000, 1000, 0, 0) == 0 && isaac_lua_gc_defer(1000, 0, 0, 25) == 0,
              "gc defer: off (pct 0), and before any cycle has ended, every step is made");
        check(isaac_lua_gc_defer(1000000 + 32767, 1000000, 0, 25) == 1 && isaac_lua_gc_defer(1000000 + 32768, 1000000, 0, 25) == 0,
              "gc defer: the growth waited for is at most 32 MB");
        check(isaac_lua_gc_defer(0x7fffffff, 0x7ffffff0, 0, 400) == 1,
              "gc defer: sizes near INT_MAX do not wrap");

        check(isaac_lua_gc_step_kb(10000, 130000, 128000, 0, 25) == 1000,
              "gc step: inside the allowance a step is a 128th of the heap");
        check(isaac_lua_gc_step_kb(10000, 130000, 128000, 500, 25) == 2500 && isaac_lua_gc_step_kb(10000, 130000, 128000, -500, 25) == 1000,
              "gc step: plus three times the heap's growth since the last pass (a shrink adds nothing)");
        check(isaac_lua_gc_step_kb(10000, 1300, 1280, 0, 25) == 64 && isaac_lua_gc_step_kb(50, 130000, 128000, 0, 25) == 50
              && isaac_lua_gc_step_kb(10000, 130000, 128000, 5000, 25) == 10000,
              "gc step: never under 64 KB, never over what the game asked");
        check(isaac_lua_gc_step_kb(10000, 128000 + 63999, 128000, 0, 25) == 1000 && isaac_lua_gc_step_kb(10000, 128000 + 64000, 128000, 0, 25) == 10000,
              "gc step: a heap past twice the allowance is stepped as the game asks");
        check(isaac_lua_gc_step_kb(10000, 130000, 128000, 0, 0) == 10000 && isaac_lua_gc_step_kb(10000, 130000, 0, 0, 25) == 10000,
              "gc step: off (pct 0), and before any cycle has ended, a step is as asked");

        lua_gc(L, LUA_GCSTOP, 0);
        isaac_lua_gc_set_budget(1e9);                      /* the amount decides here, not the clock */
        luaL_dostring(L, "__gc_live = {} for i = 1, 4000 do __gc_live[i] = { i } end");
        lua_gc(L, LUA_GCCOLLECT, 0);                       /* asked of Lua itself: the collector is between cycles */
        isaac_lua_gc_set_pct(25);
        isaac_lua_gc_counts(g0);
        int r0 = isaac_lua_gc(L, LUA_GCSTEP, 10000);
        isaac_lua_gc_counts(g1);
        int base = (int)g1[3];
        check(isaac_lua_gc_paused(L) && r0 == 0 && g1[0] == g0[0] + 1u && g1[1] == g0[1] + 1u && g1[2] == g0[2] + 1u
              && base > 0 && base == lua_gc(L, LUA_GCCOUNT, 0),
              "gc: the first step finds the collector between cycles, keeps the heap's size and waits");
        isaac_lua_gc_counts(g0);
        int kept = 0;
        for (int i = 0; i < 20; ++i) kept += isaac_lua_gc(L, LUA_GCSTEP, 10000);
        isaac_lua_gc_counts(g1);
        check(kept == 0 && g1[1] == g0[1] + 20u && g1[2] == g0[2] && lua_gc(L, LUA_GCCOUNT, 0) == base,
              "gc: with no growth since the cycle, twenty steps of 10,000 are all deferred");
        /* garbage worth more than a quarter of the heap */
        luaL_dostring(L, "for i = 1, 100000 do local t = { i, i } end");
        int grown = lua_gc(L, LUA_GCCOUNT, 0);
        check(grown - base >= base / 4, "gc: (the test's garbage is more than a quarter of the heap)");
        isaac_lua_gc_counts(g0);
        int ended = 0, steps = 0;
        while (!ended && steps < 10000) { ended = isaac_lua_gc(L, LUA_GCSTEP, 10000); ++steps; }
        isaac_lua_gc_counts(g1);
        int after = lua_gc(L, LUA_GCCOUNT, 0);
        check(ended == 1 && g1[1] == g0[1] && g1[2] == g0[2] + 1u && (int)g1[3] == after && after < base + (grown - base) / 4,
              "gc: past pct of growth the steps are made until the cycle ends, and the garbage is gone");
        check(isaac_lua_gc(L, LUA_GCSTEP, 10000) == 0 && (isaac_lua_gc_counts(g0), g0[1] == g1[1] + 1u),
              "gc: the step after that cycle is deferred again");

        /* a cycle the game's steps began and someone else ended (Lua's own
         * steps do, at an allocation; here a full collection asked of Lua
         * itself): the next step must see it ended, and wait */
        luaL_dostring(L, "for i = 1, 100000 do local t = { i, i } end");
        steps = 0;
        while (isaac_lua_gc_paused(L) && steps < 200000) { isaac_lua_gc(L, LUA_GCSTEP, 1); ++steps; }
        check(!isaac_lua_gc_paused(L), "gc: (small steps past pct of growth begin a cycle and leave it unfinished)");
        lua_gc(L, LUA_GCCOLLECT, 0);
        luaL_dostring(L, "for i = 1, 100 do local t = { i } end");
        isaac_lua_gc_counts(g0);
        int r1 = isaac_lua_gc(L, LUA_GCSTEP, 10000);
        isaac_lua_gc_counts(g1);
        check(r1 == 0 && g1[1] == g0[1] + 1u && g1[2] == g0[2] + 1u && (int)g1[3] <= lua_gc(L, LUA_GCCOUNT, 0),
              "gc: a cycle that someone else ended is seen as ended, and the next step waits");

        /* a cycle someone else began while the game's steps were waiting: it
         * is stepped as the game asks */
        steps = 0;
        while (isaac_lua_gc_paused(L) && steps < 200000) { lua_gc(L, LUA_GCSTEP, 1); ++steps; }
        check(!isaac_lua_gc_paused(L), "gc: (steps asked of Lua itself begin a cycle)");
        isaac_lua_gc_counts(g0);
        ended = 0; steps = 0;
        while (!ended && steps < 10000) { ended = isaac_lua_gc(L, LUA_GCSTEP, 10000); ++steps; }
        isaac_lua_gc_counts(g1);
        check(ended == 1 && g1[1] == g0[1] && g1[2] == g0[2] + 1u && isaac_lua_gc_paused(L),
              "gc: a cycle someone else began is stepped as the game asks, to its end");

        /* garbage just past the allowance, most of it before a pass that still
         * waits: the step that is then made is the spread one, and begins the
         * cycle without finishing it (the game's 10,000 KB would finish it) */
        {
            extern int isaac_lua_gc_room(int base_kb, int pct);
            isaac_lua_gc_counts(g0);
            const int b = (int)g0[3], room = isaac_lua_gc_room(b, 25);
            steps = 0;
            while (lua_gc(L, LUA_GCCOUNT, 0) - b < room * 85 / 100 && steps++ < 100000) luaL_dostring(L, "for i = 1, 50 do local t = { i } end");
            const int before = lua_gc(L, LUA_GCCOUNT, 0);
            isaac_lua_gc_counts(g0);
            check(before - b < room && isaac_lua_gc(L, LUA_GCSTEP, 10000) == 0 && isaac_lua_gc_last_step() == 0
                  && (isaac_lua_gc_counts(g1), g1[1] == g0[1] + 1u),
                  "gc: under the allowance the step waits");
            steps = 0;
            while (lua_gc(L, LUA_GCCOUNT, 0) - b < room * 110 / 100 && steps++ < 100000) luaL_dostring(L, "for i = 1, 50 do local t = { i } end");
            const int now = lua_gc(L, LUA_GCCOUNT, 0);
            isaac_lua_gc_counts(g0);
            isaac_lua_gc(L, LUA_GCSTEP, 10000);
            isaac_lua_gc_counts(g1);
            const int want = isaac_lua_gc_step_kb(10000, now, b, now - before, 25);
            check(now - b >= room && now - b < 2 * room && g1[1] == g0[1] && want < 10000 && want >= 64
                  && isaac_lua_gc_last_step() == want && !isaac_lua_gc_paused(L),
                  "gc: just past the allowance the step made is the spread one: the cycle is begun and not finished");
            steps = 0;
            while (!isaac_lua_gc_paused(L) && steps < 10000) { isaac_lua_gc(L, LUA_GCSTEP, 10000); ++steps; }
            check(isaac_lua_gc_paused(L) && steps > 1, "gc: and further spread steps finish it");

            /* the same again with no time for more than one slice: the step stops after it */
            steps = 0;
            while (lua_gc(L, LUA_GCCOUNT, 0) - (int)(isaac_lua_gc_counts(g0), g0[3]) < isaac_lua_gc_room((int)g0[3], 25) * 110 / 100 && steps++ < 100000)
                luaL_dostring(L, "for i = 1, 50 do local t = { i } end");
            isaac_lua_gc_set_budget(1e9);
            isaac_lua_gc(L, LUA_GCSTEP, 10000);
            const int whole = isaac_lua_gc_last_slices(), size = isaac_lua_gc_last_step();
            check(size > 16 && whole == (size + 15) / 16 && !isaac_lua_gc_paused(L),
                  "gc: with time to spare a step is made whole, in slices of 16 KB");
            isaac_lua_gc_set_budget(0.0);
            isaac_lua_gc(L, LUA_GCSTEP, 10000);
            check(isaac_lua_gc_last_step() >= 64 && isaac_lua_gc_last_slices() == 1,
                  "gc: with the pass's time spent a step stops after one slice");
            isaac_lua_gc_set_budget(1e9);
            steps = 0;
            while (!isaac_lua_gc_paused(L) && steps < 10000) { isaac_lua_gc(L, LUA_GCSTEP, 10000); ++steps; }
        }

        /* Round 117: a whole collection the game asks for (it does at every
         * room entry). On a small heap it is made in the call; over 4 MB a
         * cycle is owed and the steps after it make it, without the wait. */
        {
            extern int isaac_lua_gc_full_paced(int count_kb, int pct, int mode);
            extern void isaac_lua_gc_set_full(int mode);
            extern void isaac_lua_gc_full_counts(uint32_t out[3]);
            uint32_t f0[3], f1[3];
#  define GC_FIN() (lua_getglobal(L, "__gc_fin"), fin = (int)lua_tointeger(L, -1), lua_pop(L, 1), fin)
#  define GC_DOOMED "setmetatable({}, { __gc = function() __gc_fin = __gc_fin + 1 end })"
            int fin = 0;
            check(isaac_lua_gc_full_paced(4096, 25, 1) == 0 && isaac_lua_gc_full_paced(4097, 25, 1) == 1,
                  "gc whole: a heap over 4096 KB has its whole collection spread; at 4096 KB it is made in the call");
            check(isaac_lua_gc_full_paced(100000, 0, 1) == 0 && isaac_lua_gc_full_paced(100000, 25, 0) == 0,
                  "gc whole: with the pacing off, or its own switch off, it is made in the call at any size");
            isaac_lua_gc_set_full(1);
            luaL_dostring(L, "__gc_fin = 0 " GC_DOOMED);
            isaac_lua_gc_full_counts(f0);
            int rw = isaac_lua_gc(L, LUA_GCCOLLECT, 0);
            isaac_lua_gc_full_counts(f1);
            check(lua_gc(L, LUA_GCCOUNT, 0) <= 4096 && rw == 0 && GC_FIN() == 1 && f1[0] == f0[0] + 1u && f1[1] == f0[1] && f1[2] == 0u,
                  "gc whole: on a small heap the collection is made in the call (the finalizer has run)");

            luaL_dostring(L, "__gc_big = {} for i = 1, 60000 do __gc_big[i] = { i, i, i } end");
            ended = 0; steps = 0;
            while (!ended && steps < 10000) { ended = isaac_lua_gc(L, LUA_GCSTEP, 10000); ++steps; }
            check(ended == 1 && lua_gc(L, LUA_GCCOUNT, 0) > 4096, "gc whole: (the test's heap is over 4 MB, and between cycles)");
            luaL_dostring(L, GC_DOOMED);
            isaac_lua_gc_full_counts(f0); isaac_lua_gc_counts(g0);
            rw = isaac_lua_gc(L, LUA_GCCOLLECT, 0);
            isaac_lua_gc_full_counts(f1); isaac_lua_gc_counts(g1);
            check(rw == 0 && GC_FIN() == 1 && isaac_lua_gc_paused(L) && f1[0] == f0[0] + 1u && f1[1] == f0[1] + 1u && f1[2] == 1u
                  && g1[2] == g0[2],
                  "gc whole: on a big heap nothing is collected in the call, and a cycle is owed");
            steps = 0;
            while (isaac_lua_gc_paused(L) && steps < 2000) { isaac_lua_gc(L, LUA_GCSTEP, 10000); ++steps; }
            isaac_lua_gc_counts(g1);
            check(!isaac_lua_gc_paused(L) && g1[1] == g0[1] && isaac_lua_gc_last_step() >= 64 && isaac_lua_gc_last_step() < 10000,
                  "gc whole: the steps after it are made with no growth to wait for, spread, and begin a cycle");
            ended = 0; steps = 0;
            while (!ended && steps < 10000) { ended = isaac_lua_gc(L, LUA_GCSTEP, 10000); ++steps; }
            isaac_lua_gc_full_counts(f1); isaac_lua_gc_counts(g1);
            check(ended == 1 && GC_FIN() == 2 && g1[2] == g0[2] + 1u && g1[1] == g0[1] && f1[2] == 0u,
                  "gc whole: that cycle runs to its end, the finalizer has run, and nothing is owed");
            check(isaac_lua_gc(L, LUA_GCSTEP, 10000) == 0 && (isaac_lua_gc_counts(g0), g0[1] == g1[1] + 1u),
                  "gc whole: the step after it waits for growth again");

            /* asked while a cycle runs: that cycle is the one */
            luaL_dostring(L, "for i = 1, 100000 do local t = { i, i } end");
            steps = 0;
            while (isaac_lua_gc_paused(L) && steps < 200000) { isaac_lua_gc(L, LUA_GCSTEP, 1); ++steps; }
            check(!isaac_lua_gc_paused(L), "gc whole: (small steps past the allowance begin a cycle)");
            isaac_lua_gc_counts(g0);
            rw = isaac_lua_gc(L, LUA_GCCOLLECT, 0);
            isaac_lua_gc_full_counts(f1); isaac_lua_gc_counts(g1);
            check(rw == 0 && !isaac_lua_gc_paused(L) && f1[2] == 1u && g1[2] == g0[2], "gc whole: asked while a cycle runs, the cycle goes on");
            ended = 0; steps = 0;
            while (!ended && steps < 10000) { ended = isaac_lua_gc(L, LUA_GCSTEP, 10000); ++steps; }
            isaac_lua_gc_full_counts(f1); isaac_lua_gc_counts(g1);
            check(ended == 1 && g1[2] == g0[2] + 1u && f1[2] == 0u && isaac_lua_gc(L, LUA_GCSTEP, 10000) == 0
                  && (isaac_lua_gc_counts(g0), g0[1] == g1[1] + 1u),
                  "gc whole: and is the one owed: after it the next step waits");

            /* a cycle that ended unseen before the game asked is not the one owed */
            luaL_dostring(L, "for i = 1, 100000 do local t = { i, i } end");
            steps = 0;
            while (isaac_lua_gc_paused(L) && steps < 200000) { isaac_lua_gc(L, LUA_GCSTEP, 1); ++steps; }
            lua_gc(L, LUA_GCCOLLECT, 0);                   /* asked of Lua itself: the wrapper has not seen the end */
            luaL_dostring(L, GC_DOOMED);
            isaac_lua_gc_counts(g0);
            rw = isaac_lua_gc(L, LUA_GCCOLLECT, 0);
            isaac_lua_gc_full_counts(f1); isaac_lua_gc_counts(g1);
            check(rw == 0 && GC_FIN() == 2 && f1[2] == 1u && g1[2] == g0[2] + 1u,
                  "gc whole: a cycle that had ended unseen is counted as ended at the ask, and one is still owed");
            ended = 0; steps = 0;
            while (!ended && steps < 10000) { ended = isaac_lua_gc(L, LUA_GCSTEP, 10000); ++steps; }
            isaac_lua_gc_full_counts(f1); isaac_lua_gc_counts(g0);
            check(ended == 1 && GC_FIN() == 3 && f1[2] == 0u && g0[1] == g1[1] && g0[2] == g1[2] + 1u,
                  "gc whole: the steps after it make that cycle with none deferred");

            /* its switch off: made in the call at any size */
            isaac_lua_gc_set_full(0);
            luaL_dostring(L, GC_DOOMED);
            isaac_lua_gc_full_counts(f0);
            rw = isaac_lua_gc(L, LUA_GCCOLLECT, 0);
            isaac_lua_gc_full_counts(f1);
            check(rw == 0 && GC_FIN() == 4 && lua_gc(L, LUA_GCCOUNT, 0) > 4096 && f1[0] == f0[0] + 1u && f1[1] == f0[1] && f1[2] == 0u,
                  "gc whole: with ISAAC_LUA_GC_ROOM=0 a big heap is collected in the call");
            /* mode 2: over the threshold it is neither made nor owed; the step after it waits as any other */
            isaac_lua_gc_set_full(2);
            ended = 0; steps = 0;
            while (isaac_lua_gc(L, LUA_GCSTEP, 10000) != 0 && steps < 100) ++steps;   /* between cycles, seen */
            luaL_dostring(L, GC_DOOMED);
            isaac_lua_gc_full_counts(f0); isaac_lua_gc_counts(g0);
            rw = isaac_lua_gc(L, LUA_GCCOLLECT, 0);
            int rs = isaac_lua_gc(L, LUA_GCSTEP, 10000);
            isaac_lua_gc_full_counts(f1); isaac_lua_gc_counts(g1);
            check(rw == 0 && rs == 0 && GC_FIN() == 4 && isaac_lua_gc_paused(L) && f1[0] == f0[0] + 1u && f1[1] == f0[1] + 1u && f1[2] == 0u
                  && g1[1] == g0[1] + 1u && g1[2] == g0[2],
                  "gc whole: with ISAAC_LUA_GC_ROOM=2 a big heap is not collected in the call and no cycle is owed (the next step waits)");
            lua_gc(L, LUA_GCCOLLECT, 0);                   /* the test's last doomed object goes while its counter is still there */
            check(GC_FIN() == 5, "gc whole: (asked of Lua itself, that object is collected)");
            isaac_lua_gc_set_full(1);
            luaL_dostring(L, "__gc_big = nil __gc_fin = nil");
            lua_gc(L, LUA_GCCOLLECT, 0);
            isaac_lua_gc(L, LUA_GCSTEP, 10000);            /* the wrapper sees the collector between cycles again */
#  undef GC_FIN
#  undef GC_DOOMED
        }

        luaL_dostring(L, "return #__gc_live");
        check(lua_tointeger(L, -1) == 4000, "gc: what is alive stays");
        lua_settop(L, 0);
        isaac_lua_gc_set_pct(0);
        luaL_dostring(L, "for i = 1, 1000 do local t = { i } end");
        int before0 = lua_gc(L, LUA_GCCOUNT, 0);
        ended = 0; steps = 0;
        while (!ended && steps < 10000) { ended = isaac_lua_gc(L, LUA_GCSTEP, 10000); ++steps; }
        isaac_lua_gc_counts(g0);
        check(ended == 1 && g0[0] == 0u && g0[1] == 0u && lua_gc(L, LUA_GCCOUNT, 0) < before0,
              "gc: with pct 0 a step with little garbage is made as asked");
        luaL_dostring(L, "__gc_live = nil");
        lua_gc(L, LUA_GCSETPAUSE, 200);                    /* set_pct(25) made it 125 */
        isaac_lua_gc_set_budget(1.4);
        lua_gc(L, LUA_GCRESTART, 0);
        lua_settop(L, 0);
    }

    /* Release 33: odd-frame Lua GC deferral, wrapped EndClass __index cache
     * (g_lb_ec_cache), and small-object Lua slab allocator. */
    {
        extern int isaac_lua_gc(lua_State *L, int what, int data);
        extern void isaac_lua_gc_set_pct(int pct);
        extern void isaac_lua_gc_set_budget(double ms);
        extern int isaac_lua_gc_last_step(void);
        extern int isaac_lua_gc_last_slices(void);
        extern uint32_t isaac_lua_gc_heavy_deferred(void);
        extern int isaac_lua_gc_paused(lua_State *L);
        extern void isaac_lua_native_set_mode(int mode);
        extern uint32_t isaac_lua_ec_cache_hits(void);
        extern void isaac_lua_slab_counts(uint32_t out[3]);

        /* 1. Odd-frame Lua GC deferral */
        lua_gc(L, LUA_GCSTOP, 0);
        isaac_lua_gc_set_budget(1e9);
        luaL_dostring(L, "__r33_live = {} for i = 1, 2000 do __r33_live[i] = { i } end");
        lua_gc(L, LUA_GCCOLLECT, 0);
        isaac_lua_gc_set_pct(25);
        isaac_render_gate_reset();
        isaac_lua_gc(L, LUA_GCSTEP, 10000); /* establish base_kb */
        /* Put render gate into next_is_heavy() == 1 (after drawn odd frame) */
        isaac_render_gate_resumed(0.0);
        isaac_render_gate_decide_input(4.0, 1, 10u, 0);
        isaac_render_gate_presenting(7.0);
        isaac_render_gate_resumed(16.0);
        isaac_render_gate_decide_input(20.0, 1, 11u, 0);
        isaac_render_gate_presenting(23.0);
        isaac_render_gate_resumed(32.0);
        isaac_render_gate_decide_input(33.0, 1, 11u, 0);
        check(isaac_render_gate_next_is_heavy() == 1, "r33 gc: render gate signals upcoming heavy tick");
        /* Allocate >25% but <50% garbage (past 1x room, under 2x room) */
        uint32_t gc0[4];
        extern void isaac_lua_gc_counts(uint32_t out[4]);
        extern int isaac_lua_gc_room(int base_kb, int pct);
        isaac_lua_gc_counts(gc0);
        const int r33_base = (int)gc0[3], r33_room = isaac_lua_gc_room(r33_base, 25);
        int it = 0;
        while (lua_gc(L, LUA_GCCOUNT, 0) - r33_base < r33_room * 120 / 100 && it++ < 50000)
            luaL_dostring(L, "for i = 1, 50 do local t = { i } end");
        const uint32_t hd0 = isaac_lua_gc_heavy_deferred();
        int rd = isaac_lua_gc(L, LUA_GCSTEP, 10000);
        check(rd == 0 && isaac_lua_gc_heavy_deferred() == hd0 + 1u &&
              isaac_lua_gc_last_step() == 0 && isaac_lua_gc_last_slices() == 0,
              "r33 gc: normal GC step defers cleanly before heavy even tick");
        /* Next tick -> light odd frame upcoming -> GC runs! */
        isaac_render_gate_resumed(48.0);
        isaac_render_gate_decide_input(52.0, 1, 12u, 0);
        check(isaac_render_gate_next_is_heavy() == 0, "r33 gc: tick frame signals upcoming light odd frame");
        isaac_lua_gc(L, LUA_GCSTEP, 10000);
        check(isaac_lua_gc_last_step() >= 64 && isaac_lua_gc_last_slices() >= 1,
              "r33 gc: deferred GC runs on the light odd frame");
        /* Push heap past 2x room while next_is_heavy()==1: must NOT defer (emergency safety) */
        isaac_render_gate_presenting(55.0);
        isaac_render_gate_resumed(64.0);
        isaac_render_gate_decide_input(65.0, 1, 12u, 0);
        check(isaac_render_gate_next_is_heavy() == 1, "r33 gc: back in heavy-upcoming state");
        it = 0;
        while (lua_gc(L, LUA_GCCOUNT, 0) - r33_base < r33_room * 220 / 100 && it++ < 100000)
            luaL_dostring(L, "for i = 1, 50 do local t = { i, i } end");
        const uint32_t hd1 = isaac_lua_gc_heavy_deferred();
        isaac_lua_gc(L, LUA_GCSTEP, 10000);
        check(isaac_lua_gc_heavy_deferred() == hd1 && isaac_lua_gc_last_step() == 10000,
              "r33 gc: over-2x heap growth bypasses heavy-frame deferral");
        isaac_render_gate_reset();
        luaL_dostring(L, "__r33_live = nil");
        isaac_lua_gc_set_pct(0);
        lua_gc(L, LUA_GCCOLLECT, 0);
        lua_gc(L, LUA_GCSETPAUSE, 200);
        isaac_lua_gc_set_budget(1.4);
        lua_gc(L, LUA_GCRESTART, 0);
        lua_settop(L, 0);

        /* 2. Wrapped EndClass __index cache (g_lb_ec_cache) mimics REPENTOGON */
        isaac_lua_native_set_mode(1);
        lua_pushcfunction(L, selftest_multret);
        lua_setglobal(L, "__multret");
        check(luaL_dostring(L,
            "local function many(n) if n==0 then return elseif n==1 then return 10 "
            "elseif n==2 then return 10,20 else return 10,20,30,40 end end\n"
            "local function tail(f,n) return f(n) end\n"
            "for _,f in ipairs{many,__multret} do for _,n in ipairs{0,1,2,4} do "
            "local a,b=table.pack(f(n)),table.pack(tail(f,n)) "
            "assert(a.n==n and b.n==n) for j=1,n do assert(a[j]==j*10 and b[j]==a[j]) end "
            "end end __multret=nil") == LUA_OK,
            "Lua and C MULTRET preserve zero, one, two and four results in nested and tail calls");
        lua_settop(L, 0);
        lua_pushcfunction(L, selftest_ix_cf);      lua_setglobal(L, "__r33_cf");
        lua_pushcfunction(L, selftest_ix_getter);  lua_setglobal(L, "__r33_get1");
        lua_pushcfunction(L, selftest_ix_getter2); lua_setglobal(L, "__r33_get2");
        lua_newtable(L);
        lua_pushinteger(L, 123); lua_setfield(L, -2, "NmVal");
        lua_pushvalue(L, -1);    lua_setglobal(L, "__r33_nm");
        lua_pushcclosure(L, selftest_ec_index_helper, 1);
        lua_setglobal(L, "__r33_ec");
        luaL_dostring(L,
            "__r33_parent = { ParentMethod = __r33_cf, __propget = { ParentProp = __r33_get1 } }\n"
            "__r33_mt = { __parent = __r33_parent, __propget = {} }\n"
            "setmetatable(__r33_mt, __r33_mt) setmetatable(__r33_parent, __r33_parent)\n"
            "setmetatable(__r33_parent.__propget, __r33_parent.__propget)\n"
            "__r33_mt.__index = function(self, k)\n"
            "  if k == 'RgonOnly' then return 777 end\n"
            "  return __r33_ec(self, k)\n"
            "end\n");
        uint32_t *r33_ud = lua_newuserdata(L, 16);
        r33_ud[0] = 0x00b753c8u;
        r33_ud[1] = isaac_va(r33_ud) + 8u;
        r33_ud[2] = 0;
        r33_ud[3] = 0x80000000u;
        lua_getglobal(L, "__r33_mt");
        lua_setmetatable(L, -2);
        lua_setglobal(L, "__r33_u");
        /* Cold pass: populates g_lb_ec_cache despite Lua wrapper mt.__index != ec */
        luaL_dostring(L, "return __r33_u.RgonOnly, __r33_u.NmVal, (__r33_u.ParentMethod == __r33_cf), __r33_u.ParentProp");
        check(lua_tointeger(L, -4) == 777 && lua_tointeger(L, -3) == 123 &&
              lua_toboolean(L, -2) == 1 && strcmp(lua_tostring(L, -1), "got") == 0,
              "r33 ec_cache: cold lookup through REPENTOGON-style Lua wrapper returns exact values");
        lua_settop(L, 0);
        /* Warm pass: must hit g_lb_ec_cache for all 3 EndClass/parent/getter keys without bypassing RgonOnly */
        const uint32_t h0 = isaac_lua_ec_cache_hits();
        luaL_dostring(L, "return __r33_u.RgonOnly, __r33_u.NmVal, (__r33_u.ParentMethod == __r33_cf), __r33_u.ParentProp");
        const uint32_t h1 = isaac_lua_ec_cache_hits();
        check(h1 >= h0 + 3u && lua_tointeger(L, -4) == 777 && lua_tointeger(L, -3) == 123 &&
              lua_toboolean(L, -2) == 1 && strcmp(lua_tostring(L, -1), "got") == 0,
              "r33 ec_cache: warm lookup hits g_lb_ec_cache for nm/parent/propget while preserving outer wrapper");
        lua_settop(L, 0);
        /* Mutation invalidation on nm, parent.__propget, and parent */
        luaL_dostring(L, "__r33_nm.NmVal = 456 __r33_parent.__propget.ParentProp = __r33_get2 __r33_parent.ParentMethod = __r33_get2");
        luaL_dostring(L, "return __r33_u.RgonOnly, __r33_u.NmVal, (__r33_u.ParentMethod == __r33_get2), __r33_u.ParentProp");
        check(lua_tointeger(L, -4) == 777 && lua_tointeger(L, -3) == 456 &&
              lua_toboolean(L, -2) == 1 && strcmp(lua_tostring(L, -1), "got2") == 0,
              "r33 ec_cache: mutating monitored nm/parent/__propget immediately invalidates cache");
        lua_settop(L, 0);
        /* With the native closure as __index, OP_GETTABLE itself answers
         * the second access. Count closure entries to distinguish an EC hit. */
        lua_gc(L, LUA_GCSTOP, 0);
        unsigned calls = selftest_ec_calls;
        check(luaL_dostring(L,
            "__r33_mt.__index=__r33_ec local u=__r33_u "
            "assert(u.NmVal==456 and u.NmVal==456)") == LUA_OK && selftest_ec_calls == calls + 1u,
            "self-metatable EndClass VM cache bypasses the second closure entry");
        uint32_t epoch = isaac_lua_cache_epoch();
        check(luaL_dostring(L, "rawset(__r33_mt,'method',__r33_cf)") == LUA_OK &&
              isaac_lua_cache_epoch() == epoch + 1u,
              "rawset on the monitored self-metatable invalidates the VM cache");
        /* Register a real unsigned thunk and the PE's [ecx+4] leaf through
         * the game-facing shim. The hot read must sample the changed field. */
        lua_rawgetp(L, LUA_REGISTRYINDEX, isaac_g(0x00c8297au));
        lua_getglobal(L, "__r33_mt");
        lua_pushboolean(L, 1);
        lua_rawsetp(L, -2, isaac_g(0x00c7f4b8u));
        lua_pushvalue(L, -1);
        lua_setfield(L, -2, "__const");
        lua_pushvalue(L, -1);
        lua_rawsetp(L, LUA_REGISTRYINDEX, isaac_g(0x00c8297au));
        lua_getfield(L, -1, "__propget");
        *(uint32_t *)lua_newuserdata(L, 4) = 0x004073c0u;
        LFRAME();
        LARG(0, isaac_va(L));
        LARG(1, 0x0089de30u);
        LARG(2, 1);
        imp_lua5_3_3r__lua_pushcclosure(&lc);
        lua_setfield(L, -2, "Unsigned");
        lua_pop(L, 2);
        calls = selftest_ec_calls;
        check(luaL_dostring(L, "assert(__r33_u.Unsigned==2147483648)") == LUA_OK &&
              selftest_ec_calls == calls + 1u, "decoded u32 thunk preserves the high bit");
        r33_ud[3] = 0xffffffffu;
        check(luaL_dostring(L, "assert(__r33_u.Unsigned==4294967295)") == LUA_OK &&
              selftest_ec_calls == calls + 1u, "VM u32 property rereads guest memory without calling EndClass");
        lua_settop(L, 1);
        lua_rawsetp(L, LUA_REGISTRYINDEX, isaac_g(0x00c8297au));
        check(luaL_dostring(L, "assert(__r33_u.ParentProp=='got2')") == LUA_OK,
              "EndClass caches the inherited getter after a class mutation");
        epoch = isaac_lua_cache_epoch();
        check(luaL_dostring(L,
            "setmetatable(__r33_nm,{__index={ParentProp=91}}) assert(__r33_u.ParentProp==91)") == LUA_OK &&
              isaac_lua_cache_epoch() == epoch + 1u,
              "setmetatable on newMeta invalidates and its __index wins over the cached getter");
        lua_settop(L, 0);
        lua_gc(L, LUA_GCRESTART, 0);
        luaL_dostring(L, "__r33_u, __r33_mt, __r33_parent, __r33_nm, __r33_ec, __r33_cf, __r33_get1, __r33_get2 = nil");

        /* 3. Small-object Lua slab allocator: churn + cross-class realloc data integrity */
        uint32_t sc0[3], sc1[3];
        isaac_lua_slab_counts(sc0);
        luaL_dostring(L,
            "local ok = true\n"
            "for round = 1, 200 do\n"
            "  local t = {}\n"
            "  for j = 1, 20 do t[j] = round * 31 + j end\n"
            "  for j = 1, 20 do if t[j] ~= round * 31 + j then ok = false end end\n"
            "end\n"
            "return ok");
        int realloc_ok = lua_toboolean(L, -1);
        lua_settop(L, 0);
        lua_gc(L, LUA_GCCOLLECT, 0);
        luaL_dostring(L, "local s = 0 for i = 1, 300 do local t = { i, i+1 } s = s + t[1] end return s");
        lua_Integer sum_ok = lua_tointeger(L, -1);
        lua_settop(L, 0);
        isaac_lua_slab_counts(sc1);
        check(realloc_ok && sum_ok == 45150 && sc1[0] > sc0[0],
              "r33 lua slab: small-object reuse hits slab and preserves cross-class realloc contents");
        {
            extern void isaac_lua_with_owned_buffer(lua_State *, void *,
                void (*)(lua_State *, void *), void *);
            lua_pushboolean(L, 1);
            int ref = luaL_ref(L, LUA_REGISTRYINDEX), ok = 0;
            luaL_unref(L, LUA_REGISTRYINDEX, ref);
            lua_gc(L, LUA_GCCOLLECT, 0);
            size_t live = mallinfo().uordblks;
            void *snapshot = malloc(4096);
            if (snapshot)
                isaac_lua_with_owned_buffer(L, snapshot, vm44_probe, &ok);
            check(ok && mallinfo().uordblks == live,
                  "r44: registry slot reusable and snapshot released");
        }
    }

    tl = isaac_lua_trampolines_used();
    LFRAME();
    LARG(0, isaac_va(L));
    imp_lua5_3_3r__lua_close(&lc);
    check(tl == 5 && isaac_lua_trampolines_used() == tl,   /* round 114: the __gc of the native-finalizer block is the fifth */
          "trampoline pool survives lua_close");
    {
        extern void isaac_lua_slab_counts(uint32_t out[3]);
        uint32_t sc[3];
        isaac_lua_slab_counts(sc);
        check(sc[2] == 0u, "r33 lua slab: lua_close flushes all parked slab slots (zero leak)");
    }
    isaac_guest_free(scratch);
    isaac_lua_report();
#  undef LFRAME
#  undef LARG
#  undef LARG64
#endif

    /* 13. BOOT ASSET SEEDING: isaac_fs_seed() must place a file the game's
     * own fopen/fread shims read back byte-for-byte, at the key those shims
     * compute from the same relative path — this is what lets the packed
     * archives be present so Manager::LoadImage stops returning NULL on the
     * HUD path (the guest fault at 0x009a26c2). Parent dirs must appear so a
     * directory scan sees the file. */
    {
        static const uint8_t payload[] = {
            'I','S','A','A','C','P','A','K', 0x01, 0x00, 0x00, 0x00,
            0xDE, 0xAD, 0xBE, 0xEF, 0x55, 0xAA, 0x00, 0xFF,
        };
        int seeded = isaac_fs_seed("resources/packed/graphics.a",
                                   payload, (uint32_t)sizeof payload);
        check(seeded == 1, "isaac_fs_seed placed the archive file");

        /* the parent directory the game FindFirstFile-scans must exist */
        uint32_t dbuf = ISAAC_HEAP_VA + 0x50000;
        const char *dpath = "resources/packed";
        for (unsigned i = 0; ; ++i) {
            *(uint8_t *)isaac_g(dbuf + i) = (uint8_t)dpath[i];
            if (!dpath[i]) break;
        }
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, dbuf);
        imp_kernel32__GetFileAttributesA(&cpu);
        check(cpu.EAX == 0x10u, "the seeded parent dir reads as a directory");

        /* open it through the SAME fopen shim the lifted game uses */
        uint32_t pbuf = dbuf + 256, mbuf = dbuf + 512, rbuf = dbuf + 640;
        const char *ppath = "resources/packed/graphics.a";
        for (unsigned i = 0; ; ++i) {
            *(uint8_t *)isaac_g(pbuf + i) = (uint8_t)ppath[i];
            if (!ppath[i]) break;
        }
        *(uint8_t *)isaac_g(mbuf) = 'r';
        *(uint8_t *)isaac_g(mbuf + 1) = 'b';
        *(uint8_t *)isaac_g(mbuf + 2) = 0;
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, pbuf);
        isaac_w32(cpu.ESP + 8, mbuf);
        imp_api_ms_win_crt_stdio__fopen(&cpu);
        uint32_t fh = cpu.EAX;
        check(fh != 0, "fopen finds the seeded archive by its normalized key");

        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, rbuf);                 /* dst    */
        isaac_w32(cpu.ESP + 8, 1);                    /* size   */
        isaac_w32(cpu.ESP + 12, (uint32_t)sizeof payload); /* nmemb */
        isaac_w32(cpu.ESP + 16, fh);                  /* stream */
        imp_api_ms_win_crt_stdio__fread(&cpu);
        check(cpu.EAX == sizeof payload, "fread returns the full seeded length");
        int match = 1;
        for (unsigned i = 0; i < sizeof payload; ++i)
            if (*(uint8_t *)isaac_g(rbuf + i) != payload[i]) { match = 0; break; }
        check(match, "the bytes read back are byte-for-byte what was seeded");

        /* Round 12f: the key -> slot hash index and lazy bytes. */
        {
            typedef int (*isaac_fs_lazy_reader)(const char *src, uint8_t *dst, uint32_t len);
            extern void isaac_fs_set_lazy_reader(isaac_fs_lazy_reader fn);
            extern uint32_t isaac_fs_lazy_loads(void);
            static const uint8_t one[1] = { 1 };
            check(isaac_fs_seed("data/idx_a.txt", one, 1) == 1 &&
                  isaac_fs_seed("data/idx_b.txt", one, 1) == 1 &&
                  isaac_fs_seed("data/idx_c.txt", one, 1) == 1, "three files seed beside each other");
            uint32_t nbuf = dbuf + 0x300;
            #define FS_ATTR(path) do { \
                const char *q_ = (path); \
                for (unsigned i_ = 0; ; ++i_) { *(uint8_t *)isaac_g(nbuf + i_) = (uint8_t)q_[i_]; if (!q_[i_]) break; } \
                memset(&cpu, 0, sizeof cpu); \
                cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000; \
                isaac_w32(cpu.ESP, 0xDEADBEEF); \
                isaac_w32(cpu.ESP + 4, nbuf); \
            } while (0)
            FS_ATTR("data/idx_b.txt"); imp_kernel32__GetFileAttributesA(&cpu);
            check(cpu.EAX != 0xFFFFFFFFu, "the index finds a seeded file");
            FS_ATTR("data/idx_b.txt"); imp_kernel32__DeleteFileA(&cpu);
            check(cpu.EAX == 1u, "DeleteFileA removes it");
            FS_ATTR("data/idx_b.txt"); imp_kernel32__GetFileAttributesA(&cpu);
            int gone = (cpu.EAX == 0xFFFFFFFFu);
            FS_ATTR("data/idx_a.txt"); imp_kernel32__GetFileAttributesA(&cpu);
            int a_ok = (cpu.EAX != 0xFFFFFFFFu);
            FS_ATTR("data/idx_c.txt"); imp_kernel32__GetFileAttributesA(&cpu);
            int c_ok = (cpu.EAX != 0xFFFFFFFFu);
            check(gone && a_ok && c_ok, "after a delete the index still finds the neighbours and not the deleted key");
            FS_ATTR("data/idx_b.txt");
            check(isaac_fs_seed("data/idx_b.txt", one, 1) == 1, "the deleted key can be seeded again");
            imp_kernel32__GetFileAttributesA(&cpu);
            check(cpu.EAX != 0xFFFFFFFFu, "and is found again");

            /* Deletes and renames keep the key index and the directory listing
             * exact (a delete used to rebuild the whole index; a rename never
             * re-indexed). Two keys with the same home slot make the delete
             * shift its neighbour back, which a lookup must survive. */
            {
                #define FS_PROBE(path, out) do { FS_ATTR(path); imp_kernel32__GetFileAttributesA(&cpu); (out) = (cpu.EAX != 0xFFFFFFFFu); } while (0)
                char pa[64], pb[64];
                int e1, e2, e3, e4;
                int have_pair = 0;
                {
                    static uint32_t home[8000];
                    for (unsigned i = 0; i < 8000u && !have_pair; ++i) {
                        char k[64]; uint32_t h = 2166136261u;
                        snprintf(k, sizeof k, "c:/isaac/data/col/f%u", i);
                        for (const char *c = k; *c; ++c) { h ^= (uint8_t)*c; h *= 16777619u; }
                        home[i] = h & 262143u;                    /* FS_HASH - 1 */
                        for (unsigned j = 0; j < i; ++j)
                            if (home[j] == home[i]) {
                                snprintf(pa, sizeof pa, "data/col/f%u", j); snprintf(pb, sizeof pb, "data/col/f%u", i);
                                have_pair = 1; break;
                            }
                    }
                }
                check(have_pair, "two seeded keys share a hash home slot");
                check(isaac_fs_seed(pa, one, 1) == 1 && isaac_fs_seed(pb, one, 1) == 1, "the colliding pair seeds");
                FS_ATTR(pa); imp_kernel32__DeleteFileA(&cpu);
                int del_ok = (cpu.EAX == 1u);
                FS_PROBE(pa, e1); FS_PROBE(pb, e2);
                check(del_ok && !e1 && e2,
                      "deleting the first of a colliding pair leaves the second findable");

                char got[128]; uint32_t fd = dbuf + 0x1000u;
                #define FS_LIST(dir) do { \
                    FS_ATTR(dir "/*"); isaac_w32(cpu.ESP + 8, fd); \
                    imp_kernel32__FindFirstFileA(&cpu); \
                    uint32_t lh_ = cpu.EAX; size_t at_ = 0; got[0] = 0; \
                    while (lh_ != 0xFFFFFFFFu) { \
                        for (const uint8_t *s_ = (const uint8_t *)isaac_g(fd + 0x2cu); *s_ && at_ + 2 < sizeof got; ++s_) got[at_++] = (char)*s_; \
                        got[at_++] = ','; got[at_] = 0; \
                        FS_ATTR("x"); isaac_w32(cpu.ESP + 4, lh_); isaac_w32(cpu.ESP + 8, fd); \
                        imp_kernel32__FindNextFileA(&cpu); \
                        if (!cpu.EAX) break; \
                    } \
                    if (lh_ != 0xFFFFFFFFu) { FS_ATTR("x"); isaac_w32(cpu.ESP + 4, lh_); imp_kernel32__FindClose(&cpu); } \
                } while (0)
                char nm[32];
                for (unsigned i = 0; i < 8u; ++i) { snprintf(nm, sizeof nm, "data/lst/r%u", i); isaac_fs_seed(nm, one, 1); }
                FS_LIST("data/lst");
                check(strcmp(got, "r0,r1,r2,r3,r4,r5,r6,r7,") == 0, "a directory lists its children in creation order");
                FS_ATTR("data/lst/r1"); imp_kernel32__DeleteFileA(&cpu);
                FS_ATTR("data/lst/r3"); imp_kernel32__DeleteFileA(&cpu);
                FS_LIST("data/lst");
                check(strcmp(got, "r0,r2,r4,r5,r6,r7,") == 0, "a listing after deletes holds exactly the remaining children");
                {   /* rename r5 -> rn: MoveFileExA(a, b, 0) */
                    const char *src = "data/lst/r5", *dst = "data/lst/rn";
                    uint32_t sbuf = dbuf + 0x400u, tbuf = dbuf + 0x500u;
                    for (unsigned i = 0; ; ++i) { *(uint8_t *)isaac_g(sbuf + i) = (uint8_t)src[i]; if (!src[i]) break; }
                    for (unsigned i = 0; ; ++i) { *(uint8_t *)isaac_g(tbuf + i) = (uint8_t)dst[i]; if (!dst[i]) break; }
                    memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                    isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, sbuf); isaac_w32(cpu.ESP + 8, tbuf); isaac_w32(cpu.ESP + 12, 0);
                    imp_kernel32__MoveFileExA(&cpu);
                    check(cpu.EAX == 1u, "MoveFileExA renames a file");
                }
                FS_PROBE("data/lst/rn", e1); FS_PROBE("data/lst/r5", e2); FS_PROBE("data/lst/r4", e3); FS_PROBE("data/lst/r6", e4);
                check(e1 && !e2 && e3 && e4,
                      "after a rename the new name is findable and the old one is not");
                isaac_fs_seed("data/lst/rz", one, 1);
                FS_LIST("data/lst");
                check(strcmp(got, "r0,r2,r4,rn,r6,r7,rz,") == 0, "a renamed entry keeps its place in the listing; a new file lists last");
                #undef FS_LIST
                #undef FS_PROBE
            }

            /* An owned seed keeps its allocation until replacement/deletion;
             * rejected input stays entirely with the caller. */
            {
                typedef int (*persist_fn)(const char *, const char *, const uint8_t *, uint32_t);
                typedef int (*unlink_fn)(const char *, const char *);
                extern void isaac_fs_set_persist_hooks(persist_fn, unlink_fn);
                static const char path[] = "data/adopt/asset.bin";
                static const uint8_t adopted[] = { 0x91, 0x00, 0x27, 0xff, 0x43, 0x18, 0xa6 };
                static const uint8_t original[] = { 'C', 'O', 'P', 'Y' };
                isaac_fs_set_persist_hooks(selftest_persist, selftest_unlink);
                isaac_fs_set_lazy_reader(selftest_lazy_reader);
#ifdef __EMSCRIPTEN__
                size_t live_before = mallinfo().uordblks;
#endif
                uint8_t *owned = (uint8_t *)malloc(sizeof adopted);
                check(owned != NULL, "allocate an exclusively owned seed buffer");
                if (owned) {
                    memcpy(owned, adopted, sizeof adopted);
#ifdef __EMSCRIPTEN__
                    size_t live_owned = mallinfo().uordblks;
#endif
                    int ok = isaac_fs_seed_adopt("./DATA\\adopt/./asset.bin", owned, sizeof adopted);
#ifdef __EMSCRIPTEN__
                    size_t live_seeded = mallinfo().uordblks;
#endif
                    check(ok == 1, "adopt seeds a new file with normal path canonicalization");
                    if (!ok) free(owned);
                    check(selftest_fs_read_is(pbuf, path, adopted, sizeof adopted),
                          "the guest reads adopted binary bytes and exact EOF");
                    check(ok && g_persist_pointer == (uintptr_t)owned,
                          "the adopted allocation itself backs the file, not a copy");
#ifdef __EMSCRIPTEN__
                    check(live_seeded == live_owned, "adoption allocates no second data buffer");
#endif
                    check(isaac_fs_seed_adopt(path, NULL, 3u) == 0,
                          "a nonempty NULL seed is rejected");
                    check(selftest_fs_read_is(pbuf, path, adopted, sizeof adopted),
                          "a rejected nonempty NULL seed preserves prior file contents");

                    uint8_t *rejected = (uint8_t *)malloc(sizeof original);
                    check(rejected != NULL, "allocate caller-owned input for rejected seeds");
                    if (rejected) {
                        memcpy(rejected, original, sizeof original);
#ifdef __EMSCRIPTEN__
                        size_t live_rejected = mallinfo().uordblks;
#endif
                        int bad_path = isaac_fs_seed_adopt(NULL, rejected, sizeof original);
                        check(bad_path == 0, "adopt rejects an invalid path");
#ifdef __EMSCRIPTEN__
                        check(mallinfo().uordblks == live_rejected,
                              "invalid-path rejection does not free or allocate caller data");
#endif
                        int bad_dir = isaac_fs_seed_adopt("data/adopt", rejected, sizeof original);
                        check(bad_dir == 0, "adopt refuses to replace a directory with file data");
#ifdef __EMSCRIPTEN__
                        check(mallinfo().uordblks == live_rejected,
                              "directory rejection leaves the caller's allocation live");
#endif
                        check(memcmp(rejected, original, sizeof original) == 0,
                              "rejected seed data remains readable and unchanged by the caller");
                        free(rejected);
                    }
                    FS_ATTR("data/adopt"); imp_kernel32__GetFileAttributesA(&cpu);
                    check(cpu.EAX == 0x10u, "a rejected directory seed preserves the directory");
                    check(selftest_fs_read_is(pbuf, path, adopted, sizeof adopted),
                          "rejected paths leave the existing child file unchanged");

                    uint8_t borrowed[sizeof original];
                    memcpy(borrowed, original, sizeof original);
                    check(isaac_fs_seed(path, borrowed, sizeof borrowed) == 1,
                          "the borrowed-data API can replace an adopted file");
                    memset(borrowed, 0, sizeof borrowed);
                    check(selftest_fs_read_is(pbuf, path, original, sizeof original),
                          "borrowed seed bytes remain independent of the caller's storage");
                    static const uint8_t zeroes[3] = { 0 };
                    check(isaac_fs_seed(path, NULL, sizeof zeroes) == 1 &&
                          selftest_fs_read_is(pbuf, path, zeroes, sizeof zeroes),
                          "the borrowed-data API still zero-fills a nonempty NULL seed");

                    for (unsigned lazy = 0; lazy < 2u; ++lazy) {
                        if (lazy)
                            check(isaac_fs_seed_lazy(path, 6u) == 1, "replace eager data with an unread lazy entry");
                        unsigned lazy_before = g_lazy_calls;
                        owned = (uint8_t *)malloc(sizeof adopted);
                        check(owned != NULL, "allocate replacement seed data");
                        if (!owned) break;
                        memcpy(owned, adopted, sizeof adopted);
                        ok = isaac_fs_seed_adopt(path, owned, sizeof adopted);
                        check(ok == 1, lazy ? "adopt replaces lazy data" : "adopt replaces eager data");
                        if (!ok) free(owned);
                        check(selftest_fs_read_is(pbuf, path, adopted, sizeof adopted),
                              lazy ? "adopted bytes replace the lazy source" : "adopted bytes replace prior eager contents");
                        check(ok && g_persist_pointer == (uintptr_t)owned && g_lazy_calls == lazy_before,
                              "replacement retains the owned buffer without fetching a lazy source");
                    }
                    check(isaac_fs_seed_lazy(path, 6u) == 1, "register lazy data before materialized replacement");
                    check(selftest_fs_read_is(pbuf, path, (const uint8_t *)"LAZY!!", 6u),
                          "the lazy source materializes before replacement");
                    check(isaac_fs_seed_adopt(path, NULL, 0u) == 1,
                          "an empty adopted file replaces materialized lazy data");
                    check(selftest_fs_read_is(pbuf, path, NULL, 0u),
                          "the replaced empty file opens and immediately reaches EOF");
                    check(isaac_fs_seed_adopt("data/adopt/empty.bin", NULL, 0u) == 1 &&
                          selftest_fs_read_is(pbuf, "data/adopt/empty.bin", NULL, 0u),
                          "a new empty file needs no caller data allocation");
#ifdef __EMSCRIPTEN__
                    check(mallinfo().uordblks == live_before,
                          "replacement frees old eager/lazy buffers and empty seeds allocate no data");
#endif
                    FS_ATTR(path); imp_kernel32__DeleteFileA(&cpu);
                    check(cpu.EAX == 1u, "the empty adopted replacement can be deleted");
                    FS_ATTR("data/adopt/empty.bin"); imp_kernel32__DeleteFileA(&cpu);
                    check(cpu.EAX == 1u, "the new empty adopted file can be deleted");

                    owned = (uint8_t *)malloc(sizeof adopted);
                    check(owned != NULL, "allocate an adopted file for deletion");
                    if (owned) {
                        memcpy(owned, adopted, sizeof adopted);
                        ok = isaac_fs_seed_adopt(path, owned, sizeof adopted);
                        check(ok == 1, "adopt a file that will be deleted");
                        if (!ok) free(owned);
                        FS_ATTR(path); imp_kernel32__DeleteFileA(&cpu);
                        check(cpu.EAX == 1u, "DeleteFileA removes an adopted file");
#ifdef __EMSCRIPTEN__
                        check(mallinfo().uordblks == live_before,
                              "deleting an adopted file frees its owned allocation");
#endif
                    }
                    FS_ATTR("data/adopt"); imp_kernel32__RemoveDirectoryA(&cpu);
                    check(cpu.EAX == 1u, "the rejected directory retained no caller buffer when removed");
#ifdef __EMSCRIPTEN__
                    check(mallinfo().uordblks == live_before,
                          "removing the rejected directory cannot free caller-owned data again");
#endif
                }
                isaac_fs_set_lazy_reader(NULL);
                isaac_fs_set_persist_hooks(NULL, NULL);
                memcpy(isaac_g(mbuf), "rb", 3u);
            }

            /* Round 31: one display adapter, one monitor, one mode -- what
             * GLFW's monitor poll needs so glfwGetPrimaryMonitor() is not NULL. */
            {
                extern void imp_user32__EnumDisplayDevicesW(CpuState *restrict cpu);
                extern void imp_user32__EnumDisplaySettingsW(CpuState *restrict cpu);
                uint32_t dd = dbuf + 0x800, dm = dbuf + 0x1000;
                memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, 0); isaac_w32(cpu.ESP + 8, 0);
                isaac_w32(cpu.ESP + 12, dd); isaac_w32(cpu.ESP + 16, 0);
                imp_user32__EnumDisplayDevicesW(&cpu);
                check(cpu.EAX == 1u && isaac_r32(dd) == 840u && isaac_r16(dd + 4) == '\\' && (isaac_r32(dd + 324) & 4u),
                      "adapter 0 is a primary display device named \\\\.\\DISPLAY1");
                memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, 0); isaac_w32(cpu.ESP + 8, 1);
                isaac_w32(cpu.ESP + 12, dd); isaac_w32(cpu.ESP + 16, 0);
                imp_user32__EnumDisplayDevicesW(&cpu);
                check(cpu.EAX == 0u, "there is no second adapter");
                memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, dd + 4); isaac_w32(cpu.ESP + 8, 0);
                isaac_w32(cpu.ESP + 12, dd); isaac_w32(cpu.ESP + 16, 0);
                imp_user32__EnumDisplayDevicesW(&cpu);
                check(cpu.EAX == 1u && (isaac_r32(dd + 324) & 1u), "the adapter has one active monitor");
                memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, 0); isaac_w32(cpu.ESP + 8, 0xFFFFFFFFu);
                isaac_w32(cpu.ESP + 12, dm);
                imp_user32__EnumDisplaySettingsW(&cpu);
                check(cpu.EAX == 1u && isaac_r16(dm + 68) == 220u && isaac_r32(dm + 172) == 1280u && isaac_r32(dm + 176) == 720u
                      && isaac_r32(dm + 184) == 60u && isaac_r32(dm + 168) == 32u,
                      "ENUM_CURRENT_SETTINGS is the 1280x720 32-bit 60 Hz mode");
                memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, 0); isaac_w32(cpu.ESP + 8, 1);
                isaac_w32(cpu.ESP + 12, dm);
                imp_user32__EnumDisplaySettingsW(&cpu);
                check(cpu.EAX == 0u, "and mode 1 does not exist");
            }

            /* Round 49: the imdct butterfly against the stb_vorbis formulation
             * (pointer walk from e0/e2 downwards), bit-exact on a pseudo-random
             * buffer, and the touched range as the verify mode computes it. */
            {
                uint32_t eb = ISAAC_HEAP_VA + 0x200000u, ab = ISAAC_HEAP_VA + 0x210000u;
                float *e = (float *)isaac_g(eb), *A = (float *)isaac_g(ab);
                float ref[128];
                uint32_t seed = 0x1234567u;
                for (unsigned i = 0; i < 128u; ++i) { seed = seed * 1664525u + 1013904223u; e[i] = (float)(int32_t)seed * 1e-9f; }
                for (unsigned i = 0; i < 64u; ++i) { seed = seed * 1664525u + 1013904223u; A[i] = (float)(int32_t)seed * 1e-9f; }
                memcpy(ref, e, sizeof ref);
                {   /* the source: lim 16 -> 4 iterations, e0 = e + 71, e2 = e0 + 48, A stride k1 = 2 */
                    float *e0 = ref + 71, *e2 = e0 + 48; const float *a = A; int i;
                    for (i = 16 >> 2; i > 0; --i) {
                        float k00_20, k01_21;
                        k00_20 = e0[-0] - e2[-0]; k01_21 = e0[-1] - e2[-1]; e0[-0] += e2[-0]; e0[-1] += e2[-1];
                        e2[-0] = k00_20 * a[0] - k01_21 * a[1]; e2[-1] = k01_21 * a[0] + k00_20 * a[1]; a += 2;
                        k00_20 = e0[-2] - e2[-2]; k01_21 = e0[-3] - e2[-3]; e0[-2] += e2[-2]; e0[-3] += e2[-3];
                        e2[-2] = k00_20 * a[0] - k01_21 * a[1]; e2[-3] = k01_21 * a[0] + k00_20 * a[1]; a += 2;
                        k00_20 = e0[-4] - e2[-4]; k01_21 = e0[-5] - e2[-5]; e0[-4] += e2[-4]; e0[-5] += e2[-5];
                        e2[-4] = k00_20 * a[0] - k01_21 * a[1]; e2[-5] = k01_21 * a[0] + k00_20 * a[1]; a += 2;
                        k00_20 = e0[-6] - e2[-6]; k01_21 = e0[-7] - e2[-7]; e0[-6] += e2[-6]; e0[-7] += e2[-7];
                        e2[-6] = k00_20 * a[0] - k01_21 * a[1]; e2[-7] = k01_21 * a[0] + k00_20 * a[1]; a += 2;
                        e0 -= 8; e2 -= 8;
                    }
                }
                isaac_fast_imdct_r_loop(16u, eb, 71u, 48u, ab, 2u);
                check(memcmp(e, ref, sizeof ref) == 0, "fastpath: the imdct butterfly is bit-exact against the stb_vorbis formulation");
                { uint32_t lo = 0, len = 0; isaac_fast_imdct_r_loop_range(16u, eb, 71u, 48u, &lo, &len);
                  check(lo == eb + (71u - 31u) * 4u && lo + len == eb + (71u + 48u + 1u) * 4u,
                        "fastpath: the verify range covers e0-31..e0 and e2-31..e2 (both runs of 32 floats)"); }
                { uint32_t lo = 0, len = 0;
                  check(isaac_fast_imdct_r_loop_ok(16u, eb, 71u, 48u, ab, 2u, &lo, &len) == 1 && len == 80u * 4u,
                        "fastpath: the imdct gate admits the in-heap runs and reports their extent");
                  check(isaac_fast_imdct_r_loop_ok(0u, eb, 71u, 48u, ab, 2u, &lo, &len) == 0,
                        "fastpath: the imdct gate declines an empty loop (lim < 4)");
                  check(isaac_fast_imdct_r_loop_ok(16u, 0xfffff000u, 71u, 48u, ab, 2u, &lo, &len) == 0,
                        "fastpath: the imdct gate declines a run outside guest memory"); }
            }

            /* Round 50: the whole inverse_mdct on the host -- the gate, and a
             * zero block through every step (the tables are zero too, so the
             * output is zero and nothing outside the buffer is touched) */
            {
                uint32_t fv = ISAAC_HEAP_VA + 0x220000u, bufv = ISAAC_HEAP_VA + 0x230000u, tab = ISAAC_HEAP_VA + 0x240000u;
                uint8_t *f = (uint8_t *)isaac_g(fv);
                float *buf = (float *)isaac_g(bufv);
                unsigned i;
                memset(f, 0, 0x480u);
                *(uint32_t *)(f + 0x43c) = tab;              /* A[0]: 1024 floats */
                *(uint32_t *)(f + 0x444) = tab + 0x1000u;    /* B[0] */
                *(uint32_t *)(f + 0x44c) = tab + 0x2000u;    /* C[0]: 512 floats */
                *(uint32_t *)(f + 0x45c) = tab + 0x2800u;    /* bit_reverse[0]: 256 uint16 */
                memset(isaac_g(tab), 0, 0x3000u);
                for (i = 0; i < 2048u + 8u; ++i) buf[i] = 1.0f;
                check(isaac_fast_inverse_mdct_ok(bufv, 2048u, fv, 0u) == 1, "fastpath: the inverse_mdct gate admits a 2048 block with its tables in the heap");
                check(isaac_fast_inverse_mdct_ok(bufv, 2048u, fv, 2u) == 0, "fastpath: the gate declines a blocktype past 1");
                check(isaac_fast_inverse_mdct_ok(bufv, 1000u, fv, 0u) == 0, "fastpath: the gate declines a block that is not a power of two");
                check(isaac_fast_inverse_mdct_ok(bufv, 32u, fv, 0u) == 0 && isaac_fast_inverse_mdct_ok(bufv, 16384u, fv, 0u) == 0,
                      "fastpath: the gate declines blocks outside 64..8192");
                *(uint32_t *)(f + 0x60) = tab + 0x4000u;      /* alloc_buffer */
                *(uint32_t *)(f + 0x68) = 0x100u;             /* setup_offset */
                *(uint32_t *)(f + 0x6c) = 0x1100u;            /* temp_offset: room for 0x1000 bytes of scratch */
                check(isaac_fast_inverse_mdct_ok(bufv, 2048u, fv, 0u) == 1, "fastpath: the engine's alloc_buffer (temp_alloc) path is admitted when the scratch fits");
                *(uint32_t *)(f + 0x6c) = 0x10ffu;
                check(isaac_fast_inverse_mdct_ok(bufv, 2048u, fv, 0u) == 0, "fastpath: a scratch that would reach below setup_offset (the original's NULL) is left to the lifted body");
                *(uint32_t *)(f + 0x6c) = 0x1100u;
                memset(isaac_g(tab + 0x4000u + 0x100u), 0x5a, 0x1000u);
                isaac_fast_inverse_mdct(bufv, 2048u, fv, 0u);
                for (i = 0; i < 2048u && buf[i] == 0.0f; ++i) ;
                check(i == 2048u, "fastpath: zero tables turn a block of ones into 2048 zeros");
                check(buf[2048] == 1.0f && buf[2048 + 7] == 1.0f, "fastpath: nothing past the block is written");
                check(*(uint32_t *)(f + 0x6c) == 0x1100u, "fastpath: temp_offset is left as it was (taken and given back)");
                check(*(uint8_t *)isaac_g(tab + 0x4000u + 0x100u) != 0x5au, "fastpath: the scratch went into the guest temp region, where the original puts it");
                *(uint32_t *)(f + 0x60) = 0u;
                isaac_fast_inverse_mdct(bufv, 2048u, fv, 0u);
                check(buf[0] == 0.0f && buf[2047] == 0.0f, "fastpath: without an alloc_buffer the host scratch serves");
            }

            /* Rounds 90e and 91: the CRT's x87 float->int64 (0x00af0800) and
             * float->int32 (0x00af0780). Their fallbacks test an 80-bit
             * exponent word the runtime keeps as zero and returned 0 for
             * everything; the wrappers compute fisttp's result instead. */
            {
                const double qnan = __builtin_nan(""), inf = __builtin_inf();
                check(isaac_fast_x87_trunc_i32(85.9) == 85 && isaac_fast_x87_trunc_i32(-85.9) == -85,
                      "x87 trunc32: truncates toward zero on both sides");
                check(isaac_fast_x87_trunc_i32(11.0) == 11,
                      "x87 trunc32: 11.0, log2 of a 2048-point block after floor, converts to 11");
                check(isaac_fast_x87_trunc_i32(0.99) == 0 && isaac_fast_x87_trunc_i32(-0.99) == 0
                      && isaac_fast_x87_trunc_i32(5e-324) == 0, "x87 trunc32: |d| < 1 is 0");
                check(isaac_fast_x87_trunc_i32(2147483647.9) == 2147483647 && isaac_fast_x87_trunc_i32(-2147483647.9) == -2147483647,
                      "x87 trunc32: the largest magnitudes int32 holds");
                check(isaac_fast_x87_trunc_i32(2147483648.0) == INT32_MIN && isaac_fast_x87_trunc_i32(-2147483649.0) == INT32_MIN,
                      "x87 trunc32: one past either edge is the integer indefinite 0x80000000");
                check(isaac_fast_x87_trunc_i32(qnan) == INT32_MIN && isaac_fast_x87_trunc_i32(inf) == INT32_MIN
                      && isaac_fast_x87_trunc_i32(-inf) == INT32_MIN, "x87 trunc32: NaN and both infinities are the integer indefinite");
                check(isaac_fast_x87_trunc_i64(4294967296.7) == 4294967296LL && isaac_fast_x87_trunc_i64(-4611686018427387904.0) == -4611686018427387904LL,
                      "x87 trunc64: past 32 bits, toward zero");
                check(isaac_fast_x87_trunc_i64(9223372036854775808.0) == INT64_MIN && isaac_fast_x87_trunc_i64(qnan) == INT64_MIN,
                      "x87 trunc64: 2^63 and NaN are the integer indefinite");
            }

            /* Round 92: the vertex packer's per-quad scale. Eight floats, x/y
             * alternating, divided once by the viewport (the flag byte) and
             * then multiplied by the two scale floats. A uint32 viewport with
             * the high bit set converts as unsigned. */
            {
                uint32_t elem = ISAAC_HEAP_VA + 0x270000u, scale = elem + 0x40u, end = elem + 0x24u;
                float in[8] = { 640.f, 480.f, 1280.f, 960.f, 320.f, 240.f, 160.f, 120.f };
                float mx = 2.f, my = 0.5f;
                memset(isaac_g(elem), 0x5a, 0x24u);
                memcpy(isaac_g(elem), in, sizeof in);
                *(uint8_t *)isaac_g(end - 4u) = 1;
                *(uint32_t *)isaac_g(scale + 0x10u) = 640u;
                *(uint32_t *)isaac_g(scale + 0x14u) = 480u;
                memcpy(isaac_g(scale + 0x20u), &mx, 4);
                memcpy(isaac_g(scale + 0x24u), &my, 4);
                isaac_fast_entity_quad_scale(end, scale);
                check(*(uint8_t *)isaac_g(end - 4u) == 0, "quad scale: the viewport divide runs once");
                check(*(uint8_t *)isaac_g(elem + 0x21u) == 0x5a, "quad scale: only the flag byte of the last dword is cleared");
                {
                    float got[8];
                    memcpy(got, isaac_g(elem), sizeof got);
                    check(got[0] == 2.f && got[1] == 0.5f && got[2] == 4.f && got[3] == 1.f
                          && got[4] == 1.f && got[5] == 0.25f && got[6] == 0.5f && got[7] == 0.125f,
                          "quad scale: (x/width)*mx and (y/height)*my on four corners");
                }
                isaac_fast_entity_quad_scale(end, scale);
                {
                    float got[8];
                    memcpy(got, isaac_g(elem), sizeof got);
                    check(got[0] == 4.f && got[1] == 0.25f, "quad scale: a second pass multiplies and does not divide");
                }
                *(uint8_t *)isaac_g(end - 4u) = 1;
                *(uint32_t *)isaac_g(scale + 0x10u) = 0x80000000u;
                *(uint32_t *)isaac_g(scale + 0x14u) = 0x80000000u;
                mx = 1.f; my = 1.f;
                memcpy(isaac_g(scale + 0x20u), &mx, 4);
                memcpy(isaac_g(scale + 0x24u), &my, 4);
                in[0] = 2147483648.f; in[1] = 2147483648.f;
                memcpy(isaac_g(elem), in, 8);
                isaac_fast_entity_quad_scale(end, scale);
                {
                    float got[2];
                    memcpy(got, isaac_g(elem), sizeof got);
                    check(got[0] == 1.f && got[1] == 1.f, "quad scale: a viewport with the high bit set converts as unsigned");
                }
            }

            /* Round 92: four corners of the 112-byte quad. rgb *= scalar, the
             * scalar stays, the dword after each corner is cleared. */
            {
                uint32_t quad = ISAAC_HEAP_VA + 0x271000u;
                static const uint32_t corner[] = { 0x20u, 0x34u, 0x48u, 0x5cu };
                float rgb[3] = { 1.f, 0.5f, 0.25f };
                float a = 0.5f;
                unsigned i;
                memset(isaac_g(quad), 0xab, 0x70u);
                for (i = 0; i < 4u; ++i) {
                    memcpy(isaac_g(quad + corner[i]), rgb, 12);
                    memcpy(isaac_g(quad + corner[i] + 0xcu), &a, 4);
                }
                isaac_fast_entity_quad_tint(quad);
                for (i = 0; i < 4u; ++i) {
                    float got[3], ga;
                    memcpy(got, isaac_g(quad + corner[i]), 12);
                    memcpy(&ga, isaac_g(quad + corner[i] + 0xcu), 4);
                    check(got[0] == 0.5f && got[1] == 0.25f && got[2] == 0.125f && ga == 0.5f,
                          "quad tint: rgb is multiplied by the corner scalar, which stays");
                    check(*(uint32_t *)isaac_g(quad + corner[i] + 0x10u) == 0u,
                          "quad tint: the dword after the corner is cleared");
                }
            }

            /* The post-allocation pack block: consumer vertex bytes, holes,
             * per-quad depth, scratch, and all-or-nothing rejection. */
            {
                enum { PACK_QUADS = 4, PACK_STRIDE = 116, PACK_ATTRS = 11 };
                const uint32_t arena = ISAAC_HEAP_VA + 0x274000u;
                const uint32_t frame = arena + 0x100u, self = arena + 0x200u;
                const uint32_t descriptor = arena + 0x240u, attrs = arena + 0x300u;
                const uint32_t quad = arena + 0x501u, uv = arena + 0x801u, dst = arena + 0xa01u;
                const uint32_t ox = 0x3f000000u, oy = 0xbe800000u;
                static const uint32_t formats[PACK_ATTRS] = { 1u, 7u, 2u, 5u, 3u, 6u, 4u, 8u, 5u, 7u, 6u };
                static const uint32_t targets[8] = {
                    0x00a67a6cu, 0x00a67a73u, 0x00a67a7au, 0x00a67a81u,
                    0x00a67a7au, 0x00a67a81u, 0x00a67a73u, 0x00a67a6cu
                };
                static const float translated[PACK_QUADS][8] = {
                    { 1.5f, 1.75f, 3.5f, 3.75f, 5.5f, 5.75f, 7.5f, 7.75f },
                    { 11.5f, 11.75f, 13.5f, 13.75f, 15.5f, 15.75f, 17.5f, 17.75f },
                    { 21.5f, 21.75f, 23.5f, 23.75f, 25.5f, 25.75f, 27.5f, 27.75f },
                    { 31.5f, 31.75f, 33.5f, 33.75f, 35.5f, 35.75f, 37.5f, 37.75f }
                };
                static const uint32_t depths[PACK_QUADS] = { 0x3f800000u, 0x3f7d70a4u, 0x3f7ae148u, 0x3f7851ecu };
                uint32_t saved_table[8], saved_depth = isaac_r32(0x00c798fcu);
                uint32_t saved_decrement = isaac_r32(0x00baa06cu);
                uint32_t seed[0x68u / 4u], expected_frame[0x68u / 4u];
                uint8_t expected[PACK_QUADS * 4u * PACK_STRIDE + 16u], snapshot[0x1400u];
                memcpy(saved_table, isaac_g(0x00a67bb0u), sizeof saved_table);
                memcpy(isaac_g(0x00a67bb0u), targets, sizeof targets);
                isaac_w32(0x00c798fcu, 0x3f800000u);
                isaac_w32(0x00baa06cu, 0x3c23d70au);
                memset(isaac_g(arena), 0xcc, sizeof snapshot);
                memset(seed, 0x5a, sizeof seed);
                seed[2] = seed[5] = dst;
                seed[3] = oy; seed[4] = ox; seed[6] = PACK_STRIDE * 3u;
                seed[7] = uv; seed[8] = seed[15] = quad;
                seed[9] = PACK_QUADS; seed[10] = PACK_STRIDE;
                seed[12] = quad + PACK_QUADS * 112u; seed[13] = self;
                memcpy(isaac_g(frame - 0x50u), seed, sizeof seed);
                isaac_w32(self + 0x24u, descriptor);
                isaac_w32(descriptor + 0x0cu, attrs);
                isaac_w32(descriptor + 0x10u, PACK_ATTRS);
                for (unsigned i = 0; i < PACK_ATTRS; ++i) {
                    isaac_w32(attrs + i * 8u, 0xdead0000u + i);  /* Not a format. */
                    isaac_w32(attrs + i * 8u + 4u, formats[i]);
                }
                memset(expected, 0xa5, sizeof expected);
                memset(isaac_g(dst - 8u), 0xa5, sizeof expected);
                for (unsigned q = 0; q < PACK_QUADS; ++q) {
                    for (unsigned corner = 0; corner < 4u; ++corner) {
                        unsigned id = q * 4u + corner;
                        float xy[2] = { (float)(q * 10u + corner * 2u + 1u), (float)(q * 10u + corner * 2u + 2u) };
                        uint32_t color[4] = { 0x7fa10000u + id, 0x80000000u | id, 0x7fc20000u + id, 0x3f000000u + id };
                        uint32_t texcoord[2] = { 0x7fa30000u + id, 0x80000000u | id };
                        uint8_t *vertex = expected + 8u + id * PACK_STRIDE;
                        memcpy(isaac_g(quad + q * 112u + corner * 8u), xy, 8u);
                        memcpy(isaac_g(quad + q * 112u + 0x20u + corner * 0x14u), color, 16u);
                        memcpy(isaac_g(uv + q * 36u + corner * 8u), texcoord, 8u);
                        /* Explicit consumer offsets, not another descriptor walker. */
                        memcpy(vertex + 4u, texcoord, 8u);
                        memcpy(vertex + 20u, translated[q] + corner * 2u, 8u);
                        memcpy(vertex + 28u, &depths[q], 4u);
                        memcpy(vertex + 44u, color, 16u);
                        memcpy(vertex + 80u, translated[q] + corner * 2u, 8u);
                        memcpy(vertex + 88u, &depths[q], 4u);
                        memcpy(vertex + 92u, texcoord, 8u);
                        memcpy(vertex + 100u, color, 16u);
                    }
                }
                check(isaac_fast_entity_quad_pack(frame, quad, uv, dst, PACK_STRIDE, ox, oy) == 3
                      && memcmp(isaac_g(dst - 8u), expected, sizeof expected) == 0,
                      "quad pack: mixed formats preserve holes, raw payload bits, corner order, duplicate attributes and guards");
                memcpy(expected_frame, seed, sizeof seed);
                memcpy(&expected_frame[0], &translated[3][6], 4u);
                memcpy(&expected_frame[1], &translated[3][7], 4u);
                expected_frame[5] = dst + PACK_QUADS * 4u * PACK_STRIDE;
                expected_frame[9] = 0u; expected_frame[14] = PACK_ATTRS;
                expected_frame[15] = quad + PACK_QUADS * 112u;
                check(memcmp(isaac_g(frame - 0x50u), expected_frame, sizeof expected_frame) == 0
                      && isaac_r32(0x00c798fcu) == 0x3f75c290u,
                      "quad pack: four rounded depth subtractions and final corner scratch leave cleanup metadata intact");

                /* A nonempty layout can consist entirely of reserved holes. */
                {
                    static const uint32_t holes[5] = { 1u, 2u, 3u, 4u, 8u };
                    for (unsigned i = 0; i < 5u; ++i) isaac_w32(attrs + i * 8u + 4u, holes[i]);
                    isaac_w32(descriptor + 0x10u, 5u);
                    memcpy(expected_frame, seed, sizeof seed);
                    expected_frame[6] = 44u * 3u; expected_frame[10] = 44u;
                    memcpy(isaac_g(frame - 0x50u), expected_frame, sizeof expected_frame);
                    expected_frame[5] = dst + PACK_QUADS * 4u * 44u;
                    expected_frame[9] = 0u; expected_frame[14] = 5u;
                    expected_frame[15] = quad + PACK_QUADS * 112u;
                    memset(expected, 0xa5, sizeof expected);
                    memset(isaac_g(dst - 8u), 0xa5, sizeof expected);
                    isaac_w32(0x00c798fcu, 0x3f800000u);
                    check(isaac_fast_entity_quad_pack(frame, quad, uv, dst, 44u, ox, oy) == 1
                          && memcmp(isaac_g(dst - 8u), expected, sizeof expected) == 0
                          && memcmp(isaac_g(frame - 0x50u), expected_frame, sizeof expected_frame) == 0
                          && isaac_r32(0x00c798fcu) == 0x3f75c290u,
                          "quad pack: no-position layouts still advance depth and counters without touching scratch or holes");
                }
                isaac_w32(descriptor + 0x0cu, 0u);
                isaac_w32(descriptor + 0x10u, 0u);
                memcpy(expected_frame, seed, sizeof seed);
                expected_frame[2] = expected_frame[5] = 0u;
                expected_frame[6] = expected_frame[10] = 0u;
                memcpy(isaac_g(frame - 0x50u), expected_frame, sizeof expected_frame);
                expected_frame[9] = expected_frame[14] = 0u;
                expected_frame[15] = quad + PACK_QUADS * 112u;
                isaac_w32(0x00c798fcu, 0x3f800000u);
                check(isaac_fast_entity_quad_pack(frame, quad, uv, 0u, 0u, ox, oy) == 1
                      && memcmp(isaac_g(frame - 0x50u), expected_frame, sizeof expected_frame) == 0
                      && isaac_r32(0x00c798fcu) == 0x3f75c290u,
                      "quad pack: empty zero-stride layout accepts null output and still repeats the depth subtraction");

                /* Expected bits come from native register-destination/m32
                 * ADDSS/SUBSS at MXCSR=0x1f80, not Unicorn's NaN priority.
                 * Columns: left, right, left+right, right+left, left-right. */
                {
                    static const uint32_t arithmetic[][5] = {
                        { 0x7fc12345u, 0xffc54321u, 0x7fc12345u, 0xffc54321u, 0x7fc12345u },
                        { 0x7f812345u, 0xffc54321u, 0x7fc12345u, 0xffc54321u, 0x7fc12345u },
                        { 0x7fc12345u, 0xff854321u, 0x7fc12345u, 0xffc54321u, 0x7fc12345u },
                        { 0x3f800000u, 0xff854321u, 0xffc54321u, 0xffc54321u, 0xffc54321u },
                        { 0xff854321u, 0x7fc12345u, 0xffc54321u, 0x7fc12345u, 0xffc54321u },
                        { 0xffc12345u, 0x7fc12345u, 0xffc12345u, 0x7fc12345u, 0xffc12345u },
                        { 0x7f800000u, 0xff800000u, 0xffc00000u, 0xffc00000u, 0x7f800000u },
                        { 0x7f800000u, 0x7f800000u, 0x7f800000u, 0x7f800000u, 0xffc00000u }
                    };
                    isaac_w32(descriptor + 0x0cu, attrs);
                    isaac_w32(descriptor + 0x10u, 1u);
                    isaac_w32(attrs + 4u, 5u);
                    for (unsigned i = 0; i < sizeof arithmetic / sizeof arithmetic[0]; ++i) {
                        const uint32_t *v = arithmetic[i];
                        uint32_t xy[2] = { v[1], v[0] }, vertex[3] = { v[2], v[3], v[0] };
                        uint8_t expected_bits[4u * 12u + 16u];
                        memcpy(isaac_g(frame - 0x50u), seed, sizeof seed);
                        isaac_w32(frame - 0x2cu, 1u);
                        isaac_w32(frame - 0x28u, 12u);
                        isaac_w32(frame - 0x38u, 36u);
                        isaac_w32(frame - 0x40u, v[0]);
                        isaac_w32(frame - 0x44u, v[1]);
                        isaac_w32(0x00c798fcu, v[0]);
                        isaac_w32(0x00baa06cu, v[1]);
                        memset(isaac_g(dst - 8u), 0xa5, sizeof expected_bits);
                        memset(expected_bits, 0xa5, sizeof expected_bits);
                        for (unsigned corner = 0; corner < 4u; ++corner) {
                            memcpy(isaac_g(quad + corner * 8u), xy, sizeof xy);
                            memcpy(expected_bits + 8u + corner * 12u, vertex, sizeof vertex);
                        }
                        check(isaac_fast_entity_quad_pack(frame, quad, uv, dst, 12u, v[0], v[1]) == 3
                              && memcmp(isaac_g(dst - 8u), expected_bits, sizeof expected_bits) == 0
                              && isaac_r32(frame - 0x50u) == v[2] && isaac_r32(frame - 0x4cu) == v[3]
                              && isaac_r32(0x00c798fcu) == v[4],
                              "quad pack: native SSE NaN priority, quieting, sign and infinity results reach vertices, scratch and depth");
                    }
                    isaac_w32(0x00baa06cu, 0x3c23d70au);
                }

                {
                    static const char *const rejection[] = {
                        "quad pack: invalid last format rejects before any write",
                        "quad pack: changed descriptor width rejects before any write",
                        "quad pack: stale triple stride rejects before any write",
                        "quad pack: output aliasing quad data rejects before any write",
                        "quad pack: output aliasing mutable attributes rejects before any write",
                        "quad pack: changed jump table rejects before any write",
                        "quad pack: wrapped source span rejects before any write"
                    };
                    for (unsigned i = 0; i < sizeof rejection / sizeof rejection[0]; ++i) {
                        uint32_t test_quad = quad, test_dst = dst, test_stride = PACK_STRIDE, table_before[8];
                        memcpy(isaac_g(frame - 0x50u), seed, sizeof seed);
                        isaac_w32(descriptor + 0x0cu, attrs);
                        isaac_w32(descriptor + 0x10u, PACK_ATTRS);
                        for (unsigned j = 0; j < PACK_ATTRS; ++j) isaac_w32(attrs + j * 8u + 4u, formats[j]);
                        memcpy(isaac_g(0x00a67bb0u), targets, sizeof targets);
                        isaac_w32(0x00c798fcu, 0x3f800000u);
                        switch (i) {
                        case 0u: isaac_w32(attrs + (PACK_ATTRS - 1u) * 8u + 4u, 9u); break;
                        case 1u:
                            test_stride = PACK_STRIDE + 4u;
                            isaac_w32(frame - 0x28u, test_stride);
                            isaac_w32(frame - 0x38u, test_stride * 3u);
                            break;
                        case 2u: isaac_w32(frame - 0x38u, PACK_STRIDE * 3u - 1u); break;
                        case 3u: test_dst = quad; isaac_w32(frame - 0x2cu, 1u); break;
                        case 4u: test_dst = attrs; isaac_w32(frame - 0x2cu, 1u); break;
                        case 5u: isaac_w32(0x00a67bb0u, 0x00a67a73u); break;
                        case 6u: test_quad = UINT32_MAX - 55u; break;
                        }
                        isaac_w32(frame - 0x14u, test_quad);
                        isaac_w32(frame - 0x30u, test_quad);
                        isaac_w32(frame - 0x3cu, test_dst);
                        isaac_w32(frame - 0x48u, test_dst);
                        memcpy(snapshot, isaac_g(arena), sizeof snapshot);
                        memcpy(table_before, isaac_g(0x00a67bb0u), sizeof table_before);
                        check(isaac_fast_entity_quad_pack(frame, test_quad, uv, test_dst, test_stride, ox, oy) == 0
                              && memcmp(isaac_g(arena), snapshot, sizeof snapshot) == 0
                              && isaac_r32(0x00c798fcu) == 0x3f800000u
                              && isaac_r32(0x00baa06cu) == 0x3c23d70au
                              && memcmp(isaac_g(0x00a67bb0u), table_before, sizeof table_before) == 0,
                              rejection[i]);
                    }
                }
                memcpy(isaac_g(0x00a67bb0u), saved_table, sizeof saved_table);
                isaac_w32(0x00c798fcu, saved_depth);
                isaac_w32(0x00baa06cu, saved_decrement);
            }

            /* 0x004071c0: 44 bytes, and the byte after the object stays. */
            {
                uint32_t dst = ISAAC_HEAP_VA + 0x272000u, src = dst + 0x40u;
                unsigned i;
                for (i = 0; i < 44u; ++i) *(uint8_t *)isaac_g(src + i) = (uint8_t)(i * 3u + 1u);
                memset(isaac_g(dst), 0x5a, 48u);
                check(isaac_fast_copy44_ok(dst, src), "copy44: a guest object and source are accepted");
                isaac_fast_copy44(dst, src);
                check(memcmp(isaac_g(dst), isaac_g(src), 44u) == 0, "copy44: 44 bytes are copied");
                check(*(uint8_t *)isaac_g(dst + 44u) == 0x5a, "copy44: the byte after the object is left alone");
                check(!isaac_fast_copy44_ok(dst, ISAAC_GUEST_LIMIT_VA - 8u), "copy44: a source that runs off the guest is left to the lifted body");
            }

            /* 0x00a112a0 / 0x00a11210: 36 bytes. */
            {
                uint32_t dst = ISAAC_HEAP_VA + 0x273000u, src = dst + 0x40u;
                unsigned i;
                for (i = 0; i < 36u; ++i) *(uint8_t *)isaac_g(src + i) = (uint8_t)(0xa0u + i);
                memset(isaac_g(dst), 0x11, 40u);
                check(isaac_fast_copy36_ok(dst, src), "copy36: a guest object and source are accepted");
                isaac_fast_copy36(dst, src);
                check(memcmp(isaac_g(dst), isaac_g(src), 36u) == 0, "copy36: 36 bytes are copied");
                check(*(uint8_t *)isaac_g(dst + 36u) == 0x11, "copy36: the byte after the object is left alone");
            }

            /* Round 37: the host GL cache. Renderbuffer parameters come from
             * the storage call, a framebuffer's status is remembered until
             * something that can change its completeness happens, locations
             * live until the program is linked again; anything unknown falls
             * through to the real GL. */
            {
                uint32_t v = 0, st = 0; int32_t loc = 0;
                isaac_glc_reset();
                check(!isaac_glc_rb_param(0x8D42u, &v), "gl cache: no renderbuffer bound -> the real GL answers");
                isaac_glc_rb_bind(7);
                check(!isaac_glc_rb_param(0x8D42u, &v), "gl cache: a renderbuffer without storage -> the real GL answers");
                isaac_glc_rb_storage(0x8058u, 640, 480, 0);
                check(isaac_glc_rb_param(0x8D42u, &v) && v == 640u, "gl cache: GL_RENDERBUFFER_WIDTH from the storage call");
                check(isaac_glc_rb_param(0x8D43u, &v) && v == 480u, "gl cache: GL_RENDERBUFFER_HEIGHT too");
                check(isaac_glc_rb_param(0x8D44u, &v) && v == 0x8058u, "gl cache: and the internal format");
                check(isaac_glc_rb_param(0x8D50u, &v) && v == 8u, "gl cache: GL_RGBA8 has 8 red bits");
                check(isaac_glc_rb_param(0x8D54u, &v) && v == 0u, "gl cache: and no depth bits");
                check(!isaac_glc_rb_param(0x9999u, &v), "gl cache: an unknown pname falls through");
                isaac_glc_rb_bind(8); isaac_glc_rb_storage(0x88F0u, 64, 32, 0);
                check(isaac_glc_rb_param(0x8D54u, &v) && v == 24u && isaac_glc_rb_param(0x8D55u, &v) && v == 8u,
                      "gl cache: GL_DEPTH24_STENCIL8 is 24 depth bits and 8 stencil bits");
                isaac_glc_rb_bind(7);
                check(isaac_glc_rb_param(0x8D42u, &v) && v == 640u, "gl cache: rebinding recalls the first renderbuffer");
                isaac_glc_rb_delete(7);
                check(!isaac_glc_rb_param(0x8D42u, &v), "gl cache: a deleted renderbuffer is forgotten");
                check(isaac_glc_fbo_status(0x8D40u, &st) && st == 0x8CD5u, "gl cache: the default framebuffer is complete");
                isaac_glc_fbo_bind(0x8D40u, 3);
                check(!isaac_glc_fbo_status(0x8D40u, &st), "gl cache: a fresh framebuffer asks GL");
                isaac_glc_fbo_set_status(0x8D40u, 0x8CD5u);
                check(isaac_glc_fbo_status(0x8D40u, &st) && st == 0x8CD5u, "gl cache: GL's answer is remembered");
                isaac_glc_fbo_attach(0x8D40u, 0x8CE0u, 1, 21, (0x0DE1u << 8));
                check(!isaac_glc_fbo_status(0x8D40u, &st), "gl cache: an attachment call forgets it");
                isaac_glc_fbo_set_status(0x8D40u, 0x8CD5u);
                isaac_glc_fbo_attach(0x8D40u, 0x8CE0u, 1, 21, (0x0DE1u << 8));
                check(isaac_glc_fbo_status(0x8D40u, &st) && st == 0x8CD5u, "gl cache: re-attaching the same image changes nothing (the engine does it every frame)");
                isaac_glc_fbo_attach(0x8D40u, 0x8CE0u, 1, 21, (0x0DE1u << 8) ^ 1u);
                check(!isaac_glc_fbo_status(0x8D40u, &st), "gl cache: another level of the same texture is a change");
                isaac_glc_fbo_set_status(0x8D40u, 0x8CD6u);
                isaac_glc_fbo_attach(0x8D40u, 0x8CE0u, 1, 21, (0x0DE1u << 8));
                check(isaac_glc_fbo_status(0x8D40u, &st) && st == 0x8CD5u, "gl cache: a configuration seen before is remembered when it comes back (the engine swaps textures through one attachment point)");
                isaac_glc_fbo_attach(0x8D40u, 0x8CE0u, 1, 21, (0x0DE1u << 8) ^ 1u);
                check(isaac_glc_fbo_status(0x8D40u, &st) && st == 0x8CD6u, "gl cache: each configuration keeps its own answer");
                isaac_glc_fbo_attach(0x8D40u, 0x8CE0u, 1, 23, (0x0DE1u << 8));
                isaac_glc_fbo_set_status(0x8D40u, 0x8CD5u);
                isaac_glc_tex_active(0x84C0u); isaac_glc_tex_bind(0x0DE1u, 21); isaac_glc_tex_image(0x0DE1u);
                isaac_glc_fbo_attach(0x8D40u, 0x8CE0u, 1, 21, (0x0DE1u << 8));
                check(!isaac_glc_fbo_status(0x8D40u, &st), "gl cache: a new image for a texture a remembered configuration used (not the slot's) forgets it too");
                isaac_glc_fbo_set_status(0x8D40u, 0x8CD5u);
                isaac_glc_tex_active(0x84C1u); isaac_glc_tex_bind(0x0DE1u, 22); isaac_glc_tex_image(0x0DE1u);
                check(isaac_glc_fbo_status(0x8D40u, &st), "gl cache: a new image for another texture keeps it");
                isaac_glc_tex_bind(0x0DE1u, 21); isaac_glc_tex_image(0x0DE1u);
                check(!isaac_glc_fbo_status(0x8D40u, &st), "gl cache: a new image for the attached texture forgets it");
                isaac_glc_fbo_set_status(0x8D40u, 0x8CD5u);
                isaac_glc_fbo_attach(0x8D40u, 0x8D00u, 0, 8, 0);
                isaac_glc_fbo_set_status(0x8D40u, 0x8CD5u);
                isaac_glc_rb_bind(9); isaac_glc_rb_storage(0x8058u, 8, 8, 0);
                check(isaac_glc_fbo_status(0x8D40u, &st), "gl cache: storage for another renderbuffer keeps it");
                isaac_glc_rb_bind(8); isaac_glc_rb_storage(0x88F0u, 64, 32, 0);
                check(isaac_glc_fbo_status(0x8D40u, &st), "gl cache: the same storage again for the attached renderbuffer keeps it");
                isaac_glc_rb_bind(8); isaac_glc_rb_storage(0x8058u, 16, 16, 0);
                check(!isaac_glc_fbo_status(0x8D40u, &st), "gl cache: storage for the attached renderbuffer forgets it");
                isaac_glc_fbo_set_status(0x8D40u, 0x8CD5u);
                isaac_glc_fbo_bind(0x8CA8u, 4);
                check(!isaac_glc_fbo_status(0x8CA8u, &st), "gl cache: the read binding is its own framebuffer");
                check(isaac_glc_fbo_status(0x8CA9u, &st) && st == 0x8CD5u, "gl cache: the draw binding still remembers");
                isaac_glc_tex_delete(21);
                check(!isaac_glc_fbo_status(0x8D40u, &st), "gl cache: deleting an attached texture forgets it");
                isaac_glc_fbo_set_status(0x8D40u, 0x8CD5u);
                isaac_glc_fbo_delete(3);
                check(isaac_glc_fbo_status(0x8D40u, &st) && st == 0x8CD5u, "gl cache: deleting the bound framebuffer leaves the default bound");
                isaac_glc_fbo_bind(0x8D40u, 3);
                check(!isaac_glc_fbo_status(0x8D40u, &st), "gl cache: a deleted name comes back fresh");
                {   /* round 118: a shape GL called complete is complete for other objects of that shape */
#  define TEX_AS(name, w, h) do { isaac_glc_tex_bind(0x0DE1u, (name)); isaac_glc_tex_image(0x0DE1u); isaac_glc_tex_shape(0x0DE1u, 0, 0x8058u, (w), (h)); } while (0)
#  define FBO_COLOR(fb, point, tex, level) do { isaac_glc_fbo_bind(0x8D40u, (fb)); isaac_glc_fbo_attach(0x8D40u, (point), 1, (tex), (0x0DE1u << 8) ^ (level)); } while (0)
                    isaac_glc_fbo_shape_mode(1);
                    isaac_glc_tex_active(0x84C0u);
                    TEX_AS(31, 442, 286); TEX_AS(32, 442, 286); TEX_AS(33, 442, 287); TEX_AS(34, 442, 287);
                    FBO_COLOR(40, 0x8CE0u, 31, 0);
                    check(!isaac_glc_fbo_status(0x8D40u, &st), "fbo shape: a shape not seen before asks GL");
                    isaac_glc_fbo_set_status(0x8D40u, 0x8CD5u);
                    FBO_COLOR(41, 0x8CE0u, 32, 0);
                    uint32_t h0 = isaac_glc_fbo_shape_hits();
                    check(isaac_glc_fbo_status(0x8D40u, &st) && st == 0x8CD5u && isaac_glc_fbo_shape_hits() == h0 + 1u,
                          "fbo shape: another framebuffer with another texture of that format and size is complete without asking");
                    check(isaac_glc_fbo_status(0x8D40u, &st) && st == 0x8CD5u && isaac_glc_fbo_shape_hits() == h0 + 1u,
                          "fbo shape: and then remembers it as its own");
                    FBO_COLOR(42, 0x8CE0u, 33, 0);
                    check(!isaac_glc_fbo_status(0x8D40u, &st), "fbo shape: a texture one row taller asks GL");
                    isaac_glc_fbo_set_status(0x8D40u, 0x8CD6u);
                    FBO_COLOR(45, 0x8CE0u, 34, 0);
                    check(!isaac_glc_fbo_status(0x8D40u, &st), "fbo shape: an answer other than complete is not passed on to the shape");
                    FBO_COLOR(43, 0x8CE0u, 32, 1);
                    check(!isaac_glc_fbo_status(0x8D40u, &st), "fbo shape: another level of the texture asks GL");
                    FBO_COLOR(44, 0x8CE1u, 32, 0);
                    check(!isaac_glc_fbo_status(0x8D40u, &st), "fbo shape: the same texture at another attachment point asks GL");
                    /* a texture whose image came by a call that does not say what it is */
                    isaac_glc_tex_bind(0x0DE1u, 35); isaac_glc_tex_image(0x0DE1u);
                    FBO_COLOR(46, 0x8CE0u, 35, 0);
                    check(!isaac_glc_fbo_status(0x8D40u, &st), "fbo shape: a texture whose image was not seen asks GL");
                    /* colour and a depth-stencil renderbuffer */
                    isaac_glc_rb_bind(12); isaac_glc_rb_storage(0x88F0u, 442, 286, 0);
                    isaac_glc_rb_bind(13); isaac_glc_rb_storage(0x88F0u, 442, 286, 0);
                    isaac_glc_rb_bind(14); isaac_glc_rb_storage(0x81A5u, 442, 286, 0);
                    isaac_glc_rb_bind(15); isaac_glc_rb_storage(0x88F0u, 442, 286, 4);
                    FBO_COLOR(47, 0x8CE0u, 31, 0); isaac_glc_fbo_attach(0x8D40u, 0x821Au, 0, 12, 0);
                    check(!isaac_glc_fbo_status(0x8D40u, &st), "fbo shape: colour with a depth-stencil renderbuffer is another shape");
                    isaac_glc_fbo_set_status(0x8D40u, 0x8CD5u);
                    FBO_COLOR(48, 0x8CE0u, 32, 0); isaac_glc_fbo_attach(0x8D40u, 0x821Au, 0, 13, 0);
                    check(isaac_glc_fbo_status(0x8D40u, &st) && st == 0x8CD5u, "fbo shape: the same with another renderbuffer of that storage is complete");
                    FBO_COLOR(49, 0x8CE0u, 32, 0); isaac_glc_fbo_attach(0x8D40u, 0x821Au, 0, 14, 0);
                    check(!isaac_glc_fbo_status(0x8D40u, &st), "fbo shape: a renderbuffer of another format asks GL");
                    FBO_COLOR(52, 0x8CE0u, 32, 0); isaac_glc_fbo_attach(0x8D40u, 0x821Au, 0, 15, 0);
                    check(!isaac_glc_fbo_status(0x8D40u, &st), "fbo shape: a renderbuffer with another sample count asks GL");
                    /* depth and stencil as two attachments: one image, or two */
                    FBO_COLOR(53, 0x8CE0u, 31, 0); isaac_glc_fbo_attach(0x8D40u, 0x8D00u, 0, 12, 0); isaac_glc_fbo_attach(0x8D40u, 0x8D20u, 0, 12, 0);
                    check(!isaac_glc_fbo_status(0x8D40u, &st), "fbo shape: (depth and stencil attached apart, one renderbuffer: a new shape)");
                    isaac_glc_fbo_set_status(0x8D40u, 0x8CD5u);
                    FBO_COLOR(54, 0x8CE0u, 32, 0); isaac_glc_fbo_attach(0x8D40u, 0x8D00u, 0, 13, 0); isaac_glc_fbo_attach(0x8D40u, 0x8D20u, 0, 13, 0);
                    check(isaac_glc_fbo_status(0x8D40u, &st) && st == 0x8CD5u, "fbo shape: depth and stencil on one renderbuffer again is complete");
                    FBO_COLOR(55, 0x8CE0u, 32, 0); isaac_glc_fbo_attach(0x8D40u, 0x8D00u, 0, 12, 0); isaac_glc_fbo_attach(0x8D40u, 0x8D20u, 0, 13, 0);
                    check(!isaac_glc_fbo_status(0x8D40u, &st), "fbo shape: depth on one renderbuffer and stencil on another of that storage asks GL");
                    /* the switch, a new image, a deleted texture */
                    isaac_glc_fbo_shape_mode(0);
                    FBO_COLOR(50, 0x8CE0u, 32, 0);
                    check(!isaac_glc_fbo_status(0x8D40u, &st), "fbo shape: with ISAAC_GL_FBO_SHAPE=0 GL is asked");
                    isaac_glc_fbo_shape_mode(1);
                    check(isaac_glc_fbo_status(0x8D40u, &st) && st == 0x8CD5u, "fbo shape: (and answered again with it on)");
                    TEX_AS(32, 100, 100);
                    check(!isaac_glc_fbo_status(0x8D40u, &st), "fbo shape: a new image of another size for the attached texture asks GL");
                    TEX_AS(32, 442, 286);
                    check(isaac_glc_fbo_status(0x8D40u, &st) && st == 0x8CD5u, "fbo shape: the first size again is complete");
                    isaac_glc_tex_delete(32);
                    isaac_glc_tex_bind(0x0DE1u, 32); isaac_glc_tex_image(0x0DE1u);
                    FBO_COLOR(51, 0x8CE0u, 32, 0);
                    check(!isaac_glc_fbo_status(0x8D40u, &st), "fbo shape: a deleted texture leaves no shape to its name");
                    /* two names on one entry of the table: the first is no longer known */
                    TEX_AS(31, 442, 286); TEX_AS(31 + 4096, 442, 286);
                    FBO_COLOR(56, 0x8CE0u, 31, 0);
                    check(!isaac_glc_fbo_status(0x8D40u, &st), "fbo shape: a texture whose entry another name took asks GL");
                    FBO_COLOR(57, 0x8CE0u, 31 + 4096, 0);
                    check(isaac_glc_fbo_status(0x8D40u, &st) && st == 0x8CD5u, "fbo shape: and the one that took it is known");
                    /* a level other than 0 is never answered by shape, even once GL has called one complete */
                    TEX_AS(36, 300, 200); TEX_AS(37, 300, 200);
                    FBO_COLOR(58, 0x8CE0u, 36, 1);
                    check(!isaac_glc_fbo_status(0x8D40u, &st), "fbo shape: (level 1 of a texture asks GL)");
                    isaac_glc_fbo_set_status(0x8D40u, 0x8CD5u);
                    FBO_COLOR(59, 0x8CE0u, 37, 1);
                    check(!isaac_glc_fbo_status(0x8D40u, &st), "fbo shape: level 1 of another texture of that size asks GL too");
                    /* an image given by a call that does not say what it is: the shape seen before is forgotten */
                    FBO_COLOR(60, 0x8CE0u, 36, 0);
                    check(!isaac_glc_fbo_status(0x8D40u, &st), "fbo shape: (a 300 by 200 texture at level 0: a new shape)");
                    isaac_glc_fbo_set_status(0x8D40u, 0x8CD5u);
                    isaac_glc_tex_bind(0x0DE1u, 37); isaac_glc_tex_image(0x0DE1u);
                    FBO_COLOR(61, 0x8CE0u, 37, 0);
                    check(!isaac_glc_fbo_status(0x8D40u, &st), "fbo shape: a texture given a new image of unknown size is not known by its old one");
                    /* a deleted texture's name, attached with no new image */
                    TEX_AS(38, 300, 200);
                    isaac_glc_tex_delete(38);
                    FBO_COLOR(62, 0x8CE0u, 38, 0);
                    check(!isaac_glc_fbo_status(0x8D40u, &st), "fbo shape: the name of a deleted texture has no shape");
                    TEX_AS(38, 300, 200);
                    check(isaac_glc_fbo_status(0x8D40u, &st) && st == 0x8CD5u, "fbo shape: (and with an image of that size again it is complete)");
                    isaac_glc_fbo_bind(0x8D40u, 3);
#  undef TEX_AS
#  undef FBO_COLOR
                }
                check(!isaac_glc_loc_get(5, 1, "Transform", &loc), "gl cache: an unknown uniform asks GL");
                isaac_glc_loc_put(5, 1, "Transform", 3);
                check(isaac_glc_loc_get(5, 1, "Transform", &loc) && loc == 3, "gl cache: the uniform location is remembered");
                check(!isaac_glc_loc_get(5, 0, "Transform", &loc), "gl cache: attribs and uniforms are separate");
                check(!isaac_glc_loc_get(6, 1, "Transform", &loc), "gl cache: programs are separate");
                isaac_glc_loc_put(5, 1, "Missing", -1);
                check(isaac_glc_loc_get(5, 1, "Missing", &loc) && loc == -1, "gl cache: -1 is an answer too");
                isaac_glc_loc_put(6, 0, "Position", 0);
                isaac_glc_loc_flush(5);
                check(!isaac_glc_loc_get(5, 1, "Transform", &loc), "gl cache: a link forgets the program's names");
                check(isaac_glc_loc_get(6, 0, "Position", &loc) && loc == 0, "gl cache: and keeps the other program's");
                { char longname[80]; memset(longname, 'a', 79); longname[79] = 0;
                  isaac_glc_loc_put(5, 1, longname, 1);
                  check(!isaac_glc_loc_get(5, 1, longname, &loc), "gl cache: a long name falls through"); }
                isaac_glc_reset();
            }

            /* Round 31: a file the guest writes reaches the persist hook on
             * fclose with its bytes and key; a delete reaches the unlink hook. */
            {
                typedef int (*persist_fn)(const char *, const char *, const uint8_t *, uint32_t);
                typedef int (*unlink_fn)(const char *, const char *);
                extern void isaac_fs_set_persist_hooks(persist_fn, unlink_fn);
                extern uint32_t isaac_fs_persisted(void);
                extern uint32_t isaac_fs_unlinked(void);
                isaac_fs_set_persist_hooks(selftest_persist, selftest_unlink);
                uint32_t p0 = isaac_fs_persisted(), u0 = isaac_fs_unlinked();
                g_persist_calls = 0; g_persist_len = 0; g_persist_key[0] = 0; g_unlink_calls = 0;
                uint32_t sbuf = dbuf + 0x500, sdata = dbuf + 0x600;
                const char *sp = "./Documents/My Games/Binding of Isaac Repentance+/persistentgamedata1.dat";
                for (unsigned i = 0; ; ++i) { *(uint8_t *)isaac_g(sbuf + i) = (uint8_t)sp[i]; if (!sp[i]) break; }
                *(uint8_t *)isaac_g(mbuf) = 'w'; *(uint8_t *)isaac_g(mbuf + 1) = 'b'; *(uint8_t *)isaac_g(mbuf + 2) = 0;
                memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, sbuf); isaac_w32(cpu.ESP + 8, mbuf);
                imp_api_ms_win_crt_stdio__fopen(&cpu);
                uint32_t sfh = cpu.EAX;
                check(sfh != 0, "a save file opens for writing under Documents");
                for (unsigned i = 0; i < 5; ++i) *(uint8_t *)isaac_g(sdata + i) = (uint8_t)('A' + i);
                memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, sdata); isaac_w32(cpu.ESP + 8, 1);
                isaac_w32(cpu.ESP + 12, 5); isaac_w32(cpu.ESP + 16, sfh);
                imp_api_ms_win_crt_stdio__fwrite(&cpu);
                check(cpu.EAX == 5u, "fwrite stores five bytes");
                check(g_persist_calls == 0, "nothing reaches the host before the close");
                memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, sfh);
                imp_api_ms_win_crt_stdio__fclose(&cpu);
                check(g_persist_calls == 1 && g_persist_len == 5 && memcmp(g_persist_data, "ABCDE", 5) == 0,
                      "fclose hands the written bytes to the persist hook");
                check(strstr(g_persist_key, "persistentgamedata1.dat") != NULL, "with the file's key");
                check(isaac_fs_persisted() == p0 + 1, "and the persisted count rises");
                FS_ATTR("./Documents/My Games/Binding of Isaac Repentance+/persistentgamedata1.dat"); imp_kernel32__DeleteFileA(&cpu);
                check(cpu.EAX == 1u && g_unlink_calls == 1 && isaac_fs_unlinked() == u0 + 1, "DeleteFileA reaches the unlink hook");

                /* Release 30: MoveFileExA unlinks old key and persists new key */
                {
                    const char *tmp_p = "./Documents/My Games/Binding of Isaac Repentance+/save.tmp";
                    const char *dst_p = "./Documents/My Games/Binding of Isaac Repentance+/save.dat";
                    uint32_t tbuf = dbuf + 0x500, db2 = dbuf + 0x580;
                    memcpy(isaac_g(tbuf), tmp_p, strlen(tmp_p) + 1);
                    memcpy(isaac_g(db2), dst_p, strlen(dst_p) + 1);
                    memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                    isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, tbuf); isaac_w32(cpu.ESP + 8, mbuf);
                    imp_api_ms_win_crt_stdio__fopen(&cpu);
                    uint32_t tfh = cpu.EAX;
                    memcpy(isaac_g(sdata), "XYZ", 3);
                    memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                    isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, sdata); isaac_w32(cpu.ESP + 8, 1);
                    isaac_w32(cpu.ESP + 12, 3); isaac_w32(cpu.ESP + 16, tfh);
                    imp_api_ms_win_crt_stdio__fwrite(&cpu);
                    memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                    isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, tfh);
                    imp_api_ms_win_crt_stdio__fclose(&cpu);
                    int pc_before = g_persist_calls, uc_before = g_unlink_calls;
                    g_persist_key[0] = 0; g_unlink_key[0] = 0; g_persist_len = 0;
                    memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                    isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, tbuf); isaac_w32(cpu.ESP + 8, db2); isaac_w32(cpu.ESP + 12, 0);
                    imp_kernel32__MoveFileExA(&cpu);
                    check(cpu.EAX == 1u && g_unlink_calls == uc_before + 1 && strstr(g_unlink_key, "save.tmp") != NULL,
                          "MoveFileExA unlinks the old key");
                    check(g_persist_calls == pc_before + 1 && strstr(g_persist_key, "save.dat") != NULL &&
                          g_persist_len == 3 && memcmp(g_persist_data, "XYZ", 3) == 0,
                          "MoveFileExA persists the renamed file under the new key");
                    FS_ATTR("./Documents/My Games/Binding of Isaac Repentance+/save.dat"); imp_kernel32__DeleteFileA(&cpu);
                }

                /* Release 30: HasModData / RemoveModData "//data/..." paths get "c:/isaac/"
                 * drive prefix in isaac_fs_plain_path_arg so 0x00a17180 takes its direct-disk
                 * _access() branch while "//mods/..." stays relative for the mount index. */
                {
                    extern void isaac_fs_plain_path_arg(CpuState *restrict cpu);
                    extern int isaac_fs_exists_guest_path(uint32_t path_va);
                    const char *mp = "//data/fiendfolio-reloaded/save1.dat";
                    uint32_t mpva = dbuf + 0x500;
                    memcpy(isaac_g(mpva), mp, strlen(mp) + 1);
                    g_persist_key[0] = 0;
                    memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                    isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, mpva); isaac_w32(cpu.ESP + 8, mbuf);
                    imp_api_ms_win_crt_stdio__fopen(&cpu);
                    uint32_t mfh = cpu.EAX;
                    memcpy(isaac_g(sdata), "{}", 2);
                    memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                    isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, sdata); isaac_w32(cpu.ESP + 8, 1);
                    isaac_w32(cpu.ESP + 12, 2); isaac_w32(cpu.ESP + 16, mfh);
                    imp_api_ms_win_crt_stdio__fwrite(&cpu);
                    memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                    isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, mfh);
                    imp_api_ms_win_crt_stdio__fclose(&cpu);
                    check(strcmp(g_persist_key, "c:/isaac/data/fiendfolio-reloaded/save1.dat") == 0,
                          "SaveModData //data/... path persists under c:/isaac/data/...");

                    memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                    isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, mpva);
                    isaac_fs_plain_path_arg(&cpu);
                    uint32_t out_va = isaac_r32(cpu.ESP + 4);
                    check(out_va != mpva && strcmp((const char *)isaac_g(out_va), "c:/isaac/data/fiendfolio-reloaded/save1.dat") == 0,
                          "isaac_fs_plain_path_arg gives //data/... the c:/isaac/ drive prefix");
                    check(isaac_fs_exists_guest_path(out_va) == 1,
                          "rewritten //data/... path resolves to the saved mod file via _access");

                    const char *mp_mix = "//Data\\MyMod//save2.dat";
                    memcpy(isaac_g(mpva), mp_mix, strlen(mp_mix) + 1);
                    memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                    isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, mpva);
                    isaac_fs_plain_path_arg(&cpu);
                    check(strcmp((const char *)isaac_g(isaac_r32(cpu.ESP + 4)), "c:/isaac/Data/MyMod/save2.dat") == 0,
                          "isaac_fs_plain_path_arg handles mixed-case //Data\\\\... separators");

                    const char *mod_p = "//mods/fiendfolio-reloaded//metadata.xml";
                    memcpy(isaac_g(mpva), mod_p, strlen(mod_p) + 1);
                    memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                    isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, mpva);
                    isaac_fs_plain_path_arg(&cpu);
                    check(strcmp((const char *)isaac_g(isaac_r32(cpu.ESP + 4)), "mods/fiendfolio-reloaded/metadata.xml") == 0,
                          "isaac_fs_plain_path_arg keeps //mods/... relative for the mount index");

                    const char *non_data = "//data_other/foo.xml";
                    memcpy(isaac_g(mpva), non_data, strlen(non_data) + 1);
                    memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                    isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, mpva);
                    isaac_fs_plain_path_arg(&cpu);
                    check(strcmp((const char *)isaac_g(isaac_r32(cpu.ESP + 4)), "data_other/foo.xml") == 0,
                          "isaac_fs_plain_path_arg does not prefix non-data directory //data_other/...");

                    memcpy(isaac_g(mpva), mp, strlen(mp) + 1);
                    int uc_rem = g_unlink_calls;
                    g_unlink_key[0] = 0;
                    memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                    isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, mpva);
                    imp_api_ms_win_crt_filesystem__remove(&cpu);
                    check(cpu.EAX == 0u && g_unlink_calls == uc_rem + 1 &&
                          strcmp(g_unlink_key, "c:/isaac/data/fiendfolio-reloaded/save1.dat") == 0 &&
                          isaac_fs_exists_guest_path(out_va) == 0,
                          "remove(//data/...) unlinks and deletes the mod save");
                }

                isaac_fs_set_persist_hooks(NULL, NULL);
                *(uint8_t *)isaac_g(mbuf) = 'r'; *(uint8_t *)isaac_g(mbuf + 1) = 'b'; *(uint8_t *)isaac_g(mbuf + 2) = 0;   /* the tests below reopen with "rb" */
            }

            /* lazy: bytes come from the reader on first open, once */
            isaac_fs_set_lazy_reader(selftest_lazy_reader);
            g_lazy_calls = 0; g_lazy_src[0] = 0;
            check(isaac_fs_seed_lazy("data/Lazy.bin", 6) == 1, "a lazy entry registers with its size");
            check(g_lazy_calls == 0, "registering a lazy entry reads nothing");
            FS_ATTR("data/lazy.bin"); imp_kernel32__GetFileAttributesA(&cpu);
            check(cpu.EAX != 0xFFFFFFFFu, "the lazy entry is visible to stat before any read");
            uint32_t before_loads = isaac_fs_lazy_loads();
            for (int round = 0; round < 2; round++) {
                const char *lp = "data/lazy.bin";
                for (unsigned i = 0; ; ++i) { *(uint8_t *)isaac_g(pbuf + i) = (uint8_t)lp[i]; if (!lp[i]) break; }
                memset(&cpu, 0, sizeof cpu);
                cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                isaac_w32(cpu.ESP, 0xDEADBEEF);
                isaac_w32(cpu.ESP + 4, pbuf);
                isaac_w32(cpu.ESP + 8, mbuf);
                imp_api_ms_win_crt_stdio__fopen(&cpu);
                uint32_t lh = cpu.EAX;
                memset(&cpu, 0, sizeof cpu);
                cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                isaac_w32(cpu.ESP, 0xDEADBEEF);
                isaac_w32(cpu.ESP + 4, rbuf);
                isaac_w32(cpu.ESP + 8, 1);
                isaac_w32(cpu.ESP + 12, 6);
                isaac_w32(cpu.ESP + 16, lh);
                imp_api_ms_win_crt_stdio__fread(&cpu);
                if (round == 0)
                    check(lh && cpu.EAX == 6 && memcmp(isaac_g(rbuf), "LAZY!!", 6) == 0,
                          "fread of a lazy entry returns the reader's bytes");
                memset(&cpu, 0, sizeof cpu);
                cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                isaac_w32(cpu.ESP, 0xDEADBEEF);
                isaac_w32(cpu.ESP + 4, lh);
                imp_api_ms_win_crt_stdio__fclose(&cpu);
            }
            check(g_lazy_calls == 1 && isaac_fs_lazy_loads() == before_loads + 1,
                  "the reader ran exactly once across two opens (bytes are kept)");
            check(strcmp(g_lazy_src, "data/Lazy.bin") == 0,
                  "the reader receives the seed path verbatim (case kept), not the normalised key");
            isaac_fs_set_lazy_reader(NULL);

            /* Round 24e/26: a windowed lazy file. 3 MB served through a C
             * positional reader in 1 MB windows: a read across the first
             * window edge and one across the file's short last window must be
             * byte-exact (the string table is the last entry of a 604 MB
             * archive), and the entry must never be loaded whole. */
            {
                extern void isaac_fs_set_lazy_preader(int (*fn)(const char *, uint8_t *, uint32_t, uint32_t));
                extern void isaac_fs_set_window_min(uint32_t bytes);
                extern uint32_t isaac_fs_lazy_windowed(void);
                uint32_t big = ISAAC_HEAP_VA + 0x100000u;      /* 300 KB of guest scratch */
                isaac_fs_set_lazy_preader(selftest_preader);
                isaac_fs_set_window_min(1u);
#ifdef __EMSCRIPTEN__
                size_t live_before_windows = mallinfo().uordblks;
#endif
                check(isaac_fs_seed_lazy("data/Win.bin", WIN_FILE_SIZE) == 1, "a 3 MB lazy entry registers by size");
                uint32_t wbefore = isaac_fs_lazy_windowed(), pbefore = g_pread_calls;
                const char *wp = "data/Win.bin";
                for (unsigned i = 0; ; ++i) { *(uint8_t *)isaac_g(pbuf + i) = (uint8_t)wp[i]; if (!wp[i]) break; }
                memset(&cpu, 0, sizeof cpu);
                cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                isaac_w32(cpu.ESP, 0xDEADBEEF);
                isaac_w32(cpu.ESP + 4, pbuf);
                isaac_w32(cpu.ESP + 8, mbuf);
                imp_api_ms_win_crt_stdio__fopen(&cpu);
                uint32_t wh = cpu.EAX;
                check(wh != 0 && g_pread_calls == pbefore, "opening it fetches nothing: bytes come on the first read");
                static const struct { uint32_t off, len; const char *what; } reads[] = {
                    { 1047000u, 4000u, "a read across the first 1 MB window edge is byte-exact" },
                    { WIN_FILE_SIZE - 300000u, 300000u, "a read across the short last window is byte-exact" },
                    { 5u, 3u, "a small read far back lands in a still-resident window, byte-exact" },
                };
                for (unsigned r = 0; r < sizeof reads / sizeof reads[0]; ++r) {
                    memset(&cpu, 0, sizeof cpu);
                    cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                    isaac_w32(cpu.ESP, 0xDEADBEEF);
                    isaac_w32(cpu.ESP + 4, wh);
                    isaac_w32(cpu.ESP + 8, reads[r].off);
                    isaac_w32(cpu.ESP + 12, 0);                       /* SEEK_SET */
                    imp_api_ms_win_crt_stdio__fseek(&cpu);
                    memset(&cpu, 0, sizeof cpu);
                    cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                    isaac_w32(cpu.ESP, 0xDEADBEEF);
                    isaac_w32(cpu.ESP + 4, big);
                    isaac_w32(cpu.ESP + 8, 1);
                    isaac_w32(cpu.ESP + 12, reads[r].len);
                    isaac_w32(cpu.ESP + 16, wh);
                    imp_api_ms_win_crt_stdio__fread(&cpu);
                    int exact = (cpu.EAX == reads[r].len);
                    for (uint32_t i = 0; exact && i < reads[r].len; ++i)
                        if (*(uint8_t *)isaac_g(big + i) != win_byte(reads[r].off + i)) exact = 0;
                    check(exact, reads[r].what);
                }
                check(g_pread_calls - pbefore >= 3u && g_pread_calls - pbefore <= 6u,
                      "the three reads cost a handful of window refills, not one host read per fread");
                check(isaac_fs_lazy_windowed() == wbefore + 1, "the entry was served windowed, never loaded whole");
                { extern void isaac_fs_window_stats(uint32_t *, uint32_t *); uint32_t wf = 0, wh2 = 0; isaac_fs_window_stats(&wf, &wh2);
                  check(g_pread_calls - pbefore == 3u, "round 41: three windows touched, three host reads -- the far-back read found window 0 still resident (LRU slots, not two)");
                  check(wf >= 3u && wh2 >= 1u, "round 41: the window census counts the fills and the resident hits"); }
                memset(&cpu, 0, sizeof cpu);
                cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                isaac_w32(cpu.ESP, 0xDEADBEEF);
                isaac_w32(cpu.ESP + 4, wh);
                imp_api_ms_win_crt_stdio__fclose(&cpu);
                static const uint8_t replacement[] = { 0x71, 0x00, 0xc3, 0x22, 0xfe };
#ifdef __EMSCRIPTEN__
                size_t live_before_owned = mallinfo().uordblks;
#endif
                uint8_t *owned = (uint8_t *)malloc(sizeof replacement);
                check(owned != NULL, "allocate replacement for cached lazy windows");
                if (owned) {
                    memcpy(owned, replacement, sizeof replacement);
#ifdef __EMSCRIPTEN__
                    size_t owned_charge = mallinfo().uordblks - live_before_owned;
#endif
                    int ok = isaac_fs_seed_adopt(wp, owned, sizeof replacement);
                    check(ok == 1, "adopt replaces a windowed lazy file");
                    if (!ok) free(owned);
#ifdef __EMSCRIPTEN__
                    check(mallinfo().uordblks == live_before_windows + owned_charge,
                          "adoption releases cached windows and the old lazy source");
#endif
                    uint32_t reads_before = g_pread_calls;
                    check(selftest_fs_read_is(pbuf, wp, replacement, sizeof replacement) &&
                          g_pread_calls == reads_before,
                          "replacing a windowed file reads adopted bytes without another host pread");
                    FS_ATTR(wp); imp_kernel32__DeleteFileA(&cpu);
                    check(cpu.EAX == 1u, "delete the adopted window replacement");
#ifdef __EMSCRIPTEN__
                    check(mallinfo().uordblks == live_before_windows,
                          "the adopted window replacement leaves no host allocations after deletion");
#endif
                }
                memcpy(isaac_g(mbuf), "rb", 3u);
                /* Round 99: a WAV header overlay (<archive>.ovl) beside a windowed file.
                 * Its blocks hold bytes no window has (ovl_byte), so where each byte came
                 * from is visible: a read inside a block costs no host read, any other
                 * read goes through the windows, and with lazy samples off (or in a fill,
                 * test_lazy_sound) the overlay is not used at all. */
                {
                    extern void isaac_fs_overlay_stats(uint32_t *attached, uint32_t *hits, uint64_t *bytes);
                    extern int isaac_fs_overlay_allowed(void);
                    #define OVL_BYTE(o) ((uint8_t)((o) * 13u + 5u))
                    static uint8_t ov[28 + 1024 + 1000];
                    static const uint32_t head[7] = { 0x4c564f49u /* "IOVL" */, 1u, 2u, 2048u, 1024u, 1500000u, 1000u };
                    for (int i = 0; i < 7; ++i) { uint32_t v = head[i]; ov[i * 4] = (uint8_t)v; ov[i * 4 + 1] = (uint8_t)(v >> 8); ov[i * 4 + 2] = (uint8_t)(v >> 16); ov[i * 4 + 3] = (uint8_t)(v >> 24); }
                    for (uint32_t i = 0; i < 1024u; ++i) ov[28 + i] = OVL_BYTE(2048u + i);
                    for (uint32_t i = 0; i < 1000u; ++i) ov[28 + 1024 + i] = OVL_BYTE(1500000u + i);
                    isaac_snd_lazy_set_mode(1);
                    check(isaac_fs_seed("data/Ovl.bin.ovl", ov, sizeof ov) == 1 && isaac_fs_seed_lazy("data/Ovl.bin", WIN_FILE_SIZE) == 1,
                          "overlay: a windowed file and its header overlay are seeded");
                    const char *op = "data/Ovl.bin";
                    for (unsigned i = 0; ; ++i) { *(uint8_t *)isaac_g(pbuf + i) = (uint8_t)op[i]; if (!op[i]) break; }
                    memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                    isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, pbuf); isaac_w32(cpu.ESP + 8, mbuf);
                    imp_api_ms_win_crt_stdio__fopen(&cpu);
                    uint32_t oh = cpu.EAX;
                    uint32_t att0 = 0, hits0 = 0; uint64_t by0 = 0;
                    isaac_fs_overlay_stats(&att0, &hits0, &by0);
                    /* read [off, off + len) and say whether every byte is the overlay's (1), the window's (2), or neither (0) */
                    #define OVL_READ(off, len, out) do { \
                        memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000; \
                        isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, oh); isaac_w32(cpu.ESP + 8, (off)); isaac_w32(cpu.ESP + 12, 0); \
                        imp_api_ms_win_crt_stdio__fseek(&cpu); \
                        memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000; \
                        isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, big); isaac_w32(cpu.ESP + 8, 1); \
                        isaac_w32(cpu.ESP + 12, (len)); isaac_w32(cpu.ESP + 16, oh); \
                        imp_api_ms_win_crt_stdio__fread(&cpu); \
                        int ov_ = cpu.EAX == (len), wn_ = cpu.EAX == (len); \
                        for (uint32_t i_ = 0; i_ < (len); ++i_) { uint8_t b_ = *(uint8_t *)isaac_g(big + i_); \
                            if (b_ != OVL_BYTE((off) + i_)) ov_ = 0; if (b_ != win_byte((off) + i_)) wn_ = 0; } \
                        (out) = ov_ ? 1 : wn_ ? 2 : 0; } while (0)
                    int src1, src2, src3, src4, src5;
                    uint32_t p0 = g_pread_calls;
                    OVL_READ(2048u, 1024u, src1);
                    OVL_READ(2100u, 100u, src2);
                    check(oh && src1 == 1 && src2 == 1 && g_pread_calls == p0,
                          "overlay: a block, and a read inside it, come from the overlay with no host read");
                    OVL_READ(3000u, 100u, src3);
                    check(src3 == 2 && g_pread_calls == p0 + 1u, "overlay: a read crossing a block's end goes through a window");
                    OVL_READ(1500500u, 500u, src4);
                    uint32_t att1 = 0, hits1 = 0; uint64_t by1 = 0;
                    isaac_fs_overlay_stats(&att1, &hits1, &by1);
                    check(src4 == 1 && att1 == att0 + 1u && hits1 == hits0 + 3u && by1 == by0 + 1624u,
                          "overlay: the second block too; one overlay attached, three reads (1,624 bytes) answered by it");
                    isaac_snd_lazy_set_mode(0);
                    OVL_READ(1500000u, 100u, src5);
                    check(!isaac_fs_overlay_allowed() && src5 == 2, "overlay: with lazy samples off it is not used (the window's bytes)");
                    isaac_snd_lazy_set_mode(1);
                    memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                    isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, oh);
                    imp_api_ms_win_crt_stdio__fclose(&cpu);
                    /* malformed overlays are refused: a wrong magic, and blocks out of order */
                    static uint8_t bad1[28 + 8], bad2[28 + 8];
                    static const uint32_t head1[7] = { 0x4c564f58u /* "XOVL" */, 1u, 2u, 2048u, 4u, 4096u, 4u };   /* in order, wrong magic */
                    static const uint32_t head2[7] = { 0x4c564f49u, 1u, 2u, 4096u, 4u, 2048u, 4u };                /* right magic, out of order */
                    for (int i = 0; i < 7; ++i) {
                        uint32_t v = head1[i], u = head2[i];
                        bad1[i * 4] = (uint8_t)v; bad1[i * 4 + 1] = (uint8_t)(v >> 8); bad1[i * 4 + 2] = (uint8_t)(v >> 16); bad1[i * 4 + 3] = (uint8_t)(v >> 24);
                        bad2[i * 4] = (uint8_t)u; bad2[i * 4 + 1] = (uint8_t)(u >> 8); bad2[i * 4 + 2] = (uint8_t)(u >> 16); bad2[i * 4 + 3] = (uint8_t)(u >> 24);
                    }
                    static const struct { const char *path; const uint8_t *blob; } bads[2] = { { "data/BadA.bin", bad1 }, { "data/BadB.bin", bad2 } };
                    for (int k = 0; k < 2; ++k) {
                        char ovp[64]; snprintf(ovp, sizeof ovp, "%s.ovl", bads[k].path);
                        isaac_fs_seed(ovp, bads[k].blob, 28 + 8);
                        isaac_fs_seed_lazy(bads[k].path, WIN_FILE_SIZE);
                        for (unsigned i = 0; ; ++i) { *(uint8_t *)isaac_g(pbuf + i) = (uint8_t)bads[k].path[i]; if (!bads[k].path[i]) break; }
                        memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                        isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, pbuf); isaac_w32(cpu.ESP + 8, mbuf);
                        imp_api_ms_win_crt_stdio__fopen(&cpu);
                        oh = cpu.EAX;
                        int srcb;
                        OVL_READ(2048u, 4u, srcb);
                        uint32_t attb = 0; isaac_fs_overlay_stats(&attb, NULL, NULL);
                        check(oh && srcb == 2 && attb == att1, k ? "overlay: one with its blocks out of order is refused (window bytes)"
                                                                 : "overlay: one with a wrong magic is refused (window bytes)");
                        memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                        isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, oh);
                        imp_api_ms_win_crt_stdio__fclose(&cpu);
                    }
                    #undef OVL_READ
                    #undef OVL_BYTE
                }
                isaac_fs_set_lazy_preader(NULL);
                isaac_fs_set_window_min(0u);
            }

            /* Round 107: ranged lazy files (a packed mod's). Read in place
             * through the positional reader at the guest's own offsets, never
             * loaded whole; written, they become ordinary files; host code
             * peeking at one gets nothing; with no positional reader they load
             * whole as before. */
            {
                extern void isaac_fs_set_lazy_preader(int (*fn)(const char *, uint8_t *, uint32_t, uint32_t));
                extern int isaac_fs_seed_lazy_ranged(const char *path, uint32_t len);
                extern void isaac_fs_set_ranged_test(int (*fn)(const char *));
                extern void isaac_fs_ranged_stats(uint32_t *, uint32_t *, uint64_t *, uint32_t *, uint32_t *);
                extern const uint8_t *isaac_fs_peek(const char *path, uint32_t *len);
                #define RG_CALL(fn, a0, a1, a2, a3) do { memset(&cpu, 0, sizeof cpu); cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000; \
                    isaac_w32(cpu.ESP, 0xDEADBEEF); isaac_w32(cpu.ESP + 4, (a0)); isaac_w32(cpu.ESP + 8, (a1)); \
                    isaac_w32(cpu.ESP + 12, (a2)); isaac_w32(cpu.ESP + 16, (a3)); fn(&cpu); } while (0)
                #define RG_PATH(s) do { const char *s_ = (s); for (unsigned i_ = 0; ; ++i_) { *(uint8_t *)isaac_g(pbuf + i_) = (uint8_t)s_[i_]; if (!s_[i_]) break; } } while (0)
                #define RG_MODE(s) do { const char *s_ = (s); for (unsigned i_ = 0; ; ++i_) { *(uint8_t *)isaac_g(mbuf + i_) = (uint8_t)s_[i_]; if (!s_[i_]) break; } } while (0)
                uint32_t big = ISAAC_HEAP_VA + 0x100000u;
                uint32_t r_open0 = 0, r_reads0 = 0, r_fail0 = 0, r_copied0 = 0, r_open1 = 0, r_reads1 = 0, r_fail1 = 0, r_copied1 = 0;
                isaac_fs_ranged_stats(&r_open0, &r_reads0, NULL, &r_fail0, &r_copied0);
                isaac_fs_set_lazy_preader(selftest_preader);
                uint32_t loads0 = isaac_fs_lazy_loads();
#ifdef __EMSCRIPTEN__
                size_t live0 = mallinfo().uordblks;
#endif
                check(isaac_fs_seed_lazy_ranged("data/Rng.bin", WIN_FILE_SIZE) == 1, "ranged: a 3 MB ranged entry registers by size");
                unsigned p0 = g_pread_calls;
                RG_PATH("data/Rng.bin"); RG_MODE("rb");
                RG_CALL(imp_api_ms_win_crt_stdio__fopen, pbuf, mbuf, 0, 0);
                uint32_t rh = cpu.EAX;
                check(rh != 0 && g_pread_calls == p0, "ranged: opening it reads nothing");
                RG_CALL(imp_api_ms_win_crt_stdio__fseek, rh, 12u, 0u, 0);
                memset(isaac_g(big), 0xa5, 64);
                RG_CALL(imp_api_ms_win_crt_stdio__fread, big, 1u, 16u, rh);
                int ok16 = cpu.EAX == 16u;
                for (uint32_t k = 0; k < 16u; ++k) ok16 &= *(uint8_t *)isaac_g(big + k) == win_byte(12u + k);
                check(ok16 && g_pread_calls == p0 + 1u, "ranged: a 16-byte read at 12 is one positional read of exactly those bytes");
                RG_CALL(imp_api_ms_win_crt_stdio__fgetc, rh, 0, 0, 0);
                check(cpu.EAX == win_byte(28u) && g_pread_calls == p0 + 2u, "ranged: fgetc reads the next byte in place");
                RG_CALL(imp_api_ms_win_crt_stdio__fseek, rh, WIN_FILE_SIZE - 4u, 0u, 0);
                RG_CALL(imp_api_ms_win_crt_stdio__fread, big, 1u, 16u, rh);
                check(cpu.EAX == 4u && *(uint8_t *)isaac_g(big + 3) == win_byte(WIN_FILE_SIZE - 1u), "ranged: a read past the end stops at the end");
                RG_CALL(imp_api_ms_win_crt_stdio__fclose, rh, 0, 0, 0);
#ifdef __EMSCRIPTEN__
                check(mallinfo().uordblks < live0 + 65536u, "ranged: nothing of the 3 MB file stays in the host heap");
#endif
                check(isaac_fs_lazy_loads() == loads0, "ranged: the file is never loaded whole");
                check(isaac_fs_peek("data/Rng.bin", NULL) == NULL, "ranged: isaac_fs_peek gets nothing for it");
                /* the page's say-so (Module.isaacLazyRanged), here the C stand-in */
                isaac_fs_set_ranged_test(selftest_ranged_test);
                check(isaac_fs_seed_lazy("mods/packed/snd.wav", 1000u) == 1, "ranged: a plain lazy entry under mods/packed registers");
                p0 = g_pread_calls;
                RG_PATH("mods/packed/snd.wav");
                RG_CALL(imp_api_ms_win_crt_stdio__fopen, pbuf, mbuf, 0, 0);
                rh = cpu.EAX;
                RG_CALL(imp_api_ms_win_crt_stdio__fread, big, 1u, 8u, rh);
                check(cpu.EAX == 8u && g_pread_calls == p0 + 1u && *(uint8_t *)isaac_g(big + 7) == win_byte(7u) && isaac_fs_lazy_loads() == loads0,
                      "ranged: an entry the page names ranged at first open is read in place");
                RG_CALL(imp_api_ms_win_crt_stdio__fclose, rh, 0, 0, 0);
                isaac_fs_set_ranged_test(NULL);
                /* written: "ab" copies it in first, then appends */
                check(isaac_fs_seed_lazy_ranged("data/RngA.bin", 5000u) == 1, "ranged: a 5000-byte ranged entry registers");
                RG_PATH("data/RngA.bin"); RG_MODE("ab");
                RG_CALL(imp_api_ms_win_crt_stdio__fopen, pbuf, mbuf, 0, 0);
                rh = cpu.EAX;
                memcpy(isaac_g(big), "XY", 2);
                RG_CALL(imp_api_ms_win_crt_stdio__fwrite, big, 1u, 2u, rh);
                RG_CALL(imp_api_ms_win_crt_stdio__fclose, rh, 0, 0, 0);
                RG_MODE("rb");
                isaac_fs_set_lazy_preader(NULL);           /* from here its bytes must be its own */
                RG_CALL(imp_api_ms_win_crt_stdio__fopen, pbuf, mbuf, 0, 0);
                rh = cpu.EAX;
                RG_CALL(imp_api_ms_win_crt_stdio__fseek, rh, 4996u, 0u, 0);
                RG_CALL(imp_api_ms_win_crt_stdio__fread, big, 1u, 16u, rh);
                check(rh && cpu.EAX == 6u && *(uint8_t *)isaac_g(big) == win_byte(4996u) && *(uint8_t *)isaac_g(big + 3) == win_byte(4999u)
                      && memcmp(isaac_g(big + 4), "XY", 2) == 0, "ranged: appended to, it was copied in first and kept its bytes");
                RG_CALL(imp_api_ms_win_crt_stdio__fclose, rh, 0, 0, 0);
                isaac_fs_set_lazy_preader(selftest_preader);
                /* opened for appending and closed unwritten: copied in all the same */
                check(isaac_fs_seed_lazy_ranged("data/RngC.bin", 300u) == 1, "ranged: a 300-byte ranged entry registers");
                RG_PATH("data/RngC.bin"); RG_MODE("ab");
                RG_CALL(imp_api_ms_win_crt_stdio__fopen, pbuf, mbuf, 0, 0);
                rh = cpu.EAX;
                RG_CALL(imp_api_ms_win_crt_stdio__fclose, rh, 0, 0, 0);
                isaac_fs_set_lazy_preader(NULL);
                RG_MODE("rb");
                RG_CALL(imp_api_ms_win_crt_stdio__fopen, pbuf, mbuf, 0, 0);
                rh = cpu.EAX;
                RG_CALL(imp_api_ms_win_crt_stdio__fseek, rh, 290u, 0u, 0);
                RG_CALL(imp_api_ms_win_crt_stdio__fread, big, 1u, 16u, rh);
                check(rh && cpu.EAX == 10u && *(uint8_t *)isaac_g(big + 9) == win_byte(299u), "ranged: fopen for appending copies it in before any write");
                RG_CALL(imp_api_ms_win_crt_stdio__fclose, rh, 0, 0, 0);
                /* re-seeded with bytes of its own, it is an ordinary file */
                check(isaac_fs_seed_lazy_ranged("data/RngE.bin", 5000u) == 1, "ranged: one more ranged entry registers");
                RG_PATH("data/RngE.bin");
                RG_CALL(imp_api_ms_win_crt_stdio__fopen, pbuf, mbuf, 0, 0);       /* opened once as ranged ... */
                rh = cpu.EAX;
                RG_CALL(imp_api_ms_win_crt_stdio__fclose, rh, 0, 0, 0);
                check(isaac_fs_seed("data/RngE.bin", (const uint8_t *)"EAGER", 5u) == 1, "ranged: ... then seeded with five bytes");
                RG_CALL(imp_api_ms_win_crt_stdio__fopen, pbuf, mbuf, 0, 0);
                rh = cpu.EAX;
                RG_CALL(imp_api_ms_win_crt_stdio__fread, big, 1u, 16u, rh);
                check(cpu.EAX == 5u && memcmp(isaac_g(big), "EAGER", 5) == 0, "ranged: a re-seeded ranged entry reads its new bytes");
                RG_CALL(imp_api_ms_win_crt_stdio__fclose, rh, 0, 0, 0);
                isaac_fs_set_lazy_preader(selftest_preader);
                /* "wb" starts it empty and reads nothing */
                check(isaac_fs_seed_lazy_ranged("data/RngW.bin", 5000u) == 1, "ranged: another ranged entry registers");
                p0 = g_pread_calls;
                RG_PATH("data/RngW.bin"); RG_MODE("wb");
                RG_CALL(imp_api_ms_win_crt_stdio__fopen, pbuf, mbuf, 0, 0);
                rh = cpu.EAX;
                memcpy(isaac_g(big), "Z", 1);
                RG_CALL(imp_api_ms_win_crt_stdio__fwrite, big, 1u, 1u, rh);
                RG_CALL(imp_api_ms_win_crt_stdio__fclose, rh, 0, 0, 0);
                RG_MODE("rb");
                RG_CALL(imp_api_ms_win_crt_stdio__fopen, pbuf, mbuf, 0, 0);
                rh = cpu.EAX;
                RG_CALL(imp_api_ms_win_crt_stdio__fread, big, 1u, 16u, rh);
                check(cpu.EAX == 1u && *(uint8_t *)isaac_g(big) == 'Z' && g_pread_calls == p0, "ranged: opened with \"wb\" it starts empty and reads nothing");
                RG_CALL(imp_api_ms_win_crt_stdio__fclose, rh, 0, 0, 0);
                /* a failing reader: no bytes, counted, nothing invented */
                isaac_fs_set_lazy_preader(selftest_preader_fail);
                check(isaac_fs_seed_lazy_ranged("data/RngF.bin", 5000u) == 1, "ranged: a ranged entry whose reader fails registers");
                RG_PATH("data/RngF.bin");
                RG_CALL(imp_api_ms_win_crt_stdio__fopen, pbuf, mbuf, 0, 0);
                rh = cpu.EAX;
                RG_CALL(imp_api_ms_win_crt_stdio__fread, big, 1u, 16u, rh);
                isaac_fs_ranged_stats(&r_open1, &r_reads1, NULL, &r_fail1, &r_copied1);
                check(rh && cpu.EAX == 0u && r_fail1 == r_fail0 + 1u, "ranged: a failed positional read returns nothing and is counted");
                RG_CALL(imp_api_ms_win_crt_stdio__fclose, rh, 0, 0, 0);
                check(r_open1 >= r_open0 + 4u && r_reads1 > r_reads0 && r_copied1 == r_copied0 + 2u, "ranged: the census counts opens, reads and the two copy-ins");
                /* no positional reader at all: loaded whole through the lazy reader, as before */
                isaac_fs_set_lazy_preader(NULL);
                isaac_fs_set_lazy_reader(selftest_lazy_reader);
                check(isaac_fs_seed_lazy_ranged("data/RngL.bin", 6u) == 1, "ranged: a ranged entry registers where no positional reader exists");
                RG_PATH("data/RngL.bin");
                RG_CALL(imp_api_ms_win_crt_stdio__fopen, pbuf, mbuf, 0, 0);
                rh = cpu.EAX;
                RG_CALL(imp_api_ms_win_crt_stdio__fread, big, 1u, 6u, rh);
                check(cpu.EAX == 6u && memcmp(isaac_g(big), "LAZY!!", 6) == 0 && isaac_fs_lazy_loads() == loads0 + 1u,
                      "ranged: without a positional reader it is loaded whole as before");
                RG_CALL(imp_api_ms_win_crt_stdio__fclose, rh, 0, 0, 0);
                isaac_fs_set_lazy_reader(NULL);
                /* ranged read-ahead buffer: sequential small reads on non-.wav coalesce into 64 KB fills,
                 * .wav bypasses buffering (preserves mod.heads), and fclose frees the buffer */
                {
                    isaac_fs_set_lazy_preader(selftest_preader);
#ifdef __EMSCRIPTEN__
                    size_t rbuf_live0 = mallinfo().uordblks;
#endif
                    check(isaac_fs_seed_lazy_ranged("mods/ff/rooms/01.basement.stb", WIN_FILE_SIZE) == 1,
                          "ranged-buf: seed 3 MB .stb ranged entry");
                    RG_PATH("mods/ff/rooms/01.basement.stb"); RG_MODE("rb");
                    RG_CALL(imp_api_ms_win_crt_stdio__fopen, pbuf, mbuf, 0, 0);
                    rh = cpu.EAX;
                    p0 = g_pread_calls;
                    int seq_ok = (rh != 0);
                    for (uint32_t k = 0; k < 100u; ++k) {
                        RG_CALL(imp_api_ms_win_crt_stdio__fread, big, 1u, 4u, rh);
                        seq_ok &= (cpu.EAX == 4u);
                        for (uint32_t j = 0; j < 4u; ++j)
                            seq_ok &= (*(uint8_t *)isaac_g(big + j) == win_byte(k * 4u + j));
                    }
                    check(seq_ok && g_pread_calls == p0 + 3u,
                          "ranged-buf: 100 x 4B sequential .stb reads take 3 preads (2 probes + 1 64KB fill)");
                    /* backwards seek inside buffered 64 KB window serves from RAM with 0 preads */
                    RG_CALL(imp_api_ms_win_crt_stdio__fseek, rh, 100u, 0u, 0);
                    RG_CALL(imp_api_ms_win_crt_stdio__fread, big, 1u, 8u, rh);
                    int seek_ok = (cpu.EAX == 8u && g_pread_calls == p0 + 3u);
                    for (uint32_t j = 0; j < 8u; ++j) seek_ok &= (*(uint8_t *)isaac_g(big + j) == win_byte(100u + j));
                    check(seek_ok, "ranged-buf: seek inside 64 KB window hits buffer with 0 extra preads");
                    /* read crossing the 64 KB buffer boundary refills accurately */
                    RG_CALL(imp_api_ms_win_crt_stdio__fseek, rh, 65536u + 4u, 0u, 0);
                    RG_CALL(imp_api_ms_win_crt_stdio__fread, big, 1u, 16u, rh);
                    int cross_ok = (cpu.EAX == 16u && g_pread_calls == p0 + 4u);
                    for (uint32_t j = 0; j < 16u; ++j) cross_ok &= (*(uint8_t *)isaac_g(big + j) == win_byte(65540u + j));
                    check(cross_ok, "ranged-buf: cross-boundary read refills cleanly");
                    RG_CALL(imp_api_ms_win_crt_stdio__fclose, rh, 0, 0, 0);
#ifdef __EMSCRIPTEN__
                    check(mallinfo().uordblks < rbuf_live0 + 65536u,
                          "ranged-buf: fclose frees transient 64 KB read-ahead buffer");
#endif
                    /* .wav files bypass read-ahead so WAV header probes never read past mod.heads */
                    check(isaac_fs_seed_lazy_ranged("mods/ff/sfx/test.wav", 4096u) == 1,
                          "ranged-buf: seed ranged .wav entry");
                    RG_PATH("mods/ff/sfx/test.wav"); RG_MODE("rb");
                    RG_CALL(imp_api_ms_win_crt_stdio__fopen, pbuf, mbuf, 0, 0);
                    rh = cpu.EAX;
                    p0 = g_pread_calls;
                    int wav_ok = (rh != 0);
                    for (uint32_t k = 0; k < 5u; ++k) {
                        RG_CALL(imp_api_ms_win_crt_stdio__fread, big, 1u, 8u, rh);
                        wav_ok &= (cpu.EAX == 8u && *(uint8_t *)isaac_g(big) == win_byte(k * 8u));
                    }
                    check(wav_ok && g_pread_calls == p0 + 5u,
                          "ranged-buf: .wav small reads pass through unbuffered (preserves mod.heads)");
                    RG_CALL(imp_api_ms_win_crt_stdio__fclose, rh, 0, 0, 0);
                    isaac_fs_set_lazy_preader(NULL);
                }
                /* Release 30 Wave 2 unit checks: loc L1 cache, heap tcache, 6a8120, roomdesc_init */
                {
                    /* glc_loc_get L1 pointer cache: mutable buffer detects in-place change, flush invalidates */
                    isaac_glc_reset();
                    char ubuf[32];
                    strcpy(ubuf, "ColorizeIn");
                    isaac_glc_loc_put(7u, 1u, ubuf, 11);
                    isaac_glc_loc_put(7u, 1u, "Transform", 22);
                    int32_t loc = -1;
                    check(isaac_glc_loc_get(7u, 1u, ubuf, &loc) && loc == 11,
                          "w2-glc: L1 ptr cache returns cached uniform location");
                    strcpy(ubuf, "Transform");
                    check(isaac_glc_loc_get(7u, 1u, ubuf, &loc) && loc == 22,
                          "w2-glc: L1 ptr cache detects mutated non-.rdata buffer content");
                    isaac_glc_loc_flush(7u);
                    check(!isaac_glc_loc_get(7u, 1u, ubuf, &loc),
                          "w2-glc: loc_flush invalidates L1 ptr cache");

                    /* heap tcache: small alloc reuse + double-free guard + coalescing on census */
                    uint32_t ta = isaac_guest_alloc(48u);
                    uint32_t tb = isaac_guest_alloc(48u);
                    check(ta != 0 && tb != 0 && ta != tb, "w2-heap: small allocs succeed");
                    isaac_guest_free(tb);
                    uint32_t tc = isaac_guest_alloc(48u);
                    check(tc == tb, "w2-heap: tcache LIFO reuses freed small block");
                    isaac_guest_free(tc);
                    isaac_guest_free(tc); /* must be ignored as double free (not corrupt tcache) */
                    isaac_guest_free(ta);
                    uint32_t td = isaac_guest_alloc(48u);
                    uint32_t te = isaac_guest_alloc(48u);
                    check(td == ta && te == tb, "w2-heap: double-free did not duplicate tcache entry");
                    isaac_guest_free(td);
                    isaac_guest_free(te);

                    /* 0x006a8120 exact floor+clamp incl. NaN */
                    uint32_t rz = 0u;
                    check(isaac_fast_6a8120(2.5f, &rz) && rz == 10280u, "w2-6a8120: 2.5 -> 10280");
                    check(isaac_fast_6a8120(-50.0f, &rz) && rz == 10000u, "w2-6a8120: negative clamps to 10000");
                    check(isaac_fast_6a8120(0.0f / 0.0f, &rz) && rz == 10000u, "w2-6a8120: NaN clamps to 10000");

                    /* RoomDescriptor init loop preserves untouched padding bytes +0x19..+0x1b */
                    uint32_t rbuf = isaac_guest_alloc(64u);
                    memset(isaac_g(rbuf), 0xAA, 64u);
                    check(isaac_fast_roomdesc_init(rbuf, 2u) == 1
                          && isaac_r32(rbuf + 0x00u) == 0u && isaac_r32(rbuf + 0x10u) == 0x16a9de81u
                          && isaac_r8(rbuf + 0x18u) == 0u && isaac_r8(rbuf + 0x19u) == 0xAAu
                          && isaac_r32(rbuf + 0x1cu) == 0x16a9de81u
                          && isaac_r32(rbuf + 0x3cu) == 0x16a9de81u,
                          "w2-roomdesc: 32-byte init loop matches x86 stores byte-for-byte");
                    isaac_guest_free(rbuf);
                }
                /* a directory wider than the old 2,048-entry listing cap is listed whole */
                {
                    char wp[64];
                    for (unsigned k = 0; k < 3000u; ++k) { snprintf(wp, sizeof wp, "data/wide/f%04u.png", k); isaac_fs_seed(wp, NULL, 0); }
                    RG_PATH("data/wide/*");
                    uint32_t fd = big + 0x1000u;
                    RG_CALL(imp_kernel32__FindFirstFileA, pbuf, fd, 0, 0);
                    uint32_t fh = cpu.EAX, seen = fh != 0xFFFFFFFFu ? 1u : 0u;
                    while (fh != 0xFFFFFFFFu) {
                        RG_CALL(imp_kernel32__FindNextFileA, fh, fd, 0, 0);
                        if (!cpu.EAX) break;
                        ++seen;
                    }
                    RG_CALL(imp_kernel32__FindClose, fh, 0, 0, 0);
                    check(seen == 3000u, "FindFirstFileA lists all 3,000 files of a wide directory (the cap was 2,048)");
                }
                isaac_fs_set_lazy_preader(NULL);
                RG_MODE("rb");
                #undef RG_CALL
                #undef RG_PATH
                #undef RG_MODE
            }
            #undef FS_ATTR
        }

        /* "." segments must collapse. The game probes its own cwd as "./"
         * during the save-data setup; that was normalising to the key
         * "c:/isaac/." and missing, so the probe reported "no such
         * directory" for the directory everything else resolves against.
         * Found with ISAAC_FS_TRACE=1 on a boot run. */
        static const char *const dotforms[] = {
            "./resources/packed", "resources/./packed", "./resources/./packed/",
        };
        for (unsigned k = 0; k < sizeof dotforms / sizeof dotforms[0]; ++k) {
            for (unsigned i = 0; ; ++i) {
                *(uint8_t *)isaac_g(dbuf + i) = (uint8_t)dotforms[k][i];
                if (!dotforms[k][i]) break;
            }
            memset(&cpu, 0, sizeof cpu);
            cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
            isaac_w32(cpu.ESP, 0xDEADBEEF);
            isaac_w32(cpu.ESP + 4, dbuf);
            imp_kernel32__GetFileAttributesA(&cpu);
            check(cpu.EAX == 0x10u, "a '.' segment collapses to the same dir key");
        }
        /* the bare cwd, in both spellings, is the FS root and always exists */
        static const char *const cwdforms[] = { ".", "./" };
        for (unsigned k = 0; k < 2; ++k) {
            for (unsigned i = 0; ; ++i) {
                *(uint8_t *)isaac_g(dbuf + i) = (uint8_t)cwdforms[k][i];
                if (!cwdforms[k][i]) break;
            }
            memset(&cpu, 0, sizeof cpu);
            cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
            isaac_w32(cpu.ESP, 0xDEADBEEF);
            isaac_w32(cpu.ESP + 4, dbuf);
            imp_kernel32__GetFileAttributesA(&cpu);
            check(cpu.EAX == 0x10u, "the bare cwd reads as a directory");
        }
    }

    /* 14. THE WIDE DIRECTORY SCAN THAT BUILDS KAGE'S MOUNT INDEX.
     * The engine's readdir (0x00a172e0 / opendir 0x00a16f50) lists a directory
     * with mbstowcs_s -> GetFullPathNameW -> "\*" -> FindFirstFileW, walks it
     * with FindNextFileW through a register-held import, and brings each
     * cFileName back with wcstombs_s. KAGE init scans the root that way to
     * fill the std::map every relative path resolves through (0x00a16c60).
     * With FindFirstFileW a stub the map stayed empty and all 18 packed
     * archives "Failed to open" before any fopen (boot round 9). Each check
     * here is one link of that chain against the SAME RAM-FS the game sees. */
    {
        static const uint8_t payload2[] = { 'A','R','C','H', 2, 0, 0, 0, 0x11, 0x22 };
        check(isaac_fs_seed("resources/packed/animations.a", payload2,
                            (uint32_t)sizeof payload2) == 1,
              "a second archive seeds beside the first");

        uint32_t wpat = ISAAC_HEAP_VA + 0x54000, wfd = wpat + 0x400;
        uint32_t mb = wfd + 0x300, pret = mb + 0x120;
        /* the exact shape 0x00a16f50 produces: full path + backslash + star */
        static const char pat[] = "c:\\isaac\\resources\\packed\\*";
        unsigned i;
        for (i = 0; pat[i]; ++i) isaac_w16(wpat + 2 * i, (uint16_t)(uint8_t)pat[i]);
        isaac_w16(wpat + 2 * i, 0);
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, wpat);
        isaac_w32(cpu.ESP + 8, wfd);
        imp_kernel32__FindFirstFileW(&cpu);
        uint32_t fh = cpu.EAX;
        check(fh != 0xFFFFFFFFu, "FindFirstFileW opens the seeded dir from a wide backslash-star pattern");
        check(isaac_r32(wfd) == 0x80u, "the first entry is a regular file (attr 0x80)");
        /* 20 = the section-13 graphics.a payload; the other is payload2 */
        check(isaac_r32(wfd + 0x20u) == 20u || isaac_r32(wfd + 0x20u) == sizeof payload2,
              "nFileSizeLow carries the seeded length");
        check(isaac_r16(wfd + 0x234u) == 0, "cAlternateFileName is empty");

        /* wcstombs_s(&ret, mb, 0x104, cFileName, 0x104) -- the readdir form */
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, pret);
        isaac_w32(cpu.ESP + 8, mb);
        isaac_w32(cpu.ESP + 12, 0x104);
        isaac_w32(cpu.ESP + 16, wfd + 0x2cu);
        isaac_w32(cpu.ESP + 20, 0x104);
        imp_api_ms_win_crt_convert__wcstombs_s(&cpu);
        check(cpu.EAX == 0, "wcstombs_s converts cFileName without error");
        const char *name1 = (const char *)isaac_g(mb);
        int name1_ok = strcmp(name1, "graphics.a") == 0 || strcmp(name1, "animations.a") == 0;
        check(name1_ok, "cFileName round-trips as one of the seeded basenames");
        check(isaac_r32(pret) == (uint32_t)strlen(name1) + 1u,
              "wcstombs_s reports the length INCLUDING the terminator (readdir stores ret-1)");
        char first[64];
        strncpy(first, name1, sizeof first - 1); first[sizeof first - 1] = 0;

        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, fh);
        isaac_w32(cpu.ESP + 8, wfd);
        imp_kernel32__FindNextFileW(&cpu);
        check(cpu.EAX == 1, "FindNextFileW yields the second seeded file");
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, pret);
        isaac_w32(cpu.ESP + 8, mb);
        isaac_w32(cpu.ESP + 12, 0x104);
        isaac_w32(cpu.ESP + 16, wfd + 0x2cu);
        isaac_w32(cpu.ESP + 20, 0x104);
        imp_api_ms_win_crt_convert__wcstombs_s(&cpu);
        check(cpu.EAX == 0 && strcmp((const char *)isaac_g(mb), first) != 0 &&
              (strcmp((const char *)isaac_g(mb), "graphics.a") == 0 ||
               strcmp((const char *)isaac_g(mb), "animations.a") == 0),
              "the second entry is the OTHER seeded basename");

        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, fh);
        isaac_w32(cpu.ESP + 8, wfd);
        imp_kernel32__FindNextFileW(&cpu);
        check(cpu.EAX == 0, "a third FindNextFileW is exhausted (ERROR_NO_MORE_FILES)");
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, fh);
        imp_kernel32__FindClose(&cpu);
        check(cpu.EAX == 1, "FindClose releases the wide handle");

        /* the KAGE root scan: mbstowcs("./") -> GetFullPathNameW -> "c:/isaac/./"
         * (already slash-terminated, so the game appends only "*"). It must land
         * on the FS root and enumerate "resources" as a directory. */
        static const char rootpat[] = "c:/isaac/./*";
        for (i = 0; rootpat[i]; ++i) isaac_w16(wpat + 2 * i, (uint16_t)(uint8_t)rootpat[i]);
        isaac_w16(wpat + 2 * i, 0);
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, wpat);
        isaac_w32(cpu.ESP + 8, wfd);
        imp_kernel32__FindFirstFileW(&cpu);
        fh = cpu.EAX;
        check(fh != 0xFFFFFFFFu, "the root pattern 'c:/isaac/./*' opens the FS root");
        int saw_resources_dir = 0;
        for (unsigned guard = 0; fh != 0xFFFFFFFFu && guard < 200; ++guard) {
            memset(&cpu, 0, sizeof cpu);
            cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
            isaac_w32(cpu.ESP, 0xDEADBEEF);
            isaac_w32(cpu.ESP + 4, pret);
            isaac_w32(cpu.ESP + 8, mb);
            isaac_w32(cpu.ESP + 12, 0x104);
            isaac_w32(cpu.ESP + 16, wfd + 0x2cu);
            isaac_w32(cpu.ESP + 20, 0x104);
            imp_api_ms_win_crt_convert__wcstombs_s(&cpu);
            if (cpu.EAX == 0 && strcmp((const char *)isaac_g(mb), "resources") == 0 &&
                isaac_r32(wfd) == 0x10u)
                saw_resources_dir = 1;
            memset(&cpu, 0, sizeof cpu);
            cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
            isaac_w32(cpu.ESP, 0xDEADBEEF);
            isaac_w32(cpu.ESP + 4, fh);
            isaac_w32(cpu.ESP + 8, wfd);
            imp_kernel32__FindNextFileW(&cpu);
            if (cpu.EAX != 1) break;
        }
        check(saw_resources_dir, "the root scan lists 'resources' as a directory (attr 0x10)");

        /* 15. GetFullPathNameW's two-call size protocol, exactly as opendir
         * 0x00a16f50 drives it: a NULL/0 query must return the required
         * WCHAR count INCLUDING the terminator (the game mallocs n*2+0x10 and
         * calls again with n); the sized call returns the length WITHOUT the
         * terminator and writes it. Returning 0 on the query is what stopped
         * the whole mount-root scan before FindFirstFileW (boot round 10). */
        static const char rel[] = "./";
        for (i = 0; rel[i]; ++i) isaac_w16(wpat + 2 * i, (uint16_t)(uint8_t)rel[i]);
        isaac_w16(wpat + 2 * i, 0);
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, wpat);       /* name   */
        isaac_w32(cpu.ESP + 8, 0);          /* nBufferLength = 0 */
        isaac_w32(cpu.ESP + 12, 0);         /* buffer = NULL */
        isaac_w32(cpu.ESP + 16, 0);         /* lpFilePart = NULL */
        imp_kernel32__GetFullPathNameW(&cpu);
        uint32_t need = cpu.EAX;
        /* "c:/isaac/./" = 11 WCHARs + terminator */
        check(need == 12u, "GetFullPathNameW(name, 0, NULL) returns the required size INCLUDING the terminator");

        uint32_t wout = wfd;                /* reuse the find buffer as scratch */
        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, wpat);
        isaac_w32(cpu.ESP + 8, 4);          /* too small */
        isaac_w32(cpu.ESP + 12, wout);
        isaac_w32(cpu.ESP + 16, 0);
        imp_kernel32__GetFullPathNameW(&cpu);
        check(cpu.EAX == 12u, "a too-small buffer also returns the required size");

        memset(&cpu, 0, sizeof cpu);
        cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
        isaac_w32(cpu.ESP, 0xDEADBEEF);
        isaac_w32(cpu.ESP + 4, wpat);
        isaac_w32(cpu.ESP + 8, need);       /* exactly what the query asked for */
        isaac_w32(cpu.ESP + 12, wout);
        isaac_w32(cpu.ESP + 16, 0);
        imp_kernel32__GetFullPathNameW(&cpu);
        check(cpu.EAX == 11u, "the sized call returns the length WITHOUT the terminator");
        static const char expect_full[] = "c:/isaac/./";
        int full_ok = 1;
        for (i = 0; i <= 11; ++i)
            if (isaac_r16(wout + 2 * i) != (uint16_t)(uint8_t)expect_full[i]) { full_ok = 0; break; }
        check(full_ok, "the sized call writes L\"c:/isaac/./\" NUL-terminated (the cwd-resolved form)");

        /* 16. CAPACITY. The install's loose resources/ tree is 476 files in 21
         * dirs (gfx/ui alone has 143 children) plus the archives and the save
         * dir the game creates; the old 512-slot table and 128-per-scan cap
         * overflowed silently (a seed returning 0, a scan listing 128 of 143).
         * Seed 700 small files into one directory and require every one of
         * them to be enumerable and openable. */
        {
            static const uint8_t tiny[] = { 'x' };
            int seeded_all = 1;
            char name[64];
            for (unsigned k = 0; k < 700; ++k) {
                snprintf(name, sizeof name, "resources/many/f%03u.txt", k);
                if (isaac_fs_seed(name, tiny, 1) != 1) { seeded_all = 0; break; }
            }
            check(seeded_all, "700 files seed into one directory (table capacity)");
            static const char manypat[] = "c:\\isaac\\resources\\many\\*";
            for (i = 0; manypat[i]; ++i) isaac_w16(wpat + 2 * i, (uint16_t)(uint8_t)manypat[i]);
            isaac_w16(wpat + 2 * i, 0);
            memset(&cpu, 0, sizeof cpu);
            cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
            isaac_w32(cpu.ESP, 0xDEADBEEF);
            isaac_w32(cpu.ESP + 4, wpat);
            isaac_w32(cpu.ESP + 8, wfd);
            imp_kernel32__FindFirstFileW(&cpu);
            uint32_t hh = cpu.EAX;
            unsigned listed = (hh != 0xFFFFFFFFu) ? 1u : 0u;
            while (hh != 0xFFFFFFFFu && listed < 5000) {
                memset(&cpu, 0, sizeof cpu);
                cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
                isaac_w32(cpu.ESP, 0xDEADBEEF);
                isaac_w32(cpu.ESP + 4, hh);
                isaac_w32(cpu.ESP + 8, wfd);
                imp_kernel32__FindNextFileW(&cpu);
                if (cpu.EAX != 1) break;
                ++listed;
            }
            check(listed == 700u, "a directory scan lists all 700 (per-scan cap)");
            /* and the last one opens by its narrow path through the same fopen */
            const char *lastp = "resources/many/f699.txt";
            for (i = 0; ; ++i) { *(uint8_t *)isaac_g(mb + i) = (uint8_t)lastp[i]; if (!lastp[i]) break; }
            const char *mode = "rb";
            for (i = 0; ; ++i) { *(uint8_t *)isaac_g(pret + i) = (uint8_t)mode[i]; if (!mode[i]) break; }
            memset(&cpu, 0, sizeof cpu);
            cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;
            isaac_w32(cpu.ESP, 0xDEADBEEF);
            isaac_w32(cpu.ESP + 4, mb);
            isaac_w32(cpu.ESP + 8, pret);
            imp_api_ms_win_crt_stdio__fopen(&cpu);
            check(cpu.EAX != 0, "the 700th seeded file opens by path");
        }
    }

    /* 17. THE MSVC IOSTREAM LAYER (msvcp140) on the game's own object shape.
     * The game's std::stringstream (ctor 0x00684ce0) is 0x68 bytes: istream
     * vbptr @0 -> {0,0x68}, ostream vbptr @0x10 -> {0,0x58}, basic_stringbuf
     * @0x18 (basic_streambuf 0x38 + _Seekhigh/_Mystate), basic_ios @0x68. It
     * calls basic_ios(), basic_iostream(sb, most_derived=0), basic_streambuf()
     * in that order, then reads through _Ipfx/sgetc/sbumpc/snextc/setstate.
     * Every shim below must locate basic_ios as this + [[this]+4] and touch
     * the streambuf only through its indirection pointers (abi-notes.md). */
    {
#define MS(name) imp_msvcp140_##name
#define CALL_THIS(fn, self, ...) do {                                     \
            uint32_t _a[] = { 0, ##__VA_ARGS__ };                            \
            memset(&cpu, 0, sizeof cpu);                                     \
            cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000;                           \
            isaac_w32(cpu.ESP, 0xDEADBEEF);                                  \
            for (unsigned _i = 1; _i < sizeof _a / sizeof _a[0]; ++_i)       \
                isaac_w32(cpu.ESP + 4u * _i, _a[_i]);                        \
            cpu.ECX = (self);                                                \
            fn(&cpu);                                                        \
        } while (0)
        const uint32_t ss = ISAAC_HEAP_VA + 0x60000, sb = ss + 0x18, B = ss + 0x68;
        const uint32_t vbt_is = ss + 0x100, vbt_os = ss + 0x108, vtbl = ss + 0x120;
        const uint32_t inbuf = ss + 0x200, outbuf = ss + 0x240, val = ss + 0x280;
        unsigned i;
        for (uint32_t k = 0; k < 0x300; k += 4) isaac_w32(ss + k, 0);
        isaac_w32(vbt_is, 0); isaac_w32(vbt_is + 4, 0x68);      /* game vbtables */
        isaac_w32(vbt_os, 0); isaac_w32(vbt_os + 4, 0x58);
        isaac_w32(ss, vbt_is); isaac_w32(ss + 0x10, vbt_os);
        /* Mirror the game's basic_stringbuf vtable at 0xb1b190: the class's own
         * overrides (dtor, overflow, pbackfail, underflow, seekoff, seekpos) are
         * real code -> marker VAs the stub answers with EOF; the base-class
         * virtuals (_Lock, _Unlock, showmanyc, uflow, xsgetn, xsputn, setbuf,
         * sync, imbue) are IAT jump thunks in 0x00aef065..0x00aef0a1, which the
         * shims recognise and answer in-line. */
        for (unsigned s = 0; s < 15; ++s) isaac_w32(vtbl + 4 * s, SELFTEST_VCALL_EOF);
        for (unsigned s = 0; s < 15; ++s)
            if (s == 1 || s == 2 || s == 5 || s == 7 || s == 8 || s == 9 || s == 12 || s == 13 || s == 14)
                isaac_w32(vtbl + 4 * s, 0x00aef06bu);

        CALL_THIS(MS(___0__basic_ios_DU__char_traits_D_std___std__IAE_XZ), B);
        check(cpu.EAX == B && isaac_r32(B) == 0x10002f84u && isaac_r32(B + 0x0c) == 0 &&
              isaac_r32(B + 0x38) == 0 && isaac_r32(B + 0x3c) == 0,
              "basic_ios() zeroes ios_base and its three fields, returns this");
        CALL_THIS(MS(___0__basic_iostream_DU__char_traits_D_std___std__QAE_PAV__basic_streambuf_DU__char_traits_D_std___1__Z), ss, sb, 0);
        check(cpu.EAX == ss && isaac_r32(ss + 8) == 0 && isaac_r32(ss + 0xc) == 0,
              "basic_iostream(sb,0) returns this and zeroes _Chcount");
        check(isaac_r32(B + 0x38) == sb && isaac_r32(B + 0x0c) == 0 && isaac_r32(B + 0x14) == 0x201 &&
              isaac_r32(B + 0x18) == 6 && isaac_r32(B + 0x30) != 0 && isaac_r8(B + 0x40) == ' ',
              "basic_ios::init via the vbptr: rdbuf, good, skipws|dec, prec 6, locale, fill ' '");
        check(isaac_r32(B) == 0x100053f4u && isaac_r32(B - 4) == 0x68 - 0x20,
              "iostream ctor leaves the iostream basic_ios vptr and vtordisp (d-0x20)");
        check(isaac_r32(ss) == vbt_is && isaac_r32(ss + 0x10) == vbt_os,
              "most_derived=0 leaves the game's vbtables alone");
        CALL_THIS(MS(___0__basic_streambuf_DU__char_traits_D_std___std__IAE_XZ), sb);
        check(cpu.EAX == sb && isaac_r32(sb) == 0x10002f9cu && isaac_r32(sb + 0x1c) == sb + 0x14 &&
              isaac_r32(sb + 0x2c) == sb + 0x24 && isaac_r32(sb + 0x20) == sb + 0x18 &&
              isaac_r32(sb + 0x30) == sb + 0x28 && isaac_r32(sb + 0x34) != 0,
              "basic_streambuf(): indirection pointers at the in-object slots, locale allocated");

        /* the game-side stringbuf: its own vtable + a get area "  12 abc" */
        isaac_w32(sb, vtbl);
        static const char text[] = "  12 abc";
        for (i = 0; text[i]; ++i) *(uint8_t *)isaac_g(inbuf + i) = (uint8_t)text[i];
        isaac_w32(isaac_r32(sb + 0x0c), inbuf);            /* *_IGfirst */
        isaac_w32(isaac_r32(sb + 0x1c), inbuf);            /* *_IGnext  */
        isaac_w32(isaac_r32(sb + 0x2c), (uint32_t)(sizeof text - 1));   /* *_IGcount */

        CALL_THIS(MS(___Ipfx___basic_istream_DU__char_traits_D_std___std__QAE_N_N_Z), ss, 0);
        check((cpu.EAX & 0xff) == 1 && isaac_r32(isaac_r32(sb + 0x1c)) == inbuf + 2,
              "_Ipfx skips leading whitespace through the indirection pointers");
        CALL_THIS(MS(__sgetc___basic_streambuf_DU__char_traits_D_std___std__QAEHXZ), sb);
        check(cpu.EAX == '1', "sgetc peeks without consuming");
        isaac_w32(val, 0xdeadbeefu); isaac_w32(val + 4, 0xdeadbeefu);
        CALL_THIS(MS(___5__basic_istream_DU__char_traits_D_std___std__QAEAAV01_AA_K_Z), ss, val);
        check(cpu.EAX == ss && isaac_r32(val) == 12 && isaac_r32(val + 4) == 0 && isaac_r32(B + 0x0c) == 0,
              "operator>>(unsigned __int64&) parses 12, stream stays good");
        CALL_THIS(MS(___Ipfx___basic_istream_DU__char_traits_D_std___std__QAE_N_N_Z), ss, 0);
        CALL_THIS(MS(__sbumpc___basic_streambuf_DU__char_traits_D_std___std__QAEHXZ), sb);
        check(cpu.EAX == 'a' && isaac_r32(isaac_r32(sb + 0x2c)) == 2, "sbumpc consumes 'a' and decrements the count");
        CALL_THIS(MS(__snextc___basic_streambuf_DU__char_traits_D_std___std__QAEHXZ), sb);
        check(cpu.EAX == 'c' && isaac_r32(isaac_r32(sb + 0x2c)) == 1, "snextc advances past 'b' and peeks 'c'");
        CALL_THIS(MS(__sbumpc___basic_streambuf_DU__char_traits_D_std___std__QAEHXZ), sb);
        check(cpu.EAX == 'c' && isaac_r32(isaac_r32(sb + 0x2c)) == 0, "sbumpc takes the last char");
        unsigned before = g_vcalls;
        CALL_THIS(MS(__sbumpc___basic_streambuf_DU__char_traits_D_std___std__QAEHXZ), sb);
        check(cpu.EAX == 0xFFFFFFFFu && g_vcalls == before + 1,
              "an empty get area dispatches uflow through the object's vtable (EOF)");
        CALL_THIS(MS(___5__basic_istream_DU__char_traits_D_std___std__QAEAAV01_AA_K_Z), ss, val);
        check((isaac_r32(B + 0x0c) & 3) == 3 && isaac_r32(val) == 12,
              "operator>> at end of input sets eof|fail and leaves the value untouched");
        isaac_w32(B + 0x0c, 0);
        CALL_THIS(MS(__setstate___basic_ios_DU__char_traits_D_std___std__QAEXH_N_Z), B, 2, 0);
        check(isaac_r32(B + 0x0c) == 2, "setstate(failbit) with a live rdbuf adds no badbit");
        isaac_w32(B + 0x0c, 0);

        /* digits running straight into EOF: the number parses, eofbit is set by
         * the digit loop itself (not by _Ipfx), and failbit is NOT set */
        *(uint8_t *)isaac_g(inbuf + 0x20) = '7'; *(uint8_t *)isaac_g(inbuf + 0x21) = '7';
        isaac_w32(isaac_r32(sb + 0x1c), inbuf + 0x20);
        isaac_w32(isaac_r32(sb + 0x2c), 2);
        isaac_w32(val, 0);
        CALL_THIS(MS(___5__basic_istream_DU__char_traits_D_std___std__QAEAAV01_AA_K_Z), ss, val);
        check(isaac_r32(val) == 77 && isaac_r32(B + 0x0c) == 1,
              "operator>> parsing up to EOF yields the value with eofbit only");
        isaac_w32(B + 0x0c, 0);

        /* output side: a 16-byte put area */
        isaac_w32(isaac_r32(sb + 0x10), outbuf);           /* *_IPfirst */
        isaac_w32(isaac_r32(sb + 0x20), outbuf);           /* *_IPnext  */
        isaac_w32(isaac_r32(sb + 0x30), 16);               /* *_IPcount */
        isaac_w32(B + 0x14, 0x201 | 0x800 | 0x008 | 0x004); /* hex|showbase|uppercase */
        isaac_w32(B + 0x14, (isaac_r32(B + 0x14) & ~0x200u));
        CALL_THIS(MS(___6__basic_ostream_DU__char_traits_D_std___std__QAEAAV01__K_Z), ss, 0xff, 0);
        check(cpu.EAX == ss && memcmp(isaac_g(outbuf), "0XFF", 4) == 0 &&
              isaac_r32(isaac_r32(sb + 0x20)) == outbuf + 4 && isaac_r32(isaac_r32(sb + 0x30)) == 12,
              "operator<<(unsigned __int64) formats hex|showbase|uppercase into the put area");
        isaac_w32(B + 0x14, 0x201);
        isaac_w32(B + 0x20, 6); *(uint8_t *)isaac_g(B + 0x40) = '.';
        CALL_THIS(MS(___6__basic_ostream_DU__char_traits_D_std___std__QAEAAV01__K_Z), ss, 42, 0);
        check(memcmp(isaac_g(outbuf + 4), "....42", 6) == 0 && isaac_r32(B + 0x20) == 0,
              "width 6 right-adjusts with the fill char and resets width to 0");
        for (i = 0; i < 2; ++i) *(uint8_t *)isaac_g(val + i) = "hi"[i];
        CALL_THIS(MS(__write___basic_ostream_DU__char_traits_D_std___std__QAEAAV12_PBD_J_Z), ss, val, 2, 0);
        CALL_THIS(MS(__put___basic_ostream_DU__char_traits_D_std___std__QAEAAV12_D_Z), ss, '!');
        check(memcmp(isaac_g(outbuf), "0XFF....42hi!", 13) == 0 && isaac_r32(B + 0x0c) == 0,
              "write/put append through sputn/sputc, stream good");
        isaac_w32(isaac_r32(sb + 0x30), 0);                /* put area full -> overflow virtual */
        before = g_vcalls;
        CALL_THIS(MS(__put___basic_ostream_DU__char_traits_D_std___std__QAEAAV12_D_Z), ss, 'x');
        check(g_vcalls == before + 1 && (isaac_r32(B + 0x0c) & 4) == 4,
              "a full put area dispatches overflow; EOF from it sets badbit");
        isaac_w32(B + 0x0c, 0);
        CALL_THIS(MS(__flush___basic_ostream_DU__char_traits_D_std___std__QAEAAV12_XZ), ss);
        check(cpu.EAX == ss && isaac_r32(B + 0x0c) == 0, "flush syncs through the vtable and stays good");

        /* destruction in the game's order: ~iostream (ecx=obj+0x20), ~ios, ~streambuf */
        CALL_THIS(MS(___1__basic_iostream_DU__char_traits_D_std___std__UAE_XZ), ss + 0x20);
        check(isaac_r32(B) == 0x10003060u && isaac_r32(B - 4) == 0x68 - 0x18,
              "~basic_iostream takes the vbase-adjusted this and rewinds vptr/vtordisp");
        CALL_THIS(MS(___1__basic_ios_DU__char_traits_D_std___std__UAE_XZ), B);
        check(isaac_r32(B + 0x30) == 0, "~basic_ios frees the ios_base locale");
        CALL_THIS(MS(___1__basic_streambuf_DU__char_traits_D_std___std__UAE_XZ), sb);
        check(isaac_r32(sb + 0x34) == 0, "~basic_streambuf frees the streambuf locale");
#undef CALL_THIS
#undef MS
    }

    /* Release 30 Wave 3 fastpaths + expanded tcache checks */
    {
        /* Expanded medium tcache (256 B payload -> class 272 B) reuses LIFO cleanly */
        uint32_t m0 = isaac_guest_alloc(256u);
        isaac_guest_free(m0);
        uint32_t m1 = isaac_guest_alloc(256u);
        check(m0 != 0u && m1 == m0, "wave3 expanded tcache reuses 256 B block LIFO");
        isaac_guest_free(m1);

        /* isaac_fast_vorbis_interleave: stereo clamp + exact bias trick */
        uint32_t vbuf = isaac_guest_alloc(64u);
        uint32_t vch0 = isaac_guest_alloc(32u);
        uint32_t vch1 = isaac_guest_alloc(32u);
        uint32_t vpp  = isaac_guest_alloc(16u);
        float c0[4] = { 0.0f, 0.5f, 2.0f, -2.0f };
        float c1[4] = { -0.5f, 0.25f, -1.5f, 1.5f };
        memcpy(isaac_g(vch0), c0, sizeof c0);
        memcpy(isaac_g(vch1), c1, sizeof c1);
        isaac_w32(vpp, vch0);
        isaac_w32(vpp + 4u, vch1);
        int vok = isaac_fast_vorbis_interleave(2, vbuf, 2, vpp, 0, 4);
        int16_t out[8];
        memcpy(out, isaac_g(vbuf), sizeof out);
        check(vok == 1 && out[0] == 0 && out[1] == -16384 && out[2] == 16384 && out[3] == 8192
              && out[4] == 32767 && out[5] == -32768 && out[6] == -32768 && out[7] == 32767,
              "wave3 vorbis_interleave matches stereo bias-trick and [-32768,32767] clamp");
        /* channels=1, num_c=2 must decline to lifted downmixer */
        check(isaac_fast_vorbis_interleave(1, vbuf, 2, vpp, 0, 4) == 0,
              "wave3 vorbis_interleave declines downmix case to lifted");
        isaac_guest_free(vbuf); isaac_guest_free(vch0); isaac_guest_free(vch1); isaac_guest_free(vpp);

        /* isaac_fast_entity_quad_snap: axis-aligned snaps, rotated leaves untouched */
        uint32_t qva = isaac_guest_alloc(64u);
        float q1[8] = { 10.3f, 20.6f, 30.2f, 20.6f, 10.3f, 40.8f, 30.2f, 40.8f };
        float s1 = 2.0f, s2 = 2.0f;
        uint32_t s1b, s2b; memcpy(&s1b, &s1, 4); memcpy(&s2b, &s2, 4);
        memcpy(isaac_g(qva), q1, sizeof q1);
        isaac_fast_entity_quad_snap(qva, s1b, s2b);
        float q1o[8]; memcpy(q1o, isaac_g(qva), sizeof q1o);
        check(q1o[0] == 10.5f && q1o[4] == 10.5f && q1o[1] == 20.5f && q1o[3] == 20.5f
              && q1o[2] == 30.0f && q1o[6] == 30.0f && q1o[5] == 41.0f && q1o[7] == 41.0f,
              "wave3 entity_quad_snap rounds axis-aligned corners identically to roundf(v*s)/s");
        float q2[8] = { 10.3f, 20.6f, 30.2f, 21.1f, 11.7f, 40.8f, 30.2f, 40.8f };
        memcpy(isaac_g(qva), q2, sizeof q2);
        isaac_fast_entity_quad_snap(qva, s1b, s2b);
        check(memcmp(isaac_g(qva), q2, sizeof q2) == 0,
              "wave3 entity_quad_snap leaves non-axis-aligned quad untouched");
        isaac_guest_free(qva);

        /* isaac_fast_anm2_render_layer_skip: disabled layer or out-of-range frame */
        uint32_t lyr = isaac_guest_alloc(32u);
        memset(isaac_g(lyr), 0, 32u);
        check(isaac_fast_anm2_render_layer_skip(lyr, 0u, 0u) == 1,
              "wave3 anm2_render_layer_skip skips disabled layer");
        *(uint8_t *)isaac_g(lyr + 0xcu) = 1u;
        isaac_w32(lyr + 8u, 5u);
        check(isaac_fast_anm2_render_layer_skip(lyr, 5u, 0u) == 1
              && isaac_fast_anm2_render_layer_skip(lyr, (uint32_t)-1, 0u) == 1,
              "wave3 anm2_render_layer_skip skips out-of-range frame");
        isaac_guest_free(lyr);
    }

    /* Release 31 Hog #3/#4/#5: SIMD128 audio/Vorbis parity, SmartPointer assign,
     * 0x00a66e30 texture-map gen cache, and shim fastpath IC isolation. */
    {
        /* 1. isaac_audio_pcm_to_f32: stereo16 (unaligned + tail), mono16, 8-bit */
        uint8_t raw[64];
        int16_t s16_in[22] = {
            -32768, 32767, -1, 0, 1, 16384, -16384, 12345, -23456, 32766, -32767,
            4096, -4096, 8192, -8192, 512, -512, 7, -7, 30000, -30000, 256
        };
        memcpy(raw + 1, s16_in, sizeof s16_in); /* deliberate unaligned offset */
        float c0[16], c1[16];
        memset(c0, 0xaa, sizeof c0); memset(c1, 0xbb, sizeof c1);
        isaac_audio_pcm_to_f32(raw + 1, 11u, 2, 16, c0, c1);
        int pcm_ok = 1;
        for (int i = 0; i < 11; ++i) {
            float e0 = (float)s16_in[i * 2] / 32768.0f;
            float e1 = (float)s16_in[i * 2 + 1] / 32768.0f;
            if (memcmp(&c0[i], &e0, 4) != 0 || memcmp(&c1[i], &e1, 4) != 0) pcm_ok = 0;
        }
        check(pcm_ok, "r31 pcm_to_f32: unaligned stereo16 (SIMD + tail) bit-exact");
        isaac_audio_pcm_to_f32(raw + 1, 11u, 1, 16, c0, NULL);
        pcm_ok = 1;
        for (int i = 0; i < 11; ++i) {
            float e0 = (float)s16_in[i] / 32768.0f;
            if (memcmp(&c0[i], &e0, 4) != 0) pcm_ok = 0;
        }
        check(pcm_ok, "r31 pcm_to_f32: unaligned mono16 (SIMD + tail) bit-exact");
        uint8_t u8_in[6] = { 0u, 255u, 128u, 64u, 192u, 1u };
        isaac_audio_pcm_to_f32(u8_in, 3u, 2, 8, c0, c1);
        check(c0[0] == -1.0f && c1[0] == 127.0f / 128.0f && c0[1] == 0.0f && c1[1] == -0.5f
              && c0[2] == 0.5f && c1[2] == -127.0f / 128.0f,
              "r31 pcm_to_f32: stereo8 exact");

        /* 2. SIMD128 isaac_fast_vorbis_interleave: 11 stereo frames (SIMD 4+4 + 3 tail) */
        {
            uint32_t vb = isaac_guest_alloc(64u), vc0 = isaac_guest_alloc(64u),
                     vc1 = isaac_guest_alloc(64u), vpp = isaac_guest_alloc(16u);
            float f0[11] = { -0.0f, 0.0f, 0.5f, -0.5f, 1.0f, -1.0f, 2.5f, -2.5f, 0.125f, -0.25f, 0.75f };
            float f1[11] = { 0.25f, -0.125f, -1.5f, 1.5f, 0.0f, -0.0f, -0.75f, 0.5f, 3.0f, -3.0f, 0.0625f };
            memcpy(isaac_g(vc0), f0, sizeof f0);
            memcpy(isaac_g(vc1), f1, sizeof f1);
            isaac_w32(vpp, vc0); isaac_w32(vpp + 4u, vc1);
            int ok = isaac_fast_vorbis_interleave(2, vb, 2, vpp, 0, 11);
            int16_t got[22], want[22];
            memcpy(got, isaac_g(vb), sizeof got);
            for (int j = 0; j < 11; ++j) {
                float a = f0[j] + 384.0f, b = f1[j] + 384.0f;
                int32_t ba, bb; memcpy(&ba, &a, 4); memcpy(&bb, &b, 4);
                int32_t sa = (int32_t)((uint32_t)ba + 0xbc400000u);
                int32_t sb = (int32_t)((uint32_t)bb + 0xbc400000u);
                if ((uint32_t)(sa + 0x8000) > 0xffffu) sa = ((sa >> 31) & (int32_t)0xffff0001u) + 0x7fff;
                if ((uint32_t)(sb + 0x8000) > 0xffffu) sb = ((sb >> 31) & (int32_t)0xffff0001u) + 0x7fff;
                want[j * 2] = (int16_t)sa; want[j * 2 + 1] = (int16_t)sb;
            }
            check(ok == 1 && memcmp(got, want, sizeof want) == 0,
                  "r31 vorbis_interleave: SIMD128 11-frame stereo bit-exact vs scalar bias trick");
            isaac_guest_free(vb); isaac_guest_free(vc0); isaac_guest_free(vc1); isaac_guest_free(vpp);
        }

        /* 3. SIMD128 isaac_fast_inverse_mdct vs scalar reference across n=64,256,512,2048 */
        {
            const uint32_t sizes[4] = { 64u, 256u, 512u, 2048u };
            int all_imdct_ok = 1;
            for (int si = 0; si < 4; ++si) {
                const uint32_t n = sizes[si], n2 = n >> 1, n4 = n >> 2, n8 = n >> 3;
                uint32_t mem = isaac_guest_alloc(0x800u + (n + n2 * 3u + n4 + n8) * 4u + 64u);
                memset(isaac_g(mem), 0, 0x800u);
                uint32_t fva = mem;
                uint32_t buf_va = mem + 0x800u;
                uint32_t a_va = buf_va + n * 4u;
                uint32_t b_va = a_va + n2 * 4u;
                uint32_t c_va = b_va + n2 * 4u;
                uint32_t br_va = c_va + n4 * 4u;
                isaac_w32(fva + 0x43cu, a_va);
                isaac_w32(fva + 0x444u, b_va);
                isaac_w32(fva + 0x44cu, c_va);
                isaac_w32(fva + 0x45cu, br_va);
                float *in = (float *)isaac_g(buf_va);
                float *A = (float *)isaac_g(a_va), *B = (float *)isaac_g(b_va), *C = (float *)isaac_g(c_va);
                uint16_t *br = (uint16_t *)isaac_g(br_va);
                uint32_t rng = 0x13579bdfu ^ (n * 2654435761u);
                for (uint32_t i = 0; i < n; ++i) { rng = rng * 1664525u + 1013904223u; in[i] = ((int32_t)rng / 2147483648.0f) * 0.5f; }
                for (uint32_t i = 0; i < n2; ++i) { rng = rng * 1664525u + 1013904223u; A[i] = ((int32_t)rng / 2147483648.0f); }
                for (uint32_t i = 0; i < n2; ++i) { rng = rng * 1664525u + 1013904223u; B[i] = ((int32_t)rng / 2147483648.0f); }
                for (uint32_t i = 0; i < n4; ++i) { rng = rng * 1664525u + 1013904223u; C[i] = ((int32_t)rng / 2147483648.0f); }
                for (uint32_t i = 0; i < n8; ++i) br[i] = (uint16_t)(((i * 7u) % (n8)) * 4u);
                /* Scalar reference matching stb_vorbis Steps 1..8 */
                float *ref = (float *)malloc(n * 4u), *ref2 = (float *)malloc(n2 * 4u);
                memcpy(ref, in, n * 4u);
                {
                    float *d = ref2 + n2 - 2; const float *AA = A, *e = ref, *es = ref + n2;
                    for (; e != es; e += 4, AA += 2, d -= 2) { d[1] = AA[0]*e[0] - AA[1]*e[2]; d[0] = AA[0]*e[2] + AA[1]*e[0]; }
                    for (e = ref + n2 - 3; ref2 <= d; d -= 2, AA += 2, e -= 4) { d[1] = -e[2]*AA[0] - -e[0]*AA[1]; d[0] = -e[0]*AA[0] - AA[1]*e[2]; }
                }
                {
                    const float *AA = A + n2 - 8;
                    if (A <= AA) {
                        const float *e0 = ref2 + n4 + 2, *e1 = ref2 + 2; float *d0 = ref + n4, *d1 = ref + 1;
                        do {
                            float a = e0[-2], b = e1[-2], v41 = e0[-1] - e1[-1], c = e0[0], dv = e1[0], v43 = e0[1] - e1[1];
                            d0[1] = e0[-1]+e1[-1]; d0[0] = e1[-2]+e0[-2]; d1[0] = v41*AA[4]-(a-b)*AA[5]; d1[-1] = (a-b)*AA[4]+v41*AA[5];
                            d0[3] = e1[1]+e0[1]; d0[2] = e0[0]+e1[0]; d1[2] = v43*AA[0]-(c-dv)*AA[1]; d1[1] = v43*AA[1]+(c-dv)*AA[0];
                            e1 += 4; e0 += 4; AA -= 8; d1 += 4; d0 += 4;
                        } while (A <= AA);
                    }
                }
                /* Step 3 scalar helpers */
                {
                    int ld = 0; for (uint32_t t = n; t; t >>= 1) ++ld;
                    /* iter0 x2 */
                    for (int h = 0; h < 2; ++h) {
                        float *e2 = ref + (int)(h == 0 ? n2 - 1 : n2 - n4 - 1) - (int)n8, *e0 = e2 + (int)n8 - 2;
                        const float *Ap = A;
                        for (int ii = (int)(n >> 4) >> 2; ii > 0; --ii, Ap += 32, e2 -= 8, e0 -= 8) {
                            for (int p = 0; p < 4; ++p) {
                                int o0 = 2 - p*2, o2 = -p*2;
                                float k00 = e0[o0] - e2[o2], k01 = e0[o0-1] - e2[o2-1];
                                e0[o0] += e2[o2]; e0[o0-1] += e2[o2-1];
                                e2[o2] = k00*Ap[p*8] - k01*Ap[p*8+1]; e2[o2-1] = k01*Ap[p*8] + k00*Ap[p*8+1];
                            }
                        }
                    }
                    /* r_loop x4 at k1=16 + loop */
                    for (int h = 0; h < 4; ++h) {
                        float *e2 = ref + (int)(n2 - n8 * (uint32_t)h - 1) - (int)(n >> 4), *e0 = e2 + (int)(n >> 4) - 2;
                        const float *Ap = A;
                        for (int ii = (int)(n >> 5) >> 2; ii > 0; --ii, e2 -= 8, e0 -= 8) {
                            for (int p = 0; p < 4; ++p, Ap += 16) {
                                int o0 = 2 - p*2, o2 = -p*2;
                                float k00 = e0[o0] - e2[o2], k01 = e0[o0-1] - e2[o2-1];
                                e0[o0] += e2[o2]; e0[o0-1] += e2[o2-1];
                                e2[o2] = k00*Ap[0] - k01*Ap[1]; e2[o2-1] = k00*Ap[1] + k01*Ap[0];
                            }
                        }
                    }
                    int l = 2, lim = 4, bound = (ld - 4) >> 1;
                    while (l < bound) {
                        int k0 = (int)n >> (l + 2); lim <<= 1;
                        int i_off = (int)n2 - 1;
                        for (int h = lim; h != 0; --h, i_off -= k0) {
                            float *e2 = ref + i_off - (k0 >> 1), *e0 = e2 + (k0 >> 1) - 2;
                            const float *Ap = A; int k1 = 1 << (l + 3);
                            for (int ii = ((int)n >> (l + 4)) >> 2; ii > 0; --ii, e2 -= 8, e0 -= 8) {
                                for (int p = 0; p < 4; ++p, Ap += k1) {
                                    int o0 = 2 - p*2, o2 = -p*2;
                                    float k00 = e0[o0] - e2[o2], k01 = e0[o0-1] - e2[o2-1];
                                    e0[o0] += e2[o2]; e0[o0-1] += e2[o2-1];
                                    e2[o2] = k00*Ap[0] - k01*Ap[1]; e2[o2-1] = k00*Ap[1] + k01*Ap[0];
                                }
                            }
                        }
                        ++l;
                    }
                    if (l < ld - 7) {
                        int kbase = 1 << l, sh = l + 6, count = (ld - 7) - l;
                        do {
                            int k0 = (int)n >> (sh - 4), k1 = kbase << 3, rlim = (int)n >> sh; kbase <<= 1;
                            const float *A0 = A; int i_off = (int)n2 - 1;
                            for (; rlim > 0; --rlim, A0 += k1 * 4, i_off -= 8) {
                                float *e2 = ref + i_off - (k0 >> 1), *e0 = e2 + (k0 >> 1) - 2;
                                for (int c = kbase; c > 0; --c, e2 -= k0, e0 -= k0) {
                                    for (int p = 0; p < 4; ++p) {
                                        int o0 = 2 - p*2, o2 = -p*2;
                                        float k00 = e0[o0] - e2[o2], k01 = e0[o0-1] - e2[o2-1];
                                        e0[o0] += e2[o2]; e0[o0-1] += e2[o2-1];
                                        e2[o2] = k00*A0[p*k1] - k01*A0[p*k1+1]; e2[o2-1] = k00*A0[p*k1+1] + k01*A0[p*k1];
                                    }
                                }
                            }
                            ++sh; --count;
                        } while (count != 0);
                    }
                    /* ld654 */
                    {
                        const float A2 = A[n >> 3]; float *z = ref + n2 - 1, *base = z - 16 * (int)(n >> 5);
                        for (; base < z; z -= 16) {
                            float f13=z[-1]-z[-9], f10=z[-9]+z[-1], f4=z[0]-z[-8], f6=z[-8]+z[0];
                            float f17=z[-3]-z[-11], f11=z[-11]+z[-3], f7=z[-2]-z[-10], f14=z[-10]+z[-2];
                            float f15=z[-14]-z[-6], f12=z[-6]+z[-14], f5=(f17+f7)*A2, f8=z[-5]-z[-13];
                            float f18=(f17-f7)*A2; f7=z[-12]-z[-4]; float f20=z[-4]+z[-12];
                            f17=z[-7]-z[-15]; float f16=z[-15]+z[-7], f21=z[-13]+z[-5], f9=f6-f20; f20+=f6;
                            float f19=(f17+f15)*A2; f17=(f15-f17)*A2; f6=f12+f14; f14-=f12; f12=f11-f16; f16+=f11;
                            z[0]=f6+f20; z[-2]=f20-f6; f6=f10-f21; f21+=f10; z[-4]=f12+f9; z[-6]=f9-f12;
                            f9=f4+f8; f4-=f8; z[-1]=f16+f21; z[-3]=f21-f16; z[-7]=f6+f14; f12=f19+f5; z[-5]=f6-f14;
                            f5-=f19; f14=f18-f17; f17+=f18; z[-8]=f12+f9; z[-10]=f9-f12; z[-12]=f14+f4; z[-14]=f4-f14;
                            f4=f13+f7; f13-=f7; z[-9]=f17+f4; z[-11]=f4-f17; z[-13]=f13-f5; z[-15]=f13+f5;
                        }
                    }
                    /* step 4 + step 7 + step 8 */
                    {
                        float *d0 = ref2 + n2 - 4, *d1 = ref2 + n4 - 4, *d2 = ref2 + n2 - 2;
                        const uint16_t *bp = br;
                        for (; ref2 <= d1; d1 -= 4, bp += 2, d2 -= 4) {
                            unsigned k = bp[0]; d2[1]=ref[k]; d2[0]=ref[k+1]; d1[3]=ref[k+2]; d1[2]=ref[k+3];
                            k = bp[1]; d2[-1]=ref[k]; d2[-2]=ref[k+1]; d1[1]=ref[k+2]; d1[0]=ref[k+3];
                        }
                        const float *Cp = C + 2; float *d = ref2 + 2;
                        do {
                            float a02=d[-1]+d0[3], a11=d[-2]-d0[2], b0=d[-2]+d0[2];
                            float b1=Cp[-2]*a02+Cp[-1]*a11, b2=Cp[-1]*a02-Cp[-2]*a11, a13=d[-1]-d0[3];
                            d[-2]=b0+b1; d[-1]=a13+b2; d0[2]=b0-b1; d0[3]=b2-a13;
                            float s=d[1]+d0[1], t=d[0]-d0[0], v=d[0]+d0[0], w=d[1]-d0[1];
                            float u=Cp[1]*s-Cp[0]*t, x=Cp[1]*t+Cp[0]*s;
                            d[0]=v+x; d[1]=w+u; d0[0]=v-x; d0[1]=u-w;
                            Cp += 4; d0 -= 4; d += 4;
                        } while (d - 2 < d0);
                    }
                    {
                        float *d0 = ref + n2 - 4, *d1 = ref + 2, *d2 = ref + n2 + 2, *d3 = d0 + n2 + 2;
                        const float *e = ref2 + n2 - 8, *Bp = B + n2 - 2;
                        for (; ref2 <= e; e -= 8, Bp -= 8, d1 += 4, d2 += 4, d0 -= 4, d3 -= 4) {
                            float p0 = Bp[1]*e[6]-Bp[0]*e[7], p1 = -e[6]*Bp[0]-Bp[1]*e[7];
                            d1[-2]=p0; d0[3]=-p0; d2[-2]=p1; d3[1]=p1;
                            p0 = Bp[-1]*e[4]-Bp[-2]*e[5]; p1 = -e[4]*Bp[-2]-Bp[-1]*e[5];
                            d1[-1]=p0; d0[2]=-p0; d2[-1]=p1; d3[0]=p1;
                            p0 = Bp[-3]*e[2]-Bp[-4]*e[3]; p1 = -e[2]*Bp[-4]-Bp[-3]*e[3];
                            d1[0]=p0; d0[1]=-p0; d2[0]=p1; d3[-1]=p1;
                            p0 = Bp[-5]*e[0]-Bp[-6]*e[1]; p1 = -e[0]*Bp[-6]-Bp[-5]*e[1];
                            d1[1]=p0; d0[0]=-p0; d2[1]=p1; d3[-2]=p1;
                        }
                    }
                }
                isaac_fast_inverse_mdct(buf_va, n, fva, 0u);
                if (memcmp(in, ref, n * 4u) != 0) all_imdct_ok = 0;
                free(ref); free(ref2);
                isaac_guest_free(mem);
            }
            check(all_imdct_ok, "r31 inverse_mdct: SIMD128 Steps 1-8 bit-exact vs scalar for n=64,256,512,2048");
        }

        /* 4. isaac_fast_vorbis_finish_frame (0x00aa4f20) */
        {
            uint32_t mem = isaac_guest_alloc(4096u);
            memset(isaac_g(mem), 0, 4096u);
            uint32_t fva = mem, cb0 = mem + 0x600u, cb1 = mem + 0x700u,
                     pw0 = mem + 0x800u, pw1 = mem + 0x900u, win0 = mem + 0xa00u;
            isaac_w32(fva + 4u, 2u);
            isaac_w32(fva + 0x80u, 18u); /* blocksize_0 = 18 -> prev = 9 (SIMD 4+4 + 1 tail) */
            isaac_w32(fva + 0x330u, cb0); isaac_w32(fva + 0x334u, cb1);
            isaac_w32(fva + 0x3b0u, pw0); isaac_w32(fva + 0x3b4u, pw1);
            isaac_w32(fva + 0x454u, win0);
            float *fc0 = (float *)isaac_g(cb0), *fc1 = (float *)isaac_g(cb1);
            float *fp0 = (float *)isaac_g(pw0), *fp1 = (float *)isaac_g(pw1), *fw = (float *)isaac_g(win0);
            for (int i = 0; i < 20; ++i) { fc0[i] = (float)(i + 1) * 0.25f; fc1[i] = (float)(i + 1) * -0.5f; }
            for (int i = 0; i < 9; ++i) { fp0[i] = (float)(i + 2); fp1[i] = (float)(i + 3); fw[i] = (float)(i + 1) * 0.1f; }
            /* prev == 0: returns 0, copies len-right to pw */
            int32_t ret0 = -1;
            int ok0 = isaac_fast_vorbis_finish_frame(fva, 18, 2, 11, &ret0);
            check(ok0 == 1 && ret0 == 0 && isaac_r32(fva + 0x3f0u) == 7u && fp0[0] == fc0[11] && fp1[6] == fc1[17],
                  "r31 vorbis_finish_frame: prev=0 returns 0 and copies tail to previous_window");
            /* prev == 9: SIMD overlap-add + samples_output update */
            isaac_w32(fva + 0x3f0u, 9u);
            isaac_w32(fva + 0x598u, 100u);
            for (int i = 0; i < 20; ++i) { fc0[i] = (float)(i + 1) * 0.25f; fc1[i] = (float)(i + 1) * -0.5f; }
            for (int i = 0; i < 9; ++i) { fp0[i] = (float)(i + 2); fp1[i] = (float)(i + 3); }
            float want0[9], want1[9];
            for (int i = 0; i < 9; ++i) {
                want0[i] = fp0[i] * fw[8 - i] + fc0[2 + i] * fw[i];
                want1[i] = fp1[i] * fw[8 - i] + fc1[2 + i] * fw[i];
            }
            int32_t ret1 = -1;
            int ok1 = isaac_fast_vorbis_finish_frame(fva, 18, 2, 11, &ret1);
            check(ok1 == 1 && ret1 == 9 && isaac_r32(fva + 0x598u) == 109u
                  && memcmp(fc0 + 2, want0, sizeof want0) == 0
                  && memcmp(fc1 + 2, want1, sizeof want1) == 0,
                  "r31 vorbis_finish_frame: SIMD128 overlap-add & samples_output bit-exact");
            isaac_w32(fva + 0x3f0u, 5u); /* mismatch blocksize -> decline */
            check(isaac_fast_vorbis_finish_frame(fva, 18, 2, 11, &ret1) == 0,
                  "r31 vorbis_finish_frame: invalid prev window declines to lifted");
            isaac_guest_free(mem);
        }

        /* 5. isaac_fast_vorbis_compute_floor1 (0x00aa40e0) */
        {
            float saved_inv[256];
            memcpy(saved_inv, isaac_g(0x00b4e8a0u), sizeof saved_inv);
            for (int i = 0; i < 256; ++i) ((float *)isaac_g(0x00b4e8a0u))[i] = (float)(i + 1) * 0.01f;
            uint32_t mem = isaac_guest_alloc(4096u);
            memset(isaac_g(mem), 0, 4096u);
            uint32_t fva = mem, map_va = mem + 0x200u, chan_va = mem + 0x240u,
                     fl_va = mem + 0x300u, out_va = mem + 0xa00u, fy_va = mem + 0xc00u;
            isaac_w32(fva + 0x114u, fl_va);
            isaac_w16(fva + 0x94u, 1u); /* floor_type[0] = 1 */
            isaac_w32(map_va + 4u, chan_va);
            *(uint8_t *)isaac_g(chan_va + 2u) = 0u;
            *(uint8_t *)isaac_g(map_va + 9u) = 0u;
            *(uint8_t *)isaac_g(fl_va + 0x634u) = 2u; /* mult = 2 */
            isaac_w32(fl_va + 0x638u, 4u);            /* values = 4 */
            /* Xlist: [0]=0, [1]=10, [2]=4, [3]=7; sorted_order: 0, 2, 3, 1 */
            uint16_t xl[4] = { 0u, 10u, 4u, 7u };
            uint8_t ord[4] = { 0u, 2u, 3u, 1u };
            int16_t fy[4]  = { 10, 40, 25, -1 }; /* point 3 skipped (-1) */
            memcpy(isaac_g(fl_va + 0x152u), xl, sizeof xl);
            memcpy(isaac_g(fl_va + 0x346u), ord, sizeof ord);
            memcpy(isaac_g(fy_va), fy, sizeof fy);
            float *out = (float *)isaac_g(out_va), want[20];
            for (int i = 0; i < 20; ++i) { out[i] = 1.0f; want[i] = 1.0f; }
            /* Scalar reference: (0,20)->(4,50)->(10,80), flat tail 10..19 at 80 */
            {
                const float *inv = (const float *)isaac_g(0x00b4e8a0u);
                int lx = 0, ly = 20;
                int segx[2] = { 4, 10 }, segy[2] = { 50, 80 };
                for (int s = 0; s < 2; ++s) {
                    int hx = segx[s], hy = segy[s], dy = hy - ly, dx = hx - lx;
                    int base = dy / dx, sy = (dy < 0 ? -1 : 1) + base;
                    int ady = (dy < 0 ? -dy : dy) - (base < 0 ? -base : base) * dx;
                    int err = 0, y = ly, x = lx;
                    want[x] *= inv[y]; ++x;
                    while (x < hx) { err += ady; if (err >= dx) { err -= dx; y += sy; } else y += base; want[x] *= inv[y]; ++x; }
                    lx = hx; ly = hy;
                }
                for (int x = lx; x < 20; ++x) want[x] *= inv[ly];
            }
            int32_t fret = 0;
            int fok = isaac_fast_vorbis_compute_floor1(fva, map_va, 0, 40, out_va, fy_va, &fret);
            check(fok == 1 && fret == 1 && memcmp(out, want, sizeof want) == 0,
                  "r31 compute_floor1: Bresenham + skipped point + SIMD128 flat tail bit-exact");
            /* floor_type == 0 sets f->error = 0x15 and returns 0 */
            isaac_w16(fva + 0x94u, 0u);
            fok = isaac_fast_vorbis_compute_floor1(fva, map_va, 0, 40, out_va, fy_va, &fret);
            check(fok == 1 && fret == 0 && isaac_r32(fva + 0x74u) == 0x15u,
                  "r31 compute_floor1: floor_type=0 reports VORBIS_feature_not_supported");
            memcpy(isaac_g(0x00b4e8a0u), saved_inv, sizeof saved_inv);
            isaac_guest_free(mem);
        }

        /* 6. isaac_fast_vorbis_decode_residue (slow Huffman + in-page segment) & packet_rest */
        {
            uint32_t saved_rl[5];
            float saved_inv[256];
            memcpy(saved_rl, isaac_g(0x00ba8c3cu), sizeof saved_rl);
            memcpy(saved_inv, isaac_g(0x00b4e8a0u), sizeof saved_inv);
            uint32_t rl[5] = { 0u, 256u, 128u, 86u, 64u };
            memcpy(isaac_g(0x00ba8c3cu), rl, sizeof rl);
            for (int i = 0; i < 256; ++i) ((float *)isaac_g(0x00b4e8a0u))[i] = 1.0f;

            uint32_t mem = isaac_guest_alloc(32768u);
            memset(isaac_g(mem), 0, 32768u);
            uint32_t fva = mem;
            uint32_t cb_va = mem + 0x800u;     /* 2 codebooks x 0x830 = 0x1060 */
            uint32_t cb0 = cb_va, cb1 = cb_va + 0x830u;
            uint32_t rcfg = mem + 0x2000u;
            uint32_t cwlen0 = mem + 0x2100u, cwlen1 = mem + 0x2120u;
            uint32_t scw1 = mem + 0x2140u, sval1 = mem + 0x2160u;
            uint32_t mult1 = mem + 0x2200u;
            uint32_t cdata = mem + 0x2400u, cdat0 = mem + 0x2420u, rbooks = mem + 0x2440u;
            uint32_t out0 = mem + 0x2800u, out1 = mem + 0x2c00u, rbufs = mem + 0x3000u, dnd = mem + 0x3010u;
            uint32_t strm = mem + 0x3100u;
            /* Codebook 0 (classbook): dims=1, entries=2, fast_huff 1-bit code 0 -> sym 0 */
            isaac_w32(cb0, 1u); isaac_w32(cb0 + 4u, 2u); isaac_w32(cb0 + 8u, cwlen0);
            *(uint8_t *)isaac_g(cwlen0) = 1u; *(uint8_t *)isaac_g(cwlen0 + 1u) = 1u;
            for (uint32_t k = 0; k < 1024u; ++k) isaac_w16(cb0 + 0x24u + k * 2u, (uint16_t)(k & 1u));
            /* Codebook 1 (residue book, dims=8): entry 0 = fast 1-bit '0', entry 1 = SLOW 12-bit 0xfff! */
            isaac_w32(cb1, 8u); isaac_w32(cb1 + 4u, 10u); isaac_w32(cb1 + 8u, cwlen1);
            *(uint8_t *)isaac_g(cb1 + 0x15u) = 1u; /* lookup_type */
            isaac_w32(cb1 + 0x1cu, mult1);
            isaac_w32(cb1 + 0x824u, scw1); isaac_w32(cb1 + 0x828u, sval1); isaac_w32(cb1 + 0x82cu, 2u);
            for (uint32_t k = 0; k < 10u; ++k) *(uint8_t *)isaac_g(cwlen1 + k) = 12u;
            *(uint8_t *)isaac_g(cwlen1 + 0u) = 1u;
            *(uint8_t *)isaac_g(cwlen1 + 1u) = 12u;
            /* sorted_codewords (MSB-aligned bit-reversed): 0x00000000 -> sym 0, 0xfff00000 -> sym 1 */
            isaac_w32(scw1, 0x00000000u); isaac_w32(scw1 + 4u, 0xfff00000u);
            isaac_w32(sval1, 0u); isaac_w32(sval1 + 4u, 1u);
            /* fast_huff: even -> 0 (1-bit), odd -> -1 (triggers slow Huffman!) */
            for (uint32_t k = 0; k < 1024u; ++k)
                isaac_w16(cb1 + 0x24u + k * 2u, (k & 1u) ? (uint16_t)0xffffu : 0u);
            float m1_vals[16] = {
                1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f, 7.0f, 8.0f,
                10.0f, 20.0f, 30.0f, 40.0f, 50.0f, 60.0f, 70.0f, 80.0f
            };
            memcpy(isaac_g(mult1), m1_vals, sizeof m1_vals);
            /* Residue 0: type=2, begin=0, end=16, part_size=8 (2 partitions), nclass=1, classbook=0 */
            isaac_w32(fva + 4u, 2u);
            isaac_w32(fva + 0x8cu, cb_va);
            isaac_w16(fva + 0x11cu, 2u);
            isaac_w32(fva + 0x19cu, rcfg);
            isaac_w32(rcfg, 0u); isaac_w32(rcfg + 4u, 16u); isaac_w32(rcfg + 8u, 8u);
            *(uint8_t *)isaac_g(rcfg + 0xcu) = 1u; *(uint8_t *)isaac_g(rcfg + 0xdu) = 0u;
            isaac_w32(rcfg + 0x10u, cdata); isaac_w32(rcfg + 0x14u, rbooks);
            isaac_w32(cdata, cdat0); isaac_w32(cdata + 4u, cdat0);
            *(uint8_t *)isaac_g(cdat0) = 0u;
            for (int p = 0; p < 8; ++p) isaac_w16(rbooks + (uint32_t)p * 2u, p == 0 ? 1u : (uint16_t)0xffffu);
            /* Bitstream across 2 in-page segments (seg0=1 byte, seg1=4 bytes):
             * part0: classbit=0 (1b), res sym0=0 (1b) -> bits 0,0
             * part1: classbit=0 (1b), res sym1=0xfff (12b) -> bit 0, then twelve 1s!
             * Total 15 bits = 0b0111_1111_1111_1000 = 0x7ff8 -> bytes 0xf8, 0x7f, 0x00, 0x00, 0x00 */
            uint8_t pkt[5] = { 0xf8u, 0x7fu, 0x00u, 0x00u, 0x00u };
            memcpy(isaac_g(strm), pkt, sizeof pkt);
            isaac_w32(fva + 0x20u, strm); isaac_w32(fva + 0x28u, strm + 5u);
            isaac_w32(fva + 0x46cu, 2u); /* segment_count = 2 */
            *(uint8_t *)isaac_g(fva + 0x470u) = 1u;
            *(uint8_t *)isaac_g(fva + 0x471u) = 4u;
            *(uint8_t *)isaac_g(fva + 0x570u) = 1u; /* bytes_in_seg = 1 */
            isaac_w32(fva + 0x574u, 1u);            /* next_seg = 1 */
            isaac_w32(fva + 0x578u, 0u);            /* last_seg = 0 */
            isaac_w32(rbufs, out0); isaac_w32(rbufs + 4u, out1);
            *(uint8_t *)isaac_g(dnd) = 0u; *(uint8_t *)isaac_g(dnd + 1u) = 0u;
            void *rsn = isaac_fast_vorbis_res_snap(fva, out0, out1, 16);
            int rok = isaac_fast_vorbis_decode_residue(fva, rbufs, 2, 16, 0u, dnd, NULL, NULL);
            float *fo0 = (float *)isaac_g(out0), *fo1 = (float *)isaac_g(out1);
            check(rok == 1 && fo0[0] == 1.0f && fo1[0] == 2.0f && fo0[3] == 7.0f && fo1[3] == 8.0f
                  && fo0[4] == 10.0f && fo1[4] == 20.0f && fo0[7] == 70.0f && fo1[7] == 80.0f
                  && isaac_r32(fva + 0x578u) == 1u,
                  "r31 decode_residue: dims=8 SIMD + 12-bit slow Huffman + in-page segment crossing");
            check(rsn && !isaac_fast_vorbis_res_equal(rsn), "r31 res_snap detects decode state change");
            isaac_fast_vorbis_res_restore(rsn);
            check(isaac_fast_vorbis_res_equal(rsn), "r31 res_restore returns exact pre-call state");
            free(rsn);

            memcpy(isaac_g(0x00ba8c3cu), saved_rl, sizeof saved_rl);
            memcpy(isaac_g(0x00b4e8a0u), saved_inv, sizeof saved_inv);
            isaac_guest_free(mem);
        }

        /* 7. isaac_fast_sp_assign (0x0040c3b0) */
        {
            uint32_t mem = isaac_guest_alloc(1024u);
            memset(isaac_g(mem), 0, 1024u);
            uint32_t vt_h = mem, vt_m = mem + 0x20u, cs1 = mem + 0x40u, cs2 = mem + 0x60u,
                     h1 = mem + 0x80u, h2 = mem + 0xa0u, sp_dst = mem + 0xc0u, sp_src = mem + 0xd0u;
            uint32_t saved_cb = isaac_r32(0x00c7163cu);
            isaac_w32(0x00c7163cu, 0x00a12240u);
            isaac_w32(vt_h + 4u, 0x0040c6b0u); isaac_w32(vt_h + 8u, 0x0040c690u); isaac_w32(vt_h + 0xcu, 0x0040c630u);
            isaac_w32(vt_m + 0xcu, 0x00a157f0u); isaac_w32(vt_m + 0x10u, 0x00a159a0u);
            isaac_w32(h1, vt_h); isaac_w16(h1 + 4u, 4u); isaac_w32(h1 + 8u, vt_m); *(uint8_t *)isaac_g(h1 + 0xcu) = 1u; isaac_w32(h1 + 0x10u, cs1);
            isaac_w32(h2, vt_h); isaac_w16(h2 + 4u, 3u); isaac_w32(h2 + 8u, vt_m); *(uint8_t *)isaac_g(h2 + 0xcu) = 1u; isaac_w32(h2 + 0x10u, cs2);
            isaac_w32(sp_dst, 0x1111u); isaac_w32(sp_dst + 4u, h1);
            isaac_w32(sp_src, 0x2222u); isaac_w32(sp_src + 4u, h2);
            check(isaac_fast_sp_assign(sp_dst, sp_src) == 1
                  && isaac_r32(sp_dst) == 0x2222u && isaac_r32(sp_dst + 4u) == h2
                  && isaac_r16(h1 + 4u) == 3u && isaac_r16(h2 + 4u) == 4u,
                  "r31 sp_assign: swaps handles and updates both refcounts");
            /* Same-handle assign (cnt >= 2) keeps refcount invariant */
            check(isaac_fast_sp_assign(sp_dst, sp_src) == 1 && isaac_r16(h2 + 4u) == 4u,
                  "r31 sp_assign: same-handle assign preserves refcount");
            /* old_cnt == 2 must decline so owner-check runs in lifted */
            isaac_w16(h2 + 4u, 2u);
            isaac_w32(sp_src, 0x1111u); isaac_w32(sp_src + 4u, h1);
            check(isaac_fast_sp_assign(sp_dst, sp_src) == 0 && isaac_r16(h2 + 4u) == 2u && isaac_r16(h1 + 4u) == 3u,
                  "r31 sp_assign: old_cnt==2 declines untouched for owner-check");
            isaac_w32(0x00c7163cu, saved_cb);
            isaac_guest_free(mem);
        }

        /* 8. isaac_fast_a66e30 (0x00a66e30) + 0x00c37988 gen-cache invalidation */
        {
            uint32_t saved_m0 = isaac_r32(0x00c37988u), saved_m1 = isaac_r32(0x00c3798cu),
                     saved_sh = isaac_r32(0x00c379b8u), saved_cb = isaac_r32(0x00c7163cu);
            uint32_t saved_b[5];
            for (uint32_t i = 0; i < 5u; ++i) saved_b[i] = isaac_r32(0x00c79900u + i * 4u);
            uint32_t mem = isaac_guest_alloc(2048u);
            memset(isaac_g(mem), 0, 2048u);
            uint32_t sent = mem, n1 = mem + 0x40u, n2 = mem + 0x80u,
                     tex1 = mem + 0x100u, tex2 = mem + 0x180u,
                     vt_h = mem + 0x200u, vt_m = mem + 0x220u, cs1 = mem + 0x240u,
                     h1 = mem + 0x280u, h2 = mem + 0x2a0u,
                     shader = mem + 0x300u, svec = mem + 0x380u, dvec = mem + 0x3c0u,
                     batch = mem + 0x400u;
            isaac_w32(0x00c7163cu, 0x00a12240u);
            isaac_w32(vt_h + 4u, 0x0040c6b0u); isaac_w32(vt_h + 8u, 0x0040c690u); isaac_w32(vt_h + 0xcu, 0x0040c630u);
            isaac_w32(vt_m + 0xcu, 0x00a157f0u); isaac_w32(vt_m + 0x10u, 0x00a159a0u);
            isaac_w32(h1, vt_h); isaac_w16(h1 + 4u, 5u); isaac_w32(h1 + 8u, vt_m); *(uint8_t *)isaac_g(h1 + 0xcu) = 1u; isaac_w32(h1 + 0x10u, cs1);
            isaac_w32(h2, vt_h); isaac_w16(h2 + 4u, 5u); isaac_w32(h2 + 8u, vt_m); *(uint8_t *)isaac_g(h2 + 0xcu) = 1u; isaac_w32(h2 + 0x10u, cs1);
            /* Multimap with colliding key 0x42 -> n1 (tex1) -> right child n2 (tex2) */
            isaac_w32(sent, n1); isaac_w32(sent + 4u, n1); isaac_w32(sent + 8u, n2); *(uint8_t *)isaac_g(sent + 0xdu) = 1u;
            isaac_w32(n1, sent); isaac_w32(n1 + 4u, sent); isaac_w32(n1 + 8u, n2); *(uint8_t *)isaac_g(n1 + 0xdu) = 0u;
            isaac_w32(n1 + 0x10u, 0x42u); isaac_w32(n1 + 0x14u, tex1); isaac_w32(n1 + 0x18u, h1);
            isaac_w32(n2, sent); isaac_w32(n2 + 4u, n1); isaac_w32(n2 + 8u, sent); *(uint8_t *)isaac_g(n2 + 0xdu) = 0u;
            isaac_w32(n2 + 0x10u, 0x42u); isaac_w32(n2 + 0x14u, tex2); isaac_w32(n2 + 0x18u, h2);
            isaac_w32(tex1 + 0x48u, 0x42u); isaac_w32(tex2 + 0x48u, 0x42u);
            isaac_w32(0x00c37988u, sent); isaac_w32(0x00c3798cu, 2u);
            /* Shader uniform vector + blend {0,1,0,1,0} */
            isaac_w32(0x00c379b8u, shader);
            isaac_w32(svec, 0xaau); isaac_w32(svec + 4u, 0xbbu);
            isaac_w32(shader + 0x40u, svec); isaac_w32(shader + 0x44u, svec + 8u); isaac_w32(shader + 0x48u, svec + 8u);
            isaac_w32(batch + 0x28u, dvec); isaac_w32(batch + 0x2cu, dvec); isaac_w32(batch + 0x30u, dvec + 16u);
            isaac_w32(0x00c79900u, 0u); isaac_w32(0x00c79904u, 1u); isaac_w32(0x00c79908u, 0u);
            isaac_w32(0x00c7990cu, 1u); isaac_w32(0x00c79910u, 0u);
            isaac_fast_texmap_invalidate();
            /* Miss -> duplicate key walk finds tex2; sets flag bit 0 & copies vector */
            check(isaac_fast_a66e30(batch, tex2) == 1
                  && isaac_r32(batch + 8u) == tex2 && isaac_r32(batch + 0xcu) == h2
                  && isaac_r16(h2 + 4u) == 6u && (isaac_r8(batch + 4u) & 1u) == 1u
                  && isaac_r32(batch + 0x2cu) == dvec + 8u
                  && isaac_r32(dvec) == 0xaau && isaac_r32(dvec + 4u) == 0xbbu,
                  "r31 a66e30: multimap duplicate-key lookup, SmartPointer, blend flag & vector copy");
            /* Cache hit with non-default blend clears flag bit 0 */
            isaac_w32(0x00c79900u, 2u);
            check(isaac_fast_a66e30(batch, tex2) == 1 && (isaac_r8(batch + 4u) & 1u) == 0u
                  && isaac_r16(h2 + 4u) == 6u,
                  "r31 a66e30: O(1) cache hit clears blend flag bit 0 & keeps refcount stable");
            /* Mutate map (remove tex2) + invalidate -> declines cleanly */
            isaac_w32(n1 + 8u, sent); isaac_w32(0x00c3798cu, 1u);
            isaac_fast_texmap_invalidate();
            check(isaac_fast_a66e30(batch, tex2) == 0,
                  "r31 a66e30: invalidated cache notices removed texture and declines");
            /* Insufficient dst vector capacity declines without mutating refcount */
            isaac_w32(batch + 0x30u, dvec + 4u);
            check(isaac_fast_a66e30(batch, tex1) == 0 && isaac_r16(h1 + 4u) == 5u && isaac_r16(h2 + 4u) == 6u,
                  "r31 a66e30: small dst vector capacity declines untouched");
            isaac_w32(0x00c37988u, saved_m0); isaac_w32(0x00c3798cu, saved_m1);
            isaac_w32(0x00c379b8u, saved_sh); isaac_w32(0x00c7163cu, saved_cb);
            for (uint32_t i = 0; i < 5u; ++i) isaac_w32(0x00c79900u + i * 4u, saved_b[i]);
            isaac_fast_texmap_invalidate();
            isaac_guest_free(mem);
        }

        /* 9. recomp_call_indirect_ic shim fastpath never populates lifted IC slot */
        {
            extern void recomp_call_indirect_ic(CpuState *restrict s, uint32_t target,
                                                uint32_t *va_slot, void (**fn_slot)(CpuState *restrict));
            uint32_t stk = isaac_guest_alloc(64u);
            CpuState sc;
            memset(&sc, 0, sizeof sc);
            sc.ESP = stk + 32u;
            isaac_w32(sc.ESP, 0x00401234u);
            uint32_t shim_va = 0u;
            for (unsigned i = 0; i < isaac_import_count; ++i) {
                if (isaac_imports[i].symbol && strcmp(isaac_imports[i].symbol, "GetCurrentThreadId") == 0) {
                    shim_va = isaac_imports[i].shim_va;
                    break;
                }
            }
            uint32_t ic_va = 0u;
            void (*ic_fn)(CpuState *restrict) = NULL;
            if (shim_va) {
                recomp_call_indirect_ic(&sc, shim_va, &ic_va, &ic_fn);
                check(sc.EAX == 1u && sc.EIP == 0x00401234u && sc.ESP == stk + 36u
                      && ic_va == 0u && ic_fn == NULL,
                      "r31 shim_fast_dispatch: executes shim, purges stack, and leaves lifted IC empty");
            }
            isaac_guest_free(stk);
        }
    }

    test_r32_preload();

    /* Release 35 (#33/#34): compacted guest address map, 16 MiB overflow
     * segments, dynamic FS slot/hash/kid tables, and ISAAC_LOW_RAM budgets. */
    {
        extern uint32_t isaac_heap_ovf_seg_bytes(void);
        extern uint32_t isaac_heap_resolve_ovf_seg_bytes(const char *low_ram_env);
        extern uint32_t isaac_fs_slot_cap(void);
        extern uint32_t isaac_fs_resolve_win_slots(const char *slots_env, const char *low_ram_env);
        extern void     isaac_fs_set_win_slots(uint32_t slots);
        extern uint32_t isaac_fs_win_slots(void);
        extern void     isaac_fs_set_lazy_preader(int (*fn)(const char *, uint8_t *, uint32_t, uint32_t));
        extern void     isaac_fs_set_window_min(uint32_t bytes);
        extern const uint8_t *isaac_fs_peek(const char *path, uint32_t *len);
        extern uint64_t isaac_img_keep_resolve_budget(const char *img_keep_env, const char *low_ram_env);
        extern void     isaac_render_gate_reset(void);
        extern void     isaac_render_gate_set_low_ram(int level);
        extern void     isaac_render_gate_resumed(double now_ms);
        extern void     isaac_render_gate_presenting(double now_ms);
        extern int      isaac_render_gate_decide_input(double now_ms, int have_game, uint32_t game_ticks, int input_edge);

        check(ISAAC_HEAP_SIZE == 0x06000000u && ISAAC_HOST_BASE_VA == 0x07000000u && ISAAC_OVF_MAX >= 64u,
              "r39 memory map: 96 MiB guest arena, compacted 112 MiB host base, 64 overflow slots");
        check(isaac_heap_ovf_seg_bytes() == (16u << 20)
              && isaac_heap_resolve_ovf_seg_bytes(NULL) == (16u << 20)
              && isaac_heap_resolve_ovf_seg_bytes("1") == (16u << 20)
              && isaac_heap_resolve_ovf_seg_bytes("2") == (8u << 20),
              "r39 heap overflow: 16 MiB desktop/LOW_RAM=1, 8 MiB under ISAAC_LOW_RAM=2");
        check(isaac_img_keep_resolve_budget(NULL, NULL) == (64ull << 20)
              && isaac_img_keep_resolve_budget(NULL, "0") == (64ull << 20)
              && isaac_img_keep_resolve_budget(NULL, "1") == (16ull << 20)
              && isaac_img_keep_resolve_budget(NULL, "2") == (8ull << 20)
              && isaac_img_keep_resolve_budget("32", "2") == (32ull << 20)
              && isaac_img_keep_resolve_budget("0", "1") == 0ull,
              "r39 img_keep: 64 MiB desktop, 16 MiB LOW_RAM=1, 8 MiB LOW_RAM=2, explicit env overrides");
        check(isaac_fs_resolve_win_slots(NULL, NULL) == 32u
              && isaac_fs_resolve_win_slots(NULL, "0") == 32u
              && isaac_fs_resolve_win_slots(NULL, "1") == 8u
              && isaac_fs_resolve_win_slots(NULL, "2") == 4u
              && isaac_fs_resolve_win_slots("12", "2") == 12u
              && isaac_fs_resolve_win_slots("0", NULL) == 1u
              && isaac_fs_resolve_win_slots("99", NULL) == 32u,
              "r39 fs_win_slots: 32 desktop, 8 LOW_RAM=1, 4 LOW_RAM=2, explicit env clamped 1..32");

        /* R39 (#40) mobile smooth render-gate:
         * - desktop (low_ram=0) & fast LOW_RAM=1 (update+render=8 ms <= 14 ms) draw odd frames (60 FPS)
         * - struggling LOW_RAM=1 (update+render=16 ms > 14 ms) skips odd frames (30 FPS)
         * - ultra-low-RAM (low_ram=2) always skips odd frames unless input_edge != 0 */
        {
            /* 1) desktop (low_ram=0) with 16 ms work still draws odd frame if < 33.3 ms */
            isaac_render_gate_reset();
            isaac_render_gate_set_low_ram(0);
            isaac_render_gate_decide_input(100.0, 1, 1u, 0);
            isaac_render_gate_presenting(106.0); /* render=6ms */
            isaac_render_gate_resumed(110.0);
            isaac_render_gate_decide_input(120.0, 1, 2u, 0); /* update=10ms -> sum=16ms */
            isaac_render_gate_presenting(126.0);
            int d_desk = isaac_render_gate_decide_input(127.0, 1, 2u, 0);

            /* 2) fast LOW_RAM=1 (update=4 + render=4 = 8 ms <= 14 ms) draws odd frame (60 FPS) */
            isaac_render_gate_reset();
            isaac_render_gate_set_low_ram(1);
            isaac_render_gate_decide_input(100.0, 1, 1u, 0);
            isaac_render_gate_presenting(104.0); /* render=4ms */
            isaac_render_gate_resumed(110.0);
            isaac_render_gate_decide_input(114.0, 1, 2u, 0); /* update=4ms -> sum=8ms */
            isaac_render_gate_presenting(118.0);
            int d_fast1 = isaac_render_gate_decide_input(119.0, 1, 2u, 0);

            /* 3) slow LOW_RAM=1 (update=10 + render=6 = 16 ms > 14 ms) skips odd frame (30 FPS) */
            isaac_render_gate_reset();
            isaac_render_gate_set_low_ram(1);
            isaac_render_gate_decide_input(100.0, 1, 1u, 0);
            isaac_render_gate_presenting(106.0); /* render=6ms */
            isaac_render_gate_resumed(110.0);
            isaac_render_gate_decide_input(120.0, 1, 2u, 0); /* update=10ms -> sum=16ms */
            isaac_render_gate_presenting(126.0);
            int d_slow1 = isaac_render_gate_decide_input(127.0, 1, 2u, 0);

            /* 4) LOW_RAM=2 always skips odd frame even at 4 ms work, unless input_edge=1 */
            isaac_render_gate_reset();
            isaac_render_gate_set_low_ram(2);
            isaac_render_gate_decide_input(100.0, 1, 1u, 0);
            isaac_render_gate_presenting(102.0); /* render=2ms */
            isaac_render_gate_resumed(110.0);
            isaac_render_gate_decide_input(112.0, 1, 2u, 0); /* update=2ms -> sum=4ms */
            isaac_render_gate_presenting(114.0);
            int d_lr2_skip = isaac_render_gate_decide_input(115.0, 1, 2u, 0);
            isaac_render_gate_resumed(130.0);
            isaac_render_gate_decide_input(132.0, 1, 3u, 0);
            isaac_render_gate_presenting(134.0);
            int d_lr2_edge = isaac_render_gate_decide_input(135.0, 1, 3u, 1);
            isaac_render_gate_reset();

            check(d_desk == 0 && d_fast1 == 0 && d_slow1 == 1 && d_lr2_skip == 1 && d_lr2_edge == 0,
                  "r39 render-gate: desktop/fast-LOW_RAM=1 keep 60 FPS; slow-LOW_RAM=1 and LOW_RAM=2 lock 30 FPS (preserving input edges)");
        }

        /* Dynamic FS table growth: force a live doubling past cap0 with intact
         * rehashed lookups, directory listing (g_kid_*), and deletes. */
        uint32_t cap0 = isaac_fs_slot_cap();
        uint32_t nseed = cap0 < 2048u ? 1200u : cap0 + 16u;
        int seeded_all = 1;
        for (unsigned i = 0; i < nseed; ++i) {
            char p[64];
            uint8_t b[4] = { (uint8_t)(i & 0xffu), (uint8_t)(i >> 8), 0x5au, 0xa5u };
            snprintf(p, sizeof p, "r35_grow/d%u/f%04u.bin", i / 1000u, i);
            if (!isaac_fs_seed(p, b, sizeof b)) { seeded_all = 0; break; }
        }
        check(seeded_all && isaac_fs_slot_cap() > cap0 && isaac_fs_slot_cap() >= 2048u,
              "r35 dynamic g_fs: grows cleanly past 1024 slots to >= 2048");
        int lookup_ok = 1;
        for (unsigned i = 0; i < nseed; i += 37u) {
            char p[64];
            snprintf(p, sizeof p, "r35_grow/d%u/f%04u.bin", i / 1000u, i);
            uint32_t len = 0u;
            const uint8_t *d = isaac_fs_peek(p, &len);
            if (!d || len != 4u || d[0] != (uint8_t)(i & 0xffu) || d[1] != (uint8_t)(i >> 8)) {
                lookup_ok = 0; break;
            }
        }
        check(lookup_ok, "r35 dynamic g_fs: rehashed lookups return exact payloads after grow");

        /* Directory listing across grown g_kid_* arrays sees all 1,000 files in d0 */
        {
            uint32_t pbuf = isaac_guest_alloc(256u), fbuf = isaac_guest_alloc(512u);
            memcpy(isaac_g(pbuf), "r35_grow/d0/*", 14u);
            memset(&cpu, 0, sizeof cpu);
            cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000u;
            isaac_w32(cpu.ESP, 0xDEADBEEFu);
            isaac_w32(cpu.ESP + 4u, pbuf);
            isaac_w32(cpu.ESP + 8u, fbuf);
            imp_kernel32__FindFirstFileA(&cpu);
            uint32_t fh = cpu.EAX, found = 0u;
            if (fh != 0xFFFFFFFFu) {
                ++found;
                for (;;) {
                    memset(&cpu, 0, sizeof cpu);
                    cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000u;
                    isaac_w32(cpu.ESP, 0xDEADBEEFu);
                    isaac_w32(cpu.ESP + 4u, fh);
                    isaac_w32(cpu.ESP + 8u, fbuf);
                    imp_kernel32__FindNextFileA(&cpu);
                    if (!cpu.EAX) break;
                    ++found;
                }
                memset(&cpu, 0, sizeof cpu);
                cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000u;
                isaac_w32(cpu.ESP, 0xDEADBEEFu);
                isaac_w32(cpu.ESP + 4u, fh);
                imp_kernel32__FindClose(&cpu);
            }
            check(found == 1000u, "r35 dynamic g_kid_*: FindFirst/Next enumerates all 1000 files after grow");
            /* Clean up seeded test files via DeleteFileA */
            int del_ok = 1;
            for (unsigned i = 0; i < nseed; ++i) {
                char p[64];
                snprintf(p, sizeof p, "r35_grow/d%u/f%04u.bin", i / 1000u, i);
                memcpy(isaac_g(pbuf), p, strlen(p) + 1u);
                memset(&cpu, 0, sizeof cpu);
                cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000u;
                isaac_w32(cpu.ESP, 0xDEADBEEFu);
                isaac_w32(cpu.ESP + 4u, pbuf);
                imp_kernel32__DeleteFileA(&cpu);
                if (cpu.EAX != 1u) { del_ok = 0; break; }
            }
            char lastp[64];
            snprintf(lastp, sizeof lastp, "r35_grow/d%u/f%04u.bin", (nseed - 1u) / 1000u, nseed - 1u);
            check(del_ok && isaac_fs_peek("r35_grow/d0/f0000.bin", NULL) == NULL
                  && isaac_fs_peek(lastp, NULL) == NULL,
                  "r35 dynamic g_fs: DeleteFileA removes entries cleanly after grow");
            isaac_guest_free(pbuf);
            isaac_guest_free(fbuf);
        }

        /* Adaptive FS_WIN_SLOTS LRU cap enforcement: with 2 slots, touching
         * windows 0, 1, 2 evicts window 0 and forces a 4th pread on re-read. */
        {
            uint32_t pbuf = isaac_guest_alloc(128u), mbuf = isaac_guest_alloc(16u), rbuf = isaac_guest_alloc(64u);
            isaac_fs_set_lazy_preader(selftest_preader);
            isaac_fs_set_window_min(1u);
            isaac_fs_set_win_slots(2u);
            check(isaac_fs_win_slots() == 2u, "r35 fs_win_slots: runtime slot cap override active");
            isaac_fs_seed_lazy("data/WinCap.bin", WIN_FILE_SIZE);
            memcpy(isaac_g(pbuf), "data/WinCap.bin", 16u);
            memcpy(isaac_g(mbuf), "rb", 3u);
            memset(&cpu, 0, sizeof cpu);
            cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000u;
            isaac_w32(cpu.ESP, 0xDEADBEEFu);
            isaac_w32(cpu.ESP + 4u, pbuf);
            isaac_w32(cpu.ESP + 8u, mbuf);
            imp_api_ms_win_crt_stdio__fopen(&cpu);
            uint32_t fh = cpu.EAX;
            uint32_t p0 = g_pread_calls;
            static const uint32_t offs[4] = { 16u, (1u << 20) + 16u, (2u << 20) + 16u, 16u };
            int bytes_ok = (fh != 0u);
            for (unsigned k = 0; k < 4u && fh; ++k) {
                memset(&cpu, 0, sizeof cpu);
                cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000u;
                isaac_w32(cpu.ESP, 0xDEADBEEFu);
                isaac_w32(cpu.ESP + 4u, fh);
                isaac_w32(cpu.ESP + 8u, offs[k]);
                isaac_w32(cpu.ESP + 12u, 0u);
                imp_api_ms_win_crt_stdio__fseek(&cpu);
                memset(&cpu, 0, sizeof cpu);
                cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000u;
                isaac_w32(cpu.ESP, 0xDEADBEEFu);
                isaac_w32(cpu.ESP + 4u, rbuf);
                isaac_w32(cpu.ESP + 8u, 1u);
                isaac_w32(cpu.ESP + 12u, 16u);
                isaac_w32(cpu.ESP + 16u, fh);
                imp_api_ms_win_crt_stdio__fread(&cpu);
                if (cpu.EAX != 16u) bytes_ok = 0;
                for (unsigned j = 0; j < 16u && bytes_ok; ++j)
                    if (*(uint8_t *)isaac_g(rbuf + j) != win_byte(offs[k] + j)) bytes_ok = 0;
            }
            if (fh) {
                memset(&cpu, 0, sizeof cpu);
                cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000u;
                isaac_w32(cpu.ESP, 0xDEADBEEFu);
                isaac_w32(cpu.ESP + 4u, fh);
                imp_api_ms_win_crt_stdio__fclose(&cpu);
            }
            check(bytes_ok && (g_pread_calls - p0) == 4u,
                  "r35 fs_win_slots: 2-slot LRU cap evicts window 0 on 3rd window and refetches byte-exact");
            isaac_fs_set_win_slots(0u);
            isaac_fs_set_window_min(0u);
            isaac_fs_set_lazy_preader(NULL);
            isaac_guest_free(pbuf);
            isaac_guest_free(mbuf);
            isaac_guest_free(rbuf);
        }
    }

    /* Release 36 (#37): overflow-VA range/boundary safety & cross-region refusal.
     * Heavy mod stacks allocate inside g_isaac_ovf[] (>= ISAAC_HOST_BASE_VA).
     * Verify isaac_guest_region_end, isaac_is_guest_range, and CRT memory shims
     * handle overflow segments cleanly and refuse arena->overflow cross-region
     * spans and 32-bit wrap-arounds. */
    {
        extern void imp_vcruntime140__memset(CpuState *s);
        extern void imp_vcruntime140__memcpy(CpuState *s);
        check(g_isaac_ovf_n >= 1u && g_isaac_ovf[0][0] >= ISAAC_HOST_BASE_VA && g_isaac_ovf[0][1] >= 0x1000u,
              "r36 overflow-va: at least one overflow segment above ISAAC_HOST_BASE_VA is live");
        if (g_isaac_ovf_n >= 1u && g_isaac_ovf[0][1] >= 0x1000u) {
            const uint32_t ovf_s = g_isaac_ovf[0][0];
            const uint32_t ovf_n = g_isaac_ovf[0][1];
            const uint32_t ovf_e = ovf_s + ovf_n;
            const uint32_t host_va = ISAAC_HOST_BASE_VA + 0x40u;

            check(isaac_guest_region_end(ISAAC_HEAP_VA) == ISAAC_GUEST_LIMIT_VA
                  && isaac_guest_region_end(ovf_s + 0x100u) == ovf_e
                  && isaac_guest_region_end(host_va) == 0u
                  && isaac_guest_region_end(ISAAC_GUEST_LIMIT_VA) == 0u,
                  "r36 overflow-va: isaac_guest_region_end returns exact region end for arena/overflow and 0 for host");

            check(isaac_is_guest_range(ISAAC_HEAP_VA, 256u)
                  && isaac_is_guest_range(ovf_s + 0x100u, 256u)
                  && isaac_is_guest_range(ovf_e - 16u, 16u)
                  && !isaac_is_guest_range(ovf_e - 16u, 17u)
                  && !isaac_is_guest_range(ISAAC_HEAP_VA, (ovf_s + 64u) - ISAAC_HEAP_VA)
                  && !isaac_is_guest_range(host_va, (ovf_s + 64u) - host_va)
                  && !isaac_is_guest_range(0xFFFFFFF0u, 0x20u)
                  && !isaac_is_guest_range(ovf_s, 0xFFFFFF00u),
                  "r36 overflow-va: isaac_is_guest_range rejects cross-region, past-end, host, and wrap spans");

            /* Cross-region memset/memcpy bridging arena->overflow must be refused
             * without touching overflow bytes or host memory in between. */
            uint8_t saved = *(uint8_t *)isaac_g(ovf_s + 32u);
            *(uint8_t *)isaac_g(ovf_s + 32u) = 0xA5u;
            uint32_t cross_len = (ovf_s + 64u) - (ISAAC_GUEST_LIMIT_VA - 32u);
            memset(&cpu, 0, sizeof cpu);
            cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000u;
            isaac_w32(cpu.ESP, 0xDEADBEEFu);
            isaac_w32(cpu.ESP + 4u, ISAAC_GUEST_LIMIT_VA - 32u);
            isaac_w32(cpu.ESP + 8u, 0x5Au);
            isaac_w32(cpu.ESP + 12u, cross_len);
            imp_vcruntime140__memset(&cpu);
            int memset_safe = (*(uint8_t *)isaac_g(ovf_s + 32u) == 0xA5u);

            uint32_t src_buf = isaac_guest_alloc(64u);
            memset(&cpu, 0, sizeof cpu);
            cpu.ESP = ISAAC_STACK_TOP_VA - 0x1000u;
            isaac_w32(cpu.ESP, 0xDEADBEEFu);
            isaac_w32(cpu.ESP + 4u, ISAAC_GUEST_LIMIT_VA - 32u);
            isaac_w32(cpu.ESP + 8u, src_buf);
            isaac_w32(cpu.ESP + 12u, cross_len);
            imp_vcruntime140__memcpy(&cpu);
            int memcpy_safe = (*(uint8_t *)isaac_g(ovf_s + 32u) == 0xA5u);
            *(uint8_t *)isaac_g(ovf_s + 32u) = saved;
            if (src_buf) isaac_guest_free(src_buf);
            check(memset_safe && memcpy_safe,
                  "r36 overflow-va: memset/memcpy refuse cross-region arena->overflow spans safely");
        }
    }

    /* Release 37/38 (#28): native real-EntityPlayer co-op auto-spawn, save unlocks, & direct StartNewGame. */
    {
        extern int isaac_coop_in_run(void);
        extern int isaac_coop_slot_active(int slot);
        extern int isaac_coop_char_unlocked(int player_type);
        extern int isaac_coop_queue_spawn(int player_type, int controller_slot);
        extern int isaac_coop_start_run(int p1_player_type, int difficulty);
        extern void isaac_coop_drain_spawns(CpuState *restrict cpu);

        uint32_t saved_game = isaac_r32(0x00c71678u);
        uint32_t saved_mgr  = isaac_r32(0x00c7169cu);
        uint32_t saved_mmgr = isaac_r32(0x00c72a20u);
        uint32_t saved_imb  = isaac_r32(0x00c57b18u + 8u);
        uint32_t saved_ime  = isaac_r32(0x00c57b18u + 0xcu);
        isaac_w32(0x00c71678u, 0u);
        isaac_w32(0x00c57b18u + 8u, 0u);
        isaac_w32(0x00c57b18u + 0xcu, 0u);
        check(!isaac_coop_in_run() && !isaac_coop_slot_active(0) && !isaac_coop_slot_active(1),
              "r37 coop spawn: reports not-in-run when Game* is null");

        uint32_t fake_mgr  = isaac_guest_alloc(0x4aa00u);
        uint32_t fake_mmgr = isaac_guest_alloc(0x400u);
        uint32_t fake_pcfg = isaac_guest_alloc(10u * 0x148u);
        uint32_t fake_game = isaac_guest_alloc(0x26600u);
        uint32_t fake_vec  = isaac_guest_alloc(32u);
        uint32_t fake_p0   = isaac_guest_alloc(0x1800u);
        uint32_t fake_p1   = isaac_guest_alloc(0x1800u);
        uint32_t fake_im   = isaac_guest_alloc(32u);
        uint32_t fake_pad  = isaac_guest_alloc(0x400u);
        uint32_t fake_name = isaac_guest_alloc(32u);
        if (fake_mgr && fake_mmgr && fake_pcfg && fake_game && fake_vec && fake_p0 && fake_p1 && fake_im && fake_pad && fake_name) {
            memset(isaac_g(fake_mgr), 0, 0x4aa00u);
            memset(isaac_g(fake_mmgr), 0, 0x400u);
            memset(isaac_g(fake_pcfg), 0, 10u * 0x148u);
            for (uint32_t pt = 0; pt < 10u; ++pt) {
                uint32_t at = fake_pcfg + pt * 0x148u;
                isaac_w32(at, pt);
                int32_t ach = (pt == 0u) ? -1 : (pt == 2u ? 2 : (pt == 7u ? 79 : -2));
                isaac_w32(at + 0xe8u, (uint32_t)ach);
            }
            isaac_w32(fake_mgr + 0x2a678u, fake_pcfg);
            isaac_w32(fake_mgr + 0x2a67cu, fake_pcfg + 10u * 0x148u);
            isaac_w32(0x00c7169cu, fake_mgr);
            isaac_w32(0x00c72a20u, fake_mmgr);

            /* Fresh save: Isaac unlocked, Cain(2) & Azazel(7) locked, spawn refused for locked chars. */
            check(isaac_coop_char_unlocked(0) == 1
                  && isaac_coop_char_unlocked(2) == 0
                  && isaac_coop_char_unlocked(7) == 0
                  && isaac_coop_char_unlocked(3) == 0
                  && !isaac_coop_queue_spawn(7, 1)
                  && !isaac_coop_queue_spawn(7, 0)
                  && !isaac_coop_queue_spawn(7, 4)
                  && !isaac_coop_queue_spawn(-1, 1),
                  "r38 coop unlocks: fresh save locks Cain/Azazel and refuses locked spawn");

            /* Unlock Cain (ach 2) & Azazel (ach 79) in PersistentGameData (+0x4c). */
            *(uint8_t *)isaac_g(fake_mgr + 0x4cu + 2u) = 1u;
            *(uint8_t *)isaac_g(fake_mgr + 0x4cu + 79u) = 1u;
            check(isaac_coop_char_unlocked(2) == 1 && isaac_coop_char_unlocked(7) == 1
                  && isaac_coop_queue_spawn(7, 1) == 1,
                  "r38 coop unlocks: unlocking achievements in PGD enables Cain/Azazel and allows spawn");

            /* Direct lobby New Run launch (ONLINE_SCREEN 19 -> Manager::StartNewGame). */
            isaac_w32(fake_mmgr + 0x40u, 19u);
            g_coop_mock_game = fake_game;
            g_coop_mock_ep = fake_p1;
            g_coop_mock_n = 0u;
            g_coop_mock_start_ptype = -1;
            g_coop_mock_start_diff = -1;
            g_coop_mock_start_chal = 0xFFFFFFFFu;
            check(isaac_coop_start_run(2, 1) == 1, "r38 coop start_run: queues direct New Run launch");
            memset(&cpu, 0, sizeof cpu);
            cpu.ESP = ISAAC_STACK_TOP_VA - 0x2000u;
            isaac_coop_drain_spawns(&cpu);
            check(g_coop_mock_n == 2u
                  && g_coop_mock_log[0] == 0x009e9320u
                  && g_coop_mock_log[1] == 0x00958aa0u
                  && g_coop_mock_start_ptype == 2
                  && g_coop_mock_start_chal == 0u
                  && g_coop_mock_start_diff == 1
                  && isaac_r32(fake_mmgr + 0x40u) == 3u,
                  "r38 coop start_run: clears ONLINE_SCREEN and invokes Seeds::copy->Manager::StartNewGame(2, 0, Seeds, 1)");

            memset(isaac_g(fake_game), 0, 0x26600u);
            memset(isaac_g(fake_p0), 0, 0x1800u);
            memset(isaac_g(fake_p1), 0, 0x1800u);
            memset(isaac_g(fake_pad), 0, 0x400u);
            isaac_w32(fake_p0 + 0x33cu, 0x43a00000u); /* 320.0f */
            isaac_w32(fake_p0 + 0x340u, 0x43700000u); /* 240.0f */
            isaac_w32(fake_p0 + 0x1618u, 0u);         /* P0 controller 0 */
            isaac_w32(fake_vec, fake_p0);
            isaac_w32(fake_game + 0x1baa8u, fake_vec);
            isaac_w32(fake_game + 0x1baacu, fake_vec + 4u);
            isaac_w32(fake_game + 0x264f8u, 5u);      /* frame >= 2 */
            isaac_w32(0x00c71678u, fake_game);

            check(isaac_coop_in_run() && isaac_coop_slot_active(0) && !isaac_coop_slot_active(1),
                  "r37 coop spawn: detects live run and P0 active / P1 inactive");

            /* Before InputManager registers "XInput Controller 2", drain must defer. */
            g_coop_mock_n = 0u;
            g_coop_mock_spawn_type = -1;
            g_coop_mock_set_slot = -1;
            isaac_coop_drain_spawns(&cpu);
            check(g_coop_mock_n == 0u,
                  "r37 coop spawn: defers spawn until InputManager hot-plugs matching XInput controller");

            /* Register "XInput Controller 2" with InputDevice::controllerIndex = 2. */
            memcpy(isaac_g(fake_name), "XInput Controller 2", 20u);
            isaac_w32(fake_pad + 0x000u, 0x00b82c80u); /* InputDeviceGamepad vtable */
            isaac_w32(fake_pad + 0x00cu, 2u);          /* InputDevice::controllerIndex */
            isaac_w32(fake_pad + 0x378u, fake_name);   /* InputDeviceGamepad::GetName */
            isaac_w32(fake_im + 0u, fake_pad);
            isaac_w32(fake_im + 4u, 0u);
            isaac_w32(0x00c57b18u + 8u, fake_im);
            isaac_w32(0x00c57b18u + 0xcu, fake_im + 8u);

            isaac_coop_drain_spawns(&cpu);
            check(g_coop_mock_n == 4u
                  && g_coop_mock_log[0] == 0x009b9cd0u
                  && g_coop_mock_log[1] == 0x007a6450u
                  && g_coop_mock_log[2] == 0x009a8620u
                  && g_coop_mock_log[3] == 0x007bc740u
                  && g_coop_mock_spawn_type == 7
                  && g_coop_mock_set_slot == 2
                  && isaac_r32(fake_p1 + 0x33cu) == 0x43a00000u
                  && isaac_r32(fake_p1 + 0x340u) == 0x43700000u
                  && isaac_coop_slot_active(1),
                  "r37 coop spawn: drain invokes SpawnCoopPlayer->SetControllerIndex->AssignPlayerHUDs->PostSpawn and copies P0 pos");

            /* Re-queuing an already-active slot must be a clean no-op (reconnect safety). */
            g_coop_mock_n = 0u;
            isaac_coop_queue_spawn(2, 1);
            isaac_coop_drain_spawns(&cpu);
            check(g_coop_mock_n == 0u,
                  "r37 coop spawn: skips duplicate spawn when slot already owns a live EntityPlayer");
            /* Issue #43: drain clears Nicalis's ONLINE_MODS_NEEDS_RESTART (4)
             * gate at Manager+0x4a91c even when no coop spawn is queued. */
            isaac_w32(fake_mgr + 0x4a91cu, 4u);
            isaac_coop_drain_spawns(&cpu);
            check(isaac_r32(fake_mgr + 0x4a91cu) == 0u,
                  "r40 #43: coop drain clears Manager+0x4a91c online-mod gate (4 -> 0)");
            g_coop_mock_ep = 0u;
            g_coop_mock_game = 0u;
        }
        isaac_w32(0x00c57b18u + 8u, saved_imb);
        isaac_w32(0x00c57b18u + 0xcu, saved_ime);
        isaac_w32(0x00c72a20u, saved_mmgr);
        isaac_w32(0x00c7169cu, saved_mgr);
        isaac_w32(0x00c71678u, saved_game);
        if (fake_name) isaac_guest_free(fake_name);
        if (fake_pad) isaac_guest_free(fake_pad);
        if (fake_im) isaac_guest_free(fake_im);
        if (fake_p1) isaac_guest_free(fake_p1);
        if (fake_p0) isaac_guest_free(fake_p0);
        if (fake_vec) isaac_guest_free(fake_vec);
        if (fake_game) isaac_guest_free(fake_game);
        if (fake_pcfg) isaac_guest_free(fake_pcfg);
        if (fake_mmgr) isaac_guest_free(fake_mmgr);
        if (fake_mgr) isaac_guest_free(fake_mgr);
    }
    /* Issue #45: _setjmp3 + longjmp must restore exact post-ret ESP (no -4 shift) */
    {
        extern void imp_vcruntime140___setjmp3(CpuState *restrict cpu);
        extern void imp_vcruntime140__longjmp(CpuState *restrict cpu);
        uint32_t env = isaac_guest_alloc(0x80u);
        uint32_t sp_call = ISAAC_STACK_TOP_VA - 0x4000u;
        uint32_t sp_post_ret = sp_call + 4u;
        if (env) {
            memset(isaac_g(env), 0, 0x80u);
            isaac_w32(sp_call, 0x00a64bbbu);          /* return address after call _setjmp3 */
            isaac_w32(sp_call + 4u, env);             /* arg 0: env */
            isaac_w32(sp_call + 8u, 3u);              /* arg 1: has_frame_info */
            CpuState c;
            memset(&c, 0, sizeof c);
            c.ESP = sp_call;
            c.EBP = sp_call + 0x40u;
            c.EBX = 0x11112222u;
            c.ESI = 0x33334444u;
            c.EDI = 0x55556666u;
            imp_vcruntime140___setjmp3(&c);
            check(c.EAX == 0u && isaac_r32(env + 0x10u) == sp_post_ret && isaac_r32(env + 0x14u) == 0x00a64bbbu,
                  "r40 #45: _setjmp3 saves post-ret ESP and continuation EIP");
            /* Sentinel at [sp_post_ret - 4] must not be clobbered by longjmp. */
            isaac_w32(sp_post_ret - 4u, 0xCAFEBABEu);
            uint32_t sp_lj = sp_call - 0x100u;
            isaac_w32(sp_lj, 0x00a64d1au);
            isaac_w32(sp_lj + 4u, env);
            isaac_w32(sp_lj + 8u, 1u);
            c.ESP = sp_lj;
            c.EBX = c.ESI = c.EDI = 0u;
            imp_vcruntime140__longjmp(&c);
            check(c.ESP == sp_post_ret
                  && c.EIP == 0x00a64bbbu
                  && c.EAX == 1u
                  && c.EBX == 0x11112222u
                  && c.ESI == 0x33334444u
                  && c.EDI == 0x55556666u
                  && isaac_r32(sp_post_ret - 4u) == 0xCAFEBABEu,
                  "r40 #45: longjmp restores exact post-ret ESP without -4 shift or stack clobber");
            isaac_guest_free(env);
        }
    }

    isaac_module_report();

    isaac_heap_report();
    isaac_stub_report();
    printf("--- %s (%d failure%s) ---\n", g_fail ? "FAILED" : "PASSED",
           g_fail, g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}
