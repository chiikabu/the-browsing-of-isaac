/* host_gl_webgl.c -- the WEB build's GL backend (round 13c).
 *
 * Every opengl32 entry point the game resolves through wglGetProcAddress is
 * forwarded to the real GLES3 function emscripten binds to the page's WebGL2
 * context (created by wglCreateContext in host_shims_gl.c). The node build
 * keeps the headless fake in host_shims_gl.c; this file compiles only with
 * -DISAAC_WEB=1 (build_boot.py --web).
 *
 * Calling convention on the guest side: __stdcall, arguments on the guest
 * stack (isaac_arg), floats as raw IEEE bits, doubles as two slots, pointers
 * as guest VAs. Guest memory is the wasm heap, so a guest pointer becomes a
 * host pointer with isaac_g() and can be handed to GL directly (input arrays,
 * output arrays, strings).
 *
 * What the census (round 13a, 60 frames) says the game passes, and how it
 * maps:
 *   textures      glTexImage2D(RGBA|RGB, RGBA|RGB, UNSIGNED_BYTE), NEAREST /
 *                 LINEAR filters, CLAMP_TO_EDGE / REPEAT wrap   -> 1:1
 *   targets       renderbuffer DEPTH_COMPONENT24, color attachment 0 texture,
 *                 GL_FRAMEBUFFER_BINDING read back                 -> 1:1
 *   state         BLEND / DEPTH_TEST / CULL_FACE, GREATER, BACK/FRONT,
 *                 FUNC_ADD, (ONE, ONE_MINUS_SRC_ALPHA) premultiplied -> 1:1
 *   geometry      client-side arrays, TRIANGLES + UNSIGNED_SHORT
 *                 -> host_gl_clientarrays.c stages them into VBOs
 *   shaders       23 programs, GLSL ES 1.00 style sources
 *                 (attribute/varying, precision highp) -> 1:1
 *   desktop-only  glClearDepth(double) -> glClearDepthf; glDrawArraysInstancedEXT
 *                 -> glDrawArraysInstanced; NV/ATI/ARB oddities -> no-ops
 * Nothing needed enum translation. Unknown values are still passed through
 * and would surface as GL errors, which isaac_web_present() polls once per
 * frame (glGetError) and logs. */
#ifdef ISAAC_WEB
#include "isaac_host.h"
#include "shim_decls.h"

#include <GLES3/gl3.h>
#include <stdlib.h>                    /* round 60: getenv for the band switch, ahead of the report */

/* Round 60: a large upload goes in bands. Chrome's GL client stages every
 * texImage2D through a mapped transfer chunk sized for the upload, and keeps
 * the chunk: one 4096x4096 RGBA sheet (64 MB) left a 64 MB and a 32 MB chunk
 * resident in the renderer and, as shared memory, in the GPU process for the
 * page's life (memory-infra, drive_memory.mjs). The same texels arrive as a
 * null allocation plus glTexSubImage2D rows of at most TEX_BAND_BYTES, so the
 * chunk never grows past that. RGBA / RGB / LUMINANCE(_ALPHA) UNSIGNED_BYTE
 * only (all the engine uses); the unpack alignment is the default 4 (the
 * engine never sets it). ISAAC_GL_TEX_BAND=0 keeps the whole uploads (the A/B). */
#define TEX_BAND_BYTES (4u << 20)
#define TEX_BAND_BYTES_LOW_RAM (1u << 20)
#define TEX_BAND_BYTES_ULTRA_LOW_RAM (512u << 10)
static int g_tex_band_mode = -1;
static int g_gl_low_ram = -1;
static uint32_t g_tex_uploads, g_tex_banded, g_tex_bands;
/* Image retention is charged once at submission, including deferred images.
 * Track the RGBA equivalent separately from the source format and from
 * actual transfers (which can occur much later, or widen RGB to RGBA). */
static uint64_t g_tex_image_bytes, g_tex_rgba_bytes, g_tex_upload_bytes;
uint64_t isaac_gl_tex_image_bytes(void) { return g_tex_image_bytes; }
static uint32_t tex_bpp(uint32_t format, uint32_t type) {
    switch (type) {
    case GL_UNSIGNED_SHORT_5_6_5: case GL_UNSIGNED_SHORT_4_4_4_4:
    case GL_UNSIGNED_SHORT_5_5_5_1: return 2u;
    case GL_UNSIGNED_INT_2_10_10_10_REV: case GL_UNSIGNED_INT_24_8:
    case GL_UNSIGNED_INT_10F_11F_11F_REV: case GL_UNSIGNED_INT_5_9_9_9_REV: return 4u;
    case GL_FLOAT_32_UNSIGNED_INT_24_8_REV: return 8u;
    }
    uint32_t channels;
    switch (format) {
    case GL_RED: case GL_RED_INTEGER: case GL_DEPTH_COMPONENT:
    case GL_LUMINANCE: case GL_ALPHA: channels = 1u; break;
    case GL_RG: case GL_RG_INTEGER: case GL_LUMINANCE_ALPHA: channels = 2u; break;
    case GL_RGB: case GL_RGB_INTEGER: channels = 3u; break;
    default: channels = 4u; break;
    }
    switch (type) {
    case GL_HALF_FLOAT: case GL_SHORT: case GL_UNSIGNED_SHORT: return channels * 2u;
    case GL_FLOAT: case GL_INT: case GL_UNSIGNED_INT: return channels * 4u;
    default: return channels;
    }
}
static void tex_note_image(uint32_t w, uint32_t h, uint32_t format, uint32_t type) {
    uint64_t pixels = (uint64_t)w * h;
    g_tex_image_bytes += pixels * tex_bpp(format, type);
    g_tex_rgba_bytes += pixels * 4u;
}
static int tex_band_mode(void) {
    if (g_tex_band_mode < 0) { const char *e = getenv("ISAAC_GL_TEX_BAND"); g_tex_band_mode = (e && *e == '0') ? 0 : 1; }
    return g_tex_band_mode;
}
static inline int gl_low_ram(void) {
    if (g_gl_low_ram < 0) {
        const char *e = getenv("ISAAC_LOW_RAM");
        int v = (e && *e) ? atoi(e) : 0;
        g_gl_low_ram = v > 0 ? v : 0;
    }
    return g_gl_low_ram;
}
static inline uint32_t tex_band_bytes(void) {
    int lr = gl_low_ram();
    if (lr >= 2) return TEX_BAND_BYTES_ULTRA_LOW_RAM;
    return lr >= 1 ? TEX_BAND_BYTES_LOW_RAM : TEX_BAND_BYTES;
}
#include <emscripten.h>
#include <emscripten/html5.h>
#include <stdlib.h>
#include <string.h>

#define A(i)      isaac_arg(cpu, (i))
#define AF(i)     arg_f(cpu, (i))
#define AP(i)     arg_p(cpu, (i))
#define RET0      do { cpu->EAX = 0; return; } while (0)

static float arg_f(CpuState *restrict cpu, unsigned i) {
    uint32_t bits = isaac_arg(cpu, i);
    float f;
    memcpy(&f, &bits, 4);
    return f;
}
static void *arg_p(CpuState *restrict cpu, unsigned i) {
    uint32_t va = isaac_arg(cpu, i);
    return va ? isaac_g(va) : NULL;
}

/* client-array emulation (host_gl_clientarrays.c) */
void isaac_gl_enable_vertex_attrib_array(GLuint index);
int isaac_gl_attr_deferred(GLuint index);
void isaac_gl_disable_vertex_attrib_array(GLuint index);
void isaac_gl_vertex_attrib_pointer(GLuint index, GLint size, GLenum type,
                                    GLboolean normalized, GLsizei stride,
                                    uint32_t pointer_va);
void isaac_gl_draw_elements(GLenum mode, GLsizei count, GLenum type, uint32_t indices_va);
void isaac_gl_draw_arrays_instanced(GLenum mode, GLint first, GLsizei count, GLsizei prims);
void isaac_gl_flush_batch(void);
void isaac_gl_unbind_vao(void);
int  isaac_gl_batch_active(void);
int  isaac_gl_batch_active_tex(uint32_t unit);
int  isaac_gl_batch_bind_tex(uint32_t target, uint32_t name);
int  isaac_gl_batch_use_prog(uint32_t prog);
int  isaac_gl_batch_blend_eq(uint32_t mode);
int  isaac_gl_batch_blend_func(uint32_t sr, uint32_t dr, uint32_t sa, uint32_t da);
int  isaac_gl_batch_uni_1i(int32_t loc, int32_t val);
int  isaac_gl_batch_uni_fv(int32_t loc, uint8_t n, const void *vals);
int  isaac_gl_batch_uni_iv(int32_t loc, uint8_t n, const void *vals);
int  isaac_gl_batch_uni_uiv(int32_t loc, uint8_t n, const void *vals);
int  isaac_gl_batch_uni_mat4(int32_t loc, uint8_t transpose, const void *vals);
int  isaac_gl_batch_uni_mat_sq(int32_t loc, uint8_t dim, uint8_t transpose, const void *vals);
int  isaac_gl_batch_cap(uint32_t cap, uint8_t on);
int  isaac_gl_batch_viewport(uint32_t x, uint32_t y, uint32_t w, uint32_t h);
int  isaac_gl_batch_clear_color(uint32_t r, uint32_t g, uint32_t b, uint32_t a);
int  isaac_gl_batch_clear_depth(uint32_t d_bits);
int  isaac_gl_batch_clear(uint32_t mask);
int  isaac_gl_batch_cull_face(uint32_t mode);
int  isaac_gl_batch_depth_func(uint32_t func);
int  isaac_gl_batch_bind_fbo(uint32_t target, uint32_t name);
int  isaac_gl_batch_bind_rb(uint32_t target, uint32_t name);
int  isaac_gl_batch_fbo_tex2d(uint32_t target, uint32_t attach, uint32_t textarget, uint32_t tex, int32_t level);
int  isaac_gl_batch_fbo_rb(uint32_t target, uint32_t attach, uint32_t rb_target, uint32_t rb);
int  isaac_gl_batch_tex_parami(uint32_t target, uint32_t pname, int32_t param);
int  isaac_gl_draw_canonical_quads(GLenum mode, uint32_t quads, GLenum type);
void isaac_gl_fast_report(void);
int  isaac_web_gl_ready(void);
static inline int gl_check_mode(void);
/* Release 32: render-gate frame timing (host_shims_win.c) & lazy drip hooks (host_gl_lazy.c) */
double isaac_render_gate_update_ms(void);
double isaac_render_gate_render_ms(void);
double isaac_render_gate_carry_ms(void);
typedef int (*isaac_lazy_drip_exec_fn)(uint32_t name, double *elapsed_ms_out);
typedef double (*isaac_lazy_devmem_fn)(void);
void isaac_gl_lazy_set_drip_hooks(isaac_lazy_drip_exec_fn exec_fn, isaac_lazy_devmem_fn devmem_fn);
void isaac_gl_lazy_set_settled(void);
static int web_lazy_drip_exec(uint32_t name, double *elapsed_ms_out);
/* the host-side GL cache (host_gl_cache.c, round 37) */
void isaac_glc_rb_bind(uint32_t name);
void isaac_glc_rb_storage(uint32_t fmt, uint32_t w, uint32_t h, uint32_t samples);
void isaac_glc_rb_delete(uint32_t name);
int  isaac_glc_rb_param(uint32_t pname, uint32_t *out);
void isaac_glc_tex_active(uint32_t unit);
void isaac_glc_tex_bind(uint32_t target, uint32_t name);
void isaac_glc_tex_image(uint32_t target);
void isaac_glc_tex_delete(uint32_t name);
void isaac_glc_fbo_bind(uint32_t target, uint32_t name);
void isaac_glc_fbo_attach(uint32_t target, uint32_t attachment, uint8_t kind, uint32_t name, uint32_t extra);
void isaac_glc_fbo_delete(uint32_t name);
int  isaac_glc_fbo_status(uint32_t target, uint32_t *status);
void isaac_glc_fbo_set_status(uint32_t target, uint32_t status);
int  isaac_glc_loc_get(uint32_t prog, uint8_t kind, const char *name, int32_t *loc);
void isaac_glc_loc_put(uint32_t prog, uint8_t kind, const char *name, int32_t loc);
void isaac_glc_loc_flush(uint32_t prog);
void isaac_glc_count_readpixels(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t fmt, uint32_t bpp);
void isaac_glc_report(void);
uint32_t isaac_glc_tex_ifmt(uint32_t name);                                    /* round 124 */
int isaac_gl_sub_rgb_into_rgba(uint32_t ifmt, uint32_t format, uint32_t type);
size_t isaac_gl_rgb_rows_to_rgba(const uint8_t *src, uint32_t w, uint32_t rows, uint32_t align, uint8_t *dst);

static uint32_t g_gl_calls, g_gl_errors;
static uint32_t g_present_count;
static uint32_t g_lazy_at_draw, g_lazy_at_write, g_lazy_at_attach, g_lazy_at_drip; /* round 97 + R32 */
static uint32_t g_rgb_widened;                                        /* round 124: RGB rows widened for an RGBA texture */
static uint32_t g_rp_throttled;                                       /* Release 31: 1x1 PBO re-issues skipped while fresh or in-flight */
static uint32_t g_rp_skipped;                                         /* Release 39: 1x1 footprint readbacks skipped on low-RAM mobile GPUs */
static uint32_t g_fbo_depth_invalidated;                              /* Release 39: offscreen FBO depth RBs invalidated before switch (TBDR) */

/* Round 44: redundant state calls are not forwarded. The engine re-issues
 * the same glUseProgram (73 a frame), glActiveTexture(GL_TEXTURE0) (30),
 * glBindTexture (30), glBlendFuncSeparate (32, four distinct tuples in a
 * run) and glViewport (9, eight distinct) every frame; each is a wasm->JS->
 * native round trip. The state below mirrors what GL holds, is updated on
 * every forwarded call, and a call that would set what is already set is
 * skipped (counted; the report prints the census). A program or texture
 * deletion clears what referred to it; a name GL is still using cannot be
 * handed out again, so an equal name always is the same object. */
#define GLS_UNITS 32
static uint32_t gls_prog, gls_unit, gls_tex2d[GLS_UNITS], gls_texcube[GLS_UNITS];
static uint32_t gls_lazy_bound_mask;                /* bit u set iff gls_tex2d[u]-1 is pending in host_gl_lazy */
static uint32_t gls_blend[4], gls_blend_eq, gls_vp[4];
static uint8_t gls_prog_ok, gls_unit_ok, gls_blend_ok, gls_blend_eq_ok, gls_vp_ok;
static uint8_t gls_cap_known[4], gls_cap_on[4];
static uint32_t gls_fbo_draw, gls_fbo_read, gls_rb, gls_cc[4], gls_cd, gls_dfunc, gls_cull;
static uint8_t  gls_fbo_draw_ok, gls_fbo_read_ok, gls_rb_ok, gls_cc_ok, gls_cd_ok, gls_dfunc_ok, gls_cull_ok;
static uint32_t gls_skip_prog, gls_skip_unit, gls_skip_tex, gls_skip_blend, gls_skip_vp, gls_skip_cap;
static uint32_t gls_skip_fbo, gls_skip_rb, gls_skip_fbo_att, gls_skip_cc, gls_skip_misc, gls_skip_texparam;
static int gls_cap_slot(uint32_t cap) {
    if (cap == GL_BLEND) return 0;
    if (cap == GL_DEPTH_TEST) return 1;
    if (cap == GL_CULL_FACE) return 2;
    if (cap == GL_SCISSOR_TEST) return 3;
    return -1;
}

/* Release 31: FBO attachment shadow cache (tracks up to 64 FBOs x 4 attachment
 * points so redundant glFramebufferTexture2D / glFramebufferRenderbuffer calls
 * emit zero commands). Invalidated on delete of the FBO, texture, or RB. */
#define GLS_FBO_SLOTS 64
#define GLS_FBO_ATTS  4
typedef struct {
    uint32_t attach, target, obj;
    int32_t  level;
    uint8_t  live, kind; /* 0 = renderbuffer, 1 = texture */
} gls_fbo_att_ent;
typedef struct {
    uint32_t fb;
    uint8_t  live;
    gls_fbo_att_ent att[GLS_FBO_ATTS];
} gls_fbo_ent;
static gls_fbo_ent g_gls_fbo[GLS_FBO_SLOTS];

static uint32_t gls_bound_fbo_for(uint32_t target, int *ok_out) {
    if (target == GL_FRAMEBUFFER) {
        *ok_out = gls_fbo_draw_ok && gls_fbo_read_ok && gls_fbo_draw == gls_fbo_read;
        return gls_fbo_draw;
    }
    if (target == GL_DRAW_FRAMEBUFFER) { *ok_out = gls_fbo_draw_ok; return gls_fbo_draw; }
    if (target == GL_READ_FRAMEBUFFER) { *ok_out = gls_fbo_read_ok; return gls_fbo_read; }
    *ok_out = 0;
    return 0u;
}
static int gls_fbo_att_same_or_set(uint32_t target, uint32_t attach, uint8_t kind,
                                   uint32_t subtarget, uint32_t obj, int32_t level) {
    int ok = 0;
    uint32_t fb = gls_bound_fbo_for(target, &ok);
    if (!ok || !fb) return 0;
    gls_fbo_ent *fe = NULL, *free_fe = NULL;
    for (unsigned i = 0; i < GLS_FBO_SLOTS; ++i) {
        if (g_gls_fbo[i].live && g_gls_fbo[i].fb == fb) { fe = &g_gls_fbo[i]; break; }
        if (!g_gls_fbo[i].live && !free_fe) free_fe = &g_gls_fbo[i];
    }
    if (!fe) {
        if (!free_fe) return 0;
        fe = free_fe;
        memset(fe, 0, sizeof *fe);
        fe->live = 1;
        fe->fb = fb;
    }
    gls_fbo_att_ent *ae = NULL, *free_ae = NULL;
    for (unsigned k = 0; k < GLS_FBO_ATTS; ++k) {
        if (fe->att[k].live && fe->att[k].attach == attach) { ae = &fe->att[k]; break; }
        if (!fe->att[k].live && !free_ae) free_ae = &fe->att[k];
    }
    if (ae) {
        if (ae->kind == kind && ae->target == subtarget && ae->obj == obj && ae->level == level) return 1;
        ae->kind = kind; ae->target = subtarget; ae->obj = obj; ae->level = level;
        return 0;
    }
    if (free_ae) {
        free_ae->live = 1; free_ae->attach = attach; free_ae->kind = kind;
        free_ae->target = subtarget; free_ae->obj = obj; free_ae->level = level;
    }
    return 0;
}
static void gls_fbo_att_drop_fb(uint32_t fb) {
    for (unsigned i = 0; i < GLS_FBO_SLOTS; ++i)
        if (g_gls_fbo[i].live && g_gls_fbo[i].fb == fb) g_gls_fbo[i].live = 0;
}
static void gls_fbo_att_drop_obj(uint8_t kind, uint32_t obj) {
    if (!obj) return;
    for (unsigned i = 0; i < GLS_FBO_SLOTS; ++i) {
        if (!g_gls_fbo[i].live) continue;
        for (unsigned k = 0; k < GLS_FBO_ATTS; ++k)
            if (g_gls_fbo[i].att[k].live && g_gls_fbo[i].att[k].kind == kind && g_gls_fbo[i].att[k].obj == obj)
                g_gls_fbo[i].att[k].live = 0;
    }
}
/* Release 39: return GL_DEPTH_ATTACHMENT / GL_DEPTH_STENCIL_ATTACHMENT if
 * offscreen FBO `fb` currently holds a live renderbuffer depth attachment
 * (safe to discard on Mali/TBDR when switching away; never a depth texture). */
static GLenum gls_fbo_depth_rb_attach(uint32_t fb) {
    if (!fb) return 0u;
    for (unsigned i = 0; i < GLS_FBO_SLOTS; ++i) {
        if (!g_gls_fbo[i].live || g_gls_fbo[i].fb != fb) continue;
        for (unsigned k = 0; k < GLS_FBO_ATTS; ++k) {
            const gls_fbo_att_ent *ae = &g_gls_fbo[i].att[k];
            if (ae->live && ae->kind == 0u && ae->obj != 0u &&
                (ae->attach == GL_DEPTH_ATTACHMENT || ae->attach == GL_DEPTH_STENCIL_ATTACHMENT))
                return (GLenum)ae->attach;
        }
        break;
    }
    return 0u;
}
static int gl_invalidate_depth_mode(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("ISAAC_GL_INVALIDATE_DEPTH");
        if (e && *e) v = (*e != '0') ? 1 : 0;
        else v = (gl_low_ram() >= 1) ? 1 : 0;
    }
    return v;
}

/* Release 31: 2D texture parameter shadow cache (MIN/MAG filter, WRAP S/T). */
#define GLS_TEXPARAM_MAX 4096u
static uint32_t g_tex_param[GLS_TEXPARAM_MAX][4];
static uint8_t  g_tex_param_mask[GLS_TEXPARAM_MAX];
static inline int texparam_slot(uint32_t pname) {
    switch (pname) {
    case 0x2800u: return 0; /* GL_TEXTURE_MAG_FILTER */
    case 0x2801u: return 1; /* GL_TEXTURE_MIN_FILTER */
    case 0x2802u: return 2; /* GL_TEXTURE_WRAP_S */
    case 0x2803u: return 3; /* GL_TEXTURE_WRAP_T */
    default: return -1;
    }
}

/* Round 48 + Release 31: collision-free direct uniform shadow table for the
 * common sequential WebGL program/location IDs (prog < 64, loc < 32), backed
 * by a 2-way associative overflow table. Also skips loc == -1 on a live
 * program (GLES3/WebGL2 guaranteed silent no-op). */
#define GLS_ATTRIBS 16
static uint8_t gls_attrib_on[GLS_ATTRIBS], gls_attrib_known[GLS_ATTRIBS];
static uint32_t gls_skip_attrib, gls_skip_uniform;
#define GLU_FAST_PROGS 64u
#define GLU_FAST_LOCS  32u
#define GLU_SLOTS      2048u
typedef struct { uint32_t prog; int32_t loc; uint8_t kind, n, live; uint32_t v[16]; } glu_ent;
static glu_ent g_glu_fast[GLU_FAST_PROGS][GLU_FAST_LOCS];
static glu_ent g_glu[GLU_SLOTS];
static inline int glu_match_or_put(glu_ent *e, int32_t loc, uint8_t kind, const void *vals, unsigned n) {
    if (e->live && e->prog == gls_prog && e->loc == loc && e->kind == kind && e->n == n
        && memcmp(e->v, vals, n * 4u) == 0) return 1;
    e->live = 1; e->prog = gls_prog; e->loc = loc; e->kind = kind; e->n = (uint8_t)n;
    memcpy(e->v, vals, n * 4u);
    return 0;
}
/* 1 when the current program already holds these n words at loc (kind tells the call apart) */
static int glu_same(int32_t loc, uint8_t kind, const void *vals, unsigned n) {
    if (!gls_prog_ok || n > 16u) return 0;
    if (loc == -1 && gls_prog != 0u) return 1;
    if (gls_prog < GLU_FAST_PROGS && (uint32_t)loc < GLU_FAST_LOCS)
        return glu_match_or_put(&g_glu_fast[gls_prog][(uint32_t)loc], loc, kind, vals, n);
    uint32_t h = (gls_prog * 2654435761u) ^ ((uint32_t)loc * 40503u);
    uint32_t set = ((h ^ (h >> 16)) & ((GLU_SLOTS >> 1) - 1u)) << 1;
    glu_ent *e0 = &g_glu[set], *e1 = &g_glu[set + 1u];
    if (e0->live && e0->prog == gls_prog && e0->loc == loc) return glu_match_or_put(e0, loc, kind, vals, n);
    if (e1->live && e1->prog == gls_prog && e1->loc == loc) return glu_match_or_put(e1, loc, kind, vals, n);
    glu_ent *dst = !e0->live ? e0 : !e1->live ? e1 : ((h & 1u) ? e1 : e0);
    return glu_match_or_put(dst, loc, kind, vals, n);
}
static void glu_forget(uint32_t prog) {
    if (prog < GLU_FAST_PROGS) memset(g_glu_fast[prog], 0, sizeof g_glu_fast[prog]);
    for (unsigned i = 0; i < GLU_SLOTS; ++i) if (g_glu[i].live && g_glu[i].prog == prog) g_glu[i].live = 0;
}

/* Fingerprints cover the canonical fragment GLSL bytes, including CRLF,
 * so compatibility fixes never rewrite unknown/mod shaders. */
static int canonical_shader_kind(const char *source) {
    size_t length = strlen(source);
    int kind;
    uint64_t expected;
    if (length == 679u) {
        kind = 2; expected = UINT64_C(0x67586182f37f0e86);
    } else if (length == 1243u) {
        kind = 3; expected = UINT64_C(0x0265052d96e9aff9);
    } else return 0;
    uint64_t hash = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < length; ++i)
        hash = (hash ^ (uint8_t)source[i]) * UINT64_C(1099511628211);
    return hash == expected ? kind : 0;
}
/* GLSL ES 1.00 requires a loop-local index declaration. Both fingerprinted
 * fragments (Bloom and Hallucination) declare i/j outside their two loops
 * and never use either index afterward. Shadowing those unused declarations
 * preserves every iteration and fixes the measured ANGLE compile errors.
 * Exactly eight bytes are added, within glShaderSource's existing padding.
 * Unknown/mod shaders are not rewritten. */
static void canonical_shader_loops(char *source) {
    char *cursor = source;
    while ((cursor = strstr(cursor, "for")) != NULL) {
        cursor += 3;
        while (*cursor == ' ' || *cursor == '\t') ++cursor;
        if (*cursor != '(') continue;
        ++cursor;
        memmove(cursor + 4, cursor, strlen(cursor) + 1);
        memcpy(cursor, "int ", 4);
        cursor += 4;
    }
}
/* ---- context capability answers the shared shim delegates here ---------- */
void isaac_web_get_integerv(uint32_t pname, uint32_t out) {
    if (pname == GL_FRAMEBUFFER_BINDING && gls_fbo_draw_ok) {
        if (isaac_is_guest_va(out)) isaac_w32(out, gls_fbo_draw);
        return;
    }
    GLint v[4] = {0, 0, 0, 0};
    if (isaac_web_gl_ready()) { isaac_gl_flush_batch(); glGetIntegerv((GLenum)pname, v); }
    if (isaac_is_guest_va(out)) isaac_w32(out, (uint32_t)v[0]);
    if (pname == 0x0D3Au && isaac_is_guest_va(out + 4)) isaac_w32(out + 4, (uint32_t)v[1]);
}

/* ---- frame presentation --------------------------------------------------- */
EM_JS(void, isaac_present_js, (const uint8_t *px, int w, int h), {
    if (typeof Module.isaacPresent === "function") Module.isaacPresent(px, w, h);
});
/* The canvas already shows every frame; the readback exists only so the
 * runner can keep PNGs. Reading a 960x540 frame back is 2 MB through
 * glReadPixels, which stalls the GL pipeline, so ask the page first and skip
 * the whole thing for the frames it does not want (round 17). A page that
 * defines no hook keeps the old behaviour and gets every frame. */
EM_JS(int, isaac_wants_frame_js, (unsigned n), {
    if (typeof Module.isaacWantsFrame !== "function") return 1;
    try { return Module.isaacWantsFrame(n) ? 1 : 0; } catch (e) { return 1; }
});
/* Release 32: detect low-RAM devices (Chromebooks / phones with deviceMemory < 8 GB)
 * so idle GPU texture drip auto-disables under strict memory budgets. Supports
 * Module.isaacDeviceMemory or navigator.deviceMemory overrides for testing. */
EM_JS(double, isaac_device_memory_gb_js, (void), {
    if (typeof Module !== "undefined" && typeof Module.isaacDeviceMemory === "number")
        return Module.isaacDeviceMemory;
    if (typeof navigator !== "undefined" && typeof navigator.deviceMemory === "number")
        return navigator.deviceMemory;
    if (typeof navigator !== "undefined" && /Android|iPhone|iPad|iPod|Mobile/i.test(navigator.userAgent || ""))
        return 4.0;
    return -1.0;
});
static uint8_t *g_present_buf;
static uint32_t g_present_cap;
static double   g_prev_present_ms;
static uint32_t g_drip_idle_streak;
static uint32_t g_drip_cooldown;
static void web_present_readback(void) {
    if (!isaac_wants_frame_js(g_present_count)) return;   /* no PNG wanted: no readback */
    int w = 0, h = 0;
    emscripten_webgl_get_drawing_buffer_size(emscripten_webgl_get_current_context(), &w, &h);
    if (w <= 0 || h <= 0) return;
    uint32_t need = (uint32_t)w * (uint32_t)h * 4u;
    if (need > g_present_cap) {
        free(g_present_buf);
        g_present_buf = (uint8_t *)malloc(need);
        g_present_cap = g_present_buf ? need : 0;
    }
    if (!g_present_buf) return;
    GLint prev = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, g_present_buf);
    glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prev);
    isaac_present_js(g_present_buf, w, h);
}
void isaac_web_present(void) {
    if (!isaac_web_gl_ready()) return;
    isaac_gl_flush_batch();
    ++g_present_count;
    /* Round 37 + Release 39: glGetError is a synchronous GPU-process IPC
     * round-trip. GL errors are sticky until read, so draining every 512th
     * present still catches any; ISAAC_GL_CHECK=1 drains every present. */
    if (gl_check_mode() || (g_present_count & 511u) == 1u) {
        GLenum err;
        while ((err = glGetError()) != GL_NO_ERROR) {
            ++g_gl_errors;
            if (g_gl_errors <= 20)
                isaac_log("[isaac][gl] GL error 0x%x pending at present #%u", err, g_present_count);
        }
    }
    /* Release 32: wire lazy drip hooks once, poll floor/seed preload context,
     * promote any Level::Init textures into the new floor, run optional PNG
     * readback, then drip at most 1 pending texture when the frame is idle. */
    static int drip_hooks_wired;
    if (!drip_hooks_wired) {
        isaac_gl_lazy_set_drip_hooks(web_lazy_drip_exec, isaac_device_memory_gb_js);
        drip_hooks_wired = 1;
    }
    double t_frame = emscripten_get_now();
    double dt_ms = g_prev_present_ms > 0.0 ? (t_frame - g_prev_present_ms) : 999.0;
    int idle_ok = isaac_preload_tick();
    isaac_gl_lazy_set_settled();
    web_present_readback();
    g_prev_present_ms = emscripten_get_now();
    {
        double rg_work = isaac_render_gate_update_ms() + isaac_render_gate_render_ms();
        double active_ms = (rg_work > 0.0) ? rg_work : dt_ms;
        double carry_ms = isaac_render_gate_carry_ms();
        int frame_idle = idle_ok && dt_ms < 20.0 && active_ms < 5.0 && carry_ms < 2.0;
        if (frame_idle) ++g_drip_idle_streak;
        else g_drip_idle_streak = 0u;
        if (g_drip_cooldown > 0u) {
            --g_drip_cooldown;
        } else if (!frame_idle) {
            isaac_gl_lazy_drip(0.0);
        } else if (g_drip_idle_streak >= 2u) {
            if (isaac_gl_lazy_drip(5.0 - active_ms))
                g_drip_cooldown = 1u;
        }
    }
}
void isaac_web_gl_report(void) {
    isaac_log("[isaac][gl] web backend: %u GL calls, %u GL errors, %u frames presented",
              g_gl_calls, g_gl_errors, g_present_count);
    isaac_glc_report();
    isaac_log("[isaac][gl] texture bytes: %llu submitted (%llu RGBA equivalent), %llu transferred",
              (unsigned long long)g_tex_image_bytes, (unsigned long long)g_tex_rgba_bytes,
              (unsigned long long)g_tex_upload_bytes);
    isaac_log("[isaac][gl] texture uploads: %u, %u of them in bands of %u MB (%u bands)%s",
              g_tex_uploads, g_tex_banded, tex_band_bytes() >> 20, g_tex_bands, tex_band_mode() ? "" : " -- ISAAC_GL_TEX_BAND=0");
    isaac_log("[isaac][gl] redundant state calls skipped: useProgram %u, activeTexture %u, bindTexture %u, blend %u, viewport %u, "
              "attrib enables %u, uniforms %u, caps %u",
              gls_skip_prog, gls_skip_unit, gls_skip_tex, gls_skip_blend, gls_skip_vp, gls_skip_attrib, gls_skip_uniform, gls_skip_cap);
    if (gls_skip_fbo + gls_skip_rb + gls_skip_fbo_att + gls_skip_cc + gls_skip_texparam + gls_skip_misc)
        isaac_log("[isaac][gl] extra state calls skipped: fbo %u, rb %u, fboAttach %u, clearState %u, texParam %u, misc %u",
                  gls_skip_fbo, gls_skip_rb, gls_skip_fbo_att, gls_skip_cc, gls_skip_texparam, gls_skip_misc);
    if (g_rp_throttled || g_rp_skipped)
        isaac_log("[isaac][gl] glReadPixels 1x1 PBO re-issues throttled: %u, low-RAM skipped: %u", g_rp_throttled, g_rp_skipped);
    if (g_fbo_depth_invalidated)
        isaac_log("[isaac][gl] offscreen FBO depth attachments invalidated on switch (TBDR): %u", g_fbo_depth_invalidated);
    isaac_gl_fast_report();
    if (g_rgb_widened)
        isaac_log("[isaac][gl] RGB rows widened to RGBA for an RGBA texture: %u glTexSubImage2D call(s)", g_rgb_widened);
    isaac_lazy_tex_report();
    isaac_img_keep_report();
    if (g_lazy_at_draw + g_lazy_at_write + g_lazy_at_attach + g_lazy_at_drip)
        isaac_log("[isaac][gl] kept textures given their pixels at a draw %u, at a write %u, at an attachment %u, at idle drip %u",
                  g_lazy_at_draw, g_lazy_at_write, g_lazy_at_attach, g_lazy_at_drip);
}

/* ---- textures that reach the GPU when first used (round 97) -------------------
 * host_gl_lazy.c keeps a large RGBA upload's pixels instead of forwarding it.
 * The texture is given them the first time it can be seen: a draw while it is
 * bound on any unit, a glTexSubImage2D into it, a framebuffer attachment, or a
 * new upload of another level. A bind alone does not: the engine's loader
 * binds, uploads and may bind again, and only a draw samples. */

/* The upload itself: whole, or banded (round 60). Also the callback through
 * which a kept texture gets its pixels, into whatever is bound on the active unit. */
static void tex_upload(uint32_t target, uint32_t level, uint32_t ifmt, uint32_t w, uint32_t h,
                       uint32_t border, uint32_t format, uint32_t type, const uint8_t *px) {
    uint32_t bpp = tex_bpp(format, type);
    if (px) g_tex_upload_bytes += (uint64_t)w * h * bpp;
    if (type != GL_UNSIGNED_BYTE || (format != GL_RGBA && format != GL_RGB &&
        format != GL_LUMINANCE_ALPHA && format != GL_LUMINANCE && format != GL_ALPHA)) bpp = 0;
    const uint32_t band_bytes = tex_band_bytes();
    if (tex_band_mode() && px && bpp && w > 0 && h > 1 && (uint64_t)w * (uint64_t)h * bpp > (uint64_t)band_bytes) {
        uint32_t row = (w * bpp + 3u) & ~3u;
        uint32_t rows = band_bytes / row;
        uint32_t y;
        if (rows < 1u) rows = 1u;
        glTexImage2D(target, (GLint)level, (GLint)ifmt, (GLsizei)w, (GLsizei)h, (GLint)border, format, type, NULL);
        for (y = 0; y < h; y += rows) {
            uint32_t n = (h - y) < rows ? (h - y) : rows;
            glTexSubImage2D(target, (GLint)level, 0, (GLint)y, (GLsizei)w, (GLsizei)n, format, type, px + (size_t)y * row);
            ++g_tex_bands;
        }
        ++g_tex_banded;
        return;
    }
    glTexImage2D(target, (GLint)level, (GLint)ifmt, (GLsizei)w, (GLsizei)h, (GLint)border, format, type, px);
}
/* round 97d: a kept texture's pixels come back a band at a time (host_gl_lazy.c):
 * no pixels allocates the level, a whole level is a plain upload, a band of rows
 * goes into the level already allocated */
static void lazy_upload(uint32_t target, uint32_t level, uint32_t ifmt, uint32_t w, uint32_t h, uint32_t border,
                        uint32_t format, uint32_t type, uint32_t y, uint32_t rows, const uint8_t *px) {
    if (!px) {
        glTexImage2D(target, (GLint)level, (GLint)ifmt, (GLsizei)w, (GLsizei)h, (GLint)border, format, type, NULL);
        ++g_tex_banded;
    } else if (y == 0 && rows == h) {
        tex_upload(target, level, ifmt, w, h, border, format, type, px);
    } else {
        g_tex_upload_bytes += (uint64_t)w * rows * tex_bpp(format, type);
        glTexSubImage2D(target, (GLint)level, 0, (GLint)y, (GLsizei)w, (GLsizei)rows, format, type, px);
        ++g_tex_bands;
    }
}
/* the 2D texture bound on the active unit (0: none known) */
static uint32_t tex2d_bound(void) {
    uint32_t u = gls_unit_ok ? gls_unit - 0x84C0u : 0u;
    return u < GLS_UNITS && gls_tex2d[u] ? gls_tex2d[u] - 1u : 0u;
}
/* Release 31: O(1) lazy-texture bitmask per bound texture unit. Avoids the
 * 32-unit scan and isaac_lazy_tex_stats() call on every draw when no bound
 * unit currently holds a deferred texture. */
static inline void lazy_sync_unit_bit(uint32_t u) {
    if (u >= GLS_UNITS) return;
    uint32_t s = gls_tex2d[u];
    if (s >= 2u && isaac_lazy_tex_pending(s - 1u)) gls_lazy_bound_mask |= (1u << u);
    else gls_lazy_bound_mask &= ~(1u << u);
}
static void lazy_set_tex_bits(uint32_t name, int on) {
    if (!name) return;
    uint32_t want = name + 1u;
    for (unsigned u = 0; u < GLS_UNITS; ++u) {
        if (gls_tex2d[u] == want) {
            if (on) gls_lazy_bound_mask |= (1u << u);
            else gls_lazy_bound_mask &= ~(1u << u);
        }
    }
}
/* every kept texture bound on some unit gets its pixels before a draw samples it */
static inline void lazy_before_draw(void) {
    if (!gls_lazy_bound_mask) return;
    uint32_t mask = gls_lazy_bound_mask;
    while (mask) {
        unsigned u = (unsigned)__builtin_ctz(mask);
        mask &= mask - 1u;
        uint32_t s = gls_tex2d[u];
        if (s < 2u || !isaac_lazy_tex_pending(s - 1u)) {
            gls_lazy_bound_mask &= ~(1u << u);
            continue;
        }
        isaac_gl_flush_batch();
        uint32_t active = gls_unit_ok ? gls_unit : 0x84C0u;
        if (active != 0x84C0u + u) glActiveTexture(0x84C0u + u);
        isaac_lazy_tex_materialize(s - 1u, lazy_upload);
        if (active != 0x84C0u + u) glActiveTexture(active);
        lazy_set_tex_bits(s - 1u, 0);
        ++g_lazy_at_draw;
    }
}
/* a kept texture that is not (or may not be) bound: bound on the active unit for
 * its upload, then the unit's binding put back */
static void lazy_materialize_unbound(uint32_t name) {
    uint32_t prev = tex2d_bound();
    if (prev != name) glBindTexture(GL_TEXTURE_2D, name);
    isaac_lazy_tex_materialize(name, lazy_upload);
    if (prev != name) glBindTexture(GL_TEXTURE_2D, prev);
}
static int web_lazy_drip_exec(uint32_t name, double *elapsed_ms_out) {
    double t0 = emscripten_get_now();
    lazy_materialize_unbound(name);
    lazy_set_tex_bits(name, 0);
    if (gl_check_mode()) {
        GLenum err;
        while ((err = glGetError()) != GL_NO_ERROR) {
            ++g_gl_errors;
            if (g_gl_errors <= 50) isaac_log("[isaac][gl] isaac_gl_lazy_drip -> GL error 0x%x", err);
        }
    }
    if (elapsed_ms_out) *elapsed_ms_out = emscripten_get_now() - t0;
    ++g_lazy_at_drip;
    return 1;
}

/* ---- RGB rows into an RGBA texture (round 124, issue 18) --------------------
 * Desktop GL takes a glTexSubImage2D whose format is not the texture's and
 * converts; WebGL2 refuses it (GL_INVALID_OPERATION, "Invalid combination of
 * format, type and internalFormat") and uploads nothing. The theoraplayer
 * frame path makes its 1024x1024 frame texture GL_RGBA and writes each decoded
 * 960x544 frame into it as GL_RGB rows, so on the page the ending videos were
 * black while their audio played, on every GPU and in software GL alike. The
 * rows are widened here, alpha 0xff as desktop GL fills it, a band of at most
 * TEX_BAND_BYTES at a time. The unpack alignment is GL's default 4: the
 * engine never sets it (no glPixelStorei is resolved). ISAAC_GL_RGB_WIDEN=0
 * forwards the rows as they are (the A/B: black video, one GL error a frame). */
static int g_rgb_widen_mode = -1;
static uint32_t g_rgb_widen_logged;
static uint8_t *g_rgb_widen_buf;
static size_t g_rgb_widen_cap;
static int rgb_widen_mode(void) {
    if (g_rgb_widen_mode < 0) { const char *e = getenv("ISAAC_GL_RGB_WIDEN"); g_rgb_widen_mode = (e && *e == '0') ? 0 : 1; }
    return g_rgb_widen_mode;
}
static void tex_sub_rgb_as_rgba(uint32_t name, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const uint8_t *px) {
    const uint32_t align = 4u;
    const size_t src_row = ((size_t)w * 3u + align - 1u) / align * align;
    const size_t dst_row = (size_t)w * 4u;
    uint32_t band = dst_row ? (uint32_t)(tex_band_bytes() / dst_row) : 1u;
    if (band < 1u) band = 1u;
    if (band > h) band = h;
    if (!w || !h) return;
    if (dst_row * band > g_rgb_widen_cap) {
        uint8_t *grown = (uint8_t *)realloc(g_rgb_widen_buf, dst_row * band);
        if (!grown) return;
        g_rgb_widen_buf = grown; g_rgb_widen_cap = dst_row * band;
    }
    for (uint32_t r = 0; r < h; r += band) {
        uint32_t n = (h - r) < band ? (h - r) : band;
        isaac_gl_rgb_rows_to_rgba(px + (size_t)r * src_row, w, n, align, g_rgb_widen_buf);
        glTexSubImage2D(GL_TEXTURE_2D, 0, (GLint)x, (GLint)(y + r), (GLsizei)w, (GLsizei)n, GL_RGBA, GL_UNSIGNED_BYTE, g_rgb_widen_buf);
    }
    g_tex_upload_bytes += (uint64_t)w * h * 4u;
    ++g_rgb_widened;
    if (!g_rgb_widen_logged) {
        g_rgb_widen_logged = 1;
        isaac_log("[isaac][gl] glTexSubImage2D: GL_RGB rows into RGBA texture %u (%ux%u at %u,%u) widened to RGBA "
                  "(WebGL2 wants the texture's format; ISAAC_GL_RGB_WIDEN=0 forwards them)", name, w, h, x, y);
    }
}

/* ---- the entry points ------------------------------------------------------ */
/* ISAAC_GL_CHECK=1: glGetError after every forwarded call, naming it. */
static int g_gl_check_mode = -1;
static inline int gl_check_mode(void) {
    if (__builtin_expect(g_gl_check_mode < 0, 0)) {
        const char *e = getenv("ISAAC_GL_CHECK");
        g_gl_check_mode = (e && *e && *e != '0') ? 1 : 0;
    }
    return g_gl_check_mode;
}
static inline void gl_check(const char *fn) {
    if (__builtin_expect(!gl_check_mode(), 1)) return;
    isaac_gl_flush_batch();
    GLenum err;
    while ((err = glGetError()) != GL_NO_ERROR) {
        ++g_gl_errors;
        if (g_gl_errors <= 50) isaac_log("[isaac][gl] %s -> GL error 0x%x", fn, err);
    }
}
#define GLFN(name) void imp_opengl32__##name(CpuState *restrict cpu)
#define ENTER      const char *gl_fn_name = __func__; do { ++g_gl_calls; } while (0)
#undef RET0
#define RET0       do { gl_check(gl_fn_name); cpu->EAX = 0; return; } while (0)
#define RETV(v)    do { cpu->EAX = (uint32_t)(v); gl_check(gl_fn_name); return; } while (0)

/* Shader types by name, for the precision default below. */
#define GL_SHADER_NAMES 4096
static uint8_t g_shader_is_frag[GL_SHADER_NAMES];

GLFN(glClear) {
    ENTER;
    if (isaac_gl_batch_clear(A(0))) RET0;
    glClear(A(0));
    RET0;
}
GLFN(glActiveTexture) {
    ENTER;
    isaac_glc_tex_active(A(0));
    if (gls_unit_ok && gls_unit == A(0)) { ++gls_skip_unit; RET0; }
    gls_unit = A(0); gls_unit_ok = 1;
    if (isaac_gl_batch_active_tex(A(0))) RET0;
    glActiveTexture(A(0));
    RET0;
}
GLFN(glAttachShader)         { ENTER; glAttachShader(A(0), A(1)); RET0; }
GLFN(glBindFramebuffer) {
    ENTER;
    uint32_t target = A(0), name = A(1);
    isaac_glc_fbo_bind(target, name);
    if (target == GL_FRAMEBUFFER) {
        if (gls_fbo_draw_ok && gls_fbo_read_ok && gls_fbo_draw == name && gls_fbo_read == name) { ++gls_skip_fbo; RET0; }
    } else if (target == GL_DRAW_FRAMEBUFFER) {
        if (gls_fbo_draw_ok && gls_fbo_draw == name) { ++gls_skip_fbo; RET0; }
    } else if (target == GL_READ_FRAMEBUFFER) {
        if (gls_fbo_read_ok && gls_fbo_read == name) { ++gls_skip_fbo; RET0; }
    }
    /* Release 39 (Mali/TBDR): before unbinding/switching away from an offscreen
     * FBO with a renderbuffer depth attachment, flush its queued draws and
     * invalidate the depth attachment so tiled GPUs skip ~2 MiB LPDDR4 writeback. */
    if (gl_invalidate_depth_mode() &&
        (target == GL_FRAMEBUFFER || target == GL_DRAW_FRAMEBUFFER) &&
        gls_fbo_draw_ok && gls_fbo_draw != 0u && gls_fbo_draw != name) {
        GLenum datt = gls_fbo_depth_rb_attach(gls_fbo_draw);
        if (datt != 0u) {
            isaac_gl_flush_batch();
            glInvalidateFramebuffer(GL_DRAW_FRAMEBUFFER, 1, &datt);
            ++g_fbo_depth_invalidated;
        }
    }
    if (target == GL_FRAMEBUFFER) {
        gls_fbo_draw = gls_fbo_read = name; gls_fbo_draw_ok = gls_fbo_read_ok = 1;
    } else if (target == GL_DRAW_FRAMEBUFFER) {
        gls_fbo_draw = name; gls_fbo_draw_ok = 1;
    } else if (target == GL_READ_FRAMEBUFFER) {
        gls_fbo_read = name; gls_fbo_read_ok = 1;
    }
    if (isaac_gl_batch_bind_fbo(target, name)) RET0;
    glBindFramebuffer(target, name);
    RET0;
}
GLFN(glBindRenderbuffer) {
    ENTER;
    uint32_t target = A(0), name = A(1);
    isaac_glc_rb_bind(name);
    if (target == GL_RENDERBUFFER) {
        if (gls_rb_ok && gls_rb == name) { ++gls_skip_rb; RET0; }
        gls_rb = name; gls_rb_ok = 1;
    }
    if (isaac_gl_batch_bind_rb(target, name)) RET0;
    glBindRenderbuffer(target, name);
    RET0;
}
GLFN(glBindTexture) {
    ENTER;
    isaac_glc_tex_bind(A(0), A(1));
    {
        uint32_t u = gls_unit_ok ? gls_unit - 0x84C0u : 0u;          /* GL_TEXTURE0 */
        uint32_t *slot = u < GLS_UNITS ? (A(0) == 0x0DE1u ? &gls_tex2d[u] : A(0) == 0x8513u ? &gls_texcube[u] : NULL) : NULL;
        if (slot && *slot == A(1) + 1u) { ++gls_skip_tex; RET0; }    /* stored as name + 1: 0 means unknown */
        if (slot) {
            *slot = A(1) + 1u;
            if (A(0) == 0x0DE1u) lazy_sync_unit_bit(u);
        }
    }
    if (isaac_gl_batch_bind_tex(A(0), A(1))) RET0;
    glBindTexture(A(0), A(1));
    RET0;
}
GLFN(glBlendEquation) {
    ENTER;
    if (gls_blend_eq_ok && gls_blend_eq == A(0)) { ++gls_skip_blend; RET0; }
    gls_blend_eq = A(0); gls_blend_eq_ok = 1;
    if (isaac_gl_batch_blend_eq(A(0))) RET0;
    glBlendEquation(A(0));
    RET0;
}
GLFN(glBlendFuncSeparate) {
    ENTER;
    if (gls_blend_ok && gls_blend[0] == A(0) && gls_blend[1] == A(1) && gls_blend[2] == A(2) && gls_blend[3] == A(3)) { ++gls_skip_blend; RET0; }
    gls_blend[0] = A(0); gls_blend[1] = A(1); gls_blend[2] = A(2); gls_blend[3] = A(3); gls_blend_ok = 1;
    if (isaac_gl_batch_blend_func(A(0), A(1), A(2), A(3))) RET0;
    glBlendFuncSeparate(A(0), A(1), A(2), A(3));
    RET0;
}
GLFN(glCheckFramebufferStatus) {
    ENTER;
    uint32_t st;                     /* round 37: remembered until an attachment changes */
    if (isaac_glc_fbo_status(A(0), &st)) RETV(st);
    isaac_gl_flush_batch();
    st = glCheckFramebufferStatus(A(0));
    isaac_glc_fbo_set_status(A(0), st);
    RETV(st);
}
GLFN(glClampColorARB)        { ENTER; RET0; }
GLFN(glClearColor) {
    ENTER;
    uint32_t r = A(0), g = A(1), b = A(2), a = A(3);
    if (gls_cc_ok && gls_cc[0] == r && gls_cc[1] == g && gls_cc[2] == b && gls_cc[3] == a) { ++gls_skip_cc; RET0; }
    gls_cc[0] = r; gls_cc[1] = g; gls_cc[2] = b; gls_cc[3] = a; gls_cc_ok = 1;
    if (isaac_gl_batch_clear_color(r, g, b, a)) RET0;
    glClearColor(AF(0), AF(1), AF(2), AF(3));
    RET0;
}
GLFN(glClearDepth) {
    ENTER;
    uint32_t lo = A(0), hi = A(1);
    uint64_t bits = ((uint64_t)hi << 32) | lo;
    double d;
    memcpy(&d, &bits, 8);
    float f = (float)d;
    uint32_t fb;
    memcpy(&fb, &f, 4);
    if (gls_cd_ok && gls_cd == fb) { ++gls_skip_cc; RET0; }
    gls_cd = fb; gls_cd_ok = 1;
    if (isaac_gl_batch_clear_depth(fb)) RET0;
    glClearDepthf(f);
    RET0;
}
GLFN(glCompileShader)        { ENTER; glCompileShader(A(0)); RET0; }
GLFN(glCreateProgram)        { ENTER; RETV(glCreateProgram()); }
GLFN(glCreateShader) {
    ENTER;
    GLuint sh = glCreateShader(A(0));
    if (sh < GL_SHADER_NAMES) g_shader_is_frag[sh] = (A(0) == 0x8B30u);
    RETV(sh);
}
GLFN(glCullFace) {
    ENTER;
    uint32_t m = A(0);
    if (gls_cull_ok && gls_cull == m) { ++gls_skip_misc; RET0; }
    gls_cull = m; gls_cull_ok = 1;
    if (isaac_gl_batch_cull_face(m)) RET0;
    glCullFace(m);
    RET0;
}
GLFN(glDeleteFramebuffers) {
    ENTER;
    isaac_gl_flush_batch();
    const GLuint *names = (const GLuint *)AP(1);
    for (uint32_t i = 0; names && i < A(0); ++i) {
        isaac_glc_fbo_delete(names[i]);
        gls_fbo_att_drop_fb(names[i]);
        if (gls_fbo_draw_ok && gls_fbo_draw == names[i]) gls_fbo_draw = 0;
        if (gls_fbo_read_ok && gls_fbo_read == names[i]) gls_fbo_read = 0;
    }
    glDeleteFramebuffers((GLsizei)A(0), names);
    RET0;
}
GLFN(glDeleteProgram)        { ENTER; isaac_gl_flush_batch(); isaac_glc_loc_flush(A(0)); glu_forget(A(0)); if (gls_prog_ok && gls_prog == A(0)) gls_prog_ok = 0; glDeleteProgram(A(0)); RET0; }
GLFN(glDeleteRenderbuffers) {
    ENTER;
    isaac_gl_flush_batch();
    const GLuint *names = (const GLuint *)AP(1);
    for (uint32_t i = 0; names && i < A(0); ++i) {
        isaac_glc_rb_delete(names[i]);
        gls_fbo_att_drop_obj(0, names[i]);
        if (gls_rb_ok && gls_rb == names[i]) gls_rb = 0;
    }
    glDeleteRenderbuffers((GLsizei)A(0), names);
    RET0;
}
GLFN(glDeleteShader)         { ENTER; glDeleteShader(A(0)); RET0; }
GLFN(glDeleteTextures) {
    ENTER;
    isaac_gl_flush_batch();
    const GLuint *names = (const GLuint *)AP(1);
    for (uint32_t i = 0; names && i < A(0); ++i) {
        isaac_lazy_tex_drop(names[i]);
        isaac_glc_tex_delete(names[i]);
        gls_fbo_att_drop_obj(1, names[i]);
        if (names[i] < GLS_TEXPARAM_MAX) g_tex_param_mask[names[i]] = 0;
        for (unsigned u = 0; u < GLS_UNITS; ++u) {
            if (gls_tex2d[u] == names[i] + 1u) gls_tex2d[u] = 0;
            if (!gls_tex2d[u]) gls_lazy_bound_mask &= ~(1u << u);
            if (gls_texcube[u] == names[i] + 1u) gls_texcube[u] = 0;
        }
    }
    glDeleteTextures((GLsizei)A(0), names);
    RET0;
}
GLFN(glDepthFunc) {
    ENTER;
    uint32_t f = A(0);
    if (gls_dfunc_ok && gls_dfunc == f) { ++gls_skip_misc; RET0; }
    gls_dfunc = f; gls_dfunc_ok = 1;
    if (isaac_gl_batch_depth_func(f)) RET0;
    glDepthFunc(f);
    RET0;
}
/* round 124: GL_TEXTURE_2D (0x0DE1) is a fixed-function cap -- with shaders bound it changes nothing on
 * desktop GL, and WebGL2 has no such cap (GL_INVALID_ENUM; the video path enables it every frame) */
GLFN(glDisable) {
    ENTER;
    uint32_t cap = A(0);
    if (cap == 0x0DE1u) RET0;
    int ci = gls_cap_slot(cap);
    if (ci >= 0) {
        if (gls_cap_known[ci] && !gls_cap_on[ci]) { ++gls_skip_cap; RET0; }
        gls_cap_known[ci] = 1; gls_cap_on[ci] = 0;
        if (isaac_gl_batch_cap(cap, 0)) RET0;
    } else {
        isaac_gl_flush_batch();
    }
    glDisable(cap);
    RET0;
}
GLFN(glDisableVertexAttribArray) {
    ENTER;
    isaac_gl_disable_vertex_attrib_array(A(0));
    if (isaac_gl_attr_deferred(A(0))) RET0;      /* round 107: the draw sends the difference */
    isaac_gl_flush_batch();
    isaac_gl_unbind_vao();
    if (A(0) < GLS_ATTRIBS) {
        if (gls_attrib_known[A(0)] && !gls_attrib_on[A(0)]) { ++gls_skip_attrib; RET0; }
        gls_attrib_known[A(0)] = 1; gls_attrib_on[A(0)] = 0;
    }
    glDisableVertexAttribArray(A(0));
    RET0;
}
GLFN(glDrawArraysInstancedEXT) {
    ENTER;
    lazy_before_draw();
    isaac_gl_draw_arrays_instanced(A(0), (GLint)A(1), (GLsizei)A(2), (GLsizei)A(3));
    RET0;
}
GLFN(glDrawElements) {
    ENTER;
    lazy_before_draw();
    isaac_gl_draw_elements(A(0), (GLsizei)A(1), A(2), A(3));
    RET0;
}
GLFN(glEnable) {
    ENTER;
    uint32_t cap = A(0);
    if (cap == 0x0DE1u) RET0;
    int ci = gls_cap_slot(cap);
    if (ci >= 0) {
        if (gls_cap_known[ci] && gls_cap_on[ci]) { ++gls_skip_cap; RET0; }
        gls_cap_known[ci] = 1; gls_cap_on[ci] = 1;
        if (isaac_gl_batch_cap(cap, 1)) RET0;
    } else {
        isaac_gl_flush_batch();
    }
    glEnable(cap);
    RET0;
}
GLFN(glEnableVertexAttribArray) {
    ENTER;
    isaac_gl_enable_vertex_attrib_array(A(0));
    if (isaac_gl_attr_deferred(A(0))) RET0;      /* round 107: the draw sends the difference */
    isaac_gl_flush_batch();
    isaac_gl_unbind_vao();
    if (A(0) < GLS_ATTRIBS) {
        if (gls_attrib_known[A(0)] && gls_attrib_on[A(0)]) { ++gls_skip_attrib; RET0; }
        gls_attrib_known[A(0)] = 1; gls_attrib_on[A(0)] = 1;
    }
    glEnableVertexAttribArray(A(0));
    RET0;
}
GLFN(glFramebufferRenderbuffer) {
    ENTER;
    isaac_glc_fbo_attach(A(0), A(1), 0, A(3), 0);
    if (gls_fbo_att_same_or_set(A(0), A(1), 0, A(2), A(3), 0)) { ++gls_skip_fbo_att; RET0; }
    if (isaac_gl_batch_fbo_rb(A(0), A(1), A(2), A(3))) RET0;
    glFramebufferRenderbuffer(A(0), A(1), A(2), A(3));
    RET0;
}
GLFN(glFramebufferTexture2D) {
    ENTER;
    if (isaac_lazy_tex_pending(A(3))) {
        isaac_gl_flush_batch();
        lazy_materialize_unbound(A(3));
        lazy_set_tex_bits(A(3), 0);
        ++g_lazy_at_attach;
    }
    isaac_glc_fbo_attach(A(0), A(1), 1, A(3), (A(2) << 8) ^ A(4));
    if (gls_fbo_att_same_or_set(A(0), A(1), 1, A(2), A(3), (int32_t)A(4))) { ++gls_skip_fbo_att; RET0; }
    if (isaac_gl_batch_fbo_tex2d(A(0), A(1), A(2), A(3), (int32_t)A(4))) RET0;
    glFramebufferTexture2D(A(0), A(1), A(2), A(3), (GLint)A(4));
    RET0;
}
GLFN(glGenFramebuffers)      { ENTER; glGenFramebuffers((GLsizei)A(0), (GLuint *)AP(1)); RET0; }
GLFN(glGenRenderbuffers)     { ENTER; glGenRenderbuffers((GLsizei)A(0), (GLuint *)AP(1)); RET0; }
GLFN(glGenTextures)          { ENTER; glGenTextures((GLsizei)A(0), (GLuint *)AP(1)); RET0; }
GLFN(glGetAttribLocation) {
    ENTER;
    const char *name = (const char *)AP(1);
    int32_t loc;                     /* round 37: one lookup per (program, name) per link */
    if (isaac_glc_loc_get(A(0), 0, name, &loc)) RETV((uint32_t)loc);
    loc = glGetAttribLocation(A(0), name);
    isaac_glc_loc_put(A(0), 0, name, loc);
    RETV((uint32_t)loc);
}
GLFN(glGetCombinerInputParameterivNV) { ENTER; RET0; }
GLFN(glGetProgramInfoLog)    { ENTER; glGetProgramInfoLog(A(0), (GLsizei)A(1), (GLsizei *)AP(2), (GLchar *)AP(3)); RET0; }
GLFN(glGetProgramiv)         { ENTER; glGetProgramiv(A(0), A(1), (GLint *)AP(2)); RET0; }
GLFN(glGetRenderbufferParameteriv) {
    ENTER;
    uint32_t v;                      /* round 37: answered from the storage call */
    GLint *out = (GLint *)AP(2);
    if (out && A(0) == GL_RENDERBUFFER && isaac_glc_rb_param(A(1), &v)) { *out = (GLint)v; RET0; }
    isaac_gl_flush_batch();
    glGetRenderbufferParameteriv(A(0), A(1), out);
    RET0;
}
GLFN(glGetShaderInfoLog)     { ENTER; glGetShaderInfoLog(A(0), (GLsizei)A(1), (GLsizei *)AP(2), (GLchar *)AP(3)); RET0; }
GLFN(glGetShaderiv)          { ENTER; glGetShaderiv(A(0), A(1), (GLint *)AP(2)); RET0; }
GLFN(glGetUniformLocation) {
    ENTER;
    const char *name = (const char *)AP(1);
    int32_t loc;
    if (isaac_glc_loc_get(A(0), 1, name, &loc)) RETV((uint32_t)loc);
    loc = glGetUniformLocation(A(0), name);
    isaac_glc_loc_put(A(0), 1, name, loc);
    RETV((uint32_t)loc);
}
GLFN(glLinkProgram) {
    ENTER;
    isaac_gl_flush_batch();
    GLuint prog = A(0);
    isaac_glc_loc_flush(prog);
    glu_forget(prog);                /* a link resets the program's uniforms */
    glLinkProgram(prog);
    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char buf[512];
        GLsizei n = 0;
        glGetProgramInfoLog(prog, (GLsizei)sizeof buf - 1, &n, buf);
        buf[n < 0 ? 0 : n] = 0;
        isaac_log("[isaac][gl] program %u failed to link: %s", prog, buf);
    }
    RET0;
}
GLFN(glMultiDrawArraysIndirectEXT) { ENTER; RET0; }
GLFN(glProgramUniform1ivEXT) { ENTER; RET0; }
/* Round 48: the first three of the game's own glReadPixels log the wasm stack
 * (the names come from the module's name section): the engine reads pixels
 * back in play, one call every dozen frames, each a GPU pipeline drain. */
EM_JS(void, isaac_readpixels_stack_js, (int x, int y, int w, int h), {
    var st = (new Error().stack || "").split("\n").slice(2, 12).map(function (l) { var t = l.trim(); if (t.indexOf("at ") === 0) t = t.slice(3); return t.split(" ")[0]; }).join(" < ");
    err("[isaac][gl] glReadPixels " + w + "x" + h + " at " + x + "," + y + " from: " + st);
});
static uint32_t g_rp_logged;
/* Round 94: the game's one readback, made asynchronous. On a footstep frame
 * (Entity_Player::IsFootstepFrame 0x007b9940, every 6 ticks, from 0x007b8cb0)
 * the player samples one RGBA pixel under itself through the renderer's
 * GetPixel (vtable slot 0x2c: 0x00a69700 -> 0x00a69760). The colour feeds
 * only the footprint colour and the player sprite's tint (SetFootprintColor
 * 0x007b98c0, each sample blended halfway in); no branch, RNG draw, spawn or
 * collision reads it (decomp-scout census of 0x1828/0x1854/0x170c).
 *
 * A synchronous glReadPixels drains the GPU pipeline. That was 1.1% of a busy
 * frame at CPU x4 on a desktop GPU, and on a phone's tiled GPU it is a whole
 * flush. A 1x1 RGBA read now starts an asynchronous read into a pixel-pack
 * buffer behind a fence, and answers with the newest read that has
 * completed: the colour of the previous footstep, 6 ticks old. Only the
 * first read, with nothing completed yet, still waits.
 * ISAAC_READPIXELS_SYNC=1 keeps every read synchronous;
 * ISAAC_READPIXELS_CHECK=1 also reads each pixel synchronously and logs the
 * pair, so the lag can be seen. */
/* WebGL2's getBufferSubData; Emscripten implements it, GLES3's gl3.h does not declare it */
void glGetBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, void *data);
#define RP_RING 4
#define RP_FENCE_STALE_PRESENTS 30u
static GLuint g_rp_pbo[RP_RING];
static GLsync g_rp_fence[RP_RING];
static uint32_t g_rp_fence_present[RP_RING];
static unsigned g_rp_next;                    /* the slot written next: the oldest */
static uint8_t g_rp_px[4];
static int g_rp_have;
static uint32_t g_rp_async, g_rp_waited, g_rp_inflight, g_rp_last_present;
static int rp_mode(void) {                    /* 0 sync, 1 async, 2 async + a checking sync read */
    static int v = -1;
    if (v < 0) {
        const char *s = getenv("ISAAC_READPIXELS_SYNC"), *c = getenv("ISAAC_READPIXELS_CHECK");
        v = (s && *s && *s != '0') ? 0 : (c && *c && *c != '0') ? 2 : 1;
    }
    return v;
}
/* the reads that have completed, oldest first, so the newest is kept */
static void rp_harvest(void) {
    if (!g_rp_inflight) return;
    /* Release 33: defer fence polling for 2 presents after rp_issue() so we do
     * not burn IPC round-trips polling an in-flight GPU frame (unless CHECK=1). */
    if (rp_mode() == 1 && (g_present_count - g_rp_last_present) < 2u) return;
    for (unsigned k = 0; k < RP_RING; ++k) {
        unsigned s = (g_rp_next + k) % RP_RING;
        if (!g_rp_fence[s]) continue;
        GLenum st = glClientWaitSync(g_rp_fence[s], 0, 0);
        if (st == GL_ALREADY_SIGNALED || st == GL_CONDITION_SATISFIED) {
            glBindBuffer(GL_PIXEL_PACK_BUFFER, g_rp_pbo[s]);
            glGetBufferSubData(GL_PIXEL_PACK_BUFFER, 0, 4, g_rp_px);
            glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
            g_rp_have = 1;
        } else if (st != GL_WAIT_FAILED && (g_present_count - g_rp_fence_present[s]) < RP_FENCE_STALE_PRESENTS) {
            continue;                             /* still on the GPU */
        }
        glDeleteSync(g_rp_fence[s]);
        g_rp_fence[s] = 0;
        g_rp_fence_present[s] = 0u;
        if (g_rp_inflight) --g_rp_inflight;
    }
}
static void rp_issue(GLint x, GLint y) {
    /* Release 31 + 33: Entity_Player::Update samples the 1x1 pixel under the
     * player every walking tick, while only cosmetic footprint/sprite tint uses
     * it (~every 6 ticks, blended halfway). Throttle PBO+fenceSync to <= 4 Hz
     * (15 presents) while no fence is in flight (unless CHECK=1) to cut
     * synchronous GPU-process getBufferSubData/fenceSync IPC stalls by 2.5x. */
    if (rp_mode() == 1 && (g_rp_inflight > 0u || (g_present_count - g_rp_last_present) < 15u)) {
        ++g_rp_throttled;
        return;
    }
    isaac_gl_flush_batch();
    g_rp_last_present = g_present_count;
    unsigned s = g_rp_next;
    g_rp_next = (g_rp_next + 1u) % RP_RING;
    if (g_rp_fence[s]) { glDeleteSync(g_rp_fence[s]); g_rp_fence[s] = 0; g_rp_fence_present[s] = 0u; if (g_rp_inflight) --g_rp_inflight; }   /* four footsteps late: dropped */
    if (!g_rp_pbo[s]) {
        glGenBuffers(1, &g_rp_pbo[s]);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, g_rp_pbo[s]);
        glBufferData(GL_PIXEL_PACK_BUFFER, 4, NULL, GL_STREAM_READ);
    } else {
        glBindBuffer(GL_PIXEL_PACK_BUFFER, g_rp_pbo[s]);
    }
    glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, (void *)0);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    g_rp_fence[s] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    if (g_rp_fence[s]) { g_rp_fence_present[s] = g_present_count; ++g_rp_inflight; }
}
static int rp_skip_mode(void) {
    static int v = -1;
    if (v < 0) {
        const char *sync = getenv("ISAAC_READPIXELS_SYNC");
        const char *chk = getenv("ISAAC_READPIXELS_CHECK");
        if ((sync && *sync && *sync != '0') || (chk && *chk && *chk != '0')) {
            v = 0;
        } else {
            const char *sk = getenv("ISAAC_READPIXELS_SKIP");
            if (sk && *sk) v = (*sk != '0') ? 1 : 0;
            else v = (gl_low_ram() >= 1) ? 1 : 0;
        }
    }
    return v;
}
GLFN(glReadPixels) {
    ENTER;
    isaac_glc_count_readpixels(A(0), A(1), A(2), A(3), A(4), A(4) == 0x1908u ? 4u : A(4) == 0x1907u ? 3u : 1u);   /* GL_RGBA / GL_RGB */
    if (g_rp_logged < 3u) { ++g_rp_logged; isaac_readpixels_stack_js((int)A(0), (int)A(1), (int)A(2), (int)A(3)); }
    uint8_t *dst = (uint8_t *)AP(6);
    if (rp_skip_mode() && A(2) == 1u && A(3) == 1u && A(4) == GL_RGBA && A(5) == GL_UNSIGNED_BYTE && dst) {
        memset(dst, 0, 4);
        ++g_rp_skipped;
        RET0;
    }
    if (rp_mode() && A(2) == 1u && A(3) == 1u && A(4) == GL_RGBA && A(5) == GL_UNSIGNED_BYTE && dst) {
        rp_harvest();
        if (g_rp_have) {
            memcpy(dst, g_rp_px, 4);
            rp_issue((GLint)A(0), (GLint)A(1));
            if (++g_rp_async == 1u)
                isaac_log("[isaac][gl] glReadPixels 1x1: answered from the previous read, the next one runs behind a fence "
                          "(%u synchronous read(s) before)", g_rp_waited);
            if (rp_mode() == 2 && g_rp_async <= 40u) {
                uint8_t now[4];
                glReadPixels((GLint)A(0), (GLint)A(1), 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, now);
                isaac_log("[isaac][gl] readback check %u at %d,%d: served %u,%u,%u,%u, now %u,%u,%u,%u",
                          g_rp_async, (int)A(0), (int)A(1), dst[0], dst[1], dst[2], dst[3], now[0], now[1], now[2], now[3]);
            }
            RET0;
        }
        isaac_gl_flush_batch();
        glReadPixels((GLint)A(0), (GLint)A(1), 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, dst);
        memcpy(g_rp_px, dst, 4);
        g_rp_have = 1;
        g_rp_last_present = g_present_count;
        ++g_rp_waited;
        RET0;
    }
    isaac_gl_flush_batch();
    glReadPixels((GLint)A(0), (GLint)A(1), (GLsizei)A(2), (GLsizei)A(3), A(4), A(5), AP(6));
    RET0;
}
GLFN(glRenderbufferStorage) {
    ENTER;
    isaac_gl_flush_batch();
    isaac_glc_rb_storage(A(1), A(2), A(3), 0);
    if (gls_rb_ok) gls_fbo_att_drop_obj(0, gls_rb);
    glRenderbufferStorage(A(0), A(1), (GLsizei)A(2), (GLsizei)A(3));
    RET0;
}
GLFN(glShaderSource) {
    ENTER;
    GLuint shader = A(0);
    GLsizei count = (GLsizei)A(1);
    uint32_t strings_va = A(2), lengths_va = A(3);
    if (count <= 0 || count > 64 || !isaac_is_guest_va(strings_va)) RET0;
    /* Concatenate the pieces into one host string so a GLSL ES header can be
     * prepended: desktop GLSL needs no default precision, GLSL ES rejects a
     * fragment shader without one ("No precision specified for (float)"),
     * and a desktop `#version 1xx` line would be rejected outright. */
    size_t total = 0;
    for (GLsizei i = 0; i < count; i++) {
        uint32_t sva = isaac_r32(strings_va + 4u * (uint32_t)i);
        if (!sva) continue;
        GLint len = lengths_va ? (GLint)isaac_r32(lengths_va + 4u * (uint32_t)i) : -1;
        total += len >= 0 ? (size_t)len : strlen((const char *)isaac_g(sva));
    }
    int frag = shader < GL_SHADER_NAMES && g_shader_is_frag[shader];
    static const char header[] = "precision highp float;\nprecision highp int;\n";
    char *src = (char *)malloc(total + sizeof header + 16);
    if (!src) RET0;
    size_t off = 0;
    if (frag) { memcpy(src, header, sizeof header - 1); off = sizeof header - 1; }
    for (GLsizei i = 0; i < count; i++) {
        uint32_t sva = isaac_r32(strings_va + 4u * (uint32_t)i);
        if (!sva) continue;
        GLint len = lengths_va ? (GLint)isaac_r32(lengths_va + 4u * (uint32_t)i) : -1;
        size_t n = len >= 0 ? (size_t)len : strlen((const char *)isaac_g(sva));
        memcpy(src + off, isaac_g(sva), n);
        off += n;
    }
    src[off] = 0;
    /* a source that already declares a precision keeps its own; drop the
     * header again in that case (it would only be redundant, but keep the
     * bytes exactly the game's) */
    const char *body = src;
    if (frag && strstr(src + sizeof header - 1, "precision ")) body = src + sizeof header - 1;
    /* strip a desktop #version line */
    char *ver = strstr((char *)body, "#version");
    if (ver) { char *nl = strchr(ver, '\n'); if (nl) memmove(ver, nl + 1, strlen(nl + 1) + 1); else *ver = 0; }
    if (frag && canonical_shader_kind(body)) canonical_shader_loops((char *)body);
    const GLchar *one = body;
    glShaderSource(shader, 1, &one, NULL);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char buf[512];
        GLsizei n = 0;
        glGetShaderInfoLog(shader, (GLsizei)sizeof buf - 1, &n, buf);
        buf[n < 0 ? 0 : n] = 0;
        isaac_log("[isaac][gl] shader %u (%s) failed to compile: %s", shader,
                  frag ? "fragment" : "vertex", buf);
        isaac_log("[isaac][gl]   source head: %.300s", body);
    }
    free(src);
    RET0;
}
GLFN(glTexImage2D) {
    ENTER;
    isaac_gl_flush_batch();
    isaac_glc_tex_image(A(0));
    isaac_glc_tex_shape(A(0), A(1), A(2), A(3), A(4));
    ++g_tex_uploads;
    if (A(8)) tex_note_image(A(3), A(4), A(6), A(7));
    if (A(0) == GL_TEXTURE_2D) {
        uint32_t name = tex2d_bound();
        if (name) gls_fbo_att_drop_obj(1, name);
        /* round 97: a kept texture uploaded again: level 0 replaces what was kept,
         * another level needs level 0 there first */
        if (name && isaac_lazy_tex_pending(name)) {
            if (A(1) == 0u) isaac_lazy_tex_drop(name);
            else isaac_lazy_tex_materialize(name, lazy_upload);
            lazy_set_tex_bits(name, 0);
        }
        if (name && isaac_lazy_tex_defer(name, A(0), A(1), A(2), A(3), A(4), A(5), A(6), A(7), (const uint8_t *)AP(8))) {
            lazy_set_tex_bits(name, 1);
            RET0;
        }
    }
    tex_upload(A(0), A(1), A(2), A(3), A(4), A(5), A(6), A(7), (const uint8_t *)AP(8));
    RET0;
}
GLFN(glTexParameteri) {
    ENTER;
    uint32_t target = A(0), pname = A(1), param = A(2);
    if (target == GL_TEXTURE_2D) {
        int slot = texparam_slot(pname);
        uint32_t tex = tex2d_bound();
        if (slot >= 0 && tex && tex < GLS_TEXPARAM_MAX) {
            uint8_t bit = (uint8_t)(1u << slot);
            if ((g_tex_param_mask[tex] & bit) && g_tex_param[tex][slot] == param) {
                ++gls_skip_texparam; RET0;
            }
            g_tex_param_mask[tex] |= bit;
            g_tex_param[tex][slot] = param;
        }
    }
    if (isaac_gl_batch_tex_parami(target, pname, (int32_t)param)) RET0;
    glTexParameteri(target, pname, (GLint)param);
    RET0;
}
GLFN(glTexSubImage2D) {
    ENTER;
    isaac_gl_flush_batch();
    if (A(0) == GL_TEXTURE_2D) {                       /* round 97: written into: it needs its pixels first */
        uint32_t name = tex2d_bound();
        if (name && isaac_lazy_tex_materialize(name, lazy_upload)) { lazy_set_tex_bits(name, 0); ++g_lazy_at_write; }
        /* round 124 (issue 18): RGB rows into an RGBA texture (every ending video's frames) go up as RGBA */
        if (name && A(1) == 0u && AP(8) && rgb_widen_mode() && isaac_gl_sub_rgb_into_rgba(isaac_glc_tex_ifmt(name), A(6), A(7))) {
            tex_sub_rgb_as_rgba(name, A(2), A(3), A(4), A(5), (const uint8_t *)AP(8));
            RET0;
        }
    }
    if (A(8)) g_tex_upload_bytes += (uint64_t)A(4) * A(5) * tex_bpp(A(6), A(7));
    glTexSubImage2D(A(0), (GLint)A(1), (GLint)A(2), (GLint)A(3), (GLsizei)A(4), (GLsizei)A(5),
                    A(6), A(7), AP(8));
    RET0;
}
GLFN(glUniform1fv)           { ENTER; if (A(1) == 1u && AP(2)) { if (glu_same((GLint)A(0), 1, AP(2), 1)) { ++gls_skip_uniform; RET0; } if (isaac_gl_batch_uni_fv((GLint)A(0), 1, AP(2))) RET0; } else isaac_gl_flush_batch(); glUniform1fv((GLint)A(0), (GLsizei)A(1), (const GLfloat *)AP(2)); RET0; }
GLFN(glUniform1i)            { ENTER; { uint32_t v = A(1); if (glu_same((GLint)A(0), 2, &v, 1)) { ++gls_skip_uniform; RET0; } } if (isaac_gl_batch_uni_1i((GLint)A(0), (GLint)A(1))) RET0; glUniform1i((GLint)A(0), (GLint)A(1)); RET0; }
GLFN(glUniform1iv)           { ENTER; if (A(1) == 1u && AP(2)) { if (glu_same((GLint)A(0), 8, AP(2), 1)) { ++gls_skip_uniform; RET0; } if (isaac_gl_batch_uni_iv((GLint)A(0), 1, AP(2))) RET0; } else isaac_gl_flush_batch(); glUniform1iv((GLint)A(0), (GLsizei)A(1), (const GLint *)AP(2)); RET0; }
GLFN(glUniform1uiv)          { ENTER; if (A(1) == 1u && AP(2)) { if (glu_same((GLint)A(0), 12, AP(2), 1)) { ++gls_skip_uniform; RET0; } if (isaac_gl_batch_uni_uiv((GLint)A(0), 1, AP(2))) RET0; } else isaac_gl_flush_batch(); glUniform1uiv((GLint)A(0), (GLsizei)A(1), (const GLuint *)AP(2)); RET0; }
GLFN(glUniform2fv)           { ENTER; if (A(1) == 1u && AP(2)) { if (glu_same((GLint)A(0), 3, AP(2), 2)) { ++gls_skip_uniform; RET0; } if (isaac_gl_batch_uni_fv((GLint)A(0), 2, AP(2))) RET0; } else isaac_gl_flush_batch(); glUniform2fv((GLint)A(0), (GLsizei)A(1), (const GLfloat *)AP(2)); RET0; }
GLFN(glUniform2iv)           { ENTER; if (A(1) == 1u && AP(2)) { if (glu_same((GLint)A(0), 9, AP(2), 2)) { ++gls_skip_uniform; RET0; } if (isaac_gl_batch_uni_iv((GLint)A(0), 2, AP(2))) RET0; } else isaac_gl_flush_batch(); glUniform2iv((GLint)A(0), (GLsizei)A(1), (const GLint *)AP(2)); RET0; }
GLFN(glUniform2uiv)          { ENTER; if (A(1) == 1u && AP(2)) { if (glu_same((GLint)A(0), 13, AP(2), 2)) { ++gls_skip_uniform; RET0; } if (isaac_gl_batch_uni_uiv((GLint)A(0), 2, AP(2))) RET0; } else isaac_gl_flush_batch(); glUniform2uiv((GLint)A(0), (GLsizei)A(1), (const GLuint *)AP(2)); RET0; }
GLFN(glUniform3fv)           { ENTER; if (A(1) == 1u && AP(2)) { if (glu_same((GLint)A(0), 4, AP(2), 3)) { ++gls_skip_uniform; RET0; } if (isaac_gl_batch_uni_fv((GLint)A(0), 3, AP(2))) RET0; } else isaac_gl_flush_batch(); glUniform3fv((GLint)A(0), (GLsizei)A(1), (const GLfloat *)AP(2)); RET0; }
GLFN(glUniform3iv)           { ENTER; if (A(1) == 1u && AP(2)) { if (glu_same((GLint)A(0), 10, AP(2), 3)) { ++gls_skip_uniform; RET0; } if (isaac_gl_batch_uni_iv((GLint)A(0), 3, AP(2))) RET0; } else isaac_gl_flush_batch(); glUniform3iv((GLint)A(0), (GLsizei)A(1), (const GLint *)AP(2)); RET0; }
GLFN(glUniform3uiv)          { ENTER; if (A(1) == 1u && AP(2)) { if (glu_same((GLint)A(0), 14, AP(2), 3)) { ++gls_skip_uniform; RET0; } if (isaac_gl_batch_uni_uiv((GLint)A(0), 3, AP(2))) RET0; } else isaac_gl_flush_batch(); glUniform3uiv((GLint)A(0), (GLsizei)A(1), (const GLuint *)AP(2)); RET0; }
GLFN(glUniform4fv)           { ENTER; if (A(1) == 1u && AP(2)) { if (glu_same((GLint)A(0), 5, AP(2), 4)) { ++gls_skip_uniform; RET0; } if (isaac_gl_batch_uni_fv((GLint)A(0), 4, AP(2))) RET0; } else isaac_gl_flush_batch(); glUniform4fv((GLint)A(0), (GLsizei)A(1), (const GLfloat *)AP(2)); RET0; }
GLFN(glUniform4iv)           { ENTER; if (A(1) == 1u && AP(2)) { if (glu_same((GLint)A(0), 11, AP(2), 4)) { ++gls_skip_uniform; RET0; } if (isaac_gl_batch_uni_iv((GLint)A(0), 4, AP(2))) RET0; } else isaac_gl_flush_batch(); glUniform4iv((GLint)A(0), (GLsizei)A(1), (const GLint *)AP(2)); RET0; }
GLFN(glUniform4uiv)          { ENTER; if (A(1) == 1u && AP(2)) { if (glu_same((GLint)A(0), 15, AP(2), 4)) { ++gls_skip_uniform; RET0; } if (isaac_gl_batch_uni_uiv((GLint)A(0), 4, AP(2))) RET0; } else isaac_gl_flush_batch(); glUniform4uiv((GLint)A(0), (GLsizei)A(1), (const GLuint *)AP(2)); RET0; }
#define UMAT(name, fn) GLFN(name) { ENTER; isaac_gl_flush_batch(); fn((GLint)A(0), (GLsizei)A(1), (GLboolean)A(2), (const GLfloat *)AP(3)); RET0; }
GLFN(glUniformMatrix2fv) {
    ENTER;
    if (A(1) == 1u && AP(3)) {
        if (glu_same((GLint)A(0), (uint8_t)(A(2) ? 17 : 16), AP(3), 4)) { ++gls_skip_uniform; RET0; }
        if (isaac_gl_batch_uni_mat_sq((GLint)A(0), 2, (uint8_t)(A(2) != 0u), AP(3))) RET0;
    } else isaac_gl_flush_batch();
    glUniformMatrix2fv((GLint)A(0), (GLsizei)A(1), (GLboolean)A(2), (const GLfloat *)AP(3));
    RET0;
}
UMAT(glUniformMatrix2x3fv, glUniformMatrix2x3fv)
UMAT(glUniformMatrix2x4fv, glUniformMatrix2x4fv)
GLFN(glUniformMatrix3fv) {
    ENTER;
    if (A(1) == 1u && AP(3)) {
        if (glu_same((GLint)A(0), (uint8_t)(A(2) ? 19 : 18), AP(3), 9)) { ++gls_skip_uniform; RET0; }
        if (isaac_gl_batch_uni_mat_sq((GLint)A(0), 3, (uint8_t)(A(2) != 0u), AP(3))) RET0;
    } else isaac_gl_flush_batch();
    glUniformMatrix3fv((GLint)A(0), (GLsizei)A(1), (GLboolean)A(2), (const GLfloat *)AP(3));
    RET0;
}
UMAT(glUniformMatrix3x2fv, glUniformMatrix3x2fv)
UMAT(glUniformMatrix3x4fv, glUniformMatrix3x4fv)
GLFN(glUniformMatrix4fv) {          /* round 48: the projection matrix is re-sent per draw */
    ENTER;
    if (A(1) == 1u && AP(3)) {
        if (glu_same((GLint)A(0), (uint8_t)(A(2) ? 7 : 6), AP(3), 16)) { ++gls_skip_uniform; RET0; }
        if (isaac_gl_batch_uni_mat4((GLint)A(0), (uint8_t)(A(2) != 0u), AP(3))) RET0;
    } else {
        isaac_gl_flush_batch();
    }
    glUniformMatrix4fv((GLint)A(0), (GLsizei)A(1), (GLboolean)A(2), (const GLfloat *)AP(3));
    RET0;
}
UMAT(glUniformMatrix4x2fv, glUniformMatrix4x2fv)
UMAT(glUniformMatrix4x3fv, glUniformMatrix4x3fv)
GLFN(glUseProgram) {
    ENTER;
    if (gls_prog_ok && gls_prog == A(0)) { ++gls_skip_prog; RET0; }
    gls_prog = A(0); gls_prog_ok = 1;
    if (isaac_gl_batch_use_prog(A(0))) RET0;
    glUseProgram(A(0));
    RET0;
}
GLFN(glVertexAttribPointer) {
    ENTER;
    isaac_gl_vertex_attrib_pointer(A(0), (GLint)A(1), A(2), (GLboolean)A(3), (GLsizei)A(4), A(5));
    RET0;
}
GLFN(glVertexStream2fATI)    { ENTER; RET0; }
GLFN(glViewport) {
    ENTER;
    if (gls_vp_ok && gls_vp[0] == A(0) && gls_vp[1] == A(1) && gls_vp[2] == A(2) && gls_vp[3] == A(3)) { ++gls_skip_vp; RET0; }
    gls_vp[0] = A(0); gls_vp[1] = A(1); gls_vp[2] = A(2); gls_vp[3] = A(3); gls_vp_ok = 1;
    if (isaac_gl_batch_viewport(A(0), A(1), A(2), A(3))) RET0;
    glViewport((GLint)A(0), (GLint)A(1), (GLsizei)A(2), (GLsizei)A(3));
    RET0;
}

/* ---- direct C entry points for host_gl_fast.c (Release 31) ----------------
 * Same shadow state and WebGL2 command-buffer batching as the GLFN wrappers,
 * called directly from native QuadBatch::Flush (0x00a67bd0) without pushing
 * synthetic guest stacks or bouncing through indirect shim tables. */
int isaac_glw_check_mode(void) { return gl_check_mode(); }

void isaac_glw_use_program(uint32_t prog) {
    ++g_gl_calls;
    if (gls_prog_ok && gls_prog == prog) { ++gls_skip_prog; return; }
    gls_prog = prog; gls_prog_ok = 1;
    if (isaac_gl_batch_use_prog(prog)) return;
    glUseProgram(prog);
}
void isaac_glw_active_texture(uint32_t unit) {
    ++g_gl_calls;
    isaac_glc_tex_active(unit);
    if (gls_unit_ok && gls_unit == unit) { ++gls_skip_unit; return; }
    gls_unit = unit; gls_unit_ok = 1;
    if (isaac_gl_batch_active_tex(unit)) return;
    glActiveTexture(unit);
}
void isaac_glw_bind_texture_2d(uint32_t name) {
    ++g_gl_calls;
    isaac_glc_tex_bind(GL_TEXTURE_2D, name);
    uint32_t u = gls_unit_ok ? gls_unit - 0x84C0u : 0u;
    if (u < GLS_UNITS) {
        if (gls_tex2d[u] == name + 1u) { ++gls_skip_tex; return; }
        gls_tex2d[u] = name + 1u;
        lazy_sync_unit_bit(u);
    }
    if (isaac_gl_batch_bind_tex(GL_TEXTURE_2D, name)) return;
    glBindTexture(GL_TEXTURE_2D, name);
}
void isaac_glw_blend_equation(uint32_t mode) {
    ++g_gl_calls;
    if (gls_blend_eq_ok && gls_blend_eq == mode) { ++gls_skip_blend; return; }
    gls_blend_eq = mode; gls_blend_eq_ok = 1;
    if (isaac_gl_batch_blend_eq(mode)) return;
    glBlendEquation(mode);
}
void isaac_glw_blend_func_separate(uint32_t sr, uint32_t dr, uint32_t sa, uint32_t da) {
    ++g_gl_calls;
    if (gls_blend_ok && gls_blend[0] == sr && gls_blend[1] == dr && gls_blend[2] == sa && gls_blend[3] == da) {
        ++gls_skip_blend; return;
    }
    gls_blend[0] = sr; gls_blend[1] = dr; gls_blend[2] = sa; gls_blend[3] = da; gls_blend_ok = 1;
    if (isaac_gl_batch_blend_func(sr, dr, sa, da)) return;
    glBlendFuncSeparate(sr, dr, sa, da);
}
void isaac_glw_uniform_1i(int32_t loc, int32_t val) {
    ++g_gl_calls;
    uint32_t v = (uint32_t)val;
    if (glu_same(loc, 2, &v, 1)) { ++gls_skip_uniform; return; }
    if (isaac_gl_batch_uni_1i(loc, val)) return;
    glUniform1i(loc, val);
}
void isaac_glw_uniform_fv(int32_t loc, uint8_t n, const void *vals) {
    static const uint8_t kind_of[5] = { 0, 1, 3, 4, 5 };
    ++g_gl_calls;
    if (glu_same(loc, kind_of[n], vals, n)) { ++gls_skip_uniform; return; }
    if (isaac_gl_batch_uni_fv(loc, n, vals)) return;
    const GLfloat *p = (const GLfloat *)vals;
    switch (n) {
    case 1: glUniform1fv(loc, 1, p); break;
    case 2: glUniform2fv(loc, 1, p); break;
    case 3: glUniform3fv(loc, 1, p); break;
    case 4: glUniform4fv(loc, 1, p); break;
    }
}
void isaac_glw_uniform_iv(int32_t loc, uint8_t n, const void *vals) {
    ++g_gl_calls;
    if (glu_same(loc, (uint8_t)(7u + n), vals, n)) { ++gls_skip_uniform; return; }
    if (isaac_gl_batch_uni_iv(loc, n, vals)) return;
    const GLint *p = (const GLint *)vals;
    switch (n) {
    case 1: glUniform1iv(loc, 1, p); break;
    case 2: glUniform2iv(loc, 1, p); break;
    case 3: glUniform3iv(loc, 1, p); break;
    case 4: glUniform4iv(loc, 1, p); break;
    }
}
void isaac_glw_uniform_uiv(int32_t loc, uint8_t n, const void *vals) {
    ++g_gl_calls;
    if (glu_same(loc, (uint8_t)(11u + n), vals, n)) { ++gls_skip_uniform; return; }
    if (isaac_gl_batch_uni_uiv(loc, n, vals)) return;
    const GLuint *p = (const GLuint *)vals;
    switch (n) {
    case 1: glUniform1uiv(loc, 1, p); break;
    case 2: glUniform2uiv(loc, 1, p); break;
    case 3: glUniform3uiv(loc, 1, p); break;
    case 4: glUniform4uiv(loc, 1, p); break;
    }
}
void isaac_glw_uniform_mat4(int32_t loc, const void *vals) {
    ++g_gl_calls;
    if (glu_same(loc, 6, vals, 16)) { ++gls_skip_uniform; return; }
    if (isaac_gl_batch_uni_mat4(loc, 0, vals)) return;
    glUniformMatrix4fv(loc, 1, GL_FALSE, (const GLfloat *)vals);
}
void isaac_glw_uniform_mat_other(uint32_t utype, int32_t loc, const void *vals) {
    ++g_gl_calls;
    const GLfloat *p = (const GLfloat *)vals;
    if (utype == 20u) {
        if (glu_same(loc, 16, vals, 4)) { ++gls_skip_uniform; return; }
        if (isaac_gl_batch_uni_mat_sq(loc, 2, 0, vals)) return;
        glUniformMatrix2fv(loc, 1, GL_FALSE, p);
        return;
    }
    if (utype == 24u) {
        if (glu_same(loc, 18, vals, 9)) { ++gls_skip_uniform; return; }
        if (isaac_gl_batch_uni_mat_sq(loc, 3, 0, vals)) return;
        glUniformMatrix3fv(loc, 1, GL_FALSE, p);
        return;
    }
    isaac_gl_flush_batch();
    switch (utype) {
    case 21u: glUniformMatrix2x3fv(loc, 1, GL_FALSE, p); break;
    case 22u: glUniformMatrix2x4fv(loc, 1, GL_FALSE, p); break;
    case 23u: glUniformMatrix3x2fv(loc, 1, GL_FALSE, p); break;
    case 25u: glUniformMatrix3x4fv(loc, 1, GL_FALSE, p); break;
    case 26u: glUniformMatrix4x2fv(loc, 1, GL_FALSE, p); break;
    case 27u: glUniformMatrix4x3fv(loc, 1, GL_FALSE, p); break;
    default: break;
    }
}
void isaac_glw_draw_canonical_quads(uint32_t mode, uint32_t quads, uint32_t type, uint32_t fallback_ibo_va) {
    ++g_gl_calls;
    lazy_before_draw();
    if (!isaac_gl_draw_canonical_quads((GLenum)mode, quads, (GLenum)type))
        isaac_gl_draw_elements((GLenum)mode, (GLsizei)(quads * 6u), (GLenum)type, fallback_ibo_va);
}

#endif /* ISAAC_WEB */
