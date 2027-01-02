/* SPDX-License-Identifier: MIT */
/*
 * igfx_blt32.h - Consolidated 2D Rect, Clip, Dirty-Queue & 32bpp Shadow/WC-VRAM Core
 *
 * Pure freestanding C89 + <stdint.h> header shared across:
 *   - Windows 98 / 98SE MiniVDD:    drivers/display_igfx/vxd_wram.c   (Open Watcom v2)
 *   - Windows NT 4.0 GDI Driver:    drivers/display_igfx2k/igfxnt4d.c (MinGW-w64 i686)
 *   - Win2k / XP / XP x64 GDI:      drivers/display_igfx2k/igfx2kd.c  (MinGW-w64 i686 & x86_64)
 *   - Linux ASan/UBSan Host Tests:  tests/host/test_igfxnt4d_clip.c
 *
 * Rules: zero OS headers, zero CRT calls, zero x87/MMX FP instructions on 32-bit x86;
 * uses SSE2 non-temporal streaming stores (movntdq) automatically on 64-bit XP x64.
 */
#ifndef _IGFX_BLT32_H_
#define _IGFX_BLT32_H_

#include <stddef.h>
#include <stdint.h>

#if defined(__WATCOMC__)
#define IGFX_BLT_INLINE static __inline
#elif defined(__GNUC__) || defined(__clang__)
#define IGFX_BLT_INLINE static __inline__
#else
#define IGFX_BLT_INLINE static
#endif

typedef struct _IGFXNT4_RECT {
    int32_t left;
    int32_t top;
    int32_t right;
    int32_t bottom;
} IGFXNT4_RECT;

typedef IGFXNT4_RECT IGFX_BLT_RECT;

IGFX_BLT_INLINE int igfxnt4_norm_clip_rect(
    int32_t cx,
    int32_t cy,
    const IGFXNT4_RECT *in,
    IGFXNT4_RECT *out)
{
    int32_t l, t, r, b;
    if (!in || !out || cx <= 0 || cy <= 0) {
        return 0;
    }
    l = in->left;
    t = in->top;
    r = in->right;
    b = in->bottom;
    if (l > r) { int32_t tmp = l; l = r; r = tmp; }
    if (t > b) { int32_t tmp = t; t = b; b = tmp; }
    if (l < 0) l = 0;
    if (t < 0) t = 0;
    if (r > cx) r = cx;
    if (b > cy) b = cy;
    if (l >= r || t >= b) {
        return 0;
    }
    out->left = l;
    out->top = t;
    out->right = r;
    out->bottom = b;
    return 1;
}

IGFX_BLT_INLINE int igfxnt4_intersect_rect(
    const IGFXNT4_RECT *a,
    const IGFXNT4_RECT *b,
    IGFXNT4_RECT *out)
{
    int32_t l, t, r, bt;
    if (!a || !b || !out) {
        return 0;
    }
    l = (a->left > b->left) ? a->left : b->left;
    t = (a->top > b->top) ? a->top : b->top;
    r = (a->right < b->right) ? a->right : b->right;
    bt = (a->bottom < b->bottom) ? a->bottom : b->bottom;
    if (l >= r || t >= bt) {
        return 0;
    }
    out->left = l;
    out->top = t;
    out->right = r;
    out->bottom = bt;
    return 1;
}

IGFX_BLT_INLINE void igfxnt4_rect_union(IGFXNT4_RECT *acc, int *have, const IGFXNT4_RECT *r)
{
    int32_t l, t, ri, b;
    if (!acc || !have || !r) {
        return;
    }
    l = r->left; t = r->top; ri = r->right; b = r->bottom;
    if (l > ri) { int32_t tmp = l; l = ri; ri = tmp; }
    if (t > b) { int32_t tmp = t; t = b; b = tmp; }
    if (l == ri || t == b) {
        return;
    }
    if (!*have) {
        acc->left = l; acc->top = t; acc->right = ri; acc->bottom = b;
        *have = 1;
    } else {
        if (l < acc->left) acc->left = l;
        if (t < acc->top) acc->top = t;
        if (ri > acc->right) acc->right = ri;
        if (b > acc->bottom) acc->bottom = b;
    }
}

/* Shared dirty-rectangle coalescing queue (used across Win98 & Win2k/XP/XP64).
 * Merges rects within mergePad pixels; collapses to 1 union bounding box when full. */
IGFX_BLT_INLINE void igfx_dirty_coalesce_rect(
    IGFXNT4_RECT *rects,
    uint32_t *ioCount,
    uint32_t maxRects,
    int32_t mergePad,
    const IGFXNT4_RECT *r)
{
    uint32_t i, cnt;
    if (!rects || !ioCount || maxRects == 0u || !r ||
        r->left >= r->right || r->top >= r->bottom) {
        return;
    }
    if (mergePad < 0) {
        mergePad = 0;
    }
    cnt = *ioCount;
    for (i = 0u; i < cnt; i++) {
        IGFXNT4_RECT *d = &rects[i];
        if (r->left <= d->right + mergePad && r->right + mergePad >= d->left &&
            r->top <= d->bottom + mergePad && r->bottom + mergePad >= d->top) {
            if (r->left < d->left) d->left = r->left;
            if (r->top < d->top) d->top = r->top;
            if (r->right > d->right) d->right = r->right;
            if (r->bottom > d->bottom) d->bottom = r->bottom;
            return;
        }
    }
    if (cnt < maxRects) {
        rects[cnt] = *r;
        *ioCount = cnt + 1u;
        return;
    }
    {
        IGFXNT4_RECT u = *r;
        for (i = 0u; i < cnt; i++) {
            const IGFXNT4_RECT *d = &rects[i];
            if (d->left < u.left) u.left = d->left;
            if (d->top < u.top) u.top = d->top;
            if (d->right > u.right) u.right = d->right;
            if (d->bottom > u.bottom) u.bottom = d->bottom;
        }
        rects[0] = u;
        *ioCount = 1u;
    }
}

IGFX_BLT_INLINE void igfxnt4_copy_dwords(void *dst, const void *src, uint32_t dwords)
{
    if (dwords == 0u) {
        return;
    }
#if defined(_WIN64) && defined(__GNUC__) && !defined(__IGFXNT4_HOST_TEST__)
    {
        uint8_t *d = (uint8_t *)dst;
        const uint8_t *s = (const uint8_t *)src;
        size_t blocks64 = (size_t)(dwords >> 4);
        size_t blocks16;
        if (blocks64 != 0u) {
            __asm__ __volatile__(
                "1:\n\t"
                "movdqu (%1), %%xmm0\n\t"
                "movdqu 16(%1), %%xmm1\n\t"
                "movdqu 32(%1), %%xmm2\n\t"
                "movdqu 48(%1), %%xmm3\n\t"
                "movdqu %%xmm0, (%0)\n\t"
                "movdqu %%xmm1, 16(%0)\n\t"
                "movdqu %%xmm2, 32(%0)\n\t"
                "movdqu %%xmm3, 48(%0)\n\t"
                "add $64, %0\n\t"
                "add $64, %1\n\t"
                "dec %2\n\t"
                "jnz 1b"
                : "+r"(d), "+r"(s), "+r"(blocks64)
                :
                : "xmm0", "xmm1", "xmm2", "xmm3", "memory", "cc");
            dwords &= 15u;
        }
        blocks16 = (size_t)(dwords >> 2);
        if (blocks16 != 0u) {
            __asm__ __volatile__(
                "1:\n\t"
                "movdqu (%1), %%xmm0\n\t"
                "movdqu %%xmm0, (%0)\n\t"
                "add $16, %0\n\t"
                "add $16, %1\n\t"
                "dec %2\n\t"
                "jnz 1b"
                : "+r"(d), "+r"(s), "+r"(blocks16)
                :
                : "xmm0", "memory", "cc");
            dwords &= 3u;
        }
        while (dwords > 0u) {
            *(uint32_t *)d = *(const uint32_t *)s;
            d += 4;
            s += 4;
            dwords--;
        }
        return;
    }
#else
    if (dwords < 32u) {
        uint32_t *d = (uint32_t *)dst;
        const uint32_t *s = (const uint32_t *)src;
        while (dwords >= 4u) {
            d[0] = s[0];
            d[1] = s[1];
            d[2] = s[2];
            d[3] = s[3];
            d += 4;
            s += 4;
            dwords -= 4u;
        }
        while (dwords > 0u) {
            *d++ = *s++;
            dwords--;
        }
        return;
    }
#if defined(__i386__) && defined(__GNUC__) && !defined(__IGFXNT4_HOST_TEST__)
    __asm__ __volatile__(
        "cld\n\t"
        "rep movsl"
        : "+D"(dst), "+S"(src), "+c"(dwords)
        :
        : "memory", "cc");
#elif defined(__WATCOMC__) && defined(__386__)
    _asm {
        push esi
        push edi
        push ecx
        cld
        mov edi, [dst]
        mov esi, [src]
        mov ecx, [dwords]
        rep movsd
        pop ecx
        pop edi
        pop esi
    }
#else
    {
        uint32_t *d = (uint32_t *)dst;
        const uint32_t *s = (const uint32_t *)src;
        uint32_t i;
        for (i = 0u; i < dwords; i++) {
            d[i] = s[i];
        }
    }
#endif
#endif
}

/* Write-only streaming copy into Write-Combining (WC) VRAM. */
IGFX_BLT_INLINE void igfx_copy_wc_dwords(void *dst, const void *src, uint32_t dwords)
{
    if (dwords == 0u) {
        return;
    }
#if defined(_WIN64) && defined(__GNUC__) && !defined(__IGFXNT4_HOST_TEST__)
    {
        uint8_t *d = (uint8_t *)dst;
        const uint8_t *s = (const uint8_t *)src;
        if ((((uintptr_t)d) & 3u) != 0u) {
            size_t count = (size_t)dwords;
            __asm__ __volatile__(
                "cld\n\t"
                "rep movsl"
                : "+D"(d), "+S"(s), "+c"(count)
                :
                : "memory", "cc");
            return;
        }
        while (dwords > 0u && (((uintptr_t)d) & 15u) != 0u) {
            *(uint32_t *)d = *(const uint32_t *)s;
            d += 4;
            s += 4;
            dwords--;
        }
        {
            size_t blocks64 = (size_t)(dwords >> 4);
            size_t blocks16;
            if (blocks64 != 0u) {
                __asm__ __volatile__(
                    "1:\n\t"
                    "movdqu (%1), %%xmm0\n\t"
                    "movdqu 16(%1), %%xmm1\n\t"
                    "movdqu 32(%1), %%xmm2\n\t"
                    "movdqu 48(%1), %%xmm3\n\t"
                    "movntdq %%xmm0, (%0)\n\t"
                    "movntdq %%xmm1, 16(%0)\n\t"
                    "movntdq %%xmm2, 32(%0)\n\t"
                    "movntdq %%xmm3, 48(%0)\n\t"
                    "add $64, %0\n\t"
                    "add $64, %1\n\t"
                    "dec %2\n\t"
                    "jnz 1b"
                    : "+r"(d), "+r"(s), "+r"(blocks64)
                    :
                    : "xmm0", "xmm1", "xmm2", "xmm3", "memory", "cc");
                dwords &= 15u;
            }
            blocks16 = (size_t)(dwords >> 2);
            if (blocks16 != 0u) {
                __asm__ __volatile__(
                    "1:\n\t"
                    "movdqu (%1), %%xmm0\n\t"
                    "movntdq %%xmm0, (%0)\n\t"
                    "add $16, %0\n\t"
                    "add $16, %1\n\t"
                    "dec %2\n\t"
                    "jnz 1b"
                    : "+r"(d), "+r"(s), "+r"(blocks16)
                    :
                    : "xmm0", "memory", "cc");
                dwords &= 3u;
            }
        }
        while (dwords > 0u) {
            *(uint32_t *)d = *(const uint32_t *)s;
            d += 4;
            s += 4;
            dwords--;
        }
    }
#else
    igfxnt4_copy_dwords(dst, src, dwords);
#endif
}

IGFX_BLT_INLINE void igfxnt4_copy_dwords_rev(void *dst, const void *src, uint32_t dwords)
{
    uint32_t *d = (uint32_t *)dst;
    const uint32_t *s = (const uint32_t *)src;
    while (dwords > 0u) {
        dwords--;
        d[dwords] = s[dwords];
    }
}

IGFX_BLT_INLINE void igfxnt4_fill_dwords(void *dst, uint32_t color, uint32_t dwords)
{
    if (dwords == 0u) {
        return;
    }
#if defined(_WIN64) && defined(__GNUC__) && !defined(__IGFXNT4_HOST_TEST__)
    {
        uint8_t *d = (uint8_t *)dst;
        if (dwords >= 4u) {
            size_t blocks64 = (size_t)(dwords >> 4);
            size_t blocks16;
            if (blocks64 != 0u) {
                __asm__ __volatile__(
                    "movd %2, %%xmm0\n\t"
                    "pshufd $0, %%xmm0, %%xmm0\n\t"
                    "1:\n\t"
                    "movdqu %%xmm0, (%0)\n\t"
                    "movdqu %%xmm0, 16(%0)\n\t"
                    "movdqu %%xmm0, 32(%0)\n\t"
                    "movdqu %%xmm0, 48(%0)\n\t"
                    "add $64, %0\n\t"
                    "dec %1\n\t"
                    "jnz 1b"
                    : "+r"(d), "+r"(blocks64)
                    : "r"(color)
                    : "xmm0", "memory", "cc");
                dwords &= 15u;
            }
            blocks16 = (size_t)(dwords >> 2);
            if (blocks16 != 0u) {
                __asm__ __volatile__(
                    "movd %2, %%xmm0\n\t"
                    "pshufd $0, %%xmm0, %%xmm0\n\t"
                    "1:\n\t"
                    "movdqu %%xmm0, (%0)\n\t"
                    "add $16, %0\n\t"
                    "dec %1\n\t"
                    "jnz 1b"
                    : "+r"(d), "+r"(blocks16)
                    : "r"(color)
                    : "xmm0", "memory", "cc");
                dwords &= 3u;
            }
        }
        while (dwords > 0u) {
            *(uint32_t *)d = color;
            d += 4;
            dwords--;
        }
        return;
    }
#else
    if (dwords < 32u) {
        uint32_t *d = (uint32_t *)dst;
        while (dwords >= 4u) {
            d[0] = color;
            d[1] = color;
            d[2] = color;
            d[3] = color;
            d += 4;
            dwords -= 4u;
        }
        while (dwords > 0u) {
            *d++ = color;
            dwords--;
        }
        return;
    }
#if defined(__i386__) && defined(__GNUC__) && !defined(__IGFXNT4_HOST_TEST__)
    __asm__ __volatile__(
        "cld\n\t"
        "rep stosl"
        : "+D"(dst), "+c"(dwords)
        : "a"(color)
        : "memory", "cc");
#elif defined(__WATCOMC__) && defined(__386__)
    _asm {
        push edi
        push ecx
        push eax
        cld
        mov edi, [dst]
        mov eax, [color]
        mov ecx, [dwords]
        rep stosd
        pop eax
        pop ecx
        pop edi
    }
#else
    {
        uint32_t *d = (uint32_t *)dst;
        uint32_t i;
        for (i = 0u; i < dwords; i++) {
            d[i] = color;
        }
    }
#endif
#endif
}

/* Write-only streaming fill into Write-Combining (WC) VRAM. */
IGFX_BLT_INLINE void igfx_fill_wc_dwords(void *dst, uint32_t color, uint32_t dwords)
{
    if (dwords == 0u) {
        return;
    }
#if defined(_WIN64) && defined(__GNUC__) && !defined(__IGFXNT4_HOST_TEST__)
    {
        uint8_t *d = (uint8_t *)dst;
        if ((((uintptr_t)d) & 3u) != 0u) {
            size_t count = (size_t)dwords;
            __asm__ __volatile__(
                "cld\n\t"
                "rep stosl"
                : "+D"(d), "+c"(count)
                : "a"(color)
                : "memory", "cc");
            return;
        }
        while (dwords > 0u && (((uintptr_t)d) & 15u) != 0u) {
            *(uint32_t *)d = color;
            d += 4;
            dwords--;
        }
        if (dwords >= 4u) {
            size_t blocks64 = (size_t)(dwords >> 4);
            size_t blocks16;
            if (blocks64 != 0u) {
                __asm__ __volatile__(
                    "movd %2, %%xmm0\n\t"
                    "pshufd $0, %%xmm0, %%xmm0\n\t"
                    "1:\n\t"
                    "movntdq %%xmm0, (%0)\n\t"
                    "movntdq %%xmm0, 16(%0)\n\t"
                    "movntdq %%xmm0, 32(%0)\n\t"
                    "movntdq %%xmm0, 48(%0)\n\t"
                    "add $64, %0\n\t"
                    "dec %1\n\t"
                    "jnz 1b"
                    : "+r"(d), "+r"(blocks64)
                    : "r"(color)
                    : "xmm0", "memory", "cc");
                dwords &= 15u;
            }
            blocks16 = (size_t)(dwords >> 2);
            if (blocks16 != 0u) {
                __asm__ __volatile__(
                    "movd %2, %%xmm0\n\t"
                    "pshufd $0, %%xmm0, %%xmm0\n\t"
                    "1:\n\t"
                    "movntdq %%xmm0, (%0)\n\t"
                    "add $16, %0\n\t"
                    "dec %1\n\t"
                    "jnz 1b"
                    : "+r"(d), "+r"(blocks16)
                    : "r"(color)
                    : "xmm0", "memory", "cc");
                dwords &= 3u;
            }
        }
        while (dwords > 0u) {
            *(uint32_t *)d = color;
            d += 4;
            dwords--;
        }
    }
#else
    igfxnt4_fill_dwords(dst, color, dwords);
#endif
}

/* Compute aligned dword span for a dirty rectangle flush (any bpp).
 * Returns 1 if non-empty, 0 if empty/out-of-bounds. */
IGFX_BLT_INLINE int igfxnt4_calc_flush_span(
    int32_t cx,
    int32_t cy,
    uint32_t bytesPerPixel,
    uint32_t srcStride,
    uint32_t dstStride,
    const IGFXNT4_RECT *in,
    IGFXNT4_RECT *outClipped,
    uint32_t *outXByteOff,
    uint32_t *outDwords,
    int *outContiguous)
{
    IGFXNT4_RECT r;
    uint32_t minStride, xOff, xEnd;

    if (!outClipped || !outXByteOff || !outDwords || !outContiguous) {
        return 0;
    }
    if (bytesPerPixel == 0u || srcStride == 0u || dstStride == 0u) {
        return 0;
    }
    if (!igfxnt4_norm_clip_rect(cx, cy, in, &r)) {
        return 0;
    }
    minStride = (srcStride < dstStride) ? srcStride : dstStride;
    xOff = ((uint32_t)r.left * bytesPerPixel) & ~3u;
    xEnd = (((uint32_t)r.right * bytesPerPixel) + 3u) & ~3u;
    if (xEnd > minStride) {
        xEnd = minStride & ~3u;
    }
    if (xEnd <= xOff) {
        return 0;
    }
    *outClipped = r;
    *outXByteOff = xOff;
    *outDwords = (xEnd - xOff) >> 2;
    *outContiguous = (xOff == 0u && xEnd == dstStride && srcStride == dstStride) ? 1 : 0;
    return 1;
}

/* Write-only flush from WB shadow RAM to WC VRAM (zero reads from dst). */
IGFX_BLT_INLINE void igfxnt4_flush_rect_mem(
    uint8_t *dstVram,
    uint32_t dstStride,
    const uint8_t *srcShadow,
    uint32_t srcStride,
    int32_t cx,
    int32_t cy,
    uint32_t bytesPerPixel,
    const IGFXNT4_RECT *prcl)
{
    IGFXNT4_RECT r;
    uint32_t xOff = 0u, dwords = 0u;
    int contig = 0;
    int32_t y, rows;
    const uint8_t *src;
    uint8_t *dst;

    if (!dstVram || !srcShadow) {
        return;
    }
    if (!igfxnt4_calc_flush_span(cx, cy, bytesPerPixel, srcStride, dstStride,
                                 prcl, &r, &xOff, &dwords, &contig)) {
        return;
    }
    rows = r.bottom - r.top;
    src = srcShadow + (size_t)(uint32_t)r.top * (size_t)srcStride + xOff;
    dst = dstVram + (size_t)(uint32_t)r.top * (size_t)dstStride + xOff;
    if (contig) {
        igfx_copy_wc_dwords(dst, src, dwords * (uint32_t)rows);
    } else {
        for (y = 0; y < rows; y++) {
            igfx_copy_wc_dwords(dst, src, dwords);
            src += srcStride;
            dst += dstStride;
        }
    }
}

/* Solid 32bpp fill in WB shadow RAM for a pre-clipped rect. */
IGFX_BLT_INLINE void igfxnt4_solid_fill32_rect(
    uint8_t *dstShadow,
    uint32_t dstStride,
    const IGFXNT4_RECT *r,
    uint32_t color)
{
    int32_t rows, y;
    uint32_t dwords;
    uint8_t *dst;

    if (!dstShadow || !r || r->left >= r->right || r->top >= r->bottom) {
        return;
    }
    dwords = (uint32_t)(r->right - r->left);
    rows = r->bottom - r->top;
    dst = dstShadow + (size_t)(uint32_t)r->top * (size_t)dstStride + (size_t)(uint32_t)r->left * 4u;
    if (dwords * 4u == dstStride) {
        igfxnt4_fill_dwords(dst, color, dwords * (uint32_t)rows);
    } else {
        for (y = 0; y < rows; y++) {
            igfxnt4_fill_dwords(dst, color, dwords);
            dst += dstStride;
        }
    }
}

/* Solid 32bpp fill dual-written to WB shadow RAM and WC VRAM (zero shadow reads).
 * Separates shadow and VRAM row loops so WC write-combining stays pure sequential. */
IGFX_BLT_INLINE void igfxnt4_solid_fill32_dual(
    uint8_t *dstShadow,
    uint32_t shadowStride,
    uint8_t *dstVram,
    uint32_t vramStride,
    const IGFXNT4_RECT *r,
    uint32_t color)
{
    int32_t rows, y;
    uint32_t dwords;
    uint8_t *vRow;

    if (!dstShadow || !r || r->left >= r->right || r->top >= r->bottom) {
        return;
    }
    igfxnt4_solid_fill32_rect(dstShadow, shadowStride, r, color);
    if (!dstVram) {
        return;
    }
    dwords = (uint32_t)(r->right - r->left);
    rows = r->bottom - r->top;
    vRow = dstVram + (size_t)(uint32_t)r->top * (size_t)vramStride + (size_t)(uint32_t)r->left * 4u;
    if (dwords * 4u == vramStride) {
        igfx_fill_wc_dwords(vRow, color, dwords * (uint32_t)rows);
    } else {
        for (y = 0; y < rows; y++) {
            igfx_fill_wc_dwords(vRow, color, dwords);
            vRow += vramStride;
        }
    }
}

/* Byte-at-a-time 1bpp glyph blit into WB shadow RAM (skips 0x00 bytes in 1 check
 * and unrolls full interior bytes). Updates tight ink bounds if non-NULL. */
IGFX_BLT_INLINE int igfxnt4_blit_glyph1bpp_shadow32(
    uint8_t *shadowBase,
    uint32_t shadowStride,
    int32_t cl,
    int32_t ct,
    int32_t cr,
    int32_t cb,
    int32_t gx0,
    int32_t gy0,
    int32_t gw,
    int32_t gh,
    const uint8_t *bits,
    uint32_t color,
    IGFXNT4_RECT *ink,
    int *haveInk)
{
    int32_t x0, y0, x1, y1, sy, srcStride;
    int32_t startByte, endByte;
    const uint8_t *srcRow;

    if (!shadowBase || !bits || gw <= 0 || gh <= 0) {
        return 0;
    }
    x0 = (gx0 > cl) ? gx0 : cl;
    y0 = (gy0 > ct) ? gy0 : ct;
    x1 = (gx0 + gw < cr) ? (gx0 + gw) : cr;
    y1 = (gy0 + gh < cb) ? (gy0 + gh) : cb;
    if (x0 >= x1 || y0 >= y1) {
        return 0;
    }
    if (ink && haveInk) {
        IGFXNT4_RECT gr;
        gr.left = x0;
        gr.top = y0;
        gr.right = x1;
        gr.bottom = y1;
        igfxnt4_rect_union(ink, haveInk, &gr);
    }

    srcStride = (gw + 7) >> 3;
    startByte = (x0 - gx0) >> 3;
    endByte = (x1 - gx0 + 7) >> 3;
    srcRow = bits + (size_t)(uint32_t)(y0 - gy0) * (size_t)srcStride;

    for (sy = y0; sy < y1; sy++) {
        uint32_t *sRow = (uint32_t *)(shadowBase + (size_t)(uint32_t)sy * (size_t)shadowStride);
        int32_t bi;
        for (bi = startByte; bi < endByte; bi++) {
            uint8_t b = srcRow[bi];
            int32_t px = gx0 + (bi << 3);
            if (b == 0u) {
                continue;
            }
            if (px >= x0 && px + 8 <= x1) {
                uint32_t *d = sRow + px;
                uint32_t m;
                m = 0u - (uint32_t)((b >> 7) & 1u); d[0] = (d[0] & ~m) | (color & m);
                m = 0u - (uint32_t)((b >> 6) & 1u); d[1] = (d[1] & ~m) | (color & m);
                m = 0u - (uint32_t)((b >> 5) & 1u); d[2] = (d[2] & ~m) | (color & m);
                m = 0u - (uint32_t)((b >> 4) & 1u); d[3] = (d[3] & ~m) | (color & m);
                m = 0u - (uint32_t)((b >> 3) & 1u); d[4] = (d[4] & ~m) | (color & m);
                m = 0u - (uint32_t)((b >> 2) & 1u); d[5] = (d[5] & ~m) | (color & m);
                m = 0u - (uint32_t)((b >> 1) & 1u); d[6] = (d[6] & ~m) | (color & m);
                m = 0u - (uint32_t)( b       & 1u); d[7] = (d[7] & ~m) | (color & m);
            } else {
                int bit;
                for (bit = 0; bit < 8; bit++) {
                    int32_t sx = px + bit;
                    if (sx >= x0 && sx < x1 && (b & (uint8_t)(0x80u >> bit)) != 0u) {
                        sRow[sx] = color;
                    }
                }
            }
        }
        srcRow += srcStride;
    }
    return 1;
}

/* Byte-at-a-time 1bpp glyph blit dual-written to WB shadow RAM and WC VRAM. */
IGFX_BLT_INLINE int igfxnt4_blit_glyph1bpp_dual32(
    uint8_t *shadowBase,
    uint32_t shadowStride,
    uint8_t *vramBase,
    uint32_t vramStride,
    int32_t cl,
    int32_t ct,
    int32_t cr,
    int32_t cb,
    int32_t gx0,
    int32_t gy0,
    int32_t gw,
    int32_t gh,
    const uint8_t *bits,
    uint32_t color)
{
    int32_t x0, y0, x1, y1, sy, srcStride;
    int32_t startByte, endByte;
    const uint8_t *srcRow;

    if (!shadowBase || !bits || gw <= 0 || gh <= 0) {
        return 0;
    }
    x0 = (gx0 > cl) ? gx0 : cl;
    y0 = (gy0 > ct) ? gy0 : ct;
    x1 = (gx0 + gw < cr) ? (gx0 + gw) : cr;
    y1 = (gy0 + gh < cb) ? (gy0 + gh) : cb;
    if (x0 >= x1 || y0 >= y1) {
        return 0;
    }

    srcStride = (gw + 7) >> 3;
    startByte = (x0 - gx0) >> 3;
    endByte = (x1 - gx0 + 7) >> 3;
    srcRow = bits + (size_t)(uint32_t)(y0 - gy0) * (size_t)srcStride;

    for (sy = y0; sy < y1; sy++) {
        uint32_t *sRow = (uint32_t *)(shadowBase + (size_t)(uint32_t)sy * (size_t)shadowStride);
        uint32_t *vRow = vramBase ? (uint32_t *)(vramBase + (size_t)(uint32_t)sy * (size_t)vramStride) : NULL;
        int32_t bi;
        for (bi = startByte; bi < endByte; bi++) {
            uint8_t b = srcRow[bi];
            int32_t px = gx0 + (bi << 3);
            if (b == 0u) {
                continue;
            }
            if (px >= x0 && px + 8 <= x1) {
                uint32_t *ds = sRow + px;
                if (vRow) {
                    uint32_t *dv = vRow + px;
                    if (b & 0x80u) { ds[0] = color; dv[0] = color; }
                    if (b & 0x40u) { ds[1] = color; dv[1] = color; }
                    if (b & 0x20u) { ds[2] = color; dv[2] = color; }
                    if (b & 0x10u) { ds[3] = color; dv[3] = color; }
                    if (b & 0x08u) { ds[4] = color; dv[4] = color; }
                    if (b & 0x04u) { ds[5] = color; dv[5] = color; }
                    if (b & 0x02u) { ds[6] = color; dv[6] = color; }
                    if (b & 0x01u) { ds[7] = color; dv[7] = color; }
                } else {
                    if (b & 0x80u) ds[0] = color;
                    if (b & 0x40u) ds[1] = color;
                    if (b & 0x20u) ds[2] = color;
                    if (b & 0x10u) ds[3] = color;
                    if (b & 0x08u) ds[4] = color;
                    if (b & 0x04u) ds[5] = color;
                    if (b & 0x02u) ds[6] = color;
                    if (b & 0x01u) ds[7] = color;
                }
            } else {
                int bit;
                for (bit = 0; bit < 8; bit++) {
                    int32_t sx = px + bit;
                    if (sx >= x0 && sx < x1 && (b & (uint8_t)(0x80u >> bit)) != 0u) {
                        sRow[sx] = color;
                        if (vRow) vRow[sx] = color;
                    }
                }
            }
        }
        srcRow += srcStride;
    }
    return 1;
}

/* Detect a simple closed integer-aligned axis-aligned rectangle from 28.4
 * fixed-point path vertices (4 or 5 points; if 5, last point equals first). */
IGFX_BLT_INLINE int igfxnt4_detect_axis_rect(
    const int32_t *ptsXY,
    uint32_t count,
    int32_t *outMinX,
    int32_t *outMinY,
    int32_t *outMaxX,
    int32_t *outMaxY)
{
    int32_t x[4], y[4];
    int32_t minX, maxX, minY, maxY;
    uint32_t i;
    int firstHoriz;

    if (!ptsXY || !outMinX || !outMinY || !outMaxX || !outMaxY) {
        return 0;
    }
    if (count == 5u) {
        if (ptsXY[8] != ptsXY[0] || ptsXY[9] != ptsXY[1]) {
            return 0;
        }
    } else if (count != 4u) {
        return 0;
    }

    for (i = 0u; i < 4u; i++) {
        int32_t fx = ptsXY[i * 2u];
        int32_t fy = ptsXY[i * 2u + 1u];
        if (((fx | fy) & 15) != 0) {
            return 0;
        }
        x[i] = fx >> 4;
        y[i] = fy >> 4;
    }

    if (y[0] == y[1] && x[0] != x[1]) {
        firstHoriz = 1;
    } else if (x[0] == x[1] && y[0] != y[1]) {
        firstHoriz = 0;
    } else {
        return 0;
    }
    for (i = 0u; i < 4u; i++) {
        uint32_t j = (i + 1u) & 3u;
        int wantHoriz = (firstHoriz ^ (int)(i & 1u));
        if (wantHoriz) {
            if (y[i] != y[j] || x[i] == x[j]) return 0;
        } else {
            if (x[i] != x[j] || y[i] == y[j]) return 0;
        }
    }

    minX = maxX = x[0];
    minY = maxY = y[0];
    for (i = 1u; i < 4u; i++) {
        if (x[i] < minX) minX = x[i];
        if (x[i] > maxX) maxX = x[i];
        if (y[i] < minY) minY = y[i];
        if (y[i] > maxY) maxY = y[i];
    }
    if (maxX < minX + 2 || maxY < minY + 2) {
        return 0;
    }
    *outMinX = minX;
    *outMinY = minY;
    *outMaxX = maxX;
    *outMaxY = maxY;
    return 1;
}

/* 32bpp copy in WB shadow RAM supporting full vertical & horizontal overlap
 * as well as negative srcDelta (bottom-up DIB sources). */
IGFX_BLT_INLINE void igfxnt4_copy32_rect(
    uint8_t *dstShadow,
    uint32_t dstStride,
    const uint8_t *srcBits,
    int32_t srcDelta,
    const IGFXNT4_RECT *r,
    int32_t srcX,
    int32_t srcY)
{
    int32_t w, h, y;
    uint8_t *dst;
    const uint8_t *src;

    if (!dstShadow || !srcBits || srcDelta == 0 || !r || r->left >= r->right || r->top >= r->bottom) {
        return;
    }
    w = r->right - r->left;
    h = r->bottom - r->top;

    if (srcBits == dstShadow && r->top > srcY && r->top < srcY + h) {
        dst = dstShadow + (size_t)(uint32_t)(r->bottom - 1) * (size_t)dstStride + (size_t)(uint32_t)r->left * 4u;
        src = srcBits + (ptrdiff_t)(srcY + h - 1) * (ptrdiff_t)srcDelta + (ptrdiff_t)srcX * 4;
        for (y = h - 1; y >= 0; y--) {
            igfxnt4_copy_dwords(dst, src, (uint32_t)w);
            dst -= dstStride;
            src -= srcDelta;
        }
    } else if (srcBits == dstShadow && r->top == srcY && r->left > srcX && r->left < srcX + w) {
        dst = dstShadow + (size_t)(uint32_t)r->top * (size_t)dstStride + (size_t)(uint32_t)r->left * 4u;
        src = srcBits + (ptrdiff_t)srcY * (ptrdiff_t)srcDelta + (ptrdiff_t)srcX * 4;
        for (y = 0; y < h; y++) {
            igfxnt4_copy_dwords_rev(dst, src, (uint32_t)w);
            dst += dstStride;
            src += srcDelta;
        }
    } else {
        dst = dstShadow + (size_t)(uint32_t)r->top * (size_t)dstStride + (size_t)(uint32_t)r->left * 4u;
        src = srcBits + (ptrdiff_t)srcY * (ptrdiff_t)srcDelta + (ptrdiff_t)srcX * 4;
        for (y = 0; y < h; y++) {
            igfxnt4_copy_dwords(dst, src, (uint32_t)w);
            dst += dstStride;
            src += srcDelta;
        }
    }
}

/* Single-source dual copy to WB shadow RAM and WC VRAM.
 * - On 64-bit (_WIN64): reads source ONCE in 64-byte SSE2 blocks and writes
 *   both WB shadow (movdqu) and WC VRAM (movntdq) in the same loop.
 * - On 32-bit x86 (no kernel FP/SIMD allowed): slices into <= 2048-dword (8 KiB)
 *   spans so src + dstShadow (<= 16 KiB) stays 100% inside a 24 KiB L1D cache,
 *   making the second Fast-String rep movsl into WC VRAM a pure L1D hit. */
IGFX_BLT_INLINE void igfx_copy_dual_dwords(
    uint8_t *dstShadow,
    uint8_t *dstVram,
    const uint8_t *src,
    uint32_t dwords)
{
    if (dwords == 0u) {
        return;
    }
#if defined(_WIN64) && defined(__GNUC__) && !defined(__IGFXNT4_HOST_TEST__)
    if ((((uintptr_t)dstVram) & 3u) == 0u) {
        uint8_t *ds = dstShadow;
        uint8_t *dv = dstVram;
        const uint8_t *s = src;
        while (dwords > 0u && (((uintptr_t)dv) & 15u) != 0u) {
            uint32_t px = *(const uint32_t *)s;
            *(uint32_t *)ds = px;
            *(uint32_t *)dv = px;
            s += 4;
            ds += 4;
            dv += 4;
            dwords--;
        }
        {
            size_t blocks64 = (size_t)(dwords >> 4);
            size_t blocks16;
            if (blocks64 != 0u) {
                __asm__ __volatile__(
                    "1:\n\t"
                    "movdqu (%2), %%xmm0\n\t"
                    "movdqu 16(%2), %%xmm1\n\t"
                    "movdqu 32(%2), %%xmm2\n\t"
                    "movdqu 48(%2), %%xmm3\n\t"
                    "movdqu %%xmm0, (%0)\n\t"
                    "movdqu %%xmm1, 16(%0)\n\t"
                    "movdqu %%xmm2, 32(%0)\n\t"
                    "movdqu %%xmm3, 48(%0)\n\t"
                    "movntdq %%xmm0, (%1)\n\t"
                    "movntdq %%xmm1, 16(%1)\n\t"
                    "movntdq %%xmm2, 32(%1)\n\t"
                    "movntdq %%xmm3, 48(%1)\n\t"
                    "add $64, %0\n\t"
                    "add $64, %1\n\t"
                    "add $64, %2\n\t"
                    "dec %3\n\t"
                    "jnz 1b"
                    : "+r"(ds), "+r"(dv), "+r"(s), "+r"(blocks64)
                    :
                    : "xmm0", "xmm1", "xmm2", "xmm3", "memory", "cc");
                dwords &= 15u;
            }
            blocks16 = (size_t)(dwords >> 2);
            if (blocks16 != 0u) {
                __asm__ __volatile__(
                    "1:\n\t"
                    "movdqu (%2), %%xmm0\n\t"
                    "movdqu %%xmm0, (%0)\n\t"
                    "movntdq %%xmm0, (%1)\n\t"
                    "add $16, %0\n\t"
                    "add $16, %1\n\t"
                    "add $16, %2\n\t"
                    "dec %3\n\t"
                    "jnz 1b"
                    : "+r"(ds), "+r"(dv), "+r"(s), "+r"(blocks16)
                    :
                    : "xmm0", "memory", "cc");
                dwords &= 3u;
            }
        }
        while (dwords > 0u) {
            uint32_t px = *(const uint32_t *)s;
            *(uint32_t *)ds = px;
            *(uint32_t *)dv = px;
            s += 4;
            ds += 4;
            dv += 4;
            dwords--;
        }
        return;
    }
#endif
    while (dwords > 2048u) {
        igfxnt4_copy_dwords(dstShadow, src, 2048u);
        igfx_copy_wc_dwords(dstVram, src, 2048u);
        src += 8192u;
        dstShadow += 8192u;
        dstVram += 8192u;
        dwords -= 2048u;
    }
    igfxnt4_copy_dwords(dstShadow, src, dwords);
    igfx_copy_wc_dwords(dstVram, src, dwords);
}

/* 32bpp copy to WB shadow RAM and WC VRAM. Supports negative srcDelta
 * (bottom-up DIB sources). For external sources, copies each L1-hot source
 * row to both targets; for same-surface scrolls, performs overlap-safe
 * shadow copy first and then streams to WC VRAM. */
IGFX_BLT_INLINE void igfxnt4_copy32_dual(
    uint8_t *dstShadow,
    uint32_t shadowStride,
    uint8_t *dstVram,
    uint32_t vramStride,
    const uint8_t *srcBits,
    int32_t srcDelta,
    const IGFXNT4_RECT *r,
    int32_t srcX,
    int32_t srcY)
{
    int32_t h, y;
    uint32_t w;
    uint8_t *sRow, *vRow;
    const uint8_t *srcRow;

    if (!dstShadow || !srcBits || srcDelta == 0 || !r || r->left >= r->right || r->top >= r->bottom) {
        return;
    }
    if (!dstVram || srcBits == dstShadow) {
        igfxnt4_copy32_rect(dstShadow, shadowStride, srcBits, srcDelta, r, srcX, srcY);
        if (dstVram) {
            w = (uint32_t)(r->right - r->left);
            h = r->bottom - r->top;
            sRow = dstShadow + (size_t)(uint32_t)r->top * (size_t)shadowStride + (size_t)(uint32_t)r->left * 4u;
            vRow = dstVram + (size_t)(uint32_t)r->top * (size_t)vramStride + (size_t)(uint32_t)r->left * 4u;
            if (w * 4u == shadowStride && shadowStride == vramStride) {
                igfx_copy_wc_dwords(vRow, sRow, w * (uint32_t)h);
            } else {
                for (y = 0; y < h; y++) {
                    igfx_copy_wc_dwords(vRow, sRow, w);
                    sRow += shadowStride;
                    vRow += vramStride;
                }
            }
        }
        return;
    }
    w = (uint32_t)(r->right - r->left);
    h = r->bottom - r->top;
    sRow = dstShadow + (size_t)(uint32_t)r->top * (size_t)shadowStride + (size_t)(uint32_t)r->left * 4u;
    vRow = dstVram + (size_t)(uint32_t)r->top * (size_t)vramStride + (size_t)(uint32_t)r->left * 4u;
    srcRow = srcBits + (ptrdiff_t)srcY * (ptrdiff_t)srcDelta + (ptrdiff_t)srcX * 4;
    if (srcDelta > 0 && w * 4u == (uint32_t)srcDelta &&
        w * 4u == shadowStride && shadowStride == vramStride) {
        igfx_copy_dual_dwords(sRow, vRow, srcRow, w * (uint32_t)h);
        return;
    }
    for (y = 0; y < h; y++) {
        igfx_copy_dual_dwords(sRow, vRow, srcRow, w);
        srcRow += srcDelta;
        sRow += shadowStride;
        vRow += vramStride;
    }
}

#endif /* _IGFX_BLT32_H_ */
