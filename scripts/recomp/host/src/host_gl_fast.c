/* host_gl_fast.c -- Release 31 native C fastpaths for the OpenGL renderer hot loop.
 *
 * Replaces the highest-CPU renderer functions from R30b V8 profiles:
 *   1. sub_00a671b0 (QuadBatch::PackQuads / vertex-format packer, 1.86%-2.01%
 *      active CPU + temporary std::vector malloc/free churn):
 *      isaac_fast_quad_pack_all() fuses cull (0x00a10ab0), alpha threshold,
 *      UV scale, pixel snap, premultiplied tint, vertex-buffer bump allocation
 *      (0x00a68280), and vertex attribute packing into one zero-allocation pass
 *      directly into the guest vertex buffer page. Includes full snapshot /
 *      restore / byte-compare helpers for ISAAC_FASTPATH_VERIFY=1 (mode 2).
 *   2. sub_00a67bd0 (QuadBatch::Flush, 0.92% active CPU + ~20 shim crossings
 *      per draw): isaac_fast_quad_flush() pre-validates vtables, RB-tree dirty
 *      map, index buffer capacity, and host_gl_cache locations, then emits the
 *      state/uniforms/attribs and canonical quad draw directly through
 *      host_gl_webgl.c / host_gl_clientarrays.c (zero guest stack shims and
 *      zero index scanning).
 *   3. sub_00a24ca0 / sub_00a24dd0 (OpenGLShader::Bind/UnbindVertexAttribs):
 *      caches resolved (prog, attrs_va, attr_count) attrib locations against
 *      host_gl_cache's generation counter and calls host_gl_clientarrays.c
 *      directly when all attributes are deferred.
 *
 * Compiles in both Node (selftest / headless) and Web (-DISAAC_WEB=1) builds. */
#include "isaac_host.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* From host_gl_cache.c and host_fastpath.c */
uint32_t isaac_glc_loc_gen(void);
int      isaac_fastpath_mode(void);
void     isaac_fastpath_mismatch(const char *what, uint32_t a, uint32_t b);
void     isaac_fastpath_count(uint32_t va, int kind);

#ifdef ISAAC_WEB
static inline void glf_w8(uint32_t va, uint8_t v) { *(uint8_t *)isaac_g(va) = v; }
#endif

#ifdef ISAAC_WEB
#include <GLES3/gl3.h>
/* From host_gl_clientarrays.c */
void isaac_gl_enable_vertex_attrib_array(GLuint index);
int  isaac_gl_attr_deferred(GLuint index);
void isaac_gl_disable_vertex_attrib_array(GLuint index);
void isaac_gl_vertex_attrib_pointer(GLuint index, GLint size, GLenum type,
                                    GLboolean normalized, GLsizei stride,
                                    uint32_t pointer_va);
/* From host_gl_webgl.c */
int  isaac_glw_check_mode(void);
void isaac_glw_use_program(uint32_t prog);
void isaac_glw_active_texture(uint32_t unit);
void isaac_glw_bind_texture_2d(uint32_t name);
void isaac_glw_blend_equation(uint32_t mode);
void isaac_glw_blend_func_separate(uint32_t sr, uint32_t dr, uint32_t sa, uint32_t da);
void isaac_glw_uniform_1i(int32_t loc, int32_t val);
void isaac_glw_uniform_fv(int32_t loc, uint8_t n, const void *vals);
void isaac_glw_uniform_iv(int32_t loc, uint8_t n, const void *vals);
void isaac_glw_uniform_uiv(int32_t loc, uint8_t n, const void *vals);
void isaac_glw_uniform_mat4(int32_t loc, const void *vals);
void isaac_glw_uniform_mat_other(uint32_t utype, int32_t loc, const void *vals);
void isaac_glw_draw_canonical_quads(uint32_t mode, uint32_t quads, uint32_t type, uint32_t fallback_ibo_va);
#endif

static inline int glf_range_ok(uint32_t va, uint32_t len) {
    if (!len) return 1;
    if (!va) return 0;
    uint64_t end = (uint64_t)va + (uint64_t)len - 1u;
    return end <= UINT32_MAX && isaac_is_guest_va(va) && isaac_is_guest_va((uint32_t)end);
}
static inline int glf_overlap(uint32_t a, uint32_t an, uint32_t b, uint32_t bn) {
    return an && bn && a < b + bn && b < a + an;
}
static inline float glf_f32_bits(uint32_t bits) {
    float f;
    memcpy(&f, &bits, 4);
    return f;
}
static inline uint32_t glf_bits_f32(float f) {
    uint32_t bits;
    memcpy(&bits, &f, 4);
    return bits;
}
static inline float glf_f32_at(uint32_t va) {
    return glf_f32_bits(isaac_r32(va));
}
/* Matches x86 cvtdq2pd + (u >> 31 ? +2^32 : +0) + cvtpd2ps. */
static inline float glf_u32_to_f32(uint32_t bits) {
    double d = (double)(int32_t)bits;
    if (bits & 0x80000000u) d += 4294967296.0;
    return (float)d;
}
/* Exact x86 minss/maxss semantics: return dst if (dst < src) / (dst > src), else src. */
static inline float glf_minss(float dst, float src) { return (dst < src) ? dst : src; }
static inline float glf_maxss(float dst, float src) { return (dst > src) ? dst : src; }

/* Exact scalar-SSE NaN propagation (MXCSR=0x1f80) matching host_fastpath.c. */
static inline uint32_t glf_nan32(uint32_t dst, uint32_t src) {
    if ((dst & 0x7fffffffu) > 0x7f800000u) return dst | 0x00400000u;
    if ((src & 0x7fffffffu) > 0x7f800000u) return src | 0x00400000u;
    return 0xffc00000u;
}
static inline uint32_t glf_add32(uint32_t dst, uint32_t src) {
    float r = glf_f32_bits(dst) + glf_f32_bits(src);
    uint32_t bits = glf_bits_f32(r);
    if (__builtin_expect((bits & 0x7fffffffu) > 0x7f800000u, 0)) return glf_nan32(dst, src);
    return bits;
}
static inline uint32_t glf_sub32(uint32_t dst, uint32_t src) {
    float r = glf_f32_bits(dst) - glf_f32_bits(src);
    uint32_t bits = glf_bits_f32(r);
    if (__builtin_expect((bits & 0x7fffffffu) > 0x7f800000u, 0)) return glf_nan32(dst, src);
    return bits;
}

#ifdef ISAAC_WEB
static const uint8_t k_fmt_comps[8] = { 1u, 2u, 3u, 4u, 3u, 4u, 2u, 1u };
#endif
static const uint8_t k_fmt_bytes[8] = { 4u, 8u, 12u, 16u, 12u, 16u, 8u, 4u };

/* ============================================================================
 * 1. Native replacement of sub_00a671b0 (QuadBatch vertex-format packer)
 * ============================================================================ */

static uint32_t g_pack_hits, g_pack_fallbacks, g_pack_quads_in, g_pack_quads_kept;

int isaac_fast_quad_pack_all(uint32_t self, uint32_t uvs_va, uint32_t quads_va,
                             uint32_t count, uint32_t *out_dst) {
    if (count == 0u) {
        *out_dst = 0u;
        ++g_pack_hits;
        return 1;
    }
    if (count > 0x2492492u) { ++g_pack_fallbacks; return 0; }
    if (!glf_range_ok(self, 0x44u) ||
        !glf_range_ok(uvs_va, count * 36u) ||
        !glf_range_ok(quads_va, count * 112u)) {
        ++g_pack_fallbacks;
        return 0;
    }

    /* Vertex attribute layout from shader descriptor (self + 0x24). */
    const uint32_t desc = isaac_r32(self + 0x24u);
    if (!glf_range_ok(desc, 0x14u)) { ++g_pack_fallbacks; return 0; }
    const uint32_t attrs_va = isaac_r32(desc + 0x0cu);
    const uint32_t attr_count = isaac_r32(desc + 0x10u);
    if (!attr_count || attr_count > 16u || !glf_range_ok(attrs_va, attr_count * 8u)) {
        ++g_pack_fallbacks;
        return 0;
    }
    uint8_t fmts[16];
    uint32_t stride = 0u;
    for (uint32_t i = 0u; i < attr_count; ++i) {
        uint32_t fmt = isaac_r32(attrs_va + i * 8u + 4u);
        if (fmt < 1u || fmt > 8u) { ++g_pack_fallbacks; return 0; }
        fmts[i] = (uint8_t)fmt;
        stride += k_fmt_bytes[fmt - 1u];
    }
    if (!stride) { ++g_pack_fallbacks; return 0; }

    /* Vertex buffer page at self + 0x34 (vtable 0x00ba046c -> alloc 0x00a68280). */
    if (isaac_r32(self + 0x34u) != 0x00ba046cu) { ++g_pack_fallbacks; return 0; }
    const uint32_t pages = isaac_r32(self + 0x38u);
    const uint32_t cur = isaac_r32(self + 0x3cu);
    if (!pages || cur > 0x00100000u) { ++g_pack_fallbacks; return 0; }
    const uint32_t page = pages + cur * 20u;
    if (!glf_range_ok(page, 20u)) { ++g_pack_fallbacks; return 0; }
    const uint32_t base = isaac_r32(page + 4u);
    const uint32_t cap = isaac_r32(page + 8u);
    const uint32_t write_ptr = isaac_r32(page + 0x0cu);
    const uint64_t max_bytes64 = (uint64_t)count * (uint64_t)stride * 4u;
    if (max_bytes64 > 0x7fffffffu) { ++g_pack_fallbacks; return 0; }
    const uint32_t max_bytes = (uint32_t)max_bytes64;
    /* Exact 0x00a68280 no-grow test: (int32_t)(write_ptr - cap - base + bytes) <= 0 */
    if ((int32_t)(write_ptr - cap - base + max_bytes) > 0) { ++g_pack_fallbacks; return 0; }
    if (!base || write_ptr < base || !glf_range_ok(write_ptr, max_bytes)) { ++g_pack_fallbacks; return 0; }

    /* Reject aliasing between output buffer and any input or state we read. */
    if (glf_overlap(write_ptr, max_bytes, quads_va, count * 112u) ||
        glf_overlap(write_ptr, max_bytes, uvs_va, count * 36u) ||
        glf_overlap(write_ptr, max_bytes, self, 0x44u) ||
        glf_overlap(write_ptr, max_bytes, page, 20u) ||
        glf_overlap(write_ptr, max_bytes, 0x00c798fcu, 4u)) {
        ++g_pack_fallbacks;
        return 0;
    }

    const uint32_t tex = isaac_r32(self + 8u);
    if (tex && !glf_range_ok(tex, 0x38u)) { ++g_pack_fallbacks; return 0; }

    const uint32_t flags = isaac_r32(0x00c798e4u);
    const uint32_t rt = isaac_r32(0x00c79948u);
    if (rt && !glf_range_ok(rt, 0x18u)) { ++g_pack_fallbacks; return 0; }

    const int do_snap = (flags & 0x10u) != 0u;
    const int do_cull = (flags & 2u) != 0u;
    const int do_tint = (flags & 4u) != 0u;
    const int use_rt_dim = (rt != 0u) && ((flags & 0x20u) == 0u);

    float snap_s = 0.0f;
    if (do_snap) {
        uint32_t rw, rh;
        if (rt) {
            rw = isaac_r32(rt + 0x10u);
            rh = isaac_r32(rt + 0x14u);
        } else {
            const uint32_t rvt = isaac_r32(0x00c798e0u);
            if (!glf_range_ok(rvt, 0x38u) ||
                isaac_r32(rvt + 0x30u) != 0x00a19340u ||
                isaac_r32(rvt + 0x34u) != 0x00a193c0u) {
                ++g_pack_fallbacks;
                return 0;
            }
            rw = 0x3c0u;
            rh = 0x21cu;
        }
        const float dx = use_rt_dim ? glf_u32_to_f32(isaac_r32(rt + 0x10u)) : glf_f32_at(0x00c7997cu);
        const float dy = use_rt_dim ? glf_u32_to_f32(isaac_r32(rt + 0x14u)) : glf_f32_at(0x00c79980u);
        const float sx = glf_u32_to_f32(rw) / dx;
        const float sy = glf_u32_to_f32(rh) / dy;
        snap_s = glf_minss(sx, sy);
    }

    const float cull_w = do_cull ? (use_rt_dim ? glf_u32_to_f32(isaac_r32(rt + 0x10u)) : glf_f32_at(0x00c7997cu)) : 0.0f;
    const float cull_h = do_cull ? (use_rt_dim ? glf_u32_to_f32(isaac_r32(rt + 0x14u)) : glf_f32_at(0x00c79980u)) : 0.0f;
    const float alpha_thresh = glf_f32_at(0x00baa020u); /* 0.001f */

    const int snap_active = (tex != 0u) && do_snap &&
                            (isaac_r32(tex + 0x30u) == 0u || isaac_r32(tex + 0x34u) == 0u);
    const float tex_w_f = tex ? glf_u32_to_f32(isaac_r32(tex + 0x10u)) : 1.0f;
    const float tex_h_f = tex ? glf_u32_to_f32(isaac_r32(tex + 0x14u)) : 1.0f;
    const float tex_mx  = tex ? glf_f32_at(tex + 0x20u) : 1.0f;
    const float tex_my  = tex ? glf_f32_at(tex + 0x24u) : 1.0f;

    /* Position offset selection (0x00a67877..0x00a678ae). */
    const int use_9984 = (rt == 0u) ? ((flags & 0x40u) != 0u) : ((flags & 0x80u) != 0u);
    const uint32_t off_va = use_9984 ? 0x00c79984u : 0x00c7b640u;
    const uint32_t ox_bits = isaac_r32(off_va);
    const uint32_t oy_bits = isaac_r32(off_va + 4u);

    uint32_t depth_bits = isaac_r32(0x00c798fcu);
    const uint32_t dec_bits = isaac_r32(0x00baa06cu); /* 0.01f */

    const int fast_36 = (attr_count == 3u && fmts[0] == 5u && fmts[1] == 6u && fmts[2] == 7u);
    const uint32_t quad_stride = stride * 4u;

    const uint8_t *qsrc = (const uint8_t *)isaac_g(quads_va);
    const uint8_t *usrc = (const uint8_t *)isaac_g(uvs_va);
    uint8_t *out = (uint8_t *)isaac_g(write_ptr);
    uint32_t kept = 0u;

    for (uint32_t qi = 0u; qi < count; ++qi, qsrc += 112u, usrc += 36u) {
        float pos[8];
        memcpy(pos, qsrc, 32u);

        if (do_cull) {
            /* Exact 0x00a10ab0 minss/maxss + comiss/jae culling. */
            const float min_x = glf_minss(pos[6], glf_minss(pos[4], glf_minss(pos[2], glf_minss(pos[0], cull_w))));
            const float max_x = glf_maxss(pos[6], glf_maxss(pos[4], glf_maxss(pos[2], glf_maxss(pos[0], 0.0f))));
            const float min_y = glf_minss(pos[7], glf_minss(pos[5], glf_minss(pos[3], glf_minss(pos[1], cull_h))));
            const float max_y = glf_maxss(pos[7], glf_maxss(pos[5], glf_maxss(pos[3], glf_maxss(pos[1], 0.0f))));
            if (min_x >= cull_w || 0.0f >= max_x || min_y >= cull_h || 0.0f >= max_y)
                continue;
        }

        /* Four corners: 16B rgba each at +0x20, +0x34, +0x48, +0x5c. */
        float col[16];
        memcpy(col + 0,  qsrc + 0x20u, 16u);
        memcpy(col + 4,  qsrc + 0x34u, 16u);
        memcpy(col + 8,  qsrc + 0x48u, 16u);
        memcpy(col + 12, qsrc + 0x5cu, 16u);

        /* Alpha threshold (0x00a673d5): ((a1 + a0) + a2) + a3 < 0.001f skips. */
        const float asum = ((col[7] + col[3]) + col[11]) + col[15];
        if (alpha_thresh > asum) continue;

        float uvf[8];
        memcpy(uvf, usrc, 32u);

        if (tex) {
            if (usrc[32] != 0u) {
                uvf[0] /= tex_w_f; uvf[1] /= tex_h_f;
                uvf[2] /= tex_w_f; uvf[3] /= tex_h_f;
                uvf[4] /= tex_w_f; uvf[5] /= tex_h_f;
                uvf[6] /= tex_w_f; uvf[7] /= tex_h_f;
            }
            uvf[0] *= tex_mx; uvf[1] *= tex_my;
            uvf[2] *= tex_mx; uvf[3] *= tex_my;
            uvf[4] *= tex_mx; uvf[5] *= tex_my;
            uvf[6] *= tex_mx; uvf[7] *= tex_my;

            /* Pixel snap (0x00a6758a..0x00a676eb): x87 fdiv uses double precision. */
            if (snap_active && pos[0] == pos[4]) {
                const double ds = (double)snap_s;
                const float v0 = (float)((double)roundf(pos[0] * snap_s) / ds);
                const float v1 = (float)((double)roundf(pos[1] * snap_s) / ds);
                const float v2 = (float)((double)roundf(pos[6] * snap_s) / ds);
                const float v3 = (float)((double)roundf(pos[7] * snap_s) / ds);
                pos[0] = v0; pos[4] = v0;
                pos[1] = v1; pos[3] = v1;
                pos[2] = v2; pos[6] = v2;
                pos[5] = v3; pos[7] = v3;
            }
        }

        if (do_tint) {
            for (unsigned c = 0u; c < 4u; ++c) {
                const float a = col[c * 4u + 3u];
                col[c * 4u + 0u] *= a;
                col[c * 4u + 1u] *= a;
                col[c * 4u + 2u] *= a;
            }
        }

        uint32_t pos_b[8];
        memcpy(pos_b, pos, 32u);

        if (fast_36) {
            /* Standard 36-byte vertex layout: pos3 (12) + color4 (16) + uv2 (8). */
            uint8_t *vout = out;
            for (unsigned v = 0u; v < 4u; ++v, vout += 36u) {
                uint32_t px = glf_add32(ox_bits, pos_b[v * 2u]);
                uint32_t py = glf_add32(oy_bits, pos_b[v * 2u + 1u]);
                memcpy(vout + 0u,  &px, 4u);
                memcpy(vout + 4u,  &py, 4u);
                memcpy(vout + 8u,  &depth_bits, 4u);
                memcpy(vout + 12u, &col[v * 4u], 16u);
                memcpy(vout + 28u, &uvf[v * 2u], 8u);
            }
        } else {
            uint32_t aoff = 0u;
            for (uint32_t ai = 0u; ai < attr_count; ++ai) {
                const uint8_t f = fmts[ai];
                if (f == 5u) {
                    for (unsigned v = 0u; v < 4u; ++v) {
                        uint8_t *vp = out + aoff + v * stride;
                        uint32_t px = glf_add32(ox_bits, pos_b[v * 2u]);
                        uint32_t py = glf_add32(oy_bits, pos_b[v * 2u + 1u]);
                        memcpy(vp + 0u, &px, 4u);
                        memcpy(vp + 4u, &py, 4u);
                        memcpy(vp + 8u, &depth_bits, 4u);
                    }
                } else if (f == 6u) {
                    for (unsigned v = 0u; v < 4u; ++v)
                        memcpy(out + aoff + v * stride, &col[v * 4u], 16u);
                } else if (f == 7u) {
                    for (unsigned v = 0u; v < 4u; ++v)
                        memcpy(out + aoff + v * stride, &uvf[v * 2u], 8u);
                }
                aoff += k_fmt_bytes[f - 1u];
            }
        }

        depth_bits = glf_sub32(depth_bits, dec_bits);
        out += quad_stride;
        ++kept;
    }

    ++g_pack_hits;
    g_pack_quads_in += count;
    g_pack_quads_kept += kept;

    if (kept == 0u) {
        *out_dst = 0u;
        return 1;
    }
    isaac_w32(page + 0x0cu, write_ptr + kept * quad_stride);
    isaac_w32(0x00c798fcu, depth_bits);
    *out_dst = write_ptr;
    return 1;
}

/* ---- ISAAC_FASTPATH_VERIFY=1 (mode 2) parity helpers for sub_00a671b0 ---- */
typedef struct {
    uint32_t page_va;
    uint32_t orig_write;
    uint32_t orig_depth;
    uint32_t host_dst;
    uint32_t host_write;
    uint32_t host_depth;
    uint32_t nbytes;
    uint8_t *host_bytes;
    uint32_t cap;
} glf_pack_verify;

static glf_pack_verify g_pv;
static uint32_t g_pv_checked, g_pv_mismatches;

int isaac_fast_quad_pack_verify_run(uint32_t self, uint32_t uvs_va, uint32_t quads_va, uint32_t count) {
    if (!count || !glf_range_ok(self, 0x44u) || isaac_r32(self + 0x34u) != 0x00ba046cu) return 0;
    const uint32_t pages = isaac_r32(self + 0x38u);
    const uint32_t cur = isaac_r32(self + 0x3cu);
    if (!pages || cur > 0x00100000u) return 0;
    const uint32_t page = pages + cur * 20u;
    if (!glf_range_ok(page, 20u)) return 0;

    g_pv.page_va = page;
    g_pv.orig_write = isaac_r32(page + 0x0cu);
    g_pv.orig_depth = isaac_r32(0x00c798fcu);

    uint32_t host_dst = 0u;
    if (!isaac_fast_quad_pack_all(self, uvs_va, quads_va, count, &host_dst)) return 0;

    g_pv.host_dst = host_dst;
    g_pv.host_write = isaac_r32(page + 0x0cu);
    g_pv.host_depth = isaac_r32(0x00c798fcu);
    g_pv.nbytes = g_pv.host_write - g_pv.orig_write;

    if (g_pv.nbytes > g_pv.cap) {
        uint8_t *grown = (uint8_t *)realloc(g_pv.host_bytes, g_pv.nbytes);
        if (!grown) {
            isaac_w32(page + 0x0cu, g_pv.orig_write);
            isaac_w32(0x00c798fcu, g_pv.orig_depth);
            return 0;
        }
        g_pv.host_bytes = grown;
        g_pv.cap = g_pv.nbytes;
    }
    if (g_pv.nbytes)
        memcpy(g_pv.host_bytes, isaac_g(g_pv.orig_write), g_pv.nbytes);

    /* Restore guest state so sub_00a671b0__lifted runs cleanly on identical input. */
    isaac_w32(page + 0x0cu, g_pv.orig_write);
    isaac_w32(0x00c798fcu, g_pv.orig_depth);
    return 1;
}

void isaac_fast_quad_pack_verify_check(uint32_t lifted_dst) {
    ++g_pv_checked;
    const uint32_t lifted_write = isaac_r32(g_pv.page_va + 0x0cu);
    const uint32_t lifted_depth = isaac_r32(0x00c798fcu);
    int bad = (lifted_dst != g_pv.host_dst) ||
              (lifted_write != g_pv.host_write) ||
              (lifted_depth != g_pv.host_depth);
    if (!bad && g_pv.nbytes)
        bad = (memcmp(g_pv.host_bytes, isaac_g(g_pv.orig_write), g_pv.nbytes) != 0);
    if (bad) {
        ++g_pv_mismatches;
        isaac_fastpath_mismatch("sub_00a671b0", g_pv.host_dst, lifted_dst);
        if (g_pv_mismatches <= 16u) {
            isaac_log("[isaac][fastpath] VERIFY MISMATCH sub_00a671b0 #%u: dst host=0x%x lifted=0x%x, "
                      "write host=0x%x lifted=0x%x, depth host=0x%x lifted=0x%x, bytes=%u",
                      g_pv_mismatches, g_pv.host_dst, lifted_dst,
                      g_pv.host_write, lifted_write, g_pv.host_depth, lifted_depth, g_pv.nbytes);
        }
    }
    isaac_fastpath_count(0x00a671b0u, 2);
}

/* ============================================================================
 * 2. Cached vertex-attribute bind/unbind (sub_00a24ca0 / sub_00a24dd0)
 * ============================================================================ */

#ifdef ISAAC_WEB
#define GLF_ATTR_SLOTS 64u
typedef struct {
    uint32_t gen, prog, attrs_va, attr_count, stride;
    int32_t  loc[16];
    uint8_t  comps[16];
    uint8_t  bytes[16];
} glf_attr_ent;
static glf_attr_ent g_attr_cache[GLF_ATTR_SLOTS];

static const glf_attr_ent *glf_attr_resolve(uint32_t prog, uint32_t attrs_va, uint32_t attr_count) {
    if (!attr_count || attr_count > 16u || !glf_range_ok(attrs_va, attr_count * 8u)) return NULL;
    const uint32_t gen = isaac_glc_loc_gen();
    const uint32_t slot = ((prog * 2654435761u) ^ (attrs_va >> 3) ^ attr_count) & (GLF_ATTR_SLOTS - 1u);
    glf_attr_ent *e = &g_attr_cache[slot];
    if (e->gen == gen && e->prog == prog && e->attrs_va == attrs_va && e->attr_count == attr_count)
        return e;

    glf_attr_ent tmp;
    tmp.gen = gen;
    tmp.prog = prog;
    tmp.attrs_va = attrs_va;
    tmp.attr_count = attr_count;
    tmp.stride = 0u;
    for (uint32_t i = 0u; i < attr_count; ++i) {
        const uint32_t name_va = isaac_r32(attrs_va + i * 8u);
        const uint32_t fmt = isaac_r32(attrs_va + i * 8u + 4u);
        if (fmt < 1u || fmt > 8u || !name_va || !isaac_is_guest_va(name_va)) return NULL;
        int32_t loc = -1;
        if (!isaac_glc_loc_get(prog, 0, (const char *)isaac_g(name_va), &loc)) return NULL;
        if (loc >= 0 && !isaac_gl_attr_deferred((GLuint)loc)) return NULL;
        tmp.loc[i] = loc;
        tmp.comps[i] = k_fmt_comps[fmt - 1u];
        tmp.bytes[i] = k_fmt_bytes[fmt - 1u];
        tmp.stride += tmp.bytes[i];
    }
    *e = tmp;
    return e;
}
#endif

int isaac_fast_shader_bind_attribs(uint32_t shader, uint32_t base_ptr_va, uint32_t stride) {
#ifdef ISAAC_WEB
    if (isaac_fastpath_mode() != 1 || isaac_glw_check_mode()) return 0;
    if (!glf_range_ok(shader, 0x54u)) return 0;
    const uint32_t attr_count = isaac_r32(shader + 0x10u);
    if (attr_count == 0u) return 1;
    const uint32_t attrs_va = isaac_r32(shader + 0x0cu);
    const uint32_t prog = isaac_r32(shader + 0x4cu);
    const glf_attr_ent *e = glf_attr_resolve(prog, attrs_va, attr_count);
    if (!e) return 0;
    uint32_t ptr = base_ptr_va;
    for (uint32_t i = 0u; i < e->attr_count; ++i) {
        if (e->loc[i] >= 0) {
            isaac_gl_enable_vertex_attrib_array((GLuint)e->loc[i]);
            isaac_gl_vertex_attrib_pointer((GLuint)e->loc[i], (GLint)e->comps[i],
                                           0x1406u /* GL_FLOAT */, 0, (GLsizei)stride, ptr);
        }
        ptr += e->bytes[i];
    }
    return 1;
#else
    (void)shader; (void)base_ptr_va; (void)stride;
    return 0;
#endif
}

int isaac_fast_shader_unbind_attribs(uint32_t shader) {
#ifdef ISAAC_WEB
    if (isaac_fastpath_mode() != 1 || isaac_glw_check_mode()) return 0;
    if (!glf_range_ok(shader, 0x54u)) return 0;
    const uint32_t attr_count = isaac_r32(shader + 0x10u);
    if (attr_count == 0u) return 1;
    const uint32_t attrs_va = isaac_r32(shader + 0x0cu);
    const uint32_t prog = isaac_r32(shader + 0x4cu);
    const glf_attr_ent *e = glf_attr_resolve(prog, attrs_va, attr_count);
    if (!e) return 0;
    for (uint32_t i = 0u; i < e->attr_count; ++i) {
        if (e->loc[i] >= 0)
            isaac_gl_disable_vertex_attrib_array((GLuint)e->loc[i]);
    }
    return 1;
#else
    (void)shader;
    return 0;
#endif
}

/* ============================================================================
 * 3. Native replacement of sub_00a67bd0 (QuadBatch::Flush)
 * ============================================================================ */

#ifdef ISAAC_WEB
static const uint32_t k_blend_eq[5] = { 0x8006u, 0x800au, 0x800bu, 0x8007u, 0x8008u };
static const uint32_t k_blend_fac[10] = {
    0x0000u, 0x0001u, 0x0300u, 0x0301u, 0x0306u,
    0x0307u, 0x0302u, 0x0303u, 0x0304u, 0x0305u
};
static const char k_tex_names[8][9] = {
    "Texture0", "Texture1", "Texture2", "Texture3",
    "Texture4", "Texture5", "Texture6", "Texture7"
};

/* Byte size required for uniform type 8..28 at data pointer val_va. */
static uint32_t glf_utype_bytes(uint32_t utype) {
    switch (utype) {
    case 8u:  case 12u: case 16u: return 4u;
    case 9u:  case 13u: case 17u: return 8u;
    case 10u: case 14u: case 18u: return 12u;
    case 11u: case 15u: case 19u: case 20u: return 16u;
    case 21u: case 23u: return 24u;
    case 22u: case 26u: return 32u;
    case 24u: return 36u;
    case 25u: case 27u: return 48u;
    case 28u: return 64u;
    default: return 0u;
    }
}

/* Read-only RB-tree find in std::map<Shader*, bool> at 0x00c379c4 (0x00a143f0).
 * Returns node VA when key == sh is present, or 0 when absent (caller falls back
 * to lifted so std::map inserts). */
static uint32_t glf_dirty_map_find(uint32_t sh) {
    const uint32_t head = isaac_r32(0x00c379c4u);
    if (!glf_range_ok(head, 0x18u)) return 0u;
    uint32_t cur = isaac_r32(head + 4u);
    uint32_t lb = head;
    for (unsigned step = 0u; step < 64u; ++step) {
        if (!glf_range_ok(cur, 0x18u)) return 0u;
        if (isaac_r8(cur + 0x0du) != 0u) break;
        const uint32_t key = isaac_r32(cur + 0x10u);
        if (key < sh) {
            cur = isaac_r32(cur + 8u);
        } else {
            lb = cur;
            cur = isaac_r32(cur + 0u);
        }
    }
    if (!glf_range_ok(lb, 0x18u) || isaac_r8(lb + 0x0du) != 0u) return 0u;
    return (isaac_r32(lb + 0x10u) == sh) ? lb : 0u;
}

/* Exact 0x00a18530 ortho matrix calculation into 16 floats. */
static void glf_build_ortho(float mat[16]) {
    const uint32_t rt = isaac_r32(0x00c79948u);
    const uint8_t flags = isaac_r8(0x00c798e4u);
    const int use_rt = (rt != 0u) && ((flags & 0x20u) == 0u);
    const float h = use_rt ? glf_u32_to_f32(isaac_r32(rt + 0x14u)) : glf_f32_at(0x00c79980u);
    const float w = use_rt ? glf_u32_to_f32(isaac_r32(rt + 0x10u)) : glf_f32_at(0x00c7997cu);
    const float sx = 2.0f / (w - 0.0f);
    const float tx = (-w) / (w - 0.0f);
    float sy, ty;
    if (rt != 0u) {
        const float denom = h - 0.0f;
        sy = 2.0f / denom;
        ty = (-h) / denom;
    } else {
        const float denom = 0.0f - h;
        sy = 2.0f / denom;
        ty = (-h) / denom;
    }
    uint32_t raw[16];
    memset(raw, 0, sizeof raw);
    raw[0]  = glf_bits_f32(sx);
    raw[5]  = glf_bits_f32(sy);
    raw[10] = 0xba83126fu; /* -0.001f */
    raw[12] = glf_bits_f32(tx);
    raw[13] = glf_bits_f32(ty);
    raw[14] = 0x80000000u; /* -0.0f */
    raw[15] = 0x3f800000u; /*  1.0f */
    memcpy(mat, raw, sizeof raw);
}
#endif

static uint32_t g_flush_hits, g_flush_fallbacks;

int isaac_fast_quad_flush(uint32_t self, uint32_t *out_nbytes) {
#ifdef ISAAC_WEB
    if (isaac_fastpath_mode() != 1 || isaac_glw_check_mode()) return 0;
    if (!glf_range_ok(self, 0x44u)) { ++g_flush_fallbacks; return 0; }

    /* Vertex buffer page (self + 0x34). */
    const uint32_t vpages = isaac_r32(self + 0x38u);
    const uint32_t vcur = isaac_r32(self + 0x3cu);
    if (!vpages || vcur > 0x00100000u) { ++g_flush_fallbacks; return 0; }
    const uint32_t vpage = vpages + vcur * 20u;
    if (!glf_range_ok(vpage, 20u)) { ++g_flush_fallbacks; return 0; }
    const uint32_t vwrite = isaac_r32(vpage + 0x0cu);
    const uint32_t vread = isaac_r32(vpage + 0x10u);
    const uint32_t nbytes = vwrite - vread;
    if (nbytes == 0u) {
        glf_w8(self + 4u, (uint8_t)(isaac_r8(self + 4u) & 0xfcu));
        *out_nbytes = 0u;
        ++g_flush_hits;
        return 1;
    }

    /* ---- Pre-validation (ZERO side effects if returning 0) ---- */
    if (isaac_r32(self + 0x34u) != 0x00ba046cu) { ++g_flush_fallbacks; return 0; }
    const uint32_t beq = isaac_r32(self + 0x10u);
    const uint32_t bf0 = isaac_r32(self + 0x14u);
    const uint32_t bf1 = isaac_r32(self + 0x18u);
    const uint32_t bf2 = isaac_r32(self + 0x1cu);
    const uint32_t bf3 = isaac_r32(self + 0x20u);
    if (beq > 4u || bf0 > 9u || bf1 > 9u || bf2 > 9u || bf3 > 9u) { ++g_flush_fallbacks; return 0; }

    /* Shader (vtable 0x00b83358: standard OpenGLShader). */
    const uint32_t sh = isaac_r32(self + 0x24u);
    if (!glf_range_ok(sh, 0x54u) || isaac_r32(sh) != 0x00b83358u) { ++g_flush_fallbacks; return 0; }
    const uint32_t prog = isaac_r32(sh + 0x4cu);
    const uint32_t attrs_va = isaac_r32(sh + 0x0cu);
    const uint32_t attr_count = isaac_r32(sh + 0x10u);
    const glf_attr_ent *ae = glf_attr_resolve(prog, attrs_va, attr_count);
    if (!ae || !ae->stride || (nbytes % ae->stride) != 0u) { ++g_flush_fallbacks; return 0; }
    const uint32_t nverts = nbytes / ae->stride;
    if ((nverts & 3u) != 0u || nverts == 0u || nverts > 65536u) { ++g_flush_fallbacks; return 0; }
    const uint32_t quads = nverts >> 2;
    if (!glf_range_ok(vread, nbytes)) { ++g_flush_fallbacks; return 0; }

    /* Dirty shader map (0x00c379c4) must already contain sh. */
    const uint32_t dirty_node = glf_dirty_map_find(sh);
    if (!dirty_node) { ++g_flush_fallbacks; return 0; }

    /* Shared index buffer [0x00c7367c] must already hold >= quads*6 indices. */
    const uint32_t ib = isaac_r32(0x00c7367cu);
    if (!glf_range_ok(ib, 0x10u) || isaac_r32(ib) != 0x00ba046cu) { ++g_flush_fallbacks; return 0; }
    const uint32_t ib_pages = isaac_r32(ib + 4u);
    const uint32_t ib_cur = isaac_r32(ib + 8u);
    if (!ib_pages || ib_cur > 0x00100000u) { ++g_flush_fallbacks; return 0; }
    const uint32_t ib_page = ib_pages + ib_cur * 20u;
    if (!glf_range_ok(ib_page, 20u)) { ++g_flush_fallbacks; return 0; }
    const uint32_t ib_base = isaac_r32(ib_page + 4u);
    const uint32_t ib_cap = isaac_r32(ib_page + 8u);
    if (!ib_base || quads * 6u > (ib_cap >> 1)) { ++g_flush_fallbacks; return 0; }

    /* RenderTarget validity if active. */
    const uint32_t rt = isaac_r32(0x00c79948u);
    if (rt && !glf_range_ok(rt, 0x18u)) { ++g_flush_fallbacks; return 0; }

    /* Build local texture slot table: start from [0xc79928..+32), then walk
     * self+8 texture chain (0x00a12ea0). */
    uint32_t tex_slots[8];
    for (unsigned u = 0u; u < 8u; ++u) tex_slots[u] = isaac_r32(0x00c79928u + u * 4u);
    {
        uint32_t t = isaac_r32(self + 8u);
        unsigned u = 0u;
        while (t) {
            if (u >= 8u || !glf_range_ok(t, 0x60u)) { ++g_flush_fallbacks; return 0; }
            const uint32_t tvt = isaac_r32(t);
            if (!glf_range_ok(tvt, 0x58u) ||
                isaac_r32(tvt + 8u) != 0x00a12420u ||
                isaac_r32(tvt + 0x54u) != 0x00a12ea0u) {
                ++g_flush_fallbacks;
                return 0;
            }
            tex_slots[u] = t;
            if (isaac_r32(t + 0x28u) != 0u) break;
            t = isaac_r32(t + 0x2cu);
            ++u;
        }
    }

    /* Pre-resolve shader uniform list (self + 0x28 -> sh + 0x34). */
    typedef struct { int32_t loc; uint32_t utype; uint32_t val_va; } glf_uni_item;
    glf_uni_item unis[32];
    unsigned n_unis = 0u;
    {
        const uint32_t vb = isaac_r32(self + 0x28u);
        const uint32_t ve = isaac_r32(self + 0x2cu);
        const int32_t n_idx = (int32_t)(ve - vb) >> 2;
        if (n_idx < 0 || n_idx > 32) { ++g_flush_fallbacks; return 0; }
        if (n_idx > 0) {
            const uint32_t ulist = isaac_r32(sh + 0x34u);
            if (!glf_range_ok(vb, (uint32_t)n_idx * 4u) ||
                !glf_range_ok(ulist, (uint32_t)n_idx * 0x18u)) {
                ++g_flush_fallbacks;
                return 0;
            }
            for (uint32_t i = 0u; i < (uint32_t)n_idx; ++i) {
                const uint32_t rec = ulist + i * 0x18u;
                const uint32_t idx = isaac_r32(vb + i * 4u);
                const uint32_t val_beg = isaac_r32(rec + 0x0cu);
                const uint32_t val_end = isaac_r32(rec + 0x10u);
                const uint32_t val_cnt = (uint32_t)((int32_t)(val_end - val_beg) >> 2);
                if (idx >= val_cnt) continue;
                if (!glf_range_ok(val_beg + idx * 4u, 4u)) { ++g_flush_fallbacks; return 0; }
                const uint32_t val = isaac_r32(val_beg + idx * 4u);
                const uint32_t utype = isaac_r32(rec + 8u);
                if (utype <= 7u) {
                    tex_slots[utype] = val;
                    continue;
                }
                const uint32_t name_va = isaac_r32(rec);
                if (!name_va || !isaac_is_guest_va(name_va)) { ++g_flush_fallbacks; return 0; }
                int32_t loc = -1;
                if (!isaac_glc_loc_get(prog, 1, (const char *)isaac_g(name_va), &loc)) {
                    ++g_flush_fallbacks;
                    return 0;
                }
                if (loc >= 0 && utype >= 8u && utype <= 28u) {
                    const uint32_t need = glf_utype_bytes(utype);
                    if (!need || !glf_range_ok(val, need)) { ++g_flush_fallbacks; return 0; }
                    unis[n_unis].loc = loc;
                    unis[n_unis].utype = utype;
                    unis[n_unis].val_va = val;
                    ++n_unis;
                }
            }
        }
    }

    /* Pre-resolve sampler uniform locations for every non-null texture slot. */
    int32_t samp_loc[8];
    uint32_t tex_gl[8];
    for (unsigned u = 0u; u < 8u; ++u) {
        samp_loc[u] = -1;
        tex_gl[u] = 0u;
        if (!tex_slots[u]) continue;
        if (!glf_range_ok(tex_slots[u], 0x5cu)) { ++g_flush_fallbacks; return 0; }
        tex_gl[u] = isaac_r32(tex_slots[u] + 0x58u);
        const uint32_t custom_name_va = isaac_r32(sh + 0x14u + u * 4u);
        const char *sname;
        if (custom_name_va) {
            if (!isaac_is_guest_va(custom_name_va)) { ++g_flush_fallbacks; return 0; }
            sname = (const char *)isaac_g(custom_name_va);
        } else {
            sname = k_tex_names[u];
        }
        if (!isaac_glc_loc_get(prog, 1, sname, &samp_loc[u])) {
            ++g_flush_fallbacks;
            return 0;
        }
    }

    /* Pre-resolve "Transform" uniform location (0x00b62c40). */
    int32_t xform_loc = -1;
    if (!isaac_glc_loc_get(prog, 1, "Transform", &xform_loc)) {
        ++g_flush_fallbacks;
        return 0;
    }

    /* ---- All pre-checks passed: execute flush directly ---- */
    isaac_glw_blend_equation(k_blend_eq[beq]);
    isaac_glw_blend_func_separate(k_blend_fac[bf0], k_blend_fac[bf1],
                                  k_blend_fac[bf2], k_blend_fac[bf3]);
    isaac_w32(0x00c379b8u, sh);
    isaac_glw_use_program(prog);

    for (unsigned i = 0u; i < n_unis; ++i) {
        const int32_t loc = unis[i].loc;
        const uint32_t utype = unis[i].utype;
        const void *vp = isaac_g(unis[i].val_va);
        if (utype <= 11u) {
            isaac_glw_uniform_fv(loc, (uint8_t)(utype - 7u), vp);
        } else if (utype <= 15u) {
            isaac_glw_uniform_iv(loc, (uint8_t)(utype - 11u), vp);
        } else if (utype <= 19u) {
            isaac_glw_uniform_uiv(loc, (uint8_t)(utype - 15u), vp);
        } else if (utype == 28u) {
            isaac_glw_uniform_mat4(loc, vp);
        } else {
            isaac_glw_uniform_mat_other(utype, loc, vp);
        }
    }

    for (unsigned u = 0u; u < 8u; ++u) {
        if (!tex_slots[u] || samp_loc[u] < 0) continue;
        isaac_glw_active_texture(0x84C0u + u);
        isaac_glw_bind_texture_2d(tex_gl[u]);
        isaac_glw_uniform_1i(samp_loc[u], (int32_t)u);
    }

    {
        float mat[16];
        glf_build_ortho(mat);
        isaac_glw_uniform_mat4(xform_loc, mat);
    }

    glf_w8(dirty_node + 0x14u, 1u);

    /* Bind vertex attributes (all pre-validated as deferred). */
    {
        uint32_t ptr = vread;
        for (uint32_t i = 0u; i < ae->attr_count; ++i) {
            if (ae->loc[i] >= 0) {
                isaac_gl_enable_vertex_attrib_array((GLuint)ae->loc[i]);
                isaac_gl_vertex_attrib_pointer((GLuint)ae->loc[i], (GLint)ae->comps[i],
                                               0x1406u, 0, (GLsizei)ae->stride, ptr);
            }
            ptr += ae->bytes[i];
        }
    }

    isaac_glw_draw_canonical_quads(0x0004u /* GL_TRIANGLES */, quads,
                                   0x1403u /* GL_UNSIGNED_SHORT */, ib_base);

    for (uint32_t i = 0u; i < ae->attr_count; ++i) {
        if (ae->loc[i] >= 0)
            isaac_gl_disable_vertex_attrib_array((GLuint)ae->loc[i]);
    }

    /* Advance vertex page read ptr, reset shared index buffer, clear slots & flags. */
    isaac_w32(vpage + 0x10u, vwrite);
    isaac_w32(ib_page + 0x0cu, ib_base);
    isaac_w32(ib_page + 0x10u, ib_base);
    memset(isaac_g(0x00c79928u), 0, 32u);
    glf_w8(self + 4u, (uint8_t)(isaac_r8(self + 4u) & 0xfcu));

    *out_nbytes = nbytes;
    ++g_flush_hits;
    return 1;
#else
    (void)self; (void)out_nbytes;
    return 0;
#endif
}

void isaac_gl_fast_report(void) {
    if (g_pack_hits || g_pack_fallbacks || g_flush_hits || g_flush_fallbacks || g_pv_checked) {
        isaac_log("[isaac][gl] native GL fastpaths: pack_all %u hits / %u fallbacks (%u/%u quads kept), "
                  "quad_flush %u hits / %u fallbacks; pack verify %u checked / %u mismatches",
                  g_pack_hits, g_pack_fallbacks, g_pack_quads_kept, g_pack_quads_in,
                  g_flush_hits, g_flush_fallbacks, g_pv_checked, g_pv_mismatches);
    }
}
