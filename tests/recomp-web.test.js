// Web build of the recomp boot (round 13): the GL surface has two backends --
// the headless fake in host_shims_gl.c (node profile) and the WebGL2
// forwarder in host_gl_webgl.c (build_boot.py --web). Every opengl32 entry
// point the shim table knows must have a body in BOTH, and the fake bodies
// must be compiled out of the web build, or the web link either fails or
// silently keeps a no-op for a call the game relies on.
import test from 'node:test';
import assert from 'node:assert/strict';
import { existsSync, readFileSync } from 'node:fs';
import { join, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';
import { Script } from 'node:vm';
import { effectiveLowRamTier } from '../scripts/recomp/web/mods.mjs';
import { gzipSync } from 'node:zlib';

const root = join(dirname(fileURLToPath(import.meta.url)), '..');
const hostSrc = join(root, 'scripts', 'recomp', 'host', 'src');
const table = join(root, 'scripts', 'recomp', 'host', 'generated', 'shim_table.c');

// entry points the shared fake keeps in both builds (capability gates)
const SHARED = new Set(['wglCreateContext', 'wglDeleteContext', 'wglGetProcAddress',
  'wglGetCurrentDC', 'wglGetCurrentContext', 'wglMakeCurrent', 'wglShareLists',
  'glGetIntegerv', 'glGetString', 'glGetStringi']);

function opengl32Symbols() {
  if (!existsSync(table)) return null;   // generated table not present: nothing to compare
  const t = readFileSync(table, 'utf8');
  const out = new Set();
  for (const m of t.matchAll(/"opengl32\.dll",\s*"([A-Za-z0-9_]+)"/g)) out.add(m[1]);
  return out;
}

test('every opengl32 import has a fake body and a WebGL body', () => {
  const syms = opengl32Symbols();
  if (!syms) return;
  const fake = readFileSync(join(hostSrc, 'host_shims_gl.c'), 'utf8');
  const web = readFileSync(join(hostSrc, 'host_gl_webgl.c'), 'utf8');
  const fakeDefs = new Set([...fake.matchAll(/^void imp_opengl32__(\w+)\(CpuState/gm)].map((m) => m[1]));
  const webDefs = new Set([...web.matchAll(/^GLFN\((\w+)\)|^UMAT\((\w+),/gm)].map((m) => m[1] || m[2]));
  const missingFake = [...syms].filter((s) => !fakeDefs.has(s));
  const missingWeb = [...syms].filter((s) => !SHARED.has(s) && !webDefs.has(s));
  assert.deepEqual(missingFake, [], 'opengl32 imports without a headless body');
  assert.deepEqual(missingWeb, [], 'opengl32 imports without a WebGL body (host_gl_webgl.c)');
});

test('the fake GL bodies are compiled out of the web build', () => {
  const fake = readFileSync(join(hostSrc, 'host_shims_gl.c'), 'utf8');
  const open = fake.indexOf('#ifndef ISAAC_WEB');
  const close = fake.indexOf('#endif /* !ISAAC_WEB */');
  assert.ok(open > 0 && close > open, 'the #ifndef ISAAC_WEB region exists');
  const inside = fake.slice(open, close);
  for (const name of ['glClear', 'glDrawElements', 'glTexImage2D', 'glShaderSource', 'glUseProgram'])
    assert.ok(inside.includes(`imp_opengl32__${name}(`), `${name}: fake body inside the region`);
  const web = readFileSync(join(hostSrc, 'host_gl_webgl.c'), 'utf8');
  assert.ok(web.startsWith('/*') && web.includes('#ifdef ISAAC_WEB') && web.trimEnd().endsWith('#endif /* ISAAC_WEB */'),
    'host_gl_webgl.c is entirely under ISAAC_WEB');
});

test('the web build wires the frame capture and the context', () => {
  const win = readFileSync(join(hostSrc, 'host_shims_win.c'), 'utf8');
  assert.match(win, /imp_gdi32__SwapBuffers[\s\S]{0,200}#ifdef ISAAC_WEB[\s\S]{0,120}isaac_web_present\(\)/,
    'SwapBuffers presents the frame in the web build');
  const gl = readFileSync(join(hostSrc, 'host_shims_gl.c'), 'utf8');
  assert.ok(gl.includes('emscripten_webgl_create_context("#canvas"'), 'wglCreateContext creates the WebGL2 context on #canvas');
  const web = readFileSync(join(hostSrc, 'host_gl_webgl.c'), 'utf8');
  assert.ok(web.includes('Module.isaacPresent'), 'the frame reaches the page through Module.isaacPresent');
  assert.ok(web.includes('isaac_gl_draw_elements(') && web.includes('isaac_gl_vertex_attrib_pointer('),
    'geometry goes through the client-array emulation');
  const page = readFileSync(join(root, 'scripts', 'recomp', 'web', 'boot_web.mjs'), 'utf8');
  for (const s of ['cfg.isaacPresent', 'cfg.isaacLazyRead', '_isaac_fs_seed_lazy', '_isaac_run_main', 'FS.writeFile'])
    assert.ok(page.includes(s), `boot_web.mjs: ${s}`);
  const build = readFileSync(join(root, 'scripts', 'recomp', 'lift', 'build_boot.py'), 'utf8');
  assert.ok(build.includes('-DISAAC_WEB=1') && build.includes('-sENVIRONMENT=web') && build.includes('"-lGL"'),
    'build_boot.py --web defines ISAAC_WEB and links for the browser with GL');
});


// Round 17: the canvas already shows every frame, so the framebuffer readback
// exists only to hand PNGs to the runner. Reading a 960x540 frame back is 2 MB
// through glReadPixels and it stalls the GL pipeline, so the host asks the page
// which frames it actually wants and skips the rest. Measured over 300 frames:
// 52.3 s with every frame read back, 46.6 s with 13 of them.
test('the web backend asks before reading a frame back, and the page answers', () => {
  const gl = readFileSync(join(root, 'scripts', 'recomp', 'host', 'src', 'host_gl_webgl.c'), 'utf8');
  assert.ok(gl.includes('EM_JS(int, isaac_wants_frame_js, (unsigned n)'), 'the host has the question');
  assert.ok(gl.includes('if (typeof Module.isaacWantsFrame !== "function") return 1;'),
    'a page without the hook still gets every frame');
  assert.ok(gl.includes('if (!isaac_wants_frame_js(g_present_count)) return;'),
    'the readback is skipped before glReadPixels, not after');
  const page = readFileSync(join(root, 'scripts', 'recomp', 'web', 'boot_web.mjs'), 'utf8');
  assert.ok(page.includes('cfg.isaacWantsFrame = (n) => {'), 'the page answers');
  assert.ok(page.includes('const frame = { n: wantedFrame || presented, w, h,'),
    'kept frames carry the host frame number, which no longer tracks the capture count');
});

test('a served page is playable from the bare origin: it redirects to the run query, the live page has no 5-frame budget, the type follows the file', () => {
  const r = readFileSync(join(root, 'scripts', 'recomp', 'web', 'run_web.mjs'), 'utf8');
  assert.ok(r.includes("res.writeHead(302, { Location: `/boot_web.html?${qs}`, 'Cache-Control': 'no-store' });"),
    'GET / redirects to the page with the frames budget and ISAAC_YIELD');
  assert.ok(r.includes("'Content-Type': b64 ? 'text/plain' : mime(r.file || rel)"),
    'the content type is the served file\'s, so / is text/html and not a download');
  const w = readFileSync(join(root, 'scripts', 'recomp', 'web', 'boot_web.mjs'), 'utf8');
  assert.ok(w.includes("cfg.ENV.ISAAC_MAX_FRAMES = params.get('frames') || (params.get('ISAAC_YIELD') === '1' ? '100000000' : '5');"),
    'a live page without frames= plays until it is closed');
});

test('round 37: the web GL wrappers answer from the host cache, the present drains errors sparsely, the yield is not a timer', () => {
  const gl = readFileSync(join(hostSrc, 'host_gl_webgl.c'), 'utf8');
  assert.ok(existsSync(join(hostSrc, 'host_gl_cache.c')), 'host_gl_cache.c holds the tables (compiled into every profile by the src glob)');
  assert.ok(gl.includes('if (out && A(0) == GL_RENDERBUFFER && isaac_glc_rb_param(A(1), &v)) { *out = (GLint)v; RET0; }'),
    'glGetRenderbufferParameteriv answers from the storage call');
  assert.ok(gl.includes('if (isaac_glc_fbo_status(A(0), &st)) RETV(st);'), 'glCheckFramebufferStatus is remembered');
  assert.ok(gl.includes('if (isaac_glc_loc_get(A(0), 1, name, &loc)) RETV((uint32_t)loc);'), 'glGetUniformLocation is remembered');
  assert.ok(gl.includes('if (isaac_glc_loc_get(A(0), 0, name, &loc)) RETV((uint32_t)loc);'), 'glGetAttribLocation is remembered');
  for (const feed of ['isaac_glc_rb_storage(A(1), A(2), A(3), 0);', 'isaac_glc_fbo_attach(A(0), A(1), 0, A(3), 0);',
                      'isaac_glc_fbo_attach(A(0), A(1), 1, A(3), (A(2) << 8) ^ A(4));', 'isaac_glc_tex_image(A(0));', 'isaac_glc_loc_flush(prog);',
                      'isaac_glc_tex_bind(A(0), A(1));', 'isaac_glc_tex_active(A(0));'])
    assert.ok(gl.includes(feed), `the cache is fed by ${feed}`);
  assert.ok(gl.includes('if (gl_check_mode() || (g_present_count & 511u) == 1u) {'),
    'the present drains glGetError every 512th frame unless ISAAC_GL_CHECK=1');
  const win = readFileSync(join(hostSrc, 'host_shims_win.c'), 'utf8');
  assert.ok(/if \(isaac_web_yield_enabled\(\)\) \{\s*static double resumed_at;\s*int waited = isaac_yield_js\(/.test(win), 'SwapBuffers yields through isaac_yield_js');
  const yieldStart = win.indexOf('EM_ASYNC_JS(int, isaac_yield_js, (double work), {');
  assert.ok(yieldStart > 0, 'the yield answers whether it waited (round 93), from the work the host measured (round 97)');
  const yieldBody = win.slice(yieldStart, win.indexOf('/* ISAAC_YIELD=1:'));
  assert.ok(!yieldBody.includes('isaacYieldResumed') && !yieldBody.includes('performance.now()'),
    'round 97: the page no longer times the pass itself (that clock counted the frame limiter\'s Sleep as work)');
  assert.ok(yieldBody.includes('var waited = 1;') && /waited = 0;\s*if \(!Module\.isaacYieldChannel\) \{/.test(yieldBody)
    && yieldBody.includes('return waited;'), 'only the MessageChannel yield reports that it did not wait');
  assert.ok(yieldBody.includes('new MessageChannel()') && yieldBody.includes('port2.postMessage(0)'),
    'the yield is a MessageChannel message');
  assert.ok(yieldBody.includes('if (work < 15 && typeof requestAnimationFrame === "function") {'),
    'a frame with spare time waits for the next refresh instead (one game frame per display frame)');
  assert.ok(!/scheduler\.yield\(/.test(yieldBody), 'never scheduler.yield() (its continuation starves the other tasks)');
  assert.ok(!/setTimeout\(resolve, 0\)|emscripten_sleep/.test(yieldBody), 'never a zero timer (the 4 ms clamp)');
  assert.ok(yieldBody.includes('if (typeof document !== "undefined" && document.hidden) {') && yieldBody.includes('setTimeout(resolve, 250)'),
    'a hidden document ticks on a slow timer instead of stalling on requestAnimationFrame');
  assert.ok(yieldBody.includes('var timer = setTimeout(function () {') && yieldBody.includes('requestAnimationFrame(function () { if (done) return; done = true; clearTimeout(timer); resolve(); });'),
    'round 49: the animation-frame wait races a 250 ms timer (a visible page can get no frames: an occluded embedded view)');
  assert.ok(yieldBody.includes('Module.isaacYieldNoRaf = (Module.isaacYieldNoRaf | 0) + 1;'), 'the fallback ticks are counted');
  const bb = readFileSync(join(root, 'scripts', 'recomp', 'lift', 'build_boot.py'), 'utf8');
  assert.ok(bb.includes('"-sJSPI_IMPORTS=emscripten_sleep,__asyncjs__isaac_yield_js,isaac_fs_lazy_pread_js"'), 'the yield import suspends the wasm stack, and so does the window read (round 56)');
});

test('round 93: main\'s in-between render asks the render gate, and a skipped frame keeps its other duties', () => {
  const lp = readFileSync(join(root, 'scripts', 'recomp', 'lift', 'lift_patches.py'), 'utf8');
  const at = lp.indexOf('("0x009312f1",');
  assert.ok(at > 0, 'a block patch at main\'s render call');
  const entry = lp.slice(at, lp.indexOf('MEMW32(ESP, ((uint32_t)0x9312f6u));', lp.indexOf('goto L_009312f6;', at)) + 40);
  assert.ok(entry.includes('MEMW32(ESP, ((uint32_t)0x9312f6u));\\n",'), 'it replaces the push of the return address, before the call');
  assert.ok(/if \(isaac_render_gate\(\)\) \{[^]*?isaac_render_skipped\(s\);[^]*?goto L_009312f6;\r?\n  \}\r?\n  ESP = \(uint32_t\)\(ESP - \(\(uint32_t\)0x4u\)\);\r?\n  MEMW32\(ESP, \(\(uint32_t\)0x9312f6u\)\);/.test(entry),
    'a skip jumps past the call; otherwise the call is pushed as lifted');
  for (const r of ['EBP', 'ESP', 'FS_OFFSET', 'EAX', 'EBX', 'ESI', 'EDI', 'ECX', 'EDX', 'FPUInstructionPointer', 'EIP'])
    assert.ok(entry.includes(`s->${r} = ${r};`) && entry.includes(`${r} = s->${r};`), `${r} is synced around the skipped frame`);
  const rt = readFileSync(join(root, 'scripts', 'recomp', 'lift', 'recomp_rt.h'), 'utf8');
  assert.ok(rt.includes('int  isaac_render_gate(void);') && rt.includes('void isaac_render_skipped(struct CpuState *s);'), 'the lifted C sees both');
  const win = readFileSync(join(hostSrc, 'host_shims_win.c'), 'utf8');
  const skipped = win.slice(win.indexOf('void isaac_render_skipped(CpuState *restrict cpu) {'));
  assert.ok(skipped.indexOf('isaac_audio_pump(cpu)') > 0 && skipped.indexOf('isaac_threads_slice(cpu)') > 0
    && skipped.indexOf('isaac_render_gate_resumed(emscripten_get_now());') > skipped.indexOf('emscripten_sleep((unsigned)(g_rg_wait + 0.5))'),
    'a skipped frame pumps the audio thread and the thread jobs, waits, then marks the resume');
  const swap = win.slice(win.indexOf('void imp_gdi32__SwapBuffers(CpuState *restrict cpu) {'));
  assert.ok(swap.indexOf('isaac_render_gate_presenting(now);') > 0 && swap.indexOf('isaac_render_gate_presenting(now);') < swap.indexOf('int waited = isaac_yield_js('),
    'the present times the render before it yields');
  assert.ok(swap.includes('if (!waited && pace >= 1.0) {'), 'a drawn in-between frame is paced only when its present did not wait for the browser');
  const st = readFileSync(join(root, 'scripts', 'recomp', 'host', 'selftest.c'), 'utf8');
  assert.ok(/int main\(int argc, char \*\*argv\) \{\s*test_render_gate\(\);/.test(st), 'the selftest drives the decision');
});

test('round 94: the footstep\'s 1x1 readback is answered from the previous read and the next one runs behind a fence', () => {
  const gl = readFileSync(join(hostSrc, 'host_gl_webgl.c'), 'utf8');
  const fn = gl.slice(gl.indexOf('GLFN(glReadPixels) {'));
  const body = fn.slice(0, fn.indexOf('\n}') + 2);
  assert.ok(body.includes('if (rp_mode() && A(2) == 1u && A(3) == 1u && A(4) == GL_RGBA && A(5) == GL_UNSIGNED_BYTE && dst) {'),
    'only a 1x1 RGBA unsigned-byte read takes the asynchronous path');
  assert.ok(/rp_harvest\(\);\s*if \(g_rp_have\) \{\s*memcpy\(dst, g_rp_px, 4\);\s*rp_issue\(\(GLint\)A\(0\), \(GLint\)A\(1\)\);/.test(body),
    'with a completed read in hand: answer with it, then start the next');
  assert.ok(/glReadPixels\(\(GLint\)A\(0\), \(GLint\)A\(1\), 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, dst\);\s*memcpy\(g_rp_px, dst, 4\);\s*g_rp_have = 1;/.test(body),
    'with none yet: the one synchronous read, kept as the answer to come');
  assert.ok(body.replace(/\r\n/g, '\n').trimEnd().endsWith('glReadPixels((GLint)A(0), (GLint)A(1), (GLsizei)A(2), (GLsizei)A(3), A(4), A(5), AP(6));\n    RET0;\n}'),
    'any other read is synchronous, as before');
  const issue = gl.slice(gl.indexOf('static void rp_issue(GLint x, GLint y) {'));
  const ib = issue.slice(0, issue.indexOf('\n}'));
  assert.ok(/glBindBuffer\(GL_PIXEL_PACK_BUFFER, g_rp_pbo\[s\]\);\s*\}\s*glReadPixels\(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, \(void \*\)0\);\s*glBindBuffer\(GL_PIXEL_PACK_BUFFER, 0\);\s*g_rp_fence\[s\] = glFenceSync\(GL_SYNC_GPU_COMMANDS_COMPLETE, 0\);/.test(ib),
    'the read goes into a pixel-pack buffer, the binding is restored, and a fence follows it');
  const harvest = gl.slice(gl.indexOf('static void rp_harvest(void) {'));
  const hb = harvest.slice(0, harvest.indexOf('\n}'));
  assert.ok(hb.includes('unsigned s = (g_rp_next + k) % RP_RING;') && hb.includes('GLenum st = glClientWaitSync(g_rp_fence[s], 0, 0);'),
    'completed reads are collected oldest first without waiting, so the newest wins');
  assert.ok(/glGetBufferSubData\(GL_PIXEL_PACK_BUFFER, 0, 4, g_rp_px\);\s*glBindBuffer\(GL_PIXEL_PACK_BUFFER, 0\);/.test(hb), 'and copied out of the buffer');
  assert.ok(gl.includes('v = (s && *s && *s != \'0\') ? 0 : (c && *c && *c != \'0\') ? 2 : 1;'), 'ISAAC_READPIXELS_SYNC=1 restores the synchronous read');
});

test('round 40: the module is served cacheably and instantiated from the fetch itself, so V8 keeps its optimised code across visits', () => {
  const r = readFileSync(join(root, 'scripts', 'recomp', 'web', 'run_web.mjs'), 'utf8');
  assert.ok(r.includes("const whole = r.file && !u.searchParams.has('off') && !b64;"), 'whole files get a validator');
  assert.ok(r.includes("'Cache-Control': whole ? 'no-cache' : 'no-store' };"), 'whole files are no-cache (revalidate), slices stay no-store');
  assert.ok(r.includes("if (req.headers['if-none-match'] === etag) { res.writeHead(304,"), 'a matching validator answers 304');
  const p = readFileSync(join(root, 'scripts', 'recomp', 'web', 'play.mjs'), 'utf8');
  assert.ok(p.includes('await WebAssembly.instantiateStreaming(res, info);'), 'the shipping page streams the fetch Response itself');
  assert.ok(!p.includes('new Response(counted'), 'no synthetic Response (it has no cache entry for the code cache)');
  assert.ok(p.includes('const counted = res.clone().body.getReader();'), 'the progress bar reads a clone');
  for (const d of ['drive_perf.mjs', 'profile_play.mjs']) {
    const s = readFileSync(join(root, 'scripts', 'recomp', 'web', d), 'utf8');
    assert.ok(s.includes('chromium.launchPersistentContext(PROFILE_DIR,'), `${d} can measure a warm start (profile_dir=)`);
  }
});

test('round 41: a fetched archive window is detached right after the copy, so the GC never has to catch up with a level load', () => {
  const b = readFileSync(join(root, 'scripts', 'recomp', 'web', 'boot_web.mjs'), 'utf8');
  assert.ok(b.includes("if (b && typeof b.transfer === 'function' && !b.detached) b.transfer(0);"), 'transfer(0) frees the backing store at once (guarded for older browsers)');
  assert.ok(/m\.HEAPU8\.set\(bytes, dst\);[\s\S]{0,400}dropBody\(bytes\);[\s\S]{0,400}return n;/.test(b), 'the window is copied, then dropped, and the count returned is the saved one');
  assert.ok(/lazyBytes \+= len;[^\n]*\n\s*dropBody\(bytes\);/.test(b), 'a whole-file lazy read drops its body too');
});

test('round 44: redundant GL state calls are skipped in the web wrappers, and deletions clear the mirrors', () => {
  const gl = readFileSync(join(hostSrc, 'host_gl_webgl.c'), 'utf8');
  assert.ok(gl.includes('if (gls_prog_ok && gls_prog == A(0)) { ++gls_skip_prog; RET0; }'), 'glUseProgram of the current program is skipped');
  assert.ok(gl.includes('if (gls_unit_ok && gls_unit == A(0)) { ++gls_skip_unit; RET0; }'), 'glActiveTexture of the active unit is skipped');
  assert.ok(gl.includes("if (slot && *slot == A(1) + 1u) { ++gls_skip_tex; RET0; }"), 'glBindTexture of the bound texture (per unit and target) is skipped');
  assert.ok(gl.includes('gls_blend[2] == A(2) && gls_blend[3] == A(3)) { ++gls_skip_blend; RET0; }'), 'an identical blend function is skipped');
  assert.ok(gl.includes('gls_vp[2] == A(2) && gls_vp[3] == A(3)) { ++gls_skip_vp; RET0; }'), 'an identical viewport is skipped');
  assert.ok(gl.includes('if (gls_prog_ok && gls_prog == A(0)) gls_prog_ok = 0; glDeleteProgram(A(0));'), 'deleting the current program forgets it');
  assert.ok(gl.includes('if (gls_tex2d[u] == names[i] + 1u) gls_tex2d[u] = 0;'), 'deleting a bound texture forgets the binding');
  assert.ok(/isaac_glc_tex_active\(A\(0\)\);\s*if \(gls_unit_ok/.test(gl) && /isaac_glc_tex_bind\(A\(0\), A\(1\)\);\s*\{/.test(gl),
    'the framebuffer memo is told about the unit and the binding even when the call is skipped');
  assert.ok(gl.includes('redundant state calls skipped: useProgram %u, activeTexture %u, bindTexture %u, blend %u, viewport %u'), 'the census');
});

test('round 48: redundant attribute enables and uniform re-sends are skipped; a link or delete forgets the program', () => {
  const gl = readFileSync(join(hostSrc, 'host_gl_webgl.c'), 'utf8');
  assert.ok(gl.includes('if (gls_attrib_known[A(0)] && gls_attrib_on[A(0)]) { ++gls_skip_attrib; RET0; }'), 'an enable of an enabled attribute is skipped');
  assert.ok(gl.includes('if (gls_attrib_known[A(0)] && !gls_attrib_on[A(0)]) { ++gls_skip_attrib; RET0; }'), 'a disable of a disabled one too');
  assert.ok(gl.includes('glu_same((GLint)A(0), (uint8_t)(A(2) ? 7 : 6), AP(3), 16)'), 'a matrix already held by the program is not re-sent');
  assert.ok(gl.includes('glu_same((GLint)A(0), 2, &v, 1)'), 'nor a sampler unit');
  assert.ok(gl.includes('if (!gls_prog_ok || n > 16u) return 0;'), 'no current program: forwarded (GL reports it)');
  assert.ok(/glu_forget\(prog\);[^\n]*\n\s*glLinkProgram\(prog\);/.test(gl) && gl.includes('glu_forget(A(0)); if (gls_prog_ok && gls_prog == A(0)) gls_prog_ok = 0; glDeleteProgram(A(0));'),
    'a link resets the uniforms, a delete frees the name: both forget');
  assert.ok(gl.includes('attrib enables %u, uniforms %u'), 'the census');
});

test('round 49: the edge suite hides the tab for as long as asked and continues the same run after a reload', () => {
  const drv = readFileSync(join(root, 'scripts', 'recomp', 'web', 'drive_edges.mjs'), 'utf8');
  assert.ok(drv.includes("const HIDDEN_S = Number(opt.hidden_s || '8');"), 'hidden_s= sets the hidden period');
  assert.ok(drv.includes("'continue after the reload resumes the same run'"), 'the same-run check');
  assert.ok(drv.includes('/RNG Start Seed: .*\\[(Continue|New), \\d+\\]/'), 'a continue is told from a new run by the seed line');
  assert.ok(drv.includes("sa[2] === 'Continue' && sa[1] === sb[1]"), 'the seed must match the run before the reload');
  assert.ok(drv.includes("'the continued run plays at full rate'"), 'and the continued run is measured');
  assert.ok(drv.includes('window.requestAnimationFrame = () => 0;') && drv.includes("'no animation frames: the game ticks on the fallback timer instead of stalling'"),
    'check 5 forges a visible page with no animation frames');
  const play = readFileSync(join(root, 'scripts', 'recomp', 'web', 'play.mjs'), 'utf8');
  assert.ok(play.includes('no animation frames (${nrDelta} timer tick(s) this second: occluded?)'), 'the shipping status line names the fallback');
});


function liveInputPage() {
  const source = readFileSync(join(root, 'scripts', 'recomp', 'web', 'boot_web.mjs'), 'utf8');
  function eventTarget() {
    const listeners = new Map();
    return {
      addEventListener(type, listener, options = false) {
        if (!listeners.has(type)) listeners.set(type, []);
        listeners.get(type).push({ listener, capture: options === true || !!options.capture });
      },
      dispatch(type, event = {}, capture = null) {
        for (const entry of listeners.get(type) || []) {
          if (capture === null || entry.capture === capture) entry.listener(event);
        }
      },
    };
  }
  let rect = { left: 10, top: 20, width: 960, height: 540 }, rectReads = 0;
  const window = eventTarget();
  const canvas = {
    ...eventTarget(),
    width: 960,
    height: 540,
    focus() {},
    getBoundingClientRect() { rectReads += 1; return rect; },
  };
  const saves = { open: false };
  const document = {
    ...eventTarget(), hidden: false,
    getElementById(id) { return id === 'canvas' ? canvas : id === 'saves' ? saves : null; },
  };
  const cfg = {}, m = { HEAP32: new Int32Array(4) };
  new Script(source.slice(source.indexOf('const KEYS = {'), source.indexOf('\nlet m;')))
    .runInNewContext({ window, document, cfg, m, params: new URLSearchParams(''), log() {} });
  return {
    window, document, canvas, saves,
    get rectReads() { return rectReads; },
    setRect(next) { rect = next; },
    inject: window.isaacInjectKey,
    key(code, down, target = canvas) {
      const event = {
        code, target, repeat: false, defaultPrevented: false, stopped: false,
        preventDefault() { this.defaultPrevented = true; },
        stopPropagation() { this.stopped = true; },
      };
      const type = down ? 'keydown' : 'keyup';
      window.dispatch(type, event, true);
      if (!event.stopped) target.dispatch?.(type, event);
      if (!event.stopped) window.dispatch(type, event, false);
    },
    drain() {
      const records = [];
      while (cfg.isaacInputPoll(0, 0)) {
        records.push(Array.from(m.HEAP32));
        assert.ok(records.length < 100, 'the native queue must drain');
      }
      return records;
    },
  };
}

test('live input: touch and physical holds survive either owner releasing first', () => {
  for (const first of ['touch', 'physical']) {
    const page = liveInputPage();
    page.key('KeyW', true);
    page.inject('w', true, 'touch');
    assert.deepEqual(page.drain(), [[1, 0x57, 0x11, 1]]);
    if (first === 'touch') page.inject('w', false, 'touch');
    else page.key('KeyW', false);
    assert.deepEqual(page.drain(), [], `${first} cannot release the other owner's hold`);
    if (first === 'touch') page.key('KeyW', false);
    else page.inject('w', false, 'touch');
    assert.deepEqual(page.drain(), [[1, 0x57, 0x11, 0]]);
  }
});

test('live input: injected owners are independent and duplicate downs are idempotent', () => {
  const page = liveInputPage();
  page.inject('space', true, 'first');
  page.inject('space', true, 'first');
  page.inject('space', true, 'second');
  assert.deepEqual(page.drain(), [[1, 0x20, 0x39, 1]]);
  page.inject('space', false, 'first');
  assert.deepEqual(page.drain(), []);
  page.inject('space', false, 'second');
  assert.deepEqual(page.drain(), [[1, 0x20, 0x39, 0]]);
  page.inject('space', false, 'first');
  assert.deepEqual(page.drain(), []);
});

test('live input: left and right Control own separate physical holds', () => {
  const page = liveInputPage();
  page.key('ControlLeft', true);
  page.key('ControlRight', true);
  assert.deepEqual(page.drain(), [[1, 0x11, 0x1D, 1]]);
  page.key('ControlLeft', false);
  assert.deepEqual(page.drain(), []);
  page.key('ControlRight', false);
  assert.deepEqual(page.drain(), [[1, 0x11, 0x1D, 0]]);
});

test('live input: a newly opened paper menu cannot swallow touch or physical releases', () => {
  const page = liveInputPage();
  page.inject('up', true, 'touch');
  page.key('KeyW', true);
  assert.deepEqual(page.drain(), [[1, 0x26, 0x148, 1], [1, 0x57, 0x11, 1]]);
  page.window.isaacKeyCapture = () => true;
  page.inject('up', false, 'touch');
  page.key('KeyW', false);
  assert.deepEqual(page.drain(), [[1, 0x26, 0x148, 0], [1, 0x57, 0x11, 0]]);
});

test('live input: a touch press consumed by a paper menu has no native release', () => {
  const page = liveInputPage();
  let menuOpen = true;
  page.window.isaacKeyCapture = () => menuOpen;
  page.inject('enter', true, 'touch');
  assert.deepEqual(page.drain(), []);
  menuOpen = false;
  page.inject('enter', false, 'touch');
  assert.deepEqual(page.drain(), []);
});

test('live input: two-argument injected confirmation bypasses paper menu capture', () => {
  const page = liveInputPage();
  page.window.isaacKeyCapture = () => true;
  page.inject('ENTER', true);
  page.inject('ENTER', false);
  assert.deepEqual(page.drain(), [[1, 0x0D, 0x1C, 1], [1, 0x0D, 0x1C, 0]]);
});

test('live input: typing and a focused dialog suppress downs but release existing physical holds', () => {
  const page = liveInputPage();
  const input = {
    closest(selector) { return selector.split(',').map((part) => part.trim()).includes('input') ? this : null; },
    dispatch(type, event) { event.stopPropagation(); },
  };
  page.key('KeyW', true);
  assert.deepEqual(page.drain(), [[1, 0x57, 0x11, 1]]);
  // An ordinary input lets keydown bubble; its dialog stops keyup at the target.
  page.key('KeyA', true, { closest: input.closest });
  page.key('KeyW', false, input);
  assert.deepEqual(page.drain(), [[1, 0x57, 0x11, 0]]);
  page.key('KeyW', true);
  assert.deepEqual(page.drain(), [[1, 0x57, 0x11, 1]]);
  page.saves.open = true;
  page.key('KeyA', true);
  page.key('KeyW', false);
  assert.deepEqual(page.drain(), [[1, 0x57, 0x11, 0]]);
});

test('live input: blur and hidden release only physical owners', () => {
  for (const lifecycle of ['blur', 'hidden']) {
    const page = liveInputPage();
    page.key('KeyW', true);
    page.inject('w', true, 'touch');
    page.key('KeyA', true);
    assert.deepEqual(page.drain(), [[1, 0x57, 0x11, 1], [1, 0x41, 0x1E, 1]]);
    if (lifecycle === 'blur') page.window.dispatch('blur');
    else {
      page.document.dispatch('visibilitychange');
      assert.deepEqual(page.drain(), [], 'a visible document keeps physical holds');
      page.document.hidden = true;
      page.document.dispatch('visibilitychange');
    }
    assert.deepEqual(page.drain(), [[1, 0x41, 0x1E, 0]], lifecycle);
    page.inject('w', false, 'touch');
    assert.deepEqual(page.drain(), [[1, 0x57, 0x11, 0]], lifecycle);
  }
});

test('round 53: draws in the standard quad pattern take one static index buffer, no upload', () => {
  const ca = readFileSync(join(root, 'scripts', 'recomp', 'host', 'src', 'host_gl_clientarrays.c'), 'utf8');
  assert.ok(ca.includes('scan_indices(indices_va, count, type, quad_mode(), &quad, &ok)')
    && ca.includes('int qready = quad && quad_ibo_ready(type, v0 / 4u + (uint32_t)count / 6u);'), 'a quad block takes the static buffer when it reaches far enough');
  assert.ok(ca.indexOf('if (qready) {') > 0 && ca.indexOf('if (qready) {') < ca.indexOf('iat = ring_put(GL_ELEMENT_ARRAY_BUFFER'), 'the quad path comes before the ring');
  assert.ok(ca.includes('glDrawElements(mode, count, type, (const void *)(uintptr_t)((v0 / 4u) * 6u * type_size(type)));'),
    'drawn from quad v0/4 of the static buffer (round 107: 0 unless the pointers stayed still)');
  assert.ok(ca.includes('if (g_bound_ibo != g_iring.buf) { glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_iring.buf); g_bound_ibo = g_iring.buf; }'), 'a reused ring block rebinds the ring after a quad draw');
  assert.ok(ca.includes('getenv("ISAAC_GL_QUAD_IBO")'), 'ISAAC_GL_QUAD_IBO=0 is the A/B');
  assert.ok(ca.includes('%u draws on the static quad index buffer (pattern %u %u %u %u %u %u), %u index blocks not the pattern'), 'the census');
});

test('the node runner serves every module the pipeline imports', () => {
  // round 74 gave boot_web.mjs a sibling and the runner answered 404 for it: an
  // ES import that 404s is a module graph that never resolves, so window.isaacDone
  // was never set and every run sat on its 20-minute timeout with an empty log.
  // Served by shape now, and this is the pin that says so.
  const runner = readFileSync(join(root, 'scripts', 'recomp', 'web', 'run_web.mjs'), 'utf8');
  assert.ok(runner.includes("if (/^\\/[A-Za-z0-9_.-]+\\.mjs$/.test(rel)) return { file: join(HERE, rel.slice(1)) };"),
    'a page module is served by shape, not by name');
  // and the shape covers what is actually imported, transitively
  const web = join(root, 'scripts', 'recomp', 'web');
  const seen = new Set(['boot_web.mjs']);
  const queue = ['boot_web.mjs'];
  while (queue.length) {
    const f = queue.shift();
    const src = readFileSync(join(web, f), 'utf8');
    for (const m of src.matchAll(/from '\.\/([A-Za-z0-9_.-]+\.mjs)'/g)) {
      const dep = m[1];
      if (dep === 'boot.mjs') continue;              // the build output, served from BOOT
      assert.match(dep, /^[A-Za-z0-9_.-]+\.mjs$/, `${dep} would not match the runner's rule`);
      assert.ok(existsSync(join(web, dep)), `${f} imports ${dep}, which is not beside it`);
      if (!seen.has(dep)) { seen.add(dep); queue.push(dep); }
    }
  }
  assert.ok(seen.has('mods.mjs') && seen.has('zip.mjs'), 'and it does reach the round-74 modules');
});

test('round 59: the saves round trip is driven on the shipping page, and the menu says what it does', () => {
  const d = readFileSync(join(root, 'scripts', 'recomp', 'web', 'drive_saves.mjs'), 'utf8');
  assert.ok(d.includes("page.on('filechooser', (fc) => {") && d.includes('const nextChooser = (ms) =>'), 'one file-chooser listener for the whole drive, a queue behind it (the reloads in between)');
  assert.ok(d.includes("const keyOf = (n) => SAVE_DIR + `persistentgamedata${n}.dat`;") && d.includes('const lookalikes = (all, n) =>'), 'a file is found by the exact key the page writes; the engine\'s save_backups copies are named, not counted');
  assert.ok(d.includes("check(imported.length === 1 && same(imported[0].bytes, before[0].bytes)") && d.includes('a bare .dat imports into file 3 under this file'), 'the import is checked before the page reloads itself, and a bare .dat goes in too');
  const m = readFileSync(join(root, 'scripts', 'recomp', 'web', 'menu_overlay.mjs'), 'utf8');
  assert.ok(m.includes("log(`[menu] ${label} for file ${state.slot + 1}`);") && m.includes("log(`[menu] ${state.message}`);") && m.includes('message: () => state.message,'), 'the menu logs the choice and its outcome, and exposes the message');
  const pl = readFileSync(join(root, 'scripts', 'recomp', 'web', 'play.mjs'), 'utf8');
  assert.ok(pl.includes("console.log('[menu] the file chooser was asked for');"), 'the import logs the chooser call');
});

const saveDst = 'c:/isaac/rep+persistentgamedata1.dat', saveTmp = saveDst + '.tmp';
const saveBak = '__backup__:' + saveDst;
const saveBytes = tag => new TextEncoder().encode('ISAACNGSAVE09R  ' + tag);

// Stage writes privately until completion. A quota error at commit discards
// the entire transaction, including any deletes issued after the puts.
function saveHarness() {
  const files = new Map(), transactions = [], storage = new Map(), logs = [];
  const db = {
    transaction(name, mode) {
      assert.equal(name, 'files');
      assert.equal(mode, 'readwrite');
      const staged = new Map(files), ops = [];
      transactions.push(ops);
      const store = {
        get(key) {
          ops.push(['get', key]);
          const req = { result: staged.get(key) };
          queueMicrotask(() => req.onsuccess());
          return req;
        },
        put(value, key) { ops.push(['put', key]); staged.set(key, structuredClone(value)); },
        delete(key) {
          if (db.failDelete) throw new DOMException('cannot queue delete', 'InvalidStateError');
          ops.push(['delete', key]);
          staged.delete(key);
        },
      };
      const tx = {
        objectStore(key) { assert.equal(key, name); return store; },
        abort() { tx.error = new DOMException('cancelled', 'AbortError'); },
      };
      setImmediate(() => {
        if (db.quota) tx.error = new DOMException('disk full', 'QuotaExceededError');
        if (tx.error) { tx.onabort(); return; }
        files.clear();
        for (const [key, value] of staged) files.set(key, value);
        tx.oncomplete();
      });
      return tx;
    },
  };
  const boot = readFileSync(join(root, 'scripts/recomp/web/boot_web.mjs'), 'utf8');
  const code = boot.slice(boot.indexOf('const persistOn ='), boot.indexOf('let preads ='));
  const window = {}, cfg = {}, heap = new Uint8Array(128);
  new Script(code + '\nsaveDb = db;').runInNewContext({
    db, window, cfg, m: { HEAPU8: heap }, params: new URLSearchParams(), underMods: () => false,
    Uint8Array, ArrayBuffer, btoa, atob, log: s => logs.push(s),
    localStorage: {
      getItem: k => storage.get(k), setItem: (k, v) => storage.set(k, v), removeItem: k => storage.delete(k),
    },
  });
  return { window, cfg, heap, db, files, transactions, storage, logs, flush: window.isaacSaveGuard.flushSaves };
}

test('save writes and renames synchronously refuse invalid or truncated data without touching storage', () => {
  const { window: w, cfg, files, transactions, storage, logs } = saveHarness();
  const old = { bytes: saveBytes('old') }, tmp = { bytes: saveBytes('tmp') };
  files.set(saveDst, old);
  files.set(saveTmp, tmp);
  for (const bad of [null, new Uint8Array(), saveBytes('short').subarray(0, 15), new Uint8Array(32)]) {
    assert.equal(w.isaacPersist(saveDst, bad), false);
    assert.equal(w.isaacPersistRename(saveTmp, saveDst, bad), false);
  }
  assert.equal(w.isaacPersist('', tmp.bytes), false);
  assert.equal(w.isaacPersistRename('', saveDst, tmp.bytes), false);
  assert.equal(cfg.isaacPersist(saveDst, '', 0, 32), false);
  assert.equal(logs.filter(line => line.includes('REFUSED')).length, 11);
  assert.equal(transactions.length + storage.size + w.isaacSaveStats().pending, 0);
  assert.equal(files.get(saveDst), old);
  assert.equal(files.get(saveTmp), tmp);
});

test('save rename commits a backup, replacement and source delete in a single transaction', async () => {
  const { window: w, files, transactions, flush } = saveHarness();
  const old = saveBytes('old'), next = saveBytes('new');
  files.set(saveDst, { src: 'old-path', bytes: old });
  files.set(saveTmp, { bytes: next.slice() });
  assert.equal(w.isaacPersistRename(saveTmp, saveDst, next), true);
  next.fill(0);
  assert.equal(await flush(), true);
  assert.deepEqual(transactions, [[['get', saveDst], ['put', saveBak], ['put', saveDst], ['delete', saveTmp]]]);
  assert.deepEqual(files.get(saveBak), { src: 'old-path', bytes: old });
  assert.deepEqual(files.get(saveDst).bytes, saveBytes('new'));
  assert.equal(files.has(saveTmp), false);
  assert.deepEqual(w.isaacSaveGuard.readSaveMirrors()[0].bytes, saveBytes('new'));
  assert.equal(w.isaacSaveStats().pending, 0);
});

test('save rename quota abort preserves both files, the previous backup and recoverable pending bytes', async () => {
  const { window: w, db, files, transactions, flush } = saveHarness();
  const next = saveBytes('new');
  files.set(saveTmp, { bytes: next });
  files.set(saveDst, { bytes: saveBytes('old') });
  files.set(saveBak, { bytes: saveBytes('older') });
  const before = structuredClone(files);
  db.quota = true;
  assert.equal(w.isaacPersistRename(saveTmp, saveDst, next), true);
  assert.equal(await flush(), false);
  assert.equal(transactions.length, 1);
  assert.deepEqual(files, before);
  assert.equal(w.isaacSaveStats().pending, 1);
  assert.match(w.isaacSaveStats().error, /QuotaExceededError/);
  assert.deepEqual(w.isaacSaveGuard.readSaveMirrors()[0].bytes, next);
  assert.equal(w.isaacSaveGuard.readSaveMirrors()[0].pending, true);
  db.quota = false;
  db.failDelete = true;
  assert.equal(await flush(), false);
  assert.match(w.isaacSaveStats().error, /InvalidStateError/);
  await new Promise(setImmediate); // expose a partial commit even if flush returned early
  assert.deepEqual(files, before, 'a synchronous exception after both puts must abort the transaction');
  db.failDelete = false;
  assert.equal(await flush(), true);
  assert.equal(files.has(saveTmp), false);
  assert.deepEqual(files.get(saveDst).bytes, next);
  assert.deepEqual(files.get(saveBak).bytes, before.get(saveDst).bytes);
  assert.equal(w.isaacSaveStats().pending, 0);
  assert.equal(w.isaacSaveStats().error, null);
  assert.equal(w.isaacSaveGuard.readSaveMirrors()[0].pending, false);
});

test('save flush drains queued writes, renames and deletes in order across an aborted write', async () => {
  const { window: w, cfg, heap, db, files, transactions, storage, flush } = saveHarness();
  const first = saveBytes('first'), second = saveBytes('second');
  heap.set(first);
  db.quota = true;
  assert.equal(cfg.isaacPersist(saveDst, '', 0, first.length), true);
  heap.fill(0);
  assert.equal(w.isaacPersist(saveTmp, second), true);
  assert.equal(w.isaacPersistRename(saveTmp, saveDst, second), true);
  assert.equal(w.isaacPersistDelete(saveDst), true);
  assert.equal(await flush(), false);
  assert.equal(transactions.length, 1);
  assert.equal(w.isaacSaveStats().pending, 4);
  assert.deepEqual(w.isaacSaveGuard.readSaveMirrors()[0].bytes, second);
  db.quota = false;
  assert.equal(await flush(), true);
  assert.deepEqual(transactions.slice(1).map(ops => ops.at(-1)), [
    ['put', saveDst], ['put', saveTmp], ['delete', saveTmp], ['delete', saveBak],
  ]);
  assert.equal(files.size + storage.size + w.isaacSaveStats().pending, 0);
});

test('round 60: after the boot the reader Worker drops what it fetched ahead and keeps a small read-ahead', () => {
  const b = readFileSync(join(root, 'scripts', 'recomp', 'web', 'boot_web.mjs'), 'utf8');
  assert.ok(b.includes('const READER_PLAY_BUDGET = 8 << 20, READER_CLEAR_FRAME = 600;'), 'the play budget and the frame');
  assert.ok(b.includes("if (n === READER_CLEAR_FRAME && reader) { reader.postMessage({ clear: true, budget: READER_PLAY_BUDGET }); trailJobs = null; }"), 'the page tells the Worker at frame 600, including a menu-only visit with the run trail armed');
  assert.ok(b.includes("reader.postMessage({ clear: true, budget: READER_PLAY_BUDGET + bytes });"), 'the run\'s trail clears the boot\'s leftovers and keeps room for its own windows');
  assert.ok(b.includes("cache.clear(); held = inflightBytes; budget = d.budget; jobs = []; ji = 0;") && b.includes('retiring = true; retireIdle();') && b.includes('if (!entry.want) cancelSpeculation(k, entry)'), 'the Worker drops its cache and the trail, keeps what is in flight, takes the new budget, and retires its decode helpers (round 96)');
});

test('round 60: a large texture upload goes in bands, so the GL transfer chunk never grows past 4 MB', () => {
  const g = readFileSync(join(root, 'scripts', 'recomp', 'host', 'src', 'host_gl_webgl.c'), 'utf8');
  assert.ok(g.includes('#define TEX_BAND_BYTES (4u << 20)') && g.includes('getenv("ISAAC_GL_TEX_BAND")'), 'the band size and the A/B switch');
  // round 97 moved the bands into tex_upload(), shared by glTexImage2D and a lazy texture's first use
  const up = g.slice(g.indexOf('static void tex_upload('), g.indexOf('/* the 2D texture bound on the active unit'));
  assert.ok(up.includes('glTexImage2D(target, (GLint)level, (GLint)ifmt, (GLsizei)w, (GLsizei)h, (GLint)border, format, type, NULL);')
    && up.includes('glTexSubImage2D(target, (GLint)level, 0, (GLint)y, (GLsizei)w, (GLsizei)n, format, type, px + (size_t)y * row);'), 'a null allocation, then rows');
  assert.ok(up.includes('uint32_t row = (w * bpp + 3u) & ~3u;'), 'rows at the default unpack alignment');
  assert.ok(/GLFN\(glTexImage2D\) \{[^]*?tex_upload\(A\(0\), A\(1\), A\(2\), /.test(g), 'glTexImage2D uploads through it');
  assert.ok(g.includes('texture uploads: %u, %u of them in bands of %u MB (%u bands)%s'), 'the census line');
  const b = readFileSync(join(root, 'scripts', 'recomp', 'web', 'boot_web.mjs'), 'utf8');
  assert.ok(b.includes("dropBody(blob);                                           // round 60: this frame lives as long as main() does"), 'the placed image\'s bytes are dropped');
  const d = readFileSync(join(root, 'scripts', 'recomp', 'web', 'drive_memory.mjs'), 'utf8');
  assert.ok(d.includes("await cdp.send('HeapProfiler.collectGarbage')") && d.includes('window.__texUploads = T;'), 'the memory driver collects garbage before its reading and counts the uploads');
});

function readerWorkerSource() {
  // Cook the template exactly as the page does before evaluating the worker.
  const b = readFileSync(join(root, 'scripts', 'recomp', 'web', 'boot_web.mjs'), 'utf8');
  const open = b.indexOf('`', b.indexOf('const READER_WORKER'));
  let end = -1, depth = 0;
  for (let i = open + 1; i < b.length; i++) {
    const c = b[i];
    if (c === '\\') { i++; continue; }
    if (depth === 0 && c === '`') { end = i; break; }
    if (c === '$' && b[i + 1] === '{') { depth++; i++; continue; }
    if (depth > 0 && c === '}') depth--;
  }
  assert.ok(end > open, 'the template closes');
  const raw = b.slice(open + 1, end);

  return new Function('return `' + raw + '`')();
}

function deferredReaderWorker() {
  const requests = [], messages = [], downloads = [], timers = [];
  let complete;
  const completed = new Promise((resolve) => { complete = resolve; });
  const worker = {
    Blob, Response, DecompressionStream,
    fetch(url, init) {
      return new Promise((resolve) => requests.push({ url, init, resolve }));
    },
    setTimeout(callback) { timers.push(callback); },
    postMessage(message) {
      if (message.download) downloads.push({ ...message.download });
      else { messages.push(message); complete(message); }
    },
  };
  new Script(readerWorkerSource()).runInNewContext(worker);
  return { worker, requests, messages, downloads, timers, completed };
}

test('reader scheduler: configured parallel cap bounds a demand and ahead burst', async () => {
  const { worker, requests, messages } = deferredReaderWorker();
  worker.onmessage({ data: { jobs: [], budget: 1024, parallel: 2 } });
  worker.onmessage({ data: {
    want: 1, key: 'demand', url: '/demand', len: 16,
    ahead: [1, 2, 3, 4].map((i) => ['ahead' + i, '/ahead' + i, 16]),
  } });

  assert.deepEqual(requests.map(({ url }) => url), ['/demand', '/ahead1'],
    'the demand uses one slot and only one speculative fetch fits');
  assert.deepEqual(messages, [], 'fetches stay pending until explicitly resolved');
  const demandBytes = Uint8Array.from({ length: 16 }, (_, i) => i);
  const aheadBytes = Uint8Array.from({ length: 16 }, (_, i) => i + 32);
  requests[0].resolve({ ok: true, status: 200, arrayBuffer: async () => demandBytes.buffer });
  requests[1].resolve({ ok: true, status: 200, arrayBuffer: async () => aheadBytes.buffer });
  await new Promise(setImmediate);

  assert.equal(messages.length, 1);
  assert.equal(messages[0].want, 1);
  assert.equal(messages[0].hit, false);
  assert.deepEqual(new Uint8Array(messages[0].buf), demandBytes);
  worker.onmessage({ data: { want: 2, key: 'ahead1', url: '/ahead1', len: 16 } });
  assert.equal(messages.length, 2);
  assert.equal(messages[1].want, 2);
  assert.equal(messages[1].hit, true);
  assert.deepEqual(new Uint8Array(messages[1].buf), aheadBytes);
  assert.deepEqual(requests.map(({ url }) => url), ['/demand', '/ahead1'],
    'the admitted speculative fetch supplies the later demand from cache');
});

test('reader scheduler: demand starts with all speculative slots occupied', async () => {
  const { worker, requests, messages } = deferredReaderWorker();
  worker.onmessage({ data: {
    jobs: [['trail1', '/trail1', 16], ['trail2', '/trail2', 16]],
    budget: 1024, parallel: 2,
  } });
  assert.deepEqual(requests.map(({ url }) => url), ['/trail1', '/trail2']);
  worker.onmessage({ data: {
    want: 1, key: 'demand', url: '/demand', len: 16,
    ahead: [['ahead', '/ahead', 16]],
  } });
  assert.deepEqual(requests.map(({ url }) => url), ['/trail1', '/trail2', '/demand'],
    'demand bypasses the occupied slots, but additional speculation does not');

  const bytes = Uint8Array.from({ length: 16 }, (_, i) => 255 - i);
  requests[2].resolve({ ok: true, status: 200, arrayBuffer: async () => bytes.buffer });
  await new Promise(setImmediate);
  assert.equal(messages.length, 1, 'demand finishes while both speculative fetches remain pending');
  assert.equal(messages[0].want, 1);
  assert.equal(messages[0].hit, false);
  assert.deepEqual(new Uint8Array(messages[0].buf), bytes);

  for (const request of requests.slice(0, 2)) {
    request.resolve({ ok: true, status: 200, arrayBuffer: async () => new ArrayBuffer(16) });
  }
  await new Promise(setImmediate);
});

test('reader downloads: compressed ranges count stored bytes, not decoded output', async () => {
  const { worker, requests, messages, downloads, completed } = deferredReaderWorker();
  const plain = Uint8Array.from({ length: 32 }, (_, i) => i * 3);
  const packed = gzipSync(plain);
  const key = Uint8Array.from({ length: 256 }, (_, i) => 255 - i);
  const stored = Uint8Array.from(packed, (byte, i) => byte ^ key[(256 + i) & 255] ^ (((256 + i) >> 8) & 255));
  const url = 'https://assets.example/stream.bin?v=immutable&w=8';
  const windowUrl = url + '#w=8-' + (8 + stored.length - 1) + '@256!1*2-4';
  worker.onmessage({ data: { xorKey: key } });
  worker.onmessage({ data: { jobs: [['window', windowUrl, 4]], budget: 1024, parallel: 2 } });
  assert.deepEqual(requests.map(({ url }) => url), [url]);
  assert.equal(requests[0].init.headers.Range, 'bytes=8-' + (8 + stored.length - 1));
  assert.deepEqual(downloads, []);
  requests[0].resolve(new Response(stored, {
    status: 206, headers: { 'content-range': 'bytes 8-' + (8 + stored.length - 1) + '/128' },
  }));
  // Attach demand while decompression is in flight.
  worker.onmessage({ data: { want: 1, key: 'window', url: windowUrl, len: 4 } });
  await completed;
  assert.deepEqual(downloads, [{ url, from: 8, to: 8 + stored.length }]);
  assert.deepEqual(Array.from(new Uint8Array(messages[0].buf)), Array.from(plain.slice(2, 6)));
});

test('reader downloads: completed speculative response is not counted again on cached demand', async () => {
  const { worker, requests, messages, downloads } = deferredReaderWorker();
  const bytes = Uint8Array.from([9, 7, 5, 3]);
  const url = 'https://assets.example/stream.bin?v=immutable&w=20';
  const rangeUrl = url + '#r=20-23!32';
  worker.onmessage({ data: { jobs: [['cached', rangeUrl, 4]], budget: 1024, parallel: 2 } });
  requests[0].resolve(new Response(bytes, { status: 206, headers: { 'content-range': 'bytes 20-23/32' } }));
  await new Promise(setImmediate);
  assert.deepEqual(messages, [], 'background download has no waiting engine read');
  assert.deepEqual(downloads, [{ url, from: 20, to: 24 }]);
  worker.onmessage({ data: { want: 1, key: 'cached', url: rangeUrl, len: 4 } });
  assert.equal(requests.length, 1);
  assert.deepEqual(downloads, [{ url, from: 20, to: 24 }]);
  assert.equal(messages[0].hit, true);
  assert.deepEqual(Array.from(new Uint8Array(messages[0].buf)), Array.from(bytes));
});

test('reader downloads: failed and short bodies earn no credit before existing retry succeeds', async () => {
  const { worker, requests, messages, downloads, timers } = deferredReaderWorker();
  const url = 'https://assets.example/stream.bin?v=immutable&w=20';
  const bytes = Uint8Array.from([2, 4, 6, 8]);
  worker.onmessage({ data: { want: 1, key: 'retry', url: url + '#r=20-23!32', len: 4 } });
  let rejectBody;
  requests[0].resolve({
    ok: true, status: 206, headers: new Headers({ 'content-range': 'bytes 20-23/32' }),
    arrayBuffer: () => new Promise((resolve, reject) => { rejectBody = reject; }),
  });
  await new Promise(setImmediate);
  assert.deepEqual(downloads, [], 'response headers are not downloaded bytes');
  rejectBody(new Error('connection closed'));
  await new Promise(setImmediate);
  assert.deepEqual(downloads, []);
  timers.shift()();
  await new Promise(setImmediate);
  requests[1].resolve(new Response(bytes.slice(0, 3), {
    status: 206, headers: { 'content-range': 'bytes 20-23/32' },
  }));
  await new Promise(setImmediate);
  assert.deepEqual(downloads, []);
  assert.deepEqual(messages, [], 'short body does not reach engine');
  timers.shift()();
  await new Promise(setImmediate);
  requests[2].resolve(new Response(bytes, {
    status: 206, headers: { 'content-range': 'bytes 20-23/32' },
  }));
  await new Promise(setImmediate);
  assert.equal(requests.length, 3, 'the existing three-attempt budget is unchanged');
  assert.deepEqual(downloads, [{ url, from: 20, to: 24 }]);
  assert.deepEqual(Array.from(new Uint8Array(messages[0].buf)), Array.from(bytes));
});

test('reader downloads: wrong response offsets are cancelled before retrying the requested range', async () => {
  const { worker, requests, messages, downloads, timers } = deferredReaderWorker();
  const url = 'https://assets.example/stream.bin?v=immutable&w=20';
  const bytes = Uint8Array.from([2, 4, 6, 8]);
  worker.onmessage({ data: { want: 1, key: 'offset', url: url + '#r=20-23!32', len: 4 } });
  let cancelled = false;
  const wrongBody = new ReadableStream({
    start(controller) { controller.enqueue(bytes); },
    cancel() { cancelled = true; },
  });
  requests[0].resolve(new Response(wrongBody, {
    status: 206, headers: { 'content-range': 'bytes 24-27/32' },
  }));
  await new Promise(setImmediate);
  assert.equal(cancelled, true, 'rejected range stops downloading before retry');
  assert.deepEqual(downloads, []);
  assert.deepEqual(messages, [], 'the wrong bytes never reach the engine');
  timers.shift()();
  await new Promise(setImmediate);
  requests[1].resolve(new Response(bytes, {
    status: 206, headers: { 'content-range': 'bytes 20-23/32' },
  }));
  await new Promise(setImmediate);
  assert.deepEqual(downloads, [{ url, from: 20, to: 24 }]);
  assert.deepEqual(Array.from(new Uint8Array(messages[0].buf)), Array.from(bytes));
});

for (const fallback of [false, true]) {
  test('reader downloads: whole 200 ' + (fallback ? 'fallback' : 'range response') + ' counts full body and returns requested slice', async () => {
    const { worker, requests, messages, downloads } = deferredReaderWorker();
    const url = 'https://assets.example/stream.bin?v=immutable&w=8';
    const bytes = Uint8Array.from({ length: 32 }, (_, i) => i + 10);
    worker.onmessage({ data: { want: 1, key: 'whole', url: url + '#r=8-11!32', len: 4 } });
    if (fallback) {
      let cancelled = false;
      const wrongBody = new ReadableStream({
        start(controller) { controller.enqueue(bytes.slice(8, 12)); },
        cancel() { cancelled = true; },
      });
      requests[0].resolve(new Response(wrongBody, {
        status: 206, headers: { 'content-range': 'bytes 8-11/64' },
      }));
      await new Promise(setImmediate);
      assert.equal(cancelled, true, 'wrong-total response stops downloading before fallback');
      assert.deepEqual(downloads, [], 'a response for the wrong chunk earns no credit');
      assert.equal(requests.length, 2);
      assert.equal(requests[1].init, undefined, 'fallback requests the whole chunk');
    }
    requests[requests.length - 1].resolve(new Response(bytes));
    await new Promise(setImmediate);
    assert.deepEqual(downloads, [{ url, from: 0, to: 32 }]);
    assert.deepEqual(Array.from(new Uint8Array(messages[0].buf)), Array.from(bytes.slice(8, 12)));
  });
}

test('round 87: the credit is drawn on the menu paper and nowhere else', () => {
  // Bottom-left of the picture, in the game's own font. #stage IS the 16:9
  // picture and the canvas fills it, so a percentage from the left edge is a
  // percentage into the game rather than into the letterbox around it.
  const ov = readFileSync(join(root, 'scripts', 'recomp', 'web', 'menu_overlay.mjs'), 'utf8');
  assert.match(ov, /const CREDIT_TEXT = 'ported by chiikabu';/, 'the text');
  assert.match(ov, /creditEl\.id = 'credit';/, 'its own surface');
  assert.match(ov, /left:1%;bottom:1\.2%/, 'bottom-left');
  assert.match(ov, /const CREDIT_ON = new Set\(\[3, 7, 9, 10, 19\]\);/,
    'the paper and the rows off it, and no other screen');
  // the same two passes the fps readout uses: a dark shadow, then the white
  assert.match(ov, /drawText\(gg, CREDIT_TEXT, 3, 3, A\.atlas\);/);
  assert.match(ov, /drawText\(gg, CREDIT_TEXT, 2, 2, A\.atlasWhite\);/);
  // the canvas keeps game-pixel geometry and only the box it is shown in
  // shrinks, so the size is one knob and the glyphs stay crisp
  assert.match(ov, /\$\{\(CREDIT_W \/ GAME_W \* 100 \* CREDIT_ZOOM\)\.toFixed\(2\)\}%/);
  assert.match(ov, /CREDIT_ZOOM = 0\.\d+;/, 'and it is smaller than the game\'s own menu text');

  // the screen id is read out of the engine's own memory, which this port can
  // do because a guest VA is a wasm address (isaac_g is the identity)
  const play = readFileSync(join(root, 'scripts', 'recomp', 'web', 'play.mjs'), 'utf8');
  // Anchored on an object the code names and a field the code tests. The first
  // attempt read a loose .data word that had tracked the screen for a whole
  // session and reported a different number on another machine: the index says
  // it has one read and one write in the binary, both against 0. A correlate
  // found by diffing is not a variable.
  assert.match(play, /const MENU_MGR_PTR = 0x00c72a20, MENU_SCREEN_OFF = 0x40;/,
    'the manager pointer and the screen field');
  assert.ok(!/0x00c79970/.test(play), 'and not the word that merely correlated');
  assert.match(play, /const screen = readMenuId\(\), view = menuView\(\)/, 'the screen, polled');
  assert.match(play, /editMenu\.setScreen\(screen\);/, 'and the credit follows it');
  const boot = readFileSync(join(root, 'scripts', 'recomp', 'web', 'boot_web.mjs'), 'utf8');
  assert.match(boot, /window\.isaacGuest = \{/, 'the page can read guest memory');
  // HEAPU32 is not exported by this build: touching it aborts the runtime
  const bootCode = boot.split('\n').filter((l) => !/^\s*(\/\/|\*|\/\*)/.test(l)).join('\n');
  assert.ok(!/m\.HEAPU32/.test(bootCode), 'and it does it through HEAPU8, the view this build exports');
});

// The FPS readout counted frames handed to the browser, which stays high while
// the game's own logic falls behind: it now also says the game's speed when
// that is below full speed.
test('the FPS readout says how fast the game runs when it runs slow', async () => {
  const { sampleReadout, readoutText } = await import('../scripts/recomp/web/menu_overlay.mjs');
  let s = {};
  assert.deepEqual(sampleReadout(s, { frames: 0, ticks: 0, ms: 0 }), { fps: null, speed: null }, 'the first sample says nothing');
  // full speed: 30 steps a second
  assert.deepEqual(sampleReadout(s, { frames: 60, ticks: 30, ms: 1000 }), { fps: 60, speed: null });
  assert.deepEqual(sampleReadout(s, { frames: 120, ticks: 59, ms: 2000 }), { fps: 60, speed: null }, '29 of 30 is not slow');
  // a slow second says nothing by itself (a room change), the second one does
  assert.deepEqual(sampleReadout(s, { frames: 170, ticks: 84, ms: 3000 }), { fps: 50, speed: null }, 'one slow second: nothing yet');
  const two = sampleReadout(s, { frames: 220, ticks: 109, ms: 4000 });
  assert.equal(two.fps, 50);
  assert.ok(Math.abs(two.speed - 25 / 30) < 1e-9, '50 frames, 25 steps: 83% speed');
  assert.equal(readoutText(two.fps, two.speed), '50 83%');
  // back to full speed: the number alone
  const back = sampleReadout(s, { frames: 280, ticks: 139, ms: 5000 });
  assert.equal(readoutText(back.fps, back.speed), '60');
  // paused or in a menu: the counter stands still, nothing is said, and it does not count as slow
  assert.equal(sampleReadout(s, { frames: 340, ticks: 139, ms: 6000 }).speed, null);
  assert.equal(sampleReadout(s, { frames: 400, ticks: 164, ms: 7000 }).speed, null, 'the first slow second after a pause says nothing');
  // no run (no Game): nothing; a new run's counter starting again below the old one: nothing
  assert.equal(sampleReadout(s, { frames: 460, ticks: null, ms: 8000 }).speed, null);
  assert.equal(sampleReadout(s, { frames: 520, ticks: 10, ms: 9000 }).speed, null);
  s = {};
  sampleReadout(s, { frames: 0, ticks: 1000, ms: 0 });
  sampleReadout(s, { frames: 60, ticks: 1010, ms: 1000 });
  assert.equal(sampleReadout(s, { frames: 120, ticks: 5, ms: 2000 }).speed, null, 'a counter that went back says nothing');
  // an interval that is not a second: the rate, not the count
  s = {};
  sampleReadout(s, { frames: 0, ticks: 0, ms: 0 });
  sampleReadout(s, { frames: 60, ticks: 20, ms: 2000 });
  const half = sampleReadout(s, { frames: 120, ticks: 50, ms: 4000 });
  assert.equal(half.fps, 30);
  assert.equal(half.speed, 0.5);
  assert.equal(readoutText(null, null), '');
  assert.equal(readoutText(59.6, null), '60');
  // and the page hands both to the readout
  const play = readFileSync(join(root, 'scripts', 'recomp', 'web', 'play.mjs'), 'utf8');
  assert.match(play, /sampleReadout\(readout, \{ frames: f, ticks, ms: t \}\)/, 'the page samples the logic counter');
  assert.match(play, /editMenu\.setFps\(fps, speed\);/, 'and hands the speed to the readout');
});

test('Release 30 memory leak fixes across web modules: stream decode, log cap, worker cleanup, asset dedup, blob revoke, IDB close', async () => {
  const rdWeb = (f) => readFileSync(join(root, 'scripts', 'recomp', 'web', f), 'utf8');
  const boot = rdWeb('boot_web.mjs');
  const zip = rdWeb('zip.mjs');
  const menu = rdWeb('menu_overlay.mjs');
  const browser = rdWeb('mod_browser.mjs');
  const touch = rdWeb('touch_controls.mjs');
  const play = rdWeb('play.mjs');

  // 1. boot_web.mjs: decodedHit uses bodyBuffer (no Response.arrayBuffer PartitionAlloc leak), bounded isaacLog, blob revoke, post-run budget shrink
  assert.ok(boot.includes('c.match(key).then((r) => (r ? bodyBuffer(r) : null))'), 'decodedHit streams via bodyBuffer');
  assert.ok(!boot.includes('c.match(key).then((r) => (r ? r.arrayBuffer() : null))'), 'no r.arrayBuffer() leak in decodedHit');
  assert.ok(boot.includes('LOG_MAX') && boot.includes('window.isaacLog.splice('), 'window.isaacLog is bounded');
  assert.ok(boot.includes('revokeReaderUrl()') && boot.includes('URL.revokeObjectURL(readerBlobUrl)'), 'reader Worker blob URL is revoked');
  assert.ok(boot.includes('saveRunTrail();\n        if (reader) reader.postMessage({ clear: true, budget: READER_PLAY_BUDGET });')
    || /saveRunTrail\(\);[\s\S]{0,80}reader\.postMessage\(\{ clear: true, budget: READER_PLAY_BUDGET \}\)/.test(boot),
    'Worker budget shrinks back to READER_PLAY_BUDGET once runRecording finishes');

  // 2. zip.mjs: deflated unzip streams without Blob/Response.arrayBuffer and decodes real deflated zip accurately
  assert.ok(!zip.includes('new Response(new Blob('), 'zip.mjs avoids Blob+Response.arrayBuffer PartitionAlloc leak');
  const { unzip, zipStore, crc32 } = await import('../scripts/recomp/web/zip.mjs');
  const { deflateRawSync } = await import('node:zlib');
  const payload = Buffer.from('hello fiend folio deflated entry '.repeat(50));
  const comp = deflateRawSync(payload);
  const nameBuf = Buffer.from('mod/main.lua');
  const crc = crc32(payload);
  const lh = Buffer.alloc(30);
  lh.writeUInt32LE(0x04034b50, 0); lh.writeUInt16LE(20, 4); lh.writeUInt16LE(8, 8);
  lh.writeUInt32LE(crc, 14); lh.writeUInt32LE(comp.length, 18); lh.writeUInt32LE(payload.length, 22); lh.writeUInt16LE(nameBuf.length, 26);
  const cd = Buffer.alloc(46);
  cd.writeUInt32LE(0x02014b50, 0); cd.writeUInt16LE(20, 4); cd.writeUInt16LE(20, 6); cd.writeUInt16LE(8, 10);
  cd.writeUInt32LE(crc, 16); cd.writeUInt32LE(comp.length, 20); cd.writeUInt32LE(payload.length, 24); cd.writeUInt16LE(nameBuf.length, 28);
  const eocd = Buffer.alloc(22);
  eocd.writeUInt32LE(0x06054b50, 0); eocd.writeUInt16LE(1, 8); eocd.writeUInt16LE(1, 10);
  eocd.writeUInt32LE(46 + nameBuf.length, 12); eocd.writeUInt32LE(30 + nameBuf.length + comp.length, 16);
  const zipBuf = Buffer.concat([lh, nameBuf, comp, cd, nameBuf, eocd]);
  const entries = await unzip(zipBuf.buffer.slice(zipBuf.byteOffset, zipBuf.byteOffset + zipBuf.byteLength));
  assert.equal(entries.length, 1);
  assert.equal(entries[0].name, 'mod/main.lua');
  assert.deepEqual(Buffer.from(entries[0].bytes), payload);
  assert.ok(zipStore([{ name: 'a.txt', bytes: new Uint8Array([1, 2, 3]) }]) instanceof Blob);

  // 3. menu_overlay.mjs / mod_browser.mjs / touch_controls.mjs: shared menuAssets pool, revokeObjectURL, ImageBitmap.close
  assert.ok(menu.includes('sharedMenuPool(') && menu.includes('URL.revokeObjectURL(url)'), 'menu_overlay deduplicates assets and revokes blob URLs');
  assert.ok(browser.includes('URL.revokeObjectURL(url)'), 'mod_browser revokes blob URLs');
  assert.ok(touch.includes('URL.revokeObjectURL(url)') && touch.includes('bm.close()'), 'touch_controls revokes blob URLs and closes ImageBitmaps on destroy');

  // 4. play.mjs: every openStore() caller closes its IDBDatabase handle
  const openCalls = (play.match(/await openStore\(\)/g) || []).length;
  const closeCalls = (play.match(/db\.close\(\)/g) || []).length;
  assert.ok(openCalls >= 10 && closeCalls >= openCalls, `every openStore() (${openCalls}) has a matching db.close() (${closeCalls})`);
});

test('Release 31: web JS boundary optimizations preserve semantics while eliminating idle work', async () => {
  const rdWeb = (f) => readFileSync(join(root, 'scripts', 'recomp', 'web', f), 'utf8');
  const boot = rdWeb('boot_web.mjs');
  const play = rdWeb('play.mjs');

  // 1. Factored STOP_LINE in boot_web.mjs matches all fatal stop lines and ignores routine logs
  const m = boot.match(/const STOP_LINE = \/(.+)\/;/);
  assert.ok(m, 'STOP_LINE present in boot_web.mjs');
  const stopRe = new RegExp(m[1]);
  for (const hit of [
    '[isaac][TRAP] out of bounds',
    '[isaac] ==== STOPPING ====',
    '[isaac] reason: bad call',
    '[isaac][c++] throw of 0x123 from 0x456: no catch',
    '[isaac][c++] _CxxThrowException',
    '[isaac][crt] abort()',
    '[isaac][k32] TerminateProcess(1)',
    '[isaac][heap] OUT OF MEMORY (1000000 bytes)',
    '[isaac][heap] double free at 0x1000',
    '[isaac][lua] call stack exhausted',
  ]) assert.ok(stopRe.test(hit), `STOP_LINE matches ${hit}`);
  for (const miss of [
    '[isaac][gl] frame 120',
    '[isaac][fs] pread 1048576 bytes',
    'plain console warning without prefix',
  ]) assert.ok(!stopRe.test(miss), `STOP_LINE ignores ${miss}`);
  assert.ok(boot.includes("s.indexOf('[isaac]') < 0 || !STOP_LINE.test(s)"), 'console.warn fast-rejects non-[isaac] warnings');
  assert.ok(boot.includes('const logVisible = !!(logEl && !hooks.onLog && !logEl.hidden);'), 'boot_web skips hidden #log DOM writes on play.html');
  assert.ok(boot.includes('if (fr > 0 && fr === padIdleFrame) return null;'), 'cfg.isaacPadState short-circuits idle slots within a frame');

  // 2. createMenuTag skips redundant el.hidden DOM writes when already hidden
  const { createMenuTag } = await import('../scripts/recomp/web/menu_overlay.mjs');
  let hiddenWrites = 0, hiddenVal = false;
  const origDoc = globalThis.document;
  globalThis.document = {
    createElement: () => {
      const el = {
        style: {}, width: 0, height: 0,
        getContext: () => ({ imageSmoothingEnabled: true, clearRect() {}, drawImage() {}, save() {}, restore() {}, translate() {}, rotate() {}, scale() {} }),
      };
      Object.defineProperty(el, 'hidden', {
        get() { return hiddenVal; },
        set(v) { hiddenVal = !!v; hiddenWrites++; },
      });
      return el;
    },
  };
  try {
    const stage = { appendChild() {} };
    const tag = createMenuTag({ stage, assetsUrl: 'unused://r31-test', at: [10, 10], lines: () => ['A', 'B'] });
    assert.equal(hiddenWrites, 1, 'initial surface hides canvas once');
    hiddenWrites = 0;
    for (let i = 0; i < 10; i++) tag.setShown(false);
    assert.equal(hiddenWrites, 0, 'repeated setShown(false) while hidden performs zero DOM writes');
  } finally {
    globalThis.document = origDoc;
  }

  // 3. createPads calls now() only once per cache miss and reuses empty array when no pads are connected
  const { createPads } = await import('../scripts/recomp/web/gamepad.mjs');
  let nowCalls = 0, t = 0;
  const pads = createPads(() => [null, null, null, null], { memoMs: 2, idleMs: 500, now: () => { nowCalls++; return t; } });
  assert.equal(pads.state(0), null);
  assert.equal(nowCalls, 1, 'cache miss reads now() once instead of twice');
  assert.equal(pads.state(1), null);
  assert.equal(nowCalls, 2, 'cache hit reads now() once');

  // 4. play.mjs desktop & live-run polling guards
  const touchCheckAt = play.indexOf('if (!touchOn) { sticksTag.setShown(false); return; }');
  const readTouchAt = play.indexOf('const ts = readTouchState();', touchCheckAt);
  assert.ok(touchCheckAt > 0 && readTouchAt > touchCheckAt, 'refreshPageTags bails on desktop before readTouchState()');
  assert.ok(play.includes('if (!paper && !padHadPaper && !onMods)'), '50 ms menu gamepad poller bails during live gameplay');
  assert.ok(play.includes('if (STATS) {') && play.includes('fpsEl.textContent = line;'), 'hidden #fps/#status DOM writes guarded by STATS');
  assert.ok(play.includes('if (x !== lastVx || y !== lastVy)'), 'menuView caches camera string across identical polls');
  assert.ok(play.includes('if (!stages.boot.done && line.indexOf(\'isaac_boot_init -> \') >= 0'), 'hooks.onLog skips boot regex after boot finishes');
});

test('R33 smoothness: cached canvasRect, onKey canvas fast-path, fps-viewer unchanged-text guard, synchronous ambient hook & readyTimer teardown', async () => {
  // 1. boot_web.mjs caches canvasRect across consecutive mousemoves and invalidates on resize/scroll/fullscreenchange
  const page = liveInputPage();
  for (let i = 0; i < 10; i++) {
    page.canvas.dispatch('mousemove', { clientX: 10 + i * 10, clientY: 20 + i * 5 });
  }
  assert.equal(page.rectReads, 1, '10 consecutive mousemoves read getBoundingClientRect only once');
  assert.deepEqual(page.drain(), [[2, 90, 45, 0]], 'coalesced mousemove maps client coordinates accurately');

  // resize invalidates cached rect
  page.setRect({ left: 0, top: 0, width: 480, height: 270 });
  page.window.dispatch('resize');
  page.canvas.dispatch('mousemove', { clientX: 120, clientY: 135 });
  assert.equal(page.rectReads, 2, 'resize invalidates cached canvasRect');
  assert.deepEqual(page.drain(), [[2, 240, 270, 0]], 'post-resize coordinates use refreshed rect');

  // fullscreenchange and scroll also invalidate cached rect
  page.document.dispatch('fullscreenchange');
  page.canvas.dispatch('mousemove', { clientX: 60, clientY: 60 });
  assert.equal(page.rectReads, 3, 'fullscreenchange invalidates cached canvasRect');
  page.drain();
  page.window.dispatch('scroll');
  page.canvas.dispatch('mousemove', { clientX: 60, clientY: 60 });
  assert.equal(page.rectReads, 4, 'scroll invalidates cached canvasRect');
  page.drain();

  // zero-sized rect is never cached and emits no NaN mousemove event
  page.setRect({ left: 0, top: 0, width: 0, height: 0 });
  page.window.dispatch('resize');
  page.canvas.dispatch('mousemove', { clientX: 50, clientY: 50 });
  assert.deepEqual(page.drain(), [], 'zero-sized rect emits no NaN mousemove');
  page.setRect({ left: 0, top: 0, width: 960, height: 540 });
  page.canvas.dispatch('mousemove', { clientX: 480, clientY: 270 });
  assert.equal(page.rectReads, 6, 'zero-sized rect was not cached so next move re-reads');
  assert.deepEqual(page.drain(), [[2, 480, 270, 0]]);

  // 2. onKey fast-paths target === canvasEl without calling closest(), while still gating non-canvas inputs & open saves
  let canvasClosestCalls = 0;
  page.canvas.closest = () => { canvasClosestCalls += 1; return null; };
  page.key('KeyW', true, page.canvas);
  page.key('KeyW', false, page.canvas);
  assert.equal(canvasClosestCalls, 0, 'gameplay keypresses on canvas skip target.closest()');
  assert.equal(page.drain().length, 2, 'canvas keypresses still deliver keydown + keyup');
  const inputTarget = { closest: (sel) => (sel.includes('input') ? {} : null) };
  page.key('KeyW', true, inputTarget);
  assert.deepEqual(page.drain(), [], 'non-canvas input target is still suppressed');
  page.saves.open = true;
  page.key('KeyW', true, page.canvas);
  assert.deepEqual(page.drain(), [], 'open saves dialog still suppresses canvas keys');
  page.saves.open = false;

  // 3. menu_overlay.mjs #fps-viewer short-circuits redraws when readout text is unchanged
  const { createEditFileMenu } = await import('../scripts/recomp/web/menu_overlay.mjs');
  const origDoc = globalThis.document;
  const origImage = globalThis.Image;
  const origCreateUrl = URL.createObjectURL;
  const origRevokeUrl = URL.revokeObjectURL;
  let fpsClears = 0, fpsDraws = 0, fpsHiddenWrites = 0;
  const canvases = [];
  globalThis.document = {
    createElement: () => {
      let hiddenVal = false;
      const el = {
        id: '', style: {}, width: 0, height: 0,
        getContext: () => ({
          imageSmoothingEnabled: true,
          globalCompositeOperation: 'source-over',
          fillStyle: '',
          fillRect() {},
          clearRect() { if (el.id === 'fps-viewer') fpsClears += 1; },
          drawImage() { if (el.id === 'fps-viewer') fpsDraws += 1; },
        }),
      };
      Object.defineProperty(el, 'hidden', {
        get() { return hiddenVal; },
        set(v) { hiddenVal = !!v; if (el.id === 'fps-viewer') fpsHiddenWrites += 1; },
      });
      canvases.push(el);
      return el;
    },
  };
  globalThis.Image = class FakeImage {
    constructor() { this.width = 16; this.height = 16; }
    set src(_v) { queueMicrotask(() => { if (this.onload) this.onload(); }); }
  };
  URL.createObjectURL = () => 'blob:r33-test';
  URL.revokeObjectURL = () => {};
  try {
    // Minimal BMFont v3 binary with '0'..'9'
    const charsBlock = new Uint8Array(10 * 20);
    const dv = new DataView(charsBlock.buffer);
    for (let i = 0; i < 10; i++) {
      const p = i * 20;
      dv.setUint32(p, 48 + i, true);
      dv.setUint16(p + 8, 8, true);
      dv.setUint16(p + 10, 10, true);
      dv.setInt16(p + 16, 8, true);
    }
    const fnt = new Uint8Array(4 + 5 + charsBlock.length);
    fnt.set([66, 77, 70, 3, 4], 0);
    new DataView(fnt.buffer).setUint32(5, charsBlock.length, true);
    fnt.set(charsBlock, 9);
    const menuJson = new TextEncoder().encode(JSON.stringify({
      sheet: 'sheet.png', paper: 'paper.png', cursor: 'cursor.png',
      font: { png: 'font.png', fnt: 'font.fnt' },
      colours: { ink: [54, 47, 45] },
      rects: { prompt_at: [0, 0], prompt_paper: [0, 0, 100, 80], cursor: [0, 0, 8, 8] },
    }));
    const readAsset = async (name) => name === 'menu.json' ? menuJson : name === 'font.fnt' ? fnt : new Uint8Array([1]);
    const edit = createEditFileMenu({ stage: { appendChild() {} }, canvas: {}, readAsset, actions: {}, injectKey() {} });
    await edit.preload();
    edit.toggleFps();
    fpsHiddenWrites = 0;
    edit.setFps(60, null);
    assert.equal(fpsClears, 1, 'first FPS sample paints #fps-viewer once');
    assert.ok(fpsDraws > 0, 'first FPS sample draws digits');
    const drawsAfterFirst = fpsDraws;
    for (let i = 0; i < 10; i++) edit.setFps(59.8 + (i % 2) * 0.2, null); // all round to "60"
    assert.equal(fpsClears, 1, 'unchanged readout text ("60") performs zero clearRects');
    assert.equal(fpsDraws, drawsAfterFirst, 'unchanged readout text performs zero drawImage calls');
    assert.equal(fpsHiddenWrites, 0, 'already-visible #fps-viewer performs zero hidden DOM writes');
    edit.setFps(48, 0.8);
    assert.equal(fpsClears, 2, 'changed readout text ("48 80%") redraws #fps-viewer once');
  } finally {
    globalThis.document = origDoc;
    globalThis.Image = origImage;
    URL.createObjectURL = origCreateUrl;
    URL.revokeObjectURL = origRevokeUrl;
  }

  // 4. boot_web.mjs + play.mjs wire hooks.onPresent (synchronous #ambient, no rAF) & hooks.onDone (clears readyTimer)
  const boot = readFileSync(join(root, 'scripts', 'recomp', 'web', 'boot_web.mjs'), 'utf8');
  const play = readFileSync(join(root, 'scripts', 'recomp', 'web', 'play.mjs'), 'utf8');
  assert.ok(boot.includes('if (hooks.onPresent) hooks.onPresent(n);'), 'boot_web.mjs notifies hooks.onPresent synchronously during present');
  assert.ok(boot.includes('if (hooks.onDone) hooks.onDone(done);'), 'boot_web.mjs notifies hooks.onDone immediately on completion');
  assert.ok(boot.includes('}, { passive: true });'), 'boot_web.mjs registers passive mousemove listener');
  const ambientStart = play.indexOf('(function ambientLight()');
  assert.ok(ambientStart > 0, 'ambientLight block found');
  const ambientSlice = play.slice(ambientStart, play.indexOf('$(\'copylog-btn\')', ambientStart));
  assert.ok(ambientSlice.includes('hooks.onPresent = (n) =>'), 'play.mjs #ambient copies inside hooks.onPresent');
  assert.ok(!ambientSlice.includes('requestAnimationFrame'), 'play.mjs #ambient no longer runs an independent rAF loop');
  assert.ok(play.includes('hooks.onDone = handleDone;'), 'play.mjs wires hooks.onDone for zero-poll completion handling');
  assert.ok(play.includes('if (gameReady) stopReadyTimer();'), 'play.mjs clears the 500 ms readiness timer once gameReady is true');
});

test('R34: play.html uses 4 pixel-exact lossless WebP data URIs and page_assets.py encodes deterministic MP3 menu sounds', () => {
  const html = readFileSync(join(root, 'scripts', 'recomp', 'web', 'play.html'), 'utf8');
  assert.ok(!html.includes(']]>'), 'play.html has no XML CDATA terminator');
  assert.equal((html.match(/data:image\/png;base64,/g) || []).length, 0, 'play.html has no leftover PNG data URIs');
  const webps = [...html.matchAll(/data:image\/webp;base64,([A-Za-z0-9+/=]+)/g)];
  assert.equal(webps.length, 4, 'play.html carries all 4 inline lossless WebP assets');
  for (const m of webps) {
    const buf = Buffer.from(m[1], 'base64');
    assert.equal(buf.subarray(0, 4).toString('ascii'), 'RIFF');
    assert.equal(buf.subarray(8, 16).toString('ascii'), 'WEBPVP8L', 'inline WebP is lossless VP8L');
  }
  const pa = readFileSync(join(root, 'scripts', 'recomp', 'assets', 'page_assets.py'), 'utf8');
  assert.ok(pa.includes('def encode_menu_sound_mp3(') && pa.includes('-c:a", "libmp3lame", "-q:a", "4"'), 'page_assets.py encodes menu WAVs to universal MP3 VBR -q:a 4');
});

function buildPlayDom(search = '') {
  const html = readFileSync(join(root, 'scripts', 'recomp', 'web', 'play.html'), 'utf8');
  const elements = new Map();
  const main = { requestFullscreen: async () => {}, appendChild() {}, insertBefore() {} };
  for (const [, tag, id] of html.matchAll(/(<[^>]*\bid="([^"]+)"[^>]*>)/g)) {
    const classes = new Set(), listeners = new Map();
    const attributes = new Map([...tag.matchAll(/\b([\w-]+)="([^"]*)"/g)].map(([, k, v]) => [k, v]));
    const el = {
      hidden: /\bhidden\b/.test(tag), open: false, style: {}, textContent: '', title: '',
      classList: {
        add: (c) => classes.add(c), remove: (c) => classes.delete(c), contains: (c) => classes.has(c),
        toggle: (c, f = !classes.has(c)) => { if (f) classes.add(c); else classes.delete(c); return f; },
      },
      setAttribute: (k, v) => attributes.set(k, String(v)),
      removeAttribute: (k) => attributes.delete(k),
      getAttribute: (k) => attributes.get(k) ?? null,
      addEventListener: (ev, fn) => {
        if (!listeners.has(ev)) listeners.set(ev, []);
        listeners.get(ev).push(fn);
      },
      focus() {},
      getContext: () => null,
      closest: (sel) => sel === 'main' ? main : null,
      click() { for (const fn of listeners.get('click') || []) fn(); },
    };
    elements.set(id, el);
  }
  const document = {
    hidden: false,
    baseURI: `https://game.invalid/play.html${search}`,
    getElementById: (id) => elements.get(id) || null,
    createElement: () => ({ getContext: (kind) => kind === 'webgl2' ? { getExtension: () => null } : null }),
    addEventListener() {},
  };
  return { elements, document };
}

function playSourceForVm() {
  return effectiveLowRamTier.toString() + '\n' + readFileSync(join(root, 'scripts', 'recomp', 'web', 'play.mjs'), 'utf8')
    .replace(/^import .+ from '.+';\r?$/gm, '')
    .replace("import('./boot_web.mjs')", '__importBoot()');
}

test('R35 #35: missing JSPI or WebGL 2 shows Browser not supported cleanly without TDZ error or 25% freeze', async () => {
  const source = playSourceForVm();
  for (const mode of ['no-jspi', 'no-webgl2']) {
    const { elements, document } = buildPlayDom();
    if (mode === 'no-webgl2') document.createElement = () => ({ getContext: () => null });
    let reloaded = 0, fetches = 0, bootImports = 0;
    const portableData = { onProgress: () => { throw new Error('stale onProgress should be cleared'); } };
    const window = {
      __isaacPortableData: portableData,
      isaacPortable: {
        manifest: { files: [{ path: 'boot.wasm', size: 100 }] },
        index: [],
        progress: () => ({ received: 100, total: 100 }),
        bytesFor: async () => new Uint8Array(),
      },
      addEventListener() {},
      isaacLog: ['stale log'],
    };
    const loc = new URL('https://game.invalid/play.html');
    loc.reload = () => { reloaded += 1; };
    const context = {
      window, document, location: loc,
      navigator: { userAgent: 'Mozilla/5.0 (iPhone; CPU iPhone OS 18_6 like Mac OS X) AppleWebKit/605.1.15 Safari/604.1' },
      URL, URLSearchParams, TextEncoder, TextDecoder, console,
      performance: { now: () => 0 },
      WebAssembly: mode === 'no-jspi' ? {} : { Suspending() {}, promising: (fn) => fn },
      fetch: async () => { fetches += 1; throw new Error('fetch must not run'); },
      requestAnimationFrame: () => {},
      setInterval: () => {},
      __importBoot: async () => { bootImports += 1; },
      createEditFileMenu: () => ({ isOpen: () => false, setFps() {}, setScreen() {} }),
      createPaperMenu: () => ({}),
      createModsMenu: () => ({ isOpen: () => false }),
      createMenuTag: () => ({ setShown() {}, hit: () => false }),
      createModBrowser: () => ({ isOpen: () => false }),
      createTouchControls: () => ({ destroy() {} }),
      createPackStore: () => ({}), createPackDownloader: () => ({}), createModUpdater: () => ({ start() {} }),
      sampleReadout: () => ({ speed: null }),
    };
    await new Script(`(async () => {\n${source}\n})()`).runInNewContext(context);

    assert.equal(elements.get('error').hidden, false, `${mode}: #error panel is visible`);
    assert.equal(elements.get('error-title').textContent, 'Browser not supported');
    if (mode === 'no-jspi') {
      assert.match(elements.get('error-text').textContent, /JSPI/);
      assert.match(elements.get('error-text').textContent, /iOS 18 Safari/);
      assert.match(elements.get('error-text').textContent, /Chrome 137\+/);
      assert.match(elements.get('error-text').textContent, /Safari 27/);
    } else {
      assert.match(elements.get('error-text').textContent, /WebGL 2/);
    }
    for (const id of ['bar', 'percentage', 'loader-isaac', 'status', 'errlog', 'copylog-btn', 'issue-btn']) {
      assert.equal(elements.get(id).hidden, true, `${mode}: #${id} is hidden`);
    }
    assert.equal(portableData.onProgress, null, `${mode}: clears portable onProgress so loader never freezes at 25%`);
    assert.equal(fetches, 0, `${mode}: makes zero fetches`);
    assert.equal(bootImports, 0, `${mode}: never imports boot_web.mjs`);
    elements.get('reload-btn').click();
    assert.equal(reloaded, 1, `${mode}: Reload button works`);
    elements.get('dismiss-btn').click();
    assert.equal(elements.get('error').hidden, true, `${mode}: Dismiss button hides #error`);
  }
});

test('R35 #33/#34: play.mjs streams boot.wasm, retries adaptive WebAssembly.Memory on RangeError, and defers startPrefetch', async () => {
  const source = playSourceForVm();

  // Case 1: Low-RAM mobile with streamFor + Memory RangeError retry cascade + deferred startPrefetch
  {
    const { elements, document } = buildPlayDom();
    const frames = [];
    let streamForCalls = 0, bytesForCalls = 0, startPrefetchCalls = 0, compileStreamingCalls = 0, instantiateCalls = 0;
    const memAttempts = [];
    const fakeModule = { tag: 'compiled-wasm' };
    const fakeInstance = { exports: { _isaac_run_boot() {} } };
    const streamedBytes = [];
    const window = {
      __isaacPortableData: {},
      isaacPortable: {
        manifest: { files: [{ path: 'boot.wasm', size: 12 }] },
        index: [],
        progress: () => ({ received: 12, total: 12 }),
        streamFor: (rel) => {
          assert.equal(rel, 'boot.wasm');
          streamForCalls += 1;
          const chunks = [new Uint8Array([0, 97, 115, 109, 1, 0]), new Uint8Array([0, 0, 1, 2, 3, 4])];
          let i = 0;
          return new ReadableStream({
            pull(c) { if (i < chunks.length) c.enqueue(chunks[i++]); else c.close(); },
          });
        },
        bytesFor: async () => { bytesForCalls += 1; return new Uint8Array(12); },
        startPrefetch: () => { startPrefetchCalls += 1; return true; },
      },
      addEventListener() {},
      isaacLog: [],
    };
    function FakeMemory(desc) {
      memAttempts.push([desc.initial, desc.maximum]);
      if (memAttempts.length <= 2) throw new RangeError('Out of memory: Cannot allocate Wasm memory for new instance');
      this.desc = desc;
    }
    function FakeModule() {}
    FakeModule.imports = (mod) => mod === fakeModule ? [{ module: 'env', name: 'memory', kind: 'memory' }] : [];
    const context = {
      window, document, location: new URL('https://game.invalid/play.html'),
      navigator: { deviceMemory: 4, userAgent: 'Mozilla/5.0 (Linux; Android 10) Chrome/137.0.0.0 Mobile' },
      URL, URLSearchParams, TextEncoder, TextDecoder, Response, ReadableStream, console,
      performance: { now: () => 0 },
      WebAssembly: {
        Suspending() {}, promising: (fn) => fn,
        Memory: FakeMemory,
        Module: FakeModule,
        async compileStreaming(resp) {
          compileStreamingCalls += 1;
          assert.equal(resp.headers.get('Content-Type'), 'application/wasm');
          const rd = resp.body.getReader();
          for (;;) {
            const c = await rd.read();
            if (c.done) break;
            streamedBytes.push(...c.value);
          }
          return fakeModule;
        },
        async instantiate(mod, info) {
          instantiateCalls += 1;
          assert.equal(mod, fakeModule);
          assert.ok(info && info.env && info.env.memory instanceof FakeMemory);
          return fakeInstance; // bare WebAssembly.Instance (spec return for Module overload)
        },
      },
      fetch: async () => { throw new Error('unexpected fetch'); },
      requestAnimationFrame: (fn) => frames.push(fn),
      setInterval: () => {},
      __importBoot: async () => {},
      createEditFileMenu: () => ({ isOpen: () => false, setFps() {}, setScreen() {} }),
      createPaperMenu: () => ({}),
      createModsMenu: () => ({ isOpen: () => false }),
      createMenuTag: () => ({ setShown() {}, hit: () => false }),
      createModBrowser: () => ({ isOpen: () => false }),
      createTouchControls: () => ({ destroy() {} }),
      createPackStore: () => ({}), createPackDownloader: () => ({}), createModUpdater: () => ({ start() {} }),
      sampleReadout: () => ({ speed: null }),
    };
    await new Script(`(async () => {\n${source}\n})()`).runInNewContext(context);

    const hooks = window.isaacPageHooks;
    assert.equal(typeof hooks.prepareWasm, 'function');
    const cfg = {};
    await hooks.prepareWasm(cfg);
    assert.equal(streamForCalls, 1, 'uses portable.streamFor("boot.wasm")');
    assert.equal(bytesForCalls, 0, 'does not allocate full contiguous boot.wasm via bytesFor');
    assert.equal(compileStreamingCalls, 1);
    assert.deepEqual(streamedBytes, [0, 97, 115, 109, 1, 0, 0, 0, 1, 2, 3, 4]);
    assert.equal(window.isaacWasmStreamed, true);
    assert.deepEqual(memAttempts, [[2560, 12288], [2560, 8192], [2304, 6144]]);
    assert.ok(cfg.wasmMemory instanceof FakeMemory);
    assert.deepEqual({ ...window.isaacWasmMemoryStats }, {
      initialPages: 2304, maximumPages: 6144, initialMiB: 144, maximumMiB: 384, lowRam: true, lowRamTier: 1, retries: 2,
    });
    assert.equal(startPrefetchCalls, 0, 'Stream B prefetch stays deferred during compile & memory allocation');

    const instResult = await new Promise((resolve) => {
      hooks.instantiateWasm({ env: { memory: cfg.wasmMemory } }, (instance, mod) => resolve({ instance, mod }));
    });
    assert.equal(instantiateCalls, 1);
    assert.equal(compileStreamingCalls, 1, 'reuses precompiled module without recompiling');
    assert.equal(instResult.instance, fakeInstance);
    assert.equal(instResult.mod, fakeModule);

    await hooks.beforeMain({ isaacAudio: null });
    assert.equal(startPrefetchCalls, 1, 'starts Stream B prefetch once host boot succeeds (beforeMain)');
    assert.equal(elements.get('error').hidden, true);
  }

  // Case 2: Desktop fallback (no streamFor) compiles via bytesFor + detaches ArrayBuffer + desktop 384/2048 tier
  {
    const { document } = buildPlayDom();
    const rawBuf = new ArrayBuffer(16);
    const rawView = new Uint8Array(rawBuf);
    const fakeModule = { tag: 'fallback-wasm' };
    const memAttempts = [];
    const window = {
      __isaacPortableData: {},
      isaacPortable: {
        manifest: { files: [{ path: 'boot.wasm', size: 16 }] },
        index: [],
        progress: () => ({ received: 16, total: 16 }),
        bytesFor: async () => rawView,
      },
      addEventListener() {},
      isaacLog: [],
    };
    function FakeMemory(desc) { memAttempts.push([desc.initial, desc.maximum]); this.desc = desc; }
    function FakeModule() {}
    FakeModule.imports = () => [{ module: 'env', name: 'memory', kind: 'memory' }];
    const context = {
      window, document, location: new URL('https://game.invalid/play.html'),
      navigator: { deviceMemory: 16, userAgent: 'Mozilla/5.0 (Windows NT 10.0; Win64; x64) Chrome/137.0.0.0' },
      URL, URLSearchParams, TextEncoder, TextDecoder, console,
      performance: { now: () => 0 },
      WebAssembly: {
        Suspending() {}, promising: (fn) => fn,
        Memory: FakeMemory,
        Module: FakeModule,
        compile: async (bytes) => { assert.equal(bytes.byteLength, 16); return fakeModule; },
      },
      fetch: async () => { throw new Error('unexpected fetch'); },
      requestAnimationFrame: () => {},
      setInterval: () => {},
      __importBoot: async () => {},
      createEditFileMenu: () => ({ isOpen: () => false, setFps() {}, setScreen() {} }),
      createPaperMenu: () => ({}),
      createModsMenu: () => ({ isOpen: () => false }),
      createMenuTag: () => ({ setShown() {}, hit: () => false }),
      createModBrowser: () => ({ isOpen: () => false }),
      createTouchControls: () => ({ destroy() {} }),
      createPackStore: () => ({}), createPackDownloader: () => ({}), createModUpdater: () => ({ start() {} }),
      sampleReadout: () => ({ speed: null }),
    };
    await new Script(`(async () => {\n${source}\n})()`).runInNewContext(context);

    const cfg = {};
    await window.isaacPageHooks.prepareWasm(cfg);
    assert.equal(window.isaacWasmStreamed, false);
    if (typeof ArrayBuffer.prototype.transfer === 'function') {
      assert.equal(rawBuf.detached, true, 'fallback compile detaches raw boot.wasm ArrayBuffer before WebAssembly.Memory');
    }
    assert.deepEqual(memAttempts, [[6144, 32767]]);
    assert.deepEqual({ ...window.isaacWasmMemoryStats }, {
      initialPages: 6144, maximumPages: 32767, initialMiB: 384, maximumMiB: 2047, lowRam: false, lowRamTier: 0, retries: 0,
    });
  }

  // Case 3: boot_web.mjs resolves ISAAC_LOW_RAM=1 with URL overrides and physical safety caps, calls hooks.prepareWasm, and releases portable boot early
  const boot = readFileSync(join(root, 'scripts', 'recomp', 'web', 'boot_web.mjs'), 'utf8');
  const lowRamIdx = boot.indexOf("cfg.ENV.ISAAC_LOW_RAM = String(readerPolicy.tier);");
  const paramLoopIdx = boot.indexOf("for (const [k, v] of params) if (k.startsWith('ISAAC_'))");
  assert.ok(paramLoopIdx > 0 && lowRamIdx > paramLoopIdx, 'the validated tier incorporates URL overrides and wins on a hard memory cap');
  assert.equal(effectiveLowRamTier(null, null, { deviceMemory: 4 }), 1);
  assert.equal(effectiveLowRamTier('0', null, { deviceMemory: 4 }), 0);
  const prepIdx = boot.indexOf('if (typeof hooks.prepareWasm === \'function\') await hooks.prepareWasm(cfg);');
  const modIdx = boot.indexOf('m = await Module(cfg);');
  assert.ok(prepIdx > 0 && modIdx > prepIdx, 'hooks.prepareWasm(cfg) runs immediately before Module(cfg)');
  const relIdx = boot.indexOf('releasePortableBoot();');
  const runBootIdx = boot.indexOf('m._isaac_run_boot(1)');
  assert.ok(relIdx > 0 && runBootIdx > relIdx, 'releasePortableBoot() frees Stream A chunks before _isaac_run_boot(1)');
});

test('R35: recipe.js rejects cleanly when WebCodecs AudioDecoder is unavailable', async () => {
  const src = readFileSync(join(root, 'scripts', 'recomp', 'web', 'recipe.js'), 'utf8');
  const ctx = { Uint8Array, Uint16Array, Uint32Array, Int16Array, Float32Array, DataView, ArrayBuffer, Promise, Error, Math };
  new Script(src).runInNewContext(ctx);
  // Minimal valid v2 recipe with 1 head + 1 segment (kind 1) containing 1 Vorbis part (kind 3) and 1 packet
  const bytes = [];
  const u8 = (v) => bytes.push(v & 255);
  const u16 = (v) => { u8(v); u8(v >>> 8); };
  const u32 = (v) => { u8(v); u8(v >>> 8); u8(v >>> 16); u8(v >>> 24); };
  u8(82); u8(87); u8(2);      // "RW", version 2
  u32(4); u16(1);             // outLen=4, nseg=1
  u8(1);                      // 1 head
  u8(1); u32(44100); u32(2); u8(1); u8(2); // ch=1, rate=44100, desc=[1,2]
  u8(1);                      // segment kind 1
  u32(4); u32(1); u8(0); u16(1); // segLen=4, key=1, skip=0, nparts=1
  u8(3);                      // part kind 3 (Vorbis)
  u8(1); u32(2); u32(0); u32(4); u32(0); u8(0); u32(1); u32(2); // ch=1, fr=2, sk=0, tk=4, lead=0, hidx=0, npk=1, vcl=2
  u8(1); u8(0xaa);            // 1 packet of length 1 (LEB128 1, byte 0xaa)
  await assert.rejects(
    () => ctx.isaacRecipeDecode(new Uint8Array(bytes)),
    /WebCodecs AudioDecoder \(Vorbis\) is not supported/,
  );
});

test('R36 #36: compilePortableWasm catches compileStreaming ReadableStream error and falls back to bytesFor + WebAssembly.compile', async () => {
  const source = playSourceForVm();
  const { elements, document } = buildPlayDom();
  const rawBuf = new ArrayBuffer(16);
  const rawView = new Uint8Array(rawBuf);
  const fakeModule = { tag: 'fallback-after-stream-fail' };
  let bytesForCalls = 0, compileCalls = 0;
  const window = {
    __isaacPortableData: {},
    isaacPortable: {
      manifest: { files: [{ path: 'boot.wasm', size: 16 }] },
      index: [],
      progress: () => ({ received: 16, total: 16 }),
      lastStreamError: 'piece 0:0: HTTP 503',
      streamFor: () => new ReadableStream({ pull(c) { c.error(new Error('piece 0:0: HTTP 503')); } }),
      bytesFor: async () => { bytesForCalls += 1; return rawView; },
    },
    addEventListener() {},
    isaacLog: [],
  };
  function FakeMemory(desc) { this.desc = desc; }
  function FakeModule() {}
  FakeModule.imports = () => [{ module: 'env', name: 'memory', kind: 'memory' }];
  const context = {
    window, document, location: new URL('https://game.invalid/play.html'),
    navigator: { deviceMemory: 8, userAgent: 'Mozilla/5.0 (X11; CrOS x86_64) Chrome/150.0.0.0' },
    URL, URLSearchParams, TextEncoder, TextDecoder, Response, ReadableStream, console,
    performance: { now: () => 0 },
    WebAssembly: {
      Suspending() {}, promising: (fn) => fn,
      Memory: FakeMemory,
      Module: FakeModule,
      compileStreaming: async () => {
        throw new Error('WebAssembly compilation aborted: Network error: Failed to read from a ReadableStream.');
      },
      compile: async (bytes) => { compileCalls += 1; assert.equal(bytes.byteLength, 16); return fakeModule; },
    },
    fetch: async () => { throw new Error('unexpected fetch'); },
    requestAnimationFrame: () => {},
    setInterval: () => {},
    __importBoot: async () => {},
    createEditFileMenu: () => ({ isOpen: () => false, setFps() {}, setScreen() {} }),
    createPaperMenu: () => ({}),
    createModsMenu: () => ({ isOpen: () => false }),
    createMenuTag: () => ({ setShown() {}, hit: () => false }),
    createModBrowser: () => ({ isOpen: () => false }),
    createTouchControls: () => ({ destroy() {} }),
    createPackStore: () => ({}), createPackDownloader: () => ({}), createModUpdater: () => ({ start() {} }),
    sampleReadout: () => ({ speed: null }),
  };
  await new Script(`(async () => {\n${source}\n})()`).runInNewContext(context);

  const cfg = {};
  await window.isaacPageHooks.prepareWasm(cfg);
  assert.equal(bytesForCalls, 1, 'falls back to portable.bytesFor("boot.wasm") after compileStreaming failure');
  assert.equal(compileCalls, 1, 'compiles buffered bytes via WebAssembly.compile');
  assert.equal(window.isaacWasmStreamed, false);
  if (typeof ArrayBuffer.prototype.transfer === 'function') {
    assert.equal(rawBuf.detached, true, 'detaches fallback ArrayBuffer before WebAssembly.Memory');
  }
  assert.ok(window.isaacLog.some((l) => l.includes('piece 0:0: HTTP 503')), 'records underlying stream error in isaacLog');
  assert.equal(elements.get('error').hidden, true, 'page recovers cleanly without showing error panel');
});

test('R38 #28/#37: coop_menu.mjs 2D arrow nav, save unlocks, 5s countdown, PLAY NOW launch, 1080p HD, and 0-frame Steam-error elimination', async () => {
  const { extractCoopCode, sanitizeJoinDraft, buildCoopMenuModel, shouldAutoStartLobby } = await import('../scripts/recomp/web/coop_menu.mjs');
  const { DEFAULT_UNLOCKED_MASK, buildUnlockMask } = await import('../scripts/recomp/web/coop.mjs');

  assert.equal(extractCoopCode('ab3k9p'), 'AB3K9P');
  assert.equal(extractCoopCode('AB3-K9P'), 'AB3K9P');
  assert.equal(extractCoopCode('https://tboi.online/?coop=ab3k9p&foo=1'), 'AB3K9P');
  assert.equal(extractCoopCode('short'), null);
  assert.equal(sanitizeJoinDraft('https://tboi.online/?coop=xy2345'), 'XY2345');
  assert.equal(sanitizeJoinDraft('ab-3!'), 'AB3');

  const idle = buildCoopMenuModel({ snap: { hosting: false, connecting: false, fps: 60, quality: '1080p60', peers: [] }, joinCode: 'AB3K' });
  assert.equal(idle.mode, 'idle');
  assert.equal(idle.title, 'MULTIPLAYER');
  assert.deepEqual(idle.rows.map((r) => r.id), ['host', 'join', 'back']);
  assert.equal(idle.rows[1].label, 'JOIN: AB3K');

  const hosted = buildCoopMenuModel({
    snap: {
      hosting: true, code: 'AB3K9P', inviteUrl: 'https://tboi.online/?coop=AB3K9P', fps: 60, quality: '1080p60',
      peers: [{ id: 'p2', slot: 1, name: 'Player 2', state: 'connected', rttMs: 14.2 }],
    },
    slots: [
      { idx: 0, tainted: false, ready: true },
      { idx: 7, tainted: false, ready: true },
      { idx: 0, tainted: false, ready: false },
      { idx: 0, tainted: false, ready: false },
    ],
    unlockMask: buildUnlockMask((id) => id === 7),
    difficulty: 1,
    countdownSec: 5,
  });
  assert.equal(hosted.mode, 'lobby');
  assert.equal(hosted.codeBanner, 'PARTY  A B 3 K 9 P');
  assert.equal(hosted.qualityLabel, '1080P 60');
  assert.equal(hosted.difficulty, 1);
  assert.equal(hosted.countdownSec, 5);
  assert.equal(hosted.allReady, true);
  assert.equal(hosted.cards.length, 4);
  assert.equal(hosted.cards[0].host, true);
  assert.equal(hosted.cards[0].character.name, 'ISAAC');
  assert.equal(hosted.cards[0].unlocked, true);
  assert.equal(hosted.cards[0].ready, true);
  assert.equal(hosted.cards[1].occupied, true);
  assert.equal(hosted.cards[1].character.name, 'AZAZEL');
  assert.equal(hosted.cards[1].unlocked, true);
  assert.equal(hosted.cards[1].rttMs, 14);
  assert.equal(hosted.cards[1].ready, true);
  assert.equal(hosted.cards[2].occupied, false);
  assert.equal(hosted.cards[3].occupied, false);

  // Fresh save blocks locked character (Azazel) from being ready or triggering auto-start
  const lockedLobby = buildCoopMenuModel({
    snap: {
      hosting: true, code: 'AB3K9P', inviteUrl: 'https://tboi.online/?coop=AB3K9P', fps: 60, quality: '1080p60',
      peers: [{ id: 'p2', slot: 1, name: 'Player 2', state: 'connected', rttMs: 10 }],
    },
    slots: [
      { idx: 0, tainted: false, ready: true },
      { idx: 7, tainted: false, ready: true },
      { idx: 0, tainted: false, ready: false },
      { idx: 0, tainted: false, ready: false },
    ],
    unlockMask: DEFAULT_UNLOCKED_MASK,
  });
  assert.equal(lockedLobby.cards[1].unlocked, false);
  assert.equal(lockedLobby.cards[1].ready, false);
  assert.equal(shouldAutoStartLobby(lockedLobby.cards), false);

  // Solo lobby (0 connected guests) never triggers 5s auto-start countdown
  const soloLobby = buildCoopMenuModel({
    snap: { hosting: true, code: 'AB3K9P', inviteUrl: 'https://tboi.online/?coop=AB3K9P', fps: 60, quality: '1080p60', peers: [] },
    slots: [{ idx: 0, tainted: false, ready: true }, { idx: 0 }, { idx: 0 }, { idx: 0 }],
    baseHref: 'file:///C:/Users/Cain/Downloads/index.html',
  });
  assert.equal(shouldAutoStartLobby(soloLobby.cards), false);
  assert.equal(soloLobby.shareMode, 'code', 'local file:// lobby switches to COPY CODE mode');
  assert.equal(soloLobby.shareLabel, 'COPY CODE');
  assert.equal(soloLobby.shareText, 'AB3K9P');

  const httpLobby = buildCoopMenuModel({
    snap: { hosting: true, code: 'AB3K9P', inviteUrl: 'https://chiikabu.github.io/boi-portable/?coop=AB3K9P', fps: 60, quality: '1080p60', peers: [] },
    slots: [{ idx: 0 }, { idx: 0 }, { idx: 0 }, { idx: 0 }],
    baseHref: 'https://chiikabu.github.io/boi-portable/',
  });
  assert.equal(httpLobby.shareMode, 'link', 'https:// lobby keeps COPY LINK mode');
  assert.equal(httpLobby.shareLabel, 'COPY LINK');
  assert.equal(httpLobby.shareText, 'https://chiikabu.github.io/boi-portable/?coop=AB3K9P');

  // Structural invariants across play.mjs, play.html, boot_web.mjs
  const play = readFileSync(join(root, 'scripts', 'recomp', 'web', 'play.mjs'), 'utf8');
  const html = readFileSync(join(root, 'scripts', 'recomp', 'web', 'play.html'), 'utf8');
  const boot = readFileSync(join(root, 'scripts', 'recomp', 'web', 'boot_web.mjs'), 'utf8');
  assert.ok(play.includes('const ONLINE_SCREEN = 19;'), 'Multiplayer tab binds to ONLINE_SCREEN = 19');
  assert.ok(play.includes('pendingMenuContains(ONLINE_SCREEN)'), 'play.mjs intercepts pending ONLINE_SCREEN=19 before first OnlineMenu paint');
  assert.ok(play.includes('syncOnlineMenu();'), 'play.mjs runs syncOnlineMenu synchronously inside hooks.onPresent');
  assert.ok(play.includes('coopMenu.preload()'), 'play.mjs preloads coopMenu art on gameReady');
  assert.ok(play.includes('coopHost.setOverlaySource('), 'play.mjs streams live 4P lobby canvas to guests');
  assert.ok(play.includes('_isaac_coop_queue_spawn') && play.includes('_isaac_coop_slot_active') && play.includes('_isaac_coop_in_run'),
    'play.mjs wires native real-player auto-spawn exports');
  assert.ok(play.includes('_isaac_coop_char_unlocked') && play.includes('_isaac_coop_start_run'),
    'play.mjs wires R38 native character unlock check and direct PLAY NOW run launch');
  assert.ok(play.includes('createCoopMenu({'), 'play.mjs uses Steam-style coop_menu.mjs');
  assert.ok(!play.includes('coopTag') && !play.includes('coop-dialog') && !play.includes('coop-badge'),
    'ZERO ESC pause menu co-op tag, ZERO dark HTML dialog, ZERO floating badge');
  assert.ok(!html.includes('#coop-dialog') && !html.includes('#coop-badge'), 'play.html has zero dark dialog or floating badge CSS');
  assert.ok(html.includes('#coop-video') && html.includes('image-rendering: pixelated'), 'play.html styles guest video pixel-crisp');
  assert.ok(html.includes('#coop-guest-hud.is-idle') && html.includes('#coop-guest-picker'), 'play.html styles auto-hiding top-center guest pill and mid-run picker');
  assert.ok(play.includes('if (coopHost && typeof coopHost.onPresent === \'function\') coopHost.onPresent();'),
    'play.mjs wires coopHost.onPresent() synchronously inside hooks.onPresent');
  assert.ok(boot.includes('if (hasRemote) padIdleFrame = -1;'), 'boot_web.mjs bypasses padIdleFrame when remote guests are attached');
  assert.ok(boot.includes('done.presented = Math.max(presented, window.isaacFrame | 0);'), 'boot_web.mjs records live presented frame count');
});

test('R39 #40/#41/#42: 2 GB 128 MiB Wasm cascade, offline mod-blame prevention, and MessageChannel yield cap', async () => {
  const source = playSourceForVm();

  // 1. Issue #41: 2 GB Android tablet (deviceMemory=2) cascades cleanly all the way down to 128/256 MiB (2048/4096 pages)
  {
    const { elements, document } = buildPlayDom();
    const memAttempts = [];
    const fakeModule = { tag: 'fire-hd-2gb' };
    const window = {
      __isaacPortableData: {},
      isaacPortable: {
        manifest: { files: [{ path: 'boot.wasm', size: 16 }] },
        index: [],
        progress: () => ({ received: 16, total: 16 }),
        bytesFor: async () => new Uint8Array(16),
      },
      addEventListener() {},
      isaacLog: [],
    };
    function FakeMemory(desc) {
      memAttempts.push([desc.initial, desc.maximum]);
      if (desc.maximum > 4096) throw new RangeError('WebAssembly.Memory(): could not allocate memory');
      this.desc = desc;
    }
    function FakeModule() {}
    FakeModule.imports = () => [{ module: 'env', name: 'memory', kind: 'memory' }];
    const context = {
      window, document, location: new URL('https://tboi.online/'),
      navigator: { deviceMemory: 2, userAgent: 'Mozilla/5.0 (Linux; Android 11; KFTUWI) Chrome/137.0.0.0', onLine: true },
      URL, URLSearchParams, TextEncoder, TextDecoder, console,
      performance: { now: () => 0 },
      WebAssembly: { Suspender() {}, Suspending() {}, promising: (fn) => fn, Memory: FakeMemory, Module: FakeModule, compile: async () => fakeModule },
      fetch: async () => { throw new Error('unexpected fetch'); },
      requestAnimationFrame: () => {}, setInterval: () => {}, __importBoot: async () => {},
      createEditFileMenu: () => ({ isOpen: () => false, setFps() {}, setScreen() {} }),
      createPaperMenu: () => ({}), createModsMenu: () => ({ isOpen: () => false }),
      createMenuTag: () => ({ setShown() {}, hit: () => false }), createModBrowser: () => ({ isOpen: () => false }),
      createTouchControls: () => ({ destroy() {} }),
      createPackStore: () => ({}), createPackDownloader: () => ({}), createModUpdater: () => ({ start() {} }),
      sampleReadout: () => ({ speed: null }),
    };
    await new Script(`(async () => {\n${source}\n})()`).runInNewContext(context);
    const cfg = {};
    await window.isaacPageHooks.prepareWasm(cfg);
    assert.deepEqual(memAttempts, [[2560, 8192], [2304, 6144], [2048, 5120], [2048, 4096]]);
    assert.deepEqual({ ...window.isaacWasmMemoryStats }, {
      initialPages: 2048, maximumPages: 4096, initialMiB: 128, maximumMiB: 256, lowRam: true, lowRamTier: 2, retries: 3,
    });
    assert.equal(elements.get('error').hidden, true);
  }

  // 2. Issue #42: offline boot with enabled mods NEVER sets BOOT_MARK before onModsSeeding and NEVER blames mods
  {
    const { elements, document } = buildPlayDom();
    const store = new Map();
    const localStorage = {
      getItem: (k) => (store.has(k) ? store.get(k) : null),
      setItem: (k, v) => { store.set(k, String(v)); },
      removeItem: (k) => { store.delete(k); },
    };
    const fakeModDb = {
      objectStoreNames: { contains: () => true },
      close() {},
      transaction() {
        return {
          objectStore() {
            const req = {};
            queueMicrotask(() => { req.result = [{ id: 'eid', name: 'EID', enabled: true }]; if (req.onsuccess) req.onsuccess(); });
            return { getAll: () => req };
          },
        };
      },
    };
    const window = {
      __isaacPortableData: {},
      isaacPortable: {
        manifest: { files: [{ path: 'boot.wasm', size: 16 }] },
        index: [],
        progress: () => ({ received: 0, total: 16 }),
        bytesFor: async () => { throw new TypeError('Failed to fetch'); },
      },
      addEventListener() {},
      isaacLog: [],
    };
    const context = {
      window, document, localStorage, location: new URL('https://tboi.online/'),
      navigator: { deviceMemory: 8, userAgent: 'Chrome/137', onLine: false },
      indexedDB: { databases: async () => [{ name: 'isaac-mods' }] },
      URL, URLSearchParams, TextEncoder, TextDecoder, console,
      performance: { now: () => 0 },
      WebAssembly: { Suspending() {}, promising: (fn) => fn, Memory: function () {}, Module: { imports: () => [] }, compile: async () => ({}) },
      fetch: async () => { throw new TypeError('Failed to fetch'); },
      requestAnimationFrame: () => {}, setInterval: () => {}, __importBoot: async () => {},
      MODS_DB: 'isaac-mods',
      openModDb: async () => fakeModDb,
      listMods: async () => [{ id: 'eid', name: 'EID', enabled: true }],
      createEditFileMenu: () => ({ isOpen: () => false, setFps() {}, setScreen() {} }),
      createPaperMenu: () => ({}), createModsMenu: () => ({ isOpen: () => false }),
      createMenuTag: () => ({ setShown() {}, hit: () => false }), createModBrowser: () => ({ isOpen: () => false }),
      createTouchControls: () => ({ destroy() {} }),
      createPackStore: () => ({}), createPackDownloader: () => ({}), createModUpdater: () => ({ start() {} }),
      sampleReadout: () => ({ speed: null }),
    };
    await new Script(`(async () => {\n${source}\n})()`).runInNewContext(context);
    assert.equal(localStorage.getItem('isaac-boot-with-mods'), null, 'BOOT_MARK is NOT set before mods actually seed');

    // Offline Wasm load failure shows clean offline message and never offers "Reload without mods"
    await assert.rejects(() => window.isaacPageHooks.prepareWasm({}), /Failed to fetch/);
    assert.equal(elements.get('error').hidden, false);
    assert.equal(elements.get('error-title').textContent, 'You appear to be offline');
    assert.equal(elements.get('nomods-btn').hidden, true, 'offline failure never shows Reload without mods');
    assert.equal(localStorage.getItem('isaac-boot-with-mods'), null, 'offline failure leaves BOOT_MARK cleared');

    // Once Wasm succeeds and boot_web enters seed mods, hooks.onModsSeeding arms BOOT_MARK
    await window.isaacPageHooks.onModsSeeding();
    assert.ok(localStorage.getItem('isaac-boot-with-mods'), 'hooks.onModsSeeding arms BOOT_MARK right before mod seeding');
  }

  // 3. Issue #40/#41/#42 structural & yield-pacing contracts in boot_web.mjs and play.mjs
  const boot = readFileSync(join(root, 'scripts', 'recomp', 'web', 'boot_web.mjs'), 'utf8');
  const play = readFileSync(join(root, 'scripts', 'recomp', 'web', 'play.mjs'), 'utf8');
  assert.ok(boot.includes("cfg.ENV.ISAAC_LOW_RAM = String(readerPolicy.tier);") && effectiveLowRamTier(null, null, { deviceMemory: 2 }) === 2, 'boot_web.mjs sets ISAAC_LOW_RAM=2 on <=2 GB devices');
  assert.ok(boot.includes('hooks.onModsSeeding'), 'boot_web.mjs invokes hooks.onModsSeeding right before seedMods');
  assert.ok(boot.includes('[mods] offline: skipped uncached mod file ${src}'), 'boot_web.mjs skips uncached offline packed mod files without fatal lazy pread FAILED');
  assert.ok(boot.includes('M.isaacYieldMcRun = 0;') && boot.includes('work < 15 || lowRamYield || mcRun >= 1'),
    'boot_web.mjs caps consecutive MessageChannel yields at 1 and yields to rAF on low-RAM');
  assert.ok(play.includes('lowRamTier() < 2') && play.includes('lowRamTier() === 1 ? 24 : 8'),
    'play.mjs disables #ambient on <=2 GB (or escalated low-RAM) and throttles 4 GB mobile #ambient to every 24th present');
});

test('R40 #47: boot_web.mjs serves unpacked mod assets via JS-backed lazy ranged pread (zero Wasm malloc)', () => {
  const boot = readFileSync(join(root, 'scripts', 'recomp', 'web', 'boot_web.mjs'), 'utf8');
  assert.ok(boot.includes('const modLazyFiles = new Map();'), 'modLazyFiles map exists');
  assert.ok(boot.includes('cfg.isaacLazyRanged = (src) => modLazyFiles.has(src) || !!(packedMods && packedMods.owns(src));'),
    'isaacLazyRanged covers both unpacked lazy mod files and packed mods');
  assert.ok(boot.includes('const lazyMod = modLazyFiles.get(src);'), 'isaacLazyPread serves modLazyFiles synchronously');
  assert.ok(boot.includes('if (isRgonPeek || bytes.length < 4096)') && boot.includes('ok = seedLazyMod(path, bytes);'),
    'large/non-rgon mod files seed lazily outside Wasm linear memory with OOM fallback');
});

test('R41 #50: boot_web.mjs F5-F12 + nav keys, direct mousedown coords, isaacInjectMouse LMB/RMB, and bundling', () => {
  const page = liveInputPage();

  // 1. F5-F12 and Insert/Delete/Home/End/PageUp/PageDown map cleanly on physical & injected paths
  const expectedKeys = [
    ['F5', 'f5', 0x74, 0x3F],
    ['F6', 'f6', 0x75, 0x40],
    ['F7', 'f7', 0x76, 0x41],
    ['F8', 'f8', 0x77, 0x42],
    ['F9', 'f9', 0x78, 0x43],
    ['F10', 'f10', 0x79, 0x44],
    ['F11', 'f11', 0x7A, 0x57],
    ['F12', 'f12', 0x7B, 0x58],
    ['Insert', 'insert', 0x2D, 0x152],
    ['Delete', 'delete', 0x2E, 0x153],
    ['Home', 'home', 0x24, 0x147],
    ['End', 'end', 0x23, 0x14F],
    ['PageUp', 'pageup', 0x21, 0x149],
    ['PageDown', 'pagedown', 0x22, 0x151],
  ];
  for (const [code, name, vk, sc] of expectedKeys) {
    page.key(code, true);
    page.key(code, false);
    assert.deepEqual(page.drain(), [[1, vk, sc, 1], [1, vk, sc, 0]], `physical ${code}`);
    page.inject(name, true, 'touch-kbd');
    page.inject(name, false, 'touch-kbd');
    assert.deepEqual(page.drain(), [[1, vk, sc, 1], [1, vk, sc, 0]], `injected ${name}`);
  }

  // 2. Direct mousedown/mouseup emits [2, x, y, 0] immediately before [3, btn, down, 0] (no stale coords)
  // liveInputPage rect is { left: 10, top: 20, width: 960, height: 540 }
  page.canvas.dispatch('mousedown', { clientX: 490, clientY: 290, button: 0, preventDefault() {} });
  page.canvas.dispatch('mouseup', { clientX: 490, clientY: 290, button: 0, preventDefault() {} });
  assert.deepEqual(page.drain(), [
    [2, 480, 270, 0],
    [3, 0, 1, 0],
    [2, 480, 270, 0],
    [3, 0, 0, 0],
  ], 'direct canvas mousedown/mouseup emits coords before button edge');

  page.canvas.dispatch('mousedown', { clientX: 250, clientY: 155, button: 2, preventDefault() {} });
  page.canvas.dispatch('mouseup', { clientX: 250, clientY: 155, button: 2, preventDefault() {} });
  assert.deepEqual(page.drain(), [
    [2, 240, 135, 0],
    [3, 1, 1, 0],
    [2, 240, 135, 0],
    [3, 1, 0, 0],
  ], 'direct canvas right-click maps button 2 -> native RMB 1 with coords first');

  // 3. window.isaacInjectMouse maps 480x270 -> 960x540, emits [2, cx, cy, 0] before [3, btn, down, 0], supports LMB 0 and RMB 2
  assert.equal(typeof page.window.isaacInjectMouse, 'function');
  page.window.isaacInjectMouse(240, 135, 0, true);
  page.window.isaacInjectMouse(240, 135, 0, false);
  assert.deepEqual(page.drain(), [
    [2, 480, 270, 0],
    [3, 0, 1, 0],
    [2, 480, 270, 0],
    [3, 0, 0, 0],
  ], 'isaacInjectMouse LMB emits scaled coords before click');

  page.window.isaacInjectMouse(120, 67.5, 2, true);
  page.window.isaacInjectMouse(120, 67.5, 2, false);
  assert.deepEqual(page.drain(), [
    [2, 240, 135, 0],
    [3, 1, 1, 0],
    [2, 240, 135, 0],
    [3, 1, 0, 0],
  ], 'isaacInjectMouse RMB (btn=2) emits scaled coords before native RMB (1)');

  // Move-only (no button) and clamping
  page.window.isaacInjectMouse(-20, 500);
  assert.deepEqual(page.drain(), [[2, 0, 540, 0]], 'move-only clamps to canvas bounds');

  // 4. Bundling & play wiring invariants
  const portable = readFileSync(join(root, 'scripts', 'recomp', 'assets', 'portable.py'), 'utf8');
  const ship = readFileSync(join(root, 'scripts', 'recomp', 'assets', 'ship.py'), 'utf8');
  const play = readFileSync(join(root, 'scripts', 'recomp', 'web', 'play.mjs'), 'utf8');
  const html = readFileSync(join(root, 'scripts', 'recomp', 'web', 'play.html'), 'utf8');
  assert.ok(portable.includes('"touch_keyboard.mjs", "touch_controls.mjs"'), 'portable.py MODULES includes touch_keyboard.mjs');
  assert.ok(portable.includes("'touch_keyboard.mjs', 'touch_controls.mjs'"), 'portable.py MODULE_LOADER_JS orders touch_keyboard.mjs before touch_controls.mjs');
  assert.ok(ship.includes('"touch_keyboard.mjs", "touch_controls.mjs"'), 'ship.py PAGE_FILES includes touch_keyboard.mjs');
  assert.ok(play.includes('const consoleUsable = true;') && play.includes('window.isaacTouchKeyboard = {'), 'play.mjs enables console on touch and exposes isaacTouchKeyboard');
  assert.ok(html.includes('.touch-kbd-drawer') && html.includes('.touch-kbd-toggle'), 'play.html styles touch keyboard drawer and HUD toggle');
});

test('R42 #52: 4 GB ARM Chromebook Wasm cascade down to 128/128 MiB, pre-compile Memory reservation, LOW_RAM=2 escalation, and deferred low-RAM reader', async () => {
  const source = playSourceForVm();

  // 1. CrOS 4 GB (tier 1) cascades all the way down to 128/128 MiB (2048/2048 pages),
  //    reserves WebAssembly.Memory BEFORE compilePortableWasm(), and auto-escalates ISAAC_LOW_RAM=2.
  {
    const { elements, document } = buildPlayDom();
    const order = [];
    const memAttempts = [];
    const fakeModule = { tag: 'cros-4gb' };
    const window = {
      __isaacPortableData: {},
      isaacPortable: {
        manifest: { files: [{ path: 'boot.wasm', size: 16 }] },
        index: [],
        progress: () => ({ received: 16, total: 16 }),
        bytesFor: async () => { order.push('bytesFor'); return new Uint8Array(16); },
      },
      addEventListener() {},
      isaacLog: [],
    };
    function FakeMemory(desc) {
      if (memAttempts.length === 0) order.push('memory');
      memAttempts.push([desc.initial, desc.maximum]);
      if (desc.maximum > 2048) throw new RangeError('WebAssembly.Memory(): could not allocate memory');
      this.desc = desc;
    }
    function FakeModule() {}
    FakeModule.imports = () => [{ module: 'env', name: 'memory', kind: 'memory' }];
    const context = {
      window, document, location: new URL('https://tboi.online/'),
      navigator: { deviceMemory: 4, hardwareConcurrency: 8, userAgent: 'Mozilla/5.0 (X11; CrOS x86_64 14541.0.0) AppleWebKit/537.36 Chrome/150.0.0.0 Safari/537.36', onLine: true },
      URL, URLSearchParams, TextEncoder, TextDecoder, console,
      performance: { now: () => 0 },
      WebAssembly: {
        Suspending() {}, promising: (fn) => fn,
        Memory: FakeMemory, Module: FakeModule,
        compile: async () => { order.push('compile'); return fakeModule; },
      },
      fetch: async () => { throw new Error('unexpected fetch'); },
      requestAnimationFrame: () => {}, setInterval: () => {}, __importBoot: async () => {},
      createEditFileMenu: () => ({ isOpen: () => false, setFps() {}, setScreen() {} }),
      createPaperMenu: () => ({}), createModsMenu: () => ({ isOpen: () => false }),
      createMenuTag: () => ({ setShown() {}, hit: () => false }), createModBrowser: () => ({ isOpen: () => false }),
      createTouchControls: () => ({ destroy() {} }),
      createPackStore: () => ({}), createPackDownloader: () => ({}), createModUpdater: () => ({ start() {} }),
      sampleReadout: () => ({ speed: null }),
    };
    await new Script(`(async () => {\n${source}\n})()`).runInNewContext(context);
    const cfg = { ENV: {} };
    await window.isaacPageHooks.prepareWasm(cfg);
    assert.deepEqual(order, ['memory', 'bytesFor', 'compile'], 'reserves WebAssembly.Memory BEFORE compiling boot.wasm');
    assert.deepEqual(memAttempts, [
      [2560, 12288], [2560, 8192], [2304, 6144], [2048, 5120], [2048, 4096],
      [2048, 3584], [2048, 3072], [2048, 2560], [2048, 2304], [2048, 2048],
    ], '4 GB tier cascades cleanly from 160/768 MiB down to 128/128 MiB');
    assert.deepEqual({ ...window.isaacWasmMemoryStats }, {
      initialPages: 2048, maximumPages: 2048, initialMiB: 128, maximumMiB: 128, lowRam: true, lowRamTier: 2, retries: 9,
    });
    assert.equal(cfg.ENV.ISAAC_LOW_RAM, '2', 'maximumMiB <= 320 auto-escalates ISAAC_LOW_RAM=2');
    assert.equal(elements.get('error').hidden, true);
  }

  // 2. Retryable non-RangeError memory error cascades, and total exhaustion includes actionable tip
  {
    const { elements, document } = buildPlayDom();
    let tries = 0;
    const window = {
      __isaacPortableData: {},
      isaacPortable: {
        manifest: { files: [{ path: 'boot.wasm', size: 16 }] },
        index: [],
        progress: () => ({ received: 16, total: 16 }),
        bytesFor: async () => new Uint8Array(16),
      },
      addEventListener() {},
      isaacLog: [],
    };
    function AlwaysOomMemory() {
      tries += 1;
      throw new Error('could not allocate memory');
    }
    function FakeModule() {}
    FakeModule.imports = () => [{ module: 'env', name: 'memory', kind: 'memory' }];
    const context = {
      window, document, location: new URL('https://tboi.online/'),
      navigator: { deviceMemory: 2, userAgent: 'Chrome/150', onLine: true },
      URL, URLSearchParams, TextEncoder, TextDecoder, console,
      performance: { now: () => 0 },
      WebAssembly: { Suspending() {}, promising: (fn) => fn, Memory: AlwaysOomMemory, Module: FakeModule, compile: async () => ({}) },
      fetch: async () => { throw new Error('unexpected fetch'); },
      requestAnimationFrame: () => {}, setInterval: () => {}, __importBoot: async () => {},
      createEditFileMenu: () => ({ isOpen: () => false, setFps() {}, setScreen() {} }),
      createPaperMenu: () => ({}), createModsMenu: () => ({ isOpen: () => false }),
      createMenuTag: () => ({ setShown() {}, hit: () => false }), createModBrowser: () => ({ isOpen: () => false }),
      createTouchControls: () => ({ destroy() {} }),
      createPackStore: () => ({}), createPackDownloader: () => ({}), createModUpdater: () => ({ start() {} }),
      sampleReadout: () => ({ speed: null }),
    };
    await new Script(`(async () => {\n${source}\n})()`).runInNewContext(context);
    await assert.rejects(() => window.isaacPageHooks.prepareWasm({}), /tried 160\/512 down to 128\/128 MiB.*closing other tabs/);
    assert.equal(tries, 9, 'cascades through all 9 tiers on /could not allocate/i errors');
    assert.equal(elements.get('error').hidden, false);
  }

  // 3. boot_web.mjs defers startReader() on low-RAM/CrOS until after Module(cfg) and caps CrOS 4 GB / <=320 MiB decoders to 0
  const boot = readFileSync(join(root, 'scripts', 'recomp', 'web', 'boot_web.mjs'), 'utf8');
  assert.equal(boot.match(/\bstartReader\(\);/g).length, 1, 'no eager reader before memory reservation');
  const modIdx = boot.indexOf('m = await Module(cfg);');
  const postIdx = boot.indexOf('startReader();');
  assert.ok(modIdx > 0 && postIdx > modIdx, 'deferred startReader() runs after Module(cfg) succeeds');
  assert.ok(boot.includes('/CrOS/i.test(uaReader)') && boot.includes('noHelpers = readerPolicy.tier >= 2') && effectiveLowRamTier(null, { maximumMiB: 320 }) === 2,
    'helper decoder workers are capped to 0 on <=4 GB CrOS and <=320 MiB memory caps');
});
﻿
test('R44 JSPI yield has a single cancellable rAF, including the high-refresh wait', async () => {
  const boot = readFileSync(join(root, 'scripts/recomp/web/boot_web.mjs'), 'utf8');
  const frames = new Map(), timers = new Map(), cancelled = [];
  let sequence = 0;
  const M = {}, info = { env: { __asyncjs__isaac_yield_js: true } };
  const ctx = {
    window: {}, document: { hidden: false }, m: M, cfg: { ENV: {} }, info,
    WebAssembly: { Suspending: function (fn) { return fn; } },
    requestAnimationFrame(fn) { frames.set(++sequence, fn); return sequence; },
    cancelAnimationFrame(id) { cancelled.push(id); frames.delete(id); },
    setTimeout(fn, ms) { timers.set(++sequence, { fn, ms }); return sequence; },
    clearTimeout(id) { timers.delete(id); },
    MessageChannel: class {
      port1 = {};
      port2 = { postMessage: () => this.port1.onmessage() };
    },
  };
  new Script(boot.slice(boot.indexOf('let guestResumeWaiters'), boot.indexOf('const cfg = {')) + '\nwrapYieldImport(info);').runInNewContext(ctx);
  const run = info.env.__asyncjs__isaac_yield_js;
  const expire = (ms) => {
    assert.equal(timers.size, 1);
    const [id, t] = [...timers][0];
    assert.equal(t.ms, ms); timers.delete(id); t.fn();
  };
  const fire = (ts) => {
    assert.equal(frames.size, 1);
    const [id, fn] = [...frames][0];
    frames.delete(id); fn(ts);
  };
  assert.equal(await run(18), 0);
  let pending = run(18);
  fire(100);
  assert.equal(await pending, 1);
  assert.equal(M.isaacRafLast, 100);
  assert.equal(timers.size, 0);
  Object.assign(M, { isaacRafPeriod: 8, isaacHighHz: 4, isaacNextPresentTs: 116 });
  pending = run(1);
  fire(108);
  await new Promise(setImmediate);
  assert.equal(frames.size, 1);
  expire(100);
  assert.equal(await pending, 1);
  assert.equal(frames.size, 0);
  assert.equal(M.isaacRafLast, 108);
  ctx.cfg.ENV.ISAAC_LOW_RAM = '2';
  for (let i = 1; i <= 3; i++) {
    pending = run(30);
    assert.equal(frames.size, 1);
    expire(250);
    assert.equal(await pending, 1);
    assert.equal(frames.size, 0);
    assert.equal(M.isaacYieldNoRaf, i);
    assert.equal(ctx.window.isaacYieldNoRaf, i);
  }
  assert.equal(cancelled.length, 4);
  ctx.window.isaacSetGuestPaused(true);
  pending = run(10);
  assert.equal(timers.size + frames.size, 0);
  ctx.window.isaacSetGuestPaused(false);
  assert.equal(await pending, 1);
  ctx.document.hidden = true;
  pending = run(10);
  assert.equal(frames.size, 0);
  expire(250);
  assert.equal(await pending, 1);
  assert.equal(M.isaacYieldNoRaf, 3);
});

test('R44 slot picker cancel and click errors release both listeners and leave saves alone', async () => {
  const play = playSourceForVm();
  const handlers = new Map();
  let opens = 0;
  const input = {
    addEventListener(type, fn) { assert.ok(!handlers.has(type)); handlers.set(type, fn); },
    removeEventListener(type, fn) { assert.equal(handlers.get(type), fn); handlers.delete(type); },
    click() {},
  };
  const ctx = { $: () => input, openStore() { opens++; return null; }, console: { log() {} } };
  const pick = new Script(play.slice(play.indexOf('async function importSlot('), play.indexOf('\n}', play.indexOf('async function importSlot(')) + 2) + '\nimportSlot').runInNewContext(ctx);
  for (const event of ['cancel', 'change', 'cancel']) {
    const pending = pick(1);
    assert.equal(handlers.size, 2);
    handlers.get(event)();
    assert.equal(await pending, 'NO FILE CHOSEN');
    assert.equal(handlers.size, 0);
  }
  input.click = () => { throw new Error('blocked'); };
  await assert.rejects(pick(1), /blocked/);
  assert.equal(handlers.size + opens, 0);
  input.click = () => {};
  input.files = [{}];
  const selected = pick(1);
  handlers.get('change')();
  await assert.rejects(selected, /NO SAVE STORE/);
  assert.equal(opens, 1);
  assert.equal(handlers.size, 0);
});

test('R44 unrelated window errors are logged without consuming the fatal panel', () => {
  const play = playSourceForVm(), fatal = [], warnings = [];
  let error;
  const ctx = {
    window: { isaacLog: [], addEventListener(type, fn) { if (type === 'error') error = fn; } },
    console: { warn: (...args) => warnings.push(args) }, showError: (...args) => fatal.push(args),
  };
  new Script(play.slice(play.indexOf('const FATAL_LOG'), play.indexOf('hooks.onLog =')) +
    play.slice(play.indexOf("window.addEventListener('error'"), play.indexOf("window.addEventListener('unhandledrejection'"))).runInNewContext(ctx);
  error({ message: 'ResizeObserver loop limit exceeded' });
  assert.equal(warnings.length, 1);
  assert.match(ctx.window.isaacLog[0], /ResizeObserver/);
  assert.equal(fatal.length, 0);
  error({ message: 'TRAP in main' });
  error({ message: 'unreachable', error: { name: 'RuntimeError' } });
  error({ message: 'boot failure', filename: 'https://game.test/boot_web.mjs?v=2' });
  assert.equal(fatal.length, 3);
});

test('R44 visibility suspends optional intervals and menu-only pad polling supports late connections', () => {
  const play = playSourceForVm(), timers = new Map(), listeners = [], events = {}, keys = [];
  let paper = false, st = null;
  const ctx = {
    document: { hidden: false, addEventListener: (_, fn) => listeners.push(fn) },
    window: {
      addEventListener: (type, fn) => { events[type] = fn; },
      isaacPadReader: { state: () => st }, isaacPadCaptured: () => paper,
      isaacKeyCapture: (ev, down) => keys.push([ev.code, down]),
    },
    performance: { now: () => 50 }, setInterval(fn, ms) { timers.set(fn, ms); return fn; }, clearInterval(id) { timers.delete(id); },
    createPadKeys: () => ({ settle() {}, read: (s) => s ? ['a'] : [] }),
    gameReady: true, errorShown: false, coopGuestActive: () => false, MODS_SCREEN: 16, modsBrowsable: () => true, readMenuId: () => -1,
  };
  new Script(play.slice(play.indexOf('function visibleInterval('), play.indexOf('let moduleRef =')) +
    play.slice(play.indexOf('const padKeys ='), play.indexOf('// Touch: the page')) +
    '\nvisibleInterval(() => {}, 200); visibleInterval(() => {}, 1000);').runInNewContext(ctx);
  ctx.syncPadPolling(-1);
  assert.deepEqual([...timers.values()], [200, 1000]);
  paper = true;
  ctx.syncPadPolling(-1);
  const poll = [...timers.keys()].find((fn) => timers.get(fn) === 50);
  poll();
  st = { buttons: 1 };
  events.gamepadconnected();
  poll();
  assert.deepEqual(keys, [['Enter', true], ['Enter', false]]);
  ctx.document.hidden = true;
  listeners.forEach((f) => f());
  assert.equal(timers.size, 0);
  ctx.document.hidden = false;
  for (let i = 0; i < 2; i++) listeners.forEach((f) => f());
  assert.deepEqual([...timers.values()].sort((a, b) => a - b), [50, 200, 1000]);
  paper = false;
  poll();
  ctx.syncPadPolling(-1);
  assert.equal(timers.size, 2);
});

test('Issue #55: play.mjs sticksTag cycles floating -> locked -> adaptive and play.html styles adaptive center anchor', async () => {
  const { sticksTagShown, sticksTagLines, nextStickMode } = await import('../scripts/recomp/web/touch_controls.mjs');
  const play = playSourceForVm();
  const html = readFileSync(join(root, 'scripts', 'recomp', 'web', 'play.html'), 'utf8');
  assert.ok(html.includes('#touch-controls.is-adaptive .touch-stick-base::after'), 'play.html styles adaptive center anchor dot');
  assert.ok(play.includes('onStickModeChange: () => refreshPageTags()'), 'play.mjs wires onStickModeChange to refreshPageTags');
  assert.ok(play.includes('mode: () =>') && play.includes('setMode: (m) =>') && play.includes('cycle: () => cycleTouchStickMode()'), 'window.isaacTouchSticks exposes mode/setMode/cycle');

  let mode = 'floating', shown = false, tagLinesFn = null;
  const sounds = [], seenLines = [];
  const ctx = {
    $: () => ({ open: false }),
    ROOT: '',
    moduleRef: null,
    readPageAsset: null,
    sticksTag: null,
    lastStill: true,
    readMenuId: () => 10,
    touchLayer: () => true,
    readTouchState: () => ({ ready: true, running: false, paused: false }),
    modsMenu: { isOpen: () => false },
    editMenu: { isOpen: () => false },
    coopOpen: () => false,
    sticksTagShown,
    sticksTagLines,
    touchControls: {
      isEnabled: () => true,
      getStickMode: () => mode,
      isSticksLocked: () => mode === 'locked',
      cycleStickMode: () => { mode = nextStickMode(mode); return mode; },
    },
    createMenuTag: (opts) => {
      tagLinesFn = opts.lines;
      return {
        setShown(v) { shown = !!v; if (shown) seenLines.push(tagLinesFn()); },
        play(role) { sounds.push(role); },
        hit: () => false,
      };
    },
  };
  const start = play.indexOf('sticksTag = createMenuTag({');
  const end = play.indexOf('// ---- the game\'s debug console:', start);
  new Script(play.slice(start, end)).runInNewContext(ctx);

  ctx.refreshPageTags(10, true);
  assert.equal(shown, true);
  assert.deepEqual(tagLinesFn(), ['STICKS: FLOATING', 'TAP FOR LOCKED']);
  assert.equal(ctx.cycleTouchStickMode(), 'locked');
  assert.deepEqual(tagLinesFn(), ['STICKS: LOCKED', 'TAP FOR ADAPTIVE']);
  assert.equal(ctx.cycleTouchStickMode(), 'adaptive');
  assert.deepEqual(tagLinesFn(), ['STICKS: ADAPTIVE', 'TAP FOR FLOATING']);
  assert.equal(ctx.cycleTouchStickMode(), 'floating');
  assert.deepEqual(tagLinesFn(), ['STICKS: FLOATING', 'TAP FOR LOCKED']);
  assert.deepEqual(sounds, ['select', 'select', 'select']);
  assert.deepEqual(seenLines, [
    ['STICKS: FLOATING', 'TAP FOR LOCKED'],
    ['STICKS: LOCKED', 'TAP FOR ADAPTIVE'],
    ['STICKS: ADAPTIVE', 'TAP FOR FLOATING'],
    ['STICKS: FLOATING', 'TAP FOR LOCKED'],
  ]);
});
