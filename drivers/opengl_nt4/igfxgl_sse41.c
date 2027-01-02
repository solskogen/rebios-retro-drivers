/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * igfxgl_sse41.c - Runtime-gated SSSE3 + SSE4.1 fast kernels for OpenGL 1.1+ ICD
 *
 * Targets Intel Goldmont Plus (Radxa X2L Celeron J4125) and Gracemont
 * (LattePanda Iota N150) across Win98/Me, NT4, Win2k, XP x86, and XP x64.
 *
 * Key architectural upgrades over igfxgl_sse2.c:
 *   - pextrd + memory-operand pinsrd 4-wide texel gather (eliminates 6 shuffle/
 *     unpack instructions per 4 pixels in all linear & Morton triangle leaves).
 *   - Register-pinned %xmm4/%xmm5 UV steps in identity-combine (nc) leaves.
 *   - pmovzxbw 1-instruction byte-to-word unpack + pblendvb branchless Z/color
 *     partial-quad merge.
 *   - pshufb 1-instruction 4-channel Gouraud triangle & smooth wireframe line
 *     BGRA byte packing + dedicated horizontal (dy16 == 0) line inner loop.
 *   - 4-wide vectorized linear-fog + no-fog line vertex transform.
 */
#include <smmintrin.h>
#include "igfxgl_rast.h"
#include "igfxgl_math.h"

static __inline uint32_t sse41_f2u(float x)
{
    union { float f; uint32_t u; } v;
    v.f = x;
    return v.u;
}

static __inline int sse41_fabs_lt_u(float x, uint32_t maxBits)
{
    return (sse41_f2u(x) & 0x7FFFFFFFu) < maxBits;
}

static __inline float sse41_fabsf(float x)
{
    union { float f; uint32_t u; } v;
    v.f = x;
    v.u &= 0x7FFFFFFFu;
    return v.f;
}

static __inline int32_t sse41_ftoi_round(float x)
{
    return _mm_cvtss_si32(_mm_set_ss(x));
}

static __inline int32_t sse41_floori(float x)
{
    return _mm_cvtss_si32(_mm_floor_ss(_mm_setzero_ps(), _mm_set_ss(x)));
}

static __inline __m128 sse41_rcp_nr1_ss(__m128 x)
{
    __m128 r = _mm_rcp_ss(x);
    return _mm_mul_ss(r, _mm_sub_ss(_mm_set_ss(2.0f), _mm_mul_ss(x, r)));
}

static __inline __m128 sse41_rcp_nr1_ps(__m128 x)
{
    __m128 r = _mm_rcp_ps(x);
    return _mm_sub_ps(_mm_add_ps(r, r), _mm_mul_ps(x, _mm_mul_ps(r, r)));
}

static __inline __m128 sse41_rcp_nr2_ps(__m128 x)
{
    __m128 r = _mm_rcp_ps(x);
    r = _mm_sub_ps(_mm_add_ps(r, r), _mm_mul_ps(x, _mm_mul_ps(r, r)));
    return _mm_sub_ps(_mm_add_ps(r, r), _mm_mul_ps(x, _mm_mul_ps(r, r)));
}

static __inline float sse41_expf(float x)
{
    if (x < -80.0f) return 0.0f;
    if (x > 80.0f) return 1e34f;
    {
        float t = x * 1.4426950408889634f;
        int ip = sse41_floori(t);
        float fp = t - (float)ip;
        float p = 1.0f + fp * (0.69314718f + fp * (0.24022651f + fp * (0.05550411f + fp * 0.00961813f)));
        union { float f; uint32_t u; } scale;
        int expbits = ip + 127;
        if (expbits <= 0) return 0.0f;
        if (expbits >= 255) return 1e34f;
        scale.u = (uint32_t)expbits << 23;
        return p * scale.f;
    }
}

static __inline uint32_t sse41_div255_swar(uint32_t x)
{
    return (x + 0x00010001u + ((x >> 8) & 0x00FF00FFu)) >> 8;
}

static __inline uint32_t sse41_apply_fog_fgi(uint32_t c, uint32_t fogRgb, uint32_t fgi)
{
    uint32_t inv, fogRB, fogG, rb, g;
    if (fgi >= 255u) return c;
    inv = 255u - fgi;
    fogRB = fogRgb & 0x00FF00FFu;
    fogG = (fogRgb >> 8) & 0xFFu;
    rb = sse41_div255_swar((c & 0x00FF00FFu) * fgi + fogRB * inv) & 0x00FF00FFu;
    g = gl_div255(((c >> 8) & 0xFFu) * fgi + fogG * inv) & 0xFFu;
    return (c & 0xFF000000u) | rb | (g << 8);
}

static __inline uint32_t sse41_comb_px1(
    uint32_t t, const uint16_t cm[4], const uint16_t ca[4])
{
    uint32_t b = (( t        & 0xFFu) * (uint32_t)cm[0] + (uint32_t)ca[0]) >> 8;
    uint32_t g = (((t >>  8) & 0xFFu) * (uint32_t)cm[1] + (uint32_t)ca[1]) >> 8;
    uint32_t r = (((t >> 16) & 0xFFu) * (uint32_t)cm[2] + (uint32_t)ca[2]) >> 8;
    uint32_t a = (((t >> 24) & 0xFFu) * (uint32_t)cm[3] + (uint32_t)ca[3]) >> 8;
    if (b > 255u) b = 255u;
    if (g > 255u) g = 255u;
    if (r > 255u) r = 255u;
    if (a > 255u) a = 255u;
    return b | (g << 8) | (r << 16) | (a << 24);
}

static __inline uint32_t sse41_add_sat_px1(uint32_t dst, uint32_t src)
{
    uint32_t b = ( dst        & 0xFFu) + ( src        & 0xFFu);
    uint32_t g = ((dst >>  8) & 0xFFu) + ((src >>  8) & 0xFFu);
    uint32_t r = ((dst >> 16) & 0xFFu) + ((src >> 16) & 0xFFu);
    uint32_t a = ((dst >> 24) & 0xFFu) + ((src >> 24) & 0xFFu);
    if (b > 255u) b = 255u;
    if (g > 255u) g = 255u;
    if (r > 255u) r = 255u;
    if (a > 255u) a = 255u;
    return b | (g << 8) | (r << 16) | (a << 24);
}

/* ---- 1. SSE4.1 4-Pixel-Wide Triangle Leaf Rasterizers ------------------- */

static __inline __m128i sse41_blend_mask(__m128i oldVal, __m128i newVal, __m128i mask)
{
    return _mm_or_si128(_mm_and_si128(mask, newVal), _mm_andnot_si128(mask, oldVal));
}

static __inline __m128i sse41_pack4_u32(uint32_t t0, uint32_t t1, uint32_t t2, uint32_t t3)
{
    __m128i lo = _mm_unpacklo_epi32(_mm_cvtsi32_si128((int)t0), _mm_cvtsi32_si128((int)t1));
    __m128i hi = _mm_unpacklo_epi32(_mm_cvtsi32_si128((int)t2), _mm_cvtsi32_si128((int)t3));
    return _mm_unpacklo_epi64(lo, hi);
}

static __attribute__((noinline)) void sse41_leaf_zonly_less(IGFXGL_MMX_ASM_ARGS *a)
{
    const uint8_t *rc = a->rowCur;
    const uint8_t *re = a->rowEnd;
    const uint32_t stride = a->rowStride;
    const int32_t dz6 = a->dz6;
    const __m128i zStep4 = _mm_set1_epi32((int)((uint32_t)dz6 * 4u));
    const __m128i zOff = _mm_setr_epi32(
        0, dz6, (int)((uint32_t)dz6 * 2u), (int)((uint32_t)dz6 * 3u));

    while (rc < re) {
        const IGFXGL_MMX_ASM_ROW *row = (const IGFXGL_MMX_ASM_ROW *)rc;
        uint32_t *zPtr = row->zDst;
        uint32_t *zEnd = row->zEnd;
        uint32_t z6U = (uint32_t)row->z6;
        __m128i z4 = _mm_add_epi32(_mm_set1_epi32((int)z6U), zOff);

        while ((size_t)(zEnd - zPtr) >= 4u) {
            __m128i zCur4 = _mm_srli_epi32(z4, 6);
            __m128i zBuf4 = _mm_loadu_si128((const __m128i *)zPtr);
            __m128i pass = _mm_cmpgt_epi32(zBuf4, zCur4);
            int mask = _mm_movemask_ps(_mm_castsi128_ps(pass));
            if (mask == 0xF) {
                _mm_storeu_si128((__m128i *)zPtr, zCur4);
            } else if (mask != 0) {
                _mm_storeu_si128((__m128i *)zPtr, sse41_blend_mask(zBuf4, zCur4, pass));
            }
            z4 = _mm_add_epi32(z4, zStep4);
            zPtr += 4;
            z6U += (uint32_t)dz6 * 4u;
        }
        while (zPtr < zEnd) {
            uint32_t zCur = z6U >> 6;
            if (zCur < *zPtr) {
                *zPtr = zCur;
            }
            z6U += (uint32_t)dz6;
            zPtr++;
        }
        rc += stride;
    }
}

static __attribute__((noinline)) void sse41_leaf_const_opaque_less(IGFXGL_MMX_ASM_ARGS *a)
{
    const uint8_t *rc = a->rowCur;
    const uint8_t *re = a->rowEnd;
    const uint32_t stride = a->rowStride;
    const uintptr_t cMinusZ = a->cMinusZ;
    const int32_t dz6 = a->dz6;
    const uint32_t c32 = (uint32_t)a->extra;
    const __m128i cVec = _mm_set1_epi32((int)c32);
    const __m128i zStep4 = _mm_set1_epi32((int)((uint32_t)dz6 * 4u));
    const __m128i zOff = _mm_setr_epi32(
        0, dz6, (int)((uint32_t)dz6 * 2u), (int)((uint32_t)dz6 * 3u));

    while (rc < re) {
        const IGFXGL_MMX_ASM_ROW *row = (const IGFXGL_MMX_ASM_ROW *)rc;
        uint32_t *zPtr = row->zDst;
        uint32_t *zEnd = row->zEnd;
        uint32_t *cPtr = (uint32_t *)((uintptr_t)zPtr + cMinusZ);
        uint32_t z6U = (uint32_t)row->z6;
        __m128i z4 = _mm_add_epi32(_mm_set1_epi32((int)z6U), zOff);

        while ((size_t)(zEnd - zPtr) >= 4u) {
            __m128i zCur4 = _mm_srli_epi32(z4, 6);
            __m128i zBuf4 = _mm_loadu_si128((const __m128i *)zPtr);
            __m128i pass = _mm_cmpgt_epi32(zBuf4, zCur4);
            int mask = _mm_movemask_ps(_mm_castsi128_ps(pass));
            if (mask == 0xF) {
                _mm_storeu_si128((__m128i *)cPtr, cVec);
                _mm_storeu_si128((__m128i *)zPtr, zCur4);
            } else if (mask != 0) {
                __m128i oldC = _mm_loadu_si128((const __m128i *)cPtr);
                _mm_storeu_si128((__m128i *)cPtr, sse41_blend_mask(oldC, cVec, pass));
                _mm_storeu_si128((__m128i *)zPtr, sse41_blend_mask(zBuf4, zCur4, pass));
            }
            z4 = _mm_add_epi32(z4, zStep4);
            zPtr += 4;
            cPtr += 4;
            z6U += (uint32_t)dz6 * 4u;
        }
        while (zPtr < zEnd) {
            uint32_t zCur = z6U >> 6;
            if (zCur < *zPtr) {
                *cPtr = c32;
                *zPtr = zCur;
            }
            z6U += (uint32_t)dz6;
            zPtr++;
            cPtr++;
        }
        rc += stride;
    }
}

#if defined(__i386__)
/* Zero-spill hand-written i386 4-pixel-wide SSE4.1 leaf kernels tuned for
 * Intel Goldmont Plus (J4125) and Gracemont (N150):
 *   - Parallel binary-tree 4-texel gather with independent pshufd sources on
 *     %xmm0 (avoids Goldmont Plus's multi-uop pextrd and serialized pinsrd
 *     chain so all 4 texel loads issue concurrently across both AGU ports,
 *     landing directly in %xmm0 so NC4 is 0 instructions).
 *   - Shift-only linear UV index generation (psrld U_SH + pslld W_BITS on FP0,
 *     eliminating the per-quad vMask stack load on AGU).
 *   - 2-FP1-uop 2-byte-opcode punpcklbw/punpckhbw in COMB4 (avoids Port-1
 *     shuffle saturation and 3-byte 0F 38 predecode stalls on Goldmont Plus).
 *   - 1-cycle bitwise pxor/pand/pxor partial-quad merge (avoids multi-uop
 *     implicit-%xmm0 pblendvb).
 *   - Full 4x4..2048x2048 square linear mipmap coverage + register-pinned
 *     duStep4/dvStep4 in %xmm4/%xmm5 on all *_nc_less leaves. */

#define SSE41_STEP_UV_MEM \
    "paddd     0(%%esp), %%xmm6\n\t" \
    "paddd     16(%%esp), %%xmm7\n\t"

#define SSE41_STEP_UV_REG \
    "paddd     %%xmm4, %%xmm6\n\t" \
    "paddd     %%xmm5, %%xmm7\n\t"

#define SSE41_GATHER4_XMM0 \
    "movd       %%xmm0, %%eax\n\t" \
    "pshufd     $0xE5, %%xmm0, %%xmm1\n\t" \
    "movd       %%xmm1, %%ecx\n\t" \
    "pshufd     $0xEE, %%xmm0, %%xmm3\n\t" \
    "movd       %%xmm3, %%esi\n\t" \
    "pshufd     $0xFF, %%xmm0, %%xmm1\n\t" \
    "movd       (%%ebx,%%eax,4), %%xmm0\n\t" \
    "movd       %%xmm1, %%eax\n\t" \
    "movd       (%%ebx,%%ecx,4), %%xmm1\n\t" \
    "punpckldq  %%xmm1, %%xmm0\n\t" \
    "movd       (%%ebx,%%esi,4), %%xmm3\n\t" \
    "movd       (%%ebx,%%eax,4), %%xmm1\n\t" \
    "punpckldq  %%xmm1, %%xmm3\n\t" \
    "punpcklqdq %%xmm3, %%xmm0\n\t"

#define SSE41_LIN_TEX4(U_SH, W_BITS, STEP_UV) \
    "movdqa    %%xmm6, %%xmm0\n\t" \
    "movdqa    %%xmm7, %%xmm3\n\t" \
    STEP_UV \
    "psrld     $" #U_SH ", %%xmm0\n\t" \
    "psrld     $" #U_SH ", %%xmm3\n\t" \
    "pslld     $" #W_BITS ", %%xmm3\n\t" \
    "por       %%xmm3, %%xmm0\n\t" \
    SSE41_GATHER4_XMM0

#define SSE41_COMB4 \
    "pxor      %%xmm1, %%xmm1\n\t" \
    "movdqa    %%xmm0, %%xmm3\n\t" \
    "punpcklbw %%xmm1, %%xmm0\n\t" \
    "punpckhbw %%xmm1, %%xmm3\n\t" \
    "pmullw    %%xmm4, %%xmm0\n\t" \
    "pmullw    %%xmm4, %%xmm3\n\t" \
    "paddw     %%xmm5, %%xmm0\n\t" \
    "paddw     %%xmm5, %%xmm3\n\t" \
    "psrlw     $8, %%xmm0\n\t" \
    "psrlw     $8, %%xmm3\n\t" \
    "packuswb  %%xmm3, %%xmm0\n\t"

#define SSE41_NC4 ""

#define SSE41_COMB1 \
    "pxor      %%xmm1, %%xmm1\n\t" \
    "punpcklbw %%xmm1, %%xmm0\n\t" \
    "pmullw    %%xmm4, %%xmm0\n\t" \
    "paddw     %%xmm5, %%xmm0\n\t" \
    "psrlw     $8, %%xmm0\n\t" \
    "packuswb  %%xmm1, %%xmm0\n\t"

#define SSE41_STORE4_ADD_ALL \
    "movdqu    (%%edx,%%ebp,1), %%xmm1\n\t" \
    "paddusb   %%xmm1, %%xmm0\n\t" \
    "movdqu    %%xmm0, (%%edx,%%ebp,1)\n\t"

#define SSE41_STORE4_ADD_PART \
    "pand      112(%%esp), %%xmm0\n\t" \
    "movdqu    (%%edx,%%ebp,1), %%xmm1\n\t" \
    "paddusb   %%xmm1, %%xmm0\n\t" \
    "movdqu    %%xmm0, (%%edx,%%ebp,1)\n\t"

#define SSE41_STORE4_OPAQUE_ALL \
    "movdqu    %%xmm0, (%%edx,%%ebp,1)\n\t"

#define SSE41_STORE4_OPAQUE_PART \
    "movdqu    (%%edx,%%ebp,1), %%xmm1\n\t" \
    "pxor      %%xmm1, %%xmm0\n\t" \
    "pand      112(%%esp), %%xmm0\n\t" \
    "pxor      %%xmm1, %%xmm0\n\t" \
    "movdqu    %%xmm0, (%%edx,%%ebp,1)\n\t"

#define SSE41_STORE1_ADD \
    "movd      (%%edx,%%ebp,1), %%xmm1\n\t" \
    "paddusb   %%xmm1, %%xmm0\n\t" \
    "movd      %%xmm0, (%%edx,%%ebp,1)\n\t"

#define SSE41_STORE1_OPAQUE \
    "movd      %%xmm0, (%%edx,%%ebp,1)\n\t"

#define SSE41_INIT_COMB_YES \
    "movq       0x28(%%eax), %%xmm4\n\t" \
    "punpcklqdq %%xmm4, %%xmm4\n\t" \
    "movq       0x30(%%eax), %%xmm5\n\t" \
    "punpcklqdq %%xmm5, %%xmm5\n\t"

#define SSE41_INIT_COMB_NO \
    "movdqa     0(%%esp), %%xmm4\n\t" \
    "movdqa     16(%%esp), %%xmm5\n\t"

#define SSE41_ROW_COMB_YES \
    "cmpl       $40, %%edx\n\t" \
    "jne        3f\n\t" \
    "movq       0x18(%%ecx), %%xmm4\n\t" \
    "punpcklqdq %%xmm4, %%xmm4\n\t" \
    "movq       0x20(%%ecx), %%xmm5\n\t" \
    "punpcklqdq %%xmm5, %%xmm5\n\t" \
    "3:\n\t"

#define SSE41_ROW_COMB_NO

#define SSE41_DEFINE_LIN_ASM_LEAF(name, COMB4, COMB1, STORE4_ALL, STORE4_PART, STORE1, U_SH, W_BITS, INIT_COMB, ROW_COMB, STEP_UV) \
static __attribute__((noinline)) void name(IGFXGL_MMX_ASM_ARGS *a) { \
    __asm__ __volatile__( \
        "pushl %%ebp\n\t" \
        "pushl %%ebx\n\t" \
        "pushl %%esi\n\t" \
        "pushl %%edi\n\t" \
        "movl  %%esp, %%ecx\n\t" \
        "andl  $-16, %%esp\n\t" \
        "subl  $160, %%esp\n\t" \
        "movl  %%ecx, 156(%%esp)\n\t" \
        "movl  %%eax, 128(%%esp)\n\t" \
        "movl  0x48(%%eax), %%ecx\n\t" \
        "movl  %%ecx, 132(%%esp)\n\t" \
        "cmpl  0x4c(%%eax), %%ecx\n\t" \
        "jae   9f\n\t" \
        "movl  0x00(%%eax), %%ebx\n\t" \
        "movl  0x18(%%eax), %%ebp\n\t" \
        "movl  0x14(%%eax), %%edx\n\t" \
        "movl  %%edx, 140(%%esp)\n\t" \
        "movl  $0, 64(%%esp)\n\t" \
        "movl  %%edx, 68(%%esp)\n\t" \
        "leal  (%%edx,%%edx,1), %%ecx\n\t" \
        "movl  %%ecx, 72(%%esp)\n\t" \
        "addl  %%edx, %%ecx\n\t" \
        "movl  %%ecx, 76(%%esp)\n\t" \
        "shll  $2, %%edx\n\t" \
        "movd  %%edx, %%xmm0\n\t" \
        "pshufd $0, %%xmm0, %%xmm0\n\t" \
        "movdqa %%xmm0, 0(%%esp)\n\t" \
        "movl  0x10(%%eax), %%edx\n\t" \
        "movl  %%edx, 144(%%esp)\n\t" \
        "movl  $0, 80(%%esp)\n\t" \
        "movl  %%edx, 84(%%esp)\n\t" \
        "leal  (%%edx,%%edx,1), %%ecx\n\t" \
        "movl  %%ecx, 88(%%esp)\n\t" \
        "addl  %%edx, %%ecx\n\t" \
        "movl  %%ecx, 92(%%esp)\n\t" \
        "shll  $2, %%edx\n\t" \
        "movd  %%edx, %%xmm0\n\t" \
        "pshufd $0, %%xmm0, %%xmm0\n\t" \
        "movdqa %%xmm0, 16(%%esp)\n\t" \
        "movl  0x04(%%eax), %%edx\n\t" \
        "movl  %%edx, 148(%%esp)\n\t" \
        "movl  $0, 96(%%esp)\n\t" \
        "movl  %%edx, 100(%%esp)\n\t" \
        "leal  (%%edx,%%edx,1), %%ecx\n\t" \
        "movl  %%ecx, 104(%%esp)\n\t" \
        "addl  %%edx, %%ecx\n\t" \
        "movl  %%ecx, 108(%%esp)\n\t" \
        "shll  $2, %%edx\n\t" \
        "movd  %%edx, %%xmm0\n\t" \
        "pshufd $0, %%xmm0, %%xmm0\n\t" \
        "movdqa %%xmm0, 32(%%esp)\n\t" \
        INIT_COMB \
        "jmp   0f\n\t" \
        ".p2align 4\n\t" \
        "0:\n\t" \
        "movl  128(%%esp), %%eax\n\t" \
        "movl  132(%%esp), %%ecx\n\t" \
        "cmpl  0x4c(%%eax), %%ecx\n\t" \
        "jae   9f\n\t" \
        "movl  0x50(%%eax), %%edx\n\t" \
        "leal  (%%ecx,%%edx,1), %%eax\n\t" \
        "movl  %%eax, 132(%%esp)\n\t" \
        ROW_COMB \
        "movl  0x00(%%ecx), %%edx\n\t" \
        "movl  0x04(%%ecx), %%eax\n\t" \
        "movl  %%eax, 136(%%esp)\n\t" \
        "leal  -12(%%eax), %%edi\n\t" \
        "cmpl  %%edi, %%edx\n\t" \
        "jae   22f\n\t" \
        "movd  0x08(%%ecx), %%xmm2\n\t" \
        "pshufd $0, %%xmm2, %%xmm2\n\t" \
        "paddd 96(%%esp), %%xmm2\n\t" \
        "movd  0x10(%%ecx), %%xmm6\n\t" \
        "pshufd $0, %%xmm6, %%xmm6\n\t" \
        "paddd 64(%%esp), %%xmm6\n\t" \
        "movd  0x0c(%%ecx), %%xmm7\n\t" \
        "pshufd $0, %%xmm7, %%xmm7\n\t" \
        "paddd 80(%%esp), %%xmm7\n\t" \
        ".p2align 4\n\t" \
        "1:\n\t" \
        "movdqu   (%%edx), %%xmm1\n\t" \
        "movdqa   %%xmm2, %%xmm0\n\t" \
        "psrld    $6, %%xmm0\n\t" \
        "paddd    32(%%esp), %%xmm2\n\t" \
        "movdqa   %%xmm1, %%xmm3\n\t" \
        "pcmpgtd  %%xmm0, %%xmm1\n\t" \
        "movmskps %%xmm1, %%eax\n\t" \
        "cmpl     $15, %%eax\n\t" \
        "jne      12f\n\t" \
        "movdqu   %%xmm0, (%%edx)\n\t" \
        SSE41_LIN_TEX4(U_SH, W_BITS, STEP_UV) \
        COMB4 \
        STORE4_ALL \
        "addl     $16, %%edx\n\t" \
        "cmpl     %%edi, %%edx\n\t" \
        "jb       1b\n\t" \
        "jmp      2f\n\t" \
        "12:\n\t" \
        "testl    %%eax, %%eax\n\t" \
        "jz       11f\n\t" \
        "movdqa   %%xmm1, 112(%%esp)\n\t" \
        "pxor     %%xmm3, %%xmm0\n\t" \
        "pand     %%xmm1, %%xmm0\n\t" \
        "pxor     %%xmm3, %%xmm0\n\t" \
        "movdqu   %%xmm0, (%%edx)\n\t" \
        SSE41_LIN_TEX4(U_SH, W_BITS, STEP_UV) \
        COMB4 \
        STORE4_PART \
        "addl     $16, %%edx\n\t" \
        "cmpl     %%edi, %%edx\n\t" \
        "jb       1b\n\t" \
        "jmp      2f\n\t" \
        "11:\n\t" \
        STEP_UV \
        "addl     $16, %%edx\n\t" \
        "cmpl     %%edi, %%edx\n\t" \
        "jb       1b\n\t" \
        "2:\n\t" \
        "cmpl  136(%%esp), %%edx\n\t" \
        "jae   0b\n\t" \
        "movd  %%xmm2, %%eax\n\t" \
        "movl  %%eax, 152(%%esp)\n\t" \
        "movd  %%xmm6, %%esi\n\t" \
        "movd  %%xmm7, %%edi\n\t" \
        "jmp   20f\n\t" \
        "22:\n\t" \
        "cmpl  136(%%esp), %%edx\n\t" \
        "jae   0b\n\t" \
        "movl  0x08(%%ecx), %%eax\n\t" \
        "movl  %%eax, 152(%%esp)\n\t" \
        "movl  0x0c(%%ecx), %%edi\n\t" \
        "movl  0x10(%%ecx), %%esi\n\t" \
        "20:\n\t" \
        "movl  152(%%esp), %%eax\n\t" \
        "movl  %%eax, %%ecx\n\t" \
        "addl  148(%%esp), %%ecx\n\t" \
        "movl  %%ecx, 152(%%esp)\n\t" \
        "shrl  $6, %%eax\n\t" \
        "cmpl  (%%edx), %%eax\n\t" \
        "jae   21f\n\t" \
        "movl  %%eax, (%%edx)\n\t" \
        "movl  %%edi, %%eax\n\t" \
        "shrl  $" #U_SH ", %%eax\n\t" \
        "shll  $" #W_BITS ", %%eax\n\t" \
        "movl  %%esi, %%ecx\n\t" \
        "shrl  $" #U_SH ", %%ecx\n\t" \
        "orl   %%ecx, %%eax\n\t" \
        "movd  (%%ebx,%%eax,4), %%xmm0\n\t" \
        "addl  140(%%esp), %%esi\n\t" \
        "addl  144(%%esp), %%edi\n\t" \
        COMB1 \
        STORE1 \
        "addl  $4, %%edx\n\t" \
        "cmpl  136(%%esp), %%edx\n\t" \
        "jb    20b\n\t" \
        "jmp   0b\n\t" \
        "21:\n\t" \
        "addl  140(%%esp), %%esi\n\t" \
        "addl  144(%%esp), %%edi\n\t" \
        "addl  $4, %%edx\n\t" \
        "cmpl  136(%%esp), %%edx\n\t" \
        "jb    20b\n\t" \
        "jmp   0b\n\t" \
        "9:\n\t" \
        "movl  156(%%esp), %%esp\n\t" \
        "popl  %%edi\n\t" \
        "popl  %%esi\n\t" \
        "popl  %%ebx\n\t" \
        "popl  %%ebp\n\t" \
        : "+a"(a) \
        : \
        : "ecx", "edx", "cc", "memory", \
          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7"); \
}

#define SSE41_MORT_DILATE_LO8 \
    "movdqa    %%xmm0, %%xmm1\n\t" \
    "psllw     $4, %%xmm1\n\t" \
    "por       %%xmm1, %%xmm0\n\t" \
    "pand      48(%%esp), %%xmm0\n\t" \
    "movdqa    %%xmm0, %%xmm1\n\t" \
    "psllw     $2, %%xmm1\n\t" \
    "por       %%xmm1, %%xmm0\n\t" \
    "pand      160(%%esp), %%xmm0\n\t" \
    "movdqa    %%xmm0, %%xmm1\n\t" \
    "psllw     $1, %%xmm1\n\t" \
    "por       %%xmm1, %%xmm0\n\t" \
    "pand      176(%%esp), %%xmm0\n\t" \
    "pshufd    $0xEE, %%xmm0, %%xmm1\n\t" \
    "psllw     $1, %%xmm1\n\t" \
    "por       %%xmm1, %%xmm0\n\t"

#define SSE41_MORT_DILATE256 \
    SSE41_MORT_DILATE_LO8 \
    "pxor      %%xmm1, %%xmm1\n\t" \
    "punpcklwd %%xmm1, %%xmm0\n\t"

#define SSE41_MORT_DILATE512 \
    "movdqa    %%xmm0, %%xmm3\n\t" \
    "psrlw     $8, %%xmm3\n\t" \
    "pand      192(%%esp), %%xmm0\n\t" \
    SSE41_MORT_DILATE_LO8 \
    "pshufd    $0xEE, %%xmm3, %%xmm1\n\t" \
    "psllw     $1, %%xmm1\n\t" \
    "por       %%xmm1, %%xmm3\n\t" \
    "punpcklwd %%xmm3, %%xmm0\n\t"

#define SSE41_MORT_DILATE1024 \
    "movdqa    %%xmm0, %%xmm3\n\t" \
    "psrlw     $8, %%xmm3\n\t" \
    "pand      192(%%esp), %%xmm0\n\t" \
    SSE41_MORT_DILATE_LO8 \
    "movdqa    %%xmm3, %%xmm1\n\t" \
    "psllw     $1, %%xmm1\n\t" \
    "por       %%xmm1, %%xmm3\n\t" \
    "pand      208(%%esp), %%xmm3\n\t" \
    "pshufd    $0xEE, %%xmm3, %%xmm1\n\t" \
    "psllw     $1, %%xmm1\n\t" \
    "por       %%xmm1, %%xmm3\n\t" \
    "punpcklwd %%xmm3, %%xmm0\n\t"

#define SSE41_MORT_DILATE2048 \
    "movdqa    %%xmm0, %%xmm3\n\t" \
    "psrlw     $8, %%xmm3\n\t" \
    "pand      192(%%esp), %%xmm0\n\t" \
    SSE41_MORT_DILATE_LO8 \
    "movdqa    %%xmm3, %%xmm1\n\t" \
    "psllw     $2, %%xmm1\n\t" \
    "por       %%xmm1, %%xmm3\n\t" \
    "pand      208(%%esp), %%xmm3\n\t" \
    "movdqa    %%xmm3, %%xmm1\n\t" \
    "psllw     $1, %%xmm1\n\t" \
    "por       %%xmm1, %%xmm3\n\t" \
    "pand      224(%%esp), %%xmm3\n\t" \
    "pshufd    $0xEE, %%xmm3, %%xmm1\n\t" \
    "psllw     $1, %%xmm1\n\t" \
    "por       %%xmm1, %%xmm3\n\t" \
    "punpcklwd %%xmm3, %%xmm0\n\t"

#define SSE41_MORT_TEX4(SH, DILATE, STEP_UV) \
    "movdqa    %%xmm6, %%xmm0\n\t" \
    "movdqa    %%xmm7, %%xmm3\n\t" \
    STEP_UV \
    "psrld     $" #SH ", %%xmm0\n\t" \
    "psrld     $" #SH ", %%xmm3\n\t" \
    "packssdw  %%xmm3, %%xmm0\n\t" \
    DILATE \
    SSE41_GATHER4_XMM0

#define SSE41_MORT_TEX1(SH, DILATE) \
    "movd      %%esi, %%xmm0\n\t" \
    "movd      %%edi, %%xmm3\n\t" \
    "psrld     $" #SH ", %%xmm0\n\t" \
    "psrld     $" #SH ", %%xmm3\n\t" \
    "packssdw  %%xmm3, %%xmm0\n\t" \
    DILATE \
    "movd      %%xmm0, %%eax\n\t" \
    "movd      (%%ebx,%%eax,4), %%xmm0\n\t" \
    "addl      140(%%esp), %%esi\n\t" \
    "addl      144(%%esp), %%edi\n\t"

#define SSE41_DEFINE_MORT_ASM_LEAF(name, COMB4, COMB1, STORE4_ALL, STORE4_PART, STORE1, SH, DILATE, HI_A, INIT_COMB, ROW_COMB, STEP_UV) \
static __attribute__((noinline)) void name(IGFXGL_MMX_ASM_ARGS *a) { \
    __asm__ __volatile__( \
        "pushl %%ebp\n\t" \
        "pushl %%ebx\n\t" \
        "pushl %%esi\n\t" \
        "pushl %%edi\n\t" \
        "movl  %%esp, %%ecx\n\t" \
        "andl  $-16, %%esp\n\t" \
        "subl  $240, %%esp\n\t" \
        "movl  %%ecx, 156(%%esp)\n\t" \
        "movl  %%eax, 128(%%esp)\n\t" \
        "movl  0x48(%%eax), %%ecx\n\t" \
        "movl  %%ecx, 132(%%esp)\n\t" \
        "cmpl  0x4c(%%eax), %%ecx\n\t" \
        "jae   9f\n\t" \
        "movl  0x00(%%eax), %%ebx\n\t" \
        "movl  0x18(%%eax), %%ebp\n\t" \
        "movl  0x14(%%eax), %%edx\n\t" \
        "movl  %%edx, 140(%%esp)\n\t" \
        "movl  $0, 64(%%esp)\n\t" \
        "movl  %%edx, 68(%%esp)\n\t" \
        "leal  (%%edx,%%edx,1), %%ecx\n\t" \
        "movl  %%ecx, 72(%%esp)\n\t" \
        "addl  %%edx, %%ecx\n\t" \
        "movl  %%ecx, 76(%%esp)\n\t" \
        "shll  $2, %%edx\n\t" \
        "movd  %%edx, %%xmm0\n\t" \
        "pshufd $0, %%xmm0, %%xmm0\n\t" \
        "movdqa %%xmm0, 0(%%esp)\n\t" \
        "movl  0x10(%%eax), %%edx\n\t" \
        "movl  %%edx, 144(%%esp)\n\t" \
        "movl  $0, 80(%%esp)\n\t" \
        "movl  %%edx, 84(%%esp)\n\t" \
        "leal  (%%edx,%%edx,1), %%ecx\n\t" \
        "movl  %%ecx, 88(%%esp)\n\t" \
        "addl  %%edx, %%ecx\n\t" \
        "movl  %%ecx, 92(%%esp)\n\t" \
        "shll  $2, %%edx\n\t" \
        "movd  %%edx, %%xmm0\n\t" \
        "pshufd $0, %%xmm0, %%xmm0\n\t" \
        "movdqa %%xmm0, 16(%%esp)\n\t" \
        "movl  0x04(%%eax), %%edx\n\t" \
        "movl  %%edx, 148(%%esp)\n\t" \
        "movl  $0, 96(%%esp)\n\t" \
        "movl  %%edx, 100(%%esp)\n\t" \
        "leal  (%%edx,%%edx,1), %%ecx\n\t" \
        "movl  %%ecx, 104(%%esp)\n\t" \
        "addl  %%edx, %%ecx\n\t" \
        "movl  %%ecx, 108(%%esp)\n\t" \
        "shll  $2, %%edx\n\t" \
        "movd  %%edx, %%xmm0\n\t" \
        "pshufd $0, %%xmm0, %%xmm0\n\t" \
        "movdqa %%xmm0, 32(%%esp)\n\t" \
        "movl  $0x0F0F0F0F, %%edx\n\t" \
        "movd  %%edx, %%xmm0\n\t" \
        "pshufd $0, %%xmm0, %%xmm0\n\t" \
        "movdqa %%xmm0, 48(%%esp)\n\t" \
        "movl  $0x33333333, %%edx\n\t" \
        "movd  %%edx, %%xmm0\n\t" \
        "pshufd $0, %%xmm0, %%xmm0\n\t" \
        "movdqa %%xmm0, 160(%%esp)\n\t" \
        "movl  $0x55555555, %%edx\n\t" \
        "movd  %%edx, %%xmm0\n\t" \
        "pshufd $0, %%xmm0, %%xmm0\n\t" \
        "movdqa %%xmm0, 176(%%esp)\n\t" \
        "movl  $0x00FF00FF, %%edx\n\t" \
        "movd  %%edx, %%xmm0\n\t" \
        "pshufd $0, %%xmm0, %%xmm0\n\t" \
        "movdqa %%xmm0, 192(%%esp)\n\t" \
        "movl  $" #HI_A ", %%edx\n\t" \
        "movd  %%edx, %%xmm0\n\t" \
        "pshufd $0, %%xmm0, %%xmm0\n\t" \
        "movdqa %%xmm0, 208(%%esp)\n\t" \
        "movl  $0x00150015, %%edx\n\t" \
        "movd  %%edx, %%xmm0\n\t" \
        "pshufd $0, %%xmm0, %%xmm0\n\t" \
        "movdqa %%xmm0, 224(%%esp)\n\t" \
        INIT_COMB \
        "jmp   0f\n\t" \
        ".p2align 4\n\t" \
        "0:\n\t" \
        "movl  128(%%esp), %%eax\n\t" \
        "movl  132(%%esp), %%ecx\n\t" \
        "cmpl  0x4c(%%eax), %%ecx\n\t" \
        "jae   9f\n\t" \
        "movl  0x50(%%eax), %%edx\n\t" \
        "leal  (%%ecx,%%edx,1), %%eax\n\t" \
        "movl  %%eax, 132(%%esp)\n\t" \
        ROW_COMB \
        "movl  0x00(%%ecx), %%edx\n\t" \
        "movl  0x04(%%ecx), %%eax\n\t" \
        "movl  %%eax, 136(%%esp)\n\t" \
        "leal  -12(%%eax), %%edi\n\t" \
        "cmpl  %%edi, %%edx\n\t" \
        "jae   22f\n\t" \
        "movd  0x08(%%ecx), %%xmm2\n\t" \
        "pshufd $0, %%xmm2, %%xmm2\n\t" \
        "paddd 96(%%esp), %%xmm2\n\t" \
        "movd  0x10(%%ecx), %%xmm6\n\t" \
        "pshufd $0, %%xmm6, %%xmm6\n\t" \
        "paddd 64(%%esp), %%xmm6\n\t" \
        "movd  0x0c(%%ecx), %%xmm7\n\t" \
        "pshufd $0, %%xmm7, %%xmm7\n\t" \
        "paddd 80(%%esp), %%xmm7\n\t" \
        ".p2align 4\n\t" \
        "1:\n\t" \
        "movdqu   (%%edx), %%xmm1\n\t" \
        "movdqa   %%xmm2, %%xmm0\n\t" \
        "psrld    $6, %%xmm0\n\t" \
        "paddd    32(%%esp), %%xmm2\n\t" \
        "movdqa   %%xmm1, %%xmm3\n\t" \
        "pcmpgtd  %%xmm0, %%xmm1\n\t" \
        "movmskps %%xmm1, %%eax\n\t" \
        "cmpl     $15, %%eax\n\t" \
        "jne      12f\n\t" \
        "movdqu   %%xmm0, (%%edx)\n\t" \
        SSE41_MORT_TEX4(SH, DILATE, STEP_UV) \
        COMB4 \
        STORE4_ALL \
        "addl     $16, %%edx\n\t" \
        "cmpl     %%edi, %%edx\n\t" \
        "jb       1b\n\t" \
        "jmp      2f\n\t" \
        "12:\n\t" \
        "testl    %%eax, %%eax\n\t" \
        "jz       11f\n\t" \
        "movdqa   %%xmm1, 112(%%esp)\n\t" \
        "pxor     %%xmm3, %%xmm0\n\t" \
        "pand     %%xmm1, %%xmm0\n\t" \
        "pxor     %%xmm3, %%xmm0\n\t" \
        "movdqu   %%xmm0, (%%edx)\n\t" \
        SSE41_MORT_TEX4(SH, DILATE, STEP_UV) \
        COMB4 \
        STORE4_PART \
        "addl     $16, %%edx\n\t" \
        "cmpl     %%edi, %%edx\n\t" \
        "jb       1b\n\t" \
        "jmp      2f\n\t" \
        "11:\n\t" \
        STEP_UV \
        "addl     $16, %%edx\n\t" \
        "cmpl     %%edi, %%edx\n\t" \
        "jb       1b\n\t" \
        "2:\n\t" \
        "cmpl  136(%%esp), %%edx\n\t" \
        "jae   0b\n\t" \
        "movd  %%xmm2, %%eax\n\t" \
        "movl  %%eax, 152(%%esp)\n\t" \
        "movd  %%xmm6, %%esi\n\t" \
        "movd  %%xmm7, %%edi\n\t" \
        "jmp   20f\n\t" \
        "22:\n\t" \
        "cmpl  136(%%esp), %%edx\n\t" \
        "jae   0b\n\t" \
        "movl  0x08(%%ecx), %%eax\n\t" \
        "movl  %%eax, 152(%%esp)\n\t" \
        "movl  0x0c(%%ecx), %%edi\n\t" \
        "movl  0x10(%%ecx), %%esi\n\t" \
        "20:\n\t" \
        "movl  152(%%esp), %%eax\n\t" \
        "movl  %%eax, %%ecx\n\t" \
        "addl  148(%%esp), %%ecx\n\t" \
        "movl  %%ecx, 152(%%esp)\n\t" \
        "shrl  $6, %%eax\n\t" \
        "cmpl  (%%edx), %%eax\n\t" \
        "jae   21f\n\t" \
        "movl  %%eax, (%%edx)\n\t" \
        SSE41_MORT_TEX1(SH, DILATE) \
        COMB1 \
        STORE1 \
        "addl  $4, %%edx\n\t" \
        "cmpl  136(%%esp), %%edx\n\t" \
        "jb    20b\n\t" \
        "jmp   0b\n\t" \
        "21:\n\t" \
        "addl  140(%%esp), %%esi\n\t" \
        "addl  144(%%esp), %%edi\n\t" \
        "addl  $4, %%edx\n\t" \
        "cmpl  136(%%esp), %%edx\n\t" \
        "jb    20b\n\t" \
        "jmp   0b\n\t" \
        "9:\n\t" \
        "movl  156(%%esp), %%esp\n\t" \
        "popl  %%edi\n\t" \
        "popl  %%esi\n\t" \
        "popl  %%ebx\n\t" \
        "popl  %%ebp\n\t" \
        : "+a"(a) \
        : \
        : "ecx", "edx", "cc", "memory", \
          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7"); \
}

SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_add_lin2048_less,       SSE41_COMB4, SSE41_COMB1, SSE41_STORE4_ADD_ALL,    SSE41_STORE4_ADD_PART,    SSE41_STORE1_ADD,    21, 11, SSE41_INIT_COMB_YES, SSE41_ROW_COMB_YES, SSE41_STEP_UV_MEM)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_add_lin1024_less,       SSE41_COMB4, SSE41_COMB1, SSE41_STORE4_ADD_ALL,    SSE41_STORE4_ADD_PART,    SSE41_STORE1_ADD,    22, 10, SSE41_INIT_COMB_YES, SSE41_ROW_COMB_YES, SSE41_STEP_UV_MEM)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_add_lin512_less,        SSE41_COMB4, SSE41_COMB1, SSE41_STORE4_ADD_ALL,    SSE41_STORE4_ADD_PART,    SSE41_STORE1_ADD,    23,  9, SSE41_INIT_COMB_YES, SSE41_ROW_COMB_YES, SSE41_STEP_UV_MEM)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_add_lin256_less,        SSE41_COMB4, SSE41_COMB1, SSE41_STORE4_ADD_ALL,    SSE41_STORE4_ADD_PART,    SSE41_STORE1_ADD,    24,  8, SSE41_INIT_COMB_YES, SSE41_ROW_COMB_YES, SSE41_STEP_UV_MEM)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_add_lin128_less,        SSE41_COMB4, SSE41_COMB1, SSE41_STORE4_ADD_ALL,    SSE41_STORE4_ADD_PART,    SSE41_STORE1_ADD,    25,  7, SSE41_INIT_COMB_YES, SSE41_ROW_COMB_YES, SSE41_STEP_UV_MEM)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_add_lin64_less,         SSE41_COMB4, SSE41_COMB1, SSE41_STORE4_ADD_ALL,    SSE41_STORE4_ADD_PART,    SSE41_STORE1_ADD,    26,  6, SSE41_INIT_COMB_YES, SSE41_ROW_COMB_YES, SSE41_STEP_UV_MEM)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_add_lin32_less,         SSE41_COMB4, SSE41_COMB1, SSE41_STORE4_ADD_ALL,    SSE41_STORE4_ADD_PART,    SSE41_STORE1_ADD,    27,  5, SSE41_INIT_COMB_YES, SSE41_ROW_COMB_YES, SSE41_STEP_UV_MEM)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_add_lin16_less,         SSE41_COMB4, SSE41_COMB1, SSE41_STORE4_ADD_ALL,    SSE41_STORE4_ADD_PART,    SSE41_STORE1_ADD,    28,  4, SSE41_INIT_COMB_YES, SSE41_ROW_COMB_YES, SSE41_STEP_UV_MEM)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_add_lin8_less,          SSE41_COMB4, SSE41_COMB1, SSE41_STORE4_ADD_ALL,    SSE41_STORE4_ADD_PART,    SSE41_STORE1_ADD,    29,  3, SSE41_INIT_COMB_YES, SSE41_ROW_COMB_YES, SSE41_STEP_UV_MEM)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_add_lin4_less,          SSE41_COMB4, SSE41_COMB1, SSE41_STORE4_ADD_ALL,    SSE41_STORE4_ADD_PART,    SSE41_STORE1_ADD,    30,  2, SSE41_INIT_COMB_YES, SSE41_ROW_COMB_YES, SSE41_STEP_UV_MEM)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_add_lin2048_nc_less,    SSE41_NC4,   "",          SSE41_STORE4_ADD_ALL,    SSE41_STORE4_ADD_PART,    SSE41_STORE1_ADD,    21, 11, SSE41_INIT_COMB_NO,  SSE41_ROW_COMB_NO,  SSE41_STEP_UV_REG)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_add_lin1024_nc_less,    SSE41_NC4,   "",          SSE41_STORE4_ADD_ALL,    SSE41_STORE4_ADD_PART,    SSE41_STORE1_ADD,    22, 10, SSE41_INIT_COMB_NO,  SSE41_ROW_COMB_NO,  SSE41_STEP_UV_REG)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_add_lin512_nc_less,     SSE41_NC4,   "",          SSE41_STORE4_ADD_ALL,    SSE41_STORE4_ADD_PART,    SSE41_STORE1_ADD,    23,  9, SSE41_INIT_COMB_NO,  SSE41_ROW_COMB_NO,  SSE41_STEP_UV_REG)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_add_lin256_nc_less,     SSE41_NC4,   "",          SSE41_STORE4_ADD_ALL,    SSE41_STORE4_ADD_PART,    SSE41_STORE1_ADD,    24,  8, SSE41_INIT_COMB_NO,  SSE41_ROW_COMB_NO,  SSE41_STEP_UV_REG)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_add_lin128_nc_less,     SSE41_NC4,   "",          SSE41_STORE4_ADD_ALL,    SSE41_STORE4_ADD_PART,    SSE41_STORE1_ADD,    25,  7, SSE41_INIT_COMB_NO,  SSE41_ROW_COMB_NO,  SSE41_STEP_UV_REG)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_add_lin64_nc_less,      SSE41_NC4,   "",          SSE41_STORE4_ADD_ALL,    SSE41_STORE4_ADD_PART,    SSE41_STORE1_ADD,    26,  6, SSE41_INIT_COMB_NO,  SSE41_ROW_COMB_NO,  SSE41_STEP_UV_REG)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_add_lin32_nc_less,      SSE41_NC4,   "",          SSE41_STORE4_ADD_ALL,    SSE41_STORE4_ADD_PART,    SSE41_STORE1_ADD,    27,  5, SSE41_INIT_COMB_NO,  SSE41_ROW_COMB_NO,  SSE41_STEP_UV_REG)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_add_lin16_nc_less,      SSE41_NC4,   "",          SSE41_STORE4_ADD_ALL,    SSE41_STORE4_ADD_PART,    SSE41_STORE1_ADD,    28,  4, SSE41_INIT_COMB_NO,  SSE41_ROW_COMB_NO,  SSE41_STEP_UV_REG)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_add_lin8_nc_less,       SSE41_NC4,   "",          SSE41_STORE4_ADD_ALL,    SSE41_STORE4_ADD_PART,    SSE41_STORE1_ADD,    29,  3, SSE41_INIT_COMB_NO,  SSE41_ROW_COMB_NO,  SSE41_STEP_UV_REG)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_add_lin4_nc_less,       SSE41_NC4,   "",          SSE41_STORE4_ADD_ALL,    SSE41_STORE4_ADD_PART,    SSE41_STORE1_ADD,    30,  2, SSE41_INIT_COMB_NO,  SSE41_ROW_COMB_NO,  SSE41_STEP_UV_REG)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_opaque_lin2048_less,    SSE41_COMB4, SSE41_COMB1, SSE41_STORE4_OPAQUE_ALL, SSE41_STORE4_OPAQUE_PART, SSE41_STORE1_OPAQUE, 21, 11, SSE41_INIT_COMB_YES, SSE41_ROW_COMB_YES, SSE41_STEP_UV_MEM)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_opaque_lin1024_less,    SSE41_COMB4, SSE41_COMB1, SSE41_STORE4_OPAQUE_ALL, SSE41_STORE4_OPAQUE_PART, SSE41_STORE1_OPAQUE, 22, 10, SSE41_INIT_COMB_YES, SSE41_ROW_COMB_YES, SSE41_STEP_UV_MEM)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_opaque_lin512_less,     SSE41_COMB4, SSE41_COMB1, SSE41_STORE4_OPAQUE_ALL, SSE41_STORE4_OPAQUE_PART, SSE41_STORE1_OPAQUE, 23,  9, SSE41_INIT_COMB_YES, SSE41_ROW_COMB_YES, SSE41_STEP_UV_MEM)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_opaque_lin256_less,     SSE41_COMB4, SSE41_COMB1, SSE41_STORE4_OPAQUE_ALL, SSE41_STORE4_OPAQUE_PART, SSE41_STORE1_OPAQUE, 24,  8, SSE41_INIT_COMB_YES, SSE41_ROW_COMB_YES, SSE41_STEP_UV_MEM)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_opaque_lin128_less,     SSE41_COMB4, SSE41_COMB1, SSE41_STORE4_OPAQUE_ALL, SSE41_STORE4_OPAQUE_PART, SSE41_STORE1_OPAQUE, 25,  7, SSE41_INIT_COMB_YES, SSE41_ROW_COMB_YES, SSE41_STEP_UV_MEM)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_opaque_lin64_less,      SSE41_COMB4, SSE41_COMB1, SSE41_STORE4_OPAQUE_ALL, SSE41_STORE4_OPAQUE_PART, SSE41_STORE1_OPAQUE, 26,  6, SSE41_INIT_COMB_YES, SSE41_ROW_COMB_YES, SSE41_STEP_UV_MEM)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_opaque_lin32_less,      SSE41_COMB4, SSE41_COMB1, SSE41_STORE4_OPAQUE_ALL, SSE41_STORE4_OPAQUE_PART, SSE41_STORE1_OPAQUE, 27,  5, SSE41_INIT_COMB_YES, SSE41_ROW_COMB_YES, SSE41_STEP_UV_MEM)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_opaque_lin16_less,      SSE41_COMB4, SSE41_COMB1, SSE41_STORE4_OPAQUE_ALL, SSE41_STORE4_OPAQUE_PART, SSE41_STORE1_OPAQUE, 28,  4, SSE41_INIT_COMB_YES, SSE41_ROW_COMB_YES, SSE41_STEP_UV_MEM)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_opaque_lin8_less,       SSE41_COMB4, SSE41_COMB1, SSE41_STORE4_OPAQUE_ALL, SSE41_STORE4_OPAQUE_PART, SSE41_STORE1_OPAQUE, 29,  3, SSE41_INIT_COMB_YES, SSE41_ROW_COMB_YES, SSE41_STEP_UV_MEM)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_opaque_lin4_less,       SSE41_COMB4, SSE41_COMB1, SSE41_STORE4_OPAQUE_ALL, SSE41_STORE4_OPAQUE_PART, SSE41_STORE1_OPAQUE, 30,  2, SSE41_INIT_COMB_YES, SSE41_ROW_COMB_YES, SSE41_STEP_UV_MEM)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_opaque_lin2048_nc_less, SSE41_NC4,   "",          SSE41_STORE4_OPAQUE_ALL, SSE41_STORE4_OPAQUE_PART, SSE41_STORE1_OPAQUE, 21, 11, SSE41_INIT_COMB_NO,  SSE41_ROW_COMB_NO,  SSE41_STEP_UV_REG)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_opaque_lin1024_nc_less, SSE41_NC4,   "",          SSE41_STORE4_OPAQUE_ALL, SSE41_STORE4_OPAQUE_PART, SSE41_STORE1_OPAQUE, 22, 10, SSE41_INIT_COMB_NO,  SSE41_ROW_COMB_NO,  SSE41_STEP_UV_REG)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_opaque_lin512_nc_less,  SSE41_NC4,   "",          SSE41_STORE4_OPAQUE_ALL, SSE41_STORE4_OPAQUE_PART, SSE41_STORE1_OPAQUE, 23,  9, SSE41_INIT_COMB_NO,  SSE41_ROW_COMB_NO,  SSE41_STEP_UV_REG)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_opaque_lin256_nc_less,  SSE41_NC4,   "",          SSE41_STORE4_OPAQUE_ALL, SSE41_STORE4_OPAQUE_PART, SSE41_STORE1_OPAQUE, 24,  8, SSE41_INIT_COMB_NO,  SSE41_ROW_COMB_NO,  SSE41_STEP_UV_REG)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_opaque_lin128_nc_less,  SSE41_NC4,   "",          SSE41_STORE4_OPAQUE_ALL, SSE41_STORE4_OPAQUE_PART, SSE41_STORE1_OPAQUE, 25,  7, SSE41_INIT_COMB_NO,  SSE41_ROW_COMB_NO,  SSE41_STEP_UV_REG)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_opaque_lin64_nc_less,   SSE41_NC4,   "",          SSE41_STORE4_OPAQUE_ALL, SSE41_STORE4_OPAQUE_PART, SSE41_STORE1_OPAQUE, 26,  6, SSE41_INIT_COMB_NO,  SSE41_ROW_COMB_NO,  SSE41_STEP_UV_REG)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_opaque_lin32_nc_less,   SSE41_NC4,   "",          SSE41_STORE4_OPAQUE_ALL, SSE41_STORE4_OPAQUE_PART, SSE41_STORE1_OPAQUE, 27,  5, SSE41_INIT_COMB_NO,  SSE41_ROW_COMB_NO,  SSE41_STEP_UV_REG)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_opaque_lin16_nc_less,   SSE41_NC4,   "",          SSE41_STORE4_OPAQUE_ALL, SSE41_STORE4_OPAQUE_PART, SSE41_STORE1_OPAQUE, 28,  4, SSE41_INIT_COMB_NO,  SSE41_ROW_COMB_NO,  SSE41_STEP_UV_REG)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_opaque_lin8_nc_less,    SSE41_NC4,   "",          SSE41_STORE4_OPAQUE_ALL, SSE41_STORE4_OPAQUE_PART, SSE41_STORE1_OPAQUE, 29,  3, SSE41_INIT_COMB_NO,  SSE41_ROW_COMB_NO,  SSE41_STEP_UV_REG)
SSE41_DEFINE_LIN_ASM_LEAF(sse41_leaf_opaque_lin4_nc_less,    SSE41_NC4,   "",          SSE41_STORE4_OPAQUE_ALL, SSE41_STORE4_OPAQUE_PART, SSE41_STORE1_OPAQUE, 30,  2, SSE41_INIT_COMB_NO,  SSE41_ROW_COMB_NO,  SSE41_STEP_UV_REG)

SSE41_DEFINE_MORT_ASM_LEAF(sse41_leaf_add_mort2048_less,       SSE41_COMB4, SSE41_COMB1, SSE41_STORE4_ADD_ALL,    SSE41_STORE4_ADD_PART,    SSE41_STORE1_ADD,    21, SSE41_MORT_DILATE2048, 0x00130013, SSE41_INIT_COMB_YES, SSE41_ROW_COMB_YES, SSE41_STEP_UV_MEM)
SSE41_DEFINE_MORT_ASM_LEAF(sse41_leaf_add_mort1024_less,       SSE41_COMB4, SSE41_COMB1, SSE41_STORE4_ADD_ALL,    SSE41_STORE4_ADD_PART,    SSE41_STORE1_ADD,    22, SSE41_MORT_DILATE1024, 0x00050005, SSE41_INIT_COMB_YES, SSE41_ROW_COMB_YES, SSE41_STEP_UV_MEM)
SSE41_DEFINE_MORT_ASM_LEAF(sse41_leaf_add_mort512_less,        SSE41_COMB4, SSE41_COMB1, SSE41_STORE4_ADD_ALL,    SSE41_STORE4_ADD_PART,    SSE41_STORE1_ADD,    23, SSE41_MORT_DILATE512,  0x00050005, SSE41_INIT_COMB_YES, SSE41_ROW_COMB_YES, SSE41_STEP_UV_MEM)
SSE41_DEFINE_MORT_ASM_LEAF(sse41_leaf_add_mort256_less,        SSE41_COMB4, SSE41_COMB1, SSE41_STORE4_ADD_ALL,    SSE41_STORE4_ADD_PART,    SSE41_STORE1_ADD,    24, SSE41_MORT_DILATE256,  0x00050005, SSE41_INIT_COMB_YES, SSE41_ROW_COMB_YES, SSE41_STEP_UV_MEM)
SSE41_DEFINE_MORT_ASM_LEAF(sse41_leaf_add_mort2048_nc_less,    SSE41_NC4,   "",          SSE41_STORE4_ADD_ALL,    SSE41_STORE4_ADD_PART,    SSE41_STORE1_ADD,    21, SSE41_MORT_DILATE2048, 0x00130013, SSE41_INIT_COMB_NO,  SSE41_ROW_COMB_NO,  SSE41_STEP_UV_REG)
SSE41_DEFINE_MORT_ASM_LEAF(sse41_leaf_add_mort1024_nc_less,    SSE41_NC4,   "",          SSE41_STORE4_ADD_ALL,    SSE41_STORE4_ADD_PART,    SSE41_STORE1_ADD,    22, SSE41_MORT_DILATE1024, 0x00050005, SSE41_INIT_COMB_NO,  SSE41_ROW_COMB_NO,  SSE41_STEP_UV_REG)
SSE41_DEFINE_MORT_ASM_LEAF(sse41_leaf_add_mort512_nc_less,     SSE41_NC4,   "",          SSE41_STORE4_ADD_ALL,    SSE41_STORE4_ADD_PART,    SSE41_STORE1_ADD,    23, SSE41_MORT_DILATE512,  0x00050005, SSE41_INIT_COMB_NO,  SSE41_ROW_COMB_NO,  SSE41_STEP_UV_REG)
SSE41_DEFINE_MORT_ASM_LEAF(sse41_leaf_add_mort256_nc_less,     SSE41_NC4,   "",          SSE41_STORE4_ADD_ALL,    SSE41_STORE4_ADD_PART,    SSE41_STORE1_ADD,    24, SSE41_MORT_DILATE256,  0x00050005, SSE41_INIT_COMB_NO,  SSE41_ROW_COMB_NO,  SSE41_STEP_UV_REG)
SSE41_DEFINE_MORT_ASM_LEAF(sse41_leaf_opaque_mort2048_less,    SSE41_COMB4, SSE41_COMB1, SSE41_STORE4_OPAQUE_ALL, SSE41_STORE4_OPAQUE_PART, SSE41_STORE1_OPAQUE, 21, SSE41_MORT_DILATE2048, 0x00130013, SSE41_INIT_COMB_YES, SSE41_ROW_COMB_YES, SSE41_STEP_UV_MEM)
SSE41_DEFINE_MORT_ASM_LEAF(sse41_leaf_opaque_mort1024_less,    SSE41_COMB4, SSE41_COMB1, SSE41_STORE4_OPAQUE_ALL, SSE41_STORE4_OPAQUE_PART, SSE41_STORE1_OPAQUE, 22, SSE41_MORT_DILATE1024, 0x00050005, SSE41_INIT_COMB_YES, SSE41_ROW_COMB_YES, SSE41_STEP_UV_MEM)
SSE41_DEFINE_MORT_ASM_LEAF(sse41_leaf_opaque_mort512_less,     SSE41_COMB4, SSE41_COMB1, SSE41_STORE4_OPAQUE_ALL, SSE41_STORE4_OPAQUE_PART, SSE41_STORE1_OPAQUE, 23, SSE41_MORT_DILATE512,  0x00050005, SSE41_INIT_COMB_YES, SSE41_ROW_COMB_YES, SSE41_STEP_UV_MEM)
SSE41_DEFINE_MORT_ASM_LEAF(sse41_leaf_opaque_mort256_less,     SSE41_COMB4, SSE41_COMB1, SSE41_STORE4_OPAQUE_ALL, SSE41_STORE4_OPAQUE_PART, SSE41_STORE1_OPAQUE, 24, SSE41_MORT_DILATE256,  0x00050005, SSE41_INIT_COMB_YES, SSE41_ROW_COMB_YES, SSE41_STEP_UV_MEM)
SSE41_DEFINE_MORT_ASM_LEAF(sse41_leaf_opaque_mort2048_nc_less, SSE41_NC4,   "",          SSE41_STORE4_OPAQUE_ALL, SSE41_STORE4_OPAQUE_PART, SSE41_STORE1_OPAQUE, 21, SSE41_MORT_DILATE2048, 0x00130013, SSE41_INIT_COMB_NO,  SSE41_ROW_COMB_NO,  SSE41_STEP_UV_REG)
SSE41_DEFINE_MORT_ASM_LEAF(sse41_leaf_opaque_mort1024_nc_less, SSE41_NC4,   "",          SSE41_STORE4_OPAQUE_ALL, SSE41_STORE4_OPAQUE_PART, SSE41_STORE1_OPAQUE, 22, SSE41_MORT_DILATE1024, 0x00050005, SSE41_INIT_COMB_NO,  SSE41_ROW_COMB_NO,  SSE41_STEP_UV_REG)
SSE41_DEFINE_MORT_ASM_LEAF(sse41_leaf_opaque_mort512_nc_less,  SSE41_NC4,   "",          SSE41_STORE4_OPAQUE_ALL, SSE41_STORE4_OPAQUE_PART, SSE41_STORE1_OPAQUE, 23, SSE41_MORT_DILATE512,  0x00050005, SSE41_INIT_COMB_NO,  SSE41_ROW_COMB_NO,  SSE41_STEP_UV_REG)
SSE41_DEFINE_MORT_ASM_LEAF(sse41_leaf_opaque_mort256_nc_less,  SSE41_NC4,   "",          SSE41_STORE4_OPAQUE_ALL, SSE41_STORE4_OPAQUE_PART, SSE41_STORE1_OPAQUE, 24, SSE41_MORT_DILATE256,  0x00050005, SSE41_INIT_COMB_NO,  SSE41_ROW_COMB_NO,  SSE41_STEP_UV_REG)

#else /* !__i386__ (x86_64 Windows XP x64 + 64-bit host tests) */

static __inline __m128i sse41_morton_dilate4(__m128i x4, int needHi)
{
    if (needHi) {
        x4 = _mm_and_si128(_mm_or_si128(x4, _mm_slli_epi32(x4, 8)), _mm_set1_epi32(0x00FF00FF));
    }
    x4 = _mm_and_si128(_mm_or_si128(x4, _mm_slli_epi32(x4, 4)), _mm_set1_epi32(0x0F0F0F0F));
    x4 = _mm_and_si128(_mm_or_si128(x4, _mm_slli_epi32(x4, 2)), _mm_set1_epi32(0x33333333));
    x4 = _mm_and_si128(_mm_or_si128(x4, _mm_slli_epi32(x4, 1)), _mm_set1_epi32(0x55555555));
    return x4;
}

static __inline __attribute__((always_inline)) void sse41_leaf_lin_body(
    IGFXGL_MMX_ASM_ARGS *a,
    int      isAdd,
    int      identComb,
    int      uShift,
    int      vShift,
    uint32_t vMask)
{
    const uint32_t *tex = a->texPx;
    const uint8_t *rc = a->rowCur;
    const uint8_t *re = a->rowEnd;
    const uint32_t stride = a->rowStride;
    const int isVrow = (stride == (uint32_t)sizeof(IGFXGL_MMX_ASM_VROW));
    const uintptr_t cMinusZ = a->cMinusZ;
    const int32_t dz6 = a->dz6;
    const uint32_t du16 = a->du16;
    const uint32_t dv16 = a->dv16;
    const __m128i zStep4 = _mm_set1_epi32((int)((uint32_t)dz6 * 4u));
    const __m128i zOff = _mm_setr_epi32(
        0, dz6, (int)((uint32_t)dz6 * 2u), (int)((uint32_t)dz6 * 3u));
    const __m128i uOff = _mm_setr_epi32(
        0, (int)du16, (int)(du16 * 2u), (int)(du16 * 3u));
    const __m128i vOff = _mm_setr_epi32(
        0, (int)dv16, (int)(dv16 * 2u), (int)(dv16 * 3u));
    const __m128i uStep4 = _mm_set1_epi32((int)(du16 * 4u));
    const __m128i vStep4 = _mm_set1_epi32((int)(dv16 * 4u));
    const __m128i vMask4 = _mm_set1_epi32((int)vMask);
    const __m128i zero = _mm_setzero_si128();
    __m128i cmul128 = _mm_setzero_si128();
    __m128i cadd128 = _mm_setzero_si128();
    uint16_t cm16[4] = { 0u, 0u, 0u, 0u };
    uint16_t ca16[4] = { 0u, 0u, 0u, 0u };

    if (!identComb && !isVrow) {
        uint64_t cm = a->cmul, ca = a->cadd;
        cmul128 = _mm_set1_epi64x((long long)cm);
        cadd128 = _mm_set1_epi64x((long long)ca);
        cm16[0] = (uint16_t)(cm & 0xFFFFu);
        cm16[1] = (uint16_t)((cm >> 16) & 0xFFFFu);
        cm16[2] = (uint16_t)((cm >> 32) & 0xFFFFu);
        cm16[3] = (uint16_t)((cm >> 48) & 0xFFFFu);
        ca16[0] = (uint16_t)(ca & 0xFFFFu);
        ca16[1] = (uint16_t)((ca >> 16) & 0xFFFFu);
        ca16[2] = (uint16_t)((ca >> 32) & 0xFFFFu);
        ca16[3] = (uint16_t)((ca >> 48) & 0xFFFFu);
    }

    while (rc < re) {
        const IGFXGL_MMX_ASM_ROW *row = (const IGFXGL_MMX_ASM_ROW *)rc;
        uint32_t *zPtr = row->zDst;
        uint32_t *zEnd = row->zEnd;
        uint32_t *cPtr = (uint32_t *)((uintptr_t)zPtr + cMinusZ);
        uint32_t z6U = (uint32_t)row->z6;
        uint32_t u = row->u16;
        uint32_t v = row->v16;
        __m128i z4 = _mm_add_epi32(_mm_set1_epi32((int)z6U), zOff);
        __m128i u4 = _mm_add_epi32(_mm_set1_epi32((int)u), uOff);
        __m128i v4 = _mm_add_epi32(_mm_set1_epi32((int)v), vOff);

        if (!identComb && isVrow) {
            const IGFXGL_MMX_ASM_VROW *vr = (const IGFXGL_MMX_ASM_VROW *)rc;
            uint64_t cm = vr->cmul, ca = vr->cadd;
            cmul128 = _mm_set1_epi64x((long long)cm);
            cadd128 = _mm_set1_epi64x((long long)ca);
            cm16[0] = (uint16_t)(cm & 0xFFFFu);
            cm16[1] = (uint16_t)((cm >> 16) & 0xFFFFu);
            cm16[2] = (uint16_t)((cm >> 32) & 0xFFFFu);
            cm16[3] = (uint16_t)((cm >> 48) & 0xFFFFu);
            ca16[0] = (uint16_t)(ca & 0xFFFFu);
            ca16[1] = (uint16_t)((ca >> 16) & 0xFFFFu);
            ca16[2] = (uint16_t)((ca >> 32) & 0xFFFFu);
            ca16[3] = (uint16_t)((ca >> 48) & 0xFFFFu);
        }

        while ((size_t)(zEnd - zPtr) >= 4u) {
            __m128i zCur4 = _mm_srli_epi32(z4, 6);
            __m128i zBuf4 = _mm_loadu_si128((const __m128i *)zPtr);
            __m128i pass = _mm_cmpgt_epi32(zBuf4, zCur4);
            int mask = _mm_movemask_ps(_mm_castsi128_ps(pass));
            if (mask != 0) {
                __m128i idx4 = _mm_or_si128(_mm_srli_epi32(u4, uShift),
                                            _mm_and_si128(_mm_srli_epi32(v4, vShift), vMask4));
                uint32_t i0 = (uint32_t)_mm_cvtsi128_si32(idx4);
                uint32_t i1 = (uint32_t)_mm_cvtsi128_si32(_mm_shuffle_epi32(idx4, 0x55));
                uint32_t i2 = (uint32_t)_mm_cvtsi128_si32(_mm_shuffle_epi32(idx4, 0xAA));
                uint32_t i3 = (uint32_t)_mm_cvtsi128_si32(_mm_shuffle_epi32(idx4, 0xFF));
                __m128i t4 = sse41_pack4_u32(tex[i0], tex[i1], tex[i2], tex[i3]);
                __m128i src4;
                if (!identComb) {
                    __m128i lo = _mm_srli_epi16(
                        _mm_add_epi16(_mm_mullo_epi16(_mm_unpacklo_epi8(t4, zero), cmul128), cadd128), 8);
                    __m128i hi = _mm_srli_epi16(
                        _mm_add_epi16(_mm_mullo_epi16(_mm_unpackhi_epi8(t4, zero), cmul128), cadd128), 8);
                    src4 = _mm_packus_epi16(lo, hi);
                } else {
                    src4 = t4;
                }
                if (isAdd) {
                    __m128i dst4 = _mm_loadu_si128((const __m128i *)cPtr);
                    if (mask == 0xF) {
                        _mm_storeu_si128((__m128i *)cPtr, _mm_adds_epu8(dst4, src4));
                        _mm_storeu_si128((__m128i *)zPtr, zCur4);
                    } else {
                        _mm_storeu_si128((__m128i *)cPtr, _mm_adds_epu8(dst4, _mm_and_si128(src4, pass)));
                        _mm_storeu_si128((__m128i *)zPtr, sse41_blend_mask(zBuf4, zCur4, pass));
                    }
                } else if (mask == 0xF) {
                    _mm_storeu_si128((__m128i *)cPtr, src4);
                    _mm_storeu_si128((__m128i *)zPtr, zCur4);
                } else {
                    __m128i oldC = _mm_loadu_si128((const __m128i *)cPtr);
                    _mm_storeu_si128((__m128i *)cPtr, sse41_blend_mask(oldC, src4, pass));
                    _mm_storeu_si128((__m128i *)zPtr, sse41_blend_mask(zBuf4, zCur4, pass));
                }
            }
            u4 = _mm_add_epi32(u4, uStep4);
            v4 = _mm_add_epi32(v4, vStep4);
            z4 = _mm_add_epi32(z4, zStep4);
            zPtr += 4;
            cPtr += 4;
            z6U += (uint32_t)dz6 * 4u;
            u += du16 * 4u;
            v += dv16 * 4u;
        }
        while (zPtr < zEnd) {
            uint32_t zCur = z6U >> 6;
            if (zCur < *zPtr) {
                uint32_t t = tex[((v >> vShift) & vMask) | (u >> uShift)];
                uint32_t s = identComb ? t : sse41_comb_px1(t, cm16, ca16);
                *cPtr = isAdd ? sse41_add_sat_px1(*cPtr, s) : s;
                *zPtr = zCur;
            }
            u += du16;
            v += dv16;
            z6U += (uint32_t)dz6;
            zPtr++;
            cPtr++;
        }
        rc += stride;
    }
}

static __inline __attribute__((always_inline)) void sse41_leaf_mort_sq_body(
    IGFXGL_MMX_ASM_ARGS *a,
    int isAdd,
    int identComb,
    int mShift,
    int needHi)
{
    const uint32_t *tex = a->texPx;
    const uint8_t *rc = a->rowCur;
    const uint8_t *re = a->rowEnd;
    const uint32_t stride = a->rowStride;
    const int isVrow = (stride == (uint32_t)sizeof(IGFXGL_MMX_ASM_VROW));
    const uintptr_t cMinusZ = a->cMinusZ;
    const int32_t dz6 = a->dz6;
    const uint32_t wMask = a->wMask;
    const uint32_t du16 = a->du16;
    const uint32_t dv16 = a->dv16;
    const __m128i zStep4 = _mm_set1_epi32((int)((uint32_t)dz6 * 4u));
    const __m128i zOff = _mm_setr_epi32(
        0, dz6, (int)((uint32_t)dz6 * 2u), (int)((uint32_t)dz6 * 3u));
    const __m128i uOff = _mm_setr_epi32(
        0, (int)du16, (int)(du16 * 2u), (int)(du16 * 3u));
    const __m128i vOff = _mm_setr_epi32(
        0, (int)dv16, (int)(dv16 * 2u), (int)(dv16 * 3u));
    const __m128i uStep4 = _mm_set1_epi32((int)(du16 * 4u));
    const __m128i vStep4 = _mm_set1_epi32((int)(dv16 * 4u));
    const __m128i zero = _mm_setzero_si128();
    __m128i cmul128 = _mm_setzero_si128();
    __m128i cadd128 = _mm_setzero_si128();
    uint16_t cm16[4] = { 0u, 0u, 0u, 0u };
    uint16_t ca16[4] = { 0u, 0u, 0u, 0u };

    if (!identComb && !isVrow) {
        uint64_t cm = a->cmul, ca = a->cadd;
        cmul128 = _mm_set1_epi64x((long long)cm);
        cadd128 = _mm_set1_epi64x((long long)ca);
        cm16[0] = (uint16_t)(cm & 0xFFFFu);
        cm16[1] = (uint16_t)((cm >> 16) & 0xFFFFu);
        cm16[2] = (uint16_t)((cm >> 32) & 0xFFFFu);
        cm16[3] = (uint16_t)((cm >> 48) & 0xFFFFu);
        ca16[0] = (uint16_t)(ca & 0xFFFFu);
        ca16[1] = (uint16_t)((ca >> 16) & 0xFFFFu);
        ca16[2] = (uint16_t)((ca >> 32) & 0xFFFFu);
        ca16[3] = (uint16_t)((ca >> 48) & 0xFFFFu);
    }

    while (rc < re) {
        const IGFXGL_MMX_ASM_ROW *row = (const IGFXGL_MMX_ASM_ROW *)rc;
        uint32_t *zPtr = row->zDst;
        uint32_t *zEnd = row->zEnd;
        uint32_t *cPtr = (uint32_t *)((uintptr_t)zPtr + cMinusZ);
        uint32_t z6U = (uint32_t)row->z6;
        uint32_t u = row->u16;
        uint32_t v = row->v16;
        __m128i z4 = _mm_add_epi32(_mm_set1_epi32((int)z6U), zOff);
        __m128i u4 = _mm_add_epi32(_mm_set1_epi32((int)u), uOff);
        __m128i v4 = _mm_add_epi32(_mm_set1_epi32((int)v), vOff);

        if (!identComb && isVrow) {
            const IGFXGL_MMX_ASM_VROW *vr = (const IGFXGL_MMX_ASM_VROW *)rc;
            uint64_t cm = vr->cmul, ca = vr->cadd;
            cmul128 = _mm_set1_epi64x((long long)cm);
            cadd128 = _mm_set1_epi64x((long long)ca);
            cm16[0] = (uint16_t)(cm & 0xFFFFu);
            cm16[1] = (uint16_t)((cm >> 16) & 0xFFFFu);
            cm16[2] = (uint16_t)((cm >> 32) & 0xFFFFu);
            cm16[3] = (uint16_t)((cm >> 48) & 0xFFFFu);
            ca16[0] = (uint16_t)(ca & 0xFFFFu);
            ca16[1] = (uint16_t)((ca >> 16) & 0xFFFFu);
            ca16[2] = (uint16_t)((ca >> 32) & 0xFFFFu);
            ca16[3] = (uint16_t)((ca >> 48) & 0xFFFFu);
        }

        while ((size_t)(zEnd - zPtr) >= 4u) {
            __m128i zCur4 = _mm_srli_epi32(z4, 6);
            __m128i zBuf4 = _mm_loadu_si128((const __m128i *)zPtr);
            __m128i pass = _mm_cmpgt_epi32(zBuf4, zCur4);
            int mask = _mm_movemask_ps(_mm_castsi128_ps(pass));
            if (mask != 0) {
                __m128i mx4 = sse41_morton_dilate4(_mm_srli_epi32(u4, mShift), needHi);
                __m128i my4 = sse41_morton_dilate4(_mm_srli_epi32(v4, mShift), needHi);
                __m128i idx4 = _mm_or_si128(mx4, _mm_slli_epi32(my4, 1));
                uint32_t i0 = (uint32_t)_mm_cvtsi128_si32(idx4);
                uint32_t i1 = (uint32_t)_mm_cvtsi128_si32(_mm_shuffle_epi32(idx4, 0x55));
                uint32_t i2 = (uint32_t)_mm_cvtsi128_si32(_mm_shuffle_epi32(idx4, 0xAA));
                uint32_t i3 = (uint32_t)_mm_cvtsi128_si32(_mm_shuffle_epi32(idx4, 0xFF));
                __m128i t4 = sse41_pack4_u32(tex[i0], tex[i1], tex[i2], tex[i3]);
                __m128i src4;
                if (!identComb) {
                    __m128i lo = _mm_srli_epi16(
                        _mm_add_epi16(_mm_mullo_epi16(_mm_unpacklo_epi8(t4, zero), cmul128), cadd128), 8);
                    __m128i hi = _mm_srli_epi16(
                        _mm_add_epi16(_mm_mullo_epi16(_mm_unpackhi_epi8(t4, zero), cmul128), cadd128), 8);
                    src4 = _mm_packus_epi16(lo, hi);
                } else {
                    src4 = t4;
                }
                if (isAdd) {
                    __m128i dst4 = _mm_loadu_si128((const __m128i *)cPtr);
                    if (mask == 0xF) {
                        _mm_storeu_si128((__m128i *)cPtr, _mm_adds_epu8(dst4, src4));
                        _mm_storeu_si128((__m128i *)zPtr, zCur4);
                    } else {
                        _mm_storeu_si128((__m128i *)cPtr, _mm_adds_epu8(dst4, _mm_and_si128(src4, pass)));
                        _mm_storeu_si128((__m128i *)zPtr, sse41_blend_mask(zBuf4, zCur4, pass));
                    }
                } else if (mask == 0xF) {
                    _mm_storeu_si128((__m128i *)cPtr, src4);
                    _mm_storeu_si128((__m128i *)zPtr, zCur4);
                } else {
                    __m128i oldC = _mm_loadu_si128((const __m128i *)cPtr);
                    _mm_storeu_si128((__m128i *)cPtr, sse41_blend_mask(oldC, src4, pass));
                    _mm_storeu_si128((__m128i *)zPtr, sse41_blend_mask(zBuf4, zCur4, pass));
                }
            }
            u4 = _mm_add_epi32(u4, uStep4);
            v4 = _mm_add_epi32(v4, vStep4);
            z4 = _mm_add_epi32(z4, zStep4);
            zPtr += 4;
            cPtr += 4;
            z6U += (uint32_t)dz6 * 4u;
            u += du16 * 4u;
            v += dv16 * 4u;
        }
        while (zPtr < zEnd) {
            uint32_t zCur = z6U >> 6;
            if (zCur < *zPtr) {
                uint32_t t = tex[igfxgl_morton10[(u >> mShift) & wMask] |
                                 (igfxgl_morton10[(v >> mShift) & wMask] << 1)];
                uint32_t s = identComb ? t : sse41_comb_px1(t, cm16, ca16);
                *cPtr = isAdd ? sse41_add_sat_px1(*cPtr, s) : s;
                *zPtr = zCur;
            }
            u += du16;
            v += dv16;
            z6U += (uint32_t)dz6;
            zPtr++;
            cPtr++;
        }
        rc += stride;
    }
}

#define SSE41_DEF_LIN_C(name, isAdd, identComb, uSh, vSh, vMsk) \
    static __attribute__((noinline)) void name(IGFXGL_MMX_ASM_ARGS *a) { \
        sse41_leaf_lin_body(a, (isAdd), (identComb), (uSh), (vSh), (vMsk)); \
    }
#define SSE41_DEF_MORT_C(name, isAdd, identComb, mSh, needHi) \
    static __attribute__((noinline)) void name(IGFXGL_MMX_ASM_ARGS *a) { \
        sse41_leaf_mort_sq_body(a, (isAdd), (identComb), (mSh), (needHi)); \
    }

SSE41_DEF_LIN_C(sse41_leaf_add_lin2048_less,       1, 0, 21, 10, 2047u << 11)
SSE41_DEF_LIN_C(sse41_leaf_add_lin1024_less,       1, 0, 22, 12, 1023u << 10)
SSE41_DEF_LIN_C(sse41_leaf_add_lin512_less,        1, 0, 23, 14,  511u << 9)
SSE41_DEF_LIN_C(sse41_leaf_add_lin256_less,        1, 0, 24, 16,  255u << 8)
SSE41_DEF_LIN_C(sse41_leaf_add_lin128_less,        1, 0, 25, 18,  127u << 7)
SSE41_DEF_LIN_C(sse41_leaf_add_lin64_less,         1, 0, 26, 20,   63u << 6)
SSE41_DEF_LIN_C(sse41_leaf_add_lin32_less,         1, 0, 27, 22,   31u << 5)
SSE41_DEF_LIN_C(sse41_leaf_add_lin16_less,         1, 0, 28, 24,   15u << 4)
SSE41_DEF_LIN_C(sse41_leaf_add_lin8_less,          1, 0, 29, 26,    7u << 3)
SSE41_DEF_LIN_C(sse41_leaf_add_lin4_less,          1, 0, 30, 28,    3u << 2)
SSE41_DEF_LIN_C(sse41_leaf_add_lin2048_nc_less,    1, 1, 21, 10, 2047u << 11)
SSE41_DEF_LIN_C(sse41_leaf_add_lin1024_nc_less,    1, 1, 22, 12, 1023u << 10)
SSE41_DEF_LIN_C(sse41_leaf_add_lin512_nc_less,     1, 1, 23, 14,  511u << 9)
SSE41_DEF_LIN_C(sse41_leaf_add_lin256_nc_less,     1, 1, 24, 16,  255u << 8)
SSE41_DEF_LIN_C(sse41_leaf_add_lin128_nc_less,     1, 1, 25, 18,  127u << 7)
SSE41_DEF_LIN_C(sse41_leaf_add_lin64_nc_less,      1, 1, 26, 20,   63u << 6)
SSE41_DEF_LIN_C(sse41_leaf_add_lin32_nc_less,      1, 1, 27, 22,   31u << 5)
SSE41_DEF_LIN_C(sse41_leaf_add_lin16_nc_less,      1, 1, 28, 24,   15u << 4)
SSE41_DEF_LIN_C(sse41_leaf_add_lin8_nc_less,       1, 1, 29, 26,    7u << 3)
SSE41_DEF_LIN_C(sse41_leaf_add_lin4_nc_less,       1, 1, 30, 28,    3u << 2)
SSE41_DEF_LIN_C(sse41_leaf_opaque_lin2048_less,    0, 0, 21, 10, 2047u << 11)
SSE41_DEF_LIN_C(sse41_leaf_opaque_lin1024_less,    0, 0, 22, 12, 1023u << 10)
SSE41_DEF_LIN_C(sse41_leaf_opaque_lin512_less,     0, 0, 23, 14,  511u << 9)
SSE41_DEF_LIN_C(sse41_leaf_opaque_lin256_less,     0, 0, 24, 16,  255u << 8)
SSE41_DEF_LIN_C(sse41_leaf_opaque_lin128_less,     0, 0, 25, 18,  127u << 7)
SSE41_DEF_LIN_C(sse41_leaf_opaque_lin64_less,      0, 0, 26, 20,   63u << 6)
SSE41_DEF_LIN_C(sse41_leaf_opaque_lin32_less,      0, 0, 27, 22,   31u << 5)
SSE41_DEF_LIN_C(sse41_leaf_opaque_lin16_less,      0, 0, 28, 24,   15u << 4)
SSE41_DEF_LIN_C(sse41_leaf_opaque_lin8_less,       0, 0, 29, 26,    7u << 3)
SSE41_DEF_LIN_C(sse41_leaf_opaque_lin4_less,       0, 0, 30, 28,    3u << 2)
SSE41_DEF_LIN_C(sse41_leaf_opaque_lin2048_nc_less, 0, 1, 21, 10, 2047u << 11)
SSE41_DEF_LIN_C(sse41_leaf_opaque_lin1024_nc_less, 0, 1, 22, 12, 1023u << 10)
SSE41_DEF_LIN_C(sse41_leaf_opaque_lin512_nc_less,  0, 1, 23, 14,  511u << 9)
SSE41_DEF_LIN_C(sse41_leaf_opaque_lin256_nc_less,  0, 1, 24, 16,  255u << 8)
SSE41_DEF_LIN_C(sse41_leaf_opaque_lin128_nc_less,  0, 1, 25, 18,  127u << 7)
SSE41_DEF_LIN_C(sse41_leaf_opaque_lin64_nc_less,   0, 1, 26, 20,   63u << 6)
SSE41_DEF_LIN_C(sse41_leaf_opaque_lin32_nc_less,   0, 1, 27, 22,   31u << 5)
SSE41_DEF_LIN_C(sse41_leaf_opaque_lin16_nc_less,   0, 1, 28, 24,   15u << 4)
SSE41_DEF_LIN_C(sse41_leaf_opaque_lin8_nc_less,    0, 1, 29, 26,    7u << 3)
SSE41_DEF_LIN_C(sse41_leaf_opaque_lin4_nc_less,    0, 1, 30, 28,    3u << 2)

SSE41_DEF_MORT_C(sse41_leaf_add_mort2048_less,       1, 0, 21, 1)
SSE41_DEF_MORT_C(sse41_leaf_add_mort1024_less,       1, 0, 22, 1)
SSE41_DEF_MORT_C(sse41_leaf_add_mort512_less,        1, 0, 23, 1)
SSE41_DEF_MORT_C(sse41_leaf_add_mort256_less,        1, 0, 24, 0)
SSE41_DEF_MORT_C(sse41_leaf_add_mort2048_nc_less,    1, 1, 21, 1)
SSE41_DEF_MORT_C(sse41_leaf_add_mort1024_nc_less,    1, 1, 22, 1)
SSE41_DEF_MORT_C(sse41_leaf_add_mort512_nc_less,     1, 1, 23, 1)
SSE41_DEF_MORT_C(sse41_leaf_add_mort256_nc_less,     1, 1, 24, 0)
SSE41_DEF_MORT_C(sse41_leaf_opaque_mort2048_less,    0, 0, 21, 1)
SSE41_DEF_MORT_C(sse41_leaf_opaque_mort1024_less,    0, 0, 22, 1)
SSE41_DEF_MORT_C(sse41_leaf_opaque_mort512_less,     0, 0, 23, 1)
SSE41_DEF_MORT_C(sse41_leaf_opaque_mort256_less,     0, 0, 24, 0)
SSE41_DEF_MORT_C(sse41_leaf_opaque_mort2048_nc_less, 0, 1, 21, 1)
SSE41_DEF_MORT_C(sse41_leaf_opaque_mort1024_nc_less, 0, 1, 22, 1)
SSE41_DEF_MORT_C(sse41_leaf_opaque_mort512_nc_less,  0, 1, 23, 1)
SSE41_DEF_MORT_C(sse41_leaf_opaque_mort256_nc_less,  0, 1, 24, 0)

#undef SSE41_DEF_MORT_C
#undef SSE41_DEF_LIN_C
#endif

static __inline __attribute__((always_inline)) void sse41_leaf_gen_body(
    IGFXGL_MMX_ASM_ARGS *a,
    int isAdd,
    int identComb,
    int useMorton)
{
    const uint32_t *tex = a->texPx;
    const uint8_t *rc = a->rowCur;
    const uint8_t *re = a->rowEnd;
    const uint32_t stride = a->rowStride;
    const int isVrow = (stride == (uint32_t)sizeof(IGFXGL_MMX_ASM_VROW));
    const uintptr_t cMinusZ = a->cMinusZ;
    const int32_t dz6 = a->dz6;
    const uint32_t wMask = a->wMask;
    const uint32_t hMask = a->hMask;
    const uint32_t wShift = a->wShift;
    const uint32_t du16 = a->du16;
    const uint32_t dv16 = a->dv16;
    const uint32_t du4 = du16 * 4u;
    const uint32_t dv4 = dv16 * 4u;
    const __m128i zStep4 = _mm_set1_epi32((int)((uint32_t)dz6 * 4u));
    const __m128i zOff = _mm_setr_epi32(
        0, dz6, (int)((uint32_t)dz6 * 2u), (int)((uint32_t)dz6 * 3u));
    const __m128i negOne = _mm_set1_epi32(-1);
    const __m128i zero = _mm_setzero_si128();
    __m128i cmul128 = _mm_setzero_si128();
    __m128i cadd128 = _mm_setzero_si128();
    uint16_t cm16[4] = { 0u, 0u, 0u, 0u };
    uint16_t ca16[4] = { 0u, 0u, 0u, 0u };

    if (!identComb && !isVrow) {
        uint64_t cm = a->cmul, ca = a->cadd;
        __m128i cm64 = _mm_set_epi32(0, 0, (int)(uint32_t)(cm >> 32), (int)(uint32_t)cm);
        __m128i ca64 = _mm_set_epi32(0, 0, (int)(uint32_t)(ca >> 32), (int)(uint32_t)ca);
        cmul128 = _mm_unpacklo_epi64(cm64, cm64);
        cadd128 = _mm_unpacklo_epi64(ca64, ca64);
        cm16[0] = (uint16_t)(cm & 0xFFFFu);
        cm16[1] = (uint16_t)((cm >> 16) & 0xFFFFu);
        cm16[2] = (uint16_t)((cm >> 32) & 0xFFFFu);
        cm16[3] = (uint16_t)((cm >> 48) & 0xFFFFu);
        ca16[0] = (uint16_t)(ca & 0xFFFFu);
        ca16[1] = (uint16_t)((ca >> 16) & 0xFFFFu);
        ca16[2] = (uint16_t)((ca >> 32) & 0xFFFFu);
        ca16[3] = (uint16_t)((ca >> 48) & 0xFFFFu);
    }

    while (rc < re) {
        const IGFXGL_MMX_ASM_ROW *row = (const IGFXGL_MMX_ASM_ROW *)rc;
        uint32_t *zPtr = row->zDst;
        uint32_t *zEnd = row->zEnd;
        uint32_t *cPtr = (uint32_t *)((uintptr_t)zPtr + cMinusZ);
        uint32_t z6U = (uint32_t)row->z6;
        uint32_t u = row->u16;
        uint32_t v = row->v16;
        __m128i z4 = _mm_add_epi32(_mm_set1_epi32((int)z6U), zOff);

        if (!identComb && isVrow) {
            const IGFXGL_MMX_ASM_VROW *vr = (const IGFXGL_MMX_ASM_VROW *)rc;
            uint64_t cm = vr->cmul, ca = vr->cadd;
            __m128i cm64 = _mm_set_epi32(0, 0, (int)(uint32_t)(cm >> 32), (int)(uint32_t)cm);
            __m128i ca64 = _mm_set_epi32(0, 0, (int)(uint32_t)(ca >> 32), (int)(uint32_t)ca);
            cmul128 = _mm_unpacklo_epi64(cm64, cm64);
            cadd128 = _mm_unpacklo_epi64(ca64, ca64);
            cm16[0] = (uint16_t)(cm & 0xFFFFu);
            cm16[1] = (uint16_t)((cm >> 16) & 0xFFFFu);
            cm16[2] = (uint16_t)((cm >> 32) & 0xFFFFu);
            cm16[3] = (uint16_t)((cm >> 48) & 0xFFFFu);
            ca16[0] = (uint16_t)(ca & 0xFFFFu);
            ca16[1] = (uint16_t)((ca >> 16) & 0xFFFFu);
            ca16[2] = (uint16_t)((ca >> 32) & 0xFFFFu);
            ca16[3] = (uint16_t)((ca >> 48) & 0xFFFFu);
        }

        while ((size_t)(zEnd - zPtr) >= 4u) {
            __m128i zCur4 = _mm_srai_epi32(z4, 6);
            __m128i zBuf4 = _mm_loadu_si128((const __m128i *)zPtr);
            __m128i pass = _mm_and_si128(_mm_cmpgt_epi32(zBuf4, zCur4),
                                         _mm_cmpgt_epi32(zCur4, negOne));
            int mask = _mm_movemask_ps(_mm_castsi128_ps(pass));
            if (mask != 0) {
                uint32_t t0, t1, t2, t3;
                __m128i t4, src4;
                if (useMorton) {
                    t0 = tex[igfxgl_morton10[(u >> 16) & wMask] | (igfxgl_morton10[(v >> 16) & hMask] << 1)]; u += du16; v += dv16;
                    t1 = tex[igfxgl_morton10[(u >> 16) & wMask] | (igfxgl_morton10[(v >> 16) & hMask] << 1)]; u += du16; v += dv16;
                    t2 = tex[igfxgl_morton10[(u >> 16) & wMask] | (igfxgl_morton10[(v >> 16) & hMask] << 1)]; u += du16; v += dv16;
                    t3 = tex[igfxgl_morton10[(u >> 16) & wMask] | (igfxgl_morton10[(v >> 16) & hMask] << 1)]; u += du16; v += dv16;
                } else {
                    t0 = tex[(((v >> 16) & hMask) << wShift) | ((u >> 16) & wMask)]; u += du16; v += dv16;
                    t1 = tex[(((v >> 16) & hMask) << wShift) | ((u >> 16) & wMask)]; u += du16; v += dv16;
                    t2 = tex[(((v >> 16) & hMask) << wShift) | ((u >> 16) & wMask)]; u += du16; v += dv16;
                    t3 = tex[(((v >> 16) & hMask) << wShift) | ((u >> 16) & wMask)]; u += du16; v += dv16;
                }
                t4 = sse41_pack4_u32(t0, t1, t2, t3);
                if (!identComb) {
                    __m128i lo = _mm_srli_epi16(
                        _mm_add_epi16(_mm_mullo_epi16(_mm_unpacklo_epi8(t4, zero), cmul128), cadd128), 8);
                    __m128i hi = _mm_srli_epi16(
                        _mm_add_epi16(_mm_mullo_epi16(_mm_unpackhi_epi8(t4, zero), cmul128), cadd128), 8);
                    src4 = _mm_packus_epi16(lo, hi);
                } else {
                    src4 = t4;
                }
                if (isAdd) {
                    __m128i dst4 = _mm_loadu_si128((const __m128i *)cPtr);
                    if (mask == 0xF) {
                        _mm_storeu_si128((__m128i *)cPtr, _mm_adds_epu8(dst4, src4));
                        _mm_storeu_si128((__m128i *)zPtr, zCur4);
                    } else {
                        _mm_storeu_si128((__m128i *)cPtr, _mm_adds_epu8(dst4, _mm_and_si128(src4, pass)));
                        _mm_storeu_si128((__m128i *)zPtr, sse41_blend_mask(zBuf4, zCur4, pass));
                    }
                } else if (mask == 0xF) {
                    _mm_storeu_si128((__m128i *)cPtr, src4);
                    _mm_storeu_si128((__m128i *)zPtr, zCur4);
                } else {
                    __m128i oldC = _mm_loadu_si128((const __m128i *)cPtr);
                    _mm_storeu_si128((__m128i *)cPtr, sse41_blend_mask(oldC, src4, pass));
                    _mm_storeu_si128((__m128i *)zPtr, sse41_blend_mask(zBuf4, zCur4, pass));
                }
            } else {
                u += du4;
                v += dv4;
            }
            z4 = _mm_add_epi32(z4, zStep4);
            zPtr += 4;
            cPtr += 4;
            z6U += (uint32_t)dz6 * 4u;
        }
        while (zPtr < zEnd) {
            uint32_t zCur = (uint32_t)((int32_t)z6U >> 6);
            if (zCur < *zPtr) {
                uint32_t t = useMorton
                    ? tex[igfxgl_morton10[(u >> 16) & wMask] | (igfxgl_morton10[(v >> 16) & hMask] << 1)]
                    : tex[(((v >> 16) & hMask) << wShift) | ((u >> 16) & wMask)];
                uint32_t s = identComb ? t : sse41_comb_px1(t, cm16, ca16);
                *cPtr = isAdd ? sse41_add_sat_px1(*cPtr, s) : s;
                *zPtr = zCur;
            }
            u += du16;
            v += dv16;
            z6U += (uint32_t)dz6;
            zPtr++;
            cPtr++;
        }
        rc += stride;
    }
}

static __attribute__((noinline)) void sse41_leaf_add_gen_less(IGFXGL_MMX_ASM_ARGS *a) {
    sse41_leaf_gen_body(a, 1, 0, 0);
}
static __attribute__((noinline)) void sse41_leaf_add_gen_nc_less(IGFXGL_MMX_ASM_ARGS *a) {
    sse41_leaf_gen_body(a, 1, 1, 0);
}
static __attribute__((noinline)) void sse41_leaf_opaque_gen_less(IGFXGL_MMX_ASM_ARGS *a) {
    sse41_leaf_gen_body(a, 0, 0, 0);
}
static __attribute__((noinline)) void sse41_leaf_opaque_gen_nc_less(IGFXGL_MMX_ASM_ARGS *a) {
    sse41_leaf_gen_body(a, 0, 1, 0);
}
static __attribute__((noinline)) void sse41_leaf_add_morton_gen_less(IGFXGL_MMX_ASM_ARGS *a) {
    sse41_leaf_gen_body(a, 1, 0, 1);
}
static __attribute__((noinline)) void sse41_leaf_add_morton_gen_nc_less(IGFXGL_MMX_ASM_ARGS *a) {
    sse41_leaf_gen_body(a, 1, 1, 1);
}
static __attribute__((noinline)) void sse41_leaf_opaque_morton_gen_less(IGFXGL_MMX_ASM_ARGS *a) {
    sse41_leaf_gen_body(a, 0, 0, 1);
}
static __attribute__((noinline)) void sse41_leaf_opaque_morton_gen_nc_less(IGFXGL_MMX_ASM_ARGS *a) {
    sse41_leaf_gen_body(a, 0, 1, 1);
}

igfxgl_leaf_fn_t igfxgl_sse41_pick_leaf(
    uint8_t  blendMode,
    int      useMorton,
    uint32_t wMask,
    uint32_t hMask,
    int      identComb,
    int      zNonNeg,
    int      isZeroRgb,
    int      ignoreDstAlpha,
    int      opaqueA,
    uint8_t *outUvShift)
{
    if (zNonNeg) {
        if (isZeroRgb && blendMode == 8u && ignoreDstAlpha) {
            *outUvShift = 0u;
            return sse41_leaf_zonly_less;
        }
        if (isZeroRgb && (blendMode == 0u || blendMode == 6u) && opaqueA) {
            *outUvShift = 0u;
            return sse41_leaf_const_opaque_less;
        }
    }
    if (blendMode == 0u || blendMode == 6u || blendMode == 8u) {
        if (useMorton) {
            if (zNonNeg && wMask == hMask) {
                if (wMask == 2047u) {
                    *outUvShift = 5u;
                    if (identComb) return (blendMode == 8u) ? sse41_leaf_add_mort2048_nc_less : sse41_leaf_opaque_mort2048_nc_less;
                    return (blendMode == 8u) ? sse41_leaf_add_mort2048_less : sse41_leaf_opaque_mort2048_less;
                }
                if (wMask == 1023u) {
                    *outUvShift = 6u;
                    if (identComb) return (blendMode == 8u) ? sse41_leaf_add_mort1024_nc_less : sse41_leaf_opaque_mort1024_nc_less;
                    return (blendMode == 8u) ? sse41_leaf_add_mort1024_less : sse41_leaf_opaque_mort1024_less;
                }
                if (wMask == 511u) {
                    *outUvShift = 7u;
                    if (identComb) return (blendMode == 8u) ? sse41_leaf_add_mort512_nc_less : sse41_leaf_opaque_mort512_nc_less;
                    return (blendMode == 8u) ? sse41_leaf_add_mort512_less : sse41_leaf_opaque_mort512_less;
                }
                if (wMask == 255u) {
                    *outUvShift = 8u;
                    if (identComb) return (blendMode == 8u) ? sse41_leaf_add_mort256_nc_less : sse41_leaf_opaque_mort256_nc_less;
                    return (blendMode == 8u) ? sse41_leaf_add_mort256_less : sse41_leaf_opaque_mort256_less;
                }
            }
            *outUvShift = 0u;
            if (identComb) return (blendMode == 8u) ? sse41_leaf_add_morton_gen_nc_less : sse41_leaf_opaque_morton_gen_nc_less;
            return (blendMode == 8u) ? sse41_leaf_add_morton_gen_less : sse41_leaf_opaque_morton_gen_less;
        }
        if (zNonNeg && wMask == hMask) {
            if (wMask == 2047u) {
                *outUvShift = 5u;
                if (identComb) return (blendMode == 8u) ? sse41_leaf_add_lin2048_nc_less : sse41_leaf_opaque_lin2048_nc_less;
                return (blendMode == 8u) ? sse41_leaf_add_lin2048_less : sse41_leaf_opaque_lin2048_less;
            }
            if (wMask == 1023u) {
                *outUvShift = 6u;
                if (identComb) return (blendMode == 8u) ? sse41_leaf_add_lin1024_nc_less : sse41_leaf_opaque_lin1024_nc_less;
                return (blendMode == 8u) ? sse41_leaf_add_lin1024_less : sse41_leaf_opaque_lin1024_less;
            }
            if (wMask == 511u) {
                *outUvShift = 7u;
                if (identComb) return (blendMode == 8u) ? sse41_leaf_add_lin512_nc_less : sse41_leaf_opaque_lin512_nc_less;
                return (blendMode == 8u) ? sse41_leaf_add_lin512_less : sse41_leaf_opaque_lin512_less;
            }
            if (wMask == 255u) {
                *outUvShift = 8u;
                if (identComb) return (blendMode == 8u) ? sse41_leaf_add_lin256_nc_less : sse41_leaf_opaque_lin256_nc_less;
                return (blendMode == 8u) ? sse41_leaf_add_lin256_less : sse41_leaf_opaque_lin256_less;
            }
            if (wMask == 127u) {
                *outUvShift = 9u;
                if (identComb) return (blendMode == 8u) ? sse41_leaf_add_lin128_nc_less : sse41_leaf_opaque_lin128_nc_less;
                return (blendMode == 8u) ? sse41_leaf_add_lin128_less : sse41_leaf_opaque_lin128_less;
            }
            if (wMask == 63u) {
                *outUvShift = 10u;
                if (identComb) return (blendMode == 8u) ? sse41_leaf_add_lin64_nc_less : sse41_leaf_opaque_lin64_nc_less;
                return (blendMode == 8u) ? sse41_leaf_add_lin64_less : sse41_leaf_opaque_lin64_less;
            }
            if (wMask == 31u) {
                *outUvShift = 11u;
                if (identComb) return (blendMode == 8u) ? sse41_leaf_add_lin32_nc_less : sse41_leaf_opaque_lin32_nc_less;
                return (blendMode == 8u) ? sse41_leaf_add_lin32_less : sse41_leaf_opaque_lin32_less;
            }
            if (wMask == 15u) {
                *outUvShift = 12u;
                if (identComb) return (blendMode == 8u) ? sse41_leaf_add_lin16_nc_less : sse41_leaf_opaque_lin16_nc_less;
                return (blendMode == 8u) ? sse41_leaf_add_lin16_less : sse41_leaf_opaque_lin16_less;
            }
            if (wMask == 7u) {
                *outUvShift = 13u;
                if (identComb) return (blendMode == 8u) ? sse41_leaf_add_lin8_nc_less : sse41_leaf_opaque_lin8_nc_less;
                return (blendMode == 8u) ? sse41_leaf_add_lin8_less : sse41_leaf_opaque_lin8_less;
            }
            if (wMask == 3u) {
                *outUvShift = 14u;
                if (identComb) return (blendMode == 8u) ? sse41_leaf_add_lin4_nc_less : sse41_leaf_opaque_lin4_nc_less;
                return (blendMode == 8u) ? sse41_leaf_add_lin4_less : sse41_leaf_opaque_lin4_less;
            }
        }
        *outUvShift = 0u;
        if (identComb) return (blendMode == 8u) ? sse41_leaf_add_gen_nc_less : sse41_leaf_opaque_gen_nc_less;
        return (blendMode == 8u) ? sse41_leaf_add_gen_less : sse41_leaf_opaque_gen_less;
    }
    return NULL;
}

/* ---- 2. 4-Wide SSE4.1 Untextured Flat & Gouraud Strip Rasterizer -------- */

static __inline int32_t sse41_clamp_c8(int32_t v16)
{
    int32_t c = v16 >> 16;
    if (c < 0) return 0;
    if (c > 255) return 255;
    return c;
}

static __attribute__((noinline)) uint32_t sse41_raster_pre_untex_flat(
    const IGFXGL_PRE_TRI *pt,
    IGFXGL_FB            *fb,
    int32_t               clipL,
    int32_t               clipT,
    int32_t               clipR,
    int32_t               clipB)
{
    int32_t minY = (int32_t)pt->triMinY, maxY = (int32_t)pt->triMaxY;
    int32_t minX = (int32_t)pt->triMinX, maxX = (int32_t)pt->triMaxX;
    int32_t dy, nTotalRows, fbStride, r;
    int32_t lx0, ldx0, rx0, rdx0, ex1, edx1;
    int32_t z6Row, dz6Dx, dz6Dy, xRef = (int32_t)pt->triMinX;
    uint32_t *zRow, *cRow;
    uint32_t flatPx = pt->fogCol32, triPxSum = 0u;
    int twoLeft = (pt->flags & IGFXGL_PREF_TWO_LEFT) != 0u;
    int isLess = (pt->isLess != 0u);
    __m128i cFlatVec, zOff, zStep4, one;

    if (minY < clipT) minY = clipT;
    if (maxY > clipB) maxY = clipB;
    if (minX < clipL) minX = clipL;
    if (maxX > clipR) maxX = clipR;
    if (minY >= maxY || minX >= maxX || !fb->color || !fb->depth) return 0u;

    dy = minY - (int32_t)pt->triMinY;
    nTotalRows = maxY - minY;
    ldx0 = pt->ldx0; rdx0 = pt->rdx0; edx1 = pt->edx1;
    lx0 = pt->lx0 + dy * ldx0;
    rx0 = pt->rx0 + dy * rdx0;
    ex1 = pt->ex1 + dy * edx1;
    dz6Dx = pt->dz6Dx; dz6Dy = pt->dz6Dy;
    z6Row = pt->z6Anchor + dy * dz6Dy;
    cFlatVec = _mm_set1_epi32((int)flatPx);
    zOff = _mm_setr_epi32(0, dz6Dx, (int)((uint32_t)dz6Dx * 2u), (int)((uint32_t)dz6Dx * 3u));
    zStep4 = _mm_set1_epi32((int)((uint32_t)dz6Dx * 4u));
    one = _mm_set1_epi32(1);

    fbStride = fb->width;
    zRow = fb->depth + minY * fbStride;
    cRow = fb->color + minY * fbStride;

    if (isLess) {
        for (r = 0; r < nTotalRows; r++) {
            int32_t xStart = twoLeft ? (((lx0 > ex1) ? lx0 : ex1) >> 16) : (lx0 >> 16);
            int32_t xEnd   = twoLeft ? (rx0 >> 16) : (((rx0 < ex1) ? rx0 : ex1) >> 16);
            lx0 += ldx0; rx0 += rdx0; ex1 += edx1;
            if (xStart < minX) xStart = minX;
            if (xEnd > maxX) xEnd = maxX;
            if (xStart < xEnd) {
                int32_t len = xEnd - xStart;
                uint32_t z6U = (uint32_t)(z6Row + (xStart - xRef) * dz6Dx);
                uint32_t *zd = zRow + xStart;
                uint32_t *cd = cRow + xStart;
                int32_t x = 0;
                triPxSum += (uint32_t)len;
                if (len >= 4) {
                    __m128i z4 = _mm_add_epi32(_mm_set1_epi32((int)z6U), zOff);
                    for (; x + 4 <= len; x += 4) {
                        __m128i zCur4 = _mm_srli_epi32(z4, 6);
                        __m128i zBuf4 = _mm_loadu_si128((const __m128i *)(zd + x));
                        __m128i pass = _mm_cmpgt_epi32(zBuf4, zCur4);
                        int mask = _mm_movemask_ps(_mm_castsi128_ps(pass));
                        if (mask == 0xF) {
                            _mm_storeu_si128((__m128i *)(zd + x), zCur4);
                            _mm_storeu_si128((__m128i *)(cd + x), cFlatVec);
                        } else if (mask != 0) {
                            __m128i oldC = _mm_loadu_si128((const __m128i *)(cd + x));
                            _mm_storeu_si128((__m128i *)(zd + x), sse41_blend_mask(zBuf4, zCur4, pass));
                            _mm_storeu_si128((__m128i *)(cd + x), sse41_blend_mask(oldC, cFlatVec, pass));
                        }
                        z4 = _mm_add_epi32(z4, zStep4);
                    }
                    z6U += (uint32_t)x * (uint32_t)dz6Dx;
                }
                for (; x < len; x++) {
                    uint32_t zu = z6U >> 6;
                    if (zu < zd[x]) {
                        zd[x] = zu;
                        cd[x] = flatPx;
                    }
                    z6U += (uint32_t)dz6Dx;
                }
            }
            zRow += fbStride;
            cRow += fbStride;
            z6Row += dz6Dy;
        }
    } else {
        for (r = 0; r < nTotalRows; r++) {
            int32_t xStart = twoLeft ? (((lx0 > ex1) ? lx0 : ex1) >> 16) : (lx0 >> 16);
            int32_t xEnd   = twoLeft ? (rx0 >> 16) : (((rx0 < ex1) ? rx0 : ex1) >> 16);
            lx0 += ldx0; rx0 += rdx0; ex1 += edx1;
            if (xStart < minX) xStart = minX;
            if (xEnd > maxX) xEnd = maxX;
            if (xStart < xEnd) {
                int32_t len = xEnd - xStart;
                uint32_t z6U = (uint32_t)(z6Row + (xStart - xRef) * dz6Dx);
                uint32_t *zd = zRow + xStart;
                uint32_t *cd = cRow + xStart;
                int32_t x = 0;
                triPxSum += (uint32_t)len;
                if (len >= 4) {
                    __m128i z4 = _mm_add_epi32(_mm_set1_epi32((int)z6U), zOff);
                    for (; x + 4 <= len; x += 4) {
                        __m128i zCur4 = _mm_srli_epi32(z4, 6);
                        __m128i zBuf4 = _mm_loadu_si128((const __m128i *)(zd + x));
                        __m128i pass = _mm_cmpgt_epi32(_mm_add_epi32(zBuf4, one), zCur4);
                        int mask = _mm_movemask_ps(_mm_castsi128_ps(pass));
                        if (mask == 0xF) {
                            _mm_storeu_si128((__m128i *)(zd + x), zCur4);
                            _mm_storeu_si128((__m128i *)(cd + x), cFlatVec);
                        } else if (mask != 0) {
                            __m128i oldC = _mm_loadu_si128((const __m128i *)(cd + x));
                            _mm_storeu_si128((__m128i *)(zd + x), sse41_blend_mask(zBuf4, zCur4, pass));
                            _mm_storeu_si128((__m128i *)(cd + x), sse41_blend_mask(oldC, cFlatVec, pass));
                        }
                        z4 = _mm_add_epi32(z4, zStep4);
                    }
                    z6U += (uint32_t)x * (uint32_t)dz6Dx;
                }
                for (; x < len; x++) {
                    uint32_t zu = z6U >> 6;
                    if (zu <= zd[x]) {
                        zd[x] = zu;
                        cd[x] = flatPx;
                    }
                    z6U += (uint32_t)dz6Dx;
                }
            }
            zRow += fbStride;
            cRow += fbStride;
            z6Row += dz6Dy;
        }
    }
    return triPxSum;
}

uint32_t igfxgl_sse41_raster_pre_untex_strip(
    const IGFXGL_PRE_TRI *pt,
    IGFXGL_FB            *fb,
    int32_t               clipL,
    int32_t               clipT,
    int32_t               clipR,
    int32_t               clipB)
{
    int32_t minY, maxY, minX, maxX, dy, nTotalRows, fbStride, r;
    int32_t lx0, ldx0, rx0, rdx0, ex1, edx1;
    int32_t z6Row, dz6Dx, dz6Dy, xRef;
    int32_t r16Row, dr16Dx, dr16Dy;
    int32_t g16Row, dg16Dx, dg16Dy;
    int32_t b16Row, db16Dx, db16Dy;
    int32_t a16Row = 0, da16Dx = 0, da16Dy = 0;
    uint32_t *zRow, *cRow;
    uint32_t constAMask = 0u, triPxSum = 0u;
    int twoLeft, isLess, unifA;
    __m128i one, shufBgra;
    __m128i zOff, zStep4, rOff, rStep4, gOff, gStep4, bOff, bStep4;
    __m128i aOff, aStep4, aConstVec;

    if (pt->kind != IGFXGL_PREK_GOURAUD_UNTEX) {
        return sse41_raster_pre_untex_flat(pt, fb, clipL, clipT, clipR, clipB);
    }

    one = _mm_set1_epi32(1);
    shufBgra = _mm_setr_epi8(
        0, 4, 8, 12,  1, 5, 9, 13,  2, 6, 10, 14,  3, 7, 11, 15);
    aOff = _mm_setzero_si128();
    aStep4 = _mm_setzero_si128();
    aConstVec = _mm_setzero_si128();

    minY = (int32_t)pt->triMinY; maxY = (int32_t)pt->triMaxY;
    minX = (int32_t)pt->triMinX; maxX = (int32_t)pt->triMaxX;
    twoLeft = (pt->flags & IGFXGL_PREF_TWO_LEFT) != 0u;
    isLess = (pt->isLess != 0u);
    unifA = (pt->flags & IGFXGL_PREF_OPAQUE_A) != 0u;
    xRef = (int32_t)pt->triMinX;

    if (minY < clipT) minY = clipT;
    if (maxY > clipB) maxY = clipB;
    if (minX < clipL) minX = clipL;
    if (maxX > clipR) maxX = clipR;
    if (minY >= maxY || minX >= maxX || !fb->color || !fb->depth) return 0u;

    dy = minY - (int32_t)pt->triMinY;
    nTotalRows = maxY - minY;
    ldx0 = pt->ldx0; rdx0 = pt->rdx0; edx1 = pt->edx1;
    lx0 = pt->lx0 + dy * ldx0;
    rx0 = pt->rx0 + dy * rdx0;
    ex1 = pt->ex1 + dy * edx1;
    dz6Dx = pt->dz6Dx; dz6Dy = pt->dz6Dy;
    z6Row = pt->z6Anchor + dy * dz6Dy;
    zOff = _mm_setr_epi32(0, dz6Dx, (int)((uint32_t)dz6Dx * 2u), (int)((uint32_t)dz6Dx * 3u));
    zStep4 = _mm_set1_epi32((int)((uint32_t)dz6Dx * 4u));

    dr16Dx = (int32_t)pt->du16Dx; dr16Dy = (int32_t)pt->du16Dy;
    dg16Dx = (int32_t)pt->dv16Dx; dg16Dy = (int32_t)pt->dv16Dy;
    db16Dx = pt->dfg16Dx;          db16Dy = pt->dfg16Dy;
    r16Row = (int32_t)pt->u16Anchor + dy * dr16Dy;
    g16Row = (int32_t)pt->v16Anchor + dy * dg16Dy;
    b16Row = pt->fg16Anchor + dy * db16Dy;
    rOff = _mm_setr_epi32(0, dr16Dx, (int)((uint32_t)dr16Dx * 2u), (int)((uint32_t)dr16Dx * 3u));
    rStep4 = _mm_set1_epi32((int)((uint32_t)dr16Dx * 4u));
    gOff = _mm_setr_epi32(0, dg16Dx, (int)((uint32_t)dg16Dx * 2u), (int)((uint32_t)dg16Dx * 3u));
    gStep4 = _mm_set1_epi32((int)((uint32_t)dg16Dx * 4u));
    bOff = _mm_setr_epi32(0, db16Dx, (int)((uint32_t)db16Dx * 2u), (int)((uint32_t)db16Dx * 3u));
    bStep4 = _mm_set1_epi32((int)((uint32_t)db16Dx * 4u));
    if (unifA) {
        constAMask = pt->fogCol32 & 0xFF000000u;
        aConstVec = _mm_set1_epi32((int)(constAMask >> 24));
    } else {
        da16Dx = (int32_t)pt->hMask; da16Dy = (int32_t)pt->fogCol32;
        a16Row = (int32_t)pt->wMask + dy * da16Dy;
        aOff = _mm_setr_epi32(0, da16Dx, (int)((uint32_t)da16Dx * 2u), (int)((uint32_t)da16Dx * 3u));
        aStep4 = _mm_set1_epi32((int)((uint32_t)da16Dx * 4u));
    }

    fbStride = fb->width;
    zRow = fb->depth + minY * fbStride;
    cRow = fb->color + minY * fbStride;

    for (r = 0; r < nTotalRows; r++) {
        int32_t xStart = twoLeft ? (((lx0 > ex1) ? lx0 : ex1) >> 16) : (lx0 >> 16);
        int32_t xEnd   = twoLeft ? (rx0 >> 16) : (((rx0 < ex1) ? rx0 : ex1) >> 16);
        lx0 += ldx0; rx0 += rdx0; ex1 += edx1;
        if (xStart < minX) xStart = minX;
        if (xEnd > maxX) xEnd = maxX;
        if (xStart < xEnd) {
            int32_t len = xEnd - xStart;
            int32_t dx = xStart - xRef;
            uint32_t z6U = (uint32_t)(z6Row + dx * dz6Dx);
            int32_t rr = r16Row + dx * dr16Dx;
            int32_t gg = g16Row + dx * dg16Dx;
            int32_t bb = b16Row + dx * db16Dx;
            int32_t aa = unifA ? 0 : (a16Row + dx * da16Dx);
            uint32_t *zd = zRow + xStart;
            uint32_t *cd = cRow + xStart;
            int32_t x = 0;
            triPxSum += (uint32_t)len;
            if (len >= 4) {
                __m128i z4 = _mm_add_epi32(_mm_set1_epi32((int)z6U), zOff);
                __m128i r4 = _mm_add_epi32(_mm_set1_epi32(rr), rOff);
                __m128i g4 = _mm_add_epi32(_mm_set1_epi32(gg), gOff);
                __m128i b4 = _mm_add_epi32(_mm_set1_epi32(bb), bOff);
                __m128i a4 = unifA ? aConstVec : _mm_add_epi32(_mm_set1_epi32(aa), aOff);
                for (; x + 4 <= len; x += 4) {
                    __m128i zCur4 = _mm_srli_epi32(z4, 6);
                    __m128i zBuf4 = _mm_loadu_si128((const __m128i *)(zd + x));
                    __m128i pass = isLess ? _mm_cmpgt_epi32(zBuf4, zCur4)
                                          : _mm_cmpgt_epi32(_mm_add_epi32(zBuf4, one), zCur4);
                    int mask = _mm_movemask_ps(_mm_castsi128_ps(pass));
                    if (mask != 0) {
                        __m128i bi = _mm_srai_epi32(b4, 16);
                        __m128i gi = _mm_srai_epi32(g4, 16);
                        __m128i ri = _mm_srai_epi32(r4, 16);
                        __m128i ai = unifA ? aConstVec : _mm_srai_epi32(a4, 16);
                        __m128i all8 = _mm_packus_epi16(_mm_packs_epi32(bi, gi),
                                                        _mm_packs_epi32(ri, ai));
                        __m128i pix4 = _mm_shuffle_epi8(all8, shufBgra);
                        if (mask == 0xF) {
                            _mm_storeu_si128((__m128i *)(zd + x), zCur4);
                            _mm_storeu_si128((__m128i *)(cd + x), pix4);
                        } else {
                            __m128i oldC = _mm_loadu_si128((const __m128i *)(cd + x));
                            _mm_storeu_si128((__m128i *)(zd + x), sse41_blend_mask(zBuf4, zCur4, pass));
                            _mm_storeu_si128((__m128i *)(cd + x), sse41_blend_mask(oldC, pix4, pass));
                        }
                    }
                    z4 = _mm_add_epi32(z4, zStep4);
                    r4 = _mm_add_epi32(r4, rStep4);
                    g4 = _mm_add_epi32(g4, gStep4);
                    b4 = _mm_add_epi32(b4, bStep4);
                    if (!unifA) a4 = _mm_add_epi32(a4, aStep4);
                }
                z6U += (uint32_t)x * (uint32_t)dz6Dx;
                rr += x * dr16Dx;
                gg += x * dg16Dx;
                bb += x * db16Dx;
                if (!unifA) aa += x * da16Dx;
            }
            for (; x < len; x++) {
                uint32_t zu = z6U >> 6;
                if (isLess ? (zu < zd[x]) : (zu <= zd[x])) {
                    uint32_t am = unifA ? constAMask : ((uint32_t)sse41_clamp_c8(aa) << 24);
                    zd[x] = zu;
                    cd[x] = am |
                            ((uint32_t)sse41_clamp_c8(rr) << 16) |
                            ((uint32_t)sse41_clamp_c8(gg) << 8) |
                            (uint32_t)sse41_clamp_c8(bb);
                }
                z6U += (uint32_t)dz6Dx;
                rr += dr16Dx; gg += dg16Dx; bb += db16Dx;
                if (!unifA) aa += da16Dx;
            }
        }
        zRow += fbStride; cRow += fbStride;
        z6Row += dz6Dy;
        r16Row += dr16Dy; g16Row += dg16Dy; b16Row += db16Dy;
        if (!unifA) a16Row += da16Dy;
    }
    return triPxSum;
}

/* ---- 3. 4-Wide Triangle & Line Vertex Transforms ------------------------ */

void igfxgl_xform_tri_pos_range_sse41(
    const IGFXGL_PIPELINE *p,
    const IGFXGL_FB       *fb,
    const IGFXGL_TRI_POS  *pos,
    uint32_t               start,
    uint32_t               count,
    int                    allInside,
    IGFXGL_XFORM_POS      *outPos,
    IGFXGL_XFORM_BOX      *outBox)
{
    const float *mvp = p->mvp;
    const float *mv = p->mvStack[p->mvTop];
    const __m128 c0 = _mm_loadu_ps(&mvp[0]);
    const __m128 c1 = _mm_loadu_ps(&mvp[4]);
    const __m128 c2 = _mm_loadu_ps(&mvp[8]);
    const __m128 c3 = _mm_loadu_ps(&mvp[12]);
    const __m128 absMask = _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF));
    const __m128 minCw = _mm_set_ss(1e-9f);
    const __m128 maxCw = _mm_set_ss(1e38f);
    const __m128 minCw4 = _mm_set1_ps(1e-9f);
    const __m128 maxCw4 = _mm_set1_ps(1e38f);
    const __m128 zeroSs = _mm_setzero_ps();
    const __m128 oneSs = _mm_set_ss(1.0f);
    const __m128 zMaxSs = _mm_set_ss(16777215.0f);
    const __m128 zero4 = _mm_setzero_ps();
    const __m128 one4 = _mm_set1_ps(1.0f);
    const __m128 zMax4 = _mm_set1_ps(16777215.0f);
    const __m128 vpScaleX4 = _mm_set1_ps(p->vpScaleX);
    const __m128 vpBiasX4  = _mm_set1_ps(p->vpBiasX);
    const __m128 vpScaleY4 = _mm_set1_ps(p->vpScaleY);
    const __m128 vpBiasY4  = _mm_set1_ps(p->vpBiasY);
    const __m128 zScale4   = _mm_set1_ps(p->zScale);
    const __m128 zBias4    = _mm_set1_ps(p->zBias);
    const __m128 vpScaleVec = _mm_setr_ps(p->vpScaleX, -p->vpScaleY, p->zScale, 0.0f);
    const __m128 vpBiasVec  = _mm_setr_ps(p->vpBiasX, p->vpBiasY, p->zBias, 0.0f);
    const __m128 offL4 = _mm_set1_ps(0.4995f);
    const __m128 offH4 = _mm_set1_ps(0.5005f);
    const __m128 fbW4  = _mm_set1_ps((float)fb->width);
    const __m128 fbH4  = _mm_set1_ps((float)fb->height);
    const __m128 boxOffVec = _mm_setr_ps(0.4995f, 0.4995f, 0.5005f, 0.5005f);
    const __m128 boxMaxVec = _mm_setr_ps((float)fb->width, (float)fb->height,
                                         (float)fb->width, (float)fb->height);
    const __m128i zeroI = _mm_setzero_si128();
    const __m128i shufBoxXY = _mm_setr_epi8(
        0, 1, 8, 9,  2, 3, 10, 11,  4, 5, 12, 13,  6, 7, 14, 15);
    const __m128i boxSignVec = _mm_setr_epi16(1, 1, -1, -1, 1, 1, -1, -1);
    const __m128i clipBoxVec = _mm_set1_epi16(-16384);
    const int needEyeZ = (p->fogEnable != 0 || p->needEyePos != 0);
    const float mv2 = mv[2], mv6 = mv[6], mv10 = mv[10], mv14 = mv[14];
    const __m128 mv2_4 = _mm_set1_ps(mv2), mv6_4 = _mm_set1_ps(mv6);
    const __m128 mv10_4 = _mm_set1_ps(mv10), mv14_4 = _mm_set1_ps(mv14);
    uint32_t i = start, end = start + count;

    while (end - i >= 4u) {
        __m128 cl0 = _mm_add_ps(
            _mm_add_ps(_mm_mul_ps(c0, _mm_set1_ps(pos[i + 0u].x)), _mm_mul_ps(c1, _mm_set1_ps(pos[i + 0u].y))),
            _mm_add_ps(_mm_mul_ps(c2, _mm_set1_ps(pos[i + 0u].z)), c3));
        __m128 cl1 = _mm_add_ps(
            _mm_add_ps(_mm_mul_ps(c0, _mm_set1_ps(pos[i + 1u].x)), _mm_mul_ps(c1, _mm_set1_ps(pos[i + 1u].y))),
            _mm_add_ps(_mm_mul_ps(c2, _mm_set1_ps(pos[i + 1u].z)), c3));
        __m128 cl2 = _mm_add_ps(
            _mm_add_ps(_mm_mul_ps(c0, _mm_set1_ps(pos[i + 2u].x)), _mm_mul_ps(c1, _mm_set1_ps(pos[i + 2u].y))),
            _mm_add_ps(_mm_mul_ps(c2, _mm_set1_ps(pos[i + 2u].z)), c3));
        __m128 cl3 = _mm_add_ps(
            _mm_add_ps(_mm_mul_ps(c0, _mm_set1_ps(pos[i + 3u].x)), _mm_mul_ps(c1, _mm_set1_ps(pos[i + 3u].y))),
            _mm_add_ps(_mm_mul_ps(c2, _mm_set1_ps(pos[i + 3u].z)), c3));
        __m128 cx4 = cl0, cy4 = cl1, cz4 = cl2, cw4 = cl3;
        _MM_TRANSPOSE4_PS(cx4, cy4, cz4, cw4);

        if (allInside ||
            _mm_movemask_ps(_mm_and_ps(
                _mm_and_ps(_mm_cmpgt_ps(cw4, minCw4), _mm_cmplt_ps(cw4, maxCw4)),
                _mm_and_ps(_mm_cmple_ps(_mm_and_ps(cx4, absMask), cw4),
                           _mm_and_ps(_mm_cmple_ps(_mm_and_ps(cy4, absMask), cw4),
                                      _mm_cmple_ps(_mm_and_ps(cz4, absMask), cw4))))) == 0xF) {
            __m128 iw4 = sse41_rcp_nr2_ps(cw4);
            __m128 sx4 = _mm_add_ps(_mm_mul_ps(_mm_mul_ps(cx4, iw4), vpScaleX4), vpBiasX4);
            __m128 sy4 = _mm_sub_ps(vpBiasY4, _mm_mul_ps(_mm_mul_ps(cy4, iw4), vpScaleY4));
            __m128 dz4 = _mm_min_ps(_mm_max_ps(_mm_add_ps(_mm_mul_ps(_mm_mul_ps(cz4, iw4), zScale4), zBias4), zero4), one4);
            __m128 sz4 = _mm_mul_ps(dz4, zMax4);
            if (outBox) {
                __m128i xL4 = _mm_cvttps_epi32(_mm_min_ps(_mm_max_ps(_mm_add_ps(sx4, offL4), zero4), fbW4));
                __m128i yL4 = _mm_cvttps_epi32(_mm_min_ps(_mm_max_ps(_mm_add_ps(sy4, offL4), zero4), fbH4));
                __m128i xH4 = _mm_sub_epi32(zeroI, _mm_cvttps_epi32(_mm_min_ps(_mm_max_ps(_mm_add_ps(sx4, offH4), zero4), fbW4)));
                __m128i yH4 = _mm_sub_epi32(zeroI, _mm_cvttps_epi32(_mm_min_ps(_mm_max_ps(_mm_add_ps(sy4, offH4), zero4), fbH4)));
                __m128i pL = _mm_shuffle_epi8(_mm_packs_epi32(xL4, yL4), shufBoxXY);
                __m128i pH = _mm_shuffle_epi8(_mm_packs_epi32(xH4, yH4), shufBoxXY);
                _mm_storeu_si128((__m128i *)&outBox[i + 0u], _mm_unpacklo_epi32(pL, pH));
                _mm_storeu_si128((__m128i *)&outBox[i + 2u], _mm_unpackhi_epi32(pL, pH));
            }
            _MM_TRANSPOSE4_PS(sx4, sy4, sz4, iw4);
            _mm_storeu_ps(&outPos[i + 0u].sx, sx4);
            _mm_storeu_ps(&outPos[i + 1u].sx, sy4);
            _mm_storeu_ps(&outPos[i + 2u].sx, sz4);
            _mm_storeu_ps(&outPos[i + 3u].sx, iw4);
            outPos[i + 0u].outcode = 0u;
            outPos[i + 1u].outcode = 0u;
            outPos[i + 2u].outcode = 0u;
            outPos[i + 3u].outcode = 0u;
            if (needEyeZ) {
                __m128 ez4 = _mm_add_ps(
                    _mm_add_ps(_mm_mul_ps(mv2_4,  _mm_setr_ps(pos[i + 0u].x, pos[i + 1u].x, pos[i + 2u].x, pos[i + 3u].x)),
                               _mm_mul_ps(mv6_4,  _mm_setr_ps(pos[i + 0u].y, pos[i + 1u].y, pos[i + 2u].y, pos[i + 3u].y))),
                    _mm_add_ps(_mm_mul_ps(mv10_4, _mm_setr_ps(pos[i + 0u].z, pos[i + 1u].z, pos[i + 2u].z, pos[i + 3u].z)),
                               mv14_4));
                outPos[i + 0u].eyeZ = _mm_cvtss_f32(ez4);
                outPos[i + 1u].eyeZ = _mm_cvtss_f32(_mm_shuffle_ps(ez4, ez4, 0x55));
                outPos[i + 2u].eyeZ = _mm_cvtss_f32(_mm_shuffle_ps(ez4, ez4, 0xAA));
                outPos[i + 3u].eyeZ = _mm_cvtss_f32(_mm_shuffle_ps(ez4, ez4, 0xFF));
            } else {
                outPos[i + 0u].eyeZ = 0.0f;
                outPos[i + 1u].eyeZ = 0.0f;
                outPos[i + 2u].eyeZ = 0.0f;
                outPos[i + 3u].eyeZ = 0.0f;
            }
            i += 4u;
            continue;
        }
        {
            __m128 clArr[4];
            uint32_t k;
            clArr[0] = cl0; clArr[1] = cl1; clArr[2] = cl2; clArr[3] = cl3;
            for (k = 0u; k < 4u; k++, i++) {
                __m128 cl = clArr[k];
                __m128 cw = _mm_shuffle_ps(cl, cl, 0xFF);
                uint32_t o = 0u;
                if (!(_mm_comigt_ss(cw, minCw) &&
                      _mm_comilt_ss(cw, maxCw) &&
                      _mm_movemask_ps(_mm_cmple_ps(_mm_and_ps(cl, absMask), cw)) == 0xF)) {
                    float vx = _mm_cvtss_f32(cl);
                    float vy = _mm_cvtss_f32(_mm_shuffle_ps(cl, cl, 0x55));
                    float vz = _mm_cvtss_f32(_mm_shuffle_ps(cl, cl, 0xAA));
                    float vw = _mm_cvtss_f32(cw);
                    if (vx < -vw) o |= 1u;
                    if (vx >  vw) o |= 2u;
                    if (vy < -vw) o |= 4u;
                    if (vy >  vw) o |= 8u;
                    if (vz < -vw) o |= 16u;
                    if (vz >  vw) o |= 32u;
                }
                outPos[i].outcode = o;
                if (o == 0u) {
                    __m128 iw = sse41_rcp_nr2_ps(cw);
                    __m128 scr = _mm_add_ps(_mm_mul_ps(_mm_mul_ps(cl, _mm_shuffle_ps(iw, iw, 0x00)), vpScaleVec), vpBiasVec);
                    __m128 dz = _mm_min_ss(_mm_max_ss(_mm_shuffle_ps(scr, scr, 0xAA), zeroSs), oneSs);
                    outPos[i].sx = _mm_cvtss_f32(scr);
                    outPos[i].sy = _mm_cvtss_f32(_mm_shuffle_ps(scr, scr, 0x55));
                    outPos[i].sz = _mm_cvtss_f32(_mm_mul_ss(dz, zMaxSs));
                    outPos[i].invW = _mm_cvtss_f32(iw);
                    outPos[i].eyeZ = needEyeZ ? (mv2 * pos[i].x + mv6 * pos[i].y + mv10 * pos[i].z + mv14) : 0.0f;
                    if (outBox) {
                        __m128 bv = _mm_min_ps(_mm_max_ps(_mm_add_ps(_mm_shuffle_ps(scr, scr, 0x44), boxOffVec),
                                                          zero4), boxMaxVec);
                        __m128i bi16 = _mm_mullo_epi16(_mm_packs_epi32(_mm_cvttps_epi32(bv), zeroI), boxSignVec);
                        _mm_storel_epi64((__m128i *)outBox[i].b, bi16);
                    }
                } else {
                    _mm_storeu_ps(&outPos[i].sx, zero4);
                    outPos[i].eyeZ = 0.0f;
                    if (outBox) _mm_storel_epi64((__m128i *)outBox[i].b, clipBoxVec);
                }
            }
        }
    }

    for (; i < end; i++) {
        float x = pos[i].x, y = pos[i].y, z = pos[i].z;
        __m128 cl = _mm_add_ps(
            _mm_add_ps(_mm_mul_ps(c0, _mm_set1_ps(x)), _mm_mul_ps(c1, _mm_set1_ps(y))),
            _mm_add_ps(_mm_mul_ps(c2, _mm_set1_ps(z)), c3));
        __m128 cw = _mm_shuffle_ps(cl, cl, 0xFF);
        uint32_t o = 0u;
        if (!allInside &&
            !(_mm_comigt_ss(cw, minCw) &&
              _mm_comilt_ss(cw, maxCw) &&
              _mm_movemask_ps(_mm_cmple_ps(_mm_and_ps(cl, absMask), cw)) == 0xF)) {
            float vx = _mm_cvtss_f32(cl);
            float vy = _mm_cvtss_f32(_mm_shuffle_ps(cl, cl, 0x55));
            float vz = _mm_cvtss_f32(_mm_shuffle_ps(cl, cl, 0xAA));
            float vw = _mm_cvtss_f32(cw);
            if (vx < -vw) o |= 1u;
            if (vx >  vw) o |= 2u;
            if (vy < -vw) o |= 4u;
            if (vy >  vw) o |= 8u;
            if (vz < -vw) o |= 16u;
            if (vz >  vw) o |= 32u;
        }
        outPos[i].outcode = o;
        if (o == 0u) {
            __m128 iw = sse41_rcp_nr2_ps(cw);
            __m128 scr = _mm_add_ps(_mm_mul_ps(_mm_mul_ps(cl, _mm_shuffle_ps(iw, iw, 0x00)), vpScaleVec), vpBiasVec);
            __m128 dz = _mm_min_ss(_mm_max_ss(_mm_shuffle_ps(scr, scr, 0xAA), zeroSs), oneSs);
            outPos[i].sx = _mm_cvtss_f32(scr);
            outPos[i].sy = _mm_cvtss_f32(_mm_shuffle_ps(scr, scr, 0x55));
            outPos[i].sz = _mm_cvtss_f32(_mm_mul_ss(dz, zMaxSs));
            outPos[i].invW = _mm_cvtss_f32(iw);
            outPos[i].eyeZ = needEyeZ ? (mv2 * x + mv6 * y + mv10 * z + mv14) : 0.0f;
            if (outBox) {
                __m128 bv = _mm_min_ps(_mm_max_ps(_mm_add_ps(_mm_shuffle_ps(scr, scr, 0x44), boxOffVec),
                                                  zero4), boxMaxVec);
                __m128i bi16 = _mm_mullo_epi16(_mm_packs_epi32(_mm_cvttps_epi32(bv), zeroI), boxSignVec);
                _mm_storel_epi64((__m128i *)outBox[i].b, bi16);
            }
        } else {
            _mm_storeu_ps(&outPos[i].sx, zero4);
            outPos[i].eyeZ = 0.0f;
            if (outBox) _mm_storel_epi64((__m128i *)outBox[i].b, clipBoxVec);
        }
    }
}

static __attribute__((noinline)) void sse41_xform_line_vert_slow(
    const float *mvp,
    const float *mv,
    float vpScaleX, float vpBiasX,
    float vpScaleY, float vpBiasY,
    float zScale, float zBias,
    int hasFog, uint32_t fogRgb, uint32_t fogMode,
    float fogEnd, float fogDensity, float invFogSpan,
    int32_t clipL, int32_t clipR, int32_t fbH,
    const IGFXGL_LINE_VERT *lv,
    IGFXGL_XFORM_V *outV)
{
    float x = lv->x, y = lv->y, z = lv->z;
    uint32_t col = lv->color;
    float vcx = mvp[0] * x + mvp[4] * y + mvp[ 8] * z + mvp[12];
    float vcy = mvp[1] * x + mvp[5] * y + mvp[ 9] * z + mvp[13];
    float vcz = mvp[2] * x + mvp[6] * y + mvp[10] * z + mvp[14];
    float vcw = mvp[3] * x + mvp[7] * y + mvp[11] * z + mvp[15];
    uint32_t ucw = sse41_f2u(vcw);
    uint32_t oc = 0u;
    if (vcx < -vcw) oc |= 1u;
    if (vcx >  vcw) oc |= 2u;
    if (vcy < -vcw) oc |= 4u;
    if (vcy >  vcw) oc |= 8u;
    if (vcz < -vcw) oc |= 16u;
    if (vcz >  vcw) oc |= 32u;
    if (oc == 0u) {
        float invW = ((ucw & 0x7FFFFFFFu) > 0x3089705Fu)
            ? _mm_cvtss_f32(sse41_rcp_nr2_ps(_mm_set_ss(vcw)))
            : 0.0f;
        float sx = vpBiasX + vcx * invW * vpScaleX;
        float sy = vpBiasY - vcy * invW * vpScaleY;
        float dz = gl_clampf(zBias + vcz * invW * zScale, 0.0f, 1.0f);
        float sz = dz * 16777215.0f;
        int32_t x16 = sse41_ftoi_round(sx * 65536.0f);
        int32_t y16 = sse41_ftoi_round(sy * 65536.0f);
        int32_t z6 = sse41_ftoi_round(sz * 64.0f) + 32;
        int32_t xp = x16 >> 16, yp = y16 >> 16;
        if (hasFog) {
            float eyeZ = mv[2] * x + mv[6] * y + mv[10] * z + mv[14];
            float c = sse41_fabsf(eyeZ);
            float f = 1.0f;
            if (fogMode == IGFXGL_LINEAR) {
                f = gl_clampf((fogEnd - c) * invFogSpan, 0.0f, 1.0f);
            } else if (fogMode == IGFXGL_EXP) {
                f = gl_clampf(sse41_expf(-fogDensity * c), 0.0f, 1.0f);
            } else if (fogMode == IGFXGL_EXP2) {
                float d = fogDensity * c;
                f = gl_clampf(sse41_expf(-(d * d)), 0.0f, 1.0f);
            }
            if (f < 1.0f) {
                uint32_t fgi = (uint32_t)gl_clampi(sse41_ftoi_round(f * 255.0f), 0, 255);
                col = sse41_apply_fog_fgi(col, fogRgb, fgi);
            }
        }
        if (xp >= clipL && xp < clipR && yp >= 0 && yp < fbH &&
            (uint32_t)z6 <= 0x3FFFFFFFu &&
            sse41_fabs_lt_u(sx, 0x45800000u) && sse41_fabs_lt_u(sy, 0x45800000u)) {
            outV->x16 = x16;
            outV->y16 = y16;
            outV->z6 = z6;
            outV->color = col;
        } else {
            outV->x16 = 0;
            outV->y16 = 0;
            outV->z6 = (int32_t)IGFXGL_XF_OOB;
            outV->color = col;
        }
    } else {
        outV->x16 = 0;
        outV->y16 = 0;
        outV->z6 = (int32_t)(IGFXGL_XF_CLIPPED | (oc & 0x3Fu));
        outV->color = col;
    }
}

void igfxgl_xform_line_verts_range_sse41(
    const IGFXGL_PIPELINE   *p,
    const IGFXGL_FB         *fb,
    const IGFXGL_PRIM_STATE *st,
    const IGFXGL_LINE_VERT  *verts,
    uint32_t                 start,
    uint32_t                 count,
    IGFXGL_XFORM_V          *outVerts)
{
    const float *mvp = p->mvp;
    const float *mv = p->mvStack[p->mvTop];
    const float vpScaleX = p->vpScaleX, vpBiasX = p->vpBiasX;
    const float vpScaleY = p->vpScaleY, vpBiasY = p->vpBiasY;
    const float zScale = p->zScale, zBias = p->zBias;
    const int hasFog = (st->flags & IGFXGL_PF_FOG) != 0u;
    const uint32_t fogRgb = st->fogColor;
    const uint32_t fogMode = p->fogMode;
    const float fogStart = p->fogStart, fogEnd = p->fogEnd, fogDensity = p->fogDensity;
    const float fogSpan = fogEnd - fogStart;
    const float invFogSpan = (sse41_fabsf(fogSpan) > 1e-6f)
        ? _mm_cvtss_f32(sse41_rcp_nr1_ss(_mm_set_ss(fogSpan)))
        : 0.0f;
    const int32_t clipL = fb->clipL, clipR = fb->clipR, fbH = fb->height;
    const __m128 absMask = _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF));
    const __m128 minCw4 = _mm_set1_ps(1e-9f);
    const __m128 maxCw4 = _mm_set1_ps(1e38f);
    const __m128 zero4 = _mm_setzero_ps();
    const __m128 one4 = _mm_set1_ps(1.0f);
    const __m128 maxScr4 = _mm_set1_ps(4096.0f);
    const __m128 scale64k = _mm_set1_ps(65536.0f);
    const __m128 scaleZ6 = _mm_set1_ps(16777215.0f * 64.0f);
    uint32_t i = start, end = start + count;

    if (!hasFog || fogMode == IGFXGL_LINEAR) {
        const __m128 mv2_4 = _mm_set1_ps(mv[2]), mv6_4 = _mm_set1_ps(mv[6]);
        const __m128 mv10_4 = _mm_set1_ps(mv[10]), mv14_4 = _mm_set1_ps(mv[14]);
        const __m128 fogEnd4 = _mm_set1_ps(fogEnd);
        const __m128 invSpan4 = _mm_set1_ps(invFogSpan);
        const __m128 s255_4 = _mm_set1_ps(255.0f);
        while (end - i >= 4u) {
            __m128 vx4 = _mm_setr_ps(verts[i + 0u].x, verts[i + 1u].x, verts[i + 2u].x, verts[i + 3u].x);
            __m128 vy4 = _mm_setr_ps(verts[i + 0u].y, verts[i + 1u].y, verts[i + 2u].y, verts[i + 3u].y);
            __m128 vz4 = _mm_setr_ps(verts[i + 0u].z, verts[i + 1u].z, verts[i + 2u].z, verts[i + 3u].z);
            __m128 cx4 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(mvp[0]), vx4), _mm_mul_ps(_mm_set1_ps(mvp[4]), vy4)),
                                    _mm_add_ps(_mm_mul_ps(_mm_set1_ps(mvp[8]), vz4), _mm_set1_ps(mvp[12])));
            __m128 cy4 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(mvp[1]), vx4), _mm_mul_ps(_mm_set1_ps(mvp[5]), vy4)),
                                    _mm_add_ps(_mm_mul_ps(_mm_set1_ps(mvp[9]), vz4), _mm_set1_ps(mvp[13])));
            __m128 cz4 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(mvp[2]), vx4), _mm_mul_ps(_mm_set1_ps(mvp[6]), vy4)),
                                    _mm_add_ps(_mm_mul_ps(_mm_set1_ps(mvp[10]), vz4), _mm_set1_ps(mvp[14])));
            __m128 cw4 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(mvp[3]), vx4), _mm_mul_ps(_mm_set1_ps(mvp[7]), vy4)),
                                    _mm_add_ps(_mm_mul_ps(_mm_set1_ps(mvp[11]), vz4), _mm_set1_ps(mvp[15])));
            __m128 ok4 = _mm_and_ps(
                _mm_and_ps(_mm_cmpgt_ps(cw4, minCw4), _mm_cmplt_ps(cw4, maxCw4)),
                _mm_and_ps(_mm_cmple_ps(_mm_and_ps(cx4, absMask), cw4),
                           _mm_and_ps(_mm_cmple_ps(_mm_and_ps(cy4, absMask), cw4),
                                      _mm_cmple_ps(_mm_and_ps(cz4, absMask), cw4))));
            if (_mm_movemask_ps(ok4) == 0xF) {
                __m128 iw4 = sse41_rcp_nr1_ps(cw4);
                __m128 sx4 = _mm_add_ps(_mm_mul_ps(_mm_mul_ps(cx4, iw4), _mm_set1_ps(vpScaleX)), _mm_set1_ps(vpBiasX));
                __m128 sy4 = _mm_sub_ps(_mm_set1_ps(vpBiasY), _mm_mul_ps(_mm_mul_ps(cy4, iw4), _mm_set1_ps(vpScaleY)));
                __m128 dz4 = _mm_min_ps(_mm_max_ps(_mm_add_ps(_mm_mul_ps(_mm_mul_ps(cz4, iw4), _mm_set1_ps(zScale)), _mm_set1_ps(zBias)), zero4), one4);
                __m128i x16_4 = _mm_cvtps_epi32(_mm_mul_ps(sx4, scale64k));
                __m128i y16_4 = _mm_cvtps_epi32(_mm_mul_ps(sy4, scale64k));
                __m128i z6_4  = _mm_add_epi32(_mm_cvtps_epi32(_mm_mul_ps(dz4, scaleZ6)), _mm_set1_epi32(32));
                int scrMask = _mm_movemask_ps(_mm_and_ps(_mm_cmplt_ps(_mm_and_ps(sx4, absMask), maxScr4),
                                                         _mm_cmplt_ps(_mm_and_ps(sy4, absMask), maxScr4)));
                int32_t xa[4], ya[4], za[4];
                int32_t fgiA[4] = { 255, 255, 255, 255 };
                uint32_t k;
                _mm_storeu_si128((__m128i *)xa, x16_4);
                _mm_storeu_si128((__m128i *)ya, y16_4);
                _mm_storeu_si128((__m128i *)za, z6_4);
                if (hasFog) {
                    __m128 ez4 = _mm_add_ps(
                        _mm_add_ps(_mm_mul_ps(mv2_4, vx4), _mm_mul_ps(mv6_4, vy4)),
                        _mm_add_ps(_mm_mul_ps(mv10_4, vz4), mv14_4));
                    __m128 f4 = _mm_min_ps(_mm_max_ps(_mm_mul_ps(_mm_sub_ps(fogEnd4, _mm_and_ps(ez4, absMask)), invSpan4), zero4), one4);
                    _mm_storeu_si128((__m128i *)fgiA, _mm_cvtps_epi32(_mm_mul_ps(f4, s255_4)));
                }
                for (k = 0u; k < 4u; k++) {
                    uint32_t col = verts[i + k].color;
                    int32_t x16 = xa[k], y16 = ya[k], z6 = za[k];
                    int32_t xp = x16 >> 16, yp = y16 >> 16;
                    if (hasFog && fgiA[k] < 255) {
                        col = sse41_apply_fog_fgi(col, fogRgb, (uint32_t)((fgiA[k] < 0) ? 0 : fgiA[k]));
                    }
                    if (((scrMask >> k) & 1) != 0 &&
                        xp >= clipL && xp < clipR && yp >= 0 && yp < fbH &&
                        (uint32_t)z6 <= 0x3FFFFFFFu) {
                        outVerts[i + k].x16 = x16;
                        outVerts[i + k].y16 = y16;
                        outVerts[i + k].z6 = z6;
                        outVerts[i + k].color = col;
                    } else {
                        outVerts[i + k].x16 = 0;
                        outVerts[i + k].y16 = 0;
                        outVerts[i + k].z6 = (int32_t)IGFXGL_XF_OOB;
                        outVerts[i + k].color = col;
                    }
                }
                i += 4u;
                continue;
            }
            {
                uint32_t stop = i + 4u;
                for (; i < stop; i++) {
                    sse41_xform_line_vert_slow(mvp, mv, vpScaleX, vpBiasX, vpScaleY, vpBiasY,
                                               zScale, zBias, hasFog, fogRgb, fogMode,
                                               fogEnd, fogDensity, invFogSpan,
                                               clipL, clipR, fbH, &verts[i], &outVerts[i]);
                }
            }
        }
    }

    for (; i < end; i++) {
        sse41_xform_line_vert_slow(mvp, mv, vpScaleX, vpBiasX, vpScaleY, vpBiasY,
                                   zScale, zBias, hasFog, fogRgb, fogMode,
                                   fogEnd, fogDensity, invFogSpan,
                                   clipL, clipR, fbH, &verts[i], &outVerts[i]);
    }
}

/* ---- 4. SSSE3/SSE4.1 Strip & Deferred Wireframe Line Rasterizers -------- */

static __inline int32_t sse41_mul_inv31(int32_t d, int32_t inv31)
{
#if defined(__i386__) && !defined(__IGFXGL_HOST_TEST__)
    int32_t lo = d, hi;
    __asm__("imull %2\n\t"
            "addl $0x40000000, %%eax\n\t"
            "adcl $0, %%edx\n\t"
            "shldl $1, %%eax, %%edx"
            : "=a"(lo), "=d"(hi)
            : "rm"(inv31), "0"(lo)
            : "cc");
    return hi;
#else
    int64_t prod = (int64_t)d * (int64_t)inv31;
    return (int32_t)((uint64_t)(prod + (1LL << 30)) >> 31);
#endif
}

static __inline int32_t sse41_div_ceil_i32(int32_t a, int32_t b)
{
    if (a >= 0) return (a + b - 1) / b;
    return a / b;
}

static __inline int32_t sse41_div_floor_i32(int32_t a, int32_t b)
{
    if (a >= 0) return a / b;
    return (a - b + 1) / b;
}

static __inline int sse41_clip_fast_line_y(
    int32_t clipT, int32_t clipB,
    int32_t *ioX16, int32_t *ioY16,
    int32_t dx16, int32_t dy16,
    int32_t *ioZ6, int32_t dz6,
    int32_t *ioCount, int32_t *outIStart)
{
    int32_t y16 = *ioY16, count = *ioCount;
    int32_t loY = clipT << 16, hiY = (clipB << 16) - 1;
    int32_t iStart = 0, iEnd = count;

    if (dy16 == 0) {
        if (y16 < loY || y16 > hiY) return 0;
    } else if (dy16 > 0) {
        int32_t t0 = sse41_div_ceil_i32(loY - y16, dy16);
        int32_t t1 = sse41_div_floor_i32(hiY - y16, dy16);
        if (t0 > iStart) iStart = t0;
        if (t1 < iEnd) iEnd = t1;
    } else {
        int32_t pdy = -dy16;
        int32_t t0 = sse41_div_ceil_i32(y16 - hiY, pdy);
        int32_t t1 = sse41_div_floor_i32(y16 - loY, pdy);
        if (t0 > iStart) iStart = t0;
        if (t1 < iEnd) iEnd = t1;
    }
    if (iStart > iEnd) return 0;
    if (iStart != 0) {
        *ioX16 += iStart * dx16;
        *ioY16 = y16 + iStart * dy16;
        *ioZ6 += iStart * dz6;
    }
    *ioCount = iEnd - iStart;
    *outIStart = iStart;
    return 1;
}

static __inline void sse41_line_color_setup(
    uint32_t cA,
    uint32_t cB,
    int32_t  steps,
    int32_t  iStart,
    __m128i *outCol32,
    __m128i *outDCol32)
{
    int32_t inv16 = igfxgl_inv16[steps];
    int32_t invA = inv16 >> 1;
    int32_t invB = inv16 - invA;
    __m128i invVec = _mm_set1_epi32((invA & 0xFFFF) | (invB << 16));
    __m128i cA16 = _mm_cvtepu8_epi16(_mm_cvtsi32_si128((int)cA));
    __m128i cB16 = _mm_cvtepu8_epi16(_mm_cvtsi32_si128((int)cB));
    __m128i diff16 = _mm_sub_epi16(cB16, cA16);
    __m128i dCol32 = _mm_madd_epi16(_mm_unpacklo_epi16(diff16, diff16), invVec);
    __m128i col32 = _mm_or_si128(_mm_slli_epi32(_mm_cvtepu16_epi32(cA16), 16),
                                 _mm_set1_epi32(32768));
    if (iStart != 0) {
        col32 = _mm_add_epi32(col32, _mm_mullo_epi32(dCol32, _mm_set1_epi32(iStart)));
    }
    *outCol32 = col32;
    *outDCol32 = dCol32;
}

#define SSE41_STEP_ROW(ADYS) do { \
    yf += (ADYS); \
    if (yf >= 65536u) { \
        if (yf >= 131072u) { rowOff += rowStep2; yf -= 131072u; } \
        else               { rowOff += rowStep;  yf -= 65536u; } \
    } \
} while (0)

#define SSE41_RASTER_ONE_FAST_LINE_Z(VA, VB) do { \
    int32_t x16 = (VA)->x16, y16 = (VA)->y16; \
    int32_t dx = (VB)->x16 - x16, dy = (VB)->y16 - y16; \
    uint32_t adx = (dx < 0) ? (uint32_t)(0u - (uint32_t)dx) : (uint32_t)dx; \
    uint32_t ady = (dy < 0) ? (uint32_t)(0u - (uint32_t)dy) : (uint32_t)dy; \
    uint32_t maxd = (adx >= ady) ? adx : ady; \
    int32_t steps = (int32_t)((maxd + 32768u) >> 16); \
    if (steps <= 1) { \
        if (steps == 0) { \
            int32_t py = y16 >> 16; \
            if (py >= clipT && py < clipB) { \
                int32_t idx = py * w + (x16 >> 16); \
                uint32_t zu = (uint32_t)((VA)->z6 >> 6); \
                if (zu < zBuf[idx]) { zBuf[idx] = zu; cBuf[idx] = (VB)->color; } \
            } \
        } else { \
            int32_t py0 = y16 >> 16, py1 = (VB)->y16 >> 16; \
            uint32_t cB1 = (VB)->color; \
            if (py0 >= clipT && py0 < clipB) { \
                int32_t idx = py0 * w + (x16 >> 16); \
                uint32_t zu = (uint32_t)((VA)->z6 >> 6); \
                if (zu < zBuf[idx]) { zBuf[idx] = zu; cBuf[idx] = isFlat ? cB1 : (VA)->color; } \
            } \
            if (py1 >= clipT && py1 < clipB) { \
                int32_t idx = py1 * w + ((VB)->x16 >> 16); \
                uint32_t zu = (uint32_t)((VB)->z6 >> 6); \
                if (zu < zBuf[idx]) { zBuf[idx] = zu; cBuf[idx] = cB1; } \
            } \
        } \
    } else { \
        int32_t inv31 = igfxgl_inv_steps31[steps]; \
        int32_t dx16 = sse41_mul_inv31(dx, inv31); \
        int32_t dy16 = sse41_mul_inv31(dy, inv31); \
        int32_t z6 = (VA)->z6; \
        int32_t dz6 = sse41_mul_inv31((VB)->z6 - z6, inv31); \
        int32_t count = steps, iStart = 0, i; \
        int32_t yEnd16 = y16 + count * dy16; \
        if ((y16 >= loY && y16 <= hiY && yEnd16 >= loY && yEnd16 <= hiY) || \
            sse41_clip_fast_line_y(clipT, clipB, &x16, &y16, dx16, dy16, &z6, dz6, &count, &iStart)) { \
            int32_t rowOff = (y16 >> 16) * w; \
            uint32_t cA = (VA)->color, cB = (VB)->color; \
            if (dy16 == 0) { \
                uint32_t *zRow = zBuf + rowOff; \
                uint32_t *cRow = cBuf + rowOff; \
                if (isFlat || cA == cB) { \
                    for (i = 0; i <= count; i++) { \
                        int32_t px = x16 >> 16; \
                        uint32_t zu = (uint32_t)(z6 >> 6); \
                        if (zu < zRow[px]) { zRow[px] = zu; cRow[px] = cB; } \
                        x16 += dx16; z6 += dz6; \
                    } \
                } else { \
                    __m128i col32, dCol32; \
                    sse41_line_color_setup(cA, cB, steps, iStart, &col32, &dCol32); \
                    for (i = 0; i <= count; i++) { \
                        int32_t px = x16 >> 16; \
                        uint32_t zu = (uint32_t)(z6 >> 6); \
                        if (zu < zRow[px]) { \
                            zRow[px] = zu; \
                            cRow[px] = (uint32_t)_mm_cvtsi128_si32(_mm_shuffle_epi8(col32, shufLineCol)); \
                        } \
                        col32 = _mm_add_epi32(col32, dCol32); \
                        x16 += dx16; z6 += dz6; \
                    } \
                } \
            } else { \
                int32_t rowStep = (dy16 >= 0) ? w : -w; \
                int32_t rowStep2 = rowStep + rowStep; \
                uint32_t yf = (dy16 >= 0) ? (uint32_t)(y16 & 0xFFFF) \
                                          : (65535u - (uint32_t)(y16 & 0xFFFF)); \
                uint32_t adyS = (uint32_t)((dy16 >= 0) ? dy16 : -dy16); \
                if (isFlat || cA == cB) { \
                    for (i = 0; i <= count; i++) { \
                        int32_t idx = rowOff + (x16 >> 16); \
                        uint32_t zu = (uint32_t)(z6 >> 6); \
                        if (zu < zBuf[idx]) { zBuf[idx] = zu; cBuf[idx] = cB; } \
                        x16 += dx16; z6 += dz6; \
                        SSE41_STEP_ROW(adyS); \
                    } \
                } else { \
                    __m128i col32, dCol32; \
                    sse41_line_color_setup(cA, cB, steps, iStart, &col32, &dCol32); \
                    for (i = 0; i <= count; i++) { \
                        int32_t idx = rowOff + (x16 >> 16); \
                        uint32_t zu = (uint32_t)(z6 >> 6); \
                        if (zu < zBuf[idx]) { \
                            zBuf[idx] = zu; \
                            cBuf[idx] = (uint32_t)_mm_cvtsi128_si32(_mm_shuffle_epi8(col32, shufLineCol)); \
                        } \
                        col32 = _mm_add_epi32(col32, dCol32); \
                        x16 += dx16; z6 += dz6; \
                        SSE41_STEP_ROW(adyS); \
                    } \
                } \
            } \
        } \
    } \
} while (0)

#define SSE41_RASTER_ONE_FAST_LINE_NOZ(VA, VB) do { \
    int32_t x16 = (VA)->x16, y16 = (VA)->y16; \
    int32_t dx = (VB)->x16 - x16, dy = (VB)->y16 - y16; \
    uint32_t adx = (dx < 0) ? (uint32_t)(0u - (uint32_t)dx) : (uint32_t)dx; \
    uint32_t ady = (dy < 0) ? (uint32_t)(0u - (uint32_t)dy) : (uint32_t)dy; \
    uint32_t maxd = (adx >= ady) ? adx : ady; \
    int32_t steps = (int32_t)((maxd + 32768u) >> 16); \
    if (steps <= 1) { \
        if (steps == 0) { \
            int32_t py = y16 >> 16; \
            if (py >= clipT && py < clipB) cBuf[py * w + (x16 >> 16)] = (VB)->color; \
        } else { \
            int32_t py0 = y16 >> 16, py1 = (VB)->y16 >> 16; \
            uint32_t cB1 = (VB)->color; \
            if (py0 >= clipT && py0 < clipB) cBuf[py0 * w + (x16 >> 16)] = isFlat ? cB1 : (VA)->color; \
            if (py1 >= clipT && py1 < clipB) cBuf[py1 * w + ((VB)->x16 >> 16)] = cB1; \
        } \
    } else { \
        int32_t inv31 = igfxgl_inv_steps31[steps]; \
        int32_t dx16 = sse41_mul_inv31(dx, inv31); \
        int32_t dy16 = sse41_mul_inv31(dy, inv31); \
        int32_t z6 = 0, count = steps, iStart = 0, i; \
        int32_t yEnd16 = y16 + count * dy16; \
        if ((y16 >= loY && y16 <= hiY && yEnd16 >= loY && yEnd16 <= hiY) || \
            sse41_clip_fast_line_y(clipT, clipB, &x16, &y16, dx16, dy16, &z6, 0, &count, &iStart)) { \
            int32_t rowOff = (y16 >> 16) * w; \
            uint32_t cA = (VA)->color, cB = (VB)->color; \
            if (dy16 == 0) { \
                uint32_t *cRow = cBuf + rowOff; \
                if (isFlat || cA == cB) { \
                    for (i = 0; i <= count; i++) { \
                        cRow[x16 >> 16] = cB; \
                        x16 += dx16; \
                    } \
                } else { \
                    __m128i col32, dCol32; \
                    sse41_line_color_setup(cA, cB, steps, iStart, &col32, &dCol32); \
                    for (i = 0; i <= count; i++) { \
                        cRow[x16 >> 16] = (uint32_t)_mm_cvtsi128_si32(_mm_shuffle_epi8(col32, shufLineCol)); \
                        col32 = _mm_add_epi32(col32, dCol32); \
                        x16 += dx16; \
                    } \
                } \
            } else { \
                int32_t rowStep = (dy16 >= 0) ? w : -w; \
                int32_t rowStep2 = rowStep + rowStep; \
                uint32_t yf = (dy16 >= 0) ? (uint32_t)(y16 & 0xFFFF) \
                                          : (65535u - (uint32_t)(y16 & 0xFFFF)); \
                uint32_t adyS = (uint32_t)((dy16 >= 0) ? dy16 : -dy16); \
                if (isFlat || cA == cB) { \
                    for (i = 0; i <= count; i++) { \
                        cBuf[rowOff + (x16 >> 16)] = cB; \
                        x16 += dx16; \
                        SSE41_STEP_ROW(adyS); \
                    } \
                } else { \
                    __m128i col32, dCol32; \
                    sse41_line_color_setup(cA, cB, steps, iStart, &col32, &dCol32); \
                    for (i = 0; i <= count; i++) { \
                        cBuf[rowOff + (x16 >> 16)] = (uint32_t)_mm_cvtsi128_si32(_mm_shuffle_epi8(col32, shufLineCol)); \
                        col32 = _mm_add_epi32(col32, dCol32); \
                        x16 += dx16; \
                        SSE41_STEP_ROW(adyS); \
                    } \
                } \
            } \
        } \
    } \
} while (0)

void igfxgl_raster_indexed_lines_bin_sse41(
    const IGFXGL_PIPELINE *p,
    IGFXGL_FB             *fb,
    int32_t                stripIdx,
    int32_t                clipT,
    int32_t                clipB)
{
    int32_t clipL, clipR, w, sl, numSlices, loY, hiY;
    uint32_t k, flags, dTest, dWrite;
    uint16_t depthFunc;
    int isFlat;
    uint32_t *cBuf, *zBuf;
    const IGFXGL_PRIM_STATE *st;
    const __m128i shufLineCol = _mm_setr_epi8(
        2, 6, 10, 14, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);

    if (!p || !fb || stripIdx < 0 || stripIdx >= p->lineDirectNumStrips) return;
    clipL = fb->clipL;
    clipR = fb->clipR;
    if (fb->clipT > clipT) clipT = fb->clipT;
    if (fb->clipB < clipB) clipB = fb->clipB;
    if (clipL >= clipR || clipT >= clipB || !fb->color) return;

    st = &p->fastLineState;
    flags = st->flags;
    dTest = flags & IGFXGL_PF_DEPTH_TEST;
    dWrite = flags & IGFXGL_PF_DEPTH_WRITE;
    depthFunc = st->depthFunc;
    cBuf = fb->color;
    zBuf = fb->depth;

    if (!((dTest && dWrite && zBuf && depthFunc == IGFXGL_LESS) ||
          ((!dTest || !zBuf) && (!dWrite || !zBuf)))) {
        igfxgl_raster_indexed_lines_bin(p, fb, stripIdx, clipT, clipB);
        return;
    }

    isFlat = (flags & IGFXGL_PF_FLAT) != 0u;
    w = fb->width;
    numSlices = p->lineDirectNumSlices;
    loY = clipT << 16;
    hiY = (clipB << 16) - 1;

    if (dTest && dWrite && zBuf) {
        const IGFXGL_XFORM_V *xfV = p->xformVerts;
        const uint32_t *dIdx = p->lineDirectIdx;
        const uint32_t clipH = (uint32_t)(clipB - clipT);
        for (sl = 0; sl < numSlices; sl++) {
            const IGFXGL_LINE_SLICE_BINS *bins = &p->lineSliceBins[sl];
            const uint32_t *bIdx = bins->idx[stripIdx];
            uint32_t bCnt = bins->count[stripIdx];
            for (k = 0u; k < bCnt; k++) {
                uint32_t entry = bIdx[k];
                const IGFXGL_XFORM_V *va, *vb;
                if (__builtin_expect((int32_t)entry >= 0, 1)) {
                    if (entry & IGFXGL_LBIN_DOT) {
                        uint32_t i0 = entry & 0x7FFFu;
                        const IGFXGL_XFORM_V *vd = &xfV[i0];
                        int32_t py = vd->y16 >> 16;
                        if (__builtin_expect((uint32_t)(py - clipT) < clipH, 1)) {
                            int32_t idx = py * w + (vd->x16 >> 16);
                            uint32_t zu = (uint32_t)(vd->z6 >> 6);
                            if (zu < zBuf[idx]) {
                                uint32_t i1 = (entry >> 15) & 0x7FFFu;
                                zBuf[idx] = zu;
                                cBuf[idx] = (i1 == i0) ? vd->color : xfV[i1].color;
                            }
                        }
                        continue;
                    }
                    va = &xfV[entry & 0x7FFFu];
                    vb = &xfV[entry >> 15];
                } else {
                    if ((entry & IGFXGL_LBIN_TAG_MASK) == IGFXGL_LBIN_SLOW) {
                        igfxgl_raster_compact_line_one(&bins->slow[entry & IGFXGL_LBIN_IDX_MASK],
                                                       st, fb, clipL, clipT, clipR, clipB, w, dTest, dWrite);
                        continue;
                    }
                    {
                        uint32_t li = entry & IGFXGL_LBIN_IDX_MASK;
                        va = &xfV[dIdx[li * 2u]];
                        vb = &xfV[dIdx[li * 2u + 1u]];
                    }
                }
                SSE41_RASTER_ONE_FAST_LINE_Z(va, vb);
            }
        }
    } else {
        const IGFXGL_XFORM_V *xfV = p->xformVerts;
        const uint32_t *dIdx = p->lineDirectIdx;
        const uint32_t clipH = (uint32_t)(clipB - clipT);
        for (sl = 0; sl < numSlices; sl++) {
            const IGFXGL_LINE_SLICE_BINS *bins = &p->lineSliceBins[sl];
            const uint32_t *bIdx = bins->idx[stripIdx];
            uint32_t bCnt = bins->count[stripIdx];
            for (k = 0u; k < bCnt; k++) {
                uint32_t entry = bIdx[k];
                const IGFXGL_XFORM_V *va, *vb;
                if (__builtin_expect((int32_t)entry >= 0, 1)) {
                    if (entry & IGFXGL_LBIN_DOT) {
                        uint32_t i0 = entry & 0x7FFFu;
                        const IGFXGL_XFORM_V *vd = &xfV[i0];
                        int32_t py = vd->y16 >> 16;
                        if (__builtin_expect((uint32_t)(py - clipT) < clipH, 1)) {
                            uint32_t i1 = (entry >> 15) & 0x7FFFu;
                            cBuf[py * w + (vd->x16 >> 16)] = (i1 == i0) ? vd->color : xfV[i1].color;
                        }
                        continue;
                    }
                    va = &xfV[entry & 0x7FFFu];
                    vb = &xfV[entry >> 15];
                } else {
                    if ((entry & IGFXGL_LBIN_TAG_MASK) == IGFXGL_LBIN_SLOW) {
                        igfxgl_raster_compact_line_one(&bins->slow[entry & IGFXGL_LBIN_IDX_MASK],
                                                       st, fb, clipL, clipT, clipR, clipB, w, dTest, dWrite);
                        continue;
                    }
                    {
                        uint32_t li = entry & IGFXGL_LBIN_IDX_MASK;
                        va = &xfV[dIdx[li * 2u]];
                        vb = &xfV[dIdx[li * 2u + 1u]];
                    }
                }
                SSE41_RASTER_ONE_FAST_LINE_NOZ(va, vb);
            }
        }
    }
}

void igfxgl_raster_deferred_lines_bin_sse41(
    const IGFXGL_PIPELINE *p,
    IGFXGL_FB             *fb,
    int32_t                stripIdx,
    int32_t                clipT,
    int32_t                clipB)
{
    int32_t clipL, clipR, w, sl, loY, hiY;
    uint32_t ci, k, flags, dTest, dWrite;
    uint16_t depthFunc;
    int isFlat;
    uint32_t *cBuf, *zBuf;
    const IGFXGL_PRIM_STATE *st;
    const __m128i shufLineCol = _mm_setr_epi8(
        2, 6, 10, 14, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);

    if (!p || !fb || p->deferLineCmdCount == 0u ||
        stripIdx < 0 || stripIdx >= p->deferLineNumStrips) {
        return;
    }
    clipL = p->deferLineClipL;
    clipR = p->deferLineClipR;
    if (p->deferLineClipT > clipT) clipT = p->deferLineClipT;
    if (p->deferLineClipB < clipB) clipB = p->deferLineClipB;
    if (clipL >= clipR || clipT >= clipB || !fb->color) return;

    st = &p->deferLineState;
    flags = st->flags;
    dTest = flags & IGFXGL_PF_DEPTH_TEST;
    dWrite = flags & IGFXGL_PF_DEPTH_WRITE;
    depthFunc = st->depthFunc;
    cBuf = fb->color;
    zBuf = fb->depth;

    if (!((dTest && dWrite && zBuf && depthFunc == IGFXGL_LESS) ||
          ((!dTest || !zBuf) && (!dWrite || !zBuf)))) {
        igfxgl_raster_deferred_lines_bin(p, fb, stripIdx, clipT, clipB);
        return;
    }

    isFlat = (flags & IGFXGL_PF_FLAT) != 0u;
    w = fb->width;
    loY = clipT << 16;
    hiY = (clipB << 16) - 1;

    if (dTest && dWrite && zBuf) {
        const uint32_t clipH = (uint32_t)(clipB - clipT);
        for (ci = 0u; ci < p->deferLineCmdCount; ci++) {
            const IGFXGL_DEFER_LINE_CMD *cmd = &p->deferLineCmds[ci];
            const IGFXGL_XFORM_V *xfV = p->xformVerts + cmd->vertBase;
            const uint32_t *dIdx = cmd->dIdx;
            int32_t numSlices = (int32_t)cmd->numSlices;
            for (sl = 0; sl < numSlices; sl++) {
                const IGFXGL_LINE_SLICE_BINS *bins = &p->lineSliceBins[sl];
                const uint32_t *bIdx = bins->idx[stripIdx];
                uint32_t bEnd = cmd->binEnd[sl][stripIdx];
                for (k = cmd->binStart[sl][stripIdx]; k < bEnd; k++) {
                    uint32_t entry = bIdx[k];
                    const IGFXGL_XFORM_V *va, *vb;
                    if (__builtin_expect((int32_t)entry >= 0, 1)) {
                        if (entry & IGFXGL_LBIN_DOT) {
                            uint32_t i0 = entry & 0x7FFFu;
                            const IGFXGL_XFORM_V *vd = &xfV[i0];
                            int32_t py = vd->y16 >> 16;
                            if (__builtin_expect((uint32_t)(py - clipT) < clipH, 1)) {
                                int32_t idx = py * w + (vd->x16 >> 16);
                                uint32_t zu = (uint32_t)(vd->z6 >> 6);
                                if (zu < zBuf[idx]) {
                                    uint32_t i1 = (entry >> 15) & 0x7FFFu;
                                    zBuf[idx] = zu;
                                    cBuf[idx] = (i1 == i0) ? vd->color : xfV[i1].color;
                                }
                            }
                            continue;
                        }
                        va = &xfV[entry & 0x7FFFu];
                        vb = &xfV[entry >> 15];
                    } else {
                        if ((entry & IGFXGL_LBIN_TAG_MASK) == IGFXGL_LBIN_SLOW) {
                            igfxgl_raster_compact_line_one(&bins->slow[entry & IGFXGL_LBIN_IDX_MASK],
                                                           st, fb, clipL, clipT, clipR, clipB, w, dTest, dWrite);
                            continue;
                        }
                        {
                            uint32_t li = entry & IGFXGL_LBIN_IDX_MASK;
                            va = &xfV[dIdx[li * 2u]];
                            vb = &xfV[dIdx[li * 2u + 1u]];
                        }
                    }
                    SSE41_RASTER_ONE_FAST_LINE_Z(va, vb);
                }
            }
        }
    } else {
        const uint32_t clipH = (uint32_t)(clipB - clipT);
        for (ci = 0u; ci < p->deferLineCmdCount; ci++) {
            const IGFXGL_DEFER_LINE_CMD *cmd = &p->deferLineCmds[ci];
            const IGFXGL_XFORM_V *xfV = p->xformVerts + cmd->vertBase;
            const uint32_t *dIdx = cmd->dIdx;
            int32_t numSlices = (int32_t)cmd->numSlices;
            for (sl = 0; sl < numSlices; sl++) {
                const IGFXGL_LINE_SLICE_BINS *bins = &p->lineSliceBins[sl];
                const uint32_t *bIdx = bins->idx[stripIdx];
                uint32_t bEnd = cmd->binEnd[sl][stripIdx];
                for (k = cmd->binStart[sl][stripIdx]; k < bEnd; k++) {
                    uint32_t entry = bIdx[k];
                    const IGFXGL_XFORM_V *va, *vb;
                    if (__builtin_expect((int32_t)entry >= 0, 1)) {
                        if (entry & IGFXGL_LBIN_DOT) {
                            uint32_t i0 = entry & 0x7FFFu;
                            const IGFXGL_XFORM_V *vd = &xfV[i0];
                            int32_t py = vd->y16 >> 16;
                            if (__builtin_expect((uint32_t)(py - clipT) < clipH, 1)) {
                                uint32_t i1 = (entry >> 15) & 0x7FFFu;
                                cBuf[py * w + (vd->x16 >> 16)] = (i1 == i0) ? vd->color : xfV[i1].color;
                            }
                            continue;
                        }
                        va = &xfV[entry & 0x7FFFu];
                        vb = &xfV[entry >> 15];
                    } else {
                        if ((entry & IGFXGL_LBIN_TAG_MASK) == IGFXGL_LBIN_SLOW) {
                            igfxgl_raster_compact_line_one(&bins->slow[entry & IGFXGL_LBIN_IDX_MASK],
                                                           st, fb, clipL, clipT, clipR, clipB, w, dTest, dWrite);
                            continue;
                        }
                        {
                            uint32_t li = entry & IGFXGL_LBIN_IDX_MASK;
                            va = &xfV[dIdx[li * 2u]];
                            vb = &xfV[dIdx[li * 2u + 1u]];
                        }
                    }
                    SSE41_RASTER_ONE_FAST_LINE_NOZ(va, vb);
                }
            }
        }
    }
}
