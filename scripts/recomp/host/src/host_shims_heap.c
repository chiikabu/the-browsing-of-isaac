/* host_shims_heap.c -- the guest allocator, and the heap high-water meter.
 *
 * WHY THIS CANNOT BE `PROVIDED` BY musl.
 *
 * The obvious move is to forward the guest's malloc/free onto the host's, and
 * before the address-space split that is what the shim table said. It is now
 * wrong, and wrong in the most dangerous direction: emscripten's malloc returns
 * pointers ABOVE the guard (measured: 0x1010d3e8), because host static data and
 * the host heap live at 0x10000000+. Handing one of those to the guest invites
 * it to write, with full rights, directly into the runtime's own memory --
 * the dispatch table, CpuState, everything the guard exists to protect.
 *
 * So the guest gets its own arena inside the guest range, and the host's
 * allocator is never exposed to it. That is a consequence of the layout, not a
 * preference.
 *
 * THE METER.
 *
 * The guard currently reserves 192 MiB of guest heap. The static analysis in
 * heap_bound.py brackets the real requirement between a measured floor of
 * 64 MiB (the largest single texture decode, which must be contiguous) and a
 * measured ceiling of 262 MiB (every PNG resident as a client RGBA copy), and
 * says honestly that where the peak sits in that band is not decidable from the
 * image. This file closes that gap: it records the high-water mark, so the
 * first integration run that reaches gameplay produces the number for free and
 * the guard can be moved once, on evidence.
 *
 * Allocator shape: boundary tags with segregated explicit free lists and
 * immediate two-way coalescing (see the block layout below). Round 12d
 * replaced the original first-fit walk after V8's profiler put 95% of a
 * 470 s boot inside it: 527 k mallocs, each walking every block from the
 * arena start. The meter stayed; its answer (peak 91 MiB of 192) is what
 * sized this one.
 */

#include "isaac_host.h"
#include "shim_decls.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HDR_BYTES   8u          /* {size, flags} */
#define FTR_BYTES   4u          /* size | used, the block's last dword */
#define ALIGN       8u
#define FLAG_USED   1u
#define FLAG_LAZY   2u          /* block holds a recorded lazy sound buffer */
#define FLAG_TCACHE 4u          /* free header only: cached, footer stays USED */
/* The KAGE fast allocator tags USED headers with the original charge in
 * the upper 30 bits. CRT malloc (including inlined KAGE) leaves them zero. */
#define KAGE_SHIFT 2u
#define MIN_BLOCK   24u         /* header + two free-list links + footer */
#define NBINS       84u
#define TCACHE_BINS 48u         /* exact 8-byte classes 24..400 B (payload <= 388 B) */
#define TCACHE_MAX_SMALL 64u    /* ci < 20 (24..176 B) */
#define TCACHE_MAX_MED   16u    /* 20 <= ci < 48 (184..400 B); total <= ~260 KB */

/* Block layout at block VA b (size is a multiple of 8, >= MIN_BLOCK):
 *   [b+0]       total block size including header and footer
 *   [b+4]       flags (bit 0 = in use)
 *   [b+8]       payload (used block) | free-list prev link (free block)
 *   [b+12]                          | free-list next link (free block)
 *   [b+size-4]  footer: size | (bit 0 = in use), so the block BEFORE a
 *               freed one is found in O(1) for backward coalescing.
 * Payload starts at b + HDR_BYTES, 8-byte aligned.
 *
 * Free blocks live on doubly-linked lists segregated by size class
 * (g_bin): exact 8-byte classes below 512 bytes, then one class per power
 * of two. malloc looks in the class of the request (first fit within it,
 * since a power-of-two class holds smaller blocks too) and otherwise takes
 * the head of the first non-empty larger class, where every block fits.
 * free coalesces both ways immediately, so no two free blocks are ever
 * adjacent. Nothing touches a used block, which is what round 12d needed:
 * the first-fit walk from the arena start cost 95% of a 470 s boot
 * (527 k mallocs, each walking every block before the first fit). */

static uint32_t g_arena_lo, g_arena_hi;
static uint32_t g_heap_top;   /* round 51: the highest block end ever handed out -- the arena pages the game has touched */
static int g_inited;
static uint32_t g_bin[NBINS];
static uint64_t g_bin_mask[2]; /* non-empty bin bitmask for O(1) larger-class lookup */
static uint32_t g_tc_head[TCACHE_BINS];
static uint16_t g_tc_len[TCACHE_BINS];
static uint32_t g_tc_total;    /* total blocks currently parked in tcache */

static struct {
    uint64_t live, peak, total_alloced;
    uint32_t largest_single, allocs, frees, reallocs, failures;
    uint32_t peak_at_alloc;      /* which allocation number hit the peak */
    uint32_t corrupt;            /* frees refused because the header was bad */
} g_stat;

/* ---- overflow segments (round 101) ----------------------------------------
 *
 * The arena is 384 MiB and the boot alone takes about 343 of it: the sound
 * catalogue's PCM buffers are allocated up front (1,538 of them, 262 MB, most
 * never written -- but address space in the arena all the same), then the
 * textures and animations of the menus. That left some 40 MiB for a run.
 * Measured by walking the floors (drive_stress.mjs phases=stages, heap=20):
 * 359 MB live in the first room, 393 MB by the 37th floor, 6 MB free in 788
 * pieces after it. Past that, malloc returned NULL, and the game does not
 * check: the next write went to a null pointer plus an offset, which is the
 * "memory access out of bounds" of a late run, or to nothing much and a wrong
 * frame. A mod's Lua heap comes out of the same arena (isaac_lua_alloc), so a
 * mod with a few tens of megabytes of tables got there in the first room.
 *
 * Making the arena larger moves the host base and the initial memory with it,
 * which is resident bytes on every phone that opens the page (rounds 66-69
 * and release 17 went the other way on purpose). So the arena stays, and when
 * it is full the allocator takes a segment from the host heap -- which grows
 * the wasm memory only then, on the machines whose run needs it. The blocks of
 * a segment are on the same free lists as the arena's; a block never coalesces
 * across the end of the region it lies in, and isaac_is_guest_va knows the
 * segments (isaac_host.h). A segment is never given back. */
/* Release 35: 16 MiB overflow segments (was 64 MiB) so heavy mods / late runs
 * grow smoothly on low-RAM mobile without 64 MiB overshoot jumps.
 * Release 39 (#41): 8 MiB overflow segments under ISAAC_LOW_RAM >= 2 (<= 2 GB). */
#define OVF_SEG_BYTES           (16u << 20)
#define OVF_SEG_BYTES_LOW_RAM2  (8u << 20)
#define OVF_REQUEST_MAX 0x40000000u          /* one request: 1 GiB, far past anything the game asks for */
_Static_assert(OVF_REQUEST_MAX - HDR_BYTES - FTR_BYTES <= (UINT32_MAX >> KAGE_SHIFT),
               "KAGE charge fits the live block header");
static uint64_t g_ovf_bytes;
uint32_t isaac_heap_resolve_ovf_seg_bytes(const char *low_ram_env) {
    unsigned long lr = (low_ram_env && *low_ram_env) ? strtoul(low_ram_env, NULL, 10) : 0ul;
    return lr >= 2ul ? OVF_SEG_BYTES_LOW_RAM2 : OVF_SEG_BYTES;
}
uint32_t isaac_heap_ovf_seg_bytes(void) {
    return isaac_heap_resolve_ovf_seg_bytes(getenv("ISAAC_LOW_RAM"));
}

static uint32_t blk_size(uint32_t b) { return isaac_r32(b) & ~(ALIGN - 1u); }
static int      blk_used(uint32_t b) {
    /* Non-live headers are either zero or exactly FLAG_TCACHE. A KAGE
     * charge can overlap that bit only while FLAG_USED is set. */
    return (isaac_r32(b + 4) & (FLAG_USED | FLAG_TCACHE)) != 0u;
}
static void     blk_set(uint32_t b, uint32_t size, int used) {
    isaac_w32(b, size);
    isaac_w32(b + 4, used ? FLAG_USED : 0u);
    isaac_w32(b + size - FTR_BYTES, size | (used ? FLAG_USED : 0u));
}

static unsigned bin_index(uint32_t size) {
    if (size < 512u) return (size - MIN_BLOCK) / ALIGN;         /* 24..504 -> 0..60 */
    unsigned k = 31u - (unsigned)__builtin_clz(size);          /* 512 -> 9 */
    unsigned i = 61u + (k - 9u);
    return i < NBINS ? i : NBINS - 1u;
}

static void bin_insert(uint32_t b, uint32_t size) {
    unsigned i = bin_index(size);
    uint32_t head = g_bin[i];
    isaac_w32(b + 8, 0);
    isaac_w32(b + 12, head);
    if (head) isaac_w32(head + 8, b);
    g_bin[i] = b;
    g_bin_mask[i >> 6] |= 1ULL << (i & 63u);
}

static void bin_unlink(uint32_t b, uint32_t size) {
    uint32_t prev = isaac_r32(b + 8), next = isaac_r32(b + 12);
    if (prev) isaac_w32(prev + 12, next);
    else {
        unsigned i = bin_index(size);
        g_bin[i] = next;
        if (!next) g_bin_mask[i >> 6] &= ~(1ULL << (i & 63u));
    }
    if (next) isaac_w32(next + 8, prev);
}

/* First non-empty bin strictly above i0, in O(1) via ctzll. */
static inline uint32_t bin_find_larger(unsigned i0) {
    unsigned start = i0 + 1u;
    if (start < 64u) {
        uint64_t m = g_bin_mask[0] & (~0ULL << start);
        if (m) return g_bin[(unsigned)__builtin_ctzll(m)];
        m = g_bin_mask[1];
        if (m) return g_bin[64u + (unsigned)__builtin_ctzll(m)];
        return 0u;
    }
    if (start < NBINS) {
        uint64_t m = g_bin_mask[1] & (~0ULL << (start - 64u));
        if (m) return g_bin[64u + (unsigned)__builtin_ctzll(m)];
    }
    return 0u;
}

/* The region a block lies in: the arena, or one overflow segment. */
static int heap_region(uint32_t b, uint32_t *lo, uint32_t *hi) {
    if (b >= g_arena_lo && b < g_arena_hi) { *lo = g_arena_lo; *hi = g_arena_hi; return 1; }
    const uint32_t *seg = isaac_overflow_region(b);
    if (!seg) return 0;
    *lo = seg[0];
    *hi = seg[0] + seg[1];
    return 1;
}

/* One more segment, big enough for a block of `need` bytes. ISAAC_HEAP_OVERFLOW=0
 * turns this off (the arena alone, as before round 101). */
static int heap_grow(uint32_t need) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("ISAAC_HEAP_OVERFLOW"); on = !(e && *e == '0'); }
    if (!on || g_isaac_ovf_n >= ISAAC_OVF_MAX) return 0;
    uint32_t size = isaac_heap_ovf_seg_bytes();
    if (need > size) size = (need + 0xFFFFFu) & ~0xFFFFFu;
    void *m = malloc((size_t)size + ALIGN);
    if (!m && size > need) {                  /* the host cannot spare a whole segment: just this block */
        size = (need + 0xFFFFu) & ~0xFFFFu;
        m = malloc((size_t)size + ALIGN);
    }
    if (!m) return 0;
    const uint32_t lo = (isaac_va(m) + (ALIGN - 1u)) & ~(ALIGN - 1u);
    if (lo < ISAAC_HOST_BASE_VA || (uint64_t)lo + size > 0xFFFF0000ull) { free(m); return 0; }
    g_isaac_ovf[g_isaac_ovf_n][0] = lo;
    g_isaac_ovf[g_isaac_ovf_n][1] = size;
    ++g_isaac_ovf_n;
    g_ovf_bytes += size;
    blk_set(lo, size, 0);
    bin_insert(lo, size);
    isaac_log("[isaac][heap] the %u MiB arena is full (%llu bytes live): overflow segment %u, "
              "%u MiB at 0x%08x from the host heap (%llu MiB of overflow in all)",
              ISAAC_HEAP_SIZE >> 20, (unsigned long long)g_stat.live, g_isaac_ovf_n,
              size >> 20, lo, (unsigned long long)(g_ovf_bytes >> 20));
    return 1;
}

static void tcache_flush(void) {
    if (!g_tc_total) return;
    for (unsigned ci = 0; ci < TCACHE_BINS; ++ci) {
        uint32_t b = g_tc_head[ci];
        g_tc_head[ci] = 0u;
        g_tc_len[ci] = 0u;
        while (b) {
            uint32_t next_tc = isaac_r32(b + 8);
            uint32_t sz = blk_size(b);
            uint32_t r_lo = 0, r_hi = 0;
            if (heap_region(b, &r_lo, &r_hi)) {
                isaac_w32(b + 4, 0u);
                uint32_t nxt = b + sz;
                if (nxt < r_hi && !blk_used(nxt)) {
                    uint32_t ns = blk_size(nxt);
                    bin_unlink(nxt, ns);
                    sz += ns;
                }
                if (b > r_lo && !(isaac_r32(b - FTR_BYTES) & FLAG_USED)) {
                    uint32_t ps = isaac_r32(b - FTR_BYTES) & ~(ALIGN - 1u);
                    if (ps >= MIN_BLOCK && ps <= b - r_lo) {
                        bin_unlink(b - ps, ps);
                        b -= ps;
                        sz += ps;
                    }
                }
                blk_set(b, sz, 0);
                bin_insert(b, sz);
            }
            b = next_tc;
        }
    }
    g_tc_total = 0u;
}

static void heap_init(void) {
    if (g_inited) return;
    g_arena_lo = ISAAC_HEAP_VA;
    g_arena_hi = ISAAC_HEAP_VA + ISAAC_HEAP_SIZE;
    memset(g_bin, 0, sizeof g_bin);
    memset(g_tc_head, 0, sizeof g_tc_head);
    memset(g_tc_len, 0, sizeof g_tc_len);
    g_tc_total = 0u;
    g_bin_mask[0] = g_bin_mask[1] = 0;
    /* One free block spanning the arena. */
    blk_set(g_arena_lo, ISAAC_HEAP_SIZE, 0);
    bin_insert(g_arena_lo, ISAAC_HEAP_SIZE);
    g_inited = 1;
    isaac_log("[isaac][heap] guest arena 0x%08x..0x%08x (%u MiB), separate from "
              "the host allocator by design",
              g_arena_lo, g_arena_hi, ISAAC_HEAP_SIZE >> 20);
}

static uint32_t guest_malloc(uint32_t n) {
    heap_init();
    if (!n) n = 1;
    if (n <= (MIN_BLOCK + (TCACHE_BINS - 1u) * ALIGN - HDR_BYTES - FTR_BYTES)) {
        uint32_t need = (n + HDR_BYTES + FTR_BYTES + (ALIGN - 1u)) & ~(ALIGN - 1u);
        if (need < MIN_BLOCK) need = MIN_BLOCK;
        unsigned ci = (need - MIN_BLOCK) >> 3;
        uint32_t b = g_tc_head[ci];
        if (b) {
            g_tc_head[ci] = isaac_r32(b + 8);
            --g_tc_len[ci];
            --g_tc_total;
            isaac_w32(b + 4, FLAG_USED);
            g_stat.live += need;
            g_stat.total_alloced += need;
            ++g_stat.allocs;
            if (n > g_stat.largest_single) g_stat.largest_single = n;
            if (g_stat.live > g_stat.peak) {
                g_stat.peak = g_stat.live;
                g_stat.peak_at_alloc = g_stat.allocs;
            }
            return b + HDR_BYTES;
        }
    }
    uint64_t need64 = (uint64_t)n + HDR_BYTES + FTR_BYTES;
    need64 = (need64 + (ALIGN - 1)) & ~(uint64_t)(ALIGN - 1);
    if (need64 < MIN_BLOCK) need64 = MIN_BLOCK;
    if (need64 > OVF_REQUEST_MAX) {
        ++g_stat.failures;
        isaac_log("[isaac][heap] OUT OF MEMORY: malloc(%u) is past anything this heap serves (%u MiB)",
                  n, OVF_REQUEST_MAX >> 20);
        return 0;
    }
    uint32_t need = (uint32_t)need64;

    unsigned i0 = bin_index(need);
    uint32_t b = 0;
    for (int phase = 0; ; ++phase) {
        if (i0 < 61u) {
            /* exact 8-byte classes (24..504 B): every block in g_bin[i0] matches exactly */
            b = g_bin[i0];
        } else {
            /* power-of-two class may hold smaller blocks: first fit inside it */
            for (uint32_t c = g_bin[i0]; c; c = isaac_r32(c + 12))
                if (blk_size(c) >= need) { b = c; break; }
        }
        /* every block of a larger class fits: O(1) bitmask scan */
        if (!b) b = bin_find_larger(i0);
        if (b) break;
        if (phase == 0 && g_tc_total) { tcache_flush(); continue; }
        if (phase <= 1 && heap_grow(need)) { phase = 1; continue; }
        break;
    }
    if (!b) {
        ++g_stat.failures;
        isaac_log("[isaac][heap] OUT OF MEMORY: malloc(%u) failed with %llu bytes "
                  "live, a %u MiB arena and %llu MiB of overflow in %u segment(s). "
                  "Peak was %llu.",
                  n, (unsigned long long)g_stat.live, ISAAC_HEAP_SIZE >> 20,
                  (unsigned long long)(g_ovf_bytes >> 20), g_isaac_ovf_n,
                  (unsigned long long)g_stat.peak);
        return 0;
    }
    uint32_t sz = blk_size(b);
    bin_unlink(b, sz);
    if (sz - need >= MIN_BLOCK) {                 /* split: the tail stays free */
        blk_set(b + need, sz - need, 0);
        bin_insert(b + need, sz - need);
        blk_set(b, need, 1);
    } else {
        blk_set(b, sz, 1);
        need = sz;
    }
    g_stat.live += need;
    g_stat.total_alloced += need;
    ++g_stat.allocs;
    if (b < g_arena_hi && b + need > g_heap_top) g_heap_top = b + need;   /* the arena's span only */
    if (n > g_stat.largest_single) g_stat.largest_single = n;
    if (g_stat.live > g_stat.peak) {
        g_stat.peak = g_stat.live;
        g_stat.peak_at_alloc = g_stat.allocs;
    }
    return b + HDR_BYTES;
}

static void guest_free_unchecked(uint32_t b, uint32_t r_lo, uint32_t r_hi,
                                 uint32_t sz, uint32_t bflags);

static int guest_free(uint32_t p) {
    if (!p) return 0;
    uint32_t r_lo = g_arena_lo, r_hi = g_arena_hi;
    uint32_t b = p - HDR_BYTES;
    if (p < HDR_BYTES || b < r_lo || b >= r_hi) {
        if (p < HDR_BYTES || !heap_region(b, &r_lo, &r_hi)) {
            isaac_log("[isaac][heap] free(0x%08x): pointer is outside the guest "
                      "arena 0x%08x..0x%08x and its %u overflow segment(s) -- ignoring "
                      "rather than corrupting.", p, g_arena_lo, g_arena_hi, g_isaac_ovf_n);
            return 0;
        }
    }
    if (r_hi - b < MIN_BLOCK || ((b - r_lo) & (ALIGN - 1u))) return 0;
    const uint32_t bflags = isaac_r32(b + 4);
    if (!(bflags & FLAG_USED)) {
        isaac_log("[isaac][heap] double free at 0x%08x", p);
        return 0;
    }
    const uint32_t raw = isaac_r32(b), sz = raw & ~(ALIGN - 1u);
    if (sz < MIN_BLOCK || sz > r_hi - b || raw != sz ||
        isaac_r32(b + sz - FTR_BYTES) != (sz | FLAG_USED)) {
        ++g_stat.corrupt;
        isaac_log("[isaac][heap] free(0x%08x): header/footer disagree (size %u) "
                  "-- a guest overrun; ignoring the free.", p, sz);
        return 0;
    }
    guest_free_unchecked(b, r_lo, r_hi, sz, bflags);
    return 1;
}

static inline int guest_tcache_push(uint32_t b, uint32_t sz) {
    if (sz >= MIN_BLOCK + TCACHE_BINS * ALIGN) return 0;
    const unsigned ci = (sz - MIN_BLOCK) >> 3;
    const unsigned lim = ci < 20u ? TCACHE_MAX_SMALL : TCACHE_MAX_MED;
    if (g_tc_len[ci] >= lim) return 0;
    isaac_w32(b + 4, FLAG_TCACHE);
    isaac_w32(b + 8, g_tc_head[ci]);
    g_tc_head[ci] = b;
    ++g_tc_len[ci];
    ++g_tc_total;
    return 1;
}

static void guest_coalesce(uint32_t b, uint32_t r_lo, uint32_t r_hi, uint32_t sz) {
    /* Coalesce forward, then backward (the footer names the block before). */
    uint32_t nxt = b + sz;
    if (nxt < r_hi && !blk_used(nxt)) {
        uint32_t ns = blk_size(nxt);
        bin_unlink(nxt, ns);
        sz += ns;
    }
    if (b > r_lo && !(isaac_r32(b - FTR_BYTES) & FLAG_USED)) {
        uint32_t ps = isaac_r32(b - FTR_BYTES) & ~(ALIGN - 1u);
        if (ps >= MIN_BLOCK && ps <= b - r_lo) {
            /* Round 101: this block's header is about to lie inside the merged
             * block, where nothing rewrites it. Left saying "in use", a second
             * free of the same pointer passed the double-free check above and
             * took the merged block apart (the selftest's overflow case found
             * it; the guard only ever caught a block that had not merged back). */
            isaac_w32(b + 4, 0u);
            bin_unlink(b - ps, ps);
            b -= ps;
            sz += ps;
        }
    }
    blk_set(b, sz, 0);
    bin_insert(b, sz);
}

/* Lua never owns KAGE charges or lazy sound buffers. Accept only a plain
 * live block, with the same alignment, bounds and exact footer checks as
 * guest_free. In particular a tcache block still has a USED footer. */
void isaac_guest_free_lua(uint32_t p) {
    uint32_t lo, hi;
    const uint32_t b = p - HDR_BYTES;
    if (p < HDR_BYTES || !heap_region(b, &lo, &hi) ||
        hi - b < MIN_BLOCK || ((b - lo) & (ALIGN - 1u)) ||
        isaac_r32(b + 4) != FLAG_USED) return;
    const uint32_t sz = isaac_r32(b);
    if (sz < MIN_BLOCK || (sz & (ALIGN - 1u)) || sz > hi - b ||
        isaac_r32(b + sz - FTR_BYTES) != (sz | FLAG_USED)) {
        ++g_stat.corrupt;
        return;
    }
    /* An unmarked sound or verification record requires range notification
     * even for plain blocks. Share the heap's no-tcache policy in this
     * exceptional mode, or subsequent CRT frees bypass a populated cache. */
    if (__builtin_expect(g_isaac_snd_scan_all != 0u, 0)) {
        guest_free_unchecked(b, lo, hi, sz, FLAG_USED);
        return;
    }
    g_stat.live -= sz;
    ++g_stat.frees;
    if (!guest_tcache_push(b, sz)) guest_coalesce(b, lo, hi, sz);
}

/* Both entry points have validated the live header and footer in this region. */
static void guest_free_unchecked(uint32_t b, uint32_t r_lo, uint32_t r_hi,
                                 uint32_t sz, uint32_t bflags) {
    const uint32_t p = b + HDR_BYTES;
    g_stat.live -= sz;
    ++g_stat.frees;
    /* round 98 + perf: only scan g_snd when this block holds a recorded lazy
     * sample (FLAG_LAZY) or an unmarked/verify record exists; skips the binary
     * search on >99.99% of Lua and engine frees. */
    const int lazy_check = (int)((bflags & FLAG_LAZY) != 0u || g_isaac_snd_scan_all != 0u);
    if (lazy_check)
        isaac_snd_lazy_freed(p, sz - HDR_BYTES - FTR_BYTES);
    else if (guest_tcache_push(b, sz)) return;

    guest_coalesce(b, r_lo, r_hi, sz);
    /* round 127: a sample's buffer filled elsewhere goes with the stub the game freed */
    if (lazy_check)
        isaac_snd_lazy_release();
}

/* A used block at b of the region [lo, hi): its header, its footer, and the block
 * before it (whose footer sits at b - 4 and whose header must say the same size)
 * all agree. Three words that must match, so a block start is told from a payload
 * that happens to hold a size. */
static inline int blk_is_used_block(uint32_t b, uint32_t lo, uint32_t hi,
                                    uint32_t *raw, uint32_t *flags) {
    if (b < lo || b > hi - MIN_BLOCK || ((b - lo) & (ALIGN - 1u))) return 0;
    *flags = isaac_r32(b + 4);
    if (!(*flags & FLAG_USED)) return 0;
    *raw = isaac_r32(b);
    const uint32_t sz = *raw & ~(ALIGN - 1u);
    if (sz < MIN_BLOCK || sz > hi - b || isaac_r32(b + sz - FTR_BYTES) != (sz | FLAG_USED)) return 0;
    if (b == lo) return 1;
    const uint32_t pf = isaac_r32(b - FTR_BYTES), ps = pf & ~(ALIGN - 1u);
    return ps >= MIN_BLOCK && ps <= b - lo && blk_size(b - ps) == ps &&
           blk_used(b - ps) == ((pf & FLAG_USED) != 0u);
}

/* Round 127: everything of p's block up to p + keep stays the caller's and the
 * rest is free again, joined to a free block after it. For a buffer nobody reads
 * past `keep` (a sound sample whose PCM is not read yet, host_snd_lazy.c). p may
 * lie inside its block, up to 4 KB past the payload's start: the game's heap
 * (0x00a230b0) hands out what a heap object's allocator returns, which need not
 * be what malloc returned. 1 if it shrank; 0, and nothing changed, when no used
 * block of this heap holds p, or the block has no tail worth a free block. */
int isaac_guest_shrink(uint32_t p, uint32_t keep) {
    uint32_t lo = 0, hi = 0;
    /* A cached predecessor has a USED footer, and blk_used also treats a
     * cached successor as occupied. Leave its LIFO links intact. A later
     * flush coalesces back through the split tail's new free footer. */
    if (!g_inited || p < HDR_BYTES || !heap_region(p - HDR_BYTES, &lo, &hi)) return 0;
    uint32_t b = lo + ((p - HDR_BYTES - lo) & ~(ALIGN - 1u)), found = 0, raw, old_flags;
    for (uint32_t back = 0; back <= 4096u && b >= lo; back += ALIGN, b -= ALIGN) {
        if (blk_is_used_block(b, lo, hi, &raw, &old_flags)) { found = 1; break; }
        if (b - lo < ALIGN) break;
    }
    if (!found) return 0;
    const uint32_t sz = raw & ~(ALIGN - 1u);
    if (p - (b + HDR_BYTES) >= sz - HDR_BYTES - FTR_BYTES) return 0;   /* p past this block's payload */
    uint64_t need64 = (uint64_t)(p - (b + HDR_BYTES)) + keep + HDR_BYTES + FTR_BYTES;
    need64 = (need64 + (ALIGN - 1)) & ~(uint64_t)(ALIGN - 1);
    if (need64 < MIN_BLOCK) need64 = MIN_BLOCK;
    if ((uint64_t)sz < need64 + MIN_BLOCK) return 0;
    const uint32_t need = (uint32_t)need64;
    uint32_t tail = b + need, ts = sz - need;
    blk_set(b, need, 1);
    isaac_w32(b + 4, old_flags);
    g_stat.live -= ts;
    const uint32_t nxt = b + sz;
    if (nxt < hi && !blk_used(nxt)) {          /* no two free blocks side by side */
        const uint32_t ns = blk_size(nxt);
        bin_unlink(nxt, ns);
        ts += ns;
    }
    blk_set(tail, ts, 0);
    bin_insert(tail, ts);
    return 1;
}

/* Mark the heap block containing guest pointer `p` (up to 4 KB into its
 * payload, matching isaac_guest_shrink) with FLAG_LAZY so guest_free knows to
 * notify host_snd_lazy.c. Returns 1 if marked, 0 if p is not in a heap block. */
int isaac_guest_mark_lazy(uint32_t p) {
    uint32_t lo = 0, hi = 0;
    if (!g_inited || p < HDR_BYTES || !heap_region(p - HDR_BYTES, &lo, &hi)) return 0;
    uint32_t b = lo + ((p - HDR_BYTES - lo) & ~(ALIGN - 1u));
    for (uint32_t back = 0; back <= 4096u && b >= lo; back += ALIGN, b -= ALIGN) {
        uint32_t raw, flags;
        if (blk_is_used_block(b, lo, hi, &raw, &flags)) {
            const uint32_t sz = raw & ~(ALIGN - 1u);
            if (p >= b + HDR_BYTES && p - (b + HDR_BYTES) < sz - HDR_BYTES - FTR_BYTES) {
                isaac_w32(b + 4, flags | FLAG_LAZY);
                return 1;
            }
            return 0;
        }
        if (b - lo < ALIGN) break;
    }
    return 0;
}

static uint32_t guest_size(uint32_t p) {
    uint32_t r_lo, r_hi;
    if (p < HDR_BYTES || !heap_region(p - HDR_BYTES, &r_lo, &r_hi)) return 0;
    uint32_t s = blk_size(p - HDR_BYTES);
    return s > HDR_BYTES + FTR_BYTES ? s - HDR_BYTES - FTR_BYTES : 0;
}

/* Free-list census for the report: blocks and the largest one. */
static void heap_free_census(uint32_t *blocks, uint32_t *largest, uint64_t *bytes) {
    tcache_flush();
    *blocks = 0; *largest = 0; *bytes = 0;
    for (unsigned i = 0; i < NBINS; ++i)
        for (uint32_t c = g_bin[i]; c; c = isaac_r32(c + 12)) {
            uint32_t sz = blk_size(c);
            ++*blocks; *bytes += sz;
            if (sz > *largest) *largest = sz;
        }
}
uint32_t isaac_heap_free_blocks(void) {
    uint32_t fb, fl; uint64_t fbytes;
    heap_free_census(&fb, &fl, &fbytes);
    return fb;
}
uint32_t isaac_heap_largest_free(void) {
    uint32_t fb, fl; uint64_t fbytes;
    heap_free_census(&fb, &fl, &fbytes);
    return fl;
}

/* Exposed so other shims that must allocate (e.g. _strdup) get GUEST memory.
 * A host-allocated pointer handed to the guest would be above the guard. */
uint32_t isaac_guest_alloc(uint32_t n) { return guest_malloc(n); }
void     isaac_guest_free(uint32_t p)  { guest_free(p); }

/* KAGE allocator helper 0x00a648b0: CL=0 alloc(u64), CL=1 free(EDX), CL=2 transfer.
 * Lives here so guest_malloc/guest_free tcache fastpaths inline directly. */
int isaac_fast_kage_alloc(CpuState *s) {
    const uint8_t op = (uint8_t)(s->ECX & 0xffu);
    const uint32_t edi = isaac_r32(0x00c7de78u);
    const uint32_t ctr = edi ? edi + 0x30u : 0x00c7f618u;
    if (ctr < edi || !isaac_is_guest_range(ctr, 8u) ||
        !isaac_is_guest_range(s->ESP, op == 0u ? 12u : 4u)) return 0;
    if (op == 0u) {
        const uint32_t lo = isaac_r32(s->ESP + 4u), hi = isaac_r32(s->ESP + 8u);
        if (hi != 0u || lo > 0xfffffffbu) return 0;
        const uint32_t n = lo + 4u;
        const uint32_t p = guest_malloc(n);
        if (!p) return 0; /* OOM path stays lifted (calls 0xa23200) */
        isaac_w32(p - HDR_BYTES + 4u, FLAG_USED | (n << KAGE_SHIFT));
        isaac_w32(p, n);
        uint64_t tot;
        memcpy(&tot, isaac_g(ctr), 8);
        tot += n;
        memcpy(isaac_g(ctr), &tot, 8);
        s->EAX = p + 4u;
        s->EIP = isaac_r32(s->ESP);
        s->ESP += 4u;
        return 1;
    }
    if (op == 1u) {
        const uint32_t edx = s->EDX;
        if (edx != 0u) {
            const uint32_t blk = edx - 4u;
            const uint32_t b = blk - HDR_BYTES;
            uint32_t lo, hi, raw, bflags, bsz = 0, sz = 0;
            int in_region;
            if (__builtin_expect(b >= g_arena_lo && b < g_arena_hi, 1)) {
                lo = g_arena_lo;
                hi = g_arena_hi;
                in_region = 1;
            } else {
                in_region = edx >= HDR_BYTES + 4u && heap_region(b, &lo, &hi);
            }
            int valid = 0;
            if (in_region && blk_is_used_block(b, lo, hi, &raw, &bflags)) {
                /* Inlined KAGE allocations (0x00828ea7, 0x009592b6) use CRT
                 * malloc and write only the prefix. A lazy sound may shrink
                 * to a stub while retaining its original charge. */
                bsz = raw & ~(ALIGN - 1u);
                const uint32_t tagged_sz = bflags >> KAGE_SHIFT;
                const uint32_t payload_cap = bsz - HDR_BYTES - FTR_BYTES;
                sz = isaac_r32(blk);
                valid = sz >= 4u && (tagged_sz ? sz == tagged_sz :
                                     (sz <= payload_cap || (bflags & FLAG_LAZY)));
                /* The block search masks low size bits. Free requires the
                 * exact raw size even if the masked footer agrees. */
                if (valid && raw != bsz) {
                    ++g_stat.corrupt;
                    valid = 0;
                }
            }
            /* A rejected free is handled here. Falling back to the lifted
             * body would debit its unchecked size prefix anyway. */
            if (valid) {
                guest_free_unchecked(b, lo, hi, bsz, bflags);
                uint64_t tot;
                memcpy(&tot, isaac_g(ctr), 8);
                tot -= sz;
                memcpy(isaac_g(ctr), &tot, 8);
            } else {
                isaac_log("[isaac][heap] rejected KAGE free at 0x%08x", edx);
            }
        }
        s->EAX = 0u;
        s->EIP = isaac_r32(s->ESP);
        s->ESP += 4u;
        return 1;
    }
    if (op == 2u) {
        if (!edi) return 0;
        uint64_t a, b;
        memcpy(&a, isaac_g(edi + 0x30u), 8);
        memcpy(&b, isaac_g(0x00c7f618u), 8);
        a += b;
        memcpy(isaac_g(edi + 0x30u), &a, 8);
    }
    s->EAX = 0u;
    s->EIP = isaac_r32(s->ESP);
    s->ESP += 4u;
    return 1;
}
uint32_t isaac_guest_realloc(uint32_t p, uint32_t n) {
    if (!p) return guest_malloc(n);
    if (!n) { guest_free(p); return 0; }
    uint64_t need64 = (uint64_t)n + HDR_BYTES + FTR_BYTES;
    need64 = (need64 + (ALIGN - 1)) & ~(uint64_t)(ALIGN - 1);
    if (need64 < MIN_BLOCK) need64 = MIN_BLOCK;
    uint32_t r_lo = 0, r_hi = 0;
    if (need64 <= OVF_REQUEST_MAX && p >= HDR_BYTES && heap_region(p - HDR_BYTES, &r_lo, &r_hi)) {
        const uint32_t b = p - HDR_BYTES;
        const uint32_t bflags = isaac_r32(b + 4);
        if ((bflags & FLAG_USED) && !(bflags & FLAG_LAZY)) {
            const uint32_t sz = blk_size(b);
            if (sz >= MIN_BLOCK && b + sz <= r_hi && b + sz > b &&
                (isaac_r32(b + sz - FTR_BYTES) & ~(ALIGN - 1u)) == sz) {
                const uint32_t need = (uint32_t)need64;
                if (need <= sz) {
                    /* In-place fit or shrink */
                    if (sz - need >= MIN_BLOCK) {
                        uint32_t tail = b + need, ts = sz - need;
                        const uint32_t nxt = b + sz;
                        if (nxt < r_hi && !blk_used(nxt)) {
                            const uint32_t ns = blk_size(nxt);
                            bin_unlink(nxt, ns);
                            ts += ns;
                        }
                        blk_set(b, need, 1);
                        blk_set(tail, ts, 0);
                        bin_insert(tail, ts);
                        g_stat.live -= (sz - need);
                    }
                    return p;
                }
                /* In-place forward-coalesce grow if next block is free */
                const uint32_t nxt = b + sz;
                if (nxt < r_hi && !blk_used(nxt)) {
                    const uint32_t ns = blk_size(nxt);
                    if (sz + ns >= need) {
                        bin_unlink(nxt, ns);
                        uint32_t total = sz + ns;
                        if (total - need >= MIN_BLOCK) {
                            blk_set(b + need, total - need, 0);
                            bin_insert(b + need, total - need);
                            blk_set(b, need, 1);
                            total = need;
                        } else {
                            blk_set(b, total, 1);
                        }
                        const uint32_t grew = total - sz;
                        g_stat.live += grew;
                        g_stat.total_alloced += grew;
                        if (b < g_arena_hi && b + total > g_heap_top) g_heap_top = b + total;
                        if (n > g_stat.largest_single) g_stat.largest_single = n;
                        if (g_stat.live > g_stat.peak) {
                            g_stat.peak = g_stat.live;
                            g_stat.peak_at_alloc = g_stat.allocs;
                        }
                        return p;
                    }
                }
            }
        }
    }
    uint32_t old = guest_size(p);
    uint32_t q = guest_malloc(n);
    if (q) { memcpy(isaac_g(q), isaac_g(p), old < n ? old : n); guest_free(p); }
    return q;
}

/* ISAAC_HEAP_TRACE=1: one line per guest heap call -- op, argument, result
 * and the guest return address (the dword at ESP inside a shim), capped by
 * ISAAC_HEAP_TRACE_MAX (default 300000). Observe-only; the tool that found
 * the string-table buffer landing on a live stream object (round 26). */
static void heap_trace(const char *op, uint32_t a, uint32_t r, const CpuState *cpu) {
    static int on = -1;
    static unsigned long left;
    if (on < 0) {
        const char *e = getenv("ISAAC_HEAP_TRACE");
        on = (e && *e && *e != '0') ? 1 : 0;
        e = getenv("ISAAC_HEAP_TRACE_MAX");
        left = (e && *e) ? strtoul(e, NULL, 10) : 300000ul;
    }
    if (!on || !left) return;
    if (!--left) isaac_log("[isaac][heap-trace] cap reached (ISAAC_HEAP_TRACE_MAX)");
    isaac_log("[isaac][heap-trace] %s(0x%x) -> 0x%08x ret 0x%08x", op, a, r,
              cpu ? isaac_r32(cpu->ESP) : 0u);
}

/* ------------------------------------------------------------- CRT heap -- */
/* cdecl: the caller cleans, so none of these adjust ESP beyond the return. */

void imp_api_ms_win_crt_heap__malloc(CpuState *restrict cpu) {
    cpu->EAX = guest_malloc(isaac_arg(cpu, 0));
    heap_trace("malloc", isaac_arg(cpu, 0), cpu->EAX, cpu);
}

void imp_api_ms_win_crt_heap__free(CpuState *restrict cpu) {
    heap_trace("free", isaac_arg(cpu, 0), 0, cpu);
    guest_free(isaac_arg(cpu, 0));
    cpu->EAX = 0;
}

void imp_api_ms_win_crt_heap__calloc(CpuState *restrict cpu) {
    uint64_t n = (uint64_t)isaac_arg(cpu, 0) * isaac_arg(cpu, 1);
    if (n > 0xFFFFFFFFull) { cpu->EAX = 0; ++g_stat.failures; return; }
    uint32_t p = guest_malloc((uint32_t)n);
    if (p) memset(isaac_g(p), 0, (size_t)n);
    cpu->EAX = p;
    heap_trace("calloc", (uint32_t)n, p, cpu);
}

void imp_api_ms_win_crt_heap__realloc(CpuState *restrict cpu) {
    uint32_t p = isaac_arg(cpu, 0), n = isaac_arg(cpu, 1);
    ++g_stat.reallocs;
    uint32_t q = isaac_guest_realloc(p, n);
    cpu->EAX = q;
    heap_trace("realloc", n, q, cpu);
}

/* -------------------------------------------------------- Virtual* ------- */
/* stdcall; the dispatcher applies the purge from the shim table. The engine
 * uses these 8 times total, so a page-granular wrapper over the same arena is
 * enough -- but MEM_RELEASE semantics differ from free(), so it is explicit. */

#define MEM_COMMIT   0x1000u
#define MEM_RESERVE  0x2000u
#define MEM_RELEASE  0x8000u

void imp_kernel32__VirtualAlloc(CpuState *restrict cpu) {
    uint32_t addr = isaac_arg(cpu, 0), size = isaac_arg(cpu, 1);
    uint32_t type = isaac_arg(cpu, 2);
    if (addr && !isaac_is_guest_va(addr)) {
        isaac_log("[isaac][heap] VirtualAlloc at 0x%08x is outside the guest "
                  "range; refusing.", addr);
        cpu->EAX = 0;
        return;
    }
    if (addr) {
        /* MEM_COMMIT on an already-reserved range: the arena is always
         * committed, so this is a no-op that must still succeed. */
        cpu->EAX = (type & MEM_COMMIT) ? addr : 0;
        return;
    }
    /* Round 24f: a reserve-only request above ISAAC_RESERVE_MAX_MIB (default
     * 128) fails. The engine reserves address space for its Lua arena with a
     * ladder (1 GiB, then 512 MB, ...); on Windows that costs nothing until
     * committed, here the arena is always committed, so the reservation is
     * real memory -- and its guest lua_Alloc is replaced by the host
     * allocator anyway (host_lua.c), so the range is never used. With the
     * 768 MiB arena the 512 MB step succeeded and left too little for the
     * sound catalogue (269 MB of PCM, preloaded at boot). The 192 MiB arena
     * had refused both steps implicitly; 128 MiB is that behaviour, stated. */
    if ((type & MEM_RESERVE) && !(type & MEM_COMMIT)) {
        static uint32_t cap;
        if (!cap) {
            const char *e = getenv("ISAAC_RESERVE_MAX_MIB");
            unsigned long mib = (e && *e) ? strtoul(e, NULL, 10) : 128ul;
            cap = mib ? (uint32_t)(mib << 20) : 0xFFFFFFFFu;
        }
        if (size > cap) {
            isaac_log("[isaac][heap] VirtualAlloc(MEM_RESERVE %u MiB) refused: above ISAAC_RESERVE_MAX_MIB "
                      "(%u MiB); the arena is always committed and the guest's Lua allocator is not used",
                      size >> 20, cap >> 20);
            cpu->EAX = 0;
            return;
        }
    }
    uint32_t p = guest_malloc(size);
    if (p) memset(isaac_g(p), 0, size);   /* VirtualAlloc zeroes; malloc does not */
    cpu->EAX = p;
    heap_trace("VirtualAlloc", size, p, cpu);
}

void imp_kernel32__VirtualFree(CpuState *restrict cpu) {
    uint32_t addr = isaac_arg(cpu, 0), type = isaac_arg(cpu, 2);
    if (type & MEM_RELEASE) { heap_trace("VirtualFree", addr, 0, cpu); guest_free(addr); }
    cpu->EAX = 1;
}

void imp_kernel32__VirtualQuery(CpuState *restrict cpu) {
    uint32_t addr = isaac_arg(cpu, 0), buf = isaac_arg(cpu, 1);
    uint32_t len = isaac_arg(cpu, 2);
    if (!buf || len < 28) { cpu->EAX = 0; return; }
    /* MEMORY_BASIC_INFORMATION, 28 bytes on Win32. Report the whole arena as
     * one committed, readable/writable region. */
    isaac_w32(buf + 0, g_arena_lo);          /* BaseAddress       */
    isaac_w32(buf + 4, g_arena_lo);          /* AllocationBase    */
    isaac_w32(buf + 8, 0x04);                /* AllocationProtect = PAGE_READWRITE */
    isaac_w32(buf + 12, ISAAC_HEAP_SIZE);    /* RegionSize        */
    isaac_w32(buf + 16, MEM_COMMIT);         /* State             */
    isaac_w32(buf + 20, 0x04);               /* Protect           */
    isaac_w32(buf + 24, 0x20000);            /* Type = MEM_PRIVATE */
    (void)addr;
    cpu->EAX = 28;
}

/* ------------------------------------------------------------ the meter -- */

void isaac_heap_report(void) {
    isaac_log("[isaac][heap] ---- guest heap high-water report ----");
    isaac_log("[isaac][heap]   arena          : %u MiB at 0x%08x",
              ISAAC_HEAP_SIZE >> 20, ISAAC_HEAP_VA);
    if (g_isaac_ovf_n)
        isaac_log("[isaac][heap]   overflow       : %llu MiB in %u segment(s) from the host heap (the arena filled up)",
                  (unsigned long long)(g_ovf_bytes >> 20), g_isaac_ovf_n);
    else
        isaac_log("[isaac][heap]   overflow       : none (the arena was enough)");
    isaac_log("[isaac][heap]   PEAK live      : %llu bytes (%.1f MiB) at alloc #%u",
              (unsigned long long)g_stat.peak, g_stat.peak / 1048576.0,
              g_stat.peak_at_alloc);
    isaac_log("[isaac][heap]   live now       : %llu bytes",
              (unsigned long long)g_stat.live);
    isaac_log("[isaac][heap]   largest single : %u bytes (%.1f MiB)",
              g_stat.largest_single, g_stat.largest_single / 1048576.0);
    isaac_log("[isaac][heap]   touched span   : %.1f MiB (highest block end 0x%08x) -- the arena pages that stay resident",
              g_heap_top > g_arena_lo ? (g_heap_top - g_arena_lo) / 1048576.0 : 0.0, g_heap_top);
    isaac_log("[isaac][heap]   allocs/frees   : %u / %u  (reallocs %u, failures %u)",
              g_stat.allocs, g_stat.frees, g_stat.reallocs, g_stat.failures);
    isaac_log("[isaac][heap]   total churn    : %llu bytes",
              (unsigned long long)g_stat.total_alloced);
    {
        uint32_t fb, fl; uint64_t fbytes;
        heap_free_census(&fb, &fl, &fbytes);
        isaac_log("[isaac][heap]   free now       : %u blocks, %llu bytes, largest %u (corrupt frees refused: %u)",
                  fb, (unsigned long long)fbytes, fl, g_stat.corrupt);
    }
    {   /* round 98: the 4 KB pages below the span that hold anything at all -- a page
         * never written stays out of a phone's RAM, which the span cannot show */
        uint32_t written = 0, top = g_heap_top > g_arena_lo ? g_heap_top : g_arena_lo;
        for (uint32_t pg = g_arena_lo & ~0xfffu; pg < top; pg += 0x1000u) {
            const uint64_t *w = (const uint64_t *)isaac_g(pg);
            for (unsigned k = 0; k < 512u; ++k) if (w[k]) { ++written; break; }
        }
        isaac_log("[isaac][heap]   written pages  : %u (%.1f MiB) -- 4 KB pages below the span holding a non-zero byte",
                  written, written / 256.0);
    }
    isaac_snd_lazy_report();
    isaac_snd_verify_arm();                 /* ISAAC_SND_VERIFY=1: every sample hashed at the next upload */
    isaac_log("[isaac][heap] Move ISAAC_GUEST_LIMIT_VA / ISAAC_HEAP_SIZE to "
              "PEAK plus deliberate headroom, then GLOBAL_BASE and "
              "INITIAL_MEMORY follow from it.");
}

uint64_t isaac_heap_peak(void) { return g_stat.peak; }
uint32_t isaac_heap_arena_size(void) { return ISAAC_HEAP_SIZE; }
uint32_t isaac_heap_overflow_segments(void) { return g_isaac_ovf_n; }
uint64_t isaac_heap_live(void) { return g_stat.live; }
