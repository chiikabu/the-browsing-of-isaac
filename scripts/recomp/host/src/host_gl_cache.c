/* host_gl_cache.c -- what the game asks GL about that GL already told us.
 *
 * Round 37. A CPU profile of the live page at a 4x CPU throttle (a
 * Chromebook-class budget) put 17% of the frame in WebGL's
 * getRenderbufferParameter, 6% in checkFramebufferStatus and 3% in
 * getUniformLocation/getAttribLocation: the engine re-validates every render
 * target each frame (0x00a18750 binds the renderbuffer and asks its width,
 * height and format back) and looks its uniforms up by name per draw. Each
 * of those is a synchronous round trip into the GL driver. Every answer is
 * a function of what the game itself set, so this module keeps that state
 * and the web wrappers (host_gl_webgl.c) answer from it; anything it does
 * not know falls through to the real GL call, so the answers stay exact.
 *
 *   renderbuffers: name -> (width, height, internal format, samples) from
 *     glRenderbufferStorage; GL_RENDERBUFFER_WIDTH/HEIGHT/INTERNAL_FORMAT/
 *     SAMPLES and the component sizes of the sized formats are answered.
 *   framebuffer status: (name, attachment configuration) -> the status GL
 *     returned, remembered until an attached image changes: an attached
 *     renderbuffer gets different storage, an attached texture gets a new
 *     image (the bound 2D texture per unit is tracked for that), an
 *     attached object is deleted, or the framebuffer itself is. Changing an
 *     attachment only changes which configuration is current; the engine
 *     re-attaches the same texture every frame and swaps textures through
 *     one attachment point, and both come back as hits. The default
 *     framebuffer is always complete.
 *   locations: (program, attrib|uniform, name) -> location, forgotten when
 *     the program is linked again or deleted.
 *
 * Pure C over its own tables, no GL: the selftest drives it directly. */
#include "isaac_host.h"
#include <string.h>
#include <stdint.h>
#include <stdlib.h>

static uint32_t g_rb_hit, g_rb_miss, g_fbo_hit, g_fbo_miss, g_loc_hit, g_loc_miss, g_readpixels;
static uint32_t g_rp_maxw, g_rp_maxh, g_rp_fmt, g_rp_x, g_rp_y;   /* the largest read the game asked for */
static uint64_t g_rp_bytes;
static uint32_t g_att_same, g_att_change, g_sto_same, g_sto_change, g_tex_forget, g_del_forget;

/* ---- renderbuffers ------------------------------------------------------ */
#define GLC_RB 256
typedef struct { uint32_t name, w, h, fmt, samples; uint8_t live; } glc_rb;
static glc_rb g_rb[GLC_RB];
static uint32_t g_rb_bound;
static uint32_t fbo_forget_attachment(uint8_t kind, uint32_t name);

static int rb_find(uint32_t name) {
    if (!name) return -1;
    for (int i = 0; i < GLC_RB; ++i) if (g_rb[i].live && g_rb[i].name == name) return i;
    return -1;
}
void isaac_glc_rb_bind(uint32_t name) { g_rb_bound = name; }
void isaac_glc_rb_storage(uint32_t fmt, uint32_t w, uint32_t h, uint32_t samples) {
    if (!g_rb_bound) return;
    int i = rb_find(g_rb_bound);
    if (i >= 0 && g_rb[i].w == w && g_rb[i].h == h && g_rb[i].fmt == fmt && g_rb[i].samples == samples) {
        ++g_sto_same;                     /* the same storage again: completeness unchanged */
        return;
    }
    g_sto_change += fbo_forget_attachment(0, g_rb_bound);
    if (i < 0) for (int k = 0; k < GLC_RB; ++k) if (!g_rb[k].live) { i = k; break; }
    if (i < 0) return;                    /* table full: the real GL answers */
    g_rb[i].live = 1; g_rb[i].name = g_rb_bound;
    g_rb[i].w = w; g_rb[i].h = h; g_rb[i].fmt = fmt; g_rb[i].samples = samples;
}
void isaac_glc_rb_delete(uint32_t name) {
    int i = rb_find(name);
    if (i >= 0) g_rb[i].live = 0;
    if (g_rb_bound == name) g_rb_bound = 0;
    g_del_forget += fbo_forget_attachment(0, name);
}
/* component sizes of the sized formats (GL ES 3 names) */
static int rb_sizes(uint32_t fmt, uint32_t *r, uint32_t *g, uint32_t *b, uint32_t *a, uint32_t *d, uint32_t *s) {
    *r = *g = *b = *a = *d = *s = 0;
    switch (fmt) {
    case 0x8058u: *r = *g = *b = *a = 8; return 1;              /* GL_RGBA8 */
    case 0x8051u: *r = *g = *b = 8; return 1;                   /* GL_RGB8 */
    case 0x8056u: *r = *g = *b = *a = 4; return 1;              /* GL_RGBA4 */
    case 0x8057u: *r = *g = *b = 5; *a = 1; return 1;           /* GL_RGB5_A1 */
    case 0x8D62u: *r = 5; *g = 6; *b = 5; return 1;             /* GL_RGB565 */
    case 0x81A5u: *d = 16; return 1;                            /* GL_DEPTH_COMPONENT16 */
    case 0x81A6u: *d = 24; return 1;                            /* GL_DEPTH_COMPONENT24 */
    case 0x8CACu: *d = 32; return 1;                            /* GL_DEPTH_COMPONENT32F */
    case 0x88F0u: *d = 24; *s = 8; return 1;                    /* GL_DEPTH24_STENCIL8 */
    case 0x8D48u: *s = 8; return 1;                             /* GL_STENCIL_INDEX8 */
    default: return 0;
    }
}
int isaac_glc_rb_param(uint32_t pname, uint32_t *out) {
    int i = rb_find(g_rb_bound);
    uint32_t r, g, b, a, d, s;
    int ok = 0;
    if (i >= 0) switch (pname) {
    case 0x8D42u: *out = g_rb[i].w; ok = 1; break;              /* GL_RENDERBUFFER_WIDTH */
    case 0x8D43u: *out = g_rb[i].h; ok = 1; break;              /* GL_RENDERBUFFER_HEIGHT */
    case 0x8D44u: *out = g_rb[i].fmt; ok = 1; break;            /* GL_RENDERBUFFER_INTERNAL_FORMAT */
    case 0x8CABu: *out = g_rb[i].samples; ok = 1; break;        /* GL_RENDERBUFFER_SAMPLES */
    case 0x8D50u: case 0x8D51u: case 0x8D52u: case 0x8D53u: case 0x8D54u: case 0x8D55u:
        if (!rb_sizes(g_rb[i].fmt, &r, &g, &b, &a, &d, &s)) break;
        *out = pname == 0x8D50u ? r : pname == 0x8D51u ? g : pname == 0x8D52u ? b
             : pname == 0x8D53u ? a : pname == 0x8D54u ? d : s;
        ok = 1; break;
    default: break;
    }
    if (ok) ++g_rb_hit; else ++g_rb_miss;
    return ok;
}

/* ---- textures (only what the framebuffer memo needs) ---------------------- */
#define GLC_UNITS 32
static uint32_t g_tex_unit;
static uint32_t g_tex_bound[GLC_UNITS];
void isaac_glc_tex_active(uint32_t unit) {
    unit -= 0x84C0u;                                            /* GL_TEXTURE0 */
    if (unit < GLC_UNITS) g_tex_unit = unit;
}
void isaac_glc_tex_bind(uint32_t target, uint32_t name) {
    if (target == 0x0DE1u) g_tex_bound[g_tex_unit] = name;      /* GL_TEXTURE_2D */
}
/* round 118: what level 0 of a 2D texture was last given (the framebuffer
 * shape memo below reads it). Direct-mapped by name; a name that lands on
 * the entry of another takes it, and the other texture is then not known. */
#define GLC_TEXSHAPE 4096u
typedef struct { uint32_t name, ifmt, w, h; } glc_texshape;
static glc_texshape g_texshape[GLC_TEXSHAPE];
static void texshape_forget(uint32_t name) {
    glc_texshape *t = &g_texshape[name & (GLC_TEXSHAPE - 1u)];
    if (t->name == name) t->name = 0u;
}
static const glc_texshape *texshape_get(uint32_t name) {
    const glc_texshape *t = &g_texshape[name & (GLC_TEXSHAPE - 1u)];
    return name && t->name == name ? t : NULL;
}
/* Round 124 (issue 18, "endings play audio but video remains black"): the
 * internal format level 0 of every 2D texture was given, exact per name (the
 * shape table above may lose an entry to a collision, this one may not).
 * Desktop GL converts a glTexSubImage2D whose format differs from the
 * texture's; WebGL2 (GLES3) refuses it with GL_INVALID_OPERATION and uploads
 * nothing. The theoraplayer frame path does exactly that: its 1024x1024 frame
 * texture is made GL_RGBA (with pixels) and every decoded frame is written
 * into it as GL_RGB rows, so on the page every ending video stayed the
 * texture's first contents -- black -- while its audio played. The web
 * glTexSubImage2D asks this table and widens such rows to RGBA itself.
 * Names are WebGL's sequential ids (small, never reused); the table grows to
 * the largest name seen, up to GLC_IFMT_MAX, past which a name is unknown. */
#define GLC_IFMT_MAX (1u << 20)
static uint32_t *g_tex_ifmt;
static uint32_t g_tex_ifmt_cap;
static void tex_ifmt_put(uint32_t name, uint32_t ifmt) {
    if (!name || name >= GLC_IFMT_MAX) return;
    if (name >= g_tex_ifmt_cap) {
        if (!ifmt) return;                                      /* forgetting a name never stored */
        uint32_t cap = g_tex_ifmt_cap ? g_tex_ifmt_cap : 1024u;
        while (cap <= name) cap *= 2u;
        uint32_t *grown = (uint32_t *)realloc(g_tex_ifmt, (size_t)cap * sizeof *grown);
        if (!grown) return;
        memset(grown + g_tex_ifmt_cap, 0, (size_t)(cap - g_tex_ifmt_cap) * sizeof *grown);
        g_tex_ifmt = grown; g_tex_ifmt_cap = cap;
    }
    g_tex_ifmt[name] = ifmt;
}
/* the internal format of 2D texture `name`'s level 0, 0 when not known */
uint32_t isaac_glc_tex_ifmt(uint32_t name) {
    return name && name < g_tex_ifmt_cap ? g_tex_ifmt[name] : 0u;
}
/* 1 when GLES3 refuses this glTexSubImage2D into an image of internal format
 * `ifmt` but desktop GL takes it as RGB rows into RGBA texels (alpha 1): the
 * one mismatch the engine makes (unsized GL_RGBA or sized GL_RGBA8 texture,
 * GL_RGB / GL_UNSIGNED_BYTE rows). Formats taken as they are passed: wide. */
int isaac_gl_sub_rgb_into_rgba(uint32_t ifmt, uint32_t format, uint32_t type) {
    return (ifmt == 0x1908u || ifmt == 0x8058u) && format == 0x1907u && type == 0x1401u;
}
/* `rows` rows of `w` RGB bytes, each source row padded to `align` bytes (the
 * unpack alignment, 1/2/4/8), as tightly packed RGBA with alpha 0xff. Returns
 * the bytes written (w * 4 * rows). */
size_t isaac_gl_rgb_rows_to_rgba(const uint8_t *src, uint32_t w, uint32_t rows, uint32_t align, uint8_t *dst) {
    const size_t a = align ? align : 1u;
    const size_t stride = ((size_t)w * 3u + a - 1u) / a * a;
    uint8_t *out = dst;
    for (uint32_t y = 0; y < rows; ++y) {
        const uint8_t *in = src + (size_t)y * stride;
        for (uint32_t x = 0; x < w; ++x, in += 3, out += 4) {
            out[0] = in[0]; out[1] = in[1]; out[2] = in[2]; out[3] = 0xffu;
        }
    }
    return (size_t)(out - dst);
}
void isaac_glc_tex_image(uint32_t target) {
    if (target == 0x0DE1u) { g_tex_forget += fbo_forget_attachment(1, g_tex_bound[g_tex_unit]); texshape_forget(g_tex_bound[g_tex_unit]); }
    else g_tex_forget += fbo_forget_attachment(1, 0);           /* another target: forget every framebuffer */
}
/* after isaac_glc_tex_image, by the one call that says what the image is (glTexImage2D) */
void isaac_glc_tex_shape(uint32_t target, uint32_t level, uint32_t ifmt, uint32_t w, uint32_t h) {
    const uint32_t name = g_tex_bound[g_tex_unit];
    if (target != 0x0DE1u || level || !name) return;
    glc_texshape *t = &g_texshape[name & (GLC_TEXSHAPE - 1u)];
    t->name = name; t->ifmt = ifmt; t->w = w; t->h = h;
    tex_ifmt_put(name, ifmt);
}
void isaac_glc_tex_delete(uint32_t name) {
    for (unsigned u = 0; u < GLC_UNITS; ++u) if (g_tex_bound[u] == name) g_tex_bound[u] = 0;
    g_del_forget += fbo_forget_attachment(1, name);
    texshape_forget(name);
    tex_ifmt_put(name, 0u);
}

/* ---- framebuffer status -------------------------------------------------- */
/* A framebuffer's completeness is a function of its attachment configuration
 * (which image sits at which attachment point) and of those images' storage.
 * The engine ping-pongs different textures through one attachment point of
 * one framebuffer within a frame (the census of the first cut: 4,462
 * attachment changes in 3,000 frames, 1.5 a frame), so the memo is keyed by
 * the configuration: each framebuffer remembers the status GL returned for
 * up to GLC_MEMO recent configurations, and a configuration seen before is
 * answered when it comes back. Anything that changes an attached image's
 * storage (new renderbuffer storage, a new texture image, a deletion)
 * forgets every configuration of the framebuffers that reference it. */
#define GLC_FBO 256
#define GLC_ATT 8
#define GLC_MEMO 8
#define GLC_SEEN 16
typedef struct {
    uint32_t name;
    uint8_t live, many, natt, next, nseen;
    uint8_t  skind[GLC_SEEN];         /* images a remembered configuration still refers to but the slots no longer do */
    uint32_t sname[GLC_SEEN];
    uint32_t apoint[GLC_ATT];         /* the attachment point (GL_COLOR_ATTACHMENT0 ...) */
    uint8_t  akind[GLC_ATT];          /* 0 renderbuffer, 1 texture */
    uint32_t aname[GLC_ATT];
    uint32_t aextra[GLC_ATT];         /* textures: target << 8 ^ level */
    uint32_t msig[GLC_MEMO], mstatus[GLC_MEMO];
    uint8_t  mlive[GLC_MEMO];
} glc_fbo;
static glc_fbo g_fbo[GLC_FBO];
static uint32_t g_fbo_draw, g_fbo_read;   /* bound names per target */
static int fbo_find(uint32_t name, int make) {
    for (int i = 0; i < GLC_FBO; ++i) if (g_fbo[i].live && g_fbo[i].name == name) return i;
    if (!make) return -1;
    for (int i = 0; i < GLC_FBO; ++i) if (!g_fbo[i].live) { memset(&g_fbo[i], 0, sizeof g_fbo[i]); g_fbo[i].live = 1; g_fbo[i].name = name; return i; }
    return -1;
}
static uint32_t fbo_bound(uint32_t target) {
    return target == 0x8CA8u ? g_fbo_read : g_fbo_draw;    /* GL_READ_FRAMEBUFFER, else the draw binding */
}
static int fbo_has(const glc_fbo *f, uint8_t kind, uint32_t name) {
    for (unsigned k = 0; k < f->natt; ++k) if (f->akind[k] == kind && f->aname[k] == name) return 1;
    for (unsigned k = 0; k < f->nseen; ++k) if (f->skind[k] == kind && f->sname[k] == name) return 1;
    return 0;
}
static uint32_t fbo_sig(const glc_fbo *f) {          /* the configuration's signature (FNV over the slots) */
    uint32_t h = 2166136261u;
    for (unsigned k = 0; k < f->natt; ++k) {
        uint32_t v[4] = { f->apoint[k], f->akind[k], f->aname[k], f->aextra[k] };
        for (unsigned j = 0; j < 4; ++j) { h ^= v[j]; h *= 16777619u; h ^= h >> 15; }
    }
    return h;
}
static int fbo_memo_valid(const glc_fbo *f) {
    for (unsigned m = 0; m < GLC_MEMO; ++m) if (f->mlive[m]) return 1;
    return 0;
}
static void fbo_memo_clear(glc_fbo *f) { memset(f->mlive, 0, sizeof f->mlive); f->next = 0; f->nseen = 0; }
/* an image leaves a slot while configurations that used it may still be remembered */
static void fbo_seen(glc_fbo *f, uint8_t kind, uint32_t name) {
    if (!name || !fbo_memo_valid(f)) return;
    for (unsigned k = 0; k < f->nseen; ++k) if (f->skind[k] == kind && f->sname[k] == name) return;
    if (f->nseen >= GLC_SEEN) { fbo_memo_clear(f); return; }     /* too many to track: start over */
    f->skind[f->nseen] = kind; f->sname[f->nseen] = name; ++f->nseen;
}
/* name 0: forget every framebuffer (the caller could not tell which). Returns how many were forgotten. */
static uint32_t fbo_forget_attachment(uint8_t kind, uint32_t name) {
    uint32_t n = 0;
    for (int i = 0; i < GLC_FBO; ++i) {
        if (!g_fbo[i].live || !fbo_memo_valid(&g_fbo[i])) continue;
        if (!name || g_fbo[i].many || fbo_has(&g_fbo[i], kind, name)) { fbo_memo_clear(&g_fbo[i]); ++n; }
    }
    return n;
}
void isaac_glc_fbo_bind(uint32_t target, uint32_t name) {
    if (target == 0x8D40u) { g_fbo_draw = g_fbo_read = name; }         /* GL_FRAMEBUFFER */
    else if (target == 0x8CA9u) g_fbo_draw = name;                     /* GL_DRAW_FRAMEBUFFER */
    else if (target == 0x8CA8u) g_fbo_read = name;                     /* GL_READ_FRAMEBUFFER */
}
/* an attachment call on the bound framebuffer: kind 0 renderbuffer, 1 texture;
 * extra is the texture target and level (0 for a renderbuffer). Only the
 * configuration changes; the statuses remembered for other configurations
 * stay good, because no image changed. */
void isaac_glc_fbo_attach(uint32_t target, uint32_t attachment, uint8_t kind, uint32_t name, uint32_t extra) {
    uint32_t fb = fbo_bound(target);
    if (!fb) return;
    int i = fbo_find(fb, 1);
    if (i < 0) return;
    glc_fbo *f = &g_fbo[i];
    for (unsigned k = 0; k < f->natt; ++k) {
        if (f->apoint[k] != attachment) continue;
        if (f->akind[k] == kind && f->aname[k] == name && f->aextra[k] == extra) { ++g_att_same; return; }
        fbo_seen(f, f->akind[k], f->aname[k]);
        f->akind[k] = kind; f->aname[k] = name; f->aextra[k] = extra;
        ++g_att_change;
        return;
    }
    ++g_att_change;
    if (f->natt >= GLC_ATT) { f->many = 1; fbo_memo_clear(f); return; }   /* too many to track: never answered */
    f->apoint[f->natt] = attachment; f->akind[f->natt] = kind; f->aname[f->natt] = name; f->aextra[f->natt] = extra;
    ++f->natt;
}
void isaac_glc_fbo_delete(uint32_t name) {
    int i = fbo_find(name, 0);
    if (i >= 0) g_fbo[i].live = 0;
    if (g_fbo_draw == name) g_fbo_draw = 0;
    if (g_fbo_read == name) g_fbo_read = 0;
}
/* Round 118: the shape memo. Completeness does not depend on which objects
 * are attached, only on what they are: per attachment point, the format,
 * size and samples of a renderbuffer or the format and size of a texture
 * level, and whether depth and stencil are the one image. Every room builds
 * its backdrop into new textures of the sizes the last room had, and asks;
 * the answer GL gave for that shape is given again without the round trip
 * to the GPU process (5 ms of the frame a room appears in, perf-rooms.mjs).
 * Only a COMPLETE answer is remembered, only for level 0 of 2D textures
 * whose image this cache saw, and the shape is compared whole, not by a
 * hash. ISAAC_GL_FBO_SHAPE=0 asks GL as before. */
#define GLC_SHAPES 32
#define GLC_SHAPE_WORDS (GLC_ATT * 7u + 2u)
typedef struct { uint32_t n, w[GLC_SHAPE_WORDS]; } glc_shape;
static glc_shape g_shape[GLC_SHAPES];
static uint32_t g_shape_next, g_shape_live, g_shape_hit;
static int g_shape_mode = -1;
void isaac_glc_fbo_shape_mode(int on) { g_shape_mode = on; }
static int shape_on(void) {
    if (g_shape_mode < 0) { const char *e = getenv("ISAAC_GL_FBO_SHAPE"); g_shape_mode = (e && *e == '0') ? 0 : 1; }
    return g_shape_mode;
}
/* 1 and the shape, if everything attached is known */
static int fbo_shape(const glc_fbo *f, glc_shape *s) {
    uint32_t n = 0, dk = 2u, dn = 0u, sk = 2u, sn = 0u;
    if (f->many) return 0;
    for (unsigned k = 0; k < f->natt; ++k) {
        if (!f->aname[k]) continue;                              /* detached */
        uint32_t fmt, w, h, samples = 0u;
        if (f->akind[k] == 0) {
            int r = rb_find(f->aname[k]);
            if (r < 0) return 0;
            fmt = g_rb[r].fmt; w = g_rb[r].w; h = g_rb[r].h; samples = g_rb[r].samples;
        } else {
            const glc_texshape *t = texshape_get(f->aname[k]);
            if (!t || f->aextra[k] != (0x0DE1u << 8)) return 0;  /* level 0 of a 2D texture only */
            fmt = t->ifmt; w = t->w; h = t->h;
        }
        s->w[n++] = f->apoint[k]; s->w[n++] = f->akind[k]; s->w[n++] = f->aextra[k];
        s->w[n++] = fmt; s->w[n++] = w; s->w[n++] = h; s->w[n++] = samples;
        if (f->apoint[k] == 0x8D00u || f->apoint[k] == 0x821Au) { dk = f->akind[k]; dn = f->aname[k]; }   /* DEPTH, DEPTH_STENCIL */
        if (f->apoint[k] == 0x8D20u || f->apoint[k] == 0x821Au) { sk = f->akind[k]; sn = f->aname[k]; }   /* STENCIL */
    }
    if (!n) return 0;
    s->w[n++] = (uint32_t)(dk != 2u) | ((uint32_t)(sk != 2u) << 1);
    s->w[n++] = (dk != 2u && sk != 2u) ? (uint32_t)(dk == sk && dn == sn) : 0u;
    s->n = n;
    return 1;
}
static int shape_known(const glc_shape *s) {
    for (uint32_t i = 0; i < g_shape_live; ++i)
        if (g_shape[i].n == s->n && !memcmp(g_shape[i].w, s->w, s->n * sizeof s->w[0])) return 1;
    return 0;
}
int isaac_glc_fbo_status(uint32_t target, uint32_t *status) {
    uint32_t name = fbo_bound(target);
    if (!name) { *status = 0x8CD5u; ++g_fbo_hit; return 1; }     /* the default framebuffer: GL_FRAMEBUFFER_COMPLETE */
    int i = fbo_find(name, 0);
    if (i >= 0 && !g_fbo[i].many) {
        uint32_t sig = fbo_sig(&g_fbo[i]);
        for (unsigned m = 0; m < GLC_MEMO; ++m)
            if (g_fbo[i].mlive[m] && g_fbo[i].msig[m] == sig) { *status = g_fbo[i].mstatus[m]; ++g_fbo_hit; return 1; }
        glc_shape s;
        if (shape_on() && fbo_shape(&g_fbo[i], &s) && shape_known(&s)) {
            *status = 0x8CD5u;
            ++g_shape_hit;
            isaac_glc_fbo_set_status(target, 0x8CD5u);           /* and under the configuration of this framebuffer */
            return 1;
        }
    }
    ++g_fbo_miss;
    return 0;
}
void isaac_glc_fbo_set_status(uint32_t target, uint32_t status) {
    uint32_t name = fbo_bound(target);
    if (!name) return;
    int i = fbo_find(name, 1);
    if (i < 0 || g_fbo[i].many) return;
    glc_fbo *f = &g_fbo[i];
    uint32_t sig = fbo_sig(f);
    for (unsigned m = 0; m < GLC_MEMO; ++m)
        if (f->mlive[m] && f->msig[m] == sig) { f->mstatus[m] = status; return; }
    f->msig[f->next] = sig; f->mstatus[f->next] = status; f->mlive[f->next] = 1;   /* round robin */
    f->next = (uint8_t)((f->next + 1u) % GLC_MEMO);
    glc_shape s;
    if (status == 0x8CD5u && shape_on() && fbo_shape(f, &s) && !shape_known(&s)) {
        g_shape[g_shape_next] = s;                                                 /* round robin */
        g_shape_next = (g_shape_next + 1u) % GLC_SHAPES;
        if (g_shape_live < GLC_SHAPES) ++g_shape_live;
    }
}
uint32_t isaac_glc_fbo_shape_hits(void) { return g_shape_hit; }

/* ---- program locations --------------------------------------------------- */
#define GLC_LOC 4096
#define GLC_LOC_PTR 2048
#define GLC_NAME 48
typedef struct { uint32_t prog; uint8_t kind, live, len; char name[GLC_NAME]; int32_t loc; } glc_loc;
typedef struct { uint32_t prog; const char *ptr; uint8_t kind, live, len, rdata; char name[GLC_NAME]; int32_t loc; } glc_loc_ptr;
static glc_loc g_loc[GLC_LOC];
static glc_loc g_loc_scratch[GLC_LOC];    /* the rebuild buffer for a flush (not the wasm stack) */
static glc_loc_ptr g_loc_ptr[GLC_LOC_PTR]; /* L1 pointer-keyed cache (0-loop hit for .rdata strings) */
static uint32_t g_loc_gen = 1u;           /* bumped on every flush/reset for external attrib/sampler caches */
uint32_t isaac_glc_loc_gen(void) { return g_loc_gen; }
static inline uint32_t loc_ptr_slot(uint32_t prog, uint8_t kind, const char *name) {
    uint32_t p = (uint32_t)(uintptr_t)name;
    uint32_t h = (prog * 2654435761u) ^ (p >> 2) ^ (p << 7) ^ ((uint32_t)kind << 9);
    return (h ^ (h >> 11)) & (GLC_LOC_PTR - 1u);
}
static inline uint8_t loc_is_rdata(const char *name) {
    uintptr_t u = (uintptr_t)name;
    return (uint8_t)(u >= (uintptr_t)ISAAC_RDATA_VA && u < (uintptr_t)ISAAC_DATA_VA);
}
/* Byte-wise inline equality up to and including a[len] == '\0'; never reads
 * past the first mismatching byte of b and avoids a libc memcmp call. */
static inline int loc_eq_nul(const char *a, const char *b, uint8_t len) {
    for (uint32_t i = 0; i <= (uint32_t)len; ++i)
        if (a[i] != b[i]) return 0;
    return 1;
}
/* Single-pass FNV-1a hash + length (< GLC_NAME); returns -1 if NULL or too long. */
static inline int loc_hash_len(uint32_t prog, uint8_t kind, const char *name, uint32_t *h_out) {
    if (!name) return -1;
    uint32_t h = 2166136261u ^ prog ^ ((uint32_t)kind << 24);
    for (unsigned i = 0; i < GLC_NAME; ++i) {
        const uint8_t c = (uint8_t)name[i];
        if (!c) { *h_out = h & (GLC_LOC - 1u); return (int)i; }
        h ^= c;
        h *= 16777619u;
    }
    return -1;
}
int isaac_glc_loc_get(uint32_t prog, uint8_t kind, const char *name, int32_t *loc) {
    if (!name) { ++g_loc_miss; return 0; }
    glc_loc_ptr *pe = &g_loc_ptr[loc_ptr_slot(prog, kind, name)];
    if (pe->live && pe->prog == prog && pe->kind == kind && pe->ptr == name) {
        if (pe->rdata || loc_eq_nul(pe->name, name, pe->len)) {
            *loc = pe->loc; ++g_loc_hit; return 1;
        }
    }
    uint32_t h;
    const int len = loc_hash_len(prog, kind, name, &h);
    if (len < 0) { ++g_loc_miss; return 0; }
    for (uint32_t n = 0; n < GLC_LOC; ++n, h = (h + 1u) & (GLC_LOC - 1u)) {
        const glc_loc *e = &g_loc[h];
        if (!e->live) break;
        if (e->prog == prog && e->kind == kind && e->len == (uint8_t)len &&
            loc_eq_nul(e->name, name, (uint8_t)len)) {
            pe->live = 1; pe->prog = prog; pe->ptr = name; pe->kind = kind;
            pe->len = (uint8_t)len; pe->rdata = loc_is_rdata(name); pe->loc = e->loc;
            if (!pe->rdata) memcpy(pe->name, e->name, (size_t)len + 1u);
            *loc = e->loc; ++g_loc_hit; return 1;
        }
    }
    ++g_loc_miss;
    return 0;
}
void isaac_glc_loc_put(uint32_t prog, uint8_t kind, const char *name, int32_t loc) {
    uint32_t h;
    const int len = loc_hash_len(prog, kind, name, &h);
    if (len < 0) return;
    for (uint32_t n = 0; n < GLC_LOC; ++n, h = (h + 1u) & (GLC_LOC - 1u)) {
        glc_loc *e = &g_loc[h];
        if (!e->live || (e->prog == prog && e->kind == kind && e->len == (uint8_t)len &&
                         loc_eq_nul(e->name, name, (uint8_t)len))) {
            e->live = 1; e->prog = prog; e->kind = kind; e->len = (uint8_t)len; e->loc = loc;
            memcpy(e->name, name, (size_t)len + 1u);
            glc_loc_ptr *pe = &g_loc_ptr[loc_ptr_slot(prog, kind, name)];
            pe->live = 1; pe->prog = prog; pe->ptr = name; pe->kind = kind;
            pe->len = (uint8_t)len; pe->rdata = loc_is_rdata(name); pe->loc = loc;
            if (!pe->rdata) memcpy(pe->name, e->name, (size_t)len + 1u);
            return;
        }
    }
}
void isaac_glc_loc_flush(uint32_t prog) {           /* a link or a delete: every name of that program dies */
    unsigned n = 0;
    for (unsigned i = 0; i < GLC_LOC; ++i) if (g_loc[i].live && g_loc[i].prog != prog) g_loc_scratch[n++] = g_loc[i];
    memset(g_loc, 0, sizeof g_loc);
    for (unsigned i = 0; i < n; ++i) isaac_glc_loc_put(g_loc_scratch[i].prog, g_loc_scratch[i].kind, g_loc_scratch[i].name, g_loc_scratch[i].loc);
    memset(g_loc_ptr, 0, sizeof g_loc_ptr);         /* drop flushed & scratch pointers; repopulates on next get */
    ++g_loc_gen;
}

/* ---- census -------------------------------------------------------------- */
void isaac_glc_count_readpixels(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t fmt, uint32_t bpp) {
    ++g_readpixels;
    g_rp_bytes += (uint64_t)w * h * bpp;
    if ((uint64_t)w * h >= (uint64_t)g_rp_maxw * g_rp_maxh) { g_rp_maxw = w; g_rp_maxh = h; g_rp_fmt = fmt; g_rp_x = x; g_rp_y = y; }
}
void isaac_glc_report(void) {
    isaac_log("[isaac][gl] host cache: renderbuffer params %u answered / %u to GL, framebuffer status %u / %u "
              "(forgotten by %u attachment changes, %u storage changes, %u texture images, %u deletes; "
              "%u same-attachment and %u same-storage calls kept it), locations %u / %u; glReadPixels by the game: %u "
              "(largest %ux%u at %u,%u format 0x%x; %llu bytes in all)",
              g_rb_hit, g_rb_miss, g_fbo_hit, g_fbo_miss, g_att_change, g_sto_change, g_tex_forget, g_del_forget,
              g_att_same, g_sto_same, g_loc_hit, g_loc_miss, g_readpixels,
              g_rp_maxw, g_rp_maxh, g_rp_x, g_rp_y, g_rp_fmt, (unsigned long long)g_rp_bytes);
    if (g_shape_live)
        isaac_log("[isaac][gl] host cache: framebuffer status answered %u times from a shape GL had called complete (%u shapes; "
                  "ISAAC_GL_FBO_SHAPE=0 asks GL)", g_shape_hit, g_shape_live);
}
void isaac_glc_reset(void) {                        /* the selftest starts clean */
    memset(g_rb, 0, sizeof g_rb); g_rb_bound = 0;
    memset(g_fbo, 0, sizeof g_fbo); g_fbo_draw = g_fbo_read = 0;
    memset(g_loc, 0, sizeof g_loc);
    memset(g_loc_ptr, 0, sizeof g_loc_ptr);
    ++g_loc_gen;
    memset(g_tex_bound, 0, sizeof g_tex_bound); g_tex_unit = 0;
    g_rb_hit = g_rb_miss = g_fbo_hit = g_fbo_miss = g_loc_hit = g_loc_miss = g_readpixels = 0;
    g_att_same = g_att_change = g_sto_same = g_sto_change = g_tex_forget = g_del_forget = 0;
    memset(g_texshape, 0, sizeof g_texshape);
    if (g_tex_ifmt) memset(g_tex_ifmt, 0, (size_t)g_tex_ifmt_cap * sizeof *g_tex_ifmt);
    memset(g_shape, 0, sizeof g_shape); g_shape_next = g_shape_live = g_shape_hit = 0;
}
