/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * igfxgl_sse2.c - Runtime-gated SSE2 fast kernels for user-mode igfxglnt4.dll
 *
 * Compiled with -msse2 -mfpmath=sse -mstackrealign -mincoming-stack-boundary=2
 * on NT 4.0 (x86). Callers MUST guard every call with igfxgl_sse2_enter/leave
 * (named cross-process mutex + 1-thread-per-CPU affinity + MXCSR=0x1F80).
 */
#include <emmintrin.h>
#include "igfxgl_rast.h"
#include "igfxgl_math.h"

static int g_nt4Sse2Enabled = 0;
#ifdef __IGFXGL_HOST_TEST__
static int g_osAvx2Enabled = 1;
#else
static int g_osAvx2Enabled = 0;
#endif

#define IGFXGL_SIMD_CAP_SSE2  1
#define IGFXGL_SIMD_CAP_SSE41 2
#define IGFXGL_SIMD_CAP_AVX2  4

static int g_simdCapsCache = -1;

static int igfxgl_probe_simd_caps_uncached(void)
{
#if defined(__i386__) || defined(__x86_64__)
    int caps = 0;
    uint32_t maxLeaf = 0u, eax = 0u, ebx = 0u, ecx = 0u, edx = 0u;
    __asm__ __volatile__(
        "cpuid"
        : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
        :
        : "memory");
    maxLeaf = eax;
    if (maxLeaf < 1u) {
        return 0;
    }

    eax = 1u;
    __asm__ __volatile__(
        "cpuid"
        : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
        :
        : "memory");
    /* Require FXSR (bit 24), SSE (bit 25), and SSE2 (bit 26) */
    if ((edx & ((1u << 24) | (1u << 25) | (1u << 26))) !=
        ((1u << 24) | (1u << 25) | (1u << 26))) {
        return 0;
    }
    caps |= IGFXGL_SIMD_CAP_SSE2;

    /* SSSE3 (ECX bit 9) and SSE4.1 (ECX bit 19) */
    if ((ecx & ((1u << 9) | (1u << 19))) != ((1u << 9) | (1u << 19))) {
        return caps;
    }
    caps |= IGFXGL_SIMD_CAP_SSE41;

    /* FMA (12), OSXSAVE (27), AVX (28), and CPUID leaf 7 */
    if (maxLeaf >= 7u &&
        (ecx & ((1u << 12) | (1u << 27) | (1u << 28))) ==
        ((1u << 12) | (1u << 27) | (1u << 28))) {
        uint32_t xcr0Lo = 0u, xcr0Hi = 0u;
        __asm__ __volatile__(
            ".byte 0x0f, 0x01, 0xd0"
            : "=a"(xcr0Lo), "=d"(xcr0Hi)
            : "c"(0u)
            : "memory");
        (void)xcr0Hi;
        if ((xcr0Lo & 0x06u) == 0x06u) {
            eax = 7u;
            ecx = 0u;
            __asm__ __volatile__(
                "cpuid"
                : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                :
                : "memory");
            if ((ebx & (1u << 5)) != 0u) {
                caps |= IGFXGL_SIMD_CAP_AVX2;
            }
        }
    }
    return caps;
#else
    return 0;
#endif
}

static __inline int igfxgl_get_simd_caps(void)
{
    int caps = g_simdCapsCache;
    if (__builtin_expect(caps < 0, 0)) {
        caps = igfxgl_probe_simd_caps_uncached();
        g_simdCapsCache = caps;
    }
    return caps;
}

static __inline int sse2_cpuid_ok(void)
{
    return (igfxgl_get_simd_caps() & IGFXGL_SIMD_CAP_SSE2) != 0;
}

static __inline int sse41_cpuid_ok(void)
{
    return (igfxgl_get_simd_caps() & IGFXGL_SIMD_CAP_SSE41) != 0;
}

int igfxgl_cpuid_has_avx2_fma(void)
{
    return (igfxgl_get_simd_caps() & IGFXGL_SIMD_CAP_AVX2) != 0;
}

void igfxgl_set_nt4_sse2_enabled(int enabled)
{
    g_nt4Sse2Enabled = (enabled && sse2_cpuid_ok()) ? 1 : 0;
}

int igfxgl_detect_sse2(void)
{
#if (defined(WINNT4) || defined(WIN98)) && !defined(__IGFXGL_HOST_TEST__)
    return g_nt4Sse2Enabled;
#else
    return sse2_cpuid_ok();
#endif
}

int igfxgl_detect_sse41(void)
{
    return (igfxgl_detect_sse2() && sse41_cpuid_ok()) ? 1 : 0;
}

void igfxgl_set_os_avx2_enabled(int enabled)
{
    g_osAvx2Enabled = (enabled && igfxgl_cpuid_has_avx2_fma()) ? 1 : 0;
}

int igfxgl_detect_avx2(void)
{
    return (igfxgl_detect_sse41() && g_osAvx2Enabled && igfxgl_cpuid_has_avx2_fma()) ? 1 : 0;
}

void igfxgl_sse2_init_mxcsr(void)
{
    /* All 6 SSE exceptions masked (bits 7..12), round-to-nearest-even */
    _mm_setcsr(0x1F80u);
}

/* ---- Streaming Clear (movntdq + sfence for large buffers) --------------- */

void igfxgl_clear_u32_sse2(uint32_t *dst, uint32_t val, uint32_t count)
{
    __m128i v = _mm_set1_epi32((int)val);
    while (count > 0u && (((uintptr_t)dst) & 15u) != 0u) {
        *dst++ = val;
        count--;
    }
    if (count >= 4096u) {
        while (count >= 16u) {
            _mm_stream_si128((__m128i *)(dst + 0), v);
            _mm_stream_si128((__m128i *)(dst + 4), v);
            _mm_stream_si128((__m128i *)(dst + 8), v);
            _mm_stream_si128((__m128i *)(dst + 12), v);
            dst += 16;
            count -= 16u;
        }
        while (count >= 4u) {
            _mm_stream_si128((__m128i *)dst, v);
            dst += 4;
            count -= 4u;
        }
        _mm_sfence();
    } else {
        while (count >= 16u) {
            _mm_store_si128((__m128i *)(dst + 0), v);
            _mm_store_si128((__m128i *)(dst + 4), v);
            _mm_store_si128((__m128i *)(dst + 8), v);
            _mm_store_si128((__m128i *)(dst + 12), v);
            dst += 16;
            count -= 16u;
        }
        while (count >= 4u) {
            _mm_store_si128((__m128i *)dst, v);
            dst += 4;
            count -= 4u;
        }
    }
    while (count > 0u) {
        *dst++ = val;
        count--;
    }
}

void igfxgl_copy_u32_sse2(uint32_t *dst, const uint32_t *src, uint32_t count)
{
    while (count > 0u && (((uintptr_t)dst) & 15u) != 0u) {
        *dst++ = *src++;
        count--;
    }
    if (count >= 16384u) {
        while (count >= 16u) {
            __m128i v0 = _mm_loadu_si128((const __m128i *)(src + 0));
            __m128i v1 = _mm_loadu_si128((const __m128i *)(src + 4));
            __m128i v2 = _mm_loadu_si128((const __m128i *)(src + 8));
            __m128i v3 = _mm_loadu_si128((const __m128i *)(src + 12));
            _mm_stream_si128((__m128i *)(dst + 0), v0);
            _mm_stream_si128((__m128i *)(dst + 4), v1);
            _mm_stream_si128((__m128i *)(dst + 8), v2);
            _mm_stream_si128((__m128i *)(dst + 12), v3);
            src += 16;
            dst += 16;
            count -= 16u;
        }
        while (count >= 4u) {
            _mm_stream_si128((__m128i *)dst, _mm_loadu_si128((const __m128i *)src));
            src += 4;
            dst += 4;
            count -= 4u;
        }
        _mm_sfence();
    } else {
        while (count >= 16u) {
            __m128i v0 = _mm_loadu_si128((const __m128i *)(src + 0));
            __m128i v1 = _mm_loadu_si128((const __m128i *)(src + 4));
            __m128i v2 = _mm_loadu_si128((const __m128i *)(src + 8));
            __m128i v3 = _mm_loadu_si128((const __m128i *)(src + 12));
            _mm_store_si128((__m128i *)(dst + 0), v0);
            _mm_store_si128((__m128i *)(dst + 4), v1);
            _mm_store_si128((__m128i *)(dst + 8), v2);
            _mm_store_si128((__m128i *)(dst + 12), v3);
            src += 16;
            dst += 16;
            count -= 16u;
        }
        while (count >= 4u) {
            _mm_store_si128((__m128i *)dst, _mm_loadu_si128((const __m128i *)src));
            src += 4;
            dst += 4;
            count -= 4u;
        }
    }
    while (count > 0u) {
        *dst++ = *src++;
        count--;
    }
}

void igfxgl_xform_vec4_sse2(float out[4], const float m[16], const float v[4])
{
    __m128 c0 = _mm_loadu_ps(&m[0]);
    __m128 c1 = _mm_loadu_ps(&m[4]);
    __m128 c2 = _mm_loadu_ps(&m[8]);
    __m128 c3 = _mm_loadu_ps(&m[12]);
    __m128 vx = _mm_set1_ps(v[0]);
    __m128 vy = _mm_set1_ps(v[1]);
    __m128 vz = _mm_set1_ps(v[2]);
    __m128 vw = _mm_set1_ps(v[3]);
    __m128 r = _mm_add_ps(_mm_add_ps(_mm_mul_ps(c0, vx), _mm_mul_ps(c1, vy)),
                          _mm_add_ps(_mm_mul_ps(c2, vz), _mm_mul_ps(c3, vw)));
    _mm_storeu_ps(out, r);
}

void igfxgl_span_flat_z_sse2(
    uint32_t *cDst,
    uint32_t *zDst,
    int       count,
    uint32_t  packedColor,
    float     z,
    float     dz,
    uint32_t  depthFunc,
    int       depthTest,
    int       depthWrite)
{
    __m128i cVec = _mm_set1_epi32((int)packedColor);
    int i = 0;

    if (!depthTest) {
        if (depthWrite) {
            for (; i + 4 <= count; i += 4) {
                int32_t z0 = (int32_t)(z + 0.5f);
                int32_t z1 = (int32_t)(z + dz + 0.5f);
                int32_t z2 = (int32_t)(z + 2.0f * dz + 0.5f);
                int32_t z3 = (int32_t)(z + 3.0f * dz + 0.5f);
                _mm_storeu_si128((__m128i *)(cDst + i), cVec);
                zDst[i + 0] = (uint32_t)((z0 < 0) ? 0 : (z0 > 0x00FFFFFF ? 0x00FFFFFF : z0));
                zDst[i + 1] = (uint32_t)((z1 < 0) ? 0 : (z1 > 0x00FFFFFF ? 0x00FFFFFF : z1));
                zDst[i + 2] = (uint32_t)((z2 < 0) ? 0 : (z2 > 0x00FFFFFF ? 0x00FFFFFF : z2));
                zDst[i + 3] = (uint32_t)((z3 < 0) ? 0 : (z3 > 0x00FFFFFF ? 0x00FFFFFF : z3));
                z += 4.0f * dz;
            }
            for (; i < count; i++) {
                int32_t zi = (int32_t)(z + 0.5f);
                cDst[i] = packedColor;
                zDst[i] = (uint32_t)((zi < 0) ? 0 : (zi > 0x00FFFFFF ? 0x00FFFFFF : zi));
                z += dz;
            }
        } else {
            igfxgl_clear_u32_sse2(cDst, packedColor, (uint32_t)count);
        }
        return;
    }

    if (depthFunc == IGFXGL_LESS || depthFunc == IGFXGL_LEQUAL) {
        __m128 zVec = _mm_setr_ps(z, z + dz, z + 2.0f * dz, z + 3.0f * dz);
        __m128 zStep = _mm_set1_ps(4.0f * dz);
        __m128 zMin = _mm_setzero_ps();
        __m128 zMax = _mm_set1_ps(16777215.0f);
        __m128i one = _mm_set1_epi32(1);
        for (; i + 4 <= count; i += 4) {
            __m128 zc = _mm_min_ps(_mm_max_ps(zVec, zMin), zMax);
            __m128i zi = _mm_cvtps_epi32(zc);
            __m128i zd = _mm_loadu_si128((const __m128i *)(zDst + i));
            __m128i pass = (depthFunc == IGFXGL_LESS)
                           ? _mm_cmpgt_epi32(zd, zi)
                           : _mm_cmpgt_epi32(_mm_add_epi32(zd, one), zi);
            int mask = _mm_movemask_epi8(pass);
            if (mask == 0xFFFF) {
                _mm_storeu_si128((__m128i *)(cDst + i), cVec);
                if (depthWrite) {
                    _mm_storeu_si128((__m128i *)(zDst + i), zi);
                }
            } else if (mask != 0) {
                __m128i oldC = _mm_loadu_si128((const __m128i *)(cDst + i));
                __m128i newC = _mm_or_si128(_mm_and_si128(pass, cVec),
                                            _mm_andnot_si128(pass, oldC));
                _mm_storeu_si128((__m128i *)(cDst + i), newC);
                if (depthWrite) {
                    __m128i newZ = _mm_or_si128(_mm_and_si128(pass, zi),
                                                _mm_andnot_si128(pass, zd));
                    _mm_storeu_si128((__m128i *)(zDst + i), newZ);
                }
            }
            zVec = _mm_add_ps(zVec, zStep);
        }
        z += (float)i * dz;
    }

    for (; i < count; i++) {
        int32_t zi = (int32_t)(z + 0.5f);
        uint32_t zu = (uint32_t)((zi < 0) ? 0 : (zi > 0x00FFFFFF ? 0x00FFFFFF : zi));
        uint32_t zd = zDst[i];
        int pass = 0;
        switch (depthFunc) {
        case IGFXGL_LESS:     pass = (zu < zd); break;
        case IGFXGL_LEQUAL:   pass = (zu <= zd); break;
        case IGFXGL_GREATER:  pass = (zu > zd); break;
        case IGFXGL_GEQUAL:   pass = (zu >= zd); break;
        case IGFXGL_EQUAL:    pass = (zu == zd); break;
        case IGFXGL_NOTEQUAL: pass = (zu != zd); break;
        case IGFXGL_ALWAYS:   pass = 1; break;
        default:              pass = 0; break;
        }
        if (pass) {
            cDst[i] = packedColor;
            if (depthWrite) zDst[i] = zu;
        }
        z += dz;
    }
}

/* ---- Local inline helpers for SSE2 line/tri setup (zero x87) ------------ */

static __inline uint32_t sse2_f2u(float x) {
    union { float f; uint32_t u; } v;
    v.f = x;
    return v.u;
}

static __inline int sse2_fabs_lt_u(float x, uint32_t maxBits) {
    return (sse2_f2u(x) & 0x7FFFFFFFu) < maxBits;
}

static __inline float sse2_fabsf(float x) {
    union { float f; uint32_t u; } v;
    v.f = x;
    v.u &= 0x7FFFFFFFu;
    return v.f;
}

static __inline int32_t sse2_ftoi_round(float x) {
    return _mm_cvtss_si32(_mm_set_ss(x));
}

static __inline int32_t sse2_floori(float x) {
    int32_t r = sse2_ftoi_round(x);
    return ((float)r > x) ? (r - 1) : r;
}

static __inline uint32_t sse2_div255_swar(uint32_t x) {
    return (x + 0x00010001u + ((x >> 8) & 0x00FF00FFu)) >> 8;
}

static __inline uint32_t sse2_apply_fog_swar(uint32_t c, uint32_t fogRB, uint32_t fogG, uint32_t fgi) {
    uint32_t inv = 255u - fgi;
    uint32_t rb = (sse2_div255_swar((c & 0x00FF00FFu) * fgi + fogRB * inv)) & 0x00FF00FFu;
    uint32_t g = (gl_div255(((c >> 8) & 0xFFu) * fgi + fogG * inv)) & 0xFFu;
    return (c & 0xFF000000u) | rb | (g << 8);
}

static __inline uint32_t sse2_apply_fog_fgi(uint32_t c, uint32_t fogRgb, uint32_t fgi) {
    if (fgi >= 255u) return c;
    return sse2_apply_fog_swar(c, fogRgb & 0x00FF00FFu, (fogRgb >> 8) & 0xFFu, fgi);
}

/* ---- Zero-Spill AoS SSE2 Line Vertex Transform + Linear Fog ------------- */

static __inline __m128 sse2_rcp_nr1_ss(__m128 cwVec)
{
    __m128 r = _mm_rcp_ss(cwVec);
    __m128 two = _mm_set_ss(2.0f);
    return _mm_mul_ss(r, _mm_sub_ss(two, _mm_mul_ss(cwVec, r)));
}

static __inline __m128 sse2_rcp_nr1_ps(__m128 x)
{
    __m128 r = _mm_rcp_ps(x);
    return _mm_sub_ps(_mm_add_ps(r, r), _mm_mul_ps(x, _mm_mul_ps(r, r)));
}

static __inline __m128 sse2_rcp_nr2_ps(__m128 x)
{
    __m128 r = _mm_rcp_ps(x);
    r = _mm_sub_ps(_mm_add_ps(r, r), _mm_mul_ps(x, _mm_mul_ps(r, r)));
    return _mm_sub_ps(_mm_add_ps(r, r), _mm_mul_ps(x, _mm_mul_ps(r, r)));
}

static __inline float sse2_expf(float x)
{
    if (x < -80.0f) return 0.0f;
    if (x > 80.0f) return 1e34f;
    {
        float t = x * 1.4426950408889634f;
        int ip = sse2_floori(t);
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

static __inline float sse2_log2f(float x)
{
    union { float f; uint32_t u; } v;
    int e;
    float m, r, r2, lnm;
    if (x <= 0.0f) return -126.0f;
    v.f = x;
    e = (int)((v.u >> 23) & 0xFFu) - 127;
    v.u = (v.u & 0x007FFFFFu) | 0x3F800000u;
    m = v.f;
    r = (m - 1.0f) * _mm_cvtss_f32(sse2_rcp_nr1_ss(_mm_set_ss(m + 1.0f)));
    r2 = r * r;
    lnm = 2.0f * r * (1.0f + r2 * (0.33333333f + r2 * (0.2f + r2 * 0.14285714f)));
    return (float)e + lnm * 1.4426950408889634f;
}

static __attribute__((noinline)) void sse2_xform_line_vert_slow(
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
    uint32_t ucw = sse2_f2u(vcw);
    uint32_t oc = 0u;
    if (vcx < -vcw) oc |= 1u;
    if (vcx >  vcw) oc |= 2u;
    if (vcy < -vcw) oc |= 4u;
    if (vcy >  vcw) oc |= 8u;
    if (vcz < -vcw) oc |= 16u;
    if (vcz >  vcw) oc |= 32u;
    if (oc == 0u) {
        float invW = ((ucw & 0x7FFFFFFFu) > 0x3089705Fu)
            ? _mm_cvtss_f32(sse2_rcp_nr2_ps(_mm_set_ss(vcw)))
            : 0.0f;
        float sx = vpBiasX + vcx * invW * vpScaleX;
        float sy = vpBiasY - vcy * invW * vpScaleY;
        float dz = gl_clampf(zBias + vcz * invW * zScale, 0.0f, 1.0f);
        float sz = dz * 16777215.0f;
        int32_t x16 = sse2_ftoi_round(sx * 65536.0f);
        int32_t y16 = sse2_ftoi_round(sy * 65536.0f);
        int32_t z6 = sse2_ftoi_round(sz * 64.0f) + 32;
        int32_t xp = x16 >> 16;
        int32_t yp = y16 >> 16;
        if (hasFog) {
            float eyeZ = mv[2] * x + mv[6] * y + mv[10] * z + mv[14];
            float c = sse2_fabsf(eyeZ);
            float f = 1.0f;
            if (fogMode == IGFXGL_LINEAR) {
                f = gl_clampf((fogEnd - c) * invFogSpan, 0.0f, 1.0f);
            } else if (fogMode == IGFXGL_EXP) {
                f = gl_clampf(sse2_expf(-fogDensity * c), 0.0f, 1.0f);
            } else if (fogMode == IGFXGL_EXP2) {
                float d = fogDensity * c;
                f = gl_clampf(sse2_expf(-(d * d)), 0.0f, 1.0f);
            }
            if (f < 1.0f) {
                uint32_t fgi = (uint32_t)gl_clampi(sse2_ftoi_round(f * 255.0f), 0, 255);
                col = sse2_apply_fog_fgi(col, fogRgb, fgi);
            }
        }
        if (xp >= clipL && xp < clipR && yp >= 0 && yp < fbH &&
            (uint32_t)z6 <= 0x3FFFFFFFu &&
            sse2_fabs_lt_u(sx, 0x45800000u) && sse2_fabs_lt_u(sy, 0x45800000u)) {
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

void igfxgl_xform_line_verts_range_sse2(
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
    const float invFogSpan = (sse2_fabsf(fogSpan) > 1e-6f)
        ? _mm_cvtss_f32(sse2_rcp_nr1_ss(_mm_set_ss(fogSpan)))
        : 0.0f;
    const int32_t clipL = fb->clipL, clipR = fb->clipR, fbH = fb->height;
    const __m128 c0 = _mm_loadu_ps(&mvp[0]);
    const __m128 c1 = _mm_loadu_ps(&mvp[4]);
    const __m128 c2 = _mm_loadu_ps(&mvp[8]);
    const __m128 c3 = _mm_loadu_ps(&mvp[12]);
    const __m128 absMask = _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF));
    const __m128 oneSs = _mm_set_ss(1.0f);
    const __m128 zeroSs = _mm_setzero_ps();
    const __m128 minCw = _mm_set_ss(1e-9f);
    const __m128 maxCw = _mm_set_ss(1e38f);
    const __m128 vpScaleVec = _mm_setr_ps(vpScaleX, -vpScaleY, zScale, 0.0f);
    const __m128 vpBiasVec = _mm_setr_ps(vpBiasX, vpBiasY, zBias, 0.0f);
    const __m128 fixedScale = _mm_setr_ps(65536.0f, 65536.0f, 16777215.0f * 64.0f, 0.0f);
    uint32_t i, end = start + count;

    if (!hasFog) {
        const __m128 minCw4 = _mm_set1_ps(1e-9f);
        const __m128 maxCw4 = _mm_set1_ps(1e38f);
        i = start;
        while (end - i >= 4u) {
            __m128 cl0 = _mm_add_ps(
                _mm_add_ps(_mm_mul_ps(c0, _mm_set1_ps(verts[i].x)), _mm_mul_ps(c1, _mm_set1_ps(verts[i].y))),
                _mm_add_ps(_mm_mul_ps(c2, _mm_set1_ps(verts[i].z)), c3));
            __m128 cl1 = _mm_add_ps(
                _mm_add_ps(_mm_mul_ps(c0, _mm_set1_ps(verts[i + 1u].x)), _mm_mul_ps(c1, _mm_set1_ps(verts[i + 1u].y))),
                _mm_add_ps(_mm_mul_ps(c2, _mm_set1_ps(verts[i + 1u].z)), c3));
            __m128 cl2 = _mm_add_ps(
                _mm_add_ps(_mm_mul_ps(c0, _mm_set1_ps(verts[i + 2u].x)), _mm_mul_ps(c1, _mm_set1_ps(verts[i + 2u].y))),
                _mm_add_ps(_mm_mul_ps(c2, _mm_set1_ps(verts[i + 2u].z)), c3));
            __m128 cl3 = _mm_add_ps(
                _mm_add_ps(_mm_mul_ps(c0, _mm_set1_ps(verts[i + 3u].x)), _mm_mul_ps(c1, _mm_set1_ps(verts[i + 3u].y))),
                _mm_add_ps(_mm_mul_ps(c2, _mm_set1_ps(verts[i + 3u].z)), c3));
            __m128 cw0 = _mm_shuffle_ps(cl0, cl0, 0xFF);
            __m128 cw1 = _mm_shuffle_ps(cl1, cl1, 0xFF);
            __m128 cw2 = _mm_shuffle_ps(cl2, cl2, 0xFF);
            __m128 cw3 = _mm_shuffle_ps(cl3, cl3, 0xFF);
            __m128 cw4 = _mm_movelh_ps(_mm_unpacklo_ps(cw0, cw1), _mm_unpacklo_ps(cw2, cw3));
            __m128 ok4 = _mm_and_ps(
                _mm_and_ps(_mm_cmpgt_ps(cw4, minCw4), _mm_cmplt_ps(cw4, maxCw4)),
                _mm_and_ps(
                    _mm_and_ps(_mm_cmple_ps(_mm_and_ps(cl0, absMask), cw0),
                               _mm_cmple_ps(_mm_and_ps(cl1, absMask), cw1)),
                    _mm_and_ps(_mm_cmple_ps(_mm_and_ps(cl2, absMask), cw2),
                               _mm_cmple_ps(_mm_and_ps(cl3, absMask), cw3))));
            {
                int m4 = _mm_movemask_ps(ok4);
                __m128 clArr[4];
                uint32_t k;
                clArr[0] = cl0; clArr[1] = cl1; clArr[2] = cl2; clArr[3] = cl3;
                if (m4 == 0xF) {
                    __m128 iw4 = sse2_rcp_nr1_ps(cw4);
                    __m128 iwArr[4];
                    iwArr[0] = _mm_shuffle_ps(iw4, iw4, 0x00);
                    iwArr[1] = _mm_shuffle_ps(iw4, iw4, 0x55);
                    iwArr[2] = _mm_shuffle_ps(iw4, iw4, 0xAA);
                    iwArr[3] = _mm_shuffle_ps(iw4, iw4, 0xFF);
                    for (k = 0u; k < 4u; k++) {
                        uint32_t col = verts[i + k].color;
                        __m128 scr = _mm_add_ps(_mm_mul_ps(_mm_mul_ps(clArr[k], iwArr[k]), vpScaleVec), vpBiasVec);
                        float sx = _mm_cvtss_f32(scr);
                        float sy = _mm_cvtss_f32(_mm_shuffle_ps(scr, scr, 0x55));
                        __m128 dz = _mm_min_ss(_mm_max_ss(_mm_shuffle_ps(scr, scr, 0xAA), zeroSs), oneSs);
                        __m128i fxi = _mm_cvtps_epi32(_mm_mul_ps(_mm_shuffle_ps(scr, dz, 0x04), fixedScale));
                        int32_t x16 = _mm_cvtsi128_si32(fxi);
                        int32_t y16 = _mm_cvtsi128_si32(_mm_shuffle_epi32(fxi, 0x55));
                        int32_t z6 = _mm_cvtsi128_si32(_mm_shuffle_epi32(fxi, 0xAA)) + 32;
                        int32_t xp = x16 >> 16, yp = y16 >> 16;
                        if (xp >= clipL && xp < clipR && yp >= 0 && yp < fbH &&
                            (uint32_t)z6 <= 0x3FFFFFFFu &&
                            sse2_fabs_lt_u(sx, 0x45800000u) && sse2_fabs_lt_u(sy, 0x45800000u)) {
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
                } else {
                    for (k = 0u; k < 4u; k++) {
                        __m128 clip = clArr[k];
                        __m128 cwVec = _mm_shuffle_ps(clip, clip, 0xFF);
                        int ok1 = _mm_comigt_ss(cwVec, minCw) &&
                                  _mm_comilt_ss(cwVec, maxCw) &&
                                  (_mm_movemask_ps(_mm_cmple_ps(_mm_and_ps(clip, absMask), cwVec)) == 0xF);
                        if (ok1) {
                            uint32_t col = verts[i + k].color;
                            __m128 invW = sse2_rcp_nr1_ss(cwVec);
                            __m128 ndc = _mm_mul_ps(clip, _mm_shuffle_ps(invW, invW, 0x00));
                            __m128 scr = _mm_add_ps(_mm_mul_ps(ndc, vpScaleVec), vpBiasVec);
                            float sx = _mm_cvtss_f32(scr);
                            float sy = _mm_cvtss_f32(_mm_shuffle_ps(scr, scr, 0x55));
                            __m128 dz = _mm_min_ss(_mm_max_ss(_mm_shuffle_ps(scr, scr, 0xAA), zeroSs), oneSs);
                            __m128i fxi = _mm_cvtps_epi32(_mm_mul_ps(_mm_shuffle_ps(scr, dz, 0x04), fixedScale));
                            int32_t x16 = _mm_cvtsi128_si32(fxi);
                            int32_t y16 = _mm_cvtsi128_si32(_mm_shuffle_epi32(fxi, 0x55));
                            int32_t z6 = _mm_cvtsi128_si32(_mm_shuffle_epi32(fxi, 0xAA)) + 32;
                            int32_t xp = x16 >> 16, yp = y16 >> 16;
                            if (xp >= clipL && xp < clipR && yp >= 0 && yp < fbH &&
                                (uint32_t)z6 <= 0x3FFFFFFFu &&
                                sse2_fabs_lt_u(sx, 0x45800000u) && sse2_fabs_lt_u(sy, 0x45800000u)) {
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
                        } else {
                            sse2_xform_line_vert_slow(mvp, mv, vpScaleX, vpBiasX, vpScaleY, vpBiasY,
                                                      zScale, zBias, 0, fogRgb, fogMode,
                                                      fogEnd, fogDensity, invFogSpan,
                                                      clipL, clipR, fbH, &verts[i + k], &outVerts[i + k]);
                        }
                    }
                }
                i += 4u;
                continue;
            }
        }
        for (; i < end; i++) {
            float x = verts[i].x, y = verts[i].y, z = verts[i].z;
            uint32_t col = verts[i].color;
            __m128 clip = _mm_add_ps(
                _mm_add_ps(_mm_mul_ps(c0, _mm_set1_ps(x)), _mm_mul_ps(c1, _mm_set1_ps(y))),
                _mm_add_ps(_mm_mul_ps(c2, _mm_set1_ps(z)), c3));
            __m128 cwVec = _mm_shuffle_ps(clip, clip, 0xFF);
            if (_mm_comigt_ss(cwVec, minCw) &&
                _mm_comilt_ss(cwVec, maxCw) &&
                _mm_movemask_ps(_mm_cmple_ps(_mm_and_ps(clip, absMask), cwVec)) == 0xF) {
                __m128 invW = sse2_rcp_nr1_ss(cwVec);
                __m128 ndc = _mm_mul_ps(clip, _mm_shuffle_ps(invW, invW, 0x00));
                __m128 scr = _mm_add_ps(_mm_mul_ps(ndc, vpScaleVec), vpBiasVec);
                float sx = _mm_cvtss_f32(scr);
                float sy = _mm_cvtss_f32(_mm_shuffle_ps(scr, scr, 0x55));
                __m128 dz = _mm_min_ss(_mm_max_ss(_mm_shuffle_ps(scr, scr, 0xAA), zeroSs), oneSs);
                __m128 fx = _mm_mul_ps(_mm_shuffle_ps(scr, dz, 0x04), fixedScale);
                __m128i fxi = _mm_cvtps_epi32(fx);
                int32_t x16 = _mm_cvtsi128_si32(fxi);
                int32_t y16 = _mm_cvtsi128_si32(_mm_shuffle_epi32(fxi, 0x55));
                int32_t z6 = _mm_cvtsi128_si32(_mm_shuffle_epi32(fxi, 0xAA)) + 32;
                int32_t xp = x16 >> 16;
                int32_t yp = y16 >> 16;
                if (xp >= clipL && xp < clipR && yp >= 0 && yp < fbH &&
                    (uint32_t)z6 <= 0x3FFFFFFFu &&
                    sse2_fabs_lt_u(sx, 0x45800000u) && sse2_fabs_lt_u(sy, 0x45800000u)) {
                    outVerts[i].x16 = x16;
                    outVerts[i].y16 = y16;
                    outVerts[i].z6 = z6;
                    outVerts[i].color = col;
                } else {
                    outVerts[i].x16 = 0;
                    outVerts[i].y16 = 0;
                    outVerts[i].z6 = (int32_t)IGFXGL_XF_OOB;
                    outVerts[i].color = col;
                }
            } else {
                sse2_xform_line_vert_slow(mvp, mv, vpScaleX, vpBiasX, vpScaleY, vpBiasY,
                                          zScale, zBias, 0, fogRgb, fogMode,
                                          fogEnd, fogDensity, invFogSpan,
                                          clipL, clipR, fbH, &verts[i], &outVerts[i]);
            }
        }
        return;
    }

    for (i = start; i < end; i++) {
        float x = verts[i].x, y = verts[i].y, z = verts[i].z;
        uint32_t col = verts[i].color;
        __m128 clip = _mm_add_ps(
            _mm_add_ps(_mm_mul_ps(c0, _mm_set1_ps(x)), _mm_mul_ps(c1, _mm_set1_ps(y))),
            _mm_add_ps(_mm_mul_ps(c2, _mm_set1_ps(z)), c3));
        __m128 cwVec = _mm_shuffle_ps(clip, clip, 0xFF);
        if (_mm_comigt_ss(cwVec, minCw) &&
            _mm_comilt_ss(cwVec, maxCw) &&
            _mm_movemask_ps(_mm_cmple_ps(_mm_and_ps(clip, absMask), cwVec)) == 0xF) {
            __m128 invW = sse2_rcp_nr1_ss(cwVec);
            __m128 ndc = _mm_mul_ps(clip, _mm_shuffle_ps(invW, invW, 0x00));
            __m128 scr = _mm_add_ps(_mm_mul_ps(ndc, vpScaleVec), vpBiasVec);
            float sx = _mm_cvtss_f32(scr);
            float sy = _mm_cvtss_f32(_mm_shuffle_ps(scr, scr, 0x55));
            __m128 dz = _mm_min_ss(_mm_max_ss(_mm_shuffle_ps(scr, scr, 0xAA), zeroSs), oneSs);
            __m128 fx = _mm_mul_ps(_mm_shuffle_ps(scr, dz, 0x04), fixedScale);
            __m128i fxi = _mm_cvtps_epi32(fx);
            int32_t x16 = _mm_cvtsi128_si32(fxi);
            int32_t y16 = _mm_cvtsi128_si32(_mm_shuffle_epi32(fxi, 0x55));
            int32_t z6 = _mm_cvtsi128_si32(_mm_shuffle_epi32(fxi, 0xAA)) + 32;
            int32_t xp = x16 >> 16;
            int32_t yp = y16 >> 16;
            float eyeZ = mv[2] * x + mv[6] * y + mv[10] * z + mv[14];
            float c = sse2_fabsf(eyeZ);
            float f = 1.0f;
            if (fogMode == IGFXGL_LINEAR) {
                f = gl_clampf((fogEnd - c) * invFogSpan, 0.0f, 1.0f);
            } else if (fogMode == IGFXGL_EXP) {
                f = gl_clampf(sse2_expf(-fogDensity * c), 0.0f, 1.0f);
            } else if (fogMode == IGFXGL_EXP2) {
                float d = fogDensity * c;
                f = gl_clampf(sse2_expf(-(d * d)), 0.0f, 1.0f);
            }
            if (f < 1.0f) {
                uint32_t fgi = (uint32_t)gl_clampi(sse2_ftoi_round(f * 255.0f), 0, 255);
                col = sse2_apply_fog_fgi(col, fogRgb, fgi);
            }
            if (xp >= clipL && xp < clipR && yp >= 0 && yp < fbH &&
                (uint32_t)z6 <= 0x3FFFFFFFu &&
                sse2_fabs_lt_u(sx, 0x45800000u) && sse2_fabs_lt_u(sy, 0x45800000u)) {
                outVerts[i].x16 = x16;
                outVerts[i].y16 = y16;
                outVerts[i].z6 = z6;
                outVerts[i].color = col;
            } else {
                outVerts[i].x16 = 0;
                outVerts[i].y16 = 0;
                outVerts[i].z6 = (int32_t)IGFXGL_XF_OOB;
                outVerts[i].color = col;
            }
        } else {
            sse2_xform_line_vert_slow(mvp, mv, vpScaleX, vpBiasX, vpScaleY, vpBiasY,
                                      zScale, zBias, 1, fogRgb, fogMode,
                                      fogEnd, fogDensity, invFogSpan,
                                      clipL, clipR, fbH, &verts[i], &outVerts[i]);
        }
    }
}

/* ---- Indexed Line Setup (delegates to pure-integer Phase 1B) ------------ */

void igfxgl_setup_indexed_lines_range_sse2(
    const IGFXGL_PIPELINE   *p,
    const IGFXGL_FB         *fb,
    const IGFXGL_PRIM_STATE *st,
    const IGFXGL_LINE_VERT  *objVerts,
    const IGFXGL_XFORM_V    *xfVerts,
    const uint32_t          *indices,
    uint32_t                 lineStart,
    uint32_t                 lineCount,
    IGFXGL_COMPACT_LINE     *outLines,
    uint32_t                *outBounds,
    uint32_t                *outCount,
    int16_t                 *outMinY,
    int16_t                 *outMaxY,
    uint32_t                 outStats[3])
{
    igfxgl_setup_indexed_lines_range(p, fb, st, objVerts, xfVerts, indices,
                                     lineStart, lineCount, outLines, outBounds,
                                     outCount, outMinY, outMaxY, outStats);
}

/* ---- SSE2 Triangle Pre-Setup (zero fnstsw / zero fistpl / zero x87) ----- */

#define GL_PRE_DEFINE_HELPERS 1
#define GL_PRE_USE_SSE2_RCP 1
#define GL_PRE_FN_NAME igfxgl_pre_setup_tris_range_sse2
#define GL_PRE_FTOI(x) sse2_ftoi_round(x)
#define GL_PRE_FLOORI(x) sse2_floori(x)
#define GL_PRE_FABSF(x) sse2_fabsf(x)
#include "igfxgl_pre_setup.inc"
#undef GL_PRE_FABSF
#undef GL_PRE_FLOORI
#undef GL_PRE_FTOI
#undef GL_PRE_FN_NAME
#undef GL_PRE_USE_SSE2_RCP
#undef GL_PRE_DEFINE_HELPERS

/* ---- 4-Pixel-Wide 128-Bit SSE2 Triangle Leaf Rasterizers ---------------- */

static __inline uint32_t sse2_comb_px1(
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

static __inline uint32_t sse2_add_sat_px1(uint32_t dst, uint32_t src)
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

void igfxgl_sse2_leaf_zonly_less(IGFXGL_MMX_ASM_ARGS *a)
{
    const uint8_t *rc = a->rowCur;
    const uint8_t *re = a->rowEnd;
    const uint32_t stride = a->rowStride;
    const uintptr_t dz6U = (uintptr_t)(uint32_t)a->dz6;
    const int32_t dz6 = (int32_t)dz6U;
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
                __m128i newZ = _mm_or_si128(_mm_and_si128(pass, zCur4),
                                            _mm_andnot_si128(pass, zBuf4));
                _mm_storeu_si128((__m128i *)zPtr, newZ);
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

static __attribute__((noinline)) void sse2_leaf_const_opaque_less(IGFXGL_MMX_ASM_ARGS *a)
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
                __m128i newC = _mm_or_si128(_mm_and_si128(pass, cVec),
                                            _mm_andnot_si128(pass, oldC));
                __m128i newZ = _mm_or_si128(_mm_and_si128(pass, zCur4),
                                            _mm_andnot_si128(pass, zBuf4));
                _mm_storeu_si128((__m128i *)cPtr, newC);
                _mm_storeu_si128((__m128i *)zPtr, newZ);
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
/* Zero-spill hand-written i386 4-pixel-wide SSE2 leaf kernels.
 * Linear leaves use register-pinned SIMD-UV (%xmm6=U4, %xmm7=V4, %ebp=cMinusZ,
 * %edi=zEnd4, %ebx=texPx) to eliminate per-texel stack loads and overlap all 4
 * texel loads on Goldmont Plus's 2 AGU ports.
 * 160-byte 16-byte-aligned stack frame for SIMD-UV linear leaves:
 *   0(%esp)   duStep4  (16 B)   16(%esp) dvStep4 (16 B)
 *   32(%esp)  zStep4   (16 B)   48(%esp) vMask4  (16 B)
 *   64(%esp)  uOff4    (16 B)   80(%esp) vOff4   (16 B)
 *   96(%esp)  zOff4    (16 B)  112(%esp) passSave(16 B, partial-Z only)
 *  128(%esp)  args     (4 B)   132(%esp) rowCur  (4 B)
 *  136(%esp)  zEnd     (4 B)   140(%esp) du16    (4 B)
 *  144(%esp)  dv16     (4 B)   148(%esp) dz6     (4 B)
 *  152(%esp)  tailZ6   (4 B)   156(%esp) savedEsp(4 B) */
#if defined(_WIN32)
#define IGFXGL_ASM_MORTON "_igfxgl_morton10"
#else
#define IGFXGL_ASM_MORTON "igfxgl_morton10"
#endif

#define SSE2_LIN_TEX4(U_SH, V_SH) \
    "movdqa    %%xmm6, %%xmm0\n\t" \
    "movdqa    %%xmm7, %%xmm3\n\t" \
    "paddd     0(%%esp), %%xmm6\n\t" \
    "paddd     16(%%esp), %%xmm7\n\t" \
    "psrld     $" #U_SH ", %%xmm0\n\t" \
    "psrld     $" #V_SH ", %%xmm3\n\t" \
    "pand      48(%%esp), %%xmm3\n\t" \
    "por       %%xmm3, %%xmm0\n\t" \
    "movd      %%xmm0, %%eax\n\t" \
    "pshufd    $0xE5, %%xmm0, %%xmm1\n\t" \
    "movd      %%xmm1, %%ecx\n\t" \
    "pshufd    $0xEE, %%xmm0, %%xmm3\n\t" \
    "movd      %%xmm3, %%esi\n\t" \
    "pshufd    $0xE5, %%xmm3, %%xmm1\n\t" \
    "movd      (%%ebx,%%eax,4), %%xmm0\n\t" \
    "movd      %%xmm1, %%eax\n\t" \
    "movd      (%%ebx,%%ecx,4), %%xmm1\n\t" \
    "punpckldq %%xmm1, %%xmm0\n\t" \
    "movd      (%%ebx,%%esi,4), %%xmm3\n\t" \
    "movd      (%%ebx,%%eax,4), %%xmm1\n\t" \
    "punpckldq %%xmm1, %%xmm3\n\t" \
    "punpcklqdq %%xmm3, %%xmm0\n\t"

#define SSE2_LIN_COMB4 \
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

#define SSE2_LIN_COMB1 \
    "pxor      %%xmm1, %%xmm1\n\t" \
    "punpcklbw %%xmm1, %%xmm0\n\t" \
    "pmullw    %%xmm4, %%xmm0\n\t" \
    "paddw     %%xmm5, %%xmm0\n\t" \
    "psrlw     $8, %%xmm0\n\t" \
    "packuswb  %%xmm1, %%xmm0\n\t"

#define SSE2_LIN_STORE4_ADD_ALL \
    "movdqu  (%%edx,%%ebp,1), %%xmm1\n\t" \
    "paddusb %%xmm1, %%xmm0\n\t" \
    "movdqu  %%xmm0, (%%edx,%%ebp,1)\n\t"

#define SSE2_LIN_STORE4_ADD_PART \
    "pand    112(%%esp), %%xmm0\n\t" \
    "movdqu  (%%edx,%%ebp,1), %%xmm1\n\t" \
    "paddusb %%xmm1, %%xmm0\n\t" \
    "movdqu  %%xmm0, (%%edx,%%ebp,1)\n\t"

#define SSE2_LIN_STORE4_OPAQUE_ALL \
    "movdqu  %%xmm0, (%%edx,%%ebp,1)\n\t"

#define SSE2_LIN_STORE4_OPAQUE_PART \
    "movdqu  (%%edx,%%ebp,1), %%xmm1\n\t" \
    "pxor    %%xmm1, %%xmm0\n\t" \
    "pand    112(%%esp), %%xmm0\n\t" \
    "pxor    %%xmm1, %%xmm0\n\t" \
    "movdqu  %%xmm0, (%%edx,%%ebp,1)\n\t"

#define SSE2_LIN_STORE1_ADD \
    "movd    (%%edx,%%ebp,1), %%xmm1\n\t" \
    "paddusb %%xmm1, %%xmm0\n\t" \
    "movd    %%xmm0, (%%edx,%%ebp,1)\n\t"

#define SSE2_LIN_STORE1_OPAQUE \
    "movd    %%xmm0, (%%edx,%%ebp,1)\n\t"

#define SSE2_DEFINE_LIN_ASM_LEAF(name, COMB4, COMB1, STORE4_ALL, STORE4_PART, STORE1, U_SH, V_SH, V_MASK, DO_COMB) \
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
        "movl  $" #V_MASK ", %%edx\n\t" \
        "movd  %%edx, %%xmm0\n\t" \
        "pshufd $0, %%xmm0, %%xmm0\n\t" \
        "movdqa %%xmm0, 48(%%esp)\n\t" \
        DO_COMB( \
            "movq  0x28(%%eax), %%xmm4\n\t" \
            "punpcklqdq %%xmm4, %%xmm4\n\t" \
            "movq  0x30(%%eax), %%xmm5\n\t" \
            "punpcklqdq %%xmm5, %%xmm5\n\t" \
        ) \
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
        DO_COMB( \
            "cmpl  $40, %%edx\n\t" \
            "jne   3f\n\t" \
            "movq  0x18(%%ecx), %%xmm4\n\t" \
            "punpcklqdq %%xmm4, %%xmm4\n\t" \
            "movq  0x20(%%ecx), %%xmm5\n\t" \
            "punpcklqdq %%xmm5, %%xmm5\n\t" \
            "3:\n\t" \
        ) \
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
        SSE2_LIN_TEX4(U_SH, V_SH) \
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
        SSE2_LIN_TEX4(U_SH, V_SH) \
        COMB4 \
        STORE4_PART \
        "addl     $16, %%edx\n\t" \
        "cmpl     %%edi, %%edx\n\t" \
        "jb       1b\n\t" \
        "jmp      2f\n\t" \
        "11:\n\t" \
        "paddd    0(%%esp), %%xmm6\n\t" \
        "paddd    16(%%esp), %%xmm7\n\t" \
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
        "shrl  $" #V_SH ", %%eax\n\t" \
        "andl  $" #V_MASK ", %%eax\n\t" \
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

#define SSE2_MORT_DILATE_LO8 \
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

#define SSE2_MORT_DILATE256 \
    SSE2_MORT_DILATE_LO8 \
    "pxor      %%xmm1, %%xmm1\n\t" \
    "punpcklwd %%xmm1, %%xmm0\n\t"

#define SSE2_MORT_DILATE512 \
    "movdqa    %%xmm0, %%xmm3\n\t" \
    "psrlw     $8, %%xmm3\n\t" \
    "pand      192(%%esp), %%xmm0\n\t" \
    SSE2_MORT_DILATE_LO8 \
    "pshufd    $0xEE, %%xmm3, %%xmm1\n\t" \
    "psllw     $1, %%xmm1\n\t" \
    "por       %%xmm1, %%xmm3\n\t" \
    "punpcklwd %%xmm3, %%xmm0\n\t"

#define SSE2_MORT_DILATE1024 \
    "movdqa    %%xmm0, %%xmm3\n\t" \
    "psrlw     $8, %%xmm3\n\t" \
    "pand      192(%%esp), %%xmm0\n\t" \
    SSE2_MORT_DILATE_LO8 \
    "movdqa    %%xmm3, %%xmm1\n\t" \
    "psllw     $1, %%xmm1\n\t" \
    "por       %%xmm1, %%xmm3\n\t" \
    "pand      208(%%esp), %%xmm3\n\t" \
    "pshufd    $0xEE, %%xmm3, %%xmm1\n\t" \
    "psllw     $1, %%xmm1\n\t" \
    "por       %%xmm1, %%xmm3\n\t" \
    "punpcklwd %%xmm3, %%xmm0\n\t"

#define SSE2_MORT_DILATE2048 \
    "movdqa    %%xmm0, %%xmm3\n\t" \
    "psrlw     $8, %%xmm3\n\t" \
    "pand      192(%%esp), %%xmm0\n\t" \
    SSE2_MORT_DILATE_LO8 \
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

#define SSE2_MORT_TEX4(SH, DILATE) \
    "movdqa    %%xmm6, %%xmm0\n\t" \
    "movdqa    %%xmm7, %%xmm3\n\t" \
    "paddd     0(%%esp), %%xmm6\n\t" \
    "paddd     16(%%esp), %%xmm7\n\t" \
    "psrld     $" #SH ", %%xmm0\n\t" \
    "psrld     $" #SH ", %%xmm3\n\t" \
    "packssdw  %%xmm3, %%xmm0\n\t" \
    DILATE \
    "movd      %%xmm0, %%eax\n\t" \
    "pshufd    $0xE5, %%xmm0, %%xmm1\n\t" \
    "movd      %%xmm1, %%ecx\n\t" \
    "pshufd    $0xEE, %%xmm0, %%xmm3\n\t" \
    "movd      %%xmm3, %%esi\n\t" \
    "pshufd    $0xE5, %%xmm3, %%xmm1\n\t" \
    "movd      (%%ebx,%%eax,4), %%xmm0\n\t" \
    "movd      %%xmm1, %%eax\n\t" \
    "movd      (%%ebx,%%ecx,4), %%xmm1\n\t" \
    "punpckldq %%xmm1, %%xmm0\n\t" \
    "movd      (%%ebx,%%esi,4), %%xmm3\n\t" \
    "movd      (%%ebx,%%eax,4), %%xmm1\n\t" \
    "punpckldq %%xmm1, %%xmm3\n\t" \
    "punpcklqdq %%xmm3, %%xmm0\n\t"

#define SSE2_MORT_TEX1(SH, DILATE) \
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

#define SSE2_DEFINE_MORT_ASM_LEAF(name, COMB4, COMB1, STORE4_ALL, STORE4_PART, STORE1, SH, DILATE, HI_A, DO_COMB) \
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
        DO_COMB( \
            "movq  0x28(%%eax), %%xmm4\n\t" \
            "punpcklqdq %%xmm4, %%xmm4\n\t" \
            "movq  0x30(%%eax), %%xmm5\n\t" \
            "punpcklqdq %%xmm5, %%xmm5\n\t" \
        ) \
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
        DO_COMB( \
            "cmpl  $40, %%edx\n\t" \
            "jne   3f\n\t" \
            "movq  0x18(%%ecx), %%xmm4\n\t" \
            "punpcklqdq %%xmm4, %%xmm4\n\t" \
            "movq  0x20(%%ecx), %%xmm5\n\t" \
            "punpcklqdq %%xmm5, %%xmm5\n\t" \
            "3:\n\t" \
        ) \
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
        SSE2_MORT_TEX4(SH, DILATE) \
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
        SSE2_MORT_TEX4(SH, DILATE) \
        COMB4 \
        STORE4_PART \
        "addl     $16, %%edx\n\t" \
        "cmpl     %%edi, %%edx\n\t" \
        "jb       1b\n\t" \
        "jmp      2f\n\t" \
        "11:\n\t" \
        "paddd    0(%%esp), %%xmm6\n\t" \
        "paddd    16(%%esp), %%xmm7\n\t" \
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
        SSE2_MORT_TEX1(SH, DILATE) \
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

#define SSE2_DO_COMB_YES(x) x
#define SSE2_DO_COMB_NO(x)

SSE2_DEFINE_LIN_ASM_LEAF(sse2_leaf_add_lin2048_less,      SSE2_LIN_COMB4, SSE2_LIN_COMB1, SSE2_LIN_STORE4_ADD_ALL,    SSE2_LIN_STORE4_ADD_PART,    SSE2_LIN_STORE1_ADD,    21, 10, 0x3FF800, SSE2_DO_COMB_YES)
SSE2_DEFINE_LIN_ASM_LEAF(sse2_leaf_add_lin1024_less,      SSE2_LIN_COMB4, SSE2_LIN_COMB1, SSE2_LIN_STORE4_ADD_ALL,    SSE2_LIN_STORE4_ADD_PART,    SSE2_LIN_STORE1_ADD,    22, 12, 0x0FFC00, SSE2_DO_COMB_YES)
SSE2_DEFINE_LIN_ASM_LEAF(sse2_leaf_add_lin512_less,       SSE2_LIN_COMB4, SSE2_LIN_COMB1, SSE2_LIN_STORE4_ADD_ALL,    SSE2_LIN_STORE4_ADD_PART,    SSE2_LIN_STORE1_ADD,    23, 14, 0x03FE00, SSE2_DO_COMB_YES)
SSE2_DEFINE_LIN_ASM_LEAF(sse2_leaf_add_lin256_less,       SSE2_LIN_COMB4, SSE2_LIN_COMB1, SSE2_LIN_STORE4_ADD_ALL,    SSE2_LIN_STORE4_ADD_PART,    SSE2_LIN_STORE1_ADD,    24, 16, 0x00FF00, SSE2_DO_COMB_YES)
SSE2_DEFINE_LIN_ASM_LEAF(sse2_leaf_add_lin128_less,       SSE2_LIN_COMB4, SSE2_LIN_COMB1, SSE2_LIN_STORE4_ADD_ALL,    SSE2_LIN_STORE4_ADD_PART,    SSE2_LIN_STORE1_ADD,    25, 18, 0x003F80, SSE2_DO_COMB_YES)
SSE2_DEFINE_LIN_ASM_LEAF(sse2_leaf_add_lin64_less,        SSE2_LIN_COMB4, SSE2_LIN_COMB1, SSE2_LIN_STORE4_ADD_ALL,    SSE2_LIN_STORE4_ADD_PART,    SSE2_LIN_STORE1_ADD,    26, 20, 0x000FC0, SSE2_DO_COMB_YES)
SSE2_DEFINE_LIN_ASM_LEAF(sse2_leaf_add_lin32_less,        SSE2_LIN_COMB4, SSE2_LIN_COMB1, SSE2_LIN_STORE4_ADD_ALL,    SSE2_LIN_STORE4_ADD_PART,    SSE2_LIN_STORE1_ADD,    27, 22, 0x0003E0, SSE2_DO_COMB_YES)
SSE2_DEFINE_LIN_ASM_LEAF(sse2_leaf_add_lin2048_nc_less,   "",             "",             SSE2_LIN_STORE4_ADD_ALL,    SSE2_LIN_STORE4_ADD_PART,    SSE2_LIN_STORE1_ADD,    21, 10, 0x3FF800, SSE2_DO_COMB_NO)
SSE2_DEFINE_LIN_ASM_LEAF(sse2_leaf_add_lin1024_nc_less,   "",             "",             SSE2_LIN_STORE4_ADD_ALL,    SSE2_LIN_STORE4_ADD_PART,    SSE2_LIN_STORE1_ADD,    22, 12, 0x0FFC00, SSE2_DO_COMB_NO)
SSE2_DEFINE_LIN_ASM_LEAF(sse2_leaf_add_lin512_nc_less,    "",             "",             SSE2_LIN_STORE4_ADD_ALL,    SSE2_LIN_STORE4_ADD_PART,    SSE2_LIN_STORE1_ADD,    23, 14, 0x03FE00, SSE2_DO_COMB_NO)
SSE2_DEFINE_LIN_ASM_LEAF(sse2_leaf_add_lin256_nc_less,    "",             "",             SSE2_LIN_STORE4_ADD_ALL,    SSE2_LIN_STORE4_ADD_PART,    SSE2_LIN_STORE1_ADD,    24, 16, 0x00FF00, SSE2_DO_COMB_NO)
SSE2_DEFINE_LIN_ASM_LEAF(sse2_leaf_add_lin128_nc_less,    "",             "",             SSE2_LIN_STORE4_ADD_ALL,    SSE2_LIN_STORE4_ADD_PART,    SSE2_LIN_STORE1_ADD,    25, 18, 0x003F80, SSE2_DO_COMB_NO)
SSE2_DEFINE_LIN_ASM_LEAF(sse2_leaf_add_lin64_nc_less,     "",             "",             SSE2_LIN_STORE4_ADD_ALL,    SSE2_LIN_STORE4_ADD_PART,    SSE2_LIN_STORE1_ADD,    26, 20, 0x000FC0, SSE2_DO_COMB_NO)
SSE2_DEFINE_LIN_ASM_LEAF(sse2_leaf_add_lin32_nc_less,     "",             "",             SSE2_LIN_STORE4_ADD_ALL,    SSE2_LIN_STORE4_ADD_PART,    SSE2_LIN_STORE1_ADD,    27, 22, 0x0003E0, SSE2_DO_COMB_NO)
SSE2_DEFINE_LIN_ASM_LEAF(sse2_leaf_opaque_lin2048_less,   SSE2_LIN_COMB4, SSE2_LIN_COMB1, SSE2_LIN_STORE4_OPAQUE_ALL, SSE2_LIN_STORE4_OPAQUE_PART, SSE2_LIN_STORE1_OPAQUE, 21, 10, 0x3FF800, SSE2_DO_COMB_YES)
SSE2_DEFINE_LIN_ASM_LEAF(sse2_leaf_opaque_lin1024_less,   SSE2_LIN_COMB4, SSE2_LIN_COMB1, SSE2_LIN_STORE4_OPAQUE_ALL, SSE2_LIN_STORE4_OPAQUE_PART, SSE2_LIN_STORE1_OPAQUE, 22, 12, 0x0FFC00, SSE2_DO_COMB_YES)
SSE2_DEFINE_LIN_ASM_LEAF(sse2_leaf_opaque_lin512_less,    SSE2_LIN_COMB4, SSE2_LIN_COMB1, SSE2_LIN_STORE4_OPAQUE_ALL, SSE2_LIN_STORE4_OPAQUE_PART, SSE2_LIN_STORE1_OPAQUE, 23, 14, 0x03FE00, SSE2_DO_COMB_YES)
SSE2_DEFINE_LIN_ASM_LEAF(sse2_leaf_opaque_lin256_less,    SSE2_LIN_COMB4, SSE2_LIN_COMB1, SSE2_LIN_STORE4_OPAQUE_ALL, SSE2_LIN_STORE4_OPAQUE_PART, SSE2_LIN_STORE1_OPAQUE, 24, 16, 0x00FF00, SSE2_DO_COMB_YES)
SSE2_DEFINE_LIN_ASM_LEAF(sse2_leaf_opaque_lin128_less,    SSE2_LIN_COMB4, SSE2_LIN_COMB1, SSE2_LIN_STORE4_OPAQUE_ALL, SSE2_LIN_STORE4_OPAQUE_PART, SSE2_LIN_STORE1_OPAQUE, 25, 18, 0x003F80, SSE2_DO_COMB_YES)
SSE2_DEFINE_LIN_ASM_LEAF(sse2_leaf_opaque_lin64_less,     SSE2_LIN_COMB4, SSE2_LIN_COMB1, SSE2_LIN_STORE4_OPAQUE_ALL, SSE2_LIN_STORE4_OPAQUE_PART, SSE2_LIN_STORE1_OPAQUE, 26, 20, 0x000FC0, SSE2_DO_COMB_YES)
SSE2_DEFINE_LIN_ASM_LEAF(sse2_leaf_opaque_lin32_less,     SSE2_LIN_COMB4, SSE2_LIN_COMB1, SSE2_LIN_STORE4_OPAQUE_ALL, SSE2_LIN_STORE4_OPAQUE_PART, SSE2_LIN_STORE1_OPAQUE, 27, 22, 0x0003E0, SSE2_DO_COMB_YES)
SSE2_DEFINE_LIN_ASM_LEAF(sse2_leaf_opaque_lin2048_nc_less,"",             "",             SSE2_LIN_STORE4_OPAQUE_ALL, SSE2_LIN_STORE4_OPAQUE_PART, SSE2_LIN_STORE1_OPAQUE, 21, 10, 0x3FF800, SSE2_DO_COMB_NO)
SSE2_DEFINE_LIN_ASM_LEAF(sse2_leaf_opaque_lin1024_nc_less,"",             "",             SSE2_LIN_STORE4_OPAQUE_ALL, SSE2_LIN_STORE4_OPAQUE_PART, SSE2_LIN_STORE1_OPAQUE, 22, 12, 0x0FFC00, SSE2_DO_COMB_NO)
SSE2_DEFINE_LIN_ASM_LEAF(sse2_leaf_opaque_lin512_nc_less, "",             "",             SSE2_LIN_STORE4_OPAQUE_ALL, SSE2_LIN_STORE4_OPAQUE_PART, SSE2_LIN_STORE1_OPAQUE, 23, 14, 0x03FE00, SSE2_DO_COMB_NO)
SSE2_DEFINE_LIN_ASM_LEAF(sse2_leaf_opaque_lin256_nc_less, "",             "",             SSE2_LIN_STORE4_OPAQUE_ALL, SSE2_LIN_STORE4_OPAQUE_PART, SSE2_LIN_STORE1_OPAQUE, 24, 16, 0x00FF00, SSE2_DO_COMB_NO)
SSE2_DEFINE_LIN_ASM_LEAF(sse2_leaf_opaque_lin128_nc_less, "",             "",             SSE2_LIN_STORE4_OPAQUE_ALL, SSE2_LIN_STORE4_OPAQUE_PART, SSE2_LIN_STORE1_OPAQUE, 25, 18, 0x003F80, SSE2_DO_COMB_NO)
SSE2_DEFINE_LIN_ASM_LEAF(sse2_leaf_opaque_lin64_nc_less,  "",             "",             SSE2_LIN_STORE4_OPAQUE_ALL, SSE2_LIN_STORE4_OPAQUE_PART, SSE2_LIN_STORE1_OPAQUE, 26, 20, 0x000FC0, SSE2_DO_COMB_NO)
SSE2_DEFINE_LIN_ASM_LEAF(sse2_leaf_opaque_lin32_nc_less,  "",             "",             SSE2_LIN_STORE4_OPAQUE_ALL, SSE2_LIN_STORE4_OPAQUE_PART, SSE2_LIN_STORE1_OPAQUE, 27, 22, 0x0003E0, SSE2_DO_COMB_NO)

SSE2_DEFINE_MORT_ASM_LEAF(sse2_leaf_add_mort2048_less,       SSE2_LIN_COMB4, SSE2_LIN_COMB1, SSE2_LIN_STORE4_ADD_ALL,    SSE2_LIN_STORE4_ADD_PART,    SSE2_LIN_STORE1_ADD,    21, SSE2_MORT_DILATE2048, 0x00130013, SSE2_DO_COMB_YES)
SSE2_DEFINE_MORT_ASM_LEAF(sse2_leaf_add_mort1024_less,       SSE2_LIN_COMB4, SSE2_LIN_COMB1, SSE2_LIN_STORE4_ADD_ALL,    SSE2_LIN_STORE4_ADD_PART,    SSE2_LIN_STORE1_ADD,    22, SSE2_MORT_DILATE1024, 0x00050005, SSE2_DO_COMB_YES)
SSE2_DEFINE_MORT_ASM_LEAF(sse2_leaf_add_mort512_less,        SSE2_LIN_COMB4, SSE2_LIN_COMB1, SSE2_LIN_STORE4_ADD_ALL,    SSE2_LIN_STORE4_ADD_PART,    SSE2_LIN_STORE1_ADD,    23, SSE2_MORT_DILATE512,  0x00050005, SSE2_DO_COMB_YES)
SSE2_DEFINE_MORT_ASM_LEAF(sse2_leaf_add_mort256_less,        SSE2_LIN_COMB4, SSE2_LIN_COMB1, SSE2_LIN_STORE4_ADD_ALL,    SSE2_LIN_STORE4_ADD_PART,    SSE2_LIN_STORE1_ADD,    24, SSE2_MORT_DILATE256,  0x00050005, SSE2_DO_COMB_YES)
SSE2_DEFINE_MORT_ASM_LEAF(sse2_leaf_add_mort2048_nc_less,    "",             "",             SSE2_LIN_STORE4_ADD_ALL,    SSE2_LIN_STORE4_ADD_PART,    SSE2_LIN_STORE1_ADD,    21, SSE2_MORT_DILATE2048, 0x00130013, SSE2_DO_COMB_NO)
SSE2_DEFINE_MORT_ASM_LEAF(sse2_leaf_add_mort1024_nc_less,    "",             "",             SSE2_LIN_STORE4_ADD_ALL,    SSE2_LIN_STORE4_ADD_PART,    SSE2_LIN_STORE1_ADD,    22, SSE2_MORT_DILATE1024, 0x00050005, SSE2_DO_COMB_NO)
SSE2_DEFINE_MORT_ASM_LEAF(sse2_leaf_add_mort512_nc_less,     "",             "",             SSE2_LIN_STORE4_ADD_ALL,    SSE2_LIN_STORE4_ADD_PART,    SSE2_LIN_STORE1_ADD,    23, SSE2_MORT_DILATE512,  0x00050005, SSE2_DO_COMB_NO)
SSE2_DEFINE_MORT_ASM_LEAF(sse2_leaf_add_mort256_nc_less,     "",             "",             SSE2_LIN_STORE4_ADD_ALL,    SSE2_LIN_STORE4_ADD_PART,    SSE2_LIN_STORE1_ADD,    24, SSE2_MORT_DILATE256,  0x00050005, SSE2_DO_COMB_NO)
SSE2_DEFINE_MORT_ASM_LEAF(sse2_leaf_opaque_mort2048_less,    SSE2_LIN_COMB4, SSE2_LIN_COMB1, SSE2_LIN_STORE4_OPAQUE_ALL, SSE2_LIN_STORE4_OPAQUE_PART, SSE2_LIN_STORE1_OPAQUE, 21, SSE2_MORT_DILATE2048, 0x00130013, SSE2_DO_COMB_YES)
SSE2_DEFINE_MORT_ASM_LEAF(sse2_leaf_opaque_mort1024_less,    SSE2_LIN_COMB4, SSE2_LIN_COMB1, SSE2_LIN_STORE4_OPAQUE_ALL, SSE2_LIN_STORE4_OPAQUE_PART, SSE2_LIN_STORE1_OPAQUE, 22, SSE2_MORT_DILATE1024, 0x00050005, SSE2_DO_COMB_YES)
SSE2_DEFINE_MORT_ASM_LEAF(sse2_leaf_opaque_mort512_less,     SSE2_LIN_COMB4, SSE2_LIN_COMB1, SSE2_LIN_STORE4_OPAQUE_ALL, SSE2_LIN_STORE4_OPAQUE_PART, SSE2_LIN_STORE1_OPAQUE, 23, SSE2_MORT_DILATE512,  0x00050005, SSE2_DO_COMB_YES)
SSE2_DEFINE_MORT_ASM_LEAF(sse2_leaf_opaque_mort256_less,     SSE2_LIN_COMB4, SSE2_LIN_COMB1, SSE2_LIN_STORE4_OPAQUE_ALL, SSE2_LIN_STORE4_OPAQUE_PART, SSE2_LIN_STORE1_OPAQUE, 24, SSE2_MORT_DILATE256,  0x00050005, SSE2_DO_COMB_YES)
SSE2_DEFINE_MORT_ASM_LEAF(sse2_leaf_opaque_mort2048_nc_less, "",             "",             SSE2_LIN_STORE4_OPAQUE_ALL, SSE2_LIN_STORE4_OPAQUE_PART, SSE2_LIN_STORE1_OPAQUE, 21, SSE2_MORT_DILATE2048, 0x00130013, SSE2_DO_COMB_NO)
SSE2_DEFINE_MORT_ASM_LEAF(sse2_leaf_opaque_mort1024_nc_less, "",             "",             SSE2_LIN_STORE4_OPAQUE_ALL, SSE2_LIN_STORE4_OPAQUE_PART, SSE2_LIN_STORE1_OPAQUE, 22, SSE2_MORT_DILATE1024, 0x00050005, SSE2_DO_COMB_NO)
SSE2_DEFINE_MORT_ASM_LEAF(sse2_leaf_opaque_mort512_nc_less,  "",             "",             SSE2_LIN_STORE4_OPAQUE_ALL, SSE2_LIN_STORE4_OPAQUE_PART, SSE2_LIN_STORE1_OPAQUE, 23, SSE2_MORT_DILATE512,  0x00050005, SSE2_DO_COMB_NO)
SSE2_DEFINE_MORT_ASM_LEAF(sse2_leaf_opaque_mort256_nc_less,  "",             "",             SSE2_LIN_STORE4_OPAQUE_ALL, SSE2_LIN_STORE4_OPAQUE_PART, SSE2_LIN_STORE1_OPAQUE, 24, SSE2_MORT_DILATE256,  0x00050005, SSE2_DO_COMB_NO)

#undef SSE2_MORT_TEX1
#undef SSE2_MORT_TEX4
#undef SSE2_MORT_DILATE2048
#undef SSE2_MORT_DILATE1024
#undef SSE2_MORT_DILATE512
#undef SSE2_MORT_DILATE256
#undef SSE2_MORT_DILATE_LO8
#undef IGFXGL_ASM_MORTON

#undef SSE2_DO_COMB_NO
#undef SSE2_DO_COMB_YES
#undef SSE2_DEFINE_MORT_ASM_LEAF
#undef SSE2_DEFINE_LIN_ASM_LEAF
#undef SSE2_LIN_STORE1_OPAQUE
#undef SSE2_LIN_STORE1_ADD
#undef SSE2_LIN_STORE4_OPAQUE_PART
#undef SSE2_LIN_STORE4_OPAQUE_ALL
#undef SSE2_LIN_STORE4_ADD_PART
#undef SSE2_LIN_STORE4_ADD_ALL
#undef SSE2_LIN_COMB1
#undef SSE2_LIN_COMB4
#undef SSE2_LIN_TEX4
#else
static __inline __attribute__((always_inline)) void sse2_leaf_lin_body(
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
    const uint32_t du4 = du16 * 4u;
    const uint32_t dv4 = dv16 * 4u;
    const __m128i zStep4 = _mm_set1_epi32((int)((uint32_t)dz6 * 4u));
    const __m128i zOff = _mm_setr_epi32(
        0, dz6, (int)((uint32_t)dz6 * 2u), (int)((uint32_t)dz6 * 3u));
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
            __m128i zCur4 = _mm_srli_epi32(z4, 6);
            __m128i zBuf4 = _mm_loadu_si128((const __m128i *)zPtr);
            __m128i pass = _mm_cmpgt_epi32(zBuf4, zCur4);
            int mask = _mm_movemask_ps(_mm_castsi128_ps(pass));
            if (mask != 0) {
                uint32_t t0 = tex[((v >> vShift) & vMask) | (u >> uShift)]; u += du16; v += dv16;
                uint32_t t1 = tex[((v >> vShift) & vMask) | (u >> uShift)]; u += du16; v += dv16;
                uint32_t t2 = tex[((v >> vShift) & vMask) | (u >> uShift)]; u += du16; v += dv16;
                uint32_t t3 = tex[((v >> vShift) & vMask) | (u >> uShift)]; u += du16; v += dv16;
                __m128i t4 = _mm_setr_epi32((int)t0, (int)t1, (int)t2, (int)t3);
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
                    _mm_storeu_si128((__m128i *)cPtr, _mm_adds_epu8(dst4, _mm_and_si128(src4, pass)));
                    if (mask == 0xF) {
                        _mm_storeu_si128((__m128i *)zPtr, zCur4);
                    } else {
                        __m128i newZ = _mm_or_si128(_mm_and_si128(pass, zCur4),
                                                    _mm_andnot_si128(pass, zBuf4));
                        _mm_storeu_si128((__m128i *)zPtr, newZ);
                    }
                } else if (mask == 0xF) {
                    _mm_storeu_si128((__m128i *)cPtr, src4);
                    _mm_storeu_si128((__m128i *)zPtr, zCur4);
                } else {
                    __m128i oldC = _mm_loadu_si128((const __m128i *)cPtr);
                    __m128i newC = _mm_or_si128(_mm_and_si128(pass, src4),
                                                _mm_andnot_si128(pass, oldC));
                    __m128i newZ = _mm_or_si128(_mm_and_si128(pass, zCur4),
                                                _mm_andnot_si128(pass, zBuf4));
                    _mm_storeu_si128((__m128i *)cPtr, newC);
                    _mm_storeu_si128((__m128i *)zPtr, newZ);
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
            uint32_t zCur = z6U >> 6;
            if (zCur < *zPtr) {
                uint32_t t = tex[((v >> vShift) & vMask) | (u >> uShift)];
                uint32_t s = identComb ? t : sse2_comb_px1(t, cm16, ca16);
                if (isAdd) {
                    *cPtr = sse2_add_sat_px1(*cPtr, s);
                    *zPtr = zCur;
                } else {
                    *cPtr = s;
                    *zPtr = zCur;
                }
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

#define SSE2_DEFINE_LEAF(name, isAdd, identComb, uShift, vShift, vMask) \
    static __attribute__((noinline)) void name(IGFXGL_MMX_ASM_ARGS *a) { \
        sse2_leaf_lin_body(a, (isAdd), (identComb), (uShift), (vShift), (vMask)); \
    }

SSE2_DEFINE_LEAF(sse2_leaf_add_lin2048_less,       1, 0, 21, 10, 2047u << 11)
SSE2_DEFINE_LEAF(sse2_leaf_add_lin1024_less,       1, 0, 22, 12, 1023u << 10)
SSE2_DEFINE_LEAF(sse2_leaf_add_lin512_less,        1, 0, 23, 14,  511u << 9)
SSE2_DEFINE_LEAF(sse2_leaf_add_lin256_less,        1, 0, 24, 16,  255u << 8)
SSE2_DEFINE_LEAF(sse2_leaf_add_lin128_less,        1, 0, 25, 18,  127u << 7)
SSE2_DEFINE_LEAF(sse2_leaf_add_lin64_less,         1, 0, 26, 20,   63u << 6)
SSE2_DEFINE_LEAF(sse2_leaf_add_lin32_less,         1, 0, 27, 22,   31u << 5)
SSE2_DEFINE_LEAF(sse2_leaf_add_lin2048_nc_less,    1, 1, 21, 10, 2047u << 11)
SSE2_DEFINE_LEAF(sse2_leaf_add_lin1024_nc_less,    1, 1, 22, 12, 1023u << 10)
SSE2_DEFINE_LEAF(sse2_leaf_add_lin512_nc_less,     1, 1, 23, 14,  511u << 9)
SSE2_DEFINE_LEAF(sse2_leaf_add_lin256_nc_less,     1, 1, 24, 16,  255u << 8)
SSE2_DEFINE_LEAF(sse2_leaf_add_lin128_nc_less,     1, 1, 25, 18,  127u << 7)
SSE2_DEFINE_LEAF(sse2_leaf_add_lin64_nc_less,      1, 1, 26, 20,   63u << 6)
SSE2_DEFINE_LEAF(sse2_leaf_add_lin32_nc_less,      1, 1, 27, 22,   31u << 5)
SSE2_DEFINE_LEAF(sse2_leaf_opaque_lin2048_less,    0, 0, 21, 10, 2047u << 11)
SSE2_DEFINE_LEAF(sse2_leaf_opaque_lin1024_less,    0, 0, 22, 12, 1023u << 10)
SSE2_DEFINE_LEAF(sse2_leaf_opaque_lin512_less,     0, 0, 23, 14,  511u << 9)
SSE2_DEFINE_LEAF(sse2_leaf_opaque_lin256_less,     0, 0, 24, 16,  255u << 8)
SSE2_DEFINE_LEAF(sse2_leaf_opaque_lin128_less,     0, 0, 25, 18,  127u << 7)
SSE2_DEFINE_LEAF(sse2_leaf_opaque_lin64_less,      0, 0, 26, 20,   63u << 6)
SSE2_DEFINE_LEAF(sse2_leaf_opaque_lin32_less,      0, 0, 27, 22,   31u << 5)
SSE2_DEFINE_LEAF(sse2_leaf_opaque_lin2048_nc_less, 0, 1, 21, 10, 2047u << 11)
SSE2_DEFINE_LEAF(sse2_leaf_opaque_lin1024_nc_less, 0, 1, 22, 12, 1023u << 10)
SSE2_DEFINE_LEAF(sse2_leaf_opaque_lin512_nc_less,  0, 1, 23, 14,  511u << 9)
SSE2_DEFINE_LEAF(sse2_leaf_opaque_lin256_nc_less,  0, 1, 24, 16,  255u << 8)
SSE2_DEFINE_LEAF(sse2_leaf_opaque_lin128_nc_less,  0, 1, 25, 18,  127u << 7)
SSE2_DEFINE_LEAF(sse2_leaf_opaque_lin64_nc_less,   0, 1, 26, 20,   63u << 6)
SSE2_DEFINE_LEAF(sse2_leaf_opaque_lin32_nc_less,   0, 1, 27, 22,   31u << 5)

#undef SSE2_DEFINE_LEAF
#endif

static __inline __attribute__((always_inline)) void sse2_leaf_gen_body(
    IGFXGL_MMX_ASM_ARGS *a,
    int isAdd,
    int identComb,
    int useMorton,
    int uvShift)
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
    const int mShift = 16 + uvShift;
    const uint32_t du16 = a->du16;
    const uint32_t dv16 = a->dv16;
    const uint32_t du4 = du16 * 4u;
    const uint32_t dv4 = dv16 * 4u;
    const __m128i zStep4 = _mm_set1_epi32((int)((uint32_t)dz6 * 4u));
    const __m128i zOff = _mm_setr_epi32(
        0, dz6, (int)((uint32_t)dz6 * 2u), (int)((uint32_t)dz6 * 3u));
    const __m128i zero = _mm_setzero_si128();
    const __m128i negOne = _mm_set1_epi32(-1);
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
                if (useMorton) {
                    t0 = tex[igfxgl_morton10[(u >> mShift) & wMask] | (igfxgl_morton10[(v >> mShift) & hMask] << 1)]; u += du16; v += dv16;
                    t1 = tex[igfxgl_morton10[(u >> mShift) & wMask] | (igfxgl_morton10[(v >> mShift) & hMask] << 1)]; u += du16; v += dv16;
                    t2 = tex[igfxgl_morton10[(u >> mShift) & wMask] | (igfxgl_morton10[(v >> mShift) & hMask] << 1)]; u += du16; v += dv16;
                    t3 = tex[igfxgl_morton10[(u >> mShift) & wMask] | (igfxgl_morton10[(v >> mShift) & hMask] << 1)]; u += du16; v += dv16;
                } else {
                    t0 = tex[(((v >> 16) & hMask) << wShift) | ((u >> 16) & wMask)]; u += du16; v += dv16;
                    t1 = tex[(((v >> 16) & hMask) << wShift) | ((u >> 16) & wMask)]; u += du16; v += dv16;
                    t2 = tex[(((v >> 16) & hMask) << wShift) | ((u >> 16) & wMask)]; u += du16; v += dv16;
                    t3 = tex[(((v >> 16) & hMask) << wShift) | ((u >> 16) & wMask)]; u += du16; v += dv16;
                }
                {
                    __m128i t4 = _mm_setr_epi32((int)t0, (int)t1, (int)t2, (int)t3);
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
                            __m128i newZ = _mm_or_si128(_mm_and_si128(pass, zCur4),
                                                        _mm_andnot_si128(pass, zBuf4));
                            _mm_storeu_si128((__m128i *)cPtr, _mm_adds_epu8(dst4, _mm_and_si128(src4, pass)));
                            _mm_storeu_si128((__m128i *)zPtr, newZ);
                        }
                    } else if (mask == 0xF) {
                        _mm_storeu_si128((__m128i *)cPtr, src4);
                        _mm_storeu_si128((__m128i *)zPtr, zCur4);
                    } else {
                        __m128i oldC = _mm_loadu_si128((const __m128i *)cPtr);
                        __m128i newC = _mm_or_si128(_mm_and_si128(pass, src4),
                                                    _mm_andnot_si128(pass, oldC));
                        __m128i newZ = _mm_or_si128(_mm_and_si128(pass, zCur4),
                                                    _mm_andnot_si128(pass, zBuf4));
                        _mm_storeu_si128((__m128i *)cPtr, newC);
                        _mm_storeu_si128((__m128i *)zPtr, newZ);
                    }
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
                    ? tex[igfxgl_morton10[(u >> mShift) & wMask] | (igfxgl_morton10[(v >> mShift) & hMask] << 1)]
                    : tex[(((v >> 16) & hMask) << wShift) | ((u >> 16) & wMask)];
                uint32_t s = identComb ? t : sse2_comb_px1(t, cm16, ca16);
                if (isAdd) {
                    *cPtr = sse2_add_sat_px1(*cPtr, s);
                } else {
                    *cPtr = s;
                }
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

#if !defined(__i386__)
#define SSE2_DEFINE_MORT_C(name, isAdd, identComb, uvSh) \
    static __attribute__((noinline)) void name(IGFXGL_MMX_ASM_ARGS *a) { \
        sse2_leaf_gen_body(a, (isAdd), (identComb), 1, (uvSh)); \
    }
SSE2_DEFINE_MORT_C(sse2_leaf_add_mort2048_less,       1, 0, 5)
SSE2_DEFINE_MORT_C(sse2_leaf_add_mort1024_less,       1, 0, 6)
SSE2_DEFINE_MORT_C(sse2_leaf_add_mort512_less,        1, 0, 7)
SSE2_DEFINE_MORT_C(sse2_leaf_add_mort256_less,        1, 0, 8)
SSE2_DEFINE_MORT_C(sse2_leaf_add_mort2048_nc_less,    1, 1, 5)
SSE2_DEFINE_MORT_C(sse2_leaf_add_mort1024_nc_less,    1, 1, 6)
SSE2_DEFINE_MORT_C(sse2_leaf_add_mort512_nc_less,     1, 1, 7)
SSE2_DEFINE_MORT_C(sse2_leaf_add_mort256_nc_less,     1, 1, 8)
SSE2_DEFINE_MORT_C(sse2_leaf_opaque_mort2048_less,    0, 0, 5)
SSE2_DEFINE_MORT_C(sse2_leaf_opaque_mort1024_less,    0, 0, 6)
SSE2_DEFINE_MORT_C(sse2_leaf_opaque_mort512_less,     0, 0, 7)
SSE2_DEFINE_MORT_C(sse2_leaf_opaque_mort256_less,     0, 0, 8)
SSE2_DEFINE_MORT_C(sse2_leaf_opaque_mort2048_nc_less, 0, 1, 5)
SSE2_DEFINE_MORT_C(sse2_leaf_opaque_mort1024_nc_less, 0, 1, 6)
SSE2_DEFINE_MORT_C(sse2_leaf_opaque_mort512_nc_less,  0, 1, 7)
SSE2_DEFINE_MORT_C(sse2_leaf_opaque_mort256_nc_less,  0, 1, 8)
#undef SSE2_DEFINE_MORT_C
#endif

static __attribute__((noinline)) void sse2_leaf_add_gen_less(IGFXGL_MMX_ASM_ARGS *a) {
    sse2_leaf_gen_body(a, 1, 0, 0, 0);
}
static __attribute__((noinline)) void sse2_leaf_add_gen_nc_less(IGFXGL_MMX_ASM_ARGS *a) {
    sse2_leaf_gen_body(a, 1, 1, 0, 0);
}
static __attribute__((noinline)) void sse2_leaf_opaque_gen_less(IGFXGL_MMX_ASM_ARGS *a) {
    sse2_leaf_gen_body(a, 0, 0, 0, 0);
}
static __attribute__((noinline)) void sse2_leaf_opaque_gen_nc_less(IGFXGL_MMX_ASM_ARGS *a) {
    sse2_leaf_gen_body(a, 0, 1, 0, 0);
}
static __attribute__((noinline)) void sse2_leaf_add_morton_gen_less(IGFXGL_MMX_ASM_ARGS *a) {
    sse2_leaf_gen_body(a, 1, 0, 1, 0);
}
static __attribute__((noinline)) void sse2_leaf_add_morton_gen_nc_less(IGFXGL_MMX_ASM_ARGS *a) {
    sse2_leaf_gen_body(a, 1, 1, 1, 0);
}
static __attribute__((noinline)) void sse2_leaf_opaque_morton_gen_less(IGFXGL_MMX_ASM_ARGS *a) {
    sse2_leaf_gen_body(a, 0, 0, 1, 0);
}
static __attribute__((noinline)) void sse2_leaf_opaque_morton_gen_nc_less(IGFXGL_MMX_ASM_ARGS *a) {
    sse2_leaf_gen_body(a, 0, 1, 1, 0);
}

igfxgl_leaf_fn_t igfxgl_sse2_pick_leaf(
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
            return igfxgl_sse2_leaf_zonly_less;
        }
        if (isZeroRgb && (blendMode == 0u || blendMode == 6u) && opaqueA) {
            *outUvShift = 0u;
            return sse2_leaf_const_opaque_less;
        }
    }
    if (blendMode == 0u || blendMode == 6u || blendMode == 8u) {
        if (useMorton) {
            if (zNonNeg && wMask == hMask) {
                if (wMask == 2047u) {
                    *outUvShift = 5u;
                    if (identComb) return (blendMode == 8u) ? sse2_leaf_add_mort2048_nc_less : sse2_leaf_opaque_mort2048_nc_less;
                    return (blendMode == 8u) ? sse2_leaf_add_mort2048_less : sse2_leaf_opaque_mort2048_less;
                }
                if (wMask == 1023u) {
                    *outUvShift = 6u;
                    if (identComb) return (blendMode == 8u) ? sse2_leaf_add_mort1024_nc_less : sse2_leaf_opaque_mort1024_nc_less;
                    return (blendMode == 8u) ? sse2_leaf_add_mort1024_less : sse2_leaf_opaque_mort1024_less;
                }
                if (wMask == 511u) {
                    *outUvShift = 7u;
                    if (identComb) return (blendMode == 8u) ? sse2_leaf_add_mort512_nc_less : sse2_leaf_opaque_mort512_nc_less;
                    return (blendMode == 8u) ? sse2_leaf_add_mort512_less : sse2_leaf_opaque_mort512_less;
                }
                if (wMask == 255u) {
                    *outUvShift = 8u;
                    if (identComb) return (blendMode == 8u) ? sse2_leaf_add_mort256_nc_less : sse2_leaf_opaque_mort256_nc_less;
                    return (blendMode == 8u) ? sse2_leaf_add_mort256_less : sse2_leaf_opaque_mort256_less;
                }
            }
            *outUvShift = 0u;
            if (identComb) return (blendMode == 8u) ? sse2_leaf_add_morton_gen_nc_less : sse2_leaf_opaque_morton_gen_nc_less;
            return (blendMode == 8u) ? sse2_leaf_add_morton_gen_less : sse2_leaf_opaque_morton_gen_less;
        }
        if (zNonNeg && wMask == hMask) {
            if (wMask == 2047u) {
                *outUvShift = 5u;
                if (identComb) return (blendMode == 8u) ? sse2_leaf_add_lin2048_nc_less : sse2_leaf_opaque_lin2048_nc_less;
                return (blendMode == 8u) ? sse2_leaf_add_lin2048_less : sse2_leaf_opaque_lin2048_less;
            }
            if (wMask == 1023u) {
                *outUvShift = 6u;
                if (identComb) return (blendMode == 8u) ? sse2_leaf_add_lin1024_nc_less : sse2_leaf_opaque_lin1024_nc_less;
                return (blendMode == 8u) ? sse2_leaf_add_lin1024_less : sse2_leaf_opaque_lin1024_less;
            }
            if (wMask == 511u) {
                *outUvShift = 7u;
                if (identComb) return (blendMode == 8u) ? sse2_leaf_add_lin512_nc_less : sse2_leaf_opaque_lin512_nc_less;
                return (blendMode == 8u) ? sse2_leaf_add_lin512_less : sse2_leaf_opaque_lin512_less;
            }
            if (wMask == 255u) {
                *outUvShift = 8u;
                if (identComb) return (blendMode == 8u) ? sse2_leaf_add_lin256_nc_less : sse2_leaf_opaque_lin256_nc_less;
                return (blendMode == 8u) ? sse2_leaf_add_lin256_less : sse2_leaf_opaque_lin256_less;
            }
            if (wMask == 127u) {
                *outUvShift = 9u;
                if (identComb) return (blendMode == 8u) ? sse2_leaf_add_lin128_nc_less : sse2_leaf_opaque_lin128_nc_less;
                return (blendMode == 8u) ? sse2_leaf_add_lin128_less : sse2_leaf_opaque_lin128_less;
            }
            if (wMask == 63u) {
                *outUvShift = 10u;
                if (identComb) return (blendMode == 8u) ? sse2_leaf_add_lin64_nc_less : sse2_leaf_opaque_lin64_nc_less;
                return (blendMode == 8u) ? sse2_leaf_add_lin64_less : sse2_leaf_opaque_lin64_less;
            }
            if (wMask == 31u) {
                *outUvShift = 11u;
                if (identComb) return (blendMode == 8u) ? sse2_leaf_add_lin32_nc_less : sse2_leaf_opaque_lin32_nc_less;
                return (blendMode == 8u) ? sse2_leaf_add_lin32_less : sse2_leaf_opaque_lin32_less;
            }
        }
        *outUvShift = 0u;
        if (identComb) return (blendMode == 8u) ? sse2_leaf_add_gen_nc_less : sse2_leaf_opaque_gen_nc_less;
        return (blendMode == 8u) ? sse2_leaf_add_gen_less : sse2_leaf_opaque_gen_less;
    }
    return NULL;
}

/* ---- Round 27: 4-Wide Pure-SSE2 Perspective Span Batch (Zero EMMS) ------ */

static __inline void sse2_fold_fog_mid(
    const uint16_t baseMul[4],
    uint32_t       fogCol32,
    int32_t        fgMid16,
    uint16_t       outMul[4],
    uint16_t       outAdd[4])
{
    int32_t c = fgMid16 >> 16;
    uint32_t fgi, wF, wI, fogRB, fogG, faRB;
    if (c < 0) c = 0;
    if (c > 255) c = 255;
    fgi = (uint32_t)c;
    wF = fgi + (fgi >> 7);
    wI = 256u - wF;
    fogRB = fogCol32 & 0x00FF00FFu;
    fogG = (fogCol32 >> 8) & 0xFFu;
    faRB = fogRB * wI + 0x00800080u;
    outMul[0] = (uint16_t)(((uint32_t)baseMul[0] * wF + 128u) >> 8);
    outMul[1] = (uint16_t)(((uint32_t)baseMul[1] * wF + 128u) >> 8);
    outMul[2] = (uint16_t)(((uint32_t)baseMul[2] * wF + 128u) >> 8);
    outMul[3] = baseMul[3];
    outAdd[0] = (uint16_t)faRB;
    outAdd[1] = (uint16_t)(fogG * wI + 128u);
    outAdd[2] = (uint16_t)(faRB >> 16);
    outAdd[3] = 128u;
}

static __inline uint64_t sse2_pack_u16x4(const uint16_t v[4])
{
    return (uint64_t)v[0] |
           ((uint64_t)v[1] << 16) |
           ((uint64_t)v[2] << 32) |
           ((uint64_t)v[3] << 48);
}

void igfxgl_spans_flat_z2_sse2(
    const IGFXGL_MMX_TRI       *cfg,
    const IGFXGL_MMX_SPAN_ITEM *items,
    int                         count)
{
    uint8_t blendMode, uvShift = 0u;
    int useMorton, identComb, allZNonNeg = 1, i;
    int32_t dz6, dfg16Dx = 0;
    uint32_t adfg = 0u;
    igfxgl_leaf_fn_t leafFn;
    IGFXGL_MMX_ASM_ARGS a;

    if (count <= 0) return;
    blendMode = cfg->blendMode;
    if (cfg->linear != 0u || cfg->isLess == 0u || cfg->colMode > 1u ||
        (blendMode != 0u && blendMode != 6u && blendMode != 8u)) {
        igfxgl_spans_flat_z2_mmx(cfg, items, count);
        return;
    }
    dz6 = cfg->dz6Dx;
    if (cfg->fogMode == 2u) {
        dfg16Dx = cfg->dfg16Dx;
        adfg = (uint32_t)((dfg16Dx < 0) ? -dfg16Dx : dfg16Dx);
    }
    for (i = 0; i < count; i++) {
        const IGFXGL_MMX_SPAN_ITEM *it = &items[i];
        int32_t len = it->len;
        if (len <= 0) continue;
        if (cfg->fogMode == 2u &&
            (adfg > (uint32_t)(8 << 16) || adfg * (uint32_t)len > (uint32_t)(8 << 16))) {
            igfxgl_spans_flat_z2_mmx(cfg, items, count);
            return;
        }
        if (allZNonNeg) {
            if ((uint32_t)(dz6 + 65536) <= 131072u && (uint32_t)len <= 8192u) {
                int32_t zEnd6 = it->z6 + (len - 1) * dz6;
                if ((uint32_t)it->z6 > 0x40000000u || (uint32_t)zEnd6 > 0x40000000u) {
                    allZNonNeg = 0;
                }
            } else {
                int64_t zEnd6 = (int64_t)it->z6 + (int64_t)(len - 1) * (int64_t)dz6;
                if (it->z6 < 0 || it->z6 > 0x40000000 || zEnd6 < 0 || zEnd6 > 0x40000000LL) {
                    allZNonNeg = 0;
                }
            }
        }
    }

    useMorton = (cfg->mortonPx != NULL);
    identComb = (cfg->fogMode <= 1u &&
                 cfg->combMul[0] == 256u && cfg->combMul[1] == 256u &&
                 cfg->combMul[2] == 256u && cfg->combMul[3] == 256u &&
                 cfg->combAdd[0] == 128u && cfg->combAdd[1] == 128u &&
                 cfg->combAdd[2] == 128u && cfg->combAdd[3] == 128u);
    leafFn = NULL;
    if (igfxgl_detect_avx2()) {
        leafFn = igfxgl_avx2_pick_leaf(blendMode, useMorton, cfg->wMask, cfg->hMask,
                                       identComb, allZNonNeg, 0, 0, 0, &uvShift);
    }
    if (!leafFn && igfxgl_detect_sse41()) {
        leafFn = igfxgl_sse41_pick_leaf(blendMode, useMorton, cfg->wMask, cfg->hMask,
                                        identComb, allZNonNeg, 0, 0, 0, &uvShift);
    }
    if (!leafFn) {
        leafFn = igfxgl_sse2_pick_leaf(blendMode, useMorton, cfg->wMask, cfg->hMask,
                                       identComb, allZNonNeg, 0, 0, 0, &uvShift);
    }
    if (!leafFn) {
        igfxgl_spans_flat_z2_mmx(cfg, items, count);
        return;
    }

    a.texPx = useMorton ? cfg->mortonPx : cfg->texPx;
    a.dz6 = dz6;
    a.hMask = cfg->hMask;
    a.wMask = cfg->wMask;
    a.dv16 = 0u;
    a.du16 = 0u;
    a.cMinusZ = 0u;
    a.dv16_2 = 0u;
    a.du16_2 = 0u;
    a.zEnd = NULL;
    a.dz6_2 = dz6 * 2;
    a.wShift = cfg->wShift;
    a.cmul = sse2_pack_u16x4(cfg->combMul);
    a.cadd = sse2_pack_u16x4(cfg->combAdd);
    a.extra = 0x00FF00FF00FF00FFull;
    a.c255 = 0x00FF00FF00FF00FFull;

    if (cfg->fogMode <= 1u) {
        IGFXGL_MMX_ASM_ROW row;
        a.rowStride = (uint32_t)sizeof(IGFXGL_MMX_ASM_ROW);
        a.rowCur = (const uint8_t *)&row;
        a.rowEnd = (const uint8_t *)(&row + 1);
        for (i = 0; i < count; i++) {
            const IGFXGL_MMX_SPAN_ITEM *it = &items[i];
            if (it->len <= 0) continue;
            a.du16 = it->du16 << uvShift;
            a.dv16 = it->dv16 << uvShift;
            a.cMinusZ = (uintptr_t)it->cDst - (uintptr_t)it->zDst;
            row.zDst = it->zDst;
            row.zEnd = it->zDst + it->len;
            row.z6 = it->z6;
            row.v16 = it->v16 << uvShift;
            row.u16 = it->u16 << uvShift;
            leafFn(&a);
        }
    } else {
        IGFXGL_MMX_ASM_VROW vrow;
        uint16_t fm[4], fa[4];
        a.rowStride = (uint32_t)sizeof(IGFXGL_MMX_ASM_VROW);
        a.rowCur = (const uint8_t *)&vrow;
        a.rowEnd = (const uint8_t *)(&vrow + 1);
        vrow.padV = 0u;
        for (i = 0; i < count; i++) {
            const IGFXGL_MMX_SPAN_ITEM *it = &items[i];
            if (it->len <= 0) continue;
            sse2_fold_fog_mid(cfg->combMul, cfg->fogCol32,
                              it->fg16 + dfg16Dx * (it->len >> 1), fm, fa);
            a.du16 = it->du16 << uvShift;
            a.dv16 = it->dv16 << uvShift;
            a.cMinusZ = (uintptr_t)it->cDst - (uintptr_t)it->zDst;
            vrow.zDst = it->zDst;
            vrow.zEnd = it->zDst + it->len;
            vrow.z6 = it->z6;
            vrow.v16 = it->v16 << uvShift;
            vrow.u16 = it->u16 << uvShift;
            vrow.cmul = sse2_pack_u16x4(fm);
            vrow.cadd = sse2_pack_u16x4(fa);
            leafFn(&a);
        }
    }
}

/* ---- Round 27: Contiguous-Pair SSE2 Strip Wireframe Line Rasterizer ----- */

static __inline int32_t sse2_mul_inv31(int32_t d, int32_t inv31)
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

static __inline int32_t sse2_div_ceil_i32(int32_t a, int32_t b) {
    if (a >= 0) return (a + b - 1) / b;
    return a / b;
}

static __inline int32_t sse2_div_floor_i32(int32_t a, int32_t b) {
    if (a >= 0) return a / b;
    return (a - b + 1) / b;
}

static __inline int sse2_clip_fast_line_y(
    int32_t clipT, int32_t clipB,
    int32_t *ioX16, int32_t *ioY16,
    int32_t dx16, int32_t dy16,
    int32_t *ioZ6, int32_t dz6,
    int32_t *ioCount, int32_t *outIStart)
{
    int32_t y16 = *ioY16;
    int32_t count = *ioCount;
    int32_t loY = clipT << 16;
    int32_t hiY = (clipB << 16) - 1;
    int32_t iStart = 0, iEnd = count;

    if (dy16 == 0) {
        if (y16 < loY || y16 > hiY) return 0;
    } else if (dy16 > 0) {
        int32_t t0 = sse2_div_ceil_i32(loY - y16, dy16);
        int32_t t1 = sse2_div_floor_i32(hiY - y16, dy16);
        if (t0 > iStart) iStart = t0;
        if (t1 < iEnd) iEnd = t1;
    } else {
        int32_t pdy = -dy16;
        int32_t t0 = sse2_div_ceil_i32(y16 - hiY, pdy);
        int32_t t1 = sse2_div_floor_i32(y16 - loY, pdy);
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

static __inline void sse2_line_color_setup(
    uint32_t cA,
    uint32_t cB,
    int32_t  steps,
    int32_t  iStart,
    __m128i *outCol32,
    __m128i *outDCol32)
{
    const __m128i zero = _mm_setzero_si128();
    int32_t inv16 = igfxgl_inv16[steps];
    int32_t invA = inv16 >> 1;
    int32_t invB = inv16 - invA;
    __m128i invVec = _mm_set1_epi32((invA & 0xFFFF) | (invB << 16));
    __m128i cA16 = _mm_unpacklo_epi8(_mm_cvtsi32_si128((int)cA), zero);
    __m128i cB16 = _mm_unpacklo_epi8(_mm_cvtsi32_si128((int)cB), zero);
    __m128i diff16 = _mm_sub_epi16(cB16, cA16);
    __m128i dCol32 = _mm_madd_epi16(_mm_unpacklo_epi16(diff16, diff16), invVec);
    __m128i col32 = _mm_or_si128(_mm_slli_epi32(_mm_unpacklo_epi16(cA16, zero), 16),
                                 _mm_set1_epi32(32768));
    if (iStart != 0) {
        __m128i isV = _mm_set1_epi32(iStart);
        __m128i p02 = _mm_mul_epu32(dCol32, isV);
        __m128i p13 = _mm_mul_epu32(_mm_srli_si128(dCol32, 4), isV);
        __m128i off32 = _mm_unpacklo_epi32(_mm_shuffle_epi32(p02, 0x08),
                                           _mm_shuffle_epi32(p13, 0x08));
        col32 = _mm_add_epi32(col32, off32);
    }
    *outCol32 = col32;
    *outDCol32 = dCol32;
}

static __inline int sse2_line_bin_push(
    IGFXGL_LINE_SLICE_BINS *bins,
    int32_t                 s,
    uint32_t                entry)
{
    uint32_t cnt = bins->count[s];
    if (__builtin_expect(cnt >= bins->cap[s], 0)) {
        if (!igfxgl_line_bin_grow(bins, s)) return 0;
    }
    bins->idx[s][cnt] = entry;
    bins->count[s] = cnt + 1u;
    return 1;
}

void igfxgl_bin_indexed_lines_append_sse2(
    const IGFXGL_PIPELINE  *p,
    const IGFXGL_FB        *fb,
    const IGFXGL_PRIM_STATE *st,
    const IGFXGL_LINE_VERT *objVerts,
    const IGFXGL_XFORM_V   *xfVerts,
    const uint32_t         *indices,
    uint32_t                lineStart,
    uint32_t                lineCount,
    int32_t                 yStart,
    int32_t                 yEnd,
    int32_t                 stripH,
    int32_t                 numStrips,
    IGFXGL_LINE_SLICE_BINS *bins,
    uint32_t               *outFastCount,
    uint32_t                outStats[3])
{
    uint32_t k, fastCnt = 0u, flatCnt = 0u, smoothCnt = 0u, fbCnt = 0u;
    const uint32_t stFlags = st->flags;
    const int isFlat = (stFlags & IGFXGL_PF_FLAT) != 0u;
    const int isOpaque = !(stFlags & (IGFXGL_PF_BLEND | IGFXGL_PF_ALPHA_TEST |
                                      IGFXGL_PF_STENCIL_TEST)) &&
                         (stFlags & IGFXGL_PF_COLOR_MASK_ALL) && (fb->color != NULL);
    const int needZ = ((stFlags & (IGFXGL_PF_DEPTH_TEST | IGFXGL_PF_DEPTH_WRITE)) != 0u) &&
                      (fb->depth != NULL);
    const int32_t clipL = fb->clipL, clipR = fb->clipR, fbH = fb->height;
    const uint32_t innerW = (clipR - clipL > 2) ? (uint32_t)(clipR - clipL - 2) : 0u;
    const uint32_t innerH = (fbH > 2) ? (uint32_t)(fbH - 2) : 0u;
    const int shift = (stripH == 64) ? 6 : ((stripH == 32) ? 5 : 0);
    const uint32_t *idxPtr = indices ? (indices + (size_t)lineStart * 2u) : NULL;
    const uint32_t *pairPtr = p->lineDirectPairs ? (p->lineDirectPairs + lineStart) : NULL;
    const uint32_t ySpanU = (yEnd > yStart) ? (uint32_t)(yEnd - yStart) : 0u;
    int32_t s;

    if (!pairPtr && !idxPtr) {
        if (outFastCount) *outFastCount = 0u;
        if (outStats) { outStats[0] = 0u; outStats[1] = 0u; outStats[2] = 0u; }
        return;
    }

    if (__builtin_expect(pairPtr != NULL && isOpaque && shift != 0, 1)) {
        for (k = 0u; k < lineCount; k++) {
            uint32_t entry = pairPtr[k];
            uint32_t i0 = entry & 0x7FFFu;
            uint32_t i1 = entry >> 15;
            const IGFXGL_XFORM_V *va = &xfVerts[i0];
            const IGFXGL_XFORM_V *vb = &xfVerts[i1];
            uint32_t za = (uint32_t)va->z6;
            uint32_t zb = (uint32_t)vb->z6;

            if (__builtin_expect(((za | zb) & IGFXGL_XF_FLAG_MASK) == 0u, 1)) {
                int32_t x16 = va->x16, y16 = va->y16;
                int32_t dx = vb->x16 - x16;
                int32_t dy = vb->y16 - y16;
                int32_t sxMask = dx >> 31, syMask = dy >> 31;
                uint32_t adx = ((uint32_t)dx ^ (uint32_t)sxMask) - (uint32_t)sxMask;
                uint32_t ady = ((uint32_t)dy ^ (uint32_t)syMask) - (uint32_t)syMask;
                uint32_t maxd = (adx >= ady) ? adx : ady;
                int32_t steps = (int32_t)((maxd + 32768u) >> 16);
                if (steps <= 1) {
                    if (steps == 0) {
                        int32_t y0p = y16 >> 16;
                        if ((uint32_t)(y0p - yStart) < ySpanU) {
                            int32_t s0 = (y0p - yStart) >> shift;
                            uint32_t dotEntry = IGFXGL_LBIN_DOT |
                                                ((va->color == vb->color) ? (i0 | (i0 << 15)) : entry);
                            if (s0 >= numStrips) s0 = numStrips - 1;
                            sse2_line_bin_push(bins, s0, dotEntry);
                            flatCnt++;
                            fastCnt++;
                        }
                    } else {
                        int32_t y0p = y16 >> 16;
                        int32_t y1p = vb->y16 >> 16;
                        int32_t mnY = (y0p < y1p) ? y0p : y1p;
                        int32_t mxY = ((y0p > y1p) ? y0p : y1p) + 1;
                        if (mxY > yStart && mnY < yEnd) {
                            int32_t bMin = (mnY < yStart) ? yStart : mnY;
                            int32_t bMax = (mxY > yEnd) ? yEnd : mxY;
                            int32_t s0 = (bMin - yStart) >> shift;
                            int32_t s1 = (bMax - 1 - yStart) >> shift;
                            uint32_t same = (uint32_t)(isFlat || (va->color == vb->color));
                            if (s1 >= numStrips) s1 = numStrips - 1;
                            sse2_line_bin_push(bins, s0, entry);
                            if (s1 != s0) {
                                for (s = s0 + 1; s <= s1; s++) {
                                    if (!sse2_line_bin_push(bins, s, entry)) break;
                                }
                            }
                            flatCnt += same;
                            smoothCnt += (1u - same);
                            fastCnt++;
                        }
                    }
                    continue;
                }
                if (__builtin_expect((uint32_t)(steps - 2) <= 254u, 1)) {
                    int32_t x0p = x16 >> 16;
                    int32_t y0p = y16 >> 16;
                    int32_t x1p = vb->x16 >> 16;
                    int32_t y1p = vb->y16 >> 16;
                    if (__builtin_expect(
                            (uint32_t)(x0p - (clipL + 1)) < innerW &&
                            (uint32_t)(x1p - (clipL + 1)) < innerW &&
                            (uint32_t)(y0p - 1) < innerH &&
                            (uint32_t)(y1p - 1) < innerH &&
                            (!needZ || ((za - 256u) <= 0x3FFFFDFFu &&
                                        (zb - 256u) <= 0x3FFFFDFFu)), 1)) {
                        int exactY = (((uint32_t)(vb->y16 + 128) & 0xFFFFu) > 256u);
                        int32_t mnY = ((y0p < y1p) ? y0p : y1p) - (exactY ? 0 : 1);
                        int32_t mxY = ((y0p > y1p) ? y0p : y1p) + (exactY ? 1 : 2);
                        if (mxY > yStart && mnY < yEnd) {
                            int32_t bMin = (mnY < yStart) ? yStart : mnY;
                            int32_t bMax = (mxY > yEnd) ? yEnd : mxY;
                            int32_t s0 = (bMin - yStart) >> shift;
                            int32_t s1 = (bMax - 1 - yStart) >> shift;
                            uint32_t same = (uint32_t)(isFlat || (va->color == vb->color));
                            if (s1 >= numStrips) s1 = numStrips - 1;
                            sse2_line_bin_push(bins, s0, entry);
                            if (s1 != s0) {
                                for (s = s0 + 1; s <= s1; s++) {
                                    if (!sse2_line_bin_push(bins, s, entry)) break;
                                }
                            }
                            flatCnt += same;
                            smoothCnt += (1u - same);
                            fastCnt++;
                        }
                        continue;
                    }
                    {
                        int32_t inv31 = igfxgl_inv_steps31[steps];
                        int32_t dx16 = sse2_mul_inv31(dx, inv31);
                        int32_t dy16 = sse2_mul_inv31(dy, inv31);
                        int32_t xEndPx = (x16 + steps * dx16) >> 16;
                        int32_t yEndPx = (y16 + steps * dy16) >> 16;
                        if ((uint32_t)(dy16 + 131071) <= 262142u &&
                            xEndPx >= clipL && xEndPx < clipR &&
                            yEndPx >= 0 && yEndPx < fbH) {
                            int32_t z6 = needZ ? (int32_t)za : 0;
                            int32_t dz6 = needZ ? sse2_mul_inv31((int32_t)zb - z6, inv31) : 0;
                            uint32_t zEnd = (uint32_t)z6 + (uint32_t)steps * (uint32_t)dz6;
                            if (!needZ || (zEnd <= 0x3FFFFFFFu &&
                                           ((uint32_t)dz6 + 0x1FFFFFFFu) <= 0x3FFFFFFEu)) {
                                int32_t mnY = (y0p < yEndPx) ? y0p : yEndPx;
                                int32_t mxY = ((y0p > yEndPx) ? y0p : yEndPx) + 1;
                                if (mxY > yStart && mnY < yEnd) {
                                    int32_t bMin = (mnY < yStart) ? yStart : mnY;
                                    int32_t bMax = (mxY > yEnd) ? yEnd : mxY;
                                    int32_t s0 = (bMin - yStart) >> shift;
                                    int32_t s1 = (bMax - 1 - yStart) >> shift;
                                    uint32_t same = (uint32_t)(isFlat || (va->color == vb->color));
                                    if (s1 >= numStrips) s1 = numStrips - 1;
                                    for (s = s0; s <= s1; s++) {
                                        if (!sse2_line_bin_push(bins, s, entry)) break;
                                    }
                                    flatCnt += same;
                                    smoothCnt += (1u - same);
                                    fastCnt++;
                                }
                                continue;
                            }
                        }
                    }
                }
            } else if (((za & zb) & IGFXGL_XF_CLIPPED) != 0u && ((za & zb & 0x3Fu) != 0u)) {
                continue;
            }
            igfxgl_line_bin_add_slow(p, fb, st, objVerts, xfVerts, i0, i1,
                                     isOpaque, isFlat, needZ,
                                     yStart, yEnd, stripH, numStrips, shift,
                                     bins, &flatCnt, &smoothCnt, &fbCnt);
        }
        if (outFastCount) *outFastCount = fastCnt;
        if (outStats) {
            outStats[0] = flatCnt;
            outStats[1] = smoothCnt;
            outStats[2] = fbCnt;
        }
        return;
    }

    for (k = 0u; k < lineCount; k++) {
        uint32_t i0, i1, entry;
        const IGFXGL_XFORM_V *va, *vb;
        uint32_t za, zb;
        if (pairPtr) {
            entry = pairPtr[k];
            i0 = entry & 0x7FFFu;
            i1 = entry >> 15;
        } else {
            i0 = idxPtr[k * 2u];
            i1 = idxPtr[k * 2u + 1u];
            entry = (((i0 | i1) & ~0x7FFFu) == 0u)
                    ? (i0 | (i1 << 15))
                    : (IGFXGL_LBIN_UNPACKED | (lineStart + k));
        }
        va = &xfVerts[i0];
        vb = &xfVerts[i1];
        za = (uint32_t)va->z6;
        zb = (uint32_t)vb->z6;

        if (((za & zb) & IGFXGL_XF_CLIPPED) != 0u && ((za & zb & 0x3Fu) != 0u)) {
            continue;
        }
        if (__builtin_expect(isOpaque && ((za | zb) & IGFXGL_XF_FLAG_MASK) == 0u, 1)) {
            int32_t x16 = va->x16, y16 = va->y16;
            int32_t dx = vb->x16 - x16;
            int32_t dy = vb->y16 - y16;
            int32_t sxMask = dx >> 31, syMask = dy >> 31;
            uint32_t adx = ((uint32_t)dx ^ (uint32_t)sxMask) - (uint32_t)sxMask;
            uint32_t ady = ((uint32_t)dy ^ (uint32_t)syMask) - (uint32_t)syMask;
            uint32_t maxd = (adx >= ady) ? adx : ady;
            int32_t steps = (int32_t)((maxd + 32768u) >> 16);
            if (steps <= 1) {
                if (steps == 0) {
                    int32_t y0p = y16 >> 16;
                    if (y0p >= yStart && y0p < yEnd) {
                        int32_t s0 = shift ? ((y0p - yStart) >> shift) : ((y0p - yStart) / stripH);
                        uint32_t dotEntry = ((entry & 0x80000000u) == 0u)
                            ? (IGFXGL_LBIN_DOT | ((va->color == vb->color) ? (i0 | (i0 << 15)) : entry))
                            : entry;
                        if (s0 < 0) s0 = 0;
                        if (s0 >= numStrips) s0 = numStrips - 1;
                        sse2_line_bin_push(bins, s0, dotEntry);
                        flatCnt++;
                        fastCnt++;
                    }
                } else {
                    int32_t y0p = y16 >> 16;
                    int32_t y1p = vb->y16 >> 16;
                    int32_t mnY = (y0p < y1p) ? y0p : y1p;
                    int32_t mxY = ((y0p > y1p) ? y0p : y1p) + 1;
                    if (mxY > yStart && mnY < yEnd) {
                        int32_t bMin = (mnY < yStart) ? yStart : mnY;
                        int32_t bMax = (mxY > yEnd) ? yEnd : mxY;
                        int32_t s0 = shift ? ((bMin - yStart) >> shift) : ((bMin - yStart) / stripH);
                        int32_t s1 = shift ? ((bMax - 1 - yStart) >> shift) : ((bMax - 1 - yStart) / stripH);
                        uint32_t same = (uint32_t)(isFlat || (va->color == vb->color));
                        if (s0 < 0) s0 = 0;
                        if (s1 >= numStrips) s1 = numStrips - 1;
                        sse2_line_bin_push(bins, s0, entry);
                        if (s1 != s0) {
                            for (s = s0 + 1; s <= s1; s++) {
                                if (!sse2_line_bin_push(bins, s, entry)) break;
                            }
                        }
                        flatCnt += same;
                        smoothCnt += (1u - same);
                        fastCnt++;
                    }
                }
                continue;
            }
            if (__builtin_expect((uint32_t)(steps - 2) <= 254u, 1)) {
                int32_t x0p = x16 >> 16;
                int32_t y0p = y16 >> 16;
                int32_t x1p = vb->x16 >> 16;
                int32_t y1p = vb->y16 >> 16;
                if (__builtin_expect(
                        (uint32_t)(x0p - (clipL + 1)) < innerW &&
                        (uint32_t)(x1p - (clipL + 1)) < innerW &&
                        (uint32_t)(y0p - 1) < innerH &&
                        (uint32_t)(y1p - 1) < innerH &&
                        (!needZ || ((za - 256u) <= 0x3FFFFDFFu &&
                                    (zb - 256u) <= 0x3FFFFDFFu)), 1)) {
                    int exactY = (((uint32_t)(vb->y16 + 128) & 0xFFFFu) > 256u);
                    int32_t mnY = ((y0p < y1p) ? y0p : y1p) - (exactY ? 0 : 1);
                    int32_t mxY = ((y0p > y1p) ? y0p : y1p) + (exactY ? 1 : 2);
                    if (mxY > yStart && mnY < yEnd) {
                        int32_t bMin = (mnY < yStart) ? yStart : mnY;
                        int32_t bMax = (mxY > yEnd) ? yEnd : mxY;
                        int32_t s0 = shift ? ((bMin - yStart) >> shift) : ((bMin - yStart) / stripH);
                        int32_t s1 = shift ? ((bMax - 1 - yStart) >> shift) : ((bMax - 1 - yStart) / stripH);
                        uint32_t same = (uint32_t)(isFlat || (va->color == vb->color));
                        if (s0 < 0) s0 = 0;
                        if (s1 >= numStrips) s1 = numStrips - 1;
                        sse2_line_bin_push(bins, s0, entry);
                        if (s1 != s0) {
                            for (s = s0 + 1; s <= s1; s++) {
                                if (!sse2_line_bin_push(bins, s, entry)) break;
                            }
                        }
                        flatCnt += same;
                        smoothCnt += (1u - same);
                        fastCnt++;
                    }
                    continue;
                }
                {
                    int32_t inv31 = igfxgl_inv_steps31[steps];
                    int32_t dx16 = sse2_mul_inv31(dx, inv31);
                    int32_t dy16 = sse2_mul_inv31(dy, inv31);
                    int32_t xEndPx = (x16 + steps * dx16) >> 16;
                    int32_t yEndPx = (y16 + steps * dy16) >> 16;
                    if ((uint32_t)(dy16 + 131071) <= 262142u &&
                        xEndPx >= clipL && xEndPx < clipR &&
                        yEndPx >= 0 && yEndPx < fbH) {
                        int32_t z6 = needZ ? (int32_t)za : 0;
                        int32_t dz6 = needZ ? sse2_mul_inv31((int32_t)zb - z6, inv31) : 0;
                        uint32_t zEnd = (uint32_t)z6 + (uint32_t)steps * (uint32_t)dz6;
                        if (!needZ || (zEnd <= 0x3FFFFFFFu &&
                                       ((uint32_t)dz6 + 0x1FFFFFFFu) <= 0x3FFFFFFEu)) {
                            int32_t mnY = (y0p < yEndPx) ? y0p : yEndPx;
                            int32_t mxY = ((y0p > yEndPx) ? y0p : yEndPx) + 1;
                            if (mxY > yStart && mnY < yEnd) {
                                int32_t bMin = (mnY < yStart) ? yStart : mnY;
                                int32_t bMax = (mxY > yEnd) ? yEnd : mxY;
                                int32_t s0 = shift ? ((bMin - yStart) >> shift) : ((bMin - yStart) / stripH);
                                int32_t s1 = shift ? ((bMax - 1 - yStart) >> shift) : ((bMax - 1 - yStart) / stripH);
                                uint32_t same = (uint32_t)(isFlat || (va->color == vb->color));
                                if (s0 < 0) s0 = 0;
                                if (s1 >= numStrips) s1 = numStrips - 1;
                                for (s = s0; s <= s1; s++) {
                                    if (!sse2_line_bin_push(bins, s, entry)) break;
                                }
                                flatCnt += same;
                                smoothCnt += (1u - same);
                                fastCnt++;
                            }
                            continue;
                        }
                    }
                }
            }
        }
        igfxgl_line_bin_add_slow(p, fb, st, objVerts, xfVerts, i0, i1,
                                 isOpaque, isFlat, needZ,
                                 yStart, yEnd, stripH, numStrips, shift,
                                 bins, &flatCnt, &smoothCnt, &fbCnt);
    }

    if (outFastCount) *outFastCount = fastCnt;
    if (outStats) {
        outStats[0] = flatCnt;
        outStats[1] = smoothCnt;
        outStats[2] = fbCnt;
    }
}

void igfxgl_bin_indexed_lines_range_sse2(
    const IGFXGL_PIPELINE  *p,
    const IGFXGL_FB        *fb,
    const IGFXGL_PRIM_STATE *st,
    const IGFXGL_LINE_VERT *objVerts,
    const IGFXGL_XFORM_V   *xfVerts,
    const uint32_t         *indices,
    uint32_t                lineStart,
    uint32_t                lineCount,
    int32_t                 yStart,
    int32_t                 yEnd,
    int32_t                 stripH,
    int32_t                 numStrips,
    IGFXGL_LINE_SLICE_BINS *bins,
    uint32_t               *outFastCount,
    uint32_t                outStats[3])
{
    int32_t s;
    for (s = 0; s < numStrips; s++) {
        bins->count[s] = 0u;
    }
    bins->slowCount = 0u;
    igfxgl_bin_indexed_lines_append_sse2(p, fb, st, objVerts, xfVerts, indices,
                                         lineStart, lineCount, yStart, yEnd, stripH,
                                         numStrips, bins, outFastCount, outStats);
}
void igfxgl_raster_indexed_lines_bin_sse2(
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

    #define SSE2_STEP_ROW(ADYS) do { \
        yf += (ADYS); \
        if (yf >= 65536u) { \
            if (yf >= 131072u) { rowOff += rowStep2; yf -= 131072u; } \
            else               { rowOff += rowStep;  yf -= 65536u; } \
        } \
    } while (0)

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
                int32_t x16, y16, dx, dy, steps;
                uint32_t adx, ady, maxd;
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
                x16 = va->x16; y16 = va->y16;
                dx = vb->x16 - x16; dy = vb->y16 - y16;
                adx = (dx < 0) ? (uint32_t)(0u - (uint32_t)dx) : (uint32_t)dx;
                ady = (dy < 0) ? (uint32_t)(0u - (uint32_t)dy) : (uint32_t)dy;
                maxd = (adx >= ady) ? adx : ady;
                steps = (int32_t)((maxd + 32768u) >> 16);
                if (steps <= 1) {
                    if (steps == 0) {
                        int32_t py = y16 >> 16;
                        if (py >= clipT && py < clipB) {
                            int32_t idx = py * w + (x16 >> 16);
                            uint32_t zu = (uint32_t)(va->z6 >> 6);
                            if (zu < zBuf[idx]) { zBuf[idx] = zu; cBuf[idx] = vb->color; }
                        }
                    } else {
                        int32_t py0 = y16 >> 16, py1 = vb->y16 >> 16;
                        uint32_t cB1 = vb->color;
                        if (py0 >= clipT && py0 < clipB) {
                            int32_t idx = py0 * w + (x16 >> 16);
                            uint32_t zu = (uint32_t)(va->z6 >> 6);
                            if (zu < zBuf[idx]) { zBuf[idx] = zu; cBuf[idx] = isFlat ? cB1 : va->color; }
                        }
                        if (py1 >= clipT && py1 < clipB) {
                            int32_t idx = py1 * w + (vb->x16 >> 16);
                            uint32_t zu = (uint32_t)(vb->z6 >> 6);
                            if (zu < zBuf[idx]) { zBuf[idx] = zu; cBuf[idx] = cB1; }
                        }
                    }
                    continue;
                }
                {
                    int32_t inv31 = igfxgl_inv_steps31[steps];
                    int32_t dx16 = sse2_mul_inv31(dx, inv31);
                    int32_t dy16 = sse2_mul_inv31(dy, inv31);
                    int32_t z6 = va->z6;
                    int32_t dz6 = sse2_mul_inv31(vb->z6 - z6, inv31);
                    int32_t count = steps, iStart = 0, i;
                    int32_t yEnd16 = y16 + count * dy16;
                    if (!(y16 >= loY && y16 <= hiY && yEnd16 >= loY && yEnd16 <= hiY)) {
                        if (!sse2_clip_fast_line_y(clipT, clipB, &x16, &y16, dx16, dy16,
                                                   &z6, dz6, &count, &iStart)) {
                            continue;
                        }
                    }
                    {
                        int32_t rowOff = (y16 >> 16) * w;
                        int32_t rowStep = (dy16 >= 0) ? w : -w;
                        int32_t rowStep2 = rowStep + rowStep;
                        uint32_t yf = (dy16 >= 0) ? (uint32_t)(y16 & 0xFFFF)
                                                  : (65535u - (uint32_t)(y16 & 0xFFFF));
                        uint32_t adyS = (uint32_t)((dy16 >= 0) ? dy16 : -dy16);
                        uint32_t cA = va->color, cB = vb->color;
                        if (isFlat || cA == cB) {
                            for (i = 0; i <= count; i++) {
                                int32_t idx = rowOff + (x16 >> 16);
                                uint32_t zu = (uint32_t)(z6 >> 6);
                                if (zu < zBuf[idx]) { zBuf[idx] = zu; cBuf[idx] = cB; }
                                x16 += dx16; z6 += dz6;
                                SSE2_STEP_ROW(adyS);
                            }
                        } else {
                            __m128i col32, dCol32;
                            sse2_line_color_setup(cA, cB, steps, iStart, &col32, &dCol32);
                            for (i = 0; i <= count; i++) {
                                int32_t idx = rowOff + (x16 >> 16);
                                uint32_t zu = (uint32_t)(z6 >> 6);
                                if (zu < zBuf[idx]) {
                                    __m128i c16 = _mm_srli_epi32(col32, 16);
                                    __m128i p16 = _mm_packs_epi32(c16, c16);
                                    zBuf[idx] = zu;
                                    cBuf[idx] = (uint32_t)_mm_cvtsi128_si32(_mm_packus_epi16(p16, p16));
                                }
                                col32 = _mm_add_epi32(col32, dCol32);
                                x16 += dx16; z6 += dz6;
                                SSE2_STEP_ROW(adyS);
                            }
                        }
                    }
                }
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
                int32_t x16, y16, dx, dy, steps;
                uint32_t adx, ady, maxd;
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
                x16 = va->x16; y16 = va->y16;
                dx = vb->x16 - x16; dy = vb->y16 - y16;
                adx = (dx < 0) ? (uint32_t)(0u - (uint32_t)dx) : (uint32_t)dx;
                ady = (dy < 0) ? (uint32_t)(0u - (uint32_t)dy) : (uint32_t)dy;
                maxd = (adx >= ady) ? adx : ady;
                steps = (int32_t)((maxd + 32768u) >> 16);
                if (steps <= 1) {
                    if (steps == 0) {
                        int32_t py = y16 >> 16;
                        if (py >= clipT && py < clipB) cBuf[py * w + (x16 >> 16)] = vb->color;
                    } else {
                        int32_t py0 = y16 >> 16, py1 = vb->y16 >> 16;
                        uint32_t cB1 = vb->color;
                        if (py0 >= clipT && py0 < clipB) cBuf[py0 * w + (x16 >> 16)] = isFlat ? cB1 : va->color;
                        if (py1 >= clipT && py1 < clipB) cBuf[py1 * w + (vb->x16 >> 16)] = cB1;
                    }
                    continue;
                }
                {
                    int32_t inv31 = igfxgl_inv_steps31[steps];
                    int32_t dx16 = sse2_mul_inv31(dx, inv31);
                    int32_t dy16 = sse2_mul_inv31(dy, inv31);
                    int32_t z6 = 0, count = steps, iStart = 0, i;
                    int32_t yEnd16 = y16 + count * dy16;
                    if (!(y16 >= loY && y16 <= hiY && yEnd16 >= loY && yEnd16 <= hiY)) {
                        if (!sse2_clip_fast_line_y(clipT, clipB, &x16, &y16, dx16, dy16,
                                                   &z6, 0, &count, &iStart)) {
                            continue;
                        }
                    }
                    {
                        int32_t rowOff = (y16 >> 16) * w;
                        int32_t rowStep = (dy16 >= 0) ? w : -w;
                        int32_t rowStep2 = rowStep + rowStep;
                        uint32_t yf = (dy16 >= 0) ? (uint32_t)(y16 & 0xFFFF)
                                                  : (65535u - (uint32_t)(y16 & 0xFFFF));
                        uint32_t adyS = (uint32_t)((dy16 >= 0) ? dy16 : -dy16);
                        uint32_t cA = va->color, cB = vb->color;
                        if (isFlat || cA == cB) {
                            for (i = 0; i <= count; i++) {
                                cBuf[rowOff + (x16 >> 16)] = cB;
                                x16 += dx16;
                                SSE2_STEP_ROW(adyS);
                            }
                        } else {
                            __m128i col32, dCol32;
                            sse2_line_color_setup(cA, cB, steps, iStart, &col32, &dCol32);
                            for (i = 0; i <= count; i++) {
                                __m128i c16 = _mm_srli_epi32(col32, 16);
                                __m128i p16 = _mm_packs_epi32(c16, c16);
                                cBuf[rowOff + (x16 >> 16)] = (uint32_t)_mm_cvtsi128_si32(_mm_packus_epi16(p16, p16));
                                col32 = _mm_add_epi32(col32, dCol32);
                                x16 += dx16;
                                SSE2_STEP_ROW(adyS);
                            }
                        }
                    }
                }
            }
        }
    }
    #undef SSE2_STEP_ROW
}

void igfxgl_raster_deferred_lines_bin_sse2(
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

    #define SSE2_STEP_ROW(ADYS) do { \
        yf += (ADYS); \
        if (yf >= 65536u) { \
            if (yf >= 131072u) { rowOff += rowStep2; yf -= 131072u; } \
            else               { rowOff += rowStep;  yf -= 65536u; } \
        } \
    } while (0)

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
                    int32_t x16, y16, dx, dy, steps;
                    uint32_t adx, ady, maxd;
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
                    x16 = va->x16; y16 = va->y16;
                    dx = vb->x16 - x16; dy = vb->y16 - y16;
                    adx = (dx < 0) ? (uint32_t)(0u - (uint32_t)dx) : (uint32_t)dx;
                    ady = (dy < 0) ? (uint32_t)(0u - (uint32_t)dy) : (uint32_t)dy;
                    maxd = (adx >= ady) ? adx : ady;
                    steps = (int32_t)((maxd + 32768u) >> 16);
                    if (steps <= 1) {
                        if (steps == 0) {
                            int32_t py = y16 >> 16;
                            if (py >= clipT && py < clipB) {
                                int32_t idx = py * w + (x16 >> 16);
                                uint32_t zu = (uint32_t)(va->z6 >> 6);
                                if (zu < zBuf[idx]) { zBuf[idx] = zu; cBuf[idx] = vb->color; }
                            }
                        } else {
                            int32_t py0 = y16 >> 16, py1 = vb->y16 >> 16;
                            uint32_t cB1 = vb->color;
                            if (py0 >= clipT && py0 < clipB) {
                                int32_t idx = py0 * w + (x16 >> 16);
                                uint32_t zu = (uint32_t)(va->z6 >> 6);
                                if (zu < zBuf[idx]) { zBuf[idx] = zu; cBuf[idx] = isFlat ? cB1 : va->color; }
                            }
                            if (py1 >= clipT && py1 < clipB) {
                                int32_t idx = py1 * w + (vb->x16 >> 16);
                                uint32_t zu = (uint32_t)(vb->z6 >> 6);
                                if (zu < zBuf[idx]) { zBuf[idx] = zu; cBuf[idx] = cB1; }
                            }
                        }
                        continue;
                    }
                    {
                        int32_t inv31 = igfxgl_inv_steps31[steps];
                        int32_t dx16 = sse2_mul_inv31(dx, inv31);
                        int32_t dy16 = sse2_mul_inv31(dy, inv31);
                        int32_t z6 = va->z6;
                        int32_t dz6 = sse2_mul_inv31(vb->z6 - z6, inv31);
                        int32_t count = steps, iStart = 0, i;
                        int32_t yEnd16 = y16 + count * dy16;
                        if (!(y16 >= loY && y16 <= hiY && yEnd16 >= loY && yEnd16 <= hiY)) {
                            if (!sse2_clip_fast_line_y(clipT, clipB, &x16, &y16, dx16, dy16,
                                                       &z6, dz6, &count, &iStart)) {
                                continue;
                            }
                        }
                        {
                            int32_t rowOff = (y16 >> 16) * w;
                            int32_t rowStep = (dy16 >= 0) ? w : -w;
                            int32_t rowStep2 = rowStep + rowStep;
                            uint32_t yf = (dy16 >= 0) ? (uint32_t)(y16 & 0xFFFF)
                                                      : (65535u - (uint32_t)(y16 & 0xFFFF));
                            uint32_t adyS = (uint32_t)((dy16 >= 0) ? dy16 : -dy16);
                            uint32_t cA = va->color, cB = vb->color;
                            if (isFlat || cA == cB) {
                                for (i = 0; i <= count; i++) {
                                    int32_t idx = rowOff + (x16 >> 16);
                                    uint32_t zu = (uint32_t)(z6 >> 6);
                                    if (zu < zBuf[idx]) { zBuf[idx] = zu; cBuf[idx] = cB; }
                                    x16 += dx16; z6 += dz6;
                                    SSE2_STEP_ROW(adyS);
                                }
                            } else {
                                __m128i col32, dCol32;
                                sse2_line_color_setup(cA, cB, steps, iStart, &col32, &dCol32);
                                for (i = 0; i <= count; i++) {
                                    int32_t idx = rowOff + (x16 >> 16);
                                    uint32_t zu = (uint32_t)(z6 >> 6);
                                    if (zu < zBuf[idx]) {
                                        __m128i c16 = _mm_srli_epi32(col32, 16);
                                        __m128i p16 = _mm_packs_epi32(c16, c16);
                                        zBuf[idx] = zu;
                                        cBuf[idx] = (uint32_t)_mm_cvtsi128_si32(_mm_packus_epi16(p16, p16));
                                    }
                                    col32 = _mm_add_epi32(col32, dCol32);
                                    x16 += dx16; z6 += dz6;
                                    SSE2_STEP_ROW(adyS);
                                }
                            }
                        }
                    }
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
                    int32_t x16, y16, dx, dy, steps;
                    uint32_t adx, ady, maxd;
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
                    x16 = va->x16; y16 = va->y16;
                    dx = vb->x16 - x16; dy = vb->y16 - y16;
                    adx = (dx < 0) ? (uint32_t)(0u - (uint32_t)dx) : (uint32_t)dx;
                    ady = (dy < 0) ? (uint32_t)(0u - (uint32_t)dy) : (uint32_t)dy;
                    maxd = (adx >= ady) ? adx : ady;
                    steps = (int32_t)((maxd + 32768u) >> 16);
                    if (steps <= 1) {
                        if (steps == 0) {
                            int32_t py = y16 >> 16;
                            if (py >= clipT && py < clipB) cBuf[py * w + (x16 >> 16)] = vb->color;
                        } else {
                            int32_t py0 = y16 >> 16, py1 = vb->y16 >> 16;
                            uint32_t cB1 = vb->color;
                            if (py0 >= clipT && py0 < clipB) cBuf[py0 * w + (x16 >> 16)] = isFlat ? cB1 : va->color;
                            if (py1 >= clipT && py1 < clipB) cBuf[py1 * w + (vb->x16 >> 16)] = cB1;
                        }
                        continue;
                    }
                    {
                        int32_t inv31 = igfxgl_inv_steps31[steps];
                        int32_t dx16 = sse2_mul_inv31(dx, inv31);
                        int32_t dy16 = sse2_mul_inv31(dy, inv31);
                        int32_t z6 = 0, count = steps, iStart = 0, i;
                        int32_t yEnd16 = y16 + count * dy16;
                        if (!(y16 >= loY && y16 <= hiY && yEnd16 >= loY && yEnd16 <= hiY)) {
                            if (!sse2_clip_fast_line_y(clipT, clipB, &x16, &y16, dx16, dy16,
                                                       &z6, 0, &count, &iStart)) {
                                continue;
                            }
                        }
                        {
                            int32_t rowOff = (y16 >> 16) * w;
                            int32_t rowStep = (dy16 >= 0) ? w : -w;
                            int32_t rowStep2 = rowStep + rowStep;
                            uint32_t yf = (dy16 >= 0) ? (uint32_t)(y16 & 0xFFFF)
                                                      : (65535u - (uint32_t)(y16 & 0xFFFF));
                            uint32_t adyS = (uint32_t)((dy16 >= 0) ? dy16 : -dy16);
                            uint32_t cA = va->color, cB = vb->color;
                            if (isFlat || cA == cB) {
                                for (i = 0; i <= count; i++) {
                                    cBuf[rowOff + (x16 >> 16)] = cB;
                                    x16 += dx16;
                                    SSE2_STEP_ROW(adyS);
                                }
                            } else {
                                __m128i col32, dCol32;
                                sse2_line_color_setup(cA, cB, steps, iStart, &col32, &dCol32);
                                for (i = 0; i <= count; i++) {
                                    __m128i c16 = _mm_srli_epi32(col32, 16);
                                    __m128i p16 = _mm_packs_epi32(c16, c16);
                                    cBuf[rowOff + (x16 >> 16)] = (uint32_t)_mm_cvtsi128_si32(_mm_packus_epi16(p16, p16));
                                    col32 = _mm_add_epi32(col32, dCol32);
                                    x16 += dx16;
                                    SSE2_STEP_ROW(adyS);
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    #undef SSE2_STEP_ROW
}

/* ---- Round 24: 4-Wide SSE2 Untextured Flat & Gouraud Strip Rasterizer --- */

static __inline int32_t sse2_clamp_c8(int32_t v16) {
    int32_t c = v16 >> 16;
    if (c < 0) return 0;
    if (c > 255) return 255;
    return c;
}

static __attribute__((noinline)) uint32_t sse2_raster_pre_untex_flat(
    const IGFXGL_PRE_TRI *pt,
    IGFXGL_FB            *fb,
    int32_t               clipL,
    int32_t               clipT,
    int32_t               clipR,
    int32_t               clipB)
{
    int32_t minY = (int32_t)pt->triMinY;
    int32_t maxY = (int32_t)pt->triMaxY;
    int32_t minX = (int32_t)pt->triMinX;
    int32_t maxX = (int32_t)pt->triMaxX;
    int32_t dy, nTotalRows, fbStride, r;
    int32_t lx0, ldx0, rx0, rdx0, ex1, edx1;
    int32_t z6Row, dz6Dx, dz6Dy;
    int32_t xRef = (int32_t)pt->triMinX;
    uint32_t *zRow, *cRow;
    uint32_t flatPx = pt->fogCol32;
    uint32_t triPxSum = 0u;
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
                            __m128i newZ = _mm_or_si128(_mm_and_si128(pass, zCur4),
                                                        _mm_andnot_si128(pass, zBuf4));
                            __m128i newC = _mm_or_si128(_mm_and_si128(pass, cFlatVec),
                                                        _mm_andnot_si128(pass, oldC));
                            _mm_storeu_si128((__m128i *)(zd + x), newZ);
                            _mm_storeu_si128((__m128i *)(cd + x), newC);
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
                            __m128i newZ = _mm_or_si128(_mm_and_si128(pass, zCur4),
                                                        _mm_andnot_si128(pass, zBuf4));
                            __m128i newC = _mm_or_si128(_mm_and_si128(pass, cFlatVec),
                                                        _mm_andnot_si128(pass, oldC));
                            _mm_storeu_si128((__m128i *)(zd + x), newZ);
                            _mm_storeu_si128((__m128i *)(cd + x), newC);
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

uint32_t igfxgl_sse2_raster_pre_untex_strip(
    const IGFXGL_PRE_TRI *pt,
    IGFXGL_FB            *fb,
    int32_t               clipL,
    int32_t               clipT,
    int32_t               clipR,
    int32_t               clipB)
{
    int32_t minY, maxY, minX, maxX;
    int32_t dy, nTotalRows, fbStride;
    int32_t lx0, ldx0, rx0, rdx0, ex1, edx1;
    int32_t z6Row, dz6Dx, dz6Dy;
    uint32_t *zRow, *cRow;
    int twoLeft, isLess, isGour = 1, unifA;
    uint32_t flatPx = 0u;
    int32_t r16Row = 0, dr16Dx = 0, dr16Dy = 0;
    int32_t g16Row = 0, dg16Dx = 0, dg16Dy = 0;
    int32_t b16Row = 0, db16Dx = 0, db16Dy = 0;
    int32_t a16Row = 0, da16Dx = 0, da16Dy = 0;
    uint32_t constAMask = 0u;
    int32_t xRef;
    uint32_t triPxSum = 0u;
    int32_t r;
    const __m128i one = _mm_set1_epi32(1);
    const __m128i cFlatVec = _mm_setzero_si128();
    __m128i zOff, zStep4;
    __m128i rOff = _mm_setzero_si128(), rStep4 = _mm_setzero_si128();
    __m128i gOff = _mm_setzero_si128(), gStep4 = _mm_setzero_si128();
    __m128i bOff = _mm_setzero_si128(), bStep4 = _mm_setzero_si128();
    __m128i aOff = _mm_setzero_si128(), aStep4 = _mm_setzero_si128();
    __m128i aConstVec = _mm_setzero_si128();

    if (pt->kind != IGFXGL_PREK_GOURAUD_UNTEX) {
        return sse2_raster_pre_untex_flat(pt, fb, clipL, clipT, clipR, clipB);
    }

    minY = (int32_t)pt->triMinY;
    maxY = (int32_t)pt->triMaxY;
    minX = (int32_t)pt->triMinX;
    maxX = (int32_t)pt->triMaxX;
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
    if (isGour) {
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
    }

    fbStride = fb->width;
    zRow = fb->depth + minY * fbStride;
    cRow = fb->color + minY * fbStride;

    for (r = 0; r < nTotalRows; r++) {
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
            int32_t len = xEnd - xStart;
            int32_t dx = xStart - xRef;
            uint32_t z6U = (uint32_t)(z6Row + dx * dz6Dx);
            uint32_t *zd = zRow + xStart;
            uint32_t *cd = cRow + xStart;
            int32_t x = 0;
            triPxSum += (uint32_t)len;
            if (!isGour) {
                if (len >= 4) {
                    __m128i z4 = _mm_add_epi32(_mm_set1_epi32((int)z6U), zOff);
                    for (; x + 4 <= len; x += 4) {
                        __m128i zCur4 = _mm_srli_epi32(z4, 6);
                        __m128i zBuf4 = _mm_loadu_si128((const __m128i *)(zd + x));
                        __m128i pass = isLess
                                       ? _mm_cmpgt_epi32(zBuf4, zCur4)
                                       : _mm_cmpgt_epi32(_mm_add_epi32(zBuf4, one), zCur4);
                        int mask = _mm_movemask_ps(_mm_castsi128_ps(pass));
                        if (mask == 0xF) {
                            _mm_storeu_si128((__m128i *)(zd + x), zCur4);
                            _mm_storeu_si128((__m128i *)(cd + x), cFlatVec);
                        } else if (mask != 0) {
                            __m128i oldC = _mm_loadu_si128((const __m128i *)(cd + x));
                            __m128i newZ = _mm_or_si128(_mm_and_si128(pass, zCur4),
                                                        _mm_andnot_si128(pass, zBuf4));
                            __m128i newC = _mm_or_si128(_mm_and_si128(pass, cFlatVec),
                                                        _mm_andnot_si128(pass, oldC));
                            _mm_storeu_si128((__m128i *)(zd + x), newZ);
                            _mm_storeu_si128((__m128i *)(cd + x), newC);
                        }
                        z4 = _mm_add_epi32(z4, zStep4);
                    }
                    z6U += (uint32_t)x * (uint32_t)dz6Dx;
                }
                for (; x < len; x++) {
                    uint32_t zu = z6U >> 6;
                    if (isLess ? (zu < zd[x]) : (zu <= zd[x])) {
                        zd[x] = zu;
                        cd[x] = flatPx;
                    }
                    z6U += (uint32_t)dz6Dx;
                }
            } else {
                int32_t rr = r16Row + dx * dr16Dx;
                int32_t gg = g16Row + dx * dg16Dx;
                int32_t bb = b16Row + dx * db16Dx;
                int32_t aa = unifA ? 0 : (a16Row + dx * da16Dx);
                if (len >= 4) {
                    __m128i z4 = _mm_add_epi32(_mm_set1_epi32((int)z6U), zOff);
                    __m128i r4 = _mm_add_epi32(_mm_set1_epi32(rr), rOff);
                    __m128i g4 = _mm_add_epi32(_mm_set1_epi32(gg), gOff);
                    __m128i b4 = _mm_add_epi32(_mm_set1_epi32(bb), bOff);
                    __m128i a4 = unifA ? aConstVec : _mm_add_epi32(_mm_set1_epi32(aa), aOff);
                    for (; x + 4 <= len; x += 4) {
                        __m128i zCur4 = _mm_srli_epi32(z4, 6);
                        __m128i zBuf4 = _mm_loadu_si128((const __m128i *)(zd + x));
                        __m128i pass = isLess
                                       ? _mm_cmpgt_epi32(zBuf4, zCur4)
                                       : _mm_cmpgt_epi32(_mm_add_epi32(zBuf4, one), zCur4);
                        int mask = _mm_movemask_ps(_mm_castsi128_ps(pass));
                        if (mask != 0) {
                            __m128i ri = _mm_srai_epi32(r4, 16);
                            __m128i gi = _mm_srai_epi32(g4, 16);
                            __m128i bi = _mm_srai_epi32(b4, 16);
                            __m128i ai = unifA ? aConstVec : _mm_srai_epi32(a4, 16);
                            __m128i bg = _mm_packus_epi16(_mm_packs_epi32(bi, gi), _mm_setzero_si128());
                            __m128i ra = _mm_packus_epi16(_mm_packs_epi32(ri, ai), _mm_setzero_si128());
                            __m128i b_g = _mm_unpacklo_epi8(bg, _mm_srli_si128(bg, 4));
                            __m128i r_a = _mm_unpacklo_epi8(ra, _mm_srli_si128(ra, 4));
                            __m128i pix4 = _mm_unpacklo_epi16(b_g, r_a);
                            if (mask == 0xF) {
                                _mm_storeu_si128((__m128i *)(zd + x), zCur4);
                                _mm_storeu_si128((__m128i *)(cd + x), pix4);
                            } else {
                                __m128i oldC = _mm_loadu_si128((const __m128i *)(cd + x));
                                __m128i newZ = _mm_or_si128(_mm_and_si128(pass, zCur4),
                                                            _mm_andnot_si128(pass, zBuf4));
                                __m128i newC = _mm_or_si128(_mm_and_si128(pass, pix4),
                                                            _mm_andnot_si128(pass, oldC));
                                _mm_storeu_si128((__m128i *)(zd + x), newZ);
                                _mm_storeu_si128((__m128i *)(cd + x), newC);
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
                        uint32_t am = unifA ? constAMask : ((uint32_t)sse2_clamp_c8(aa) << 24);
                        zd[x] = zu;
                        cd[x] = am |
                                ((uint32_t)sse2_clamp_c8(rr) << 16) |
                                ((uint32_t)sse2_clamp_c8(gg) << 8) |
                                (uint32_t)sse2_clamp_c8(bb);
                    }
                    z6U += (uint32_t)dz6Dx;
                    rr += dr16Dx; gg += dg16Dx; bb += db16Dx;
                    if (!unifA) aa += da16Dx;
                }
            }
        }
        zRow += fbStride; cRow += fbStride;
        z6Row += dz6Dy;
        if (isGour) {
            r16Row += dr16Dy; g16Row += dg16Dy; b16Row += db16Dy;
            if (!unifA) a16Row += da16Dy;
        }
    }
    return triPxSum;
}

/* ---- Round 27: 4-Wide Transposed SoA Unique-Position Transform ---------- */

void igfxgl_xform_tri_pos_range_sse2(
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
            __m128 iw4 = sse2_rcp_nr2_ps(cw4);
            __m128 sx4 = _mm_add_ps(_mm_mul_ps(_mm_mul_ps(cx4, iw4), vpScaleX4), vpBiasX4);
            __m128 sy4 = _mm_sub_ps(vpBiasY4, _mm_mul_ps(_mm_mul_ps(cy4, iw4), vpScaleY4));
            __m128 dz4 = _mm_min_ps(_mm_max_ps(_mm_add_ps(_mm_mul_ps(_mm_mul_ps(cz4, iw4), zScale4), zBias4), zero4), one4);
            __m128 sz4 = _mm_mul_ps(dz4, zMax4);
            if (outBox) {
                __m128i xL4 = _mm_cvttps_epi32(_mm_min_ps(_mm_max_ps(_mm_add_ps(sx4, offL4), zero4), fbW4));
                __m128i yL4 = _mm_cvttps_epi32(_mm_min_ps(_mm_max_ps(_mm_add_ps(sy4, offL4), zero4), fbH4));
                __m128i xH4 = _mm_sub_epi32(zeroI, _mm_cvttps_epi32(_mm_min_ps(_mm_max_ps(_mm_add_ps(sx4, offH4), zero4), fbW4)));
                __m128i yH4 = _mm_sub_epi32(zeroI, _mm_cvttps_epi32(_mm_min_ps(_mm_max_ps(_mm_add_ps(sy4, offH4), zero4), fbH4)));
                __m128i xyL = _mm_packs_epi32(xL4, yL4);
                __m128i xyH = _mm_packs_epi32(xH4, yH4);
                __m128i pL = _mm_unpacklo_epi16(xyL, _mm_srli_si128(xyL, 8));
                __m128i pH = _mm_unpacklo_epi16(xyH, _mm_srli_si128(xyH, 8));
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
        /* Mixed clipped 4-vertex group: fall through to per-vertex 1..4 path for this group */
        {
            uint32_t stop = i + 4u;
            for (; i < stop; i++) {
                float x = pos[i].x, y = pos[i].y, z = pos[i].z;
                __m128 cl = _mm_add_ps(
                    _mm_add_ps(_mm_mul_ps(c0, _mm_set1_ps(x)), _mm_mul_ps(c1, _mm_set1_ps(y))),
                    _mm_add_ps(_mm_mul_ps(c2, _mm_set1_ps(z)), c3));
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
                    __m128 iw = sse2_rcp_nr2_ps(cw);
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
            __m128 iw = sse2_rcp_nr2_ps(cw);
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

/* ---- Round 21: Pure-SSE2 Parallel Coalesced DL_OP_MAT_QUADS ------------- */

static __inline __m128 sse2_rsqrt_nr1_ps(__m128 vx)
{
    __m128 valid = _mm_cmpgt_ps(vx, _mm_set1_ps(1e-24f));
    __m128 r = _mm_and_ps(_mm_rsqrt_ps(vx), valid);
    __m128 hx = _mm_mul_ps(vx, _mm_set1_ps(0.5f));
    __m128 threeHalf = _mm_set1_ps(1.5f);
    return _mm_mul_ps(r, _mm_sub_ps(threeHalf, _mm_mul_ps(hx, _mm_mul_ps(r, r))));
}

static __inline float sse2_rsqrt_nr1(float x)
{
    if (x <= 1e-24f) return 0.0f;
    {
        __m128 vx = _mm_set_ss(x);
        __m128 r = _mm_rsqrt_ss(vx);
        __m128 hx = _mm_mul_ss(vx, _mm_set_ss(0.5f));
        __m128 threeHalf = _mm_set_ss(1.5f);
        r = _mm_mul_ss(r, _mm_sub_ss(threeHalf, _mm_mul_ss(hx, _mm_mul_ss(r, r))));
        return _mm_cvtss_f32(r);
    }
}

static __inline float sse2_fast_powf_pre(float base, float exp, int32_t expInt)
{
    if (expInt == 0) return 1.0f;
    if (base <= 0.0f) return 0.0f;
    if (expInt > 0) {
        float r = 1.0f;
        float b = base;
        uint32_t n = (uint32_t)expInt;
        while (n != 0u) {
            if (n & 1u) r *= b;
            b *= b;
            n >>= 1;
        }
        return r;
    }
    return sse2_expf(exp * sse2_log2f(base) * 0.6931471805599453f);
}

static __inline uint32_t sse2_pack_bgra_ps(__m128 rgba)
{
    __m128 z = _mm_setzero_ps();
    __m128 one = _mm_set1_ps(1.0f);
    __m128 s255 = _mm_set1_ps(255.0f);
    __m128 c = _mm_mul_ps(_mm_min_ps(_mm_max_ps(rgba, z), one), s255);
    __m128i ci = _mm_cvtps_epi32(c);
    uint32_t r = (uint32_t)_mm_cvtsi128_si32(ci);
    uint32_t g = (uint32_t)_mm_cvtsi128_si32(_mm_shuffle_epi32(ci, 0x55));
    uint32_t b = (uint32_t)_mm_cvtsi128_si32(_mm_shuffle_epi32(ci, 0xAA));
    uint32_t a = (uint32_t)_mm_cvtsi128_si32(_mm_shuffle_epi32(ci, 0xFF));
    return (a << 24) | (r << 16) | (g << 8) | b;
}

static __inline __m128i sse2_pack4_bgra_ps(__m128 rV, __m128 gV, __m128 bV, __m128i aMask4)
{
    const __m128 z = _mm_setzero_ps();
    const __m128 one = _mm_set1_ps(1.0f);
    const __m128 s255 = _mm_set1_ps(255.0f);
    __m128i ri = _mm_cvtps_epi32(_mm_mul_ps(_mm_min_ps(_mm_max_ps(rV, z), one), s255));
    __m128i gi = _mm_cvtps_epi32(_mm_mul_ps(_mm_min_ps(_mm_max_ps(gV, z), one), s255));
    __m128i bi = _mm_cvtps_epi32(_mm_mul_ps(_mm_min_ps(_mm_max_ps(bV, z), one), s255));
    return _mm_or_si128(_mm_or_si128(bi, _mm_slli_epi32(gi, 8)),
                        _mm_or_si128(_mm_slli_epi32(ri, 16), aMask4));
}

static __inline float sse2_minf(float a, float b) {
    return (a < b) ? a : b;
}

static __inline float sse2_maxf(float a, float b) {
    return (a > b) ? a : b;
}

static void sse2_mat_quad_build_cache(
    const IGFXGL_PIPELINE *p,
    const IGFXGL_MATERIAL *mat,
    float    baseCol[4],
    float    prodDiff[IGFXGL_MAX_LIGHTS][3],
    float    prodSpec[IGFXGL_MAX_LIGHTS][3],
    int     *outHasSpec,
    float   *outShin,
    int32_t *outShinInt)
{
    uint8_t mask = p->activeLightMask;
    uint32_t i;
    int hasSpec = ((mat->specular[0] + mat->specular[1] + mat->specular[2]) > 0.0f) ? 1 : 0;
    *outHasSpec = hasSpec;
    *outShin = mat->shininess;
    if (hasSpec) {
        int32_t ei = sse2_ftoi_round(mat->shininess);
        *outShinInt = (ei >= 0 && ei <= 128 && sse2_fabsf(mat->shininess - (float)ei) < 1e-3f)
                      ? ei : -1;
    } else {
        *outShinInt = -1;
    }
    baseCol[0] = mat->emission[0] + mat->ambient[0] * p->lightModelAmbient[0];
    baseCol[1] = mat->emission[1] + mat->ambient[1] * p->lightModelAmbient[1];
    baseCol[2] = mat->emission[2] + mat->ambient[2] * p->lightModelAmbient[2];
    baseCol[3] = mat->diffuse[3];
    for (i = 0u; mask != 0u; i++, mask >>= 1) {
        const IGFXGL_LIGHT *l;
        if ((mask & 1u) == 0u) continue;
        l = &p->lights[i];
        baseCol[0] += mat->ambient[0] * l->ambient[0];
        baseCol[1] += mat->ambient[1] * l->ambient[1];
        baseCol[2] += mat->ambient[2] * l->ambient[2];
        prodDiff[i][0] = mat->diffuse[0] * l->diffuse[0];
        prodDiff[i][1] = mat->diffuse[1] * l->diffuse[1];
        prodDiff[i][2] = mat->diffuse[2] * l->diffuse[2];
        prodSpec[i][0] = mat->specular[0] * l->specular[0];
        prodSpec[i][1] = mat->specular[1] * l->specular[1];
        prodSpec[i][2] = mat->specular[2] * l->specular[2];
    }
}

static __inline uint32_t sse2_shade_vert_packed(
    const IGFXGL_PIPELINE *p,
    const float baseCol[4],
    const float prodDiff[IGFXGL_MAX_LIGHTS][3],
    const float prodSpec[IGFXGL_MAX_LIGHTS][3],
    int         matHasSpec,
    float       shin,
    int32_t     shinInt,
    const float eyePos[3],
    const float eyeN[3])
{
    uint8_t mask = p->activeLightMask;
    float rr = baseCol[0], gg = baseCol[1], bb = baseCol[2], aa = baseCol[3];
    uint32_t i;

    if (p->allLightsDirectional) {
        for (i = 0u; mask != 0u; i++, mask >>= 1) {
            const IGFXGL_LIGHT *l;
            float ndotl;
            if ((mask & 1u) == 0u) continue;
            l = &p->lights[i];
            ndotl = eyeN[0] * l->normDir[0] + eyeN[1] * l->normDir[1] + eyeN[2] * l->normDir[2];
            if (ndotl > 0.0f) {
                rr += ndotl * prodDiff[i][0];
                gg += ndotl * prodDiff[i][1];
                bb += ndotl * prodDiff[i][2];
                if (matHasSpec && l->hasSpec) {
                    float ndoth = eyeN[0] * l->halfVec[0] + eyeN[1] * l->halfVec[1] + eyeN[2] * l->halfVec[2];
                    if (ndoth > 0.0f) {
                        float sf = (shin > 0.0f) ? sse2_fast_powf_pre(ndoth, shin, shinInt) : 1.0f;
                        rr += sf * prodSpec[i][0];
                        gg += sf * prodSpec[i][1];
                        bb += sf * prodSpec[i][2];
                    }
                }
            }
        }
    } else {
        for (i = 0u; mask != 0u; i++, mask >>= 1) {
            const IGFXGL_LIGHT *l;
            float lx, ly, lz, ndotl;
            if ((mask & 1u) == 0u) continue;
            l = &p->lights[i];
            if (l->position[3] == 0.0f) {
                lx = l->normDir[0]; ly = l->normDir[1]; lz = l->normDir[2];
            } else {
                float dx = l->position[0] - eyePos[0];
                float dy = l->position[1] - eyePos[1];
                float dz = l->position[2] - eyePos[2];
                float inv = sse2_rsqrt_nr1(dx * dx + dy * dy + dz * dz);
                lx = dx * inv; ly = dy * inv; lz = dz * inv;
            }
            ndotl = eyeN[0] * lx + eyeN[1] * ly + eyeN[2] * lz;
            if (ndotl > 0.0f) {
                rr += ndotl * prodDiff[i][0];
                gg += ndotl * prodDiff[i][1];
                bb += ndotl * prodDiff[i][2];
                if (matHasSpec && l->hasSpec) {
                    float hdotn = ndotl + eyeN[2];
                    if (hdotn > 0.0f) {
                        float hinv = sse2_rsqrt_nr1(2.0f + 2.0f * lz);
                        float ndoth = hdotn * hinv;
                        float sf = (shin > 0.0f) ? sse2_fast_powf_pre(ndoth, shin, shinInt) : 1.0f;
                        rr += sf * prodSpec[i][0];
                        gg += sf * prodSpec[i][1];
                        bb += sf * prodSpec[i][2];
                    }
                }
            }
        }
    }
    return sse2_pack_bgra_ps(_mm_setr_ps(rr, gg, bb, aa));
}

static __inline void sse2_refresh_mat_cache(
    const IGFXGL_PIPELINE     *p,
    const IGFXGL_MATERIAL     *baseMat,
    const IGFXGL_DL_MAT_ENTRY *matTable,
    uint32_t                   matIdx,
    uint32_t                  *ioLastMatIdx,
    IGFXGL_MATERIAL           *ioEffMat,
    float                      baseCol[4],
    __m128i                   *outAlphaMask4,
    float                      prodDiff[IGFXGL_MAX_LIGHTS][3],
    float                      prodSpec[IGFXGL_MAX_LIGHTS][3],
    int                       *outHasSpec,
    float                     *outShin,
    int32_t                   *outShinInt)
{
    if (matIdx != *ioLastMatIdx) {
        uint32_t a8;
        *ioEffMat = *baseMat;
        if (matTable) igfxgl_apply_mat_entry(ioEffMat, &matTable[matIdx]);
        sse2_mat_quad_build_cache(p, ioEffMat, baseCol, prodDiff, prodSpec,
                                  outHasSpec, outShin, outShinInt);
        a8 = (uint32_t)_mm_cvtsi128_si32(_mm_cvtps_epi32(
            _mm_mul_ss(_mm_min_ss(_mm_max_ss(_mm_set_ss(baseCol[3]), _mm_setzero_ps()),
                                  _mm_set_ss(1.0f)), _mm_set_ss(255.0f))));
        *outAlphaMask4 = _mm_set1_epi32((int)(a8 << 24));
        *ioLastMatIdx = matIdx;
    }
}

void igfxgl_submit_mat_quads_range_sse2(
    const IGFXGL_PIPELINE     *p,
    const IGFXGL_FB           *fb,
    const uint32_t            *stIdxMap,
    const IGFXGL_MATERIAL     *baseMat,
    const IGFXGL_DL_MAT_ENTRY *matTable,
    const IGFXGL_DL_MAT_QUAD  *quads,
    uint32_t                   start,
    uint32_t                   count,
    int                        allInside,
    IGFXGL_QUAD_SLICE_OUT     *out)
{
    const float *mvp = p->mvp;
    const float *mv = p->mvStack[p->mvTop];
    const float *nm = p->normalMat;
    const __m128 c0 = _mm_loadu_ps(&mvp[0]);
    const __m128 c1 = _mm_loadu_ps(&mvp[4]);
    const __m128 c2 = _mm_loadu_ps(&mvp[8]);
    const __m128 c3 = _mm_loadu_ps(&mvp[12]);
    const __m128 m0 = _mm_loadu_ps(&mv[0]);
    const __m128 m1 = _mm_loadu_ps(&mv[4]);
    const __m128 m2 = _mm_loadu_ps(&mv[8]);
    const __m128 m3 = _mm_loadu_ps(&mv[12]);
    const __m128 absMask = _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF));
    const __m128 minCw = _mm_set_ss(1e-9f);
    const __m128 maxCw = _mm_set_ss(1e38f);
    const __m128 zeroSs = _mm_setzero_ps();
    const __m128 oneSs = _mm_set_ss(1.0f);
    const __m128 zMaxSs = _mm_set_ss(16777215.0f);
    const __m128 vpScaleVec = _mm_setr_ps(p->vpScaleX, -p->vpScaleY, p->zScale, 0.0f);
    const __m128 vpBiasVec = _mm_setr_ps(p->vpBiasX, p->vpBiasY, p->zBias, 0.0f);
    const int isFlat = (p->shadeModel == IGFXGL_FLAT);
    const int isBlend = (p->blendEnable != 0);
    const int doTex0 = (p->texEnable2D[0] || p->texEnable1D[0]);
    const int needEye = (p->needEyePos != 0);
    const int needFog = (p->fogEnable != 0);
    const int doNorm = (p->normalizeEnable != 0);
    const int cullFace = (p->cullFace != 0);
    const uint32_t cullMode = p->cullFaceMode;
    const int ccw = (p->frontFace == IGFXGL_CCW);
    const int32_t fbW = fb->width, fbH = fb->height;
    const float fogEnd = p->fogEnd, fogDensity = p->fogDensity;
    const float fogSpan = fogEnd - p->fogStart;
    const float invFogSpan = (sse2_fabsf(fogSpan) > 1e-6f) ? _mm_cvtss_f32(sse2_rcp_nr1_ss(_mm_set_ss(fogSpan))) : 0.0f;
    const uint32_t fogMode = p->fogMode;
    const int allDir = (p->allLightsDirectional != 0);
    const __m128 zeroVec = _mm_setzero_ps();
    const __m128 oneVec = _mm_set1_ps(1.0f);
    const __m128 twoVec = _mm_set1_ps(2.0f);
    int singleLightIdx = -1;
    const IGFXGL_LIGHT *sl0 = NULL;
    IGFXGL_MATERIAL effMat = *baseMat;
    uint32_t lastMatIdx = 0xFFFFFFFFu;
    float baseCol[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    __m128i alphaMask4 = _mm_setzero_si128();
    float prodDiff[IGFXGL_MAX_LIGHTS][3] = { { 0.0f } };
    float prodSpec[IGFXGL_MAX_LIGHTS][3] = { { 0.0f } };
    float shin = 0.0f;
    int matHasSpec = 0;
    int32_t shinInt = -1;
    uint32_t qi, end = start + count;

    if (p->activeLightMask != 0u && (p->activeLightMask & (p->activeLightMask - 1u)) == 0u) {
        uint8_t lm = p->activeLightMask;
        int li = 0;
        while ((lm & 1u) == 0u) { lm >>= 1; li++; }
        singleLightIdx = li;
        sl0 = &p->lights[li];
    }

    for (qi = start; qi < end; qi++) {
        const IGFXGL_DL_MAT_QUAD *q = &quads[qi];
        uint32_t qStIdx = stIdxMap ? stIdxMap[q->texIdx] : 0u;
        __m128 clip[4];
        __m128 cwVec[4];
        uint32_t ocAll = 0u, ocAnd = 0x3Fu;
        int k;

        for (k = 0; k < 4; k++) {
            const IGFXGL_DL_QUAD_VERT *v = &q->v[k];
            __m128 cl = _mm_add_ps(
                _mm_add_ps(_mm_mul_ps(c0, _mm_set1_ps(v->x)), _mm_mul_ps(c1, _mm_set1_ps(v->y))),
                _mm_add_ps(_mm_mul_ps(c2, _mm_set1_ps(v->z)), c3));
            __m128 cw = _mm_shuffle_ps(cl, cl, 0xFF);
            clip[k] = cl;
            cwVec[k] = cw;
            if (!allInside) {
                uint32_t oc = 0u;
                if (!(_mm_comigt_ss(cw, minCw) &&
                      _mm_comilt_ss(cw, maxCw) &&
                      _mm_movemask_ps(_mm_cmple_ps(_mm_and_ps(cl, absMask), cw)) == 0xF)) {
                    float vx = _mm_cvtss_f32(cl);
                    float vy = _mm_cvtss_f32(_mm_shuffle_ps(cl, cl, 0x55));
                    float vz = _mm_cvtss_f32(_mm_shuffle_ps(cl, cl, 0xAA));
                    float vw = _mm_cvtss_f32(cw);
                    if (vx < -vw) oc |= 1u;
                    if (vx >  vw) oc |= 2u;
                    if (vy < -vw) oc |= 4u;
                    if (vy >  vw) oc |= 8u;
                    if (vz < -vw) oc |= 16u;
                    if (vz >  vw) oc |= 32u;
                }
                ocAll |= oc;
                ocAnd &= oc;
            }
        }

        if (!allInside) {
            if (ocAnd != 0u) {
                out->culled += 2u;
                continue;
            }
            if (ocAll != 0u) {
                sse2_refresh_mat_cache(p, baseMat, matTable, q->matIdx, &lastMatIdx, &effMat,
                                       baseCol, &alphaMask4, prodDiff, prodSpec, &matHasSpec, &shin, &shinInt);
                igfxgl_clip_emit_mat_quad_to_slice(p, fb, qStIdx, &effMat, q, out);
                continue;
            }
        }

        {
            __m128 cw4 = _mm_movelh_ps(_mm_unpacklo_ps(cwVec[0], cwVec[1]),
                                       _mm_unpacklo_ps(cwVec[2], cwVec[3]));
            __m128 iw4 = sse2_rcp_nr1_ps(cw4);
            __m128 iwLane[4];
            float sx[4], sy[4], sz[4], invW[4];
            float a0, a1;
            int k0, k1;
            int32_t mnX0 = 0, mxX0 = 0, mnX1 = 0, mxX1 = 0;
            int16_t mnY0 = 0, mxY0 = 0, mnY1 = 0, mxY1 = 0;
            iwLane[0] = _mm_shuffle_ps(iw4, iw4, 0x00);
            iwLane[1] = _mm_shuffle_ps(iw4, iw4, 0x55);
            iwLane[2] = _mm_shuffle_ps(iw4, iw4, 0xAA);
            iwLane[3] = _mm_shuffle_ps(iw4, iw4, 0xFF);
            for (k = 0; k < 4; k++) {
                __m128 iw = iwLane[k];
                __m128 ndc = _mm_mul_ps(clip[k], iw);
                __m128 scr = _mm_add_ps(_mm_mul_ps(ndc, vpScaleVec), vpBiasVec);
                __m128 dz = _mm_min_ss(_mm_max_ss(_mm_shuffle_ps(scr, scr, 0xAA), zeroSs), oneSs);
                invW[k] = _mm_cvtss_f32(iw);
                sx[k] = _mm_cvtss_f32(scr);
                sy[k] = _mm_cvtss_f32(_mm_shuffle_ps(scr, scr, 0x55));
                sz[k] = _mm_cvtss_f32(_mm_mul_ss(dz, zMaxSs));
            }
            a0 = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (sy[1] - sy[0]);
            a1 = (sx[2] - sx[0]) * (sy[3] - sy[0]) - (sx[3] - sx[0]) * (sy[2] - sy[0]);
            {
                int f0 = ccw ? (a0 < 0.0f) : (a0 > 0.0f);
                int f1 = ccw ? (a1 < 0.0f) : (a1 > 0.0f);
                k0 = !((cullFace && (cullMode == IGFXGL_FRONT_AND_BACK ||
                                     (cullMode == IGFXGL_BACK && !f0) ||
                                     (cullMode == IGFXGL_FRONT && f0))) ||
                       sse2_fabsf(a0) < 1e-4f);
                k1 = !((cullFace && (cullMode == IGFXGL_FRONT_AND_BACK ||
                                     (cullMode == IGFXGL_BACK && !f1) ||
                                     (cullMode == IGFXGL_FRONT && f1))) ||
                       sse2_fabsf(a1) < 1e-4f);
            }
            if (!k0) out->culled++;
            if (!k1) out->culled++;
            if (k0) {
                mnX0 = gl_clampi(sse2_floori(sse2_minf(sx[0], sse2_minf(sx[1], sx[2])) + 0.4995f), 0, fbW);
                mxX0 = gl_clampi(sse2_floori(sse2_maxf(sx[0], sse2_maxf(sx[1], sx[2])) + 0.5005f), 0, fbW);
                mnY0 = (int16_t)gl_clampi(sse2_floori(sse2_minf(sy[0], sse2_minf(sy[1], sy[2])) + 0.4995f), 0, fbH);
                mxY0 = (int16_t)gl_clampi(sse2_floori(sse2_maxf(sy[0], sse2_maxf(sy[1], sy[2])) + 0.5005f), 0, fbH);
                if (mnX0 >= mxX0 || mnY0 >= mxY0) k0 = 0;
            }
            if (k1) {
                mnX1 = gl_clampi(sse2_floori(sse2_minf(sx[0], sse2_minf(sx[2], sx[3])) + 0.4995f), 0, fbW);
                mxX1 = gl_clampi(sse2_floori(sse2_maxf(sx[0], sse2_maxf(sx[2], sx[3])) + 0.5005f), 0, fbW);
                mnY1 = (int16_t)gl_clampi(sse2_floori(sse2_minf(sy[0], sse2_minf(sy[2], sy[3])) + 0.4995f), 0, fbH);
                mxY1 = (int16_t)gl_clampi(sse2_floori(sse2_maxf(sy[0], sse2_maxf(sy[2], sy[3])) + 0.5005f), 0, fbH);
                if (mnX1 >= mxX1 || mnY1 >= mxY1) k1 = 0;
            }
            if (!k0 && !k1) continue;

            sse2_refresh_mat_cache(p, baseMat, matTable, q->matIdx, &lastMatIdx, &effMat,
                                   baseCol, &alphaMask4, prodDiff, prodSpec, &matHasSpec, &shin, &shinInt);

            {
                IGFXGL_SCR_VERT sv[4];
                int sameNorm = ((q->flags & 1u) != 0u);
                int share = sameNorm && (isFlat || allDir);
                int needV[4];
                uint32_t sharedCol = 0u;
                int sharedDone = 0;
                float sharedEyeN[3] = { 0.0f, 0.0f, 0.0f };
                if (sameNorm) {
                    const IGFXGL_DL_QUAD_VERT *v0 = &q->v[0];
                    sharedEyeN[0] = nm[0] * v0->nx + nm[3] * v0->ny + nm[6] * v0->nz;
                    sharedEyeN[1] = nm[1] * v0->nx + nm[4] * v0->ny + nm[7] * v0->nz;
                    sharedEyeN[2] = nm[2] * v0->nx + nm[5] * v0->ny + nm[8] * v0->nz;
                    if (doNorm) {
                        float l2 = sharedEyeN[0] * sharedEyeN[0] +
                                   sharedEyeN[1] * sharedEyeN[1] +
                                   sharedEyeN[2] * sharedEyeN[2];
                        if (sse2_fabsf(l2 - 1.0f) > 1e-4f) {
                            float inv = sse2_rsqrt_nr1(l2);
                            sharedEyeN[0] *= inv; sharedEyeN[1] *= inv; sharedEyeN[2] *= inv;
                        }
                    }
                }
                needV[0] = 1;
                needV[1] = k0;
                needV[2] = 1;
                needV[3] = k1;
                if (!isFlat && !share && singleLightIdx >= 0 && sl0 != NULL) {
                    const IGFXGL_DL_QUAD_VERT *v0 = &q->v[0];
                    const IGFXGL_DL_QUAD_VERT *v1 = &q->v[1];
                    const IGFXGL_DL_QUAD_VERT *v2 = &q->v[2];
                    const IGFXGL_DL_QUAD_VERT *v3 = &q->v[3];
                    __m128 nxV, nyV, nzV, lxV, lyV, lzV, ndotl;
                    __m128 eyeZVec = zeroVec;
                    int hasEyeZ = 0;
                    if (sameNorm) {
                        nxV = _mm_set1_ps(sharedEyeN[0]);
                        nyV = _mm_set1_ps(sharedEyeN[1]);
                        nzV = _mm_set1_ps(sharedEyeN[2]);
                    } else {
                        __m128 inx = _mm_setr_ps(v0->nx, v1->nx, v2->nx, v3->nx);
                        __m128 iny = _mm_setr_ps(v0->ny, v1->ny, v2->ny, v3->ny);
                        __m128 inz = _mm_setr_ps(v0->nz, v1->nz, v2->nz, v3->nz);
                        nxV = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(nm[0]), inx),
                                                    _mm_mul_ps(_mm_set1_ps(nm[3]), iny)),
                                         _mm_mul_ps(_mm_set1_ps(nm[6]), inz));
                        nyV = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(nm[1]), inx),
                                                    _mm_mul_ps(_mm_set1_ps(nm[4]), iny)),
                                         _mm_mul_ps(_mm_set1_ps(nm[7]), inz));
                        nzV = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(nm[2]), inx),
                                                    _mm_mul_ps(_mm_set1_ps(nm[5]), iny)),
                                         _mm_mul_ps(_mm_set1_ps(nm[8]), inz));
                        if (doNorm) {
                            __m128 l2 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(nxV, nxV), _mm_mul_ps(nyV, nyV)),
                                                   _mm_mul_ps(nzV, nzV));
                            __m128 inv = sse2_rsqrt_nr1_ps(l2);
                            nxV = _mm_mul_ps(nxV, inv);
                            nyV = _mm_mul_ps(nyV, inv);
                            nzV = _mm_mul_ps(nzV, inv);
                        }
                    }
                    if (sl0->position[3] == 0.0f) {
                        lxV = _mm_set1_ps(sl0->normDir[0]);
                        lyV = _mm_set1_ps(sl0->normDir[1]);
                        lzV = _mm_set1_ps(sl0->normDir[2]);
                    } else {
                        __m128 vx = _mm_setr_ps(v0->x, v1->x, v2->x, v3->x);
                        __m128 vy = _mm_setr_ps(v0->y, v1->y, v2->y, v3->y);
                        __m128 vz = _mm_setr_ps(v0->z, v1->z, v2->z, v3->z);
                        __m128 ex = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(mv[0]), vx),
                                                          _mm_mul_ps(_mm_set1_ps(mv[4]), vy)),
                                               _mm_add_ps(_mm_mul_ps(_mm_set1_ps(mv[8]), vz),
                                                          _mm_set1_ps(mv[12])));
                        __m128 ey = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(mv[1]), vx),
                                                          _mm_mul_ps(_mm_set1_ps(mv[5]), vy)),
                                               _mm_add_ps(_mm_mul_ps(_mm_set1_ps(mv[9]), vz),
                                                          _mm_set1_ps(mv[13])));
                        __m128 ez = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(mv[2]), vx),
                                                          _mm_mul_ps(_mm_set1_ps(mv[6]), vy)),
                                               _mm_add_ps(_mm_mul_ps(_mm_set1_ps(mv[10]), vz),
                                                          _mm_set1_ps(mv[14])));
                        __m128 dx = _mm_sub_ps(_mm_set1_ps(sl0->position[0]), ex);
                        __m128 dy = _mm_sub_ps(_mm_set1_ps(sl0->position[1]), ey);
                        __m128 dz = _mm_sub_ps(_mm_set1_ps(sl0->position[2]), ez);
                        __m128 d2 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(dx, dx), _mm_mul_ps(dy, dy)),
                                               _mm_mul_ps(dz, dz));
                        __m128 inv = sse2_rsqrt_nr1_ps(d2);
                        lxV = _mm_mul_ps(dx, inv);
                        lyV = _mm_mul_ps(dy, inv);
                        lzV = _mm_mul_ps(dz, inv);
                        eyeZVec = ez;
                        hasEyeZ = 1;
                    }
                    ndotl = _mm_max_ps(zeroVec,
                        _mm_add_ps(_mm_add_ps(_mm_mul_ps(nxV, lxV), _mm_mul_ps(nyV, lyV)),
                                   _mm_mul_ps(nzV, lzV)));
                    {
                        const float *pd = prodDiff[singleLightIdx];
                        __m128 rV = _mm_add_ps(_mm_set1_ps(baseCol[0]), _mm_mul_ps(ndotl, _mm_set1_ps(pd[0])));
                        __m128 gV = _mm_add_ps(_mm_set1_ps(baseCol[1]), _mm_mul_ps(ndotl, _mm_set1_ps(pd[1])));
                        __m128 bV = _mm_add_ps(_mm_set1_ps(baseCol[2]), _mm_mul_ps(ndotl, _mm_set1_ps(pd[2])));
                        if (matHasSpec && sl0->hasSpec && _mm_movemask_ps(_mm_cmpgt_ps(ndotl, zeroVec)) != 0) {
                            const float *ps = prodSpec[singleLightIdx];
                            __m128 ndoth;
                            if (sl0->position[3] == 0.0f) {
                                ndoth = _mm_add_ps(
                                    _mm_add_ps(_mm_mul_ps(nxV, _mm_set1_ps(sl0->halfVec[0])),
                                               _mm_mul_ps(nyV, _mm_set1_ps(sl0->halfVec[1]))),
                                    _mm_mul_ps(nzV, _mm_set1_ps(sl0->halfVec[2])));
                            } else {
                                __m128 hdotn = _mm_max_ps(zeroVec, _mm_add_ps(ndotl, nzV));
                                __m128 hinv = sse2_rsqrt_nr1_ps(_mm_add_ps(twoVec, _mm_mul_ps(twoVec, lzV)));
                                ndoth = _mm_mul_ps(hdotn, hinv);
                            }
                            ndoth = _mm_and_ps(_mm_max_ps(zeroVec, ndoth), _mm_cmpgt_ps(ndotl, zeroVec));
                            if (_mm_movemask_ps(_mm_cmpgt_ps(ndoth, zeroVec)) != 0) {
                                __m128 sfV;
                                if (shin <= 0.0f || shinInt == 0) {
                                    sfV = _mm_and_ps(oneVec, _mm_cmpgt_ps(ndoth, zeroVec));
                                } else if (shinInt > 0) {
                                    __m128 acc = oneVec, cur = ndoth;
                                    uint32_t nExp = (uint32_t)shinInt;
                                    while (nExp != 0u) {
                                        if (nExp & 1u) acc = _mm_mul_ps(acc, cur);
                                        cur = _mm_mul_ps(cur, cur);
                                        nExp >>= 1;
                                    }
                                    sfV = _mm_and_ps(acc, _mm_cmpgt_ps(ndoth, zeroVec));
                                } else {
                                    float nh[4];
                                    _mm_storeu_ps(nh, ndoth);
                                    sfV = _mm_setr_ps(
                                        (nh[0] > 0.0f) ? sse2_fast_powf_pre(nh[0], shin, shinInt) : 0.0f,
                                        (nh[1] > 0.0f) ? sse2_fast_powf_pre(nh[1], shin, shinInt) : 0.0f,
                                        (nh[2] > 0.0f) ? sse2_fast_powf_pre(nh[2], shin, shinInt) : 0.0f,
                                        (nh[3] > 0.0f) ? sse2_fast_powf_pre(nh[3], shin, shinInt) : 0.0f);
                                }
                                rV = _mm_add_ps(rV, _mm_mul_ps(sfV, _mm_set1_ps(ps[0])));
                                gV = _mm_add_ps(gV, _mm_mul_ps(sfV, _mm_set1_ps(ps[1])));
                                bV = _mm_add_ps(bV, _mm_mul_ps(sfV, _mm_set1_ps(ps[2])));
                            }
                        }
                        {
                            __m128i col4 = sse2_pack4_bgra_ps(rV, gV, bV, alphaMask4);
                            uint32_t cArr[4];
                            float fArr[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
                            _mm_storeu_si128((__m128i *)cArr, col4);
                            if (needFog) {
                                __m128 ez = hasEyeZ ? eyeZVec
                                    : _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(mv[2]), _mm_setr_ps(v0->x, v1->x, v2->x, v3->x)),
                                                            _mm_mul_ps(_mm_set1_ps(mv[6]), _mm_setr_ps(v0->y, v1->y, v2->y, v3->y))),
                                                 _mm_add_ps(_mm_mul_ps(_mm_set1_ps(mv[10]), _mm_setr_ps(v0->z, v1->z, v2->z, v3->z)),
                                                            _mm_set1_ps(mv[14])));
                                __m128 cAbs = _mm_and_ps(ez, absMask);
                                if (fogMode == IGFXGL_LINEAR) {
                                    __m128 fv = _mm_min_ps(_mm_max_ps(
                                        _mm_mul_ps(_mm_sub_ps(_mm_set1_ps(fogEnd), cAbs), _mm_set1_ps(invFogSpan)),
                                        zeroVec), oneVec);
                                    _mm_storeu_ps(fArr, fv);
                                } else {
                                    float cSc[4];
                                    _mm_storeu_ps(cSc, cAbs);
                                    for (k = 0; k < 4; k++) {
                                        float f = 1.0f;
                                        if (fogMode == IGFXGL_EXP) f = sse2_expf(-fogDensity * cSc[k]);
                                        else if (fogMode == IGFXGL_EXP2) { float d = fogDensity * cSc[k]; f = sse2_expf(-(d * d)); }
                                        fArr[k] = gl_clampf(f, 0.0f, 1.0f);
                                    }
                                }
                            }
                            for (k = 0; k < 4; k++) {
                                const IGFXGL_DL_QUAD_VERT *v = &q->v[k];
                                if (!needV[k]) continue;
                                sv[k].sx = sx[k];
                                sv[k].sy = sy[k];
                                sv[k].sz = sz[k];
                                sv[k].invW = invW[k];
                                sv[k].color = cArr[k];
                                sv[k].fog = fArr[k];
                                if (doTex0) { sv[k].s[0] = v->s; sv[k].t[0] = v->t; }
                                else        { sv[k].s[0] = 0.0f; sv[k].t[0] = 0.0f; }
                                sv[k].s[1] = 0.0f;
                                sv[k].t[1] = 0.0f;
                            }
                        }
                    }
                } else {
                for (k = 0; k < 4; k++) {
                    const IGFXGL_DL_QUAD_VERT *v = &q->v[k];
                    float eye[3] = { 0.0f, 0.0f, 0.0f };
                    if (!needV[k]) continue;
                    sv[k].sx = sx[k];
                    sv[k].sy = sy[k];
                    sv[k].sz = sz[k];
                    sv[k].invW = invW[k];
                    if (needEye) {
                        __m128 ev = _mm_add_ps(
                            _mm_add_ps(_mm_mul_ps(m0, _mm_set1_ps(v->x)), _mm_mul_ps(m1, _mm_set1_ps(v->y))),
                            _mm_add_ps(_mm_mul_ps(m2, _mm_set1_ps(v->z)), m3));
                        eye[0] = _mm_cvtss_f32(ev);
                        eye[1] = _mm_cvtss_f32(_mm_shuffle_ps(ev, ev, 0x55));
                        eye[2] = _mm_cvtss_f32(_mm_shuffle_ps(ev, ev, 0xAA));
                    } else if (needFog) {
                        eye[2] = mv[2] * v->x + mv[6] * v->y + mv[10] * v->z + mv[14];
                    }
                    if (!share || !sharedDone) {
                        float eyeN[3];
                        if (sameNorm) {
                            eyeN[0] = sharedEyeN[0];
                            eyeN[1] = sharedEyeN[1];
                            eyeN[2] = sharedEyeN[2];
                        } else {
                            eyeN[0] = nm[0] * v->nx + nm[3] * v->ny + nm[6] * v->nz;
                            eyeN[1] = nm[1] * v->nx + nm[4] * v->ny + nm[7] * v->nz;
                            eyeN[2] = nm[2] * v->nx + nm[5] * v->ny + nm[8] * v->nz;
                            if (doNorm) {
                                float l2 = eyeN[0] * eyeN[0] + eyeN[1] * eyeN[1] + eyeN[2] * eyeN[2];
                                if (sse2_fabsf(l2 - 1.0f) > 1e-4f) {
                                    float inv = sse2_rsqrt_nr1(l2);
                                    eyeN[0] *= inv; eyeN[1] *= inv; eyeN[2] *= inv;
                                }
                            }
                        }
                        sv[k].color = sse2_shade_vert_packed(p, baseCol, prodDiff, prodSpec,
                                                             matHasSpec, shin, shinInt, eye, eyeN);
                        if (share) {
                            sharedCol = sv[k].color;
                            sharedDone = 1;
                        }
                    } else {
                        sv[k].color = sharedCol;
                    }
                    if (needFog) {
                        float c = sse2_fabsf(eye[2]);
                        float f = 1.0f;
                        if (fogMode == IGFXGL_LINEAR) {
                            f = (fogEnd - c) * invFogSpan;
                        } else if (fogMode == IGFXGL_EXP) {
                            f = sse2_expf(-fogDensity * c);
                        } else if (fogMode == IGFXGL_EXP2) {
                            float d = fogDensity * c;
                            f = sse2_expf(-(d * d));
                        }
                        sv[k].fog = gl_clampf(f, 0.0f, 1.0f);
                    } else {
                        sv[k].fog = 1.0f;
                    }
                    if (doTex0) {
                        sv[k].s[0] = v->s;
                        sv[k].t[0] = v->t;
                    } else {
                        sv[k].s[0] = 0.0f;
                        sv[k].t[0] = 0.0f;
                    }
                    sv[k].s[1] = 0.0f;
                    sv[k].t[1] = 0.0f;
                }
                }
                if (k0) {
                    uint32_t idx = out->count;
                    if (idx >= out->cap) { out->overflow = 1; return; }
                    {
                        IGFXGL_PRIM *pr = &out->prims[idx];
                        int32_t triArea = sse2_ftoi_round(0.5f * sse2_fabsf(a0));
                        pr->kind = IGFXGL_PRIM_TRI;
                        pr->minY = mnY0; pr->maxY = mxY0; pr->size = 1.0f;
                        pr->stateIdx = qStIdx;
                        pr->v[0] = sv[0]; pr->v[1] = sv[1]; pr->v[2] = sv[2];
                        if (isFlat) { pr->v[0].color = sv[2].color; pr->v[1].color = sv[2].color; }
                        out->bounds[idx] = (uint32_t)(uint16_t)mnY0 | ((uint32_t)(uint16_t)mxY0 << 16);
                        out->count = idx + 1u;
                        if (mnY0 < out->minY) out->minY = mnY0;
                        if (mxY0 > out->maxY) out->maxY = mxY0;
                        if (triArea > 0) {
                            out->areaSum += (uint64_t)(uint32_t)triArea;
                            if (isBlend) out->blendArea += (uint64_t)(uint32_t)triArea;
                        }
                    }
                }
                if (k1) {
                    uint32_t idx = out->count;
                    if (idx >= out->cap) { out->overflow = 1; return; }
                    {
                        IGFXGL_PRIM *pr = &out->prims[idx];
                        int32_t triArea = sse2_ftoi_round(0.5f * sse2_fabsf(a1));
                        pr->kind = IGFXGL_PRIM_TRI;
                        pr->minY = mnY1; pr->maxY = mxY1; pr->size = 1.0f;
                        pr->stateIdx = qStIdx;
                        pr->v[0] = sv[0]; pr->v[1] = sv[2]; pr->v[2] = sv[3];
                        if (isFlat) { pr->v[0].color = sv[3].color; pr->v[1].color = sv[3].color; }
                        out->bounds[idx] = (uint32_t)(uint16_t)mnY1 | ((uint32_t)(uint16_t)mxY1 << 16);
                        out->count = idx + 1u;
                        if (mnY1 < out->minY) out->minY = mnY1;
                        if (mxY1 > out->maxY) out->maxY = mxY1;
                        if (triArea > 0) {
                            out->areaSum += (uint64_t)(uint32_t)triArea;
                            if (isBlend) out->blendArea += (uint64_t)(uint32_t)triArea;
                        }
                    }
                }
            }
        }
    }
}

static __attribute__((noinline)) int sse2_test_tri_cluster(
    const float              *mvp,
    __m128                    vpScale4,
    __m128                    vpBiasOff4,
    __m128                    fbMax4,
    int                       allInside,
    const IGFXGL_TRI_CLUSTER *cl)
{
    const __m128 zero4 = _mm_setzero_ps();
    const __m128 minW4 = _mm_set1_ps(1e-4f);
    const __m128 maxW4 = _mm_set1_ps(1e30f);
    const __m128 x4 = _mm_setr_ps(cl->bmin[0], cl->bmax[0], cl->bmin[0], cl->bmax[0]);
    const __m128 y4 = _mm_setr_ps(cl->bmin[1], cl->bmin[1], cl->bmax[1], cl->bmax[1]);
    const __m128 z0 = _mm_set1_ps(cl->bmin[2]);
    const __m128 z1 = _mm_set1_ps(cl->bmax[2]);
    const __m128 xyX = _mm_add_ps(_mm_mul_ps(_mm_set1_ps(mvp[0]), x4),
                                  _mm_mul_ps(_mm_set1_ps(mvp[4]), y4));
    const __m128 xyY = _mm_add_ps(_mm_mul_ps(_mm_set1_ps(mvp[1]), x4),
                                  _mm_mul_ps(_mm_set1_ps(mvp[5]), y4));
    const __m128 xyW = _mm_add_ps(_mm_mul_ps(_mm_set1_ps(mvp[3]), x4),
                                  _mm_mul_ps(_mm_set1_ps(mvp[7]), y4));
    const __m128 cwA = _mm_add_ps(xyW, _mm_add_ps(_mm_mul_ps(_mm_set1_ps(mvp[11]), z0), _mm_set1_ps(mvp[15])));
    const __m128 cwB = _mm_add_ps(xyW, _mm_add_ps(_mm_mul_ps(_mm_set1_ps(mvp[11]), z1), _mm_set1_ps(mvp[15])));
    const __m128 cxA = _mm_add_ps(xyX, _mm_add_ps(_mm_mul_ps(_mm_set1_ps(mvp[8]),  z0), _mm_set1_ps(mvp[12])));
    const __m128 cxB = _mm_add_ps(xyX, _mm_add_ps(_mm_mul_ps(_mm_set1_ps(mvp[8]),  z1), _mm_set1_ps(mvp[12])));
    const __m128 cyA = _mm_add_ps(xyY, _mm_add_ps(_mm_mul_ps(_mm_set1_ps(mvp[9]),  z0), _mm_set1_ps(mvp[13])));
    const __m128 cyB = _mm_add_ps(xyY, _mm_add_ps(_mm_mul_ps(_mm_set1_ps(mvp[9]),  z1), _mm_set1_ps(mvp[13])));

    if (!allInside) {
        const __m128 xyZ = _mm_add_ps(_mm_mul_ps(_mm_set1_ps(mvp[2]), x4),
                                      _mm_mul_ps(_mm_set1_ps(mvp[6]), y4));
        const __m128 czA = _mm_add_ps(xyZ, _mm_add_ps(_mm_mul_ps(_mm_set1_ps(mvp[10]), z0), _mm_set1_ps(mvp[14])));
        const __m128 czB = _mm_add_ps(xyZ, _mm_add_ps(_mm_mul_ps(_mm_set1_ps(mvp[10]), z1), _mm_set1_ps(mvp[14])));
        const __m128 nwA = _mm_sub_ps(zero4, cwA);
        const __m128 nwB = _mm_sub_ps(zero4, cwB);
        if ((_mm_movemask_ps(_mm_and_ps(_mm_cmplt_ps(cxA, nwA), _mm_cmplt_ps(cxB, nwB))) == 0xF) ||
            (_mm_movemask_ps(_mm_and_ps(_mm_cmpgt_ps(cxA, cwA), _mm_cmpgt_ps(cxB, cwB))) == 0xF) ||
            (_mm_movemask_ps(_mm_and_ps(_mm_cmplt_ps(cyA, nwA), _mm_cmplt_ps(cyB, nwB))) == 0xF) ||
            (_mm_movemask_ps(_mm_and_ps(_mm_cmpgt_ps(cyA, cwA), _mm_cmpgt_ps(cyB, cwB))) == 0xF) ||
            (_mm_movemask_ps(_mm_and_ps(_mm_cmplt_ps(czA, nwA), _mm_cmplt_ps(czB, nwB))) == 0xF) ||
            (_mm_movemask_ps(_mm_and_ps(_mm_cmpgt_ps(czA, cwA), _mm_cmpgt_ps(czB, cwB))) == 0xF)) {
            return -1;
        }
    }

    if (_mm_movemask_ps(_mm_and_ps(
            _mm_and_ps(_mm_cmpgt_ps(cwA, minW4), _mm_cmpgt_ps(cwB, minW4)),
            _mm_and_ps(_mm_cmplt_ps(cwA, maxW4), _mm_cmplt_ps(cwB, maxW4)))) == 0xF) {
        __m128 iwA = sse2_rcp_nr1_ps(cwA);
        __m128 iwB = sse2_rcp_nr1_ps(cwB);
        __m128 nxA = _mm_mul_ps(cxA, iwA), nxB = _mm_mul_ps(cxB, iwB);
        __m128 nyA = _mm_mul_ps(cyA, iwA), nyB = _mm_mul_ps(cyB, iwB);
        __m128 xMn = _mm_min_ps(nxA, nxB), xMx = _mm_max_ps(nxA, nxB);
        __m128 yMn = _mm_min_ps(nyA, nyB), yMx = _mm_max_ps(nyA, nyB);
        xMn = _mm_min_ps(xMn, _mm_shuffle_ps(xMn, xMn, 0x4E));
        xMn = _mm_min_ps(xMn, _mm_shuffle_ps(xMn, xMn, 0xB1));
        xMx = _mm_max_ps(xMx, _mm_shuffle_ps(xMx, xMx, 0x4E));
        xMx = _mm_max_ps(xMx, _mm_shuffle_ps(xMx, xMx, 0xB1));
        yMn = _mm_min_ps(yMn, _mm_shuffle_ps(yMn, yMn, 0x4E));
        yMn = _mm_min_ps(yMn, _mm_shuffle_ps(yMn, yMn, 0xB1));
        yMx = _mm_max_ps(yMx, _mm_shuffle_ps(yMx, yMx, 0x4E));
        yMx = _mm_max_ps(yMx, _mm_shuffle_ps(yMx, yMx, 0xB1));
        {
            __m128 ndc4 = _mm_movelh_ps(_mm_unpacklo_ps(xMn, yMx),
                                        _mm_unpacklo_ps(xMx, yMn));
            __m128 scr4 = _mm_add_ps(_mm_mul_ps(ndc4, vpScale4), vpBiasOff4);
            __m128i px4 = _mm_cvttps_epi32(_mm_min_ps(_mm_max_ps(scr4, zero4), fbMax4));
            __m128i hi4 = _mm_shuffle_epi32(px4, 0xEE);
            if ((_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpgt_epi32(hi4, px4))) & 0x3) != 0x3) {
                return -2;
            }
        }
    }
    return 0;
}

static __attribute__((noinline)) uint32_t sse2_skip_subpx_idx8(
    const IGFXGL_STATE_TRI_IDX8 *triIdx8,
    const IGFXGL_XFORM_BOX      *xfBox,
    uint32_t                     ti,
    uint32_t                     end,
    uint32_t                     outW[2])
{
    for (; ti + 1u < end; ti += 2u) {
        const IGFXGL_STATE_TRI_IDX8 *ix0 = &triIdx8[ti];
        const IGFXGL_STATE_TRI_IDX8 *ix1 = &triIdx8[ti + 1u];
        __m128i b0 = _mm_unpacklo_epi64(_mm_loadl_epi64((const __m128i *)xfBox[ix0->posIdx[0]].b),
                                        _mm_loadl_epi64((const __m128i *)xfBox[ix1->posIdx[0]].b));
        __m128i b1 = _mm_unpacklo_epi64(_mm_loadl_epi64((const __m128i *)xfBox[ix0->posIdx[1]].b),
                                        _mm_loadl_epi64((const __m128i *)xfBox[ix1->posIdx[1]].b));
        __m128i b2 = _mm_unpacklo_epi64(_mm_loadl_epi64((const __m128i *)xfBox[ix0->posIdx[2]].b),
                                        _mm_loadl_epi64((const __m128i *)xfBox[ix1->posIdx[2]].b));
        __m128i mb = _mm_min_epi16(b0, _mm_min_epi16(b1, b2));
        __m128i db = _mm_add_epi16(mb, _mm_shuffle_epi32(mb, 0xF5));
        int m = _mm_movemask_epi8(db);
        int hit = (m & (m >> 2)) & 0x0202;
        if (__builtin_expect(hit != 0, 0)) {
            if (hit & 0x0002) {
                _mm_storel_epi64((__m128i *)outW, mb);
                return ti;
            }
            _mm_storel_epi64((__m128i *)outW, _mm_srli_si128(mb, 8));
            return ti + 1u;
        }
    }
    if (ti < end) {
        const IGFXGL_STATE_TRI_IDX8 *ix = &triIdx8[ti];
        __m128i b0 = _mm_loadl_epi64((const __m128i *)xfBox[ix->posIdx[0]].b);
        __m128i b1 = _mm_loadl_epi64((const __m128i *)xfBox[ix->posIdx[1]].b);
        __m128i b2 = _mm_loadl_epi64((const __m128i *)xfBox[ix->posIdx[2]].b);
        __m128i mb = _mm_min_epi16(b0, _mm_min_epi16(b1, b2));
        __m128i db = _mm_add_epi16(mb, _mm_shuffle_epi32(mb, 0x55));
        if (__builtin_expect((_mm_movemask_epi8(db) & 0x0A) == 0x0A, 0)) {
            _mm_storel_epi64((__m128i *)outW, mb);
            return ti;
        }
        ti++;
    }
    return end;
}

void igfxgl_submit_state_tris_range_sse2(
    const IGFXGL_PIPELINE           *p,
    const IGFXGL_FB                 *fb,
    const IGFXGL_RESOLVED_TRI_STATE *resStates,
    const IGFXGL_MATERIAL           *baseMat,
    const IGFXGL_DL_MAT_ENTRY       *matTable,
    const IGFXGL_DL_STATE_TRI       *tris,
    const IGFXGL_STATE_TRI_IDX      *triIdx,
    const IGFXGL_STATE_TRI_IDX8     *triIdx8,
    const IGFXGL_XFORM_POS          *xfPos,
    const IGFXGL_XFORM_BOX          *xfBox,
    uint32_t                         start,
    uint32_t                         count,
    int                              allInside,
    IGFXGL_QUAD_SLICE_OUT           *out)
{
    const float *mvp = p->mvp;
    const float *mv = p->mvStack[p->mvTop];
    const float *nm = p->normalMat;
    const __m128 c0 = _mm_loadu_ps(&mvp[0]);
    const __m128 c1 = _mm_loadu_ps(&mvp[4]);
    const __m128 c2 = _mm_loadu_ps(&mvp[8]);
    const __m128 c3 = _mm_loadu_ps(&mvp[12]);
    const __m128 m0 = _mm_loadu_ps(&mv[0]);
    const __m128 m1 = _mm_loadu_ps(&mv[4]);
    const __m128 m2 = _mm_loadu_ps(&mv[8]);
    const __m128 m3 = _mm_loadu_ps(&mv[12]);
    const __m128 absMask = _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF));
    const __m128 minCw = _mm_set_ss(1e-9f);
    const __m128 maxCw = _mm_set_ss(1e38f);
    const __m128 zeroSs = _mm_setzero_ps();
    const __m128 oneSs = _mm_set_ss(1.0f);
    const __m128 zMaxSs = _mm_set_ss(16777215.0f);
    const __m128 vpScaleVec = _mm_setr_ps(p->vpScaleX, -p->vpScaleY, p->zScale, 0.0f);
    const __m128 vpBiasVec = _mm_setr_ps(p->vpBiasX, p->vpBiasY, p->zBias, 0.0f);
    const int needEye = (p->needEyePos != 0);
    const int needFog = (p->fogEnable != 0);
    const int doNorm = (p->normalizeEnable != 0);
    const uint32_t cullMode = p->cullFaceMode;
    const int ccw = (p->frontFace == IGFXGL_CCW);
    const int32_t fbW = fb->width, fbH = fb->height;
    const float fogEnd = p->fogEnd, fogDensity = p->fogDensity;
    const float fogSpan = fogEnd - p->fogStart;
    const float invFogSpan = (sse2_fabsf(fogSpan) > 1e-6f) ? _mm_cvtss_f32(sse2_rcp_nr1_ss(_mm_set_ss(fogSpan))) : 0.0f;
    const uint32_t fogMode = p->fogMode;
    const int allDir = (p->allLightsDirectional != 0);
    const __m128 negEpsVec = _mm_set1_ps(-1e-3f);
    const __m128 posEpsVec = _mm_set1_ps(1e-3f);
    const __m128 zeroVec = _mm_setzero_ps();
    const __m128 oneVec = _mm_set1_ps(1.0f);
    const __m128 twoVec = _mm_set1_ps(2.0f);
    const int fastIdx8 = (xfPos != NULL && triIdx8 != NULL && xfBox != NULL);
    int singleLightIdx = -1;
    const IGFXGL_LIGHT *sl0 = NULL;
    IGFXGL_MATERIAL effMat = *baseMat;
    uint32_t lastMatIdx = 0xFFFFFFFFu;
    float baseCol[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    __m128i alphaMask4 = _mm_setzero_si128();
    float prodDiff[IGFXGL_MAX_LIGHTS][3] = { { 0.0f } };
    float prodSpec[IGFXGL_MAX_LIGHTS][3] = { { 0.0f } };
    float shin = 0.0f;
    int matHasSpec = 0;
    int32_t shinInt = -1;
    uint32_t localSubpx = 0u, localCulled = 0u;
    uint32_t ti, end = start + count;
    const IGFXGL_TRI_CLUSTER *clusters = (p->vpW > 0 && p->vpH > 0 && fbW > 0 && fbH > 0)
                                         ? p->stateTriClusters : NULL;
    const uint32_t clusterCount = clusters ? p->stateTriClusterCount : 0u;
    uint32_t clusterPassEnd = 0u;
    const __m128 clVpScale4 = _mm_setr_ps(p->vpScaleX, -p->vpScaleY, p->vpScaleX, -p->vpScaleY);
    const __m128 clVpBiasOff4 = _mm_setr_ps(p->vpBiasX + 0.490f, p->vpBiasY + 0.490f,
                                            p->vpBiasX + 0.510f, p->vpBiasY + 0.510f);
    const __m128 clFbMax4 = _mm_setr_ps((float)fbW, (float)fbH, (float)fbW, (float)fbH);

    if (p->activeLightMask != 0u && (p->activeLightMask & (p->activeLightMask - 1u)) == 0u) {
        uint8_t lm = p->activeLightMask;
        int li = 0;
        while ((lm & 1u) == 0u) { lm >>= 1; li++; }
        singleLightIdx = li;
        sl0 = &p->lights[li];
    }

    for (ti = start; ti < end; ti++) {
        const IGFXGL_DL_STATE_TRI *t;
        const IGFXGL_RESOLVED_TRI_STATE *rs;
        uint32_t stSlot, tFlags;
        float sx[3], sy[3], sz[3], invW[3], preEyeZ[3];
        int mnX = 0, mxX = 0, haveBox = 0;
        int16_t mnY = 0, mxY = 0;
        int k;
        uint32_t preW[2] = { 0u, 0u };

        if (clusterCount != 0u && ti >= clusterPassEnd) {
            for (;;) {
                uint32_t ci = ti >> IGFXGL_TRI_CLUSTER_SHIFT;
                uint32_t cEnd = (ci + 1u) << IGFXGL_TRI_CLUSTER_SHIFT;
                int cres;
                if (cEnd > end) cEnd = end;
                if (ci >= clusterCount || (cEnd - ti) < 4u) {
                    clusterPassEnd = end;
                    break;
                }
                cres = sse2_test_tri_cluster(mvp, clVpScale4, clVpBiasOff4, clFbMax4,
                                             allInside, &clusters[ci]);
                if (cres >= 0) {
                    clusterPassEnd = cEnd;
                    break;
                }
                if (cres == -1) localCulled += (cEnd - ti);
                else            localSubpx  += (cEnd - ti);
                ti = cEnd;
                if (ti >= end) break;
            }
            if (ti >= end) break;
        }

        if (fastIdx8) {
            uint32_t scanLim = (clusterCount != 0u && clusterPassEnd < end) ? clusterPassEnd : end;
            uint32_t nextTi = sse2_skip_subpx_idx8(triIdx8, xfBox, ti, scanLim, preW);
            localSubpx += (nextTi - ti);
            if (nextTi >= scanLim) {
                ti = scanLim - 1u;
                continue;
            }
            ti = nextTi;
            {
                const IGFXGL_STATE_TRI_IDX8 *ix8 = &triIdx8[ti];
                uint32_t i0 = (uint32_t)ix8->posIdx[0];
                uint32_t i1 = (uint32_t)ix8->posIdx[1];
                uint32_t i2 = (uint32_t)ix8->posIdx[2];
                uint32_t w01 = preW[0];
                uint32_t w23;
                const IGFXGL_XFORM_POS *xp0, *xp1, *xp2;
                if (!allInside && __builtin_expect((w01 & 0x8000u) != 0u, 0)) {
                    uint32_t oc0 = xfPos[i0].outcode, oc1 = xfPos[i1].outcode, oc2 = xfPos[i2].outcode;
                    if ((oc0 & oc1 & oc2) != 0u) {
                        localCulled++;
                        continue;
                    }
                    if ((oc0 | oc1 | oc2) != 0u) {
                        stSlot = (uint32_t)ix8->stSlot;
                        rs = &resStates[stSlot];
                        t = &tris[ti];
                        sse2_refresh_mat_cache(p, baseMat, matTable, t->matIdx, &lastMatIdx, &effMat,
                                               baseCol, &alphaMask4, prodDiff, prodSpec, &matHasSpec, &shin, &shinInt);
                        igfxgl_clip_emit_state_tri_to_slice(p, fb, rs, &effMat, t, out);
                        continue;
                    }
                }
                w23 = preW[1];
                mnX = (int)(int16_t)(w01 & 0xFFFFu);
                mnY = (int16_t)(w01 >> 16);
                mxX = -(int)(int16_t)(w23 & 0xFFFFu);
                mxY = (int16_t)(-(int)(int16_t)(w23 >> 16));
                haveBox = 1;
                stSlot = (uint32_t)ix8->stSlot;
                tFlags = (uint32_t)ix8->flags;
                rs = &resStates[stSlot];
                xp0 = &xfPos[i0];
                xp1 = &xfPos[i1];
                xp2 = &xfPos[i2];
                sx[0] = xp0->sx; sy[0] = xp0->sy; sz[0] = xp0->sz; invW[0] = xp0->invW; preEyeZ[0] = xp0->eyeZ;
                sx[1] = xp1->sx; sy[1] = xp1->sy; sz[1] = xp1->sz; invW[1] = xp1->invW; preEyeZ[1] = xp1->eyeZ;
                sx[2] = xp2->sx; sy[2] = xp2->sy; sz[2] = xp2->sz; invW[2] = xp2->invW; preEyeZ[2] = xp2->eyeZ;
            }
        } else if (xfPos && (triIdx8 || triIdx)) {
            uint32_t i0, i1, i2;
            const IGFXGL_XFORM_POS *xp0, *xp1, *xp2;
            if (triIdx8) {
                const IGFXGL_STATE_TRI_IDX8 *ix8 = &triIdx8[ti];
                i0 = (uint32_t)ix8->posIdx[0];
                i1 = (uint32_t)ix8->posIdx[1];
                i2 = (uint32_t)ix8->posIdx[2];
                stSlot = (uint32_t)ix8->stSlot;
                tFlags = (uint32_t)ix8->flags;
            } else {
                const IGFXGL_STATE_TRI_IDX *ix = &triIdx[ti];
                i0 = ix->posIdx[0];
                i1 = ix->posIdx[1];
                i2 = ix->posIdx[2];
                if (xfBox) {
                    __m128i b0 = _mm_loadl_epi64((const __m128i *)xfBox[i0].b);
                    __m128i b1 = _mm_loadl_epi64((const __m128i *)xfBox[i1].b);
                    __m128i b2 = _mm_loadl_epi64((const __m128i *)xfBox[i2].b);
                    __m128i mb = _mm_min_epi16(b0, _mm_min_epi16(b1, b2));
                    __m128i db = _mm_add_epi16(mb, _mm_shuffle_epi32(mb, 0x55));
                    uint32_t w01, w23;
                    if ((_mm_movemask_epi8(db) & 0x0A) != 0x0A) {
                        localSubpx++;
                        continue;
                    }
                    w01 = (uint32_t)_mm_cvtsi128_si32(mb);
                    if (!allInside && __builtin_expect((w01 & 0x8000u) != 0u, 0)) {
                        uint32_t oc0 = xfPos[i0].outcode, oc1 = xfPos[i1].outcode, oc2 = xfPos[i2].outcode;
                        if ((oc0 & oc1 & oc2) != 0u) {
                            localCulled++;
                            continue;
                        }
                        if ((oc0 | oc1 | oc2) != 0u) {
                            stSlot = (uint32_t)ix->stSlot;
                            rs = &resStates[stSlot];
                            t = &tris[ti];
                            sse2_refresh_mat_cache(p, baseMat, matTable, t->matIdx, &lastMatIdx, &effMat,
                                                   baseCol, &alphaMask4, prodDiff, prodSpec, &matHasSpec, &shin, &shinInt);
                            igfxgl_clip_emit_state_tri_to_slice(p, fb, rs, &effMat, t, out);
                            continue;
                        }
                    }
                    w23 = (uint32_t)_mm_cvtsi128_si32(_mm_shuffle_epi32(mb, 0x55));
                    mnX = (int)(int16_t)(w01 & 0xFFFFu);
                    mnY = (int16_t)(w01 >> 16);
                    mxX = -(int)(int16_t)(w23 & 0xFFFFu);
                    mxY = (int16_t)(-(int)(int16_t)(w23 >> 16));
                    haveBox = 1;
                }
                stSlot = (uint32_t)ix->stSlot;
                tFlags = (uint32_t)ix->flags;
            }
            xp0 = &xfPos[i0];
            xp1 = &xfPos[i1];
            xp2 = &xfPos[i2];
            if (!haveBox && !allInside) {
                uint32_t oc0 = xp0->outcode, oc1 = xp1->outcode, oc2 = xp2->outcode;
                if ((oc0 & oc1 & oc2) != 0u) {
                    localCulled++;
                    continue;
                }
                if ((oc0 | oc1 | oc2) != 0u) {
                    rs = &resStates[stSlot];
                    t = &tris[ti];
                    sse2_refresh_mat_cache(p, baseMat, matTable, t->matIdx, &lastMatIdx, &effMat,
                                           baseCol, &alphaMask4, prodDiff, prodSpec, &matHasSpec, &shin, &shinInt);
                    igfxgl_clip_emit_state_tri_to_slice(p, fb, rs, &effMat, t, out);
                    continue;
                }
            }
            rs = &resStates[stSlot];
            sx[0] = xp0->sx; sy[0] = xp0->sy; sz[0] = xp0->sz; invW[0] = xp0->invW; preEyeZ[0] = xp0->eyeZ;
            sx[1] = xp1->sx; sy[1] = xp1->sy; sz[1] = xp1->sz; invW[1] = xp1->invW; preEyeZ[1] = xp1->eyeZ;
            sx[2] = xp2->sx; sy[2] = xp2->sy; sz[2] = xp2->sz; invW[2] = xp2->invW; preEyeZ[2] = xp2->eyeZ;
        } else if (xfPos) {
            const IGFXGL_XFORM_POS *xp0, *xp1, *xp2;
            t = &tris[ti];
            stSlot = (uint32_t)t->stSlot;
            tFlags = (uint32_t)t->flags;
            rs = &resStates[stSlot];
            xp0 = &xfPos[t->posIdx[0]];
            xp1 = &xfPos[t->posIdx[1]];
            xp2 = &xfPos[t->posIdx[2]];
            if (!allInside) {
                uint32_t oc0 = xp0->outcode, oc1 = xp1->outcode, oc2 = xp2->outcode;
                if ((oc0 & oc1 & oc2) != 0u) {
                    localCulled++;
                    continue;
                }
                if ((oc0 | oc1 | oc2) != 0u) {
                    sse2_refresh_mat_cache(p, baseMat, matTable, t->matIdx, &lastMatIdx, &effMat,
                                           baseCol, &alphaMask4, prodDiff, prodSpec, &matHasSpec, &shin, &shinInt);
                    igfxgl_clip_emit_state_tri_to_slice(p, fb, rs, &effMat, t, out);
                    continue;
                }
            }
            if (xfBox) {
                __m128i b0 = _mm_loadl_epi64((const __m128i *)xfBox[t->posIdx[0]].b);
                __m128i b1 = _mm_loadl_epi64((const __m128i *)xfBox[t->posIdx[1]].b);
                __m128i b2 = _mm_loadl_epi64((const __m128i *)xfBox[t->posIdx[2]].b);
                __m128i mb = _mm_min_epi16(b0, _mm_min_epi16(b1, b2));
                __m128i db = _mm_add_epi16(mb, _mm_shuffle_epi32(mb, 0x55));
                if ((_mm_movemask_epi8(db) & 0x0A) != 0x0A) {
                    localSubpx++;
                    continue;
                }
                {
                    uint32_t w01 = (uint32_t)_mm_cvtsi128_si32(mb);
                    uint32_t w23 = (uint32_t)_mm_cvtsi128_si32(_mm_shuffle_epi32(mb, 0x55));
                    mnX = (int)(int16_t)(w01 & 0xFFFFu);
                    mnY = (int16_t)(w01 >> 16);
                    mxX = -(int)(int16_t)(w23 & 0xFFFFu);
                    mxY = (int16_t)(-(int)(int16_t)(w23 >> 16));
                    haveBox = 1;
                }
            }
            sx[0] = xp0->sx; sy[0] = xp0->sy; sz[0] = xp0->sz; invW[0] = xp0->invW; preEyeZ[0] = xp0->eyeZ;
            sx[1] = xp1->sx; sy[1] = xp1->sy; sz[1] = xp1->sz; invW[1] = xp1->invW; preEyeZ[1] = xp1->eyeZ;
            sx[2] = xp2->sx; sy[2] = xp2->sy; sz[2] = xp2->sz; invW[2] = xp2->invW; preEyeZ[2] = xp2->eyeZ;
        } else {
            __m128 clip[3];
            __m128 cwVec[3];
            uint32_t ocAll = 0u, ocAnd = 0x3Fu;
            preEyeZ[0] = 0.0f; preEyeZ[1] = 0.0f; preEyeZ[2] = 0.0f;
            t = &tris[ti];
            stSlot = (uint32_t)t->stSlot;
            tFlags = (uint32_t)t->flags;
            rs = &resStates[stSlot];
            for (k = 0; k < 3; k++) {
                const IGFXGL_DL_QUAD_VERT *v = &t->v[k];
                __m128 cl = _mm_add_ps(
                    _mm_add_ps(_mm_mul_ps(c0, _mm_set1_ps(v->x)), _mm_mul_ps(c1, _mm_set1_ps(v->y))),
                    _mm_add_ps(_mm_mul_ps(c2, _mm_set1_ps(v->z)), c3));
                __m128 cw = _mm_shuffle_ps(cl, cl, 0xFF);
                clip[k] = cl;
                cwVec[k] = cw;
                if (!allInside) {
                    uint32_t oc = 0u;
                    if (!(_mm_comigt_ss(cw, minCw) &&
                          _mm_comilt_ss(cw, maxCw) &&
                          _mm_movemask_ps(_mm_cmple_ps(_mm_and_ps(cl, absMask), cw)) == 0xF)) {
                        float vx = _mm_cvtss_f32(cl);
                        float vy = _mm_cvtss_f32(_mm_shuffle_ps(cl, cl, 0x55));
                        float vz = _mm_cvtss_f32(_mm_shuffle_ps(cl, cl, 0xAA));
                        float vw = _mm_cvtss_f32(cw);
                        if (vx < -vw) oc |= 1u;
                        if (vx >  vw) oc |= 2u;
                        if (vy < -vw) oc |= 4u;
                        if (vy >  vw) oc |= 8u;
                        if (vz < -vw) oc |= 16u;
                        if (vz >  vw) oc |= 32u;
                    }
                    ocAll |= oc;
                    ocAnd &= oc;
                }
            }
            if (!allInside) {
                if (ocAnd != 0u) {
                    localCulled++;
                    continue;
                }
                if (ocAll != 0u) {
                    sse2_refresh_mat_cache(p, baseMat, matTable, t->matIdx, &lastMatIdx, &effMat,
                                           baseCol, &alphaMask4, prodDiff, prodSpec, &matHasSpec, &shin, &shinInt);
                    igfxgl_clip_emit_state_tri_to_slice(p, fb, rs, &effMat, t, out);
                    continue;
                }
            }
            {
                __m128 cw4 = _mm_movelh_ps(_mm_unpacklo_ps(cwVec[0], cwVec[1]),
                                           _mm_unpacklo_ps(cwVec[2], oneSs));
                __m128 iw4 = sse2_rcp_nr1_ps(cw4);
                __m128 iwLane[3];
                iwLane[0] = _mm_shuffle_ps(iw4, iw4, 0x00);
                iwLane[1] = _mm_shuffle_ps(iw4, iw4, 0x55);
                iwLane[2] = _mm_shuffle_ps(iw4, iw4, 0xAA);
                for (k = 0; k < 3; k++) {
                    __m128 iw = iwLane[k];
                    __m128 ndc = _mm_mul_ps(clip[k], iw);
                    __m128 scr = _mm_add_ps(_mm_mul_ps(ndc, vpScaleVec), vpBiasVec);
                    __m128 dz = _mm_min_ss(_mm_max_ss(_mm_shuffle_ps(scr, scr, 0xAA), zeroSs), oneSs);
                    invW[k] = _mm_cvtss_f32(iw);
                    sx[k] = _mm_cvtss_f32(scr);
                    sy[k] = _mm_cvtss_f32(_mm_shuffle_ps(scr, scr, 0x55));
                    sz[k] = _mm_cvtss_f32(_mm_mul_ss(dz, zMaxSs));
                }
            }
        }

        {
            float area;
            int isFront;
            uint32_t idx;
            IGFXGL_PRIM *pr;
            IGFXGL_SCR_VERT *sv;
            area = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (sy[1] - sy[0]);
            isFront = ccw ? (area < 0.0f) : (area > 0.0f);
            if ((rs->cullFace && (cullMode == IGFXGL_FRONT_AND_BACK ||
                                  (cullMode == IGFXGL_BACK && !isFront) ||
                                  (cullMode == IGFXGL_FRONT && isFront))) ||
                sse2_fabsf(area) < 1e-4f) {
                localCulled++;
                continue;
            }
            if (!haveBox) {
                mnX = gl_clampi(sse2_floori(sse2_minf(sx[0], sse2_minf(sx[1], sx[2])) + 0.4995f), 0, fbW);
                mxX = gl_clampi(sse2_floori(sse2_maxf(sx[0], sse2_maxf(sx[1], sx[2])) + 0.5005f), 0, fbW);
                mnY = (int16_t)gl_clampi(sse2_floori(sse2_minf(sy[0], sse2_minf(sy[1], sy[2])) + 0.4995f), 0, fbH);
                mxY = (int16_t)gl_clampi(sse2_floori(sse2_maxf(sy[0], sse2_maxf(sy[1], sy[2])) + 0.5005f), 0, fbH);
                if (mnX >= mxX || mnY >= mxY) {
                    localSubpx++;
                    continue;
                }
            }
            if ((mxX - mnX) <= 2 && (mxY - mnY) <= 2) {
                float px0 = (float)mnX + 0.5f, py0 = (float)mnY + 0.5f;
                float dx0 = sx[1] - sx[0], dy0 = sy[1] - sy[0];
                float dx1 = sx[2] - sx[1], dy1 = sy[2] - sy[1];
                float dx2 = sx[0] - sx[2], dy2 = sy[0] - sy[2];
                float b0e = dx0 * (py0 - sy[0]) - dy0 * (px0 - sx[0]);
                float b1e = dx1 * (py0 - sy[1]) - dy1 * (px0 - sx[1]);
                float b2e = dx2 * (py0 - sy[2]) - dy2 * (px0 - sx[2]);
                __m128 E0 = _mm_add_ps(_mm_set1_ps(b0e), _mm_setr_ps(0.0f, -dy0, dx0, dx0 - dy0));
                __m128 E1 = _mm_add_ps(_mm_set1_ps(b1e), _mm_setr_ps(0.0f, -dy1, dx1, dx1 - dy1));
                __m128 E2 = _mm_add_ps(_mm_set1_ps(b2e), _mm_setr_ps(0.0f, -dy2, dx2, dx2 - dy2));
                int vMask = (((mxX - mnX) == 2) ? 0x3 : 0x1) * (((mxY - mnY) == 2) ? 0x5 : 0x1);
                __m128 inside = (area > 0.0f)
                    ? _mm_and_ps(_mm_cmpge_ps(E0, negEpsVec),
                                 _mm_and_ps(_mm_cmpge_ps(E1, negEpsVec), _mm_cmpge_ps(E2, negEpsVec)))
                    : _mm_and_ps(_mm_cmple_ps(E0, posEpsVec),
                                 _mm_and_ps(_mm_cmple_ps(E1, posEpsVec), _mm_cmple_ps(E2, posEpsVec)));
                if ((_mm_movemask_ps(inside) & vMask) == 0) {
                    localSubpx++;
                    continue;
                }
            }

            idx = out->count;
            if (__builtin_expect(idx >= out->cap, 0)) {
                out->subpxCulled += localSubpx;
                out->culled += localCulled;
                out->overflow = 1;
                return;
            }
            pr = &out->prims[idx];
            sv = pr->v;

            t = &tris[ti];
            sse2_refresh_mat_cache(p, baseMat, matTable, t->matIdx, &lastMatIdx, &effMat,
                                   baseCol, &alphaMask4, prodDiff, prodSpec, &matHasSpec, &shin, &shinInt);

            {
                const int isFlat = (rs->isFlat != 0u);
                const int doTex0 = (rs->doTex0 != 0u);
                const int isBlend = (rs->isBlend != 0u);
                int sameNorm = ((tFlags & 1u) != 0u);
                int share = sameNorm && allDir;
                uint32_t litCol = 0u;
                int sharedDone = 0;
                float sharedEyeN[3] = { 0.0f, 0.0f, 0.0f };
                if (isFlat) {
                    const IGFXGL_DL_QUAD_VERT *v2 = &t->v[2];
                    float eye[3] = { 0.0f, 0.0f, 0.0f }, eyeN[3];
                    if (needEye) {
                        __m128 ev = _mm_add_ps(
                            _mm_add_ps(_mm_mul_ps(m0, _mm_set1_ps(v2->x)), _mm_mul_ps(m1, _mm_set1_ps(v2->y))),
                            _mm_add_ps(_mm_mul_ps(m2, _mm_set1_ps(v2->z)), m3));
                        eye[0] = _mm_cvtss_f32(ev);
                        eye[1] = _mm_cvtss_f32(_mm_shuffle_ps(ev, ev, 0x55));
                        eye[2] = _mm_cvtss_f32(_mm_shuffle_ps(ev, ev, 0xAA));
                    }
                    eyeN[0] = nm[0] * v2->nx + nm[3] * v2->ny + nm[6] * v2->nz;
                    eyeN[1] = nm[1] * v2->nx + nm[4] * v2->ny + nm[7] * v2->nz;
                    eyeN[2] = nm[2] * v2->nx + nm[5] * v2->ny + nm[8] * v2->nz;
                    if (doNorm) {
                        float l2 = eyeN[0] * eyeN[0] + eyeN[1] * eyeN[1] + eyeN[2] * eyeN[2];
                        if (sse2_fabsf(l2 - 1.0f) > 1e-4f) {
                            float inv = sse2_rsqrt_nr1(l2);
                            eyeN[0] *= inv; eyeN[1] *= inv; eyeN[2] *= inv;
                        }
                    }
                    litCol = sse2_shade_vert_packed(p, baseCol, prodDiff, prodSpec,
                                                    matHasSpec, shin, shinInt, eye, eyeN);
                } else if (sameNorm) {
                    const IGFXGL_DL_QUAD_VERT *v0 = &t->v[0];
                    sharedEyeN[0] = nm[0] * v0->nx + nm[3] * v0->ny + nm[6] * v0->nz;
                    sharedEyeN[1] = nm[1] * v0->nx + nm[4] * v0->ny + nm[7] * v0->nz;
                    sharedEyeN[2] = nm[2] * v0->nx + nm[5] * v0->ny + nm[8] * v0->nz;
                    if (doNorm) {
                        float l2 = sharedEyeN[0] * sharedEyeN[0] +
                                   sharedEyeN[1] * sharedEyeN[1] +
                                   sharedEyeN[2] * sharedEyeN[2];
                        if (sse2_fabsf(l2 - 1.0f) > 1e-4f) {
                            float inv = sse2_rsqrt_nr1(l2);
                            sharedEyeN[0] *= inv; sharedEyeN[1] *= inv; sharedEyeN[2] *= inv;
                        }
                    }
                }
                if (!isFlat && !share && singleLightIdx >= 0 && sl0 != NULL) {
                    const IGFXGL_DL_QUAD_VERT *v0 = &t->v[0];
                    const IGFXGL_DL_QUAD_VERT *v1 = &t->v[1];
                    const IGFXGL_DL_QUAD_VERT *v2 = &t->v[2];
                    __m128 nxV, nyV, nzV, lxV, lyV, lzV, ndotl;
                    __m128 eyeZVec = zeroVec;
                    int hasEyeZ = 0;
                    if (sameNorm) {
                        nxV = _mm_set1_ps(sharedEyeN[0]);
                        nyV = _mm_set1_ps(sharedEyeN[1]);
                        nzV = _mm_set1_ps(sharedEyeN[2]);
                    } else {
                        __m128 inx = _mm_setr_ps(v0->nx, v1->nx, v2->nx, 0.0f);
                        __m128 iny = _mm_setr_ps(v0->ny, v1->ny, v2->ny, 0.0f);
                        __m128 inz = _mm_setr_ps(v0->nz, v1->nz, v2->nz, 0.0f);
                        nxV = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(nm[0]), inx),
                                                    _mm_mul_ps(_mm_set1_ps(nm[3]), iny)),
                                         _mm_mul_ps(_mm_set1_ps(nm[6]), inz));
                        nyV = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(nm[1]), inx),
                                                    _mm_mul_ps(_mm_set1_ps(nm[4]), iny)),
                                         _mm_mul_ps(_mm_set1_ps(nm[7]), inz));
                        nzV = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(nm[2]), inx),
                                                    _mm_mul_ps(_mm_set1_ps(nm[5]), iny)),
                                         _mm_mul_ps(_mm_set1_ps(nm[8]), inz));
                        if (doNorm) {
                            __m128 l2 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(nxV, nxV), _mm_mul_ps(nyV, nyV)),
                                                   _mm_mul_ps(nzV, nzV));
                            __m128 inv = sse2_rsqrt_nr1_ps(l2);
                            nxV = _mm_mul_ps(nxV, inv);
                            nyV = _mm_mul_ps(nyV, inv);
                            nzV = _mm_mul_ps(nzV, inv);
                        }
                    }
                    if (sl0->position[3] == 0.0f) {
                        lxV = _mm_set1_ps(sl0->normDir[0]);
                        lyV = _mm_set1_ps(sl0->normDir[1]);
                        lzV = _mm_set1_ps(sl0->normDir[2]);
                    } else {
                        __m128 vx = _mm_setr_ps(v0->x, v1->x, v2->x, 0.0f);
                        __m128 vy = _mm_setr_ps(v0->y, v1->y, v2->y, 0.0f);
                        __m128 vz = _mm_setr_ps(v0->z, v1->z, v2->z, 0.0f);
                        __m128 ex = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(mv[0]), vx),
                                                          _mm_mul_ps(_mm_set1_ps(mv[4]), vy)),
                                               _mm_add_ps(_mm_mul_ps(_mm_set1_ps(mv[8]), vz),
                                                          _mm_set1_ps(mv[12])));
                        __m128 ey = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(mv[1]), vx),
                                                          _mm_mul_ps(_mm_set1_ps(mv[5]), vy)),
                                               _mm_add_ps(_mm_mul_ps(_mm_set1_ps(mv[9]), vz),
                                                          _mm_set1_ps(mv[13])));
                        __m128 ez = xfPos
                            ? _mm_setr_ps(preEyeZ[0], preEyeZ[1], preEyeZ[2], 0.0f)
                            : _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(mv[2]), vx),
                                                    _mm_mul_ps(_mm_set1_ps(mv[6]), vy)),
                                         _mm_add_ps(_mm_mul_ps(_mm_set1_ps(mv[10]), vz),
                                                    _mm_set1_ps(mv[14])));
                        __m128 dx = _mm_sub_ps(_mm_set1_ps(sl0->position[0]), ex);
                        __m128 dy = _mm_sub_ps(_mm_set1_ps(sl0->position[1]), ey);
                        __m128 dz = _mm_sub_ps(_mm_set1_ps(sl0->position[2]), ez);
                        __m128 d2 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(dx, dx), _mm_mul_ps(dy, dy)),
                                               _mm_mul_ps(dz, dz));
                        __m128 inv = sse2_rsqrt_nr1_ps(d2);
                        lxV = _mm_mul_ps(dx, inv);
                        lyV = _mm_mul_ps(dy, inv);
                        lzV = _mm_mul_ps(dz, inv);
                        eyeZVec = ez;
                        hasEyeZ = 1;
                    }
                    ndotl = _mm_max_ps(zeroVec,
                        _mm_add_ps(_mm_add_ps(_mm_mul_ps(nxV, lxV), _mm_mul_ps(nyV, lyV)),
                                   _mm_mul_ps(nzV, lzV)));
                    {
                        const float *pd = prodDiff[singleLightIdx];
                        __m128 rV = _mm_add_ps(_mm_set1_ps(baseCol[0]), _mm_mul_ps(ndotl, _mm_set1_ps(pd[0])));
                        __m128 gV = _mm_add_ps(_mm_set1_ps(baseCol[1]), _mm_mul_ps(ndotl, _mm_set1_ps(pd[1])));
                        __m128 bV = _mm_add_ps(_mm_set1_ps(baseCol[2]), _mm_mul_ps(ndotl, _mm_set1_ps(pd[2])));
                        int litMask = _mm_movemask_ps(_mm_cmpgt_ps(ndotl, zeroVec)) & 0x7;
                        if (matHasSpec && sl0->hasSpec && litMask != 0) {
                            const float *ps = prodSpec[singleLightIdx];
                            __m128 ndoth;
                            if (sl0->position[3] == 0.0f) {
                                ndoth = _mm_add_ps(
                                    _mm_add_ps(_mm_mul_ps(nxV, _mm_set1_ps(sl0->halfVec[0])),
                                               _mm_mul_ps(nyV, _mm_set1_ps(sl0->halfVec[1]))),
                                    _mm_mul_ps(nzV, _mm_set1_ps(sl0->halfVec[2])));
                            } else {
                                __m128 hdotn = _mm_max_ps(zeroVec, _mm_add_ps(ndotl, nzV));
                                __m128 hinv = sse2_rsqrt_nr1_ps(_mm_add_ps(twoVec, _mm_mul_ps(twoVec, lzV)));
                                ndoth = _mm_mul_ps(hdotn, hinv);
                            }
                            ndoth = _mm_and_ps(_mm_max_ps(zeroVec, ndoth), _mm_cmpgt_ps(ndotl, zeroVec));
                            if ((_mm_movemask_ps(_mm_cmpgt_ps(ndoth, zeroVec)) & 0x7) != 0) {
                                __m128 sfV;
                                if (shin <= 0.0f || shinInt == 0) {
                                    sfV = _mm_and_ps(_mm_set1_ps(1.0f), _mm_cmpgt_ps(ndoth, zeroVec));
                                } else if (shinInt > 0) {
                                    __m128 acc = _mm_set1_ps(1.0f);
                                    __m128 cur = ndoth;
                                    uint32_t nExp = (uint32_t)shinInt;
                                    while (nExp != 0u) {
                                        if (nExp & 1u) acc = _mm_mul_ps(acc, cur);
                                        cur = _mm_mul_ps(cur, cur);
                                        nExp >>= 1;
                                    }
                                    sfV = _mm_and_ps(acc, _mm_cmpgt_ps(ndoth, zeroVec));
                                } else {
                                    float nh0 = _mm_cvtss_f32(ndoth);
                                    float nh1 = _mm_cvtss_f32(_mm_shuffle_ps(ndoth, ndoth, 0x55));
                                    float nh2 = _mm_cvtss_f32(_mm_shuffle_ps(ndoth, ndoth, 0xAA));
                                    sfV = _mm_setr_ps(
                                        (nh0 > 0.0f) ? sse2_fast_powf_pre(nh0, shin, shinInt) : 0.0f,
                                        (nh1 > 0.0f) ? sse2_fast_powf_pre(nh1, shin, shinInt) : 0.0f,
                                        (nh2 > 0.0f) ? sse2_fast_powf_pre(nh2, shin, shinInt) : 0.0f,
                                        0.0f);
                                }
                                rV = _mm_add_ps(rV, _mm_mul_ps(sfV, _mm_set1_ps(ps[0])));
                                gV = _mm_add_ps(gV, _mm_mul_ps(sfV, _mm_set1_ps(ps[1])));
                                bV = _mm_add_ps(bV, _mm_mul_ps(sfV, _mm_set1_ps(ps[2])));
                            }
                        }
                        {
                            __m128i col4 = sse2_pack4_bgra_ps(rV, gV, bV, alphaMask4);
                            uint32_t cArr[4];
                            float fArr[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
                            _mm_storeu_si128((__m128i *)cArr, col4);
                            if (needFog) {
                                __m128 ez = hasEyeZ ? eyeZVec
                                    : (xfPos ? _mm_setr_ps(preEyeZ[0], preEyeZ[1], preEyeZ[2], 0.0f)
                                             : _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(mv[2]), _mm_setr_ps(v0->x, v1->x, v2->x, 0.0f)),
                                                                     _mm_mul_ps(_mm_set1_ps(mv[6]), _mm_setr_ps(v0->y, v1->y, v2->y, 0.0f))),
                                                          _mm_add_ps(_mm_mul_ps(_mm_set1_ps(mv[10]), _mm_setr_ps(v0->z, v1->z, v2->z, 0.0f)),
                                                                     _mm_set1_ps(mv[14]))));
                                __m128 cAbs = _mm_and_ps(ez, absMask);
                                if (fogMode == IGFXGL_LINEAR) {
                                    __m128 fv = _mm_min_ps(_mm_max_ps(
                                        _mm_mul_ps(_mm_sub_ps(_mm_set1_ps(fogEnd), cAbs), _mm_set1_ps(invFogSpan)),
                                        zeroVec), oneVec);
                                    _mm_storeu_ps(fArr, fv);
                                } else {
                                    float cSc[4];
                                    _mm_storeu_ps(cSc, cAbs);
                                    for (k = 0; k < 3; k++) {
                                        float f = 1.0f;
                                        if (fogMode == IGFXGL_EXP) f = sse2_expf(-fogDensity * cSc[k]);
                                        else if (fogMode == IGFXGL_EXP2) { float d = fogDensity * cSc[k]; f = sse2_expf(-(d * d)); }
                                        fArr[k] = gl_clampf(f, 0.0f, 1.0f);
                                    }
                                }
                            }
                            for (k = 0; k < 3; k++) {
                                const IGFXGL_DL_QUAD_VERT *v = &t->v[k];
                                sv[k].sx = sx[k];
                                sv[k].sy = sy[k];
                                sv[k].sz = sz[k];
                                sv[k].invW = invW[k];
                                sv[k].color = cArr[k];
                                sv[k].fog = fArr[k];
                                if (doTex0) {
                                    sv[k].s[0] = v->s;
                                    sv[k].t[0] = v->t;
                                } else {
                                    sv[k].s[0] = 0.0f;
                                    sv[k].t[0] = 0.0f;
                                }
                                sv[k].s[1] = 0.0f;
                                sv[k].t[1] = 0.0f;
                            }
                        }
                    }
                } else {
                for (k = 0; k < 3; k++) {
                    const IGFXGL_DL_QUAD_VERT *v = &t->v[k];
                    float eye[3] = { 0.0f, 0.0f, 0.0f };
                    sv[k].sx = sx[k];
                    sv[k].sy = sy[k];
                    sv[k].sz = sz[k];
                    sv[k].invW = invW[k];
                    if (!isFlat && needEye) {
                        __m128 ev = _mm_add_ps(
                            _mm_add_ps(_mm_mul_ps(m0, _mm_set1_ps(v->x)), _mm_mul_ps(m1, _mm_set1_ps(v->y))),
                            _mm_add_ps(_mm_mul_ps(m2, _mm_set1_ps(v->z)), m3));
                        eye[0] = _mm_cvtss_f32(ev);
                        eye[1] = _mm_cvtss_f32(_mm_shuffle_ps(ev, ev, 0x55));
                        eye[2] = _mm_cvtss_f32(_mm_shuffle_ps(ev, ev, 0xAA));
                    } else if (needFog) {
                        eye[2] = xfPos ? preEyeZ[k] : (mv[2] * v->x + mv[6] * v->y + mv[10] * v->z + mv[14]);
                    }
                    if (!isFlat && (!share || !sharedDone)) {
                        float eyeN[3];
                        if (sameNorm) {
                            eyeN[0] = sharedEyeN[0];
                            eyeN[1] = sharedEyeN[1];
                            eyeN[2] = sharedEyeN[2];
                        } else {
                            eyeN[0] = nm[0] * v->nx + nm[3] * v->ny + nm[6] * v->nz;
                            eyeN[1] = nm[1] * v->nx + nm[4] * v->ny + nm[7] * v->nz;
                            eyeN[2] = nm[2] * v->nx + nm[5] * v->ny + nm[8] * v->nz;
                            if (doNorm) {
                                float l2 = eyeN[0] * eyeN[0] + eyeN[1] * eyeN[1] + eyeN[2] * eyeN[2];
                                if (sse2_fabsf(l2 - 1.0f) > 1e-4f) {
                                    float inv = sse2_rsqrt_nr1(l2);
                                    eyeN[0] *= inv; eyeN[1] *= inv; eyeN[2] *= inv;
                                }
                            }
                        }
                        sv[k].color = sse2_shade_vert_packed(p, baseCol, prodDiff, prodSpec,
                                                             matHasSpec, shin, shinInt, eye, eyeN);
                        if (share) {
                            litCol = sv[k].color;
                            sharedDone = 1;
                        }
                    } else {
                        sv[k].color = litCol;
                    }
                    if (needFog) {
                        float c = sse2_fabsf(eye[2]);
                        float f = 1.0f;
                        if (fogMode == IGFXGL_LINEAR) {
                            f = (fogEnd - c) * invFogSpan;
                        } else if (fogMode == IGFXGL_EXP) {
                            f = sse2_expf(-fogDensity * c);
                        } else if (fogMode == IGFXGL_EXP2) {
                            float d = fogDensity * c;
                            f = sse2_expf(-(d * d));
                        }
                        sv[k].fog = gl_clampf(f, 0.0f, 1.0f);
                    } else {
                        sv[k].fog = 1.0f;
                    }
                    if (doTex0) {
                        sv[k].s[0] = v->s;
                        sv[k].t[0] = v->t;
                    } else {
                        sv[k].s[0] = 0.0f;
                        sv[k].t[0] = 0.0f;
                    }
                    sv[k].s[1] = 0.0f;
                    sv[k].t[1] = 0.0f;
                }
                }
                {
                    int32_t triArea = sse2_ftoi_round(0.5f * sse2_fabsf(area));
                    pr->kind = IGFXGL_PRIM_TRI;
                    pr->minY = mnY; pr->maxY = mxY; pr->size = 1.0f;
                    pr->stateIdx = rs->stIdx;
                    out->bounds[idx] = (uint32_t)(uint16_t)mnY | ((uint32_t)(uint16_t)mxY << 16);
                    out->count = idx + 1u;
                    if (mnY < out->minY) out->minY = mnY;
                    if (mxY > out->maxY) out->maxY = mxY;
                    if (triArea > 0) {
                        out->areaSum += (uint64_t)(uint32_t)triArea;
                        if (isBlend) out->blendArea += (uint64_t)(uint32_t)triArea;
                    }
                }
            }
        }
    }
    out->subpxCulled += localSubpx;
    out->culled += localCulled;
}
