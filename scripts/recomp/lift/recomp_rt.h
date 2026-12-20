/* Runtime support for the x86-32 -> C static recompiler prototype.
 *
 * This file is the HAND-WRITTEN part of the pipeline.  Everything else is
 * mechanically generated from SLEIGH p-code.
 *
 * Memory model: identity addressing.  A guest virtual address IS a
 * wasm linear-memory offset.  That matches the model the existing
 * hand-translated helpers in native/decomp already use
 * (`reinterpret_cast<uint8_t*>(addr)`), so lifted and hand-written code
 * can share one address space with no translation.
 */
#ifndef RECOMP_RT_H

#define RECOMP_RT_H

#include <math.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- guest memory ------------------------------------------------ */

#ifndef RECOMP_MEM_IDENTITY
#define RECOMP_MEM_IDENTITY 1
#endif

#if RECOMP_MEM_IDENTITY
#define RECOMP_PTR(a) ((void *)(uintptr_t)(uint32_t)(a))
#else
extern uint8_t *recomp_mem_base;
#define RECOMP_PTR(a) ((void *)(recomp_mem_base + (uint32_t)(a)))
#endif

/* Optional bounds check.  Off by default -- a wasm OOB trap names only a
 * function, and finding WHICH guest access faulted otherwise means
 * bisecting by hand.  Build the suspect TU with -DRECOMP_MEM_CHECK=1 and
 * the access reports its guest address and width before aborting. */
#ifndef RECOMP_MEM_CHECK
#define RECOMP_MEM_CHECK 0
#endif

/* Mid-function re-entry contract (see mkdispatch.py / patch_reentry.py):
 * isaac_lifted_dispatch sets this before calling a function at a block
 * target; each lifted function's prologue consumes it and jumps to the
 * matching L_ label.  Defined in dispatch_tbl.c. Needed by every profile
 * (the --fast build has no MEM_CHECK but still re-enters). */
struct CpuState;
extern uint32_t g_reentry_eip;

/* host fastpath (scripts/recomp/host/src/host_fastpath.c; lift_patches.py WRAP_PATCHES) */
int  isaac_fastpath_mode(void);
void isaac_fast_unfilter(uint32_t row_info_va, uint32_t row_va, uint32_t prev_va, uint32_t filter);
uint32_t isaac_fast_adler32(uint32_t adler, uint32_t buf_va, uint32_t len);
uint32_t isaac_fast_pathhash(uint32_t str_va);
void isaac_fast_premultiply(uint32_t pixels_va, uint32_t count, uint32_t table_va);
int  isaac_fast_verify_equal(const void *snapshot, uint32_t va, uint32_t len);
void isaac_fastpath_mismatch(const char *what, uint32_t a, uint32_t b);
void isaac_fastpath_count(uint32_t va, int kind);        /* round 27 exit census: 1 = lifted, 2 = verified */
void isaac_fast_imdct_r_loop(uint32_t lim, uint32_t e_va, uint32_t d0, uint32_t k_off, uint32_t a_va, uint32_t k1);  /* round 49 */
void isaac_fast_imdct_r_loop_range(uint32_t lim, uint32_t e_va, uint32_t d0, uint32_t k_off, uint32_t *lo, uint32_t *len);
int  isaac_fast_imdct_r_loop_ok(uint32_t lim, uint32_t e_va, uint32_t d0, uint32_t k_off, uint32_t a_va, uint32_t k1, uint32_t *lo, uint32_t *len);
void isaac_fast_inverse_mdct(uint32_t buf_va, uint32_t n, uint32_t f_va, uint32_t bt);   /* round 50 */
int  isaac_fast_inverse_mdct_ok(uint32_t buf_va, uint32_t n, uint32_t f_va, uint32_t bt);
/* Pure pair loop 0x00aa27b0..0x00aa27f6; zero rejects without guest/output writes. */
uint32_t isaac_fast_aa2580_pairs(uint32_t frame, uint32_t right, uint32_t source_offset,
                                uint32_t index, uint32_t zero_bits, uint32_t *last_bits);
/* Full fast-Huffman decode loop of 0x00aa2580 (ch=2) and std::map<u32>::find (0x00a12280). */
uint32_t isaac_fast_rbtree_find_u32(uint32_t self_va, uint32_t key_ptr_va);
int      isaac_fast_aa2580_decode(uint32_t f_va, uint32_t c_va, uint32_t outputs_va,
                                  uint32_t c_inter_p, uint32_t p_inter_p,
                                  int32_t len, int32_t *total_decode_io);
void    *isaac_fast_aa2580_snap(uint32_t f_va, uint32_t outputs_va, uint32_t c_inter_p,
                                uint32_t p_inter_p, int32_t len);
void     isaac_fast_aa2580_restore(const void *vp);
int      isaac_fast_aa2580_equal(const void *vp);
/* libvorbis mdct_bitreverse's lookup, checked before the lifted body runs */
int  isaac_fast_vorbis_bitrev_ok(uint32_t init_va, uint32_t x_va);
int  isaac_fast_quad_copy_ok(uint32_t self_va, uint32_t src_va);
void isaac_fast_quad_copy(uint32_t self_va, uint32_t src_va);
int  isaac_fast_copy44_ok(uint32_t self_va, uint32_t src_va);
void isaac_fast_copy44(uint32_t self_va, uint32_t src_va);
int  isaac_fast_copy36_ok(uint32_t self_va, uint32_t src_va);
void isaac_fast_copy36(uint32_t self_va, uint32_t src_va);
/* Exact unchanged-value exit of 0x00a14c00: 0 leaves CPU/guest untouched;
 * 1 performs the full CPU return, without guest writes. */
int isaac_fast_shader_uniform(struct CpuState *s);
/* Mode-2 live graph snapshot; NULL declines verification. Caller frees it. */
void *isaac_fast_shader_uniform_snapshot(const struct CpuState *s);
/* restore != 0 also restores differing ranges before the original runs. */
int isaac_fast_shader_uniform_verify(const void *snapshot, int restore);
/* Per-quad viewport scale inside the vertex packer 0x00a671b0 (round 92). */
void isaac_fast_entity_quad_scale(uint32_t elem_end, uint32_t scale);
/* Four-corner tint of a 112-byte quad, 0x00a676fd (round 92). */
void isaac_fast_entity_quad_tint(uint32_t quad);
/* Pack loop 0x00a678d1..0x00a67aef: 0 rejects without guest writes;
 * 1 handles no-position layouts, 3 handles layouts containing format 5. */
int  isaac_fast_entity_quad_pack(uint32_t frame, uint32_t quad, uint32_t uv,
                                 uint32_t dst, uint32_t stride, uint32_t ox_bits, uint32_t oy_bits);
/* x87 ST0 -> int64 / int32 truncation, fisttp's result without the ISA gate (0x00af0800 / 0x00af0780) */
int64_t isaac_fast_x87_trunc_i64(double d);
int32_t isaac_fast_x87_trunc_i32(double d);
int  isaac_editfile_gate(uint32_t menu_va);   /* round 52: the page's EDIT FILE menu (host_shims_win.c) */
/* round 93 (host_shims_win.c): skip the in-between render when the next tick is due */
int  isaac_render_gate(void);
void isaac_render_skipped(struct CpuState *s);
/* Issue #31 (host_shims_crt.c; lift_patches.py BLOCK_PATCHES): guard
 * GameState / ItemPool / RerunState deserialization against modded or corrupt
 * save streams. */
int  isaac_gamestate_count_ok(uint32_t site_va, uint32_t read_bytes,
                              uint32_t count, uint32_t elem_bytes);
void isaac_gamestate_load_reject(uint32_t site_va, const char *what);
/* round 27 (host_fastpath.c): the archive keystream, ArchivedFile::read, the engine Mutex */
int  isaac_fast_guest_range(uint32_t va, uint32_t len);
int  isaac_fast_isaac(uint32_t ctx_va, uint32_t *edx_out);
int  isaac_fast_keystream_ok(uint32_t self_va, uint32_t buf_va, uint32_t len);
void isaac_fast_keystream_xor(uint32_t self_va, uint32_t buf_va, uint32_t len);
int  isaac_fast_inflate_ring_ok(uint32_t lenbits, uint32_t distbits, uint32_t lcode, uint32_t dcode, uint32_t st, uint32_t in);   /* round 57 */
int  isaac_fast_inflate_ring(uint32_t lenbits, uint32_t distbits, uint32_t lcode, uint32_t dcode, uint32_t st, uint32_t in);
int  isaac_fast_tinfl_ok(uint32_t r, uint32_t in_next, uint32_t in_size_va, uint32_t out_start, uint32_t out_next, uint32_t out_size_va, uint32_t flags);   /* round 58 */
int  isaac_fast_tinfl(uint32_t r, uint32_t in_next, uint32_t in_size_va, uint32_t out_start, uint32_t out_next, uint32_t out_size_va, uint32_t flags);
int  isaac_fast_read_plan(uint32_t self, uint32_t buf, uint32_t n, uint32_t *take);
void isaac_fast_read_window(uint32_t self, uint32_t buf, uint32_t take);
int  isaac_fast_mutex_init(uint32_t mutex);
int  isaac_fast_mutex_free(uint32_t mutex);
int  isaac_fast_mutex_std(uint32_t mutex);
void isaac_fast_mutex_take(uint32_t mutex);
void isaac_fast_mutex_drop(uint32_t mutex);
/* round 16d audio probe (host_audio.c; lift_patches.py WRAP_PATCHES) */
void isaac_audio_probe_bind(uint32_t self);
/* observe-only probes (lift_patches.py PROBE_PATCHES) */
int  isaac_probe_on(void);
void isaac_probe_hit(uint32_t tag, uint32_t a, uint32_t b, uint32_t c);
void isaac_probe_str(uint32_t tag, const char *label, uint32_t p);

#ifndef RECOMP_TICK_MASK
#define RECOMP_TICK_MASK 0xFFFFu
#endif

#if RECOMP_MEM_CHECK
extern uint32_t recomp_cur_va;   /* set by --trace-va emission */
extern volatile uint32_t recomp_va_trace[512];
extern struct CpuState *recomp_last_cpu; /* set by shim dispatch; for fault reg dump */
extern volatile uint32_t recomp_va_trace_idx;

/* Stall watchdog (recomp_rt.c): every RECOMP_TICK_MASK+1 lifted instructions,
 * see whether the log has been silent longer than ISAAC_STALL_DUMP seconds and
 * dump the VA ring + registers + stack walk if so; also where ISAAC_PROFILE
 * samples and ISAAC_EXIT_AFTER checks its deadline. All off unless the env var
 * is set. The interval was 2^20, which is minutes apart in a phase where each
 * dispatch costs milliseconds -- so no wall-clock deadline could fire inside
 * the room-entry crawl, the one place they were needed (round 15b). 2^16 is
 * ~370 ticks per room entry: the deadline lands within a second, and the
 * masked compare is the same instruction either way. */
void recomp_stall_tick(void);
#define RECOMP_VA(v)                                                       \
  do {                                                                     \
    recomp_cur_va = (uint32_t)(v);                                         \
    recomp_va_trace[(recomp_va_trace_idx++) & 511u] = recomp_cur_va;       \
    if ((recomp_va_trace_idx & RECOMP_TICK_MASK) == 0u) recomp_stall_tick(); \
  } while (0)
void recomp_mem_fault(uint32_t addr, unsigned bytes, int write);
/* Everything the guest may legitimately touch lives below the host base. */
#ifndef RECOMP_GUEST_LIMIT
#define RECOMP_GUEST_LIMIT 0x07000000u   /* = ISAAC_HOST_BASE_VA (isaac_host.h), R39 */
#endif
#define RECOMP_CHECK(a, n, w)                                            \
  do {                                                                   \
    if ((a) < 0x1000u || (uint64_t)(a) + (n) > RECOMP_GUEST_LIMIT)       \
      recomp_mem_fault((a), (n), (w));                                   \
  } while (0)
/* Guest-memory watch. The window is RUNTIME state (recomp_rt.c reads
 * ISAAC_WATCH=0xLO:0xHI[:w] once; w = writes only) so a new address never
 * costs a lifted recompile. Writes print the value. Empty window = off. */
extern uint32_t recomp_watch_lo, recomp_watch_hi;
extern int recomp_watch_wonly;
#define RECOMP_WATCH_R(a, n)                                             \
  do {                                                                   \
    if (!recomp_watch_wonly && (uint64_t)(a) >= recomp_watch_lo &&       \
        (uint64_t)(a) + (n) <= recomp_watch_hi)                          \
      fprintf(stderr, "[recomp][PW] R @%#x n=%u va=%#x\n", (a), (n), recomp_cur_va); \
  } while (0)
#define RECOMP_WATCH_W(a, n, v)                                          \
  do {                                                                   \
    if ((uint64_t)(a) >= recomp_watch_lo && (uint64_t)(a) + (n) <= recomp_watch_hi) \
      fprintf(stderr, "[recomp][PW] W @%#x n=%u v=%#llx va=%#x\n", (a), (n), \
              (unsigned long long)(v), recomp_cur_va);                   \
  } while (0)
#else
#define RECOMP_CHECK(a, n, w) ((void)0)
#define RECOMP_WATCH_R(a, n) ((void)0)
#define RECOMP_WATCH_W(a, n, v) ((void)0)
#define RECOMP_VA(v) ((void)0)
#endif

/* x86 permits unaligned access; wasm loads are unaligned-tolerant, but C
 * type punning is not, so go through memcpy (clang folds it away). */
#define RECOMP_DEF_MEM(BITS, TY)                                         \
  static inline TY MEMR##BITS(uint32_t a) {                              \
    TY v;                                                                \
    RECOMP_CHECK(a, sizeof(TY), 0); RECOMP_WATCH_R(a, sizeof(TY));       \
    memcpy(&v, RECOMP_PTR(a), sizeof(v));                                \
    return v;                                                            \
  }                                                                      \
  static inline void MEMW##BITS(uint32_t a, TY v) {                      \
    RECOMP_CHECK(a, sizeof(TY), 1); RECOMP_WATCH_W(a, sizeof(TY), v);    \
    memcpy(RECOMP_PTR(a), &v, sizeof(v));                                \
  }

RECOMP_DEF_MEM(8, uint8_t)
RECOMP_DEF_MEM(16, uint16_t)
RECOMP_DEF_MEM(32, uint32_t)
RECOMP_DEF_MEM(64, uint64_t)

/* ---- wide (SSE / x87) varnode access ------------------------------ */

#define RECOMP_DEF_RW(BITS, TY)                                          \
  static inline TY recomp_rd##BITS(const uint8_t *p) {                   \
    TY v; memcpy(&v, p, sizeof(v)); return v;                            \
  }                                                                      \
  static inline void recomp_wr##BITS(uint8_t *p, TY v) {                 \
    memcpy(p, &v, sizeof(v));                                            \
  }

RECOMP_DEF_RW(8, uint8_t)
RECOMP_DEF_RW(16, uint16_t)
RECOMP_DEF_RW(32, uint32_t)
RECOMP_DEF_RW(64, uint64_t)

static inline void recomp_piece(uint8_t *dst, const uint8_t *lo, int nlo,
                                const uint8_t *hi, int nhi) {
  memcpy(dst, lo, (size_t)nlo);
  memcpy(dst + nlo, hi, (size_t)nhi);
}

static inline void recomp_zext(uint8_t *dst, int ndst, const uint8_t *src,
                               int nsrc) {
  memcpy(dst, src, (size_t)nsrc);
  memset(dst + nsrc, 0, (size_t)(ndst - nsrc));
}

static inline void recomp_wide_shl(uint8_t *d, const uint8_t *a, int n,
                                   uint64_t bits) {
  uint64_t by = bits >> 3, bo = bits & 7;
  for (int i = n - 1; i >= 0; --i) {
    uint64_t si = (uint64_t)i - by;
    uint32_t v = (si < (uint64_t)n) ? a[si] : 0u;
    uint32_t w = (bo && si - 1 < (uint64_t)n) ? a[si - 1] : 0u;
    d[i] = (uint8_t)((v << bo) | (bo ? (w >> (8 - bo)) : 0u));
  }
}

static inline void recomp_wide_shr(uint8_t *d, const uint8_t *a, int n,
                                   uint64_t bits) {
  uint64_t by = bits >> 3, bo = bits & 7;
  for (int i = 0; i < n; ++i) {
    uint64_t si = (uint64_t)i + by;
    uint32_t v = (si < (uint64_t)n) ? a[si] : 0u;
    uint32_t w = (bo && si + 1 < (uint64_t)n) ? a[si + 1] : 0u;
    d[i] = (uint8_t)((v >> bo) | (bo ? (w << (8 - bo)) : 0u));
  }
}

static inline void recomp_wide_not(uint8_t *dst, const uint8_t *a, int n) {
  for (int i = 0; i < n; ++i) dst[i] = (uint8_t)~a[i];
}

static inline void recomp_wide_2comp(uint8_t *dst, const uint8_t *a, int n) {
  unsigned carry = 1u;
  for (int i = 0; i < n; ++i) {
    unsigned v = (unsigned)(uint8_t)~a[i] + carry;
    dst[i] = (uint8_t)v;
    carry = v >> 8;
  }
}

/* kind: 0 = xor, 1 = and, 2 = or */
static inline void recomp_bitop(uint8_t *dst, const uint8_t *a,
                                const uint8_t *b, int n, int kind) {
  for (int i = 0; i < n; ++i) {
    dst[i] = (uint8_t)(kind == 0 ? (a[i] ^ b[i])
                                 : kind == 1 ? (a[i] & b[i]) : (a[i] | b[i]));
  }
}

/* ---- p-code helper ops ------------------------------------------- */

#define RECOMP_DEF_INT(BITS, UTY, STY)                                     \
  static inline uint8_t recomp_scarry##BITS(UTY a, UTY b) {                \
    UTY r = (UTY)(a + b);                                                  \
    return (uint8_t)((((a ^ r) & (b ^ r)) >> (BITS - 1)) & 1u);            \
  }                                                                        \
  static inline uint8_t recomp_sborrow##BITS(UTY a, UTY b) {               \
    UTY r = (UTY)(a - b);                                                  \
    return (uint8_t)((((a ^ b) & (a ^ r)) >> (BITS - 1)) & 1u);            \
  }                                                                        \
  static inline UTY recomp_shl##BITS(UTY a, UTY n) {                       \
    return (n >= (UTY)BITS) ? (UTY)0 : (UTY)(a << n);                      \
  }                                                                        \
  static inline UTY recomp_shr##BITS(UTY a, UTY n) {                       \
    return (n >= (UTY)BITS) ? (UTY)0 : (UTY)(a >> n);                      \
  }                                                                        \
  static inline UTY recomp_sar##BITS(UTY a, UTY n) {                       \
    STY s = (STY)a;                                                        \
    if (n >= (UTY)BITS) return (UTY)(s < 0 ? (STY)-1 : (STY)0);            \
    return (UTY)(STY)(s >> n);                                             \
  }                                                                        \
  static inline UTY recomp_divu##BITS(UTY a, UTY b) {                      \
    return b ? (UTY)(a / b) : (UTY)0;                                      \
  }                                                                        \
  static inline UTY recomp_remu##BITS(UTY a, UTY b) {                      \
    return b ? (UTY)(a % b) : (UTY)0;                                      \
  }                                                                        \
  static inline UTY recomp_divs##BITS(UTY a, UTY b) {                      \
    return b ? (UTY)((STY)a / (STY)b) : (UTY)0;                            \
  }                                                                        \
  static inline UTY recomp_rems##BITS(UTY a, UTY b) {                      \
    return b ? (UTY)((STY)a % (STY)b) : (UTY)0;                            \
  }                                                                        \
  static inline uint32_t recomp_lzcount##BITS(UTY a) {                     \
    uint32_t n = 0;                                                        \
    for (int i = BITS - 1; i >= 0; --i) {                                  \
      if ((a >> i) & 1u) break;                                            \
      ++n;                                                                 \
    }                                                                      \
    return n;                                                              \
  }

RECOMP_DEF_INT(8, uint8_t, int8_t)
RECOMP_DEF_INT(16, uint16_t, int16_t)
RECOMP_DEF_INT(32, uint32_t, int32_t)
RECOMP_DEF_INT(64, uint64_t, int64_t)

/* Narrow explicitly before i32.popcnt, even when the input is a wide
 * register. Keep all 64 bits for the distinct i64.popcnt operation. */
static inline uint32_t recomp_popcount64(uint64_t a) {
#if defined(__GNUC__) || defined(__clang__)
  return (uint32_t)__builtin_popcountll(a);
#else
  uint32_t n = 0;
  while (a) { n += (uint32_t)(a & 1u); a >>= 1; }
  return n;
#endif
}
static inline uint32_t recomp_popcount32(uint32_t a) {
#if defined(__GNUC__) || defined(__clang__)
  return (uint32_t)__builtin_popcount(a);
#else
  return recomp_popcount64(a);
#endif
}
static inline uint32_t recomp_popcount16(uint32_t a) {
  return recomp_popcount32((uint32_t)(uint16_t)a);
}
static inline uint32_t recomp_popcount8(uint32_t a) {
  return recomp_popcount32((uint32_t)(uint8_t)a);
}

/* ---- float helpers (bit-pattern in, bit-pattern out) -------------- */

static inline float recomp_bits2f32(uint32_t b) { float f; memcpy(&f, &b, 4); return f; }
static inline uint32_t recomp_f322bits(float f) { uint32_t b; memcpy(&b, &f, 4); return b; }
static inline double recomp_bits2f64(uint64_t b) { double d; memcpy(&d, &b, 8); return d; }
static inline uint64_t recomp_f642bits(double d) { uint64_t b; memcpy(&b, &d, 8); return b; }

#define RECOMP_DEF_FLT(SFX, FTY, UTY, B2F, F2B)                                \
  static inline UTY recomp_fadd_##SFX(UTY a, UTY b) { return F2B(B2F(a) + B2F(b)); } \
  static inline UTY recomp_fsub_##SFX(UTY a, UTY b) { return F2B(B2F(a) - B2F(b)); } \
  static inline UTY recomp_fmul_##SFX(UTY a, UTY b) { return F2B(B2F(a) * B2F(b)); } \
  static inline UTY recomp_fdiv_##SFX(UTY a, UTY b) { return F2B(B2F(a) / B2F(b)); } \
  static inline uint8_t recomp_feq_##SFX(UTY a, UTY b) { return (uint8_t)(B2F(a) == B2F(b)); } \
  static inline uint8_t recomp_fne_##SFX(UTY a, UTY b) { return (uint8_t)(B2F(a) != B2F(b)); } \
  static inline uint8_t recomp_flt_##SFX(UTY a, UTY b) { return (uint8_t)(B2F(a) < B2F(b)); }  \
  static inline uint8_t recomp_fle_##SFX(UTY a, UTY b) { return (uint8_t)(B2F(a) <= B2F(b)); } \
  static inline UTY recomp_fneg_##SFX(UTY a) { return F2B(-B2F(a)); }                 \
  static inline UTY recomp_fabsv_##SFX(UTY a) { FTY v = B2F(a); return F2B(v < 0 ? -v : v); } \
  static inline uint8_t recomp_fnan_##SFX(UTY a) { FTY v = B2F(a); return (uint8_t)(v != v); }

RECOMP_DEF_FLT(f32, float, uint32_t, recomp_bits2f32, recomp_f322bits)
RECOMP_DEF_FLT(f64, double, uint64_t, recomp_bits2f64, recomp_f642bits)

/* Both take and return the operand's BIT PATTERN, like every other f32/f64
 * helper: the lifter emits recomp_wr64(dst, recomp_fsqrt_f64(recomp_rd64(src))).
 * Round 26: the f64 one was declared double(double), so the bits arrived as a
 * value and every positive root came back a denormal -- the game's sqrtf
 * wrapper (0x00435a50) answered 0 for every vector length, every door within
 * 25 px "touched", and positions went inf/NaN (the start-room ping-pong and
 * the CellSpace grind). */
uint64_t recomp_fsqrt_f64(uint64_t);       /* provided by recomp_rt.c */
uint32_t recomp_fsqrt_f32(uint32_t);
uint32_t recomp_fceil_f32(uint32_t);
uint64_t recomp_fceil_f64(uint64_t);
uint32_t recomp_ffloor_f32(uint32_t);
uint64_t recomp_ffloor_f64(uint64_t);
uint32_t recomp_fround_f32(uint32_t);
uint64_t recomp_fround_f64(uint64_t);

/* x87 80-bit is modelled as a double stored in the low 8 bytes, the same
 * precision tradeoff remill makes (`typedef double native_float80_t`).
 * Documented lossy: 64-bit mantissa -> 53-bit. */
static inline double recomp_get80(const uint8_t *p) {
  double d; memcpy(&d, p, 8); return d;
}
static inline void recomp_set80(uint8_t *p, double d) {
  memcpy(p, &d, 8);
  p[8] = 0; p[9] = 0;
}
static inline uint32_t recomp_f64_to_f32(double d) {
  return recomp_f322bits((float)d);
}
static inline uint64_t recomp_f64_to_f64(double d) {
  return recomp_f642bits(d);
}

static inline uint32_t recomp_float2float_f32_f64(uint64_t a) {
  return recomp_f322bits((float)recomp_bits2f64(a));
}
static inline uint64_t recomp_float2float_f64_f32(uint32_t a) {
  return recomp_f642bits((double)recomp_bits2f32(a));
}
static inline uint32_t recomp_int2float_f32_32(uint32_t a) {
  return recomp_f322bits((float)(int32_t)a);
}
static inline uint64_t recomp_int2float_f64_32(uint32_t a) {
  return recomp_f642bits((double)(int32_t)a);
}
static inline uint32_t recomp_int2float_f32_64(uint64_t a) {
  return recomp_f322bits((float)(int64_t)a);
}
static inline uint64_t recomp_int2float_f64_64(uint64_t a) {
  return recomp_f642bits((double)(int64_t)a);
}
static inline uint32_t recomp_trunc_f32_32(uint32_t a) {
  return (uint32_t)(int32_t)recomp_bits2f32(a);
}
static inline uint64_t recomp_trunc_f32_64(uint32_t a) {
  return (uint64_t)(int64_t)recomp_bits2f32(a);
}
static inline uint32_t recomp_trunc_f64_32(uint64_t a) {
  return (uint32_t)(int32_t)recomp_bits2f64(a);
}
static inline uint64_t recomp_trunc_f64_64(uint64_t a) {
  return (uint64_t)(int64_t)recomp_bits2f64(a);
}

/* ---- boundary hooks (hand-written / generated stubs) -------------- */

struct CpuState;
typedef void (*recomp_ic_fn)(struct CpuState *restrict);
void recomp_call_indirect(struct CpuState *s, uint32_t target);
void recomp_call_indirect_ic(struct CpuState *restrict s, uint32_t target,
                             uint32_t *va_slot, recomp_ic_fn *fn_slot);
#if defined(RECOMP_CALL_IC) && RECOMP_CALL_IC && !defined(RECOMP_NO_IC)
/* Two lifted entries per hot call site (16 bytes on wasm32). Promote
 * before invoking a hit or entering the host on a miss: either can call
 * back into this site. Only the host can install a newly resolved entry.
 * Zero is never a hit, including when diagnostics suppress both fills. */
#define recomp_call_indirect(s, target)                                    \
  do {                                                                     \
    static uint32_t _rc_va0, _rc_va1;                                      \
    static recomp_ic_fn _rc_fn0, _rc_fn1;                                  \
    uint32_t _rc_t = (uint32_t)(target);                                   \
    if (__builtin_expect(_rc_t == _rc_va0 && _rc_t != 0u, 1)) {            \
      _rc_fn0((s));                                                        \
    } else if (_rc_t == _rc_va1 && _rc_t != 0u) {                          \
      recomp_ic_fn _rc_hit = _rc_fn1;                                      \
      _rc_va1 = _rc_va0; _rc_fn1 = _rc_fn0;                                \
      _rc_va0 = _rc_t; _rc_fn0 = _rc_hit;                                  \
      _rc_hit((s));                                                        \
    } else {                                                               \
      _rc_va1 = _rc_va0; _rc_fn1 = _rc_fn0;                                \
      recomp_call_indirect_ic((s), _rc_t, &_rc_va0, &_rc_fn0);             \
    }                                                                      \
  } while (0)
#endif
void recomp_jump_indirect(struct CpuState *s, uint32_t target);
/* Round 14d, the tail-jump trampoline: a guest jmp that leaves the current
 * lifted function parks its target and returns; the caller (a lifted call
 * site, the dispatcher, the host entry) runs it from its own frame. */
extern uint32_t recomp_jmp_pending, recomp_jmp_target;
void recomp_run_pending(struct CpuState *s);
void recomp_unreachable(struct CpuState *s, uint32_t va);

#ifdef __cplusplus
}
#endif
#endif /* RECOMP_RT_H */
