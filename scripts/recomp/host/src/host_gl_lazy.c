/* host_gl_lazy.c -- a texture reaches the GPU when it is first used (round 97).
 *
 * The engine decodes and uploads nearly every sprite sheet and font page it has
 * at boot, and draws with few of them: at the title 566 of 575 live textures,
 * 235 of 258 MB, had never been bound for a draw; after a minute of play, 614
 * of 633 (239 of 308 MB). Four of the five largest are the CJK font pages
 * (a 4096x4096, 64 MB, never drawn in an English game). On a phone, texture
 * memory is the system's RAM.
 *
 * So a large RGBA upload is not forwarded. Its pixels are kept here, coded
 * small, and the texture gets its storage the first time it is used: bound
 * (glBindTexture), written (glTexSubImage2D), attached to a framebuffer, or
 * found bound at a draw (host_gl_webgl.c decides when; this file keeps the
 * bytes and gives them back exactly).
 *
 * The code: tokens of a LEB128 header, count << 1 | 1 for a repeat of one
 * value (the value after it), count << 1 for a literal run (count values
 * after it). A value is a whole pixel, or one byte where every pixel of the
 * texture is premultiplied gray (r == g == b == a: a white glyph page).
 * Round 97d replaced a u32 header per token: the dense CJK glyph pages are
 * short runs, and the boot's textures (256.8 MB of RGBA) code to 28.3 MB
 * instead of 35.1 (deflate would make 12.1, at about a second of boot CPU).
 * A texture whose code would be more than half its RGBA is uploaded as before.
 *
 * The pixels come back a band of rows at a time (4 MB, the GL transfer chunk
 * of round 60), decoded straight from the code: round 97 decoded a whole
 * texture into one buffer first, 64 MB at once for the largest glyph page,
 * and that peak was the host heap's. With it gone the wasm memory is 640 MiB
 * again (build_boot.py).
 *
 * Plain C (no GL here), so the selftest runs the codec and the table natively.
 * ISAAC_GL_LAZY_TEX=0 turns it off; ISAAC_GL_LAZY_MIN=<bytes> is the smallest
 * texture deferred (64 KB). */
#include "isaac_host.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define LAZY_TEXTURE_2D 0x0DE1u
#define LAZY_RGBA       0x1908u
#define LAZY_UBYTE      0x1401u

typedef struct {
    uint32_t target, level, ifmt, w, h, border, format, type;   /* the deferred glTexImage2D */
    uint32_t len;                                               /* bytes of code */
    uint32_t floor_gen;                                         /* R32: floor generation tag */
    uint32_t defer_seq;                                         /* R32: monotonic defer sequence */
    uint8_t gray;
    uint8_t *code;
} lazy_tex;

static lazy_tex **g_lazy;
static uint32_t g_lazy_cap;
static int g_lazy_mode = -1;
static uint32_t g_lazy_min;
static uint32_t g_lazy_pending, g_lazy_deferred, g_lazy_materialized, g_lazy_refused;
static uint64_t g_lazy_held, g_lazy_raw_pending, g_lazy_raw_materialized;

/* Release 32: idle-budgeted floor GPU texture drip state and guardrails. */
#define LAZY_DRIP_MAX_TEX_BYTES    (1u << 20)   /* skip large sheets/atlases (> 1 MiB RGBA) */
#define LAZY_DRIP_FLOOR_CAP_BYTES  (12u << 20)  /* <= 12 MiB decoded RGBA dripped per floor */
typedef int (*isaac_lazy_drip_exec_fn)(uint32_t name, double *elapsed_ms_out);
typedef double (*isaac_lazy_devmem_fn)(void);
static isaac_lazy_drip_exec_fn g_drip_exec_fn;
static isaac_lazy_devmem_fn    g_drip_devmem_fn;
static uint32_t g_cur_floor_gen;
static uint32_t g_defer_seq, g_settled_defer_seq;
static uint32_t g_drip_scan_pos, g_drip_exhausted_gen, g_drip_exhausted_seq;
static uint64_t g_floor_drip_bytes;
static uint32_t g_drip_count, g_drip_skipped_busy, g_drip_skipped_lowram;
static uint64_t g_drip_bytes;
static double   g_drip_ms;
static int      g_preload_tex_mode = -1;        /* 0 off, 1 force-on, 2 auto (devmem >= 8 GB) */
static double   g_devmem_gb = -2.0;             /* -2 unqueried, -1 unknown/desktop, >0 GB */

int isaac_lazy_tex_enabled(void) {
    if (g_lazy_mode < 0) {
        const char *e = getenv("ISAAC_GL_LAZY_TEX");
        const char *m = getenv("ISAAC_GL_LAZY_MIN");
        g_lazy_mode = (e && *e == '0') ? 0 : 1;
        g_lazy_min = (m && *m) ? (uint32_t)strtoul(m, NULL, 10) : 65536u;
    }
    return g_lazy_mode;
}

/* ---- the code ------------------------------------------------------------ */

static inline void put32(uint8_t *out, size_t at, uint32_t v) {
    memcpy(out + at, &v, 4);
}
static inline uint32_t get32(const uint8_t *in, size_t at) {
    uint32_t v;
    memcpy(&v, in + at, 4);
    return v;
}
static inline uint32_t pixel(const uint8_t *px, uint32_t i) { return get32(px, (size_t)i * 4u); }

/* 1 if every pixel is r == g == b == a */
int isaac_lazy_gray(const uint8_t *px, uint32_t npix) {
    for (uint32_t i = 0; i < npix; ++i) {
        uint32_t v;
        memcpy(&v, px + (size_t)i * 4u, 4);
        if (v != (v >> 24) * 0x01010101u) return 0;
    }
    return 1;
}

/* a token header: count << 1 | repeat, LEB128 (1 byte up to a count of 63, 2 up to 8191) */
static size_t put_head(uint8_t *out, size_t o, uint32_t count, uint32_t repeat) {
    uint32_t v = (count << 1) | repeat;
    size_t n = 0;
    do {
        uint8_t b = (uint8_t)(v & 0x7fu);
        v >>= 7;
        if (out) out[o + n] = (uint8_t)(b | (v ? 0x80u : 0u));
        ++n;
    } while (v);
    return n;
}
static int get_head(const uint8_t *code, size_t len, size_t *p, uint32_t *v) {
    uint32_t r = 0;
    for (unsigned k = 0; k < 5; ++k) {
        if (*p >= len) return 0;
        uint8_t b = code[(*p)++];
        if (k == 4 && b > 0x0fu) return 0;                    /* more than 32 bits */
        r |= (uint32_t)(b & 0x7fu) << (7 * k);
        if (!(b & 0x80u)) { *v = r; return 1; }
    }
    return 0;
}

/* The code of npix RGBA pixels into out (NULL: only its length), as long as
 * it is at most cap bytes: LAZY_OVER when it would be longer, with nothing
 * written past cap (a token is taken to need its longest header, 5 bytes,
 * so a code within 4 bytes of cap can be refused). Round 117: the upload
 * path codes into a buffer of half the RGBA in one pass; it measured the
 * code first and then wrote it, two passes over every sheet a room loads. */
#define LAZY_OVER ((size_t)-1)
static size_t lazy_encode_to(const uint8_t *px, uint32_t npix, int gray, uint8_t *out, size_t cap) {
    const uint32_t minrun = gray ? 3u : 2u, size = gray ? 1u : 4u, most = 0x7fffffffu;
    size_t o = 0;
    uint32_t i = 0, lit = 0, litlen = 0;
#define FLUSH() do { if (litlen) { \
        if (cap - o < 5u || (cap - o - 5u) / size < litlen) return LAZY_OVER; \
        o += put_head(out, o, litlen, 0u); \
        if (out) { \
            if (gray) { for (uint32_t k = 0; k < litlen; ++k) out[o + k] = px[(size_t)(lit + k) * 4u + 3u]; } \
            else { memcpy(out + o, px + (size_t)lit * 4u, (size_t)litlen * 4u); } \
        } \
        o += (size_t)litlen * size; litlen = 0; } } while (0)
    while (i < npix) {
        uint32_t v = pixel(px, i), r = 1;
        while (i + r < npix && r < most && pixel(px, i + r) == v) ++r;
        if (r >= minrun) {
            FLUSH();
            if (cap - o < 5u + size) return LAZY_OVER;
            o += put_head(out, o, r, 1u);
            if (out) { if (gray) out[o] = (uint8_t)(v >> 24); else put32(out, o, v); }
            o += size;
            i += r;
            lit = i;
        } else {
            if (!litlen) lit = i;
            litlen += r;
            i += r;
            if (litlen >= most - 8u) FLUSH();
        }
    }
    FLUSH();
#undef FLUSH
    return o;
}
size_t isaac_lazy_encode(const uint8_t *px, uint32_t npix, int gray, uint8_t *out) {
    return lazy_encode_to(px, npix, gray, out, (size_t)-1);
}
/* the same into at most cap bytes of out: (size_t)-1 if the code would not fit */
size_t isaac_lazy_encode_cap(const uint8_t *px, uint32_t npix, int gray, uint8_t *out, size_t cap) {
    return lazy_encode_to(px, npix, gray, out, cap);
}

/* The next npix pixels of a code, from where the cursor stands (a zeroed
 * cursor: the start). 0 if the code is malformed or ends first; a literal
 * run is checked whole when its header is read, so a bad code never reads
 * past its end, and nothing is written past npix pixels. */
int isaac_lazy_decode_next(const uint8_t *code, size_t len, int gray, isaac_lazy_cursor *c,
                           uint8_t *px, uint32_t npix) {
    const uint32_t size = gray ? 1u : 4u;
    uint32_t i = 0;
    while (i < npix) {
        if (!c->left) {
            uint32_t h;
            if (!get_head(code, len, &c->p, &h) || !(h >> 1)) return 0;
            c->left = h >> 1;
            c->repeat = (uint8_t)(h & 1u);
            if (c->repeat) {
                if (len - c->p < size) return 0;
                c->value = gray ? 0x01010101u * code[c->p] : get32(code, c->p);
                c->p += size;
            } else if ((len - c->p) / size < c->left) {
                return 0;
            }
        }
        uint32_t n = c->left < npix - i ? c->left : npix - i;
        if (c->repeat) {
            uint8_t *dst = px + (size_t)i * 4u;
            if (c->value == 0u) memset(dst, 0, (size_t)n * 4u);
            else {
                uint32_t v = c->value;
                for (uint32_t k = 0; k < n; ++k) memcpy(dst + (size_t)k * 4u, &v, 4);
            }
        } else {
            if (gray) {
                uint8_t *dst = px + (size_t)i * 4u;
                const uint8_t *src = code + c->p;
                for (uint32_t k = 0; k < n; ++k) {
                    uint32_t v = (uint32_t)src[k] * 0x01010101u;
                    memcpy(dst + (size_t)k * 4u, &v, 4);
                }
            } else {
                memcpy(px + (size_t)i * 4u, code + c->p, (size_t)n * 4u);
            }
            c->p += (size_t)n * size;
        }
        c->left -= n;
        i += n;
    }
    return 1;
}

/* The pixels back. 0 if the code does not describe exactly npix pixels. */
int isaac_lazy_decode(const uint8_t *code, size_t len, int gray, uint8_t *px, uint32_t npix) {
    isaac_lazy_cursor c = {0};
    return isaac_lazy_decode_next(code, len, gray, &c, px, npix) && !c.left && c.p == len;
}

/* rows per upload band: the GL transfer chunk of round 60 (a test may shrink it;
 * Release 35 + 39: 512 KiB under ISAAC_LOW_RAM>=2, 1 MiB under ISAAC_LOW_RAM=1,
 * 4 MiB on desktop). */
#define LAZY_BAND_DEFAULT (4u << 20)
#define LAZY_BAND_LOW_RAM (1u << 20)
#define LAZY_BAND_ULTRA_LOW_RAM (512u << 10)
#define LAZY_EXACT_PASS_BYTES (4u << 20)
static uint32_t g_lazy_band = LAZY_BAND_DEFAULT;
static uint32_t g_lazy_band_override;
static int g_lazy_low_ram = -1;
static uint8_t *g_lazy_scratch;
static size_t g_lazy_scratch_cap;
static int g_lazy_scratch_busy, g_lazy_scratch_drop;

void isaac_lazy_scratch_reset(void) {
    if (g_lazy_scratch_busy) { g_lazy_scratch_drop = 1; return; }
    free(g_lazy_scratch);
    g_lazy_scratch = NULL;
    g_lazy_scratch_cap = 0;
    g_lazy_scratch_drop = 0;
}
void isaac_lazy_set_band(uint32_t bytes) {
    isaac_lazy_scratch_reset();
    g_lazy_band_override = bytes;
    g_lazy_band = bytes ? bytes : LAZY_BAND_DEFAULT;
}
static uint32_t lazy_band_bytes(void) {
    if (g_lazy_band_override) return g_lazy_band_override;
    if (g_lazy_low_ram < 0) {
        const char *e = getenv("ISAAC_LOW_RAM");
        int v = (e && *e) ? atoi(e) : 0;
        g_lazy_low_ram = v > 0 ? v : 0;
    }
    if (g_lazy_low_ram >= 2) return LAZY_BAND_ULTRA_LOW_RAM;
    return g_lazy_low_ram >= 1 ? LAZY_BAND_LOW_RAM : g_lazy_band;
}

/* ---- the table ----------------------------------------------------------- */

static lazy_tex *lazy_get(uint32_t name) { return name < g_lazy_cap ? g_lazy[name] : NULL; }

int isaac_lazy_tex_pending(uint32_t name) { return lazy_get(name) != NULL; }

static lazy_tex *lazy_take(uint32_t name) {
    lazy_tex *t = lazy_get(name);
    if (!t) return NULL;
    g_lazy[name] = NULL;
    --g_lazy_pending;
    g_lazy_held -= t->len;
    g_lazy_raw_pending -= (uint64_t)t->w * t->h * 4u;
    return t;
}
void isaac_lazy_tex_drop(uint32_t name) {
    lazy_tex *t = lazy_take(name);
    if (!t) return;
    free(t->code);
    free(t);
}

/* Keep the upload instead of making it: 1 if kept (the caller forwards nothing). */
int isaac_lazy_tex_defer(uint32_t name, uint32_t target, uint32_t level, uint32_t ifmt, uint32_t w, uint32_t h,
                         uint32_t border, uint32_t format, uint32_t type, const uint8_t *px) {
    if (!isaac_lazy_tex_enabled() || !name || !px || target != LAZY_TEXTURE_2D || level || border ||
        format != LAZY_RGBA || type != LAZY_UBYTE || !w || !h || (uint64_t)w * h > 0x10000000u)
        return 0;
    uint32_t npix = w * h;
    uint64_t raw = (uint64_t)npix * 4u;
    if (raw < g_lazy_min) return 0;
    int gray = isaac_lazy_gray(px, npix);
    /* Release 35: for large textures (> 4 MiB RGBA, e.g. 4096x4096 CJK glyph
     * pages = 64 MiB), avoid allocating a 32 MiB temporary buffer while the
     * guest still holds the RGBA pixels. Measure exact length first (zero
     * allocation), then allocate exact bytes (~5-8 MiB instead of 32 MiB). */
    const size_t half = (size_t)(raw / 2u);
    uint8_t *code = NULL;
    size_t len = 0u;
    if (raw > LAZY_EXACT_PASS_BYTES) {
        len = lazy_encode_to(px, npix, gray, NULL, half);
        if (len == LAZY_OVER) { ++g_lazy_refused; return 0; }
        code = (uint8_t *)malloc(len ? len : 1u);
        if (!code) return 0;
        if (lazy_encode_to(px, npix, gray, code, (size_t)-1) != len) {
            free(code);
            return 0;
        }
    } else {
        code = (uint8_t *)malloc(half);
        if (!code) return 0;
        len = lazy_encode_to(px, npix, gray, code, half);
        if (len == LAZY_OVER) { free(code); ++g_lazy_refused; return 0; }
        { uint8_t *fit = (uint8_t *)realloc(code, len ? len : 1u); if (fit) code = fit; }
    }
    if (name >= g_lazy_cap) {
        uint32_t cap = g_lazy_cap ? g_lazy_cap : 1024u;
        while (cap <= name) cap *= 2u;
        lazy_tex **grown = (lazy_tex **)realloc(g_lazy, (size_t)cap * sizeof *grown);
        if (!grown) { free(code); return 0; }
        memset(grown + g_lazy_cap, 0, (size_t)(cap - g_lazy_cap) * sizeof *grown);
        g_lazy = grown; g_lazy_cap = cap;
    }
    lazy_tex *t = (lazy_tex *)calloc(1, sizeof *t);
    if (!t) { free(code); return 0; }
    isaac_lazy_tex_drop(name);
    t->target = target; t->level = level; t->ifmt = ifmt; t->w = w; t->h = h;
    t->border = border; t->format = format; t->type = type;
    t->len = (uint32_t)len; t->gray = (uint8_t)gray; t->code = code;
    t->floor_gen = g_cur_floor_gen;
    t->defer_seq = ++g_defer_seq;
    g_lazy[name] = t;
    ++g_lazy_pending; ++g_lazy_deferred;
    g_lazy_held += len; g_lazy_raw_pending += raw;
    if (g_lazy_deferred == 1)
        isaac_log("[isaac][gl] textures reach the GPU when first used (%u bytes and up; ISAAC_GL_LAZY_TEX=0 uploads at once)", g_lazy_min);
    return 1;
}

/* Give a kept texture its pixels: the upload is made through `up` (the texture
 * must be bound where `up` uploads), then the copy is freed. 1 if it was kept.
 * A texture larger than a band is allocated first, then filled band by band
 * from one band-sized buffer, decoded straight from the code. */
int isaac_lazy_tex_materialize(uint32_t name, isaac_lazy_upload_fn up) {
    /* A callback may materialize another texture or redefine this name. */
    lazy_tex *t = lazy_take(name);
    if (!t) return 0;
    uint32_t band = lazy_band_bytes(), row = t->w * 4u, rows = band / row;
    if (!rows) rows = 1;
    if (rows > t->h) rows = t->h;
    const size_t bytes = (size_t)rows * row;
    const int shared = !g_lazy_scratch_busy && bytes <= band;
    if (shared && bytes > g_lazy_scratch_cap) {
        /* No data to preserve. Release the old band before growing. */
        isaac_lazy_scratch_reset();
        g_lazy_scratch = (uint8_t *)malloc(bytes);
        if (g_lazy_scratch) g_lazy_scratch_cap = bytes;
    }
    uint8_t *px = shared ? g_lazy_scratch : (uint8_t *)malloc(bytes);
    if (!px) {
        isaac_log("[isaac][gl] texture %u (%ux%u): no memory to give it its pixels; it stays empty", name, t->w, t->h);
        free(t->code);
        free(t);
        return 1;
    }
    if (shared) g_lazy_scratch_busy = 1;
    isaac_lazy_cursor c = {0};
    int ok = 1;
    if (rows < t->h) up(t->target, t->level, t->ifmt, t->w, t->h, t->border, t->format, t->type, 0, 0, NULL);
    for (uint32_t y = 0; y < t->h; y += rows) {
        uint32_t n = t->h - y < rows ? t->h - y : rows;
        if (ok && !isaac_lazy_decode_next(t->code, t->len, t->gray, &c, px, n * t->w)) ok = 0;
        if (!ok) memset(px, 0, (size_t)n * row);
        up(t->target, t->level, t->ifmt, t->w, t->h, t->border, t->format, t->type, y, n, px);
    }
    if (!ok || c.left || c.p != t->len)
        isaac_log("[isaac][gl] texture %u (%ux%u): its kept pixels do not decode", name, t->w, t->h);
    if (shared) {
        g_lazy_scratch_busy = 0;
        if (g_lazy_scratch_drop) isaac_lazy_scratch_reset();
    } else free(px);
    ++g_lazy_materialized;
    g_lazy_raw_materialized += (uint64_t)t->w * t->h * 4u;
    free(t->code);
    free(t);
    return 1;
}

void isaac_lazy_tex_stats(uint32_t *pending, uint32_t *deferred, uint32_t *materialized, uint32_t *refused,
                          uint64_t *held, uint64_t *raw_pending) {
    if (pending) *pending = g_lazy_pending;
    if (deferred) *deferred = g_lazy_deferred;
    if (materialized) *materialized = g_lazy_materialized;
    if (refused) *refused = g_lazy_refused;
    if (held) *held = g_lazy_held;
    if (raw_pending) *raw_pending = g_lazy_raw_pending;
}

void isaac_lazy_tex_report(void) {
    if (!g_lazy_deferred) return;
    isaac_log("[isaac][gl] lazy textures: %u kept, %u given their pixels on first use (%.1f MB), %u still kept: "
              "%.1f MB of RGBA held in %.1f MB; %u uploaded at once (code over half)",
              g_lazy_deferred, g_lazy_materialized, g_lazy_raw_materialized / 1048576.0, g_lazy_pending,
              g_lazy_raw_pending / 1048576.0, g_lazy_held / 1048576.0, g_lazy_refused);
    if (g_drip_count || g_drip_skipped_busy || g_drip_skipped_lowram)
        isaac_log("[isaac][gl] idle texture drip (floor %u): %u dripped (%.1f MB in %.1f ms), "
                  "skipped busy %u, skipped lowram %u",
                  g_cur_floor_gen, g_drip_count, g_drip_bytes / 1048576.0, g_drip_ms,
                  g_drip_skipped_busy, g_drip_skipped_lowram);
}

/* ---- Release 32: idle-budgeted floor GPU texture drip -------------------- */

static int preload_tex_mode(void) {
    if (g_preload_tex_mode < 0) {
        const char *e = getenv("ISAAC_PRELOAD_TEX");
        if (e && *e == '0') g_preload_tex_mode = 0;
        else if (e && *e == '1') g_preload_tex_mode = 1;
        else g_preload_tex_mode = 2;
    }
    return g_preload_tex_mode;
}

static void lazy_noop_upload(uint32_t target, uint32_t level, uint32_t ifmt, uint32_t w, uint32_t h,
                             uint32_t border, uint32_t format, uint32_t type,
                             uint32_t y, uint32_t rows, const uint8_t *px) {
    (void)target; (void)level; (void)ifmt; (void)w; (void)h;
    (void)border; (void)format; (void)type; (void)y; (void)rows; (void)px;
}

void isaac_gl_lazy_set_drip_hooks(isaac_lazy_drip_exec_fn exec_fn, isaac_lazy_devmem_fn devmem_fn) {
    g_drip_exec_fn = exec_fn;
    g_drip_devmem_fn = devmem_fn;
    g_devmem_gb = -2.0;
}

void isaac_gl_lazy_set_settled(void) {
    g_settled_defer_seq = g_defer_seq;
}

void isaac_gl_lazy_drip_reset(void) {
    isaac_lazy_scratch_reset();
    g_cur_floor_gen = 0u;
    g_settled_defer_seq = g_defer_seq;
    g_drip_scan_pos = 0u;
    g_drip_exhausted_gen = 0u;
    g_drip_exhausted_seq = 0u;
    g_floor_drip_bytes = 0u;
    g_drip_count = 0u;
    g_drip_skipped_busy = 0u;
    g_drip_skipped_lowram = 0u;
    g_drip_bytes = 0u;
    g_drip_ms = 0.0;
    g_preload_tex_mode = -1;
    g_devmem_gb = -2.0;
    g_lazy_low_ram = -1;
}

void isaac_gl_lazy_on_floor(uint32_t floor_gen) {
    if (floor_gen == g_cur_floor_gen) return;
    if (g_lazy_low_ram >= 1) isaac_lazy_scratch_reset();
    uint32_t prev_gen = g_cur_floor_gen;
    g_cur_floor_gen = floor_gen;
    g_floor_drip_bytes = 0u;
    g_drip_scan_pos = 0u;
    g_drip_exhausted_gen = 0u;
    /* Textures deferred during this frame's Level::Init (before isaac_preload_tick
     * observed the floor transition) belong to the new floor: promote them. */
    if (floor_gen > 0u && g_lazy_pending && g_defer_seq > g_settled_defer_seq) {
        for (uint32_t i = 0u; i < g_lazy_cap; ++i) {
            lazy_tex *t = g_lazy[i];
            if (t && t->floor_gen == prev_gen && t->defer_seq > g_settled_defer_seq)
                t->floor_gen = floor_gen;
        }
    }
}

/* Pick the next pending texture eligible for idle drip:
 * ONLY non-gray textures belonging to the current floor_gen (<= 1 MiB RGBA).
 * Unrelated boot-loaded sprite sheets (floor_gen == 0), earlier floors, and
 * white/CJK glyph pages (t->gray != 0) are never dripped.
 * Always enforces g_floor_drip_bytes + raw <= LAZY_DRIP_FLOOR_CAP_BYTES (12 MiB). */
static uint32_t lazy_drip_pick(uint64_t *raw_out, int advance) {
    if (!g_lazy_pending || !g_lazy_cap || !g_cur_floor_gen) return 0u;
    if (g_floor_drip_bytes >= LAZY_DRIP_FLOOR_CAP_BYTES) return 0u;
    const uint64_t room = LAZY_DRIP_FLOOR_CAP_BYTES - g_floor_drip_bytes;
    const uint32_t start = g_drip_scan_pos < g_lazy_cap ? g_drip_scan_pos : 0u;

    for (uint32_t step = 0u; step < g_lazy_cap; ++step) {
        uint32_t name = start + step;
        if (name >= g_lazy_cap) name -= g_lazy_cap;
        const lazy_tex *t = g_lazy[name];
        if (!t || t->floor_gen != g_cur_floor_gen || t->gray) continue;
        const uint64_t raw = (uint64_t)t->w * (uint64_t)t->h * 4u;
        if (raw > LAZY_DRIP_MAX_TEX_BYTES || raw > room) continue;
        if (advance) g_drip_scan_pos = (name + 1u) % g_lazy_cap;
        if (raw_out) *raw_out = raw;
        return name;
    }
    return 0u;
}

int isaac_gl_lazy_drip(double frame_budget_remaining_ms) {
    if (!isaac_lazy_tex_enabled()) return 0;
    const int mode = preload_tex_mode();
    if (mode == 0) return 0;
    if (!g_lazy_pending || !g_cur_floor_gen) return 0;
    if (g_floor_drip_bytes >= LAZY_DRIP_FLOOR_CAP_BYTES) return 0;
    if (g_drip_exhausted_gen == g_cur_floor_gen && g_drip_exhausted_seq == g_defer_seq) return 0;

    if (mode == 2) {
        if (g_devmem_gb < -1.5)
            g_devmem_gb = g_drip_devmem_fn ? g_drip_devmem_fn() : -1.0;
        if (g_devmem_gb > 0.0 && g_devmem_gb < 8.0) {
            isaac_lazy_scratch_reset();
            if (!lazy_drip_pick(NULL, 0)) {
                g_drip_exhausted_gen = g_cur_floor_gen;
                g_drip_exhausted_seq = g_defer_seq;
                return 0;
            }
            ++g_drip_skipped_lowram;
            return 0;
        }
    }

    if (frame_budget_remaining_ms <= 0.0) {
        if (!lazy_drip_pick(NULL, 0)) {
            g_drip_exhausted_gen = g_cur_floor_gen;
            g_drip_exhausted_seq = g_defer_seq;
            return 0;
        }
        ++g_drip_skipped_busy;
        return 0;
    }

    uint64_t raw = 0u;
    uint32_t name = lazy_drip_pick(&raw, 1);
    if (!name) {
        g_drip_exhausted_gen = g_cur_floor_gen;
        g_drip_exhausted_seq = g_defer_seq;
        return 0;
    }

    double elapsed = 0.0;
    int ok = g_drip_exec_fn ? g_drip_exec_fn(name, &elapsed)
                            : isaac_lazy_tex_materialize(name, lazy_noop_upload);
    if (!ok) return 0;
    ++g_drip_count;
    g_drip_bytes += raw;
    g_floor_drip_bytes += raw;
    g_drip_ms += elapsed;
    return 1;
}

void isaac_gl_lazy_drip_stats(isaac_lazy_drip_stats *out) {
    if (!out) return;
    out->floor_gen = g_cur_floor_gen;
    out->drip_count = g_drip_count;
    out->drip_skipped_busy = g_drip_skipped_busy;
    out->drip_skipped_lowram = g_drip_skipped_lowram;
    out->drip_bytes = g_drip_bytes;
    out->drip_ms = g_drip_ms;
}
