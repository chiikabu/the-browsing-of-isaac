/* host_gl_clientarrays.c -- client-side vertex array emulation for WebGL2.
 *
 * THE PROBLEM (measured, not assumed)
 * -----------------------------------
 * The renderer submits geometry with CLIENT-SIDE arrays. Evidence:
 *
 *   - Of the 3,221 libepoxy dispatch slots, the buffer-object family
 *     (glGenBuffers/glBindBuffer/glBufferData/glBufferSubData/glMapBuffer and
 *     every ARB/EXT/OES alias -- 25 exports) has ZERO references from caller
 *     code. The VAO family (12 exports) likewise ZERO. Checked across all
 *     7,430,656 bytes of .text, 2,088,711 decoded instructions.
 *   - glVertexAttribPointer's `pointer` argument comes straight from a caller
 *     parameter at 0x00a24d37:
 *         push ebx                  ; pointer   (caller-supplied)
 *         push [ebp+0x10]           ; stride
 *         push 0                    ; normalized
 *         push 0x1406               ; GL_FLOAT
 *         push eax                  ; size 1..4
 *         push [ebp+8]              ; index (from glGetAttribLocation)
 *         call [epoxy_glVertexAttribPointer]
 *   - glDrawElements' `indices` argument likewise, at 0x00a189f0:
 *         push [ebx+0x14]           ; indices   (caller-supplied)
 *         push 0x1403               ; GL_UNSIGNED_SHORT
 *         push [ebx+0x18]           ; count
 *         push 4                    ; GL_TRIANGLES
 *         call [epoxy_glDrawElements]
 *
 * Because glBindBuffer is never called, ARRAY_BUFFER and ELEMENT_ARRAY_BUFFER
 * are provably always 0, so both pointers are client memory addresses.
 *
 * WebGL2 removed client-side arrays outright: vertexAttribPointer's last
 * argument is a byte offset into the bound ARRAY_BUFFER, and drawElements'
 * last argument is a byte offset into the bound ELEMENT_ARRAY_BUFFER. Passing
 * a heap pointer produces INVALID_OPERATION, not a draw.
 *
 * THE FIX
 * -------
 * Intercept the attribute-pointer calls, remember the client pointers, and at
 * draw time stage the referenced memory into a pool of real buffer objects,
 * then re-issue the draw against buffer offsets.
 *
 * Identity addressing makes the staging cheap: a guest pointer IS a linear
 * memory offset, so the source of the upload is `isaac_g(ptr)` with no
 * translation and no bounce buffer on our side.
 *
 * WHAT IS DERIVABLE AND WHAT IS NOT
 * ---------------------------------
 * derivable  glDrawArrays(mode, first, count): the vertex range is exactly
 *            [first, first+count). Upload stride*(first+count) bytes. Exact.
 *
 * derivable  glDrawElements(mode, count, type, indices): the INDEX range is
 *            exact -- count * sizeof(type) bytes starting at `indices`. So the
 *            index upload is never a guess.
 *
 * NOT derivable without work
 *            glDrawElements' VERTEX range. GL says "read attribute i at
 *            pointer + stride*index" for each index in the index array; there
 *            is no API-level upper bound on index values. The only exact
 *            answer is to SCAN the index array and take max+1. That scan is
 *            O(count) per draw call and is unavoidable -- glDrawRangeElements
 *            exists precisely to supply the bound, and this binary never calls
 *            it (verified: 0 references).
 *
 * NOT derivable at all
 *            The true extent of the client buffer. If the app's array is
 *            shorter than max_index+1 vertices, real GL would read out of
 *            bounds and so would we; we cannot infer it. Upload only the span
 *            referenced by GL, without padding after the final attribute.
 *
 * PER-FRAME COST
 * --------------
 * Per glDrawElements call:
 *   - index scan: count reads (2 bytes each for GL_UNSIGNED_SHORT).
 *   - index upload: count*2 bytes.
 *   - vertex upload: stride * max_index + attribute width per enabled attribute,
 *     or one upload if all attributes are interleaved in one array (the common
 *     case, and detected here so the buffer is uploaded once).
 * With only 2 draw-call sites in the whole binary, the dominant term is the
 * per-frame vertex volume, not call overhead. The scan is the part that scales
 * with geometry and is the thing to profile first.
 *
 * ASSUMPTION ON RECORD: draw-call sites == 2.
 * Both are glDrawElements (0x00a189f0 and 0x00a67e41); glDrawArrays has zero
 * references. That is measured over the whole of .text at the CURRENT lift
 * coverage. If coverage grows and more draw sites appear, the per-call
 * overhead argument weakens and the index scan may need caching (keyed on the
 * index pointer + count, invalidated by any write into that range). Re-run
 *     python scripts/recomp/host/gl_legacy_audit.py
 * and check `constantArguments.glDrawElements` before relying on "only 2".
 */

#include "isaac_host.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __wasm_simd128__
#include <wasm_simd128.h>
#endif

#ifdef __EMSCRIPTEN__
#include <GLES3/gl3.h>
#ifdef ISAAC_WEB
#include <emscripten.h>
#endif
#else
/* Host-test build: the logic is exercised without a GL context. */
typedef unsigned int GLenum; typedef unsigned int GLuint; typedef int GLint;
typedef int GLsizei; typedef unsigned char GLboolean; typedef long GLintptr;
typedef long GLsizeiptr; typedef void GLvoid;
#define GL_ARRAY_BUFFER 0x8892
#define GL_ELEMENT_ARRAY_BUFFER 0x8893
#define GL_STREAM_DRAW 0x88E0
#define GL_STATIC_DRAW 0x88E4
#define GL_UNSIGNED_BYTE 0x1401
#define GL_UNSIGNED_SHORT 0x1403
#define GL_UNSIGNED_INT 0x1405
#define GL_FLOAT 0x1406
#define GL_BYTE 0x1400
#define GL_SHORT 0x1402
#define GL_INT 0x1404
#define GL_HALF_FLOAT 0x140B
#define GL_INT_2_10_10_10_REV 0x8D9F
#define GL_UNSIGNED_INT_2_10_10_10_REV 0x8368
extern void glGenBuffers(GLsizei, GLuint *);
extern void glBindBuffer(GLenum, GLuint);
extern void glBufferData(GLenum, GLsizeiptr, const void *, GLenum);
extern void glVertexAttribPointer(GLuint, GLint, GLenum, GLboolean, GLsizei,
                                  const void *);
extern void glDrawElements(GLenum, GLsizei, GLenum, const void *);
extern void glDrawArrays(GLenum, GLint, GLsizei);
extern void glEnableVertexAttribArray(GLuint);
extern void glDisableVertexAttribArray(GLuint);
#endif

#define ISAAC_MAX_ATTRIBS 16

typedef struct {
    int      enabled;
    int      configured;
    GLint    size;          /* 1..4 components                         */
    GLenum   type;
    GLboolean normalized;
    GLsizei  stride;        /* 0 means tightly packed                  */
    uint32_t client_ptr;    /* guest VA, or 0 if a real VBO was bound  */
    uint32_t width;         /* bytes occupied by one attribute value   */
} attrib_state;

static attrib_state g_attribs[ISAAC_MAX_ATTRIBS];
/* Round 39: the staging buffers are rings. Every draw used to glBufferSubData
 * its vertices and indices at offset 0 of one VBO and one IBO -- on top of the
 * bytes the previous draw, still queued on the GPU, was reading. ANGLE keeps
 * that correct with a copy or a stall per upload, and the browser profile
 * charged 3.2% of a throttled frame to bufferSubData for 47 draws. A ring
 * appends instead: a write never lands on bytes a queued draw still reads;
 * when the remainder cannot hold a request the storage is orphaned with
 * glBufferData(NULL) (the driver hands out fresh memory and the old block
 * dies with the draws that read it). 4 MB holds ~90 frames of the menus'
 * 45 KB a frame. The head is reported by isaac_gl_ring_head() for the
 * selftest. */
typedef struct { GLuint buf; uint32_t cap, head, orphans, gen; } gl_ring;   /* gen: bumps when the storage is replaced */
/* Round 48: the engine draws quads with the same six-index pattern over and
 * over; an index block identical to the last one uploaded is drawn from the
 * ring offset it already has, as long as that storage is still the one it
 * went into (the ring's generation). */
#define IDX_KEEP 4096
static uint8_t g_idx_last[IDX_KEEP];
static uint32_t g_idx_len, g_idx_at, g_idx_gen, g_idx_reuse;
static int g_idx_valid;

/* Round 53: the canonical quad index buffer. The engine draws its sprites as
 * quads through the client-array path, and a draw's index block is almost
 * always the standard pattern -- six indices per quad over four vertices, the
 * same six offsets repeated with +4 per quad -- so every such block is a
 * prefix of one fixed sequence. One static ELEMENT_ARRAY_BUFFER holding that
 * sequence serves all of them at offset 0: no upload, no ring space, no
 * compare. The six offsets are learnt from the first block whose offsets are
 * all below 4 (the engine's winding, whatever it is); a block that is not the
 * pattern goes through the ring as before. ISAAC_GL_QUAD_IBO=0 turns it off
 * (the A/B); the census counts the draws each way. */
#define QUAD_IBO_MIN_QUADS 4096u
static GLuint g_quad_ibo[2];              /* [0] GL_UNSIGNED_SHORT, [1] GL_UNSIGNED_INT */
static uint32_t g_quad_quads[2];          /* quads the buffer holds */
static uint32_t g_quad_pat[6];
static int g_quad_pat_set, g_quad_mode = -1;
static uint32_t g_quad_draws, g_quad_other;
static GLuint g_bound_ibo;                /* what ELEMENT_ARRAY_BUFFER holds: the ring's or the quad buffer */

static int quad_mode(void) {
    if (g_quad_mode < 0) { const char *e = getenv("ISAAC_GL_QUAD_IBO"); g_quad_mode = (e && *e == '0') ? 0 : 1; }
    return g_quad_mode;
}
#ifdef ISAAC_WEB
static void vao_unbind_gl_now(void);
#endif
/* the static buffer for `type` holds at least `quads` quads (grown by doubling, bound on return) */
static int quad_ibo_ready(uint32_t type, uint32_t quads) {
    int k = type == GL_UNSIGNED_INT ? 1 : 0;
    uint32_t limit = k ? (1u << 24) : 65536u / 4u;          /* the index type's reach (16 M quads is plenty) */
    if (quads > limit) return 0;
#ifdef ISAAC_WEB
    /* Never mutate a cached VAO's ELEMENT_ARRAY_BUFFER binding. */
    vao_unbind_gl_now();
#endif
    if (!g_quad_ibo[k] || g_quad_quads[k] < quads) {
        uint32_t n = g_quad_quads[k] ? g_quad_quads[k] * 2u : QUAD_IBO_MIN_QUADS, q, bytes;
        uint8_t *buf;
        while (n < quads) n *= 2u;
        if (n > limit) n = limit;
        bytes = n * 6u * (k ? 4u : 2u);
        buf = (uint8_t *)malloc(bytes);
        if (!buf) return 0;
        for (q = 0; q < n; ++q) {
            int i;
            for (i = 0; i < 6; ++i) {
                uint32_t v = g_quad_pat[i] + 4u * q;
                if (k) memcpy(buf + (q * 6u + (uint32_t)i) * 4u, &v, 4);
                else { uint16_t s = (uint16_t)v; memcpy(buf + (q * 6u + (uint32_t)i) * 2u, &s, 2); }
            }
        }
        if (!g_quad_ibo[k]) glGenBuffers(1, &g_quad_ibo[k]);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_quad_ibo[k]);
        g_bound_ibo = g_quad_ibo[k];
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)bytes, buf, GL_STATIC_DRAW);
        free(buf);
        g_quad_quads[k] = n;
    }
    if (g_bound_ibo != g_quad_ibo[k]) { glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_quad_ibo[k]); g_bound_ibo = g_quad_ibo[k]; }
    return 1;
}
void isaac_gl_quad_census(uint32_t *quad_draws, uint32_t *other_blocks, uint32_t *pattern) {
    if (quad_draws) *quad_draws = g_quad_draws;
    if (other_blocks) *other_blocks = g_quad_other;
    if (pattern) memcpy(pattern, g_quad_pat, sizeof g_quad_pat);
}
static gl_ring g_vring, g_iring;
#define RING_VERTEX_BYTES (4u << 20)
#define RING_INDEX_BYTES  (1u << 20)
#define RING_VERTEX_BYTES_LOW_RAM (1u << 20)
#define RING_INDEX_BYTES_LOW_RAM  (256u << 10)
static int g_ring_low_ram = -1;
static inline int ring_low_ram(void) {
    if (g_ring_low_ram < 0) {
        const char *e = getenv("ISAAC_LOW_RAM");
        g_ring_low_ram = (e && *e && *e != '0') ? 1 : 0;
    }
    return g_ring_low_ram;
}
static inline uint32_t ring_vertex_bytes(void) {
    return ring_low_ram() ? RING_VERTEX_BYTES_LOW_RAM : RING_VERTEX_BYTES;
}
static inline uint32_t ring_index_bytes(void) {
    return ring_low_ram() ? RING_INDEX_BYTES_LOW_RAM : RING_INDEX_BYTES;
}

/* Round 107: the attribute state WebGL is sent only when it changes. In the
 * heavy room 61% of all WebGL calls per frame were attribute churn: the engine
 * enables its arrays before each draw and disables them after (634 calls),
 * ring_put bound the one vertex ring before every upload (107, all redundant),
 * and every draw re-pointed its attributes at its own ring offset (317).
 *   - glBindBuffer(ARRAY_BUFFER) is issued only when the ring's buffer is not
 *     the one bound (g_bound_vbo; ELEMENT_ARRAY_BUFFER already had g_bound_ibo);
 *   - enable/disable are recorded, and at the draw only the difference between
 *     the set the engine asked for and the set WebGL has is sent -- attribute
 *     arrays are read by draws alone, so a draw sees exactly the same state;
 *   - glVertexAttribPointer is skipped when the attribute already points there.
 * Mode 2 also keeps the pointers still across draws: a draw whose attributes
 * have the layout the pointers already describe is uploaded at a ring offset a
 * whole number of 4-vertex groups past the pointers' base, and drawn from that
 * vertex on -- glDrawArrays' first + v0, or the static quad index buffer from
 * quad v0/4 (its indices are the same pattern +4 per quad). Any other draw (a
 * ring index block, another layout, a ring that wrapped) points the attributes
 * at its own data, which becomes the new base. The same bytes are drawn the
 * same way; only where WebGL finds them changes.
 * ISAAC_GL_ATTR=0 is the previous behaviour, =1 the bind and enable filters
 * and the pointer cache, =2 (default) adds the still pointers. */
static int g_attr_mode = -1;
static int attr_mode(void) {
    if (g_attr_mode < 0) {
        const char *e = getenv("ISAAC_GL_ATTR");
        g_attr_mode = (e && *e >= '0' && *e <= '2') ? *e - '0' : 2;
        if (g_attr_mode != 2) isaac_log("[isaac][gl] ISAAC_GL_ATTR=%d", g_attr_mode);
    }
    return g_attr_mode;
}
static GLuint g_bound_vbo;                          /* what ARRAY_BUFFER holds logically (at tail of cmd stream) */
static GLuint g_gl_bound_vbo;                       /* what WebGL2 ARRAY_BUFFER actually holds right now */
static uint8_t g_gl_attr_on[ISAAC_MAX_ATTRIBS];     /* what WebGL has enabled (a new context: none) */
typedef struct { GLint size; GLenum type; GLboolean normalized; GLsizei stride; uint32_t off; GLuint buf; int set; } gl_ptr;
static gl_ptr g_gl_ptr[ISAAC_MAX_ATTRIBS];          /* what each attribute points at */
/* the still pointers' base: the ring offset of vertex 0 and the layout it was set for */
typedef struct { int valid; uint32_t gen, base, mask; GLsizei stride; uint32_t rel[ISAAC_MAX_ATTRIBS]; } gl_seg;
static gl_seg g_seg;
static uint32_t g_skip_bind, g_skip_ptr, g_sent_ptr, g_sent_enable, g_seg_draws, g_seg_moves;

#ifdef ISAAC_WEB
/* Release 31: linear-memory WebGL2 command buffer + single-upload vertex staging.
 * All frequent per-draw GL state/uniform/FBO/clear/attrib/draw calls pack into
 * a compact uint32 command stream (128 KB) and a 512 KB vertex staging buffer,
 * replayed in ONE EM_JS call per flush using direct WebGL2 garbage-free APIs
 * (bufferSubData(HEAPU8, off, len), scalar uniform{1,2,3,4}f/i/ui, and
 * uniformMatrix*fv(HEAPF32, off, len)). ISAAC_GL_BATCH=0 disables it. */
#define GL_VSTAGE_BYTES (512u << 10)
#define GL_CMD_WORDS    32768u

enum {
    GLC_DRAW_ELEM = 1,
    GLC_BIND_BUF,
    GLC_ATTRIB_PTR,
    GLC_ENABLE_ATTR,
    GLC_DISABLE_ATTR,
    GLC_ACTIVE_TEX,
    GLC_BIND_TEX,
    GLC_USE_PROG,
    GLC_BLEND_EQ,
    GLC_BLEND_FUNC,
    GLC_ENABLE_CAP,
    GLC_DISABLE_CAP,
    GLC_VIEWPORT,
    GLC_CLEAR_COLOR,
    GLC_CLEAR_DEPTH,
    GLC_CLEAR,
    GLC_CULL_FACE,
    GLC_DEPTH_FUNC,
    GLC_BIND_FBO,
    GLC_BIND_RB,
    GLC_FBO_TEX2D,
    GLC_FBO_RB,
    GLC_TEX_PARAMI,
    GLC_UNI_1I,
    GLC_UNI_1F,
    GLC_UNI_2F,
    GLC_UNI_3F,
    GLC_UNI_4F,
    GLC_UNI_MAT4,
    GLC_UNI_2I,
    GLC_UNI_3I,
    GLC_UNI_4I,
    GLC_UNI_1UI,
    GLC_UNI_2UI,
    GLC_UNI_3UI,
    GLC_UNI_4UI,
    GLC_UNI_MAT2,
    GLC_UNI_MAT3,
    GLC_BIND_VAO
};

/* Release 33: 16-slot WebGL2 VAO layout cache. Replaces ~13 per-draw attrib
 * enable/disable/pointer + IBO calls on shader layout switches with 1
 * gl.bindVertexArray(vao), surviving vertex-ring orphans (same VBO handle). */
#define GL_VAO_CACHE_SLOTS 16u
typedef struct {
    GLuint   vao, vbo, ibo;
    uint32_t base, mask;
    GLsizei  stride;
    uint32_t rel[ISAAC_MAX_ATTRIBS];
    GLint    size[ISAAC_MAX_ATTRIBS];
    GLenum   type[ISAAC_MAX_ATTRIBS];
    uint8_t  norm[ISAAC_MAX_ATTRIBS];
    uint8_t  valid;
} gl_vao_ent;
static gl_vao_ent g_vao_cache[GL_VAO_CACHE_SLOTS];
static uint32_t   g_vao_next;
static GLuint     g_bound_vao;         /* logical VAO at tail of command stream */
static GLuint     g_gl_bound_vao;      /* real WebGL2 VAO currently bound on GLctx */
static GLuint     g_last_draw_vao;
static uint32_t   g_vao_hits, g_vao_creates, g_vao_binds, g_vao_bind_skips;
static int        g_vao_mode = -1;

static inline int vao_mode(void) {
    if (g_vao_mode < 0) {
        const char *e = getenv("ISAAC_GL_VAO");
        g_vao_mode = (e && *e == '0') ? 0 : 1;
    }
    return g_vao_mode;
}
static void vao_unbind_gl_now(void) {
    if (g_gl_bound_vao != 0u) {
        glBindVertexArray(0);
        g_gl_bound_vao = 0u;
    }
    g_bound_vao = 0u;
}
void isaac_gl_unbind_vao(void) {
    vao_unbind_gl_now();
}

static uint8_t  g_vstage[GL_VSTAGE_BYTES];
static uint32_t g_cmd[GL_CMD_WORDS];
static uint32_t g_cmd_n;
static uint32_t g_vstage_vring_base, g_vstage_used, g_vstage_vring_gen;
static uint32_t g_last_draw_pos = 0xffffffffu, g_last_draw_v0, g_last_draw_ibo;
static uint32_t g_last_op, g_last_op_pos;
static uint32_t g_batch_flushes, g_batch_queued, g_batch_merged, g_batch_subdatas_saved, g_batch_cmds_exec, g_batch_peephole;
static int      g_batch_mode = -1;

static inline int cmd_batch_on(void) {
    if (g_batch_mode < 0) {
        const char *e = getenv("ISAAC_GL_BATCH");
        g_batch_mode = (e && *e == '0') ? 0 : 1;
    }
    return g_batch_mode;
}
static inline int quad_batch_on(void) {
    return cmd_batch_on() && attr_mode() >= 2 && quad_mode();
}
int isaac_gl_batch_active(void) { return g_cmd_n != 0u || g_vstage_used != 0u; }

EM_JS(void, isaac_gl_exec_batch_js, (uint32_t vbuf_id, uint32_t vring_base,
                                     const uint8_t *vstage_ptr, uint32_t vstage_used,
                                     uint32_t vbuf_rebind,
                                     const uint32_t *cmd_ptr, uint32_t cmd_words), {
    var gl = GLctx;
    var bufs = GL.buffers;
    if (vstage_used) {
        if (vbuf_rebind) gl.bindBuffer(0x8892, bufs[vbuf_id] || null);
        gl.bufferSubData(0x8892, vring_base >>> 0, HEAPU8, vstage_ptr >>> 0, vstage_used >>> 0);
    }
    if (!cmd_words) return;
    var u32 = HEAPU32, i32 = HEAP32, f32 = HEAPF32;
    var p = cmd_ptr >>> 2;
    var end = p + (cmd_words >>> 0);
    var progs = GL.programs, texs = GL.textures, fbos = GL.framebuffers, rbs = GL.renderbuffers, vaos = GL.vaos;
    var curProg = gl.currentProgram;
    var curUlocs = curProg ? curProg.uniformLocsById : null;
    while (p < end) {
        var op = u32[p++];
        switch (op) {
        case 1: { /* GLC_DRAW_ELEM */
            var mode = u32[p++], count = i32[p++], ty = u32[p++], off = u32[p++];
            gl.drawElements(mode, count, ty, off);
            break;
        }
        case 2: { /* GLC_BIND_BUF */
            var tgt = u32[p++], id = u32[p++];
            gl.bindBuffer(tgt, bufs[id] || null);
            break;
        }
        case 3: { /* GLC_ATTRIB_PTR */
            var idx = u32[p++], sz = i32[p++], ty = u32[p++], norm = u32[p++], str = i32[p++], off = u32[p++];
            gl.vertexAttribPointer(idx, sz, ty, norm !== 0, str, off);
            break;
        }
        case 4: /* GLC_ENABLE_ATTR */
            gl.enableVertexAttribArray(u32[p++]);
            break;
        case 5: /* GLC_DISABLE_ATTR */
            gl.disableVertexAttribArray(u32[p++]);
            break;
        case 6: /* GLC_ACTIVE_TEX */
            gl.activeTexture(u32[p++]);
            break;
        case 7: { /* GLC_BIND_TEX */
            var tgt = u32[p++], id = u32[p++];
            gl.bindTexture(tgt, texs[id] || null);
            break;
        }
        case 8: { /* GLC_USE_PROG */
            var id = u32[p++];
            curProg = progs[id] || null;
            gl.useProgram(curProg);
            gl.currentProgram = curProg;
            curUlocs = curProg ? curProg.uniformLocsById : null;
            break;
        }
        case 9: /* GLC_BLEND_EQ */
            gl.blendEquation(u32[p++]);
            break;
        case 10: { /* GLC_BLEND_FUNC */
            var sr = u32[p++], dr = u32[p++], sa = u32[p++], da = u32[p++];
            gl.blendFuncSeparate(sr, dr, sa, da);
            break;
        }
        case 11: /* GLC_ENABLE_CAP */
            gl.enable(u32[p++]);
            break;
        case 12: /* GLC_DISABLE_CAP */
            gl.disable(u32[p++]);
            break;
        case 13: { /* GLC_VIEWPORT */
            var vx = i32[p++], vy = i32[p++], vw = i32[p++], vh = i32[p++];
            gl.viewport(vx, vy, vw, vh);
            break;
        }
        case 14: { /* GLC_CLEAR_COLOR */
            var cr = f32[p++], cg = f32[p++], cb = f32[p++], ca = f32[p++];
            gl.clearColor(cr, cg, cb, ca);
            break;
        }
        case 15: /* GLC_CLEAR_DEPTH */
            gl.clearDepth(f32[p++]);
            break;
        case 16: /* GLC_CLEAR */
            gl.clear(u32[p++]);
            break;
        case 17: /* GLC_CULL_FACE */
            gl.cullFace(u32[p++]);
            break;
        case 18: /* GLC_DEPTH_FUNC */
            gl.depthFunc(u32[p++]);
            break;
        case 19: { /* GLC_BIND_FBO */
            var tgt = u32[p++], id = u32[p++];
            gl.bindFramebuffer(tgt, fbos[id] || null);
            break;
        }
        case 20: { /* GLC_BIND_RB */
            var tgt = u32[p++], id = u32[p++];
            gl.bindRenderbuffer(tgt, rbs[id] || null);
            break;
        }
        case 21: { /* GLC_FBO_TEX2D */
            var tgt = u32[p++], att = u32[p++], tt = u32[p++], tid = u32[p++], lvl = i32[p++];
            gl.framebufferTexture2D(tgt, att, tt, texs[tid] || null, lvl);
            break;
        }
        case 22: { /* GLC_FBO_RB */
            var tgt = u32[p++], att = u32[p++], rbt = u32[p++], rid = u32[p++];
            gl.framebufferRenderbuffer(tgt, att, rbt, rbs[rid] || null);
            break;
        }
        case 23: { /* GLC_TEX_PARAMI */
            var tgt = u32[p++], pn = u32[p++], pv = i32[p++];
            gl.texParameteri(tgt, pn, pv);
            break;
        }
        case 24: { /* GLC_UNI_1I */
            var loc = i32[p++], v0 = i32[p++];
            var ul = curUlocs ? curUlocs[loc] : null;
            if (typeof ul === "number") ul = webglGetProgramUniformLocation(curProg, loc);
            else if (!curProg) GL.recordError(1282);
            gl.uniform1i(ul === undefined ? null : ul, v0);
            break;
        }
        case 25: { /* GLC_UNI_1F */
            var loc = i32[p++], f0 = f32[p++];
            var ul = curUlocs ? curUlocs[loc] : null;
            if (typeof ul === "number") ul = webglGetProgramUniformLocation(curProg, loc);
            else if (!curProg) GL.recordError(1282);
            gl.uniform1f(ul === undefined ? null : ul, f0);
            break;
        }
        case 26: { /* GLC_UNI_2F */
            var loc = i32[p++], f0 = f32[p++], f1 = f32[p++];
            var ul = curUlocs ? curUlocs[loc] : null;
            if (typeof ul === "number") ul = webglGetProgramUniformLocation(curProg, loc);
            else if (!curProg) GL.recordError(1282);
            gl.uniform2f(ul === undefined ? null : ul, f0, f1);
            break;
        }
        case 27: { /* GLC_UNI_3F */
            var loc = i32[p++], f0 = f32[p++], f1 = f32[p++], f2 = f32[p++];
            var ul = curUlocs ? curUlocs[loc] : null;
            if (typeof ul === "number") ul = webglGetProgramUniformLocation(curProg, loc);
            else if (!curProg) GL.recordError(1282);
            gl.uniform3f(ul === undefined ? null : ul, f0, f1, f2);
            break;
        }
        case 28: { /* GLC_UNI_4F */
            var loc = i32[p++], f0 = f32[p++], f1 = f32[p++], f2 = f32[p++], f3 = f32[p++];
            var ul = curUlocs ? curUlocs[loc] : null;
            if (typeof ul === "number") ul = webglGetProgramUniformLocation(curProg, loc);
            else if (!curProg) GL.recordError(1282);
            gl.uniform4f(ul === undefined ? null : ul, f0, f1, f2, f3);
            break;
        }
        case 29: { /* GLC_UNI_MAT4 */
            var loc = i32[p++], tr = u32[p++] !== 0;
            var ul = curUlocs ? curUlocs[loc] : null;
            if (typeof ul === "number") ul = webglGetProgramUniformLocation(curProg, loc);
            else if (!curProg) GL.recordError(1282);
            gl.uniformMatrix4fv(ul === undefined ? null : ul, tr, f32, p, 16);
            p += 16;
            break;
        }
        case 30: { /* GLC_UNI_2I */
            var loc = i32[p++], v0 = i32[p++], v1 = i32[p++];
            var ul = curUlocs ? curUlocs[loc] : null;
            if (typeof ul === "number") ul = webglGetProgramUniformLocation(curProg, loc);
            else if (!curProg) GL.recordError(1282);
            gl.uniform2i(ul === undefined ? null : ul, v0, v1);
            break;
        }
        case 31: { /* GLC_UNI_3I */
            var loc = i32[p++], v0 = i32[p++], v1 = i32[p++], v2 = i32[p++];
            var ul = curUlocs ? curUlocs[loc] : null;
            if (typeof ul === "number") ul = webglGetProgramUniformLocation(curProg, loc);
            else if (!curProg) GL.recordError(1282);
            gl.uniform3i(ul === undefined ? null : ul, v0, v1, v2);
            break;
        }
        case 32: { /* GLC_UNI_4I */
            var loc = i32[p++], v0 = i32[p++], v1 = i32[p++], v2 = i32[p++], v3 = i32[p++];
            var ul = curUlocs ? curUlocs[loc] : null;
            if (typeof ul === "number") ul = webglGetProgramUniformLocation(curProg, loc);
            else if (!curProg) GL.recordError(1282);
            gl.uniform4i(ul === undefined ? null : ul, v0, v1, v2, v3);
            break;
        }
        case 33: { /* GLC_UNI_1UI */
            var loc = i32[p++], v0 = u32[p++];
            var ul = curUlocs ? curUlocs[loc] : null;
            if (typeof ul === "number") ul = webglGetProgramUniformLocation(curProg, loc);
            else if (!curProg) GL.recordError(1282);
            gl.uniform1ui(ul === undefined ? null : ul, v0);
            break;
        }
        case 34: { /* GLC_UNI_2UI */
            var loc = i32[p++], v0 = u32[p++], v1 = u32[p++];
            var ul = curUlocs ? curUlocs[loc] : null;
            if (typeof ul === "number") ul = webglGetProgramUniformLocation(curProg, loc);
            else if (!curProg) GL.recordError(1282);
            gl.uniform2ui(ul === undefined ? null : ul, v0, v1);
            break;
        }
        case 35: { /* GLC_UNI_3UI */
            var loc = i32[p++], v0 = u32[p++], v1 = u32[p++], v2 = u32[p++];
            var ul = curUlocs ? curUlocs[loc] : null;
            if (typeof ul === "number") ul = webglGetProgramUniformLocation(curProg, loc);
            else if (!curProg) GL.recordError(1282);
            gl.uniform3ui(ul === undefined ? null : ul, v0, v1, v2);
            break;
        }
        case 36: { /* GLC_UNI_4UI */
            var loc = i32[p++], v0 = u32[p++], v1 = u32[p++], v2 = u32[p++], v3 = u32[p++];
            var ul = curUlocs ? curUlocs[loc] : null;
            if (typeof ul === "number") ul = webglGetProgramUniformLocation(curProg, loc);
            else if (!curProg) GL.recordError(1282);
            gl.uniform4ui(ul === undefined ? null : ul, v0, v1, v2, v3);
            break;
        }
        case 37: { /* GLC_UNI_MAT2 */
            var loc = i32[p++], tr = u32[p++] !== 0;
            var ul = curUlocs ? curUlocs[loc] : null;
            if (typeof ul === "number") ul = webglGetProgramUniformLocation(curProg, loc);
            else if (!curProg) GL.recordError(1282);
            gl.uniformMatrix2fv(ul === undefined ? null : ul, tr, f32, p, 4);
            p += 4;
            break;
        }
        case 38: { /* GLC_UNI_MAT3 */
            var loc = i32[p++], tr = u32[p++] !== 0;
            var ul = curUlocs ? curUlocs[loc] : null;
            if (typeof ul === "number") ul = webglGetProgramUniformLocation(curProg, loc);
            else if (!curProg) GL.recordError(1282);
            gl.uniformMatrix3fv(ul === undefined ? null : ul, tr, f32, p, 9);
            p += 9;
            break;
        }
        case 39: { /* GLC_BIND_VAO */
            var vid = u32[p++];
            gl.bindVertexArray(vid ? (vaos[vid] || null) : null);
            break;
        }
        default:
            return;
        }
    }
});

void isaac_gl_flush_batch(void) {
    if (!g_cmd_n && !g_vstage_used) return;
    const uint32_t words = g_cmd_n;
    const uint32_t vused = g_vstage_used;
    const uint32_t vbase = g_vstage_vring_base;
    uint32_t rebind = 0u;
    if (vused && g_gl_bound_vbo != g_vring.buf) {
        rebind = 1u;
        g_gl_bound_vbo = g_vring.buf;
        g_bound_vbo = g_vring.buf;
    }
    g_cmd_n = 0u;
    g_vstage_used = 0u;
    g_last_draw_pos = 0xffffffffu;
    g_last_op = 0u;
    isaac_gl_exec_batch_js(g_vring.buf, vbase, g_vstage, vused, rebind, g_cmd, words);
    g_gl_bound_vao = g_bound_vao;
    ++g_batch_flushes;
    g_batch_cmds_exec += words;
}

static inline void cmd_ensure(uint32_t need) {
    if (g_cmd_n + need > GL_CMD_WORDS) isaac_gl_flush_batch();
}
static inline void cmd_note_non_draw(uint32_t op, uint32_t pos) {
    g_last_draw_pos = 0xffffffffu;
    g_last_op = op;
    g_last_op_pos = pos;
}

int isaac_gl_batch_active_tex(uint32_t unit) {
    if (!cmd_batch_on()) return 0;
    if (g_last_op == GLC_ACTIVE_TEX) { g_cmd[g_last_op_pos + 1u] = unit; ++g_batch_peephole; return 1; }
    cmd_ensure(2u);
    uint32_t pos = g_cmd_n;
    g_cmd[pos] = GLC_ACTIVE_TEX; g_cmd[pos + 1u] = unit;
    g_cmd_n = pos + 2u; cmd_note_non_draw(GLC_ACTIVE_TEX, pos);
    return 1;
}
int isaac_gl_batch_bind_tex(uint32_t target, uint32_t name) {
    if (!cmd_batch_on()) return 0;
    if (g_last_op == GLC_BIND_TEX && g_cmd[g_last_op_pos + 1u] == target) {
        g_cmd[g_last_op_pos + 2u] = name; ++g_batch_peephole; return 1;
    }
    cmd_ensure(3u);
    uint32_t pos = g_cmd_n;
    g_cmd[pos] = GLC_BIND_TEX; g_cmd[pos + 1u] = target; g_cmd[pos + 2u] = name;
    g_cmd_n = pos + 3u; cmd_note_non_draw(GLC_BIND_TEX, pos);
    return 1;
}
int isaac_gl_batch_use_prog(uint32_t prog) {
    if (!cmd_batch_on()) return 0;
    if (g_last_op == GLC_USE_PROG) { g_cmd[g_last_op_pos + 1u] = prog; ++g_batch_peephole; return 1; }
    cmd_ensure(2u);
    uint32_t pos = g_cmd_n;
    g_cmd[pos] = GLC_USE_PROG; g_cmd[pos + 1u] = prog;
    g_cmd_n = pos + 2u; cmd_note_non_draw(GLC_USE_PROG, pos);
    return 1;
}
int isaac_gl_batch_blend_eq(uint32_t mode) {
    if (!cmd_batch_on()) return 0;
    if (g_last_op == GLC_BLEND_EQ) { g_cmd[g_last_op_pos + 1u] = mode; ++g_batch_peephole; return 1; }
    cmd_ensure(2u);
    uint32_t pos = g_cmd_n;
    g_cmd[pos] = GLC_BLEND_EQ; g_cmd[pos + 1u] = mode;
    g_cmd_n = pos + 2u; cmd_note_non_draw(GLC_BLEND_EQ, pos);
    return 1;
}
int isaac_gl_batch_blend_func(uint32_t sr, uint32_t dr, uint32_t sa, uint32_t da) {
    if (!cmd_batch_on()) return 0;
    if (g_last_op == GLC_BLEND_FUNC) {
        g_cmd[g_last_op_pos + 1u] = sr; g_cmd[g_last_op_pos + 2u] = dr;
        g_cmd[g_last_op_pos + 3u] = sa; g_cmd[g_last_op_pos + 4u] = da;
        ++g_batch_peephole; return 1;
    }
    cmd_ensure(5u);
    uint32_t pos = g_cmd_n;
    g_cmd[pos] = GLC_BLEND_FUNC; g_cmd[pos + 1u] = sr; g_cmd[pos + 2u] = dr; g_cmd[pos + 3u] = sa; g_cmd[pos + 4u] = da;
    g_cmd_n = pos + 5u; cmd_note_non_draw(GLC_BLEND_FUNC, pos);
    return 1;
}
int isaac_gl_batch_cap(uint32_t cap, uint8_t on) {
    if (!cmd_batch_on()) return 0;
    cmd_ensure(2u);
    uint32_t pos = g_cmd_n;
    uint32_t op = on ? GLC_ENABLE_CAP : GLC_DISABLE_CAP;
    g_cmd[pos] = op; g_cmd[pos + 1u] = cap;
    g_cmd_n = pos + 2u; cmd_note_non_draw(op, pos);
    return 1;
}
int isaac_gl_batch_viewport(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (!cmd_batch_on()) return 0;
    if (g_last_op == GLC_VIEWPORT && (int32_t)w >= 0 && (int32_t)h >= 0) {
        g_cmd[g_last_op_pos + 1u] = x; g_cmd[g_last_op_pos + 2u] = y;
        g_cmd[g_last_op_pos + 3u] = w; g_cmd[g_last_op_pos + 4u] = h;
        ++g_batch_peephole; return 1;
    }
    cmd_ensure(5u);
    uint32_t pos = g_cmd_n;
    g_cmd[pos] = GLC_VIEWPORT; g_cmd[pos + 1u] = x; g_cmd[pos + 2u] = y; g_cmd[pos + 3u] = w; g_cmd[pos + 4u] = h;
    g_cmd_n = pos + 5u; cmd_note_non_draw(GLC_VIEWPORT, pos);
    return 1;
}
int isaac_gl_batch_clear_color(uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
    if (!cmd_batch_on()) return 0;
    if (g_last_op == GLC_CLEAR_COLOR) {
        g_cmd[g_last_op_pos + 1u] = r; g_cmd[g_last_op_pos + 2u] = g;
        g_cmd[g_last_op_pos + 3u] = b; g_cmd[g_last_op_pos + 4u] = a;
        ++g_batch_peephole; return 1;
    }
    cmd_ensure(5u);
    uint32_t pos = g_cmd_n;
    g_cmd[pos] = GLC_CLEAR_COLOR; g_cmd[pos + 1u] = r; g_cmd[pos + 2u] = g; g_cmd[pos + 3u] = b; g_cmd[pos + 4u] = a;
    g_cmd_n = pos + 5u; cmd_note_non_draw(GLC_CLEAR_COLOR, pos);
    return 1;
}
int isaac_gl_batch_clear_depth(uint32_t d_bits) {
    if (!cmd_batch_on()) return 0;
    if (g_last_op == GLC_CLEAR_DEPTH) { g_cmd[g_last_op_pos + 1u] = d_bits; ++g_batch_peephole; return 1; }
    cmd_ensure(2u);
    uint32_t pos = g_cmd_n;
    g_cmd[pos] = GLC_CLEAR_DEPTH; g_cmd[pos + 1u] = d_bits;
    g_cmd_n = pos + 2u; cmd_note_non_draw(GLC_CLEAR_DEPTH, pos);
    return 1;
}
int isaac_gl_batch_clear(uint32_t mask) {
    if (!cmd_batch_on()) return 0;
    cmd_ensure(2u);
    uint32_t pos = g_cmd_n;
    g_cmd[pos] = GLC_CLEAR; g_cmd[pos + 1u] = mask;
    g_cmd_n = pos + 2u; cmd_note_non_draw(GLC_CLEAR, pos);
    return 1;
}
int isaac_gl_batch_cull_face(uint32_t mode) {
    if (!cmd_batch_on()) return 0;
    cmd_ensure(2u);
    uint32_t pos = g_cmd_n;
    g_cmd[pos] = GLC_CULL_FACE; g_cmd[pos + 1u] = mode;
    g_cmd_n = pos + 2u; cmd_note_non_draw(GLC_CULL_FACE, pos);
    return 1;
}
int isaac_gl_batch_depth_func(uint32_t func) {
    if (!cmd_batch_on()) return 0;
    cmd_ensure(2u);
    uint32_t pos = g_cmd_n;
    g_cmd[pos] = GLC_DEPTH_FUNC; g_cmd[pos + 1u] = func;
    g_cmd_n = pos + 2u; cmd_note_non_draw(GLC_DEPTH_FUNC, pos);
    return 1;
}
int isaac_gl_batch_bind_fbo(uint32_t target, uint32_t name) {
    if (!cmd_batch_on()) return 0;
    if (g_last_op == GLC_BIND_FBO && g_cmd[g_last_op_pos + 1u] == target) {
        g_cmd[g_last_op_pos + 2u] = name; ++g_batch_peephole; return 1;
    }
    cmd_ensure(3u);
    uint32_t pos = g_cmd_n;
    g_cmd[pos] = GLC_BIND_FBO; g_cmd[pos + 1u] = target; g_cmd[pos + 2u] = name;
    g_cmd_n = pos + 3u; cmd_note_non_draw(GLC_BIND_FBO, pos);
    return 1;
}
int isaac_gl_batch_bind_rb(uint32_t target, uint32_t name) {
    if (!cmd_batch_on()) return 0;
    if (g_last_op == GLC_BIND_RB && g_cmd[g_last_op_pos + 1u] == target) {
        g_cmd[g_last_op_pos + 2u] = name; ++g_batch_peephole; return 1;
    }
    cmd_ensure(3u);
    uint32_t pos = g_cmd_n;
    g_cmd[pos] = GLC_BIND_RB; g_cmd[pos + 1u] = target; g_cmd[pos + 2u] = name;
    g_cmd_n = pos + 3u; cmd_note_non_draw(GLC_BIND_RB, pos);
    return 1;
}
int isaac_gl_batch_fbo_tex2d(uint32_t target, uint32_t attach, uint32_t textarget, uint32_t tex, int32_t level) {
    if (!cmd_batch_on()) return 0;
    cmd_ensure(6u);
    uint32_t pos = g_cmd_n;
    g_cmd[pos] = GLC_FBO_TEX2D; g_cmd[pos + 1u] = target; g_cmd[pos + 2u] = attach;
    g_cmd[pos + 3u] = textarget; g_cmd[pos + 4u] = tex; g_cmd[pos + 5u] = (uint32_t)level;
    g_cmd_n = pos + 6u; cmd_note_non_draw(GLC_FBO_TEX2D, pos);
    return 1;
}
int isaac_gl_batch_fbo_rb(uint32_t target, uint32_t attach, uint32_t rb_target, uint32_t rb) {
    if (!cmd_batch_on()) return 0;
    cmd_ensure(5u);
    uint32_t pos = g_cmd_n;
    g_cmd[pos] = GLC_FBO_RB; g_cmd[pos + 1u] = target; g_cmd[pos + 2u] = attach;
    g_cmd[pos + 3u] = rb_target; g_cmd[pos + 4u] = rb;
    g_cmd_n = pos + 5u; cmd_note_non_draw(GLC_FBO_RB, pos);
    return 1;
}
int isaac_gl_batch_tex_parami(uint32_t target, uint32_t pname, int32_t param) {
    if (!cmd_batch_on()) return 0;
    cmd_ensure(4u);
    uint32_t pos = g_cmd_n;
    g_cmd[pos] = GLC_TEX_PARAMI; g_cmd[pos + 1u] = target; g_cmd[pos + 2u] = pname; g_cmd[pos + 3u] = (uint32_t)param;
    g_cmd_n = pos + 4u; cmd_note_non_draw(GLC_TEX_PARAMI, pos);
    return 1;
}
int isaac_gl_batch_uni_1i(int32_t loc, int32_t val) {
    if (!cmd_batch_on()) return 0;
    cmd_ensure(3u);
    uint32_t pos = g_cmd_n;
    g_cmd[pos] = GLC_UNI_1I; g_cmd[pos + 1u] = (uint32_t)loc; g_cmd[pos + 2u] = (uint32_t)val;
    g_cmd_n = pos + 3u; cmd_note_non_draw(GLC_UNI_1I, pos);
    return 1;
}
int isaac_gl_batch_uni_fv(int32_t loc, uint8_t n, const void *vals) {
    if (!cmd_batch_on() || n < 1u || n > 4u) return 0;
    cmd_ensure(2u + (uint32_t)n);
    uint32_t pos = g_cmd_n;
    uint32_t op = (uint32_t)(GLC_UNI_1F + (n - 1u));
    g_cmd[pos] = op; g_cmd[pos + 1u] = (uint32_t)loc;
    memcpy(&g_cmd[pos + 2u], vals, (size_t)n * 4u);
    g_cmd_n = pos + 2u + (uint32_t)n; cmd_note_non_draw(op, pos);
    return 1;
}
int isaac_gl_batch_uni_iv(int32_t loc, uint8_t n, const void *vals) {
    if (!cmd_batch_on() || n < 1u || n > 4u) return 0;
    if (n == 1u) { int32_t v; memcpy(&v, vals, 4u); return isaac_gl_batch_uni_1i(loc, v); }
    cmd_ensure(2u + (uint32_t)n);
    uint32_t pos = g_cmd_n;
    uint32_t op = (uint32_t)(GLC_UNI_2I + (n - 2u));
    g_cmd[pos] = op; g_cmd[pos + 1u] = (uint32_t)loc;
    memcpy(&g_cmd[pos + 2u], vals, (size_t)n * 4u);
    g_cmd_n = pos + 2u + (uint32_t)n; cmd_note_non_draw(op, pos);
    return 1;
}
int isaac_gl_batch_uni_uiv(int32_t loc, uint8_t n, const void *vals) {
    if (!cmd_batch_on() || n < 1u || n > 4u) return 0;
    cmd_ensure(2u + (uint32_t)n);
    uint32_t pos = g_cmd_n;
    uint32_t op = (uint32_t)(GLC_UNI_1UI + (n - 1u));
    g_cmd[pos] = op; g_cmd[pos + 1u] = (uint32_t)loc;
    memcpy(&g_cmd[pos + 2u], vals, (size_t)n * 4u);
    g_cmd_n = pos + 2u + (uint32_t)n; cmd_note_non_draw(op, pos);
    return 1;
}
int isaac_gl_batch_uni_mat4(int32_t loc, uint8_t transpose, const void *vals) {
    if (!cmd_batch_on()) return 0;
    cmd_ensure(19u);
    uint32_t pos = g_cmd_n;
    g_cmd[pos] = GLC_UNI_MAT4; g_cmd[pos + 1u] = (uint32_t)loc; g_cmd[pos + 2u] = transpose ? 1u : 0u;
    memcpy(&g_cmd[pos + 3u], vals, 64u);
    g_cmd_n = pos + 19u; cmd_note_non_draw(GLC_UNI_MAT4, pos);
    return 1;
}
int isaac_gl_batch_uni_mat_sq(int32_t loc, uint8_t dim, uint8_t transpose, const void *vals) {
    if (!cmd_batch_on() || (dim != 2u && dim != 3u)) return 0;
    uint32_t nw = (uint32_t)dim * (uint32_t)dim;
    uint32_t op = (dim == 2u) ? GLC_UNI_MAT2 : GLC_UNI_MAT3;
    cmd_ensure(3u + nw);
    uint32_t pos = g_cmd_n;
    g_cmd[pos] = op; g_cmd[pos + 1u] = (uint32_t)loc; g_cmd[pos + 2u] = transpose ? 1u : 0u;
    memcpy(&g_cmd[pos + 3u], vals, (size_t)nw * 4u);
    g_cmd_n = pos + 3u + nw; cmd_note_non_draw(op, pos);
    return 1;
}
static inline void cmd_push_bind_buf(uint32_t target, uint32_t buf) {
    cmd_ensure(3u);
    uint32_t pos = g_cmd_n;
    g_cmd[pos] = GLC_BIND_BUF; g_cmd[pos + 1u] = target; g_cmd[pos + 2u] = buf;
    g_cmd_n = pos + 3u; cmd_note_non_draw(GLC_BIND_BUF, pos);
}
static inline void cmd_push_attrib_enable(uint32_t idx, uint8_t on) {
    cmd_ensure(2u);
    uint32_t pos = g_cmd_n;
    uint32_t op = on ? GLC_ENABLE_ATTR : GLC_DISABLE_ATTR;
    g_cmd[pos] = op; g_cmd[pos + 1u] = idx;
    g_cmd_n = pos + 2u; cmd_note_non_draw(op, pos);
}
static inline void cmd_push_attrib_ptr(uint32_t idx, GLint size, GLenum type, GLboolean norm, GLsizei stride, uint32_t off) {
    cmd_ensure(7u);
    uint32_t pos = g_cmd_n;
    g_cmd[pos] = GLC_ATTRIB_PTR;
    g_cmd[pos + 1u] = idx; g_cmd[pos + 2u] = (uint32_t)size; g_cmd[pos + 3u] = type;
    g_cmd[pos + 4u] = norm ? 1u : 0u; g_cmd[pos + 5u] = (uint32_t)stride; g_cmd[pos + 6u] = off;
    g_cmd_n = pos + 7u; cmd_note_non_draw(GLC_ATTRIB_PTR, pos);
}
static inline void cmd_push_bind_vao(GLuint vao) {
    if (g_last_op == GLC_BIND_VAO) { g_cmd[g_last_op_pos + 1u] = vao; ++g_batch_peephole; return; }
    cmd_ensure(2u);
    uint32_t pos = g_cmd_n;
    g_cmd[pos] = GLC_BIND_VAO; g_cmd[pos + 1u] = vao;
    g_cmd_n = pos + 2u; cmd_note_non_draw(GLC_BIND_VAO, pos);
}
#else
void isaac_gl_flush_batch(void) {}
void isaac_gl_unbind_vao(void) {}
#endif

/* a glEnable/DisableVertexAttribArray the draw applies (1), or one the caller sends now (0) */
int isaac_gl_attr_deferred(GLuint index) { return attr_mode() >= 1 && index < ISAAC_MAX_ATTRIBS; }

static void bind_array_buffer(GLuint buf) {
    if (attr_mode() >= 1 && g_gl_bound_vbo == buf) { ++g_skip_bind; g_bound_vbo = buf; return; }
    glBindBuffer(GL_ARRAY_BUFFER, buf);
    g_gl_bound_vbo = buf;
    g_bound_vbo = buf;
}
/* at a draw: the engine's enable set, sent as the difference */
static void sync_enables(void) {
    if (attr_mode() < 1) return;
    for (unsigned i = 0; i < ISAAC_MAX_ATTRIBS; ++i) {
        uint8_t want = (uint8_t)(g_attribs[i].enabled != 0);
        if (g_gl_attr_on[i] == want) continue;
        g_gl_attr_on[i] = want;
        ++g_sent_enable;
        if (want) glEnableVertexAttribArray(i); else glDisableVertexAttribArray(i);
    }
}
static unsigned type_size(GLenum t);
static void point_attrib(unsigned i, const attrib_state *a, uint32_t off) {
    gl_ptr *p = &g_gl_ptr[i];
    if (attr_mode() >= 1 && p->set && p->size == a->size && p->type == a->type && p->normalized == a->normalized
        && p->stride == a->stride && p->off == off && p->buf == g_bound_vbo) { ++g_skip_ptr; return; }
    p->size = a->size; p->type = a->type; p->normalized = a->normalized; p->stride = a->stride;
    p->off = off; p->buf = g_bound_vbo;
    /* a call WebGL rejects changes nothing: remember only what it accepts */
    switch (a->type) {
    case GL_BYTE: case GL_UNSIGNED_BYTE: case GL_SHORT: case GL_UNSIGNED_SHORT: case GL_INT: case GL_UNSIGNED_INT:
    case GL_FLOAT: case GL_HALF_FLOAT: case GL_INT_2_10_10_10_REV: case GL_UNSIGNED_INT_2_10_10_10_REV:
        p->set = a->size >= 1 && a->size <= 4 && a->stride >= 0 && a->stride <= 255
              && off % type_size(a->type) == 0 && (uint32_t)a->stride % type_size(a->type) == 0; break;
    default: p->set = 0; break;
    }
    ++g_sent_ptr;
    glVertexAttribPointer(i, a->size, a->type, a->normalized, a->stride, (const void *)(uintptr_t)off);
}

/* stats, reported by isaac_gl_report() -- this is a hot path, so it is
 * measured rather than guessed at. */
static uint64_t g_draws, g_indices_scanned, g_vertex_bytes, g_index_bytes;

static unsigned type_size(GLenum t) {
    switch (t) {
    case GL_BYTE: case GL_UNSIGNED_BYTE:   return 1;
    case GL_SHORT: case GL_UNSIGNED_SHORT: case GL_HALF_FLOAT: return 2;
    case GL_INT: case GL_UNSIGNED_INT: case GL_FLOAT: return 4;
    default: return 4;
    }
}

void isaac_gl_reset_state(void) {
    extern void isaac_lazy_scratch_reset(void);
    isaac_gl_flush_batch();
    isaac_lazy_scratch_reset();
#ifdef ISAAC_WEB
    vao_unbind_gl_now();
    for (unsigned s = 0u; s < GL_VAO_CACHE_SLOTS; ++s) {
        if (g_vao_cache[s].vao) glDeleteVertexArrays(1, &g_vao_cache[s].vao);
    }
    memset(g_vao_cache, 0, sizeof g_vao_cache);
    g_vao_next = 0u;
    g_last_draw_vao = 0u;
    for (unsigned k = 0; k < 2; ++k)
        if (g_quad_ibo[k]) glDeleteBuffers(1, &g_quad_ibo[k]);
    if (g_vring.buf) glDeleteBuffers(1, &g_vring.buf);
    if (g_iring.buf) glDeleteBuffers(1, &g_iring.buf);
#endif
    memset(g_quad_ibo, 0, sizeof g_quad_ibo);
    memset(g_quad_quads, 0, sizeof g_quad_quads);
    memset(g_quad_pat, 0, sizeof g_quad_pat);
    g_quad_pat_set = 0;
    memset(g_attribs, 0, sizeof g_attribs);
    memset(&g_vring, 0, sizeof g_vring);
    memset(&g_iring, 0, sizeof g_iring);
    g_idx_valid = 0;
    g_bound_vbo = 0;
    g_gl_bound_vbo = 0;
    g_bound_ibo = 0;
    memset(g_gl_attr_on, 0, sizeof g_gl_attr_on);
    memset(g_gl_ptr, 0, sizeof g_gl_ptr);
    memset(&g_seg, 0, sizeof g_seg);
    g_ring_low_ram = -1;
}

static void ensure_buffers(void) {
    if (!g_vring.buf) glGenBuffers(1, &g_vring.buf);
    if (!g_iring.buf) glGenBuffers(1, &g_iring.buf);
}

/* Append `bytes` (from `src`, or reserve them when src is NULL) to a ring and
 * return the offset they occupy. Requests are 16-byte aligned so any
 * attribute offset stays aligned to its type. */
static uint32_t ring_put(GLenum target, gl_ring *r, uint32_t initial,
                         const void *src, uint32_t bytes) {
    uint32_t need = (bytes + 15u) & ~15u;
#ifdef ISAAC_WEB
    if (target == GL_ELEMENT_ARRAY_BUFFER) vao_unbind_gl_now();
#endif
    if (target == GL_ARRAY_BUFFER) bind_array_buffer(r->buf);          /* round 107: only when it is not bound */
    else if (attr_mode() >= 1 && target == GL_ELEMENT_ARRAY_BUFFER && g_bound_ibo == r->buf) ++g_skip_bind;
    else glBindBuffer(target, r->buf);
    if (r->cap < need) {                       /* a single draw bigger than the ring: grow it */
        r->cap = need + need / 2;
        if (r->cap < initial) r->cap = initial;
        glBufferData(target, (GLsizeiptr)r->cap, 0, GL_STREAM_DRAW);
        r->head = 0; ++r->gen;
    } else if (r->head + need > r->cap) {      /* wrap: orphan, never overwrite */
        glBufferData(target, (GLsizeiptr)r->cap, 0, GL_STREAM_DRAW);
        r->head = 0; ++r->gen;
        ++r->orphans;
    }
    uint32_t off = r->head;
#ifdef __EMSCRIPTEN__
    if (src) glBufferSubData(target, (GLintptr)off, (GLsizeiptr)bytes, src);
#else
    (void)src;
#endif
    r->head += need;
    return off;
}
uint32_t isaac_gl_ring_head(int which) { return which ? g_iring.head : g_vring.head; }
uint32_t isaac_gl_ring_cap(int which) { return which ? g_iring.cap : g_vring.cap; }
uint32_t isaac_gl_ring_orphans(int which) { return which ? g_iring.orphans : g_vring.orphans; }

/* ------------------------------------------------------- intercepted API -- */

void isaac_gl_enable_vertex_attrib_array(GLuint index) {
    if (index < ISAAC_MAX_ATTRIBS) g_attribs[index].enabled = 1;
}

void isaac_gl_disable_vertex_attrib_array(GLuint index) {
    if (index < ISAAC_MAX_ATTRIBS) g_attribs[index].enabled = 0;
}

void isaac_gl_vertex_attrib_pointer(GLuint index, GLint size, GLenum type,
                                    GLboolean normalized, GLsizei stride,
                                    uint32_t pointer_va) {
    if (index >= ISAAC_MAX_ATTRIBS) {
        isaac_log("[isaac][gl] attrib index %u >= %d; ignoring", index,
                  ISAAC_MAX_ATTRIBS);
        return;
    }
    attrib_state *a = &g_attribs[index];
    a->configured = 1;
    a->size = size;
    a->type = type;
    a->normalized = normalized;
    a->width = (type == GL_INT_2_10_10_10_REV ||
                type == GL_UNSIGNED_INT_2_10_10_10_REV)
        ? 4u : (uint32_t)size * type_size(type);
    a->stride = stride ? stride : (GLsizei)a->width;
    a->client_ptr = pointer_va;
    /* Deliberately NOT forwarded to glVertexAttribPointer here: with no buffer
     * bound WebGL2 would reject it. The real call is issued at draw time once
     * the data is staged. */
}

/* Single-pass scan of the client index array: computes max_index and checks
 * whether the block matches the canonical quad pattern in one sweep. */
static uint32_t scan_indices(uint32_t indices_va, GLsizei count, GLenum type,
                             int check_quad, int *is_quad_out, int *ok) {
    uint32_t maxi = 0;
    int quad = check_quad && count >= 6 && (count % 6) == 0
            && (type == GL_UNSIGNED_SHORT || type == GL_UNSIGNED_INT);
    *ok = 1;
    switch (type) {
    case GL_UNSIGNED_BYTE: {
        const uint8_t *p = (const uint8_t *)isaac_g(indices_va);
        for (GLsizei i = 0; i < count; ++i) if (p[i] > maxi) maxi = p[i];
        quad = 0;
        break;
    }
    case GL_UNSIGNED_SHORT: {
        const uint16_t *p = (const uint16_t *)isaac_g(indices_va);
        if (quad && !g_quad_pat_set) {
            uint32_t pat[6];
            int p_ok = 1;
            for (int j = 0; j < 6; ++j) { pat[j] = p[j]; if (pat[j] > 3u) p_ok = 0; }
            if (p_ok) { memcpy(g_quad_pat, pat, sizeof pat); g_quad_pat_set = 1; }
            else quad = 0;
        }
        if (quad) {
            const uint32_t p0 = g_quad_pat[0], p1 = g_quad_pat[1], p2 = g_quad_pat[2],
                           p3 = g_quad_pat[3], p4 = g_quad_pat[4], p5 = g_quad_pat[5];
            uint32_t pm = p0;
            if (p1 > pm) pm = p1;
            if (p2 > pm) pm = p2;
            if (p3 > pm) pm = p3;
            if (p4 > pm) pm = p4;
            if (p5 > pm) pm = p5;
            GLsizei i = 0;
            uint32_t base = 0u;
#ifdef __wasm_simd128__
            if (count >= 24) {
                const uint16_t q0 = (uint16_t)p0, q1 = (uint16_t)p1, q2 = (uint16_t)p2,
                               q3 = (uint16_t)p3, q4 = (uint16_t)p4, q5 = (uint16_t)p5;
                v128_t e0 = wasm_i16x8_make(q0, q1, q2, q3, q4, q5, (uint16_t)(q0 + 4u), (uint16_t)(q1 + 4u));
                v128_t e1 = wasm_i16x8_make((uint16_t)(q2 + 4u), (uint16_t)(q3 + 4u), (uint16_t)(q4 + 4u), (uint16_t)(q5 + 4u),
                                            (uint16_t)(q0 + 8u), (uint16_t)(q1 + 8u), (uint16_t)(q2 + 8u), (uint16_t)(q3 + 8u));
                v128_t e2 = wasm_i16x8_make((uint16_t)(q4 + 8u), (uint16_t)(q5 + 8u), (uint16_t)(q0 + 12u), (uint16_t)(q1 + 12u),
                                            (uint16_t)(q2 + 12u), (uint16_t)(q3 + 12u), (uint16_t)(q4 + 12u), (uint16_t)(q5 + 12u));
                const v128_t step = wasm_i16x8_splat(16);
                for (; i + 24 <= count && base + 15u <= 65535u; i += 24, base += 16u) {
                    v128_t c0 = wasm_i16x8_eq(wasm_v128_load(p + i), e0);
                    v128_t c1 = wasm_i16x8_eq(wasm_v128_load(p + i + 8), e1);
                    v128_t c2 = wasm_i16x8_eq(wasm_v128_load(p + i + 16), e2);
                    if (!wasm_i16x8_all_true(wasm_v128_and(wasm_v128_and(c0, c1), c2))) break;
                    e0 = wasm_i16x8_add(e0, step);
                    e1 = wasm_i16x8_add(e1, step);
                    e2 = wasm_i16x8_add(e2, step);
                }
                if (base > 0u) maxi = pm + base - 4u;
            }
#endif
            for (; i < count; i += 6, base += 4u) {
                uint32_t v0 = p[i], v1 = p[i + 1], v2 = p[i + 2],
                         v3 = p[i + 3], v4 = p[i + 4], v5 = p[i + 5];
                if (v0 != p0 + base || v1 != p1 + base || v2 != p2 + base ||
                    v3 != p3 + base || v4 != p4 + base || v5 != p5 + base) {
                    quad = 0;
                    for (; i < count; ++i) if (p[i] > maxi) maxi = p[i];
                    break;
                }
                uint32_t m = pm + base;
                if (m > maxi) maxi = m;
            }
            if (quad) {
                /* Exact max for canonical quad block (usually 4*q - 1, exact even if a vertex unused) */
                maxi = pm + 4u * ((uint32_t)(count / 6) - 1u);
            }
        } else {
            for (GLsizei i = 0; i < count; ++i) if (p[i] > maxi) maxi = p[i];
        }
        break;
    }
    case GL_UNSIGNED_INT: {
        const uint32_t *p = (const uint32_t *)isaac_g(indices_va);
        if (quad && !g_quad_pat_set) {
            uint32_t pat[6];
            int p_ok = 1;
            for (int j = 0; j < 6; ++j) { pat[j] = p[j]; if (pat[j] > 3u) p_ok = 0; }
            if (p_ok) { memcpy(g_quad_pat, pat, sizeof pat); g_quad_pat_set = 1; }
            else quad = 0;
        }
        if (quad) {
            const uint32_t p0 = g_quad_pat[0], p1 = g_quad_pat[1], p2 = g_quad_pat[2],
                           p3 = g_quad_pat[3], p4 = g_quad_pat[4], p5 = g_quad_pat[5];
            GLsizei i = 0;
            for (uint32_t base = 0u; i < count; i += 6, base += 4u) {
                if (p[i] != p0 + base || p[i + 1] != p1 + base || p[i + 2] != p2 + base ||
                    p[i + 3] != p3 + base || p[i + 4] != p4 + base || p[i + 5] != p5 + base) {
                    quad = 0;
                    for (; i < count; ++i) if (p[i] > maxi) maxi = p[i];
                    break;
                }
            }
            if (quad) {
                uint32_t pm = p0;
                if (p1 > pm) pm = p1;
                if (p2 > pm) pm = p2;
                if (p3 > pm) pm = p3;
                if (p4 > pm) pm = p4;
                if (p5 > pm) pm = p5;
                maxi = pm + 4u * ((uint32_t)(count / 6) - 1u);
            }
        } else {
            for (GLsizei i = 0; i < count; ++i) if (p[i] > maxi) maxi = p[i];
        }
        break;
    }
    default:
        isaac_log("[isaac][gl] glDrawElements: unsupported index type 0x%x", type);
        *ok = 0;
        *is_quad_out = 0;
        return 0;
    }
    g_indices_scanned += (uint64_t)count;
    *is_quad_out = quad;
    return maxi;
}

static uint32_t attribute_span(const attrib_state *a, uint32_t count) {
    return count ? (count - 1u) * (uint32_t)a->stride + a->width : 0;
}

static uint32_t attribute_offset(uint32_t offset, const attrib_state *a) {
    /* Preserve the source's alignment, including invalid unaligned inputs. */
    return offset + ((a->client_ptr - offset) & (type_size(a->type) - 1u));
}

/* Stage every enabled client attribute and point GL at the staged copy.
 * vertex_count is max_index+1 for indexed draws, or first+count for arrays.
 * Returns v0, the vertex at which the staged vertex 0 sits for the pointers:
 * 0 unless the draw can be shifted (shift_limit > 0: v0 + vertex_count must
 * stay within it) and the pointers already describe its layout (round 107,
 * mode 2: the still pointers above). */
static uint32_t stage_attributes(uint32_t vertex_count, uint32_t shift_limit) {
    /* The common case is a single interleaved array: several attributes with
     * the same stride, pointers a few bytes apart. Detect it so the memory is
     * uploaded once rather than once per attribute. */
    uint32_t base = 0xFFFFFFFFu, top = 0, mask = 0;
    int any = 0, interleaved = 1;
    GLsizei stride0 = 0;
    for (unsigned i = 0; i < ISAAC_MAX_ATTRIBS; ++i) {
        attrib_state *a = &g_attribs[i];
        if (!a->enabled || !a->configured || !a->client_ptr) continue;
        if (!any) { stride0 = a->stride; any = 1; }
        else if (a->stride != stride0) interleaved = 0;
        mask |= 1u << i;
        uint32_t lo = a->client_ptr;
        uint32_t hi = lo + attribute_span(a, vertex_count);
        if (lo < base) base = lo;
        if (hi > top)  top = hi;
    }
    if (!any) return 0;
    /* Keep each source pointer's low bits when rebasing mixed scalar types. */
    if (vertex_count) base &= ~3u;

    if (interleaved && (top - base) <= (uint32_t)stride0 * vertex_count + 256) {
        uint32_t bytes = top - base;
        int still = attr_mode() >= 2 && shift_limit && stride0 > 0 && (stride0 & 3) == 0;
        if (still && g_seg.valid && g_seg.gen == g_vring.gen && g_vring.buf && g_seg.stride == stride0 && g_seg.mask == mask) {
            /* the pointers describe this layout: place the bytes a whole number of
             * 4-vertex groups past their base (4 * stride is a multiple of 16) */
            int same = 1;
            for (unsigned i = 0; i < ISAAC_MAX_ATTRIBS && same; ++i) {
                if (!(mask & (1u << i))) continue;
                const attrib_state *a = &g_attribs[i];
                const gl_ptr *p = &g_gl_ptr[i];
                same = g_seg.rel[i] == a->client_ptr - base && p->set && p->buf == g_vring.buf
                    && p->size == a->size && p->type == a->type && p->normalized == a->normalized
                    && p->stride == a->stride && p->off == g_seg.base + g_seg.rel[i];
            }
            if (same) {
                uint64_t unit = 4u * (uint64_t)(uint32_t)stride0;
                uint64_t k = ((uint64_t)(g_vring.head - g_seg.base) + unit - 1u) / unit;
                uint64_t at = g_seg.base + k * unit;
                if (at + bytes <= g_vring.cap && 4u * k + vertex_count <= shift_limit) {
                    bind_array_buffer(g_vring.buf);
#ifdef __EMSCRIPTEN__
                    glBufferSubData(GL_ARRAY_BUFFER, (GLintptr)at, (GLsizeiptr)bytes, isaac_g(base));
#endif
                    g_vring.head = (uint32_t)at + ((bytes + 15u) & ~15u);
                    g_vertex_bytes += bytes;
                    ++g_seg_draws;
                    return (uint32_t)(4u * k);
                }
            }
        }
        uint32_t at = ring_put(GL_ARRAY_BUFFER, &g_vring, ring_vertex_bytes(),
                               isaac_g(base), bytes);
        g_vertex_bytes += bytes;
        for (unsigned i = 0; i < ISAAC_MAX_ATTRIBS; ++i) {
            attrib_state *a = &g_attribs[i];
            if (!a->enabled || !a->configured || !a->client_ptr) continue;
            point_attrib(i, a, at + (a->client_ptr - base));
            g_seg.rel[i] = a->client_ptr - base;
        }
        /* these pointers are the base the next draws of this layout use */
        g_seg.valid = still; g_seg.gen = g_vring.gen; g_seg.base = at; g_seg.mask = mask; g_seg.stride = stride0;
        if (still) ++g_seg_moves;
        return 0;
    }
    g_seg.valid = 0;

    /* Fallback: separate arrays. Upload them back to back into one buffer and
     * hand each attribute its own offset. */
    uint32_t total = 0;
    for (unsigned i = 0; i < ISAAC_MAX_ATTRIBS; ++i) {
        attrib_state *a = &g_attribs[i];
        if (!a->enabled || !a->configured || !a->client_ptr) continue;
        if (vertex_count) total = attribute_offset(total, a);
        total += attribute_span(a, vertex_count);
    }
    uint32_t at = ring_put(GL_ARRAY_BUFFER, &g_vring, ring_vertex_bytes(), 0, total);
    uint32_t off = 0;
    for (unsigned i = 0; i < ISAAC_MAX_ATTRIBS; ++i) {
        attrib_state *a = &g_attribs[i];
        if (!a->enabled || !a->configured || !a->client_ptr) continue;
        if (vertex_count) off = attribute_offset(off, a);
        uint32_t bytes = attribute_span(a, vertex_count);
#ifdef __EMSCRIPTEN__
        glBufferSubData(GL_ARRAY_BUFFER, (GLintptr)(at + off), (GLsizeiptr)bytes,
                        isaac_g(a->client_ptr));
#endif
        point_attrib(i, a, at + off);
        off += bytes;
        g_vertex_bytes += bytes;
    }
    return 0;
}

#ifdef ISAAC_WEB
static void sync_enables_batched(void) {
    if (attr_mode() < 1) return;
    for (unsigned i = 0; i < ISAAC_MAX_ATTRIBS; ++i) {
        uint8_t want = (uint8_t)(g_attribs[i].enabled != 0);
        if (g_gl_attr_on[i] == want) continue;
        g_gl_attr_on[i] = want;
        ++g_sent_enable;
        cmd_push_attrib_enable(i, want);
    }
}

static void point_attrib_batched(unsigned i, const attrib_state *a, uint32_t off) {
    gl_ptr *p = &g_gl_ptr[i];
    if (attr_mode() >= 1 && p->set && p->size == a->size && p->type == a->type && p->normalized == a->normalized
        && p->stride == a->stride && p->off == off && p->buf == g_vring.buf) { ++g_skip_ptr; return; }
    p->size = a->size; p->type = a->type; p->normalized = a->normalized; p->stride = a->stride;
    p->off = off; p->buf = g_vring.buf;
    switch (a->type) {
    case GL_BYTE: case GL_UNSIGNED_BYTE: case GL_SHORT: case GL_UNSIGNED_SHORT: case GL_INT: case GL_UNSIGNED_INT:
    case GL_FLOAT: case GL_HALF_FLOAT: case GL_INT_2_10_10_10_REV: case GL_UNSIGNED_INT_2_10_10_10_REV:
        p->set = a->size >= 1 && a->size <= 4 && a->stride >= 0 && a->stride <= 255
              && off % type_size(a->type) == 0 && (uint32_t)a->stride % type_size(a->type) == 0; break;
    default: p->set = 0; break;
    }
    ++g_sent_ptr;
    cmd_push_attrib_ptr(i, a->size, a->type, a->normalized, a->stride, off);
}

static int attrib_vao_ok(const attrib_state *a, uint32_t rel) {
    switch (a->type) {
    case GL_BYTE: case GL_UNSIGNED_BYTE: case GL_SHORT: case GL_UNSIGNED_SHORT:
    case GL_INT: case GL_UNSIGNED_INT: case GL_FLOAT: case GL_HALF_FLOAT:
    case GL_INT_2_10_10_10_REV: case GL_UNSIGNED_INT_2_10_10_10_REV:
        break;
    default:
        return 0;
    }
    uint32_t ts = (a->type == GL_INT_2_10_10_10_REV || a->type == GL_UNSIGNED_INT_2_10_10_10_REV)
                  ? 4u : type_size(a->type);
    return a->size >= 1 && a->size <= 4 && a->stride > 0 && a->stride <= 255
        && (rel % ts) == 0u && ((uint32_t)a->stride % ts) == 0u;
}

static void vring_alloc_or_orphan(uint32_t min_bytes) {
    ensure_buffers();
    uint32_t need = (min_bytes + 15u) & ~15u;
    bind_array_buffer(g_vring.buf);
    if (g_vring.cap < need) {
        g_vring.cap = need + need / 2u;
        if (g_vring.cap < ring_vertex_bytes()) g_vring.cap = ring_vertex_bytes();
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)g_vring.cap, 0, GL_STREAM_DRAW);
    } else {
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)g_vring.cap, 0, GL_STREAM_DRAW);
        ++g_vring.orphans;
    }
    g_vring.head = 0u;
    ++g_vring.gen;
}

static GLuint vao_lookup_or_create(GLuint ibo, uint32_t vao_base, uint32_t mask,
                                   GLsizei stride0, uint32_t base) {
    for (unsigned s = 0u; s < GL_VAO_CACHE_SLOTS; ++s) {
        const gl_vao_ent *e = &g_vao_cache[s];
        if (!e->valid || e->vbo != g_vring.buf || e->ibo != ibo ||
            e->base != vao_base || e->mask != mask || e->stride != stride0) continue;
        int match = 1;
        for (unsigned i = 0u; i < ISAAC_MAX_ATTRIBS && match; ++i) {
            if (!(mask & (1u << i))) continue;
            const attrib_state *a = &g_attribs[i];
            match = (e->rel[i] == a->client_ptr - base) &&
                    (e->size[i] == a->size) &&
                    (e->type[i] == a->type) &&
                    (e->norm[i] == (uint8_t)(a->normalized != 0));
        }
        if (match) { ++g_vao_hits; return e->vao; }
    }
    isaac_gl_flush_batch();
    gl_vao_ent *e = NULL;
    for (unsigned s = 0u; s < GL_VAO_CACHE_SLOTS; ++s) {
        if (!g_vao_cache[s].valid) { e = &g_vao_cache[s]; break; }
    }
    if (!e) e = &g_vao_cache[g_vao_next++ & (GL_VAO_CACHE_SLOTS - 1u)];
    if (!e->vao) glGenVertexArrays(1, &e->vao);
    if (!e->vao) return 0u;
    glBindVertexArray(e->vao);
    g_gl_bound_vao = e->vao;
    g_bound_vao = e->vao;
    bind_array_buffer(g_vring.buf);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
    for (unsigned i = 0u; i < ISAAC_MAX_ATTRIBS; ++i) {
        if (mask & (1u << i)) {
            const attrib_state *a = &g_attribs[i];
            uint32_t rel = a->client_ptr - base;
            glEnableVertexAttribArray(i);
            glVertexAttribPointer(i, a->size, a->type, a->normalized, a->stride,
                                  (const void *)(uintptr_t)(vao_base + rel));
            e->rel[i] = rel;
            e->size[i] = a->size;
            e->type[i] = a->type;
            e->norm[i] = (uint8_t)(a->normalized != 0);
        } else {
            glDisableVertexAttribArray(i);
            e->rel[i] = 0u; e->size[i] = 0; e->type[i] = 0u; e->norm[i] = 0u;
        }
    }
    e->vbo = g_vring.buf;
    e->ibo = ibo;
    e->base = vao_base;
    e->mask = mask;
    e->stride = stride0;
    e->valid = 1u;
    ++g_vao_creates;
    return e->vao;
}

/* Attempt to queue a canonical quad draw into the deferred vertex staging +
 * linear-memory WebGL2 command buffer. Continues staging across layout changes,
 * FBO switches, clears, and viewports until the ring wraps or staging fills.
 * Returns 1 if handled (queued/coalesced), 0 to fall back to immediate draw. */
static int try_batch_quad_draw(GLenum mode, GLsizei count, GLenum type, uint32_t vertex_count) {
    if (!quad_batch_on()) return 0;
    uint32_t base = 0xFFFFFFFFu, top = 0u, mask = 0u;
    int any = 0, interleaved = 1;
    GLsizei stride0 = 0;
    for (unsigned i = 0; i < ISAAC_MAX_ATTRIBS; ++i) {
        const attrib_state *a = &g_attribs[i];
        if (!a->enabled || !a->configured || !a->client_ptr) continue;
        if (!any) { stride0 = a->stride; any = 1; }
        else if (a->stride != stride0) interleaved = 0;
        mask |= 1u << i;
        uint32_t lo = a->client_ptr;
        uint32_t hi = lo + attribute_span(a, vertex_count);
        if (lo < base) base = lo;
        if (hi > top) top = hi;
    }
    if (!any || !interleaved || stride0 <= 0 || stride0 > 255 || (stride0 & 3) != 0) return 0;
    if (vertex_count) base &= ~3u;
    if ((top - base) > (uint32_t)stride0 * vertex_count + 256u) return 0;
    const uint32_t bytes = top - base;
    if (bytes == 0u || bytes > GL_VSTAGE_BYTES) return 0;

    if (g_cmd_n + 160u > GL_CMD_WORDS) isaac_gl_flush_batch();

    const uint32_t shift_limit = (type == GL_UNSIGNED_INT) ? (1u << 26) : 65536u;
    const int kb = (type == GL_UNSIGNED_INT) ? 1 : 0;
    const uint32_t draw_quads = (uint32_t)count / 6u;
    uint32_t v0 = 0u, at = 0u;
    GLuint use_vao = 0u;

    /* Release 33: WebGL2 VAO layout cache fastpath (1 bindVertexArray per
     * layout switch instead of per-draw vertexAttribPointer/enable/disable). */
    int try_vao = vao_mode() && vertex_count <= shift_limit;
    for (unsigned i = 0u; i < ISAAC_MAX_ATTRIBS && try_vao; ++i) {
        if (!(mask & (1u << i))) continue;
        if (!attrib_vao_ok(&g_attribs[i], g_attribs[i].client_ptr - base)) try_vao = 0;
    }
    if (try_vao) {
        if (!g_vring.buf || g_vring.cap < bytes) {
            isaac_gl_flush_batch();
            vring_alloc_or_orphan(bytes);
        }
        const uint64_t unit = 4u * (uint64_t)(uint32_t)stride0;
        const uint64_t span = (uint64_t)shift_limit * (uint64_t)(uint32_t)stride0;
        uint32_t vao_base = 0u;
        uint64_t k = ((uint64_t)g_vring.head + unit - 1u) / unit;
        uint64_t at64 = k * unit;
        int fit = (at64 + bytes <= g_vring.cap) && (4u * k + vertex_count <= shift_limit);
        if (!fit && g_vring.head < g_vring.cap) {
            uint64_t bucket = (span >= 131072ull) ? ((span - 65536ull) & ~15ull) : ((span >> 1) & ~15ull);
            if (bucket >= 65536ull && (uint64_t)g_vring.head >= bucket) {
                uint32_t cand_base = (uint32_t)(((uint64_t)g_vring.head / bucket) * bucket);
                uint64_t ck = (((uint64_t)g_vring.head - cand_base) + unit - 1u) / unit;
                uint64_t cat = (uint64_t)cand_base + ck * unit;
                if (cat + bytes <= g_vring.cap && 4u * ck + vertex_count <= shift_limit) {
                    vao_base = cand_base;
                    k = ck;
                    at64 = cat;
                    fit = 1;
                }
            }
        }
        if (!fit) {
            isaac_gl_flush_batch();
            vring_alloc_or_orphan(bytes);
            vao_base = 0u;
            k = 0u;
            at64 = 0u;
            fit = (bytes <= g_vring.cap) && (vertex_count <= shift_limit);
        }
        if (fit) {
            const uint32_t need_q = (uint32_t)k + draw_quads;
            if (!g_quad_ibo[kb] || g_quad_quads[kb] < need_q) {
                isaac_gl_flush_batch();
                if (!quad_ibo_ready(type, need_q)) return 0;
            }
            at = (uint32_t)at64;
            v0 = (uint32_t)(4u * k);
            if (g_vstage_used > 0u &&
                (g_vstage_vring_gen != g_vring.gen || at < g_vstage_vring_base ||
                 (at - g_vstage_vring_base) + bytes > GL_VSTAGE_BYTES)) {
                isaac_gl_flush_batch();
            }
            use_vao = vao_lookup_or_create(g_quad_ibo[kb], vao_base, mask, stride0, base);
            if (use_vao) {
                g_vring.head = at + ((bytes + 15u) & ~15u);
                ++g_seg_draws;
                if (g_bound_vao != use_vao) {
                    cmd_push_bind_vao(use_vao);
                    g_bound_vao = use_vao;
                    ++g_vao_binds;
                } else {
                    ++g_vao_bind_skips;
                }
            }
        }
    }

    if (!use_vao) {
        if (g_bound_vao != 0u) {
            cmd_push_bind_vao(0u);
            g_bound_vao = 0u;
        }
        int reused_seg = 0;
        if (g_seg.valid && g_seg.gen == g_vring.gen && g_vring.buf &&
            g_seg.stride == stride0 && g_seg.mask == mask) {
            int same = 1;
            for (unsigned i = 0; i < ISAAC_MAX_ATTRIBS && same; ++i) {
                if (!(mask & (1u << i))) continue;
                const attrib_state *a = &g_attribs[i];
                const gl_ptr *p = &g_gl_ptr[i];
                same = g_seg.rel[i] == a->client_ptr - base && p->set && p->buf == g_vring.buf
                    && p->size == a->size && p->type == a->type && p->normalized == a->normalized
                    && p->stride == a->stride && p->off == g_seg.base + g_seg.rel[i];
            }
            if (same) {
                uint64_t unit = 4u * (uint64_t)(uint32_t)stride0;
                uint64_t k = ((uint64_t)(g_vring.head - g_seg.base) + unit - 1u) / unit;
                uint64_t at64 = g_seg.base + k * unit;
                if (at64 + bytes <= g_vring.cap && 4u * k + vertex_count <= shift_limit) {
                    const uint32_t need_q = (uint32_t)k + draw_quads;
                    if (!g_quad_ibo[kb] || g_quad_quads[kb] < need_q) {
                        isaac_gl_flush_batch();
                        if (!quad_ibo_ready(type, need_q)) return 0;
                    }
                    at = (uint32_t)at64;
                    v0 = (uint32_t)(4u * k);
                    reused_seg = 1;
                }
            }
        }

        if (!reused_seg) {
            const uint32_t need = (bytes + 15u) & ~15u;
            const uint32_t cand = g_vring.head;
            int can_append = g_vring.buf && cand + need <= g_vring.cap
                && g_quad_ibo[kb] && g_quad_quads[kb] >= draw_quads
                && (!g_vstage_used || (g_vstage_vring_gen == g_vring.gen && cand >= g_vstage_vring_base
                                       && (cand - g_vstage_vring_base) + bytes <= GL_VSTAGE_BYTES));
            if (can_append) {
                at = cand;
                g_vring.head = at + need;
                g_bound_vbo = g_vring.buf;
            } else {
                isaac_gl_flush_batch();
                if (!quad_ibo_ready(type, draw_quads)) return 0;
                at = ring_put(GL_ARRAY_BUFFER, &g_vring, ring_vertex_bytes(), NULL, bytes);
            }
            sync_enables_batched();
            for (unsigned i = 0; i < ISAAC_MAX_ATTRIBS; ++i) {
                const attrib_state *a = &g_attribs[i];
                if (!a->enabled || !a->configured || !a->client_ptr) continue;
                point_attrib_batched(i, a, at + (a->client_ptr - base));
                g_seg.rel[i] = a->client_ptr - base;
            }
            g_seg.valid = 1; g_seg.gen = g_vring.gen; g_seg.base = at; g_seg.mask = mask; g_seg.stride = stride0;
            ++g_seg_moves;
            v0 = 0u;
        } else {
            if (g_vstage_used > 0u &&
                (g_vstage_vring_gen != g_vring.gen || at < g_vstage_vring_base ||
                 (at - g_vstage_vring_base) + bytes > GL_VSTAGE_BYTES)) {
                isaac_gl_flush_batch();
            }
            g_vring.head = at + ((bytes + 15u) & ~15u);
            sync_enables_batched();
            ++g_seg_draws;
        }
    }

    int had_vstage = (g_vstage_used != 0u);
    if (!had_vstage) {
        g_vstage_vring_base = at;
        g_vstage_used = 0u;
        g_vstage_vring_gen = g_vring.gen;
    }
    const uint32_t rel = at - g_vstage_vring_base;
    if (rel > g_vstage_used) memset(g_vstage + g_vstage_used, 0, rel - g_vstage_used);
    memcpy(g_vstage + rel, isaac_g(base), bytes);
    g_vstage_used = rel + bytes;
    g_vertex_bytes += bytes;

    const GLuint ibo = g_quad_ibo[kb];
    if (!use_vao && g_bound_ibo != ibo) {
        cmd_push_bind_buf(GL_ELEMENT_ARRAY_BUFFER, ibo);
        g_bound_ibo = ibo;
    }
    const uint32_t ioff = (v0 / 4u) * 6u * type_size(type);
    /* Coalesce adjacent identical-state GL_TRIANGLES quad draws when vertices are
     * contiguous in the static quad IBO. */
    if (g_last_draw_pos != 0xffffffffu && mode == 4u && vertex_count == draw_quads * 4u) {
        uint32_t *prev = &g_cmd[g_last_draw_pos];
        if (prev[0] == GLC_DRAW_ELEM && prev[1] == mode && prev[3] == type &&
            g_last_draw_ibo == ibo && g_last_draw_vao == use_vao &&
            g_last_draw_v0 + (prev[2] / 6u) * 4u == v0 &&
            g_last_draw_v0 / 4u + (prev[2] + (uint32_t)count) / 6u <= g_quad_quads[kb]) {
            prev[2] += (uint32_t)count;
            ++g_batch_merged;
            ++g_batch_subdatas_saved;
            ++g_batch_queued;
            ++g_draws; ++g_quad_draws;
            return 1;
        }
    }
    cmd_ensure(5u);
    uint32_t pos = g_cmd_n;
    g_cmd[pos] = GLC_DRAW_ELEM;
    g_cmd[pos + 1u] = mode;
    g_cmd[pos + 2u] = (uint32_t)count;
    g_cmd[pos + 3u] = type;
    g_cmd[pos + 4u] = ioff;
    g_cmd_n = pos + 5u;
    g_last_draw_pos = pos;
    g_last_draw_v0 = v0;
    g_last_draw_ibo = ibo;
    g_last_draw_vao = use_vao;
    g_last_op = GLC_DRAW_ELEM;
    g_last_op_pos = pos;
    if (had_vstage) ++g_batch_subdatas_saved;
    ++g_batch_queued;
    ++g_draws; ++g_quad_draws;
    return 1;
}

/* Direct canonical quad draw for native QuadBatch::Flush (0x00a67bd0): skips
 * index scanning when the static quad IBO matches {0, 2, 1, 1, 2, 3}. */
int isaac_gl_draw_canonical_quads(GLenum mode, uint32_t quads, GLenum type) {
    if (!quads) return 1;
    if (!quad_mode() || type != GL_UNSIGNED_SHORT) return 0;
    if (!g_quad_pat_set) {
        g_quad_pat[0] = 0u; g_quad_pat[1] = 2u; g_quad_pat[2] = 1u;
        g_quad_pat[3] = 1u; g_quad_pat[4] = 2u; g_quad_pat[5] = 3u;
        g_quad_pat_set = 1;
    } else if (g_quad_pat[0] != 0u || g_quad_pat[1] != 2u || g_quad_pat[2] != 1u ||
               g_quad_pat[3] != 1u || g_quad_pat[4] != 2u || g_quad_pat[5] != 3u) {
        return 0;
    }
    ensure_buffers();
    return try_batch_quad_draw(mode, (GLsizei)(quads * 6u), type, quads * 4u);
}
#endif

void isaac_gl_draw_elements(GLenum mode, GLsizei count, GLenum type,
                            uint32_t indices_va) {
    if (count <= 0) return;
    ensure_buffers();

    int ok = 0, quad = 0;
    uint32_t maxi = scan_indices(indices_va, count, type, quad_mode(), &quad, &ok);
    if (!ok) return;
#ifdef ISAAC_WEB
    if (quad && try_batch_quad_draw(mode, count, type, maxi + 1u)) return;
    isaac_gl_flush_batch();
    vao_unbind_gl_now();
#endif
    sync_enables();                                  /* round 107: the enable set, as a difference */

    uint32_t ibytes = (uint32_t)count * type_size(type);
    uint32_t iat;
    const uint8_t *isrc = (const uint8_t *)isaac_g(indices_va);
    /* a quad block may be drawn from any quad of the static buffer, so its
     * vertices may sit past the pointers' base (round 107, within the index
     * type's reach); any other index block needs the pointers on its data */
    uint32_t v0 = stage_attributes(maxi + 1u, quad ? (type == GL_UNSIGNED_INT ? (1u << 26) : 65536u) : 0u);
    int qready = quad && quad_ibo_ready(type, v0 / 4u + (uint32_t)count / 6u);
    if (quad && !qready && v0) {
        g_seg.valid = 0;                             /* the static buffer cannot reach that far: restage on the data */
        v0 = stage_attributes(maxi + 1u, 0u);
        qready = quad_ibo_ready(type, (uint32_t)count / 6u);
    }
    if (qready) {
        /* the static quad indices, from quad v0/4 (from the start when v0 is 0) */
        glDrawElements(mode, count, type, (const void *)(uintptr_t)((v0 / 4u) * 6u * type_size(type)));
        ++g_draws; ++g_quad_draws;
        return;
    }
    if (g_quad_pat_set) ++g_quad_other;
    if (g_idx_valid && ibytes == g_idx_len && ibytes <= IDX_KEEP && g_idx_gen == g_iring.gen && g_iring.buf
        && memcmp(isrc, g_idx_last, ibytes) == 0) {
        iat = g_idx_at; ++g_idx_reuse;               /* the same indices: already in the ring */
        if (g_bound_ibo != g_iring.buf) { glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_iring.buf); g_bound_ibo = g_iring.buf; }
    } else {
        iat = ring_put(GL_ELEMENT_ARRAY_BUFFER, &g_iring, ring_index_bytes(), isrc, ibytes);
        g_bound_ibo = g_iring.buf;                   /* ring_put bound it */
        g_index_bytes += ibytes;
        if (ibytes <= IDX_KEEP) { memcpy(g_idx_last, isrc, ibytes); g_idx_len = ibytes; g_idx_at = iat; g_idx_gen = g_iring.gen; g_idx_valid = 1; }
        else g_idx_valid = 0;
    }

    glDrawElements(mode, count, type, (const void *)(uintptr_t)iat);
    ++g_draws;
}

void isaac_gl_draw_arrays(GLenum mode, GLint first, GLsizei count) {
    if (count <= 0) return;
    isaac_gl_flush_batch();
#ifdef ISAAC_WEB
    vao_unbind_gl_now();
#endif
    ensure_buffers();
    sync_enables();                                  /* round 107 */
    /* Exact: no scan needed, the range is stated by the call. The draw may
     * start past the pointers' base (round 107): first + v0. */
    uint32_t v0 = stage_attributes((uint32_t)first + (uint32_t)count, first >= 0 ? (1u << 30) : 0u);
    glDrawArrays(mode, first + (GLint)v0, count);
    ++g_draws;
}

void isaac_gl_draw_arrays_instanced(GLenum mode, GLint first, GLsizei count,
                                    GLsizei prims) {
    if (count <= 0 || prims <= 0) return;
    isaac_gl_flush_batch();
#ifdef ISAAC_WEB
    vao_unbind_gl_now();
#endif
    ensure_buffers();
    sync_enables();                                  /* round 107 */
    uint32_t v0 = stage_attributes((uint32_t)first + (uint32_t)count, first >= 0 ? (1u << 30) : 0u);
#ifdef __EMSCRIPTEN__
    glDrawArraysInstanced(mode, first + (GLint)v0, count, prims);
#else
    (void)v0;
    (void)mode;
#endif
    ++g_draws;
}

void isaac_gl_report(void) {
    isaac_log("[isaac][gl] client-array emulation: %llu draws, %llu indices "
              "scanned, %llu vertex bytes staged, %llu index bytes staged; "
              "rings orphaned %u / %u times (vertex %u KB, index %u KB); %u identical index blocks reused; "
              "%u draws on the static quad index buffer (pattern %u %u %u %u %u %u), %u index blocks not the pattern",
              (unsigned long long)g_draws,
              (unsigned long long)g_indices_scanned,
              (unsigned long long)g_vertex_bytes,
              (unsigned long long)g_index_bytes,
              g_vring.orphans, g_iring.orphans, g_vring.cap >> 10, g_iring.cap >> 10, g_idx_reuse,
              g_quad_draws, g_quad_pat[0], g_quad_pat[1], g_quad_pat[2], g_quad_pat[3], g_quad_pat[4], g_quad_pat[5], g_quad_other);
    isaac_log("[isaac][gl] attribute state (ISAAC_GL_ATTR=%d): %u buffer binds and %u pointers skipped, %u pointers and "
              "%u enable/disable sent; %u draws on the still pointers, %u new bases",
              attr_mode(), g_skip_bind, g_skip_ptr, g_sent_ptr, g_sent_enable, g_seg_draws, g_seg_moves);
#ifdef ISAAC_WEB
    if (g_batch_queued || g_batch_flushes)
        isaac_log("[isaac][gl] WebGL2 cmd-buffer batch (ISAAC_GL_BATCH=%d): %u draws batched in %u flushes "
                  "(%u cmd words, %u peephole), %u bufferSubData skipped, %u drawElements merged",
                  cmd_batch_on(), g_batch_queued, g_batch_flushes, g_batch_cmds_exec, g_batch_peephole,
                  g_batch_subdatas_saved, g_batch_merged);
    if (g_vao_creates || g_vao_hits)
        isaac_log("[isaac][gl] WebGL2 VAO cache (ISAAC_GL_VAO=%d): %u created, %u hits, %u binds (%u skipped)",
                  vao_mode(), g_vao_creates, g_vao_hits, g_vao_binds, g_vao_bind_skips);
#endif
}
