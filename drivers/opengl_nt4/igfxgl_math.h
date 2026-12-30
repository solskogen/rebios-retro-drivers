/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * igfxgl_math.h - Freestanding zero-CRT x87/scalar math & 4x4 matrix helpers
 *
 * Used strictly in user-mode igfxglnt4.dll (and Linux host unit tests).
 */
#ifndef _IGFXGL_MATH_H_
#define _IGFXGL_MATH_H_

#include <stdint.h>

#define IGFXGL_PI 3.14159265358979323846f

static __inline float gl_fabsf(float x) {
#if defined(__i386__) && !defined(__IGFXGL_HOST_TEST__)
    __asm__("fabs" : "+t"(x));
    return x;
#else
    return (x < 0.0f) ? -x : x;
#endif
}

static __inline float gl_clampf(float x, float lo, float hi) {
    if (x < lo) return lo;
    if (x > hi) return hi;
    return x;
}

static __inline float gl_minf(float a, float b) { return (a < b) ? a : b; }
static __inline float gl_maxf(float a, float b) { return (a > b) ? a : b; }

static __inline int gl_clampi(int x, int lo, int hi) {
    if (x < lo) return lo;
    if (x > hi) return hi;
    return x;
}

static __inline int32_t gl_ftoi_round(float x) {
#if defined(__i386__) && !defined(__IGFXGL_HOST_TEST__)
    int32_t r;
    __asm__("fistpl %0" : "=m"(r) : "t"(x) : "st");
    return r;
#else
    return (x >= 0.0f) ? (int32_t)(x + 0.5f) : (int32_t)(x - 0.5f);
#endif
}

static __inline int32_t gl_floori(float x) {
    int32_t r = gl_ftoi_round(x);
    return ((float)r > x) ? (r - 1) : r;
}

static __inline float gl_floorf(float x) {
    return (float)gl_floori(x);
}

static __inline uint32_t gl_div255(uint32_t x) {
    return (x + 1u + (x >> 8)) >> 8;
}

static __inline uint64_t gl_rdtsc(void) {
#if (defined(__i386__) || defined(__x86_64__)) && !defined(__IGFXGL_HOST_TEST__)
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
#else
    return 0u;
#endif
}

static __inline float gl_sqrtf(float x) {
    if (x <= 0.0f) return 0.0f;
#if defined(__i386__) && !defined(__IGFXGL_HOST_TEST__)
    {
        float r;
        __asm__("fsqrt" : "=t"(r) : "0"(x));
        return r;
    }
#else
    {
        float g = x;
        int i;
        union { float f; uint32_t u; } u;
        u.f = x;
        u.u = 0x1FBD1DF5u + (u.u >> 1);
        g = u.f;
        for (i = 0; i < 4; i++) {
            g = 0.5f * (g + x / g);
        }
        return g;
    }
#endif
}

static __inline float gl_rsqrtf(float x) {
    float s = gl_sqrtf(x);
    return (s > 1e-12f) ? (1.0f / s) : 0.0f;
}

static __inline float gl_fast_rsqrtf(float x) {
    float halfx, y;
    union { float f; uint32_t u; } u;
    if (x <= 1e-24f) return 0.0f;
    u.f = x;
    u.u = 0x5F3759DFu - (u.u >> 1);
    halfx = 0.5f * x;
    y = u.f;
    y = y * (1.5f - halfx * y * y);
    y = y * (1.5f - halfx * y * y);
    return y;
}

static __inline float gl_sinf(float x) {
#if defined(__i386__) && !defined(__IGFXGL_HOST_TEST__)
    float r;
    __asm__("fsin" : "=t"(r) : "0"(x));
    return r;
#else
    /* Range-reduced minimax polynomial */
    float k = gl_floorf(x * (1.0f / (2.0f * IGFXGL_PI)) + 0.5f);
    float y = x - k * (2.0f * IGFXGL_PI);
    float y2;
    if (y > 0.5f * IGFXGL_PI) y = IGFXGL_PI - y;
    else if (y < -0.5f * IGFXGL_PI) y = -IGFXGL_PI - y;
    y2 = y * y;
    return y * (1.0f + y2 * (-0.16666667f + y2 * (0.00833333f + y2 * (-0.00019841f + y2 * 0.00000276f))));
#endif
}

static __inline float gl_cosf(float x) {
#if defined(__i386__) && !defined(__IGFXGL_HOST_TEST__)
    float r;
    __asm__("fcos" : "=t"(r) : "0"(x));
    return r;
#else
    return gl_sinf(x + 0.5f * IGFXGL_PI);
#endif
}

static __inline float gl_expf(float x) {
    if (x < -80.0f) return 0.0f;
    if (x > 80.0f) return 1e34f;
    {
        /* e^x = 2^(x * log2(e)) */
        float t = x * 1.4426950408889634f;
        int ip = gl_floori(t);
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

static __inline float gl_log2f(float x) {
    union { float f; uint32_t u; } v;
    int e;
    float m, r;
    if (x <= 0.0f) return -126.0f;
    v.f = x;
    e = (int)((v.u >> 23) & 0xFFu) - 127;
    v.u = (v.u & 0x007FFFFFu) | 0x3F800000u;
    m = v.f;
    /* log2(m) for m in [1,2) via (m-1)/(m+1) series */
    r = (m - 1.0f) / (m + 1.0f);
    {
        float r2 = r * r;
        float lnm = 2.0f * r * (1.0f + r2 * (0.33333333f + r2 * (0.2f + r2 * 0.14285714f)));
        return (float)e + lnm * 1.4426950408889634f;
    }
}

static __inline float gl_powf(float base, float exp) {
    if (exp == 0.0f) return 1.0f;
    if (base <= 0.0f) return 0.0f;
    if (exp == 1.0f) return base;
    if (exp == 2.0f) return base * base;
    return gl_expf(exp * gl_log2f(base) * 0.6931471805599453f);
}

static __inline float gl_fast_powf(float base, float exp) {
    int ei;
    if (exp == 0.0f) return 1.0f;
    if (base <= 0.0f) return 0.0f;
    ei = gl_ftoi_round(exp);
    if (ei >= 0 && ei <= 128 && gl_fabsf(exp - (float)ei) < 1e-3f) {
        float r = 1.0f;
        float b = base;
        uint32_t n = (uint32_t)ei;
        while (n != 0u) {
            if (n & 1u) r *= b;
            b *= b;
            n >>= 1;
        }
        return r;
    }
    return gl_powf(base, exp);
}

static __inline int gl_log2i_floor(uint32_t v) {
    int r = 0;
    while (v > 1u) {
        v >>= 1;
        r++;
    }
    return r;
}

static __inline uint32_t gl_next_pow2(uint32_t v) {
    uint32_t p = 1u;
    if (v == 0u) return 1u;
    while (p < v && p < (1u << 16)) {
        p <<= 1;
    }
    return p;
}

/* Column-major 4x4 matrix helpers (OpenGL convention) */
static __inline void gl_mat4_identity(float m[16]) {
    int i;
    for (i = 0; i < 16; i++) m[i] = 0.0f;
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}

static __inline void gl_mat4_copy(float dst[16], const float src[16]) {
    int i;
    for (i = 0; i < 16; i++) dst[i] = src[i];
}

static __inline void gl_mat4_mul(float out[16], const float a[16], const float b[16]) {
    float r[16];
    int c, row, k;
    for (c = 0; c < 4; c++) {
        for (row = 0; row < 4; row++) {
            float sum = 0.0f;
            for (k = 0; k < 4; k++) {
                sum += a[k * 4 + row] * b[c * 4 + k];
            }
            r[c * 4 + row] = sum;
        }
    }
    gl_mat4_copy(out, r);
}

static __inline void gl_mat4_mul_vec4(float out[4], const float m[16], const float v[4]) {
    float x = v[0], y = v[1], z = v[2], w = v[3];
    out[0] = m[0] * x + m[4] * y + m[8]  * z + m[12] * w;
    out[1] = m[1] * x + m[5] * y + m[9]  * z + m[13] * w;
    out[2] = m[2] * x + m[6] * y + m[10] * z + m[14] * w;
    out[3] = m[3] * x + m[7] * y + m[11] * z + m[15] * w;
}

static __inline void gl_mat4_mul_vec3_dir(float out[3], const float m[16], const float v[3]) {
    float x = v[0], y = v[1], z = v[2];
    out[0] = m[0] * x + m[4] * y + m[8]  * z;
    out[1] = m[1] * x + m[5] * y + m[9]  * z;
    out[2] = m[2] * x + m[6] * y + m[10] * z;
}

/* Compute inverse-transpose of upper 3x3 for normal transform. */
static __inline void gl_mat4_normal_mat3(float out9[9], const float m[16]) {
    float a00 = m[0], a01 = m[4], a02 = m[8];
    float a10 = m[1], a11 = m[5], a12 = m[9];
    float a20 = m[2], a21 = m[6], a22 = m[10];
    float c00 = a11 * a22 - a12 * a21;
    float c01 = -(a10 * a22 - a12 * a20);
    float c02 = a10 * a21 - a11 * a20;
    float c10 = -(a01 * a22 - a02 * a21);
    float c11 = a00 * a22 - a02 * a20;
    float c12 = -(a00 * a21 - a01 * a20);
    float c20 = a01 * a12 - a02 * a11;
    float c21 = -(a00 * a12 - a02 * a10);
    float c22 = a00 * a11 - a01 * a10;
    float det = a00 * c00 + a01 * c01 + a02 * c02;
    if (gl_fabsf(det) < 1e-18f) {
        out9[0] = 1.0f; out9[1] = 0.0f; out9[2] = 0.0f;
        out9[3] = 0.0f; out9[4] = 1.0f; out9[5] = 0.0f;
        out9[6] = 0.0f; out9[7] = 0.0f; out9[8] = 1.0f;
        return;
    }
    {
        float inv = 1.0f / det;
        /* Cofactor matrix is already the transpose of adjugate */
        out9[0] = c00 * inv; out9[1] = c01 * inv; out9[2] = c02 * inv;
        out9[3] = c10 * inv; out9[4] = c11 * inv; out9[5] = c12 * inv;
        out9[6] = c20 * inv; out9[7] = c21 * inv; out9[8] = c22 * inv;
    }
}

#endif /* _IGFXGL_MATH_H_ */
