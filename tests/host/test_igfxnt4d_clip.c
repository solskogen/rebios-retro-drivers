/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_igfxnt4d_clip.c - Host unit tests for common/igfx_blt32.h
 *
 * Verifies:
 *   - Rect normalization & clamping (inverted coords, OOB, empty)
 *   - Rect intersection & union
 *   - 32bpp solid fill with exact edge isolation (no OOB writes)
 *   - 32bpp overlapping vertical scroll (up & down) & horizontal shift (left & right)
 *   - DC_COMPLEX multi-rect clipping mask isolation
 *   - Dirty-rect WC flush span math (full-width contiguous vs partial row-by-row)
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define __IGFXNT4_HOST_TEST__ 1
#include "igfx_blt32.h"

static void test_norm_intersect_union(void) {
    IGFXNT4_RECT in, out, a, b, acc;
    int have = 0;

    /* Inverted rect + clipping */
    in = (IGFXNT4_RECT){ 120, 90, -10, -5 };
    assert(igfxnt4_norm_clip_rect(100, 80, &in, &out) == 1);
    assert(out.left == 0 && out.top == 0 && out.right == 100 && out.bottom == 80);

    /* Completely outside */
    in = (IGFXNT4_RECT){ 100, 10, 150, 20 };
    assert(igfxnt4_norm_clip_rect(100, 80, &in, &out) == 0);

    /* Empty */
    in = (IGFXNT4_RECT){ 10, 10, 10, 20 };
    assert(igfxnt4_norm_clip_rect(100, 80, &in, &out) == 0);

    /* Intersection */
    a = (IGFXNT4_RECT){ 10, 10, 50, 50 };
    b = (IGFXNT4_RECT){ 30, 40, 80, 90 };
    assert(igfxnt4_intersect_rect(&a, &b, &out) == 1);
    assert(out.left == 30 && out.top == 40 && out.right == 50 && out.bottom == 50);

    b = (IGFXNT4_RECT){ 50, 50, 80, 90 };
    assert(igfxnt4_intersect_rect(&a, &b, &out) == 0);

    /* Union */
    igfxnt4_rect_union(&acc, &have, &a);
    assert(have == 1);
    b = (IGFXNT4_RECT){ 60, 5, 70, 80 };
    igfxnt4_rect_union(&acc, &have, &b);
    assert(acc.left == 10 && acc.top == 5 && acc.right == 70 && acc.bottom == 80);
}

static void test_solid_fill_and_flush_span(void) {
    enum { W = 32, H = 24, STRIDE = W * 4 };
    uint32_t shadow[W * H];
    uint32_t vram[W * H];
    IGFXNT4_RECT r, out;
    uint32_t xOff = 0, dw = 0;
    int contig = 0, x, y;

    memset(shadow, 0x11, sizeof(shadow));
    memset(vram, 0x22, sizeof(vram));

    /* Fill interior rect [4, 20) x [3, 15) */
    r = (IGFXNT4_RECT){ 4, 3, 20, 15 };
    igfxnt4_solid_fill32_rect((uint8_t *)shadow, STRIDE, &r, 0x00AABBCCu);
    for (y = 0; y < H; y++) {
        for (x = 0; x < W; x++) {
            uint32_t exp = (x >= 4 && x < 20 && y >= 3 && y < 15) ? 0x00AABBCCu : 0x11111111u;
            assert(shadow[y * W + x] == exp);
        }
    }

    /* Full-width contiguous span check */
    r = (IGFXNT4_RECT){ 0, 2, W, 10 };
    assert(igfxnt4_calc_flush_span(W, H, 4, STRIDE, STRIDE, &r, &out, &xOff, &dw, &contig) == 1);
    assert(contig == 1 && xOff == 0 && dw == W);

    /* Partial span check */
    r = (IGFXNT4_RECT){ 4, 3, 20, 15 };
    assert(igfxnt4_calc_flush_span(W, H, 4, STRIDE, STRIDE, &r, &out, &xOff, &dw, &contig) == 1);
    assert(contig == 0 && xOff == 16 && dw == 16);

    /* Flush only [4, 20) x [3, 15) into vram and verify isolation */
    igfxnt4_flush_rect_mem((uint8_t *)vram, STRIDE, (const uint8_t *)shadow, STRIDE, W, H, 4, &r);
    for (y = 0; y < H; y++) {
        for (x = 0; x < W; x++) {
            uint32_t exp = (x >= 4 && x < 20 && y >= 3 && y < 15) ? 0x00AABBCCu : 0x22222222u;
            assert(vram[y * W + x] == exp);
        }
    }

    /* 24bpp unaligned flush rounding check */
    r = (IGFXNT4_RECT){ 1, 0, 5, 2 };
    assert(igfxnt4_calc_flush_span(W, H, 3, W * 3, W * 3, &r, &out, &xOff, &dw, &contig) == 1);
    assert(xOff == 0 && dw == 4 && contig == 0);
}

static void test_overlapping_scroll_and_shift(void) {
    enum { W = 16, H = 16, STRIDE = W * 4 };
    uint32_t buf[W * H];
    uint32_t ref[W * H];
    IGFXNT4_RECT r;
    int x, y;

    /* Unique pattern */
    for (y = 0; y < H; y++) {
        for (x = 0; x < W; x++) {
            buf[y * W + x] = (uint32_t)(y * 100 + x);
            ref[y * W + x] = buf[y * W + x];
        }
    }

    /* Scroll DOWN (overlapping vertical: dst top=5 > srcY=2) */
    r = (IGFXNT4_RECT){ 2, 5, 12, 13 };
    igfxnt4_copy32_rect((uint8_t *)buf, STRIDE, (const uint8_t *)buf, STRIDE, &r, 2, 2);
    for (y = 5; y < 13; y++) {
        for (x = 2; x < 12; x++) {
            assert(buf[y * W + x] == ref[(y - 3) * W + x]);
        }
    }

    /* Reset and scroll UP (dst top=1 < srcY=4) */
    memcpy(buf, ref, sizeof(buf));
    r = (IGFXNT4_RECT){ 2, 1, 12, 10 };
    igfxnt4_copy32_rect((uint8_t *)buf, STRIDE, (const uint8_t *)buf, STRIDE, &r, 2, 4);
    for (y = 1; y < 10; y++) {
        for (x = 2; x < 12; x++) {
            assert(buf[y * W + x] == ref[(y + 3) * W + x]);
        }
    }

    /* Reset and shift RIGHT (overlapping horizontal: dst left=5 > srcX=2) */
    memcpy(buf, ref, sizeof(buf));
    r = (IGFXNT4_RECT){ 5, 3, 13, 8 };
    igfxnt4_copy32_rect((uint8_t *)buf, STRIDE, (const uint8_t *)buf, STRIDE, &r, 2, 3);
    for (y = 3; y < 8; y++) {
        for (x = 5; x < 13; x++) {
            assert(buf[y * W + x] == ref[y * W + (x - 3)]);
        }
    }

    /* Reset and shift LEFT (dst left=1 < srcX=4) */
    memcpy(buf, ref, sizeof(buf));
    r = (IGFXNT4_RECT){ 1, 3, 10, 8 };
    igfxnt4_copy32_rect((uint8_t *)buf, STRIDE, (const uint8_t *)buf, STRIDE, &r, 4, 3);
    for (y = 3; y < 8; y++) {
        for (x = 1; x < 10; x++) {
            assert(buf[y * W + x] == ref[y * W + (x + 3)]);
        }
    }
}

static void test_complex_clip_isolation(void) {
    enum { W = 20, H = 20, STRIDE = W * 4 };
    uint32_t shadow[W * H];
    uint32_t vram[W * H];
    IGFXNT4_RECT target = { 0, 0, W, H };
    IGFXNT4_RECT clips[2] = {
        { 1, 1, 6, 6 },
        { 10, 8, 18, 15 },
    };
    int i, x, y;

    memset(shadow, 0, sizeof(shadow));
    memset(vram, 0x55, sizeof(vram));

    for (i = 0; i < 2; i++) {
        IGFXNT4_RECT sub;
        if (igfxnt4_intersect_rect(&target, &clips[i], &sub)) {
            igfxnt4_solid_fill32_rect((uint8_t *)shadow, STRIDE, &sub, 0x00FF00FFu);
            igfxnt4_flush_rect_mem((uint8_t *)vram, STRIDE, (const uint8_t *)shadow, STRIDE, W, H, 4, &sub);
        }
    }

    for (y = 0; y < H; y++) {
        for (x = 0; x < W; x++) {
            int in0 = (x >= 1 && x < 6 && y >= 1 && y < 6);
            int in1 = (x >= 10 && x < 18 && y >= 8 && y < 15);
            uint32_t exp = (in0 || in1) ? 0x00FF00FFu : 0x55555555u;
            assert(vram[y * W + x] == exp);
        }
    }
}

static void test_dual_fill_and_copy(void) {
    enum { W = 96, H = 16, STRIDE = W * 4 };
    uint32_t src[W * H];
    uint32_t shadow[W * H];
    uint32_t vram[W * H];
    uint32_t ref[W * H];
    IGFXNT4_RECT rSmall, rLarge;
    int x, y;

    memset(shadow, 0x11, sizeof(shadow));
    memset(vram, 0x22, sizeof(vram));

    /* Small (< 64 dwords) and large (>= 64 dwords) dual solid fills */
    rSmall = (IGFXNT4_RECT){ 3, 1, 20, 4 };
    igfxnt4_solid_fill32_dual((uint8_t *)shadow, STRIDE, (uint8_t *)vram, STRIDE, &rSmall, 0x00123456u);
    rLarge = (IGFXNT4_RECT){ 4, 6, 80, 12 };
    igfxnt4_solid_fill32_dual((uint8_t *)shadow, STRIDE, (uint8_t *)vram, STRIDE, &rLarge, 0x00654321u);
    for (y = 0; y < H; y++) {
        for (x = 0; x < W; x++) {
            int inS = (x >= 3 && x < 20 && y >= 1 && y < 4);
            int inL = (x >= 4 && x < 80 && y >= 6 && y < 12);
            uint32_t expS = inS ? 0x00123456u : (inL ? 0x00654321u : 0x11111111u);
            uint32_t expV = inS ? 0x00123456u : (inL ? 0x00654321u : 0x22222222u);
            assert(shadow[y * W + x] == expS);
            assert(vram[y * W + x] == expV);
        }
    }

    /* External source dual copy (small + large spans) */
    for (y = 0; y < H; y++) {
        for (x = 0; x < W; x++) {
            src[y * W + x] = (uint32_t)((y << 16) ^ (x * 2654435761u));
        }
    }
    memset(shadow, 0x33, sizeof(shadow));
    memset(vram, 0x44, sizeof(vram));
    igfxnt4_copy32_dual((uint8_t *)shadow, STRIDE, (uint8_t *)vram, STRIDE,
                        (const uint8_t *)src, STRIDE, &rSmall, 5, 2);
    igfxnt4_copy32_dual((uint8_t *)shadow, STRIDE, (uint8_t *)vram, STRIDE,
                        (const uint8_t *)src, STRIDE, &rLarge, 2, 1);
    for (y = 0; y < H; y++) {
        for (x = 0; x < W; x++) {
            int inS = (x >= 3 && x < 20 && y >= 1 && y < 4);
            int inL = (x >= 4 && x < 80 && y >= 6 && y < 12);
            uint32_t expS = inS ? src[(y - 1 + 2) * W + (x - 3 + 5)]
                                : (inL ? src[(y - 6 + 1) * W + (x - 4 + 2)] : 0x33333333u);
            uint32_t expV = inS ? src[(y - 1 + 2) * W + (x - 3 + 5)]
                                : (inL ? src[(y - 6 + 1) * W + (x - 4 + 2)] : 0x44444444u);
            assert(shadow[y * W + x] == expS);
            assert(vram[y * W + x] == expV);
        }
    }

    /* Same-surface overlapping downward scroll with dual copy to VRAM */
    memcpy(shadow, src, sizeof(shadow));
    memcpy(ref, src, sizeof(ref));
    memset(vram, 0x77, sizeof(vram));
    rLarge = (IGFXNT4_RECT){ 4, 5, 84, 14 };
    igfxnt4_copy32_dual((uint8_t *)shadow, STRIDE, (uint8_t *)vram, STRIDE,
                        (const uint8_t *)shadow, STRIDE, &rLarge, 4, 2);
    for (y = 5; y < 14; y++) {
        for (x = 4; x < 84; x++) {
            uint32_t exp = ref[(y - 3) * W + x];
            assert(shadow[y * W + x] == exp);
            assert(vram[y * W + x] == exp);
        }
    }
}

static void test_glyph_blit_and_axis_rect(void) {
    enum { W = 32, H = 16, STRIDE = W * 4 };
    uint32_t shadow[W * H];
    /* 12x4 glyph (2 bytes/row): byte 0 = 0x00 skipped, byte 1 = 0xA0 (bits 0,2) */
    const uint8_t glyph[4 * 2] = {
        0x00, 0xA0,
        0xFF, 0x00,
        0x81, 0xC0,
        0x00, 0x00
    };
    IGFXNT4_RECT ink = { 0, 0, 0, 0 };
    int haveInk = 0;
    int x, y;

    memset(shadow, 0x10, sizeof(shadow));
    /* Blit at (-2, 1) clipped to [0, 0, 12, 5) to exercise left/right edge clipping */
    assert(igfxnt4_blit_glyph1bpp_shadow32((uint8_t *)shadow, STRIDE,
                                           0, 0, 12, 5,
                                           -2, 1, 12, 4,
                                           glyph, 0x00FEFEFEu,
                                           &ink, &haveInk) == 1);
    assert(haveInk == 1);
    assert(ink.left == 0 && ink.top == 1 && ink.right == 10 && ink.bottom == 5);
    for (y = 0; y < H; y++) {
        for (x = 0; x < W; x++) {
            int set = 0;
            if (x >= 0 && x < 10 && y >= 1 && y < 5) {
                int gx = x + 2;
                int gy = y - 1;
                uint8_t b = glyph[gy * 2 + (gx >> 3)];
                set = (b & (uint8_t)(0x80u >> (gx & 7))) != 0;
            }
            assert(shadow[y * W + x] == (set ? 0x00FEFEFEu : 0x10101010u));
        }
    }

    /* Completely clipped out */
    assert(igfxnt4_blit_glyph1bpp_shadow32((uint8_t *)shadow, STRIDE,
                                           0, 0, 12, 5,
                                           20, 1, 12, 4,
                                           glyph, 0x00FFFFFFu,
                                           NULL, NULL) == 0);

    /* Unclipped multi-byte interior glyph */
    memset(shadow, 0, sizeof(shadow));
    haveInk = 0;
    assert(igfxnt4_blit_glyph1bpp_shadow32((uint8_t *)shadow, STRIDE,
                                           0, 0, W, H,
                                           4, 2, 12, 4,
                                           glyph, 0x00ABCDEFu,
                                           &ink, &haveInk) == 1);
    assert(ink.left == 4 && ink.top == 2 && ink.right == 16 && ink.bottom == 6);
    assert(shadow[2 * W + 12] == 0x00ABCDEFu);
    assert(shadow[2 * W + 13] == 0u);
    assert(shadow[2 * W + 14] == 0x00ABCDEFu);
    assert(shadow[3 * W + 4]  == 0x00ABCDEFu);
    assert(shadow[3 * W + 11] == 0x00ABCDEFu);
    assert(shadow[4 * W + 4]  == 0x00ABCDEFu);
    assert(shadow[4 * W + 5]  == 0u);
    assert(shadow[4 * W + 11] == 0x00ABCDEFu);
    assert(shadow[4 * W + 12] == 0x00ABCDEFu);
    assert(shadow[4 * W + 13] == 0x00ABCDEFu);

    /* igfxnt4_detect_axis_rect: valid 4-pt CW */
    {
        int32_t minX = 0, minY = 0, maxX = 0, maxY = 0;
        const int32_t rect4[8] = {
            10 * 16, 20 * 16,
            50 * 16, 20 * 16,
            50 * 16, 60 * 16,
            10 * 16, 60 * 16
        };
        const int32_t rect5[10] = {
            50 * 16, 20 * 16,
            50 * 16, 60 * 16,
            10 * 16, 60 * 16,
            10 * 16, 20 * 16,
            50 * 16, 20 * 16
        };
        const int32_t diag[8] = {
            10 * 16, 20 * 16,
            50 * 16, 21 * 16,
            50 * 16, 60 * 16,
            10 * 16, 60 * 16
        };
        const int32_t frac[8] = {
            10 * 16 + 4, 20 * 16,
            50 * 16,     20 * 16,
            50 * 16,     60 * 16,
            10 * 16 + 4, 60 * 16
        };
        const int32_t tiny[8] = {
            10 * 16, 20 * 16,
            11 * 16, 20 * 16,
            11 * 16, 25 * 16,
            10 * 16, 25 * 16
        };
        assert(igfxnt4_detect_axis_rect(rect4, 4, &minX, &minY, &maxX, &maxY) == 1);
        assert(minX == 10 && minY == 20 && maxX == 50 && maxY == 60);
        assert(igfxnt4_detect_axis_rect(rect5, 5, &minX, &minY, &maxX, &maxY) == 1);
        assert(minX == 10 && minY == 20 && maxX == 50 && maxY == 60);
        assert(igfxnt4_detect_axis_rect(diag, 4, &minX, &minY, &maxX, &maxY) == 0);
        assert(igfxnt4_detect_axis_rect(frac, 4, &minX, &minY, &maxX, &maxY) == 0);
        assert(igfxnt4_detect_axis_rect(tiny, 4, &minX, &minY, &maxX, &maxY) == 0);
    }
}

static void test_bottomup_and_dual_glyph(void) {
    enum { W = 32, H = 16, STRIDE = W * 4 };
    uint32_t src[W * H];
    uint32_t shadow[W * H];
    uint32_t vram[W * H];
    IGFXNT4_RECT r = { 4, 2, 20, 10 };
    const uint8_t glyph[4 * 2] = {
        0x00, 0xA0,
        0xFF, 0x00,
        0x81, 0xC0,
        0x00, 0x00
    };
    int x, y;

    /* Bottom-up source: pvScan0 points at last row, srcDelta = -STRIDE */
    for (y = 0; y < H; y++) {
        for (x = 0; x < W; x++) {
            src[y * W + x] = (uint32_t)((y << 8) | x);
        }
    }
    memset(shadow, 0x11, sizeof(shadow));
    memset(vram, 0x22, sizeof(vram));
    {
        const uint8_t *srcBottom = (const uint8_t *)&src[(H - 1) * W];
        igfxnt4_copy32_dual((uint8_t *)shadow, STRIDE, (uint8_t *)vram, STRIDE,
                            srcBottom, -STRIDE, &r, 3, 1);
    }
    for (y = 0; y < H; y++) {
        for (x = 0; x < W; x++) {
            if (x >= 4 && x < 20 && y >= 2 && y < 10) {
                int sy = (H - 1) - (1 + (y - 2));
                int sx = 3 + (x - 4);
                uint32_t exp = src[sy * W + sx];
                assert(shadow[y * W + x] == exp);
                assert(vram[y * W + x] == exp);
            } else {
                assert(shadow[y * W + x] == 0x11111111u);
                assert(vram[y * W + x] == 0x22222222u);
            }
        }
    }

    /* igfxnt4_copy32_rect with negative srcDelta */
    memset(shadow, 0x33, sizeof(shadow));
    {
        const uint8_t *srcBottom = (const uint8_t *)&src[(H - 1) * W];
        igfxnt4_copy32_rect((uint8_t *)shadow, STRIDE, srcBottom, -STRIDE, &r, 2, 0);
    }
    assert(shadow[2 * W + 4] == src[(H - 1) * W + 2]);
    assert(shadow[9 * W + 19] == src[(H - 8) * W + 17]);

    /* igfxnt4_blit_glyph1bpp_dual32: only set bits written, bg untouched */
    memset(shadow, 0x44, sizeof(shadow));
    memset(vram, 0x55, sizeof(vram));
    assert(igfxnt4_blit_glyph1bpp_dual32((uint8_t *)shadow, STRIDE,
                                         (uint8_t *)vram, STRIDE,
                                         0, 0, 12, 5,
                                         -2, 1, 12, 4,
                                         glyph, 0x00FEFEFEu) == 1);
    for (y = 0; y < H; y++) {
        for (x = 0; x < W; x++) {
            int set = 0;
            if (x >= 0 && x < 10 && y >= 1 && y < 5) {
                int gx = x + 2;
                int gy = y - 1;
                uint8_t b = glyph[gy * 2 + (gx >> 3)];
                set = (b & (uint8_t)(0x80u >> (gx & 7))) != 0;
            }
            assert(shadow[y * W + x] == (set ? 0x00FEFEFEu : 0x44444444u));
            assert(vram[y * W + x] == (set ? 0x00FEFEFEu : 0x55555555u));
        }
    }
}

static void test_dirty_coalesce_rect(void) {
    IGFXNT4_RECT q[4];
    uint32_t cnt = 0u;
    IGFXNT4_RECT r;

    /* Empty / inverted rects ignored */
    r = (IGFXNT4_RECT){ 10, 10, 10, 20 };
    igfx_dirty_coalesce_rect(q, &cnt, 4u, 16, &r);
    assert(cnt == 0u);

    /* First rect inserted */
    r = (IGFXNT4_RECT){ 10, 20, 30, 40 };
    igfx_dirty_coalesce_rect(q, &cnt, 4u, 16, &r);
    assert(cnt == 1u);
    assert(q[0].left == 10 && q[0].top == 20 && q[0].right == 30 && q[0].bottom == 40);

    /* Nearby rect within mergePad=16 merges into q[0] */
    r = (IGFXNT4_RECT){ 46, 30, 60, 55 };
    igfx_dirty_coalesce_rect(q, &cnt, 4u, 16, &r);
    assert(cnt == 1u);
    assert(q[0].left == 10 && q[0].top == 20 && q[0].right == 60 && q[0].bottom == 55);

    /* Far-away rects append up to maxRects (4) */
    r = (IGFXNT4_RECT){ 100, 100, 120, 120 };
    igfx_dirty_coalesce_rect(q, &cnt, 4u, 16, &r);
    r = (IGFXNT4_RECT){ 200, 200, 220, 220 };
    igfx_dirty_coalesce_rect(q, &cnt, 4u, 16, &r);
    r = (IGFXNT4_RECT){ 300, 300, 320, 320 };
    igfx_dirty_coalesce_rect(q, &cnt, 4u, 16, &r);
    assert(cnt == 4u);

    /* 5th disjoint rect collapses entire queue into 1 union bounding box */
    r = (IGFXNT4_RECT){ 5, 400, 15, 450 };
    igfx_dirty_coalesce_rect(q, &cnt, 4u, 16, &r);
    assert(cnt == 1u);
    assert(q[0].left == 5 && q[0].top == 20 && q[0].right == 320 && q[0].bottom == 450);
}

int main(void) {
    test_norm_intersect_union();
    test_dirty_coalesce_rect();
    test_solid_fill_and_flush_span();
    test_overlapping_scroll_and_shift();
    test_complex_clip_isolation();
    test_dual_fill_and_copy();
    test_glyph_blit_and_axis_rect();
    test_bottomup_and_dual_glyph();
    printf("PASS: test_igfxnt4d_clip (norm/intersect/union, dirty-coalesce, fill, span, 4-dir overlap, complex clip, dual, glyph, rect, bottomup)\n");
    return 0;
}
