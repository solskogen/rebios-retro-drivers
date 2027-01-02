/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * igfxgl_avx2.c - Runtime-gated 256-bit AVX2 + FMA3 8-wide fast kernels
 *
 * Targets Intel Gracemont (LattePanda Iota N150) when OS YMM context saving
 * is verified active (via WINSIMD YMM Context Guard on legacy Windows or
 * native OS XSAVE on Windows 7 SP1+).
 *
 * Every exported entry point executes _mm256_zeroupper() before returning so
 * callers compiled for SSE2/SSE4.1 or legacy x86 incur zero AVX-SSE transition
 * penalty.
 */
#include <immintrin.h>
#include "igfxgl_rast.h"
#include "igfxgl_math.h"

static __inline uint32_t avx2_f2u(float x)
{
    union { float f; uint32_t u; } v;
    v.f = x;
    return v.u;
}

static __inline int avx2_fabs_lt_u(float x, uint32_t maxBits)
{
    return (avx2_f2u(x) & 0x7FFFFFFFu) < maxBits;
}

static __inline float avx2_fabsf(float x)
{
    union { float f; uint32_t u; } v;
    v.f = x;
    v.u &= 0x7FFFFFFFu;
    return v.f;
}

static __inline int32_t avx2_ftoi_round(float x)
{
    return _mm_cvtss_si32(_mm_set_ss(x));
}

static __inline int32_t avx2_floori(float x)
{
    return _mm_cvtss_si32(_mm_floor_ss(_mm_setzero_ps(), _mm_set_ss(x)));
}

static __inline __m128 avx2_rcp_nr1_ss(__m128 x)
{
    __m128 r = _mm_rcp_ss(x);
    return _mm_mul_ss(r, _mm_fnmadd_ss(x, r, _mm_set_ss(2.0f)));
}

static __inline __m128 avx2_rcp_nr2_128(__m128 x)
{
    __m128 two = _mm_set1_ps(2.0f);
    __m128 r = _mm_rcp_ps(x);
    r = _mm_mul_ps(r, _mm_fnmadd_ps(x, r, two));
    return _mm_mul_ps(r, _mm_fnmadd_ps(x, r, two));
}

static __inline __m256 avx2_rcp_nr1_ps(__m256 x)
{
    __m256 two = _mm256_set1_ps(2.0f);
    __m256 r = _mm256_rcp_ps(x);
    return _mm256_mul_ps(r, _mm256_fnmadd_ps(x, r, two));
}

static __inline __m256 avx2_rcp_nr2_ps(__m256 x)
{
    __m256 two = _mm256_set1_ps(2.0f);
    __m256 r = _mm256_rcp_ps(x);
    r = _mm256_mul_ps(r, _mm256_fnmadd_ps(x, r, two));
    return _mm256_mul_ps(r, _mm256_fnmadd_ps(x, r, two));
}

static __inline float avx2_expf(float x)
{
    if (x < -80.0f) return 0.0f;
    if (x > 80.0f) return 1e34f;
    {
        float t = x * 1.4426950408889634f;
        int ip = avx2_floori(t);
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

static __inline uint32_t avx2_div255_swar(uint32_t x)
{
    return (x + 0x00010001u + ((x >> 8) & 0x00FF00FFu)) >> 8;
}

static __inline uint32_t avx2_apply_fog_fgi(uint32_t c, uint32_t fogRgb, uint32_t fgi)
{
    uint32_t inv, fogRB, fogG, rb, g;
    if (fgi >= 255u) return c;
    inv = 255u - fgi;
    fogRB = fogRgb & 0x00FF00FFu;
    fogG = (fogRgb >> 8) & 0xFFu;
    rb = avx2_div255_swar((c & 0x00FF00FFu) * fgi + fogRB * inv) & 0x00FF00FFu;
    g = gl_div255(((c >> 8) & 0xFFu) * fgi + fogG * inv) & 0xFFu;
    return (c & 0xFF000000u) | rb | (g << 8);
}

/* ---- 1. 256-Bit Clear & Copy -------------------------------------------- */

void igfxgl_clear_u32_avx2(uint32_t *dst, uint32_t val, uint32_t count)
{
    __m256i v = _mm256_set1_epi32((int)val);
    while (count > 0u && (((uintptr_t)dst) & 31u) != 0u) {
        *dst++ = val;
        count--;
    }
    if (count >= 4096u) {
        while (count >= 32u) {
            _mm256_stream_si256((__m256i *)(dst +  0), v);
            _mm256_stream_si256((__m256i *)(dst +  8), v);
            _mm256_stream_si256((__m256i *)(dst + 16), v);
            _mm256_stream_si256((__m256i *)(dst + 24), v);
            dst += 32;
            count -= 32u;
        }
        while (count >= 8u) {
            _mm256_stream_si256((__m256i *)dst, v);
            dst += 8;
            count -= 8u;
        }
        _mm_sfence();
    } else {
        while (count >= 32u) {
            _mm256_store_si256((__m256i *)(dst +  0), v);
            _mm256_store_si256((__m256i *)(dst +  8), v);
            _mm256_store_si256((__m256i *)(dst + 16), v);
            _mm256_store_si256((__m256i *)(dst + 24), v);
            dst += 32;
            count -= 32u;
        }
        while (count >= 8u) {
            _mm256_store_si256((__m256i *)dst, v);
            dst += 8;
            count -= 8u;
        }
    }
    while (count > 0u) {
        *dst++ = val;
        count--;
    }
    _mm256_zeroupper();
}

void igfxgl_copy_u32_avx2(uint32_t *dst, const uint32_t *src, uint32_t count)
{
    while (count > 0u && (((uintptr_t)dst) & 31u) != 0u) {
        *dst++ = *src++;
        count--;
    }
    if (count >= 16384u) {
        while (count >= 32u) {
            __m256i v0 = _mm256_loadu_si256((const __m256i *)(src +  0));
            __m256i v1 = _mm256_loadu_si256((const __m256i *)(src +  8));
            __m256i v2 = _mm256_loadu_si256((const __m256i *)(src + 16));
            __m256i v3 = _mm256_loadu_si256((const __m256i *)(src + 24));
            _mm256_stream_si256((__m256i *)(dst +  0), v0);
            _mm256_stream_si256((__m256i *)(dst +  8), v1);
            _mm256_stream_si256((__m256i *)(dst + 16), v2);
            _mm256_stream_si256((__m256i *)(dst + 24), v3);
            src += 32;
            dst += 32;
            count -= 32u;
        }
        while (count >= 8u) {
            _mm256_stream_si256((__m256i *)dst, _mm256_loadu_si256((const __m256i *)src));
            src += 8;
            dst += 8;
            count -= 8u;
        }
        _mm_sfence();
    } else {
        while (count >= 32u) {
            __m256i v0 = _mm256_loadu_si256((const __m256i *)(src +  0));
            __m256i v1 = _mm256_loadu_si256((const __m256i *)(src +  8));
            __m256i v2 = _mm256_loadu_si256((const __m256i *)(src + 16));
            __m256i v3 = _mm256_loadu_si256((const __m256i *)(src + 24));
            _mm256_store_si256((__m256i *)(dst +  0), v0);
            _mm256_store_si256((__m256i *)(dst +  8), v1);
            _mm256_store_si256((__m256i *)(dst + 16), v2);
            _mm256_store_si256((__m256i *)(dst + 24), v3);
            src += 32;
            dst += 32;
            count -= 32u;
        }
        while (count >= 8u) {
            _mm256_store_si256((__m256i *)dst, _mm256_loadu_si256((const __m256i *)src));
            src += 8;
            dst += 8;
            count -= 8u;
        }
    }
    while (count > 0u) {
        *dst++ = *src++;
        count--;
    }
    _mm256_zeroupper();
}

/* ---- 2. 8-Pixel-Wide AVX2 Triangle Leaf Rasterizers --------------------- */

static __inline uint32_t avx2_comb_px1(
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

static __inline uint32_t avx2_add_sat_px1(uint32_t dst, uint32_t src)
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

static __inline __m256i avx2_bcast_u64_256(uint64_t v)
{
    __m128i lo = _mm_set_epi32(0, 0, (int)(uint32_t)(v >> 32), (int)(uint32_t)v);
    lo = _mm_unpacklo_epi64(lo, lo);
    return _mm256_broadcastsi128_si256(lo);
}

static __inline __m256i avx2_morton_dilate8(__m256i x8, int needHi)
{
    if (needHi) {
        x8 = _mm256_and_si256(_mm256_or_si256(x8, _mm256_slli_epi32(x8, 8)), _mm256_set1_epi32(0x00FF00FF));
    }
    x8 = _mm256_and_si256(_mm256_or_si256(x8, _mm256_slli_epi32(x8, 4)), _mm256_set1_epi32(0x0F0F0F0F));
    x8 = _mm256_and_si256(_mm256_or_si256(x8, _mm256_slli_epi32(x8, 2)), _mm256_set1_epi32(0x33333333));
    x8 = _mm256_and_si256(_mm256_or_si256(x8, _mm256_slli_epi32(x8, 1)), _mm256_set1_epi32(0x55555555));
    return x8;
}

static __attribute__((noinline)) void avx2_leaf_zonly_less(IGFXGL_MMX_ASM_ARGS *a)
{
    const uint8_t *rc = a->rowCur;
    const uint8_t *re = a->rowEnd;
    const uint32_t stride = a->rowStride;
    const int32_t dz6 = a->dz6;
    const uint32_t dzU = (uint32_t)dz6;
    const __m256i zStep8 = _mm256_set1_epi32((int)(dzU * 8u));
    const __m256i zOff8 = _mm256_setr_epi32(
        0, (int)dzU, (int)(dzU * 2u), (int)(dzU * 3u),
        (int)(dzU * 4u), (int)(dzU * 5u), (int)(dzU * 6u), (int)(dzU * 7u));

    while (rc < re) {
        const IGFXGL_MMX_ASM_ROW *row = (const IGFXGL_MMX_ASM_ROW *)rc;
        uint32_t *zPtr = row->zDst;
        uint32_t *zEnd = row->zEnd;
        uint32_t z6U = (uint32_t)row->z6;
        __m256i z8 = _mm256_add_epi32(_mm256_set1_epi32((int)z6U), zOff8);

        while ((size_t)(zEnd - zPtr) >= 8u) {
            __m256i zCur8 = _mm256_srli_epi32(z8, 6);
            __m256i zBuf8 = _mm256_loadu_si256((const __m256i *)zPtr);
            __m256i pass = _mm256_cmpgt_epi32(zBuf8, zCur8);
            if (!_mm256_testz_si256(pass, pass)) {
                _mm256_storeu_si256((__m256i *)zPtr, _mm256_blendv_epi8(zBuf8, zCur8, pass));
            }
            z8 = _mm256_add_epi32(z8, zStep8);
            zPtr += 8;
            z6U += dzU * 8u;
        }
        if ((size_t)(zEnd - zPtr) >= 4u) {
            __m128i z4 = _mm256_castsi256_si128(z8);
            __m128i zCur4 = _mm_srli_epi32(z4, 6);
            __m128i zBuf4 = _mm_loadu_si128((const __m128i *)zPtr);
            __m128i pass4 = _mm_cmpgt_epi32(zBuf4, zCur4);
            if (!_mm_testz_si128(pass4, pass4)) {
                _mm_storeu_si128((__m128i *)zPtr, _mm_blendv_epi8(zBuf4, zCur4, pass4));
            }
            zPtr += 4;
            z6U += dzU * 4u;
        }
        while (zPtr < zEnd) {
            uint32_t zCur = z6U >> 6;
            if (zCur < *zPtr) {
                *zPtr = zCur;
            }
            z6U += dzU;
            zPtr++;
        }
        rc += stride;
    }
    _mm256_zeroupper();
}

static __attribute__((noinline)) void avx2_leaf_const_opaque_less(IGFXGL_MMX_ASM_ARGS *a)
{
    const uint8_t *rc = a->rowCur;
    const uint8_t *re = a->rowEnd;
    const uint32_t stride = a->rowStride;
    const uintptr_t cMinusZ = a->cMinusZ;
    const int32_t dz6 = a->dz6;
    const uint32_t dzU = (uint32_t)dz6;
    const uint32_t c32 = (uint32_t)a->extra;
    const __m256i cVec8 = _mm256_set1_epi32((int)c32);
    const __m256i zStep8 = _mm256_set1_epi32((int)(dzU * 8u));
    const __m256i zOff8 = _mm256_setr_epi32(
        0, (int)dzU, (int)(dzU * 2u), (int)(dzU * 3u),
        (int)(dzU * 4u), (int)(dzU * 5u), (int)(dzU * 6u), (int)(dzU * 7u));

    while (rc < re) {
        const IGFXGL_MMX_ASM_ROW *row = (const IGFXGL_MMX_ASM_ROW *)rc;
        uint32_t *zPtr = row->zDst;
        uint32_t *zEnd = row->zEnd;
        uint32_t *cPtr = (uint32_t *)((uintptr_t)zPtr + cMinusZ);
        uint32_t z6U = (uint32_t)row->z6;
        __m256i z8 = _mm256_add_epi32(_mm256_set1_epi32((int)z6U), zOff8);

        while ((size_t)(zEnd - zPtr) >= 8u) {
            __m256i zCur8 = _mm256_srli_epi32(z8, 6);
            __m256i zBuf8 = _mm256_loadu_si256((const __m256i *)zPtr);
            __m256i pass = _mm256_cmpgt_epi32(zBuf8, zCur8);
            int mask = _mm256_movemask_ps(_mm256_castsi256_ps(pass));
            if (mask == 0xFF) {
                _mm256_storeu_si256((__m256i *)cPtr, cVec8);
                _mm256_storeu_si256((__m256i *)zPtr, zCur8);
            } else if (mask != 0) {
                __m256i oldC = _mm256_loadu_si256((const __m256i *)cPtr);
                _mm256_storeu_si256((__m256i *)cPtr, _mm256_blendv_epi8(oldC, cVec8, pass));
                _mm256_storeu_si256((__m256i *)zPtr, _mm256_blendv_epi8(zBuf8, zCur8, pass));
            }
            z8 = _mm256_add_epi32(z8, zStep8);
            zPtr += 8;
            cPtr += 8;
            z6U += dzU * 8u;
        }
        if ((size_t)(zEnd - zPtr) >= 4u) {
            __m128i z4 = _mm256_castsi256_si128(z8);
            __m128i zCur4 = _mm_srli_epi32(z4, 6);
            __m128i zBuf4 = _mm_loadu_si128((const __m128i *)zPtr);
            __m128i pass4 = _mm_cmpgt_epi32(zBuf4, zCur4);
            if (!_mm_testz_si128(pass4, pass4)) {
                __m128i cVec4 = _mm256_castsi256_si128(cVec8);
                __m128i oldC4 = _mm_loadu_si128((const __m128i *)cPtr);
                _mm_storeu_si128((__m128i *)cPtr, _mm_blendv_epi8(oldC4, cVec4, pass4));
                _mm_storeu_si128((__m128i *)zPtr, _mm_blendv_epi8(zBuf4, zCur4, pass4));
            }
            zPtr += 4;
            cPtr += 4;
            z6U += dzU * 4u;
        }
        while (zPtr < zEnd) {
            uint32_t zCur = z6U >> 6;
            if (zCur < *zPtr) {
                *cPtr = c32;
                *zPtr = zCur;
            }
            z6U += dzU;
            zPtr++;
            cPtr++;
        }
        rc += stride;
    }
    _mm256_zeroupper();
}

static __inline __attribute__((always_inline)) void avx2_leaf_lin_body(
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
    const uint32_t dzU = (uint32_t)a->dz6;
    const uint32_t du16 = a->du16;
    const uint32_t dv16 = a->dv16;
    const __m256i zStep8 = _mm256_set1_epi32((int)(dzU * 8u));
    const __m256i zOff8 = _mm256_setr_epi32(
        0, (int)dzU, (int)(dzU * 2u), (int)(dzU * 3u),
        (int)(dzU * 4u), (int)(dzU * 5u), (int)(dzU * 6u), (int)(dzU * 7u));
    const __m256i uOff8 = _mm256_setr_epi32(
        0, (int)du16, (int)(du16 * 2u), (int)(du16 * 3u),
        (int)(du16 * 4u), (int)(du16 * 5u), (int)(du16 * 6u), (int)(du16 * 7u));
    const __m256i vOff8 = _mm256_setr_epi32(
        0, (int)dv16, (int)(dv16 * 2u), (int)(dv16 * 3u),
        (int)(dv16 * 4u), (int)(dv16 * 5u), (int)(dv16 * 6u), (int)(dv16 * 7u));
    const __m256i uStep8 = _mm256_set1_epi32((int)(du16 * 8u));
    const __m256i vStep8 = _mm256_set1_epi32((int)(dv16 * 8u));
    const __m256i vMask8 = _mm256_set1_epi32((int)vMask);
    const __m256i zero8 = _mm256_setzero_si256();
    __m256i cmul256 = _mm256_setzero_si256();
    __m256i cadd256 = _mm256_setzero_si256();
    uint16_t cm16[4] = { 0u, 0u, 0u, 0u };
    uint16_t ca16[4] = { 0u, 0u, 0u, 0u };

    if (!identComb && !isVrow) {
        uint64_t cm = a->cmul, ca = a->cadd;
        cmul256 = avx2_bcast_u64_256(cm);
        cadd256 = avx2_bcast_u64_256(ca);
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
        __m256i z8 = _mm256_add_epi32(_mm256_set1_epi32((int)z6U), zOff8);
        __m256i u8 = _mm256_add_epi32(_mm256_set1_epi32((int)u), uOff8);
        __m256i v8 = _mm256_add_epi32(_mm256_set1_epi32((int)v), vOff8);

        if (!identComb && isVrow) {
            const IGFXGL_MMX_ASM_VROW *vr = (const IGFXGL_MMX_ASM_VROW *)rc;
            uint64_t cm = vr->cmul, ca = vr->cadd;
            cmul256 = avx2_bcast_u64_256(cm);
            cadd256 = avx2_bcast_u64_256(ca);
            cm16[0] = (uint16_t)(cm & 0xFFFFu);
            cm16[1] = (uint16_t)((cm >> 16) & 0xFFFFu);
            cm16[2] = (uint16_t)((cm >> 32) & 0xFFFFu);
            cm16[3] = (uint16_t)((cm >> 48) & 0xFFFFu);
            ca16[0] = (uint16_t)(ca & 0xFFFFu);
            ca16[1] = (uint16_t)((ca >> 16) & 0xFFFFu);
            ca16[2] = (uint16_t)((ca >> 32) & 0xFFFFu);
            ca16[3] = (uint16_t)((ca >> 48) & 0xFFFFu);
        }

        while ((size_t)(zEnd - zPtr) >= 8u) {
            __m256i zCur8 = _mm256_srli_epi32(z8, 6);
            __m256i zBuf8 = _mm256_loadu_si256((const __m256i *)zPtr);
            __m256i pass = _mm256_cmpgt_epi32(zBuf8, zCur8);
            int mask = _mm256_movemask_ps(_mm256_castsi256_ps(pass));
            if (mask != 0) {
                __m256i idx8 = _mm256_or_si256(
                    _mm256_srli_epi32(u8, uShift),
                    _mm256_and_si256(_mm256_srli_epi32(v8, vShift), vMask8));
                __m256i t8 = _mm256_i32gather_epi32((const int *)tex, idx8, 4);
                __m256i src8;
                if (!identComb) {
                    /* In-lane unpacklo/hi_epi8 + in-lane packus_epi16 preserves all 8 lanes in-order! */
                    __m256i lo = _mm256_srli_epi16(
                        _mm256_add_epi16(_mm256_mullo_epi16(_mm256_unpacklo_epi8(t8, zero8), cmul256), cadd256), 8);
                    __m256i hi = _mm256_srli_epi16(
                        _mm256_add_epi16(_mm256_mullo_epi16(_mm256_unpackhi_epi8(t8, zero8), cmul256), cadd256), 8);
                    src8 = _mm256_packus_epi16(lo, hi);
                } else {
                    src8 = t8;
                }
                if (isAdd) {
                    __m256i dst8 = _mm256_loadu_si256((const __m256i *)cPtr);
                    if (mask == 0xFF) {
                        _mm256_storeu_si256((__m256i *)cPtr, _mm256_adds_epu8(dst8, src8));
                        _mm256_storeu_si256((__m256i *)zPtr, zCur8);
                    } else {
                        _mm256_storeu_si256((__m256i *)cPtr, _mm256_adds_epu8(dst8, _mm256_and_si256(src8, pass)));
                        _mm256_storeu_si256((__m256i *)zPtr, _mm256_blendv_epi8(zBuf8, zCur8, pass));
                    }
                } else if (mask == 0xFF) {
                    _mm256_storeu_si256((__m256i *)cPtr, src8);
                    _mm256_storeu_si256((__m256i *)zPtr, zCur8);
                } else {
                    __m256i oldC = _mm256_loadu_si256((const __m256i *)cPtr);
                    _mm256_storeu_si256((__m256i *)cPtr, _mm256_blendv_epi8(oldC, src8, pass));
                    _mm256_storeu_si256((__m256i *)zPtr, _mm256_blendv_epi8(zBuf8, zCur8, pass));
                }
            }
            u8 = _mm256_add_epi32(u8, uStep8);
            v8 = _mm256_add_epi32(v8, vStep8);
            z8 = _mm256_add_epi32(z8, zStep8);
            zPtr += 8;
            cPtr += 8;
            z6U += dzU * 8u;
            u += du16 * 8u;
            v += dv16 * 8u;
        }
        if ((size_t)(zEnd - zPtr) >= 4u) {
            __m128i z4 = _mm256_castsi256_si128(z8);
            __m128i zCur4 = _mm_srli_epi32(z4, 6);
            __m128i zBuf4 = _mm_loadu_si128((const __m128i *)zPtr);
            __m128i pass4 = _mm_cmpgt_epi32(zBuf4, zCur4);
            int mask4 = _mm_movemask_ps(_mm_castsi128_ps(pass4));
            if (mask4 != 0) {
                __m128i u4 = _mm256_castsi256_si128(u8);
                __m128i v4 = _mm256_castsi256_si128(v8);
                __m128i idx4 = _mm_or_si128(
                    _mm_srli_epi32(u4, uShift),
                    _mm_and_si128(_mm_srli_epi32(v4, vShift), _mm256_castsi256_si128(vMask8)));
                __m128i t4 = _mm_i32gather_epi32((const int *)tex, idx4, 4);
                __m128i src4;
                if (!identComb) {
                    __m128i cm4 = _mm256_castsi256_si128(cmul256);
                    __m128i ca4 = _mm256_castsi256_si128(cadd256);
                    __m128i lo = _mm_srli_epi16(
                        _mm_add_epi16(_mm_mullo_epi16(_mm_cvtepu8_epi16(t4), cm4), ca4), 8);
                    __m128i hi = _mm_srli_epi16(
                        _mm_add_epi16(_mm_mullo_epi16(_mm_cvtepu8_epi16(_mm_srli_si128(t4, 8)), cm4), ca4), 8);
                    src4 = _mm_packus_epi16(lo, hi);
                } else {
                    src4 = t4;
                }
                if (isAdd) {
                    __m128i dst4 = _mm_loadu_si128((const __m128i *)cPtr);
                    _mm_storeu_si128((__m128i *)cPtr, _mm_adds_epu8(dst4, _mm_and_si128(src4, pass4)));
                    _mm_storeu_si128((__m128i *)zPtr, _mm_blendv_epi8(zBuf4, zCur4, pass4));
                } else {
                    __m128i oldC = _mm_loadu_si128((const __m128i *)cPtr);
                    _mm_storeu_si128((__m128i *)cPtr, _mm_blendv_epi8(oldC, src4, pass4));
                    _mm_storeu_si128((__m128i *)zPtr, _mm_blendv_epi8(zBuf4, zCur4, pass4));
                }
            }
            zPtr += 4;
            cPtr += 4;
            z6U += dzU * 4u;
            u += du16 * 4u;
            v += dv16 * 4u;
        }
        while (zPtr < zEnd) {
            uint32_t zCur = z6U >> 6;
            if (zCur < *zPtr) {
                uint32_t t = tex[((v >> vShift) & vMask) | (u >> uShift)];
                uint32_t s = identComb ? t : avx2_comb_px1(t, cm16, ca16);
                *cPtr = isAdd ? avx2_add_sat_px1(*cPtr, s) : s;
                *zPtr = zCur;
            }
            u += du16;
            v += dv16;
            z6U += dzU;
            zPtr++;
            cPtr++;
        }
        rc += stride;
    }
    _mm256_zeroupper();
}

static __inline __attribute__((always_inline)) void avx2_leaf_mort_sq_body(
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
    const uint32_t dzU = (uint32_t)a->dz6;
    const uint32_t wMask = a->wMask;
    const uint32_t du16 = a->du16;
    const uint32_t dv16 = a->dv16;
    const __m256i zStep8 = _mm256_set1_epi32((int)(dzU * 8u));
    const __m256i zOff8 = _mm256_setr_epi32(
        0, (int)dzU, (int)(dzU * 2u), (int)(dzU * 3u),
        (int)(dzU * 4u), (int)(dzU * 5u), (int)(dzU * 6u), (int)(dzU * 7u));
    const __m256i uOff8 = _mm256_setr_epi32(
        0, (int)du16, (int)(du16 * 2u), (int)(du16 * 3u),
        (int)(du16 * 4u), (int)(du16 * 5u), (int)(du16 * 6u), (int)(du16 * 7u));
    const __m256i vOff8 = _mm256_setr_epi32(
        0, (int)dv16, (int)(dv16 * 2u), (int)(dv16 * 3u),
        (int)(dv16 * 4u), (int)(dv16 * 5u), (int)(dv16 * 6u), (int)(dv16 * 7u));
    const __m256i uStep8 = _mm256_set1_epi32((int)(du16 * 8u));
    const __m256i vStep8 = _mm256_set1_epi32((int)(dv16 * 8u));
    const __m256i zero8 = _mm256_setzero_si256();
    __m256i cmul256 = _mm256_setzero_si256();
    __m256i cadd256 = _mm256_setzero_si256();
    uint16_t cm16[4] = { 0u, 0u, 0u, 0u };
    uint16_t ca16[4] = { 0u, 0u, 0u, 0u };

    if (!identComb && !isVrow) {
        uint64_t cm = a->cmul, ca = a->cadd;
        cmul256 = avx2_bcast_u64_256(cm);
        cadd256 = avx2_bcast_u64_256(ca);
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
        __m256i z8 = _mm256_add_epi32(_mm256_set1_epi32((int)z6U), zOff8);
        __m256i u8 = _mm256_add_epi32(_mm256_set1_epi32((int)u), uOff8);
        __m256i v8 = _mm256_add_epi32(_mm256_set1_epi32((int)v), vOff8);

        if (!identComb && isVrow) {
            const IGFXGL_MMX_ASM_VROW *vr = (const IGFXGL_MMX_ASM_VROW *)rc;
            uint64_t cm = vr->cmul, ca = vr->cadd;
            cmul256 = avx2_bcast_u64_256(cm);
            cadd256 = avx2_bcast_u64_256(ca);
            cm16[0] = (uint16_t)(cm & 0xFFFFu);
            cm16[1] = (uint16_t)((cm >> 16) & 0xFFFFu);
            cm16[2] = (uint16_t)((cm >> 32) & 0xFFFFu);
            cm16[3] = (uint16_t)((cm >> 48) & 0xFFFFu);
            ca16[0] = (uint16_t)(ca & 0xFFFFu);
            ca16[1] = (uint16_t)((ca >> 16) & 0xFFFFu);
            ca16[2] = (uint16_t)((ca >> 32) & 0xFFFFu);
            ca16[3] = (uint16_t)((ca >> 48) & 0xFFFFu);
        }

        while ((size_t)(zEnd - zPtr) >= 8u) {
            __m256i zCur8 = _mm256_srli_epi32(z8, 6);
            __m256i zBuf8 = _mm256_loadu_si256((const __m256i *)zPtr);
            __m256i pass = _mm256_cmpgt_epi32(zBuf8, zCur8);
            int mask = _mm256_movemask_ps(_mm256_castsi256_ps(pass));
            if (mask != 0) {
                __m256i mx8 = avx2_morton_dilate8(_mm256_srli_epi32(u8, mShift), needHi);
                __m256i my8 = avx2_morton_dilate8(_mm256_srli_epi32(v8, mShift), needHi);
                __m256i idx8 = _mm256_or_si256(mx8, _mm256_slli_epi32(my8, 1));
                __m256i t8 = _mm256_i32gather_epi32((const int *)tex, idx8, 4);
                __m256i src8;
                if (!identComb) {
                    __m256i lo = _mm256_srli_epi16(
                        _mm256_add_epi16(_mm256_mullo_epi16(_mm256_unpacklo_epi8(t8, zero8), cmul256), cadd256), 8);
                    __m256i hi = _mm256_srli_epi16(
                        _mm256_add_epi16(_mm256_mullo_epi16(_mm256_unpackhi_epi8(t8, zero8), cmul256), cadd256), 8);
                    src8 = _mm256_packus_epi16(lo, hi);
                } else {
                    src8 = t8;
                }
                if (isAdd) {
                    __m256i dst8 = _mm256_loadu_si256((const __m256i *)cPtr);
                    if (mask == 0xFF) {
                        _mm256_storeu_si256((__m256i *)cPtr, _mm256_adds_epu8(dst8, src8));
                        _mm256_storeu_si256((__m256i *)zPtr, zCur8);
                    } else {
                        _mm256_storeu_si256((__m256i *)cPtr, _mm256_adds_epu8(dst8, _mm256_and_si256(src8, pass)));
                        _mm256_storeu_si256((__m256i *)zPtr, _mm256_blendv_epi8(zBuf8, zCur8, pass));
                    }
                } else if (mask == 0xFF) {
                    _mm256_storeu_si256((__m256i *)cPtr, src8);
                    _mm256_storeu_si256((__m256i *)zPtr, zCur8);
                } else {
                    __m256i oldC = _mm256_loadu_si256((const __m256i *)cPtr);
                    _mm256_storeu_si256((__m256i *)cPtr, _mm256_blendv_epi8(oldC, src8, pass));
                    _mm256_storeu_si256((__m256i *)zPtr, _mm256_blendv_epi8(zBuf8, zCur8, pass));
                }
            }
            u8 = _mm256_add_epi32(u8, uStep8);
            v8 = _mm256_add_epi32(v8, vStep8);
            z8 = _mm256_add_epi32(z8, zStep8);
            zPtr += 8;
            cPtr += 8;
            z6U += dzU * 8u;
            u += du16 * 8u;
            v += dv16 * 8u;
        }
        while (zPtr < zEnd) {
            uint32_t zCur = z6U >> 6;
            if (zCur < *zPtr) {
                uint32_t t = tex[igfxgl_morton10[(u >> mShift) & wMask] |
                                 (igfxgl_morton10[(v >> mShift) & wMask] << 1)];
                uint32_t s = identComb ? t : avx2_comb_px1(t, cm16, ca16);
                *cPtr = isAdd ? avx2_add_sat_px1(*cPtr, s) : s;
                *zPtr = zCur;
            }
            u += du16;
            v += dv16;
            z6U += dzU;
            zPtr++;
            cPtr++;
        }
        rc += stride;
    }
    _mm256_zeroupper();
}

static __inline __attribute__((always_inline)) void avx2_leaf_gen_body(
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
    const uint32_t dzU = (uint32_t)a->dz6;
    const uint32_t wMask = a->wMask;
    const uint32_t hMask = a->hMask;
    const uint32_t wShift = a->wShift;
    const uint32_t du16 = a->du16;
    const uint32_t dv16 = a->dv16;
    const __m256i zStep8 = _mm256_set1_epi32((int)(dzU * 8u));
    const __m256i zOff8 = _mm256_setr_epi32(
        0, (int)dzU, (int)(dzU * 2u), (int)(dzU * 3u),
        (int)(dzU * 4u), (int)(dzU * 5u), (int)(dzU * 6u), (int)(dzU * 7u));
    const __m256i uOff8 = _mm256_setr_epi32(
        0, (int)du16, (int)(du16 * 2u), (int)(du16 * 3u),
        (int)(du16 * 4u), (int)(du16 * 5u), (int)(du16 * 6u), (int)(du16 * 7u));
    const __m256i vOff8 = _mm256_setr_epi32(
        0, (int)dv16, (int)(dv16 * 2u), (int)(dv16 * 3u),
        (int)(dv16 * 4u), (int)(dv16 * 5u), (int)(dv16 * 6u), (int)(dv16 * 7u));
    const __m256i uStep8 = _mm256_set1_epi32((int)(du16 * 8u));
    const __m256i vStep8 = _mm256_set1_epi32((int)(dv16 * 8u));
    const __m256i wMask8 = _mm256_set1_epi32((int)wMask);
    const __m256i hMask8 = _mm256_set1_epi32((int)hMask);
    const __m256i negOne8 = _mm256_set1_epi32(-1);
    const __m256i zero8 = _mm256_setzero_si256();
    __m256i cmul256 = _mm256_setzero_si256();
    __m256i cadd256 = _mm256_setzero_si256();
    uint16_t cm16[4] = { 0u, 0u, 0u, 0u };
    uint16_t ca16[4] = { 0u, 0u, 0u, 0u };

    if (!identComb && !isVrow) {
        uint64_t cm = a->cmul, ca = a->cadd;
        cmul256 = avx2_bcast_u64_256(cm);
        cadd256 = avx2_bcast_u64_256(ca);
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
        __m256i z8 = _mm256_add_epi32(_mm256_set1_epi32((int)z6U), zOff8);
        __m256i u8 = _mm256_add_epi32(_mm256_set1_epi32((int)u), uOff8);
        __m256i v8 = _mm256_add_epi32(_mm256_set1_epi32((int)v), vOff8);

        if (!identComb && isVrow) {
            const IGFXGL_MMX_ASM_VROW *vr = (const IGFXGL_MMX_ASM_VROW *)rc;
            uint64_t cm = vr->cmul, ca = vr->cadd;
            cmul256 = avx2_bcast_u64_256(cm);
            cadd256 = avx2_bcast_u64_256(ca);
            cm16[0] = (uint16_t)(cm & 0xFFFFu);
            cm16[1] = (uint16_t)((cm >> 16) & 0xFFFFu);
            cm16[2] = (uint16_t)((cm >> 32) & 0xFFFFu);
            cm16[3] = (uint16_t)((cm >> 48) & 0xFFFFu);
            ca16[0] = (uint16_t)(ca & 0xFFFFu);
            ca16[1] = (uint16_t)((ca >> 16) & 0xFFFFu);
            ca16[2] = (uint16_t)((ca >> 32) & 0xFFFFu);
            ca16[3] = (uint16_t)((ca >> 48) & 0xFFFFu);
        }

        while ((size_t)(zEnd - zPtr) >= 8u) {
            __m256i zCur8 = _mm256_srai_epi32(z8, 6);
            __m256i zBuf8 = _mm256_loadu_si256((const __m256i *)zPtr);
            __m256i pass = _mm256_and_si256(_mm256_cmpgt_epi32(zBuf8, zCur8),
                                            _mm256_cmpgt_epi32(zCur8, negOne8));
            int mask = _mm256_movemask_ps(_mm256_castsi256_ps(pass));
            if (mask != 0) {
                __m256i tx8 = _mm256_and_si256(_mm256_srli_epi32(u8, 16), wMask8);
                __m256i ty8 = _mm256_and_si256(_mm256_srli_epi32(v8, 16), hMask8);
                __m256i idx8 = useMorton
                    ? _mm256_or_si256(avx2_morton_dilate8(tx8, 1),
                                      _mm256_slli_epi32(avx2_morton_dilate8(ty8, 1), 1))
                    : _mm256_or_si256(tx8, _mm256_slli_epi32(ty8, (int)wShift));
                __m256i t8 = _mm256_i32gather_epi32((const int *)tex, idx8, 4);
                __m256i src8;
                if (!identComb) {
                    __m256i lo = _mm256_srli_epi16(
                        _mm256_add_epi16(_mm256_mullo_epi16(_mm256_unpacklo_epi8(t8, zero8), cmul256), cadd256), 8);
                    __m256i hi = _mm256_srli_epi16(
                        _mm256_add_epi16(_mm256_mullo_epi16(_mm256_unpackhi_epi8(t8, zero8), cmul256), cadd256), 8);
                    src8 = _mm256_packus_epi16(lo, hi);
                } else {
                    src8 = t8;
                }
                if (isAdd) {
                    __m256i dst8 = _mm256_loadu_si256((const __m256i *)cPtr);
                    if (mask == 0xFF) {
                        _mm256_storeu_si256((__m256i *)cPtr, _mm256_adds_epu8(dst8, src8));
                        _mm256_storeu_si256((__m256i *)zPtr, zCur8);
                    } else {
                        _mm256_storeu_si256((__m256i *)cPtr, _mm256_adds_epu8(dst8, _mm256_and_si256(src8, pass)));
                        _mm256_storeu_si256((__m256i *)zPtr, _mm256_blendv_epi8(zBuf8, zCur8, pass));
                    }
                } else if (mask == 0xFF) {
                    _mm256_storeu_si256((__m256i *)cPtr, src8);
                    _mm256_storeu_si256((__m256i *)zPtr, zCur8);
                } else {
                    __m256i oldC = _mm256_loadu_si256((const __m256i *)cPtr);
                    _mm256_storeu_si256((__m256i *)cPtr, _mm256_blendv_epi8(oldC, src8, pass));
                    _mm256_storeu_si256((__m256i *)zPtr, _mm256_blendv_epi8(zBuf8, zCur8, pass));
                }
            }
            u8 = _mm256_add_epi32(u8, uStep8);
            v8 = _mm256_add_epi32(v8, vStep8);
            z8 = _mm256_add_epi32(z8, zStep8);
            zPtr += 8;
            cPtr += 8;
            z6U += dzU * 8u;
            u += du16 * 8u;
            v += dv16 * 8u;
        }
        while (zPtr < zEnd) {
            uint32_t zCur = (uint32_t)((int32_t)z6U >> 6);
            if (zCur < *zPtr) {
                uint32_t t = useMorton
                    ? tex[igfxgl_morton10[(u >> 16) & wMask] | (igfxgl_morton10[(v >> 16) & hMask] << 1)]
                    : tex[(((v >> 16) & hMask) << wShift) | ((u >> 16) & wMask)];
                uint32_t s = identComb ? t : avx2_comb_px1(t, cm16, ca16);
                *cPtr = isAdd ? avx2_add_sat_px1(*cPtr, s) : s;
                *zPtr = zCur;
            }
            u += du16;
            v += dv16;
            z6U += dzU;
            zPtr++;
            cPtr++;
        }
        rc += stride;
    }
    _mm256_zeroupper();
}

#define AVX2_DEF_LIN(name, isAdd, identComb, uSh, vSh, vMsk) \
    static __attribute__((noinline)) void name(IGFXGL_MMX_ASM_ARGS *a) { \
        avx2_leaf_lin_body(a, (isAdd), (identComb), (uSh), (vSh), (vMsk)); \
    }
#define AVX2_DEF_MORT(name, isAdd, identComb, mSh, needHi) \
    static __attribute__((noinline)) void name(IGFXGL_MMX_ASM_ARGS *a) { \
        avx2_leaf_mort_sq_body(a, (isAdd), (identComb), (mSh), (needHi)); \
    }

AVX2_DEF_LIN(avx2_leaf_add_lin2048_less,       1, 0, 21, 10, 2047u << 11)
AVX2_DEF_LIN(avx2_leaf_add_lin1024_less,       1, 0, 22, 12, 1023u << 10)
AVX2_DEF_LIN(avx2_leaf_add_lin512_less,        1, 0, 23, 14,  511u << 9)
AVX2_DEF_LIN(avx2_leaf_add_lin256_less,        1, 0, 24, 16,  255u << 8)
AVX2_DEF_LIN(avx2_leaf_add_lin128_less,        1, 0, 25, 18,  127u << 7)
AVX2_DEF_LIN(avx2_leaf_add_lin64_less,         1, 0, 26, 20,   63u << 6)
AVX2_DEF_LIN(avx2_leaf_add_lin32_less,         1, 0, 27, 22,   31u << 5)
AVX2_DEF_LIN(avx2_leaf_add_lin16_less,         1, 0, 28, 24,   15u << 4)
AVX2_DEF_LIN(avx2_leaf_add_lin8_less,          1, 0, 29, 26,    7u << 3)
AVX2_DEF_LIN(avx2_leaf_add_lin4_less,          1, 0, 30, 28,    3u << 2)
AVX2_DEF_LIN(avx2_leaf_add_lin2048_nc_less,    1, 1, 21, 10, 2047u << 11)
AVX2_DEF_LIN(avx2_leaf_add_lin1024_nc_less,    1, 1, 22, 12, 1023u << 10)
AVX2_DEF_LIN(avx2_leaf_add_lin512_nc_less,     1, 1, 23, 14,  511u << 9)
AVX2_DEF_LIN(avx2_leaf_add_lin256_nc_less,     1, 1, 24, 16,  255u << 8)
AVX2_DEF_LIN(avx2_leaf_add_lin128_nc_less,     1, 1, 25, 18,  127u << 7)
AVX2_DEF_LIN(avx2_leaf_add_lin64_nc_less,      1, 1, 26, 20,   63u << 6)
AVX2_DEF_LIN(avx2_leaf_add_lin32_nc_less,      1, 1, 27, 22,   31u << 5)
AVX2_DEF_LIN(avx2_leaf_add_lin16_nc_less,      1, 1, 28, 24,   15u << 4)
AVX2_DEF_LIN(avx2_leaf_add_lin8_nc_less,       1, 1, 29, 26,    7u << 3)
AVX2_DEF_LIN(avx2_leaf_add_lin4_nc_less,       1, 1, 30, 28,    3u << 2)
AVX2_DEF_LIN(avx2_leaf_opaque_lin2048_less,    0, 0, 21, 10, 2047u << 11)
AVX2_DEF_LIN(avx2_leaf_opaque_lin1024_less,    0, 0, 22, 12, 1023u << 10)
AVX2_DEF_LIN(avx2_leaf_opaque_lin512_less,     0, 0, 23, 14,  511u << 9)
AVX2_DEF_LIN(avx2_leaf_opaque_lin256_less,     0, 0, 24, 16,  255u << 8)
AVX2_DEF_LIN(avx2_leaf_opaque_lin128_less,     0, 0, 25, 18,  127u << 7)
AVX2_DEF_LIN(avx2_leaf_opaque_lin64_less,      0, 0, 26, 20,   63u << 6)
AVX2_DEF_LIN(avx2_leaf_opaque_lin32_less,      0, 0, 27, 22,   31u << 5)
AVX2_DEF_LIN(avx2_leaf_opaque_lin16_less,      0, 0, 28, 24,   15u << 4)
AVX2_DEF_LIN(avx2_leaf_opaque_lin8_less,       0, 0, 29, 26,    7u << 3)
AVX2_DEF_LIN(avx2_leaf_opaque_lin4_less,       0, 0, 30, 28,    3u << 2)
AVX2_DEF_LIN(avx2_leaf_opaque_lin2048_nc_less, 0, 1, 21, 10, 2047u << 11)
AVX2_DEF_LIN(avx2_leaf_opaque_lin1024_nc_less, 0, 1, 22, 12, 1023u << 10)
AVX2_DEF_LIN(avx2_leaf_opaque_lin512_nc_less,  0, 1, 23, 14,  511u << 9)
AVX2_DEF_LIN(avx2_leaf_opaque_lin256_nc_less,  0, 1, 24, 16,  255u << 8)
AVX2_DEF_LIN(avx2_leaf_opaque_lin128_nc_less,  0, 1, 25, 18,  127u << 7)
AVX2_DEF_LIN(avx2_leaf_opaque_lin64_nc_less,   0, 1, 26, 20,   63u << 6)
AVX2_DEF_LIN(avx2_leaf_opaque_lin32_nc_less,   0, 1, 27, 22,   31u << 5)
AVX2_DEF_LIN(avx2_leaf_opaque_lin16_nc_less,   0, 1, 28, 24,   15u << 4)
AVX2_DEF_LIN(avx2_leaf_opaque_lin8_nc_less,    0, 1, 29, 26,    7u << 3)
AVX2_DEF_LIN(avx2_leaf_opaque_lin4_nc_less,    0, 1, 30, 28,    3u << 2)

AVX2_DEF_MORT(avx2_leaf_add_mort2048_less,       1, 0, 21, 1)
AVX2_DEF_MORT(avx2_leaf_add_mort1024_less,       1, 0, 22, 1)
AVX2_DEF_MORT(avx2_leaf_add_mort512_less,        1, 0, 23, 1)
AVX2_DEF_MORT(avx2_leaf_add_mort256_less,        1, 0, 24, 0)
AVX2_DEF_MORT(avx2_leaf_add_mort2048_nc_less,    1, 1, 21, 1)
AVX2_DEF_MORT(avx2_leaf_add_mort1024_nc_less,    1, 1, 22, 1)
AVX2_DEF_MORT(avx2_leaf_add_mort512_nc_less,     1, 1, 23, 1)
AVX2_DEF_MORT(avx2_leaf_add_mort256_nc_less,     1, 1, 24, 0)
AVX2_DEF_MORT(avx2_leaf_opaque_mort2048_less,    0, 0, 21, 1)
AVX2_DEF_MORT(avx2_leaf_opaque_mort1024_less,    0, 0, 22, 1)
AVX2_DEF_MORT(avx2_leaf_opaque_mort512_less,     0, 0, 23, 1)
AVX2_DEF_MORT(avx2_leaf_opaque_mort256_less,     0, 0, 24, 0)
AVX2_DEF_MORT(avx2_leaf_opaque_mort2048_nc_less, 0, 1, 21, 1)
AVX2_DEF_MORT(avx2_leaf_opaque_mort1024_nc_less, 0, 1, 22, 1)
AVX2_DEF_MORT(avx2_leaf_opaque_mort512_nc_less,  0, 1, 23, 1)
AVX2_DEF_MORT(avx2_leaf_opaque_mort256_nc_less,  0, 1, 24, 0)

#undef AVX2_DEF_MORT
#undef AVX2_DEF_LIN

static __attribute__((noinline)) void avx2_leaf_add_gen_less(IGFXGL_MMX_ASM_ARGS *a) {
    avx2_leaf_gen_body(a, 1, 0, 0);
}
static __attribute__((noinline)) void avx2_leaf_add_gen_nc_less(IGFXGL_MMX_ASM_ARGS *a) {
    avx2_leaf_gen_body(a, 1, 1, 0);
}
static __attribute__((noinline)) void avx2_leaf_opaque_gen_less(IGFXGL_MMX_ASM_ARGS *a) {
    avx2_leaf_gen_body(a, 0, 0, 0);
}
static __attribute__((noinline)) void avx2_leaf_opaque_gen_nc_less(IGFXGL_MMX_ASM_ARGS *a) {
    avx2_leaf_gen_body(a, 0, 1, 0);
}
static __attribute__((noinline)) void avx2_leaf_add_morton_gen_less(IGFXGL_MMX_ASM_ARGS *a) {
    avx2_leaf_gen_body(a, 1, 0, 1);
}
static __attribute__((noinline)) void avx2_leaf_add_morton_gen_nc_less(IGFXGL_MMX_ASM_ARGS *a) {
    avx2_leaf_gen_body(a, 1, 1, 1);
}
static __attribute__((noinline)) void avx2_leaf_opaque_morton_gen_less(IGFXGL_MMX_ASM_ARGS *a) {
    avx2_leaf_gen_body(a, 0, 0, 1);
}
static __attribute__((noinline)) void avx2_leaf_opaque_morton_gen_nc_less(IGFXGL_MMX_ASM_ARGS *a) {
    avx2_leaf_gen_body(a, 0, 1, 1);
}

igfxgl_leaf_fn_t igfxgl_avx2_pick_leaf(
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
            return avx2_leaf_zonly_less;
        }
        if (isZeroRgb && (blendMode == 0u || blendMode == 6u) && opaqueA) {
            *outUvShift = 0u;
            return avx2_leaf_const_opaque_less;
        }
    }
    if (blendMode == 0u || blendMode == 6u || blendMode == 8u) {
        if (useMorton) {
            if (zNonNeg && wMask == hMask) {
                if (wMask == 2047u) {
                    *outUvShift = 5u;
                    if (identComb) return (blendMode == 8u) ? avx2_leaf_add_mort2048_nc_less : avx2_leaf_opaque_mort2048_nc_less;
                    return (blendMode == 8u) ? avx2_leaf_add_mort2048_less : avx2_leaf_opaque_mort2048_less;
                }
                if (wMask == 1023u) {
                    *outUvShift = 6u;
                    if (identComb) return (blendMode == 8u) ? avx2_leaf_add_mort1024_nc_less : avx2_leaf_opaque_mort1024_nc_less;
                    return (blendMode == 8u) ? avx2_leaf_add_mort1024_less : avx2_leaf_opaque_mort1024_less;
                }
                if (wMask == 511u) {
                    *outUvShift = 7u;
                    if (identComb) return (blendMode == 8u) ? avx2_leaf_add_mort512_nc_less : avx2_leaf_opaque_mort512_nc_less;
                    return (blendMode == 8u) ? avx2_leaf_add_mort512_less : avx2_leaf_opaque_mort512_less;
                }
                if (wMask == 255u) {
                    *outUvShift = 8u;
                    if (identComb) return (blendMode == 8u) ? avx2_leaf_add_mort256_nc_less : avx2_leaf_opaque_mort256_nc_less;
                    return (blendMode == 8u) ? avx2_leaf_add_mort256_less : avx2_leaf_opaque_mort256_less;
                }
            }
            *outUvShift = 0u;
            if (identComb) return (blendMode == 8u) ? avx2_leaf_add_morton_gen_nc_less : avx2_leaf_opaque_morton_gen_nc_less;
            return (blendMode == 8u) ? avx2_leaf_add_morton_gen_less : avx2_leaf_opaque_morton_gen_less;
        }
        if (zNonNeg && wMask == hMask) {
            if (wMask == 2047u) {
                *outUvShift = 5u;
                if (identComb) return (blendMode == 8u) ? avx2_leaf_add_lin2048_nc_less : avx2_leaf_opaque_lin2048_nc_less;
                return (blendMode == 8u) ? avx2_leaf_add_lin2048_less : avx2_leaf_opaque_lin2048_less;
            }
            if (wMask == 1023u) {
                *outUvShift = 6u;
                if (identComb) return (blendMode == 8u) ? avx2_leaf_add_lin1024_nc_less : avx2_leaf_opaque_lin1024_nc_less;
                return (blendMode == 8u) ? avx2_leaf_add_lin1024_less : avx2_leaf_opaque_lin1024_less;
            }
            if (wMask == 511u) {
                *outUvShift = 7u;
                if (identComb) return (blendMode == 8u) ? avx2_leaf_add_lin512_nc_less : avx2_leaf_opaque_lin512_nc_less;
                return (blendMode == 8u) ? avx2_leaf_add_lin512_less : avx2_leaf_opaque_lin512_less;
            }
            if (wMask == 255u) {
                *outUvShift = 8u;
                if (identComb) return (blendMode == 8u) ? avx2_leaf_add_lin256_nc_less : avx2_leaf_opaque_lin256_nc_less;
                return (blendMode == 8u) ? avx2_leaf_add_lin256_less : avx2_leaf_opaque_lin256_less;
            }
            if (wMask == 127u) {
                *outUvShift = 9u;
                if (identComb) return (blendMode == 8u) ? avx2_leaf_add_lin128_nc_less : avx2_leaf_opaque_lin128_nc_less;
                return (blendMode == 8u) ? avx2_leaf_add_lin128_less : avx2_leaf_opaque_lin128_less;
            }
            if (wMask == 63u) {
                *outUvShift = 10u;
                if (identComb) return (blendMode == 8u) ? avx2_leaf_add_lin64_nc_less : avx2_leaf_opaque_lin64_nc_less;
                return (blendMode == 8u) ? avx2_leaf_add_lin64_less : avx2_leaf_opaque_lin64_less;
            }
            if (wMask == 31u) {
                *outUvShift = 11u;
                if (identComb) return (blendMode == 8u) ? avx2_leaf_add_lin32_nc_less : avx2_leaf_opaque_lin32_nc_less;
                return (blendMode == 8u) ? avx2_leaf_add_lin32_less : avx2_leaf_opaque_lin32_less;
            }
            if (wMask == 15u) {
                *outUvShift = 12u;
                if (identComb) return (blendMode == 8u) ? avx2_leaf_add_lin16_nc_less : avx2_leaf_opaque_lin16_nc_less;
                return (blendMode == 8u) ? avx2_leaf_add_lin16_less : avx2_leaf_opaque_lin16_less;
            }
            if (wMask == 7u) {
                *outUvShift = 13u;
                if (identComb) return (blendMode == 8u) ? avx2_leaf_add_lin8_nc_less : avx2_leaf_opaque_lin8_nc_less;
                return (blendMode == 8u) ? avx2_leaf_add_lin8_less : avx2_leaf_opaque_lin8_less;
            }
            if (wMask == 3u) {
                *outUvShift = 14u;
                if (identComb) return (blendMode == 8u) ? avx2_leaf_add_lin4_nc_less : avx2_leaf_opaque_lin4_nc_less;
                return (blendMode == 8u) ? avx2_leaf_add_lin4_less : avx2_leaf_opaque_lin4_less;
            }
        }
        *outUvShift = 0u;
        if (identComb) return (blendMode == 8u) ? avx2_leaf_add_gen_nc_less : avx2_leaf_opaque_gen_nc_less;
        return (blendMode == 8u) ? avx2_leaf_add_gen_less : avx2_leaf_opaque_gen_less;
    }
    return NULL;
}

/* ---- 3. 8-Pixel-Wide AVX2 Untextured Flat & Gouraud Strip Rasterizer ---- */

static __inline int32_t avx2_clamp_c8(int32_t v16)
{
    int32_t c = v16 >> 16;
    if (c < 0) return 0;
    if (c > 255) return 255;
    return c;
}

static __attribute__((noinline)) uint32_t avx2_raster_pre_untex_flat(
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
    uint32_t flatPx = pt->fogCol32, dzU, triPxSum = 0u;
    int twoLeft = (pt->flags & IGFXGL_PREF_TWO_LEFT) != 0u;
    int isLess = (pt->isLess != 0u);
    __m256i cFlat8, zOff8, zStep8, one8;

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
    dzU = (uint32_t)dz6Dx;
    z6Row = pt->z6Anchor + dy * dz6Dy;
    cFlat8 = _mm256_set1_epi32((int)flatPx);
    zOff8 = _mm256_setr_epi32(
        0, (int)dzU, (int)(dzU * 2u), (int)(dzU * 3u),
        (int)(dzU * 4u), (int)(dzU * 5u), (int)(dzU * 6u), (int)(dzU * 7u));
    zStep8 = _mm256_set1_epi32((int)(dzU * 8u));
    one8 = _mm256_set1_epi32(1);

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
            uint32_t z6U = (uint32_t)(z6Row + (xStart - xRef) * dz6Dx);
            uint32_t *zd = zRow + xStart;
            uint32_t *cd = cRow + xStart;
            int32_t x = 0;
            triPxSum += (uint32_t)len;
            if (len >= 8) {
                __m256i z8 = _mm256_add_epi32(_mm256_set1_epi32((int)z6U), zOff8);
                for (; x + 8 <= len; x += 8) {
                    __m256i zCur8 = _mm256_srli_epi32(z8, 6);
                    __m256i zBuf8 = _mm256_loadu_si256((const __m256i *)(zd + x));
                    __m256i pass = isLess ? _mm256_cmpgt_epi32(zBuf8, zCur8)
                                          : _mm256_cmpgt_epi32(_mm256_add_epi32(zBuf8, one8), zCur8);
                    int mask = _mm256_movemask_ps(_mm256_castsi256_ps(pass));
                    if (mask == 0xFF) {
                        _mm256_storeu_si256((__m256i *)(zd + x), zCur8);
                        _mm256_storeu_si256((__m256i *)(cd + x), cFlat8);
                    } else if (mask != 0) {
                        __m256i oldC = _mm256_loadu_si256((const __m256i *)(cd + x));
                        _mm256_storeu_si256((__m256i *)(zd + x), _mm256_blendv_epi8(zBuf8, zCur8, pass));
                        _mm256_storeu_si256((__m256i *)(cd + x), _mm256_blendv_epi8(oldC, cFlat8, pass));
                    }
                    z8 = _mm256_add_epi32(z8, zStep8);
                }
                z6U += (uint32_t)x * dzU;
            }
            for (; x < len; x++) {
                uint32_t zu = z6U >> 6;
                if (isLess ? (zu < zd[x]) : (zu <= zd[x])) {
                    zd[x] = zu;
                    cd[x] = flatPx;
                }
                z6U += dzU;
            }
        }
        zRow += fbStride;
        cRow += fbStride;
        z6Row += dz6Dy;
    }
    _mm256_zeroupper();
    return triPxSum;
}

uint32_t igfxgl_avx2_raster_pre_untex_strip(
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
    uint32_t constAMask = 0u, dzU, drU, dgU, dbU, daU = 0u, triPxSum = 0u;
    int twoLeft, isLess, unifA;
    const __m256i one8 = _mm256_set1_epi32(1);
    const __m256i shufBgra8 = _mm256_broadcastsi128_si256(
        _mm_setr_epi8(0, 4, 8, 12,  1, 5, 9, 13,  2, 6, 10, 14,  3, 7, 11, 15));
    __m256i zOff8, zStep8, rOff8, rStep8, gOff8, gStep8, bOff8, bStep8;
    __m256i aOff8 = _mm256_setzero_si256(), aStep8 = _mm256_setzero_si256(), aConst8 = _mm256_setzero_si256();

    if (pt->kind != IGFXGL_PREK_GOURAUD_UNTEX) {
        return avx2_raster_pre_untex_flat(pt, fb, clipL, clipT, clipR, clipB);
    }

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
    dzU = (uint32_t)dz6Dx;
    z6Row = pt->z6Anchor + dy * dz6Dy;
    zOff8 = _mm256_setr_epi32(
        0, (int)dzU, (int)(dzU * 2u), (int)(dzU * 3u),
        (int)(dzU * 4u), (int)(dzU * 5u), (int)(dzU * 6u), (int)(dzU * 7u));
    zStep8 = _mm256_set1_epi32((int)(dzU * 8u));

    dr16Dx = (int32_t)pt->du16Dx; dr16Dy = (int32_t)pt->du16Dy; drU = (uint32_t)dr16Dx;
    dg16Dx = (int32_t)pt->dv16Dx; dg16Dy = (int32_t)pt->dv16Dy; dgU = (uint32_t)dg16Dx;
    db16Dx = pt->dfg16Dx;          db16Dy = pt->dfg16Dy;          dbU = (uint32_t)db16Dx;
    r16Row = (int32_t)pt->u16Anchor + dy * dr16Dy;
    g16Row = (int32_t)pt->v16Anchor + dy * dg16Dy;
    b16Row = pt->fg16Anchor + dy * db16Dy;
    rOff8 = _mm256_setr_epi32(
        0, (int)drU, (int)(drU * 2u), (int)(drU * 3u),
        (int)(drU * 4u), (int)(drU * 5u), (int)(drU * 6u), (int)(drU * 7u));
    rStep8 = _mm256_set1_epi32((int)(drU * 8u));
    gOff8 = _mm256_setr_epi32(
        0, (int)dgU, (int)(dgU * 2u), (int)(dgU * 3u),
        (int)(dgU * 4u), (int)(dgU * 5u), (int)(dgU * 6u), (int)(dgU * 7u));
    gStep8 = _mm256_set1_epi32((int)(dgU * 8u));
    bOff8 = _mm256_setr_epi32(
        0, (int)dbU, (int)(dbU * 2u), (int)(dbU * 3u),
        (int)(dbU * 4u), (int)(dbU * 5u), (int)(dbU * 6u), (int)(dbU * 7u));
    bStep8 = _mm256_set1_epi32((int)(dbU * 8u));
    if (unifA) {
        constAMask = pt->fogCol32 & 0xFF000000u;
        aConst8 = _mm256_set1_epi32((int)(constAMask >> 24));
    } else {
        da16Dx = (int32_t)pt->hMask; da16Dy = (int32_t)pt->fogCol32; daU = (uint32_t)da16Dx;
        a16Row = (int32_t)pt->wMask + dy * da16Dy;
        aOff8 = _mm256_setr_epi32(
            0, (int)daU, (int)(daU * 2u), (int)(daU * 3u),
            (int)(daU * 4u), (int)(daU * 5u), (int)(daU * 6u), (int)(daU * 7u));
        aStep8 = _mm256_set1_epi32((int)(daU * 8u));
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
            if (len >= 8) {
                __m256i z8 = _mm256_add_epi32(_mm256_set1_epi32((int)z6U), zOff8);
                __m256i r8 = _mm256_add_epi32(_mm256_set1_epi32(rr), rOff8);
                __m256i g8 = _mm256_add_epi32(_mm256_set1_epi32(gg), gOff8);
                __m256i b8 = _mm256_add_epi32(_mm256_set1_epi32(bb), bOff8);
                __m256i a8 = unifA ? aConst8 : _mm256_add_epi32(_mm256_set1_epi32(aa), aOff8);
                for (; x + 8 <= len; x += 8) {
                    __m256i zCur8 = _mm256_srli_epi32(z8, 6);
                    __m256i zBuf8 = _mm256_loadu_si256((const __m256i *)(zd + x));
                    __m256i pass = isLess ? _mm256_cmpgt_epi32(zBuf8, zCur8)
                                          : _mm256_cmpgt_epi32(_mm256_add_epi32(zBuf8, one8), zCur8);
                    int mask = _mm256_movemask_ps(_mm256_castsi256_ps(pass));
                    if (mask != 0) {
                        /* In-lane packs_epi32 + packus_epi16 + shuffle_epi8 packs all 8 BGRA pixels in-order! */
                        __m256i bi = _mm256_srai_epi32(b8, 16);
                        __m256i gi = _mm256_srai_epi32(g8, 16);
                        __m256i ri = _mm256_srai_epi32(r8, 16);
                        __m256i ai = unifA ? aConst8 : _mm256_srai_epi32(a8, 16);
                        __m256i all8 = _mm256_packus_epi16(_mm256_packs_epi32(bi, gi),
                                                           _mm256_packs_epi32(ri, ai));
                        __m256i pix8 = _mm256_shuffle_epi8(all8, shufBgra8);
                        if (mask == 0xFF) {
                            _mm256_storeu_si256((__m256i *)(zd + x), zCur8);
                            _mm256_storeu_si256((__m256i *)(cd + x), pix8);
                        } else {
                            __m256i oldC = _mm256_loadu_si256((const __m256i *)(cd + x));
                            _mm256_storeu_si256((__m256i *)(zd + x), _mm256_blendv_epi8(zBuf8, zCur8, pass));
                            _mm256_storeu_si256((__m256i *)(cd + x), _mm256_blendv_epi8(oldC, pix8, pass));
                        }
                    }
                    z8 = _mm256_add_epi32(z8, zStep8);
                    r8 = _mm256_add_epi32(r8, rStep8);
                    g8 = _mm256_add_epi32(g8, gStep8);
                    b8 = _mm256_add_epi32(b8, bStep8);
                    if (!unifA) a8 = _mm256_add_epi32(a8, aStep8);
                }
                z6U += (uint32_t)x * dzU;
                rr += x * dr16Dx;
                gg += x * dg16Dx;
                bb += x * db16Dx;
                if (!unifA) aa += x * da16Dx;
            }
            for (; x < len; x++) {
                uint32_t zu = z6U >> 6;
                if (isLess ? (zu < zd[x]) : (zu <= zd[x])) {
                    uint32_t am = unifA ? constAMask : ((uint32_t)avx2_clamp_c8(aa) << 24);
                    zd[x] = zu;
                    cd[x] = am |
                            ((uint32_t)avx2_clamp_c8(rr) << 16) |
                            ((uint32_t)avx2_clamp_c8(gg) << 8) |
                            (uint32_t)avx2_clamp_c8(bb);
                }
                z6U += dzU;
                rr += dr16Dx; gg += dg16Dx; bb += db16Dx;
                if (!unifA) aa += da16Dx;
            }
        }
        zRow += fbStride; cRow += fbStride;
        z6Row += dz6Dy;
        r16Row += dr16Dy; g16Row += dg16Dy; b16Row += db16Dy;
        if (!unifA) a16Row += da16Dy;
    }
    _mm256_zeroupper();
    return triPxSum;
}

/* ---- 4. 8-Vertex-Wide AVX2 + FMA3 SoA Vertex Transforms ----------------- */

void igfxgl_xform_tri_pos_range_avx2(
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
    const __m256 m0  = _mm256_set1_ps(mvp[0]),  m4  = _mm256_set1_ps(mvp[4]),  m8  = _mm256_set1_ps(mvp[8]),  m12 = _mm256_set1_ps(mvp[12]);
    const __m256 m1  = _mm256_set1_ps(mvp[1]),  m5  = _mm256_set1_ps(mvp[5]),  m9  = _mm256_set1_ps(mvp[9]),  m13 = _mm256_set1_ps(mvp[13]);
    const __m256 m2  = _mm256_set1_ps(mvp[2]),  m6  = _mm256_set1_ps(mvp[6]),  m10 = _mm256_set1_ps(mvp[10]), m14 = _mm256_set1_ps(mvp[14]);
    const __m256 m3  = _mm256_set1_ps(mvp[3]),  m7  = _mm256_set1_ps(mvp[7]),  m11 = _mm256_set1_ps(mvp[11]), m15 = _mm256_set1_ps(mvp[15]);
    const __m256 absMask8 = _mm256_castsi256_ps(_mm256_set1_epi32(0x7FFFFFFF));
    const __m256 minCw8 = _mm256_set1_ps(1e-9f);
    const __m256 maxCw8 = _mm256_set1_ps(1e38f);
    const __m256 zero8 = _mm256_setzero_ps();
    const __m256 one8 = _mm256_set1_ps(1.0f);
    const __m256 zMax8 = _mm256_set1_ps(16777215.0f);
    const __m256 vpScaleX8 = _mm256_set1_ps(p->vpScaleX), vpBiasX8 = _mm256_set1_ps(p->vpBiasX);
    const __m256 negVpScaleY8 = _mm256_set1_ps(-p->vpScaleY), vpBiasY8 = _mm256_set1_ps(p->vpBiasY);
    const __m256 zScale8 = _mm256_set1_ps(p->zScale), zBias8 = _mm256_set1_ps(p->zBias);
    const __m256 offL8 = _mm256_set1_ps(0.4995f), offH8 = _mm256_set1_ps(0.5005f);
    const __m256 fbW8 = _mm256_set1_ps((float)fb->width), fbH8 = _mm256_set1_ps((float)fb->height);
    const __m256i zeroI8 = _mm256_setzero_si256();
    const __m128 c0 = _mm_loadu_ps(&mvp[0]), c1 = _mm_loadu_ps(&mvp[4]);
    const __m128 c2 = _mm_loadu_ps(&mvp[8]), c3 = _mm_loadu_ps(&mvp[12]);
    const __m128 absMask4 = _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF));
    const __m128 minCwSs = _mm_set_ss(1e-9f), maxCwSs = _mm_set_ss(1e38f);
    const __m128 zero4 = _mm_setzero_ps(), zeroSs = _mm_setzero_ps(), oneSs = _mm_set_ss(1.0f), zMaxSs = _mm_set_ss(16777215.0f);
    const __m128 vpScaleVec = _mm_setr_ps(p->vpScaleX, -p->vpScaleY, p->zScale, 0.0f);
    const __m128 vpBiasVec  = _mm_setr_ps(p->vpBiasX, p->vpBiasY, p->zBias, 0.0f);
    const __m128 boxOffVec = _mm_setr_ps(0.4995f, 0.4995f, 0.5005f, 0.5005f);
    const __m128 boxMaxVec = _mm_setr_ps((float)fb->width, (float)fb->height,
                                         (float)fb->width, (float)fb->height);
    const __m128i boxSignVec = _mm_setr_epi16(1, 1, -1, -1, 1, 1, -1, -1);
    const __m128i clipBoxVec = _mm_set1_epi16(-16384);
    const int needEyeZ = (p->fogEnable != 0 || p->needEyePos != 0);
    const float mv2 = mv[2], mv6 = mv[6], mv10 = mv[10], mv14 = mv[14];
    const __m256 mv2_8 = _mm256_set1_ps(mv2), mv6_8 = _mm256_set1_ps(mv6);
    const __m256 mv10_8 = _mm256_set1_ps(mv10), mv14_8 = _mm256_set1_ps(mv14);
    uint32_t i = start, end = start + count;

    while (end - i >= 8u) {
        __m256 vx8 = _mm256_setr_ps(pos[i + 0u].x, pos[i + 1u].x, pos[i + 2u].x, pos[i + 3u].x,
                                    pos[i + 4u].x, pos[i + 5u].x, pos[i + 6u].x, pos[i + 7u].x);
        __m256 vy8 = _mm256_setr_ps(pos[i + 0u].y, pos[i + 1u].y, pos[i + 2u].y, pos[i + 3u].y,
                                    pos[i + 4u].y, pos[i + 5u].y, pos[i + 6u].y, pos[i + 7u].y);
        __m256 vz8 = _mm256_setr_ps(pos[i + 0u].z, pos[i + 1u].z, pos[i + 2u].z, pos[i + 3u].z,
                                    pos[i + 4u].z, pos[i + 5u].z, pos[i + 6u].z, pos[i + 7u].z);
        __m256 cx8 = _mm256_fmadd_ps(m0, vx8, _mm256_fmadd_ps(m4, vy8, _mm256_fmadd_ps(m8,  vz8, m12)));
        __m256 cy8 = _mm256_fmadd_ps(m1, vx8, _mm256_fmadd_ps(m5, vy8, _mm256_fmadd_ps(m9,  vz8, m13)));
        __m256 cz8 = _mm256_fmadd_ps(m2, vx8, _mm256_fmadd_ps(m6, vy8, _mm256_fmadd_ps(m10, vz8, m14)));
        __m256 cw8 = _mm256_fmadd_ps(m3, vx8, _mm256_fmadd_ps(m7, vy8, _mm256_fmadd_ps(m11, vz8, m15)));

        if (allInside ||
            _mm256_movemask_ps(_mm256_and_ps(
                _mm256_and_ps(_mm256_cmp_ps(cw8, minCw8, _CMP_GT_OQ),
                              _mm256_cmp_ps(cw8, maxCw8, _CMP_LT_OQ)),
                _mm256_and_ps(_mm256_cmp_ps(_mm256_and_ps(cx8, absMask8), cw8, _CMP_LE_OQ),
                              _mm256_and_ps(_mm256_cmp_ps(_mm256_and_ps(cy8, absMask8), cw8, _CMP_LE_OQ),
                                            _mm256_cmp_ps(_mm256_and_ps(cz8, absMask8), cw8, _CMP_LE_OQ))))) == 0xFF) {
            __m256 iw8 = avx2_rcp_nr2_ps(cw8);
            __m256 sx8 = _mm256_fmadd_ps(_mm256_mul_ps(cx8, iw8), vpScaleX8, vpBiasX8);
            __m256 sy8 = _mm256_fmadd_ps(_mm256_mul_ps(cy8, iw8), negVpScaleY8, vpBiasY8);
            __m256 dz8 = _mm256_min_ps(_mm256_max_ps(_mm256_fmadd_ps(_mm256_mul_ps(cz8, iw8), zScale8, zBias8), zero8), one8);
            __m256 sz8 = _mm256_mul_ps(dz8, zMax8);
            float ezArr[8] = { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };
            uint32_t k;

            if (outBox) {
                __m256i xL8 = _mm256_cvttps_epi32(_mm256_min_ps(_mm256_max_ps(_mm256_add_ps(sx8, offL8), zero8), fbW8));
                __m256i yL8 = _mm256_cvttps_epi32(_mm256_min_ps(_mm256_max_ps(_mm256_add_ps(sy8, offL8), zero8), fbH8));
                __m256i xH8 = _mm256_sub_epi32(zeroI8, _mm256_cvttps_epi32(_mm256_min_ps(_mm256_max_ps(_mm256_add_ps(sx8, offH8), zero8), fbW8)));
                __m256i yH8 = _mm256_sub_epi32(zeroI8, _mm256_cvttps_epi32(_mm256_min_ps(_mm256_max_ps(_mm256_add_ps(sy8, offH8), zero8), fbH8)));
                __m256i xyL = _mm256_packs_epi32(xL8, yL8);
                __m256i xyH = _mm256_packs_epi32(xH8, yH8);
                __m256i pL = _mm256_unpacklo_epi16(xyL, _mm256_srli_si256(xyL, 8));
                __m256i pH = _mm256_unpacklo_epi16(xyH, _mm256_srli_si256(xyH, 8));
                __m256i b01_45 = _mm256_unpacklo_epi32(pL, pH);
                __m256i b23_67 = _mm256_unpackhi_epi32(pL, pH);
                _mm_storeu_si128((__m128i *)&outBox[i + 0u], _mm256_castsi256_si128(b01_45));
                _mm_storeu_si128((__m128i *)&outBox[i + 2u], _mm256_castsi256_si128(b23_67));
                _mm_storeu_si128((__m128i *)&outBox[i + 4u], _mm256_extracti128_si256(b01_45, 1));
                _mm_storeu_si128((__m128i *)&outBox[i + 6u], _mm256_extracti128_si256(b23_67, 1));
            }
            {
                __m256 t0 = _mm256_unpacklo_ps(sx8, sy8);
                __m256 t1 = _mm256_unpackhi_ps(sx8, sy8);
                __m256 t2 = _mm256_unpacklo_ps(sz8, iw8);
                __m256 t3 = _mm256_unpackhi_ps(sz8, iw8);
                __m256 v04 = _mm256_shuffle_ps(t0, t2, 0x44);
                __m256 v15 = _mm256_shuffle_ps(t0, t2, 0xEE);
                __m256 v26 = _mm256_shuffle_ps(t1, t3, 0x44);
                __m256 v37 = _mm256_shuffle_ps(t1, t3, 0xEE);
                _mm_storeu_ps(&outPos[i + 0u].sx, _mm256_castps256_ps128(v04));
                _mm_storeu_ps(&outPos[i + 1u].sx, _mm256_castps256_ps128(v15));
                _mm_storeu_ps(&outPos[i + 2u].sx, _mm256_castps256_ps128(v26));
                _mm_storeu_ps(&outPos[i + 3u].sx, _mm256_castps256_ps128(v37));
                _mm_storeu_ps(&outPos[i + 4u].sx, _mm256_extractf128_ps(v04, 1));
                _mm_storeu_ps(&outPos[i + 5u].sx, _mm256_extractf128_ps(v15, 1));
                _mm_storeu_ps(&outPos[i + 6u].sx, _mm256_extractf128_ps(v26, 1));
                _mm_storeu_ps(&outPos[i + 7u].sx, _mm256_extractf128_ps(v37, 1));
            }
            if (needEyeZ) {
                __m256 ez8 = _mm256_fmadd_ps(mv2_8, vx8, _mm256_fmadd_ps(mv6_8, vy8, _mm256_fmadd_ps(mv10_8, vz8, mv14_8)));
                _mm256_storeu_ps(ezArr, ez8);
            }
            for (k = 0u; k < 8u; k++) {
                outPos[i + k].eyeZ = ezArr[k];
                outPos[i + k].outcode = 0u;
            }
            i += 8u;
            continue;
        }
        {
            uint32_t stop = i + 8u;
            for (; i < stop; i++) {
                float x = pos[i].x, y = pos[i].y, z = pos[i].z;
                __m128 cl = _mm_fmadd_ps(c0, _mm_set1_ps(x), _mm_fmadd_ps(c1, _mm_set1_ps(y), _mm_fmadd_ps(c2, _mm_set1_ps(z), c3)));
                __m128 cw = _mm_shuffle_ps(cl, cl, 0xFF);
                uint32_t o = 0u;
                if (!(_mm_comigt_ss(cw, minCwSs) &&
                      _mm_comilt_ss(cw, maxCwSs) &&
                      _mm_movemask_ps(_mm_cmple_ps(_mm_and_ps(cl, absMask4), cw)) == 0xF)) {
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
                    __m128 iw = avx2_rcp_nr2_128(cw);
                    __m128 scr = _mm_fmadd_ps(_mm_mul_ps(cl, _mm_shuffle_ps(iw, iw, 0x00)), vpScaleVec, vpBiasVec);
                    __m128 dz = _mm_min_ss(_mm_max_ss(_mm_shuffle_ps(scr, scr, 0xAA), zeroSs), oneSs);
                    outPos[i].sx = _mm_cvtss_f32(scr);
                    outPos[i].sy = _mm_cvtss_f32(_mm_shuffle_ps(scr, scr, 0x55));
                    outPos[i].sz = _mm_cvtss_f32(_mm_mul_ss(dz, zMaxSs));
                    outPos[i].invW = _mm_cvtss_f32(iw);
                    outPos[i].eyeZ = needEyeZ ? (mv2 * x + mv6 * y + mv10 * z + mv14) : 0.0f;
                    if (outBox) {
                        __m128 bv = _mm_min_ps(_mm_max_ps(_mm_add_ps(_mm_shuffle_ps(scr, scr, 0x44), boxOffVec),
                                                          zero4), boxMaxVec);
                        __m128i bi16 = _mm_mullo_epi16(_mm_packs_epi32(_mm_cvttps_epi32(bv), _mm_setzero_si128()), boxSignVec);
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
        __m128 cl = _mm_fmadd_ps(c0, _mm_set1_ps(x), _mm_fmadd_ps(c1, _mm_set1_ps(y), _mm_fmadd_ps(c2, _mm_set1_ps(z), c3)));
        __m128 cw = _mm_shuffle_ps(cl, cl, 0xFF);
        uint32_t o = 0u;
        if (!allInside &&
            !(_mm_comigt_ss(cw, minCwSs) &&
              _mm_comilt_ss(cw, maxCwSs) &&
              _mm_movemask_ps(_mm_cmple_ps(_mm_and_ps(cl, absMask4), cw)) == 0xF)) {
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
            __m128 iw = avx2_rcp_nr2_128(cw);
            __m128 scr = _mm_fmadd_ps(_mm_mul_ps(cl, _mm_shuffle_ps(iw, iw, 0x00)), vpScaleVec, vpBiasVec);
            __m128 dz = _mm_min_ss(_mm_max_ss(_mm_shuffle_ps(scr, scr, 0xAA), zeroSs), oneSs);
            outPos[i].sx = _mm_cvtss_f32(scr);
            outPos[i].sy = _mm_cvtss_f32(_mm_shuffle_ps(scr, scr, 0x55));
            outPos[i].sz = _mm_cvtss_f32(_mm_mul_ss(dz, zMaxSs));
            outPos[i].invW = _mm_cvtss_f32(iw);
            outPos[i].eyeZ = needEyeZ ? (mv2 * x + mv6 * y + mv10 * z + mv14) : 0.0f;
            if (outBox) {
                __m128 bv = _mm_min_ps(_mm_max_ps(_mm_add_ps(_mm_shuffle_ps(scr, scr, 0x44), boxOffVec),
                                                  zero4), boxMaxVec);
                __m128i bi16 = _mm_mullo_epi16(_mm_packs_epi32(_mm_cvttps_epi32(bv), _mm_setzero_si128()), boxSignVec);
                _mm_storel_epi64((__m128i *)outBox[i].b, bi16);
            }
        } else {
            _mm_storeu_ps(&outPos[i].sx, zero4);
            outPos[i].eyeZ = 0.0f;
            if (outBox) _mm_storel_epi64((__m128i *)outBox[i].b, clipBoxVec);
        }
    }
    _mm256_zeroupper();
}

static __attribute__((noinline)) void avx2_xform_line_vert_slow(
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
    uint32_t ucw = avx2_f2u(vcw);
    uint32_t oc = 0u;
    if (vcx < -vcw) oc |= 1u;
    if (vcx >  vcw) oc |= 2u;
    if (vcy < -vcw) oc |= 4u;
    if (vcy >  vcw) oc |= 8u;
    if (vcz < -vcw) oc |= 16u;
    if (vcz >  vcw) oc |= 32u;
    if (oc == 0u) {
        float invW = ((ucw & 0x7FFFFFFFu) > 0x3089705Fu)
            ? _mm_cvtss_f32(avx2_rcp_nr2_128(_mm_set_ss(vcw)))
            : 0.0f;
        float sx = vpBiasX + vcx * invW * vpScaleX;
        float sy = vpBiasY - vcy * invW * vpScaleY;
        float dz = gl_clampf(zBias + vcz * invW * zScale, 0.0f, 1.0f);
        float sz = dz * 16777215.0f;
        int32_t x16 = avx2_ftoi_round(sx * 65536.0f);
        int32_t y16 = avx2_ftoi_round(sy * 65536.0f);
        int32_t z6 = avx2_ftoi_round(sz * 64.0f) + 32;
        int32_t xp = x16 >> 16, yp = y16 >> 16;
        if (hasFog) {
            float eyeZ = mv[2] * x + mv[6] * y + mv[10] * z + mv[14];
            float c = avx2_fabsf(eyeZ);
            float f = 1.0f;
            if (fogMode == IGFXGL_LINEAR) {
                f = gl_clampf((fogEnd - c) * invFogSpan, 0.0f, 1.0f);
            } else if (fogMode == IGFXGL_EXP) {
                f = gl_clampf(avx2_expf(-fogDensity * c), 0.0f, 1.0f);
            } else if (fogMode == IGFXGL_EXP2) {
                float d = fogDensity * c;
                f = gl_clampf(avx2_expf(-(d * d)), 0.0f, 1.0f);
            }
            if (f < 1.0f) {
                uint32_t fgi = (uint32_t)gl_clampi(avx2_ftoi_round(f * 255.0f), 0, 255);
                col = avx2_apply_fog_fgi(col, fogRgb, fgi);
            }
        }
        if (xp >= clipL && xp < clipR && yp >= 0 && yp < fbH &&
            (uint32_t)z6 <= 0x3FFFFFFFu &&
            avx2_fabs_lt_u(sx, 0x45800000u) && avx2_fabs_lt_u(sy, 0x45800000u)) {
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

void igfxgl_xform_line_verts_range_avx2(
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
    const float invFogSpan = (avx2_fabsf(fogSpan) > 1e-6f)
        ? _mm_cvtss_f32(avx2_rcp_nr1_ss(_mm_set_ss(fogSpan)))
        : 0.0f;
    const int32_t clipL = fb->clipL, clipR = fb->clipR, fbH = fb->height;
    const __m256 absMask8 = _mm256_castsi256_ps(_mm256_set1_epi32(0x7FFFFFFF));
    const __m256 minCw8 = _mm256_set1_ps(1e-9f);
    const __m256 maxCw8 = _mm256_set1_ps(1e38f);
    const __m256 zero8 = _mm256_setzero_ps();
    const __m256 one8 = _mm256_set1_ps(1.0f);
    const __m256 maxScr8 = _mm256_set1_ps(4096.0f);
    const __m256 scale64k = _mm256_set1_ps(65536.0f);
    const __m256 scaleZ6 = _mm256_set1_ps(16777215.0f * 64.0f);
    uint32_t i = start, end = start + count;

    if (!hasFog || fogMode == IGFXGL_LINEAR) {
        const __m256 m0  = _mm256_set1_ps(mvp[0]),  m4  = _mm256_set1_ps(mvp[4]),  m8  = _mm256_set1_ps(mvp[8]),  m12 = _mm256_set1_ps(mvp[12]);
        const __m256 m1  = _mm256_set1_ps(mvp[1]),  m5  = _mm256_set1_ps(mvp[5]),  m9  = _mm256_set1_ps(mvp[9]),  m13 = _mm256_set1_ps(mvp[13]);
        const __m256 m2  = _mm256_set1_ps(mvp[2]),  m6  = _mm256_set1_ps(mvp[6]),  m10 = _mm256_set1_ps(mvp[10]), m14 = _mm256_set1_ps(mvp[14]);
        const __m256 m3  = _mm256_set1_ps(mvp[3]),  m7  = _mm256_set1_ps(mvp[7]),  m11 = _mm256_set1_ps(mvp[11]), m15 = _mm256_set1_ps(mvp[15]);
        const __m256 mv2_8 = _mm256_set1_ps(mv[2]), mv6_8 = _mm256_set1_ps(mv[6]);
        const __m256 mv10_8 = _mm256_set1_ps(mv[10]), mv14_8 = _mm256_set1_ps(mv[14]);
        const __m256 fogEnd8 = _mm256_set1_ps(fogEnd);
        const __m256 invSpan8 = _mm256_set1_ps(invFogSpan);
        const __m256 s255_8 = _mm256_set1_ps(255.0f);
        while (end - i >= 8u) {
            __m256 vx8 = _mm256_setr_ps(verts[i + 0u].x, verts[i + 1u].x, verts[i + 2u].x, verts[i + 3u].x,
                                        verts[i + 4u].x, verts[i + 5u].x, verts[i + 6u].x, verts[i + 7u].x);
            __m256 vy8 = _mm256_setr_ps(verts[i + 0u].y, verts[i + 1u].y, verts[i + 2u].y, verts[i + 3u].y,
                                        verts[i + 4u].y, verts[i + 5u].y, verts[i + 6u].y, verts[i + 7u].y);
            __m256 vz8 = _mm256_setr_ps(verts[i + 0u].z, verts[i + 1u].z, verts[i + 2u].z, verts[i + 3u].z,
                                        verts[i + 4u].z, verts[i + 5u].z, verts[i + 6u].z, verts[i + 7u].z);
            __m256 cx8 = _mm256_fmadd_ps(m0, vx8, _mm256_fmadd_ps(m4, vy8, _mm256_fmadd_ps(m8,  vz8, m12)));
            __m256 cy8 = _mm256_fmadd_ps(m1, vx8, _mm256_fmadd_ps(m5, vy8, _mm256_fmadd_ps(m9,  vz8, m13)));
            __m256 cz8 = _mm256_fmadd_ps(m2, vx8, _mm256_fmadd_ps(m6, vy8, _mm256_fmadd_ps(m10, vz8, m14)));
            __m256 cw8 = _mm256_fmadd_ps(m3, vx8, _mm256_fmadd_ps(m7, vy8, _mm256_fmadd_ps(m11, vz8, m15)));
            __m256 ok8 = _mm256_and_ps(
                _mm256_and_ps(_mm256_cmp_ps(cw8, minCw8, _CMP_GT_OQ),
                              _mm256_cmp_ps(cw8, maxCw8, _CMP_LT_OQ)),
                _mm256_and_ps(_mm256_cmp_ps(_mm256_and_ps(cx8, absMask8), cw8, _CMP_LE_OQ),
                              _mm256_and_ps(_mm256_cmp_ps(_mm256_and_ps(cy8, absMask8), cw8, _CMP_LE_OQ),
                                            _mm256_cmp_ps(_mm256_and_ps(cz8, absMask8), cw8, _CMP_LE_OQ))));
            if (_mm256_movemask_ps(ok8) == 0xFF) {
                __m256 iw8 = avx2_rcp_nr1_ps(cw8);
                __m256 sx8 = _mm256_fmadd_ps(_mm256_mul_ps(cx8, iw8), _mm256_set1_ps(vpScaleX), _mm256_set1_ps(vpBiasX));
                __m256 sy8 = _mm256_fmadd_ps(_mm256_mul_ps(cy8, iw8), _mm256_set1_ps(-vpScaleY), _mm256_set1_ps(vpBiasY));
                __m256 dz8 = _mm256_min_ps(_mm256_max_ps(_mm256_fmadd_ps(_mm256_mul_ps(cz8, iw8), _mm256_set1_ps(zScale), _mm256_set1_ps(zBias)), zero8), one8);
                __m256i x16_8 = _mm256_cvtps_epi32(_mm256_mul_ps(sx8, scale64k));
                __m256i y16_8 = _mm256_cvtps_epi32(_mm256_mul_ps(sy8, scale64k));
                __m256i z6_8  = _mm256_add_epi32(_mm256_cvtps_epi32(_mm256_mul_ps(dz8, scaleZ6)), _mm256_set1_epi32(32));
                int scrMask = _mm256_movemask_ps(_mm256_and_ps(
                    _mm256_cmp_ps(_mm256_and_ps(sx8, absMask8), maxScr8, _CMP_LT_OQ),
                    _mm256_cmp_ps(_mm256_and_ps(sy8, absMask8), maxScr8, _CMP_LT_OQ)));
                int32_t xa[8], ya[8], za[8];
                int32_t fgiA[8] = { 255, 255, 255, 255, 255, 255, 255, 255 };
                uint32_t k;
                _mm256_storeu_si256((__m256i *)xa, x16_8);
                _mm256_storeu_si256((__m256i *)ya, y16_8);
                _mm256_storeu_si256((__m256i *)za, z6_8);
                if (hasFog) {
                    __m256 ez8 = _mm256_fmadd_ps(mv2_8, vx8, _mm256_fmadd_ps(mv6_8, vy8, _mm256_fmadd_ps(mv10_8, vz8, mv14_8)));
                    __m256 f8 = _mm256_min_ps(_mm256_max_ps(_mm256_mul_ps(_mm256_sub_ps(fogEnd8, _mm256_and_ps(ez8, absMask8)), invSpan8), zero8), one8);
                    _mm256_storeu_si256((__m256i *)fgiA, _mm256_cvtps_epi32(_mm256_mul_ps(f8, s255_8)));
                }
                for (k = 0u; k < 8u; k++) {
                    uint32_t col = verts[i + k].color;
                    int32_t x16 = xa[k], y16 = ya[k], z6 = za[k];
                    int32_t xp = x16 >> 16, yp = y16 >> 16;
                    if (hasFog && fgiA[k] < 255) {
                        col = avx2_apply_fog_fgi(col, fogRgb, (uint32_t)((fgiA[k] < 0) ? 0 : fgiA[k]));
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
                i += 8u;
                continue;
            }
            {
                uint32_t stop = i + 8u;
                for (; i < stop; i++) {
                    avx2_xform_line_vert_slow(mvp, mv, vpScaleX, vpBiasX, vpScaleY, vpBiasY,
                                              zScale, zBias, hasFog, fogRgb, fogMode,
                                              fogEnd, fogDensity, invFogSpan,
                                              clipL, clipR, fbH, &verts[i], &outVerts[i]);
                }
            }
        }
    }

    for (; i < end; i++) {
        avx2_xform_line_vert_slow(mvp, mv, vpScaleX, vpBiasX, vpScaleY, vpBiasY,
                                  zScale, zBias, hasFog, fogRgb, fogMode,
                                  fogEnd, fogDensity, invFogSpan,
                                  clipL, clipR, fbH, &verts[i], &outVerts[i]);
    }
    _mm256_zeroupper();
}
