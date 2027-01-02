/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * igfxgl_mmx.c - Base Pentium MMX whole-triangle and span kernels
 *
 * Compiled strictly with -mmmx -mno-sse -mno-sse2 (NO pshufw, NO cmov, NO
 * SSE/SSE2, NO floating-point). Windows NT 4.0 natively saves/restores
 * MM0-MM7 via FNSAVE/FRSTOR because they alias the x87 register stack.
 *
 * On i386 targets, the hottest flat GL_LESS + zWrite leaf kernels use
 * zero-spill whole-triangle 2-pixel-unrolled base-Pentium-MMX inline assembly
 * (both linear and push-free Morton Z-order layouts, plus blend7 constA/add).
 *
 * Callers MUST check igfxgl_detect_mmx() first.
 */
#include <mmintrin.h>
#include "igfxgl_rast.h"

int igfxgl_detect_mmx(void)
{
#if defined(__i386__) || defined(__x86_64__)
    uint32_t eax = 1u, ebx = 0u, ecx = 0u, edx = 0u;
    __asm__ __volatile__(
        "cpuid"
        : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
        :
        : "memory");
    return ((edx & (1u << 23)) != 0u) ? 1 : 0;
#else
    return 0;
#endif
}

typedef union _IGFXGL_MMX_U64 {
    uint64_t u;
    __m64    m;
} IGFXGL_MMX_U64;

typedef union _IGFXGL_MMX_I32X2 {
    int32_t i[2];
    __m64   m;
} IGFXGL_MMX_I32X2;

typedef union _IGFXGL_MMX_I16X4 {
    int16_t i[4];
    __m64   m;
} IGFXGL_MMX_I16X4;

typedef union _IGFXGL_MMX_U16X4 {
    uint16_t u[4];
    uint64_t u64;
    __m64    m;
} IGFXGL_MMX_U16X4;

#define W16(x) { (uint64_t)(x) * 0x0001000100010001ull }
#define W16_8(b) \
    W16((b) + 0), W16((b) + 1), W16((b) + 2), W16((b) + 3), \
    W16((b) + 4), W16((b) + 5), W16((b) + 6), W16((b) + 7)
#define W16_32(b) \
    W16_8((b) + 0), W16_8((b) + 8), W16_8((b) + 16), W16_8((b) + 24)

static const IGFXGL_MMX_U64 g_mmxW[257] __attribute__((aligned(8))) = {
    W16_32(0), W16_32(32), W16_32(64), W16_32(96),
    W16_32(128), W16_32(160), W16_32(192), W16_32(224),
    W16(256)
};

#undef W16
#define W16(x) { (uint64_t)((x) << 7) * 0x0001000100010001ull }

static const IGFXGL_MMX_U64 g_mmxW7[257] __attribute__((aligned(8))) = {
    W16_32(0), W16_32(32), W16_32(64), W16_32(96),
    W16_32(128), W16_32(160), W16_32(192), W16_32(224),
    W16(256)
};

#undef W16
#undef W16_32
#undef W16_8
#define WF(x) { ((uint64_t)256u << 48) | ((uint64_t)((x) + ((x) >> 7)) * 0x0000000100010001ull) }
#define WF_8(b) \
    WF((b) + 0), WF((b) + 1), WF((b) + 2), WF((b) + 3), \
    WF((b) + 4), WF((b) + 5), WF((b) + 6), WF((b) + 7)
#define WF_32(b) \
    WF_8((b) + 0), WF_8((b) + 8), WF_8((b) + 16), WF_8((b) + 24)

static const IGFXGL_MMX_U64 g_mmxFogW[257] __attribute__((aligned(8))) = {
    WF_32(0), WF_32(32), WF_32(64), WF_32(96),
    WF_32(128), WF_32(160), WF_32(192), WF_32(224),
    { ((uint64_t)256u << 48) | ((uint64_t)256u * 0x0000000100010001ull) }
};

#undef WF_32
#undef WF_8
#undef WF

#define M1(x) ((((x) & 1u)) | (((x) & 2u) << 1) | (((x) & 4u) << 2) | \
               (((x) & 8u) << 3) | (((x) & 16u) << 4) | (((x) & 32u) << 5) | \
               (((x) & 64u) << 6) | (((x) & 128u) << 7) | (((x) & 256u) << 8) | \
               (((x) & 512u) << 9) | (((x) & 1024u) << 10))
#define M1_8(b) \
    M1((b) + 0), M1((b) + 1), M1((b) + 2), M1((b) + 3), \
    M1((b) + 4), M1((b) + 5), M1((b) + 6), M1((b) + 7)
#define M1_64(b) \
    M1_8((b) + 0), M1_8((b) + 8), M1_8((b) + 16), M1_8((b) + 24), \
    M1_8((b) + 32), M1_8((b) + 40), M1_8((b) + 48), M1_8((b) + 56)
#define M1_256(b) \
    M1_64((b) + 0), M1_64((b) + 64), M1_64((b) + 128), M1_64((b) + 192)

const uint32_t igfxgl_morton10[2048] = {
    M1_256(0),    M1_256(256),  M1_256(512),  M1_256(768),
    M1_256(1024), M1_256(1280), M1_256(1536), M1_256(1792)
};

#undef M1_256
#undef M1_64
#undef M1_8
#undef M1

static const IGFXGL_MMX_U64 g_mmx255 __attribute__((aligned(8))) = {
    0x00FF00FF00FF00FFull
};

static __inline __attribute__((always_inline)) __m64 gl_mmx_load_u64(const uint32_t *p)
{
    __m64 r;
    __asm__("movq %1, %0" : "=y"(r) : "m"(*(const char (*)[8])p));
    return r;
}

static __inline __attribute__((always_inline)) __m64 gl_mmx_div255_fast(__m64 x, __m64 c255)
{
    return _mm_srli_pi16(_mm_add_pi16(x, c255), 8);
}

static __inline __attribute__((always_inline)) __m64 gl_mmx_apply_comb(
    __m64 tpx, __m64 cmul, __m64 cadd)
{
    return _mm_srli_pi16(_mm_add_pi16(_mm_mullo_pi16(tpx, cmul), cadd), 8);
}

static __inline __attribute__((always_inline)) __m64 gl_mmx_bilerp_wrap(
    const uint32_t *wrapPx, uint32_t wrapStride,
    uint32_t u16, uint32_t v16,
    uint32_t wMask, uint32_t hMask, uint8_t wShift,
    __m64 zero)
{
    uint32_t x0 = (u16 >> 16) & wMask;
    uint32_t y0 = (v16 >> 16) & hMask;
    const uint32_t *p0 = wrapPx + (y0 << wShift) + y0 + x0;
    uint32_t fx = (u16 >> 8) & 0xFFu;
    uint32_t fy = (v16 >> 8) & 0xFFu;
    __m64 wx = g_mmxW7[fx].m;
    __m64 q0 = gl_mmx_load_u64(p0);
    __m64 q1 = gl_mmx_load_u64(p0 + wrapStride);
    __m64 c00 = _mm_unpacklo_pi8(q0, zero);
    __m64 c10 = _mm_unpackhi_pi8(q0, zero);
    __m64 d0 = _mm_sub_pi16(c10, c00);
    __m64 r0 = _mm_add_pi16(c00, _mm_mulhi_pi16(_mm_add_pi16(d0, d0), wx));
    __m64 c01 = _mm_unpacklo_pi8(q1, zero);
    __m64 c11 = _mm_unpackhi_pi8(q1, zero);
    __m64 d1 = _mm_sub_pi16(c11, c01);
    __m64 r1 = _mm_add_pi16(c01, _mm_mulhi_pi16(_mm_add_pi16(d1, d1), wx));
    __m64 dv = _mm_sub_pi16(r1, r0);
    return _mm_add_pi16(r0, _mm_mulhi_pi16(_mm_add_pi16(dv, dv), g_mmxW7[fy].m));
}

static __inline __attribute__((always_inline)) __m64 gl_mmx_bilerp_pow2_fast(
    const uint32_t *texPx,
    uint32_t u16, uint32_t v16,
    uint32_t wMask, uint32_t hMask, uint8_t wShift,
    __m64 zero)
{
    uint32_t x0 = (u16 >> 16) & wMask;
    uint32_t y0 = (v16 >> 16) & hMask;
    uint32_t y1 = (y0 + 1u) & hMask;
    uint32_t r0o = y0 << wShift;
    uint32_t r1o = y1 << wShift;
    uint32_t fx = (u16 >> 8) & 0xFFu;
    uint32_t fy = (v16 >> 8) & 0xFFu;
    __m64 wx = g_mmxW7[fx].m;
    __m64 c00, c10, c01, c11, d0, r0, d1, r1, dv;
    if (x0 < wMask) {
        __m64 q0 = gl_mmx_load_u64(texPx + r0o + x0);
        __m64 q1 = gl_mmx_load_u64(texPx + r1o + x0);
        c00 = _mm_unpacklo_pi8(q0, zero);
        c10 = _mm_unpackhi_pi8(q0, zero);
        c01 = _mm_unpacklo_pi8(q1, zero);
        c11 = _mm_unpackhi_pi8(q1, zero);
    } else {
        c00 = _mm_unpacklo_pi8(_mm_cvtsi32_si64((int)texPx[r0o | x0]), zero);
        c10 = _mm_unpacklo_pi8(_mm_cvtsi32_si64((int)texPx[r0o]), zero);
        c01 = _mm_unpacklo_pi8(_mm_cvtsi32_si64((int)texPx[r1o | x0]), zero);
        c11 = _mm_unpacklo_pi8(_mm_cvtsi32_si64((int)texPx[r1o]), zero);
    }
    d0 = _mm_sub_pi16(c10, c00);
    r0 = _mm_add_pi16(c00, _mm_mulhi_pi16(_mm_add_pi16(d0, d0), wx));
    d1 = _mm_sub_pi16(c11, c01);
    r1 = _mm_add_pi16(c01, _mm_mulhi_pi16(_mm_add_pi16(d1, d1), wx));
    dv = _mm_sub_pi16(r1, r0);
    return _mm_add_pi16(r0, _mm_mulhi_pi16(_mm_add_pi16(dv, dv), g_mmxW7[fy].m));
}

static __inline __attribute__((always_inline)) __m64 gl_mmx_sample_nearest(
    const uint32_t *texPx,
    uint32_t u16, uint32_t v16,
    uint32_t wMask, uint32_t hMask, uint8_t wShift,
    __m64 zero)
{
    uint32_t idx = (((v16 >> 16) & hMask) << wShift) | ((u16 >> 16) & wMask);
    return _mm_unpacklo_pi8(_mm_cvtsi32_si64((int)texPx[idx]), zero);
}

static __inline __attribute__((always_inline)) __m64 gl_mmx_sample_morton(
    const uint32_t *mortonPx,
    uint32_t u16, uint32_t v16,
    uint32_t wMask, uint32_t hMask,
    __m64 zero)
{
    uint32_t x0 = (u16 >> 16) & wMask;
    uint32_t y0 = (v16 >> 16) & hMask;
    uint32_t idx = igfxgl_morton10[x0] | (igfxgl_morton10[y0] << 1);
    return _mm_unpacklo_pi8(_mm_cvtsi32_si64((int)mortonPx[idx]), zero);
}

static __inline __attribute__((always_inline)) __m64 gl_mmx_fog_var(
    __m64 tpx, __m64 fogCol16, int32_t fg16)
{
    int32_t c = fg16 >> 16;
    uint32_t fgi, wI;
    if (c < 0) c = 0;
    if (c > 255) c = 255;
    fgi = (uint32_t)c;
    wI = 256u - (fgi + (fgi >> 7));
    return _mm_srli_pi16(
        _mm_add_pi16(_mm_mullo_pi16(tpx, g_mmxFogW[fgi].m),
                     _mm_mullo_pi16(fogCol16, g_mmxW[wI].m)),
        8);
}

static __inline __attribute__((always_inline)) __m64 gl_mmx_broadcast_a(__m64 src16)
{
    __m64 a2 = _mm_unpackhi_pi16(src16, src16);
    return _mm_unpackhi_pi16(a2, a2);
}

static __inline __attribute__((always_inline)) uint32_t gl_mmx_pack_u32(__m64 v16, __m64 zero)
{
    return (uint32_t)_mm_cvtsi64_si32(_mm_packs_pu16(v16, zero));
}

static __inline __attribute__((always_inline)) __m64 gl_mmx_pack_col7(
    int32_t b16, int32_t g16, int32_t r16, int32_t a16)
{
    IGFXGL_MMX_I16X4 u;
    int32_t b = (b16 + 256) >> 9;
    int32_t g = (g16 + 256) >> 9;
    int32_t r = (r16 + 256) >> 9;
    int32_t a = (a16 + 256) >> 9;
    if (b < -32768) b = -32768; else if (b > 32767) b = 32767;
    if (g < -32768) g = -32768; else if (g > 32767) g = 32767;
    if (r < -32768) r = -32768; else if (r > 32767) r = 32767;
    if (a < -32768) a = -32768; else if (a > 32767) a = 32767;
    u.i[0] = (int16_t)b;
    u.i[1] = (int16_t)g;
    u.i[2] = (int16_t)r;
    u.i[3] = (int16_t)a;
    return u.m;
}

static __inline __attribute__((always_inline)) __m64 gl_mmx_load_u16x4(const uint16_t v[4])
{
    IGFXGL_MMX_U16X4 u;
    u.u[0] = v[0];
    u.u[1] = v[1];
    u.u[2] = v[2];
    u.u[3] = v[3];
    return u.m;
}

static __inline __attribute__((always_inline)) __m64 gl_mmx_broadcast_alpha_w(uint8_t ca)
{
    uint16_t wa = (uint16_t)((uint32_t)ca + ((uint32_t)ca >> 7));
    IGFXGL_MMX_U16X4 u;
    u.u[0] = wa;
    u.u[1] = wa;
    u.u[2] = wa;
    u.u[3] = wa;
    return u.m;
}

static __inline __attribute__((always_inline)) void gl_mmx_fold_fog_fgi(
    const uint16_t baseMul[4], uint32_t fogRB, uint32_t fogG, uint32_t fgi,
    IGFXGL_MMX_U16X4 *outMul, IGFXGL_MMX_U16X4 *outAdd)
{
    uint32_t wF = fgi + (fgi >> 7);
    uint32_t wI = 256u - wF;
    uint32_t faRB = fogRB * wI + 0x00800080u;
    outMul->u[0] = (uint16_t)(((uint32_t)baseMul[0] * wF + 128u) >> 8);
    outMul->u[1] = (uint16_t)(((uint32_t)baseMul[1] * wF + 128u) >> 8);
    outMul->u[2] = (uint16_t)(((uint32_t)baseMul[2] * wF + 128u) >> 8);
    outMul->u[3] = baseMul[3];
    outAdd->u[0] = (uint16_t)faRB;
    outAdd->u[1] = (uint16_t)(fogG * wI + 128u);
    outAdd->u[2] = (uint16_t)(faRB >> 16);
    outAdd->u[3] = 128u;
}

static __inline __attribute__((always_inline)) void gl_mmx_fold_fog_mid_scalar(
    const uint16_t baseMul[4], uint32_t fogCol32, int32_t fgMid16,
    IGFXGL_MMX_U16X4 *outMul, IGFXGL_MMX_U16X4 *outAdd)
{
    int32_t c = fgMid16 >> 16;
    if (c < 0) c = 0;
    if (c > 255) c = 255;
    gl_mmx_fold_fog_fgi(baseMul, fogCol32 & 0x00FF00FFu, (fogCol32 >> 8) & 0xFFu,
                        (uint32_t)c, outMul, outAdd);
}

static __inline __attribute__((always_inline)) uint32_t gl_mmx_blend1(
    __m64 src16, uint32_t dstPx, __m64 zero, __m64 c255)
{
    __m64 sa = gl_mmx_broadcast_a(src16);
    __m64 isa = _mm_sub_pi16(c255, sa);
    __m64 dst16 = _mm_unpacklo_pi8(_mm_cvtsi32_si64((int)dstPx), zero);
    __m64 res = gl_mmx_div255_fast(_mm_add_pi16(_mm_mullo_pi16(src16, sa),
                                                _mm_mullo_pi16(dst16, isa)), c255);
    return (uint32_t)_mm_cvtsi64_si32(_mm_packs_pu16(res, zero));
}

static __inline __attribute__((always_inline)) uint32_t gl_mmx_blend2(
    __m64 src16, uint32_t dstPx, __m64 zero, __m64 c255)
{
    __m64 sa = gl_mmx_broadcast_a(src16);
    __m64 dst16 = _mm_unpacklo_pi8(_mm_cvtsi32_si64((int)dstPx), zero);
    __m64 ssc = gl_mmx_div255_fast(_mm_mullo_pi16(src16, sa), c255);
    return (uint32_t)_mm_cvtsi64_si32(_mm_packs_pu16(_mm_add_pi16(ssc, dst16), zero));
}

static __inline __attribute__((always_inline)) uint32_t gl_mmx_blend3(
    __m64 src16, uint32_t dstPx, __m64 zero, __m64 c255)
{
    __m64 sp = _mm_packs_pu16(src16, zero);
    (void)c255;
    return (uint32_t)_mm_cvtsi64_si32(_mm_adds_pu8(sp, _mm_cvtsi32_si64((int)dstPx)));
}

static __inline __attribute__((always_inline)) uint32_t gl_mmx_blend4(
    __m64 src16, uint32_t dstPx, __m64 zero, __m64 c255)
{
    __m64 isa = _mm_sub_pi16(c255, gl_mmx_broadcast_a(src16));
    __m64 dst16 = _mm_unpacklo_pi8(_mm_cvtsi32_si64((int)dstPx), zero);
    __m64 dsc = gl_mmx_div255_fast(_mm_mullo_pi16(dst16, isa), c255);
    return (uint32_t)_mm_cvtsi64_si32(_mm_packs_pu16(_mm_add_pi16(src16, dsc), zero));
}

static __inline __attribute__((always_inline)) uint32_t gl_mmx_blend5(
    __m64 src16, uint32_t dstPx, __m64 zero, __m64 c255)
{
    __m64 dst16 = _mm_unpacklo_pi8(_mm_cvtsi32_si64((int)dstPx), zero);
    __m64 res = gl_mmx_div255_fast(_mm_mullo_pi16(src16, dst16), c255);
    return (uint32_t)_mm_cvtsi64_si32(_mm_packs_pu16(res, zero));
}

static __inline __attribute__((always_inline)) uint32_t gl_mmx_blend7(
    __m64 src16, uint32_t dstPx, __m64 zero, __m64 c255)
{
    __m64 sa = gl_mmx_broadcast_a(src16);
    __m64 dst16 = _mm_unpacklo_pi8(_mm_cvtsi32_si64((int)dstPx), zero);
    __m64 dsc = gl_mmx_div255_fast(_mm_mullo_pi16(dst16, sa), c255);
    return (uint32_t)_mm_cvtsi64_si32(_mm_packs_pu16(_mm_add_pi16(src16, dsc), zero));
}

static __inline __attribute__((always_inline)) uint32_t gl_mmx_blend9(
    __m64 src16, uint32_t dstPx, __m64 zero, __m64 c255, __m64 constAW)
{
    __m64 dst16 = _mm_unpacklo_pi8(_mm_cvtsi32_si64((int)dstPx), zero);
    __m64 dsc = gl_mmx_div255_fast(_mm_mullo_pi16(dst16, constAW), c255);
    return (uint32_t)_mm_cvtsi64_si32(_mm_packs_pu16(_mm_add_pi16(src16, dsc), zero));
}

/* ---- Compact Zero-Spill Leaf Span & Whole-Triangle Kernels (NO emms!) --- */

typedef struct _IGFXGL_MMX_FAST_CTX {
    const uint32_t  *texPx;
    const uint32_t  *wrapPx;
    const uint32_t  *mortonPx;
    uint32_t         wrapStride;
    uint32_t         wMask;
    uint32_t         hMask;
    int32_t          dz6;
    uint32_t         du16;
    uint32_t         dv16;
    uint8_t          wShift;
    uint8_t          constAlpha;
    uint8_t          pad[2];
    IGFXGL_MMX_U16X4 cmul;
    IGFXGL_MMX_U16X4 cadd;
    IGFXGL_MMX_U16X4 constAlphaW;
} IGFXGL_MMX_FAST_CTX;

#if defined(__i386__)

#if defined(_WIN32)
#define IGFXGL_ASM_MORTON "_igfxgl_morton10"
#else
#define IGFXGL_ASM_MORTON "igfxgl_morton10"
#endif

typedef igfxgl_leaf_fn_t mmx_asm_fn_t;

static __inline __attribute__((always_inline)) void mmx_fill_asm_base(
    IGFXGL_MMX_ASM_ARGS *a, const IGFXGL_MMX_FAST_CTX *fc,
    const uint32_t *basePx, uint32_t cMinusZ, uint64_t extra)
{
    a->texPx     = basePx;
    a->dz6       = fc->dz6;
    a->hMask     = fc->hMask;
    a->wMask     = fc->wMask;
    a->dv16      = fc->dv16;
    a->du16      = fc->du16;
    a->cMinusZ   = cMinusZ;
    a->zEnd      = NULL;
    a->dz6_2     = (int32_t)((uint32_t)fc->dz6 << 1);
    a->wShift    = (uint32_t)fc->wShift;
    a->cmul      = fc->cmul.u64;
    a->cadd      = fc->cadd.u64;
    a->extra     = extra;
    a->c255      = g_mmx255.u;
    a->rowCur    = NULL;
    a->rowEnd    = NULL;
    a->rowStride = (uint32_t)sizeof(IGFXGL_MMX_ASM_ROW);
    a->dv16_2    = fc->dv16 << 1;
    a->du16_2    = fc->du16 << 1;
    a->padEnd2   = 0u;
}

static __inline __attribute__((always_inline)) void mmx_fill_asm_base_tri(
    IGFXGL_MMX_ASM_ARGS *a, const IGFXGL_MMX_TRI *tri,
    const uint32_t *basePx, uint32_t cMinusZ, uint64_t extra, uint8_t uvShift)
{
    IGFXGL_MMX_U16X4 cm, ca;
    cm.u[0] = tri->combMul[0]; cm.u[1] = tri->combMul[1];
    cm.u[2] = tri->combMul[2]; cm.u[3] = tri->combMul[3];
    ca.u[0] = tri->combAdd[0]; ca.u[1] = tri->combAdd[1];
    ca.u[2] = tri->combAdd[2]; ca.u[3] = tri->combAdd[3];
    a->texPx     = basePx;
    a->dz6       = tri->dz6Dx;
    a->hMask     = tri->hMask;
    a->wMask     = tri->wMask;
    a->dv16      = tri->dv16Dx << uvShift;
    a->du16      = tri->du16Dx << uvShift;
    a->cMinusZ   = cMinusZ;
    a->zEnd      = NULL;
    a->dz6_2     = (int32_t)((uint32_t)tri->dz6Dx << 1);
    a->wShift    = (uint32_t)tri->wShift;
    a->cmul      = cm.u64;
    a->cadd      = ca.u64;
    a->extra     = extra;
    a->c255      = g_mmx255.u;
    a->rowCur    = NULL;
    a->rowEnd    = NULL;
    a->rowStride = (uint32_t)sizeof(IGFXGL_MMX_ASM_ROW);
    a->dv16_2    = a->dv16 << 1;
    a->du16_2    = a->du16 << 1;
    a->padEnd2   = 0u;
}

static __inline __attribute__((always_inline)) void mmx_fill_asm_base_pre(
    IGFXGL_MMX_ASM_ARGS *a, const IGFXGL_PRE_TRI *pt,
    uint32_t cMinusZ, uint64_t extra, uint8_t uvShift,
    uint64_t cmul64, uint64_t cadd64)
{
    a->texPx     = pt->basePx;
    a->dz6       = pt->dz6Dx;
    a->hMask     = pt->hMask;
    a->wMask     = pt->wMask;
    a->dv16      = pt->dv16Dx << uvShift;
    a->du16      = pt->du16Dx << uvShift;
    a->cMinusZ   = cMinusZ;
    a->zEnd      = NULL;
    a->dz6_2     = (int32_t)((uint32_t)pt->dz6Dx << 1);
    a->wShift    = (uint32_t)pt->wShift;
    a->cmul      = cmul64;
    a->cadd      = cadd64;
    a->extra     = extra;
    a->c255      = g_mmx255.u;
    a->rowCur    = NULL;
    a->rowEnd    = NULL;
    a->rowStride = (uint32_t)sizeof(IGFXGL_MMX_ASM_ROW);
    a->dv16_2    = a->dv16 << 1;
    a->du16_2    = a->du16 << 1;
    a->padEnd2   = 0u;
}

/*
 * Unified integer-UV register convention for ALL i386 MMX asm leaves
 * (ZERO movd %mm, %gpr cross-domain stalls, ZERO push/pop in inner loops):
 *   %ebp = IGFXGL_MMX_ASM_ARGS *a
 *   %ebx = z6, %edx = zDst, %esi = u (shifted by uvShift), %edi = v (shifted)
 *   %mm6 = cmul, %mm5 = cadd, %mm7 = zero, %mm4 = constAlphaW (constA only)
 */

#define MMX_ASM_COMB2 \
    "punpcklbw %%mm7, %%mm0\n\t" \
    "punpcklbw %%mm7, %%mm1\n\t" \
    "pmullw %%mm6, %%mm0\n\t" \
    "pmullw %%mm6, %%mm1\n\t" \
    "paddw %%mm5, %%mm0\n\t" \
    "paddw %%mm5, %%mm1\n\t" \
    "psrlw $8, %%mm0\n\t" \
    "psrlw $8, %%mm1\n\t"

#define MMX_ASM_COMB1 \
    "punpcklbw %%mm7, %%mm0\n\t" \
    "pmullw %%mm6, %%mm0\n\t" \
    "paddw %%mm5, %%mm0\n\t" \
    "psrlw $8, %%mm0\n\t"

#define MMX_ASM_LOAD_LINEAR(REG) \
    "movl %%edi, %%eax\n\t" \
    "shrl $16, %%eax\n\t" \
    "andl 0x08(%%ebp), %%eax\n\t" \
    "movl 0x24(%%ebp), %%ecx\n\t" \
    "shll %%cl, %%eax\n\t" \
    "movl %%esi, %%ecx\n\t" \
    "shrl $16, %%ecx\n\t" \
    "andl 0x0c(%%ebp), %%ecx\n\t" \
    "orl  %%ecx, %%eax\n\t" \
    "movl 0x00(%%ebp), %%ecx\n\t" \
    "movd (%%ecx,%%eax,4), " REG "\n\t"

#define MMX_ASM_LOAD_LINEAR_ADV(REG) \
    "movl %%edi, %%eax\n\t" \
    "addl 0x10(%%ebp), %%edi\n\t" \
    "shrl $16, %%eax\n\t" \
    "andl 0x08(%%ebp), %%eax\n\t" \
    "movl 0x24(%%ebp), %%ecx\n\t" \
    "shll %%cl, %%eax\n\t" \
    "movl %%esi, %%ecx\n\t" \
    "addl 0x14(%%ebp), %%esi\n\t" \
    "shrl $16, %%ecx\n\t" \
    "andl 0x0c(%%ebp), %%ecx\n\t" \
    "orl  %%ecx, %%eax\n\t" \
    "movl 0x00(%%ebp), %%ecx\n\t" \
    "movd (%%ecx,%%eax,4), " REG "\n\t"

#define MMX_ASM_LOAD_LIN512(REG) \
    "movl %%edi, %%eax\n\t" \
    "shrl $14, %%eax\n\t" \
    "andl $0x0003FE00, %%eax\n\t" \
    "movl %%esi, %%ecx\n\t" \
    "shrl $23, %%ecx\n\t" \
    "orl  %%ecx, %%eax\n\t" \
    "movl 0x00(%%ebp), %%ecx\n\t" \
    "movd (%%ecx,%%eax,4), " REG "\n\t"

#define MMX_ASM_LOAD_LIN512_ADV(REG) \
    "movl %%edi, %%eax\n\t" \
    "addl 0x10(%%ebp), %%edi\n\t" \
    "shrl $14, %%eax\n\t" \
    "andl $0x0003FE00, %%eax\n\t" \
    "movl %%esi, %%ecx\n\t" \
    "addl 0x14(%%ebp), %%esi\n\t" \
    "shrl $23, %%ecx\n\t" \
    "orl  %%ecx, %%eax\n\t" \
    "movl 0x00(%%ebp), %%ecx\n\t" \
    "movd (%%ecx,%%eax,4), " REG "\n\t"

#define MMX_ASM_LOAD_LIN256(REG) \
    "movl %%edi, %%eax\n\t" \
    "shrl $16, %%eax\n\t" \
    "andl $0x0000FF00, %%eax\n\t" \
    "movl %%esi, %%ecx\n\t" \
    "shrl $24, %%ecx\n\t" \
    "orl  %%ecx, %%eax\n\t" \
    "movl 0x00(%%ebp), %%ecx\n\t" \
    "movd (%%ecx,%%eax,4), " REG "\n\t"

#define MMX_ASM_LOAD_LIN256_ADV(REG) \
    "movl %%edi, %%eax\n\t" \
    "addl 0x10(%%ebp), %%edi\n\t" \
    "shrl $16, %%eax\n\t" \
    "andl $0x0000FF00, %%eax\n\t" \
    "movl %%esi, %%ecx\n\t" \
    "addl 0x14(%%ebp), %%esi\n\t" \
    "shrl $24, %%ecx\n\t" \
    "orl  %%ecx, %%eax\n\t" \
    "movl 0x00(%%ebp), %%ecx\n\t" \
    "movd (%%ecx,%%eax,4), " REG "\n\t"

#define MMX_ASM_LOAD_LIN128(REG) \
    "movl %%edi, %%eax\n\t" \
    "shrl $18, %%eax\n\t" \
    "andl $0x00003F80, %%eax\n\t" \
    "movl %%esi, %%ecx\n\t" \
    "shrl $25, %%ecx\n\t" \
    "orl  %%ecx, %%eax\n\t" \
    "movl 0x00(%%ebp), %%ecx\n\t" \
    "movd (%%ecx,%%eax,4), " REG "\n\t"

#define MMX_ASM_LOAD_LIN128_ADV(REG) \
    "movl %%edi, %%eax\n\t" \
    "addl 0x10(%%ebp), %%edi\n\t" \
    "shrl $18, %%eax\n\t" \
    "andl $0x00003F80, %%eax\n\t" \
    "movl %%esi, %%ecx\n\t" \
    "addl 0x14(%%ebp), %%esi\n\t" \
    "shrl $25, %%ecx\n\t" \
    "orl  %%ecx, %%eax\n\t" \
    "movl 0x00(%%ebp), %%ecx\n\t" \
    "movd (%%ecx,%%eax,4), " REG "\n\t"

#define MMX_ASM_LOAD_LIN64(REG) \
    "movl %%edi, %%eax\n\t" \
    "shrl $20, %%eax\n\t" \
    "andl $0x00000FC0, %%eax\n\t" \
    "movl %%esi, %%ecx\n\t" \
    "shrl $26, %%ecx\n\t" \
    "orl  %%ecx, %%eax\n\t" \
    "movl 0x00(%%ebp), %%ecx\n\t" \
    "movd (%%ecx,%%eax,4), " REG "\n\t"

#define MMX_ASM_LOAD_LIN64_ADV(REG) \
    "movl %%edi, %%eax\n\t" \
    "addl 0x10(%%ebp), %%edi\n\t" \
    "shrl $20, %%eax\n\t" \
    "andl $0x00000FC0, %%eax\n\t" \
    "movl %%esi, %%ecx\n\t" \
    "addl 0x14(%%ebp), %%esi\n\t" \
    "shrl $26, %%ecx\n\t" \
    "orl  %%ecx, %%eax\n\t" \
    "movl 0x00(%%ebp), %%ecx\n\t" \
    "movd (%%ecx,%%eax,4), " REG "\n\t"

#define MMX_ASM_LOAD_LIN512_EBX(REG) \
    "movl %%edi, %%eax\n\t" \
    "shrl $14, %%eax\n\t" \
    "andl $0x0003FE00, %%eax\n\t" \
    "movl %%esi, %%ecx\n\t" \
    "shrl $23, %%ecx\n\t" \
    "orl  %%ecx, %%eax\n\t" \
    "movd (%%ebx,%%eax,4), " REG "\n\t"

#define MMX_ASM_LOAD_LIN512_EBX_ADV(REG) \
    "movl %%edi, %%eax\n\t" \
    "addl 0(%%esp), %%edi\n\t" \
    "shrl $14, %%eax\n\t" \
    "andl $0x0003FE00, %%eax\n\t" \
    "movl %%esi, %%ecx\n\t" \
    "addl 4(%%esp), %%esi\n\t" \
    "shrl $23, %%ecx\n\t" \
    "orl  %%ecx, %%eax\n\t" \
    "movd (%%ebx,%%eax,4), " REG "\n\t"

#define MMX_ASM_LOAD_LIN256_EBX(REG) \
    "movl %%edi, %%eax\n\t" \
    "shrl $16, %%eax\n\t" \
    "andl $0x0000FF00, %%eax\n\t" \
    "movl %%esi, %%ecx\n\t" \
    "shrl $24, %%ecx\n\t" \
    "orl  %%ecx, %%eax\n\t" \
    "movd (%%ebx,%%eax,4), " REG "\n\t"

#define MMX_ASM_LOAD_LIN256_EBX_ADV(REG) \
    "movl %%edi, %%eax\n\t" \
    "addl 0(%%esp), %%edi\n\t" \
    "shrl $16, %%eax\n\t" \
    "andl $0x0000FF00, %%eax\n\t" \
    "movl %%esi, %%ecx\n\t" \
    "addl 4(%%esp), %%esi\n\t" \
    "shrl $24, %%ecx\n\t" \
    "orl  %%ecx, %%eax\n\t" \
    "movd (%%ebx,%%eax,4), " REG "\n\t"

#define MMX_ASM_LOAD_LIN128_EBX(REG) \
    "movl %%edi, %%eax\n\t" \
    "shrl $18, %%eax\n\t" \
    "andl $0x00003F80, %%eax\n\t" \
    "movl %%esi, %%ecx\n\t" \
    "shrl $25, %%ecx\n\t" \
    "orl  %%ecx, %%eax\n\t" \
    "movd (%%ebx,%%eax,4), " REG "\n\t"

#define MMX_ASM_LOAD_LIN128_EBX_ADV(REG) \
    "movl %%edi, %%eax\n\t" \
    "addl 0(%%esp), %%edi\n\t" \
    "shrl $18, %%eax\n\t" \
    "andl $0x00003F80, %%eax\n\t" \
    "movl %%esi, %%ecx\n\t" \
    "addl 4(%%esp), %%esi\n\t" \
    "shrl $25, %%ecx\n\t" \
    "orl  %%ecx, %%eax\n\t" \
    "movd (%%ebx,%%eax,4), " REG "\n\t"

#define MMX_ASM_LOAD_LIN64_EBX(REG) \
    "movl %%edi, %%eax\n\t" \
    "shrl $20, %%eax\n\t" \
    "andl $0x00000FC0, %%eax\n\t" \
    "movl %%esi, %%ecx\n\t" \
    "shrl $26, %%ecx\n\t" \
    "orl  %%ecx, %%eax\n\t" \
    "movd (%%ebx,%%eax,4), " REG "\n\t"

#define MMX_ASM_LOAD_LIN64_EBX_ADV(REG) \
    "movl %%edi, %%eax\n\t" \
    "addl 0(%%esp), %%edi\n\t" \
    "shrl $20, %%eax\n\t" \
    "andl $0x00000FC0, %%eax\n\t" \
    "movl %%esi, %%ecx\n\t" \
    "addl 4(%%esp), %%esi\n\t" \
    "shrl $26, %%ecx\n\t" \
    "orl  %%ecx, %%eax\n\t" \
    "movd (%%ebx,%%eax,4), " REG "\n\t"

#define MMX_ASM_COMB2_04 \
    "punpcklbw %%mm7, %%mm0\n\t" \
    "punpcklbw %%mm7, %%mm4\n\t" \
    "pmullw %%mm6, %%mm0\n\t" \
    "pmullw %%mm6, %%mm4\n\t" \
    "paddw %%mm5, %%mm0\n\t" \
    "paddw %%mm5, %%mm4\n\t" \
    "psrlw $8, %%mm0\n\t" \
    "psrlw $8, %%mm4\n\t" \
    "packuswb %%mm4, %%mm0\n\t"

#define MMX_ASM_COMB1_0 \
    "punpcklbw %%mm7, %%mm0\n\t" \
    "pmullw %%mm6, %%mm0\n\t" \
    "paddw %%mm5, %%mm0\n\t" \
    "psrlw $8, %%mm0\n\t" \
    "packuswb %%mm7, %%mm0\n\t"

#define MMX_ASM_NOCOMB2_04 \
    "punpckldq %%mm4, %%mm0\n\t"

#define MMX_ASM_NOCOMB1_0 ""

#define MMX_DEFINE_ASM_LEAF_ADD_BL(NAME, LOAD_EBX, LOAD_EBX_ADV, COMB2, COMB1) \
static __attribute__((noinline)) void NAME(IGFXGL_MMX_ASM_ARGS *args) \
{ \
    __asm__ __volatile__( \
        "pushl %%ebp\n\t" \
        "pushl %%ebx\n\t" \
        "subl $20, %%esp\n\t" \
        "movl %%eax, 16(%%esp)\n\t" \
        "movl 0x00(%%eax), %%ebx\n\t" \
        "movl 0x18(%%eax), %%ebp\n\t" \
        "movl 0x10(%%eax), %%ecx\n\t" \
        "movl %%ecx, 0(%%esp)\n\t" \
        "movl 0x14(%%eax), %%ecx\n\t" \
        "movl %%ecx, 4(%%esp)\n\t" \
        "movl 0x04(%%eax), %%ecx\n\t" \
        "movl %%ecx, 12(%%esp)\n\t" \
        "movd 0x20(%%eax), %%mm3\n\t" \
        "punpckldq %%mm3, %%mm3\n\t" \
        "movq 0x28(%%eax), %%mm6\n\t" \
        "movq 0x30(%%eax), %%mm5\n\t" \
        "pxor %%mm7, %%mm7\n\t" \
        ".p2align 4\n\t" \
        "0:\n\t" \
        "movl 16(%%esp), %%ecx\n\t" \
        "movl 0x48(%%ecx), %%eax\n\t" \
        "cmpl 0x4c(%%ecx), %%eax\n\t" \
        "jae 9f\n\t" \
        "movl 0x00(%%eax), %%edx\n\t" \
        "movl 0x04(%%eax), %%edi\n\t" \
        "movl %%edi, 8(%%esp)\n\t" \
        "movl 0x50(%%ecx), %%edi\n\t" \
        "cmpl $40, %%edi\n\t" \
        "jne 8f\n\t" \
        "movq 0x18(%%eax), %%mm6\n\t" \
        "movq 0x20(%%eax), %%mm5\n\t" \
        "8:\n\t" \
        "leal (%%eax,%%edi), %%esi\n\t" \
        "movl %%esi, 0x48(%%ecx)\n\t" \
        "movl 0x08(%%eax), %%ecx\n\t" \
        "movl 0x0c(%%eax), %%edi\n\t" \
        "movl 0x10(%%eax), %%esi\n\t" \
        "cmpl 8(%%esp), %%edx\n\t" \
        "jae 0b\n\t" \
        "testl $4, %%edx\n\t" \
        "jz 10f\n\t" \
        "movl %%ecx, %%eax\n\t" \
        "sarl $6, %%eax\n\t" \
        "movd %%eax, %%mm4\n\t" \
        "movd (%%edx), %%mm0\n\t" \
        "movq %%mm0, %%mm1\n\t" \
        "pcmpgtd %%mm4, %%mm1\n\t" \
        "pxor %%mm0, %%mm4\n\t" \
        "pand %%mm1, %%mm4\n\t" \
        "pxor %%mm4, %%mm0\n\t" \
        "movd %%mm0, (%%edx)\n\t" \
        "addl 12(%%esp), %%ecx\n\t" \
        "movd %%ecx, %%mm2\n\t" \
        "addl 12(%%esp), %%ecx\n\t" \
        "movd %%ecx, %%mm0\n\t" \
        "punpckldq %%mm0, %%mm2\n\t" \
        LOAD_EBX_ADV("%%mm0") \
        COMB1 \
        "pand %%mm1, %%mm0\n\t" \
        "movd (%%edx,%%ebp), %%mm4\n\t" \
        "paddusb %%mm4, %%mm0\n\t" \
        "movd %%mm0, (%%edx,%%ebp)\n\t" \
        "addl $4, %%edx\n\t" \
        "jmp 11f\n\t" \
        "10:\n\t" \
        "movd %%ecx, %%mm2\n\t" \
        "addl 12(%%esp), %%ecx\n\t" \
        "movd %%ecx, %%mm0\n\t" \
        "punpckldq %%mm0, %%mm2\n\t" \
        "11:\n\t" \
        "subl $8, 8(%%esp)\n\t" \
        ".p2align 4\n\t" \
        "1:\n\t" \
        "cmpl 8(%%esp), %%edx\n\t" \
        "ja 2f\n\t" \
        "movq %%mm2, %%mm4\n\t" \
        "psrad $6, %%mm4\n\t" \
        "movq (%%edx), %%mm0\n\t" \
        "paddd %%mm3, %%mm2\n\t" \
        "movq %%mm0, %%mm1\n\t" \
        "pcmpgtd %%mm4, %%mm1\n\t" \
        "pxor %%mm0, %%mm4\n\t" \
        "pand %%mm1, %%mm4\n\t" \
        "pxor %%mm4, %%mm0\n\t" \
        "movq %%mm0, (%%edx)\n\t" \
        LOAD_EBX_ADV("%%mm0") \
        LOAD_EBX_ADV("%%mm4") \
        COMB2 \
        "pand %%mm1, %%mm0\n\t" \
        "paddusb (%%edx,%%ebp), %%mm0\n\t" \
        "movq %%mm0, (%%edx,%%ebp)\n\t" \
        "addl $8, %%edx\n\t" \
        "jmp 1b\n\t" \
        ".p2align 4\n\t" \
        "2:\n\t" \
        "movl 8(%%esp), %%eax\n\t" \
        "addl $8, %%eax\n\t" \
        "cmpl %%eax, %%edx\n\t" \
        "jae 0b\n\t" \
        "movq %%mm2, %%mm4\n\t" \
        "psrad $6, %%mm4\n\t" \
        "movd (%%edx), %%mm0\n\t" \
        "movq %%mm0, %%mm1\n\t" \
        "pcmpgtd %%mm4, %%mm1\n\t" \
        "pxor %%mm0, %%mm4\n\t" \
        "pand %%mm1, %%mm4\n\t" \
        "pxor %%mm4, %%mm0\n\t" \
        "movd %%mm0, (%%edx)\n\t" \
        LOAD_EBX("%%mm0") \
        COMB1 \
        "pand %%mm1, %%mm0\n\t" \
        "movd (%%edx,%%ebp), %%mm4\n\t" \
        "paddusb %%mm4, %%mm0\n\t" \
        "movd %%mm0, (%%edx,%%ebp)\n\t" \
        "jmp 0b\n\t" \
        "9:\n\t" \
        "addl $20, %%esp\n\t" \
        "popl %%ebx\n\t" \
        "popl %%ebp\n\t" \
        : "+a"(args) \
        : \
        : "ecx", "edx", "esi", "edi", "cc", "memory"); \
}

static __attribute__((noinline)) void mmx_asm_zonly_less(IGFXGL_MMX_ASM_ARGS *args)
{
    __asm__ __volatile__(
        "pushl %%ebx\n\t"
        "pushl %%esi\n\t"
        "pushl %%edi\n\t"
        "movl %%eax, %%esi\n\t"
        "movl 0x04(%%esi), %%edi\n\t"
        "movd 0x20(%%esi), %%mm3\n\t"
        "punpckldq %%mm3, %%mm3\n\t"
        ".p2align 4\n\t"
        "0:\n\t"
        "movl 0x48(%%esi), %%eax\n\t"
        "cmpl 0x4c(%%esi), %%eax\n\t"
        "jae 9f\n\t"
        "movl 0x00(%%eax), %%edx\n\t"
        "movl 0x04(%%eax), %%ebx\n\t"
        "movl 0x08(%%eax), %%ecx\n\t"
        "addl 0x50(%%esi), %%eax\n\t"
        "movl %%eax, 0x48(%%esi)\n\t"
        "cmpl %%ebx, %%edx\n\t"
        "jae 0b\n\t"
        "testl $4, %%edx\n\t"
        "jz 10f\n\t"
        "movl %%ecx, %%eax\n\t"
        "sarl $6, %%eax\n\t"
        "movd %%eax, %%mm4\n\t"
        "movd (%%edx), %%mm0\n\t"
        "movq %%mm0, %%mm1\n\t"
        "pcmpgtd %%mm4, %%mm1\n\t"
        "pxor %%mm0, %%mm4\n\t"
        "pand %%mm1, %%mm4\n\t"
        "pxor %%mm4, %%mm0\n\t"
        "movd %%mm0, (%%edx)\n\t"
        "addl %%edi, %%ecx\n\t"
        "addl $4, %%edx\n\t"
        "10:\n\t"
        "movd %%ecx, %%mm2\n\t"
        "addl %%edi, %%ecx\n\t"
        "movd %%ecx, %%mm0\n\t"
        "punpckldq %%mm0, %%mm2\n\t"
        ".p2align 4\n\t"
        "1:\n\t"
        "leal 16(%%edx), %%eax\n\t"
        "cmpl %%ebx, %%eax\n\t"
        "ja 12f\n\t"
        "movq %%mm2, %%mm4\n\t"
        "psrad $6, %%mm4\n\t"
        "movq (%%edx), %%mm0\n\t"
        "paddd %%mm3, %%mm2\n\t"
        "movq %%mm0, %%mm1\n\t"
        "pcmpgtd %%mm4, %%mm1\n\t"
        "pxor %%mm0, %%mm4\n\t"
        "pand %%mm1, %%mm4\n\t"
        "pxor %%mm4, %%mm0\n\t"
        "movq %%mm0, (%%edx)\n\t"
        "movq %%mm2, %%mm4\n\t"
        "psrad $6, %%mm4\n\t"
        "movq 8(%%edx), %%mm0\n\t"
        "paddd %%mm3, %%mm2\n\t"
        "movq %%mm0, %%mm1\n\t"
        "pcmpgtd %%mm4, %%mm1\n\t"
        "pxor %%mm0, %%mm4\n\t"
        "pand %%mm1, %%mm4\n\t"
        "pxor %%mm4, %%mm0\n\t"
        "movq %%mm0, 8(%%edx)\n\t"
        "addl $16, %%edx\n\t"
        "jmp 1b\n\t"
        "12:\n\t"
        "leal 8(%%edx), %%eax\n\t"
        "cmpl %%ebx, %%eax\n\t"
        "ja 2f\n\t"
        "movq %%mm2, %%mm4\n\t"
        "psrad $6, %%mm4\n\t"
        "movq (%%edx), %%mm0\n\t"
        "paddd %%mm3, %%mm2\n\t"
        "movq %%mm0, %%mm1\n\t"
        "pcmpgtd %%mm4, %%mm1\n\t"
        "pxor %%mm0, %%mm4\n\t"
        "pand %%mm1, %%mm4\n\t"
        "pxor %%mm4, %%mm0\n\t"
        "movq %%mm0, (%%edx)\n\t"
        "addl $8, %%edx\n\t"
        "2:\n\t"
        "cmpl %%ebx, %%edx\n\t"
        "jae 0b\n\t"
        "movq %%mm2, %%mm4\n\t"
        "psrad $6, %%mm4\n\t"
        "movd (%%edx), %%mm0\n\t"
        "movq %%mm0, %%mm1\n\t"
        "pcmpgtd %%mm4, %%mm1\n\t"
        "pxor %%mm0, %%mm4\n\t"
        "pand %%mm1, %%mm4\n\t"
        "pxor %%mm4, %%mm0\n\t"
        "movd %%mm0, (%%edx)\n\t"
        "jmp 0b\n\t"
        "9:\n\t"
        "popl %%edi\n\t"
        "popl %%esi\n\t"
        "popl %%ebx\n\t"
        : "+a"(args)
        :
        : "ecx", "edx", "cc", "memory");
}

static __attribute__((noinline)) void mmx_asm_const_opaque_less(IGFXGL_MMX_ASM_ARGS *args)
{
    __asm__ __volatile__(
        "pushl %%ebp\n\t"
        "pushl %%ebx\n\t"
        "pushl %%esi\n\t"
        "pushl %%edi\n\t"
        "movl %%eax, %%esi\n\t"
        "movl 0x18(%%esi), %%ebp\n\t"
        "movl 0x04(%%esi), %%edi\n\t"
        "movd 0x20(%%esi), %%mm3\n\t"
        "punpckldq %%mm3, %%mm3\n\t"
        "movq 0x38(%%esi), %%mm6\n\t"
        ".p2align 4\n\t"
        "0:\n\t"
        "movl 0x48(%%esi), %%eax\n\t"
        "cmpl 0x4c(%%esi), %%eax\n\t"
        "jae 9f\n\t"
        "movl 0x00(%%eax), %%edx\n\t"
        "movl 0x04(%%eax), %%ebx\n\t"
        "movl 0x08(%%eax), %%ecx\n\t"
        "addl 0x50(%%esi), %%eax\n\t"
        "movl %%eax, 0x48(%%esi)\n\t"
        "cmpl %%ebx, %%edx\n\t"
        "jae 0b\n\t"
        "testl $4, %%edx\n\t"
        "jz 10f\n\t"
        "movl %%ecx, %%eax\n\t"
        "sarl $6, %%eax\n\t"
        "movd %%eax, %%mm4\n\t"
        "movd (%%edx), %%mm0\n\t"
        "movq %%mm0, %%mm1\n\t"
        "pcmpgtd %%mm4, %%mm1\n\t"
        "pxor %%mm0, %%mm4\n\t"
        "pand %%mm1, %%mm4\n\t"
        "pxor %%mm4, %%mm0\n\t"
        "movd %%mm0, (%%edx)\n\t"
        "movd (%%edx,%%ebp), %%mm0\n\t"
        "movq %%mm6, %%mm4\n\t"
        "pxor %%mm0, %%mm4\n\t"
        "pand %%mm1, %%mm4\n\t"
        "pxor %%mm4, %%mm0\n\t"
        "movd %%mm0, (%%edx,%%ebp)\n\t"
        "addl %%edi, %%ecx\n\t"
        "addl $4, %%edx\n\t"
        "10:\n\t"
        "movd %%ecx, %%mm2\n\t"
        "addl %%edi, %%ecx\n\t"
        "movd %%ecx, %%mm0\n\t"
        "punpckldq %%mm0, %%mm2\n\t"
        ".p2align 4\n\t"
        "1:\n\t"
        "leal 8(%%edx), %%eax\n\t"
        "cmpl %%ebx, %%eax\n\t"
        "ja 2f\n\t"
        "movq %%mm2, %%mm4\n\t"
        "psrad $6, %%mm4\n\t"
        "movq (%%edx), %%mm0\n\t"
        "paddd %%mm3, %%mm2\n\t"
        "movq %%mm0, %%mm1\n\t"
        "pcmpgtd %%mm4, %%mm1\n\t"
        "pxor %%mm0, %%mm4\n\t"
        "pand %%mm1, %%mm4\n\t"
        "pxor %%mm4, %%mm0\n\t"
        "movq %%mm0, (%%edx)\n\t"
        "movq (%%edx,%%ebp), %%mm0\n\t"
        "movq %%mm6, %%mm4\n\t"
        "pxor %%mm0, %%mm4\n\t"
        "pand %%mm1, %%mm4\n\t"
        "pxor %%mm4, %%mm0\n\t"
        "movq %%mm0, (%%edx,%%ebp)\n\t"
        "addl $8, %%edx\n\t"
        "jmp 1b\n\t"
        "2:\n\t"
        "cmpl %%ebx, %%edx\n\t"
        "jae 0b\n\t"
        "movq %%mm2, %%mm4\n\t"
        "psrad $6, %%mm4\n\t"
        "movd (%%edx), %%mm0\n\t"
        "movq %%mm0, %%mm1\n\t"
        "pcmpgtd %%mm4, %%mm1\n\t"
        "pxor %%mm0, %%mm4\n\t"
        "pand %%mm1, %%mm4\n\t"
        "pxor %%mm4, %%mm0\n\t"
        "movd %%mm0, (%%edx)\n\t"
        "movd (%%edx,%%ebp), %%mm0\n\t"
        "movq %%mm6, %%mm4\n\t"
        "pxor %%mm0, %%mm4\n\t"
        "pand %%mm1, %%mm4\n\t"
        "pxor %%mm4, %%mm0\n\t"
        "movd %%mm0, (%%edx,%%ebp)\n\t"
        "jmp 0b\n\t"
        "9:\n\t"
        "popl %%edi\n\t"
        "popl %%esi\n\t"
        "popl %%ebx\n\t"
        "popl %%ebp\n\t"
        : "+a"(args)
        :
        : "ecx", "edx", "cc", "memory");
}

#define MMX_ASM_LOAD_MORTON(REG) \
    "movl %%edi, %%eax\n\t" \
    "shrl $16, %%eax\n\t" \
    "andl 0x08(%%ebp), %%eax\n\t" \
    "movl " IGFXGL_ASM_MORTON "(,%%eax,4), %%eax\n\t" \
    "movl %%esi, %%ecx\n\t" \
    "shrl $16, %%ecx\n\t" \
    "andl 0x0c(%%ebp), %%ecx\n\t" \
    "movl " IGFXGL_ASM_MORTON "(,%%ecx,4), %%ecx\n\t" \
    "leal (%%ecx,%%eax,2), %%eax\n\t" \
    "movl 0x00(%%ebp), %%ecx\n\t" \
    "movd (%%ecx,%%eax,4), " REG "\n\t"

#define MMX_ASM_LOAD_MORTON_ADV(REG) \
    "movl %%edi, %%eax\n\t" \
    "addl 0x10(%%ebp), %%edi\n\t" \
    "shrl $16, %%eax\n\t" \
    "andl 0x08(%%ebp), %%eax\n\t" \
    "movl " IGFXGL_ASM_MORTON "(,%%eax,4), %%eax\n\t" \
    "movl %%esi, %%ecx\n\t" \
    "addl 0x14(%%ebp), %%esi\n\t" \
    "shrl $16, %%ecx\n\t" \
    "andl 0x0c(%%ebp), %%ecx\n\t" \
    "movl " IGFXGL_ASM_MORTON "(,%%ecx,4), %%ecx\n\t" \
    "leal (%%ecx,%%eax,2), %%eax\n\t" \
    "movl 0x00(%%ebp), %%ecx\n\t" \
    "movd (%%ecx,%%eax,4), " REG "\n\t"

#define MMX_DEFINE_ASM_LEAF(NAME, LOAD_TEX, LOAD_TEX_ADV, LOAD_EXTRA, COMB2, COMB1, STORE2, STORE1) \
static __attribute__((noinline)) void NAME(IGFXGL_MMX_ASM_ARGS *args) \
{ \
    __asm__ __volatile__( \
        "pushl %%ebp\n\t" \
        "pushl %%ebx\n\t" \
        "movl %%eax, %%ebp\n\t" \
        "movq 0x28(%%ebp), %%mm6\n\t" \
        "movq 0x30(%%ebp), %%mm5\n\t" \
        "pxor %%mm7, %%mm7\n\t" \
        LOAD_EXTRA \
        ".p2align 4\n\t" \
        "0:\n\t" \
        "movl 0x48(%%ebp), %%eax\n\t" \
        "cmpl 0x4c(%%ebp), %%eax\n\t" \
        "jae 9f\n\t" \
        "movl 0x00(%%eax), %%edx\n\t" \
        "movl 0x04(%%eax), %%ecx\n\t" \
        "subl $8, %%ecx\n\t" \
        "movl %%ecx, 0x1c(%%ebp)\n\t" \
        "movl 0x08(%%eax), %%ebx\n\t" \
        "movl 0x0c(%%eax), %%edi\n\t" \
        "movl 0x10(%%eax), %%esi\n\t" \
        "movl 0x50(%%ebp), %%ecx\n\t" \
        "cmpl $40, %%ecx\n\t" \
        "jne 8f\n\t" \
        "movq 0x18(%%eax), %%mm6\n\t" \
        "movq 0x20(%%eax), %%mm5\n\t" \
        "8:\n\t" \
        "addl %%ecx, %%eax\n\t" \
        "movl %%eax, 0x48(%%ebp)\n\t" \
        ".p2align 4\n\t" \
        "1:\n\t" \
        "cmpl 0x1c(%%ebp), %%edx\n\t" \
        "ja 2f\n\t" \
        "movl %%ebx, %%eax\n\t" \
        "sarl $6, %%eax\n\t" \
        "cmpl (%%edx), %%eax\n\t" \
        "jae 30f\n\t" \
        "10:\n\t" \
        "movl %%eax, %%ecx\n\t" \
        "movl %%ebx, %%eax\n\t" \
        "addl 0x04(%%ebp), %%eax\n\t" \
        "sarl $6, %%eax\n\t" \
        "cmpl 4(%%edx), %%eax\n\t" \
        "jae 31f\n\t" \
        "movl %%ecx, (%%edx)\n\t" \
        "movl %%eax, 4(%%edx)\n\t" \
        LOAD_TEX_ADV("%%mm0") \
        LOAD_TEX_ADV("%%mm1") \
        "addl 0x20(%%ebp), %%ebx\n\t" \
        COMB2 \
        "movl 0x18(%%ebp), %%ecx\n\t" \
        "addl %%edx, %%ecx\n\t" \
        STORE2 \
        "addl $8, %%edx\n\t" \
        "jmp 1b\n\t" \
        "30:\n\t" \
        "movl %%ebx, %%eax\n\t" \
        "addl 0x04(%%ebp), %%eax\n\t" \
        "sarl $6, %%eax\n\t" \
        "cmpl 4(%%edx), %%eax\n\t" \
        "jae 32f\n\t" \
        "35:\n\t" \
        "movl %%eax, 4(%%edx)\n\t" \
        "addl 0x14(%%ebp), %%esi\n\t" \
        "addl 0x10(%%ebp), %%edi\n\t" \
        LOAD_TEX_ADV("%%mm0") \
        "addl 0x20(%%ebp), %%ebx\n\t" \
        COMB1 \
        "movl 0x18(%%ebp), %%ecx\n\t" \
        "leal 4(%%edx,%%ecx), %%ecx\n\t" \
        STORE1 \
        "addl $8, %%edx\n\t" \
        "jmp 1b\n\t" \
        "31:\n\t" \
        "movl %%ecx, (%%edx)\n\t" \
        LOAD_TEX("%%mm0") \
        "addl 0x58(%%ebp), %%esi\n\t" \
        "addl 0x54(%%ebp), %%edi\n\t" \
        "addl 0x20(%%ebp), %%ebx\n\t" \
        COMB1 \
        "movl 0x18(%%ebp), %%ecx\n\t" \
        "addl %%edx, %%ecx\n\t" \
        STORE1 \
        "addl $8, %%edx\n\t" \
        "jmp 1b\n\t" \
        ".p2align 4\n\t" \
        "32:\n\t" \
        "addl 0x58(%%ebp), %%esi\n\t" \
        "addl 0x54(%%ebp), %%edi\n\t" \
        "addl 0x20(%%ebp), %%ebx\n\t" \
        "addl $8, %%edx\n\t" \
        "cmpl 0x1c(%%ebp), %%edx\n\t" \
        "ja 2f\n\t" \
        "movl %%ebx, %%eax\n\t" \
        "sarl $6, %%eax\n\t" \
        "cmpl (%%edx), %%eax\n\t" \
        "jb 10b\n\t" \
        "movl %%ebx, %%eax\n\t" \
        "addl 0x04(%%ebp), %%eax\n\t" \
        "sarl $6, %%eax\n\t" \
        "cmpl 4(%%edx), %%eax\n\t" \
        "jb 35b\n\t" \
        "movl $1, %%ecx\n\t" \
        ".p2align 4\n\t" \
        "320:\n\t" \
        "addl 0x20(%%ebp), %%ebx\n\t" \
        "addl $8, %%edx\n\t" \
        "cmpl 0x1c(%%ebp), %%edx\n\t" \
        "ja 329f\n\t" \
        "movl %%ebx, %%eax\n\t" \
        "sarl $6, %%eax\n\t" \
        "cmpl (%%edx), %%eax\n\t" \
        "jb 321f\n\t" \
        "movl %%ebx, %%eax\n\t" \
        "addl 0x04(%%ebp), %%eax\n\t" \
        "sarl $6, %%eax\n\t" \
        "cmpl 4(%%edx), %%eax\n\t" \
        "jb 322f\n\t" \
        "incl %%ecx\n\t" \
        "jmp 320b\n\t" \
        "321:\n\t" \
        "movl %%eax, 0x5c(%%ebp)\n\t" \
        "movl %%ecx, %%eax\n\t" \
        "imull 0x58(%%ebp), %%eax\n\t" \
        "addl %%eax, %%esi\n\t" \
        "movl %%ecx, %%eax\n\t" \
        "imull 0x54(%%ebp), %%eax\n\t" \
        "addl %%eax, %%edi\n\t" \
        "movl 0x5c(%%ebp), %%eax\n\t" \
        "jmp 10b\n\t" \
        "322:\n\t" \
        "movl %%eax, 0x5c(%%ebp)\n\t" \
        "movl %%ecx, %%eax\n\t" \
        "imull 0x58(%%ebp), %%eax\n\t" \
        "addl %%eax, %%esi\n\t" \
        "movl %%ecx, %%eax\n\t" \
        "imull 0x54(%%ebp), %%eax\n\t" \
        "addl %%eax, %%edi\n\t" \
        "movl 0x5c(%%ebp), %%eax\n\t" \
        "jmp 35b\n\t" \
        "329:\n\t" \
        "movl %%ecx, %%eax\n\t" \
        "imull 0x58(%%ebp), %%eax\n\t" \
        "addl %%eax, %%esi\n\t" \
        "movl %%ecx, %%eax\n\t" \
        "imull 0x54(%%ebp), %%eax\n\t" \
        "addl %%eax, %%edi\n\t" \
        "jmp 2f\n\t" \
        "2:\n\t" \
        "movl 0x1c(%%ebp), %%eax\n\t" \
        "addl $8, %%eax\n\t" \
        "cmpl %%eax, %%edx\n\t" \
        "jae 0b\n\t" \
        "movl %%ebx, %%eax\n\t" \
        "sarl $6, %%eax\n\t" \
        "cmpl (%%edx), %%eax\n\t" \
        "jae 0b\n\t" \
        "movl %%eax, (%%edx)\n\t" \
        LOAD_TEX("%%mm0") \
        COMB1 \
        "movl 0x18(%%ebp), %%ecx\n\t" \
        "addl %%edx, %%ecx\n\t" \
        STORE1 \
        "jmp 0b\n\t" \
        "9:\n\t" \
        "popl %%ebx\n\t" \
        "popl %%ebp\n\t" \
        : "+a"(args) \
        : \
        : "ecx", "edx", "esi", "edi", "cc", "memory"); \
}

#define MMX_STORE2_OPAQUE \
    "packuswb %%mm1, %%mm0\n\t" \
    "movq %%mm0, (%%ecx)\n\t"
#define MMX_STORE1_OPAQUE \
    "packuswb %%mm7, %%mm0\n\t" \
    "movd %%mm0, (%%ecx)\n\t"

#define MMX_STORE2_OPAQUE_NC \
    "punpckldq %%mm1, %%mm0\n\t" \
    "movq %%mm0, (%%ecx)\n\t"
#define MMX_STORE1_OPAQUE_NC \
    "movd %%mm0, (%%ecx)\n\t"

#define MMX_STORE2_ADD \
    "packuswb %%mm1, %%mm0\n\t" \
    "paddusb (%%ecx), %%mm0\n\t" \
    "movq %%mm0, (%%ecx)\n\t"
#define MMX_STORE1_ADD \
    "packuswb %%mm7, %%mm0\n\t" \
    "movd (%%ecx), %%mm2\n\t" \
    "paddusb %%mm2, %%mm0\n\t" \
    "movd %%mm0, (%%ecx)\n\t"

#define MMX_STORE2_ADD_NC \
    "punpckldq %%mm1, %%mm0\n\t" \
    "paddusb (%%ecx), %%mm0\n\t" \
    "movq %%mm0, (%%ecx)\n\t"
#define MMX_STORE1_ADD_NC \
    "movd (%%ecx), %%mm2\n\t" \
    "paddusb %%mm2, %%mm0\n\t" \
    "movd %%mm0, (%%ecx)\n\t"

#define MMX_LOAD_CONSTA "movq 0x38(%%ebp), %%mm4\n\t"
#define MMX_STORE2_CONSTA \
    "movq (%%ecx), %%mm2\n\t" \
    "movq %%mm2, %%mm3\n\t" \
    "punpcklbw %%mm7, %%mm2\n\t" \
    "punpckhbw %%mm7, %%mm3\n\t" \
    "pmullw %%mm4, %%mm2\n\t" \
    "pmullw %%mm4, %%mm3\n\t" \
    "paddw 0x40(%%ebp), %%mm2\n\t" \
    "paddw 0x40(%%ebp), %%mm3\n\t" \
    "psrlw $8, %%mm2\n\t" \
    "psrlw $8, %%mm3\n\t" \
    "paddw %%mm2, %%mm0\n\t" \
    "paddw %%mm3, %%mm1\n\t" \
    "packuswb %%mm1, %%mm0\n\t" \
    "movq %%mm0, (%%ecx)\n\t"
#define MMX_STORE1_CONSTA \
    "movd (%%ecx), %%mm2\n\t" \
    "punpcklbw %%mm7, %%mm2\n\t" \
    "pmullw %%mm4, %%mm2\n\t" \
    "paddw 0x40(%%ebp), %%mm2\n\t" \
    "psrlw $8, %%mm2\n\t" \
    "paddw %%mm2, %%mm0\n\t" \
    "packuswb %%mm7, %%mm0\n\t" \
    "movd %%mm0, (%%ecx)\n\t"

#define MMX_STORE2_BLEND7 \
    "movq (%%ecx), %%mm2\n\t" \
    "movq %%mm0, %%mm4\n\t" \
    "punpckhwd %%mm0, %%mm4\n\t" \
    "punpckhwd %%mm4, %%mm4\n\t" \
    "movq %%mm2, %%mm3\n\t" \
    "punpcklbw %%mm7, %%mm2\n\t" \
    "punpckhbw %%mm7, %%mm3\n\t" \
    "pmullw %%mm4, %%mm2\n\t" \
    "movq %%mm1, %%mm4\n\t" \
    "punpckhwd %%mm1, %%mm4\n\t" \
    "punpckhwd %%mm4, %%mm4\n\t" \
    "pmullw %%mm4, %%mm3\n\t" \
    "paddw 0x40(%%ebp), %%mm2\n\t" \
    "paddw 0x40(%%ebp), %%mm3\n\t" \
    "psrlw $8, %%mm2\n\t" \
    "psrlw $8, %%mm3\n\t" \
    "paddw %%mm2, %%mm0\n\t" \
    "paddw %%mm3, %%mm1\n\t" \
    "packuswb %%mm1, %%mm0\n\t" \
    "movq %%mm0, (%%ecx)\n\t"
#define MMX_STORE1_BLEND7 \
    "movq %%mm0, %%mm4\n\t" \
    "punpckhwd %%mm0, %%mm4\n\t" \
    "punpckhwd %%mm4, %%mm4\n\t" \
    "movd (%%ecx), %%mm2\n\t" \
    "punpcklbw %%mm7, %%mm2\n\t" \
    "pmullw %%mm4, %%mm2\n\t" \
    "paddw 0x40(%%ebp), %%mm2\n\t" \
    "psrlw $8, %%mm2\n\t" \
    "paddw %%mm2, %%mm0\n\t" \
    "packuswb %%mm7, %%mm0\n\t" \
    "movd %%mm0, (%%ecx)\n\t"

MMX_DEFINE_ASM_LEAF(mmx_asm_opaque_near_less,          MMX_ASM_LOAD_LINEAR, MMX_ASM_LOAD_LINEAR_ADV, "",              MMX_ASM_COMB2, MMX_ASM_COMB1, MMX_STORE2_OPAQUE,    MMX_STORE1_OPAQUE)
MMX_DEFINE_ASM_LEAF(mmx_asm_opaque_lin512_less,        MMX_ASM_LOAD_LIN512, MMX_ASM_LOAD_LIN512_ADV, "",              MMX_ASM_COMB2, MMX_ASM_COMB1, MMX_STORE2_OPAQUE,    MMX_STORE1_OPAQUE)
MMX_DEFINE_ASM_LEAF(mmx_asm_opaque_lin256_less,        MMX_ASM_LOAD_LIN256, MMX_ASM_LOAD_LIN256_ADV, "",              MMX_ASM_COMB2, MMX_ASM_COMB1, MMX_STORE2_OPAQUE,    MMX_STORE1_OPAQUE)
MMX_DEFINE_ASM_LEAF(mmx_asm_opaque_lin128_less,        MMX_ASM_LOAD_LIN128, MMX_ASM_LOAD_LIN128_ADV, "",              MMX_ASM_COMB2, MMX_ASM_COMB1, MMX_STORE2_OPAQUE,    MMX_STORE1_OPAQUE)
MMX_DEFINE_ASM_LEAF(mmx_asm_opaque_lin64_less,         MMX_ASM_LOAD_LIN64,  MMX_ASM_LOAD_LIN64_ADV,  "",              MMX_ASM_COMB2, MMX_ASM_COMB1, MMX_STORE2_OPAQUE,    MMX_STORE1_OPAQUE)
MMX_DEFINE_ASM_LEAF(mmx_asm_opaque_lin512_nc_less,     MMX_ASM_LOAD_LIN512, MMX_ASM_LOAD_LIN512_ADV, "",              "",            "",            MMX_STORE2_OPAQUE_NC, MMX_STORE1_OPAQUE_NC)
MMX_DEFINE_ASM_LEAF(mmx_asm_opaque_lin256_nc_less,     MMX_ASM_LOAD_LIN256, MMX_ASM_LOAD_LIN256_ADV, "",              "",            "",            MMX_STORE2_OPAQUE_NC, MMX_STORE1_OPAQUE_NC)
MMX_DEFINE_ASM_LEAF(mmx_asm_opaque_lin128_nc_less,     MMX_ASM_LOAD_LIN128, MMX_ASM_LOAD_LIN128_ADV, "",              "",            "",            MMX_STORE2_OPAQUE_NC, MMX_STORE1_OPAQUE_NC)
MMX_DEFINE_ASM_LEAF(mmx_asm_opaque_lin64_nc_less,      MMX_ASM_LOAD_LIN64,  MMX_ASM_LOAD_LIN64_ADV,  "",              "",            "",            MMX_STORE2_OPAQUE_NC, MMX_STORE1_OPAQUE_NC)
MMX_DEFINE_ASM_LEAF(mmx_asm_opaque_morton_less,        MMX_ASM_LOAD_MORTON, MMX_ASM_LOAD_MORTON_ADV, "",              MMX_ASM_COMB2, MMX_ASM_COMB1, MMX_STORE2_OPAQUE,    MMX_STORE1_OPAQUE)
MMX_DEFINE_ASM_LEAF(mmx_asm_blend7_add_near_less,      MMX_ASM_LOAD_LINEAR, MMX_ASM_LOAD_LINEAR_ADV, "",              MMX_ASM_COMB2, MMX_ASM_COMB1, MMX_STORE2_ADD,       MMX_STORE1_ADD)
MMX_DEFINE_ASM_LEAF_ADD_BL(mmx_asm_blend7_add_lin512_less,    MMX_ASM_LOAD_LIN512_EBX, MMX_ASM_LOAD_LIN512_EBX_ADV, MMX_ASM_COMB2_04,   MMX_ASM_COMB1_0)
MMX_DEFINE_ASM_LEAF_ADD_BL(mmx_asm_blend7_add_lin256_less,    MMX_ASM_LOAD_LIN256_EBX, MMX_ASM_LOAD_LIN256_EBX_ADV, MMX_ASM_COMB2_04,   MMX_ASM_COMB1_0)
MMX_DEFINE_ASM_LEAF_ADD_BL(mmx_asm_blend7_add_lin128_less,    MMX_ASM_LOAD_LIN128_EBX, MMX_ASM_LOAD_LIN128_EBX_ADV, MMX_ASM_COMB2_04,   MMX_ASM_COMB1_0)
MMX_DEFINE_ASM_LEAF_ADD_BL(mmx_asm_blend7_add_lin64_less,     MMX_ASM_LOAD_LIN64_EBX,  MMX_ASM_LOAD_LIN64_EBX_ADV,  MMX_ASM_COMB2_04,   MMX_ASM_COMB1_0)
MMX_DEFINE_ASM_LEAF_ADD_BL(mmx_asm_blend7_add_lin512_nc_less, MMX_ASM_LOAD_LIN512_EBX, MMX_ASM_LOAD_LIN512_EBX_ADV, MMX_ASM_NOCOMB2_04, MMX_ASM_NOCOMB1_0)
MMX_DEFINE_ASM_LEAF_ADD_BL(mmx_asm_blend7_add_lin256_nc_less, MMX_ASM_LOAD_LIN256_EBX, MMX_ASM_LOAD_LIN256_EBX_ADV, MMX_ASM_NOCOMB2_04, MMX_ASM_NOCOMB1_0)
MMX_DEFINE_ASM_LEAF_ADD_BL(mmx_asm_blend7_add_lin128_nc_less, MMX_ASM_LOAD_LIN128_EBX, MMX_ASM_LOAD_LIN128_EBX_ADV, MMX_ASM_NOCOMB2_04, MMX_ASM_NOCOMB1_0)
MMX_DEFINE_ASM_LEAF_ADD_BL(mmx_asm_blend7_add_lin64_nc_less,  MMX_ASM_LOAD_LIN64_EBX,  MMX_ASM_LOAD_LIN64_EBX_ADV,  MMX_ASM_NOCOMB2_04, MMX_ASM_NOCOMB1_0)
MMX_DEFINE_ASM_LEAF(mmx_asm_blend7_add_morton_less,    MMX_ASM_LOAD_MORTON, MMX_ASM_LOAD_MORTON_ADV, "",              MMX_ASM_COMB2, MMX_ASM_COMB1, MMX_STORE2_ADD,       MMX_STORE1_ADD)
MMX_DEFINE_ASM_LEAF(mmx_asm_blend7_near_less,          MMX_ASM_LOAD_LINEAR, MMX_ASM_LOAD_LINEAR_ADV, "",              MMX_ASM_COMB2, MMX_ASM_COMB1, MMX_STORE2_BLEND7,    MMX_STORE1_BLEND7)
MMX_DEFINE_ASM_LEAF(mmx_asm_blend7_morton_less,        MMX_ASM_LOAD_MORTON, MMX_ASM_LOAD_MORTON_ADV, "",              MMX_ASM_COMB2, MMX_ASM_COMB1, MMX_STORE2_BLEND7,    MMX_STORE1_BLEND7)
MMX_DEFINE_ASM_LEAF(mmx_asm_blend7_constA_near_less,   MMX_ASM_LOAD_LINEAR, MMX_ASM_LOAD_LINEAR_ADV, MMX_LOAD_CONSTA, MMX_ASM_COMB2, MMX_ASM_COMB1, MMX_STORE2_CONSTA,    MMX_STORE1_CONSTA)
MMX_DEFINE_ASM_LEAF(mmx_asm_blend7_constA_morton_less, MMX_ASM_LOAD_MORTON, MMX_ASM_LOAD_MORTON_ADV, MMX_LOAD_CONSTA, MMX_ASM_COMB2, MMX_ASM_COMB1, MMX_STORE2_CONSTA,    MMX_STORE1_CONSTA)

static __inline __attribute__((always_inline)) mmx_asm_fn_t mmx_pick_asm_leaf(
    uint8_t blendMode, int useMorton)
{
    if (blendMode == 7u) return useMorton ? mmx_asm_blend7_morton_less        : mmx_asm_blend7_near_less;
    if (blendMode == 9u) return useMorton ? mmx_asm_blend7_constA_morton_less : mmx_asm_blend7_constA_near_less;
    if (blendMode == 8u) return useMorton ? mmx_asm_blend7_add_morton_less    : mmx_asm_blend7_add_near_less;
    return useMorton ? mmx_asm_opaque_morton_less : mmx_asm_opaque_near_less;
}

static __inline __attribute__((always_inline)) mmx_asm_fn_t mmx_pick_asm_leaf_ex(
    uint8_t blendMode, int useMorton, uint32_t wMask, uint32_t hMask,
    int identComb, int zNonNeg, uint8_t *outUvShift)
{
    if (!useMorton && (blendMode == 0u || blendMode == 6u || blendMode == 8u) && wMask == hMask) {
        if (blendMode == 8u && !zNonNeg) {
            *outUvShift = 0u;
            return mmx_asm_blend7_add_near_less;
        }
        if (wMask == 511u) {
            *outUvShift = 7u;
            if (identComb) return (blendMode == 8u) ? mmx_asm_blend7_add_lin512_nc_less : mmx_asm_opaque_lin512_nc_less;
            return (blendMode == 8u) ? mmx_asm_blend7_add_lin512_less : mmx_asm_opaque_lin512_less;
        }
        if (wMask == 255u) {
            *outUvShift = 8u;
            if (identComb) return (blendMode == 8u) ? mmx_asm_blend7_add_lin256_nc_less : mmx_asm_opaque_lin256_nc_less;
            return (blendMode == 8u) ? mmx_asm_blend7_add_lin256_less : mmx_asm_opaque_lin256_less;
        }
        if (wMask == 127u) {
            *outUvShift = 9u;
            if (identComb) return (blendMode == 8u) ? mmx_asm_blend7_add_lin128_nc_less : mmx_asm_opaque_lin128_nc_less;
            return (blendMode == 8u) ? mmx_asm_blend7_add_lin128_less : mmx_asm_opaque_lin128_less;
        }
        if (wMask == 63u) {
            *outUvShift = 10u;
            if (identComb) return (blendMode == 8u) ? mmx_asm_blend7_add_lin64_nc_less : mmx_asm_opaque_lin64_nc_less;
            return (blendMode == 8u) ? mmx_asm_blend7_add_lin64_less : mmx_asm_opaque_lin64_less;
        }
    }
    *outUvShift = 0u;
    return mmx_pick_asm_leaf(blendMode, useMorton);
}

#undef MMX_STORE1_BLEND7
#undef MMX_STORE2_BLEND7
#undef MMX_STORE1_CONSTA
#undef MMX_STORE2_CONSTA
#undef MMX_LOAD_CONSTA
#undef MMX_STORE1_ADD_NC
#undef MMX_STORE2_ADD_NC
#undef MMX_STORE1_ADD
#undef MMX_STORE2_ADD
#undef MMX_STORE1_OPAQUE_NC
#undef MMX_STORE2_OPAQUE_NC
#undef MMX_STORE1_OPAQUE
#undef MMX_STORE2_OPAQUE
#undef MMX_DEFINE_ASM_LEAF_ADD_BL
#undef MMX_ASM_NOCOMB1_0
#undef MMX_ASM_NOCOMB2_04
#undef MMX_ASM_COMB1_0
#undef MMX_ASM_COMB2_04
#undef MMX_ASM_LOAD_LIN64_EBX_ADV
#undef MMX_ASM_LOAD_LIN64_EBX
#undef MMX_ASM_LOAD_LIN128_EBX_ADV
#undef MMX_ASM_LOAD_LIN128_EBX
#undef MMX_ASM_LOAD_LIN256_EBX_ADV
#undef MMX_ASM_LOAD_LIN256_EBX
#undef MMX_ASM_LOAD_LIN512_EBX_ADV
#undef MMX_ASM_LOAD_LIN512_EBX
#undef MMX_DEFINE_ASM_LEAF
#undef MMX_ASM_LOAD_MORTON_ADV
#undef MMX_ASM_LOAD_MORTON
#undef MMX_ASM_LOAD_LIN64_ADV
#undef MMX_ASM_LOAD_LIN64
#undef MMX_ASM_LOAD_LIN128_ADV
#undef MMX_ASM_LOAD_LIN128
#undef MMX_ASM_LOAD_LIN256_ADV
#undef MMX_ASM_LOAD_LIN256
#undef MMX_ASM_LOAD_LIN512_ADV
#undef MMX_ASM_LOAD_LIN512
#undef MMX_ASM_LOAD_LINEAR_ADV
#undef MMX_ASM_LOAD_LINEAR
#undef MMX_ASM_COMB1
#undef MMX_ASM_COMB2

#else /* !__i386__ (portable C fallback for 64-bit host tests & static analyzer) */

#define MMX_LEAF_FLAT_NEAR_C(NAME, SAMPLE_EXPR, PIX_OP) \
static __attribute__((noinline)) void NAME( \
    const IGFXGL_MMX_FAST_CTX *fc, \
    uint32_t *cDst, uint32_t *zDst, int len, \
    int32_t z6, uint32_t u16, uint32_t v16) \
{ \
    const uint32_t *texPx = fc->texPx; \
    const uint32_t *mortonPx = fc->mortonPx; \
    uint32_t wMask = fc->wMask, hMask = fc->hMask; \
    uint8_t wShift = fc->wShift; \
    int32_t dz6 = fc->dz6; \
    uint32_t du16 = fc->du16, dv16 = fc->dv16; \
    __m64 zero = _mm_setzero_si64(); \
    __m64 c255 = g_mmx255.m; \
    __m64 cmul = fc->cmul.m; \
    __m64 cadd = fc->cadd.m; \
    __m64 constAW = fc->constAlphaW.m; \
    (void)texPx; (void)mortonPx; (void)wShift; (void)c255; (void)constAW; \
    for (; len > 0; len--, cDst++, zDst++, z6 += dz6, u16 += du16, v16 += dv16) { \
        uint32_t zu = (uint32_t)(z6 >> 6); \
        if (zu < *zDst) { \
            __m64 _t = (SAMPLE_EXPR); \
            _t = gl_mmx_apply_comb(_t, cmul, cadd); \
            *zDst = zu; \
            *cDst = (PIX_OP(_t, *cDst, zero, c255, constAW)); \
        } \
    } \
}

#define MMX_OP5_OPAQUE(S, D, Z, C, W) ((void)(D), (void)(C), (void)(W), gl_mmx_pack_u32((S), (Z)))
#define MMX_OP5_BLEND7(S, D, Z, C, W) ((void)(W), gl_mmx_blend7((S), (D), (Z), (C)))
#define MMX_OP5_ADD(S, D, Z, C, W)    ((void)(W), gl_mmx_blend3((S), (D), (Z), (C)))
#define MMX_OP5_CONSTA(S, D, Z, C, W) gl_mmx_blend9((S), (D), (Z), (C), (W))

MMX_LEAF_FLAT_NEAR_C(mmx_c_opaque_near_less,          gl_mmx_sample_nearest(texPx, u16, v16, wMask, hMask, wShift, zero), MMX_OP5_OPAQUE)
MMX_LEAF_FLAT_NEAR_C(mmx_c_opaque_morton_less,        gl_mmx_sample_morton(mortonPx, u16, v16, wMask, hMask, zero),        MMX_OP5_OPAQUE)
MMX_LEAF_FLAT_NEAR_C(mmx_c_blend7_near_less,          gl_mmx_sample_nearest(texPx, u16, v16, wMask, hMask, wShift, zero), MMX_OP5_BLEND7)
MMX_LEAF_FLAT_NEAR_C(mmx_c_blend7_morton_less,        gl_mmx_sample_morton(mortonPx, u16, v16, wMask, hMask, zero),        MMX_OP5_BLEND7)
MMX_LEAF_FLAT_NEAR_C(mmx_c_blend7_constA_near_less,   gl_mmx_sample_nearest(texPx, u16, v16, wMask, hMask, wShift, zero), MMX_OP5_CONSTA)
MMX_LEAF_FLAT_NEAR_C(mmx_c_blend7_constA_morton_less, gl_mmx_sample_morton(mortonPx, u16, v16, wMask, hMask, zero),        MMX_OP5_CONSTA)
MMX_LEAF_FLAT_NEAR_C(mmx_c_blend7_add_near_less,      gl_mmx_sample_nearest(texPx, u16, v16, wMask, hMask, wShift, zero), MMX_OP5_ADD)
MMX_LEAF_FLAT_NEAR_C(mmx_c_blend7_add_morton_less,    gl_mmx_sample_morton(mortonPx, u16, v16, wMask, hMask, zero),        MMX_OP5_ADD)

#undef MMX_OP5_CONSTA
#undef MMX_OP5_ADD
#undef MMX_OP5_BLEND7
#undef MMX_OP5_OPAQUE
#undef MMX_LEAF_FLAT_NEAR_C

#endif /* __i386__ */

#define MMX_LEAF_FLAT_LESS(NAME, SAMPLE_EXPR, PIX_OP) \
static __attribute__((noinline, cold)) void NAME( \
    const IGFXGL_MMX_FAST_CTX *fc, \
    uint32_t *cDst, uint32_t *zDst, int len, \
    int32_t z6, uint32_t u16, uint32_t v16) \
{ \
    const uint32_t *texPx = fc->texPx; \
    const uint32_t *wrapPx = fc->wrapPx; \
    uint32_t wrapStride = fc->wrapStride; \
    uint32_t wMask = fc->wMask, hMask = fc->hMask; \
    uint8_t wShift = fc->wShift; \
    int32_t dz6 = fc->dz6; \
    uint32_t du16 = fc->du16, dv16 = fc->dv16; \
    __m64 zero = _mm_setzero_si64(); \
    __m64 c255 = g_mmx255.m; \
    __m64 cmul = fc->cmul.m; \
    __m64 cadd = fc->cadd.m; \
    __m64 constAW = fc->constAlphaW.m; \
    (void)texPx; (void)wrapPx; (void)wrapStride; (void)c255; (void)constAW; \
    for (; len > 0; len--, cDst++, zDst++, z6 += dz6, u16 += du16, v16 += dv16) { \
        uint32_t zu = (uint32_t)(z6 >> 6); \
        if (zu < *zDst) { \
            __m64 _t = (SAMPLE_EXPR); \
            _t = gl_mmx_apply_comb(_t, cmul, cadd); \
            *zDst = zu; \
            *cDst = (PIX_OP(_t, *cDst, zero, c255, constAW)); \
        } \
    } \
}

#define MMX_OP_OPAQUE(SRC, DST, ZERO, C255) ((void)(DST), (void)(C255), gl_mmx_pack_u32((SRC), (ZERO)))
#define MMX_OPB_OPAQUE(S, D, Z, C, W) ((void)(D), (void)(C), (void)(W), gl_mmx_pack_u32((S), (Z)))
#define MMX_OPB_BLEND7(S, D, Z, C, W) ((void)(W), gl_mmx_blend7((S), (D), (Z), (C)))
#define MMX_OPB_ADD(S, D, Z, C, W)    ((void)(W), gl_mmx_blend3((S), (D), (Z), (C)))
#define MMX_OPB_CONSTA(S, D, Z, C, W) gl_mmx_blend9((S), (D), (Z), (C), (W))

MMX_LEAF_FLAT_LESS(mmx_span_flat_blend7_wrap_less,
    gl_mmx_bilerp_wrap(wrapPx, wrapStride, u16, v16, wMask, hMask, wShift, zero), MMX_OPB_BLEND7)
MMX_LEAF_FLAT_LESS(mmx_span_flat_blend7_bilerp_less,
    gl_mmx_bilerp_pow2_fast(texPx, u16, v16, wMask, hMask, wShift, zero), MMX_OPB_BLEND7)
MMX_LEAF_FLAT_LESS(mmx_span_flat_blend7_constA_bilerp_less,
    gl_mmx_bilerp_pow2_fast(texPx, u16, v16, wMask, hMask, wShift, zero), MMX_OPB_CONSTA)
MMX_LEAF_FLAT_LESS(mmx_span_flat_blend7_add_bilerp_less,
    gl_mmx_bilerp_pow2_fast(texPx, u16, v16, wMask, hMask, wShift, zero), MMX_OPB_ADD)

MMX_LEAF_FLAT_LESS(mmx_span_flat_opaque_wrap_less,
    gl_mmx_bilerp_wrap(wrapPx, wrapStride, u16, v16, wMask, hMask, wShift, zero), MMX_OPB_OPAQUE)
MMX_LEAF_FLAT_LESS(mmx_span_flat_opaque_bilerp_less,
    gl_mmx_bilerp_pow2_fast(texPx, u16, v16, wMask, hMask, wShift, zero), MMX_OPB_OPAQUE)

#undef MMX_OPB_CONSTA
#undef MMX_OPB_ADD
#undef MMX_OPB_BLEND7
#undef MMX_OPB_OPAQUE
#undef MMX_LEAF_FLAT_LESS

static __inline __attribute__((always_inline)) __m64 gl_mmx_sample_flat(
    const IGFXGL_MMX_FAST_CTX *fc, uint32_t u16, uint32_t v16, int linear, __m64 zero)
{
    if (linear) {
        return fc->wrapPx
            ? gl_mmx_bilerp_wrap(fc->wrapPx, fc->wrapStride, u16, v16, fc->wMask, fc->hMask, fc->wShift, zero)
            : gl_mmx_bilerp_pow2_fast(fc->texPx, u16, v16, fc->wMask, fc->hMask, fc->wShift, zero);
    }
    return fc->mortonPx
        ? gl_mmx_sample_morton(fc->mortonPx, u16, v16, fc->wMask, fc->hMask, zero)
        : gl_mmx_sample_nearest(fc->texPx, u16, v16, fc->wMask, fc->hMask, fc->wShift, zero);
}

static __inline __attribute__((always_inline)) uint32_t gl_mmx_pix_out(
    uint8_t blendMode, __m64 t, uint32_t dstPx, __m64 zero, __m64 c255, __m64 constAW)
{
    if (blendMode == 7u) return gl_mmx_blend7(t, dstPx, zero, c255);
    if (blendMode == 9u) return gl_mmx_blend9(t, dstPx, zero, c255, constAW);
    if (blendMode == 8u) return gl_mmx_blend3(t, dstPx, zero, c255);
    if (blendMode == 1u) return gl_mmx_blend1(t, dstPx, zero, c255);
    return gl_mmx_pack_u32(t, zero);
}

static __attribute__((noinline, cold)) void mmx_span_flat_blend1_less(
    const IGFXGL_MMX_FAST_CTX *fc,
    uint32_t *cDst, uint32_t *zDst, int len,
    int32_t z6, uint32_t u16, uint32_t v16, int linear)
{
    int32_t dz6 = fc->dz6;
    uint32_t du16 = fc->du16, dv16 = fc->dv16;
    __m64 zero = _mm_setzero_si64();
    __m64 c255 = g_mmx255.m;
    __m64 cmul = fc->cmul.m;
    __m64 cadd = fc->cadd.m;
    for (; len > 0; len--, cDst++, zDst++, z6 += dz6, u16 += du16, v16 += dv16) {
        uint32_t zu = (uint32_t)(z6 >> 6);
        if (zu < *zDst) {
            __m64 _t = gl_mmx_sample_flat(fc, u16, v16, linear, zero);
            _t = gl_mmx_apply_comb(_t, cmul, cadd);
            *zDst = zu;
            *cDst = gl_mmx_blend1(_t, *cDst, zero, c255);
        }
    }
}

static __attribute__((noinline, cold)) void mmx_span_flat_lequal(
    const IGFXGL_MMX_FAST_CTX *fc,
    uint32_t *cDst, uint32_t *zDst, int len,
    int32_t z6, uint32_t u16, uint32_t v16,
    int linear, uint8_t blendMode)
{
    int32_t dz6 = fc->dz6;
    uint32_t du16 = fc->du16, dv16 = fc->dv16;
    __m64 zero = _mm_setzero_si64();
    __m64 c255 = g_mmx255.m;
    __m64 cmul = fc->cmul.m;
    __m64 cadd = fc->cadd.m;
    __m64 constAW = fc->constAlphaW.m;
    for (; len > 0; len--, cDst++, zDst++, z6 += dz6, u16 += du16, v16 += dv16) {
        uint32_t zu = (uint32_t)(z6 >> 6);
        if (zu <= *zDst) {
            __m64 _t = gl_mmx_sample_flat(fc, u16, v16, linear, zero);
            _t = gl_mmx_apply_comb(_t, cmul, cadd);
            *zDst = zu;
            *cDst = gl_mmx_pix_out(blendMode, _t, *cDst, zero, c255, constAW);
        }
    }
}

static __attribute__((noinline, cold)) void mmx_span_gouraud_z2(
    const IGFXGL_MMX_FAST_CTX *fc,
    uint32_t *cDst, uint32_t *zDst, int len,
    int32_t z6, uint32_t u16, uint32_t v16,
    int32_t b16, int32_t g16, int32_t r16, int32_t a16,
    __m64 mm_dcol,
    int32_t fg16, int32_t dfg16, uint32_t fogCol32,
    uint8_t fogMode, int linear, int isLess, uint8_t blendMode)
{
    int32_t dz6 = fc->dz6;
    uint32_t du16 = fc->du16, dv16 = fc->dv16;
    __m64 zero = _mm_setzero_si64();
    __m64 c255 = g_mmx255.m;
    __m64 cmul = fc->cmul.m;
    __m64 cadd = fc->cadd.m;
    __m64 constAW = fc->constAlphaW.m;
    __m64 mm_col = gl_mmx_pack_col7(b16, g16, r16, a16);

    /* Fast hoisted path: GL_LESS + nearest + non-varying fog */
    if (isLess && !linear && fogMode <= 1u) {
        const uint32_t *texPx = fc->texPx;
        const uint32_t *mortonPx = fc->mortonPx;
        uint32_t wMask = fc->wMask, hMask = fc->hMask;
        uint8_t wShift = fc->wShift;
        int hasConstFog = (fogMode == 1u);
        #define G_FAST_LOOP(BM_EXPR) do { \
            for (; len > 0; len--, cDst++, zDst++, z6 += dz6, u16 += du16, v16 += dv16, \
                 mm_col = _mm_adds_pi16(mm_col, mm_dcol)) { \
                uint32_t zu = (uint32_t)(z6 >> 6); \
                if (zu < *zDst) { \
                    __m64 _t = mortonPx \
                        ? gl_mmx_sample_morton(mortonPx, u16, v16, wMask, hMask, zero) \
                        : gl_mmx_sample_nearest(texPx, u16, v16, wMask, hMask, wShift, zero); \
                    __m64 _vc = _mm_unpacklo_pi8(_mm_packs_pu16(_mm_srai_pi16(mm_col, 7), zero), zero); \
                    _t = gl_mmx_div255_fast(_mm_mullo_pi16(_t, _vc), c255); \
                    if (hasConstFog) _t = gl_mmx_apply_comb(_t, cmul, cadd); \
                    *zDst = zu; \
                    *cDst = (BM_EXPR); \
                } \
            } \
        } while (0)
        if (blendMode == 9u) {
            G_FAST_LOOP(gl_mmx_blend9(_t, *cDst, zero, c255, constAW));
        } else if (blendMode == 8u) {
            G_FAST_LOOP(gl_mmx_blend3(_t, *cDst, zero, c255));
        } else if (blendMode == 7u) {
            G_FAST_LOOP(gl_mmx_blend7(_t, *cDst, zero, c255));
        } else if (blendMode == 1u) {
            G_FAST_LOOP(gl_mmx_blend1(_t, *cDst, zero, c255));
        } else {
            G_FAST_LOOP(gl_mmx_pack_u32(_t, zero));
        }
        #undef G_FAST_LOOP
        return;
    }

    {
        __m64 fogCol16 = (fogMode == 2u)
            ? _mm_unpacklo_pi8(_mm_cvtsi32_si64((int)fogCol32), zero)
            : zero;
        for (; len > 0; len--, cDst++, zDst++, z6 += dz6, u16 += du16, v16 += dv16,
             mm_col = _mm_adds_pi16(mm_col, mm_dcol), fg16 += dfg16) {
            uint32_t zu = (uint32_t)(z6 >> 6);
            if (isLess ? (zu < *zDst) : (zu <= *zDst)) {
                __m64 _t = gl_mmx_sample_flat(fc, u16, v16, linear, zero);
                __m64 _vc = _mm_unpacklo_pi8(_mm_packs_pu16(_mm_srai_pi16(mm_col, 7), zero), zero);
                _t = gl_mmx_div255_fast(_mm_mullo_pi16(_t, _vc), c255);
                if (fogMode == 1u) {
                    _t = gl_mmx_apply_comb(_t, cmul, cadd);
                } else if (fogMode == 2u) {
                    _t = gl_mmx_fog_var(_t, fogCol16, fg16);
                }
                *zDst = zu;
                *cDst = gl_mmx_pix_out(blendMode, _t, *cDst, zero, c255, constAW);
            }
        }
    }
}

static __inline __attribute__((always_inline)) void mmx_dispatch_flat_z2(
    const IGFXGL_MMX_FAST_CTX *fc,
    uint32_t *cDst, uint32_t *zDst, int len,
    int32_t z6, uint32_t u16, uint32_t v16,
    int linear, int isLess, uint8_t blendMode)
{
    if (isLess) {
        if (!linear) {
#if defined(__i386__)
            if (blendMode == 1u) {
                mmx_span_flat_blend1_less(fc, cDst, zDst, len, z6, u16, v16, 0);
            } else {
                IGFXGL_MMX_ASM_ROW row;
                IGFXGL_MMX_ASM_ARGS a __attribute__((aligned(8)));
                uint8_t uvShift = 0u;
                const uint32_t *bp = fc->mortonPx ? fc->mortonPx : fc->texPx;
                uint64_t ex = (blendMode == 9u) ? fc->constAlphaW.u64 : g_mmx255.u;
                mmx_asm_fn_t leafFn = mmx_pick_asm_leaf_ex(
                    blendMode, fc->mortonPx != NULL, fc->wMask, fc->hMask, 0, 0, &uvShift);
                mmx_fill_asm_base(&a, fc, bp, (uint32_t)((uintptr_t)cDst - (uintptr_t)zDst), ex);
                a.du16 <<= uvShift;
                a.dv16 <<= uvShift;
                a.du16_2 = a.du16 << 1;
                a.dv16_2 = a.dv16 << 1;
                row.zDst = zDst;
                row.zEnd = zDst + len;
                row.z6   = z6;
                row.v16  = v16 << uvShift;
                row.u16  = u16 << uvShift;
                a.rowCur = (const uint8_t *)&row;
                a.rowEnd = (const uint8_t *)(&row + 1);
                leafFn(&a);
            }
#else
            if (blendMode == 7u) {
                if (fc->mortonPx) mmx_c_blend7_morton_less(fc, cDst, zDst, len, z6, u16, v16);
                else              mmx_c_blend7_near_less(fc, cDst, zDst, len, z6, u16, v16);
            } else if (blendMode == 9u) {
                if (fc->mortonPx) mmx_c_blend7_constA_morton_less(fc, cDst, zDst, len, z6, u16, v16);
                else              mmx_c_blend7_constA_near_less(fc, cDst, zDst, len, z6, u16, v16);
            } else if (blendMode == 8u) {
                if (fc->mortonPx) mmx_c_blend7_add_morton_less(fc, cDst, zDst, len, z6, u16, v16);
                else              mmx_c_blend7_add_near_less(fc, cDst, zDst, len, z6, u16, v16);
            } else if (blendMode == 1u) {
                mmx_span_flat_blend1_less(fc, cDst, zDst, len, z6, u16, v16, 0);
            } else {
                if (fc->mortonPx) mmx_c_opaque_morton_less(fc, cDst, zDst, len, z6, u16, v16);
                else              mmx_c_opaque_near_less(fc, cDst, zDst, len, z6, u16, v16);
            }
#endif
        } else if (blendMode == 7u) {
            if (fc->wrapPx) mmx_span_flat_blend7_wrap_less(fc, cDst, zDst, len, z6, u16, v16);
            else            mmx_span_flat_blend7_bilerp_less(fc, cDst, zDst, len, z6, u16, v16);
        } else if (blendMode == 9u) {
            mmx_span_flat_blend7_constA_bilerp_less(fc, cDst, zDst, len, z6, u16, v16);
        } else if (blendMode == 8u) {
            mmx_span_flat_blend7_add_bilerp_less(fc, cDst, zDst, len, z6, u16, v16);
        } else if (blendMode == 1u) {
            mmx_span_flat_blend1_less(fc, cDst, zDst, len, z6, u16, v16, 1);
        } else {
            if (fc->wrapPx) mmx_span_flat_opaque_wrap_less(fc, cDst, zDst, len, z6, u16, v16);
            else            mmx_span_flat_opaque_bilerp_less(fc, cDst, zDst, len, z6, u16, v16);
        }
    } else {
        mmx_span_flat_lequal(fc, cDst, zDst, len, z6, u16, v16, linear, blendMode);
    }
}

static __attribute__((noinline)) void mmx_span_flat_vfog(
    const IGFXGL_MMX_FAST_CTX *fc,
    uint8_t colMode, uint32_t fogCol32, int32_t fg16, int32_t dfg16,
    uint32_t *cDst, uint32_t *zDst, int len,
    int32_t z6, uint32_t u16, uint32_t v16,
    int linear, int isLess, uint8_t blendMode)
{
    int32_t dz6 = fc->dz6;
    uint32_t du16 = fc->du16, dv16 = fc->dv16;
    __m64 zero = _mm_setzero_si64();
    __m64 c255 = g_mmx255.m;
    __m64 cmul = fc->cmul.m;
    __m64 cadd = fc->cadd.m;
    __m64 constAW = fc->constAlphaW.m;
    __m64 fogCol16 = _mm_unpacklo_pi8(_mm_cvtsi32_si64((int)fogCol32), zero);
    if (isLess && !linear && !fc->mortonPx && colMode == 1u &&
        (blendMode == 8u || blendMode == 0u || blendMode == 6u)) {
        const uint32_t *texPx = fc->texPx;
        uint32_t wMask = fc->wMask, hMask = fc->hMask;
        uint8_t wShift = fc->wShift;
        if (fogCol32 == 0u) {
            if (blendMode == 8u) {
                for (; len > 0; len--, cDst++, zDst++, z6 += dz6, u16 += du16, v16 += dv16, fg16 += dfg16) {
                    uint32_t zu = (uint32_t)(z6 >> 6);
                    if (zu < *zDst) {
                        int32_t fgi = fg16 >> 16;
                        uint32_t idx = (((v16 >> 16) & hMask) << wShift) | ((u16 >> 16) & wMask);
                        __m64 t = _mm_unpacklo_pi8(_mm_cvtsi32_si64((int)texPx[idx]), zero);
                        if (fgi < 0) fgi = 0; else if (fgi > 255) fgi = 255;
                        t = gl_mmx_apply_comb(t, cmul, cadd);
                        t = _mm_srli_pi16(_mm_mullo_pi16(t, g_mmxFogW[fgi].m), 8);
                        *zDst = zu;
                        *cDst = (uint32_t)_mm_cvtsi64_si32(
                            _mm_adds_pu8(_mm_packs_pu16(t, zero), _mm_cvtsi32_si64((int)*cDst)));
                    }
                }
            } else {
                for (; len > 0; len--, cDst++, zDst++, z6 += dz6, u16 += du16, v16 += dv16, fg16 += dfg16) {
                    uint32_t zu = (uint32_t)(z6 >> 6);
                    if (zu < *zDst) {
                        int32_t fgi = fg16 >> 16;
                        uint32_t idx = (((v16 >> 16) & hMask) << wShift) | ((u16 >> 16) & wMask);
                        __m64 t = _mm_unpacklo_pi8(_mm_cvtsi32_si64((int)texPx[idx]), zero);
                        if (fgi < 0) fgi = 0; else if (fgi > 255) fgi = 255;
                        t = gl_mmx_apply_comb(t, cmul, cadd);
                        t = _mm_srli_pi16(_mm_mullo_pi16(t, g_mmxFogW[fgi].m), 8);
                        *zDst = zu;
                        *cDst = (uint32_t)_mm_cvtsi64_si32(_mm_packs_pu16(t, zero));
                    }
                }
            }
        } else {
            if (blendMode == 8u) {
                for (; len > 0; len--, cDst++, zDst++, z6 += dz6, u16 += du16, v16 += dv16, fg16 += dfg16) {
                    uint32_t zu = (uint32_t)(z6 >> 6);
                    if (zu < *zDst) {
                        uint32_t idx = (((v16 >> 16) & hMask) << wShift) | ((u16 >> 16) & wMask);
                        __m64 t = _mm_unpacklo_pi8(_mm_cvtsi32_si64((int)texPx[idx]), zero);
                        t = gl_mmx_apply_comb(t, cmul, cadd);
                        t = gl_mmx_fog_var(t, fogCol16, fg16);
                        *zDst = zu;
                        *cDst = (uint32_t)_mm_cvtsi64_si32(
                            _mm_adds_pu8(_mm_packs_pu16(t, zero), _mm_cvtsi32_si64((int)*cDst)));
                    }
                }
            } else {
                for (; len > 0; len--, cDst++, zDst++, z6 += dz6, u16 += du16, v16 += dv16, fg16 += dfg16) {
                    uint32_t zu = (uint32_t)(z6 >> 6);
                    if (zu < *zDst) {
                        uint32_t idx = (((v16 >> 16) & hMask) << wShift) | ((u16 >> 16) & wMask);
                        __m64 t = _mm_unpacklo_pi8(_mm_cvtsi32_si64((int)texPx[idx]), zero);
                        t = gl_mmx_apply_comb(t, cmul, cadd);
                        t = gl_mmx_fog_var(t, fogCol16, fg16);
                        *zDst = zu;
                        *cDst = (uint32_t)_mm_cvtsi64_si32(_mm_packs_pu16(t, zero));
                    }
                }
            }
        }
        return;
    }
    for (; len > 0; len--, cDst++, zDst++, z6 += dz6, u16 += du16, v16 += dv16, fg16 += dfg16) {
        uint32_t zu = (uint32_t)(z6 >> 6);
        if (isLess ? (zu < *zDst) : (zu <= *zDst)) {
            __m64 _t = gl_mmx_sample_flat(fc, u16, v16, linear, zero);
            if (colMode == 1u) {
                _t = gl_mmx_apply_comb(_t, cmul, cadd);
            }
            _t = gl_mmx_fog_var(_t, fogCol16, fg16);
            *zDst = zu;
            *cDst = gl_mmx_pix_out(blendMode, _t, *cDst, zero, c255, constAW);
        }
    }
}

static __attribute__((noinline, cold)) void mmx_dispatch_flat_z2_fog(
    IGFXGL_MMX_FAST_CTX *fc,
    const uint16_t baseMul[4], uint8_t colMode, uint32_t fogCol32,
    uint8_t fogMode, int32_t fg16, int32_t dfg16,
    uint32_t *cDst, uint32_t *zDst, int len,
    int32_t z6, uint32_t u16, uint32_t v16,
    int linear, int isLess, uint8_t blendMode)
{
    int32_t adfg;
    int64_t dfgSpan;
    if (fogMode != 2u) {
        mmx_dispatch_flat_z2(fc, cDst, zDst, len, z6, u16, v16, linear, isLess, blendMode);
        return;
    }
    adfg = (dfg16 < 0) ? -dfg16 : dfg16;
    dfgSpan = (int64_t)adfg * (int64_t)len;
    if (dfgSpan <= (int64_t)(2 << 16)) {
        IGFXGL_MMX_U16X4 savedMul = fc->cmul;
        IGFXGL_MMX_U16X4 savedAdd = fc->cadd;
        gl_mmx_fold_fog_mid_scalar(baseMul, fogCol32, fg16 + dfg16 * (len >> 1),
                                   &fc->cmul, &fc->cadd);
        mmx_dispatch_flat_z2(fc, cDst, zDst, len, z6, u16, v16, linear, isLess, blendMode);
        fc->cmul = savedMul;
        fc->cadd = savedAdd;
    } else if (adfg <= (2 << 16) / 16) {
        IGFXGL_MMX_U16X4 savedMul = fc->cmul;
        IGFXGL_MMX_U16X4 savedAdd = fc->cadd;
        int32_t maxChunk = (2 << 16) / adfg;
        int rem = len;
        while (rem > 0) {
            int clen = (rem > maxChunk) ? maxChunk : rem;
            gl_mmx_fold_fog_mid_scalar(baseMul, fogCol32, fg16 + dfg16 * (clen >> 1),
                                       &fc->cmul, &fc->cadd);
            mmx_dispatch_flat_z2(fc, cDst, zDst, clen, z6, u16, v16, linear, isLess, blendMode);
            cDst += clen;
            zDst += clen;
            z6 += clen * fc->dz6;
            u16 += (uint32_t)clen * fc->du16;
            v16 += (uint32_t)clen * fc->dv16;
            fg16 += clen * dfg16;
            rem -= clen;
        }
        fc->cmul = savedMul;
        fc->cadd = savedAdd;
    } else {
        mmx_span_flat_vfog(fc, colMode, fogCol32, fg16, dfg16,
                           cDst, zDst, len, z6, u16, v16, linear, isLess, blendMode);
    }
}

static __inline __attribute__((always_inline)) void mmx_fill_fast_ctx_tri(
    IGFXGL_MMX_FAST_CTX *fc, const IGFXGL_MMX_TRI *tri)
{
    fc->texPx = tri->texPx;
    fc->wrapPx = tri->wrapPx;
    fc->mortonPx = tri->mortonPx;
    fc->wrapStride = tri->wrapStride;
    fc->wMask = tri->wMask;
    fc->hMask = tri->hMask;
    fc->dz6 = tri->dz6Dx;
    fc->du16 = tri->du16Dx;
    fc->dv16 = tri->dv16Dx;
    fc->wShift = tri->wShift;
    fc->constAlpha = tri->constAlpha;
    fc->pad[0] = fc->pad[1] = 0u;
    fc->cmul.u[0] = tri->combMul[0]; fc->cmul.u[1] = tri->combMul[1];
    fc->cmul.u[2] = tri->combMul[2]; fc->cmul.u[3] = tri->combMul[3];
    fc->cadd.u[0] = tri->combAdd[0]; fc->cadd.u[1] = tri->combAdd[1];
    fc->cadd.u[2] = tri->combAdd[2]; fc->cadd.u[3] = tri->combAdd[3];
    fc->constAlphaW.m = gl_mmx_broadcast_alpha_w(tri->constAlpha);
}

/* ---- Whole-Triangle Affine Pure-Integer + MMX Entry Point --------------- */

static __attribute__((cold)) void igfxgl_tri_tex_affine_mmx_noemms(IGFXGL_MMX_TRI *tri)
{
    uint32_t *cRow = tri->cBase;
    uint32_t *zRow = tri->zBase;
    int32_t fbStride = tri->fbStride;
    int32_t nRows = tri->nRows;
    int32_t xRef = tri->xRef;
    int32_t z6Row = tri->z6Row, dz6Dy = tri->dz6Dy;
    uint32_t u16Row = tri->u16Row, du16Dy = tri->du16Dy;
    uint32_t v16Row = tri->v16Row, dv16Dy = tri->dv16Dy;
    int linear = (tri->linear != 0u);
    int isLess = (tri->isLess != 0u);
    uint8_t colMode = tri->colMode;
    uint8_t fogMode = tri->fogMode;
    uint8_t blendMode = tri->blendMode;
    IGFXGL_MMX_FAST_CTX fc;
    uint32_t zTotal = 0u;
    int32_t r;

#if defined(__i386__)
    if (colMode <= 1u && isLess && !linear && blendMode != 1u) {
        IGFXGL_MMX_ASM_ARGS a __attribute__((aligned(8)));
        uint8_t uvShift = 0u;
        const uint32_t *bp = tri->mortonPx ? tri->mortonPx : tri->texPx;
        uint64_t ex = (blendMode == 9u) ? (uint64_t)gl_mmx_broadcast_alpha_w(tri->constAlpha) : g_mmx255.u;
        mmx_asm_fn_t leafFn = mmx_pick_asm_leaf_ex(
            blendMode, tri->mortonPx != NULL, tri->wMask, tri->hMask, 0, 0, &uvShift);
        int32_t dz6Dx = tri->dz6Dx;
        uint32_t du16Dx = tri->du16Dx;
        uint32_t dv16Dx = tri->dv16Dx;
        mmx_fill_asm_base_tri(&a, tri, bp, (uint32_t)((uintptr_t)cRow - (uintptr_t)zRow), ex, uvShift);

        if (fogMode <= 1u) {
            IGFXGL_MMX_ASM_ROW rows[IGFXGL_MMX_TRI_MAX_ROWS];
            int nr = 0;
            for (r = 0; r < nRows; r++) {
                int32_t x0 = tri->xL[r];
                int32_t len = (int32_t)tri->xR[r] - x0;
                if (len > 0) {
                    int32_t dx = x0 - xRef;
                    rows[nr].zDst = zRow + x0;
                    rows[nr].zEnd = zRow + x0 + len;
                    rows[nr].z6   = z6Row + dx * dz6Dx;
                    rows[nr].v16  = (v16Row + (uint32_t)dx * dv16Dx) << uvShift;
                    rows[nr].u16  = (u16Row + (uint32_t)dx * du16Dx) << uvShift;
                    zTotal += (uint32_t)len;
                    nr++;
                }
                zRow += fbStride;
                z6Row += dz6Dy; u16Row += du16Dy; v16Row += dv16Dy;
            }
            if (nr > 0) {
                a.rowCur = (const uint8_t *)rows;
                a.rowEnd = (const uint8_t *)(rows + nr);
                a.rowStride = (uint32_t)sizeof(IGFXGL_MMX_ASM_ROW);
                leafFn(&a);
            }
            tri->outZTotal = zTotal;
            tri->outZReject = 0u;
            return;
        }

        /* fogMode == 2u: whole-triangle VROW batch (1 asm call per triangle) */
        {
            enum { VROW_CAP = IGFXGL_MMX_TRI_MAX_ROWS * 2 };
            IGFXGL_MMX_ASM_VROW vrows[VROW_CAP] __attribute__((aligned(8)));
            int nv = 0;
            int32_t fg16Row = tri->fg16Row;
            int32_t dfg16Dx = tri->dfg16Dx;
            int32_t adfg = (dfg16Dx < 0) ? -dfg16Dx : dfg16Dx;
            int rowFogAlwaysOk = (adfg <= 32);
            int32_t maxChunk = (adfg == 0) ? 0x7FFFFFFF
                             : ((adfg <= (2 << 16) / 16) ? ((2 << 16) / adfg) : 0);
            int fcReady = 0;
            a.rowStride = (uint32_t)sizeof(IGFXGL_MMX_ASM_VROW);
            for (r = 0; r < nRows; r++) {
                int32_t x0 = tri->xL[r];
                int32_t len = (int32_t)tri->xR[r] - x0;
                if (len > 0) {
                    int32_t dx = x0 - xRef;
                    int32_t fg16 = fg16Row + dx * dfg16Dx;
                    int32_t z6 = z6Row + dx * dz6Dx;
                    uint32_t u16 = u16Row + (uint32_t)dx * du16Dx;
                    uint32_t v16 = v16Row + (uint32_t)dx * dv16Dx;
                    uint32_t *zd = zRow + x0;
                    zTotal += (uint32_t)len;
                    if (rowFogAlwaysOk || (int64_t)adfg * (int64_t)len <= (int64_t)(2 << 16)) {
                        IGFXGL_MMX_U16X4 fm, fa;
                        if (nv >= VROW_CAP) {
                            a.rowCur = (const uint8_t *)vrows;
                            a.rowEnd = (const uint8_t *)(vrows + nv);
                            leafFn(&a);
                            nv = 0;
                        }
                        gl_mmx_fold_fog_mid_scalar(tri->combMul, tri->fogCol32,
                                                   fg16 + dfg16Dx * (len >> 1), &fm, &fa);
                        vrows[nv].zDst = zd;
                        vrows[nv].zEnd = zd + len;
                        vrows[nv].z6   = z6;
                        vrows[nv].v16  = v16 << uvShift;
                        vrows[nv].u16  = u16 << uvShift;
                        vrows[nv].padV = 0u;
                        vrows[nv].cmul = fm.u64;
                        vrows[nv].cadd = fa.u64;
                        nv++;
                    } else if (maxChunk >= 16) {
                        int rem = len;
                        while (rem > 0) {
                            int clen = (rem > maxChunk) ? maxChunk : rem;
                            IGFXGL_MMX_U16X4 fm, fa;
                            if (nv >= VROW_CAP) {
                                a.rowCur = (const uint8_t *)vrows;
                                a.rowEnd = (const uint8_t *)(vrows + nv);
                                leafFn(&a);
                                nv = 0;
                            }
                            gl_mmx_fold_fog_mid_scalar(tri->combMul, tri->fogCol32,
                                                       fg16 + dfg16Dx * (clen >> 1), &fm, &fa);
                            vrows[nv].zDst = zd;
                            vrows[nv].zEnd = zd + clen;
                            vrows[nv].z6   = z6;
                            vrows[nv].v16  = v16 << uvShift;
                            vrows[nv].u16  = u16 << uvShift;
                            vrows[nv].padV = 0u;
                            vrows[nv].cmul = fm.u64;
                            vrows[nv].cadd = fa.u64;
                            nv++;
                            zd += clen;
                            z6 += clen * dz6Dx;
                            u16 += (uint32_t)clen * du16Dx;
                            v16 += (uint32_t)clen * dv16Dx;
                            fg16 += clen * dfg16Dx;
                            rem -= clen;
                        }
                    } else {
                        if (nv > 0) {
                            a.rowCur = (const uint8_t *)vrows;
                            a.rowEnd = (const uint8_t *)(vrows + nv);
                            leafFn(&a);
                            nv = 0;
                        }
                        if (!fcReady) {
                            mmx_fill_fast_ctx_tri(&fc, tri);
                            fcReady = 1;
                        }
                        mmx_span_flat_vfog(&fc, colMode, tri->fogCol32, fg16, dfg16Dx,
                                           cRow + x0, zd, len, z6, u16, v16,
                                           0, 1, blendMode);
                    }
                }
                cRow += fbStride; zRow += fbStride;
                z6Row += dz6Dy; u16Row += du16Dy; v16Row += dv16Dy;
                fg16Row += tri->dfg16Dy;
            }
            if (nv > 0) {
                a.rowCur = (const uint8_t *)vrows;
                a.rowEnd = (const uint8_t *)(vrows + nv);
                leafFn(&a);
            }
            tri->outZTotal = zTotal;
            tri->outZReject = 0u;
            return;
        }
    }
#endif

    mmx_fill_fast_ctx_tri(&fc, tri);

    if (colMode <= 1u) {
        int32_t fg16Row = tri->fg16Row;
        for (r = 0; r < nRows; r++) {
            int32_t x0 = tri->xL[r];
            int32_t len = (int32_t)tri->xR[r] - x0;
            if (len > 0) {
                int32_t dx = x0 - xRef;
                zTotal += (uint32_t)len;
                mmx_dispatch_flat_z2_fog(
                    &fc, tri->combMul, colMode, tri->fogCol32, fogMode,
                    fg16Row + dx * tri->dfg16Dx, tri->dfg16Dx,
                    cRow + x0, zRow + x0, len,
                    z6Row + dx * fc.dz6,
                    u16Row + (uint32_t)dx * fc.du16,
                    v16Row + (uint32_t)dx * fc.dv16,
                    linear, isLess, blendMode);
            }
            cRow += fbStride; zRow += fbStride;
            z6Row += dz6Dy; u16Row += du16Dy; v16Row += dv16Dy;
            fg16Row += tri->dfg16Dy;
        }
    } else {
        int32_t r16Row = tri->r16Row, g16Row = tri->g16Row;
        int32_t b16Row = tri->b16Row, a16Row = tri->a16Row;
        int32_t fg16Row = tri->fg16Row;
        __m64 mm_dcol = gl_mmx_pack_col7(tri->db16Dx, tri->dg16Dx, tri->dr16Dx, tri->da16Dx);
        for (r = 0; r < nRows; r++) {
            int32_t x0 = tri->xL[r];
            int32_t len = (int32_t)tri->xR[r] - x0;
            if (len > 0) {
                int32_t dx = x0 - xRef;
                zTotal += (uint32_t)len;
                mmx_span_gouraud_z2(
                    &fc, cRow + x0, zRow + x0, len,
                    z6Row + dx * fc.dz6,
                    u16Row + (uint32_t)dx * fc.du16,
                    v16Row + (uint32_t)dx * fc.dv16,
                    b16Row + dx * tri->db16Dx,
                    g16Row + dx * tri->dg16Dx,
                    r16Row + dx * tri->dr16Dx,
                    a16Row + dx * tri->da16Dx,
                    mm_dcol,
                    fg16Row + dx * tri->dfg16Dx, tri->dfg16Dx, tri->fogCol32,
                    fogMode, linear, isLess, blendMode);
            }
            cRow += fbStride; zRow += fbStride;
            z6Row += dz6Dy; u16Row += du16Dy; v16Row += dv16Dy;
            r16Row += tri->dr16Dy; g16Row += tri->dg16Dy;
            b16Row += tri->db16Dy; a16Row += tri->da16Dy;
            fg16Row += tri->dfg16Dy;
        }
    }

    tri->outZTotal = zTotal;
    tri->outZReject = 0u;
}

void igfxgl_tri_tex_affine_mmx(IGFXGL_MMX_TRI *tri)
{
    igfxgl_tri_tex_affine_mmx_noemms(tri);
    _mm_empty();
}

void igfxgl_tri_tex_affine_batch_mmx(IGFXGL_MMX_TRI *tris, int count)
{
    int i;
    if (count <= 0) return;
    for (i = 0; i < count; i++) {
        igfxgl_tri_tex_affine_mmx_noemms(&tris[i]);
    }
    _mm_empty();
}

void igfxgl_mmx_emms(void)
{
    _mm_empty();
}

static __inline uint64_t mmx_rdtsc(void)
{
#if (defined(__i386__) || defined(__x86_64__)) && !defined(__IGFXGL_HOST_TEST__)
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
#else
    return 0u;
#endif
}

#if defined(__i386__)
static __attribute__((noinline, cold)) void mmx_sample_rows_z(
    const uint8_t   *cur,
    const uint8_t   *end,
    uint32_t         stride,
    int32_t          dz6Dx,
    IGFXGL_PRE_DIAG *diag)
{
    uint32_t tot = 0u, rej = 0u;
    while (cur < end) {
        const IGFXGL_MMX_ASM_ROW *rw = (const IGFXGL_MMX_ASM_ROW *)cur;
        const uint32_t *zd = rw->zDst;
        const uint32_t *ze = rw->zEnd;
        int32_t z6 = rw->z6;
        while (zd < ze) {
            tot++;
            if ((uint32_t)(z6 >> 6) >= *zd) rej++;
            z6 += dz6Dx;
            zd++;
        }
        cur += stride;
    }
    diag->sampZTot += tot;
    diag->sampZRej += rej;
}

static __attribute__((noinline, cold)) void mmx_call_leaf_sampled(
    mmx_asm_fn_t         leafFn,
    IGFXGL_MMX_ASM_ARGS *a,
    int32_t              dz6Dx,
    IGFXGL_PRE_DIAG     *diag,
    uint64_t            *ioSampOvhd)
{
    uint64_t stz0 = mmx_rdtsc(), lt0;
    mmx_sample_rows_z(a->rowCur, a->rowEnd, a->rowStride, dz6Dx, diag);
    lt0 = mmx_rdtsc();
    if (ioSampOvhd) *ioSampOvhd += (lt0 - stz0);
    leafFn(a);
    diag->sampLeafTsc += (mmx_rdtsc() - lt0);
}

static __attribute__((noinline)) uint32_t igfxgl_mmx_raster_pre_tri_vrow(
    const IGFXGL_PRE_TRI *pt,
    IGFXGL_FB            *fb,
    int32_t               minX,
    int32_t               maxX,
    int32_t               nTotalRows,
    uint32_t             *cRow,
    uint32_t             *zRow,
    int32_t               lx0,
    int32_t               rx0,
    int32_t               ex1,
    int32_t               z6Row,
    uint32_t              u16Row,
    uint32_t              v16Row,
    int32_t               fg16Row,
    IGFXGL_MMX_U16X4      cmul,
    IGFXGL_MMX_U16X4      cadd,
    int                   fastSingle,
    int32_t               actLx,
    int32_t               actLdx,
    int32_t               actRx,
    int32_t               actRdx,
    IGFXGL_PRE_DIAG      *diag,
    uint64_t             *ioSampOvhd)
{
    enum { VROW_CAP = IGFXGL_MMX_TRI_MAX_ROWS * 2, ZROW_CAP = 16 };
    IGFXGL_MMX_ASM_VROW vrows[VROW_CAP] __attribute__((aligned(8)));
    IGFXGL_MMX_ASM_ROW  zrows[ZROW_CAP] __attribute__((aligned(8)));
    IGFXGL_MMX_ASM_ARGS a __attribute__((aligned(8)));
    IGFXGL_MMX_FAST_CTX fc;
    uint8_t uvShift = 0u;
    uint64_t ex = (pt->blendMode == 9u)
                  ? (uint64_t)gl_mmx_broadcast_alpha_w(pt->constAlpha)
                  : g_mmx255.u;
    int zNonNeg = (pt->flags & IGFXGL_PREF_Z_NONNEG) != 0u;
    mmx_asm_fn_t leafFn = NULL;
    mmx_asm_fn_t zonlyFn = mmx_asm_zonly_less;
    if (fb->useSse2) {
        if (fb->useAvx2) {
            leafFn = igfxgl_avx2_pick_leaf(
                pt->blendMode, (pt->flags & IGFXGL_PREF_MORTON) != 0u,
                pt->wMask, pt->hMask, 0, zNonNeg, 0, 0, 0, &uvShift);
        }
        if (!leafFn && fb->useSse41) {
            leafFn = igfxgl_sse41_pick_leaf(
                pt->blendMode, (pt->flags & IGFXGL_PREF_MORTON) != 0u,
                pt->wMask, pt->hMask, 0, zNonNeg, 0, 0, 0, &uvShift);
        }
        if (!leafFn) {
            leafFn = igfxgl_sse2_pick_leaf(
                pt->blendMode, (pt->flags & IGFXGL_PREF_MORTON) != 0u,
                pt->wMask, pt->hMask, 0, zNonNeg, 0, 0, 0, &uvShift);
        }
        if (leafFn) {
            zonlyFn = igfxgl_sse2_leaf_zonly_less;
            if (diag) {
                diag->usedSse2 = 1u;
                if (pt->flags & IGFXGL_PREF_MORTON) diag->usedMorton = 1u;
            }
        }
    }
    if (!leafFn) {
        leafFn = mmx_pick_asm_leaf_ex(
            pt->blendMode, (pt->flags & IGFXGL_PREF_MORTON) != 0u,
            pt->wMask, pt->hMask, 0, zNonNeg, &uvShift);
        if (diag) {
            diag->usedMmx = 1u;
            if (fb->useSse2) {
                uint8_t m = 0u;
                if (!zNonNeg) m |= 1u;
                if (pt->flags & IGFXGL_PREF_MORTON) m |= 2u;
                if (pt->blendMode != 0u && pt->blendMode != 6u && pt->blendMode != 8u) m |= 4u;
                if (pt->wMask != pt->hMask) m |= 8u;
                if (!m) m = 16u;
                diag->sseMissMask |= m;
            }
        }
    }
    int twoLeft = (pt->flags & IGFXGL_PREF_TWO_LEFT) != 0u;
    int32_t fbStride = fb->width;
    int32_t xRef = (int32_t)pt->triMinX;
    int32_t ldx0 = pt->ldx0, rdx0 = pt->rdx0, edx1 = pt->edx1;
    int32_t dz6Dx = pt->dz6Dx, dz6Dy = pt->dz6Dy;
    uint32_t du16Dx = pt->du16Dx, du16Dy = pt->du16Dy;
    uint32_t dv16Dx = pt->dv16Dx, dv16Dy = pt->dv16Dy;
    uint32_t u16RowS = u16Row << uvShift;
    uint32_t du16DxS = du16Dx << uvShift;
    uint32_t du16DyS = du16Dy << uvShift;
    uint32_t v16RowS = v16Row << uvShift;
    uint32_t dv16DxS = dv16Dx << uvShift;
    uint32_t dv16DyS = dv16Dy << uvShift;
    int32_t dfg16Dx = pt->dfg16Dx, dfg16Dy = pt->dfg16Dy;
    int32_t adfg = (dfg16Dx < 0) ? -dfg16Dx : dfg16Dx;
    int rowFogAlwaysOk = (adfg <= 128);
    int canZOnly = (pt->blendMode == 8u && zNonNeg && fb->ignoreDstAlpha);
    int32_t maxChunk = -1;
    uint32_t fogRB = pt->fogCol32 & 0x00FF00FFu;
    uint32_t fogG  = (pt->fogCol32 >> 8) & 0xFFu;
    int32_t prevFgi = -1;
    IGFXGL_MMX_U16X4 prevFm, prevFa;
    int nv = 0, nz = 0, r, fcReady = 0;
    int doSample = (diag != NULL && diag->sample != 0u);
    uint32_t triPxSum = 0u;
    int32_t fsXs = 0, fsStepI = 0;
    uint32_t fsZ6U = 0u, fsU16 = 0u, fsV16 = 0u, fsFg16U = 0u;
    uint32_t fsDz6Step = 0u, fsDu16Step = 0u, fsDv16Step = 0u, fsDfg16Step = 0u;

    prevFm.u64 = 0u;
    prevFa.u64 = 0u;
    mmx_fill_asm_base_pre(&a, pt, (uint32_t)((uintptr_t)cRow - (uintptr_t)zRow),
                          ex, uvShift, cmul.u64, cadd.u64);
    a.rowStride = (uint32_t)sizeof(IGFXGL_MMX_ASM_VROW);

    if (fastSingle) {
        int32_t dx0;
        fsXs = actLx >> 16;
        dx0 = fsXs - xRef;
        fsZ6U = (uint32_t)z6Row + (uint32_t)dx0 * (uint32_t)dz6Dx;
        fsU16 = u16RowS + (uint32_t)dx0 * du16DxS;
        fsV16 = v16RowS + (uint32_t)dx0 * dv16DxS;
        fsFg16U = (uint32_t)fg16Row + (uint32_t)dx0 * (uint32_t)dfg16Dx;
        fsStepI = actLdx >> 16;
        fsDz6Step = (uint32_t)dz6Dy + (uint32_t)fsStepI * (uint32_t)dz6Dx;
        fsDu16Step = du16DyS + (uint32_t)fsStepI * du16DxS;
        fsDv16Step = dv16DyS + (uint32_t)fsStepI * dv16DxS;
        fsDfg16Step = (uint32_t)dfg16Dy + (uint32_t)fsStepI * (uint32_t)dfg16Dx;
    }

    for (r = 0; r < nTotalRows; r++) {
        int32_t xStart, xEnd, len, fg16, z6;
        uint32_t u16S, v16S;
        if (fastSingle) {
            xStart = fsXs;
            xEnd = actRx >> 16;
            z6 = (int32_t)fsZ6U;
            u16S = fsU16;
            v16S = fsV16;
            fg16 = (int32_t)fsFg16U;
            if (r + 1 < nTotalRows) {
                int32_t nextXs;
                uint32_t cm;
                actLx += actLdx; actRx += actRdx;
                nextXs = actLx >> 16;
                cm = 0u - (uint32_t)((nextXs - fsXs) - fsStepI);
                fsXs = nextXs;
                fsZ6U += fsDz6Step + ((uint32_t)dz6Dx & cm);
                fsU16 += fsDu16Step + (du16DxS & cm);
                fsV16 += fsDv16Step + (dv16DxS & cm);
                fsFg16U += fsDfg16Step + ((uint32_t)dfg16Dx & cm);
            }
        } else {
            if (twoLeft) {
                int32_t xl = (lx0 > ex1) ? lx0 : ex1;
                xStart = xl >> 16;
                xEnd = rx0 >> 16;
                lx0 += ldx0; ex1 += edx1; rx0 += rdx0;
            } else {
                int32_t xr = (rx0 < ex1) ? rx0 : ex1;
                xStart = lx0 >> 16;
                xEnd = xr >> 16;
                lx0 += ldx0; rx0 += rdx0; ex1 += edx1;
            }
            if (xStart < minX) xStart = minX;
            if (xEnd > maxX) xEnd = maxX;
            if (xStart < xEnd) {
                int32_t dx = xStart - xRef;
                fg16 = fg16Row + dx * dfg16Dx;
                z6 = z6Row + dx * dz6Dx;
                u16S = u16RowS + (uint32_t)dx * du16DxS;
                v16S = v16RowS + (uint32_t)dx * dv16DxS;
            } else {
                fg16 = 0; z6 = 0; u16S = 0u; v16S = 0u;
            }
        }
        len = xEnd - xStart;
        if (len > 0) {
            uint32_t *zd = zRow + xStart;
            triPxSum += (uint32_t)len;
            if (rowFogAlwaysOk || (int64_t)adfg * (int64_t)len <= (int64_t)(8 << 16)) {
                int32_t fgiC = (fg16 + dfg16Dx * (len >> 1)) >> 16;
                if (fgiC < 0) fgiC = 0;
                if (fgiC > 255) fgiC = 255;
                if (fgiC != prevFgi) {
                    gl_mmx_fold_fog_fgi(pt->combMul, fogRB, fogG, (uint32_t)fgiC, &prevFm, &prevFa);
                    prevFgi = fgiC;
                }
                if (canZOnly &&
                    prevFm.u[0] == 0u && prevFm.u[1] == 0u && prevFm.u[2] == 0u &&
                    prevFa.u[0] <= 128u && prevFa.u[1] <= 128u && prevFa.u[2] <= 128u) {
                    if (nz >= ZROW_CAP) {
                        a.rowStride = (uint32_t)sizeof(IGFXGL_MMX_ASM_ROW);
                        a.rowCur = (const uint8_t *)zrows;
                        a.rowEnd = (const uint8_t *)(zrows + nz);
                        if (__builtin_expect(doSample, 0)) {
                            mmx_call_leaf_sampled(zonlyFn, &a, dz6Dx, diag, ioSampOvhd);
                        } else {
                            zonlyFn(&a);
                        }
                        a.rowStride = (uint32_t)sizeof(IGFXGL_MMX_ASM_VROW);
                        nz = 0;
                    }
                    zrows[nz].zDst = zd;
                    zrows[nz].zEnd = zd + len;
                    zrows[nz].z6   = z6;
                    zrows[nz].v16  = 0u;
                    zrows[nz].u16  = 0u;
                    nz++;
                    if (diag) diag->zeroRgbRows++;
                } else {
                    if (nv >= VROW_CAP) {
                        a.rowCur = (const uint8_t *)vrows;
                        a.rowEnd = (const uint8_t *)(vrows + nv);
                        if (__builtin_expect(doSample, 0)) {
                            mmx_call_leaf_sampled(leafFn, &a, dz6Dx, diag, ioSampOvhd);
                        } else {
                            leafFn(&a);
                        }
                        nv = 0;
                    }
                    vrows[nv].zDst = zd;
                    vrows[nv].zEnd = zd + len;
                    vrows[nv].z6   = z6;
                    vrows[nv].v16  = v16S;
                    vrows[nv].u16  = u16S;
                    vrows[nv].padV = 0u;
                    vrows[nv].cmul = prevFm.u64;
                    vrows[nv].cadd = prevFa.u64;
                    nv++;
                }
            } else {
                if (maxChunk < 0) {
                    maxChunk = (adfg == 0) ? 0x7FFFFFFF
                             : ((adfg <= (8 << 16) / 4) ? ((8 << 16) / adfg) : 0);
                }
                if (maxChunk >= 4) {
                    int32_t rem = len;
                    while (rem > 0) {
                        int32_t clen = (rem > maxChunk) ? maxChunk : rem;
                        int32_t fgiC = (fg16 + dfg16Dx * (clen >> 1)) >> 16;
                        if (fgiC < 0) fgiC = 0;
                        if (fgiC > 255) fgiC = 255;
                        if (fgiC != prevFgi) {
                            gl_mmx_fold_fog_fgi(pt->combMul, fogRB, fogG, (uint32_t)fgiC, &prevFm, &prevFa);
                            prevFgi = fgiC;
                        }
                        if (canZOnly &&
                            prevFm.u[0] == 0u && prevFm.u[1] == 0u && prevFm.u[2] == 0u &&
                            prevFa.u[0] <= 128u && prevFa.u[1] <= 128u && prevFa.u[2] <= 128u) {
                            if (nz >= ZROW_CAP) {
                                a.rowStride = (uint32_t)sizeof(IGFXGL_MMX_ASM_ROW);
                                a.rowCur = (const uint8_t *)zrows;
                                a.rowEnd = (const uint8_t *)(zrows + nz);
                                if (__builtin_expect(doSample, 0)) {
                                    mmx_call_leaf_sampled(zonlyFn, &a, dz6Dx, diag, ioSampOvhd);
                                } else {
                                    zonlyFn(&a);
                                }
                                a.rowStride = (uint32_t)sizeof(IGFXGL_MMX_ASM_VROW);
                                nz = 0;
                            }
                            zrows[nz].zDst = zd;
                            zrows[nz].zEnd = zd + clen;
                            zrows[nz].z6   = z6;
                            zrows[nz].v16  = 0u;
                            zrows[nz].u16  = 0u;
                            nz++;
                            if (diag) diag->zeroRgbRows++;
                        } else {
                            if (nv >= VROW_CAP) {
                                a.rowCur = (const uint8_t *)vrows;
                                a.rowEnd = (const uint8_t *)(vrows + nv);
                                if (__builtin_expect(doSample, 0)) {
                                    mmx_call_leaf_sampled(leafFn, &a, dz6Dx, diag, ioSampOvhd);
                                } else {
                                    leafFn(&a);
                                }
                                nv = 0;
                            }
                            vrows[nv].zDst = zd;
                            vrows[nv].zEnd = zd + clen;
                            vrows[nv].z6   = z6;
                            vrows[nv].v16  = v16S;
                            vrows[nv].u16  = u16S;
                            vrows[nv].padV = 0u;
                            vrows[nv].cmul = prevFm.u64;
                            vrows[nv].cadd = prevFa.u64;
                            nv++;
                        }
                        zd += clen;
                        z6 += clen * dz6Dx;
                        u16S += (uint32_t)clen * du16DxS;
                        v16S += (uint32_t)clen * dv16DxS;
                        fg16 += clen * dfg16Dx;
                        rem -= clen;
                    }
                } else {
                    int32_t dx = xStart - xRef;
                    if (nv > 0) {
                        a.rowCur = (const uint8_t *)vrows;
                        a.rowEnd = (const uint8_t *)(vrows + nv);
                        if (__builtin_expect(doSample, 0)) {
                            mmx_call_leaf_sampled(leafFn, &a, dz6Dx, diag, ioSampOvhd);
                        } else {
                            leafFn(&a);
                        }
                        nv = 0;
                    }
                    if (!fcReady) {
                        fc.texPx = pt->basePx;
                        fc.wrapPx = NULL;
                        fc.mortonPx = (pt->flags & IGFXGL_PREF_MORTON) ? pt->basePx : NULL;
                        fc.wrapStride = 0u;
                        fc.wMask = pt->wMask;
                        fc.hMask = pt->hMask;
                        fc.dz6 = dz6Dx;
                        fc.du16 = du16Dx;
                        fc.dv16 = dv16Dx;
                        fc.wShift = pt->wShift;
                        fc.constAlpha = pt->constAlpha;
                        fc.pad[0] = fc.pad[1] = 0u;
                        fc.cmul = cmul;
                        fc.cadd = cadd;
                        fc.constAlphaW.m = gl_mmx_broadcast_alpha_w(pt->constAlpha);
                        fcReady = 1;
                    }
                    if (diag) { diag->vfogSlow++; diag->usedMmx = 1u; }
                    mmx_span_flat_vfog(&fc, 1u, pt->fogCol32, fg16, dfg16Dx,
                                       cRow + xStart, zd, len, z6,
                                       u16Row + (uint32_t)r * du16Dy + (uint32_t)dx * du16Dx,
                                       v16Row + (uint32_t)r * dv16Dy + (uint32_t)dx * dv16Dx,
                                       0, 1, pt->blendMode);
                }
            }
        }
        cRow += fbStride; zRow += fbStride;
        if (!fastSingle) {
            z6Row += dz6Dy;
            u16RowS += du16DyS; v16RowS += dv16DyS;
            fg16Row += dfg16Dy;
        }
    }
    if (nv > 0) {
        a.rowCur = (const uint8_t *)vrows;
        a.rowEnd = (const uint8_t *)(vrows + nv);
        if (__builtin_expect(doSample, 0)) {
            mmx_call_leaf_sampled(leafFn, &a, dz6Dx, diag, ioSampOvhd);
        } else {
            leafFn(&a);
        }
    }
    if (nz > 0) {
        a.rowStride = (uint32_t)sizeof(IGFXGL_MMX_ASM_ROW);
        a.rowCur = (const uint8_t *)zrows;
        a.rowEnd = (const uint8_t *)(zrows + nz);
        if (__builtin_expect(doSample, 0)) {
            mmx_call_leaf_sampled(zonlyFn, &a, dz6Dx, diag, ioSampOvhd);
        } else {
            zonlyFn(&a);
        }
    }
    return triPxSum;
}
#endif

uint32_t igfxgl_mmx_raster_pre_tri_strip(
    const IGFXGL_PRE_TRI *pt,
    IGFXGL_FB            *fb,
    int32_t               clipL,
    int32_t               clipT,
    int32_t               clipR,
    int32_t               clipB,
    IGFXGL_PRE_DIAG      *diag)
{
    int32_t minY = (int32_t)pt->triMinY;
    int32_t maxY = (int32_t)pt->triMaxY;
    int32_t minX = (int32_t)pt->triMinX;
    int32_t maxX = (int32_t)pt->triMaxX;
    int32_t dy, nm1, nTotalRows, fbStride, sMinX, sMaxX;
    int32_t lx0, ldx0, rx0, rdx0, ex1, edx1;
    int32_t lx0E, rx0E, ex1E;
    int32_t actLx = 0, actLdx = 0, actRx = 0, actRdx = 0, actLxE = 0, actRxE = 0;
    int leftSingle = 0, rightSingle = 0, fastSingle = 0;
    int32_t z6Row, dz6Dx, dz6Dy;
    uint32_t u16Row, du16Dx, du16Dy;
    uint32_t v16Row, dv16Dx, dv16Dy;
    int32_t fg16Row = 0, dfg16Dx = 0, dfg16Dy = 0;
    uint32_t *zRow;
    uint32_t *cRow;
    int twoLeft = (pt->flags & IGFXGL_PREF_TWO_LEFT) != 0u;
    int isZeroRgb;
    uint8_t effFogMode = pt->fogMode;
    IGFXGL_MMX_U16X4 cmul, cadd;
    uint32_t triPxSum = 0u;
    int doSample = (diag != NULL && diag->sample != 0u);
    uint64_t st0 = 0u, sampOvhd = 0u;

    if (doSample) st0 = mmx_rdtsc();

    if (minY < clipT) minY = clipT;
    if (maxY > clipB) maxY = clipB;
    if (minX < clipL) minX = clipL;
    if (maxX > clipR) maxX = clipR;
    if (minY >= maxY || minX >= maxX) return 0u;

    dy = minY - (int32_t)pt->triMinY;
    nTotalRows = maxY - minY;
    nm1 = nTotalRows - 1;
    ldx0 = pt->ldx0; rdx0 = pt->rdx0; edx1 = pt->edx1;
    if (dy != 0) {
        lx0 = pt->lx0 + dy * ldx0;
        rx0 = pt->rx0 + dy * rdx0;
        ex1 = pt->ex1 + dy * edx1;
    } else {
        lx0 = pt->lx0;
        rx0 = pt->rx0;
        ex1 = pt->ex1;
    }

    /* Tight conservative strip X bounds from top and bottom edge positions */
    if (nm1 > 0) {
        lx0E = lx0 + nm1 * ldx0;
        rx0E = rx0 + nm1 * rdx0;
        ex1E = ex1 + nm1 * edx1;
    } else {
        lx0E = lx0;
        rx0E = rx0;
        ex1E = ex1;
    }
    if (twoLeft) {
        int32_t minL = (lx0 < lx0E) ? lx0 : lx0E;
        int32_t minE = (ex1 < ex1E) ? ex1 : ex1E;
        sMinX = ((minL > minE) ? minL : minE) >> 16;
        sMaxX = ((rx0 > rx0E) ? rx0 : rx0E) >> 16;
        actRx = rx0; actRdx = rdx0; actRxE = rx0E; rightSingle = 1;
        if (lx0 >= ex1 && lx0E >= ex1E) {
            actLx = lx0; actLdx = ldx0; actLxE = lx0E; leftSingle = 1;
        } else if (ex1 >= lx0 && ex1E >= lx0E) {
            actLx = ex1; actLdx = edx1; actLxE = ex1E; leftSingle = 1;
        }
    } else {
        int32_t maxR = (rx0 > rx0E) ? rx0 : rx0E;
        int32_t maxE = (ex1 > ex1E) ? ex1 : ex1E;
        sMinX = ((lx0 < lx0E) ? lx0 : lx0E) >> 16;
        sMaxX = ((maxR < maxE) ? maxR : maxE) >> 16;
        actLx = lx0; actLdx = ldx0; actLxE = lx0E; leftSingle = 1;
        if (rx0 <= ex1 && rx0E <= ex1E) {
            actRx = rx0; actRdx = rdx0; actRxE = rx0E; rightSingle = 1;
        } else if (ex1 <= rx0 && ex1E <= rx0E) {
            actRx = ex1; actRdx = edx1; actRxE = ex1E; rightSingle = 1;
        }
    }
    if (sMinX < minX) sMinX = minX;
    if (sMaxX > maxX) sMaxX = maxX;
    if (sMinX >= sMaxX) return 0u;
    if (leftSingle && rightSingle) {
        int32_t rawMinL = ((actLx < actLxE) ? actLx : actLxE) >> 16;
        int32_t rawMaxR = ((actRx > actRxE) ? actRx : actRxE) >> 16;
        if (rawMinL >= minX && rawMaxR <= maxX && rawMinL >= 0 && rawMaxR <= fb->width) {
            fastSingle = 1;
        }
    }

    fbStride = fb->width;
    zRow = fb->depth + minY * fbStride;
    cRow = fb->color + minY * fbStride;

    dz6Dx = pt->dz6Dx; dz6Dy = pt->dz6Dy;
    du16Dx = pt->du16Dx; du16Dy = pt->du16Dy;
    dv16Dx = pt->dv16Dx; dv16Dy = pt->dv16Dy;
    if (dy != 0) {
        z6Row = pt->z6Anchor + dy * dz6Dy;
        u16Row = pt->u16Anchor + (uint32_t)dy * du16Dy;
        v16Row = pt->v16Anchor + (uint32_t)dy * dv16Dy;
    } else {
        z6Row = pt->z6Anchor;
        u16Row = pt->u16Anchor;
        v16Row = pt->v16Anchor;
    }

    cmul.u[0] = pt->combMul[0]; cmul.u[1] = pt->combMul[1];
    cmul.u[2] = pt->combMul[2]; cmul.u[3] = pt->combMul[3];
    cadd.u[0] = pt->combAdd[0]; cadd.u[1] = pt->combAdd[1];
    cadd.u[2] = pt->combAdd[2]; cadd.u[3] = pt->combAdd[3];

    if (effFogMode == 2u) {
        int32_t adfgX, adfgY;
        dfg16Dx = pt->dfg16Dx; dfg16Dy = pt->dfg16Dy;
        fg16Row = (dy != 0) ? (pt->fg16Anchor + dy * dfg16Dy) : pt->fg16Anchor;
        adfgX = (dfg16Dx < 0) ? -dfg16Dx : dfg16Dx;
        adfgY = (dfg16Dy < 0) ? -dfg16Dy : dfg16Dy;
        if ((int64_t)adfgY * (int64_t)nm1 +
            (int64_t)adfgX * (int64_t)(sMaxX - sMinX) <= (int64_t)(8 << 16)) {
            int32_t midDx = ((sMinX + sMaxX) >> 1) - (int32_t)pt->triMinX;
            int32_t midDy = nTotalRows >> 1;
            int32_t fgMid = fg16Row + midDx * dfg16Dx + midDy * dfg16Dy;
            gl_mmx_fold_fog_mid_scalar(pt->combMul, pt->fogCol32, fgMid, &cmul, &cadd);
            effFogMode = 1u;
            if (diag) diag->vfogProm++;
        } else {
            if (diag) diag->vfogVrow++;
        }
    }
    isZeroRgb = (effFogMode <= 1u &&
                 cmul.u[0] == 0u && cmul.u[1] == 0u && cmul.u[2] == 0u &&
                 cadd.u[0] <= 128u && cadd.u[1] <= 128u && cadd.u[2] <= 128u);
    if (diag && isZeroRgb) {
        diag->zeroRgb++;
    }

#if defined(__i386__)
    if (effFogMode == 2u) {
        triPxSum = igfxgl_mmx_raster_pre_tri_vrow(
            pt, fb, minX, maxX, nTotalRows, cRow, zRow,
            lx0, rx0, ex1, z6Row, u16Row, v16Row, fg16Row,
            cmul, cadd, fastSingle, actLx, actLdx, actRx, actRdx, diag, &sampOvhd);
        if (doSample) {
            uint64_t el = mmx_rdtsc() - st0;
            diag->sampStripTsc += (el > sampOvhd) ? (el - sampOvhd) : 0u;
        }
        return triPxSum;
    }
    {
        IGFXGL_MMX_ASM_ARGS a __attribute__((aligned(8)));
        IGFXGL_MMX_ASM_ROW  rows[IGFXGL_MMX_TRI_MAX_ROWS];
        uint8_t uvShift = 0u;
        int identComb = (pt->flags & IGFXGL_PREF_IDENT_COMB) != 0u;
        int zNonNeg = (pt->flags & IGFXGL_PREF_Z_NONNEG) != 0u;
        uint64_t ex = (pt->blendMode == 9u)
                      ? (uint64_t)gl_mmx_broadcast_alpha_w(pt->constAlpha)
                      : g_mmx255.u;
        mmx_asm_fn_t leafFn = NULL;
        igfxgl_leaf_fn_t sse2Leaf = NULL;
        if (fb->useSse2) {
            int useM = (pt->flags & IGFXGL_PREF_MORTON) != 0u;
            int opqA = (pt->flags & IGFXGL_PREF_OPAQUE_A) != 0u;
            if (fb->useAvx2) {
                sse2Leaf = igfxgl_avx2_pick_leaf(
                    pt->blendMode, useM, pt->wMask, pt->hMask, identComb, zNonNeg,
                    isZeroRgb, fb->ignoreDstAlpha, opqA, &uvShift);
            }
            if (!sse2Leaf && fb->useSse41) {
                sse2Leaf = igfxgl_sse41_pick_leaf(
                    pt->blendMode, useM, pt->wMask, pt->hMask, identComb, zNonNeg,
                    isZeroRgb, fb->ignoreDstAlpha, opqA, &uvShift);
            }
            if (!sse2Leaf) {
                sse2Leaf = igfxgl_sse2_pick_leaf(
                    pt->blendMode, useM, pt->wMask, pt->hMask, identComb, zNonNeg,
                    isZeroRgb, fb->ignoreDstAlpha, opqA, &uvShift);
            }
            leafFn = sse2Leaf;
            if (sse2Leaf) {
                if (diag) {
                    diag->usedSse2 = 1u;
                    if (pt->flags & IGFXGL_PREF_MORTON) diag->usedMorton = 1u;
                }
                if (isZeroRgb && zNonNeg &&
                    (pt->blendMode == 0u || pt->blendMode == 6u) &&
                    (pt->flags & IGFXGL_PREF_OPAQUE_A) != 0u) {
                    uint32_t outA = ((255u * (uint32_t)cmul.u[3] + (uint32_t)cadd.u[3]) >> 8) & 0xFFu;
                    uint32_t c32 = outA << 24;
                    ex = ((uint64_t)c32 << 32) | (uint64_t)c32;
                }
            }
        }
        if (!leafFn) {
            if (diag) {
                diag->usedMmx = 1u;
                if (fb->useSse2) {
                    uint8_t m = 0u;
                    if (!zNonNeg) m |= 1u;
                    if (pt->flags & IGFXGL_PREF_MORTON) m |= 2u;
                    if (pt->blendMode != 0u && pt->blendMode != 6u && pt->blendMode != 8u) m |= 4u;
                    if (pt->wMask != pt->hMask) m |= 8u;
                    if (!m) m = 16u;
                    diag->sseMissMask |= m;
                }
            }
            if (isZeroRgb && zNonNeg && pt->blendMode == 8u && fb->ignoreDstAlpha) {
                leafFn = mmx_asm_zonly_less;
                uvShift = 0u;
            } else if (isZeroRgb && zNonNeg && (pt->blendMode == 0u || pt->blendMode == 6u) &&
                       (pt->flags & IGFXGL_PREF_OPAQUE_A) != 0u) {
                uint32_t outA = ((255u * (uint32_t)cmul.u[3] + (uint32_t)cadd.u[3]) >> 8) & 0xFFu;
                uint32_t c32 = outA << 24;
                ex = ((uint64_t)c32 << 32) | (uint64_t)c32;
                leafFn = mmx_asm_const_opaque_less;
                uvShift = 0u;
            } else {
                leafFn = mmx_pick_asm_leaf_ex(
                    pt->blendMode, (pt->flags & IGFXGL_PREF_MORTON) != 0u,
                    pt->wMask, pt->hMask, identComb, zNonNeg, &uvShift);
            }
        }
        uint32_t u16RowS = u16Row << uvShift;
        uint32_t du16DxS = du16Dx << uvShift;
        uint32_t du16DyS = du16Dy << uvShift;
        uint32_t v16RowS = v16Row << uvShift;
        uint32_t dv16DxS = dv16Dx << uvShift;
        uint32_t dv16DyS = dv16Dy << uvShift;
        int32_t xRef = (int32_t)pt->triMinX;

        if (sse2Leaf) {
            a.texPx     = pt->basePx;
            a.dz6       = pt->dz6Dx;
            a.wMask     = pt->wMask;
            a.hMask     = pt->hMask;
            a.wShift    = pt->wShift;
            a.dv16      = dv16DxS;
            a.du16      = du16DxS;
            a.cMinusZ   = (uintptr_t)((uintptr_t)cRow - (uintptr_t)zRow);
            a.cmul      = cmul.u64;
            a.cadd      = cadd.u64;
            a.extra     = ex;
            a.rowStride = (uint32_t)sizeof(IGFXGL_MMX_ASM_ROW);
        } else {
            mmx_fill_asm_base_pre(&a, pt, (uint32_t)((uintptr_t)cRow - (uintptr_t)zRow),
                                  ex, uvShift, cmul.u64, cadd.u64);
            a.rowStride = (uint32_t)sizeof(IGFXGL_MMX_ASM_ROW);
        }

        if (fastSingle && nTotalRows <= IGFXGL_MMX_TRI_MAX_ROWS) {
            int32_t xStart = actLx >> 16;
            int32_t dx0 = xStart - xRef;
            int32_t stepI = actLdx >> 16;
            uint32_t z6CurU = (uint32_t)z6Row + (uint32_t)dx0 * (uint32_t)dz6Dx;
            uint32_t u16Cur = u16RowS + (uint32_t)dx0 * du16DxS;
            uint32_t v16Cur = v16RowS + (uint32_t)dx0 * dv16DxS;
            uint32_t dz6Step = (uint32_t)dz6Dy + (uint32_t)stepI * (uint32_t)dz6Dx;
            uint32_t du16Step = du16DyS + (uint32_t)stepI * du16DxS;
            uint32_t dv16Step = dv16DyS + (uint32_t)stepI * dv16DxS;
            int nr = 0, r;
            for (r = 0; r < nTotalRows; r++) {
                int32_t xEnd = actRx >> 16;
                if (xStart < xEnd) {
                    rows[nr].zDst = zRow + xStart;
                    rows[nr].zEnd = zRow + xEnd;
                    rows[nr].z6   = (int32_t)z6CurU;
                    rows[nr].v16  = v16Cur;
                    rows[nr].u16  = u16Cur;
                    triPxSum += (uint32_t)(xEnd - xStart);
                    nr++;
                }
                if (r + 1 < nTotalRows) {
                    int32_t nextXs;
                    uint32_t cm;
                    actLx += actLdx; actRx += actRdx;
                    nextXs = actLx >> 16;
                    cm = 0u - (uint32_t)((nextXs - xStart) - stepI);
                    xStart = nextXs;
                    zRow += fbStride;
                    z6CurU += dz6Step + ((uint32_t)dz6Dx & cm);
                    u16Cur += du16Step + (du16DxS & cm);
                    v16Cur += dv16Step + (dv16DxS & cm);
                }
            }
            if (nr > 0) {
                a.rowCur = (const uint8_t *)rows;
                a.rowEnd = (const uint8_t *)(rows + nr);
                if (__builtin_expect(doSample, 0)) {
                    mmx_call_leaf_sampled(leafFn, &a, dz6Dx, diag, &sampOvhd);
                } else {
                    leafFn(&a);
                }
            }
        } else {
            int32_t remRows = nTotalRows;
            while (remRows > 0) {
                int32_t chunk = (remRows > IGFXGL_MMX_TRI_MAX_ROWS)
                                ? IGFXGL_MMX_TRI_MAX_ROWS : remRows;
                int nr = 0, r;
                if (twoLeft) {
                    for (r = 0; r < chunk; r++) {
                        int32_t xl = (lx0 > ex1) ? lx0 : ex1;
                        int32_t xStart = xl >> 16;
                        int32_t xEnd = rx0 >> 16;
                        if (xStart < minX) xStart = minX;
                        if (xEnd > maxX) xEnd = maxX;
                        lx0 += ldx0; ex1 += edx1; rx0 += rdx0;
                        if (xStart < xEnd) {
                            int32_t dx = xStart - xRef;
                            rows[nr].zDst = zRow + xStart;
                            rows[nr].zEnd = zRow + xEnd;
                            rows[nr].z6   = z6Row + dx * dz6Dx;
                            rows[nr].v16  = v16RowS + (uint32_t)dx * dv16DxS;
                            rows[nr].u16  = u16RowS + (uint32_t)dx * du16DxS;
                            triPxSum += (uint32_t)(xEnd - xStart);
                            nr++;
                        }
                        zRow += fbStride;
                        z6Row += dz6Dy; u16RowS += du16DyS; v16RowS += dv16DyS;
                    }
                } else {
                    for (r = 0; r < chunk; r++) {
                        int32_t xr = (rx0 < ex1) ? rx0 : ex1;
                        int32_t xStart = lx0 >> 16;
                        int32_t xEnd = xr >> 16;
                        if (xStart < minX) xStart = minX;
                        if (xEnd > maxX) xEnd = maxX;
                        lx0 += ldx0; rx0 += rdx0; ex1 += edx1;
                        if (xStart < xEnd) {
                            int32_t dx = xStart - xRef;
                            rows[nr].zDst = zRow + xStart;
                            rows[nr].zEnd = zRow + xEnd;
                            rows[nr].z6   = z6Row + dx * dz6Dx;
                            rows[nr].v16  = v16RowS + (uint32_t)dx * dv16DxS;
                            rows[nr].u16  = u16RowS + (uint32_t)dx * du16DxS;
                            triPxSum += (uint32_t)(xEnd - xStart);
                            nr++;
                        }
                        zRow += fbStride;
                        z6Row += dz6Dy; u16RowS += du16DyS; v16RowS += dv16DyS;
                    }
                }
                if (nr > 0) {
                    a.rowCur = (const uint8_t *)rows;
                    a.rowEnd = (const uint8_t *)(rows + nr);
                    if (__builtin_expect(doSample, 0)) {
                        mmx_call_leaf_sampled(leafFn, &a, dz6Dx, diag, &sampOvhd);
                    } else {
                        leafFn(&a);
                    }
                }
                remRows -= chunk;
            }
        }
        if (doSample) {
            uint64_t el = mmx_rdtsc() - st0;
            diag->sampStripTsc += (el > sampOvhd) ? (el - sampOvhd) : 0u;
        }
        return triPxSum;
    }
#else
    if (effFogMode <= 1u && fb->useSse2) {
        uint8_t uvShift = 0u;
        int identComb = (pt->flags & IGFXGL_PREF_IDENT_COMB) != 0u;
        int zNonNeg = (pt->flags & IGFXGL_PREF_Z_NONNEG) != 0u;
        int useM = (pt->flags & IGFXGL_PREF_MORTON) != 0u;
        int opqA = (pt->flags & IGFXGL_PREF_OPAQUE_A) != 0u;
        igfxgl_leaf_fn_t sseLeaf = NULL;
        if (fb->useAvx2) {
            sseLeaf = igfxgl_avx2_pick_leaf(
                pt->blendMode, useM, pt->wMask, pt->hMask, identComb, zNonNeg,
                isZeroRgb, fb->ignoreDstAlpha, opqA, &uvShift);
        }
        if (!sseLeaf && fb->useSse41) {
            sseLeaf = igfxgl_sse41_pick_leaf(
                pt->blendMode, useM, pt->wMask, pt->hMask, identComb, zNonNeg,
                isZeroRgb, fb->ignoreDstAlpha, opqA, &uvShift);
        }
        if (!sseLeaf) {
            sseLeaf = igfxgl_sse2_pick_leaf(
                pt->blendMode, useM, pt->wMask, pt->hMask, identComb, zNonNeg,
                isZeroRgb, fb->ignoreDstAlpha, opqA, &uvShift);
        }
        if (sseLeaf) {
            IGFXGL_MMX_ASM_ARGS a;
            IGFXGL_MMX_ASM_ROW  rows[IGFXGL_MMX_TRI_MAX_ROWS];
            uint64_t ex = (pt->blendMode == 9u)
                          ? (uint64_t)gl_mmx_broadcast_alpha_w(pt->constAlpha)
                          : g_mmx255.u;
            uint32_t u16RowS = u16Row << uvShift;
            uint32_t du16DxS = du16Dx << uvShift;
            uint32_t du16DyS = du16Dy << uvShift;
            uint32_t v16RowS = v16Row << uvShift;
            uint32_t dv16DxS = dv16Dx << uvShift;
            uint32_t dv16DyS = dv16Dy << uvShift;
            int32_t xRef = (int32_t)pt->triMinX;
            int32_t remRows = nTotalRows;
            if (diag) {
                diag->usedSse2 = 1u;
                if (useM) diag->usedMorton = 1u;
            }
            if (isZeroRgb && zNonNeg &&
                (pt->blendMode == 0u || pt->blendMode == 6u) && opqA) {
                uint32_t outA = ((255u * (uint32_t)cmul.u[3] + (uint32_t)cadd.u[3]) >> 8) & 0xFFu;
                uint32_t c32 = outA << 24;
                ex = ((uint64_t)c32 << 32) | (uint64_t)c32;
            }
            a.texPx     = pt->basePx;
            a.dz6       = pt->dz6Dx;
            a.wMask     = pt->wMask;
            a.hMask     = pt->hMask;
            a.wShift    = pt->wShift;
            a.dv16      = dv16DxS;
            a.du16      = du16DxS;
            a.cMinusZ   = (uintptr_t)cRow - (uintptr_t)zRow;
            a.cmul      = cmul.u64;
            a.cadd      = cadd.u64;
            a.extra     = ex;
            a.c255      = g_mmx255.u;
            a.zEnd      = NULL;
            a.dz6_2     = pt->dz6Dx * 2;
            a.dv16_2    = dv16DxS << 1;
            a.du16_2    = du16DxS << 1;
            a.padEnd2   = 0u;
            a.rowStride = (uint32_t)sizeof(IGFXGL_MMX_ASM_ROW);
            while (remRows > 0) {
                int32_t chunk = (remRows > IGFXGL_MMX_TRI_MAX_ROWS)
                                ? IGFXGL_MMX_TRI_MAX_ROWS : remRows;
                int nr = 0, r;
                for (r = 0; r < chunk; r++) {
                    int32_t xStart, xEnd;
                    if (twoLeft) {
                        int32_t xl = (lx0 > ex1) ? lx0 : ex1;
                        xStart = xl >> 16;
                        xEnd = rx0 >> 16;
                    } else {
                        int32_t xr = (rx0 < ex1) ? rx0 : ex1;
                        xStart = lx0 >> 16;
                        xEnd = xr >> 16;
                    }
                    lx0 += ldx0; rx0 += rdx0; ex1 += edx1;
                    if (xStart < minX) xStart = minX;
                    if (xEnd > maxX) xEnd = maxX;
                    if (xStart < xEnd) {
                        int32_t dx = xStart - xRef;
                        if (doSample) {
                            int32_t k, len = xEnd - xStart, z6s = z6Row + dx * dz6Dx;
                            const uint32_t *zds = zRow + xStart;
                            diag->sampZTot += (uint32_t)len;
                            for (k = 0; k < len; k++) {
                                if ((uint32_t)(z6s >> 6) >= zds[k]) diag->sampZRej++;
                                z6s += dz6Dx;
                            }
                        }
                        rows[nr].zDst = zRow + xStart;
                        rows[nr].zEnd = zRow + xEnd;
                        rows[nr].z6   = z6Row + dx * dz6Dx;
                        rows[nr].v16  = v16RowS + (uint32_t)dx * dv16DxS;
                        rows[nr].u16  = u16RowS + (uint32_t)dx * du16DxS;
                        triPxSum += (uint32_t)(xEnd - xStart);
                        nr++;
                    }
                    zRow += fbStride;
                    z6Row += dz6Dy; u16RowS += du16DyS; v16RowS += dv16DyS;
                }
                if (nr > 0) {
                    uint64_t lt0 = doSample ? mmx_rdtsc() : 0u;
                    a.rowCur = (const uint8_t *)rows;
                    a.rowEnd = (const uint8_t *)(rows + nr);
                    sseLeaf(&a);
                    if (doSample) diag->sampLeafTsc += (mmx_rdtsc() - lt0);
                }
                remRows -= chunk;
            }
            if (doSample) diag->sampStripTsc += (mmx_rdtsc() - st0);
            return triPxSum;
        }
    }
    {
        IGFXGL_MMX_FAST_CTX fc;
        int32_t r, xRef = (int32_t)pt->triMinX;
        uint8_t colMode = (pt->flags & IGFXGL_PREF_IDENT_COMB) ? 0u : 1u;
        (void)fastSingle; (void)actLx; (void)actLdx; (void)actRx; (void)actRdx; (void)sampOvhd; (void)isZeroRgb;
        fc.texPx = pt->basePx;
        fc.wrapPx = NULL;
        fc.mortonPx = (pt->flags & IGFXGL_PREF_MORTON) ? pt->basePx : NULL;
        fc.wrapStride = 0u;
        fc.wMask = pt->wMask;
        fc.hMask = pt->hMask;
        fc.dz6 = dz6Dx;
        fc.du16 = du16Dx;
        fc.dv16 = dv16Dx;
        fc.wShift = pt->wShift;
        fc.constAlpha = pt->constAlpha;
        fc.pad[0] = fc.pad[1] = 0u;
        fc.cmul = cmul;
        fc.cadd = cadd;
        fc.constAlphaW.m = gl_mmx_broadcast_alpha_w(pt->constAlpha);

        for (r = 0; r < nTotalRows; r++) {
            int32_t xStart, xEnd;
            if (twoLeft) {
                int32_t xl = (lx0 > ex1) ? lx0 : ex1;
                xStart = xl >> 16;
                xEnd = rx0 >> 16;
                lx0 += ldx0; ex1 += edx1; rx0 += rdx0;
            } else {
                int32_t xr = (rx0 < ex1) ? rx0 : ex1;
                xStart = lx0 >> 16;
                xEnd = xr >> 16;
                lx0 += ldx0; rx0 += rdx0; ex1 += edx1;
            }
            if (xStart < minX) xStart = minX;
            if (xEnd > maxX) xEnd = maxX;
            if (xStart < xEnd) {
                int32_t len = xEnd - xStart;
                int32_t dx = xStart - xRef;
                triPxSum += (uint32_t)len;
                if (doSample) {
                    int32_t k, z6s = z6Row + dx * dz6Dx;
                    const uint32_t *zds = zRow + xStart;
                    diag->sampZTot += (uint32_t)len;
                    for (k = 0; k < len; k++) {
                        if ((uint32_t)(z6s >> 6) >= zds[k]) diag->sampZRej++;
                        z6s += dz6Dx;
                    }
                }
                mmx_dispatch_flat_z2_fog(
                    &fc, pt->combMul, colMode, pt->fogCol32, effFogMode,
                    fg16Row + dx * dfg16Dx, dfg16Dx,
                    cRow + xStart, zRow + xStart, len,
                    z6Row + dx * dz6Dx,
                    u16Row + (uint32_t)dx * du16Dx,
                    v16Row + (uint32_t)dx * dv16Dx,
                    0, 1, pt->blendMode);
            }
            cRow += fbStride; zRow += fbStride;
            z6Row += dz6Dy; u16Row += du16Dy; v16Row += dv16Dy;
            fg16Row += dfg16Dy;
        }
        if (doSample) diag->sampStripTsc += (mmx_rdtsc() - st0);
        return triPxSum;
    }
#endif
}

/* ---- Batched Perspective Flat zMode==2 MMX Entry Point (1 emms) --------- */

void igfxgl_spans_flat_z2_mmx(
    const IGFXGL_MMX_TRI       *cfg,
    const IGFXGL_MMX_SPAN_ITEM *items,
    int                         count)
{
    IGFXGL_MMX_FAST_CTX fc;
    int linear = (cfg->linear != 0u);
    int isLess = (cfg->isLess != 0u);
    uint8_t colMode = cfg->colMode;
    uint8_t fogMode = cfg->fogMode;
    uint8_t blendMode = cfg->blendMode;
    int i;

    if (count <= 0) return;
    mmx_fill_fast_ctx_tri(&fc, cfg);

#if defined(__i386__)
    if (colMode <= 1u && isLess && !linear && blendMode != 1u) {
        IGFXGL_MMX_ASM_ARGS a __attribute__((aligned(8)));
        uint8_t uvShift = 0u;
        const uint32_t *bp = fc.mortonPx ? fc.mortonPx : fc.texPx;
        uint64_t ex = (blendMode == 9u) ? fc.constAlphaW.u64 : g_mmx255.u;
        int allZNonNeg = 1;
        for (i = 0; i < count; i++) {
            const IGFXGL_MMX_SPAN_ITEM *it = &items[i];
            int64_t zEnd6;
            if (it->len <= 0) continue;
            zEnd6 = (int64_t)it->z6 + (int64_t)(it->len - 1) * (int64_t)cfg->dz6Dx;
            if (it->z6 < 0 || it->z6 > 0x40000000 || zEnd6 < 0 || zEnd6 > 0x40000000LL) {
                allZNonNeg = 0;
                break;
            }
        }
        mmx_asm_fn_t leafFn = mmx_pick_asm_leaf_ex(
            blendMode, fc.mortonPx != NULL, fc.wMask, fc.hMask, 0, allZNonNeg, &uvShift);
        mmx_fill_asm_base(&a, &fc, bp,
                          (uint32_t)((uintptr_t)items[0].cDst - (uintptr_t)items[0].zDst), ex);
        if (fogMode <= 1u) {
            IGFXGL_MMX_ASM_ROW row;
            a.rowStride = (uint32_t)sizeof(IGFXGL_MMX_ASM_ROW);
            for (i = 0; i < count; i++) {
                const IGFXGL_MMX_SPAN_ITEM *it = &items[i];
                if (it->len <= 0) continue;
                a.du16 = it->du16 << uvShift;
                a.dv16 = it->dv16 << uvShift;
                a.du16_2 = a.du16 << 1;
                a.dv16_2 = a.dv16 << 1;
                a.cMinusZ = (uint32_t)((uintptr_t)it->cDst - (uintptr_t)it->zDst);
                row.zDst = it->zDst;
                row.zEnd = it->zDst + it->len;
                row.z6   = it->z6;
                row.v16  = it->v16 << uvShift;
                row.u16  = it->u16 << uvShift;
                a.rowCur = (const uint8_t *)&row;
                a.rowEnd = (const uint8_t *)(&row + 1);
                leafFn(&a);
            }
            _mm_empty();
            return;
        } else {
            int32_t dfg16Dx = cfg->dfg16Dx;
            int32_t adfg = (dfg16Dx < 0) ? -dfg16Dx : dfg16Dx;
            IGFXGL_MMX_ASM_VROW vrow __attribute__((aligned(8)));
            a.rowStride = (uint32_t)sizeof(IGFXGL_MMX_ASM_VROW);
            for (i = 0; i < count; i++) {
                const IGFXGL_MMX_SPAN_ITEM *it = &items[i];
                if (it->len <= 0) continue;
                if ((int64_t)adfg * (int64_t)it->len <= (int64_t)(8 << 16)) {
                    IGFXGL_MMX_U16X4 fm, fa;
                    gl_mmx_fold_fog_mid_scalar(cfg->combMul, cfg->fogCol32,
                                               it->fg16 + dfg16Dx * (it->len >> 1), &fm, &fa);
                    a.du16 = it->du16 << uvShift;
                    a.dv16 = it->dv16 << uvShift;
                    a.du16_2 = a.du16 << 1;
                    a.dv16_2 = a.dv16 << 1;
                    a.cMinusZ = (uint32_t)((uintptr_t)it->cDst - (uintptr_t)it->zDst);
                    vrow.zDst = it->zDst;
                    vrow.zEnd = it->zDst + it->len;
                    vrow.z6   = it->z6;
                    vrow.v16  = it->v16 << uvShift;
                    vrow.u16  = it->u16 << uvShift;
                    vrow.padV = 0u;
                    vrow.cmul = fm.u64;
                    vrow.cadd = fa.u64;
                    a.rowCur = (const uint8_t *)&vrow;
                    a.rowEnd = (const uint8_t *)(&vrow + 1);
                    leafFn(&a);
                } else {
                    fc.du16 = it->du16;
                    fc.dv16 = it->dv16;
                    mmx_dispatch_flat_z2_fog(
                        &fc, cfg->combMul, colMode, cfg->fogCol32, fogMode,
                        it->fg16, dfg16Dx,
                        it->cDst, it->zDst, it->len,
                        it->z6, it->u16, it->v16,
                        0, 1, blendMode);
                }
            }
            _mm_empty();
            return;
        }
    }
#endif

    for (i = 0; i < count; i++) {
        const IGFXGL_MMX_SPAN_ITEM *it = &items[i];
        if (it->len <= 0) continue;
        fc.du16 = it->du16;
        fc.dv16 = it->dv16;
        mmx_dispatch_flat_z2_fog(
            &fc, cfg->combMul, colMode, cfg->fogCol32, fogMode,
            it->fg16, cfg->dfg16Dx,
            it->cDst, it->zDst, it->len,
            it->z6, it->u16, it->v16,
            linear, isLess, blendMode);
    }
    _mm_empty();
}

/* ---- Perspective / Fallback Per-Span MMX Kernels ------------------------ */

static __inline __attribute__((always_inline)) __m64 gl_mmx_shade_px(
    const uint32_t *texPx, const uint32_t *wrapPx, const uint32_t *mortonPx,
    uint32_t wrapStride, uint32_t u16, uint32_t v16,
    uint32_t wMask, uint32_t hMask, uint8_t wShift,
    uint8_t colMode, uint8_t fogMode,
    __m64 cmul, __m64 cadd, __m64 mm_bg, __m64 mm_ar,
    __m64 fogCol16, int32_t fg16,
    __m64 zero, __m64 c255, int linear)
{
    __m64 tpx;
    if (linear) {
        tpx = wrapPx
            ? gl_mmx_bilerp_wrap(wrapPx, wrapStride, u16, v16, wMask, hMask, wShift, zero)
            : gl_mmx_bilerp_pow2_fast(texPx, u16, v16, wMask, hMask, wShift, zero);
    } else if (mortonPx) {
        tpx = gl_mmx_sample_morton(mortonPx, u16, v16, wMask, hMask, zero);
    } else {
        tpx = gl_mmx_sample_nearest(texPx, u16, v16, wMask, hMask, wShift, zero);
    }
    if (colMode <= 1u) {
        if (fogMode == 1u) {
            return gl_mmx_apply_comb(tpx, cmul, cadd);
        }
        if (colMode == 1u) {
            tpx = gl_mmx_apply_comb(tpx, cmul, cadd);
        }
        if (fogMode == 2u) {
            tpx = gl_mmx_fog_var(tpx, fogCol16, fg16);
        }
        return tpx;
    }
    {
        __m64 vc = _mm_packs_pi32(_mm_srai_pi32(mm_bg, 16), _mm_srai_pi32(mm_ar, 16));
        vc = _mm_unpacklo_pi8(_mm_packs_pu16(vc, zero), zero);
        tpx = gl_mmx_div255_fast(_mm_mullo_pi16(tpx, vc), c255);
        if (fogMode == 1u) {
            tpx = gl_mmx_apply_comb(tpx, cmul, cadd);
        } else if (fogMode == 2u) {
            tpx = gl_mmx_fog_var(tpx, fogCol16, fg16);
        }
        return tpx;
    }
}

static __inline __attribute__((always_inline)) void mmx_fill_fast_ctx(
    IGFXGL_MMX_FAST_CTX *fc, const IGFXGL_TEX_SPAN *sp)
{
    fc->texPx = sp->texPx;
    fc->wrapPx = sp->wrapPx;
    fc->mortonPx = sp->mortonPx;
    fc->wrapStride = sp->wrapStride;
    fc->wMask = sp->wMask;
    fc->hMask = sp->hMask;
    fc->dz6 = sp->dz6;
    fc->du16 = (uint32_t)sp->du16;
    fc->dv16 = (uint32_t)sp->dv16;
    fc->wShift = sp->wShift;
    fc->constAlpha = sp->constAlpha;
    fc->pad[0] = fc->pad[1] = 0u;
    fc->cmul.u[0] = sp->combMul[0]; fc->cmul.u[1] = sp->combMul[1];
    fc->cmul.u[2] = sp->combMul[2]; fc->cmul.u[3] = sp->combMul[3];
    fc->cadd.u[0] = sp->combAdd[0]; fc->cadd.u[1] = sp->combAdd[1];
    fc->cadd.u[2] = sp->combAdd[2]; fc->cadd.u[3] = sp->combAdd[3];
    fc->constAlphaW.m = gl_mmx_broadcast_alpha_w(sp->constAlpha);
}

#define GL_MMX_SPAN_GENERAL(sp, PIX_WRITE_OP) do { \
    uint32_t *cDst = (sp)->cDst; \
    uint32_t *zDst = (sp)->zDst; \
    const uint32_t *texPx = (sp)->texPx; \
    const uint32_t *wrapPx = (sp)->wrapPx; \
    const uint32_t *mortonPx = (sp)->mortonPx; \
    uint32_t wrapStride = (sp)->wrapStride; \
    uint32_t wMask = (sp)->wMask, hMask = (sp)->hMask; \
    uint8_t wShift = (sp)->wShift; \
    uint8_t colMode = (sp)->colMode; \
    uint8_t fogMode = (sp)->fogMode; \
    int n = (sp)->len, k; \
    int32_t z6 = (sp)->z6, dz6 = (sp)->dz6; \
    int32_t u16 = (sp)->u16, v16 = (sp)->v16, du16 = (sp)->du16, dv16 = (sp)->dv16; \
    int32_t fg16 = (sp)->fg16, dfg16 = (sp)->dfg16; \
    int isModG = (colMode == 2u); \
    int hasVFog = (fogMode == 2u); \
    int linear = ((sp)->linear != 0u); \
    IGFXGL_MMX_I32X2 bgU = { { (sp)->b16, (sp)->g16 } }; \
    IGFXGL_MMX_I32X2 arU = { { (sp)->r16, (sp)->a16 } }; \
    IGFXGL_MMX_I32X2 dbgU = { { (sp)->dbg[0], (sp)->dbg[1] } }; \
    IGFXGL_MMX_I32X2 darU = { { (sp)->dar[0], (sp)->dar[1] } }; \
    __m64 zero = _mm_setzero_si64(); \
    __m64 c255 = g_mmx255.m; \
    __m64 cmul = gl_mmx_load_u16x4((sp)->combMul); \
    __m64 cadd = gl_mmx_load_u16x4((sp)->combAdd); \
    __m64 mm_bg = bgU.m, mm_ar = arU.m, mm_dbg = dbgU.m, mm_dar = darU.m; \
    __m64 fogCol16 = hasVFog \
        ? _mm_unpacklo_pi8(_mm_cvtsi32_si64((int)(sp)->fogCol32), zero) \
        : zero; \
    if ((sp)->zMode == 2u) { \
        int isLess = (sp)->isLess; \
        for (k = 0; k < n; k++) { \
            uint32_t zu = (uint32_t)(z6 >> 6); \
            if (isLess ? (zu < zDst[k]) : (zu <= zDst[k])) { \
                __m64 _t = gl_mmx_shade_px(texPx, wrapPx, mortonPx, wrapStride, (uint32_t)u16, (uint32_t)v16, \
                                           wMask, hMask, wShift, colMode, fogMode, \
                                           cmul, cadd, mm_bg, mm_ar, fogCol16, fg16, zero, c255, linear); \
                zDst[k] = zu; \
                cDst[k] = (PIX_WRITE_OP(_t, cDst[k], zero, c255)); \
            } \
            z6 += dz6; u16 += du16; v16 += dv16; \
            if (isModG) { mm_bg = _mm_add_pi32(mm_bg, mm_dbg); mm_ar = _mm_add_pi32(mm_ar, mm_dar); } \
            if (hasVFog) fg16 += dfg16; \
        } \
    } else if ((sp)->zMode == 1u) { \
        int isLess = (sp)->isLess; \
        for (k = 0; k < n; k++) { \
            uint32_t zu = (uint32_t)(z6 >> 6); \
            if (isLess ? (zu < zDst[k]) : (zu <= zDst[k])) { \
                __m64 _t = gl_mmx_shade_px(texPx, wrapPx, mortonPx, wrapStride, (uint32_t)u16, (uint32_t)v16, \
                                           wMask, hMask, wShift, colMode, fogMode, \
                                           cmul, cadd, mm_bg, mm_ar, fogCol16, fg16, zero, c255, linear); \
                cDst[k] = (PIX_WRITE_OP(_t, cDst[k], zero, c255)); \
            } \
            z6 += dz6; u16 += du16; v16 += dv16; \
            if (isModG) { mm_bg = _mm_add_pi32(mm_bg, mm_dbg); mm_ar = _mm_add_pi32(mm_ar, mm_dar); } \
            if (hasVFog) fg16 += dfg16; \
        } \
    } else { \
        for (k = 0; k < n; k++) { \
            __m64 _t = gl_mmx_shade_px(texPx, wrapPx, mortonPx, wrapStride, (uint32_t)u16, (uint32_t)v16, \
                                       wMask, hMask, wShift, colMode, fogMode, \
                                       cmul, cadd, mm_bg, mm_ar, fogCol16, fg16, zero, c255, linear); \
            cDst[k] = (PIX_WRITE_OP(_t, cDst[k], zero, c255)); \
            u16 += du16; v16 += dv16; \
            if (isModG) { mm_bg = _mm_add_pi32(mm_bg, mm_dbg); mm_ar = _mm_add_pi32(mm_ar, mm_dar); } \
            if (hasVFog) fg16 += dfg16; \
        } \
    } \
} while (0)

#define GL_DEFINE_MMX_PRIMARY_FN(FN_NAME, BLEND_MODE_CONST, PIX_WRITE_OP) \
__attribute__((cold)) void FN_NAME(const IGFXGL_TEX_SPAN *sp) { \
    if (sp->zMode == 2u && sp->colMode <= 1u && sp->len > 0) { \
        IGFXGL_MMX_FAST_CTX fc; \
        uint8_t bm = sp->blendMode; \
        if (bm != 0u && bm != 6u && bm != 7u && bm != 8u && bm != 9u && bm != 1u) bm = (BLEND_MODE_CONST); \
        mmx_fill_fast_ctx(&fc, sp); \
        mmx_dispatch_flat_z2_fog(&fc, sp->combMul, sp->colMode, sp->fogCol32, \
                                 sp->fogMode, sp->fg16, sp->dfg16, \
                                 sp->cDst, sp->zDst, sp->len, \
                                 sp->z6, (uint32_t)sp->u16, (uint32_t)sp->v16, \
                                 (sp->linear != 0u), (sp->isLess != 0u), bm); \
    } else { \
        GL_MMX_SPAN_GENERAL(sp, PIX_WRITE_OP); \
    } \
    _mm_empty(); \
}

GL_DEFINE_MMX_PRIMARY_FN(igfxgl_span_tex_opaque_mmx, 0u, MMX_OP_OPAQUE)
GL_DEFINE_MMX_PRIMARY_FN(igfxgl_span_tex_blend7_mmx, 7u, gl_mmx_blend7)
GL_DEFINE_MMX_PRIMARY_FN(igfxgl_span_tex_blend1_mmx, 1u, gl_mmx_blend1)
#undef GL_DEFINE_MMX_PRIMARY_FN
#undef MMX_OP_OPAQUE

static __inline __attribute__((always_inline)) uint32_t gl_mmx_blend_other_px(
    uint8_t blendMode, __m64 src16, uint32_t dstPx, __m64 zero, __m64 c255)
{
    switch (blendMode) {
    case 2u: return gl_mmx_blend2(src16, dstPx, zero, c255);
    case 3u: return gl_mmx_blend3(src16, dstPx, zero, c255);
    case 4u: return gl_mmx_blend4(src16, dstPx, zero, c255);
    case 5u: return gl_mmx_blend5(src16, dstPx, zero, c255);
    default: return dstPx;
    }
}

__attribute__((cold)) void igfxgl_span_tex_blend_other_mmx(const IGFXGL_TEX_SPAN *sp)
{
    uint8_t bm = sp->blendMode;
    if (bm >= 2u && bm <= 5u) {
        #define MMX_BM_OTHER(SRC, DST, ZERO, C255) gl_mmx_blend_other_px(bm, (SRC), (DST), (ZERO), (C255))
        GL_MMX_SPAN_GENERAL(sp, MMX_BM_OTHER);
        #undef MMX_BM_OTHER
    }
    _mm_empty();
}
