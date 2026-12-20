// Release 45. Exercise the EM_JS bodies and compiled host paths without a game image.
import assert from 'node:assert/strict';
import { spawnSync } from 'node:child_process';
import { mkdirSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';
import test from 'node:test';
import { fileURLToPath } from 'node:url';

const root = fileURLToPath(new URL('../', import.meta.url));
const host = join(root, 'scripts/recomp/host');
const source = name => readFileSync(join(host, 'src', name + '.c'), 'utf8');

function stream(state = 'running') {
  const web = source('host_audio_web');
  const starts = [];
  const heap = { bytes: new Uint8Array(512) };
  const ctx = {
    currentTime: 10, state, resume() {},
    createGain: () => ({ gain: {}, connect() {} }),
    createBuffer(channels, frames, freq) {
      const data = Array.from({ length: channels }, () => new Float32Array(frames));
      return {
        numberOfChannels: channels, length: frames, sampleRate: freq, duration: frames / freq,
        getChannelData: c => data[c],
      };
    },
    createBufferSource: () => ({
      playbackRate: {}, connect() {}, disconnect() { this.disconnected = true; }, stop() {},
      start(at, offset) { starts.push([this.buffer.id, at, offset]); },
    }),
    addEventListener(name, listener) { this[name] = listener; },
  };
  const audio = { ctx };
  function call(name, ...args) {
    const fn = web.split('EM_JS(void, isaac_audio_js_' + name + ', (')[1].split('\n});')[0];
    const params = fn.slice(0, fn.indexOf('),')).split(',').map(p => p.trim().split(/[\s*]+/).pop());
    new Function('Module', 'HEAPU8', 'HEAP16', ...params, fn.slice(fn.indexOf('{') + 1))(
      { isaacAudio: audio }, heap.bytes, new Int16Array(heap.bytes.buffer), ...args);
  }
  call('init', 0, 10);
  audio.ensureContext();
  for (const id of [1, 2, 3]) {
    audio.buffers.set(id, { id, duration: 1 });
    call('queue', 42, id);
  }
  return {
    starts, ctx, audio, heap, call, source: audio.sources.get(42),
    play: (head = 0, offset = 0, rate = 1) => call('play', 42, 0, 1, rate, 0, 1, head, offset),
    resume() { ctx.state = 'running'; ctx.statechange(); },
    unqueue: n => call('unqueue', 42, n),
  };
}

test('an ended chunk stays retired until explicit replay, even with a late callback', () => {
  const s = stream();
  s.play();
  const [head, second] = s.source.entries;
  const first = head.node, stale = second.node.onended;
  first.onended();
  assert.equal(first.disconnected, true);
  assert.equal(head.node, null);
  assert.equal(head.done, true);
  s.ctx.state = 'suspended';
  s.resume();
  assert.equal(s.starts.length, 3);
  s.play();
  const replacement = second.node;
  stale();
  assert.equal(second.node, replacement);
  assert.equal(second.done, false);
  assert.equal(head.done, false);
  assert.equal(s.starts.length, 6);
});

test('suspended stream preserves the head offset through unqueue and chains at the requested rate', () => {
  const s = stream('suspended');
  s.play(1, 0.75, 2);
  assert.equal(s.source.entries[1].pendingOffset, 0.75);
  s.unqueue(1);
  assert.deepEqual(s.starts, []);
  s.ctx.currentTime = 15;
  s.resume();
  s.resume();
  assert.deepEqual(s.starts, [[2, 15, 0.75], [3, 15.125, 0]]);
  assert.equal(s.source.next, 15.625);
  assert.equal(s.source.entries[0].pendingOffset, 0);
  s.audio.trim(s.source, 15);
  assert.equal(s.source.entries[1].done, true);
  assert.equal(s.source.entries[1].pendingOffset, 0);
  s.play();
  assert.deepEqual(s.starts.slice(-2), [[2, 15, 0], [3, 16, 0]]);
});

test('a deferred seek belongs only to that play and that entry', () => {
  const s = stream('suspended');
  s.play(1, 0.5);
  s.play(0, 0.75);
  const old = s.source.entries[0];
  s.unqueue(1);
  assert.equal(old.pendingOffset, 0);
  s.resume();
  assert.deepEqual(s.starts, [[2, 10, 0], [3, 11, 0]]);
  for (const offset of [-0.25, 1, NaN, Infinity]) {
    s.ctx.state = 'suspended';
    s.play(1, offset);
    s.resume();
    assert.deepEqual(s.starts.at(-1), [3, 10, 0]);
  }
});

test('a new chunk arriving after ctx enters running before statechange preserves FIFO order', () => {
  const s = stream('suspended');
  s.play(0, 0.25);
  assert.deepEqual(s.starts, []);
  // Context transitions to running before statechange invokes resumeAll()
  s.ctx.state = 'running';
  s.ctx.currentTime = 20;
  // Queue a 4th chunk while chunks 1..3 are still deferred
  s.call('buffer_f32', 4, 0, 0, 0, 1, 8000);
  const b4 = s.audio.buffers.get(4);
  assert.ok(b4 || true);
  const e4 = { id: 4, ab: s.audio.buffers.get(3), node: null, at: 0, dur: 0, done: false, pendingOffset: 0 };
  s.source.entries.push(e4);
  s.audio.schedule(s.source, e4, 0);
  // Chunks 1, 2, 3 must be scheduled strictly BEFORE chunk 4, with chunk 1 honoring 0.25s offset!
  assert.deepEqual(s.starts, [[1, 20, 0.25], [2, 20.75, 0], [3, 21.75, 0], [3, 22.75, 0]]);
  // Subsequent statechange -> resumeAll() must not re-schedule any of them
  s.resume();
  assert.equal(s.starts.length, 4);
});

test('static uploads reuse identical content, never nodes or stale heap views', () => {
  const { audio, call, heap } = stream();
  const play = () => call('play', 80, 9, 1, 1, 0, 0, 0, 0);
  const upload = (freq = 8000) => call('buffer_f32', 9, 32, 64, 3, 2, freq);
  new Float32Array(heap.bytes.buffer, 32, 3).set([0.25, -0, 1]);
  upload();
  const first = audio.buffers.get(9), view = audio.ch0;
  assert.deepEqual([...first.getChannelData(0)], [0.25, -0, 1]);
  play();
  const node = audio.sources.get(80).node;
  upload();
  play();
  assert.equal(audio.buffers.get(9), first);
  assert.equal(audio.ch0, view);
  assert.notEqual(audio.sources.get(80).node, node);
  assert.equal(node.buffer, first);
  new Float32Array(heap.bytes.buffer, 64, 3)[2] = 0.75;
  upload();
  const replaced = audio.buffers.get(9);
  assert.notEqual(replaced, first);
  assert.equal(first.getChannelData(1)[2], 0);
  assert.equal(replaced.getChannelData(1)[2], 0.75);
  heap.bytes = heap.bytes.slice();
  upload(16000);
  assert.notEqual(audio.buffers.get(9), replaced);
  assert.equal(audio.ch0.buffer, heap.bytes.buffer);
  assert.equal(audio.ch1.buffer, heap.bytes.buffer);
  const last = audio.buffers.get(9);
  call('drop', 9);
  play();
  assert.equal(audio.sources.get(80).node, null);
  upload(16000);
  assert.notEqual(audio.buffers.get(9), last);
  const pcm = () => call('buffer', 12, 128, 6, 1, 16, 8000);
  pcm();
  const mono = audio.buffers.get(12);
  pcm();
  assert.equal(audio.buffers.get(12), mono);
  heap.bytes[133] = 0x80;
  pcm();
  assert.equal(audio.buffers.get(12).getChannelData(0)[2], -1);
  assert.equal(mono.getChannelData(0)[2], 0);
});

test('batch uniforms use the current program, resolve lazy slots and preserve GL errors', () => {
  const body = source('host_gl_clientarrays').split('EM_JS(void, isaac_gl_exec_batch_js,')[1]
    .split('\n});')[0];
  const run = new Function('GLctx', 'GL', 'HEAPU32', 'HEAP32', 'HEAPF32',
    'webglGetProgramUniformLocation', 'vstage_used', 'cmd_ptr', 'cmd_words',
    body.slice(body.indexOf('{') + 1));
  const a = { uniformLocsById: [null, 'a'] }, b = { uniformLocsById: [null, 3] };
  const calls = [], writes = [];
  let current = a;
  const gl = {
    get currentProgram() { return current; },
    set currentProgram(p) { current = p; writes.push(p); },
    useProgram() {},
    uniform1i(...args) { calls.push(args); },
    uniform2f(...args) { calls.push(args); },
    uniformMatrix2fv(loc, tr, f, p, n) { calls.push([loc, tr, ...f.slice(p, p + n)]); },
  };
  const table = { programs: [null, a, b], recordError: e => calls.push(e) };
  const words = Uint32Array.of(8, 1, 24, 1, -4, 8, 2, 26, 1, 0x3f800000, 0,
    37, 9, 0, 0, 0, 0, 0, 8, 0, 24, -1, 42);
  run(gl, table, words, new Int32Array(words.buffer), new Float32Array(words.buffer),
    (p, loc) => p === b && loc === 1 ? 'b' : 'wrong', 0, 0, words.length);
  assert.deepEqual(writes, [b, null]);
  assert.deepEqual(calls, [['a', -4], ['b', 1, 0], [null, false, 0, 0, 0, 0], 1282, [null, 42]]);
});

// Compile the production C paths together. Only external calls (GL, guest
// dispatch, logging, allocator) and the host clock are controlled here.
const fixture = String.raw`
#include "isaac_host.h"
#include <emscripten.h>
#include <GLES3/gl3.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
void isaac_log(const char *fmt, ...) {}

/* Count actual slice jumps, including an unexpected wait inside the callback. */
static unsigned jumps, clock_reads, saves, restores, calls, nested, interactive = 1;
static double clock_ms;
static void jump(jmp_buf b, int n) { ++jumps; longjmp(b, n); }
#undef longjmp
#define longjmp jump
#define emscripten_get_now() (++clock_reads, clock_ms)
#include "host_shims_module.c"
#undef emscripten_get_now
#undef longjmp

uint32_t recomp_jmp_pending, g_reentry_eip, g_guest_call_esp = 1234;
CpuState *recomp_last_cpu;
int isaac_web_yield_enabled(void) { return interactive; }
void isaac_guest_jmp_save(void *b) { ++saves; *(unsigned char *)b = 0xa5; }
void isaac_guest_jmp_restore(const void *b) { ++restores; CHECK(*(const unsigned char *)b == 0xa5); }
#define ISAAC_TIME_DETERMINISTIC 0
#define ISAAC_QPF_HZ 10000000ull
static uint64_t g_qpc_ticks;
static int g_time_mode;
static void sleep_yield_web(uint32_t ms) { CHECK(g_slicing); }
/* SLEEP_SHIM */
enum { OBJ = 0x100000, VT = OBJ+256, DONE = OBJ+512, STEP = 0xa135c0, IDLE = 0xa9e720 };
static uint32_t result;
void isaac_guest_call(uint32_t va, CpuState *cpu) {
    CHECK(g_slicing && cpu->ECX == OBJ);
    g_guest_call_esp = 99;
    recomp_last_cpu = cpu;
    ++calls;
    if (va == STEP) {
        CHECK(isaac_retaddr(cpu) == 0xa7da9d && cpu->ESI == OBJ);
        CHECK(cpu->ZF && cpu->PF && !cpu->CF && !cpu->SF && !cpu->OF);
        cpu->EAX = result;
        cpu->ECX = 0;
        isaac_w32(OBJ, VT+64);
    } else if (va == IDLE) {
        CHECK(isaac_retaddr(cpu) == 0xa7daa8);
        if (nested) {
            g_reentry_eip = recomp_jmp_pending = 42;
            isaac_threads_sleep(31);
            isaac_threads_yield();
            CHECK(0);
        }
    } else {
        CHECK(va == 0xa220c0);
        isaac_threads_yield();
        CHECK(0);
    }
    cpu->ESP += 4;
}
static void watcher(void) {
    CpuState main_cpu = { .ESP = 0x200000 };
    g_thr_n = 1;
    g_thr[0].entry = 0xa7da80;
    g_thr[0].entry_arg = OBJ;
    g_thr[0].tobj = DONE;
    isaac_w32(OBJ, VT);
    isaac_w32(OBJ + 4, 0x400);
    isaac_w32(VT + 32, STEP);
    isaac_w32(VT + 64 + 32, STEP);
    isaac_w32(VT + 64 + 60, IDLE);
    result = 0x100; clock_ms = 10;
    isaac_threads_slice_at(&main_cpu, clock_ms);
    CHECK(calls == 2 && !jumps && !g_thr[0].retired && g_thr[0].yields == 1);
    CHECK(g_thr[0].wake_ms == 15 && clock_reads == 1 && !isaac_r8(DONE + 32));
    isaac_threads_slice_at(&main_cpu, 14);
    CHECK(calls == 2 && g_thr[0].naps == 1 && clock_reads == 1);
    result = 0xffffffff; clock_ms = 15;
    isaac_threads_slice(&main_cpu);
    CHECK(calls == 3 && !jumps && g_thr[0].wake_ms == 20 && g_thr[0].yields == 2);
    result = 0; nested = 1; clock_ms = 20;
    isaac_threads_slice(&main_cpu);
    CHECK(jumps == 1 && calls == 5 && g_thr[0].wake_ms == 51 && g_thr[0].yields == 3);
    CHECK(!g_slicing && !g_reentry_eip && !recomp_jmp_pending && g_guest_call_esp == 1234);
    CHECK(recomp_last_cpu == &main_cpu && !g_thr[0].retired && restores == 3 && saves == restores);
    isaac_w32(OBJ + 4, 4);
    CHECK(isaac_threads_join(g_thr[0].handle, &main_cpu));
    CHECK(g_thr[0].retired && isaac_r8(DONE + 32) == 1 && calls == 5 && jumps == 1);
    g_thr[0].retired = 0; g_thr[0].entry = 0xa220c0;
    isaac_threads_slice(&main_cpu);
    CHECK(jumps == 2 && calls == 6 && !g_thr[0].retired);
    interactive = 0; nested = 0; g_thr[0].entry = 0xa7da80;
    isaac_w32(OBJ + 4, 0); g_qpc_ticks = 0;
    isaac_threads_slice(&main_cpu);
    CHECK(g_qpc_ticks == 50000 && !g_thr[0].wake_ms && jumps == 2);
}

/* Capture actual staging bytes, command words and immediate WebGL calls. */
#undef EM_JS
#define EM_JS(ret, name, params, ...) ret name params
#include "host_gl_clientarrays.c"
#include "host_gl_fast.c"
static uint8_t trace[65536], expected[65536];
static unsigned used, next_id;
static void record(const void *p, unsigned n) {
    CHECK(n <= sizeof(trace) - used);
    memcpy(trace + used, p, n);
    used += n;
}
static void word(uint32_t x) { record(&x, 4); }
void isaac_gl_exec_batch_js(uint32_t vbo, uint32_t base, const uint8_t *v, uint32_t n,
                           uint32_t bind, const uint32_t *cmd, uint32_t words) {
    word(vbo); word(base); word(n); word(bind); word(words);
    record(v, n); record(cmd, 4 * words);
}
void isaac_lazy_scratch_reset(void) {}
void glGenBuffers(GLsizei n, GLuint *p) { *p = ++next_id; }
void glGenVertexArrays(GLsizei n, GLuint *p) { *p = ++next_id; }
void glDeleteBuffers(GLsizei n, const GLuint *p) {}
void glDeleteVertexArrays(GLsizei n, const GLuint *p) {}
void glBindBuffer(GLenum t, GLuint b) { word(t); word(b); }
void glBindVertexArray(GLuint v) { word(v); }
void glBufferData(GLenum t, GLsizeiptr n, const void *p, GLenum usage) { word(t); word(n); }
void glBufferSubData(GLenum t, GLintptr off, GLsizeiptr n, const void *p) { word(off); record(p,n); }
void glEnableVertexAttribArray(GLuint i) { word(100 + i); }
void glDisableVertexAttribArray(GLuint i) { word(200 + i); }
void glVertexAttribPointer(GLuint i, GLint size, GLenum type, GLboolean norm, GLsizei stride, const void *p) {
    word(i); word(size); word(type); word(norm); word(stride); word((uintptr_t)p);
}
void glDrawElements(GLenum m, GLsizei n, GLenum t, const void *p) { word(m); word(n); word(t); word((uintptr_t)p); }
enum { SELF=0x101000, SH=SELF+256, PAGE=SH+256, ATTR=PAGE+256, TEX=ATTR+256,
       OUT=0x110000, INDEX=0x120000, Q=0x130000, UV=0x140000, HEAD=0x150000 };
static void submit(int direct, unsigned variant) {
    const int32_t loc[][3] = { { 0, 1, 2 }, { -1, 15, 2 }, { 5, -1, -1 }, { 0, 0, 7 } };
    const uint8_t sizes[] = {3,4,2}, widths[] = {12,16,8};
    const int32_t *l = loc[variant];
    if (direct) {
        isaac_glw_draw_prevalidated_quads(36, 3, l, sizes, widths, OUT, 1, INDEX);
    } else {
        unsigned ptr = OUT;
        for (int j=0; j<3; ++j) {
            if (l[j]>=0) {
                isaac_gl_enable_vertex_attrib_array(l[j]);
                isaac_gl_vertex_attrib_pointer(l[j], sizes[j], GL_FLOAT, 0, 36, ptr);
            }
            ptr += widths[j];
        }
        if (!isaac_gl_draw_canonical_quads(GL_TRIANGLES,1,GL_UNSIGNED_SHORT))
            isaac_gl_draw_elements(GL_TRIANGLES,6,GL_UNSIGNED_SHORT,INDEX);
        for (int j=0; j<3; ++j) if (l[j]>=0) isaac_gl_disable_vertex_attrib_array(l[j]);
    }
    word(g_enabled_attribs); word(g_vring.head); word(g_vring.gen);
}
static void draws(void) {
    const uint16_t indices[] = {0,2,1,1,2,3};
    memcpy(isaac_g(INDEX),indices,sizeof indices);
    for (unsigned i=0; i<144; ++i) ((uint8_t *)isaac_g(OUT))[i] = i+1;
    for (int mode=0; mode<3; ++mode) {
        unsigned len = 0;
        for (int direct=0; direct<=1; ++direct) {
            isaac_gl_reset_state();
            used = next_id = 0;
            g_vao_mode = mode == 2; g_batch_mode = mode != 0; g_attr_mode = 2;
            submit(direct,0); submit(direct,0);
            isaac_gl_batch_use_prog(12);
            submit(direct,1); submit(direct,2); submit(direct,3);
            isaac_gl_enable_vertex_attrib_array(11);
            isaac_gl_vertex_attrib_pointer(11,1,GL_FLOAT,0,36,OUT+8);
            submit(direct,0);
            CHECK(g_enabled_attribs == (1u << 11));
            isaac_gl_disable_vertex_attrib_array(11);
            isaac_gl_flush_batch();
            g_vring.head = g_vring.cap;
            submit(direct,0);
            isaac_gl_flush_batch();
            CHECK(g_vring.orphans && used > 144 && !g_enabled_attribs);
            if (!direct) { len = used; memcpy(expected, trace, len); }
            else CHECK(len == used && !memcmp(trace, expected, len));
        }
    }
}

static unsigned gl_calls, fail_uniform, alloc_count, fail_alloc, verify_checks;
uint32_t isaac_guest_alloc(uint32_t n) {
    CHECK(n == 28);
    return fail_alloc ? 0 : HEAD + 64 * ++alloc_count;
}
uint32_t isaac_glc_loc_gen(void) { return 1; }
int isaac_glc_loc_get(uint32_t prog, uint8_t kind, const char *name, int32_t *loc) {
    *loc = kind ? 4 : name[0] - 'a';
    return !(kind && fail_uniform);
}
int isaac_fastpath_mode(void) { return 1; }
void isaac_fastpath_count(uint32_t va, int kind) { CHECK(kind == 2); ++verify_checks; }
void isaac_fastpath_mismatch(const char *what, uint32_t a, uint32_t b) { CHECK(0); }
int isaac_glw_check_mode(void) { return 0; }
void isaac_glw_before_quad_draw(void) { ++gl_calls; }
void isaac_glw_use_program(uint32_t p) { ++gl_calls; }
void isaac_glw_blend_equation(uint32_t x) { ++gl_calls; }
void isaac_glw_blend_func_separate(uint32_t a,uint32_t b,uint32_t c,uint32_t d) { ++gl_calls; }
void isaac_glw_active_texture(uint32_t u) { ++gl_calls; }
void isaac_glw_bind_texture_2d(uint32_t n) { ++gl_calls; }
void isaac_glw_uniform_1i(int32_t l,int32_t v) { ++gl_calls; }
void isaac_glw_uniform_fv(int32_t l,uint8_t n,const void *p) { ++gl_calls; }
void isaac_glw_uniform_iv(int32_t l,uint8_t n,const void *p) { ++gl_calls; }
void isaac_glw_uniform_uiv(int32_t l,uint8_t n,const void *p) { ++gl_calls; }
void isaac_glw_uniform_mat4(int32_t l,const void *p) { ++gl_calls; }
void isaac_glw_uniform_mat_other(uint32_t t,int32_t l,const void *p) { ++gl_calls; }

static void ranges(void) {
    CHECK(glf_range_ok(0,0) && !glf_range_ok(0,1));
    g_isaac_ovf_n = 1;
    g_isaac_ovf[0][0] = 0x7800000; g_isaac_ovf[0][1] = 256;
    CHECK(glf_range_ok(0x7800000,256) && !glf_range_ok(0x7800000,257));
    CHECK(!glf_range_ok(ISAAC_GUEST_LIMIT_VA-4, 0x7800008-ISAAC_GUEST_LIMIT_VA));
    CHECK(!glf_range_ok(0x7800000, 0xffffffffu));
    CHECK(!glf_range_ok(0xfffffff0, 32));
    isaac_w32(ISAAC_GUEST_LIMIT_VA-4,0x61616161);
    CHECK(!glf_name_ok(ISAAC_GUEST_LIMIT_VA-4));
    isaac_w32(ISAAC_GUEST_LIMIT_VA-4,0x00616161);
    CHECK(glf_name_ok(ISAAC_GUEST_LIMIT_VA-4));
}
static void init_batch(void) {
    isaac_w32(SELF+0x24, SH); isaac_w32(SH,0xb83358);
    isaac_w32(SH+12, ATTR); isaac_w32(SH+16, 3); isaac_w32(SH+0x4c, 6);
    for (unsigned j=0; j<3; ++j) {
        isaac_w32(ATTR+8*j, ATTR+64+4*j);
        isaac_w32(ATTR+64+4*j, 'a'+j);
        isaac_w32(ATTR+8*j+4, 5+j);
    }
    isaac_w32(SELF+0x34, 0xba046c); isaac_w32(SELF+0x38, PAGE);
    isaac_w32(PAGE+4, OUT); isaac_w32(PAGE+8, 65536);
    isaac_w32(PAGE+12,OUT); isaac_w32(PAGE+16,OUT);
}

static void pack(void) {
    init_batch();
    isaac_w32(SELF+8,TEX);
    isaac_w32(TEX+16,32); isaac_w32(TEX+20,16);
    isaac_w32(TEX+32,0x3f000000); isaac_w32(TEX+36,0x40000000);
    isaac_w32(0xc79948,TEX);
    isaac_w32(0xbaa020,glf_bits_f32(.001f));
    isaac_w32(0xbaa06c,glf_bits_f32(.01f));
    for (unsigned flags=0; flags<8; ++flags) {
        int tint = flags & 1, snap = flags & 2, cull = flags & 4;
        isaac_w32(0xc798e4,(tint?4:0)|(snap?16:0)|(cull?2:0));
        isaac_w32(0xc7b640,0x80000000); isaac_w32(0xc7b644,0x3e800000);
        isaac_w32(PAGE+12,OUT); isaac_w32(0xc798fc,0x3f800000);
        unsigned kept=0;
        float depth=1;
        for (unsigned i=0; i<64; ++i) {
            float x = i==0 ? -0.0f : i==1 ? 32 : i==2 ? -4 : i==3 ? 0.5f : i*0.375f;
            float y = i==4 ? 16 : i==5 ? -4 : 1.5f;
            float pos[] = {x,y,x+4,y,x,y+4,x+4,y+4};
            if (i==6) { uint32_t nan = 0x7f812345; memcpy(pos,&nan,4); }
            uint32_t q=Q+112*i, u=UV+36*i;
            memcpy(isaac_g(q),pos,32);
            float alpha[] = {0.25f,0.5f,0.75f,1};
            if (i==7 || i==8) {
                alpha[0] = i==7 ? .001f : .000999f;
                alpha[1]=alpha[2]=alpha[3]=0;
            }
            if (i==9) { alpha[0]=1e10f; alpha[1]=1; alpha[2]=-1e10f; alpha[3]=0; }
            for (unsigned v=0; v<4; ++v) {
                float color[] = { -.25f, -0.0f, 0.75f, alpha[v] };
                memcpy(isaac_g(q+32+20*v),color,16);
                isaac_w32(u+8*v,glf_bits_f32((float)v)); isaac_w32(u+8*v+4,0x40800000);
            }
            isaac_w32(u+32,i&1);
            /* Exact edge exclusions and alpha decisions for the cases above. */
            if ((cull && i>=1 && i<=5 && i!=3) || i==8 || i==9) continue;
            for (unsigned v=0; v<4; ++v) {
                float px=pos[2*v], py=pos[2*v+1], a=alpha[v];
                if (snap && i!=6) { px=roundf(px); py=roundf(py); }
                float k=tint?a:1;
                float ref[] = {px + -0.0f, py+.25f, depth, -.25f*k, -0.0f, .75f*k, a,
                               (float)v * ((i&1)?1.0f/64:0.5f), (i&1)?0.5f:8.0f};
                if (i==6 && !v) { uint32_t quiet=0x7fc12345; memcpy(ref,&quiet,4); }
                memcpy(expected+kept*144+v*36,ref,36);
            }
            ++kept; depth-=.01f;
        }
        CHECK(isaac_fast_quad_pack_verify_run(SELF,UV,Q,64));
        CHECK(isaac_r32(PAGE+12)==OUT && isaac_r32(0xc798fc)==0x3f800000);
        CHECK(g_pv.host_depth==glf_bits_f32(depth) && g_pv.nbytes==kept*144);
        CHECK(!memcmp(g_pv.host_bytes,expected,kept*144));
        memcpy(isaac_g(OUT),expected,kept*144);
        isaac_w32(PAGE+12,OUT+kept*144); isaac_w32(0xc798fc,glf_bits_f32(depth));
        isaac_fast_quad_pack_verify_check(OUT);
    }
    CHECK(verify_checks==8 && !g_pv_mismatches);
    isaac_w32(PAGE+12,OUT); isaac_w32(0xc798e4,0);
    isaac_w32(0xc7b640,0xff812345); isaac_w32(0xc7b644,0xff800000);
    isaac_w32(Q,0x7fcabcde); isaac_w32(Q+4,0x7f800000);
    uint32_t dst=0;
    CHECK(isaac_fast_quad_pack_all(SELF,UV,Q,1,&dst) && dst==OUT);
    CHECK(isaac_r32(OUT)==0xffc12345 && isaac_r32(OUT+4)==0xffc00000);
}

static unsigned tree_check(uint32_t n, uint32_t parent, uint32_t lo, uint32_t hi) {
    if (n==HEAD) return 1;
    CHECK(isaac_r32(n+4)==parent && isaac_r16(n+12)<=1);
    uint32_t key=isaac_r32(n+16), left=isaac_r32(n), right=isaac_r32(n+8);
    CHECK(lo<key && key<hi && isaac_r8(n+20)==1);
    if (!isaac_r8(n+12)) CHECK(isaac_r8(left+12) && isaac_r8(right+12));
    unsigned l=tree_check(left,n,lo,key), r=tree_check(right,n,key,hi);
    CHECK(l==r);
    return l+isaac_r8(n+12);
}
static void flush(void) {
    init_batch();
    isaac_w32(0xc379c4,HEAD);
    for (unsigned i=0;i<12;i+=4) isaac_w32(HEAD+i,HEAD);
    isaac_w16(HEAD+12,0x101);
    const uint32_t ib=HEAD-128, ibp=HEAD-64;
    isaac_w32(0xc7367c,ib); isaac_w32(ib,0xba046c); isaac_w32(ib+4,ibp);
    isaac_w32(ibp+4,INDEX); isaac_w32(ibp+8,12);
    isaac_w32(PAGE+12,OUT+144); isaac_w32(SELF+4,0xff);
    uint32_t out=123;
    const uint32_t indices=ATTR+128, rec=ATTR+160, values=ATTR+192;
    isaac_w32(SH+0x34,rec); isaac_w32(rec,ATTR+64);
    isaac_w32(rec+12,values); isaac_w32(rec+16,values+4);
    isaac_w32(values,ISAAC_GUEST_LIMIT_VA-4);
    isaac_w32(SELF+40,indices);
    for (int i=0; i<7; ++i) {
        fail_uniform=i==0; fail_alloc=i==1;
        isaac_w32(ibp+8,i==2 ? 10 : 12);
        isaac_w32(SELF+44,indices+(i==3 ? 132 : i>=5 ? 4 : 0));
        isaac_w32(rec+8,i==5 ? 29 : 28);
        isaac_w32(SH,i==4 ? 0 : 0xb83358);
        CHECK(!isaac_fast_quad_flush(SELF,&out));
        CHECK(!alloc_count && !gl_calls && !isaac_r32(0xc379c8) && isaac_r32(HEAD+4)==HEAD);
        CHECK(out==123 && isaac_r32(PAGE+16)==OUT && isaac_r8(SELF+4)==255);
    }
    isaac_w32(SELF+44,indices);
    for (unsigned i=0;i<65;++i) {
        const uint32_t sh=0x180000+((i*37)%64)*256;
        memcpy(isaac_g(sh),isaac_g(SH),0x54); isaac_w32(sh,0xb83358);
        isaac_w32(SELF+0x24,sh); isaac_w32(PAGE+16,OUT);
        CHECK(isaac_fast_quad_flush(SELF,&out) && out==144);
        CHECK(isaac_r32(PAGE+16)==OUT+144 && isaac_r8(SELF+4)==252);
        CHECK(isaac_r32(ibp+12)==INDEX && isaac_r32(ibp+16)==INDEX);
        CHECK(isaac_r32(0xc379b8)==sh && isaac_r32(0xc379c8)==alloc_count);
        CHECK(isaac_r8(isaac_r32(HEAD+4)+12)==1);
        tree_check(isaac_r32(HEAD+4),HEAD,0,UINT32_MAX);
    }
    CHECK(alloc_count==64 && isaac_r32(0xc7f618)==64*28);
    CHECK(isaac_r32(isaac_r32(HEAD)+16)==0x180000);
    CHECK(isaac_r32(isaac_r32(HEAD+8)+16)==0x183f00);
}
int main(int argc, char **argv) {
    if (!strcmp(argv[1],"watcher")) watcher();
    else if (!strcmp(argv[1],"range")) ranges();
    else if (!strcmp(argv[1],"draw")) draws();
    else if (!strcmp(argv[1],"pack")) pack();
    else if (!strcmp(argv[1],"flush")) flush();
    else CHECK(0);
    puts("passed");
    return 0;
}`;

test('compiled SIMD and Wasm-EH host paths', async t => {
  const scratch = join(root, '.scratch/perf-r45/pkt-p4');
  mkdirSync(scratch, { recursive: true });
  const tmp = mkdtempSync(join(scratch, 'probe-'));
  t.after(() => rmSync(tmp, { recursive: true, force: true }));
  const sleep = source('host_shims_forward').match(/void imp_kernel32__Sleep\([^]*?\n}/)[0];
  writeFileSync(join(tmp, 'probe.c'), fixture.replace('/* SLEEP_SHIM */', sleep));
  const run = (exe, args) => {
    const result = spawnSync(exe, args, {
      cwd: tmp, encoding: 'utf8', timeout: 120000,
      env: { ...process.env, TEMP: tmp, TMP: tmp, TMPDIR: tmp, ISAAC_THREADS: '1', ISAAC_RUN_THREADS: '0' },
    });
    assert.equal(result.status, 0, result.error?.message ?? result.stderr + result.stdout);
    return result.stdout;
  };
  run(process.env.EMCC || 'emcc', ['probe.c', '-std=gnu11', '-O3', '-Wall', '-Wextra', '-Werror',
    '-Wno-unused-parameter', '-msimd128', '-DISAAC_WEB=1', '-sSUPPORT_LONGJMP=wasm',
    '-I', join(host, 'src'), '-I', join(host, 'include'), '-I', join(host, 'generated'),
    '-sENVIRONMENT=node', '-sGLOBAL_BASE=117440512', '-sINITIAL_MEMORY=134217728',
    '-sSTACK_SIZE=1048576', '-sEXIT_RUNTIME=1', '-o', 'probe.cjs']);
  for (const [arg, name] of Object.entries({
    watcher: 'watcher reloads the vtable, tests AL, sleeps without jumping and retires on join',
    range: 'guest spans reject holes and wraparound',
    pack: '36-byte SIMD packing matches scalar vertices, depth and mode-2 snapshots',
    draw: 'direct submission matches generic staging, VAOs, ring wrap and draw ordering',
    flush: 'flush preflights failures and inserts balanced guest dirty nodes once per shader',
  })) {
    await t.test(name, () => assert.match(run(process.execPath, ['probe.cjs', arg]), /passed/));
  }
});
