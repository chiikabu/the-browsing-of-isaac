/* isaac_host.h -- host boundary for the static x86 -> wasm recompilation.
 *
 * ADDRESSING MODEL: IDENTITY.
 * Guest VA == wasm linear-memory byte offset. The PE image occupies
 * [0x00400000, 0x00cfe000). A guest pointer is therefore directly
 * dereferenceable from C once the module's linear memory starts at 0, so no
 * marshalling layer exists anywhere in this file -- that is deliberate, and it
 * is the single most important property to preserve when editing.
 *
 * REQUIRED LINK FLAG: the host's own static data must live BELOW the image.
 *   emcc ... -sGLOBAL_BASE=0x1000 -sSTACK_SIZE=... -sINITIAL_MEMORY=<>=13631488>
 * with all host allocations confined to [0x1000, 0x400000). If host data is
 * allowed to land at/above 0x400000 it will silently overwrite guest .text and
 * the failure will look like a lifter bug. There is a runtime assertion for
 * this in isaac_boot_init().
 *
 * NO SILENT STUBS. Every imported symbol resolves to *something* at boot; an
 * unimplemented one resolves to a trap that logs its name and call site the
 * first time it is reached. A shim that returns 0 without saying so is how the
 * predecessors of this project shipped green lies.
 */

#ifndef ISAAC_HOST_H
#define ISAAC_HOST_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------- layout -- */

#define ISAAC_IMAGE_BASE   0x00400000u
#define ISAAC_IMAGE_SIZE   0x008fe000u          /* SizeOfImage, measured      */
#define ISAAC_IMAGE_END    (ISAAC_IMAGE_BASE + ISAAC_IMAGE_SIZE)

#define ISAAC_TEXT_VA      0x00401000u
#define ISAAC_RDATA_VA     0x00b18000u
#define ISAAC_DATA_VA      0x00bf8000u
#define ISAAC_IAT_VA       0x00b18000u          /* 650 slots, 2600 bytes      */
#define ISAAC_IAT_SLOTS    650u

#define ISAAC_ENTRY_VA     0x00aefc46u
#define ISAAC_SCRT_MAIN_VA 0x00aefac4u
#define ISAAC_MAIN_VA      0x00931050u

/* Static-initialiser tables, recovered from __scrt_common_main_seh.
 * Section-name ordering inside .CRT puts XC below XI in memory, but XI runs
 * FIRST -- see isaac_boot_run_initterms(). */
#define ISAAC_XI_START_VA  0x00b18c10u          /* .CRT$XI*  C   inits, 4     */
#define ISAAC_XI_END_VA    0x00b18c24u
#define ISAAC_XC_START_VA  0x00b18a2cu          /* .CRT$XC*  C++ inits, 117   */
#define ISAAC_XC_END_VA    0x00b18c04u
#define ISAAC_TLS_CB_VA    0x00b18c2cu          /* .CRT$XL*  callback array   */
#define ISAAC_TLS_INDEX_VA 0x00c71628u

/* ------------------------------------------------------- ADDRESS-SPACE MAP --
 *
 * THE RULE: everything the guest can write is BELOW ISAAC_GUEST_LIMIT_VA;
 * everything the host owns is ABOVE ISAAC_HOST_BASE_VA; a 1 MiB guard sits
 * between them and is never touched by either.
 *
 * This is not tidiness. There is ~7 MB of mechanically lifted code, and the
 * lifter has already seen a single wild guest write corrupt the dispatch table
 * mid-run and produce 1,429 downstream failures that were pure cascade damage.
 * A guest crash is debuggable; a corrupted dispatch table produces nonsense a
 * hundred calls later. So host state has to be somewhere a plausible wild guest
 * pointer does not reach.
 *
 * Which side the host goes on is decided by the most likely structured
 * failure: a buffer overrun off the end of .data walks UPWARD from 0x00cfe000.
 * Host state must therefore not sit immediately above the image -- an overrun
 * would land in it on the first step. Guest-owned memory goes there instead,
 * where an overrun corrupts the guest and produces a guest-shaped crash.
 *
 *   0x00000000  +-------------------------------+
 *               | null guard - never mapped     |  catches null+offset derefs
 *   0x00400000  +-------------------------------+
 *               | PE image (identity addressed) |  .text .rdata .data .rsrc
 *   0x00cfe000  +-------------------------------+
 *   0x00d00000  | guest heap (VirtualAlloc)     |  192 MiB
 *   0x0cd00000  +-------------------------------+
 *               | (spare)                       |
 *   0x0def0000  | guest stack (1 MiB, grows dn) |  = PE StackReserve, measured
 *   0x0dff0000  +-------------------------------+
 *   0x0e000000  | fake TEB / PEB / TLS array    |  guest-visible, host-written
 *   0x0f000000  | shim tokens, 622 x 16 bytes   |  guest-visible, host-written
 *   0x0ff00000  +===============================+  <- ISAAC_GUEST_LIMIT_VA
 *               | GUARD - 1 MiB, never touched  |
 *   0x10000000  +===============================+  <- ISAAC_HOST_BASE_VA
 *               | HOST ONLY: emscripten statics |  -sGLOBAL_BASE=268435456
 *               | 14.2 MB VA->fn dispatch table |
 *               | CpuState, host stack, malloc  |
 *               +-------------------------------+
 *
 * The TEB and the shim tokens are deliberately on the GUEST side: the guest
 * holds pointers to both (fs:[0] and the IAT), so they must be addressable by
 * it. They are host-written but guest-readable, and corrupting them breaks the
 * guest, not the runtime.
 */
/* Round 24f grew the guest heap from 192 MiB to 768 MiB for the preloaded sound
 * catalogue (1,557 WAV samples, 269 MB of PCM). Round 66 took it to 512 MiB and
 * round 69 to 384 MiB. Round 127 (host_snd_lazy.c) detached all 1,538 unplayed
 * sound buffers, dropping vanilla's post-boot live guest heap to 84.6 MiB and
 * peak to 88.4 MiB (147.3 MiB across a 100-item / 30-floor Mother run).
 *
 * Release 35 returns the fixed guest arena to 192 MiB and compacts the ~48.7 MiB
 * of dead gaps between heap, stack, TEB/modules/handles, shims, and the 1 MiB
 * guard so ISAAC_HOST_BASE_VA (-sGLOBAL_BASE) drops from 0x1c000000 (448 MiB)
 * to 0x0d000000 (208 MiB, -240 MiB). Heavy mods and mega-runs overflow smoothly
 * via Round 101 overflow segments in host_shims_heap.c. build_boot.py,
 * build_selftest.py, recomp_rt.h (RECOMP_GUEST_LIMIT), and oracle_replay.c
 * carry the same host base. */
/* Release 39 (#41): compact the fixed guest arena from 192 MiB to 96 MiB
 * (still >7.6 MiB above vanilla's 88.4 MiB boot peak post-Round 127) so
 * ISAAC_HOST_BASE_VA (-sGLOBAL_BASE) drops from 0x0d000000 (208 MiB) to
 * 0x07000000 (112 MiB, -96 MiB) and -sINITIAL_MEMORY halves from 256 MiB to
 * 128 MiB (2,048 pages). 2 GB Android tablets (Fire HD KFTUWI) can now
 * instantiate WebAssembly.Memory cleanly, while Mother / heavy mods overflow
 * smoothly via g_isaac_ovf[64] in host_shims_heap.c. build_boot.py,
 * build_selftest.py, recomp_rt.h (RECOMP_GUEST_LIMIT), and oracle_replay.c
 * carry the same host base. */
#define ISAAC_HEAP_VA         0x00d00000u       /* VirtualAlloc arena          */
#define ISAAC_HEAP_SIZE       0x06000000u       /* 96 MiB                      */
#define ISAAC_STACK_TOP_VA    0x06e00000u       /* guest stack grows down      */
#define ISAAC_STACK_SIZE      0x00100000u       /* PE StackReserve, measured   */

#define ISAAC_TEB_VA          0x06e00000u       /* fake TEB                    */
#define ISAAC_PEB_VA          0x06e01000u
#define ISAAC_TLS_ARRAY_VA    0x06e02000u       /* TEB+0x2c expansion slots    */
#define ISAAC_TLS_BLOCK_VA    0x06e03000u       /* TLS block copy, index 0     */
#define ISAAC_TLS_BLOCK_SIZE  0x400u

/* Module handles and kernel-object handles. Guest-side, because the guest holds
 * them, but in ranges nothing else uses so a stray handle is recognisable. */
#define ISAAC_MODULE_BASE     0x06e10000u       /* HMODULE tokens, stride 0x1000 */
#define ISAAC_MODULE_STRIDE   0x1000u
#define ISAAC_HANDLE_BASE     0x06e40000u       /* kernel objects, stride 16     */
#define ISAAC_HANDLE_STRIDE   16u
#define ISAAC_SHIM_BASE       0x06e80000u       /* one 16-byte slot per import   */
#define ISAAC_SHIM_STRIDE     16u

#define ISAAC_GUEST_LIMIT_VA  0x06f00000u       /* nothing guest above this    */
#define ISAAC_GUARD_VA        0x06f00000u
#define ISAAC_GUARD_SIZE      0x00100000u
#define ISAAC_HOST_BASE_VA    0x07000000u       /* -sGLOBAL_BASE=117440512     */

/* Round 101: the guest heap's overflow segments (host_shims_heap.c). When the
 * arena below the limit is full, the allocator takes a segment from the host's
 * own, growable heap and hands the guest blocks out of it -- above the guard,
 * which THE RULE above forbade for good reason and which is still better than
 * the alternative: the arena is committed with the wasm memory and was sized
 * to the boot's peak (round 69: 384 MiB against 350 measured), so a long run
 * or a mod with a large Lua heap got NULL from malloc and the game died on it.
 * A segment is guest memory in every sense but its address, so a pointer into
 * one has to pass the check below. Weak, so every build links whether or not
 * it carries the allocator; {lo, size} per segment. */
#define ISAAC_OVF_MAX 64u
__attribute__((weak)) uint32_t g_isaac_ovf_n;
__attribute__((weak)) uint32_t g_isaac_ovf[ISAAC_OVF_MAX][2];

/* Four direct-mapped segment hints. Tag each index with the table length
 * so adding/removing segments invalidates it. A page can contain a hole
 * or two segments, so always validate against the current row as well. */
__attribute__((weak)) uint16_t g_isaac_ovf_hint[4];
static inline const uint32_t *isaac_overflow_region(uint32_t va) {
    const uint32_t count = g_isaac_ovf_n;
    if (!count || count > ISAAC_OVF_MAX) return NULL;
    const unsigned slot = ((va >> 20) ^ (va >> 24)) & 3u;
    const unsigned hint = g_isaac_ovf_hint[slot];
    if ((hint >> 8) == count && (hint & 255u) < count) {
        const uint32_t *seg = g_isaac_ovf[hint & 255u];
        if (va - seg[0] < seg[1]) return seg;
    }
    for (unsigned i = 0; i < count; ++i) {
        const uint32_t *seg = g_isaac_ovf[i];
        if (va - seg[0] < seg[1]) {
            g_isaac_ovf_hint[slot] = (uint16_t)((count << 8) | i);
            return seg;
        }
    }
    return NULL;
}

/* True if `va` is somewhere the guest is allowed to touch. Host code uses this
 * to reject a guest-supplied pointer before dereferencing it. */
static inline int isaac_is_guest_va(uint32_t va) {
    if (va < ISAAC_GUEST_LIMIT_VA) return 1;
    return isaac_overflow_region(va) != NULL;
}

/* Exclusive end VA of the contiguous guest region containing `va`
 * ([0, ISAAC_GUEST_LIMIT_VA) or one overflow segment g_isaac_ovf[i]), or 0
 * when `va` is not guest memory. */
static inline uint32_t isaac_guest_region_end(uint32_t va) {
    if (va < ISAAC_GUEST_LIMIT_VA) return ISAAC_GUEST_LIMIT_VA;
    const uint32_t *seg = isaac_overflow_region(va);
    return seg ? seg[0] + seg[1] : 0u;
}

/* True if the non-wrapping byte range [va, va + len) lies wholly within ONE
 * contiguous guest region (the fixed arena below ISAAC_GUEST_LIMIT_VA, OR a
 * single overflow segment). Prevents ranges from bridging across host memory
 * into an overflow segment or wrapping 32-bit addresses. */
static inline int isaac_is_guest_range(uint32_t va, uint32_t len) {
    if (!len) return isaac_is_guest_va(va);
    const uint32_t end = isaac_guest_region_end(va);
    return end > va && len <= end - va;
}

/* ------------------------------------------------------- guest accessors -- */
/* Identity addressing makes these casts, not conversions. They exist so that
 * intent is greppable and so a future non-identity mode has one place to change. */

static inline void *isaac_g(uint32_t va) { return (void *)(uintptr_t)va; }
static inline uint32_t isaac_va(const void *p) { return (uint32_t)(uintptr_t)p; }

static inline uint32_t isaac_r32(uint32_t va) { return *(const uint32_t *)isaac_g(va); }
static inline void isaac_w32(uint32_t va, uint32_t v) { *(uint32_t *)isaac_g(va) = v; }
static inline uint16_t isaac_r16(uint32_t va) { return *(const uint16_t *)isaac_g(va); }
static inline void isaac_w16(uint32_t va, uint16_t v) { *(uint16_t *)isaac_g(va) = v; }
static inline uint8_t isaac_r8(uint32_t va) { return *(const uint8_t *)isaac_g(va); }

static inline int isaac_in_image(uint32_t va) {
    return va >= ISAAC_IMAGE_BASE && va < ISAAC_IMAGE_END;
}

/* --------------------------------------------------------------- CPU/ABI -- */
/* THE CPU STATE IS THE LIFTER'S, NOT OURS.
 *
 * scripts/recomp/lift/ generates recomp_state.h from the SLEIGH x86:LE:32
 * register set and every lifted function has the signature
 *     void sub_XXXXXXXX(CpuState *restrict s);
 * Defining a second, parallel register struct here would be two mechanisms
 * that happen to agree today, so this file uses the lifter's struct directly.
 * `isaac_cpu` is an alias kept only so the shim sources read consistently.
 *
 * The fallback definition below is used only when building the host layer
 * standalone (unit tests, compile checks) with no lifted module present. It
 * mirrors the generated field names exactly -- EAX/ESP/EIP/FS_OFFSET, not
 * eax/esp/eip/fs_base -- so a standalone build cannot drift from the real one.
 */
#if defined(__has_include)
#  if __has_include("recomp_state.h")
#    include "recomp_state.h"
#    define ISAAC_HAVE_LIFTER_STATE 1
#  endif
#endif

#ifndef ISAAC_HAVE_LIFTER_STATE
typedef struct CpuState {
    uint32_t EAX, ECX, EDX, EBX, ESP, EBP, ESI, EDI;
    uint16_t ES, CS, SS, DS, FS, GS;
    uint32_t FS_OFFSET, GS_OFFSET;
    uint8_t  CF, F1, PF, F3, AF, F5, ZF, SF, TF, IF, DF, OF;
    uint8_t  IOPL, NT, F15, RF, VM, AC, VIF, VIP, ID;
    uint32_t eflags;
    uint32_t EIP;
    /* Field names and sizes mirror the generated struct exactly. The SIMD and
     * x87 registers matter here because some CRT helpers use a REGISTER
     * calling convention: the _libm_sse2_*_precise family passes its argument
     * in XMM0, which is the low 8 bytes of ZMM0. */
    uint8_t  ST0[10], ST1[10], ST2[10], ST3[10];
    uint8_t  ST4[10], ST5[10], ST6[10], ST7[10];
    uint8_t  ZMM0[64], ZMM1[64], ZMM2[64], ZMM3[64];
} CpuState;
#endif

typedef CpuState isaac_cpu;

/* Argument N of a stdcall/cdecl call, counting from 0. At shim entry the guest
 * stack is [ESP]=return address, [ESP+4]=arg0, ... */
static inline uint32_t isaac_arg(const isaac_cpu *c, unsigned n) {
    return isaac_r32(c->ESP + 4u + 4u * n);
}
static inline uint32_t isaac_retaddr(const isaac_cpu *c) { return isaac_r32(c->ESP); }
static inline double isaac_arg_f64(const isaac_cpu *c, unsigned n) {
    double d;
    uint32_t lo = isaac_arg(c, n), hi = isaac_arg(c, n + 1);
    uint64_t u = ((uint64_t)hi << 32) | lo;
    __builtin_memcpy(&d, &u, 8);
    return d;
}
static inline void isaac_ret64(isaac_cpu *c, uint64_t v) {
    c->EAX = (uint32_t)v;
    c->EDX = (uint32_t)(v >> 32);
}

typedef void (*isaac_shim_fn)(isaac_cpu *restrict cpu);

typedef enum isaac_verdict {
    ISAAC_V_REAL = 0,      /* hand-written host implementation              */
    ISAAC_V_PROVIDED,      /* forwarded to musl/libc++/WebGL/OpenAL/Lua     */
    ISAAC_V_STUB,          /* deliberately inert, but LOUD on first call    */
    ISAAC_V_UNIMPLEMENTED, /* not written yet -- traps                      */
    ISAAC_V_NEVER_CALLED   /* 0 call sites measured; traps if ever reached  */
} isaac_verdict;

typedef struct isaac_import {
    const char    *dll;
    const char    *symbol;
    uint32_t       iat_slot_va;   /* where the boot path writes shim_va      */
    uint32_t       shim_va;       /* the token installed into the IAT slot   */
    uint16_t       arg_bytes;     /* stdcall purge; 0 for cdecl              */
    uint8_t        is_stdcall;
    uint8_t        verdict;       /* isaac_verdict                           */
    uint32_t       call_sites;    /* measured, for triage ordering           */
    isaac_shim_fn  fn;
} isaac_import;

extern isaac_import isaac_imports[];
extern const unsigned isaac_import_count;

/* ------------------------------------------------------- loud stub engine -- */

void isaac_log(const char *fmt, ...);
/* Report + continue. Fires once per symbol, then counts silently. */
void isaac_stub_hit(const isaac_import *imp, const isaac_cpu *cpu);
/* Report + abort. For imports whose result cannot be faked. */
void isaac_trap(const isaac_import *imp, const isaac_cpu *cpu) __attribute__((noreturn));
/* Dump every stub that was reached, with counts. Call at exit / from JS. */
void isaac_stub_report(void);
/* Everything that resolved to NULL: module names not present, and symbols
 * GetProcAddress could not supply. Printed at exit and on demand. */
void isaac_module_report(void);
/* Orderly teardown: runs atexit callbacks, prints every report, and returns.
 * Used instead of abort() so the real failure is the last thing on screen. */
void isaac_shutdown(const char *reason);

#define ISAAC_STUB_ONCE(imp, cpu)  isaac_stub_hit((imp), (cpu))

/* ------------------------------------------------------------------ boot -- */

typedef struct isaac_boot_opts {
    int   apply_relocations;   /* 0 = map at preferred base (correct here)   */
    int   run_tls_callbacks;
    int   run_initterms;
    int   verbose;
} isaac_boot_opts;

int  isaac_boot_init(const isaac_boot_opts *opts);   /* steps 1-6, stops before main */
int  isaac_boot_bind_iat(void);                      /* step 3                       */
void isaac_boot_install_teb(void);                   /* step 4                       */
int  isaac_boot_run_tls(void);                       /* step 5                       */
int  isaac_boot_run_initterms(void);                 /* step 6                       */
int  isaac_boot_call_main(int argc, char **argv);    /* step 7                       */

/* RAM-FS seeding returns 1 on success, 0 on rejection.
 * The copy API borrows data; NULL fills a nonempty file with zeroes.
 * The adopt API takes an exclusively owned, malloc-compatible buffer only on
 * success. On rejection the caller still owns it and existing bytes survive.
 * NULL data is valid only when len == 0 for adoption. Neither API keeps path. */
int isaac_fs_seed(const char *path, const uint8_t *data, uint32_t len);
int isaac_fs_seed_adopt(const char *path, uint8_t *data, uint32_t len);
int isaac_fs_seed_lazy(const char *path, uint32_t len);

/* Transfers control to a guest VA. Implemented over the lifter's VA -> wasm
 * function dispatch table (dispatch_tbl.h: g_dva/g_dfn). */
static inline const char *isaac_guest_cstr(uint32_t va, char *buf,
                                            size_t cap, const char *what) {
    /* Bounded guest->host string copy. Returns NULL when the pointer is not a
     * readable guest address (or runs past the limit). */
    if (cap < 2) return NULL;
    size_t n = 0;
    if (!va || !isaac_is_guest_va(va)) {
        isaac_log("[isaac][crt] %s: name pointer 0x%08x outside guest space",
                  what, va);
        return NULL;
    }
    while (n + 1 < cap) {
        uint8_t c = isaac_r8(va + (uint32_t)n);
        buf[n++] = (char)c;
        if (!c) return buf;
        if (!isaac_is_guest_va(va + (uint32_t)n)) {
            isaac_log("[isaac][crt] %s: string at 0x%08x runs past the guest "
                      "limit", what, va);
            return NULL;
        }
    }
    buf[cap - 1] = 0;
    return buf;
}

extern uint32_t isaac_guest_alloc(uint32_t n);
extern void     isaac_guest_free(uint32_t p);
extern void     isaac_guest_free_lua(uint32_t va);  /* untagged blocks owned by Lua */
extern uint32_t isaac_guest_realloc(uint32_t p, uint32_t n);
extern int      isaac_guest_shrink(uint32_t p, uint32_t keep);   /* round 127 */
extern void isaac_guest_call(uint32_t va, isaac_cpu *cpu);

/* THE INDIRECT-CALL CONTRACT (shared with scripts/recomp/lift/).
 *
 * The lifter resolves `call dword ptr [IAT slot]` at LIFT time into a direct
 * call to imp_<dll>__<symbol>(CpuState*), so the common case never reads the
 * IAT at runtime. But code also takes the address of an import
 * (`mov eax, [__imp_X]; call eax` -- measured, e.g. at 0x00a24ce2), and those
 * values flow into recomp_call_indirect() as ordinary 32-bit VAs. So the bytes
 * the boot path writes into the 650 IAT slots must be resolvable there too.
 *
 * isaac_resolve_shim() is that hook. recomp_call_indirect() must try it BEFORE
 * the VA -> wasm function table, because shim tokens live at 0x0F000000 and are
 * deliberately outside the image, where the function table has no entry.
 *
 * Returns the shim for a token, or NULL if `target` is an ordinary guest VA. */
isaac_import *isaac_resolve_shim(uint32_t target);

/* Runs the shim and performs the callee's own `ret [N]`. Returns 1 if handled. */
int isaac_indirect_call(uint32_t target, isaac_cpu *cpu);

/* The host-side GL cache (host_gl_cache.c, round 37): renderbuffer
 * parameters, framebuffer completeness and program locations answered from
 * what the game set, so the web build skips the synchronous GL queries. */
void isaac_glc_rb_bind(uint32_t name);
void isaac_glc_rb_storage(uint32_t fmt, uint32_t w, uint32_t h, uint32_t samples);
void isaac_glc_rb_delete(uint32_t name);
int  isaac_glc_rb_param(uint32_t pname, uint32_t *out);
void isaac_glc_tex_active(uint32_t unit);
void isaac_glc_tex_bind(uint32_t target, uint32_t name);
void isaac_glc_tex_image(uint32_t target);
void isaac_glc_tex_shape(uint32_t target, uint32_t level, uint32_t ifmt, uint32_t w, uint32_t h);   /* round 118 */
void isaac_glc_fbo_shape_mode(int on);
uint32_t isaac_glc_fbo_shape_hits(void);
void isaac_glc_tex_delete(uint32_t name);
void isaac_glc_fbo_bind(uint32_t target, uint32_t name);
void isaac_glc_fbo_attach(uint32_t target, uint32_t attachment, uint8_t kind, uint32_t name, uint32_t extra);
void isaac_glc_fbo_delete(uint32_t name);
int  isaac_glc_fbo_status(uint32_t target, uint32_t *status);
void isaac_glc_fbo_set_status(uint32_t target, uint32_t status);
int  isaac_glc_loc_get(uint32_t prog, uint8_t kind, const char *name, int32_t *loc);
void isaac_glc_loc_put(uint32_t prog, uint8_t kind, const char *name, int32_t loc);
void isaac_glc_loc_flush(uint32_t prog);
uint32_t isaac_glc_loc_gen(void);
void isaac_glc_count_readpixels(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t fmt, uint32_t bpp);
void isaac_glc_report(void);
void isaac_glc_reset(void);
int  isaac_fast_quad_pack_all(uint32_t self, uint32_t uvs_va, uint32_t quads_va, uint32_t count, uint32_t *out_dst);
int  isaac_fast_quad_pack_verify_run(uint32_t self, uint32_t uvs_va, uint32_t quads_va, uint32_t count);
void isaac_fast_quad_pack_verify_check(uint32_t lifted_dst);
int  isaac_fast_quad_flush(uint32_t self, uint32_t *out_nbytes);
int  isaac_fast_shader_bind_attribs(uint32_t shader, uint32_t base_ptr_va, uint32_t stride);
int  isaac_fast_shader_unbind_attribs(uint32_t shader);
void isaac_gl_fast_report(void);
/* Round 49: stb_vorbis's imdct butterfly, bit-exact on guest memory (host_fastpath.c) */
void isaac_fast_imdct_r_loop(uint32_t lim, uint32_t e_va, uint32_t d0, uint32_t k_off, uint32_t a_va, uint32_t k1);
void isaac_fast_imdct_r_loop_range(uint32_t lim, uint32_t e_va, uint32_t d0, uint32_t k_off, uint32_t *lo, uint32_t *len);
int  isaac_fast_imdct_r_loop_ok(uint32_t lim, uint32_t e_va, uint32_t d0, uint32_t k_off, uint32_t a_va, uint32_t k1, uint32_t *lo, uint32_t *len);
void isaac_fast_inverse_mdct(uint32_t buf_va, uint32_t n, uint32_t f_va, uint32_t bt);   /* round 50 */
int  isaac_fast_inverse_mdct_ok(uint32_t buf_va, uint32_t n, uint32_t f_va, uint32_t bt);
/* Pure pair loop 0x00aa27b0..0x00aa27f6; zero rejects without guest/output writes. */
uint32_t isaac_fast_aa2580_pairs(uint32_t frame, uint32_t right, uint32_t source_offset,
                                uint32_t index, uint32_t zero_bits, uint32_t *last_bits);
/* libvorbis mdct_bitreverse's lookup, checked before the lifted body runs */
int  isaac_fast_vorbis_bitrev_ok(uint32_t init_va, uint32_t x_va);
int  isaac_fast_quad_copy_ok(uint32_t self_va, uint32_t src_va);
void isaac_fast_quad_copy(uint32_t self_va, uint32_t src_va);
int  isaac_fast_copy44_ok(uint32_t self_va, uint32_t src_va);
void isaac_fast_copy44(uint32_t self_va, uint32_t src_va);
int  isaac_fast_copy36_ok(uint32_t self_va, uint32_t src_va);
void isaac_fast_copy36(uint32_t self_va, uint32_t src_va);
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
/* Wave 2+3 fastpaths (host_fastpath.c / host_shims_forward.c) */
int      isaac_fast_has_collectible(uint32_t self, int32_t id, uint32_t ignore_mod);
int      isaac_fast_kage_alloc(isaac_cpu *s);
int      isaac_fast_6a8120(float x, uint32_t *out);
int      isaac_fast_get_render_z(uint32_t self, uint32_t *out);
int      isaac_fast_sp_copy(uint32_t dst, uint32_t src);
int      isaac_fast_sp_dtor(uint32_t self);
int      isaac_fast_sp_assign(uint32_t dst, uint32_t src);
void     isaac_fast_texmap_invalidate(void);
int      isaac_fast_a66e30(uint32_t self, uint32_t tex_ptr);
int      isaac_fast_roomdesc_init(uint32_t ptr, uint32_t count);
int      isaac_fast_anm2_get_tex(uint32_t self, uint32_t out);
int      isaac_fast_anm2_render_layer_skip(uint32_t layer, uint32_t frame, uint32_t anm2);
void     isaac_fast_entity_quad_snap(uint32_t quad_va, uint32_t s1_bits, uint32_t s2_bits);
int      isaac_fast_entitylist_find_z_slot(uint32_t list_va, uint32_t ent_va, uint32_t *out_idx);
int      isaac_fast_vorbis_interleave(int32_t channels, uint32_t buf_va, int32_t num_c,
                                      uint32_t data_pp, int32_t d_offset, int32_t len);
typedef int (*isaac_vorbis_get8_fn)(isaac_cpu *cpu, uint32_t f_va);
int      isaac_vorbis_guest_get8(isaac_cpu *cpu, uint32_t f_va);
int      isaac_fast_vorbis_finish_frame(uint32_t f_va, int32_t len, int32_t left, int32_t right,
                                        int32_t *ret_out);
int      isaac_fast_vorbis_compute_floor1(uint32_t f_va, uint32_t map_va, int32_t ch, int32_t n,
                                          uint32_t output_va, uint32_t finalY_va, int32_t *ret_out);
int      isaac_fast_vorbis_decode_residue(uint32_t f_va, uint32_t res_bufs_va, int32_t ch,
                                          int32_t n2, uint32_t rn, uint32_t dnd_va,
                                          isaac_cpu *cpu, isaac_vorbis_get8_fn refill_fn);
int      isaac_fast_vorbis_decode_packet_rest(uint32_t f_va, uint32_t len_out_va, uint32_t m_va,
                                              int32_t left_start, int32_t left_end,
                                              int32_t right_start, int32_t right_end,
                                              uint32_t p_left_va, isaac_cpu *cpu,
                                              isaac_vorbis_get8_fn refill_fn, int32_t *eax_out);
void    *isaac_fast_vorbis_res_snap(uint32_t f_va, uint32_t out0_va, uint32_t out1_va, int32_t n2);
void     isaac_fast_vorbis_res_restore(const void *vp);
int      isaac_fast_vorbis_res_equal(const void *vp);
void    *isaac_fast_vorbis_pkt_snap(uint32_t f_va, uint32_t len_out_va, uint32_t p_left_va,
                                    uint32_t m_va);
void     isaac_fast_vorbis_pkt_restore(const void *vp);
int      isaac_fast_vorbis_pkt_equal(const void *vp);
void     isaac_audio_pcm_to_f32(const uint8_t *pcm, uint32_t frames, int channels, int bits,
                                float *ch0, float *ch1);
void     isaac_audio_clock_invalidate(void);
void     isaac_audio_clock_seed(double now_ms);
uint64_t isaac_time_qpc_ns(void);
int  isaac_editfile_gate(uint32_t menu_va);   /* round 52 */
void isaac_gl_quad_census(uint32_t *quad_draws, uint32_t *other_blocks, uint32_t *pattern);   /* round 53 */

/* Round 95 (host_shims_eh.c): a C++ throw caught the way the image catches it.
 * isaac_eh_plan walks the fs:[0] chain and the image's own EH tables without
 * touching anything; isaac_eh_tail runs the ten catch continuations Ghidra did
 * not make functions; isaac_eh_throw carries a catch out or returns untouched. */
#define ISAAC_EH_NESTED 16
typedef struct {
    uint32_t node, ebp, funcinfo, handler, disp, adjectives, ptype, mdisp;
    int32_t  state, try_low, try_high;
    uint32_t n_nested;
    uint32_t nested_node[ISAAC_EH_NESTED], nested_funcinfo[ISAAC_EH_NESTED];
    int32_t  nested_state[ISAAC_EH_NESTED];
} isaac_eh_plan_t;
uint32_t isaac_eh_funcinfo(uint32_t handler);
int  isaac_eh_plan(uint32_t fs0, uint32_t throwinfo, uint32_t esp_limit, isaac_eh_plan_t *p);
int  isaac_eh_tail(uint32_t cont, isaac_cpu *c);
void isaac_eh_throw(isaac_cpu *restrict cpu);

/* host_gl_lazy.c (round 97): a large texture reaches the GPU when first used.
 * The upload callback receives the deferred glTexImage2D's arguments and one
 * band of rows (round 97d): px NULL allocates the level with no pixels; else
 * rows [y, y + rows) of it -- the whole level when y is 0 and rows is h. */
typedef void (*isaac_lazy_upload_fn)(uint32_t target, uint32_t level, uint32_t ifmt, uint32_t w, uint32_t h,
                                     uint32_t border, uint32_t format, uint32_t type,
                                     uint32_t y, uint32_t rows, const uint8_t *px);
/* where a decode stands in a code: the next byte, and the run it is inside */
typedef struct { size_t p; uint32_t left, value; uint8_t repeat; } isaac_lazy_cursor;
int    isaac_lazy_tex_enabled(void);
int    isaac_lazy_gray(const uint8_t *px, uint32_t npix);
size_t isaac_lazy_encode(const uint8_t *px, uint32_t npix, int gray, uint8_t *out);
int    isaac_lazy_decode(const uint8_t *code, size_t len, int gray, uint8_t *px, uint32_t npix);
int    isaac_lazy_decode_next(const uint8_t *code, size_t len, int gray, isaac_lazy_cursor *c,
                              uint8_t *px, uint32_t npix);
void   isaac_lazy_set_band(uint32_t bytes);
int    isaac_lazy_tex_pending(uint32_t name);
void   isaac_lazy_tex_drop(uint32_t name);
int    isaac_lazy_tex_defer(uint32_t name, uint32_t target, uint32_t level, uint32_t ifmt, uint32_t w, uint32_t h,
                            uint32_t border, uint32_t format, uint32_t type, const uint8_t *px);
int    isaac_lazy_tex_materialize(uint32_t name, isaac_lazy_upload_fn up);
void   isaac_lazy_tex_stats(uint32_t *pending, uint32_t *deferred, uint32_t *materialized, uint32_t *refused,
                            uint64_t *held, uint64_t *raw_pending);
void   isaac_lazy_tex_report(void);
/* Release 32 (host_gl_lazy.c / host_preload.c / host_shims_fs.c): zero-wait
 * opportunistic per-floor seed/stage preloader + idle GPU texture drip. */
typedef struct isaac_lazy_drip_stats {
    uint32_t floor_gen;
    uint32_t drip_count;
    uint32_t drip_skipped_busy;
    uint32_t drip_skipped_lowram;
    uint64_t drip_bytes;
    double   drip_ms;
} isaac_lazy_drip_stats;
void   isaac_gl_lazy_on_floor(uint32_t floor_gen);
int    isaac_gl_lazy_drip(double frame_budget_remaining_ms);
void   isaac_gl_lazy_drip_stats(isaac_lazy_drip_stats *out);
int    isaac_preload_tick(void);
void   isaac_preload_reset(void);
int    isaac_fs_archive_lookup(const char *rel_path, const char **src_out,
                               uint32_t *off_out, uint32_t *size_out);
uint32_t isaac_fs_archive_file_size(const char *src);
int    isaac_fs_window_resident(const char *src, uint32_t win_off);
/* Release 33 (host_shims_win.c / host_lua.c): display-aware VSync pacing,
 * interactive Win32 limiter bypass, and odd-frame Lua GC scheduling. */
int    isaac_web_frame_limiter_skip(void);
int    isaac_render_gate_next_is_heavy(void);
/* round 118: an image the game's loader returned is kept past its last user (host_img_keep.c) */
uint64_t isaac_gl_tex_image_bytes(void);
void   isaac_img_keep_reset(uint64_t budget_bytes, double idle_ms);
void   isaac_img_keep_counts(uint32_t out[6], uint64_t *bytes);
int    isaac_img_keep_note(uint32_t img, uint64_t bytes, double now_ms,
                           int (*hold)(void *, uint32_t), void (*drop)(void *, uint32_t), void *ctx);
void   isaac_img_keep_report(void);

/* host_snd_lazy.c (round 98): a sound sample's PCM is read when it is first
 * played. The lift patches in SampleSourceWav's loader (0x00a7b6a0) call
 * begin (pass 2's header-only flag) and fill_target (a fill's allocation and
 * early return); the alBufferData shim calls fill, guest_free calls freed. */
typedef int (*isaac_snd_filler)(isaac_cpu *cpu, uint32_t ptr, uint32_t size, const char *path);
int      isaac_snd_lazy_enabled(void);
void     isaac_snd_lazy_set_mode(int on);
uint32_t isaac_snd_lazy_begin(uint32_t this_va, uint32_t path_va, uint32_t size);
uint32_t isaac_snd_fill_target(void);
int      isaac_snd_lazy_record(uint32_t ptr, uint32_t size, const char *path);
int      isaac_snd_lazy_find(uint32_t ptr, uint32_t *size);
uint32_t isaac_snd_lazy_pending(void);
void     isaac_snd_lazy_freed(uint32_t p, uint32_t n);
void     isaac_snd_lazy_fill(isaac_cpu *cpu, uint32_t va, uint32_t n);
void     isaac_snd_lazy_set_filler(isaac_snd_filler f);
void     isaac_snd_lazy_stats(uint32_t *pending, uint32_t *deferred, uint32_t *filled, uint32_t *forgotten,
                              uint32_t *failed, uint64_t *bytes_pending, uint64_t *bytes_filled);
void     isaac_snd_lazy_report(void);
void     isaac_snd_verify_arm(void);
void     isaac_snd_verify_set_mode(int on);
/* Round 127: a recorded buffer gives its heap space back (detached) until it is
 * first played; the alBufferData shim asks `source` where an upload's bytes are,
 * guest_free calls `release` once a free is done. */
uint32_t isaac_snd_lazy_source(isaac_cpu *cpu, uint32_t va, uint32_t n);
void     isaac_snd_lazy_release(void);
void     isaac_snd_lazy_set_detach(int on);
uint32_t isaac_snd_lazy_detached(void);
int      isaac_guest_mark_lazy(uint32_t p);
extern uint32_t g_isaac_snd_scan_all;

/* Issue #31 (host_shims_crt.c; lift_patches.py BLOCK_PATCHES): guard
 * GameState / ItemPool / RerunState deserialization against modded or corrupt
 * save streams so a bad gamestate*.dat can never hard-lock a save. */
#define ISAAC_GAMESTATE_MAX_ELEMS  (1u << 20)
#define ISAAC_GAMESTATE_MAX_BYTES  (16u << 20)
int      isaac_gamestate_count_ok(uint32_t site_va, uint32_t read_bytes,
                                  uint32_t count, uint32_t elem_bytes);
void     isaac_gamestate_load_reject(uint32_t site_va, const char *what);
uint32_t isaac_gamestate_rejects(void);
void     isaac_gamestate_reset_rejects(void);

#ifdef __cplusplus
}
#endif
#endif /* ISAAC_HOST_H */
