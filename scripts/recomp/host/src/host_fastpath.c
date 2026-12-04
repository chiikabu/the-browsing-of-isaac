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
void isaac_fast_imdct_r_loop(uint32_t lim, uint32_t e_va, uint32_t d0, uint32_t k_off,
                             uint32_t a_va, uint32_t k1) {
    int n = (int)lim >> 2;
    float *e2 = (float *)isaac_g(e_va + (d0 + k_off) * 4u);   /* pfVar4: e2 = e + d0 + k_off */
    float *e0 = e2 - (int)k_off - 2;                            /* pfVar3: e0[2] is the source's e0[-0] */
    const float *A = (const float *)isaac_g(a_va);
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
    isaac_fast_imdct_r_loop((uint32_t)lim, isaac_va((void *)e), (uint32_t)i_off, (uint32_t)k_off,
                            isaac_va((void *)A), (uint32_t)k1);
}

static void imdct_s_loop(int cnt, float *e, int i_off, int k_off, const float *A, int k1, int k0) {
    const float A0 = A[0], A1 = A[1], A2 = A[k1], A3 = A[k1 + 1],
                A4 = A[k1 * 2], A5 = A[k1 * 2 + 1], A6 = A[k1 * 3], A7 = A[k1 * 3 + 1];
    float *e2 = e + i_off + k_off;
    float *e0 = e2 - k_off - 2;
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
    if (!isaac_is_guest_va(f_va) || !isaac_is_guest_va(f_va + 0x460u + bt * 4u + 3u)) return 0;
    n2 = n >> 1; n4 = n >> 2; n8 = n >> 3;
    {   /* alloc_buffer installed: the scratch is guest memory at temp_offset - n2*4 */
        uint32_t ab = *(const uint32_t *)isaac_g(f_va + 0x60u);
        if (ab) {
            int32_t so = *(const int32_t *)isaac_g(f_va + 0x68u), to = *(const int32_t *)isaac_g(f_va + 0x6cu);
            int32_t off = to - (int32_t)(n2 * 4u);
            if (off < so) return 0;                                       /* the original would crash here */
            if (!isaac_is_guest_va(ab + (uint32_t)off) || !isaac_is_guest_va(ab + (uint32_t)off + n2 * 4u - 1u)) return 0;
        }
    }
    a = *(const uint32_t *)isaac_g(f_va + 0x43cu + bt * 4u);
    b = *(const uint32_t *)isaac_g(f_va + 0x444u + bt * 4u);
    c = *(const uint32_t *)isaac_g(f_va + 0x44cu + bt * 4u);
    br = *(const uint32_t *)isaac_g(f_va + 0x45cu + bt * 4u);
    if (!buf_va || !a || !b || !c || !br) return 0;
    if (!isaac_is_guest_va(buf_va) || !isaac_is_guest_va(buf_va + n * 4u - 1u)) return 0;
    if (!isaac_is_guest_va(a) || !isaac_is_guest_va(a + n2 * 4u - 1u)) return 0;
    if (!isaac_is_guest_va(b) || !isaac_is_guest_va(b + n2 * 4u - 1u)) return 0;
    if (!isaac_is_guest_va(c) || !isaac_is_guest_va(c + n4 * 4u - 1u)) return 0;
    if (!isaac_is_guest_va(br) || !isaac_is_guest_va(br + n8 * 2u - 1u)) return 0;
    return 1;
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
    }
    /* step 2: back into the buffer, the paper's w -> u */
    {
        const float *AA = A + n2 - 8;
        if (A <= AA) {
            const float *e0 = buf2 + n4 + 2;
            const float *e1 = buf2 + 2;
            float *d0 = buffer + n4;
            float *d1 = buffer + 1;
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
    if (n <= 0) return 0;
    isaac_fast_imdct_r_loop_range(lim, e_va, d0, k_off, lo, len);
    if (!*len || !isaac_is_guest_va(*lo) || !isaac_is_guest_va(*lo + *len - 1u)) return 0;
    if (!isaac_is_guest_va(a_va) || !isaac_is_guest_va(a_va + ((uint32_t)(4 * n - 1) * k1 + 1u) * 4u)) return 0;
    return 1;
}

/* png_read_filter_row: libpng 1.6's png_row_info at row_info_va
 *   +0 width, +4 rowbytes, +8 color_type, +9 bit_depth, +0xa channels,
 *   +0xb pixel_depth.  row/prev point at the first byte after the filter
 * byte, as libpng passes them; filter 0..4 per the PNG spec. */
void isaac_fast_unfilter(uint32_t row_info_va, uint32_t row_va, uint32_t prev_va,
                         uint32_t filter) {
    uint32_t rowbytes = isaac_r32(row_info_va + 4u);
    uint32_t bpp = (uint32_t)(*(const uint8_t *)isaac_g(row_info_va + 0xbu) + 7u) >> 3;
    if (!rowbytes || !isaac_is_guest_va(row_va + rowbytes - 1u)) return;
    uint8_t *row = (uint8_t *)isaac_g(row_va);
    const uint8_t *prev = (prev_va && isaac_is_guest_va(prev_va + rowbytes - 1u))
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
    if (len && !isaac_is_guest_va(buf_va + len - 1u)) return adler;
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
    if (!count || !isaac_is_guest_va(pixels_va + count * 4u - 1u) ||
        !isaac_is_guest_va(table_va + 0xffffu)) return;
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
    if (!isaac_is_guest_va(va + len - 1u)) return 1;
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
#define FP_CENSUS_MAX 32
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
    if (!len) return isaac_is_guest_va(va);
    return va + len >= va && isaac_is_guest_va(va + len - 1u);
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
int isaac_fast_mutex_std(uint32_t mutex) {
    if (!isaac_fast_mutex_free(mutex)) return 0;
    uint32_t vt = isaac_r32(mutex);
    if (!isaac_is_guest_va(vt) || !isaac_fast_guest_range(vt, 0x14u)) return 0;
    return isaac_r32(vt + 0xcu) == 0x00a157f0u && isaac_r32(vt + 0x10u) == 0x00a159a0u;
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
    if (!isaac_is_guest_va(init_va) || !isaac_is_guest_va(init_va + 0x13u)) return 0;
    n = isaac_r32(init_va);
    trig = isaac_r32(init_va + 0x08u);
    bitrev = isaac_r32(init_va + 0x0cu);
    /* n is a Vorbis blocksize: a power of two, 64..8192 */
    if (n < 64u || n > 8192u || (n & (n - 1u)) != 0u) goto bad;
    half = n >> 1;
    entries = n >> 2;                       /* bitrev holds n/4 ints */
    if (!isaac_is_guest_va(x_va) || !isaac_is_guest_va(x_va + n * 4u - 1u)) goto bad;
    if (!isaac_is_guest_va(trig) || !isaac_is_guest_va(trig + n * 4u - 1u)) goto bad;
    if (!isaac_is_guest_va(bitrev) || !isaac_is_guest_va(bitrev + entries * 4u - 1u)) goto bad;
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
    if (!isaac_is_guest_va(self_va) || !isaac_is_guest_va(self_va + 111u)) return 0;
    if (!isaac_is_guest_va(src_va) || !isaac_is_guest_va(src_va + 111u)) return 0;
    return 1;
}

void isaac_fast_quad_copy(uint32_t self_va, uint32_t src_va) {
    memcpy(isaac_g(self_va), isaac_g(src_va), 112u);
}

/* 0x004071c0, the 44-byte copy the per-layer sprite draw and the per-entity
 * render both call. thiscall, source on the stack, ret 4, EAX = this.
 * Two movups, one movq, one dword: 16+16+8+4. Nothing else is touched. */
int isaac_fast_copy44_ok(uint32_t self_va, uint32_t src_va) {
    if (!isaac_is_guest_va(self_va) || !isaac_is_guest_va(self_va + 43u)) return 0;
    if (!isaac_is_guest_va(src_va) || !isaac_is_guest_va(src_va + 43u)) return 0;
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
    if (!isaac_is_guest_va(self_va) || !isaac_is_guest_va(self_va + 35u)) return 0;
    if (!isaac_is_guest_va(src_va) || !isaac_is_guest_va(src_va + 35u)) return 0;
    return 1;
}

void isaac_fast_copy36(uint32_t self_va, uint32_t src_va) {
    memcpy(isaac_g(self_va), isaac_g(src_va), 36u);
}

/* 0x00a14c00: only the unchanged-value exit. The PE's 0x00a15040 lookup
 * compares each name BEFORE testing slot+4 == 1, and returns the first active
 * match. Names, vectors and objects can move or change: no pointer-key cache.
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
static int uniform_frame(const CpuState *s, UniformFrame *f) {
    if (s->ESP < 0x1080u || !isaac_fast_guest_range(s->ESP, 20u)
        || s->FS_OFFSET < 0x1000u || !isaac_fast_guest_range(s->FS_OFFSET, 4u))
        return 0;
    f->lo = ((s->ESP - 12u) & ~7u) - 0x64u;
    f->hi = s->ESP;
    f->seh = s->FS_OFFSET;
    return !(f->seh < s->ESP + 20u && f->seh + 4u > f->lo)
        && !(f->seh < 0x00bf93b8u && f->seh + 4u > 0x00bf93b4u)
        && !(f->lo < 0x00bf93b8u && f->hi > 0x00bf93b4u);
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
    uint32_t end = ISAAC_GUEST_LIMIT_VA;
    if (va < f->lo && f->lo < end) end = f->lo;
    if (va < f->seh && f->seh < end) end = f->seh;
    return end - va;
}

static int uniform_name_equal(uint32_t a, uint32_t an, uint32_t b,
                              const UniformFrame *f) {
    uint32_t bn = uniform_string_room(b, f);
    uint32_t n = an < bn ? an : bn;
    const uint8_t *ap = isaac_g(a), *bp = isaac_g(b);
    for (uint32_t i = 0; i < n; ++i) {
        if (ap[i] != bp[i]) return 0;
        if (!ap[i]) return 1;
    }
    return -1;  /* Let the original perform the invalid/unterminated read. */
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
    uint32_t name_room = 0u, name_len = 0u;
    const uint8_t *name_p = NULL;
    uint8_t name_c0 = 0u;
    int have_name = 0;
    const int name_in_rdata = (name >= 0x00b18000u && name < 0x00bfa000u && uniform_range(name, 1u, &f));
    for (uint32_t slot = begin; slot < end; slot += 24u) {
        uint32_t sn = uniform_r32(slot);
        int equal;
        if (sn == name && name_in_rdata) {
            equal = 1;
        } else {
            if (!have_name) {
                name_room = uniform_string_room(name, &f);
                if (!name_room) return 0;
                name_p = (const uint8_t *)isaac_g(name);
                const uint8_t *name_nul = (const uint8_t *)memchr(name_p, 0, name_room);
                if (!name_nul) return 0;
                name_len = (uint32_t)(name_nul - name_p);
                name_c0 = name_p[0];
                have_name = 1;
            }
            if (sn == name) {
                equal = 1;
            } else {
                uint32_t bn = uniform_string_room(sn, &f);
                if (bn > name_len) {
                    const uint8_t *bp = (const uint8_t *)isaac_g(sn);
                    equal = (bp[0] == name_c0 && (name_len == 0u || memcmp(bp + 1, name_p + 1, name_len) == 0));
                } else {
                    equal = uniform_name_equal(name, name_room, sn, &f);
                    if (equal < 0) return 0;
                }
            }
        }
        if (!equal || uniform_r32(slot + 4u) != 1u) continue;
        uint32_t versions = uniform_r32(slot + 12u);
        uint32_t vend = uniform_r32(slot + 16u);
        if (vend <= versions || (vend - versions) % 4u
            || !uniform_range(versions, vend - versions, &f)) return 0;
        uint32_t latest = uniform_r32(vend - 4u);
        if (!uniform_range(latest, size, &f)) return 0;
        const uint8_t *lp = (const uint8_t *)isaac_g(latest);
        const uint8_t *dp = (const uint8_t *)isaac_g(data);
        if (size == 4u) {
            uint32_t a, b; memcpy(&a, lp, 4); memcpy(&b, dp, 4);
            if (a != b) return 0;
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
    return 0;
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

static int uniform_snapshot_walk(const CpuState *s, uint8_t *out, size_t *used) {
    UniformFrame f;
    if (!uniform_frame(s, &f) || !uniform_capture(out, used, s->ECX, 0x4cu, &f)
        || !uniform_capture(out, used, s->ESP, 20u, &f)
        || !uniform_capture(out, used, 0x00bf93b4u, 4u, &f)) return 0;
    /* FS:[0] is restored on return, but cannot pass the input-alias guard. */
    UniformFrame no_seh = f;
    no_seh.seh = 0u;
    if (!uniform_capture(out, used, s->FS_OFFSET, 4u, &no_seh)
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

void *isaac_fast_shader_uniform_snapshot(const CpuState *s) {
    size_t bytes = 0u;
    if (!uniform_snapshot_walk(s, NULL, &bytes) || bytes > SIZE_MAX - sizeof(UniformSnapshot))
        return NULL;
    UniformSnapshot *snapshot = malloc(sizeof(*snapshot) + bytes);
    if (!snapshot) return NULL;
    snapshot->bytes = bytes;
    bytes = 0u;
    if (!uniform_snapshot_walk(s, snapshot->records, &bytes)) {
        free(snapshot);
        return NULL;
    }
    return snapshot;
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

/* ---- std::map<uint32_t, ...>::find (0x00a12280) --------------------------
 * 27-instruction MSVC red-black tree lower_bound + key check.
 * Calling convention: ECX = map* (holds sentinel* at [ecx]), [esp+4] = out_ptr,
 * [esp+8] = key_ptr, ret 8. Node layout: +0x00 left, +0x04 parent (root on
 * sentinel), +0x08 right, +0x0d isnil byte, +0x10 uint32_t key (unsigned).
 * Returns the matched node VA (or sentinel VA if absent), or 0 on bad/cyclic
 * input so the lifted body handles any fault. */
static inline int fast_guest_ok(uint32_t va, uint32_t n) {
    if (va >= 0x1000u && va <= ISAAC_GUEST_LIMIT_VA - n) return 1;
    return isaac_fast_guest_range(va, n);
}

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
    switch (id) {
    case 0x003: case 0x009: case 0x03b: case 0x076: case 0x099: case 0x0b6:
    case 0x0e0: case 0x0e7: case 0x101: case 0x131: case 0x139: case 0x147:
    case 0x148: case 0x14a: case 0x23a: case 0x254:
        return -1;
    default: break;
    }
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
        for (int32_t j = 0; j < len; ++j) {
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
