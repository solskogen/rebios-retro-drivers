/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * igfxgl_rast.c - Portable OpenGL 1.1+ T&L, Frustum Clipper & Band Rasterizer
 *
 * Key properties:
 *   - 6-plane clip-space Sutherland-Hodgman clipper (interpolating color, fog,
 *     and 2 sets of (s, t, q) texcoords)
 *   - Full GL 1.1 fixed-function lighting (8 lights, spot, attenuation, two-side,
 *     color material, normalize), flat/smooth shading, fog (LINEAR/EXP/EXP2)
 *   - 2-TMU perspective-correct texture mapping (16-pixel 1/w subdivision),
 *     NEAREST/LINEAR, REPEAT/CLAMP, mipmap LOD selection, sphere/linear texgen
 *   - Z-buffered GL_FILL, GL_LINE (wireframe), GL_POINT, stencil, alpha test,
 *     all GL 1.1 blend modes, color mask, polygon offset
 *   - Strictly disjoint horizontal band rasterization [bandY0, bandY1) for
 *     bit-exact multi-threaded 4-core rendering
 */
#include "igfxgl_rast.h"
#include "igfxgl_math.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
static void *gl_zalloc(size_t n) {
    return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n);
}
static void *gl_realloc(void *p, size_t n) {
    if (!p) return gl_zalloc(n);
    return HeapReAlloc(GetProcessHeap(), 0, p, n);
}
static void gl_free(void *p) {
    if (p) HeapFree(GetProcessHeap(), 0, p);
}
#else
#include <stdlib.h>
#include <string.h>
static void *gl_zalloc(size_t n) { return calloc(1, n); }
static void *gl_realloc(void *p, size_t n) { return realloc(p, n); }
static void gl_free(void *p) { free(p); }
#endif

static void gl_memzero(void *p, size_t n) {
    uint8_t *b = (uint8_t *)p;
    size_t i;
    for (i = 0; i < n; i++) b[i] = 0u;
}

static __inline uint8_t gl_f2u8(float x) {
    int v = gl_ftoi_round(x * 255.0f);
    if (v < 0) return 0u;
    if (v > 255) return 255u;
    return (uint8_t)v;
}

static __inline void gl_fill_u32(uint32_t *dst, uint32_t val, uint32_t count) {
    if (count == 0u) return;
#if defined(__i386__) && !defined(__IGFXGL_HOST_TEST__)
    __asm__ __volatile__(
        "cld\n\t"
        "rep stosl"
        : "+D"(dst), "+c"(count)
        : "a"(val)
        : "memory", "cc");
#else
    {
        uint32_t i;
        for (i = 0u; i < count; i++) dst[i] = val;
    }
#endif
}

static __inline uint32_t gl_pack_bgra(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    return ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

static __inline uint32_t gl_pack_bgra_f(float r, float g, float b, float a) {
    return gl_pack_bgra(gl_f2u8(r), gl_f2u8(g), gl_f2u8(b), gl_f2u8(a));
}

static __inline uint32_t gl_f2u(float x) {
    union { float f; uint32_t u; } v;
    v.f = x;
    return v.u;
}

static __inline int gl_fabs_lt_u(float x, uint32_t maxBits) {
    return (gl_f2u(x) & 0x7FFFFFFFu) < maxBits;
}

/* ---- Pipeline Init / Free / State Snapshot ------------------------------ */

void igfxgl_pipeline_init(IGFXGL_PIPELINE *p) {
    uint32_t i;
    gl_memzero(p, sizeof(*p));

    p->matrixMode = 0x1700u; /* GL_MODELVIEW */
    gl_mat4_identity(p->mvStack[0]);
    gl_mat4_identity(p->projStack[0]);
    for (i = 0; i < IGFXGL_MAX_TMU; i++) {
        gl_mat4_identity(p->texStack[i][0]);
        p->texEnvMode[i] = IGFXGL_MODULATE;
        p->texGenModeS[i] = IGFXGL_EYE_LINEAR;
        p->texGenModeT[i] = IGFXGL_EYE_LINEAR;
        p->texGenPlaneS[i][0] = 1.0f;
        p->texGenPlaneT[i][1] = 1.0f;
    }
    p->mvpDirty = 1;
    p->normalDirty = 1;
    p->texIdentity[0] = 1;
    p->texIdentity[1] = 1;

    p->depthNear = 0.0f;
    p->depthFar = 1.0f;
    p->clearDepth = 1.0f;
    p->depthMask = 1;
    p->depthFunc = IGFXGL_LESS;
    p->cullFaceMode = IGFXGL_BACK;
    p->frontFace = IGFXGL_CCW;
    p->polyModeFront = IGFXGL_FILL;
    p->polyModeBack = IGFXGL_FILL;
    p->shadeModel = IGFXGL_SMOOTH;
    p->blendSrc = IGFXGL_ONE;
    p->blendDst = IGFXGL_ZERO;
    p->alphaFunc = IGFXGL_ALWAYS;
    p->stencilFunc = IGFXGL_ALWAYS;
    p->stencilMask = 0xFFu;
    p->stencilWriteMask = 0xFFu;
    p->stencilFail = IGFXGL_KEEP;
    p->stencilZFail = IGFXGL_KEEP;
    p->stencilZPass = IGFXGL_KEEP;
    p->colorMask = 0x0Fu;
    p->fogMode = IGFXGL_EXP;
    p->fogDensity = 1.0f;
    p->fogEnd = 1.0f;
    p->pointSize = 1.0f;
    p->lineWidth = 1.0f;

    p->colorMaterialFace = IGFXGL_FRONT_AND_BACK;
    p->colorMaterialMode = 0x1602u; /* GL_AMBIENT_AND_DIFFUSE */
    p->lightModelAmbient[0] = 0.2f;
    p->lightModelAmbient[1] = 0.2f;
    p->lightModelAmbient[2] = 0.2f;
    p->lightModelAmbient[3] = 1.0f;

    for (i = 0; i < IGFXGL_MAX_LIGHTS; i++) {
        IGFXGL_LIGHT *l = &p->lights[i];
        l->ambient[3] = 1.0f;
        l->position[2] = 1.0f; /* directional along +Z */
        l->spotDir[2] = -1.0f;
        l->spotCutoff = 180.0f;
        l->constAtten = 1.0f;
        if (i == 0u) {
            l->diffuse[0] = l->diffuse[1] = l->diffuse[2] = l->diffuse[3] = 1.0f;
            l->specular[0] = l->specular[1] = l->specular[2] = l->specular[3] = 1.0f;
        } else {
            l->diffuse[3] = 1.0f;
            l->specular[3] = 1.0f;
        }
    }

    p->matFront.ambient[0] = p->matFront.ambient[1] = p->matFront.ambient[2] = 0.2f;
    p->matFront.ambient[3] = 1.0f;
    p->matFront.diffuse[0] = p->matFront.diffuse[1] = p->matFront.diffuse[2] = 0.8f;
    p->matFront.diffuse[3] = 1.0f;
    p->matFront.specular[3] = 1.0f;
    p->matFront.emission[3] = 1.0f;
    p->matBack = p->matFront;

    p->primCap = 1024u;
    p->prims = (IGFXGL_PRIM *)gl_zalloc(p->primCap * sizeof(IGFXGL_PRIM));
    p->primBounds = (uint32_t *)gl_zalloc(p->primCap * sizeof(uint32_t));
    p->stateCap = 64u;
    p->states = (IGFXGL_PRIM_STATE *)gl_zalloc(p->stateCap * sizeof(IGFXGL_PRIM_STATE));
    p->stateDirty = 1;
    p->lightsDirty = 1;
    p->lightGeomDirty = 1;
    p->batchMinY = 32767;
    p->batchMaxY = 0;
    p->useMmx = igfxgl_detect_mmx();
    p->useSse2 = igfxgl_detect_sse2();
    p->useSse41 = igfxgl_detect_sse41();
    p->useAvx2 = igfxgl_detect_avx2();
}

void igfxgl_pipeline_free(IGFXGL_PIPELINE *p) {
    uint32_t sl, s;
    if (!p) return;
    gl_free(p->prims);
    gl_free(p->primBounds);
    gl_free(p->binIdx);
    gl_free(p->preTris);
    gl_free(p->states);
    gl_free(p->fastLines);
    gl_free(p->fastLineBounds);
    gl_free(p->xformVerts);
    for (sl = 0u; sl < IGFXGL_MAX_LINE_SLICES; sl++) {
        for (s = 0u; s < IGFXGL_MAX_LINE_STRIPS; s++) {
            gl_free(p->lineSliceBins[sl].idx[s]);
            p->lineSliceBins[sl].idx[s] = NULL;
            p->lineSliceBins[sl].count[s] = 0u;
            p->lineSliceBins[sl].cap[s] = 0u;
        }
        gl_free(p->lineSliceBins[sl].slow);
        gl_free(p->lineSliceBins[sl].slowBounds);
        p->lineSliceBins[sl].slow = NULL;
        p->lineSliceBins[sl].slowBounds = NULL;
        p->lineSliceBins[sl].slowCount = 0u;
        p->lineSliceBins[sl].slowCap = 0u;
    }
    p->lineDirectNumSlices = 0;
    p->lineDirectNumStrips = 0;
    p->lineDirectYStart = 0;
    p->lineDirectStripH = 0;
    p->lineDirectIdx = NULL;
    p->lineDirectPairs = NULL;
    gl_free(p->deferLineCmds);
    p->deferLineCmds = NULL;
    p->deferLineCmdCount = 0u;
    p->deferLineCmdCap = 0u;
    p->deferLineVertUsed = 0u;
    p->deferLineTotalPrims = 0u;
    gl_free(p->xformPos);
    gl_free(p->xformBox);
    p->xformPos = NULL;
    p->xformBox = NULL;
    p->xformPosCap = 0u;
    gl_free(p->quadScratchPrims);
    gl_free(p->quadScratchBounds);
    p->prims = NULL;
    p->primBounds = NULL;
    p->binIdx = NULL;
    p->binCap = 0u;
    p->binValid = 0;
    p->preTris = NULL;
    p->preTriCap = 0u;
    p->preTrisValid = 0;
    p->states = NULL;
    p->fastLines = NULL;
    p->fastLineBounds = NULL;
    p->fastLineCap = 0u;
    p->fastLineNumSlices = 0;
    p->xformVerts = NULL;
    p->xformVertCap = 0u;
    p->quadScratchPrims = NULL;
    p->quadScratchBounds = NULL;
    p->quadScratchCap = 0u;
    p->primCount = 0u;
    p->primCap = 0u;
    p->stateCount = 0u;
    p->stateCap = 0u;
}

void igfxgl_pipeline_update_matrices(IGFXGL_PIPELINE *p) {
    if (p->mvpDirty) {
        gl_mat4_mul(p->mvp, p->projStack[p->projTop], p->mvStack[p->mvTop]);
        p->mvpDirty = 0;
    }
    if (p->normalDirty &&
        (p->lightingEnable || p->texGenS[0] || p->texGenT[0] ||
         p->texGenS[1] || p->texGenT[1])) {
        gl_mat4_normal_mat3(p->normalMat, p->mvStack[p->mvTop]);
        p->normalDirty = 0;
    }
}

void igfxgl_pipeline_reset_batch(IGFXGL_PIPELINE *p) {
    if (p->stateCount > 0u) {
        gl_memzero(p->stateHash, sizeof(p->stateHash));
    }
    p->primCount = 0u;
    p->stateCount = 0u;
    p->stateDirty = 1;
    p->directStateValid = 0;
    p->binValid = 0;
    p->preTrisValid = 0;
    p->lastStatValid = 0;
    p->batchMinY = 32767;
    p->batchMaxY = 0;
}

static void gl_fill_state(const IGFXGL_PIPELINE *p, IGFXGL_PRIM_STATE *s) {
    uint32_t flags = 0u;
    uint32_t t;

    if (p->depthTest) flags |= IGFXGL_PF_DEPTH_TEST;
    if (p->depthMask) flags |= IGFXGL_PF_DEPTH_WRITE;
    if (p->blendEnable) flags |= IGFXGL_PF_BLEND;
    if (p->alphaTestEnable) flags |= IGFXGL_PF_ALPHA_TEST;
    if (p->stencilTestEnable) flags |= IGFXGL_PF_STENCIL_TEST;
    if (p->fogEnable) flags |= IGFXGL_PF_FOG;
    if (p->shadeModel == IGFXGL_FLAT) flags |= IGFXGL_PF_FLAT;
    if ((p->colorMask & 0x0Fu) == 0x0Fu) flags |= IGFXGL_PF_COLOR_MASK_ALL;
    if (p->polyOffsetFill) flags |= IGFXGL_PF_OFFSET_FILL;
    if (p->scissorEnable) flags |= IGFXGL_PF_SCISSOR;

    s->depthFunc = (uint16_t)p->depthFunc;
    s->colorMask = p->colorMask;
    if (flags & IGFXGL_PF_ALPHA_TEST) {
        s->alphaFunc = (uint16_t)p->alphaFunc;
        s->alphaRef = gl_f2u8(p->alphaRef);
    }
    if (flags & IGFXGL_PF_BLEND) {
        s->blendSrc = (uint16_t)p->blendSrc;
        s->blendDst = (uint16_t)p->blendDst;
    }
    if (flags & IGFXGL_PF_STENCIL_TEST) {
        s->stencilFunc = (uint16_t)p->stencilFunc;
        s->stencilRef = (uint8_t)(p->stencilRef & 0xFFu);
        s->stencilMask = (uint8_t)(p->stencilMask & 0xFFu);
        s->stencilWriteMask = (uint8_t)(p->stencilWriteMask & 0xFFu);
        s->stencilFail = (uint16_t)p->stencilFail;
        s->stencilZFail = (uint16_t)p->stencilZFail;
        s->stencilZPass = (uint16_t)p->stencilZPass;
    }
    if (flags & IGFXGL_PF_OFFSET_FILL) {
        s->polyOffsetFactor = p->polyOffsetFactor;
        s->polyOffsetUnits = p->polyOffsetUnits;
    }
    if (flags & IGFXGL_PF_FOG) {
        s->fogColor = gl_pack_bgra_f(p->fogColor[0], p->fogColor[1], p->fogColor[2], 1.0f) & 0x00FFFFFFu;
    }

    for (t = 0u; t < IGFXGL_MAX_TMU; t++) {
        s->tex[t] = NULL;
        if ((p->texEnable2D[t] || p->texEnable1D[t]) && p->resolve_tex) {
            const IGFXGL_TEX_OBJ *to = p->resolve_tex(p->texUser, p->boundTex[t]);
            if (to && to->levels[0].pixels && to->levels[0].width > 0u && to->levels[0].height > 0u) {
                s->tex[t] = to;
                s->texEnvMode[t] = (uint16_t)p->texEnvMode[t];
                flags |= (t == 0u) ? IGFXGL_PF_TEX0 : IGFXGL_PF_TEX1;
            }
        }
    }
    s->flags = flags;
}

void igfxgl_pipeline_fill_state(const IGFXGL_PIPELINE *p, IGFXGL_PRIM_STATE *s) {
    gl_memzero(s, sizeof(*s));
    gl_fill_state(p, s);
}

int igfxgl_pipeline_ensure_fast_lines(IGFXGL_PIPELINE *p, uint32_t cap) {
    IGFXGL_COMPACT_LINE *nl;
    uint32_t *nb;
    if (!p) return 0;
    if (cap == 0u) return 1;
    if (p->fastLines && p->fastLineBounds && p->fastLineCap >= cap) {
        return 1;
    }
    nl = (IGFXGL_COMPACT_LINE *)gl_realloc(p->fastLines, (size_t)cap * sizeof(IGFXGL_COMPACT_LINE));
    if (!nl) return 0;
    p->fastLines = nl;
    nb = (uint32_t *)gl_realloc(p->fastLineBounds, (size_t)cap * sizeof(uint32_t));
    if (!nb) return 0;
    p->fastLineBounds = nb;
    p->fastLineCap = cap;
    return 1;
}

int igfxgl_pipeline_ensure_xform_verts(IGFXGL_PIPELINE *p, uint32_t cap) {
    IGFXGL_XFORM_V *nv;
    uint32_t newCap;
    if (!p) return 0;
    if (cap == 0u) return 1;
    if (p->xformVerts && p->xformVertCap >= cap) {
        return 1;
    }
    newCap = p->xformVertCap ? p->xformVertCap : 4096u;
    while (newCap < cap) {
        if (newCap >= 0x20000000u) { newCap = cap; break; }
        newCap *= 2u;
    }
    nv = (IGFXGL_XFORM_V *)gl_realloc(p->xformVerts, (size_t)newCap * sizeof(IGFXGL_XFORM_V));
    if (!nv) return 0;
    p->xformVerts = nv;
    p->xformVertCap = newCap;
    return 1;
}

int igfxgl_pipeline_ensure_defer_line_cmds(IGFXGL_PIPELINE *p, uint32_t cap) {
    IGFXGL_DEFER_LINE_CMD *nc;
    uint32_t newCap;
    if (!p) return 0;
    if (cap == 0u) return 1;
    if (p->deferLineCmds && p->deferLineCmdCap >= cap) {
        return 1;
    }
    newCap = p->deferLineCmdCap ? p->deferLineCmdCap : 32u;
    while (newCap < cap) newCap *= 2u;
    if (newCap > IGFXGL_MAX_DEFER_LINE_CMDS) newCap = (cap > IGFXGL_MAX_DEFER_LINE_CMDS) ? cap : IGFXGL_MAX_DEFER_LINE_CMDS;
    nc = (IGFXGL_DEFER_LINE_CMD *)gl_realloc(p->deferLineCmds, (size_t)newCap * sizeof(IGFXGL_DEFER_LINE_CMD));
    if (!nc) return 0;
    p->deferLineCmds = nc;
    p->deferLineCmdCap = newCap;
    return 1;
}

int igfxgl_pipeline_ensure_bins(IGFXGL_PIPELINE *p, uint32_t cap) {
    uint16_t *nb;
    uint32_t newCap;
    if (!p) return 0;
    if (cap == 0u) return 1;
    if (p->binIdx && p->binCap >= cap) {
        return 1;
    }
    newCap = p->binCap ? p->binCap : 4096u;
    while (newCap < cap) newCap *= 2u;
    nb = (uint16_t *)gl_realloc(p->binIdx, (size_t)newCap * sizeof(uint16_t));
    if (!nb) return 0;
    p->binIdx = nb;
    p->binCap = newCap;
    return 1;
}

int igfxgl_pipeline_ensure_xform_pos(IGFXGL_PIPELINE *p, uint32_t vertCount) {
    IGFXGL_XFORM_POS *np;
    IGFXGL_XFORM_BOX *nb;
    uint32_t newCap;
    if (!p) return 0;
    if (vertCount == 0u) return 1;
    if (p->xformPos && p->xformBox && p->xformPosCap >= vertCount) {
        return 1;
    }
    newCap = p->xformPosCap ? p->xformPosCap : 1024u;
    while (newCap < vertCount) newCap *= 2u;
    np = (IGFXGL_XFORM_POS *)gl_realloc(p->xformPos, (size_t)newCap * sizeof(IGFXGL_XFORM_POS));
    if (!np) return 0;
    p->xformPos = np;
    nb = (IGFXGL_XFORM_BOX *)gl_realloc(p->xformBox, (size_t)newCap * sizeof(IGFXGL_XFORM_BOX));
    if (!nb) return 0;
    p->xformBox = nb;
    p->xformPosCap = newCap;
    return 1;
}

int igfxgl_pipeline_ensure_pre_tris(IGFXGL_PIPELINE *p, uint32_t cap) {
    IGFXGL_PRE_TRI *nt;
    if (!p) return 0;
    if (p->preTris && p->preTriCap >= cap) return 1;
    if (cap < 1024u) cap = 1024u;
    nt = (IGFXGL_PRE_TRI *)gl_realloc(p->preTris, (size_t)cap * sizeof(IGFXGL_PRE_TRI));
    if (!nt) return 0;
    p->preTris = nt;
    p->preTriCap = cap;
    return 1;
}

static __inline uint32_t gl_div255_swar(uint32_t v) {
    return ((v + 0x00010001u + ((v >> 8) & 0x00FF00FFu)) >> 8) & 0x00FF00FFu;
}

static __inline uint32_t gl_sat_add_swar(uint32_t a, uint32_t b) {
    uint32_t s = a + b;
    uint32_t ov = s & 0x01000100u;
    return (s | (ov - (ov >> 8))) & 0x00FF00FFu;
}

static __inline __attribute__((always_inline)) uint32_t gl_apply_fog_swar(uint32_t c, uint32_t fogRB, uint32_t fogG, uint32_t fgi) {
    uint32_t ifg = 255u - fgi;
    uint32_t rb = gl_div255_swar((c & 0x00FF00FFu) * fgi + fogRB * ifg);
    uint32_t g  = gl_div255(((c >> 8) & 0xFFu) * fgi + fogG * ifg);
    return (c & 0xFF000000u) | rb | (g << 8);
}

static __inline uint32_t gl_apply_fog_bgra(uint32_t c, uint32_t fogRgb, float fogF) {
    uint32_t fgi = (uint32_t)gl_clampi(gl_ftoi_round(fogF * 255.0f), 0, 255);
    return gl_apply_fog_swar(c, fogRgb & 0x00FF00FFu, (fogRgb >> 8) & 0xFFu, fgi);
}

static __inline __attribute__((always_inline)) uint32_t gl_blend_src_alpha_bgra(uint32_t src, uint32_t dst) {
    uint32_t sa = (src >> 24) & 0xFFu;
    uint32_t isa = 255u - sa;
    uint32_t rb = gl_div255_swar((src & 0x00FF00FFu) * sa + (dst & 0x00FF00FFu) * isa);
    uint32_t ag = gl_div255_swar(((src >> 8) & 0x00FF00FFu) * sa + ((dst >> 8) & 0x00FF00FFu) * isa);
    return (ag << 8) | rb;
}

static __inline __attribute__((always_inline)) uint32_t gl_blend_one_src_alpha_bgra(uint32_t src, uint32_t dst) {
    uint32_t sa = (src >> 24) & 0xFFu;
    uint32_t d_rb = gl_div255_swar((dst & 0x00FF00FFu) * sa);
    uint32_t d_ag = gl_div255_swar(((dst >> 8) & 0x00FF00FFu) * sa);
    uint32_t rb = gl_sat_add_swar(src & 0x00FF00FFu, d_rb);
    uint32_t ag = gl_sat_add_swar((src >> 8) & 0x00FF00FFu, d_ag);
    return (ag << 8) | rb;
}

static int gl_state_eq(const IGFXGL_PRIM_STATE *a, const IGFXGL_PRIM_STATE *b) {
    if (a->flags != b->flags) return 0;
    if (a->tex[0] != b->tex[0] || a->tex[1] != b->tex[1]) return 0;
    if (a->depthFunc != b->depthFunc || a->colorMask != b->colorMask) return 0;
    if (a->blendSrc != b->blendSrc || a->blendDst != b->blendDst) return 0;
    if (a->fogColor != b->fogColor) return 0;
    if (a->texEnvMode[0] != b->texEnvMode[0] || a->texEnvMode[1] != b->texEnvMode[1]) return 0;
    if (a->flags & IGFXGL_PF_ALPHA_TEST) {
        if (a->alphaFunc != b->alphaFunc || a->alphaRef != b->alphaRef) return 0;
    }
    if (a->flags & IGFXGL_PF_STENCIL_TEST) {
        if (a->stencilFunc != b->stencilFunc ||
            a->stencilRef != b->stencilRef ||
            a->stencilMask != b->stencilMask ||
            a->stencilWriteMask != b->stencilWriteMask ||
            a->stencilFail != b->stencilFail ||
            a->stencilZFail != b->stencilZFail ||
            a->stencilZPass != b->stencilZPass) {
            return 0;
        }
    }
    if (a->flags & IGFXGL_PF_OFFSET_FILL) {
        if (a->polyOffsetFactor != b->polyOffsetFactor ||
            a->polyOffsetUnits != b->polyOffsetUnits) {
            return 0;
        }
    }
    return 1;
}

static uint32_t gl_state_hash_key(const IGFXGL_PRIM_STATE *s) {
    uint32_t id0 = s->tex[0] ? s->tex[0]->id : 0u;
    uint32_t id1 = s->tex[1] ? s->tex[1]->id : 0u;
    uint32_t h = s->flags * 2654435761u;
    h ^= (id0 * 2246822519u) ^ (id1 * 3266489917u);
    h ^= (((uint32_t)s->blendSrc << 16) | (uint32_t)s->blendDst) * 668265263u;
    h ^= ((uint32_t)s->depthFunc << 16) | (uint32_t)s->texEnvMode[0];
    h ^= s->fogColor;
    h ^= (h >> 16);
    h ^= (h >> 8);
    return h & 127u;
}

static uint32_t gl_ensure_state(IGFXGL_PIPELINE *p) {
    IGFXGL_PRIM_STATE tmp;
    uint32_t hSlot = 0u, insSlot = 0xFFFFFFFFu, probe;
    if (p->directFb) {
        if (p->stateDirty || !p->directStateValid) {
            gl_memzero(&p->directState, sizeof(p->directState));
            gl_fill_state(p, &p->directState);
            p->directStateValid = 1;
            p->stateDirty = 0;
            p->statDirectStates++;
        }
        return 0u;
    }
    if (!p->stateDirty && p->stateCount > 0u) {
        return p->curStateIdx;
    }
    gl_memzero(&tmp, sizeof(tmp));
    gl_fill_state(p, &tmp);
    if (p->states && p->stateCount > 0u) {
        if (p->curStateIdx < p->stateCount && gl_state_eq(&tmp, &p->states[p->curStateIdx])) {
            p->stateDirty = 0;
            return p->curStateIdx;
        }
        hSlot = gl_state_hash_key(&tmp);
        for (probe = 0u; probe < 16u; probe++) {
            uint32_t idx = (hSlot + probe) & 127u;
            uint16_t entry = p->stateHash[idx];
            if (entry == 0u) {
                insSlot = idx;
                break;
            }
            {
                uint32_t sIdx = (uint32_t)entry - 1u;
                if (sIdx < p->stateCount && gl_state_eq(&tmp, &p->states[sIdx])) {
                    p->curStateIdx = sIdx;
                    p->stateDirty = 0;
                    return sIdx;
                }
            }
        }
    } else {
        hSlot = gl_state_hash_key(&tmp);
        insSlot = hSlot;
    }
    if (!p->states || p->stateCount >= p->stateCap) {
        uint32_t newCap = p->stateCap ? (p->stateCap * 2u) : 64u;
        IGFXGL_PRIM_STATE *nb = (IGFXGL_PRIM_STATE *)gl_realloc(p->states, newCap * sizeof(IGFXGL_PRIM_STATE));
        if (!nb) return 0u;
        p->states = nb;
        p->stateCap = newCap;
    }
    gl_memzero(&p->states[p->stateCount], sizeof(IGFXGL_PRIM_STATE));
    p->states[p->stateCount] = tmp;
    p->curStateIdx = p->stateCount++;
    if (insSlot < 128u && p->curStateIdx < 65534u) {
        p->stateHash[insSlot] = (uint16_t)(p->curStateIdx + 1u);
    }
    p->stateDirty = 0;
    return p->curStateIdx;
}

#define g_invSteps igfxgl_inv_steps

typedef struct _IGFXGL_STRIP_STATS {
    uint32_t zTotal;
    uint32_t zReject;
    uint32_t gouraudPx;
    uint32_t linearPx;
    uint32_t vfogPx;
    uint32_t mmxBlendMask;
    uint32_t triStrips;
    uint32_t triCalls;
    uint32_t preTris;
    uint32_t preIdent;
    uint32_t mipPx[4];
    uint64_t mmxTsc;
    uint64_t fbTsc;
    uint64_t binWorkTsc;
    uint32_t preUntexFlat;
    uint32_t preUntexGour;
    uint32_t preUntexPx;
    uint64_t untexTsc;
    uint32_t texSse2Cnt;
    uint32_t texMmxCnt;
    uint32_t texMortonCnt;
    uint32_t fbUntexCnt;
    uint32_t fbTexCnt;
    uint32_t sseMissMask;
} IGFXGL_STRIP_STATS;

static __inline __attribute__((always_inline)) void gl_flush_mmx_tri_q(
    IGFXGL_MMX_TRI *triQ, int *triQCount, IGFXGL_STRIP_STATS *stats)
{
    int cnt;
    uint64_t t0;
    if (!triQ || !triQCount) return;
    cnt = *triQCount;
    if (cnt <= 0) return;
    t0 = stats ? gl_rdtsc() : 0u;
    igfxgl_tri_tex_affine_batch_mmx(triQ, cnt);
    if (stats) {
        stats->mmxTsc += (gl_rdtsc() - t0);
    }
    *triQCount = 0;
}

static __attribute__((noinline)) void gl_raster_tri_band(
    const IGFXGL_PRIM *pr,
    const IGFXGL_PRIM_STATE *st,
    IGFXGL_FB *fb,
    int32_t clipL, int32_t clipT, int32_t clipR, int32_t clipB,
    IGFXGL_STRIP_STATS *stats,
    IGFXGL_MMX_TRI *triQ,
    int *triQCount);
static void gl_raster_line_verts(
    const IGFXGL_SCR_VERT *a,
    const IGFXGL_SCR_VERT *b,
    const IGFXGL_PRIM_STATE *st,
    IGFXGL_FB *fb,
    int32_t clipL, int32_t clipT, int32_t clipR, int32_t clipB);
static void gl_raster_point_band(
    const IGFXGL_PRIM *pr,
    const IGFXGL_PRIM_STATE *st,
    IGFXGL_FB *fb,
    int32_t clipL, int32_t clipT, int32_t clipR, int32_t clipB);

static IGFXGL_PRIM *gl_alloc_prim(IGFXGL_PIPELINE *p, int16_t minY, int16_t maxY, uint32_t *ioStateIdx) {
    IGFXGL_PRIM *pr;
    uint32_t idx;
    if (p->primCount >= IGFXGL_AUTO_FLUSH_PRIMS && p->flush_cb) {
        p->flush_cb(p->flushUser);
    }
    if (p->stateCount == 0u || *ioStateIdx >= p->stateCount) {
        *ioStateIdx = gl_ensure_state(p);
    }
    if (!p->prims || !p->primBounds || p->primCount >= p->primCap) {
        uint32_t newCap = p->primCap ? (p->primCap * 2u) : 1024u;
        IGFXGL_PRIM *nb;
        uint32_t *nbnd;
        if (newCap > 65536u) newCap = 65536u;
        if (p->primCount >= newCap) return NULL;
        nb = (IGFXGL_PRIM *)gl_realloc(p->prims, newCap * sizeof(IGFXGL_PRIM));
        if (!nb) return NULL;
        p->prims = nb;
        nbnd = (uint32_t *)gl_realloc(p->primBounds, newCap * sizeof(uint32_t));
        if (!nbnd) return NULL;
        p->primBounds = nbnd;
        p->primCap = newCap;
    }
    if (minY < p->batchMinY) p->batchMinY = minY;
    if (maxY > p->batchMaxY) p->batchMaxY = maxY;
    idx = p->primCount++;
    p->primBounds[idx] = (uint32_t)(uint16_t)minY | ((uint32_t)(uint16_t)maxY << 16);
    pr = &p->prims[idx];
    pr->minY = minY;
    pr->maxY = maxY;
    pr->stateIdx = *ioStateIdx;
    return pr;
}

/* ---- Clear -------------------------------------------------------------- */

void igfxgl_pipeline_clear_fb(IGFXGL_PIPELINE *p, IGFXGL_FB *fb, uint32_t mask) {
    int32_t l = 0, t = 0, r = fb->width, b = fb->height;
    int32_t y, x;
    if (!fb || fb->width <= 0 || fb->height <= 0) return;

    if (p->scissorEnable) {
        int32_t sl = p->scX;
        int32_t sb = fb->height - p->scY;
        int32_t sr = p->scX + p->scW;
        int32_t st = sb - p->scH;
        if (sl > l) l = sl;
        if (st > t) t = st;
        if (sr < r) r = sr;
        if (sb < b) b = sb;
    }
    if (l >= r || t >= b) return;

    if ((mask & 0x00004000u) && fb->color && p->colorMask != 0u) { /* GL_COLOR_BUFFER_BIT */
        uint32_t col = gl_pack_bgra_f(p->clearColor[0], p->clearColor[1],
                                      p->clearColor[2], p->clearColor[3]);
        if ((p->colorMask & 0x0Fu) == 0x0Fu) {
            if (l == 0 && r == fb->width) {
                uint32_t *dst = fb->color + (size_t)t * (size_t)fb->width;
                uint32_t cnt = (uint32_t)((b - t) * fb->width);
                if (p->useAvx2 && fb->useAvx2) {
                    igfxgl_clear_u32_avx2(dst, col, cnt);
                } else if (p->useSse2 && fb->useSse2) {
                    igfxgl_clear_u32_sse2(dst, col, cnt);
                } else {
                    gl_fill_u32(dst, col, cnt);
                }
            } else {
                uint32_t w = (uint32_t)(r - l);
                for (y = t; y < b; y++) {
                    uint32_t *row = fb->color + (size_t)y * (size_t)fb->width + l;
                    if (p->useAvx2 && fb->useAvx2) {
                        igfxgl_clear_u32_avx2(row, col, w);
                    } else if (p->useSse2 && fb->useSse2) {
                        igfxgl_clear_u32_sse2(row, col, w);
                    } else {
                        gl_fill_u32(row, col, w);
                    }
                }
            }
        } else {
            uint32_t cmask = ((p->colorMask & 1u) ? 0x00FF0000u : 0u) |
                             ((p->colorMask & 2u) ? 0x0000FF00u : 0u) |
                             ((p->colorMask & 4u) ? 0x000000FFu : 0u) |
                             ((p->colorMask & 8u) ? 0xFF000000u : 0u);
            uint32_t keep = ~cmask;
            uint32_t cval = col & cmask;
            for (y = t; y < b; y++) {
                uint32_t *row = fb->color + (size_t)y * (size_t)fb->width;
                for (x = l; x < r; x++) row[x] = (row[x] & keep) | cval;
            }
        }
    }

    if ((mask & 0x00000100u) && fb->depth && p->depthMask) { /* GL_DEPTH_BUFFER_BIT */
        uint32_t zv = (uint32_t)gl_clampi(gl_ftoi_round(gl_clampf(p->clearDepth, 0.0f, 1.0f) * 16777215.0f),
                                          0, 0x00FFFFFF);
        if (l == 0 && r == fb->width) {
            uint32_t *dst = fb->depth + (size_t)t * (size_t)fb->width;
            uint32_t cnt = (uint32_t)((b - t) * fb->width);
            if (p->useAvx2 && fb->useAvx2) {
                igfxgl_clear_u32_avx2(dst, zv, cnt);
            } else if (p->useSse2 && fb->useSse2) {
                igfxgl_clear_u32_sse2(dst, zv, cnt);
            } else {
                gl_fill_u32(dst, zv, cnt);
            }
        } else {
            uint32_t w = (uint32_t)(r - l);
            for (y = t; y < b; y++) {
                uint32_t *row = fb->depth + (size_t)y * (size_t)fb->width + l;
                if (p->useAvx2 && fb->useAvx2) {
                    igfxgl_clear_u32_avx2(row, zv, w);
                } else if (p->useSse2 && fb->useSse2) {
                    igfxgl_clear_u32_sse2(row, zv, w);
                } else {
                    gl_fill_u32(row, zv, w);
                }
            }
        }
    }

    if ((mask & 0x00000400u) && fb->stencil) { /* GL_STENCIL_BUFFER_BIT */
        uint8_t wm = (uint8_t)(p->stencilWriteMask & 0xFFu);
        uint8_t sv = (uint8_t)(p->clearStencil & wm);
        uint8_t keep = (uint8_t)(~wm);
        for (y = t; y < b; y++) {
            uint8_t *row = fb->stencil + (size_t)y * (size_t)fb->width;
            for (x = l; x < r; x++) row[x] = (uint8_t)((row[x] & keep) | sv);
        }
    }
}

/* ---- Lighting & Vertex Transform ---------------------------------------- */

static void gl_prepare_lights(IGFXGL_PIPELINE *p) {
    uint8_t mask;
    uint32_t i;
    const IGFXGL_MATERIAL *mat = &p->matFront;

    p->statLightPrepCnt++;

    if (!p->useDirtyLights || p->lightGeomDirty) {
        int allDir = 1;
        int allUnitNoSpot = 1;
        int needEyeFull = 0;
        uint32_t t, enabledCnt = 0u, lFlags = 0u;

        mask = 0u;
        for (t = 0u; t < IGFXGL_MAX_TMU; t++) {
            if (p->texEnable2D[t] || p->texEnable1D[t]) {
                if (p->texGenS[t] && (p->texGenModeS[t] == IGFXGL_EYE_LINEAR ||
                                      p->texGenModeS[t] == IGFXGL_SPHERE_MAP)) {
                    needEyeFull = 1;
                }
                if (p->texGenT[t] && (p->texGenModeT[t] == IGFXGL_EYE_LINEAR ||
                                      p->texGenModeT[t] == IGFXGL_SPHERE_MAP)) {
                    needEyeFull = 1;
                }
            }
        }

        if (!p->lightingEnable) {
            p->activeLightMask = 0u;
            p->allLightsDirectional = 1;
            p->allLightsUnitNoSpot = 1;
            p->needEyePos = needEyeFull;
            p->needEyeZOnly = (!needEyeFull && p->fogEnable) ? 1 : 0;
            p->matHasSpec = 0;
            p->lightGeomDirty = 0;
            return;
        }

        for (i = 0u; i < IGFXGL_MAX_LIGHTS; i++) {
            IGFXGL_LIGHT *l = &p->lights[i];
            if (!l->enabled) continue;
            enabledCnt++;
            mask |= (uint8_t)(1u << i);
            l->hasSpec = ((l->specular[0] + l->specular[1] + l->specular[2]) > 0.0f) ? 1 : 0;
            l->isUnitAtten = (l->constAtten == 1.0f && l->linAtten == 0.0f && l->quadAtten == 0.0f) ? 1 : 0;
            if (l->position[3] == 0.0f) {
                float lx = l->position[0], ly = l->position[1], lz = l->position[2];
                float l2 = lx * lx + ly * ly + lz * lz;
                if (gl_fabsf(l2 - 1.0f) > 1e-4f) {
                    float inv = gl_fast_rsqrtf(l2);
                    lx *= inv; ly *= inv; lz *= inv;
                }
                l->normDir[0] = lx; l->normDir[1] = ly; l->normDir[2] = lz;
                l->spotCosCut = -2.0f;
                if (!p->lightModelLocalViewer) {
                    float hx = lx, hy = ly, hz = lz + 1.0f;
                    float hinv = gl_fast_rsqrtf(hx * hx + hy * hy + hz * hz);
                    l->halfVec[0] = hx * hinv;
                    l->halfVec[1] = hy * hinv;
                    l->halfVec[2] = hz * hinv;
                }
            } else {
                allDir = 0;
                needEyeFull = 1;
                if (!l->isUnitAtten) {
                    allUnitNoSpot = 0;
                    lFlags |= 0x100u;
                }
                if (l->spotCutoff < 180.0f) {
                    allUnitNoSpot = 0;
                    lFlags |= 0x80u;
                    l->spotCosCut = gl_cosf(l->spotCutoff * (IGFXGL_PI / 180.0f));
                } else {
                    l->spotCosCut = -2.0f;
                }
            }
        }
        if (p->lightModelLocalViewer) {
            needEyeFull = 1;
            lFlags |= 0x08u;
        }
        if (allDir && !p->lightModelLocalViewer) {
            lFlags |= p->colorMaterialEnable ? 0x02u : 0x01u;
        } else if (!allDir) {
            lFlags |= 0x04u;
        }
        if (p->normalizeEnable) lFlags |= 0x20u;
        if (enabledCnt > 1u) lFlags |= 0x40u;
        p->statLightFlags |= lFlags;
        p->activeLightMask = mask;
        p->allLightsDirectional = allDir;
        p->allLightsUnitNoSpot = allUnitNoSpot;
        p->needEyePos = needEyeFull;
        p->needEyeZOnly = (!needEyeFull && p->fogEnable) ? 1 : 0;
        p->lightGeomDirty = 0;
    }

    if (!p->lightingEnable) {
        p->matHasSpec = 0;
        return;
    }

    p->matHasSpec = ((mat->specular[0] + mat->specular[1] + mat->specular[2]) > 0.0f) ? 1 : 0;
    if (p->matHasSpec) {
        int32_t ei = gl_ftoi_round(mat->shininess);
        p->matShinInt = (ei >= 0 && ei <= 128 && gl_fabsf(mat->shininess - (float)ei) < 1e-3f)
                        ? ei : -1;
        p->statLightFlags |= 0x10u;
    } else {
        p->matShinInt = -1;
    }
    p->baseColor[0] = mat->emission[0] + mat->ambient[0] * p->lightModelAmbient[0];
    p->baseColor[1] = mat->emission[1] + mat->ambient[1] * p->lightModelAmbient[1];
    p->baseColor[2] = mat->emission[2] + mat->ambient[2] * p->lightModelAmbient[2];
    p->baseColor[3] = mat->diffuse[3];

    {
        int foldAmb = (!p->colorMaterialEnable && !p->lightModelLocalViewer && p->allLightsUnitNoSpot);
        mask = p->activeLightMask;
        for (i = 0u; mask != 0u; i++, mask >>= 1) {
            IGFXGL_LIGHT *l;
            if ((mask & 1u) == 0u) continue;
            l = &p->lights[i];
            l->prodAmb[0]  = mat->ambient[0]  * l->ambient[0];
            l->prodAmb[1]  = mat->ambient[1]  * l->ambient[1];
            l->prodAmb[2]  = mat->ambient[2]  * l->ambient[2];
            l->prodDiff[0] = mat->diffuse[0]  * l->diffuse[0];
            l->prodDiff[1] = mat->diffuse[1]  * l->diffuse[1];
            l->prodDiff[2] = mat->diffuse[2]  * l->diffuse[2];
            l->prodSpec[0] = mat->specular[0] * l->specular[0];
            l->prodSpec[1] = mat->specular[1] * l->specular[1];
            l->prodSpec[2] = mat->specular[2] * l->specular[2];
            if (foldAmb) {
                p->baseColor[0] += l->prodAmb[0];
                p->baseColor[1] += l->prodAmb[1];
                p->baseColor[2] += l->prodAmb[2];
            }
        }
    }
}

static __inline float gl_fast_powf_pre(float base, float exp, int32_t expInt)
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
    return gl_powf(base, exp);
}

static void gl_shade_vertex(
    const IGFXGL_PIPELINE *p,
    const float eyePos[3],
    const float eyeN[3],
    const float inColor[4],
    const IGFXGL_MATERIAL *mat,
    float outColor[4])
{
    uint8_t mask = p->activeLightMask;
    uint32_t i;

    /* Fast path: directional lights, infinite viewer, no colorMaterial */
    if (!p->colorMaterialEnable && p->allLightsDirectional && !p->lightModelLocalViewer) {
        float rr = p->baseColor[0];
        float gg = p->baseColor[1];
        float bb = p->baseColor[2];
        float aa = p->baseColor[3];
        int doSpec = p->matHasSpec;
        float shin = mat->shininess;
        for (i = 0u; mask != 0u; i++, mask >>= 1) {
            const IGFXGL_LIGHT *l;
            float ndotl;
            if ((mask & 1u) == 0u) continue;
            l = &p->lights[i];
            ndotl = eyeN[0] * l->normDir[0] + eyeN[1] * l->normDir[1] + eyeN[2] * l->normDir[2];
            if (ndotl > 0.0f) {
                rr += ndotl * l->prodDiff[0];
                gg += ndotl * l->prodDiff[1];
                bb += ndotl * l->prodDiff[2];
                if (doSpec && l->hasSpec) {
                    float ndoth = eyeN[0] * l->halfVec[0] + eyeN[1] * l->halfVec[1] + eyeN[2] * l->halfVec[2];
                    if (ndoth > 0.0f) {
                        float sf = (shin > 0.0f) ? gl_fast_powf_pre(ndoth, shin, p->matShinInt) : 1.0f;
                        rr += sf * l->prodSpec[0];
                        gg += sf * l->prodSpec[1];
                        bb += sf * l->prodSpec[2];
                    }
                }
            }
        }
        outColor[0] = gl_clampf(rr, 0.0f, 1.0f);
        outColor[1] = gl_clampf(gg, 0.0f, 1.0f);
        outColor[2] = gl_clampf(bb, 0.0f, 1.0f);
        outColor[3] = gl_clampf(aa, 0.0f, 1.0f);
        return;
    }

    /* Fast path 3: unit-atten non-spot lights, infinite viewer, no colorMaterial */
    if (!p->colorMaterialEnable && !p->lightModelLocalViewer && p->allLightsUnitNoSpot) {
        float rr = p->baseColor[0];
        float gg = p->baseColor[1];
        float bb = p->baseColor[2];
        float aa = p->baseColor[3];
        int doSpec = p->matHasSpec;
        float shin = mat->shininess;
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
                float inv = gl_fast_rsqrtf(dx * dx + dy * dy + dz * dz);
                lx = dx * inv; ly = dy * inv; lz = dz * inv;
            }
            ndotl = eyeN[0] * lx + eyeN[1] * ly + eyeN[2] * lz;
            if (ndotl > 0.0f) {
                rr += ndotl * l->prodDiff[0];
                gg += ndotl * l->prodDiff[1];
                bb += ndotl * l->prodDiff[2];
                if (doSpec && l->hasSpec) {
                    float hdotn = ndotl + eyeN[2];
                    if (hdotn > 0.0f) {
                        float hinv = gl_fast_rsqrtf(2.0f + 2.0f * lz);
                        float ndoth = hdotn * hinv;
                        float sf = (shin > 0.0f) ? gl_fast_powf_pre(ndoth, shin, p->matShinInt) : 1.0f;
                        rr += sf * l->prodSpec[0];
                        gg += sf * l->prodSpec[1];
                        bb += sf * l->prodSpec[2];
                    }
                }
            }
        }
        outColor[0] = gl_clampf(rr, 0.0f, 1.0f);
        outColor[1] = gl_clampf(gg, 0.0f, 1.0f);
        outColor[2] = gl_clampf(bb, 0.0f, 1.0f);
        outColor[3] = gl_clampf(aa, 0.0f, 1.0f);
        return;
    }

    /* Fast path 2: directional lights, infinite viewer, with colorMaterial */
    if (p->colorMaterialEnable && p->allLightsDirectional && !p->lightModelLocalViewer) {
        const float *matAmb = mat->ambient;
        const float *matDiff = mat->diffuse;
        const float *matSpec = mat->specular;
        const float *matEmis = mat->emission;
        float rr, gg, bb, aa, matSpecSum, shin = mat->shininess;

        switch (p->colorMaterialMode) {
        case 0x1200u: /* GL_AMBIENT */             matAmb = inColor; break;
        case 0x1201u: /* GL_DIFFUSE */             matDiff = inColor; break;
        case 0x1602u: /* GL_AMBIENT_AND_DIFFUSE */ matAmb = inColor; matDiff = inColor; break;
        case 0x1202u: /* GL_SPECULAR */            matSpec = inColor; break;
        case 0x1600u: /* GL_EMISSION */            matEmis = inColor; break;
        default: break;
        }
        rr = matEmis[0] + matAmb[0] * p->lightModelAmbient[0];
        gg = matEmis[1] + matAmb[1] * p->lightModelAmbient[1];
        bb = matEmis[2] + matAmb[2] * p->lightModelAmbient[2];
        aa = matDiff[3];
        matSpecSum = matSpec[0] + matSpec[1] + matSpec[2];

        for (i = 0u; mask != 0u; i++, mask >>= 1) {
            const IGFXGL_LIGHT *l;
            float ndotl;
            if ((mask & 1u) == 0u) continue;
            l = &p->lights[i];
            rr += matAmb[0] * l->ambient[0];
            gg += matAmb[1] * l->ambient[1];
            bb += matAmb[2] * l->ambient[2];
            ndotl = eyeN[0] * l->normDir[0] + eyeN[1] * l->normDir[1] + eyeN[2] * l->normDir[2];
            if (ndotl > 0.0f) {
                rr += ndotl * matDiff[0] * l->diffuse[0];
                gg += ndotl * matDiff[1] * l->diffuse[1];
                bb += ndotl * matDiff[2] * l->diffuse[2];
                if (matSpecSum > 0.0f && l->hasSpec) {
                    float ndoth = eyeN[0] * l->halfVec[0] + eyeN[1] * l->halfVec[1] + eyeN[2] * l->halfVec[2];
                    if (ndoth > 0.0f) {
                        float sf = (shin > 0.0f) ? gl_fast_powf(ndoth, shin) : 1.0f;
                        rr += sf * matSpec[0] * l->specular[0];
                        gg += sf * matSpec[1] * l->specular[1];
                        bb += sf * matSpec[2] * l->specular[2];
                    }
                }
            }
        }
        outColor[0] = gl_clampf(rr, 0.0f, 1.0f);
        outColor[1] = gl_clampf(gg, 0.0f, 1.0f);
        outColor[2] = gl_clampf(bb, 0.0f, 1.0f);
        outColor[3] = gl_clampf(aa, 0.0f, 1.0f);
        return;
    }

    {
        const float *matAmb = mat->ambient;
        const float *matDiff = mat->diffuse;
        const float *matSpec = mat->specular;
        const float *matEmis = mat->emission;
        float rr, gg, bb, aa;
        float vx, vy, vz, vlen;
        float matSpecSum;

        if (p->colorMaterialEnable) {
            switch (p->colorMaterialMode) {
            case 0x1200u: /* GL_AMBIENT */
                matAmb = inColor;
                break;
            case 0x1201u: /* GL_DIFFUSE */
                matDiff = inColor;
                break;
            case 0x1602u: /* GL_AMBIENT_AND_DIFFUSE */
                matAmb = inColor;
                matDiff = inColor;
                break;
            case 0x1202u: /* GL_SPECULAR */
                matSpec = inColor;
                break;
            case 0x1600u: /* GL_EMISSION */
                matEmis = inColor;
                break;
            default:
                break;
            }
        }

        rr = matEmis[0] + matAmb[0] * p->lightModelAmbient[0];
        gg = matEmis[1] + matAmb[1] * p->lightModelAmbient[1];
        bb = matEmis[2] + matAmb[2] * p->lightModelAmbient[2];
        aa = matDiff[3];
        matSpecSum = matSpec[0] + matSpec[1] + matSpec[2];

        if (p->lightModelLocalViewer) {
            vx = -eyePos[0]; vy = -eyePos[1]; vz = -eyePos[2];
            vlen = gl_fast_rsqrtf(vx * vx + vy * vy + vz * vz);
            vx *= vlen; vy *= vlen; vz *= vlen;
        } else {
            vx = 0.0f; vy = 0.0f; vz = 1.0f;
        }

        for (i = 0u; mask != 0u; i++, mask >>= 1) {
            const IGFXGL_LIGHT *l;
            float lx, ly, lz, att = 1.0f, ndotl;
            int isDir;
            if ((mask & 1u) == 0u) continue;
            l = &p->lights[i];
            isDir = (l->position[3] == 0.0f);

            if (isDir) {
                lx = l->normDir[0];
                ly = l->normDir[1];
                lz = l->normDir[2];
            } else {
                float dx = l->position[0] - eyePos[0];
                float dy = l->position[1] - eyePos[1];
                float dz = l->position[2] - eyePos[2];
                float d2 = dx * dx + dy * dy + dz * dz;
                float inv = (d2 > 1e-24f) ? gl_fast_rsqrtf(d2) : 0.0f;
                lx = dx * inv; ly = dy * inv; lz = dz * inv;
                if (!l->isUnitAtten) {
                    float d = d2 * inv;
                    float denom = l->constAtten + l->linAtten * d + l->quadAtten * d2;
                    if (denom > 1e-12f) att = 1.0f / denom;
                }
                if (l->spotCutoff < 180.0f) {
                    float spotDot = -(lx * l->spotDir[0] + ly * l->spotDir[1] + lz * l->spotDir[2]);
                    if (spotDot < l->spotCosCut) {
                        att = 0.0f;
                    } else if (l->spotExponent > 0.0f) {
                        att *= gl_fast_powf(spotDot, l->spotExponent);
                    }
                }
            }

            rr += att * matAmb[0] * l->ambient[0];
            gg += att * matAmb[1] * l->ambient[1];
            bb += att * matAmb[2] * l->ambient[2];

            ndotl = eyeN[0] * lx + eyeN[1] * ly + eyeN[2] * lz;
            if (ndotl > 0.0f) {
                rr += att * ndotl * matDiff[0] * l->diffuse[0];
                gg += att * ndotl * matDiff[1] * l->diffuse[1];
                bb += att * ndotl * matDiff[2] * l->diffuse[2];

                if (matSpecSum > 0.0f && l->hasSpec) {
                    float ndoth;
                    if (isDir && !p->lightModelLocalViewer) {
                        ndoth = eyeN[0] * l->halfVec[0] + eyeN[1] * l->halfVec[1] + eyeN[2] * l->halfVec[2];
                    } else {
                        float hx = lx + vx, hy = ly + vy, hz = lz + vz;
                        float hinv = gl_fast_rsqrtf(hx * hx + hy * hy + hz * hz);
                        ndoth = eyeN[0] * (hx * hinv) + eyeN[1] * (hy * hinv) + eyeN[2] * (hz * hinv);
                    }
                    if (ndoth > 0.0f) {
                        float sf = (mat->shininess > 0.0f) ? gl_fast_powf(ndoth, mat->shininess) : 1.0f;
                        rr += att * sf * matSpec[0] * l->specular[0];
                        gg += att * sf * matSpec[1] * l->specular[1];
                        bb += att * sf * matSpec[2] * l->specular[2];
                    }
                }
            }
        }

        outColor[0] = gl_clampf(rr, 0.0f, 1.0f);
        outColor[1] = gl_clampf(gg, 0.0f, 1.0f);
        outColor[2] = gl_clampf(bb, 0.0f, 1.0f);
        outColor[3] = gl_clampf(aa, 0.0f, 1.0f);
    }
}

static void gl_xform_vertex(const IGFXGL_PIPELINE *p, const IGFXGL_VERT *in, IGFXGL_CLIP_VERT *out) {
    float eye[4];
    float eyeN[3];
    uint32_t t;

    gl_mat4_mul_vec4(out->clip, p->mvp, in->pos);

    if (p->needEyePos) {
        gl_mat4_mul_vec4(eye, p->mvStack[p->mvTop], in->pos);
    } else if (p->needEyeZOnly) {
        const float *mv = p->mvStack[p->mvTop];
        eye[0] = 0.0f;
        eye[1] = 0.0f;
        eye[2] = mv[2] * in->pos[0] + mv[6] * in->pos[1] + mv[10] * in->pos[2] + mv[14] * in->pos[3];
        eye[3] = 1.0f;
    } else {
        eye[0] = eye[1] = eye[2] = 0.0f;
        eye[3] = 1.0f;
    }

    if (p->lightingEnable || p->texGenS[0] || p->texGenT[0] || p->texGenS[1] || p->texGenT[1]) {
        const float *nm = p->normalMat;
        eyeN[0] = nm[0] * in->normal[0] + nm[3] * in->normal[1] + nm[6] * in->normal[2];
        eyeN[1] = nm[1] * in->normal[0] + nm[4] * in->normal[1] + nm[7] * in->normal[2];
        eyeN[2] = nm[2] * in->normal[0] + nm[5] * in->normal[1] + nm[8] * in->normal[2];
        if (p->normalizeEnable) {
            float l2 = eyeN[0] * eyeN[0] + eyeN[1] * eyeN[1] + eyeN[2] * eyeN[2];
            if (gl_fabsf(l2 - 1.0f) > 1e-4f) {
                float inv = gl_fast_rsqrtf(l2);
                eyeN[0] *= inv; eyeN[1] *= inv; eyeN[2] *= inv;
            }
        }
    } else {
        eyeN[0] = 0.0f; eyeN[1] = 0.0f; eyeN[2] = 1.0f;
    }

    if (p->lightingEnable) {
        gl_shade_vertex(p, eye, eyeN, in->color, &p->matFront, out->color);
    } else {
        out->color[0] = gl_clampf(in->color[0], 0.0f, 1.0f);
        out->color[1] = gl_clampf(in->color[1], 0.0f, 1.0f);
        out->color[2] = gl_clampf(in->color[2], 0.0f, 1.0f);
        out->color[3] = gl_clampf(in->color[3], 0.0f, 1.0f);
    }

    if (p->fogEnable) {
        float c = gl_fabsf(eye[2]);
        float f = 1.0f;
        if (p->fogMode == IGFXGL_LINEAR) {
            float span = p->fogEnd - p->fogStart;
            f = (gl_fabsf(span) > 1e-6f) ? ((p->fogEnd - c) / span) : 0.0f;
        } else if (p->fogMode == IGFXGL_EXP) {
            f = gl_expf(-p->fogDensity * c);
        } else if (p->fogMode == IGFXGL_EXP2) {
            float d = p->fogDensity * c;
            f = gl_expf(-(d * d));
        }
        out->fog = gl_clampf(f, 0.0f, 1.0f);
    } else {
        out->fog = 1.0f;
    }

    for (t = 0u; t < IGFXGL_MAX_TMU; t++) {
        float tc[4], outT[4];
        if (!p->texEnable2D[t] && !p->texEnable1D[t]) {
            out->tex[t][0] = 0.0f;
            out->tex[t][1] = 0.0f;
            out->tex[t][2] = 1.0f;
            continue;
        }
        tc[0] = in->tex[t][0];
        tc[1] = in->tex[t][1];
        tc[2] = in->tex[t][2];
        tc[3] = (in->tex[t][3] == 0.0f) ? 1.0f : in->tex[t][3];

        if (p->texGenS[t]) {
            if (p->texGenModeS[t] == IGFXGL_OBJECT_LINEAR) {
                const float *pl = p->texGenPlaneS[t];
                tc[0] = pl[0] * in->pos[0] + pl[1] * in->pos[1] + pl[2] * in->pos[2] + pl[3] * in->pos[3];
            } else if (p->texGenModeS[t] == IGFXGL_EYE_LINEAR) {
                const float *pl = p->texGenPlaneS[t];
                tc[0] = pl[0] * eye[0] + pl[1] * eye[1] + pl[2] * eye[2] + pl[3] * eye[3];
            } else if (p->texGenModeS[t] == IGFXGL_SPHERE_MAP) {
                float uinv = gl_rsqrtf(eye[0] * eye[0] + eye[1] * eye[1] + eye[2] * eye[2]);
                float ux = eye[0] * uinv, uy = eye[1] * uinv, uz = eye[2] * uinv;
                float ndotu = 2.0f * (eyeN[0] * ux + eyeN[1] * uy + eyeN[2] * uz);
                float rx = ux - ndotu * eyeN[0];
                float ry = uy - ndotu * eyeN[1];
                float rz = uz - ndotu * eyeN[2] + 1.0f;
                float m = 2.0f * gl_sqrtf(rx * rx + ry * ry + rz * rz);
                tc[0] = (m > 1e-6f) ? (rx / m + 0.5f) : 0.5f;
            }
        }
        if (p->texGenT[t]) {
            if (p->texGenModeT[t] == IGFXGL_OBJECT_LINEAR) {
                const float *pl = p->texGenPlaneT[t];
                tc[1] = pl[0] * in->pos[0] + pl[1] * in->pos[1] + pl[2] * in->pos[2] + pl[3] * in->pos[3];
            } else if (p->texGenModeT[t] == IGFXGL_EYE_LINEAR) {
                const float *pl = p->texGenPlaneT[t];
                tc[1] = pl[0] * eye[0] + pl[1] * eye[1] + pl[2] * eye[2] + pl[3] * eye[3];
            } else if (p->texGenModeT[t] == IGFXGL_SPHERE_MAP) {
                float uinv = gl_rsqrtf(eye[0] * eye[0] + eye[1] * eye[1] + eye[2] * eye[2]);
                float ux = eye[0] * uinv, uy = eye[1] * uinv, uz = eye[2] * uinv;
                float ndotu = 2.0f * (eyeN[0] * ux + eyeN[1] * uy + eyeN[2] * uz);
                float rx = ux - ndotu * eyeN[0];
                float ry = uy - ndotu * eyeN[1];
                float rz = uz - ndotu * eyeN[2] + 1.0f;
                float m = 2.0f * gl_sqrtf(rx * rx + ry * ry + rz * rz);
                tc[1] = (m > 1e-6f) ? (ry / m + 0.5f) : 0.5f;
            }
        }

        if (p->texIdentity[t]) {
            out->tex[t][0] = tc[0];
            out->tex[t][1] = tc[1];
            out->tex[t][2] = tc[3];
        } else {
            gl_mat4_mul_vec4(outT, p->texStack[t][p->texTop[t]], tc);
            out->tex[t][0] = outT[0];
            out->tex[t][1] = outT[1];
            out->tex[t][2] = (outT[3] == 0.0f) ? 1.0f : outT[3];
        }
    }
}

/* ---- Clip-Space 6-Plane Sutherland-Hodgman Clipper ---------------------- */

static __inline float gl_plane_dist(int plane, const float c[4]) {
    switch (plane) {
    case 0: return c[3] + c[0]; /* x >= -w */
    case 1: return c[3] - c[0]; /* x <=  w */
    case 2: return c[3] + c[1]; /* y >= -w */
    case 3: return c[3] - c[1]; /* y <=  w */
    case 4: return c[3] + c[2]; /* z >= -w */
    case 5: return c[3] - c[2]; /* z <=  w */
    default: return 1.0f;
    }
}

static void gl_lerp_clip(
    const IGFXGL_CLIP_VERT *a,
    const IGFXGL_CLIP_VERT *b,
    float t,
    IGFXGL_CLIP_VERT *out)
{
    int i;
    for (i = 0; i < 4; i++) {
        out->clip[i] = a->clip[i] + (b->clip[i] - a->clip[i]) * t;
        out->color[i] = a->color[i] + (b->color[i] - a->color[i]) * t;
    }
    for (i = 0; i < (int)IGFXGL_MAX_TMU; i++) {
        out->tex[i][0] = a->tex[i][0] + (b->tex[i][0] - a->tex[i][0]) * t;
        out->tex[i][1] = a->tex[i][1] + (b->tex[i][1] - a->tex[i][1]) * t;
        out->tex[i][2] = a->tex[i][2] + (b->tex[i][2] - a->tex[i][2]) * t;
    }
    out->fog = a->fog + (b->fog - a->fog) * t;
}

static int gl_clip_poly(
    const IGFXGL_CLIP_VERT *inVerts,
    int inCount,
    IGFXGL_CLIP_VERT *outVerts,
    int maxOut)
{
    IGFXGL_CLIP_VERT bufA[16];
    IGFXGL_CLIP_VERT bufB[16];
    IGFXGL_CLIP_VERT *src = bufA;
    IGFXGL_CLIP_VERT *dst = bufB;
    int count = inCount;
    int plane, i;

    if (count > 16) count = 16;
    for (i = 0; i < count; i++) src[i] = inVerts[i];

    for (plane = 0; plane < 6; plane++) {
        int outN = 0;
        if (count == 0) return 0;
        for (i = 0; i < count; i++) {
            const IGFXGL_CLIP_VERT *a = &src[i];
            const IGFXGL_CLIP_VERT *b = &src[(i + 1) % count];
            float da = gl_plane_dist(plane, a->clip);
            float db = gl_plane_dist(plane, b->clip);
            int ina = (da >= 0.0f);
            int inb = (db >= 0.0f);
            if (ina) {
                if (outN < 16) dst[outN++] = *a;
            }
            if (ina != inb) {
                float denom = da - db;
                float t = (gl_fabsf(denom) > 1e-12f) ? (da / denom) : 0.0f;
                if (outN < 16) gl_lerp_clip(a, b, t, &dst[outN++]);
            }
        }
        {
            IGFXGL_CLIP_VERT *tmp = src;
            src = dst;
            dst = tmp;
            count = outN;
        }
    }

    if (count > maxOut) count = maxOut;
    for (i = 0; i < count; i++) outVerts[i] = src[i];
    return count;
}

static void gl_to_screen(
    const IGFXGL_PIPELINE *p,
    const IGFXGL_FB *fb,
    const IGFXGL_CLIP_VERT *c,
    IGFXGL_SCR_VERT *s)
{
    float invW = (gl_fabsf(c->clip[3]) > 1e-9f) ? (1.0f / c->clip[3]) : 0.0f;
    float nx = c->clip[0] * invW;
    float ny = c->clip[1] * invW;
    float nz = c->clip[2] * invW;
    uint32_t t;

    s->sx = (float)p->vpX + (nx * 0.5f + 0.5f) * (float)p->vpW;
    /* Flip Y: OpenGL origin is bottom-left, Win32 top-down DIB is top-left */
    s->sy = (float)fb->height - ((float)p->vpY + (ny * 0.5f + 0.5f) * (float)p->vpH);
    {
        float dz = p->depthNear + (nz * 0.5f + 0.5f) * (p->depthFar - p->depthNear);
        s->sz = gl_clampf(dz, 0.0f, 1.0f) * 16777215.0f;
    }
    s->invW = invW;
    s->color = gl_pack_bgra_f(c->color[0], c->color[1], c->color[2], c->color[3]);
    s->fog = c->fog;
    for (t = 0u; t < IGFXGL_MAX_TMU; t++) {
        if (!p->texEnable2D[t] && !p->texEnable1D[t]) {
            s->s[t] = 0.0f;
            s->t[t] = 0.0f;
            continue;
        }
        if (c->tex[t][2] == 1.0f) {
            s->s[t] = c->tex[t][0];
            s->t[t] = c->tex[t][1];
        } else {
            float invQ = (gl_fabsf(c->tex[t][2]) > 1e-9f) ? (1.0f / c->tex[t][2]) : 1.0f;
            s->s[t] = c->tex[t][0] * invQ;
            s->t[t] = c->tex[t][1] * invQ;
        }
    }
}

/* ---- Two-Stage Vertex Transform (Cull Before Lighting + Vertex Cache) --- */

typedef struct _IGFXGL_POS_VERT {
    const IGFXGL_VERT *src;
    float clip[4];
    float sx, sy, invW;
    uint8_t outcode;
    uint8_t hasScreen;
    uint8_t hasScr;
    uint8_t pad;
    IGFXGL_SCR_VERT sv;
} IGFXGL_POS_VERT;

static __inline void gl_xform_pos(
    const IGFXGL_PIPELINE *p,
    const IGFXGL_FB *fb,
    const IGFXGL_VERT *in,
    IGFXGL_POS_VERT *out)
{
    uint8_t oc = 0u;
    float w;
    (void)fb;
    out->src = in;
    out->hasScr = 0u;
    gl_mat4_mul_vec4(out->clip, p->mvp, in->pos);
    w = out->clip[3];
    if (out->clip[0] < -w) oc |= 1u;
    if (out->clip[0] >  w) oc |= 2u;
    if (out->clip[1] < -w) oc |= 4u;
    if (out->clip[1] >  w) oc |= 8u;
    if (out->clip[2] < -w) oc |= 16u;
    if (out->clip[2] >  w) oc |= 32u;
    out->outcode = oc;
    if (oc == 0u) {
        float invW = (gl_fabsf(w) > 1e-9f) ? (1.0f / w) : 0.0f;
        out->invW = invW;
        out->sx = p->vpBiasX + out->clip[0] * invW * p->vpScaleX;
        out->sy = p->vpBiasY - out->clip[1] * invW * p->vpScaleY;
        out->hasScreen = 1u;
    } else {
        out->invW = 0.0f;
        out->sx = 0.0f;
        out->sy = 0.0f;
        out->hasScreen = 0u;
    }
}

static __inline uint8_t gl_xform_clip_pos(
    const IGFXGL_PIPELINE *p,
    const IGFXGL_VERT *in,
    IGFXGL_POS_VERT *out)
{
    uint8_t oc = 0u;
    float w;
    out->src = in;
    out->hasScr = 0u;
    gl_mat4_mul_vec4(out->clip, p->mvp, in->pos);
    w = out->clip[3];
    if (out->clip[0] < -w) oc |= 1u;
    if (out->clip[0] >  w) oc |= 2u;
    if (out->clip[1] < -w) oc |= 4u;
    if (out->clip[1] >  w) oc |= 8u;
    if (out->clip[2] < -w) oc |= 16u;
    if (out->clip[2] >  w) oc |= 32u;
    out->outcode = oc;
    return oc;
}

static __inline void gl_xform_finish_pos(
    const IGFXGL_PIPELINE *p,
    IGFXGL_POS_VERT *out,
    float invW)
{
    out->invW = invW;
    out->sx = p->vpBiasX + out->clip[0] * invW * p->vpScaleX;
    out->sy = p->vpBiasY - out->clip[1] * invW * p->vpScaleY;
    out->hasScreen = 1u;
}

static __inline void gl_xform_clear_pos(IGFXGL_POS_VERT *out) {
    out->invW = 0.0f;
    out->sx = 0.0f;
    out->sy = 0.0f;
    out->hasScreen = 0u;
}

static __inline void gl_xform_pos3(
    const IGFXGL_PIPELINE *p,
    const IGFXGL_VERT *v0,
    const IGFXGL_VERT *v1,
    const IGFXGL_VERT *v2,
    IGFXGL_POS_VERT *o0,
    IGFXGL_POS_VERT *o1,
    IGFXGL_POS_VERT *o2)
{
    uint8_t oc0 = gl_xform_clip_pos(p, v0, o0);
    uint8_t oc1 = gl_xform_clip_pos(p, v1, o1);
    uint8_t oc2 = gl_xform_clip_pos(p, v2, o2);
    if ((oc0 | oc1 | oc2) == 0u) {
        float w0 = o0->clip[3], w1 = o1->clip[3], w2 = o2->clip[3];
        float aw0 = gl_fabsf(w0), aw1 = gl_fabsf(w1), aw2 = gl_fabsf(w2);
        if (aw0 >= 1e-4f && aw0 <= 1e4f &&
            aw1 >= 1e-4f && aw1 <= 1e4f &&
            aw2 >= 1e-4f && aw2 <= 1e4f) {
            float p01 = w0 * w1;
            float invAll = 1.0f / (p01 * w2);
            gl_xform_finish_pos(p, o0, invAll * (w1 * w2));
            gl_xform_finish_pos(p, o1, invAll * (w0 * w2));
            gl_xform_finish_pos(p, o2, invAll * p01);
            return;
        }
    }
    if ((oc0 & oc1 & oc2) != 0u) {
        gl_xform_clear_pos(o0);
        gl_xform_clear_pos(o1);
        gl_xform_clear_pos(o2);
        return;
    }
    if (oc0 == 0u) gl_xform_finish_pos(p, o0, (gl_fabsf(o0->clip[3]) > 1e-9f) ? (1.0f / o0->clip[3]) : 0.0f);
    else           gl_xform_clear_pos(o0);
    if (oc1 == 0u) gl_xform_finish_pos(p, o1, (gl_fabsf(o1->clip[3]) > 1e-9f) ? (1.0f / o1->clip[3]) : 0.0f);
    else           gl_xform_clear_pos(o1);
    if (oc2 == 0u) gl_xform_finish_pos(p, o2, (gl_fabsf(o2->clip[3]) > 1e-9f) ? (1.0f / o2->clip[3]) : 0.0f);
    else           gl_xform_clear_pos(o2);
}

static __inline void gl_xform_pos4(
    const IGFXGL_PIPELINE *p,
    const IGFXGL_VERT *v0,
    const IGFXGL_VERT *v1,
    const IGFXGL_VERT *v2,
    const IGFXGL_VERT *v3,
    IGFXGL_POS_VERT *o0,
    IGFXGL_POS_VERT *o1,
    IGFXGL_POS_VERT *o2,
    IGFXGL_POS_VERT *o3)
{
    uint8_t oc0 = gl_xform_clip_pos(p, v0, o0);
    uint8_t oc1 = gl_xform_clip_pos(p, v1, o1);
    uint8_t oc2 = gl_xform_clip_pos(p, v2, o2);
    uint8_t oc3 = gl_xform_clip_pos(p, v3, o3);
    if ((oc0 | oc1 | oc2 | oc3) == 0u) {
        float w0 = o0->clip[3], w1 = o1->clip[3], w2 = o2->clip[3], w3 = o3->clip[3];
        float aw0 = gl_fabsf(w0), aw1 = gl_fabsf(w1), aw2 = gl_fabsf(w2), aw3 = gl_fabsf(w3);
        if (aw0 >= 1e-4f && aw0 <= 1e4f &&
            aw1 >= 1e-4f && aw1 <= 1e4f &&
            aw2 >= 1e-4f && aw2 <= 1e4f &&
            aw3 >= 1e-4f && aw3 <= 1e4f) {
            float p01 = w0 * w1;
            float p23 = w2 * w3;
            float invAll = 1.0f / (p01 * p23);
            float ip01 = invAll * p23;
            float ip23 = invAll * p01;
            gl_xform_finish_pos(p, o0, ip01 * w1);
            gl_xform_finish_pos(p, o1, ip01 * w0);
            gl_xform_finish_pos(p, o2, ip23 * w3);
            gl_xform_finish_pos(p, o3, ip23 * w2);
            return;
        }
    }
    if ((oc0 & oc1 & oc2 & oc3) != 0u) {
        gl_xform_clear_pos(o0);
        gl_xform_clear_pos(o1);
        gl_xform_clear_pos(o2);
        gl_xform_clear_pos(o3);
        return;
    }
    if (oc0 == 0u) gl_xform_finish_pos(p, o0, (gl_fabsf(o0->clip[3]) > 1e-9f) ? (1.0f / o0->clip[3]) : 0.0f);
    else           gl_xform_clear_pos(o0);
    if (oc1 == 0u) gl_xform_finish_pos(p, o1, (gl_fabsf(o1->clip[3]) > 1e-9f) ? (1.0f / o1->clip[3]) : 0.0f);
    else           gl_xform_clear_pos(o1);
    if (oc2 == 0u) gl_xform_finish_pos(p, o2, (gl_fabsf(o2->clip[3]) > 1e-9f) ? (1.0f / o2->clip[3]) : 0.0f);
    else           gl_xform_clear_pos(o2);
    if (oc3 == 0u) gl_xform_finish_pos(p, o3, (gl_fabsf(o3->clip[3]) > 1e-9f) ? (1.0f / o3->clip[3]) : 0.0f);
    else           gl_xform_clear_pos(o3);
}

static __inline void gl_finish_scr_vert(
    IGFXGL_PIPELINE *p,
    IGFXGL_POS_VERT *pv,
    int needTex)
{
    const IGFXGL_VERT *in;
    IGFXGL_SCR_VERT *s;
    float dz, eye[4], eyeN[3];
    uint32_t t;

    if (pv->hasScr && (!needTex || pv->hasScr >= 2u)) return;
    in = pv->src;
    s = &pv->sv;
    if (!pv->hasScr) {
        dz = p->zBias + pv->clip[2] * pv->invW * p->zScale;

        s->sx = pv->sx;
        s->sy = pv->sy;
        s->sz = gl_clampf(dz, 0.0f, 1.0f) * 16777215.0f;
        s->invW = pv->invW;

        if (p->needEyePos) {
            gl_mat4_mul_vec4(eye, p->mvStack[p->mvTop], in->pos);
        } else if (p->needEyeZOnly) {
            const float *mv = p->mvStack[p->mvTop];
            eye[0] = 0.0f;
            eye[1] = 0.0f;
            eye[2] = mv[2] * in->pos[0] + mv[6] * in->pos[1] + mv[10] * in->pos[2] + mv[14] * in->pos[3];
            eye[3] = 1.0f;
        } else {
            eye[0] = eye[1] = eye[2] = 0.0f;
            eye[3] = 1.0f;
        }

        if (p->lightingEnable || (needTex && (p->texGenS[0] || p->texGenT[0] || p->texGenS[1] || p->texGenT[1]))) {
            const float *nm = p->normalMat;
            eyeN[0] = nm[0] * in->normal[0] + nm[3] * in->normal[1] + nm[6] * in->normal[2];
            eyeN[1] = nm[1] * in->normal[0] + nm[4] * in->normal[1] + nm[7] * in->normal[2];
            eyeN[2] = nm[2] * in->normal[0] + nm[5] * in->normal[1] + nm[8] * in->normal[2];
            if (p->normalizeEnable) {
                float l2 = eyeN[0] * eyeN[0] + eyeN[1] * eyeN[1] + eyeN[2] * eyeN[2];
                if (gl_fabsf(l2 - 1.0f) > 1e-4f) {
                    float inv = gl_fast_rsqrtf(l2);
                    eyeN[0] *= inv; eyeN[1] *= inv; eyeN[2] *= inv;
                }
            }
        } else {
            eyeN[0] = 0.0f; eyeN[1] = 0.0f; eyeN[2] = 1.0f;
        }

        if (p->lightingEnable) {
            float col[4];
            gl_shade_vertex(p, eye, eyeN, in->color, &p->matFront, col);
            s->color = gl_pack_bgra_f(col[0], col[1], col[2], col[3]);
        } else if (p->lastUnlitValid &&
                   in->color[0] == p->lastUnlitCol[0] &&
                   in->color[1] == p->lastUnlitCol[1] &&
                   in->color[2] == p->lastUnlitCol[2] &&
                   in->color[3] == p->lastUnlitCol[3]) {
            s->color = p->lastUnlitPacked;
        } else {
            uint32_t pk = gl_pack_bgra_f(in->color[0], in->color[1], in->color[2], in->color[3]);
            p->lastUnlitCol[0] = in->color[0];
            p->lastUnlitCol[1] = in->color[1];
            p->lastUnlitCol[2] = in->color[2];
            p->lastUnlitCol[3] = in->color[3];
            p->lastUnlitPacked = pk;
            p->lastUnlitValid = 1;
            s->color = pk;
        }

        if (p->fogEnable) {
            float c = gl_fabsf(eye[2]);
            float f = 1.0f;
            if (p->fogMode == IGFXGL_LINEAR) {
                float span = p->fogEnd - p->fogStart;
                f = (gl_fabsf(span) > 1e-6f) ? ((p->fogEnd - c) / span) : 0.0f;
            } else if (p->fogMode == IGFXGL_EXP) {
                f = gl_expf(-p->fogDensity * c);
            } else if (p->fogMode == IGFXGL_EXP2) {
                float d = p->fogDensity * c;
                f = gl_expf(-(d * d));
            }
            s->fog = gl_clampf(f, 0.0f, 1.0f);
        } else {
            s->fog = 1.0f;
        }
        pv->hasScr = 1u;
    } else if (needTex) {
        if (p->needEyePos) {
            gl_mat4_mul_vec4(eye, p->mvStack[p->mvTop], in->pos);
        } else {
            eye[0] = eye[1] = eye[2] = 0.0f;
            eye[3] = 1.0f;
        }
        if (p->texGenS[0] || p->texGenT[0] || p->texGenS[1] || p->texGenT[1]) {
            const float *nm = p->normalMat;
            eyeN[0] = nm[0] * in->normal[0] + nm[3] * in->normal[1] + nm[6] * in->normal[2];
            eyeN[1] = nm[1] * in->normal[0] + nm[4] * in->normal[1] + nm[7] * in->normal[2];
            eyeN[2] = nm[2] * in->normal[0] + nm[5] * in->normal[1] + nm[8] * in->normal[2];
            if (p->normalizeEnable) {
                float l2 = eyeN[0] * eyeN[0] + eyeN[1] * eyeN[1] + eyeN[2] * eyeN[2];
                if (gl_fabsf(l2 - 1.0f) > 1e-4f) {
                    float inv = gl_fast_rsqrtf(l2);
                    eyeN[0] *= inv; eyeN[1] *= inv; eyeN[2] *= inv;
                }
            }
        } else {
            eyeN[0] = 0.0f; eyeN[1] = 0.0f; eyeN[2] = 1.0f;
        }
    }

    if (!needTex) {
        return;
    }

    for (t = 0u; t < IGFXGL_MAX_TMU; t++) {
        float tc[4], outT[4], q;
        if (!p->texEnable2D[t] && !p->texEnable1D[t]) {
            s->s[t] = 0.0f;
            s->t[t] = 0.0f;
            continue;
        }
        tc[0] = in->tex[t][0];
        tc[1] = in->tex[t][1];
        tc[2] = in->tex[t][2];
        tc[3] = (in->tex[t][3] == 0.0f) ? 1.0f : in->tex[t][3];
        if (p->texGenS[t]) {
            if (p->texGenModeS[t] == IGFXGL_OBJECT_LINEAR) {
                const float *pl = p->texGenPlaneS[t];
                tc[0] = pl[0] * in->pos[0] + pl[1] * in->pos[1] + pl[2] * in->pos[2] + pl[3] * in->pos[3];
            } else if (p->texGenModeS[t] == IGFXGL_EYE_LINEAR) {
                const float *pl = p->texGenPlaneS[t];
                tc[0] = pl[0] * eye[0] + pl[1] * eye[1] + pl[2] * eye[2] + pl[3] * eye[3];
            } else if (p->texGenModeS[t] == IGFXGL_SPHERE_MAP) {
                float uinv = gl_rsqrtf(eye[0] * eye[0] + eye[1] * eye[1] + eye[2] * eye[2]);
                float ux = eye[0] * uinv, uy = eye[1] * uinv, uz = eye[2] * uinv;
                float ndotu = 2.0f * (eyeN[0] * ux + eyeN[1] * uy + eyeN[2] * uz);
                float rx = ux - ndotu * eyeN[0];
                float ry = uy - ndotu * eyeN[1];
                float rz = uz - ndotu * eyeN[2] + 1.0f;
                float m = 2.0f * gl_sqrtf(rx * rx + ry * ry + rz * rz);
                tc[0] = (m > 1e-6f) ? (rx / m + 0.5f) : 0.5f;
            }
        }
        if (p->texGenT[t]) {
            if (p->texGenModeT[t] == IGFXGL_OBJECT_LINEAR) {
                const float *pl = p->texGenPlaneT[t];
                tc[1] = pl[0] * in->pos[0] + pl[1] * in->pos[1] + pl[2] * in->pos[2] + pl[3] * in->pos[3];
            } else if (p->texGenModeT[t] == IGFXGL_EYE_LINEAR) {
                const float *pl = p->texGenPlaneT[t];
                tc[1] = pl[0] * eye[0] + pl[1] * eye[1] + pl[2] * eye[2] + pl[3] * eye[3];
            } else if (p->texGenModeT[t] == IGFXGL_SPHERE_MAP) {
                float uinv = gl_rsqrtf(eye[0] * eye[0] + eye[1] * eye[1] + eye[2] * eye[2]);
                float ux = eye[0] * uinv, uy = eye[1] * uinv, uz = eye[2] * uinv;
                float ndotu = 2.0f * (eyeN[0] * ux + eyeN[1] * uy + eyeN[2] * uz);
                float rx = ux - ndotu * eyeN[0];
                float ry = uy - ndotu * eyeN[1];
                float rz = uz - ndotu * eyeN[2] + 1.0f;
                float m = 2.0f * gl_sqrtf(rx * rx + ry * ry + rz * rz);
                tc[1] = (m > 1e-6f) ? (ry / m + 0.5f) : 0.5f;
            }
        }
        if (p->texIdentity[t]) {
            q = tc[3];
            if (q == 1.0f) { s->s[t] = tc[0]; s->t[t] = tc[1]; }
            else {
                float invQ = (gl_fabsf(q) > 1e-9f) ? (1.0f / q) : 1.0f;
                s->s[t] = tc[0] * invQ; s->t[t] = tc[1] * invQ;
            }
        } else {
            gl_mat4_mul_vec4(outT, p->texStack[t][p->texTop[t]], tc);
            q = (outT[3] == 0.0f) ? 1.0f : outT[3];
            if (q == 1.0f) { s->s[t] = outT[0]; s->t[t] = outT[1]; }
            else {
                float invQ = (gl_fabsf(q) > 1e-9f) ? (1.0f / q) : 1.0f;
                s->s[t] = outT[0] * invQ; s->t[t] = outT[1] * invQ;
            }
        }
    }
    pv->hasScr = 2u;
}

/* ---- Primitive Assembly & Queueing -------------------------------------- */

static __inline void gl_copy_line_vert(IGFXGL_SCR_VERT *dst, const IGFXGL_SCR_VERT *src) {
    dst->sx = src->sx;
    dst->sy = src->sy;
    dst->sz = src->sz;
    dst->color = src->color;
    dst->fog = src->fog;
}

static __inline int gl_fast_blend_mode(const IGFXGL_PRIM_STATE *st) {
    if (!(st->flags & IGFXGL_PF_BLEND)) return 0;
    if (st->blendSrc == IGFXGL_SRC_ALPHA && st->blendDst == IGFXGL_ONE_MINUS_SRC_ALPHA) return 1;
    if (st->blendSrc == IGFXGL_SRC_ALPHA && st->blendDst == IGFXGL_ONE) return 2;
    if (st->blendSrc == IGFXGL_ONE && st->blendDst == IGFXGL_ONE) return 3;
    if (st->blendSrc == IGFXGL_ONE && st->blendDst == IGFXGL_ONE_MINUS_SRC_ALPHA) return 4;
    if ((st->blendSrc == IGFXGL_DST_COLOR && st->blendDst == IGFXGL_ZERO) ||
        (st->blendSrc == IGFXGL_ZERO && st->blendDst == IGFXGL_SRC_COLOR)) return 5;
    if (st->blendSrc == IGFXGL_ONE && st->blendDst == IGFXGL_ZERO) return 6;
    if (st->blendSrc == IGFXGL_ONE && st->blendDst == IGFXGL_SRC_ALPHA) return 7;
    return 8;
}

static __inline int gl_wrap_supported(uint32_t w) {
    return (w == IGFXGL_REPEAT || w == IGFXGL_CLAMP || w == IGFXGL_CLAMP_TO_EDGE);
}

static __inline int gl_texenv_supported(uint32_t m) {
    return (m == IGFXGL_MODULATE || m == IGFXGL_REPLACE || m == IGFXGL_DECAL || m == IGFXGL_ADD);
}

static __inline void gl_stat_line(
    IGFXGL_PIPELINE *p,
    const IGFXGL_PRIM_STATE *st,
    const IGFXGL_SCR_VERT *a,
    const IGFXGL_SCR_VERT *b)
{
    uint32_t fl = st->flags;
    int fast = !(fl & (IGFXGL_PF_BLEND | IGFXGL_PF_ALPHA_TEST | IGFXGL_PF_STENCIL_TEST)) &&
               (fl & IGFXGL_PF_COLOR_MASK_ALL) &&
               (!(fl & IGFXGL_PF_DEPTH_TEST) || st->depthFunc == IGFXGL_LESS || st->depthFunc == IGFXGL_LEQUAL);
    (void)a;
    (void)b;
    if (fast) {
        p->statLineFast++;
    } else {
        p->statLineSlow++;
        p->statLineSlowFlags |= fl;
    }
}

static __inline void gl_stat_tri(IGFXGL_PIPELINE *p, uint32_t stIdx, const IGFXGL_PRIM_STATE *st) {
    uint32_t fl;
    uint32_t texMask;
    int noAS;
    int bm;
    int fast = 0;
    if (stIdx != 0xFFFFFFFFu && p->lastStatValid && stIdx == p->lastStatStateIdx) {
        if (p->lastStatIsFast) p->statTriFast++;
        else p->statTriSlow++;
        return;
    }
    fl = st->flags;
    texMask = fl & (IGFXGL_PF_TEX0 | IGFXGL_PF_TEX1);
    noAS = !(fl & (IGFXGL_PF_ALPHA_TEST | IGFXGL_PF_STENCIL_TEST)) &&
           (fl & IGFXGL_PF_COLOR_MASK_ALL);
    bm = gl_fast_blend_mode(st);
    p->statTriBlendMask |= (1u << (uint32_t)bm);
    if (st->depthFunc >= 0x0200u && st->depthFunc <= 0x0207u) {
        p->statTriDepthFuncMask |= (1u << (st->depthFunc - 0x0200u));
    }
    if (fl & IGFXGL_PF_BLEND) {
        if (p->statTriBlendPair == 0u) {
            p->statTriBlendPair = ((uint32_t)st->blendSrc << 16) | (uint32_t)st->blendDst;
        }
        if (!(fl & IGFXGL_PF_DEPTH_TEST)) p->statTriBlendZMode |= 1u;
        else if (!(fl & IGFXGL_PF_DEPTH_WRITE)) p->statTriBlendZMode |= 2u;
        else p->statTriBlendZMode |= 4u;
    }
    if (fl & IGFXGL_PF_FLAT) {
        p->statTriTexInfo |= 0x200u;
        p->statTriFlatCnt++;
    }
    if ((fl & (IGFXGL_PF_FOG | IGFXGL_PF_BLEND)) == (IGFXGL_PF_FOG | IGFXGL_PF_BLEND)) {
        p->statTriTexInfo |= 0x100u;
    }
    if (!noAS) {
        p->statTriMissMask |= 1u;
    } else if (texMask == 0u) {
        if (bm == 0) {
            fast = 1;
        } else {
            p->statTriMissMask |= 4u;
        }
    } else if (texMask == IGFXGL_PF_TEX0) {
        const IGFXGL_TEX_OBJ *tx = st->tex[0];
        if (tx) {
            if (tx->minFilter == IGFXGL_NEAREST && tx->magFilter == IGFXGL_NEAREST) {
                p->statTriTexInfo |= 0x01u;
            }
            if (tx->minFilter == IGFXGL_LINEAR || tx->magFilter == IGFXGL_LINEAR ||
                tx->minFilter == IGFXGL_LINEAR_MIPMAP_NEAREST ||
                tx->minFilter == IGFXGL_LINEAR_MIPMAP_LINEAR) {
                p->statTriTexInfo |= 0x02u;
            }
            if (tx->maxLevel > 0u) p->statTriTexInfo |= 0x04u;
            if (tx->autoMipMax > 0u) p->statTriTexInfo |= 0x400u;
            p->statTriTexInfo |= tx->isOpaqueAlpha ? 0x800u : 0x1000u;
            if (tx->wrapS == IGFXGL_REPEAT && tx->wrapT == IGFXGL_REPEAT) p->statTriTexInfo |= 0x08u;
            else p->statTriTexInfo |= 0x10u;
            if (st->texEnvMode[0] == IGFXGL_MODULATE) p->statTriTexInfo |= 0x20u;
            else if (st->texEnvMode[0] == IGFXGL_REPLACE) p->statTriTexInfo |= 0x40u;
            if (!tx->levels[0].isPow2) p->statTriTexInfo |= 0x80u;
            {
                uint32_t curW = p->statMaxTexDim >> 16;
                uint32_t curH = p->statMaxTexDim & 0xFFFFu;
                if (tx->levels[0].width > curW) curW = tx->levels[0].width;
                if (tx->levels[0].height > curH) curH = tx->levels[0].height;
                p->statMaxTexDim = (curW << 16) | (curH & 0xFFFFu);
            }
            if (!tx->levels[0].isPow2 ||
                tx->wrapS != IGFXGL_REPEAT || tx->wrapT != IGFXGL_REPEAT ||
                (st->texEnvMode[0] != IGFXGL_MODULATE && st->texEnvMode[0] != IGFXGL_REPLACE) ||
                bm > 7 ||
                ((fl & IGFXGL_PF_DEPTH_TEST) && st->depthFunc != IGFXGL_LESS && st->depthFunc != IGFXGL_LEQUAL)) {
                p->statTriSpecMiss++;
            }
        }
        if (tx &&
            gl_wrap_supported(tx->wrapS) &&
            gl_wrap_supported(tx->wrapT) &&
            gl_texenv_supported(st->texEnvMode[0])) {
            fast = 1;
        } else {
            p->statTriMissMask |= 8u;
        }
    } else {
        p->statTriMissMask |= 2u;
    }
    if (fast) {
        p->statTriFast++;
    } else {
        p->statTriSlow++;
        p->statTriSlowFlags |= fl;
    }
    if (stIdx != 0xFFFFFFFFu) {
        p->lastStatStateIdx = stIdx;
        p->lastStatIsFast = (uint32_t)fast;
        p->lastStatValid = 1;
    }
}

static void gl_emit_scr_tri(
    IGFXGL_PIPELINE *p,
    const IGFXGL_FB *fb,
    const IGFXGL_SCR_VERT *sv0,
    const IGFXGL_SCR_VERT *sv1,
    const IGFXGL_SCR_VERT *sv2,
    float area,
    uint32_t pmode,
    uint32_t *ioStIdx)
{
    uint32_t stIdx = *ioStIdx;
    if (pmode == IGFXGL_LINE) {
        float mn = gl_minf(sv0->sy, gl_minf(sv1->sy, sv2->sy));
        float mx = gl_maxf(sv0->sy, gl_maxf(sv1->sy, sv2->sy));
        int16_t minY = (int16_t)gl_clampi(gl_floori(mn) - 2, 0, fb->height);
        int16_t maxY = (int16_t)gl_clampi(gl_floori(mx) + 2, 0, fb->height);
        if (minY < maxY) {
            if (p->directFb) {
                IGFXGL_FB *dfb = p->directFb;
                gl_stat_line(p, &p->directState, sv0, sv1);
                gl_stat_line(p, &p->directState, sv1, sv2);
                gl_stat_line(p, &p->directState, sv2, sv0);
                if ((int32_t)maxY > dfb->clipT && (int32_t)minY < dfb->clipB &&
                    dfb->clipL < dfb->clipR) {
                    const IGFXGL_PRIM_STATE *st = &p->directState;
                    gl_raster_line_verts(sv0, sv1, st, dfb, dfb->clipL, dfb->clipT, dfb->clipR, dfb->clipB);
                    gl_raster_line_verts(sv1, sv2, st, dfb, dfb->clipL, dfb->clipT, dfb->clipR, dfb->clipB);
                    gl_raster_line_verts(sv2, sv0, st, dfb, dfb->clipL, dfb->clipT, dfb->clipR, dfb->clipB);
                }
                p->statDirectPrims++;
            } else {
                IGFXGL_PRIM *pr = gl_alloc_prim(p, minY, maxY, &stIdx);
                *ioStIdx = stIdx;
                if (pr) {
                    pr->kind = IGFXGL_PRIM_WIRE_TRI;
                    pr->size = p->lineWidth;
                    gl_copy_line_vert(&pr->v[0], sv0);
                    gl_copy_line_vert(&pr->v[1], sv1);
                    gl_copy_line_vert(&pr->v[2], sv2);
                    if (p->states && stIdx < p->stateCount) {
                        gl_stat_line(p, &p->states[stIdx], sv0, sv1);
                        gl_stat_line(p, &p->states[stIdx], sv1, sv2);
                        gl_stat_line(p, &p->states[stIdx], sv2, sv0);
                    }
                }
            }
            p->statKindWireTri++;
            p->statTrisQueued++;
        }
    } else if (pmode == IGFXGL_POINT) {
        int e;
        const IGFXGL_SCR_VERT *ev[3];
        int half = gl_ftoi_round(p->pointSize * 0.5f) + 1;
        ev[0] = sv0; ev[1] = sv1; ev[2] = sv2;
        for (e = 0; e < 3; e++) {
            int syi = gl_floori(ev[e]->sy);
            int16_t minY = (int16_t)gl_clampi(syi - half, 0, fb->height);
            int16_t maxY = (int16_t)gl_clampi(syi + half + 1, 0, fb->height);
            if (p->directFb) {
                IGFXGL_PRIM pr;
                IGFXGL_FB *dfb = p->directFb;
                pr.kind = IGFXGL_PRIM_POINT;
                pr.minY = minY; pr.maxY = maxY; pr.size = p->pointSize;
                pr.v[0] = *ev[e];
                if ((int32_t)maxY > dfb->clipT && (int32_t)minY < dfb->clipB &&
                    dfb->clipL < dfb->clipR) {
                    gl_raster_point_band(&pr, &p->directState, dfb,
                                         dfb->clipL, dfb->clipT, dfb->clipR, dfb->clipB);
                }
                p->statDirectPrims++;
            } else {
                IGFXGL_PRIM *pr = gl_alloc_prim(p, minY, maxY, &stIdx);
                *ioStIdx = stIdx;
                if (pr) {
                    pr->kind = IGFXGL_PRIM_POINT;
                    pr->size = p->pointSize;
                    pr->v[0] = *ev[e];
                }
            }
            p->statKindPoint++;
        }
        p->statTrisQueued++;
    } else {
        float mn = gl_minf(sv0->sy, gl_minf(sv1->sy, sv2->sy));
        float mx = gl_maxf(sv0->sy, gl_maxf(sv1->sy, sv2->sy));
        int32_t mnX, mxX;
        int16_t minY, maxY;
        if (gl_fabsf(area) < 1e-4f) {
            p->statTrisCulled++;
            return;
        }
        mnX = gl_clampi(gl_floori(gl_minf(sv0->sx, gl_minf(sv1->sx, sv2->sx)) + 0.4995f), 0, fb->width);
        mxX = gl_clampi(gl_floori(gl_maxf(sv0->sx, gl_maxf(sv1->sx, sv2->sx)) + 0.5005f), 0, fb->width);
        minY = (int16_t)gl_clampi(gl_floori(mn + 0.4995f), 0, fb->height);
        maxY = (int16_t)gl_clampi(gl_floori(mx + 0.5005f), 0, fb->height);
        if (mnX < mxX && minY < maxY) {
            int32_t triArea = gl_ftoi_round(0.5f * gl_fabsf(area));
            if (p->directFb) {
                IGFXGL_PRIM pr;
                IGFXGL_FB *dfb = p->directFb;
                pr.kind = IGFXGL_PRIM_TRI;
                pr.minY = minY; pr.maxY = maxY; pr.size = 1.0f;
                pr.v[0] = *sv0; pr.v[1] = *sv1; pr.v[2] = *sv2;
                gl_stat_tri(p, 0xFFFFFFFFu, &p->directState);
                if (triArea > 0) {
                    p->statTriAreaSum += (uint64_t)(uint32_t)triArea;
                    if (p->directState.flags & IGFXGL_PF_BLEND) {
                        p->statTriBlendArea += (uint64_t)(uint32_t)triArea;
                    }
                }
                if ((int32_t)maxY > dfb->clipT && (int32_t)minY < dfb->clipB &&
                    dfb->clipL < dfb->clipR) {
                    IGFXGL_STRIP_STATS stats;
                    gl_memzero(&stats, sizeof(stats));
                    gl_raster_tri_band(&pr, &p->directState, dfb,
                                       dfb->clipL, dfb->clipT, dfb->clipR, dfb->clipB,
                                       &stats, NULL, NULL);
                    dfb->statZTotal += (uint64_t)stats.zTotal;
                    dfb->statZReject += (uint64_t)stats.zReject;
                    dfb->statGouraudPx += (uint64_t)stats.gouraudPx;
                    dfb->statLinearPx += (uint64_t)stats.linearPx;
                    dfb->statVfogPx += (uint64_t)stats.vfogPx;
                    dfb->statMmxBlendMask |= stats.mmxBlendMask;
                    dfb->statMmxTsc += stats.mmxTsc;
                    dfb->statFbTsc += stats.fbTsc;
                    dfb->statBinWorkTsc += stats.binWorkTsc;
                    dfb->statTriStrips += (uint64_t)stats.triStrips;
                    dfb->statTriCalls += (uint64_t)stats.triCalls;
                    dfb->statMipPx[0] += (uint64_t)stats.mipPx[0];
                    dfb->statMipPx[1] += (uint64_t)stats.mipPx[1];
                    dfb->statMipPx[2] += (uint64_t)stats.mipPx[2];
                    dfb->statMipPx[3] += (uint64_t)stats.mipPx[3];
                }
                p->statDirectPrims++;
            } else {
                IGFXGL_PRIM *pr = gl_alloc_prim(p, minY, maxY, &stIdx);
                *ioStIdx = stIdx;
                if (pr) {
                    pr->kind = IGFXGL_PRIM_TRI;
                    pr->size = 1.0f;
                    pr->v[0] = *sv0;
                    pr->v[1] = *sv1;
                    pr->v[2] = *sv2;
                    if (p->states && stIdx < p->stateCount) {
                        gl_stat_tri(p, stIdx, &p->states[stIdx]);
                        if (triArea > 0) {
                            p->statTriAreaSum += (uint64_t)(uint32_t)triArea;
                            if (p->states[stIdx].flags & IGFXGL_PF_BLEND) {
                                p->statTriBlendArea += (uint64_t)(uint32_t)triArea;
                            }
                        }
                    }
                }
            }
            p->statKindTri++;
            p->statTrisQueued++;
        }
    }
}

static void gl_emit_triangle(
    IGFXGL_PIPELINE *p,
    const IGFXGL_FB *fb,
    const IGFXGL_CLIP_VERT *c0,
    const IGFXGL_CLIP_VERT *c1,
    const IGFXGL_CLIP_VERT *c2,
    uint32_t *ioStIdx)
{
    IGFXGL_CLIP_VERT polyIn[3];
    IGFXGL_CLIP_VERT polyOut[16];
    int n, i;

    /* Fast-reject trivially outside clip volume */
    {
        uint32_t out0 = 0u, out1 = 0u, out2 = 0u;
        int pl;
        for (pl = 0; pl < 6; pl++) {
            if (gl_plane_dist(pl, c0->clip) < 0.0f) out0 |= (1u << pl);
            if (gl_plane_dist(pl, c1->clip) < 0.0f) out1 |= (1u << pl);
            if (gl_plane_dist(pl, c2->clip) < 0.0f) out2 |= (1u << pl);
        }
        if ((out0 & out1 & out2) != 0u) {
            p->statTrisCulled++;
            return;
        }
        if ((out0 | out1 | out2) == 0u) {
            polyOut[0] = *c0;
            polyOut[1] = *c1;
            polyOut[2] = *c2;
            n = 3;
        } else {
            polyIn[0] = *c0;
            polyIn[1] = *c1;
            polyIn[2] = *c2;
            if (p->shadeModel == IGFXGL_FLAT) {
                polyIn[0].color[0] = c2->color[0];
                polyIn[0].color[1] = c2->color[1];
                polyIn[0].color[2] = c2->color[2];
                polyIn[0].color[3] = c2->color[3];
                polyIn[1].color[0] = c2->color[0];
                polyIn[1].color[1] = c2->color[1];
                polyIn[1].color[2] = c2->color[2];
                polyIn[1].color[3] = c2->color[3];
            }
            n = gl_clip_poly(polyIn, 3, polyOut, 16);
            if (n < 3) {
                p->statTrisCulled++;
                return;
            }
        }
    }

    for (i = 1; i + 1 < n; i++) {
        IGFXGL_SCR_VERT sv0, sv1, sv2;
        float area;
        int isFront;
        uint32_t pmode;

        gl_to_screen(p, fb, &polyOut[0], &sv0);
        gl_to_screen(p, fb, &polyOut[i], &sv1);
        gl_to_screen(p, fb, &polyOut[i + 1], &sv2);

        /* Screen-space Y is flipped (downward), so signed area sign is inverted */
        area = (sv1.sx - sv0.sx) * (sv2.sy - sv0.sy) - (sv2.sx - sv0.sx) * (sv1.sy - sv0.sy);
        isFront = (p->frontFace == IGFXGL_CCW) ? (area < 0.0f) : (area > 0.0f);

        if (p->cullFace) {
            if (p->cullFaceMode == IGFXGL_FRONT_AND_BACK ||
                (p->cullFaceMode == IGFXGL_BACK && !isFront) ||
                (p->cullFaceMode == IGFXGL_FRONT && isFront)) {
                p->statTrisCulled++;
                continue;
            }
        }

        pmode = isFront ? p->polyModeFront : p->polyModeBack;
        gl_emit_scr_tri(p, fb, &sv0, &sv1, &sv2, area, pmode, ioStIdx);
    }
}

static __inline void gl_emit_tri_from_pos(
    IGFXGL_PIPELINE *p,
    const IGFXGL_FB *fb,
    IGFXGL_POS_VERT *pv0,
    IGFXGL_POS_VERT *pv1,
    IGFXGL_POS_VERT *pv2,
    uint32_t *ioStIdx)
{
    if ((pv0->outcode & pv1->outcode & pv2->outcode) != 0u) {
        p->statTrisCulled++;
        return;
    }
    if ((pv0->outcode | pv1->outcode | pv2->outcode) == 0u) {
        float area = (pv1->sx - pv0->sx) * (pv2->sy - pv0->sy) -
                     (pv2->sx - pv0->sx) * (pv1->sy - pv0->sy);
        int isFront = (p->frontFace == IGFXGL_CCW) ? (area < 0.0f) : (area > 0.0f);
        uint32_t pmode;

        if (p->cullFace) {
            if (p->cullFaceMode == IGFXGL_FRONT_AND_BACK ||
                (p->cullFaceMode == IGFXGL_BACK && !isFront) ||
                (p->cullFaceMode == IGFXGL_FRONT && isFront)) {
                p->statTrisCulled++;
                return;
            }
        }
        pmode = isFront ? p->polyModeFront : p->polyModeBack;
        if (pmode == IGFXGL_FILL && gl_fabsf(area) < 1e-4f) {
            p->statTrisCulled++;
            return;
        }
        {
            int needTex = (pmode == IGFXGL_FILL) ? 1 : 0;
            gl_finish_scr_vert(p, pv0, needTex);
            gl_finish_scr_vert(p, pv1, needTex);
            gl_finish_scr_vert(p, pv2, needTex);
        }
        gl_emit_scr_tri(p, fb, &pv0->sv, &pv1->sv, &pv2->sv, area, pmode, ioStIdx);
        return;
    }
    {
        IGFXGL_CLIP_VERT c0, c1, c2;
        gl_xform_vertex(p, pv0->src, &c0);
        gl_xform_vertex(p, pv1->src, &c1);
        gl_xform_vertex(p, pv2->src, &c2);
        gl_emit_triangle(p, fb, &c0, &c1, &c2, ioStIdx);
    }
}

static void gl_emit_scr_line(
    IGFXGL_PIPELINE *p,
    const IGFXGL_FB *fb,
    const IGFXGL_SCR_VERT *sv0,
    const IGFXGL_SCR_VERT *sv1,
    uint32_t *ioStIdx)
{
    uint32_t stIdx = *ioStIdx;
    float mn = gl_minf(sv0->sy, sv1->sy);
    float mx = gl_maxf(sv0->sy, sv1->sy);
    int16_t minY = (int16_t)gl_clampi(gl_floori(mn) - 2, 0, fb->height);
    int16_t maxY = (int16_t)gl_clampi(gl_floori(mx) + 2, 0, fb->height);
    if (minY >= maxY) return;
    if (p->directFb) {
        IGFXGL_FB *dfb = p->directFb;
        gl_stat_line(p, &p->directState, sv0, sv1);
        if ((int32_t)maxY > dfb->clipT && (int32_t)minY < dfb->clipB &&
            dfb->clipL < dfb->clipR) {
            gl_raster_line_verts(sv0, sv1, &p->directState, dfb,
                                 dfb->clipL, dfb->clipT, dfb->clipR, dfb->clipB);
        }
        p->statDirectPrims++;
    } else {
        IGFXGL_PRIM *pr = gl_alloc_prim(p, minY, maxY, &stIdx);
        *ioStIdx = stIdx;
        if (pr) {
            pr->kind = IGFXGL_PRIM_LINE;
            pr->size = p->lineWidth;
            gl_copy_line_vert(&pr->v[0], sv0);
            gl_copy_line_vert(&pr->v[1], sv1);
            if (p->states && stIdx < p->stateCount) {
                gl_stat_line(p, &p->states[stIdx], sv0, sv1);
            }
        }
    }
    p->statKindLine++;
}

static void gl_emit_line(
    IGFXGL_PIPELINE *p,
    const IGFXGL_FB *fb,
    const IGFXGL_CLIP_VERT *c0,
    const IGFXGL_CLIP_VERT *c1,
    uint32_t *ioStIdx)
{
    IGFXGL_CLIP_VERT a = *c0, b = *c1;
    int pl;
    for (pl = 0; pl < 6; pl++) {
        float da = gl_plane_dist(pl, a.clip);
        float db = gl_plane_dist(pl, b.clip);
        if (da < 0.0f && db < 0.0f) return;
        if (da < 0.0f || db < 0.0f) {
            float t = da / (da - db);
            IGFXGL_CLIP_VERT mid;
            gl_lerp_clip(&a, &b, t, &mid);
            if (da < 0.0f) a = mid;
            else b = mid;
        }
    }
    {
        IGFXGL_SCR_VERT sv0, sv1;
        gl_to_screen(p, fb, &a, &sv0);
        gl_to_screen(p, fb, &b, &sv1);
        gl_emit_scr_line(p, fb, &sv0, &sv1, ioStIdx);
    }
}

static __inline void gl_emit_line_from_pos(
    IGFXGL_PIPELINE *p,
    const IGFXGL_FB *fb,
    IGFXGL_POS_VERT *pv0,
    IGFXGL_POS_VERT *pv1,
    uint32_t *ioStIdx)
{
    if ((pv0->outcode & pv1->outcode) != 0u) {
        return;
    }
    if ((pv0->outcode | pv1->outcode) == 0u) {
        gl_finish_scr_vert(p, pv0, 0);
        gl_finish_scr_vert(p, pv1, 0);
        gl_emit_scr_line(p, fb, &pv0->sv, &pv1->sv, ioStIdx);
        return;
    }
    {
        IGFXGL_CLIP_VERT c0, c1;
        gl_xform_vertex(p, pv0->src, &c0);
        gl_xform_vertex(p, pv1->src, &c1);
        gl_emit_line(p, fb, &c0, &c1, ioStIdx);
    }
}

static __inline void gl_emit_wire_tri_from_pos(
    IGFXGL_PIPELINE *p,
    const IGFXGL_FB *fb,
    IGFXGL_POS_VERT *pv0,
    IGFXGL_POS_VERT *pv1,
    IGFXGL_POS_VERT *pv2,
    uint32_t *ioStIdx)
{
    if ((pv0->outcode & pv1->outcode & pv2->outcode) != 0u) {
        return;
    }
    if ((pv0->outcode | pv1->outcode | pv2->outcode) == 0u) {
        uint32_t stIdx = *ioStIdx;
        float mn, mx;
        int16_t minY, maxY;
        gl_finish_scr_vert(p, pv0, 0);
        gl_finish_scr_vert(p, pv1, 0);
        gl_finish_scr_vert(p, pv2, 0);
        mn = gl_minf(pv0->sv.sy, gl_minf(pv1->sv.sy, pv2->sv.sy));
        mx = gl_maxf(pv0->sv.sy, gl_maxf(pv1->sv.sy, pv2->sv.sy));
        minY = (int16_t)gl_clampi(gl_floori(mn) - 2, 0, fb->height);
        maxY = (int16_t)gl_clampi(gl_floori(mx) + 2, 0, fb->height);
        if (minY < maxY) {
            if (p->directFb) {
                IGFXGL_FB *dfb = p->directFb;
                gl_stat_line(p, &p->directState, &pv0->sv, &pv1->sv);
                gl_stat_line(p, &p->directState, &pv1->sv, &pv2->sv);
                gl_stat_line(p, &p->directState, &pv2->sv, &pv0->sv);
                if ((int32_t)maxY > dfb->clipT && (int32_t)minY < dfb->clipB &&
                    dfb->clipL < dfb->clipR) {
                    const IGFXGL_PRIM_STATE *st = &p->directState;
                    gl_raster_line_verts(&pv0->sv, &pv1->sv, st, dfb, dfb->clipL, dfb->clipT, dfb->clipR, dfb->clipB);
                    gl_raster_line_verts(&pv1->sv, &pv2->sv, st, dfb, dfb->clipL, dfb->clipT, dfb->clipR, dfb->clipB);
                    gl_raster_line_verts(&pv2->sv, &pv0->sv, st, dfb, dfb->clipL, dfb->clipT, dfb->clipR, dfb->clipB);
                }
                p->statDirectPrims++;
            } else {
                IGFXGL_PRIM *pr = gl_alloc_prim(p, minY, maxY, &stIdx);
                *ioStIdx = stIdx;
                if (pr) {
                    pr->kind = IGFXGL_PRIM_WIRE_TRI;
                    pr->size = p->lineWidth;
                    gl_copy_line_vert(&pr->v[0], &pv0->sv);
                    gl_copy_line_vert(&pr->v[1], &pv1->sv);
                    gl_copy_line_vert(&pr->v[2], &pv2->sv);
                    if (p->states && stIdx < p->stateCount) {
                        gl_stat_line(p, &p->states[stIdx], &pv0->sv, &pv1->sv);
                        gl_stat_line(p, &p->states[stIdx], &pv1->sv, &pv2->sv);
                        gl_stat_line(p, &p->states[stIdx], &pv2->sv, &pv0->sv);
                    }
                }
            }
            p->statKindWireTri++;
        }
        return;
    }
    gl_emit_line_from_pos(p, fb, pv0, pv1, ioStIdx);
    gl_emit_line_from_pos(p, fb, pv1, pv2, ioStIdx);
    gl_emit_line_from_pos(p, fb, pv2, pv0, ioStIdx);
}

static __inline void gl_emit_point_from_pos(
    IGFXGL_PIPELINE *p,
    const IGFXGL_FB *fb,
    IGFXGL_POS_VERT *pv0,
    uint32_t *ioStIdx)
{
    if (pv0->outcode != 0u) {
        return;
    }
    {
        uint32_t stIdx = *ioStIdx;
        int half = gl_ftoi_round(p->pointSize * 0.5f) + 1;
        int syi;
        int16_t minY, maxY;
        gl_finish_scr_vert(p, pv0, 0);
        syi = gl_floori(pv0->sv.sy);
        minY = (int16_t)gl_clampi(syi - half, 0, fb->height);
        maxY = (int16_t)gl_clampi(syi + half + 1, 0, fb->height);
        if (p->directFb) {
            IGFXGL_PRIM pr;
            IGFXGL_FB *dfb = p->directFb;
            pr.kind = IGFXGL_PRIM_POINT;
            pr.minY = minY; pr.maxY = maxY; pr.size = p->pointSize;
            pr.v[0] = pv0->sv;
            if ((int32_t)maxY > dfb->clipT && (int32_t)minY < dfb->clipB &&
                dfb->clipL < dfb->clipR) {
                gl_raster_point_band(&pr, &p->directState, dfb,
                                     dfb->clipL, dfb->clipT, dfb->clipR, dfb->clipB);
            }
            p->statDirectPrims++;
        } else {
            IGFXGL_PRIM *pr = gl_alloc_prim(p, minY, maxY, &stIdx);
            *ioStIdx = stIdx;
            if (pr) {
                pr->kind = IGFXGL_PRIM_POINT;
                pr->size = p->pointSize;
                pr->v[0] = pv0->sv;
            }
        }
        p->statKindPoint++;
    }
}

void igfxgl_pipeline_prepare_submit(IGFXGL_PIPELINE *p, const IGFXGL_FB *fb) {
    if (!p || !fb) return;
    igfxgl_pipeline_update_matrices(p);
    /* Precompute viewport & depth scale/bias once per submit */
    p->vpScaleX = 0.5f * (float)p->vpW;
    p->vpBiasX  = (float)p->vpX + p->vpScaleX;
    p->vpScaleY = 0.5f * (float)p->vpH;
    p->vpBiasY  = (float)fb->height - ((float)p->vpY + p->vpScaleY);
    p->zScale   = 0.5f * (p->depthFar - p->depthNear);
    p->zBias    = p->depthNear + p->zScale;
    if (!p->useDirtyLights || p->lightsDirty) {
        gl_prepare_lights(p);
        p->lightsDirty = 0;
    }
}

static __inline void gl_finish_scr_vert_flat_nonprov(
    const IGFXGL_PIPELINE *p,
    IGFXGL_POS_VERT *pv,
    uint32_t flatColor)
{
    const IGFXGL_VERT *in = pv->src;
    IGFXGL_SCR_VERT *s = &pv->sv;
    uint32_t t;
    if (pv->hasScr >= 2u) return;
    if (!pv->hasScr) {
        float dz = p->zBias + pv->clip[2] * pv->invW * p->zScale;
        s->sx = pv->sx;
        s->sy = pv->sy;
        s->sz = gl_clampf(dz, 0.0f, 1.0f) * 16777215.0f;
        s->invW = pv->invW;
        s->color = flatColor;
        if (p->fogEnable) {
            const float *mv = p->mvStack[p->mvTop];
            float ez = mv[2] * in->pos[0] + mv[6] * in->pos[1] + mv[10] * in->pos[2] + mv[14] * in->pos[3];
            float c = gl_fabsf(ez);
            float f = 1.0f;
            if (p->fogMode == IGFXGL_LINEAR) {
                float span = p->fogEnd - p->fogStart;
                f = (gl_fabsf(span) > 1e-6f) ? ((p->fogEnd - c) / span) : 0.0f;
            } else if (p->fogMode == IGFXGL_EXP) {
                f = gl_expf(-p->fogDensity * c);
            } else if (p->fogMode == IGFXGL_EXP2) {
                float d = p->fogDensity * c;
                f = gl_expf(-(d * d));
            }
            s->fog = gl_clampf(f, 0.0f, 1.0f);
        } else {
            s->fog = 1.0f;
        }
    }
    for (t = 0u; t < IGFXGL_MAX_TMU; t++) {
        float tc[4], outT[4], q;
        if (!p->texEnable2D[t] && !p->texEnable1D[t]) {
            s->s[t] = 0.0f;
            s->t[t] = 0.0f;
            continue;
        }
        tc[0] = in->tex[t][0];
        tc[1] = in->tex[t][1];
        tc[2] = in->tex[t][2];
        tc[3] = (in->tex[t][3] == 0.0f) ? 1.0f : in->tex[t][3];
        if (p->texIdentity[t]) {
            q = tc[3];
            if (q == 1.0f) { s->s[t] = tc[0]; s->t[t] = tc[1]; }
            else {
                float invQ = (gl_fabsf(q) > 1e-9f) ? (1.0f / q) : 1.0f;
                s->s[t] = tc[0] * invQ; s->t[t] = tc[1] * invQ;
            }
        } else {
            gl_mat4_mul_vec4(outT, p->texStack[t][p->texTop[t]], tc);
            q = (outT[3] == 0.0f) ? 1.0f : outT[3];
            if (q == 1.0f) { s->s[t] = outT[0]; s->t[t] = outT[1]; }
            else {
                float invQ = (gl_fabsf(q) > 1e-9f) ? (1.0f / q) : 1.0f;
                s->s[t] = outT[0] * invQ; s->t[t] = outT[1] * invQ;
            }
        }
    }
    pv->hasScr = 2u;
}

void igfxgl_pipeline_submit_prim(
    IGFXGL_PIPELINE *p,
    const IGFXGL_FB *fb,
    uint32_t         glMode,
    const IGFXGL_VERT *verts,
    uint32_t         count)
{
    IGFXGL_POS_VERT pv[4];
    uint32_t i, stIdx;

    if (!p || !fb || !verts || count == 0u || fb->width <= 0 || fb->height <= 0) {
        return;
    }
    igfxgl_pipeline_prepare_submit(p, fb);

    if (count > p->statMaxBatchVerts) p->statMaxBatchVerts = count;
    if (p->lightingEnable) p->statSubLit++;
    if (p->texEnable2D[0] || p->texEnable1D[0] || p->texEnable2D[1] || p->texEnable1D[1]) p->statSubTex++;
    if (p->blendEnable) p->statSubBlend++;
    if (p->fogEnable) p->statSubFog++;

    if (glMode == IGFXGL_LINES && count >= 512u &&
        p->submit_lines_mt_cb != NULL && !p->directFb) {
        p->statModeLine++;
        p->submit_lines_mt_cb(p->flushUser, verts, count >> 1);
        return;
    }

    stIdx = gl_ensure_state(p);

    switch (glMode) {
    case IGFXGL_POINTS:
        for (i = 0u; i < count; i++) {
            gl_xform_pos(p, fb, &verts[i], &pv[0]);
            gl_emit_point_from_pos(p, fb, &pv[0], &stIdx);
        }
        break;
    case IGFXGL_LINES:
        p->statModeLine++;
        for (i = 0u; i + 1u < count; i += 2u) {
            gl_xform_pos(p, fb, &verts[i], &pv[0]);
            gl_xform_pos(p, fb, &verts[i + 1u], &pv[1]);
            gl_emit_line_from_pos(p, fb, &pv[0], &pv[1], &stIdx);
        }
        break;
    case IGFXGL_LINE_STRIP:
        p->statModeLineStrip++;
        if (count >= 2u) {
            gl_xform_pos(p, fb, &verts[0], &pv[0]);
            for (i = 1u; i < count; i++) {
                gl_xform_pos(p, fb, &verts[i], &pv[1]);
                gl_emit_line_from_pos(p, fb, &pv[0], &pv[1], &stIdx);
                pv[0] = pv[1];
            }
        }
        break;
    case IGFXGL_LINE_LOOP:
        p->statModeLineLoop++;
        if (count == 3u) {
            gl_xform_pos(p, fb, &verts[0], &pv[0]);
            gl_xform_pos(p, fb, &verts[1], &pv[1]);
            gl_xform_pos(p, fb, &verts[2], &pv[2]);
            gl_emit_wire_tri_from_pos(p, fb, &pv[0], &pv[1], &pv[2], &stIdx);
        } else if (count >= 2u) {
            gl_xform_pos(p, fb, &verts[0], &pv[2]);
            pv[0] = pv[2];
            for (i = 1u; i < count; i++) {
                gl_xform_pos(p, fb, &verts[i], &pv[1]);
                gl_emit_line_from_pos(p, fb, &pv[0], &pv[1], &stIdx);
                pv[0] = pv[1];
            }
            gl_emit_line_from_pos(p, fb, &pv[0], &pv[2], &stIdx);
        }
        break;
    case IGFXGL_LINE_LOOP3:
        p->statModeLineLoop++;
        for (i = 0u; i + 2u < count; i += 3u) {
            gl_xform_pos3(p, &verts[i], &verts[i + 1u], &verts[i + 2u],
                          &pv[0], &pv[1], &pv[2]);
            gl_emit_wire_tri_from_pos(p, fb, &pv[0], &pv[1], &pv[2], &stIdx);
        }
        break;
    case IGFXGL_TRIANGLES: {
        int flatLitFast = (p->shadeModel == IGFXGL_FLAT && p->lightingEnable &&
                           !p->texGenS[0] && !p->texGenT[0] && !p->texGenS[1] && !p->texGenT[1] &&
                           p->polyModeFront == IGFXGL_FILL && p->polyModeBack == IGFXGL_FILL);
        p->statModeTri++;
        for (i = 0u; i + 2u < count; i += 3u) {
            gl_xform_pos3(p, &verts[i], &verts[i + 1u], &verts[i + 2u],
                          &pv[0], &pv[1], &pv[2]);
            if (flatLitFast && (pv[0].outcode | pv[1].outcode | pv[2].outcode) == 0u) {
                float area = (pv[1].sx - pv[0].sx) * (pv[2].sy - pv[0].sy) -
                             (pv[2].sx - pv[0].sx) * (pv[1].sy - pv[0].sy);
                int isFront = (p->frontFace == IGFXGL_CCW) ? (area < 0.0f) : (area > 0.0f);
                if ((p->cullFace &&
                     (p->cullFaceMode == IGFXGL_FRONT_AND_BACK ||
                      (p->cullFaceMode == IGFXGL_BACK && !isFront) ||
                      (p->cullFaceMode == IGFXGL_FRONT && isFront))) ||
                    gl_fabsf(area) < 1e-4f) {
                    p->statTrisCulled++;
                } else {
                    gl_finish_scr_vert(p, &pv[2], 1);
                    gl_finish_scr_vert_flat_nonprov(p, &pv[0], pv[2].sv.color);
                    gl_finish_scr_vert_flat_nonprov(p, &pv[1], pv[2].sv.color);
                    gl_emit_scr_tri(p, fb, &pv[0].sv, &pv[1].sv, &pv[2].sv, area, IGFXGL_FILL, &stIdx);
                }
            } else {
                gl_emit_tri_from_pos(p, fb, &pv[0], &pv[1], &pv[2], &stIdx);
            }
        }
        break;
    }
    case IGFXGL_TRIANGLE_STRIP:
        p->statModeTri++;
        if (count >= 3u) {
            gl_xform_pos(p, fb, &verts[0], &pv[0]);
            gl_xform_pos(p, fb, &verts[1], &pv[1]);
            for (i = 2u; i < count; i++) {
                gl_xform_pos(p, fb, &verts[i], &pv[2]);
                if ((i & 1u) == 0u) {
                    gl_emit_tri_from_pos(p, fb, &pv[0], &pv[1], &pv[2], &stIdx);
                } else {
                    gl_emit_tri_from_pos(p, fb, &pv[1], &pv[0], &pv[2], &stIdx);
                }
                pv[0] = pv[1];
                pv[1] = pv[2];
            }
        }
        break;
    case IGFXGL_TRIANGLE_FAN:
    case IGFXGL_POLYGON:
        p->statModeTri++;
        if (count >= 3u) {
            gl_xform_pos(p, fb, &verts[0], &pv[0]);
            gl_xform_pos(p, fb, &verts[1], &pv[1]);
            for (i = 2u; i < count; i++) {
                gl_xform_pos(p, fb, &verts[i], &pv[2]);
                gl_emit_tri_from_pos(p, fb, &pv[0], &pv[1], &pv[2], &stIdx);
                pv[1] = pv[2];
            }
        }
        break;
    case IGFXGL_QUADS: {
        int noTexGenFill = (!p->texGenS[0] && !p->texGenT[0] && !p->texGenS[1] && !p->texGenT[1] &&
                            p->polyModeFront == IGFXGL_FILL && p->polyModeBack == IGFXGL_FILL);
        int flatLitFast = (p->shadeModel == IGFXGL_FLAT && p->lightingEnable && noTexGenFill);
        int smoothDirFast = (p->shadeModel == IGFXGL_SMOOTH && p->lightingEnable &&
                             p->allLightsDirectional && !p->lightModelLocalViewer &&
                             !p->colorMaterialEnable && noTexGenFill);
        p->statModeQuad++;
        for (i = 0u; i + 3u < count; i += 4u) {
            gl_xform_pos4(p, &verts[i], &verts[i + 1u], &verts[i + 2u], &verts[i + 3u],
                          &pv[0], &pv[1], &pv[2], &pv[3]);
            if ((flatLitFast || smoothDirFast) &&
                (pv[0].outcode | pv[1].outcode | pv[2].outcode | pv[3].outcode) == 0u) {
                int sameNorm = flatLitFast ||
                    (verts[i].normal[0] == verts[i + 1u].normal[0] &&
                     verts[i].normal[1] == verts[i + 1u].normal[1] &&
                     verts[i].normal[2] == verts[i + 1u].normal[2] &&
                     verts[i].normal[0] == verts[i + 2u].normal[0] &&
                     verts[i].normal[1] == verts[i + 2u].normal[1] &&
                     verts[i].normal[2] == verts[i + 2u].normal[2] &&
                     verts[i].normal[0] == verts[i + 3u].normal[0] &&
                     verts[i].normal[1] == verts[i + 3u].normal[1] &&
                     verts[i].normal[2] == verts[i + 3u].normal[2]);
                if (sameNorm) {
                    float a0 = (pv[1].sx - pv[0].sx) * (pv[2].sy - pv[0].sy) -
                               (pv[2].sx - pv[0].sx) * (pv[1].sy - pv[0].sy);
                    float a1 = (pv[2].sx - pv[0].sx) * (pv[3].sy - pv[0].sy) -
                               (pv[3].sx - pv[0].sx) * (pv[2].sy - pv[0].sy);
                    int f0 = (p->frontFace == IGFXGL_CCW) ? (a0 < 0.0f) : (a0 > 0.0f);
                    int f1 = (p->frontFace == IGFXGL_CCW) ? (a1 < 0.0f) : (a1 > 0.0f);
                    int k0 = !((p->cullFace &&
                                (p->cullFaceMode == IGFXGL_FRONT_AND_BACK ||
                                 (p->cullFaceMode == IGFXGL_BACK && !f0) ||
                                 (p->cullFaceMode == IGFXGL_FRONT && f0))) ||
                               gl_fabsf(a0) < 1e-4f);
                    int k1 = !((p->cullFace &&
                                (p->cullFaceMode == IGFXGL_FRONT_AND_BACK ||
                                 (p->cullFaceMode == IGFXGL_BACK && !f1) ||
                                 (p->cullFaceMode == IGFXGL_FRONT && f1))) ||
                               gl_fabsf(a1) < 1e-4f);
                    if (!k0) p->statTrisCulled++;
                    if (!k1) p->statTrisCulled++;
                    if (k0 || k1) {
                        uint32_t litCol;
                        if (flatLitFast) {
                            gl_finish_scr_vert(p, &pv[3], 1);
                            litCol = pv[3].sv.color;
                            gl_finish_scr_vert_flat_nonprov(p, &pv[0], litCol);
                            if (k0) gl_finish_scr_vert_flat_nonprov(p, &pv[1], litCol);
                            gl_finish_scr_vert_flat_nonprov(p, &pv[2], litCol);
                        } else {
                            gl_finish_scr_vert(p, &pv[0], 1);
                            litCol = pv[0].sv.color;
                            if (k0) gl_finish_scr_vert_flat_nonprov(p, &pv[1], litCol);
                            gl_finish_scr_vert_flat_nonprov(p, &pv[2], litCol);
                            if (k1) gl_finish_scr_vert_flat_nonprov(p, &pv[3], litCol);
                        }
                        if (k0) gl_emit_scr_tri(p, fb, &pv[0].sv, &pv[1].sv, &pv[2].sv, a0, IGFXGL_FILL, &stIdx);
                        if (k1) gl_emit_scr_tri(p, fb, &pv[0].sv, &pv[2].sv, &pv[3].sv, a1, IGFXGL_FILL, &stIdx);
                    }
                    continue;
                }
            }
            gl_emit_tri_from_pos(p, fb, &pv[0], &pv[1], &pv[2], &stIdx);
            gl_emit_tri_from_pos(p, fb, &pv[0], &pv[2], &pv[3], &stIdx);
        }
        break;
    }
    case IGFXGL_QUAD_STRIP:
        p->statModeQuad++;
        if (count >= 4u) {
            gl_xform_pos(p, fb, &verts[0], &pv[0]);
            gl_xform_pos(p, fb, &verts[1], &pv[1]);
            for (i = 2u; i + 1u < count; i += 2u) {
                gl_xform_pos(p, fb, &verts[i], &pv[2]);
                gl_xform_pos(p, fb, &verts[i + 1u], &pv[3]);
                gl_emit_tri_from_pos(p, fb, &pv[0], &pv[1], &pv[3], &stIdx);
                gl_emit_tri_from_pos(p, fb, &pv[0], &pv[3], &pv[2], &stIdx);
                pv[0] = pv[2];
                pv[1] = pv[3];
            }
        }
        break;
    default:
        break;
    }
}

/* ---- Fragment Test & Blend Helpers -------------------------------------- */

static __inline int gl_cmp_func(uint32_t func, uint32_t src, uint32_t dst) {
    switch (func) {
    case IGFXGL_LESS:     return (src < dst);
    case IGFXGL_LEQUAL:   return (src <= dst);
    case IGFXGL_GREATER:  return (src > dst);
    case IGFXGL_GEQUAL:   return (src >= dst);
    case IGFXGL_EQUAL:    return (src == dst);
    case IGFXGL_NOTEQUAL: return (src != dst);
    case IGFXGL_ALWAYS:   return 1;
    case IGFXGL_NEVER:
    default:              return 0;
    }
}

static __inline uint8_t gl_stencil_op_apply(uint32_t op, uint8_t cur, uint8_t ref) {
    switch (op) {
    case IGFXGL_ZERO:    return 0u;
    case IGFXGL_REPLACE: return ref;
    case IGFXGL_INCR:    return (cur < 255u) ? (uint8_t)(cur + 1u) : 255u;
    case IGFXGL_DECR:    return (cur > 0u) ? (uint8_t)(cur - 1u) : 0u;
    case IGFXGL_INVERT:  return (uint8_t)(~cur);
    case IGFXGL_KEEP:
    default:             return cur;
    }
}

static __inline uint32_t gl_blend_factor(
    uint32_t factor, uint32_t ch,
    uint32_t sr, uint32_t sg, uint32_t sb, uint32_t sa,
    uint32_t dr, uint32_t dg, uint32_t db, uint32_t da)
{
    uint32_t s = (ch == 0u) ? sr : (ch == 1u) ? sg : (ch == 2u) ? sb : sa;
    uint32_t d = (ch == 0u) ? dr : (ch == 1u) ? dg : (ch == 2u) ? db : da;
    switch (factor) {
    case IGFXGL_ZERO:                return 0u;
    case IGFXGL_ONE:                 return 255u;
    case IGFXGL_SRC_COLOR:           return s;
    case IGFXGL_ONE_MINUS_SRC_COLOR: return 255u - s;
    case IGFXGL_DST_COLOR:           return d;
    case IGFXGL_ONE_MINUS_DST_COLOR: return 255u - d;
    case IGFXGL_SRC_ALPHA:           return sa;
    case IGFXGL_ONE_MINUS_SRC_ALPHA: return 255u - sa;
    case IGFXGL_DST_ALPHA:           return da;
    case IGFXGL_ONE_MINUS_DST_ALPHA: return 255u - da;
    case IGFXGL_SRC_ALPHA_SATURATE:
        if (ch == 3u) return 255u;
        return (sa < (255u - da)) ? sa : (255u - da);
    default: return 255u;
    }
}

static __inline uint32_t gl_mip_level_from_rho(float rho, uint32_t maxLevel) {
    union { float f; uint32_t u; } v;
    uint32_t li;
    if (rho <= 1.41421356f) return 0u;
    v.f = rho;
    li = (v.u - 0x3F3504F3u) >> 23;
    return (li > maxLevel) ? maxLevel : li;
}

static uint32_t gl_sample_tex(const IGFXGL_TEX_OBJ *tex, float s, float t, float rho) {
    uint32_t lvl = 0u;
    const IGFXGL_TEX_LEVEL *lv;
    int linear;
    if (!tex) return 0xFFFFFFFFu;

    if (tex->maxLevel > 0u &&
        (tex->minFilter == IGFXGL_NEAREST_MIPMAP_NEAREST ||
         tex->minFilter == IGFXGL_LINEAR_MIPMAP_NEAREST ||
         tex->minFilter == IGFXGL_NEAREST_MIPMAP_LINEAR ||
         tex->minFilter == IGFXGL_LINEAR_MIPMAP_LINEAR)) {
        lvl = gl_mip_level_from_rho(rho, tex->maxLevel);
    }
    lv = &tex->levels[lvl];
    if (!lv->pixels || lv->width == 0u || lv->height == 0u) {
        lv = &tex->levels[0];
        if (!lv->pixels || lv->width == 0u || lv->height == 0u) {
            return 0xFFFFFFFFu;
        }
    }

    linear = (rho <= 1.0f)
             ? (tex->magFilter == IGFXGL_LINEAR)
             : (tex->minFilter == IGFXGL_LINEAR ||
                tex->minFilter == IGFXGL_LINEAR_MIPMAP_NEAREST ||
                tex->minFilter == IGFXGL_LINEAR_MIPMAP_LINEAR);

    if (!linear) {
        int ix, iy;
        if (tex->wrapS == IGFXGL_REPEAT) {
            if (lv->isPow2) ix = gl_floori(s * (float)lv->width) & (int)lv->wMask;
            else {
                float fs = s * (float)lv->width;
                fs -= (float)gl_floori(fs);
                ix = gl_clampi(gl_floori(fs), 0, (int)lv->width - 1);
            }
        } else {
            ix = gl_clampi(gl_floori(s * (float)lv->width), 0, (int)lv->width - 1);
        }
        if (tex->wrapT == IGFXGL_REPEAT) {
            if (lv->isPow2) iy = gl_floori(t * (float)lv->height) & (int)lv->hMask;
            else {
                float ft = t * (float)lv->height;
                ft -= (float)gl_floori(ft);
                iy = gl_clampi(gl_floori(ft), 0, (int)lv->height - 1);
            }
        } else {
            iy = gl_clampi(gl_floori(t * (float)lv->height), 0, (int)lv->height - 1);
        }
        return lv->pixels[lv->isPow2 ? (((uint32_t)iy << lv->wShift) | (uint32_t)ix)
                                     : ((uint32_t)iy * lv->width + (uint32_t)ix)];
    }

    /* Bilinear filter */
    {
        float u = s * (float)lv->width - 0.5f;
        float v = t * (float)lv->height - 0.5f;
        int x0 = gl_floori(u);
        int y0 = gl_floori(v);
        uint32_t fx = (uint32_t)gl_ftoi_round((u - (float)x0) * 256.0f);
        uint32_t fy = (uint32_t)gl_ftoi_round((v - (float)y0) * 256.0f);
        int x1 = x0 + 1, y1 = y0 + 1;
        if (fx > 256u) fx = 256u;
        if (fy > 256u) fy = 256u;
        if (tex->wrapS == IGFXGL_REPEAT && lv->isPow2) {
            x0 &= (int)lv->wMask; x1 &= (int)lv->wMask;
        } else {
            x0 = gl_clampi(x0, 0, (int)lv->width - 1);
            x1 = gl_clampi(x1, 0, (int)lv->width - 1);
        }
        if (tex->wrapT == IGFXGL_REPEAT && lv->isPow2) {
            y0 &= (int)lv->hMask; y1 &= (int)lv->hMask;
        } else {
            y0 = gl_clampi(y0, 0, (int)lv->height - 1);
            y1 = gl_clampi(y1, 0, (int)lv->height - 1);
        }
        {
            uint32_t c00 = lv->pixels[(uint32_t)y0 * lv->width + (uint32_t)x0];
            uint32_t c10 = lv->pixels[(uint32_t)y0 * lv->width + (uint32_t)x1];
            uint32_t c01 = lv->pixels[(uint32_t)y1 * lv->width + (uint32_t)x0];
            uint32_t c11 = lv->pixels[(uint32_t)y1 * lv->width + (uint32_t)x1];
            uint32_t ifx = 256u - fx, ify = 256u - fy;
            uint32_t w00 = (ifx * ify) >> 8;
            uint32_t w10 = (fx  * ify) >> 8;
            uint32_t w01 = (ifx * fy ) >> 8;
            uint32_t w11 = (fx  * fy ) >> 8;
            uint32_t a = (((c00 >> 24) & 0xFFu) * w00 + ((c10 >> 24) & 0xFFu) * w10 +
                          ((c01 >> 24) & 0xFFu) * w01 + ((c11 >> 24) & 0xFFu) * w11) >> 8;
            uint32_t r = (((c00 >> 16) & 0xFFu) * w00 + ((c10 >> 16) & 0xFFu) * w10 +
                          ((c01 >> 16) & 0xFFu) * w01 + ((c11 >> 16) & 0xFFu) * w11) >> 8;
            uint32_t g = (((c00 >>  8) & 0xFFu) * w00 + ((c10 >>  8) & 0xFFu) * w10 +
                          ((c01 >>  8) & 0xFFu) * w01 + ((c11 >>  8) & 0xFFu) * w11) >> 8;
            uint32_t b = (( c00        & 0xFFu) * w00 + ( c10        & 0xFFu) * w10 +
                          ( c01        & 0xFFu) * w01 + ( c11        & 0xFFu) * w11) >> 8;
            return gl_pack_bgra((uint8_t)r, (uint8_t)g, (uint8_t)b, (uint8_t)a);
        }
    }
}

static __inline void gl_apply_texenv(
    uint32_t mode, uint32_t texPx,
    uint32_t *cr, uint32_t *cg, uint32_t *cb, uint32_t *ca)
{
    uint32_t ta = (texPx >> 24) & 0xFFu;
    uint32_t tr = (texPx >> 16) & 0xFFu;
    uint32_t tg = (texPx >>  8) & 0xFFu;
    uint32_t tb =  texPx        & 0xFFu;
    switch (mode) {
    case IGFXGL_REPLACE:
        *cr = tr; *cg = tg; *cb = tb; *ca = ta;
        break;
    case IGFXGL_DECAL:
        *cr = gl_div255(*cr * (255u - ta) + tr * ta);
        *cg = gl_div255(*cg * (255u - ta) + tg * ta);
        *cb = gl_div255(*cb * (255u - ta) + tb * ta);
        break;
    case IGFXGL_ADD:
        *cr = (*cr + tr > 255u) ? 255u : (*cr + tr);
        *cg = (*cg + tg > 255u) ? 255u : (*cg + tg);
        *cb = (*cb + tb > 255u) ? 255u : (*cb + tb);
        *ca = gl_div255(*ca * ta);
        break;
    case IGFXGL_MODULATE:
    default:
        *cr = gl_div255(*cr * tr);
        *cg = gl_div255(*cg * tg);
        *cb = gl_div255(*cb * tb);
        *ca = gl_div255(*ca * ta);
        break;
    }
}

static __inline void gl_write_pixel(
    IGFXGL_FB *fb,
    const IGFXGL_PRIM_STATE *st,
    int32_t idx,
    uint32_t zVal,
    uint32_t sr, uint32_t sg, uint32_t sb, uint32_t sa)
{
    if (st->flags & IGFXGL_PF_ALPHA_TEST) {
        if (!gl_cmp_func(st->alphaFunc, sa, st->alphaRef)) {
            return;
        }
    }

    if (st->flags & IGFXGL_PF_STENCIL_TEST && fb->stencil) {
        uint8_t sOld = fb->stencil[idx];
        int sPass = gl_cmp_func(st->stencilFunc,
                                (uint32_t)(st->stencilRef & st->stencilMask),
                                (uint32_t)(sOld & st->stencilMask));
        if (!sPass) {
            uint8_t nv = gl_stencil_op_apply(st->stencilFail, sOld, st->stencilRef);
            fb->stencil[idx] = (uint8_t)((sOld & ~st->stencilWriteMask) | (nv & st->stencilWriteMask));
            return;
        }
    }

    if ((st->flags & IGFXGL_PF_DEPTH_TEST) && fb->depth) {
        uint32_t zDst = fb->depth[idx];
        if (!gl_cmp_func(st->depthFunc, zVal, zDst)) {
            if ((st->flags & IGFXGL_PF_STENCIL_TEST) && fb->stencil) {
                uint8_t sOld = fb->stencil[idx];
                uint8_t nv = gl_stencil_op_apply(st->stencilZFail, sOld, st->stencilRef);
                fb->stencil[idx] = (uint8_t)((sOld & ~st->stencilWriteMask) | (nv & st->stencilWriteMask));
            }
            return;
        }
    }

    if ((st->flags & IGFXGL_PF_STENCIL_TEST) && fb->stencil) {
        uint8_t sOld = fb->stencil[idx];
        uint8_t nv = gl_stencil_op_apply(st->stencilZPass, sOld, st->stencilRef);
        fb->stencil[idx] = (uint8_t)((sOld & ~st->stencilWriteMask) | (nv & st->stencilWriteMask));
    }

    if ((st->flags & IGFXGL_PF_DEPTH_WRITE) && fb->depth) {
        fb->depth[idx] = zVal;
    }

    if ((st->flags & IGFXGL_PF_BLEND) && fb->color) {
        uint32_t dst = fb->color[idx];
        uint32_t da = (dst >> 24) & 0xFFu;
        uint32_t dr = (dst >> 16) & 0xFFu;
        uint32_t dg = (dst >>  8) & 0xFFu;
        uint32_t db =  dst        & 0xFFu;
        uint32_t fr = gl_div255(sr * gl_blend_factor(st->blendSrc, 0u, sr, sg, sb, sa, dr, dg, db, da) +
                                dr * gl_blend_factor(st->blendDst, 0u, sr, sg, sb, sa, dr, dg, db, da));
        uint32_t fg = gl_div255(sg * gl_blend_factor(st->blendSrc, 1u, sr, sg, sb, sa, dr, dg, db, da) +
                                dg * gl_blend_factor(st->blendDst, 1u, sr, sg, sb, sa, dr, dg, db, da));
        uint32_t fb_ = gl_div255(sb * gl_blend_factor(st->blendSrc, 2u, sr, sg, sb, sa, dr, dg, db, da) +
                                 db * gl_blend_factor(st->blendDst, 2u, sr, sg, sb, sa, dr, dg, db, da));
        uint32_t fa = gl_div255(sa * gl_blend_factor(st->blendSrc, 3u, sr, sg, sb, sa, dr, dg, db, da) +
                                da * gl_blend_factor(st->blendDst, 3u, sr, sg, sb, sa, dr, dg, db, da));
        sr = (fr > 255u) ? 255u : fr;
        sg = (fg > 255u) ? 255u : fg;
        sb = (fb_ > 255u) ? 255u : fb_;
        sa = (fa > 255u) ? 255u : fa;
    }

    if (fb->color) {
        uint32_t packed = gl_pack_bgra((uint8_t)sr, (uint8_t)sg, (uint8_t)sb, (uint8_t)sa);
        if (st->flags & IGFXGL_PF_COLOR_MASK_ALL) {
            fb->color[idx] = packed;
        } else {
            uint32_t cmask = ((st->colorMask & 1u) ? 0x00FF0000u : 0u) |
                             ((st->colorMask & 2u) ? 0x0000FF00u : 0u) |
                             ((st->colorMask & 4u) ? 0x000000FFu : 0u) |
                             ((st->colorMask & 8u) ? 0xFF000000u : 0u);
            fb->color[idx] = (fb->color[idx] & ~cmask) | (packed & cmask);
        }
    }
}

/* ---- Scanline Triangle Rasterizer (Band-Clipped, Pure Integer Inner) ---- */

static __inline int64_t gl_dtoi64_round(double x) {
#if defined(__i386__) && !defined(__IGFXGL_HOST_TEST__)
    int64_t r;
    __asm__("fistpll %0" : "=m"(r) : "t"(x) : "st");
    return r;
#else
    return (x >= 0.0) ? (int64_t)(x + 0.5) : (int64_t)(x - 0.5);
#endif
}

static __inline uint32_t gl_clamp_z24(int32_t z6) {
    int32_t z = z6 >> 6;
    if (z < 0) return 0u;
    if (z > 0x00FFFFFF) return 0x00FFFFFFu;
    return (uint32_t)z;
}

static __inline uint32_t gl_clamp_c8(int32_t c16) {
    int32_t c = c16 >> 16;
    if (c < 0) return 0u;
    if (c > 255) return 255u;
    return (uint32_t)c;
}

static __inline uint32_t gl_pack_c16(int32_t r16, int32_t g16, int32_t b16, int32_t a16) {
    return ((uint32_t)(a16 & 0x00FF0000) << 8) |
           ((uint32_t)(r16 & 0x00FF0000)) |
           ((uint32_t)(g16 & 0x00FF0000) >> 8) |
           ((uint32_t)b16 >> 16);
}

static __inline __attribute__((always_inline)) uint32_t gl_sample_bilerp_pow2(
    const uint32_t *texPx,
    int32_t u16, int32_t v16,
    uint32_t wMask, uint32_t hMask, uint8_t wShift)
{
    uint32_t x0 = ((uint32_t)(u16 >> 16)) & wMask;
    uint32_t y0 = ((uint32_t)(v16 >> 16)) & hMask;
    uint32_t x1 = (x0 + 1u) & wMask;
    uint32_t y1 = (y0 + 1u) & hMask;
    uint32_t fx = ((uint32_t)u16 >> 8) & 0xFFu;
    uint32_t fy = ((uint32_t)v16 >> 8) & 0xFFu;
    uint32_t w11 = (fx * fy) >> 8;
    uint32_t w10 = fx - w11;
    uint32_t w01 = fy - w11;
    uint32_t w00 = 256u - fx - w01;
    uint32_t row0 = y0 << wShift;
    uint32_t row1 = y1 << wShift;
    uint32_t c = texPx[row0 | x0];
    uint32_t rb = (c & 0x00FF00FFu) * w00;
    uint32_t ag = ((c >> 8) & 0x00FF00FFu) * w00;
    c = texPx[row0 | x1];
    rb += (c & 0x00FF00FFu) * w10;
    ag += ((c >> 8) & 0x00FF00FFu) * w10;
    c = texPx[row1 | x0];
    rb += (c & 0x00FF00FFu) * w01;
    ag += ((c >> 8) & 0x00FF00FFu) * w01;
    c = texPx[row1 | x1];
    rb += (c & 0x00FF00FFu) * w11;
    ag += ((c >> 8) & 0x00FF00FFu) * w11;
    return ((rb >> 8) & 0x00FF00FFu) | (ag & 0xFF00FF00u);
}

static __inline __attribute__((always_inline)) uint32_t gl_modulate_rgba8_bgra(
    uint32_t tpx, uint32_t vr, uint32_t vg, uint32_t vb, uint32_t va)
{
    uint32_t a = gl_div255(((tpx >> 24) & 0xFFu) * va);
    uint32_t r = gl_div255(((tpx >> 16) & 0xFFu) * vr);
    uint32_t g = gl_div255(((tpx >>  8) & 0xFFu) * vg);
    uint32_t b = gl_div255(( tpx        & 0xFFu) * vb);
    return (a << 24) | (r << 16) | (g << 8) | b;
}

static __inline uint32_t gl_modulate_bgra(uint32_t c0, uint32_t c1) {
    uint32_t a = gl_div255(((c0 >> 24) & 0xFFu) * ((c1 >> 24) & 0xFFu));
    uint32_t r = gl_div255(((c0 >> 16) & 0xFFu) * ((c1 >> 16) & 0xFFu));
    uint32_t g = gl_div255(((c0 >>  8) & 0xFFu) * ((c1 >>  8) & 0xFFu));
    uint32_t b = gl_div255(( c0        & 0xFFu) * ( c1        & 0xFFu));
    return (a << 24) | (r << 16) | (g << 8) | b;
}

static __inline uint32_t gl_blend_general_bgra(
    uint32_t src, uint32_t dst, uint16_t blendSrc, uint16_t blendDst)
{
    uint32_t sa = (src >> 24) & 0xFFu;
    uint32_t sr = (src >> 16) & 0xFFu;
    uint32_t sg = (src >>  8) & 0xFFu;
    uint32_t sb =  src        & 0xFFu;
    uint32_t da = (dst >> 24) & 0xFFu;
    uint32_t dr = (dst >> 16) & 0xFFu;
    uint32_t dg = (dst >>  8) & 0xFFu;
    uint32_t db =  dst        & 0xFFu;
    uint32_t fr = gl_div255(sr * gl_blend_factor(blendSrc, 0u, sr, sg, sb, sa, dr, dg, db, da) +
                            dr * gl_blend_factor(blendDst, 0u, sr, sg, sb, sa, dr, dg, db, da));
    uint32_t fg = gl_div255(sg * gl_blend_factor(blendSrc, 1u, sr, sg, sb, sa, dr, dg, db, da) +
                            dg * gl_blend_factor(blendDst, 1u, sr, sg, sb, sa, dr, dg, db, da));
    uint32_t fb = gl_div255(sb * gl_blend_factor(blendSrc, 2u, sr, sg, sb, sa, dr, dg, db, da) +
                            db * gl_blend_factor(blendDst, 2u, sr, sg, sb, sa, dr, dg, db, da));
    uint32_t fa = gl_div255(sa * gl_blend_factor(blendSrc, 3u, sr, sg, sb, sa, dr, dg, db, da) +
                            da * gl_blend_factor(blendDst, 3u, sr, sg, sb, sa, dr, dg, db, da));
    if (fr > 255u) fr = 255u;
    if (fg > 255u) fg = 255u;
    if (fb > 255u) fb = 255u;
    if (fa > 255u) fa = 255u;
    return (fa << 24) | (fr << 16) | (fg << 8) | fb;
}

static __inline uint32_t gl_blend_fast_bgra(
    uint32_t src, uint32_t dst, int blendMode, uint16_t blendSrc, uint16_t blendDst)
{
    switch (blendMode) {
    case 1:
        return gl_blend_src_alpha_bgra(src, dst);
    case 2: {
        uint32_t sa = (src >> 24) & 0xFFu;
        uint32_t s_rb = gl_div255_swar((src & 0x00FF00FFu) * sa);
        uint32_t s_ag = gl_div255_swar(((src >> 8) & 0x00FF00FFu) * sa);
        uint32_t rb = gl_sat_add_swar(s_rb, dst & 0x00FF00FFu);
        uint32_t ag = gl_sat_add_swar(s_ag, (dst >> 8) & 0x00FF00FFu);
        return (ag << 8) | rb;
    }
    case 3: {
        uint32_t rb = gl_sat_add_swar(src & 0x00FF00FFu, dst & 0x00FF00FFu);
        uint32_t ag = gl_sat_add_swar((src >> 8) & 0x00FF00FFu, (dst >> 8) & 0x00FF00FFu);
        return (ag << 8) | rb;
    }
    case 4: {
        uint32_t isa = 255u - ((src >> 24) & 0xFFu);
        uint32_t d_rb = gl_div255_swar((dst & 0x00FF00FFu) * isa);
        uint32_t d_ag = gl_div255_swar(((dst >> 8) & 0x00FF00FFu) * isa);
        uint32_t rb = gl_sat_add_swar(src & 0x00FF00FFu, d_rb);
        uint32_t ag = gl_sat_add_swar((src >> 8) & 0x00FF00FFu, d_ag);
        return (ag << 8) | rb;
    }
    case 5:
        return gl_modulate_bgra(src, dst);
    case 6:
        return src;
    case 7:
        return gl_blend_one_src_alpha_bgra(src, dst);
    default:
        return gl_blend_general_bgra(src, dst, blendSrc, blendDst);
    }
}

static __inline uint32_t gl_wrap_coord_int(
    int32_t c, uint32_t dim, uint32_t mask, int isPow2, uint32_t wrap)
{
    if (wrap == IGFXGL_REPEAT) {
        if (isPow2) return ((uint32_t)c) & mask;
        c %= (int32_t)dim;
        if (c < 0) c += (int32_t)dim;
        return (uint32_t)c;
    }
    if (c < 0) return 0u;
    if ((uint32_t)c >= dim) return dim - 1u;
    return (uint32_t)c;
}

static __inline uint32_t gl_sample_tex_fast_int(
    const IGFXGL_TEX_LEVEL *lv,
    int32_t u16, int32_t v16,
    uint32_t wrapS, uint32_t wrapT,
    int linear)
{
    const uint32_t *texPx = lv->pixels;
    if (!linear) {
        uint32_t ix = gl_wrap_coord_int(u16 >> 16, lv->width, lv->wMask, lv->isPow2, wrapS);
        uint32_t iy = gl_wrap_coord_int(v16 >> 16, lv->height, lv->hMask, lv->isPow2, wrapT);
        return texPx[lv->isPow2 ? ((iy << lv->wShift) | ix) : (iy * lv->width + ix)];
    }
    {
        int32_t ix0 = u16 >> 16, iy0 = v16 >> 16;
        uint32_t x0 = gl_wrap_coord_int(ix0, lv->width, lv->wMask, lv->isPow2, wrapS);
        uint32_t x1 = gl_wrap_coord_int(ix0 + 1, lv->width, lv->wMask, lv->isPow2, wrapS);
        uint32_t y0 = gl_wrap_coord_int(iy0, lv->height, lv->hMask, lv->isPow2, wrapT);
        uint32_t y1 = gl_wrap_coord_int(iy0 + 1, lv->height, lv->hMask, lv->isPow2, wrapT);
        uint32_t fx = ((uint32_t)u16 >> 8) & 0xFFu;
        uint32_t fy = ((uint32_t)v16 >> 8) & 0xFFu;
        uint32_t w11 = (fx * fy) >> 8;
        uint32_t w10 = fx - w11;
        uint32_t w01 = fy - w11;
        uint32_t w00 = 256u - fx - w01;
        uint32_t r0 = lv->isPow2 ? (y0 << lv->wShift) : (y0 * lv->width);
        uint32_t r1 = lv->isPow2 ? (y1 << lv->wShift) : (y1 * lv->width);
        uint32_t c00 = texPx[r0 + x0];
        uint32_t c10 = texPx[r0 + x1];
        uint32_t c01 = texPx[r1 + x0];
        uint32_t c11 = texPx[r1 + x1];
        uint32_t rb = (c00 & 0x00FF00FFu) * w00 + (c10 & 0x00FF00FFu) * w10 +
                      (c01 & 0x00FF00FFu) * w01 + (c11 & 0x00FF00FFu) * w11;
        uint32_t ag = ((c00 >> 8) & 0x00FF00FFu) * w00 + ((c10 >> 8) & 0x00FF00FFu) * w10 +
                      ((c01 >> 8) & 0x00FF00FFu) * w01 + ((c11 >> 8) & 0x00FF00FFu) * w11;
        return ((rb >> 8) & 0x00FF00FFu) | (ag & 0xFF00FF00u);
    }
}

typedef struct _IGFXGL_EDGE_STEP {
    int     mode; /* 1 = left (a > 0), -1 = right (a < 0), 0 = horiz */
    int     tl;
    int     use64;
    int32_t x16;
    int32_t dx16;
    int64_t x64;
    int64_t dx64;
    float   b;
    float   vy;
} IGFXGL_EDGE_STEP;

static __attribute__((noinline)) void gl_edge_init_slow(
    IGFXGL_EDGE_STEP *e,
    float a, float b, float vx, float vy, int tl,
    int triMinY, int minY, int triMaxY)
{
    e->tl = tl;
    e->b = b;
    e->vy = vy;
    e->x16 = 0;
    e->dx16 = 0;
    e->x64 = 0;
    e->dx64 = 0;
    if (a > 1e-6f || a < -1e-6f) {
        float slope = -b / a;
        float xAt = (vx - 0.5f) + slope * ((float)triMinY + 0.5f - vy);
        float xEnd = xAt + slope * (float)(triMaxY - triMinY + 1);
        e->mode = (a > 0.0f) ? 1 : -1;
        if (gl_fabsf(slope) < 8192.0f && gl_fabsf(xAt) < 16000.0f && gl_fabsf(xEnd) < 28000.0f) {
            e->use64 = 0;
            e->dx16 = gl_ftoi_round(slope * 65536.0f);
            e->x16 = (int32_t)((int64_t)gl_ftoi_round(xAt * 65536.0f) + (int64_t)(minY - triMinY) * (int64_t)e->dx16);
        } else {
            double ds = -(double)b / (double)a;
            double dxAt = ((double)vx - 0.5) + ds * ((double)triMinY + 0.5 - (double)vy);
            e->use64 = 1;
            e->dx64 = gl_dtoi64_round(ds * 65536.0);
            e->x64 = gl_dtoi64_round(dxAt * 65536.0) + (int64_t)(minY - triMinY) * e->dx64;
        }
    } else {
        e->mode = 0;
        e->use64 = 0;
    }
}

static __inline __attribute__((always_inline)) void gl_edge_init(
    IGFXGL_EDGE_STEP *e,
    float a, float b, float vx, float vy, int tl,
    int triMinY, int minY, int triMaxY)
{
    gl_edge_init_slow(e, a, b, vx, vy, tl, triMinY, minY, triMaxY);
}

static __inline __attribute__((always_inline)) void gl_edge_init_inv(
    IGFXGL_EDGE_STEP *e,
    float a, float invA, float b, float vx, float vy, int tl,
    int triMinY, int minY, int triMaxY)
{
    float slope = -b * invA;
    float xAt = (vx - 0.5f) + slope * ((float)triMinY + 0.5f - vy);
    float xEnd = xAt + slope * (float)(triMaxY - triMinY + 1);
    if (gl_fabsf(slope) < 8192.0f && gl_fabsf(xAt) < 16000.0f && gl_fabsf(xEnd) < 28000.0f) {
        e->mode = (a > 0.0f) ? 1 : -1;
        e->tl = tl;
        e->use64 = 0;
        e->dx16 = gl_ftoi_round(slope * 65536.0f);
        e->x16 = (int32_t)((int64_t)gl_ftoi_round(xAt * 65536.0f) + (int64_t)(minY - triMinY) * (int64_t)e->dx16);
        e->x64 = 0;
        e->dx64 = 0;
        e->b = b;
        e->vy = vy;
    } else {
        gl_edge_init_slow(e, a, b, vx, vy, tl, triMinY, minY, triMaxY);
    }
}

static __inline void gl_edge_clip_step(IGFXGL_EDGE_STEP *e, float py, int *xStart, int *xEnd) {
    if (e->mode == 1) {
        int nx;
        if (!e->use64) {
            nx = e->tl ? ((e->x16 + 65535) >> 16) : ((e->x16 >> 16) + 1);
            e->x16 += e->dx16;
        } else {
            nx = e->tl ? (int)((e->x64 + 65535) >> 16) : (int)((e->x64 >> 16) + 1);
            e->x64 += e->dx64;
        }
        if (nx > *xStart) *xStart = nx;
    } else if (e->mode == -1) {
        int nx;
        if (!e->use64) {
            nx = e->tl ? ((e->x16 >> 16) + 1) : ((e->x16 + 65535) >> 16);
            e->x16 += e->dx16;
        } else {
            nx = e->tl ? (int)((e->x64 >> 16) + 1) : (int)((e->x64 + 65535) >> 16);
            e->x64 += e->dx64;
        }
        if (nx < *xEnd) *xEnd = nx;
    } else {
        float ev = e->b * (py - e->vy);
        if (ev < 0.0f || (ev == 0.0f && !e->tl)) {
            *xEnd = *xStart;
        }
    }
}

static __inline uint64_t gl_udiv64_32(uint64_t num, uint32_t den) {
    uint64_t rem = 0u, q = 0u;
    int i;
    if (den == 0u) return 0u;
    if (num <= 0xFFFFFFFFu) {
        return (uint64_t)((uint32_t)num / den);
    }
    for (i = 63; i >= 0; i--) {
        rem = (rem << 1) | ((num >> i) & 1u);
        if (rem >= (uint64_t)den) {
            rem -= (uint64_t)den;
            q |= (1ull << i);
        }
    }
    return q;
}

static __inline int64_t gl_div_trunc_i64(int64_t a, int64_t b) {
    int neg = 0;
    uint64_t ua, ub, q;
    if (b <= 0) return 0;
    if (a < 0) {
        neg = 1;
        ua = (uint64_t)(-(a + 1)) + 1u;
    } else {
        ua = (uint64_t)a;
    }
    ub = (uint64_t)b;
    q = gl_udiv64_32(ua, (uint32_t)ub);
    return neg ? -(int64_t)q : (int64_t)q;
}

static __inline int64_t gl_div_ceil_i64(int64_t a, int64_t b) {
    if (a >= 0) return gl_div_trunc_i64(a + b - 1, b);
    return gl_div_trunc_i64(a, b);
}

static __inline int64_t gl_div_floor_i64(int64_t a, int64_t b) {
    if (a >= 0) return gl_div_trunc_i64(a, b);
    return gl_div_trunc_i64(a - b + 1, b);
}

#define g_invSteps igfxgl_inv_steps

static __inline __attribute__((always_inline)) uint32_t gl_tex_shade_px(
    const IGFXGL_TEX_SPAN *sp,
    int32_t u16, int32_t v16,
    int32_t r16, int32_t g16, int32_t b16, int32_t a16,
    int32_t fg16, int linear, int allowFog)
{
    uint32_t tpx = linear
        ? gl_sample_bilerp_pow2(sp->texPx, u16, v16, sp->wMask, sp->hMask, sp->wShift)
        : sp->texPx[((((uint32_t)(v16 >> 16)) & sp->hMask) << sp->wShift) |
                    (((uint32_t)(u16 >> 16)) & sp->wMask)];
    if (sp->colMode == 1u) {
        tpx = gl_modulate_rgba8_bgra(tpx, sp->fR, sp->fG, sp->fB, sp->fA);
    } else if (sp->colMode == 2u) {
        tpx = gl_modulate_rgba8_bgra(tpx,
                                     (uint32_t)(r16 >> 16), (uint32_t)(g16 >> 16),
                                     (uint32_t)(b16 >> 16), (uint32_t)(a16 >> 16));
    }
    if (allowFog && sp->hasFog) {
        tpx = gl_apply_fog_swar(tpx, sp->fogRB, sp->fogG, gl_clamp_c8(fg16));
    }
    return tpx;
}

#define GL_DEFINE_TEX_SPAN_FN(FN_NAME, ALLOW_FOG, PIX_WRITE_OP) \
static __attribute__((noinline)) void FN_NAME(const IGFXGL_TEX_SPAN *sp) { \
    uint32_t *cDst = sp->cDst; \
    uint32_t *zDst = sp->zDst; \
    int n = sp->len, k; \
    int32_t z6 = sp->z6, dz6 = sp->dz6; \
    int32_t u16 = sp->u16, v16 = sp->v16, du16 = sp->du16, dv16 = sp->dv16; \
    int32_t r16 = sp->r16, g16 = sp->g16, b16 = sp->b16, a16 = sp->a16; \
    int32_t dr16 = sp->dr16, dg16 = sp->dg16, db16 = sp->db16, da16 = sp->da16; \
    int32_t fg16 = sp->fg16, dfg16 = sp->dfg16; \
    int isModG = (sp->colMode == 2u); \
    int useFog = (ALLOW_FOG) && sp->hasFog; \
    if (sp->zMode == 2u) { \
        if (sp->linear) { \
            if (sp->isLess) { \
                for (k = 0; k < n; k++) { \
                    uint32_t zu = (uint32_t)(z6 >> 6); \
                    if (zu < zDst[k]) { \
                        uint32_t _t = gl_tex_shade_px(sp, u16, v16, r16, g16, b16, a16, fg16, 1, (ALLOW_FOG)); \
                        zDst[k] = zu; \
                        cDst[k] = (PIX_WRITE_OP(_t, cDst[k])); \
                    } \
                    z6 += dz6; u16 += du16; v16 += dv16; \
                    if (isModG) { r16 += dr16; g16 += dg16; b16 += db16; a16 += da16; } \
                    if (useFog) fg16 += dfg16; \
                } \
            } else { \
                for (k = 0; k < n; k++) { \
                    uint32_t zu = (uint32_t)(z6 >> 6); \
                    if (zu <= zDst[k]) { \
                        uint32_t _t = gl_tex_shade_px(sp, u16, v16, r16, g16, b16, a16, fg16, 1, (ALLOW_FOG)); \
                        zDst[k] = zu; \
                        cDst[k] = (PIX_WRITE_OP(_t, cDst[k])); \
                    } \
                    z6 += dz6; u16 += du16; v16 += dv16; \
                    if (isModG) { r16 += dr16; g16 += dg16; b16 += db16; a16 += da16; } \
                    if (useFog) fg16 += dfg16; \
                } \
            } \
        } else { \
            if (sp->isLess) { \
                for (k = 0; k < n; k++) { \
                    uint32_t zu = (uint32_t)(z6 >> 6); \
                    if (zu < zDst[k]) { \
                        uint32_t _t = gl_tex_shade_px(sp, u16, v16, r16, g16, b16, a16, fg16, 0, (ALLOW_FOG)); \
                        zDst[k] = zu; \
                        cDst[k] = (PIX_WRITE_OP(_t, cDst[k])); \
                    } \
                    z6 += dz6; u16 += du16; v16 += dv16; \
                    if (isModG) { r16 += dr16; g16 += dg16; b16 += db16; a16 += da16; } \
                    if (useFog) fg16 += dfg16; \
                } \
            } else { \
                for (k = 0; k < n; k++) { \
                    uint32_t zu = (uint32_t)(z6 >> 6); \
                    if (zu <= zDst[k]) { \
                        uint32_t _t = gl_tex_shade_px(sp, u16, v16, r16, g16, b16, a16, fg16, 0, (ALLOW_FOG)); \
                        zDst[k] = zu; \
                        cDst[k] = (PIX_WRITE_OP(_t, cDst[k])); \
                    } \
                    z6 += dz6; u16 += du16; v16 += dv16; \
                    if (isModG) { r16 += dr16; g16 += dg16; b16 += db16; a16 += da16; } \
                    if (useFog) fg16 += dfg16; \
                } \
            } \
        } \
    } else if (sp->zMode == 1u) { \
        int isLess = sp->isLess; \
        if (sp->linear) { \
            for (k = 0; k < n; k++) { \
                uint32_t zu = (uint32_t)(z6 >> 6); \
                if (isLess ? (zu < zDst[k]) : (zu <= zDst[k])) { \
                    uint32_t _t = gl_tex_shade_px(sp, u16, v16, r16, g16, b16, a16, fg16, 1, (ALLOW_FOG)); \
                    cDst[k] = (PIX_WRITE_OP(_t, cDst[k])); \
                } \
                z6 += dz6; u16 += du16; v16 += dv16; \
                if (isModG) { r16 += dr16; g16 += dg16; b16 += db16; a16 += da16; } \
                if (useFog) fg16 += dfg16; \
            } \
        } else { \
            for (k = 0; k < n; k++) { \
                uint32_t zu = (uint32_t)(z6 >> 6); \
                if (isLess ? (zu < zDst[k]) : (zu <= zDst[k])) { \
                    uint32_t _t = gl_tex_shade_px(sp, u16, v16, r16, g16, b16, a16, fg16, 0, (ALLOW_FOG)); \
                    cDst[k] = (PIX_WRITE_OP(_t, cDst[k])); \
                } \
                z6 += dz6; u16 += du16; v16 += dv16; \
                if (isModG) { r16 += dr16; g16 += dg16; b16 += db16; a16 += da16; } \
                if (useFog) fg16 += dfg16; \
            } \
        } \
    } else { \
        if (sp->linear) { \
            for (k = 0; k < n; k++) { \
                uint32_t _t = gl_tex_shade_px(sp, u16, v16, r16, g16, b16, a16, fg16, 1, (ALLOW_FOG)); \
                cDst[k] = (PIX_WRITE_OP(_t, cDst[k])); \
                u16 += du16; v16 += dv16; \
                if (isModG) { r16 += dr16; g16 += dg16; b16 += db16; a16 += da16; } \
                if (useFog) fg16 += dfg16; \
            } \
        } else { \
            for (k = 0; k < n; k++) { \
                uint32_t _t = gl_tex_shade_px(sp, u16, v16, r16, g16, b16, a16, fg16, 0, (ALLOW_FOG)); \
                cDst[k] = (PIX_WRITE_OP(_t, cDst[k])); \
                u16 += du16; v16 += dv16; \
                if (isModG) { r16 += dr16; g16 += dg16; b16 += db16; a16 += da16; } \
                if (useFog) fg16 += dfg16; \
            } \
        } \
    } \
}

#define GL_PX_OP_OPAQUE(SRC, DST) ((void)(DST), (SRC))
GL_DEFINE_TEX_SPAN_FN(gl_span_tex_opaque, 1, GL_PX_OP_OPAQUE)
GL_DEFINE_TEX_SPAN_FN(gl_span_tex_blend7, 1, gl_blend_one_src_alpha_bgra)
GL_DEFINE_TEX_SPAN_FN(gl_span_tex_blend1, 1, gl_blend_src_alpha_bgra)
#undef GL_PX_OP_OPAQUE
#undef GL_DEFINE_TEX_SPAN_FN

static __attribute__((noinline)) void gl_raster_tri_general_span(
    const IGFXGL_PRIM_STATE *st,
    IGFXGL_FB *fb,
    int32_t rowIdx,
    int spanLen,
    const uint32_t *zRow,
    float zStart, float ddx_z,
    int zSafe, int32_t z6, int32_t dz6,
    int isFlat, uint32_t flatPx,
    int32_t r16, int32_t g16, int32_t b16, int32_t a16,
    int32_t dr16, int32_t dg16, int32_t db16, int32_t da16,
    int triHasFog, float fg, float ddx_f, int32_t dfg16,
    float iw, float ddx_iw,
    float s0, float t0, float ddx_s0, float ddx_t0, float ddy_t0,
    float s1, float t1, float ddx_s1, float ddx_t1, float ddy_t1)
{
    const uint32_t flags = st->flags;
    const uint32_t texMask = flags & (IGFXGL_PF_TEX0 | IGFXGL_PF_TEX1);
    const uint32_t dTest = flags & IGFXGL_PF_DEPTH_TEST;
    const uint32_t noAlphaStencil = !(flags & (IGFXGL_PF_ALPHA_TEST | IGFXGL_PF_STENCIL_TEST)) &&
                                    (flags & IGFXGL_PF_COLOR_MASK_ALL) && (fb->color != NULL);
    int earlyZ = noAlphaStencil && dTest && (zRow != NULL);
    int32_t fg16 = triHasFog ? (gl_ftoi_round(fg * 16711680.0f) + 32768) : 0x00FF8000;
    float rho0 = 1.0f, rho1 = 1.0f;
    (void)ddx_f;

    if ((flags & IGFXGL_PF_TEX0) && st->tex[0]) {
        const IGFXGL_TEX_OBJ *t0obj = st->tex[0];
        if (t0obj->maxLevel > 0u || t0obj->minFilter != t0obj->magFilter) {
            float w0 = (iw > 1e-6f) ? (1.0f / iw) : 1.0f;
            float dsx = ddx_s0 * w0 * (float)t0obj->levels[0].width;
            float dty = ddy_t0 * w0 * (float)t0obj->levels[0].height;
            rho0 = gl_maxf(gl_fabsf(dsx), gl_fabsf(dty));
        }
    }
    if ((flags & IGFXGL_PF_TEX1) && st->tex[1]) {
        const IGFXGL_TEX_OBJ *t1obj = st->tex[1];
        if (t1obj->maxLevel > 0u || t1obj->minFilter != t1obj->magFilter) {
            float w0 = (iw > 1e-6f) ? (1.0f / iw) : 1.0f;
            float dsx = ddx_s1 * w0 * (float)t1obj->levels[0].width;
            float dty = ddy_t1 * w0 * (float)t1obj->levels[0].height;
            rho1 = gl_maxf(gl_fabsf(dsx), gl_fabsf(dty));
        }
    }

    if (isFlat) {
        r16 = (int32_t)(((flatPx >> 16) & 0xFFu) << 16);
        g16 = (int32_t)(((flatPx >>  8) & 0xFFu) << 16);
        b16 = (int32_t)(( flatPx        & 0xFFu) << 16);
        a16 = (int32_t)(((flatPx >> 24) & 0xFFu) << 16);
    }
    if (texMask != 0u) {
        int rem = spanLen;
        int cx = 0;
        while (rem > 0) {
            int blk = (rem > 16) ? 16 : rem;
            float wA = (gl_fabsf(iw) > 1e-9f) ? (1.0f / iw) : 1.0f;
            float iwB = iw + ddx_iw * (float)blk;
            float wB = (gl_fabsf(iwB) > 1e-9f) ? (1.0f / iwB) : 1.0f;
            float invBlk = 1.0f / (float)blk;
            float u0A = s0 * wA, v0A = t0 * wA;
            float du0 = ((s0 + ddx_s0 * (float)blk) * wB - u0A) * invBlk;
            float dv0 = ((t0 + ddx_t0 * (float)blk) * wB - v0A) * invBlk;
            float u1A = s1 * wA, v1A = t1 * wA;
            float du1 = ((s1 + ddx_s1 * (float)blk) * wB - u1A) * invBlk;
            float dv1 = ((t1 + ddx_t1 * (float)blk) * wB - v1A) * invBlk;
            int k;
            for (k = 0; k < blk; k++) {
                uint32_t zu = zSafe ? (uint32_t)(z6 >> 6)
                                    : (uint32_t)gl_clampi(gl_ftoi_round(zStart + ddx_z * (float)(cx + k)), 0, 0x00FFFFFF);
                if (earlyZ && !gl_cmp_func(st->depthFunc, zu, zRow[cx + k])) {
                    z6 += dz6;
                    if (!isFlat) { r16 += dr16; g16 += dg16; b16 += db16; a16 += da16; }
                    fg16 += dfg16;
                    u0A += du0; v0A += dv0;
                    u1A += du1; v1A += dv1;
                    continue;
                }
                {
                    uint32_t ir = gl_clamp_c8(r16), ig = gl_clamp_c8(g16);
                    uint32_t ib = gl_clamp_c8(b16), ia = gl_clamp_c8(a16);
                    if (flags & IGFXGL_PF_TEX0) {
                        gl_apply_texenv(st->texEnvMode[0],
                                        gl_sample_tex(st->tex[0], u0A, v0A, rho0),
                                        &ir, &ig, &ib, &ia);
                    }
                    if (flags & IGFXGL_PF_TEX1) {
                        gl_apply_texenv(st->texEnvMode[1],
                                        gl_sample_tex(st->tex[1], u1A, v1A, rho1),
                                        &ir, &ig, &ib, &ia);
                    }
                    if (flags & IGFXGL_PF_FOG) {
                        uint32_t fgi = gl_clamp_c8(fg16);
                        uint32_t ifg = 255u - fgi;
                        ir = gl_div255(ir * fgi + ((st->fogColor >> 16) & 0xFFu) * ifg);
                        ig = gl_div255(ig * fgi + ((st->fogColor >>  8) & 0xFFu) * ifg);
                        ib = gl_div255(ib * fgi + ( st->fogColor        & 0xFFu) * ifg);
                    }
                    gl_write_pixel(fb, st, rowIdx + cx + k, zu, ir, ig, ib, ia);
                }
                z6 += dz6;
                if (!isFlat) { r16 += dr16; g16 += dg16; b16 += db16; a16 += da16; }
                fg16 += dfg16;
                u0A += du0; v0A += dv0;
                u1A += du1; v1A += dv1;
            }
            iw = iwB;
            s0 += ddx_s0 * (float)blk; t0 += ddx_t0 * (float)blk;
            s1 += ddx_s1 * (float)blk; t1 += ddx_t1 * (float)blk;
            cx += blk;
            rem -= blk;
        }
    } else {
        int x;
        for (x = 0; x < spanLen; x++) {
            uint32_t ir = gl_clamp_c8(r16), ig = gl_clamp_c8(g16);
            uint32_t ib = gl_clamp_c8(b16), ia = gl_clamp_c8(a16);
            if (flags & IGFXGL_PF_FOG) {
                uint32_t fgi = gl_clamp_c8(fg16);
                uint32_t ifg = 255u - fgi;
                ir = gl_div255(ir * fgi + ((st->fogColor >> 16) & 0xFFu) * ifg);
                ig = gl_div255(ig * fgi + ((st->fogColor >>  8) & 0xFFu) * ifg);
                ib = gl_div255(ib * fgi + ( st->fogColor        & 0xFFu) * ifg);
            }
            {
                uint32_t zu = zSafe ? (uint32_t)(z6 >> 6)
                                    : (uint32_t)gl_clampi(gl_ftoi_round(zStart + ddx_z * (float)x), 0, 0x00FFFFFF);
                gl_write_pixel(fb, st, rowIdx + x, zu, ir, ig, ib, ia);
            }
            z6 += dz6;
            if (!isFlat) { r16 += dr16; g16 += dg16; b16 += db16; a16 += da16; }
            fg16 += dfg16;
        }
    }
}

typedef struct _IGFXGL_TRI_BAND_CTX {
    const IGFXGL_SCR_VERT   *v0, *v1, *v2;
    const IGFXGL_PRIM_STATE *st;
    IGFXGL_FB               *fb;
    IGFXGL_EDGE_STEP         ed01, ed12, ed20;
    float    invDenom;
    float    ddx_z, ddy_z, zBias;
    float    ddx_r, ddy_r, ddx_g, ddy_g, ddx_b, ddy_b, ddx_a, ddy_a;
    float    ddx_f, ddy_f;
    int      minX, maxX, minY, maxY;
    int32_t  dz6, dr16, dg16, db16, da16, dfg16;
    uint32_t vc0, vc1, vc2, flatPx;
    uint32_t isFlat, isOpaque, triHasFog;
    uint32_t fConst;
    uint8_t  triFogMode;
    uint8_t  pad[3];
    IGFXGL_STRIP_STATS *stats;
} IGFXGL_TRI_BAND_CTX;

static __attribute__((noinline)) void gl_raster_tri_fallback_band(
    IGFXGL_TRI_BAND_CTX *ctx);

static __attribute__((noinline)) void gl_raster_tri_call_fallback(
    const IGFXGL_SCR_VERT *v0, const IGFXGL_SCR_VERT *v1, const IGFXGL_SCR_VERT *v2,
    const IGFXGL_PRIM_STATE *st, IGFXGL_FB *fb,
    const IGFXGL_EDGE_STEP *ed01, const IGFXGL_EDGE_STEP *ed12, const IGFXGL_EDGE_STEP *ed20,
    float invDenom,
    float ddx_z, float ddy_z, float zBias,
    float ddx_r, float ddy_r, float ddx_g, float ddy_g,
    float ddx_b, float ddy_b, float ddx_a, float ddy_a,
    float ddx_f, float ddy_f,
    int minX, int maxX, int minY, int maxY,
    int32_t dz6, int32_t dr16, int32_t dg16, int32_t db16, int32_t da16, int32_t dfg16,
    uint32_t vc0, uint32_t vc1, uint32_t vc2, uint32_t flatPx,
    uint32_t isFlat, uint32_t isOpaque, uint32_t triHasFog,
    uint32_t fConst, uint8_t triFogMode,
    IGFXGL_STRIP_STATS *stats)
{
    IGFXGL_TRI_BAND_CTX ctx;
    ctx.v0 = v0; ctx.v1 = v1; ctx.v2 = v2;
    ctx.st = st; ctx.fb = fb;
    ctx.ed01 = *ed01; ctx.ed12 = *ed12; ctx.ed20 = *ed20;
    ctx.invDenom = invDenom;
    ctx.ddx_z = ddx_z; ctx.ddy_z = ddy_z; ctx.zBias = zBias;
    ctx.ddx_r = ddx_r; ctx.ddy_r = ddy_r;
    ctx.ddx_g = ddx_g; ctx.ddy_g = ddy_g;
    ctx.ddx_b = ddx_b; ctx.ddy_b = ddy_b;
    ctx.ddx_a = ddx_a; ctx.ddy_a = ddy_a;
    ctx.ddx_f = ddx_f; ctx.ddy_f = ddy_f;
    ctx.minX = minX; ctx.maxX = maxX; ctx.minY = minY; ctx.maxY = maxY;
    ctx.dz6 = dz6;
    ctx.dr16 = dr16; ctx.dg16 = dg16; ctx.db16 = db16; ctx.da16 = da16;
    ctx.dfg16 = dfg16;
    ctx.vc0 = vc0; ctx.vc1 = vc1; ctx.vc2 = vc2; ctx.flatPx = flatPx;
    ctx.isFlat = isFlat; ctx.isOpaque = isOpaque; ctx.triHasFog = triHasFog;
    ctx.fConst = fConst; ctx.triFogMode = triFogMode;
    ctx.pad[0] = ctx.pad[1] = ctx.pad[2] = 0u;
    ctx.stats = stats;
    gl_raster_tri_fallback_band(&ctx);
}

static __inline __attribute__((always_inline)) void gl_mmx_fill_comb(
    int isReplace, uint32_t isFlat, uint8_t triFogMode, uint32_t fConst,
    uint32_t fR, uint32_t fG, uint32_t fB, uint32_t fA,
    uint32_t fogRB, uint32_t fogG,
    uint16_t outMul[4], uint16_t outAdd[4])
{
    uint32_t wF = (triFogMode == 1u) ? (fConst + (fConst >> 7)) : 256u;
    uint32_t wI = 256u - wF;
    uint32_t addB = (fogRB & 0xFFu) * wI + 128u;
    uint32_t addG = fogG * wI + 128u;
    uint32_t addR = ((fogRB >> 16) & 0xFFu) * wI + 128u;
    if (!isReplace && isFlat) {
        uint32_t wB = fB + (fB >> 7);
        uint32_t wG = fG + (fG >> 7);
        uint32_t wR = fR + (fR >> 7);
        uint32_t wA = fA + (fA >> 7);
        outMul[0] = (uint16_t)((wB * wF + 128u) >> 8);
        outMul[1] = (uint16_t)((wG * wF + 128u) >> 8);
        outMul[2] = (uint16_t)((wR * wF + 128u) >> 8);
        outMul[3] = (uint16_t)wA;
    } else {
        outMul[0] = (uint16_t)wF;
        outMul[1] = (uint16_t)wF;
        outMul[2] = (uint16_t)wF;
        outMul[3] = 256u;
    }
    outAdd[0] = (uint16_t)addB;
    outAdd[1] = (uint16_t)addG;
    outAdd[2] = (uint16_t)addR;
    outAdd[3] = 128u;
}

static __inline __attribute__((always_inline)) uint8_t gl_mmx_eff_blend(
    int blendMode, const IGFXGL_TEX_OBJ *tex0,
    uint8_t colMode, int isReplace, uint32_t isFlat,
    uint32_t fA, uint32_t vc0, uint32_t vc1, uint32_t vc2,
    uint8_t *outConstAlpha)
{
    *outConstAlpha = 0u;
    if (blendMode == 7 && tex0->isOpaqueAlpha) {
        int unifA = (colMode <= 1u) ||
                    (((vc0 >> 24) == (vc1 >> 24)) && ((vc0 >> 24) == (vc2 >> 24)));
        if (unifA) {
            uint32_t ca = isReplace ? 255u : (isFlat ? fA : (vc0 >> 24));
            if (ca == 0u) return 0u;
            if (ca == 255u) return 8u;
            *outConstAlpha = (uint8_t)ca;
            return 9u;
        }
    }
    return (uint8_t)blendMode;
}

static __attribute__((noinline)) uint32_t gl_tri_edge_step_slow(
    IGFXGL_EDGE_STEP ed01, IGFXGL_EDGE_STEP ed12, IGFXGL_EDGE_STEP ed20,
    int yStart, int nRows, int minX, int maxX,
    int16_t *xL, int16_t *xR, int *outFirst, int *outLast)
{
    uint32_t sum = 0u;
    int first = -1, last = -1, r;
    for (r = 0; r < nRows; r++) {
        float py = (float)(yStart + r) + 0.5f;
        int xStart = minX, xEnd = maxX;
        gl_edge_clip_step(&ed01, py, &xStart, &xEnd);
        gl_edge_clip_step(&ed12, py, &xStart, &xEnd);
        gl_edge_clip_step(&ed20, py, &xStart, &xEnd);
        if (xStart < xEnd) {
            if (first < 0) first = r;
            last = r;
            xL[r] = (int16_t)xStart;
            xR[r] = (int16_t)xEnd;
            sum += (uint32_t)(xEnd - xStart);
        } else {
            xL[r] = 0;
            xR[r] = 0;
        }
    }
    if (outFirst) *outFirst = first;
    if (outLast) *outLast = last;
    return sum;
}

static __attribute__((noinline)) void gl_tri_gouraud_grads_slow(
    const IGFXGL_SCR_VERT *v0, const IGFXGL_SCR_VERT *v1, const IGFXGL_SCR_VERT *v2,
    uint32_t vc0, uint32_t vc1, uint32_t vc2, float invDenom,
    float *outDxR, float *outDyR, float *outDxG, float *outDyG,
    float *outDxB, float *outDyB, float *outDxA, float *outDyA,
    int32_t *outDr16, int32_t *outDg16, int32_t *outDb16, int32_t *outDa16)
{
    float e1y = v2->sy - v0->sy, e2y = v1->sy - v0->sy;
    float e1x = v1->sx - v0->sx, e2x = v2->sx - v0->sx;
    float r0 = (float)((vc0 >> 16) & 0xFFu), g0 = (float)((vc0 >> 8) & 0xFFu);
    float b0 = (float)( vc0        & 0xFFu), a0 = (float)((vc0 >> 24) & 0xFFu);
    float e1, e2, dx, dy;
    e1 = (float)((vc1 >> 16) & 0xFFu) - r0; e2 = (float)((vc2 >> 16) & 0xFFu) - r0;
    dx = (e1 * e1y - e2 * e2y) * invDenom; dy = (e2 * e1x - e1 * e2x) * invDenom;
    *outDxR = dx; *outDyR = dy; *outDr16 = gl_ftoi_round(dx * 65536.0f);
    e1 = (float)((vc1 >>  8) & 0xFFu) - g0; e2 = (float)((vc2 >>  8) & 0xFFu) - g0;
    dx = (e1 * e1y - e2 * e2y) * invDenom; dy = (e2 * e1x - e1 * e2x) * invDenom;
    *outDxG = dx; *outDyG = dy; *outDg16 = gl_ftoi_round(dx * 65536.0f);
    e1 = (float)( vc1        & 0xFFu) - b0; e2 = (float)( vc2        & 0xFFu) - b0;
    dx = (e1 * e1y - e2 * e2y) * invDenom; dy = (e2 * e1x - e1 * e2x) * invDenom;
    *outDxB = dx; *outDyB = dy; *outDb16 = gl_ftoi_round(dx * 65536.0f);
    e1 = (float)((vc1 >> 24) & 0xFFu) - a0; e2 = (float)((vc2 >> 24) & 0xFFu) - a0;
    dx = (e1 * e1y - e2 * e2y) * invDenom; dy = (e2 * e1x - e1 * e2x) * invDenom;
    *outDxA = dx; *outDyA = dy; *outDa16 = gl_ftoi_round(dx * 65536.0f);
}

static __attribute__((noinline)) int gl_tri_gouraud_init_slow(
    IGFXGL_MMX_TRI *tri, uint32_t vc0,
    float dxA, float dyA, int32_t dyStart,
    float ddx_r, float ddy_r, float ddx_g, float ddy_g,
    float ddx_b, float ddy_b, float ddx_a, float ddy_a,
    int32_t dr16, int32_t dg16, int32_t db16, int32_t da16)
{
    float rA = (float)((vc0 >> 16) & 0xFFu) + ddx_r * dxA + ddy_r * dyA;
    float gA = (float)((vc0 >>  8) & 0xFFu) + ddx_g * dxA + ddy_g * dyA;
    float bA = (float)( vc0        & 0xFFu) + ddx_b * dxA + ddy_b * dyA;
    float aA = (float)((vc0 >> 24) & 0xFFu) + ddx_a * dxA + ddy_a * dyA;
    if (gl_fabsf(rA) < 16384.0f && gl_fabsf(gA) < 16384.0f &&
        gl_fabsf(bA) < 16384.0f && gl_fabsf(aA) < 16384.0f &&
        gl_fabsf(ddy_r) < 16384.0f && gl_fabsf(ddy_g) < 16384.0f &&
        gl_fabsf(ddy_b) < 16384.0f && gl_fabsf(ddy_a) < 16384.0f) {
        tri->dr16Dx = dr16; tri->dr16Dy = gl_ftoi_round(ddy_r * 65536.0f);
        tri->dg16Dx = dg16; tri->dg16Dy = gl_ftoi_round(ddy_g * 65536.0f);
        tri->db16Dx = db16; tri->db16Dy = gl_ftoi_round(ddy_b * 65536.0f);
        tri->da16Dx = da16; tri->da16Dy = gl_ftoi_round(ddy_a * 65536.0f);
        tri->r16Row = (gl_ftoi_round(rA * 65536.0f) + 32768) + dyStart * tri->dr16Dy;
        tri->g16Row = (gl_ftoi_round(gA * 65536.0f) + 32768) + dyStart * tri->dg16Dy;
        tri->b16Row = (gl_ftoi_round(bA * 65536.0f) + 32768) + dyStart * tri->db16Dy;
        tri->a16Row = (gl_ftoi_round(aA * 65536.0f) + 32768) + dyStart * tri->da16Dy;
        return 1;
    }
    return 0;
}

static __attribute__((noinline)) uint32_t gl_tri_affine_multi_slow(
    IGFXGL_MMX_TRI *cfg, IGFXGL_FB *fb,
    IGFXGL_EDGE_STEP ed01, IGFXGL_EDGE_STEP ed12, IGFXGL_EDGE_STEP ed20,
    int minX, int maxX, int minY, int maxY,
    uint8_t colMode, uint8_t triFogMode,
    IGFXGL_STRIP_STATS *stats)
{
    int y;
    uint32_t triPxSum = 0u;
    int fastEdge = (!ed01.use64 && !ed12.use64 && !ed20.use64 &&
                    ed01.mode != 0 && ed12.mode != 0 && ed20.mode != 0);
    int32_t lx0 = 0, ldx0 = 0, lx1 = 0, ldx1 = 0;
    int32_t rx0 = 0, rdx0 = 0, rx1 = 0, rdx1 = 0;
    int nL = 0, nR = 0;
    if (fastEdge) {
        const IGFXGL_EDGE_STEP *eds[3];
        int ei;
        eds[0] = &ed01; eds[1] = &ed12; eds[2] = &ed20;
        for (ei = 0; ei < 3; ei++) {
            if (eds[ei]->mode == 1) {
                int32_t bx = eds[ei]->x16 + (eds[ei]->tl ? 65535 : 65536);
                if (nL == 0) { lx0 = bx; ldx0 = eds[ei]->dx16; }
                else         { lx1 = bx; ldx1 = eds[ei]->dx16; }
                nL++;
            } else {
                int32_t bx = eds[ei]->x16 + (eds[ei]->tl ? 65536 : 65535);
                if (nR == 0) { rx0 = bx; rdx0 = eds[ei]->dx16; }
                else         { rx1 = bx; rdx1 = eds[ei]->dx16; }
                nR++;
            }
        }
    }
    for (y = minY; y < maxY; ) {
        int32_t nRows = maxY - y;
        int32_t r;
        uint32_t chunkPx = 0u;
        if (nRows > IGFXGL_MMX_TRI_MAX_ROWS) nRows = IGFXGL_MMX_TRI_MAX_ROWS;
        cfg->cBase = fb->color + y * fb->width;
        cfg->zBase = fb->depth + y * fb->width;
        cfg->nRows = nRows;
        if (fastEdge && nL == 2) {
            for (r = 0; r < nRows; r++) {
                int32_t xl = (lx0 > lx1) ? lx0 : lx1;
                int xStart = xl >> 16;
                int xEnd = rx0 >> 16;
                if (xStart < minX) xStart = minX;
                if (xEnd > maxX) xEnd = maxX;
                lx0 += ldx0; lx1 += ldx1; rx0 += rdx0;
                if (xStart < xEnd) {
                    cfg->xL[r] = (int16_t)xStart;
                    cfg->xR[r] = (int16_t)xEnd;
                    chunkPx += (uint32_t)(xEnd - xStart);
                } else {
                    cfg->xL[r] = 0;
                    cfg->xR[r] = 0;
                }
            }
        } else if (fastEdge && nR == 2) {
            for (r = 0; r < nRows; r++) {
                int32_t xr = (rx0 < rx1) ? rx0 : rx1;
                int xStart = lx0 >> 16;
                int xEnd = xr >> 16;
                if (xStart < minX) xStart = minX;
                if (xEnd > maxX) xEnd = maxX;
                lx0 += ldx0; rx0 += rdx0; rx1 += rdx1;
                if (xStart < xEnd) {
                    cfg->xL[r] = (int16_t)xStart;
                    cfg->xR[r] = (int16_t)xEnd;
                    chunkPx += (uint32_t)(xEnd - xStart);
                } else {
                    cfg->xL[r] = 0;
                    cfg->xR[r] = 0;
                }
            }
        } else {
            for (r = 0; r < nRows; r++) {
                float py = (float)(y + r) + 0.5f;
                int xStart = minX, xEnd = maxX;
                gl_edge_clip_step(&ed01, py, &xStart, &xEnd);
                gl_edge_clip_step(&ed12, py, &xStart, &xEnd);
                gl_edge_clip_step(&ed20, py, &xStart, &xEnd);
                if (xStart < xEnd) {
                    cfg->xL[r] = (int16_t)xStart;
                    cfg->xR[r] = (int16_t)xEnd;
                    chunkPx += (uint32_t)(xEnd - xStart);
                } else {
                    cfg->xL[r] = 0;
                    cfg->xR[r] = 0;
                }
            }
        }
        if (chunkPx > 0u) {
            uint64_t t0 = (!fb->skipProf && stats) ? gl_rdtsc() : 0u;
            igfxgl_tri_tex_affine_mmx(cfg);
            if (!fb->skipProf && stats) stats->mmxTsc += (gl_rdtsc() - t0);
            triPxSum += chunkPx;
        }
        y += nRows;
        if (y < maxY) {
            cfg->z6Row += nRows * cfg->dz6Dy;
            cfg->u16Row += (uint32_t)nRows * cfg->du16Dy;
            cfg->v16Row += (uint32_t)nRows * cfg->dv16Dy;
            if (colMode == 2u) {
                cfg->r16Row += nRows * cfg->dr16Dy;
                cfg->g16Row += nRows * cfg->dg16Dy;
                cfg->b16Row += nRows * cfg->db16Dy;
                cfg->a16Row += nRows * cfg->da16Dy;
            }
            if (triFogMode == 2u) {
                cfg->fg16Row += nRows * cfg->dfg16Dy;
            }
        }
    }
    return triPxSum;
}

static __attribute__((noinline)) void gl_raster_tri_band(
    const IGFXGL_PRIM *pr,
    const IGFXGL_PRIM_STATE *st,
    IGFXGL_FB *fb,
    int32_t clipL, int32_t clipT, int32_t clipR, int32_t clipB,
    IGFXGL_STRIP_STATS *stats,
    IGFXGL_MMX_TRI *triQ,
    int *triQCount)
{
    const IGFXGL_SCR_VERT *v0 = &pr->v[0];
    const IGFXGL_SCR_VERT *v1 = &pr->v[1];
    const IGFXGL_SCR_VERT *v2 = &pr->v[2];
    const IGFXGL_SCR_VERT *flatV = v2;
    float denom, invDenom;
    float a01, b01, a12, b12, a20, b20;
    float invA01 = 0.0f, invA12 = 0.0f, invA20 = 0.0f;
    int batchInv;
    float ddx_z, ddy_z;
    float ddx_r = 0.0f, ddy_r = 0.0f, ddx_g = 0.0f, ddy_g = 0.0f;
    float ddx_b = 0.0f, ddy_b = 0.0f, ddx_a = 0.0f, ddy_a = 0.0f;
    float ddx_f = 0.0f, ddy_f = 0.0f;
    float zBias = 0.0f;
    int triMinX, triMaxX, triMinY, triMaxY, minX, maxX, minY, maxY;
    int32_t dz6, dr16 = 0, dg16 = 0, db16 = 0, da16 = 0;
    uint32_t flatPx = 0u;
    const uint32_t flags = st->flags;
    uint32_t isFlat = flags & IGFXGL_PF_FLAT;
    const uint32_t texMask = flags & (IGFXGL_PF_TEX0 | IGFXGL_PF_TEX1);
    const uint32_t hasFog = flags & IGFXGL_PF_FOG;
    const uint32_t triHasFog = (hasFog && !(v0->fog >= 1.0f && v1->fog >= 1.0f && v2->fog >= 1.0f)) ? 1u : 0u;
    const uint32_t hasBlend = flags & IGFXGL_PF_BLEND;
    const uint32_t noAlphaStencil = !(flags & (IGFXGL_PF_ALPHA_TEST | IGFXGL_PF_STENCIL_TEST)) &&
                                    (flags & IGFXGL_PF_COLOR_MASK_ALL) && (fb->color != NULL);
    uint32_t isOpaque = noAlphaStencil && !hasBlend && !hasFog;
    const uint32_t dTest = flags & IGFXGL_PF_DEPTH_TEST;
    const uint32_t dWrite = flags & IGFXGL_PF_DEPTH_WRITE;
    const int blendMode = gl_fast_blend_mode(st);
    const int isFastTex0 = (noAlphaStencil && texMask == IGFXGL_PF_TEX0 && st->tex[0] &&
                            blendMode >= 0 &&
                            gl_wrap_supported(st->tex[0]->wrapS) &&
                            gl_wrap_supported(st->tex[0]->wrapT) &&
                            gl_texenv_supported(st->texEnvMode[0]));
    const uint32_t fogRB = st->fogColor & 0x00FF00FFu;
    const uint32_t fogG  = (st->fogColor >> 8) & 0xFFu;
    const uint8_t isLess = (uint8_t)((st->depthFunc == IGFXGL_LESS) ? 1u : 0u);
    const int zFastCmp = (st->depthFunc == IGFXGL_LESS || st->depthFunc == IGFXGL_LEQUAL);
    const int triZMode = (!dTest && !dWrite) ? 0
                       : ((dTest && !dWrite && zFastCmp) ? 1
                       : ((dTest && dWrite && zFastCmp) ? 2 : -1));
    uint32_t fR = 0u, fG = 0u, fB = 0u, fA = 0u;
    uint8_t triFogMode = 0u;
    uint32_t fConst = 255u;
    int32_t dfg16 = 0;
    uint32_t vc0 = v0->color, vc1 = v1->color, vc2 = v2->color, vcFlat = flatV->color;
    IGFXGL_EDGE_STEP ed01, ed12, ed20;
    IGFXGL_MMX_TRI *qTri = NULL;
    uint32_t qPxSum = 0u;
    int qFirst = 0, qLast = -1, qStepped = 0;

    if (stats) stats->triCalls++;

    if (!isFlat && vc0 == vc1 && vc0 == vc2) {
        isFlat = 1u;
    }

    /* Bounding box clipped to active band */
    triMinX = gl_floori(gl_minf(v0->sx, gl_minf(v1->sx, v2->sx)));
    triMaxX = gl_floori(gl_maxf(v0->sx, gl_maxf(v1->sx, v2->sx))) + 1;
    triMinY = gl_floori(gl_minf(v0->sy, gl_minf(v1->sy, v2->sy)));
    triMaxY = gl_floori(gl_maxf(v0->sy, gl_maxf(v1->sy, v2->sy))) + 1;
    minX = triMinX;
    maxX = triMaxX;
    minY = triMinY;
    maxY = triMaxY;
    if (minX < clipL) minX = clipL;
    if (maxX > clipR) maxX = clipR;
    if (minY < clipT) minY = clipT;
    if (maxY > clipB) maxY = clipB;
    if (minX >= maxX || minY >= maxY) return;

    denom = (v1->sx - v0->sx) * (v2->sy - v0->sy) - (v2->sx - v0->sx) * (v1->sy - v0->sy);
    if (gl_fabsf(denom) < 1e-6f) return;

    /* Ensure CCW orientation for edge equations (swap v1, v2 if needed) */
    if (denom < 0.0f) {
        const IGFXGL_SCR_VERT *tmp = v1; v1 = v2; v2 = tmp;
        { uint32_t tcol = vc1; vc1 = vc2; vc2 = tcol; }
        denom = -denom;
    }

    a01 = v0->sy - v1->sy; b01 = v1->sx - v0->sx;
    a12 = v1->sy - v2->sy; b12 = v2->sx - v1->sx;
    a20 = v2->sy - v0->sy; b20 = v0->sx - v2->sx;

    /* Montgomery batch inversion: 1 fdiv replaces 4 fdivs (denom, a01, a12, a20) */
    {
        float aa01 = gl_fabsf(a01), aa12 = gl_fabsf(a12), aa20 = gl_fabsf(a20);
        batchInv = (denom >= 0.01f && denom < 1e7f &&
                    aa01 >= 0.01f && aa01 < 1e4f &&
                    aa12 >= 0.01f && aa12 < 1e4f &&
                    aa20 >= 0.01f && aa20 < 1e4f);
        if (batchInv) {
            float p01 = denom * a01;
            float p23 = a12 * a20;
            float invAll = 1.0f / (p01 * p23);
            float ip01 = invAll * p23;
            float ip23 = invAll * p01;
            invDenom = ip01 * a01;
            invA01   = ip01 * denom;
            invA12   = ip23 * a20;
            invA20   = ip23 * a12;
        } else {
            invDenom = 1.0f / denom;
        }
    }

    /* Edge steppers initialized from unclipped triMinY for bit-exact bands */
    {
        int tl01 = (a01 > 0.0f) || (a01 == 0.0f && b01 > 0.0f);
        int tl12 = (a12 > 0.0f) || (a12 == 0.0f && b12 > 0.0f);
        int tl20 = (a20 > 0.0f) || (a20 == 0.0f && b20 > 0.0f);
        if (batchInv) {
            gl_edge_init_inv(&ed01, a01, invA01, b01, v0->sx, v0->sy, tl01, triMinY, minY, triMaxY);
            gl_edge_init_inv(&ed12, a12, invA12, b12, v1->sx, v1->sy, tl12, triMinY, minY, triMaxY);
            gl_edge_init_inv(&ed20, a20, invA20, b20, v2->sx, v2->sy, tl20, triMinY, minY, triMaxY);
        } else {
            gl_edge_init(&ed01, a01, b01, v0->sx, v0->sy, tl01, triMinY, minY, triMaxY);
            gl_edge_init(&ed12, a12, b12, v1->sx, v1->sy, tl12, triMinY, minY, triMaxY);
            gl_edge_init(&ed20, a20, b20, v2->sx, v2->sy, tl20, triMinY, minY, triMaxY);
        }
    }

    /* Early edge-step & zero-pixel reject BEFORE gradient/mip/UV setup!
     * Preserves ed01/ed12/ed20 unmodified in case triangle later falls back. */
    if (fb->useMmx && isFastTex0 && triZMode == 2 && fb->depth != NULL &&
        (blendMode == 0 || blendMode == 6 || blendMode == 7 || blendMode == 1) &&
        triMinX >= -4096 && triMaxX <= 8192 && triMinY >= -4096 && triMaxY <= 8192 &&
        triQ != NULL && triQCount != NULL && (maxY - minY) <= IGFXGL_MMX_TRI_MAX_ROWS) {
        const IGFXGL_TEX_OBJ *tex0 = st->tex[0];
        uint32_t envMode = st->texEnvMode[0];
        int simpleEnv = (envMode == IGFXGL_REPLACE || envMode == IGFXGL_MODULATE);
        int tex0NeedMip = (tex0->maxLevel > 0u &&
                           (tex0->minFilter == IGFXGL_NEAREST_MIPMAP_NEAREST ||
                            tex0->minFilter == IGFXGL_LINEAR_MIPMAP_NEAREST ||
                            tex0->minFilter == IGFXGL_NEAREST_MIPMAP_LINEAR ||
                            tex0->minFilter == IGFXGL_LINEAR_MIPMAP_LINEAR));
        int tex0FilterDiff = (tex0->minFilter != tex0->magFilter);
        int canAuto = (tex0->maxLevel == 0u && tex0->autoMipMax > 0u);
        if (simpleEnv && !tex0NeedMip && (!tex0FilterDiff || canAuto) &&
            tex0->wrapS == IGFXGL_REPEAT && tex0->wrapT == IGFXGL_REPEAT) {
            int nRows = maxY - minY;
            if (*triQCount >= IGFXGL_MMX_TRI_BATCH_MAX) {
                gl_flush_mmx_tri_q(triQ, triQCount, (!fb->skipProf) ? stats : NULL);
            }
            qTri = &triQ[*triQCount];
            if (!ed01.use64 && !ed12.use64 && !ed20.use64 &&
                ed01.mode != 0 && ed12.mode != 0 && ed20.mode != 0) {
                int32_t lx0 = 0, ldx0 = 0, lx1 = 0, ldx1 = 0;
                int32_t rx0 = 0, rdx0 = 0, rx1 = 0, rdx1 = 0;
                int nL = 0, nR = 0, r;
                const IGFXGL_EDGE_STEP *eds[3];
                eds[0] = &ed01; eds[1] = &ed12; eds[2] = &ed20;
                for (r = 0; r < 3; r++) {
                    if (eds[r]->mode == 1) {
                        int32_t bx = eds[r]->x16 + (eds[r]->tl ? 65535 : 65536);
                        if (nL == 0) { lx0 = bx; ldx0 = eds[r]->dx16; }
                        else         { lx1 = bx; ldx1 = eds[r]->dx16; }
                        nL++;
                    } else {
                        int32_t bx = eds[r]->x16 + (eds[r]->tl ? 65536 : 65535);
                        if (nR == 0) { rx0 = bx; rdx0 = eds[r]->dx16; }
                        else         { rx1 = bx; rdx1 = eds[r]->dx16; }
                        nR++;
                    }
                }
                qFirst = -1; qLast = -1;
                if (nL == 2) {
                    for (r = 0; r < nRows; r++) {
                        int32_t xl = (lx0 > lx1) ? lx0 : lx1;
                        int xStart = xl >> 16;
                        int xEnd = rx0 >> 16;
                        if (xStart < minX) xStart = minX;
                        if (xEnd > maxX) xEnd = maxX;
                        lx0 += ldx0; lx1 += ldx1; rx0 += rdx0;
                        if (xStart < xEnd) {
                            if (qFirst < 0) qFirst = r;
                            qLast = r;
                            qTri->xL[r] = (int16_t)xStart;
                            qTri->xR[r] = (int16_t)xEnd;
                            qPxSum += (uint32_t)(xEnd - xStart);
                        } else {
                            qTri->xL[r] = 0;
                            qTri->xR[r] = 0;
                        }
                    }
                } else {
                    for (r = 0; r < nRows; r++) {
                        int32_t xr = (rx0 < rx1) ? rx0 : rx1;
                        int xStart = lx0 >> 16;
                        int xEnd = xr >> 16;
                        if (xStart < minX) xStart = minX;
                        if (xEnd > maxX) xEnd = maxX;
                        lx0 += ldx0; rx0 += rdx0; rx1 += rdx1;
                        if (xStart < xEnd) {
                            if (qFirst < 0) qFirst = r;
                            qLast = r;
                            qTri->xL[r] = (int16_t)xStart;
                            qTri->xR[r] = (int16_t)xEnd;
                            qPxSum += (uint32_t)(xEnd - xStart);
                        } else {
                            qTri->xL[r] = 0;
                            qTri->xR[r] = 0;
                        }
                    }
                }
            } else {
                qPxSum = gl_tri_edge_step_slow(ed01, ed12, ed20, minY, nRows, minX, maxX,
                                               qTri->xL, qTri->xR, &qFirst, &qLast);
            }
            if (qPxSum == 0u) return;
            qStepped = 1;
        }
    }

    #define GRAD_SETUP(val0, val1, val2, gx, gy) do { \
        float _e1 = (val1) - (val0); \
        float _e2 = (val2) - (val0); \
        (gx) = (_e1 * (v2->sy - v0->sy) - _e2 * (v1->sy - v0->sy)) * invDenom; \
        (gy) = (_e2 * (v1->sx - v0->sx) - _e1 * (v2->sx - v0->sx)) * invDenom; \
    } while (0)

    GRAD_SETUP(v0->sz, v1->sz, v2->sz, ddx_z, ddy_z);
    if (flags & IGFXGL_PF_OFFSET_FILL) {
        float maxSlope = gl_maxf(gl_fabsf(ddx_z), gl_fabsf(ddy_z));
        zBias = maxSlope * st->polyOffsetFactor + st->polyOffsetUnits;
    }
    dz6 = gl_ftoi_round(ddx_z * 64.0f);

    if (isFlat) {
        flatPx = vcFlat;
        fA = (flatPx >> 24) & 0xFFu;
        fR = (flatPx >> 16) & 0xFFu;
        fG = (flatPx >>  8) & 0xFFu;
        fB =  flatPx        & 0xFFu;
    } else {
        gl_tri_gouraud_grads_slow(v0, v1, v2, vc0, vc1, vc2, invDenom,
                                  &ddx_r, &ddy_r, &ddx_g, &ddy_g,
                                  &ddx_b, &ddy_b, &ddx_a, &ddy_a,
                                  &dr16, &dg16, &db16, &da16);
    }

    if (triHasFog) {
        uint32_t f0 = (uint32_t)gl_clampi(gl_ftoi_round(v0->fog * 16711680.0f) + 32768, 0, 0x00FFFFFF) >> 16;
        uint32_t f1 = (uint32_t)gl_clampi(gl_ftoi_round(v1->fog * 16711680.0f) + 32768, 0, 0x00FFFFFF) >> 16;
        uint32_t f2 = (uint32_t)gl_clampi(gl_ftoi_round(v2->fog * 16711680.0f) + 32768, 0, 0x00FFFFFF) >> 16;
        uint32_t fMn = (f0 < f1) ? ((f0 < f2) ? f0 : f2) : ((f1 < f2) ? f1 : f2);
        uint32_t fMx = (f0 > f1) ? ((f0 > f2) ? f0 : f2) : ((f1 > f2) ? f1 : f2);
        if (fMx - fMn <= 4u) {
            triFogMode = 1u;
            fConst = ((f0 + f1 + f2 + 1u) * 21846u) >> 16;
        } else {
            triFogMode = 2u;
            GRAD_SETUP(v0->fog, v1->fog, v2->fog, ddx_f, ddy_f);
            dfg16 = gl_ftoi_round(ddx_f * 16711680.0f);
        }
    }

    /* Streamlined affine-first MMX fast path (zero invW/s*invW/t*invW/wMid fdiv!) */
    if (fb->useMmx && isFastTex0 && triZMode == 2 && fb->depth != NULL &&
        (blendMode == 0 || blendMode == 6 || blendMode == 7 || blendMode == 1) &&
        triMinX >= -4096 && triMaxX <= 8192 && triMinY >= -4096 && triMaxY <= 8192) {
        const IGFXGL_TEX_OBJ *tex0 = st->tex[0];
        uint32_t envMode = st->texEnvMode[0];
        int isReplace = (envMode == IGFXGL_REPLACE) ||
                        (envMode == IGFXGL_MODULATE && isFlat && flatPx == 0xFFFFFFFFu);
        int simpleEnv = (isReplace || envMode == IGFXGL_MODULATE);
        int tex0NeedMip = (tex0->maxLevel > 0u &&
                           (tex0->minFilter == IGFXGL_NEAREST_MIPMAP_NEAREST ||
                            tex0->minFilter == IGFXGL_LINEAR_MIPMAP_NEAREST ||
                            tex0->minFilter == IGFXGL_NEAREST_MIPMAP_LINEAR ||
                            tex0->minFilter == IGFXGL_LINEAR_MIPMAP_LINEAR));
        int tex0FilterDiff = (tex0->minFilter != tex0->magFilter);
        int canAuto = (tex0->maxLevel == 0u && tex0->autoMipMax > 0u);
        if (simpleEnv && !tex0NeedMip && (!tex0FilterDiff || canAuto) &&
            tex0->wrapS == IGFXGL_REPEAT && tex0->wrapT == IGFXGL_REPEAT) {
            float ddx_s_aff, ddy_s_aff, ddx_t_aff, ddy_t_aff;
            const IGFXGL_TEX_LEVEL *lv0 = NULL;
            uint32_t autoLvl = 0u;
            int linear0 = 0, lvlOk = 0;
            GRAD_SETUP(v0->s[0], v1->s[0], v2->s[0], ddx_s_aff, ddy_s_aff);
            GRAD_SETUP(v0->t[0], v1->t[0], v2->t[0], ddx_t_aff, ddy_t_aff);
            if (canAuto) {
                float fwL0 = (float)tex0->levels[0].width;
                float fhL0 = (float)tex0->levels[0].height;
                float du = gl_maxf(gl_fabsf(ddx_s_aff), gl_fabsf(ddy_s_aff)) * fwL0;
                float dv = gl_maxf(gl_fabsf(ddx_t_aff), gl_fabsf(ddy_t_aff)) * fhL0;
                float rhoTri = gl_maxf(du, dv);
                autoLvl = gl_mip_level_from_rho(rhoTri, tex0->autoMipMax);
                if (autoLvl == 0u && rhoTri > 1.0f && tex0->autoMipMax >= 1u) autoLvl = 1u;
                lv0 = &tex0->levels[autoLvl];
                if (!lv0->pixels || lv0->width == 0u || lv0->height == 0u) {
                    lv0 = &tex0->levels[0];
                    autoLvl = 0u;
                }
                if (!tex0FilterDiff || autoLvl > 0u || rhoTri <= 1.0f) {
                    linear0 = (autoLvl >= 1u) ? 0 : (tex0->magFilter == IGFXGL_LINEAR);
                    lvlOk = 1;
                }
            } else {
                lv0 = &tex0->levels[0];
                linear0 = (tex0->magFilter == IGFXGL_LINEAR);
                lvlOk = 1;
            }
            if (lvlOk && lv0->pixels && lv0->isPow2 && lv0->width > 0u && lv0->height > 0u) {
                float iwMin = gl_minf(v0->invW, gl_minf(v1->invW, v2->invW));
                float iwMax = gl_maxf(v0->invW, gl_maxf(v1->invW, v2->invW));
                float sMin = gl_minf(v0->s[0], gl_minf(v1->s[0], v2->s[0]));
                float sMax = gl_maxf(v0->s[0], gl_maxf(v1->s[0], v2->s[0]));
                float tMin = gl_minf(v0->t[0], gl_minf(v1->t[0], v2->t[0]));
                float tMax = gl_maxf(v0->t[0], gl_maxf(v1->t[0], v2->t[0]));
                float uvSpan = gl_maxf((sMax - sMin) * (float)lv0->width,
                                       (tMax - tMin) * (float)lv0->height);
                int perspOk = (iwMin > 1e-6f) &&
                              ((iwMax - iwMin) * uvSpan <= 10.0f * iwMin) &&
                              (gl_fabsf(sMin) < 16384.0f && gl_fabsf(sMax) < 16384.0f &&
                               gl_fabsf(tMin) < 16384.0f && gl_fabsf(tMax) < 16384.0f);
                uint8_t colMode = (uint8_t)(isReplace ? 0u : (isFlat ? 1u : 2u));
                int gouraudOk = (colMode != 2u) ||
                                ((maxX - minX) <= 192 &&
                                 gl_fabsf(ddx_r) < 255.0f && gl_fabsf(ddx_g) < 255.0f &&
                                 gl_fabsf(ddx_b) < 255.0f && gl_fabsf(ddx_a) < 255.0f);
                if (perspOk && gouraudOk) {
                    float dxA = (float)triMinX + 0.5f - v0->sx;
                    float dyA = (float)triMinY + 0.5f - v0->sy;
                    float z0b = v0->sz + zBias, z1b = v1->sz + zBias, z2b = v2->sz + zBias;
                    float zTriMin = z0b + ddx_z * dxA + ddy_z * dyA;
                    int zOk = (z0b >= 0.0f && z0b <= 16777215.0f &&
                               z1b >= 0.0f && z1b <= 16777215.0f &&
                               z2b >= 0.0f && z2b <= 16777215.0f &&
                               gl_fabsf(ddx_z) < 8388608.0f && gl_fabsf(ddy_z) < 8388608.0f &&
                               gl_fabsf(zTriMin) < 16777216.0f);
                    if (zOk) {
                        int32_t triW = triMaxX - triMinX;
                        int32_t triH = triMaxY - triMinY;
                        int32_t z6Anchor = gl_ftoi_round(zTriMin * 64.0f) + 32;
                        int32_t dz6Dy = gl_ftoi_round(ddy_z * 64.0f);
                        int64_t adzX = (dz6 < 0) ? -(int64_t)dz6 : (int64_t)dz6;
                        int64_t adzY = (dz6Dy < 0) ? -(int64_t)dz6Dy : (int64_t)dz6Dy;
                        int64_t spanZ = adzX * (int64_t)triW;
                        int64_t heightZ = adzY * (int64_t)triH;
                        if (spanZ < 0x1FFFFFFF && heightZ < 0x1FFFFFFF &&
                            (int64_t)z6Anchor + spanZ + heightZ < 0x7FFFFFFF &&
                            (int64_t)z6Anchor - spanZ - heightZ > -0x7FFFFFFF) {
                            float fw0 = (float)lv0->width * 65536.0f;
                            float fh0 = (float)lv0->height * 65536.0f;
                            float bias0 = linear0 ? 32768.0f : 0.0f;
                            float ddx_u = ddx_s_aff * fw0;
                            float ddy_u = ddy_s_aff * fw0;
                            float ddx_v = ddx_t_aff * fh0;
                            float ddy_v = ddy_t_aff * fh0;
                            float uA = v0->s[0] * fw0 + ddx_u * dxA + ddy_u * dyA - bias0;
                            float vA = v0->t[0] * fh0 + ddx_v * dxA + ddy_v * dyA - bias0;
                            if (gl_fabsf(uA) < 2.0e9f && gl_fabsf(ddx_u) < 2.0e9f && gl_fabsf(ddy_u) < 2.0e9f &&
                                gl_fabsf(vA) < 2.0e9f && gl_fabsf(ddx_v) < 2.0e9f && gl_fabsf(ddy_v) < 2.0e9f) {
                                int32_t yStart = qStepped ? (minY + qFirst) : minY;
                                int32_t dyStart = yStart - triMinY;
                                int32_t fg16Row = 0, dfg16Dy = 0;
                                int attrOk = 1;
                                IGFXGL_MMX_TRI triCfg;
                                IGFXGL_MMX_TRI *tri;
                                if (qStepped) {
                                    tri = qTri;
                                } else {
                                    tri = &triCfg;
                                    tri->r16Row = tri->dr16Dx = tri->dr16Dy = 0;
                                    tri->g16Row = tri->dg16Dx = tri->dg16Dy = 0;
                                    tri->b16Row = tri->db16Dx = tri->db16Dy = 0;
                                    tri->a16Row = tri->da16Dx = tri->da16Dy = 0;
                                }
                                if (colMode == 2u) {
                                    attrOk = gl_tri_gouraud_init_slow(
                                        tri, vc0, dxA, dyA, dyStart,
                                        ddx_r, ddy_r, ddx_g, ddy_g,
                                        ddx_b, ddy_b, ddx_a, ddy_a,
                                        dr16, dg16, db16, da16);
                                }
                                if (attrOk && triFogMode == 2u) {
                                    float fA0 = v0->fog + ddx_f * dxA + ddy_f * dyA;
                                    if (gl_fabsf(fA0) < 64.0f && gl_fabsf(ddx_f) < 64.0f && gl_fabsf(ddy_f) < 64.0f) {
                                        dfg16Dy = gl_ftoi_round(ddy_f * 16711680.0f);
                                        fg16Row = (gl_ftoi_round(fA0 * 16711680.0f) + 32768) + dyStart * dfg16Dy;
                                    } else {
                                        attrOk = 0;
                                    }
                                }
                                if (attrOk) {
                                    uint8_t mmxConstAlpha = 0u;
                                    uint8_t mmxBlendMode = gl_mmx_eff_blend(
                                        blendMode, tex0, colMode, isReplace, isFlat,
                                        fA, vc0, vc1, vc2, &mmxConstAlpha);
                                    uint32_t triPxSum;

                                    tri->fbStride = fb->width;
                                    tri->xRef = triMinX;
                                    tri->texPx = lv0->pixels;
                                    tri->wrapPx = lv0->wrapPixels;
                                    tri->mortonPx = lv0->mortonPixels;
                                    tri->wrapStride = lv0->wrapStride;
                                    tri->wMask = lv0->wMask;
                                    tri->hMask = lv0->hMask;
                                    tri->wShift = lv0->wShift;
                                    tri->linear = (uint8_t)linear0;
                                    tri->isLess = isLess;
                                    tri->colMode = colMode;
                                    tri->fogMode = triFogMode;
                                    tri->blendMode = mmxBlendMode;
                                    tri->constAlpha = mmxConstAlpha;
                                    tri->padT[0] = 0u;
                                    gl_mmx_fill_comb(isReplace, isFlat, triFogMode, fConst,
                                                     fR, fG, fB, fA, fogRB, fogG,
                                                     tri->combMul, tri->combAdd);
                                    tri->fogCol32 = (fogRB | (fogG << 8)) & 0x00FFFFFFu;
                                    tri->z6Row = z6Anchor + dyStart * dz6Dy;
                                    tri->dz6Dx = dz6;
                                    tri->dz6Dy = dz6Dy;
                                    tri->du16Dx = (uint32_t)gl_ftoi_round(ddx_u);
                                    tri->du16Dy = (uint32_t)gl_ftoi_round(ddy_u);
                                    tri->u16Row = (uint32_t)gl_ftoi_round(uA) + (uint32_t)dyStart * tri->du16Dy;
                                    tri->dv16Dx = (uint32_t)gl_ftoi_round(ddx_v);
                                    tri->dv16Dy = (uint32_t)gl_ftoi_round(ddy_v);
                                    tri->v16Row = (uint32_t)gl_ftoi_round(vA) + (uint32_t)dyStart * tri->dv16Dy;
                                    tri->fg16Row = fg16Row;
                                    tri->dfg16Dx = dfg16;
                                    tri->dfg16Dy = dfg16Dy;

                                    if (qStepped) {
                                        int32_t nTrim = qLast - qFirst + 1;
                                        if (qFirst > 0) {
                                            int32_t r;
                                            for (r = 0; r < nTrim; r++) {
                                                tri->xL[r] = tri->xL[r + qFirst];
                                                tri->xR[r] = tri->xR[r + qFirst];
                                            }
                                        }
                                        tri->cBase = fb->color + yStart * fb->width;
                                        tri->zBase = fb->depth + yStart * fb->width;
                                        tri->nRows = nTrim;
                                        triPxSum = qPxSum;
                                    } else {
                                        gl_flush_mmx_tri_q(triQ, triQCount, stats);
                                        triPxSum = gl_tri_affine_multi_slow(
                                            tri, fb, ed01, ed12, ed20,
                                            minX, maxX, minY, maxY,
                                            colMode, triFogMode, stats);
                                        if (triPxSum == 0u) return;
                                    }
                                    if (stats) {
                                        uint32_t mipBucket = (autoLvl >= 3u) ? 3u : autoLvl;
                                        stats->zTotal += triPxSum;
                                        if (colMode == 2u) stats->gouraudPx += triPxSum;
                                        if (linear0) stats->linearPx += triPxSum;
                                        if (triFogMode == 2u) stats->vfogPx += triPxSum;
                                        stats->mmxBlendMask |= (1u << (uint32_t)mmxBlendMode);
                                        stats->triStrips++;
                                        stats->mipPx[mipBucket] += triPxSum;
                                    }
                                    if (qStepped) {
                                        (*triQCount)++;
                                        if (*triQCount >= IGFXGL_MMX_TRI_BATCH_MAX) {
                                            gl_flush_mmx_tri_q(triQ, triQCount, stats);
                                        }
                                    }
                                    return;
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    #undef GRAD_SETUP

    gl_flush_mmx_tri_q(triQ, triQCount, (!fb->skipProf) ? stats : NULL);
    {
        uint64_t fbt0 = (!fb->skipProf && stats) ? gl_rdtsc() : 0u;
        gl_raster_tri_call_fallback(
            v0, v1, v2, st, fb, &ed01, &ed12, &ed20, invDenom,
            ddx_z, ddy_z, zBias,
            ddx_r, ddy_r, ddx_g, ddy_g, ddx_b, ddy_b, ddx_a, ddy_a,
            ddx_f, ddy_f,
            minX, maxX, minY, maxY,
            dz6, dr16, dg16, db16, da16, dfg16,
            vc0, vc1, vc2, flatPx,
            isFlat, isOpaque, triHasFog, fConst, triFogMode, stats);
        if (!fb->skipProf && stats) stats->fbTsc += (gl_rdtsc() - fbt0);
    }
}

static __attribute__((noinline)) void gl_raster_tri_fallback_band(
    IGFXGL_TRI_BAND_CTX *ctx)
{
    const IGFXGL_SCR_VERT *v0 = ctx->v0;
    const IGFXGL_SCR_VERT *v1 = ctx->v1;
    const IGFXGL_SCR_VERT *v2 = ctx->v2;
    const IGFXGL_PRIM_STATE *st = ctx->st;
    IGFXGL_FB *fb = ctx->fb;
    IGFXGL_EDGE_STEP ed01 = ctx->ed01, ed12 = ctx->ed12, ed20 = ctx->ed20;
    const float invDenom = ctx->invDenom;
    const float ddx_z = ctx->ddx_z, ddy_z = ctx->ddy_z, zBias = ctx->zBias;
    float ddx_r = ctx->ddx_r, ddy_r = ctx->ddy_r;
    float ddx_g = ctx->ddx_g, ddy_g = ctx->ddy_g;
    float ddx_b = ctx->ddx_b, ddy_b = ctx->ddy_b;
    float ddx_a = ctx->ddx_a, ddy_a = ctx->ddy_a;
    const float ddx_f = ctx->ddx_f, ddy_f = ctx->ddy_f;
    const int minX = ctx->minX, maxX = ctx->maxX, minY = ctx->minY, maxY = ctx->maxY;
    const int32_t dz6 = ctx->dz6;
    int32_t dr16 = ctx->dr16, dg16 = ctx->dg16, db16 = ctx->db16, da16 = ctx->da16;
    const int32_t dfg16 = ctx->dfg16;
    uint32_t vc0 = ctx->vc0, flatPx = ctx->flatPx;
    uint32_t isFlat = ctx->isFlat, isOpaque = ctx->isOpaque && (fb->color != NULL);
    const uint32_t triHasFog = ctx->triHasFog;
    const uint32_t fConst = ctx->fConst;
    const uint8_t triFogMode = ctx->triFogMode;
    IGFXGL_STRIP_STATS *stats = ctx->stats;
    const uint32_t flags = st->flags;
    const uint32_t texMask = flags & (IGFXGL_PF_TEX0 | IGFXGL_PF_TEX1);
    const uint32_t hasFog = flags & IGFXGL_PF_FOG;
    const uint32_t hasBlend = flags & IGFXGL_PF_BLEND;
    const uint32_t noAlphaStencil = !(flags & (IGFXGL_PF_ALPHA_TEST | IGFXGL_PF_STENCIL_TEST)) &&
                                    (flags & IGFXGL_PF_COLOR_MASK_ALL) && (fb->color != NULL);
    const uint32_t dTest = flags & IGFXGL_PF_DEPTH_TEST;
    const uint32_t dWrite = flags & IGFXGL_PF_DEPTH_WRITE;
    const int blendMode = gl_fast_blend_mode(st);
    const int isFastTex0 = (noAlphaStencil && texMask == IGFXGL_PF_TEX0 && st->tex[0] &&
                            blendMode >= 0 &&
                            gl_wrap_supported(st->tex[0]->wrapS) &&
                            gl_wrap_supported(st->tex[0]->wrapT) &&
                            gl_texenv_supported(st->texEnvMode[0]));
    const uint32_t fogRB = st->fogColor & 0x00FF00FFu;
    const uint32_t fogG  = (st->fogColor >> 8) & 0xFFu;
    const uint8_t isLess = (uint8_t)((st->depthFunc == IGFXGL_LESS) ? 1u : 0u);
    const int zFastCmp = (st->depthFunc == IGFXGL_LESS || st->depthFunc == IGFXGL_LEQUAL);
    const int triZMode = (!dTest && !dWrite) ? 0
                       : ((dTest && !dWrite && zFastCmp) ? 1
                       : ((dTest && dWrite && zFastCmp) ? 2 : -1));
    uint32_t fA, fR, fG, fB;
    uint32_t envMode = st->texEnvMode[0];
    int isReplace = 0, simpleEnv = 0;
    float ddx_iw = 0.0f, ddy_iw = 0.0f;
    float ddx_s0 = 0.0f, ddy_s0 = 0.0f, ddx_t0 = 0.0f, ddy_t0 = 0.0f;
    float ddx_s1 = 0.0f, ddy_s1 = 0.0f, ddx_t1 = 0.0f, ddy_t1 = 0.0f;
    const IGFXGL_TEX_OBJ *tex0 = NULL;
    int tex0NeedMip = 0, tex0FilterDiff = 0, tex0AutoConst = 0;
    float rhoScale0 = 0.0f;
    const IGFXGL_TEX_LEVEL *lv0 = NULL;
    int linear0 = 0, isPow2Repeat0 = 0;
    uint32_t wMask0 = 0u, hMask0 = 0u;
    uint8_t wShift0 = 0u;
    const uint32_t *texPx0 = NULL;
    const uint32_t *wrapPx0 = NULL;
    const uint32_t *mortonPx0 = NULL;
    uint32_t wrapStride0 = 0u;
    uint8_t mmxBlendMode = 0u;
    uint8_t mmxConstAlpha = 0u;
    int canPerspBatch = 0;
    int nSpanBatch = 0;
    IGFXGL_MMX_TRI pTriCfg;
    IGFXGL_MMX_SPAN_ITEM spanBatch[IGFXGL_MMX_SPAN_BATCH_MAX];
    float fw0 = 0.0f, fh0 = 0.0f, bias0 = 0.0f;
    IGFXGL_TEX_SPAN sp;
    int y;

    /* Pre-fog untextured opaque triangles so they hit Fast Path A / B */
    if (stats) {
        if (texMask == 0u) stats->fbUntexCnt++;
        else stats->fbTexCnt++;
    }
    if (texMask == 0u && noAlphaStencil && !hasBlend && hasFog) {
        uint32_t vc1 = gl_apply_fog_bgra(ctx->vc1, st->fogColor, v1->fog);
        uint32_t vc2 = gl_apply_fog_bgra(ctx->vc2, st->fogColor, v2->fog);
        vc0 = gl_apply_fog_bgra(vc0, st->fogColor, v0->fog);
        flatPx = gl_apply_fog_bgra(v2->color, st->fogColor, v2->fog);
        isOpaque = 1u;
        if (!isFlat && vc0 == vc1 && vc0 == vc2) {
            isFlat = 1u;
        }
        if (!isFlat) {
            gl_tri_gouraud_grads_slow(v0, v1, v2, vc0, vc1, vc2, invDenom,
                                      &ddx_r, &ddy_r, &ddx_g, &ddy_g,
                                      &ddx_b, &ddy_b, &ddx_a, &ddy_a,
                                      &dr16, &dg16, &db16, &da16);
        }
    }
    fA = (flatPx >> 24) & 0xFFu;
    fR = (flatPx >> 16) & 0xFFu;
    fG = (flatPx >>  8) & 0xFFu;
    fB =  flatPx        & 0xFFu;

    #define GRAD_SETUP(val0, val1, val2, gx, gy) do { \
        float _e1 = (val1) - (val0); \
        float _e2 = (val2) - (val0); \
        (gx) = (_e1 * (v2->sy - v0->sy) - _e2 * (v1->sy - v0->sy)) * invDenom; \
        (gy) = (_e2 * (v1->sx - v0->sx) - _e1 * (v2->sx - v0->sx)) * invDenom; \
    } while (0)

    if (texMask != 0u) {
        GRAD_SETUP(v0->invW, v1->invW, v2->invW, ddx_iw, ddy_iw);
    }
    if (flags & IGFXGL_PF_TEX0) {
        GRAD_SETUP(v0->s[0] * v0->invW, v1->s[0] * v1->invW, v2->s[0] * v2->invW, ddx_s0, ddy_s0);
        GRAD_SETUP(v0->t[0] * v0->invW, v1->t[0] * v1->invW, v2->t[0] * v2->invW, ddx_t0, ddy_t0);
    }
    if (flags & IGFXGL_PF_TEX1) {
        GRAD_SETUP(v0->s[1] * v0->invW, v1->s[1] * v1->invW, v2->s[1] * v2->invW, ddx_s1, ddy_s1);
        GRAD_SETUP(v0->t[1] * v0->invW, v1->t[1] * v1->invW, v2->t[1] * v2->invW, ddx_t1, ddy_t1);
    }
    #undef GRAD_SETUP

    if (isFastTex0) {
        tex0 = st->tex[0];
        isReplace = (envMode == IGFXGL_REPLACE) ||
                    (envMode == IGFXGL_MODULATE && isFlat && flatPx == 0xFFFFFFFFu);
        simpleEnv = (isReplace || envMode == IGFXGL_MODULATE);
        tex0NeedMip = (tex0->maxLevel > 0u &&
                       (tex0->minFilter == IGFXGL_NEAREST_MIPMAP_NEAREST ||
                        tex0->minFilter == IGFXGL_LINEAR_MIPMAP_NEAREST ||
                        tex0->minFilter == IGFXGL_NEAREST_MIPMAP_LINEAR ||
                        tex0->minFilter == IGFXGL_LINEAR_MIPMAP_LINEAR));
        tex0FilterDiff = (tex0->minFilter != tex0->magFilter);
        if (tex0NeedMip || tex0FilterDiff) {
            float dsx0 = gl_fabsf(ddx_s0) * (float)tex0->levels[0].width;
            float dty0 = gl_fabsf(ddy_t0) * (float)tex0->levels[0].height;
            rhoScale0 = gl_maxf(dsx0, dty0);
        }
        if (!tex0NeedMip && tex0->maxLevel == 0u && tex0->autoMipMax > 0u) {
            float iwMid = (v0->invW + v1->invW + v2->invW) * 0.33333334f;
            float wMid = (iwMid > 1e-6f) ? (1.0f / iwMid) : 1.0f;
            float sMid = (v0->s[0] + v1->s[0] + v2->s[0]) * 0.33333334f;
            float tMid = (v0->t[0] + v1->t[0] + v2->t[0]) * 0.33333334f;
            float fwL0 = (float)tex0->levels[0].width;
            float fhL0 = (float)tex0->levels[0].height;
            float du_dx = gl_fabsf(ddx_s0 - sMid * ddx_iw) * fwL0;
            float du_dy = gl_fabsf(ddy_s0 - sMid * ddy_iw) * fwL0;
            float dv_dx = gl_fabsf(ddx_t0 - tMid * ddx_iw) * fhL0;
            float dv_dy = gl_fabsf(ddy_t0 - tMid * ddy_iw) * fhL0;
            float rhoTri = gl_maxf(gl_maxf(du_dx, du_dy), gl_maxf(dv_dx, dv_dy)) * wMid;
            uint32_t autoLvl = gl_mip_level_from_rho(rhoTri, tex0->autoMipMax);
            if (autoLvl == 0u && rhoTri > 1.0f && tex0->autoMipMax >= 1u) autoLvl = 1u;
            lv0 = &tex0->levels[autoLvl];
            if (!lv0->pixels || lv0->width == 0u || lv0->height == 0u) {
                lv0 = &tex0->levels[0];
                autoLvl = 0u;
            }
            if (!tex0FilterDiff || autoLvl > 0u || rhoTri <= 1.0f) {
                tex0AutoConst = 1;
                linear0 = (autoLvl >= 1u) ? 0 : (tex0->magFilter == IGFXGL_LINEAR);
                isPow2Repeat0 = (lv0->isPow2 &&
                                 tex0->wrapS == IGFXGL_REPEAT &&
                                 tex0->wrapT == IGFXGL_REPEAT);
                wMask0 = lv0->wMask;
                hMask0 = lv0->hMask;
                wShift0 = lv0->wShift;
                texPx0 = lv0->pixels;
                wrapPx0 = lv0->wrapPixels;
                mortonPx0 = lv0->mortonPixels;
                wrapStride0 = lv0->wrapStride;
                fw0 = (float)lv0->width * 65536.0f;
                fh0 = (float)lv0->height * 65536.0f;
                bias0 = linear0 ? 32768.0f : 0.0f;
            }
        } else if (!tex0NeedMip && !tex0FilterDiff) {
            lv0 = &tex0->levels[0];
            if (lv0->pixels && lv0->width > 0u && lv0->height > 0u) {
                linear0 = (tex0->magFilter == IGFXGL_LINEAR);
                isPow2Repeat0 = (lv0->isPow2 &&
                                 tex0->wrapS == IGFXGL_REPEAT &&
                                 tex0->wrapT == IGFXGL_REPEAT);
                wMask0 = lv0->wMask;
                hMask0 = lv0->hMask;
                wShift0 = lv0->wShift;
                texPx0 = lv0->pixels;
                wrapPx0 = lv0->wrapPixels;
                mortonPx0 = lv0->mortonPixels;
                wrapStride0 = lv0->wrapStride;
                fw0 = (float)lv0->width * 65536.0f;
                fh0 = (float)lv0->height * 65536.0f;
                bias0 = linear0 ? 32768.0f : 0.0f;
            }
        }
        sp.dz6 = dz6;
        sp.dr16 = dr16; sp.dg16 = dg16; sp.db16 = db16; sp.da16 = da16;
        sp.dbg[0] = db16; sp.dbg[1] = dg16;
        sp.dar[0] = dr16; sp.dar[1] = da16;
        sp.dfg16 = dfg16;
        sp.isLess = isLess;
        sp.colMode = (uint8_t)(isReplace ? 0u : (isFlat ? 1u : 2u));
        sp.hasFog = (uint8_t)(triHasFog ? 1u : 0u);
        sp.fogMode = triFogMode;
        mmxBlendMode = gl_mmx_eff_blend(blendMode, tex0, sp.colMode, isReplace, isFlat,
                                        fA, v0->color, v1->color, v2->color, &mmxConstAlpha);
        sp.blendMode = fb->useMmx ? mmxBlendMode : (uint8_t)blendMode;
        sp.constAlpha = mmxConstAlpha;
        sp.fR = fR; sp.fG = fG; sp.fB = fB; sp.fA = fA;
        sp.flatPx = flatPx;
        sp.fogRB = fogRB; sp.fogG = fogG;
        sp.fogCol32 = (fogRB | (fogG << 8)) & 0x00FFFFFFu;
        gl_mmx_fill_comb(isReplace, isFlat, triFogMode, fConst,
                         fR, fG, fB, fA, fogRB, fogG,
                         sp.combMul, sp.combAdd);
        if (!tex0NeedMip && (!tex0FilterDiff || tex0AutoConst)) {
            sp.texPx = texPx0;
            sp.wrapPx = wrapPx0;
            sp.mortonPx = mortonPx0;
            sp.wrapStride = wrapStride0;
            sp.wMask = wMask0;
            sp.hMask = hMask0;
            sp.wShift = wShift0;
            sp.linear = (uint8_t)linear0;
        }
    }

    canPerspBatch = (fb->useMmx && isFastTex0 && !tex0NeedMip && (!tex0FilterDiff || tex0AutoConst) &&
                     isPow2Repeat0 && simpleEnv && texPx0 != NULL && triZMode == 2 && fb->depth != NULL &&
                     sp.colMode <= 1u &&
                     (blendMode == 0 || blendMode == 6 || blendMode == 7 || blendMode == 1));
    if (canPerspBatch) {
        pTriCfg.texPx = texPx0;
        pTriCfg.wrapPx = wrapPx0;
        pTriCfg.mortonPx = mortonPx0;
        pTriCfg.wrapStride = wrapStride0;
        pTriCfg.wMask = wMask0;
        pTriCfg.hMask = hMask0;
        pTriCfg.wShift = wShift0;
        pTriCfg.linear = (uint8_t)linear0;
        pTriCfg.isLess = isLess;
        pTriCfg.colMode = sp.colMode;
        pTriCfg.fogMode = triFogMode;
        pTriCfg.blendMode = mmxBlendMode;
        pTriCfg.constAlpha = mmxConstAlpha;
        pTriCfg.padT[0] = 0u;
        pTriCfg.dz6Dx = dz6;
        pTriCfg.dfg16Dx = dfg16;
        pTriCfg.combMul[0] = sp.combMul[0]; pTriCfg.combMul[1] = sp.combMul[1];
        pTriCfg.combMul[2] = sp.combMul[2]; pTriCfg.combMul[3] = sp.combMul[3];
        pTriCfg.combAdd[0] = sp.combAdd[0]; pTriCfg.combAdd[1] = sp.combAdd[1];
        pTriCfg.combAdd[2] = sp.combAdd[2]; pTriCfg.combAdd[3] = sp.combAdd[3];
        pTriCfg.fogCol32 = sp.fogCol32;
    }

    {
        int fbFastEdge = (!ed01.use64 && !ed12.use64 && !ed20.use64 &&
                          ed01.mode != 0 && ed12.mode != 0 && ed20.mode != 0);
        int32_t flx0 = 0, fldx0 = 0, flx1 = 0, fldx1 = 0;
        int32_t frx0 = 0, frdx0 = 0, frx1 = 0, frdx1 = 0;
        int fnL = 0, fnR = 0;
        if (fbFastEdge) {
            const IGFXGL_EDGE_STEP *eds[3];
            int ei;
            eds[0] = &ed01; eds[1] = &ed12; eds[2] = &ed20;
            for (ei = 0; ei < 3; ei++) {
                if (eds[ei]->mode == 1) {
                    int32_t bx = eds[ei]->x16 + (eds[ei]->tl ? 65535 : 65536);
                    if (fnL == 0) { flx0 = bx; fldx0 = eds[ei]->dx16; }
                    else          { flx1 = bx; fldx1 = eds[ei]->dx16; }
                    fnL++;
                } else {
                    int32_t bx = eds[ei]->x16 + (eds[ei]->tl ? 65536 : 65535);
                    if (fnR == 0) { frx0 = bx; frdx0 = eds[ei]->dx16; }
                    else          { frx1 = bx; frdx1 = eds[ei]->dx16; }
                    fnR++;
                }
            }
        }
        for (y = minY; y < maxY; y++) {
            float py = (float)y + 0.5f;
            int xStart = minX, xEnd = maxX;

            if (fbFastEdge) {
                if (fnL == 2) {
                    int32_t xl = (flx0 > flx1) ? flx0 : flx1;
                    xStart = xl >> 16; xEnd = frx0 >> 16;
                    flx0 += fldx0; flx1 += fldx1; frx0 += frdx0;
                } else {
                    int32_t xr = (frx0 < frx1) ? frx0 : frx1;
                    xStart = flx0 >> 16; xEnd = xr >> 16;
                    flx0 += fldx0; frx0 += frdx0; frx1 += frdx1;
                }
                if (xStart < minX) xStart = minX;
                if (xEnd > maxX) xEnd = maxX;
            } else {
                gl_edge_clip_step(&ed01, py, &xStart, &xEnd);
                gl_edge_clip_step(&ed12, py, &xStart, &xEnd);
                gl_edge_clip_step(&ed20, py, &xStart, &xEnd);
            }
            if (xStart >= xEnd) continue;

        {
            float px0 = (float)xStart + 0.5f;
            float dx0 = px0 - v0->sx;
            float dy0 = py - v0->sy;
            float zStart = v0->sz + zBias + ddx_z * dx0 + ddy_z * dy0;
            int32_t rowIdx = y * fb->width + xStart;
            int spanLen = xEnd - xStart;
            uint32_t *cRow = fb->color ? (fb->color + rowIdx) : NULL;
            uint32_t *zRow = fb->depth ? (fb->depth + rowIdx) : NULL;
            float zEnd = zStart + ddx_z * (float)(spanLen - 1);
            int zSafe = (zStart >= 0.0f && zStart <= 16777215.0f &&
                         zEnd >= 0.0f && zEnd <= 16777215.0f &&
                         gl_fabsf(ddx_z) < 8388608.0f);
            int32_t z6 = zSafe ? (gl_ftoi_round(zStart * 64.0f) + 32) : 0;
            int x;

            /* Fast Path A: Opaque Flat Untextured Triangle */
            if (isOpaque && texMask == 0u && isFlat) {
                if (fb->useSse2 && zRow) {
                    igfxgl_span_flat_z_sse2(cRow, zRow, spanLen,
                                            flatPx, zStart, ddx_z, st->depthFunc,
                                            dTest ? 1 : 0, dWrite ? 1 : 0);
                    continue;
                }
                if (!dTest) {
                    gl_fill_u32(cRow, flatPx, (uint32_t)spanLen);
                    if (dWrite && zRow) {
                        if (zSafe) {
                            for (x = 0; x < spanLen; x++) {
                                zRow[x] = (uint32_t)(z6 >> 6);
                                z6 += dz6;
                            }
                        } else {
                            float zf = zStart;
                            for (x = 0; x < spanLen; x++) {
                                zRow[x] = (uint32_t)gl_clampi(gl_ftoi_round(zf), 0, 0x00FFFFFF);
                                zf += ddx_z;
                            }
                        }
                    }
                    continue;
                }
                if (zRow && dWrite && zSafe && st->depthFunc == IGFXGL_LESS) {
                    for (x = 0; x < spanLen; x++) {
                        uint32_t zu = (uint32_t)(z6 >> 6);
                        if (zu < zRow[x]) {
                            zRow[x] = zu;
                            cRow[x] = flatPx;
                        }
                        z6 += dz6;
                    }
                    continue;
                }
                if (zRow && dWrite && zSafe && st->depthFunc == IGFXGL_LEQUAL) {
                    for (x = 0; x < spanLen; x++) {
                        uint32_t zu = (uint32_t)(z6 >> 6);
                        if (zu <= zRow[x]) {
                            zRow[x] = zu;
                            cRow[x] = flatPx;
                        }
                        z6 += dz6;
                    }
                    continue;
                }
                for (x = 0; x < spanLen; x++) {
                    uint32_t zu = zSafe ? (uint32_t)(z6 >> 6)
                                        : (uint32_t)gl_clampi(gl_ftoi_round(zStart + ddx_z * (float)x), 0, 0x00FFFFFF);
                    if (!zRow || gl_cmp_func(st->depthFunc, zu, zRow[x])) {
                        if (dWrite && zRow) zRow[x] = zu;
                        cRow[x] = flatPx;
                    }
                    z6 += dz6;
                }
                continue;
            }

            /* Color interpolants (8.16 fixed-point, rounded with +0x8000) */
            {
                int32_t r16 = 0, g16 = 0, b16 = 0, a16 = 0;
                int cSafe = 1;
                if (!isFlat) {
                    float cr = (float)((vc0 >> 16) & 0xFFu) + ddx_r * dx0 + ddy_r * dy0;
                    float cg = (float)((vc0 >>  8) & 0xFFu) + ddx_g * dx0 + ddy_g * dy0;
                    float cb = (float)( vc0        & 0xFFu) + ddx_b * dx0 + ddy_b * dy0;
                    float ca = (float)((vc0 >> 24) & 0xFFu) + ddx_a * dx0 + ddy_a * dy0;
                    r16 = gl_ftoi_round(cr * 65536.0f) + 32768;
                    g16 = gl_ftoi_round(cg * 65536.0f) + 32768;
                    b16 = gl_ftoi_round(cb * 65536.0f) + 32768;
                    a16 = gl_ftoi_round(ca * 65536.0f) + 32768;
                    if (fb->useMmx && isFastTex0) {
                        cSafe = 0;
                    } else {
                        float fspan = (float)(spanLen - 1);
                        float rEnd = cr + ddx_r * fspan;
                        float gEnd = cg + ddx_g * fspan;
                        float bEnd = cb + ddx_b * fspan;
                        float aEnd = ca + ddx_a * fspan;
                        cSafe = (cr >= 0.0f && cr <= 255.0f && rEnd >= 0.0f && rEnd <= 255.0f &&
                                 cg >= 0.0f && cg <= 255.0f && gEnd >= 0.0f && gEnd <= 255.0f &&
                                 cb >= 0.0f && cb <= 255.0f && bEnd >= 0.0f && bEnd <= 255.0f &&
                                 ca >= 0.0f && ca <= 255.0f && aEnd >= 0.0f && aEnd <= 255.0f);
                    }
                }

                /* Fast Path B: Opaque Gouraud Untextured Triangle */
                if (isOpaque && texMask == 0u && !isFlat) {
                    if (!dTest) {
                        if (cSafe) {
                            for (x = 0; x < spanLen; x++) {
                                if (dWrite && zRow) {
                                    zRow[x] = zSafe ? (uint32_t)(z6 >> 6)
                                                    : (uint32_t)gl_clampi(gl_ftoi_round(zStart + ddx_z * (float)x), 0, 0x00FFFFFF);
                                    z6 += dz6;
                                }
                                cRow[x] = gl_pack_c16(r16, g16, b16, a16);
                                r16 += dr16; g16 += dg16; b16 += db16; a16 += da16;
                            }
                        } else {
                            for (x = 0; x < spanLen; x++) {
                                if (dWrite && zRow) {
                                    zRow[x] = zSafe ? (uint32_t)(z6 >> 6)
                                                    : (uint32_t)gl_clampi(gl_ftoi_round(zStart + ddx_z * (float)x), 0, 0x00FFFFFF);
                                    z6 += dz6;
                                }
                                cRow[x] = gl_pack_bgra((uint8_t)gl_clamp_c8(r16), (uint8_t)gl_clamp_c8(g16),
                                                       (uint8_t)gl_clamp_c8(b16), (uint8_t)gl_clamp_c8(a16));
                                r16 += dr16; g16 += dg16; b16 += db16; a16 += da16;
                            }
                        }
                        continue;
                    }
                    if (zRow && dWrite && zSafe && cSafe && st->depthFunc == IGFXGL_LESS) {
                        for (x = 0; x < spanLen; x++) {
                            uint32_t zu = (uint32_t)(z6 >> 6);
                            if (zu < zRow[x]) {
                                zRow[x] = zu;
                                cRow[x] = gl_pack_c16(r16, g16, b16, a16);
                            }
                            z6 += dz6;
                            r16 += dr16; g16 += dg16; b16 += db16; a16 += da16;
                        }
                        continue;
                    }
                    if (zRow && dWrite && zSafe && cSafe && st->depthFunc == IGFXGL_LEQUAL) {
                        for (x = 0; x < spanLen; x++) {
                            uint32_t zu = (uint32_t)(z6 >> 6);
                            if (zu <= zRow[x]) {
                                zRow[x] = zu;
                                cRow[x] = gl_pack_c16(r16, g16, b16, a16);
                            }
                            z6 += dz6;
                            r16 += dr16; g16 += dg16; b16 += db16; a16 += da16;
                        }
                        continue;
                    }
                    for (x = 0; x < spanLen; x++) {
                        uint32_t zu = zSafe ? (uint32_t)(z6 >> 6)
                                            : (uint32_t)gl_clampi(gl_ftoi_round(zStart + ddx_z * (float)x), 0, 0x00FFFFFF);
                        if (!zRow || gl_cmp_func(st->depthFunc, zu, zRow[x])) {
                            if (dWrite && zRow) zRow[x] = zu;
                            cRow[x] = cSafe ? gl_pack_c16(r16, g16, b16, a16)
                                            : gl_pack_bgra((uint8_t)gl_clamp_c8(r16), (uint8_t)gl_clamp_c8(g16),
                                                           (uint8_t)gl_clamp_c8(b16), (uint8_t)gl_clamp_c8(a16));
                        }
                        z6 += dz6;
                        r16 += dr16; g16 += dg16; b16 += db16; a16 += da16;
                    }
                    continue;
                }

                /* Textured and/or general fragment path */
                {
                    float iw = v0->invW + ddx_iw * dx0 + ddy_iw * dy0;
                    float fg = triHasFog ? (v0->fog + ddx_f * dx0 + ddy_f * dy0) : 1.0f;
                    float s0 = (flags & IGFXGL_PF_TEX0) ? (v0->s[0] * v0->invW + ddx_s0 * dx0 + ddy_s0 * dy0) : 0.0f;
                    float t0 = (flags & IGFXGL_PF_TEX0) ? (v0->t[0] * v0->invW + ddx_t0 * dx0 + ddy_t0 * dy0) : 0.0f;
                    float s1 = (flags & IGFXGL_PF_TEX1) ? (v0->s[1] * v0->invW + ddx_s1 * dx0 + ddy_s1 * dy0) : 0.0f;
                    float t1 = (flags & IGFXGL_PF_TEX1) ? (v0->t[1] * v0->invW + ddx_t1 * dx0 + ddy_t1 * dy0) : 0.0f;
                    float rho0 = 1.0f;

                    /* Fast Path C: 1-TMU textured (hoisted invariants, SWAR blend/fog, specialized spans) */
                    if (isFastTex0) {
                        const IGFXGL_TEX_LEVEL *lv;
                        int linear, isPow2Repeat;
                        uint32_t wMask, hMask;
                        uint8_t wShift;
                        const uint32_t *texPx;
                        const uint32_t *wrapPx;
                        uint32_t wrapStride;
                        float fw, fh, bias;

                        if (!tex0NeedMip && (!tex0FilterDiff || tex0AutoConst)) {
                            lv = lv0;
                            linear = linear0;
                            isPow2Repeat = isPow2Repeat0;
                            wMask = wMask0;
                            hMask = hMask0;
                            wShift = wShift0;
                            texPx = texPx0;
                            wrapPx = wrapPx0;
                            wrapStride = wrapStride0;
                            fw = fw0;
                            fh = fh0;
                            bias = bias0;
                        } else {
                            uint32_t lvl = 0u;
                            if (tex0NeedMip) {
                                float w0 = (iw > 1e-6f) ? (1.0f / iw) : 1.0f;
                                rho0 = rhoScale0 * w0;
                                lvl = gl_mip_level_from_rho(rho0, tex0->maxLevel);
                                linear = (rho0 <= 1.0f)
                                         ? (tex0->magFilter == IGFXGL_LINEAR)
                                         : (tex0->minFilter == IGFXGL_LINEAR ||
                                            tex0->minFilter == IGFXGL_LINEAR_MIPMAP_NEAREST ||
                                            tex0->minFilter == IGFXGL_LINEAR_MIPMAP_LINEAR);
                            } else {
                                int isMag = (iw > 1e-6f) ? (rhoScale0 <= iw) : (rhoScale0 <= 1.0f);
                                linear = isMag ? (tex0->magFilter == IGFXGL_LINEAR)
                                               : (tex0->minFilter == IGFXGL_LINEAR);
                            }
                            lv = &tex0->levels[lvl];
                            if (!lv->pixels || lv->width == 0u || lv->height == 0u) {
                                lv = &tex0->levels[0];
                            }
                            isPow2Repeat = (lv->isPow2 &&
                                            tex0->wrapS == IGFXGL_REPEAT &&
                                            tex0->wrapT == IGFXGL_REPEAT);
                            wMask = lv->wMask;
                            hMask = lv->hMask;
                            wShift = lv->wShift;
                            texPx = lv->pixels;
                            wrapPx = lv->wrapPixels;
                            wrapStride = lv->wrapStride;
                            fw = (float)lv->width * 65536.0f;
                            fh = (float)lv->height * 65536.0f;
                            bias = linear ? 32768.0f : 0.0f;
                        }

                        if (texPx) {
                            uint32_t wrapS = tex0->wrapS, wrapT = tex0->wrapT;
                            int32_t fg16 = triHasFog ? (gl_ftoi_round(fg * 16711680.0f) + 32768) : 0x00FF8000;
                            int effZMode = (zRow != NULL) ? triZMode : 0;
                            int canSpec = (isPow2Repeat && simpleEnv && zSafe && effZMode >= 0 &&
                                           ((fb->useMmx && blendMode <= 7) ||
                                            ((isReplace || isFlat || cSafe) &&
                                             (blendMode == 0 || blendMode == 6 || blendMode == 7 || blendMode == 1))));
                            float adiw = gl_fabsf(ddx_iw);
                            float aw = gl_fabsf(iw);
                            int spanBlkMax = (adiw * (float)spanLen <= 1e-3f * aw) ? 256
                                           : ((adiw * 64.0f <= 0.03f * aw) ? 64 : 32);
                            int rem = spanLen;
                            int cx = 0;
                            float wA = (aw > 1e-9f) ? (1.0f / iw) : 1.0f;
                            float u0A = s0 * wA, v0A = t0 * wA;
                            if (canSpec) {
                                if (fb->useMmx && stats) {
                                    stats->zReject += (uint32_t)spanLen;
                                    if (sp.colMode == 2u) stats->gouraudPx += (uint32_t)spanLen;
                                    if (linear) stats->linearPx += (uint32_t)spanLen;
                                    if (triFogMode == 2u) stats->vfogPx += (uint32_t)spanLen;
                                    stats->mmxBlendMask |= (1u << (uint32_t)sp.blendMode);
                                }
                                sp.zMode = (uint8_t)effZMode;
                                sp.cSafe = (uint8_t)(cSafe ? 1u : 0u);
                                if (tex0NeedMip || (tex0FilterDiff && !tex0AutoConst)) {
                                    sp.texPx = texPx;
                                    sp.wrapPx = wrapPx;
                                    sp.mortonPx = lv->mortonPixels;
                                    sp.wrapStride = wrapStride;
                                    sp.wMask = wMask;
                                    sp.hMask = hMask;
                                    sp.wShift = wShift;
                                    sp.linear = (uint8_t)linear;
                                }
                            }
                            while (rem > 0) {
                                int blk = (rem > spanBlkMax) ? spanBlkMax : rem;
                                float fblk = (float)blk;
                                float iwB = iw + ddx_iw * fblk;
                                float wB = (ddx_iw == 0.0f) ? wA : ((gl_fabsf(iwB) > 1e-9f) ? (1.0f / iwB) : 1.0f);
                                float invBlk = g_invSteps[blk];
                                float s0B = s0 + ddx_s0 * fblk;
                                float t0B = t0 + ddx_t0 * fblk;
                                float u0B = s0B * wB, v0B = t0B * wB;
                                int32_t u16 = gl_ftoi_round(u0A * fw - bias);
                                int32_t v16 = gl_ftoi_round(v0A * fh - bias);
                                int32_t du16 = gl_ftoi_round((u0B - u0A) * invBlk * fw);
                                int32_t dv16 = gl_ftoi_round((v0B - v0A) * invBlk * fh);
                                if (canSpec) {
                                    if (canPerspBatch) {
                                        IGFXGL_MMX_SPAN_ITEM *it = &spanBatch[nSpanBatch++];
                                        it->cDst = cRow + cx;
                                        it->zDst = zRow + cx;
                                        it->len = blk;
                                        it->z6 = z6;
                                        it->u16 = (uint32_t)u16;
                                        it->v16 = (uint32_t)v16;
                                        it->du16 = (uint32_t)du16;
                                        it->dv16 = (uint32_t)dv16;
                                        it->fg16 = fg16;
                                        if (nSpanBatch >= IGFXGL_MMX_SPAN_BATCH_MAX) {
                                            if (fb->useSse2) {
                                                igfxgl_spans_flat_z2_sse2(&pTriCfg, spanBatch, nSpanBatch);
                                            } else {
                                                igfxgl_spans_flat_z2_mmx(&pTriCfg, spanBatch, nSpanBatch);
                                            }
                                            nSpanBatch = 0;
                                        }
                                        if (rem == blk) break;
                                        z6 += dz6 * blk;
                                        if (triHasFog) fg16 += dfg16 * blk;
                                        iw = iwB;
                                        s0 = s0B; t0 = t0B;
                                        u0A = u0B; v0A = v0B;
                                        cx += blk;
                                        rem -= blk;
                                        continue;
                                    }
                                    sp.cDst = cRow + cx;
                                    sp.zDst = zRow ? (zRow + cx) : NULL;
                                    sp.len = blk;
                                    sp.z6 = z6;
                                    sp.u16 = u16; sp.v16 = v16; sp.du16 = du16; sp.dv16 = dv16;
                                    sp.r16 = r16; sp.g16 = g16; sp.b16 = b16; sp.a16 = a16;
                                    sp.fg16 = fg16;
                                    if (fb->useMmx) {
                                        if (blendMode == 0 || blendMode == 6) {
                                            igfxgl_span_tex_opaque_mmx(&sp);
                                        } else if (blendMode == 7) {
                                            igfxgl_span_tex_blend7_mmx(&sp);
                                        } else if (blendMode == 1) {
                                            igfxgl_span_tex_blend1_mmx(&sp);
                                        } else {
                                            igfxgl_span_tex_blend_other_mmx(&sp);
                                        }
                                    } else if (blendMode == 0 || blendMode == 6) {
                                        gl_span_tex_opaque(&sp);
                                    } else if (blendMode == 7) {
                                        gl_span_tex_blend7(&sp);
                                    } else {
                                        gl_span_tex_blend1(&sp);
                                    }
                                    if (rem == blk) break;
                                    z6 += dz6 * blk;
                                    if (!isFlat) {
                                        r16 += dr16 * blk; g16 += dg16 * blk;
                                        b16 += db16 * blk; a16 += da16 * blk;
                                    }
                                    if (triHasFog) fg16 += dfg16 * blk;
                                } else {
                                    int k;
                                    for (k = 0; k < blk; k++) {
                                        int pxIdx = cx + k;
                                        if (dTest && zRow) {
                                            uint32_t zu = zSafe ? (uint32_t)(z6 >> 6)
                                                                : (uint32_t)gl_clampi(gl_ftoi_round(zStart + ddx_z * (float)pxIdx), 0, 0x00FFFFFF);
                                            if (!gl_cmp_func(st->depthFunc, zu, zRow[pxIdx])) {
                                                z6 += dz6;
                                                u16 += du16; v16 += dv16;
                                                if (!isFlat) { r16 += dr16; g16 += dg16; b16 += db16; a16 += da16; }
                                                if (triHasFog) fg16 += dfg16;
                                                continue;
                                            }
                                            if (dWrite) zRow[pxIdx] = zu;
                                        } else if (dWrite && zRow) {
                                            zRow[pxIdx] = zSafe ? (uint32_t)(z6 >> 6)
                                                                : (uint32_t)gl_clampi(gl_ftoi_round(zStart + ddx_z * (float)pxIdx), 0, 0x00FFFFFF);
                                        }
                                        {
                                            uint32_t tpx = isPow2Repeat
                                                ? (linear
                                                    ? gl_sample_bilerp_pow2(texPx, u16, v16, wMask, hMask, wShift)
                                                    : texPx[((((uint32_t)(v16 >> 16)) & hMask) << wShift) |
                                                            (((uint32_t)(u16 >> 16)) & wMask)])
                                                : gl_sample_tex_fast_int(lv, u16, v16, wrapS, wrapT, linear);
                                            if (!isReplace) {
                                                if (envMode == IGFXGL_MODULATE) {
                                                    if (isFlat) {
                                                        tpx = gl_modulate_rgba8_bgra(tpx, fR, fG, fB, fA);
                                                    } else if (cSafe) {
                                                        tpx = gl_modulate_rgba8_bgra(tpx,
                                                                                     (uint32_t)(r16 >> 16),
                                                                                     (uint32_t)(g16 >> 16),
                                                                                     (uint32_t)(b16 >> 16),
                                                                                     (uint32_t)(a16 >> 16));
                                                    } else {
                                                        tpx = gl_modulate_rgba8_bgra(tpx,
                                                                                     gl_clamp_c8(r16),
                                                                                     gl_clamp_c8(g16),
                                                                                     gl_clamp_c8(b16),
                                                                                     gl_clamp_c8(a16));
                                                    }
                                                } else {
                                                    uint32_t cr = isFlat ? fR : gl_clamp_c8(r16);
                                                    uint32_t cg = isFlat ? fG : gl_clamp_c8(g16);
                                                    uint32_t cb = isFlat ? fB : gl_clamp_c8(b16);
                                                    uint32_t ca = isFlat ? fA : gl_clamp_c8(a16);
                                                    gl_apply_texenv(envMode, tpx, &cr, &cg, &cb, &ca);
                                                    tpx = (ca << 24) | (cr << 16) | (cg << 8) | cb;
                                                }
                                            }
                                            if (triHasFog) {
                                                tpx = gl_apply_fog_swar(tpx, fogRB, fogG, gl_clamp_c8(fg16));
                                            }
                                            if (blendMode > 0) {
                                                tpx = gl_blend_fast_bgra(tpx, cRow[pxIdx], blendMode,
                                                                         st->blendSrc, st->blendDst);
                                            }
                                            cRow[pxIdx] = tpx;
                                        }
                                        z6 += dz6;
                                        u16 += du16; v16 += dv16;
                                        if (!isFlat) { r16 += dr16; g16 += dg16; b16 += db16; a16 += da16; }
                                        if (triHasFog) fg16 += dfg16;
                                    }
                                    if (rem == blk) break;
                                }
                                iw = iwB;
                                s0 = s0B; t0 = t0B;
                                u0A = u0B; v0A = v0B;
                                cx += blk;
                                rem -= blk;
                            }
                            continue;
                        }
                    }

                    gl_raster_tri_general_span(
                        st, fb, rowIdx, spanLen, zRow,
                        zStart, ddx_z, zSafe, z6, dz6,
                        (int)isFlat, flatPx,
                        r16, g16, b16, a16, dr16, dg16, db16, da16,
                        (int)triHasFog, fg, ddx_f, dfg16,
                        iw, ddx_iw,
                        s0, t0, ddx_s0, ddx_t0, ddy_t0,
                        s1, t1, ddx_s1, ddx_t1, ddy_t1);
                }
            }
        }
    }
    }
    if (nSpanBatch > 0) {
        if (fb->useSse2) {
            igfxgl_spans_flat_z2_sse2(&pTriCfg, spanBatch, nSpanBatch);
        } else {
            igfxgl_spans_flat_z2_mmx(&pTriCfg, spanBatch, nSpanBatch);
        }
    }
}

/* ---- Wireframe Line & Point Rasterizers (Band-Clipped, Pure Integer) ---- */

const float igfxgl_inv_steps[257] = {
    0.0f, 1.0f, 0.5f, 0.333333333f, 0.25f, 0.2f, 0.166666667f, 0.142857143f,
    0.125f, 0.111111111f, 0.1f, 0.0909090909f, 0.0833333333f, 0.0769230769f, 0.0714285714f, 0.0666666667f,
    0.0625f, 0.0588235294f, 0.0555555556f, 0.0526315789f, 0.05f, 0.0476190476f, 0.0454545455f, 0.0434782609f,
    0.0416666667f, 0.04f, 0.0384615385f, 0.037037037f, 0.0357142857f, 0.0344827586f, 0.0333333333f, 0.0322580645f,
    0.03125f, 0.0303030303f, 0.0294117647f, 0.0285714286f, 0.0277777778f, 0.027027027f, 0.0263157895f, 0.0256410256f,
    0.025f, 0.0243902439f, 0.0238095238f, 0.023255814f, 0.0227272727f, 0.0222222222f, 0.0217391304f, 0.0212765957f,
    0.0208333333f, 0.0204081633f, 0.02f, 0.0196078431f, 0.0192307692f, 0.0188679245f, 0.0185185185f, 0.0181818182f,
    0.0178571429f, 0.0175438596f, 0.0172413793f, 0.0169491525f, 0.0166666667f, 0.0163934426f, 0.0161290323f, 0.0158730159f,
    0.015625f, 0.0153846154f, 0.0151515152f, 0.0149253731f, 0.0147058824f, 0.0144927536f, 0.0142857143f, 0.014084507f,
    0.0138888889f, 0.0136986301f, 0.0135135135f, 0.0133333333f, 0.0131578947f, 0.012987013f, 0.0128205128f, 0.0126582278f,
    0.0125f, 0.012345679f, 0.012195122f, 0.0120481928f, 0.0119047619f, 0.0117647059f, 0.011627907f, 0.0114942529f,
    0.0113636364f, 0.0112359551f, 0.0111111111f, 0.010989011f, 0.0108695652f, 0.0107526882f, 0.0106382979f, 0.0105263158f,
    0.0104166667f, 0.0103092784f, 0.0102040816f, 0.0101010101f, 0.01f, 0.0099009901f, 0.00980392157f, 0.00970873786f,
    0.00961538462f, 0.00952380952f, 0.00943396226f, 0.00934579439f, 0.00925925926f, 0.00917431193f, 0.00909090909f, 0.00900900901f,
    0.00892857143f, 0.00884955752f, 0.00877192982f, 0.00869565217f, 0.00862068966f, 0.00854700855f, 0.00847457627f, 0.00840336134f,
    0.00833333333f, 0.00826446281f, 0.00819672131f, 0.0081300813f, 0.00806451613f, 0.008f, 0.00793650794f, 0.00787401575f,
    0.0078125f, 0.00775193798f, 0.00769230769f, 0.00763358779f, 0.00757575758f, 0.00751879699f, 0.00746268657f, 0.00740740741f,
    0.00735294118f, 0.00729927007f, 0.00724637681f, 0.0071942446f, 0.00714285714f, 0.00709219858f, 0.00704225352f, 0.00699300699f,
    0.00694444444f, 0.00689655172f, 0.00684931507f, 0.00680272109f, 0.00675675676f, 0.0067114094f, 0.00666666667f, 0.00662251656f,
    0.00657894737f, 0.00653594771f, 0.00649350649f, 0.0064516129f, 0.00641025641f, 0.00636942675f, 0.00632911392f, 0.00628930818f,
    0.00625f, 0.00621118012f, 0.00617283951f, 0.00613496933f, 0.00609756098f, 0.00606060606f, 0.00602409639f, 0.00598802395f,
    0.00595238095f, 0.00591715976f, 0.00588235294f, 0.00584795322f, 0.00581395349f, 0.00578034682f, 0.00574712644f, 0.00571428571f,
    0.00568181818f, 0.00564971751f, 0.00561797753f, 0.00558659218f, 0.00555555556f, 0.00552486188f, 0.00549450549f, 0.00546448087f,
    0.00543478261f, 0.00540540541f, 0.00537634409f, 0.00534759358f, 0.00531914894f, 0.00529100529f, 0.00526315789f, 0.00523560209f,
    0.00520833333f, 0.00518134715f, 0.00515463918f, 0.00512820513f, 0.00510204082f, 0.00507614213f, 0.00505050505f, 0.00502512563f,
    0.005f, 0.00497512438f, 0.00495049505f, 0.00492610837f, 0.00490196078f, 0.00487804878f, 0.00485436893f, 0.00483091787f,
    0.00480769231f, 0.004784689f, 0.00476190476f, 0.00473933649f, 0.00471698113f, 0.00469483568f, 0.0046728972f, 0.00465116279f,
    0.00462962963f, 0.00460829493f, 0.00458715596f, 0.00456621005f, 0.00454545455f, 0.00452488688f, 0.0045045045f, 0.00448430493f,
    0.00446428571f, 0.00444444444f, 0.00442477876f, 0.00440528634f, 0.00438596491f, 0.00436681223f, 0.00434782609f, 0.00432900433f,
    0.00431034483f, 0.00429184549f, 0.00427350427f, 0.00425531915f, 0.00423728814f, 0.00421940928f, 0.00420168067f, 0.00418410042f,
    0.00416666667f, 0.00414937759f, 0.0041322314f, 0.00411522634f, 0.00409836066f, 0.00408163265f, 0.00406504065f, 0.004048583f,
    0.00403225806f, 0.00401606426f, 0.004f, 0.00398406375f, 0.00396825397f, 0.00395256917f, 0.00393700787f, 0.00392156863f,
    0.00390625f
};

#define g_inv16 igfxgl_inv16
const int32_t igfxgl_inv16[257] = {
    0, 65536, 32768, 21845, 16384, 13107, 10922, 9362, 8192, 7281, 6553, 5957, 5461, 5041, 4681, 4369,
    4096, 3855, 3640, 3449, 3276, 3120, 2978, 2849, 2730, 2621, 2520, 2427, 2340, 2259, 2184, 2114,
    2048, 1985, 1927, 1872, 1820, 1771, 1724, 1680, 1638, 1598, 1560, 1524, 1489, 1456, 1424, 1394,
    1365, 1337, 1310, 1285, 1260, 1236, 1213, 1191, 1170, 1149, 1129, 1110, 1092, 1074, 1057, 1040,
    1024, 1008, 992, 978, 963, 949, 936, 923, 910, 897, 885, 873, 862, 851, 840, 829,
    819, 809, 799, 789, 780, 771, 762, 753, 744, 736, 728, 720, 712, 704, 697, 689,
    682, 675, 668, 661, 655, 648, 642, 636, 630, 624, 618, 612, 606, 601, 595, 590,
    585, 579, 574, 569, 564, 560, 555, 550, 546, 541, 537, 532, 528, 524, 520, 516,
    512, 508, 504, 500, 496, 492, 489, 485, 481, 478, 474, 471, 468, 464, 461, 458,
    455, 451, 448, 445, 442, 439, 436, 434, 431, 428, 425, 422, 420, 417, 414, 412,
    409, 407, 404, 402, 399, 397, 394, 392, 390, 387, 385, 383, 381, 378, 376, 374,
    372, 370, 368, 366, 364, 362, 360, 358, 356, 354, 352, 350, 348, 346, 344, 343,
    341, 339, 337, 336, 334, 332, 330, 329, 327, 326, 324, 322, 321, 319, 318, 316,
    315, 313, 312, 310, 309, 307, 306, 304, 303, 302, 300, 299, 297, 296, 295, 293,
    292, 291, 289, 288, 287, 286, 284, 283, 282, 281, 280, 278, 277, 276, 275, 274,
    273, 271, 270, 269, 268, 267, 266, 265, 264, 263, 262, 261, 260, 259, 258, 257,
    256
};

#define GL_LINE_STEP_ROW() do { \
    yf += ady; \
    { \
        uint32_t _c = yf >> 16; \
        yf &= 0xFFFFu; \
        rowOff += (int32_t)(((0u - (_c & 1u)) & (uint32_t)rowStep) + \
                            ((0u - (_c >> 1)) & (uint32_t)rowStep2)); \
    } \
} while (0)

static void gl_line_run_flat_inbounds(
    uint32_t *cBuf, uint32_t *zBuf, int32_t w,
    int32_t x16, int32_t y16, int32_t dx16, int32_t dy16,
    int32_t count, int32_t yStartPx,
    int64_t z6, int64_t dz6, int32_t z6_32, int32_t dz6_32,
    int zSafe, uint32_t dTest, uint32_t dWrite, uint16_t depthFunc,
    uint32_t flatPx)
{
    int32_t i;
    int32_t rowOff = yStartPx * w;
    int32_t rowStep = (dy16 >= 0) ? w : -w;
    int32_t rowStep2 = rowStep + rowStep;
    uint32_t yf = (dy16 >= 0) ? (uint32_t)(y16 & 0xFFFF) : (65535u - (uint32_t)(y16 & 0xFFFF));
    uint32_t ady = (uint32_t)((dy16 >= 0) ? dy16 : -dy16);
    if (!dTest || !zBuf) {
        if (!dWrite || !zBuf) {
            for (i = 0; i <= count; i++) {
                cBuf[rowOff + (x16 >> 16)] = flatPx;
                x16 += dx16;
                GL_LINE_STEP_ROW();
            }
        } else if (zSafe) {
            for (i = 0; i <= count; i++) {
                int idx = rowOff + (x16 >> 16);
                zBuf[idx] = (uint32_t)(z6_32 >> 6);
                cBuf[idx] = flatPx;
                x16 += dx16; z6_32 += dz6_32;
                GL_LINE_STEP_ROW();
            }
        } else {
            for (i = 0; i <= count; i++) {
                int idx = rowOff + (x16 >> 16);
                zBuf[idx] = gl_clamp_z24((int32_t)z6);
                cBuf[idx] = flatPx;
                x16 += dx16; z6 += dz6;
                GL_LINE_STEP_ROW();
            }
        }
        return;
    }
    if (dWrite && zSafe && depthFunc == IGFXGL_LESS) {
        for (i = 0; i <= count; i++) {
            int idx = rowOff + (x16 >> 16);
            uint32_t zu = (uint32_t)(z6_32 >> 6);
            if (zu < zBuf[idx]) {
                zBuf[idx] = zu;
                cBuf[idx] = flatPx;
            }
            x16 += dx16; z6_32 += dz6_32;
            GL_LINE_STEP_ROW();
        }
        return;
    }
    if (dWrite && zSafe && depthFunc == IGFXGL_LEQUAL) {
        for (i = 0; i <= count; i++) {
            int idx = rowOff + (x16 >> 16);
            uint32_t zu = (uint32_t)(z6_32 >> 6);
            if (zu <= zBuf[idx]) {
                zBuf[idx] = zu;
                cBuf[idx] = flatPx;
            }
            x16 += dx16; z6_32 += dz6_32;
            GL_LINE_STEP_ROW();
        }
        return;
    }
    if (!dWrite && zSafe && depthFunc == IGFXGL_LESS) {
        for (i = 0; i <= count; i++) {
            int idx = rowOff + (x16 >> 16);
            if ((uint32_t)(z6_32 >> 6) < zBuf[idx]) {
                cBuf[idx] = flatPx;
            }
            x16 += dx16; z6_32 += dz6_32;
            GL_LINE_STEP_ROW();
        }
        return;
    }
    if (!dWrite && zSafe && depthFunc == IGFXGL_LEQUAL) {
        for (i = 0; i <= count; i++) {
            int idx = rowOff + (x16 >> 16);
            if ((uint32_t)(z6_32 >> 6) <= zBuf[idx]) {
                cBuf[idx] = flatPx;
            }
            x16 += dx16; z6_32 += dz6_32;
            GL_LINE_STEP_ROW();
        }
        return;
    }
    for (i = 0; i <= count; i++) {
        int idx = rowOff + (x16 >> 16);
        uint32_t zu = zSafe ? (uint32_t)(z6_32 >> 6) : gl_clamp_z24((int32_t)z6);
        if (gl_cmp_func(depthFunc, zu, zBuf[idx])) {
            if (dWrite) zBuf[idx] = zu;
            cBuf[idx] = flatPx;
        }
        x16 += dx16; z6_32 += dz6_32; z6 += dz6;
        GL_LINE_STEP_ROW();
    }
}

static void gl_line_run_smooth_inbounds(
    uint32_t *cBuf, uint32_t *zBuf, int32_t w,
    int32_t x16, int32_t y16, int32_t dx16, int32_t dy16,
    int32_t count, int32_t yStartPx,
    int64_t z6, int64_t dz6, int32_t z6_32, int32_t dz6_32,
    int32_t r16, int32_t g16, int32_t b16, int32_t a16,
    int32_t dr16, int32_t dg16, int32_t db16, int32_t da16,
    int zSafe, uint32_t dTest, uint32_t dWrite, uint16_t depthFunc)
{
    int32_t i;
    int32_t rowOff = yStartPx * w;
    int32_t rowStep = (dy16 >= 0) ? w : -w;
    int32_t rowStep2 = rowStep + rowStep;
    uint32_t yf = (dy16 >= 0) ? (uint32_t)(y16 & 0xFFFF) : (65535u - (uint32_t)(y16 & 0xFFFF));
    uint32_t ady = (uint32_t)((dy16 >= 0) ? dy16 : -dy16);
    if (!dTest || !zBuf) {
        for (i = 0; i <= count; i++) {
            int idx = rowOff + (x16 >> 16);
            if (dWrite && zBuf) {
                zBuf[idx] = zSafe ? (uint32_t)(z6_32 >> 6) : gl_clamp_z24((int32_t)z6);
                z6_32 += dz6_32; z6 += dz6;
            }
            cBuf[idx] = gl_pack_c16(r16, g16, b16, a16);
            x16 += dx16;
            r16 += dr16; g16 += dg16; b16 += db16; a16 += da16;
            GL_LINE_STEP_ROW();
        }
        return;
    }
    if (dWrite && zSafe && depthFunc == IGFXGL_LESS) {
        for (i = 0; i <= count; i++) {
            int idx = rowOff + (x16 >> 16);
            uint32_t zu = (uint32_t)(z6_32 >> 6);
            if (zu < zBuf[idx]) {
                zBuf[idx] = zu;
                cBuf[idx] = gl_pack_c16(r16, g16, b16, a16);
            }
            x16 += dx16; z6_32 += dz6_32;
            r16 += dr16; g16 += dg16; b16 += db16; a16 += da16;
            GL_LINE_STEP_ROW();
        }
        return;
    }
    if (dWrite && zSafe && depthFunc == IGFXGL_LEQUAL) {
        for (i = 0; i <= count; i++) {
            int idx = rowOff + (x16 >> 16);
            uint32_t zu = (uint32_t)(z6_32 >> 6);
            if (zu <= zBuf[idx]) {
                zBuf[idx] = zu;
                cBuf[idx] = gl_pack_c16(r16, g16, b16, a16);
            }
            x16 += dx16; z6_32 += dz6_32;
            r16 += dr16; g16 += dg16; b16 += db16; a16 += da16;
            GL_LINE_STEP_ROW();
        }
        return;
    }
    if (!dWrite && zSafe && depthFunc == IGFXGL_LESS) {
        for (i = 0; i <= count; i++) {
            int idx = rowOff + (x16 >> 16);
            if ((uint32_t)(z6_32 >> 6) < zBuf[idx]) {
                cBuf[idx] = gl_pack_c16(r16, g16, b16, a16);
            }
            x16 += dx16; z6_32 += dz6_32;
            r16 += dr16; g16 += dg16; b16 += db16; a16 += da16;
            GL_LINE_STEP_ROW();
        }
        return;
    }
    if (!dWrite && zSafe && depthFunc == IGFXGL_LEQUAL) {
        for (i = 0; i <= count; i++) {
            int idx = rowOff + (x16 >> 16);
            if ((uint32_t)(z6_32 >> 6) <= zBuf[idx]) {
                cBuf[idx] = gl_pack_c16(r16, g16, b16, a16);
            }
            x16 += dx16; z6_32 += dz6_32;
            r16 += dr16; g16 += dg16; b16 += db16; a16 += da16;
            GL_LINE_STEP_ROW();
        }
        return;
    }
    for (i = 0; i <= count; i++) {
        int idx = rowOff + (x16 >> 16);
        uint32_t zu = zSafe ? (uint32_t)(z6_32 >> 6) : gl_clamp_z24((int32_t)z6);
        if (gl_cmp_func(depthFunc, zu, zBuf[idx])) {
            if (dWrite) zBuf[idx] = zu;
            cBuf[idx] = gl_pack_c16(r16, g16, b16, a16);
        }
        x16 += dx16; z6_32 += dz6_32; z6 += dz6;
        r16 += dr16; g16 += dg16; b16 += db16; a16 += da16;
        GL_LINE_STEP_ROW();
    }
}

static void gl_raster_line_verts(
    const IGFXGL_SCR_VERT *a,
    const IGFXGL_SCR_VERT *b,
    const IGFXGL_PRIM_STATE *st,
    IGFXGL_FB *fb,
    int32_t clipL, int32_t clipT, int32_t clipR, int32_t clipB)
{
    float dx, dy, fMinY, fMaxY, fMinX, fMaxX;
    int steps;
    const uint32_t flags = st->flags;
    const uint32_t dTest = flags & IGFXGL_PF_DEPTH_TEST;
    const uint32_t dWrite = flags & IGFXGL_PF_DEPTH_WRITE;
    uint32_t colA = a->color, colB = b->color;
    const uint32_t isOpaque = !(flags & (IGFXGL_PF_BLEND | IGFXGL_PF_ALPHA_TEST |
                                         IGFXGL_PF_STENCIL_TEST)) &&
                              (flags & IGFXGL_PF_COLOR_MASK_ALL) && (fb->color != NULL);
    int sameCol;

    fMinY = (float)clipT - 1.0f;
    fMaxY = (float)clipB + 1.0f;
    if ((a->sy < fMinY && b->sy < fMinY) || (a->sy > fMaxY && b->sy > fMaxY)) {
        return;
    }
    fMinX = (float)clipL - 1.0f;
    fMaxX = (float)clipR + 1.0f;
    if ((a->sx < fMinX && b->sx < fMinX) || (a->sx > fMaxX && b->sx > fMaxX)) {
        return;
    }

    if (flags & IGFXGL_PF_FOG) {
        colA = gl_apply_fog_bgra(colA, st->fogColor, a->fog);
        colB = gl_apply_fog_bgra(colB, st->fogColor, b->fog);
    }
    sameCol = (flags & IGFXGL_PF_FLAT) || (colA == colB);

    dx = b->sx - a->sx;
    dy = b->sy - a->sy;
    steps = gl_ftoi_round(gl_maxf(gl_fabsf(dx), gl_fabsf(dy)));

    if (steps <= 0) {
        int px = gl_floori(a->sx), py = gl_floori(a->sy);
        if (px >= clipL && px < clipR && py >= clipT && py < clipB) {
            uint32_t zu = (uint32_t)gl_clampi(gl_ftoi_round(a->sz), 0, 0x00FFFFFF);
            uint32_t c = colB;
            gl_write_pixel(fb, st, py * fb->width + px, zu,
                           (c >> 16) & 0xFFu, (c >> 8) & 0xFFu, c & 0xFFu, (c >> 24) & 0xFFu);
        }
        return;
    }
    if (steps > 8192) steps = 8192;
    {
        float inv = (steps <= 256) ? g_invSteps[steps] : (1.0f / (float)steps);
        int32_t x16 = gl_ftoi_round(a->sx * 65536.0f);
        int32_t y16 = gl_ftoi_round(a->sy * 65536.0f);
        int32_t dx16 = gl_ftoi_round(dx * inv * 65536.0f);
        int32_t dy16 = gl_ftoi_round(dy * inv * 65536.0f);
        int64_t iStart = 0, iEnd = (int64_t)steps;
        int64_t z6 = 0, dz6 = 0;
        int32_t z6_32 = 0, dz6_32 = 0;
        int needZ = (dTest || dWrite) && (fb->depth != NULL);
        int zSafe = needZ && (a->sz >= 0.0f && a->sz <= 16777215.0f &&
                              b->sz >= 0.0f && b->sz <= 16777215.0f);
        int32_t xStartPx, yStartPx, xEndPx, yEndPx;
        int xSafe, ySafe;
        int32_t i, count;

        /* Fast-skip 64-bit Y clip when both endpoints have a 1px margin inside band */
        if (!(a->sy >= (float)(clipT + 1) && a->sy <= (float)(clipB - 2) &&
              b->sy >= (float)(clipT + 1) && b->sy <= (float)(clipB - 2))) {
            int64_t loY = (int64_t)clipT * 65536;
            int64_t hiY = (int64_t)clipB * 65536 - 1;
            int64_t yEnd16 = (int64_t)y16 + (int64_t)steps * (int64_t)dy16;
            if (!((int64_t)y16 >= loY && (int64_t)y16 <= hiY &&
                  yEnd16 >= loY && yEnd16 <= hiY)) {
                if (dy16 == 0) {
                    if ((int64_t)y16 < loY || (int64_t)y16 > hiY) return;
                } else if (dy16 > 0) {
                    int64_t t0 = gl_div_ceil_i64(loY - (int64_t)y16, (int64_t)dy16);
                    int64_t t1 = gl_div_floor_i64(hiY - (int64_t)y16, (int64_t)dy16);
                    if (t0 > iStart) iStart = t0;
                    if (t1 < iEnd) iEnd = t1;
                } else {
                    int64_t pdy = -(int64_t)dy16;
                    int64_t t0 = gl_div_ceil_i64((int64_t)y16 - hiY, pdy);
                    int64_t t1 = gl_div_floor_i64((int64_t)y16 - loY, pdy);
                    if (t0 > iStart) iStart = t0;
                    if (t1 < iEnd) iEnd = t1;
                }
                if (iStart > iEnd) return;
            }
        }

        /* Fast-skip 64-bit X clip when both endpoints have a 1px margin inside clip */
        if (!(a->sx >= (float)(clipL + 1) && a->sx <= (float)(clipR - 2) &&
              b->sx >= (float)(clipL + 1) && b->sx <= (float)(clipR - 2))) {
            int64_t loX = (int64_t)clipL * 65536;
            int64_t hiX = (int64_t)clipR * 65536 - 1;
            int64_t xEnd16 = (int64_t)x16 + (int64_t)steps * (int64_t)dx16;
            if (!((int64_t)x16 >= loX && (int64_t)x16 <= hiX &&
                  xEnd16 >= loX && xEnd16 <= hiX)) {
                if (dx16 == 0) {
                    if ((int64_t)x16 < loX || (int64_t)x16 > hiX) return;
                } else if (dx16 > 0) {
                    int64_t t0 = gl_div_ceil_i64(loX - (int64_t)x16, (int64_t)dx16);
                    int64_t t1 = gl_div_floor_i64(hiX - (int64_t)x16, (int64_t)dx16);
                    if (t0 > iStart) iStart = t0;
                    if (t1 < iEnd) iEnd = t1;
                } else {
                    int64_t pdx = -(int64_t)dx16;
                    int64_t t0 = gl_div_ceil_i64((int64_t)x16 - hiX, pdx);
                    int64_t t1 = gl_div_floor_i64((int64_t)x16 - loX, pdx);
                    if (t0 > iStart) iStart = t0;
                    if (t1 < iEnd) iEnd = t1;
                }
                if (iStart > iEnd) return;
            }
        }

        x16 += (int32_t)(iStart * (int64_t)dx16);
        y16 += (int32_t)(iStart * (int64_t)dy16);
        count = (int32_t)(iEnd - iStart);
        xStartPx = x16 >> 16;
        yStartPx = y16 >> 16;
        xEndPx = (int32_t)(((int64_t)x16 + (int64_t)count * (int64_t)dx16) >> 16);
        yEndPx = (int32_t)(((int64_t)y16 + (int64_t)count * (int64_t)dy16) >> 16);
        xSafe = (xStartPx >= clipL && xStartPx < clipR && xEndPx >= clipL && xEndPx < clipR);
        ySafe = (yStartPx >= clipT && yStartPx < clipB && yEndPx >= clipT && yEndPx < clipB);

        if (needZ) {
            if (zSafe) {
                int64_t zBase = (int64_t)gl_ftoi_round(a->sz * 64.0f) + 32;
                int64_t dzL = (int64_t)gl_ftoi_round((b->sz - a->sz) * inv * 64.0f);
                z6 = zBase + iStart * dzL;
                dz6 = dzL;
                {
                    int64_t zEnd = z6 + (int64_t)count * dzL;
                    if (z6 >= 0 && z6 <= 0x3FFFFFFF && zEnd >= 0 && zEnd <= 0x3FFFFFFF &&
                        dzL >= -0x1FFFFFFF && dzL <= 0x1FFFFFFF) {
                        z6_32 = (int32_t)z6;
                        dz6_32 = (int32_t)dzL;
                    } else {
                        zSafe = 0;
                    }
                }
            } else {
                z6 = gl_dtoi64_round((double)a->sz * 64.0) + 32;
                dz6 = gl_dtoi64_round(((double)b->sz - (double)a->sz) * (double)inv * 64.0);
                z6 += iStart * dz6;
            }
        }

        /* Fast opaque flat line inner loop */
        if (isOpaque && sameCol) {
            uint32_t flatPx = colB;
            int32_t w = fb->width;
            uint32_t *cBuf = fb->color;
            uint32_t *zBuf = fb->depth;

            /* Zero-mul, zero-clip-branch fast path for in-bounds lines */
            if (xSafe && ySafe && dy16 >= -131071 && dy16 <= 131071) {
                gl_line_run_flat_inbounds(cBuf, zBuf, w, x16, y16, dx16, dy16,
                                          count, yStartPx, z6, dz6, z6_32, dz6_32,
                                          zSafe, dTest, dWrite, st->depthFunc, flatPx);
                return;
            }

            if (!dTest || !zBuf) {
                if (!dWrite || !zBuf) {
                    for (i = 0; i <= count; i++) {
                        int px = x16 >> 16, py = y16 >> 16;
                        if (px >= clipL && px < clipR && py >= clipT && py < clipB) {
                            cBuf[py * w + px] = flatPx;
                        }
                        x16 += dx16; y16 += dy16;
                    }
                } else {
                    for (i = 0; i <= count; i++) {
                        int px = x16 >> 16, py = y16 >> 16;
                        if (px >= clipL && px < clipR && py >= clipT && py < clipB) {
                            int idx = py * w + px;
                            zBuf[idx] = gl_clamp_z24((int32_t)z6);
                            cBuf[idx] = flatPx;
                        }
                        x16 += dx16; y16 += dy16; z6 += dz6;
                    }
                }
                return;
            }
            if (dWrite && st->depthFunc == IGFXGL_LESS) {
                for (i = 0; i <= count; i++) {
                    int px = x16 >> 16, py = y16 >> 16;
                    if (px >= clipL && px < clipR && py >= clipT && py < clipB) {
                        int idx = py * w + px;
                        uint32_t zu = gl_clamp_z24((int32_t)z6);
                        if (zu < zBuf[idx]) {
                            zBuf[idx] = zu;
                            cBuf[idx] = flatPx;
                        }
                    }
                    x16 += dx16; y16 += dy16; z6 += dz6;
                }
                return;
            }
            for (i = 0; i <= count; i++) {
                int px = x16 >> 16, py = y16 >> 16;
                if (px >= clipL && px < clipR && py >= clipT && py < clipB) {
                    int idx = py * w + px;
                    uint32_t zu = gl_clamp_z24((int32_t)z6);
                    if (gl_cmp_func(st->depthFunc, zu, zBuf[idx])) {
                        if (dWrite) zBuf[idx] = zu;
                        cBuf[idx] = flatPx;
                    }
                }
                x16 += dx16; y16 += dy16; z6 += dz6;
            }
            return;
        }

        {
            uint32_t cA = sameCol ? colB : colA;
            uint32_t cB = colB;
            int32_t rA = (int32_t)((cA >> 16) & 0xFFu);
            int32_t gA = (int32_t)((cA >>  8) & 0xFFu);
            int32_t bA = (int32_t)( cA        & 0xFFu);
            int32_t aA = (int32_t)((cA >> 24) & 0xFFu);
            int32_t r16 = (rA << 16) + 32768;
            int32_t g16 = (gA << 16) + 32768;
            int32_t b16 = (bA << 16) + 32768;
            int32_t a16 = (aA << 16) + 32768;
            int32_t dr16 = 0, dg16 = 0, db16 = 0, da16 = 0;
            int cSafe;

            if (!sameCol) {
                if (steps <= 256) {
                    int32_t inv16 = g_inv16[steps];
                    dr16 = ((int32_t)((cB >> 16) & 0xFFu) - rA) * inv16;
                    dg16 = ((int32_t)((cB >>  8) & 0xFFu) - gA) * inv16;
                    db16 = ((int32_t)( cB        & 0xFFu) - bA) * inv16;
                    da16 = ((int32_t)((cB >> 24) & 0xFFu) - aA) * inv16;
                } else {
                    dr16 = gl_ftoi_round((float)((int32_t)((cB >> 16) & 0xFFu) - rA) * inv * 65536.0f);
                    dg16 = gl_ftoi_round((float)((int32_t)((cB >>  8) & 0xFFu) - gA) * inv * 65536.0f);
                    db16 = gl_ftoi_round((float)((int32_t)( cB        & 0xFFu) - bA) * inv * 65536.0f);
                    da16 = gl_ftoi_round((float)((int32_t)((cB >> 24) & 0xFFu) - aA) * inv * 65536.0f);
                }
            }

            r16 += (int32_t)(iStart * (int64_t)dr16);
            g16 += (int32_t)(iStart * (int64_t)dg16);
            b16 += (int32_t)(iStart * (int64_t)db16);
            a16 += (int32_t)(iStart * (int64_t)da16);

            if (steps <= 256) {
                cSafe = 1;
            } else {
                int32_t rE = r16 + (int32_t)((int64_t)count * (int64_t)dr16);
                int32_t gE = g16 + (int32_t)((int64_t)count * (int64_t)dg16);
                int32_t bE = b16 + (int32_t)((int64_t)count * (int64_t)db16);
                int32_t aE = a16 + (int32_t)((int64_t)count * (int64_t)da16);
                cSafe = (r16 >= 0 && r16 < 0x01000000 && rE >= 0 && rE < 0x01000000 &&
                         g16 >= 0 && g16 < 0x01000000 && gE >= 0 && gE < 0x01000000 &&
                         b16 >= 0 && b16 < 0x01000000 && bE >= 0 && bE < 0x01000000 &&
                         a16 >= 0 && a16 < 0x01000000 && aE >= 0 && aE < 0x01000000);
            }

            /* Fast opaque smooth line inner loop */
            if (isOpaque) {
                int32_t w = fb->width;
                uint32_t *cBuf = fb->color;
                uint32_t *zBuf = fb->depth;
                if (xSafe && ySafe && cSafe && dy16 >= -131071 && dy16 <= 131071) {
                    gl_line_run_smooth_inbounds(cBuf, zBuf, w, x16, y16, dx16, dy16,
                                                count, yStartPx, z6, dz6, z6_32, dz6_32,
                                                r16, g16, b16, a16, dr16, dg16, db16, da16,
                                                zSafe, dTest, dWrite, st->depthFunc);
                    return;
                }
                if (!dTest || !zBuf) {
                    for (i = 0; i <= count; i++) {
                        int px = x16 >> 16, py = y16 >> 16;
                        if (px >= clipL && px < clipR && py >= clipT && py < clipB) {
                            int idx = py * w + px;
                            if (dWrite && zBuf) zBuf[idx] = gl_clamp_z24((int32_t)z6);
                            cBuf[idx] = gl_pack_bgra((uint8_t)gl_clamp_c8(r16), (uint8_t)gl_clamp_c8(g16),
                                                     (uint8_t)gl_clamp_c8(b16), (uint8_t)gl_clamp_c8(a16));
                        }
                        x16 += dx16; y16 += dy16; z6 += dz6;
                        r16 += dr16; g16 += dg16; b16 += db16; a16 += da16;
                    }
                    return;
                }
                if (dWrite && st->depthFunc == IGFXGL_LESS) {
                    for (i = 0; i <= count; i++) {
                        int px = x16 >> 16, py = y16 >> 16;
                        if (px >= clipL && px < clipR && py >= clipT && py < clipB) {
                            int idx = py * w + px;
                            uint32_t zu = gl_clamp_z24((int32_t)z6);
                            if (zu < zBuf[idx]) {
                                zBuf[idx] = zu;
                                cBuf[idx] = gl_pack_bgra((uint8_t)gl_clamp_c8(r16), (uint8_t)gl_clamp_c8(g16),
                                                         (uint8_t)gl_clamp_c8(b16), (uint8_t)gl_clamp_c8(a16));
                            }
                        }
                        x16 += dx16; y16 += dy16; z6 += dz6;
                        r16 += dr16; g16 += dg16; b16 += db16; a16 += da16;
                    }
                    return;
                }
            }

            for (i = 0; i <= count; i++) {
                int px = x16 >> 16, py = y16 >> 16;
                if (px >= clipL && px < clipR && py >= clipT && py < clipB) {
                    uint32_t zu = needZ ? gl_clamp_z24((int32_t)z6) : 0u;
                    gl_write_pixel(fb, st, py * fb->width + px, zu,
                                   gl_clamp_c8(r16), gl_clamp_c8(g16),
                                   gl_clamp_c8(b16), gl_clamp_c8(a16));
                }
                x16 += dx16; y16 += dy16; z6 += dz6;
                r16 += dr16; g16 += dg16; b16 += db16; a16 += da16;
            }
        }
    }
}

static void gl_raster_point_band(
    const IGFXGL_PRIM *pr,
    const IGFXGL_PRIM_STATE *st,
    IGFXGL_FB *fb,
    int32_t clipL, int32_t clipT, int32_t clipR, int32_t clipB)
{
    const IGFXGL_SCR_VERT *v = &pr->v[0];
    int sz = gl_ftoi_round(pr->size);
    int half, x0, y0, x1, y1, y, x;
    uint32_t zu, ir, ig, ib, ia;
    if (sz < 1) sz = 1;
    half = sz >> 1;
    x0 = gl_floori(v->sx) - half;
    y0 = gl_floori(v->sy) - half;
    x1 = x0 + sz;
    y1 = y0 + sz;
    if (x0 < clipL) x0 = clipL;
    if (y0 < clipT) y0 = clipT;
    if (x1 > clipR) x1 = clipR;
    if (y1 > clipB) y1 = clipB;
    zu = (uint32_t)gl_clampi(gl_ftoi_round(v->sz), 0, 0x00FFFFFF);
    ir = (v->color >> 16) & 0xFFu;
    ig = (v->color >>  8) & 0xFFu;
    ib =  v->color        & 0xFFu;
    ia = (v->color >> 24) & 0xFFu;
    for (y = y0; y < y1; y++) {
        for (x = x0; x < x1; x++) {
            gl_write_pixel(fb, st, y * fb->width + x, zu, ir, ig, ib, ia);
        }
    }
}

/* ---- Band & Multi-Band Dispatch ----------------------------------------- */

static __inline void gl_dispatch_prim_band(
    const IGFXGL_PRIM *pr,
    const IGFXGL_PRIM_STATE *st,
    IGFXGL_FB *fb,
    int32_t clipL, int32_t clipT, int32_t clipR, int32_t clipB,
    IGFXGL_STRIP_STATS *stats,
    IGFXGL_MMX_TRI *triQ,
    int *triQCount)
{
    if (pr->kind == IGFXGL_PRIM_TRI) {
        gl_raster_tri_band(pr, st, fb, clipL, clipT, clipR, clipB, stats, triQ, triQCount);
    } else if (pr->kind == IGFXGL_PRIM_WIRE_TRI) {
        float fMinY = (float)clipT - 1.0f;
        float fMaxY = (float)clipB + 1.0f;
        gl_flush_mmx_tri_q(triQ, triQCount, stats);
        if (!((pr->v[0].sy < fMinY && pr->v[1].sy < fMinY) ||
              (pr->v[0].sy > fMaxY && pr->v[1].sy > fMaxY))) {
            gl_raster_line_verts(&pr->v[0], &pr->v[1], st, fb, clipL, clipT, clipR, clipB);
        }
        if (!((pr->v[1].sy < fMinY && pr->v[2].sy < fMinY) ||
              (pr->v[1].sy > fMaxY && pr->v[2].sy > fMaxY))) {
            gl_raster_line_verts(&pr->v[1], &pr->v[2], st, fb, clipL, clipT, clipR, clipB);
        }
        if (!((pr->v[2].sy < fMinY && pr->v[0].sy < fMinY) ||
              (pr->v[2].sy > fMaxY && pr->v[0].sy > fMaxY))) {
            gl_raster_line_verts(&pr->v[2], &pr->v[0], st, fb, clipL, clipT, clipR, clipB);
        }
    } else if (pr->kind == IGFXGL_PRIM_LINE) {
        gl_flush_mmx_tri_q(triQ, triQCount, stats);
        gl_raster_line_verts(&pr->v[0], &pr->v[1], st, fb, clipL, clipT, clipR, clipB);
    } else {
        gl_flush_mmx_tri_q(triQ, triQCount, stats);
        gl_raster_point_band(pr, st, fb, clipL, clipT, clipR, clipB);
    }
}

void igfxgl_pipeline_build_bins(
    IGFXGL_PIPELINE *p,
    int32_t          yStart,
    int32_t          yEnd,
    int32_t          stripH)
{
    uint32_t counts[IGFXGL_MAX_STRIPS];
    uint32_t cursor[IGFXGL_MAX_STRIPS];
    int32_t numStrips, s;
    uint32_t i, total = 0u;
    int shift = 0;

    if (!p) return;
    p->binValid = 0;
    if (!p->primBounds || p->primCount == 0u || p->primCount > 65535u ||
        yStart >= yEnd || stripH <= 0) {
        return;
    }

    numStrips = (yEnd - yStart + stripH - 1) / stripH;
    if (numStrips > (int32_t)IGFXGL_MAX_STRIPS) {
        stripH = (yEnd - yStart + (int32_t)IGFXGL_MAX_STRIPS - 1) / (int32_t)IGFXGL_MAX_STRIPS;
        numStrips = (yEnd - yStart + stripH - 1) / stripH;
    }
    if (numStrips <= 0) return;
    if (stripH == 64) shift = 6;
    else if (stripH == 32) shift = 5;

    for (s = 0; s < numStrips; s++) {
        counts[s] = 0u;
        cursor[s] = 0u;
    }

    for (i = 0u; i < p->primCount; i++) {
        uint32_t bnd = p->primBounds[i];
        int32_t mn = (int16_t)(bnd & 0xFFFFu);
        int32_t mx = (int16_t)(bnd >> 16);
        int32_t s0, s1;
        if (mx <= yStart || mn >= yEnd) continue;
        if (mn < yStart) mn = yStart;
        if (mx > yEnd) mx = yEnd;
        if (shift != 0) {
            s0 = (mn - yStart) >> shift;
            s1 = (mx - 1 - yStart) >> shift;
        } else {
            s0 = (mn - yStart) / stripH;
            s1 = (mx - 1 - yStart) / stripH;
        }
        if (s0 < 0) s0 = 0;
        if (s1 >= numStrips) s1 = numStrips - 1;
        if (__builtin_expect(s0 == s1, 1)) {
            counts[s0]++;
        } else {
            for (s = s0; s <= s1; s++) counts[s]++;
        }
    }

    p->binOffset[0] = 0u;
    for (s = 0; s < numStrips; s++) {
        cursor[s] = total;
        total += counts[s];
        p->binOffset[s + 1] = total;
    }

    if (total == 0u) {
        p->binNumStrips = numStrips;
        p->binYStart = yStart;
        p->binStripH = stripH;
        p->binValid = 1;
        return;
    }

    if (!igfxgl_pipeline_ensure_bins(p, total)) {
        return;
    }

    for (i = 0u; i < p->primCount; i++) {
        uint32_t bnd = p->primBounds[i];
        int32_t mn = (int16_t)(bnd & 0xFFFFu);
        int32_t mx = (int16_t)(bnd >> 16);
        int32_t s0, s1;
        if (mx <= yStart || mn >= yEnd) continue;
        if (mn < yStart) mn = yStart;
        if (mx > yEnd) mx = yEnd;
        if (shift != 0) {
            s0 = (mn - yStart) >> shift;
            s1 = (mx - 1 - yStart) >> shift;
        } else {
            s0 = (mn - yStart) / stripH;
            s1 = (mx - 1 - yStart) / stripH;
        }
        if (s0 < 0) s0 = 0;
        if (s1 >= numStrips) s1 = numStrips - 1;
        if (__builtin_expect(s0 == s1, 1)) {
            p->binIdx[cursor[s0]++] = (uint16_t)i;
        } else {
            for (s = s0; s <= s1; s++) {
                p->binIdx[cursor[s]++] = (uint16_t)i;
            }
        }
    }

    p->binNumStrips = numStrips;
    p->binYStart = yStart;
    p->binStripH = stripH;
    p->binValid = 1;
}

#define GL_PRE_FN_NAME igfxgl_pre_setup_tris_range
#define GL_PRE_FTOI(x) gl_ftoi_round(x)
#define GL_PRE_FLOORI(x) gl_floori(x)
#define GL_PRE_FABSF(x) gl_fabsf(x)
#include "igfxgl_pre_setup.inc"
#undef GL_PRE_FABSF
#undef GL_PRE_FLOORI
#undef GL_PRE_FTOI
#undef GL_PRE_FN_NAME

uint32_t igfxgl_scalar_raster_pre_untex_strip(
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
    int32_t dy, nTotalRows, fbStride;
    int32_t lx0, ldx0, rx0, rdx0, ex1, edx1;
    int32_t z6Row, dz6Dx, dz6Dy;
    uint32_t *zRow, *cRow;
    int twoLeft = (pt->flags & IGFXGL_PREF_TWO_LEFT) != 0u;
    int isLess = (pt->isLess != 0u);
    int isGour = (pt->kind == IGFXGL_PREK_GOURAUD_UNTEX);
    int unifA = (pt->flags & IGFXGL_PREF_OPAQUE_A) != 0u;
    uint32_t flatPx = pt->fogCol32;
    int32_t r16Row = 0, dr16Dx = 0, dr16Dy = 0;
    int32_t g16Row = 0, dg16Dx = 0, dg16Dy = 0;
    int32_t b16Row = 0, db16Dx = 0, db16Dy = 0;
    int32_t a16Row = 0, da16Dx = 0, da16Dy = 0;
    uint32_t constAMask = 0u;
    int32_t xRef = (int32_t)pt->triMinX;
    uint32_t triPxSum = 0u;
    int32_t r;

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
    if (isGour) {
        dr16Dx = (int32_t)pt->du16Dx; dr16Dy = (int32_t)pt->du16Dy;
        dg16Dx = (int32_t)pt->dv16Dx; dg16Dy = (int32_t)pt->dv16Dy;
        db16Dx = pt->dfg16Dx;          db16Dy = pt->dfg16Dy;
        r16Row = (int32_t)pt->u16Anchor + dy * dr16Dy;
        g16Row = (int32_t)pt->v16Anchor + dy * dg16Dy;
        b16Row = pt->fg16Anchor + dy * db16Dy;
        if (unifA) {
            constAMask = pt->fogCol32 & 0xFF000000u;
        } else {
            da16Dx = (int32_t)pt->hMask; da16Dy = (int32_t)pt->fogCol32;
            a16Row = (int32_t)pt->wMask + dy * da16Dy;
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
            int32_t x;
            triPxSum += (uint32_t)len;
            if (!isGour) {
                if (isLess) {
                    for (x = 0; x < len; x++) {
                        uint32_t zu = z6U >> 6;
                        if (zu < zd[x]) { zd[x] = zu; cd[x] = flatPx; }
                        z6U += (uint32_t)dz6Dx;
                    }
                } else {
                    for (x = 0; x < len; x++) {
                        uint32_t zu = z6U >> 6;
                        if (zu <= zd[x]) { zd[x] = zu; cd[x] = flatPx; }
                        z6U += (uint32_t)dz6Dx;
                    }
                }
            } else {
                int32_t rr = r16Row + dx * dr16Dx;
                int32_t gg = g16Row + dx * dg16Dx;
                int32_t bb = b16Row + dx * db16Dx;
                int32_t aa = unifA ? 0 : (a16Row + dx * da16Dx);
                for (x = 0; x < len; x++) {
                    uint32_t zu = z6U >> 6;
                    if (isLess ? (zu < zd[x]) : (zu <= zd[x])) {
                        uint32_t am = unifA ? constAMask : ((uint32_t)gl_clamp_c8(aa) << 24);
                        zd[x] = zu;
                        cd[x] = am |
                                ((uint32_t)gl_clamp_c8(rr) << 16) |
                                ((uint32_t)gl_clamp_c8(gg) << 8) |
                                (uint32_t)gl_clamp_c8(bb);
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

void igfxgl_raster_batch_bin(
    const IGFXGL_PIPELINE *p,
    IGFXGL_FB             *fb,
    int32_t                stripIdx,
    int32_t                clipT,
    int32_t                clipB)
{
    int32_t clipL, clipR;
    uint32_t k, kStart, kEnd;
    if (!p || !fb || !p->binValid || stripIdx < 0 || stripIdx >= p->binNumStrips) {
        igfxgl_raster_batch_band(p, fb, clipT, clipB);
        return;
    }
    clipL = fb->clipL;
    clipR = fb->clipR;
    if (fb->clipT > clipT) clipT = fb->clipT;
    if (fb->clipB < clipB) clipB = fb->clipB;
    if (!p->prims || !p->states || clipL >= clipR || clipT >= clipB) {
        return;
    }
    kStart = p->binOffset[stripIdx];
    kEnd = p->binOffset[stripIdx + 1];
    {
        IGFXGL_STRIP_STATS stats;
        IGFXGL_MMX_TRI triQ[IGFXGL_MMX_TRI_BATCH_MAX];
        IGFXGL_PRE_DIAG preDiag;
        const IGFXGL_PRE_TRI *preTris = p->preTrisValid ? p->preTris : NULL;
        const int doProf = !fb->skipProf;
        int triQCount = 0;
        int mmxDirty = 0;
        int texPreActive = 0;
        uint32_t preSampleCtr = 0u;
        uint64_t mmxRunT0 = 0u;
        uint64_t bt0 = doProf ? gl_rdtsc() : 0u;
        gl_memzero(&stats, sizeof(stats));
        gl_memzero(&preDiag, sizeof(preDiag));
        for (k = kStart; k < kEnd; k++) {
            uint32_t pi = p->binIdx[k];
            if (preTris) {
                const IGFXGL_PRE_TRI *pt = &preTris[pi];
                uint8_t pfl = pt->flags;
                if (pfl & IGFXGL_PREF_CULLED) {
                    continue;
                }
                if (pfl & IGFXGL_PREF_VALID) {
                    uint32_t px;
                    if (triQCount > 0) {
                        gl_flush_mmx_tri_q(triQ, &triQCount, doProf ? &stats : NULL);
                    }
                    if (pt->kind != IGFXGL_PREK_TEX0) {
                        uint64_t ut0;
                        if (mmxDirty) {
                            igfxgl_mmx_emms();
                            mmxDirty = 0;
                        }
                        if (texPreActive) {
                            if (doProf) stats.mmxTsc += (gl_rdtsc() - mmxRunT0);
                            texPreActive = 0;
                        }
                        ut0 = doProf ? gl_rdtsc() : 0u;
                        px = fb->useAvx2
                             ? igfxgl_avx2_raster_pre_untex_strip(pt, fb, clipL, clipT, clipR, clipB)
                             : (fb->useSse41
                                ? igfxgl_sse41_raster_pre_untex_strip(pt, fb, clipL, clipT, clipR, clipB)
                                : (fb->useSse2
                                   ? igfxgl_sse2_raster_pre_untex_strip(pt, fb, clipL, clipT, clipR, clipB)
                                   : igfxgl_scalar_raster_pre_untex_strip(pt, fb, clipL, clipT, clipR, clipB)));
                        if (doProf) stats.untexTsc += (gl_rdtsc() - ut0);
                        stats.triCalls++;
                        if (px > 0u) {
                            stats.zTotal += px;
                            stats.triStrips++;
                            stats.preTris++;
                            stats.preUntexPx += px;
                            if (pt->kind == IGFXGL_PREK_FLAT_UNTEX) stats.preUntexFlat++;
                            else stats.preUntexGour++;
                        }
                        continue;
                    }
                    if (!texPreActive) {
                        mmxRunT0 = doProf ? gl_rdtsc() : 0u;
                        texPreActive = 1;
                    }
                    preDiag.sample = (doProf && ((preSampleCtr++ & 255u) == 0u)) ? 1u : 0u;
                    preDiag.usedMmx = 0u;
                    preDiag.usedSse2 = 0u;
                    preDiag.sseMissMask = 0u;
                    preDiag.usedMorton = 0u;
                    px = igfxgl_mmx_raster_pre_tri_strip(pt, fb, clipL, clipT, clipR, clipB, &preDiag);
                    if (preDiag.usedMmx) {
                        mmxDirty = 1;
                        stats.texMmxCnt++;
                        stats.sseMissMask |= (uint32_t)preDiag.sseMissMask;
                    } else if (preDiag.usedSse2) {
                        stats.texSse2Cnt++;
                        if (preDiag.usedMorton) stats.texMortonCnt++;
                    }
                    stats.triCalls++;
                    if (px > 0u) {
                        stats.zTotal += px;
                        stats.triStrips++;
                        stats.preTris++;
                        if (pfl & IGFXGL_PREF_IDENT_COMB) stats.preIdent++;
                        if (pt->fogMode == 2u) stats.vfogPx += px;
                        stats.mmxBlendMask |= (1u << (uint32_t)pt->blendMode);
                        stats.mipPx[pt->mipBucket] += px;
                    }
                    continue;
                }
                if (mmxDirty) {
                    igfxgl_mmx_emms();
                    mmxDirty = 0;
                }
                if (texPreActive) {
                    if (doProf) stats.mmxTsc += (gl_rdtsc() - mmxRunT0);
                    texPreActive = 0;
                }
            }
            {
                const IGFXGL_PRIM *pr = &p->prims[pi];
                gl_dispatch_prim_band(pr, &p->states[pr->stateIdx], fb,
                                      clipL, clipT, clipR, clipB,
                                      &stats, triQ, &triQCount);
            }
        }
        if (mmxDirty) {
            igfxgl_mmx_emms();
        }
        if (texPreActive && doProf) {
            stats.mmxTsc += (gl_rdtsc() - mmxRunT0);
        }
        gl_flush_mmx_tri_q(triQ, &triQCount, doProf ? &stats : NULL);
        if (doProf) stats.binWorkTsc += (gl_rdtsc() - bt0);
        fb->stripZTotal[stripIdx] += stats.zTotal;
        fb->stripZReject[stripIdx] += stats.zReject;
        fb->stripGouraudPx[stripIdx] += stats.gouraudPx;
        fb->stripLinearPx[stripIdx] += stats.linearPx;
        fb->stripVfogPx[stripIdx] += stats.vfogPx;
        fb->stripMmxBlendMask[stripIdx] |= stats.mmxBlendMask;
        fb->stripMmxTsc[stripIdx] += stats.mmxTsc;
        fb->stripFbTsc[stripIdx] += stats.fbTsc;
        fb->stripBinWorkTsc[stripIdx] += stats.binWorkTsc;
        fb->stripTriStrips[stripIdx] += stats.triStrips;
        fb->stripTriCalls[stripIdx] += stats.triCalls;
        fb->stripPreTris[stripIdx] += stats.preTris;
        fb->stripPreIdent[stripIdx] += stats.preIdent;
        fb->stripSampZTot[stripIdx] += preDiag.sampZTot;
        fb->stripSampZRej[stripIdx] += preDiag.sampZRej;
        fb->stripSampLeafTsc[stripIdx] += preDiag.sampLeafTsc;
        fb->stripSampStripTsc[stripIdx] += preDiag.sampStripTsc;
        fb->stripVfogProm[stripIdx] += preDiag.vfogProm;
        fb->stripVfogVrow[stripIdx] += preDiag.vfogVrow;
        fb->stripVfogSlow[stripIdx] += preDiag.vfogSlow;
        fb->stripZeroRgb[stripIdx] += preDiag.zeroRgb;
        fb->stripZeroRgbRows[stripIdx] += preDiag.zeroRgbRows;
        fb->stripMipPx[stripIdx][0] += stats.mipPx[0];
        fb->stripMipPx[stripIdx][1] += stats.mipPx[1];
        fb->stripMipPx[stripIdx][2] += stats.mipPx[2];
        fb->stripMipPx[stripIdx][3] += stats.mipPx[3];
        fb->stripPreUntexFlat[stripIdx] += stats.preUntexFlat;
        fb->stripPreUntexGour[stripIdx] += stats.preUntexGour;
        fb->stripPreUntexPx[stripIdx] += stats.preUntexPx;
        fb->stripUntexTsc[stripIdx] += stats.untexTsc;
        fb->stripTexSse2Cnt[stripIdx] += stats.texSse2Cnt;
        fb->stripTexMmxCnt[stripIdx] += stats.texMmxCnt;
        fb->stripTexMortonCnt[stripIdx] += stats.texMortonCnt;
        fb->stripFbUntexCnt[stripIdx] += stats.fbUntexCnt;
        fb->stripFbTexCnt[stripIdx] += stats.fbTexCnt;
        fb->stripSseMissMask[stripIdx] |= stats.sseMissMask;
    }
}

void igfxgl_raster_batch_band(
    const IGFXGL_PIPELINE *p,
    IGFXGL_FB             *fb,
    int32_t                bandY0,
    int32_t                bandY1)
{
    int32_t clipL = fb->clipL, clipR = fb->clipR;
    int32_t clipT = (bandY0 > fb->clipT) ? bandY0 : fb->clipT;
    int32_t clipB = (bandY1 < fb->clipB) ? bandY1 : fb->clipB;
    uint32_t i;
    IGFXGL_STRIP_STATS stats;
    IGFXGL_MMX_TRI triQ[IGFXGL_MMX_TRI_BATCH_MAX];
    IGFXGL_PRE_DIAG preDiag;
    const IGFXGL_PRE_TRI *preTris = (p && p->preTrisValid) ? p->preTris : NULL;
    int triQCount = 0;
    int mmxDirty = 0;
    int texPreActive = 0;
    uint32_t preSampleCtr = 0u;
    uint64_t mmxRunT0 = 0u;
    uint64_t bt0;

    const int doProf = !fb->skipProf;

    if (!p || !fb || !p->prims || !p->states || clipL >= clipR || clipT >= clipB) {
        return;
    }

    bt0 = doProf ? gl_rdtsc() : 0u;
    gl_memzero(&stats, sizeof(stats));
    gl_memzero(&preDiag, sizeof(preDiag));
    for (i = 0u; i < p->primCount; i++) {
        const IGFXGL_PRIM *pr = &p->prims[i];
        if ((int32_t)pr->maxY <= clipT || (int32_t)pr->minY >= clipB) {
            continue;
        }
        if (preTris) {
            const IGFXGL_PRE_TRI *pt = &preTris[i];
            uint8_t pfl = pt->flags;
            if (pfl & IGFXGL_PREF_CULLED) {
                continue;
            }
            if (pfl & IGFXGL_PREF_VALID) {
                uint32_t px;
                if (triQCount > 0) {
                    gl_flush_mmx_tri_q(triQ, &triQCount, doProf ? &stats : NULL);
                }
                if (pt->kind != IGFXGL_PREK_TEX0) {
                    uint64_t ut0;
                    if (mmxDirty) {
                        igfxgl_mmx_emms();
                        mmxDirty = 0;
                    }
                    if (texPreActive) {
                        if (doProf) stats.mmxTsc += (gl_rdtsc() - mmxRunT0);
                        texPreActive = 0;
                    }
                    ut0 = doProf ? gl_rdtsc() : 0u;
                    px = fb->useAvx2
                         ? igfxgl_avx2_raster_pre_untex_strip(pt, fb, clipL, clipT, clipR, clipB)
                         : (fb->useSse41
                            ? igfxgl_sse41_raster_pre_untex_strip(pt, fb, clipL, clipT, clipR, clipB)
                            : (fb->useSse2
                               ? igfxgl_sse2_raster_pre_untex_strip(pt, fb, clipL, clipT, clipR, clipB)
                               : igfxgl_scalar_raster_pre_untex_strip(pt, fb, clipL, clipT, clipR, clipB)));
                    if (doProf) stats.untexTsc += (gl_rdtsc() - ut0);
                    stats.triCalls++;
                    if (px > 0u) {
                        stats.zTotal += px;
                        stats.triStrips++;
                        stats.preTris++;
                        stats.preUntexPx += px;
                        if (pt->kind == IGFXGL_PREK_FLAT_UNTEX) stats.preUntexFlat++;
                        else stats.preUntexGour++;
                    }
                    continue;
                }
                if (!texPreActive) {
                    mmxRunT0 = doProf ? gl_rdtsc() : 0u;
                    texPreActive = 1;
                }
                preDiag.sample = (doProf && ((preSampleCtr++ & 255u) == 0u)) ? 1u : 0u;
                preDiag.usedMmx = 0u;
                preDiag.usedSse2 = 0u;
                preDiag.sseMissMask = 0u;
                preDiag.usedMorton = 0u;
                px = igfxgl_mmx_raster_pre_tri_strip(pt, fb, clipL, clipT, clipR, clipB, &preDiag);
                if (preDiag.usedMmx) {
                    mmxDirty = 1;
                    stats.texMmxCnt++;
                    stats.sseMissMask |= (uint32_t)preDiag.sseMissMask;
                } else if (preDiag.usedSse2) {
                    stats.texSse2Cnt++;
                    if (preDiag.usedMorton) stats.texMortonCnt++;
                }
                stats.triCalls++;
                if (px > 0u) {
                    stats.zTotal += px;
                    stats.triStrips++;
                    stats.preTris++;
                    if (pfl & IGFXGL_PREF_IDENT_COMB) stats.preIdent++;
                    if (pt->fogMode == 2u) stats.vfogPx += px;
                    stats.mmxBlendMask |= (1u << (uint32_t)pt->blendMode);
                    stats.mipPx[pt->mipBucket] += px;
                }
                continue;
            }
            if (mmxDirty) {
                igfxgl_mmx_emms();
                mmxDirty = 0;
            }
            if (texPreActive) {
                if (doProf) stats.mmxTsc += (gl_rdtsc() - mmxRunT0);
                texPreActive = 0;
            }
        }
        gl_dispatch_prim_band(pr, &p->states[pr->stateIdx], fb,
                              clipL, clipT, clipR, clipB,
                              &stats, triQ, &triQCount);
    }
    if (mmxDirty) {
        igfxgl_mmx_emms();
    }
    if (texPreActive && doProf) {
        stats.mmxTsc += (gl_rdtsc() - mmxRunT0);
    }
    gl_flush_mmx_tri_q(triQ, &triQCount, doProf ? &stats : NULL);
    if (doProf) stats.binWorkTsc += (gl_rdtsc() - bt0);
    fb->stripZTotal[0] += stats.zTotal;
    fb->stripZReject[0] += stats.zReject;
    fb->stripGouraudPx[0] += stats.gouraudPx;
    fb->stripLinearPx[0] += stats.linearPx;
    fb->stripVfogPx[0] += stats.vfogPx;
    fb->stripMmxBlendMask[0] |= stats.mmxBlendMask;
    fb->stripMmxTsc[0] += stats.mmxTsc;
    fb->stripFbTsc[0] += stats.fbTsc;
    fb->stripBinWorkTsc[0] += stats.binWorkTsc;
    fb->stripTriStrips[0] += stats.triStrips;
    fb->stripTriCalls[0] += stats.triCalls;
    fb->stripPreTris[0] += stats.preTris;
    fb->stripPreIdent[0] += stats.preIdent;
    fb->stripSampZTot[0] += preDiag.sampZTot;
    fb->stripSampZRej[0] += preDiag.sampZRej;
    fb->stripSampLeafTsc[0] += preDiag.sampLeafTsc;
    fb->stripSampStripTsc[0] += preDiag.sampStripTsc;
    fb->stripVfogProm[0] += preDiag.vfogProm;
    fb->stripVfogVrow[0] += preDiag.vfogVrow;
    fb->stripVfogSlow[0] += preDiag.vfogSlow;
    fb->stripZeroRgb[0] += preDiag.zeroRgb;
    fb->stripZeroRgbRows[0] += preDiag.zeroRgbRows;
    fb->stripMipPx[0][0] += stats.mipPx[0];
    fb->stripMipPx[0][1] += stats.mipPx[1];
    fb->stripMipPx[0][2] += stats.mipPx[2];
    fb->stripMipPx[0][3] += stats.mipPx[3];
    fb->stripPreUntexFlat[0] += stats.preUntexFlat;
    fb->stripPreUntexGour[0] += stats.preUntexGour;
    fb->stripPreUntexPx[0] += stats.preUntexPx;
    fb->stripUntexTsc[0] += stats.untexTsc;
    fb->stripTexSse2Cnt[0] += stats.texSse2Cnt;
    fb->stripTexMmxCnt[0] += stats.texMmxCnt;
    fb->stripTexMortonCnt[0] += stats.texMortonCnt;
    fb->stripFbUntexCnt[0] += stats.fbUntexCnt;
    fb->stripFbTexCnt[0] += stats.fbTexCnt;
    fb->stripSseMissMask[0] |= stats.sseMissMask;
}

void igfxgl_raster_batch(IGFXGL_PIPELINE *p, IGFXGL_FB *fb, int numBands) {
    int32_t h, bandH, b;
    if (!p || !fb || p->primCount == 0u) return;
    if (numBands < 1) numBands = 1;
    h = fb->clipB - fb->clipT;
    if (h <= 0) return;
    bandH = (h + numBands - 1) / numBands;
    for (b = 0; b < numBands; b++) {
        int32_t y0 = fb->clipT + b * bandH;
        int32_t y1 = y0 + bandH;
        if (y1 > fb->clipB) y1 = fb->clipB;
        if (y0 < y1) {
            igfxgl_raster_batch_band(p, fb, y0, y1);
        }
    }
    p->statTrisDrawn += p->primCount;
}

/* ---- Thread-Safe Compact GL_LINES T&L, Binning & Rasterizer ------------- */

static __inline void gl_finish_line_vert_tls(
    const IGFXGL_PIPELINE *p,
    const IGFXGL_POS_VERT *pv,
    int doLight,
    int doFog,
    float lastCol[4],
    uint32_t *ioLastPk,
    int *ioLastValid,
    float *outZ,
    uint32_t *outCol,
    float *outFog)
{
    const IGFXGL_VERT *in = pv->src;
    float dz = p->zBias + pv->clip[2] * pv->invW * p->zScale;
    *outZ = gl_clampf(dz, 0.0f, 1.0f) * 16777215.0f;

    if (!doLight) {
        if (*ioLastValid &&
            in->color[0] == lastCol[0] &&
            in->color[1] == lastCol[1] &&
            in->color[2] == lastCol[2] &&
            in->color[3] == lastCol[3]) {
            *outCol = *ioLastPk;
        } else {
            uint32_t pk = gl_pack_bgra_f(in->color[0], in->color[1], in->color[2], in->color[3]);
            lastCol[0] = in->color[0];
            lastCol[1] = in->color[1];
            lastCol[2] = in->color[2];
            lastCol[3] = in->color[3];
            *ioLastPk = pk;
            *ioLastValid = 1;
            *outCol = pk;
        }
        if (!doFog) {
            *outFog = 1.0f;
            return;
        }
    }

    {
        float eye[4];
        if (p->needEyePos) {
            gl_mat4_mul_vec4(eye, p->mvStack[p->mvTop], in->pos);
        } else if (p->needEyeZOnly) {
            const float *mv = p->mvStack[p->mvTop];
            eye[0] = 0.0f;
            eye[1] = 0.0f;
            eye[2] = mv[2] * in->pos[0] + mv[6] * in->pos[1] + mv[10] * in->pos[2] + mv[14] * in->pos[3];
            eye[3] = 1.0f;
        } else {
            eye[0] = eye[1] = eye[2] = 0.0f;
            eye[3] = 1.0f;
        }

        if (doLight) {
            const float *nm = p->normalMat;
            float eyeN[3], col[4];
            eyeN[0] = nm[0] * in->normal[0] + nm[3] * in->normal[1] + nm[6] * in->normal[2];
            eyeN[1] = nm[1] * in->normal[0] + nm[4] * in->normal[1] + nm[7] * in->normal[2];
            eyeN[2] = nm[2] * in->normal[0] + nm[5] * in->normal[1] + nm[8] * in->normal[2];
            if (p->normalizeEnable) {
                float l2 = eyeN[0] * eyeN[0] + eyeN[1] * eyeN[1] + eyeN[2] * eyeN[2];
                if (gl_fabsf(l2 - 1.0f) > 1e-4f) {
                    float inv = gl_fast_rsqrtf(l2);
                    eyeN[0] *= inv; eyeN[1] *= inv; eyeN[2] *= inv;
                }
            }
            gl_shade_vertex(p, eye, eyeN, in->color, &p->matFront, col);
            *outCol = gl_pack_bgra_f(col[0], col[1], col[2], col[3]);
        }

        if (doFog) {
            float c = gl_fabsf(eye[2]);
            float f = 1.0f;
            if (p->fogMode == IGFXGL_LINEAR) {
                float span = p->fogEnd - p->fogStart;
                f = (gl_fabsf(span) > 1e-6f) ? ((p->fogEnd - c) / span) : 0.0f;
            } else if (p->fogMode == IGFXGL_EXP) {
                f = gl_expf(-p->fogDensity * c);
            } else if (p->fogMode == IGFXGL_EXP2) {
                float d = p->fogDensity * c;
                f = gl_expf(-(d * d));
            }
            *outFog = gl_clampf(f, 0.0f, 1.0f);
        } else {
            *outFog = 1.0f;
        }
    }
}

static __inline void gl_pack_compact_line(
    float x0, float y0, float z0,
    float x1, float y1, float z1,
    uint32_t c0, uint32_t c1,
    int isOpaque, int isFlat, int needZ,
    int32_t clipL, int32_t clipR, int32_t fbW, int32_t fbH,
    IGFXGL_COMPACT_LINE *outLines,
    uint32_t *outBounds,
    uint32_t *ioOutN,
    int16_t *ioMnAll, int16_t *ioMxAll,
    uint32_t *ioFlatCnt, uint32_t *ioSmoothCnt, uint32_t *ioFbCnt)
{
    uint32_t outN = *ioOutN;
    int16_t minY, maxY;

    if (isOpaque) {
        float dx = x1 - x0;
        float dy = y1 - y0;
        int steps = gl_ftoi_round(gl_maxf(gl_fabsf(dx), gl_fabsf(dy)));
        if (steps == 0) {
            int32_t px = gl_floori(x0), py = gl_floori(y0);
            if (px < clipL || px >= clipR || py < 0 || py >= fbH) {
                return;
            }
            if (!needZ || (z0 >= 0.0f && z0 <= 16777215.0f)) {
                int32_t z6 = needZ ? (gl_ftoi_round(z0) << 6) : 0;
                outLines[outN].u.i.x16 = py * fbW + px;
                outLines[outN].u.i.y16 = py;
                outLines[outN].u.i.dx16 = 0;
                outLines[outN].u.i.dy16 = 0;
                outLines[outN].u.i.z6 = z6;
                outLines[outN].u.i.dz6 = 0;
                outLines[outN].c0 = c1;
                outLines[outN].c1 = c1;
                outLines[outN].steps = 0u;
                outLines[outN].flags = (uint16_t)(IGFXGL_CLF_ZSAFE | IGFXGL_CLF_SAME_COL);
                minY = (int16_t)py;
                maxY = (int16_t)(py + 1);
                outBounds[outN] = (uint32_t)(uint16_t)minY | ((uint32_t)(uint16_t)maxY << 16);
                *ioOutN = outN + 1u;
                (*ioFlatCnt)++;
                if (minY < *ioMnAll) *ioMnAll = minY;
                if (maxY > *ioMxAll) *ioMxAll = maxY;
                return;
            }
        } else if (steps > 0 && steps <= 8192) {
            float inv = (steps <= 256) ? g_invSteps[steps] : (1.0f / (float)steps);
            int32_t x16 = gl_ftoi_round(x0 * 65536.0f);
            int32_t y16 = gl_ftoi_round(y0 * 65536.0f);
            int32_t dx16 = gl_ftoi_round(dx * inv * 65536.0f);
            int32_t dy16 = gl_ftoi_round(dy * inv * 65536.0f);
            int32_t xStartPx = x16 >> 16;
            int32_t yStartPx = y16 >> 16;
            int32_t xEndPx, yEndPx;
            if (x0 >= -4096.0f && x0 <= 8192.0f && x1 >= -4096.0f && x1 <= 8192.0f &&
                y0 >= -4096.0f && y0 <= 8192.0f && y1 >= -4096.0f && y1 <= 8192.0f) {
                xEndPx = (x16 + steps * dx16) >> 16;
                yEndPx = (y16 + steps * dy16) >> 16;
            } else {
                xEndPx = (int32_t)(((int64_t)x16 + (int64_t)steps * (int64_t)dx16) >> 16);
                yEndPx = (int32_t)(((int64_t)y16 + (int64_t)steps * (int64_t)dy16) >> 16);
            }
            if (dy16 >= -131071 && dy16 <= 131071 &&
                xStartPx >= clipL && xStartPx < clipR && xEndPx >= clipL && xEndPx < clipR &&
                yStartPx >= 0 && yStartPx < fbH && yEndPx >= 0 && yEndPx < fbH) {
                int zOk = 1;
                int32_t z6 = 0, dz6 = 0;
                if (needZ) {
                    if (z0 >= 0.0f && z0 <= 16777215.0f &&
                        z1 >= 0.0f && z1 <= 16777215.0f) {
                        int32_t zBase = gl_ftoi_round(z0 * 64.0f) + 32;
                        int32_t dzL = gl_ftoi_round((z1 - z0) * inv * 64.0f);
                        int32_t zEnd = zBase + steps * dzL;
                        if (zBase >= 0 && zBase <= 0x3FFFFFFF &&
                            zEnd >= 0 && zEnd <= 0x3FFFFFFF &&
                            dzL >= -0x1FFFFFFF && dzL <= 0x1FFFFFFF) {
                            z6 = zBase;
                            dz6 = dzL;
                        } else {
                            zOk = 0;
                        }
                    } else {
                        zOk = 0;
                    }
                }
                if (zOk) {
                    minY = (int16_t)((yStartPx < yEndPx) ? yStartPx : yEndPx);
                    maxY = (int16_t)(((yStartPx > yEndPx) ? yStartPx : yEndPx) + 1);
                    if (minY < maxY) {
                        uint16_t lflags = (uint16_t)IGFXGL_CLF_ZSAFE;
                        if (isFlat || c0 == c1) {
                            lflags |= (uint16_t)IGFXGL_CLF_SAME_COL;
                            (*ioFlatCnt)++;
                        } else {
                            (*ioSmoothCnt)++;
                        }
                        outLines[outN].u.i.x16 = x16;
                        outLines[outN].u.i.y16 = y16;
                        outLines[outN].u.i.dx16 = dx16;
                        outLines[outN].u.i.dy16 = dy16;
                        outLines[outN].u.i.z6 = z6;
                        outLines[outN].u.i.dz6 = dz6;
                        outLines[outN].c0 = c0;
                        outLines[outN].c1 = c1;
                        outLines[outN].steps = (uint16_t)steps;
                        outLines[outN].flags = lflags;
                        outBounds[outN] = (uint32_t)(uint16_t)minY | ((uint32_t)(uint16_t)maxY << 16);
                        *ioOutN = outN + 1u;
                        if (minY < *ioMnAll) *ioMnAll = minY;
                        if (maxY > *ioMxAll) *ioMxAll = maxY;
                    }
                    return;
                }
            }
        }
    }

    minY = (int16_t)gl_clampi(gl_floori(gl_minf(y0, y1)) - 2, 0, fbH);
    maxY = (int16_t)gl_clampi(gl_floori(gl_maxf(y0, y1)) + 2, 0, fbH);
    if (minY >= maxY) return;

    outLines[outN].u.f.x0 = x0;
    outLines[outN].u.f.y0 = y0;
    outLines[outN].u.f.z0 = z0;
    outLines[outN].u.f.x1 = x1;
    outLines[outN].u.f.y1 = y1;
    outLines[outN].u.f.z1 = z1;
    outLines[outN].c0 = c0;
    outLines[outN].c1 = c1;
    outLines[outN].steps = 0u;
    outLines[outN].flags = (uint16_t)IGFXGL_CLF_FALLBACK;
    outBounds[outN] = (uint32_t)(uint16_t)minY | ((uint32_t)(uint16_t)maxY << 16);
    *ioOutN = outN + 1u;
    (*ioFbCnt)++;
    if (minY < *ioMnAll) *ioMnAll = minY;
    if (maxY > *ioMxAll) *ioMxAll = maxY;
}

#define g_invSteps31 igfxgl_inv_steps31
const int32_t igfxgl_inv_steps31[257] = {
    0x00000000, 0x7fffffff, 0x40000000, 0x2aaaaaab, 0x20000000, 0x1999999a, 0x15555555, 0x12492492,
    0x10000000, 0x0e38e38e, 0x0ccccccd, 0x0ba2e8ba, 0x0aaaaaab, 0x09d89d8a, 0x09249249, 0x08888889,
    0x08000000, 0x07878788, 0x071c71c7, 0x06bca1af, 0x06666666, 0x06186186, 0x05d1745d, 0x0590b216,
    0x05555555, 0x051eb852, 0x04ec4ec5, 0x04bda12f, 0x04924925, 0x0469ee58, 0x04444444, 0x04210842,
    0x04000000, 0x03e0f83e, 0x03c3c3c4, 0x03a83a84, 0x038e38e4, 0x03759f23, 0x035e50d8, 0x03483483,
    0x03333333, 0x031f3832, 0x030c30c3, 0x02fa0be8, 0x02e8ba2f, 0x02d82d83, 0x02c8590b, 0x02b93105,
    0x02aaaaab, 0x029cbc15, 0x028f5c29, 0x02828283, 0x02762762, 0x026a439f, 0x025ed098, 0x0253c825,
    0x02492492, 0x023ee090, 0x0234f72c, 0x022b63cc, 0x02222222, 0x02192e2a, 0x02108421, 0x02082082,
    0x02000000, 0x01f81f82, 0x01f07c1f, 0x01e9131b, 0x01e1e1e2, 0x01dae607, 0x01d41d42, 0x01cd8569,
    0x01c71c72, 0x01c0e070, 0x01bacf91, 0x01b4e81b, 0x01af286c, 0x01a98ef6, 0x01a41a42, 0x019ec8e9,
    0x0199999a, 0x01948b10, 0x018f9c19, 0x018acb91, 0x01861862, 0x01818182, 0x017d05f4, 0x0178a4c8,
    0x01745d17, 0x01702e06, 0x016c16c1, 0x01681681, 0x01642c86, 0x01605816, 0x015c9883, 0x0158ed23,
    0x01555555, 0x0151d07f, 0x014e5e0a, 0x014afd6a, 0x0147ae14, 0x01446f86, 0x01414141, 0x013e22cc,
    0x013b13b1, 0x01381381, 0x013521d0, 0x01323e35, 0x012f684c, 0x012c9fb5, 0x0129e413, 0x0127350c,
    0x01249249, 0x0121fb78, 0x011f7048, 0x011cf06b, 0x011a7b96, 0x01181181, 0x0115b1e6, 0x01135c81,
    0x01111111, 0x010ecf57, 0x010c9715, 0x010a6811, 0x01084211, 0x010624dd, 0x01041041, 0x01020408,
    0x01000000, 0x00fe03f8, 0x00fc0fc1, 0x00fa232d, 0x00f83e10, 0x00f6603e, 0x00f4898d, 0x00f2b9d6,
    0x00f0f0f1, 0x00ef2eb7, 0x00ed7304, 0x00ebbdb3, 0x00ea0ea1, 0x00e865ac, 0x00e6c2b4, 0x00e52598,
    0x00e38e39, 0x00e1fc78, 0x00e07038, 0x00dee95c, 0x00dd67c9, 0x00dbeb62, 0x00da740e, 0x00d901b2,
    0x00d79436, 0x00d62b81, 0x00d4c77b, 0x00d3680d, 0x00d20d21, 0x00d0b6a0, 0x00cf6475, 0x00ce168a,
    0x00cccccd, 0x00cb8728, 0x00ca4588, 0x00c907da, 0x00c7ce0c, 0x00c6980c, 0x00c565c8, 0x00c43730,
    0x00c30c31, 0x00c1e4bc, 0x00c0c0c1, 0x00bfa030, 0x00be82fa, 0x00bd6910, 0x00bc5264, 0x00bb3ee7,
    0x00ba2e8c, 0x00b92144, 0x00b81703, 0x00b70fbb, 0x00b60b61, 0x00b509e7, 0x00b40b41, 0x00b30f63,
    0x00b21643, 0x00b11fd4, 0x00b02c0b, 0x00af3ade, 0x00ae4c41, 0x00ad602b, 0x00ac7692, 0x00ab8f6a,
    0x00aaaaab, 0x00a9c84a, 0x00a8e83f, 0x00a80a81, 0x00a72f05, 0x00a655c4, 0x00a57eb5, 0x00a4a9cf,
    0x00a3d70a, 0x00a3065e, 0x00a237c3, 0x00a16b31, 0x00a0a0a1, 0x009fd80a, 0x009f1166, 0x009e4cad,
    0x009d89d9, 0x009cc8e1, 0x009c09c1, 0x009b4c70, 0x009a90e8, 0x0099d723, 0x00991f1a, 0x009868c8,
    0x0097b426, 0x0097012e, 0x00964fda, 0x0095a025, 0x0094f209, 0x00944581, 0x00939a86, 0x0092f114,
    0x00924925, 0x0091a2b4, 0x0090fdbc, 0x00905a38, 0x008fb824, 0x008f177a, 0x008e7835, 0x008dda52,
    0x008d3dcb, 0x008ca29c, 0x008c08c1, 0x008b7034, 0x008ad8f3, 0x008a42f8, 0x0089ae41, 0x00891ac7,
    0x00888889, 0x0087f781, 0x008767ab, 0x0086d905, 0x00864b8a, 0x0085bf37, 0x00853408, 0x0084a9fa,
    0x00842108, 0x00839930, 0x0083126f, 0x00828cc0, 0x00820821, 0x0081848e, 0x00810204, 0x00808081,
    0x00800000
};

static __inline int32_t gl_mul_inv31(int32_t d, int32_t inv31)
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

void igfxgl_xform_line_verts_range(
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
    const float invFogSpan = (gl_fabsf(fogSpan) > 1e-6f) ? (1.0f / fogSpan) : 0.0f;
    const int32_t clipL = fb->clipL, clipR = fb->clipR, fbH = fb->height;
    uint32_t i, end = start + count;

    for (i = start; i < end; i++) {
        float x = verts[i].x;
        float y = verts[i].y;
        float z = verts[i].z;
        uint32_t col = verts[i].color;
        float cx = mvp[0] * x + mvp[4] * y + mvp[ 8] * z + mvp[12];
        float cy = mvp[1] * x + mvp[5] * y + mvp[ 9] * z + mvp[13];
        float cz = mvp[2] * x + mvp[6] * y + mvp[10] * z + mvp[14];
        float cw = mvp[3] * x + mvp[7] * y + mvp[11] * z + mvp[15];
        uint32_t ucw = gl_f2u(cw);
        uint32_t oc = 0u;

        if (ucw > 0u && ucw < 0x7F800000u &&
            (gl_f2u(cx) & 0x7FFFFFFFu) <= ucw &&
            (gl_f2u(cy) & 0x7FFFFFFFu) <= ucw &&
            (gl_f2u(cz) & 0x7FFFFFFFu) <= ucw) {
            oc = 0u;
        } else {
            if (cx < -cw) oc |= 1u;
            if (cx >  cw) oc |= 2u;
            if (cy < -cw) oc |= 4u;
            if (cy >  cw) oc |= 8u;
            if (cz < -cw) oc |= 16u;
            if (cz >  cw) oc |= 32u;
        }

        if (oc == 0u) {
            float invW = ((ucw & 0x7FFFFFFFu) > 0x3089705Fu) ? (1.0f / cw) : 0.0f;
            float sx = vpBiasX + cx * invW * vpScaleX;
            float sy = vpBiasY - cy * invW * vpScaleY;
            float dz = zBias + cz * invW * zScale;
            uint32_t udz = gl_f2u(dz);
            float sz;
            int32_t x16, y16, z6, xp, yp;
            if (udz >= 0x80000000u) dz = 0.0f;
            else if (udz > 0x3F800000u) dz = 1.0f;
            sz = dz * 16777215.0f;
            if (hasFog) {
                float eyeZ = mv[2] * x + mv[6] * y + mv[10] * z + mv[14];
                float c = gl_fabsf(eyeZ);
                if (fogMode == IGFXGL_LINEAR) {
                    float f = (fogEnd - c) * invFogSpan;
                    uint32_t uf = gl_f2u(f);
                    if (uf >= 0x80000000u) {
                        col = gl_apply_fog_bgra(col, fogRgb, 0.0f);
                    } else if (uf < 0x3F800000u) {
                        col = gl_apply_fog_bgra(col, fogRgb, f);
                    }
                } else if (fogMode == IGFXGL_EXP) {
                    float f = gl_clampf(gl_expf(-fogDensity * c), 0.0f, 1.0f);
                    if (gl_f2u(f) < 0x3F800000u) col = gl_apply_fog_bgra(col, fogRgb, f);
                } else if (fogMode == IGFXGL_EXP2) {
                    float d = fogDensity * c;
                    float f = gl_clampf(gl_expf(-(d * d)), 0.0f, 1.0f);
                    if (gl_f2u(f) < 0x3F800000u) col = gl_apply_fog_bgra(col, fogRgb, f);
                }
            }
            x16 = gl_ftoi_round(sx * 65536.0f);
            y16 = gl_ftoi_round(sy * 65536.0f);
            z6  = gl_ftoi_round(sz * 64.0f) + 32;
            xp = x16 >> 16;
            yp = y16 >> 16;
            if (xp >= clipL && xp < clipR && yp >= 0 && yp < fbH &&
                (uint32_t)z6 <= 0x3FFFFFFFu &&
                gl_fabs_lt_u(sx, 0x45800000u) && gl_fabs_lt_u(sy, 0x45800000u)) {
                outVerts[i].x16 = x16;
                outVerts[i].y16 = y16;
                outVerts[i].z6  = z6;
                outVerts[i].color = col;
            } else {
                outVerts[i].x16 = 0;
                outVerts[i].y16 = 0;
                outVerts[i].z6  = (int32_t)IGFXGL_XF_OOB;
                outVerts[i].color = col;
            }
        } else {
            outVerts[i].x16 = 0;
            outVerts[i].y16 = 0;
            outVerts[i].z6  = (int32_t)(IGFXGL_XF_CLIPPED | (oc & 0x3Fu));
            outVerts[i].color = col;
        }
    }
}

void igfxgl_setup_indexed_line_slow(
    const IGFXGL_PIPELINE   *p,
    const IGFXGL_FB         *fb,
    const IGFXGL_PRIM_STATE *st,
    const IGFXGL_LINE_VERT  *objVerts,
    const IGFXGL_XFORM_V    *xfVerts,
    uint32_t                 i0,
    uint32_t                 i1,
    int                      isOpaque,
    int                      isFlat,
    int                      needZ,
    IGFXGL_COMPACT_LINE     *outLines,
    uint32_t                *outBounds,
    uint32_t                *ioOutN,
    int16_t                 *ioMinY,
    int16_t                 *ioMaxY,
    uint32_t                *ioFlatCnt,
    uint32_t                *ioSmoothCnt,
    uint32_t                *ioFbCnt)
{
    const IGFXGL_XFORM_V *va = &xfVerts[i0];
    const IGFXGL_XFORM_V *vb = &xfVerts[i1];
    const uint32_t za = (uint32_t)va->z6;
    const uint32_t zb = (uint32_t)vb->z6;
    const int hasFog = (st->flags & IGFXGL_PF_FOG) != 0u;
    const uint32_t fogRgb = st->fogColor;
    const int32_t clipL = fb->clipL, clipR = fb->clipR;
    const int32_t fbW = fb->width, fbH = fb->height;
    float x0, y0, z0, x1, y1, z1;
    uint32_t c0, c1;

    if ((za & zb & IGFXGL_XF_CLIPPED) != 0u && ((za & zb & 0x3Fu) != 0u)) {
        return;
    }
    if (((za | zb) & IGFXGL_XF_FLAG_MASK) == 0u) {
        x0 = (float)va->x16 * (1.0f / 65536.0f);
        y0 = (float)va->y16 * (1.0f / 65536.0f);
        z0 = (float)(va->z6 - 32) * (1.0f / 64.0f);
        c0 = va->color;
        x1 = (float)vb->x16 * (1.0f / 65536.0f);
        y1 = (float)vb->y16 * (1.0f / 65536.0f);
        z1 = (float)(vb->z6 - 32) * (1.0f / 64.0f);
        c1 = vb->color;
    } else {
        IGFXGL_VERT v0, v1;
        IGFXGL_CLIP_VERT ca, cb;
        IGFXGL_SCR_VERT sa, sb;
        int pl, rejected = 0;
        const float inv255 = 1.0f / 255.0f;
        gl_memzero(&v0, sizeof(v0));
        gl_memzero(&v1, sizeof(v1));
        v0.pos[0] = objVerts[i0].x; v0.pos[1] = objVerts[i0].y;
        v0.pos[2] = objVerts[i0].z; v0.pos[3] = 1.0f;
        v0.normal[2] = 1.0f;
        v0.color[0] = (float)((objVerts[i0].color >> 16) & 0xFFu) * inv255;
        v0.color[1] = (float)((objVerts[i0].color >>  8) & 0xFFu) * inv255;
        v0.color[2] = (float)( objVerts[i0].color        & 0xFFu) * inv255;
        v0.color[3] = (float)((objVerts[i0].color >> 24) & 0xFFu) * inv255;
        v1.pos[0] = objVerts[i1].x; v1.pos[1] = objVerts[i1].y;
        v1.pos[2] = objVerts[i1].z; v1.pos[3] = 1.0f;
        v1.normal[2] = 1.0f;
        v1.color[0] = (float)((objVerts[i1].color >> 16) & 0xFFu) * inv255;
        v1.color[1] = (float)((objVerts[i1].color >>  8) & 0xFFu) * inv255;
        v1.color[2] = (float)( objVerts[i1].color        & 0xFFu) * inv255;
        v1.color[3] = (float)((objVerts[i1].color >> 24) & 0xFFu) * inv255;
        gl_xform_vertex(p, &v0, &ca);
        gl_xform_vertex(p, &v1, &cb);
        for (pl = 0; pl < 6; pl++) {
            float da = gl_plane_dist(pl, ca.clip);
            float db = gl_plane_dist(pl, cb.clip);
            if (da < 0.0f && db < 0.0f) {
                rejected = 1;
                break;
            }
            if (da < 0.0f || db < 0.0f) {
                float t = da / (da - db);
                IGFXGL_CLIP_VERT mid;
                gl_lerp_clip(&ca, &cb, t, &mid);
                if (da < 0.0f) ca = mid;
                else cb = mid;
            }
        }
        if (rejected) return;
        gl_to_screen(p, fb, &ca, &sa);
        gl_to_screen(p, fb, &cb, &sb);
        x0 = sa.sx; y0 = sa.sy; z0 = sa.sz; c0 = sa.color;
        x1 = sb.sx; y1 = sb.sy; z1 = sb.sz; c1 = sb.color;
        if (hasFog) {
            if (sa.fog < 1.0f) c0 = gl_apply_fog_bgra(c0, fogRgb, sa.fog);
            if (sb.fog < 1.0f) c1 = gl_apply_fog_bgra(c1, fogRgb, sb.fog);
        }
    }
    gl_pack_compact_line(x0, y0, z0, x1, y1, z1, c0, c1,
                         isOpaque, isFlat, needZ,
                         clipL, clipR, fbW, fbH,
                         outLines, outBounds, ioOutN, ioMinY, ioMaxY,
                         ioFlatCnt, ioSmoothCnt, ioFbCnt);
}

void igfxgl_setup_indexed_lines_range(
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
    uint32_t k;
    uint32_t flatCnt = 0u, smoothCnt = 0u, fbCnt = 0u;
    int32_t mnAll = 32767, mxAll = 0;
    const uint32_t stFlags = st->flags;
    const int isFlat = (stFlags & IGFXGL_PF_FLAT) != 0u;
    const int isOpaque = !(stFlags & (IGFXGL_PF_BLEND | IGFXGL_PF_ALPHA_TEST |
                                      IGFXGL_PF_STENCIL_TEST)) &&
                         (stFlags & IGFXGL_PF_COLOR_MASK_ALL) && (fb->color != NULL);
    const int needZ = ((stFlags & (IGFXGL_PF_DEPTH_TEST | IGFXGL_PF_DEPTH_WRITE)) != 0u) &&
                      (fb->depth != NULL);
    const int32_t clipL = fb->clipL, clipR = fb->clipR;
    const int32_t fbH = fb->height;
    const uint32_t *idxPtr = indices + lineStart * 2u;
    IGFXGL_COMPACT_LINE *dst = outLines;
    uint32_t *dstBnd = outBounds;

    if (isOpaque && needZ) {
        for (k = 0u; k < lineCount; k++, idxPtr += 2u) {
            uint32_t i0 = idxPtr[0];
            uint32_t i1 = idxPtr[1];
            const IGFXGL_XFORM_V *va = &xfVerts[i0];
            const IGFXGL_XFORM_V *vb = &xfVerts[i1];
            uint32_t za = (uint32_t)va->z6;
            uint32_t zb = (uint32_t)vb->z6;

            if ((za & zb & IGFXGL_XF_CLIPPED) != 0u && ((za & zb & 0x3Fu) != 0u)) {
                continue;
            }
            if (((za | zb) & IGFXGL_XF_FLAG_MASK) == 0u) {
                int32_t x16 = va->x16, y16 = va->y16;
                int32_t dx = vb->x16 - x16;
                int32_t dy = vb->y16 - y16;
                uint32_t adx = (dx < 0) ? (uint32_t)(0u - (uint32_t)dx) : (uint32_t)dx;
                uint32_t ady = (dy < 0) ? (uint32_t)(0u - (uint32_t)dy) : (uint32_t)dy;
                uint32_t maxd = (adx >= ady) ? adx : ady;
                int32_t steps = (int32_t)((maxd + 32768u) >> 16);
                if ((uint32_t)(steps - 1) <= 255u) {
                    int32_t inv31 = g_invSteps31[steps];
                    int32_t dx16 = gl_mul_inv31(dx, inv31);
                    int32_t dy16 = gl_mul_inv31(dy, inv31);
                    int32_t yStartPx = y16 >> 16;
                    int32_t xEndPx = (x16 + steps * dx16) >> 16;
                    int32_t yEndPx = (y16 + steps * dy16) >> 16;
                    if ((uint32_t)(dy16 + 131071) <= 262142u &&
                        xEndPx >= clipL && xEndPx < clipR &&
                        yEndPx >= 0 && yEndPx < fbH) {
                        int32_t z6 = (int32_t)za;
                        int32_t dz6 = gl_mul_inv31((int32_t)zb - z6, inv31);
                        uint32_t zEnd = (uint32_t)z6 + (uint32_t)steps * (uint32_t)dz6;
                        if (zEnd <= 0x3FFFFFFFu &&
                            ((uint32_t)dz6 + 0x1FFFFFFFu) <= 0x3FFFFFFEu) {
                            int32_t yDiff = yEndPx - yStartPx;
                            int32_t yMask = yDiff >> 31;
                            int32_t minY32 = yStartPx + (yDiff & yMask);
                            int32_t maxY32 = (yEndPx - (yDiff & yMask)) + 1;
                            uint32_t c0 = va->color;
                            uint32_t c1 = vb->color;
                            uint32_t same = (uint32_t)(isFlat || (c0 == c1));
                            int32_t dMin = minY32 - mnAll;
                            int32_t dMax = maxY32 - mxAll;
                            flatCnt += same;
                            smoothCnt += (1u - same);
                            dst->u.i.x16 = x16;
                            dst->u.i.y16 = y16;
                            dst->u.i.dx16 = dx16;
                            dst->u.i.dy16 = dy16;
                            dst->u.i.z6 = z6;
                            dst->u.i.dz6 = dz6;
                            dst->c0 = c0;
                            dst->c1 = c1;
                            dst->steps = (uint16_t)steps;
                            dst->flags = (uint16_t)(IGFXGL_CLF_ZSAFE | (same << 2));
                            *dstBnd = (uint32_t)(uint16_t)minY32 | ((uint32_t)(uint16_t)maxY32 << 16);
                            dst++;
                            dstBnd++;
                            mnAll += dMin & (dMin >> 31);
                            mxAll += dMax & ~(dMax >> 31);
                            continue;
                        }
                    }
                }
            }
            {
                uint32_t outN = (uint32_t)(dst - outLines);
                int16_t mnS = (int16_t)mnAll, mxS = (int16_t)mxAll;
                igfxgl_setup_indexed_line_slow(p, fb, st, objVerts, xfVerts, i0, i1,
                                               1, isFlat, 1,
                                               outLines, outBounds, &outN, &mnS, &mxS,
                                               &flatCnt, &smoothCnt, &fbCnt);
                dst = outLines + outN;
                dstBnd = outBounds + outN;
                mnAll = mnS;
                mxAll = mxS;
            }
        }
    } else {
        for (k = 0u; k < lineCount; k++, idxPtr += 2u) {
            uint32_t i0 = idxPtr[0];
            uint32_t i1 = idxPtr[1];
            const IGFXGL_XFORM_V *va = &xfVerts[i0];
            const IGFXGL_XFORM_V *vb = &xfVerts[i1];
            uint32_t za = (uint32_t)va->z6;
            uint32_t zb = (uint32_t)vb->z6;

            if ((za & zb & IGFXGL_XF_CLIPPED) != 0u && ((za & zb & 0x3Fu) != 0u)) {
                continue;
            }
            if (((za | zb) & IGFXGL_XF_FLAG_MASK) == 0u && isOpaque) {
                int32_t x16 = va->x16, y16 = va->y16;
                int32_t dx = vb->x16 - x16;
                int32_t dy = vb->y16 - y16;
                uint32_t adx = (dx < 0) ? (uint32_t)(0u - (uint32_t)dx) : (uint32_t)dx;
                uint32_t ady = (dy < 0) ? (uint32_t)(0u - (uint32_t)dy) : (uint32_t)dy;
                uint32_t maxd = (adx >= ady) ? adx : ady;
                int32_t steps = (int32_t)((maxd + 32768u) >> 16);
                if ((uint32_t)(steps - 1) <= 255u) {
                    int32_t inv31 = g_invSteps31[steps];
                    int32_t dx16 = gl_mul_inv31(dx, inv31);
                    int32_t dy16 = gl_mul_inv31(dy, inv31);
                    int32_t yStartPx = y16 >> 16;
                    int32_t xEndPx = (x16 + steps * dx16) >> 16;
                    int32_t yEndPx = (y16 + steps * dy16) >> 16;
                    if ((uint32_t)(dy16 + 131071) <= 262142u &&
                        xEndPx >= clipL && xEndPx < clipR &&
                        yEndPx >= 0 && yEndPx < fbH) {
                        int32_t yDiff = yEndPx - yStartPx;
                        int32_t yMask = yDiff >> 31;
                        int32_t minY32 = yStartPx + (yDiff & yMask);
                        int32_t maxY32 = (yEndPx - (yDiff & yMask)) + 1;
                        uint32_t c0 = va->color;
                        uint32_t c1 = vb->color;
                        uint32_t same = (uint32_t)(isFlat || (c0 == c1));
                        int32_t dMin = minY32 - mnAll;
                        int32_t dMax = maxY32 - mxAll;
                        flatCnt += same;
                        smoothCnt += (1u - same);
                        dst->u.i.x16 = x16;
                        dst->u.i.y16 = y16;
                        dst->u.i.dx16 = dx16;
                        dst->u.i.dy16 = dy16;
                        dst->u.i.z6 = 0;
                        dst->u.i.dz6 = 0;
                        dst->c0 = c0;
                        dst->c1 = c1;
                        dst->steps = (uint16_t)steps;
                        dst->flags = (uint16_t)(IGFXGL_CLF_ZSAFE | (same << 2));
                        *dstBnd = (uint32_t)(uint16_t)minY32 | ((uint32_t)(uint16_t)maxY32 << 16);
                        dst++;
                        dstBnd++;
                        mnAll += dMin & (dMin >> 31);
                        mxAll += dMax & ~(dMax >> 31);
                        continue;
                    }
                }
            }
            {
                uint32_t outN = (uint32_t)(dst - outLines);
                int16_t mnS = (int16_t)mnAll, mxS = (int16_t)mxAll;
                igfxgl_setup_indexed_line_slow(p, fb, st, objVerts, xfVerts, i0, i1,
                                               isOpaque, isFlat, needZ,
                                               outLines, outBounds, &outN, &mnS, &mxS,
                                               &flatCnt, &smoothCnt, &fbCnt);
                dst = outLines + outN;
                dstBnd = outBounds + outN;
                mnAll = mnS;
                mxAll = mxS;
            }
        }
    }

    if (outCount) *outCount = (uint32_t)(dst - outLines);
    if (outMinY) *outMinY = (int16_t)mnAll;
    if (outMaxY) *outMaxY = (int16_t)mxAll;
    if (outStats) {
        outStats[0] = flatCnt;
        outStats[1] = smoothCnt;
        outStats[2] = fbCnt;
    }
}

void igfxgl_xform_lines_range(
    const IGFXGL_PIPELINE   *p,
    const IGFXGL_FB         *fb,
    const IGFXGL_PRIM_STATE *st,
    const IGFXGL_VERT       *verts,
    uint32_t                 lineStart,
    uint32_t                 lineCount,
    IGFXGL_COMPACT_LINE     *outLines,
    uint32_t                *outBounds,
    uint32_t                *outCount,
    int16_t                 *outMinY,
    int16_t                 *outMaxY,
    uint32_t                 outStats[3])
{
    float lastCol[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    uint32_t lastPk = 0u;
    int lastValid = 0;
    int hasPrev = 0, prevUnclipped = 0;
    float prevPos[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    float prevCol[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    float prevZ1 = 0.0f, prevF1 = 1.0f;
    uint32_t prevC1 = 0u, prevFogC1 = 0u;
    IGFXGL_POS_VERT prevPv1;
    uint32_t k, outN = 0u;
    uint32_t flatCnt = 0u, smoothCnt = 0u, fbCnt = 0u;
    int16_t mnAll = 32767, mxAll = 0;
    const uint32_t stFlags = st->flags;
    const int doLight = p->lightingEnable;
    const int doFog = p->fogEnable;
    const int hasFog = (stFlags & IGFXGL_PF_FOG) != 0u;
    const int isFlat = (stFlags & IGFXGL_PF_FLAT) != 0u;
    const int isOpaque = !(stFlags & (IGFXGL_PF_BLEND | IGFXGL_PF_ALPHA_TEST |
                                      IGFXGL_PF_STENCIL_TEST)) &&
                         (stFlags & IGFXGL_PF_COLOR_MASK_ALL) && (fb->color != NULL);
    const int needZ = ((stFlags & (IGFXGL_PF_DEPTH_TEST | IGFXGL_PF_DEPTH_WRITE)) != 0u) &&
                      (fb->depth != NULL);
    const uint32_t fogRgb = st->fogColor;
    const int32_t clipL = fb->clipL;
    const int32_t clipR = fb->clipR;
    const int32_t fbH = fb->height;

    gl_memzero(&prevPv1, sizeof(prevPv1));

    for (k = 0u; k < lineCount; k++) {
        const IGFXGL_VERT *v0 = &verts[(lineStart + k) * 2u];
        const IGFXGL_VERT *v1 = v0 + 1;
        IGFXGL_POS_VERT pv0, pv1;
        int reusedPos = 0, reusedC0Fog = 0;
        float x0, y0, z0, x1, y1, z1, f0, f1;
        uint32_t c0, c1;

        if (hasPrev &&
            v0->pos[0] == prevPos[0] &&
            v0->pos[1] == prevPos[1] &&
            v0->pos[2] == prevPos[2] &&
            v0->pos[3] == prevPos[3]) {
            pv0 = prevPv1;
            pv0.src = v0;
            reusedPos = 1;
        } else {
            gl_xform_pos(p, fb, v0, &pv0);
        }
        gl_xform_pos(p, fb, v1, &pv1);

        if ((pv0.outcode & pv1.outcode) != 0u) {
            prevPos[0] = v1->pos[0]; prevPos[1] = v1->pos[1];
            prevPos[2] = v1->pos[2]; prevPos[3] = v1->pos[3];
            prevPv1 = pv1;
            hasPrev = 1;
            prevUnclipped = 0;
            continue;
        }
        if ((pv0.outcode | pv1.outcode) == 0u) {
            x0 = pv0.sx; y0 = pv0.sy;
            x1 = pv1.sx; y1 = pv1.sy;
            if (reusedPos && prevUnclipped && !doLight &&
                v0->color[0] == prevCol[0] &&
                v0->color[1] == prevCol[1] &&
                v0->color[2] == prevCol[2] &&
                v0->color[3] == prevCol[3]) {
                z0 = prevZ1;
                c0 = hasFog ? prevFogC1 : prevC1;
                f0 = prevF1;
                reusedC0Fog = 1;
            } else {
                gl_finish_line_vert_tls(p, &pv0, doLight, doFog,
                                        lastCol, &lastPk, &lastValid, &z0, &c0, &f0);
            }
            gl_finish_line_vert_tls(p, &pv1, doLight, doFog,
                                    lastCol, &lastPk, &lastValid, &z1, &c1, &f1);
            prevPos[0] = v1->pos[0]; prevPos[1] = v1->pos[1];
            prevPos[2] = v1->pos[2]; prevPos[3] = v1->pos[3];
            prevCol[0] = v1->color[0]; prevCol[1] = v1->color[1];
            prevCol[2] = v1->color[2]; prevCol[3] = v1->color[3];
            prevPv1 = pv1;
            prevZ1 = z1; prevC1 = c1; prevF1 = f1;
            if (hasFog) {
                if (f1 < 1.0f) {
                    c1 = gl_apply_fog_bgra(c1, fogRgb, f1);
                }
                prevFogC1 = c1;
                if (!reusedC0Fog && f0 < 1.0f) {
                    c0 = gl_apply_fog_bgra(c0, fogRgb, f0);
                }
            } else {
                prevFogC1 = c1;
            }
            hasPrev = 1;
            prevUnclipped = 1;
        } else {
            IGFXGL_CLIP_VERT ca, cb;
            IGFXGL_SCR_VERT sa, sb;
            int pl, rejected = 0;
            prevPos[0] = v1->pos[0]; prevPos[1] = v1->pos[1];
            prevPos[2] = v1->pos[2]; prevPos[3] = v1->pos[3];
            prevPv1 = pv1;
            hasPrev = 1;
            prevUnclipped = 0;

            gl_xform_vertex(p, v0, &ca);
            gl_xform_vertex(p, v1, &cb);
            for (pl = 0; pl < 6; pl++) {
                float da = gl_plane_dist(pl, ca.clip);
                float db = gl_plane_dist(pl, cb.clip);
                if (da < 0.0f && db < 0.0f) {
                    rejected = 1;
                    break;
                }
                if (da < 0.0f || db < 0.0f) {
                    float t = da / (da - db);
                    IGFXGL_CLIP_VERT mid;
                    gl_lerp_clip(&ca, &cb, t, &mid);
                    if (da < 0.0f) ca = mid;
                    else cb = mid;
                }
            }
            if (rejected) continue;
            gl_to_screen(p, fb, &ca, &sa);
            gl_to_screen(p, fb, &cb, &sb);
            x0 = sa.sx; y0 = sa.sy; z0 = sa.sz; c0 = sa.color; f0 = sa.fog;
            x1 = sb.sx; y1 = sb.sy; z1 = sb.sz; c1 = sb.color; f1 = sb.fog;
            if (hasFog) {
                if (f0 < 1.0f) c0 = gl_apply_fog_bgra(c0, fogRgb, f0);
                if (f1 < 1.0f) c1 = gl_apply_fog_bgra(c1, fogRgb, f1);
            }
        }

        gl_pack_compact_line(x0, y0, z0, x1, y1, z1, c0, c1,
                             isOpaque, isFlat, needZ,
                             clipL, clipR, fb->width, fbH,
                             outLines, outBounds, &outN, &mnAll, &mxAll,
                             &flatCnt, &smoothCnt, &fbCnt);
    }

    if (outCount) *outCount = outN;
    if (outMinY) *outMinY = mnAll;
    if (outMaxY) *outMaxY = mxAll;
    if (outStats) {
        outStats[0] = flatCnt;
        outStats[1] = smoothCnt;
        outStats[2] = fbCnt;
    }
}

static __inline int32_t gl_div_ceil_i32(int32_t a, int32_t b) {
    if (a >= 0) return (a + b - 1) / b;
    return a / b;
}

static __inline int32_t gl_div_floor_i32(int32_t a, int32_t b) {
    if (a >= 0) return a / b;
    return (a - b + 1) / b;
}

static __inline int gl_clip_fast_line_y(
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
    int32_t yEnd16 = y16 + count * dy16;
    int32_t iStart = 0, iEnd = count;

    if (!(y16 >= loY && y16 <= hiY && yEnd16 >= loY && yEnd16 <= hiY)) {
        if (dy16 == 0) {
            if (y16 < loY || y16 > hiY) return 0;
        } else if (dy16 > 0) {
            int32_t t0 = gl_div_ceil_i32(loY - y16, dy16);
            int32_t t1 = gl_div_floor_i32(hiY - y16, dy16);
            if (t0 > iStart) iStart = t0;
            if (t1 < iEnd) iEnd = t1;
        } else {
            int32_t pdy = -dy16;
            int32_t t0 = gl_div_ceil_i32(y16 - hiY, pdy);
            int32_t t1 = gl_div_floor_i32(y16 - loY, pdy);
            if (t0 > iStart) iStart = t0;
            if (t1 < iEnd) iEnd = t1;
        }
        if (iStart > iEnd) return 0;
    }
    if (iStart != 0) {
        *ioX16 += iStart * dx16;
        *ioY16 = y16 + iStart * dy16;
        *ioZ6 += iStart * dz6;
    }
    *ioCount = iEnd - iStart;
    *outIStart = iStart;
    return 1;
}

static void gl_raster_compact_line_fallback(
    const IGFXGL_COMPACT_LINE *ln,
    const IGFXGL_PRIM_STATE   *st,
    IGFXGL_FB                 *fb,
    int32_t clipL, int32_t clipT, int32_t clipR, int32_t clipB)
{
    IGFXGL_PRIM_STATE stNoFog = *st;
    IGFXGL_SCR_VERT a, b;
    stNoFog.flags &= ~IGFXGL_PF_FOG;
    a.sx = ln->u.f.x0; a.sy = ln->u.f.y0; a.sz = ln->u.f.z0;
    a.invW = 1.0f; a.color = ln->c0; a.fog = 1.0f;
    b.sx = ln->u.f.x1; b.sy = ln->u.f.y1; b.sz = ln->u.f.z1;
    b.invW = 1.0f; b.color = ln->c1; b.fog = 1.0f;
    gl_raster_line_verts(&a, &b, &stNoFog, fb, clipL, clipT, clipR, clipB);
}

static __inline void gl_fast_line_smooth_step_prep(
    const IGFXGL_COMPACT_LINE *ln,
    int32_t iStart,
    int32_t count,
    int32_t *outR, int32_t *outG, int32_t *outB, int32_t *outA,
    int32_t *outDR, int32_t *outDG, int32_t *outDB, int32_t *outDA,
    int *outCSafe)
{
    uint32_t cA = ln->c0, cB = ln->c1;
    int32_t rA = (int32_t)((cA >> 16) & 0xFFu);
    int32_t gA = (int32_t)((cA >>  8) & 0xFFu);
    int32_t bA = (int32_t)( cA        & 0xFFu);
    int32_t aA = (int32_t)((cA >> 24) & 0xFFu);
    int32_t dr, dg, db, da, r16, g16, b16, a16;

    if (ln->steps <= 256u) {
        int32_t inv16 = g_inv16[ln->steps];
        dr = ((int32_t)((cB >> 16) & 0xFFu) - rA) * inv16;
        dg = ((int32_t)((cB >>  8) & 0xFFu) - gA) * inv16;
        db = ((int32_t)( cB        & 0xFFu) - bA) * inv16;
        da = ((int32_t)((cB >> 24) & 0xFFu) - aA) * inv16;
        r16 = (rA << 16) + 32768 + iStart * dr;
        g16 = (gA << 16) + 32768 + iStart * dg;
        b16 = (bA << 16) + 32768 + iStart * db;
        a16 = (aA << 16) + 32768 + iStart * da;
        *outR = r16; *outG = g16; *outB = b16; *outA = a16;
        *outDR = dr; *outDG = dg; *outDB = db; *outDA = da;
        *outCSafe = 1;
        return;
    }
    {
        float inv = 1.0f / (float)ln->steps;
        int32_t rE, gE, bE, aE;
        dr = gl_ftoi_round((float)((int32_t)((cB >> 16) & 0xFFu) - rA) * inv * 65536.0f);
        dg = gl_ftoi_round((float)((int32_t)((cB >>  8) & 0xFFu) - gA) * inv * 65536.0f);
        db = gl_ftoi_round((float)((int32_t)( cB        & 0xFFu) - bA) * inv * 65536.0f);
        da = gl_ftoi_round((float)((int32_t)((cB >> 24) & 0xFFu) - aA) * inv * 65536.0f);
        r16 = (rA << 16) + 32768 + iStart * dr;
        g16 = (gA << 16) + 32768 + iStart * dg;
        b16 = (bA << 16) + 32768 + iStart * db;
        a16 = (aA << 16) + 32768 + iStart * da;
        rE = r16 + count * dr;
        gE = g16 + count * dg;
        bE = b16 + count * db;
        aE = a16 + count * da;
        *outR = r16; *outG = g16; *outB = b16; *outA = a16;
        *outDR = dr; *outDG = dg; *outDB = db; *outDA = da;
        *outCSafe = (r16 >= 0 && r16 < 0x01000000 && rE >= 0 && rE < 0x01000000 &&
                     g16 >= 0 && g16 < 0x01000000 && gE >= 0 && gE < 0x01000000 &&
                     b16 >= 0 && b16 < 0x01000000 && bE >= 0 && bE < 0x01000000 &&
                     a16 >= 0 && a16 < 0x01000000 && aE >= 0 && aE < 0x01000000);
    }
}

void igfxgl_pipeline_build_line_bins(
    IGFXGL_PIPELINE *p,
    int32_t          yStart,
    int32_t          yEnd,
    int32_t          stripH)
{
    uint32_t counts[IGFXGL_MAX_STRIPS];
    uint32_t cursor[IGFXGL_MAX_STRIPS];
    int32_t numStrips, s, sl;
    uint32_t k, total = 0u;
    int shift = 0;

    if (!p) return;
    p->binValid = 0;
    if (!p->fastLineBounds || p->fastLineNumSlices <= 0 || yStart >= yEnd || stripH <= 0) {
        return;
    }

    numStrips = (yEnd - yStart + stripH - 1) / stripH;
    if (numStrips > (int32_t)IGFXGL_MAX_STRIPS) {
        stripH = (yEnd - yStart + (int32_t)IGFXGL_MAX_STRIPS - 1) / (int32_t)IGFXGL_MAX_STRIPS;
        numStrips = (yEnd - yStart + stripH - 1) / stripH;
    }
    if (numStrips <= 0) return;
    if (stripH == 64) shift = 6;
    else if (stripH == 32) shift = 5;

    for (s = 0; s < numStrips; s++) {
        counts[s] = 0u;
        cursor[s] = 0u;
    }

    for (sl = 0; sl < p->fastLineNumSlices; sl++) {
        uint32_t start = p->fastLineSliceStart[sl];
        uint32_t cnt = p->fastLineSliceCount[sl];
        for (k = 0u; k < cnt; k++) {
            uint32_t bnd = p->fastLineBounds[start + k];
            int32_t mn = (int16_t)(bnd & 0xFFFFu);
            int32_t mx = (int16_t)(bnd >> 16);
            int32_t s0, s1;
            if (mx <= yStart || mn >= yEnd) continue;
            if (mn < yStart) mn = yStart;
            if (mx > yEnd) mx = yEnd;
            if (shift != 0) {
                s0 = (mn - yStart) >> shift;
                s1 = (mx - 1 - yStart) >> shift;
            } else {
                s0 = (mn - yStart) / stripH;
                s1 = (mx - 1 - yStart) / stripH;
            }
            if (s0 < 0) s0 = 0;
            if (s1 >= numStrips) s1 = numStrips - 1;
            if (s1 < s0) continue;
            for (s = s0; s <= s1; s++) counts[s]++;
        }
    }

    p->binOffset[0] = 0u;
    for (s = 0; s < numStrips; s++) {
        cursor[s] = total;
        total += counts[s];
        p->binOffset[s + 1] = total;
    }

    if (total == 0u) {
        p->binNumStrips = numStrips;
        p->binYStart = yStart;
        p->binStripH = stripH;
        p->binValid = 1;
        return;
    }

    if (!p->binIdx || p->binCap < total) {
        uint32_t newCap = p->binCap ? p->binCap : 4096u;
        uint16_t *nb;
        while (newCap < total) newCap *= 2u;
        nb = (uint16_t *)gl_realloc(p->binIdx, (size_t)newCap * sizeof(uint16_t));
        if (!nb) return;
        p->binIdx = nb;
        p->binCap = newCap;
    }

    for (sl = 0; sl < p->fastLineNumSlices; sl++) {
        uint32_t start = p->fastLineSliceStart[sl];
        uint32_t cnt = p->fastLineSliceCount[sl];
        for (k = 0u; k < cnt; k++) {
            uint32_t idx = start + k;
            uint32_t bnd = p->fastLineBounds[idx];
            int32_t mn = (int16_t)(bnd & 0xFFFFu);
            int32_t mx = (int16_t)(bnd >> 16);
            int32_t s0, s1;
            if (mx <= yStart || mn >= yEnd) continue;
            if (mn < yStart) mn = yStart;
            if (mx > yEnd) mx = yEnd;
            if (shift != 0) {
                s0 = (mn - yStart) >> shift;
                s1 = (mx - 1 - yStart) >> shift;
            } else {
                s0 = (mn - yStart) / stripH;
                s1 = (mx - 1 - yStart) / stripH;
            }
            if (s0 < 0) s0 = 0;
            if (s1 >= numStrips) s1 = numStrips - 1;
            if (s1 < s0) continue;
            for (s = s0; s <= s1; s++) {
                p->binIdx[cursor[s]++] = (uint16_t)idx;
            }
        }
    }

    p->binNumStrips = numStrips;
    p->binYStart = yStart;
    p->binStripH = stripH;
    p->binValid = 1;
}

#define IGFXGL_FAST_STRIP_LOOP(FLAT_PX_OP, SMOOTH_PX_OP) do { \
    for (k = kStart; k < kEnd; k++) { \
        const IGFXGL_COMPACT_LINE *ln = &lines[binIdx[k]]; \
        if (ln->flags & IGFXGL_CLF_FALLBACK) { \
            gl_raster_compact_line_fallback(ln, st, fb, clipL, clipT, clipR, clipB); \
            continue; \
        } \
        if (ln->steps == 0u) { \
            int32_t py = ln->u.i.y16; \
            if (py >= clipT && py < clipB) { \
                int32_t idx = ln->u.i.x16; \
                int32_t z6 = ln->u.i.z6; \
                uint32_t flatPx = ln->c1; \
                (void)z6; \
                FLAT_PX_OP; \
            } \
            continue; \
        } \
        { \
            int32_t x16 = ln->u.i.x16, y16 = ln->u.i.y16; \
            int32_t dx16 = ln->u.i.dx16, dy16 = ln->u.i.dy16; \
            int32_t z6 = ln->u.i.z6, dz6 = ln->u.i.dz6; \
            int32_t count = (int32_t)ln->steps, iStart = 0, i; \
            if (!gl_clip_fast_line_y(clipT, clipB, &x16, &y16, dx16, dy16, \
                                     &z6, dz6, &count, &iStart)) { \
                continue; \
            } \
            { \
                int32_t rowOff = (y16 >> 16) * w; \
                int32_t rowStep = (dy16 >= 0) ? w : -w; \
                int32_t rowStep2 = rowStep + rowStep; \
                uint32_t yf = (dy16 >= 0) ? (uint32_t)(y16 & 0xFFFF) \
                                          : (65535u - (uint32_t)(y16 & 0xFFFF)); \
                uint32_t ady = (uint32_t)((dy16 >= 0) ? dy16 : -dy16); \
                if (ln->flags & IGFXGL_CLF_SAME_COL) { \
                    uint32_t flatPx = ln->c1; \
                    for (i = 0; i <= count; i++) { \
                        int32_t idx = rowOff + (x16 >> 16); \
                        FLAT_PX_OP; \
                        x16 += dx16; z6 += dz6; \
                        GL_LINE_STEP_ROW(); \
                    } \
                } else if (ln->steps <= 256u) { \
                    uint32_t cA = ln->c0, cB = ln->c1; \
                    int32_t inv16 = g_inv16[ln->steps]; \
                    int32_t rA = (int32_t)((cA >> 16) & 0xFFu); \
                    int32_t gA = (int32_t)((cA >>  8) & 0xFFu); \
                    int32_t bA = (int32_t)( cA        & 0xFFu); \
                    int32_t dr16 = ((int32_t)((cB >> 16) & 0xFFu) - rA) * inv16; \
                    int32_t dg16 = ((int32_t)((cB >>  8) & 0xFFu) - gA) * inv16; \
                    int32_t db16 = ((int32_t)( cB        & 0xFFu) - bA) * inv16; \
                    int32_t r16 = (rA << 16) + 32768 + iStart * dr16; \
                    int32_t g16 = (gA << 16) + 32768 + iStart * dg16; \
                    int32_t b16 = (bA << 16) + 32768 + iStart * db16; \
                    if ((cA & 0xFF000000u) == (cB & 0xFF000000u)) { \
                        uint32_t aMask = cA & 0xFF000000u; \
                        for (i = 0; i <= count; i++) { \
                            int32_t idx = rowOff + (x16 >> 16); \
                            SMOOTH_PX_OP(aMask | ((uint32_t)(r16 & 0x00FF0000)) | \
                                         ((uint32_t)(g16 & 0x00FF0000) >> 8) | \
                                         ((uint32_t)b16 >> 16)); \
                            x16 += dx16; z6 += dz6; \
                            r16 += dr16; g16 += dg16; b16 += db16; \
                            GL_LINE_STEP_ROW(); \
                        } \
                    } else { \
                        int32_t aA = (int32_t)((cA >> 24) & 0xFFu); \
                        int32_t da16 = ((int32_t)((cB >> 24) & 0xFFu) - aA) * inv16; \
                        int32_t a16 = (aA << 16) + 32768 + iStart * da16; \
                        for (i = 0; i <= count; i++) { \
                            int32_t idx = rowOff + (x16 >> 16); \
                            SMOOTH_PX_OP(gl_pack_c16(r16, g16, b16, a16)); \
                            x16 += dx16; z6 += dz6; \
                            r16 += dr16; g16 += dg16; b16 += db16; a16 += da16; \
                            GL_LINE_STEP_ROW(); \
                        } \
                    } \
                } else { \
                    int32_t _r16, _g16, _b16, _a16, _dr16, _dg16, _db16, _da16; \
                    int _cSafe; \
                    gl_fast_line_smooth_step_prep(ln, iStart, count, \
                                                  &_r16, &_g16, &_b16, &_a16, \
                                                  &_dr16, &_dg16, &_db16, &_da16, \
                                                  &_cSafe); \
                    if (_cSafe) { \
                        for (i = 0; i <= count; i++) { \
                            int32_t idx = rowOff + (x16 >> 16); \
                            SMOOTH_PX_OP(gl_pack_c16(_r16, _g16, _b16, _a16)); \
                            x16 += dx16; z6 += dz6; \
                            _r16 += _dr16; _g16 += _dg16; _b16 += _db16; _a16 += _da16; \
                            GL_LINE_STEP_ROW(); \
                        } \
                    } else { \
                        for (i = 0; i <= count; i++) { \
                            int32_t idx = rowOff + (x16 >> 16); \
                            SMOOTH_PX_OP(gl_pack_bgra((uint8_t)gl_clamp_c8(_r16), \
                                                      (uint8_t)gl_clamp_c8(_g16), \
                                                      (uint8_t)gl_clamp_c8(_b16), \
                                                      (uint8_t)gl_clamp_c8(_a16))); \
                            x16 += dx16; z6 += dz6; \
                            _r16 += _dr16; _g16 += _dg16; _b16 += _db16; _a16 += _da16; \
                            GL_LINE_STEP_ROW(); \
                        } \
                    } \
                } \
            } \
        } \
    } \
} while (0)

#define GL_SM_NO_Z(PX)      do { cBuf[idx] = (PX); } while (0)
#define GL_SM_WR_Z(PX)      do { zBuf[idx] = (uint32_t)(z6 >> 6); cBuf[idx] = (PX); } while (0)
#define GL_SM_LESS_W(PX)    do { uint32_t _zu = (uint32_t)(z6 >> 6); if (_zu < zBuf[idx]) { zBuf[idx] = _zu; cBuf[idx] = (PX); } } while (0)
#define GL_SM_LEQ_W(PX)     do { uint32_t _zu = (uint32_t)(z6 >> 6); if (_zu <= zBuf[idx]) { zBuf[idx] = _zu; cBuf[idx] = (PX); } } while (0)
#define GL_SM_LESS_R(PX)    do { if ((uint32_t)(z6 >> 6) < zBuf[idx]) cBuf[idx] = (PX); } while (0)
#define GL_SM_LEQ_R(PX)     do { if ((uint32_t)(z6 >> 6) <= zBuf[idx]) cBuf[idx] = (PX); } while (0)
#define GL_SM_GEN(PX)       do { uint32_t _zu = (uint32_t)(z6 >> 6); if (gl_cmp_func(depthFunc, _zu, zBuf[idx])) { if (dWrite) zBuf[idx] = _zu; cBuf[idx] = (PX); } } while (0)

void igfxgl_raster_fast_lines_bin(
    const IGFXGL_PIPELINE *p,
    IGFXGL_FB             *fb,
    int32_t                stripIdx,
    int32_t                clipT,
    int32_t                clipB)
{
    int32_t clipL, clipR, w;
    uint32_t k, kStart, kEnd, flags, dTest, dWrite;
    uint16_t depthFunc;
    int isOpaque;
    uint32_t *cBuf, *zBuf;
    const IGFXGL_PRIM_STATE *st;
    const IGFXGL_COMPACT_LINE *lines;
    const uint16_t *binIdx;

    if (!p || !fb || !p->binValid || stripIdx < 0 || stripIdx >= p->binNumStrips) {
        igfxgl_raster_fast_lines_band(p, fb, clipT, clipB);
        return;
    }
    clipL = fb->clipL;
    clipR = fb->clipR;
    if (fb->clipT > clipT) clipT = fb->clipT;
    if (fb->clipB < clipB) clipB = fb->clipB;
    if (!p->fastLines || !p->binIdx || clipL >= clipR || clipT >= clipB) {
        return;
    }

    st = &p->fastLineState;
    flags = st->flags;
    dTest = flags & IGFXGL_PF_DEPTH_TEST;
    dWrite = flags & IGFXGL_PF_DEPTH_WRITE;
    depthFunc = st->depthFunc;
    cBuf = fb->color;
    zBuf = fb->depth;
    w = fb->width;
    lines = p->fastLines;
    binIdx = p->binIdx;
    isOpaque = !(flags & (IGFXGL_PF_BLEND | IGFXGL_PF_ALPHA_TEST |
                          IGFXGL_PF_STENCIL_TEST)) &&
               (flags & IGFXGL_PF_COLOR_MASK_ALL) && (cBuf != NULL);

    kStart = p->binOffset[stripIdx];
    kEnd = p->binOffset[stripIdx + 1];
    if (kStart >= kEnd) return;

    if (isOpaque) {
        if (!dTest || !zBuf) {
            if (!dWrite || !zBuf) {
                IGFXGL_FAST_STRIP_LOOP({ cBuf[idx] = flatPx; }, GL_SM_NO_Z);
                return;
            }
            IGFXGL_FAST_STRIP_LOOP({ zBuf[idx] = (uint32_t)(z6 >> 6); cBuf[idx] = flatPx; }, GL_SM_WR_Z);
            return;
        }
        if (dWrite && depthFunc == IGFXGL_LESS) {
            IGFXGL_FAST_STRIP_LOOP(
                { uint32_t zu = (uint32_t)(z6 >> 6); if (zu < zBuf[idx]) { zBuf[idx] = zu; cBuf[idx] = flatPx; } },
                GL_SM_LESS_W);
            return;
        }
        if (dWrite && depthFunc == IGFXGL_LEQUAL) {
            IGFXGL_FAST_STRIP_LOOP(
                { uint32_t zu = (uint32_t)(z6 >> 6); if (zu <= zBuf[idx]) { zBuf[idx] = zu; cBuf[idx] = flatPx; } },
                GL_SM_LEQ_W);
            return;
        }
        if (!dWrite && depthFunc == IGFXGL_LESS) {
            IGFXGL_FAST_STRIP_LOOP(
                { if ((uint32_t)(z6 >> 6) < zBuf[idx]) cBuf[idx] = flatPx; },
                GL_SM_LESS_R);
            return;
        }
        if (!dWrite && depthFunc == IGFXGL_LEQUAL) {
            IGFXGL_FAST_STRIP_LOOP(
                { if ((uint32_t)(z6 >> 6) <= zBuf[idx]) cBuf[idx] = flatPx; },
                GL_SM_LEQ_R);
            return;
        }
        IGFXGL_FAST_STRIP_LOOP(
            { uint32_t zu = (uint32_t)(z6 >> 6); if (gl_cmp_func(depthFunc, zu, zBuf[idx])) { if (dWrite) zBuf[idx] = zu; cBuf[idx] = flatPx; } },
            GL_SM_GEN);
        return;
    }

    for (k = kStart; k < kEnd; k++) {
        gl_raster_compact_line_fallback(&lines[binIdx[k]], st, fb, clipL, clipT, clipR, clipB);
    }
}

#undef GL_SM_NO_Z
#undef GL_SM_WR_Z
#undef GL_SM_LESS_W
#undef GL_SM_LEQ_W
#undef GL_SM_LESS_R
#undef GL_SM_LEQ_R
#undef GL_SM_GEN
#undef IGFXGL_FAST_STRIP_LOOP

void igfxgl_raster_fast_lines_band(
    const IGFXGL_PIPELINE *p,
    IGFXGL_FB             *fb,
    int32_t                bandY0,
    int32_t                bandY1)
{
    int32_t clipL, clipR, clipT, clipB, sl, w;
    uint32_t k, flags, dTest, dWrite;
    const IGFXGL_PRIM_STATE *st;
    if (!p || !fb || !p->fastLines || !p->fastLineBounds) return;
    clipL = fb->clipL;
    clipR = fb->clipR;
    clipT = (bandY0 > fb->clipT) ? bandY0 : fb->clipT;
    clipB = (bandY1 < fb->clipB) ? bandY1 : fb->clipB;
    if (clipL >= clipR || clipT >= clipB) return;

    st = &p->fastLineState;
    flags = st->flags;
    dTest = flags & IGFXGL_PF_DEPTH_TEST;
    dWrite = flags & IGFXGL_PF_DEPTH_WRITE;
    w = fb->width;

    for (sl = 0; sl < p->fastLineNumSlices; sl++) {
        uint32_t start = p->fastLineSliceStart[sl];
        uint32_t cnt = p->fastLineSliceCount[sl];
        for (k = 0u; k < cnt; k++) {
            uint32_t idx = start + k;
            uint32_t bnd = p->fastLineBounds[idx];
            int32_t mn = (int16_t)(bnd & 0xFFFFu);
            int32_t mx = (int16_t)(bnd >> 16);
            const IGFXGL_COMPACT_LINE *ln;
            if (mx <= clipT || mn >= clipB) continue;
            ln = &p->fastLines[idx];
            if (ln->flags & IGFXGL_CLF_FALLBACK) {
                gl_raster_compact_line_fallback(ln, st, fb, clipL, clipT, clipR, clipB);
            } else if (ln->steps == 0u) {
                int32_t py = ln->u.i.y16;
                if (py >= clipT && py < clipB) {
                    int32_t pxi = ln->u.i.x16;
                    uint32_t zu = (uint32_t)(ln->u.i.z6 >> 6);
                    if (!dTest || !fb->depth || gl_cmp_func(st->depthFunc, zu, fb->depth[pxi])) {
                        if (dWrite && fb->depth) fb->depth[pxi] = zu;
                        fb->color[pxi] = ln->c1;
                    }
                }
            } else {
                int32_t x16 = ln->u.i.x16, y16 = ln->u.i.y16;
                int32_t dx16 = ln->u.i.dx16, dy16 = ln->u.i.dy16;
                int32_t z6 = ln->u.i.z6, dz6 = ln->u.i.dz6;
                int32_t count = (int32_t)ln->steps, iStart = 0;
                if (!gl_clip_fast_line_y(clipT, clipB, &x16, &y16, dx16, dy16,
                                         &z6, dz6, &count, &iStart)) {
                    continue;
                }
                if (ln->flags & IGFXGL_CLF_SAME_COL) {
                    gl_line_run_flat_inbounds(fb->color, fb->depth, w,
                                              x16, y16, dx16, dy16, count, y16 >> 16,
                                              (int64_t)z6, (int64_t)dz6, z6, dz6,
                                              1, dTest, dWrite, st->depthFunc, ln->c1);
                } else {
                    int32_t r16, g16, b16, a16, dr16, dg16, db16, da16, i;
                    int cSafe;
                    gl_fast_line_smooth_step_prep(ln, iStart, count,
                                                  &r16, &g16, &b16, &a16,
                                                  &dr16, &dg16, &db16, &da16,
                                                  &cSafe);
                    if (cSafe) {
                        gl_line_run_smooth_inbounds(fb->color, fb->depth, w,
                                                    x16, y16, dx16, dy16, count, y16 >> 16,
                                                    (int64_t)z6, (int64_t)dz6, z6, dz6,
                                                    r16, g16, b16, a16, dr16, dg16, db16, da16,
                                                    1, dTest, dWrite, st->depthFunc);
                    } else {
                        int32_t rowOff = (y16 >> 16) * w;
                        int32_t rowStep = (dy16 >= 0) ? w : -w;
                        int32_t rowStep2 = rowStep + rowStep;
                        uint32_t yf = (dy16 >= 0) ? (uint32_t)(y16 & 0xFFFF)
                                                  : (65535u - (uint32_t)(y16 & 0xFFFF));
                        uint32_t ady = (uint32_t)((dy16 >= 0) ? dy16 : -dy16);
                        for (i = 0; i <= count; i++) {
                            int32_t pxi = rowOff + (x16 >> 16);
                            uint32_t zu = (uint32_t)(z6 >> 6);
                            if (!dTest || !fb->depth || gl_cmp_func(st->depthFunc, zu, fb->depth[pxi])) {
                                if (dWrite && fb->depth) fb->depth[pxi] = zu;
                                fb->color[pxi] = gl_pack_bgra((uint8_t)gl_clamp_c8(r16),
                                                              (uint8_t)gl_clamp_c8(g16),
                                                              (uint8_t)gl_clamp_c8(b16),
                                                              (uint8_t)gl_clamp_c8(a16));
                            }
                            x16 += dx16; z6 += dz6;
                            r16 += dr16; g16 += dg16; b16 += db16; a16 += da16;
                            GL_LINE_STEP_ROW();
                        }
                    }
                }
            }
        }
    }
}

int igfxgl_line_bin_grow(IGFXGL_LINE_SLICE_BINS *bins, int32_t s)
{
    uint32_t newCap = bins->cap[s] ? (bins->cap[s] * 2u) : 1024u;
    uint32_t *nb = (uint32_t *)gl_realloc(bins->idx[s], (size_t)newCap * sizeof(uint32_t));
    if (!nb) return 0;
    bins->idx[s] = nb;
    bins->cap[s] = newCap;
    return 1;
}

static __inline int gl_line_bin_push(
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

static __inline int gl_line_slow_ensure(IGFXGL_LINE_SLICE_BINS *bins) {
    if (bins->slowCount >= bins->slowCap) {
        uint32_t newCap = bins->slowCap ? (bins->slowCap * 2u) : 256u;
        IGFXGL_COMPACT_LINE *ns = (IGFXGL_COMPACT_LINE *)gl_realloc(
            bins->slow, (size_t)newCap * sizeof(IGFXGL_COMPACT_LINE));
        uint32_t *nb;
        if (!ns) return 0;
        bins->slow = ns;
        nb = (uint32_t *)gl_realloc(bins->slowBounds, (size_t)newCap * sizeof(uint32_t));
        if (!nb) return 0;
        bins->slowBounds = nb;
        bins->slowCap = newCap;
    }
    return 1;
}

void igfxgl_line_bin_add_slow(
    const IGFXGL_PIPELINE  *p,
    const IGFXGL_FB        *fb,
    const IGFXGL_PRIM_STATE *st,
    const IGFXGL_LINE_VERT *objVerts,
    const IGFXGL_XFORM_V   *xfVerts,
    uint32_t                i0,
    uint32_t                i1,
    int                     isOpaque,
    int                     isFlat,
    int                     needZ,
    int32_t                 yStart,
    int32_t                 yEnd,
    int32_t                 stripH,
    int32_t                 numStrips,
    int                     shift,
    IGFXGL_LINE_SLICE_BINS *bins,
    uint32_t               *ioFlatCnt,
    uint32_t               *ioSmoothCnt,
    uint32_t               *ioFbCnt)
{
    if (gl_line_slow_ensure(bins)) {
        uint32_t prevN = bins->slowCount;
        uint32_t outN = prevN;
        int16_t mnS = 32767, mxS = 0;
        igfxgl_setup_indexed_line_slow(p, fb, st, objVerts, xfVerts, i0, i1,
                                       isOpaque, isFlat, needZ,
                                       bins->slow, bins->slowBounds,
                                       &outN, &mnS, &mxS,
                                       ioFlatCnt, ioSmoothCnt, ioFbCnt);
        bins->slowCount = outN;
        if (outN > prevN && prevN <= IGFXGL_LBIN_IDX_MASK) {
            uint32_t bnd = bins->slowBounds[prevN];
            int32_t mn = (int16_t)(bnd & 0xFFFFu);
            int32_t mx = (int16_t)(bnd >> 16);
            if (mx > yStart && mn < yEnd) {
                int32_t bMin = (mn < yStart) ? yStart : mn;
                int32_t bMax = (mx > yEnd) ? yEnd : mx;
                int32_t s0 = shift ? ((bMin - yStart) >> shift) : ((bMin - yStart) / stripH);
                int32_t s1 = shift ? ((bMax - 1 - yStart) >> shift) : ((bMax - 1 - yStart) / stripH);
                int32_t s;
                uint32_t slowEntry = IGFXGL_LBIN_SLOW | prevN;
                if (s0 < 0) s0 = 0;
                if (s1 >= numStrips) s1 = numStrips - 1;
                for (s = s0; s <= s1; s++) {
                    if (!gl_line_bin_push(bins, s, slowEntry)) break;
                }
            }
        }
    }
}

void igfxgl_bin_indexed_lines_append(
    const IGFXGL_PIPELINE   *p,
    const IGFXGL_FB         *fb,
    const IGFXGL_PRIM_STATE *st,
    const IGFXGL_LINE_VERT  *objVerts,
    const IGFXGL_XFORM_V    *xfVerts,
    const uint32_t          *indices,
    uint32_t                 lineStart,
    uint32_t                 lineCount,
    int32_t                  yStart,
    int32_t                  yEnd,
    int32_t                  stripH,
    int32_t                  numStrips,
    IGFXGL_LINE_SLICE_BINS  *bins,
    uint32_t                *outFastCount,
    uint32_t                 outStats[3])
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
    const int shift = (stripH == 64) ? 6 : ((stripH == 32) ? 5 : 0);
    const uint32_t *idxPtr = indices ? (indices + (size_t)lineStart * 2u) : NULL;
    const uint32_t *pairPtr = p->lineDirectPairs ? (p->lineDirectPairs + lineStart) : NULL;
    int32_t s;

    if (!pairPtr && !idxPtr) {
        if (outFastCount) *outFastCount = 0u;
        if (outStats) { outStats[0] = 0u; outStats[1] = 0u; outStats[2] = 0u; }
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

        if ((za & zb & IGFXGL_XF_CLIPPED) != 0u && ((za & zb & 0x3Fu) != 0u)) {
            continue;
        }
        if (isOpaque && ((za | zb) & IGFXGL_XF_FLAG_MASK) == 0u) {
            int32_t x16 = va->x16, y16 = va->y16;
            int32_t dx = vb->x16 - x16;
            int32_t dy = vb->y16 - y16;
            uint32_t adx = (dx < 0) ? (uint32_t)(0u - (uint32_t)dx) : (uint32_t)dx;
            uint32_t ady = (dy < 0) ? (uint32_t)(0u - (uint32_t)dy) : (uint32_t)dy;
            uint32_t maxd = (adx >= ady) ? adx : ady;
            int32_t steps = (int32_t)((maxd + 32768u) >> 16);
            if (steps == 0) {
                int32_t yStartPx = y16 >> 16;
                if (yStartPx >= yStart && yStartPx < yEnd) {
                    int32_t s0 = shift ? ((yStartPx - yStart) >> shift) : ((yStartPx - yStart) / stripH);
                    uint32_t dotEntry = ((entry & 0x80000000u) == 0u)
                        ? (IGFXGL_LBIN_DOT | ((va->color == vb->color) ? (i0 | (i0 << 15)) : entry))
                        : entry;
                    if (s0 < 0) s0 = 0;
                    if (s0 >= numStrips) s0 = numStrips - 1;
                    gl_line_bin_push(bins, s0, dotEntry);
                    flatCnt++;
                    fastCnt++;
                }
                continue;
            } else if (steps == 1) {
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
                    gl_line_bin_push(bins, s0, entry);
                    if (s1 != s0) {
                        for (s = s0 + 1; s <= s1; s++) {
                            if (!gl_line_bin_push(bins, s, entry)) break;
                        }
                    }
                    flatCnt += same;
                    smoothCnt += (1u - same);
                    fastCnt++;
                }
                continue;
            } else if ((uint32_t)(steps - 2) <= 254u) {
                int32_t x0p = x16 >> 16;
                int32_t y0p = y16 >> 16;
                int32_t x1p = vb->x16 >> 16;
                int32_t y1p = vb->y16 >> 16;
                if (x0p > clipL && x0p < clipR - 1 &&
                    x1p > clipL && x1p < clipR - 1 &&
                    y0p > 0 && y0p < fbH - 1 &&
                    y1p > 0 && y1p < fbH - 1 &&
                    (!needZ || (za >= 256u && za <= 0x3FFFFEFFu &&
                                zb >= 256u && zb <= 0x3FFFFEFFu))) {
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
                        if (s0 == s1) {
                            gl_line_bin_push(bins, s0, entry);
                        } else {
                            for (s = s0; s <= s1; s++) {
                                if (!gl_line_bin_push(bins, s, entry)) break;
                            }
                        }
                        flatCnt += same;
                        smoothCnt += (1u - same);
                        fastCnt++;
                    }
                    continue;
                }
                {
                    int32_t inv31 = g_invSteps31[steps];
                    int32_t dx16 = gl_mul_inv31(dx, inv31);
                    int32_t dy16 = gl_mul_inv31(dy, inv31);
                    int32_t yStartPx = y0p;
                    int32_t xEndPx = (x16 + steps * dx16) >> 16;
                    int32_t yEndPx = (y16 + steps * dy16) >> 16;
                    if ((uint32_t)(dy16 + 131071) <= 262142u &&
                        xEndPx >= clipL && xEndPx < clipR &&
                        yEndPx >= 0 && yEndPx < fbH) {
                        int32_t z6 = needZ ? (int32_t)za : 0;
                        int32_t dz6 = needZ ? gl_mul_inv31((int32_t)zb - z6, inv31) : 0;
                        uint32_t zEnd = (uint32_t)z6 + (uint32_t)steps * (uint32_t)dz6;
                        if (!needZ || (zEnd <= 0x3FFFFFFFu &&
                                       ((uint32_t)dz6 + 0x1FFFFFFFu) <= 0x3FFFFFFEu)) {
                            int32_t mnY = (yStartPx < yEndPx) ? yStartPx : yEndPx;
                            int32_t mxY = ((yStartPx > yEndPx) ? yStartPx : yEndPx) + 1;
                            if (mxY > yStart && mnY < yEnd) {
                                int32_t bMin = (mnY < yStart) ? yStart : mnY;
                                int32_t bMax = (mxY > yEnd) ? yEnd : mxY;
                                int32_t s0 = shift ? ((bMin - yStart) >> shift) : ((bMin - yStart) / stripH);
                                int32_t s1 = shift ? ((bMax - 1 - yStart) >> shift) : ((bMax - 1 - yStart) / stripH);
                                uint32_t same = (uint32_t)(isFlat || (va->color == vb->color));
                                if (s0 < 0) s0 = 0;
                                if (s1 >= numStrips) s1 = numStrips - 1;
                                for (s = s0; s <= s1; s++) {
                                    if (!gl_line_bin_push(bins, s, entry)) break;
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

void igfxgl_bin_indexed_lines_range(
    const IGFXGL_PIPELINE   *p,
    const IGFXGL_FB         *fb,
    const IGFXGL_PRIM_STATE *st,
    const IGFXGL_LINE_VERT  *objVerts,
    const IGFXGL_XFORM_V    *xfVerts,
    const uint32_t          *indices,
    uint32_t                 lineStart,
    uint32_t                 lineCount,
    int32_t                  yStart,
    int32_t                  yEnd,
    int32_t                  stripH,
    int32_t                  numStrips,
    IGFXGL_LINE_SLICE_BINS  *bins,
    uint32_t                *outFastCount,
    uint32_t                 outStats[3])
{
    int32_t s;
    for (s = 0; s < numStrips; s++) {
        bins->count[s] = 0u;
    }
    bins->slowCount = 0u;
    igfxgl_bin_indexed_lines_append(p, fb, st, objVerts, xfVerts, indices,
                                    lineStart, lineCount, yStart, yEnd, stripH,
                                    numStrips, bins, outFastCount, outStats);
}

void igfxgl_raster_compact_line_one(
    const IGFXGL_COMPACT_LINE *ln,
    const IGFXGL_PRIM_STATE   *st,
    IGFXGL_FB                 *fb,
    int32_t clipL, int32_t clipT, int32_t clipR, int32_t clipB,
    int32_t w, uint32_t dTest, uint32_t dWrite)
{
    if (ln->flags & IGFXGL_CLF_FALLBACK) {
        gl_raster_compact_line_fallback(ln, st, fb, clipL, clipT, clipR, clipB);
    } else if (ln->steps == 0u) {
        int32_t py = ln->u.i.y16;
        if (py >= clipT && py < clipB) {
            int32_t pxi = ln->u.i.x16;
            uint32_t zu = (uint32_t)(ln->u.i.z6 >> 6);
            if (!dTest || !fb->depth || gl_cmp_func(st->depthFunc, zu, fb->depth[pxi])) {
                if (dWrite && fb->depth) fb->depth[pxi] = zu;
                fb->color[pxi] = ln->c1;
            }
        }
    } else {
        int32_t x16 = ln->u.i.x16, y16 = ln->u.i.y16;
        int32_t dx16 = ln->u.i.dx16, dy16 = ln->u.i.dy16;
        int32_t z6 = ln->u.i.z6, dz6 = ln->u.i.dz6;
        int32_t count = (int32_t)ln->steps, iStart = 0;
        if (!gl_clip_fast_line_y(clipT, clipB, &x16, &y16, dx16, dy16,
                                 &z6, dz6, &count, &iStart)) {
            return;
        }
        if (ln->flags & IGFXGL_CLF_SAME_COL) {
            gl_line_run_flat_inbounds(fb->color, fb->depth, w,
                                      x16, y16, dx16, dy16, count, y16 >> 16,
                                      (int64_t)z6, (int64_t)dz6, z6, dz6,
                                      1, dTest, dWrite, st->depthFunc, ln->c1);
        } else {
            int32_t r16, g16, b16, a16, dr16, dg16, db16, da16, i;
            int cSafe;
            gl_fast_line_smooth_step_prep(ln, iStart, count,
                                          &r16, &g16, &b16, &a16,
                                          &dr16, &dg16, &db16, &da16,
                                          &cSafe);
            if (cSafe) {
                gl_line_run_smooth_inbounds(fb->color, fb->depth, w,
                                            x16, y16, dx16, dy16, count, y16 >> 16,
                                            (int64_t)z6, (int64_t)dz6, z6, dz6,
                                            r16, g16, b16, a16, dr16, dg16, db16, da16,
                                            1, dTest, dWrite, st->depthFunc);
            } else {
                int32_t rowOff = (y16 >> 16) * w;
                int32_t rowStep = (dy16 >= 0) ? w : -w;
                int32_t rowStep2 = rowStep + rowStep;
                uint32_t yf = (dy16 >= 0) ? (uint32_t)(y16 & 0xFFFF)
                                          : (65535u - (uint32_t)(y16 & 0xFFFF));
                uint32_t ady = (uint32_t)((dy16 >= 0) ? dy16 : -dy16);
                for (i = 0; i <= count; i++) {
                    int32_t pxi = rowOff + (x16 >> 16);
                    uint32_t zu = (uint32_t)(z6 >> 6);
                    if (!dTest || !fb->depth || gl_cmp_func(st->depthFunc, zu, fb->depth[pxi])) {
                        if (dWrite && fb->depth) fb->depth[pxi] = zu;
                        fb->color[pxi] = gl_pack_bgra((uint8_t)gl_clamp_c8(r16),
                                                      (uint8_t)gl_clamp_c8(g16),
                                                      (uint8_t)gl_clamp_c8(b16),
                                                      (uint8_t)gl_clamp_c8(a16));
                    }
                    x16 += dx16; z6 += dz6;
                    r16 += dr16; g16 += dg16; b16 += db16; a16 += da16;
                    GL_LINE_STEP_ROW();
                }
            }
        }
    }
}

#define IGFXGL_DIRECT_STRIP_LOOP(FLAT_PX_OP, SMOOTH_PX_OP, NEED_Z) do { \
    const IGFXGL_XFORM_V *xfV = p->xformVerts; \
    const uint32_t *dIdx = p->lineDirectIdx; \
    const uint32_t clipH = (uint32_t)(clipB - clipT); \
    for (sl = 0; sl < numSlices; sl++) { \
        const IGFXGL_LINE_SLICE_BINS *bins = &p->lineSliceBins[sl]; \
        const uint32_t *bIdx = bins->idx[stripIdx]; \
        uint32_t bCnt = bins->count[stripIdx]; \
        for (k = 0u; k < bCnt; k++) { \
            uint32_t entry = bIdx[k]; \
            const IGFXGL_XFORM_V *va, *vb; \
            if (__builtin_expect((int32_t)entry >= 0, 1)) { \
                if (entry & IGFXGL_LBIN_DOT) { \
                    uint32_t i0 = entry & 0x7FFFu; \
                    const IGFXGL_XFORM_V *vd = &xfV[i0]; \
                    int32_t py = vd->y16 >> 16; \
                    if (__builtin_expect((uint32_t)(py - clipT) < clipH, 1)) { \
                        int32_t idx = py * w + (vd->x16 >> 16); \
                        int32_t z6 = (NEED_Z) ? vd->z6 : 0; \
                        uint32_t i1 = (entry >> 15) & 0x7FFFu; \
                        uint32_t flatPx = (i1 == i0) ? vd->color : xfV[i1].color; \
                        (void)z6; \
                        FLAT_PX_OP; \
                    } \
                    continue; \
                } \
                va = &xfV[entry & 0x7FFFu]; \
                vb = &xfV[entry >> 15]; \
            } else { \
                if ((entry & IGFXGL_LBIN_TAG_MASK) == IGFXGL_LBIN_SLOW) { \
                    igfxgl_raster_compact_line_one(&bins->slow[entry & IGFXGL_LBIN_IDX_MASK], st, fb, \
                                                   clipL, clipT, clipR, clipB, w, dTest, dWrite); \
                    continue; \
                } \
                { \
                    uint32_t li = entry & IGFXGL_LBIN_IDX_MASK; \
                    va = &xfV[dIdx[li * 2u]]; \
                    vb = &xfV[dIdx[li * 2u + 1u]]; \
                } \
            } \
            int32_t x16 = va->x16, y16 = va->y16; \
            int32_t dx = vb->x16 - x16, dy = vb->y16 - y16; \
            uint32_t adx = (dx < 0) ? (uint32_t)(0u - (uint32_t)dx) : (uint32_t)dx; \
            uint32_t ady = (dy < 0) ? (uint32_t)(0u - (uint32_t)dy) : (uint32_t)dy; \
            uint32_t maxd = (adx >= ady) ? adx : ady; \
            int32_t steps = (int32_t)((maxd + 32768u) >> 16); \
            if (steps == 0) { \
                int32_t py = y16 >> 16; \
                if (py >= clipT && py < clipB) { \
                    int32_t idx = py * w + (x16 >> 16); \
                    int32_t z6 = (NEED_Z) ? va->z6 : 0; \
                    uint32_t flatPx = vb->color; \
                    (void)z6; \
                    FLAT_PX_OP; \
                } \
                continue; \
            } \
            if (steps == 1) { \
                int32_t py0 = y16 >> 16; \
                int32_t py1 = vb->y16 >> 16; \
                uint32_t cB1 = vb->color; \
                if (py0 >= clipT && py0 < clipB) { \
                    int32_t idx = py0 * w + (x16 >> 16); \
                    int32_t z6 = (NEED_Z) ? va->z6 : 0; \
                    uint32_t flatPx = isFlat ? cB1 : va->color; \
                    (void)z6; \
                    FLAT_PX_OP; \
                } \
                if (py1 >= clipT && py1 < clipB) { \
                    int32_t idx = py1 * w + (vb->x16 >> 16); \
                    int32_t z6 = (NEED_Z) ? vb->z6 : 0; \
                    uint32_t flatPx = cB1; \
                    (void)z6; \
                    FLAT_PX_OP; \
                } \
                continue; \
            } \
            int32_t inv31 = g_invSteps31[steps]; \
            int32_t dx16 = gl_mul_inv31(dx, inv31); \
            int32_t dy16 = gl_mul_inv31(dy, inv31); \
            int32_t z6 = (NEED_Z) ? va->z6 : 0; \
            int32_t dz6 = (NEED_Z) ? gl_mul_inv31(vb->z6 - z6, inv31) : 0; \
            int32_t count = steps, iStart = 0, i; \
            int32_t yEnd16 = y16 + count * dy16; \
            if (!(y16 >= loY && y16 <= hiY && yEnd16 >= loY && yEnd16 <= hiY)) { \
                if (!gl_clip_fast_line_y(clipT, clipB, &x16, &y16, dx16, dy16, \
                                         &z6, dz6, &count, &iStart)) { \
                    continue; \
                } \
            } \
            { \
                int32_t rowOff = (y16 >> 16) * w; \
                int32_t rowStep = (dy16 >= 0) ? w : -w; \
                int32_t rowStep2 = rowStep + rowStep; \
                uint32_t yf = (dy16 >= 0) ? (uint32_t)(y16 & 0xFFFF) \
                                          : (65535u - (uint32_t)(y16 & 0xFFFF)); \
                uint32_t adyS = (uint32_t)((dy16 >= 0) ? dy16 : -dy16); \
                uint32_t cA = va->color, cB = vb->color; \
                if (isFlat || cA == cB) { \
                    uint32_t flatPx = cB; \
                    for (i = 0; i <= count; i++) { \
                        int32_t idx = rowOff + (x16 >> 16); \
                        FLAT_PX_OP; \
                        x16 += dx16; z6 += dz6; \
                        GL_LINE_STEP_ROW_D(adyS); \
                    } \
                } else { \
                    int32_t inv16 = g_inv16[steps]; \
                    int32_t rA = (int32_t)((cA >> 16) & 0xFFu); \
                    int32_t gA = (int32_t)((cA >>  8) & 0xFFu); \
                    int32_t bA = (int32_t)( cA        & 0xFFu); \
                    int32_t dr16 = ((int32_t)((cB >> 16) & 0xFFu) - rA) * inv16; \
                    int32_t dg16 = ((int32_t)((cB >>  8) & 0xFFu) - gA) * inv16; \
                    int32_t db16 = ((int32_t)( cB        & 0xFFu) - bA) * inv16; \
                    int32_t r16 = (rA << 16) + 32768 + iStart * dr16; \
                    int32_t g16 = (gA << 16) + 32768 + iStart * dg16; \
                    int32_t b16 = (bA << 16) + 32768 + iStart * db16; \
                    if ((cA & 0xFF000000u) == (cB & 0xFF000000u)) { \
                        uint32_t aMask = cA & 0xFF000000u; \
                        for (i = 0; i <= count; i++) { \
                            int32_t idx = rowOff + (x16 >> 16); \
                            SMOOTH_PX_OP(aMask | ((uint32_t)(r16 & 0x00FF0000)) | \
                                         ((uint32_t)(g16 & 0x00FF0000) >> 8) | \
                                         ((uint32_t)b16 >> 16)); \
                            x16 += dx16; z6 += dz6; \
                            r16 += dr16; g16 += dg16; b16 += db16; \
                            GL_LINE_STEP_ROW_D(adyS); \
                        } \
                    } else { \
                        int32_t aA = (int32_t)((cA >> 24) & 0xFFu); \
                        int32_t da16 = ((int32_t)((cB >> 24) & 0xFFu) - aA) * inv16; \
                        int32_t a16 = (aA << 16) + 32768 + iStart * da16; \
                        for (i = 0; i <= count; i++) { \
                            int32_t idx = rowOff + (x16 >> 16); \
                            SMOOTH_PX_OP(gl_pack_c16(r16, g16, b16, a16)); \
                            x16 += dx16; z6 += dz6; \
                            r16 += dr16; g16 += dg16; b16 += db16; a16 += da16; \
                            GL_LINE_STEP_ROW_D(adyS); \
                        } \
                    } \
                } \
            } \
        } \
    } \
} while (0)

#define GL_LINE_STEP_ROW_D(ADYS) do { \
    yf += (ADYS); \
    if (yf >= 65536u) { \
        if (yf >= 131072u) { rowOff += rowStep2; yf -= 131072u; } \
        else               { rowOff += rowStep;  yf -= 65536u; } \
    } \
} while (0)

#define GL_DM_NO_Z(PX)      do { cBuf[idx] = (PX); } while (0)
#define GL_DM_WR_Z(PX)      do { zBuf[idx] = (uint32_t)(z6 >> 6); cBuf[idx] = (PX); } while (0)
#define GL_DM_LESS_W(PX)    do { uint32_t _zu = (uint32_t)(z6 >> 6); if (_zu < zBuf[idx]) { zBuf[idx] = _zu; cBuf[idx] = (PX); } } while (0)
#define GL_DM_LEQ_W(PX)     do { uint32_t _zu = (uint32_t)(z6 >> 6); if (_zu <= zBuf[idx]) { zBuf[idx] = _zu; cBuf[idx] = (PX); } } while (0)
#define GL_DM_LESS_R(PX)    do { if ((uint32_t)(z6 >> 6) < zBuf[idx]) cBuf[idx] = (PX); } while (0)
#define GL_DM_LEQ_R(PX)     do { if ((uint32_t)(z6 >> 6) <= zBuf[idx]) cBuf[idx] = (PX); } while (0)
#define GL_DM_GEN(PX)       do { uint32_t _zu = (uint32_t)(z6 >> 6); if (gl_cmp_func(depthFunc, _zu, zBuf[idx])) { if (dWrite) zBuf[idx] = _zu; cBuf[idx] = (PX); } } while (0)

void igfxgl_raster_indexed_lines_bin(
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
    if (clipL >= clipR || clipT >= clipB || !fb->color) {
        return;
    }

    st = &p->fastLineState;
    flags = st->flags;
    dTest = flags & IGFXGL_PF_DEPTH_TEST;
    dWrite = flags & IGFXGL_PF_DEPTH_WRITE;
    depthFunc = st->depthFunc;
    isFlat = (flags & IGFXGL_PF_FLAT) != 0u;
    cBuf = fb->color;
    zBuf = fb->depth;
    w = fb->width;
    numSlices = p->lineDirectNumSlices;
    loY = clipT << 16;
    hiY = (clipB << 16) - 1;

    if (!dTest || !zBuf) {
        if (!dWrite || !zBuf) {
            IGFXGL_DIRECT_STRIP_LOOP({ cBuf[idx] = flatPx; }, GL_DM_NO_Z, 0);
        } else {
            IGFXGL_DIRECT_STRIP_LOOP({ zBuf[idx] = (uint32_t)(z6 >> 6); cBuf[idx] = flatPx; }, GL_DM_WR_Z, 1);
        }
    } else if (dWrite && depthFunc == IGFXGL_LESS) {
        IGFXGL_DIRECT_STRIP_LOOP(
            { uint32_t zu = (uint32_t)(z6 >> 6); if (zu < zBuf[idx]) { zBuf[idx] = zu; cBuf[idx] = flatPx; } },
            GL_DM_LESS_W, 1);
    } else if (dWrite && depthFunc == IGFXGL_LEQUAL) {
        IGFXGL_DIRECT_STRIP_LOOP(
            { uint32_t zu = (uint32_t)(z6 >> 6); if (zu <= zBuf[idx]) { zBuf[idx] = zu; cBuf[idx] = flatPx; } },
            GL_DM_LEQ_W, 1);
    } else if (!dWrite && depthFunc == IGFXGL_LESS) {
        IGFXGL_DIRECT_STRIP_LOOP(
            { if ((uint32_t)(z6 >> 6) < zBuf[idx]) cBuf[idx] = flatPx; },
            GL_DM_LESS_R, 1);
    } else if (!dWrite && depthFunc == IGFXGL_LEQUAL) {
        IGFXGL_DIRECT_STRIP_LOOP(
            { if ((uint32_t)(z6 >> 6) <= zBuf[idx]) cBuf[idx] = flatPx; },
            GL_DM_LEQ_R, 1);
    } else {
        IGFXGL_DIRECT_STRIP_LOOP(
            { uint32_t zu = (uint32_t)(z6 >> 6); if (gl_cmp_func(depthFunc, zu, zBuf[idx])) { if (dWrite) zBuf[idx] = zu; cBuf[idx] = flatPx; } },
            GL_DM_GEN, 1);
    }
}

#define IGFXGL_DEFER_STRIP_LOOP(FLAT_PX_OP, SMOOTH_PX_OP, NEED_Z) do { \
    const uint32_t clipH = (uint32_t)(clipB - clipT); \
    uint32_t ci; \
    for (ci = 0u; ci < p->deferLineCmdCount; ci++) { \
        const IGFXGL_DEFER_LINE_CMD *cmd = &p->deferLineCmds[ci]; \
        const IGFXGL_XFORM_V *xfV = p->xformVerts + cmd->vertBase; \
        const uint32_t *dIdx = cmd->dIdx; \
        int32_t cSlices = (int32_t)cmd->numSlices; \
        for (sl = 0; sl < cSlices; sl++) { \
            const IGFXGL_LINE_SLICE_BINS *bins = &p->lineSliceBins[sl]; \
            const uint32_t *bIdx = bins->idx[stripIdx]; \
            uint32_t kEnd = cmd->binEnd[sl][stripIdx]; \
            for (k = cmd->binStart[sl][stripIdx]; k < kEnd; k++) { \
                uint32_t entry = bIdx[k]; \
                const IGFXGL_XFORM_V *va, *vb; \
                if (__builtin_expect((int32_t)entry >= 0, 1)) { \
                    if (entry & IGFXGL_LBIN_DOT) { \
                        uint32_t i0 = entry & 0x7FFFu; \
                        const IGFXGL_XFORM_V *vd = &xfV[i0]; \
                        int32_t py = vd->y16 >> 16; \
                        if (__builtin_expect((uint32_t)(py - clipT) < clipH, 1)) { \
                            int32_t idx = py * w + (vd->x16 >> 16); \
                            int32_t z6 = (NEED_Z) ? vd->z6 : 0; \
                            uint32_t i1 = (entry >> 15) & 0x7FFFu; \
                            uint32_t flatPx = (i1 == i0) ? vd->color : xfV[i1].color; \
                            (void)z6; \
                            FLAT_PX_OP; \
                        } \
                        continue; \
                    } \
                    va = &xfV[entry & 0x7FFFu]; \
                    vb = &xfV[entry >> 15]; \
                } else { \
                    if ((entry & IGFXGL_LBIN_TAG_MASK) == IGFXGL_LBIN_SLOW) { \
                        igfxgl_raster_compact_line_one(&bins->slow[entry & IGFXGL_LBIN_IDX_MASK], st, fb, \
                                                       clipL, clipT, clipR, clipB, w, dTest, dWrite); \
                        continue; \
                    } \
                    { \
                        uint32_t li = entry & IGFXGL_LBIN_IDX_MASK; \
                        va = &xfV[dIdx[li * 2u]]; \
                        vb = &xfV[dIdx[li * 2u + 1u]]; \
                    } \
                } \
                { \
                    int32_t x16 = va->x16, y16 = va->y16; \
                    int32_t dx = vb->x16 - x16, dy = vb->y16 - y16; \
                    uint32_t adx = (dx < 0) ? (uint32_t)(0u - (uint32_t)dx) : (uint32_t)dx; \
                    uint32_t ady = (dy < 0) ? (uint32_t)(0u - (uint32_t)dy) : (uint32_t)dy; \
                    uint32_t maxd = (adx >= ady) ? adx : ady; \
                    int32_t steps = (int32_t)((maxd + 32768u) >> 16); \
                    if (steps == 0) { \
                        int32_t py = y16 >> 16; \
                        if (py >= clipT && py < clipB) { \
                            int32_t idx = py * w + (x16 >> 16); \
                            int32_t z6 = (NEED_Z) ? va->z6 : 0; \
                            uint32_t flatPx = vb->color; \
                            (void)z6; \
                            FLAT_PX_OP; \
                        } \
                        continue; \
                    } \
                    if (steps == 1) { \
                        int32_t py0 = y16 >> 16; \
                        int32_t py1 = vb->y16 >> 16; \
                        uint32_t cB1 = vb->color; \
                        if (py0 >= clipT && py0 < clipB) { \
                            int32_t idx = py0 * w + (x16 >> 16); \
                            int32_t z6 = (NEED_Z) ? va->z6 : 0; \
                            uint32_t flatPx = isFlat ? cB1 : va->color; \
                            (void)z6; \
                            FLAT_PX_OP; \
                        } \
                        if (py1 >= clipT && py1 < clipB) { \
                            int32_t idx = py1 * w + (vb->x16 >> 16); \
                            int32_t z6 = (NEED_Z) ? vb->z6 : 0; \
                            uint32_t flatPx = cB1; \
                            (void)z6; \
                            FLAT_PX_OP; \
                        } \
                        continue; \
                    } \
                    { \
                        int32_t inv31 = g_invSteps31[steps]; \
                        int32_t dx16 = gl_mul_inv31(dx, inv31); \
                        int32_t dy16 = gl_mul_inv31(dy, inv31); \
                        int32_t z6 = (NEED_Z) ? va->z6 : 0; \
                        int32_t dz6 = (NEED_Z) ? gl_mul_inv31(vb->z6 - z6, inv31) : 0; \
                        int32_t count = steps, iStart = 0, i; \
                        int32_t yEnd16 = y16 + count * dy16; \
                        if (!(y16 >= loY && y16 <= hiY && yEnd16 >= loY && yEnd16 <= hiY)) { \
                            if (!gl_clip_fast_line_y(clipT, clipB, &x16, &y16, dx16, dy16, \
                                                     &z6, dz6, &count, &iStart)) { \
                                continue; \
                            } \
                        } \
                        { \
                            int32_t rowOff = (y16 >> 16) * w; \
                            int32_t rowStep = (dy16 >= 0) ? w : -w; \
                            int32_t rowStep2 = rowStep + rowStep; \
                            uint32_t yf = (dy16 >= 0) ? (uint32_t)(y16 & 0xFFFF) \
                                                      : (65535u - (uint32_t)(y16 & 0xFFFF)); \
                            uint32_t adyS = (uint32_t)((dy16 >= 0) ? dy16 : -dy16); \
                            uint32_t cA = va->color, cB = vb->color; \
                            if (isFlat || cA == cB) { \
                                uint32_t flatPx = cB; \
                                for (i = 0; i <= count; i++) { \
                                    int32_t idx = rowOff + (x16 >> 16); \
                                    FLAT_PX_OP; \
                                    x16 += dx16; z6 += dz6; \
                                    GL_LINE_STEP_ROW_D(adyS); \
                                } \
                            } else { \
                                int32_t inv16 = g_inv16[steps]; \
                                int32_t rA = (int32_t)((cA >> 16) & 0xFFu); \
                                int32_t gA = (int32_t)((cA >>  8) & 0xFFu); \
                                int32_t bA = (int32_t)( cA        & 0xFFu); \
                                int32_t dr16 = ((int32_t)((cB >> 16) & 0xFFu) - rA) * inv16; \
                                int32_t dg16 = ((int32_t)((cB >>  8) & 0xFFu) - gA) * inv16; \
                                int32_t db16 = ((int32_t)( cB        & 0xFFu) - bA) * inv16; \
                                int32_t r16 = (rA << 16) + 32768 + iStart * dr16; \
                                int32_t g16 = (gA << 16) + 32768 + iStart * dg16; \
                                int32_t b16 = (bA << 16) + 32768 + iStart * db16; \
                                if ((cA & 0xFF000000u) == (cB & 0xFF000000u)) { \
                                    uint32_t aMask = cA & 0xFF000000u; \
                                    for (i = 0; i <= count; i++) { \
                                        int32_t idx = rowOff + (x16 >> 16); \
                                        SMOOTH_PX_OP(aMask | ((uint32_t)(r16 & 0x00FF0000)) | \
                                                     ((uint32_t)(g16 & 0x00FF0000) >> 8) | \
                                                     ((uint32_t)b16 >> 16)); \
                                        x16 += dx16; z6 += dz6; \
                                        r16 += dr16; g16 += dg16; b16 += db16; \
                                        GL_LINE_STEP_ROW_D(adyS); \
                                    } \
                                } else { \
                                    int32_t aA = (int32_t)((cA >> 24) & 0xFFu); \
                                    int32_t da16 = ((int32_t)((cB >> 24) & 0xFFu) - aA) * inv16; \
                                    int32_t a16 = (aA << 16) + 32768 + iStart * da16; \
                                    for (i = 0; i <= count; i++) { \
                                        int32_t idx = rowOff + (x16 >> 16); \
                                        SMOOTH_PX_OP(gl_pack_c16(r16, g16, b16, a16)); \
                                        x16 += dx16; z6 += dz6; \
                                        r16 += dr16; g16 += dg16; b16 += db16; a16 += da16; \
                                        GL_LINE_STEP_ROW_D(adyS); \
                                    } \
                                } \
                            } \
                        } \
                    } \
                } \
            } \
        } \
    } \
} while (0)

void igfxgl_raster_deferred_lines_bin(
    const IGFXGL_PIPELINE *p,
    IGFXGL_FB             *fb,
    int32_t                stripIdx,
    int32_t                clipT,
    int32_t                clipB)
{
    int32_t clipL, clipR, w, sl, loY, hiY;
    uint32_t k, flags, dTest, dWrite;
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
    if (clipL >= clipR || clipT >= clipB || !fb->color) {
        return;
    }

    st = &p->deferLineState;
    flags = st->flags;
    dTest = flags & IGFXGL_PF_DEPTH_TEST;
    dWrite = flags & IGFXGL_PF_DEPTH_WRITE;
    depthFunc = st->depthFunc;
    isFlat = (flags & IGFXGL_PF_FLAT) != 0u;
    cBuf = fb->color;
    zBuf = fb->depth;
    w = fb->width;
    loY = clipT << 16;
    hiY = (clipB << 16) - 1;

    if (!dTest || !zBuf) {
        if (!dWrite || !zBuf) {
            IGFXGL_DEFER_STRIP_LOOP({ cBuf[idx] = flatPx; }, GL_DM_NO_Z, 0);
        } else {
            IGFXGL_DEFER_STRIP_LOOP({ zBuf[idx] = (uint32_t)(z6 >> 6); cBuf[idx] = flatPx; }, GL_DM_WR_Z, 1);
        }
    } else if (dWrite && depthFunc == IGFXGL_LESS) {
        IGFXGL_DEFER_STRIP_LOOP(
            { uint32_t zu = (uint32_t)(z6 >> 6); if (zu < zBuf[idx]) { zBuf[idx] = zu; cBuf[idx] = flatPx; } },
            GL_DM_LESS_W, 1);
    } else if (dWrite && depthFunc == IGFXGL_LEQUAL) {
        IGFXGL_DEFER_STRIP_LOOP(
            { uint32_t zu = (uint32_t)(z6 >> 6); if (zu <= zBuf[idx]) { zBuf[idx] = zu; cBuf[idx] = flatPx; } },
            GL_DM_LEQ_W, 1);
    } else if (!dWrite && depthFunc == IGFXGL_LESS) {
        IGFXGL_DEFER_STRIP_LOOP(
            { if ((uint32_t)(z6 >> 6) < zBuf[idx]) cBuf[idx] = flatPx; },
            GL_DM_LESS_R, 1);
    } else if (!dWrite && depthFunc == IGFXGL_LEQUAL) {
        IGFXGL_DEFER_STRIP_LOOP(
            { if ((uint32_t)(z6 >> 6) <= zBuf[idx]) cBuf[idx] = flatPx; },
            GL_DM_LEQ_R, 1);
    } else {
        IGFXGL_DEFER_STRIP_LOOP(
            { uint32_t zu = (uint32_t)(z6 >> 6); if (gl_cmp_func(depthFunc, zu, zBuf[idx])) { if (dWrite) zBuf[idx] = zu; cBuf[idx] = flatPx; } },
            GL_DM_GEN, 1);
    }
}
#undef IGFXGL_DEFER_STRIP_LOOP

#undef GL_DM_NO_Z
#undef GL_DM_WR_Z
#undef GL_DM_LESS_W
#undef GL_DM_LEQ_W
#undef GL_DM_LESS_R
#undef GL_DM_LEQ_R
#undef GL_DM_GEN
#undef GL_LINE_STEP_ROW_D
#undef IGFXGL_DIRECT_STRIP_LOOP
#undef GL_LINE_STEP_ROW

/* ---- Round 21: Coalesced DL_OP_MAT_QUADS helpers & scalar fallback ---- */

uint32_t igfxgl_pipeline_ensure_state(IGFXGL_PIPELINE *p) {
    return p ? gl_ensure_state(p) : 0u;
}

int igfxgl_pipeline_ensure_prims(IGFXGL_PIPELINE *p, uint32_t needCount) {
    uint32_t newCap;
    IGFXGL_PRIM *nb;
    uint32_t *nbnd;
    if (!p) return 0;
    if (needCount == 0u) return 1;
    if (needCount > 65536u) return 0;
    if (p->prims && p->primBounds && p->primCap >= needCount) {
        return 1;
    }
    newCap = p->primCap ? p->primCap : 1024u;
    while (newCap < needCount) newCap *= 2u;
    if (newCap > 65536u) newCap = 65536u;
    nb = (IGFXGL_PRIM *)gl_realloc(p->prims, (size_t)newCap * sizeof(IGFXGL_PRIM));
    if (!nb) return 0;
    p->prims = nb;
    nbnd = (uint32_t *)gl_realloc(p->primBounds, (size_t)newCap * sizeof(uint32_t));
    if (!nbnd) return 0;
    p->primBounds = nbnd;
    p->primCap = newCap;
    return 1;
}

int igfxgl_pipeline_ensure_quad_scratch(IGFXGL_PIPELINE *p, uint32_t cap) {
    uint32_t newCap;
    IGFXGL_PRIM *np;
    uint32_t *nb;
    if (!p) return 0;
    if (cap == 0u) return 1;
    if (p->quadScratchPrims && p->quadScratchBounds && p->quadScratchCap >= cap) {
        return 1;
    }
    newCap = p->quadScratchCap ? p->quadScratchCap : 4096u;
    while (newCap < cap) newCap *= 2u;
    np = (IGFXGL_PRIM *)gl_realloc(p->quadScratchPrims, (size_t)newCap * sizeof(IGFXGL_PRIM));
    if (!np) return 0;
    p->quadScratchPrims = np;
    nb = (uint32_t *)gl_realloc(p->quadScratchBounds, (size_t)newCap * sizeof(uint32_t));
    if (!nb) return 0;
    p->quadScratchBounds = nb;
    p->quadScratchCap = newCap;
    return 1;
}

void igfxgl_pipeline_stat_tri_batch(IGFXGL_PIPELINE *p, uint32_t stIdx, uint32_t triCount) {
    if (!p || triCount == 0u) return;
    if (p->states && stIdx < p->stateCount) {
        gl_stat_tri(p, stIdx, &p->states[stIdx]);
        if (triCount > 1u) {
            if (p->lastStatIsFast) p->statTriFast += (triCount - 1u);
            else p->statTriSlow += (triCount - 1u);
        }
    }
}

void igfxgl_apply_mat_entry(IGFXGL_MATERIAL *dst, const IGFXGL_DL_MAT_ENTRY *e) {
    uint8_t m;
    if (!dst || !e) return;
    m = e->mask;
    if (m & IGFXGL_MATM_AMBIENT) {
        dst->ambient[0] = e->mat.ambient[0];
        dst->ambient[1] = e->mat.ambient[1];
        dst->ambient[2] = e->mat.ambient[2];
        dst->ambient[3] = e->mat.ambient[3];
    }
    if (m & IGFXGL_MATM_DIFFUSE) {
        dst->diffuse[0] = e->mat.diffuse[0];
        dst->diffuse[1] = e->mat.diffuse[1];
        dst->diffuse[2] = e->mat.diffuse[2];
        dst->diffuse[3] = e->mat.diffuse[3];
    }
    if (m & IGFXGL_MATM_SPECULAR) {
        dst->specular[0] = e->mat.specular[0];
        dst->specular[1] = e->mat.specular[1];
        dst->specular[2] = e->mat.specular[2];
        dst->specular[3] = e->mat.specular[3];
    }
    if (m & IGFXGL_MATM_EMISSION) {
        dst->emission[0] = e->mat.emission[0];
        dst->emission[1] = e->mat.emission[1];
        dst->emission[2] = e->mat.emission[2];
        dst->emission[3] = e->mat.emission[3];
    }
    if (m & IGFXGL_MATM_SHININESS) {
        dst->shininess = e->mat.shininess;
    }
}

static void gl_mat_quad_build_cache(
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
        int32_t ei = gl_ftoi_round(mat->shininess);
        *outShinInt = (ei >= 0 && ei <= 128 && gl_fabsf(mat->shininess - (float)ei) < 1e-3f)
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

static __inline void gl_mat_quad_shade_local(
    const IGFXGL_PIPELINE *p,
    const float baseCol[4],
    const float prodDiff[IGFXGL_MAX_LIGHTS][3],
    const float prodSpec[IGFXGL_MAX_LIGHTS][3],
    int         matHasSpec,
    float       shin,
    int32_t     shinInt,
    const float eyePos[3],
    const float eyeN[3],
    float       outCol[4])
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
                        float sf = (shin > 0.0f) ? gl_fast_powf_pre(ndoth, shin, shinInt) : 1.0f;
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
                float inv = gl_fast_rsqrtf(dx * dx + dy * dy + dz * dz);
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
                        float hinv = gl_fast_rsqrtf(2.0f + 2.0f * lz);
                        float ndoth = hdotn * hinv;
                        float sf = (shin > 0.0f) ? gl_fast_powf_pre(ndoth, shin, shinInt) : 1.0f;
                        rr += sf * prodSpec[i][0];
                        gg += sf * prodSpec[i][1];
                        bb += sf * prodSpec[i][2];
                    }
                }
            }
        }
    }
    outCol[0] = gl_clampf(rr, 0.0f, 1.0f);
    outCol[1] = gl_clampf(gg, 0.0f, 1.0f);
    outCol[2] = gl_clampf(bb, 0.0f, 1.0f);
    outCol[3] = gl_clampf(aa, 0.0f, 1.0f);
}

static __inline void gl_emit_scr_tri_to_slice(
    const IGFXGL_PIPELINE *p,
    const IGFXGL_FB       *fb,
    uint32_t               stIdx,
    int                    isBlend,
    const IGFXGL_SCR_VERT *sv0,
    const IGFXGL_SCR_VERT *sv1,
    const IGFXGL_SCR_VERT *sv2,
    float                  area,
    IGFXGL_QUAD_SLICE_OUT *out)
{
    int32_t mnX, mxX;
    int16_t minY, maxY;
    if (gl_fabsf(area) < 1e-4f) {
        out->culled++;
        return;
    }
    mnX = gl_clampi(gl_floori(gl_minf(sv0->sx, gl_minf(sv1->sx, sv2->sx)) + 0.4995f), 0, fb->width);
    mxX = gl_clampi(gl_floori(gl_maxf(sv0->sx, gl_maxf(sv1->sx, sv2->sx)) + 0.5005f), 0, fb->width);
    minY = (int16_t)gl_clampi(gl_floori(gl_minf(sv0->sy, gl_minf(sv1->sy, sv2->sy)) + 0.4995f), 0, fb->height);
    maxY = (int16_t)gl_clampi(gl_floori(gl_maxf(sv0->sy, gl_maxf(sv1->sy, sv2->sy)) + 0.5005f), 0, fb->height);
    (void)p;
    if (mnX < mxX && minY < maxY) {
        uint32_t idx = out->count;
        int32_t triArea = gl_ftoi_round(0.5f * gl_fabsf(area));
        IGFXGL_PRIM *pr;
        if (idx >= out->cap) {
            out->overflow = 1;
            return;
        }
        pr = &out->prims[idx];
        pr->kind = IGFXGL_PRIM_TRI;
        pr->minY = minY;
        pr->maxY = maxY;
        pr->size = 1.0f;
        pr->v[0] = *sv0;
        pr->v[1] = *sv1;
        pr->v[2] = *sv2;
        pr->stateIdx = stIdx;
        out->bounds[idx] = (uint32_t)(uint16_t)minY | ((uint32_t)(uint16_t)maxY << 16);
        out->count = idx + 1u;
        if (minY < out->minY) out->minY = minY;
        if (maxY > out->maxY) out->maxY = maxY;
        if (triArea > 0) {
            out->areaSum += (uint64_t)(uint32_t)triArea;
            if (isBlend) out->blendArea += (uint64_t)(uint32_t)triArea;
        }
    }
}

void igfxgl_clip_emit_mat_quad_to_slice(
    const IGFXGL_PIPELINE    *p,
    const IGFXGL_FB          *fb,
    uint32_t                  stIdx,
    const IGFXGL_MATERIAL    *effMat,
    const IGFXGL_DL_MAT_QUAD *q,
    IGFXGL_QUAD_SLICE_OUT    *out)
{
    const float *mvp = p->mvp;
    const float *mv = p->mvStack[p->mvTop];
    const float *nm = p->normalMat;
    const int doTex0 = (p->texEnable2D[0] || p->texEnable1D[0]);
    const int isBlend = (p->blendEnable != 0);
    const int isFlat = (p->shadeModel == IGFXGL_FLAT);
    const int needEye = (p->needEyePos != 0);
    const int needFog = (p->fogEnable != 0);
    const int doNorm = (p->normalizeEnable != 0);
    float baseCol[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    float prodDiff[IGFXGL_MAX_LIGHTS][3] = { { 0.0f } };
    float prodSpec[IGFXGL_MAX_LIGHTS][3] = { { 0.0f } };
    float shin;
    int matHasSpec;
    int32_t shinInt;
    IGFXGL_CLIP_VERT cv[4];
    int k, tri;

    gl_mat_quad_build_cache(p, effMat, baseCol, prodDiff, prodSpec, &matHasSpec, &shin, &shinInt);

    for (k = 0; k < 4; k++) {
        const IGFXGL_DL_QUAD_VERT *v = &q->v[k];
        float eye[3] = { 0.0f, 0.0f, 0.0f };
        float eyeN[3];
        cv[k].clip[0] = mvp[0] * v->x + mvp[4] * v->y + mvp[ 8] * v->z + mvp[12];
        cv[k].clip[1] = mvp[1] * v->x + mvp[5] * v->y + mvp[ 9] * v->z + mvp[13];
        cv[k].clip[2] = mvp[2] * v->x + mvp[6] * v->y + mvp[10] * v->z + mvp[14];
        cv[k].clip[3] = mvp[3] * v->x + mvp[7] * v->y + mvp[11] * v->z + mvp[15];
        if (needEye) {
            eye[0] = mv[0] * v->x + mv[4] * v->y + mv[ 8] * v->z + mv[12];
            eye[1] = mv[1] * v->x + mv[5] * v->y + mv[ 9] * v->z + mv[13];
            eye[2] = mv[2] * v->x + mv[6] * v->y + mv[10] * v->z + mv[14];
        } else if (needFog) {
            eye[2] = mv[2] * v->x + mv[6] * v->y + mv[10] * v->z + mv[14];
        }
        eyeN[0] = nm[0] * v->nx + nm[3] * v->ny + nm[6] * v->nz;
        eyeN[1] = nm[1] * v->nx + nm[4] * v->ny + nm[7] * v->nz;
        eyeN[2] = nm[2] * v->nx + nm[5] * v->ny + nm[8] * v->nz;
        if (doNorm) {
            float l2 = eyeN[0] * eyeN[0] + eyeN[1] * eyeN[1] + eyeN[2] * eyeN[2];
            if (gl_fabsf(l2 - 1.0f) > 1e-4f) {
                float inv = gl_fast_rsqrtf(l2);
                eyeN[0] *= inv; eyeN[1] *= inv; eyeN[2] *= inv;
            }
        }
        gl_mat_quad_shade_local(p, baseCol, prodDiff, prodSpec, matHasSpec, shin, shinInt,
                                eye, eyeN, cv[k].color);
        if (needFog) {
            float c = gl_fabsf(eye[2]);
            float f = 1.0f;
            if (p->fogMode == IGFXGL_LINEAR) {
                float span = p->fogEnd - p->fogStart;
                f = (gl_fabsf(span) > 1e-6f) ? ((p->fogEnd - c) / span) : 0.0f;
            } else if (p->fogMode == IGFXGL_EXP) {
                f = gl_expf(-p->fogDensity * c);
            } else if (p->fogMode == IGFXGL_EXP2) {
                float d = p->fogDensity * c;
                f = gl_expf(-(d * d));
            }
            cv[k].fog = gl_clampf(f, 0.0f, 1.0f);
        } else {
            cv[k].fog = 1.0f;
        }
        if (doTex0) {
            cv[k].tex[0][0] = v->s;
            cv[k].tex[0][1] = v->t;
            cv[k].tex[0][2] = 1.0f;
        } else {
            cv[k].tex[0][0] = 0.0f;
            cv[k].tex[0][1] = 0.0f;
            cv[k].tex[0][2] = 1.0f;
        }
        cv[k].tex[1][0] = 0.0f;
        cv[k].tex[1][1] = 0.0f;
        cv[k].tex[1][2] = 1.0f;
    }

    for (tri = 0; tri < 2; tri++) {
        IGFXGL_CLIP_VERT polyIn[3];
        IGFXGL_CLIP_VERT polyOut[16];
        uint32_t out0 = 0u, out1 = 0u, out2 = 0u;
        int pl, n, i;
        polyIn[0] = cv[0];
        polyIn[1] = (tri == 0) ? cv[1] : cv[2];
        polyIn[2] = (tri == 0) ? cv[2] : cv[3];
        if (isFlat) {
            polyIn[0].color[0] = polyIn[2].color[0];
            polyIn[0].color[1] = polyIn[2].color[1];
            polyIn[0].color[2] = polyIn[2].color[2];
            polyIn[0].color[3] = polyIn[2].color[3];
            polyIn[1].color[0] = polyIn[2].color[0];
            polyIn[1].color[1] = polyIn[2].color[1];
            polyIn[1].color[2] = polyIn[2].color[2];
            polyIn[1].color[3] = polyIn[2].color[3];
        }
        for (pl = 0; pl < 6; pl++) {
            if (gl_plane_dist(pl, polyIn[0].clip) < 0.0f) out0 |= (1u << pl);
            if (gl_plane_dist(pl, polyIn[1].clip) < 0.0f) out1 |= (1u << pl);
            if (gl_plane_dist(pl, polyIn[2].clip) < 0.0f) out2 |= (1u << pl);
        }
        if ((out0 & out1 & out2) != 0u) {
            out->culled++;
            continue;
        }
        if ((out0 | out1 | out2) == 0u) {
            polyOut[0] = polyIn[0];
            polyOut[1] = polyIn[1];
            polyOut[2] = polyIn[2];
            n = 3;
        } else {
            n = gl_clip_poly(polyIn, 3, polyOut, 16);
            if (n < 3) {
                out->culled++;
                continue;
            }
        }
        for (i = 1; i + 1 < n; i++) {
            IGFXGL_SCR_VERT sv0, sv1, sv2;
            float area;
            int isFront;
            gl_to_screen(p, fb, &polyOut[0], &sv0);
            gl_to_screen(p, fb, &polyOut[i], &sv1);
            gl_to_screen(p, fb, &polyOut[i + 1], &sv2);
            area = (sv1.sx - sv0.sx) * (sv2.sy - sv0.sy) - (sv2.sx - sv0.sx) * (sv1.sy - sv0.sy);
            isFront = (p->frontFace == IGFXGL_CCW) ? (area < 0.0f) : (area > 0.0f);
            if (p->cullFace &&
                (p->cullFaceMode == IGFXGL_FRONT_AND_BACK ||
                 (p->cullFaceMode == IGFXGL_BACK && !isFront) ||
                 (p->cullFaceMode == IGFXGL_FRONT && isFront))) {
                out->culled++;
                continue;
            }
            gl_emit_scr_tri_to_slice(p, fb, stIdx, isBlend, &sv0, &sv1, &sv2, area, out);
        }
    }
}

int igfxgl_test_aabb_frustum(const float mvp[16], const float bmin[3], const float bmax[3]) {
    uint32_t ocAnd = 0x3Fu, ocAll = 0u;
    int allWGood = 1, c;
    for (c = 0; c < 8; c++) {
        float x = (c & 1) ? bmax[0] : bmin[0];
        float y = (c & 2) ? bmax[1] : bmin[1];
        float z = (c & 4) ? bmax[2] : bmin[2];
        float cx = mvp[0] * x + mvp[4] * y + mvp[ 8] * z + mvp[12];
        float cy = mvp[1] * x + mvp[5] * y + mvp[ 9] * z + mvp[13];
        float cz = mvp[2] * x + mvp[6] * y + mvp[10] * z + mvp[14];
        float cw = mvp[3] * x + mvp[7] * y + mvp[11] * z + mvp[15];
        uint32_t oc = 0u;
        if (cx < -cw) oc |= 1u;
        if (cx >  cw) oc |= 2u;
        if (cy < -cw) oc |= 4u;
        if (cy >  cw) oc |= 8u;
        if (cz < -cw) oc |= 16u;
        if (cz >  cw) oc |= 32u;
        if (!(cw > 1e-6f && cw < 1e38f)) allWGood = 0;
        ocAnd &= oc;
        ocAll |= oc;
    }
    if (ocAnd != 0u) return -1;
    if (ocAll == 0u && allWGood) return 1;
    return 0;
}

int igfxgl_test_aabb_frustum_screen(
    const IGFXGL_PIPELINE *p,
    const IGFXGL_FB       *fb,
    const float            bmin[3],
    const float            bmax[3],
    int                    allowSubpx)
{
    const float *mvp = p->mvp;
    uint32_t ocAnd = 0x3Fu, ocAll = 0u;
    int allWGood = 1, allWSafe = 1, c;
    float cxArr[8], cyArr[8], cwArr[8];
    for (c = 0; c < 8; c++) {
        float x = (c & 1) ? bmax[0] : bmin[0];
        float y = (c & 2) ? bmax[1] : bmin[1];
        float z = (c & 4) ? bmax[2] : bmin[2];
        float cx = (mvp[0] * x + mvp[4] * y) + (mvp[ 8] * z + mvp[12]);
        float cy = (mvp[1] * x + mvp[5] * y) + (mvp[ 9] * z + mvp[13]);
        float cz = (mvp[2] * x + mvp[6] * y) + (mvp[10] * z + mvp[14]);
        float cw = (mvp[3] * x + mvp[7] * y) + (mvp[11] * z + mvp[15]);
        uint32_t oc = 0u;
        cxArr[c] = cx; cyArr[c] = cy; cwArr[c] = cw;
        if (cx < -cw) oc |= 1u;
        if (cx >  cw) oc |= 2u;
        if (cy < -cw) oc |= 4u;
        if (cy >  cw) oc |= 8u;
        if (cz < -cw) oc |= 16u;
        if (cz >  cw) oc |= 32u;
        if (!(cw > 1e-6f && cw < 1e38f)) allWGood = 0;
        if (!(cw > 1e-4f && cw < 1e30f)) allWSafe = 0;
        ocAnd &= oc;
        ocAll |= oc;
    }
    if (ocAnd != 0u) return -1;
    if (allowSubpx && allWSafe && p->vpW > 0 && p->vpH > 0 && fb->width > 0 && fb->height > 0) {
        float iw0 = 1.0f / cwArr[0];
        float nxMin = cxArr[0] * iw0, nxMax = nxMin;
        float nyMin = cyArr[0] * iw0, nyMax = nyMin;
        int32_t pxL, pxH, pyL, pyH;
        for (c = 1; c < 8; c++) {
            float iw = 1.0f / cwArr[c];
            float nx = cxArr[c] * iw;
            float ny = cyArr[c] * iw;
            if (nx < nxMin) nxMin = nx; else if (nx > nxMax) nxMax = nx;
            if (ny < nyMin) nyMin = ny; else if (ny > nyMax) nyMax = ny;
        }
        pxL = gl_clampi(gl_floori(p->vpBiasX + nxMin * p->vpScaleX + 0.490f), 0, fb->width);
        pxH = gl_clampi(gl_floori(p->vpBiasX + nxMax * p->vpScaleX + 0.510f), 0, fb->width);
        pyL = gl_clampi(gl_floori(p->vpBiasY - nyMax * p->vpScaleY + 0.490f), 0, fb->height);
        pyH = gl_clampi(gl_floori(p->vpBiasY - nyMin * p->vpScaleY + 0.510f), 0, fb->height);
        if (pxL >= pxH || pyL >= pyH) return -2;
    }
    if (ocAll == 0u && allWGood) return 1;
    return 0;
}

void igfxgl_xform_tri_pos_range(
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
    const float vpScaleX = p->vpScaleX, vpBiasX = p->vpBiasX;
    const float vpScaleY = p->vpScaleY, vpBiasY = p->vpBiasY;
    const float zScale = p->zScale, zBias = p->zBias;
    const int needEyeZ = (p->fogEnable != 0 || p->needEyePos != 0);
    const int32_t fbW = fb->width, fbH = fb->height;
    uint32_t i, end = start + count;

    for (i = start; i < end; i++) {
        float x = pos[i].x, y = pos[i].y, z = pos[i].z;
        float cx = mvp[0] * x + mvp[4] * y + mvp[ 8] * z + mvp[12];
        float cy = mvp[1] * x + mvp[5] * y + mvp[ 9] * z + mvp[13];
        float cz = mvp[2] * x + mvp[6] * y + mvp[10] * z + mvp[14];
        float cw = mvp[3] * x + mvp[7] * y + mvp[11] * z + mvp[15];
        uint32_t oc = 0u;
        if (!allInside) {
            uint32_t ucw = gl_f2u(cw);
            if (!(ucw > 0u && ucw < 0x7F800000u &&
                  (gl_f2u(cx) & 0x7FFFFFFFu) <= ucw &&
                  (gl_f2u(cy) & 0x7FFFFFFFu) <= ucw &&
                  (gl_f2u(cz) & 0x7FFFFFFFu) <= ucw)) {
                if (cx < -cw) oc |= 1u;
                if (cx >  cw) oc |= 2u;
                if (cy < -cw) oc |= 4u;
                if (cy >  cw) oc |= 8u;
                if (cz < -cw) oc |= 16u;
                if (cz >  cw) oc |= 32u;
            }
        }
        outPos[i].outcode = oc;
        if (oc == 0u) {
            float iw = (gl_fabsf(cw) > 1e-9f) ? (1.0f / cw) : 0.0f;
            float dz = zBias + cz * iw * zScale;
            float sx = vpBiasX + cx * iw * vpScaleX;
            float sy = vpBiasY - cy * iw * vpScaleY;
            outPos[i].sx = sx;
            outPos[i].sy = sy;
            outPos[i].sz = gl_clampf(dz, 0.0f, 1.0f) * 16777215.0f;
            outPos[i].invW = iw;
            outPos[i].eyeZ = needEyeZ ? (mv[2] * x + mv[6] * y + mv[10] * z + mv[14]) : 0.0f;
            if (outBox) {
                outBox[i].b[0] = (int16_t)gl_clampi(gl_floori(sx + 0.4995f), 0, fbW);
                outBox[i].b[1] = (int16_t)gl_clampi(gl_floori(sy + 0.4995f), 0, fbH);
                outBox[i].b[2] = (int16_t)(-gl_clampi(gl_floori(sx + 0.5005f), 0, fbW));
                outBox[i].b[3] = (int16_t)(-gl_clampi(gl_floori(sy + 0.5005f), 0, fbH));
            }
        } else {
            outPos[i].sx = 0.0f;
            outPos[i].sy = 0.0f;
            outPos[i].sz = 0.0f;
            outPos[i].invW = 0.0f;
            outPos[i].eyeZ = 0.0f;
            if (outBox) {
                outBox[i].b[0] = -16384;
                outBox[i].b[1] = -16384;
                outBox[i].b[2] = -16384;
                outBox[i].b[3] = -16384;
            }
        }
    }
}

void igfxgl_submit_mat_quads_range(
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
    const float vpScaleX = p->vpScaleX, vpBiasX = p->vpBiasX;
    const float vpScaleY = p->vpScaleY, vpBiasY = p->vpBiasY;
    const float zScale = p->zScale, zBias = p->zBias;
    const int isFlat = (p->shadeModel == IGFXGL_FLAT);
    const int isBlend = (p->blendEnable != 0);
    const int doTex0 = (p->texEnable2D[0] || p->texEnable1D[0]);
    const int needEye = (p->needEyePos != 0);
    const int needFog = (p->fogEnable != 0);
    const int doNorm = (p->normalizeEnable != 0);
    const int cullFace = (p->cullFace != 0);
    const uint32_t cullMode = p->cullFaceMode;
    const int ccw = (p->frontFace == IGFXGL_CCW);
    const float fogEnd = p->fogEnd, fogDensity = p->fogDensity;
    const float fogSpan = fogEnd - p->fogStart;
    const float invFogSpan = (gl_fabsf(fogSpan) > 1e-6f) ? (1.0f / fogSpan) : 0.0f;
    const uint32_t fogMode = p->fogMode;
    IGFXGL_MATERIAL effMat = *baseMat;
    uint32_t lastMatIdx = 0xFFFFFFFFu;
    float baseCol[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    float prodDiff[IGFXGL_MAX_LIGHTS][3] = { { 0.0f } };
    float prodSpec[IGFXGL_MAX_LIGHTS][3] = { { 0.0f } };
    float shin = 0.0f;
    int matHasSpec = 0;
    int32_t shinInt = -1;
    uint32_t qi, end = start + count;

    for (qi = start; qi < end; qi++) {
        const IGFXGL_DL_MAT_QUAD *q = &quads[qi];
        uint32_t qStIdx = stIdxMap ? stIdxMap[q->texIdx] : 0u;
        float cx[4], cy[4], cz[4], cw[4];
        uint8_t oc[4];
        int k;

        for (k = 0; k < 4; k++) {
            const IGFXGL_DL_QUAD_VERT *v = &q->v[k];
            uint8_t o = 0u;
            cx[k] = mvp[0] * v->x + mvp[4] * v->y + mvp[ 8] * v->z + mvp[12];
            cy[k] = mvp[1] * v->x + mvp[5] * v->y + mvp[ 9] * v->z + mvp[13];
            cz[k] = mvp[2] * v->x + mvp[6] * v->y + mvp[10] * v->z + mvp[14];
            cw[k] = mvp[3] * v->x + mvp[7] * v->y + mvp[11] * v->z + mvp[15];
            if (!allInside) {
                uint32_t ucw = gl_f2u(cw[k]);
                if (!(ucw > 0u && ucw < 0x7F800000u &&
                      (gl_f2u(cx[k]) & 0x7FFFFFFFu) <= ucw &&
                      (gl_f2u(cy[k]) & 0x7FFFFFFFu) <= ucw &&
                      (gl_f2u(cz[k]) & 0x7FFFFFFFu) <= ucw)) {
                    if (cx[k] < -cw[k]) o |= 1u;
                    if (cx[k] >  cw[k]) o |= 2u;
                    if (cy[k] < -cw[k]) o |= 4u;
                    if (cy[k] >  cw[k]) o |= 8u;
                    if (cz[k] < -cw[k]) o |= 16u;
                    if (cz[k] >  cw[k]) o |= 32u;
                }
            }
            oc[k] = o;
        }

        if (!allInside) {
            if ((oc[0] & oc[1] & oc[2] & oc[3]) != 0u) {
                out->culled += 2u;
                continue;
            }
            if ((oc[0] | oc[1] | oc[2] | oc[3]) != 0u) {
                if (q->matIdx != lastMatIdx) {
                    effMat = *baseMat;
                    if (matTable) igfxgl_apply_mat_entry(&effMat, &matTable[q->matIdx]);
                    gl_mat_quad_build_cache(p, &effMat, baseCol, prodDiff, prodSpec,
                                            &matHasSpec, &shin, &shinInt);
                    lastMatIdx = q->matIdx;
                }
                igfxgl_clip_emit_mat_quad_to_slice(p, fb, qStIdx, &effMat, q, out);
                continue;
            }
        }

        {
            float sx[4], sy[4], sz[4], invW[4];
            float a0, a1;
            int k0, k1;
            int32_t mnX0 = 0, mxX0 = 0, mnX1 = 0, mxX1 = 0;
            int16_t mnY0 = 0, mxY0 = 0, mnY1 = 0, mxY1 = 0;
            for (k = 0; k < 4; k++) {
                float iw = (gl_fabsf(cw[k]) > 1e-9f) ? (1.0f / cw[k]) : 0.0f;
                float dz = zBias + cz[k] * iw * zScale;
                invW[k] = iw;
                sx[k] = vpBiasX + cx[k] * iw * vpScaleX;
                sy[k] = vpBiasY - cy[k] * iw * vpScaleY;
                sz[k] = gl_clampf(dz, 0.0f, 1.0f) * 16777215.0f;
            }
            a0 = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (sy[1] - sy[0]);
            a1 = (sx[2] - sx[0]) * (sy[3] - sy[0]) - (sx[3] - sx[0]) * (sy[2] - sy[0]);
            {
                int f0 = ccw ? (a0 < 0.0f) : (a0 > 0.0f);
                int f1 = ccw ? (a1 < 0.0f) : (a1 > 0.0f);
                k0 = !((cullFace && (cullMode == IGFXGL_FRONT_AND_BACK ||
                                     (cullMode == IGFXGL_BACK && !f0) ||
                                     (cullMode == IGFXGL_FRONT && f0))) ||
                       gl_fabsf(a0) < 1e-4f);
                k1 = !((cullFace && (cullMode == IGFXGL_FRONT_AND_BACK ||
                                     (cullMode == IGFXGL_BACK && !f1) ||
                                     (cullMode == IGFXGL_FRONT && f1))) ||
                       gl_fabsf(a1) < 1e-4f);
            }
            if (!k0) out->culled++;
            if (!k1) out->culled++;
            if (k0) {
                mnX0 = gl_clampi(gl_floori(gl_minf(sx[0], gl_minf(sx[1], sx[2])) + 0.4995f), 0, fb->width);
                mxX0 = gl_clampi(gl_floori(gl_maxf(sx[0], gl_maxf(sx[1], sx[2])) + 0.5005f), 0, fb->width);
                mnY0 = (int16_t)gl_clampi(gl_floori(gl_minf(sy[0], gl_minf(sy[1], sy[2])) + 0.4995f), 0, fb->height);
                mxY0 = (int16_t)gl_clampi(gl_floori(gl_maxf(sy[0], gl_maxf(sy[1], sy[2])) + 0.5005f), 0, fb->height);
                if (mnX0 >= mxX0 || mnY0 >= mxY0) k0 = 0;
            }
            if (k1) {
                mnX1 = gl_clampi(gl_floori(gl_minf(sx[0], gl_minf(sx[2], sx[3])) + 0.4995f), 0, fb->width);
                mxX1 = gl_clampi(gl_floori(gl_maxf(sx[0], gl_maxf(sx[2], sx[3])) + 0.5005f), 0, fb->width);
                mnY1 = (int16_t)gl_clampi(gl_floori(gl_minf(sy[0], gl_minf(sy[2], sy[3])) + 0.4995f), 0, fb->height);
                mxY1 = (int16_t)gl_clampi(gl_floori(gl_maxf(sy[0], gl_maxf(sy[2], sy[3])) + 0.5005f), 0, fb->height);
                if (mnX1 >= mxX1 || mnY1 >= mxY1) k1 = 0;
            }
            if (!k0 && !k1) continue;

            if (q->matIdx != lastMatIdx) {
                effMat = *baseMat;
                if (matTable) igfxgl_apply_mat_entry(&effMat, &matTable[q->matIdx]);
                gl_mat_quad_build_cache(p, &effMat, baseCol, prodDiff, prodSpec,
                                        &matHasSpec, &shin, &shinInt);
                lastMatIdx = q->matIdx;
            }

            {
                IGFXGL_SCR_VERT sv[4];
                int sameNorm = ((q->flags & 1u) != 0u);
                int share = sameNorm && (isFlat || p->allLightsDirectional);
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
                        if (gl_fabsf(l2 - 1.0f) > 1e-4f) {
                            float inv = gl_fast_rsqrtf(l2);
                            sharedEyeN[0] *= inv; sharedEyeN[1] *= inv; sharedEyeN[2] *= inv;
                        }
                    }
                }
                needV[0] = 1;
                needV[1] = k0;
                needV[2] = 1;
                needV[3] = k1;
                for (k = 0; k < 4; k++) {
                    const IGFXGL_DL_QUAD_VERT *v = &q->v[k];
                    float eye[3] = { 0.0f, 0.0f, 0.0f };
                    if (!needV[k]) continue;
                    sv[k].sx = sx[k];
                    sv[k].sy = sy[k];
                    sv[k].sz = sz[k];
                    sv[k].invW = invW[k];
                    if (needEye) {
                        eye[0] = mv[0] * v->x + mv[4] * v->y + mv[ 8] * v->z + mv[12];
                        eye[1] = mv[1] * v->x + mv[5] * v->y + mv[ 9] * v->z + mv[13];
                        eye[2] = mv[2] * v->x + mv[6] * v->y + mv[10] * v->z + mv[14];
                    } else if (needFog) {
                        eye[2] = mv[2] * v->x + mv[6] * v->y + mv[10] * v->z + mv[14];
                    }
                    if (!share || !sharedDone) {
                        float eyeN[3], col[4];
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
                                if (gl_fabsf(l2 - 1.0f) > 1e-4f) {
                                    float inv = gl_fast_rsqrtf(l2);
                                    eyeN[0] *= inv; eyeN[1] *= inv; eyeN[2] *= inv;
                                }
                            }
                        }
                        gl_mat_quad_shade_local(p, baseCol, prodDiff, prodSpec,
                                                matHasSpec, shin, shinInt, eye, eyeN, col);
                        sv[k].color = gl_pack_bgra_f(col[0], col[1], col[2], col[3]);
                        if (share) {
                            sharedCol = sv[k].color;
                            sharedDone = 1;
                        }
                    } else {
                        sv[k].color = sharedCol;
                    }
                    if (needFog) {
                        float c = gl_fabsf(eye[2]);
                        float f = 1.0f;
                        if (fogMode == IGFXGL_LINEAR) {
                            f = (fogEnd - c) * invFogSpan;
                        } else if (fogMode == IGFXGL_EXP) {
                            f = gl_expf(-fogDensity * c);
                        } else if (fogMode == IGFXGL_EXP2) {
                            float d = fogDensity * c;
                            f = gl_expf(-(d * d));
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
                if (k0) {
                    uint32_t idx = out->count;
                    if (idx >= out->cap) { out->overflow = 1; return; }
                    {
                        IGFXGL_PRIM *pr = &out->prims[idx];
                        int32_t triArea = gl_ftoi_round(0.5f * gl_fabsf(a0));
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
                        int32_t triArea = gl_ftoi_round(0.5f * gl_fabsf(a1));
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

/* ---- Round 23: Coalesced DL_OP_STATE_TRIS helpers & scalar fallback ---- */

static __inline void gl_to_screen_state_tri(
    const IGFXGL_PIPELINE *p,
    const IGFXGL_FB       *fb,
    int                    doTex0,
    const IGFXGL_CLIP_VERT *c,
    IGFXGL_SCR_VERT       *s)
{
    float invW = (gl_fabsf(c->clip[3]) > 1e-9f) ? (1.0f / c->clip[3]) : 0.0f;
    float nx = c->clip[0] * invW;
    float ny = c->clip[1] * invW;
    float nz = c->clip[2] * invW;
    float dz = p->depthNear + (nz * 0.5f + 0.5f) * (p->depthFar - p->depthNear);
    s->sx = (float)p->vpX + (nx * 0.5f + 0.5f) * (float)p->vpW;
    s->sy = (float)fb->height - ((float)p->vpY + (ny * 0.5f + 0.5f) * (float)p->vpH);
    s->sz = gl_clampf(dz, 0.0f, 1.0f) * 16777215.0f;
    s->invW = invW;
    s->color = gl_pack_bgra_f(c->color[0], c->color[1], c->color[2], c->color[3]);
    s->fog = c->fog;
    if (doTex0) {
        if (c->tex[0][2] == 1.0f) {
            s->s[0] = c->tex[0][0];
            s->t[0] = c->tex[0][1];
        } else {
            float invQ = (gl_fabsf(c->tex[0][2]) > 1e-9f) ? (1.0f / c->tex[0][2]) : 1.0f;
            s->s[0] = c->tex[0][0] * invQ;
            s->t[0] = c->tex[0][1] * invQ;
        }
    } else {
        s->s[0] = 0.0f;
        s->t[0] = 0.0f;
    }
    s->s[1] = 0.0f;
    s->t[1] = 0.0f;
}

void igfxgl_clip_emit_state_tri_to_slice(
    const IGFXGL_PIPELINE           *p,
    const IGFXGL_FB                 *fb,
    const IGFXGL_RESOLVED_TRI_STATE *rs,
    const IGFXGL_MATERIAL           *effMat,
    const IGFXGL_DL_STATE_TRI       *tri,
    IGFXGL_QUAD_SLICE_OUT           *out)
{
    const float *mvp = p->mvp;
    const float *mv = p->mvStack[p->mvTop];
    const float *nm = p->normalMat;
    const int doTex0 = (rs->doTex0 != 0u);
    const int isBlend = (rs->isBlend != 0u);
    const int isFlat = (rs->isFlat != 0u);
    const int cullFace = (rs->cullFace != 0u);
    const int needEye = (p->needEyePos != 0);
    const int needFog = (p->fogEnable != 0);
    const int doNorm = (p->normalizeEnable != 0);
    const float inv255 = 1.0f / 255.0f;
    float baseCol[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    float prodDiff[IGFXGL_MAX_LIGHTS][3] = { { 0.0f } };
    float prodSpec[IGFXGL_MAX_LIGHTS][3] = { { 0.0f } };
    float shin = 0.0f;
    int matHasSpec = 0;
    int32_t shinInt = -1;
    IGFXGL_CLIP_VERT polyIn[3];
    IGFXGL_CLIP_VERT polyOut[16];
    uint32_t out0 = 0u, out1 = 0u, out2 = 0u;
    int k, pl, n, i;

    if (p->lightingEnable) {
        gl_mat_quad_build_cache(p, effMat, baseCol, prodDiff, prodSpec,
                                &matHasSpec, &shin, &shinInt);
    }

    for (k = 0; k < 3; k++) {
        const IGFXGL_DL_QUAD_VERT *v = &tri->v[k];
        float eye[3] = { 0.0f, 0.0f, 0.0f };
        polyIn[k].clip[0] = mvp[0] * v->x + mvp[4] * v->y + mvp[ 8] * v->z + mvp[12];
        polyIn[k].clip[1] = mvp[1] * v->x + mvp[5] * v->y + mvp[ 9] * v->z + mvp[13];
        polyIn[k].clip[2] = mvp[2] * v->x + mvp[6] * v->y + mvp[10] * v->z + mvp[14];
        polyIn[k].clip[3] = mvp[3] * v->x + mvp[7] * v->y + mvp[11] * v->z + mvp[15];
        if (needEye) {
            eye[0] = mv[0] * v->x + mv[4] * v->y + mv[ 8] * v->z + mv[12];
            eye[1] = mv[1] * v->x + mv[5] * v->y + mv[ 9] * v->z + mv[13];
            eye[2] = mv[2] * v->x + mv[6] * v->y + mv[10] * v->z + mv[14];
        } else if (needFog) {
            eye[2] = mv[2] * v->x + mv[6] * v->y + mv[10] * v->z + mv[14];
        }
        if (p->lightingEnable) {
            if (!isFlat || k == 2) {
                float eyeN[3];
                eyeN[0] = nm[0] * v->nx + nm[3] * v->ny + nm[6] * v->nz;
                eyeN[1] = nm[1] * v->nx + nm[4] * v->ny + nm[7] * v->nz;
                eyeN[2] = nm[2] * v->nx + nm[5] * v->ny + nm[8] * v->nz;
                if (doNorm) {
                    float l2 = eyeN[0] * eyeN[0] + eyeN[1] * eyeN[1] + eyeN[2] * eyeN[2];
                    if (gl_fabsf(l2 - 1.0f) > 1e-4f) {
                        float inv = gl_fast_rsqrtf(l2);
                        eyeN[0] *= inv; eyeN[1] *= inv; eyeN[2] *= inv;
                    }
                }
                gl_mat_quad_shade_local(p, baseCol, prodDiff, prodSpec, matHasSpec,
                                        shin, shinInt, eye, eyeN, polyIn[k].color);
            } else {
                polyIn[k].color[0] = 0.0f;
                polyIn[k].color[1] = 0.0f;
                polyIn[k].color[2] = 0.0f;
                polyIn[k].color[3] = 1.0f;
            }
        } else {
            polyIn[k].color[0] = (float)((v->color >> 16) & 0xFFu) * inv255;
            polyIn[k].color[1] = (float)((v->color >>  8) & 0xFFu) * inv255;
            polyIn[k].color[2] = (float)( v->color        & 0xFFu) * inv255;
            polyIn[k].color[3] = (float)((v->color >> 24) & 0xFFu) * inv255;
        }
        if (needFog) {
            float c = gl_fabsf(eye[2]);
            float f = 1.0f;
            if (p->fogMode == IGFXGL_LINEAR) {
                float span = p->fogEnd - p->fogStart;
                f = (gl_fabsf(span) > 1e-6f) ? ((p->fogEnd - c) / span) : 0.0f;
            } else if (p->fogMode == IGFXGL_EXP) {
                f = gl_expf(-p->fogDensity * c);
            } else if (p->fogMode == IGFXGL_EXP2) {
                float d = p->fogDensity * c;
                f = gl_expf(-(d * d));
            }
            polyIn[k].fog = gl_clampf(f, 0.0f, 1.0f);
        } else {
            polyIn[k].fog = 1.0f;
        }
        if (doTex0) {
            polyIn[k].tex[0][0] = v->s;
            polyIn[k].tex[0][1] = v->t;
            polyIn[k].tex[0][2] = 1.0f;
        } else {
            polyIn[k].tex[0][0] = 0.0f;
            polyIn[k].tex[0][1] = 0.0f;
            polyIn[k].tex[0][2] = 1.0f;
        }
        polyIn[k].tex[1][0] = 0.0f;
        polyIn[k].tex[1][1] = 0.0f;
        polyIn[k].tex[1][2] = 1.0f;
    }

    if (isFlat) {
        polyIn[0].color[0] = polyIn[2].color[0];
        polyIn[0].color[1] = polyIn[2].color[1];
        polyIn[0].color[2] = polyIn[2].color[2];
        polyIn[0].color[3] = polyIn[2].color[3];
        polyIn[1].color[0] = polyIn[2].color[0];
        polyIn[1].color[1] = polyIn[2].color[1];
        polyIn[1].color[2] = polyIn[2].color[2];
        polyIn[1].color[3] = polyIn[2].color[3];
    }

    for (pl = 0; pl < 6; pl++) {
        if (gl_plane_dist(pl, polyIn[0].clip) < 0.0f) out0 |= (1u << pl);
        if (gl_plane_dist(pl, polyIn[1].clip) < 0.0f) out1 |= (1u << pl);
        if (gl_plane_dist(pl, polyIn[2].clip) < 0.0f) out2 |= (1u << pl);
    }
    if ((out0 & out1 & out2) != 0u) {
        out->culled++;
        return;
    }
    if ((out0 | out1 | out2) == 0u) {
        polyOut[0] = polyIn[0];
        polyOut[1] = polyIn[1];
        polyOut[2] = polyIn[2];
        n = 3;
    } else {
        n = gl_clip_poly(polyIn, 3, polyOut, 16);
        if (n < 3) {
            out->culled++;
            return;
        }
    }
    for (i = 1; i + 1 < n; i++) {
        IGFXGL_SCR_VERT sv0, sv1, sv2;
        float area;
        int isFront;
        gl_to_screen_state_tri(p, fb, doTex0, &polyOut[0], &sv0);
        gl_to_screen_state_tri(p, fb, doTex0, &polyOut[i], &sv1);
        gl_to_screen_state_tri(p, fb, doTex0, &polyOut[i + 1], &sv2);
        area = (sv1.sx - sv0.sx) * (sv2.sy - sv0.sy) - (sv2.sx - sv0.sx) * (sv1.sy - sv0.sy);
        isFront = (p->frontFace == IGFXGL_CCW) ? (area < 0.0f) : (area > 0.0f);
        if (cullFace &&
            (p->cullFaceMode == IGFXGL_FRONT_AND_BACK ||
             (p->cullFaceMode == IGFXGL_BACK && !isFront) ||
             (p->cullFaceMode == IGFXGL_FRONT && isFront))) {
            out->culled++;
            continue;
        }
        gl_emit_scr_tri_to_slice(p, fb, rs->stIdx, isBlend, &sv0, &sv1, &sv2, area, out);
    }
}

void igfxgl_submit_state_tris_range(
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
    const float vpScaleX = p->vpScaleX, vpBiasX = p->vpBiasX;
    const float vpScaleY = p->vpScaleY, vpBiasY = p->vpBiasY;
    const float zScale = p->zScale, zBias = p->zBias;
    const int needEye = (p->needEyePos != 0);
    const int needFog = (p->fogEnable != 0);
    const int doNorm = (p->normalizeEnable != 0);
    const uint32_t cullMode = p->cullFaceMode;
    const int ccw = (p->frontFace == IGFXGL_CCW);
    const float fogEnd = p->fogEnd, fogDensity = p->fogDensity;
    const float fogSpan = fogEnd - p->fogStart;
    const float invFogSpan = (gl_fabsf(fogSpan) > 1e-6f) ? (1.0f / fogSpan) : 0.0f;
    const uint32_t fogMode = p->fogMode;
    IGFXGL_MATERIAL effMat = *baseMat;
    uint32_t lastMatIdx = 0xFFFFFFFFu;
    float baseCol[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    float prodDiff[IGFXGL_MAX_LIGHTS][3] = { { 0.0f } };
    float prodSpec[IGFXGL_MAX_LIGHTS][3] = { { 0.0f } };
    float shin = 0.0f;
    int matHasSpec = 0;
    int32_t shinInt = -1;
    uint32_t ti, end = start + count;
    const IGFXGL_TRI_CLUSTER *clusters = p->stateTriClusters;
    const uint32_t clusterCount = clusters ? p->stateTriClusterCount : 0u;
    uint32_t clusterPassEnd = 0u;

    for (ti = start; ti < end; ti++) {
        const IGFXGL_DL_STATE_TRI *t;
        const IGFXGL_RESOLVED_TRI_STATE *rs;
        uint32_t stSlot, tFlags;
        float sx[3], sy[3], sz[3], invW[3], preEyeZ[3] = { 0.0f, 0.0f, 0.0f };
        int k;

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
                cres = igfxgl_test_aabb_frustum_screen(p, fb, clusters[ci].bmin, clusters[ci].bmax, 1);
                if (cres >= 0) {
                    clusterPassEnd = cEnd;
                    break;
                }
                if (cres == -1) out->culled += (cEnd - ti);
                else            out->subpxCulled += (cEnd - ti);
                ti = cEnd;
                if (ti >= end) break;
            }
            if (ti >= end) break;
        }

        (void)xfBox;
        if (xfPos && (triIdx8 || triIdx)) {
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
                stSlot = (uint32_t)ix->stSlot;
                tFlags = (uint32_t)ix->flags;
            }
            xp0 = &xfPos[i0];
            xp1 = &xfPos[i1];
            xp2 = &xfPos[i2];
            rs = &resStates[stSlot];
            if (!allInside) {
                uint32_t oc0 = xp0->outcode, oc1 = xp1->outcode, oc2 = xp2->outcode;
                if ((oc0 & oc1 & oc2) != 0u) {
                    out->culled++;
                    continue;
                }
                if ((oc0 | oc1 | oc2) != 0u) {
                    t = &tris[ti];
                    if (t->matIdx != lastMatIdx) {
                        effMat = *baseMat;
                        if (matTable) igfxgl_apply_mat_entry(&effMat, &matTable[t->matIdx]);
                        gl_mat_quad_build_cache(p, &effMat, baseCol, prodDiff, prodSpec,
                                                &matHasSpec, &shin, &shinInt);
                        lastMatIdx = t->matIdx;
                    }
                    igfxgl_clip_emit_state_tri_to_slice(p, fb, rs, &effMat, t, out);
                    continue;
                }
            }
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
                    out->culled++;
                    continue;
                }
                if ((oc0 | oc1 | oc2) != 0u) {
                    if (t->matIdx != lastMatIdx) {
                        effMat = *baseMat;
                        if (matTable) igfxgl_apply_mat_entry(&effMat, &matTable[t->matIdx]);
                        gl_mat_quad_build_cache(p, &effMat, baseCol, prodDiff, prodSpec,
                                                &matHasSpec, &shin, &shinInt);
                        lastMatIdx = t->matIdx;
                    }
                    igfxgl_clip_emit_state_tri_to_slice(p, fb, rs, &effMat, t, out);
                    continue;
                }
            }
            sx[0] = xp0->sx; sy[0] = xp0->sy; sz[0] = xp0->sz; invW[0] = xp0->invW; preEyeZ[0] = xp0->eyeZ;
            sx[1] = xp1->sx; sy[1] = xp1->sy; sz[1] = xp1->sz; invW[1] = xp1->invW; preEyeZ[1] = xp1->eyeZ;
            sx[2] = xp2->sx; sy[2] = xp2->sy; sz[2] = xp2->sz; invW[2] = xp2->invW; preEyeZ[2] = xp2->eyeZ;
        } else {
            float cx[3], cy[3], cz[3], cw[3];
            uint8_t oc[3];
            t = &tris[ti];
            stSlot = (uint32_t)t->stSlot;
            tFlags = (uint32_t)t->flags;
            rs = &resStates[stSlot];
            for (k = 0; k < 3; k++) {
                const IGFXGL_DL_QUAD_VERT *v = &t->v[k];
                uint8_t o = 0u;
                cx[k] = mvp[0] * v->x + mvp[4] * v->y + mvp[ 8] * v->z + mvp[12];
                cy[k] = mvp[1] * v->x + mvp[5] * v->y + mvp[ 9] * v->z + mvp[13];
                cz[k] = mvp[2] * v->x + mvp[6] * v->y + mvp[10] * v->z + mvp[14];
                cw[k] = mvp[3] * v->x + mvp[7] * v->y + mvp[11] * v->z + mvp[15];
                if (!allInside) {
                    uint32_t ucw = gl_f2u(cw[k]);
                    if (!(ucw > 0u && ucw < 0x7F800000u &&
                          (gl_f2u(cx[k]) & 0x7FFFFFFFu) <= ucw &&
                          (gl_f2u(cy[k]) & 0x7FFFFFFFu) <= ucw &&
                          (gl_f2u(cz[k]) & 0x7FFFFFFFu) <= ucw)) {
                        if (cx[k] < -cw[k]) o |= 1u;
                        if (cx[k] >  cw[k]) o |= 2u;
                        if (cy[k] < -cw[k]) o |= 4u;
                        if (cy[k] >  cw[k]) o |= 8u;
                        if (cz[k] < -cw[k]) o |= 16u;
                        if (cz[k] >  cw[k]) o |= 32u;
                    }
                }
                oc[k] = o;
            }
            if (!allInside) {
                if ((oc[0] & oc[1] & oc[2]) != 0u) {
                    out->culled++;
                    continue;
                }
                if ((oc[0] | oc[1] | oc[2]) != 0u) {
                    if (t->matIdx != lastMatIdx) {
                        effMat = *baseMat;
                        if (matTable) igfxgl_apply_mat_entry(&effMat, &matTable[t->matIdx]);
                        gl_mat_quad_build_cache(p, &effMat, baseCol, prodDiff, prodSpec,
                                                &matHasSpec, &shin, &shinInt);
                        lastMatIdx = t->matIdx;
                    }
                    igfxgl_clip_emit_state_tri_to_slice(p, fb, rs, &effMat, t, out);
                    continue;
                }
            }
            for (k = 0; k < 3; k++) {
                float iw = (gl_fabsf(cw[k]) > 1e-9f) ? (1.0f / cw[k]) : 0.0f;
                float dz = zBias + cz[k] * iw * zScale;
                invW[k] = iw;
                sx[k] = vpBiasX + cx[k] * iw * vpScaleX;
                sy[k] = vpBiasY - cy[k] * iw * vpScaleY;
                sz[k] = gl_clampf(dz, 0.0f, 1.0f) * 16777215.0f;
            }
        }

        {
            float area;
            int isFront, mnX, mxX;
            int16_t mnY, mxY;
            area = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (sy[1] - sy[0]);
            isFront = ccw ? (area < 0.0f) : (area > 0.0f);
            if ((rs->cullFace && (cullMode == IGFXGL_FRONT_AND_BACK ||
                                  (cullMode == IGFXGL_BACK && !isFront) ||
                                  (cullMode == IGFXGL_FRONT && isFront))) ||
                gl_fabsf(area) < 1e-4f) {
                out->culled++;
                continue;
            }
            mnX = gl_clampi(gl_floori(gl_minf(sx[0], gl_minf(sx[1], sx[2])) + 0.4995f), 0, fb->width);
            mxX = gl_clampi(gl_floori(gl_maxf(sx[0], gl_maxf(sx[1], sx[2])) + 0.5005f), 0, fb->width);
            mnY = (int16_t)gl_clampi(gl_floori(gl_minf(sy[0], gl_minf(sy[1], sy[2])) + 0.4995f), 0, fb->height);
            mxY = (int16_t)gl_clampi(gl_floori(gl_maxf(sy[0], gl_maxf(sy[1], sy[2])) + 0.5005f), 0, fb->height);
            if (mnX >= mxX || mnY >= mxY) {
                out->subpxCulled++;
                continue;
            }
            if ((mxX - mnX) <= 2 && (mxY - mnY) <= 2) {
                float dx0 = sx[1] - sx[0], dy0 = sy[1] - sy[0];
                float dx1 = sx[2] - sx[1], dy1 = sy[2] - sy[1];
                float dx2 = sx[0] - sx[2], dy2 = sy[0] - sy[2];
                int pyI, pxI, hit = 0;
                for (pyI = (int)mnY; pyI < (int)mxY && !hit; pyI++) {
                    float py = (float)pyI + 0.5f;
                    for (pxI = mnX; pxI < mxX; pxI++) {
                        float px = (float)pxI + 0.5f;
                        float e0 = dx0 * (py - sy[0]) - dy0 * (px - sx[0]);
                        float e1 = dx1 * (py - sy[1]) - dy1 * (px - sx[1]);
                        float e2 = dx2 * (py - sy[2]) - dy2 * (px - sx[2]);
                        if (area > 0.0f) {
                            if (e0 >= -1e-3f && e1 >= -1e-3f && e2 >= -1e-3f) { hit = 1; break; }
                        } else {
                            if (e0 <= 1e-3f && e1 <= 1e-3f && e2 <= 1e-3f) { hit = 1; break; }
                        }
                    }
                }
                if (!hit) {
                    out->subpxCulled++;
                    continue;
                }
            }

            t = &tris[ti];
            if (t->matIdx != lastMatIdx) {
                effMat = *baseMat;
                if (matTable) igfxgl_apply_mat_entry(&effMat, &matTable[t->matIdx]);
                gl_mat_quad_build_cache(p, &effMat, baseCol, prodDiff, prodSpec,
                                        &matHasSpec, &shin, &shinInt);
                lastMatIdx = t->matIdx;
            }

            {
                IGFXGL_SCR_VERT sv[3];
                const int isFlat = (rs->isFlat != 0u);
                const int doTex0 = (rs->doTex0 != 0u);
                const int isBlend = (rs->isBlend != 0u);
                int sameNorm = ((tFlags & 1u) != 0u);
                int share = sameNorm && p->allLightsDirectional;
                uint32_t litCol = 0u;
                int sharedDone = 0;
                float sharedEyeN[3] = { 0.0f, 0.0f, 0.0f };
                if (isFlat) {
                    const IGFXGL_DL_QUAD_VERT *v2 = &t->v[2];
                    float eye[3] = { 0.0f, 0.0f, 0.0f }, eyeN[3], col[4];
                    if (needEye) {
                        eye[0] = mv[0] * v2->x + mv[4] * v2->y + mv[ 8] * v2->z + mv[12];
                        eye[1] = mv[1] * v2->x + mv[5] * v2->y + mv[ 9] * v2->z + mv[13];
                        eye[2] = mv[2] * v2->x + mv[6] * v2->y + mv[10] * v2->z + mv[14];
                    }
                    eyeN[0] = nm[0] * v2->nx + nm[3] * v2->ny + nm[6] * v2->nz;
                    eyeN[1] = nm[1] * v2->nx + nm[4] * v2->ny + nm[7] * v2->nz;
                    eyeN[2] = nm[2] * v2->nx + nm[5] * v2->ny + nm[8] * v2->nz;
                    if (doNorm) {
                        float l2 = eyeN[0] * eyeN[0] + eyeN[1] * eyeN[1] + eyeN[2] * eyeN[2];
                        if (gl_fabsf(l2 - 1.0f) > 1e-4f) {
                            float inv = gl_fast_rsqrtf(l2);
                            eyeN[0] *= inv; eyeN[1] *= inv; eyeN[2] *= inv;
                        }
                    }
                    gl_mat_quad_shade_local(p, baseCol, prodDiff, prodSpec,
                                            matHasSpec, shin, shinInt, eye, eyeN, col);
                    litCol = gl_pack_bgra_f(col[0], col[1], col[2], col[3]);
                } else if (sameNorm) {
                    const IGFXGL_DL_QUAD_VERT *v0 = &t->v[0];
                    sharedEyeN[0] = nm[0] * v0->nx + nm[3] * v0->ny + nm[6] * v0->nz;
                    sharedEyeN[1] = nm[1] * v0->nx + nm[4] * v0->ny + nm[7] * v0->nz;
                    sharedEyeN[2] = nm[2] * v0->nx + nm[5] * v0->ny + nm[8] * v0->nz;
                    if (doNorm) {
                        float l2 = sharedEyeN[0] * sharedEyeN[0] +
                                   sharedEyeN[1] * sharedEyeN[1] +
                                   sharedEyeN[2] * sharedEyeN[2];
                        if (gl_fabsf(l2 - 1.0f) > 1e-4f) {
                            float inv = gl_fast_rsqrtf(l2);
                            sharedEyeN[0] *= inv; sharedEyeN[1] *= inv; sharedEyeN[2] *= inv;
                        }
                    }
                }
                for (k = 0; k < 3; k++) {
                    const IGFXGL_DL_QUAD_VERT *v = &t->v[k];
                    float eye[3] = { 0.0f, 0.0f, 0.0f };
                    sv[k].sx = sx[k];
                    sv[k].sy = sy[k];
                    sv[k].sz = sz[k];
                    sv[k].invW = invW[k];
                    if ((!isFlat && needEye) || needFog) {
                        if (!isFlat && needEye) {
                            eye[0] = mv[0] * v->x + mv[4] * v->y + mv[ 8] * v->z + mv[12];
                            eye[1] = mv[1] * v->x + mv[5] * v->y + mv[ 9] * v->z + mv[13];
                            eye[2] = xfPos ? preEyeZ[k] : (mv[2] * v->x + mv[6] * v->y + mv[10] * v->z + mv[14]);
                        } else {
                            eye[2] = xfPos ? preEyeZ[k] : (mv[2] * v->x + mv[6] * v->y + mv[10] * v->z + mv[14]);
                        }
                    }
                    if (!isFlat && (!share || !sharedDone)) {
                        float eyeN[3], col[4];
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
                                if (gl_fabsf(l2 - 1.0f) > 1e-4f) {
                                    float inv = gl_fast_rsqrtf(l2);
                                    eyeN[0] *= inv; eyeN[1] *= inv; eyeN[2] *= inv;
                                }
                            }
                        }
                        gl_mat_quad_shade_local(p, baseCol, prodDiff, prodSpec,
                                                matHasSpec, shin, shinInt, eye, eyeN, col);
                        sv[k].color = gl_pack_bgra_f(col[0], col[1], col[2], col[3]);
                        if (share) {
                            litCol = sv[k].color;
                            sharedDone = 1;
                        }
                    } else {
                        sv[k].color = litCol;
                    }
                    if (needFog) {
                        float c = gl_fabsf(eye[2]);
                        float f = 1.0f;
                        if (fogMode == IGFXGL_LINEAR) {
                            f = (fogEnd - c) * invFogSpan;
                        } else if (fogMode == IGFXGL_EXP) {
                            f = gl_expf(-fogDensity * c);
                        } else if (fogMode == IGFXGL_EXP2) {
                            float d = fogDensity * c;
                            f = gl_expf(-(d * d));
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
                {
                    uint32_t idx = out->count;
                    if (idx >= out->cap) { out->overflow = 1; return; }
                    {
                        IGFXGL_PRIM *pr = &out->prims[idx];
                        int32_t triArea = gl_ftoi_round(0.5f * gl_fabsf(area));
                        pr->kind = IGFXGL_PRIM_TRI;
                        pr->minY = mnY; pr->maxY = mxY; pr->size = 1.0f;
                        pr->stateIdx = rs->stIdx;
                        pr->v[0] = sv[0]; pr->v[1] = sv[1]; pr->v[2] = sv[2];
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
    }
}
