/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * igfxgl_state.c - Complete 336-Slot OpenGL 1.1 State Machine & Extensions
 *
 * Implements:
 *   - All 336 canonical NT 4.0 GLCLTPROCTABLE slots (generated via igfxgl_funcs.inc)
 *   - Matrix stacks (MODELVIEW/PROJECTION/TEXTURE), Ortho/Frustum/Translate/Rotate/Scale
 *   - Immediate mode (glBegin/glEnd + all Color/Normal/TexCoord/Vertex variants)
 *   - Vertex arrays (glDrawArrays/glDrawElements/glArrayElement/glInterleavedArrays)
 *   - Textures (glGenTextures/glBindTexture/glTexImage2D/glTexSubImage2D/1D/mipmap)
 *   - Display lists (glNewList/glEndList/glCallList/glCallLists/glGenLists/glDeleteLists)
 *   - Lighting, materials, fog, stencil, alpha test, blend, scissor, depth, polygon mode
 *   - Extensions: GL_ARB_multitexture, GL_EXT_compiled_vertex_array, GL_EXT_bgra
 *   - glReadPixels, glDrawPixels, glPushAttrib/PopAttrib, glGet*, glGetString, glIsEnabled
 */
#include "igfxgl_icd.h"
#include "igfxgl_math.h"

/* Extension constants not always in older GL/gl.h */
#ifndef GL_BGR_EXT
#define GL_BGR_EXT                0x80E0
#endif
#ifndef GL_BGRA_EXT
#define GL_BGRA_EXT               0x80E1
#endif
#ifndef GL_TEXTURE0_ARB
#define GL_TEXTURE0_ARB           0x84C0
#endif
#ifndef GL_TEXTURE1_ARB
#define GL_TEXTURE1_ARB           0x84C1
#endif
#ifndef GL_ACTIVE_TEXTURE_ARB
#define GL_ACTIVE_TEXTURE_ARB     0x84E0
#endif
#ifndef GL_CLIENT_ACTIVE_TEXTURE_ARB
#define GL_CLIENT_ACTIVE_TEXTURE_ARB 0x84E1
#endif
#ifndef GL_MAX_TEXTURE_UNITS_ARB
#define GL_MAX_TEXTURE_UNITS_ARB  0x84E2
#endif
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE          0x812F
#endif
#ifndef GL_UNSIGNED_SHORT_5_6_5
#define GL_UNSIGNED_SHORT_5_6_5   0x8363
#endif
#ifndef GL_UNPACK_ROW_LENGTH
#define GL_UNPACK_ROW_LENGTH      0x0CF2
#endif
#ifndef GL_UNSIGNED_SHORT_4_4_4_4
#define GL_UNSIGNED_SHORT_4_4_4_4 0x8033
#endif

static IGFXGL_CTX *g_curCtx = NULL;
GLCLTPROCTABLE g_glProcTable;

static void *gl_alloc(size_t n) {
    return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n);
}
static void *gl_realloc(void *p, size_t n) {
    if (!p) return gl_alloc(n);
    return HeapReAlloc(GetProcessHeap(), 0, p, n);
}
static void gl_free(void *p) {
    if (p) HeapFree(GetProcessHeap(), 0, p);
}
static void gl_zero(void *p, size_t n) {
    uint8_t *b = (uint8_t *)p;
    size_t i;
    for (i = 0; i < n; i++) b[i] = 0u;
}
static void gl_copy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    size_t i;
    for (i = 0; i < n; i++) d[i] = s[i];
}
static int gl_streq(const char *a, const char *b) {
    while (*a && *b && *a == *b) { a++; b++; }
    return (*a == '\0' && *b == '\0');
}

IGFXGL_CTX *igfxgl_get_current_ctx(void) { return g_curCtx; }
void igfxgl_set_current_ctx(IGFXGL_CTX *ctx) { g_curCtx = ctx; }

static __inline IGFXGL_CTX *C(void) { return g_curCtx; }

static const IGFXGL_TEX_OBJ *gl_resolve_tex_cb(void *user, uint32_t id) {
    IGFXGL_CTX *ctx = (IGFXGL_CTX *)user;
    if (!ctx || !ctx->shared || id == 0u || id >= IGFXGL_MAX_TEXTURES) {
        return NULL;
    }
    return &ctx->shared->textures[id];
}

/* ---- Shared Object Store (Textures & Display Lists) --------------------- */

static void gl_free_tex_obj(IGFXGL_TEX_OBJ *t) {
    uint32_t i;
    for (i = 0u; i < IGFXGL_MAX_MIP_LEVELS; i++) {
        if (t->levels[i].pixels) {
            gl_free(t->levels[i].pixels);
            t->levels[i].pixels = NULL;
        }
        if (t->levels[i].wrapPixels) {
            gl_free(t->levels[i].wrapPixels);
            t->levels[i].wrapPixels = NULL;
        }
        if (t->levels[i].mortonPixels) {
            gl_free(t->levels[i].mortonPixels);
            t->levels[i].mortonPixels = NULL;
        }
        t->levels[i].wrapStride = 0u;
        t->levels[i].width = 0u;
        t->levels[i].height = 0u;
    }
    t->maxLevel = 0u;
    t->autoMipMax = 0u;
    t->isOpaqueAlpha = 0u;
    t->inUse = 0;
}

static void gl_tex_rebuild_morton_level(IGFXGL_TEX_LEVEL *lv) {
    uint32_t x, y, dw, dh;
    if (!lv) return;
    if (lv->mortonPixels) {
        gl_free(lv->mortonPixels);
        lv->mortonPixels = NULL;
    }
    dw = lv->width;
    dh = lv->height;
    if (lv->pixels && lv->isPow2 && dw == dh && dw >= 256u && dw <= 2048u) {
        uint32_t *mp = (uint32_t *)gl_alloc((size_t)dw * (size_t)dh * sizeof(uint32_t));
        if (mp) {
            for (y = 0u; y < dh; y++) {
                const uint32_t *sr = lv->pixels + (size_t)y * (size_t)dw;
                uint32_t my = igfxgl_morton_part1by1(y) << 1;
                for (x = 0u; x < dw; x++) {
                    mp[my | igfxgl_morton_part1by1(x)] = sr[x];
                }
            }
            lv->mortonPixels = mp;
        }
    }
}

static void gl_tex_build_auto_mips(IGFXGL_TEX_OBJ *to) {
    uint32_t lvl, w, h;
    if (!to) return;
    if (to->maxLevel != 0u) {
        to->autoMipMax = 0u;
        return;
    }
    for (lvl = 1u; lvl < IGFXGL_MAX_MIP_LEVELS; lvl++) {
        if (to->levels[lvl].pixels) {
            gl_free(to->levels[lvl].pixels);
            to->levels[lvl].pixels = NULL;
        }
        if (to->levels[lvl].wrapPixels) {
            gl_free(to->levels[lvl].wrapPixels);
            to->levels[lvl].wrapPixels = NULL;
        }
        if (to->levels[lvl].mortonPixels) {
            gl_free(to->levels[lvl].mortonPixels);
            to->levels[lvl].mortonPixels = NULL;
        }
        to->levels[lvl].wrapStride = 0u;
        to->levels[lvl].width = 0u;
        to->levels[lvl].height = 0u;
        to->levels[lvl].wMask = 0u;
        to->levels[lvl].hMask = 0u;
        to->levels[lvl].wShift = 0u;
        to->levels[lvl].isPow2 = 0;
    }
    to->autoMipMax = 0u;
    if (!to->levels[0].pixels || !to->levels[0].isPow2 ||
        to->levels[0].width < 256u || to->levels[0].height < 256u) {
        return;
    }
    w = to->levels[0].width;
    h = to->levels[0].height;
    for (lvl = 1u; lvl < IGFXGL_MAX_MIP_LEVELS && w >= 32u && h >= 32u; lvl++) {
        const IGFXGL_TEX_LEVEL *src = &to->levels[lvl - 1u];
        IGFXGL_TEX_LEVEL *dst = &to->levels[lvl];
        uint32_t dw = w >> 1;
        uint32_t dh = h >> 1;
        uint32_t y, x;
        uint32_t *pix = (uint32_t *)gl_alloc((size_t)dw * (size_t)dh * sizeof(uint32_t));
        if (!pix) break;
        for (y = 0u; y < dh; y++) {
            const uint32_t *sr0 = src->pixels + (size_t)(y * 2u) * (size_t)w;
            const uint32_t *sr1 = sr0 + w;
            uint32_t *dr = pix + (size_t)y * (size_t)dw;
            for (x = 0u; x < dw; x++) {
                uint32_t sx = x * 2u;
                uint32_t c00 = sr0[sx];
                uint32_t c10 = sr0[sx + 1u];
                uint32_t c01 = sr1[sx];
                uint32_t c11 = sr1[sx + 1u];
                uint32_t rb = ((c00 & 0x00FF00FFu) + (c10 & 0x00FF00FFu) +
                               (c01 & 0x00FF00FFu) + (c11 & 0x00FF00FFu) + 0x00020002u) >> 2;
                uint32_t ag = (((c00 >> 8) & 0x00FF00FFu) + ((c10 >> 8) & 0x00FF00FFu) +
                               ((c01 >> 8) & 0x00FF00FFu) + ((c11 >> 8) & 0x00FF00FFu) + 0x00020002u) >> 2;
                dr[x] = (rb & 0x00FF00FFu) | ((ag << 8) & 0xFF00FF00u);
            }
        }
        dst->pixels = pix;
        dst->wrapPixels = NULL;
        dst->wrapStride = 0u;
        dst->mortonPixels = NULL;
        dst->width = dw;
        dst->height = dh;
        dst->wMask = dw - 1u;
        dst->hMask = dh - 1u;
        dst->wShift = (uint8_t)gl_log2i_floor(dw);
        dst->isPow2 = 1;
        gl_tex_rebuild_morton_level(dst);
        to->autoMipMax = lvl;
        w = dw;
        h = dh;
    }
}

static void gl_free_dl(IGFXGL_DISPLAY_LIST *dl) {
    uint32_t i;
    if (dl->cmds) {
        for (i = 0u; i < dl->count; i++) {
            if (dl->cmds[i].verts) gl_free(dl->cmds[i].verts);
            if (dl->cmds[i].lineVerts) gl_free(dl->cmds[i].lineVerts);
            if (dl->cmds[i].lineIndices) gl_free(dl->cmds[i].lineIndices);
            if (dl->cmds[i].linePairs) gl_free(dl->cmds[i].linePairs);
            if (dl->cmds[i].matQuads) gl_free(dl->cmds[i].matQuads);
            if (dl->cmds[i].matTable) gl_free(dl->cmds[i].matTable);
            if (dl->cmds[i].matTexIds) gl_free(dl->cmds[i].matTexIds);
            if (dl->cmds[i].stateTris) gl_free(dl->cmds[i].stateTris);
            if (dl->cmds[i].triStates) gl_free(dl->cmds[i].triStates);
            if (dl->cmds[i].stateTriPos) gl_free(dl->cmds[i].stateTriPos);
            if (dl->cmds[i].stateTriIdx) gl_free(dl->cmds[i].stateTriIdx);
            if (dl->cmds[i].stateTriIdx8) gl_free(dl->cmds[i].stateTriIdx8);
            if (dl->cmds[i].stateTriClusters) gl_free(dl->cmds[i].stateTriClusters);
            if (dl->cmds[i].bitmapData) gl_free(dl->cmds[i].bitmapData);
        }
        gl_free(dl->cmds);
        dl->cmds = NULL;
    }
    dl->count = 0u;
    dl->cap = 0u;
    dl->inUse = 0;
}

IGFXGL_SHARED *igfxgl_shared_create(void) {
    IGFXGL_SHARED *sh = (IGFXGL_SHARED *)gl_alloc(sizeof(IGFXGL_SHARED));
    uint32_t i;
    if (!sh) return NULL;
    InitializeCriticalSection(&sh->cs);
    sh->refCount = 1;
    for (i = 0u; i < IGFXGL_MAX_TEXTURES; i++) {
        sh->textures[i].id = i;
        sh->textures[i].minFilter = GL_NEAREST_MIPMAP_LINEAR;
        sh->textures[i].magFilter = GL_LINEAR;
        sh->textures[i].wrapS = GL_REPEAT;
        sh->textures[i].wrapT = GL_REPEAT;
    }
    return sh;
}

void igfxgl_shared_release(IGFXGL_SHARED *sh) {
    uint32_t i;
    if (!sh) return;
    if (InterlockedDecrement(&sh->refCount) > 0) return;
    for (i = 0u; i < IGFXGL_MAX_TEXTURES; i++) gl_free_tex_obj(&sh->textures[i]);
    for (i = 0u; i < IGFXGL_MAX_LISTS; i++) gl_free_dl(&sh->lists[i]);
    DeleteCriticalSection(&sh->cs);
    gl_free(sh);
}

/* ---- Context Lifecycle -------------------------------------------------- */

static void gl_update_clip(IGFXGL_CTX *ctx);

static void gl_auto_flush_cb(void *user) {
    igfxgl_ctx_flush((IGFXGL_CTX *)user);
}

static void gl_submit_lines_mt_cb(void *user, const IGFXGL_VERT *verts, uint32_t lineCount) {
    IGFXGL_CTX *ctx = (IGFXGL_CTX *)user;
    gl_update_clip(ctx);
    igfxgl_mt_submit_lines(ctx, verts, lineCount);
}

static void gl_update_vert_mask(IGFXGL_CTX *ctx) {
    const IGFXGL_PIPELINE *p = &ctx->pipeline;
    uint8_t m = 0u;
    if (p->lightingEnable || p->texGenS[0] || p->texGenT[0] || p->texGenS[1] || p->texGenT[1]) {
        m |= 1u;
    }
    if (p->texEnable2D[0] || p->texEnable1D[0]) {
        m |= 2u;
    }
    if (p->texEnable2D[1] || p->texEnable1D[1]) {
        m |= 4u;
    }
    ctx->vertAttrMask = m;
}

void igfxgl_ctx_init(IGFXGL_CTX *ctx, IGFXGL_SHARED *sh) {
    gl_zero(ctx, sizeof(*ctx));
    ctx->shared = sh;
    igfxgl_pipeline_init(&ctx->pipeline);
    ctx->pipeline.resolve_tex = gl_resolve_tex_cb;
    ctx->pipeline.texUser = ctx;
    ctx->pipeline.flush_cb = gl_auto_flush_cb;
    ctx->pipeline.flushUser = ctx;
    ctx->pipeline.submit_lines_mt_cb = gl_submit_lines_mt_cb;
    ctx->pipeline.directFb = NULL;
    ctx->pipeline.useDirtyLights = 1;
    ctx->pipeline.lightsDirty = 1;
    ctx->pipeline.lightGeomDirty = 1;
    ctx->fb.useMmx = ctx->pipeline.useMmx;
    ctx->fb.useSse2 = ctx->pipeline.useSse2;
    ctx->fb.useSse41 = ctx->pipeline.useSse41;
    ctx->fb.useAvx2 = ctx->pipeline.useAvx2;
    ctx->fb.ignoreDstAlpha = 1u;
    ctx->fb.skipProf = 1u;
    gl_update_vert_mask(ctx);
    ctx->profWorkers = igfxgl_mt_worker_count();

    ctx->curColor[0] = ctx->curColor[1] = ctx->curColor[2] = ctx->curColor[3] = 1.0f;
    ctx->curNormal[2] = 1.0f;
    ctx->curTex[0][3] = 1.0f;
    ctx->curTex[1][3] = 1.0f;
    ctx->unpackAlignment = 4;
    ctx->unpackRowLength = 0;
    ctx->packAlignment = 4;
    ctx->rasterPos[3] = 1.0f;
    ctx->rasterColor[0] = ctx->rasterColor[1] = ctx->rasterColor[2] = ctx->rasterColor[3] = 1.0f;
    ctx->rasterValid = 1;
    ctx->pixelZoomX = 1.0f;
    ctx->pixelZoomY = 1.0f;

    ctx->beginCap = 256u;
    ctx->beginVerts = (IGFXGL_VERT *)gl_alloc(ctx->beginCap * sizeof(IGFXGL_VERT));
}

void igfxgl_ctx_destroy(IGFXGL_CTX *ctx) {
    if (!ctx) return;
    igfxgl_pipeline_free(&ctx->pipeline);
    if (ctx->memDC && ctx->oldBmp) {
        SelectObject(ctx->memDC, ctx->oldBmp);
        ctx->oldBmp = NULL;
    }
    if (ctx->memBmp) {
        DeleteObject(ctx->memBmp);
        ctx->memBmp = NULL;
    }
    if (ctx->memDC) {
        DeleteDC(ctx->memDC);
        ctx->memDC = NULL;
    }
    if (!ctx->fbIsDibSection) {
        gl_free(ctx->colorAlloc ? ctx->colorAlloc : ctx->fb.color);
    }
    ctx->colorAlloc = NULL;
    ctx->fbIsDibSection = 0;
    gl_free(ctx->depthAlloc ? ctx->depthAlloc : ctx->fb.depth);
    ctx->depthAlloc = NULL;
    gl_free(ctx->fb.stencil);
    gl_free(ctx->beginVerts);
    ctx->fb.color = NULL;
    ctx->fb.depth = NULL;
    ctx->fb.stencil = NULL;
    ctx->beginVerts = NULL;
    if (ctx->shared) {
        igfxgl_shared_release(ctx->shared);
        ctx->shared = NULL;
    }
}

static void gl_update_clip(IGFXGL_CTX *ctx) {
    IGFXGL_FB *fb = &ctx->fb;
    fb->clipL = 0; fb->clipT = 0; fb->clipR = fb->width; fb->clipB = fb->height;
    if (ctx->pipeline.scissorEnable) {
        int32_t sl = ctx->pipeline.scX;
        int32_t sb = fb->height - ctx->pipeline.scY;
        int32_t sr = ctx->pipeline.scX + ctx->pipeline.scW;
        int32_t st = sb - ctx->pipeline.scH;
        if (sl > fb->clipL) fb->clipL = sl;
        if (st > fb->clipT) fb->clipT = st;
        if (sr < fb->clipR) fb->clipR = sr;
        if (sb < fb->clipB) fb->clipB = sb;
    }
    ctx->pipeline.directFb = NULL;
}

int igfxgl_ctx_resize_fb(IGFXGL_CTX *ctx, int32_t w, int32_t h) {
    size_t pixels;
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (w > 4096) w = 4096;
    if (h > 4096) h = 4096;
    if (ctx->fb.width == w && ctx->fb.height == h && ctx->fb.color) {
        return 1;
    }
    igfxgl_ctx_flush(ctx);
    pixels = (size_t)w * (size_t)h;
    if (ctx->memDC && ctx->oldBmp) {
        SelectObject(ctx->memDC, ctx->oldBmp);
        ctx->oldBmp = NULL;
    }
    if (ctx->memBmp) {
        DeleteObject(ctx->memBmp);
        ctx->memBmp = NULL;
    }
    if (!ctx->fbIsDibSection) {
        gl_free(ctx->colorAlloc ? ctx->colorAlloc : ctx->fb.color);
    }
    ctx->colorAlloc = NULL;
    ctx->fb.color = NULL;
    ctx->fbIsDibSection = 0;
    gl_free(ctx->depthAlloc ? ctx->depthAlloc : ctx->fb.depth);
    ctx->depthAlloc = NULL;
    ctx->fb.depth = NULL;
    gl_free(ctx->fb.stencil);
#ifdef WIN98
    /* On Windows 98, avoid 16-bit GDI.EXE CreateDIBSection / LDT selector
     * allocations and allocate 64-byte-aligned 32-bit flat memory directly. */
    ctx->colorAlloc = gl_alloc(pixels * sizeof(uint32_t) + 64u);
    ctx->fb.color = ctx->colorAlloc
        ? (uint32_t *)(((uintptr_t)ctx->colorAlloc + 63u) & ~(uintptr_t)63u)
        : NULL;
    ctx->fbIsDibSection = 0;
#else
    {
        BITMAPINFO bmi;
        void *bits = NULL;
        if (!ctx->memDC) {
            ctx->memDC = CreateCompatibleDC(NULL);
        }
        if (ctx->memDC) {
            gl_zero(&bmi, sizeof(bmi));
            bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bmi.bmiHeader.biWidth = w;
            bmi.bmiHeader.biHeight = -h; /* top-down 32bpp DIB */
            bmi.bmiHeader.biPlanes = 1;
            bmi.bmiHeader.biBitCount = 32;
            bmi.bmiHeader.biCompression = BI_RGB;
            ctx->memBmp = CreateDIBSection(ctx->memDC, &bmi, DIB_RGB_COLORS, &bits, NULL, 0);
            if (ctx->memBmp && bits) {
                ctx->oldBmp = (HBITMAP)SelectObject(ctx->memDC, ctx->memBmp);
                ctx->fb.color = (uint32_t *)bits;
                ctx->fbIsDibSection = 1;
            } else if (ctx->memBmp) {
                DeleteObject(ctx->memBmp);
                ctx->memBmp = NULL;
            }
        }
        if (!ctx->fb.color) {
            ctx->colorAlloc = gl_alloc(pixels * sizeof(uint32_t) + 64u);
            ctx->fb.color = ctx->colorAlloc
                ? (uint32_t *)(((uintptr_t)ctx->colorAlloc + 63u) & ~(uintptr_t)63u)
                : NULL;
            ctx->fbIsDibSection = 0;
        }
    }
#endif
    ctx->depthAlloc = gl_alloc(pixels * sizeof(uint32_t) + 64u);
    ctx->fb.depth = ctx->depthAlloc
        ? (uint32_t *)(((uintptr_t)ctx->depthAlloc + 63u) & ~(uintptr_t)63u)
        : NULL;
    ctx->fb.stencil = (uint8_t *)gl_alloc(pixels * sizeof(uint8_t));
    if (!ctx->fb.color || !ctx->fb.depth || !ctx->fb.stencil) {
        if (ctx->memDC && ctx->oldBmp) {
            SelectObject(ctx->memDC, ctx->oldBmp);
            ctx->oldBmp = NULL;
        }
        if (ctx->memBmp) {
            DeleteObject(ctx->memBmp);
            ctx->memBmp = NULL;
        }
        if (!ctx->fbIsDibSection) {
            gl_free(ctx->colorAlloc ? ctx->colorAlloc : ctx->fb.color);
        }
        ctx->colorAlloc = NULL;
        ctx->fbIsDibSection = 0;
        gl_free(ctx->depthAlloc); ctx->depthAlloc = NULL;
        gl_free(ctx->fb.stencil);
        ctx->fb.color = NULL; ctx->fb.depth = NULL; ctx->fb.stencil = NULL;
        ctx->fb.width = ctx->fb.height = 0;
        return 0;
    }
    if (ctx->fb.width == 0 && ctx->fb.height == 0) {
        ctx->pipeline.vpX = 0; ctx->pipeline.vpY = 0;
        ctx->pipeline.vpW = w; ctx->pipeline.vpH = h;
        ctx->pipeline.scX = 0; ctx->pipeline.scY = 0;
        ctx->pipeline.scW = w; ctx->pipeline.scH = h;
    }
    ctx->fb.width = w;
    ctx->fb.height = h;
    gl_update_clip(ctx);
    {
        uint32_t i;
        uint32_t n = (uint32_t)pixels;
#if defined(__i386__) && !defined(__IGFXGL_HOST_TEST__)
        uint32_t *d = ctx->fb.depth;
        uint32_t zv = 0x00FFFFFFu;
        __asm__ __volatile__(
            "cld\n\t"
            "rep stosl"
            : "+D"(d), "+c"(n)
            : "a"(zv)
            : "memory", "cc");
        (void)i;
#else
        for (i = 0u; i < n; i++) ctx->fb.depth[i] = 0x00FFFFFFu;
#endif
    }
    return 1;
}

void igfxgl_ctx_flush(IGFXGL_CTX *ctx) {
    LARGE_INTEGER t0, t1;
    uint64_t ft0 = 0u;
    int doProf;
    if (!ctx) return;
    if (ctx->pipeline.deferLineCmdCount > 0u) {
        igfxgl_mt_flush_deferred_lines(ctx);
    }
    if (ctx->pipeline.primCount == 0u) return;
    doProf = ctx->enableProfile;
    if (doProf) ft0 = gl_rdtsc();
    gl_update_clip(ctx);
    ctx->profFlushes++;
    ctx->profTriFlushes++;
    ctx->profPrims += ctx->pipeline.primCount;
    ctx->profStates += ctx->pipeline.stateCount;
    if (doProf) {
        t0.QuadPart = 0; t1.QuadPart = 0;
        QueryPerformanceCounter(&t0);
        igfxgl_mt_raster_batch(&ctx->pipeline, &ctx->fb);
        QueryPerformanceCounter(&t1);
        {
            uint64_t dq = (uint64_t)(t1.QuadPart - t0.QuadPart);
            ctx->profQpcRaster += dq;
            ctx->profQpcTriRaster += dq;
        }
    } else {
        igfxgl_mt_raster_batch(&ctx->pipeline, &ctx->fb);
    }
    igfxgl_pipeline_reset_batch(&ctx->pipeline);
    ctx->fbDirty = 1;
    if (doProf) ctx->profTscFlush += (gl_rdtsc() - ft0);
}

/* ---- Display List Recording Helper -------------------------------------- */

static void gl_dl_push(IGFXGL_CTX *ctx, const IGFXGL_DL_CMD *cmd) {
    IGFXGL_DISPLAY_LIST *dl;
    if (!ctx || ctx->recordingList == 0u || ctx->recordingList >= IGFXGL_MAX_LISTS || !ctx->shared) {
        return;
    }
    dl = &ctx->shared->lists[ctx->recordingList];
    if (dl->count >= dl->cap) {
        uint32_t nc = dl->cap ? (dl->cap * 2u) : 32u;
        IGFXGL_DL_CMD *nb = (IGFXGL_DL_CMD *)gl_realloc(dl->cmds, nc * sizeof(IGFXGL_DL_CMD));
        if (!nb) return;
        dl->cmds = nb;
        dl->cap = nc;
    }
    dl->cmds[dl->count++] = *cmd;
}

/* ---- Matrix Stack Helpers ----------------------------------------------- */

static float *gl_cur_matrix(IGFXGL_CTX *ctx) {
    IGFXGL_PIPELINE *p = &ctx->pipeline;
    if (p->matrixMode == GL_PROJECTION) return p->projStack[p->projTop];
    if (p->matrixMode == GL_TEXTURE) return p->texStack[p->activeTmu][p->texTop[p->activeTmu]];
    return p->mvStack[p->mvTop];
}

/* Matrix stack helper ends here */

/* ---- Implemented Core OpenGL 1.1 Functions ------------------------------ */

static void APIENTRY gl_impl_Enable(GLenum cap);
static void APIENTRY gl_impl_Disable(GLenum cap);
static void APIENTRY gl_impl_MatrixMode(GLenum mode);
static void APIENTRY gl_impl_LoadIdentity(void);
static void APIENTRY gl_impl_PushMatrix(void);
static void APIENTRY gl_impl_PopMatrix(void);
static void APIENTRY gl_impl_LoadMatrixf(const GLfloat *m);
static void APIENTRY gl_impl_MultMatrixf(const GLfloat *m);
static void APIENTRY gl_impl_Translatef(GLfloat x, GLfloat y, GLfloat z);
static void APIENTRY gl_impl_Rotatef(GLfloat angle, GLfloat x, GLfloat y, GLfloat z);
static void APIENTRY gl_impl_Scalef(GLfloat x, GLfloat y, GLfloat z);
static void APIENTRY gl_impl_BindTexture(GLenum target, GLuint tex);
static void APIENTRY gl_impl_Color4f(GLfloat r, GLfloat g, GLfloat b, GLfloat a);
static void APIENTRY gl_impl_Normal3f(GLfloat x, GLfloat y, GLfloat z);
static void APIENTRY gl_impl_TexCoord4f(GLfloat s, GLfloat t, GLfloat r, GLfloat q);
static int gl_apply_mat(IGFXGL_MATERIAL *m, GLenum pname, const GLfloat *params);
static void APIENTRY gl_impl_Materialfv(GLenum face, GLenum pname, const GLfloat *params);
static void APIENTRY gl_impl_Lightfv(GLenum light, GLenum pname, const GLfloat *params);
static void APIENTRY gl_impl_BlendFunc(GLenum s, GLenum d);
static void APIENTRY gl_impl_DepthFunc(GLenum f);
static void APIENTRY gl_impl_DepthMask(GLboolean flag);
static void APIENTRY gl_impl_CullFace(GLenum mode);
static void APIENTRY gl_impl_FrontFace(GLenum mode);
static void APIENTRY gl_impl_ShadeModel(GLenum mode);
static void APIENTRY gl_impl_PolygonMode(GLenum face, GLenum mode);
static void APIENTRY gl_impl_CallList(GLuint list);

static void gl_draw_bitmap_packed(
    IGFXGL_CTX *ctx,
    GLsizei w, GLsizei h,
    GLfloat xo, GLfloat yo,
    GLfloat xm, GLfloat ym,
    const uint8_t *bits,
    uint32_t srcRowBytes)
{
    if (!ctx || !ctx->rasterValid) return;
    ctx->profBitmap++;
    if (w > 0 && h > 0 && bits && ctx->fb.color) {
        uint64_t t0 = 0u;
        int32_t bx0, by0, row, nBytes;
        uint32_t col;
        igfxgl_ctx_flush(ctx);
        if (ctx->enableProfile) t0 = gl_rdtsc();
        bx0 = gl_floori(ctx->rasterPos[0] - xo);
        by0 = gl_floori(ctx->rasterPos[1] - yo);
        col = ((uint32_t)gl_clampi(gl_ftoi_round(ctx->rasterColor[3] * 255.0f), 0, 255) << 24) |
              ((uint32_t)gl_clampi(gl_ftoi_round(ctx->rasterColor[0] * 255.0f), 0, 255) << 16) |
              ((uint32_t)gl_clampi(gl_ftoi_round(ctx->rasterColor[1] * 255.0f), 0, 255) <<  8) |
              ((uint32_t)gl_clampi(gl_ftoi_round(ctx->rasterColor[2] * 255.0f), 0, 255));
        nBytes = (w + 7) >> 3;
        for (row = 0; row < h; row++) {
            int32_t dy = ctx->fb.height - 1 - (by0 + row);
            const uint8_t *sRow;
            uint32_t *dRow;
            int32_t bi;
            if (dy < ctx->fb.clipT || dy >= ctx->fb.clipB) continue;
            sRow = bits + (size_t)(uint32_t)row * (size_t)srcRowBytes;
            dRow = ctx->fb.color + (size_t)(uint32_t)dy * (size_t)ctx->fb.width;
            for (bi = 0; bi < nBytes; bi++) {
                uint8_t b = sRow[bi];
                int32_t pxBase = bx0 + (bi << 3);
                int bit;
                if (b == 0u) continue;
                for (bit = 0; bit < 8; bit++) {
                    int32_t dx = pxBase + bit;
                    if (dx >= bx0 + w) break;
                    if (dx >= ctx->fb.clipL && dx < ctx->fb.clipR &&
                        (b & (uint8_t)(0x80u >> bit)) != 0u) {
                        dRow[dx] = col;
                    }
                }
            }
        }
        if (ctx->enableProfile) {
            ctx->profTscBitmap += (gl_rdtsc() - t0);
        }
        ctx->fbDirty = 1;
    }
    ctx->rasterPos[0] += xm;
    ctx->rasterPos[1] += ym;
}

static void APIENTRY gl_impl_Bitmap(
    GLsizei w, GLsizei h,
    GLfloat xo, GLfloat yo,
    GLfloat xm, GLfloat ym,
    const GLubyte *bitmap)
{
    IGFXGL_CTX *ctx = C();
    uint32_t rowBits, align, srcRowBytes = 0u, dstRowBytes = 0u;
    if (!ctx) return;
    if (w > 0 && h > 0) {
        rowBits = (ctx->unpackRowLength > 0) ? (uint32_t)ctx->unpackRowLength : (uint32_t)w;
        align = (uint32_t)((ctx->unpackAlignment > 0) ? ctx->unpackAlignment : 1);
        srcRowBytes = (((rowBits + 7u) >> 3) + align - 1u) & ~(align - 1u);
        dstRowBytes = ((uint32_t)w + 7u) >> 3;
    }
    if (ctx->recordingList != 0u) {
        IGFXGL_DL_CMD cmd;
        gl_zero(&cmd, sizeof(cmd));
        cmd.op = DL_OP_BITMAP;
        cmd.u0 = (uint32_t)((w > 0) ? w : 0);
        cmd.u1 = (uint32_t)((h > 0) ? h : 0);
        cmd.f[0] = xo; cmd.f[1] = yo; cmd.f[2] = xm; cmd.f[3] = ym;
        cmd.bitmapRowBytes = dstRowBytes;
        if (w > 0 && h > 0 && bitmap && dstRowBytes > 0u) {
            uint8_t *copy = (uint8_t *)gl_alloc((size_t)dstRowBytes * (size_t)(uint32_t)h);
            if (copy) {
                uint32_t row;
                for (row = 0u; row < (uint32_t)h; row++) {
                    gl_copy(copy + (size_t)row * (size_t)dstRowBytes,
                            bitmap + (size_t)row * (size_t)srcRowBytes,
                            dstRowBytes);
                }
                cmd.bitmapData = copy;
            }
        }
        gl_dl_push(ctx, &cmd);
        if (!ctx->recordingExecute) return;
    }
    gl_draw_bitmap_packed(ctx, w, h, xo, yo, xm, ym, bitmap, srcRowBytes);
}

static void gl_dl_build_mat_quads(IGFXGL_CTX *ctx, IGFXGL_DISPLAY_LIST *dl);
static void gl_dl_build_state_tris(IGFXGL_CTX *ctx, IGFXGL_DISPLAY_LIST *dl);

static void gl_exec_dl_cmd(IGFXGL_CTX *ctx, const IGFXGL_DL_CMD *c) {
    const int doProf = ctx->enableProfile;
    int timeOther = doProf && (c->op != DL_OP_PRIM && c->op != DL_OP_MAT_QUADS &&
                               c->op != DL_OP_STATE_TRIS &&
                               c->op != DL_OP_CALL_LIST && c->op != DL_OP_BITMAP);
    uint64_t tOther0 = timeOther ? gl_rdtsc() : 0u;
    switch (c->op) {
    case DL_OP_STATE_TRIS: {
        uint64_t f0 = doProf ? ctx->profTscFlush : 0u;
        uint64_t t0 = doProf ? gl_rdtsc() : 0u;
        igfxgl_mt_submit_state_tris(ctx, c->stateTris, c->stateTriIdx, c->stateTriIdx8, c->stateTriCount,
                                    c->matTable, c->matCount,
                                    c->triStates, c->triStateCount,
                                    c->stateTriPos, c->stateTriPosCount,
                                    c->stateTriClusters, c->stateTriClusterCount,
                                    c->hasBbox ? c->bboxMin : NULL,
                                    c->hasBbox ? c->bboxMax : NULL);
        gl_update_vert_mask(ctx);
        if (doProf) {
            uint64_t dt = gl_rdtsc() - t0;
            uint64_t df = ctx->profTscFlush - f0;
            ctx->profTscDlTri += (dt > df) ? (dt - df) : 0u;
        }
        break;
    }
    case DL_OP_MAT_QUADS: {
        uint64_t f0 = doProf ? ctx->profTscFlush : 0u;
        uint64_t t0 = doProf ? gl_rdtsc() : 0u;
        igfxgl_mt_submit_mat_quads(ctx, c->matQuads, c->matQuadCount,
                                   c->matTable, c->matCount,
                                   c->matTexIds, c->matTexCount,
                                   c->matLastTexId, (int)c->matHasTexBind,
                                   c->hasBbox ? c->bboxMin : NULL,
                                   c->hasBbox ? c->bboxMax : NULL);
        if (doProf) {
            uint64_t dt = gl_rdtsc() - t0;
            uint64_t df = ctx->profTscFlush - f0;
            ctx->profTscDlPrim += (dt > df) ? (dt - df) : 0u;
        }
        break;
    }
    case DL_OP_PRIM: {
        if (c->u0 == GL_LINES && c->lineVerts && c->lineIndices &&
            c->lineIndexCount >= 2u && !ctx->pipeline.lightingEnable &&
            !ctx->pipeline.directFb) {
            if (c->lineIndexCount > ctx->pipeline.statMaxBatchVerts) {
                ctx->pipeline.statMaxBatchVerts = c->lineIndexCount;
            }
            if (ctx->pipeline.fogEnable) ctx->pipeline.statSubFog++;
            ctx->pipeline.statModeLine++;
            ctx->pipeline.statLineVertsTotal += c->lineIndexCount;
            ctx->pipeline.statLineVertsUnique += c->lineVertCount;
            gl_update_clip(ctx);
            igfxgl_mt_submit_indexed_lines(ctx, c->lineVerts, c->lineVertCount,
                                           c->lineIndices, c->linePairs, c->lineIndexCount >> 1);
            break;
        }
        {
            uint64_t f0 = doProf ? ctx->profTscFlush : 0u;
            uint64_t t0 = doProf ? gl_rdtsc() : 0u;
            uint32_t prevDirect;
            if (ctx->pipeline.deferLineCmdCount > 0u) {
                igfxgl_mt_flush_deferred_lines(ctx);
            }
            prevDirect = ctx->pipeline.statDirectPrims;
            igfxgl_pipeline_submit_prim(&ctx->pipeline, &ctx->fb, c->u0, c->verts, c->vertCount);
            if (ctx->pipeline.statDirectPrims != prevDirect) ctx->fbDirty = 1;
            if (doProf) {
                uint64_t dt = gl_rdtsc() - t0;
                uint64_t df = ctx->profTscFlush - f0;
                uint64_t sub = (dt > df) ? (dt - df) : 0u;
                if (c->u0 == GL_TRIANGLES) ctx->profTscDlTri += sub;
                else                       ctx->profTscDlPrim += sub;
            }
        }
        break;
    }
    case DL_OP_BITMAP:
        gl_draw_bitmap_packed(ctx, (GLsizei)c->u0, (GLsizei)c->u1,
                              c->f[0], c->f[1], c->f[2], c->f[3],
                              c->bitmapData, c->bitmapRowBytes);
        break;
    case DL_OP_MATRIX_MODE:   gl_impl_MatrixMode(c->u0); break;
    case DL_OP_PUSH_MATRIX:   gl_impl_PushMatrix(); break;
    case DL_OP_POP_MATRIX:    gl_impl_PopMatrix(); break;
    case DL_OP_LOAD_IDENTITY: gl_impl_LoadIdentity(); break;
    case DL_OP_LOAD_MATRIX:   gl_impl_LoadMatrixf(c->f); break;
    case DL_OP_MULT_MATRIX:   gl_impl_MultMatrixf(c->f); break;
    case DL_OP_TRANSLATE:     gl_impl_Translatef(c->f[0], c->f[1], c->f[2]); break;
    case DL_OP_ROTATE:        gl_impl_Rotatef(c->f[0], c->f[1], c->f[2], c->f[3]); break;
    case DL_OP_SCALE:         gl_impl_Scalef(c->f[0], c->f[1], c->f[2]); break;
    case DL_OP_BIND_TEXTURE:  gl_impl_BindTexture(c->u0, c->u1); break;
    case DL_OP_ENABLE:        gl_impl_Enable(c->u0); break;
    case DL_OP_DISABLE:       gl_impl_Disable(c->u0); break;
    case DL_OP_COLOR4:        gl_impl_Color4f(c->f[0], c->f[1], c->f[2], c->f[3]); break;
    case DL_OP_NORMAL3:       gl_impl_Normal3f(c->f[0], c->f[1], c->f[2]); break;
    case DL_OP_TEXCOORD4:     gl_impl_TexCoord4f(c->f[0], c->f[1], c->f[2], c->f[3]); break;
    case DL_OP_MATERIAL_FV: {
        int ch = 0;
        if (c->u0 == GL_FRONT || c->u0 == GL_FRONT_AND_BACK) {
            ch |= gl_apply_mat(&ctx->pipeline.matFront, c->u1, c->f);
        }
        if (c->u0 == GL_BACK || c->u0 == GL_FRONT_AND_BACK) {
            ch |= gl_apply_mat(&ctx->pipeline.matBack, c->u1, c->f);
        }
        if (ch) ctx->pipeline.lightsDirty = 1;
        break;
    }
    case DL_OP_LIGHT_FV:      gl_impl_Lightfv(c->u0, c->u1, c->f); break;
    case DL_OP_BLEND_FUNC:    gl_impl_BlendFunc(c->u0, c->u1); break;
    case DL_OP_DEPTH_FUNC:    gl_impl_DepthFunc(c->u0); break;
    case DL_OP_DEPTH_MASK:    gl_impl_DepthMask((GLboolean)c->u0); break;
    case DL_OP_CULL_FACE:     gl_impl_CullFace(c->u0); break;
    case DL_OP_FRONT_FACE:    gl_impl_FrontFace(c->u0); break;
    case DL_OP_SHADE_MODEL:   gl_impl_ShadeModel(c->u0); break;
    case DL_OP_POLYGON_MODE:  gl_impl_PolygonMode(c->u0, c->u1); break;
    case DL_OP_CALL_LIST:     gl_impl_CallList(c->u0); break;
    default: break;
    }
    if (timeOther) {
        ctx->profTscDlOther += (gl_rdtsc() - tOther0);
    }
}

/* Display Lists */
static GLuint APIENTRY gl_impl_GenLists(GLsizei range) {
    IGFXGL_CTX *ctx = C();
    uint32_t i, run = 0u, start = 1u;
    if (!ctx || !ctx->shared || range <= 0) return 0u;
    EnterCriticalSection(&ctx->shared->cs);
    for (i = 1u; i < IGFXGL_MAX_LISTS; i++) {
        if (!ctx->shared->lists[i].inUse) {
            if (run == 0u) start = i;
            run++;
            if (run == (uint32_t)range) {
                uint32_t k;
                for (k = start; k < start + run; k++) {
                    ctx->shared->lists[k].inUse = 1;
                    ctx->shared->lists[k].count = 0u;
                }
                LeaveCriticalSection(&ctx->shared->cs);
                return start;
            }
        } else {
            run = 0u;
        }
    }
    LeaveCriticalSection(&ctx->shared->cs);
    return 0u;
}
static void APIENTRY gl_impl_DeleteLists(GLuint list, GLsizei range) {
    IGFXGL_CTX *ctx = C();
    uint32_t i;
    if (!ctx || !ctx->shared || range <= 0) return;
    if (ctx->pipeline.deferLineCmdCount > 0u) {
        igfxgl_mt_flush_deferred_lines(ctx);
    }
    EnterCriticalSection(&ctx->shared->cs);
    for (i = list; i < list + (uint32_t)range && i < IGFXGL_MAX_LISTS; i++) {
        gl_free_dl(&ctx->shared->lists[i]);
    }
    LeaveCriticalSection(&ctx->shared->cs);
}
static void APIENTRY gl_impl_NewList(GLuint list, GLenum mode) {
    IGFXGL_CTX *ctx = C();
    if (!ctx || !ctx->shared || list == 0u || list >= IGFXGL_MAX_LISTS) return;
    if (ctx->pipeline.deferLineCmdCount > 0u) {
        igfxgl_mt_flush_deferred_lines(ctx);
    }
    EnterCriticalSection(&ctx->shared->cs);
    gl_free_dl(&ctx->shared->lists[list]);
    ctx->shared->lists[list].inUse = 1;
    LeaveCriticalSection(&ctx->shared->cs);
    ctx->recordingList = list;
    ctx->recordingExecute = (mode == GL_COMPILE_AND_EXECUTE);
}
static int gl_dl_mode_coalescable(uint32_t mode, uint32_t vertCount) {
    if (vertCount == 0u) return 0;
    switch (mode) {
    case GL_POINTS:         return 1;
    case GL_LINES:          return ((vertCount % 2u) == 0u);
    case GL_TRIANGLES:      return ((vertCount % 3u) == 0u);
    case GL_QUADS:          return ((vertCount % 4u) == 0u);
    case IGFXGL_LINE_LOOP3: return ((vertCount % 3u) == 0u);
    default:                return 0;
    }
}

static void gl_dl_build_indexed_lines(IGFXGL_DL_CMD *c);
static void gl_dl_build_mat_quads(IGFXGL_CTX *ctx, IGFXGL_DISPLAY_LIST *dl);

static void gl_optimize_dl(IGFXGL_CTX *ctx, IGFXGL_DISPLAY_LIST *dl) {
    uint32_t i, outCount = 0u;
    if (!dl || !dl->cmds || dl->count == 0u) return;

    /* Pass 1: normalize variable-length primitives into coalescable fixed-size modes */
    for (i = 0u; i < dl->count; i++) {
        IGFXGL_DL_CMD *c = &dl->cmds[i];
        uint32_t n = c->vertCount;
        if (c->op != DL_OP_PRIM || !c->verts || n == 0u) continue;
        if (c->u0 == GL_LINE_STRIP && n >= 2u) {
            if (n == 2u) {
                c->u0 = GL_LINES;
            } else {
                uint32_t outN = (n - 1u) * 2u, k;
                IGFXGL_VERT *ev = (IGFXGL_VERT *)gl_alloc((size_t)outN * sizeof(IGFXGL_VERT));
                if (ev) {
                    for (k = 0u; k + 1u < n; k++) {
                        ev[k * 2u]      = c->verts[k];
                        ev[k * 2u + 1u] = c->verts[k + 1u];
                    }
                    gl_free(c->verts);
                    c->verts = ev;
                    c->vertCount = outN;
                    c->u0 = GL_LINES;
                }
            }
        } else if (c->u0 == GL_LINE_LOOP && n == 3u) {
            c->u0 = IGFXGL_LINE_LOOP3;
        } else if (c->u0 == GL_LINE_LOOP && n >= 4u) {
            uint32_t outN = n * 2u, k;
            IGFXGL_VERT *ev = (IGFXGL_VERT *)gl_alloc((size_t)outN * sizeof(IGFXGL_VERT));
            if (ev) {
                for (k = 0u; k < n; k++) {
                    ev[k * 2u]      = c->verts[k];
                    ev[k * 2u + 1u] = c->verts[(k + 1u == n) ? 0u : (k + 1u)];
                }
                gl_free(c->verts);
                c->verts = ev;
                c->vertCount = outN;
                c->u0 = GL_LINES;
            }
        } else if (c->u0 == GL_POLYGON && n == 3u) {
            c->u0 = GL_TRIANGLES;
        } else if (c->u0 == GL_POLYGON && n == 4u) {
            c->u0 = GL_QUADS;
        } else if ((c->u0 == GL_POLYGON && n >= 5u) || (c->u0 == GL_TRIANGLE_FAN && n >= 3u)) {
            uint32_t outN = (n - 2u) * 3u, k, o = 0u;
            IGFXGL_VERT *ev = (IGFXGL_VERT *)gl_alloc((size_t)outN * sizeof(IGFXGL_VERT));
            if (ev) {
                for (k = 1u; k + 1u < n; k++) {
                    ev[o++] = c->verts[0];
                    ev[o++] = c->verts[k];
                    ev[o++] = c->verts[k + 1u];
                }
                gl_free(c->verts);
                c->verts = ev;
                c->vertCount = outN;
                c->u0 = GL_TRIANGLES;
            }
        } else if (c->u0 == GL_TRIANGLE_STRIP && n >= 3u) {
            uint32_t outN = (n - 2u) * 3u, k, o = 0u;
            IGFXGL_VERT *ev = (IGFXGL_VERT *)gl_alloc((size_t)outN * sizeof(IGFXGL_VERT));
            if (ev) {
                for (k = 0u; k + 2u < n; k++) {
                    if ((k & 1u) == 0u) {
                        ev[o++] = c->verts[k];
                        ev[o++] = c->verts[k + 1u];
                    } else {
                        ev[o++] = c->verts[k + 1u];
                        ev[o++] = c->verts[k];
                    }
                    ev[o++] = c->verts[k + 2u];
                }
                gl_free(c->verts);
                c->verts = ev;
                c->vertCount = outN;
                c->u0 = GL_TRIANGLES;
            }
        } else if (c->u0 == GL_QUAD_STRIP && n >= 4u) {
            uint32_t pairs = (n - 2u) / 2u;
            uint32_t outN = pairs * 6u, k, o = 0u;
            IGFXGL_VERT *ev = (IGFXGL_VERT *)gl_alloc((size_t)outN * sizeof(IGFXGL_VERT));
            if (ev) {
                for (k = 2u; k + 1u < n; k += 2u) {
                    ev[o++] = c->verts[k - 2u];
                    ev[o++] = c->verts[k - 1u];
                    ev[o++] = c->verts[k + 1u];
                    ev[o++] = c->verts[k - 2u];
                    ev[o++] = c->verts[k + 1u];
                    ev[o++] = c->verts[k];
                }
                gl_free(c->verts);
                c->verts = ev;
                c->vertCount = outN;
                c->u0 = GL_TRIANGLES;
            }
        }
    }

    /* Pass 2: coalesce runs of matching coalescable DL_OP_PRIM commands */
    i = 0u;
    while (i < dl->count) {
        IGFXGL_DL_CMD *c = &dl->cmds[i];
        if (c->op == DL_OP_PRIM && c->verts && gl_dl_mode_coalescable(c->u0, c->vertCount)) {
            uint32_t mode = c->u0;
            uint32_t j = i;
            uint32_t primInRun = 0u;
            uint32_t totalVerts = 0u;
            int hasCol = 0, hasNorm = 0, hasTex = 0;
            IGFXGL_DL_CMD lastCol, lastNorm, lastTex;
            gl_zero(&lastCol, sizeof(lastCol));
            gl_zero(&lastNorm, sizeof(lastNorm));
            gl_zero(&lastTex, sizeof(lastTex));

            while (j < dl->count) {
                const IGFXGL_DL_CMD *cur = &dl->cmds[j];
                if (cur->op == DL_OP_PRIM && cur->verts &&
                    cur->u0 == mode && gl_dl_mode_coalescable(mode, cur->vertCount)) {
                    totalVerts += cur->vertCount;
                    primInRun++;
                } else if (cur->op == DL_OP_COLOR4) {
                    lastCol = *cur;
                    hasCol = 1;
                } else if (cur->op == DL_OP_NORMAL3) {
                    lastNorm = *cur;
                    hasNorm = 1;
                } else if (cur->op == DL_OP_TEXCOORD4) {
                    lastTex = *cur;
                    hasTex = 1;
                } else {
                    if (ctx) {
                        ctx->profDlBreakOp = cur->op;
                        ctx->profDlBreakCnt++;
                    }
                    break;
                }
                j++;
            }

            if (primInRun >= 2u && totalVerts > 0u) {
                IGFXGL_VERT *merged = (IGFXGL_VERT *)gl_alloc((size_t)totalVerts * sizeof(IGFXGL_VERT));
                if (merged) {
                    uint32_t k, off = 0u;
                    IGFXGL_DL_CMD mcmd;
                    for (k = i; k < j; k++) {
                        IGFXGL_DL_CMD *cur = &dl->cmds[k];
                        if (cur->op == DL_OP_PRIM && cur->verts) {
                            gl_copy(merged + off, cur->verts,
                                    (size_t)cur->vertCount * sizeof(IGFXGL_VERT));
                            off += cur->vertCount;
                            gl_free(cur->verts);
                            cur->verts = NULL;
                        }
                    }
                    gl_zero(&mcmd, sizeof(mcmd));
                    mcmd.op = DL_OP_PRIM;
                    mcmd.u0 = mode;
                    mcmd.verts = merged;
                    mcmd.vertCount = totalVerts;
                    dl->cmds[outCount++] = mcmd;
                    if (hasCol)  dl->cmds[outCount++] = lastCol;
                    if (hasNorm) dl->cmds[outCount++] = lastNorm;
                    if (hasTex)  dl->cmds[outCount++] = lastTex;
                    if (ctx) ctx->profDlCoalesced += (primInRun - 1u);
                    i = j;
                    continue;
                }
            }

            while (i < j) {
                dl->cmds[outCount++] = dl->cmds[i++];
            }
            continue;
        }
        dl->cmds[outCount++] = dl->cmds[i++];
    }
    dl->count = outCount;

    /* Pass 2B: coalesce (DL_OP_MATERIAL_FV*, DL_OP_PRIM(GL_QUADS)) runs into DL_OP_MAT_QUADS */
    gl_dl_build_mat_quads(ctx, dl);

    /* Pass 2C: coalesce (state/material, DL_OP_PRIM(GL_TRIANGLES)) runs into DL_OP_STATE_TRIS */
    gl_dl_build_state_tris(ctx, dl);

    /* Pass 3: deduplicate large GL_LINES commands into 16-byte indexed vertex buffers */
    for (i = 0u; i < dl->count; i++) {
        IGFXGL_DL_CMD *c = &dl->cmds[i];
        if (c->op == DL_OP_PRIM && c->u0 == GL_LINES && c->verts && c->vertCount >= 512u) {
            gl_dl_build_indexed_lines(c);
        }
    }
}

static void gl_dl_apply_mat_raw(IGFXGL_MATERIAL *m, uint8_t *ioMask, GLenum pname, const GLfloat *params) {
    switch (pname) {
    case GL_AMBIENT:
        gl_copy(m->ambient, params, 4 * sizeof(float));
        *ioMask |= IGFXGL_MATM_AMBIENT;
        break;
    case GL_DIFFUSE:
        gl_copy(m->diffuse, params, 4 * sizeof(float));
        *ioMask |= IGFXGL_MATM_DIFFUSE;
        break;
    case GL_AMBIENT_AND_DIFFUSE:
        gl_copy(m->ambient, params, 4 * sizeof(float));
        gl_copy(m->diffuse, params, 4 * sizeof(float));
        *ioMask |= (IGFXGL_MATM_AMBIENT | IGFXGL_MATM_DIFFUSE);
        break;
    case GL_SPECULAR:
        gl_copy(m->specular, params, 4 * sizeof(float));
        *ioMask |= IGFXGL_MATM_SPECULAR;
        break;
    case GL_EMISSION:
        gl_copy(m->emission, params, 4 * sizeof(float));
        *ioMask |= IGFXGL_MATM_EMISSION;
        break;
    case GL_SHININESS:
        m->shininess = gl_clampf(params[0], 0.0f, 128.0f);
        *ioMask |= IGFXGL_MATM_SHININESS;
        break;
    default:
        break;
    }
}

static __inline uint32_t gl_dl_f2u8(float x);
static __inline uint32_t gl_dl_pack_bgra_f(const float c[4]);

static int gl_dl_quads_ok(const IGFXGL_DL_CMD *c) {
    uint32_t k;
    if (c->op != DL_OP_PRIM || c->u0 != GL_QUADS || !c->verts ||
        c->vertCount < 4u || (c->vertCount & 3u) != 0u) {
        return 0;
    }
    for (k = 0u; k < c->vertCount; k++) {
        if (c->verts[k].pos[3] != 1.0f) return 0;
        if (c->verts[k].tex[0][3] != 0.0f && c->verts[k].tex[0][3] != 1.0f) return 0;
    }
    return 1;
}

static void gl_dl_build_mat_quads(IGFXGL_CTX *ctx, IGFXGL_DISPLAY_LIST *dl) {
    uint32_t i = 0u, outCount = 0u;
    while (i < dl->count) {
        IGFXGL_DL_CMD *c = &dl->cmds[i];
        if (c->op == DL_OP_MATERIAL_FV ||
            (c->op == DL_OP_BIND_TEXTURE && c->u0 == GL_TEXTURE_2D) ||
            gl_dl_quads_ok(c)) {
            uint32_t j = i, totalQuads = 0u, matCmds = 0u, texCmds = 0u, primCmds = 0u;
            uint32_t seenTex[IGFXGL_MAT_QUAD_MAX_TEX];
            uint32_t seenTexCount = 0u;
            int hasTexBind = 0, needInheritTex = 0;
            int hasCol = 0, hasNorm = 0, hasTex = 0;
            IGFXGL_DL_CMD lastCol, lastNorm, lastTex;
            gl_zero(&lastCol, sizeof(lastCol));
            gl_zero(&lastNorm, sizeof(lastNorm));
            gl_zero(&lastTex, sizeof(lastTex));
            while (j < dl->count) {
                const IGFXGL_DL_CMD *cur = &dl->cmds[j];
                if (cur->op == DL_OP_MATERIAL_FV) {
                    matCmds++;
                } else if (cur->op == DL_OP_BIND_TEXTURE && cur->u0 == GL_TEXTURE_2D) {
                    uint32_t ti;
                    int found = 0;
                    for (ti = 0u; ti < seenTexCount; ti++) {
                        if (seenTex[ti] == cur->u1) { found = 1; break; }
                    }
                    if (!found) {
                        if (seenTexCount + (uint32_t)needInheritTex >= IGFXGL_MAT_QUAD_MAX_TEX) {
                            break;
                        }
                        seenTex[seenTexCount++] = cur->u1;
                    }
                    hasTexBind = 1;
                    texCmds++;
                } else if (gl_dl_quads_ok(cur)) {
                    if (!hasTexBind && !needInheritTex) {
                        if (seenTexCount + 1u > IGFXGL_MAT_QUAD_MAX_TEX) {
                            break;
                        }
                        needInheritTex = 1;
                    }
                    totalQuads += (cur->vertCount >> 2);
                    primCmds++;
                } else if (cur->op == DL_OP_COLOR4) {
                    lastCol = *cur; hasCol = 1;
                } else if (cur->op == DL_OP_NORMAL3) {
                    lastNorm = *cur; hasNorm = 1;
                } else if (cur->op == DL_OP_TEXCOORD4) {
                    lastTex = *cur; hasTex = 1;
                } else {
                    break;
                }
                j++;
            }
            if (totalQuads >= 32u && primCmds >= 1u &&
                (matCmds >= 1u || texCmds >= 1u || primCmds >= 2u)) {
                uint32_t texTotal = seenTexCount + (uint32_t)needInheritTex;
                IGFXGL_DL_MAT_QUAD *mq = (IGFXGL_DL_MAT_QUAD *)gl_alloc(
                    (size_t)totalQuads * sizeof(IGFXGL_DL_MAT_QUAD));
                IGFXGL_DL_MAT_ENTRY *mt = (IGFXGL_DL_MAT_ENTRY *)gl_alloc(
                    (size_t)(matCmds + 3u) * sizeof(IGFXGL_DL_MAT_ENTRY));
                uint32_t *texTable = (uint32_t *)gl_alloc(
                    (size_t)texTotal * sizeof(uint32_t));
                if (mq && mt && texTable) {
                    IGFXGL_MATERIAL curFront, curBack;
                    uint8_t frontMask = 0u, backMask = 0u;
                    uint32_t matCount = 0u, qi = 0u, k;
                    uint32_t curTexIdx = 0u, curLastTexId = 0u;
                    int curHasTexBind = 0;
                    int frontDirty = 1;
                    int bboxInit = 0;
                    float bmin[3] = { 0.0f, 0.0f, 0.0f };
                    float bmax[3] = { 0.0f, 0.0f, 0.0f };
                    IGFXGL_DL_CMD mcmd;
                    if (needInheritTex) {
                        texTable[0] = 0xFFFFFFFFu;
                        for (k = 0u; k < seenTexCount; k++) texTable[k + 1u] = seenTex[k];
                    } else {
                        for (k = 0u; k < seenTexCount; k++) texTable[k] = seenTex[k];
                    }
                    gl_zero(&curFront, sizeof(curFront));
                    gl_zero(&curBack, sizeof(curBack));
                    for (k = i; k < j; k++) {
                        IGFXGL_DL_CMD *cur = &dl->cmds[k];
                        if (cur->op == DL_OP_MATERIAL_FV) {
                            if (cur->u0 == GL_FRONT || cur->u0 == GL_FRONT_AND_BACK) {
                                gl_dl_apply_mat_raw(&curFront, &frontMask, cur->u1, cur->f);
                                frontDirty = 1;
                            }
                            if (cur->u0 == GL_BACK || cur->u0 == GL_FRONT_AND_BACK) {
                                gl_dl_apply_mat_raw(&curBack, &backMask, cur->u1, cur->f);
                            }
                        } else if (cur->op == DL_OP_BIND_TEXTURE && cur->u0 == GL_TEXTURE_2D) {
                            uint32_t ti;
                            for (ti = 0u; ti < texTotal; ti++) {
                                if (texTable[ti] == cur->u1) { curTexIdx = ti; break; }
                            }
                            curLastTexId = cur->u1;
                            curHasTexBind = 1;
                        } else if (cur->op == DL_OP_PRIM && cur->verts) {
                            uint32_t nq = cur->vertCount >> 2, qn;
                            uint32_t curMatIdx;
                            if (frontDirty || matCount == 0u) {
                                mt[matCount].mat = curFront;
                                mt[matCount].mask = frontMask;
                                mt[matCount].pad[0] = mt[matCount].pad[1] = mt[matCount].pad[2] = 0u;
                                matCount++;
                                frontDirty = 0;
                            }
                            curMatIdx = matCount - 1u;
                            for (qn = 0u; qn < nq; qn++) {
                                const IGFXGL_VERT *src = cur->verts + qn * 4u;
                                IGFXGL_DL_MAT_QUAD *dst = &mq[qi++];
                                int vi;
                                for (vi = 0; vi < 4; vi++) {
                                    float px = src[vi].pos[0], py = src[vi].pos[1], pz = src[vi].pos[2];
                                    dst->v[vi].x = px;
                                    dst->v[vi].y = py;
                                    dst->v[vi].z = pz;
                                    dst->v[vi].nx = src[vi].normal[0];
                                    dst->v[vi].ny = src[vi].normal[1];
                                    dst->v[vi].nz = src[vi].normal[2];
                                    dst->v[vi].s = src[vi].tex[0][0];
                                    dst->v[vi].t = src[vi].tex[0][1];
                                    dst->v[vi].color = gl_dl_pack_bgra_f(src[vi].color);
                                    if (!bboxInit) {
                                        bmin[0] = bmax[0] = px;
                                        bmin[1] = bmax[1] = py;
                                        bmin[2] = bmax[2] = pz;
                                        bboxInit = 1;
                                    } else {
                                        if (px < bmin[0]) bmin[0] = px; else if (px > bmax[0]) bmax[0] = px;
                                        if (py < bmin[1]) bmin[1] = py; else if (py > bmax[1]) bmax[1] = py;
                                        if (pz < bmin[2]) bmin[2] = pz; else if (pz > bmax[2]) bmax[2] = pz;
                                    }
                                }
                                dst->matIdx = curMatIdx;
                                dst->texIdx = curTexIdx;
                                dst->flags = (src[0].normal[0] == src[1].normal[0] &&
                                              src[0].normal[1] == src[1].normal[1] &&
                                              src[0].normal[2] == src[1].normal[2] &&
                                              src[0].normal[0] == src[2].normal[0] &&
                                              src[0].normal[1] == src[2].normal[1] &&
                                              src[0].normal[2] == src[2].normal[2] &&
                                              src[0].normal[0] == src[3].normal[0] &&
                                              src[0].normal[1] == src[3].normal[1] &&
                                              src[0].normal[2] == src[3].normal[2]) ? 1u : 0u;
                            }
                            gl_free(cur->verts);
                            cur->verts = NULL;
                        }
                    }
                    mt[matCount].mat = curFront;
                    mt[matCount].mask = frontMask;
                    mt[matCount].pad[0] = mt[matCount].pad[1] = mt[matCount].pad[2] = 0u;
                    mt[matCount + 1u].mat = curBack;
                    mt[matCount + 1u].mask = backMask;
                    mt[matCount + 1u].pad[0] = mt[matCount + 1u].pad[1] = mt[matCount + 1u].pad[2] = 0u;
                    gl_zero(&mcmd, sizeof(mcmd));
                    mcmd.op = DL_OP_MAT_QUADS;
                    mcmd.matQuads = mq;
                    mcmd.matQuadCount = qi;
                    mcmd.matTable = mt;
                    mcmd.matCount = matCount;
                    mcmd.matTexIds = texTable;
                    mcmd.matTexCount = texTotal;
                    mcmd.matLastTexId = curLastTexId;
                    mcmd.matHasTexBind = (uint8_t)curHasTexBind;
                    if (bboxInit) {
                        mcmd.bboxMin[0] = bmin[0]; mcmd.bboxMin[1] = bmin[1]; mcmd.bboxMin[2] = bmin[2];
                        mcmd.bboxMax[0] = bmax[0]; mcmd.bboxMax[1] = bmax[1]; mcmd.bboxMax[2] = bmax[2];
                        mcmd.hasBbox = 1u;
                    }
                    dl->cmds[outCount++] = mcmd;
                    if (hasCol)  dl->cmds[outCount++] = lastCol;
                    if (hasNorm) dl->cmds[outCount++] = lastNorm;
                    if (hasTex)  dl->cmds[outCount++] = lastTex;
                    if (ctx) ctx->profDlCoalesced += (primCmds + matCmds + texCmds - 1u);
                    i = j;
                    continue;
                }
                gl_free(mq);
                gl_free(mt);
                gl_free(texTable);
            }
            while (i < j) {
                dl->cmds[outCount++] = dl->cmds[i++];
            }
            continue;
        }
        dl->cmds[outCount++] = dl->cmds[i++];
    }
    dl->count = outCount;
}

static int gl_dl_tri_state_op_ok(const IGFXGL_DL_CMD *c) {
    if (c->op == DL_OP_MATERIAL_FV) return 1;
    if (c->op == DL_OP_BIND_TEXTURE && c->u0 == GL_TEXTURE_2D) return 1;
    if ((c->op == DL_OP_ENABLE || c->op == DL_OP_DISABLE) &&
        (c->u0 == GL_BLEND || c->u0 == GL_CULL_FACE || c->u0 == GL_TEXTURE_2D)) {
        return 1;
    }
    if (c->op == DL_OP_SHADE_MODEL && (c->u0 == GL_FLAT || c->u0 == GL_SMOOTH)) {
        return 1;
    }
    return 0;
}

static int gl_dl_tris_ok(const IGFXGL_DL_CMD *c) {
    uint32_t k;
    if (c->op != DL_OP_PRIM || c->u0 != GL_TRIANGLES || !c->verts ||
        c->vertCount < 3u || (c->vertCount % 3u) != 0u) {
        return 0;
    }
    for (k = 0u; k < c->vertCount; k++) {
        if (c->verts[k].pos[3] != 1.0f) return 0;
        if (c->verts[k].tex[0][3] != 0.0f && c->verts[k].tex[0][3] != 1.0f) return 0;
    }
    return 1;
}

static void gl_dl_apply_tri_state_cmd(IGFXGL_DL_TRI_STATE *st, const IGFXGL_DL_CMD *c) {
    if (c->op == DL_OP_BIND_TEXTURE && c->u0 == GL_TEXTURE_2D) {
        st->texId = c->u1;
    } else if (c->op == DL_OP_ENABLE) {
        if (c->u0 == GL_BLEND) st->blend = 2u;
        else if (c->u0 == GL_CULL_FACE) st->cull = 2u;
        else if (c->u0 == GL_TEXTURE_2D) st->tex2D = 2u;
    } else if (c->op == DL_OP_DISABLE) {
        if (c->u0 == GL_BLEND) st->blend = 1u;
        else if (c->u0 == GL_CULL_FACE) st->cull = 1u;
        else if (c->u0 == GL_TEXTURE_2D) st->tex2D = 1u;
    } else if (c->op == DL_OP_SHADE_MODEL) {
        if (c->u0 == GL_FLAT) st->shade = 1u;
        else if (c->u0 == GL_SMOOTH) st->shade = 2u;
    }
}

static int gl_dl_tri_state_eq(const IGFXGL_DL_TRI_STATE *a, const IGFXGL_DL_TRI_STATE *b) {
    return (a->texId == b->texId && a->blend == b->blend &&
            a->cull == b->cull && a->tex2D == b->tex2D && a->shade == b->shade);
}

static void gl_dl_build_state_tris(IGFXGL_CTX *ctx, IGFXGL_DISPLAY_LIST *dl) {
    uint32_t i = 0u, outCount = 0u;
    while (i < dl->count) {
        IGFXGL_DL_CMD *c = &dl->cmds[i];
        if (gl_dl_tri_state_op_ok(c) || gl_dl_tris_ok(c)) {
            uint32_t j = i, totalTris = 0u, matCmds = 0u, stateCmds = 0u, primCmds = 0u;
            IGFXGL_DL_TRI_STATE curSt;
            IGFXGL_DL_TRI_STATE seenSt[IGFXGL_STATE_TRI_MAX_STATES];
            uint32_t seenStCount = 0u;
            int hasCol = 0, hasNorm = 0, hasTex = 0;
            IGFXGL_DL_CMD lastCol, lastNorm, lastTex;
            curSt.texId = 0xFFFFFFFFu;
            curSt.blend = 0u; curSt.cull = 0u; curSt.tex2D = 0u; curSt.shade = 0u;
            gl_zero(&lastCol, sizeof(lastCol));
            gl_zero(&lastNorm, sizeof(lastNorm));
            gl_zero(&lastTex, sizeof(lastTex));
            while (j < dl->count) {
                const IGFXGL_DL_CMD *cur = &dl->cmds[j];
                if (cur->op == DL_OP_MATERIAL_FV) {
                    matCmds++;
                } else if (gl_dl_tri_state_op_ok(cur)) {
                    gl_dl_apply_tri_state_cmd(&curSt, cur);
                    stateCmds++;
                } else if (gl_dl_tris_ok(cur)) {
                    uint32_t si;
                    int found = 0;
                    for (si = 0u; si < seenStCount; si++) {
                        if (gl_dl_tri_state_eq(&seenSt[si], &curSt)) { found = 1; break; }
                    }
                    if (!found) {
                        if (seenStCount >= IGFXGL_STATE_TRI_MAX_STATES) {
                            break;
                        }
                        seenSt[seenStCount++] = curSt;
                    }
                    totalTris += (cur->vertCount / 3u);
                    primCmds++;
                } else if (cur->op == DL_OP_COLOR4) {
                    lastCol = *cur; hasCol = 1;
                } else if (cur->op == DL_OP_NORMAL3) {
                    lastNorm = *cur; hasNorm = 1;
                } else if (cur->op == DL_OP_TEXCOORD4) {
                    lastTex = *cur; hasTex = 1;
                } else {
                    break;
                }
                j++;
            }
            if (totalTris >= 16u && primCmds >= 1u && seenStCount >= 1u &&
                (matCmds >= 1u || stateCmds >= 1u || primCmds >= 2u)) {
                IGFXGL_DL_STATE_TRI *st = (IGFXGL_DL_STATE_TRI *)gl_alloc(
                    (size_t)totalTris * sizeof(IGFXGL_DL_STATE_TRI));
                IGFXGL_DL_MAT_ENTRY *mt = (IGFXGL_DL_MAT_ENTRY *)gl_alloc(
                    (size_t)(matCmds + 3u) * sizeof(IGFXGL_DL_MAT_ENTRY));
                IGFXGL_DL_TRI_STATE *stab = (IGFXGL_DL_TRI_STATE *)gl_alloc(
                    (size_t)(seenStCount + 1u) * sizeof(IGFXGL_DL_TRI_STATE));
                if (st && mt && stab) {
                    IGFXGL_MATERIAL curFront, curBack;
                    uint8_t frontMask = 0u, backMask = 0u;
                    uint32_t matCount = 0u, ti = 0u, k;
                    int frontDirty = 1;
                    int bboxInit = 0;
                    float bmin[3] = { 0.0f, 0.0f, 0.0f };
                    float bmax[3] = { 0.0f, 0.0f, 0.0f };
                    uint32_t htCap = 64u, htMask, posUnique = 0u;
                    IGFXGL_TRI_POS *posBuf = (IGFXGL_TRI_POS *)gl_alloc(
                        (size_t)totalTris * 3u * sizeof(IGFXGL_TRI_POS));
                    IGFXGL_STATE_TRI_IDX *triIdxBuf = NULL;
                    IGFXGL_STATE_TRI_IDX8 *triIdx8Buf = NULL;
                    uint32_t *ht = NULL;
                    IGFXGL_DL_CMD mcmd;
                    while (htCap < totalTris * 4u) {
                        if (htCap >= 0x10000000u) break;
                        htCap <<= 1;
                    }
                    htMask = htCap - 1u;
                    if (posBuf) {
                        ht = (uint32_t *)gl_alloc((size_t)htCap * sizeof(uint32_t));
                        if (ht) {
                            for (k = 0u; k < htCap; k++) ht[k] = 0xFFFFFFFFu;
                        } else {
                            gl_free(posBuf);
                            posBuf = NULL;
                        }
                    }
                    for (k = 0u; k < seenStCount; k++) stab[k] = seenSt[k];
                    curSt.texId = 0xFFFFFFFFu;
                    curSt.blend = 0u; curSt.cull = 0u; curSt.tex2D = 0u; curSt.shade = 0u;
                    gl_zero(&curFront, sizeof(curFront));
                    gl_zero(&curBack, sizeof(curBack));
                    for (k = i; k < j; k++) {
                        IGFXGL_DL_CMD *cur = &dl->cmds[k];
                        if (cur->op == DL_OP_MATERIAL_FV) {
                            if (cur->u0 == GL_FRONT || cur->u0 == GL_FRONT_AND_BACK) {
                                gl_dl_apply_mat_raw(&curFront, &frontMask, cur->u1, cur->f);
                                frontDirty = 1;
                            }
                            if (cur->u0 == GL_BACK || cur->u0 == GL_FRONT_AND_BACK) {
                                gl_dl_apply_mat_raw(&curBack, &backMask, cur->u1, cur->f);
                            }
                        } else if (gl_dl_tri_state_op_ok(cur)) {
                            gl_dl_apply_tri_state_cmd(&curSt, cur);
                        } else if (cur->op == DL_OP_PRIM && cur->verts) {
                            uint32_t nt = cur->vertCount / 3u, tn, si;
                            uint32_t curMatIdx, curStSlot = 0u;
                            if (frontDirty || matCount == 0u) {
                                mt[matCount].mat = curFront;
                                mt[matCount].mask = frontMask;
                                mt[matCount].pad[0] = mt[matCount].pad[1] = mt[matCount].pad[2] = 0u;
                                matCount++;
                                frontDirty = 0;
                            }
                            curMatIdx = matCount - 1u;
                            for (si = 0u; si < seenStCount; si++) {
                                if (gl_dl_tri_state_eq(&stab[si], &curSt)) { curStSlot = si; break; }
                            }
                            for (tn = 0u; tn < nt; tn++) {
                                const IGFXGL_VERT *src = cur->verts + tn * 3u;
                                IGFXGL_DL_STATE_TRI *dst = &st[ti++];
                                int vi;
                                for (vi = 0; vi < 3; vi++) {
                                    float px = src[vi].pos[0], py = src[vi].pos[1], pz = src[vi].pos[2];
                                    dst->v[vi].x = px;
                                    dst->v[vi].y = py;
                                    dst->v[vi].z = pz;
                                    dst->v[vi].nx = src[vi].normal[0];
                                    dst->v[vi].ny = src[vi].normal[1];
                                    dst->v[vi].nz = src[vi].normal[2];
                                    dst->v[vi].s = src[vi].tex[0][0];
                                    dst->v[vi].t = src[vi].tex[0][1];
                                    dst->v[vi].color = gl_dl_pack_bgra_f(src[vi].color);
                                    dst->posIdx[vi] = 0u;
                                    if (!bboxInit) {
                                        bmin[0] = bmax[0] = px;
                                        bmin[1] = bmax[1] = py;
                                        bmin[2] = bmax[2] = pz;
                                        bboxInit = 1;
                                    } else {
                                        if (px < bmin[0]) bmin[0] = px; else if (px > bmax[0]) bmax[0] = px;
                                        if (py < bmin[1]) bmin[1] = py; else if (py > bmax[1]) bmax[1] = py;
                                        if (pz < bmin[2]) bmin[2] = pz; else if (pz > bmax[2]) bmax[2] = pz;
                                    }
                                    if (posBuf && ht) {
                                        union { float f; uint32_t u; } ux, uy, uz;
                                        uint32_t bx, by, bz, h, slot, foundIdx = 0xFFFFFFFFu;
                                        ux.f = px; uy.f = py; uz.f = pz;
                                        bx = (ux.u & 0x7FFFFFFFu) ? ux.u : 0u;
                                        by = (uy.u & 0x7FFFFFFFu) ? uy.u : 0u;
                                        bz = (uz.u & 0x7FFFFFFFu) ? uz.u : 0u;
                                        h = (bx * 0x9E3779B1u) ^ (by * 0x85EBCA77u) ^ (bz * 0xC2B2AE3Du);
                                        h ^= (h >> 16);
                                        slot = h & htMask;
                                        for (;;) {
                                            uint32_t ent = ht[slot];
                                            if (ent == 0xFFFFFFFFu) {
                                                break;
                                            }
                                            {
                                                union { float f; uint32_t u; } ex, ey, ez;
                                                ex.f = posBuf[ent].x;
                                                ey.f = posBuf[ent].y;
                                                ez.f = posBuf[ent].z;
                                                if (((ex.u & 0x7FFFFFFFu) ? ex.u : 0u) == bx &&
                                                    ((ey.u & 0x7FFFFFFFu) ? ey.u : 0u) == by &&
                                                    ((ez.u & 0x7FFFFFFFu) ? ez.u : 0u) == bz) {
                                                    foundIdx = ent;
                                                    break;
                                                }
                                            }
                                            slot = (slot + 1u) & htMask;
                                        }
                                        if (foundIdx == 0xFFFFFFFFu) {
                                            foundIdx = posUnique++;
                                            posBuf[foundIdx].x = (bx == 0u) ? 0.0f : px;
                                            posBuf[foundIdx].y = (by == 0u) ? 0.0f : py;
                                            posBuf[foundIdx].z = (bz == 0u) ? 0.0f : pz;
                                            ht[slot] = foundIdx;
                                        }
                                        dst->posIdx[vi] = foundIdx;
                                    }
                                }
                                dst->matIdx = curMatIdx;
                                dst->stSlot = (uint16_t)curStSlot;
                                dst->flags = (uint16_t)((src[0].normal[0] == src[1].normal[0] &&
                                                         src[0].normal[1] == src[1].normal[1] &&
                                                         src[0].normal[2] == src[1].normal[2] &&
                                                         src[0].normal[0] == src[2].normal[0] &&
                                                         src[0].normal[1] == src[2].normal[1] &&
                                                         src[0].normal[2] == src[2].normal[2]) ? 1u : 0u);
                            }
                            gl_free(cur->verts);
                            cur->verts = NULL;
                        }
                    }
                    if (ht) { gl_free(ht); ht = NULL; }
                    if (posBuf && posUnique > 0u) {
                        IGFXGL_TRI_POS *shrunk = (IGFXGL_TRI_POS *)gl_realloc(
                            posBuf, (size_t)posUnique * sizeof(IGFXGL_TRI_POS));
                        if (shrunk) posBuf = shrunk;
                        if (posUnique <= 65535u && seenStCount <= 256u) {
                            triIdx8Buf = (IGFXGL_STATE_TRI_IDX8 *)gl_alloc(
                                (size_t)ti * sizeof(IGFXGL_STATE_TRI_IDX8));
                            if (triIdx8Buf) {
                                for (k = 0u; k < ti; k++) {
                                    triIdx8Buf[k].posIdx[0] = (uint16_t)st[k].posIdx[0];
                                    triIdx8Buf[k].posIdx[1] = (uint16_t)st[k].posIdx[1];
                                    triIdx8Buf[k].posIdx[2] = (uint16_t)st[k].posIdx[2];
                                    triIdx8Buf[k].stSlot = (uint8_t)st[k].stSlot;
                                    triIdx8Buf[k].flags = (uint8_t)st[k].flags;
                                }
                            }
                        } else {
                            triIdxBuf = (IGFXGL_STATE_TRI_IDX *)gl_alloc(
                                (size_t)ti * sizeof(IGFXGL_STATE_TRI_IDX));
                            if (triIdxBuf) {
                                for (k = 0u; k < ti; k++) {
                                    triIdxBuf[k].posIdx[0] = st[k].posIdx[0];
                                    triIdxBuf[k].posIdx[1] = st[k].posIdx[1];
                                    triIdxBuf[k].posIdx[2] = st[k].posIdx[2];
                                    triIdxBuf[k].stSlot = st[k].stSlot;
                                    triIdxBuf[k].flags = st[k].flags;
                                }
                            }
                        }
                    } else if (posBuf) {
                        gl_free(posBuf);
                        posBuf = NULL;
                    }
                    mt[matCount].mat = curFront;
                    mt[matCount].mask = frontMask;
                    mt[matCount].pad[0] = mt[matCount].pad[1] = mt[matCount].pad[2] = 0u;
                    mt[matCount + 1u].mat = curBack;
                    mt[matCount + 1u].mask = backMask;
                    mt[matCount + 1u].pad[0] = mt[matCount + 1u].pad[1] = mt[matCount + 1u].pad[2] = 0u;
                    stab[seenStCount] = curSt;
                    gl_zero(&mcmd, sizeof(mcmd));
                    mcmd.op = DL_OP_STATE_TRIS;
                    mcmd.stateTris = st;
                    mcmd.stateTriCount = ti;
                    mcmd.matTable = mt;
                    mcmd.matCount = matCount;
                    mcmd.triStates = stab;
                    mcmd.triStateCount = seenStCount;
                    mcmd.stateTriPos = posBuf;
                    mcmd.stateTriPosCount = posUnique;
                    mcmd.stateTriIdx = triIdxBuf;
                    mcmd.stateTriIdx8 = triIdx8Buf;
                    if (ti >= IGFXGL_TRI_CLUSTER_SIZE) {
                        uint32_t cCnt = (ti + IGFXGL_TRI_CLUSTER_SIZE - 1u) >> IGFXGL_TRI_CLUSTER_SHIFT;
                        IGFXGL_TRI_CLUSTER *clBuf = (IGFXGL_TRI_CLUSTER *)gl_alloc(
                            (size_t)cCnt * sizeof(IGFXGL_TRI_CLUSTER));
                        if (clBuf) {
                            uint32_t ci;
                            for (ci = 0u; ci < cCnt; ci++) {
                                uint32_t t0c = ci << IGFXGL_TRI_CLUSTER_SHIFT;
                                uint32_t t1c = t0c + IGFXGL_TRI_CLUSTER_SIZE;
                                uint32_t tk;
                                float cmin[3], cmax[3];
                                if (t1c > ti) t1c = ti;
                                cmin[0] = cmax[0] = st[t0c].v[0].x;
                                cmin[1] = cmax[1] = st[t0c].v[0].y;
                                cmin[2] = cmax[2] = st[t0c].v[0].z;
                                for (tk = t0c; tk < t1c; tk++) {
                                    int vk;
                                    for (vk = 0; vk < 3; vk++) {
                                        float px = st[tk].v[vk].x;
                                        float py = st[tk].v[vk].y;
                                        float pz = st[tk].v[vk].z;
                                        if (px < cmin[0]) cmin[0] = px; else if (px > cmax[0]) cmax[0] = px;
                                        if (py < cmin[1]) cmin[1] = py; else if (py > cmax[1]) cmax[1] = py;
                                        if (pz < cmin[2]) cmin[2] = pz; else if (pz > cmax[2]) cmax[2] = pz;
                                    }
                                }
                                clBuf[ci].bmin[0] = cmin[0]; clBuf[ci].bmin[1] = cmin[1]; clBuf[ci].bmin[2] = cmin[2];
                                clBuf[ci].bmax[0] = cmax[0]; clBuf[ci].bmax[1] = cmax[1]; clBuf[ci].bmax[2] = cmax[2];
                            }
                            mcmd.stateTriClusters = clBuf;
                            mcmd.stateTriClusterCount = cCnt;
                        }
                    }
                    if (bboxInit) {
                        mcmd.bboxMin[0] = bmin[0]; mcmd.bboxMin[1] = bmin[1]; mcmd.bboxMin[2] = bmin[2];
                        mcmd.bboxMax[0] = bmax[0]; mcmd.bboxMax[1] = bmax[1]; mcmd.bboxMax[2] = bmax[2];
                        mcmd.hasBbox = 1u;
                    }
                    dl->cmds[outCount++] = mcmd;
                    if (hasCol)  dl->cmds[outCount++] = lastCol;
                    if (hasNorm) dl->cmds[outCount++] = lastNorm;
                    if (hasTex)  dl->cmds[outCount++] = lastTex;
                    if (ctx) ctx->profDlCoalesced += (primCmds + matCmds + stateCmds - 1u);
                    i = j;
                    continue;
                }
                gl_free(st);
                gl_free(mt);
                gl_free(stab);
            }
            while (i < j) {
                dl->cmds[outCount++] = dl->cmds[i++];
            }
            continue;
        }
        dl->cmds[outCount++] = dl->cmds[i++];
    }
    dl->count = outCount;
}

static __inline uint32_t gl_dl_f2u8(float x) {
    int v = gl_ftoi_round(x * 255.0f);
    if (v < 0) return 0u;
    if (v > 255) return 255u;
    return (uint32_t)v;
}

static __inline uint32_t gl_dl_pack_bgra_f(const float c[4]) {
    return (gl_dl_f2u8(c[3]) << 24) |
           (gl_dl_f2u8(c[0]) << 16) |
           (gl_dl_f2u8(c[1]) <<  8) |
            gl_dl_f2u8(c[2]);
}

static __inline uint32_t gl_dl_f32_bits(float f) {
    uint32_t u;
    gl_copy(&u, &f, sizeof(u));
    return u;
}

static void gl_dl_build_indexed_lines(IGFXGL_DL_CMD *c) {
    uint32_t n = c->vertCount, k, htSize = 1024u, mask, uCount = 0u;
    uint32_t *ht = NULL, *idx = NULL;
    IGFXGL_LINE_VERT *uv = NULL;

    if (!c->verts || n < 512u || (n & 1u) != 0u || n > 0x10000000u) return;
    if (c->lineVerts || c->lineIndices) return;

    for (k = 0u; k < n; k++) {
        if (c->verts[k].pos[3] != 1.0f) return;
    }

    while (htSize < n * 2u) {
        if (htSize >= 0x40000000u) return;
        htSize <<= 1;
    }
    mask = htSize - 1u;
    ht = (uint32_t *)gl_alloc((size_t)htSize * sizeof(uint32_t));
    uv = (IGFXGL_LINE_VERT *)gl_alloc((size_t)n * sizeof(IGFXGL_LINE_VERT));
    idx = (uint32_t *)gl_alloc((size_t)n * sizeof(uint32_t));
    if (!ht || !uv || !idx) {
        gl_free(ht); gl_free(uv); gl_free(idx);
        return;
    }
    for (k = 0u; k < htSize; k++) ht[k] = 0xFFFFFFFFu;

    for (k = 0u; k < n; k++) {
        const IGFXGL_VERT *v = &c->verts[k];
        uint32_t xb = gl_dl_f32_bits(v->pos[0]);
        uint32_t yb = gl_dl_f32_bits(v->pos[1]);
        uint32_t zb = gl_dl_f32_bits(v->pos[2]);
        uint32_t col = gl_dl_pack_bgra_f(v->color);
        uint32_t h = ((xb * 2654435761u) ^ (yb * 2246822519u) ^
                      (zb * 3266489917u) ^ (col * 668265263u)) & mask;
        uint32_t slot;
        for (;;) {
            slot = ht[h];
            if (slot == 0xFFFFFFFFu) {
                slot = uCount++;
                uv[slot].x = v->pos[0];
                uv[slot].y = v->pos[1];
                uv[slot].z = v->pos[2];
                uv[slot].color = col;
                ht[h] = slot;
                break;
            }
            if (gl_dl_f32_bits(uv[slot].x) == xb &&
                gl_dl_f32_bits(uv[slot].y) == yb &&
                gl_dl_f32_bits(uv[slot].z) == zb &&
                uv[slot].color == col) {
                break;
            }
            h = (h + 1u) & mask;
        }
        idx[k] = slot;
    }

    gl_free(ht);
    if (uCount > 0u && uCount < n) {
        IGFXGL_LINE_VERT *shrunk = (IGFXGL_LINE_VERT *)gl_realloc(
            uv, (size_t)uCount * sizeof(IGFXGL_LINE_VERT));
        if (shrunk) uv = shrunk;
    }
    c->lineVerts = uv;
    c->lineVertCount = uCount;
    c->lineIndices = idx;
    c->lineIndexCount = n;
    if (uCount <= 32767u) {
        uint32_t nLines = n >> 1, li;
        uint32_t *pairs = (uint32_t *)gl_alloc((size_t)nLines * sizeof(uint32_t));
        if (pairs) {
            for (li = 0u; li < nLines; li++) {
                pairs[li] = idx[li * 2u] | (idx[li * 2u + 1u] << 15);
            }
            c->linePairs = pairs;
        }
    }
}

static void APIENTRY gl_impl_EndList(void) {
    IGFXGL_CTX *ctx = C();
    if (!ctx) return;
    if (ctx->shared && ctx->recordingList != 0u && ctx->recordingList < IGFXGL_MAX_LISTS) {
        gl_optimize_dl(ctx, &ctx->shared->lists[ctx->recordingList]);
    }
    ctx->recordingList = 0u;
    ctx->recordingExecute = 0;
}
static void APIENTRY gl_impl_CallList(GLuint list) {
    IGFXGL_CTX *ctx = C();
    uint32_t i;
    int topLevel = 0;
    uint64_t t0 = 0u, f0 = 0u, b0 = 0u;
    if (!ctx || !ctx->shared || list == 0u || list >= IGFXGL_MAX_LISTS) return;
    ctx->profCallList++;
    if (ctx->recordingList != 0u) {
        IGFXGL_DL_CMD cmd; gl_zero(&cmd, sizeof(cmd));
        cmd.op = DL_OP_CALL_LIST; cmd.u0 = list;
        gl_dl_push(ctx, &cmd);
        if (!ctx->recordingExecute) return;
    }
    if (ctx->listDepth >= 16) return;
    if (ctx->listDepth == 0 && ctx->enableProfile) {
        topLevel = 1;
        f0 = ctx->profTscFlush;
        b0 = ctx->profTscBitmap;
        t0 = gl_rdtsc();
    }
    ctx->listDepth++;
    {
        IGFXGL_DISPLAY_LIST *dl = &ctx->shared->lists[list];
        if (dl->inUse) {
            for (i = 0u; i < dl->count; i++) {
                gl_exec_dl_cmd(ctx, &dl->cmds[i]);
            }
        }
    }
    ctx->listDepth--;
    if (topLevel) {
        uint64_t dt = gl_rdtsc() - t0;
        uint64_t df = ctx->profTscFlush - f0;
        uint64_t db = ctx->profTscBitmap - b0;
        uint64_t sub = df + db;
        ctx->profTscSubmit += (dt > sub) ? (dt - sub) : 0u;
    }
}
static void APIENTRY gl_impl_CallLists(GLsizei n, GLenum type, const GLvoid *lists) {
    IGFXGL_CTX *ctx = C();
    GLsizei i;
    if (!ctx || !lists || n <= 0) return;
    for (i = 0; i < n; i++) {
        uint32_t id = 0u;
        switch (type) {
        case GL_BYTE:           id = (uint32_t)((const GLbyte *)lists)[i]; break;
        case GL_UNSIGNED_BYTE:  id = ((const GLubyte *)lists)[i]; break;
        case GL_SHORT:          id = (uint32_t)((const GLshort *)lists)[i]; break;
        case GL_UNSIGNED_SHORT: id = ((const GLushort *)lists)[i]; break;
        case GL_INT:            id = (uint32_t)((const GLint *)lists)[i]; break;
        case GL_UNSIGNED_INT:   id = ((const GLuint *)lists)[i]; break;
        default: return;
        }
        gl_impl_CallList(ctx->listBase + id);
    }
}
static void APIENTRY gl_impl_ListBase(GLuint base) {
    IGFXGL_CTX *ctx = C();
    if (ctx) ctx->listBase = base;
}
static GLboolean APIENTRY gl_impl_IsList(GLuint list) {
    IGFXGL_CTX *ctx = C();
    if (!ctx || !ctx->shared || list == 0u || list >= IGFXGL_MAX_LISTS) return GL_FALSE;
    return ctx->shared->lists[list].inUse ? GL_TRUE : GL_FALSE;
}

/* Immediate Mode */
static void APIENTRY gl_impl_Begin(GLenum mode) {
    IGFXGL_CTX *ctx = C();
    if (!ctx) return;
    ctx->profBegin++;
    ctx->inBegin = 1;
    ctx->beginMode = mode;
    ctx->beginCount = 0u;
}
static void APIENTRY gl_impl_End(void) {
    IGFXGL_CTX *ctx = C();
    if (!ctx || !ctx->inBegin) return;
    ctx->inBegin = 0;
    if (ctx->beginCount == 0u) return;
    if (ctx->recordingList != 0u) {
        IGFXGL_DL_CMD cmd;
        gl_zero(&cmd, sizeof(cmd));
        cmd.op = DL_OP_PRIM;
        cmd.u0 = ctx->beginMode;
        cmd.vertCount = ctx->beginCount;
        cmd.verts = (IGFXGL_VERT *)gl_alloc(ctx->beginCount * sizeof(IGFXGL_VERT));
        if (cmd.verts) {
            gl_copy(cmd.verts, ctx->beginVerts, ctx->beginCount * sizeof(IGFXGL_VERT));
            gl_dl_push(ctx, &cmd);
        }
        if (!ctx->recordingExecute) return;
    }
    {
        const int doProf = ctx->enableProfile;
        uint64_t f0;
        uint64_t t0;
        uint32_t prevDirect;
        if (ctx->pipeline.deferLineCmdCount > 0u) {
            igfxgl_mt_flush_deferred_lines(ctx);
        }
        f0 = doProf ? ctx->profTscFlush : 0u;
        t0 = doProf ? gl_rdtsc() : 0u;
        prevDirect = ctx->pipeline.statDirectPrims;
        igfxgl_pipeline_submit_prim(&ctx->pipeline, &ctx->fb, ctx->beginMode,
                                    ctx->beginVerts, ctx->beginCount);
        if (ctx->pipeline.statDirectPrims != prevDirect) ctx->fbDirty = 1;
        if (doProf) {
            uint64_t dt = gl_rdtsc() - t0;
            uint64_t df = ctx->profTscFlush - f0;
            uint64_t sub = (dt > df) ? (dt - df) : 0u;
            ctx->profTscSubmit += sub;
            if (ctx->beginMode >= GL_TRIANGLES && ctx->beginMode <= GL_POLYGON) {
                ctx->profTscTriSub += sub;
            }
        }
    }
}

static __inline void gl_push_vert(IGFXGL_CTX *ctx, float x, float y, float z, float w) {
    IGFXGL_VERT *v;
    uint8_t mask;
    if (!ctx->inBegin) return;
    if (ctx->beginCount >= ctx->beginCap) {
        uint32_t nc = ctx->beginCap ? (ctx->beginCap * 2u) : 256u;
        IGFXGL_VERT *nb = (IGFXGL_VERT *)gl_realloc(ctx->beginVerts, nc * sizeof(IGFXGL_VERT));
        if (!nb) return;
        ctx->beginVerts = nb;
        ctx->beginCap = nc;
    }
    v = &ctx->beginVerts[ctx->beginCount++];
    v->pos[0] = x; v->pos[1] = y; v->pos[2] = z; v->pos[3] = w;
    v->color[0] = ctx->curColor[0];
    v->color[1] = ctx->curColor[1];
    v->color[2] = ctx->curColor[2];
    v->color[3] = ctx->curColor[3];
    mask = ctx->vertAttrMask;
    if (mask & 1u) {
        v->normal[0] = ctx->curNormal[0];
        v->normal[1] = ctx->curNormal[1];
        v->normal[2] = ctx->curNormal[2];
    }
    if (mask & 2u) {
        v->tex[0][0] = ctx->curTex[0][0];
        v->tex[0][1] = ctx->curTex[0][1];
        v->tex[0][2] = ctx->curTex[0][2];
        v->tex[0][3] = ctx->curTex[0][3];
    }
    if (mask & 4u) {
        v->tex[1][0] = ctx->curTex[1][0];
        v->tex[1][1] = ctx->curTex[1][1];
        v->tex[1][2] = ctx->curTex[1][2];
        v->tex[1][3] = ctx->curTex[1][3];
    }
}

static void APIENTRY gl_impl_Color4f(GLfloat r, GLfloat g, GLfloat b, GLfloat a) {
    IGFXGL_CTX *ctx = C();
    if (!ctx) return;
    ctx->curColor[0] = r; ctx->curColor[1] = g; ctx->curColor[2] = b; ctx->curColor[3] = a;
    if (ctx->recordingList && !ctx->inBegin) {
        IGFXGL_DL_CMD cmd; gl_zero(&cmd, sizeof(cmd));
        cmd.op = DL_OP_COLOR4; cmd.f[0] = r; cmd.f[1] = g; cmd.f[2] = b; cmd.f[3] = a;
        gl_dl_push(ctx, &cmd);
    }
}
static void APIENTRY gl_impl_Color3f(GLfloat r, GLfloat g, GLfloat b) { gl_impl_Color4f(r, g, b, 1.0f); }
static void APIENTRY gl_impl_Color3fv(const GLfloat *v) { if (v) gl_impl_Color4f(v[0], v[1], v[2], 1.0f); }
static void APIENTRY gl_impl_Color4fv(const GLfloat *v) { if (v) gl_impl_Color4f(v[0], v[1], v[2], v[3]); }
static void APIENTRY gl_impl_Color3ub(GLubyte r, GLubyte g, GLubyte b) {
    gl_impl_Color4f((float)r / 255.0f, (float)g / 255.0f, (float)b / 255.0f, 1.0f);
}
static void APIENTRY gl_impl_Color3ubv(const GLubyte *v) { if (v) gl_impl_Color3ub(v[0], v[1], v[2]); }
static void APIENTRY gl_impl_Color4ub(GLubyte r, GLubyte g, GLubyte b, GLubyte a) {
    gl_impl_Color4f((float)r / 255.0f, (float)g / 255.0f, (float)b / 255.0f, (float)a / 255.0f);
}
static void APIENTRY gl_impl_Color4ubv(const GLubyte *v) { if (v) gl_impl_Color4ub(v[0], v[1], v[2], v[3]); }
static void APIENTRY gl_impl_Color3d(GLdouble r, GLdouble g, GLdouble b) { gl_impl_Color4f((float)r, (float)g, (float)b, 1.0f); }
static void APIENTRY gl_impl_Color3dv(const GLdouble *v) { if (v) gl_impl_Color3d(v[0], v[1], v[2]); }
static void APIENTRY gl_impl_Color4d(GLdouble r, GLdouble g, GLdouble b, GLdouble a) { gl_impl_Color4f((float)r, (float)g, (float)b, (float)a); }
static void APIENTRY gl_impl_Color4dv(const GLdouble *v) { if (v) gl_impl_Color4d(v[0], v[1], v[2], v[3]); }
static void APIENTRY gl_impl_Color3b(GLbyte r, GLbyte g, GLbyte b) { gl_impl_Color4f((float)r / 127.0f, (float)g / 127.0f, (float)b / 127.0f, 1.0f); }
static void APIENTRY gl_impl_Color3bv(const GLbyte *v) { if (v) gl_impl_Color3b(v[0], v[1], v[2]); }
static void APIENTRY gl_impl_Color4b(GLbyte r, GLbyte g, GLbyte b, GLbyte a) { gl_impl_Color4f((float)r / 127.0f, (float)g / 127.0f, (float)b / 127.0f, (float)a / 127.0f); }
static void APIENTRY gl_impl_Color4bv(const GLbyte *v) { if (v) gl_impl_Color4b(v[0], v[1], v[2], v[3]); }
static void APIENTRY gl_impl_Color3i(GLint r, GLint g, GLint b) { gl_impl_Color4f((float)((double)r / 2147483647.0), (float)((double)g / 2147483647.0), (float)((double)b / 2147483647.0), 1.0f); }
static void APIENTRY gl_impl_Color3iv(const GLint *v) { if (v) gl_impl_Color3i(v[0], v[1], v[2]); }
static void APIENTRY gl_impl_Color4i(GLint r, GLint g, GLint b, GLint a) { gl_impl_Color4f((float)((double)r / 2147483647.0), (float)((double)g / 2147483647.0), (float)((double)b / 2147483647.0), (float)((double)a / 2147483647.0)); }
static void APIENTRY gl_impl_Color4iv(const GLint *v) { if (v) gl_impl_Color4i(v[0], v[1], v[2], v[3]); }
static void APIENTRY gl_impl_Color3s(GLshort r, GLshort g, GLshort b) { gl_impl_Color4f((float)r / 32767.0f, (float)g / 32767.0f, (float)b / 32767.0f, 1.0f); }
static void APIENTRY gl_impl_Color3sv(const GLshort *v) { if (v) gl_impl_Color3s(v[0], v[1], v[2]); }
static void APIENTRY gl_impl_Color4s(GLshort r, GLshort g, GLshort b, GLshort a) { gl_impl_Color4f((float)r / 32767.0f, (float)g / 32767.0f, (float)b / 32767.0f, (float)a / 32767.0f); }
static void APIENTRY gl_impl_Color4sv(const GLshort *v) { if (v) gl_impl_Color4s(v[0], v[1], v[2], v[3]); }
static void APIENTRY gl_impl_Color3us(GLushort r, GLushort g, GLushort b) { gl_impl_Color4f((float)r / 65535.0f, (float)g / 65535.0f, (float)b / 65535.0f, 1.0f); }
static void APIENTRY gl_impl_Color3usv(const GLushort *v) { if (v) gl_impl_Color3us(v[0], v[1], v[2]); }
static void APIENTRY gl_impl_Color4us(GLushort r, GLushort g, GLushort b, GLushort a) { gl_impl_Color4f((float)r / 65535.0f, (float)g / 65535.0f, (float)b / 65535.0f, (float)a / 65535.0f); }
static void APIENTRY gl_impl_Color4usv(const GLushort *v) { if (v) gl_impl_Color4us(v[0], v[1], v[2], v[3]); }
static void APIENTRY gl_impl_Color3ui(GLuint r, GLuint g, GLuint b) { gl_impl_Color4f((float)((double)r / 4294967295.0), (float)((double)g / 4294967295.0), (float)((double)b / 4294967295.0), 1.0f); }
static void APIENTRY gl_impl_Color3uiv(const GLuint *v) { if (v) gl_impl_Color3ui(v[0], v[1], v[2]); }
static void APIENTRY gl_impl_Color4ui(GLuint r, GLuint g, GLuint b, GLuint a) { gl_impl_Color4f((float)((double)r / 4294967295.0), (float)((double)g / 4294967295.0), (float)((double)b / 4294967295.0), (float)((double)a / 4294967295.0)); }
static void APIENTRY gl_impl_Color4uiv(const GLuint *v) { if (v) gl_impl_Color4ui(v[0], v[1], v[2], v[3]); }

static void APIENTRY gl_impl_Normal3f(GLfloat x, GLfloat y, GLfloat z) {
    IGFXGL_CTX *ctx = C();
    if (!ctx) return;
    ctx->curNormal[0] = x; ctx->curNormal[1] = y; ctx->curNormal[2] = z;
    if (ctx->recordingList && !ctx->inBegin) {
        IGFXGL_DL_CMD cmd; gl_zero(&cmd, sizeof(cmd));
        cmd.op = DL_OP_NORMAL3; cmd.f[0] = x; cmd.f[1] = y; cmd.f[2] = z;
        gl_dl_push(ctx, &cmd);
    }
}
static void APIENTRY gl_impl_Normal3fv(const GLfloat *v) { if (v) gl_impl_Normal3f(v[0], v[1], v[2]); }
static void APIENTRY gl_impl_Normal3d(GLdouble x, GLdouble y, GLdouble z) { gl_impl_Normal3f((float)x, (float)y, (float)z); }
static void APIENTRY gl_impl_Normal3dv(const GLdouble *v) { if (v) gl_impl_Normal3d(v[0], v[1], v[2]); }
static void APIENTRY gl_impl_Normal3b(GLbyte x, GLbyte y, GLbyte z) { gl_impl_Normal3f((float)x / 127.0f, (float)y / 127.0f, (float)z / 127.0f); }
static void APIENTRY gl_impl_Normal3bv(const GLbyte *v) { if (v) gl_impl_Normal3b(v[0], v[1], v[2]); }
static void APIENTRY gl_impl_Normal3s(GLshort x, GLshort y, GLshort z) { gl_impl_Normal3f((float)x / 32767.0f, (float)y / 32767.0f, (float)z / 32767.0f); }
static void APIENTRY gl_impl_Normal3sv(const GLshort *v) { if (v) gl_impl_Normal3s(v[0], v[1], v[2]); }
static void APIENTRY gl_impl_Normal3i(GLint x, GLint y, GLint z) { gl_impl_Normal3f((float)((double)x / 2147483647.0), (float)((double)y / 2147483647.0), (float)((double)z / 2147483647.0)); }
static void APIENTRY gl_impl_Normal3iv(const GLint *v) { if (v) gl_impl_Normal3i(v[0], v[1], v[2]); }

static void APIENTRY gl_impl_TexCoord4f(GLfloat s, GLfloat t, GLfloat r, GLfloat q) {
    IGFXGL_CTX *ctx = C();
    if (!ctx) return;
    ctx->curTex[0][0] = s; ctx->curTex[0][1] = t; ctx->curTex[0][2] = r; ctx->curTex[0][3] = q;
    if (ctx->recordingList && !ctx->inBegin) {
        IGFXGL_DL_CMD cmd; gl_zero(&cmd, sizeof(cmd));
        cmd.op = DL_OP_TEXCOORD4; cmd.f[0] = s; cmd.f[1] = t; cmd.f[2] = r; cmd.f[3] = q;
        gl_dl_push(ctx, &cmd);
    }
}
static void APIENTRY gl_impl_TexCoord1f(GLfloat s) { gl_impl_TexCoord4f(s, 0.0f, 0.0f, 1.0f); }
static void APIENTRY gl_impl_TexCoord1fv(const GLfloat *v) { if (v) gl_impl_TexCoord1f(v[0]); }
static void APIENTRY gl_impl_TexCoord1d(GLdouble s) { gl_impl_TexCoord4f((float)s, 0.0f, 0.0f, 1.0f); }
static void APIENTRY gl_impl_TexCoord1dv(const GLdouble *v) { if (v) gl_impl_TexCoord1d(v[0]); }
static void APIENTRY gl_impl_TexCoord1i(GLint s) { gl_impl_TexCoord4f((float)s, 0.0f, 0.0f, 1.0f); }
static void APIENTRY gl_impl_TexCoord1iv(const GLint *v) { if (v) gl_impl_TexCoord1i(v[0]); }
static void APIENTRY gl_impl_TexCoord1s(GLshort s) { gl_impl_TexCoord4f((float)s, 0.0f, 0.0f, 1.0f); }
static void APIENTRY gl_impl_TexCoord1sv(const GLshort *v) { if (v) gl_impl_TexCoord1s(v[0]); }
static void APIENTRY gl_impl_TexCoord2f(GLfloat s, GLfloat t) { gl_impl_TexCoord4f(s, t, 0.0f, 1.0f); }
static void APIENTRY gl_impl_TexCoord2fv(const GLfloat *v) { if (v) gl_impl_TexCoord2f(v[0], v[1]); }
static void APIENTRY gl_impl_TexCoord2d(GLdouble s, GLdouble t) { gl_impl_TexCoord4f((float)s, (float)t, 0.0f, 1.0f); }
static void APIENTRY gl_impl_TexCoord2dv(const GLdouble *v) { if (v) gl_impl_TexCoord2d(v[0], v[1]); }
static void APIENTRY gl_impl_TexCoord2i(GLint s, GLint t) { gl_impl_TexCoord4f((float)s, (float)t, 0.0f, 1.0f); }
static void APIENTRY gl_impl_TexCoord2iv(const GLint *v) { if (v) gl_impl_TexCoord2i(v[0], v[1]); }
static void APIENTRY gl_impl_TexCoord2s(GLshort s, GLshort t) { gl_impl_TexCoord4f((float)s, (float)t, 0.0f, 1.0f); }
static void APIENTRY gl_impl_TexCoord2sv(const GLshort *v) { if (v) gl_impl_TexCoord2s(v[0], v[1]); }
static void APIENTRY gl_impl_TexCoord3f(GLfloat s, GLfloat t, GLfloat r) { gl_impl_TexCoord4f(s, t, r, 1.0f); }
static void APIENTRY gl_impl_TexCoord3fv(const GLfloat *v) { if (v) gl_impl_TexCoord3f(v[0], v[1], v[2]); }
static void APIENTRY gl_impl_TexCoord3d(GLdouble s, GLdouble t, GLdouble r) { gl_impl_TexCoord4f((float)s, (float)t, (float)r, 1.0f); }
static void APIENTRY gl_impl_TexCoord3dv(const GLdouble *v) { if (v) gl_impl_TexCoord3d(v[0], v[1], v[2]); }
static void APIENTRY gl_impl_TexCoord3i(GLint s, GLint t, GLint r) { gl_impl_TexCoord4f((float)s, (float)t, (float)r, 1.0f); }
static void APIENTRY gl_impl_TexCoord3iv(const GLint *v) { if (v) gl_impl_TexCoord3i(v[0], v[1], v[2]); }
static void APIENTRY gl_impl_TexCoord3s(GLshort s, GLshort t, GLshort r) { gl_impl_TexCoord4f((float)s, (float)t, (float)r, 1.0f); }
static void APIENTRY gl_impl_TexCoord3sv(const GLshort *v) { if (v) gl_impl_TexCoord3s(v[0], v[1], v[2]); }
static void APIENTRY gl_impl_TexCoord4fv(const GLfloat *v) { if (v) gl_impl_TexCoord4f(v[0], v[1], v[2], v[3]); }
static void APIENTRY gl_impl_TexCoord4d(GLdouble s, GLdouble t, GLdouble r, GLdouble q) { gl_impl_TexCoord4f((float)s, (float)t, (float)r, (float)q); }
static void APIENTRY gl_impl_TexCoord4dv(const GLdouble *v) { if (v) gl_impl_TexCoord4d(v[0], v[1], v[2], v[3]); }
static void APIENTRY gl_impl_TexCoord4i(GLint s, GLint t, GLint r, GLint q) { gl_impl_TexCoord4f((float)s, (float)t, (float)r, (float)q); }
static void APIENTRY gl_impl_TexCoord4iv(const GLint *v) { if (v) gl_impl_TexCoord4i(v[0], v[1], v[2], v[3]); }
static void APIENTRY gl_impl_TexCoord4s(GLshort s, GLshort t, GLshort r, GLshort q) { gl_impl_TexCoord4f((float)s, (float)t, (float)r, (float)q); }
static void APIENTRY gl_impl_TexCoord4sv(const GLshort *v) { if (v) gl_impl_TexCoord4s(v[0], v[1], v[2], v[3]); }

static void APIENTRY gl_impl_Vertex4f(GLfloat x, GLfloat y, GLfloat z, GLfloat w) {
    IGFXGL_CTX *ctx = C(); if (ctx) gl_push_vert(ctx, x, y, z, w);
}
static void APIENTRY gl_impl_Vertex2f(GLfloat x, GLfloat y) {
    IGFXGL_CTX *ctx = C(); if (ctx) gl_push_vert(ctx, x, y, 0.0f, 1.0f);
}
static void APIENTRY gl_impl_Vertex2fv(const GLfloat *v) {
    IGFXGL_CTX *ctx = C(); if (ctx && v) gl_push_vert(ctx, v[0], v[1], 0.0f, 1.0f);
}
static void APIENTRY gl_impl_Vertex2d(GLdouble x, GLdouble y) { gl_impl_Vertex4f((float)x, (float)y, 0.0f, 1.0f); }
static void APIENTRY gl_impl_Vertex2dv(const GLdouble *v) { if (v) gl_impl_Vertex2d(v[0], v[1]); }
static void APIENTRY gl_impl_Vertex2i(GLint x, GLint y) { gl_impl_Vertex4f((float)x, (float)y, 0.0f, 1.0f); }
static void APIENTRY gl_impl_Vertex2iv(const GLint *v) { if (v) gl_impl_Vertex2i(v[0], v[1]); }
static void APIENTRY gl_impl_Vertex2s(GLshort x, GLshort y) { gl_impl_Vertex4f((float)x, (float)y, 0.0f, 1.0f); }
static void APIENTRY gl_impl_Vertex2sv(const GLshort *v) { if (v) gl_impl_Vertex2s(v[0], v[1]); }
static void APIENTRY gl_impl_Vertex3f(GLfloat x, GLfloat y, GLfloat z) {
    IGFXGL_CTX *ctx = C(); if (ctx) gl_push_vert(ctx, x, y, z, 1.0f);
}
static void APIENTRY gl_impl_Vertex3fv(const GLfloat *v) {
    IGFXGL_CTX *ctx = C(); if (ctx && v) gl_push_vert(ctx, v[0], v[1], v[2], 1.0f);
}
static void APIENTRY gl_impl_Vertex3d(GLdouble x, GLdouble y, GLdouble z) {
    IGFXGL_CTX *ctx = C(); if (ctx) gl_push_vert(ctx, (float)x, (float)y, (float)z, 1.0f);
}
static void APIENTRY gl_impl_Vertex3dv(const GLdouble *v) {
    IGFXGL_CTX *ctx = C(); if (ctx && v) gl_push_vert(ctx, (float)v[0], (float)v[1], (float)v[2], 1.0f);
}
static void APIENTRY gl_impl_Vertex3i(GLint x, GLint y, GLint z) { gl_impl_Vertex4f((float)x, (float)y, (float)z, 1.0f); }
static void APIENTRY gl_impl_Vertex3iv(const GLint *v) { if (v) gl_impl_Vertex3i(v[0], v[1], v[2]); }
static void APIENTRY gl_impl_Vertex3s(GLshort x, GLshort y, GLshort z) { gl_impl_Vertex4f((float)x, (float)y, (float)z, 1.0f); }
static void APIENTRY gl_impl_Vertex3sv(const GLshort *v) { if (v) gl_impl_Vertex3s(v[0], v[1], v[2]); }
static void APIENTRY gl_impl_Vertex4fv(const GLfloat *v) {
    IGFXGL_CTX *ctx = C(); if (ctx && v) gl_push_vert(ctx, v[0], v[1], v[2], v[3]);
}
static void APIENTRY gl_impl_Vertex4d(GLdouble x, GLdouble y, GLdouble z, GLdouble w) { gl_impl_Vertex4f((float)x, (float)y, (float)z, (float)w); }
static void APIENTRY gl_impl_Vertex4dv(const GLdouble *v) { if (v) gl_impl_Vertex4d(v[0], v[1], v[2], v[3]); }
static void APIENTRY gl_impl_Vertex4i(GLint x, GLint y, GLint z, GLint w) { gl_impl_Vertex4f((float)x, (float)y, (float)z, (float)w); }
static void APIENTRY gl_impl_Vertex4iv(const GLint *v) { if (v) gl_impl_Vertex4i(v[0], v[1], v[2], v[3]); }
static void APIENTRY gl_impl_Vertex4s(GLshort x, GLshort y, GLshort z, GLshort w) { gl_impl_Vertex4f((float)x, (float)y, (float)z, (float)w); }
static void APIENTRY gl_impl_Vertex4sv(const GLshort *v) { if (v) gl_impl_Vertex4s(v[0], v[1], v[2], v[3]); }

static void APIENTRY gl_impl_Rectf(GLfloat x1, GLfloat y1, GLfloat x2, GLfloat y2) {
    gl_impl_Begin(GL_QUADS);
    gl_impl_Vertex2f(x1, y1); gl_impl_Vertex2f(x2, y1);
    gl_impl_Vertex2f(x2, y2); gl_impl_Vertex2f(x1, y2);
    gl_impl_End();
}
static void APIENTRY gl_impl_Rectd(GLdouble x1, GLdouble y1, GLdouble x2, GLdouble y2) { gl_impl_Rectf((float)x1, (float)y1, (float)x2, (float)y2); }
static void APIENTRY gl_impl_Recti(GLint x1, GLint y1, GLint x2, GLint y2) { gl_impl_Rectf((float)x1, (float)y1, (float)x2, (float)y2); }
static void APIENTRY gl_impl_Rects(GLshort x1, GLshort y1, GLshort x2, GLshort y2) { gl_impl_Rectf((float)x1, (float)y1, (float)x2, (float)y2); }
static void APIENTRY gl_impl_Rectfv(const GLfloat *v1, const GLfloat *v2) { if (v1 && v2) gl_impl_Rectf(v1[0], v1[1], v2[0], v2[1]); }
static void APIENTRY gl_impl_Rectdv(const GLdouble *v1, const GLdouble *v2) { if (v1 && v2) gl_impl_Rectd(v1[0], v1[1], v2[0], v2[1]); }
static void APIENTRY gl_impl_Rectiv(const GLint *v1, const GLint *v2) { if (v1 && v2) gl_impl_Recti(v1[0], v1[1], v2[0], v2[1]); }
static void APIENTRY gl_impl_Rectsv(const GLshort *v1, const GLshort *v2) { if (v1 && v2) gl_impl_Rects(v1[0], v1[1], v2[0], v2[1]); }

static void APIENTRY gl_impl_RasterPos4f(GLfloat x, GLfloat y, GLfloat z, GLfloat w) {
    IGFXGL_CTX *ctx = C();
    float in[4], clip[4];
    if (!ctx) return;
    igfxgl_pipeline_update_matrices(&ctx->pipeline);
    in[0] = x; in[1] = y; in[2] = z; in[3] = w;
    gl_mat4_mul_vec4(clip, ctx->pipeline.mvp, in);
    if (clip[3] <= 0.0f) { ctx->rasterValid = 0; return; }
    {
        float invW = 1.0f / clip[3];
        ctx->rasterPos[0] = (float)ctx->pipeline.vpX + (clip[0] * invW * 0.5f + 0.5f) * (float)ctx->pipeline.vpW;
        ctx->rasterPos[1] = (float)ctx->pipeline.vpY + (clip[1] * invW * 0.5f + 0.5f) * (float)ctx->pipeline.vpH;
        ctx->rasterPos[2] = clip[2] * invW * 0.5f + 0.5f;
        ctx->rasterPos[3] = invW;
        gl_copy(ctx->rasterColor, ctx->curColor, 4 * sizeof(float));
        ctx->rasterValid = 1;
    }
}
static void APIENTRY gl_impl_RasterPos2f(GLfloat x, GLfloat y) { gl_impl_RasterPos4f(x, y, 0.0f, 1.0f); }
static void APIENTRY gl_impl_RasterPos2fv(const GLfloat *v) { if (v) gl_impl_RasterPos2f(v[0], v[1]); }
static void APIENTRY gl_impl_RasterPos2d(GLdouble x, GLdouble y) { gl_impl_RasterPos4f((float)x, (float)y, 0.0f, 1.0f); }
static void APIENTRY gl_impl_RasterPos2dv(const GLdouble *v) { if (v) gl_impl_RasterPos2d(v[0], v[1]); }
static void APIENTRY gl_impl_RasterPos2i(GLint x, GLint y) { gl_impl_RasterPos4f((float)x, (float)y, 0.0f, 1.0f); }
static void APIENTRY gl_impl_RasterPos2iv(const GLint *v) { if (v) gl_impl_RasterPos2i(v[0], v[1]); }
static void APIENTRY gl_impl_RasterPos2s(GLshort x, GLshort y) { gl_impl_RasterPos4f((float)x, (float)y, 0.0f, 1.0f); }
static void APIENTRY gl_impl_RasterPos2sv(const GLshort *v) { if (v) gl_impl_RasterPos2s(v[0], v[1]); }
static void APIENTRY gl_impl_RasterPos3f(GLfloat x, GLfloat y, GLfloat z) { gl_impl_RasterPos4f(x, y, z, 1.0f); }
static void APIENTRY gl_impl_RasterPos3fv(const GLfloat *v) { if (v) gl_impl_RasterPos3f(v[0], v[1], v[2]); }
static void APIENTRY gl_impl_RasterPos3d(GLdouble x, GLdouble y, GLdouble z) { gl_impl_RasterPos4f((float)x, (float)y, (float)z, 1.0f); }
static void APIENTRY gl_impl_RasterPos3dv(const GLdouble *v) { if (v) gl_impl_RasterPos3d(v[0], v[1], v[2]); }
static void APIENTRY gl_impl_RasterPos3i(GLint x, GLint y, GLint z) { gl_impl_RasterPos4f((float)x, (float)y, (float)z, 1.0f); }
static void APIENTRY gl_impl_RasterPos3iv(const GLint *v) { if (v) gl_impl_RasterPos3i(v[0], v[1], v[2]); }
static void APIENTRY gl_impl_RasterPos3s(GLshort x, GLshort y, GLshort z) { gl_impl_RasterPos4f((float)x, (float)y, (float)z, 1.0f); }
static void APIENTRY gl_impl_RasterPos3sv(const GLshort *v) { if (v) gl_impl_RasterPos3s(v[0], v[1], v[2]); }
static void APIENTRY gl_impl_RasterPos4fv(const GLfloat *v) { if (v) gl_impl_RasterPos4f(v[0], v[1], v[2], v[3]); }
static void APIENTRY gl_impl_RasterPos4d(GLdouble x, GLdouble y, GLdouble z, GLdouble w) { gl_impl_RasterPos4f((float)x, (float)y, (float)z, (float)w); }
static void APIENTRY gl_impl_RasterPos4dv(const GLdouble *v) { if (v) gl_impl_RasterPos4d(v[0], v[1], v[2], v[3]); }
static void APIENTRY gl_impl_RasterPos4i(GLint x, GLint y, GLint z, GLint w) { gl_impl_RasterPos4f((float)x, (float)y, (float)z, (float)w); }
static void APIENTRY gl_impl_RasterPos4iv(const GLint *v) { if (v) gl_impl_RasterPos4i(v[0], v[1], v[2], v[3]); }
static void APIENTRY gl_impl_RasterPos4s(GLshort x, GLshort y, GLshort z, GLshort w) { gl_impl_RasterPos4f((float)x, (float)y, (float)z, (float)w); }
static void APIENTRY gl_impl_RasterPos4sv(const GLshort *v) { if (v) gl_impl_RasterPos4s(v[0], v[1], v[2], v[3]); }

/* Matrices */
static void APIENTRY gl_impl_MatrixMode(GLenum mode) {
    IGFXGL_CTX *ctx = C(); if (!ctx) return;
    if (ctx->recordingList) {
        IGFXGL_DL_CMD cmd; gl_zero(&cmd, sizeof(cmd));
        cmd.op = DL_OP_MATRIX_MODE; cmd.u0 = mode;
        gl_dl_push(ctx, &cmd);
        if (!ctx->recordingExecute) return;
    }
    ctx->pipeline.matrixMode = mode;
}
static void APIENTRY gl_impl_LoadIdentity(void) {
    IGFXGL_CTX *ctx = C(); if (!ctx) return;
    if (ctx->recordingList) {
        IGFXGL_DL_CMD cmd; gl_zero(&cmd, sizeof(cmd));
        cmd.op = DL_OP_LOAD_IDENTITY;
        gl_dl_push(ctx, &cmd);
        if (!ctx->recordingExecute) return;
    }
    gl_mat4_identity(gl_cur_matrix(ctx));
    if (ctx->pipeline.matrixMode == GL_TEXTURE) {
        ctx->pipeline.texIdentity[ctx->pipeline.activeTmu] = 1;
    } else if (ctx->pipeline.matrixMode == GL_PROJECTION) {
        ctx->pipeline.mvpDirty = 1;
    } else {
        ctx->pipeline.mvpDirty = 1;
        ctx->pipeline.normalDirty = 1;
    }
}
static void APIENTRY gl_impl_LoadMatrixf(const GLfloat *m) {
    IGFXGL_CTX *ctx = C(); if (!ctx || !m) return;
    if (ctx->recordingList) {
        IGFXGL_DL_CMD cmd; gl_zero(&cmd, sizeof(cmd));
        cmd.op = DL_OP_LOAD_MATRIX; gl_copy(cmd.f, m, sizeof(cmd.f));
        gl_dl_push(ctx, &cmd);
        if (!ctx->recordingExecute) return;
    }
    gl_mat4_copy(gl_cur_matrix(ctx), m);
    if (ctx->pipeline.matrixMode == GL_TEXTURE) {
        ctx->pipeline.texIdentity[ctx->pipeline.activeTmu] = 0;
    } else if (ctx->pipeline.matrixMode == GL_PROJECTION) {
        ctx->pipeline.mvpDirty = 1;
    } else {
        ctx->pipeline.mvpDirty = 1;
        ctx->pipeline.normalDirty = 1;
    }
}
static void APIENTRY gl_impl_LoadMatrixd(const GLdouble *m) {
    float f[16]; int i; if (!m) return;
    for (i = 0; i < 16; i++) f[i] = (float)m[i];
    gl_impl_LoadMatrixf(f);
}
static void APIENTRY gl_impl_MultMatrixf(const GLfloat *m) {
    IGFXGL_CTX *ctx = C(); if (!ctx || !m) return;
    if (ctx->recordingList) {
        IGFXGL_DL_CMD cmd; gl_zero(&cmd, sizeof(cmd));
        cmd.op = DL_OP_MULT_MATRIX; gl_copy(cmd.f, m, sizeof(cmd.f));
        gl_dl_push(ctx, &cmd);
        if (!ctx->recordingExecute) return;
    }
    {
        float *cur = gl_cur_matrix(ctx);
        gl_mat4_mul(cur, cur, m);
    }
    if (ctx->pipeline.matrixMode == GL_TEXTURE) {
        ctx->pipeline.texIdentity[ctx->pipeline.activeTmu] = 0;
    } else if (ctx->pipeline.matrixMode == GL_PROJECTION) {
        ctx->pipeline.mvpDirty = 1;
    } else {
        ctx->pipeline.mvpDirty = 1;
        ctx->pipeline.normalDirty = 1;
    }
}
static void APIENTRY gl_impl_MultMatrixd(const GLdouble *m) {
    float f[16]; int i; if (!m) return;
    for (i = 0; i < 16; i++) f[i] = (float)m[i];
    gl_impl_MultMatrixf(f);
}
static void APIENTRY gl_impl_PushMatrix(void) {
    IGFXGL_CTX *ctx = C(); IGFXGL_PIPELINE *p; if (!ctx) return;
    if (ctx->recordingList) {
        IGFXGL_DL_CMD cmd; gl_zero(&cmd, sizeof(cmd));
        cmd.op = DL_OP_PUSH_MATRIX;
        gl_dl_push(ctx, &cmd);
        if (!ctx->recordingExecute) return;
    }
    p = &ctx->pipeline;
    if (p->matrixMode == GL_PROJECTION) {
        if (p->projTop + 1 < (int)IGFXGL_MAX_STACK_PROJ) {
            gl_mat4_copy(p->projStack[p->projTop + 1], p->projStack[p->projTop]);
            p->projTop++;
        }
    } else if (p->matrixMode == GL_TEXTURE) {
        uint32_t t = p->activeTmu;
        if (p->texTop[t] + 1 < (int)IGFXGL_MAX_STACK_TEX) {
            gl_mat4_copy(p->texStack[t][p->texTop[t] + 1], p->texStack[t][p->texTop[t]]);
            p->texTop[t]++;
        }
    } else {
        if (p->mvTop + 1 < (int)IGFXGL_MAX_STACK_MV) {
            gl_mat4_copy(p->mvStack[p->mvTop + 1], p->mvStack[p->mvTop]);
            p->mvTop++;
        }
    }
}
static int gl_mat4_is_identity(const float m[16]) {
    return (m[0] == 1.0f && m[1] == 0.0f && m[2] == 0.0f && m[3] == 0.0f &&
            m[4] == 0.0f && m[5] == 1.0f && m[6] == 0.0f && m[7] == 0.0f &&
            m[8] == 0.0f && m[9] == 0.0f && m[10] == 1.0f && m[11] == 0.0f &&
            m[12] == 0.0f && m[13] == 0.0f && m[14] == 0.0f && m[15] == 1.0f);
}

static void APIENTRY gl_impl_PopMatrix(void) {
    IGFXGL_CTX *ctx = C(); IGFXGL_PIPELINE *p; if (!ctx) return;
    if (ctx->recordingList) {
        IGFXGL_DL_CMD cmd; gl_zero(&cmd, sizeof(cmd));
        cmd.op = DL_OP_POP_MATRIX;
        gl_dl_push(ctx, &cmd);
        if (!ctx->recordingExecute) return;
    }
    p = &ctx->pipeline;
    if (p->matrixMode == GL_PROJECTION) {
        if (p->projTop > 0) p->projTop--;
        p->mvpDirty = 1;
    } else if (p->matrixMode == GL_TEXTURE) {
        uint32_t t = p->activeTmu;
        if (p->texTop[t] > 0) p->texTop[t]--;
        p->texIdentity[t] = gl_mat4_is_identity(p->texStack[t][p->texTop[t]]);
    } else {
        if (p->mvTop > 0) p->mvTop--;
        p->mvpDirty = 1;
        p->normalDirty = 1;
    }
}
static void APIENTRY gl_impl_Translatef(GLfloat x, GLfloat y, GLfloat z) {
    IGFXGL_CTX *ctx = C();
    float *cur;
    if (!ctx) return;
    if (ctx->recordingList) {
        IGFXGL_DL_CMD cmd; gl_zero(&cmd, sizeof(cmd));
        cmd.op = DL_OP_TRANSLATE; cmd.f[0] = x; cmd.f[1] = y; cmd.f[2] = z;
        gl_dl_push(ctx, &cmd);
        if (!ctx->recordingExecute) return;
    }
    cur = gl_cur_matrix(ctx);
    cur[12] += cur[0] * x + cur[4] * y + cur[8]  * z;
    cur[13] += cur[1] * x + cur[5] * y + cur[9]  * z;
    cur[14] += cur[2] * x + cur[6] * y + cur[10] * z;
    cur[15] += cur[3] * x + cur[7] * y + cur[11] * z;
    if (ctx->pipeline.matrixMode == GL_TEXTURE) {
        ctx->pipeline.texIdentity[ctx->pipeline.activeTmu] = 0;
    } else if (ctx->pipeline.matrixMode == GL_PROJECTION) {
        ctx->pipeline.mvpDirty = 1;
    } else {
        ctx->pipeline.mvpDirty = 1;
        ctx->pipeline.normalDirty = 1;
    }
}
static void APIENTRY gl_impl_Translated(GLdouble x, GLdouble y, GLdouble z) { gl_impl_Translatef((float)x, (float)y, (float)z); }
static void APIENTRY gl_impl_Scalef(GLfloat x, GLfloat y, GLfloat z) {
    IGFXGL_CTX *ctx = C();
    float *cur;
    if (!ctx) return;
    if (ctx->recordingList) {
        IGFXGL_DL_CMD cmd; gl_zero(&cmd, sizeof(cmd));
        cmd.op = DL_OP_SCALE; cmd.f[0] = x; cmd.f[1] = y; cmd.f[2] = z;
        gl_dl_push(ctx, &cmd);
        if (!ctx->recordingExecute) return;
    }
    cur = gl_cur_matrix(ctx);
    cur[0]  *= x; cur[1]  *= x; cur[2]  *= x; cur[3]  *= x;
    cur[4]  *= y; cur[5]  *= y; cur[6]  *= y; cur[7]  *= y;
    cur[8]  *= z; cur[9]  *= z; cur[10] *= z; cur[11] *= z;
    if (ctx->pipeline.matrixMode == GL_TEXTURE) {
        ctx->pipeline.texIdentity[ctx->pipeline.activeTmu] = 0;
    } else if (ctx->pipeline.matrixMode == GL_PROJECTION) {
        ctx->pipeline.mvpDirty = 1;
    } else {
        ctx->pipeline.mvpDirty = 1;
        ctx->pipeline.normalDirty = 1;
    }
}
static void APIENTRY gl_impl_Scaled(GLdouble x, GLdouble y, GLdouble z) { gl_impl_Scalef((float)x, (float)y, (float)z); }
static void APIENTRY gl_impl_Rotatef(GLfloat angle, GLfloat x, GLfloat y, GLfloat z) {
    IGFXGL_CTX *ctx = C(); float m[16]; float len, rad, s, c, ic;
    if (!ctx) return;
    if (ctx->recordingList) {
        IGFXGL_DL_CMD cmd; gl_zero(&cmd, sizeof(cmd));
        cmd.op = DL_OP_ROTATE; cmd.f[0] = angle; cmd.f[1] = x; cmd.f[2] = y; cmd.f[3] = z;
        gl_dl_push(ctx, &cmd);
        if (!ctx->recordingExecute) return;
    }
    len = gl_sqrtf(x * x + y * y + z * z);
    if (len < 1e-8f) return;
    x /= len; y /= len; z /= len;
    rad = angle * (IGFXGL_PI / 180.0f);
    s = gl_sinf(rad); c = gl_cosf(rad); ic = 1.0f - c;
    gl_mat4_identity(m);
    m[0] = x * x * ic + c;     m[4] = x * y * ic - z * s; m[8]  = x * z * ic + y * s;
    m[1] = y * x * ic + z * s; m[5] = y * y * ic + c;     m[9]  = y * z * ic - x * s;
    m[2] = z * x * ic - y * s; m[6] = z * y * ic + x * s; m[10] = z * z * ic + c;
    { float *cur = gl_cur_matrix(ctx); gl_mat4_mul(cur, cur, m); }
    if (ctx->pipeline.matrixMode == GL_TEXTURE) {
        ctx->pipeline.texIdentity[ctx->pipeline.activeTmu] = 0;
    } else if (ctx->pipeline.matrixMode == GL_PROJECTION) {
        ctx->pipeline.mvpDirty = 1;
    } else {
        ctx->pipeline.mvpDirty = 1;
        ctx->pipeline.normalDirty = 1;
    }
}
static void APIENTRY gl_impl_Rotated(GLdouble a, GLdouble x, GLdouble y, GLdouble z) { gl_impl_Rotatef((float)a, (float)x, (float)y, (float)z); }
static void APIENTRY gl_impl_Ortho(GLdouble l, GLdouble r, GLdouble b, GLdouble t, GLdouble n, GLdouble f) {
    float m[16];
    float rl = (float)(r - l), tb = (float)(t - b), fn = (float)(f - n);
    if (gl_fabsf(rl) < 1e-9f || gl_fabsf(tb) < 1e-9f || gl_fabsf(fn) < 1e-9f) return;
    gl_mat4_identity(m);
    m[0] = 2.0f / rl; m[5] = 2.0f / tb; m[10] = -2.0f / fn;
    m[12] = -(float)(r + l) / rl;
    m[13] = -(float)(t + b) / tb;
    m[14] = -(float)(f + n) / fn;
    gl_impl_MultMatrixf(m);
}
static void APIENTRY gl_impl_Frustum(GLdouble l, GLdouble r, GLdouble b, GLdouble t, GLdouble n, GLdouble f) {
    float m[16];
    float rl = (float)(r - l), tb = (float)(t - b), fn = (float)(f - n);
    if (gl_fabsf(rl) < 1e-9f || gl_fabsf(tb) < 1e-9f || gl_fabsf(fn) < 1e-9f || n <= 0.0) return;
    gl_zero(m, sizeof(m));
    m[0]  = (float)(2.0 * n) / rl;
    m[5]  = (float)(2.0 * n) / tb;
    m[8]  = (float)(r + l) / rl;
    m[9]  = (float)(t + b) / tb;
    m[10] = -(float)(f + n) / fn;
    m[11] = -1.0f;
    m[14] = -(float)(2.0 * f * n) / fn;
    gl_impl_MultMatrixf(m);
}

/* Viewport & Clear */
static void APIENTRY gl_impl_Viewport(GLint x, GLint y, GLsizei w, GLsizei h) {
    IGFXGL_CTX *ctx = C(); if (!ctx) return;
    ctx->pipeline.vpX = x; ctx->pipeline.vpY = y;
    ctx->pipeline.vpW = (w < 0) ? 0 : w;
    ctx->pipeline.vpH = (h < 0) ? 0 : h;
}
static void APIENTRY gl_impl_Scissor(GLint x, GLint y, GLsizei w, GLsizei h) {
    IGFXGL_CTX *ctx = C(); if (!ctx) return;
    igfxgl_ctx_flush(ctx);
    ctx->pipeline.scX = x; ctx->pipeline.scY = y;
    ctx->pipeline.scW = (w < 0) ? 0 : w;
    ctx->pipeline.scH = (h < 0) ? 0 : h;
    gl_update_clip(ctx);
}
static void APIENTRY gl_impl_DepthRange(GLclampd zNear, GLclampd zFar) {
    IGFXGL_CTX *ctx = C(); if (!ctx) return;
    ctx->pipeline.depthNear = gl_clampf((float)zNear, 0.0f, 1.0f);
    ctx->pipeline.depthFar = gl_clampf((float)zFar, 0.0f, 1.0f);
}
static void APIENTRY gl_impl_ClearColor(GLclampf r, GLclampf g, GLclampf b, GLclampf a) {
    IGFXGL_CTX *ctx = C(); if (!ctx) return;
    ctx->pipeline.clearColor[0] = r; ctx->pipeline.clearColor[1] = g;
    ctx->pipeline.clearColor[2] = b; ctx->pipeline.clearColor[3] = a;
}
static void APIENTRY gl_impl_ClearDepth(GLclampd d) {
    IGFXGL_CTX *ctx = C(); if (ctx) ctx->pipeline.clearDepth = (float)d;
}
static void APIENTRY gl_impl_ClearStencil(GLint s) {
    IGFXGL_CTX *ctx = C(); if (ctx) ctx->pipeline.clearStencil = (uint8_t)(s & 0xFF);
}
static void APIENTRY gl_impl_Clear(GLbitfield mask) {
    IGFXGL_CTX *ctx = C();
    LARGE_INTEGER t0, t1;
    if (!ctx) return;
    igfxgl_ctx_flush(ctx);
    if (ctx->enableProfile) {
        t0.QuadPart = 0; t1.QuadPart = 0;
        QueryPerformanceCounter(&t0);
        igfxgl_mt_clear_fb(&ctx->pipeline, &ctx->fb, mask);
        QueryPerformanceCounter(&t1);
        ctx->profQpcClear += (uint64_t)(t1.QuadPart - t0.QuadPart);
    } else {
        igfxgl_mt_clear_fb(&ctx->pipeline, &ctx->fb, mask);
    }
    if (mask & GL_COLOR_BUFFER_BIT) {
        ctx->fbDirty = 1;
    }
}
static void APIENTRY gl_impl_Flush(void) {
    IGFXGL_CTX *ctx = C();
    if (ctx) {
        ctx->profFlush++;
        if (!ctx->doubleBuffer) {
            igfxgl_ctx_flush(ctx);
            igfxgl_icd_present(ctx);
        }
    }
}
static void APIENTRY gl_impl_Finish(void) {
    IGFXGL_CTX *ctx = C();
    if (ctx) {
        ctx->profFinish++;
        igfxgl_ctx_flush(ctx);
        igfxgl_icd_present(ctx);
    }
}

/* State Enable/Disable */
static void gl_set_cap(IGFXGL_CTX *ctx, GLenum cap, int val) {
    IGFXGL_PIPELINE *p = &ctx->pipeline;
    if (cap >= GL_LIGHT0 && cap < GL_LIGHT0 + IGFXGL_MAX_LIGHTS) {
        uint32_t li = cap - GL_LIGHT0;
        if (p->lights[li].enabled != val) {
            p->lights[li].enabled = val;
            p->lightsDirty = 1;
            p->lightGeomDirty = 1;
        }
        return;
    }
    switch (cap) {
    case GL_DEPTH_TEST:
        if (p->depthTest != val) { p->depthTest = val; p->stateDirty = 1; }
        break;
    case GL_CULL_FACE:
        p->cullFace = val;
        break;
    case GL_BLEND:
        if (p->blendEnable != val) { p->blendEnable = val; p->stateDirty = 1; }
        break;
    case GL_ALPHA_TEST:
        if (p->alphaTestEnable != val) { p->alphaTestEnable = val; p->stateDirty = 1; }
        break;
    case GL_STENCIL_TEST:
        if (p->stencilTestEnable != val) { p->stencilTestEnable = val; p->stateDirty = 1; }
        break;
    case GL_FOG:
        if (p->fogEnable != val) { p->fogEnable = val; p->stateDirty = 1; p->lightsDirty = 1; p->lightGeomDirty = 1; }
        break;
    case GL_SCISSOR_TEST:
        if (p->scissorEnable != val) {
            igfxgl_ctx_flush(ctx);
            p->scissorEnable = val;
            gl_update_clip(ctx);
            p->stateDirty = 1;
        }
        break;
    case GL_LIGHTING:
        if (p->lightingEnable != val) { p->lightingEnable = val; p->lightsDirty = 1; p->lightGeomDirty = 1; gl_update_vert_mask(ctx); }
        break;
    case GL_NORMALIZE:
        if (p->normalizeEnable != val) { p->normalizeEnable = val; p->lightsDirty = 1; p->lightGeomDirty = 1; }
        break;
    case GL_COLOR_MATERIAL:
        if (p->colorMaterialEnable != val) { p->colorMaterialEnable = val; p->lightsDirty = 1; p->lightGeomDirty = 1; }
        break;
    case GL_TEXTURE_1D:
        if (p->texEnable1D[p->activeTmu] != val) { p->texEnable1D[p->activeTmu] = val; p->stateDirty = 1; p->lightsDirty = 1; p->lightGeomDirty = 1; gl_update_vert_mask(ctx); }
        break;
    case GL_TEXTURE_2D:
        if (p->texEnable2D[p->activeTmu] != val) { p->texEnable2D[p->activeTmu] = val; p->stateDirty = 1; p->lightsDirty = 1; p->lightGeomDirty = 1; gl_update_vert_mask(ctx); }
        break;
    case GL_TEXTURE_GEN_S:
        if (p->texGenS[p->activeTmu] != val) { p->texGenS[p->activeTmu] = val; p->lightsDirty = 1; p->lightGeomDirty = 1; gl_update_vert_mask(ctx); }
        break;
    case GL_TEXTURE_GEN_T:
        if (p->texGenT[p->activeTmu] != val) { p->texGenT[p->activeTmu] = val; p->lightsDirty = 1; p->lightGeomDirty = 1; gl_update_vert_mask(ctx); }
        break;
    case GL_POLYGON_OFFSET_FILL:
        if (p->polyOffsetFill != val) { p->polyOffsetFill = val; p->stateDirty = 1; }
        break;
    default: break;
    }
}
static void APIENTRY gl_impl_Enable(GLenum cap) {
    IGFXGL_CTX *ctx = C(); if (!ctx) return;
    if (ctx->recordingList) {
        IGFXGL_DL_CMD cmd; gl_zero(&cmd, sizeof(cmd));
        cmd.op = DL_OP_ENABLE; cmd.u0 = cap;
        gl_dl_push(ctx, &cmd);
        if (!ctx->recordingExecute) return;
    }
    gl_set_cap(ctx, cap, 1);
}
static void APIENTRY gl_impl_Disable(GLenum cap) {
    IGFXGL_CTX *ctx = C(); if (!ctx) return;
    if (ctx->recordingList) {
        IGFXGL_DL_CMD cmd; gl_zero(&cmd, sizeof(cmd));
        cmd.op = DL_OP_DISABLE; cmd.u0 = cap;
        gl_dl_push(ctx, &cmd);
        if (!ctx->recordingExecute) return;
    }
    gl_set_cap(ctx, cap, 0);
}
static GLboolean APIENTRY gl_impl_IsEnabled(GLenum cap) {
    IGFXGL_CTX *ctx = C(); IGFXGL_PIPELINE *p;
    if (!ctx) return GL_FALSE;
    p = &ctx->pipeline;
    if (cap >= GL_LIGHT0 && cap < GL_LIGHT0 + IGFXGL_MAX_LIGHTS) {
        return p->lights[cap - GL_LIGHT0].enabled ? GL_TRUE : GL_FALSE;
    }
    switch (cap) {
    case GL_DEPTH_TEST:     return p->depthTest ? GL_TRUE : GL_FALSE;
    case GL_CULL_FACE:      return p->cullFace ? GL_TRUE : GL_FALSE;
    case GL_BLEND:          return p->blendEnable ? GL_TRUE : GL_FALSE;
    case GL_ALPHA_TEST:     return p->alphaTestEnable ? GL_TRUE : GL_FALSE;
    case GL_STENCIL_TEST:   return p->stencilTestEnable ? GL_TRUE : GL_FALSE;
    case GL_FOG:            return p->fogEnable ? GL_TRUE : GL_FALSE;
    case GL_SCISSOR_TEST:   return p->scissorEnable ? GL_TRUE : GL_FALSE;
    case GL_LIGHTING:       return p->lightingEnable ? GL_TRUE : GL_FALSE;
    case GL_TEXTURE_2D:     return p->texEnable2D[p->activeTmu] ? GL_TRUE : GL_FALSE;
    case GL_TEXTURE_1D:     return p->texEnable1D[p->activeTmu] ? GL_TRUE : GL_FALSE;
    case GL_NORMALIZE:      return p->normalizeEnable ? GL_TRUE : GL_FALSE;
    case GL_COLOR_MATERIAL: return p->colorMaterialEnable ? GL_TRUE : GL_FALSE;
    default: return GL_FALSE;
    }
}

/* Fragment / Raster State */
static void APIENTRY gl_impl_DepthFunc(GLenum f) {
    IGFXGL_CTX *ctx = C(); if (!ctx) return;
    if (ctx->recordingList) { IGFXGL_DL_CMD c; gl_zero(&c, sizeof(c)); c.op = DL_OP_DEPTH_FUNC; c.u0 = f; gl_dl_push(ctx, &c); if (!ctx->recordingExecute) return; }
    if (ctx->pipeline.depthFunc != f) { ctx->pipeline.depthFunc = f; ctx->pipeline.stateDirty = 1; }
}
static void APIENTRY gl_impl_DepthMask(GLboolean flag) {
    IGFXGL_CTX *ctx = C(); int nv; if (!ctx) return;
    if (ctx->recordingList) { IGFXGL_DL_CMD c; gl_zero(&c, sizeof(c)); c.op = DL_OP_DEPTH_MASK; c.u0 = flag; gl_dl_push(ctx, &c); if (!ctx->recordingExecute) return; }
    nv = flag ? 1 : 0;
    if (ctx->pipeline.depthMask != nv) { ctx->pipeline.depthMask = nv; ctx->pipeline.stateDirty = 1; }
}
static void APIENTRY gl_impl_CullFace(GLenum m) {
    IGFXGL_CTX *ctx = C(); if (!ctx) return;
    if (ctx->recordingList) { IGFXGL_DL_CMD c; gl_zero(&c, sizeof(c)); c.op = DL_OP_CULL_FACE; c.u0 = m; gl_dl_push(ctx, &c); if (!ctx->recordingExecute) return; }
    ctx->pipeline.cullFaceMode = m;
}
static void APIENTRY gl_impl_FrontFace(GLenum m) {
    IGFXGL_CTX *ctx = C(); if (!ctx) return;
    if (ctx->recordingList) { IGFXGL_DL_CMD c; gl_zero(&c, sizeof(c)); c.op = DL_OP_FRONT_FACE; c.u0 = m; gl_dl_push(ctx, &c); if (!ctx->recordingExecute) return; }
    ctx->pipeline.frontFace = m;
}
static void APIENTRY gl_impl_ShadeModel(GLenum m) {
    IGFXGL_CTX *ctx = C(); if (!ctx) return;
    if (ctx->recordingList) { IGFXGL_DL_CMD c; gl_zero(&c, sizeof(c)); c.op = DL_OP_SHADE_MODEL; c.u0 = m; gl_dl_push(ctx, &c); if (!ctx->recordingExecute) return; }
    if (ctx->pipeline.shadeModel != m) { ctx->pipeline.shadeModel = m; ctx->pipeline.stateDirty = 1; }
}
static void APIENTRY gl_impl_PolygonMode(GLenum face, GLenum mode) {
    IGFXGL_CTX *ctx = C(); if (!ctx) return;
    if (ctx->recordingList) { IGFXGL_DL_CMD c; gl_zero(&c, sizeof(c)); c.op = DL_OP_POLYGON_MODE; c.u0 = face; c.u1 = mode; gl_dl_push(ctx, &c); if (!ctx->recordingExecute) return; }
    if (face == GL_FRONT || face == GL_FRONT_AND_BACK) ctx->pipeline.polyModeFront = mode;
    if (face == GL_BACK  || face == GL_FRONT_AND_BACK) ctx->pipeline.polyModeBack = mode;
}
static void APIENTRY gl_impl_PolygonOffset(GLfloat factor, GLfloat units) {
    IGFXGL_CTX *ctx = C(); if (!ctx) return;
    ctx->pipeline.polyOffsetFactor = factor; ctx->pipeline.polyOffsetUnits = units;
    ctx->pipeline.stateDirty = 1;
}
static void APIENTRY gl_impl_BlendFunc(GLenum s, GLenum d) {
    IGFXGL_CTX *ctx = C(); if (!ctx) return;
    if (ctx->recordingList) { IGFXGL_DL_CMD c; gl_zero(&c, sizeof(c)); c.op = DL_OP_BLEND_FUNC; c.u0 = s; c.u1 = d; gl_dl_push(ctx, &c); if (!ctx->recordingExecute) return; }
    if (ctx->pipeline.blendSrc != s || ctx->pipeline.blendDst != d) {
        ctx->pipeline.blendSrc = s; ctx->pipeline.blendDst = d; ctx->pipeline.stateDirty = 1;
    }
}
static void APIENTRY gl_impl_AlphaFunc(GLenum f, GLclampf ref) {
    IGFXGL_CTX *ctx = C(); float cr; if (!ctx) return;
    cr = gl_clampf(ref, 0.0f, 1.0f);
    if (ctx->pipeline.alphaFunc != f || ctx->pipeline.alphaRef != cr) {
        ctx->pipeline.alphaFunc = f; ctx->pipeline.alphaRef = cr;
        ctx->pipeline.stateDirty = 1;
    }
}
static void APIENTRY gl_impl_StencilFunc(GLenum f, GLint ref, GLuint mask) {
    IGFXGL_CTX *ctx = C(); if (!ctx) return;
    ctx->pipeline.stencilFunc = f; ctx->pipeline.stencilRef = (uint32_t)ref; ctx->pipeline.stencilMask = mask;
    ctx->pipeline.stateDirty = 1;
}
static void APIENTRY gl_impl_StencilOp(GLenum fail, GLenum zfail, GLenum zpass) {
    IGFXGL_CTX *ctx = C(); if (!ctx) return;
    ctx->pipeline.stencilFail = fail; ctx->pipeline.stencilZFail = zfail; ctx->pipeline.stencilZPass = zpass;
    ctx->pipeline.stateDirty = 1;
}
static void APIENTRY gl_impl_StencilMask(GLuint mask) {
    IGFXGL_CTX *ctx = C(); if (!ctx) return;
    ctx->pipeline.stencilWriteMask = mask; ctx->pipeline.stateDirty = 1;
}
static void APIENTRY gl_impl_ColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a) {
    IGFXGL_CTX *ctx = C(); uint8_t nm; if (!ctx) return;
    nm = (uint8_t)((r ? 1 : 0) | (g ? 2 : 0) | (b ? 4 : 0) | (a ? 8 : 0));
    if (ctx->pipeline.colorMask != nm) {
        ctx->pipeline.colorMask = nm;
        ctx->pipeline.stateDirty = 1;
    }
}
static void APIENTRY gl_impl_PointSize(GLfloat sz) {
    IGFXGL_CTX *ctx = C(); if (ctx && sz > 0.0f) ctx->pipeline.pointSize = sz;
}
static void APIENTRY gl_impl_LineWidth(GLfloat w) {
    IGFXGL_CTX *ctx = C(); if (ctx && w > 0.0f) ctx->pipeline.lineWidth = w;
}

/* Fog */
static void APIENTRY gl_impl_Fogf(GLenum pname, GLfloat param) {
    IGFXGL_CTX *ctx = C(); if (!ctx) return;
    switch (pname) {
    case GL_FOG_MODE:    ctx->pipeline.fogMode = (uint32_t)param; break;
    case GL_FOG_DENSITY: ctx->pipeline.fogDensity = param; break;
    case GL_FOG_START:   ctx->pipeline.fogStart = param; break;
    case GL_FOG_END:     ctx->pipeline.fogEnd = param; break;
    default: break;
    }
    ctx->pipeline.stateDirty = 1;
}
static void APIENTRY gl_impl_Fogi(GLenum pname, GLint param) { gl_impl_Fogf(pname, (GLfloat)param); }
static void APIENTRY gl_impl_Fogfv(GLenum pname, const GLfloat *params) {
    IGFXGL_CTX *ctx = C(); if (!ctx || !params) return;
    if (pname == GL_FOG_COLOR) {
        gl_copy(ctx->pipeline.fogColor, params, 4 * sizeof(float));
        ctx->pipeline.stateDirty = 1;
    } else {
        gl_impl_Fogf(pname, params[0]);
    }
}
static void APIENTRY gl_impl_Fogiv(GLenum pname, const GLint *params) {
    if (!params) return;
    if (pname == GL_FOG_COLOR) {
        float f[4]; int i;
        for (i = 0; i < 4; i++) f[i] = (float)((double)params[i] / 2147483647.0);
        gl_impl_Fogfv(pname, f);
    } else {
        gl_impl_Fogf(pname, (GLfloat)params[0]);
    }
}

/* Lighting & Material */
static void APIENTRY gl_impl_Lightfv(GLenum light, GLenum pname, const GLfloat *params) {
    IGFXGL_CTX *ctx = C();
    IGFXGL_LIGHT *l;
    if (!ctx || !params || light < GL_LIGHT0 || light >= GL_LIGHT0 + IGFXGL_MAX_LIGHTS) return;
    if (ctx->recordingList) {
        IGFXGL_DL_CMD c; gl_zero(&c, sizeof(c));
        c.op = DL_OP_LIGHT_FV; c.u0 = light; c.u1 = pname;
        gl_copy(c.f, params, 4 * sizeof(float));
        gl_dl_push(ctx, &c);
        if (!ctx->recordingExecute) return;
    }
    l = &ctx->pipeline.lights[light - GL_LIGHT0];
    switch (pname) {
    case GL_AMBIENT:  gl_copy(l->ambient, params, 4 * sizeof(float)); break;
    case GL_DIFFUSE:  gl_copy(l->diffuse, params, 4 * sizeof(float)); break;
    case GL_SPECULAR: gl_copy(l->specular, params, 4 * sizeof(float)); break;
    case GL_POSITION: gl_mat4_mul_vec4(l->position, ctx->pipeline.mvStack[ctx->pipeline.mvTop], params); break;
    case GL_SPOT_DIRECTION: gl_mat4_mul_vec3_dir(l->spotDir, ctx->pipeline.mvStack[ctx->pipeline.mvTop], params); break;
    case GL_SPOT_EXPONENT: l->spotExponent = params[0]; break;
    case GL_SPOT_CUTOFF: l->spotCutoff = params[0]; break;
    case GL_CONSTANT_ATTENUATION: l->constAtten = params[0]; break;
    case GL_LINEAR_ATTENUATION: l->linAtten = params[0]; break;
    case GL_QUADRATIC_ATTENUATION: l->quadAtten = params[0]; break;
    default: break;
    }
    ctx->pipeline.lightsDirty = 1;
    ctx->pipeline.lightGeomDirty = 1;
}
static void APIENTRY gl_impl_Lightf(GLenum light, GLenum pname, GLfloat param) {
    float p[4] = { param, 0.0f, 0.0f, 0.0f };
    gl_impl_Lightfv(light, pname, p);
}
static void APIENTRY gl_impl_Lighti(GLenum light, GLenum pname, GLint param) { gl_impl_Lightf(light, pname, (GLfloat)param); }
static void APIENTRY gl_impl_Lightiv(GLenum light, GLenum pname, const GLint *params) {
    float f[4] = { 0 }; int i;
    if (!params) return;
    for (i = 0; i < 4; i++) f[i] = (float)params[i];
    gl_impl_Lightfv(light, pname, f);
}
static void APIENTRY gl_impl_LightModelfv(GLenum pname, const GLfloat *params) {
    IGFXGL_CTX *ctx = C(); if (!ctx || !params) return;
    switch (pname) {
    case GL_LIGHT_MODEL_AMBIENT: gl_copy(ctx->pipeline.lightModelAmbient, params, 4 * sizeof(float)); break;
    case GL_LIGHT_MODEL_LOCAL_VIEWER: ctx->pipeline.lightModelLocalViewer = (params[0] != 0.0f); break;
    case GL_LIGHT_MODEL_TWO_SIDE: ctx->pipeline.lightModelTwoSide = (params[0] != 0.0f); break;
    default: break;
    }
    ctx->pipeline.lightsDirty = 1;
    ctx->pipeline.lightGeomDirty = 1;
}
static void APIENTRY gl_impl_LightModelf(GLenum pname, GLfloat param) {
    float p[4] = { param, 0.0f, 0.0f, 0.0f };
    gl_impl_LightModelfv(pname, p);
}
static void APIENTRY gl_impl_LightModeli(GLenum pname, GLint param) { gl_impl_LightModelf(pname, (GLfloat)param); }
static void APIENTRY gl_impl_LightModeliv(GLenum pname, const GLint *params) {
    if (params) gl_impl_LightModelf(pname, (GLfloat)params[0]);
}
static int gl_copy4_diff(float dst[4], const float src[4]) {
    if (dst[0] == src[0] && dst[1] == src[1] && dst[2] == src[2] && dst[3] == src[3]) {
        return 0;
    }
    dst[0] = src[0]; dst[1] = src[1]; dst[2] = src[2]; dst[3] = src[3];
    return 1;
}
static int gl_apply_mat(IGFXGL_MATERIAL *m, GLenum pname, const GLfloat *params) {
    int ch = 0;
    switch (pname) {
    case GL_AMBIENT:  ch = gl_copy4_diff(m->ambient, params); break;
    case GL_DIFFUSE:  ch = gl_copy4_diff(m->diffuse, params); break;
    case GL_AMBIENT_AND_DIFFUSE:
        ch |= gl_copy4_diff(m->ambient, params);
        ch |= gl_copy4_diff(m->diffuse, params);
        break;
    case GL_SPECULAR: ch = gl_copy4_diff(m->specular, params); break;
    case GL_EMISSION: ch = gl_copy4_diff(m->emission, params); break;
    case GL_SHININESS: {
        float ns = gl_clampf(params[0], 0.0f, 128.0f);
        if (m->shininess != ns) { m->shininess = ns; ch = 1; }
        break;
    }
    default: break;
    }
    return ch;
}
static void APIENTRY gl_impl_Materialfv(GLenum face, GLenum pname, const GLfloat *params) {
    IGFXGL_CTX *ctx = C(); int ch = 0; if (!ctx || !params) return;
    if (ctx->recordingList) {
        IGFXGL_DL_CMD c; gl_zero(&c, sizeof(c));
        c.op = DL_OP_MATERIAL_FV; c.u0 = face; c.u1 = pname;
        gl_copy(c.f, params, 4 * sizeof(float));
        gl_dl_push(ctx, &c);
        if (!ctx->recordingExecute) return;
    }
    if (face == GL_FRONT || face == GL_FRONT_AND_BACK) ch |= gl_apply_mat(&ctx->pipeline.matFront, pname, params);
    if (face == GL_BACK  || face == GL_FRONT_AND_BACK) ch |= gl_apply_mat(&ctx->pipeline.matBack, pname, params);
    if (ch) ctx->pipeline.lightsDirty = 1;
}
static void APIENTRY gl_impl_Materialf(GLenum face, GLenum pname, GLfloat param) {
    float p[4] = { param, 0.0f, 0.0f, 0.0f };
    gl_impl_Materialfv(face, pname, p);
}
static void APIENTRY gl_impl_Materiali(GLenum face, GLenum pname, GLint param) { gl_impl_Materialf(face, pname, (GLfloat)param); }
static void APIENTRY gl_impl_Materialiv(GLenum face, GLenum pname, const GLint *params) {
    float f[4] = { 0 }; int i; if (!params) return;
    for (i = 0; i < 4; i++) f[i] = (float)params[i];
    gl_impl_Materialfv(face, pname, f);
}
static void APIENTRY gl_impl_ColorMaterial(GLenum face, GLenum mode) {
    IGFXGL_CTX *ctx = C(); if (!ctx) return;
    ctx->pipeline.colorMaterialFace = face; ctx->pipeline.colorMaterialMode = mode;
    ctx->pipeline.lightsDirty = 1;
    ctx->pipeline.lightGeomDirty = 1;
}

/* Textures */
static void APIENTRY gl_impl_GenTextures(GLsizei n, GLuint *textures) {
    IGFXGL_CTX *ctx = C();
    GLsizei k = 0; uint32_t i;
    if (!ctx || !ctx->shared || !textures || n <= 0) return;
    EnterCriticalSection(&ctx->shared->cs);
    for (i = 1u; i < IGFXGL_MAX_TEXTURES && k < n; i++) {
        if (!ctx->shared->textures[i].inUse) {
            ctx->shared->textures[i].inUse = 1;
            ctx->shared->textures[i].minFilter = GL_NEAREST_MIPMAP_LINEAR;
            ctx->shared->textures[i].magFilter = GL_LINEAR;
            ctx->shared->textures[i].wrapS = GL_REPEAT;
            ctx->shared->textures[i].wrapT = GL_REPEAT;
            textures[k++] = i;
        }
    }
    LeaveCriticalSection(&ctx->shared->cs);
}
static void APIENTRY gl_impl_DeleteTextures(GLsizei n, const GLuint *textures) {
    IGFXGL_CTX *ctx = C(); GLsizei k;
    if (!ctx || !ctx->shared || !textures || n <= 0) return;
    igfxgl_ctx_flush(ctx);
    EnterCriticalSection(&ctx->shared->cs);
    for (k = 0; k < n; k++) {
        uint32_t id = textures[k];
        if (id > 0u && id < IGFXGL_MAX_TEXTURES) {
            gl_free_tex_obj(&ctx->shared->textures[id]);
            if (ctx->pipeline.boundTex[0] == id) ctx->pipeline.boundTex[0] = 0u;
            if (ctx->pipeline.boundTex[1] == id) ctx->pipeline.boundTex[1] = 0u;
        }
    }
    LeaveCriticalSection(&ctx->shared->cs);
    ctx->pipeline.stateDirty = 1;
}
static void APIENTRY gl_impl_BindTexture(GLenum target, GLuint texture) {
    IGFXGL_CTX *ctx = C(); if (!ctx || !ctx->shared) return;
    if (ctx->recordingList) {
        IGFXGL_DL_CMD c; gl_zero(&c, sizeof(c));
        c.op = DL_OP_BIND_TEXTURE; c.u0 = target; c.u1 = texture;
        gl_dl_push(ctx, &c);
        if (!ctx->recordingExecute) return;
    }
    if (texture < IGFXGL_MAX_TEXTURES) {
        uint32_t t = ctx->pipeline.activeTmu;
        if (texture > 0u && !ctx->shared->textures[texture].inUse) {
            ctx->shared->textures[texture].inUse = 1;
            ctx->shared->textures[texture].target = target;
        }
        if (ctx->pipeline.boundTex[t] != texture) {
            ctx->pipeline.boundTex[t] = texture;
            ctx->pipeline.stateDirty = 1;
        }
    }
}
static GLboolean APIENTRY gl_impl_IsTexture(GLuint texture) {
    IGFXGL_CTX *ctx = C();
    if (!ctx || !ctx->shared || texture == 0u || texture >= IGFXGL_MAX_TEXTURES) return GL_FALSE;
    return ctx->shared->textures[texture].inUse ? GL_TRUE : GL_FALSE;
}
static void APIENTRY gl_impl_TexParameteri(GLenum target, GLenum pname, GLint param) {
    IGFXGL_CTX *ctx = C(); IGFXGL_TEX_OBJ *t; uint32_t id;
    int changed = 0;
    (void)target;
    if (!ctx || !ctx->shared) return;
    id = ctx->pipeline.boundTex[ctx->pipeline.activeTmu];
    if (id >= IGFXGL_MAX_TEXTURES) return;
    t = &ctx->shared->textures[id];
    switch (pname) {
    case GL_TEXTURE_MIN_FILTER:
        if (t->minFilter != (uint32_t)param) { t->minFilter = (uint32_t)param; changed = 1; }
        break;
    case GL_TEXTURE_MAG_FILTER:
        if (t->magFilter != (uint32_t)param) { t->magFilter = (uint32_t)param; changed = 1; }
        break;
    case GL_TEXTURE_WRAP_S:
        if (t->wrapS != (uint32_t)param) { t->wrapS = (uint32_t)param; changed = 1; }
        break;
    case GL_TEXTURE_WRAP_T:
        if (t->wrapT != (uint32_t)param) { t->wrapT = (uint32_t)param; changed = 1; }
        break;
    default: break;
    }
    if (changed) ctx->pipeline.stateDirty = 1;
}
static void APIENTRY gl_impl_TexParameterf(GLenum target, GLenum pname, GLfloat param) {
    gl_impl_TexParameteri(target, pname, (GLint)param);
}
static void APIENTRY gl_impl_TexParameteriv(GLenum target, GLenum pname, const GLint *params) {
    if (params) gl_impl_TexParameteri(target, pname, params[0]);
}
static void APIENTRY gl_impl_TexParameterfv(GLenum target, GLenum pname, const GLfloat *params) {
    if (params) gl_impl_TexParameterf(target, pname, params[0]);
}
static void APIENTRY gl_impl_TexEnvi(GLenum target, GLenum pname, GLint param) {
    IGFXGL_CTX *ctx = C(); (void)target;
    if (!ctx) return;
    if (pname == GL_TEXTURE_ENV_MODE) {
        uint32_t t = ctx->pipeline.activeTmu;
        if (ctx->pipeline.texEnvMode[t] != (uint32_t)param) {
            ctx->pipeline.texEnvMode[t] = (uint32_t)param;
            ctx->pipeline.stateDirty = 1;
        }
    }
}
static void APIENTRY gl_impl_TexEnvf(GLenum target, GLenum pname, GLfloat param) {
    gl_impl_TexEnvi(target, pname, (GLint)param);
}
static void APIENTRY gl_impl_TexEnvfv(GLenum target, GLenum pname, const GLfloat *params) {
    IGFXGL_CTX *ctx = C(); (void)target;
    if (!ctx || !params) return;
    if (pname == GL_TEXTURE_ENV_COLOR) {
        gl_copy(ctx->pipeline.texEnvColor[ctx->pipeline.activeTmu], params, 4 * sizeof(float));
        ctx->pipeline.stateDirty = 1;
    } else {
        gl_impl_TexEnvf(target, pname, params[0]);
    }
}
static void APIENTRY gl_impl_TexEnviv(GLenum target, GLenum pname, const GLint *params) {
    if (params) gl_impl_TexEnvi(target, pname, params[0]);
}
static void APIENTRY gl_impl_TexGeni(GLenum coord, GLenum pname, GLint param) {
    IGFXGL_CTX *ctx = C(); uint32_t t; if (!ctx) return;
    t = ctx->pipeline.activeTmu;
    if (pname == GL_TEXTURE_GEN_MODE) {
        if (coord == GL_S) {
            ctx->pipeline.texGenModeS[t] = (uint32_t)param;
            ctx->pipeline.lightsDirty = 1;
            ctx->pipeline.lightGeomDirty = 1;
        } else if (coord == GL_T) {
            ctx->pipeline.texGenModeT[t] = (uint32_t)param;
            ctx->pipeline.lightsDirty = 1;
            ctx->pipeline.lightGeomDirty = 1;
        }
    }
}
static void APIENTRY gl_impl_TexGenf(GLenum coord, GLenum pname, GLfloat param) { gl_impl_TexGeni(coord, pname, (GLint)param); }
static void APIENTRY gl_impl_TexGend(GLenum coord, GLenum pname, GLdouble param) { gl_impl_TexGeni(coord, pname, (GLint)param); }
static void APIENTRY gl_impl_TexGenfv(GLenum coord, GLenum pname, const GLfloat *params) {
    IGFXGL_CTX *ctx = C(); uint32_t t; if (!ctx || !params) return;
    t = ctx->pipeline.activeTmu;
    if (pname == GL_OBJECT_PLANE || pname == GL_EYE_PLANE) {
        if (coord == GL_S) gl_copy(ctx->pipeline.texGenPlaneS[t], params, 4 * sizeof(float));
        else if (coord == GL_T) gl_copy(ctx->pipeline.texGenPlaneT[t], params, 4 * sizeof(float));
    } else {
        gl_impl_TexGenf(coord, pname, params[0]);
    }
}
static void APIENTRY gl_impl_TexGendv(GLenum coord, GLenum pname, const GLdouble *params) {
    float f[4]; int i; if (!params) return;
    for (i = 0; i < 4; i++) f[i] = (float)params[i];
    gl_impl_TexGenfv(coord, pname, f);
}
static void APIENTRY gl_impl_TexGeniv(GLenum coord, GLenum pname, const GLint *params) {
    if (params) gl_impl_TexGeni(coord, pname, params[0]);
}

static uint32_t gl_decode_texel(const uint8_t *p, GLenum format, GLenum type) {
    uint8_t r = 255u, g = 255u, b = 255u, a = 255u;
    if (type == GL_UNSIGNED_BYTE) {
        switch (format) {
        case GL_RGBA: r = p[0]; g = p[1]; b = p[2]; a = p[3]; break;
        case GL_RGB:  r = p[0]; g = p[1]; b = p[2]; a = 255u; break;
        case GL_BGRA_EXT: b = p[0]; g = p[1]; r = p[2]; a = p[3]; break;
        case GL_BGR_EXT:  b = p[0]; g = p[1]; r = p[2]; a = 255u; break;
        case GL_ALPHA: r = g = b = 255u; a = p[0]; break;
        case GL_LUMINANCE: r = g = b = p[0]; a = 255u; break;
        case GL_LUMINANCE_ALPHA: r = g = b = p[0]; a = p[1]; break;
        case GL_INTENSITY: r = g = b = a = p[0]; break;
        default: r = p[0]; g = p[1]; b = p[2]; a = 255u; break;
        }
    } else if (type == GL_UNSIGNED_SHORT_5_6_5) {
        uint16_t v = *(const uint16_t *)p;
        r = (uint8_t)(((v >> 11) & 0x1Fu) * 255u / 31u);
        g = (uint8_t)(((v >> 5) & 0x3Fu) * 255u / 63u);
        b = (uint8_t)((v & 0x1Fu) * 255u / 31u);
    } else if (type == GL_UNSIGNED_SHORT_4_4_4_4) {
        uint16_t v = *(const uint16_t *)p;
        r = (uint8_t)(((v >> 12) & 0xFu) * 17u);
        g = (uint8_t)(((v >> 8) & 0xFu) * 17u);
        b = (uint8_t)(((v >> 4) & 0xFu) * 17u);
        a = (uint8_t)((v & 0xFu) * 17u);
    } else if (type == GL_FLOAT) {
        const float *fp = (const float *)p;
        if (format == GL_RGBA) { r = (uint8_t)gl_clampi((int)(fp[0] * 255.0f), 0, 255); g = (uint8_t)gl_clampi((int)(fp[1] * 255.0f), 0, 255); b = (uint8_t)gl_clampi((int)(fp[2] * 255.0f), 0, 255); a = (uint8_t)gl_clampi((int)(fp[3] * 255.0f), 0, 255); }
        else if (format == GL_RGB) { r = (uint8_t)gl_clampi((int)(fp[0] * 255.0f), 0, 255); g = (uint8_t)gl_clampi((int)(fp[1] * 255.0f), 0, 255); b = (uint8_t)gl_clampi((int)(fp[2] * 255.0f), 0, 255); }
        else { r = g = b = (uint8_t)gl_clampi((int)(fp[0] * 255.0f), 0, 255); }
    }
    return ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

static uint32_t gl_texel_bytes(GLenum format, GLenum type) {
    uint32_t comp = 4u;
    if (type == GL_UNSIGNED_SHORT_5_6_5 || type == GL_UNSIGNED_SHORT_4_4_4_4) return 2u;
    switch (format) {
    case GL_RGB: case GL_BGR_EXT: comp = 3u; break;
    case GL_RGBA: case GL_BGRA_EXT: comp = 4u; break;
    case GL_LUMINANCE_ALPHA: comp = 2u; break;
    default: comp = 1u; break;
    }
    if (type == GL_FLOAT) return comp * 4u;
    return comp;
}

static void APIENTRY gl_impl_TexImage2D(GLenum target, GLint level, GLint internalformat,
    GLsizei width, GLsizei height, GLint border, GLenum format, GLenum type, const GLvoid *pixels)
{
    IGFXGL_CTX *ctx = C(); IGFXGL_TEX_OBJ *to; IGFXGL_TEX_LEVEL *lv;
    uint32_t id, bpp, stride, y, x;
    (void)target; (void)internalformat; (void)border;
    if (!ctx || !ctx->shared || level < 0 || level >= (int)IGFXGL_MAX_MIP_LEVELS ||
        width <= 0 || height <= 0 || width > 2048 || height > 2048) return;
    igfxgl_ctx_flush(ctx);
    id = ctx->pipeline.boundTex[ctx->pipeline.activeTmu];
    if (id >= IGFXGL_MAX_TEXTURES) return;
    to = &ctx->shared->textures[id];
    lv = &to->levels[level];
    if (lv->pixels) gl_free(lv->pixels);
    if (lv->wrapPixels) { gl_free(lv->wrapPixels); lv->wrapPixels = NULL; lv->wrapStride = 0u; }
    if (lv->mortonPixels) { gl_free(lv->mortonPixels); lv->mortonPixels = NULL; }
    lv->pixels = (uint32_t *)gl_alloc((size_t)width * (size_t)height * sizeof(uint32_t));
    if (!lv->pixels) { lv->width = lv->height = 0u; return; }
    lv->width = (uint32_t)width;
    lv->height = (uint32_t)height;
    lv->wMask = lv->width - 1u;
    lv->hMask = lv->height - 1u;
    lv->wShift = (uint8_t)gl_log2i_floor(lv->width);
    lv->isPow2 = (((lv->width & lv->wMask) == 0u) && ((lv->height & lv->hMask) == 0u)) ? 1 : 0;
    if ((uint32_t)level > to->maxLevel) to->maxLevel = (uint32_t)level;
    if (pixels) {
        uint32_t alphaAnd = 0xFFu;
        bpp = gl_texel_bytes(format, type);
        stride = ((uint32_t)width * bpp + (uint32_t)ctx->unpackAlignment - 1u) &
                 ~((uint32_t)ctx->unpackAlignment - 1u);
        for (y = 0u; y < (uint32_t)height; y++) {
            const uint8_t *row = (const uint8_t *)pixels + (size_t)y * (size_t)stride;
            for (x = 0u; x < (uint32_t)width; x++) {
                uint32_t px = gl_decode_texel(row + x * bpp, format, type);
                alphaAnd &= (px >> 24);
                lv->pixels[y * lv->width + x] = px;
            }
        }
        if (level == 0) {
            to->isOpaqueAlpha = (alphaAnd == 0xFFu) ? 1u : 0u;
        }
    } else if (level == 0) {
        to->isOpaqueAlpha = 0u;
    }
    if (pixels) {
        gl_tex_rebuild_morton_level(lv);
    }
    if (level == 0 && to->maxLevel == 0u && pixels != NULL) {
        gl_tex_build_auto_mips(to);
    } else if (level > 0) {
        to->autoMipMax = 0u;
    }
    ctx->pipeline.stateDirty = 1;
}
static void APIENTRY gl_impl_TexSubImage2D(GLenum target, GLint level, GLint xoff, GLint yoff,
    GLsizei width, GLsizei height, GLenum format, GLenum type, const GLvoid *pixels)
{
    IGFXGL_CTX *ctx = C(); IGFXGL_TEX_OBJ *to; IGFXGL_TEX_LEVEL *lv; uint32_t id, bpp, stride, y, x;
    (void)target;
    if (!ctx || !ctx->shared || !pixels || level < 0 || level >= (int)IGFXGL_MAX_MIP_LEVELS) return;
    igfxgl_ctx_flush(ctx);
    id = ctx->pipeline.boundTex[ctx->pipeline.activeTmu];
    if (id >= IGFXGL_MAX_TEXTURES) return;
    to = &ctx->shared->textures[id];
    lv = &to->levels[level];
    if (!lv->pixels || xoff < 0 || yoff < 0 ||
        (uint32_t)(xoff + width) > lv->width || (uint32_t)(yoff + height) > lv->height) return;
    bpp = gl_texel_bytes(format, type);
    stride = ((uint32_t)width * bpp + (uint32_t)ctx->unpackAlignment - 1u) &
             ~((uint32_t)ctx->unpackAlignment - 1u);
    for (y = 0u; y < (uint32_t)height; y++) {
        const uint8_t *row = (const uint8_t *)pixels + (size_t)y * (size_t)stride;
        for (x = 0u; x < (uint32_t)width; x++) {
            uint32_t px = gl_decode_texel(row + x * bpp, format, type);
            if (level == 0 && (px >> 24) != 0xFFu) {
                to->isOpaqueAlpha = 0u;
            }
            lv->pixels[((uint32_t)yoff + y) * lv->width + ((uint32_t)xoff + x)] = px;
        }
    }
    if (lv->wrapPixels) { gl_free(lv->wrapPixels); lv->wrapPixels = NULL; lv->wrapStride = 0u; }
    gl_tex_rebuild_morton_level(lv);
    if (level == 0 && to->autoMipMax > 0u) {
        gl_tex_build_auto_mips(to);
    }
}
static void APIENTRY gl_impl_TexImage1D(GLenum target, GLint level, GLint internalformat,
    GLsizei width, GLint border, GLenum format, GLenum type, const GLvoid *pixels)
{
    gl_impl_TexImage2D(target, level, internalformat, width, 1, border, format, type, pixels);
}
static void APIENTRY gl_impl_TexSubImage1D(GLenum target, GLint level, GLint xoff,
    GLsizei width, GLenum format, GLenum type, const GLvoid *pixels)
{
    gl_impl_TexSubImage2D(target, level, xoff, 0, width, 1, format, type, pixels);
}
static void APIENTRY gl_impl_PixelStorei(GLenum pname, GLint param) {
    IGFXGL_CTX *ctx = C(); if (!ctx) return;
    if (pname == GL_UNPACK_ROW_LENGTH) {
        if (param >= 0) ctx->unpackRowLength = param;
        return;
    }
    if (param != 1 && param != 2 && param != 4 && param != 8) return;
    if (pname == GL_UNPACK_ALIGNMENT) ctx->unpackAlignment = param;
    else if (pname == GL_PACK_ALIGNMENT) ctx->packAlignment = param;
}
static void APIENTRY gl_impl_PixelStoref(GLenum pname, GLfloat param) { gl_impl_PixelStorei(pname, (GLint)param); }

/* Pixel Read / Draw */
static void APIENTRY gl_impl_ReadPixels(GLint x, GLint y, GLsizei w, GLsizei h,
    GLenum format, GLenum type, GLvoid *pixels)
{
    IGFXGL_CTX *ctx = C(); int32_t row, col;
    if (!ctx || !pixels || !ctx->fb.color || w <= 0 || h <= 0) return;
    igfxgl_ctx_flush(ctx);
    if (type != GL_UNSIGNED_BYTE) return;
    {
        uint32_t bpp = (format == GL_RGBA || format == GL_BGRA_EXT) ? 4u : 3u;
        uint32_t stride = ((uint32_t)w * bpp + (uint32_t)ctx->packAlignment - 1u) &
                          ~((uint32_t)ctx->packAlignment - 1u);
        for (row = 0; row < h; row++) {
            int32_t sy = ctx->fb.height - 1 - (y + row);
            uint8_t *dst = (uint8_t *)pixels + (size_t)row * (size_t)stride;
            if (sy < 0 || sy >= ctx->fb.height) continue;
            for (col = 0; col < w; col++) {
                int32_t sx = x + col;
                uint32_t px = (sx >= 0 && sx < ctx->fb.width)
                              ? ctx->fb.color[sy * ctx->fb.width + sx] : 0u;
                uint8_t a = (uint8_t)(px >> 24), r = (uint8_t)(px >> 16), g = (uint8_t)(px >> 8), b = (uint8_t)px;
                if (format == GL_BGRA_EXT) { dst[0] = b; dst[1] = g; dst[2] = r; dst[3] = a; }
                else if (format == GL_BGR_EXT) { dst[0] = b; dst[1] = g; dst[2] = r; }
                else if (format == GL_RGBA) { dst[0] = r; dst[1] = g; dst[2] = b; dst[3] = a; }
                else { dst[0] = r; dst[1] = g; dst[2] = b; }
                dst += bpp;
            }
        }
    }
}
static void APIENTRY gl_impl_DrawPixels(GLsizei w, GLsizei h, GLenum format, GLenum type, const GLvoid *pixels) {
    IGFXGL_CTX *ctx = C(); int32_t ox, oy, row, col; uint32_t bpp, stride;
    if (!ctx || !pixels || !ctx->rasterValid || !ctx->fb.color || w <= 0 || h <= 0) return;
    igfxgl_ctx_flush(ctx);
    ox = (int32_t)ctx->rasterPos[0];
    oy = (int32_t)ctx->rasterPos[1];
    bpp = gl_texel_bytes(format, type);
    stride = ((uint32_t)w * bpp + (uint32_t)ctx->unpackAlignment - 1u) &
             ~((uint32_t)ctx->unpackAlignment - 1u);
    for (row = 0; row < h; row++) {
        int32_t dy = ctx->fb.height - 1 - (oy + row);
        const uint8_t *src = (const uint8_t *)pixels + (size_t)row * (size_t)stride;
        if (dy < ctx->fb.clipT || dy >= ctx->fb.clipB) continue;
        for (col = 0; col < w; col++) {
            int32_t dx = ox + col;
            if (dx >= ctx->fb.clipL && dx < ctx->fb.clipR) {
                ctx->fb.color[dy * ctx->fb.width + dx] = gl_decode_texel(src + col * bpp, format, type);
            }
        }
    }
}

/* Vertex Arrays & Extensions */
static uint32_t gl_type_bytes(GLenum type) {
    switch (type) {
    case GL_BYTE: case GL_UNSIGNED_BYTE: return 1u;
    case GL_SHORT: case GL_UNSIGNED_SHORT: return 2u;
    case GL_DOUBLE: return 8u;
    default: return 4u;
    }
}
static float gl_read_comp(const void *p, GLenum type, int norm) {
    switch (type) {
    case GL_FLOAT:          return *(const float *)p;
    case GL_DOUBLE:         return (float)(*(const double *)p);
    case GL_BYTE:           return norm ? ((float)(*(const GLbyte *)p) / 127.0f) : (float)(*(const GLbyte *)p);
    case GL_UNSIGNED_BYTE:  return norm ? ((float)(*(const GLubyte *)p) / 255.0f) : (float)(*(const GLubyte *)p);
    case GL_SHORT:          return norm ? ((float)(*(const GLshort *)p) / 32767.0f) : (float)(*(const GLshort *)p);
    case GL_UNSIGNED_SHORT: return norm ? ((float)(*(const GLushort *)p) / 65535.0f) : (float)(*(const GLushort *)p);
    case GL_INT:            return norm ? (float)((double)(*(const GLint *)p) / 2147483647.0) : (float)(*(const GLint *)p);
    case GL_UNSIGNED_INT:   return norm ? (float)((double)(*(const GLuint *)p) / 4294967295.0) : (float)(*(const GLuint *)p);
    default: return 0.0f;
    }
}
static void APIENTRY gl_impl_EnableClientState(GLenum arr) {
    IGFXGL_CTX *ctx = C(); if (!ctx) return;
    switch (arr) {
    case GL_VERTEX_ARRAY:        ctx->vaVertex.enabled = 1; break;
    case GL_NORMAL_ARRAY:        ctx->vaNormal.enabled = 1; break;
    case GL_COLOR_ARRAY:         ctx->vaColor.enabled = 1; break;
    case GL_TEXTURE_COORD_ARRAY: ctx->vaTex[ctx->pipeline.clientActiveTmu].enabled = 1; break;
    default: break;
    }
}
static void APIENTRY gl_impl_DisableClientState(GLenum arr) {
    IGFXGL_CTX *ctx = C(); if (!ctx) return;
    switch (arr) {
    case GL_VERTEX_ARRAY:        ctx->vaVertex.enabled = 0; break;
    case GL_NORMAL_ARRAY:        ctx->vaNormal.enabled = 0; break;
    case GL_COLOR_ARRAY:         ctx->vaColor.enabled = 0; break;
    case GL_TEXTURE_COORD_ARRAY: ctx->vaTex[ctx->pipeline.clientActiveTmu].enabled = 0; break;
    default: break;
    }
}
static void APIENTRY gl_impl_VertexPointer(GLint sz, GLenum type, GLsizei stride, const GLvoid *ptr) {
    IGFXGL_CTX *ctx = C(); if (!ctx) return;
    ctx->vaVertex.size = sz; ctx->vaVertex.type = type; ctx->vaVertex.stride = stride; ctx->vaVertex.ptr = ptr;
}
static void APIENTRY gl_impl_NormalPointer(GLenum type, GLsizei stride, const GLvoid *ptr) {
    IGFXGL_CTX *ctx = C(); if (!ctx) return;
    ctx->vaNormal.size = 3; ctx->vaNormal.type = type; ctx->vaNormal.stride = stride; ctx->vaNormal.ptr = ptr;
}
static void APIENTRY gl_impl_ColorPointer(GLint sz, GLenum type, GLsizei stride, const GLvoid *ptr) {
    IGFXGL_CTX *ctx = C(); if (!ctx) return;
    ctx->vaColor.size = sz; ctx->vaColor.type = type; ctx->vaColor.stride = stride; ctx->vaColor.ptr = ptr;
}
static void APIENTRY gl_impl_TexCoordPointer(GLint sz, GLenum type, GLsizei stride, const GLvoid *ptr) {
    IGFXGL_CTX *ctx = C(); uint32_t t; if (!ctx) return;
    t = ctx->pipeline.clientActiveTmu;
    ctx->vaTex[t].size = sz; ctx->vaTex[t].type = type; ctx->vaTex[t].stride = stride; ctx->vaTex[t].ptr = ptr;
}
static void APIENTRY gl_impl_ArrayElement(GLint idx) {
    IGFXGL_CTX *ctx = C(); uint32_t t;
    if (!ctx || idx < 0) return;
    if (ctx->vaColor.enabled && ctx->vaColor.ptr) {
        if (ctx->vaColor.type == GL_FLOAT) {
            uint32_t st = ctx->vaColor.stride ? (uint32_t)ctx->vaColor.stride : (uint32_t)ctx->vaColor.size * 4u;
            const float *fp = (const float *)((const uint8_t *)ctx->vaColor.ptr + (size_t)idx * (size_t)st);
            ctx->curColor[0] = fp[0];
            ctx->curColor[1] = fp[1];
            ctx->curColor[2] = fp[2];
            ctx->curColor[3] = (ctx->vaColor.size >= 4) ? fp[3] : 1.0f;
        } else {
            uint32_t tb = gl_type_bytes(ctx->vaColor.type);
            uint32_t st = ctx->vaColor.stride ? (uint32_t)ctx->vaColor.stride : (uint32_t)ctx->vaColor.size * tb;
            const uint8_t *bp = (const uint8_t *)ctx->vaColor.ptr + (size_t)idx * (size_t)st;
            ctx->curColor[0] = gl_read_comp(bp, ctx->vaColor.type, 1);
            ctx->curColor[1] = gl_read_comp(bp + tb, ctx->vaColor.type, 1);
            ctx->curColor[2] = gl_read_comp(bp + 2 * tb, ctx->vaColor.type, 1);
            ctx->curColor[3] = (ctx->vaColor.size >= 4) ? gl_read_comp(bp + 3 * tb, ctx->vaColor.type, 1) : 1.0f;
        }
    }
    if (ctx->vaNormal.enabled && ctx->vaNormal.ptr) {
        if (ctx->vaNormal.type == GL_FLOAT) {
            uint32_t st = ctx->vaNormal.stride ? (uint32_t)ctx->vaNormal.stride : 12u;
            const float *fp = (const float *)((const uint8_t *)ctx->vaNormal.ptr + (size_t)idx * (size_t)st);
            ctx->curNormal[0] = fp[0];
            ctx->curNormal[1] = fp[1];
            ctx->curNormal[2] = fp[2];
        } else {
            uint32_t tb = gl_type_bytes(ctx->vaNormal.type);
            uint32_t st = ctx->vaNormal.stride ? (uint32_t)ctx->vaNormal.stride : 3u * tb;
            const uint8_t *bp = (const uint8_t *)ctx->vaNormal.ptr + (size_t)idx * (size_t)st;
            ctx->curNormal[0] = gl_read_comp(bp, ctx->vaNormal.type, 1);
            ctx->curNormal[1] = gl_read_comp(bp + tb, ctx->vaNormal.type, 1);
            ctx->curNormal[2] = gl_read_comp(bp + 2 * tb, ctx->vaNormal.type, 1);
        }
    }
    for (t = 0u; t < IGFXGL_MAX_TMU; t++) {
        if (ctx->vaTex[t].enabled && ctx->vaTex[t].ptr) {
            if (ctx->vaTex[t].type == GL_FLOAT) {
                uint32_t st = ctx->vaTex[t].stride ? (uint32_t)ctx->vaTex[t].stride : (uint32_t)ctx->vaTex[t].size * 4u;
                const float *fp = (const float *)((const uint8_t *)ctx->vaTex[t].ptr + (size_t)idx * (size_t)st);
                ctx->curTex[t][0] = fp[0];
                ctx->curTex[t][1] = (ctx->vaTex[t].size >= 2) ? fp[1] : 0.0f;
                ctx->curTex[t][2] = (ctx->vaTex[t].size >= 3) ? fp[2] : 0.0f;
                ctx->curTex[t][3] = (ctx->vaTex[t].size >= 4) ? fp[3] : 1.0f;
            } else {
                uint32_t tb = gl_type_bytes(ctx->vaTex[t].type);
                uint32_t st = ctx->vaTex[t].stride ? (uint32_t)ctx->vaTex[t].stride : (uint32_t)ctx->vaTex[t].size * tb;
                const uint8_t *bp = (const uint8_t *)ctx->vaTex[t].ptr + (size_t)idx * (size_t)st;
                ctx->curTex[t][0] = gl_read_comp(bp, ctx->vaTex[t].type, 0);
                ctx->curTex[t][1] = (ctx->vaTex[t].size >= 2) ? gl_read_comp(bp + tb, ctx->vaTex[t].type, 0) : 0.0f;
                ctx->curTex[t][2] = (ctx->vaTex[t].size >= 3) ? gl_read_comp(bp + 2 * tb, ctx->vaTex[t].type, 0) : 0.0f;
                ctx->curTex[t][3] = (ctx->vaTex[t].size >= 4) ? gl_read_comp(bp + 3 * tb, ctx->vaTex[t].type, 0) : 1.0f;
            }
        }
    }
    if (ctx->vaVertex.enabled && ctx->vaVertex.ptr) {
        if (ctx->vaVertex.type == GL_FLOAT) {
            uint32_t st = ctx->vaVertex.stride ? (uint32_t)ctx->vaVertex.stride : (uint32_t)ctx->vaVertex.size * 4u;
            const float *fp = (const float *)((const uint8_t *)ctx->vaVertex.ptr + (size_t)idx * (size_t)st);
            gl_push_vert(ctx,
                         fp[0],
                         (ctx->vaVertex.size >= 2) ? fp[1] : 0.0f,
                         (ctx->vaVertex.size >= 3) ? fp[2] : 0.0f,
                         (ctx->vaVertex.size >= 4) ? fp[3] : 1.0f);
        } else {
            uint32_t tb = gl_type_bytes(ctx->vaVertex.type);
            uint32_t st = ctx->vaVertex.stride ? (uint32_t)ctx->vaVertex.stride : (uint32_t)ctx->vaVertex.size * tb;
            const uint8_t *bp = (const uint8_t *)ctx->vaVertex.ptr + (size_t)idx * (size_t)st;
            float x = gl_read_comp(bp, ctx->vaVertex.type, 0);
            float y = (ctx->vaVertex.size >= 2) ? gl_read_comp(bp + tb, ctx->vaVertex.type, 0) : 0.0f;
            float z = (ctx->vaVertex.size >= 3) ? gl_read_comp(bp + 2 * tb, ctx->vaVertex.type, 0) : 0.0f;
            float w = (ctx->vaVertex.size >= 4) ? gl_read_comp(bp + 3 * tb, ctx->vaVertex.type, 0) : 1.0f;
            gl_push_vert(ctx, x, y, z, w);
        }
    }
}
static void APIENTRY gl_impl_DrawArrays(GLenum mode, GLint first, GLsizei count) {
    IGFXGL_CTX *ctx = C();
    GLsizei i;
    if (!ctx || count <= 0) return;
    ctx->profDrawArr++;
    gl_impl_Begin(mode);
    for (i = 0; i < count; i++) gl_impl_ArrayElement(first + i);
    gl_impl_End();
}
static void APIENTRY gl_impl_DrawElements(GLenum mode, GLsizei count, GLenum type, const GLvoid *indices) {
    IGFXGL_CTX *ctx = C();
    GLsizei i;
    if (!ctx || !indices || count <= 0) return;
    ctx->profDrawElem++;
    gl_impl_Begin(mode);
    for (i = 0; i < count; i++) {
        GLint idx = 0;
        if (type == GL_UNSIGNED_BYTE) idx = ((const GLubyte *)indices)[i];
        else if (type == GL_UNSIGNED_SHORT) idx = ((const GLushort *)indices)[i];
        else if (type == GL_UNSIGNED_INT) idx = (GLint)((const GLuint *)indices)[i];
        else continue;
        gl_impl_ArrayElement(idx);
    }
    gl_impl_End();
}

/* Extensions: GL_ARB_multitexture & GL_EXT_compiled_vertex_array */
static void APIENTRY gl_ext_ActiveTextureARB(GLenum tex) {
    IGFXGL_CTX *ctx = C(); if (!ctx) return;
    if (tex >= GL_TEXTURE0_ARB && tex < GL_TEXTURE0_ARB + IGFXGL_MAX_TMU) {
        ctx->pipeline.activeTmu = tex - GL_TEXTURE0_ARB;
    }
}
static void APIENTRY gl_ext_ClientActiveTextureARB(GLenum tex) {
    IGFXGL_CTX *ctx = C(); if (!ctx) return;
    if (tex >= GL_TEXTURE0_ARB && tex < GL_TEXTURE0_ARB + IGFXGL_MAX_TMU) {
        ctx->pipeline.clientActiveTmu = tex - GL_TEXTURE0_ARB;
    }
}
static void APIENTRY gl_ext_MultiTexCoord2fARB(GLenum target, GLfloat s, GLfloat t) {
    IGFXGL_CTX *ctx = C(); if (!ctx) return;
    if (target >= GL_TEXTURE0_ARB && target < GL_TEXTURE0_ARB + IGFXGL_MAX_TMU) {
        uint32_t u = target - GL_TEXTURE0_ARB;
        ctx->curTex[u][0] = s; ctx->curTex[u][1] = t; ctx->curTex[u][2] = 0.0f; ctx->curTex[u][3] = 1.0f;
    }
}
static void APIENTRY gl_ext_MultiTexCoord2fvARB(GLenum target, const GLfloat *v) {
    if (v) gl_ext_MultiTexCoord2fARB(target, v[0], v[1]);
}
static void APIENTRY gl_ext_MultiTexCoord2dARB(GLenum target, GLdouble s, GLdouble t) {
    gl_ext_MultiTexCoord2fARB(target, (float)s, (float)t);
}
static void APIENTRY gl_ext_MultiTexCoord2iARB(GLenum target, GLint s, GLint t) {
    gl_ext_MultiTexCoord2fARB(target, (float)s, (float)t);
}
static void APIENTRY gl_ext_LockArraysEXT(GLint first, GLsizei count) {
    IGFXGL_CTX *ctx = C(); if (!ctx) return;
    ctx->cvaLocked = 1; ctx->cvaFirst = first; ctx->cvaCount = count;
}
static void APIENTRY gl_ext_UnlockArraysEXT(void) {
    IGFXGL_CTX *ctx = C(); if (ctx) ctx->cvaLocked = 0;
}
static void APIENTRY gl_ext_AddSwapHintRectWIN(GLint x, GLint y, GLsizei w, GLsizei h) {
    (void)x; (void)y; (void)w; (void)h;
}

/* Queries & Attributes */
static void APIENTRY gl_impl_PushAttrib(GLbitfield mask) {
    IGFXGL_CTX *ctx = C(); (void)mask;
    if (!ctx || ctx->attribTop >= 8) return;
    ctx->attribStack[ctx->attribTop++] = ctx->pipeline;
}
static void APIENTRY gl_impl_PopAttrib(void) {
    IGFXGL_CTX *ctx = C();
    IGFXGL_PRIM *prims; IGFXGL_PRIM_STATE *states;
    uint32_t *primBounds;
    uint16_t *binIdx;
    uint32_t binCap;
    int binValid;
    IGFXGL_PRE_TRI *preTris;
    uint32_t preTriCap;
    int preTrisValid;
    int useDirtyLights;
    uint32_t pc, pcap, sc, scap;
    int16_t bMinY, bMaxY;
    IGFXGL_FB *directFb;
    IGFXGL_PRIM_STATE directState;
    int directStateValid;
    const IGFXGL_TEX_OBJ *(*resolve_tex)(void *user, uint32_t id);
    void *texUser;
    void (*flush_cb)(void *user);
    void *flushUser;
    void (*submit_lines_mt_cb)(void *user, const IGFXGL_VERT *verts, uint32_t lineCount);
    IGFXGL_COMPACT_LINE *fastLines;
    uint32_t *fastLineBounds;
    uint32_t fastLineCap;
    IGFXGL_XFORM_V *xformVerts;
    uint32_t xformVertCap;
    IGFXGL_DEFER_LINE_CMD *deferLineCmds;
    uint32_t deferLineCmdCap;
    IGFXGL_LINE_SLICE_BINS lineSliceBins[IGFXGL_MAX_LINE_SLICES];
    IGFXGL_XFORM_POS *xformPos;
    IGFXGL_XFORM_BOX *xformBox;
    uint32_t xformPosCap;
    IGFXGL_PRIM *quadScratchPrims;
    uint32_t *quadScratchBounds;
    uint32_t quadScratchCap;
    uint32_t statQ, statC, statD, statDP, statDS;
    uint32_t statKT, statKW, statKL, statKP;
    uint32_t statSL, statST, statSB, statSF, statMV;
    uint32_t statML, statMLS, statMLL, statMT, statMQ;
    uint32_t statLF, statLS, statLFLG, statTF, statTS, statTFLG, statTMISS;
    uint32_t statLFLT, statLSMO, statLFB, statTBL, statLVT, statLVU;
    uint64_t statLPX;
    uint32_t sl;
    if (!ctx || ctx->attribTop <= 0) return;
    igfxgl_ctx_flush(ctx);
    prims = ctx->pipeline.prims; pc = ctx->pipeline.primCount; pcap = ctx->pipeline.primCap;
    primBounds = ctx->pipeline.primBounds;
    binIdx = ctx->pipeline.binIdx; binCap = ctx->pipeline.binCap; binValid = ctx->pipeline.binValid;
    preTris = ctx->pipeline.preTris; preTriCap = ctx->pipeline.preTriCap; preTrisValid = ctx->pipeline.preTrisValid;
    useDirtyLights = ctx->pipeline.useDirtyLights;
    states = ctx->pipeline.states; sc = ctx->pipeline.stateCount; scap = ctx->pipeline.stateCap;
    bMinY = ctx->pipeline.batchMinY; bMaxY = ctx->pipeline.batchMaxY;
    directFb = ctx->pipeline.directFb;
    directState = ctx->pipeline.directState;
    directStateValid = ctx->pipeline.directStateValid;
    resolve_tex = ctx->pipeline.resolve_tex; texUser = ctx->pipeline.texUser;
    flush_cb = ctx->pipeline.flush_cb; flushUser = ctx->pipeline.flushUser;
    submit_lines_mt_cb = ctx->pipeline.submit_lines_mt_cb;
    fastLines = ctx->pipeline.fastLines;
    fastLineBounds = ctx->pipeline.fastLineBounds;
    fastLineCap = ctx->pipeline.fastLineCap;
    xformVerts = ctx->pipeline.xformVerts;
    xformVertCap = ctx->pipeline.xformVertCap;
    deferLineCmds = ctx->pipeline.deferLineCmds;
    deferLineCmdCap = ctx->pipeline.deferLineCmdCap;
    for (sl = 0u; sl < IGFXGL_MAX_LINE_SLICES; sl++) lineSliceBins[sl] = ctx->pipeline.lineSliceBins[sl];
    xformPos = ctx->pipeline.xformPos;
    xformBox = ctx->pipeline.xformBox;
    xformPosCap = ctx->pipeline.xformPosCap;
    quadScratchPrims = ctx->pipeline.quadScratchPrims;
    quadScratchBounds = ctx->pipeline.quadScratchBounds;
    quadScratchCap = ctx->pipeline.quadScratchCap;
    statQ = ctx->pipeline.statTrisQueued; statC = ctx->pipeline.statTrisCulled;
    statD = ctx->pipeline.statTrisDrawn; statDP = ctx->pipeline.statDirectPrims;
    statDS = ctx->pipeline.statDirectStates;
    statKT = ctx->pipeline.statKindTri; statKW = ctx->pipeline.statKindWireTri;
    statKL = ctx->pipeline.statKindLine; statKP = ctx->pipeline.statKindPoint;
    statSL = ctx->pipeline.statSubLit; statST = ctx->pipeline.statSubTex;
    statSB = ctx->pipeline.statSubBlend; statSF = ctx->pipeline.statSubFog;
    statMV = ctx->pipeline.statMaxBatchVerts;
    statML = ctx->pipeline.statModeLine; statMLS = ctx->pipeline.statModeLineStrip;
    statMLL = ctx->pipeline.statModeLineLoop; statMT = ctx->pipeline.statModeTri;
    statMQ = ctx->pipeline.statModeQuad;
    statLF = ctx->pipeline.statLineFast; statLS = ctx->pipeline.statLineSlow;
    statLFLG = ctx->pipeline.statLineSlowFlags;
    statTF = ctx->pipeline.statTriFast; statTS = ctx->pipeline.statTriSlow;
    statTFLG = ctx->pipeline.statTriSlowFlags;
    statTMISS = ctx->pipeline.statTriMissMask;
    statLFLT = ctx->pipeline.statLineFlat;
    statLSMO = ctx->pipeline.statLineSmooth;
    statLFB = ctx->pipeline.statLineFallback;
    statTBL = ctx->pipeline.statTriBlendPair;
    statLVT = ctx->pipeline.statLineVertsTotal;
    statLVU = ctx->pipeline.statLineVertsUnique;
    statLPX = ctx->pipeline.statLinePixels;
    ctx->pipeline = ctx->attribStack[--ctx->attribTop];
    ctx->pipeline.prims = prims; ctx->pipeline.primCount = pc; ctx->pipeline.primCap = pcap;
    ctx->pipeline.primBounds = primBounds;
    ctx->pipeline.binIdx = binIdx; ctx->pipeline.binCap = binCap; ctx->pipeline.binValid = binValid;
    ctx->pipeline.preTris = preTris; ctx->pipeline.preTriCap = preTriCap; ctx->pipeline.preTrisValid = preTrisValid;
    ctx->pipeline.useDirtyLights = useDirtyLights;
    ctx->pipeline.states = states; ctx->pipeline.stateCount = sc; ctx->pipeline.stateCap = scap;
    ctx->pipeline.batchMinY = bMinY; ctx->pipeline.batchMaxY = bMaxY;
    ctx->pipeline.directFb = directFb;
    ctx->pipeline.directState = directState;
    ctx->pipeline.directStateValid = directStateValid;
    ctx->pipeline.resolve_tex = resolve_tex; ctx->pipeline.texUser = texUser;
    ctx->pipeline.flush_cb = flush_cb; ctx->pipeline.flushUser = flushUser;
    ctx->pipeline.submit_lines_mt_cb = submit_lines_mt_cb;
    ctx->pipeline.fastLines = fastLines;
    ctx->pipeline.fastLineBounds = fastLineBounds;
    ctx->pipeline.fastLineCap = fastLineCap;
    ctx->pipeline.xformVerts = xformVerts;
    ctx->pipeline.xformVertCap = xformVertCap;
    ctx->pipeline.deferLineCmds = deferLineCmds;
    ctx->pipeline.deferLineCmdCap = deferLineCmdCap;
    ctx->pipeline.deferLineCmdCount = 0u;
    ctx->pipeline.deferLineVertUsed = 0u;
    ctx->pipeline.deferLineTotalPrims = 0u;
    for (sl = 0u; sl < IGFXGL_MAX_LINE_SLICES; sl++) ctx->pipeline.lineSliceBins[sl] = lineSliceBins[sl];
    ctx->pipeline.lineDirectNumSlices = 0;
    ctx->pipeline.lineDirectNumStrips = 0;
    ctx->pipeline.lineDirectIdx = NULL;
    ctx->pipeline.lineDirectPairs = NULL;
    ctx->pipeline.xformPos = xformPos;
    ctx->pipeline.xformBox = xformBox;
    ctx->pipeline.xformPosCap = xformPosCap;
    ctx->pipeline.quadScratchPrims = quadScratchPrims;
    ctx->pipeline.quadScratchBounds = quadScratchBounds;
    ctx->pipeline.quadScratchCap = quadScratchCap;
    ctx->pipeline.statTrisQueued = statQ; ctx->pipeline.statTrisCulled = statC;
    ctx->pipeline.statTrisDrawn = statD; ctx->pipeline.statDirectPrims = statDP;
    ctx->pipeline.statDirectStates = statDS;
    ctx->pipeline.statKindTri = statKT; ctx->pipeline.statKindWireTri = statKW;
    ctx->pipeline.statKindLine = statKL; ctx->pipeline.statKindPoint = statKP;
    ctx->pipeline.statSubLit = statSL; ctx->pipeline.statSubTex = statST;
    ctx->pipeline.statSubBlend = statSB; ctx->pipeline.statSubFog = statSF;
    ctx->pipeline.statMaxBatchVerts = statMV;
    ctx->pipeline.statModeLine = statML; ctx->pipeline.statModeLineStrip = statMLS;
    ctx->pipeline.statModeLineLoop = statMLL; ctx->pipeline.statModeTri = statMT;
    ctx->pipeline.statModeQuad = statMQ;
    ctx->pipeline.statLineFast = statLF; ctx->pipeline.statLineSlow = statLS;
    ctx->pipeline.statLineSlowFlags = statLFLG;
    ctx->pipeline.statTriFast = statTF; ctx->pipeline.statTriSlow = statTS;
    ctx->pipeline.statTriSlowFlags = statTFLG;
    ctx->pipeline.statTriMissMask = statTMISS;
    ctx->pipeline.statLineFlat = statLFLT;
    ctx->pipeline.statLineSmooth = statLSMO;
    ctx->pipeline.statLineFallback = statLFB;
    ctx->pipeline.statTriBlendPair = statTBL;
    ctx->pipeline.statLineVertsTotal = statLVT;
    ctx->pipeline.statLineVertsUnique = statLVU;
    ctx->pipeline.statLinePixels = statLPX;
    ctx->pipeline.stateDirty = 1;
    ctx->pipeline.lastStatValid = 0;
    ctx->pipeline.lightsDirty = 1;
    ctx->pipeline.lightGeomDirty = 1;
    ctx->pipeline.mvpDirty = 1;
    ctx->pipeline.normalDirty = 1;
    ctx->pipeline.texIdentity[0] = gl_mat4_is_identity(ctx->pipeline.texStack[0][ctx->pipeline.texTop[0]]);
    ctx->pipeline.texIdentity[1] = gl_mat4_is_identity(ctx->pipeline.texStack[1][ctx->pipeline.texTop[1]]);
    gl_update_vert_mask(ctx);
}
static GLenum APIENTRY gl_impl_GetError(void) {
    IGFXGL_CTX *ctx = C(); GLenum e;
    if (!ctx) return GL_NO_ERROR;
    e = ctx->lastError; ctx->lastError = GL_NO_ERROR; return e;
}
static const GLubyte * APIENTRY gl_impl_GetString(GLenum name) {
    switch (name) {
    case GL_VENDOR:     return (const GLubyte *)"ReBIOS Retro Drivers";
#if defined(WINNT4)
    case GL_RENDERER:   return (const GLubyte *)"ReBIOS NT4 SSE2 MT OpenGL 1.1 ICD";
#elif defined(WIN98)
    case GL_RENDERER:   return (const GLubyte *)"ReBIOS Win98 SSE2 OpenGL 1.1 ICD";
#elif defined(_WIN64)
    case GL_RENDERER:   return (const GLubyte *)"ReBIOS XP64 SSE2 MT OpenGL 1.1 ICD";
#else
    case GL_RENDERER:   return (const GLubyte *)"ReBIOS Win2k/XP SSE2 MT OpenGL 1.1 ICD";
#endif
    case GL_VERSION:    return (const GLubyte *)"1.1.0 ReBIOS";
    case GL_EXTENSIONS: return (const GLubyte *)"GL_ARB_multitexture GL_EXT_compiled_vertex_array GL_EXT_bgra GL_WIN_swap_hint";
    default:            return (const GLubyte *)"";
    }
}
static void APIENTRY gl_impl_GetIntegerv(GLenum pname, GLint *params) {
    IGFXGL_CTX *ctx = C(); if (!ctx || !params) return;
    switch (pname) {
    case GL_VIEWPORT:
        params[0] = ctx->pipeline.vpX; params[1] = ctx->pipeline.vpY;
        params[2] = ctx->pipeline.vpW; params[3] = ctx->pipeline.vpH;
        break;
    case GL_SCISSOR_BOX:
        params[0] = ctx->pipeline.scX; params[1] = ctx->pipeline.scY;
        params[2] = ctx->pipeline.scW; params[3] = ctx->pipeline.scH;
        break;
    case GL_MATRIX_MODE:       params[0] = (GLint)ctx->pipeline.matrixMode; break;
    case GL_MAX_TEXTURE_SIZE:  params[0] = 2048; break;
    case GL_MAX_LIGHTS:        params[0] = (GLint)IGFXGL_MAX_LIGHTS; break;
    case GL_MAX_MODELVIEW_STACK_DEPTH:  params[0] = (GLint)IGFXGL_MAX_STACK_MV; break;
    case GL_MAX_PROJECTION_STACK_DEPTH:
    case GL_MAX_TEXTURE_STACK_DEPTH:    params[0] = (GLint)IGFXGL_MAX_STACK_PROJ; break;
    case GL_MAX_TEXTURE_UNITS_ARB:      params[0] = (GLint)IGFXGL_MAX_TMU; break;
    case GL_ACTIVE_TEXTURE_ARB:         params[0] = (GLint)(GL_TEXTURE0_ARB + ctx->pipeline.activeTmu); break;
    case GL_CLIENT_ACTIVE_TEXTURE_ARB:  params[0] = (GLint)(GL_TEXTURE0_ARB + ctx->pipeline.clientActiveTmu); break;
    case GL_TEXTURE_BINDING_2D:         params[0] = (GLint)ctx->pipeline.boundTex[ctx->pipeline.activeTmu]; break;
    case GL_DEPTH_BITS:        params[0] = 24; break;
    case GL_STENCIL_BITS:
    case GL_RED_BITS: case GL_GREEN_BITS: case GL_BLUE_BITS: case GL_ALPHA_BITS: params[0] = 8; break;
    case GL_DOUBLEBUFFER:      params[0] = ctx->doubleBuffer ? 1 : 0; break;
    case GL_UNPACK_ALIGNMENT:  params[0] = ctx->unpackAlignment; break;
    case GL_UNPACK_ROW_LENGTH: params[0] = ctx->unpackRowLength; break;
    case GL_PACK_ALIGNMENT:    params[0] = ctx->packAlignment; break;
    case GL_SHADE_MODEL:       params[0] = (GLint)ctx->pipeline.shadeModel; break;
    case GL_DEPTH_FUNC:        params[0] = (GLint)ctx->pipeline.depthFunc; break;
    case GL_BLEND_SRC:         params[0] = (GLint)ctx->pipeline.blendSrc; break;
    case GL_BLEND_DST:         params[0] = (GLint)ctx->pipeline.blendDst; break;
    case GL_CULL_FACE_MODE:    params[0] = (GLint)ctx->pipeline.cullFaceMode; break;
    case GL_FRONT_FACE:        params[0] = (GLint)ctx->pipeline.frontFace; break;
    default: params[0] = 0; break;
    }
}
static void APIENTRY gl_impl_GetFloatv(GLenum pname, GLfloat *params) {
    IGFXGL_CTX *ctx = C(); if (!ctx || !params) return;
    switch (pname) {
    case GL_MODELVIEW_MATRIX:  gl_copy(params, ctx->pipeline.mvStack[ctx->pipeline.mvTop], 16 * sizeof(float)); break;
    case GL_PROJECTION_MATRIX: gl_copy(params, ctx->pipeline.projStack[ctx->pipeline.projTop], 16 * sizeof(float)); break;
    case GL_TEXTURE_MATRIX:    gl_copy(params, ctx->pipeline.texStack[ctx->pipeline.activeTmu][ctx->pipeline.texTop[ctx->pipeline.activeTmu]], 16 * sizeof(float)); break;
    case GL_CURRENT_COLOR:     gl_copy(params, ctx->curColor, 4 * sizeof(float)); break;
    case GL_CURRENT_NORMAL:    gl_copy(params, ctx->curNormal, 3 * sizeof(float)); break;
    case GL_DEPTH_RANGE:       params[0] = ctx->pipeline.depthNear; params[1] = ctx->pipeline.depthFar; break;
    case GL_POINT_SIZE:        params[0] = ctx->pipeline.pointSize; break;
    case GL_LINE_WIDTH:        params[0] = ctx->pipeline.lineWidth; break;
    case GL_COLOR_CLEAR_VALUE: gl_copy(params, ctx->pipeline.clearColor, 4 * sizeof(float)); break;
    default: { GLint iv[4] = {0,0,0,0}; gl_impl_GetIntegerv(pname, iv); params[0] = (GLfloat)iv[0]; break; }
    }
}
static void APIENTRY gl_impl_GetDoublev(GLenum pname, GLdouble *params) {
    float f[16]; int i, n = 1;
    if (!params) return;
    if (pname == GL_MODELVIEW_MATRIX || pname == GL_PROJECTION_MATRIX || pname == GL_TEXTURE_MATRIX) n = 16;
    else if (pname == GL_VIEWPORT || pname == GL_SCISSOR_BOX || pname == GL_CURRENT_COLOR || pname == GL_COLOR_CLEAR_VALUE) n = 4;
    else if (pname == GL_CURRENT_NORMAL) n = 3;
    else if (pname == GL_DEPTH_RANGE) n = 2;
    gl_zero(f, sizeof(f));
    gl_impl_GetFloatv(pname, f);
    for (i = 0; i < n; i++) params[i] = (GLdouble)f[i];
}
static void APIENTRY gl_impl_GetBooleanv(GLenum pname, GLboolean *params) {
    GLint iv[4] = {0,0,0,0};
    if (!params) return;
    gl_impl_GetIntegerv(pname, iv);
    params[0] = iv[0] ? GL_TRUE : GL_FALSE;
}
static GLboolean APIENTRY gl_impl_AreTexturesResident(GLsizei n, const GLuint *tex, GLboolean *res) {
    GLsizei i; (void)tex;
    if (res) for (i = 0; i < n; i++) res[i] = GL_TRUE;
    return GL_TRUE;
}

/* Spec-safe no-op stubs for remaining unimplemented GL 1.1 slots (evaluators,
 * stipple, feedback, select, accum, etc.) — exact __stdcall stack cleanup! */
#define STUB_V(name, proto) static void APIENTRY stub_##name proto {}
#define STUB_R(name, ret, proto) static ret APIENTRY stub_##name proto { return (ret)0; }

STUB_V(EdgeFlag, (GLboolean f))
STUB_V(EdgeFlagv, (const GLboolean *f))
STUB_V(Indexd, (GLdouble c)) STUB_V(Indexdv, (const GLdouble *c))
STUB_V(Indexf, (GLfloat c))  STUB_V(Indexfv, (const GLfloat *c))
STUB_V(Indexi, (GLint c))    STUB_V(Indexiv, (const GLint *c))
STUB_V(Indexs, (GLshort c))  STUB_V(Indexsv, (const GLshort *c))
STUB_V(Indexub, (GLubyte c)) STUB_V(Indexubv, (const GLubyte *c))
STUB_V(ClipPlane, (GLenum p, const GLdouble *e))
STUB_V(LineStipple, (GLint f, GLushort p))
STUB_V(PolygonStipple, (const GLubyte *m))
STUB_V(Accum, (GLenum op, GLfloat val))
STUB_V(ClearAccum, (GLfloat r, GLfloat g, GLfloat b, GLfloat a))
STUB_V(ClearIndex, (GLfloat c))
STUB_V(IndexMask, (GLuint m))
STUB_V(DrawBuffer, (GLenum m))
STUB_V(ReadBuffer, (GLenum m))
STUB_V(LogicOp, (GLenum op))
STUB_V(Hint, (GLenum t, GLenum m))
STUB_V(PixelTransferf, (GLenum p, GLfloat v)) STUB_V(PixelTransferi, (GLenum p, GLint v))
STUB_V(PixelMapfv, (GLenum m, GLsizei s, const GLfloat *v))
STUB_V(PixelMapuiv, (GLenum m, GLsizei s, const GLuint *v))
STUB_V(PixelMapusv, (GLenum m, GLsizei s, const GLushort *v))
STUB_V(PixelZoom, (GLfloat x, GLfloat y))
STUB_V(CopyPixels, (GLint x, GLint y, GLsizei w, GLsizei h, GLenum t))
STUB_V(CopyTexImage1D, (GLenum tgt, GLint l, GLenum intf, GLint x, GLint y, GLsizei w, GLint b))
STUB_V(CopyTexImage2D, (GLenum tgt, GLint l, GLenum intf, GLint x, GLint y, GLsizei w, GLsizei h, GLint b))
STUB_V(CopyTexSubImage1D, (GLenum tgt, GLint l, GLint xo, GLint x, GLint y, GLsizei w))
STUB_V(CopyTexSubImage2D, (GLenum tgt, GLint l, GLint xo, GLint yo, GLint x, GLint y, GLsizei w, GLsizei h))
STUB_V(Map1d, (GLenum t, GLdouble u1, GLdouble u2, GLint st, GLint o, const GLdouble *p))
STUB_V(Map1f, (GLenum t, GLfloat u1, GLfloat u2, GLint st, GLint o, const GLfloat *p))
STUB_V(Map2d, (GLenum t, GLdouble u1, GLdouble u2, GLint us, GLint uo, GLdouble v1, GLdouble v2, GLint vs, GLint vo, const GLdouble *p))
STUB_V(Map2f, (GLenum t, GLfloat u1, GLfloat u2, GLint us, GLint uo, GLfloat v1, GLfloat v2, GLint vs, GLint vo, const GLfloat *p))
STUB_V(MapGrid1d, (GLint un, GLdouble u1, GLdouble u2))
STUB_V(MapGrid1f, (GLint un, GLfloat u1, GLfloat u2))
STUB_V(MapGrid2d, (GLint un, GLdouble u1, GLdouble u2, GLint vn, GLdouble v1, GLdouble v2))
STUB_V(MapGrid2f, (GLint un, GLfloat u1, GLfloat u2, GLint vn, GLfloat v1, GLfloat v2))
STUB_V(EvalCoord1d, (GLdouble u)) STUB_V(EvalCoord1dv, (const GLdouble *u))
STUB_V(EvalCoord1f, (GLfloat u))  STUB_V(EvalCoord1fv, (const GLfloat *u))
STUB_V(EvalCoord2d, (GLdouble u, GLdouble v)) STUB_V(EvalCoord2dv, (const GLdouble *u))
STUB_V(EvalCoord2f, (GLfloat u, GLfloat v))   STUB_V(EvalCoord2fv, (const GLfloat *u))
STUB_V(EvalMesh1, (GLenum m, GLint i1, GLint i2))
STUB_V(EvalMesh2, (GLenum m, GLint i1, GLint i2, GLint j1, GLint j2))
STUB_V(EvalPoint1, (GLint i))
STUB_V(EvalPoint2, (GLint i, GLint j))
STUB_V(InitNames, (void))
STUB_V(LoadName, (GLuint n))
STUB_V(PushName, (GLuint n))
STUB_V(PopName, (void))
STUB_V(PassThrough, (GLfloat t))
STUB_V(FeedbackBuffer, (GLsizei s, GLenum t, GLfloat *b))
STUB_V(SelectBuffer, (GLsizei s, GLuint *b))
STUB_R(RenderMode, GLint, (GLenum m))
STUB_V(GetClipPlane, (GLenum p, GLdouble *e))
STUB_V(GetLightfv, (GLenum l, GLenum p, GLfloat *v))
STUB_V(GetLightiv, (GLenum l, GLenum p, GLint *v))
STUB_V(GetMapdv, (GLenum t, GLenum q, GLdouble *v))
STUB_V(GetMapfv, (GLenum t, GLenum q, GLfloat *v))
STUB_V(GetMapiv, (GLenum t, GLenum q, GLint *v))
STUB_V(GetMaterialfv, (GLenum f, GLenum p, GLfloat *v))
STUB_V(GetMaterialiv, (GLenum f, GLenum p, GLint *v))
STUB_V(GetPixelMapfv, (GLenum m, GLfloat *v))
STUB_V(GetPixelMapuiv, (GLenum m, GLuint *v))
STUB_V(GetPixelMapusv, (GLenum m, GLushort *v))
STUB_V(GetPolygonStipple, (GLubyte *m))
STUB_V(GetTexEnvfv, (GLenum t, GLenum p, GLfloat *v))
STUB_V(GetTexEnviv, (GLenum t, GLenum p, GLint *v))
STUB_V(GetTexGendv, (GLenum c, GLenum p, GLdouble *v))
STUB_V(GetTexGenfv, (GLenum c, GLenum p, GLfloat *v))
STUB_V(GetTexGeniv, (GLenum c, GLenum p, GLint *v))
STUB_V(GetTexImage, (GLenum t, GLint l, GLenum f, GLenum ty, GLvoid *p))
STUB_V(GetTexParameterfv, (GLenum t, GLenum p, GLfloat *v))
STUB_V(GetTexParameteriv, (GLenum t, GLenum p, GLint *v))
STUB_V(GetTexLevelParameterfv, (GLenum t, GLint l, GLenum p, GLfloat *v))
STUB_V(GetTexLevelParameteriv, (GLenum t, GLint l, GLenum p, GLint *v))
STUB_V(GetPointerv, (GLenum p, GLvoid **params))
STUB_V(EdgeFlagPointer, (GLsizei s, const GLvoid *p))
STUB_V(IndexPointer, (GLenum t, GLsizei s, const GLvoid *p))
static void APIENTRY gl_impl_InterleavedArrays(GLenum format, GLsizei stride, const GLvoid *pointer) {
    IGFXGL_CTX *ctx = C();
    const uint8_t *base = (const uint8_t *)pointer;
    int tSize = 0, cSize = 0, vSize = 3, hasN = 0;
    GLenum cType = GL_FLOAT;
    uint32_t off = 0u, defStride;
    if (!ctx || !base) return;
    switch (format) {
    case GL_V2F:            vSize = 2; break;
    case GL_V3F:            vSize = 3; break;
    case GL_C4UB_V2F:       cSize = 4; cType = GL_UNSIGNED_BYTE; vSize = 2; break;
    case GL_C4UB_V3F:       cSize = 4; cType = GL_UNSIGNED_BYTE; vSize = 3; break;
    case GL_C3F_V3F:        cSize = 3; cType = GL_FLOAT; vSize = 3; break;
    case GL_N3F_V3F:        hasN = 1; vSize = 3; break;
    case GL_C4F_N3F_V3F:    cSize = 4; cType = GL_FLOAT; hasN = 1; vSize = 3; break;
    case GL_T2F_V3F:        tSize = 2; vSize = 3; break;
    case GL_T4F_V4F:        tSize = 4; vSize = 4; break;
    case GL_T2F_C4UB_V3F:   tSize = 2; cSize = 4; cType = GL_UNSIGNED_BYTE; vSize = 3; break;
    case GL_T2F_C3F_V3F:    tSize = 2; cSize = 3; cType = GL_FLOAT; vSize = 3; break;
    case GL_T2F_N3F_V3F:    tSize = 2; hasN = 1; vSize = 3; break;
    case GL_T2F_C4F_N3F_V3F: tSize = 2; cSize = 4; cType = GL_FLOAT; hasN = 1; vSize = 3; break;
    case GL_T4F_C4F_N3F_V4F: tSize = 4; cSize = 4; cType = GL_FLOAT; hasN = 1; vSize = 4; break;
    default: return;
    }
    defStride = (uint32_t)(tSize * 4) + (cSize ? ((cType == GL_UNSIGNED_BYTE) ? 4u : (uint32_t)(cSize * 4)) : 0u) +
                (hasN ? 12u : 0u) + (uint32_t)(vSize * 4);
    if (stride == 0) stride = (GLsizei)defStride;
    ctx->vaTex[0].enabled = 0; ctx->vaColor.enabled = 0; ctx->vaNormal.enabled = 0;
    if (tSize) {
        ctx->vaTex[0].enabled = 1; ctx->vaTex[0].size = tSize;
        ctx->vaTex[0].type = GL_FLOAT; ctx->vaTex[0].stride = stride;
        ctx->vaTex[0].ptr = base + off;
        off += (uint32_t)(tSize * 4);
    }
    if (cSize) {
        ctx->vaColor.enabled = 1; ctx->vaColor.size = cSize;
        ctx->vaColor.type = cType; ctx->vaColor.stride = stride;
        ctx->vaColor.ptr = base + off;
        off += (cType == GL_UNSIGNED_BYTE) ? 4u : (uint32_t)(cSize * 4);
    }
    if (hasN) {
        ctx->vaNormal.enabled = 1; ctx->vaNormal.size = 3;
        ctx->vaNormal.type = GL_FLOAT; ctx->vaNormal.stride = stride;
        ctx->vaNormal.ptr = base + off;
        off += 12u;
    }
    ctx->vaVertex.enabled = 1; ctx->vaVertex.size = vSize;
    ctx->vaVertex.type = GL_FLOAT; ctx->vaVertex.stride = stride;
    ctx->vaVertex.ptr = base + off;
}

STUB_V(PrioritizeTextures, (GLsizei n, const GLuint *t, const GLclampf *p))
STUB_V(PopClientAttrib, (void))
STUB_V(PushClientAttrib, (GLbitfield m))

/* ---- Dispatch Table Initialization -------------------------------------- */

void igfxgl_state_init_table(void) {
    GLDISPATCHTABLE *t = &g_glProcTable.glDispatchTable;
    g_glProcTable.cEntries = (int)OPENGL_VERSION_110_ENTRIES;

    #define SET(name, fn) t->name = (fn)
    SET(NewList, gl_impl_NewList);
    SET(EndList, gl_impl_EndList);
    SET(CallList, gl_impl_CallList);
    SET(CallLists, gl_impl_CallLists);
    SET(DeleteLists, gl_impl_DeleteLists);
    SET(GenLists, gl_impl_GenLists);
    SET(ListBase, gl_impl_ListBase);
    SET(Begin, gl_impl_Begin);
    SET(Bitmap, gl_impl_Bitmap);
    SET(Color3b, gl_impl_Color3b);   SET(Color3bv, gl_impl_Color3bv);
    SET(Color3d, gl_impl_Color3d);   SET(Color3dv, gl_impl_Color3dv);
    SET(Color3f, gl_impl_Color3f);   SET(Color3fv, gl_impl_Color3fv);
    SET(Color3i, gl_impl_Color3i);   SET(Color3iv, gl_impl_Color3iv);
    SET(Color3s, gl_impl_Color3s);   SET(Color3sv, gl_impl_Color3sv);
    SET(Color3ub, gl_impl_Color3ub); SET(Color3ubv, gl_impl_Color3ubv);
    SET(Color3ui, gl_impl_Color3ui); SET(Color3uiv, gl_impl_Color3uiv);
    SET(Color3us, gl_impl_Color3us); SET(Color3usv, gl_impl_Color3usv);
    SET(Color4b, gl_impl_Color4b);   SET(Color4bv, gl_impl_Color4bv);
    SET(Color4d, gl_impl_Color4d);   SET(Color4dv, gl_impl_Color4dv);
    SET(Color4f, gl_impl_Color4f);   SET(Color4fv, gl_impl_Color4fv);
    SET(Color4i, gl_impl_Color4i);   SET(Color4iv, gl_impl_Color4iv);
    SET(Color4s, gl_impl_Color4s);   SET(Color4sv, gl_impl_Color4sv);
    SET(Color4ub, gl_impl_Color4ub); SET(Color4ubv, gl_impl_Color4ubv);
    SET(Color4ui, gl_impl_Color4ui); SET(Color4uiv, gl_impl_Color4uiv);
    SET(Color4us, gl_impl_Color4us); SET(Color4usv, gl_impl_Color4usv);
    SET(EdgeFlag, stub_EdgeFlag);    SET(EdgeFlagv, stub_EdgeFlagv);
    SET(End, gl_impl_End);
    SET(Indexd, stub_Indexd); SET(Indexdv, stub_Indexdv);
    SET(Indexf, stub_Indexf); SET(Indexfv, stub_Indexfv);
    SET(Indexi, stub_Indexi); SET(Indexiv, stub_Indexiv);
    SET(Indexs, stub_Indexs); SET(Indexsv, stub_Indexsv);
    SET(Normal3b, gl_impl_Normal3b); SET(Normal3bv, gl_impl_Normal3bv);
    SET(Normal3d, gl_impl_Normal3d); SET(Normal3dv, gl_impl_Normal3dv);
    SET(Normal3f, gl_impl_Normal3f); SET(Normal3fv, gl_impl_Normal3fv);
    SET(Normal3i, gl_impl_Normal3i); SET(Normal3iv, gl_impl_Normal3iv);
    SET(Normal3s, gl_impl_Normal3s); SET(Normal3sv, gl_impl_Normal3sv);
    SET(RasterPos2d, gl_impl_RasterPos2d); SET(RasterPos2dv, gl_impl_RasterPos2dv);
    SET(RasterPos2f, gl_impl_RasterPos2f); SET(RasterPos2fv, gl_impl_RasterPos2fv);
    SET(RasterPos2i, gl_impl_RasterPos2i); SET(RasterPos2iv, gl_impl_RasterPos2iv);
    SET(RasterPos2s, gl_impl_RasterPos2s); SET(RasterPos2sv, gl_impl_RasterPos2sv);
    SET(RasterPos3d, gl_impl_RasterPos3d); SET(RasterPos3dv, gl_impl_RasterPos3dv);
    SET(RasterPos3f, gl_impl_RasterPos3f); SET(RasterPos3fv, gl_impl_RasterPos3fv);
    SET(RasterPos3i, gl_impl_RasterPos3i); SET(RasterPos3iv, gl_impl_RasterPos3iv);
    SET(RasterPos3s, gl_impl_RasterPos3s); SET(RasterPos3sv, gl_impl_RasterPos3sv);
    SET(RasterPos4d, gl_impl_RasterPos4d); SET(RasterPos4dv, gl_impl_RasterPos4dv);
    SET(RasterPos4f, gl_impl_RasterPos4f); SET(RasterPos4fv, gl_impl_RasterPos4fv);
    SET(RasterPos4i, gl_impl_RasterPos4i); SET(RasterPos4iv, gl_impl_RasterPos4iv);
    SET(RasterPos4s, gl_impl_RasterPos4s); SET(RasterPos4sv, gl_impl_RasterPos4sv);
    SET(Rectd, gl_impl_Rectd); SET(Rectdv, gl_impl_Rectdv);
    SET(Rectf, gl_impl_Rectf); SET(Rectfv, gl_impl_Rectfv);
    SET(Recti, gl_impl_Recti); SET(Rectiv, gl_impl_Rectiv);
    SET(Rects, gl_impl_Rects); SET(Rectsv, gl_impl_Rectsv);
    SET(TexCoord1d, gl_impl_TexCoord1d); SET(TexCoord1dv, gl_impl_TexCoord1dv);
    SET(TexCoord1f, gl_impl_TexCoord1f); SET(TexCoord1fv, gl_impl_TexCoord1fv);
    SET(TexCoord1i, gl_impl_TexCoord1i); SET(TexCoord1iv, gl_impl_TexCoord1iv);
    SET(TexCoord1s, gl_impl_TexCoord1s); SET(TexCoord1sv, gl_impl_TexCoord1sv);
    SET(TexCoord2d, gl_impl_TexCoord2d); SET(TexCoord2dv, gl_impl_TexCoord2dv);
    SET(TexCoord2f, gl_impl_TexCoord2f); SET(TexCoord2fv, gl_impl_TexCoord2fv);
    SET(TexCoord2i, gl_impl_TexCoord2i); SET(TexCoord2iv, gl_impl_TexCoord2iv);
    SET(TexCoord2s, gl_impl_TexCoord2s); SET(TexCoord2sv, gl_impl_TexCoord2sv);
    SET(TexCoord3d, gl_impl_TexCoord3d); SET(TexCoord3dv, gl_impl_TexCoord3dv);
    SET(TexCoord3f, gl_impl_TexCoord3f); SET(TexCoord3fv, gl_impl_TexCoord3fv);
    SET(TexCoord3i, gl_impl_TexCoord3i); SET(TexCoord3iv, gl_impl_TexCoord3iv);
    SET(TexCoord3s, gl_impl_TexCoord3s); SET(TexCoord3sv, gl_impl_TexCoord3sv);
    SET(TexCoord4d, gl_impl_TexCoord4d); SET(TexCoord4dv, gl_impl_TexCoord4dv);
    SET(TexCoord4f, gl_impl_TexCoord4f); SET(TexCoord4fv, gl_impl_TexCoord4fv);
    SET(TexCoord4i, gl_impl_TexCoord4i); SET(TexCoord4iv, gl_impl_TexCoord4iv);
    SET(TexCoord4s, gl_impl_TexCoord4s); SET(TexCoord4sv, gl_impl_TexCoord4sv);
    SET(Vertex2d, gl_impl_Vertex2d); SET(Vertex2dv, gl_impl_Vertex2dv);
    SET(Vertex2f, gl_impl_Vertex2f); SET(Vertex2fv, gl_impl_Vertex2fv);
    SET(Vertex2i, gl_impl_Vertex2i); SET(Vertex2iv, gl_impl_Vertex2iv);
    SET(Vertex2s, gl_impl_Vertex2s); SET(Vertex2sv, gl_impl_Vertex2sv);
    SET(Vertex3d, gl_impl_Vertex3d); SET(Vertex3dv, gl_impl_Vertex3dv);
    SET(Vertex3f, gl_impl_Vertex3f); SET(Vertex3fv, gl_impl_Vertex3fv);
    SET(Vertex3i, gl_impl_Vertex3i); SET(Vertex3iv, gl_impl_Vertex3iv);
    SET(Vertex3s, gl_impl_Vertex3s); SET(Vertex3sv, gl_impl_Vertex3sv);
    SET(Vertex4d, gl_impl_Vertex4d); SET(Vertex4dv, gl_impl_Vertex4dv);
    SET(Vertex4f, gl_impl_Vertex4f); SET(Vertex4fv, gl_impl_Vertex4fv);
    SET(Vertex4i, gl_impl_Vertex4i); SET(Vertex4iv, gl_impl_Vertex4iv);
    SET(Vertex4s, gl_impl_Vertex4s); SET(Vertex4sv, gl_impl_Vertex4sv);
    SET(ClipPlane, stub_ClipPlane);
    SET(ColorMaterial, gl_impl_ColorMaterial);
    SET(CullFace, gl_impl_CullFace);
    SET(Fogf, gl_impl_Fogf);   SET(Fogfv, gl_impl_Fogfv);
    SET(Fogi, gl_impl_Fogi);   SET(Fogiv, gl_impl_Fogiv);
    SET(FrontFace, gl_impl_FrontFace);
    SET(Hint, stub_Hint);
    SET(Lightf, gl_impl_Lightf); SET(Lightfv, gl_impl_Lightfv);
    SET(Lighti, gl_impl_Lighti); SET(Lightiv, gl_impl_Lightiv);
    SET(LightModelf, gl_impl_LightModelf); SET(LightModelfv, gl_impl_LightModelfv);
    SET(LightModeli, gl_impl_LightModeli); SET(LightModeliv, gl_impl_LightModeliv);
    SET(LineStipple, stub_LineStipple);
    SET(LineWidth, gl_impl_LineWidth);
    SET(Materialf, gl_impl_Materialf); SET(Materialfv, gl_impl_Materialfv);
    SET(Materiali, gl_impl_Materiali); SET(Materialiv, gl_impl_Materialiv);
    SET(PointSize, gl_impl_PointSize);
    SET(PolygonMode, gl_impl_PolygonMode);
    SET(PolygonStipple, stub_PolygonStipple);
    SET(Scissor, gl_impl_Scissor);
    SET(ShadeModel, gl_impl_ShadeModel);
    SET(TexParameterf, gl_impl_TexParameterf); SET(TexParameterfv, gl_impl_TexParameterfv);
    SET(TexParameteri, gl_impl_TexParameteri); SET(TexParameteriv, gl_impl_TexParameteriv);
    SET(TexImage1D, gl_impl_TexImage1D); SET(TexImage2D, gl_impl_TexImage2D);
    SET(TexEnvf, gl_impl_TexEnvf); SET(TexEnvfv, gl_impl_TexEnvfv);
    SET(TexEnvi, gl_impl_TexEnvi); SET(TexEnviv, gl_impl_TexEnviv);
    SET(TexGend, gl_impl_TexGend); SET(TexGendv, gl_impl_TexGendv);
    SET(TexGenf, gl_impl_TexGenf); SET(TexGenfv, gl_impl_TexGenfv);
    SET(TexGeni, gl_impl_TexGeni); SET(TexGeniv, gl_impl_TexGeniv);
    SET(FeedbackBuffer, stub_FeedbackBuffer);
    SET(SelectBuffer, stub_SelectBuffer);
    SET(RenderMode, stub_RenderMode);
    SET(InitNames, stub_InitNames);
    SET(LoadName, stub_LoadName);
    SET(PassThrough, stub_PassThrough);
    SET(PopName, stub_PopName);
    SET(PushName, stub_PushName);
    SET(DrawBuffer, stub_DrawBuffer);
    SET(Clear, gl_impl_Clear);
    SET(ClearAccum, stub_ClearAccum);
    SET(ClearIndex, stub_ClearIndex);
    SET(ClearColor, gl_impl_ClearColor);
    SET(ClearStencil, gl_impl_ClearStencil);
    SET(ClearDepth, gl_impl_ClearDepth);
    SET(StencilMask, gl_impl_StencilMask);
    SET(ColorMask, gl_impl_ColorMask);
    SET(DepthMask, gl_impl_DepthMask);
    SET(IndexMask, stub_IndexMask);
    SET(Accum, stub_Accum);
    SET(Disable, gl_impl_Disable);
    SET(Enable, gl_impl_Enable);
    SET(Finish, gl_impl_Finish);
    SET(Flush, gl_impl_Flush);
    SET(PopAttrib, gl_impl_PopAttrib);
    SET(PushAttrib, gl_impl_PushAttrib);
    SET(Map1d, stub_Map1d); SET(Map1f, stub_Map1f);
    SET(Map2d, stub_Map2d); SET(Map2f, stub_Map2f);
    SET(MapGrid1d, stub_MapGrid1d); SET(MapGrid1f, stub_MapGrid1f);
    SET(MapGrid2d, stub_MapGrid2d); SET(MapGrid2f, stub_MapGrid2f);
    SET(EvalCoord1d, stub_EvalCoord1d); SET(EvalCoord1dv, stub_EvalCoord1dv);
    SET(EvalCoord1f, stub_EvalCoord1f); SET(EvalCoord1fv, stub_EvalCoord1fv);
    SET(EvalCoord2d, stub_EvalCoord2d); SET(EvalCoord2dv, stub_EvalCoord2dv);
    SET(EvalCoord2f, stub_EvalCoord2f); SET(EvalCoord2fv, stub_EvalCoord2fv);
    SET(EvalMesh1, stub_EvalMesh1); SET(EvalPoint1, stub_EvalPoint1);
    SET(EvalMesh2, stub_EvalMesh2); SET(EvalPoint2, stub_EvalPoint2);
    SET(AlphaFunc, gl_impl_AlphaFunc);
    SET(BlendFunc, gl_impl_BlendFunc);
    SET(LogicOp, stub_LogicOp);
    SET(StencilFunc, gl_impl_StencilFunc);
    SET(StencilOp, gl_impl_StencilOp);
    SET(DepthFunc, gl_impl_DepthFunc);
    SET(PixelZoom, stub_PixelZoom);
    SET(PixelTransferf, stub_PixelTransferf); SET(PixelTransferi, stub_PixelTransferi);
    SET(PixelStoref, gl_impl_PixelStoref); SET(PixelStorei, gl_impl_PixelStorei);
    SET(PixelMapfv, stub_PixelMapfv); SET(PixelMapuiv, stub_PixelMapuiv); SET(PixelMapusv, stub_PixelMapusv);
    SET(ReadBuffer, stub_ReadBuffer);
    SET(CopyPixels, stub_CopyPixels);
    SET(ReadPixels, gl_impl_ReadPixels);
    SET(DrawPixels, gl_impl_DrawPixels);
    SET(GetBooleanv, gl_impl_GetBooleanv);
    SET(GetClipPlane, stub_GetClipPlane);
    SET(GetDoublev, gl_impl_GetDoublev);
    SET(GetError, gl_impl_GetError);
    SET(GetFloatv, gl_impl_GetFloatv);
    SET(GetIntegerv, gl_impl_GetIntegerv);
    SET(GetLightfv, stub_GetLightfv); SET(GetLightiv, stub_GetLightiv);
    SET(GetMapdv, stub_GetMapdv); SET(GetMapfv, stub_GetMapfv); SET(GetMapiv, stub_GetMapiv);
    SET(GetMaterialfv, stub_GetMaterialfv); SET(GetMaterialiv, stub_GetMaterialiv);
    SET(GetPixelMapfv, stub_GetPixelMapfv); SET(GetPixelMapuiv, stub_GetPixelMapuiv); SET(GetPixelMapusv, stub_GetPixelMapusv);
    SET(GetPolygonStipple, stub_GetPolygonStipple);
    SET(GetString, gl_impl_GetString);
    SET(GetTexEnvfv, stub_GetTexEnvfv); SET(GetTexEnviv, stub_GetTexEnviv);
    SET(GetTexGendv, stub_GetTexGendv); SET(GetTexGenfv, stub_GetTexGenfv); SET(GetTexGeniv, stub_GetTexGeniv);
    SET(GetTexImage, stub_GetTexImage);
    SET(GetTexParameterfv, stub_GetTexParameterfv); SET(GetTexParameteriv, stub_GetTexParameteriv);
    SET(GetTexLevelParameterfv, stub_GetTexLevelParameterfv); SET(GetTexLevelParameteriv, stub_GetTexLevelParameteriv);
    SET(IsEnabled, gl_impl_IsEnabled);
    SET(IsList, gl_impl_IsList);
    SET(DepthRange, gl_impl_DepthRange);
    SET(Frustum, gl_impl_Frustum);
    SET(LoadIdentity, gl_impl_LoadIdentity);
    SET(LoadMatrixf, gl_impl_LoadMatrixf); SET(LoadMatrixd, gl_impl_LoadMatrixd);
    SET(MatrixMode, gl_impl_MatrixMode);
    SET(MultMatrixf, gl_impl_MultMatrixf); SET(MultMatrixd, gl_impl_MultMatrixd);
    SET(Ortho, gl_impl_Ortho);
    SET(PopMatrix, gl_impl_PopMatrix);
    SET(PushMatrix, gl_impl_PushMatrix);
    SET(Rotated, gl_impl_Rotated); SET(Rotatef, gl_impl_Rotatef);
    SET(Scaled, gl_impl_Scaled);   SET(Scalef, gl_impl_Scalef);
    SET(Translated, gl_impl_Translated); SET(Translatef, gl_impl_Translatef);
    SET(Viewport, gl_impl_Viewport);
    SET(ArrayElement, gl_impl_ArrayElement);
    SET(BindTexture, gl_impl_BindTexture);
    SET(ColorPointer, gl_impl_ColorPointer);
    SET(DisableClientState, gl_impl_DisableClientState);
    SET(DrawArrays, gl_impl_DrawArrays);
    SET(DrawElements, gl_impl_DrawElements);
    SET(EdgeFlagPointer, stub_EdgeFlagPointer);
    SET(EnableClientState, gl_impl_EnableClientState);
    SET(IndexPointer, stub_IndexPointer);
    SET(Indexub, stub_Indexub); SET(Indexubv, stub_Indexubv);
    SET(InterleavedArrays, gl_impl_InterleavedArrays);
    SET(NormalPointer, gl_impl_NormalPointer);
    SET(PolygonOffset, gl_impl_PolygonOffset);
    SET(TexCoordPointer, gl_impl_TexCoordPointer);
    SET(VertexPointer, gl_impl_VertexPointer);
    SET(AreTexturesResident, gl_impl_AreTexturesResident);
    SET(CopyTexImage1D, stub_CopyTexImage1D);
    SET(CopyTexImage2D, stub_CopyTexImage2D);
    SET(CopyTexSubImage1D, stub_CopyTexSubImage1D);
    SET(CopyTexSubImage2D, stub_CopyTexSubImage2D);
    SET(DeleteTextures, gl_impl_DeleteTextures);
    SET(GenTextures, gl_impl_GenTextures);
    SET(GetPointerv, stub_GetPointerv);
    SET(IsTexture, gl_impl_IsTexture);
    SET(PrioritizeTextures, stub_PrioritizeTextures);
    SET(TexSubImage1D, gl_impl_TexSubImage1D);
    SET(TexSubImage2D, gl_impl_TexSubImage2D);
    SET(PopClientAttrib, stub_PopClientAttrib);
    SET(PushClientAttrib, stub_PushClientAttrib);
    #undef SET
}

PROC igfxgl_state_get_proc(LPCSTR name) {
    if (!name) return NULL;
    if (gl_streq(name, "glActiveTextureARB"))       return (PROC)(ULONG_PTR)gl_ext_ActiveTextureARB;
    if (gl_streq(name, "glClientActiveTextureARB")) return (PROC)(ULONG_PTR)gl_ext_ClientActiveTextureARB;
    if (gl_streq(name, "glMultiTexCoord2fARB"))     return (PROC)(ULONG_PTR)gl_ext_MultiTexCoord2fARB;
    if (gl_streq(name, "glMultiTexCoord2fvARB"))    return (PROC)(ULONG_PTR)gl_ext_MultiTexCoord2fvARB;
    if (gl_streq(name, "glMultiTexCoord2dARB"))     return (PROC)(ULONG_PTR)gl_ext_MultiTexCoord2dARB;
    if (gl_streq(name, "glMultiTexCoord2iARB"))     return (PROC)(ULONG_PTR)gl_ext_MultiTexCoord2iARB;
    if (gl_streq(name, "glLockArraysEXT"))          return (PROC)(ULONG_PTR)gl_ext_LockArraysEXT;
    if (gl_streq(name, "glUnlockArraysEXT"))        return (PROC)(ULONG_PTR)gl_ext_UnlockArraysEXT;
    if (gl_streq(name, "glAddSwapHintRectWIN"))     return (PROC)(ULONG_PTR)gl_ext_AddSwapHintRectWIN;
    return NULL;
}
