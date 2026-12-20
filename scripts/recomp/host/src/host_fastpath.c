/* host_fastpath.c -- exact host implementations of the deterministic leaf
 * functions that dominate the boot (round 12 profile: PNG row unfilter 37%,
 * zlib adler32 8.7%, texture premultiply 8% of 6.7 G lifted instructions at
 * ~12 MIPS). Each is a pure function of its inputs with a spec-fixed result
 * (PNG filter algorithms, RFC 1950 Adler-32, a table lookup), so a host
 * implementation is output-identical to the lifted one; the wrapper that
 * lift_patches.py installs around the lifted body (WRAP_PATCHES) can also
 * run both and compare (ISAAC_FASTPATH_VERIFY=1), or fall back to the
 * lifted body entirely (ISAAC_FASTPATH=0).
 *
 * Everything operates on GUEST memory through isaac_g(): the buffers are
 * the game's, in the guest arena, exactly as the lifted code would touch
 * them. */

#include "isaac_host.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#ifdef __wasm_simd128__
#include <wasm_simd128.h>
#endif

static int fastpath_mode(void) {          /* 0 = lifted only, 1 = host, 2 = verify both */
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("ISAAC_FASTPATH");
        const char *vf = getenv("ISAAC_FASTPATH_VERIFY");
        v = (e && *e == '0') ? 0 : 1;
        if (vf && *vf && *vf != '0') v = 2;
    }
    return v;
}
int isaac_fastpath_mode(void) { return fastpath_mode(); }

/* Both ends can be guest addresses with a host allocation in between. */
static inline int fast_guest_ok(uint32_t va, uint32_t n) {
    return va >= 0x1000u && n <= UINT32_MAX - va && isaac_is_guest_range(va, n);
}

/* Round 49: stb_vorbis's imdct_step3_inner_r_loop (0x00aa3270), the inner
 * butterfly of the inverse MDCT the engine runs for every 64 KB music chunk
 * (two streams) and every sound effect it decodes. The 6x profile put the
 * vorbis decode at about 5 % of a frame, this loop 1.2 %. The compiled
 * function is MSVC's rendering of the public-domain source:
 *
 *   for (i = lim >> 2; i > 0; --i) {                 // e0 = e + d0, e2 = e0 + k_off
 *     k00_20 = e0[-0] - e2[-0]; k01_21 = e0[-1] - e2[-1];
 *     e0[-0] += e2[-0]; e0[-1] += e2[-1];
 *     e2[-0] = k00_20 * A[0] - k01_21 * A[1];
 *     e2[-1] = k01_21 * A[0] + k00_20 * A[1];
 *     A += k1;                                         // three more pairs, then e0 -= 8, e2 -= 8
 *   }
 *
 * Every operation is an IEEE single multiply, add or subtract in the same
 * association as the x86 code (products first, then the sum or difference),
 * so the results are bit-identical; ISAAC_FASTPATH_VERIFY=1 compares them
 * against the lifted body on the game's own data. lim, e are the register
 * arguments (ecx, edx), d0 / k_off / A / k1 the stack arguments. */
static void imdct_r_loop_ptr(int lim, float *e, int i_off, int k_off, const float *A, int k1) {
    int n = lim >> 2;
    float *e2 = e + i_off + k_off;                              /* pfVar4: e2 = e + d0 + k_off */
    float *e0 = e2 - k_off - 2;                                 /* pfVar3: e0[2] is the source's e0[-0] */
#ifdef __wasm_simd128__
    if (k_off <= -8 || k_off >= 8) {
        for (; n > 0; --n) {
            const float *A1 = A + k1;
            const float *A2 = A1 + k1;
            const float *A3 = A2 + k1;
            v128_t v0 = wasm_v128_load(e0 - 1);
            v128_t v2 = wasm_v128_load(e2 - 3);
            v128_t d  = wasm_f32x4_sub(v0, v2);
            v128_t ds = wasm_i32x4_shuffle(d, d, 1, 0, 3, 2);
            v128_t ae = wasm_f32x4_make(A1[0], A1[0], A[0], A[0]);
            v128_t ao = wasm_f32x4_make(A1[1], -A1[1], A[1], -A[1]);
            wasm_v128_store(e0 - 1, wasm_f32x4_add(v0, v2));
            wasm_v128_store(e2 - 3, wasm_f32x4_add(wasm_f32x4_mul(d, ae), wasm_f32x4_mul(ds, ao)));

            v0 = wasm_v128_load(e0 - 5);
            v2 = wasm_v128_load(e2 - 7);
            d  = wasm_f32x4_sub(v0, v2);
            ds = wasm_i32x4_shuffle(d, d, 1, 0, 3, 2);
            ae = wasm_f32x4_make(A3[0], A3[0], A2[0], A2[0]);
            ao = wasm_f32x4_make(A3[1], -A3[1], A2[1], -A2[1]);
            wasm_v128_store(e0 - 5, wasm_f32x4_add(v0, v2));
            wasm_v128_store(e2 - 7, wasm_f32x4_add(wasm_f32x4_mul(d, ae), wasm_f32x4_mul(ds, ao)));
            A = A3 + k1;
            e0 -= 8; e2 -= 8;
        }
        return;
    }
#endif
    for (; n > 0; --n) {
        float k00, k01;
        const float *A1, *A2, *A3;
        k00 = e0[2] - e2[0];  k01 = e0[1] - e2[-1];
        e0[2] = e2[0] + e0[2];  e0[1] = e0[1] + e2[-1];
        e2[0]  = k00 * A[0] - k01 * A[1];
        A1 = A + k1;
        e2[-1] = k00 * A[1] + k01 * A[0];
        k00 = e0[0] - e2[-2];  k01 = e0[-1] - e2[-3];
        e0[0] = e0[0] + e2[-2];  e0[-1] = e0[-1] + e2[-3];
        e2[-2] = k00 * A1[0] - k01 * A1[1];
        A2 = A1 + k1;
        e2[-3] = k00 * A1[1] + k01 * A1[0];
        k00 = e0[-2] - e2[-4];  k01 = e0[-3] - e2[-5];
        e0[-2] = e0[-2] + e2[-4];  e0[-3] = e0[-3] + e2[-5];
        e2[-4] = k00 * A2[0] - k01 * A2[1];
        A3 = A2 + k1;
        e2[-5] = k00 * A2[1] + k01 * A2[0];
        k00 = e0[-4] - e2[-6];  k01 = e0[-5] - e2[-7];
        e0[-4] = e0[-4] + e2[-6];  e0[-5] = e0[-5] + e2[-7];
        e2[-6] = k00 * A3[0] - k01 * A3[1];
        e2[-7] = k00 * A3[1] + k01 * A3[0];
        A = A3 + k1;
        e0 -= 8; e2 -= 8;
    }
}

void isaac_fast_imdct_r_loop(uint32_t lim, uint32_t e_va, uint32_t d0, uint32_t k_off,
                             uint32_t a_va, uint32_t k1) {
    imdct_r_loop_ptr((int)lim, (float *)isaac_g(e_va), (int)d0, (int)k_off,
                     (const float *)isaac_g(a_va), (int)k1);
}

/* Round 50: the whole of stb_vorbis's inverse_mdct (0x00aa38a0) -- the
 * function the round-49 butterfly belongs to, 2.3 % of a 6x frame on its
 * own and about 4 % with its helpers. It is transcribed from the Ghidra
 * decompile statement by statement (the compiler's own operation order,
 * so every single-precision product, sum and difference rounds where the
 * binary's does), the helper loops included: iter0 (0x00aa30a0), the r loop
 * (0x00aa3270, round 49), the s loop (0x00aa3430) and ld654 (0x00aa3620).
 * Calling convention: buffer in ecx, n in edx, (f, blocktype) on the
 * stack, a plain ret. The original keeps its n/2-float scratch either on
 * the stack (alloca, when no alloc_buffer is installed: the host uses its
 * own scratch then) or, as the engine has it, in the vorb's alloc_buffer
 * at temp_offset - n/2*4 (temp_alloc; the host writes the same guest
 * bytes the original would, and leaves temp_offset as the original does:
 * taken and given back). A block that would not fit (temp_offset - size
 * below setup_offset: the original dereferences NULL) is left to the
 * lifted body. The output is the n floats at buffer, which the verify mode
 * compares against the lifted body. The vorb layout it reads:
 * +0x60 alloc_buffer, +0x68 setup_offset, +0x6c temp_offset,
 * +0x43c A[2], +0x444 B[2], +0x44c C[2], +0x45c bit_reverse[2]. */
#define IMDCT_MAX_N 8192u
static float g_imdct_buf2[IMDCT_MAX_N / 2];

static int imdct_ilog(int n) {           /* stb_vorbis ilog: floor(log2 n) + 1, 0 for n <= 0 */
    static const signed char log2_4[16] = { 0,1,2,2,3,3,3,3,4,4,4,4,4,4,4,4 };
    if (n < (1 << 14)) {
        if (n < (1 << 4)) return n < 0 ? 0 : log2_4[n];
        if (n < (1 << 9)) return 5 + log2_4[n >> 5];
        return 10 + log2_4[n >> 10];
    }
    if (n < (1 << 24)) {
        if (n < (1 << 19)) return 15 + log2_4[n >> 15];
        return 20 + log2_4[n >> 20];
    }
    if (n < (1 << 29)) return 25 + log2_4[n >> 25];
    if (n < (1 << 31)) return 30 + log2_4[n >> 30];
    return 0;
}

static void imdct_iter0_loop(int cnt, float *e, int i_off, int k_off, const float *A) {
    float *e2 = e + i_off + k_off;
    float *e0 = e2 - k_off - 2;
    int i;
#ifdef __wasm_simd128__
    if (k_off <= -8 || k_off >= 8) {
        for (i = cnt >> 2; i > 0; --i) {
            v128_t v0 = wasm_v128_load(e0 - 1);
            v128_t v2 = wasm_v128_load(e2 - 3);
            v128_t d  = wasm_f32x4_sub(v0, v2);
            v128_t ds = wasm_i32x4_shuffle(d, d, 1, 0, 3, 2);
            v128_t ae = wasm_f32x4_make(A[8], A[8], A[0], A[0]);
            v128_t ao = wasm_f32x4_make(A[9], -A[9], A[1], -A[1]);
            wasm_v128_store(e0 - 1, wasm_f32x4_add(v0, v2));
            wasm_v128_store(e2 - 3, wasm_f32x4_add(wasm_f32x4_mul(d, ae), wasm_f32x4_mul(ds, ao)));

            v0 = wasm_v128_load(e0 - 5);
            v2 = wasm_v128_load(e2 - 7);
            d  = wasm_f32x4_sub(v0, v2);
            ds = wasm_i32x4_shuffle(d, d, 1, 0, 3, 2);
            ae = wasm_f32x4_make(A[24], A[24], A[16], A[16]);
            ao = wasm_f32x4_make(A[25], -A[25], A[17], -A[17]);
            wasm_v128_store(e0 - 5, wasm_f32x4_add(v0, v2));
            wasm_v128_store(e2 - 7, wasm_f32x4_add(wasm_f32x4_mul(d, ae), wasm_f32x4_mul(ds, ao)));
            A += 32; e2 -= 8; e0 -= 8;
        }
        return;
    }
#endif
    for (i = cnt >> 2; i > 0; --i) {
        float k00, k01;
        k00 = e0[2] - e2[0];  k01 = e0[1] - e2[-1];
        e0[2] = e2[0] + e0[2];  e0[1] = e0[1] + e2[-1];
        e2[0]  = k00 * A[0] - k01 * A[1];
        e2[-1] = k01 * A[0] + k00 * A[1];
        k00 = e0[0] - e2[-2];  k01 = e0[-1] - e2[-3];
        e0[0] = e0[0] + e2[-2];  e0[-1] = e0[-1] + e2[-3];
        e2[-2] = k00 * A[8] - k01 * A[9];
        e2[-3] = k01 * A[8] + k00 * A[9];
        k00 = e0[-2] - e2[-4];  k01 = e0[-3] - e2[-5];
        e0[-2] = e0[-2] + e2[-4];  e0[-3] = e0[-3] + e2[-5];
        e2[-4] = k00 * A[16] - k01 * A[17];
        e2[-5] = k01 * A[16] + k00 * A[17];
        k00 = e0[-4] - e2[-6];  k01 = e0[-5] - e2[-7];
        e0[-4] = e2[-6] + e0[-4];  e0[-5] = e0[-5] + e2[-7];
        e2[-6] = k00 * A[24] - k01 * A[25];
        e2[-7] = k01 * A[24] + k00 * A[25];
        A += 32; e2 -= 8; e0 -= 8;
    }
}

static void imdct_r_loop(int lim, float *e, int i_off, int k_off, const float *A, int k1) {
    imdct_r_loop_ptr(lim, e, i_off, k_off, A, k1);
}

static void imdct_s_loop(int cnt, float *e, int i_off, int k_off, const float *A, int k1, int k0) {
    const float A0 = A[0], A1 = A[1], A2 = A[k1], A3 = A[k1 + 1],
                A4 = A[k1 * 2], A5 = A[k1 * 2 + 1], A6 = A[k1 * 3], A7 = A[k1 * 3 + 1];
    float *e2 = e + i_off + k_off;
    float *e0 = e2 - k_off - 2;
#ifdef __wasm_simd128__
    if (k_off <= -8 || k_off >= 8) {
        const v128_t ae_hi = wasm_f32x4_make(A2, A2, A0, A0);
        const v128_t ao_hi = wasm_f32x4_make(A3, -A3, A1, -A1);
        const v128_t ae_lo = wasm_f32x4_make(A6, A6, A4, A4);
        const v128_t ao_lo = wasm_f32x4_make(A7, -A7, A5, -A5);
        for (; cnt > 0; --cnt) {
            v128_t v0 = wasm_v128_load(e0 - 1);
            v128_t v2 = wasm_v128_load(e2 - 3);
            v128_t d  = wasm_f32x4_sub(v0, v2);
            v128_t ds = wasm_i32x4_shuffle(d, d, 1, 0, 3, 2);
            wasm_v128_store(e0 - 1, wasm_f32x4_add(v0, v2));
            wasm_v128_store(e2 - 3, wasm_f32x4_add(wasm_f32x4_mul(d, ae_hi), wasm_f32x4_mul(ds, ao_hi)));

            v0 = wasm_v128_load(e0 - 5);
            v2 = wasm_v128_load(e2 - 7);
            d  = wasm_f32x4_sub(v0, v2);
            ds = wasm_i32x4_shuffle(d, d, 1, 0, 3, 2);
            wasm_v128_store(e0 - 5, wasm_f32x4_add(v0, v2));
            wasm_v128_store(e2 - 7, wasm_f32x4_add(wasm_f32x4_mul(d, ae_lo), wasm_f32x4_mul(ds, ao_lo)));
            e2 -= k0; e0 -= k0;
        }
        return;
    }
#endif
    for (; cnt > 0; --cnt) {
        float k00, k01;
        k00 = e0[2] - e2[0];  k01 = e0[1] - e2[-1];
        e0[2] = e0[2] + e2[0];  e0[1] = e0[1] + e2[-1];
        e2[0]  = k00 * A0 - k01 * A1;
        e2[-1] = k00 * A1 + k01 * A0;
        k00 = e0[0] - e2[-2];  k01 = e0[-1] - e2[-3];
        e0[0] = e0[0] + e2[-2];  e0[-1] = e0[-1] + e2[-3];
        e2[-2] = k00 * A2 - k01 * A3;
        e2[-3] = k00 * A3 + k01 * A2;
        k00 = e0[-2] - e2[-4];  k01 = e0[-3] - e2[-5];
        e0[-2] = e0[-2] + e2[-4];  e0[-3] = e0[-3] + e2[-5];
        e2[-4] = k00 * A4 - k01 * A5;
        e2[-5] = k00 * A5 + k01 * A4;
        k00 = e0[-4] - e2[-6];  k01 = e0[-5] - e2[-7];
        e0[-4] = e0[-4] + e2[-6];  e0[-5] = e0[-5] + e2[-7];
        e2[-6] = k00 * A6 - k01 * A7;
        e2[-7] = k00 * A7 + k01 * A6;
        e2 -= k0; e0 -= k0;
    }
}

static void imdct_ld654_loop(int cnt, float *e, int i_off, const float *A, int base_n) {
    const float A2 = A[base_n >> 3];
    float *z = e + i_off;
    float *base = z - 16 * cnt;
    for (; base < z; z -= 16) {
        float f13, f10, f4, f6, f17, f11, f7, f14, f15, f12, f5, f8, f18, f20, f16, f21, f9, f19;
        f13 = z[-1] - z[-9];
        f10 = z[-9] + z[-1];
        f4 = z[0] - z[-8];
        f6 = z[-8] + z[0];
        f17 = z[-3] - z[-11];
        f11 = z[-11] + z[-3];
        f7 = z[-2] - z[-10];
        f14 = z[-10] + z[-2];
        f15 = z[-14] - z[-6];
        f12 = z[-6] + z[-14];
        f5 = (f17 + f7) * A2;
        f8 = z[-5] - z[-13];
        f18 = (f17 - f7) * A2;
        f7 = z[-12] - z[-4];
        f20 = z[-4] + z[-12];
        f17 = z[-7] - z[-15];
        f16 = z[-15] + z[-7];
        f21 = z[-13] + z[-5];
        f9 = f6 - f20;
        f20 = f20 + f6;
        f19 = (f17 + f15) * A2;
        f17 = (f15 - f17) * A2;
        f6 = f12 + f14;
        f14 = f14 - f12;
        f12 = f11 - f16;
        f16 = f16 + f11;
        z[0] = f6 + f20;
        z[-2] = f20 - f6;
        f6 = f10 - f21;
        f21 = f21 + f10;
        z[-4] = f12 + f9;
        z[-6] = f9 - f12;
        f9 = f4 + f8;
        f4 = f4 - f8;
        z[-1] = f16 + f21;
        z[-3] = f21 - f16;
        z[-7] = f6 + f14;
        f12 = f19 + f5;
        z[-5] = f6 - f14;
        f5 = f5 - f19;
        f14 = f18 - f17;
        f17 = f17 + f18;
        z[-8] = f12 + f9;
        z[-10] = f9 - f12;
        z[-12] = f14 + f4;
        z[-14] = f4 - f14;
        f4 = f13 + f7;
        f13 = f13 - f7;
        z[-9] = f17 + f4;
        z[-11] = f4 - f17;
        z[-13] = f13 - f5;
        z[-15] = f13 + f5;
    }
}

/* may the host inverse_mdct run? a power-of-two n in the codec's range, a
 * blocktype of 0 or 1, the stack (alloca) scratch path, and every table
 * inside guest memory */
int isaac_fast_inverse_mdct_ok(uint32_t buf_va, uint32_t n, uint32_t f_va, uint32_t bt) {
    uint32_t n2, n4, n8, a, b, c, br;
    if (n < 64u || n > IMDCT_MAX_N || (n & (n - 1u)) || bt > 1u) return 0;
    if (!fast_guest_ok(f_va, 0x464u + bt * 4u)) return 0;
    n2 = n >> 1; n4 = n >> 2; n8 = n >> 3;
    {   /* alloc_buffer installed: the scratch is guest memory at temp_offset - n2*4 */
        uint32_t ab = *(const uint32_t *)isaac_g(f_va + 0x60u);
        if (ab) {
            int32_t so = *(const int32_t *)isaac_g(f_va + 0x68u), to = *(const int32_t *)isaac_g(f_va + 0x6cu);
            int64_t off = (int64_t)to - n2 * 4u;
            if (off < so || off < 0 || !fast_guest_ok(ab, (uint32_t)to)) return 0;
        }
    }
    a = *(const uint32_t *)isaac_g(f_va + 0x43cu + bt * 4u);
    b = *(const uint32_t *)isaac_g(f_va + 0x444u + bt * 4u);
    c = *(const uint32_t *)isaac_g(f_va + 0x44cu + bt * 4u);
    br = *(const uint32_t *)isaac_g(f_va + 0x45cu + bt * 4u);
    return fast_guest_ok(buf_va, n * 4u) && fast_guest_ok(a, n2 * 4u)
        && fast_guest_ok(b, n2 * 4u) && fast_guest_ok(c, n4 * 4u)
        && fast_guest_ok(br, n8 * 2u);
}

void isaac_fast_inverse_mdct(uint32_t buf_va, uint32_t n_u, uint32_t f_va, uint32_t bt) {
    const int n = (int)n_u, n2 = n >> 1, n4 = n >> 2, n8 = n >> 3;
    float *buffer = (float *)isaac_g(buf_va);
    float *buf2 = g_imdct_buf2;
    {
        uint32_t ab = *(const uint32_t *)isaac_g(f_va + 0x60u);
        if (ab) {
            int32_t to = *(const int32_t *)isaac_g(f_va + 0x6cu);
            buf2 = (float *)isaac_g(ab + (uint32_t)(to - (int32_t)((uint32_t)n2 * 4u)));
        }
    }
    const float *A = (const float *)isaac_g(*(const uint32_t *)isaac_g(f_va + 0x43cu + bt * 4u));
    const float *B = (const float *)isaac_g(*(const uint32_t *)isaac_g(f_va + 0x444u + bt * 4u));
    const float *C = (const float *)isaac_g(*(const uint32_t *)isaac_g(f_va + 0x44cu + bt * 4u));
    const uint16_t *bitrev = (const uint16_t *)isaac_g(*(const uint32_t *)isaac_g(f_va + 0x45cu + bt * 4u));
    int ld, l, lim, bound;

    /* step 1: twiddle the input into the scratch, in two halves */
    {
        float *d = buf2 + n2 - 2;
        const float *AA = A;
        const float *e = buffer;
        const float *e_stop = buffer + n2;
#ifdef __wasm_simd128__
        const v128_t sgn_odd  = wasm_u32x4_const(0u, 0x80000000u, 0u, 0x80000000u);
        const v128_t sgn_even = wasm_u32x4_const(0x80000000u, 0u, 0x80000000u, 0u);
        for (; e != e_stop; e += 8, AA += 4, d -= 4) {
            v128_t ea = wasm_v128_load(e);
            v128_t eb = wasm_v128_load(e + 4);
            v128_t a4 = wasm_v128_load(AA);
            v128_t ev = wasm_i32x4_shuffle(eb, ea, 2, 0, 6, 4);
            v128_t ew = wasm_i32x4_shuffle(eb, ea, 0, 2, 4, 6);
            v128_t ae = wasm_i32x4_shuffle(a4, a4, 2, 2, 0, 0);
            v128_t ao = wasm_v128_xor(wasm_i32x4_shuffle(a4, a4, 3, 3, 1, 1), sgn_odd);
            wasm_v128_store(d - 2, wasm_f32x4_add(wasm_f32x4_mul(ae, ev), wasm_f32x4_mul(ao, ew)));
        }
        e = buffer + n2 - 3;
        for (; buf2 <= d; d -= 4, AA += 4, e -= 8) {
            v128_t ehi = wasm_v128_load(e - 1);
            v128_t elo = wasm_v128_load(e - 5);
            v128_t a4  = wasm_v128_load(AA);
            v128_t nev = wasm_f32x4_neg(wasm_i32x4_shuffle(elo, ehi, 1, 3, 5, 7));
            v128_t esw = wasm_i32x4_shuffle(elo, ehi, 3, 1, 7, 5);
            v128_t ae  = wasm_i32x4_shuffle(a4, a4, 2, 2, 0, 0);
            v128_t ao  = wasm_v128_xor(wasm_i32x4_shuffle(a4, a4, 3, 3, 1, 1), sgn_even);
            wasm_v128_store(d - 2, wasm_f32x4_add(wasm_f32x4_mul(nev, ae), wasm_f32x4_mul(esw, ao)));
        }
#else
        for (; e != e_stop; e += 4) {
            d[1] = AA[0] * e[0] - AA[1] * e[2];
            d[0] = AA[0] * e[2] + AA[1] * e[0];
            AA += 2; d -= 2;
        }
        e = buffer + n2 - 3;
        for (; buf2 <= d; d -= 2) {
            d[1] = -e[2] * AA[0] - -e[0] * AA[1];
            d[0] = -e[0] * AA[0] - AA[1] * e[2];
            AA += 2; e -= 4;
        }
#endif
    }
    /* step 2: back into the buffer, the paper's w -> u */
    {
        const float *AA = A + n2 - 8;
        if (A <= AA) {
            const float *e0 = buf2 + n4 + 2;
            const float *e1 = buf2 + 2;
            float *d0 = buffer + n4;
            float *d1 = buffer + 1;
#ifdef __wasm_simd128__
            do {
                v128_t v0 = wasm_v128_load(e0 - 2);
                v128_t v1 = wasm_v128_load(e1 - 2);
                v128_t df = wasm_f32x4_sub(v0, v1);
                v128_t ds = wasm_i32x4_shuffle(df, df, 1, 0, 3, 2);
                v128_t ae = wasm_f32x4_make(AA[4], AA[4], AA[0], AA[0]);
                v128_t ao = wasm_f32x4_make(AA[5], -AA[5], AA[1], -AA[1]);
                wasm_v128_store(d0, wasm_f32x4_add(v0, v1));
                wasm_v128_store(d1 - 1, wasm_f32x4_add(wasm_f32x4_mul(df, ae), wasm_f32x4_mul(ds, ao)));
                e1 += 4; e0 += 4;
                AA -= 8; d1 += 4; d0 += 4;
            } while (A <= AA);
#else
            do {
                float a = e0[-2], b = e1[-2];
                float v41 = e0[-1] - e1[-1];
                float c, d, v43;
                d0[1] = e0[-1] + e1[-1];
                d0[0] = e1[-2] + e0[-2];
                d1[0] = v41 * AA[4] - (a - b) * AA[5];
                d1[-1] = (a - b) * AA[4] + v41 * AA[5];
                c = e0[0]; v43 = e0[1] - e1[1]; d = e1[0];
                d0[3] = e1[1] + e0[1];
                d0[2] = e0[0] + e1[0];
                e1 += 4; e0 += 4;
                d1[2] = v43 * AA[0] - (c - d) * AA[1];
                d1[1] = v43 * AA[1] + (c - d) * AA[0];
                AA -= 8; d1 += 4; d0 += 4;
            } while (A <= AA);
#endif
        }
    }
    /* step 3: the butterflies -- two iter0 stages, four r loops at k1 16,
     * r loops while l < (ld-3)>>1, s loops while l < ld-6, then ld654 */
    ld = imdct_ilog(n);
    imdct_iter0_loop(n >> 4, buffer, n2 - 1, -n8, A);
    imdct_iter0_loop(n >> 4, buffer, n2 - n4 - 1, -n8, A);
    imdct_r_loop(n >> 5, buffer, n2 - 1, -(n >> 4), A, 16);
    imdct_r_loop(n >> 5, buffer, n2 - n8 - 1, -(n >> 4), A, 16);
    imdct_r_loop(n >> 5, buffer, n2 - n8 * 2 - 1, -(n >> 4), A, 16);
    imdct_r_loop(n >> 5, buffer, n2 - n8 * 3 - 1, -(n >> 4), A, 16);
    l = 2; lim = 4;
    bound = (ld - 4) >> 1;
    while (l < bound) {
        int k0 = n >> (l + 2);
        lim <<= 1;
        if (lim > 0) {
            int i_off = n2 - 1, i;
            for (i = lim; i != 0; --i) {
                imdct_r_loop(n >> (l + 4), buffer, i_off, -(k0 >> 1), A, 1 << (l + 3));
                i_off -= k0;
            }
        }
        ++l;
    }
    if (l < ld - 7) {
        int kbase = 1 << l, sh = l + 6, count = (ld - 7) - l;
        do {
            int k0 = n >> (sh - 4);
            int k1 = kbase << 3;
            int rlim = n >> sh;
            kbase <<= 1;
            if (rlim > 0) {
                const float *A0 = A;
                int i_off = n2 - 1;
                do {
                    imdct_s_loop(kbase, buffer, i_off, -(k0 >> 1), A0, k1, k0);
                    --rlim; A0 += k1 * 4; i_off -= 8;
                } while (rlim > 0);
            }
            ++sh; --count;
        } while (count != 0);
    }
    imdct_ld654_loop(n >> 5, buffer, n2 - 1, A, n);
    /* step 4: bit-reverse the buffer back into the scratch */
    {
        float *d0 = buf2 + n2 - 4;
        float *d1 = buf2 + n4 - 4;
        if (buf2 <= d1) {
            float *d2 = buf2 + n2 - 2;
            const uint16_t *br = bitrev;
            do {
                unsigned k = br[0];
                d2[1] = buffer[k]; d2[0] = buffer[k + 1]; d1[3] = buffer[k + 2]; d1[2] = buffer[k + 3];
                k = br[1];
                d2[-1] = buffer[k]; d2[-2] = buffer[k + 1]; d1[1] = buffer[k + 2]; d1[0] = buffer[k + 3];
                d1 -= 4; br += 2; d2 -= 4;
            } while (buf2 <= d1);
        }
        /* step 7: the C twiddle across the scratch's two halves */
        if (buf2 < d0) {
            const float *Cp = C + 2;
            float *d = buf2 + 2;
            const float *dm;
#ifdef __wasm_simd128__
            const v128_t sgn_odd  = wasm_u32x4_const(0u, 0x80000000u, 0u, 0x80000000u);
            const v128_t sgn_even = wasm_u32x4_const(0x80000000u, 0u, 0x80000000u, 0u);
            do {
                v128_t vd   = wasm_v128_load(d - 2);
                v128_t vd0r = wasm_v128_load(d0);
                v128_t vd0  = wasm_i32x4_shuffle(vd0r, vd0r, 2, 3, 0, 1);
                v128_t vsum = wasm_f32x4_add(vd, vd0);
                v128_t vdif = wasm_f32x4_sub(vd, vd0);
                v128_t pev  = wasm_i32x4_shuffle(vsum, vdif, 0, 5, 2, 7);
                v128_t qa   = wasm_i32x4_shuffle(vsum, vsum, 1, 1, 3, 3);
                v128_t qb   = wasm_i32x4_shuffle(vdif, vdif, 0, 0, 2, 2);
                v128_t vc   = wasm_v128_load(Cp - 2);
                v128_t vcsw = wasm_v128_xor(wasm_i32x4_shuffle(vc, vc, 1, 0, 3, 2), sgn_odd);
                v128_t b12  = wasm_f32x4_add(wasm_f32x4_mul(vc, qa), wasm_f32x4_mul(vcsw, qb));
                wasm_v128_store(d - 2, wasm_f32x4_add(pev, b12));
                v128_t d0p  = wasm_f32x4_add(wasm_v128_xor(pev, sgn_odd), wasm_v128_xor(b12, sgn_even));
                wasm_v128_store(d0, wasm_i32x4_shuffle(d0p, d0p, 2, 3, 0, 1));
                Cp += 4; d0 -= 4; dm = d + 2; d += 4;
            } while (dm < d0);
#else
            do {
                float a02 = d[-1] + d0[3];
                float a11 = d[-2] - d0[2];
                float b0 = d[-2] + d0[2];
                float b1 = Cp[-2] * a02 + Cp[-1] * a11;
                float b2 = Cp[-1] * a02 - Cp[-2] * a11;
                float a13 = d[-1] - d0[3];
                float c0, s, t, u, v, w, x;
                const float *C1;
                d[-2] = b0 + b1;
                d[-1] = a13 + b2;
                d0[2] = b0 - b1;
                d0[3] = b2 - a13;
                c0 = Cp[0]; C1 = Cp + 1;
                s = d[1] + d0[1];
                Cp += 4;
                t = d[0] - d0[0];
                u = C1[0] * s - c0 * t;
                v = d[0] + d0[0];
                w = d[1] - d0[1];
                x = C1[0] * t + c0 * s;
                d[0] = v + x;
                d[1] = w + u;
                d0[0] = v - x;
                d0[1] = u - w;
                d0 -= 4; dm = d + 2; d += 4;
            } while (dm < d0);
#endif
        }
    }
    /* step 8: the B window, four outputs per scratch pair, into the buffer */
    {
        float *d0 = buffer + n2 - 4;
        const float *e = buf2 + n2 - 8;
        if (buf2 <= e) {
            float *d1 = buffer + 2;
            const float *Bp = B + n2 - 2;
            float *d3 = d0 + (n - n2) + 2;
            float *d2 = buffer + n2 + 2;
#ifdef __wasm_simd128__
            do {
                v128_t elo = wasm_v128_load(e);
                v128_t ehi = wasm_v128_load(e + 4);
                v128_t blo = wasm_v128_load(Bp - 6);
                v128_t bhi = wasm_v128_load(Bp - 2);
                v128_t ee  = wasm_i32x4_shuffle(ehi, elo, 2, 0, 6, 4);
                v128_t eo  = wasm_i32x4_shuffle(ehi, elo, 3, 1, 7, 5);
                v128_t be  = wasm_i32x4_shuffle(bhi, blo, 2, 0, 6, 4);
                v128_t bo  = wasm_i32x4_shuffle(bhi, blo, 3, 1, 7, 5);
                v128_t p0  = wasm_f32x4_sub(wasm_f32x4_mul(bo, ee), wasm_f32x4_mul(be, eo));
                v128_t p1  = wasm_f32x4_sub(wasm_f32x4_mul(wasm_f32x4_neg(ee), be), wasm_f32x4_mul(bo, eo));
                wasm_v128_store(d1 - 2, p0);
                wasm_v128_store(d0, wasm_f32x4_neg(wasm_i32x4_shuffle(p0, p0, 3, 2, 1, 0)));
                wasm_v128_store(d2 - 2, p1);
                wasm_v128_store(d3 - 2, wasm_i32x4_shuffle(p1, p1, 3, 2, 1, 0));
                e -= 8; Bp -= 8; d1 += 4; d2 += 4; d0 -= 4; d3 -= 4;
            } while (buf2 <= e);
#else
            do {
                float p0, p1, e0v;
                const float *B5, *B6, *e1p;
                p0 = Bp[1] * e[6] - Bp[0] * e[7];
                p1 = -e[6] * Bp[0] - Bp[1] * e[7];
                d1[-2] = p0; d0[3] = -p0; d2[-2] = p1; d3[1] = p1;
                p0 = Bp[-1] * e[4] - Bp[-2] * e[5];
                p1 = -e[4] * Bp[-2] - Bp[-1] * e[5];
                d1[-1] = p0; d0[2] = -p0; d2[-1] = p1; d3[0] = p1;
                p0 = Bp[-3] * e[2] - Bp[-4] * e[3];
                p1 = -e[2] * Bp[-4] - Bp[-3] * e[3];
                d1[0] = p0; d0[1] = -p0; d2[0] = p1; d3[-1] = p1;
                B5 = Bp - 5; e0v = e[0]; B6 = Bp - 6; e1p = e + 1;
                e -= 8; Bp -= 8;
                p0 = B5[0] * e0v - B6[0] * e1p[0];
                p1 = -e0v * B6[0] - B5[0] * e1p[0];
                d1[1] = p0; d0[0] = -p0; d1 += 4; d2[1] = p1; d0 -= 4; d3[-2] = p1; d3 -= 4; d2 += 4;
            } while (buf2 <= e);
#endif
        }
    }
    /* temp_offset is left as it was (the original restores what it took) */
}

/* the bytes the loop touches: [lo, lo + len) covering both runs (for the verify mode) */
void isaac_fast_imdct_r_loop_range(uint32_t lim, uint32_t e_va, uint32_t d0, uint32_t k_off,
                                   uint32_t *lo, uint32_t *len) {
    int n = (int)lim >> 2;
    uint32_t e2 = e_va + (d0 + k_off) * 4u, e0 = e2 - k_off * 4u - 8u;
    uint32_t lo0 = e0 - (uint32_t)(8 * n - 3) * 4u, hi0 = e0 + 12u;
    uint32_t lo2 = e2 - (uint32_t)(8 * n - 1) * 4u, hi2 = e2 + 4u;
    *lo = lo0 < lo2 ? lo0 : lo2;
    *len = (hi0 > hi2 ? hi0 : hi2) - *lo;
}
/* may the host loop run? no for an empty loop, or when either run or the
 * twiddle reads fall outside guest memory (the lifted body then runs and
 * traps the way the original would have) */
int isaac_fast_imdct_r_loop_ok(uint32_t lim, uint32_t e_va, uint32_t d0, uint32_t k_off,
                               uint32_t a_va, uint32_t k1, uint32_t *lo, uint32_t *len) {
    int n = (int)lim >> 2;
    if (n <= 0 || lim > IMDCT_MAX_N || k1 > IMDCT_MAX_N) return 0;
    /* Check both runs in 64-bit so 32-bit pointer wrap cannot alias into guest memory. */
    int64_t e2_64 = (int64_t)(uint64_t)e_va + ((int64_t)(int32_t)d0 + (int64_t)(int32_t)k_off) * 4;
    int64_t e0_64 = e2_64 - (int64_t)(int32_t)k_off * 4 - 8;
    int64_t lo0_64 = e0_64 - (int64_t)(8 * n - 3) * 4, hi0_64 = e0_64 + 12;
    int64_t lo2_64 = e2_64 - (int64_t)(8 * n - 1) * 4, hi2_64 = e2_64 + 4;
    if (lo0_64 < 0x1000 || hi0_64 > (int64_t)UINT32_MAX + 1 || hi0_64 <= lo0_64) return 0;
    if (lo2_64 < 0x1000 || hi2_64 > (int64_t)UINT32_MAX + 1 || hi2_64 <= lo2_64) return 0;
    if (!fast_guest_ok((uint32_t)lo0_64, (uint32_t)(hi0_64 - lo0_64))) return 0;
    if (!fast_guest_ok((uint32_t)lo2_64, (uint32_t)(hi2_64 - lo2_64))) return 0;
    isaac_fast_imdct_r_loop_range(lim, e_va, d0, k_off, lo, len);
    if (!*len || !fast_guest_ok(*lo, *len)) return 0;
    uint64_t a_bytes = ((uint64_t)(uint32_t)(4 * n - 1) * (uint64_t)k1 + 2u) * 4u;
    if (a_bytes > UINT32_MAX || !fast_guest_ok(a_va, (uint32_t)a_bytes)) return 0;
    return 1;
}

/* png_read_filter_row: libpng 1.6's png_row_info at row_info_va
 *   +0 width, +4 rowbytes, +8 color_type, +9 bit_depth, +0xa channels,
 *   +0xb pixel_depth.  row/prev point at the first byte after the filter
 * byte, as libpng passes them; filter 0..4 per the PNG spec. */
void isaac_fast_unfilter(uint32_t row_info_va, uint32_t row_va, uint32_t prev_va,
                         uint32_t filter) {
    if (!fast_guest_ok(row_info_va, 12u)) return;
    uint32_t rowbytes = isaac_r32(row_info_va + 4u);
    uint32_t bpp = (uint32_t)(*(const uint8_t *)isaac_g(row_info_va + 0xbu) + 7u) >> 3;
    if (!rowbytes || !fast_guest_ok(row_va, rowbytes)) return;
    uint8_t *row = (uint8_t *)isaac_g(row_va);
    const uint8_t *prev = fast_guest_ok(prev_va, rowbytes)
                              ? (const uint8_t *)isaac_g(prev_va) : NULL;
    uint32_t i;
    switch (filter) {
    case 0: break;
    case 1:                                        /* Sub */
        for (i = bpp; i < rowbytes; i++) row[i] = (uint8_t)(row[i] + row[i - bpp]);
        break;
    case 2:                                        /* Up */
        if (prev) for (i = 0; i < rowbytes; i++) row[i] = (uint8_t)(row[i] + prev[i]);
        break;
    case 3:                                        /* Avg */
        for (i = 0; i < bpp && i < rowbytes; i++)
            row[i] = (uint8_t)(row[i] + ((prev ? prev[i] : 0u) >> 1));
        for (i = bpp; i < rowbytes; i++)
            row[i] = (uint8_t)(row[i] + (((uint32_t)row[i - bpp] + (prev ? prev[i] : 0u)) >> 1));
        break;
    case 4:                                        /* Paeth */
        for (i = 0; i < bpp && i < rowbytes; i++)
            row[i] = (uint8_t)(row[i] + (prev ? prev[i] : 0u));
        for (i = bpp; i < rowbytes; i++) {
            int a = row[i - bpp], b = prev ? prev[i] : 0, c = prev ? prev[i - bpp] : 0;
            int lo = a < b ? a : b, hi = a > b ? a : b;
            int threshold = 3 * c - a - b;
            int pred = threshold <= lo ? hi : (threshold >= hi ? lo : c);
            row[i] = (uint8_t)(row[i] + pred);
        }
        break;
    default: break;                                /* the lifted body reports the error */
    }
}

/* zlib adler32(adler, buf, len): RFC 1950, BASE 65521, NMAX 5552. */
uint32_t isaac_fast_adler32(uint32_t adler, uint32_t buf_va, uint32_t len) {
    if (!buf_va) return 1u;
    if (len && !fast_guest_ok(buf_va, len)) return adler;
    const uint8_t *p = (const uint8_t *)isaac_g(buf_va);
    uint32_t s1 = adler & 0xffffu, s2 = adler >> 16;
    while (len) {
        uint32_t n = len < 5552u ? len : 5552u;
        len -= n;
        while (n--) { s1 += *p++; s2 += s1; }
        s1 %= 65521u; s2 %= 65521u;
    }
    return (s2 << 16) | s1;
}

/* The engine's texture premultiply (0x00a663c0): for `count` RGBA8 pixels,
 * alpha 0xff = untouched, alpha 0 = pixel zeroed, otherwise each of R,G,B
 * replaced by table[(alpha << 8) | value] -- the 64 KB table lives in the
 * image (0x00c13640 when [0x00c798e4] & 8, else 0x00c23640). */
/* Round 71: what the four-pixel test finds, so the shortcut can be judged. */
static uint64_t g_pm_pixels, g_pm_opaque4, g_pm_clear4, g_pm_mixed4;
void isaac_premultiply_census(uint64_t *pixels, uint64_t *opaque4, uint64_t *clear4, uint64_t *mixed4) {
    if (pixels) *pixels = g_pm_pixels; if (opaque4) *opaque4 = g_pm_opaque4;
    if (clear4) *clear4 = g_pm_clear4; if (mixed4) *mixed4 = g_pm_mixed4;
}
void isaac_fast_premultiply(uint32_t pixels_va, uint32_t count, uint32_t table_va) {
    if (!count || count > UINT32_MAX / 4u || !fast_guest_ok(pixels_va, count * 4u)
        || !fast_guest_ok(table_va, 0x10000u)) return;
    uint8_t *p = (uint8_t *)isaac_g(pixels_va);
    const uint8_t *t = (const uint8_t *)isaac_g(table_va);
    uint32_t i = 0;
    g_pm_pixels += count;
#ifdef __wasm_simd128__
    /* Sprite art is mostly solid or mostly empty: test four pixels' alpha together
     * and skip or zero all four. The in-between pixels are a table gather, which no
     * vector instruction helps with, so they take the scalar path below. */
    for (; i + 4u <= count; i += 4u, p += 16) {
        v128_t px = wasm_v128_load(p);
        v128_t a = wasm_v128_and(px, wasm_i32x4_splat((int32_t)0xff000000));
        if (wasm_i32x4_all_true(wasm_i32x4_eq(a, wasm_i32x4_splat((int32_t)0xff000000)))) { ++g_pm_opaque4; continue; }
        if (!wasm_v128_any_true(a)) { wasm_v128_store(p, wasm_i32x4_splat(0)); ++g_pm_clear4; continue; }
        ++g_pm_mixed4;
        for (unsigned k = 0; k < 4u; ++k) {
            uint8_t *q = p + k * 4u, al = q[3];
            if (al == 0xffu) continue;
            if (al == 0u) { q[0] = q[1] = q[2] = q[3] = 0; continue; }
            uint32_t base = (uint32_t)al << 8;
            q[0] = t[base | q[0]]; q[1] = t[base | q[1]]; q[2] = t[base | q[2]];
        }
    }
#endif
    for (; i < count; i++, p += 4) {
        uint8_t a = p[3];
        if (a == 0xffu) continue;
        if (a == 0u) { p[0] = p[1] = p[2] = p[3] = 0; continue; }
        uint32_t base = (uint32_t)a << 8;
        p[0] = t[base | p[0]];
        p[1] = t[base | p[1]];
        p[2] = t[base | p[2]];
    }
}

/* Verify-mode support: compare a guest range against a host snapshot. */
int isaac_fast_verify_equal(const void *snapshot, uint32_t va, uint32_t len) {
    if (!len) return 1;
    if (!fast_guest_ok(va, len)) return 0;
    return memcmp(snapshot, isaac_g(va), len) == 0;
}

static uint32_t g_mismatches;
void isaac_fastpath_mismatch(const char *what, uint32_t a, uint32_t b) {
    ++g_mismatches;
    if (g_mismatches <= 20u)
        isaac_log("[isaac][fastpath] MISMATCH #%u in %s (%u, %u): host result differs from the lifted body",
                  g_mismatches, what, a, b);
}
uint32_t isaac_fastpath_mismatches(void) { return g_mismatches; }

/* The exit census (round 27): per wrapper, how many calls ran the lifted body
 * (ISAAC_FASTPATH=0, or the host path declining: a refill, a contended lock, a
 * count reaching zero) and how many verify compares completed, so that
 * "0 mismatches" comes with the number of calls it was measured over. The
 * host path itself is not counted -- for a dispatched wrapper it is the
 * dispatch census minus the lifted count -- to keep the hot path free of it. */
#define FP_CENSUS_MAX 64
static uint32_t g_fp_va[FP_CENSUS_MAX], g_fp_lifted[FP_CENSUS_MAX], g_fp_verified[FP_CENSUS_MAX];
static unsigned g_fp_n;
/* Round 64: what the archive inflater decodes -- calls, bytes in and out,
 * streams finished (a DONE) -- reported with the fastpath census: the
 * question of how much of the archive a boot really opens.
 * Round 75: read `MB in/out` as an upper bound, not a total. The figures are
 * (cur - next) per call, and `next` is the caller's buffer base, so a stream the
 * decoder resumes counts the bytes of its earlier calls again. The count of
 * calls and of finished streams are exact; the byte totals move with how often
 * the coroutine returns, which is why they rose when the blocks got cheaper. */
static uint64_t g_tinfl_calls, g_tinfl_in, g_tinfl_out, g_tinfl_done;
/* Round 75: static blocks seen, and how many took the tables kept from the first
 * one instead of building their own (the arrays are below the tinfl macros). */
static uint64_t g_tf_fix_hits, g_tf_fix_blocks;
void isaac_tinfl_volume(uint64_t *calls, uint64_t *in, uint64_t *out, uint64_t *done) {
    if (calls) *calls = g_tinfl_calls; if (in) *in = g_tinfl_in; if (out) *out = g_tinfl_out; if (done) *done = g_tinfl_done;
}
void isaac_fastpath_count(uint32_t va, int kind) {
    unsigned i = 0;
    for (; i < g_fp_n; ++i) if (g_fp_va[i] == va) break;
    if (i == g_fp_n) { if (g_fp_n >= FP_CENSUS_MAX) return; g_fp_va[g_fp_n++] = va; }
    if (kind == 2) ++g_fp_verified[i]; else ++g_fp_lifted[i];
}
void isaac_fastpath_report(void) {
    if (g_tinfl_calls)
        isaac_log("[isaac][fastpath] archive inflater: %llu calls, %.1f MB in, %.1f MB out, %llu streams finished",
                  (unsigned long long)g_tinfl_calls, g_tinfl_in / 1048576.0, g_tinfl_out / 1048576.0, (unsigned long long)g_tinfl_done);
    if (g_tf_fix_blocks)
        isaac_log("[isaac][fastpath]   static blocks: %llu, of which %llu took the kept tables",
                  (unsigned long long)g_tf_fix_blocks, (unsigned long long)g_tf_fix_hits);
    if (g_pm_pixels)
        isaac_log("[isaac][fastpath] premultiply: %.1f M pixels, four at a time %llu opaque / %llu clear / %llu mixed",
                  g_pm_pixels / 1e6, (unsigned long long)g_pm_opaque4, (unsigned long long)g_pm_clear4,
                  (unsigned long long)g_pm_mixed4);
    if (!g_fp_n && !g_mismatches) return;
    static const char *const modes[] = { "lifted (ISAAC_FASTPATH=0)", "host", "verify (ISAAC_FASTPATH_VERIFY=1)" };
    isaac_log("[isaac][fastpath] ---- mode %s: %u mismatch(es) ----", modes[fastpath_mode()], g_mismatches);
    for (unsigned i = 0; i < g_fp_n; ++i)
        isaac_log("[isaac][fastpath]   sub_%08x: %u lifted, %u verified", g_fp_va[i], g_fp_lifted[i], g_fp_verified[i]);
}

/* The engine's path hash (FUN_00a159d0): djb2 over the string with ASCII
 * upper-case folded down and '\\' folded to '/', so "GFX\\X.PNG" and
 * "gfx/x.png" hash alike. It is the hot leaf of every resource lookup -- the
 * round-18 stall dump found it and the path normalisation above it dominating
 * the ring while the game resolved one enemy's anm2. Pure: same string, same
 * answer, no state. */
uint32_t isaac_fast_pathhash(uint32_t str_va) {
    if (!str_va) return 0u;
    uint32_t h = 0x1505u;
    for (uint32_t a = str_va;; ++a) {
        if (!isaac_is_guest_va(a)) break;
        uint8_t b = *(const uint8_t *)isaac_g(a);
        if (!b) break;
        uint32_t c = (b >= 'A' && b <= 'Z') ? (uint32_t)(b + 0x20u) : (uint32_t)b;
        if (c == 0x5Cu) c = 0x2Fu;
        h = h * 33u + c;
    }
    return h;
}

/* ---- round 27: the leaves of the dispatch census ---------------------------
 * The fast profile's dispatch census over 3,000 gameplay frames (recomp-
 * architecture.md 21.42) put 71 M of its 93 M dispatches in four fragments of
 * ONE function: the ISAAC CSPRNG core that refills the v2 archive keystream,
 * whose per-iteration `switch (i & 3)` is a jump table the lifter dispatches
 * through, 256 times per call. Next came the engine Mutex's Lock/Unlock
 * (5.07 M each) under the refcount-handle helpers, and ArchivedFile::read
 * (1.18 M, the top inclusive time). Each gets an exact host version here; the
 * wrappers in lift_patches.py decide BEFORE any side effect whether the host
 * version applies and otherwise run the lifted body untouched. */

/* [va, va+len) is guest memory (and does not wrap). */
int isaac_fast_guest_range(uint32_t va, uint32_t len) {
    return isaac_is_guest_range(va, len);
}

/* Bob Jenkins' isaac() (0x00aa94a0) on the engine's context layout:
 *   +0x000 the consumer's result index, +0x004 r[256], +0x404 mm[256],
 *   +0x804 a, +0x808 b, +0x80c c.
 * The lifted body reads a and b back from memory every iteration and writes
 * mm[i], r[i], a and b as it goes; no mm/r index can alias the scalars, so
 * keeping a and b in locals and storing them at the end leaves the same bytes.
 * `edx_out` receives what the last iteration leaves in EDX (a after its xor
 * step) so the wrapper hands back the same scratch registers; the last b is
 * EAX and is read back from +0x808. Returns 0 (nothing touched) when the
 * context is not guest memory. */
int isaac_fast_isaac(uint32_t ctx_va, uint32_t *edx_out) {
    if (!isaac_fast_guest_range(ctx_va, 0x810u)) return 0;
    uint32_t *r = (uint32_t *)isaac_g(ctx_va + 4u);
    uint32_t *mm = (uint32_t *)isaac_g(ctx_va + 0x404u);
    uint32_t a = isaac_r32(ctx_va + 0x804u), b = isaac_r32(ctx_va + 0x808u);
    uint32_t c = isaac_r32(ctx_va + 0x80cu) + 1u, axor = a;
    b += c;
    for (uint32_t i = 0; i < 256u; i++) {
        uint32_t x = mm[i], y;
        switch (i & 3u) {
        case 0: a ^= a << 13; break;
        case 1: a ^= a >> 6; break;
        case 2: a ^= a << 2; break;
        default: a ^= a >> 16; break;
        }
        axor = a;
        a += mm[(i + 128u) & 0xffu];
        y = mm[(x >> 2) & 0xffu] + a + b;
        mm[i] = y;
        b = mm[(y >> 10) & 0xffu] + x;
        r[i] = b;
    }
    isaac_w32(ctx_va + 0x804u, a);
    isaac_w32(ctx_va + 0x808u, b);
    isaac_w32(ctx_va + 0x80cu, c);
    if (edx_out) *edx_out = axor;
    return 1;
}

/* The keystream consumer (0x00a89d70; thiscall, [this] -> the context above,
 * stack: buf, len): XORs len bytes with the r[] words, least significant byte
 * first, taking word r[idx] at every fourth byte and refilling through isaac()
 * the moment r[255] has been taken (the index resets to 0). A trailing partial
 * word is dropped: the next call starts on a fresh word. `ok` is the
 * side-effect-free precondition (guest ranges, an index inside r[]); `xor`
 * assumes it. */
int isaac_fast_keystream_ok(uint32_t self_va, uint32_t buf_va, uint32_t len) {
    if (!isaac_fast_guest_range(self_va, 4u)) return 0;
    uint32_t ctx = isaac_r32(self_va);
    if (!isaac_fast_guest_range(ctx, 0x810u) || !isaac_fast_guest_range(buf_va, len)) return 0;
    if (!isaac_is_guest_va(ctx) || isaac_r32(ctx) > 0xffu) return 0;
    return 1;
}
/* Round 57: a word at a time. The guest is little-endian, so XORing the
 * 32-bit word at p[k] with r[idx] is the four byte XORs, least significant
 * byte first, of the byte loop this replaces (11.8 % of the boot's frames 1-300
 * at a 4x throttle as a byte loop: every archive byte passes through here).
 * A trailing partial word still takes (and drops the rest of) a fresh word. */
static inline uint32_t keystream_word(uint32_t ctx, uint32_t *c) {
    uint32_t idx = c[0];
    uint32_t w = c[idx + 1u];
    c[0] = idx + 1u;
    if (idx + 1u > 0xffu) { isaac_fast_isaac(ctx, NULL); c[0] = 0u; }
    return w;
}
/* Round 62: sixteen bytes at a time where the build has wasm SIMD. Four
 * consecutive words of r[] are the same sixteen keystream bytes, least
 * significant byte first, that four scalar steps take, so one v128 XOR does
 * their work -- as long as all four sit inside r[0..255]; a block that would
 * take r[255] (the refill point) or lie past it goes word by word, so the
 * refill happens exactly where the scalar loop puts it. Without SIMD the
 * word loop stands alone. */
void isaac_fast_keystream_xor(uint32_t self_va, uint32_t buf_va, uint32_t len) {
    uint32_t ctx = isaac_r32(self_va);
    uint32_t *c = (uint32_t *)isaac_g(ctx);
    uint8_t *p = (uint8_t *)isaac_g(buf_va);
    uint32_t k = 0u;
#ifdef __wasm_simd128__
    while (k + 16u <= len) {
        uint32_t idx = c[0];
        if (idx + 4u > 256u) {                       /* r[255] inside or past the block: word by word */
            uint32_t w = keystream_word(ctx, c), v;
            memcpy(&v, p + k, 4u); v ^= w; memcpy(p + k, &v, 4u);
            k += 4u;
            continue;
        }
        wasm_v128_store(p + k, wasm_v128_xor(wasm_v128_load(p + k), wasm_v128_load(&c[idx + 1u])));
        c[0] = idx + 4u;
        if (idx + 4u > 0xffu) { isaac_fast_isaac(ctx, NULL); c[0] = 0u; }
        k += 16u;
    }
#endif
    for (; k + 4u <= len; k += 4u) {
        uint32_t w = keystream_word(ctx, c), v;
        memcpy(&v, p + k, 4u);
        v ^= w;
        memcpy(p + k, &v, 4u);
    }
    if (k < len) {
        uint32_t w = keystream_word(ctx, c);
        for (; k < len; k++) { p[k] ^= (uint8_t)w; w >>= 8; }
    }
}

/* ArchivedFile::read (0x00a69510; thiscall, stack: buf, size, count; ret 0xc):
 *   +0x018 stream position, +0x81c the 0x400-byte decoded window,
 *   +0xc1c window position, +0xc20 window fill, +0xc28 eof.
 * It serves size*count bytes from the window and refills through 0x00a68cf0
 * when the window runs dry. The host takes only the calls the window can
 * satisfy outright, or that end at eof (the lifted loop returns what it has
 * once eof is set): a refill decodes a piece through the stream, the LZW /
 * deflate state and the keystream above, and stays the lifted body's job.
 * `plan` decides that with no side effect; `window` performs the copy. */
int isaac_fast_read_plan(uint32_t self, uint32_t buf, uint32_t n, uint32_t *take) {
    if (!isaac_fast_guest_range(self, 0xc29u)) return 0;
    uint32_t pos = isaac_r32(self + 0xc1cu), fill = isaac_r32(self + 0xc20u);
    uint32_t avail = pos < fill ? fill - pos : 0u;
    if (n > avail && !isaac_r8(self + 0xc28u)) return 0;      /* a refill: not ours */
    uint32_t t = n < avail ? n : avail;
    if (t && (!isaac_fast_guest_range(buf, t) || !isaac_fast_guest_range(self + 0x81cu + pos, t))) return 0;
    if (!isaac_is_guest_va(buf)) return 0;
    *take = t;
    return 1;
}
void isaac_fast_read_window(uint32_t self, uint32_t buf, uint32_t take) {
    uint32_t pos = isaac_r32(self + 0xc1cu);
    if (take) memmove(isaac_g(buf), isaac_g(self + 0x81cu + pos), take);   /* the CRT memcpy is memmove-safe */
    isaac_w32(self + 0x18u, isaac_r32(self + 0x18u) + take);
    isaac_w32(self + 0xc1cu, pos + take);
}

/* The engine Mutex (0x00a15770 family): +0 vtable, +4 flags (bit 0 =
 * initialised), +8 -> a 0x1c-byte block holding the 24-byte Win32
 * CRITICAL_SECTION and the engine's own 'locked' byte at +0x18. Lock(-1)
 * (0x00a157f0) is EnterCriticalSection, spin on that byte with Sleep(1000),
 * set it, return 1; Unlock (0x00a159a0) clears it and Leaves. In this runtime
 * Enter reports the acquire to the thread slicer (isaac_threads_note_cs: the
 * idle-lap detection, which may yield) and Leave does nothing, so the
 * uncontended Lock is exactly that report plus the byte. The contended case
 * -- the byte already set, i.e. a sliced job holding the mutex -- and every
 * timeout other than INFINITE are left to the lifted body. */
static uint32_t mutex_cs(uint32_t mutex) {   /* the block, or 0 unless initialised and in guest memory */
    if (!isaac_fast_guest_range(mutex, 0xcu)) return 0u;
    if (!(isaac_r8(mutex + 4u) & 1u)) return 0u;
    uint32_t cs = isaac_r32(mutex + 8u);
    if (!cs || !isaac_fast_guest_range(cs, 0x1cu)) return 0u;
    return cs;
}
int isaac_fast_mutex_init(uint32_t mutex) { return mutex_cs(mutex) != 0u; }
int isaac_fast_mutex_free(uint32_t mutex) {
    uint32_t cs = mutex_cs(mutex);
    return cs != 0u && isaac_r8(cs + 0x18u) == 0u;
}
/* The refcount handles reach their (embedded) mutex through its vtable, +0xc
 * Lock and +0x10 Unlock; the host stands in for the engine's own pair only. */
static inline uint32_t mutex_standard_cs(uint32_t mutex) {
    uint32_t cs = mutex_cs(mutex);
    if (!cs || isaac_r8(cs + 0x18u)) return 0;
    uint32_t vt = isaac_r32(mutex);
    if (!fast_guest_ok(vt, 0x14u)) return 0;
    return isaac_r32(vt + 0xcu) == 0x00a157f0u && isaac_r32(vt + 0x10u) == 0x00a159a0u ? cs : 0u;
}
int isaac_fast_mutex_std(uint32_t mutex) {
    return mutex_standard_cs(mutex) != 0u;
}
extern void isaac_threads_note_cs(uint32_t cs);          /* host_shims_module.c */
void isaac_fast_mutex_take(uint32_t mutex) {             /* Lock(INFINITE), uncontended */
    uint32_t cs = isaac_r32(mutex + 8u);
    isaac_threads_note_cs(cs);                           /* what EnterCriticalSection does here; may yield */
    *(uint8_t *)isaac_g(cs + 0x18u) = 1u;
}
void isaac_fast_mutex_drop(uint32_t mutex) {             /* Unlock: the byte, then a LeaveCriticalSection that is a no-op */
    uint32_t cs = isaac_r32(mutex + 8u);
    *(uint8_t *)isaac_g(cs + 0x18u) = 0u;
}

/* ---- probes (lift_patches.py PROBE_PATCHES) ------------------------------
 * ISAAC_PROBE=1: log the first calls of a lifted function that the dispatch
 * watch cannot see because its callers reach it directly. `tag` is the
 * function's VA; the three values are whatever the probe wants to show. */
int isaac_probe_on(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("ISAAC_PROBE"); v = (e && *e && *e != '0') ? 1 : 0; }
    return v;
}
void isaac_probe_hit(uint32_t tag, uint32_t a, uint32_t b, uint32_t c) {
    static uint32_t tags[16];
    static unsigned hits[16], n;
    unsigned i = 0;
    for (; i < n; ++i) if (tags[i] == tag) break;
    if (i == n) { if (n >= 16u) return; tags[n] = tag; hits[n] = 0u; n++; }
    if (++hits[i] > 64u) return;    /* 64, like isaac_probe_str: the boot alone opens dozens of streams */
    isaac_log("[isaac][probe] sub_%08x #%u: %08x %08x %08x", tag, hits[i], a, b, c);
}
/* A probe value that is a guest C string (round 24d: the sound path an ogg
 * stream is asked to open). Same first-8-per-tag budget as isaac_probe_hit;
 * a null or non-guest pointer prints as such instead of faulting. */
void isaac_probe_str(uint32_t tag, const char *label, uint32_t p) {
    static uint32_t tags[16];
    static unsigned hits[16], n;
    unsigned i = 0;
    char buf[96];
    for (; i < n; ++i) if (tags[i] == tag) break;
    if (i == n) { if (n >= 16u) return; tags[n] = tag; hits[n] = 0u; n++; }
    if (++hits[i] > 64u) return;    /* 64: the resource resolver is hit ~10 times during boot alone */
    if (!p) { isaac_log("[isaac][probe] sub_%08x %s: (null)", tag, label); return; }
    if (!isaac_is_guest_va(p)) { isaac_log("[isaac][probe] sub_%08x %s: 0x%08x (not a guest address)", tag, label, p); return; }
    { unsigned k = 0; const char *s = (const char *)isaac_g(p);
      while (k < sizeof buf - 1u && isaac_is_guest_va(p + k) && s[k]) { buf[k] = s[k]; ++k; }
      buf[k] = 0; }
    isaac_log("[isaac][probe] sub_%08x %s: 0x%08x \"%s\"", tag, label, p, buf);
}

/* ---- the archive stream's inflate_fast (0x00adb9c0), round 57 ------------
 * zlib's inffast.c reshaped for a ring-buffer output: 5.8 % of the boot's
 * frames 1-300 at a 4x throttle as lifted code, 23 % of a run start (§21.37).
 * Register args ecx = lenbits, edx = distbits; stack: lcode, dcode, st, in;
 * plain ret, the result in eax. A code entry is 8 bytes {u8 op, u8 bits,
 * u16 -, u32 val}: op 0 = a literal (val); op & 0x10 = a length or a
 * distance, val plus (op & 15) extra bits; op & 0x40 = invalid (with 0x20 =
 * end of block); else a second-level table (op) index bits wide at this
 * entry + val. The mask table at 0x00b5f660 is (1 << n) - 1, computed here.
 *   st: +0x1c bits, +0x20 hold, +0x28 window base, +0x2c window end,
 *       +0x30 the reader's position (the byte before it is the last free
 *       one), +0x34 out
 *   in: +0 next, +4 avail, +8 total, +0x18 msg
 * Returns 0 (under 258 bytes of room or 10 of input left), 1 (end of block),
 * -3 (a bad code; msg set). An iteration takes up to 7 input bytes and
 * writes up to 258, unchecked: the loop goes on only with 10 and 258 to
 * spare, and `ok` asks the same of the first iteration before taking a
 * call (the lifted body does not; the engine evidently always obliges). The
 * whole bytes still in the bit buffer go back to the input at the end; the
 * buffer itself is kept as it is (this variant never masks it). */
#define INFLATE_MASK(n) ((1u << (n)) - 1u)
#define M8(va) (*(uint8_t *)isaac_g(va))
int isaac_fast_inflate_ring_ok(uint32_t lenbits, uint32_t distbits, uint32_t lcode, uint32_t dcode, uint32_t st, uint32_t in) {
    if (lenbits > 15u || distbits > 15u) return 0;
    if (!isaac_fast_guest_range(st, 0x38u) || !isaac_fast_guest_range(in, 0x1cu)) return 0;
    uint32_t base = isaac_r32(st + 0x28u), end = isaac_r32(st + 0x2cu), rd = isaac_r32(st + 0x30u), out = isaac_r32(st + 0x34u);
    if (end <= base || !isaac_fast_guest_range(base, end - base)) return 0;
    if (out < base || out >= end || rd < base || rd > end) return 0;
    uint32_t left = out < rd ? rd - out - 1u : end - out;
    if (left < 0x102u) return 0;
    uint32_t next = isaac_r32(in), avail = isaac_r32(in + 4u);
    if (avail < 10u || !isaac_fast_guest_range(next, avail)) return 0;
    if (!isaac_fast_guest_range(lcode, 8u << lenbits) || !isaac_fast_guest_range(dcode, 8u << distbits)) return 0;
    return 1;
}
int isaac_fast_inflate_ring(uint32_t lenbits, uint32_t distbits, uint32_t lcode, uint32_t dcode, uint32_t st, uint32_t in) {
    uint32_t next = isaac_r32(in), left_in = isaac_r32(in + 4u), avail0 = left_in;
    uint32_t out = isaac_r32(st + 0x34u), hold = isaac_r32(st + 0x20u), bits = isaac_r32(st + 0x1cu);
    uint32_t base = isaac_r32(st + 0x28u), end = isaac_r32(st + 0x2cu), rd = isaac_r32(st + 0x30u);
    uint32_t left = out < rd ? rd - out - 1u : end - out;
    uint32_t lmask = INFLATE_MASK(lenbits), dmask = INFLATE_MASK(distbits);
    uint32_t here, op, n, len, dist;
    int ret = 0;
    for (;;) {
        while (bits < 20u) { hold |= (uint32_t)M8(next) << bits; next++; bits += 8u; left_in--; }
        here = lcode + (hold & lmask) * 8u;
        op = M8(here); n = M8(here + 1u); hold >>= n; bits -= n;
        for (;;) {
            if (op == 0u) { M8(out) = M8(here + 4u); out++; left--; goto next_symbol; }
            if (op & 0x10u) break;
            if (op & 0x40u) goto bad_length;
            here += ((hold & INFLATE_MASK(op)) + isaac_r32(here + 4u)) * 8u;
            op = M8(here); n = M8(here + 1u); hold >>= n; bits -= n;
        }
        n = op & 0xfu;
        len = (hold & INFLATE_MASK(n)) + isaac_r32(here + 4u); hold >>= n; bits -= n;
        while (bits < 15u) { hold |= (uint32_t)M8(next) << bits; next++; bits += 8u; left_in--; }
        here = dcode + (hold & dmask) * 8u;
        op = M8(here); n = M8(here + 1u); hold >>= n; bits -= n;
        for (;;) {
            if (op & 0x10u) break;
            if (op & 0x40u) goto bad_distance;
            here += ((hold & INFLATE_MASK(op)) + isaac_r32(here + 4u)) * 8u;
            op = M8(here); n = M8(here + 1u); hold >>= n; bits -= n;
        }
        n = op & 0xfu;
        while (bits < n) { hold |= (uint32_t)M8(next) << bits; next++; bits += 8u; left_in--; }
        dist = (hold & INFLATE_MASK(n)) + isaac_r32(here + 4u); hold >>= n; bits -= n;
        left -= len;
        {
            uint32_t from = out - dist;
            if (from < base) {                            /* behind the window's start: the ring wraps */
                uint32_t wsz = end - base;
                do { from += wsz; } while (from < base);
                uint32_t avail = end - from;
                if (len > avail) {
                    uint32_t rest = len - avail;
                    do { M8(out) = M8(from); out++; from++; } while (--avail);
                    from = base;
                    do { M8(out) = M8(from); out++; from++; } while (--rest);
                    goto next_symbol;
                }
            } else if (len >= 3u && len <= 258u && from < out && out <= end - len) {
                /* The entry gate guarantees a window of at least 258 bytes.
                 * Keep malformed lengths and address wraps on the scalar path. */
                if (dist >= len) {
                    memcpy(isaac_g(out), isaac_g(from), len);
                    out += len;
                    goto next_symbol;
                }
                if (dist == 1u) {
                    memset(isaac_g(out), M8(from), len);
                    out += len;
                    goto next_symbol;
                }
            }
            do { M8(out) = M8(from); out++; from++; } while (--len);   /* byte by byte: an overlap repeats */
        }
    next_symbol:
        if (left >= 0x102u && left_in >= 10u) continue;
        break;
    }
    goto done;
bad_length:
    if (op & 0x20u) { ret = 1; goto done; }
    isaac_w32(in + 0x18u, 0xba9ec0u);                    /* "invalid literal/length code" */
    ret = -3;
    goto done;
bad_distance:
    isaac_w32(in + 0x18u, 0xba9edcu);                    /* "invalid distance code" */
    ret = -3;
done:
    {
        uint32_t consumed = avail0 - left_in, back = bits >> 3;
        if (back >= consumed) back = consumed;
        next -= back; bits -= back * 8u;
        isaac_w32(st + 0x20u, hold); isaac_w32(st + 0x1cu, bits);
        isaac_w32(in + 4u, left_in + back);
        isaac_w32(in + 8u, isaac_r32(in + 8u) + (next - isaac_r32(in)));
        isaac_w32(in, next);
        isaac_w32(st + 0x34u, out);
    }
    return ret;
}
#undef M8
#undef INFLATE_MASK

/* ---- miniz tinfl_decompress (0x00a85710), round 58 -------------------------
 * The archive stream's inflater: 9.5 % of the boot's frames 1-300 at a 4x
 * throttle as lifted code (1,784 instructions, a 54-way state switch). It is
 * miniz 1.x's tinfl_decompress, compiled with ecx = r, edx = pIn_buf_next and
 * the stack (pIn_buf_size, pOut_buf_start, pOut_buf_next, pOut_buf_size,
 * flags); plain ret, the status in eax. This is that function, from the
 * public source, with the 1.x details the disassembly shows: a 32-bit bit
 * buffer; TINFL_GET_BYTE hands a 0 when the input is gone and the caller did
 * not say more is coming (state 38 / 40 in the stored-block copy is the one
 * place it fails instead); no put-back of whole bytes at the exit and no mask
 * on the bit buffer; the distance check of state 37 is dist >
 * dist_from_out_buf_start alone; no code_len == 0 checks in the fast loop;
 * the byte-align skip at the end only when a zlib trailer follows (the
 * verify mode caught the unconditional one: 234 of 39,902 calls).
 * The struct is the 1.x layout: +0x00 m_state, +4 m_num_bits, +8 m_zhdr0,
 * +0xc m_zhdr1, +0x10 m_z_adler32, +0x14 m_final, +0x18 m_type, +0x1c
 * m_check_adler32, +0x20 m_dist, +0x24 m_counter, +0x28 m_num_extra, +0x2c
 * m_table_sizes[3], +0x38 m_bit_buf, +0x3c m_dist_from_out_buf_start, +0x40
 * m_tables[3] of 0xda0 each (m_code_size[288], m_look_up[1024] i16 at +0x120,
 * m_tree[576] i16 at +0x920), +0x2920 m_raw_header[4], +0x2924
 * m_len_codes[457]; 0x2aed bytes. Statuses: -3 bad param, -2 adler mismatch,
 * -1 failed, 0 done, 1 needs more input, 2 has more output. The coroutine
 * states are the source's, so a call may resume the lifted body's work and
 * vice versa; the verify mode compares the whole struct, the output window,
 * both sizes and the status on the game's own streams. */
#define TF_LOOKUP_BITS 10
#define TF_LOOKUP_SIZE 1024
#define TF_U32(off) (*(uint32_t *)(R + (off)))
#define TF_TABLE(t) (R + 0x40u + (t) * 0xda0u)
#define TF_CODE_SIZE(t) ((uint8_t *)TF_TABLE(t))
#define TF_LOOKUP(t) ((int16_t *)(TF_TABLE(t) + 0x120u))
#define TF_TREE(t) ((int16_t *)(TF_TABLE(t) + 0x920u))

/* Round 75: a static (fixed-Huffman) block's tables are a constant. miniz builds
 * them per block all the same, which is 3.2 KB of memset and 320 symbols each
 * time; zlib has had them precomputed since 1995. The first static block builds
 * them and they are kept here, so every one after it is a copy. */
static int16_t g_tf_fix_lookup[2][TF_LOOKUP_SIZE];
static int16_t g_tf_fix_tree[2][576];
static uint8_t g_tf_fix_size[2][288];
static uint8_t g_tf_fix_ready;              /* the tables above hold a real build */
static uint8_t g_tf_fix_pending;            /* this call is building them */
#define TF_RAW_HEADER (R + 0x2920u)
#define TF_LEN_CODES (R + 0x2924u)
#define TF_CR_RETURN(state_index, result) do { status = (result); TF_U32(0) = (state_index); goto common_exit; case state_index:; } while (0)
#define TF_CR_RETURN_FOREVER(state_index, result) do { for (;;) { TF_CR_RETURN(state_index, result); } } while (0)
#define TF_GET_BYTE(state_index, c) do { \
    if (in_cur >= in_end) { \
        for (;;) { \
            if (flags & 2u) { TF_CR_RETURN(state_index, 1); if (in_cur < in_end) { c = *in_cur++; break; } } \
            else { c = 0; break; } \
        } \
    } else c = *in_cur++; } while (0)
#define TF_NEED_BITS(state_index, n) do { uint32_t c; TF_GET_BYTE(state_index, c); bit_buf |= (c << num_bits); num_bits += 8; } while (num_bits < (uint32_t)(n))
#define TF_SKIP_BITS(state_index, n) do { if (num_bits < (uint32_t)(n)) { TF_NEED_BITS(state_index, n); } bit_buf >>= (n); num_bits -= (n); } while (0)
#define TF_GET_BITS(state_index, b, n) do { if (num_bits < (uint32_t)(n)) { TF_NEED_BITS(state_index, n); } b = bit_buf & ((1u << (n)) - 1u); bit_buf >>= (n); num_bits -= (n); } while (0)
#define TF_HUFF_BITBUF_FILL(state_index, pLookUp, pTree) do { \
    temp = (pLookUp)[bit_buf & (TF_LOOKUP_SIZE - 1)]; \
    if (temp >= 0) { code_len = (uint32_t)temp >> 9; if ((code_len) && (num_bits >= code_len)) break; } \
    else if (num_bits > TF_LOOKUP_BITS) { \
        code_len = TF_LOOKUP_BITS; \
        do { temp = (pTree)[~temp + ((bit_buf >> code_len++) & 1)]; } while ((temp < 0) && (num_bits >= (code_len + 1))); \
        if (temp >= 0) break; \
    } \
    TF_GET_BYTE(state_index, c); bit_buf |= (c << num_bits); num_bits += 8; } while (num_bits < 15)
#define TF_HUFF_DECODE(state_index, sym, pLookUp, pTree) do { \
    int temp; uint32_t code_len, c; \
    if (num_bits < 15) { \
        if ((in_end - in_cur) < 2) { TF_HUFF_BITBUF_FILL(state_index, pLookUp, pTree); } \
        else { bit_buf |= ((uint32_t)in_cur[0] << num_bits) | ((uint32_t)in_cur[1] << (num_bits + 8)); in_cur += 2; num_bits += 16; } \
    } \
    if ((temp = (pLookUp)[bit_buf & (TF_LOOKUP_SIZE - 1)]) >= 0) code_len = (uint32_t)temp >> 9, temp &= 511; \
    else { code_len = TF_LOOKUP_BITS; do { temp = (pTree)[~temp + ((bit_buf >> code_len++) & 1)]; } while (temp < 0); } \
    sym = (uint32_t)temp; bit_buf >>= code_len; num_bits -= code_len; } while (0)

int isaac_fast_tinfl_ok(uint32_t r, uint32_t in_next, uint32_t in_size_va, uint32_t out_start, uint32_t out_next, uint32_t out_size_va, uint32_t flags) {
    if (!isaac_fast_guest_range(r, 0x2aedu) || !isaac_fast_guest_range(in_size_va, 4u) || !isaac_fast_guest_range(out_size_va, 4u)) return 0;
    uint32_t in_size = isaac_r32(in_size_va), out_size = isaac_r32(out_size_va);
    if (in_size > 0x7fffffffu || out_size > 0x7fffffffu) return 0;
    if (in_size && !isaac_fast_guest_range(in_next, in_size)) return 0;
    if (out_next < out_start) return 0;                                  /* the original's bad-param exit: the lifted body's */
    if (flags & 4u) { if (out_size && !isaac_fast_guest_range(out_next, out_size)) return 0; }
    else {
        uint32_t span = (out_next - out_start) + out_size;               /* the ring: [out_start, out_start + span) */
        if (span == 0u || (span & (span - 1u)) || !isaac_fast_guest_range(out_start, span)) return 0;
    }
    return 1;
}
int isaac_fast_tinfl(uint32_t r_va, uint32_t in_next_va, uint32_t in_size_va, uint32_t out_start_va, uint32_t out_next_va, uint32_t out_size_va, uint32_t flags) {
    static const uint16_t s_length_base[31] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258, 0, 0 };
    static const uint8_t s_length_extra[31] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0, 0, 0 };
    static const uint16_t s_dist_base[32] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577, 0, 0 };
    static const uint8_t s_dist_extra[32] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };
    static const uint8_t s_length_dezigzag[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
    static const uint16_t s_min_table_sizes[3] = { 257, 1, 4 };
    uint8_t *R = (uint8_t *)isaac_g(r_va);
    int status = -1;
    uint32_t num_bits, dist, counter, num_extra, bit_buf;
    const uint8_t *in_next = (const uint8_t *)isaac_g(in_next_va), *in_cur = in_next, *const in_end = in_next + isaac_r32(in_size_va);
    uint8_t *out_start = (uint8_t *)isaac_g(out_start_va), *out_next = (uint8_t *)isaac_g(out_next_va), *out_cur = out_next;
    uint8_t *const out_end = out_next_va ? out_next + isaac_r32(out_size_va) : NULL;
    uint32_t out_buf_size_mask = (flags & 4u) ? 0xffffffffu : ((uint32_t)(out_next - out_start) + isaac_r32(out_size_va)) - 1u, dist_from_out_buf_start;
    if (((out_buf_size_mask + 1u) & out_buf_size_mask) || (out_next < out_start)) {
        isaac_w32(in_size_va, 0u); isaac_w32(out_size_va, 0u);
        return -3;
    }
    num_bits = TF_U32(4); bit_buf = TF_U32(0x38); dist = TF_U32(0x20); counter = TF_U32(0x24); num_extra = TF_U32(0x28); dist_from_out_buf_start = TF_U32(0x3c);
    switch (TF_U32(0)) {
    case 0:
        bit_buf = num_bits = dist = counter = num_extra = TF_U32(8) = TF_U32(0xc) = 0;
        TF_U32(0x10) = TF_U32(0x1c) = 1;
        if (flags & 1u) {
            TF_GET_BYTE(1, TF_U32(8));
            TF_GET_BYTE(2, TF_U32(0xc));
            counter = (((TF_U32(8) * 256u + TF_U32(0xc)) % 31u != 0u) || (TF_U32(0xc) & 32u) || ((TF_U32(8) & 15u) != 8u));
            if (!(flags & 4u))
                counter |= (((1u << (8u + (TF_U32(8) >> 4))) > 32768u) || ((out_buf_size_mask + 1u) < (uint32_t)(1u << (8u + (TF_U32(8) >> 4)))));
            if (counter) { TF_CR_RETURN_FOREVER(36, -1); }
        }
        do {
            TF_GET_BITS(3, TF_U32(0x14), 3);
            TF_U32(0x18) = TF_U32(0x14) >> 1;
            if (TF_U32(0x18) == 0u) {
                TF_SKIP_BITS(5, num_bits & 7u);
                for (counter = 0; counter < 4u; ++counter) {
                    if (num_bits) TF_GET_BITS(6, TF_RAW_HEADER[counter], 8);
                    else TF_GET_BYTE(7, TF_RAW_HEADER[counter]);
                }
                if ((counter = ((uint32_t)TF_RAW_HEADER[0] | ((uint32_t)TF_RAW_HEADER[1] << 8))) != (uint32_t)(0xFFFFu ^ ((uint32_t)TF_RAW_HEADER[2] | ((uint32_t)TF_RAW_HEADER[3] << 8)))) {
                    TF_CR_RETURN_FOREVER(39, -1);
                }
                while ((counter) && (num_bits)) {
                    TF_GET_BITS(51, dist, 8);
                    while (out_cur >= out_end) { TF_CR_RETURN(52, 2); }
                    *out_cur++ = (uint8_t)dist;
                    counter--;
                }
                while (counter) {
                    uint32_t n;
                    while (out_cur >= out_end) { TF_CR_RETURN(9, 2); }
                    while (in_cur >= in_end) {
                        if (flags & 2u) { TF_CR_RETURN(38, 1); }
                        else { TF_CR_RETURN_FOREVER(40, -1); }
                    }
                    n = (uint32_t)(out_end - out_cur); if ((uint32_t)(in_end - in_cur) < n) n = (uint32_t)(in_end - in_cur); if (counter < n) n = counter;
                    memcpy(out_cur, in_cur, n);
                    in_cur += n; out_cur += n; counter -= n;
                }
            } else if (TF_U32(0x18) == 3u) {
                TF_CR_RETURN_FOREVER(10, -1);
            } else {
                if (TF_U32(0x18) == 1u) {
                    uint8_t *p = TF_CODE_SIZE(0);
                    uint32_t i;
                    TF_U32(0x2c) = 288u; TF_U32(0x30) = 32u;
                    ++g_tf_fix_blocks;
                    if (g_tf_fix_ready) {
                        /* round 75: the same tables as last time, copied rather than built.
                         * m_type = -1 is the state the build loop below exits in, so it
                         * runs zero iterations and the decode picks up as it always did. */
                        for (uint32_t t = 0; t < 2u; ++t) {
                            memcpy(TF_LOOKUP(t), g_tf_fix_lookup[t], sizeof g_tf_fix_lookup[0]);
                            memcpy(TF_TREE(t), g_tf_fix_tree[t], 1152);
                        }
                        memcpy(TF_CODE_SIZE(0), g_tf_fix_size[0], 288);
                        memcpy(TF_CODE_SIZE(1), g_tf_fix_size[1], 32);
                        TF_U32(0x18) = 0xffffffffu;
                        ++g_tf_fix_hits;
                    } else {
                        memset(TF_CODE_SIZE(1), 5, 32);
                        for (i = 0; i <= 143u; ++i) *p++ = 8;
                        for (; i <= 255u; ++i) *p++ = 9;
                        for (; i <= 279u; ++i) *p++ = 7;
                        for (; i <= 287u; ++i) *p++ = 8;
                        g_tf_fix_pending = 1u;      /* keep what this build produces */
                    }
                } else {
                    for (counter = 0; counter < 3u; counter++) {
                        TF_GET_BITS(11, TF_U32(0x2c + counter * 4u), (uint32_t)"\05\05\04"[counter]);
                        TF_U32(0x2c + counter * 4u) += s_min_table_sizes[counter];
                    }
                    memset(TF_CODE_SIZE(2), 0, 288);
                    for (counter = 0; counter < TF_U32(0x34); counter++) {
                        uint32_t sz;
                        TF_GET_BITS(14, sz, 3);
                        TF_CODE_SIZE(2)[s_length_dezigzag[counter]] = (uint8_t)sz;
                    }
                    TF_U32(0x34) = 19u;
                }
                for (; (int32_t)TF_U32(0x18) >= 0; TF_U32(0x18)--) {
                    int tree_next, tree_cur;
                    int16_t *pLookUp, *pTree;
                    uint8_t *pCode_size;
                    uint32_t i, j, used_syms, total, sym_index, next_code[17], total_syms[16], t;
                    t = TF_U32(0x18);
                    pLookUp = TF_LOOKUP(t); pTree = TF_TREE(t); pCode_size = TF_CODE_SIZE(t);
                    memset(total_syms, 0, sizeof(total_syms));
                    memset(pLookUp, 0, 2048); memset(pTree, 0, 1152);
                    for (i = 0; i < TF_U32(0x2c + t * 4u); ++i) total_syms[pCode_size[i]]++;
                    used_syms = 0, total = 0;
                    next_code[0] = next_code[1] = 0;
                    for (i = 1; i <= 15u; ++i) { used_syms += total_syms[i]; next_code[i + 1] = (total = ((total + total_syms[i]) << 1)); }
                    if ((65536u != total) && (used_syms > 1u)) { TF_CR_RETURN_FOREVER(35, -1); }
                    for (tree_next = -1, sym_index = 0; sym_index < TF_U32(0x2c + t * 4u); ++sym_index) {
                        uint32_t rev_code = 0, l, cur_code, code_size = pCode_size[sym_index];
                        if (!code_size) continue;
                        cur_code = next_code[code_size]++;
                        for (l = code_size; l > 0; l--, cur_code >>= 1) rev_code = (rev_code << 1) | (cur_code & 1u);
                        if (code_size <= TF_LOOKUP_BITS) {
                            int16_t k = (int16_t)((code_size << 9) | sym_index);
                            while (rev_code < TF_LOOKUP_SIZE) { pLookUp[rev_code] = k; rev_code += (1u << code_size); }
                            continue;
                        }
                        if (0 == (tree_cur = pLookUp[rev_code & (TF_LOOKUP_SIZE - 1)])) {
                            pLookUp[rev_code & (TF_LOOKUP_SIZE - 1)] = (int16_t)tree_next;
                            tree_cur = tree_next;
                            tree_next -= 2;
                        }
                        rev_code >>= (TF_LOOKUP_BITS - 1);
                        for (j = code_size; j > (TF_LOOKUP_BITS + 1); j--) {
                            tree_cur -= ((rev_code >>= 1) & 1u);
                            if (!pTree[-tree_cur - 1]) { pTree[-tree_cur - 1] = (int16_t)tree_next; tree_cur = tree_next; tree_next -= 2; }
                            else tree_cur = pTree[-tree_cur - 1];
                        }
                        tree_cur -= ((rev_code >>= 1) & 1u);
                        pTree[-tree_cur - 1] = (int16_t)sym_index;
                    }
                    if (t == 2u) {
                        for (counter = 0; counter < (TF_U32(0x2c) + TF_U32(0x30));) {
                            uint32_t sz;
                            TF_HUFF_DECODE(16, dist, TF_LOOKUP(2), TF_TREE(2));
                            if (dist < 16u) { TF_LEN_CODES[counter++] = (uint8_t)dist; continue; }
                            if ((dist == 16u) && (!counter)) { TF_CR_RETURN_FOREVER(17, -1); }
                            num_extra = (uint32_t)"\02\03\07"[dist - 16u];
                            TF_GET_BITS(18, sz, num_extra);
                            sz += (uint32_t)"\03\03\013"[dist - 16u];
                            memset(TF_LEN_CODES + counter, (dist == 16u) ? TF_LEN_CODES[counter - 1u] : 0, sz);
                            counter += sz;
                        }
                        if ((TF_U32(0x2c) + TF_U32(0x30)) != counter) { TF_CR_RETURN_FOREVER(21, -1); }
                        memcpy(TF_CODE_SIZE(0), TF_LEN_CODES, TF_U32(0x2c));
                        memcpy(TF_CODE_SIZE(1), TF_LEN_CODES + TF_U32(0x2c), TF_U32(0x30));
                    }
                }
                if (g_tf_fix_pending) {
                    /* the first static block just built the fixed tables: keep them.
                     * There is no suspension point between the branch that set this
                     * and here, so it cannot be another stream's build being kept. */
                    for (uint32_t t = 0; t < 2u; ++t) {
                        memcpy(g_tf_fix_lookup[t], TF_LOOKUP(t), sizeof g_tf_fix_lookup[0]);
                        memcpy(g_tf_fix_tree[t], TF_TREE(t), 1152);
                    }
                    memcpy(g_tf_fix_size[0], TF_CODE_SIZE(0), 288);
                    memcpy(g_tf_fix_size[1], TF_CODE_SIZE(1), 32);
                    g_tf_fix_ready = 1u;
                    g_tf_fix_pending = 0u;
                }
                for (;;) {
                    uint8_t *pSrc;
                    for (;;) {
                        if (((in_end - in_cur) < 4) || ((out_end - out_cur) < 2)) {
                            TF_HUFF_DECODE(23, counter, TF_LOOKUP(0), TF_TREE(0));
                            if (counter >= 256u) break;
                            while (out_cur >= out_end) { TF_CR_RETURN(24, 2); }
                            *out_cur++ = (uint8_t)counter;
                        } else {
                            int sym2;
                            uint32_t code_len;
                            if (num_bits < 15u) { bit_buf |= (((uint32_t)in_cur[0] | ((uint32_t)in_cur[1] << 8)) << num_bits); in_cur += 2; num_bits += 16; }
                            if ((sym2 = TF_LOOKUP(0)[bit_buf & (TF_LOOKUP_SIZE - 1)]) >= 0) code_len = (uint32_t)sym2 >> 9;
                            else { code_len = TF_LOOKUP_BITS; do { sym2 = TF_TREE(0)[~sym2 + ((bit_buf >> code_len++) & 1)]; } while (sym2 < 0); }
                            counter = (uint32_t)sym2;
                            bit_buf >>= code_len; num_bits -= code_len;
                            if (counter & 256u) break;
                            if (num_bits < 15u) { bit_buf |= (((uint32_t)in_cur[0] | ((uint32_t)in_cur[1] << 8)) << num_bits); in_cur += 2; num_bits += 16; }
                            if ((sym2 = TF_LOOKUP(0)[bit_buf & (TF_LOOKUP_SIZE - 1)]) >= 0) code_len = (uint32_t)sym2 >> 9;
                            else { code_len = TF_LOOKUP_BITS; do { sym2 = TF_TREE(0)[~sym2 + ((bit_buf >> code_len++) & 1)]; } while (sym2 < 0); }
                            bit_buf >>= code_len; num_bits -= code_len;
                            out_cur[0] = (uint8_t)counter;
                            if (sym2 & 256) { out_cur++; counter = (uint32_t)sym2; break; }
                            out_cur[1] = (uint8_t)sym2;
                            out_cur += 2;
                        }
                    }
                    if ((counter &= 511u) == 256u) break;
                    num_extra = s_length_extra[counter - 257u];
                    counter = s_length_base[counter - 257u];
                    if (num_extra) { uint32_t extra_bits; TF_GET_BITS(25, extra_bits, num_extra); counter += extra_bits; }
                    TF_HUFF_DECODE(26, dist, TF_LOOKUP(1), TF_TREE(1));
                    num_extra = s_dist_extra[dist];
                    dist = s_dist_base[dist];
                    if (num_extra) { uint32_t extra_bits; TF_GET_BITS(27, extra_bits, num_extra); dist += extra_bits; }
                    dist_from_out_buf_start = (uint32_t)(out_cur - out_start);
                    if ((dist > dist_from_out_buf_start) && (flags & 4u)) { TF_CR_RETURN_FOREVER(37, -1); }
                    pSrc = out_start + ((dist_from_out_buf_start - dist) & out_buf_size_mask);
                    if (((out_cur > pSrc ? out_cur : pSrc) + counter) > out_end) {
                        while (counter--) {
                            while (out_cur >= out_end) { TF_CR_RETURN(53, 2); }
                            *out_cur++ = out_start[(dist_from_out_buf_start++ - dist) & out_buf_size_mask];
                        }
                        continue;
                    }
                    else if ((counter >= 9u) && (counter <= dist)) {
                        const uint8_t *pSrc_end = pSrc + (counter & ~7u);
                        do { memcpy(out_cur, pSrc, 8); out_cur += 8; } while ((pSrc += 8) < pSrc_end);
                        if ((counter &= 7u) < 3u) {
                            if (counter) { out_cur[0] = pSrc[0]; if (counter > 1u) out_cur[1] = pSrc[1]; out_cur += counter; }
                            continue;
                        }
                    }
                    do { out_cur[0] = pSrc[0]; out_cur[1] = pSrc[1]; out_cur[2] = pSrc[2]; out_cur += 3; pSrc += 3; } while ((int32_t)(counter -= 3u) > 2);
                    if ((int32_t)counter > 0) { out_cur[0] = pSrc[0]; if ((int32_t)counter > 1) out_cur[1] = pSrc[1]; out_cur += counter; }
                }
            }
        } while (!(TF_U32(0x14) & 1u));
        if (flags & 1u) {                                   /* 1.x: the byte-align skip only ahead of the zlib trailer */
            TF_SKIP_BITS(32, num_bits & 7u);
            for (counter = 0; counter < 4u; ++counter) {
                uint32_t sz;
                if (num_bits) TF_GET_BITS(41, sz, 8);
                else TF_GET_BYTE(42, sz);
                TF_U32(0x10) = (TF_U32(0x10) << 8) | sz;
            }
        }
        TF_CR_RETURN_FOREVER(34, 0);
    default:
        break;                                            /* an unknown state falls out of the switch: failed */
    }
common_exit:
    TF_U32(4) = num_bits; TF_U32(0x38) = bit_buf; TF_U32(0x20) = dist; TF_U32(0x24) = counter; TF_U32(0x28) = num_extra; TF_U32(0x3c) = dist_from_out_buf_start;
    isaac_w32(in_size_va, (uint32_t)(in_cur - in_next));
    isaac_w32(out_size_va, (uint32_t)(out_cur - out_next));
    ++g_tinfl_calls; g_tinfl_in += (uint64_t)(in_cur - in_next); g_tinfl_out += (uint64_t)(out_cur - out_next); if (status == 0) ++g_tinfl_done;
    if ((flags & 9u) && (status >= 0)) {
        const uint8_t *ptr = out_next;
        uint32_t buf_len = (uint32_t)(out_cur - out_next);
        uint32_t i, s1 = TF_U32(0x1c) & 0xffffu, s2 = TF_U32(0x1c) >> 16;
        uint32_t block_len = buf_len % 5552u;
        while (buf_len) {
            for (i = 0; i + 7u < block_len; i += 8u, ptr += 8) {
                s1 += ptr[0], s2 += s1; s1 += ptr[1], s2 += s1; s1 += ptr[2], s2 += s1; s1 += ptr[3], s2 += s1;
                s1 += ptr[4], s2 += s1; s1 += ptr[5], s2 += s1; s1 += ptr[6], s2 += s1; s1 += ptr[7], s2 += s1;
            }
            for (; i < block_len; ++i) s1 += *ptr++, s2 += s1;
            s1 %= 65521u, s2 %= 65521u;
            buf_len -= block_len;
            block_len = 5552u;
        }
        TF_U32(0x1c) = (s2 << 16) + s1;
        if ((status == 0) && (flags & 1u) && (TF_U32(0x1c) != TF_U32(0x10))) status = -2;
    }
    return status;
}
#undef TF_HUFF_DECODE
#undef TF_HUFF_BITBUF_FILL
#undef TF_GET_BITS
#undef TF_SKIP_BITS
#undef TF_NEED_BITS
#undef TF_GET_BYTE
#undef TF_CR_RETURN_FOREVER
#undef TF_CR_RETURN
#undef TF_LEN_CODES
#undef TF_RAW_HEADER
#undef TF_TREE
#undef TF_LOOKUP
#undef TF_CODE_SIZE
#undef TF_TABLE
#undef TF_U32
#undef TF_LOOKUP_SIZE
#undef TF_LOOKUP_BITS

/* ---- libvorbis mdct_bitreverse (0x00abb750): a bounds guard -------------
 *
 * Every cutscene whose video carries a Vorbis audio track trapped here with
 * "memory access out of bounds", and the one video without audio played fine
 * -- so no ending video has ever played in this port. The function indexes
 *
 *     x[(n>>1) + bitrev[k]]
 *
 * with no clamp of its own; the loop's only bound is a pointer compare. If the
 * mdct_lookup it is handed is not the one mdct_init (0x00abab70) filled -- or
 * was filled with a wrong log2n, which is what bitrev's contents are derived
 * from -- the index leaves the arena and the whole run dies on it.
 *
 * The trap is worse than the symptom it guards: a run ends. This checks the
 * lookup before the lifted body runs, reports the values once so the real bug
 * can be found from a player's log, and skips the block when they are wrong.
 * A skipped block is a moment of wrong audio; the alternative is the run.
 */
int isaac_fast_vorbis_bitrev_ok(uint32_t init_va, uint32_t x_va) {
    uint32_t n, half, trig, bitrev, k, entries;
    static int reported;
    if (!fast_guest_ok(init_va, 0x14u)) return 0;
    n = isaac_r32(init_va);
    trig = isaac_r32(init_va + 0x08u);
    bitrev = isaac_r32(init_va + 0x0cu);
    /* n is a Vorbis blocksize: a power of two, 64..8192 */
    if (n < 64u || n > 8192u || (n & (n - 1u)) != 0u) goto bad;
    half = n >> 1;
    entries = n >> 2;                       /* bitrev holds n/4 ints */
    if (!fast_guest_ok(x_va, n * 4u) || !fast_guest_ok(trig, n * 4u)
        || !fast_guest_ok(bitrev, entries * 4u)) goto bad;
    /* and every index it will actually use has to land inside x[0..n) */
    for (k = 0; k < entries; k++) {
        int32_t idx = (int32_t)isaac_r32(bitrev + k * 4u);
        int64_t at = (int64_t)half + (int64_t)idx;
        if (at < 0 || at + 1 >= (int64_t)n) goto bad;
    }
    return 1;
bad:
    if (!reported) {
        reported = 1;
        isaac_log("[isaac][vorbis] mdct_bitreverse refused: lookup 0x%08x n %u trig 0x%08x bitrev 0x%08x x 0x%08x"
                  " -- the block is skipped rather than trapping the run",
                  init_va, n, trig, bitrev, x_va);
    }
    return 0;
}

/* ---- the vertex-quad copy constructor (0x00a10fa0) ---------------------
 *
 * Round 90d. The loaded-floor profile puts 2.2% of the frame in this, and all
 * of it is thrown away. The body initialises the whole 112-byte quad -- eight
 * dwords zeroed, then four vec2 from DAT_00c7b640, then four calls to
 * 0x00a0f550(0xffffffff) writing five floats each -- and then copies 0x1c = 28
 * dwords (112 bytes) from the source over the top of it. 8 + 4*5 = 28: the
 * copy covers every dword the prologue wrote, so the prologue is dead.
 *
 * 0x00a0f550 writes only through its own ECX (five floats) and touches no
 * global and no allocator, so dropping those calls changes nothing outside
 * the object. What is left is the copy.
 *
 * ISAAC_FASTPATH_VERIFY=1 byte-compares the 112 bytes against the lifted body
 * on the game's own data, which is how this is checked rather than argued.
 */
int isaac_fast_quad_copy_ok(uint32_t self_va, uint32_t src_va) {
    if (!fast_guest_ok(self_va, 112u) || !fast_guest_ok(src_va, 112u)) return 0;
    return 1;
}

void isaac_fast_quad_copy(uint32_t self_va, uint32_t src_va) {
    memcpy(isaac_g(self_va), isaac_g(src_va), 112u);
}

/* 0x004071c0, the 44-byte copy the per-layer sprite draw and the per-entity
 * render both call. thiscall, source on the stack, ret 4, EAX = this.
 * Two movups, one movq, one dword: 16+16+8+4. Nothing else is touched. */
int isaac_fast_copy44_ok(uint32_t self_va, uint32_t src_va) {
    if (!fast_guest_ok(self_va, 44u) || !fast_guest_ok(src_va, 44u)) return 0;
    return 1;
}

void isaac_fast_copy44(uint32_t self_va, uint32_t src_va) {
    memcpy(isaac_g(self_va), isaac_g(src_va), 44u);
}

/* 0x00a112a0 is this copy. 0x00a11210 writes a constant block first and then
 * the same 36 bytes over every one of those stores, so the constants are
 * dead and the function is this copy too. thiscall, ret 4, EAX = this.
 * 0x00a112a0's 24 callers are all in the room render; 0x00a11210 is the
 * per-quad call inside the vertex packer. */
int isaac_fast_copy36_ok(uint32_t self_va, uint32_t src_va) {
    if (!fast_guest_ok(self_va, 36u) || !fast_guest_ok(src_va, 36u)) return 0;
    return 1;
}

void isaac_fast_copy36(uint32_t self_va, uint32_t src_va) {
    memcpy(isaac_g(self_va), isaac_g(src_va), 36u);
}

/* 0x00a14c00: only the unchanged-value exit. The PE's 0x00a15040 lookup
 * compares each name BEFORE testing slot+4 == 1, and returns the first active
 * match. Revalidate any cached slot against live guest memory.
 * The incoming type selects the comparison width, not the stored slot type.
 * All insertion/allocation/version/snapshot rebuilding stays in the lift. */
static uint32_t uniform_r32(uint32_t va) {
    uint32_t value;
    memcpy(&value, isaac_g(va), sizeof value);
    return value;
}

static uint32_t uniform_size(uint32_t type) {
    /* Raw PE jump table 0x00a14f10 and its MOV ESI,imm targets, SHA 5129df723e64.
     * Both invalid bands must still run the original logger. */
    static const uint8_t sizes[21] = {
        4, 8, 12, 16, 4, 8, 12, 16, 4, 8, 12, 16,
        16, 24, 32, 24, 36, 48, 32, 48, 64
    };
    return type >= 8u && type <= 28u ? sizes[type - 8u] : 0u;
}

typedef struct {
    uint32_t lo, hi, seh;
} UniformFrame;

/* The original writes its dead stack frame and temporarily changes FS:[0].
 * Do not skip those writes when they could change an input read. The lookup's
 * last PUSH reaches aligned EBP-0x64; no other callee runs on this exit. */
static int uniform_frame_at(uint32_t esp, uint32_t seh, UniformFrame *f) {
    if (esp < 0x1080u || !isaac_fast_guest_range(esp, 20u)
        || seh < 0x1000u || !isaac_fast_guest_range(seh, 4u))
        return 0;
    f->lo = ((esp - 12u) & ~7u) - 0x64u;
    f->hi = esp;
    f->seh = seh;
    return !(f->seh < esp + 20u && f->seh + 4u > f->lo)
        && !(f->seh < 0x00bf93b8u && f->seh + 4u > 0x00bf93b4u)
        && !(f->lo < 0x00bf93b8u && f->hi > 0x00bf93b4u);
}

static int uniform_frame(const CpuState *s, UniformFrame *f) {
    return uniform_frame_at(s->ESP, s->FS_OFFSET, f);
}

static int uniform_range(uint32_t va, uint32_t len, const UniformFrame *f) {
    return va >= 0x1000u && isaac_fast_guest_range(va, len)
        && !(len && va < f->hi && va + len > f->lo)
        && !(len && va < f->seh + 4u && va + len > f->seh);
}

/* Contiguous readable bytes before a guest boundary or an original write.
 * This bounds the native string walk without strlen/strcmp overreads. */
static uint32_t uniform_string_room(uint32_t va, const UniformFrame *f) {
    if (!uniform_range(va, 1u, f)) return 0u;
    uint32_t end = isaac_guest_region_end(va);
    if (!end) return 0u;
    if (va < f->lo && f->lo < end) end = f->lo;
    if (va < f->seh && f->seh < end) end = f->seh;
    return end - va;
}

static int uniform_name_equal(uint32_t a, uint32_t an, uint32_t b, uint32_t bn) {
    uint32_t n = an < bn ? an : bn;
    const uint8_t *ap = isaac_g(a), *bp = isaac_g(b);
    for (uint32_t i = 0; i < n; ++i) {
        if (ap[i] != bp[i]) return 0;
        if (!ap[i]) return 1;
    }
    return -1;  /* Let the original perform the invalid/unterminated read. */
}

/* 0xa14d3c stores a pointer to a copied C string.
 * Cache only a lookup hint. Never retain a version, value or host pointer. */
typedef struct {
    uint32_t shader, name, vec_beg, vec_end, slot_va, name_bytes;
} UniformCacheEntry;
static UniformCacheEntry g_su_cache[256];

/* Both spans are checked by the caller. Two possibly overlapping loads
 * include the final byte without reading past a name or a vec3. */
static inline __attribute__((always_inline)) int uniform_same_bytes(uint32_t a, uint32_t b, uint32_t n) {
    if (n >= 8u && n <= 16u) {
        uint64_t x, y, u, v;
        memcpy(&x, isaac_g(a), 8u); memcpy(&y, isaac_g(b), 8u);
        memcpy(&u, isaac_g(a + n - 8u), 8u); memcpy(&v, isaac_g(b + n - 8u), 8u);
        return ((x ^ y) | (u ^ v)) == 0u;
    }
    if (n == 4u) return uniform_r32(a) == uniform_r32(b);
    return memcmp(isaac_g(a), isaac_g(b), n) == 0;
}

static int uniform_cached_match(const UniformCacheEntry *e, const UniformFrame *f,
                                int name_in_rdata) {
    const uint32_t slot = e->slot_va, name = e->name;
    if (slot < e->vec_beg || slot > e->vec_end - 24u || (slot - e->vec_beg) % 24u
        || uniform_r32(slot + 4u) != 1u) return 0;
    const uint32_t sn = uniform_r32(slot), n = e->name_bytes;
    if (sn == name && name_in_rdata && slot == e->vec_beg) return 1;
    /* Recheck both spans, including the NUL, even at reused addresses.
     * Longer strings take the full bounded lookup below. */
    if (!n || n > 64u || !uniform_range(name, n, f) || isaac_r8(name + n - 1u)) return 0;
    if (sn != name && (!uniform_range(sn, n, f) || !uniform_same_bytes(name, sn, n))) return 0;
    if (slot == e->vec_beg) return 1;

    /* An earlier row could have become the first active match in place.
     * With no guest mutation counter, bound the fast check to 64 rows.
     * Unsafe spans and ambiguous matches take the ordered search. */
    if (slot - e->vec_beg > 64u * 24u || (n < 8u && !uniform_range(name, 8u, f))) return 0;
    uint64_t prefix;
    memcpy(&prefix, isaac_g(name), 8u);
    /* On little-endian Wasm the lowest set bit marks the first NUL's
     * high bit. Include that byte and ignore everything after it, even
     * if the key was shortened in place. No NUL gives an all-ones mask. */
    const uint64_t zeros = (prefix - 0x0101010101010101ull) & ~prefix & 0x8080808080808080ull;
    const uint64_t mask = zeros ^ (zeros - 1u);
    uint32_t limit = f->lo < f->seh ? f->lo : f->seh;
    if (limit > ISAAC_GUEST_LIMIT_VA) limit = ISAAC_GUEST_LIMIT_VA;
    for (uint32_t p = e->vec_beg; p < slot; p += 24u) {
        uint32_t prev = uniform_r32(p);
        if (prev < 0x1000u || prev > limit - 8u) return 0;
        uint64_t other;
        memcpy(&other, isaac_g(prev), 8u);
        if (((other ^ prefix) & mask) == 0u) {
            /* Even an inactive duplicate must be readable up to the
             * incoming terminator. It cannot shadow the cached match. */
            if (n <= limit - prev && uniform_r32(p + 4u) != 1u) continue;
            if (zeros || n <= 8u || n > limit - prev
                || uniform_name_equal(name + 8u, n - 8u, prev + 8u, n - 8u) != 0) return 0;
        }
    }
    return 1;
}

static uint32_t uniform_find_slot(uint32_t shader, uint32_t name, uint32_t begin,
                                  uint32_t end, const UniformFrame *f) {
    const uint32_t h = ((shader >> 3) ^ (shader >> 12) ^ name ^ (name >> 8)) & 255u;
    UniformCacheEntry *e = &g_su_cache[h];
    const int name_in_rdata = name >= ISAAC_RDATA_VA && name < ISAAC_DATA_VA && uniform_range(name, 1u, f);
    if (e->shader == shader && e->name == name && e->vec_beg == begin && e->vec_end == end
        && uniform_cached_match(e, f, name_in_rdata)) return e->slot_va;

    uint32_t name_room = 0u, name_len = 0u;
    const uint8_t *name_p = NULL;
    uint32_t name_prefix = 0u;
    int have_name = 0;
    for (uint32_t slot = begin; slot < end; slot += 24u) {
        uint32_t sn = uniform_r32(slot);
        int equal;
        if (sn == name && name_in_rdata) {
            equal = 1;
        } else {
            if (!have_name) {
                name_room = uniform_string_room(name, f);
                if (!name_room) return 0;
                name_p = (const uint8_t *)isaac_g(name);
                const uint8_t *name_nul = (const uint8_t *)memchr(name_p, 0, name_room);
                if (!name_nul) return 0;
                name_len = (uint32_t)(name_nul - name_p);
                if (name_len >= 3u) name_prefix = uniform_r32(name);
                have_name = 1;
            }
            if (sn == name) {
                equal = 1;
            } else {
                uint32_t bn = uniform_string_room(sn, f);
                if (bn > name_len && name_len >= 3u) {
                    /* Both spans include the terminator. Reject unrelated
                     * keys in one unaligned load before comparing the tail. */
                    const uint8_t *bp = (const uint8_t *)isaac_g(sn);
                    equal = uniform_r32(sn) == name_prefix &&
                        (name_len == 3u || memcmp(bp + 4, name_p + 4, name_len - 3u) == 0);
                } else {
                    equal = uniform_name_equal(name, name_room, sn, bn);
                    if (equal < 0) return 0;
                }
            }
        }
        if (!equal || uniform_r32(slot + 4u) != 1u) continue;
        *e = (UniformCacheEntry){shader, name, begin, end, slot, have_name ? name_len + 1u : 0u};
        return slot;
    }
    return 0;
}

static inline uint32_t uniform_latest(uint32_t slot, uint32_t size, const UniformFrame *f) {
    uint32_t versions = uniform_r32(slot + 12u);
    uint32_t vend = uniform_r32(slot + 16u);
    if (vend <= versions || (vend - versions) % 4u
        || !uniform_range(versions, vend - versions, f)) return 0;
    uint32_t latest = uniform_r32(vend - 4u);
    return uniform_range(latest, size, f) ? latest : 0u;
}

int isaac_fast_shader_uniform(CpuState *s) {
    UniformFrame f;
    if (!uniform_frame(s, &f) || !uniform_range(s->ECX, 0x4cu, &f)) return 0;
    uint32_t name = uniform_r32(s->ESP + 4u);
    uint32_t size = uniform_size(uniform_r32(s->ESP + 8u));
    uint32_t data = uniform_r32(s->ESP + 12u);
    if (!size || !uniform_range(data, size, &f)) return 0;
    uint32_t begin = uniform_r32(s->ECX + 0x34u);
    uint32_t end = uniform_r32(s->ECX + 0x38u);
    if (end <= begin || (end - begin) % 24u
        || !uniform_range(begin, end - begin, &f)) return 0;
    uint32_t slot = uniform_find_slot(s->ECX, name, begin, end, &f);
    if (!slot) return 0;
    uint32_t latest = uniform_latest(slot, size, &f);
    if (!latest) return 0;
    const uint8_t *lp = (const uint8_t *)isaac_g(latest);
    const uint8_t *dp = (const uint8_t *)isaac_g(data);
    if (size == 4u) {
        uint32_t a, b; memcpy(&a, lp, 4); memcpy(&b, dp, 4);
        if (a != b) return 0;
    } else if (size == 8u || size == 12u) {
        uint64_t a, b; memcpy(&a, lp, 8); memcpy(&b, dp, 8);
        if (a != b || (size == 12u && uniform_r32(latest + 8u) != uniform_r32(data + 8u))) return 0;
    } else if (size == 16u) {
        uint64_t a0, a1, b0, b1;
        memcpy(&a0, lp, 8); memcpy(&b0, dp, 8);
        memcpy(&a1, lp + 8, 8); memcpy(&b1, dp + 8, 8);
        if (((a0 ^ b0) | (a1 ^ b1)) != 0ull) return 0;
    } else if (memcmp(lp, dp, size)) {
        return 0;
    }
    /* All valid widths are multiples of four. The final load leaves EAX
     * holding the last word; CMP EDI,-4 sets these six arithmetic flags.
     * POP ECX retrieves cookie XOR aligned EBP, without a cookie call. */
    s->EAX = uniform_r32(latest + size - 4u);
    s->EDX = data + size;
    s->ECX = uniform_r32(0x00bf93b4u) ^ ((s->ESP - 12u) & ~7u);
    s->CF = s->AF = s->SF = s->OF = 0u;
    s->PF = s->ZF = 1u;
    s->EIP = uniform_r32(s->ESP);
    s->ESP += 20u;
    return 1;
}

/* 0x00683060. The first three keys are always submitted, the last two
 * only with color. Only cache vectors filled entirely by distinct active
 * requested keys. In such a vector a duplicate would necessarily displace a
 * required key. Extra rows (including inactive rows) always get the ordered
 * search, since they could become the first match without a vector resize. */
enum { U_TEXTURE, U_PIXEL, U_CLIP, U_OFFSET, U_COLOR, U_COUNT };
typedef struct {
    uint32_t shader, begin, end, count, slot_off[U_COUNT];
} UniformBatchLayout;
static UniformBatchLayout g_uniform_batch[32];

static inline uint64_t uniform_word(const void *p) {
    uint64_t v;
    memcpy(&v, p, sizeof v);
    return v;
}

/* Callers check the spans up front. Include the terminator, even for the
 * live PE literals. Each comparison stays inside the checked span. */
static inline int uniform_key12(const char *p, const char *key) {
    uint32_t a, b;
    memcpy(&a, p + 8, 4);
    memcpy(&b, key + 8, 4);
    return uniform_word(p) == uniform_word(key) && a == b;
}

static inline __attribute__((always_inline)) int uniform_key(const char *p, unsigned id) {
    switch (id) {
    case U_TEXTURE: return uniform_key12(p, "TextureSize");
    case U_PIXEL:   return uniform_word(p) == uniform_word("PixelationAmount")
                        && uniform_word(p + 8) == uniform_word("onAmount") && !p[16];
    case U_CLIP:    return uniform_word(p) == uniform_word("ClipPlane") && p[8] == 'e' && !p[9];
    case U_OFFSET:  return uniform_key12(p, "ColorOffset");
    case U_COLOR:   return uniform_word(p) == uniform_word("Colorize") && !p[8];
    default:        return 0;
    }
}

/* Most names, versions and payloads live below both the skipped stack and
 * FS:[0]. For higher addresses keep the full alias and overflow checks. */
static inline __attribute__((always_inline)) int uniform_batch_value(
        uint32_t slot, unsigned id, uint32_t esp, uint32_t color,
        uint32_t limit, const UniformFrame *f) {
    static const uint8_t widths[U_COUNT] = {8, 4, 12, 12, 16};
    static const uint8_t offsets[U_COUNT] = {16, 24, 28, 32, 16};
    uint32_t width = widths[id], data = (id < U_OFFSET ? esp : color) + offsets[id];
    uint32_t begin = uniform_r32(slot + 12u), end = uniform_r32(slot + 16u);
    uint32_t latest;
    if (begin >= 0x1000u && end > begin && end <= limit && !((end - begin) & 3u)) {
        latest = uniform_r32(end - 4u);
        if (latest < 0x1000u || (latest > limit - width && !uniform_range(latest, width, f))) return 0;
    } else {
        latest = uniform_latest(slot, width, f);
        if (!latest) return 0;
    }
    return uniform_same_bytes(latest, data, width);
}

/* A cache miss also covers a shader reused at the same address and a
 * permutation of the rows in place. Do not publish a partial layout. */
static int uniform_batch_scan(UniformBatchLayout *entry, uint32_t shader, uint32_t begin,
                              uint32_t end, unsigned count, uint32_t esp, uint32_t color,
                              uint32_t limit, const UniformFrame *f) {
    UniformBatchLayout next = {shader, begin, end, count, {0}};
    unsigned need = (1u << count) - 1u;
    for (uint32_t slot = begin; slot < end; slot += 24u) {
        uint32_t name = uniform_r32(slot);
        /* The PE reads names before testing the active flag. */
        if ((name < 0x1000u || name > limit - 17u) && !uniform_range(name, 17u, f)) return 0;
        if (uniform_r32(slot + 4u) != 1u) continue;
        const char *p = isaac_g(name);
        unsigned id;
        switch (p[0]) {
        case 'T': id = U_TEXTURE; break;
        case 'P': id = U_PIXEL; break;
        case 'C':
            id = p[1] == 'l' ? U_CLIP : p[5] == 'i' ? U_COLOR : U_OFFSET;
            break;
        default: continue;
        }
        if (!(need & (1u << id)) || !uniform_key(p, id)) continue;
        if (!uniform_batch_value(slot, id, esp, color, limit, f)) return 0;
        next.slot_off[id] = slot - begin;
        need &= ~(1u << id);
        if (!need) {
            if (end - begin == count * 24u) *entry = next;
            return 1;
        }
    }
    return 0;
}

/* The cached offsets form a permutation of the entire vector. Revalidate
 * each name, active flag, latest version and payload. Never cache guest
 * pointers to names, version lists or data. A changed key needs a rescan. */
static inline __attribute__((always_inline)) int uniform_batch_row(
        const UniformBatchLayout *entry, unsigned id, uint32_t esp, uint32_t color,
        uint32_t limit, const UniformFrame *f) {
    uint32_t slot = entry->begin + entry->slot_off[id];
    uint32_t name = uniform_r32(slot);
    if (uniform_r32(slot + 4u) != 1u) return 0;
    if ((name < 0x1000u || name > limit - 17u) && !uniform_range(name, 17u, f)) return 0;
    if (!uniform_key(isaac_g(name), id)) return -1;
    return uniform_batch_value(slot, id, esp, color, limit, f);
}

/* In the van-heavy trace TextureSize changed in 7355 of 7811 changed
 * batches. Keep each width constant and test the common rejects first. */
static int uniform_batch_cached(const UniformBatchLayout *entry, uint32_t esp, uint32_t color,
                                uint32_t limit, const UniformFrame *f) {
    int r = uniform_batch_row(entry, U_TEXTURE, esp, color, limit, f);
    if (r == 1 && entry->count == 5u) {
        r = uniform_batch_row(entry, U_OFFSET, esp, color, limit, f);
        if (r == 1) r = uniform_batch_row(entry, U_COLOR, esp, color, limit, f);
    }
    if (r == 1) r = uniform_batch_row(entry, U_PIXEL, esp, color, limit, f);
    if (r == 1) r = uniform_batch_row(entry, U_CLIP, esp, color, limit, f);
    return r;
}

int isaac_fast_683060_uniforms(CpuState *s, uint32_t esp, uint32_t shader,
                               uint32_t color, uint32_t with_color) {
    if (esp < 0x1094u) return 0;
    UniformFrame f = {((esp - 32u) & ~7u) - 0x64u, esp, s->FS_OFFSET};
    const int colors = (with_color & 0xffu) != 0u;
    /* All setters use the same ESP. Exclude the five pushes, the aligned
     * callee frame and the temporary exception chain from every input. */
    if (!fast_guest_ok(f.lo, esp - f.lo + 64u) || !fast_guest_ok(f.seh, 4u)
        || (f.seh < esp + 64u && f.seh + 4u > f.lo)
        || !uniform_range(shader, 0x4cu, &f)) return 0;
    uint32_t begin = uniform_r32(shader + 0x34u), end = uniform_r32(shader + 0x38u);
    if (end <= begin || !uniform_range(begin, end - begin, &f)) return 0;
    uint32_t limit = f.lo < f.seh ? f.lo : f.seh;
    if (limit > ISAAC_GUEST_LIMIT_VA) limit = ISAAC_GUEST_LIMIT_VA;
    unsigned count = colors ? 5u : 3u;
    unsigned hash = (((shader >> 3) ^ (shader >> 12)) & 15u) * 2u + colors;
    UniformBatchLayout *entry = &g_uniform_batch[hash];
    if (colors && !uniform_range(color, 44u, &f)) return 0;
    int matched = -1;
    if (entry->shader == shader && entry->begin == begin && entry->end == end && entry->count == count)
        matched = uniform_batch_cached(entry, esp, color, limit, &f);
    if (!matched) return 0;
    if (matched < 0 && ((end - begin) % 24u ||
        !uniform_batch_scan(entry, shader, begin, end, count, esp, color, limit, &f))) return 0;

    /* Defer the live literal checks until the batch can actually succeed. */
    if (!uniform_range(0x00bf93b4u, 4u, &f) || !uniform_range(0x00b65040u, 0x6cdu, &f)
        || !uniform_key(isaac_g(0x00b656f0u), U_TEXTURE)
        || !uniform_key(isaac_g(0x00b656fcu), U_PIXEL)
        || !uniform_key(isaac_g(0x00b655d8u), U_CLIP)
        || (colors && (!uniform_key(isaac_g(0x00b650a0u), U_COLOR)
                   || !uniform_key(isaac_g(0x00b65040u), U_OFFSET)))) return 0;

    /* Rebuild the last call's five pushes and its return state. The lifted
     * tail retains the virtual call, release callback and SEH cleanup. */
    uint32_t cookie = uniform_r32(0x00bf93b4u) ^ ((esp - 32u) & ~7u);
    uint32_t args[] = {0x00683175u, 0x00b655d8u, 10u, esp + 0x1cu, cookie};
    memcpy(isaac_g(esp - 20u), args, sizeof args);
    s->ESP = esp;
    s->EBP = esp + 60u;
    s->ESI = shader;
    s->EDI = color;
    s->EAX = uniform_r32(esp + 0x24u);
    s->ECX = cookie;
    s->EDX = esp + 0x28u;
    s->EIP = 0x00683175u;
    s->CF = s->AF = s->SF = s->OF = 0u;
    s->PF = s->ZF = 1u;
    return 1;
}

/* Mode 2 snapshots live uniform state, not the original's dead stack scratch:
 * receiver, live slots/names, all version pointer lists and tracked allocations
 * (including old versions), live snapshot indices, input name/data, call args,
 * cookie and FS:[0]. Unused vector capacity is outside this comparison scope.
 * A single host allocation contains [VA, length, bytes] records. No guest
 * allocator or guest write is involved; inability to snapshot means fallback. */
typedef struct {
    size_t bytes;
    uint8_t records[];
} UniformSnapshot;

static int uniform_capture(uint8_t *out, size_t *used, uint32_t va,
                           uint32_t len, const UniformFrame *f) {
    if (!len) return 1;
    if (!uniform_range(va, len, f) || *used > SIZE_MAX - 8u - len) return 0;
    if (out) {
        memcpy(out + *used, &va, 4u);
        memcpy(out + *used + 4u, &len, 4u);
        memcpy(out + *used + 8u, isaac_g(va), len);
    }
    *used += 8u + len;
    return 1;
}

static int uniform_capture_name(uint8_t *out, size_t *used, uint32_t va,
                                const UniformFrame *f) {
    uint32_t room = uniform_string_room(va, f);
    const uint8_t *end = room ? memchr(isaac_g(va), 0, room) : NULL;
    return end && uniform_capture(out, used, va,
                                  (uint32_t)(end - (const uint8_t *)isaac_g(va)) + 1u, f);
}

static int uniform_capture_vector(uint8_t *out, size_t *used, uint32_t begin,
                                  uint32_t end, uint32_t stride, const UniformFrame *f) {
    return end >= begin && !((end - begin) % stride)
        && uniform_capture(out, used, begin, end - begin, f);
}

static int uniform_snapshot_walk(const CpuState *s, uint8_t *out, size_t *used, int batch) {
    UniformFrame f;
    if (!uniform_frame(s, &f)) return 0;
    if (batch) f.hi += 20u; /* Exclude the five pushes from the live graph. */
    if (!uniform_capture(out, used, s->ECX, 0x4cu, &f)
        || !uniform_capture(out, used, 0x00bf93b4u, 4u, &f)) return 0;
    /* FS:[0] is restored on return, but cannot pass the input-alias guard. */
    UniformFrame no_seh = f;
    no_seh.seh = 0u;
    if (!uniform_capture(out, used, s->FS_OFFSET, 4u, &no_seh)) return 0;
    if (batch) {
        if (!uniform_capture(out, used, s->ESP + 36u, 24u, &f)) return 0;
    } else if (!uniform_capture(out, used, s->ESP, 20u, &f)
               || !uniform_capture_name(out, used, uniform_r32(s->ESP + 4u), &f)
               || !uniform_capture(out, used, uniform_r32(s->ESP + 12u),
                                   uniform_size(uniform_r32(s->ESP + 8u)), &f)) return 0;
    uint32_t begin = uniform_r32(s->ECX + 0x34u), end = uniform_r32(s->ECX + 0x38u);
    if (!uniform_capture_vector(out, used, begin, end, 24u, &f)
        || !uniform_capture_vector(out, used, uniform_r32(s->ECX + 0x40u),
                                   uniform_r32(s->ECX + 0x44u), 4u, &f)) return 0;
    for (uint32_t slot = begin; slot < end; slot += 24u) {
        uint32_t vb = uniform_r32(slot + 12u), ve = uniform_r32(slot + 16u);
        if (!uniform_capture_name(out, used, uniform_r32(slot), &f)
            || !uniform_capture_vector(out, used, vb, ve, 4u, &f)) return 0;
        for (uint32_t p = vb; p < ve; p += 4u) {
            uint32_t buffer = uniform_r32(p);
            if (buffer < 4u || !uniform_range(buffer - 4u, 4u, &f)) return 0;
            uint32_t len = uniform_r32(buffer - 4u);
            if (len > UINT32_MAX - 4u
                || !uniform_capture(out, used, buffer - 4u, len + 4u, &f)) return 0;
        }
    }
    return 1;
}

static UniformSnapshot *uniform_snapshot(const CpuState *s, int batch) {
    size_t bytes = 0u;
    if (!uniform_snapshot_walk(s, NULL, &bytes, batch) || bytes > SIZE_MAX - sizeof(UniformSnapshot))
        return NULL;
    UniformSnapshot *snapshot = malloc(sizeof(*snapshot) + bytes);
    if (!snapshot) return NULL;
    snapshot->bytes = bytes;
    bytes = 0u;
    if (!uniform_snapshot_walk(s, snapshot->records, &bytes, batch)) {
        free(snapshot);
        return NULL;
    }
    return snapshot;
}

void *isaac_fast_shader_uniform_snapshot(const CpuState *s) {
    return uniform_snapshot(s, 0);
}

int isaac_fast_shader_uniform_verify(const void *saved, int restore) {
    const UniformSnapshot *snapshot = saved;
    int equal = 1;
    for (size_t p = 0u; p < snapshot->bytes;) {
        uint32_t va, len;
        memcpy(&va, snapshot->records + p, 4u);
        memcpy(&len, snapshot->records + p + 4u, 4u);
        if (!isaac_fast_verify_equal(snapshot->records + p + 8u, va, len)) {
            equal = 0;
            if (restore) memcpy(isaac_g(va), snapshot->records + p + 8u, len);
        }
        p += 8u + len;
    }
    return equal;
}

/* Mode 2 takes its baseline before trying the batch. Restore the five
 * pushes, run the original calls (including each setter's own verifier),
 * then compare at 0x683175 before the first virtual call can change state. */
typedef struct {
    UniformSnapshot *graph;
    CpuState cpu;
    uint32_t pushes[5];
} UniformBatchCheck;

void *isaac_fast_683060_predict(const CpuState *s, uint32_t esp, uint32_t shader,
                               uint32_t color, uint32_t with_color) {
    if (esp < 20u || !fast_guest_ok(esp - 20u, 84u)) return NULL;
    CpuState entry = *s;
    entry.ESP = esp - 20u;
    entry.ECX = shader;
    UniformSnapshot *graph = uniform_snapshot(&entry, 1);
    if (!graph) return NULL;
    uint32_t saved[5];
    memcpy(saved, isaac_g(entry.ESP), sizeof saved);
    CpuState host = *s;
    int handled = isaac_fast_683060_uniforms(&host, esp, shader, color, with_color);
    UniformBatchCheck *check = handled ? malloc(sizeof(*check)) : NULL;
    if (check) {
        check->graph = graph;
        check->cpu = host;
        memcpy(check->pushes, isaac_g(entry.ESP), sizeof saved);
    }
    if (!handled && (memcmp(&host, s, sizeof host) || memcmp(saved, isaac_g(entry.ESP), sizeof saved)))
        isaac_fastpath_mismatch("683060 reject", esp, shader);
    memcpy(isaac_g(entry.ESP), saved, sizeof saved);
    if (!isaac_fast_shader_uniform_verify(graph, 1))
        isaac_fastpath_mismatch("683060 host write", esp, shader);
    if (!check) free(graph);
    return check;
}

void isaac_fast_683060_verify(void *prediction, const CpuState *s) {
    UniformBatchCheck *check = prediction;
    if (memcmp(&check->cpu, s, sizeof *s)
        || memcmp(check->pushes, isaac_g(check->cpu.ESP - 20u), sizeof check->pushes)
        || !isaac_fast_shader_uniform_verify(check->graph, 0))
        isaac_fastpath_mismatch("683060", check->cpu.ESP, s->ESP);
    isaac_fastpath_count(0x00683060u, 2);
    free(check->graph);
    free(check);
}

/* ---- per-quad scale inside the vertex packer (0x00a671b0) ---------------
 *
 * Round 92. The packer's hot loop walks one 0x24-byte element per quad.
 * EDI points just past it. When the byte at [EDI-4] is set, the eight floats
 * at [EDI-0x24] are divided by the viewport width and height, stored as
 * uint32 at [scale+0x10] and [scale+0x14] and converted the unsigned way
 * (cvtdq2pd, then +2^32 when the high bit is set, then cvtpd2ps). The byte
 * is cleared, so a quad is divided once. Then, always, the same eight floats
 * are multiplied by the two floats at [scale+0x20] and [scale+0x24], x then
 * y, four corners. That is the body from 0x00a67435 to 0x00a6756c. */
static float isaac_fast_u32_to_f32(uint32_t bits) {
    double d = (double)(int32_t)bits;
    if (bits & 0x80000000u) d += 4294967296.0;
    return (float)d;
}

void isaac_fast_entity_quad_scale(uint32_t elem_end, uint32_t scale) {
    float *p = (float *)isaac_g(elem_end - 0x24u);
    float mx, my;
    unsigned i;
    if (*(uint8_t *)isaac_g(elem_end - 4u) != 0) {
        float sx = isaac_fast_u32_to_f32(*(uint32_t *)isaac_g(scale + 0x10u));
        float sy = isaac_fast_u32_to_f32(*(uint32_t *)isaac_g(scale + 0x14u));
        *(uint8_t *)isaac_g(elem_end - 4u) = 0;
        for (i = 0; i < 4u; ++i) {
            p[i * 2u] /= sx;
            p[i * 2u + 1u] /= sy;
        }
    }
    memcpy(&mx, isaac_g(scale + 0x20u), 4);
    memcpy(&my, isaac_g(scale + 0x24u), 4);
    for (i = 0; i < 4u; ++i) {
        p[i * 2u] *= mx;
        p[i * 2u + 1u] *= my;
    }
}

/* The 112-byte quad's four corners, 0x00a676fd..0x00a677f6. Each corner is
 * rgb floats followed by a scalar: the scalar multiplies the three floats
 * and is stored back unchanged, and the dword after the corner is cleared.
 * Corners sit at +0x20, +0x34, +0x48 and +0x5c. */
void isaac_fast_entity_quad_tint(uint32_t quad) {
    static const uint32_t corner[] = { 0x20u, 0x34u, 0x48u, 0x5cu };
    unsigned i;
    for (i = 0; i < 4u; ++i) {
        float rgb[3], a;
        uint32_t at = quad + corner[i];
        memcpy(rgb, isaac_g(at), 12);
        memcpy(&a, isaac_g(at + 0xcu), 4);
        rgb[0] *= a;
        rgb[1] *= a;
        rgb[2] *= a;
        memcpy(isaac_g(at), rgb, 12);
        *(uint32_t *)isaac_g(at + 0x10u) = 0;
    }
}

/* The allocation and offset selection precede this block (0x00a678d1..
 * 0x00a67aef). Read the current descriptor here, never across those calls.
 * Rejection is read-only: unsupported formats must still reach the original
 * logger and its potentially mutating callbacks. Accepted layouts make no
 * guest calls and have no writes aliasing their inputs, so metadata and depth
 * can stay in host locals until the join. This assumes no concurrent guest
 * writer, as does the lifted renderer.
 * Return 0 without writes on rejection, 1 when handled without positions,
 * or 3 when handled with format 5 (bit 1 tells the patch to restore XMM1).
 *
 * Finite arithmetic follows the recomp_f32 convention, with one subtraction
 * per quad. NaN results use the native scalar-SSE operand priority below;
 * guest MXCSR exception flags and nondefault modes remain unmodeled.
 * Formats 6/7 are raw copies, including NaN payloads. */
static inline uint32_t isaac_fast_pack_r32(uint32_t va) {
    uint32_t bits;
    memcpy(&bits, isaac_g(va), 4u);
    return bits;
}

/* Native ADDSS/SUBSS with a register destination and m32 source, MXCSR=0x1f80,
 * chooses the destination NaN first (even SNaN versus QNaN), then the source
 * NaN, and quiets the chosen payload without changing its sign. Invalid
 * infinity arithmetic returns the negative indefinite. The hardware witness
 * distinguishes this from Unicorn's larger-payload propagation. C/Wasm may
 * commute NaN operands, so consult the original bits only for a NaN result. */
static inline uint32_t isaac_fast_pack_nan32(uint32_t destination, uint32_t source) {
    if ((destination & 0x7fffffffu) > 0x7f800000u) return destination | 0x00400000u;
    if ((source & 0x7fffffffu) > 0x7f800000u) return source | 0x00400000u;
    return 0xffc00000u;
}

static inline uint32_t isaac_fast_pack_add32(uint32_t left, uint32_t right) {
    float a, b, result;
    uint32_t bits;
    memcpy(&a, &left, 4u);
    memcpy(&b, &right, 4u);
    result = a + b;
    memcpy(&bits, &result, 4u);
    if ((bits & 0x7fffffffu) > 0x7f800000u) return isaac_fast_pack_nan32(left, right);
    return bits;
}

static inline uint32_t isaac_fast_pack_sub32(uint32_t left, uint32_t right) {
    float a, b, result;
    uint32_t bits;
    memcpy(&a, &left, 4u);
    memcpy(&b, &right, 4u);
    result = a - b;
    memcpy(&bits, &result, 4u);
    if ((bits & 0x7fffffffu) > 0x7f800000u) return isaac_fast_pack_nan32(left, right);
    return bits;
}

/* Both nonempty intervals have already passed the nonwrapping range guard. */
static inline int isaac_fast_pack_overlap(uint32_t a, uint32_t an, uint32_t b, uint32_t bn) {
    return an && bn && a < b + bn && b < a + an;
}

static inline int isaac_fast_pack_input_alias(uint32_t va, uint32_t len,
                                            uint32_t frame_lo, uint32_t dst, uint32_t dst_len) {
    return isaac_fast_pack_overlap(va, len, frame_lo, 0x68u)
        || isaac_fast_pack_overlap(va, len, dst, dst_len)
        || isaac_fast_pack_overlap(va, len, 0x00c798fcu, 4u);
}

int isaac_fast_entity_quad_pack(uint32_t frame, uint32_t quad, uint32_t uv,
                                uint32_t dst, uint32_t stride, uint32_t ox_bits, uint32_t oy_bits) {
    static const uint8_t widths[8] = { 4u, 8u, 12u, 16u, 12u, 16u, 8u, 4u };
    static const uint32_t targets[8] = {
        0x00a67a6cu, 0x00a67a73u, 0x00a67a7au, 0x00a67a81u,
        0x00a67a7au, 0x00a67a81u, 0x00a67a73u, 0x00a67a6cu
    };
    if (frame <= 0x50u || !isaac_fast_guest_range(frame - 0x50u, 0x68u)) return 0;
    uint32_t frame_lo = frame - 0x50u;
    uint32_t count = isaac_fast_pack_r32(frame - 0x2cu);
    if (!count) return 0;
    uint64_t quad_bytes = (uint64_t)count * 112u, uv_bytes = (uint64_t)count * 36u;
    if (quad_bytes > UINT32_MAX || uv_bytes > UINT32_MAX || !quad || !uv
        || !isaac_fast_guest_range(quad, (uint32_t)quad_bytes)
        || !isaac_fast_guest_range(uv, (uint32_t)uv_bytes)) return 0;
    /* The count bound above also makes this product fit uint64_t. */
    uint64_t dst_bytes = (uint64_t)stride * 4u * count;
    if (dst_bytes > UINT32_MAX || (dst_bytes && !dst)
        || !isaac_fast_guest_range(dst, (uint32_t)dst_bytes)) return 0;
    uint32_t dst_len = (uint32_t)dst_bytes;
    if (isaac_fast_pack_r32(frame - 0x14u) != quad
        || isaac_fast_pack_r32(frame - 0x30u) != quad
        || isaac_fast_pack_r32(frame - 0x34u) != uv
        || isaac_fast_pack_r32(frame - 0x3cu) != dst
        || isaac_fast_pack_r32(frame - 0x48u) != dst
        || isaac_fast_pack_r32(frame - 0x28u) != stride
        || isaac_fast_pack_r32(frame - 0x38u) != (uint64_t)stride * 3u
        || isaac_fast_pack_r32(frame - 0x40u) != ox_bits
        || isaac_fast_pack_r32(frame - 0x44u) != oy_bits) return 0;
    uint32_t self = isaac_fast_pack_r32(frame - 0x1cu);
    if (!self || !isaac_fast_guest_range(self, 0x28u)) return 0;
    uint32_t descriptor = isaac_fast_pack_r32(self + 0x24u);
    if (!descriptor || !isaac_fast_guest_range(descriptor, 0x14u)) return 0;
    uint32_t attrs = isaac_fast_pack_r32(descriptor + 0x0cu);
    uint32_t attr_count = isaac_fast_pack_r32(descriptor + 0x10u);
    uint64_t attr_bytes = (uint64_t)attr_count * 8u;
    if (attr_bytes > UINT32_MAX || (attr_count && (!attrs
        || !isaac_fast_guest_range(attrs, (uint32_t)attr_bytes)))) return 0;

    /* Protect cleanup metadata as well as the loop's controls and scratch.
     * Using the whole frame and source records is deliberately conservative. */
    if (isaac_fast_pack_overlap(dst, dst_len, frame_lo, 0x68u)
        || isaac_fast_pack_overlap(dst, dst_len, 0x00c798fcu, 4u)
        || isaac_fast_pack_overlap(frame_lo, 0x68u, 0x00c798fcu, 4u)
        || isaac_fast_pack_input_alias(quad, (uint32_t)quad_bytes, frame_lo, dst, dst_len)
        || isaac_fast_pack_input_alias(uv, (uint32_t)uv_bytes, frame_lo, dst, dst_len)
        || isaac_fast_pack_input_alias(self + 0x24u, 4u, frame_lo, dst, dst_len)
        || isaac_fast_pack_input_alias(descriptor + 0x0cu, 8u, frame_lo, dst, dst_len)
        || isaac_fast_pack_input_alias(attrs, (uint32_t)attr_bytes, frame_lo, dst, dst_len)
        || isaac_fast_pack_input_alias(0x00baa06cu, 4u, frame_lo, dst, dst_len)
        || isaac_fast_pack_input_alias(0x00a67bb0u, 32u, frame_lo, dst, dst_len)) return 0;
    for (uint32_t i = 0; i < 8u; ++i)
        if (isaac_fast_pack_r32(0x00a67bb0u + i * 4u) != targets[i]) return 0;
    uint64_t width_sum = 0u;
    int has_position = 0;
    for (uint32_t i = 0; i < attr_count; ++i) {
        uint32_t format = isaac_fast_pack_r32(attrs + i * 8u + 4u);
        if (format < 1u || format > 8u) return 0;
        width_sum += widths[format - 1u];
        if (width_sum > stride) return 0;
        has_position |= format == 5u;
    }
    if (width_sum != stride) return 0;

    uint32_t depth = isaac_fast_pack_r32(0x00c798fcu);
    uint32_t decrement = isaac_fast_pack_r32(0x00baa06cu);
    uint32_t last_x = 0u, last_y = 0u;
    uint32_t quad_stride = stride * 4u;
    for (uint32_t remaining = count; remaining; --remaining) {
        const uint8_t *q = (const uint8_t *)isaac_g(quad);
        const uint8_t *u = (const uint8_t *)isaac_g(uv);
        uint8_t *attribute = (uint8_t *)isaac_g(dst);
        for (uint32_t i = 0; i < attr_count; ++i) {
            uint32_t format = isaac_fast_pack_r32(attrs + i * 8u + 4u);
            switch (format) {
            case 5u:
                for (uint32_t corner = 0; corner < 4u; ++corner) {
                    uint32_t x, y;
                    uint8_t *vertex = attribute + corner * stride;
                    memcpy(&y, q + corner * 8u + 4u, 4u);
                    memcpy(&x, q + corner * 8u, 4u);
                    y = isaac_fast_pack_add32(oy_bits, y);
                    x = isaac_fast_pack_add32(ox_bits, x);
                    memcpy(vertex, &x, 4u);
                    memcpy(vertex + 4u, &y, 4u);
                    memcpy(vertex + 8u, &depth, 4u);
                    last_x = x;
                    last_y = y;
                }
                break;
            case 6u:
                for (uint32_t corner = 0; corner < 4u; ++corner)
                    memcpy(attribute + corner * stride, q + 0x20u + corner * 0x14u, 16u);
                break;
            case 7u:
                for (uint32_t corner = 0; corner < 4u; ++corner)
                    memcpy(attribute + corner * stride, u + corner * 8u, 8u);
                break;
            default:
                break;  /* Formats 1/2/3/4/8 reserve bytes without writing them. */
            }
            attribute += widths[format - 1u];
        }
        quad += 112u;
        uv += 36u;
        dst += quad_stride;
        depth = isaac_fast_pack_sub32(depth, decrement);
    }
    uint32_t zero = 0u;
    memcpy(isaac_g(frame - 0x14u), &quad, 4u);
    memcpy(isaac_g(frame - 0x18u), &attr_count, 4u);
    memcpy(isaac_g(frame - 0x2cu), &zero, 4u);
    memcpy(isaac_g(frame - 0x3cu), &dst, 4u);
    if (has_position) {
        memcpy(isaac_g(frame - 0x50u), &last_x, 4u);
        memcpy(isaac_g(frame - 0x4cu), &last_y, 4u);
    }
    memcpy(isaac_g(0x00c798fcu), &depth, 4u);
    return 1 | (has_position << 1);
}

/* 0x00aa2580's non-sequential pair loop, 0x00aa27b0..0x00aa27f6.
 * The bit reader, codebook lookup, scalar head/tail, and packet/error paths
 * remain lifted. At entry EBX is the next odd/even bound index, ECX the right
 * output, EDX the byte offset in [book+0x1c], and XMM1.low32 is positive zero.
 * Return the number of pairs, with the last right result for XMM0, or zero
 * without writes. The patch advances the six loop registers and restores
 * the final CMP flags before the original join. No guest calls or ret occur.
 *
 * Preflight excludes wrap and output aliases that could change a later load
 * or loop bound. It is independent of the samples: the packer's existing
 * ADDSS helper preserves both roundings, signed zero and native SSE NaN
 * priority without a second sample scan. As in the lifted SSE runtime, the
 * arithmetic contract is round-nearest-even with FTZ/DAZ disabled. */
uint32_t isaac_fast_aa2580_pairs(uint32_t frame, uint32_t right, uint32_t source_offset,
                                uint32_t index, uint32_t zero_bits, uint32_t *last_bits) {
    if (zero_bits != 0u || frame <= 0x20u
        || !isaac_fast_guest_range(frame - 0x20u, 0x3cu)) return 0u;
    uint32_t limit = isaac_fast_pack_r32(frame - 8u);
    if (index > INT32_MAX || limit > INT32_MAX || index >= limit) return 0u;
    uint32_t pairs = (limit - index + 1u) / 2u;
    if (index + pairs * 2u > INT32_MAX || pairs > UINT32_MAX / 8u) return 0u;
    uint32_t book = isaac_fast_pack_r32(frame - 4u);
    if (!book || !isaac_fast_guest_range(book, 0x20u)) return 0u;
    uint32_t table = isaac_fast_pack_r32(book + 0x1cu);
    if (!table || source_offset > UINT32_MAX - table) return 0u;
    uint32_t source = table + source_offset;
    uint32_t left = right + isaac_fast_pack_r32(frame - 0x14u);
    uint32_t source_bytes = pairs * 8u, output_bytes = pairs * 4u;
    if (!left || !right
        || !isaac_fast_guest_range(source, source_bytes)
        || !isaac_fast_guest_range(left, output_bytes)
        || !isaac_fast_guest_range(right, output_bytes)) return 0u;
    if (isaac_fast_pack_overlap(left, output_bytes, right, output_bytes)
        || isaac_fast_pack_overlap(left, output_bytes, source, source_bytes)
        || isaac_fast_pack_overlap(right, output_bytes, source, source_bytes)
        || isaac_fast_pack_overlap(left, output_bytes, frame - 0x20u, 0x3cu)
        || isaac_fast_pack_overlap(right, output_bytes, frame - 0x20u, 0x3cu)
        || isaac_fast_pack_overlap(left, output_bytes, book, 0x20u)
        || isaac_fast_pack_overlap(right, output_bytes, book, 0x20u)) return 0u;
    uint32_t last = 0u;
    for (uint32_t i = 0u; i < pairs; ++i) {
        uint32_t value = isaac_fast_pack_add32(isaac_fast_pack_r32(source), 0u);
        value = isaac_fast_pack_add32(value, isaac_fast_pack_r32(left));
        memcpy(isaac_g(left), &value, 4u);
        value = isaac_fast_pack_add32(isaac_fast_pack_r32(source + 4u), 0u);
        last = isaac_fast_pack_add32(value, isaac_fast_pack_r32(right));
        memcpy(isaac_g(right), &last, 4u);
        source += 8u;
        left += 4u;
        right += 4u;
    }
    *last_bits = last;
    return pairs;
}

/* R45 leaves. In verification the CPU is private and expected[] receives
 * the live writes instead of applying them. The lift then runs exactly once
 * on the original inputs. Reject aliases of the skipped saves and locals. */
static inline void leaf_flags(CpuState *s, uint32_t value) {
    s->ZF = value == 0u;
    s->SF = value >> 31;
    s->PF = !__builtin_parity(value & 0xffu);
    s->CF = s->OF = s->AF = 0;
}

static inline float leaf_float(uint32_t va) {
    float f;
    memcpy(&f, isaac_g(va), 4);
    return f;
}

static inline void leaf_movss(uint8_t *reg, float f) {
    memcpy(reg, &f, 4);
    memset(reg + 4, 0, 12);
}

static inline void leaf_return(CpuState *s, uint32_t bytes) {
    s->EIP = uniform_r32(s->ESP);
    s->ESP += bytes;
}

/* 0x00943190: two linear weight ramps over a ring. In the nonnegative
 * nonwrapping range, IDIV's signed remainder is a cursor with one wrap.
 * Keep DIVSS per sample and the rounded reciprocal before the final MULSS.
 * [esp+4] is reused for the running weight and is live after ret 8. */
int isaac_fast_943190(CpuState *s, uint32_t *expected) {
#pragma clang fp contract(off)
    uint32_t sp = s->ESP;
    if (sp < 28u || !fast_guest_ok(sp - 28u, 40u)) return 0;
    uint32_t out = uniform_r32(sp + 4u), ring = uniform_r32(sp + 8u);
    if (!fast_guest_ok(out, 8u) || !fast_guest_ok(ring, 16u)
        || isaac_fast_pack_overlap(out, 8u, sp - 28u, 40u)
        || isaac_fast_pack_overlap(ring, 16u, sp - 28u, 40u)
        || isaac_fast_pack_overlap(out, 8u, ring, 16u)
        || isaac_fast_pack_overlap(out, 8u, 0x00c7b640u, 8u)
        || isaac_fast_pack_overlap(out, 8u, 0x00baa454u, 0x900u)
        || isaac_fast_pack_overlap(sp - 28u, 40u, 0x00c7b640u, 8u)
        || isaac_fast_pack_overlap(sp - 28u, 40u, 0x00baa454u, 0x900u)) return 0;
    int32_t count = (int32_t)uniform_r32(ring + 8u);
    float x = leaf_float(0x00c7b640u), y = leaf_float(0x00c7b644u);
    float one = leaf_float(0x00baa454u), sum = 0.0f;
    if (one != 1.0f) return 0;
    if (count > 0) {
        uint32_t base = uniform_r32(ring), cap = uniform_r32(ring + 4u);
        uint32_t cursor = uniform_r32(ring + 12u);
        if (cap > UINT32_MAX / 8u || cursor >= cap || (uint32_t)count > cap
            || !fast_guest_ok(base, cap * 8u)
            || isaac_fast_pack_overlap(base, cap * 8u, out, 8u)
            || isaac_fast_pack_overlap(base, cap * 8u, sp - 28u, 40u)) return 0;
        float scale;
        memcpy(&scale, s->ZMM3, 4);
        float scaled = (float)count * scale;
        int32_t pivot = scaled >= -0x1p31f && scaled < 0x1p31f ? (int32_t)scaled : INT32_MIN;
        float left = leaf_float(0x00baad50u), right = (float)count + one;
        if (left != -1.0f || (pivot < count - 1 && (float)pivot == right)) return 0;
        float weight = 0.0f;
        for (int32_t i = 0; i < count; ++i) {
            float edge = i <= pivot ? left : right;
            weight = ((float)i - edge) / ((float)pivot - edge);
            uint32_t sample = base + cursor * 8u;
            sum += weight;
            x = leaf_float(sample) * weight + x;
            y = leaf_float(sample + 4u) * weight + y;
            if (++cursor == cap) cursor = 0u;
        }
        /* Avoid relying on Wasm's choice between two NaN payloads. */
        if (isnan(x) || isnan(y)) return 0;
        s->EDX = cursor ? cursor - 1u : cap - 1u;
        leaf_movss(s->ZMM1, weight);
    }
    float inv = one / sum, result[2] = { inv * x, inv * y };
    if (isnan(result[0]) || isnan(result[1])) {
        for (unsigned i = 0; i < 2; ++i) {
            if (!isnan(result[i])) continue;
            uint32_t bits;
            memcpy(&bits, i ? &y : &x, 4);
            bits = isaac_fast_pack_nan32(0u, bits);
            memcpy(&result[i], &bits, 4);
        }
    }
    leaf_movss(s->ZMM0, result[0]);
    leaf_movss(s->ZMM2, x);
    leaf_movss(s->ZMM3, result[1]);
#ifdef ISAAC_HAVE_LIFTER_STATE
    leaf_movss(s->ZMM4, y);
    leaf_movss(s->ZMM5, sum);
#endif
    leaf_flags(s, count > 0 ? 0u : (uint32_t)count);
    s->EAX = out; s->ECX = ring;
    if (expected) {
        expected[0] = out;
        memcpy(expected + 1, result, 8);
        memcpy(expected + 3, &sum, 4);
    } else {
        memcpy(isaac_g(out), result, 8);
        memcpy(isaac_g(sp + 4u), &sum, 4);
    }
    leaf_return(s, 12u);
    return 1;
}

/* 0x00a648b0. Keep the allocator's KAGE tags, lazy sound charges, tcache
 * and invalid-free checks in host_shims_heap.c. A replay is consumed at one
 * specific import on one CPU. Even on OOM the broadcast runs with the
 * original frame, without asking the heap for the same allocation twice. */
static struct {
    const CpuState *cpu;
    uint32_t op, arg, result;
} kage_replay;

int isaac_fast_kage_replay(const CpuState *s, uint32_t op, uint32_t arg, uint32_t *eax) {
    if (s != kage_replay.cpu) return 0;
    kage_replay.cpu = NULL;
    if (op != kage_replay.op || arg != kage_replay.arg)
        isaac_fastpath_mismatch("a648b0 import", arg, kage_replay.arg);
    *eax = kage_replay.result;
    return 1;
}

/* A declined mode-1 allocation either failed the shim's argument guards
 * or already tried malloc. Replay NULL only in the latter case, so the
 * original broadcast runs once and doesn't charge a second failed malloc. */
void isaac_fast_kage_alloc_failed(const CpuState *s) {
    uint32_t owner = isaac_r32(0x00c7de78u);
    uint32_t ctr = owner ? owner + 0x30u : 0x00c7f618u;
    if (ctr < owner || !isaac_is_guest_range(ctr, 8u)
        || !isaac_is_guest_range(s->ESP, 12u) || uniform_r32(s->ESP + 8u)
        || uniform_r32(s->ESP + 4u) > UINT32_MAX - 4u) return;
    kage_replay.cpu = s;
    kage_replay.op = 0u;
    kage_replay.arg = uniform_r32(s->ESP + 4u) + 4u;
    kage_replay.result = 0u;
}

static inline int kage_apply(CpuState *s, uint32_t op, uint32_t ctr) {
    if (op == 0u || (op == 1u && s->EDX)) {
        if (!isaac_fast_kage_alloc(s)) {
            if (op == 0u) isaac_fast_kage_alloc_failed(s);
            return 0;
        }
        if (op == 0u) {
            /* ADD EAX,4 after the high-word ADC. */
            uint32_t raw = s->EAX - 4u;
            leaf_flags(s, s->EAX);
            s->CF = s->EAX < raw;
            s->OF = (~(raw ^ 4u) & (raw ^ s->EAX)) >> 31;
            s->AF = ((raw ^ s->EAX) >> 4) & 1u;
            return 1;
        }
        s->ECX = s->EDX - 4u;
    } else {
        if (op == 2u) {
            uint64_t total, pending;
            memcpy(&total, isaac_g(ctr), 8);
            memcpy(&pending, isaac_g(0x00c7f618u), 8);
            total += pending;  /* The PE leaves the pending pair intact. */
            memcpy(isaac_g(ctr), &total, 8);
        }
        s->EAX = 0;
        leaf_return(s, 4u);
    }
    leaf_flags(s, 0u);  /* XOR EAX,EAX */
    return 1;
}

/* Allocate once, then let the lift charge that same pointer. On free,
 * run the lift first while the prefix is still live, delaying the actual
 * release until the host path. No allocator internals are snapshotted. */
static int kage_verify(CpuState *s, uint32_t op, uint32_t ctr, void (*lifted)(CpuState *)) {
    CpuState ref = *s;
    uint64_t before, host, guest;
    memcpy(&before, isaac_g(ctr), 8);
    int equal = 1;
    if (!op) {
        uint32_t charge = uniform_r32(s->ESP + 4u) + 4u;
        if (!kage_apply(s, op, ctr)) return 0;
        uint32_t raw = s->EAX - 4u, prefix = uniform_r32(raw);
        memcpy(&host, isaac_g(ctr), 8);
        memcpy(isaac_g(ctr), &before, 8);
        isaac_w32(raw, ~prefix);
        kage_replay.cpu = &ref;
        kage_replay.op = 0u;
        kage_replay.arg = charge;
        kage_replay.result = raw;
        lifted(&ref);
        memcpy(&guest, isaac_g(ctr), 8);
        equal = uniform_r32(raw) == prefix;
    } else {
        if (op == 1u && s->EDX) {
            kage_replay.cpu = &ref;
            kage_replay.op = 1u;
            kage_replay.arg = s->EDX - 4u;
            kage_replay.result = 0u;
        }
        lifted(&ref);
        memcpy(&guest, isaac_g(ctr), 8);
        memcpy(isaac_g(ctr), &before, 8);
        if (!kage_apply(s, op, ctr)) return 0;
        memcpy(&host, isaac_g(ctr), 8);
    }
    if (!equal || kage_replay.cpu || host != guest || memcmp(&ref, s, sizeof ref))
        isaac_fastpath_mismatch("a648b0", op, s->EAX);
    kage_replay.cpu = NULL;
    isaac_fastpath_count(0x00a648b0u, 2);
    return 1;
}

int isaac_fast_a648b0(CpuState *s, int mode, void (*lifted)(CpuState *)) {
    uint32_t op = s->ECX & 0xffu, owner = isaac_r32(0x00c7de78u);
    uint32_t ctr = owner ? owner + 0x30u : 0x00c7f618u;
    uint32_t sp = s->ESP, frame = op ? 24u : 32u;
    if (sp < 20u || !fast_guest_ok(sp - 20u, frame) || ctr < owner || !fast_guest_ok(ctr, 8u)
        || isaac_fast_pack_overlap(ctr, 8u, sp - 20u, frame)) return 0;
    /* High-word normalization, wrapped sizes and null-owner transfer have
     * distinct guest stores. Retain their full original paths. */
    if ((!op && (uniform_r32(sp + 8u) || uniform_r32(sp + 4u) > UINT32_MAX - 4u))
        || (op == 2u && (!owner || isaac_fast_pack_overlap(ctr, 8u, 0x00c7f618u, 8u))))
        return 0;
    if (mode == 2) {
        if (op == 1u && s->EDX && (!fast_guest_ok(s->EDX - 4u, 4u)
            || isaac_fast_pack_overlap(s->EDX - 4u, 4u, sp - 20u, frame))) return 0;
        return kage_verify(s, op, ctr, lifted);
    }
    return kage_apply(s, op, ctr);
}

/* ---- std::map<uint32_t, ...>::find (0x00a12280) --------------------------
 * 27-instruction MSVC red-black tree lower_bound + key check.
 * Calling convention: ECX = map* (holds sentinel* at [ecx]), [esp+4] = out_ptr,
 * [esp+8] = key_ptr, ret 8. Node layout: +0x00 left, +0x04 parent (root on
 * sentinel), +0x08 right, +0x0d isnil byte, +0x10 uint32_t key (unsigned).
 * Returns the matched node VA (or sentinel VA if absent), or 0 on bad/cyclic
 * input so the lifted body handles any fault. */
uint32_t isaac_fast_rbtree_find_u32(uint32_t self_va, uint32_t key_ptr_va) {
    if (!fast_guest_ok(self_va, 4u) || !fast_guest_ok(key_ptr_va, 4u))
        return 0u;
    const uint32_t sentinel = isaac_r32(self_va);
    if (!fast_guest_ok(sentinel, 0x10u)) return 0u;
    uint32_t cand = sentinel;
    uint32_t cur = isaac_r32(sentinel + 4u);
    if (cur == sentinel) return sentinel;
    if (!fast_guest_ok(cur, 0x14u)) return 0u;
    const uint32_t key = isaac_r32(key_ptr_va);
    if (*(const uint8_t *)isaac_g(cur + 0xdu) == 0u) {
        for (unsigned step = 0u; step < 256u; ++step) {
            if (isaac_r32(cur + 0x10u) < key) {
                cur = isaac_r32(cur + 8u);
            } else {
                cand = cur;
                cur = isaac_r32(cur);
            }
            if (cur == sentinel) break;
            if (!fast_guest_ok(cur, 0x14u)) return 0u;
            if (*(const uint8_t *)isaac_g(cur + 0xdu) != 0u) break;
            if (step == 255u) return 0u;
        }
    }
    if (cand != sentinel && *(const uint8_t *)isaac_g(cand + 0xdu) == 0u &&
        key >= isaac_r32(cand + 0x10u)) {
        return cand;
    }
    return sentinel;
}

/* ---- stb_vorbis codebook_decode_deinterleave_repeat (0x00aa2580, ch=2) ---
 * Fast-Huffman + bit-reader decode loop for both in-memory (f->stream != 0)
 * and file-backed ArchivedFile (f->stream == 0, vtable[+0x14] == 0x00a69510)
 * streams. Handles both sequence_p==0 and sequence_p!=0 with exact x86 SSE
 * ADDSS semantics. Stops cleanly before any slow Huffman code (>10 bits),
 * segment or ArchivedFile window refill boundary (< 4 bytes left), or
 * end-of-buffer clamp so the lifted body finishes the boundary codeword.
 * Returns 1 when all *total_decode_io values are decoded, 0 otherwise (with
 * partial progress committed to f/ArchivedFile, *c_inter_p, *p_inter_p,
 * *total_decode_io). */
int isaac_fast_aa2580_decode(uint32_t f_va, uint32_t c_va, uint32_t outputs_va,
                             uint32_t c_inter_p, uint32_t p_inter_p,
                             int32_t len, int32_t *total_decode_io) {
    int32_t total_decode = *total_decode_io;
    if (!f_va || !c_va || !outputs_va || !c_inter_p || !p_inter_p || len <= 0)
        return 0;
    if (!isaac_fast_guest_range(f_va, 0x58cu)
        || !isaac_fast_guest_range(c_va, 0x824u)
        || !isaac_fast_guest_range(outputs_va, 8u)
        || !isaac_fast_guest_range(c_inter_p, 4u)
        || !isaac_fast_guest_range(p_inter_p, 4u))
        return 0;
    if (*(const uint8_t *)isaac_g(c_va + 0x15u) == 0u) return 0; /* lookup_type == 0 -> error path */
    if (total_decode <= 0) return 1;
    const int32_t dims = (int32_t)isaac_fast_pack_r32(c_va);
    const uint32_t entries = isaac_fast_pack_r32(c_va + 4u);
    const uint32_t cwlen_va = isaac_fast_pack_r32(c_va + 8u);
    const uint8_t seq_p = *(const uint8_t *)isaac_g(c_va + 0x16u);
    const uint32_t mult_va = isaac_fast_pack_r32(c_va + 0x1cu);
    const uint32_t out0_va = isaac_fast_pack_r32(outputs_va);
    const uint32_t out1_va = isaac_fast_pack_r32(outputs_va + 4u);
    int32_t c_inter = (int32_t)isaac_fast_pack_r32(c_inter_p);
    int32_t p_inter = (int32_t)isaac_fast_pack_r32(p_inter_p);
    const uint32_t stream = isaac_fast_pack_r32(f_va + 0x20u);
    int32_t valid_bits = (int32_t)isaac_fast_pack_r32(f_va + 0x584u);
    if (dims <= 0 || dims > 1024 || entries == 0u || entries > 65536u
        || !cwlen_va || !mult_va || !out0_va || !out1_va
        || (c_inter != 0 && c_inter != 1) || p_inter < 0 || p_inter > len
        || valid_bits < 0 || valid_bits > 32)
        return 0;
    const uint64_t mult_bytes64 = (uint64_t)entries * (uint64_t)dims * 4ull;
    const uint64_t out_bytes64 = (uint64_t)(uint32_t)len * 4ull;
    if (mult_bytes64 > 0x10000000ull || out_bytes64 > 0x10000000ull) return 0;
    const uint32_t mult_bytes = (uint32_t)mult_bytes64;
    const uint32_t out_bytes = (uint32_t)out_bytes64;
    if (!isaac_fast_guest_range(cwlen_va, entries)
        || !isaac_fast_guest_range(mult_va, mult_bytes)
        || !isaac_fast_guest_range(out0_va, out_bytes)
        || !isaac_fast_guest_range(out1_va, out_bytes))
        return 0;

    const uint8_t *sp = NULL;
    uint32_t stream_rem = 0u, stream_avail0 = 0u;
    uint32_t file_va = 0u, file_pos = 0u;
    if (stream != 0u) {
        const uint32_t stream_end = isaac_fast_pack_r32(f_va + 0x28u);
        if (stream > stream_end || !isaac_fast_guest_range(stream, stream_end - stream))
            return 0;
        sp = (const uint8_t *)isaac_g(stream);
        stream_rem = stream_avail0 = stream_end - stream;
    } else {
        file_va = isaac_fast_pack_r32(f_va + 0x14u);
        if (!file_va || !isaac_fast_guest_range(file_va, 0xc29u)) return 0;
        const uint32_t vt = isaac_fast_pack_r32(file_va);
        if (!vt || !isaac_fast_guest_range(vt, 0x18u)
            || isaac_fast_pack_r32(vt + 0x14u) != 0x00a69510u)
            return 0;
        file_pos = isaac_fast_pack_r32(file_va + 0xc1cu);
        const uint32_t file_fill = isaac_fast_pack_r32(file_va + 0xc20u);
        if (file_fill > 0x400u || file_pos > file_fill) return 0;
        if (isaac_fast_pack_overlap(out0_va, out_bytes, file_va, 0xc29u)
            || isaac_fast_pack_overlap(out1_va, out_bytes, file_va, 0xc29u))
            return 0;
        sp = (const uint8_t *)isaac_g(file_va + 0x81cu + file_pos);
        stream_rem = stream_avail0 = file_fill - file_pos;
    }

    if (isaac_fast_pack_overlap(out0_va, out_bytes, out1_va, out_bytes)
        || isaac_fast_pack_overlap(out0_va, out_bytes, f_va, 0x58cu)
        || isaac_fast_pack_overlap(out1_va, out_bytes, f_va, 0x58cu)
        || isaac_fast_pack_overlap(out0_va, out_bytes, c_va, 0x824u)
        || isaac_fast_pack_overlap(out1_va, out_bytes, c_va, 0x824u)
        || isaac_fast_pack_overlap(out0_va, out_bytes, cwlen_va, entries)
        || isaac_fast_pack_overlap(out1_va, out_bytes, cwlen_va, entries)
        || isaac_fast_pack_overlap(out0_va, out_bytes, mult_va, mult_bytes)
        || isaac_fast_pack_overlap(out1_va, out_bytes, mult_va, mult_bytes)
        || isaac_fast_pack_overlap(out0_va, out_bytes, c_inter_p, 4u)
        || isaac_fast_pack_overlap(out1_va, out_bytes, c_inter_p, 4u)
        || isaac_fast_pack_overlap(out0_va, out_bytes, p_inter_p, 4u)
        || isaac_fast_pack_overlap(out1_va, out_bytes, p_inter_p, 4u))
        return 0;

    uint8_t bytes_in_seg = *(const uint8_t *)isaac_g(f_va + 0x570u);
    uint32_t acc = isaac_fast_pack_r32(f_va + 0x580u);
    uint32_t total_bytes = isaac_fast_pack_r32(f_va + 0x588u);
    const int16_t *fast_huff = (const int16_t *)isaac_g(c_va + 0x24u);
    const uint8_t *cwlen = (const uint8_t *)isaac_g(cwlen_va);
    const uint32_t *mult = (const uint32_t *)isaac_g(mult_va);
    uint32_t *out0 = (uint32_t *)isaac_g(out0_va);
    uint32_t *out1 = (uint32_t *)isaac_g(out1_va);

    while (total_decode > 0) {
        if (p_inter * 2 + c_inter + dims > len * 2) break;
        if (valid_bits < 10) {
            /* Max 4 bytes needed to bring valid_bits from 0..9 to > 24. */
            if (bytes_in_seg < 4u || stream_rem < 4u) break;
            if (valid_bits == 0) {
                uint32_t w;
                memcpy(&w, sp, 4u);
                acc = w;
                sp += 4;
                stream_rem -= 4u;
                bytes_in_seg -= 4u;
                total_bytes += 4u;
                valid_bits = 32;
            } else if (valid_bits <= 8) {
                uint32_t b3 = (uint32_t)sp[0] | ((uint32_t)sp[1] << 8) | ((uint32_t)sp[2] << 16);
                acc += b3 << (unsigned)valid_bits;
                sp += 3;
                stream_rem -= 3u;
                bytes_in_seg -= 3u;
                total_bytes += 3u;
                valid_bits += 24;
            } else {
                uint32_t b2 = (uint32_t)sp[0] | ((uint32_t)sp[1] << 8);
                acc += b2 << 9u;
                sp += 2;
                stream_rem -= 2u;
                bytes_in_seg -= 2u;
                total_bytes += 2u;
                valid_bits = 25;
            }
        }
        const int16_t z = fast_huff[acc & 0x3ffu];
        if (z < 0 || (uint32_t)z >= entries) break;
        const uint32_t clen = cwlen[z];
        if (clen == 0u || clen > 10u || valid_bits < (int32_t)clen) break;
        acc >>= clen;
        valid_bits -= (int32_t)clen;

        const uint32_t *v = mult + (uint32_t)z * (uint32_t)dims;
        if (seq_p) {
            uint32_t last = 0u;
            for (int32_t i = 0; i < dims; ++i) {
                last = isaac_fast_pack_add32(last, v[i]);
                uint32_t *dst = (c_inter == 0 ? out0 : out1) + p_inter;
                *dst = isaac_fast_pack_add32(last, *dst);
                if (c_inter == 1) { c_inter = 0; ++p_inter; }
                else { c_inter = 1; }
            }
        } else {
            int32_t i = 0;
#define FAST_ADD_Z(dst_ref, v_bits) do { \
                uint32_t _vb = (v_bits), _ob = (dst_ref); \
                if (__builtin_expect(((_vb & 0x7f800000u) != 0x7f800000u) & ((_ob & 0x7f800000u) != 0x7f800000u), 1)) { \
                    uint32_t _vn = (_vb == 0x80000000u) ? 0u : _vb, _rb; \
                    float _fa, _fb, _fr; \
                    memcpy(&_fa, &_vn, 4); memcpy(&_fb, &_ob, 4); \
                    _fr = _fa + _fb; \
                    memcpy(&_rb, &_fr, 4); \
                    (dst_ref) = _rb; \
                } else { \
                    (dst_ref) = isaac_fast_pack_add32(isaac_fast_pack_add32(_vb, 0u), _ob); \
                } \
            } while (0)
            if (c_inter == 1) {
                FAST_ADD_Z(out1[p_inter], v[0]);
                c_inter = 0;
                ++p_inter;
                i = 1;
            }
            for (; i + 1 < dims; i += 2) {
                FAST_ADD_Z(out0[p_inter], v[i]);
                FAST_ADD_Z(out1[p_inter], v[i + 1]);
                ++p_inter;
            }
            if (i < dims) {
                uint32_t *dst = (c_inter == 0 ? out0 : out1) + p_inter;
                FAST_ADD_Z(*dst, v[i]);
                if (++c_inter == 2) { c_inter = 0; ++p_inter; }
            }
#undef FAST_ADD_Z
        }
        total_decode -= dims;
    }

    const uint32_t consumed = stream_avail0 - stream_rem;
    if (stream != 0u) {
        const uint32_t new_stream = stream + consumed;
        memcpy(isaac_g(f_va + 0x20u), &new_stream, 4u);
    } else if (consumed != 0u) {
        const uint32_t new_pos = file_pos + consumed;
        const uint32_t new_spos = isaac_fast_pack_r32(file_va + 0x18u) + consumed;
        memcpy(isaac_g(file_va + 0xc1cu), &new_pos, 4u);
        memcpy(isaac_g(file_va + 0x18u), &new_spos, 4u);
    }
    *(uint8_t *)isaac_g(f_va + 0x570u) = bytes_in_seg;
    memcpy(isaac_g(f_va + 0x580u), &acc, 4u);
    memcpy(isaac_g(f_va + 0x584u), &valid_bits, 4u);
    memcpy(isaac_g(f_va + 0x588u), &total_bytes, 4u);
    memcpy(isaac_g(c_inter_p), &c_inter, 4u);
    memcpy(isaac_g(p_inter_p), &p_inter, 4u);
    *total_decode_io = total_decode;
    return total_decode <= 0 ? 1 : 0;
}

typedef struct {
    uint32_t f_va, c_inter_p, p_inter_p, out0_va, out1_va;
    uint32_t stream, acc, valid_bits, total_bytes;
    uint32_t file_va, file_pos, file_spos;
    uint32_t c_inter, p_inter;
    uint32_t out_bytes;
    uint8_t  bytes_in_seg;
    uint8_t  out_copy[]; /* out0 + out1 bytes */
} aa2580_snap;

void *isaac_fast_aa2580_snap(uint32_t f_va, uint32_t outputs_va, uint32_t c_inter_p,
                             uint32_t p_inter_p, int32_t len) {
    if (!f_va || !outputs_va || !c_inter_p || !p_inter_p || len <= 0 || len > 16384)
        return NULL;
    if (!isaac_fast_guest_range(f_va, 0x58cu) || !isaac_fast_guest_range(outputs_va, 8u)
        || !isaac_fast_guest_range(c_inter_p, 4u) || !isaac_fast_guest_range(p_inter_p, 4u))
        return NULL;
    const uint32_t out0 = isaac_fast_pack_r32(outputs_va);
    const uint32_t out1 = isaac_fast_pack_r32(outputs_va + 4u);
    const uint32_t ob = (uint32_t)len * 4u;
    if (!out0 || !out1 || !isaac_fast_guest_range(out0, ob) || !isaac_fast_guest_range(out1, ob))
        return NULL;
    aa2580_snap *sn = (aa2580_snap *)malloc(sizeof *sn + (size_t)ob * 2u);
    if (!sn) return NULL;
    sn->f_va = f_va; sn->c_inter_p = c_inter_p; sn->p_inter_p = p_inter_p;
    sn->out0_va = out0; sn->out1_va = out1; sn->out_bytes = ob;
    sn->stream = isaac_fast_pack_r32(f_va + 0x20u);
    sn->file_va = 0u; sn->file_pos = 0u; sn->file_spos = 0u;
    if (sn->stream == 0u) {
        const uint32_t fv = isaac_fast_pack_r32(f_va + 0x14u);
        if (fv && isaac_fast_guest_range(fv, 0xc29u)) {
            const uint32_t vt = isaac_fast_pack_r32(fv);
            if (vt && isaac_fast_guest_range(vt, 0x18u)
                && isaac_fast_pack_r32(vt + 0x14u) == 0x00a69510u) {
                sn->file_va = fv;
                sn->file_pos = isaac_fast_pack_r32(fv + 0xc1cu);
                sn->file_spos = isaac_fast_pack_r32(fv + 0x18u);
            }
        }
    }
    sn->bytes_in_seg = *(const uint8_t *)isaac_g(f_va + 0x570u);
    sn->acc = isaac_fast_pack_r32(f_va + 0x580u);
    sn->valid_bits = isaac_fast_pack_r32(f_va + 0x584u);
    sn->total_bytes = isaac_fast_pack_r32(f_va + 0x588u);
    sn->c_inter = isaac_fast_pack_r32(c_inter_p);
    sn->p_inter = isaac_fast_pack_r32(p_inter_p);
    memcpy(sn->out_copy, isaac_g(out0), ob);
    memcpy(sn->out_copy + ob, isaac_g(out1), ob);
    return sn;
}

void isaac_fast_aa2580_restore(const void *vp) {
    const aa2580_snap *sn = (const aa2580_snap *)vp;
    if (!sn) return;
    memcpy(isaac_g(sn->f_va + 0x20u), &sn->stream, 4u);
    if (sn->file_va) {
        memcpy(isaac_g(sn->file_va + 0xc1cu), &sn->file_pos, 4u);
        memcpy(isaac_g(sn->file_va + 0x18u), &sn->file_spos, 4u);
    }
    *(uint8_t *)isaac_g(sn->f_va + 0x570u) = sn->bytes_in_seg;
    memcpy(isaac_g(sn->f_va + 0x580u), &sn->acc, 4u);
    memcpy(isaac_g(sn->f_va + 0x584u), &sn->valid_bits, 4u);
    memcpy(isaac_g(sn->f_va + 0x588u), &sn->total_bytes, 4u);
    memcpy(isaac_g(sn->c_inter_p), &sn->c_inter, 4u);
    memcpy(isaac_g(sn->p_inter_p), &sn->p_inter, 4u);
    memcpy(isaac_g(sn->out0_va), sn->out_copy, sn->out_bytes);
    memcpy(isaac_g(sn->out1_va), sn->out_copy + sn->out_bytes, sn->out_bytes);
}

int isaac_fast_aa2580_equal(const void *vp) {
    const aa2580_snap *sn = (const aa2580_snap *)vp;
    if (!sn) return 0;
    return isaac_fast_pack_r32(sn->f_va + 0x20u) == sn->stream
        && (!sn->file_va || (isaac_fast_pack_r32(sn->file_va + 0xc1cu) == sn->file_pos
                             && isaac_fast_pack_r32(sn->file_va + 0x18u) == sn->file_spos))
        && *(const uint8_t *)isaac_g(sn->f_va + 0x570u) == sn->bytes_in_seg
        && isaac_fast_pack_r32(sn->f_va + 0x580u) == sn->acc
        && isaac_fast_pack_r32(sn->f_va + 0x584u) == sn->valid_bits
        && isaac_fast_pack_r32(sn->f_va + 0x588u) == sn->total_bytes
        && isaac_fast_pack_r32(sn->c_inter_p) == sn->c_inter
        && isaac_fast_pack_r32(sn->p_inter_p) == sn->p_inter
        && memcmp(isaac_g(sn->out0_va), sn->out_copy, sn->out_bytes) == 0
        && memcmp(isaac_g(sn->out1_va), sn->out_copy + sn->out_bytes, sn->out_bytes) == 0;
}

/* ---- x87 ST0 -> int64, truncating (the fisttp in 0x00af0800) ------------
 *
 * Round 90e. 0x00af0800 is the CRT's float->int64 conversion (EDX:EAX from
 * ST0, ST0 popped). It takes an SSE fast path -- fisttp -- only when the
 * ISA-level cell 0xc7162c is >= 2, and in this build that cell reads 0 at
 * runtime (measured: frame 41 and 457). The fallback it takes instead does
 * `fstp tbyte` and tests the 80-bit EXPONENT WORD to decide the magnitude,
 * and the lifter models an x87 register as a double in bytes 0..7 with bytes
 * 8..9 zeroed (recomp_set80). So the exponent always reads 0, the "|x| < 1"
 * branch is always taken, and every conversion returns 0. Native x87 has a
 * real exponent there, so this is purely a port defect.
 *
 * Its visible cost: the Item Info panel (achievement 641's descriptions)
 * measures each layout's LAST line through this routine, gets width 0, and
 * derives the draw-pass wrap limit from those widths -- so the limit falls
 * to ~0 for the title and ~18 px for effect lines, and "The Sad Onion"
 * wraps one word per line.
 *
 * This is fisttp's result, built from the bit fields: wasm's own float->int
 * truncation TRAPS out of range, which the x87 does not.
 *   NaN, +-inf, |d| >= 2^63  -> 0x8000000000000000 (integer indefinite)
 *   otherwise                -> d truncated toward zero */
int64_t isaac_fast_x87_trunc_i64(double d) {
    uint64_t bits, m, mag;
    uint32_t exp;
    int32_t e;
    memcpy(&bits, &d, 8);
    exp = (uint32_t)(bits >> 52) & 0x7ffu;
    if (exp == 0x7ffu) return (int64_t)0x8000000000000000ull;
    if (exp < 0x3ffu) return 0;                          /* |d| < 1, zero, denormals */
    e = (int32_t)exp - 0x3ff;
    if (e >= 63) return (int64_t)0x8000000000000000ull;  /* out of range */
    m = (bits & 0x000fffffffffffffull) | 0x0010000000000000ull;
    mag = (e >= 52) ? (m << (e - 52)) : (m >> (52 - e));
    return (bits >> 63) ? -(int64_t)mag : (int64_t)mag;
}

/* ---- the CRT's x87 float->int32 (0x00af0780) ----------------------------
 *
 * Round 91. The 32-bit twin of 0x00af0800, and the only other `fstp xword`
 * in .text (index: 0x00af079c here, 0x00af0829 in the int64 twin). Same
 * defect: fisttp runs only when [0xc7162c] >= 2, and the fallback tests the
 * 80-bit exponent word. recomp_set80 stores a double in bytes 0..7 and
 * zeroes bytes 8..9; the floor/ceil import shims (ret_d) write those same
 * 8 bytes and leave the exponent word alone. It stays 0, the "|x| < 1"
 * branch runs, and the conversion returns 0.
 *
 * Reached only through the jmp thunk 0x00af0770, which the lifter parks as
 * recomp_jmp_target = 0xaf0780; every caller runs the pending trampoline,
 * so the wrap on this body is the one that runs. All ten sites convert a
 * floor (import thunk 0x00af0917, eight sites) or a ceil (0x00af0911, both
 * sites in ScoreSheet::Calculate, 0x009e5d90, exact ZHL). The double at
 * 0x00baa5a0 added before several of the floors is 0.5. One of those,
 * 0x00abac17 in 0x00abab70, is log(n)/log(2)+0.5, then floor, then this
 * conversion, and EAX is stored at [edx+4] -- the log2n round 90 named in
 * libvorbis mdct_init. Round 90 traced the log/floor shims and saw the
 * right doubles; this conversion sits after them.
 *   NaN, +-inf, trunc(d) outside int32 -> 0x80000000 (integer indefinite)
 *   otherwise                          -> d truncated toward zero */
int32_t isaac_fast_x87_trunc_i32(double d) {
    int64_t v = isaac_fast_x87_trunc_i64(d);
    if (v < (int64_t)INT32_MIN || v > (int64_t)INT32_MAX) return INT32_MIN;
    return (int32_t)v;
}

/* ========================================================================== *
 *  Wave 2 Fastpaths (Release 30): HasCollectible, KAGE_alloc, GetRenderZ,
 *  6a8120, SmartPointer Copy/Dtor, RoomDescriptor init loop.
 * ========================================================================== */

/* Entity_Player::HasCollectible(int id, bool ignoreModifiers) -- 0x007706e0.
 * Returns 0 or 1 on exact fast path, or -1 to fall back to the lifted body. */
int isaac_fast_has_collectible(uint32_t self, int32_t id, uint32_t ignore_mod) {
    if (id <= 0 || !fast_guest_ok(self, 0x2f00u)) return -1;
    const uint32_t mgr = isaac_r32(0x00c7169cu);
    if (!fast_guest_ok(mgr, 0x2a410u)) return -1;
    /* ItemConfig::GetCollectible(id) at mgr + 0x2a404 (id > 0) */
    const uint32_t ic_b = isaac_r32(mgr + 0x2a404u), ic_e = isaac_r32(mgr + 0x2a408u);
    if (ic_e < ic_b) return -1;
    const int32_t ic_n = (int32_t)(ic_e - ic_b) >> 2;
    if (id >= ic_n) return 0;
    if (!fast_guest_ok(ic_b + (uint32_t)id * 4u, 4u)) return -1;
    if (isaac_r32(ic_b + (uint32_t)id * 4u) == 0u) return 0;
    /* Rare player modes/overrides stay lifted */
    if (isaac_r32(self + 0x2cu) == 1u) return -1;
    if (isaac_r8(self + 0x20a9u) != 0u) return -1;
    if (isaac_r32(self + 0x2ef4u) == (uint32_t)id) return -1;
    const uint32_t arr = isaac_r32(self + 0x16c8u), arr_e = isaac_r32(self + 0x16ccu);
    if (!arr || arr_e <= arr || (uint32_t)id * 4u >= arr_e - arr
        || !fast_guest_ok(arr + (uint32_t)id * 4u, 4u))
        return -1;
    const int32_t cnt = (int32_t)isaac_r32(arr + (uint32_t)id * 4u);
    if (ignore_mod != 0u) return cnt > 0 ? 1 : 0;
    /* 0x00770b45: disabled non-0x8000 items; 0x00770b0c: parent-player delegation
     * (self+0x170 is m_InEntityList==1 for every active entity; delegation only
     * runs when self+0x1e6c != NULL); 0x00770b70: Lemegeton wisp map. */
    if (isaac_r8(self + 0x202cu) != 0u || isaac_r32(self + 0x1f84u) != 0u)
        return -1;
    if (isaac_r8(self + 0x170u) != 0u && isaac_r32(self + 0x1e6cu) != 0u)
        return -1;
    /* 0x00771200 only reads mgr+0x4b3d8 / returns true for these 8 characters. */
    const uint32_t ptype = isaac_r32(self + 0x13c0u);
    if (ptype <= 18u && ((1u << ptype) & ((1u << 2) | (1u << 5) | (1u << 6) | (1u << 8)
                                         | (1u << 10) | (1u << 11) | (1u << 13) | (1u << 18))))
        return -1;
    /* One byte lookup for the sparse exceptions. Mod IDs above the last
     * exception stay on the ordinary path without indexing the table. */
    static const uint8_t special[] = {
        [0x003] = 1, [0x009] = 1, [0x03b] = 1, [0x076] = 1,
        [0x099] = 1, [0x0b6] = 1, [0x0e0] = 1, [0x0e7] = 1,
        [0x101] = 1, [0x131] = 1, [0x139] = 1, [0x147] = 1,
        [0x148] = 1, [0x14a] = 1, [0x23a] = 1, [0x254] = 1
    };
    if ((uint32_t)id < sizeof special && special[id]) return -1;
    /* 0x00770a7e -> 0x007db860 can only return > 8 when innate byte [0x8f] > 8. */
    const uint32_t ib = isaac_r32(self + 0x1fd4u), ie = isaac_r32(self + 0x1fd8u);
    if (ie > ib && (ie - ib) > 0x8fu) {
        if (!fast_guest_ok(ib + 0x8fu, 1u) || isaac_r8(ib + 0x8fu) > 8u) return -1;
    }
    /* With self+0x202c==0, self+0x20a9==0, self+0x2ef4!=id, id!=0x14a, no
     * remaining branch can clear a positive inventory count. */
    if (cnt > 0) return 1;
    if (id == (int32_t)isaac_r32(self + 0x1390u) || id == (int32_t)isaac_r32(self + 0x1388u))
        return -1;
    if ((int32_t)isaac_r32(self + 0x1fb8u) == id) return 1;
    /* Innate items byte vector at self + 0x1fc8 (begin +0x1fd4, end +0x1fd8) */
    if (ie > ib && (uint32_t)id < ie - ib) {
        if (!fast_guest_ok(ib + (uint32_t)id, 1u)) return -1;
        if (isaac_r8(ib + (uint32_t)id) > 0u) return 1;
    }
    /* Active item slots at self + 0x1580, stride 0x20 (4 slots) */
    if ((int32_t)isaac_r32(self + 0x1580u) == id || (int32_t)isaac_r32(self + 0x15a0u) == id
        || (int32_t)isaac_r32(self + 0x15c0u) == id || (int32_t)isaac_r32(self + 0x15e0u) == id)
        return 1;
    /* TemporaryEffects at self + 0x1508 (disabled byte +0x1519, list [+0x150c..+0x1510) stride 16) */
    if (isaac_r8(self + 0x1519u) == 0u) {
        const uint32_t tp = isaac_r32(self + 0x150cu), te = isaac_r32(self + 0x1510u);
        if (te > tp) {
            if (((te - tp) & 15u) != 0u || !fast_guest_ok(tp, te - tp)) return -1;
            for (uint32_t p = tp; p < te; p += 16u) {
                const uint32_t cfg = isaac_r32(p);
                if (!fast_guest_ok(cfg, 8u)) return -1;
                const uint32_t ty = isaac_r32(cfg);
                if ((ty == 1u || ty == 3u || ty == 4u) && (int32_t)isaac_r32(cfg + 4u) == id)
                    return -1; /* let 0x7307b0 / lifted decide */
            }
        }
    }
    return 0;
}

/* 0x006a8120: float Y -> integer render Z base (floorf(x*100 + 10030 + 0.5), maxss 10000). */
int isaac_fast_6a8120(float x, uint32_t *out) {
    float t = x * 100.0f;
    t += 10030.0f;
    t += 0.5f;
    t = (float)floor((double)t);
    if (!(t > 10000.0f)) t = 10000.0f; /* exact maxss(t, 10000.0f) incl. NaN */
    if (t >= 4294967296.0f) return 0;
    *out = (uint32_t)t;
    return 1;
}

/* Entity::GetRenderZ (0x006b1000): thiscall, plain ret, EAX = render Z. */
int isaac_fast_get_render_z(uint32_t self, uint32_t *out) {
    if (!fast_guest_ok(self, 0x360u)) return 0;
    const uint32_t mode = isaac_r32(self + 0x35cu);
    if (mode == 0u) {
        int32_t a = (int32_t)isaac_r32(self + 0x354u) + 0x64 + (int32_t)(isaac_r32(self + 0x20u) & 0x3ffu);
        int32_t c = a < 0x1387 ? a : 0x1387;
        *out = (uint32_t)(c > 0 ? c : 0);
        return 1;
    }
    if (mode == 1u) {
        int32_t a = (int32_t)isaac_r32(self + 0x354u) + 0x13ec + (int32_t)(isaac_r32(self + 0x20u) & 0x3ffu);
        int32_t c = a < 0x270f ? a : 0x270f;
        *out = (uint32_t)(c > 0x1388 ? c : 0x1388);
        return 1;
    }
    const uint32_t game = isaac_r32(0x00c71678u);
    if (!fast_guest_ok(game + 0x18300u, 4u)) return 0;
    const uint32_t room = isaac_r32(game + 0x18300u);
    if (!fast_guest_ok(room + 8u, 4u)) return 0;
    if (isaac_r32(room + 8u) == 0x10u) {
        int32_t c = (int32_t)isaac_r32(self + 0x354u) + 0x272e + (int32_t)(isaac_r32(self + 0x20u) & 0x3ffu);
        *out = (uint32_t)(c > 0x2710 ? c : 0x2710);
        return 1;
    }
    float a, b;
    memcpy(&a, isaac_g(self + 0x358u), 4);
    memcpy(&b, isaac_g(self + 0x340u), 4);
    uint32_t z = 0u;
    if (!isaac_fast_6a8120(a + b, &z)) return 0;
    int32_t c = (int32_t)(isaac_r32(self + 0x354u) + z);
    *out = (uint32_t)(c > 0x2710 ? c : 0x2710);
    return 1;
}

/* KAGE SmartPointer copy-construct (0x0040c550): ECX = dst, [esp+4] = src, ret 4. */
int isaac_fast_sp_copy(uint32_t dst, uint32_t src) {
    if (!fast_guest_ok(dst, 8u) || !fast_guest_ok(src, 8u)) return 0;
    const uint32_t ptr = isaac_r32(src), h = isaac_r32(src + 4u);
    if (h == 0u) {
        isaac_w32(dst, 0u);
        isaac_w32(dst + 4u, 0u);
        return 1;
    }
    if (dst == h || (dst + 8u > h && h + 0x18u > dst)) return 0;
    if (!fast_guest_ok(h, 0x18u)) return 0;
    const uint32_t vt = isaac_r32(h);
    if (!fast_guest_ok(vt, 0x10u) || isaac_r32(vt + 4u) != 0x0040c6b0u) return 0;
    if (!isaac_fast_mutex_std(h + 8u)) return 0;
    const uint16_t cnt = isaac_r16(h + 4u);
    if (cnt != 0u && isaac_r32(vt + 8u) != 0x0040c690u) return 0;
    isaac_w32(dst, 0u);
    isaac_w32(dst + 4u, 0u);
    isaac_fast_mutex_take(h + 8u);
    isaac_fast_mutex_drop(h + 8u);
    if (cnt != 0u) {
        isaac_fast_mutex_take(h + 8u);
        isaac_w16(h + 4u, (uint16_t)(isaac_r16(h + 4u) + 1u));
        isaac_fast_mutex_drop(h + 8u);
        isaac_w32(dst + 4u, h);
        isaac_w32(dst, ptr);
    }
    return 1;
}

/* KAGE SmartPointer destructor (0x0040c440): ECX = self, plain ret. */
int isaac_fast_sp_dtor(uint32_t self) {
    if (!fast_guest_ok(self, 8u)) return 0;
    const uint32_t h = isaac_r32(self + 4u);
    if (h == 0u) return 1;
    if (!fast_guest_ok(h, 0x18u)) return 0;
    const uint32_t vt = isaac_r32(h);
    if (!fast_guest_ok(vt, 0x10u) || isaac_r32(vt + 0xcu) != 0x0040c630u) return 0;
    if (!isaac_fast_mutex_std(h + 8u)) return 0;
    const uint16_t cnt = isaac_r16(h + 4u);
    if (cnt <= 2u) return 0; /* cnt==1 destroys; cnt==2 leaves 1 -> owner check may fire */
    const uint32_t cb = isaac_r32(0x00c7163cu);
    if (cb != 0u && cb != 0x00a12240u) return 0;
    isaac_fast_mutex_take(h + 8u);
    isaac_w16(h + 4u, (uint16_t)(cnt - 1u));
    isaac_fast_mutex_drop(h + 8u);
    if (cb == 0x00a12240u) {
        isaac_fast_mutex_take(h + 8u);
        isaac_fast_mutex_drop(h + 8u);
    }
    return 1;
}

/* KAGE SmartPointer::operator= (0x0040c3b0): ECX = dst, [esp+4] = src, ret 4.
 * Copy-constructs from src into tmp, swaps tmp with dst, then destroys tmp
 * (releasing dst's previous handle). Declines whenever dst/src overlap a
 * handle, a handle is non-standard, or the release would drop refcount to 1
 * (where 0x00a12240 owner-check invokes 0x00a121b0) or 0 (destruction). */
static int sp_assign_in_range(uint32_t dst, uint32_t src) {
    const uint32_t old_h = isaac_r32(dst + 4u);
    const uint32_t new_ptr = isaac_r32(src), new_h = isaac_r32(src + 4u);
    if (old_h == new_h) {
        if (old_h == 0u) {
            isaac_w32(dst, 0u);
            isaac_w32(dst + 4u, 0u);
            return 1;
        }
        if (isaac_fast_pack_overlap(dst, 8u, old_h, 0x18u)) return 0;
        if (!fast_guest_ok(old_h, 0x18u)) return 0;
        const uint32_t vt = isaac_r32(old_h);
        if (!fast_guest_ok(vt, 0x10u)
            || isaac_r32(vt + 4u) != 0x0040c6b0u
            || isaac_r32(vt + 8u) != 0x0040c690u
            || isaac_r32(vt + 0xcu) != 0x0040c630u)
            return 0;
        const uint32_t cs = mutex_standard_cs(old_h + 8u);
        if (!cs) return 0;
        const uint16_t cnt = isaac_r16(old_h + 4u);
        if (cnt < 2u || cnt == 0xffffu) return 0;
        const uint32_t cb = isaac_r32(0x00c7163cu);
        if (cb != 0u && cb != 0x00a12240u) return 0;
        /* No observer between take and drop on this branch. Keep the
         * scheduler notification and reload the CS because it can yield.
         * Only a changed CS makes the intermediate locked byte visible. */
        isaac_threads_note_cs(cs);
        uint32_t drop_cs = isaac_r32(old_h + 16u);
        if (drop_cs != cs) *(uint8_t *)isaac_g(cs + 0x18u) = 1u;
        *(uint8_t *)isaac_g(drop_cs + 0x18u) = 0u;
        isaac_w32(dst, new_ptr);
        isaac_w32(dst + 4u, new_h);
        return 1;
    }
    uint16_t new_cnt = 0u, old_cnt = 0u;
    if (new_h != 0u) {
        if (isaac_fast_pack_overlap(dst, 8u, new_h, 0x18u)) return 0;
        if (!fast_guest_ok(new_h, 0x18u)) return 0;
        const uint32_t vt = isaac_r32(new_h);
        if (!fast_guest_ok(vt, 0x10u) || isaac_r32(vt + 4u) != 0x0040c6b0u) return 0;
        if (!isaac_fast_mutex_std(new_h + 8u)) return 0;
        new_cnt = isaac_r16(new_h + 4u);
        if (new_cnt == 0xffffu) return 0;
        if (new_cnt != 0u && isaac_r32(vt + 8u) != 0x0040c690u) return 0;
    }
    uint32_t cb = 0u;
    if (old_h != 0u) {
        if (isaac_fast_pack_overlap(dst, 8u, old_h, 0x18u)) return 0;
        if (!fast_guest_ok(old_h, 0x18u)) return 0;
        const uint32_t vt = isaac_r32(old_h);
        if (!fast_guest_ok(vt, 0x10u) || isaac_r32(vt + 0xcu) != 0x0040c630u) return 0;
        if (!isaac_fast_mutex_std(old_h + 8u)) return 0;
        old_cnt = isaac_r16(old_h + 4u);
        if (old_cnt <= 2u) return 0;
        cb = isaac_r32(0x00c7163cu);
        if (cb != 0u && cb != 0x00a12240u) return 0;
    }
    uint32_t res_ptr = 0u, res_h = 0u;
    if (new_h != 0u) {
        isaac_fast_mutex_take(new_h + 8u);
        isaac_fast_mutex_drop(new_h + 8u);
        if (new_cnt != 0u) {
            isaac_fast_mutex_take(new_h + 8u);
            isaac_w16(new_h + 4u, (uint16_t)(isaac_r16(new_h + 4u) + 1u));
            isaac_fast_mutex_drop(new_h + 8u);
            res_ptr = new_ptr;
            res_h = new_h;
        }
    }
    isaac_w32(dst, res_ptr);
    isaac_w32(dst + 4u, res_h);
    if (old_h != 0u) {
        isaac_fast_mutex_take(old_h + 8u);
        isaac_w16(old_h + 4u, (uint16_t)(old_cnt - 1u));
        isaac_fast_mutex_drop(old_h + 8u);
        if (cb == 0x00a12240u) {
            isaac_fast_mutex_take(old_h + 8u);
            isaac_fast_mutex_drop(old_h + 8u);
        }
    }
    return 1;
}

int isaac_fast_sp_assign(uint32_t dst, uint32_t src) {
    if (!fast_guest_ok(dst, 8u) || !fast_guest_ok(src, 8u)) return 0;
    return sp_assign_in_range(dst, src);
}

/* ---- Global texture multimap (0x00c37988) O(1) gen-checked cache ---------
 * 0x00a66e30 accounts for 99% of std::map<u32>::find (0x00a12280) calls.
 * Only 5 mutator functions touch 0x00c37988 (0x00a11f30, 0x00a120f0,
 * 0x00a121b0, 0x00a12c00, 0x00a13060); each calls isaac_fast_texmap_invalidate
 * before and after running. Entries also re-verify sentinel, size, key, and
 * node->tex_ptr on hit so stale entries are impossible. */
#define TEXMAP_CACHE_SIZE 256u
typedef struct {
    uint32_t tex_va, key, node_va, sentinel, map_size, gen;
} texmap_cache_ent;
static texmap_cache_ent g_texmap_cache[TEXMAP_CACHE_SIZE];
static uint32_t g_texmap_gen = 1u;

void isaac_fast_texmap_invalidate(void) {
    if (++g_texmap_gen == 0u) {
        memset(g_texmap_cache, 0, sizeof g_texmap_cache);
        g_texmap_gen = 1u;
    }
}

static uint32_t texmap_rbtree_find_key(uint32_t map_va, uint32_t key) {
    const uint32_t sentinel = isaac_r32(map_va);
    if (!fast_guest_ok(sentinel, 0x10u)) return 0u;
    uint32_t cand = sentinel;
    uint32_t cur = isaac_r32(sentinel + 4u);
    if (cur == sentinel) return sentinel;
    if (!fast_guest_ok(cur, 0x14u)) return 0u;
    if (isaac_r8(cur + 0xdu) == 0u) {
        for (unsigned step = 0u; step < 256u; ++step) {
            if (isaac_r32(cur + 0x10u) < key) cur = isaac_r32(cur + 8u);
            else { cand = cur; cur = isaac_r32(cur); }
            if (cur == sentinel) break;
            if (!fast_guest_ok(cur, 0x14u)) return 0u;
            if (isaac_r8(cur + 0xdu) != 0u) break;
            if (step == 255u) return 0u;
        }
    }
    if (cand != sentinel && isaac_r8(cand + 0xdu) == 0u && key >= isaac_r32(cand + 0x10u))
        return cand;
    return sentinel;
}

static uint32_t texmap_rbtree_next(uint32_t node) {
    uint32_t r = isaac_r32(node + 8u);
    if (!fast_guest_ok(r, 0x10u)) return 0u;
    if (isaac_r8(r + 0xdu) == 0u) {
        uint32_t l = isaac_r32(r);
        for (unsigned step = 0u; step < 256u; ++step) {
            if (!fast_guest_ok(l, 0x10u)) return 0u;
            if (isaac_r8(l + 0xdu) != 0u) return r;
            r = l;
            l = isaac_r32(l);
        }
        return 0u;
    }
    uint32_t p = isaac_r32(node + 4u);
    for (unsigned step = 0u; step < 256u; ++step) {
        if (!fast_guest_ok(p, 0x10u)) return 0u;
        if (isaac_r8(p + 0xdu) != 0u || node != isaac_r32(p + 8u)) return p;
        node = p;
        p = isaac_r32(p + 4u);
    }
    return 0u;
}

/* 0xa67065 copies a vector of dwords. Stage both ends before either
 * store, including when source and destination overlap in either direction. */
static inline void batch_copy_ids(uint32_t dst, uint32_t src, uint32_t n) {
    if (n >= 16u && n <= 32u) {
        uint8_t first[16], last[16];
        memcpy(first, isaac_g(src), 16u);
        memcpy(last, isaac_g(src + n - 16u), 16u);
        memcpy(isaac_g(dst), first, 16u);
        memcpy(isaac_g(dst + n - 16u), last, 16u);
    } else if (n == 8u || n == 12u) {
        uint64_t first, last;
        memcpy(&first, isaac_g(src), 8u);
        memcpy(&last, isaac_g(src + n - 8u), 8u);
        memcpy(isaac_g(dst), &first, 8u);
        memcpy(isaac_g(dst + n - 8u), &last, 8u);
    } else if (n == 4u) {
        uint32_t value = uniform_r32(src);
        memcpy(isaac_g(dst), &value, 4u);
    } else if (n) {
        memmove(isaac_g(dst), isaac_g(src), n);
    }
}

/* QuadBatch::SetTexture/State (0x00a66e30): ECX = self, [esp+4] = tex_ptr, ret 4. */
int isaac_fast_a66e30(uint32_t self, uint32_t tex_ptr) {
    if (!fast_guest_ok(self, 0x38u) || !fast_guest_ok(tex_ptr, 0x4cu))
        return 0;
    const uint32_t key = isaac_r32(tex_ptr + 0x48u);
    const uint32_t sentinel = isaac_r32(0x00c37988u);
    const uint32_t map_size = isaac_r32(0x00c3798cu);
    const uint32_t slot = ((tex_ptr >> 4) ^ (tex_ptr >> 12)) & (TEXMAP_CACHE_SIZE - 1u);
    texmap_cache_ent *ce = &g_texmap_cache[slot];
    uint32_t node = 0u;
    if (__builtin_expect(ce->gen == g_texmap_gen && ce->tex_va == tex_ptr && ce->key == key
                         && ce->sentinel == sentinel && ce->map_size == map_size
                         && ce->node_va != 0u && fast_guest_ok(ce->node_va, 0x1cu)
                         && isaac_r8(ce->node_va + 0xdu) == 0u
                         && isaac_r32(ce->node_va + 0x10u) == key
                         && isaac_r32(ce->node_va + 0x14u) == tex_ptr, 1)) {
        node = ce->node_va;
    } else {
        uint32_t cur = texmap_rbtree_find_key(0x00c37988u, key);
        if (!cur || cur == sentinel) return 0;
        for (unsigned step = 0u; step < 256u && cur != sentinel; ++step) {
            if (!fast_guest_ok(cur, 0x1cu)) return 0;
            const uint32_t ctex = isaac_r32(cur + 0x14u);
            /* tex_ptr was range checked and supplied key above. */
            if (ctex == tex_ptr) { node = cur; break; }
            if (!fast_guest_ok(ctex, 0x4cu) || isaac_r32(ctex + 0x48u) != key) return 0;
            cur = texmap_rbtree_next(cur);
            if (!cur) return 0;
        }
        if (!node) return 0;
        ce->tex_va = tex_ptr; ce->key = key; ce->node_va = node;
        ce->sentinel = sentinel; ce->map_size = map_size; ce->gen = g_texmap_gen;
    }
    /* Preflight shader + uniform-id vector capacity before mutating SmartPointer. */
    const uint32_t shader = isaac_r32(0x00c379b8u);
    if (!fast_guest_ok(shader, 0x4cu)) return 0;
    const uint32_t dst_vec = self + 0x28u;
    const uint32_t src_vec = shader + 0x40u;
    uint32_t src_beg = 0u, dst_beg = 0u, src_bytes = 0u;
    if (dst_vec != src_vec) {
        src_beg = isaac_r32(src_vec);
        const uint32_t src_end = isaac_r32(src_vec + 4u);
        dst_beg = isaac_r32(dst_vec);
        const uint32_t dst_cap = isaac_r32(dst_vec + 8u);
        if (src_end < src_beg || dst_cap < dst_beg) return 0;
        src_bytes = src_end - src_beg;
        if ((src_bytes & 3u) || src_bytes > dst_cap - dst_beg) return 0;
        if (src_bytes != 0u) {
            if (!fast_guest_ok(src_beg, src_bytes) || !fast_guest_ok(dst_beg, src_bytes))
                return 0;
            if (isaac_fast_pack_overlap(dst_beg, src_bytes, self, 0x38u)
                || isaac_fast_pack_overlap(dst_beg, src_bytes, node + 0x14u, 8u))
                return 0;
        }
    }
    /* Both eight-byte fields are inside the validated self and node spans.
     * Handle, mutex and reference-count checks still run on every call. */
    if (!sp_assign_in_range(self + 8u, node + 0x14u)) return 0;
    const uint32_t b0 = isaac_r32(0x00c79900u);
    const uint32_t b1 = isaac_r32(0x00c79904u);
    const uint32_t b2 = isaac_r32(0x00c79908u);
    const uint32_t b3 = isaac_r32(0x00c7990cu);
    const uint32_t b4 = isaac_r32(0x00c79910u);
    isaac_w32(self + 0x10u, b0);
    isaac_w32(self + 0x14u, b1);
    isaac_w32(self + 0x18u, b2);
    isaac_w32(self + 0x1cu, b3);
    isaac_w32(self + 0x20u, b4);
    isaac_w32(self + 0x24u, shader);
    if (dst_vec != src_vec) {
        batch_copy_ids(dst_beg, src_beg, src_bytes);
        isaac_w32(dst_vec + 4u, dst_beg + src_bytes);
    }
    uint8_t flags = isaac_r8(self + 4u);
    if (b0 == 0u && b1 == 1u && b2 == 0u && b3 == 1u && b4 == 0u) flags |= 1u;
    else flags &= (uint8_t)~1u;
    *(uint8_t *)isaac_g(self + 4u) = flags;
    return 1;
}

/* RoomDescriptor ctor init loop (0x006ef660..0x006ef69a): 448 x 32-byte entries. */
int isaac_fast_roomdesc_init(uint32_t ptr, uint32_t count) {
    if (!count || count > 0x10000u || !fast_guest_ok(ptr, count * 0x20u)) return 0;
    uint8_t *p = (uint8_t *)isaac_g(ptr);
    for (uint32_t i = 0; i < count; ++i, p += 0x20u) {
        const uint32_t z = 0u, seed = 0x16a9de81u;
        memcpy(p + 0x00u, &z, 4);
        memcpy(p + 0x04u, &z, 4);
        memcpy(p + 0x08u, &z, 4);
        memcpy(p + 0x0cu, &z, 4);
        memcpy(p + 0x10u, &seed, 4);
        memcpy(p + 0x14u, &z, 4);
        p[0x18u] = 0u;
        memcpy(p + 0x1cu, &seed, 4);
    }
    return 1;
}

/* ========================================================================== *
 *  Wave 3 Fastpaths (Release 30): ANM2::GetTexture (0x00408590),
 *  ANM2::RenderLayer early-skip (0x00409120), quad pixel-snap (0x00a6758a),
 *  EntityList::Add render-Z scan (0x004185a6), stb_vorbis copy_samples
 *  (0x00aa7e80).
 * ========================================================================== */

/* ANM2::SpriteSheet::GetTexture (0x00408590): thiscall(self, out), ret 4.
 * When filter/wrap modes already match (99.99% of calls), copies SmartPointer
 * directly via isaac_fast_sp_copy. */
int isaac_fast_anm2_get_tex(uint32_t self, uint32_t out) {
    if (!fast_guest_ok(self, 0xa0u)) return 0;
    const uint32_t tex = isaac_r32(self + 0x98u);
    if (tex != 0u) {
        if (!fast_guest_ok(tex, 0x40u)) return 0;
        if (isaac_r32(tex + 0x30u) != isaac_r32(self + 0x20u) ||
            isaac_r32(tex + 0x34u) != isaac_r32(self + 0x24u) ||
            isaac_r32(tex + 0x38u) != isaac_r32(self + 0x28u) ||
            isaac_r32(tex + 0x3cu) != isaac_r32(self + 0x2cu))
            return 0;
    }
    return isaac_fast_sp_copy(out, self + 0x98u);
}

/* ANM2::RenderLayer early exit (0x00409120): returns 1 iff the layer exits
 * immediately at 0x00409878 with zero observable side effects. */
int isaac_fast_anm2_render_layer_skip(uint32_t layer, uint32_t frame, uint32_t anm2) {
    if (!fast_guest_ok(layer, 0x10u)) return 0;
    if (isaac_r8(layer + 0xcu) == 0u) return 1;
    const int32_t fr = (int32_t)frame;
    if (fr < 0 || fr >= (int32_t)isaac_r32(layer + 8u)) return 1;
    const uint32_t fptr = isaac_r32(layer + 4u) + (uint32_t)fr * 0x6cu;
    if (!fast_guest_ok(fptr, 0x30u)) return 0;
    if (isaac_r8(fptr + 0x2cu) == 0u) return 1;
    if (!fast_guest_ok(anm2, 0x114u)) return 0;
    const uint32_t sidx = isaac_r32(layer);
    if (sidx >= 0x10000u) return 0;
    const uint32_t sheet = isaac_r32(anm2 + 0x7cu) + sidx * 0xa0u;
    if (!fast_guest_ok(sheet, 0xa0u)) return 0;
    if (isaac_r8(sheet + 0x74u) == 0u) return 1;
    const uint32_t tex = isaac_r32(sheet + 0x98u);
    const uint32_t h = isaac_r32(sheet + 0x9cu);
    if (tex == 0u && h == 0u) return 1;
    if (tex != 0u &&
        (((isaac_r32(anm2 + 0x110u) | isaac_r32(sheet + 0x8cu)) & 4u) != 0u) &&
        isaac_r8(0x00c7977eu) == 0u) {
        /* 0x00408590 + 0x0040c440 before the flag-4 check leave state untouched
         * when filter/wrap already match and handle refcount >= 2 (or h == 0). */
        if (!fast_guest_ok(tex, 0x40u)) return 0;
        if (isaac_r32(tex + 0x30u) != isaac_r32(sheet + 0x20u) ||
            isaac_r32(tex + 0x34u) != isaac_r32(sheet + 0x24u) ||
            isaac_r32(tex + 0x38u) != isaac_r32(sheet + 0x28u) ||
            isaac_r32(tex + 0x3cu) != isaac_r32(sheet + 0x2cu))
            return 0;
        if (h != 0u) {
            if (!fast_guest_ok(h, 0x18u)) return 0;
            const uint32_t vt = isaac_r32(h);
            if (!fast_guest_ok(vt, 0x10u) ||
                isaac_r32(vt + 4u) != 0x0040c6b0u ||
                isaac_r32(vt + 8u) != 0x0040c690u ||
                isaac_r32(vt + 0xcu) != 0x0040c630u ||
                !isaac_fast_mutex_std(h + 8u) ||
                isaac_r16(h + 4u) < 2u)
                return 0;
            const uint32_t cb = isaac_r32(0x00c7163cu);
            if (cb != 0u && cb != 0x00a12240u) return 0;
        }
        return 1;
    }
    return 0;
}

/* Vertex packer pixel-snap (0x00a6758a..0x00a676f3 inside 0x00a671b0):
 * replaces 4-8 indirect roundf calls + x87 fdiv/fstp with native C roundf. */
void isaac_fast_entity_quad_snap(uint32_t quad_va, uint32_t s1_bits, uint32_t s2_bits) {
    float q[8];
    memcpy(q, isaac_g(quad_va), 32);
    if (q[0] == q[4]) {
        float s1, s2;
        memcpy(&s1, &s1_bits, 4);
        memcpy(&s2, &s2_bits, 4);
        const float v0 = roundf(q[0] * s1) / s2;
        const float v1 = roundf(q[1] * s1) / s2;
        const float v2 = roundf(q[6] * s1) / s2;
        const float v3 = roundf(q[7] * s1) / s2;
        q[0] = v0; q[4] = v0;
        q[1] = v1; q[3] = v1;
        q[2] = v2; q[6] = v2;
        q[5] = v3; q[7] = v3;
        memcpy(isaac_g(quad_va), q, 32);
    }
}

/* EntityList::Add render-Z sorted insertion scan (0x004185a6..0x004185d4):
 * hoists new_ent->GetRenderZ() out of the O(N) loop and calls
 * isaac_fast_get_render_z directly. Returns 0 without side effects if any
 * entity overrides vtable+0x34 != 0x006b1000. */
int isaac_fast_entitylist_find_z_slot(uint32_t list_va, uint32_t ent_va, uint32_t *out_idx) {
    if (!fast_guest_ok(list_va, 0x60u) || !fast_guest_ok(ent_va, 4u)) return 0;
    const uint32_t n = isaac_r32(list_va + 0x5cu);
    if (n == 0u) { *out_idx = 0u; return 1; }
    const uint32_t arr = isaac_r32(list_va + 0x54u);
    if (n > 0x100000u || !fast_guest_ok(arr, n * 4u)) return 0;
    const uint32_t nvt = isaac_r32(ent_va);
    if (!fast_guest_ok(nvt + 0x34u, 4u) || isaac_r32(nvt + 0x34u) != 0x006b1000u) return 0;
    uint32_t new_z = 0u;
    if (!isaac_fast_get_render_z(ent_va, &new_z)) return 0;
    for (uint32_t i = 0u; i < n; ++i) {
        const uint32_t cur = isaac_r32(arr + i * 4u);
        if (!fast_guest_ok(cur, 4u)) return 0;
        const uint32_t cvt = isaac_r32(cur);
        if (!fast_guest_ok(cvt + 0x34u, 4u) || isaac_r32(cvt + 0x34u) != 0x006b1000u) return 0;
        uint32_t cur_z = 0u;
        if (!isaac_fast_get_render_z(cur, &cur_z)) return 0;
        if (new_z <= cur_z) { *out_idx = i; return 1; }
    }
    *out_idx = n;
    return 1;
}

/* stb_vorbis copy_samples (0x00aa7e80): exact bit-for-bit float->int16 bias
 * trick (+384.0f, +0xbc400000, clamp [-32768..32767]) and channel interleave
 * for the direct path (channels == num_c || channels > 2 || num_c > 6). */
int isaac_fast_vorbis_interleave(int32_t channels, uint32_t buf_va, int32_t num_c,
                                 uint32_t data_pp, int32_t d_offset, int32_t len) {
    if (channels != num_c && channels <= 2 && num_c <= 6) return 0;
    if (len <= 0) return 1;
    if (channels <= 0 || channels > 8 || num_c < 0 || num_c > 8 || d_offset < 0) return 0;
    const int32_t n = num_c < channels ? num_c : channels;
    const uint64_t out_bytes = (uint64_t)(uint32_t)len * (uint64_t)(uint32_t)channels * 2ull;
    if (out_bytes > 0x4000000u || !fast_guest_ok(buf_va, (uint32_t)out_bytes)) return 0;
    if (n > 0 && !fast_guest_ok(data_pp, (uint32_t)n * 4u)) return 0;
    const float *ch[8];
    const uint64_t need_floats = (uint64_t)(uint32_t)d_offset + (uint64_t)(uint32_t)len;
    if (need_floats > 0x1000000u) return 0;
    for (int32_t c = 0; c < n; ++c) {
        const uint32_t pva = isaac_r32(data_pp + (uint32_t)c * 4u);
        if (!fast_guest_ok(pva, (uint32_t)(need_floats * 4ull))) return 0;
        ch[c] = (const float *)isaac_g(pva) + d_offset;
    }
    int16_t *dst = (int16_t *)isaac_g(buf_va);
    if (n == 2 && channels == 2) {
        const float *c0 = ch[0], *c1 = ch[1];
        int32_t j = 0;
#ifdef __wasm_simd128__
        const v128_t v384  = wasm_f32x4_splat(384.0f);
        const v128_t vbias = wasm_u32x4_splat(0xbc400000u);
        for (; j + 4 <= len; j += 4) {
            v128_t f0 = wasm_f32x4_add(wasm_v128_load(c0 + j), v384);
            v128_t f1 = wasm_f32x4_add(wasm_v128_load(c1 + j), v384);
            v128_t s0 = wasm_i32x4_add(f0, vbias);
            v128_t s1 = wasm_i32x4_add(f1, vbias);
            v128_t lr = wasm_i16x8_narrow_i32x4(s0, s1);
            wasm_v128_store(dst, wasm_i16x8_shuffle(lr, lr, 0, 4, 1, 5, 2, 6, 3, 7));
            dst += 8;
        }
#endif
        for (; j < len; ++j) {
            float v0 = c0[j] + 384.0f, v1 = c1[j] + 384.0f;
            int32_t b0, b1;
            memcpy(&b0, &v0, 4); memcpy(&b1, &v1, 4);
            int32_t s0 = (int32_t)((uint32_t)b0 + 0xbc400000u);
            int32_t s1 = (int32_t)((uint32_t)b1 + 0xbc400000u);
            if ((uint32_t)(s0 + 0x8000) > 0xffffu) s0 = ((s0 >> 31) & (int32_t)0xffff0001u) + 0x7fff;
            if ((uint32_t)(s1 + 0x8000) > 0xffffu) s1 = ((s1 >> 31) & (int32_t)0xffff0001u) + 0x7fff;
            dst[0] = (int16_t)s0;
            dst[1] = (int16_t)s1;
            dst += 2;
        }
        return 1;
    }
    for (int32_t j = 0; j < len; ++j) {
        for (int32_t c = 0; c < n; ++c) {
            float v = ch[c][j] + 384.0f;
            int32_t b;
            memcpy(&b, &v, 4);
            int32_t s = (int32_t)((uint32_t)b + 0xbc400000u);
            if ((uint32_t)(s + 0x8000) > 0xffffu) s = ((s >> 31) & (int32_t)0xffff0001u) + 0x7fff;
            *dst++ = (int16_t)s;
        }
        for (int32_t c = n; c < channels; ++c) *dst++ = 0;
    }
    return 1;
}

/* ========================================================================== *
 *  Release 31 Vorbis Pipeline Fastpaths:
 *    - vorbis_finish_frame     (0x00aa4f20, SIMD128 overlap-add + copy)
 *    - compute_floor1          (0x00aa40e0, Bresenham + SIMD128 flat tail)
 *    - decode_residue          (0x00aa2850, ch=2 type=2 + slow Huffman)
 *    - vorbis_decode_packet_rest (0x00aa44d0, full stereo packet decode)
 * ========================================================================== */

/* stb_vorbis vorbis_finish_frame (0x00aa4f20):
 * ECX = f, EDX = len, [esp+4] = left, [esp+8] = right, plain ret -> EAX. */
int isaac_fast_vorbis_finish_frame(uint32_t f_va, int32_t len, int32_t left, int32_t right,
                                   int32_t *ret_out) {
    if (!fast_guest_ok(f_va, 0x59cu) || len < 0 || left < 0 || right < 0 || len > 16384)
        return 0;
    const int32_t channels = (int32_t)isaac_r32(f_va + 4u);
    const int32_t prev = (int32_t)isaac_r32(f_va + 0x3f0u);
    if (channels < 0 || channels > 16 || prev < 0 || prev > 16384) return 0;
    uint32_t win_va = 0u;
    if (prev != 0) {
        const int32_t prev2 = prev * 2;
        if (prev2 == (int32_t)isaac_r32(f_va + 0x80u)) win_va = isaac_r32(f_va + 0x454u);
        else if (prev2 == (int32_t)isaac_r32(f_va + 0x84u)) win_va = isaac_r32(f_va + 0x458u);
        else return 0; /* assertion path -> lifted */
        if (!win_va || !fast_guest_ok(win_va, (uint32_t)prev * 4u)) return 0;
    }
    const int32_t copy_n = len > right ? (len - right) : 0;
    const int32_t max_cb = (left + prev > len) ? (left + prev) : len;
    float *cb[16], *pw[16];
    for (int32_t c = 0; c < channels; ++c) {
        const uint32_t cb_va = isaac_r32(f_va + 0x330u + (uint32_t)c * 4u);
        const uint32_t pw_va = isaac_r32(f_va + 0x3b0u + (uint32_t)c * 4u);
        if ((prev > 0 || copy_n > 0) && (!cb_va || !pw_va)) return 0;
        if (max_cb > 0 && cb_va && !fast_guest_ok(cb_va, (uint32_t)max_cb * 4u)) return 0;
        const int32_t need_pw = prev > copy_n ? prev : copy_n;
        if (need_pw > 0 && pw_va && !fast_guest_ok(pw_va, (uint32_t)need_pw * 4u)) return 0;
        if (prev > 0 && isaac_fast_pack_overlap(cb_va + (uint32_t)left * 4u, (uint32_t)prev * 4u,
                                                win_va, (uint32_t)prev * 4u)) return 0;
        if (prev > 0 && isaac_fast_pack_overlap(cb_va + (uint32_t)left * 4u, (uint32_t)prev * 4u,
                                                pw_va, (uint32_t)prev * 4u)) return 0;
        cb[c] = (float *)isaac_g(cb_va);
        pw[c] = (float *)isaac_g(pw_va);
    }
    if (prev > 0) {
        const float *w = (const float *)isaac_g(win_va);
        for (int32_t c = 0; c < channels; ++c) {
            float *out = cb[c] + left;
            const float *p = pw[c];
            int32_t i = 0;
#ifdef __wasm_simd128__
            for (; i + 4 <= prev; i += 4) {
                v128_t vp  = wasm_v128_load(p + i);
                v128_t wr  = wasm_v128_load(w + prev - i - 4);
                v128_t wrev = wasm_i32x4_shuffle(wr, wr, 3, 2, 1, 0);
                v128_t vo  = wasm_v128_load(out + i);
                v128_t wf  = wasm_v128_load(w + i);
                wasm_v128_store(out + i, wasm_f32x4_add(wasm_f32x4_mul(vp, wrev), wasm_f32x4_mul(vo, wf)));
            }
#endif
            for (; i < prev; ++i)
                out[i] = p[i] * w[prev - 1 - i] + out[i] * w[i];
        }
    }
    isaac_w32(f_va + 0x3f0u, (uint32_t)(len - right));
    if (copy_n > 0) {
        for (int32_t c = 0; c < channels; ++c)
            memmove(pw[c], cb[c] + right, (size_t)copy_n * 4u);
    }
    if (prev == 0) {
        *ret_out = 0;
    } else {
        int32_t m = len >= right ? right : len;
        int32_t out_n = m - left;
        isaac_w32(f_va + 0x598u, isaac_r32(f_va + 0x598u) + (uint32_t)out_n);
        *ret_out = out_n;
    }
    return 1;
}

/* stb_vorbis compute_floor1 (0x00aa40e0):
 * ECX = f, EDX = map, [esp+4..16] = (ch, n, output, finalY), plain ret -> EAX. */
int isaac_fast_vorbis_compute_floor1(uint32_t f_va, uint32_t map_va, int32_t ch, int32_t n,
                                     uint32_t output_va, uint32_t finalY_va, int32_t *ret_out) {
    const int32_t n2 = n >> 1;
    if (ch < 0 || ch > 255 || n2 <= 0 || n2 > 8192) return 0;
    if (!fast_guest_ok(f_va, 0x118u) || !fast_guest_ok(map_va, 0x28u)
        || !output_va || !finalY_va || !fast_guest_ok(output_va, (uint32_t)n2 * 4u))
        return 0;
    const uint32_t chan_va = isaac_r32(map_va + 4u);
    if (!chan_va || !fast_guest_ok(chan_va + (uint32_t)ch * 3u, 3u)) return 0;
    const uint32_t submap = isaac_r8(chan_va + (uint32_t)ch * 3u + 2u);
    if (submap >= 16u) return 0;
    const uint32_t fl_idx = isaac_r8(map_va + 9u + submap);
    if (fl_idx >= 64u) return 0;
    if (isaac_r16(f_va + 0x94u + fl_idx * 2u) == 0u) {
        isaac_w32(f_va + 0x74u, 0x15u);
        *ret_out = 0;
        return 1;
    }
    const uint32_t fl_base = isaac_r32(f_va + 0x114u);
    if (!fl_base) return 0;
    const uint32_t g_va = fl_base + fl_idx * 0x63cu;
    if (!fast_guest_ok(g_va, 0x63cu)) return 0;
    const int32_t values = (int32_t)isaac_r32(g_va + 0x638u);
    const int32_t mult = (int32_t)isaac_r8(g_va + 0x634u);
    if (values < 1 || values > 250 || !fast_guest_ok(finalY_va, (uint32_t)values * 2u)) return 0;
    const uint8_t *order = (const uint8_t *)isaac_g(g_va + 0x346u);
    const uint16_t *Xlist = (const uint16_t *)isaac_g(g_va + 0x152u);
    const int16_t *finalY = (const int16_t *)isaac_g(finalY_va);
    const float *inv_db = (const float *)isaac_g(0x00b4e8a0u);
    /* Preflight: validate strictly increasing Xlist and [0, 255] inv_db indices
     * so the inner Bresenham loop runs with zero bounds checks. */
    int32_t ly0 = (int32_t)finalY[0] * mult;
    if ((uint32_t)ly0 >= 256u) return 0;
    int32_t prev_x = 0;
    for (int32_t k = 1; k < values; ++k) {
        const uint8_t p = order[k];
        if ((int32_t)p >= values) return 0;
        const int16_t yr = finalY[p];
        if (yr < 0) continue;
        const int32_t hy = (int32_t)yr * mult;
        const int32_t hx = (int32_t)Xlist[p];
        if ((uint32_t)hy >= 256u || hx <= prev_x || prev_x >= n2) return 0;
        prev_x = hx;
    }

    float *output = (float *)isaac_g(output_va);
    int32_t lx = 0, ly = ly0;
    for (int32_t k = 1; k < values; ++k) {
        const uint8_t p = order[k];
        const int16_t yr = finalY[p];
        if (yr < 0) continue;
        const int32_t hy = (int32_t)yr * mult;
        const int32_t hx = (int32_t)Xlist[p];
        const int32_t dy = hy - ly;
        const int32_t dx = hx - lx;
        const int32_t base = dy / dx;
        const int32_t sy = (dy < 0 ? -1 : 1) + base;
        const int32_t ady = (dy < 0 ? -dy : dy) - (base < 0 ? -base : base) * dx;
        const int32_t end = hx <= n2 ? hx : n2;
        int32_t err = 0, y = ly, x = lx;
        output[x] = inv_db[y] * output[x];
        ++x;
        while (x < end) {
            err += ady;
            if (err >= dx) { err -= dx; y += sy; }
            else { y += base; }
            output[x] = inv_db[y] * output[x];
            ++x;
        }
        lx = hx;
        ly = hy;
    }
    if (lx < n2) {
        const float v = inv_db[ly];
        int32_t x = lx;
#ifdef __wasm_simd128__
        const v128_t vv = wasm_f32x4_splat(v);
        for (; x + 4 <= n2; x += 4)
            wasm_v128_store(output + x, wasm_f32x4_mul(wasm_v128_load(output + x), vv));
#endif
        for (; x < n2; ++x) output[x] = v * output[x];
    }
    *ret_out = 1;
    return 1;
}

/* ---- Unified Vorbis bitreader + slow Huffman + decode_residue + packet_rest ---- */

typedef struct {
    uint32_t f_va;
    uint32_t stream;
    uint32_t file_va;
    uint32_t file_pos;
    const uint8_t *sp;
    uint32_t stream_rem;
    uint32_t stream_avail0;
    uint8_t  bytes_in_seg;
    uint8_t  last_seg;
    int32_t  next_seg;
    int32_t  seg_count;
    int32_t  last_seg_which;
    uint32_t acc;
    int32_t  valid_bits;
    uint32_t total_bytes;
    uint32_t eof_flag;
    isaac_cpu *cpu;
    isaac_vorbis_get8_fn refill_fn;
    int      hit_slow_io;
} vorbis_br;

static inline uint32_t vorbis_bitrev32(uint32_t n) {
    n = ((n & 0xaaaaaaaaU) >> 1) | ((n & 0x55555555U) << 1);
    n = ((n & 0xccccccccU) >> 2) | ((n & 0x33333333U) << 2);
    n = ((n & 0xf0f0f0f0U) >> 4) | ((n & 0x0f0f0f0fU) << 4);
    n = ((n & 0xff00ff00U) >> 8) | ((n & 0x00ff00ffU) << 8);
    return (n >> 16) | (n << 16);
}

static int vorbis_br_load(vorbis_br *br, uint32_t f_va, isaac_cpu *cpu,
                          isaac_vorbis_get8_fn refill_fn) {
    if (!fast_guest_ok(f_va, 0x59cu)) return 0;
    br->f_va = f_va;
    br->cpu = cpu;
    br->refill_fn = refill_fn;
    br->hit_slow_io = 0;
    br->stream = isaac_r32(f_va + 0x20u);
    br->file_va = 0u;
    br->file_pos = 0u;
    if (br->stream != 0u) {
        const uint32_t stream_end = isaac_r32(f_va + 0x28u);
        if (br->stream > stream_end || !fast_guest_ok(br->stream, stream_end - br->stream))
            return 0;
        br->sp = (const uint8_t *)isaac_g(br->stream);
        br->stream_rem = br->stream_avail0 = stream_end - br->stream;
    } else {
        const uint32_t fv = isaac_r32(f_va + 0x14u);
        if (!fv || !fast_guest_ok(fv, 0xc29u)) return 0;
        const uint32_t vt = isaac_r32(fv);
        if (!vt || !fast_guest_ok(vt, 0x18u) || isaac_r32(vt + 0x14u) != 0x00a69510u)
            return 0;
        const uint32_t pos = isaac_r32(fv + 0xc1cu);
        const uint32_t fill = isaac_r32(fv + 0xc20u);
        if (fill > 0x400u || pos > fill) return 0;
        br->file_va = fv;
        br->file_pos = pos;
        br->sp = (const uint8_t *)isaac_g(fv + 0x81cu + pos);
        br->stream_rem = br->stream_avail0 = fill - pos;
    }
    br->bytes_in_seg   = isaac_r8(f_va + 0x570u);
    br->last_seg       = isaac_r32(f_va + 0x578u) != 0u ? 1u : 0u;
    br->next_seg       = (int32_t)isaac_r32(f_va + 0x574u);
    br->seg_count      = (int32_t)isaac_r32(f_va + 0x46cu);
    br->last_seg_which = (int32_t)isaac_r32(f_va + 0x57cu);
    br->acc            = isaac_r32(f_va + 0x580u);
    br->valid_bits     = (int32_t)isaac_r32(f_va + 0x584u);
    br->total_bytes    = isaac_r32(f_va + 0x588u);
    br->eof_flag       = isaac_r32(f_va + 0x70u);
    if (br->seg_count < 0 || br->seg_count > 255) return 0;
    if (br->next_seg < -1 || br->next_seg >= br->seg_count) return 0;
    return 1;
}

static void vorbis_br_store(const vorbis_br *br) {
    const uint32_t consumed = br->stream_avail0 - br->stream_rem;
    if (br->stream != 0u) {
        isaac_w32(br->f_va + 0x20u, br->stream + consumed);
    } else if (br->file_va != 0u && consumed != 0u) {
        isaac_w32(br->file_va + 0xc1cu, br->file_pos + consumed);
        isaac_w32(br->file_va + 0x18u, isaac_r32(br->file_va + 0x18u) + consumed);
    }
    *(uint8_t *)isaac_g(br->f_va + 0x570u) = br->bytes_in_seg;
    isaac_w32(br->f_va + 0x574u, (uint32_t)br->next_seg);
    isaac_w32(br->f_va + 0x578u, (uint32_t)br->last_seg);
    isaac_w32(br->f_va + 0x57cu, (uint32_t)br->last_seg_which);
    isaac_w32(br->f_va + 0x580u, br->acc);
    isaac_w32(br->f_va + 0x584u, (uint32_t)br->valid_bits);
    isaac_w32(br->f_va + 0x588u, br->total_bytes);
    isaac_w32(br->f_va + 0x70u, br->eof_flag);
}

static int vorbis_br_get8_slow(vorbis_br *br) {
    if (br->bytes_in_seg == 0u) {
        if (br->last_seg) return -1;
        if (br->next_seg >= 0) {
            const int32_t ns = br->next_seg;
            const uint8_t slen = isaac_r8(br->f_va + 0x470u + (uint32_t)ns);
            const int32_t nxt = ns + 1;
            if (slen < 255u) {
                br->last_seg = 1u;
                br->last_seg_which = ns;
            }
            br->next_seg = (nxt >= br->seg_count) ? -1 : nxt;
            br->bytes_in_seg = slen;
            if (slen == 0u) return -1;
        } else {
            /* New Ogg page required (start_page). */
            if (!br->refill_fn || !br->cpu) { br->hit_slow_io = 1; return -1; }
            vorbis_br_store(br);
            int r = br->refill_fn(br->cpu, br->f_va);
            if (!vorbis_br_load(br, br->f_va, br->cpu, br->refill_fn)) {
                br->hit_slow_io = 1;
                return -1;
            }
            return r;
        }
    }
    if (br->stream_rem > 0u) {
        uint8_t b = *br->sp++;
        --br->stream_rem;
        --br->bytes_in_seg;
        ++br->total_bytes;
        return (int)b;
    }
    if (br->stream != 0u) {
        br->eof_flag = 1u;
        --br->bytes_in_seg;
        ++br->total_bytes;
        return 0;
    }
    /* ArchivedFile 1024-byte window exhausted -> refill through sub_00aa1b10. */
    if (!br->refill_fn || !br->cpu) { br->hit_slow_io = 1; return -1; }
    vorbis_br_store(br);
    int r = br->refill_fn(br->cpu, br->f_va);
    if (!vorbis_br_load(br, br->f_va, br->cpu, br->refill_fn)) {
        br->hit_slow_io = 1;
        return -1;
    }
    return r;
}

static inline int vorbis_br_get8(vorbis_br *br) {
    if (__builtin_expect(br->bytes_in_seg > 0u && br->stream_rem > 0u, 1)) {
        uint8_t b = *br->sp++;
        --br->stream_rem;
        --br->bytes_in_seg;
        ++br->total_bytes;
        return (int)b;
    }
    return vorbis_br_get8_slow(br);
}

static inline void vorbis_br_prep(vorbis_br *br, int min_bits) {
    if (__builtin_expect(br->valid_bits >= min_bits, 1)) return;
    if (__builtin_expect(br->bytes_in_seg >= 4u && br->stream_rem >= 4u, 1)) {
        if (br->valid_bits == 0) {
            uint32_t w;
            memcpy(&w, br->sp, 4u);
            br->acc = w;
            br->sp += 4;
            br->stream_rem -= 4u;
            br->bytes_in_seg -= 4u;
            br->total_bytes += 4u;
            br->valid_bits = 32;
            return;
        }
        while (br->valid_bits <= 24) {
            br->acc += (uint32_t)(*br->sp++) << (unsigned)br->valid_bits;
            --br->stream_rem;
            --br->bytes_in_seg;
            ++br->total_bytes;
            br->valid_bits += 8;
        }
        return;
    }
    if (br->valid_bits == 0) br->acc = 0u;
    while (br->valid_bits <= 24) {
        if (br->last_seg && br->bytes_in_seg == 0u) break;
        int b = vorbis_br_get8(br);
        if (b < 0) break;
        br->acc += (uint32_t)b << (unsigned)br->valid_bits;
        br->valid_bits += 8;
    }
}

static uint32_t vorbis_br_get_bits(vorbis_br *br, int n) {
    if (br->valid_bits < 0) return 0u;
    if (br->valid_bits < n) {
        if (n > 24) {
            uint32_t lo = vorbis_br_get_bits(br, 24);
            uint32_t hi = vorbis_br_get_bits(br, n - 24);
            return lo + (hi << 24);
        }
        if (br->valid_bits == 0) br->acc = 0u;
        while (br->valid_bits < n) {
            int b = vorbis_br_get8(br);
            if (b < 0) {
                br->valid_bits = -1;
                return 0u;
            }
            br->acc += (uint32_t)b << (unsigned)br->valid_bits;
            br->valid_bits += 8;
        }
    }
    if (br->valid_bits < 0) return 0u;
    uint32_t k = br->acc & ((1u << (unsigned)n) - 1u);
    br->acc >>= (unsigned)n;
    br->valid_bits -= n;
    return k;
}

static void vorbis_br_flush_packet(vorbis_br *br) {
    while (br->bytes_in_seg != 0u || !br->last_seg) {
        if (br->bytes_in_seg > 0u && br->stream_rem >= br->bytes_in_seg) {
            uint32_t n = br->bytes_in_seg;
            br->sp += n;
            br->stream_rem -= n;
            br->total_bytes += n;
            br->bytes_in_seg = 0u;
            continue;
        }
        if (vorbis_br_get8_slow(br) < 0) break;
    }
}

/* Exact match to codebook_decode_scalar_raw (0x00aa1dc0).
 * Returns decoded index (>= 0), or -1 on EOF/error (sets valid_bits = 0),
 * or -2 if slow I/O was hit while cpu == NULL. */
static int32_t vorbis_decode_scalar_slow(vorbis_br *br, uint32_t c_va) {
    vorbis_br_prep(br, 25);
    if (br->hit_slow_io) return -2;
    const uint32_t entries = isaac_r32(c_va + 4u);
    const uint32_t cwlen_va = isaac_r32(c_va + 8u);
    const uint8_t sparse = isaac_r8(c_va + 0x17u);
    const uint32_t cw_va = isaac_r32(c_va + 0x20u);
    const uint32_t scw_va = isaac_r32(c_va + 0x824u);
    const uint32_t sval_va = isaac_r32(c_va + 0x828u);
    const int32_t sentries = (int32_t)isaac_r32(c_va + 0x82cu);
    if (!cwlen_va || (!scw_va && !cw_va)) return -2;
    const int use_sorted = (entries > 8u) ? (scw_va != 0u) : (cw_va == 0u);
    if (use_sorted) {
        if (!scw_va || sentries <= 0 || !fast_guest_ok(scw_va, (uint32_t)sentries * 4u))
            return -2;
        if (!sparse && (!sval_va || !fast_guest_ok(sval_va, (uint32_t)sentries * 4u)))
            return -2;
        const uint32_t rev = vorbis_bitrev32(br->acc);
        const uint32_t *scw = (const uint32_t *)isaac_g(scw_va);
        uint32_t lo = 0u;
        int32_t hi = sentries;
        while (hi > 1) {
            uint32_t m = (uint32_t)hi >> 1;
            uint32_t mid = lo + m;
            if (scw[mid] <= rev) { lo = mid; hi -= (int32_t)m; }
            else { hi = (int32_t)m; }
        }
        const uint32_t table_n = sparse ? (uint32_t)sentries : entries;
        uint32_t idx = sparse ? lo : isaac_r32(sval_va + lo * 4u);
        if (idx >= table_n || !fast_guest_ok(cwlen_va + idx, 1u)) return -2;
        const int32_t clen = (int32_t)isaac_r8(cwlen_va + idx);
        if (br->valid_bits < clen) {
            br->valid_bits = 0;
            return -1;
        }
        br->acc >>= (unsigned)clen;
        br->valid_bits -= clen;
        return (int32_t)idx;
    }
    if (sparse || !cw_va || entries > 65536u
        || !fast_guest_ok(cw_va, entries * 4u) || !fast_guest_ok(cwlen_va, entries))
        return -2;
    const uint8_t *cwlen = (const uint8_t *)isaac_g(cwlen_va);
    const uint32_t *cw = (const uint32_t *)isaac_g(cw_va);
    for (uint32_t i = 0u; i < entries; ++i) {
        const uint8_t cl = cwlen[i];
        if (cl == 0xffu) continue;
        if ((br->acc & ((1u << cl) - 1u)) == cw[i]) {
            if (br->valid_bits < (int32_t)cl) {
                br->valid_bits = 0;
                return -1;
            }
            br->acc >>= cl;
            br->valid_bits -= (int32_t)cl;
            return (int32_t)i;
        }
    }
    isaac_w32(br->f_va + 0x74u, 0x15u);
    br->valid_bits = 0;
    return -1;
}

static inline int32_t vorbis_decode_raw(vorbis_br *br, uint32_t c_va) {
    vorbis_br_prep(br, 10);
    if (__builtin_expect(br->hit_slow_io, 0)) return -2;
    const int16_t *fast_huff = (const int16_t *)isaac_g(c_va + 0x24u);
    const int32_t z = fast_huff[br->acc & 0x3ffu];
    if (__builtin_expect(z >= 0, 1)) {
        const uint8_t *cwlen = (const uint8_t *)isaac_g(isaac_r32(c_va + 8u));
        const int32_t clen = (int32_t)cwlen[z];
        br->acc >>= (unsigned)clen;
        br->valid_bits -= clen;
        if (__builtin_expect(br->valid_bits < 0, 0)) {
            br->valid_bits = 0;
            return -1;
        }
        return z;
    }
    return vorbis_decode_scalar_slow(br, c_va);
}

static inline int32_t vorbis_decode_scalar(vorbis_br *br, uint32_t c_va) {
    int32_t z = vorbis_decode_raw(br, c_va);
    if (z < 0) return z;
    if (isaac_r8(c_va + 0x17u))
        z = (int32_t)isaac_r32(isaac_r32(c_va + 0x828u) + (uint32_t)z * 4u);
    return z;
}

/* Fast inner codebook_decode_deinterleave_repeat (ch=2) for decode_residue.
 * Assumes out0/out1 were freshly zeroed (+0.0f), buffers & codebook tables
 * were validated, and total_decode > 0. Returns 1 on complete, 0 on clean
 * EOF/error (sets f->error=0x15 if not end-of-packet), -1 on bail/slow_io. */
static inline __attribute__((always_inline)) int vorbis_symbol_loop(
        vorbis_br *br, uint32_t c_va, float *out0, float *out1,
        int32_t *c_inter_p, int32_t *p_inter_p, int32_t len, int32_t total_decode,
        int32_t dims, int seq_p, int32_t c_inter) {
    const uint32_t entries = isaac_r32(c_va + 4u);
    const uint32_t table_n = isaac_r8(c_va + 0x17u) ? isaac_r32(c_va + 0x82cu) : entries;
    const int16_t *fast_huff = (const int16_t *)isaac_g(c_va + 0x24u);
    const uint8_t *cwlen = (const uint8_t *)isaac_g(isaac_r32(c_va + 8u));
    const float *mult = (const float *)isaac_g(isaac_r32(c_va + 0x1cu));
    int32_t p_inter = *p_inter_p;

    while (total_decode > 0) {
        if (p_inter * 2 + c_inter + dims > len * 2) return -1;
        vorbis_br_prep(br, 10);
        if (__builtin_expect(br->hit_slow_io, 0)) return -1;
        int32_t z = fast_huff[br->acc & 0x3ffu];
        if (__builtin_expect(z >= 0, 1)) {
            if ((uint32_t)z >= table_n) return -1;
            const int32_t clen = (int32_t)cwlen[z];
            br->acc >>= (unsigned)clen & 31u;
            br->valid_bits -= clen;
            if (__builtin_expect(br->valid_bits < 0, 0)) {
                br->valid_bits = 0;
                if (br->bytes_in_seg != 0u || !br->last_seg)
                    isaac_w32(br->f_va + 0x74u, 0x15u);
                *c_inter_p = c_inter; *p_inter_p = p_inter;
                return 0;
            }
        } else {
            z = vorbis_decode_scalar_slow(br, c_va);
            if (z == -2) return -1;
            if (z < 0) {
                if (br->bytes_in_seg != 0u || !br->last_seg)
                    isaac_w32(br->f_va + 0x74u, 0x15u);
                *c_inter_p = c_inter; *p_inter_p = p_inter;
                return 0;
            }
            if ((uint32_t)z >= table_n) return -1;
        }
        const float *v = mult + (uint32_t)z * (uint32_t)dims;
        if (!seq_p) {
            if (c_inter == 0) {
                if (dims == 2) {
                    out0[p_inter] += v[0];
                    out1[p_inter] += v[1];
                    ++p_inter;
                } else if (dims == 4) {
                    out0[p_inter]     += v[0];
                    out1[p_inter]     += v[1];
                    out0[p_inter + 1] += v[2];
                    out1[p_inter + 1] += v[3];
                    p_inter += 2;
                } else if (dims == 8) {
#ifdef __wasm_simd128__
                    v128_t va = wasm_v128_load(v);
                    v128_t vb = wasm_v128_load(v + 4);
                    v128_t ve = wasm_i32x4_shuffle(va, vb, 0, 2, 4, 6);
                    v128_t vo = wasm_i32x4_shuffle(va, vb, 1, 3, 5, 7);
                    wasm_v128_store(out0 + p_inter, wasm_f32x4_add(wasm_v128_load(out0 + p_inter), ve));
                    wasm_v128_store(out1 + p_inter, wasm_f32x4_add(wasm_v128_load(out1 + p_inter), vo));
                    p_inter += 4;
#else
                    for (int32_t i = 0; i < 8; i += 2, ++p_inter) {
                        out0[p_inter] += v[i];
                        out1[p_inter] += v[i + 1];
                    }
#endif
                } else {
                    int32_t i = 0;
                    for (; i + 1 < dims; i += 2, ++p_inter) {
                        out0[p_inter] += v[i];
                        out1[p_inter] += v[i + 1];
                    }
                    if (i < dims) {
                        out0[p_inter] += v[i];
                        c_inter = 1;
                    }
                }
            } else {
                out1[p_inter] += v[0];
                c_inter = 0;
                ++p_inter;
                int32_t i = 1;
                for (; i + 1 < dims; i += 2, ++p_inter) {
                    out0[p_inter] += v[i];
                    out1[p_inter] += v[i + 1];
                }
                if (i < dims) {
                    out0[p_inter] += v[i];
                    c_inter = 1;
                }
            }
        } else {
            float last = 0.0f;
            for (int32_t i = 0; i < dims; ++i) {
                last += v[i];
                if (c_inter == 0) {
                    out0[p_inter] += last;
                    c_inter = 1;
                } else {
                    out1[p_inter] += last;
                    c_inter = 0;
                    ++p_inter;
                }
            }
        }
        total_decode -= dims;
    }
    *c_inter_p = c_inter;
    *p_inter_p = p_inter;
    return 1;
}

/* An even-sized book starting on the left stays on the left. Specialize
 * once per partition so the inlined loops have a constant channel, stride
 * and accumulation path. All four variants share the exact reader exits. */
static int vorbis_aa2580_fast_inner(vorbis_br *br, uint32_t c_va,
                                    float *out0, float *out1,
                                    int32_t *c_inter_p, int32_t *p_inter_p,
                                    int32_t len, int32_t total_decode) {
    if (isaac_r8(c_va + 0x15u) == 0u) {
        isaac_w32(br->f_va + 0x74u, 0x15u);
        return 0;
    }
    int32_t dims = (int32_t)isaac_r32(c_va);
    int seq = isaac_r8(c_va + 0x16u);
    int32_t ch = *c_inter_p;
    if (!seq && !ch) {
        switch (dims) {
        case 2: return vorbis_symbol_loop(br, c_va, out0, out1, c_inter_p, p_inter_p, len, total_decode, 2, 0, 0);
        case 4: return vorbis_symbol_loop(br, c_va, out0, out1, c_inter_p, p_inter_p, len, total_decode, 4, 0, 0);
        case 8: return vorbis_symbol_loop(br, c_va, out0, out1, c_inter_p, p_inter_p, len, total_decode, 8, 0, 0);
        }
    }
    return vorbis_symbol_loop(br, c_va, out0, out1, c_inter_p, p_inter_p, len, total_decode, dims, seq, ch);
}

static int vorbis_check_codebook(uint32_t c_va, int need_mult) {
    if (!fast_guest_ok(c_va, 0x830u)) return 0;
    const int32_t dims = (int32_t)isaac_r32(c_va);
    const uint32_t entries = isaac_r32(c_va + 4u);
    const uint32_t cwlen_va = isaac_r32(c_va + 8u);
    const uint8_t sparse = isaac_r8(c_va + 0x17u);
    const uint32_t cw_va = isaac_r32(c_va + 0x20u);
    const uint32_t scw_va = isaac_r32(c_va + 0x824u);
    const uint32_t sval_va = isaac_r32(c_va + 0x828u);
    const int32_t sent = (int32_t)isaac_r32(c_va + 0x82cu);
    if (sparse && (sent <= 0 || sent > 65536 || !sval_va || !fast_guest_ok(sval_va, (uint32_t)sent * 4u)))
        return 0;
    const uint32_t table_n = sparse ? (uint32_t)sent : entries;
    if (table_n == 0u || table_n > 65536u || !cwlen_va || !fast_guest_ok(cwlen_va, table_n))
        return 0;
    if (scw_va) {
        if (sent <= 0 || !fast_guest_ok(scw_va, (uint32_t)sent * 4u)) return 0;
        if (!sparse && (!sval_va || !fast_guest_ok(sval_va, (uint32_t)sent * 4u))) return 0;
    }
    if (cw_va && !fast_guest_ok(cw_va, entries * 4u))
        return 0;
    if (need_mult) {
        if (dims <= 0 || dims > 1024) return 0;
        const uint32_t mult_va = isaac_r32(c_va + 0x1cu);
        const uint64_t mb = (uint64_t)table_n * (uint64_t)(uint32_t)dims * 4ull;
        if (!mult_va || mb > 0x10000000ull || !fast_guest_ok(mult_va, (uint32_t)mb)) return 0;
    }
    return 1;
}

/* Preflight residue config + all referenced codebooks + classdata + bounds
 * without mutating guest state or reading bits. */
static int vorbis_residue_preflight(uint32_t f_va, int32_t n2, uint32_t rn) {
    if (n2 <= 0 || n2 > 8192 || rn >= 64u) return 0;
    if (isaac_r16(f_va + 0x11cu + rn * 2u) != 2u) return 0;
    const uint32_t rcfg_base = isaac_r32(f_va + 0x19cu);
    const uint32_t cb_base = isaac_r32(f_va + 0x8cu);
    if (!rcfg_base || !cb_base) return 0;
    const uint32_t r_va = rcfg_base + rn * 24u;
    if (!fast_guest_ok(r_va, 24u)) return 0;
    const uint32_t r_begin = isaac_r32(r_va);
    const uint32_t r_end = isaac_r32(r_va + 4u);
    const uint32_t part_size = isaac_r32(r_va + 8u);
    const uint32_t nclass = isaac_r8(r_va + 0xcu);
    const uint32_t classbook_idx = isaac_r8(r_va + 0xdu);
    const uint32_t classdata_va = isaac_r32(r_va + 0x10u);
    const uint32_t rbooks_va = isaac_r32(r_va + 0x14u);
    if (part_size == 0u || r_end < r_begin || nclass == 0u || !classdata_va || !rbooks_va)
        return 0;
    const uint32_t part_read = (r_end - r_begin) / part_size;
    if (part_read > 4096u) return 0;
    const uint32_t ab = isaac_r32(f_va + 0x60u);
    if (ab != 0u) {
        const int32_t so = (int32_t)isaac_r32(f_va + 0x68u);
        const int32_t to = (int32_t)isaac_r32(f_va + 0x6cu);
        const int32_t f_ch = (int32_t)isaac_r32(f_va + 4u);
        const int64_t need = ((int64_t)part_read * 4ll + 4ll) * (int64_t)f_ch;
        if ((int64_t)to - need < (int64_t)so) return 0;
    }
    const uint32_t classbook_va = cb_base + classbook_idx * 0x830u;
    if (!vorbis_check_codebook(classbook_va, 0)) return 0;
    const int32_t classwords = (int32_t)isaac_r32(classbook_va);
    const uint32_t cb_entries = isaac_r32(classbook_va + 4u);
    if (classwords <= 0 || classwords > 64 || cb_entries == 0u || cb_entries > 65536u) return 0;
    if (!fast_guest_ok(classdata_va, cb_entries * 4u)
        || !fast_guest_ok(rbooks_va, nclass * 16u))
        return 0;
    const uint32_t *classdata = (const uint32_t *)isaac_g(classdata_va);
    for (uint32_t e = 0u; e < cb_entries; ++e) {
        const uint32_t cd_va = classdata[e];
        if (!cd_va || !fast_guest_ok(cd_va, (uint32_t)classwords)) return 0;
        const uint8_t *cl = (const uint8_t *)isaac_g(cd_va);
        for (int32_t i = 0; i < classwords; ++i)
            if (cl[i] >= nclass) return 0;
    }
    const int16_t *rbooks = (const int16_t *)isaac_g(rbooks_va);
    uint32_t max_over = 0u;
    for (uint32_t c = 0u; c < nclass * 8u; ++c) {
        if (rbooks[c] >= 0) {
            const uint32_t bva = cb_base + (uint32_t)rbooks[c] * 0x830u;
            if (!vorbis_check_codebook(bva, 1)) return 0;
            const uint32_t d = isaac_r32(bva);
            const uint32_t rem = part_size % d;
            const uint32_t over = rem ? (d - rem) : 0u;
            if (over > max_over) max_over = over;
        }
    }
    /* Ensure no codeword write can ever overshoot n2 * 2 (avoids clamp path).
     * When part_size % dims == 0 (all standard Vorbis streams), max_over == 0. */
    const uint64_t max_pos = part_read
        ? ((uint64_t)r_begin + (uint64_t)part_read * (uint64_t)part_size + (uint64_t)max_over)
        : 0ull;
    if (max_pos > (uint64_t)(uint32_t)n2 * 2ull) return 0;
    return 1;
}

/* Internal decode_residue (0x00aa2850) for type==2, ch==2 on an active vorbis_br.
 * Assumes vorbis_residue_preflight(br->f_va, n2, rn) already passed. */
static int vorbis_decode_residue_br(vorbis_br *br, const uint32_t res_bufs[2],
                                    int32_t n2, uint32_t rn, const uint8_t dnd[2]) {
    const uint32_t rcfg_base = isaac_r32(br->f_va + 0x19cu);
    const uint32_t cb_base = isaac_r32(br->f_va + 0x8cu);
    const uint32_t r_va = rcfg_base + rn * 24u;
    const uint32_t r_begin = isaac_r32(r_va);
    const uint32_t r_end = isaac_r32(r_va + 4u);
    const uint32_t part_size = isaac_r32(r_va + 8u);
    const uint32_t classbook_idx = isaac_r8(r_va + 0xdu);
    const uint32_t classdata_va = isaac_r32(r_va + 0x10u);
    const uint32_t rbooks_va = isaac_r32(r_va + 0x14u);
    const uint32_t part_read = (r_end - r_begin) / part_size;
    const uint32_t classbook_va = cb_base + classbook_idx * 0x830u;
    const int32_t classwords = (int32_t)isaac_r32(classbook_va);
    const uint32_t cb_entries = isaac_r32(classbook_va + 4u);
    const uint32_t out_bytes = (uint32_t)n2 * 4u;
    if ((!dnd[0] && (!res_bufs[0] || !fast_guest_ok(res_bufs[0], out_bytes)))
        || (!dnd[1] && (!res_bufs[1] || !fast_guest_ok(res_bufs[1], out_bytes))))
        return 0;
    if (!dnd[0]) memset(isaac_g(res_bufs[0]), 0, out_bytes);
    if (!dnd[1]) memset(isaac_g(res_bufs[1]), 0, out_bytes);
    if (dnd[0] && dnd[1]) return 1;
    if (!res_bufs[0] || !res_bufs[1]
        || !fast_guest_ok(res_bufs[0], out_bytes) || !fast_guest_ok(res_bufs[1], out_bytes))
        return 0;

    float *out0 = (float *)isaac_g(res_bufs[0]);
    float *out1 = (float *)isaac_g(res_bufs[1]);
    const int16_t *rbooks = (const int16_t *)isaac_g(rbooks_va);
    const uint32_t *classdata = (const uint32_t *)isaac_g(classdata_va);
    const uint8_t *cls[4096];

    for (int32_t pass = 0; pass < 8; ++pass) {
        uint32_t pcount = 0u;
        uint32_t class_set = 0u;
        while (pcount < part_read) {
            uint32_t z = r_begin + pcount * part_size;
            int32_t c_inter = (int32_t)(z & 1u);
            int32_t p_inter = (int32_t)(z >> 1);
            if (pass == 0) {
                int32_t c = vorbis_decode_scalar(br, classbook_va);
                if (c == -2) return 0;
                if (c == -1) return 1; /* end of packet (0x00aa2a9c -> done) */
                if ((uint32_t)c >= cb_entries) return 0;
                cls[class_set] = (const uint8_t *)isaac_g(classdata[c]);
            }
            const uint8_t *cl = cls[class_set];
            for (int32_t i = 0; i < classwords && pcount < part_read; ++i, ++pcount) {
                const uint8_t q = cl[i];
                const int16_t b = rbooks[(uint32_t)q * 8u + (uint32_t)pass];
                if (b >= 0) {
                    int r = vorbis_aa2580_fast_inner(br, cb_base + (uint32_t)b * 0x830u,
                                                     out0, out1, &c_inter, &p_inter,
                                                     n2, (int32_t)part_size);
                    if (r < 0) return 0;
                    if (r == 0) return 1; /* end of packet / error */
                } else {
                    uint32_t z2 = r_begin + (pcount + 1u) * part_size;
                    c_inter = (int32_t)(z2 & 1u);
                    p_inter = (int32_t)(z2 >> 1);
                }
            }
            ++class_set;
        }
    }
    return 1;
}

/* Standalone decode_residue wrapper target (0x00aa2850):
 * ECX = f, EDX = residue_buffers, [esp+4..16] = (ch, n2, rn, do_not_decode), plain ret. */
int isaac_fast_vorbis_decode_residue(uint32_t f_va, uint32_t res_bufs_va, int32_t ch,
                                     int32_t n2, uint32_t rn, uint32_t dnd_va,
                                     isaac_cpu *cpu, isaac_vorbis_get8_fn refill_fn) {
    if (ch != 2 || !fast_guest_ok(res_bufs_va, 8u) || !fast_guest_ok(dnd_va, 2u)) return 0;
    vorbis_br br;
    if (!vorbis_br_load(&br, f_va, cpu, refill_fn)) return 0;
    if (!vorbis_residue_preflight(f_va, n2, rn)) return 0;
    if (!cpu) {
        uint32_t pkt_bytes = br.bytes_in_seg;
        int32_t ns = br.next_seg;
        int lseg = br.last_seg;
        while (!lseg) {
            if (ns < 0 || ns >= br.seg_count) return 0;
            uint8_t sl = isaac_r8(f_va + 0x470u + (uint32_t)ns);
            pkt_bytes += sl;
            if (sl < 255u) lseg = 1;
            ++ns;
        }
        if (br.stream == 0u && pkt_bytes > br.stream_rem) return 0;
    }
    uint32_t rbufs[2] = { isaac_r32(res_bufs_va), isaac_r32(res_bufs_va + 4u) };
    uint8_t dnd[2] = { isaac_r8(dnd_va), isaac_r8(dnd_va + 1u) };
    if (!vorbis_decode_residue_br(&br, rbufs, n2, rn, dnd)) return 0;
    vorbis_br_store(&br);
    return 1;
}

/* Full stereo vorbis_decode_packet_rest (0x00aa44d0):
 * ECX = f, EDX = len_out_va,
 * [esp+4..24] = (m_va, left_start, left_end, right_start, right_end, p_left_va),
 * plain ret -> EAX = 1 (or 0 on error).
 * Returns 1 if handled (with *eax_out set), 0 to decline to lifted (untouched
 * when cpu == NULL; only handles stereo type-2 residue packets). */
int isaac_fast_vorbis_decode_packet_rest(uint32_t f_va, uint32_t len_out_va, uint32_t m_va,
                                         int32_t left_start, int32_t left_end,
                                         int32_t right_start, int32_t right_end,
                                         uint32_t p_left_va, isaac_cpu *cpu,
                                         isaac_vorbis_get8_fn refill_fn, int32_t *eax_out) {
    (void)left_end;
    if (!fast_guest_ok(f_va, 0x59cu) || !fast_guest_ok(m_va, 2u)
        || !len_out_va || !fast_guest_ok(len_out_va, 4u))
        return 0;
    const int32_t channels = (int32_t)isaac_r32(f_va + 4u);
    if (channels != 2) return 0;
    const uint8_t blockflag = isaac_r8(m_va);
    const uint8_t mapping_idx = isaac_r8(m_va + 1u);
    if (blockflag > 1u) return 0;
    const int32_t n = (int32_t)isaac_r32(f_va + 0x78u + (uint32_t)blockflag * 4u);
    const int32_t n2 = n >> 1;
    if (n < 64 || n > 8192 || (n & (n - 1)) != 0) return 0;
    const uint32_t map_base = isaac_r32(f_va + 0x1a4u);
    if (!map_base) return 0;
    const uint32_t map_va = map_base + (uint32_t)mapping_idx * 40u;
    if (!fast_guest_ok(map_va, 40u)) return 0;
    const uint16_t coupling_steps = isaac_r16(map_va);
    const uint32_t chan_va = isaac_r32(map_va + 4u);
    const uint8_t submaps = isaac_r8(map_va + 8u);
    if (!chan_va || submaps == 0u || submaps > 15u) return 0;
    const uint32_t chan_cnt = (uint32_t)coupling_steps > 2u ? (uint32_t)coupling_steps : 2u;
    if (!fast_guest_ok(chan_va, chan_cnt * 3u)) return 0;
    /* Require single stereo submap with type-2 residue & type-1 floors (100% of stereo OGG). */
    if (submaps != 1u || isaac_r8(chan_va + 2u) != 0u || isaac_r8(chan_va + 5u) != 0u)
        return 0;
    const uint8_t fl_idx = isaac_r8(map_va + 9u);
    const uint8_t res_idx = isaac_r8(map_va + 0x18u);
    if (fl_idx >= 64u || res_idx >= 64u) return 0;
    if (isaac_r16(f_va + 0x94u + (uint32_t)fl_idx * 2u) == 0u) return 0;
    if (isaac_r16(f_va + 0x11cu + (uint32_t)res_idx * 2u) != 2u) return 0;
    const uint32_t fl_base = isaac_r32(f_va + 0x114u);
    const uint32_t cb_base = isaac_r32(f_va + 0x8cu);
    if (!fl_base || !cb_base) return 0;
    const uint32_t g_va = fl_base + (uint32_t)fl_idx * 0x63cu;
    if (!fast_guest_ok(g_va, 0x63cu)) return 0;
    const int32_t values = (int32_t)isaac_r32(g_va + 0x638u);
    const uint8_t fl_mult = isaac_r8(g_va + 0x634u);
    if (values < 2 || values > 250 || fl_mult == 0u || fl_mult > 4u) return 0;
    uint32_t ch_buf[2], fy_va[2];
    for (int c = 0; c < 2; ++c) {
        ch_buf[c] = isaac_r32(f_va + 0x330u + (uint32_t)c * 4u);
        fy_va[c]  = isaac_r32(f_va + 0x3f4u + (uint32_t)c * 4u);
        if (!ch_buf[c] || !fy_va[c]
            || !fast_guest_ok(fy_va[c], (uint32_t)values * 2u)
            || !isaac_fast_inverse_mdct_ok(ch_buf[c], (uint32_t)n, f_va, (uint32_t)blockflag))
            return 0;
    }
    if (isaac_r8(f_va + 0x571u) == 0u && isaac_r32(f_va + 0x594u) != 0u) {
        if (!p_left_va || !fast_guest_ok(p_left_va, 4u)) return 0;
    }
    /* Check coupling indices valid + preflight residue upfront before reading any bits. */
    for (uint32_t cs = 0u; cs < coupling_steps; ++cs) {
        if (isaac_r8(chan_va + cs * 3u) >= 2u || isaac_r8(chan_va + cs * 3u + 1u) >= 2u)
            return 0;
    }
    if (!vorbis_residue_preflight(f_va, n2, (uint32_t)res_idx)) return 0;
    /* Pre-check Floor1 books, Xlist ordering & denominators. */
    const uint8_t partitions = isaac_r8(g_va);
    if (partitions > 32u) return 0;
    const uint8_t *pclass_list = (const uint8_t *)isaac_g(g_va + 1u);
    const uint8_t *cdim_tbl    = (const uint8_t *)isaac_g(g_va + 0x21u);
    const uint8_t *cbits_tbl   = (const uint8_t *)isaac_g(g_va + 0x31u);
    const uint8_t *cmaster_tbl = (const uint8_t *)isaac_g(g_va + 0x41u);
    const int16_t *sbooks_tbl  = (const int16_t *)isaac_g(g_va + 0x52u);
    const uint16_t *Xlist      = (const uint16_t *)isaac_g(g_va + 0x152u);
    const uint8_t *order_tbl   = (const uint8_t *)isaac_g(g_va + 0x346u);
    const uint8_t *neighbors   = (const uint8_t *)isaac_g(g_va + 0x440u);
    int32_t total_floor_vals = 2;
    for (uint32_t j = 0u; j < partitions; ++j) {
        const uint8_t pc = pclass_list[j];
        if (pc >= 16u) return 0;
        total_floor_vals += (int32_t)cdim_tbl[pc];
        const uint8_t cb = cbits_tbl[pc];
        if (cb > 3u) return 0;
        if (cb != 0u && !vorbis_check_codebook(cb_base + (uint32_t)cmaster_tbl[pc] * 0x830u, 0))
            return 0;
        const uint32_t nsub = 1u << cb;
        for (uint32_t s = 0u; s < nsub; ++s) {
            int16_t bk = sbooks_tbl[(uint32_t)pc * 8u + s];
            if (bk >= 0 && !vorbis_check_codebook(cb_base + (uint32_t)bk * 0x830u, 0))
                return 0;
        }
    }
    if (total_floor_vals > values) return 0;
    for (int32_t j = 2; j < values; ++j) {
        uint8_t lo = neighbors[j * 2], hi = neighbors[j * 2 + 1];
        if ((int32_t)lo >= values || (int32_t)hi >= values || Xlist[hi] <= Xlist[lo])
            return 0;
    }
    {
        int32_t px = 0;
        for (int32_t k = 1; k < values; ++k) {
            uint8_t p = order_tbl[k];
            if ((int32_t)p >= values || (int32_t)Xlist[p] <= px || px >= n2) return 0;
            px = (int32_t)Xlist[p];
        }
    }

    vorbis_br br;
    if (!vorbis_br_load(&br, f_va, cpu, refill_fn)) return 0;
    /* In verify mode (cpu == NULL), require the entire remaining packet to sit
     * inside the current in-page segments + memory/file window so we never fail
     * mid-packet after mutating guest state. */
    if (!cpu) {
        uint32_t pkt_bytes = br.bytes_in_seg;
        int32_t ns = br.next_seg;
        int lseg = br.last_seg;
        while (!lseg) {
            if (ns < 0 || ns >= br.seg_count) return 0;
            uint8_t sl = isaac_r8(f_va + 0x470u + (uint32_t)ns);
            pkt_bytes += sl;
            if (sl < 255u) lseg = 1;
            ++ns;
        }
        if (br.stream == 0u && pkt_bytes > br.stream_rem) return 0;
    }

    /* Stage 1: Floor1 decode for both channels. */
    const int32_t range = (int32_t)isaac_r32(0x00ba8c3cu + (uint32_t)fl_mult * 4u);
    const int32_t rbits = imdct_ilog(range) - 1;
    int zero_ch[2] = { 0, 0 };
    int really_zero_ch[2] = { 0, 0 };
    for (int c = 0; c < 2; ++c) {
        if (vorbis_br_get_bits(&br, 1) == 0u) {
            zero_ch[c] = 1;
            continue;
        }
        int16_t *fy = (int16_t *)isaac_g(fy_va[c]);
        fy[0] = (int16_t)vorbis_br_get_bits(&br, rbits);
        fy[1] = (int16_t)vorbis_br_get_bits(&br, rbits);
        int32_t offset = 2;
        for (uint32_t j = 0u; j < partitions; ++j) {
            const uint8_t pc = pclass_list[j];
            const uint8_t cdim = cdim_tbl[pc];
            const uint8_t cbits = cbits_tbl[pc];
            const int32_t csub = (1 << cbits) - 1;
            int32_t cval = 0;
            if (cbits != 0u) {
                cval = vorbis_decode_scalar(&br, cb_base + (uint32_t)cmaster_tbl[pc] * 0x830u);
                if (cval == -2) return 0;
            }
            for (uint32_t k = 0u; k < cdim; ++k) {
                const int16_t bk = sbooks_tbl[(uint32_t)pc * 8u + (uint32_t)(cval & csub)];
                cval >>= cbits;
                if (bk >= 0) {
                    int32_t v = vorbis_decode_scalar(&br, cb_base + (uint32_t)bk * 0x830u);
                    if (v == -2) return 0;
                    fy[offset++] = (int16_t)v;
                } else {
                    fy[offset++] = 0;
                }
            }
        }
        if (br.valid_bits == -1) {
            zero_ch[c] = 1;
            continue;
        }
        uint8_t step2[256];
        step2[0] = 1u;
        step2[1] = 1u;
        for (int32_t j = 2; j < values; ++j) {
            const uint8_t lo = neighbors[j * 2];
            const uint8_t hi = neighbors[j * 2 + 1];
            const int32_t y0 = (int32_t)fy[lo], y1 = (int32_t)fy[hi];
            const int32_t x0 = (int32_t)Xlist[lo], x1 = (int32_t)Xlist[hi], x = (int32_t)Xlist[j];
            const int32_t dy = y1 - y0;
            const int32_t ady = dy < 0 ? -dy : dy;
            const int32_t off = (ady * (x - x0)) / (x1 - x0);
            const int32_t pred = dy < 0 ? (y0 - off) : (y0 + off);
            const int32_t val = (int32_t)fy[j];
            const int32_t highroom = range - pred;
            const int32_t room = highroom < pred ? highroom : pred;
            if (val != 0) {
                step2[lo] = 1u;
                step2[hi] = 1u;
                step2[j] = 1u;
                if (val >= room * 2) {
                    fy[j] = (highroom > pred) ? (int16_t)val : (int16_t)(pred - val + highroom - 1);
                } else {
                    fy[j] = (val & 1) ? (int16_t)(pred - ((val + 1) >> 1)) : (int16_t)(pred + (val >> 1));
                }
            } else {
                step2[j] = 0u;
                fy[j] = (int16_t)pred;
            }
        }
        for (int32_t j = 0; j < values; ++j) {
            if (!step2[j]) fy[j] = (int16_t)-1;
        }
    }
    really_zero_ch[0] = zero_ch[0];
    really_zero_ch[1] = zero_ch[1];
    for (uint32_t cs = 0u; cs < coupling_steps; ++cs) {
        const uint8_t mag = isaac_r8(chan_va + cs * 3u);
        const uint8_t ang = isaac_r8(chan_va + cs * 3u + 1u);
        if (!zero_ch[mag] || !zero_ch[ang]) {
            zero_ch[mag] = 0;
            zero_ch[ang] = 0;
        }
    }

    /* Stage 2: Residue decode (stereo type-2). */
    const uint32_t rbufs[2] = { ch_buf[0], ch_buf[1] };
    const uint8_t dnd[2] = { (uint8_t)zero_ch[0], (uint8_t)zero_ch[1] };
    if (!vorbis_decode_residue_br(&br, rbufs, n2, (uint32_t)res_idx, dnd)) {
        /* Only fails on invalid/unsupported stream; in mode 1 commit nothing if early. */
        return 0;
    }

    /* Stage 3: Inverse channel coupling (SIMD128 exact match to 0x00aa4c7d..0x00aa4d2a). */
    for (int32_t cs = (int32_t)coupling_steps - 1; cs >= 0; --cs) {
        float *mag = (float *)isaac_g(ch_buf[isaac_r8(chan_va + (uint32_t)cs * 3u)]);
        float *ang = (float *)isaac_g(ch_buf[isaac_r8(chan_va + (uint32_t)cs * 3u + 1u)]);
        int32_t j = 0;
#ifdef __wasm_simd128__
        const v128_t vzero = wasm_f32x4_const_splat(0.0f);
        for (; j + 4 <= n2; j += 4) {
            v128_t m = wasm_v128_load(mag + j);
            v128_t a = wasm_v128_load(ang + j);
            v128_t m_gt = wasm_f32x4_gt(m, vzero);
            v128_t a_gt = wasm_f32x4_gt(a, vzero);
            v128_t mp = wasm_f32x4_add(m, a);
            v128_t mm = wasm_f32x4_sub(m, a);
            v128_t nm = wasm_v128_bitselect(m, wasm_v128_bitselect(mp, mm, m_gt), a_gt);
            v128_t na = wasm_v128_bitselect(wasm_v128_bitselect(mm, mp, m_gt), m, a_gt);
            wasm_v128_store(mag + j, nm);
            wasm_v128_store(ang + j, na);
        }
#endif
        for (; j < n2; ++j) {
            float m = mag[j], a = ang[j];
            if (m > 0.0f) {
                if (a > 0.0f) { ang[j] = m - a; }
                else { ang[j] = m; mag[j] = m + a; }
            } else {
                if (a > 0.0f) { ang[j] = m + a; }
                else { ang[j] = m; mag[j] = m - a; }
            }
        }
    }

    /* Stage 4: Compute Floor1 + Inverse MDCT for each channel. */
    for (int c = 0; c < 2; ++c) {
        if (really_zero_ch[c]) {
            memset(isaac_g(ch_buf[c]), 0, (size_t)n2 * 4u);
        } else {
            int32_t dummy = 0;
            if (!isaac_fast_vorbis_compute_floor1(f_va, map_va, c, n, ch_buf[c], fy_va[c], &dummy))
                return 0;
        }
    }
    for (int c = 0; c < 2; ++c)
        isaac_fast_inverse_mdct(ch_buf[c], (uint32_t)n, f_va, (uint32_t)blockflag);

    /* Stage 5: Flush packet + sample location bookkeeping (0x00aa4dc4..0x00aa4f0b). */
    vorbis_br_flush_packet(&br);
    vorbis_br_store(&br);

    if (isaac_r8(f_va + 0x571u) != 0u) {
        isaac_w32(f_va + 0x438u, 1u);
        isaac_w32(f_va + 0x434u, (uint32_t)(-n2));
        *(uint8_t *)isaac_g(f_va + 0x571u) = 0u;
        isaac_w32(f_va + 0x594u, (uint32_t)(n - right_end));
    } else {
        int32_t disc = (int32_t)isaac_r32(f_va + 0x594u);
        if (disc != 0) {
            left_start += disc;
            isaac_w32(p_left_va, (uint32_t)left_start);
            isaac_w32(f_va + 0x594u, 0u);
        }
    }
    if (isaac_r32(f_va + 0x57cu) == isaac_r32(f_va + 0x58cu)) {
        if (isaac_r32(f_va + 0x438u) != 0u && (isaac_r8(f_va + 0x56fu) & 4u) != 0u) {
            uint32_t cur_end = isaac_r32(f_va + 0x590u) - (uint32_t)n + (uint32_t)right_end;
            uint32_t cur_loc = isaac_r32(f_va + 0x434u);
            if (cur_end < cur_loc + (uint32_t)right_end) {
                uint32_t lv = (cur_end >= cur_loc) ? (cur_end - cur_loc) : 0u;
                lv += (uint32_t)left_start;
                isaac_w32(len_out_va, lv);
                isaac_w32(f_va + 0x434u, cur_loc + lv);
                *eax_out = 1;
                return 1;
            }
        }
        isaac_w32(f_va + 0x434u, isaac_r32(f_va + 0x590u) - (uint32_t)n2 + (uint32_t)left_start);
        isaac_w32(f_va + 0x438u, 1u);
    }
    if (isaac_r32(f_va + 0x438u) != 0u)
        isaac_w32(f_va + 0x434u, isaac_r32(f_va + 0x434u) + (uint32_t)(right_start - left_start));
    isaac_w32(len_out_va, (uint32_t)right_end);
    *eax_out = 1;
    return 1;
}

/* ---- Verify-mode snapshots for decode_residue (0x00aa2850) & packet_rest (0x00aa44d0) ---- */

typedef struct {
    uint32_t f_va, out0_va, out1_va, out_bytes;
    uint32_t stream, file_va, file_pos, file_spos;
    uint32_t next_seg, last_seg, last_seg_which, acc, valid_bits, total_bytes, eof_flag, err_code;
    uint8_t  bytes_in_seg;
    uint8_t  buf[]; /* out0 + out1 */
} vorbis_res_snap;

void *isaac_fast_vorbis_res_snap(uint32_t f_va, uint32_t out0_va, uint32_t out1_va, int32_t n2) {
    if (!f_va || n2 <= 0 || n2 > 8192 || !fast_guest_ok(f_va, 0x59cu)) return NULL;
    const uint32_t ob = (uint32_t)n2 * 4u;
    if ((out0_va && !fast_guest_ok(out0_va, ob)) || (out1_va && !fast_guest_ok(out1_va, ob)))
        return NULL;
    vorbis_res_snap *sn = (vorbis_res_snap *)malloc(sizeof *sn + (size_t)ob * 2u);
    if (!sn) return NULL;
    sn->f_va = f_va; sn->out0_va = out0_va; sn->out1_va = out1_va; sn->out_bytes = ob;
    sn->stream = isaac_r32(f_va + 0x20u);
    sn->file_va = 0u; sn->file_pos = 0u; sn->file_spos = 0u;
    if (sn->stream == 0u) {
        const uint32_t fv = isaac_r32(f_va + 0x14u);
        if (fv && fast_guest_ok(fv, 0xc29u)) {
            sn->file_va = fv;
            sn->file_pos = isaac_r32(fv + 0xc1cu);
            sn->file_spos = isaac_r32(fv + 0x18u);
        }
    }
    sn->bytes_in_seg   = isaac_r8(f_va + 0x570u);
    sn->next_seg       = isaac_r32(f_va + 0x574u);
    sn->last_seg       = isaac_r32(f_va + 0x578u);
    sn->last_seg_which = isaac_r32(f_va + 0x57cu);
    sn->acc            = isaac_r32(f_va + 0x580u);
    sn->valid_bits     = isaac_r32(f_va + 0x584u);
    sn->total_bytes    = isaac_r32(f_va + 0x588u);
    sn->eof_flag       = isaac_r32(f_va + 0x70u);
    sn->err_code       = isaac_r32(f_va + 0x74u);
    if (out0_va) memcpy(sn->buf, isaac_g(out0_va), ob);
    if (out1_va) memcpy(sn->buf + ob, isaac_g(out1_va), ob);
    return sn;
}

void isaac_fast_vorbis_res_restore(const void *vp) {
    const vorbis_res_snap *sn = (const vorbis_res_snap *)vp;
    if (!sn) return;
    isaac_w32(sn->f_va + 0x20u, sn->stream);
    if (sn->file_va) {
        isaac_w32(sn->file_va + 0xc1cu, sn->file_pos);
        isaac_w32(sn->file_va + 0x18u, sn->file_spos);
    }
    *(uint8_t *)isaac_g(sn->f_va + 0x570u) = sn->bytes_in_seg;
    isaac_w32(sn->f_va + 0x574u, sn->next_seg);
    isaac_w32(sn->f_va + 0x578u, sn->last_seg);
    isaac_w32(sn->f_va + 0x57cu, sn->last_seg_which);
    isaac_w32(sn->f_va + 0x580u, sn->acc);
    isaac_w32(sn->f_va + 0x584u, sn->valid_bits);
    isaac_w32(sn->f_va + 0x588u, sn->total_bytes);
    isaac_w32(sn->f_va + 0x70u, sn->eof_flag);
    isaac_w32(sn->f_va + 0x74u, sn->err_code);
    if (sn->out0_va) memcpy(isaac_g(sn->out0_va), sn->buf, sn->out_bytes);
    if (sn->out1_va) memcpy(isaac_g(sn->out1_va), sn->buf + sn->out_bytes, sn->out_bytes);
}

int isaac_fast_vorbis_res_equal(const void *vp) {
    const vorbis_res_snap *sn = (const vorbis_res_snap *)vp;
    if (!sn) return 0;
    return isaac_r32(sn->f_va + 0x20u) == sn->stream
        && (!sn->file_va || (isaac_r32(sn->file_va + 0xc1cu) == sn->file_pos
                             && isaac_r32(sn->file_va + 0x18u) == sn->file_spos))
        && isaac_r8(sn->f_va + 0x570u) == sn->bytes_in_seg
        && isaac_r32(sn->f_va + 0x574u) == sn->next_seg
        && isaac_r32(sn->f_va + 0x578u) == sn->last_seg
        && isaac_r32(sn->f_va + 0x57cu) == sn->last_seg_which
        && isaac_r32(sn->f_va + 0x580u) == sn->acc
        && isaac_r32(sn->f_va + 0x584u) == sn->valid_bits
        && isaac_r32(sn->f_va + 0x588u) == sn->total_bytes
        && isaac_r32(sn->f_va + 0x70u) == sn->eof_flag
        && isaac_r32(sn->f_va + 0x74u) == sn->err_code
        && (!sn->out0_va || memcmp(isaac_g(sn->out0_va), sn->buf, sn->out_bytes) == 0)
        && (!sn->out1_va || memcmp(isaac_g(sn->out1_va), sn->buf + sn->out_bytes, sn->out_bytes) == 0);
}

typedef struct {
    uint32_t f_va, len_out_va, p_left_va;
    uint32_t ch0_va, ch1_va, ch_bytes;
    uint32_t fy0_va, fy1_va, fy_bytes;
    uint32_t len_out_val, p_left_val;
    uint32_t stream, file_va, file_pos, file_spos;
    uint32_t cur_loc, cur_loc_valid, discard_def;
    uint32_t next_seg, last_seg, last_seg_which, acc, valid_bits, total_bytes, eof_flag, err_code;
    uint8_t  bytes_in_seg, first_decode;
    uint8_t  buf[]; /* ch0 + ch1 + fy0 + fy1 */
} vorbis_pkt_snap;

void *isaac_fast_vorbis_pkt_snap(uint32_t f_va, uint32_t len_out_va, uint32_t p_left_va,
                                 uint32_t m_va) {
    if (!f_va || !len_out_va || !m_va || !fast_guest_ok(f_va, 0x59cu)
        || !fast_guest_ok(m_va, 2u) || !fast_guest_ok(len_out_va, 4u))
        return NULL;
    if (isaac_r32(f_va + 4u) != 2u) return NULL;
    const uint8_t bf = isaac_r8(m_va);
    if (bf > 1u) return NULL;
    const uint32_t n = isaac_r32(f_va + 0x78u + (uint32_t)bf * 4u);
    if (n < 64u || n > 8192u) return NULL;
    const uint32_t cb = n * 4u;
    const uint32_t ch0 = isaac_r32(f_va + 0x330u), ch1 = isaac_r32(f_va + 0x334u);
    const uint32_t fy0 = isaac_r32(f_va + 0x3f4u), fy1 = isaac_r32(f_va + 0x3f8u);
    const uint32_t fb = 250u * 2u;
    if (!ch0 || !ch1 || !fy0 || !fy1
        || !fast_guest_ok(ch0, cb) || !fast_guest_ok(ch1, cb)
        || !fast_guest_ok(fy0, fb) || !fast_guest_ok(fy1, fb))
        return NULL;
    vorbis_pkt_snap *sn = (vorbis_pkt_snap *)malloc(sizeof *sn + (size_t)cb * 2u + (size_t)fb * 2u);
    if (!sn) return NULL;
    sn->f_va = f_va; sn->len_out_va = len_out_va;
    sn->p_left_va = (p_left_va && fast_guest_ok(p_left_va, 4u)) ? p_left_va : 0u;
    sn->ch0_va = ch0; sn->ch1_va = ch1; sn->ch_bytes = cb;
    sn->fy0_va = fy0; sn->fy1_va = fy1; sn->fy_bytes = fb;
    sn->len_out_val = isaac_r32(len_out_va);
    sn->p_left_val = sn->p_left_va ? isaac_r32(sn->p_left_va) : 0u;
    sn->stream = isaac_r32(f_va + 0x20u);
    sn->file_va = 0u; sn->file_pos = 0u; sn->file_spos = 0u;
    if (sn->stream == 0u) {
        const uint32_t fv = isaac_r32(f_va + 0x14u);
        if (fv && fast_guest_ok(fv, 0xc29u)) {
            sn->file_va = fv;
            sn->file_pos = isaac_r32(fv + 0xc1cu);
            sn->file_spos = isaac_r32(fv + 0x18u);
        }
    }
    sn->cur_loc        = isaac_r32(f_va + 0x434u);
    sn->cur_loc_valid  = isaac_r32(f_va + 0x438u);
    sn->discard_def    = isaac_r32(f_va + 0x594u);
    sn->bytes_in_seg   = isaac_r8(f_va + 0x570u);
    sn->first_decode   = isaac_r8(f_va + 0x571u);
    sn->next_seg       = isaac_r32(f_va + 0x574u);
    sn->last_seg       = isaac_r32(f_va + 0x578u);
    sn->last_seg_which = isaac_r32(f_va + 0x57cu);
    sn->acc            = isaac_r32(f_va + 0x580u);
    sn->valid_bits     = isaac_r32(f_va + 0x584u);
    sn->total_bytes    = isaac_r32(f_va + 0x588u);
    sn->eof_flag       = isaac_r32(f_va + 0x70u);
    sn->err_code       = isaac_r32(f_va + 0x74u);
    memcpy(sn->buf, isaac_g(ch0), cb);
    memcpy(sn->buf + cb, isaac_g(ch1), cb);
    memcpy(sn->buf + cb * 2u, isaac_g(fy0), fb);
    memcpy(sn->buf + cb * 2u + fb, isaac_g(fy1), fb);
    return sn;
}

void isaac_fast_vorbis_pkt_restore(const void *vp) {
    const vorbis_pkt_snap *sn = (const vorbis_pkt_snap *)vp;
    if (!sn) return;
    isaac_w32(sn->len_out_va, sn->len_out_val);
    if (sn->p_left_va) isaac_w32(sn->p_left_va, sn->p_left_val);
    isaac_w32(sn->f_va + 0x20u, sn->stream);
    if (sn->file_va) {
        isaac_w32(sn->file_va + 0xc1cu, sn->file_pos);
        isaac_w32(sn->file_va + 0x18u, sn->file_spos);
    }
    isaac_w32(sn->f_va + 0x434u, sn->cur_loc);
    isaac_w32(sn->f_va + 0x438u, sn->cur_loc_valid);
    isaac_w32(sn->f_va + 0x594u, sn->discard_def);
    *(uint8_t *)isaac_g(sn->f_va + 0x570u) = sn->bytes_in_seg;
    *(uint8_t *)isaac_g(sn->f_va + 0x571u) = sn->first_decode;
    isaac_w32(sn->f_va + 0x574u, sn->next_seg);
    isaac_w32(sn->f_va + 0x578u, sn->last_seg);
    isaac_w32(sn->f_va + 0x57cu, sn->last_seg_which);
    isaac_w32(sn->f_va + 0x580u, sn->acc);
    isaac_w32(sn->f_va + 0x584u, sn->valid_bits);
    isaac_w32(sn->f_va + 0x588u, sn->total_bytes);
    isaac_w32(sn->f_va + 0x70u, sn->eof_flag);
    isaac_w32(sn->f_va + 0x74u, sn->err_code);
    memcpy(isaac_g(sn->ch0_va), sn->buf, sn->ch_bytes);
    memcpy(isaac_g(sn->ch1_va), sn->buf + sn->ch_bytes, sn->ch_bytes);
    memcpy(isaac_g(sn->fy0_va), sn->buf + sn->ch_bytes * 2u, sn->fy_bytes);
    memcpy(isaac_g(sn->fy1_va), sn->buf + sn->ch_bytes * 2u + sn->fy_bytes, sn->fy_bytes);
}

int isaac_fast_vorbis_pkt_equal(const void *vp) {
    const vorbis_pkt_snap *sn = (const vorbis_pkt_snap *)vp;
    if (!sn) return 0;
    return isaac_r32(sn->len_out_va) == sn->len_out_val
        && (!sn->p_left_va || isaac_r32(sn->p_left_va) == sn->p_left_val)
        && isaac_r32(sn->f_va + 0x20u) == sn->stream
        && (!sn->file_va || (isaac_r32(sn->file_va + 0xc1cu) == sn->file_pos
                             && isaac_r32(sn->file_va + 0x18u) == sn->file_spos))
        && isaac_r32(sn->f_va + 0x434u) == sn->cur_loc
        && isaac_r32(sn->f_va + 0x438u) == sn->cur_loc_valid
        && isaac_r32(sn->f_va + 0x594u) == sn->discard_def
        && isaac_r8(sn->f_va + 0x570u) == sn->bytes_in_seg
        && isaac_r8(sn->f_va + 0x571u) == sn->first_decode
        && isaac_r32(sn->f_va + 0x574u) == sn->next_seg
        && isaac_r32(sn->f_va + 0x578u) == sn->last_seg
        && isaac_r32(sn->f_va + 0x57cu) == sn->last_seg_which
        && isaac_r32(sn->f_va + 0x580u) == sn->acc
        && isaac_r32(sn->f_va + 0x584u) == sn->valid_bits
        && isaac_r32(sn->f_va + 0x588u) == sn->total_bytes
        && isaac_r32(sn->f_va + 0x70u) == sn->eof_flag
        && isaac_r32(sn->f_va + 0x74u) == sn->err_code
        && memcmp(isaac_g(sn->ch0_va), sn->buf, sn->ch_bytes) == 0
        && memcmp(isaac_g(sn->ch1_va), sn->buf + sn->ch_bytes, sn->ch_bytes) == 0;
}
