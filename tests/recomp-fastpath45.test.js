// Release 45. Exercise the real optimized Wasm helpers. When a private lift
// is available, patch an isolated copy and run the actual mode-2 comparisons.
import assert from 'node:assert/strict';
import { spawnSync } from 'node:child_process';
import { mkdirSync, mkdtempSync, rmSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';
import { test } from 'node:test';
import { fileURLToPath } from 'node:url';

const root = fileURLToPath(new URL('../', import.meta.url));
const scratch = join(root, '.scratch/perf-r45/pkt-p3-w2');
const build = String.raw`
from pathlib import Path
import contextlib, io, re, shutil, subprocess, sys
root, tmp = map(Path, sys.argv[1:])
lift = root/'scripts/recomp/lift'
host = root/'scripts/recomp/host'
sys.path.insert(0, str(lift))
import lift_patches as lp
from build_boot import ensure_emsdk_env, find_emcc
ensure_emsdk_env()
cc = find_emcc()
if not cc: sys.exit('Emscripten required')
(tmp/'shim_decls.h').write_text('/* Heap imports defined before use in probe.c */')
flags = ['-O3','-msimd128','-Wall','-Wextra','-Werror','-std=gnu11',
         '-I',str(host/'include'),'-I',str(host/'src'),'-I',str(lift),'-I',str(tmp)]
targets = (0x943190, 0xa648b0, 0xa14c00)
markers = {0x683060,0x683114,0x683175,0xa14de7,0x9431d8,0x9432e9,0xa648ee,
           0xa6490e,0xa64951,0xa64960,0xa64900,0xa64934}
assert 0x408b90 not in lp.WRAP_PATCHES and 0x408b90 not in lp.PROBE_PATCHES
assert not any(0x408b90 <= int(m,16) <= 0x408c05 for m,_,_ in lp.BLOCK_PATCHES if m.startswith('0x00408'))
assert len({m for m,_,_ in lp.BLOCK_PATCHES}) == len(lp.BLOCK_PATCHES)
assert not set(targets).intersection(lp.PROBE_PATCHES)
lp.BLOCK_PATCHES = [p for p in lp.BLOCK_PATCHES if p[0] in {f'0x{x:08x}' for x in markers}]
assert len(lp.BLOCK_PATCHES) == len(markers)
lp.WRAP_PATCHES = {va:lp.WRAP_PATCHES[va] for va in targets}
lp.PROBE_PATCHES = {}
# Exercise migration on a previously patched TU, even in a clean checkout.
retired = tmp/'retired'
retired.mkdir()
old = retired/'lifted_000.c'
old.write_text('''void sub_00408b90__lifted(CpuState *restrict s);
void sub_00408b90__lifted(CpuState *restrict s) {
  AF = 0u; /* LIFT-PATCH 0x00408bdb */
  /* LIFT-PATCH 0x00408be4: borrow */
  AF = 1;
  /* LIFT-PATCH 0x00408c05: flags */
  s->CF = CF; s->AF = AF;
  return;
}
void sub_00408b90(CpuState *restrict s) {
  sub_00408b90__lifted(s);
}
''')
with contextlib.redirect_stdout(io.StringIO()):
    assert lp.apply_wrap_patches(retired,check_only=True) == [old]
    assert lp.apply_wrap_patches(retired) == [old]
    assert old.read_text().strip() == 'void sub_00408b90(CpuState *restrict s) {\n  return;\n}'
    assert not lp.apply_wrap_patches(retired,check_only=True)
gu = root/'output/recomp/lift/gu'
if not (gu/'recomp_state.h').exists():
    gu = next((d for d in sorted(gu.parent.glob('gu-*')) if (d/'recomp_state.h').exists()),gu)
have = (gu/'recomp_state.h').exists()
if have:
    shutil.copyfile(gu/'recomp_state.h',tmp/'recomp_state.h')
    pending = set((*targets,0x683060,0xa15040))
    bodies = {}
    for tu in sorted(gu.glob('lifted_*.c')):
        raw = tu.read_bytes()
        if not any(f'void sub_{va:08x}'.encode() in raw for va in pending): continue
        data = raw.decode('utf8').replace('\r\n','\n')
        for va in sorted(pending):
            name = f'sub_{va:08x}'
            if 'void '+name not in data: continue
            span = lp.find_function(data,name+'__lifted') or lp.find_function(data,name)
            if span:
                bodies[va] = data[span[0]:span[1]].replace(name+'__lifted(',name+'(',1)
                pending.remove(va)
        if not pending: break
    assert not pending, pending
    tu = tmp/'lifted_000.c'
    source = '\n'.join(bodies.values())
    for marker,old,new in lp.BLOCK_PATCHES:
        # Reapply today's rules even on a build tree with the patches installed.
        source = source.replace(new,old).replace(lp.slim_call_text(new.encode())[0].decode(),old)
    tu.write_text(source,encoding='utf8')
    with contextlib.redirect_stdout(io.StringIO()):
        assert lp.apply_wrap_patches(tmp,check_only=True) == [tu]
        assert lp.apply_wrap_patches(tmp) == [tu]
        assert lp.apply_block_patches(tmp,check_only=True) == [tu]*len(markers)
        assert lp.apply_block_patches(tmp) == [tu]*len(markers)
        assert not lp.apply_block_patches(tmp,check_only=True)
        assert not lp.apply_wrap_patches(tmp,check_only=True)
    raw = tu.read_bytes()
    assert not lp.slim_violations(raw)
    slim = lp.ret_eip_text(lp.slim_call_text(raw)[0])[0]
    assert not lp.ret_eip_missing(slim)
    for va in targets:
        assert slim.count(f'void sub_{va:08x}(CpuState *restrict s) {{'.encode()) == 1
    # Trap any path out of the unchanged setter, including the allocator.
    calls = set(re.findall(r'\b((?:sub_|imp_)[A-Za-z0-9_]+)\(s\)', bodies[0xa14c00]))
    stubs = ''.join(f'void {name}(CpuState *s) {{ (void)s; CHECK(0); }}\n'
                    for name in sorted(calls-{'sub_00a15040','sub_00a112c0','sub_00a0f4e0'}))
    signature = b'void sub_00a14c00(CpuState *restrict s) {'
    tu.write_bytes(stubs.encode()+slim.replace(signature,signature+b'\n  ++setters;'))
    flags += ['-DHAVE_LIFT=1']
else:
    for va, body in lp.WRAP_PATCHES.items():
        assert f'sub_{va:08x}__lifted(s)' in body and 'g_reentry_eip' in body
        assert not lp.slim_violations(body.encode())
command = [cc,*flags,str(tmp/'probe.c'),'-sENVIRONMENT=node','-sGLOBAL_BASE=117440512',
           '-sINITIAL_MEMORY=134217728','-sSTACK_SIZE=1048576','-sEXIT_RUNTIME=1',
           '-o',str(tmp/'probe.cjs')]
if cc.endswith('.py'): command.insert(0,sys.executable)
subprocess.run(command,check=True)
print('compiled with lift' if have else 'compiled standalone')
`;

const fixture = String.raw`
#include "isaac_host.h"
#include "recomp_rt.h"
#include <stdio.h>
#include <stdarg.h>
#include <setjmp.h>
#include "host_fastpath.c"
#include "host_shims_heap.c"

#define CHECK(x) do { if (!(x)) { fprintf(stderr,"failure at line %d: %s\n",__LINE__,#x); exit(1); } } while (0)
#define W(a,v) MEMW32((a),(v))
#define R(a) MEMR32(a)
#define F(f) recomp_f322bits(f)
enum { BASE=0x180000, SP=0x700000, SEH=0x710000, RET=0x401010 };
static unsigned locks;
void isaac_threads_note_cs(uint32_t cs) { CHECK(!MEMR8(cs+24)); ++locks; }
uint32_t g_isaac_snd_scan_all;
void isaac_snd_lazy_freed(uint32_t a, uint32_t n) { (void)a; (void)n; }
void isaac_snd_lazy_release(void) {}
void isaac_log(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); vfprintf(stderr,fmt,ap); va_end(ap);
    fputc('\n',stderr);
}
static uint32_t state = 913;
static uint32_t draw(void) { state = state * 1664525u + 1013904223u; return state; }
static CpuState seed(void) {
    CpuState s;
    memset(&s,0x35,sizeof s);
    s.ESP = SP; s.FS_OFFSET = SEH;
    s.PF = s.CF = s.ZF = s.SF = s.OF = s.AF = 1;
    W(SP,RET); W(SEH,0x12345678);
    return s;
}
#ifdef HAVE_LIFT
uint32_t g_reentry_eip, recomp_jmp_pending, recomp_jmp_target;
static unsigned probe_mode, setters, released, callbacks, oom;
static jmp_buf changed;
static int stop_at_alloc;
void sub_00a0f4e0(CpuState *s) {
    CHECK(stop_at_alloc && R(s->ESP)==0xa14e34 && s->ECX==12);
    longjmp(changed,1);
}
void recomp_run_pending(CpuState *s) { (void)s; CHECK(0); }
void sub_00a112c0(CpuState *s) { (void)s; CHECK(0); }
void sub_00a23200(CpuState *s) {
    CHECK(R(s->ESP+4)==0x7fcb9dd6); ++oom; leaf_return(s,8);
}
void sub_00aef12b(CpuState *s) {
    CHECK(s->ECX==R(0xbf93b4)); leaf_return(s,4);
}
void recomp_jump_indirect(CpuState *s, uint32_t target) { (void)s; (void)target; CHECK(0); }
void recomp_unreachable(CpuState *s, uint32_t target) { (void)s; (void)target; CHECK(0); }
void sub_00a14c00(CpuState *);
void sub_00a15040(CpuState *);
void recomp_call_indirect(CpuState *s, uint32_t target) {
    if (target == 0x40c630) {
        ++released; CHECK(s->ECX==BASE+0x3000 && s->EDX==SP-24);
        CHECK(R(SEH)==SP-16 && R(s->ESP)==0x68318a && R(SP-8)==1);
        s->EAX=0x101;
    } else {
        ++callbacks; CHECK(target==0xa12240 && R(s->ESP+4)==SP+8);
    }
    leaf_return(s,4);
}
/* Count calls made by the installed wrapper only. The verifier uses the
 * allocator internally and must not look like a direct mode-1 call. */
static unsigned direct_calls, verification_calls;
int direct_kage(CpuState *s) {
    ++direct_calls;
    return isaac_fast_kage_alloc(s);
}
int verify_kage(CpuState *s, int mode, void (*lifted)(CpuState *)) {
    CHECK(mode==2 && lifted);
    ++verification_calls;
    return isaac_fast_a648b0(s, mode, lifted);
}
#define isaac_fast_kage_alloc direct_kage
#define isaac_fast_a648b0 verify_kage
#define isaac_fastpath_mode() probe_mode
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-but-set-variable"
#pragma clang diagnostic ignored "-Wunused-variable"
#pragma clang diagnostic ignored "-Wtautological-compare"
#include "lifted_000.c"
#pragma clang diagnostic pop
#undef isaac_fastpath_mode
#undef isaac_fast_a648b0
#undef isaac_fast_kage_alloc
static unsigned verified(uint32_t va) {
    for (unsigned i=0;i<g_fp_n;++i) if (g_fp_va[i]==va) return g_fp_verified[i];
    return 0;
}
#endif

static void ranges(void) {
    const uint32_t top=ISAAC_GUEST_LIMIT_VA, ov=top+0x100;
    g_isaac_ovf_n=2;
    g_isaac_ovf[0][0]=ov; g_isaac_ovf[0][1]=1024;
    g_isaac_ovf[1][0]=0xfffff000u; g_isaac_ovf[1][1]=0xfffu;
    CHECK(fast_guest_ok(top-16,16) && fast_guest_ok(ov,1024));
    CHECK(fast_guest_ok(BASE,0) && !fast_guest_ok(0,0) && !fast_guest_ok(top,0));
    CHECK(!fast_guest_ok(0,1) && !fast_guest_ok(ov+1020,8));
    CHECK(!fast_guest_ok(top-16,0x120) && !fast_guest_ok(0xfffffff0,48));
    uint8_t zeros[0x120]={0};
    CHECK(!isaac_fast_verify_equal(zeros,top-16,sizeof zeros));
    CHECK(isaac_fast_adler32(123,top-16,sizeof zeros)==123);
    W(BASE+4,sizeof zeros); MEMW8(BASE+11,8); W(top-16,0x01010101);
    isaac_fast_unfilter(BASE,top-16,0,1);
    isaac_fast_premultiply(top-16,sizeof zeros/4,BASE+8192);
    CHECK(R(top-16)==0x01010101);
    CHECK(!isaac_fast_quad_copy_ok(top-32,BASE));
    CHECK(!isaac_fast_copy36_ok(top-32,BASE) && !isaac_fast_copy44_ok(BASE,top-32));
    CHECK(!isaac_fast_inverse_mdct_ok(BASE,256,top-128,0));
    W(BASE+0x43c,BASE+2048); W(BASE+0x444,BASE+3072);
    W(BASE+0x44c,BASE+4096); W(BASE+0x45c,BASE+5120);
    CHECK(isaac_fast_inverse_mdct_ok(BASE+8192,256,BASE,0));
    CHECK(!isaac_fast_inverse_mdct_ok(top-128,256,BASE,0));
    W(BASE+0x444,top-128);
    CHECK(!isaac_fast_inverse_mdct_ok(BASE+8192,256,BASE,0));
    W(BASE+0x444,BASE+3072); W(BASE+0x60,top-128); W(BASE+0x6c,512);
    CHECK(!isaac_fast_inverse_mdct_ok(BASE+8192,256,BASE,0));
    W(BASE+0x60,0xfffffff0); W(BASE+0x6c,4096+512);
    CHECK(!isaac_fast_inverse_mdct_ok(BASE+8192,256,BASE,0));
    uint32_t lo=0,len=0;
    CHECK(isaac_fast_imdct_r_loop_ok(32,BASE+4096,256,-64,BASE+8192,4,&lo,&len));
    CHECK(!isaac_fast_imdct_r_loop_ok(32,BASE+4096,256,-64,top-64,4,&lo,&len));
}

enum { SH=BASE, COL=BASE+0x100, SLOTS=BASE+0x200, TEX=BASE+0x2400, FRAME=SP-64 };
static const char *names[]={"Colorize","ColorOffset","TextureSize","PixelationAmount","ClipPlane"};
static const uint32_t literals[]={0xb650a0,0xb65040,0xb656f0,0xb656fc,0xb655d8};
static const uint32_t widths[]={16,12,8,4,12};
static const uint32_t inputs[]={COL+16,COL+32,FRAME+16,FRAME+24,FRAME+28};
static uint32_t row(int i) { return SLOTS+24*(5-i); }
static uint32_t value(int i) { return BASE+0x900+i*64; }
static CpuState uniforms_init(void) {
    CpuState s=seed();
    memset(isaac_g(BASE),0,0x4000);
    memset(isaac_g(SP-512),0x56,512);
    W(0xc379b8,SH); W(0xbf93b4,0x89abcdef);
    W(SH+0x34,SLOTS); W(SH+0x38,SLOTS+144);
    for (int i=0;i<5;i++) {
        uint32_t p=row(i), n=BASE+0x500+i*32, v=BASE+0x700+i*16;
        strcpy(isaac_g(literals[i]),names[i]); strcpy(isaac_g(n),names[i]);
        W(p,n); W(p+4,1); W(p+8,28); W(p+12,v); W(p+16,v+8);
        W(v,value(i)+32); W(v+4,value(i));
        W(value(i)-4,widths[i]+4); W(value(i)+28,widths[i]+4);
        for(unsigned j=0;j<widths[i];j+=4) W(inputs[i]+j,draw());
    }
    W(COL+16,0x7fa12345); W(COL+40,0x80000000);
    W(FRAME+16,F((float)0x80000020u)); W(FRAME+20,F(480.0f)); W(FRAME+24,0);
    W(TEX+16,0x80000020); W(TEX+20,480); MEMW64(0xbacb00,0); MEMW64(0xbacb08,recomp_f642bits(4294967296.0));
    W(0xc79a4c,R(FRAME+24)); W(0xc79c50,R(FRAME+28)); W(0xc79c54,R(FRAME+32)); W(0xc7165c,R(FRAME+36));
    for(int i=0;i<5;i++) memcpy(isaac_g(value(i)),isaac_g(inputs[i]),widths[i]);
    memcpy(isaac_g(SLOTS),isaac_g(row(4)),24);
    W(SLOTS+4,0); W(SLOTS+16,R(SLOTS+12)+4);
    return s;
}
static void attempt(CpuState s, uint32_t flag, int ok) {
    CpuState before=s;
    uint8_t graph[0x4000], frame[544];
    memcpy(graph,isaac_g(BASE),sizeof graph); memcpy(frame,isaac_g(SP-512),sizeof frame);
    CHECK(isaac_fast_683060_uniforms(&s,FRAME,SH,COL,flag)==ok);
    CHECK(!memcmp(graph,isaac_g(BASE),sizeof graph) && R(SEH)==0x12345678);
    if (!ok) {
        CHECK(!memcmp(&before,&s,sizeof s) && !memcmp(frame,isaac_g(SP-512),sizeof frame));
    } else {
        CHECK(s.EAX==R(FRAME+36) && s.EDX==FRAME+40 && s.EIP==0x683175);
        CHECK(s.ESP==FRAME && s.EBP==SP-4 && s.ESI==SH && s.EDI==COL);
        CHECK(s.ECX==(R(0xbf93b4) ^ (FRAME-32)) && R(FRAME-4)==s.ECX);
        CHECK(R(FRAME-20)==s.EIP && R(FRAME-16)==literals[4] && R(FRAME-12)==10 && R(FRAME-8)==FRAME+28);
        CHECK(s.ZF && s.PF && !s.CF && !s.OF && !s.SF && !s.AF);
    }
}
static void uniforms(void) {
    CpuState s=uniforms_init();
    attempt(s,0,1); attempt(s,1,1); attempt(s,0x1ff,1);
    for (int i=0;i<5;i++) {
        uint32_t a=value(i)+widths[i]-1;
        MEMW8(a,MEMR8(a)^1); attempt(s,1,0); attempt(s,0x100,i<2); MEMW8(a,MEMR8(a)^1);
    }
    W(value(0),0x7fa12346); attempt(s,1,0); W(value(0),0x7fa12345);
    W(value(3),0x80000000); attempt(s,0,0); W(value(3),0);
    W(SLOTS+4,1); attempt(s,1,0);
    W(SLOTS+16,R(SLOTS+12)+8); W(row(4)+16,0); attempt(s,1,1);
    s=uniforms_init(); MEMW8(R(row(3))+8,0); attempt(s,1,0);
    s=uniforms_init(); MEMW8(literals[1]+6,0); attempt(s,1,0);
    s=uniforms_init(); W(SLOTS,0); attempt(s,0,0);
    s=uniforms_init(); W(SH+0x38,SLOTS+143); attempt(s,1,0);
    s=uniforms_init(); W(row(0)+16,R(row(0)+12)); attempt(s,1,0);
    s=uniforms_init(); W(R(row(2)+12)+4,ISAAC_GUEST_LIMIT_VA-4); attempt(s,0,0);
    s=uniforms_init(); W(R(row(2)+12)+4,FRAME-8); attempt(s,0,0);
    s=uniforms_init(); W(R(row(4)+12)+4,SEH); attempt(s,0,0);
    s=uniforms_init(); W(row(2),0xfffffff8); attempt(s,1,0);
    s=uniforms_init(); W(SH+0x34,FRAME-24); W(SH+0x38,FRAME); attempt(s,1,0);
    s=uniforms_init(); s.FS_OFFSET=FRAME-16; attempt(s,1,0);
    // Warm the remaining single setter on a copied name. Shortening either
    // key or activating an earlier duplicate must invalidate that hint.
    s=uniforms_init(); s.ECX=SH; W(SP+4,literals[4]); W(SP+8,10); W(SP+12,value(4));
    CpuState q=s; CHECK(isaac_fast_shader_uniform(&q));
    q=s; CHECK(isaac_fast_shader_uniform(&q));
    MEMW8(R(row(4))+8,0); q=s; CHECK(!isaac_fast_shader_uniform(&q));
    MEMW8(R(row(4))+8,'e'); W(SLOTS+4,1); q=s; CHECK(!isaac_fast_shader_uniform(&q));
}

static int layout_cached(unsigned count) {
    for(unsigned i=0;i<32;i++) {
        const UniformBatchLayout *e=&g_uniform_batch[i];
        if(e->shader==SH && e->count==count && e->begin==R(SH+52) && e->end==R(SH+56)) return 1;
    }
    return 0;
}
static void cache_cases(void) {
    CpuState s=uniforms_init();
    // Start with just the five distinct active rows in reverse PE call order.
    // Both the hit and every rejection must consult live memory.
    W(SH+52,row(4));
    W(value(2),R(value(2))^1); attempt(s,1,0); CHECK(!layout_cached(5));
    W(value(2),R(FRAME+16));
    attempt(s,1,1); CHECK(layout_cached(5)); attempt(s,0x101,1);
    for(int i=0;i<5;i++) {
        uint32_t name=R(row(i)), n=strlen(names[i]);
        for(unsigned j=0;j<=n;j++) {
            uint8_t b=MEMR8(name+j);
            MEMW8(name+j,b?0:'!'); attempt(s,1,0); MEMW8(name+j,b);
            MEMW8(literals[i]+j,b^1); attempt(s,1,0); MEMW8(literals[i]+j,b);
        }
        W(row(i)+4,0x101); attempt(s,1,0); W(row(i)+4,1);
        W(row(i),R(row((i+1)%5))); attempt(s,1,0); W(row(i),name);
        W(row(i),0xfffffff8); attempt(s,1,0); W(row(i),name);
        uint32_t versions=R(row(i)+12);
        W(versions+4,SEH); attempt(s,1,0);
        W(versions+4,FRAME-20); attempt(s,1,0);
        W(versions+4,ISAAC_GUEST_LIMIT_VA-3); attempt(s,1,0);
        W(versions+4,value(i)); W(value(i)+32,R(value(i))^1);
        W(row(i)+16,versions+4); attempt(s,1,0);
        W(row(i)+16,versions+8); attempt(s,1,1);
    }
    // Reuse the same allocation with a permutation of the slots.
    uint8_t tmp[24];
    memcpy(tmp,isaac_g(row(2)),24);
    memcpy(isaac_g(row(2)),isaac_g(row(4)),24);
    memcpy(isaac_g(row(4)),tmp,24);
    attempt(s,1,1); attempt(s,1,1);
    W(value(2),R(value(2))^1); attempt(s,1,0); W(value(2),R(FRAME+16));
    // Same shader, shorter vector. A later change to either bound may
    // introduce an earlier shadow without changing any of the cached rows.
    W(SH+56,row(2)+24); attempt(s,0,1); CHECK(layout_cached(3));
    attempt(s,0x100,1); attempt(s,1,0);
    W(value(3),0x80000000); attempt(s,0,0); W(value(3),0);
    W(SH+52,SLOTS); W(SLOTS+4,1); attempt(s,0,0);
    W(SLOTS+4,0); attempt(s,0,1); CHECK(!layout_cached(3));
    W(SH+56,SLOTS+144); attempt(s,1,1); CHECK(!layout_cached(5));
    W(SLOTS+4,1); attempt(s,1,0);
    W(SLOTS+16,R(SLOTS+12)+8); W(row(2)+16,0); attempt(s,1,1);
}

static void ring_cases(void) {
    enum { OUT=BASE+64, DATA=BASE+256 };
    W(0xbaa454,F(1.0f)); W(0xbaad50,F(-1.0f));
    for (unsigned t=0;t<520;++t) {
        CpuState s=seed();
        unsigned count=1+(draw()>>27), cap=32+(draw()>>27), start=(uint32_t)(((uint64_t)draw()*cap)>>32);
        float scale=(float)((int)(draw()>>22)-256)/512.0f;
        if (t<6) {
            static const uint32_t special[]={0,0x80000000,0x7fc04567,0x7f800000,0xff800000,0x3f800000};
            scale=recomp_bits2f32(special[t]);
        }
        W(SP+4,OUT); W(SP+8,BASE); W(BASE,DATA); W(BASE+4,cap); W(BASE+8,count); W(BASE+12,start);
        memcpy(s.ZMM3,&scale,4);
        float v[2]={-0.25f,0.125f}, sum=0;
        W(0xc7b640,F(v[0])); W(0xc7b644,F(v[1]));
        for(unsigned i=0;i<cap*2;i++) W(DATA+i*4,F((float)(int32_t)draw()*0x1p-26f));
        float z=(float)count*scale;
        int32_t pivot=fabsf(z)<2147483648.0f?(int32_t)truncf(z):INT32_MIN;
        for(unsigned i=0;i<count;++i) {
            float edge=(int32_t)i>pivot?(float)count+1.0f:-1.0f;
            float w=((float)i-edge)/((float)pivot-edge);
            sum+=w;
            for(unsigned j=0;j<2;j++)
                v[j]+=w*recomp_bits2f32(R(DATA+8*((start+i)%cap)+4*j));
        }
#ifdef HAVE_LIFT
        if(probe_mode==2) sub_00943190(&s);
        else
#endif
        CHECK(isaac_fast_943190(&s,NULL));
        CHECK(s.ESP==SP+12 && s.EIP==RET && s.EAX==OUT && s.ECX==BASE);
        CHECK(s.EDX==(start+count-1)%cap && s.ZF && s.PF && !s.OF && !s.AF);
        CHECK(R(SP+4)==F(sum) && R(OUT)==F(v[0]*(1.0f/sum)) && R(OUT+4)==F(v[1]*(1.0f/sum)));
    }
    CpuState s=seed(); W(BASE+8,0); W(0xc7b640,0); W(0xc7b644,F(1.0f)); W(SP+4,OUT);
    CHECK(isaac_fast_943190(&s,NULL) && R(OUT)==0xffc00000 && R(OUT+4)==0x7f800000);
    s=seed(); W(SP+4,OUT); W(BASE+8,-1);
#ifdef HAVE_LIFT
    if(probe_mode==2) sub_00943190(&s);
    else
#endif
    CHECK(isaac_fast_943190(&s,NULL));
    CHECK(s.SF && !s.ZF && s.PF && R(SP+4)==0 && R(OUT)==0xffc00000 && R(OUT+4)==0x7f800000);
    s=seed(); W(SP+4,OUT); W(BASE+8,4); W(BASE+4,0);
    CpuState prior=s; CHECK(!isaac_fast_943190(&s,NULL) && !memcmp(&s,&prior,sizeof s) && R(SP+4)==OUT);
    W(BASE+4,32); W(BASE+12,0); W(SP+4,DATA); CHECK(!isaac_fast_943190(&s,NULL));
    W(SP+4,OUT); W(BASE+12,-1); CHECK(!isaac_fast_943190(&s,NULL));
    W(BASE+12,0); W(DATA,0x7fa13579);
    CHECK(!isaac_fast_943190(&s,NULL) && !memcmp(&s,&prior,sizeof s) && R(SP+4)==OUT);
}
static int tracked(CpuState *s) {
#ifdef HAVE_LIFT
    if(probe_mode==2) { sub_00a648b0(s); return 1; }
#endif
    return isaac_fast_a648b0(s,1,NULL);
}
static void kage_cases(void) {
    for(unsigned t=0;t<256;++t) {
        CpuState s=seed();
        uint32_t owner=t&1?BASE:0, ctr=owner?owner+48:0xc7f618;
        uint32_t n=draw()>>20;
        uint64_t initial=((uint64_t)draw()<<32)|(0xfffffff0u+(t&15u));
        W(0xc7de78,owner); MEMW64(ctr,initial);
        W(SP+4,n); W(SP+8,0); s.ECX=0x100;
        CHECK(tracked(&s));
        uint32_t block=s.EAX;
        CHECK(block && R(block-4)==n+4 && MEMR64(ctr)==initial+n+4);
        CHECK(s.ESP==SP+4 && s.EIP==RET && s.ECX==0x100 && s.AF==((block&15u)<4u));
        s=seed(); s.ECX=0xff01; s.EDX=block;
        CHECK(tracked(&s));
        CHECK(s.EAX==0 && s.ECX==block-4 && s.EDX==block && s.ZF && s.PF && MEMR64(ctr)==initial);
        W(0xc7de78,BASE); MEMW64(BASE+48,initial);
        uint64_t extra=((uint64_t)draw()<<32)+draw(); MEMW64(0xc7f618,extra);
        s=seed(); s.ECX=0x102;
        CHECK(tracked(&s) && !s.EAX && MEMR64(BASE+48)==initial+extra);
        CHECK(MEMR64(0xc7f618)==extra);
    }
    CHECK(g_stat.allocs==256 && g_stat.frees==256 && !g_stat.live);
    CpuState s=seed(); s.EDX=0; s.ECX=1;
    CHECK(tracked(&s) && s.ECX==1 && !s.EAX);
    s=seed(); s.ECX=0xffffffff;
    CHECK(tracked(&s) && !s.EAX && s.ESP==SP+4);
    s=seed(); s.ECX=0; W(SP+8,1); CHECK(!isaac_fast_a648b0(&s,1,NULL));
    W(SP+8,0); W(SP+4,0xfffffffc); CHECK(!isaac_fast_a648b0(&s,1,NULL));
    W(0xc7de78,0); s.ECX=2; CHECK(!isaac_fast_a648b0(&s,1,NULL));
    CHECK(g_stat.allocs==256 && s.ESP==SP);
}

static void batch(void) {
    enum { B=BASE, T=B+80, NODE=T+80, SENT=NODE+48, H=SENT+32, OLD=H+64,
           VT=OLD+64, M=VT+32, CS=M+32, SHADER=CS+128, BUFFER=SHADER+128 };
    W(0xc37988,SENT); W(0xc3798c,1); W(SENT+4,NODE); W(NODE,SENT);
    W(NODE+16,42); W(NODE+20,T); W(T+72,42); W(NODE+24,H);
    W(VT+4,0x40c6b0); W(VT+8,0x40c690); W(VT+12,0x40c630);
    W(M+12,0xa157f0); W(M+16,0xa159a0);
    for(unsigned h=H;h<=OLD;h+=64) {
        W(h,VT); MEMW16(h+4,4); W(h+8,M); W(h+12,1); W(h+16,CS+h-H);
    }
    W(0xc379b8,SHADER); W(B+12,H); W(0xc79904,1); W(0xc7990c,1); MEMW8(B+4,0xa4);
    for (unsigned n=0;n<=36;n+=4) for (int delta=-4;delta<=4;delta+=4) {
        uint8_t ref[80]; for(unsigned i=0;i<80;++i) ref[i]=(uint8_t)(draw()>>24);
        memcpy(isaac_g(BUFFER),ref,80); memmove(ref+16+delta,ref+16,n);
        uint32_t dst=BUFFER+16+delta;
        W(SHADER+64,BUFFER+16); W(SHADER+68,BUFFER+16+n);
        W(B+40,dst); W(B+48,dst+n);
        unsigned prev=locks;
        CHECK(isaac_fast_a66e30(B,T) && locks==prev+1 && MEMR16(H+4)==4 && !MEMR8(CS+24));
        CHECK(R(B+8)==T && R(B+12)==H && R(B+36)==SHADER && R(B+44)==dst+n);
        CHECK(!memcmp(isaac_g(BUFFER),ref,80) && MEMR8(B+4)==0xa5);
    }
    W(B+12,OLD); W(0xc79910,1); CHECK(isaac_fast_a66e30(B,T));
    CHECK(MEMR16(H+4)==5 && MEMR16(OLD+4)==3 && R(B+12)==H && MEMR8(B+4)==0xa4);
    unsigned prev=locks;
    MEMW8(CS+24,1); CHECK(!isaac_fast_a66e30(B,T)); MEMW8(CS+24,0);
    W(VT+4,0); CHECK(!isaac_fast_a66e30(B,T)); W(VT+4,0x40c6b0);
    W(M+16,0); CHECK(!isaac_fast_a66e30(B,T)); W(M+16,0xa159a0);
    MEMW16(H+4,1); CHECK(!isaac_fast_a66e30(B,T)); MEMW16(H+4,5);
    W(0xc7163c,0x1234); CHECK(!isaac_fast_a66e30(B,T)); W(0xc7163c,0);
    W(B+48,R(B+40)+4); CHECK(!isaac_fast_a66e30(B,T));
    W(B+40,B); W(B+48,B+80); CHECK(!isaac_fast_a66e30(B,T) && locks==prev);
}

static unsigned refills;
static int refill(isaac_cpu *cpu, uint32_t f) {
    CHECK(cpu && f==BASE && !refills && !R(f+0x570) && R(f+0x588)==4);
    ++refills;
    uint32_t src=R(f+0x20);
    W(f+0x20,src+1); W(f+0x570,59); W(f+0x578,1); W(f+0x588,5);
    return MEMR8(src);
}
static void vorbis(void) {
    enum { CFG=BASE+0x800, CB=BASE+0x1000, BOOK=CB+0x830, CLASS=BASE+0x2200,
           BOOKS=CLASS+16, BITS=BOOKS+16, MULT=BITS+16, STREAM=MULT+64,
           BUFS=STREAM+64, OUT=BUFS+16 };
    for (unsigned d=2;d<=8;d*=2) for (unsigned seq=0;seq<2;seq++) for(int packet=0;packet<3;packet++) {
        int short_pkt=packet==1, new_page=packet==2;
        memset(isaac_g(BASE),0,0x3000);
        W(BASE+0x19c,CFG); W(BASE+0x8c,CB); MEMW16(BASE+0x11c,2);
        W(BASE+0x20,STREAM); W(BASE+0x28,STREAM+64);
        W(BASE+0x570,1); W(BASE+0x46c,1); MEMW8(BASE+0x470,short_pkt?0:63);
        if(new_page) { W(BASE+0x570,4); W(BASE+0x574,-1); }
        W(CFG+4,128); W(CFG+8,32); W(CFG+12,1); W(CFG+16,CLASS); W(CFG+20,BOOKS);
        W(CLASS,CLASS+4); memset(isaac_g(BOOKS),255,16); MEMW16(BOOKS,1); MEMW16(BOOKS+6,1);
        W(CB,1); W(CB+4,1); W(CB+8,BITS); W(BITS,0x101);
        W(BOOK,d); W(BOOK+4,2); W(BOOK+8,BITS); W(BOOK+28,MULT);
        MEMW8(BOOK+21,1); MEMW8(BOOK+22,seq);
        for(unsigned i=0;i<1024;i++) MEMW16(BOOK+36+2*i,i&1);
        W(BUFS,OUT); W(BUFS+4,OUT+256); memset(isaac_g(OUT),0xcc,512);
        for(unsigned i=0;i<64;i++) MEMW8(STREAM+i,draw()>>24);
        float v[16], ref[2][64]={{0}};
        for(unsigned i=0;i<2*d;i++) {
            v[i]=(float)(int32_t)draw()*0x1p-30f;
            W(MULT+i*4,F(v[i]));
        }
        // Read one symbol at a time, LSB first. Each partition starts
        // with a class bit on the first pass. Only passes 0 and 3 carry data.
        unsigned at=0, limit=short_pkt?8:512;
        for(unsigned pass=0;pass<2;pass++) for(unsigned p=0;p<4 && at<limit;p++) {
            if(!pass) ++at;
            for(unsigned i=0;i<32 && at<limit;i+=d) {
                unsigned z=(MEMR8(STREAM+at/8)>>(at&7))&1; ++at;
                float last=0;
                for(unsigned j=0;j<d;j++) {
                    float a=v[d*z+j];
                    if(seq) { last+=a; a=last; }
                    ref[j&1][p*16+(i+j)/2]+=a;
                }
            }
        }
        CpuState s=seed(); refills=0;
        CHECK(isaac_fast_vorbis_decode_residue(BASE,BUFS,2,64,0,BUFS+8,new_page?&s:NULL,new_page?refill:NULL));
        CHECK(refills==(unsigned)new_page);
        CHECK(!memcmp(isaac_g(OUT),ref,512));
        unsigned bytes=R(BASE+0x588), valid=R(BASE+0x584);
        CHECK(bytes*8-valid==at && R(BASE+0x20)==STREAM+bytes && !R(BASE+0x74));
        CHECK(R(BASE+0x578)==1 && R(BASE+0x574)==0xffffffff && valid<=32);
        uint32_t remaining=0;
        for(unsigned i=0;i<valid;i++)
            remaining|=(uint32_t)((MEMR8(STREAM+(at+i)/8)>>((at+i)&7))&1)<<i;
        CHECK(R(BASE+0x580)==remaining);
    }
}

#ifdef HAVE_LIFT
static void wrappers(void) {
    for(unsigned i=0;i<4;i++) W(0xa14f10+4*(i+8),0xa14d5c+7*i);
    for(unsigned color=0;color<=1;color++) {
        CpuState original={0};
        for(probe_mode=0;probe_mode<=2;probe_mode++) {
            state=77;
            CpuState s=uniforms_init(); s.ECX=COL;
            W(SH+52,row(4)); W(SH+56,color?row(0)+24:row(2)+24);
            W(SP+4,color?0x1ff:0x100); W(SP+8,TEX); W(SP+12,BASE+0x3000);
            W(BASE+0x3000,BASE+0x3100); W(BASE+0x310c,0x40c630); W(0xc7163c,0xa12240);
            setters=released=callbacks=0;
            sub_00683060(&s);
            CHECK(setters==(probe_mode==1?0:3+2*color) && released==1 && callbacks==1);
            CHECK(s.ESP==SP+16 && s.EIP==RET && R(SEH)==0x12345678);
            if(!probe_mode) original=s;
            else CHECK(!memcmp(&s,&original,sizeof s));
        }
    }
    CHECK(verified(0x683060)==2 && verified(0xa14c00)==8 && !g_mismatches);
    // A changed final payload must replay even the preceding unchanged calls.
    probe_mode=1;
    CpuState miss=uniforms_init(); miss.ECX=COL;
    W(SP+4,1); W(SP+8,TEX); W(SP+12,0); W(value(4)+8,R(value(4)+8)^1);
    setters=0; stop_at_alloc=1;
    if (!setjmp(changed)) { sub_00683060(&miss); CHECK(0); }
    CHECK(setters==5); stop_at_alloc=0;
    // Resume at the last setter without taking the initial branch again.
    probe_mode=2;
    CpuState resume=uniforms_init();
    resume.ESP=FRAME; resume.EBP=SP-4; resume.ESI=SH; resume.EDI=COL;
    W(SP+12,0); W(SP-16,0x12345678); W(SEH,SP-16);
    W(SP-24,R(0xbf93b4)^(SP-4)); g_reentry_eip=0x683162; setters=0;
    sub_00683060(&resume);
    CHECK(!g_reentry_eip && setters==1 && verified(0x683060)==2 && verified(0xa14c00)==9);
    CHECK(resume.ESP==SP+16 && resume.EIP==RET && R(SEH)==0x12345678);
    ring_cases(); kage_cases();
    CHECK(verified(0x943190)==521 && verified(0xa648b0)==770);
    CHECK(verification_calls==770 && !direct_calls);
    CHECK(!g_mismatches && !kage_replay.cpu);
    CpuState s=seed(); s.ECX=0; W(SP+4,4); W(SP+8,1);
    sub_00a648b0(&s);
    CHECK(s.EAX && !R(SP+4) && !R(SP+8) && !recomp_rd32(s.ZMM0) && R(s.EAX-4)==4);
    s.ESP=SP; s.ECX=1; s.EDX=s.EAX; probe_mode=0; sub_00a648b0(&s);
    CHECK(!s.EAX && !g_stat.live && !direct_calls && verification_calls==771);
    probe_mode=1; s=seed(); s.ECX=0x100; W(SP+4,12); W(SP+8,0);
    W(0xc7de78,BASE); MEMW64(BASE+48,0xfffffffeull);
    sub_00a648b0(&s);
    CHECK(direct_calls==1 && s.EAX && R(s.EAX-4)==16 && MEMR64(BASE+48)==0x10000000eull);
    CHECK(s.EIP==RET && s.ESP==SP+4);
    s.ESP=SP; s.ECX=0x101; s.EDX=s.EAX; sub_00a648b0(&s);
    CHECK(direct_calls==2 && !s.EAX && !g_stat.live && MEMR64(BASE+48)==0xfffffffeull);
    s.ESP=SP; s.ECX=0x102; MEMW64(0xc7f618,10); sub_00a648b0(&s);
    CHECK(direct_calls==3 && !s.EAX && MEMR64(BASE+48)==0x100000008ull && MEMR64(0xc7f618)==10);
    CHECK(verification_calls==771 && verified(0xa648b0)==770);
    s=seed(); s.ECX=0; W(SP+4,0x70000000); W(SP+8,0);
    sub_00a648b0(&s);
    CHECK(oom==1 && g_stat.failures==1 && !s.EAX && s.ESP==SP+4 && !kage_replay.cpu && !g_mismatches);
    CHECK(direct_calls==4 && verification_calls==771);
}
#endif

int main(int argc,char **argv) {
    CHECK(argc==2);
    if(!strcmp(argv[1],"range")) ranges();
    else if(!strcmp(argv[1],"uniform")) uniforms();
    else if(!strcmp(argv[1],"cache")) cache_cases();
    else if(!strcmp(argv[1],"ring")) ring_cases();
    else if(!strcmp(argv[1],"heap")) kage_cases();
    else if(!strcmp(argv[1],"batch")) batch();
    else if(!strcmp(argv[1],"vorbis")) vorbis();
#ifdef HAVE_LIFT
    else if(!strcmp(argv[1],"lift")) wrappers();
#endif
    else CHECK(0);
    puts("passed");
    return 0;
}
`;

test('R45 engine fastpaths in optimized Wasm', async t => {
  mkdirSync(scratch, { recursive: true });
  const tmp = mkdtempSync(join(scratch, 'verify-'));
  t.after(() => rmSync(tmp, { recursive: true, force: true }));
  writeFileSync(join(tmp, 'probe.c'), fixture);
  writeFileSync(join(tmp, 'build.py'), build);
  function run(command, args) {
    const result = spawnSync(command, args, {
      cwd: root, encoding: 'utf8', timeout: 180000,
      env: { ...process.env, TMP: tmp, TEMP: tmp, TMPDIR: tmp, PYTHONDONTWRITEBYTECODE: '1' },
    });
    assert.equal(result.status, 0, result.error?.message || result.stderr + result.stdout);
    return result.stdout;
  }
  const python = process.env.PYTHON || (process.platform === 'win32' ? 'python' : 'python3');
  const report = run(python, ['-B', join(tmp, 'build.py'), root, tmp]);
  const cases = {
    range: 'reject wraparound and the arena to overflow gap',
    uniform: '683060 unchanged batches, first active names, raw bytes and side-effect-free fallback',
    cache: '683060 live cache keys, version changes, permutations and shadowing',
    ring: '943190 weighted ring, wrapped cursor, float rounding and CVTTSS2SI',
    heap: 'a648b0 KAGE operations, 64-bit counters and register effects',
    batch: 'a66e30 shared handle, mutex, refcounts and overlapping ID vectors',
    vorbis: 'stereo residues match scalar PCM and bit state for full and short packets',
    lift: 'idempotent patching, original continuation and mode-2 differential',
  };
  for (const [id, title] of Object.entries(cases)) {
    const skip = id === 'lift' && !report.includes('compiled with lift') && 'private lift unavailable';
    await t.test(title, { skip }, () => {
      assert.match(run(process.execPath, [join(tmp, 'probe.cjs'), id]), /passed/);
    });
  }
});
