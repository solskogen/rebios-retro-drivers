/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_igfxgl_rast.c - Host unit tests for igfxgl_rast.c & 336-slot ICD ABI
 *
 * Verifies:
 *   - Canonical NT 4.0 OpenGL 1.1 336-slot dispatch table order & count
 *   - Matrix stack, frustum clipping (near/left/right planes)
 *   - Depth buffer occlusion (front green hides back red)
 *   - Wireframe GL_LINE rasterization (CrystalMark Retro WireFrame path)
 *   - 2D texture mapping + GL_ARB_multitexture 2-TMU modulation
 *   - Alpha blending (SRC_ALPHA, ONE_MINUS_SRC_ALPHA)
 *   - Bit-exact equality between 1-band and 4-band rasterization
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define __IGFXGL_HOST_TEST__ 1
#include "igfxgl_rast.h"
#include "igfxgl_math.h"

static void check_dispatch_table_slots(void) {
    enum {
#define GL_FUNC_X(off, name, ret, proto, stack) SLOT_##name = (off),
#include "igfxgl_funcs.inc"
#undef GL_FUNC_X
        SLOT_COUNT_SENTINEL = 336
    };
    assert(SLOT_NewList == 0);
    assert(SLOT_Begin == 7);
    assert(SLOT_End == 43);
    assert(SLOT_Clear == 203);
    assert(SLOT_Viewport == 305);
    assert(SLOT_ArrayElement == 306);
    assert(SLOT_BindTexture == 307);
    assert(SLOT_DrawElements == 311);
    assert(SLOT_PushClientAttrib == 335);
    assert(SLOT_COUNT_SENTINEL == 336);
}

static IGFXGL_TEX_OBJ g_tex[5];

static const IGFXGL_TEX_OBJ *mock_resolve_tex(void *user, uint32_t id) {
    (void)user;
    if (id == 0u || id >= 5u) return NULL;
    return &g_tex[id];
}

static void init_fb(IGFXGL_FB *fb, int32_t w, int32_t h) {
    memset(fb, 0, sizeof(*fb));
    fb->width = w;
    fb->height = h;
    fb->clipL = 0; fb->clipT = 0; fb->clipR = w; fb->clipB = h;
    fb->color = (uint32_t *)calloc((size_t)w * (size_t)h, sizeof(uint32_t));
    fb->depth = (uint32_t *)calloc((size_t)w * (size_t)h, sizeof(uint32_t));
    fb->stencil = (uint8_t *)calloc((size_t)w * (size_t)h, sizeof(uint8_t));
    assert(fb->color && fb->depth && fb->stencil);
    fb->useMmx = igfxgl_detect_mmx();
    fb->useSse2 = igfxgl_detect_sse2();
    fb->useSse41 = igfxgl_detect_sse41();
    fb->useAvx2 = igfxgl_detect_avx2();
}

static void free_fb(IGFXGL_FB *fb) {
    free(fb->color); free(fb->depth); free(fb->stencil);
    memset(fb, 0, sizeof(*fb));
}

static IGFXGL_VERT mk_v(float x, float y, float z, float r, float g, float b, float a, float u, float v) {
    IGFXGL_VERT vt;
    memset(&vt, 0, sizeof(vt));
    vt.pos[0] = x; vt.pos[1] = y; vt.pos[2] = z; vt.pos[3] = 1.0f;
    vt.normal[2] = 1.0f;
    vt.color[0] = r; vt.color[1] = g; vt.color[2] = b; vt.color[3] = a;
    vt.tex[0][0] = u; vt.tex[0][1] = v; vt.tex[0][3] = 1.0f;
    vt.tex[1][0] = u; vt.tex[1][1] = v; vt.tex[1][3] = 1.0f;
    return vt;
}

static void test_depth_occlusion_and_band_eq(void) {
    enum { W = 64, H = 64 };
    IGFXGL_PIPELINE p;
    IGFXGL_FB fb1, fb4;
    IGFXGL_VERT backTri[3], frontTri[3];

    igfxgl_pipeline_init(&p);
    p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
    p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
    p.shadeModel = IGFXGL_FLAT;
    p.clearColor[0] = 0.0f; p.clearColor[1] = 0.0f; p.clearColor[2] = 0.0f; p.clearColor[3] = 1.0f;
    p.clearDepth = 1.0f;

    init_fb(&fb1, W, H);
    init_fb(&fb4, W, H);
    igfxgl_pipeline_clear_fb(&p, &fb1, 0x4100u);
    igfxgl_pipeline_clear_fb(&p, &fb4, 0x4100u);

    /* Back red triangle at z = +0.5 (farther) */
    backTri[0] = mk_v(-0.8f, -0.8f, 0.5f, 1, 0, 0, 1, 0, 0);
    backTri[1] = mk_v( 0.8f, -0.8f, 0.5f, 1, 0, 0, 1, 1, 0);
    backTri[2] = mk_v( 0.0f,  0.8f, 0.5f, 1, 0, 0, 1, 0.5f, 1);
    /* Front green triangle at z = -0.5 (nearer) */
    frontTri[0] = mk_v(-0.5f, -0.5f, -0.5f, 0, 1, 0, 1, 0, 0);
    frontTri[1] = mk_v( 0.5f, -0.5f, -0.5f, 0, 1, 0, 1, 1, 0);
    frontTri[2] = mk_v( 0.0f,  0.5f, -0.5f, 0, 1, 0, 1, 0.5f, 1);

    igfxgl_pipeline_submit_prim(&p, &fb1, IGFXGL_TRIANGLES, frontTri, 3);
    igfxgl_pipeline_submit_prim(&p, &fb1, IGFXGL_TRIANGLES, backTri, 3);
    assert(p.primCount == 2u);

    igfxgl_raster_batch(&p, &fb1, 1);
    igfxgl_raster_batch(&p, &fb4, 4);

    /* Bit-exact equality between 1-band and 4-band rendering */
    assert(memcmp(fb1.color, fb4.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    assert(memcmp(fb1.depth, fb4.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);

    /* Center pixel must be green (front occludes back) */
    assert(fb1.color[(H / 2) * W + (W / 2)] == 0xFF00FF00u);
    /* Lower corner pixel of outer red tri must be red */
    assert(fb1.color[(H - 12) * W + 16] == 0xFFFF0000u);

    free_fb(&fb1);
    free_fb(&fb4);
    igfxgl_pipeline_free(&p);
}

static void test_wireframe_and_clipping(void) {
    enum { W = 64, H = 64 };
    IGFXGL_PIPELINE p;
    IGFXGL_FB fb;
    IGFXGL_VERT tri[3];
    int i, lit = 0;

    igfxgl_pipeline_init(&p);
    p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
    p.polyModeFront = IGFXGL_LINE;
    p.polyModeBack = IGFXGL_LINE;
    p.shadeModel = IGFXGL_FLAT;

    init_fb(&fb, W, H);
    igfxgl_pipeline_clear_fb(&p, &fb, 0x4100u);

    /* Partially outside left & right frustum planes -> forces clipper */
    tri[0] = mk_v(-1.5f, -0.5f, 0.0f, 1, 1, 1, 1, 0, 0);
    tri[1] = mk_v( 1.5f, -0.5f, 0.0f, 1, 1, 1, 1, 1, 0);
    tri[2] = mk_v( 0.0f,  0.6f, 0.0f, 1, 1, 1, 1, 0.5f, 1);
    igfxgl_pipeline_submit_prim(&p, &fb, IGFXGL_TRIANGLES, tri, 3);
    assert(p.primCount > 0u);
    igfxgl_raster_batch(&p, &fb, 4);

    for (i = 0; i < W * H; i++) {
        if ((fb.color[i] & 0x00FFFFFFu) == 0x00FFFFFFu) lit++;
    }
    assert(lit > 40);
    /* Interior should remain empty (wireframe only) */
    assert((fb.color[(H / 2 + 4) * W + (W / 2)] & 0x00FFFFFFu) == 0u);

    free_fb(&fb);
    igfxgl_pipeline_free(&p);
}

static void test_multitexture_and_blend(void) {
    enum { W = 32, H = 32 };
    uint32_t tex0Px[4] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
    uint32_t tex1Px[4] = { 0xFF804020u, 0xFF804020u, 0xFF804020u, 0xFF804020u };
    IGFXGL_PIPELINE p;
    IGFXGL_FB fb;
    IGFXGL_VERT quad[4];
    uint32_t px;

    memset(g_tex, 0, sizeof(g_tex));
    g_tex[1].id = 1; g_tex[1].inUse = 1;
    g_tex[1].levels[0].pixels = tex0Px;
    g_tex[1].levels[0].width = 2; g_tex[1].levels[0].height = 2;
    g_tex[1].levels[0].wMask = 1; g_tex[1].levels[0].hMask = 1;
    g_tex[1].levels[0].wShift = 1;
    g_tex[1].levels[0].isPow2 = 1;
    g_tex[1].minFilter = IGFXGL_NEAREST; g_tex[1].magFilter = IGFXGL_NEAREST;
    g_tex[1].wrapS = IGFXGL_REPEAT; g_tex[1].wrapT = IGFXGL_REPEAT;

    g_tex[2] = g_tex[1];
    g_tex[2].id = 2;
    g_tex[2].levels[0].pixels = tex1Px;

    igfxgl_pipeline_init(&p);
    p.useSse2 = 0; /* also exercise scalar path explicitly */
    p.resolve_tex = mock_resolve_tex;
    p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
    p.texEnable2D[0] = 1; p.boundTex[0] = 1; p.texEnvMode[0] = IGFXGL_MODULATE;
    p.texEnable2D[1] = 1; p.boundTex[1] = 2; p.texEnvMode[1] = IGFXGL_MODULATE;

    init_fb(&fb, W, H);
    fb.useSse2 = 0;
    p.clearColor[0] = p.clearColor[1] = p.clearColor[2] = 0.0f; p.clearColor[3] = 1.0f;
    igfxgl_pipeline_clear_fb(&p, &fb, 0x4100u);

    quad[0] = mk_v(-1, -1, 0, 1, 1, 1, 1, 0, 0);
    quad[1] = mk_v( 1, -1, 0, 1, 1, 1, 1, 1, 0);
    quad[2] = mk_v( 1,  1, 0, 1, 1, 1, 1, 1, 1);
    quad[3] = mk_v(-1,  1, 0, 1, 1, 1, 1, 0, 1);
    igfxgl_pipeline_submit_prim(&p, &fb, IGFXGL_QUADS, quad, 4);
    igfxgl_raster_batch(&p, &fb, 1);

    px = fb.color[(H / 2) * W + (W / 2)];
    assert(px == 0xFF804020u);

    /* Now alpha-blend a 50% white quad over it */
    igfxgl_pipeline_reset_batch(&p);
    p.texEnable2D[0] = 0; p.texEnable2D[1] = 0;
    p.blendEnable = 1;
    p.blendSrc = IGFXGL_SRC_ALPHA;
    p.blendDst = IGFXGL_ONE_MINUS_SRC_ALPHA;
    p.stateDirty = 1;
    quad[0] = mk_v(-1, -1, 0, 1, 1, 1, 0.5f, 0, 0);
    quad[1] = mk_v( 1, -1, 0, 1, 1, 1, 0.5f, 1, 0);
    quad[2] = mk_v( 1,  1, 0, 1, 1, 1, 0.5f, 1, 1);
    quad[3] = mk_v(-1,  1, 0, 1, 1, 1, 0.5f, 0, 1);
    igfxgl_pipeline_submit_prim(&p, &fb, IGFXGL_QUADS, quad, 4);
    igfxgl_raster_batch(&p, &fb, 1);

    px = fb.color[(H / 2) * W + (W / 2)];
    {
        int r = (int)((px >> 16) & 0xFFu);
        int g = (int)((px >>  8) & 0xFFu);
        int b = (int)( px        & 0xFFu);
        assert(r >= 188 && r <= 195); /* ~0.5*255 + 0.5*128 = 191 */
        assert(g >= 156 && g <= 163); /* ~0.5*255 + 0.5*64  = 159 */
        assert(b >= 140 && b <= 147); /* ~0.5*255 + 0.5*32  = 143 */
    }

    free_fb(&fb);
    igfxgl_pipeline_free(&p);
}

static int g_flushCount = 0;
static IGFXGL_FB *g_flushFb = NULL;
static IGFXGL_PIPELINE *g_flushPipe = NULL;

static void test_auto_flush_cb(void *user) {
    (void)user;
    g_flushCount++;
    igfxgl_raster_batch(g_flushPipe, g_flushFb, 4);
    igfxgl_pipeline_reset_batch(g_flushPipe);
}

static void test_nt4_scalar_band_eq_all_paths(void) {
    enum { W = 64, H = 64 };
    uint32_t texPx[4] = { 0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu, 0xFFFFFFFFu };
    IGFXGL_PIPELINE p;
    IGFXGL_FB fb1, fb4;
    IGFXGL_VERT tri[3], quad[4];
    int i, lit = 0;

    memset(g_tex, 0, sizeof(g_tex));
    g_tex[1].id = 1; g_tex[1].inUse = 1;
    g_tex[1].levels[0].pixels = texPx;
    g_tex[1].levels[0].width = 2; g_tex[1].levels[0].height = 2;
    g_tex[1].levels[0].wMask = 1; g_tex[1].levels[0].hMask = 1;
    g_tex[1].levels[0].wShift = 1;
    g_tex[1].levels[0].isPow2 = 1;
    g_tex[1].minFilter = IGFXGL_NEAREST;
    g_tex[1].magFilter = IGFXGL_NEAREST;
    g_tex[1].wrapS = IGFXGL_REPEAT;
    g_tex[1].wrapT = IGFXGL_REPEAT;

    /* 1. Flat Z-buffered triangle (scalar NT4 path, 1v4 band bit-exact) */
    igfxgl_pipeline_init(&p);
    p.useSse2 = 0;
    p.resolve_tex = mock_resolve_tex;
    p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
    p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
    p.shadeModel = IGFXGL_FLAT;
    p.clearColor[3] = 1.0f; p.clearDepth = 1.0f;

    init_fb(&fb1, W, H); fb1.useSse2 = 0;
    init_fb(&fb4, W, H); fb4.useSse2 = 0;
    igfxgl_pipeline_clear_fb(&p, &fb1, 0x4100u);
    igfxgl_pipeline_clear_fb(&p, &fb4, 0x4100u);

    tri[0] = mk_v(-0.8f, -0.7f, 0.2f, 1, 0, 0, 1, 0, 0);
    tri[1] = mk_v( 0.8f, -0.6f, 0.0f, 0, 1, 0, 1, 1, 0);
    tri[2] = mk_v( 0.1f,  0.9f, -0.2f, 0, 0, 1, 1, 0.5f, 1);
    igfxgl_pipeline_submit_prim(&p, &fb1, IGFXGL_TRIANGLES, tri, 3);
    igfxgl_raster_batch(&p, &fb1, 1);
    igfxgl_raster_batch(&p, &fb4, 4);
    assert(memcmp(fb1.color, fb4.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    assert(memcmp(fb1.depth, fb4.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);

    /* 2. Smooth Gouraud Z-buffered triangle (scalar NT4 path, 1v4 band bit-exact) */
    igfxgl_pipeline_reset_batch(&p);
    p.shadeModel = IGFXGL_SMOOTH;
    p.stateDirty = 1;
    igfxgl_pipeline_clear_fb(&p, &fb1, 0x4100u);
    igfxgl_pipeline_clear_fb(&p, &fb4, 0x4100u);
    igfxgl_pipeline_submit_prim(&p, &fb1, IGFXGL_TRIANGLES, tri, 3);
    igfxgl_raster_batch(&p, &fb1, 1);
    igfxgl_raster_batch(&p, &fb4, 4);
    assert(memcmp(fb1.color, fb4.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    assert(memcmp(fb1.depth, fb4.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    assert((fb1.color[(H / 2) * W + (W / 2)] & 0x00FFFFFFu) != 0u);

    /* 3. 1-TMU pow2 REPEAT textured (NEAREST + MODULATE, then LINEAR + REPLACE) */
    quad[0] = mk_v(-0.9f, -0.9f, 0.1f, 1.0f, 1.0f, 1.0f, 1.0f, 0.0f, 0.0f);
    quad[1] = mk_v( 0.9f, -0.9f, 0.1f, 0.8f, 0.9f, 1.0f, 1.0f, 2.0f, 0.0f);
    quad[2] = mk_v( 0.9f,  0.9f, 0.1f, 0.6f, 0.7f, 0.8f, 1.0f, 2.0f, 2.0f);
    quad[3] = mk_v(-0.9f,  0.9f, 0.1f, 1.0f, 0.5f, 0.5f, 1.0f, 0.0f, 2.0f);

    igfxgl_pipeline_reset_batch(&p);
    p.texEnable2D[0] = 1; p.boundTex[0] = 1; p.texEnvMode[0] = IGFXGL_MODULATE;
    p.stateDirty = 1;
    igfxgl_pipeline_clear_fb(&p, &fb1, 0x4100u);
    igfxgl_pipeline_clear_fb(&p, &fb4, 0x4100u);
    igfxgl_pipeline_submit_prim(&p, &fb1, IGFXGL_QUADS, quad, 4);
    igfxgl_raster_batch(&p, &fb1, 1);
    igfxgl_raster_batch(&p, &fb4, 4);
    assert(memcmp(fb1.color, fb4.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    assert(memcmp(fb1.depth, fb4.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);

    /* Switch to bilinear + REPLACE */
    igfxgl_pipeline_reset_batch(&p);
    g_tex[1].minFilter = IGFXGL_LINEAR;
    g_tex[1].magFilter = IGFXGL_LINEAR;
    p.texEnvMode[0] = IGFXGL_REPLACE;
    p.stateDirty = 1;
    igfxgl_pipeline_clear_fb(&p, &fb1, 0x4100u);
    igfxgl_pipeline_clear_fb(&p, &fb4, 0x4100u);
    igfxgl_pipeline_submit_prim(&p, &fb1, IGFXGL_QUADS, quad, 4);
    igfxgl_raster_batch(&p, &fb1, 1);
    igfxgl_raster_batch(&p, &fb4, 4);
    assert(memcmp(fb1.color, fb4.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    assert(memcmp(fb1.depth, fb4.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    assert((fb1.color[(H / 2) * W + (W / 2)] & 0x00FFFFFFu) != 0u);

    /* 4. Band-clipped WireFrame lines (flat + smooth, 1v4 band bit-exact) */
    igfxgl_pipeline_reset_batch(&p);
    p.texEnable2D[0] = 0;
    p.polyModeFront = IGFXGL_LINE;
    p.polyModeBack = IGFXGL_LINE;
    p.shadeModel = IGFXGL_FLAT;
    p.stateDirty = 1;
    igfxgl_pipeline_clear_fb(&p, &fb1, 0x4100u);
    igfxgl_pipeline_clear_fb(&p, &fb4, 0x4100u);
    {
        IGFXGL_VERT lines[6];
        lines[0] = mk_v(-0.9f, -0.9f, -0.5f, 1, 1, 1, 1, 0, 0);
        lines[1] = mk_v( 0.9f,  0.9f,  0.5f, 1, 1, 1, 1, 0, 0);
        lines[2] = mk_v(-0.8f,  0.8f,  0.0f, 0, 1, 1, 1, 0, 0);
        lines[3] = mk_v( 0.8f, -0.8f,  0.0f, 0, 1, 1, 1, 0, 0);
        lines[4] = mk_v(-0.9f,  0.0f,  0.2f, 1, 1, 0, 1, 0, 0);
        lines[5] = mk_v( 0.9f,  0.0f, -0.2f, 1, 1, 0, 1, 0, 0);
        igfxgl_pipeline_submit_prim(&p, &fb1, IGFXGL_LINES, lines, 6);
    }
    igfxgl_raster_batch(&p, &fb1, 1);
    igfxgl_raster_batch(&p, &fb4, 4);
    assert(memcmp(fb1.color, fb4.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    assert(memcmp(fb1.depth, fb4.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    for (i = 0; i < W * H; i++) {
        if ((fb1.color[i] & 0x00FFFFFFu) != 0u) lit++;
    }
    assert(lit > 100);

    free_fb(&fb1);
    free_fb(&fb4);
    igfxgl_pipeline_free(&p);
}

static void test_auto_flush_large_batch(void) {
    enum { W = 32, H = 32 };
    IGFXGL_PIPELINE p;
    IGFXGL_FB fb;
    IGFXGL_VERT tri[3];
    int i;

    igfxgl_pipeline_init(&p);
    p.useSse2 = 0;
    p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
    p.shadeModel = IGFXGL_FLAT;
    init_fb(&fb, W, H);
    fb.useSse2 = 0;
    igfxgl_pipeline_clear_fb(&p, &fb, 0x4100u);

    g_flushCount = 0;
    g_flushFb = &fb;
    g_flushPipe = &p;
    p.flush_cb = test_auto_flush_cb;
    p.flushUser = NULL;

    tri[0] = mk_v(-0.5f, -0.5f, 0, 0, 1, 0, 1, 0, 0);
    tri[1] = mk_v( 0.5f, -0.5f, 0, 0, 1, 0, 1, 1, 0);
    tri[2] = mk_v( 0.0f,  0.5f, 0, 0, 1, 0, 1, 0.5f, 1);

    for (i = 0; i < (int)(IGFXGL_AUTO_FLUSH_PRIMS + 616u); i++) {
        igfxgl_pipeline_submit_prim(&p, &fb, IGFXGL_TRIANGLES, tri, 3);
    }
    igfxgl_raster_batch(&p, &fb, 4);
    assert(g_flushCount >= 1);
    assert(fb.color[(H / 2) * W + (W / 2)] == 0xFF00FF00u);

    free_fb(&fb);
    igfxgl_pipeline_free(&p);
}

static void test_direct_vs_batched_bit_exact(void) {
    enum { W = 64, H = 64 };
    uint32_t texPx[4] = { 0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu, 0xFFFFFFFFu };
    IGFXGL_PIPELINE pd, pb;
    IGFXGL_FB fbD, fbB1, fbB4;
    IGFXGL_VERT tris[9], quad[4], lines[6];

    memset(g_tex, 0, sizeof(g_tex));
    g_tex[1].id = 1; g_tex[1].inUse = 1;
    g_tex[1].levels[0].pixels = texPx;
    g_tex[1].levels[0].width = 2; g_tex[1].levels[0].height = 2;
    g_tex[1].levels[0].wMask = 1; g_tex[1].levels[0].hMask = 1;
    g_tex[1].levels[0].wShift = 1;
    g_tex[1].levels[0].isPow2 = 1;
    g_tex[1].minFilter = IGFXGL_NEAREST;
    g_tex[1].magFilter = IGFXGL_NEAREST;
    g_tex[1].wrapS = IGFXGL_REPEAT;
    g_tex[1].wrapT = IGFXGL_REPEAT;

    init_fb(&fbD, W, H);  fbD.useSse2 = 0;
    init_fb(&fbB1, W, H); fbB1.useSse2 = 0;
    init_fb(&fbB4, W, H); fbB4.useSse2 = 0;

    igfxgl_pipeline_init(&pd);
    igfxgl_pipeline_init(&pb);
    pd.useSse2 = 0; pd.resolve_tex = mock_resolve_tex; pd.directFb = &fbD;
    pb.useSse2 = 0; pb.resolve_tex = mock_resolve_tex; pb.directFb = NULL;
    pd.vpX = pb.vpX = 0; pd.vpY = pb.vpY = 0;
    pd.vpW = pb.vpW = W; pd.vpH = pb.vpH = H;
    pd.depthTest = pb.depthTest = 1;
    pd.depthMask = pb.depthMask = 1;
    pd.depthFunc = pb.depthFunc = IGFXGL_LESS;
    pd.cullFace = pb.cullFace = 1;
    pd.cullFaceMode = pb.cullFaceMode = IGFXGL_BACK;
    pd.frontFace = pb.frontFace = IGFXGL_CCW;
    pd.lightingEnable = pb.lightingEnable = 1;
    pd.lights[0].enabled = pb.lights[0].enabled = 1;
    pd.clearColor[3] = pb.clearColor[3] = 1.0f;
    pd.clearDepth = pb.clearDepth = 1.0f;

    igfxgl_pipeline_clear_fb(&pd, &fbD, 0x4100u);
    igfxgl_pipeline_clear_fb(&pb, &fbB1, 0x4100u);
    igfxgl_pipeline_clear_fb(&pb, &fbB4, 0x4100u);

    /* Mix: front-facing, back-facing (culled before lighting!), and clipped */
    tris[0] = mk_v(-0.6f, -0.5f,  0.1f, 1, 0, 0, 1, 0, 0);
    tris[1] = mk_v( 0.6f, -0.5f,  0.1f, 0, 1, 0, 1, 1, 0);
    tris[2] = mk_v( 0.0f,  0.6f, -0.1f, 0, 0, 1, 1, 0.5f, 1);
    /* Back-facing CW triangle (should be culled) */
    tris[3] = mk_v(-0.4f, -0.4f, -0.5f, 1, 1, 0, 1, 0, 0);
    tris[4] = mk_v( 0.0f,  0.4f, -0.5f, 1, 1, 0, 1, 0.5f, 1);
    tris[5] = mk_v( 0.4f, -0.4f, -0.5f, 1, 1, 0, 1, 1, 0);
    /* Partially outside left plane (forces clip fallback) */
    tris[6] = mk_v(-1.3f, -0.3f,  0.2f, 0, 1, 1, 1, 0, 0);
    tris[7] = mk_v( 0.2f, -0.3f,  0.2f, 1, 0, 1, 1, 1, 0);
    tris[8] = mk_v(-0.5f,  0.7f,  0.0f, 1, 1, 1, 1, 0.5f, 1);

    igfxgl_pipeline_submit_prim(&pd, &fbD, IGFXGL_TRIANGLES, tris, 9);
    igfxgl_pipeline_submit_prim(&pb, &fbB1, IGFXGL_TRIANGLES, tris, 9);
    assert(pd.statDirectPrims > 0u);
    assert(pd.statTrisCulled == pb.statTrisCulled);

    /* Switch to textured quad (NEAREST + MODULATE) */
    pd.lightingEnable = pb.lightingEnable = 0;
    pd.texEnable2D[0] = pb.texEnable2D[0] = 1;
    pd.boundTex[0] = pb.boundTex[0] = 1;
    pd.texEnvMode[0] = pb.texEnvMode[0] = IGFXGL_MODULATE;
    pd.stateDirty = pb.stateDirty = 1;
    quad[0] = mk_v(-0.5f, -0.5f, 0.3f, 1, 1, 1, 1, 0, 0);
    quad[1] = mk_v( 0.5f, -0.5f, 0.3f, 1, 1, 1, 1, 2, 0);
    quad[2] = mk_v( 0.5f,  0.5f, 0.3f, 1, 1, 1, 1, 2, 2);
    quad[3] = mk_v(-0.5f,  0.5f, 0.3f, 1, 1, 1, 1, 0, 2);
    igfxgl_pipeline_submit_prim(&pd, &fbD, IGFXGL_QUADS, quad, 4);
    igfxgl_pipeline_submit_prim(&pb, &fbB1, IGFXGL_QUADS, quad, 4);

    /* Switch to lit shared-vertex TRIANGLE_STRIP with specular shininess */
    pd.lightingEnable = pb.lightingEnable = 1;
    pd.matFront.specular[0] = pd.matFront.specular[1] = pd.matFront.specular[2] = 1.0f;
    pd.matFront.shininess = 32.0f;
    pb.matFront = pd.matFront;
    pd.cullFace = pb.cullFace = 0;
    pd.stateDirty = pb.stateDirty = 1;
    {
        IGFXGL_VERT strip[4];
        strip[0] = mk_v(-0.8f, -0.8f, -0.1f, 0.8f, 0.2f, 0.2f, 1, 0, 0);
        strip[1] = mk_v(-0.2f, -0.8f, -0.1f, 0.2f, 0.8f, 0.2f, 1, 1, 0);
        strip[2] = mk_v(-0.7f, -0.1f, -0.2f, 0.2f, 0.2f, 0.9f, 1, 0, 1);
        strip[3] = mk_v(-0.1f, -0.1f, -0.2f, 0.9f, 0.9f, 0.2f, 1, 1, 1);
        igfxgl_pipeline_submit_prim(&pd, &fbD, IGFXGL_TRIANGLE_STRIP, strip, 4);
        igfxgl_pipeline_submit_prim(&pb, &fbB1, IGFXGL_TRIANGLE_STRIP, strip, 4);
    }

    /* Switch to wireframe triangles (IGFXGL_PRIM_WIRE_TRI) + lines (flat + smooth) */
    pd.lightingEnable = pb.lightingEnable = 0;
    pd.texEnable2D[0] = pb.texEnable2D[0] = 0;
    pd.polyModeFront = pd.polyModeBack = IGFXGL_LINE;
    pb.polyModeFront = pb.polyModeBack = IGFXGL_LINE;
    pd.stateDirty = pb.stateDirty = 1;
    igfxgl_pipeline_submit_prim(&pd, &fbD, IGFXGL_TRIANGLES, tris, 6);
    igfxgl_pipeline_submit_prim(&pb, &fbB1, IGFXGL_TRIANGLES, tris, 6);
    lines[0] = mk_v(-0.9f, -0.8f, -0.2f, 1, 1, 1, 1, 0, 0);
    lines[1] = mk_v( 0.9f,  0.8f,  0.2f, 1, 1, 1, 1, 0, 0);
    lines[2] = mk_v(-0.8f,  0.7f, -0.3f, 1, 0, 0, 1, 0, 0);
    lines[3] = mk_v( 0.8f, -0.7f,  0.3f, 0, 0, 1, 1, 0, 0);
    lines[4] = mk_v(-0.9f,  0.1f,  0.0f, 0, 1, 0, 1, 0, 0);
    lines[5] = mk_v( 0.9f,  0.1f,  0.0f, 0, 1, 0, 1, 0, 0);
    igfxgl_pipeline_submit_prim(&pd, &fbD, IGFXGL_LINES, lines, 6);
    igfxgl_pipeline_submit_prim(&pb, &fbB1, IGFXGL_LINES, lines, 6);

    igfxgl_raster_batch(&pb, &fbB1, 1);
    igfxgl_raster_batch(&pb, &fbB4, 4);

    assert(memcmp(fbD.color, fbB1.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    assert(memcmp(fbD.depth, fbB1.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    assert(memcmp(fbD.color, fbB4.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    assert(memcmp(fbD.depth, fbB4.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);

    free_fb(&fbD);
    free_fb(&fbB1);
    free_fb(&fbB4);
    igfxgl_pipeline_free(&pd);
    igfxgl_pipeline_free(&pb);
}

static void test_fast_rsqrtf_accuracy(void) {
    static const float xs[] = {
        1e-5f, 1e-4f, 1e-3f, 0.01f, 0.25f, 0.5f, 1.0f, 2.0f,
        3.1415926f, 16.0f, 123.456f, 1000.0f, 1e4f, 1e5f
    };
    size_t i;
    assert(gl_fast_rsqrtf(0.0f) == 0.0f);
    assert(gl_fast_rsqrtf(-1.0f) == 0.0f);
    for (i = 0; i < sizeof(xs) / sizeof(xs[0]); i++) {
        float x = xs[i];
        float ref = 1.0f / gl_sqrtf(x);
        float got = gl_fast_rsqrtf(x);
        float rel = gl_fabsf(got - ref) / ref;
        assert(rel < 5e-6f);
    }
}

static void test_binned_vs_unbinned_bit_exact(void) {
    enum { W = 192, H = 192 };
    IGFXGL_PIPELINE p;
    IGFXGL_FB fbUn, fbB64, fbB32;
    IGFXGL_VERT tris[6], lines[8], strip[5], loop[4];
    int32_t s, y0, y1;

    init_fb(&fbUn, W, H);  fbUn.useSse2 = 0;
    init_fb(&fbB64, W, H); fbB64.useSse2 = 0;
    init_fb(&fbB32, W, H); fbB32.useSse2 = 0;

    igfxgl_pipeline_init(&p);
    p.useSse2 = 0;
    p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
    p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
    p.clearColor[3] = 1.0f; p.clearDepth = 1.0f;

    igfxgl_pipeline_clear_fb(&p, &fbUn, 0x4100u);
    igfxgl_pipeline_clear_fb(&p, &fbB64, 0x4100u);
    igfxgl_pipeline_clear_fb(&p, &fbB32, 0x4100u);

    /* 1. Lit specular filled triangles */
    p.lightingEnable = 1;
    p.lights[0].enabled = 1;
    p.matFront.specular[0] = p.matFront.specular[1] = p.matFront.specular[2] = 1.0f;
    p.matFront.shininess = 16.0f;
    p.stateDirty = 1;
    tris[0] = mk_v(-0.8f, -0.7f,  0.2f, 1, 0, 0, 1, 0, 0);
    tris[1] = mk_v( 0.7f, -0.6f,  0.0f, 0, 1, 0, 1, 1, 0);
    tris[2] = mk_v( 0.0f,  0.8f, -0.2f, 0, 0, 1, 1, 0.5f, 1);
    tris[3] = mk_v(-0.5f,  0.5f, -0.3f, 1, 1, 0, 1, 0, 0);
    tris[4] = mk_v( 0.6f,  0.6f,  0.1f, 0, 1, 1, 1, 1, 0);
    tris[5] = mk_v( 0.1f, -0.9f, -0.1f, 1, 0, 1, 1, 0.5f, 1);
    igfxgl_pipeline_submit_prim(&p, &fbUn, IGFXGL_TRIANGLES, tris, 6);

    /* 2. WIRE_TRI wireframe triangles */
    p.lightingEnable = 0;
    p.polyModeFront = p.polyModeBack = IGFXGL_LINE;
    p.stateDirty = 1;
    igfxgl_pipeline_submit_prim(&p, &fbUn, IGFXGL_TRIANGLES, tris, 6);

    /* 3. GL_LINES: flat, smooth, steep, shallow, horizontal, viewport-clipped */
    lines[0] = mk_v(-0.95f, -0.9f, -0.4f, 1, 1, 1, 1, 0, 0);
    lines[1] = mk_v( 0.95f,  0.85f, 0.4f, 1, 1, 1, 1, 0, 0);
    lines[2] = mk_v(-0.2f,  0.95f, -0.2f, 1, 0, 0, 1, 0, 0);
    lines[3] = mk_v( 0.1f, -0.95f,  0.2f, 0, 0, 1, 1, 0, 0);
    lines[4] = mk_v(-0.9f,  0.0f,  0.0f, 0, 1, 0, 1, 0, 0);
    lines[5] = mk_v( 0.9f,  0.0f,  0.0f, 0, 1, 0, 1, 0, 0);
    lines[6] = mk_v(-1.4f,  0.4f,  0.1f, 1, 1, 0, 1, 0, 0);
    lines[7] = mk_v( 1.4f, -0.4f, -0.1f, 0, 1, 1, 1, 0, 0);
    igfxgl_pipeline_submit_prim(&p, &fbUn, IGFXGL_LINES, lines, 8);

    /* 4. GL_LINE_STRIP and GL_LINE_LOOP */
    strip[0] = mk_v(-0.8f, -0.8f, -0.1f, 1, 0.5f, 0, 1, 0, 0);
    strip[1] = mk_v( 0.8f, -0.7f,  0.1f, 0, 1, 0.5f, 1, 0, 0);
    strip[2] = mk_v( 0.7f,  0.7f, -0.2f, 0.5f, 0, 1, 1, 0, 0);
    strip[3] = mk_v(-0.7f,  0.8f,  0.2f, 1, 1, 1, 1, 0, 0);
    strip[4] = mk_v( 0.0f,  0.0f, -0.5f, 1, 0, 0, 1, 0, 0);
    igfxgl_pipeline_submit_prim(&p, &fbUn, IGFXGL_LINE_STRIP, strip, 5);

    loop[0] = mk_v(-0.6f, -0.2f, -0.3f, 0.9f, 0.9f, 0.2f, 1, 0, 0);
    loop[1] = mk_v( 0.0f, -0.6f, -0.3f, 0.2f, 0.9f, 0.9f, 1, 0, 0);
    loop[2] = mk_v( 0.6f,  0.2f, -0.3f, 0.9f, 0.2f, 0.9f, 1, 0, 0);
    loop[3] = mk_v( 0.0f,  0.6f, -0.3f, 0.9f, 0.9f, 0.9f, 1, 0, 0);
    igfxgl_pipeline_submit_prim(&p, &fbUn, IGFXGL_LINE_LOOP, loop, 4);

    /* 5. Alpha-blended overlapping lines */
    p.blendEnable = 1;
    p.blendSrc = IGFXGL_SRC_ALPHA;
    p.blendDst = IGFXGL_ONE_MINUS_SRC_ALPHA;
    p.stateDirty = 1;
    lines[0].color[3] = 0.5f; lines[1].color[3] = 0.5f;
    lines[2].color[3] = 0.5f; lines[3].color[3] = 0.5f;
    igfxgl_pipeline_submit_prim(&p, &fbUn, IGFXGL_LINES, lines, 4);

    /* Unbinned 1-band reference */
    igfxgl_raster_batch(&p, &fbUn, 1);

    /* Binned stripH=64 */
    igfxgl_pipeline_build_bins(&p, 0, H, 64);
    assert(p.binValid == 1);
    for (s = 0; s < p.binNumStrips; s++) {
        y0 = p.binYStart + s * p.binStripH;
        y1 = y0 + p.binStripH;
        if (y1 > H) y1 = H;
        igfxgl_raster_batch_bin(&p, &fbB64, s, y0, y1);
    }

    /* Binned stripH=32 */
    igfxgl_pipeline_build_bins(&p, 0, H, 32);
    assert(p.binValid == 1);
    for (s = 0; s < p.binNumStrips; s++) {
        y0 = p.binYStart + s * p.binStripH;
        y1 = y0 + p.binStripH;
        if (y1 > H) y1 = H;
        igfxgl_raster_batch_bin(&p, &fbB32, s, y0, y1);
    }

    assert(memcmp(fbUn.color, fbB64.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    assert(memcmp(fbUn.depth, fbB64.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    assert(memcmp(fbUn.color, fbB32.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    assert(memcmp(fbUn.depth, fbB32.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);

    free_fb(&fbUn);
    free_fb(&fbB64);
    free_fb(&fbB32);
    igfxgl_pipeline_free(&p);
}

static void test_fog_blend_wire_bit_exact(void) {
    enum { W = 128, H = 128 };
    uint32_t texPx[4] = { 0x80FF0000u, 0x8000FF00u, 0x800000FFu, 0x80FFFFFFu };
    IGFXGL_PIPELINE p, pFull;
    IGFXGL_FB fb1, fb4, fbB64, fbB32, fbFull;
    IGFXGL_VERT tri3[3], lines[4], quad[4], loops[6];
    int32_t s, y0, y1;
    uint32_t px, stBefore;

    memset(g_tex, 0, sizeof(g_tex));
    g_tex[1].id = 1; g_tex[1].inUse = 1;
    g_tex[1].levels[0].pixels = texPx;
    g_tex[1].levels[0].width = 2; g_tex[1].levels[0].height = 2;
    g_tex[1].levels[0].wMask = 1; g_tex[1].levels[0].hMask = 1;
    g_tex[1].levels[0].wShift = 1;
    g_tex[1].levels[0].isPow2 = 1;
    g_tex[1].minFilter = IGFXGL_NEAREST;
    g_tex[1].magFilter = IGFXGL_NEAREST;
    g_tex[1].wrapS = IGFXGL_REPEAT;
    g_tex[1].wrapT = IGFXGL_REPEAT;

    init_fb(&fb1, W, H);    fb1.useSse2 = 0;
    init_fb(&fb4, W, H);    fb4.useSse2 = 0;
    init_fb(&fbB64, W, H);  fbB64.useSse2 = 0;
    init_fb(&fbB32, W, H);  fbB32.useSse2 = 0;
    init_fb(&fbFull, W, H); fbFull.useSse2 = 0;

    igfxgl_pipeline_init(&p);
    p.useSse2 = 0;
    p.resolve_tex = mock_resolve_tex;
    p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
    p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
    p.fogEnable = 1; p.fogMode = IGFXGL_LINEAR;
    p.fogStart = 0.0f; p.fogEnd = 2.0f;
    p.fogColor[0] = 0.0f; p.fogColor[1] = 0.0f; p.fogColor[2] = 1.0f; /* blue fog */
    p.clearColor[0] = 0.0f; p.clearColor[1] = 0.0f; p.clearColor[2] = 0.0f; p.clearColor[3] = 1.0f;
    p.clearDepth = 1.0f;
    /* Translate Z so eye[2] = -1.0 -> linear fog factor = 0.5 */
    p.mvStack[0][14] = -1.0f;
    p.mvpDirty = 1;

    igfxgl_pipeline_clear_fb(&p, &fb1, 0x4100u);
    igfxgl_pipeline_clear_fb(&p, &fb4, 0x4100u);
    igfxgl_pipeline_clear_fb(&p, &fbB64, 0x4100u);
    igfxgl_pipeline_clear_fb(&p, &fbB32, 0x4100u);
    igfxgl_pipeline_clear_fb(&p, &fbFull, 0x4100u);

    /* 1. Fogged GL_LINES + 3-vertex GL_LINE_LOOP + IGFXGL_LINE_LOOP3 */
    lines[0] = mk_v(-0.8f, -0.8f, 0.0f, 1, 0, 0, 1, 0, 0);
    lines[1] = mk_v( 0.8f,  0.8f, 0.0f, 1, 0, 0, 1, 0, 0);
    lines[2] = mk_v(-0.8f,  0.8f, 0.0f, 1, 1, 0, 1, 0, 0);
    lines[3] = mk_v( 0.8f, -0.8f, 0.0f, 0, 1, 1, 1, 0, 0);
    igfxgl_pipeline_submit_prim(&p, &fb1, IGFXGL_LINES, lines, 4);
    assert(p.needEyeZOnly == 1 && p.needEyePos == 0);

    /* State deduplication: setting stateDirty=1 with identical state must not allocate a new state */
    stBefore = p.stateCount;
    p.stateDirty = 1;
    tri3[0] = mk_v(-0.6f, -0.4f, 0.0f, 1, 0, 0, 1, 0, 0);
    tri3[1] = mk_v( 0.6f, -0.4f, 0.0f, 1, 0, 0, 1, 0, 0);
    tri3[2] = mk_v( 0.0f,  0.6f, 0.0f, 1, 0, 0, 1, 0, 0);
    igfxgl_pipeline_submit_prim(&p, &fb1, IGFXGL_LINE_LOOP, tri3, 3);
    assert(p.stateCount == stBefore);
    assert(p.statKindWireTri == 1u);

    loops[0] = mk_v(-0.5f, -0.5f, 0.1f, 0, 1, 0, 1, 0, 0);
    loops[1] = mk_v( 0.5f, -0.5f, 0.1f, 0, 1, 0, 1, 0, 0);
    loops[2] = mk_v( 0.0f,  0.5f, 0.1f, 0, 1, 0, 1, 0, 0);
    loops[3] = mk_v(-0.3f,  0.7f,  0.2f, 1, 1, 1, 1, 0, 0);
    loops[4] = mk_v( 0.3f,  0.7f,  0.2f, 1, 1, 1, 1, 0, 0);
    loops[5] = mk_v( 0.0f, -0.7f,  0.2f, 1, 1, 1, 1, 0, 0);
    igfxgl_pipeline_submit_prim(&p, &fb1, IGFXGL_LINE_LOOP3, loops, 6);
    assert(p.statKindWireTri == 3u);

    /* Verify needEyeZOnly produces bit-exact output vs full needEyePos */
    igfxgl_pipeline_init(&pFull);
    pFull.useSse2 = 0;
    pFull.resolve_tex = mock_resolve_tex;
    pFull.vpX = 0; pFull.vpY = 0; pFull.vpW = W; pFull.vpH = H;
    pFull.depthTest = 1; pFull.depthMask = 1; pFull.depthFunc = IGFXGL_LESS;
    pFull.fogEnable = 1; pFull.fogMode = IGFXGL_LINEAR;
    pFull.fogStart = 0.0f; pFull.fogEnd = 2.0f;
    pFull.fogColor[0] = 0.0f; pFull.fogColor[1] = 0.0f; pFull.fogColor[2] = 1.0f;
    pFull.mvStack[0][14] = -1.0f;
    pFull.mvpDirty = 1;
    pFull.useDirtyLights = 1;
    pFull.lightsDirty = 0;
    pFull.needEyePos = 1;
    pFull.needEyeZOnly = 0;
    igfxgl_pipeline_submit_prim(&pFull, &fbFull, IGFXGL_LINES, lines, 4);
    igfxgl_pipeline_submit_prim(&pFull, &fbFull, IGFXGL_LINE_LOOP, tri3, 3);
    igfxgl_pipeline_submit_prim(&pFull, &fbFull, IGFXGL_LINE_LOOP3, loops, 6);
    igfxgl_raster_batch(&p, &fb1, 1);
    igfxgl_raster_batch(&pFull, &fbFull, 1);
    assert(memcmp(fb1.color, fbFull.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    assert(memcmp(fb1.depth, fbFull.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    /* Center pixel from red diagonal line must be fogged toward blue (R~128, B~128) */
    px = fb1.color[(H / 2) * W + (W / 2)];
    assert(((px >> 16) & 0xFFu) > 100u && (px & 0xFFu) > 100u);
    igfxgl_pipeline_free(&pFull);

    /* 2. Fogged untextured triangles (Fast Path A/B) + fogged+blended 1-TMU pow2 REPEAT (Fast Path C) */
    igfxgl_pipeline_reset_batch(&p);
    igfxgl_pipeline_clear_fb(&p, &fb1, 0x4100u);
    igfxgl_pipeline_clear_fb(&p, &fb4, 0x4100u);
    igfxgl_pipeline_clear_fb(&p, &fbB64, 0x4100u);
    igfxgl_pipeline_clear_fb(&p, &fbB32, 0x4100u);

    /* Solid red untextured quad at eyeZ = -0.5 (inside [-1,1]) -> fogged toward blue */
    quad[0] = mk_v(-0.9f, -0.9f, 0.5f, 1, 0, 0, 1, 0, 0);
    quad[1] = mk_v( 0.9f, -0.9f, 0.5f, 1, 0, 0, 1, 1, 0);
    quad[2] = mk_v( 0.9f,  0.9f, 0.5f, 1, 0, 0, 1, 1, 1);
    quad[3] = mk_v(-0.9f,  0.9f, 0.5f, 1, 0, 0, 1, 0, 1);
    igfxgl_pipeline_submit_prim(&p, &fb1, IGFXGL_QUADS, quad, 4);

    /* Textured semi-transparent (alpha=0x80) fogged quad in front at eyeZ = -0.8 */
    p.texEnable2D[0] = 1; p.boundTex[0] = 1; p.texEnvMode[0] = IGFXGL_REPLACE;
    p.blendEnable = 1; p.blendSrc = IGFXGL_SRC_ALPHA; p.blendDst = IGFXGL_ONE_MINUS_SRC_ALPHA;
    p.stateDirty = 1;
    quad[0].pos[2] = 0.2f; quad[1].pos[2] = 0.2f;
    quad[2].pos[2] = 0.2f; quad[3].pos[2] = 0.2f;
    igfxgl_pipeline_submit_prim(&p, &fb1, IGFXGL_QUADS, quad, 4);
    assert(p.primCount == 4u);

    igfxgl_raster_batch(&p, &fb1, 1);
    igfxgl_raster_batch(&p, &fb4, 4);
    igfxgl_pipeline_build_bins(&p, 0, H, 64);
    for (s = 0; s < p.binNumStrips; s++) {
        y0 = p.binYStart + s * p.binStripH;
        y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
        igfxgl_raster_batch_bin(&p, &fbB64, s, y0, y1);
    }
    igfxgl_pipeline_build_bins(&p, 0, H, 32);
    for (s = 0; s < p.binNumStrips; s++) {
        y0 = p.binYStart + s * p.binStripH;
        y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
        igfxgl_raster_batch_bin(&p, &fbB32, s, y0, y1);
    }

    assert(memcmp(fb1.color, fb4.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    assert(memcmp(fb1.depth, fb4.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    assert(memcmp(fb1.color, fbB64.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    assert(memcmp(fb1.depth, fbB64.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    assert(memcmp(fb1.color, fbB32.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    assert(memcmp(fb1.depth, fbB32.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);

    /* Ensure fogged+blended center pixel contains both background red/blue and texel color */
    px = fb1.color[(H / 4) * W + (W / 4)];
    assert((px & 0xFFu) > 64u);
    assert(((px >> 16) & 0xFFu) > 32u);

    /* Verify fast-path telemetry counters */
    assert(p.statLineFast > 0u);
    assert(p.statLineSlow == 0u);
    assert(p.statTriFast > 0u);
    assert(p.statTriSlow == 0u);
    assert(p.statModeLine > 0u);
    assert(p.statModeLineLoop > 0u);

    /* 3. Verify dTest && !dWrite (depthMask=0) flat + smooth opaque lines leave depth untouched */
    igfxgl_pipeline_reset_batch(&p);
    p.texEnable2D[0] = 0; p.blendEnable = 0;
    p.depthTest = 1; p.depthMask = 0; p.depthFunc = IGFXGL_LESS;
    p.stateDirty = 1;
    igfxgl_pipeline_clear_fb(&p, &fb1, 0x4100u);
    igfxgl_pipeline_clear_fb(&p, &fbB64, 0x4100u);
    igfxgl_pipeline_clear_fb(&p, &fbB32, 0x4100u);
    memcpy(fbFull.depth, fb1.depth, (size_t)W * (size_t)H * sizeof(uint32_t));
    igfxgl_pipeline_submit_prim(&p, &fb1, IGFXGL_LINES, lines, 4);
    igfxgl_raster_batch(&p, &fb1, 1);
    igfxgl_pipeline_build_bins(&p, 0, H, 64);
    for (s = 0; s < p.binNumStrips; s++) {
        y0 = p.binYStart + s * p.binStripH;
        y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
        igfxgl_raster_batch_bin(&p, &fbB64, s, y0, y1);
    }
    igfxgl_pipeline_build_bins(&p, 0, H, 32);
    for (s = 0; s < p.binNumStrips; s++) {
        y0 = p.binYStart + s * p.binStripH;
        y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
        igfxgl_raster_batch_bin(&p, &fbB32, s, y0, y1);
    }
    assert(memcmp(fb1.color, fbB64.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    assert(memcmp(fb1.color, fbB32.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    assert(memcmp(fb1.depth, fbFull.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    assert(p.statLineSlow == 0u);

    /* 4. Extended Fast Path C: GL_CLAMP + SRC_ALPHA/ONE + GL_FOG + 1-TMU textured quad */
    igfxgl_pipeline_reset_batch(&p);
    g_tex[1].wrapS = IGFXGL_CLAMP;
    g_tex[1].wrapT = IGFXGL_CLAMP;
    p.texEnable2D[0] = 1; p.boundTex[0] = 1; p.texEnvMode[0] = IGFXGL_MODULATE;
    p.blendEnable = 1; p.blendSrc = IGFXGL_SRC_ALPHA; p.blendDst = IGFXGL_ONE;
    p.fogEnable = 1; p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
    p.stateDirty = 1;
    p.statTriSlow = 0u;
    igfxgl_pipeline_clear_fb(&p, &fb1, 0x4100u);
    igfxgl_pipeline_clear_fb(&p, &fb4, 0x4100u);
    igfxgl_pipeline_clear_fb(&p, &fbB64, 0x4100u);
    igfxgl_pipeline_clear_fb(&p, &fbB32, 0x4100u);
    quad[0] = mk_v(-0.85f, -0.85f, 0.25f, 1.0f, 0.8f, 0.6f, 0.8f, -0.2f, -0.2f);
    quad[1] = mk_v( 0.85f, -0.85f, 0.25f, 0.8f, 1.0f, 0.6f, 0.8f,  1.2f, -0.2f);
    quad[2] = mk_v( 0.85f,  0.85f, 0.25f, 0.6f, 0.8f, 1.0f, 0.8f,  1.2f,  1.2f);
    quad[3] = mk_v(-0.85f,  0.85f, 0.25f, 1.0f, 1.0f, 1.0f, 0.8f, -0.2f,  1.2f);
    igfxgl_pipeline_submit_prim(&p, &fb1, IGFXGL_QUADS, quad, 4);
    assert(p.statTriSlow == 0u);
    assert(p.statTriMissMask == 0u);
    igfxgl_raster_batch(&p, &fb1, 1);
    igfxgl_raster_batch(&p, &fb4, 4);
    igfxgl_pipeline_build_bins(&p, 0, H, 64);
    for (s = 0; s < p.binNumStrips; s++) {
        y0 = p.binYStart + s * p.binStripH;
        y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
        igfxgl_raster_batch_bin(&p, &fbB64, s, y0, y1);
    }
    igfxgl_pipeline_build_bins(&p, 0, H, 32);
    for (s = 0; s < p.binNumStrips; s++) {
        y0 = p.binYStart + s * p.binStripH;
        y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
        igfxgl_raster_batch_bin(&p, &fbB32, s, y0, y1);
    }
    assert(memcmp(fb1.color, fb4.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    assert(memcmp(fb1.depth, fb4.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    assert(memcmp(fb1.color, fbB64.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    assert(memcmp(fb1.depth, fbB64.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    assert(memcmp(fb1.color, fbB32.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    assert(memcmp(fb1.depth, fbB32.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);

    /* 5. Extended Fast Path C: DST_COLOR/ZERO, SRC_COLOR/ONE_MINUS_SRC_COLOR, ONE/SRC_ALPHA + GL_FOG */
    {
        static const uint32_t bPairs[3][2] = {
            { IGFXGL_DST_COLOR, IGFXGL_ZERO },
            { IGFXGL_SRC_COLOR, IGFXGL_ONE_MINUS_SRC_COLOR },
            { IGFXGL_ONE, IGFXGL_SRC_ALPHA }
        };
        int bp;
        for (bp = 0; bp < 3; bp++) {
            igfxgl_pipeline_reset_batch(&p);
            g_tex[1].wrapS = IGFXGL_REPEAT;
            g_tex[1].wrapT = IGFXGL_REPEAT;
            p.texEnable2D[0] = 1; p.boundTex[0] = 1; p.texEnvMode[0] = IGFXGL_MODULATE;
            p.blendEnable = 1;
            p.blendSrc = bPairs[bp][0];
            p.blendDst = bPairs[bp][1];
            p.fogEnable = 1; p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
            p.stateDirty = 1;
            p.statTriSlow = 0u;
            p.statTriMissMask = 0u;
            p.statTriBlendPair = 0u;
            p.clearColor[0] = 0.5f; p.clearColor[1] = 0.4f; p.clearColor[2] = 0.3f; p.clearColor[3] = 1.0f;
            igfxgl_pipeline_clear_fb(&p, &fb1, 0x4100u);
            igfxgl_pipeline_clear_fb(&p, &fb4, 0x4100u);
            igfxgl_pipeline_clear_fb(&p, &fbB64, 0x4100u);
            igfxgl_pipeline_clear_fb(&p, &fbB32, 0x4100u);
            igfxgl_pipeline_submit_prim(&p, &fb1, IGFXGL_QUADS, quad, 4);
            assert(p.statTriSlow == 0u);
            assert(p.statTriMissMask == 0u);
            assert(p.statTriBlendPair == ((bPairs[bp][0] << 16) | bPairs[bp][1]));
            igfxgl_raster_batch(&p, &fb1, 1);
            igfxgl_raster_batch(&p, &fb4, 4);
            igfxgl_pipeline_build_bins(&p, 0, H, 64);
            for (s = 0; s < p.binNumStrips; s++) {
                y0 = p.binYStart + s * p.binStripH;
                y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                igfxgl_raster_batch_bin(&p, &fbB64, s, y0, y1);
            }
            igfxgl_pipeline_build_bins(&p, 0, H, 32);
            for (s = 0; s < p.binNumStrips; s++) {
                y0 = p.binYStart + s * p.binStripH;
                y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                igfxgl_raster_batch_bin(&p, &fbB32, s, y0, y1);
            }
            assert(memcmp(fb1.color, fb4.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fb1.depth, fb4.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fb1.color, fbB64.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fb1.depth, fbB64.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fb1.color, fbB32.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fb1.depth, fbB32.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
        }
    }

    free_fb(&fb1);
    free_fb(&fb4);
    free_fb(&fbB64);
    free_fb(&fbB32);
    free_fb(&fbFull);
    igfxgl_pipeline_free(&p);
}

static void test_compact_lines_bit_exact(void) {
    enum { W = 192, H = 192, NLINES = 272 };
    IGFXGL_PIPELINE p;
    IGFXGL_FB fbRef, fbB64, fbB32, fbBand;
    IGFXGL_VERT verts[NLINES * 2];
    uint32_t seed = 0x13579BDFu;
    int i, mode;

    for (i = 0; i < 240; i++) {
        float x0, y0, z0, x1, y1, z1, r0, g0, b0, r1, g1, b1;
        seed = seed * 1664525u + 1013904223u;
        x0 = ((float)(seed & 0xFFFFu) / 32768.0f - 1.0f) * 1.15f;
        seed = seed * 1664525u + 1013904223u;
        y0 = ((float)(seed & 0xFFFFu) / 32768.0f - 1.0f) * 1.15f;
        seed = seed * 1664525u + 1013904223u;
        z0 = ((float)(seed & 0xFFFFu) / 65536.0f) * 0.8f - 0.1f;
        seed = seed * 1664525u + 1013904223u;
        if ((i % 7) == 0) {
            /* Short 4-10px segments matching CrystalMark WireFrame */
            x1 = x0 + ((float)(seed & 0xFFu) / 255.0f - 0.5f) * 0.12f;
            seed = seed * 1664525u + 1013904223u;
            y1 = y0 + ((float)(seed & 0xFFu) / 255.0f - 0.5f) * 0.12f;
        } else if ((i % 11) == 0) {
            /* Nearly vertical / steep line */
            x1 = x0 + 0.005f;
            y1 = y0 + ((i & 1) ? 0.6f : -0.6f);
        } else if ((i % 13) == 0) {
            /* Flat/degenerate 0-length line */
            x1 = x0; y1 = y0;
        } else {
            x1 = ((float)(seed & 0xFFFFu) / 32768.0f - 1.0f) * 1.15f;
            seed = seed * 1664525u + 1013904223u;
            y1 = ((float)(seed & 0xFFFFu) / 32768.0f - 1.0f) * 1.15f;
        }
        seed = seed * 1664525u + 1013904223u;
        z1 = ((float)(seed & 0xFFFFu) / 65536.0f) * 0.8f - 0.1f;
        r0 = (float)((i * 37) & 0xFF) / 255.0f;
        g0 = (float)((i * 73) & 0xFF) / 255.0f;
        b0 = (float)((i * 19) & 0xFF) / 255.0f;
        if ((i & 3) == 0) {
            r1 = r0; g1 = g0; b1 = b0; /* flat-colored line */
        } else {
            r1 = (float)((i * 101) & 0xFF) / 255.0f;
            g1 = (float)((i * 53) & 0xFF) / 255.0f;
            b1 = (float)((i * 151) & 0xFF) / 255.0f;
        }
        verts[i * 2] = mk_v(x0, y0, z0, r0, g0, b0, 1.0f, 0.0f, 0.0f);
        verts[i * 2 + 1] = mk_v(x1, y1, z1, r1, g1, b1, 1.0f, 0.0f, 0.0f);
        verts[i * 2].normal[0] = (float)(i & 3) * 0.2f;
        verts[i * 2 + 1].normal[1] = (float)(i & 3) * -0.2f;
    }

    /* Connected chain of 20 segments (shared v0 == prev v1, mixed same/different
     * colors, and crossing a frustum clip boundary) to exercise prevPv1/prevC1 reuse. */
    {
        float cx = -0.8f, cy = -0.5f, cz = 0.0f;
        verts[240 * 2] = mk_v(cx, cy, cz, 0.9f, 0.2f, 0.2f, 1.0f, 0.0f, 0.0f);
        verts[240 * 2 + 1] = mk_v(-0.4f, -0.2f, 0.1f, 0.9f, 0.2f, 0.2f, 1.0f, 0.0f, 0.0f);
        for (i = 241; i < 260; i++) {
            float nx, ny, nz;
            verts[i * 2] = verts[(i - 1) * 2 + 1];
            if ((i & 1) == 0) {
                /* Same position, different color to verify pv0.src & color check */
                verts[i * 2].color[0] = 0.2f;
                verts[i * 2].color[1] = 0.8f;
                verts[i * 2].color[2] = 0.3f;
                verts[i * 2].normal[0] = 0.5f;
            }
            if (i == 249) {
                /* Step outside right clip plane */
                nx = 1.35f; ny = 0.3f; nz = 0.1f;
            } else if (i == 250) {
                /* Return inside clip plane */
                nx = 0.5f; ny = 0.6f; nz = 0.0f;
            } else {
                int row = (i - 240) / 3;
                nx = -0.7f + (float)((i - 240) % 10) * 0.16f;
                ny = -0.4f + (float)row * 0.14f;
                nz = (float)((i - 240) & 3) * 0.1f;
            }
            verts[i * 2 + 1] = mk_v(nx, ny, nz,
                                    (i & 2) ? 0.9f : 0.3f,
                                    (i & 4) ? 0.9f : 0.4f,
                                    (i & 1) ? 0.8f : 0.2f,
                                    1.0f, 0.0f, 0.0f);
        }
        /* Short steep Y-major lines (|dy| = 1.4, 2.4, 3.2 px, both +/-dy) & sub-pixel lines */
        {
            static const float dpx[12][2] = {
                {  0.2f,  1.4f }, { -0.2f, -1.4f },
                {  0.4f,  2.4f }, { -0.4f, -2.4f },
                {  0.6f,  3.2f }, { -0.6f, -3.2f },
                {  0.2f, -0.3f }, { -0.3f,  0.2f },
                {  0.0f,  0.4f }, {  0.4f,  0.0f },
                {  0.1f,  1.45f }, { -0.1f, -2.49f }
            };
            float px2ndc = 2.0f / (float)W;
            for (i = 0; i < 12; i++) {
                int li = 260 + i;
                float bx = -0.3f + (float)i * 0.05f;
                float by = -0.2f + (float)(i & 3) * 0.12f;
                float bz = 0.05f * (float)(i & 3);
                verts[li * 2] = mk_v(bx, by, bz, 0.9f, 0.3f, 0.2f, 1.0f, 0.0f, 0.0f);
                verts[li * 2 + 1] = mk_v(bx + dpx[i][0] * px2ndc,
                                         by + dpx[i][1] * px2ndc,
                                         bz + 0.02f,
                                         (i & 1) ? 0.2f : 0.9f,
                                         (i & 1) ? 0.8f : 0.3f,
                                         (i & 1) ? 0.9f : 0.2f,
                                         1.0f, 0.0f, 0.0f);
            }
        }
    }

    init_fb(&fbRef, W, H);  fbRef.useSse2 = 0;
    init_fb(&fbB64, W, H);  fbB64.useSse2 = 0;
    init_fb(&fbB32, W, H);  fbB32.useSse2 = 0;
    init_fb(&fbBand, W, H); fbBand.useSse2 = 0;

    igfxgl_pipeline_init(&p);
    p.useSse2 = 0;
    p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
    p.mvStack[0][14] = -0.3f;
    p.mvpDirty = 1;
    p.clearColor[3] = 1.0f;
    p.clearDepth = 1.0f;
    assert(igfxgl_pipeline_ensure_fast_lines(&p, NLINES) == 1);

    for (mode = 0; mode < 3; mode++) {
        uint32_t out0 = 0u, out1 = 0u;
        uint32_t st0[3] = { 0u, 0u, 0u }, st1[3] = { 0u, 0u, 0u };
        int16_t mn0 = 32767, mx0 = 0, mn1 = 32767, mx1 = 0;
        int32_t s, y0, y1;

        igfxgl_pipeline_reset_batch(&p);
        if (mode == 0) {
            /* Fogged + LESS + depthWrite=1 */
            p.lightingEnable = 0; p.fogEnable = 1; p.fogMode = IGFXGL_LINEAR;
            p.fogStart = 0.0f; p.fogEnd = 2.0f;
            p.fogColor[0] = 0.2f; p.fogColor[1] = 0.4f; p.fogColor[2] = 0.9f;
            p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
        } else if (mode == 1) {
            /* Lit + LEQUAL + depthWrite=0 */
            p.lightingEnable = 1; p.lights[0].enabled = 1; p.fogEnable = 0;
            p.normalizeEnable = 1;
            p.depthTest = 1; p.depthMask = 0; p.depthFunc = IGFXGL_LEQUAL;
        } else {
            /* Unlit + no fog + LESS + depthWrite=1 */
            p.lightingEnable = 0; p.fogEnable = 0;
            p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
        }
        p.stateDirty = 1;
        p.lightsDirty = 1;
        igfxgl_pipeline_clear_fb(&p, &fbRef, 0x4100u);
        igfxgl_pipeline_clear_fb(&p, &fbB64, 0x4100u);
        igfxgl_pipeline_clear_fb(&p, &fbB32, 0x4100u);
        igfxgl_pipeline_clear_fb(&p, &fbBand, 0x4100u);

        igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_LINES, verts, NLINES * 2);
        igfxgl_raster_batch(&p, &fbRef, 1);

        /* 2-slice compact line path using exact same snapshot state */
        igfxgl_pipeline_fill_state(&p, &p.fastLineState);
        igfxgl_xform_lines_range(&p, &fbB64, &p.fastLineState, verts,
                                 0u, NLINES / 2u,
                                 p.fastLines, p.fastLineBounds,
                                 &out0, &mn0, &mx0, st0);
        igfxgl_xform_lines_range(&p, &fbB64, &p.fastLineState, verts,
                                 NLINES / 2u, NLINES - NLINES / 2u,
                                 p.fastLines + (NLINES / 2u), p.fastLineBounds + (NLINES / 2u),
                                 &out1, &mn1, &mx1, st1);
        assert(out0 + out1 > 100u);
        assert(st0[0] + st0[1] + st1[0] + st1[1] > 200u);
        assert(st0[2] + st1[2] <= 48u);
        /* Verify every steep Y-major and sub-pixel line took the fast pre-setup path */
        {
            uint32_t q;
            for (q = 0u; q < out1; q++) {
                const IGFXGL_COMPACT_LINE *cl = &p.fastLines[(NLINES / 2u) + q];
                if (cl->flags & IGFXGL_CLF_FALLBACK) {
                    int inb = (cl->u.f.x0 > 1.0f && cl->u.f.x0 < (float)(W - 1) &&
                               cl->u.f.x1 > 1.0f && cl->u.f.x1 < (float)(W - 1) &&
                               cl->u.f.y0 > 1.0f && cl->u.f.y0 < (float)(H - 1) &&
                               cl->u.f.y1 > 1.0f && cl->u.f.y1 < (float)(H - 1));
                    assert(!inb);
                }
            }
        }
        p.fastLineSliceStart[0] = 0u;           p.fastLineSliceCount[0] = out0;
        p.fastLineSliceStart[1] = NLINES / 2u;  p.fastLineSliceCount[1] = out1;
        p.fastLineNumSlices = 2;

        igfxgl_pipeline_build_line_bins(&p, 0, H, 64);
        assert(p.binValid == 1);
        for (s = 0; s < p.binNumStrips; s++) {
            y0 = p.binYStart + s * p.binStripH;
            y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
            igfxgl_raster_fast_lines_bin(&p, &fbB64, s, y0, y1);
        }

        igfxgl_pipeline_build_line_bins(&p, 0, H, 32);
        assert(p.binValid == 1);
        for (s = 0; s < p.binNumStrips; s++) {
            y0 = p.binYStart + s * p.binStripH;
            y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
            igfxgl_raster_fast_lines_bin(&p, &fbB32, s, y0, y1);
        }

        igfxgl_raster_fast_lines_band(&p, &fbBand, 0, H);

        assert(memcmp(fbRef.color, fbB64.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
        assert(memcmp(fbRef.depth, fbB64.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
        assert(memcmp(fbRef.color, fbB32.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
        assert(memcmp(fbRef.depth, fbB32.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
        assert(memcmp(fbRef.color, fbBand.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
        assert(memcmp(fbRef.depth, fbBand.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    }

    free_fb(&fbRef);
    free_fb(&fbB64);
    free_fb(&fbB32);
    free_fb(&fbBand);
    igfxgl_pipeline_free(&p);
}

static uint32_t test_pack_bgra(const float c[4]) {
    int i;
    uint32_t ch[4];
    for (i = 0; i < 4; i++) {
        int v = gl_ftoi_round(c[i] * 255.0f);
        if (v < 0) v = 0;
        if (v > 255) v = 255;
        ch[i] = (uint32_t)v;
    }
    return (ch[3] << 24) | (ch[0] << 16) | (ch[1] << 8) | ch[2];
}

static void assert_fb_depth_near(const uint32_t *a, const uint32_t *b, size_t count, uint32_t maxDiff);

static void test_indexed_lines_bit_exact(void) {
    enum { W = 192, H = 192, NLINES = 272 };
    IGFXGL_PIPELINE p;
    IGFXGL_FB fbRef, fbB64, fbB32, fbBand;
    IGFXGL_VERT verts[NLINES * 2];
    IGFXGL_LINE_VERT uniq[NLINES * 2];
    uint32_t indices[NLINES * 2];
    uint32_t uniqCount = 0u, seed = 0x2468ACE1u;
    int i, mode;

    for (i = 0; i < 240; i++) {
        float x0, y0, z0, x1, y1, z1, r0, g0, b0, r1, g1, b1;
        seed = seed * 1664525u + 1013904223u;
        x0 = ((float)(seed & 0xFFFFu) / 32768.0f - 1.0f) * 1.15f;
        seed = seed * 1664525u + 1013904223u;
        y0 = ((float)(seed & 0xFFFFu) / 32768.0f - 1.0f) * 1.15f;
        seed = seed * 1664525u + 1013904223u;
        z0 = ((float)(seed & 0xFFFFu) / 65536.0f) * 0.8f - 0.1f;
        seed = seed * 1664525u + 1013904223u;
        if ((i % 7) == 0) {
            x1 = x0 + ((float)(seed & 0xFFu) / 255.0f - 0.5f) * 0.12f;
            seed = seed * 1664525u + 1013904223u;
            y1 = y0 + ((float)(seed & 0xFFu) / 255.0f - 0.5f) * 0.12f;
        } else if ((i % 13) == 0) {
            x1 = x0; y1 = y0;
        } else {
            x1 = ((float)(seed & 0xFFFFu) / 32768.0f - 1.0f) * 1.15f;
            seed = seed * 1664525u + 1013904223u;
            y1 = ((float)(seed & 0xFFFFu) / 32768.0f - 1.0f) * 1.15f;
        }
        seed = seed * 1664525u + 1013904223u;
        z1 = ((float)(seed & 0xFFFFu) / 65536.0f) * 0.8f - 0.1f;
        r0 = (float)((i * 37) & 0xFF) / 255.0f;
        g0 = (float)((i * 73) & 0xFF) / 255.0f;
        b0 = (float)((i * 19) & 0xFF) / 255.0f;
        r1 = ((i & 3) == 0) ? r0 : ((float)((i * 101) & 0xFF) / 255.0f);
        g1 = ((i & 3) == 0) ? g0 : ((float)((i * 53) & 0xFF) / 255.0f);
        b1 = ((i & 3) == 0) ? b0 : ((float)((i * 151) & 0xFF) / 255.0f);
        verts[i * 2] = mk_v(x0, y0, z0, r0, g0, b0, 1.0f, 0.0f, 0.0f);
        verts[i * 2 + 1] = mk_v(x1, y1, z1, r1, g1, b1, 1.0f, 0.0f, 0.0f);
    }

    /* Connected shared-vertex chain crossing a clip plane */
    verts[240 * 2] = mk_v(-0.8f, -0.5f, 0.0f, 0.9f, 0.2f, 0.2f, 1.0f, 0.0f, 0.0f);
    verts[240 * 2 + 1] = mk_v(-0.4f, -0.2f, 0.1f, 0.9f, 0.2f, 0.2f, 1.0f, 0.0f, 0.0f);
    for (i = 241; i < 260; i++) {
        float nx, ny, nz;
        int row = (i - 240) / 3;
        verts[i * 2] = verts[(i - 1) * 2 + 1];
        if (i == 249) {
            nx = 1.35f; ny = 0.3f; nz = 0.1f;
        } else if (i == 250) {
            nx = 0.5f; ny = 0.6f; nz = 0.0f;
        } else {
            nx = -0.7f + (float)((i - 240) % 10) * 0.16f;
            ny = -0.4f + (float)row * 0.14f;
            nz = (float)((i - 240) & 3) * 0.1f;
        }
        verts[i * 2 + 1] = mk_v(nx, ny, nz,
                                (i & 2) ? 0.9f : 0.3f,
                                (i & 4) ? 0.9f : 0.4f,
                                (i & 1) ? 0.8f : 0.2f,
                                1.0f, 0.0f, 0.0f);
    }

    /* Short steep Y-major and steps==0 sub-pixel dots */
    {
        static const float dpx[12][2] = {
            {  0.2f,  1.4f }, { -0.2f, -1.4f },
            {  0.4f,  2.4f }, { -0.4f, -2.4f },
            {  0.6f,  3.2f }, { -0.6f, -3.2f },
            {  0.2f, -0.3f }, { -0.3f,  0.2f },
            {  0.0f,  0.4f }, {  0.4f,  0.0f },
            {  0.1f,  1.45f }, { -0.1f, -2.49f }
        };
        float px2ndc = 2.0f / (float)W;
        for (i = 0; i < 12; i++) {
            int li = 260 + i;
            float bx = -0.3f + (float)i * 0.05f;
            float by = -0.2f + (float)(i & 3) * 0.12f;
            float bz = 0.05f * (float)(i & 3);
            verts[li * 2] = mk_v(bx, by, bz, 0.9f, 0.3f, 0.2f, 1.0f, 0.0f, 0.0f);
            verts[li * 2 + 1] = mk_v(bx + dpx[i][0] * px2ndc,
                                     by + dpx[i][1] * px2ndc,
                                     bz + 0.02f,
                                     (i & 1) ? 0.2f : 0.9f,
                                     (i & 1) ? 0.8f : 0.3f,
                                     (i & 1) ? 0.9f : 0.2f,
                                     1.0f, 0.0f, 0.0f);
        }
    }

    /* Deduplicate into 16-byte IGFXGL_LINE_VERT + uint32_t indices */
    for (i = 0; i < NLINES * 2; i++) {
        uint32_t col = test_pack_bgra(verts[i].color);
        uint32_t j, found = 0xFFFFFFFFu;
        for (j = 0u; j < uniqCount; j++) {
            if (memcmp(&uniq[j].x, &verts[i].pos[0], sizeof(float)) == 0 &&
                memcmp(&uniq[j].y, &verts[i].pos[1], sizeof(float)) == 0 &&
                memcmp(&uniq[j].z, &verts[i].pos[2], sizeof(float)) == 0 &&
                uniq[j].color == col) {
                found = j;
                break;
            }
        }
        if (found == 0xFFFFFFFFu) {
            found = uniqCount++;
            uniq[found].x = verts[i].pos[0];
            uniq[found].y = verts[i].pos[1];
            uniq[found].z = verts[i].pos[2];
            uniq[found].color = col;
        }
        indices[i] = found;
    }
    assert(uniqCount < (uint32_t)(NLINES * 2));

    init_fb(&fbRef, W, H);  fbRef.useSse2 = 0;
    init_fb(&fbB64, W, H);  fbB64.useSse2 = 0;
    init_fb(&fbB32, W, H);  fbB32.useSse2 = 0;
    init_fb(&fbBand, W, H); fbBand.useSse2 = 0;

    igfxgl_pipeline_init(&p);
    p.useSse2 = 0;
    p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
    p.mvStack[0][14] = -0.3f;
    p.mvpDirty = 1;
    p.clearColor[3] = 1.0f;
    p.clearDepth = 1.0f;
    assert(igfxgl_pipeline_ensure_fast_lines(&p, NLINES) == 1);
    assert(igfxgl_pipeline_ensure_xform_verts(&p, uniqCount) == 1);

    for (mode = 0; mode < 2; mode++) {
        uint32_t out0 = 0u, out1 = 0u;
        uint32_t st0[3] = { 0u, 0u, 0u }, st1[3] = { 0u, 0u, 0u };
        int16_t mn0 = 32767, mx0 = 0, mn1 = 32767, mx1 = 0;
        int32_t s, y0, y1;

        igfxgl_pipeline_reset_batch(&p);
        p.lightingEnable = 0;
        if (mode == 0) {
            p.fogEnable = 1; p.fogMode = IGFXGL_LINEAR;
            p.fogStart = 0.0f; p.fogEnd = 2.0f;
            p.fogColor[0] = 0.2f; p.fogColor[1] = 0.4f; p.fogColor[2] = 0.9f;
            p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
        } else {
            p.fogEnable = 0;
            p.depthTest = 1; p.depthMask = 0; p.depthFunc = IGFXGL_LEQUAL;
        }
        p.stateDirty = 1;
        p.lightsDirty = 1;
        igfxgl_pipeline_clear_fb(&p, &fbRef, 0x4100u);
        igfxgl_pipeline_clear_fb(&p, &fbB64, 0x4100u);
        igfxgl_pipeline_clear_fb(&p, &fbB32, 0x4100u);
        igfxgl_pipeline_clear_fb(&p, &fbBand, 0x4100u);

        igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_LINES, verts, NLINES * 2);
        igfxgl_raster_batch(&p, &fbRef, 1);

        igfxgl_pipeline_prepare_submit(&p, &fbB64);
        igfxgl_pipeline_fill_state(&p, &p.fastLineState);

        /* 2-slice Phase 1A + 2-slice Phase 1B */
        igfxgl_xform_line_verts_range(&p, &fbB64, &p.fastLineState, uniq,
                                      0u, uniqCount / 2u, p.xformVerts);
        igfxgl_xform_line_verts_range(&p, &fbB64, &p.fastLineState, uniq,
                                      uniqCount / 2u, uniqCount - uniqCount / 2u, p.xformVerts);

        igfxgl_setup_indexed_lines_range(&p, &fbB64, &p.fastLineState,
                                         uniq, p.xformVerts, indices,
                                         0u, NLINES / 2u,
                                         p.fastLines, p.fastLineBounds,
                                         &out0, &mn0, &mx0, st0);
        igfxgl_setup_indexed_lines_range(&p, &fbB64, &p.fastLineState,
                                         uniq, p.xformVerts, indices,
                                         NLINES / 2u, NLINES - NLINES / 2u,
                                         p.fastLines + (NLINES / 2u),
                                         p.fastLineBounds + (NLINES / 2u),
                                         &out1, &mn1, &mx1, st1);
        assert(out0 + out1 > 200u);
        assert(st0[0] + st0[1] + st1[0] + st1[1] > 200u);
        p.fastLineSliceStart[0] = 0u;           p.fastLineSliceCount[0] = out0;
        p.fastLineSliceStart[1] = NLINES / 2u;  p.fastLineSliceCount[1] = out1;
        p.fastLineNumSlices = 2;

        igfxgl_pipeline_build_line_bins(&p, 0, H, 64);
        assert(p.binValid == 1);
        for (s = 0; s < p.binNumStrips; s++) {
            y0 = p.binYStart + s * p.binStripH;
            y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
            igfxgl_raster_fast_lines_bin(&p, &fbB64, s, y0, y1);
        }

        igfxgl_pipeline_build_line_bins(&p, 0, H, 32);
        assert(p.binValid == 1);
        for (s = 0; s < p.binNumStrips; s++) {
            y0 = p.binYStart + s * p.binStripH;
            y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
            igfxgl_raster_fast_lines_bin(&p, &fbB32, s, y0, y1);
        }

        igfxgl_raster_fast_lines_band(&p, &fbBand, 0, H);

        assert(memcmp(fbRef.color, fbB64.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
        assert_fb_depth_near(fbRef.depth, fbB64.depth, (size_t)W * (size_t)H, 4u);
        assert(memcmp(fbRef.color, fbB32.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
        assert(memcmp(fbB64.depth, fbB32.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
        assert(memcmp(fbRef.color, fbBand.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
        assert(memcmp(fbB64.depth, fbBand.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    }

    free_fb(&fbRef);
    free_fb(&fbB64);
    free_fb(&fbB32);
    free_fb(&fbBand);
    igfxgl_pipeline_free(&p);
}

static void assert_fb_depth_near(const uint32_t *a, const uint32_t *b, size_t count, uint32_t maxDiff) {
    size_t i;
    for (i = 0u; i < count; i++) {
        uint32_t da = a[i], db = b[i];
        uint32_t diff = (da > db) ? (da - db) : (db - da);
        if (diff > maxDiff) {
            fprintf(stderr, "Depth mismatch at px %lu: %08x vs %08x (diff %u > %u)\n",
                    (unsigned long)i, da, db, diff, maxDiff);
            assert(0);
        }
    }
}

static int px_near(uint32_t ca, uint32_t cb, int maxDiff) {
    int ch;
    for (ch = 0; ch < 32; ch += 8) {
        int va = (int)((ca >> ch) & 0xFFu);
        int vb = (int)((cb >> ch) & 0xFFu);
        if (abs(va - vb) > maxDiff) return 0;
    }
    return 1;
}

static void assert_fb_color_near(const uint32_t *a, const uint32_t *b, size_t count, int maxDiff) {
    size_t i;
    for (i = 0u; i < count; i++) {
        uint32_t ca = a[i], cb = b[i];
        if (ca == cb) continue;
        if (!px_near(ca, cb, maxDiff)) {
            int ch;
            for (ch = 0; ch < 32; ch += 8) {
                int va = (int)((ca >> ch) & 0xFFu);
                int vb = (int)((cb >> ch) & 0xFFu);
                if (abs(va - vb) > maxDiff) {
                    fprintf(stderr, "Color mismatch at px %lu ch %d: %08x vs %08x (diff %d > %d)\n",
                            (unsigned long)i, ch / 8, ca, cb, abs(va - vb), maxDiff);
                    assert(0);
                }
            }
        }
    }
}

static void test_polygon_fast_paths_and_state_hash(void) {
    enum { W = 96, H = 96 };
    uint32_t texPx[16] = {
        0xC0FF2020u, 0x8020FF20u, 0xA02020FFu, 0xFFEEE040u,
        0x9040E0FFu, 0xE0FF40E0u, 0x70FFFFFFu, 0xB0808080u,
        0xD0FF8020u, 0x6020FF80u, 0xF08020FFu, 0xA04080C0u,
        0x80C08040u, 0xE060A0E0u, 0xC0E0A060u, 0xFF204060u
    };
    IGFXGL_PIPELINE p, pd;
    IGFXGL_FB fb1, fb4, fbB64, fbB32, fbD, fbMmx, fbMmx4, fbMmxB32;
    int i, round, zc, fc, nc, tc, bc, pc, lc;

    assert(igfxgl_detect_mmx() == 1);

    memset(g_tex, 0, sizeof(g_tex));
    g_tex[1].id = 1; g_tex[1].inUse = 1;
    g_tex[1].levels[0].pixels = texPx;
    g_tex[1].levels[0].width = 4; g_tex[1].levels[0].height = 4;
    g_tex[1].levels[0].wMask = 3; g_tex[1].levels[0].hMask = 3;
    g_tex[1].levels[0].wShift = 2; g_tex[1].levels[0].isPow2 = 1;
    g_tex[1].wrapS = IGFXGL_REPEAT; g_tex[1].wrapT = IGFXGL_REPEAT;

    init_fb(&fb1, W, H);      fb1.useMmx = 0; fb1.useSse2 = 0;
    init_fb(&fb4, W, H);      fb4.useMmx = 0; fb4.useSse2 = 0;
    init_fb(&fbB64, W, H);    fbB64.useMmx = 0; fbB64.useSse2 = 0;
    init_fb(&fbB32, W, H);    fbB32.useMmx = 0; fbB32.useSse2 = 0;
    init_fb(&fbD, W, H);      fbD.useMmx = 0; fbD.useSse2 = 0;
    init_fb(&fbMmx, W, H);    fbMmx.useMmx = igfxgl_detect_mmx(); fbMmx.useSse2 = 0;
    init_fb(&fbMmx4, W, H);   fbMmx4.useMmx = igfxgl_detect_mmx(); fbMmx4.useSse2 = 0;
    init_fb(&fbMmxB32, W, H); fbMmxB32.useMmx = igfxgl_detect_mmx(); fbMmxB32.useSse2 = 0;

    igfxgl_pipeline_init(&p);
    igfxgl_pipeline_init(&pd);
    p.useMmx = 0; p.useSse2 = 0;
    pd.useMmx = 0; pd.useSse2 = 0;
    p.resolve_tex = mock_resolve_tex; pd.resolve_tex = mock_resolve_tex;
    pd.directFb = &fbD;
    p.vpX = pd.vpX = 0; p.vpY = pd.vpY = 0;
    p.vpW = pd.vpW = W; p.vpH = pd.vpH = H;
    p.clearColor[0] = 0.2f; p.clearColor[1] = 0.3f; p.clearColor[2] = 0.4f; p.clearColor[3] = 1.0f;
    p.clearDepth = 1.0f;
    pd.clearColor[0] = 0.2f; pd.clearColor[1] = 0.3f; pd.clearColor[2] = 0.4f; pd.clearColor[3] = 1.0f;
    pd.clearDepth = 1.0f;

    /* 1. State hash deduplication: cycle 16 distinct states x 20 rounds */
    for (round = 0; round < 20; round++) {
        for (i = 0; i < 16; i++) {
            IGFXGL_VERT tri[3];
            p.depthTest = (i & 1) ? 1 : 0;
            p.depthMask = (i & 2) ? 1 : 0;
            p.blendEnable = (i & 4) ? 1 : 0;
            p.fogEnable = (i & 8) ? 1 : 0;
            p.blendSrc = (i & 8) ? IGFXGL_ONE : IGFXGL_SRC_ALPHA;
            p.blendDst = (i & 8) ? IGFXGL_SRC_ALPHA : IGFXGL_ONE_MINUS_SRC_ALPHA;
            p.stateDirty = 1;
            tri[0] = mk_v(-0.5f, -0.5f, 0.2f, 1, 0, 0, 1, 0, 0);
            tri[1] = mk_v( 0.5f, -0.5f, 0.2f, 0, 1, 0, 1, 1, 0);
            tri[2] = mk_v( 0.0f,  0.5f, 0.2f, 0, 0, 1, 1, 0.5f, 1);
            igfxgl_pipeline_submit_prim(&p, &fb1, IGFXGL_TRIANGLES, tri, 3);
        }
    }
    assert(p.stateCount == 16u);

    /* 2. Fast Path C matrix: Z modes x LESS/LEQUAL x NEAREST/LINEAR x REPLACE/MODULATE x fog x blend x affine/persp */
    for (pc = 0; pc < 2; pc++) {
        for (zc = 0; zc < 3; zc++) {
            for (lc = 0; lc < 2; lc++) {
                for (nc = 0; nc < 2; nc++) {
                    for (tc = 0; tc < 3; tc++) {
                        for (fc = 0; fc < 2; fc++) {
                            for (bc = 0; bc < 3; bc++) {
                                IGFXGL_VERT quad[4];
                                float wL = pc ? 1.5f : 1.0f;
                                float wR = pc ? 0.6f : 1.0f;
                                int32_t s, y0, y1;

                                igfxgl_pipeline_reset_batch(&p);
                                igfxgl_pipeline_reset_batch(&pd);
                                g_tex[1].minFilter = nc ? IGFXGL_LINEAR : IGFXGL_NEAREST;
                                g_tex[1].magFilter = nc ? IGFXGL_LINEAR : IGFXGL_NEAREST;
                                p.texEnable2D[0] = pd.texEnable2D[0] = 1;
                                p.boundTex[0] = pd.boundTex[0] = 1;
                                p.texEnvMode[0] = pd.texEnvMode[0] = (tc == 0) ? IGFXGL_REPLACE : IGFXGL_MODULATE;
                                p.shadeModel = pd.shadeModel = (tc == 1) ? IGFXGL_FLAT : IGFXGL_SMOOTH;
                                p.depthTest = pd.depthTest = (zc > 0) ? 1 : 0;
                                p.depthMask = pd.depthMask = (zc == 2) ? 1 : 0;
                                p.depthFunc = pd.depthFunc = lc ? IGFXGL_LEQUAL : IGFXGL_LESS;
                                p.fogEnable = pd.fogEnable = fc;
                                p.fogMode = pd.fogMode = IGFXGL_LINEAR;
                                p.fogStart = pd.fogStart = 0.0f;
                                p.fogEnd = pd.fogEnd = 2.0f;
                                p.fogColor[0] = pd.fogColor[0] = 0.1f;
                                p.fogColor[1] = pd.fogColor[1] = 0.2f;
                                p.fogColor[2] = pd.fogColor[2] = 0.8f;
                                p.blendEnable = pd.blendEnable = (bc > 0) ? 1 : 0;
                                if (bc == 1) {
                                    p.blendSrc = pd.blendSrc = IGFXGL_ONE;
                                    p.blendDst = pd.blendDst = IGFXGL_SRC_ALPHA;
                                } else if (bc == 2) {
                                    p.blendSrc = pd.blendSrc = IGFXGL_SRC_ALPHA;
                                    p.blendDst = pd.blendDst = IGFXGL_ONE_MINUS_SRC_ALPHA;
                                }
                                p.mvStack[0][14] = -0.8f;
                                pd.mvStack[0][14] = -0.8f;
                                p.mvpDirty = pd.mvpDirty = 1;
                                p.stateDirty = pd.stateDirty = 1;
                                p.lightsDirty = pd.lightsDirty = 1;
                                p.statTriSlow = 0u;
                                p.statTriAreaSum = 0u;
                                p.statTriBlendArea = 0u;

                                p.depthMask = pd.depthMask = 1;
                                igfxgl_pipeline_clear_fb(&p, &fb1, 0x4100u);
                                igfxgl_pipeline_clear_fb(&p, &fb4, 0x4100u);
                                igfxgl_pipeline_clear_fb(&p, &fbB64, 0x4100u);
                                igfxgl_pipeline_clear_fb(&p, &fbB32, 0x4100u);
                                igfxgl_pipeline_clear_fb(&p, &fbMmx, 0x4100u);
                                igfxgl_pipeline_clear_fb(&p, &fbMmx4, 0x4100u);
                                igfxgl_pipeline_clear_fb(&p, &fbMmxB32, 0x4100u);
                                igfxgl_pipeline_clear_fb(&pd, &fbD, 0x4100u);
                                p.depthMask = pd.depthMask = (zc == 2) ? 1 : 0;

                                quad[0] = mk_v(-0.75f * wL, -0.75f * wL, 0.2f * wL, 1.0f, 0.8f, 0.6f, 0.9f, 0.0f, 0.0f);
                                quad[1] = mk_v( 0.75f * wR, -0.75f * wR, 0.1f * wR, 0.7f, 1.0f, 0.5f, 0.7f, 2.5f, 0.0f);
                                quad[2] = mk_v( 0.75f * wR,  0.75f * wR, 0.3f * wR, 0.5f, 0.6f, 1.0f, 0.6f, 2.5f, 2.5f);
                                quad[3] = mk_v(-0.75f * wL,  0.75f * wL, 0.2f * wL, 0.9f, 0.7f, 0.8f, 0.8f, 0.0f, 2.5f);
                                quad[0].pos[3] = wL; quad[1].pos[3] = wR;
                                quad[2].pos[3] = wR; quad[3].pos[3] = wL;
                                if (tc == 1) {
                                    quad[0].color[0] = quad[1].color[0] = quad[2].color[0] = quad[3].color[0] = 0.8f;
                                    quad[0].color[1] = quad[1].color[1] = quad[2].color[1] = quad[3].color[1] = 0.6f;
                                    quad[0].color[2] = quad[1].color[2] = quad[2].color[2] = quad[3].color[2] = 0.9f;
                                    quad[0].color[3] = quad[1].color[3] = quad[2].color[3] = quad[3].color[3] = 0.75f;
                                }

                                igfxgl_pipeline_submit_prim(&p, &fb1, IGFXGL_QUADS, quad, 4);
                                igfxgl_pipeline_submit_prim(&pd, &fbD, IGFXGL_QUADS, quad, 4);
                                assert(p.statTriSlow == 0u);
                                assert(p.statTriAreaSum > 0u);
                                if (bc > 0) assert(p.statTriBlendArea > 0u);

                                igfxgl_raster_batch(&p, &fb1, 1);
                                igfxgl_raster_batch(&p, &fb4, 4);
                                igfxgl_raster_batch(&p, &fbMmx, 1);
                                igfxgl_raster_batch(&p, &fbMmx4, 4);
                                igfxgl_pipeline_build_bins(&p, 0, H, 64);
                                for (s = 0; s < p.binNumStrips; s++) {
                                    y0 = p.binYStart + s * p.binStripH;
                                    y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                                    igfxgl_raster_batch_bin(&p, &fbB64, s, y0, y1);
                                }
                                igfxgl_pipeline_build_bins(&p, 0, H, 32);
                                for (s = 0; s < p.binNumStrips; s++) {
                                    y0 = p.binYStart + s * p.binStripH;
                                    y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                                    igfxgl_raster_batch_bin(&p, &fbB32, s, y0, y1);
                                    igfxgl_raster_batch_bin(&p, &fbMmxB32, s, y0, y1);
                                }

                                assert(memcmp(fb1.color, fb4.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                                assert(memcmp(fb1.depth, fb4.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                                assert(memcmp(fb1.color, fbB64.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                                assert(memcmp(fb1.depth, fbB64.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                                assert(memcmp(fb1.color, fbB32.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                                assert(memcmp(fb1.depth, fbB32.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                                assert(memcmp(fb1.color, fbD.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                                assert(memcmp(fb1.depth, fbD.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                                assert(memcmp(fbMmx.color, fbMmx4.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                                assert(memcmp(fbMmx.depth, fbMmx4.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                                assert(memcmp(fbMmx.color, fbMmxB32.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                                assert(memcmp(fbMmx.depth, fbMmxB32.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                                assert_fb_depth_near(fb1.depth, fbMmx.depth, (size_t)W * (size_t)H, 2u);
                                assert_fb_color_near(fb1.color, fbMmx.color, (size_t)W * (size_t)H, 6);
                            }
                        }
                    }
                }
            }
        }
    }

    /* 2b. Explicit !cSafe Gouraud color extrapolation: MMX vs scalar bit-exact */
    {
        IGFXGL_VERT tri[3];
        igfxgl_pipeline_reset_batch(&p);
        g_tex[1].minFilter = IGFXGL_LINEAR;
        g_tex[1].magFilter = IGFXGL_LINEAR;
        p.texEnable2D[0] = 1; p.boundTex[0] = 1; p.texEnvMode[0] = IGFXGL_MODULATE;
        p.shadeModel = IGFXGL_SMOOTH;
        p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
        p.fogEnable = 1; p.fogMode = IGFXGL_LINEAR; p.fogStart = 0.0f; p.fogEnd = 2.0f;
        p.fogColor[0] = 0.1f; p.fogColor[1] = 0.3f; p.fogColor[2] = 0.7f;
        p.blendEnable = 1; p.blendSrc = IGFXGL_ONE; p.blendDst = IGFXGL_SRC_ALPHA;
        p.mvStack[0][14] = -0.8f; p.mvpDirty = 1; p.stateDirty = 1;
        tri[0] = mk_v(-0.9f, -0.8f, 0.2f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f);
        tri[1] = mk_v( 0.9f, -0.7f, 0.1f, 1.0f, 0.0f, 1.0f, 0.0f, 3.0f, 0.0f);
        tri[2] = mk_v( 0.1f,  0.9f, 0.3f, 0.0f, 0.0f, 1.0f, 1.0f, 1.5f, 3.0f);
        igfxgl_pipeline_clear_fb(&p, &fb1, 0x4100u);
        igfxgl_pipeline_clear_fb(&p, &fbMmx, 0x4100u);
        igfxgl_pipeline_submit_prim(&p, &fb1, IGFXGL_TRIANGLES, tri, 3);
        igfxgl_raster_batch(&p, &fb1, 1);
        igfxgl_raster_batch(&p, &fbMmx, 1);
        assert_fb_depth_near(fb1.depth, fbMmx.depth, (size_t)W * (size_t)H, 2u);
        assert_fb_color_near(fb1.color, fbMmx.color, (size_t)W * (size_t)H, 6);
    }

    /* 2c. All blend modes 0..7: MMX vs scalar depth bit-exact, color <= 3 LSB + telemetry mask checks */
    {
        static const uint32_t allModes[8][3] = {
            { 0u, IGFXGL_ONE,       IGFXGL_ZERO },
            { 1u, IGFXGL_SRC_ALPHA, IGFXGL_ONE_MINUS_SRC_ALPHA },
            { 1u, IGFXGL_SRC_ALPHA, IGFXGL_ONE },
            { 1u, IGFXGL_ONE,       IGFXGL_ONE },
            { 1u, IGFXGL_ONE,       IGFXGL_ONE_MINUS_SRC_ALPHA },
            { 1u, IGFXGL_DST_COLOR, IGFXGL_ZERO },
            { 1u, IGFXGL_ONE,       IGFXGL_ZERO },
            { 1u, IGFXGL_ONE,       IGFXGL_SRC_ALPHA }
        };
        IGFXGL_VERT quad[4];
        int bmIdx, dfIdx, fgIdx;
        p.statTriBlendMask = 0u;
        p.statTriDepthFuncMask = 0u;
        p.statMaxTexDim = 0u;
        g_tex[1].minFilter = IGFXGL_LINEAR;
        g_tex[1].magFilter = IGFXGL_LINEAR;
        quad[0] = mk_v(-0.85f, -0.8f, 0.25f, 0.0f, 1.0f, 0.2f, 0.9f, 0.0f, 0.0f);
        quad[1] = mk_v( 0.85f, -0.8f, 0.15f, 1.0f, 0.1f, 0.9f, 0.3f, 2.5f, 0.0f);
        quad[2] = mk_v( 0.80f,  0.8f, 0.30f, 0.4f, 0.8f, 1.0f, 0.8f, 2.5f, 2.5f);
        quad[3] = mk_v(-0.80f,  0.8f, 0.20f, 1.0f, 0.9f, 0.0f, 0.6f, 0.0f, 2.5f);
        for (bmIdx = 0; bmIdx < 8; bmIdx++) {
            for (dfIdx = 0; dfIdx < 2; dfIdx++) {
                for (fgIdx = 0; fgIdx < 2; fgIdx++) {
                    igfxgl_pipeline_reset_batch(&p);
                    p.texEnable2D[0] = 1; p.boundTex[0] = 1; p.texEnvMode[0] = IGFXGL_MODULATE;
                    p.shadeModel = IGFXGL_SMOOTH;
                    p.depthTest = 1; p.depthMask = 1;
                    p.depthFunc = dfIdx ? IGFXGL_LEQUAL : IGFXGL_LESS;
                    p.fogEnable = fgIdx;
                    p.fogMode = IGFXGL_LINEAR; p.fogStart = 0.0f; p.fogEnd = 2.0f;
                    p.fogColor[0] = 0.1f; p.fogColor[1] = 0.2f; p.fogColor[2] = 0.8f;
                    p.blendEnable = (int)allModes[bmIdx][0];
                    p.blendSrc = allModes[bmIdx][1];
                    p.blendDst = allModes[bmIdx][2];
                    p.mvStack[0][14] = -0.8f; p.mvpDirty = 1; p.stateDirty = 1;
                    igfxgl_pipeline_clear_fb(&p, &fb1, 0x4100u);
                    igfxgl_pipeline_clear_fb(&p, &fbMmx, 0x4100u);
                    igfxgl_pipeline_submit_prim(&p, &fb1, IGFXGL_QUADS, quad, 4);
                    igfxgl_raster_batch(&p, &fb1, 1);
                    igfxgl_raster_batch(&p, &fbMmx, 1);
                    assert_fb_depth_near(fb1.depth, fbMmx.depth, (size_t)W * (size_t)H, 2u);
                    assert_fb_color_near(fb1.color, fbMmx.color, (size_t)W * (size_t)H, 6);
                }
            }
        }
        assert((p.statTriBlendMask & 0xFFu) == 0xFFu);
        assert((p.statTriDepthFuncMask & ((1u << 1) | (1u << 3))) == ((1u << 1) | (1u << 3)));
        assert(p.statMaxTexDim == ((4u << 16) | 4u));
    }

    /* 3. Lighting fast path #2 (colorMaterial directional) + positional unit & quad atten */
    {
        IGFXGL_VERT tri[3];
        tri[0] = mk_v(-0.6f, -0.6f, 0.0f, 0.9f, 0.2f, 0.2f, 1.0f, 0, 0);
        tri[1] = mk_v( 0.6f, -0.6f, 0.0f, 0.2f, 0.9f, 0.2f, 1.0f, 1, 0);
        tri[2] = mk_v( 0.0f,  0.6f, 0.0f, 0.2f, 0.2f, 0.9f, 1.0f, 0.5f, 1);

        igfxgl_pipeline_reset_batch(&p);
        p.texEnable2D[0] = 0; p.blendEnable = 0; p.fogEnable = 0;
        p.mvStack[0][14] = 0.0f; p.mvpDirty = 1;
        p.lightingEnable = 1;
        p.colorMaterialEnable = 1;
        p.lights[0].enabled = 1;
        p.lights[0].position[0] = 0.0f; p.lights[0].position[1] = 0.0f;
        p.lights[0].position[2] = 1.0f; p.lights[0].position[3] = 0.0f;
        p.lightsDirty = 1;
        p.statLightFlags = 0u;
        igfxgl_pipeline_clear_fb(&p, &fb1, 0x4100u);
        igfxgl_pipeline_submit_prim(&p, &fb1, IGFXGL_TRIANGLES, tri, 3);
        igfxgl_raster_batch(&p, &fb1, 1);
        assert((p.statLightFlags & 0x02u) != 0u);
        assert((fb1.color[(H / 2) * W + (W / 2)] & 0x00FFFFFFu) != 0u);

        igfxgl_pipeline_reset_batch(&p);
        p.lights[0].position[0] = 0.0f; p.lights[0].position[1] = 0.0f;
        p.lights[0].position[2] = 2.0f; p.lights[0].position[3] = 1.0f;
        p.lights[0].constAtten = 1.0f; p.lights[0].linAtten = 0.0f; p.lights[0].quadAtten = 0.0f;
        p.lightsDirty = 1;
        p.statLightFlags = 0u;
        igfxgl_pipeline_clear_fb(&p, &fb1, 0x4100u);
        igfxgl_pipeline_submit_prim(&p, &fb1, IGFXGL_TRIANGLES, tri, 3);
        igfxgl_raster_batch(&p, &fb1, 1);
        assert((p.statLightFlags & 0x04u) != 0u);
        assert((p.statLightFlags & 0x100u) == 0u);
        assert((fb1.color[(H / 2) * W + (W / 2)] & 0x00FFFFFFu) != 0u);

        igfxgl_pipeline_reset_batch(&p);
        p.lights[0].quadAtten = 0.25f;
        p.lightsDirty = 1;
        p.statLightFlags = 0u;
        igfxgl_pipeline_clear_fb(&p, &fb1, 0x4100u);
        igfxgl_pipeline_submit_prim(&p, &fb1, IGFXGL_TRIANGLES, tri, 3);
        igfxgl_raster_batch(&p, &fb1, 1);
        assert((p.statLightFlags & 0x104u) == 0x104u);
        assert((fb1.color[(H / 2) * W + (W / 2)] & 0x00FFFFFFu) != 0u);
    }

    free_fb(&fb1);
    free_fb(&fb4);
    free_fb(&fbB64);
    free_fb(&fbB32);
    free_fb(&fbD);
    free_fb(&fbMmx);
    free_fb(&fbMmx4);
    free_fb(&fbMmxB32);
    igfxgl_pipeline_free(&p);
    igfxgl_pipeline_free(&pd);
}

static void test_auto_mipmap_and_light_fastpath3(void) {
    enum { W = 96, H = 96, DIM = 512 };
    uint32_t *mips[6];
    uint32_t *wrapMips[6];
    uint32_t lvl, w, h, y, x;
    IGFXGL_PIPELINE p, pd, pRef;
    IGFXGL_FB fb1, fb4, fbB64, fbB32, fbD, fbMmx, fbMmx4, fbMmxB32, fbNoFog, fbRef;
    IGFXGL_VERT quad[4], tri[3];
    int32_t s, y0, y1;

    memset(mips, 0, sizeof(mips));
    memset(wrapMips, 0, sizeof(wrapMips));
    mips[0] = (uint32_t *)malloc((size_t)DIM * (size_t)DIM * sizeof(uint32_t));
    assert(mips[0] != NULL);
    for (y = 0u; y < (uint32_t)DIM; y++) {
        for (x = 0u; x < (uint32_t)DIM; x++) {
            uint32_t r = (x * 5u + y * 3u) & 0xFFu;
            uint32_t g = (x * 7u ^ y * 11u) & 0xFFu;
            uint32_t b = (x * 13u + y * 2u) & 0xFFu;
            uint32_t a = 128u + ((x + y) & 0x7Fu);
            mips[0][y * (uint32_t)DIM + x] = (a << 24) | (r << 16) | (g << 8) | b;
        }
    }
    w = (uint32_t)DIM;
    h = (uint32_t)DIM;
    memset(g_tex, 0, sizeof(g_tex));
    g_tex[1].id = 1; g_tex[1].inUse = 1;
    g_tex[1].maxLevel = 0u;
    g_tex[1].minFilter = IGFXGL_LINEAR;
    g_tex[1].magFilter = IGFXGL_LINEAR;
    g_tex[1].wrapS = IGFXGL_REPEAT;
    g_tex[1].wrapT = IGFXGL_REPEAT;
    g_tex[1].levels[0].pixels = mips[0];
    g_tex[1].levels[0].width = w;
    g_tex[1].levels[0].height = h;
    g_tex[1].levels[0].wMask = w - 1u;
    g_tex[1].levels[0].hMask = h - 1u;
    g_tex[1].levels[0].wShift = (uint8_t)gl_log2i_floor(w);
    g_tex[1].levels[0].isPow2 = 1;
    for (lvl = 1u; lvl <= 5u; lvl++) {
        uint32_t dw = w >> 1, dh = h >> 1;
        mips[lvl] = (uint32_t *)malloc((size_t)dw * (size_t)dh * sizeof(uint32_t));
        assert(mips[lvl] != NULL);
        for (y = 0u; y < dh; y++) {
            const uint32_t *sr0 = mips[lvl - 1u] + (size_t)(y * 2u) * (size_t)w;
            const uint32_t *sr1 = sr0 + w;
            for (x = 0u; x < dw; x++) {
                uint32_t sx = x * 2u;
                uint32_t c00 = sr0[sx], c10 = sr0[sx + 1u];
                uint32_t c01 = sr1[sx], c11 = sr1[sx + 1u];
                uint32_t rb = ((c00 & 0x00FF00FFu) + (c10 & 0x00FF00FFu) +
                               (c01 & 0x00FF00FFu) + (c11 & 0x00FF00FFu) + 0x00020002u) >> 2;
                uint32_t ag = (((c00 >> 8) & 0x00FF00FFu) + ((c10 >> 8) & 0x00FF00FFu) +
                               ((c01 >> 8) & 0x00FF00FFu) + ((c11 >> 8) & 0x00FF00FFu) + 0x00020002u) >> 2;
                mips[lvl][y * dw + x] = (rb & 0x00FF00FFu) | ((ag << 8) & 0xFF00FF00u);
            }
        }
        g_tex[1].levels[lvl].pixels = mips[lvl];
        wrapMips[lvl] = (uint32_t *)malloc((size_t)(dw + 1u) * (size_t)(dh + 1u) * sizeof(uint32_t));
        assert(wrapMips[lvl] != NULL);
        for (y = 0u; y < dh; y++) {
            const uint32_t *sr = mips[lvl] + (size_t)y * (size_t)dw;
            uint32_t *dr = wrapMips[lvl] + (size_t)y * (size_t)(dw + 1u);
            memcpy(dr, sr, (size_t)dw * sizeof(uint32_t));
            dr[dw] = dr[0];
        }
        memcpy(wrapMips[lvl] + (size_t)dh * (size_t)(dw + 1u), wrapMips[lvl], (size_t)(dw + 1u) * sizeof(uint32_t));
        g_tex[1].levels[lvl].wrapPixels = wrapMips[lvl];
        g_tex[1].levels[lvl].wrapStride = dw + 1u;
        g_tex[1].levels[lvl].width = dw;
        g_tex[1].levels[lvl].height = dh;
        g_tex[1].levels[lvl].wMask = dw - 1u;
        g_tex[1].levels[lvl].hMask = dh - 1u;
        g_tex[1].levels[lvl].wShift = (uint8_t)gl_log2i_floor(dw);
        g_tex[1].levels[lvl].isPow2 = 1;
        g_tex[1].autoMipMax = lvl;
        w = dw; h = dh;
    }

    init_fb(&fb1, W, H);      fb1.useMmx = 0; fb1.useSse2 = 0;
    init_fb(&fb4, W, H);      fb4.useMmx = 0; fb4.useSse2 = 0;
    init_fb(&fbB64, W, H);    fbB64.useMmx = 0; fbB64.useSse2 = 0;
    init_fb(&fbB32, W, H);    fbB32.useMmx = 0; fbB32.useSse2 = 0;
    init_fb(&fbD, W, H);      fbD.useMmx = 0; fbD.useSse2 = 0;
    init_fb(&fbMmx, W, H);    fbMmx.useMmx = igfxgl_detect_mmx(); fbMmx.useSse2 = 0;
    init_fb(&fbMmx4, W, H);   fbMmx4.useMmx = igfxgl_detect_mmx(); fbMmx4.useSse2 = 0;
    init_fb(&fbMmxB32, W, H); fbMmxB32.useMmx = igfxgl_detect_mmx(); fbMmxB32.useSse2 = 0;
    init_fb(&fbNoFog, W, H);  fbNoFog.useMmx = 0; fbNoFog.useSse2 = 0;
    init_fb(&fbRef, W, H);    fbRef.useMmx = 0; fbRef.useSse2 = 0;

    igfxgl_pipeline_init(&p);
    igfxgl_pipeline_init(&pd);
    igfxgl_pipeline_init(&pRef);
    p.useMmx = pd.useMmx = pRef.useMmx = 0;
    p.useSse2 = pd.useSse2 = pRef.useSse2 = 0;
    p.resolve_tex = pd.resolve_tex = pRef.resolve_tex = mock_resolve_tex;
    pd.directFb = &fbD;
    p.vpX = pd.vpX = pRef.vpX = 0;
    p.vpY = pd.vpY = pRef.vpY = 0;
    p.vpW = pd.vpW = pRef.vpW = W;
    p.vpH = pd.vpH = pRef.vpH = H;
    p.clearColor[0] = pd.clearColor[0] = pRef.clearColor[0] = 0.1f;
    p.clearColor[1] = pd.clearColor[1] = pRef.clearColor[1] = 0.2f;
    p.clearColor[2] = pd.clearColor[2] = pRef.clearColor[2] = 0.3f;
    p.clearColor[3] = pd.clearColor[3] = pRef.clearColor[3] = 1.0f;
    p.clearDepth = pd.clearDepth = pRef.clearDepth = 1.0f;

    /* 1. Small 16x16 quad (autoLvl > 0) + close-up quad (autoLvl == 0): bit-exact across all paths */
    {
        int caseIdx;
        for (caseIdx = 0; caseIdx < 2; caseIdx++) {
            float ext = (caseIdx == 0) ? 0.17f : 0.85f;
            float uv = (caseIdx == 0) ? 0.997f : 0.15f;
            igfxgl_pipeline_reset_batch(&p);
            igfxgl_pipeline_reset_batch(&pd);
            p.texEnable2D[0] = pd.texEnable2D[0] = 1;
            p.boundTex[0] = pd.boundTex[0] = 1;
            p.texEnvMode[0] = pd.texEnvMode[0] = IGFXGL_MODULATE;
            p.shadeModel = pd.shadeModel = IGFXGL_SMOOTH;
            p.depthTest = pd.depthTest = 1;
            p.depthMask = pd.depthMask = 1;
            p.depthFunc = pd.depthFunc = IGFXGL_LESS;
            p.blendEnable = pd.blendEnable = 1;
            p.blendSrc = pd.blendSrc = IGFXGL_ONE;
            p.blendDst = pd.blendDst = IGFXGL_SRC_ALPHA;
            p.fogEnable = pd.fogEnable = 1;
            p.fogMode = pd.fogMode = IGFXGL_LINEAR;
            p.fogStart = pd.fogStart = 5.0f; /* in front of fogStart -> triHasFog == 0 */
            p.fogEnd = pd.fogEnd = 10.0f;
            p.mvStack[0][14] = -1.0f;
            pd.mvStack[0][14] = -1.0f;
            p.mvpDirty = pd.mvpDirty = 1;
            p.stateDirty = pd.stateDirty = 1;
            p.lightsDirty = pd.lightsDirty = 1;
            p.statTriTexInfo = 0u;

            igfxgl_pipeline_clear_fb(&p, &fb1, 0x4100u);
            igfxgl_pipeline_clear_fb(&p, &fb4, 0x4100u);
            igfxgl_pipeline_clear_fb(&p, &fbB64, 0x4100u);
            igfxgl_pipeline_clear_fb(&p, &fbB32, 0x4100u);
            igfxgl_pipeline_clear_fb(&p, &fbMmx, 0x4100u);
            igfxgl_pipeline_clear_fb(&p, &fbMmx4, 0x4100u);
            igfxgl_pipeline_clear_fb(&p, &fbMmxB32, 0x4100u);
            igfxgl_pipeline_clear_fb(&pd, &fbD, 0x4100u);
            igfxgl_pipeline_clear_fb(&p, &fbNoFog, 0x4100u);

            quad[0] = mk_v(-ext, -ext, 0.2f, 1.0f, 0.9f, 0.8f, 0.9f, 0.0f, 0.0f);
            quad[1] = mk_v( ext, -ext, 0.1f, 0.7f, 1.0f, 0.6f, 0.7f, uv,   0.0f);
            quad[2] = mk_v( ext,  ext, 0.3f, 0.5f, 0.7f, 1.0f, 0.8f, uv,   uv);
            quad[3] = mk_v(-ext,  ext, 0.2f, 0.9f, 0.6f, 0.8f, 0.6f, 0.0f, uv);
            igfxgl_pipeline_submit_prim(&p, &fb1, IGFXGL_QUADS, quad, 4);
            igfxgl_pipeline_submit_prim(&pd, &fbD, IGFXGL_QUADS, quad, 4);
            assert((p.statTriTexInfo & 0x400u) != 0u);

            igfxgl_raster_batch(&p, &fb1, 1);
            igfxgl_raster_batch(&p, &fb4, 4);
            igfxgl_raster_batch(&p, &fbMmx, 1);
            igfxgl_raster_batch(&p, &fbMmx4, 4);
            igfxgl_pipeline_build_bins(&p, 0, H, 64);
            for (s = 0; s < p.binNumStrips; s++) {
                y0 = p.binYStart + s * p.binStripH;
                y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                igfxgl_raster_batch_bin(&p, &fbB64, s, y0, y1);
            }
            igfxgl_pipeline_build_bins(&p, 0, H, 32);
            for (s = 0; s < p.binNumStrips; s++) {
                y0 = p.binYStart + s * p.binStripH;
                y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                igfxgl_raster_batch_bin(&p, &fbB32, s, y0, y1);
                igfxgl_raster_batch_bin(&p, &fbMmxB32, s, y0, y1);
            }

            assert(memcmp(fb1.color, fb4.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fb1.depth, fb4.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fb1.color, fbB64.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fb1.depth, fbB64.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fb1.color, fbB32.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fb1.depth, fbB32.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fb1.color, fbD.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fb1.depth, fbD.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fbMmx.color, fbMmx4.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fbMmx.depth, fbMmx4.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fbMmx.color, fbMmxB32.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fbMmx.depth, fbMmxB32.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert_fb_depth_near(fb1.depth, fbMmx.depth, (size_t)W * (size_t)H, 2u);
            assert_fb_color_near(fb1.color, fbMmx.color, (size_t)W * (size_t)H, 6);

            /* Verify triHasFog == 0 matches fogEnable == 0 bit-for-bit */
            igfxgl_pipeline_reset_batch(&p);
            p.fogEnable = 0; p.stateDirty = 1;
            igfxgl_pipeline_submit_prim(&p, &fbNoFog, IGFXGL_QUADS, quad, 4);
            igfxgl_raster_batch(&p, &fbNoFog, 1);
            assert(memcmp(fb1.color, fbNoFog.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
        }
    }

    /* 2. Lighting Fast Path #3 (positional + unit atten + no spot + specular + !colorMaterial + !localViewer)
     *    must match general lighting path (forced via tiny quadAtten = 1e-18f) within 1 LSB. */
    {
        size_t pxIdx;
        igfxgl_pipeline_reset_batch(&p);
        igfxgl_pipeline_reset_batch(&pRef);
        p.texEnable2D[0] = pRef.texEnable2D[0] = 0;
        p.blendEnable = pRef.blendEnable = 0;
        p.fogEnable = pRef.fogEnable = 0;
        p.lightingEnable = pRef.lightingEnable = 1;
        p.colorMaterialEnable = pRef.colorMaterialEnable = 0;
        p.lightModelLocalViewer = pRef.lightModelLocalViewer = 0;
        p.matFront.ambient[0] = pRef.matFront.ambient[0] = 0.25f;
        p.matFront.diffuse[0] = pRef.matFront.diffuse[0] = 0.7f;
        p.matFront.specular[0] = pRef.matFront.specular[0] = 0.9f;
        p.matFront.specular[1] = pRef.matFront.specular[1] = 0.9f;
        p.matFront.specular[2] = pRef.matFront.specular[2] = 0.9f;
        p.matFront.shininess = pRef.matFront.shininess = 24.0f;
        p.lights[0].enabled = pRef.lights[0].enabled = 1;
        p.lights[0].ambient[0] = pRef.lights[0].ambient[0] = 0.2f;
        p.lights[0].ambient[1] = pRef.lights[0].ambient[1] = 0.15f;
        p.lights[0].ambient[2] = pRef.lights[0].ambient[2] = 0.1f;
        p.lights[0].position[0] = pRef.lights[0].position[0] = 0.4f;
        p.lights[0].position[1] = pRef.lights[0].position[1] = 0.3f;
        p.lights[0].position[2] = pRef.lights[0].position[2] = 1.8f;
        p.lights[0].position[3] = pRef.lights[0].position[3] = 1.0f;
        p.lights[0].constAtten = pRef.lights[0].constAtten = 1.0f;
        p.lights[0].linAtten = pRef.lights[0].linAtten = 0.0f;
        p.lights[0].quadAtten = 0.0f;
        pRef.lights[0].quadAtten = 1e-18f; /* forces general path */
        p.mvStack[0][14] = pRef.mvStack[0][14] = 0.0f;
        p.mvpDirty = pRef.mvpDirty = 1;
        p.lightsDirty = pRef.lightsDirty = 1;
        p.lightGeomDirty = pRef.lightGeomDirty = 1;
        p.stateDirty = pRef.stateDirty = 1;

        tri[0] = mk_v(-0.7f, -0.6f, 0.0f, 1, 1, 1, 1, 0, 0);
        tri[1] = mk_v( 0.7f, -0.5f, 0.1f, 1, 1, 1, 1, 1, 0);
        tri[2] = mk_v( 0.0f,  0.7f, -0.1f, 1, 1, 1, 1, 0.5f, 1);
        tri[0].normal[0] = -0.2f; tri[0].normal[1] = -0.1f; tri[0].normal[2] = 0.97f;
        tri[1].normal[0] =  0.3f; tri[1].normal[1] = -0.2f; tri[1].normal[2] = 0.93f;
        tri[2].normal[0] =  0.0f; tri[2].normal[1] =  0.3f; tri[2].normal[2] = 0.95f;

        igfxgl_pipeline_clear_fb(&p, &fb1, 0x4100u);
        igfxgl_pipeline_clear_fb(&pRef, &fbRef, 0x4100u);
        igfxgl_pipeline_submit_prim(&p, &fb1, IGFXGL_TRIANGLES, tri, 3);
        igfxgl_pipeline_submit_prim(&pRef, &fbRef, IGFXGL_TRIANGLES, tri, 3);
        assert(p.allLightsUnitNoSpot == 1);
        assert(pRef.allLightsUnitNoSpot == 0);
        igfxgl_raster_batch(&p, &fb1, 1);
        igfxgl_raster_batch(&pRef, &fbRef, 1);

        for (pxIdx = 0u; pxIdx < (size_t)W * (size_t)H; pxIdx++) {
            uint32_t ca = fb1.color[pxIdx], cb = fbRef.color[pxIdx];
            int ch;
            for (ch = 0; ch < 32; ch += 8) {
                int va = (int)((ca >> ch) & 0xFFu);
                int vb = (int)((cb >> ch) & 0xFFu);
                assert(abs(va - vb) <= 1);
            }
        }
    }

    for (lvl = 0u; lvl <= 5u; lvl++) {
        free(mips[lvl]);
        free(wrapMips[lvl]);
    }
    free_fb(&fb1);
    free_fb(&fb4);
    free_fb(&fbB64);
    free_fb(&fbB32);
    free_fb(&fbD);
    free_fb(&fbMmx);
    free_fb(&fbMmx4);
    free_fb(&fbMmxB32);
    free_fb(&fbNoFog);
    free_fb(&fbRef);
    igfxgl_pipeline_free(&p);
    igfxgl_pipeline_free(&pd);
    igfxgl_pipeline_free(&pRef);
}

static void test_mmx_tri_affine_wrap_and_zskip(void) {
    enum { W = 96, H = 96, DIM = 64 };
    uint32_t *texPx, *wrapPx;
    uint32_t y, x;
    IGFXGL_PIPELINE p;
    IGFXGL_FB fbS, fbM1, fbM4, fbMB32;
    int colM, fogM, bmIdx, lessM, linM;
    static const uint32_t bModes[3][3] = {
        { 0u, IGFXGL_ONE,       IGFXGL_ZERO },
        { 1u, IGFXGL_SRC_ALPHA, IGFXGL_ONE_MINUS_SRC_ALPHA },
        { 1u, IGFXGL_ONE,       IGFXGL_SRC_ALPHA }
    };

    assert(igfxgl_detect_mmx() == 1);

    texPx = (uint32_t *)malloc((size_t)DIM * (size_t)DIM * sizeof(uint32_t));
    wrapPx = (uint32_t *)malloc((size_t)(DIM + 1) * (size_t)(DIM + 1) * sizeof(uint32_t));
    assert(texPx != NULL && wrapPx != NULL);
    for (y = 0u; y < (uint32_t)DIM; y++) {
        for (x = 0u; x < (uint32_t)DIM; x++) {
            uint32_t r = (x * 11u + y * 5u) & 0xFFu;
            uint32_t g = (x * 3u ^ y * 13u) & 0xFFu;
            uint32_t b = (x * 7u + y * 17u) & 0xFFu;
            uint32_t a = 96u + ((x * 5u + y * 7u) % 160u);
            texPx[y * (uint32_t)DIM + x] = (a << 24) | (r << 16) | (g << 8) | b;
        }
    }
    for (y = 0u; y < (uint32_t)DIM; y++) {
        uint32_t *dr = wrapPx + (size_t)y * (size_t)(DIM + 1);
        memcpy(dr, texPx + (size_t)y * (size_t)DIM, (size_t)DIM * sizeof(uint32_t));
        dr[DIM] = dr[0];
    }
    memcpy(wrapPx + (size_t)DIM * (size_t)(DIM + 1), wrapPx, (size_t)(DIM + 1) * sizeof(uint32_t));

    memset(g_tex, 0, sizeof(g_tex));
    g_tex[1].id = 1; g_tex[1].inUse = 1;
    g_tex[1].wrapS = IGFXGL_REPEAT; g_tex[1].wrapT = IGFXGL_REPEAT;
    g_tex[1].levels[0].pixels = texPx;
    g_tex[1].levels[0].wrapPixels = wrapPx;
    g_tex[1].levels[0].wrapStride = (uint32_t)(DIM + 1);
    g_tex[1].levels[0].width = (uint32_t)DIM;
    g_tex[1].levels[0].height = (uint32_t)DIM;
    g_tex[1].levels[0].wMask = (uint32_t)(DIM - 1);
    g_tex[1].levels[0].hMask = (uint32_t)(DIM - 1);
    g_tex[1].levels[0].wShift = 6u;
    g_tex[1].levels[0].isPow2 = 1;

    init_fb(&fbS, W, H);    fbS.useMmx = 0; fbS.useSse2 = 0;
    init_fb(&fbM1, W, H);   fbM1.useMmx = 1; fbM1.useSse2 = 0;
    init_fb(&fbM4, W, H);   fbM4.useMmx = 1; fbM4.useSse2 = 0;
    init_fb(&fbMB32, W, H); fbMB32.useMmx = 1; fbMB32.useSse2 = 0;

    igfxgl_pipeline_init(&p);
    p.useMmx = 0; p.useSse2 = 0;
    p.resolve_tex = mock_resolve_tex;
    p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
    p.clearColor[0] = 0.15f; p.clearColor[1] = 0.25f; p.clearColor[2] = 0.35f; p.clearColor[3] = 1.0f;
    p.clearDepth = 1.0f;

    /* 1. Affine whole-triangle MMX matrix: colMode x fogMode x blendMode x LESS/LEQUAL x NEAREST/LINEAR */
    for (colM = 0; colM < 3; colM++) {
        for (fogM = 0; fogM < 3; fogM++) {
            for (bmIdx = 0; bmIdx < 3; bmIdx++) {
                for (lessM = 0; lessM < 2; lessM++) {
                    for (linM = 0; linM < 2; linM++) {
                        IGFXGL_VERT quad[4];
                        int32_t s, y0, y1;
                        igfxgl_pipeline_reset_batch(&p);
                        g_tex[1].minFilter = linM ? IGFXGL_LINEAR : IGFXGL_NEAREST;
                        g_tex[1].magFilter = linM ? IGFXGL_LINEAR : IGFXGL_NEAREST;
                        p.texEnable2D[0] = 1; p.boundTex[0] = 1;
                        p.texEnvMode[0] = (colM == 0) ? IGFXGL_REPLACE : IGFXGL_MODULATE;
                        p.shadeModel = (colM == 1) ? IGFXGL_FLAT : IGFXGL_SMOOTH;
                        p.depthTest = 1; p.depthMask = 1;
                        p.depthFunc = lessM ? IGFXGL_LESS : IGFXGL_LEQUAL;
                        p.blendEnable = (int)bModes[bmIdx][0];
                        p.blendSrc = bModes[bmIdx][1];
                        p.blendDst = bModes[bmIdx][2];
                        p.fogEnable = (fogM > 0) ? 1 : 0;
                        p.fogMode = IGFXGL_LINEAR;
                        p.fogColor[0] = 0.2f; p.fogColor[1] = 0.5f; p.fogColor[2] = 0.9f;
                        p.fogStart = (fogM == 1) ? 0.0f : 0.7f;
                        p.fogEnd   = (fogM == 1) ? 4.0f : 1.3f;
                        p.mvStack[0][14] = (fogM == 2) ? -1.0f : 0.0f;
                        p.mvpDirty = 1; p.stateDirty = 1; p.lightsDirty = 1;

                        {
                            float uOff = linM ? 0.0f : 0.0013f;
                            quad[0] = mk_v(-0.7f, -0.7f, (fogM == 2) ? -0.25f : 0.2f, 0.9f, 0.7f, 0.5f, 0.8f, -0.25f + uOff, -0.25f + uOff);
                            quad[1] = mk_v( 0.7f, -0.6f, (fogM == 2) ?  0.25f : 0.1f, 0.5f, 0.9f, 0.6f, 0.6f,  1.25f + uOff, -0.25f + uOff);
                            quad[2] = mk_v( 0.6f,  0.7f, 0.3f, 0.6f, 0.5f, 1.0f, 0.7f,  1.25f + uOff,  1.25f + uOff);
                            quad[3] = mk_v(-0.6f,  0.6f, (fogM == 2) ? -0.20f : 0.2f, 1.0f, 0.8f, 0.4f, 0.9f, -0.25f + uOff,  1.25f + uOff);
                        }
                        if (colM == 1) {
                            quad[0].color[0] = quad[1].color[0] = quad[2].color[0] = quad[3].color[0] = 0.8f;
                            quad[0].color[1] = quad[1].color[1] = quad[2].color[1] = quad[3].color[1] = 0.5f;
                            quad[0].color[2] = quad[1].color[2] = quad[2].color[2] = quad[3].color[2] = 0.9f;
                            quad[0].color[3] = quad[1].color[3] = quad[2].color[3] = quad[3].color[3] = 0.75f;
                        }
                        if (fogM == 1) {
                            p.mvStack[0][14] = -1.5f;
                            p.mvpDirty = 1;
                            quad[0].pos[2] = quad[1].pos[2] = quad[2].pos[2] = quad[3].pos[2] = 0.2f;
                        }

                        igfxgl_pipeline_clear_fb(&p, &fbS, 0x4100u);
                        igfxgl_pipeline_clear_fb(&p, &fbM1, 0x4100u);
                        igfxgl_pipeline_clear_fb(&p, &fbM4, 0x4100u);
                        igfxgl_pipeline_clear_fb(&p, &fbMB32, 0x4100u);
                        igfxgl_pipeline_submit_prim(&p, &fbS, IGFXGL_QUADS, quad, 4);

                        igfxgl_raster_batch(&p, &fbS, 1);
                        igfxgl_raster_batch(&p, &fbM1, 1);
                        igfxgl_raster_batch(&p, &fbM4, 4);
                        igfxgl_pipeline_build_bins(&p, 0, H, 32);
                        for (s = 0; s < p.binNumStrips; s++) {
                            y0 = p.binYStart + s * p.binStripH;
                            y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                            igfxgl_raster_batch_bin(&p, &fbMB32, s, y0, y1);
                        }

                        assert(memcmp(fbM1.color, fbM4.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                        assert(memcmp(fbM1.depth, fbM4.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                        assert(memcmp(fbM1.color, fbMB32.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                        assert(memcmp(fbM1.depth, fbMB32.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                        assert_fb_depth_near(fbS.depth, fbM1.depth, (size_t)W * (size_t)H, 2u);
                        assert_fb_color_near(fbS.color, fbM1.color, (size_t)W * (size_t)H, 6);
                    }
                }
            }
        }
    }

    /* 2. Full and partial Z-occlusion reject test */
    {
        IGFXGL_VERT front[4], backFull[4], backPart[4];
        uint32_t totSum = 0u;
        int32_t s;
        igfxgl_pipeline_reset_batch(&p);
        g_tex[1].minFilter = IGFXGL_LINEAR;
        g_tex[1].magFilter = IGFXGL_LINEAR;
        p.texEnable2D[0] = 1; p.boundTex[0] = 1; p.texEnvMode[0] = IGFXGL_MODULATE;
        p.shadeModel = IGFXGL_SMOOTH;
        p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
        p.blendEnable = 1; p.blendSrc = IGFXGL_ONE; p.blendDst = IGFXGL_SRC_ALPHA;
        p.fogEnable = 0;
        p.mvStack[0][14] = 0.0f; p.mvpDirty = 1; p.stateDirty = 1;
        p.statTriFlatCnt = 0u; p.statTriAffineCnt = 0u;

        front[0]    = mk_v(-0.4f, -0.4f, 0.1f, 0.9f, 0.2f, 0.2f, 0.8f, 0.0f, 0.0f);
        front[1]    = mk_v( 0.4f, -0.4f, 0.1f, 0.9f, 0.2f, 0.2f, 0.8f, 1.0f, 0.0f);
        front[2]    = mk_v( 0.4f,  0.4f, 0.1f, 0.9f, 0.2f, 0.2f, 0.8f, 1.0f, 1.0f);
        front[3]    = mk_v(-0.4f,  0.4f, 0.1f, 0.9f, 0.2f, 0.2f, 0.8f, 0.0f, 1.0f);
        backFull[0] = mk_v(-0.3f, -0.3f, 0.5f, 0.1f, 0.9f, 0.2f, 0.7f, 0.0f, 0.0f);
        backFull[1] = mk_v( 0.3f, -0.3f, 0.5f, 0.2f, 0.8f, 0.3f, 0.7f, 1.0f, 0.0f);
        backFull[2] = mk_v( 0.3f,  0.3f, 0.5f, 0.3f, 0.7f, 0.4f, 0.7f, 1.0f, 1.0f);
        backFull[3] = mk_v(-0.3f,  0.3f, 0.5f, 0.4f, 0.6f, 0.5f, 0.7f, 0.0f, 1.0f);
        backPart[0] = mk_v(-0.8f, -0.2f, 0.5f, 0.2f, 0.3f, 1.0f, 0.8f, 0.0f, 0.0f);
        backPart[1] = mk_v( 0.8f, -0.2f, 0.5f, 0.3f, 0.4f, 0.9f, 0.8f, 1.0f, 0.0f);
        backPart[2] = mk_v( 0.8f,  0.2f, 0.5f, 0.4f, 0.5f, 0.8f, 0.8f, 1.0f, 1.0f);
        backPart[3] = mk_v(-0.8f,  0.2f, 0.5f, 0.5f, 0.6f, 0.7f, 0.8f, 0.0f, 1.0f);

        memset(fbM1.stripZTotal, 0, sizeof(fbM1.stripZTotal));
        memset(fbM1.stripZReject, 0, sizeof(fbM1.stripZReject));
        igfxgl_pipeline_clear_fb(&p, &fbS, 0x4100u);
        igfxgl_pipeline_clear_fb(&p, &fbM1, 0x4100u);
        igfxgl_pipeline_submit_prim(&p, &fbS, IGFXGL_QUADS, front, 4);
        igfxgl_pipeline_submit_prim(&p, &fbS, IGFXGL_QUADS, backFull, 4);
        igfxgl_pipeline_submit_prim(&p, &fbS, IGFXGL_QUADS, backPart, 4);

        igfxgl_raster_batch(&p, &fbS, 1);
        igfxgl_raster_batch(&p, &fbM1, 1);
        for (s = 0; s < (int32_t)IGFXGL_MAX_STRIPS; s++) {
            totSum += fbM1.stripZTotal[s];
        }
        assert(totSum > 0u);
        assert_fb_depth_near(fbS.depth, fbM1.depth, (size_t)W * (size_t)H, 2u);
        assert_fb_color_near(fbS.color, fbM1.color, (size_t)W * (size_t)H, 6);
    }

    free(texPx);
    free(wrapPx);
    free_fb(&fbS);
    free_fb(&fbM1);
    free_fb(&fbM4);
    free_fb(&fbMB32);
    igfxgl_pipeline_free(&p);
}

static void test_flat_single_vertex_lighting(void) {
    enum { W = 64, H = 64 };
    IGFXGL_PIPELINE pFlat, pRef;
    IGFXGL_FB fbFlat, fbRef;
    IGFXGL_VERT quad[4], quadRef[4], tri[3], triRef[3];
    int i;

    init_fb(&fbFlat, W, H); fbFlat.useMmx = 0; fbFlat.useSse2 = 0;
    init_fb(&fbRef, W, H);  fbRef.useMmx = 0;  fbRef.useSse2 = 0;

    igfxgl_pipeline_init(&pFlat);
    igfxgl_pipeline_init(&pRef);
    pFlat.useMmx = pRef.useMmx = 0;
    pFlat.useSse2 = pRef.useSse2 = 0;
    pFlat.vpX = pRef.vpX = 0; pFlat.vpY = pRef.vpY = 0;
    pFlat.vpW = pRef.vpW = W; pFlat.vpH = pRef.vpH = H;
    pFlat.clearColor[0] = pRef.clearColor[0] = 0.05f;
    pFlat.clearColor[1] = pRef.clearColor[1] = 0.05f;
    pFlat.clearColor[2] = pRef.clearColor[2] = 0.05f;
    pFlat.clearColor[3] = pRef.clearColor[3] = 1.0f;
    pFlat.clearDepth = pRef.clearDepth = 1.0f;

    pFlat.lightingEnable = pRef.lightingEnable = 1;
    pFlat.lights[0].enabled = pRef.lights[0].enabled = 1;
    pFlat.lights[0].position[0] = pRef.lights[0].position[0] = 0.3f;
    pFlat.lights[0].position[1] = pRef.lights[0].position[1] = 0.4f;
    pFlat.lights[0].position[2] = pRef.lights[0].position[2] = 0.9f;
    pFlat.lights[0].position[3] = pRef.lights[0].position[3] = 0.0f;
    pFlat.matFront.diffuse[0] = pRef.matFront.diffuse[0] = 0.9f;
    pFlat.matFront.diffuse[1] = pRef.matFront.diffuse[1] = 0.6f;
    pFlat.matFront.diffuse[2] = pRef.matFront.diffuse[2] = 0.4f;
    pFlat.fogEnable = pRef.fogEnable = 1;
    pFlat.fogMode = pRef.fogMode = IGFXGL_LINEAR;
    pFlat.fogStart = pRef.fogStart = 0.0f;
    pFlat.fogEnd = pRef.fogEnd = 1.0f;
    pFlat.fogColor[0] = pRef.fogColor[0] = 0.2f;
    pFlat.fogColor[1] = pRef.fogColor[1] = 0.3f;
    pFlat.fogColor[2] = pRef.fogColor[2] = 0.7f;
    pFlat.mvStack[0][14] = pRef.mvStack[0][14] = -0.4f;
    pFlat.mvpDirty = pRef.mvpDirty = 1;
    pFlat.lightsDirty = pRef.lightsDirty = 1;
    pFlat.lightGeomDirty = pRef.lightGeomDirty = 1;

    /* GL_QUADS: provoking vertex is index 3 (compare GL_FLAT fast path vs GL_FLAT uniform-normal ref) */
    pFlat.shadeModel = IGFXGL_FLAT;
    pRef.shadeModel = IGFXGL_FLAT;
    quad[0] = mk_v(-0.6f, -0.6f, -0.2f, 1, 1, 1, 1, 0, 0);
    quad[1] = mk_v( 0.6f, -0.5f,  0.2f, 1, 1, 1, 1, 1, 0);
    quad[2] = mk_v( 0.5f,  0.6f,  0.1f, 1, 1, 1, 1, 1, 1);
    quad[3] = mk_v(-0.5f,  0.5f, -0.1f, 1, 1, 1, 1, 0, 1);
    quad[0].normal[0] = -1.0f; quad[0].normal[1] =  0.0f; quad[0].normal[2] = 0.0f;
    quad[1].normal[0] =  0.0f; quad[1].normal[1] = -1.0f; quad[1].normal[2] = 0.0f;
    quad[2].normal[0] =  1.0f; quad[2].normal[1] =  0.0f; quad[2].normal[2] = 0.0f;
    quad[3].normal[0] =  0.2f; quad[3].normal[1] =  0.3f; quad[3].normal[2] = 0.93f;
    for (i = 0; i < 4; i++) {
        quadRef[i] = quad[i];
        quadRef[i].normal[0] = quad[3].normal[0];
        quadRef[i].normal[1] = quad[3].normal[1];
        quadRef[i].normal[2] = quad[3].normal[2];
    }
    pFlat.stateDirty = pRef.stateDirty = 1;
    igfxgl_pipeline_clear_fb(&pFlat, &fbFlat, 0x4100u);
    igfxgl_pipeline_clear_fb(&pRef, &fbRef, 0x4100u);
    igfxgl_pipeline_submit_prim(&pFlat, &fbFlat, IGFXGL_QUADS, quad, 4);
    igfxgl_pipeline_submit_prim(&pRef, &fbRef, IGFXGL_QUADS, quadRef, 4);
    assert(pFlat.primCount == 2u);
    igfxgl_raster_batch(&pFlat, &fbFlat, 1);
    igfxgl_raster_batch(&pRef, &fbRef, 1);
    assert(memcmp(fbFlat.color, fbRef.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    assert(memcmp(fbFlat.depth, fbRef.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);

    /* GL_TRIANGLES: provoking vertex is index 2 */
    igfxgl_pipeline_reset_batch(&pFlat);
    igfxgl_pipeline_reset_batch(&pRef);
    tri[0] = mk_v(-0.7f, -0.5f,  0.2f, 1, 1, 1, 1, 0, 0);
    tri[1] = mk_v( 0.7f, -0.4f, -0.2f, 1, 1, 1, 1, 1, 0);
    tri[2] = mk_v( 0.1f,  0.7f,  0.1f, 1, 1, 1, 1, 0.5f, 1);
    tri[0].normal[0] = -1.0f; tri[0].normal[1] = 0.0f; tri[0].normal[2] = 0.0f;
    tri[1].normal[0] =  0.0f; tri[1].normal[1] = 1.0f; tri[1].normal[2] = 0.0f;
    tri[2].normal[0] =  0.1f; tri[2].normal[1] = 0.2f; tri[2].normal[2] = 0.97f;
    for (i = 0; i < 3; i++) {
        triRef[i] = tri[i];
        triRef[i].normal[0] = tri[2].normal[0];
        triRef[i].normal[1] = tri[2].normal[1];
        triRef[i].normal[2] = tri[2].normal[2];
    }
    igfxgl_pipeline_clear_fb(&pFlat, &fbFlat, 0x4100u);
    igfxgl_pipeline_clear_fb(&pRef, &fbRef, 0x4100u);
    igfxgl_pipeline_submit_prim(&pFlat, &fbFlat, IGFXGL_TRIANGLES, tri, 3);
    igfxgl_pipeline_submit_prim(&pRef, &fbRef, IGFXGL_TRIANGLES, triRef, 3);
    assert(pFlat.primCount == 1u);
    igfxgl_raster_batch(&pFlat, &fbFlat, 1);
    igfxgl_raster_batch(&pRef, &fbRef, 1);
    assert(memcmp(fbFlat.color, fbRef.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    assert(memcmp(fbFlat.depth, fbRef.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);

    free_fb(&fbFlat);
    free_fb(&fbRef);
    igfxgl_pipeline_free(&pFlat);
    igfxgl_pipeline_free(&pRef);
}

static void test_round7_morton_constalpha_and_persp_batch(void) {
    enum { W = 96, H = 96, DIM = 64 };
    uint32_t *texOpaque, *texAlpha, *mortonOpaque, *mortonAlpha;
    uint32_t y, x;
    IGFXGL_PIPELINE p;
    IGFXGL_FB fbS, fbM1, fbM4, fbMB32;

    assert(igfxgl_detect_mmx() == 1);

    texOpaque    = (uint32_t *)malloc((size_t)DIM * (size_t)DIM * sizeof(uint32_t));
    texAlpha     = (uint32_t *)malloc((size_t)DIM * (size_t)DIM * sizeof(uint32_t));
    mortonOpaque = (uint32_t *)malloc((size_t)DIM * (size_t)DIM * sizeof(uint32_t));
    mortonAlpha  = (uint32_t *)malloc((size_t)DIM * (size_t)DIM * sizeof(uint32_t));
    assert(texOpaque != NULL && texAlpha != NULL && mortonOpaque != NULL && mortonAlpha != NULL);

    for (y = 0u; y < (uint32_t)DIM; y++) {
        uint32_t my = igfxgl_morton_part1by1(y) << 1;
        for (x = 0u; x < (uint32_t)DIM; x++) {
            uint32_t r = (x * 9u + y * 5u + 17u) & 0xFFu;
            uint32_t g = (x * 7u ^ y * 13u) & 0xFFu;
            uint32_t b = (x * 11u + y * 3u + 9u) & 0xFFu;
            uint32_t a = 64u + ((x * 5u + y * 9u) % 192u);
            uint32_t pxO = 0xFF000000u | (r << 16) | (g << 8) | b;
            uint32_t pxA = (a << 24) | (r << 16) | (g << 8) | b;
            uint32_t mi = my | igfxgl_morton_part1by1(x);
            texOpaque[y * (uint32_t)DIM + x] = pxO;
            texAlpha[y * (uint32_t)DIM + x]  = pxA;
            mortonOpaque[mi] = pxO;
            mortonAlpha[mi]  = pxA;
        }
    }

    init_fb(&fbS, W, H);    fbS.useMmx = 0;    fbS.useSse2 = 0;
    init_fb(&fbM1, W, H);   fbM1.useMmx = 1;   fbM1.useSse2 = 0;
    init_fb(&fbM4, W, H);   fbM4.useMmx = 1;   fbM4.useSse2 = 0;
    init_fb(&fbMB32, W, H); fbMB32.useMmx = 1; fbMB32.useSse2 = 0;

    igfxgl_pipeline_init(&p);
    p.useMmx = 0; p.useSse2 = 0;
    p.resolve_tex = mock_resolve_tex;
    p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
    p.clearColor[0] = 0.2f; p.clearColor[1] = 0.3f; p.clearColor[2] = 0.4f; p.clearColor[3] = 1.0f;
    p.clearDepth = 1.0f;

    /* 1. Morton + Linear layouts x opaqueAlpha(0/1) x fA(0, 0.5, 1.0) x affine & perspective-batched */
    {
        static const float alphas[3] = { 0.0f, 0.5f, 1.0f };
        int useMorton, opq, aIdx, persp, fogOn;
        for (useMorton = 0; useMorton < 2; useMorton++) {
            for (opq = 0; opq < 2; opq++) {
                for (aIdx = 0; aIdx < 3; aIdx++) {
                    for (persp = 0; persp < 2; persp++) {
                        for (fogOn = 0; fogOn < 2; fogOn++) {
                            IGFXGL_VERT occ[4], quad[4];
                            int32_t s, y0, y1;
                            memset(g_tex, 0, sizeof(g_tex));
                            g_tex[1].id = 1; g_tex[1].inUse = 1;
                            g_tex[1].wrapS = IGFXGL_REPEAT; g_tex[1].wrapT = IGFXGL_REPEAT;
                            g_tex[1].minFilter = IGFXGL_NEAREST; g_tex[1].magFilter = IGFXGL_NEAREST;
                            g_tex[1].isOpaqueAlpha = (uint8_t)opq;
                            g_tex[1].levels[0].pixels = opq ? texOpaque : texAlpha;
                            g_tex[1].levels[0].wrapPixels = NULL;
                            g_tex[1].levels[0].mortonPixels = useMorton ? (opq ? mortonOpaque : mortonAlpha) : NULL;
                            g_tex[1].levels[0].width = (uint32_t)DIM;
                            g_tex[1].levels[0].height = (uint32_t)DIM;
                            g_tex[1].levels[0].wMask = (uint32_t)(DIM - 1);
                            g_tex[1].levels[0].hMask = (uint32_t)(DIM - 1);
                            g_tex[1].levels[0].wShift = 6u;
                            g_tex[1].levels[0].isPow2 = 1;

                            igfxgl_pipeline_reset_batch(&p);
                            p.texEnable2D[0] = 1; p.boundTex[0] = 1; p.texEnvMode[0] = IGFXGL_MODULATE;
                            p.shadeModel = IGFXGL_FLAT;
                            p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
                            p.blendEnable = 1; p.blendSrc = IGFXGL_ONE; p.blendDst = IGFXGL_SRC_ALPHA;
                            p.fogEnable = fogOn;
                            p.fogMode = IGFXGL_LINEAR;
                            p.fogStart = 0.2f; p.fogEnd = 2.0f;
                            p.fogColor[0] = 0.1f; p.fogColor[1] = 0.4f; p.fogColor[2] = 0.8f;
                            p.mvStack[0][14] = persp ? 0.0f : -0.5f;
                            p.mvpDirty = 1; p.stateDirty = 1;

                            /* Small occluder so Z-fail / partial-pair branches in asm run! */
                            occ[0] = mk_v(-0.15f, -0.15f, -0.25f, 0.9f, 0.3f, 0.2f, 0.7f, 0.1f, 0.1f);
                            occ[1] = mk_v( 0.17f, -0.15f, -0.25f, 0.9f, 0.3f, 0.2f, 0.7f, 0.9f, 0.1f);
                            occ[2] = mk_v( 0.17f,  0.17f, -0.25f, 0.9f, 0.3f, 0.2f, 0.7f, 0.9f, 0.9f);
                            occ[3] = mk_v(-0.15f,  0.17f, -0.25f, 0.9f, 0.3f, 0.2f, 0.7f, 0.1f, 0.9f);

                            {
                                float fa = alphas[aIdx];
                                float wHi = persp ? 2.4f : 1.0f;
                                float uOff = 0.0041f;
                                quad[0] = mk_v(-0.75f, -0.70f, 0.1f, 0.8f, 0.6f, 0.9f, fa, -0.3f + uOff, -0.2f + uOff);
                                quad[1] = mk_v( 0.77f * wHi, -0.65f * wHi, 0.25f * wHi, 0.8f, 0.6f, 0.9f, fa, 1.8f + uOff, -0.2f + uOff);
                                quad[2] = mk_v( 0.73f * wHi,  0.71f * wHi, 0.35f * wHi, 0.8f, 0.6f, 0.9f, fa, 1.8f + uOff,  1.6f + uOff);
                                quad[3] = mk_v(-0.71f,  0.67f, 0.15f, 0.8f, 0.6f, 0.9f, fa, -0.3f + uOff,  1.6f + uOff);
                                quad[1].pos[3] = wHi;
                                quad[2].pos[3] = wHi;
                            }

                            igfxgl_pipeline_clear_fb(&p, &fbS, 0x4100u);
                            igfxgl_pipeline_clear_fb(&p, &fbM1, 0x4100u);
                            igfxgl_pipeline_clear_fb(&p, &fbM4, 0x4100u);
                            igfxgl_pipeline_clear_fb(&p, &fbMB32, 0x4100u);
                            igfxgl_pipeline_submit_prim(&p, &fbS, IGFXGL_QUADS, occ, 4);
                            igfxgl_pipeline_submit_prim(&p, &fbS, IGFXGL_QUADS, quad, 4);

                            igfxgl_raster_batch(&p, &fbS, 1);
                            igfxgl_raster_batch(&p, &fbM1, 1);
                            igfxgl_raster_batch(&p, &fbM4, 4);
                            igfxgl_pipeline_build_bins(&p, 0, H, 32);
                            for (s = 0; s < p.binNumStrips; s++) {
                                y0 = p.binYStart + s * p.binStripH;
                                y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                                igfxgl_raster_batch_bin(&p, &fbMB32, s, y0, y1);
                            }

                            assert(memcmp(fbM1.color, fbM4.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                            assert(memcmp(fbM1.depth, fbM4.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                            assert(memcmp(fbM1.color, fbMB32.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                            assert(memcmp(fbM1.depth, fbMB32.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                            assert_fb_depth_near(fbS.depth, fbM1.depth, (size_t)W * (size_t)H, 2u);
                            assert_fb_color_near(fbS.color, fbM1.color, (size_t)W * (size_t)H, 6);
                        }
                    }
                }
            }
        }
    }

    /* 2. lvl 0 bilinear with wrapPixels == NULL straddling x0 == wMask seam */
    {
        IGFXGL_VERT quad[4];
        memset(g_tex, 0, sizeof(g_tex));
        g_tex[1].id = 1; g_tex[1].inUse = 1;
        g_tex[1].wrapS = IGFXGL_REPEAT; g_tex[1].wrapT = IGFXGL_REPEAT;
        g_tex[1].minFilter = IGFXGL_LINEAR; g_tex[1].magFilter = IGFXGL_LINEAR;
        g_tex[1].isOpaqueAlpha = 1u;
        g_tex[1].levels[0].pixels = texOpaque;
        g_tex[1].levels[0].wrapPixels = NULL;
        g_tex[1].levels[0].mortonPixels = NULL;
        g_tex[1].levels[0].width = (uint32_t)DIM;
        g_tex[1].levels[0].height = (uint32_t)DIM;
        g_tex[1].levels[0].wMask = (uint32_t)(DIM - 1);
        g_tex[1].levels[0].hMask = (uint32_t)(DIM - 1);
        g_tex[1].levels[0].wShift = 6u;
        g_tex[1].levels[0].isPow2 = 1;

        igfxgl_pipeline_reset_batch(&p);
        p.texEnable2D[0] = 1; p.boundTex[0] = 1; p.texEnvMode[0] = IGFXGL_MODULATE;
        p.shadeModel = IGFXGL_FLAT;
        p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
        p.blendEnable = 1; p.blendSrc = IGFXGL_ONE; p.blendDst = IGFXGL_SRC_ALPHA;
        p.fogEnable = 0;
        p.mvStack[0][14] = 0.0f; p.mvpDirty = 1; p.stateDirty = 1;
        quad[0] = mk_v(-0.8f, -0.8f, 0.2f, 0.9f, 0.7f, 0.5f, 0.6f, -0.1f, -0.1f);
        quad[1] = mk_v( 0.8f, -0.8f, 0.1f, 0.9f, 0.7f, 0.5f, 0.6f,  2.1f, -0.1f);
        quad[2] = mk_v( 0.8f,  0.8f, 0.3f, 0.9f, 0.7f, 0.5f, 0.6f,  2.1f,  2.1f);
        quad[3] = mk_v(-0.8f,  0.8f, 0.2f, 0.9f, 0.7f, 0.5f, 0.6f, -0.1f,  2.1f);

        igfxgl_pipeline_clear_fb(&p, &fbS, 0x4100u);
        igfxgl_pipeline_clear_fb(&p, &fbM1, 0x4100u);
        igfxgl_pipeline_submit_prim(&p, &fbS, IGFXGL_QUADS, quad, 4);
        igfxgl_raster_batch(&p, &fbS, 1);
        igfxgl_raster_batch(&p, &fbM1, 1);
        assert_fb_depth_near(fbS.depth, fbM1.depth, (size_t)W * (size_t)H, 2u);
        assert_fb_color_near(fbS.color, fbM1.color, (size_t)W * (size_t)H, 6);
    }

    /* 3. GL_QUADS GL_SMOOTH directional-light uniform-normal fast path vs non-uniform ref */
    {
        IGFXGL_PIPELINE pFast, pRef;
        IGFXGL_VERT quad[4];
        igfxgl_pipeline_init(&pFast);
        igfxgl_pipeline_init(&pRef);
        pFast.useMmx = pRef.useMmx = 0; pFast.useSse2 = pRef.useSse2 = 0;
        pFast.vpX = pRef.vpX = 0; pFast.vpY = pRef.vpY = 0;
        pFast.vpW = pRef.vpW = W; pFast.vpH = pRef.vpH = H;
        pFast.shadeModel = pRef.shadeModel = IGFXGL_SMOOTH;
        pFast.lightingEnable = pRef.lightingEnable = 1;
        pFast.lights[0].enabled = pRef.lights[0].enabled = 1;
        pFast.lights[0].position[0] = pRef.lights[0].position[0] = 0.2f;
        pFast.lights[0].position[1] = pRef.lights[0].position[1] = 0.4f;
        pFast.lights[0].position[2] = pRef.lights[0].position[2] = 0.9f;
        pFast.lights[0].position[3] = pRef.lights[0].position[3] = 0.0f;
        pFast.matFront.diffuse[0] = pRef.matFront.diffuse[0] = 0.8f;
        pFast.matFront.diffuse[1] = pRef.matFront.diffuse[1] = 0.7f;
        pFast.matFront.diffuse[2] = pRef.matFront.diffuse[2] = 0.5f;
        pFast.colorMaterialEnable = 0;
        pRef.colorMaterialEnable = 1; /* bypasses smoothDirFast while matching same color when mat==inColor */
        pFast.mvStack[0][14] = pRef.mvStack[0][14] = -0.3f;
        pFast.mvpDirty = pRef.mvpDirty = 1;
        pFast.lightsDirty = pRef.lightsDirty = 1;
        pFast.lightGeomDirty = pRef.lightGeomDirty = 1;
        pRef.colorMaterialMode = 0x1201u; /* GL_DIFFUSE */
        pRef.matFront.ambient[0] = pFast.matFront.ambient[0];
        quad[0] = mk_v(-0.6f, -0.6f, -0.1f, 0.8f, 0.7f, 0.5f, 1.0f, 0, 0);
        quad[1] = mk_v( 0.6f, -0.5f,  0.1f, 0.8f, 0.7f, 0.5f, 1.0f, 1, 0);
        quad[2] = mk_v( 0.5f,  0.6f,  0.2f, 0.8f, 0.7f, 0.5f, 1.0f, 1, 1);
        quad[3] = mk_v(-0.5f,  0.5f,  0.0f, 0.8f, 0.7f, 0.5f, 1.0f, 0, 1);
        quad[0].normal[0] = quad[1].normal[0] = quad[2].normal[0] = quad[3].normal[0] = 0.2f;
        quad[0].normal[1] = quad[1].normal[1] = quad[2].normal[1] = quad[3].normal[1] = 0.3f;
        quad[0].normal[2] = quad[1].normal[2] = quad[2].normal[2] = quad[3].normal[2] = 0.93f;
        igfxgl_pipeline_clear_fb(&pFast, &fbS, 0x4100u);
        igfxgl_pipeline_clear_fb(&pRef, &fbM1, 0x4100u);
        igfxgl_pipeline_submit_prim(&pFast, &fbS, IGFXGL_QUADS, quad, 4);
        igfxgl_pipeline_submit_prim(&pRef, &fbM1, IGFXGL_QUADS, quad, 4);
        assert(pFast.primCount == 2u && pRef.primCount == 2u);
        igfxgl_raster_batch(&pFast, &fbS, 1);
        igfxgl_raster_batch(&pRef, &fbM1, 1);
        assert(memcmp(fbS.color, fbM1.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
        assert(memcmp(fbS.depth, fbM1.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
        igfxgl_pipeline_free(&pFast);
        igfxgl_pipeline_free(&pRef);
    }

    /* 4. Round 8: Gouraud uniform-alpha specialization, steep-fog chunking & Montgomery edge cases */
    {
        static const float alphas[3] = { 0.0f, 0.5f, 1.0f };
        int useMorton, aIdx, fogCase;
        for (useMorton = 0; useMorton < 2; useMorton++) {
            for (aIdx = 0; aIdx < 3; aIdx++) {
                for (fogCase = 0; fogCase < 2; fogCase++) {
                    IGFXGL_VERT quad[4];
                    int32_t s, y0, y1;
                    float fa = alphas[aIdx];
                    memset(g_tex, 0, sizeof(g_tex));
                    g_tex[1].id = 1; g_tex[1].inUse = 1;
                    g_tex[1].wrapS = IGFXGL_REPEAT; g_tex[1].wrapT = IGFXGL_REPEAT;
                    g_tex[1].minFilter = IGFXGL_NEAREST; g_tex[1].magFilter = IGFXGL_NEAREST;
                    g_tex[1].isOpaqueAlpha = 1u;
                    g_tex[1].levels[0].pixels = texOpaque;
                    g_tex[1].levels[0].wrapPixels = NULL;
                    g_tex[1].levels[0].mortonPixels = useMorton ? mortonOpaque : NULL;
                    g_tex[1].levels[0].width = (uint32_t)DIM;
                    g_tex[1].levels[0].height = (uint32_t)DIM;
                    g_tex[1].levels[0].wMask = (uint32_t)(DIM - 1);
                    g_tex[1].levels[0].hMask = (uint32_t)(DIM - 1);
                    g_tex[1].levels[0].wShift = 6u;
                    g_tex[1].levels[0].isPow2 = 1;

                    igfxgl_pipeline_reset_batch(&p);
                    p.texEnable2D[0] = 1; p.boundTex[0] = 1; p.texEnvMode[0] = IGFXGL_MODULATE;
                    p.shadeModel = fogCase ? IGFXGL_FLAT : IGFXGL_SMOOTH;
                    p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
                    p.blendEnable = 1; p.blendSrc = IGFXGL_ONE; p.blendDst = IGFXGL_SRC_ALPHA;
                    p.fogEnable = fogCase;
                    p.fogMode = IGFXGL_LINEAR;
                    p.fogStart = 0.85f; p.fogEnd = 1.25f; /* steep varying fog across Z */
                    p.fogColor[0] = 0.15f; p.fogColor[1] = 0.45f; p.fogColor[2] = 0.85f;
                    p.mvStack[0][14] = -1.0f;
                    p.mvpDirty = 1; p.stateDirty = 1;

                    quad[0] = mk_v(-0.85f, -0.70f, -0.25f, 0.9f, 0.3f, 0.4f, fa, 0.0041f, 0.0041f);
                    quad[1] = mk_v( 0.85f, -0.70f,  0.35f, 0.3f, 0.9f, 0.5f, fa, 1.3041f, 0.0041f);
                    quad[2] = mk_v( 0.80f,  0.70f,  0.30f, 0.4f, 0.4f, 0.9f, fa, 1.3041f, 1.3041f);
                    quad[3] = mk_v(-0.80f,  0.70f, -0.20f, 0.8f, 0.8f, 0.2f, fa, 0.0041f, 1.3041f);
                    if (fogCase) {
                        int k;
                        for (k = 0; k < 4; k++) {
                            quad[k].color[0] = 0.85f; quad[k].color[1] = 0.65f; quad[k].color[2] = 0.90f;
                        }
                    }

                    igfxgl_pipeline_clear_fb(&p, &fbS, 0x4100u);
                    igfxgl_pipeline_clear_fb(&p, &fbM1, 0x4100u);
                    igfxgl_pipeline_clear_fb(&p, &fbM4, 0x4100u);
                    igfxgl_pipeline_clear_fb(&p, &fbMB32, 0x4100u);
                    igfxgl_pipeline_submit_prim(&p, &fbS, IGFXGL_QUADS, quad, 4);
                    igfxgl_raster_batch(&p, &fbS, 1);
                    igfxgl_raster_batch(&p, &fbM1, 1);
                    igfxgl_raster_batch(&p, &fbM4, 4);
                    igfxgl_pipeline_build_bins(&p, 0, H, 32);
                    for (s = 0; s < p.binNumStrips; s++) {
                        y0 = p.binYStart + s * p.binStripH;
                        y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                        igfxgl_raster_batch_bin(&p, &fbMB32, s, y0, y1);
                    }
                    assert(memcmp(fbM1.color, fbM4.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                    assert(memcmp(fbM1.depth, fbM4.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                    assert(memcmp(fbM1.color, fbMB32.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                    assert(memcmp(fbM1.depth, fbMB32.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                    assert_fb_depth_near(fbS.depth, fbM1.depth, (size_t)W * (size_t)H, 2u);
                    assert_fb_color_near(fbS.color, fbM1.color, (size_t)W * (size_t)H, 6);
                }
            }
        }

        /* Montgomery edge cases: horizontal edge + steep near-vertical edge + general triangle */
        {
            IGFXGL_VERT tris[9];
            int32_t s, y0, y1;
            igfxgl_pipeline_reset_batch(&p);
            p.texEnable2D[0] = 0; p.blendEnable = 0; p.fogEnable = 0;
            p.shadeModel = IGFXGL_SMOOTH;
            p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
            p.mvStack[0][14] = 0.0f; p.mvpDirty = 1; p.stateDirty = 1;
            tris[0] = mk_v(-0.8f, -0.5f, 0.2f, 1, 0, 0, 1, 0, 0);
            tris[1] = mk_v( 0.8f, -0.5f, 0.2f, 0, 1, 0, 1, 1, 0);
            tris[2] = mk_v( 0.0f,  0.6f, 0.1f, 0, 0, 1, 1, 0.5f, 1);
            tris[3] = mk_v(-0.2f, -0.8f, 0.15f, 1, 1, 0, 1, 0, 0);
            tris[4] = mk_v(-0.19f, 0.8f, 0.15f, 0, 1, 1, 1, 1, 0);
            tris[5] = mk_v( 0.4f,  0.0f, 0.25f, 1, 0, 1, 1, 0.5f, 1);
            tris[6] = mk_v(-0.6f, -0.3f, 0.3f, 0.8f, 0.2f, 0.4f, 1, 0, 0);
            tris[7] = mk_v( 0.5f, -0.1f, 0.1f, 0.2f, 0.9f, 0.5f, 1, 1, 0);
            tris[8] = mk_v(-0.1f,  0.7f, 0.2f, 0.3f, 0.3f, 0.9f, 1, 0.5f, 1);
            igfxgl_pipeline_clear_fb(&p, &fbS, 0x4100u);
            igfxgl_pipeline_clear_fb(&p, &fbM1, 0x4100u);
            igfxgl_pipeline_clear_fb(&p, &fbM4, 0x4100u);
            igfxgl_pipeline_submit_prim(&p, &fbS, IGFXGL_TRIANGLES, tris, 9);
            igfxgl_raster_batch(&p, &fbS, 1);
            igfxgl_raster_batch(&p, &fbM1, 4);
            igfxgl_pipeline_build_bins(&p, 0, H, 32);
            for (s = 0; s < p.binNumStrips; s++) {
                y0 = p.binYStart + s * p.binStripH;
                y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                igfxgl_raster_batch_bin(&p, &fbM4, s, y0, y1);
            }
            assert(memcmp(fbS.color, fbM1.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fbS.depth, fbM1.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fbS.color, fbM4.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fbS.depth, fbM4.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
        }
    }

    free(texOpaque);
    free(texAlpha);
    free(mortonOpaque);
    free(mortonAlpha);
    free_fb(&fbS);
    free_fb(&fbM1);
    free_fb(&fbM4);
    free_fb(&fbMB32);
    igfxgl_pipeline_free(&p);
}

static void test_round9_tri_batch_and_vfog_asm(void) {
    enum { W = 96, H = 96, DIM = 64 };
    uint32_t *texOpaque = (uint32_t *)malloc((size_t)DIM * (size_t)DIM * sizeof(uint32_t));
    uint32_t *texAlpha  = (uint32_t *)malloc((size_t)DIM * (size_t)DIM * sizeof(uint32_t));
    uint32_t *mortonOpaque = (uint32_t *)malloc((size_t)DIM * (size_t)DIM * sizeof(uint32_t));
    uint32_t *mortonAlpha  = (uint32_t *)malloc((size_t)DIM * (size_t)DIM * sizeof(uint32_t));
    IGFXGL_PIPELINE p, pd;
    IGFXGL_FB fbS, fbM1, fbM4, fbMB32, fbD;
    int x, y;
    assert(texOpaque && texAlpha && mortonOpaque && mortonAlpha);

    for (y = 0; y < DIM; y++) {
        uint32_t my = igfxgl_morton_part1by1((uint32_t)y) << 1;
        for (x = 0; x < DIM; x++) {
            uint32_t r = (uint32_t)((x * 4 + y * 3) & 0xFF);
            uint32_t g = (uint32_t)((y * 5 + 37) & 0xFF);
            uint32_t b = (uint32_t)(((x ^ y) * 7 + 19) & 0xFF);
            uint32_t a = (uint32_t)(((x + y) * 3 + 17) & 0xFF);
            uint32_t cO = 0xFF000000u | (r << 16) | (g << 8) | b;
            uint32_t cA = (a << 24) | (r << 16) | (g << 8) | b;
            uint32_t mi = my | igfxgl_morton_part1by1((uint32_t)x);
            texOpaque[y * DIM + x] = cO;
            texAlpha[y * DIM + x]  = cA;
            mortonOpaque[mi] = cO;
            mortonAlpha[mi]  = cA;
        }
    }

    init_fb(&fbS, W, H);    fbS.useMmx = 0;    fbS.useSse2 = 0;
    init_fb(&fbM1, W, H);   fbM1.useMmx = 1;   fbM1.useSse2 = 0;
    init_fb(&fbM4, W, H);   fbM4.useMmx = 1;   fbM4.useSse2 = 0;
    init_fb(&fbMB32, W, H); fbMB32.useMmx = 1; fbMB32.useSse2 = 0;
    init_fb(&fbD, W, H);    fbD.useMmx = 1;    fbD.useSse2 = 0;

    igfxgl_pipeline_init(&p);
    igfxgl_pipeline_init(&pd);
    p.useMmx = 1; p.useSse2 = 0; p.resolve_tex = mock_resolve_tex; p.directFb = NULL;
    pd.useMmx = 1; pd.useSse2 = 0; pd.resolve_tex = mock_resolve_tex; pd.directFb = &fbD;
    p.vpX = pd.vpX = 0; p.vpY = pd.vpY = 0; p.vpW = pd.vpW = W; p.vpH = pd.vpH = H;

    /* 1. 24 overlapping affine tris (> IGFXGL_MMX_TRI_BATCH_MAX=16) with mixed
     *    opaque / add / constA / blend7, Morton + Linear, partial & full Z-occlusion,
     *    odd/even widths 1..17 px — verify 1-band == 4-band == binned-32 == directFb == scalar */
    {
        int useMorton, i;
        for (useMorton = 0; useMorton < 2; useMorton++) {
            memset(g_tex, 0, sizeof(g_tex));
            g_tex[1].id = 1; g_tex[1].inUse = 1;
            g_tex[1].wrapS = IGFXGL_REPEAT; g_tex[1].wrapT = IGFXGL_REPEAT;
            g_tex[1].minFilter = IGFXGL_NEAREST; g_tex[1].magFilter = IGFXGL_NEAREST;
            g_tex[1].isOpaqueAlpha = 1u;
            g_tex[1].levels[0].pixels = texOpaque;
            g_tex[1].levels[0].mortonPixels = useMorton ? mortonOpaque : NULL;
            g_tex[1].levels[0].width = DIM; g_tex[1].levels[0].height = DIM;
            g_tex[1].levels[0].wMask = DIM - 1; g_tex[1].levels[0].hMask = DIM - 1;
            g_tex[1].levels[0].wShift = 6u; g_tex[1].levels[0].isPow2 = 1;

            g_tex[2] = g_tex[1];
            g_tex[2].id = 2;
            g_tex[2].isOpaqueAlpha = 0u;
            g_tex[2].levels[0].pixels = texAlpha;
            g_tex[2].levels[0].mortonPixels = useMorton ? mortonAlpha : NULL;

            igfxgl_pipeline_reset_batch(&p);
            igfxgl_pipeline_reset_batch(&pd);
            p.depthMask = pd.depthMask = 1;
            igfxgl_pipeline_clear_fb(&p, &fbS, 0x4100u);
            igfxgl_pipeline_clear_fb(&p, &fbM1, 0x4100u);
            igfxgl_pipeline_clear_fb(&p, &fbM4, 0x4100u);
            igfxgl_pipeline_clear_fb(&p, &fbMB32, 0x4100u);
            igfxgl_pipeline_clear_fb(&pd, &fbD, 0x4100u);

            fbM1.statTriStrips = 0u;
            fbM1.statMipPx[0] = fbM1.statMipPx[1] = fbM1.statMipPx[2] = fbM1.statMipPx[3] = 0u;

            for (i = 0; i < 24; i++) {
                int mode = i & 3; /* 0=opaque, 1=add(ca=255), 2=constA(ca=128), 3=blend7 */
                int rowI = i / 6;
                float cx = -0.55f + (float)(i % 6) * 0.21f;
                float cy = -0.55f + (float)rowI * 0.34f;
                /* Vary width across odd & even small spans (approx 2..20 px) */
                float hw = (float)(1 + (i % 9)) / ((float)W * 0.5f);
                float hh = (float)(4 + (i % 7)) / ((float)H * 0.5f);
                /* Alternate front/back Z so Z-test hits 30:/31:/32:/2: branches */
                float z0 = (i & 1) ? (0.35f - (float)(i % 5) * 0.04f)
                                   : (0.15f + (float)(i % 5) * 0.05f);
                float z1 = (i & 1) ? (0.12f + (float)(i % 4) * 0.06f)
                                   : (0.38f - (float)(i % 4) * 0.05f);
                float fa = (mode == 1) ? 1.0f : ((mode == 2) ? 0.5f : 0.7f);
                IGFXGL_VERT tri[3];

                p.texEnable2D[0] = pd.texEnable2D[0] = 1;
                p.boundTex[0] = pd.boundTex[0] = (mode == 3) ? 2u : 1u;
                p.texEnvMode[0] = pd.texEnvMode[0] = IGFXGL_MODULATE;
                p.shadeModel = pd.shadeModel = IGFXGL_FLAT;
                p.depthTest = pd.depthTest = 1;
                p.depthMask = pd.depthMask = 1;
                p.depthFunc = pd.depthFunc = IGFXGL_LESS;
                p.fogEnable = pd.fogEnable = 0;
                p.blendEnable = pd.blendEnable = (mode != 0) ? 1 : 0;
                p.blendSrc = pd.blendSrc = IGFXGL_ONE;
                p.blendDst = pd.blendDst = IGFXGL_SRC_ALPHA;
                p.mvStack[0][14] = 0.0f; pd.mvStack[0][14] = 0.0f;
                p.mvpDirty = pd.mvpDirty = 1;
                p.stateDirty = pd.stateDirty = 1;

                /* Alternate 2-left vs 1-left triangle orientation */
                if (i & 2) {
                    tri[0] = mk_v(cx - hw, cy - hh, z0, 0.9f, 0.6f, 0.4f, fa, 0.0041f + (float)i * 0.03f, 0.0041f);
                    tri[1] = mk_v(cx + hw, cy - hh * 0.4f, z1, 0.9f, 0.6f, 0.4f, fa, 0.8041f, 0.1041f);
                    tri[2] = mk_v(cx - hw * 0.2f, cy + hh, z0, 0.9f, 0.6f, 0.4f, fa, 0.4041f, 0.9041f);
                } else {
                    tri[0] = mk_v(cx + hw, cy - hh, z0, 0.4f, 0.8f, 0.9f, fa, 0.0041f, 0.0041f + (float)i * 0.02f);
                    tri[1] = mk_v(cx + hw * 0.3f, cy + hh, z1, 0.4f, 0.8f, 0.9f, fa, 0.9041f, 0.7041f);
                    tri[2] = mk_v(cx - hw, cy + hh * 0.2f, z0, 0.4f, 0.8f, 0.9f, fa, 0.2041f, 0.8041f);
                }
                igfxgl_pipeline_submit_prim(&p, &fbS, IGFXGL_TRIANGLES, tri, 3);
                igfxgl_pipeline_submit_prim(&pd, &fbD, IGFXGL_TRIANGLES, tri, 3);
            }

            igfxgl_raster_batch(&p, &fbS, 1);
            igfxgl_raster_batch(&p, &fbM1, 1);
            igfxgl_raster_batch(&p, &fbM4, 4);
            igfxgl_pipeline_build_bins(&p, 0, H, 32);
            {
                int32_t s, y0, y1;
                for (s = 0; s < p.binNumStrips; s++) {
                    y0 = p.binYStart + s * p.binStripH;
                    y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                    igfxgl_raster_batch_bin(&p, &fbMB32, s, y0, y1);
                }
            }
            assert(fbM1.stripTriStrips[0] >= 24u);
            assert(fbM1.stripMipPx[0][0] > 0u);
            assert(memcmp(fbM1.color, fbM4.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fbM1.depth, fbM4.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fbM1.color, fbMB32.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fbM1.depth, fbMB32.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fbM1.color, fbD.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fbM1.depth, fbD.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert_fb_depth_near(fbS.depth, fbM1.depth, (size_t)W * (size_t)H, 2u);
            assert_fb_color_near(fbS.color, fbM1.color, (size_t)W * (size_t)H, 6);
        }
    }

    /* 2. Mixed batch ordering: affine tri -> fallback untextured tri -> blend1 tri -> affine tri */
    {
        IGFXGL_VERT triA[3], triU[3], triB1[3], triA2[3];
        memset(g_tex, 0, sizeof(g_tex));
        g_tex[1].id = 1; g_tex[1].inUse = 1;
        g_tex[1].wrapS = IGFXGL_REPEAT; g_tex[1].wrapT = IGFXGL_REPEAT;
        g_tex[1].minFilter = IGFXGL_NEAREST; g_tex[1].magFilter = IGFXGL_NEAREST;
        g_tex[1].isOpaqueAlpha = 1u;
        g_tex[1].levels[0].pixels = texOpaque;
        g_tex[1].levels[0].mortonPixels = mortonOpaque;
        g_tex[1].levels[0].width = DIM; g_tex[1].levels[0].height = DIM;
        g_tex[1].levels[0].wMask = DIM - 1; g_tex[1].levels[0].hMask = DIM - 1;
        g_tex[1].levels[0].wShift = 6u; g_tex[1].levels[0].isPow2 = 1;

        igfxgl_pipeline_reset_batch(&p);
        igfxgl_pipeline_reset_batch(&pd);
        p.depthMask = pd.depthMask = 1;
        igfxgl_pipeline_clear_fb(&p, &fbM1, 0x4100u);
        igfxgl_pipeline_clear_fb(&p, &fbMB32, 0x4100u);
        igfxgl_pipeline_clear_fb(&pd, &fbD, 0x4100u);

        triA[0]  = mk_v(-0.4f, -0.4f, 0.5f, 1.0f, 1.0f, 1.0f, 1.0f, 0.0041f, 0.0041f);
        triA[1]  = mk_v( 0.4f, -0.4f, 0.5f, 1.0f, 1.0f, 1.0f, 1.0f, 0.8041f, 0.0041f);
        triA[2]  = mk_v( 0.0f,  0.4f, 0.5f, 1.0f, 1.0f, 1.0f, 1.0f, 0.4041f, 0.8041f);
        triU[0]  = mk_v(-0.3f, -0.3f, 0.3f, 0.2f, 0.9f, 0.3f, 1.0f, 0, 0);
        triU[1]  = mk_v( 0.3f, -0.3f, 0.3f, 0.2f, 0.9f, 0.3f, 1.0f, 0, 0);
        triU[2]  = mk_v( 0.0f,  0.3f, 0.3f, 0.2f, 0.9f, 0.3f, 1.0f, 0, 0);
        triB1[0] = mk_v(-0.2f, -0.2f, 0.2f, 0.9f, 0.2f, 0.2f, 0.5f, 0.0041f, 0.0041f);
        triB1[1] = mk_v( 0.2f, -0.2f, 0.2f, 0.9f, 0.2f, 0.2f, 0.5f, 0.5041f, 0.0041f);
        triB1[2] = mk_v( 0.0f,  0.2f, 0.2f, 0.9f, 0.2f, 0.2f, 0.5f, 0.2541f, 0.5041f);
        triA2[0] = mk_v(-0.25f, -0.1f, 0.25f, 0.8f, 0.8f, 0.9f, 1.0f, 0.1041f, 0.1041f);
        triA2[1] = mk_v( 0.25f, -0.1f, 0.25f, 0.8f, 0.8f, 0.9f, 1.0f, 0.9041f, 0.1041f);
        triA2[2] = mk_v( 0.0f,   0.35f, 0.25f, 0.8f, 0.8f, 0.9f, 1.0f, 0.5041f, 0.9041f);

        p.shadeModel = pd.shadeModel = IGFXGL_FLAT;
        p.depthTest = pd.depthTest = 1; p.depthMask = pd.depthMask = 1; p.depthFunc = pd.depthFunc = IGFXGL_LESS;
        p.fogEnable = pd.fogEnable = 0;
        p.mvStack[0][14] = 0.0f; pd.mvStack[0][14] = 0.0f; p.mvpDirty = pd.mvpDirty = 1;

        p.texEnable2D[0] = pd.texEnable2D[0] = 1; p.boundTex[0] = pd.boundTex[0] = 1;
        p.texEnvMode[0] = pd.texEnvMode[0] = IGFXGL_MODULATE;
        p.blendEnable = pd.blendEnable = 1; p.blendSrc = pd.blendSrc = IGFXGL_ONE; p.blendDst = pd.blendDst = IGFXGL_SRC_ALPHA;
        p.stateDirty = pd.stateDirty = 1;
        igfxgl_pipeline_submit_prim(&p, &fbM1, IGFXGL_TRIANGLES, triA, 3);
        igfxgl_pipeline_submit_prim(&pd, &fbD, IGFXGL_TRIANGLES, triA, 3);

        p.texEnable2D[0] = pd.texEnable2D[0] = 0; p.blendEnable = pd.blendEnable = 0;
        p.stateDirty = pd.stateDirty = 1;
        igfxgl_pipeline_submit_prim(&p, &fbM1, IGFXGL_TRIANGLES, triU, 3);
        igfxgl_pipeline_submit_prim(&pd, &fbD, IGFXGL_TRIANGLES, triU, 3);

        p.texEnable2D[0] = pd.texEnable2D[0] = 1; p.blendEnable = pd.blendEnable = 1;
        p.blendSrc = pd.blendSrc = IGFXGL_SRC_ALPHA; p.blendDst = pd.blendDst = IGFXGL_ONE_MINUS_SRC_ALPHA;
        p.stateDirty = pd.stateDirty = 1;
        igfxgl_pipeline_submit_prim(&p, &fbM1, IGFXGL_TRIANGLES, triB1, 3);
        igfxgl_pipeline_submit_prim(&pd, &fbD, IGFXGL_TRIANGLES, triB1, 3);

        p.blendSrc = pd.blendSrc = IGFXGL_ONE; p.blendDst = pd.blendDst = IGFXGL_SRC_ALPHA;
        p.stateDirty = pd.stateDirty = 1;
        igfxgl_pipeline_submit_prim(&p, &fbM1, IGFXGL_TRIANGLES, triA2, 3);
        igfxgl_pipeline_submit_prim(&pd, &fbD, IGFXGL_TRIANGLES, triA2, 3);

        igfxgl_raster_batch(&p, &fbM1, 1);
        igfxgl_pipeline_build_bins(&p, 0, H, 32);
        {
            int32_t s, y0, y1;
            for (s = 0; s < p.binNumStrips; s++) {
                y0 = p.binYStart + s * p.binStripH;
                y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                igfxgl_raster_batch_bin(&p, &fbMB32, s, y0, y1);
            }
        }
        assert(memcmp(fbM1.color, fbD.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
        assert(memcmp(fbM1.depth, fbD.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
        assert(memcmp(fbMB32.color, fbD.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
        assert(memcmp(fbMB32.depth, fbD.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    }

    /* 3. Whole-triangle VROW varying-fog (fogMode == 2) across Morton/Linear & opaque/add/constA/blend7 */
    {
        int useMorton, mode, steep;
        for (useMorton = 0; useMorton < 2; useMorton++) {
            for (mode = 0; mode < 4; mode++) {
                for (steep = 0; steep < 2; steep++) {
                    IGFXGL_VERT quad[4];
                    float fa = (mode == 1) ? 1.0f : ((mode == 2) ? 0.5f : 0.7f);
                    memset(g_tex, 0, sizeof(g_tex));
                    g_tex[1].id = 1; g_tex[1].inUse = 1;
                    g_tex[1].wrapS = IGFXGL_REPEAT; g_tex[1].wrapT = IGFXGL_REPEAT;
                    g_tex[1].minFilter = IGFXGL_NEAREST; g_tex[1].magFilter = IGFXGL_NEAREST;
                    g_tex[1].isOpaqueAlpha = (mode == 3) ? 0u : 1u;
                    g_tex[1].levels[0].pixels = (mode == 3) ? texAlpha : texOpaque;
                    g_tex[1].levels[0].mortonPixels = useMorton ? ((mode == 3) ? mortonAlpha : mortonOpaque) : NULL;
                    g_tex[1].levels[0].width = DIM; g_tex[1].levels[0].height = DIM;
                    g_tex[1].levels[0].wMask = DIM - 1; g_tex[1].levels[0].hMask = DIM - 1;
                    g_tex[1].levels[0].wShift = 6u; g_tex[1].levels[0].isPow2 = 1;

                    igfxgl_pipeline_reset_batch(&p);
                    p.texEnable2D[0] = 1; p.boundTex[0] = 1; p.texEnvMode[0] = IGFXGL_MODULATE;
                    p.shadeModel = IGFXGL_FLAT;
                    p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
                    p.blendEnable = (mode != 0) ? 1 : 0;
                    p.blendSrc = IGFXGL_ONE; p.blendDst = IGFXGL_SRC_ALPHA;
                    p.fogEnable = 1; p.fogMode = IGFXGL_LINEAR;
                    p.fogStart = steep ? 0.90f : 0.65f;
                    p.fogEnd   = steep ? 1.15f : 1.55f;
                    p.fogColor[0] = 0.2f; p.fogColor[1] = 0.4f; p.fogColor[2] = 0.8f;
                    p.mvStack[0][14] = -1.0f; p.mvpDirty = 1; p.stateDirty = 1;

                    quad[0] = mk_v(-0.8f, -0.7f, -0.25f, 0.85f, 0.7f, 0.9f, fa, 0.0041f, 0.0041f);
                    quad[1] = mk_v( 0.8f, -0.7f,  0.30f, 0.85f, 0.7f, 0.9f, fa, 1.2041f, 0.0041f);
                    quad[2] = mk_v( 0.75f, 0.7f,  0.25f, 0.85f, 0.7f, 0.9f, fa, 1.2041f, 1.2041f);
                    quad[3] = mk_v(-0.75f, 0.7f, -0.20f, 0.85f, 0.7f, 0.9f, fa, 0.0041f, 1.2041f);

                    igfxgl_pipeline_clear_fb(&p, &fbS, 0x4100u);
                    igfxgl_pipeline_clear_fb(&p, &fbM1, 0x4100u);
                    igfxgl_pipeline_clear_fb(&p, &fbMB32, 0x4100u);
                    igfxgl_pipeline_submit_prim(&p, &fbS, IGFXGL_QUADS, quad, 4);
                    igfxgl_raster_batch(&p, &fbS, 1);
                    igfxgl_raster_batch(&p, &fbM1, 1);
                    igfxgl_pipeline_build_bins(&p, 0, H, 32);
                    {
                        int32_t s, y0, y1;
                        for (s = 0; s < p.binNumStrips; s++) {
                            y0 = p.binYStart + s * p.binStripH;
                            y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                            igfxgl_raster_batch_bin(&p, &fbMB32, s, y0, y1);
                        }
                    }
                    assert(memcmp(fbM1.color, fbMB32.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                    assert(memcmp(fbM1.depth, fbMB32.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                    assert_fb_depth_near(fbS.depth, fbM1.depth, (size_t)W * (size_t)H, 2u);
                    assert_fb_color_near(fbS.color, fbM1.color, (size_t)W * (size_t)H, 6);
                }
            }
        }
    }

    free(texOpaque);
    free(texAlpha);
    free(mortonOpaque);
    free(mortonAlpha);
    free_fb(&fbS);
    free_fb(&fbM1);
    free_fb(&fbM4);
    free_fb(&fbMB32);
    free_fb(&fbD);
    igfxgl_pipeline_free(&p);
    igfxgl_pipeline_free(&pd);
}

static void test_round10_lin512_lin256_and_tight_cull(void) {
    enum { W = 96, H = 96 };
    uint32_t *tex512 = (uint32_t *)malloc(512u * 512u * sizeof(uint32_t));
    uint32_t *tex256 = (uint32_t *)malloc(256u * 256u * sizeof(uint32_t));
    IGFXGL_PIPELINE p, pd;
    IGFXGL_FB fbS, fbM1, fbM4, fbMB32, fbD;
    uint32_t x, y;
    assert(tex512 && tex256);

    for (y = 0u; y < 512u; y++) {
        for (x = 0u; x < 512u; x++) {
            uint32_t r = (x * 3u + y * 5u) & 0xFFu;
            uint32_t g = (x ^ (y * 2u)) & 0xFFu;
            uint32_t b = (x * 7u + y) & 0xFFu;
            tex512[y * 512u + x] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
    }
    for (y = 0u; y < 256u; y++) {
        for (x = 0u; x < 256u; x++) {
            uint32_t r = (x * 5u + y * 3u) & 0xFFu;
            uint32_t g = ((x * 3u) ^ y) & 0xFFu;
            uint32_t b = (x + y * 9u) & 0xFFu;
            tex256[y * 256u + x] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
    }

    init_fb(&fbS, W, H);    fbS.useMmx = 0;    fbS.useSse2 = 0;
    init_fb(&fbM1, W, H);   fbM1.useMmx = 1;   fbM1.useSse2 = 0;
    init_fb(&fbM4, W, H);   fbM4.useMmx = 1;   fbM4.useSse2 = 0;
    init_fb(&fbMB32, W, H); fbMB32.useMmx = 1; fbMB32.useSse2 = 0;
    init_fb(&fbD, W, H);    fbD.useMmx = 1;    fbD.useSse2 = 0;

    igfxgl_pipeline_init(&p);
    igfxgl_pipeline_init(&pd);
    p.useMmx = 1; p.useSse2 = 0; p.resolve_tex = mock_resolve_tex; p.directFb = NULL;
    pd.useMmx = 1; pd.useSse2 = 0; pd.resolve_tex = mock_resolve_tex; pd.directFb = &fbD;
    p.vpX = pd.vpX = 0; p.vpY = pd.vpY = 0; p.vpW = pd.vpW = W; p.vpH = pd.vpH = H;

    /* 1. lin512 and lin256 (mortonPixels==NULL), opaque & add, fogMode 0 & 2, large/neg wrapping UVs */
    {
        int szIdx, mode, fogCase;
        for (szIdx = 0; szIdx < 2; szIdx++) {
            uint32_t dim = szIdx ? 256u : 512u;
            uint32_t *pix = szIdx ? tex256 : tex512;
            uint8_t sh = szIdx ? 8u : 9u;
            for (mode = 0; mode < 2; mode++) {
                for (fogCase = 0; fogCase < 2; fogCase++) {
                    IGFXGL_VERT quad[4], occ[3];
                    memset(g_tex, 0, sizeof(g_tex));
                    g_tex[1].id = 1; g_tex[1].inUse = 1;
                    g_tex[1].wrapS = IGFXGL_REPEAT; g_tex[1].wrapT = IGFXGL_REPEAT;
                    g_tex[1].minFilter = IGFXGL_NEAREST; g_tex[1].magFilter = IGFXGL_NEAREST;
                    g_tex[1].isOpaqueAlpha = 1u;
                    g_tex[1].levels[0].pixels = pix;
                    g_tex[1].levels[0].mortonPixels = NULL;
                    g_tex[1].levels[0].width = dim; g_tex[1].levels[0].height = dim;
                    g_tex[1].levels[0].wMask = dim - 1u; g_tex[1].levels[0].hMask = dim - 1u;
                    g_tex[1].levels[0].wShift = sh; g_tex[1].levels[0].isPow2 = 1;

                    igfxgl_pipeline_reset_batch(&p);
                    igfxgl_pipeline_reset_batch(&pd);
                    p.texEnable2D[0] = pd.texEnable2D[0] = 1;
                    p.boundTex[0] = pd.boundTex[0] = 1;
                    p.texEnvMode[0] = pd.texEnvMode[0] = IGFXGL_MODULATE;
                    p.shadeModel = pd.shadeModel = IGFXGL_FLAT;
                    p.depthTest = pd.depthTest = 1;
                    p.depthMask = pd.depthMask = 1;
                    p.depthFunc = pd.depthFunc = IGFXGL_LESS;
                    p.blendEnable = pd.blendEnable = mode;
                    p.blendSrc = pd.blendSrc = IGFXGL_ONE;
                    p.blendDst = pd.blendDst = IGFXGL_SRC_ALPHA;
                    p.fogEnable = pd.fogEnable = fogCase;
                    p.fogMode = pd.fogMode = IGFXGL_LINEAR;
                    p.fogStart = pd.fogStart = 0.70f;
                    p.fogEnd = pd.fogEnd = 1.40f;
                    p.fogColor[0] = pd.fogColor[0] = 0.15f;
                    p.fogColor[1] = pd.fogColor[1] = 0.35f;
                    p.fogColor[2] = pd.fogColor[2] = 0.75f;
                    p.mvStack[0][14] = -1.0f; pd.mvStack[0][14] = -1.0f;
                    p.mvpDirty = pd.mvpDirty = 1;
                    p.stateDirty = pd.stateDirty = 1;

                    igfxgl_pipeline_clear_fb(&p, &fbS, 0x4100u);
                    igfxgl_pipeline_clear_fb(&p, &fbM1, 0x4100u);
                    igfxgl_pipeline_clear_fb(&p, &fbM4, 0x4100u);
                    igfxgl_pipeline_clear_fb(&p, &fbMB32, 0x4100u);
                    igfxgl_pipeline_clear_fb(&pd, &fbD, 0x4100u);

                    /* Occluder triangle in front (exercises Z-reject 30:/31:/32: inside lin512/lin256) */
                    occ[0] = mk_v(-0.45f, -0.35f, -0.20f, 0.7f, 0.8f, 0.9f, 1.0f, -10.5041f, -10.2041f);
                    occ[1] = mk_v( 0.40f, -0.25f, -0.10f, 0.7f, 0.8f, 0.9f, 1.0f,  10.9041f, -10.1041f);
                    occ[2] = mk_v(-0.05f,  0.45f, -0.15f, 0.7f, 0.8f, 0.9f, 1.0f,   0.1041f,  11.3041f);
                    /* Background quad spanning past +-10.0 UV */
                    quad[0] = mk_v(-0.80f, -0.75f,  0.25f, 0.9f, 0.7f, 0.6f, 1.0f, -11.1041f, -10.8041f);
                    quad[1] = mk_v( 0.80f, -0.75f, -0.25f, 0.9f, 0.7f, 0.6f, 1.0f,  12.2041f, -10.8041f);
                    quad[2] = mk_v( 0.77f,  0.75f,  0.15f, 0.9f, 0.7f, 0.6f, 1.0f,  12.2041f,  11.9041f);
                    quad[3] = mk_v(-0.77f,  0.75f,  0.30f, 0.9f, 0.7f, 0.6f, 1.0f, -11.1041f,  11.9041f);

                    igfxgl_pipeline_submit_prim(&p, &fbS, IGFXGL_TRIANGLES, occ, 3);
                    igfxgl_pipeline_submit_prim(&pd, &fbD, IGFXGL_TRIANGLES, occ, 3);
                    igfxgl_pipeline_submit_prim(&p, &fbS, IGFXGL_QUADS, quad, 4);
                    igfxgl_pipeline_submit_prim(&pd, &fbD, IGFXGL_QUADS, quad, 4);

                    igfxgl_raster_batch(&p, &fbS, 1);
                    igfxgl_raster_batch(&p, &fbM1, 1);
                    igfxgl_raster_batch(&p, &fbM4, 4);
                    igfxgl_pipeline_build_bins(&p, 0, H, 32);
                    {
                        int32_t s, y0, y1;
                        for (s = 0; s < p.binNumStrips; s++) {
                            y0 = p.binYStart + s * p.binStripH;
                            y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                            igfxgl_raster_batch_bin(&p, &fbMB32, s, y0, y1);
                        }
                    }
                    assert(memcmp(fbM1.color, fbM4.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                    assert(memcmp(fbM1.depth, fbM4.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                    assert(memcmp(fbM1.color, fbMB32.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                    assert(memcmp(fbM1.depth, fbMB32.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                    assert(memcmp(fbM1.color, fbD.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                    assert(memcmp(fbM1.depth, fbD.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                    assert_fb_depth_near(fbS.depth, fbM1.depth, (size_t)W * (size_t)H, 2u);
                    assert_fb_color_near(fbS.color, fbM1.color, (size_t)W * (size_t)H, 6);
                }
            }
        }
    }

    /* 2. Tight pixel-center culling & thin diagonal triangle with interior 0-px rows */
    {
        IGFXGL_VERT subTri[3], bndTri[3], thinTri[3];
        /* Convert screen coords (sx, sy) to NDC for vp=(0,0,96,96): sy = H - (ndcY*0.5+0.5)*H */
        float invH = 1.0f / (float)H;
        float invW = 1.0f / (float)W;
        float yA = 1.0f - 2.0f * (31.55f * invH);
        float yB = 1.0f - 2.0f * (32.45f * invH);
        float yC = 1.0f - 2.0f * (31.50f * invH);
        float yD = 1.0f - 2.0f * (32.00f * invH);

        igfxgl_pipeline_reset_batch(&p);
        igfxgl_pipeline_reset_batch(&pd);
        p.texEnable2D[0] = pd.texEnable2D[0] = 0;
        p.blendEnable = pd.blendEnable = 0;
        p.fogEnable = pd.fogEnable = 0;
        p.depthTest = pd.depthTest = 1;
        p.depthMask = pd.depthMask = 1;
        p.depthFunc = pd.depthFunc = IGFXGL_LESS;
        p.mvStack[0][14] = 0.0f; pd.mvStack[0][14] = 0.0f;
        p.mvpDirty = pd.mvpDirty = 1;
        p.stateDirty = pd.stateDirty = 1;

        /* Strictly between scanline centers 31.5 and 32.5 -> MUST cull (primCount == 0) */
        subTri[0] = mk_v(-0.5f, yA, 0.2f, 1, 0, 0, 1, 0, 0);
        subTri[1] = mk_v( 0.5f, yA, 0.2f, 1, 0, 0, 1, 0, 0);
        subTri[2] = mk_v( 0.0f, yB, 0.2f, 1, 0, 0, 1, 0, 0);
        igfxgl_pipeline_submit_prim(&p, &fbM1, IGFXGL_TRIANGLES, subTri, 3);
        assert(p.primCount == 0u);

        /* Exact boundary at y=31.5..32.0 & thin diagonal (1px wide across ~20 rows) */
        memset(g_tex, 0, sizeof(g_tex));
        g_tex[1].id = 1; g_tex[1].inUse = 1;
        g_tex[1].wrapS = IGFXGL_REPEAT; g_tex[1].wrapT = IGFXGL_REPEAT;
        g_tex[1].minFilter = IGFXGL_NEAREST; g_tex[1].magFilter = IGFXGL_NEAREST;
        g_tex[1].isOpaqueAlpha = 1u;
        g_tex[1].levels[0].pixels = tex256;
        g_tex[1].levels[0].mortonPixels = NULL;
        g_tex[1].levels[0].width = 256u; g_tex[1].levels[0].height = 256u;
        g_tex[1].levels[0].wMask = 255u; g_tex[1].levels[0].hMask = 255u;
        g_tex[1].levels[0].wShift = 8u; g_tex[1].levels[0].isPow2 = 1;

        p.texEnable2D[0] = pd.texEnable2D[0] = 1;
        p.boundTex[0] = pd.boundTex[0] = 1;
        p.texEnvMode[0] = pd.texEnvMode[0] = IGFXGL_REPLACE;
        p.shadeModel = pd.shadeModel = IGFXGL_FLAT;
        p.stateDirty = pd.stateDirty = 1;

        igfxgl_pipeline_clear_fb(&p, &fbS, 0x4100u);
        igfxgl_pipeline_clear_fb(&p, &fbM1, 0x4100u);
        igfxgl_pipeline_clear_fb(&p, &fbM4, 0x4100u);
        igfxgl_pipeline_clear_fb(&p, &fbMB32, 0x4100u);
        igfxgl_pipeline_clear_fb(&pd, &fbD, 0x4100u);

        bndTri[0] = mk_v(2.0f * (10.0f * invW) - 1.0f, yC, 0.2f, 1, 1, 1, 1, 0.0041f, 0.0041f);
        bndTri[1] = mk_v(2.0f * (30.0f * invW) - 1.0f, yC, 0.2f, 1, 1, 1, 1, 0.5041f, 0.0041f);
        bndTri[2] = mk_v(2.0f * (20.0f * invW) - 1.0f, yD, 0.2f, 1, 1, 1, 1, 0.2541f, 0.1041f);
        thinTri[0] = mk_v(2.0f * (12.0f * invW) - 1.0f, 1.0f - 2.0f * (10.0f * invH), 0.3f, 1, 1, 1, 1, 0.0041f, 0.0041f);
        thinTri[1] = mk_v(2.0f * (12.6f * invW) - 1.0f, 1.0f - 2.0f * (10.0f * invH), 0.3f, 1, 1, 1, 1, 0.0241f, 0.0041f);
        thinTri[2] = mk_v(2.0f * (38.0f * invW) - 1.0f, 1.0f - 2.0f * (34.0f * invH), 0.3f, 1, 1, 1, 1, 0.8041f, 0.8041f);

        igfxgl_pipeline_submit_prim(&p, &fbS, IGFXGL_TRIANGLES, bndTri, 3);
        igfxgl_pipeline_submit_prim(&pd, &fbD, IGFXGL_TRIANGLES, bndTri, 3);
        igfxgl_pipeline_submit_prim(&p, &fbS, IGFXGL_TRIANGLES, thinTri, 3);
        igfxgl_pipeline_submit_prim(&pd, &fbD, IGFXGL_TRIANGLES, thinTri, 3);

        igfxgl_raster_batch(&p, &fbS, 1);
        igfxgl_raster_batch(&p, &fbM1, 1);
        igfxgl_raster_batch(&p, &fbM4, 4);
        igfxgl_pipeline_build_bins(&p, 0, H, 32);
        {
            int32_t s, y0, y1;
            for (s = 0; s < p.binNumStrips; s++) {
                y0 = p.binYStart + s * p.binStripH;
                y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                igfxgl_raster_batch_bin(&p, &fbMB32, s, y0, y1);
            }
        }
        assert(memcmp(fbM1.color, fbM4.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
        assert(memcmp(fbM1.depth, fbM4.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
        assert(memcmp(fbM1.color, fbMB32.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
        assert(memcmp(fbM1.depth, fbMB32.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
        assert(memcmp(fbM1.color, fbD.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
        assert(memcmp(fbM1.depth, fbD.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
        assert_fb_depth_near(fbS.depth, fbM1.depth, (size_t)W * (size_t)H, 2u);
        assert_fb_color_near(fbS.color, fbM1.color, (size_t)W * (size_t)H, 6);
    }

    free(tex512);
    free(tex256);
    free_fb(&fbS);
    free_fb(&fbM1);
    free_fb(&fbM4);
    free_fb(&fbMB32);
    free_fb(&fbD);
    igfxgl_pipeline_free(&p);
    igfxgl_pipeline_free(&pd);
}

static void test_round11_pre_tri_and_small_mips(void) {
    enum { W = 96, H = 96 };
    uint32_t *tex512 = (uint32_t *)malloc(512u * 512u * sizeof(uint32_t));
    uint32_t *tex256 = (uint32_t *)malloc(256u * 256u * sizeof(uint32_t));
    uint32_t *tex128 = (uint32_t *)malloc(128u * 128u * sizeof(uint32_t));
    uint32_t *tex64  = (uint32_t *)malloc(64u * 64u * sizeof(uint32_t));
    uint32_t *tex64A = (uint32_t *)malloc(64u * 64u * sizeof(uint32_t));
    IGFXGL_PIPELINE p;
    IGFXGL_FB fbRef, fbPre, fbPre1;
    uint32_t x, y;
    const uint32_t dims[4] = { 512u, 256u, 128u, 64u };
    const uint8_t shifts[4] = { 9u, 8u, 7u, 6u };
    uint32_t *texPtrs[4];
    assert(tex512 && tex256 && tex128 && tex64 && tex64A);
    texPtrs[0] = tex512; texPtrs[1] = tex256; texPtrs[2] = tex128; texPtrs[3] = tex64;

    {
        int si;
        for (si = 0; si < 4; si++) {
            uint32_t d = dims[si];
            uint32_t *px = texPtrs[si];
            for (y = 0u; y < d; y++) {
                for (x = 0u; x < d; x++) {
                    uint32_t r = (x * 3u + y * 5u + (uint32_t)si * 17u) & 0xFFu;
                    uint32_t g = ((x * 2u) ^ (y * 3u)) & 0xFFu;
                    uint32_t b = (x + y * 7u) & 0xFFu;
                    px[y * d + x] = 0xFF000000u | (r << 16) | (g << 8) | b;
                }
            }
        }
        for (y = 0u; y < 64u; y++) {
            for (x = 0u; x < 64u; x++) {
                uint32_t a = ((x * 3u + y * 5u) & 0xFFu);
                uint32_t r = ((x * 7u) & 0xFFu);
                uint32_t g = ((y * 9u) & 0xFFu);
                uint32_t b = (((x ^ y) * 5u) & 0xFFu);
                tex64A[y * 64u + x] = (a << 24) | (r << 16) | (g << 8) | b;
            }
        }
    }

    init_fb(&fbRef, W, H);  fbRef.useMmx = 1;  fbRef.useSse2 = 0;
    init_fb(&fbPre, W, H);  fbPre.useMmx = 1;  fbPre.useSse2 = 0;
    init_fb(&fbPre1, W, H); fbPre1.useMmx = 1; fbPre1.useSse2 = 0;

    igfxgl_pipeline_init(&p);
    p.useMmx = 1; p.useSse2 = 0; p.resolve_tex = mock_resolve_tex; p.directFb = NULL;
    p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;

    /* 1. Bit-exact preTrisValid=0 vs preTrisValid=1 (binned & 1-band) across 512/256/128/64,
     *    opaque & blend7->add, IDENT_COMB (REPLACE) vs MODULATE, fog 0/1/2(gentle)/2(steep),
     *    angled + flat-top + flat-bottom horizontal-edge tris, partial & full Z-occlusion,
     *    multi-strip spanning across y=32 and y=64. */
    {
        int si, mode, envCase, fogCase;
        for (si = 0; si < 4; si++) {
            uint32_t d = dims[si];
            uint8_t sh = shifts[si];
            for (mode = 0; mode < 2; mode++) {
                for (envCase = 0; envCase < 2; envCase++) {
                    for (fogCase = 0; fogCase < 4; fogCase++) {
                        IGFXGL_VERT occ[3], flatTop[3], flatBot[3], ang[3], fullOcc[3], oddTri[3];
                        int32_t s, y0, y1;
                        memset(g_tex, 0, sizeof(g_tex));
                        g_tex[1].id = 1; g_tex[1].inUse = 1;
                        g_tex[1].wrapS = IGFXGL_REPEAT; g_tex[1].wrapT = IGFXGL_REPEAT;
                        g_tex[1].minFilter = IGFXGL_NEAREST; g_tex[1].magFilter = IGFXGL_NEAREST;
                        g_tex[1].isOpaqueAlpha = 1u;
                        g_tex[1].levels[0].pixels = texPtrs[si];
                        g_tex[1].levels[0].mortonPixels = NULL;
                        g_tex[1].levels[0].width = d; g_tex[1].levels[0].height = d;
                        g_tex[1].levels[0].wMask = d - 1u; g_tex[1].levels[0].hMask = d - 1u;
                        g_tex[1].levels[0].wShift = sh; g_tex[1].levels[0].isPow2 = 1;

                        igfxgl_pipeline_reset_batch(&p);
                        p.texEnable2D[0] = 1; p.boundTex[0] = 1;
                        p.texEnvMode[0] = envCase ? IGFXGL_MODULATE : IGFXGL_REPLACE;
                        p.shadeModel = IGFXGL_FLAT;
                        p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
                        p.blendEnable = mode;
                        p.blendSrc = IGFXGL_ONE; p.blendDst = IGFXGL_SRC_ALPHA;
                        p.fogEnable = (fogCase > 0) ? 1 : 0;
                        p.fogMode = IGFXGL_LINEAR;
                        if (fogCase == 1) { p.fogStart = 0.0f; p.fogEnd = 10.0f; }
                        else if (fogCase == 2) { p.fogStart = 0.50f; p.fogEnd = 2.00f; }
                        else { p.fogStart = 0.85f; p.fogEnd = 1.15f; }
                        p.fogColor[0] = 0.2f; p.fogColor[1] = 0.45f; p.fogColor[2] = 0.8f;
                        p.mvStack[0][14] = -1.0f; p.mvpDirty = 1; p.stateDirty = 1;

                        igfxgl_pipeline_clear_fb(&p, &fbRef, 0x4100u);
                        igfxgl_pipeline_clear_fb(&p, &fbPre, 0x4100u);
                        igfxgl_pipeline_clear_fb(&p, &fbPre1, 0x4100u);

                        /* Front occluder */
                        occ[0] = mk_v(-0.40f, -0.45f, -0.15f, 0.7f, 0.8f, 0.9f, 1.0f, 0.0041f, 0.0041f);
                        occ[1] = mk_v( 0.45f, -0.35f, -0.10f, 0.7f, 0.8f, 0.9f, 1.0f, 1.1041f, 0.0041f);
                        occ[2] = mk_v( 0.00f,  0.50f, -0.12f, 0.7f, 0.8f, 0.9f, 1.0f, 0.5041f, 1.1041f);
                        /* Flat-top horizontal edge (b > 0 in CCW screen coords) spanning y=32 */
                        flatTop[0] = mk_v(-0.75f,  0.55f,  0.10f, 0.8f, 0.6f, 0.5f, 1.0f, -2.1041f, 0.0041f);
                        flatTop[1] = mk_v( 0.75f,  0.55f,  0.20f, 0.8f, 0.6f, 0.5f, 1.0f,  2.2041f, 0.0041f);
                        flatTop[2] = mk_v( 0.10f, -0.65f,  0.05f, 0.8f, 0.6f, 0.5f, 1.0f,  0.3041f, 2.3041f);
                        /* Flat-bottom horizontal edge (b < 0 in CCW screen coords) spanning y=64 */
                        flatBot[0] = mk_v(-0.70f, -0.60f,  0.15f, 0.6f, 0.9f, 0.7f, 1.0f, 0.0041f, -1.5041f);
                        flatBot[1] = mk_v( 0.70f, -0.60f, -0.05f, 0.6f, 0.9f, 0.7f, 1.0f, 1.8041f, -1.5041f);
                        flatBot[2] = mk_v(-0.15f,  0.70f,  0.25f, 0.6f, 0.9f, 0.7f, 1.0f, 0.2041f,  1.9041f);
                        /* General angled tri with partial occlusion and odd/even widths */
                        ang[0] = mk_v(-0.82f, -0.10f,  0.05f, 0.9f, 0.7f, 0.8f, 1.0f, 0.1041f, 0.2041f);
                        ang[1] = mk_v( 0.82f,  0.35f, -0.20f, 0.9f, 0.7f, 0.8f, 1.0f, 1.7041f, 0.9041f);
                        ang[2] = mk_v(-0.10f,  0.80f,  0.10f, 0.9f, 0.7f, 0.8f, 1.0f, 0.4041f, 1.6041f);
                        /* Completely occluded tri behind occ (exercises 32: fast-skip loop) */
                        fullOcc[0] = mk_v(-0.18f, -0.18f, 0.40f, 0.5f, 0.5f, 0.5f, 1.0f, 0.0041f, 0.0041f);
                        fullOcc[1] = mk_v( 0.18f, -0.15f, 0.40f, 0.5f, 0.5f, 0.5f, 1.0f, 0.9041f, 0.0041f);
                        fullOcc[2] = mk_v( 0.00f,  0.15f, 0.40f, 0.5f, 0.5f, 0.5f, 1.0f, 0.4541f, 0.9041f);
                        /* 1-pixel/odd tail edge triangle */
                        oddTri[0] = mk_v( 0.50f, -0.50f, -0.25f, 0.8f, 0.8f, 0.9f, 1.0f, 0.1041f, 0.1041f);
                        oddTri[1] = mk_v( 0.57f, -0.45f, -0.25f, 0.8f, 0.8f, 0.9f, 1.0f, 0.4041f, 0.1041f);
                        oddTri[2] = mk_v( 0.53f, -0.10f, -0.25f, 0.8f, 0.8f, 0.9f, 1.0f, 0.2541f, 0.7041f);

                        igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_TRIANGLES, occ, 3);
                        igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_TRIANGLES, flatTop, 3);
                        igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_TRIANGLES, flatBot, 3);
                        igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_TRIANGLES, ang, 3);
                        igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_TRIANGLES, fullOcc, 3);
                        igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_TRIANGLES, oddTri, 3);

                        /* Reference: preTrisValid = 0 */
                        p.preTrisValid = 0;
                        igfxgl_pipeline_build_bins(&p, 0, H, 32);
                        for (s = 0; s < p.binNumStrips; s++) {
                            y0 = p.binYStart + s * p.binStripH;
                            y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                            igfxgl_raster_batch_bin(&p, &fbRef, s, y0, y1);
                        }

                        /* Test: preTrisValid = 1 (binned-32 and 1-band) */
                        assert(igfxgl_pipeline_ensure_pre_tris(&p, p.primCount));
                        igfxgl_pre_setup_tris_range(&p, &fbPre, 0u, p.primCount);
                        p.preTrisValid = 1;
                        igfxgl_pipeline_build_bins(&p, 0, H, 32);
                        for (s = 0; s < p.binNumStrips; s++) {
                            y0 = p.binYStart + s * p.binStripH;
                            y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                            igfxgl_raster_batch_bin(&p, &fbPre, s, y0, y1);
                        }
                        igfxgl_raster_batch_band(&p, &fbPre1, 0, H);

                        if (fogCase == 0) {
                            assert(memcmp(fbRef.color, fbPre.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                            assert(memcmp(fbRef.color, fbPre1.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                        } else {
                            assert_fb_color_near(fbRef.color, fbPre.color, (size_t)W * (size_t)H, 6);
                            assert_fb_color_near(fbRef.color, fbPre1.color, (size_t)W * (size_t)H, 6);
                        }
                        assert(memcmp(fbRef.depth, fbPre.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                        assert(memcmp(fbRef.depth, fbPre1.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                    }
                }
            }
        }
    }

    /* 2. Mixed batch with PRE_TRI -> Gouraud/bilinear fallback -> PRE_TRI (emms safety) */
    {
        IGFXGL_VERT triP1[3], triG[3], triB[3], triP2[3];
        int32_t s, y0, y1;
        memset(g_tex, 0, sizeof(g_tex));
        g_tex[1].id = 1; g_tex[1].inUse = 1;
        g_tex[1].wrapS = IGFXGL_REPEAT; g_tex[1].wrapT = IGFXGL_REPEAT;
        g_tex[1].minFilter = IGFXGL_NEAREST; g_tex[1].magFilter = IGFXGL_NEAREST;
        g_tex[1].isOpaqueAlpha = 1u;
        g_tex[1].levels[0].pixels = tex256;
        g_tex[1].levels[0].mortonPixels = NULL;
        g_tex[1].levels[0].width = 256u; g_tex[1].levels[0].height = 256u;
        g_tex[1].levels[0].wMask = 255u; g_tex[1].levels[0].hMask = 255u;
        g_tex[1].levels[0].wShift = 8u; g_tex[1].levels[0].isPow2 = 1;

        g_tex[2] = g_tex[1];
        g_tex[2].id = 2;
        g_tex[2].minFilter = IGFXGL_LINEAR; g_tex[2].magFilter = IGFXGL_LINEAR;
        g_tex[2].isOpaqueAlpha = 0u;
        g_tex[2].levels[0].pixels = tex64A;
        g_tex[2].levels[0].width = 64u; g_tex[2].levels[0].height = 64u;
        g_tex[2].levels[0].wMask = 63u; g_tex[2].levels[0].hMask = 63u;
        g_tex[2].levels[0].wShift = 6u;

        igfxgl_pipeline_reset_batch(&p);
        p.depthMask = 1;
        igfxgl_pipeline_clear_fb(&p, &fbRef, 0x4100u);
        igfxgl_pipeline_clear_fb(&p, &fbPre, 0x4100u);

        triP1[0] = mk_v(-0.6f, -0.5f, 0.3f, 1, 1, 1, 1, 0.0041f, 0.0041f);
        triP1[1] = mk_v( 0.6f, -0.5f, 0.3f, 1, 1, 1, 1, 1.0041f, 0.0041f);
        triP1[2] = mk_v( 0.0f,  0.6f, 0.3f, 1, 1, 1, 1, 0.5041f, 1.0041f);

        triG[0]  = mk_v(-0.4f, -0.3f, 0.2f, 1.0f, 0.2f, 0.2f, 1.0f, 0.0041f, 0.0041f);
        triG[1]  = mk_v( 0.4f, -0.3f, 0.2f, 0.2f, 1.0f, 0.2f, 1.0f, 0.8041f, 0.0041f);
        triG[2]  = mk_v( 0.0f,  0.4f, 0.2f, 0.2f, 0.2f, 1.0f, 1.0f, 0.4041f, 0.8041f);

        triB[0]  = mk_v(-0.3f, -0.2f, 0.1f, 0.9f, 0.8f, 0.7f, 0.6f, 0.0041f, 0.0041f);
        triB[1]  = mk_v( 0.3f, -0.2f, 0.1f, 0.9f, 0.8f, 0.7f, 0.6f, 0.7041f, 0.0041f);
        triB[2]  = mk_v( 0.0f,  0.35f, 0.1f, 0.9f, 0.8f, 0.7f, 0.6f, 0.3541f, 0.7041f);

        triP2[0] = mk_v(-0.25f, -0.45f, 0.05f, 0.9f, 0.9f, 0.9f, 1.0f, 0.2041f, 0.2041f);
        triP2[1] = mk_v( 0.25f, -0.45f, 0.05f, 0.9f, 0.9f, 0.9f, 1.0f, 0.9041f, 0.2041f);
        triP2[2] = mk_v( 0.0f,   0.25f, 0.05f, 0.9f, 0.9f, 0.9f, 1.0f, 0.5541f, 0.9041f);

        p.mvStack[0][14] = 0.0f; p.mvpDirty = 1;
        p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS; p.fogEnable = 0;

        p.texEnable2D[0] = 1; p.boundTex[0] = 1; p.texEnvMode[0] = IGFXGL_REPLACE;
        p.shadeModel = IGFXGL_FLAT; p.blendEnable = 0; p.stateDirty = 1;
        igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_TRIANGLES, triP1, 3);

        p.texEnable2D[0] = 1; p.boundTex[0] = 1; p.texEnvMode[0] = IGFXGL_MODULATE;
        p.shadeModel = IGFXGL_SMOOTH; p.blendEnable = 0; p.stateDirty = 1;
        igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_TRIANGLES, triG, 3);

        p.texEnable2D[0] = 1; p.boundTex[0] = 2; p.texEnvMode[0] = IGFXGL_MODULATE;
        p.shadeModel = IGFXGL_FLAT; p.blendEnable = 1;
        p.blendSrc = IGFXGL_ONE; p.blendDst = IGFXGL_SRC_ALPHA; p.stateDirty = 1;
        igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_TRIANGLES, triB, 3);

        p.texEnable2D[0] = 1; p.boundTex[0] = 1; p.texEnvMode[0] = IGFXGL_MODULATE;
        p.shadeModel = IGFXGL_FLAT; p.blendEnable = 1;
        p.blendSrc = IGFXGL_ONE; p.blendDst = IGFXGL_SRC_ALPHA; p.stateDirty = 1;
        igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_TRIANGLES, triP2, 3);

        p.preTrisValid = 0;
        igfxgl_pipeline_build_bins(&p, 0, H, 32);
        for (s = 0; s < p.binNumStrips; s++) {
            y0 = p.binYStart + s * p.binStripH;
            y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
            igfxgl_raster_batch_bin(&p, &fbRef, s, y0, y1);
        }

        assert(igfxgl_pipeline_ensure_pre_tris(&p, p.primCount));
        igfxgl_pre_setup_tris_range(&p, &fbPre, 0u, p.primCount);
        p.preTrisValid = 1;
        igfxgl_pipeline_build_bins(&p, 0, H, 32);
        for (s = 0; s < p.binNumStrips; s++) {
            y0 = p.binYStart + s * p.binStripH;
            y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
            igfxgl_raster_batch_bin(&p, &fbPre, s, y0, y1);
        }

        assert(memcmp(fbRef.color, fbPre.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
        assert(memcmp(fbRef.depth, fbPre.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    }

    free(tex512);
    free(tex256);
    free(tex128);
    free(tex64);
    free(tex64A);
    free_fb(&fbRef);
    free_fb(&fbPre);
    free_fb(&fbPre1);
    igfxgl_pipeline_free(&p);
}

static void test_round12_occluded_skip_and_small_nc(void) {
    enum { W = 96, H = 96 };
    uint32_t *tex128 = (uint32_t *)malloc(128u * 128u * sizeof(uint32_t));
    uint32_t *tex64  = (uint32_t *)malloc(64u * 64u * sizeof(uint32_t));
    IGFXGL_PIPELINE p;
    IGFXGL_FB fbRef, fbPre;
    uint32_t x, y;
    assert(tex128 && tex64);

    for (y = 0u; y < 128u; y++) {
        for (x = 0u; x < 128u; x++) {
            uint32_t r = (x * 5u + y * 3u) & 0xFFu;
            uint32_t g = ((x ^ (y * 3u)) * 2u) & 0xFFu;
            uint32_t b = (x * 3u + y * 7u) & 0xFFu;
            tex128[y * 128u + x] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
    }
    for (y = 0u; y < 64u; y++) {
        for (x = 0u; x < 64u; x++) {
            uint32_t r = (x * 7u + y * 5u) & 0xFFu;
            uint32_t g = ((x * 3u) ^ (y * 5u)) & 0xFFu;
            uint32_t b = (x + y * 11u) & 0xFFu;
            tex64[y * 64u + x] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
    }

    init_fb(&fbRef, W, H); fbRef.useMmx = 1; fbRef.useSse2 = 0;
    init_fb(&fbPre, W, H); fbPre.useMmx = 1; fbPre.useSse2 = 0;
    igfxgl_pipeline_init(&p);
    p.useMmx = 1; p.useSse2 = 0; p.resolve_tex = mock_resolve_tex; p.directFb = NULL;
    p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;

    /* 1. lin128_nc & lin64_nc (REPLACE, no fog) opaque + add with long occluded spans (320:/321:/322:/329:) */
    {
        int si, mode;
        for (si = 0; si < 2; si++) {
            uint32_t d = si ? 64u : 128u;
            uint8_t sh = si ? 6u : 7u;
            uint32_t *pix = si ? tex64 : tex128;
            for (mode = 0; mode < 2; mode++) {
                IGFXGL_VERT bg[4], bgOdd[4];
                int32_t s, y0, y1, rx, ry;
                memset(g_tex, 0, sizeof(g_tex));
                g_tex[1].id = 1; g_tex[1].inUse = 1;
                g_tex[1].wrapS = IGFXGL_REPEAT; g_tex[1].wrapT = IGFXGL_REPEAT;
                g_tex[1].minFilter = IGFXGL_NEAREST; g_tex[1].magFilter = IGFXGL_NEAREST;
                g_tex[1].isOpaqueAlpha = 1u;
                g_tex[1].levels[0].pixels = pix;
                g_tex[1].levels[0].mortonPixels = NULL;
                g_tex[1].levels[0].width = d; g_tex[1].levels[0].height = d;
                g_tex[1].levels[0].wMask = d - 1u; g_tex[1].levels[0].hMask = d - 1u;
                g_tex[1].levels[0].wShift = sh; g_tex[1].levels[0].isPow2 = 1;

                igfxgl_pipeline_reset_batch(&p);
                p.texEnable2D[0] = 1; p.boundTex[0] = 1;
                p.texEnvMode[0] = IGFXGL_REPLACE;
                p.shadeModel = IGFXGL_FLAT;
                p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
                p.blendEnable = mode;
                p.blendSrc = IGFXGL_ONE; p.blendDst = IGFXGL_SRC_ALPHA;
                p.fogEnable = 0;
                p.mvStack[0][14] = -1.0f; p.mvpDirty = 1; p.stateDirty = 1;

                igfxgl_pipeline_clear_fb(&p, &fbRef, 0x4100u);
                igfxgl_pipeline_clear_fb(&p, &fbPre, 0x4100u);
                /* Pre-populate Z-buffer with occluded strips:
                 * - rows 12..24 fully occluded across x=12..78 (hits 320: -> 329:)
                 * - rows 28..44 occluded in middle x=20..56 (even exit -> 321:) and x=21..55 (odd exit -> 322:)
                 */
                for (ry = 12; ry < 24; ry++) {
                    for (rx = 12; rx < 78; rx++) {
                        fbRef.depth[ry * W + rx] = 0x00100000u;
                        fbPre.depth[ry * W + rx] = 0x00100000u;
                    }
                }
                for (ry = 28; ry < 44; ry++) {
                    int xEnd = (ry & 1) ? 55 : 56;
                    for (rx = 20; rx < xEnd; rx++) {
                        fbRef.depth[ry * W + rx] = 0x00100000u;
                        fbPre.depth[ry * W + rx] = 0x00100000u;
                    }
                }
                memset(fbPre.stripSampZTot, 0, sizeof(fbPre.stripSampZTot));
                memset(fbPre.stripSampZRej, 0, sizeof(fbPre.stripSampZRej));

                /* Even-ish large quad covering occluded and unoccluded regions */
                bg[0] = mk_v(-0.80f, -0.78f, 0.25f, 1, 1, 1, 1, -1.2041f, -0.8041f);
                bg[1] = mk_v( 0.80f, -0.78f, 0.25f, 1, 1, 1, 1,  2.4041f, -0.8041f);
                bg[2] = mk_v( 0.78f,  0.78f, 0.25f, 1, 1, 1, 1,  2.4041f,  2.1041f);
                bg[3] = mk_v(-0.78f,  0.78f, 0.25f, 1, 1, 1, 1, -1.2041f,  2.1041f);
                /* Odd-width narrow quad inside fully occluded region -> hits 320: -> 329: + tail */
                bgOdd[0] = mk_v(-0.52f,  0.50f, 0.30f, 1, 1, 1, 1, 0.1041f, 0.1041f);
                bgOdd[1] = mk_v( 0.21f,  0.50f, 0.30f, 1, 1, 1, 1, 1.3041f, 0.1041f);
                bgOdd[2] = mk_v( 0.21f,  0.72f, 0.30f, 1, 1, 1, 1, 1.3041f, 1.1041f);
                bgOdd[3] = mk_v(-0.52f,  0.72f, 0.30f, 1, 1, 1, 1, 0.1041f, 1.1041f);

                igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_QUADS, bg, 4);
                igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_QUADS, bgOdd, 4);

                p.preTrisValid = 0;
                igfxgl_pipeline_build_bins(&p, 0, H, 32);
                for (s = 0; s < p.binNumStrips; s++) {
                    y0 = p.binYStart + s * p.binStripH;
                    y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                    igfxgl_raster_batch_bin(&p, &fbRef, s, y0, y1);
                }

                assert(igfxgl_pipeline_ensure_pre_tris(&p, p.primCount));
                igfxgl_pre_setup_tris_range(&p, &fbPre, 0u, p.primCount);
                p.preTrisValid = 1;
                igfxgl_pipeline_build_bins(&p, 0, H, 32);
                for (s = 0; s < p.binNumStrips; s++) {
                    y0 = p.binYStart + s * p.binStripH;
                    y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                    igfxgl_raster_batch_bin(&p, &fbPre, s, y0, y1);
                }

                assert(memcmp(fbRef.color, fbPre.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                assert(memcmp(fbRef.depth, fbPre.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                assert(fbPre.stripSampZTot[0] > 0u);
                assert(fbPre.stripSampZRej[0] > 0u);
                assert(fbPre.stripSampZRej[0] <= fbPre.stripSampZTot[0]);
            }
        }
    }

    /* 2. Tall diagonal triangle spanning 3 strips (y=0..96) with gentle fog -> strip-level promotion */
    {
        IGFXGL_VERT diag[3];
        int32_t s, y0, y1;
        memset(g_tex, 0, sizeof(g_tex));
        g_tex[1].id = 1; g_tex[1].inUse = 1;
        g_tex[1].wrapS = IGFXGL_REPEAT; g_tex[1].wrapT = IGFXGL_REPEAT;
        g_tex[1].minFilter = IGFXGL_NEAREST; g_tex[1].magFilter = IGFXGL_NEAREST;
        g_tex[1].isOpaqueAlpha = 1u;
        g_tex[1].levels[0].pixels = tex64;
        g_tex[1].levels[0].mortonPixels = NULL;
        g_tex[1].levels[0].width = 64u; g_tex[1].levels[0].height = 64u;
        g_tex[1].levels[0].wMask = 63u; g_tex[1].levels[0].hMask = 63u;
        g_tex[1].levels[0].wShift = 6u; g_tex[1].levels[0].isPow2 = 1;

        igfxgl_pipeline_reset_batch(&p);
        p.texEnable2D[0] = 1; p.boundTex[0] = 1;
        p.texEnvMode[0] = IGFXGL_MODULATE;
        p.shadeModel = IGFXGL_FLAT;
        p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
        p.blendEnable = 0;
        p.fogEnable = 1; p.fogMode = IGFXGL_LINEAR;
        p.fogStart = 0.0f; p.fogEnd = 8.0f;
        p.fogColor[0] = 0.25f; p.fogColor[1] = 0.5f; p.fogColor[2] = 0.75f;
        p.mvStack[0][14] = -0.5f; p.mvpDirty = 1; p.stateDirty = 1;

        igfxgl_pipeline_clear_fb(&p, &fbRef, 0x4100u);
        igfxgl_pipeline_clear_fb(&p, &fbPre, 0x4100u);
        memset(fbPre.stripVfogProm, 0, sizeof(fbPre.stripVfogProm));
        memset(fbPre.stripVfogVrow, 0, sizeof(fbPre.stripVfogVrow));

        diag[0] = mk_v(-0.85f,  0.95f, -0.45f, 0.9f, 0.8f, 0.7f, 1.0f, 0.0041f, 0.0041f);
        diag[1] = mk_v(-0.65f,  0.95f, -0.43f, 0.9f, 0.8f, 0.7f, 1.0f, 0.3041f, 0.0041f);
        diag[2] = mk_v( 0.85f, -0.95f,  0.05f, 0.9f, 0.8f, 0.7f, 1.0f, 1.2041f, 1.5041f);
        igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_TRIANGLES, diag, 3);

        p.preTrisValid = 0;
        igfxgl_pipeline_build_bins(&p, 0, H, 32);
        for (s = 0; s < p.binNumStrips; s++) {
            y0 = p.binYStart + s * p.binStripH;
            y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
            igfxgl_raster_batch_bin(&p, &fbRef, s, y0, y1);
        }

        assert(igfxgl_pipeline_ensure_pre_tris(&p, p.primCount));
        igfxgl_pre_setup_tris_range(&p, &fbPre, 0u, p.primCount);
        p.preTrisValid = 1;
        igfxgl_pipeline_build_bins(&p, 0, H, 32);
        for (s = 0; s < p.binNumStrips; s++) {
            y0 = p.binYStart + s * p.binStripH;
            y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
            igfxgl_raster_batch_bin(&p, &fbPre, s, y0, y1);
        }

        assert_fb_color_near(fbRef.color, fbPre.color, (size_t)W * (size_t)H, 6);
        assert(memcmp(fbRef.depth, fbPre.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
        assert(fbPre.stripVfogProm[0] + fbPre.stripVfogProm[1] + fbPre.stripVfogProm[2] > 0u);
    }

    free(tex128);
    free(tex64);
    free_fb(&fbRef);
    free_fb(&fbPre);
    igfxgl_pipeline_free(&p);
}

static void test_round13_branchless_add_and_fast_stepper(void) {
    enum { W = 96, H = 96 };
    uint32_t *tex512 = (uint32_t *)malloc(512u * 512u * sizeof(uint32_t));
    uint32_t *tex256 = (uint32_t *)malloc(256u * 256u * sizeof(uint32_t));
    uint32_t *tex128 = (uint32_t *)malloc(128u * 128u * sizeof(uint32_t));
    uint32_t *tex64  = (uint32_t *)malloc(64u * 64u * sizeof(uint32_t));
    IGFXGL_PIPELINE p;
    IGFXGL_FB fbRef, fbPre, fbPre1;
    uint32_t x, y;
    assert(tex512 && tex256 && tex128 && tex64);

    for (y = 0u; y < 512u; y++) {
        for (x = 0u; x < 512u; x++) {
            uint32_t r = (x * 3u + y * 5u) & 0x7Fu;
            uint32_t g = ((x ^ (y * 3u)) * 2u) & 0x7Fu;
            uint32_t b = (x * 5u + y * 7u) & 0x7Fu;
            tex512[y * 512u + x] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
    }
    for (y = 0u; y < 256u; y++) {
        for (x = 0u; x < 256u; x++) {
            uint32_t r = (x * 5u + y * 3u) & 0x7Fu;
            uint32_t g = ((x * 3u) ^ y) & 0x7Fu;
            uint32_t b = (x + y * 9u) & 0x7Fu;
            tex256[y * 256u + x] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
    }
    for (y = 0u; y < 128u; y++) {
        for (x = 0u; x < 128u; x++) {
            uint32_t r = (x * 7u + y * 3u) & 0x7Fu;
            uint32_t g = ((x ^ y) * 3u) & 0x7Fu;
            uint32_t b = (x * 3u + y * 11u) & 0x7Fu;
            tex128[y * 128u + x] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
    }
    for (y = 0u; y < 64u; y++) {
        for (x = 0u; x < 64u; x++) {
            uint32_t r = (x * 9u + y * 5u) & 0x7Fu;
            uint32_t g = ((x * 5u) ^ (y * 3u)) & 0x7Fu;
            uint32_t b = (x * 2u + y * 7u) & 0x7Fu;
            tex64[y * 64u + x] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
    }

    init_fb(&fbRef, W, H);  fbRef.useMmx = 1;  fbRef.useSse2 = 0;
    init_fb(&fbPre, W, H);  fbPre.useMmx = 1;  fbPre.useSse2 = 0;
    init_fb(&fbPre1, W, H); fbPre1.useMmx = 1; fbPre1.useSse2 = 0;
    igfxgl_pipeline_init(&p);
    p.useMmx = 1; p.useSse2 = 0; p.resolve_tex = mock_resolve_tex; p.directFb = NULL;
    p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;

    /* 1. Branchless additive (blend8) bit-exact across 512/256/128/64 x REPLACE/MODULATE + zNonNeg=0 */
    {
        uint32_t dims[4] = { 512u, 256u, 128u, 64u };
        uint8_t shs[4]   = { 9u, 8u, 7u, 6u };
        uint32_t *pixs[4] = { tex512, tex256, tex128, tex64 };
        int si, envCase;
        for (si = 0; si < 4; si++) {
            for (envCase = 0; envCase < 2; envCase++) {
                IGFXGL_VERT q1[4], q2[4], odd[3], nearSteep[3];
                int32_t s, y0, y1, rx, ry;
                memset(g_tex, 0, sizeof(g_tex));
                g_tex[1].id = 1; g_tex[1].inUse = 1;
                g_tex[1].wrapS = IGFXGL_REPEAT; g_tex[1].wrapT = IGFXGL_REPEAT;
                g_tex[1].minFilter = IGFXGL_NEAREST; g_tex[1].magFilter = IGFXGL_NEAREST;
                g_tex[1].isOpaqueAlpha = 1u;
                g_tex[1].levels[0].pixels = pixs[si];
                g_tex[1].levels[0].mortonPixels = NULL;
                g_tex[1].levels[0].width = dims[si]; g_tex[1].levels[0].height = dims[si];
                g_tex[1].levels[0].wMask = dims[si] - 1u; g_tex[1].levels[0].hMask = dims[si] - 1u;
                g_tex[1].levels[0].wShift = shs[si]; g_tex[1].levels[0].isPow2 = 1;

                igfxgl_pipeline_reset_batch(&p);
                p.texEnable2D[0] = 1; p.boundTex[0] = 1;
                p.texEnvMode[0] = envCase ? IGFXGL_MODULATE : IGFXGL_REPLACE;
                p.shadeModel = IGFXGL_FLAT;
                p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
                p.blendEnable = 1; p.blendSrc = IGFXGL_ONE; p.blendDst = IGFXGL_SRC_ALPHA;
                p.fogEnable = 0;
                p.mvStack[0][14] = 0.0f; p.mvpDirty = 1; p.stateDirty = 1;

                igfxgl_pipeline_clear_fb(&p, &fbRef, 0x4100u);
                igfxgl_pipeline_clear_fb(&p, &fbPre, 0x4100u);
                igfxgl_pipeline_clear_fb(&p, &fbPre1, 0x4100u);
                /* Alternating occluded/pass checkerboard in Z-buffer */
                for (ry = 16; ry < 64; ry++) {
                    for (rx = 16; rx < 80; rx++) {
                        if (((rx + ry) & 3) == 0) {
                            fbRef.depth[ry * W + rx] = 0x00100000u;
                            fbPre.depth[ry * W + rx] = 0x00100000u;
                            fbPre1.depth[ry * W + rx] = 0x00100000u;
                        }
                    }
                }

                q1[0] = mk_v(-0.78f, -0.75f, 0.20f, 0.7f, 0.6f, 0.8f, 1.0f, 0.0041f, 0.0041f);
                q1[1] = mk_v( 0.78f, -0.75f, 0.25f, 0.7f, 0.6f, 0.8f, 1.0f, 1.6041f, 0.0041f);
                q1[2] = mk_v( 0.75f,  0.75f, 0.30f, 0.7f, 0.6f, 0.8f, 1.0f, 1.6041f, 1.8041f);
                q1[3] = mk_v(-0.75f,  0.75f, 0.22f, 0.7f, 0.6f, 0.8f, 1.0f, 0.0041f, 1.8041f);

                q2[0] = mk_v(-0.45f, -0.50f, 0.10f, 0.9f, 0.5f, 0.6f, 1.0f, 0.2041f, 0.1041f);
                q2[1] = mk_v( 0.50f, -0.45f, 0.15f, 0.9f, 0.5f, 0.6f, 1.0f, 1.3041f, 0.1041f);
                q2[2] = mk_v( 0.45f,  0.55f, 0.12f, 0.9f, 0.5f, 0.6f, 1.0f, 1.3041f, 1.4041f);
                q2[3] = mk_v(-0.50f,  0.50f, 0.18f, 0.9f, 0.5f, 0.6f, 1.0f, 0.2041f, 1.4041f);

                odd[0] = mk_v(-0.21f, -0.60f, -0.10f, 0.8f, 0.9f, 0.5f, 1.0f, 0.1041f, 0.1041f);
                odd[1] = mk_v( 0.14f, -0.55f, -0.05f, 0.8f, 0.9f, 0.5f, 1.0f, 0.7041f, 0.1041f);
                odd[2] = mk_v(-0.02f,  0.60f, -0.08f, 0.8f, 0.9f, 0.5f, 1.0f, 0.4041f, 1.2041f);

                /* Steep triangle touching z=0.0 (clipZ=-1.0) -> zNonNeg == 0 fallback */
                nearSteep[0] = mk_v(-0.30f, -0.20f, -1.00f, 0.6f, 0.7f, 0.8f, 1.0f, 0.0041f, 0.0041f);
                nearSteep[1] = mk_v( 0.30f, -0.18f,  0.90f, 0.6f, 0.7f, 0.8f, 1.0f, 0.9041f, 0.0041f);
                nearSteep[2] = mk_v( 0.00f,  0.40f, -0.95f, 0.6f, 0.7f, 0.8f, 1.0f, 0.4541f, 0.9041f);

                igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_QUADS, q1, 4);
                igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_QUADS, q2, 4);
                igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_TRIANGLES, odd, 3);
                igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_TRIANGLES, nearSteep, 3);

                p.preTrisValid = 0;
                igfxgl_pipeline_build_bins(&p, 0, H, 32);
                for (s = 0; s < p.binNumStrips; s++) {
                    y0 = p.binYStart + s * p.binStripH;
                    y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                    igfxgl_raster_batch_bin(&p, &fbRef, s, y0, y1);
                }

                assert(igfxgl_pipeline_ensure_pre_tris(&p, p.primCount));
                igfxgl_pre_setup_tris_range(&p, &fbPre, 0u, p.primCount);
                p.preTrisValid = 1;
                igfxgl_pipeline_build_bins(&p, 0, H, 32);
                for (s = 0; s < p.binNumStrips; s++) {
                    y0 = p.binYStart + s * p.binStripH;
                    y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                    igfxgl_raster_batch_bin(&p, &fbPre, s, y0, y1);
                }
                igfxgl_raster_batch_band(&p, &fbPre1, 0, H);

                assert(memcmp(fbRef.color, fbPre.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                assert(memcmp(fbRef.depth, fbPre.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                assert(memcmp(fbRef.color, fbPre1.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                assert(memcmp(fbRef.depth, fbPre1.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            }
        }
    }

    /* 2. Zero-imul single-active-edge stepper: flat-top, flat-bot, steep slopes, twoLeft 0/1, clipped & unclipped */
    {
        int mode;
        for (mode = 0; mode < 2; mode++) {
            IGFXGL_VERT ft[3], fb[3], stPos[3], stNeg[3], twoL[3], twoR[3], clipped[3];
            int32_t s, y0, y1;
            memset(g_tex, 0, sizeof(g_tex));
            g_tex[1].id = 1; g_tex[1].inUse = 1;
            g_tex[1].wrapS = IGFXGL_REPEAT; g_tex[1].wrapT = IGFXGL_REPEAT;
            g_tex[1].minFilter = IGFXGL_NEAREST; g_tex[1].magFilter = IGFXGL_NEAREST;
            g_tex[1].isOpaqueAlpha = 1u;
            g_tex[1].levels[0].pixels = tex256;
            g_tex[1].levels[0].mortonPixels = NULL;
            g_tex[1].levels[0].width = 256u; g_tex[1].levels[0].height = 256u;
            g_tex[1].levels[0].wMask = 255u; g_tex[1].levels[0].hMask = 255u;
            g_tex[1].levels[0].wShift = 8u; g_tex[1].levels[0].isPow2 = 1;

            igfxgl_pipeline_reset_batch(&p);
            p.texEnable2D[0] = 1; p.boundTex[0] = 1;
            p.texEnvMode[0] = IGFXGL_MODULATE;
            p.shadeModel = IGFXGL_FLAT;
            p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
            p.blendEnable = mode; p.blendSrc = IGFXGL_ONE; p.blendDst = IGFXGL_SRC_ALPHA;
            p.fogEnable = 0;
            p.mvStack[0][14] = 0.0f; p.mvpDirty = 1; p.stateDirty = 1;

            igfxgl_pipeline_clear_fb(&p, &fbRef, 0x4100u);
            igfxgl_pipeline_clear_fb(&p, &fbPre, 0x4100u);

            ft[0] = mk_v(-0.65f,  0.60f, 0.15f, 0.8f, 0.7f, 0.6f, 1.0f, 0.0041f, 0.0041f);
            ft[1] = mk_v( 0.60f,  0.60f, 0.25f, 0.8f, 0.7f, 0.6f, 1.0f, 1.4041f, 0.0041f);
            ft[2] = mk_v( 0.05f, -0.55f, 0.10f, 0.8f, 0.7f, 0.6f, 1.0f, 0.7041f, 1.5041f);

            fb[0] = mk_v(-0.70f, -0.65f, 0.30f, 0.6f, 0.8f, 0.7f, 1.0f, 0.1041f, 0.1041f);
            fb[1] = mk_v( 0.65f, -0.65f, 0.10f, 0.6f, 0.8f, 0.7f, 1.0f, 1.6041f, 0.1041f);
            fb[2] = mk_v(-0.10f,  0.50f, 0.20f, 0.6f, 0.8f, 0.7f, 1.0f, 0.5041f, 1.4041f);

            /* Steep positive/negative slopes (|dx/dy| > 2 px/row) */
            stPos[0] = mk_v(-0.90f,  0.80f, 0.05f, 0.7f, 0.6f, 0.9f, 1.0f, 0.0041f, 0.0041f);
            stPos[1] = mk_v( 0.85f,  0.30f, 0.12f, 0.7f, 0.6f, 0.9f, 1.0f, 1.9041f, 0.6041f);
            stPos[2] = mk_v( 0.20f,  0.10f, 0.08f, 0.7f, 0.6f, 0.9f, 1.0f, 1.1041f, 0.8041f);

            stNeg[0] = mk_v( 0.88f,  0.75f, 0.04f, 0.9f, 0.7f, 0.6f, 1.0f, 1.8041f, 0.1041f);
            stNeg[1] = mk_v(-0.88f,  0.20f, 0.14f, 0.9f, 0.7f, 0.6f, 1.0f, 0.0041f, 0.7041f);
            stNeg[2] = mk_v(-0.30f,  0.00f, 0.09f, 0.9f, 0.7f, 0.6f, 1.0f, 0.6041f, 0.9041f);

            /* twoLeft == 1 (middle vertex on left) & twoLeft == 0 (middle vertex on right) */
            twoL[0] = mk_v( 0.30f,  0.85f, 0.22f, 0.6f, 0.9f, 0.8f, 1.0f, 0.8041f, 0.0041f);
            twoL[1] = mk_v(-0.60f,  0.05f, 0.18f, 0.6f, 0.9f, 0.8f, 1.0f, 0.0041f, 0.9041f);
            twoL[2] = mk_v( 0.40f, -0.80f, 0.25f, 0.6f, 0.9f, 0.8f, 1.0f, 0.9041f, 1.8041f);

            twoR[0] = mk_v(-0.40f,  0.80f, 0.21f, 0.8f, 0.6f, 0.7f, 1.0f, 0.2041f, 0.0041f);
            twoR[1] = mk_v( 0.55f, -0.05f, 0.17f, 0.8f, 0.6f, 0.7f, 1.0f, 1.4041f, 1.0041f);
            twoR[2] = mk_v(-0.35f, -0.85f, 0.24f, 0.8f, 0.6f, 0.7f, 1.0f, 0.3041f, 1.9041f);

            /* Partially clipped at left/right/top/bottom boundaries */
            clipped[0] = mk_v(-0.98f,  0.98f, 0.02f, 0.9f, 0.8f, 0.5f, 1.0f, 0.0041f, 0.0041f);
            clipped[1] = mk_v( 0.98f,  0.92f, 0.06f, 0.9f, 0.8f, 0.5f, 1.0f, 2.0041f, 0.2041f);
            clipped[2] = mk_v( 0.10f, -0.98f, 0.03f, 0.9f, 0.8f, 0.5f, 1.0f, 1.0041f, 2.0041f);

            igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_TRIANGLES, ft, 3);
            igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_TRIANGLES, fb, 3);
            igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_TRIANGLES, stPos, 3);
            igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_TRIANGLES, stNeg, 3);
            igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_TRIANGLES, twoL, 3);
            igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_TRIANGLES, twoR, 3);
            igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_TRIANGLES, clipped, 3);

            p.preTrisValid = 0;
            igfxgl_pipeline_build_bins(&p, 0, H, 32);
            for (s = 0; s < p.binNumStrips; s++) {
                y0 = p.binYStart + s * p.binStripH;
                y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                igfxgl_raster_batch_bin(&p, &fbRef, s, y0, y1);
            }

            assert(igfxgl_pipeline_ensure_pre_tris(&p, p.primCount));
            igfxgl_pre_setup_tris_range(&p, &fbPre, 0u, p.primCount);
            p.preTrisValid = 1;
            igfxgl_pipeline_build_bins(&p, 0, H, 32);
            for (s = 0; s < p.binNumStrips; s++) {
                y0 = p.binYStart + s * p.binStripH;
                y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                igfxgl_raster_batch_bin(&p, &fbPre, s, y0, y1);
            }

            assert(memcmp(fbRef.color, fbPre.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fbRef.depth, fbPre.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
        }
    }

    /* 3. VROW prevFgi cache + maxChunk >= 8 + steep fog vfogSlow fallback */
    {
        IGFXGL_VERT modFog[3], steepFog[3];
        int32_t s, y0, y1;
        memset(g_tex, 0, sizeof(g_tex));
        g_tex[1].id = 1; g_tex[1].inUse = 1;
        g_tex[1].wrapS = IGFXGL_REPEAT; g_tex[1].wrapT = IGFXGL_REPEAT;
        g_tex[1].minFilter = IGFXGL_NEAREST; g_tex[1].magFilter = IGFXGL_NEAREST;
        g_tex[1].isOpaqueAlpha = 1u;
        g_tex[1].levels[0].pixels = tex64;
        g_tex[1].levels[0].mortonPixels = NULL;
        g_tex[1].levels[0].width = 64u; g_tex[1].levels[0].height = 64u;
        g_tex[1].levels[0].wMask = 63u; g_tex[1].levels[0].hMask = 63u;
        g_tex[1].levels[0].wShift = 6u; g_tex[1].levels[0].isPow2 = 1;

        igfxgl_pipeline_reset_batch(&p);
        p.texEnable2D[0] = 1; p.boundTex[0] = 1;
        p.texEnvMode[0] = IGFXGL_MODULATE;
        p.shadeModel = IGFXGL_FLAT;
        p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
        p.blendEnable = 1; p.blendSrc = IGFXGL_ONE; p.blendDst = IGFXGL_SRC_ALPHA;
        p.fogEnable = 1; p.fogMode = IGFXGL_LINEAR;
        p.fogStart = 0.35f; p.fogEnd = 0.70f;
        p.fogColor[0] = 0.3f; p.fogColor[1] = 0.5f; p.fogColor[2] = 0.7f;
        p.mvStack[0][14] = -0.5f; p.mvpDirty = 1; p.stateDirty = 1;

        igfxgl_pipeline_clear_fb(&p, &fbRef, 0x4100u);
        igfxgl_pipeline_clear_fb(&p, &fbPre, 0x4100u);
        memset(fbPre.stripVfogSlow, 0, sizeof(fbPre.stripVfogSlow));

        /* Moderate X fog slope (hits maxChunk >= 8 & prevFgi cache) */
        modFog[0] = mk_v(-0.80f,  0.85f, -0.05f, 0.8f, 0.7f, 0.6f, 1.0f, 0.0041f, 0.0041f);
        modFog[1] = mk_v( 0.80f,  0.80f,  0.00f, 0.8f, 0.7f, 0.6f, 1.0f, 1.6041f, 0.0041f);
        modFog[2] = mk_v( 0.00f, -0.85f,  0.08f, 0.8f, 0.7f, 0.6f, 1.0f, 0.8041f, 1.6041f);

        /* Steep X fog slope (maxChunk < 8 -> triggers mmx_span_flat_vfog / vfogSlow) */
        steepFog[0] = mk_v(-0.50f,  0.60f, -0.40f, 0.9f, 0.8f, 0.7f, 1.0f, 0.0041f, 0.0041f);
        steepFog[1] = mk_v( 0.50f,  0.60f,  0.40f, 0.9f, 0.8f, 0.7f, 1.0f, 1.0041f, 0.0041f);
        steepFog[2] = mk_v( 0.00f, -0.60f,  0.00f, 0.9f, 0.8f, 0.7f, 1.0f, 0.5041f, 1.2041f);

        igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_TRIANGLES, modFog, 3);
        igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_TRIANGLES, steepFog, 3);

        p.preTrisValid = 0;
        igfxgl_pipeline_build_bins(&p, 0, H, 32);
        for (s = 0; s < p.binNumStrips; s++) {
            y0 = p.binYStart + s * p.binStripH;
            y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
            igfxgl_raster_batch_bin(&p, &fbRef, s, y0, y1);
        }

        assert(igfxgl_pipeline_ensure_pre_tris(&p, p.primCount));
        igfxgl_pre_setup_tris_range(&p, &fbPre, 0u, p.primCount);
        p.preTrisValid = 1;
        igfxgl_pipeline_build_bins(&p, 0, H, 32);
        for (s = 0; s < p.binNumStrips; s++) {
            y0 = p.binYStart + s * p.binStripH;
            y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
            igfxgl_raster_batch_bin(&p, &fbPre, s, y0, y1);
        }

        assert_fb_color_near(fbRef.color, fbPre.color, (size_t)W * (size_t)H, 6);
        assert(memcmp(fbRef.depth, fbPre.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
#if defined(__i386__)
        assert(fbPre.stripVfogSlow[0] + fbPre.stripVfogSlow[1] + fbPre.stripVfogSlow[2] > 0u);
#endif
    }

    /* 4. Batched gl_xform_pos3 / gl_xform_pos4 with in-frustum, partially clipped, and off-screen verts */
    {
        IGFXGL_VERT tris[9], quads[12];
        int32_t s, y0, y1;
        memset(g_tex, 0, sizeof(g_tex));
        igfxgl_pipeline_reset_batch(&p);
        p.texEnable2D[0] = 0; p.blendEnable = 0; p.fogEnable = 0;
        p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
        p.shadeModel = IGFXGL_FLAT;
        p.mvStack[0][14] = 0.0f; p.mvpDirty = 1; p.stateDirty = 1;

        /* Tri 0: fully inside; Tri 1: partially clipped; Tri 2: completely off-screen */
        tris[0] = mk_v(-0.5f, -0.4f, 0.2f, 1.0f, 0.2f, 0.2f, 1.0f, 0, 0);
        tris[1] = mk_v( 0.3f, -0.4f, 0.2f, 1.0f, 0.2f, 0.2f, 1.0f, 0, 0);
        tris[2] = mk_v(-0.1f,  0.5f, 0.2f, 1.0f, 0.2f, 0.2f, 1.0f, 0, 0);
        tris[3] = mk_v( 0.4f,  0.1f, 0.1f, 0.2f, 1.0f, 0.2f, 1.0f, 0, 0);
        tris[4] = mk_v( 1.5f,  0.1f, 0.1f, 0.2f, 1.0f, 0.2f, 1.0f, 0, 0);
        tris[5] = mk_v( 0.8f,  0.9f, 0.1f, 0.2f, 1.0f, 0.2f, 1.0f, 0, 0);
        tris[6] = mk_v( 2.0f,  2.0f, 0.0f, 0.5f, 0.5f, 0.5f, 1.0f, 0, 0);
        tris[7] = mk_v( 3.0f,  2.0f, 0.0f, 0.5f, 0.5f, 0.5f, 1.0f, 0, 0);
        tris[8] = mk_v( 2.5f,  3.0f, 0.0f, 0.5f, 0.5f, 0.5f, 1.0f, 0, 0);

        /* Quad 0: inside; Quad 1: partially clipped; Quad 2: completely off-screen */
        quads[0] = mk_v(-0.8f, -0.8f, 0.3f, 0.2f, 0.4f, 1.0f, 1.0f, 0, 0);
        quads[1] = mk_v(-0.2f, -0.8f, 0.3f, 0.2f, 0.4f, 1.0f, 1.0f, 0, 0);
        quads[2] = mk_v(-0.2f, -0.2f, 0.3f, 0.2f, 0.4f, 1.0f, 1.0f, 0, 0);
        quads[3] = mk_v(-0.8f, -0.2f, 0.3f, 0.2f, 0.4f, 1.0f, 1.0f, 0, 0);
        quads[4] = mk_v(-1.4f,  0.2f, 0.1f, 1.0f, 0.8f, 0.2f, 1.0f, 0, 0);
        quads[5] = mk_v(-0.5f,  0.2f, 0.1f, 1.0f, 0.8f, 0.2f, 1.0f, 0, 0);
        quads[6] = mk_v(-0.5f,  0.8f, 0.1f, 1.0f, 0.8f, 0.2f, 1.0f, 0, 0);
        quads[7] = mk_v(-1.4f,  0.8f, 0.1f, 1.0f, 0.8f, 0.2f, 1.0f, 0, 0);
        quads[8] = mk_v(-4.0f, -4.0f, 0.0f, 0.9f, 0.9f, 0.9f, 1.0f, 0, 0);
        quads[9] = mk_v(-3.0f, -4.0f, 0.0f, 0.9f, 0.9f, 0.9f, 1.0f, 0, 0);
        quads[10]= mk_v(-3.0f, -3.0f, 0.0f, 0.9f, 0.9f, 0.9f, 1.0f, 0, 0);
        quads[11]= mk_v(-4.0f, -3.0f, 0.0f, 0.9f, 0.9f, 0.9f, 1.0f, 0, 0);

        igfxgl_pipeline_clear_fb(&p, &fbRef, 0x4100u);
        igfxgl_pipeline_clear_fb(&p, &fbPre, 0x4100u);

        p.directFb = &fbRef;
        igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_TRIANGLES, tris, 9);
        igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_QUADS, quads, 12);

        p.directFb = NULL;
        igfxgl_pipeline_reset_batch(&p);
        igfxgl_pipeline_submit_prim(&p, &fbPre, IGFXGL_TRIANGLES, tris, 9);
        igfxgl_pipeline_submit_prim(&p, &fbPre, IGFXGL_QUADS, quads, 12);
        p.preTrisValid = 0;
        igfxgl_pipeline_build_bins(&p, 0, H, 32);
        for (s = 0; s < p.binNumStrips; s++) {
            y0 = p.binYStart + s * p.binStripH;
            y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
            igfxgl_raster_batch_bin(&p, &fbPre, s, y0, y1);
        }

        assert(memcmp(fbRef.color, fbPre.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
        assert(memcmp(fbRef.depth, fbPre.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
    }

    free(tex512);
    free(tex256);
    free(tex128);
    free(tex64);
    free_fb(&fbRef);
    free_fb(&fbPre);
    free_fb(&fbPre1);
    igfxgl_pipeline_free(&p);
}

static uint32_t r14_lcg(uint32_t *state) {
    *state = (*state) * 1664525u + 1013904223u;
    return *state;
}

static float r14_frand(uint32_t *state, float lo, float hi) {
    float t = (float)(r14_lcg(state) >> 8) * (1.0f / 16777216.0f);
    return lo + (hi - lo) * t;
}

static void test_round14_edge_overflow_and_steep_vfog(void) {
    uint32_t *tex64 = (uint32_t *)malloc(64u * 64u * sizeof(uint32_t));
    uint32_t x, y;
    IGFXGL_PIPELINE p;
    assert(tex64 != NULL);
    for (y = 0u; y < 64u; y++) {
        for (x = 0u; x < 64u; x++) {
            uint32_t r = (x * 7u + y * 3u + 11u) & 0x7Fu;
            uint32_t g = ((x ^ (y * 5u)) * 2u + 19u) & 0x7Fu;
            uint32_t b = (x * 3u + y * 11u + 5u) & 0x7Fu;
            tex64[y * 64u + x] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
    }

    igfxgl_pipeline_init(&p);
    p.useMmx = 1; p.useSse2 = 0; p.resolve_tex = mock_resolve_tex; p.directFb = NULL;
    memset(g_tex, 0, sizeof(g_tex));
    g_tex[1].id = 1; g_tex[1].inUse = 1;
    g_tex[1].wrapS = IGFXGL_REPEAT; g_tex[1].wrapT = IGFXGL_REPEAT;
    g_tex[1].minFilter = IGFXGL_NEAREST; g_tex[1].magFilter = IGFXGL_NEAREST;
    g_tex[1].isOpaqueAlpha = 1u;
    g_tex[1].levels[0].pixels = tex64;
    g_tex[1].levels[0].mortonPixels = NULL;
    g_tex[1].levels[0].width = 64u; g_tex[1].levels[0].height = 64u;
    g_tex[1].levels[0].wMask = 63u; g_tex[1].levels[0].hMask = 63u;
    g_tex[1].levels[0].wShift = 6u; g_tex[1].levels[0].isPow2 = 1;

    /* 1. 1920x1080 regression: exact failing triangles with signed 32-bit edge overflow */
    {
        enum { W = 1920, H = 1080 };
        IGFXGL_FB fbRef, fbPre;
        int mirror, blend;
        init_fb(&fbRef, W, H); fbRef.useMmx = 1; fbRef.useSse2 = 0;
        init_fb(&fbPre, W, H); fbPre.useMmx = 1; fbPre.useSse2 = 0;
        p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;

        for (mirror = 0; mirror < 2; mirror++) {
            float sx = mirror ? -1.0f : 1.0f;
            for (blend = 0; blend < 2; blend++) {
                IGFXGL_VERT t0[3], t1[3];
                int32_t s, y0, y1;
                igfxgl_pipeline_reset_batch(&p);
                p.texEnable2D[0] = 1; p.boundTex[0] = 1;
                p.texEnvMode[0] = IGFXGL_MODULATE;
                p.shadeModel = IGFXGL_FLAT;
                p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
                p.blendEnable = blend; p.blendSrc = IGFXGL_ONE; p.blendDst = IGFXGL_SRC_ALPHA;
                p.fogEnable = 0;
                p.mvStack[0][14] = 0.0f; p.mvpDirty = 1; p.stateDirty = 1;

                t0[0] = mk_v(-1.080f * sx,  0.419f,  0.232f, 0.8f, 0.7f, 0.6f, 1.0f, 0.0041f, 0.0041f);
                t0[1] = mk_v( 0.220f * sx,  0.417f,  0.261f, 0.8f, 0.7f, 0.6f, 1.0f, 1.2041f, 0.0041f);
                t0[2] = mk_v(-0.762f * sx, -0.862f, -0.198f, 0.8f, 0.7f, 0.6f, 1.0f, 0.3041f, 1.4041f);

                t1[0] = mk_v(-0.935f * sx,  0.069f, -0.166f, 0.6f, 0.8f, 0.9f, 1.0f, 0.1041f, 0.1041f);
                t1[1] = mk_v( 0.733f * sx,  0.070f,  0.118f, 0.6f, 0.8f, 0.9f, 1.0f, 1.5041f, 0.1041f);
                t1[2] = mk_v(-0.600f * sx, -1.125f,  0.326f, 0.6f, 0.8f, 0.9f, 1.0f, 0.4041f, 1.6041f);

                igfxgl_pipeline_clear_fb(&p, &fbRef, 0x4100u);
                igfxgl_pipeline_clear_fb(&p, &fbPre, 0x4100u);
                igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_TRIANGLES, t0, 3);
                igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_TRIANGLES, t1, 3);

                p.preTrisValid = 0;
                igfxgl_pipeline_build_bins(&p, 0, H, 64);
                for (s = 0; s < p.binNumStrips; s++) {
                    y0 = p.binYStart + s * p.binStripH;
                    y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                    igfxgl_raster_batch_bin(&p, &fbRef, s, y0, y1);
                }

                assert(igfxgl_pipeline_ensure_pre_tris(&p, p.primCount));
                igfxgl_pre_setup_tris_range(&p, &fbPre, 0u, p.primCount);
                p.preTrisValid = 1;
                igfxgl_pipeline_build_bins(&p, 0, H, 64);
                for (s = 0; s < p.binNumStrips; s++) {
                    y0 = p.binYStart + s * p.binStripH;
                    y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                    igfxgl_raster_batch_bin(&p, &fbPre, s, y0, y1);
                }

                assert(memcmp(fbRef.color, fbPre.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                assert(memcmp(fbRef.depth, fbPre.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                {
                    int my, mx;
                    int xLo = mirror ? 0 : 1680;
                    int xHi = mirror ? 240 : W;
                    for (my = 0; my < H; my++) {
                        for (mx = xLo; mx < xHi; mx++) {
                            assert(fbPre.depth[(size_t)my * (size_t)W + (size_t)mx] == 0x00FFFFFFu);
                        }
                    }
                }
            }
        }
        free_fb(&fbRef);
        free_fb(&fbPre);
    }

    /* 2. 640x480 stress test: 30 random perspective quads (opaque, additive, fog, replace, modulate, shallow, clipped) */
    {
        enum { W = 640, H = 480 };
        IGFXGL_FB fbRef, fbPre;
        uint32_t rng = 0xC0DEC0DEu;
        size_t totalZDiff = 0u;
        int qi;
        init_fb(&fbRef, W, H); fbRef.useMmx = 1; fbRef.useSse2 = 0;
        init_fb(&fbPre, W, H); fbPre.useMmx = 1; fbPre.useSse2 = 0;
        p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;

        for (qi = 0; qi < 30; qi++) {
            IGFXGL_VERT q[4];
            int32_t s, y0, y1;
            size_t k, npix = (size_t)W * (size_t)H;
            int blend = (qi & 1);
            int fogOn = (qi % 3) == 0;
            int envMod = (qi & 2) != 0;
            float cr = r14_frand(&rng, 0.2f, 1.0f);
            float cg = r14_frand(&rng, 0.2f, 1.0f);
            float cb = r14_frand(&rng, 0.2f, 1.0f);
            float yFlat = r14_frand(&rng, -0.7f, 0.7f);
            float dyTop = (qi % 5 == 0) ? 0.002f : r14_frand(&rng, -0.4f, 0.4f);

            igfxgl_pipeline_reset_batch(&p);
            p.texEnable2D[0] = 1; p.boundTex[0] = 1;
            p.texEnvMode[0] = envMod ? IGFXGL_MODULATE : IGFXGL_REPLACE;
            p.shadeModel = IGFXGL_FLAT;
            p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
            p.blendEnable = blend; p.blendSrc = IGFXGL_ONE; p.blendDst = IGFXGL_SRC_ALPHA;
            p.fogEnable = fogOn; p.fogMode = IGFXGL_LINEAR;
            p.fogStart = 0.2f; p.fogEnd = 2.0f;
            p.fogColor[0] = (qi & 4) ? 0.0f : 0.3f;
            p.fogColor[1] = (qi & 4) ? 0.0f : 0.5f;
            p.fogColor[2] = (qi & 4) ? 0.0f : 0.7f;
            p.mvStack[0][14] = fogOn ? -0.6f : 0.0f;
            p.mvpDirty = 1; p.stateDirty = 1;

            q[0] = mk_v(r14_frand(&rng, -1.25f, -0.1f), yFlat, r14_frand(&rng, -0.3f, 0.4f), cr, cg, cb, 1.0f, r14_frand(&rng, -0.5f, 0.5f), r14_frand(&rng, -0.5f, 0.5f));
            q[1] = mk_v(r14_frand(&rng,  0.1f,  1.25f), yFlat + dyTop, r14_frand(&rng, -0.3f, 0.4f), cr, cg, cb, 1.0f, r14_frand(&rng, 0.5f, 2.0f), r14_frand(&rng, -0.5f, 0.5f));
            q[2] = mk_v(r14_frand(&rng,  0.05f, 1.25f), r14_frand(&rng, -1.2f, 0.9f), r14_frand(&rng, -0.3f, 0.4f), cr, cg, cb, 1.0f, r14_frand(&rng, 0.5f, 2.0f), r14_frand(&rng, 0.5f, 2.0f));
            q[3] = mk_v(r14_frand(&rng, -1.25f, -0.05f), r14_frand(&rng, -1.2f, 0.9f), r14_frand(&rng, -0.3f, 0.4f), cr, cg, cb, 1.0f, r14_frand(&rng, -0.5f, 0.5f), r14_frand(&rng, 0.5f, 2.0f));
            q[1].pos[3] = r14_frand(&rng, 1.0f, 1.8f);
            q[2].pos[3] = r14_frand(&rng, 1.0f, 1.8f);
            for (k = 0; k < 4; k++) {
                q[k].pos[0] *= q[k].pos[3];
                q[k].pos[1] *= q[k].pos[3];
                q[k].pos[2] *= q[k].pos[3];
            }

            igfxgl_pipeline_clear_fb(&p, &fbRef, 0x4100u);
            igfxgl_pipeline_clear_fb(&p, &fbPre, 0x4100u);
            igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_QUADS, q, 4);

            p.preTrisValid = 0;
            igfxgl_pipeline_build_bins(&p, 0, H, 64);
            for (s = 0; s < p.binNumStrips; s++) {
                y0 = p.binYStart + s * p.binStripH;
                y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                igfxgl_raster_batch_bin(&p, &fbRef, s, y0, y1);
            }

            assert(igfxgl_pipeline_ensure_pre_tris(&p, p.primCount));
            igfxgl_pre_setup_tris_range(&p, &fbPre, 0u, p.primCount);
            p.preTrisValid = 1;
            igfxgl_pipeline_build_bins(&p, 0, H, 64);
            for (s = 0; s < p.binNumStrips; s++) {
                y0 = p.binYStart + s * p.binStripH;
                y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                igfxgl_raster_batch_bin(&p, &fbPre, s, y0, y1);
            }

            for (k = 0; k < npix; k++) {
                if (fbRef.depth[k] != fbPre.depth[k]) {
                    totalZDiff++;
                }
            }
            if (!fogOn) {
                assert_fb_color_near(fbRef.color, fbPre.color, npix, 2);
            } else {
                assert_fb_color_near(fbRef.color, fbPre.color, npix, 6);
            }
        }
        assert(totalZDiff <= 4u);
        free_fb(&fbRef);
        free_fb(&fbPre);
    }

    /* 3. Steep-fog hoisted mmx_span_flat_vfog (black & colored, opaque & additive) + stripZeroRgb */
    {
        enum { W = 96, H = 96 };
        IGFXGL_FB fbRef, fbPre;
        int blackFog, blend;
        init_fb(&fbRef, W, H); fbRef.useMmx = 1; fbRef.useSse2 = 0;
        init_fb(&fbPre, W, H); fbPre.useMmx = 1; fbPre.useSse2 = 0;
        p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;

        for (blackFog = 0; blackFog < 2; blackFog++) {
            for (blend = 0; blend < 2; blend++) {
                IGFXGL_VERT modT[3], steepT[3];
                int32_t s, y0, y1;
                igfxgl_pipeline_reset_batch(&p);
                p.texEnable2D[0] = 1; p.boundTex[0] = 1;
                p.texEnvMode[0] = IGFXGL_MODULATE;
                p.shadeModel = IGFXGL_FLAT;
                p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
                p.blendEnable = blend; p.blendSrc = IGFXGL_ONE; p.blendDst = IGFXGL_SRC_ALPHA;
                p.fogEnable = 1; p.fogMode = IGFXGL_LINEAR;
                p.fogStart = 0.35f; p.fogEnd = 0.70f;
                p.fogColor[0] = blackFog ? 0.0f : 0.3f;
                p.fogColor[1] = blackFog ? 0.0f : 0.5f;
                p.fogColor[2] = blackFog ? 0.0f : 0.7f;
                p.mvStack[0][14] = -0.5f; p.mvpDirty = 1; p.stateDirty = 1;

                igfxgl_pipeline_clear_fb(&p, &fbRef, 0x4100u);
                igfxgl_pipeline_clear_fb(&p, &fbPre, 0x4100u);
                memset(fbPre.stripVfogSlow, 0, sizeof(fbPre.stripVfogSlow));

                /* Hits maxChunk >= 4 path */
                modT[0] = mk_v(-0.80f,  0.80f, -0.02f, 0.8f, 0.7f, 0.6f, 1.0f, 0.0041f, 0.0041f);
                modT[1] = mk_v( 0.80f,  0.80f,  0.04f, 0.8f, 0.7f, 0.6f, 1.0f, 1.4041f, 0.0041f);
                modT[2] = mk_v( 0.00f, -0.80f,  0.10f, 0.8f, 0.7f, 0.6f, 1.0f, 0.7041f, 1.4041f);

                /* Steep X fog slope -> hoisted mmx_span_flat_vfog */
                steepT[0] = mk_v(-0.55f,  0.65f, -0.45f, 0.9f, 0.8f, 0.7f, 1.0f, 0.0041f, 0.0041f);
                steepT[1] = mk_v( 0.55f,  0.65f,  0.45f, 0.9f, 0.8f, 0.7f, 1.0f, 1.1041f, 0.0041f);
                steepT[2] = mk_v( 0.00f, -0.65f,  0.00f, 0.9f, 0.8f, 0.7f, 1.0f, 0.5541f, 1.2041f);

                igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_TRIANGLES, modT, 3);
                igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_TRIANGLES, steepT, 3);

                p.preTrisValid = 0;
                igfxgl_pipeline_build_bins(&p, 0, H, 32);
                for (s = 0; s < p.binNumStrips; s++) {
                    y0 = p.binYStart + s * p.binStripH;
                    y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                    igfxgl_raster_batch_bin(&p, &fbRef, s, y0, y1);
                }

                assert(igfxgl_pipeline_ensure_pre_tris(&p, p.primCount));
                igfxgl_pre_setup_tris_range(&p, &fbPre, 0u, p.primCount);
                p.preTrisValid = 1;
                igfxgl_pipeline_build_bins(&p, 0, H, 32);
                for (s = 0; s < p.binNumStrips; s++) {
                    y0 = p.binYStart + s * p.binStripH;
                    y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                    igfxgl_raster_batch_bin(&p, &fbPre, s, y0, y1);
                }

                assert_fb_color_near(fbRef.color, fbPre.color, (size_t)W * (size_t)H, 6);
                assert(memcmp(fbRef.depth, fbPre.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
#if defined(__i386__)
                assert(fbPre.stripVfogSlow[0] + fbPre.stripVfogSlow[1] + fbPre.stripVfogSlow[2] > 0u);
#endif
            }
        }

        /* stripZeroRgb check: fully fogged to pure black */
        {
            IGFXGL_VERT zt[3];
            int32_t s, y0, y1;
            igfxgl_pipeline_reset_batch(&p);
            p.texEnable2D[0] = 1; p.boundTex[0] = 1;
            p.texEnvMode[0] = IGFXGL_MODULATE;
            p.shadeModel = IGFXGL_FLAT;
            p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
            p.blendEnable = 1; p.blendSrc = IGFXGL_ONE; p.blendDst = IGFXGL_SRC_ALPHA;
            p.fogEnable = 1; p.fogMode = IGFXGL_LINEAR;
            p.fogStart = 0.0f; p.fogEnd = 0.5f;
            p.fogColor[0] = 0.0f; p.fogColor[1] = 0.0f; p.fogColor[2] = 0.0f;
            p.mvStack[0][14] = -0.3f; p.mvpDirty = 1; p.stateDirty = 1;
            igfxgl_pipeline_clear_fb(&p, &fbPre, 0x4100u);
            memset(fbPre.stripZeroRgb, 0, sizeof(fbPre.stripZeroRgb));
            zt[0] = mk_v(-0.5f,  0.5f, -0.35f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0041f, 0.0041f);
            zt[1] = mk_v( 0.5f,  0.5f, -0.35f, 0.0f, 0.0f, 0.0f, 1.0f, 0.8041f, 0.0041f);
            zt[2] = mk_v( 0.0f, -0.5f, -0.35f, 0.0f, 0.0f, 0.0f, 1.0f, 0.4041f, 0.8041f);
            igfxgl_pipeline_submit_prim(&p, &fbPre, IGFXGL_TRIANGLES, zt, 3);
            assert(igfxgl_pipeline_ensure_pre_tris(&p, p.primCount));
            igfxgl_pre_setup_tris_range(&p, &fbPre, 0u, p.primCount);
            p.preTrisValid = 1;
            igfxgl_pipeline_build_bins(&p, 0, H, 32);
            for (s = 0; s < p.binNumStrips; s++) {
                y0 = p.binYStart + s * p.binStripH;
                y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                igfxgl_raster_batch_bin(&p, &fbPre, s, y0, y1);
            }
            assert(fbPre.stripZeroRgb[0] + fbPre.stripZeroRgb[1] + fbPre.stripZeroRgb[2] > 0u);
        }

        free_fb(&fbRef);
        free_fb(&fbPre);
    }

    free(tex64);
    igfxgl_pipeline_free(&p);
}

static void test_round15_aligned_add_zonly_and_const_opaque(void) {
    uint32_t *tex512 = (uint32_t *)malloc(512u * 512u * sizeof(uint32_t));
    uint32_t *tex256 = (uint32_t *)malloc(256u * 256u * sizeof(uint32_t));
    uint32_t *tex128 = (uint32_t *)malloc(128u * 128u * sizeof(uint32_t));
    uint32_t *tex64  = (uint32_t *)malloc(64u * 64u * sizeof(uint32_t));
    uint32_t x, y;
    IGFXGL_PIPELINE p;
    assert(tex512 && tex256 && tex128 && tex64);

    for (y = 0u; y < 512u; y++) {
        for (x = 0u; x < 512u; x++) {
            uint32_t r = (x * 3u + y * 5u) & 0x7Fu;
            uint32_t g = ((x ^ (y * 3u)) * 2u) & 0x7Fu;
            uint32_t b = (x * 5u + y * 7u) & 0x7Fu;
            tex512[y * 512u + x] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
    }
    for (y = 0u; y < 256u; y++) {
        for (x = 0u; x < 256u; x++) {
            uint32_t r = (x * 5u + y * 3u) & 0x7Fu;
            uint32_t g = ((x * 3u) ^ y) & 0x7Fu;
            uint32_t b = (x + y * 9u) & 0x7Fu;
            tex256[y * 256u + x] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
    }
    for (y = 0u; y < 128u; y++) {
        for (x = 0u; x < 128u; x++) {
            uint32_t r = (x * 7u + y * 3u) & 0x7Fu;
            uint32_t g = ((x ^ y) * 3u) & 0x7Fu;
            uint32_t b = (x * 3u + y * 11u) & 0x7Fu;
            tex128[y * 128u + x] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
    }
    for (y = 0u; y < 64u; y++) {
        for (x = 0u; x < 64u; x++) {
            uint32_t r = (x * 9u + y * 5u) & 0x7Fu;
            uint32_t g = ((x * 5u) ^ (y * 3u)) & 0x7Fu;
            uint32_t b = (x * 2u + y * 7u) & 0x7Fu;
            tex64[y * 64u + x] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
    }

    igfxgl_pipeline_init(&p);
    p.useMmx = 1; p.useSse2 = 0; p.resolve_tex = mock_resolve_tex; p.directFb = NULL;

    /* 1. 8-byte alignment head-peel & tail stress across lin512/256/128/64 x REPLACE/MODULATE */
    {
        enum { W = 128, H = 96 };
        static const int lens[] = { 1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 33, 64 };
        uint32_t dims[4] = { 512u, 256u, 128u, 64u };
        uint8_t shs[4]   = { 9u, 8u, 7u, 6u };
        uint32_t *pixs[4] = { tex512, tex256, tex128, tex64 };
        IGFXGL_FB fbRef, fbPre;
        int si, envCase, parity;
        init_fb(&fbRef, W, H); fbRef.useMmx = 1; fbRef.useSse2 = 0;
        init_fb(&fbPre, W, H); fbPre.useMmx = 1; fbPre.useSse2 = 0;
        p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
        p.clearColor[0] = 0.1f; p.clearColor[1] = 0.15f; p.clearColor[2] = 0.2f; p.clearColor[3] = 1.0f;

        for (si = 0; si < 4; si++) {
            for (envCase = 0; envCase < 2; envCase++) {
                memset(g_tex, 0, sizeof(g_tex));
                g_tex[1].id = 1; g_tex[1].inUse = 1;
                g_tex[1].wrapS = IGFXGL_REPEAT; g_tex[1].wrapT = IGFXGL_REPEAT;
                g_tex[1].minFilter = IGFXGL_NEAREST; g_tex[1].magFilter = IGFXGL_NEAREST;
                g_tex[1].isOpaqueAlpha = 1u;
                g_tex[1].levels[0].pixels = pixs[si];
                g_tex[1].levels[0].mortonPixels = NULL;
                g_tex[1].levels[0].width = dims[si]; g_tex[1].levels[0].height = dims[si];
                g_tex[1].levels[0].wMask = dims[si] - 1u; g_tex[1].levels[0].hMask = dims[si] - 1u;
                g_tex[1].levels[0].wShift = shs[si]; g_tex[1].levels[0].isPow2 = 1;

                for (parity = 0; parity < 2; parity++) {
                    int li, rx, ry;
                    int32_t s, y0, y1;
                    igfxgl_pipeline_reset_batch(&p);
                    p.texEnable2D[0] = 1; p.boundTex[0] = 1;
                    p.texEnvMode[0] = envCase ? IGFXGL_MODULATE : IGFXGL_REPLACE;
                    p.shadeModel = IGFXGL_FLAT;
                    p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
                    p.blendEnable = 1; p.blendSrc = IGFXGL_ONE; p.blendDst = IGFXGL_SRC_ALPHA;
                    p.fogEnable = 0;
                    p.mvStack[0][14] = 0.0f; p.mvpDirty = 1; p.stateDirty = 1;

                    igfxgl_pipeline_clear_fb(&p, &fbRef, 0x4100u);
                    igfxgl_pipeline_clear_fb(&p, &fbPre, 0x4100u);
                    for (ry = 0; ry < H; ry++) {
                        for (rx = 0; rx < W; rx++) {
                            if (((rx * 3 + ry) & 3) == 0) {
                                fbRef.depth[ry * W + rx] = 0x00100000u;
                                fbPre.depth[ry * W + rx] = 0x00100000u;
                            }
                        }
                    }

                    for (li = 0; li < (int)(sizeof(lens) / sizeof(lens[0])); li++) {
                        int xs = 10 + parity;
                        int xe = xs + lens[li];
                        int ys = 4 + li * 6;
                        int ye = ys + 4;
                        float x0n = (2.0f * (float)xs / (float)W) - 1.0f;
                        float x1n = (2.0f * (float)xe / (float)W) - 1.0f;
                        float y0n = 1.0f - (2.0f * (float)ys / (float)H);
                        float y1n = 1.0f - (2.0f * (float)ye / (float)H);
                        IGFXGL_VERT q[4];
                        q[0] = mk_v(x0n, y0n, 0.10f, 0.7f, 0.5f, 0.8f, 1.0f, 0.0041f, 0.0041f);
                        q[1] = mk_v(x1n, y0n, 0.20f, 0.7f, 0.5f, 0.8f, 1.0f, 1.2041f, 0.0041f);
                        q[2] = mk_v(x1n, y1n, 0.22f, 0.7f, 0.5f, 0.8f, 1.0f, 1.2041f, 0.6041f);
                        q[3] = mk_v(x0n, y1n, 0.12f, 0.7f, 0.5f, 0.8f, 1.0f, 0.0041f, 0.6041f);
                        igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_QUADS, q, 4);
                    }

                    p.preTrisValid = 0;
                    igfxgl_pipeline_build_bins(&p, 0, H, 32);
                    for (s = 0; s < p.binNumStrips; s++) {
                        y0 = p.binYStart + s * p.binStripH;
                        y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                        igfxgl_raster_batch_bin(&p, &fbRef, s, y0, y1);
                    }

                    assert(igfxgl_pipeline_ensure_pre_tris(&p, p.primCount));
                    igfxgl_pre_setup_tris_range(&p, &fbPre, 0u, p.primCount);
                    p.preTrisValid = 1;
                    igfxgl_pipeline_build_bins(&p, 0, H, 32);
                    for (s = 0; s < p.binNumStrips; s++) {
                        y0 = p.binYStart + s * p.binStripH;
                        y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                        igfxgl_raster_batch_bin(&p, &fbPre, s, y0, y1);
                    }

                    assert(memcmp(fbRef.color, fbPre.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                    assert_fb_depth_near(fbRef.depth, fbPre.depth, (size_t)W * (size_t)H, 2u);
                }
            }
        }
        free_fb(&fbRef);
        free_fb(&fbPre);
    }

    /* 2. Z-only additive (mmx_asm_zonly_less): whole-strip ZERO_RGB + perspective skipUv + VROW zrows[] */
    {
        enum { W = 96, H = 96 };
        IGFXGL_FB fbRef, fbPre;
        IGFXGL_VERT blackQ[4], fogBlackQ[4], steepQ[4];
        size_t k, npix = (size_t)W * (size_t)H;
        int32_t s, y0, y1;
        init_fb(&fbRef, W, H); fbRef.useMmx = 1; fbRef.useSse2 = 0; fbRef.ignoreDstAlpha = 0u;
        init_fb(&fbPre, W, H); fbPre.useMmx = 1; fbPre.useSse2 = 0; fbPre.ignoreDstAlpha = 1u;
        p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
        p.clearColor[0] = 0.25f; p.clearColor[1] = 0.35f; p.clearColor[2] = 0.45f; p.clearColor[3] = 0.5f;

        memset(g_tex, 0, sizeof(g_tex));
        g_tex[1].id = 1; g_tex[1].inUse = 1;
        g_tex[1].wrapS = IGFXGL_REPEAT; g_tex[1].wrapT = IGFXGL_REPEAT;
        g_tex[1].minFilter = IGFXGL_NEAREST; g_tex[1].magFilter = IGFXGL_NEAREST;
        g_tex[1].isOpaqueAlpha = 1u;
        g_tex[1].levels[0].pixels = tex64;
        g_tex[1].levels[0].mortonPixels = NULL;
        g_tex[1].levels[0].width = 64u; g_tex[1].levels[0].height = 64u;
        g_tex[1].levels[0].wMask = 63u; g_tex[1].levels[0].hMask = 63u;
        g_tex[1].levels[0].wShift = 6u; g_tex[1].levels[0].isPow2 = 1;

        igfxgl_pipeline_reset_batch(&p);
        p.texEnable2D[0] = 1; p.boundTex[0] = 1;
        p.texEnvMode[0] = IGFXGL_MODULATE;
        p.shadeModel = IGFXGL_FLAT;
        p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
        p.blendEnable = 1; p.blendSrc = IGFXGL_ONE; p.blendDst = IGFXGL_SRC_ALPHA;
        p.fogEnable = 0;
        p.mvStack[0][14] = 0.0f; p.mvpDirty = 1; p.stateDirty = 1;

        igfxgl_pipeline_clear_fb(&p, &fbRef, 0x4100u);
        igfxgl_pipeline_clear_fb(&p, &fbPre, 0x4100u);
        memset(fbPre.stripZeroRgb, 0, sizeof(fbPre.stripZeroRgb));
        memset(fbPre.stripZeroRgbRows, 0, sizeof(fbPre.stripZeroRgbRows));

        /* Strong perspective w=1..4 pure black flat color -> skips UV perspective rejection */
        blackQ[0] = mk_v(-0.85f,  0.80f, 0.20f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f);
        blackQ[1] = mk_v( 0.85f * 4.0f,  0.80f * 4.0f, 0.30f * 4.0f, 0.0f, 0.0f, 0.0f, 1.0f, 4.0f, 0.0f);
        blackQ[2] = mk_v( 0.80f * 4.0f,  0.10f * 4.0f, 0.35f * 4.0f, 0.0f, 0.0f, 0.0f, 1.0f, 4.0f, 4.0f);
        blackQ[3] = mk_v(-0.80f,  0.10f, 0.25f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 4.0f);
        blackQ[1].pos[3] = 4.0f;
        blackQ[2].pos[3] = 4.0f;
        igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_QUADS, blackQ, 4);

        /* Fully black-fogged quad + steep black-fogged quad hitting VROW fgiC == 0 */
        p.fogEnable = 1; p.fogMode = IGFXGL_LINEAR;
        p.fogStart = 0.2f; p.fogEnd = 0.5f;
        p.fogColor[0] = 0.0f; p.fogColor[1] = 0.0f; p.fogColor[2] = 0.0f;
        p.mvStack[0][14] = -0.35f; p.mvpDirty = 1; p.stateDirty = 1;

        fogBlackQ[0] = mk_v(-0.75f,  0.05f, -0.35f, 0.9f, 0.8f, 0.7f, 1.0f, 0.0041f, 0.0041f);
        fogBlackQ[1] = mk_v( 0.75f,  0.05f, -0.35f, 0.9f, 0.8f, 0.7f, 1.0f, 1.2041f, 0.0041f);
        fogBlackQ[2] = mk_v( 0.75f, -0.15f, -0.35f, 0.9f, 0.8f, 0.7f, 1.0f, 1.2041f, 0.9041f);
        fogBlackQ[3] = mk_v(-0.75f, -0.15f, -0.35f, 0.9f, 0.8f, 0.7f, 1.0f, 0.0041f, 0.9041f);

        /* Steep black-fogged quad spanning y=57..95 (gentle slope stays in VROW & hits fgiC == 0 on bottom rows) */
        p.fogStart = 0.2f; p.fogEnd = 0.5f;
        steepQ[0] = mk_v(-0.85f, -0.18f, -0.115f, 0.9f, 0.8f, 0.7f, 1.0f, 0.0041f, 0.0041f);
        steepQ[1] = mk_v( 0.85f, -0.18f, -0.115f, 0.9f, 0.8f, 0.7f, 1.0f, 1.3041f, 0.0041f);
        steepQ[2] = mk_v( 0.85f, -0.98f, -0.55f,  0.9f, 0.8f, 0.7f, 1.0f, 1.3041f, 1.1041f);
        steepQ[3] = mk_v(-0.85f, -0.98f, -0.55f,  0.9f, 0.8f, 0.7f, 1.0f, 0.0041f, 1.1041f);

        igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_QUADS, fogBlackQ, 4);
        igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_QUADS, steepQ, 4);

        p.preTrisValid = 0;
        igfxgl_pipeline_build_bins(&p, 0, H, 32);
        for (s = 0; s < p.binNumStrips; s++) {
            y0 = p.binYStart + s * p.binStripH;
            y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
            igfxgl_raster_batch_bin(&p, &fbRef, s, y0, y1);
        }

        assert(igfxgl_pipeline_ensure_pre_tris(&p, p.primCount));
        igfxgl_pre_setup_tris_range(&p, &fbPre, 0u, p.primCount);
        p.preTrisValid = 1;
        igfxgl_pipeline_build_bins(&p, 0, H, 32);
        for (s = 0; s < p.binNumStrips; s++) {
            y0 = p.binYStart + s * p.binStripH;
            y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
            igfxgl_raster_batch_bin(&p, &fbPre, s, y0, y1);
        }

        assert_fb_depth_near(fbRef.depth, fbPre.depth, npix, 2u);
        for (k = 0; k < npix; k++) {
            int ky = (int)(k / (size_t)W);
            if (ky < 56) {
                assert((fbRef.color[k] & 0x00FFFFFFu) == (fbPre.color[k] & 0x00FFFFFFu));
            } else {
                uint32_t a = fbRef.color[k], b = fbPre.color[k];
                int dr = (int)((a >> 16) & 0xFFu) - (int)((b >> 16) & 0xFFu);
                int dg = (int)((a >>  8) & 0xFFu) - (int)((b >>  8) & 0xFFu);
                int db = (int)( a        & 0xFFu) - (int)( b        & 0xFFu);
                if (dr < 0) dr = -dr;
                if (dg < 0) dg = -dg;
                if (db < 0) db = -db;
                assert(dr <= 6 && dg <= 6 && db <= 6);
            }
        }
#if defined(__i386__)
        assert(fbPre.stripZeroRgb[0] + fbPre.stripZeroRgb[1] + fbPre.stripZeroRgb[2] > 0u);
        assert(fbPre.stripZeroRgbRows[0] + fbPre.stripZeroRgbRows[1] + fbPre.stripZeroRgbRows[2] > 0u);
#endif
        free_fb(&fbRef);
        free_fb(&fbPre);
    }

    /* 3. Opaque-black (mmx_asm_const_opaque_less): fA = 0, 0.5, 1.0 + black-fog fConst == 0 */
    {
        enum { W = 96, H = 96 };
        static const float alphas[3] = { 0.0f, 0.5f, 1.0f };
        IGFXGL_FB fbRef, fbPre;
        int ai, fogBlack;
        init_fb(&fbRef, W, H); fbRef.useMmx = 1; fbRef.useSse2 = 0;
        init_fb(&fbPre, W, H); fbPre.useMmx = 1; fbPre.useSse2 = 0;
        p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
        p.clearColor[0] = 0.7f; p.clearColor[1] = 0.6f; p.clearColor[2] = 0.5f; p.clearColor[3] = 0.3f;

        memset(g_tex, 0, sizeof(g_tex));
        g_tex[1].id = 1; g_tex[1].inUse = 1;
        g_tex[1].wrapS = IGFXGL_REPEAT; g_tex[1].wrapT = IGFXGL_REPEAT;
        g_tex[1].minFilter = IGFXGL_NEAREST; g_tex[1].magFilter = IGFXGL_NEAREST;
        g_tex[1].isOpaqueAlpha = 1u;
        g_tex[1].levels[0].pixels = tex64;
        g_tex[1].levels[0].mortonPixels = NULL;
        g_tex[1].levels[0].width = 64u; g_tex[1].levels[0].height = 64u;
        g_tex[1].levels[0].wMask = 63u; g_tex[1].levels[0].hMask = 63u;
        g_tex[1].levels[0].wShift = 6u; g_tex[1].levels[0].isPow2 = 1;

        for (ai = 0; ai < 3; ai++) {
            for (fogBlack = 0; fogBlack < 2; fogBlack++) {
                IGFXGL_VERT q[4], oddQ[4];
                int32_t s, y0, y1, rx, ry;
                float fa = alphas[ai];
                float cr = fogBlack ? 0.9f : 0.0f;
                igfxgl_pipeline_reset_batch(&p);
                p.texEnable2D[0] = 1; p.boundTex[0] = 1;
                p.texEnvMode[0] = IGFXGL_MODULATE;
                p.shadeModel = IGFXGL_FLAT;
                p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
                p.blendEnable = 0;
                p.fogEnable = fogBlack; p.fogMode = IGFXGL_LINEAR;
                p.fogStart = 0.0f; p.fogEnd = 0.4f;
                p.fogColor[0] = 0.0f; p.fogColor[1] = 0.0f; p.fogColor[2] = 0.0f;
                p.mvStack[0][14] = fogBlack ? -0.35f : 0.0f;
                p.mvpDirty = 1; p.stateDirty = 1;

                igfxgl_pipeline_clear_fb(&p, &fbRef, 0x4100u);
                igfxgl_pipeline_clear_fb(&p, &fbPre, 0x4100u);
                for (ry = 10; ry < 70; ry++) {
                    for (rx = 10; rx < 80; rx++) {
                        if (((rx + ry) & 3) == 0) {
                            fbRef.depth[ry * W + rx] = 0x00100000u;
                            fbPre.depth[ry * W + rx] = 0x00100000u;
                        }
                    }
                }

                q[0] = mk_v(-0.77f,  0.75f, fogBlack ? -0.25f : 0.2f, cr, cr, cr, fa, 0.0041f, 0.0041f);
                q[1] = mk_v( 0.79f,  0.70f, fogBlack ? -0.25f : 0.25f, cr, cr, cr, fa, 1.4041f, 0.0041f);
                q[2] = mk_v( 0.73f, -0.72f, fogBlack ? -0.25f : 0.3f, cr, cr, cr, fa, 1.4041f, 1.2041f);
                q[3] = mk_v(-0.71f, -0.76f, fogBlack ? -0.25f : 0.22f, cr, cr, cr, fa, 0.0041f, 1.2041f);

                oddQ[0] = mk_v(-0.23f,  0.20f, fogBlack ? -0.30f : 0.1f, cr, cr, cr, fa, 0.1041f, 0.1041f);
                oddQ[1] = mk_v(-0.20f,  0.20f, fogBlack ? -0.30f : 0.1f, cr, cr, cr, fa, 0.3041f, 0.1041f);
                oddQ[2] = mk_v(-0.20f, -0.20f, fogBlack ? -0.30f : 0.1f, cr, cr, cr, fa, 0.3041f, 0.4041f);
                oddQ[3] = mk_v(-0.23f, -0.20f, fogBlack ? -0.30f : 0.1f, cr, cr, cr, fa, 0.1041f, 0.4041f);

                igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_QUADS, q, 4);
                igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_QUADS, oddQ, 4);

                p.preTrisValid = 0;
                igfxgl_pipeline_build_bins(&p, 0, H, 32);
                for (s = 0; s < p.binNumStrips; s++) {
                    y0 = p.binYStart + s * p.binStripH;
                    y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                    igfxgl_raster_batch_bin(&p, &fbRef, s, y0, y1);
                }

                assert(igfxgl_pipeline_ensure_pre_tris(&p, p.primCount));
                igfxgl_pre_setup_tris_range(&p, &fbPre, 0u, p.primCount);
                p.preTrisValid = 1;
                igfxgl_pipeline_build_bins(&p, 0, H, 32);
                for (s = 0; s < p.binNumStrips; s++) {
                    y0 = p.binYStart + s * p.binStripH;
                    y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                    igfxgl_raster_batch_bin(&p, &fbPre, s, y0, y1);
                }

                assert(memcmp(fbRef.color, fbPre.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                assert(memcmp(fbRef.depth, fbPre.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            }
        }
        free_fb(&fbRef);
        free_fb(&fbPre);
    }

    /* 4. igfxgl_spans_flat_z2_mmx perspective additive (fog=0/2, zNonNeg=1/0) */
    {
        enum { W = 96, H = 96 };
        IGFXGL_FB fbS, fbM;
        int fogCase, zNegCase;
        init_fb(&fbS, W, H); fbS.useMmx = 0; fbS.useSse2 = 0;
        init_fb(&fbM, W, H); fbM.useMmx = 1; fbM.useSse2 = 0;
        p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
        p.clearColor[0] = 0.1f; p.clearColor[1] = 0.15f; p.clearColor[2] = 0.2f; p.clearColor[3] = 1.0f;

        memset(g_tex, 0, sizeof(g_tex));
        g_tex[1].id = 1; g_tex[1].inUse = 1;
        g_tex[1].wrapS = IGFXGL_REPEAT; g_tex[1].wrapT = IGFXGL_REPEAT;
        g_tex[1].minFilter = IGFXGL_NEAREST; g_tex[1].magFilter = IGFXGL_NEAREST;
        g_tex[1].isOpaqueAlpha = 1u;
        g_tex[1].levels[0].pixels = tex128;
        g_tex[1].levels[0].mortonPixels = NULL;
        g_tex[1].levels[0].width = 128u; g_tex[1].levels[0].height = 128u;
        g_tex[1].levels[0].wMask = 127u; g_tex[1].levels[0].hMask = 127u;
        g_tex[1].levels[0].wShift = 7u; g_tex[1].levels[0].isPow2 = 1;

        for (fogCase = 0; fogCase < 2; fogCase++) {
            for (zNegCase = 0; zNegCase < 2; zNegCase++) {
                IGFXGL_VERT q[4];
                int32_t s, y0, y1;
                float z0 = zNegCase ? -1.0f : 0.15f;
                float wHi = 3.5f;
                igfxgl_pipeline_reset_batch(&p);
                p.texEnable2D[0] = 1; p.boundTex[0] = 1;
                p.texEnvMode[0] = IGFXGL_MODULATE;
                p.shadeModel = IGFXGL_FLAT;
                p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
                p.blendEnable = 1; p.blendSrc = IGFXGL_ONE; p.blendDst = IGFXGL_SRC_ALPHA;
                p.fogEnable = fogCase; p.fogMode = IGFXGL_LINEAR;
                p.fogStart = 0.2f; p.fogEnd = 1.6f;
                p.fogColor[0] = 0.2f; p.fogColor[1] = 0.4f; p.fogColor[2] = 0.6f;
                p.mvStack[0][14] = fogCase ? -0.4f : 0.0f;
                p.mvpDirty = 1; p.stateDirty = 1;

                q[0] = mk_v(-0.80f, -0.75f, z0, 0.8f, 0.7f, 0.6f, 1.0f, 0.0041f, 0.0041f);
                q[1] = mk_v( 0.80f * wHi, -0.70f * wHi, 0.45f * wHi, 0.8f, 0.7f, 0.6f, 1.0f, 2.2041f, 0.0041f);
                q[2] = mk_v( 0.75f * wHi,  0.75f * wHi, 0.55f * wHi, 0.8f, 0.7f, 0.6f, 1.0f, 2.2041f, 2.1041f);
                q[3] = mk_v(-0.75f,  0.70f, 0.20f, 0.8f, 0.7f, 0.6f, 1.0f, 0.0041f, 2.1041f);
                q[1].pos[3] = wHi;
                q[2].pos[3] = wHi;

                igfxgl_pipeline_clear_fb(&p, &fbS, 0x4100u);
                igfxgl_pipeline_clear_fb(&p, &fbM, 0x4100u);
                igfxgl_pipeline_submit_prim(&p, &fbS, IGFXGL_QUADS, q, 4);

                p.preTrisValid = 0;
                igfxgl_pipeline_build_bins(&p, 0, H, 32);
                for (s = 0; s < p.binNumStrips; s++) {
                    y0 = p.binYStart + s * p.binStripH;
                    y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                    igfxgl_raster_batch_bin(&p, &fbS, s, y0, y1);
                    igfxgl_raster_batch_bin(&p, &fbM, s, y0, y1);
                }

                assert(memcmp(fbS.depth, fbM.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                if (!fogCase) {
                    assert_fb_color_near(fbS.color, fbM.color, (size_t)W * (size_t)H, 1);
                } else {
                    assert_fb_color_near(fbS.color, fbM.color, (size_t)W * (size_t)H, 6);
                }
            }
        }
        free_fb(&fbS);
        free_fb(&fbM);
    }

    free(tex512);
    free(tex256);
    free(tex128);
    free(tex64);
    igfxgl_pipeline_free(&p);
}

static void test_round16_xtile_and_fast_indexed_lines(void) {
    /* 1. 128-px X-tiler bit-exactness test (640x480, >=64 prims per strip) */
    {
        enum { W = 640, H = 480 };
        uint32_t *tex64 = (uint32_t *)malloc(64u * 64u * sizeof(uint32_t));
        IGFXGL_PIPELINE p;
        IGFXGL_FB fbBand, fbTile;
        int fogCase;
        uint32_t x, y;
        assert(tex64 != NULL);
        for (y = 0u; y < 64u; y++) {
            for (x = 0u; x < 64u; x++) {
                uint32_t r = (x * 7u + y * 3u + 13u) & 0x7Fu;
                uint32_t g = ((x ^ (y * 5u)) * 2u + 7u) & 0x7Fu;
                uint32_t b = (x * 5u + y * 9u + 19u) & 0x7Fu;
                tex64[y * 64u + x] = 0xFF000000u | (r << 16) | (g << 8) | b;
            }
        }
        memset(g_tex, 0, sizeof(g_tex));
        g_tex[1].id = 1; g_tex[1].inUse = 1;
        g_tex[1].wrapS = IGFXGL_REPEAT; g_tex[1].wrapT = IGFXGL_REPEAT;
        g_tex[1].minFilter = IGFXGL_NEAREST; g_tex[1].magFilter = IGFXGL_NEAREST;
        g_tex[1].isOpaqueAlpha = 1u;
        g_tex[1].levels[0].pixels = tex64;
        g_tex[1].levels[0].mortonPixels = NULL;
        g_tex[1].levels[0].width = 64u; g_tex[1].levels[0].height = 64u;
        g_tex[1].levels[0].wMask = 63u; g_tex[1].levels[0].hMask = 63u;
        g_tex[1].levels[0].wShift = 6u; g_tex[1].levels[0].isPow2 = 1;

        init_fb(&fbBand, W, H); fbBand.useMmx = 1; fbBand.useSse2 = 0;
        init_fb(&fbTile, W, H); fbTile.useMmx = 1; fbTile.useSse2 = 0;
        igfxgl_pipeline_init(&p);
        p.useMmx = 1; p.useSse2 = 0; p.resolve_tex = mock_resolve_tex; p.directFb = NULL;
        p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
        p.clearColor[0] = 0.08f; p.clearColor[1] = 0.12f; p.clearColor[2] = 0.16f; p.clearColor[3] = 1.0f;

        for (fogCase = 0; fogCase < 2; fogCase++) {
            uint32_t rng = 0x51A01600u + (uint32_t)fogCase * 777u;
            int pi;
            int32_t s, y0, y1;
            igfxgl_pipeline_reset_batch(&p);
            p.texEnable2D[0] = 1; p.boundTex[0] = 1;
            p.texEnvMode[0] = IGFXGL_MODULATE;
            p.shadeModel = IGFXGL_FLAT;
            p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
            p.fogEnable = fogCase; p.fogMode = IGFXGL_LINEAR;
            p.fogStart = 0.2f; p.fogEnd = 1.4f;
            p.fogColor[0] = 0.0f; p.fogColor[1] = 0.0f; p.fogColor[2] = 0.0f;
            p.mvStack[0][14] = fogCase ? -0.4f : 0.0f;
            p.mvpDirty = 1; p.stateDirty = 1;

            igfxgl_pipeline_clear_fb(&p, &fbBand, 0x4100u);
            igfxgl_pipeline_clear_fb(&p, &fbTile, 0x4100u);

            /* 120 overlapping tris/quads spanning full width & height (hits >=64 per strip -> 128-px X-tiling) */
            for (pi = 0; pi < 120; pi++) {
                float cx = r14_frand(&rng, -1.05f, 1.05f);
                float cy = r14_frand(&rng, -0.95f, 0.95f);
                float hw = r14_frand(&rng, 0.15f, 0.55f);
                float hh = r14_frand(&rng, 0.45f, 0.95f);
                float z0 = r14_frand(&rng, -0.25f, 0.55f);
                float z1 = r14_frand(&rng, -0.25f, 0.55f);
                float cr = r14_frand(&rng, 0.15f, 0.95f);
                float cg = r14_frand(&rng, 0.15f, 0.95f);
                float cb = r14_frand(&rng, 0.15f, 0.95f);
                int isPersp = (pi >= 85 && pi < 92);
                p.blendEnable = (pi & 1);
                p.blendSrc = IGFXGL_ONE; p.blendDst = IGFXGL_SRC_ALPHA;
                p.stateDirty = 1;
                if ((pi % 3) == 0) {
                    IGFXGL_VERT t[3];
                    t[0] = mk_v(cx - hw, cy - hh, z0, cr, cg, cb, 1.0f, 0.0041f, 0.0041f);
                    t[1] = mk_v(cx + hw, cy - hh * 0.6f, z1, cr, cg, cb, 1.0f, 1.4041f, 0.1041f);
                    t[2] = mk_v(cx + r14_frand(&rng, -hw, hw), cy + hh, z0, cr, cg, cb, 1.0f, 0.7041f, 1.5041f);
                    if (isPersp) {
                        t[1].pos[3] = 2.8f;
                        t[1].pos[0] *= 2.8f; t[1].pos[1] *= 2.8f; t[1].pos[2] *= 2.8f;
                    }
                    igfxgl_pipeline_submit_prim(&p, &fbBand, IGFXGL_TRIANGLES, t, 3);
                } else {
                    IGFXGL_VERT q[4];
                    q[0] = mk_v(cx - hw, cy - hh, z0, cr, cg, cb, 1.0f, 0.0041f, 0.0041f);
                    q[1] = mk_v(cx + hw, cy - hh, z1, cr, cg, cb, 1.0f, 1.2041f, 0.0041f);
                    q[2] = mk_v(cx + hw * 0.9f, cy + hh, z1, cr, cg, cb, 1.0f, 1.2041f, 1.2041f);
                    q[3] = mk_v(cx - hw * 0.9f, cy + hh, z0, cr, cg, cb, 1.0f, 0.0041f, 1.2041f);
                    if (isPersp) {
                        q[1].pos[3] = 2.5f; q[2].pos[3] = 2.5f;
                        q[1].pos[0] *= 2.5f; q[1].pos[1] *= 2.5f; q[1].pos[2] *= 2.5f;
                        q[2].pos[0] *= 2.5f; q[2].pos[1] *= 2.5f; q[2].pos[2] *= 2.5f;
                    }
                    igfxgl_pipeline_submit_prim(&p, &fbBand, IGFXGL_QUADS, q, 4);
                }
            }

            assert(igfxgl_pipeline_ensure_pre_tris(&p, p.primCount));
            igfxgl_pre_setup_tris_range(&p, &fbBand, 0u, p.primCount);
            p.preTrisValid = 1;

            /* Untiled reference */
            igfxgl_raster_batch_band(&p, &fbBand, 0, H);

            /* 128-px X-tiled binned path */
            igfxgl_pipeline_build_bins(&p, 0, H, 32);
            {
                int maxCnt = 0;
                for (s = 0; s < p.binNumStrips; s++) {
                    int cnt = (int)(p.binOffset[s + 1] - p.binOffset[s]);
                    if (cnt > maxCnt) maxCnt = cnt;
                    y0 = p.binYStart + s * p.binStripH;
                    y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                    igfxgl_raster_batch_bin(&p, &fbTile, s, y0, y1);
                }
                assert(maxCnt >= 64);
            }

            assert(memcmp(fbBand.depth, fbTile.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            if (!fogCase) {
                assert(memcmp(fbBand.color, fbTile.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            } else {
                assert_fb_color_near(fbBand.color, fbTile.color, (size_t)W * (size_t)H, 6);
            }
        }

        free_fb(&fbBand);
        free_fb(&fbTile);
        igfxgl_pipeline_free(&p);
        free(tex64);
    }

    /* 2. Fast indexed lines (precomputed x16/y16/z6 + constant-alpha smooth loop + non-const alpha) */
    {
        enum { W = 640, H = 480, NLINES = 300, NVERTS = NLINES * 2 };
        IGFXGL_LINE_VERT *uniq = (IGFXGL_LINE_VERT *)malloc((size_t)NVERTS * sizeof(IGFXGL_LINE_VERT));
        IGFXGL_VERT *verts = (IGFXGL_VERT *)malloc((size_t)NVERTS * sizeof(IGFXGL_VERT));
        uint32_t *indices = (uint32_t *)malloc((size_t)NLINES * 2u * sizeof(uint32_t));
        IGFXGL_PIPELINE p;
        IGFXGL_FB fbRef, fbFast;
        uint32_t rng = 0x11223344u;
        int i, mode;
        assert(uniq && verts && indices);

        for (i = 0; i < NLINES; i++) {
            float x0, y0, z0, x1, y1, z1;
            uint32_t c0, c1;
            if (i < 10) {
                /* Zero-length / 1-px lines */
                x0 = r14_frand(&rng, -0.8f, 0.8f);
                y0 = r14_frand(&rng, -0.8f, 0.8f);
                z0 = r14_frand(&rng, -0.4f, 0.4f);
                x1 = x0 + ((i & 1) ? 0.0f : 0.0002f);
                y1 = y0;
                z1 = z0;
            } else if (i < 40) {
                /* Long lines (steps > 256) */
                x0 = r14_frand(&rng, -0.95f, -0.2f);
                y0 = r14_frand(&rng, -0.95f,  0.95f);
                z0 = r14_frand(&rng, -0.4f,   0.4f);
                x1 = r14_frand(&rng,  0.2f,   0.95f);
                y1 = r14_frand(&rng, -0.95f,  0.95f);
                z1 = r14_frand(&rng, -0.4f,   0.4f);
            } else if (i < 260) {
                /* In-frustum short/medium lines (steps 1..256) */
                x0 = r14_frand(&rng, -0.85f, 0.85f);
                y0 = r14_frand(&rng, -0.85f, 0.85f);
                z0 = r14_frand(&rng, -0.4f,  0.4f);
                x1 = x0 + r14_frand(&rng, -0.35f, 0.35f);
                y1 = y0 + r14_frand(&rng, -0.35f, 0.35f);
                z1 = r14_frand(&rng, -0.4f,  0.4f);
            } else {
                /* Partially & fully clipped lines */
                x0 = r14_frand(&rng, -1.4f, 1.4f);
                y0 = r14_frand(&rng, -1.4f, 1.4f);
                z0 = r14_frand(&rng, -1.2f, 1.2f);
                x1 = r14_frand(&rng, -1.4f, 1.4f);
                y1 = r14_frand(&rng, -1.4f, 1.4f);
                z1 = r14_frand(&rng, -1.2f, 1.2f);
            }
            {
                uint32_t r0 = r14_lcg(&rng) & 0xFFu, g0 = r14_lcg(&rng) & 0xFFu, b0 = r14_lcg(&rng) & 0xFFu;
                uint32_t r1 = r14_lcg(&rng) & 0xFFu, g1 = r14_lcg(&rng) & 0xFFu, b1 = r14_lcg(&rng) & 0xFFu;
                uint32_t a0 = (i >= 180 && i < 220) ? (r14_lcg(&rng) & 0xFFu) : 0xFFu;
                uint32_t a1 = (i >= 180 && i < 220) ? (r14_lcg(&rng) & 0xFFu) : 0xFFu;
                if (i < 100) {
                    c0 = c1 = (a0 << 24) | (r0 << 16) | (g0 << 8) | b0;
                } else {
                    c0 = (a0 << 24) | (r0 << 16) | (g0 << 8) | b0;
                    c1 = (a1 << 24) | (r1 << 16) | (g1 << 8) | b1;
                }
            }
            uniq[i * 2].x = x0; uniq[i * 2].y = y0; uniq[i * 2].z = z0; uniq[i * 2].color = c0;
            uniq[i * 2 + 1].x = x1; uniq[i * 2 + 1].y = y1; uniq[i * 2 + 1].z = z1; uniq[i * 2 + 1].color = c1;
            verts[i * 2] = mk_v(x0, y0, z0,
                                (float)((c0 >> 16) & 0xFFu) / 255.0f,
                                (float)((c0 >>  8) & 0xFFu) / 255.0f,
                                (float)( c0        & 0xFFu) / 255.0f,
                                (float)((c0 >> 24) & 0xFFu) / 255.0f, 0.0f, 0.0f);
            verts[i * 2 + 1] = mk_v(x1, y1, z1,
                                    (float)((c1 >> 16) & 0xFFu) / 255.0f,
                                    (float)((c1 >>  8) & 0xFFu) / 255.0f,
                                    (float)( c1        & 0xFFu) / 255.0f,
                                    (float)((c1 >> 24) & 0xFFu) / 255.0f, 0.0f, 0.0f);
            indices[i * 2] = (uint32_t)(i * 2);
            indices[i * 2 + 1] = (uint32_t)(i * 2 + 1);
        }

        init_fb(&fbRef, W, H);  fbRef.useSse2 = 0;
        init_fb(&fbFast, W, H); fbFast.useSse2 = 0;
        igfxgl_pipeline_init(&p);
        p.useSse2 = 0;
        p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
        p.mvStack[0][14] = -0.3f;
        p.mvpDirty = 1;
        p.clearColor[0] = 0.0f; p.clearColor[1] = 0.0f; p.clearColor[2] = 0.0f; p.clearColor[3] = 1.0f;
        p.clearDepth = 1.0f;
        assert(igfxgl_pipeline_ensure_fast_lines(&p, NLINES) == 1);
        assert(igfxgl_pipeline_ensure_xform_verts(&p, NVERTS) == 1);

        for (mode = 0; mode < 2; mode++) {
            uint32_t outN = 0u, st3[3] = { 0u, 0u, 0u };
            int16_t mn = 32767, mx = 0;
            int32_t s, y0, y1;
            igfxgl_pipeline_reset_batch(&p);
            p.lightingEnable = 0;
            p.fogEnable = (mode == 0) ? 1 : 0;
            p.fogMode = IGFXGL_LINEAR;
            p.fogStart = 0.0f; p.fogEnd = 2.0f;
            p.fogColor[0] = 0.2f; p.fogColor[1] = 0.4f; p.fogColor[2] = 0.9f;
            p.depthTest = 1;
            p.depthMask = (mode == 0) ? 1 : 0;
            p.depthFunc = (mode == 0) ? IGFXGL_LESS : IGFXGL_LEQUAL;
            p.stateDirty = 1; p.lightsDirty = 1;
            igfxgl_pipeline_clear_fb(&p, &fbRef, 0x4100u);
            igfxgl_pipeline_clear_fb(&p, &fbFast, 0x4100u);

            igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_LINES, verts, NVERTS);
            igfxgl_raster_batch(&p, &fbRef, 1);

            igfxgl_pipeline_prepare_submit(&p, &fbFast);
            igfxgl_pipeline_fill_state(&p, &p.fastLineState);
            igfxgl_xform_line_verts_range(&p, &fbFast, &p.fastLineState, uniq, 0u, NVERTS, p.xformVerts);
            igfxgl_setup_indexed_lines_range(&p, &fbFast, &p.fastLineState,
                                             uniq, p.xformVerts, indices, 0u, NLINES,
                                             p.fastLines, p.fastLineBounds, &outN, &mn, &mx, st3);
            assert(outN > 200u);
            p.fastLineSliceStart[0] = 0u;
            p.fastLineSliceCount[0] = outN;
            p.fastLineNumSlices = 1;
            igfxgl_pipeline_build_line_bins(&p, 0, H, 64);
            for (s = 0; s < p.binNumStrips; s++) {
                y0 = p.binYStart + s * p.binStripH;
                y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                igfxgl_raster_fast_lines_bin(&p, &fbFast, s, y0, y1);
            }

            assert(memcmp(fbRef.color, fbFast.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert_fb_depth_near(fbRef.depth, fbFast.depth, (size_t)W * (size_t)H, 4u);
        }

        free(uniq);
        free(verts);
        free(indices);
        free_fb(&fbRef);
        free_fb(&fbFast);
        igfxgl_pipeline_free(&p);
    }
}

static void test_round17_sse2_bit_exact(void) {
    /* Part 1: Streaming movntdq + sfence clear with unaligned heads & small/large counts */
    {
        const uint32_t GUARD = 0xDEADBEEFu;
        const uint32_t FILL  = 0x12345678u;
        const uint32_t CAP   = 10000u;
        uint32_t *buf = (uint32_t *)malloc((size_t)(CAP + 16u) * sizeof(uint32_t));
        uint32_t offs[4] = { 0u, 1u, 2u, 3u };
        uint32_t lens[6] = { 1u, 7u, 15u, 63u, 4096u, 8192u };
        size_t oi, li, k;
        assert(buf != NULL);
        for (oi = 0u; oi < 4u; oi++) {
            for (li = 0u; li < 6u; li++) {
                uint32_t off = offs[oi], cnt = lens[li];
                for (k = 0u; k < CAP + 16u; k++) buf[k] = GUARD;
                igfxgl_clear_u32_sse2(buf + 4u + off, FILL, cnt);
                for (k = 0u; k < 4u + off; k++) assert(buf[k] == GUARD);
                for (k = 4u + off; k < 4u + off + cnt; k++) assert(buf[k] == FILL);
                for (k = 4u + off + cnt; k < CAP + 16u; k++) assert(buf[k] == GUARD);
            }
        }
        free(buf);
    }

    /* Part 2: 4-wide SSE2 line xform + setup vs scalar/x87 reference */
    {
        const int W = 320, H = 240;
        const uint32_t NLINES = 400u, NVERTS = NLINES * 2u;
        IGFXGL_PIPELINE p;
        IGFXGL_FB fbRef, fbSse;
        IGFXGL_LINE_VERT *uniq = (IGFXGL_LINE_VERT *)malloc((size_t)NVERTS * sizeof(*uniq));
        IGFXGL_XFORM_V *xfRef = (IGFXGL_XFORM_V *)malloc((size_t)NVERTS * sizeof(*xfRef));
        IGFXGL_XFORM_V *xfSse = (IGFXGL_XFORM_V *)malloc((size_t)NVERTS * sizeof(*xfSse));
        uint32_t *indices = (uint32_t *)malloc((size_t)NVERTS * sizeof(uint32_t));
        uint32_t rng = 0x1700BEEFu, i;
        int mode;
        assert(uniq && xfRef && xfSse && indices);

        for (i = 0u; i < NLINES; i++) {
            float x0 = r14_frand(&rng, -1.15f, 1.15f);
            float y0 = r14_frand(&rng, -1.15f, 1.15f);
            float z0 = r14_frand(&rng, -0.8f, 0.8f);
            float x1 = x0 + r14_frand(&rng, -0.6f, 0.6f);
            float y1 = y0 + r14_frand(&rng, -0.6f, 0.6f);
            float z1 = r14_frand(&rng, -0.5f, 0.5f);
            uint32_t c0 = 0xFF000000u | (r14_lcg(&rng) & 0x00FFFFFFu);
            uint32_t c1 = ((i & 3u) == 0u) ? c0 : (0xFF000000u | (r14_lcg(&rng) & 0x00FFFFFFu));
            uniq[i * 2u + 0u].x = x0; uniq[i * 2u + 0u].y = y0; uniq[i * 2u + 0u].z = z0; uniq[i * 2u + 0u].color = c0;
            uniq[i * 2u + 1u].x = x1; uniq[i * 2u + 1u].y = y1; uniq[i * 2u + 1u].z = z1; uniq[i * 2u + 1u].color = c1;
            indices[i * 2u + 0u] = i * 2u + 0u;
            indices[i * 2u + 1u] = i * 2u + 1u;
        }

        init_fb(&fbRef, W, H); fbRef.useSse2 = 0;
        init_fb(&fbSse, W, H); fbSse.useSse2 = 1;
        igfxgl_pipeline_init(&p);
        p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
        p.mvStack[0][14] = -0.35f; p.mvpDirty = 1;
        p.clearColor[3] = 1.0f; p.clearDepth = 1.0f;
        assert(igfxgl_pipeline_ensure_fast_lines(&p, NLINES));
        assert(igfxgl_pipeline_ensure_xform_verts(&p, NVERTS));

        for (mode = 0; mode < 2; mode++) {
            uint32_t outRef = 0u, outSse = 0u, stR[3] = { 0u, 0u, 0u }, stS[3] = { 0u, 0u, 0u };
            int16_t mnR = 32767, mxR = 0, mnS = 32767, mxS = 0;
            int32_t s, y0, y1;
            igfxgl_pipeline_reset_batch(&p);
            p.lightingEnable = 0;
            p.fogEnable = (mode == 1) ? 1 : 0;
            p.fogMode = IGFXGL_LINEAR;
            p.fogStart = 0.0f; p.fogEnd = 1.2f;
            p.fogColor[0] = 0.1f; p.fogColor[1] = 0.3f; p.fogColor[2] = 0.7f;
            p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
            p.stateDirty = 1; p.lightsDirty = 1;

            p.useSse2 = 0;
            igfxgl_pipeline_clear_fb(&p, &fbRef, 0x4100u);
            igfxgl_pipeline_prepare_submit(&p, &fbRef);
            igfxgl_pipeline_fill_state(&p, &p.fastLineState);
            igfxgl_xform_line_verts_range(&p, &fbRef, &p.fastLineState, uniq, 0u, NVERTS, xfRef);
            igfxgl_setup_indexed_lines_range(&p, &fbRef, &p.fastLineState,
                                             uniq, xfRef, indices, 0u, NLINES,
                                             p.fastLines, p.fastLineBounds, &outRef, &mnR, &mxR, stR);
            p.fastLineSliceStart[0] = 0u; p.fastLineSliceCount[0] = outRef; p.fastLineNumSlices = 1;
            igfxgl_pipeline_build_line_bins(&p, 0, H, 64);
            for (s = 0; s < p.binNumStrips; s++) {
                y0 = p.binYStart + s * p.binStripH;
                y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                igfxgl_raster_fast_lines_bin(&p, &fbRef, s, y0, y1);
            }

            p.useSse2 = 1;
            igfxgl_pipeline_clear_fb(&p, &fbSse, 0x4100u);
            igfxgl_pipeline_prepare_submit(&p, &fbSse);
            igfxgl_pipeline_fill_state(&p, &p.fastLineState);
            igfxgl_xform_line_verts_range_sse2(&p, &fbSse, &p.fastLineState, uniq, 0u, NVERTS, xfSse);
            igfxgl_setup_indexed_lines_range_sse2(&p, &fbSse, &p.fastLineState,
                                                  uniq, xfSse, indices, 0u, NLINES,
                                                  p.fastLines, p.fastLineBounds, &outSse, &mnS, &mxS, stS);
            assert(outRef == outSse);
            p.fastLineSliceStart[0] = 0u; p.fastLineSliceCount[0] = outSse; p.fastLineNumSlices = 1;
            igfxgl_pipeline_build_line_bins(&p, 0, H, 64);
            for (s = 0; s < p.binNumStrips; s++) {
                y0 = p.binYStart + s * p.binStripH;
                y1 = (y0 + p.binStripH > H) ? H : (y0 + p.binStripH);
                igfxgl_raster_fast_lines_bin(&p, &fbSse, s, y0, y1);
            }

            /* Under __IGFXGL_HOST_TEST__, gl_ftoi_round uses round-half-up while
             * SSE2 _mm_cvtss_si32 matches real x87 fistpl round-to-nearest-even. */
            assert_fb_depth_near(fbRef.depth, fbSse.depth, (size_t)W * (size_t)H, 4u);
            if (mode == 0) {
                assert(memcmp(fbRef.color, fbSse.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            } else {
                assert_fb_color_near(fbRef.color, fbSse.color, (size_t)W * (size_t)H, 1);
            }
        }

        free(uniq); free(xfRef); free(xfSse); free(indices);
        free_fb(&fbRef); free_fb(&fbSse);
        igfxgl_pipeline_free(&p);
    }

    /* Part 3: SSE2 pre-setup + all 18 4-px SSE2 leaf kernels vs MMX/scalar reference */
    {
        const int W = 320, H = 240;
        const int sizes[4] = { 512, 256, 128, 64 };
        IGFXGL_PIPELINE p;
        IGFXGL_FB fbRef, fbSse;
        int si, blendIdx, identIdx, fogCase;

        init_fb(&fbRef, W, H); fbRef.useMmx = 1; fbRef.useSse2 = 0; fbRef.ignoreDstAlpha = 1u;
        init_fb(&fbSse, W, H); fbSse.useMmx = 1; fbSse.useSse2 = 1; fbSse.ignoreDstAlpha = 1u;
        igfxgl_pipeline_init(&p);
        p.resolve_tex = mock_resolve_tex;
        p.directFb = NULL;
        p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
        p.clearColor[0] = 0.08f; p.clearColor[1] = 0.12f; p.clearColor[2] = 0.18f; p.clearColor[3] = 1.0f;
        p.clearDepth = 1.0f;

        for (si = 0; si < 4; si++) {
            int sz = sizes[si];
            uint32_t *texPx = (uint32_t *)malloc((size_t)sz * (size_t)sz * sizeof(uint32_t));
            int x, y;
            IGFXGL_TEX_OBJ *tx;
            assert(texPx != NULL);
            for (y = 0; y < sz; y++) {
                for (x = 0; x < sz; x++) {
                    uint32_t r = (uint32_t)((x * 255) / sz);
                    uint32_t g = (uint32_t)((y * 255) / sz);
                    uint32_t b = (uint32_t)(((x ^ y) * 255) / sz);
                    texPx[(size_t)y * (size_t)sz + (size_t)x] = 0xFF000000u | (r << 16) | (g << 8) | b;
                }
            }
            memset(g_tex, 0, sizeof(g_tex));
            tx = &g_tex[1];
            tx->id = 1; tx->inUse = 1;
            tx->minFilter = IGFXGL_NEAREST; tx->magFilter = IGFXGL_NEAREST;
            tx->wrapS = IGFXGL_REPEAT; tx->wrapT = IGFXGL_REPEAT;
            tx->isOpaqueAlpha = 1u;
            tx->levels[0].width = (uint32_t)sz; tx->levels[0].height = (uint32_t)sz;
            tx->levels[0].wMask = (uint32_t)(sz - 1); tx->levels[0].hMask = (uint32_t)(sz - 1);
            tx->levels[0].wShift = (uint8_t)(si == 0 ? 9 : (si == 1 ? 8 : (si == 2 ? 7 : 6)));
            tx->levels[0].isPow2 = 1;
            tx->levels[0].pixels = texPx;
            tx->levels[0].mortonPixels = NULL;

            for (blendIdx = 0; blendIdx < 2; blendIdx++) {
                for (identIdx = 0; identIdx < 2; identIdx++) {
                    for (fogCase = 0; fogCase < 3; fogCase++) {
                        uint8_t uvShift = 0u;
                        uint8_t bm = blendIdx ? 8u : 0u;
                        int ident = (identIdx && fogCase == 0) ? 1 : 0;
                        int zOnly = (blendIdx && !identIdx && fogCase == 0);
                        int constOp = (!blendIdx && !identIdx && fogCase == 0 && si == 0);
                        igfxgl_leaf_fn_t fn;
                        IGFXGL_MMX_ASM_ARGS a;
                        IGFXGL_MMX_ASM_ROW rows[40];
                        IGFXGL_MMX_ASM_VROW vrows[40];
                        uint32_t cmul16 = ident ? 256u : 192u;
                        uint32_t cadd16 = ident ? 128u : 64u;
                        uint64_t cm = ((uint64_t)cmul16) | ((uint64_t)cmul16 << 16) |
                                      ((uint64_t)cmul16 << 32) | (256ull << 48);
                        uint64_t ca = ((uint64_t)cadd16) | ((uint64_t)cadd16 << 16) |
                                      ((uint64_t)cadd16 << 32) | (128ull << 48);
                        int ry;

                        if (zOnly) { cm = 0x0100000000000000ull; ca = 0x0080000000000000ull; }
                        fn = igfxgl_sse2_pick_leaf(
                            bm, 0, (uint32_t)(sz - 1), (uint32_t)(sz - 1),
                            ident, 1, (zOnly || constOp) ? 1 : 0, 1, constOp ? 1 : 0, &uvShift);
                        assert(fn != NULL);

                        /* Verify SSE2 pre-setup produces identical preTris flags as i586 */
                        igfxgl_pipeline_reset_batch(&p);
                        p.texEnable2D[0] = 1; p.boundTex[0] = 1;
                        p.texEnvMode[0] = ident ? IGFXGL_REPLACE : IGFXGL_MODULATE;
                        p.shadeModel = IGFXGL_FLAT;
                        p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
                        p.blendEnable = blendIdx ? 1 : 0;
                        p.blendSrc = IGFXGL_ONE; p.blendDst = IGFXGL_SRC_ALPHA;
                        p.fogEnable = (fogCase > 0) ? 1 : 0;
                        p.fogMode = IGFXGL_LINEAR;
                        p.fogStart = 0.0f; p.fogEnd = (fogCase == 2) ? 0.5f : 2.0f;
                        p.mvStack[0][14] = (fogCase > 0) ? -0.3f : 0.0f;
                        p.mvpDirty = 1; p.stateDirty = 1;

                        {
                            IGFXGL_VERT q[4];
                            q[0] = mk_v(-0.8f, -0.7f, 0.2f, 1.0f, 0.8f, 0.6f, 1.0f, 0.01f, 0.01f);
                            q[1] = mk_v( 0.8f, -0.7f, 0.3f, 1.0f, 0.8f, 0.6f, 1.0f, 1.25f, 0.01f);
                            q[2] = mk_v( 0.7f,  0.7f, 0.25f,1.0f, 0.8f, 0.6f, 1.0f, 1.25f, 1.25f);
                            q[3] = mk_v(-0.7f,  0.7f, 0.15f,1.0f, 0.8f, 0.6f, 1.0f, 0.01f, 1.25f);
                            igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_QUADS, q, 4);
                        }
                        assert(igfxgl_pipeline_ensure_pre_tris(&p, p.primCount));
                        p.useSse2 = 0;
                        igfxgl_pipeline_clear_fb(&p, &fbRef, 0x4100u);
                        igfxgl_pipeline_clear_fb(&p, &fbSse, 0x4100u);
                        igfxgl_pre_setup_tris_range(&p, &fbRef, 0u, p.primCount);
                        {
                            uint8_t refFlag = p.preTris[0].flags;
                            p.useSse2 = 1;
                            igfxgl_pre_setup_tris_range_sse2(&p, &fbSse, 0u, p.primCount);
                            assert(p.preTris[0].flags == refFlag);
                        }

                        /* Direct leaf bit-exact test against scalar reference */
                        memset(&a, 0, sizeof(a));
                        a.texPx = texPx;
                        a.dz6 = 37;
                        a.hMask = (uint32_t)(sz - 1);
                        a.wMask = (uint32_t)(sz - 1);
                        a.dv16 = (uint32_t)(0x00003333u << uvShift);
                        a.du16 = (uint32_t)(0x00005555u << uvShift);
                        a.cMinusZ = (uintptr_t)fbSse.color - (uintptr_t)fbSse.depth;
                        a.wShift = tx->levels[0].wShift;
                        a.cmul = cm; a.cadd = ca;
                        a.extra = constOp ? 0xFF000000ull : 0u;

                        /* Seed depth buffer so some pixels pass and some fail */
                        for (ry = 0; ry < 40; ry++) {
                            int rx;
                            for (rx = 0; rx < 83; rx++) {
                                uint32_t zSeed = ((rx + ry) & 3) ? 0x00500000u : 0x00000100u;
                                fbRef.depth[(size_t)(20 + ry) * (size_t)W + (size_t)(30 + rx)] = zSeed;
                                fbSse.depth[(size_t)(20 + ry) * (size_t)W + (size_t)(30 + rx)] = zSeed;
                                fbRef.color[(size_t)(20 + ry) * (size_t)W + (size_t)(30 + rx)] = 0xFF102030u;
                                fbSse.color[(size_t)(20 + ry) * (size_t)W + (size_t)(30 + rx)] = 0xFF102030u;
                            }
                        }

                        if (fogCase == 2 && !zOnly && !constOp) {
                            for (ry = 0; ry < 40; ry++) {
                                uint32_t rm = (uint32_t)(128 + (ry * 3));
                                uint64_t rcm = ((uint64_t)rm) | ((uint64_t)rm << 16) | ((uint64_t)rm << 32) | (256ull << 48);
                                uint64_t rca = 0x0080004000400040ull;
                                vrows[ry].zDst = fbSse.depth + (size_t)(20 + ry) * (size_t)W + 30u;
                                vrows[ry].zEnd = vrows[ry].zDst + (41u + (uint32_t)(ry & 7));
                                vrows[ry].z6   = 0x00100000 + ry * 123;
                                vrows[ry].v16  = (uint32_t)(ry * 0x1000u) << uvShift;
                                vrows[ry].u16  = (uint32_t)(ry * 0x0800u) << uvShift;
                                vrows[ry].padV = 0u;
                                vrows[ry].cmul = rcm;
                                vrows[ry].cadd = rca;
                            }
                            a.rowCur = (const uint8_t *)vrows;
                            a.rowEnd = (const uint8_t *)(vrows + 40);
                            a.rowStride = (uint32_t)sizeof(IGFXGL_MMX_ASM_VROW);
                            fn(&a);
                            for (ry = 0; ry < 40; ry++) {
                                uint32_t *zd = fbRef.depth + (size_t)(20 + ry) * (size_t)W + 30u;
                                uint32_t *cd = fbRef.color + (size_t)(20 + ry) * (size_t)W + 30u;
                                int len = 41 + (ry & 7), px;
                                uint32_t z6U = (uint32_t)(0x00100000 + ry * 123);
                                uint32_t u = (uint32_t)(ry * 0x0800u);
                                uint32_t v = (uint32_t)(ry * 0x1000u);
                                uint32_t rm = (uint32_t)(128 + (ry * 3));
                                for (px = 0; px < len; px++) {
                                    uint32_t zc = z6U >> 6;
                                    if (zc < zd[px]) {
                                        uint32_t t = texPx[(((v >> 16) & (uint32_t)(sz - 1)) << a.wShift) |
                                                           ((u >> 16) & (uint32_t)(sz - 1))];
                                        uint32_t b = (( t        & 0xFFu) * rm + 0x40u) >> 8;
                                        uint32_t g = (((t >>  8) & 0xFFu) * rm + 0x40u) >> 8;
                                        uint32_t r = (((t >> 16) & 0xFFu) * rm + 0x40u) >> 8;
                                        uint32_t al = (((t >> 24) & 0xFFu) * 256u + 0x80u) >> 8;
                                        uint32_t s;
                                        if (b > 255u) b = 255u;
                                        if (g > 255u) g = 255u;
                                        if (r > 255u) r = 255u;
                                        if (al > 255u) al = 255u;
                                        s = b | (g << 8) | (r << 16) | (al << 24);
                                        if (blendIdx) {
                                            uint32_t d = cd[px];
                                            uint32_t db = (d & 0xFFu) + (s & 0xFFu);
                                            uint32_t dg = ((d >> 8) & 0xFFu) + ((s >> 8) & 0xFFu);
                                            uint32_t dr = ((d >> 16) & 0xFFu) + ((s >> 16) & 0xFFu);
                                            uint32_t da = ((d >> 24) & 0xFFu) + ((s >> 24) & 0xFFu);
                                            if (db > 255u) db = 255u;
                                            if (dg > 255u) dg = 255u;
                                            if (dr > 255u) dr = 255u;
                                            if (da > 255u) da = 255u;
                                            cd[px] = db | (dg << 8) | (dr << 16) | (da << 24);
                                        } else {
                                            cd[px] = s;
                                        }
                                        zd[px] = zc;
                                    }
                                    z6U += (uint32_t)a.dz6;
                                    u += 0x00005555u; v += 0x00003333u;
                                }
                            }
                        } else {
                            for (ry = 0; ry < 40; ry++) {
                                rows[ry].zDst = fbSse.depth + (size_t)(20 + ry) * (size_t)W + 30u;
                                rows[ry].zEnd = rows[ry].zDst + (41u + (uint32_t)(ry & 7));
                                rows[ry].z6   = 0x00100000 + ry * 123;
                                rows[ry].v16  = (uint32_t)(ry * 0x1000u) << uvShift;
                                rows[ry].u16  = (uint32_t)(ry * 0x0800u) << uvShift;
                            }
                            a.rowCur = (const uint8_t *)rows;
                            a.rowEnd = (const uint8_t *)(rows + 40);
                            a.rowStride = (uint32_t)sizeof(IGFXGL_MMX_ASM_ROW);
                            fn(&a);
                            for (ry = 0; ry < 40; ry++) {
                                uint32_t *zd = fbRef.depth + (size_t)(20 + ry) * (size_t)W + 30u;
                                uint32_t *cd = fbRef.color + (size_t)(20 + ry) * (size_t)W + 30u;
                                int len = 41 + (ry & 7), px;
                                uint32_t z6U = (uint32_t)(0x00100000 + ry * 123);
                                uint32_t u = (uint32_t)(ry * 0x0800u);
                                uint32_t v = (uint32_t)(ry * 0x1000u);
                                for (px = 0; px < len; px++) {
                                    uint32_t zc = z6U >> 6;
                                    if (zc < zd[px]) {
                                        if (zOnly) {
                                            zd[px] = zc;
                                        } else if (constOp) {
                                            cd[px] = 0xFF000000u;
                                            zd[px] = zc;
                                        } else {
                                            uint32_t t = texPx[(((v >> 16) & (uint32_t)(sz - 1)) << a.wShift) |
                                                               ((u >> 16) & (uint32_t)(sz - 1))];
                                            uint32_t s = t;
                                            if (!ident) {
                                                uint32_t b = (( t        & 0xFFu) * cmul16 + cadd16) >> 8;
                                                uint32_t g = (((t >>  8) & 0xFFu) * cmul16 + cadd16) >> 8;
                                                uint32_t r = (((t >> 16) & 0xFFu) * cmul16 + cadd16) >> 8;
                                                uint32_t al = (((t >> 24) & 0xFFu) * 256u + 128u) >> 8;
                                                if (b > 255u) b = 255u;
                                                if (g > 255u) g = 255u;
                                                if (r > 255u) r = 255u;
                                                if (al > 255u) al = 255u;
                                                s = b | (g << 8) | (r << 16) | (al << 24);
                                            }
                                            if (blendIdx) {
                                                uint32_t d = cd[px];
                                                uint32_t db = (d & 0xFFu) + (s & 0xFFu);
                                                uint32_t dg = ((d >> 8) & 0xFFu) + ((s >> 8) & 0xFFu);
                                                uint32_t dr = ((d >> 16) & 0xFFu) + ((s >> 16) & 0xFFu);
                                                uint32_t da = ((d >> 24) & 0xFFu) + ((s >> 24) & 0xFFu);
                                                if (db > 255u) db = 255u;
                                                if (dg > 255u) dg = 255u;
                                                if (dr > 255u) dr = 255u;
                                                if (da > 255u) da = 255u;
                                                cd[px] = db | (dg << 8) | (dr << 16) | (da << 24);
                                            } else {
                                                cd[px] = s;
                                            }
                                            zd[px] = zc;
                                        }
                                    }
                                    z6U += (uint32_t)a.dz6;
                                    u += 0x00005555u; v += 0x00003333u;
                                }
                            }
                        }

                        /* Under __IGFXGL_HOST_TEST__, keep strict depth memcmp == 0 for SSE2 leaves */
                        assert(memcmp(fbRef.depth, fbSse.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                        assert(memcmp(fbRef.color, fbSse.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                    }
                }
            }
            free(texPx);
            tx->levels[0].pixels = NULL;
        }

        free_fb(&fbRef); free_fb(&fbSse);
        igfxgl_pipeline_free(&p);
    }
}

static void test_round21_mat_quads_bit_exact(void) {
    const int W = 256, H = 256;
    const uint32_t NQUADS = 200u, NMAT = 8u, NTEX = 4u;
    IGFXGL_PIPELINE p;
    IGFXGL_FB fbRef, fbSc, fbS1, fbS2;
    IGFXGL_DL_MAT_QUAD quads[200];
    IGFXGL_DL_MAT_ENTRY mats[8];
    uint32_t *texPx[4];
    uint32_t rng = 0x21C0FFEEu, i, t;
    int normCase, fogCase;
    for (t = 0u; t < NTEX; t++) {
        texPx[t] = (uint32_t *)malloc(64u * 64u * sizeof(uint32_t));
        assert(texPx[t] != NULL);
        for (i = 0u; i < 64u * 64u; i++) {
            uint32_t r = (i * (13u + t * 5u) + t * 41u) & 255u;
            uint32_t g = (i * (7u + t * 11u) + t * 73u) & 255u;
            uint32_t b = (i * (29u + t * 3u) + t * 19u) & 255u;
            texPx[t][i] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
    }
    for (i = 0u; i < NMAT; i++) {
        memset(&mats[i], 0, sizeof(mats[i]));
        mats[i].mask = IGFXGL_MATM_DIFFUSE | IGFXGL_MATM_SPECULAR | IGFXGL_MATM_SHININESS;
        mats[i].mat.diffuse[0] = r14_frand(&rng, 0.2f, 1.0f);
        mats[i].mat.diffuse[1] = r14_frand(&rng, 0.2f, 1.0f);
        mats[i].mat.diffuse[2] = r14_frand(&rng, 0.2f, 1.0f);
        mats[i].mat.diffuse[3] = 1.0f;
        mats[i].mat.specular[0] = 0.8f;
        mats[i].mat.specular[1] = 0.7f;
        mats[i].mat.specular[2] = 0.9f;
        mats[i].mat.specular[3] = 1.0f;
        mats[i].mat.shininess = 16.0f;
        if ((i & 1u) != 0u) {
            mats[i].mask = IGFXGL_MATM_DIFFUSE; /* partial override */
        }
    }
    for (i = 0u; i < NQUADS; i++) {
        float cx = r14_frand(&rng, -1.1f, 1.1f);
        float cy = r14_frand(&rng, -1.1f, 1.1f);
        float cz = r14_frand(&rng, -0.5f, 0.5f);
        float sz = r14_frand(&rng, 0.1f, 0.35f);
        float nx = r14_frand(&rng, -0.4f, 0.4f);
        float ny = r14_frand(&rng, -0.4f, 0.4f);
        float nz = 1.0f;
        int flip = ((i % 5u) == 0u);
        float s0 = r14_frand(&rng, 0.0f, 0.5f), t0 = r14_frand(&rng, 0.0f, 0.5f);
        float dx[4] = { -sz, flip ? -sz : sz, sz, flip ? sz : -sz };
        float dy[4] = { -sz, flip ? sz : -sz, sz, flip ? -sz : sz };
        float su[4] = { s0, s0 + 0.5f, s0 + 0.5f, s0 };
        float tv[4] = { t0, t0, t0 + 0.5f, t0 + 0.5f };
        int k;
        for (k = 0; k < 4; k++) {
            quads[i].v[k].x = cx + dx[k];
            quads[i].v[k].y = cy + dy[k];
            quads[i].v[k].z = cz + r14_frand(&rng, -0.05f, 0.05f);
            quads[i].v[k].nx = nx;
            quads[i].v[k].ny = ny;
            quads[i].v[k].nz = nz;
            quads[i].v[k].s = su[k];
            quads[i].v[k].t = tv[k];
            quads[i].v[k].color = 0xFFFFFFFFu;
        }
        quads[i].matIdx = i % NMAT;
        quads[i].texIdx = i % NTEX;
        quads[i].flags = 1u;
    }

    init_fb(&fbRef, W, H); fbRef.useSse2 = 0;
    init_fb(&fbSc, W, H);  fbSc.useSse2 = 0;
    init_fb(&fbS1, W, H);  fbS1.useSse2 = 1;
    init_fb(&fbS2, W, H);  fbS2.useSse2 = 1;
    igfxgl_pipeline_init(&p);
    p.resolve_tex = mock_resolve_tex;
    for (t = 0u; t < NTEX; t++) {
        IGFXGL_TEX_OBJ *tx = &g_tex[1u + t];
        memset(tx, 0, sizeof(*tx));
        tx->inUse = 1; tx->id = 1u + t;
        tx->wrapS = IGFXGL_REPEAT; tx->wrapT = IGFXGL_REPEAT;
        tx->minFilter = IGFXGL_NEAREST; tx->magFilter = IGFXGL_NEAREST;
        tx->isOpaqueAlpha = 1;
        tx->levels[0].width = 64u; tx->levels[0].height = 64u;
        tx->levels[0].wMask = 63u; tx->levels[0].hMask = 63u;
        tx->levels[0].wShift = 6u; tx->levels[0].isPow2 = 1;
        tx->levels[0].pixels = texPx[t];
    }

    p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
    p.mvStack[0][14] = -0.35f; p.mvpDirty = 1; p.normalDirty = 1;
    p.clearColor[3] = 1.0f; p.clearDepth = 1.0f;
    p.lightingEnable = 1; p.useDirtyLights = 1;
    p.cullFace = 1; p.cullFaceMode = IGFXGL_BACK; p.frontFace = IGFXGL_CCW;
    p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
    p.texEnable2D[0] = 1; p.boundTex[0] = 1u; p.texEnvMode[0] = IGFXGL_MODULATE;
    p.blendEnable = 1; p.blendSrc = IGFXGL_SRC_ALPHA; p.blendDst = IGFXGL_ONE;
    p.lights[0].enabled = 1;
    p.lights[0].position[0] = 0.3f; p.lights[0].position[1] = 0.4f;
    p.lights[0].position[2] = 1.5f; p.lights[0].position[3] = 1.0f;
    p.lights[0].diffuse[0] = 1.0f; p.lights[0].diffuse[1] = 0.9f; p.lights[0].diffuse[2] = 0.8f;
    p.lights[0].specular[0] = 1.0f; p.lights[0].specular[1] = 1.0f; p.lights[0].specular[2] = 1.0f;
    p.lights[0].constAtten = 1.0f; p.lights[0].linAtten = 0.0f; p.lights[0].quadAtten = 0.0f;
    p.lights[0].spotCutoff = 180.0f;

    for (normCase = 0; normCase < 2; normCase++) {
        p.normalizeEnable = normCase;
        for (fogCase = 0; fogCase < 3; fogCase++) {
            uint32_t stIdxMap[4];
            IGFXGL_MATERIAL baseMat;
            IGFXGL_PRIM scPr[512], s1Pr[512], s2PrA[256], s2PrB[256];
            uint32_t scBn[512], s1Bn[512], s2BnA[256], s2BnB[256];
            IGFXGL_QUAD_SLICE_OUT oSc, oS1, oA, oB;

            p.fogEnable = 1;
            p.fogMode = (fogCase == 0) ? IGFXGL_LINEAR : ((fogCase == 1) ? IGFXGL_EXP : IGFXGL_EXP2);
            p.fogStart = 0.0f; p.fogEnd = 2.0f; p.fogDensity = 0.8f;
            p.fogColor[0] = 0.1f; p.fogColor[1] = 0.2f; p.fogColor[2] = 0.5f;
            p.boundTex[0] = 1u;
            p.stateDirty = 1; p.lightsDirty = 1; p.lightGeomDirty = 1;

            /* Scalar reference */
            igfxgl_pipeline_reset_batch(&p);
            igfxgl_pipeline_clear_fb(&p, &fbRef, 0x4100u);
            igfxgl_pipeline_prepare_submit(&p, &fbRef);
            baseMat = p.matFront;
            for (i = 0u; i < NQUADS; i++) {
                IGFXGL_VERT v[4];
                int k;
                p.boundTex[0] = 1u + quads[i].texIdx;
                p.stateDirty = 1;
                p.matFront = baseMat;
                igfxgl_apply_mat_entry(&p.matFront, &mats[quads[i].matIdx]);
                p.lightsDirty = 1;
                for (k = 0; k < 4; k++) {
                    memset(&v[k], 0, sizeof(v[k]));
                    v[k].pos[0] = quads[i].v[k].x; v[k].pos[1] = quads[i].v[k].y;
                    v[k].pos[2] = quads[i].v[k].z; v[k].pos[3] = 1.0f;
                    v[k].normal[0] = quads[i].v[k].nx; v[k].normal[1] = quads[i].v[k].ny;
                    v[k].normal[2] = quads[i].v[k].nz;
                    v[k].tex[0][0] = quads[i].v[k].s; v[k].tex[0][1] = quads[i].v[k].t;
                    v[k].tex[0][3] = 1.0f;
                }
                igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_QUADS, v, 4u);
            }
            assert(p.primCount > 50u);
            igfxgl_raster_batch(&p, &fbRef, 1);

            /* Restore baseMat & build per-texture state map for range tests */
            p.matFront = baseMat;
            p.lightsDirty = 1; p.lightGeomDirty = 1; p.stateDirty = 1;
            igfxgl_pipeline_reset_batch(&p);
            igfxgl_pipeline_prepare_submit(&p, &fbSc);
            for (t = 0u; t < NTEX; t++) {
                p.boundTex[0] = 1u + t;
                p.stateDirty = 1;
                stIdxMap[t] = igfxgl_pipeline_ensure_state(&p);
            }

            memset(&oSc, 0, sizeof(oSc));
            oSc.prims = scPr; oSc.bounds = scBn; oSc.cap = 512u; oSc.minY = 32767;
            igfxgl_submit_mat_quads_range(&p, &fbSc, stIdxMap, &baseMat, mats, quads, 0u, NQUADS, 0, &oSc);
            assert(!oSc.overflow && oSc.count > 50u);
            memcpy(p.prims, oSc.prims, (size_t)oSc.count * sizeof(IGFXGL_PRIM));
            memcpy(p.primBounds, oSc.bounds, (size_t)oSc.count * sizeof(uint32_t));
            p.primCount = oSc.count; p.batchMinY = oSc.minY; p.batchMaxY = oSc.maxY;
            igfxgl_pipeline_clear_fb(&p, &fbSc, 0x4100u);
            igfxgl_raster_batch(&p, &fbSc, 1);

            /* 1-slice SSE2 */
            memset(&oS1, 0, sizeof(oS1));
            oS1.prims = s1Pr; oS1.bounds = s1Bn; oS1.cap = 512u; oS1.minY = 32767;
            igfxgl_submit_mat_quads_range_sse2(&p, &fbS1, stIdxMap, &baseMat, mats, quads, 0u, NQUADS, 0, &oS1);
            assert(!oS1.overflow && oS1.count == oSc.count);
            memcpy(p.prims, oS1.prims, (size_t)oS1.count * sizeof(IGFXGL_PRIM));
            memcpy(p.primBounds, oS1.bounds, (size_t)oS1.count * sizeof(uint32_t));
            p.primCount = oS1.count; p.batchMinY = oS1.minY; p.batchMaxY = oS1.maxY;
            igfxgl_pipeline_clear_fb(&p, &fbS1, 0x4100u);
            igfxgl_raster_batch(&p, &fbS1, 1);

            /* 2-slice SSE2 */
            memset(&oA, 0, sizeof(oA));
            oA.prims = s2PrA; oA.bounds = s2BnA; oA.cap = 256u; oA.minY = 32767;
            memset(&oB, 0, sizeof(oB));
            oB.prims = s2PrB; oB.bounds = s2BnB; oB.cap = 256u; oB.minY = 32767;
            igfxgl_submit_mat_quads_range_sse2(&p, &fbS2, stIdxMap, &baseMat, mats, quads, 0u, NQUADS / 2u, 0, &oA);
            igfxgl_submit_mat_quads_range_sse2(&p, &fbS2, stIdxMap, &baseMat, mats, quads, NQUADS / 2u, NQUADS / 2u, 0, &oB);
            assert(!oA.overflow && !oB.overflow && oA.count + oB.count == oS1.count);
            memcpy(p.prims, oA.prims, (size_t)oA.count * sizeof(IGFXGL_PRIM));
            memcpy(p.primBounds, oA.bounds, (size_t)oA.count * sizeof(uint32_t));
            memcpy(p.prims + oA.count, oB.prims, (size_t)oB.count * sizeof(IGFXGL_PRIM));
            memcpy(p.primBounds + oA.count, oB.bounds, (size_t)oB.count * sizeof(uint32_t));
            p.primCount = oA.count + oB.count;
            p.batchMinY = (oA.minY < oB.minY) ? oA.minY : oB.minY;
            p.batchMaxY = (oA.maxY > oB.maxY) ? oA.maxY : oB.maxY;
            igfxgl_pipeline_clear_fb(&p, &fbS2, 0x4100u);
            igfxgl_raster_batch(&p, &fbS2, 1);

            assert(memcmp(fbS1.color, fbS2.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fbS1.depth, fbS2.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert_fb_color_near(fbRef.color, fbSc.color, (size_t)W * (size_t)H, 1);
            assert_fb_depth_near(fbRef.depth, fbSc.depth, (size_t)W * (size_t)H, 2u);
            assert_fb_depth_near(fbRef.depth, fbS1.depth, (size_t)W * (size_t)H, 2u);
            {
                size_t px, npix = (size_t)W * (size_t)H, edgeDiff = 0u;
                for (px = 0u; px < npix; px++) {
                    uint32_t a = fbRef.color[px], b = fbS1.color[px];
                    int dr = (int)((a >> 16) & 255u) - (int)((b >> 16) & 255u);
                    int dg = (int)((a >>  8) & 255u) - (int)((b >>  8) & 255u);
                    int db = (int)( a        & 255u) - (int)( b        & 255u);
                    int da = (int)((a >> 24) & 255u) - (int)((b >> 24) & 255u);
                    if (dr < 0) dr = -dr;
                    if (dg < 0) dg = -dg;
                    if (db < 0) db = -db;
                    if (da < 0) da = -da;
                    if (dr > 1 || dg > 1 || db > 1 || da > 1) {
                        /* Permit <= 1-ULP rcp_ps edge/Z-tie pixel flip only */
                        assert(fbRef.depth[px] != fbS1.depth[px]);
                        edgeDiff++;
                    }
                }
                assert(edgeDiff <= 4u);
            }
        }
    }

    for (t = 0u; t < NTEX; t++) {
        free(texPx[t]);
        g_tex[1u + t].levels[0].pixels = NULL;
    }
    free_fb(&fbRef); free_fb(&fbSc); free_fb(&fbS1); free_fb(&fbS2);
    igfxgl_pipeline_free(&p);
}

static void test_round23_state_tris_bit_exact(void) {
    const int W = 256, H = 256;
    const uint32_t NTRIS = 240u, NMAT = 8u, NTEX = 4u, NST = 8u;
    IGFXGL_PIPELINE p;
    IGFXGL_FB fbRef, fbSc, fbS1, fbS2;
    IGFXGL_DL_STATE_TRI tris[240];
    IGFXGL_DL_MAT_ENTRY mats[8];
    IGFXGL_DL_TRI_STATE states[8];
    uint32_t *texPx[4];
    uint32_t rng = 0x23CAFE01u, i, t, s;
    int normCase, fogCase;
    for (t = 0u; t < NTEX; t++) {
        texPx[t] = (uint32_t *)malloc(64u * 64u * sizeof(uint32_t));
        assert(texPx[t] != NULL);
        for (i = 0u; i < 64u * 64u; i++) {
            uint32_t r = (i * (17u + t * 7u) + t * 31u) & 255u;
            uint32_t g = (i * (9u + t * 13u) + t * 59u) & 255u;
            uint32_t b = (i * (23u + t * 5u) + t * 17u) & 255u;
            texPx[t][i] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
    }
    for (i = 0u; i < NMAT; i++) {
        memset(&mats[i], 0, sizeof(mats[i]));
        mats[i].mask = IGFXGL_MATM_DIFFUSE | IGFXGL_MATM_SPECULAR | IGFXGL_MATM_SHININESS;
        mats[i].mat.diffuse[0] = r14_frand(&rng, 0.2f, 1.0f);
        mats[i].mat.diffuse[1] = r14_frand(&rng, 0.2f, 1.0f);
        mats[i].mat.diffuse[2] = r14_frand(&rng, 0.2f, 1.0f);
        mats[i].mat.diffuse[3] = 1.0f;
        mats[i].mat.specular[0] = 0.7f;
        mats[i].mat.specular[1] = 0.8f;
        mats[i].mat.specular[2] = 0.9f;
        mats[i].mat.specular[3] = 1.0f;
        mats[i].mat.shininess = 12.0f;
        if ((i & 1u) != 0u) mats[i].mask = IGFXGL_MATM_DIFFUSE;
    }
    for (s = 0u; s < NST; s++) {
        states[s].texId = 1u + (s % NTEX);
        states[s].blend = (uint8_t)((s & 1u) ? 2u : 1u);
        states[s].cull  = (uint8_t)((s & 2u) ? 2u : 1u);
        states[s].tex2D = (uint8_t)((s == 3u || s == 7u) ? 1u : 2u);
        states[s].shade = (uint8_t)((s & 4u) ? 1u : 2u);
    }
    for (i = 0u; i < NTRIS; i++) {
        float cx = r14_frand(&rng, -1.15f, 1.15f);
        float cy = r14_frand(&rng, -1.15f, 1.15f);
        float cz = r14_frand(&rng, -0.55f, 0.55f);
        float sz = r14_frand(&rng, 0.08f, 0.35f);
        int sameNorm = ((i & 1u) == 0u);
        float nx = r14_frand(&rng, -0.4f, 0.4f);
        float ny = r14_frand(&rng, -0.4f, 0.4f);
        float nz = 1.0f;
        int flip = ((i % 3u) == 0u);
        float s0 = r14_frand(&rng, 0.0f, 0.5f), t0 = r14_frand(&rng, 0.0f, 0.5f);
        float dx[3] = { -sz, flip ? 0.0f : sz, flip ? sz : 0.0f };
        float dy[3] = { -sz, sz, -sz };
        float su[3] = { s0, s0 + 0.4f, s0 + 0.2f };
        float tv[3] = { t0, t0 + 0.1f, t0 + 0.45f };
        int k;
        for (k = 0; k < 3; k++) {
            tris[i].v[k].x = cx + dx[k];
            tris[i].v[k].y = cy + dy[k];
            tris[i].v[k].z = cz + r14_frand(&rng, -0.05f, 0.05f);
            if (sameNorm) {
                tris[i].v[k].nx = nx;
                tris[i].v[k].ny = ny;
                tris[i].v[k].nz = nz;
            } else {
                tris[i].v[k].nx = nx + (float)k * 0.15f;
                tris[i].v[k].ny = ny - (float)k * 0.12f;
                tris[i].v[k].nz = nz;
            }
            tris[i].v[k].s = su[k];
            tris[i].v[k].t = tv[k];
            tris[i].v[k].color = 0xFFFFFFFFu;
        }
        tris[i].matIdx = i % NMAT;
        tris[i].stSlot = (uint16_t)(i % NST);
        tris[i].flags = (uint16_t)(sameNorm ? 1u : 0u);
    }

    init_fb(&fbRef, W, H); fbRef.useSse2 = 0;
    init_fb(&fbSc, W, H);  fbSc.useSse2 = 0;
    init_fb(&fbS1, W, H);  fbS1.useSse2 = 1;
    init_fb(&fbS2, W, H);  fbS2.useSse2 = 1;
    igfxgl_pipeline_init(&p);
    p.resolve_tex = mock_resolve_tex;
    for (t = 0u; t < NTEX; t++) {
        IGFXGL_TEX_OBJ *tx = &g_tex[1u + t];
        memset(tx, 0, sizeof(*tx));
        tx->inUse = 1; tx->id = 1u + t;
        tx->wrapS = IGFXGL_REPEAT; tx->wrapT = IGFXGL_REPEAT;
        tx->minFilter = IGFXGL_NEAREST; tx->magFilter = IGFXGL_NEAREST;
        tx->isOpaqueAlpha = 1;
        tx->levels[0].width = 64u; tx->levels[0].height = 64u;
        tx->levels[0].wMask = 63u; tx->levels[0].hMask = 63u;
        tx->levels[0].wShift = 6u; tx->levels[0].isPow2 = 1;
        tx->levels[0].pixels = texPx[t];
    }

    p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
    p.mvStack[0][14] = -0.35f; p.mvpDirty = 1; p.normalDirty = 1;
    p.clearColor[3] = 1.0f; p.clearDepth = 1.0f;
    p.lightingEnable = 1; p.useDirtyLights = 1;
    p.cullFaceMode = IGFXGL_BACK; p.frontFace = IGFXGL_CCW;
    p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
    p.texEnvMode[0] = IGFXGL_MODULATE;
    p.blendSrc = IGFXGL_SRC_ALPHA; p.blendDst = IGFXGL_ONE;
    p.lights[0].enabled = 1;
    p.lights[0].position[0] = 0.25f; p.lights[0].position[1] = 0.35f;
    p.lights[0].position[2] = 1.4f;  p.lights[0].position[3] = 1.0f;
    p.lights[0].diffuse[0] = 1.0f; p.lights[0].diffuse[1] = 0.85f; p.lights[0].diffuse[2] = 0.75f;
    p.lights[0].specular[0] = 0.9f; p.lights[0].specular[1] = 0.95f; p.lights[0].specular[2] = 1.0f;
    p.lights[0].constAtten = 1.0f; p.lights[0].linAtten = 0.0f; p.lights[0].quadAtten = 0.0f;
    p.lights[0].spotCutoff = 180.0f;

    for (normCase = 0; normCase < 2; normCase++) {
        p.normalizeEnable = normCase;
        for (fogCase = 0; fogCase < 3; fogCase++) {
            IGFXGL_RESOLVED_TRI_STATE resStates[8];
            IGFXGL_MATERIAL baseMat;
            IGFXGL_PRIM scPr[512], s1Pr[512], s2PrA[256], s2PrB[256];
            uint32_t scBn[512], s1Bn[512], s2BnA[256], s2BnB[256];
            IGFXGL_QUAD_SLICE_OUT oSc, oS1, oA, oB;

            p.fogEnable = 1;
            p.fogMode = (fogCase == 0) ? IGFXGL_LINEAR : ((fogCase == 1) ? IGFXGL_EXP : IGFXGL_EXP2);
            p.fogStart = 0.0f; p.fogEnd = 2.0f; p.fogDensity = 0.8f;
            p.fogColor[0] = 0.1f; p.fogColor[1] = 0.2f; p.fogColor[2] = 0.5f;
            p.boundTex[0] = 1u; p.blendEnable = 0; p.cullFace = 0;
            p.texEnable2D[0] = 1; p.shadeModel = IGFXGL_SMOOTH;
            p.stateDirty = 1; p.lightsDirty = 1; p.lightGeomDirty = 1;

            /* Scalar reference */
            igfxgl_pipeline_reset_batch(&p);
            igfxgl_pipeline_clear_fb(&p, &fbRef, 0x4100u);
            igfxgl_pipeline_prepare_submit(&p, &fbRef);
            baseMat = p.matFront;
            for (i = 0u; i < NTRIS; i++) {
                const IGFXGL_DL_TRI_STATE *st = &states[tris[i].stSlot];
                IGFXGL_VERT v[3];
                int k;
                p.boundTex[0] = st->texId;
                p.blendEnable = (st->blend == 2u) ? 1 : 0;
                p.cullFace = (st->cull == 2u) ? 1 : 0;
                p.texEnable2D[0] = (st->tex2D == 2u) ? 1 : 0;
                p.shadeModel = (st->shade == 1u) ? IGFXGL_FLAT : IGFXGL_SMOOTH;
                p.stateDirty = 1;
                p.matFront = baseMat;
                igfxgl_apply_mat_entry(&p.matFront, &mats[tris[i].matIdx]);
                p.lightsDirty = 1;
                for (k = 0; k < 3; k++) {
                    memset(&v[k], 0, sizeof(v[k]));
                    v[k].pos[0] = tris[i].v[k].x; v[k].pos[1] = tris[i].v[k].y;
                    v[k].pos[2] = tris[i].v[k].z; v[k].pos[3] = 1.0f;
                    v[k].normal[0] = tris[i].v[k].nx; v[k].normal[1] = tris[i].v[k].ny;
                    v[k].normal[2] = tris[i].v[k].nz;
                    v[k].tex[0][0] = tris[i].v[k].s; v[k].tex[0][1] = tris[i].v[k].t;
                    v[k].tex[0][3] = 1.0f;
                }
                igfxgl_pipeline_submit_prim(&p, &fbRef, IGFXGL_TRIANGLES, v, 3u);
            }
            assert(p.primCount > 50u);
            igfxgl_raster_batch(&p, &fbRef, 1);

            /* Resolve state table */
            p.matFront = baseMat;
            p.lightsDirty = 1; p.lightGeomDirty = 1; p.stateDirty = 1;
            igfxgl_pipeline_reset_batch(&p);
            igfxgl_pipeline_prepare_submit(&p, &fbSc);
            for (s = 0u; s < NST; s++) {
                p.boundTex[0] = states[s].texId;
                p.blendEnable = (states[s].blend == 2u) ? 1 : 0;
                p.cullFace = (states[s].cull == 2u) ? 1 : 0;
                p.texEnable2D[0] = (states[s].tex2D == 2u) ? 1 : 0;
                p.shadeModel = (states[s].shade == 1u) ? IGFXGL_FLAT : IGFXGL_SMOOTH;
                p.stateDirty = 1;
                resStates[s].stIdx = igfxgl_pipeline_ensure_state(&p);
                resStates[s].isFlat = (uint8_t)(p.shadeModel == IGFXGL_FLAT);
                resStates[s].cullFace = (uint8_t)(p.cullFace != 0);
                resStates[s].doTex0 = (uint8_t)(p.texEnable2D[0] != 0);
                resStates[s].isBlend = (uint8_t)(p.blendEnable != 0);
            }

            memset(&oSc, 0, sizeof(oSc));
            oSc.prims = scPr; oSc.bounds = scBn; oSc.cap = 512u; oSc.minY = 32767;
            igfxgl_submit_state_tris_range(&p, &fbSc, resStates, &baseMat, mats, tris, NULL, NULL, NULL, NULL, 0u, NTRIS, 0, &oSc);
            assert(!oSc.overflow && oSc.count > 50u);
            memcpy(p.prims, oSc.prims, (size_t)oSc.count * sizeof(IGFXGL_PRIM));
            memcpy(p.primBounds, oSc.bounds, (size_t)oSc.count * sizeof(uint32_t));
            p.primCount = oSc.count; p.batchMinY = oSc.minY; p.batchMaxY = oSc.maxY;
            igfxgl_pipeline_clear_fb(&p, &fbSc, 0x4100u);
            igfxgl_raster_batch(&p, &fbSc, 1);

            /* 1-slice SSE2 */
            memset(&oS1, 0, sizeof(oS1));
            oS1.prims = s1Pr; oS1.bounds = s1Bn; oS1.cap = 512u; oS1.minY = 32767;
            igfxgl_submit_state_tris_range_sse2(&p, &fbS1, resStates, &baseMat, mats, tris, NULL, NULL, NULL, NULL, 0u, NTRIS, 0, &oS1);
            assert(!oS1.overflow && oS1.count == oSc.count);
            memcpy(p.prims, oS1.prims, (size_t)oS1.count * sizeof(IGFXGL_PRIM));
            memcpy(p.primBounds, oS1.bounds, (size_t)oS1.count * sizeof(uint32_t));
            p.primCount = oS1.count; p.batchMinY = oS1.minY; p.batchMaxY = oS1.maxY;
            igfxgl_pipeline_clear_fb(&p, &fbS1, 0x4100u);
            igfxgl_raster_batch(&p, &fbS1, 1);

            /* 2-slice SSE2 */
            memset(&oA, 0, sizeof(oA));
            oA.prims = s2PrA; oA.bounds = s2BnA; oA.cap = 256u; oA.minY = 32767;
            memset(&oB, 0, sizeof(oB));
            oB.prims = s2PrB; oB.bounds = s2BnB; oB.cap = 256u; oB.minY = 32767;
            igfxgl_submit_state_tris_range_sse2(&p, &fbS2, resStates, &baseMat, mats, tris, NULL, NULL, NULL, NULL, 0u, NTRIS / 2u, 0, &oA);
            igfxgl_submit_state_tris_range_sse2(&p, &fbS2, resStates, &baseMat, mats, tris, NULL, NULL, NULL, NULL, NTRIS / 2u, NTRIS / 2u, 0, &oB);
            assert(!oA.overflow && !oB.overflow && oA.count + oB.count == oS1.count);
            memcpy(p.prims, oA.prims, (size_t)oA.count * sizeof(IGFXGL_PRIM));
            memcpy(p.primBounds, oA.bounds, (size_t)oA.count * sizeof(uint32_t));
            memcpy(p.prims + oA.count, oB.prims, (size_t)oB.count * sizeof(IGFXGL_PRIM));
            memcpy(p.primBounds + oA.count, oB.bounds, (size_t)oB.count * sizeof(uint32_t));
            p.primCount = oA.count + oB.count;
            p.batchMinY = (oA.minY < oB.minY) ? oA.minY : oB.minY;
            p.batchMaxY = (oA.maxY > oB.maxY) ? oA.maxY : oB.maxY;
            igfxgl_pipeline_clear_fb(&p, &fbS2, 0x4100u);
            igfxgl_raster_batch(&p, &fbS2, 1);

            assert(memcmp(fbS1.color, fbS2.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fbS1.depth, fbS2.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert_fb_color_near(fbRef.color, fbSc.color, (size_t)W * (size_t)H, 1);
            assert_fb_depth_near(fbRef.depth, fbSc.depth, (size_t)W * (size_t)H, 2u);
            assert_fb_depth_near(fbRef.depth, fbS1.depth, (size_t)W * (size_t)H, 2u);
            {
                size_t px, npix = (size_t)W * (size_t)H, edgeDiff = 0u;
                for (px = 0u; px < npix; px++) {
                    uint32_t a = fbRef.color[px], b = fbS1.color[px];
                    int dr = (int)((a >> 16) & 255u) - (int)((b >> 16) & 255u);
                    int dg = (int)((a >>  8) & 255u) - (int)((b >>  8) & 255u);
                    int db = (int)( a        & 255u) - (int)( b        & 255u);
                    int da = (int)((a >> 24) & 255u) - (int)((b >> 24) & 255u);
                    if (dr < 0) dr = -dr;
                    if (dg < 0) dg = -dg;
                    if (db < 0) db = -db;
                    if (da < 0) da = -da;
                    if (dr > 1 || dg > 1 || db > 1 || da > 1) {
                        /* Permit <= 1-ULP rcp_ps edge/Z-tie pixel flip only */
                        assert(fbRef.depth[px] != fbS1.depth[px]);
                        edgeDiff++;
                    }
                }
                assert(edgeDiff <= 4u);
            }
        }
    }

    for (t = 0u; t < NTEX; t++) {
        free(texPx[t]);
        g_tex[1u + t].levels[0].pixels = NULL;
    }
    free_fb(&fbRef); free_fb(&fbSc); free_fb(&fbS1); free_fb(&fbS2);
    igfxgl_pipeline_free(&p);
}

static void test_round24_all_pillars(void) {
    /* 1. Pillar 1: Direct-index parallel line binning + raster == compact-line reference */
    {
        enum { W = 256, H = 256, NV = 200, NL = 400 };
        IGFXGL_PIPELINE p;
        IGFXGL_FB fbRef, fbD1, fbD2;
        IGFXGL_LINE_VERT lv[NV];
        uint32_t idx[NL * 2];
        uint32_t rng = 0x2410BEEFu, i;
        int zMode;

        igfxgl_pipeline_init(&p);
        p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
        p.depthNear = 0.0f; p.depthFar = 1.0f;
        p.clearColor[0] = 0.05f; p.clearColor[1] = 0.08f; p.clearColor[2] = 0.12f; p.clearColor[3] = 1.0f;
        p.clearDepth = 1.0f;
        p.useMmx = 1; p.useSse2 = igfxgl_detect_sse2();
        p.mvpDirty = 1; p.normalDirty = 1;

        init_fb(&fbRef, W, H); init_fb(&fbD1, W, H); init_fb(&fbD2, W, H);
        fbRef.useMmx = fbD1.useMmx = fbD2.useMmx = 1;
        fbRef.useSse2 = fbD1.useSse2 = fbD2.useSse2 = igfxgl_detect_sse2();

        for (i = 0u; i < NV; i++) {
            rng = rng * 1664525u + 1013904223u;
            lv[i].x = ((float)(rng & 0xFFFFu) / 65535.0f) * 2.4f - 1.2f;
            rng = rng * 1664525u + 1013904223u;
            lv[i].y = ((float)(rng & 0xFFFFu) / 65535.0f) * 2.4f - 1.2f;
            rng = rng * 1664525u + 1013904223u;
            lv[i].z = ((float)(rng & 0xFFFFu) / 65535.0f) * 1.6f - 0.8f;
            rng = rng * 1664525u + 1013904223u;
            lv[i].color = 0xFF000000u | (rng & 0x00FFFFFFu);
        }
        for (i = 0u; i < NL; i++) {
            uint32_t a, b;
            rng = rng * 1664525u + 1013904223u;
            a = rng % NV;
            rng = rng * 1664525u + 1013904223u;
            b = (i == 0u) ? a : (rng % NV);
            idx[i * 2u] = a;
            idx[i * 2u + 1u] = b;
        }
        /* Force border-touching, steps=0, and long (>255px) lines */
        lv[0].x = -0.999f; lv[0].y = -0.999f; lv[0].z = -0.2f;
        lv[1].x =  0.999f; lv[1].y =  0.999f; lv[1].z =  0.5f;
        idx[2] = 0u; idx[3] = 1u;

        for (zMode = 0; zMode < 3; zMode++) {
            uint32_t outC = 0u, fastC = 0u, st3[3] = { 0u, 0u, 0u };
            int16_t mnY = 32767, mxY = 0;
            int32_t stripH = 64, numStrips = (H + stripH - 1) / stripH, s;
            p.depthTest = (zMode > 0);
            p.depthMask = (zMode == 1) ? 1 : 0;
            p.depthFunc = (zMode == 2) ? IGFXGL_LEQUAL : IGFXGL_LESS;
            p.fogEnable = (zMode == 2);
            p.fogMode = IGFXGL_LINEAR; p.fogStart = 0.2f; p.fogEnd = 2.0f;
            p.shadeModel = (zMode == 1) ? IGFXGL_FLAT : IGFXGL_SMOOTH;
            p.stateDirty = 1;

            igfxgl_pipeline_prepare_submit(&p, &fbRef);
            igfxgl_pipeline_fill_state(&p, &p.fastLineState);
            assert(igfxgl_pipeline_ensure_xform_verts(&p, NV));
            assert(igfxgl_pipeline_ensure_fast_lines(&p, NL));
            igfxgl_xform_line_verts_range(&p, &fbRef, &p.fastLineState, lv, 0u, NV, p.xformVerts);

            igfxgl_pipeline_clear_fb(&p, &fbRef, 0x4100u);
            igfxgl_pipeline_clear_fb(&p, &fbD1, 0x4100u);
            igfxgl_pipeline_clear_fb(&p, &fbD2, 0x4100u);

            igfxgl_setup_indexed_lines_range(&p, &fbRef, &p.fastLineState, lv, p.xformVerts,
                                             idx, 0u, NL, p.fastLines, p.fastLineBounds,
                                             &outC, &mnY, &mxY, st3);
            p.fastLineSliceStart[0] = 0u; p.fastLineSliceCount[0] = outC; p.fastLineNumSlices = 1;
            igfxgl_pipeline_build_line_bins(&p, 0, H, stripH);
            for (s = 0; s < numStrips; s++) {
                igfxgl_raster_fast_lines_bin(&p, &fbRef, s, s * stripH, (s + 1) * stripH);
            }

            /* 1-slice direct-index */
            p.lineDirectNumSlices = 1; p.lineDirectNumStrips = numStrips;
            p.lineDirectYStart = 0; p.lineDirectStripH = stripH; p.lineDirectIdx = idx;
            igfxgl_bin_indexed_lines_range(&p, &fbD1, &p.fastLineState, lv, p.xformVerts,
                                           idx, 0u, NL, 0, H, stripH, numStrips,
                                           &p.lineSliceBins[0], &fastC, st3);
            for (s = 0; s < numStrips; s++) {
                igfxgl_raster_indexed_lines_bin(&p, &fbD1, s, s * stripH, (s + 1) * stripH);
            }

            /* 2-slice direct-index */
            p.lineDirectNumSlices = 2;
            igfxgl_bin_indexed_lines_range(&p, &fbD2, &p.fastLineState, lv, p.xformVerts,
                                           idx, 0u, NL / 2u, 0, H, stripH, numStrips,
                                           &p.lineSliceBins[0], &fastC, st3);
            igfxgl_bin_indexed_lines_range(&p, &fbD2, &p.fastLineState, lv, p.xformVerts,
                                           idx, NL / 2u, NL / 2u, 0, H, stripH, numStrips,
                                           &p.lineSliceBins[1], &fastC, st3);
            for (s = 0; s < numStrips; s++) {
                igfxgl_raster_indexed_lines_bin(&p, &fbD2, s, s * stripH, (s + 1) * stripH);
            }
            p.lineDirectNumSlices = 0; p.lineDirectNumStrips = 0; p.lineDirectIdx = NULL;

            assert(memcmp(fbRef.color, fbD1.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fbRef.depth, fbD1.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fbD1.color, fbD2.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fbD1.depth, fbD2.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
        }

        free_fb(&fbRef); free_fb(&fbD1); free_fb(&fbD2);
        igfxgl_pipeline_free(&p);
    }

    /* 2. Pillar 2: AABB frustum cull + indexed uniquePos DL_OP_STATE_TRIS */
    {
        enum { W = 128, H = 128, NTRIS = 48 };
        float id[16] = {
            1, 0, 0, 0,  0, 1, 0, 0,  0, 0, 1, 0,  0, 0, 0, 1
        };
        float bInMin[3] = { -0.5f, -0.5f, -0.5f }, bInMax[3] = { 0.5f, 0.5f, 0.5f };
        float bParMin[3] = { 0.5f, -0.5f, -0.5f }, bParMax[3] = { 1.5f, 0.5f, 0.5f };
        float bOutMin[3], bOutMax[3];
        int pl;
        assert(igfxgl_test_aabb_frustum(id, bInMin, bInMax) == 1);
        assert(igfxgl_test_aabb_frustum(id, bParMin, bParMax) == 0);
        for (pl = 0; pl < 6; pl++) {
            bOutMin[0] = -0.2f; bOutMin[1] = -0.2f; bOutMin[2] = -0.2f;
            bOutMax[0] =  0.2f; bOutMax[1] =  0.2f; bOutMax[2] =  0.2f;
            if (pl == 0) { bOutMin[0] = -2.0f; bOutMax[0] = -1.2f; }
            if (pl == 1) { bOutMin[0] =  1.2f; bOutMax[0] =  2.0f; }
            if (pl == 2) { bOutMin[1] = -2.0f; bOutMax[1] = -1.2f; }
            if (pl == 3) { bOutMin[1] =  1.2f; bOutMax[1] =  2.0f; }
            if (pl == 4) { bOutMin[2] = -2.0f; bOutMax[2] = -1.2f; }
            if (pl == 5) { bOutMin[2] =  1.2f; bOutMax[2] =  2.0f; }
            assert(igfxgl_test_aabb_frustum(id, bOutMin, bOutMax) == -1);
        }

        {
            IGFXGL_PIPELINE p;
            IGFXGL_FB fbSc, fbS1, fbS2;
            IGFXGL_TRI_POS uPos[NTRIS];
            IGFXGL_DL_STATE_TRI tris[NTRIS];
            IGFXGL_STATE_TRI_IDX triIdx[NTRIS];
            IGFXGL_XFORM_POS xpSc[NTRIS], xpS1[NTRIS], xpS2[NTRIS];
            IGFXGL_XFORM_BOX xbSc[NTRIS], xbS1[NTRIS], xbS2[NTRIS];
            IGFXGL_MATERIAL baseMat;
            IGFXGL_RESOLVED_TRI_STATE resStates[1];
            IGFXGL_PRIM scPr[NTRIS], s1Pr[NTRIS], s2PrA[NTRIS], s2PrB[NTRIS];
            uint32_t scBn[NTRIS], s1Bn[NTRIS], s2BnA[NTRIS], s2BnB[NTRIS];
            IGFXGL_QUAD_SLICE_OUT oSc, oS1, oA, oB;
            uint32_t i, rng = 0x99887766u;

            igfxgl_pipeline_init(&p);
            p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
            p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
            p.lightingEnable = 1; p.fogEnable = 1; p.fogMode = IGFXGL_LINEAR;
            p.fogStart = 0.5f; p.fogEnd = 3.0f;
            p.lights[0].enabled = 1;
            p.lights[0].position[0] = 0.4f; p.lights[0].position[1] = 0.6f; p.lights[0].position[2] = 1.0f; p.lights[0].position[3] = 0.0f;
            p.lights[0].diffuse[0] = 0.9f; p.lights[0].diffuse[1] = 0.8f; p.lights[0].diffuse[2] = 0.7f; p.lights[0].diffuse[3] = 1.0f;
            p.lights[0].ambient[0] = 0.2f; p.lights[0].ambient[1] = 0.2f; p.lights[0].ambient[2] = 0.25f; p.lights[0].ambient[3] = 1.0f;
            p.activeLightMask = 1u;
            p.mvpDirty = 1; p.normalDirty = 1; p.lightsDirty = 1; p.lightGeomDirty = 1;

            init_fb(&fbSc, W, H); init_fb(&fbS1, W, H); init_fb(&fbS2, W, H);
            fbSc.useMmx = fbS1.useMmx = fbS2.useMmx = 1;
            fbSc.useSse2 = fbS1.useSse2 = fbS2.useSse2 = igfxgl_detect_sse2();
            igfxgl_pipeline_prepare_submit(&p, &fbSc);
            assert(igfxgl_pipeline_ensure_prims(&p, NTRIS));
            baseMat = p.matFront;
            resStates[0].stIdx = igfxgl_pipeline_ensure_state(&p);
            resStates[0].isFlat = 0u; resStates[0].cullFace = 0u; resStates[0].doTex0 = 0u; resStates[0].isBlend = 0u;

            for (i = 0u; i < NTRIS; i++) {
                rng = rng * 1664525u + 1013904223u;
                uPos[i].x = ((float)(rng & 0xFFFFu) / 65535.0f) * 1.4f - 0.7f;
                rng = rng * 1664525u + 1013904223u;
                uPos[i].y = ((float)(rng & 0xFFFFu) / 65535.0f) * 1.4f - 0.7f;
                rng = rng * 1664525u + 1013904223u;
                uPos[i].z = ((float)(rng & 0xFFFFu) / 65535.0f) * 0.8f - 0.4f;
            }
            memset(tris, 0, sizeof(tris));
            for (i = 0u; i < NTRIS; i++) {
                uint32_t k;
                tris[i].posIdx[0] = i % NTRIS;
                tris[i].posIdx[1] = (i + 7u) % NTRIS;
                tris[i].posIdx[2] = (i + 13u) % NTRIS;
                for (k = 0u; k < 3u; k++) {
                    uint32_t pi = tris[i].posIdx[k];
                    tris[i].v[k].x = uPos[pi].x; tris[i].v[k].y = uPos[pi].y; tris[i].v[k].z = uPos[pi].z;
                    tris[i].v[k].nx = 0.0f; tris[i].v[k].ny = 0.0f; tris[i].v[k].nz = 1.0f;
                    tris[i].v[k].color = 0xFFFFFFFFu;
                }
                tris[i].flags = 1u;
                triIdx[i].posIdx[0] = tris[i].posIdx[0];
                triIdx[i].posIdx[1] = tris[i].posIdx[1];
                triIdx[i].posIdx[2] = tris[i].posIdx[2];
                triIdx[i].stSlot = tris[i].stSlot;
                triIdx[i].flags = tris[i].flags;
            }

            igfxgl_xform_tri_pos_range(&p, &fbSc, uPos, 0u, NTRIS, 1, xpSc, xbSc);
            igfxgl_xform_tri_pos_range_sse2(&p, &fbS1, uPos, 0u, NTRIS, 1, xpS1, xbS1);
            igfxgl_xform_tri_pos_range_sse2(&p, &fbS2, uPos, 0u, NTRIS / 2u, 1, xpS2, xbS2);
            igfxgl_xform_tri_pos_range_sse2(&p, &fbS2, uPos, NTRIS / 2u, NTRIS / 2u, 1, xpS2, xbS2);

            memset(&oSc, 0, sizeof(oSc)); oSc.prims = scPr; oSc.bounds = scBn; oSc.cap = NTRIS; oSc.minY = 32767;
            igfxgl_submit_state_tris_range(&p, &fbSc, resStates, &baseMat, NULL, tris, triIdx, NULL, xpSc, xbSc, 0u, NTRIS, 1, &oSc);
            memcpy(p.prims, oSc.prims, (size_t)oSc.count * sizeof(IGFXGL_PRIM));
            memcpy(p.primBounds, oSc.bounds, (size_t)oSc.count * sizeof(uint32_t));
            p.primCount = oSc.count; p.batchMinY = oSc.minY; p.batchMaxY = oSc.maxY;
            igfxgl_pipeline_clear_fb(&p, &fbSc, 0x4100u);
            igfxgl_raster_batch(&p, &fbSc, 1);

            memset(&oS1, 0, sizeof(oS1)); oS1.prims = s1Pr; oS1.bounds = s1Bn; oS1.cap = NTRIS; oS1.minY = 32767;
            igfxgl_submit_state_tris_range_sse2(&p, &fbS1, resStates, &baseMat, NULL, tris, triIdx, NULL, xpS1, xbS1, 0u, NTRIS, 1, &oS1);
            memcpy(p.prims, oS1.prims, (size_t)oS1.count * sizeof(IGFXGL_PRIM));
            memcpy(p.primBounds, oS1.bounds, (size_t)oS1.count * sizeof(uint32_t));
            p.primCount = oS1.count; p.batchMinY = oS1.minY; p.batchMaxY = oS1.maxY;
            igfxgl_pipeline_clear_fb(&p, &fbS1, 0x4100u);
            igfxgl_raster_batch(&p, &fbS1, 1);

            memset(&oA, 0, sizeof(oA)); oA.prims = s2PrA; oA.bounds = s2BnA; oA.cap = NTRIS; oA.minY = 32767;
            memset(&oB, 0, sizeof(oB)); oB.prims = s2PrB; oB.bounds = s2BnB; oB.cap = NTRIS; oB.minY = 32767;
            igfxgl_submit_state_tris_range_sse2(&p, &fbS2, resStates, &baseMat, NULL, tris, triIdx, NULL, xpS2, xbS2, 0u, NTRIS / 2u, 1, &oA);
            igfxgl_submit_state_tris_range_sse2(&p, &fbS2, resStates, &baseMat, NULL, tris, triIdx, NULL, xpS2, xbS2, NTRIS / 2u, NTRIS / 2u, 1, &oB);
            memcpy(p.prims, oA.prims, (size_t)oA.count * sizeof(IGFXGL_PRIM));
            memcpy(p.primBounds, oA.bounds, (size_t)oA.count * sizeof(uint32_t));
            memcpy(p.prims + oA.count, oB.prims, (size_t)oB.count * sizeof(IGFXGL_PRIM));
            memcpy(p.primBounds + oA.count, oB.bounds, (size_t)oB.count * sizeof(uint32_t));
            p.primCount = oA.count + oB.count;
            p.batchMinY = (oA.minY < oB.minY) ? oA.minY : oB.minY;
            p.batchMaxY = (oA.maxY > oB.maxY) ? oA.maxY : oB.maxY;
            igfxgl_pipeline_clear_fb(&p, &fbS2, 0x4100u);
            igfxgl_raster_batch(&p, &fbS2, 1);

            assert(oSc.count > 10u && oSc.count == oS1.count && oA.count + oB.count == oS1.count);
            assert(memcmp(fbS1.color, fbS2.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fbS1.depth, fbS2.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert_fb_color_near(fbSc.color, fbS1.color, (size_t)W * (size_t)H, 1);
            assert_fb_depth_near(fbSc.depth, fbS1.depth, (size_t)W * (size_t)H, 2u);

            free_fb(&fbSc); free_fb(&fbS1); free_fb(&fbS2);
            igfxgl_pipeline_free(&p);
        }
    }

    /* 3. Pillar 3A: Untextured flat & Gouraud pre-tri SSE2 & scalar vs fallback */
    {
        enum { W = 128, H = 128 };
        IGFXGL_PIPELINE p;
        IGFXGL_FB fbRef, fbSc, fbSse;
        int mode;

        igfxgl_pipeline_init(&p);
        p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
        p.clearColor[0] = 0.02f; p.clearColor[1] = 0.04f; p.clearColor[2] = 0.06f; p.clearColor[3] = 1.0f;
        p.clearDepth = 1.0f;
        p.useMmx = 1; p.useSse2 = igfxgl_detect_sse2();

        init_fb(&fbRef, W, H); init_fb(&fbSc, W, H); init_fb(&fbSse, W, H);
        fbRef.useMmx = fbSc.useMmx = fbSse.useMmx = 1;
        fbRef.useSse2 = 0; fbSc.useSse2 = 0; fbSse.useSse2 = igfxgl_detect_sse2();
        assert(igfxgl_pipeline_ensure_prims(&p, 16u));
        assert(igfxgl_pipeline_ensure_pre_tris(&p, 16u));

        for (mode = 0; mode < 4; mode++) {
            uint32_t stIdx, k;
            p.depthTest = 1; p.depthMask = 1;
            p.depthFunc = (mode & 1) ? IGFXGL_LEQUAL : IGFXGL_LESS;
            p.shadeModel = (mode == 0) ? IGFXGL_FLAT : IGFXGL_SMOOTH;
            p.fogEnable = (mode == 3);
            p.fogColor[0] = 0.5f; p.fogColor[1] = 0.4f; p.fogColor[2] = 0.3f;
            p.stateDirty = 1;
            igfxgl_pipeline_prepare_submit(&p, &fbRef);
            stIdx = igfxgl_pipeline_ensure_state(&p);

            p.primCount = 6u;
            memset(p.prims, 0, 6u * sizeof(IGFXGL_PRIM));
            for (k = 0u; k < 6u; k++) {
                IGFXGL_PRIM *pr = &p.prims[k];
                float ox = (float)(k * 16u);
                pr->kind = IGFXGL_PRIM_TRI;
                pr->stateIdx = stIdx;
                pr->minY = 8; pr->maxY = 120;
                pr->v[0].sx = 8.0f + ox;  pr->v[0].sy = 12.0f; pr->v[0].sz = 100000.0f + (float)k * 50000.0f;
                pr->v[1].sx = 44.0f + ox; pr->v[1].sy = 18.0f + (float)k * 4.0f; pr->v[1].sz = 120000.0f + (float)k * 40000.0f;
                pr->v[2].sx = 22.0f + ox; pr->v[2].sy = 96.0f - (float)k * 6.0f; pr->v[2].sz = 110000.0f + (float)k * 30000.0f;
                pr->v[0].invW = pr->v[1].invW = pr->v[2].invW = 1.0f;
                pr->v[0].fog = 0.3f; pr->v[1].fog = 0.7f; pr->v[2].fog = 1.0f;
                pr->v[0].color = (mode == 2) ? 0x40FF2020u : 0xFFFF2020u;
                pr->v[1].color = (mode == 2) ? 0xA020FF20u : 0xFF20FF20u;
                pr->v[2].color = (mode == 2) ? 0xE02020FFu : 0xFF2020FFu;
            }
            /* Tiny 2-pixel triangle */
            p.prims[5].v[0].sx = 100.5f; p.prims[5].v[0].sy = 100.5f; p.prims[5].v[0].sz = 50000.0f;
            p.prims[5].v[1].sx = 103.5f; p.prims[5].v[1].sy = 100.5f; p.prims[5].v[1].sz = 50000.0f;
            p.prims[5].v[2].sx = 101.5f; p.prims[5].v[2].sy = 103.0f; p.prims[5].v[2].sz = 50000.0f;

            igfxgl_pipeline_clear_fb(&p, &fbRef, 0x4100u);
            igfxgl_pipeline_clear_fb(&p, &fbSc, 0x4100u);
            igfxgl_pipeline_clear_fb(&p, &fbSse, 0x4100u);

            p.preTrisValid = 0;
            igfxgl_raster_batch_band(&p, &fbRef, 0, H);

            igfxgl_pre_setup_tris_range(&p, &fbSc, 0u, 6u);
            p.preTrisValid = 1;
            for (k = 0u; k < 5u; k++) {
                assert(p.preTris[k].flags & IGFXGL_PREF_VALID);
                assert(p.preTris[k].kind == ((mode == 0) ? IGFXGL_PREK_FLAT_UNTEX : IGFXGL_PREK_GOURAUD_UNTEX));
            }
            igfxgl_raster_batch_band(&p, &fbSc, 0, H);

            igfxgl_pre_setup_tris_range_sse2(&p, &fbSse, 0u, 6u);
            p.preTrisValid = 1;
            igfxgl_raster_batch_band(&p, &fbSse, 0, H);

            assert_fb_color_near(fbRef.color, fbSc.color, (size_t)W * (size_t)H, 2);
            assert_fb_color_near(fbRef.color, fbSse.color, (size_t)W * (size_t)H, 2);
            assert_fb_color_near(fbSc.color, fbSse.color, (size_t)W * (size_t)H, 1);
            assert_fb_depth_near(fbSc.depth, fbSse.depth, (size_t)W * (size_t)H, 1u);
            assert_fb_depth_near(fbRef.depth, fbSc.depth, (size_t)W * (size_t)H, 1u);
            assert_fb_depth_near(fbRef.depth, fbSse.depth, (size_t)W * (size_t)H, 1u);
        }

        free_fb(&fbRef); free_fb(&fbSc); free_fb(&fbSse);
        igfxgl_pipeline_free(&p);
    }

    /* 4. Pillar 3B: New 32/64/1024/2048 SSE2 textured leaves + Z-reject/partial/all-pass */
    {
        static const uint32_t dims[4] = { 32u, 64u, 1024u, 2048u };
        size_t di;
        for (di = 0u; di < 4u; di++) {
            uint32_t d = dims[di], x, y, i;
            uint32_t *tex = (uint32_t *)malloc((size_t)d * (size_t)d * sizeof(uint32_t));
            IGFXGL_FB fbRef, fbSse;
            IGFXGL_PRE_TRI pt;
            IGFXGL_PRE_DIAG diag;
            uint8_t uvSh = 0u;
            igfxgl_leaf_fn_t fn;
            int bm, ident;
            assert(tex != NULL);
            for (y = 0u; y < d; y++) {
                for (x = 0u; x < d; x++) {
                    tex[(size_t)y * d + x] = 0xFF000000u | ((x * 7u & 255u) << 16) |
                                             ((y * 11u & 255u) << 8) | (((x ^ y) * 5u) & 255u);
                }
            }
            init_fb(&fbRef, 64, 32); init_fb(&fbSse, 64, 32);
            fbRef.useMmx = 1; fbRef.useSse2 = 0;
            fbSse.useMmx = 1; fbSse.useSse2 = igfxgl_detect_sse2();

            for (bm = 0; bm < 2; bm++) {
                uint8_t bmode = (bm == 0) ? 0u : 8u;
                for (ident = 0; ident < 2; ident++) {
                    fn = igfxgl_sse2_pick_leaf(bmode, 0, d - 1u, d - 1u, ident, 1, 0, 0, 1, &uvSh);
                    assert(fn != NULL);
                    memset(&pt, 0, sizeof(pt));
                    pt.lx0 = 4 << 16; pt.ldx0 = 0;
                    pt.rx0 = 60 << 16; pt.rdx0 = 0;
                    pt.ex1 = 60 << 16; pt.edx1 = 0;
                    pt.triMinX = 4; pt.triMaxX = 60; pt.triMinY = 2; pt.triMaxY = 28;
                    pt.z6Anchor = 5000 << 6; pt.dz6Dx = 0; pt.dz6Dy = 0;
                    pt.u16Anchor = 12345u; pt.du16Dx = 65536u * (d / 32u); pt.du16Dy = 32768u;
                    pt.v16Anchor = 54321u; pt.dv16Dx = 16384u; pt.dv16Dy = 65536u * (d / 32u);
                    pt.basePx = tex;
                    pt.wMask = d - 1u; pt.hMask = d - 1u;
                    pt.wShift = (uint8_t)((d == 32u) ? 5u : ((d == 64u) ? 6u : ((d == 1024u) ? 10u : 11u)));
                    pt.blendMode = bmode; pt.fogMode = 0u; pt.kind = IGFXGL_PREK_TEX0; pt.isLess = 1u;
                    pt.flags = IGFXGL_PREF_VALID | IGFXGL_PREF_Z_NONNEG | (ident ? IGFXGL_PREF_IDENT_COMB : 0u);
                    for (i = 0u; i < 4u; i++) {
                        pt.combMul[i] = ident ? 256u : 192u;
                        pt.combAdd[i] = ident ? 128u : 128u + 4096u;
                    }
                    /* Pattern Z: rows 0..7 all-reject, 8..15 partial, 16..31 all-pass */
                    for (y = 0u; y < 32u; y++) {
                        for (x = 0u; x < 64u; x++) {
                            uint32_t zv = (y < 8u) ? 100u : ((y < 16u) ? ((x & 2u) ? 100u : 10000u) : 10000u);
                            uint32_t cv = 0xFF102030u;
                            fbRef.depth[y * 64u + x] = fbSse.depth[y * 64u + x] = zv;
                            fbRef.color[y * 64u + x] = fbSse.color[y * 64u + x] = cv;
                        }
                    }
                    memset(&diag, 0, sizeof(diag));
                    igfxgl_mmx_raster_pre_tri_strip(&pt, &fbRef, 0, 0, 64, 32, &diag);
                    igfxgl_mmx_emms();
                    memset(&diag, 0, sizeof(diag));
                    igfxgl_mmx_raster_pre_tri_strip(&pt, &fbSse, 0, 0, 64, 32, &diag);
#if defined(__i386__)
                    if (fbSse.useSse2) assert(diag.usedSse2 == 1u && diag.usedMmx == 0u);
#endif
                    if (diag.usedMmx) igfxgl_mmx_emms();
                    assert(memcmp(fbRef.color, fbSse.color, 64u * 32u * sizeof(uint32_t)) == 0);
                    assert(memcmp(fbRef.depth, fbSse.depth, 64u * 32u * sizeof(uint32_t)) == 0);
                }
            }
            free_fb(&fbRef); free_fb(&fbSse);
            free(tex);
        }
    }

    /* 5. Round 25A: steps == 0 direct-index lines bit-exact */
    {
        enum { W = 128, H = 128, stripH = 32, numStrips = 4, NL = 24, NV = 48 };
        IGFXGL_PIPELINE p;
        IGFXGL_FB fbRef, fbDir;
        IGFXGL_LINE_VERT lv[NV];
        uint32_t idx[NL * 2u], i, fastC = 0u, outC = 0u, st3[3];
        int16_t mnY = 32767, mxY = 0;
        int32_t s, zMode;

        igfxgl_pipeline_init(&p);
        p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
        p.clearColor[0] = 0.05f; p.clearColor[1] = 0.05f; p.clearColor[2] = 0.05f; p.clearColor[3] = 1.0f;
        p.clearDepth = 1.0f;
        init_fb(&fbRef, W, H); init_fb(&fbDir, W, H);
        memset(lv, 0, sizeof(lv));
        for (i = 0u; i < NL; i++) {
            float x = (i == 0u) ? -0.995f : ((i == 1u) ? 0.995f : (-0.8f + (float)i * 0.07f));
            float y = (i == 0u) ? -0.995f : ((i == 1u) ? 0.995f : (-0.75f + (float)((i * 3u) % 15u) * 0.1f));
            float z = -0.5f + (float)(i & 7u) * 0.1f;
            lv[i * 2u].x = x; lv[i * 2u].y = y; lv[i * 2u].z = z; lv[i * 2u].color = 0xFF112233u + i * 0x00040802u;
            lv[i * 2u + 1u].x = x + 0.002f; lv[i * 2u + 1u].y = y + 0.001f; lv[i * 2u + 1u].z = z;
            lv[i * 2u + 1u].color = 0xFFAA4422u;
            idx[i * 2u] = i * 2u; idx[i * 2u + 1u] = i * 2u + 1u;
        }
        for (zMode = 0; zMode < 2; zMode++) {
            p.depthTest = zMode; p.depthMask = zMode; p.depthFunc = IGFXGL_LESS;
            p.shadeModel = IGFXGL_SMOOTH; p.stateDirty = 1;
            igfxgl_pipeline_prepare_submit(&p, &fbRef);
            igfxgl_pipeline_fill_state(&p, &p.fastLineState);
            assert(igfxgl_pipeline_ensure_xform_verts(&p, NV));
            assert(igfxgl_pipeline_ensure_fast_lines(&p, NL));
            igfxgl_xform_line_verts_range(&p, &fbRef, &p.fastLineState, lv, 0u, NV, p.xformVerts);
            igfxgl_pipeline_clear_fb(&p, &fbRef, 0x4100u);
            igfxgl_pipeline_clear_fb(&p, &fbDir, 0x4100u);
            igfxgl_setup_indexed_lines_range(&p, &fbRef, &p.fastLineState, lv, p.xformVerts,
                                             idx, 0u, NL, p.fastLines, p.fastLineBounds,
                                             &outC, &mnY, &mxY, st3);
            p.fastLineSliceStart[0] = 0u; p.fastLineSliceCount[0] = outC; p.fastLineNumSlices = 1;
            igfxgl_pipeline_build_line_bins(&p, 0, H, stripH);
            for (s = 0; s < numStrips; s++) {
                igfxgl_raster_fast_lines_bin(&p, &fbRef, s, s * stripH, (s + 1) * stripH);
            }
            p.lineDirectNumSlices = 1; p.lineDirectNumStrips = numStrips;
            p.lineDirectYStart = 0; p.lineDirectStripH = stripH; p.lineDirectIdx = idx;
            igfxgl_bin_indexed_lines_range(&p, &fbDir, &p.fastLineState, lv, p.xformVerts,
                                           idx, 0u, NL, 0, H, stripH, numStrips,
                                           &p.lineSliceBins[0], &fastC, st3);
            assert(fastC >= NL - 2u);
            for (s = 0; s < numStrips; s++) {
                igfxgl_raster_indexed_lines_bin(&p, &fbDir, s, s * stripH, (s + 1) * stripH);
            }
            p.lineDirectNumSlices = 0; p.lineDirectNumStrips = 0; p.lineDirectIdx = NULL;
            assert(memcmp(fbRef.color, fbDir.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert_fb_depth_near(fbRef.depth, fbDir.depth, (size_t)W * (size_t)H, 1u);
        }
        free_fb(&fbRef); free_fb(&fbDir);
        igfxgl_pipeline_free(&p);
    }

    /* 6. Round 25B: 1x1 sub-pixel edge cull with hot IGFXGL_STATE_TRI_IDX */
    {
        enum { W = 64, H = 64 };
        IGFXGL_PIPELINE p;
        IGFXGL_FB fb;
        IGFXGL_XFORM_POS xp[6];
        IGFXGL_XFORM_BOX xb[6];
        IGFXGL_DL_STATE_TRI tris[2];
        IGFXGL_STATE_TRI_IDX triIdx[2];
        IGFXGL_MATERIAL baseMat;
        IGFXGL_RESOLVED_TRI_STATE resStates[1];
        IGFXGL_PRIM outPr[4];
        uint32_t outBn[4];
        IGFXGL_QUAD_SLICE_OUT oSc, oSse;

        igfxgl_pipeline_init(&p);
        p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
        p.lightingEnable = 1; p.activeLightMask = 1u;
        p.lights[0].enabled = 1;
        p.lights[0].position[2] = 1.0f; p.lights[0].diffuse[0] = 1.0f; p.lights[0].diffuse[3] = 1.0f;
        p.mvpDirty = 1; p.normalDirty = 1; p.lightsDirty = 1; p.lightGeomDirty = 1;
        init_fb(&fb, W, H);
        fb.useSse2 = igfxgl_detect_sse2();
        igfxgl_pipeline_prepare_submit(&p, &fb);
        baseMat = p.matFront;
        resStates[0].stIdx = igfxgl_pipeline_ensure_state(&p);
        resStates[0].isFlat = 1u; resStates[0].cullFace = 0u; resStates[0].doTex0 = 0u; resStates[0].isBlend = 0u;

        memset(xp, 0, sizeof(xp));
        memset(tris, 0, sizeof(tris));
        memset(triIdx, 0, sizeof(triIdx));
        /* Tri 0: bbox is strictly [10, 11) x [10, 11), but misses center (10.5, 10.5) */
        xp[0].sx = 10.05f; xp[0].sy = 10.05f; xp[0].sz = 5000.0f; xp[0].invW = 1.0f;
        xp[1].sx = 10.85f; xp[1].sy = 10.05f; xp[1].sz = 5000.0f; xp[1].invW = 1.0f;
        xp[2].sx = 10.05f; xp[2].sy = 10.65f; xp[2].sz = 5000.0f; xp[2].invW = 1.0f;
        /* Tri 1: bbox is [20, 21) x [20, 21) and covers center (20.5, 20.5) */
        xp[3].sx = 20.1f; xp[3].sy = 20.1f; xp[3].sz = 5000.0f; xp[3].invW = 1.0f;
        xp[4].sx = 20.9f; xp[4].sy = 20.1f; xp[4].sz = 5000.0f; xp[4].invW = 1.0f;
        xp[5].sx = 20.5f; xp[5].sy = 20.9f; xp[5].sz = 5000.0f; xp[5].invW = 1.0f;
        {
            int vi;
            for (vi = 0; vi < 6; vi++) {
                xb[vi].b[0] = (int16_t)(int)(xp[vi].sx + 0.4995f);
                xb[vi].b[1] = (int16_t)(int)(xp[vi].sy + 0.4995f);
                xb[vi].b[2] = (int16_t)(-(int)(xp[vi].sx + 0.5005f));
                xb[vi].b[3] = (int16_t)(-(int)(xp[vi].sy + 0.5005f));
            }
        }
        triIdx[0].posIdx[0] = 0u; triIdx[0].posIdx[1] = 1u; triIdx[0].posIdx[2] = 2u; triIdx[0].flags = 1u;
        triIdx[1].posIdx[0] = 3u; triIdx[1].posIdx[1] = 4u; triIdx[1].posIdx[2] = 5u; triIdx[1].flags = 1u;
        tris[1].v[2].nz = 1.0f;

        memset(&oSc, 0, sizeof(oSc)); oSc.prims = outPr; oSc.bounds = outBn; oSc.cap = 4u; oSc.minY = 32767;
        igfxgl_submit_state_tris_range(&p, &fb, resStates, &baseMat, NULL, tris, triIdx, NULL, xp, xb, 0u, 2u, 1, &oSc);
        assert(oSc.subpxCulled == 1u && oSc.count == 1u);

        memset(&oSse, 0, sizeof(oSse)); oSse.prims = outPr; oSse.bounds = outBn; oSse.cap = 4u; oSse.minY = 32767;
        igfxgl_submit_state_tris_range_sse2(&p, &fb, resStates, &baseMat, NULL, tris, triIdx, NULL, xp, xb, 0u, 2u, 1, &oSse);
        assert(oSse.subpxCulled == 1u && oSse.count == 1u);

        free_fb(&fb);
        igfxgl_pipeline_free(&p);
    }

    /* 7. Round 25C: General 4-wide SSE2 textured leaves (non-square, tiny, !zNonNeg) */
    {
        static const struct { uint32_t w, h; uint8_t wsh; } cases[4] = {
            { 64u, 32u, 6u }, { 128u, 64u, 7u }, { 16u, 16u, 4u }, { 8u, 8u, 3u }
        };
        size_t ci;
        for (ci = 0u; ci < 4u; ci++) {
            uint32_t tw = cases[ci].w, th = cases[ci].h, x, y, i;
            uint32_t *tex = (uint32_t *)malloc((size_t)tw * (size_t)th * sizeof(uint32_t));
            IGFXGL_FB fbRef, fbSse;
            IGFXGL_PRE_TRI pt;
            IGFXGL_PRE_DIAG diag;
            uint8_t uvSh = 0u;
            int bm, ident, zMode;
            assert(tex != NULL);
            for (y = 0u; y < th; y++) {
                for (x = 0u; x < tw; x++) {
                    tex[(size_t)y * tw + x] = 0xFF000000u | ((x * 13u & 255u) << 16) |
                                              ((y * 17u & 255u) << 8) | (((x + y) * 9u) & 255u);
                }
            }
            init_fb(&fbRef, 64, 32); init_fb(&fbSse, 64, 32);
            fbRef.useMmx = 1; fbRef.useSse2 = 0;
            fbSse.useMmx = 1; fbSse.useSse2 = igfxgl_detect_sse2();

            for (bm = 0; bm < 2; bm++) {
                uint8_t bmode = (bm == 0) ? 0u : 8u;
                for (ident = 0; ident < 2; ident++) {
                    for (zMode = 0; zMode < 2; zMode++) {
                        int zNonNeg = (zMode == 0);
                        if (bm == 0 && !zNonNeg) continue;
                        assert(igfxgl_sse2_pick_leaf(bmode, 0, tw - 1u, th - 1u, ident, zNonNeg, 0, 0, 1, &uvSh) != NULL);
                        assert(uvSh == 0u);
                        memset(&pt, 0, sizeof(pt));
                        pt.lx0 = 4 << 16; pt.ldx0 = 0;
                        pt.rx0 = 60 << 16; pt.rdx0 = 0;
                        pt.ex1 = 60 << 16; pt.edx1 = 0;
                        pt.triMinX = 4; pt.triMaxX = 60; pt.triMinY = 2; pt.triMaxY = 28;
                        pt.z6Anchor = zNonNeg ? (5000 << 6) : -(50 << 6);
                        pt.dz6Dx = zNonNeg ? 0 : (8 << 6);
                        pt.dz6Dy = 0;
                        pt.u16Anchor = 12345u; pt.du16Dx = 65536u; pt.du16Dy = 32768u;
                        pt.v16Anchor = 54321u; pt.dv16Dx = 16384u; pt.dv16Dy = 65536u;
                        pt.basePx = tex;
                        pt.wMask = tw - 1u; pt.hMask = th - 1u;
                        pt.wShift = cases[ci].wsh;
                        pt.blendMode = bmode; pt.fogMode = 0u; pt.kind = IGFXGL_PREK_TEX0; pt.isLess = 1u;
                        pt.flags = (uint8_t)(IGFXGL_PREF_VALID |
                                             (zNonNeg ? IGFXGL_PREF_Z_NONNEG : 0u) |
                                             (ident ? IGFXGL_PREF_IDENT_COMB : 0u));
                        for (i = 0u; i < 4u; i++) {
                            pt.combMul[i] = ident ? 256u : 192u;
                            pt.combAdd[i] = ident ? 128u : 128u + 4096u;
                        }
                        for (y = 0u; y < 32u; y++) {
                            for (x = 0u; x < 64u; x++) {
                                uint32_t zv = zNonNeg
                                    ? ((y < 8u) ? 100u : ((y < 16u) ? ((x & 2u) ? 100u : 10000u) : 10000u))
                                    : 200u;
                                fbRef.depth[y * 64u + x] = fbSse.depth[y * 64u + x] = zv;
                                fbRef.color[y * 64u + x] = fbSse.color[y * 64u + x] = 0xFF102030u;
                            }
                        }
                        memset(&diag, 0, sizeof(diag));
                        igfxgl_mmx_raster_pre_tri_strip(&pt, &fbRef, 0, 0, 64, 32, &diag);
                        igfxgl_mmx_emms();
                        memset(&diag, 0, sizeof(diag));
                        igfxgl_mmx_raster_pre_tri_strip(&pt, &fbSse, 0, 0, 64, 32, &diag);
#if defined(__i386__)
                        if (fbSse.useSse2) assert(diag.usedSse2 == 1u && diag.usedMmx == 0u);
#endif
                        if (diag.usedMmx) igfxgl_mmx_emms();
                        assert(memcmp(fbRef.color, fbSse.color, 64u * 32u * sizeof(uint32_t)) == 0);
                        assert(memcmp(fbRef.depth, fbSse.depth, 64u * 32u * sizeof(uint32_t)) == 0);
                    }
                }
            }
            free_fb(&fbRef); free_fb(&fbSse);
            free(tex);
        }
    }
}

static void test_round26_morton_sse2_bbox_and_step1(void) {
    /* 1. Round 26A: 4-wide SSE2 Morton leaves (256..2048) + 16B alignment peeling (xStart=1..4, narrow & wide) */
    {
        static const struct { uint32_t d; uint8_t wsh; } dims[4] = {
            { 256u, 8u }, { 512u, 9u }, { 1024u, 10u }, { 2048u, 11u }
        };
        size_t di;
        for (di = 0u; di < 4u; di++) {
            uint32_t d = dims[di].d, x, y, i;
            uint32_t *lin = (uint32_t *)malloc((size_t)d * (size_t)d * sizeof(uint32_t));
            uint32_t *mort = (uint32_t *)malloc((size_t)d * (size_t)d * sizeof(uint32_t));
            IGFXGL_FB fbLin, fbMort;
            IGFXGL_PRE_TRI ptLin, ptMort;
            IGFXGL_PRE_DIAG diag;
            int bm, ident, zMode;
            assert(lin != NULL && mort != NULL);
            for (y = 0u; y < d; y++) {
                uint32_t my = igfxgl_morton_part1by1(y) << 1;
                for (x = 0u; x < d; x++) {
                    uint32_t px = 0xFF000000u | ((x * 19u & 255u) << 16) |
                                  ((y * 23u & 255u) << 8) | (((x * 3u ^ y * 7u)) & 255u);
                    lin[(size_t)y * d + x] = px;
                    mort[my | igfxgl_morton_part1by1(x)] = px;
                }
            }
            init_fb(&fbLin, 64, 32); init_fb(&fbMort, 64, 32);
            fbLin.useMmx = fbMort.useMmx = 1;
            fbLin.useSse2 = fbMort.useSse2 = igfxgl_detect_sse2();

            for (bm = 0; bm < 2; bm++) {
                uint8_t bmode = (bm == 0) ? 0u : 8u;
                for (ident = 0; ident < 2; ident++) {
                    for (zMode = 0; zMode < 2; zMode++) {
                        int zNonNeg = (zMode == 0);
                        /* Slanted edges so xStart steps across alignments 1,2,3,0 and widths 1..55 */
                        memset(&ptLin, 0, sizeof(ptLin));
                        ptLin.lx0 = (1 << 16); ptLin.ldx0 = 49152;     /* +0.75 px/row */
                        ptLin.rx0 = (61 << 16); ptLin.rdx0 = -114688;  /* -1.75 px/row */
                        ptLin.ex1 = ptLin.rx0; ptLin.edx1 = ptLin.rdx0;
                        ptLin.triMinX = 1; ptLin.triMaxX = 61; ptLin.triMinY = 1; ptLin.triMaxY = 30;
                        ptLin.z6Anchor = zNonNeg ? (4000 << 6) : -(40 << 6);
                        ptLin.dz6Dx = zNonNeg ? (3 << 6) : (6 << 6);
                        ptLin.dz6Dy = 1 << 6;
                        ptLin.u16Anchor = 7777u; ptLin.du16Dx = 80000u; ptLin.du16Dy = 45000u;
                        ptLin.v16Anchor = 3333u; ptLin.dv16Dx = 35000u; ptLin.dv16Dy = 90000u;
                        ptLin.basePx = lin;
                        ptLin.wMask = d - 1u; ptLin.hMask = d - 1u; ptLin.wShift = dims[di].wsh;
                        ptLin.blendMode = bmode; ptLin.fogMode = 0u; ptLin.kind = IGFXGL_PREK_TEX0; ptLin.isLess = 1u;
                        ptLin.flags = (uint8_t)(IGFXGL_PREF_VALID |
                                                (zNonNeg ? IGFXGL_PREF_Z_NONNEG : 0u) |
                                                (ident ? IGFXGL_PREF_IDENT_COMB : 0u));
                        for (i = 0u; i < 4u; i++) {
                            ptLin.combMul[i] = ident ? 256u : 200u;
                            ptLin.combAdd[i] = ident ? 128u : 128u + 2048u;
                        }
                        ptMort = ptLin;
                        ptMort.basePx = mort;
                        ptMort.flags |= IGFXGL_PREF_MORTON;

                        for (y = 0u; y < 32u; y++) {
                            for (x = 0u; x < 64u; x++) {
                                uint32_t zv = zNonNeg
                                    ? ((y < 6u) ? 50u : ((y < 14u) ? (((x + y) & 1u) ? 50u : 9000u) : 9000u))
                                    : 300u;
                                fbLin.depth[y * 64u + x] = fbMort.depth[y * 64u + x] = zv;
                                fbLin.color[y * 64u + x] = fbMort.color[y * 64u + x] = 0xFF182838u;
                            }
                        }
                        memset(&diag, 0, sizeof(diag));
                        igfxgl_mmx_raster_pre_tri_strip(&ptLin, &fbLin, 0, 0, 64, 32, &diag);
                        if (diag.usedMmx) igfxgl_mmx_emms();
                        memset(&diag, 0, sizeof(diag));
                        igfxgl_mmx_raster_pre_tri_strip(&ptMort, &fbMort, 0, 0, 64, 32, &diag);
#if defined(__i386__)
                        if (fbMort.useSse2) {
                            assert(diag.usedSse2 == 1u && diag.usedMmx == 0u && diag.usedMorton == 1u);
                        }
#endif
                        if (diag.usedMmx) igfxgl_mmx_emms();
                        assert(memcmp(fbLin.color, fbMort.color, 64u * 32u * sizeof(uint32_t)) == 0);
                        assert(memcmp(fbLin.depth, fbMort.depth, 64u * 32u * sizeof(uint32_t)) == 0);
                    }
                }
            }
            free_fb(&fbLin); free_fb(&fbMort);
            free(lin); free(mort);
        }
    }

    /* 2. Round 26B: pxBox precompute, 2x2 sliver cull, and 3-vert SIMD single-point-light + spec shader */
    {
        enum { W = 128, H = 128, NTRIS = 40 };
        IGFXGL_PIPELINE p;
        IGFXGL_FB fbSc, fbSse;
        IGFXGL_TRI_POS uPos[NTRIS + 6];
        IGFXGL_XFORM_POS xpSc[NTRIS + 6], xpSse[NTRIS + 6];
        IGFXGL_XFORM_BOX xbSc[NTRIS + 6], xbSse[NTRIS + 6];
        IGFXGL_DL_STATE_TRI tris[NTRIS + 2];
        IGFXGL_STATE_TRI_IDX triIdx[NTRIS + 2];
        IGFXGL_MATERIAL baseMat;
        IGFXGL_RESOLVED_TRI_STATE resStates[1];
        IGFXGL_PRIM prSc[NTRIS + 2], prSse[NTRIS + 2];
        uint32_t bnSc[NTRIS + 2], bnSse[NTRIS + 2];
        IGFXGL_QUAD_SLICE_OUT oSc, oSse;
        uint32_t i, rng = 0x13572468u;

        igfxgl_pipeline_init(&p);
        p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
        p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
        p.lightingEnable = 1; p.shadeModel = IGFXGL_SMOOTH;
        p.fogEnable = 1; p.fogMode = IGFXGL_LINEAR; p.fogStart = 0.2f; p.fogEnd = 3.0f;
        /* Single positional point light with specular (lcfg = 0x14) */
        p.lights[0].enabled = 1;
        p.lights[0].position[0] = 0.2f; p.lights[0].position[1] = 0.3f;
        p.lights[0].position[2] = 1.2f; p.lights[0].position[3] = 1.0f;
        p.lights[0].diffuse[0] = 0.85f; p.lights[0].diffuse[1] = 0.75f; p.lights[0].diffuse[2] = 0.65f; p.lights[0].diffuse[3] = 1.0f;
        p.lights[0].specular[0] = 0.6f; p.lights[0].specular[1] = 0.6f; p.lights[0].specular[2] = 0.7f; p.lights[0].specular[3] = 1.0f;
        p.matFront.specular[0] = 0.5f; p.matFront.specular[1] = 0.5f; p.matFront.specular[2] = 0.5f; p.matFront.specular[3] = 1.0f;
        p.matFront.shininess = 32.0f;
        p.activeLightMask = 1u;
        p.mvpDirty = 1; p.normalDirty = 1; p.lightsDirty = 1; p.lightGeomDirty = 1;

        init_fb(&fbSc, W, H); init_fb(&fbSse, W, H);
        fbSc.useMmx = fbSse.useMmx = 1;
        fbSc.useSse2 = 0; fbSse.useSse2 = igfxgl_detect_sse2();
        igfxgl_pipeline_prepare_submit(&p, &fbSc);
        assert(igfxgl_pipeline_ensure_prims(&p, NTRIS + 4u));
        baseMat = p.matFront;
        resStates[0].stIdx = igfxgl_pipeline_ensure_state(&p);
        resStates[0].isFlat = 0u; resStates[0].cullFace = 0u; resStates[0].doTex0 = 0u; resStates[0].isBlend = 0u;

        for (i = 0u; i < NTRIS; i++) {
            rng = rng * 1664525u + 1013904223u;
            uPos[i].x = ((float)(rng & 0xFFFFu) / 65535.0f) * 1.5f - 0.75f;
            rng = rng * 1664525u + 1013904223u;
            uPos[i].y = ((float)(rng & 0xFFFFu) / 65535.0f) * 1.5f - 0.75f;
            rng = rng * 1664525u + 1013904223u;
            uPos[i].z = ((float)(rng & 0xFFFFu) / 65535.0f) * 0.6f - 0.3f;
        }
        /* Two extra 2x1 / 2x2 sub-pixel sliver triangles that cross a pixel boundary but miss all centers */
        /* Screen x = (ndc + 1) * 64: pixel centers at k + 0.5 -> x=10.8..11.2 straddles pixel 10 & 11 (2x1 bbox), y=10.1..10.3 misses y=10.5 */
        uPos[NTRIS + 0].x = (10.80f / 64.0f) - 1.0f; uPos[NTRIS + 0].y = 1.0f - (10.10f / 64.0f); uPos[NTRIS + 0].z = 0.0f;
        uPos[NTRIS + 1].x = (11.20f / 64.0f) - 1.0f; uPos[NTRIS + 1].y = 1.0f - (10.10f / 64.0f); uPos[NTRIS + 1].z = 0.0f;
        uPos[NTRIS + 2].x = (11.00f / 64.0f) - 1.0f; uPos[NTRIS + 2].y = 1.0f - (10.35f / 64.0f); uPos[NTRIS + 2].z = 0.0f;
        /* Diagonal 2x2 sliver between (20.5,20.5) and (21.5,21.5) missing all 4 centers */
        uPos[NTRIS + 3].x = (20.70f / 64.0f) - 1.0f; uPos[NTRIS + 3].y = 1.0f - (20.70f / 64.0f); uPos[NTRIS + 3].z = 0.0f;
        uPos[NTRIS + 4].x = (21.30f / 64.0f) - 1.0f; uPos[NTRIS + 4].y = 1.0f - (21.20f / 64.0f); uPos[NTRIS + 4].z = 0.0f;
        uPos[NTRIS + 5].x = (21.20f / 64.0f) - 1.0f; uPos[NTRIS + 5].y = 1.0f - (21.30f / 64.0f); uPos[NTRIS + 5].z = 0.0f;

        igfxgl_xform_tri_pos_range(&p, &fbSc, uPos, 0u, NTRIS + 6u, 1, xpSc, xbSc);
        igfxgl_xform_tri_pos_range_sse2(&p, &fbSse, uPos, 0u, NTRIS + 6u, 1, xpSse, xbSse);
        for (i = 0u; i < NTRIS + 6u; i++) {
            assert(memcmp(xbSc[i].b, xbSse[i].b, sizeof(xbSc[i].b)) == 0);
        }

        memset(tris, 0, sizeof(tris));
        memset(triIdx, 0, sizeof(triIdx));
        for (i = 0u; i < NTRIS + 2u; i++) {
            uint32_t k;
            if (i < NTRIS) {
                tris[i].posIdx[0] = i % NTRIS;
                tris[i].posIdx[1] = (i + 5u) % NTRIS;
                tris[i].posIdx[2] = (i + 11u) % NTRIS;
            } else if (i == NTRIS) {
                tris[i].posIdx[0] = NTRIS + 0u;
                tris[i].posIdx[1] = NTRIS + 1u;
                tris[i].posIdx[2] = NTRIS + 2u;
            } else {
                tris[i].posIdx[0] = NTRIS + 3u;
                tris[i].posIdx[1] = NTRIS + 4u;
                tris[i].posIdx[2] = NTRIS + 5u;
            }
            for (k = 0u; k < 3u; k++) {
                uint32_t pi = tris[i].posIdx[k];
                tris[i].v[k].x = uPos[pi].x; tris[i].v[k].y = uPos[pi].y; tris[i].v[k].z = uPos[pi].z;
                tris[i].v[k].nx = (i & 1u) ? 0.0f : (0.1f * (float)k);
                tris[i].v[k].ny = (i & 1u) ? 0.0f : (-0.1f * (float)k);
                tris[i].v[k].nz = 1.0f;
                tris[i].v[k].color = 0xFFFFFFFFu;
                triIdx[i].posIdx[k] = pi;
            }
            tris[i].flags = (uint16_t)(i & 1u);
            triIdx[i].flags = tris[i].flags;
        }

        memset(&oSc, 0, sizeof(oSc)); oSc.prims = prSc; oSc.bounds = bnSc; oSc.cap = NTRIS + 2u; oSc.minY = 32767;
        igfxgl_submit_state_tris_range(&p, &fbSc, resStates, &baseMat, NULL, tris, triIdx, NULL, xpSc, xbSc, 0u, NTRIS + 2u, 1, &oSc);
        memset(&oSse, 0, sizeof(oSse)); oSse.prims = prSse; oSse.bounds = bnSse; oSse.cap = NTRIS + 2u; oSse.minY = 32767;
        igfxgl_submit_state_tris_range_sse2(&p, &fbSse, resStates, &baseMat, NULL, tris, triIdx, NULL, xpSse, xbSse, 0u, NTRIS + 2u, 1, &oSse);

        assert(oSc.subpxCulled >= 2u && oSc.subpxCulled == oSse.subpxCulled);
        assert(oSc.count == oSse.count && oSc.count > 10u);

        memcpy(p.prims, oSc.prims, (size_t)oSc.count * sizeof(IGFXGL_PRIM));
        memcpy(p.primBounds, oSc.bounds, (size_t)oSc.count * sizeof(uint32_t));
        p.primCount = oSc.count; p.batchMinY = oSc.minY; p.batchMaxY = oSc.maxY;
        igfxgl_pipeline_clear_fb(&p, &fbSc, 0x4100u);
        igfxgl_raster_batch(&p, &fbSc, 1);

        memcpy(p.prims, oSse.prims, (size_t)oSse.count * sizeof(IGFXGL_PRIM));
        memcpy(p.primBounds, oSse.bounds, (size_t)oSse.count * sizeof(uint32_t));
        p.primCount = oSse.count; p.batchMinY = oSse.minY; p.batchMaxY = oSse.maxY;
        igfxgl_pipeline_clear_fb(&p, &fbSse, 0x4100u);
        igfxgl_raster_batch(&p, &fbSse, 1);

        assert_fb_color_near(fbSc.color, fbSse.color, (size_t)W * (size_t)H, 2);
        assert_fb_depth_near(fbSc.depth, fbSse.depth, (size_t)W * (size_t)H, 2u);

        free_fb(&fbSc); free_fb(&fbSse);
        igfxgl_pipeline_free(&p);
    }

    /* 3. Round 26C: steps == 1 direct-index lines (flat & smooth, strip-crossing) + 4-wide xform_line_verts_sse2 */
    {
        enum { W = 128, H = 128, stripH = 32, numStrips = 4, NL = 40, NV = 80 };
        IGFXGL_PIPELINE p;
        IGFXGL_FB fbRef, fbDir;
        IGFXGL_LINE_VERT lv[NV];
        uint32_t idx[NL * 2u], i, fastC = 0u, outC = 0u, st3[3];
        int16_t mnY = 32767, mxY = 0;
        int32_t s, mode;

        igfxgl_pipeline_init(&p);
        p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
        p.clearDepth = 1.0f;
        init_fb(&fbRef, W, H); init_fb(&fbDir, W, H);
        memset(lv, 0, sizeof(lv));
        /* Build ~1-pixel (steps == 1) and ~2..5-pixel lines, including lines straddling y=31..32 strip boundary */
        for (i = 0u; i < NL; i++) {
            float sx0 = 4.2f + (float)((i * 3u) % 118u);
            float sy0 = (i % 4u == 0u) ? 31.6f : (5.3f + (float)((i * 7u) % 115u));
            float dxPx = (i < 28u) ? ((i & 1u) ? 0.95f : -0.85f) : 3.4f;
            float dyPx = (i < 28u) ? ((i & 2u) ? 0.90f : -0.70f) : 2.8f;
            float z = -0.6f + (float)(i % 11u) * 0.1f;
            lv[i * 2u].x = (sx0 / 64.0f) - 1.0f;
            lv[i * 2u].y = 1.0f - (sy0 / 64.0f);
            lv[i * 2u].z = z;
            lv[i * 2u].color = 0xFF204080u + i * 0x00030501u;
            lv[i * 2u + 1u].x = ((sx0 + dxPx) / 64.0f) - 1.0f;
            lv[i * 2u + 1u].y = 1.0f - ((sy0 + dyPx) / 64.0f);
            lv[i * 2u + 1u].z = z + 0.02f;
            lv[i * 2u + 1u].color = 0xFFE07030u - i * 0x00020103u;
            idx[i * 2u] = i * 2u; idx[i * 2u + 1u] = i * 2u + 1u;
        }

        for (mode = 0; mode < 4; mode++) {
            p.depthTest = (mode & 1); p.depthMask = (mode & 1); p.depthFunc = IGFXGL_LESS;
            p.shadeModel = (mode & 2) ? IGFXGL_FLAT : IGFXGL_SMOOTH;
            p.fogEnable = 0;
            p.stateDirty = 1;
            igfxgl_pipeline_prepare_submit(&p, &fbRef);
            igfxgl_pipeline_fill_state(&p, &p.fastLineState);
            assert(igfxgl_pipeline_ensure_xform_verts(&p, NV));
            assert(igfxgl_pipeline_ensure_fast_lines(&p, NL));
            igfxgl_xform_line_verts_range_sse2(&p, &fbRef, &p.fastLineState, lv, 0u, NV, p.xformVerts);

            igfxgl_pipeline_clear_fb(&p, &fbRef, 0x4100u);
            igfxgl_pipeline_clear_fb(&p, &fbDir, 0x4100u);

            igfxgl_setup_indexed_lines_range(&p, &fbRef, &p.fastLineState, lv, p.xformVerts,
                                             idx, 0u, NL, p.fastLines, p.fastLineBounds,
                                             &outC, &mnY, &mxY, st3);
            p.fastLineSliceStart[0] = 0u; p.fastLineSliceCount[0] = outC; p.fastLineNumSlices = 1;
            igfxgl_pipeline_build_line_bins(&p, 0, H, stripH);
            for (s = 0; s < numStrips; s++) {
                igfxgl_raster_fast_lines_bin(&p, &fbRef, s, s * stripH, (s + 1) * stripH);
            }

            p.lineDirectNumSlices = 1; p.lineDirectNumStrips = numStrips;
            p.lineDirectYStart = 0; p.lineDirectStripH = stripH; p.lineDirectIdx = idx;
            igfxgl_bin_indexed_lines_range(&p, &fbDir, &p.fastLineState, lv, p.xformVerts,
                                           idx, 0u, NL, 0, H, stripH, numStrips,
                                           &p.lineSliceBins[0], &fastC, st3);
            assert(fastC == NL);
            for (s = 0; s < numStrips; s++) {
                igfxgl_raster_indexed_lines_bin(&p, &fbDir, s, s * stripH, (s + 1) * stripH);
            }
            p.lineDirectNumSlices = 0; p.lineDirectNumStrips = 0; p.lineDirectIdx = NULL;

            assert(memcmp(fbRef.color, fbDir.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fbRef.depth, fbDir.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
        }
        free_fb(&fbRef); free_fb(&fbDir);
        igfxgl_pipeline_free(&p);
    }
}

static void test_round27_simduv_idx8_perspspan_and_linestrip_sse2(void) {
    /* 1. Round 27A: SIMD-UV linear leaves across all 7 sizes (32..2048), 1..3-px tip rows, partial Z, ADD & OPAQUE */
    {
        static const struct { uint32_t d; uint8_t wsh; } dims[7] = {
            { 32u, 5u }, { 64u, 6u }, { 128u, 7u }, { 256u, 8u },
            { 512u, 9u }, { 1024u, 10u }, { 2048u, 11u }
        };
        size_t di;
        for (di = 0u; di < 7u; di++) {
            uint32_t d = dims[di].d, x, y, i;
            uint32_t *tex = (uint32_t *)malloc((size_t)d * (size_t)d * sizeof(uint32_t));
            IGFXGL_FB fbMmx, fbSse;
            IGFXGL_PRE_TRI pt;
            IGFXGL_PRE_DIAG diag;
            int bm, ident;
            assert(tex != NULL);
            for (y = 0u; y < d; y++) {
                for (x = 0u; x < d; x++) {
                    tex[(size_t)y * d + x] = 0xFF000000u | ((x * 29u & 255u) << 16) |
                                             ((y * 31u & 255u) << 8) | (((x * 5u ^ y * 13u)) & 255u);
                }
            }
            init_fb(&fbMmx, 64, 32); init_fb(&fbSse, 64, 32);
            fbMmx.useMmx = 1; fbMmx.useSse2 = 0;
            fbSse.useMmx = 1; fbSse.useSse2 = igfxgl_detect_sse2();

            for (bm = 0; bm < 2; bm++) {
                uint8_t bmode = (bm == 0) ? 0u : 8u;
                for (ident = 0; ident < 2; ident++) {
                    /* Triangle tip starts at width 1 px and widens to ~45 px, crossing all alignments & 0..3 tails */
                    memset(&pt, 0, sizeof(pt));
                    pt.lx0 = (30 << 16); pt.ldx0 = -49152;
                    pt.rx0 = (31 << 16); pt.rdx0 = 65536;
                    pt.ex1 = pt.rx0; pt.edx1 = pt.rdx0;
                    pt.triMinX = 1; pt.triMaxX = 63; pt.triMinY = 0; pt.triMaxY = 31;
                    pt.z6Anchor = 3500 << 6; pt.dz6Dx = 2 << 6; pt.dz6Dy = 1 << 6;
                    pt.u16Anchor = 98765u; pt.du16Dx = 0xFFFEE123u; pt.du16Dy = 43210u; /* negative wrap-around du! */
                    pt.v16Anchor = 13579u; pt.dv16Dx = 71234u; pt.dv16Dy = 0xFFFC1234u;
                    pt.basePx = tex;
                    pt.wMask = d - 1u; pt.hMask = d - 1u; pt.wShift = dims[di].wsh;
                    pt.blendMode = bmode; pt.fogMode = 0u; pt.kind = IGFXGL_PREK_TEX0; pt.isLess = 1u;
                    pt.flags = (uint8_t)(IGFXGL_PREF_VALID | IGFXGL_PREF_Z_NONNEG |
                                         (ident ? IGFXGL_PREF_IDENT_COMB : 0u));
                    for (i = 0u; i < 4u; i++) {
                        pt.combMul[i] = ident ? 256u : 180u;
                        pt.combAdd[i] = ident ? 128u : 128u + 3072u;
                    }
                    for (y = 0u; y < 32u; y++) {
                        for (x = 0u; x < 64u; x++) {
                            uint32_t zv = (y % 5u == 0u) ? 40u : ((y % 3u == 0u) ? (((x + y) & 1u) ? 40u : 9000u) : 9000u);
                            fbMmx.depth[y * 64u + x] = fbSse.depth[y * 64u + x] = zv;
                            fbMmx.color[y * 64u + x] = fbSse.color[y * 64u + x] = 0xFF122334u;
                        }
                    }
                    memset(&diag, 0, sizeof(diag));
                    igfxgl_mmx_raster_pre_tri_strip(&pt, &fbMmx, 0, 0, 64, 32, &diag);
                    igfxgl_mmx_emms();
                    memset(&diag, 0, sizeof(diag));
                    igfxgl_mmx_raster_pre_tri_strip(&pt, &fbSse, 0, 0, 64, 32, &diag);
                    if (diag.usedMmx) igfxgl_mmx_emms();
                    assert(memcmp(fbMmx.color, fbSse.color, 64u * 32u * sizeof(uint32_t)) == 0);
                    assert(memcmp(fbMmx.depth, fbSse.depth, 64u * 32u * sizeof(uint32_t)) == 0);
                }
            }
            free_fb(&fbMmx); free_fb(&fbSse);
            free(tex);
        }
    }

    /* 2. Round 27B: 4-wide SSE2 perspective span batch (igfxgl_spans_flat_z2_sse2 vs MMX bit-exact) */
    {
        enum { W = 96, H = 8, TD = 64 };
        uint32_t texLin[TD * TD], texMort[TD * TD];
        IGFXGL_FB fbMmx, fbSse;
        IGFXGL_MMX_TRI cfg;
        IGFXGL_MMX_SPAN_ITEM itemsMmx[8], itemsSse[8];
        uint32_t x, y;
        int mort, bm, fogM;

        for (y = 0u; y < TD; y++) {
            uint32_t my = igfxgl_morton_part1by1(y) << 1;
            for (x = 0u; x < TD; x++) {
                uint32_t px = 0xFF000000u | ((x * 17u & 255u) << 16) |
                              ((y * 29u & 255u) << 8) | (((x + y * 3u) * 11u) & 255u);
                texLin[y * TD + x] = px;
                texMort[my | igfxgl_morton_part1by1(x)] = px;
            }
        }
        init_fb(&fbMmx, W, H); init_fb(&fbSse, W, H);

        for (mort = 0; mort < 2; mort++) {
            for (bm = 0; bm < 2; bm++) {
                for (fogM = 1; fogM <= 2; fogM++) {
                    memset(&cfg, 0, sizeof(cfg));
                    cfg.texPx = texLin;
                    cfg.mortonPx = mort ? texMort : NULL;
                    cfg.wMask = TD - 1u; cfg.hMask = TD - 1u; cfg.wShift = 6u;
                    cfg.linear = 0u; cfg.isLess = 1u; cfg.colMode = 1u;
                    cfg.fogMode = (uint8_t)fogM;
                    cfg.blendMode = (bm == 0) ? 0u : 8u;
                    cfg.dz6Dx = 5 << 6;
                    cfg.dfg16Dx = 2048;
                    cfg.combMul[0] = 200u; cfg.combMul[1] = 180u; cfg.combMul[2] = 220u; cfg.combMul[3] = 256u;
                    cfg.combAdd[0] = 128u + 1024u; cfg.combAdd[1] = 128u + 2048u; cfg.combAdd[2] = 128u + 512u; cfg.combAdd[3] = 128u;
                    cfg.fogCol32 = 0x00305070u;

                    for (y = 0u; y < H; y++) {
                        for (x = 0u; x < W; x++) {
                            uint32_t zv = ((x + y) % 5u == 0u) ? 50u : 9000u;
                            fbMmx.depth[y * W + x] = fbSse.depth[y * W + x] = zv;
                            fbMmx.color[y * W + x] = fbSse.color[y * W + x] = 0xFF152535u;
                        }
                        itemsMmx[y].cDst = fbMmx.color + y * W + (y & 3u);
                        itemsMmx[y].zDst = fbMmx.depth + y * W + (y & 3u);
                        itemsMmx[y].len = (int32_t)(3 + y * 9u);
                        itemsMmx[y].z6 = (int32_t)((1200 + y * 30u) << 6);
                        itemsMmx[y].u16 = 4000u + y * 90000u;
                        itemsMmx[y].v16 = 7000u + y * 50000u;
                        itemsMmx[y].du16 = 45000u + y * 3000u;
                        itemsMmx[y].dv16 = 28000u + y * 5000u;
                        itemsMmx[y].fg16 = (160 << 16) - (int32_t)y * (10 << 16);

                        itemsSse[y] = itemsMmx[y];
                        itemsSse[y].cDst = fbSse.color + y * W + (y & 3u);
                        itemsSse[y].zDst = fbSse.depth + y * W + (y & 3u);
                    }
                    igfxgl_spans_flat_z2_mmx(&cfg, itemsMmx, H);
                    igfxgl_spans_flat_z2_sse2(&cfg, itemsSse, H);
                    assert(memcmp(fbMmx.color, fbSse.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                    assert(memcmp(fbMmx.depth, fbSse.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                }
            }
        }
        free_fb(&fbMmx); free_fb(&fbSse);
    }

    /* 3. Round 27C: 8-byte IGFXGL_STATE_TRI_IDX8 + split xformBox (-16384 clipped sentinel, allInside=0) */
    {
        enum { W = 128, H = 128, NPOS = 23, NTRIS = 16 };
        IGFXGL_PIPELINE p;
        IGFXGL_FB fbSc, fbSse;
        IGFXGL_TRI_POS uPos[NPOS];
        IGFXGL_XFORM_POS xpSc[NPOS], xpSse[NPOS];
        IGFXGL_XFORM_BOX xbSc[NPOS], xbSse[NPOS];
        IGFXGL_DL_STATE_TRI tris[NTRIS];
        IGFXGL_STATE_TRI_IDX8 triIdx8[NTRIS];
        IGFXGL_MATERIAL baseMat;
        IGFXGL_RESOLVED_TRI_STATE resStates[1];
        IGFXGL_PRIM prSc[NTRIS * 4], prSse[NTRIS * 4];
        uint32_t bnSc[NTRIS * 4], bnSse[NTRIS * 4];
        IGFXGL_QUAD_SLICE_OUT oSc, oSse;
        uint32_t i;

        assert(sizeof(IGFXGL_STATE_TRI_IDX8) == 8u);
        assert(sizeof(IGFXGL_XFORM_BOX) == 8u);
        assert(sizeof(IGFXGL_XFORM_POS) == 24u);

        igfxgl_pipeline_init(&p);
        p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
        p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
        p.lightingEnable = 1; p.shadeModel = IGFXGL_SMOOTH;
        p.lights[0].enabled = 1;
        p.lights[0].position[0] = 0.2f; p.lights[0].position[1] = 0.4f;
        p.lights[0].position[2] = 1.0f; p.lights[0].position[3] = 0.0f;
        p.lights[0].diffuse[0] = 0.9f; p.lights[0].diffuse[1] = 0.8f; p.lights[0].diffuse[2] = 0.7f; p.lights[0].diffuse[3] = 1.0f;
        p.activeLightMask = 1u;
        p.mvpDirty = 1; p.normalDirty = 1; p.lightsDirty = 1; p.lightGeomDirty = 1;

        init_fb(&fbSc, W, H); init_fb(&fbSse, W, H);
        fbSc.useMmx = fbSse.useMmx = 1;
        fbSc.useSse2 = 0; fbSse.useSse2 = igfxgl_detect_sse2();
        igfxgl_pipeline_prepare_submit(&p, &fbSc);
        assert(igfxgl_pipeline_ensure_prims(&p, 64u));
        baseMat = p.matFront;
        resStates[0].stIdx = igfxgl_pipeline_ensure_state(&p);
        resStates[0].isFlat = 0u; resStates[0].cullFace = 0u; resStates[0].doTex0 = 0u; resStates[0].isBlend = 0u;

        /* Mix unclipped interior vertices, frustum-clipped vertices (|x|>1.4), and 0-px subpixel vertices */
        for (i = 0u; i < 16u; i++) {
            float a = (float)i * 0.41f;
            uPos[i].x = 0.6f * (float)((i % 5u) - 2) * 0.45f + 0.05f * (float)(i & 3u);
            uPos[i].y = 0.6f * (float)(((i + 2u) % 5u) - 2) * 0.45f - 0.03f * a;
            uPos[i].z = -0.3f + 0.04f * (float)i;
        }
        /* Clipped vertices outside [-1, +1] NDC */
        uPos[16].x = -1.45f; uPos[16].y =  0.20f; uPos[16].z = 0.1f;
        uPos[17].x =  1.50f; uPos[17].y = -0.15f; uPos[17].z = 0.1f;
        uPos[18].x = -1.80f; uPos[18].y = -1.60f; uPos[18].z = 0.1f;
        uPos[19].x = -1.70f; uPos[19].y = -1.50f; uPos[19].z = 0.1f;
        /* Sub-pixel 0-pixel triangle vertices inside pixel 15 without touching (15.5, 15.5) */
        uPos[20].x = (15.10f / 64.0f) - 1.0f; uPos[20].y = 1.0f - (15.10f / 64.0f); uPos[20].z = 0.0f;
        uPos[21].x = (15.40f / 64.0f) - 1.0f; uPos[21].y = 1.0f - (15.10f / 64.0f); uPos[21].z = 0.0f;
        uPos[22].x = (15.20f / 64.0f) - 1.0f; uPos[22].y = 1.0f - (15.35f / 64.0f); uPos[22].z = 0.0f;

        igfxgl_xform_tri_pos_range(&p, &fbSc, uPos, 0u, NPOS, 0, xpSc, xbSc);
        igfxgl_xform_tri_pos_range_sse2(&p, &fbSse, uPos, 0u, NPOS, 0, xpSse, xbSse);
        assert(xbSse[16].b[0] == -16384 && xbSse[17].b[0] == -16384);
        for (i = 0u; i < NPOS; i++) {
            assert(xpSc[i].outcode == xpSse[i].outcode);
            assert(memcmp(xbSc[i].b, xbSse[i].b, sizeof(xbSc[i].b)) == 0);
        }

        memset(tris, 0, sizeof(tris));
        memset(triIdx8, 0, sizeof(triIdx8));
        for (i = 0u; i < NTRIS; i++) {
            uint32_t p0, p1, p2, k;
            if (i < 12u) {
                p0 = i; p1 = (i + 3u) % 16u; p2 = (i + 7u) % 16u;
            } else if (i == 12u) {
                /* Straddles left clip plane -> must NOT be subpx-culled; must clip and emit! */
                p0 = 16u; p1 = 2u; p2 = 5u;
            } else if (i == 13u) {
                /* Straddles right clip plane -> must clip and emit! */
                p0 = 1u; p1 = 17u; p2 = 9u;
            } else if (i == 14u) {
                /* Completely outside left plane -> must frustum-cull! */
                p0 = 16u; p1 = 18u; p2 = 19u;
            } else {
                /* 0-pixel unclipped subpixel triangle -> must fast-reject via pminsw! */
                p0 = 20u; p1 = 21u; p2 = 22u;
            }
            tris[i].posIdx[0] = p0; tris[i].posIdx[1] = p1; tris[i].posIdx[2] = p2;
            triIdx8[i].posIdx[0] = (uint16_t)p0;
            triIdx8[i].posIdx[1] = (uint16_t)p1;
            triIdx8[i].posIdx[2] = (uint16_t)p2;
            for (k = 0u; k < 3u; k++) {
                uint32_t pi = tris[i].posIdx[k];
                tris[i].v[k].x = uPos[pi].x; tris[i].v[k].y = uPos[pi].y; tris[i].v[k].z = uPos[pi].z;
                tris[i].v[k].nz = 1.0f; tris[i].v[k].color = 0xFFFFFFFFu;
            }
            tris[i].flags = 1u; triIdx8[i].flags = 1u;
        }

        memset(&oSc, 0, sizeof(oSc)); oSc.prims = prSc; oSc.bounds = bnSc; oSc.cap = NTRIS * 4u; oSc.minY = 32767;
        igfxgl_submit_state_tris_range(&p, &fbSc, resStates, &baseMat, NULL, tris, NULL, triIdx8, xpSc, xbSc, 0u, NTRIS, 0, &oSc);
        memset(&oSse, 0, sizeof(oSse)); oSse.prims = prSse; oSse.bounds = bnSse; oSse.cap = NTRIS * 4u; oSse.minY = 32767;
        igfxgl_submit_state_tris_range_sse2(&p, &fbSse, resStates, &baseMat, NULL, tris, NULL, triIdx8, xpSse, xbSse, 0u, NTRIS, 0, &oSse);

        assert(oSc.subpxCulled >= 1u && oSc.subpxCulled == oSse.subpxCulled);
        assert(oSc.culled >= 1u && oSc.culled == oSse.culled);
        assert(oSc.count == oSse.count && oSc.count >= 6u);

        memcpy(p.prims, oSc.prims, (size_t)oSc.count * sizeof(IGFXGL_PRIM));
        memcpy(p.primBounds, oSc.bounds, (size_t)oSc.count * sizeof(uint32_t));
        p.primCount = oSc.count; p.batchMinY = oSc.minY; p.batchMaxY = oSc.maxY;
        igfxgl_pipeline_clear_fb(&p, &fbSc, 0x4100u);
        igfxgl_raster_batch(&p, &fbSc, 1);

        memcpy(p.prims, oSse.prims, (size_t)oSse.count * sizeof(IGFXGL_PRIM));
        memcpy(p.primBounds, oSse.bounds, (size_t)oSse.count * sizeof(uint32_t));
        p.primCount = oSse.count; p.batchMinY = oSse.minY; p.batchMaxY = oSse.maxY;
        igfxgl_pipeline_clear_fb(&p, &fbSse, 0x4100u);
        igfxgl_raster_batch(&p, &fbSse, 1);

        assert_fb_color_near(fbSc.color, fbSse.color, (size_t)W * (size_t)H, 2);
        assert_fb_depth_near(fbSc.depth, fbSse.depth, (size_t)W * (size_t)H, 2u);

        free_fb(&fbSc); free_fb(&fbSse);
        igfxgl_pipeline_free(&p);
    }

    /* 4. Round 27D: Contiguous-pair SSE2 strip line rasterizer + early-clipped xform_line_verts_range_sse2 */
    {
        enum { W = 128, H = 128, stripH = 32, numStrips = 4, NL = 64, NV = 128 };
        IGFXGL_PIPELINE p;
        IGFXGL_FB fbScalar, fbSse;
        IGFXGL_LINE_VERT lv[NV];
        uint32_t idx[NL * 2u], i, fastC = 0u, st3[3];
        int32_t s, mode;

        igfxgl_pipeline_init(&p);
        p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
        p.clearDepth = 1.0f;
        init_fb(&fbScalar, W, H); init_fb(&fbSse, W, H);
        memset(lv, 0, sizeof(lv));

        /* Put a clipped vertex in the VERY FIRST 4-vertex group (lv[1]) to verify 4-wide rcpps continues! */
        for (i = 0u; i < NL; i++) {
            float sx0 = 3.2f + (float)((i * 11u) % 120u);
            float sy0 = 2.4f + (float)((i * 17u) % 120u);
            float dxPx = (i % 7u == 0u) ? 0.2f : ((i % 5u == 0u) ? 1.0f : ((i % 3u == 0u) ? 2.0f : 28.6f));
            float dyPx = (i % 7u == 0u) ? 0.1f : ((i % 5u == 0u) ? -0.9f : ((i % 3u == 0u) ? 1.9f : -41.3f));
            if (sx0 + dxPx > 125.0f) dxPx = -dxPx;
            if (sy0 + dyPx > 125.0f || sy0 + dyPx < 2.0f) dyPx = -dyPx * 0.4f;
            lv[i * 2u].x = (sx0 / 64.0f) - 1.0f;
            lv[i * 2u].y = 1.0f - (sy0 / 64.0f);
            lv[i * 2u].z = -0.7f + (float)(i % 13u) * 0.1f;
            lv[i * 2u].color = ((i & 1u) ? 0x80000000u : 0xFF000000u) | ((i * 37u & 255u) << 16) |
                               ((i * 73u & 255u) << 8) | ((i * 19u) & 255u);
            lv[i * 2u + 1u].x = (i == 0u) ? 1.65f : (((sx0 + dxPx) / 64.0f) - 1.0f);
            lv[i * 2u + 1u].y = 1.0f - ((sy0 + dyPx) / 64.0f);
            lv[i * 2u + 1u].z = lv[i * 2u].z + 0.05f;
            lv[i * 2u + 1u].color = 0xFF000000u | (((255u - i * 29u) & 255u) << 16) |
                                    (((128u + i * 41u) & 255u) << 8) | ((200u - i * 13u) & 255u);
            idx[i * 2u] = i * 2u; idx[i * 2u + 1u] = i * 2u + 1u;
        }

        for (mode = 0; mode < 4; mode++) {
            p.depthTest = (mode & 1); p.depthMask = (mode & 1); p.depthFunc = IGFXGL_LESS;
            p.shadeModel = (mode & 2) ? IGFXGL_FLAT : IGFXGL_SMOOTH;
            p.stateDirty = 1;
            igfxgl_pipeline_prepare_submit(&p, &fbScalar);
            igfxgl_pipeline_fill_state(&p, &p.fastLineState);
            assert(igfxgl_pipeline_ensure_xform_verts(&p, NV));
            igfxgl_xform_line_verts_range_sse2(&p, &fbSse, &p.fastLineState, lv, 0u, NV, p.xformVerts);
            assert(((uint32_t)p.xformVerts[1].z6 & IGFXGL_XF_CLIPPED) != 0u);

            igfxgl_pipeline_clear_fb(&p, &fbScalar, 0x4100u);
            igfxgl_pipeline_clear_fb(&p, &fbSse, 0x4100u);

            p.lineDirectNumSlices = 1; p.lineDirectNumStrips = numStrips;
            p.lineDirectYStart = 0; p.lineDirectStripH = stripH; p.lineDirectIdx = idx;
            igfxgl_bin_indexed_lines_range(&p, &fbScalar, &p.fastLineState, lv, p.xformVerts,
                                           idx, 0u, NL, 0, H, stripH, numStrips,
                                           &p.lineSliceBins[0], &fastC, st3);
            assert(fastC == NL - 1u && p.lineSliceBins[0].slowCount == 1u);

            for (s = 0; s < numStrips; s++) {
                igfxgl_raster_indexed_lines_bin(&p, &fbScalar, s, s * stripH, (s + 1) * stripH);
                igfxgl_raster_indexed_lines_bin_sse2(&p, &fbSse, s, s * stripH, (s + 1) * stripH);
            }
            p.lineDirectNumSlices = 0; p.lineDirectNumStrips = 0; p.lineDirectIdx = NULL;

            assert(memcmp(fbScalar.color, fbSse.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fbScalar.depth, fbSse.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
        }
        free_fb(&fbScalar); free_fb(&fbSse);
        igfxgl_pipeline_free(&p);
    }
}

static void test_round28_simdmort_quadlight_and_packed_lines(void)
{
    if (!igfxgl_detect_sse2()) return;

    /* 1. Zero-LUT 16-bit SIMD-Morton leaves (256/512/1024/2048) via igfxgl_spans_flat_z2_sse2 vs MMX */
    {
        static const uint32_t dims[4]   = { 256u, 512u, 1024u, 2048u };
        static const uint32_t shifts[4] = {   8u,   9u,   10u,   11u };
        int di, bmIdx, idIdx, fogIdx;
        for (di = 0; di < 4; di++) {
            uint32_t dim = dims[di];
            size_t npx = (size_t)dim * (size_t)dim;
            uint32_t *mort = (uint32_t *)malloc(npx * sizeof(uint32_t));
            uint32_t y, x;
            assert(mort != NULL);
            for (y = 0u; y < dim; y++) {
                uint32_t my = igfxgl_morton_part1by1(y) << 1;
                for (x = 0u; x < dim; x++) {
                    mort[my | igfxgl_morton_part1by1(x)] =
                        0xFF000000u | (((x * 37u + y * 13u) & 255u) << 16) |
                        (((x * 11u ^ y * 53u) & 255u) << 8) | (((x + y * 7u) * 29u) & 255u);
                }
            }
            for (bmIdx = 0; bmIdx < 2; bmIdx++) {
                for (idIdx = 0; idIdx < 2; idIdx++) {
                    for (fogIdx = 0; fogIdx < 2; fogIdx++) {
                        enum { N = 64 };
                        uint32_t cMmx[N], zMmx[N], cSse[N], zSse[N];
                        IGFXGL_MMX_TRI cfg;
                        IGFXGL_MMX_SPAN_ITEM itemsMmx[5], itemsSse[5];
                        static const int offs[5] = { 0, 4, 9, 16, 37 };
                        static const int lens[5] = { 1, 2, 3, 19, 23 };
                        int k;
                        for (k = 0; k < N; k++) {
                            cMmx[k] = cSse[k] = 0xFF102030u + (uint32_t)k * 0x010203u;
                            zMmx[k] = zSse[k] = ((k % 5) == 2) ? 100u : 500000u;
                        }
                        memset(&cfg, 0, sizeof(cfg));
                        cfg.texPx = mort;
                        cfg.mortonPx = mort;
                        cfg.wMask = dim - 1u;
                        cfg.hMask = dim - 1u;
                        cfg.wShift = shifts[di];
                        cfg.dz6Dx = 192;
                        cfg.dfg16Dx = 512;
                        cfg.fogCol32 = 0x00305080u;
                        cfg.combMul[0] = idIdx ? 256u : 200u;
                        cfg.combMul[1] = idIdx ? 256u : 180u;
                        cfg.combMul[2] = idIdx ? 256u : 220u;
                        cfg.combMul[3] = 256u;
                        cfg.combAdd[0] = idIdx ? 128u : 4000u;
                        cfg.combAdd[1] = idIdx ? 128u : 2000u;
                        cfg.combAdd[2] = idIdx ? 128u : 1000u;
                        cfg.combAdd[3] = 128u;
                        cfg.colMode = idIdx ? 0u : 1u;
                        cfg.fogMode = fogIdx ? 2u : 0u;
                        cfg.blendMode = bmIdx ? 8u : 0u;
                        cfg.linear = 0u;
                        cfg.isLess = 1u;
                        for (k = 0; k < 5; k++) {
                            itemsMmx[k].cDst = cMmx + offs[k];
                            itemsMmx[k].zDst = zMmx + offs[k];
                            itemsMmx[k].len = lens[k];
                            itemsMmx[k].z6 = 8000 + k * 600;
                            itemsMmx[k].u16 = (uint32_t)(k * 131 + 17) * 65536u + 12345u;
                            itemsMmx[k].v16 = (uint32_t)(k * 257 + 205) * 65536u + 54321u;
                            itemsMmx[k].du16 = 97531u + (uint32_t)k * 33333u;
                            itemsMmx[k].dv16 = 0u - (86420u + (uint32_t)k * 17777u);
                            itemsMmx[k].fg16 = 140 << 16;
                            itemsSse[k] = itemsMmx[k];
                            itemsSse[k].cDst = cSse + offs[k];
                            itemsSse[k].zDst = zSse + offs[k];
                        }
                        igfxgl_spans_flat_z2_mmx(&cfg, itemsMmx, 5);
                        igfxgl_spans_flat_z2_sse2(&cfg, itemsSse, 5);
                        assert(memcmp(cMmx, cSse, sizeof(cMmx)) == 0);
                        assert(memcmp(zMmx, zSse, sizeof(zMmx)) == 0);
                    }
                }
            }
            free(mort);
        }
    }

    /* 2. Positional light WITHOUT fog (needEyeZ fix) on state_tris (with long subpx cull runs) + 4-vert SIMD mat_quads */
    {
        enum { W = 96, H = 96, NPOS = 32, NTRIS = 24, NQUADS = 8 };
        IGFXGL_PIPELINE p;
        IGFXGL_FB fbSc, fbSse;
        IGFXGL_TRI_POS uPos[NPOS];
        IGFXGL_XFORM_POS xpSc[NPOS], xpSse[NPOS];
        IGFXGL_XFORM_BOX xbSc[NPOS], xbSse[NPOS];
        IGFXGL_DL_STATE_TRI tris[NTRIS];
        IGFXGL_STATE_TRI_IDX8 triIdx8[NTRIS];
        IGFXGL_DL_MAT_QUAD quads[NQUADS];
        IGFXGL_RESOLVED_TRI_STATE resStates[1];
        IGFXGL_MATERIAL baseMat;
        IGFXGL_PRIM prSc[64], prSse[64];
        uint32_t bnSc[64], bnSse[64], stMap[1] = { 0u }, i;
        IGFXGL_QUAD_SLICE_OUT oSc, oSse;

        igfxgl_pipeline_init(&p);
        init_fb(&fbSc, W, H); init_fb(&fbSse, W, H);
        fbSse.useMmx = 1; fbSse.useSse2 = 1;
        p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
        p.lightingEnable = 1;
        p.fogEnable = 0; /* critical: fog OFF while positional light ON! */
        p.depthTest = 1; p.depthMask = 1; p.depthFunc = IGFXGL_LESS;
        p.mvStack[0][14] = -1.6f; p.mvpDirty = 1;
        p.lights[0].enabled = 1;
        p.lights[0].position[0] = 0.4f; p.lights[0].position[1] = 0.6f;
        p.lights[0].position[2] = -0.3f; p.lights[0].position[3] = 1.0f;
        p.lights[0].diffuse[0] = 0.85f; p.lights[0].diffuse[1] = 0.75f; p.lights[0].diffuse[2] = 0.65f;
        p.lights[0].specular[0] = 0.5f; p.lights[0].specular[1] = 0.5f; p.lights[0].specular[2] = 0.5f;
        p.matFront.specular[0] = 0.4f; p.matFront.specular[1] = 0.4f; p.matFront.specular[2] = 0.4f;
        p.matFront.shininess = 16.0f;
        p.lightsDirty = 1; p.lightGeomDirty = 1; p.stateDirty = 1;
        igfxgl_pipeline_prepare_submit(&p, &fbSse);
        baseMat = p.matFront;
        resStates[0].stIdx = igfxgl_pipeline_ensure_state(&p);
        resStates[0].isFlat = 0u; resStates[0].cullFace = 0u; resStates[0].doTex0 = 0u; resStates[0].isBlend = 0u;
        stMap[0] = resStates[0].stIdx;

        for (i = 0u; i < NPOS; i++) {
            uPos[i].x = -0.7f + (float)(i % 8u) * 0.2f;
            uPos[i].y = -0.7f + (float)(i >> 3) * 0.4f;
            uPos[i].z = -0.3f + (float)(i % 3u) * 0.25f;
        }
        /* Sub-pixel cluster in slots 28..30 */
        uPos[28].x = 0.0010f; uPos[28].y = 0.0010f; uPos[28].z = 0.0f;
        uPos[29].x = 0.0015f; uPos[29].y = 0.0011f; uPos[29].z = 0.0f;
        uPos[30].x = 0.0012f; uPos[30].y = 0.0016f; uPos[30].z = 0.0f;

        igfxgl_xform_tri_pos_range(&p, &fbSc, uPos, 0u, NPOS, 1, xpSc, xbSc);
        igfxgl_xform_tri_pos_range_sse2(&p, &fbSse, uPos, 0u, NPOS, 1, xpSse, xbSse);
        assert(gl_fabsf(xpSc[0].eyeZ - xpSse[0].eyeZ) < 1e-5f && xpSse[0].eyeZ != 0.0f);

        memset(tris, 0, sizeof(tris));
        memset(triIdx8, 0, sizeof(triIdx8));
        for (i = 0u; i < NTRIS; i++) {
            uint32_t a, b, c, k;
            if ((i % 4u) != 3u) { a = 28u; b = 29u; c = 30u; } /* long runs of subpx-culled tris */
            else { uint32_t g = (i / 4u); a = g; b = g + 1u; c = g + 8u; }
            tris[i].posIdx[0] = a; tris[i].posIdx[1] = b; tris[i].posIdx[2] = c;
            triIdx8[i].posIdx[0] = (uint16_t)a; triIdx8[i].posIdx[1] = (uint16_t)b; triIdx8[i].posIdx[2] = (uint16_t)c;
            for (k = 0u; k < 3u; k++) {
                uint32_t pi = tris[i].posIdx[k];
                tris[i].v[k].x = uPos[pi].x; tris[i].v[k].y = uPos[pi].y; tris[i].v[k].z = uPos[pi].z;
                tris[i].v[k].nx = 0.1f * (float)k; tris[i].v[k].ny = 0.2f; tris[i].v[k].nz = 0.95f;
                tris[i].v[k].color = 0xFFFFFFFFu;
            }
        }
        memset(&oSc, 0, sizeof(oSc)); oSc.prims = prSc; oSc.bounds = bnSc; oSc.cap = 64u; oSc.minY = 32767;
        igfxgl_submit_state_tris_range(&p, &fbSc, resStates, &baseMat, NULL, tris, NULL, triIdx8, xpSc, xbSc, 0u, NTRIS, 1, &oSc);
        memset(&oSse, 0, sizeof(oSse)); oSse.prims = prSse; oSse.bounds = bnSse; oSse.cap = 64u; oSse.minY = 32767;
        igfxgl_submit_state_tris_range_sse2(&p, &fbSse, resStates, &baseMat, NULL, tris, NULL, triIdx8, xpSse, xbSse, 0u, NTRIS, 1, &oSse);
        assert(oSc.subpxCulled == 18u && oSse.subpxCulled == 18u);
        assert(oSc.count == 6u && oSse.count == 6u);
        for (i = 0u; i < oSc.count; i++) {
            int k;
            for (k = 0; k < 3; k++) {
                uint32_t c0 = oSc.prims[i].v[k].color, c1 = oSse.prims[i].v[k].color;
                assert(abs((int)((c0 >> 16) & 255u) - (int)((c1 >> 16) & 255u)) <= 2);
                assert(abs((int)((c0 >>  8) & 255u) - (int)((c1 >>  8) & 255u)) <= 2);
                assert(abs((int)( c0        & 255u) - (int)( c1        & 255u)) <= 2);
            }
        }

        memset(quads, 0, sizeof(quads));
        for (i = 0u; i < NQUADS; i++) {
            float bx = -0.6f + (float)(i % 4u) * 0.32f;
            float by = -0.5f + (float)(i >> 2) * 0.55f;
            quads[i].v[0].x = bx;         quads[i].v[0].y = by;         quads[i].v[0].z = -0.1f; quads[i].v[0].nz = 1.0f;
            quads[i].v[1].x = bx + 0.25f; quads[i].v[1].y = by;         quads[i].v[1].z =  0.1f; quads[i].v[1].nx = 0.3f; quads[i].v[1].nz = 0.95f;
            quads[i].v[2].x = bx + 0.25f; quads[i].v[2].y = by + 0.35f; quads[i].v[2].z =  0.2f; quads[i].v[2].ny = 0.3f; quads[i].v[2].nz = 0.95f;
            quads[i].v[3].x = bx;         quads[i].v[3].y = by + 0.35f; quads[i].v[3].z =  0.0f; quads[i].v[3].nz = 1.0f;
        }
        memset(&oSc, 0, sizeof(oSc)); oSc.prims = prSc; oSc.bounds = bnSc; oSc.cap = 64u; oSc.minY = 32767;
        igfxgl_submit_mat_quads_range(&p, &fbSc, stMap, &baseMat, NULL, quads, 0u, NQUADS, 1, &oSc);
        memset(&oSse, 0, sizeof(oSse)); oSse.prims = prSse; oSse.bounds = bnSse; oSse.cap = 64u; oSse.minY = 32767;
        igfxgl_submit_mat_quads_range_sse2(&p, &fbSse, stMap, &baseMat, NULL, quads, 0u, NQUADS, 1, &oSse);
        assert(oSc.count == NQUADS * 2u && oSse.count == NQUADS * 2u);
        for (i = 0u; i < oSc.count; i++) {
            int k;
            for (k = 0; k < 3; k++) {
                uint32_t c0 = oSc.prims[i].v[k].color, c1 = oSse.prims[i].v[k].color;
                assert(abs((int)((c0 >> 16) & 255u) - (int)((c1 >> 16) & 255u)) <= 2);
                assert(abs((int)((c0 >>  8) & 255u) - (int)((c1 >>  8) & 255u)) <= 2);
                assert(abs((int)( c0        & 255u) - (int)( c1        & 255u)) <= 2);
            }
        }
        free_fb(&fbSc); free_fb(&fbSse);
        igfxgl_pipeline_free(&p);
    }

    /* 3. Pre-packed 4-byte lineDirectPairs + igfxgl_bin_indexed_lines_range_sse2 vs scalar */
    {
        enum { W = 128, H = 128, stripH = 32, numStrips = 4, NL = 48, NV = 96 };
        IGFXGL_PIPELINE pSc, pSse;
        IGFXGL_FB fbSc, fbSse;
        IGFXGL_LINE_VERT lv[NV];
        uint32_t idx[NL * 2u], pairs[NL], i, fastSc = 0u, fastSse = 0u, stSc[3], stSse[3];
        int32_t s;

        igfxgl_pipeline_init(&pSc); igfxgl_pipeline_init(&pSse);
        pSc.vpX = 0; pSc.vpY = 0; pSc.vpW = W; pSc.vpH = H; pSc.clearDepth = 1.0f;
        pSse.vpX = 0; pSse.vpY = 0; pSse.vpW = W; pSse.vpH = H; pSse.clearDepth = 1.0f;
        init_fb(&fbSc, W, H); init_fb(&fbSse, W, H);
        for (i = 0u; i < NL; i++) {
            float sx0 = 1.1f + (float)((i * 13u) % 124u);
            float sy0 = 1.2f + (float)((i * 19u) % 124u);
            float dxPx = (i % 4u == 0u) ? 0.1f : ((i % 4u == 1u) ? 1.0f : 35.4f);
            float dyPx = (i % 4u == 0u) ? 0.2f : ((i % 4u == 1u) ? -0.8f : -47.2f);
            if (sx0 + dxPx > 126.5f) dxPx = -dxPx;
            if (sy0 + dyPx > 126.5f || sy0 + dyPx < 0.8f) dyPx = -dyPx * 0.35f;
            lv[i * 2u].x = (sx0 / 64.0f) - 1.0f;
            lv[i * 2u].y = 1.0f - (sy0 / 64.0f);
            lv[i * 2u].z = -0.6f + (float)(i % 11u) * 0.1f;
            lv[i * 2u].color = 0xFF000000u | ((i * 53u & 255u) << 16) | ((i * 97u & 255u) << 8) | (i * 31u & 255u);
            lv[i * 2u + 1u].x = (i == 7u) ? -1.4f : (((sx0 + dxPx) / 64.0f) - 1.0f);
            lv[i * 2u + 1u].y = 1.0f - ((sy0 + dyPx) / 64.0f);
            lv[i * 2u + 1u].z = lv[i * 2u].z + 0.04f;
            lv[i * 2u + 1u].color = 0xFF000000u | (((240u - i * 17u) & 255u) << 16) | ((i * 61u & 255u) << 8) | 0x99u;
            idx[i * 2u] = i * 2u; idx[i * 2u + 1u] = i * 2u + 1u;
            pairs[i] = idx[i * 2u] | (idx[i * 2u + 1u] << 15);
        }

        pSc.depthTest = 1; pSc.depthMask = 1; pSc.depthFunc = IGFXGL_LESS; pSc.shadeModel = IGFXGL_SMOOTH; pSc.stateDirty = 1;
        pSse.depthTest = 1; pSse.depthMask = 1; pSse.depthFunc = IGFXGL_LESS; pSse.shadeModel = IGFXGL_SMOOTH; pSse.stateDirty = 1;
        igfxgl_pipeline_prepare_submit(&pSc, &fbSc); igfxgl_pipeline_fill_state(&pSc, &pSc.fastLineState);
        igfxgl_pipeline_prepare_submit(&pSse, &fbSse); igfxgl_pipeline_fill_state(&pSse, &pSse.fastLineState);
        assert(igfxgl_pipeline_ensure_xform_verts(&pSc, NV) && igfxgl_pipeline_ensure_xform_verts(&pSse, NV));
        igfxgl_xform_line_verts_range_sse2(&pSc, &fbSc, &pSc.fastLineState, lv, 0u, NV, pSc.xformVerts);
        memcpy(pSse.xformVerts, pSc.xformVerts, (size_t)NV * sizeof(IGFXGL_XFORM_V));
        igfxgl_pipeline_clear_fb(&pSc, &fbSc, 0x4100u);
        igfxgl_pipeline_clear_fb(&pSse, &fbSse, 0x4100u);

        pSc.lineDirectNumSlices = 1; pSc.lineDirectNumStrips = numStrips; pSc.lineDirectYStart = 0; pSc.lineDirectStripH = stripH;
        pSc.lineDirectIdx = idx; pSc.lineDirectPairs = NULL;
        igfxgl_bin_indexed_lines_range(&pSc, &fbSc, &pSc.fastLineState, lv, pSc.xformVerts, idx, 0u, NL, 0, H, stripH, numStrips, &pSc.lineSliceBins[0], &fastSc, stSc);

        pSse.lineDirectNumSlices = 1; pSse.lineDirectNumStrips = numStrips; pSse.lineDirectYStart = 0; pSse.lineDirectStripH = stripH;
        pSse.lineDirectIdx = idx; pSse.lineDirectPairs = pairs;
        igfxgl_bin_indexed_lines_range_sse2(&pSse, &fbSse, &pSse.fastLineState, lv, pSse.xformVerts, idx, 0u, NL, 0, H, stripH, numStrips, &pSse.lineSliceBins[0], &fastSse, stSse);

        assert(fastSc == fastSse && stSc[0] == stSse[0] && stSc[1] == stSse[1] && stSc[2] == stSse[2]);
        for (s = 0; s < numStrips; s++) {
            igfxgl_raster_indexed_lines_bin(&pSc, &fbSc, s, s * stripH, (s + 1) * stripH);
            igfxgl_raster_indexed_lines_bin_sse2(&pSse, &fbSse, s, s * stripH, (s + 1) * stripH);
        }
        assert(memcmp(fbSc.color, fbSse.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
        assert(memcmp(fbSc.depth, fbSse.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);

        free_fb(&fbSc); free_fb(&fbSse);
        igfxgl_pipeline_free(&pSc); igfxgl_pipeline_free(&pSse);
    }
}

#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
static void test_round29_cluster_cull_dot_tag_and_skip_prof(void)
{
    if (!igfxgl_detect_sse2()) return;
    igfxgl_set_nt4_sse2_enabled(1);
    igfxgl_sse2_init_mxcsr();

    /* 1. 32-triangle sub-cluster culling + 2-wide sse2_skip_subpx_idx8 (even/odd hits + tail) */
    {
        enum { W = 128, H = 128, NTRIS = 99, NPOS = 64, NCLUST = 4 };
        IGFXGL_PIPELINE p;
        IGFXGL_FB fb;
        IGFXGL_TRI_POS uPos[NPOS];
        IGFXGL_XFORM_POS xp[NPOS];
        IGFXGL_XFORM_BOX xb[NPOS];
        IGFXGL_DL_STATE_TRI tris[NTRIS];
        IGFXGL_STATE_TRI_IDX8 triIdx8[NTRIS];
        IGFXGL_TRI_CLUSTER clusters[NCLUST];
        IGFXGL_RESOLVED_TRI_STATE resStates[1];
        IGFXGL_MATERIAL baseMat;
        IGFXGL_PRIM prCl[32], prNoCl[32], prSc[32];
        uint32_t bnCl[32], bnNoCl[32], bnSc[32], i, ci;
        IGFXGL_QUAD_SLICE_OUT oCl, oNoCl, oSc;

        igfxgl_pipeline_init(&p);
        p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
        p.lightingEnable = 1;
        p.lights[0].enabled = 1;
        p.lights[0].position[0] = 0.2f; p.lights[0].position[1] = 0.3f;
        p.lights[0].position[2] = 1.0f; p.lights[0].position[3] = 0.0f;
        p.lights[0].diffuse[0] = 0.8f; p.lights[0].diffuse[1] = 0.7f;
        p.lights[0].diffuse[2] = 0.6f; p.lights[0].diffuse[3] = 1.0f;
        baseMat = p.matFront;
        init_fb(&fb, W, H);
        p.lightsDirty = 1; p.lightGeomDirty = 1; p.stateDirty = 1;
        igfxgl_pipeline_prepare_submit(&p, &fb);

        /* Verify igfxgl_test_aabb_frustum_screen allowSubpx behavior */
        {
            /* NDC (10.7/64 - 1, 1 - 20.7/64) .. (10.9/64 - 1, 1 - 20.9/64) -> sx in [10.7, 10.9], sy in [20.7, 20.9] */
            float subMin[3] = { (10.7f / 64.0f) - 1.0f, 1.0f - (20.9f / 64.0f), -0.2f };
            float subMax[3] = { (10.9f / 64.0f) - 1.0f, 1.0f - (20.7f / 64.0f),  0.2f };
            float outMin[3] = { -2.5f, -0.5f, -0.2f };
            float outMax[3] = { -1.5f,  0.5f,  0.2f };
            float visMin[3] = { -0.2f, -0.2f, -0.2f };
            float visMax[3] = {  0.2f,  0.2f,  0.2f };
            assert(igfxgl_test_aabb_frustum_screen(&p, &fb, outMin, outMax, 1) == -1);
            assert(igfxgl_test_aabb_frustum_screen(&p, &fb, subMin, subMax, 1) == -2);
            assert(igfxgl_test_aabb_frustum_screen(&p, &fb, subMin, subMax, 0) == 1);
            assert(igfxgl_test_aabb_frustum_screen(&p, &fb, visMin, visMax, 1) == 1);
        }

        /* Positions:
         * 0..2: frustum-out (x < -1.5)
         * 3..5: sub-pixel (sx in [10.70, 10.88], sy in [20.70, 20.88])
         * 6..8: visible CCW triangle #1
         * 9..11: visible CCW triangle #2
         * 12..14: partially clipped CCW triangle (straddles left clip plane x=-1) */
        memset(uPos, 0, sizeof(uPos));
        uPos[0].x = -2.2f; uPos[0].y = -0.2f; uPos[0].z = 0.0f;
        uPos[1].x = -1.8f; uPos[1].y = -0.2f; uPos[1].z = 0.0f;
        uPos[2].x = -2.0f; uPos[2].y =  0.2f; uPos[2].z = 0.0f;

        uPos[3].x = (10.70f / 64.0f) - 1.0f; uPos[3].y = 1.0f - (20.88f / 64.0f); uPos[3].z = 0.0f;
        uPos[4].x = (10.88f / 64.0f) - 1.0f; uPos[4].y = 1.0f - (20.88f / 64.0f); uPos[4].z = 0.0f;
        uPos[5].x = (10.75f / 64.0f) - 1.0f; uPos[5].y = 1.0f - (20.60f / 64.0f); uPos[5].z = 0.0f;

        uPos[6].x = -0.3f; uPos[6].y = -0.3f; uPos[6].z = 0.1f;
        uPos[7].x =  0.1f; uPos[7].y = -0.3f; uPos[7].z = 0.1f;
        uPos[8].x = -0.1f; uPos[8].y =  0.2f; uPos[8].z = 0.1f;

        uPos[9].x  = 0.2f; uPos[9].y  = -0.1f; uPos[9].z  = -0.1f;
        uPos[10].x = 0.6f; uPos[10].y = -0.1f; uPos[10].z = -0.1f;
        uPos[11].x = 0.4f; uPos[11].y =  0.4f; uPos[11].z = -0.1f;

        uPos[12].x = -1.25f; uPos[12].y = -0.2f; uPos[12].z = 0.0f;
        uPos[13].x = -0.75f; uPos[13].y = -0.2f; uPos[13].z = 0.0f;
        uPos[14].x = -0.85f; uPos[14].y =  0.3f; uPos[14].z = 0.0f;

        resStates[0].stIdx = igfxgl_pipeline_ensure_state(&p);
        resStates[0].isFlat = 0u; resStates[0].cullFace = 1u;
        resStates[0].doTex0 = 0u; resStates[0].isBlend = 0u;

        memset(tris, 0, sizeof(tris));
        memset(triIdx8, 0, sizeof(triIdx8));
        for (i = 0u; i < NTRIS; i++) {
            uint32_t base = 3u, k;
            if (i < 32u) base = 0u;                        /* Cluster 0: all 32 frustum-out */
            else if (i < 64u) base = 3u;                   /* Cluster 1: all 32 sub-pixel */
            else if (i == 71u || i == 95u) base = 6u;      /* Cluster 2: odd index hits */
            else if (i == 72u || i == 98u) base = 9u;      /* Cluster 2/3: even & tail hits */
            else if (i == 97u) base = 12u;                 /* Cluster 3 (3-tri tail): clipped hit */
            tris[i].posIdx[0] = base; tris[i].posIdx[1] = base + 1u; tris[i].posIdx[2] = base + 2u;
            triIdx8[i].posIdx[0] = (uint16_t)base;
            triIdx8[i].posIdx[1] = (uint16_t)(base + 1u);
            triIdx8[i].posIdx[2] = (uint16_t)(base + 2u);
            for (k = 0u; k < 3u; k++) {
                uint32_t pi = tris[i].posIdx[k];
                tris[i].v[k].x = uPos[pi].x; tris[i].v[k].y = uPos[pi].y; tris[i].v[k].z = uPos[pi].z;
                tris[i].v[k].nz = 1.0f; tris[i].v[k].color = 0xFFFFFFFFu;
            }
        }
        for (ci = 0u; ci < NCLUST; ci++) {
            uint32_t t0 = ci << IGFXGL_TRI_CLUSTER_SHIFT;
            uint32_t t1 = t0 + IGFXGL_TRI_CLUSTER_SIZE;
            uint32_t tk;
            if (t1 > NTRIS) t1 = NTRIS;
            clusters[ci].bmin[0] = clusters[ci].bmax[0] = tris[t0].v[0].x;
            clusters[ci].bmin[1] = clusters[ci].bmax[1] = tris[t0].v[0].y;
            clusters[ci].bmin[2] = clusters[ci].bmax[2] = tris[t0].v[0].z;
            for (tk = t0; tk < t1; tk++) {
                int vk;
                for (vk = 0; vk < 3; vk++) {
                    float px = tris[tk].v[vk].x, py = tris[tk].v[vk].y, pz = tris[tk].v[vk].z;
                    if (px < clusters[ci].bmin[0]) clusters[ci].bmin[0] = px;
                    if (px > clusters[ci].bmax[0]) clusters[ci].bmax[0] = px;
                    if (py < clusters[ci].bmin[1]) clusters[ci].bmin[1] = py;
                    if (py > clusters[ci].bmax[1]) clusters[ci].bmax[1] = py;
                    if (pz < clusters[ci].bmin[2]) clusters[ci].bmin[2] = pz;
                    if (pz > clusters[ci].bmax[2]) clusters[ci].bmax[2] = pz;
                }
            }
        }

        igfxgl_xform_tri_pos_range_sse2(&p, &fb, uPos, 0u, 15u, 0, xp, xb);

        p.stateTriClusters = NULL; p.stateTriClusterCount = 0u;
        memset(&oNoCl, 0, sizeof(oNoCl)); oNoCl.prims = prNoCl; oNoCl.bounds = bnNoCl; oNoCl.cap = 32u; oNoCl.minY = 32767;
        igfxgl_submit_state_tris_range_sse2(&p, &fb, resStates, &baseMat, NULL, tris, NULL, triIdx8, xp, xb, 0u, NTRIS, 0, &oNoCl);

        p.stateTriClusters = clusters; p.stateTriClusterCount = NCLUST;
        memset(&oCl, 0, sizeof(oCl)); oCl.prims = prCl; oCl.bounds = bnCl; oCl.cap = 32u; oCl.minY = 32767;
        igfxgl_submit_state_tris_range_sse2(&p, &fb, resStates, &baseMat, NULL, tris, NULL, triIdx8, xp, xb, 0u, NTRIS, 0, &oCl);

        memset(&oSc, 0, sizeof(oSc)); oSc.prims = prSc; oSc.bounds = bnSc; oSc.cap = 32u; oSc.minY = 32767;
        igfxgl_submit_state_tris_range(&p, &fb, resStates, &baseMat, NULL, tris, NULL, triIdx8, xp, xb, 0u, NTRIS, 0, &oSc);

        assert(oCl.culled == 32u && oNoCl.culled == 32u && oSc.culled == 32u);
        assert(oCl.subpxCulled == 62u && oNoCl.subpxCulled == 62u && oSc.subpxCulled == 62u);
        assert(oCl.count == oNoCl.count && oCl.count == oSc.count && oCl.count >= 5u);
        for (i = 0u; i < oCl.count; i++) {
            assert(oCl.bounds[i] == oNoCl.bounds[i]);
            assert(oCl.prims[i].v[0].color == oNoCl.prims[i].v[0].color);
        }

        free_fb(&fb);
        igfxgl_pipeline_free(&p);
    }

    /* 2. 1-bit IGFXGL_LBIN_DOT fast-dot tag (same-color, diff-color, Z-occluded, and no-Z) */
    {
        enum { W = 64, H = 64, stripH = 32, numStrips = 2, NL = 32, NV = 64 };
        IGFXGL_PIPELINE pSc, pSse;
        IGFXGL_FB fbSc, fbSse;
        IGFXGL_LINE_VERT lv[NV];
        uint32_t idx[NL * 2u], pairs[NL], i, fastSc = 0u, fastSse = 0u, stSc[3], stSse[3];
        int zPass, sawDotTag = 0;

        for (zPass = 0; zPass < 2; zPass++) {
            int32_t s;
            igfxgl_pipeline_init(&pSc); igfxgl_pipeline_init(&pSse);
            pSc.vpX = 0; pSc.vpY = 0; pSc.vpW = W; pSc.vpH = H; pSc.clearDepth = 1.0f;
            pSse.vpX = 0; pSse.vpY = 0; pSse.vpW = W; pSse.vpH = H; pSse.clearDepth = 1.0f;
            init_fb(&fbSc, W, H); init_fb(&fbSse, W, H);

            for (i = 0u; i < NL; i++) {
                float sx0 = 4.0f + (float)((i >> 1) * 3u);
                float sy0 = 5.0f + (float)((i * 7u) % 54u);
                /* Alternate 0-step dots (same & different colors, front & occluded Z) and 1..10px lines */
                float dx = (i < 24u) ? 0.05f : 9.3f;
                float dy = (i < 24u) ? -0.04f : 6.2f;
                uint32_t c0 = 0xFF102030u + i * 0x050709u;
                uint32_t c1 = ((i & 1u) == 0u) ? c0 : (0xFFE08020u - i * 0x030201u);
                float z0 = ((i & 2u) == 0u) ? -0.5f : 0.4f; /* i+2 at same pixel tests Z occlusion! */
                if ((i % 4u) == 2u) { sx0 = 4.0f + (float)(((i - 2u) >> 1) * 3u); sy0 = 5.0f + (float)(((i - 2u) * 7u) % 54u); }
                lv[i * 2u].x = (sx0 / 32.0f) - 1.0f;
                lv[i * 2u].y = 1.0f - (sy0 / 32.0f);
                lv[i * 2u].z = z0;
                lv[i * 2u].color = c0;
                lv[i * 2u + 1u].x = ((sx0 + dx) / 32.0f) - 1.0f;
                lv[i * 2u + 1u].y = 1.0f - ((sy0 + dy) / 32.0f);
                lv[i * 2u + 1u].z = z0 + 0.01f;
                lv[i * 2u + 1u].color = c1;
                idx[i * 2u] = i * 2u; idx[i * 2u + 1u] = i * 2u + 1u;
                pairs[i] = idx[i * 2u] | (idx[i * 2u + 1u] << 15);
            }

            pSc.depthTest = zPass; pSc.depthMask = zPass; pSc.depthFunc = IGFXGL_LESS; pSc.shadeModel = IGFXGL_SMOOTH; pSc.stateDirty = 1;
            pSse.depthTest = zPass; pSse.depthMask = zPass; pSse.depthFunc = IGFXGL_LESS; pSse.shadeModel = IGFXGL_SMOOTH; pSse.stateDirty = 1;
            igfxgl_pipeline_prepare_submit(&pSc, &fbSc); igfxgl_pipeline_fill_state(&pSc, &pSc.fastLineState);
            igfxgl_pipeline_prepare_submit(&pSse, &fbSse); igfxgl_pipeline_fill_state(&pSse, &pSse.fastLineState);
            assert(igfxgl_pipeline_ensure_xform_verts(&pSc, NV) && igfxgl_pipeline_ensure_xform_verts(&pSse, NV));
            igfxgl_xform_line_verts_range_sse2(&pSc, &fbSc, &pSc.fastLineState, lv, 0u, NV, pSc.xformVerts);
            memcpy(pSse.xformVerts, pSc.xformVerts, (size_t)NV * sizeof(IGFXGL_XFORM_V));
            igfxgl_pipeline_clear_fb(&pSc, &fbSc, 0x4100u);
            igfxgl_pipeline_clear_fb(&pSse, &fbSse, 0x4100u);

            pSc.lineDirectNumSlices = 1; pSc.lineDirectNumStrips = numStrips; pSc.lineDirectYStart = 0; pSc.lineDirectStripH = stripH;
            pSc.lineDirectIdx = idx; pSc.lineDirectPairs = NULL;
            igfxgl_bin_indexed_lines_range(&pSc, &fbSc, &pSc.fastLineState, lv, pSc.xformVerts, idx, 0u, NL, 0, H, stripH, numStrips, &pSc.lineSliceBins[0], &fastSc, stSc);

            pSse.lineDirectNumSlices = 1; pSse.lineDirectNumStrips = numStrips; pSse.lineDirectYStart = 0; pSse.lineDirectStripH = stripH;
            pSse.lineDirectIdx = idx; pSse.lineDirectPairs = pairs;
            igfxgl_bin_indexed_lines_range_sse2(&pSse, &fbSse, &pSse.fastLineState, lv, pSse.xformVerts, idx, 0u, NL, 0, H, stripH, numStrips, &pSse.lineSliceBins[0], &fastSse, stSse);

            for (s = 0; s < numStrips; s++) {
                uint32_t bi;
                for (bi = 0u; bi < pSse.lineSliceBins[0].count[s]; bi++) {
                    if ((pSse.lineSliceBins[0].idx[s][bi] & IGFXGL_LBIN_TAG_MASK) == IGFXGL_LBIN_DOT) {
                        sawDotTag = 1;
                    }
                }
                igfxgl_raster_indexed_lines_bin(&pSc, &fbSc, s, s * stripH, (s + 1) * stripH);
                igfxgl_raster_indexed_lines_bin_sse2(&pSse, &fbSse, s, s * stripH, (s + 1) * stripH);
            }
            assert(memcmp(fbSc.color, fbSse.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fbSc.depth, fbSse.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);

            free_fb(&fbSc); free_fb(&fbSse);
            igfxgl_pipeline_free(&pSc); igfxgl_pipeline_free(&pSse);
        }
        assert(sawDotTag == 1);
    }

    /* 3. fb.skipProf = 1u bit-exactness & zero-TSC/sampling verification */
    {
        enum { W = 64, H = 64 };
        IGFXGL_PIPELINE pA, pB;
        IGFXGL_FB fbA, fbB;
        IGFXGL_VERT tri[3];
        igfxgl_pipeline_init(&pA); igfxgl_pipeline_init(&pB);
        pA.vpX = 0; pA.vpY = 0; pA.vpW = W; pA.vpH = H;
        pB.vpX = 0; pB.vpY = 0; pB.vpW = W; pB.vpH = H;
        init_fb(&fbA, W, H); init_fb(&fbB, W, H);
        fbA.skipProf = 0u;
        fbB.skipProf = 1u;
        igfxgl_pipeline_clear_fb(&pA, &fbA, 0x4100u);
        igfxgl_pipeline_clear_fb(&pB, &fbB, 0x4100u);
        tri[0] = mk_v(-0.7f, -0.7f, 0.1f, 0.9f, 0.2f, 0.3f, 1.0f, 0.0f, 0.0f);
        tri[1] = mk_v( 0.8f, -0.6f, 0.2f, 0.2f, 0.8f, 0.4f, 1.0f, 1.0f, 0.0f);
        tri[2] = mk_v( 0.0f,  0.8f, 0.3f, 0.3f, 0.4f, 0.9f, 1.0f, 0.5f, 1.0f);
        igfxgl_pipeline_submit_prim(&pA, &fbA, IGFXGL_TRIANGLES, tri, 3u);
        igfxgl_pipeline_submit_prim(&pB, &fbB, IGFXGL_TRIANGLES, tri, 3u);
        assert(igfxgl_pipeline_ensure_pre_tris(&pA, pA.primCount));
        assert(igfxgl_pipeline_ensure_pre_tris(&pB, pB.primCount));
        igfxgl_pre_setup_tris_range_sse2(&pA, &fbA, 0u, pA.primCount); pA.preTrisValid = 1;
        igfxgl_pre_setup_tris_range_sse2(&pB, &fbB, 0u, pB.primCount); pB.preTrisValid = 1;
        igfxgl_raster_batch(&pA, &fbA, 2);
        igfxgl_raster_batch(&pB, &fbB, 2);
        assert(memcmp(fbA.color, fbB.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
        assert(memcmp(fbA.depth, fbB.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
        assert(fbB.stripUntexTsc[0] == 0u && fbB.stripBinWorkTsc[0] == 0u && fbB.stripSampZTot[0] == 0u);
        free_fb(&fbA); free_fb(&fbB);
        igfxgl_pipeline_free(&pA); igfxgl_pipeline_free(&pB);
    }
}

static void test_round30_sse41_avx2_and_deferred_lines(void)
{
    if (!igfxgl_detect_sse2()) return;
    igfxgl_set_nt4_sse2_enabled(1);
    igfxgl_sse2_init_mxcsr();

    /* 1. Frame-wide deferred multi-command indexed-line tile batching vs single-batch immediate */
    {
        enum { W = 128, H = 96, stripH = 32, numStrips = 3, NCMD = 3, NL_CMD = 24, NV_CMD = 48 };
        IGFXGL_PIPELINE pImm, pDefSc, pDefSse2, pDefSse41;
        IGFXGL_FB fbImm, fbDefSc, fbDefSse2, fbDefSse41;
        IGFXGL_LINE_VERT lv[NCMD * NV_CMD];
        uint32_t idx[NCMD][NL_CMD * 2u], pairs[NCMD][NL_CMD];
        uint32_t allIdx[NCMD * NL_CMD * 2u];
        uint32_t ci, i, fastCnt = 0u, st3[3];
        int zPass;

        for (zPass = 0; zPass < 2; zPass++) {
            int32_t s;
            igfxgl_pipeline_init(&pImm);
            igfxgl_pipeline_init(&pDefSc);
            igfxgl_pipeline_init(&pDefSse2);
            igfxgl_pipeline_init(&pDefSse41);
            pImm.vpX = pDefSc.vpX = pDefSse2.vpX = pDefSse41.vpX = 0;
            pImm.vpY = pDefSc.vpY = pDefSse2.vpY = pDefSse41.vpY = 0;
            pImm.vpW = pDefSc.vpW = pDefSse2.vpW = pDefSse41.vpW = W;
            pImm.vpH = pDefSc.vpH = pDefSse2.vpH = pDefSse41.vpH = H;
            pImm.depthTest = pDefSc.depthTest = pDefSse2.depthTest = pDefSse41.depthTest = zPass;
            pImm.depthMask = pDefSc.depthMask = pDefSse2.depthMask = pDefSse41.depthMask = zPass;
            pImm.depthFunc = pDefSc.depthFunc = pDefSse2.depthFunc = pDefSse41.depthFunc = IGFXGL_LESS;
            pImm.shadeModel = pDefSc.shadeModel = pDefSse2.shadeModel = pDefSse41.shadeModel = IGFXGL_SMOOTH;
            pImm.stateDirty = pDefSc.stateDirty = pDefSse2.stateDirty = pDefSse41.stateDirty = 1;

            init_fb(&fbImm, W, H);
            init_fb(&fbDefSc, W, H);
            init_fb(&fbDefSse2, W, H);
            init_fb(&fbDefSse41, W, H);
            igfxgl_pipeline_clear_fb(&pImm, &fbImm, 0x4100u);
            igfxgl_pipeline_clear_fb(&pDefSc, &fbDefSc, 0x4100u);
            igfxgl_pipeline_clear_fb(&pDefSse2, &fbDefSse2, 0x4100u);
            igfxgl_pipeline_clear_fb(&pDefSse41, &fbDefSse41, 0x4100u);

            for (ci = 0u; ci < NCMD; ci++) {
                for (i = 0u; i < NL_CMD; i++) {
                    uint32_t g = ci * NL_CMD + i;
                    float sx0 = 3.0f + (float)((g * 11u) % 118u);
                    float sy0 = 4.0f + (float)((g * 17u) % 86u);
                    /* Mix 0-step dots, 1-step segments, exact horizontal (dy==0), diagonal, and frustum-clipped lines */
                    float dxPx = (i % 6u == 0u) ? 0.03f : ((i % 6u == 1u) ? 1.0f : ((i % 6u == 2u) ? 31.0f : -27.4f));
                    float dyPx = (i % 6u == 0u) ? -0.02f : ((i % 6u == 1u) ? 0.7f : ((i % 6u == 2u) ? 0.0f : 38.6f));
                    float zBase = (ci == 1u) ? -0.6f : ((ci == 0u) ? 0.1f : 0.5f); /* command 1 occludes command 2, overwrites command 0! */
                    uint32_t vBase = ci * NV_CMD + i * 2u;
                    if (sx0 + dxPx < 2.0f || sx0 + dxPx > 125.0f) dxPx = -dxPx * 0.5f;
                    if (sy0 + dyPx < 2.0f || sy0 + dyPx > 93.0f) dyPx = -dyPx * 0.4f;
                    lv[vBase].x = (sx0 / 64.0f) - 1.0f;
                    lv[vBase].y = 1.0f - (sy0 / 48.0f);
                    lv[vBase].z = zBase + 0.01f * (float)(i & 3u);
                    lv[vBase].color = 0xFF102030u + g * 0x030507u;
                    lv[vBase + 1u].x = (i == 5u) ? -1.45f : (((sx0 + dxPx) / 64.0f) - 1.0f);
                    lv[vBase + 1u].y = 1.0f - ((sy0 + dyPx) / 48.0f);
                    lv[vBase + 1u].z = lv[vBase].z + 0.02f;
                    lv[vBase + 1u].color = ((i & 1u) == 0u) ? lv[vBase].color : (0xFFE09040u - g * 0x020301u);

                    idx[ci][i * 2u] = i * 2u;
                    idx[ci][i * 2u + 1u] = i * 2u + 1u;
                    pairs[ci][i] = (i * 2u) | ((i * 2u + 1u) << 15);
                    allIdx[(ci * NL_CMD + i) * 2u] = vBase;
                    allIdx[(ci * NL_CMD + i) * 2u + 1u] = vBase + 1u;
                }
            }

            /* Immediate single-batch reference */
            igfxgl_pipeline_prepare_submit(&pImm, &fbImm);
            igfxgl_pipeline_fill_state(&pImm, &pImm.fastLineState);
            assert(igfxgl_pipeline_ensure_xform_verts(&pImm, NCMD * NV_CMD));
            igfxgl_xform_line_verts_range_sse2(&pImm, &fbImm, &pImm.fastLineState, lv, 0u, NCMD * NV_CMD, pImm.xformVerts);
            pImm.lineDirectNumSlices = 1; pImm.lineDirectNumStrips = numStrips;
            pImm.lineDirectYStart = 0; pImm.lineDirectStripH = stripH;
            pImm.lineDirectIdx = allIdx; pImm.lineDirectPairs = NULL;
            igfxgl_bin_indexed_lines_range_sse2(&pImm, &fbImm, &pImm.fastLineState, lv, pImm.xformVerts,
                                                allIdx, 0u, NCMD * NL_CMD, 0, H, stripH, numStrips,
                                                &pImm.lineSliceBins[0], &fastCnt, st3);
            for (s = 0; s < numStrips; s++) {
                igfxgl_raster_indexed_lines_bin_sse2(&pImm, &fbImm, s, s * stripH, (s + 1) * stripH);
            }

            /* Deferred 3-command tiled batch (scalar + SSE2 + SSE4.1) */
            igfxgl_pipeline_prepare_submit(&pDefSse2, &fbDefSse2);
            igfxgl_pipeline_fill_state(&pDefSse2, &pDefSse2.deferLineState);
            assert(igfxgl_pipeline_ensure_xform_verts(&pDefSse2, NCMD * NV_CMD));
            assert(igfxgl_pipeline_ensure_defer_line_cmds(&pDefSse2, NCMD));
            pDefSse2.deferLineClipL = 0; pDefSse2.deferLineClipT = 0;
            pDefSse2.deferLineClipR = W; pDefSse2.deferLineClipB = H;
            pDefSse2.deferLineStripH = stripH; pDefSse2.deferLineNumStrips = numStrips;
            for (s = 0; s < numStrips; s++) {
                pDefSse2.lineSliceBins[0].count[s] = 0u;
                pDefSse2.lineSliceBins[1].count[s] = 0u;
            }
            pDefSse2.lineSliceBins[0].slowCount = 0u;
            pDefSse2.lineSliceBins[1].slowCount = 0u;

            for (ci = 0u; ci < NCMD; ci++) {
                uint32_t vBase = ci * NV_CMD;
                IGFXGL_DEFER_LINE_CMD *cmd = &pDefSse2.deferLineCmds[ci];
                memset(cmd, 0, sizeof(*cmd));
                cmd->vertBase = vBase;
                cmd->dIdx = idx[ci];
                cmd->numSlices = 2u;
                igfxgl_xform_line_verts_range_sse2(&pDefSse2, &fbDefSse2, &pDefSse2.deferLineState,
                                                   lv + vBase, 0u, NV_CMD, pDefSse2.xformVerts + vBase);
                for (s = 0; s < numStrips; s++) {
                    cmd->binStart[0][s] = pDefSse2.lineSliceBins[0].count[s];
                    cmd->binStart[1][s] = pDefSse2.lineSliceBins[1].count[s];
                }
                pDefSse2.lineDirectPairs = pairs[ci];
                igfxgl_bin_indexed_lines_append_sse2(&pDefSse2, &fbDefSse2, &pDefSse2.deferLineState,
                                                     lv + vBase, pDefSse2.xformVerts + vBase, idx[ci],
                                                     0u, NL_CMD / 2u, 0, H, stripH, numStrips,
                                                     &pDefSse2.lineSliceBins[0], &fastCnt, st3);
                igfxgl_bin_indexed_lines_append(&pDefSse2, &fbDefSse2, &pDefSse2.deferLineState,
                                                lv + vBase, pDefSse2.xformVerts + vBase, idx[ci],
                                                NL_CMD / 2u, NL_CMD / 2u, 0, H, stripH, numStrips,
                                                &pDefSse2.lineSliceBins[1], &fastCnt, st3);
                pDefSse2.lineDirectPairs = NULL;
                for (s = 0; s < numStrips; s++) {
                    cmd->binEnd[0][s] = pDefSse2.lineSliceBins[0].count[s];
                    cmd->binEnd[1][s] = pDefSse2.lineSliceBins[1].count[s];
                }
            }
            pDefSse2.deferLineCmdCount = NCMD;

            for (s = 0; s < numStrips; s++) {
                igfxgl_raster_deferred_lines_bin(&pDefSse2, &fbDefSc, s, s * stripH, (s + 1) * stripH);
                igfxgl_raster_deferred_lines_bin_sse2(&pDefSse2, &fbDefSse2, s, s * stripH, (s + 1) * stripH);
                if (igfxgl_detect_sse41()) {
                    igfxgl_raster_deferred_lines_bin_sse41(&pDefSse2, &fbDefSse41, s, s * stripH, (s + 1) * stripH);
                }
            }
            assert(memcmp(fbImm.color, fbDefSc.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fbImm.depth, fbDefSc.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fbImm.color, fbDefSse2.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            assert(memcmp(fbImm.depth, fbDefSse2.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            if (igfxgl_detect_sse41()) {
                assert(memcmp(fbImm.color, fbDefSse41.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                assert(memcmp(fbImm.depth, fbDefSse41.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
            }

            free_fb(&fbImm); free_fb(&fbDefSc); free_fb(&fbDefSse2); free_fb(&fbDefSse41);
            igfxgl_pipeline_free(&pImm); igfxgl_pipeline_free(&pDefSc);
            igfxgl_pipeline_free(&pDefSse2); igfxgl_pipeline_free(&pDefSse41);
        }
    }

    /* 2. SSE4.1 & AVX2 textured triangle leaves (all linear 4..2048, Morton 256..2048, non-square general, zonly, const_opaque, ROW & VROW) bit-exact vs SSE2 */
    if (igfxgl_detect_sse41()) {
        static const uint32_t linDims[11]  = { 4u, 8u, 16u, 32u, 64u, 128u, 256u, 512u, 1024u, 2048u, 128u };
        static const uint32_t linHDims[11] = { 4u, 8u, 16u, 32u, 64u, 128u, 256u, 512u, 1024u, 2048u,  64u };
        static const uint32_t linSh[11]    = { 2u, 3u,  4u,  5u,  6u,   7u,   8u,   9u,   10u,   11u,   7u };
        const int hasAvx2 = igfxgl_detect_avx2();
        int di, useMort, bmIdx, idIdx, vrIdx;

        for (useMort = 0; useMort < 2; useMort++) {
            for (di = 0; di < 11; di++) {
                uint32_t wDim = linDims[di];
                uint32_t hDim = linHDims[di];
                size_t npx = (size_t)wDim * (size_t)hDim;
                uint32_t *tex;
                uint32_t x, y;
                if (useMort && (wDim < 256u && wDim == hDim)) continue;
                tex = (uint32_t *)malloc(npx * sizeof(uint32_t));
                assert(tex != NULL);
                for (y = 0u; y < hDim; y++) {
                    uint32_t my = useMort ? (igfxgl_morton_part1by1(y) << 1) : (y << linSh[di]);
                    for (x = 0u; x < wDim; x++) {
                        uint32_t idxT = useMort ? (my | igfxgl_morton_part1by1(x)) : (my | x);
                        tex[idxT] = 0xFF000000u | (((x * 41u + y * 17u) & 255u) << 16) |
                                    (((x * 13u ^ y * 59u) & 255u) << 8) | (((x * 7u + y * 31u)) & 255u);
                    }
                }
                for (bmIdx = 0; bmIdx < 2; bmIdx++) {
                    uint8_t bm = bmIdx ? 8u : 0u;
                    for (idIdx = 0; idIdx < 2; idIdx++) {
                        for (vrIdx = 0; vrIdx < 2; vrIdx++) {
                            enum { N = 96, NROWS = 7 };
                            static const int offs[NROWS] = { 0, 2, 7, 13, 25, 44, 67 };
                            static const int lens[NROWS] = { 1, 3, 5, 8, 15, 19, 27 };
                            uint32_t cRef[N], zRef[N], c41[N], z41[N], cAvx[N], zAvx[N];
                            uint8_t sh2 = 0u, sh41 = 0u, shAvx = 0u;
                            int zNonNeg = (wDim == hDim) ? 1 : 0;
                            igfxgl_leaf_fn_t fn2, fn41, fnAvx = NULL;
                            IGFXGL_MMX_ASM_ARGS a2, a41, aAvx;
                            IGFXGL_MMX_ASM_ROW r2[NROWS], r41[NROWS], rAvx[NROWS];
                            IGFXGL_MMX_ASM_VROW vr2[NROWS], vr41[NROWS], vrAvx[NROWS];
                            int k;

                            if (vrIdx && idIdx) continue;
                            fn2  = igfxgl_sse2_pick_leaf(bm, useMort, wDim - 1u, hDim - 1u, idIdx, zNonNeg, 0, 0, 0, &sh2);
                            fn41 = igfxgl_sse41_pick_leaf(bm, useMort, wDim - 1u, hDim - 1u, idIdx, zNonNeg, 0, 0, 0, &sh41);
                            assert(fn2 != NULL && fn41 != NULL);
                            if (wDim >= 32u || !zNonNeg || useMort) {
                                assert(sh2 == sh41);
                            } else {
                                assert(sh2 == 0u && sh41 == (uint8_t)(16u - linSh[di]));
                            }
                            if (hasAvx2) {
                                fnAvx = igfxgl_avx2_pick_leaf(bm, useMort, wDim - 1u, hDim - 1u, idIdx, zNonNeg, 0, 0, 0, &shAvx);
                                assert(fnAvx != NULL && shAvx == sh41);
                            }

                            for (k = 0; k < N; k++) {
                                cRef[k] = c41[k] = cAvx[k] = 0xFF152535u + (uint32_t)k * 0x010305u;
                                zRef[k] = z41[k] = zAvx[k] = ((k % 6) == 2) ? 90u : (((k % 11) == 0) ? 120u : 600000u);
                            }
                            memset(&a2, 0, sizeof(a2));
                            a2.texPx = tex;
                            a2.dz6 = 160;
                            a2.wMask = wDim - 1u;
                            a2.hMask = hDim - 1u;
                            a2.wShift = linSh[di];
                            a2.du16 = 91357u << sh2;
                            a2.dv16 = (0u - 73519u) << sh2;
                            a2.cmul = idIdx ? 0x0100010001000100ull : 0x010000D800B400E0ull;
                            a2.cadd = idIdx ? 0x0080008000800080ull : 0x0080050009000F00ull;
                            a41 = a2;
                            a41.du16 = 91357u << sh41;
                            a41.dv16 = (0u - 73519u) << sh41;
                            aAvx = a2;
                            aAvx.du16 = 91357u << shAvx;
                            aAvx.dv16 = (0u - 73519u) << shAvx;
                            a2.cMinusZ   = (uintptr_t)cRef - (uintptr_t)zRef;
                            a41.cMinusZ  = (uintptr_t)c41  - (uintptr_t)z41;
                            aAvx.cMinusZ = (uintptr_t)cAvx - (uintptr_t)zAvx;

                            for (k = 0; k < NROWS; k++) {
                                int32_t zStart = (zNonNeg || k != 3) ? (6400 + k * 500) : (-320);
                                uint32_t rawU0 = (uint32_t)(k * 97 + 13) * 65536u + 11111u;
                                uint32_t rawV0 = (uint32_t)(k * 193 + 71) * 65536u + 22222u;
                                if (!vrIdx) {
                                    r2[k].zDst = zRef + offs[k]; r2[k].zEnd = zRef + offs[k] + lens[k];
                                    r2[k].z6 = zStart; r2[k].u16 = rawU0 << sh2; r2[k].v16 = rawV0 << sh2;
                                    r41[k] = r2[k]; r41[k].zDst = z41 + offs[k]; r41[k].zEnd = z41 + offs[k] + lens[k];
                                    r41[k].u16 = rawU0 << sh41; r41[k].v16 = rawV0 << sh41;
                                    rAvx[k] = r2[k]; rAvx[k].zDst = zAvx + offs[k]; rAvx[k].zEnd = zAvx + offs[k] + lens[k];
                                    rAvx[k].u16 = rawU0 << shAvx; rAvx[k].v16 = rawV0 << shAvx;
                                } else {
                                    memset(&vr2[k], 0, sizeof(vr2[k]));
                                    vr2[k].zDst = zRef + offs[k]; vr2[k].zEnd = zRef + offs[k] + lens[k];
                                    vr2[k].z6 = zStart; vr2[k].u16 = rawU0 << sh2; vr2[k].v16 = rawV0 << sh2;
                                    vr2[k].cmul = 0x010000C000A000E0ull - (uint64_t)k * 0x0000000400040004ull;
                                    vr2[k].cadd = 0x0080030006000A00ull + (uint64_t)k * 0x0000010001000100ull;
                                    vr41[k] = vr2[k]; vr41[k].zDst = z41 + offs[k]; vr41[k].zEnd = z41 + offs[k] + lens[k];
                                    vr41[k].u16 = rawU0 << sh41; vr41[k].v16 = rawV0 << sh41;
                                    vrAvx[k] = vr2[k]; vrAvx[k].zDst = zAvx + offs[k]; vrAvx[k].zEnd = zAvx + offs[k] + lens[k];
                                    vrAvx[k].u16 = rawU0 << shAvx; vrAvx[k].v16 = rawV0 << shAvx;
                                }
                            }
                            if (!vrIdx) {
                                a2.rowStride = a41.rowStride = aAvx.rowStride = (uint32_t)sizeof(IGFXGL_MMX_ASM_ROW);
                                a2.rowCur = (const uint8_t *)r2;     a2.rowEnd = (const uint8_t *)(r2 + NROWS);
                                a41.rowCur = (const uint8_t *)r41;   a41.rowEnd = (const uint8_t *)(r41 + NROWS);
                                aAvx.rowCur = (const uint8_t *)rAvx; aAvx.rowEnd = (const uint8_t *)(rAvx + NROWS);
                            } else {
                                a2.rowStride = a41.rowStride = aAvx.rowStride = (uint32_t)sizeof(IGFXGL_MMX_ASM_VROW);
                                a2.rowCur = (const uint8_t *)vr2;     a2.rowEnd = (const uint8_t *)(vr2 + NROWS);
                                a41.rowCur = (const uint8_t *)vr41;   a41.rowEnd = (const uint8_t *)(vr41 + NROWS);
                                aAvx.rowCur = (const uint8_t *)vrAvx; aAvx.rowEnd = (const uint8_t *)(vrAvx + NROWS);
                            }
                            fn2(&a2);
                            fn41(&a41);
                            assert(memcmp(cRef, c41, sizeof(cRef)) == 0);
                            assert(memcmp(zRef, z41, sizeof(zRef)) == 0);
                            if (hasAvx2) {
                                fnAvx(&aAvx);
                                assert(memcmp(cRef, cAvx, sizeof(cRef)) == 0);
                                assert(memcmp(zRef, zAvx, sizeof(zRef)) == 0);
                            }
                        }
                    }
                }
                free(tex);
            }
        }

        /* Also verify zonly_less and const_opaque_less leaves across SSE2 / SSE4.1 / AVX2 */
        {
            enum { N = 64 };
            uint32_t cRef[N], zRef[N], c41[N], z41[N], cAvx[N], zAvx[N];
            uint8_t sh = 0u;
            IGFXGL_MMX_ASM_ARGS a2, a41, aAvx;
            IGFXGL_MMX_ASM_ROW r2, r41, rAvx;
            int mode, k;
            for (mode = 0; mode < 2; mode++) {
                uint8_t bm = mode ? 8u : 0u;
                igfxgl_leaf_fn_t fn2  = igfxgl_sse2_pick_leaf(bm, 0, 255u, 255u, 1, 1, 1, 1, 1, &sh);
                igfxgl_leaf_fn_t fn41 = igfxgl_sse41_pick_leaf(bm, 0, 255u, 255u, 1, 1, 1, 1, 1, &sh);
                assert(fn2 != NULL && fn41 != NULL);
                for (k = 0; k < N; k++) {
                    cRef[k] = c41[k] = cAvx[k] = 0xFF112233u;
                    zRef[k] = z41[k] = zAvx[k] = ((k % 4) == 1) ? 50u : 90000u;
                }
                memset(&a2, 0, sizeof(a2));
                a2.dz6 = 128;
                a2.extra = 0xFFAA55CCull;
                a2.rowStride = (uint32_t)sizeof(IGFXGL_MMX_ASM_ROW);
                a41 = a2; aAvx = a2;
                a2.cMinusZ = (uintptr_t)cRef - (uintptr_t)zRef;
                a41.cMinusZ = (uintptr_t)c41 - (uintptr_t)z41;
                aAvx.cMinusZ = (uintptr_t)cAvx - (uintptr_t)zAvx;
                memset(&r2, 0, sizeof(r2));
                r2.zDst = zRef + 3; r2.zEnd = zRef + 3 + 47; r2.z6 = 6400;
                r41 = r2; r41.zDst = z41 + 3; r41.zEnd = z41 + 3 + 47;
                rAvx = r2; rAvx.zDst = zAvx + 3; rAvx.zEnd = zAvx + 3 + 47;
                a2.rowCur = (const uint8_t *)&r2; a2.rowEnd = (const uint8_t *)(&r2 + 1);
                a41.rowCur = (const uint8_t *)&r41; a41.rowEnd = (const uint8_t *)(&r41 + 1);
                aAvx.rowCur = (const uint8_t *)&rAvx; aAvx.rowEnd = (const uint8_t *)(&rAvx + 1);
                fn2(&a2); fn41(&a41);
                assert(memcmp(cRef, c41, sizeof(cRef)) == 0);
                assert(memcmp(zRef, z41, sizeof(zRef)) == 0);
                if (hasAvx2) {
                    igfxgl_leaf_fn_t fnAvx = igfxgl_avx2_pick_leaf(bm, 0, 255u, 255u, 1, 1, 1, 1, 1, &sh);
                    assert(fnAvx != NULL);
                    fnAvx(&aAvx);
                    assert(memcmp(cRef, cAvx, sizeof(cRef)) == 0);
                    assert(memcmp(zRef, zAvx, sizeof(zRef)) == 0);
                }
            }
        }
    }

    /* 3. Untextured flat & Gouraud strip rasterizer + SoA transforms + AVX2 clear/copy */
    if (igfxgl_detect_sse41()) {
        enum { W = 96, H = 64, NPOS = 29, NV = 37 };
        const int hasAvx2 = igfxgl_detect_avx2();
        IGFXGL_PIPELINE p;
        IGFXGL_FB fb2, fb41, fbAvx;
        IGFXGL_VERT tris[6];
        IGFXGL_TRI_POS uPos[NPOS];
        IGFXGL_XFORM_POS xp2[NPOS], xp41[NPOS], xpAvx[NPOS];
        IGFXGL_XFORM_BOX xb2[NPOS], xb41[NPOS], xbAvx[NPOS];
        IGFXGL_LINE_VERT lv[NV];
        IGFXGL_XFORM_V xv2[NV], xv41[NV], xvAvx[NV];
        uint32_t i;
        int isLess, shadeIdx, fogPass;

        for (isLess = 0; isLess < 2; isLess++) {
            for (shadeIdx = 0; shadeIdx < 2; shadeIdx++) {
                uint32_t px2 = 0u, px41 = 0u, pxAvx = 0u;
                igfxgl_pipeline_init(&p);
                p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
                p.depthTest = 1; p.depthMask = 1;
                p.depthFunc = isLess ? IGFXGL_LESS : IGFXGL_LEQUAL;
                p.shadeModel = shadeIdx ? IGFXGL_SMOOTH : IGFXGL_FLAT;
                init_fb(&fb2, W, H); init_fb(&fb41, W, H); init_fb(&fbAvx, W, H);
                igfxgl_pipeline_clear_fb(&p, &fb2, 0x4100u);
                igfxgl_pipeline_clear_fb(&p, &fb41, 0x4100u);
                igfxgl_pipeline_clear_fb(&p, &fbAvx, 0x4100u);

                tris[0] = mk_v(-0.85f, -0.80f,  0.2f, 0.95f, 0.15f, 0.25f, 1.0f, 0, 0);
                tris[1] = mk_v( 0.90f, -0.70f,  0.1f, 0.15f, 0.90f, 0.35f, 0.6f, 0, 0);
                tris[2] = mk_v( 0.05f,  0.85f, -0.2f, 0.20f, 0.35f, 0.95f, 0.3f, 0, 0);
                tris[3] = mk_v(-0.60f,  0.75f,  0.0f, 0.80f, 0.80f, 0.10f, 1.0f, 0, 0);
                tris[4] = mk_v( 0.70f,  0.65f,  0.0f, 0.10f, 0.85f, 0.85f, 1.0f, 0, 0);
                tris[5] = mk_v( 0.00f, -0.65f,  0.3f, 0.90f, 0.10f, 0.90f, 1.0f, 0, 0);
                igfxgl_pipeline_submit_prim(&p, &fb2, IGFXGL_TRIANGLES, tris, 6u);
                assert(igfxgl_pipeline_ensure_pre_tris(&p, p.primCount));
                igfxgl_pre_setup_tris_range_sse2(&p, &fb2, 0u, p.primCount);
                for (i = 0u; i < p.primCount; i++) {
                    px2  += igfxgl_sse2_raster_pre_untex_strip(&p.preTris[i], &fb2, 0, 0, W, H);
                    px41 += igfxgl_sse41_raster_pre_untex_strip(&p.preTris[i], &fb41, 0, 0, W, H);
                    if (hasAvx2) {
                        pxAvx += igfxgl_avx2_raster_pre_untex_strip(&p.preTris[i], &fbAvx, 0, 0, W, H);
                    }
                }
                assert(px2 > 100u && px2 == px41);
                assert(memcmp(fb2.color, fb41.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                assert(memcmp(fb2.depth, fb41.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                if (hasAvx2) {
                    assert(px2 == pxAvx);
                    assert(memcmp(fb2.color, fbAvx.color, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                    assert(memcmp(fb2.depth, fbAvx.depth, (size_t)W * (size_t)H * sizeof(uint32_t)) == 0);
                }
                free_fb(&fb2); free_fb(&fb41); free_fb(&fbAvx);
                igfxgl_pipeline_free(&p);
            }
        }

        /* SoA tri_pos & line_verts transforms (unclipped 4-wide/8-wide fast path + clipped tail + linear fog) */
        igfxgl_pipeline_init(&p);
        init_fb(&fb2, W, H);
        p.vpX = 0; p.vpY = 0; p.vpW = W; p.vpH = H;
        p.fogEnable = 1; p.fogMode = IGFXGL_LINEAR; p.fogStart = 0.1f; p.fogEnd = 1.2f;
        p.fogColor[0] = 0.2f; p.fogColor[1] = 0.4f; p.fogColor[2] = 0.7f;
        p.mvStack[0][14] = -0.35f; p.mvpDirty = 1; p.stateDirty = 1;
        igfxgl_pipeline_prepare_submit(&p, &fb2);

        /* Keep indices 0..23 strictly inside [-1, +1] clip cube so 6x 4-wide SSE4.1 and 3x 8-wide AVX2 groups run! */
        for (i = 0u; i < NPOS; i++) {
            uint32_t row = i / 7u;
            uPos[i].x = (i == 25u) ? -2.4f : (-0.85f + (float)(i % 7u) * 0.26f);
            uPos[i].y = (i == 26u) ?  2.3f : (-0.75f + (float)row * 0.38f);
            uPos[i].z = -0.20f + (float)(i % 5u) * 0.11f;
        }
        igfxgl_xform_tri_pos_range_sse2(&p, &fb2, uPos, 0u, NPOS, 0, xp2, xb2);
        igfxgl_xform_tri_pos_range_sse41(&p, &fb2, uPos, 0u, NPOS, 0, xp41, xb41);
        for (i = 0u; i < 24u; i++) {
            assert(xp2[i].outcode == 0u);
        }
        assert(xp2[25].outcode != 0u && xp2[26].outcode != 0u);
        for (i = 0u; i < NPOS; i++) {
            assert(xp2[i].outcode == xp41[i].outcode);
            assert(memcmp(xb2[i].b, xb41[i].b, sizeof(xb2[i].b)) == 0);
            assert(gl_fabsf(xp2[i].sx - xp41[i].sx) < 1e-4f);
            assert(gl_fabsf(xp2[i].eyeZ - xp41[i].eyeZ) < 1e-4f);
        }
        if (hasAvx2) {
            igfxgl_xform_tri_pos_range_avx2(&p, &fb2, uPos, 0u, NPOS, 0, xpAvx, xbAvx);
            for (i = 0u; i < NPOS; i++) {
                assert(xp2[i].outcode == xpAvx[i].outcode);
                assert(memcmp(xb2[i].b, xbAvx[i].b, sizeof(xb2[i].b)) == 0);
                assert(gl_fabsf(xp2[i].sx - xpAvx[i].sx) < 1e-4f);
                assert(gl_fabsf(xp2[i].eyeZ - xpAvx[i].eyeZ) < 1e-4f);
            }
        }

        for (fogPass = 0; fogPass < 2; fogPass++) {
            p.fogEnable = fogPass;
            p.stateDirty = 1;
            igfxgl_pipeline_prepare_submit(&p, &fb2);
            igfxgl_pipeline_fill_state(&p, &p.fastLineState);
            /* Keep indices 0..31 unclipped so 8x 4-wide SSE4.1 and 4x 8-wide AVX2 groups run! */
            for (i = 0u; i < NV; i++) {
                uint32_t row = i / 9u;
                lv[i].x = (i == 33u) ? 2.5f : (-0.85f + (float)(i % 9u) * 0.20f);
                lv[i].y = -0.75f + (float)row * 0.35f;
                lv[i].z = -0.25f + (float)(i % 6u) * 0.09f;
                lv[i].color = 0xFF2060A0u + i * 0x020304u;
            }
            igfxgl_xform_line_verts_range_sse2(&p, &fb2, &p.fastLineState, lv, 0u, NV, xv2);
            igfxgl_xform_line_verts_range_sse41(&p, &fb2, &p.fastLineState, lv, 0u, NV, xv41);
            for (i = 0u; i < 32u; i++) {
                assert(((uint32_t)xv2[i].z6 & IGFXGL_XF_FLAG_MASK) == 0u);
            }
            assert(((uint32_t)xv2[33].z6 & IGFXGL_XF_CLIPPED) != 0u);
            for (i = 0u; i < NV; i++) {
                assert(((uint32_t)xv2[i].z6 & IGFXGL_XF_FLAG_MASK) == ((uint32_t)xv41[i].z6 & IGFXGL_XF_FLAG_MASK));
                assert(abs(xv2[i].x16 - xv41[i].x16) <= 2 && abs(xv2[i].y16 - xv41[i].y16) <= 2);
                assert(xv2[i].color == xv41[i].color);
            }
            if (hasAvx2) {
                igfxgl_xform_line_verts_range_avx2(&p, &fb2, &p.fastLineState, lv, 0u, NV, xvAvx);
                for (i = 0u; i < NV; i++) {
                    assert(((uint32_t)xv2[i].z6 & IGFXGL_XF_FLAG_MASK) == ((uint32_t)xvAvx[i].z6 & IGFXGL_XF_FLAG_MASK));
                    assert(abs(xv2[i].x16 - xvAvx[i].x16) <= 4 && abs(xv2[i].y16 - xvAvx[i].y16) <= 4);
                    assert(abs((int)(xv2[i].color & 255u) - (int)(xvAvx[i].color & 255u)) <= 1);
                }
            }
        }
        free_fb(&fb2);
        igfxgl_pipeline_free(&p);

        /* End-to-end J4125 simulation (useSse41=1, useAvx2=0) vs SSE2-only (useSse41=0, useAvx2=0) */
        {
            enum { W169 = 160, H169 = 96, NP = 16, NT = 12 };
            IGFXGL_PIPELINE pRef, pJ4;
            IGFXGL_FB fbRef, fbJ4;
            IGFXGL_TRI_POS mp[NP];
            IGFXGL_XFORM_POS xpr[NP], xpj[NP];
            IGFXGL_XFORM_BOX xbr[NP], xbj[NP];
            IGFXGL_DL_STATE_TRI stTris[NT];
            IGFXGL_STATE_TRI_IDX8 stIdx8[NT];
            IGFXGL_RESOLVED_TRI_STATE rs[1];
            IGFXGL_MATERIAL mat;
            IGFXGL_PRIM prR[NT * 2], prJ[NT * 2];
            uint32_t bnR[NT * 2], bnJ[NT * 2];
            IGFXGL_QUAD_SLICE_OUT oR, oJ;
            uint32_t tex64[64 * 64], ti;

            for (ti = 0u; ti < 64u * 64u; ti++) {
                tex64[ti] = 0xFF000000u | (((ti * 37u) & 255u) << 16) | (((ti * 13u) & 255u) << 8) | ((ti * 71u) & 255u);
            }
            memset(g_tex, 0, sizeof(g_tex));
            g_tex[1].id = 1u; g_tex[1].inUse = 1; g_tex[1].isOpaqueAlpha = 1u;
            g_tex[1].minFilter = IGFXGL_NEAREST; g_tex[1].magFilter = IGFXGL_NEAREST;
            g_tex[1].wrapS = IGFXGL_REPEAT; g_tex[1].wrapT = IGFXGL_REPEAT;
            g_tex[1].levels[0].pixels = tex64; g_tex[1].levels[0].width = 64u; g_tex[1].levels[0].height = 64u;
            g_tex[1].levels[0].wMask = 63u; g_tex[1].levels[0].hMask = 63u; g_tex[1].levels[0].wShift = 6u;
            g_tex[1].levels[0].isPow2 = 1;

            igfxgl_set_os_avx2_enabled(0);
            assert(igfxgl_detect_avx2() == 0 && igfxgl_detect_sse41() == 1);

            igfxgl_pipeline_init(&pRef); igfxgl_pipeline_init(&pJ4);
            pRef.useSse41 = 0; pRef.useAvx2 = 0;
            pJ4.useSse41 = 1;  pJ4.useAvx2 = 0;
            pRef.resolve_tex = pJ4.resolve_tex = mock_resolve_tex;
            pRef.vpW = pJ4.vpW = W169; pRef.vpH = pJ4.vpH = H169;
            pRef.depthTest = pJ4.depthTest = 1; pRef.depthMask = pJ4.depthMask = 1;
            pRef.lightingEnable = pJ4.lightingEnable = 1;
            pRef.lights[0].enabled = pJ4.lights[0].enabled = 1;
            pRef.texEnable2D[0] = pJ4.texEnable2D[0] = 1;
            pRef.boundTex[0] = pJ4.boundTex[0] = 1u;
            pRef.stateDirty = pJ4.stateDirty = 1;

            init_fb(&fbRef, W169, H169); fbRef.useSse41 = 0; fbRef.useAvx2 = 0;
            init_fb(&fbJ4,  W169, H169); fbJ4.useSse41 = 1;  fbJ4.useAvx2 = 0;
            igfxgl_pipeline_clear_fb(&pRef, &fbRef, 0x4100u);
            igfxgl_pipeline_clear_fb(&pJ4,  &fbJ4,  0x4100u);
            igfxgl_pipeline_prepare_submit(&pRef, &fbRef);
            igfxgl_pipeline_prepare_submit(&pJ4,  &fbJ4);
            assert(igfxgl_pipeline_ensure_prims(&pRef, 32u) && igfxgl_pipeline_ensure_prims(&pJ4, 32u));

            for (ti = 0u; ti < NP; ti++) {
                uint32_t rw = ti / 4u;
                mp[ti].x = -0.85f + (float)(ti % 4u) * 0.55f;
                mp[ti].y = -0.80f + (float)rw * 0.52f;
                mp[ti].z = -0.2f + (float)(ti % 3u) * 0.15f;
            }
            igfxgl_xform_tri_pos_range_sse2(&pRef, &fbRef, mp, 0u, NP, 0, xpr, xbr);
            igfxgl_xform_tri_pos_range_sse41(&pJ4, &fbJ4, mp, 0u, NP, 0, xpj, xbj);
            assert(memcmp(xbr, xbj, sizeof(xbr)) == 0);

            memset(stTris, 0, sizeof(stTris));
            memset(stIdx8, 0, sizeof(stIdx8));
            for (ti = 0u; ti < NT; ti++) {
                uint32_t r0 = ti / 4u, c0 = ti % 3u;
                uint32_t a = r0 * 4u + c0, b = a + 1u, c = a + 4u;
                uint32_t vk;
                stTris[ti].posIdx[0] = a; stTris[ti].posIdx[1] = b; stTris[ti].posIdx[2] = c;
                stIdx8[ti].posIdx[0] = (uint16_t)a; stIdx8[ti].posIdx[1] = (uint16_t)b; stIdx8[ti].posIdx[2] = (uint16_t)c;
                for (vk = 0u; vk < 3u; vk++) {
                    uint32_t pi = stTris[ti].posIdx[vk];
                    uint32_t prow = pi / 4u;
                    stTris[ti].v[vk].x = mp[pi].x; stTris[ti].v[vk].y = mp[pi].y; stTris[ti].v[vk].z = mp[pi].z;
                    stTris[ti].v[vk].nz = 1.0f;
                    stTris[ti].v[vk].s = (float)(pi % 4u) * 0.7f;
                    stTris[ti].v[vk].t = (float)prow * 0.7f;
                    stTris[ti].v[vk].color = 0xFFFFFFFFu;
                }
            }
            mat = pRef.matFront;
            rs[0].stIdx = igfxgl_pipeline_ensure_state(&pRef);
            (void)igfxgl_pipeline_ensure_state(&pJ4);
            rs[0].isFlat = 0u; rs[0].cullFace = 0u; rs[0].doTex0 = 1u; rs[0].isBlend = 0u;

            memset(&oR, 0, sizeof(oR)); oR.prims = prR; oR.bounds = bnR; oR.cap = NT * 2u; oR.minY = 32767;
            igfxgl_submit_state_tris_range_sse2(&pRef, &fbRef, rs, &mat, NULL, stTris, NULL, stIdx8, xpr, xbr, 0u, NT, 0, &oR);
            memset(&oJ, 0, sizeof(oJ)); oJ.prims = prJ; oJ.bounds = bnJ; oJ.cap = NT * 2u; oJ.minY = 32767;
            igfxgl_submit_state_tris_range_sse2(&pJ4, &fbJ4, rs, &mat, NULL, stTris, NULL, stIdx8, xpj, xbj, 0u, NT, 0, &oJ);
            assert(oR.count == NT && oJ.count == NT);
            assert(memcmp(bnR, bnJ, (size_t)NT * sizeof(uint32_t)) == 0);

            memcpy(pRef.prims, oR.prims, (size_t)oR.count * sizeof(IGFXGL_PRIM));
            memcpy(pRef.primBounds, oR.bounds, (size_t)oR.count * sizeof(uint32_t));
            pRef.primCount = oR.count; pRef.batchMinY = oR.minY; pRef.batchMaxY = oR.maxY;
            assert(igfxgl_pipeline_ensure_pre_tris(&pRef, pRef.primCount));
            igfxgl_pre_setup_tris_range_sse2(&pRef, &fbRef, 0u, pRef.primCount); pRef.preTrisValid = 1;
            igfxgl_pipeline_build_bins(&pRef, 0, H169, 32);
            for (ti = 0u; ti < (uint32_t)pRef.binNumStrips; ti++) {
                igfxgl_raster_batch_bin(&pRef, &fbRef, (int32_t)ti, (int32_t)ti * 32, ((int32_t)ti + 1) * 32);
            }

            memcpy(pJ4.prims, oJ.prims, (size_t)oJ.count * sizeof(IGFXGL_PRIM));
            memcpy(pJ4.primBounds, oJ.bounds, (size_t)oJ.count * sizeof(uint32_t));
            pJ4.primCount = oJ.count; pJ4.batchMinY = oJ.minY; pJ4.batchMaxY = oJ.maxY;
            assert(igfxgl_pipeline_ensure_pre_tris(&pJ4, pJ4.primCount));
            igfxgl_pre_setup_tris_range_sse2(&pJ4, &fbJ4, 0u, pJ4.primCount); pJ4.preTrisValid = 1;
            igfxgl_pipeline_build_bins(&pJ4, 0, H169, 32);
            for (ti = 0u; ti < (uint32_t)pJ4.binNumStrips; ti++) {
                igfxgl_raster_batch_bin(&pJ4, &fbJ4, (int32_t)ti, (int32_t)ti * 32, ((int32_t)ti + 1) * 32);
            }

            assert(memcmp(fbRef.color, fbJ4.color, (size_t)W169 * (size_t)H169 * sizeof(uint32_t)) == 0);
            assert(memcmp(fbRef.depth, fbJ4.depth, (size_t)W169 * (size_t)H169 * sizeof(uint32_t)) == 0);

            free_fb(&fbRef); free_fb(&fbJ4);
            igfxgl_pipeline_free(&pRef); igfxgl_pipeline_free(&pJ4);
            igfxgl_set_os_avx2_enabled(1);
        }

        if (hasAvx2) {
            /* Test both L2-resident and non-temporal streaming sizes + unaligned heads/tails */
            size_t bigN = 400005u;
            uint32_t *src = (uint32_t *)malloc(bigN * sizeof(uint32_t));
            uint32_t *dst = (uint32_t *)calloc(bigN, sizeof(uint32_t));
            assert(src && dst);
            igfxgl_clear_u32_avx2(src + 3, 0xCAFEBABEu, (uint32_t)(bigN - 7u));
            assert(src[3] == 0xCAFEBABEu && src[bigN - 5u] == 0xCAFEBABEu);
            for (i = 0u; i < (uint32_t)bigN; i++) src[i] = 0x12340000u ^ i;
            igfxgl_copy_u32_avx2(dst + 3, src + 1, 259u);
            assert(memcmp(dst + 3, src + 1, 259u * sizeof(uint32_t)) == 0);
            igfxgl_copy_u32_avx2(dst + 5, src + 2, 20003u);
            assert(memcmp(dst + 5, src + 2, 20003u * sizeof(uint32_t)) == 0);
            free(src);
            free(dst);
        }
    }
}
#endif

int main(void) {
    check_dispatch_table_slots();
    test_fast_rsqrtf_accuracy();
    test_depth_occlusion_and_band_eq();
    test_wireframe_and_clipping();
    test_multitexture_and_blend();
    test_nt4_scalar_band_eq_all_paths();
    test_direct_vs_batched_bit_exact();
    test_binned_vs_unbinned_bit_exact();
    test_fog_blend_wire_bit_exact();
    test_compact_lines_bit_exact();
    test_indexed_lines_bit_exact();
    test_polygon_fast_paths_and_state_hash();
    test_auto_mipmap_and_light_fastpath3();
    test_mmx_tri_affine_wrap_and_zskip();
    test_flat_single_vertex_lighting();
    test_round7_morton_constalpha_and_persp_batch();
    test_round9_tri_batch_and_vfog_asm();
    test_round10_lin512_lin256_and_tight_cull();
    test_round11_pre_tri_and_small_mips();
    test_round12_occluded_skip_and_small_nc();
    test_round13_branchless_add_and_fast_stepper();
    test_round14_edge_overflow_and_steep_vfog();
    test_round15_aligned_add_zonly_and_const_opaque();
    test_round16_xtile_and_fast_indexed_lines();
    test_round17_sse2_bit_exact();
    test_round21_mat_quads_bit_exact();
    test_round23_state_tris_bit_exact();
    test_round24_all_pillars();
    test_round26_morton_sse2_bbox_and_step1();
    test_round27_simduv_idx8_perspspan_and_linestrip_sse2();
    test_round28_simdmort_quadlight_and_packed_lines();
#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
    test_round29_cluster_cull_dot_tag_and_skip_prof();
    test_round30_sse41_avx2_and_deferred_lines();
#endif
    test_auto_flush_large_batch();
    printf("PASS: test_igfxgl_rast (336 slots, Z-buffer, fast_rsqrtf, fog+blend+dedup, polygon-swar+statehash, auto-mip+light3, mmx-tri-affine-wrap+zskip, flat-1v-light, morton+constA+persp-batch, tri-batch+vfog-asm, lin512+lin256+tight-cull, pre-tri+small-mips, occluded-skip+small-nc, branchless-add+fast-step, compact+indexed+deferred-lines, direct==binned==1v4-band, auto-flush, 2-TMU; sse2=%d sse41=%d avx2=%d)\n",
           igfxgl_detect_sse2(), igfxgl_detect_sse41(), igfxgl_detect_avx2());
    return 0;
}
