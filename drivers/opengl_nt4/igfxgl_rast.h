/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * igfxgl_rast.h - Portable OpenGL 1.1+ T&L + Band-Parallel Rasterizer Core
 *
 * Strictly OS-independent (no Win32 headers required) so it compiles cleanly
 * into both igfxglnt4.dll and Linux host unit test tests/host/test_igfxgl_rast.c.
 */
#ifndef _IGFXGL_RAST_H_
#define _IGFXGL_RAST_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* GL constants subset used by rasterizer core (matches GL/gl.h exactly) */
#define IGFXGL_NEVER             0x0200u
#define IGFXGL_LESS              0x0201u
#define IGFXGL_EQUAL             0x0202u
#define IGFXGL_LEQUAL            0x0203u
#define IGFXGL_GREATER           0x0204u
#define IGFXGL_NOTEQUAL          0x0205u
#define IGFXGL_GEQUAL            0x0206u
#define IGFXGL_ALWAYS            0x0207u

#define IGFXGL_POINTS            0x0000u
#define IGFXGL_LINES             0x0001u
#define IGFXGL_LINE_LOOP         0x0002u
#define IGFXGL_LINE_STRIP        0x0003u
#define IGFXGL_TRIANGLES         0x0004u
#define IGFXGL_TRIANGLE_STRIP    0x0005u
#define IGFXGL_TRIANGLE_FAN      0x0006u
#define IGFXGL_QUADS             0x0007u
#define IGFXGL_QUAD_STRIP        0x0008u
#define IGFXGL_POLYGON           0x0009u
#define IGFXGL_LINE_LOOP3        0xFF01u /* internal batched 3-vertex line loops */

#define IGFXGL_ZERO              0u
#define IGFXGL_ONE               1u
#define IGFXGL_SRC_COLOR         0x0300u
#define IGFXGL_ONE_MINUS_SRC_COLOR 0x0301u
#define IGFXGL_SRC_ALPHA         0x0302u
#define IGFXGL_ONE_MINUS_SRC_ALPHA 0x0303u
#define IGFXGL_DST_ALPHA         0x0304u
#define IGFXGL_ONE_MINUS_DST_ALPHA 0x0305u
#define IGFXGL_DST_COLOR         0x0306u
#define IGFXGL_ONE_MINUS_DST_COLOR 0x0307u
#define IGFXGL_SRC_ALPHA_SATURATE  0x0308u

#define IGFXGL_FRONT             0x0404u
#define IGFXGL_BACK              0x0405u
#define IGFXGL_FRONT_AND_BACK    0x0408u

#define IGFXGL_CW                0x0900u
#define IGFXGL_CCW               0x0901u

#define IGFXGL_POINT             0x1B00u
#define IGFXGL_LINE              0x1B01u
#define IGFXGL_FILL              0x1B02u

#define IGFXGL_FLAT              0x1D00u
#define IGFXGL_SMOOTH            0x1D01u

#define IGFXGL_EXP               0x0800u
#define IGFXGL_EXP2              0x0801u
#define IGFXGL_LINEAR            0x2601u
#define IGFXGL_NEAREST           0x2600u
#define IGFXGL_NEAREST_MIPMAP_NEAREST 0x2700u
#define IGFXGL_LINEAR_MIPMAP_NEAREST  0x2701u
#define IGFXGL_NEAREST_MIPMAP_LINEAR  0x2702u
#define IGFXGL_LINEAR_MIPMAP_LINEAR   0x2703u

#define IGFXGL_REPEAT            0x2901u
#define IGFXGL_CLAMP             0x2900u
#define IGFXGL_CLAMP_TO_EDGE     0x812Fu

#define IGFXGL_MODULATE          0x2100u
#define IGFXGL_DECAL             0x2101u
#define IGFXGL_BLEND             0x0BE2u
#define IGFXGL_REPLACE           0x1E01u
#define IGFXGL_ADD               0x0104u

#define IGFXGL_KEEP              0x1E00u
#define IGFXGL_INCR              0x1E02u
#define IGFXGL_DECR              0x1E03u
#define IGFXGL_INVERT            0x150Au

#define IGFXGL_OBJECT_LINEAR     0x2401u
#define IGFXGL_EYE_LINEAR        0x2400u
#define IGFXGL_SPHERE_MAP        0x2402u

#define IGFXGL_MAX_TMU           2u
#define IGFXGL_MAX_LIGHTS        8u
#define IGFXGL_MAX_MIP_LEVELS    12u
#define IGFXGL_MAX_STACK_MV      32u
#define IGFXGL_MAX_STACK_PROJ    8u
#define IGFXGL_MAX_STACK_TEX     8u
#define IGFXGL_BATCH_CAP         4096u
#define IGFXGL_AUTO_FLUSH_PRIMS  65000u
#define IGFXGL_MAX_STRIPS        128u

static __inline uint32_t igfxgl_morton_part1by1(uint32_t n) {
    n &= 0x0000FFFFu;
    n = (n | (n << 8)) & 0x00FF00FFu;
    n = (n | (n << 4)) & 0x0F0F0F0Fu;
    n = (n | (n << 2)) & 0x33333333u;
    n = (n | (n << 1)) & 0x55555555u;
    return n;
}

/* Texture image (RGBA8 stored as packed 0xAABBGGRR or 0xAARRGGBB -> we store 0xAARRGGBB BGRA!) */
typedef struct _IGFXGL_TEX_LEVEL {
    uint32_t *pixels;       /* packed 0xAARRGGBB (little-endian B,G,R,A matching Win32 DIB) */
    uint32_t *wrapPixels;   /* optional (W+1)x(H+1) wrap-padded copy for branchless 64-bit bilerp */
    uint32_t *mortonPixels; /* optional Morton Z-order copy for square pow2 levels */
    uint32_t  wrapStride;   /* W+1 when wrapPixels != NULL */
    uint32_t  width;
    uint32_t  height;
    uint32_t  wMask;
    uint32_t  hMask;
    uint8_t   wShift;
    uint8_t   padT[3];
    int       isPow2;
} IGFXGL_TEX_LEVEL;

typedef struct _IGFXGL_TEX_OBJ {
    uint32_t         id;
    int              inUse;
    uint32_t         target; /* 1D=0x0DE0, 2D=0x0DE1 */
    IGFXGL_TEX_LEVEL levels[IGFXGL_MAX_MIP_LEVELS];
    uint32_t         maxLevel;
    uint32_t         autoMipMax; /* driver-synthesized mip levels 1..autoMipMax when maxLevel==0 */
    uint32_t         minFilter;
    uint32_t         magFilter;
    uint32_t         wrapS;
    uint32_t         wrapT;
    float            borderColor[4];
    uint8_t          isOpaqueAlpha;
    uint8_t          padTexObj[3];
} IGFXGL_TEX_OBJ;

typedef struct _IGFXGL_LIGHT {
    int   enabled;
    float ambient[4];
    float diffuse[4];
    float specular[4];
    float position[4];      /* already transformed into eye space */
    float spotDir[3];       /* already transformed into eye space */
    float spotExponent;
    float spotCutoff;       /* degrees; 180 = disabled */
    float constAtten;
    float linAtten;
    float quadAtten;
    float normDir[3];       /* precomputed normalized direction for directional lights */
    float halfVec[3];       /* precomputed normalized half-vector for infinite viewer */
    float spotCosCut;       /* precomputed cos(spotCutoff * pi/180), -2 if disabled */
    int   hasSpec;          /* non-zero if specular rgb sum > 0 */
    float prodAmb[3];       /* matFront.ambient * light.ambient */
    float prodDiff[3];      /* matFront.diffuse * light.diffuse */
    float prodSpec[3];      /* matFront.specular * light.specular */
    int   isUnitAtten;      /* 1 if const=1, lin=0, quad=0 */
} IGFXGL_LIGHT;

typedef struct _IGFXGL_MATERIAL {
    float ambient[4];
    float diffuse[4];
    float specular[4];
    float emission[4];
    float shininess;
} IGFXGL_MATERIAL;

/* Input vertex from glBegin/glEnd or vertex arrays */
typedef struct _IGFXGL_VERT {
    float pos[4];
    float normal[3];
    float color[4];
    float tex[IGFXGL_MAX_TMU][4];
} IGFXGL_VERT;

/* Transformed clip-space vertex */
typedef struct _IGFXGL_CLIP_VERT {
    float clip[4];
    float color[4];
    float tex[IGFXGL_MAX_TMU][3]; /* s, t, q */
    float fog;
} IGFXGL_CLIP_VERT;

/* Screen-space vertex ready for rasterization */
typedef struct _IGFXGL_SCR_VERT {
    float    sx, sy, sz; /* sz in [0, 0x00FFFFFF] */
    float    invW;
    uint32_t color;      /* packed 0xAARRGGBB (little-endian BGRA) */
    float    s[IGFXGL_MAX_TMU];
    float    t[IGFXGL_MAX_TMU];
    float    fog;        /* 0..1 (1 = un-fogged, 0 = full fog) */
} IGFXGL_SCR_VERT;

/* Immutable snapshot of fragment pipeline state per primitive */
typedef struct _IGFXGL_PRIM_STATE {
    uint32_t flags;
    /* flags bits */
    #define IGFXGL_PF_DEPTH_TEST    (1u << 0)
    #define IGFXGL_PF_DEPTH_WRITE   (1u << 1)
    #define IGFXGL_PF_BLEND         (1u << 2)
    #define IGFXGL_PF_ALPHA_TEST    (1u << 3)
    #define IGFXGL_PF_STENCIL_TEST  (1u << 4)
    #define IGFXGL_PF_FOG           (1u << 5)
    #define IGFXGL_PF_TEX0          (1u << 6)
    #define IGFXGL_PF_TEX1          (1u << 7)
    #define IGFXGL_PF_FLAT          (1u << 8)
    #define IGFXGL_PF_COLOR_MASK_ALL (1u << 9)
    #define IGFXGL_PF_OFFSET_FILL   (1u << 10)
    #define IGFXGL_PF_SCISSOR       (1u << 11)

    uint16_t depthFunc;
    uint16_t alphaFunc;
    uint8_t  alphaRef;
    uint8_t  colorMask; /* R=1, G=2, B=4, A=8 */
    uint16_t blendSrc;
    uint16_t blendDst;
    uint16_t stencilFunc;
    uint8_t  stencilRef;
    uint8_t  stencilMask;
    uint8_t  stencilWriteMask;
    uint8_t  pad0;
    uint16_t stencilFail;
    uint16_t stencilZFail;
    uint16_t stencilZPass;
    uint16_t texEnvMode[IGFXGL_MAX_TMU];
    uint32_t fogColor; /* packed 0x00RRGGBB */
    float    texEnvColor[IGFXGL_MAX_TMU][4];
    float    polyOffsetFactor;
    float    polyOffsetUnits;
    const IGFXGL_TEX_OBJ *tex[IGFXGL_MAX_TMU];
} IGFXGL_PRIM_STATE;

/* Queued screen-space primitive */
#define IGFXGL_PRIM_TRI      0u
#define IGFXGL_PRIM_LINE     1u
#define IGFXGL_PRIM_POINT    2u
#define IGFXGL_PRIM_WIRE_TRI 3u

#define IGFXGL_CLF_FALLBACK (1u << 0)
#define IGFXGL_CLF_ZSAFE    (1u << 1)
#define IGFXGL_CLF_SAME_COL (1u << 2)

typedef struct _IGFXGL_LINE_VERT {
    float    x, y, z;
    uint32_t color; /* pre-packed 0xAARRGGBB */
} IGFXGL_LINE_VERT;

#define IGFXGL_MAX_LINE_STRIPS 36u
#define IGFXGL_MAX_LINE_SLICES 4u

typedef struct _IGFXGL_TRI_POS {
    float x, y, z;
} IGFXGL_TRI_POS;

typedef struct _IGFXGL_XFORM_POS {
    float    sx, sy, sz, invW;
    uint32_t outcode;
    float    eyeZ;
} IGFXGL_XFORM_POS;

typedef struct _IGFXGL_XFORM_BOX {
    int16_t  b[4]; /* unclipped: { pxL, pyL, -pxH, -pyH }; clipped (oc!=0): { -16384, -16384, -16384, -16384 } */
} IGFXGL_XFORM_BOX;

#define IGFXGL_TRI_CLUSTER_SHIFT 5u
#define IGFXGL_TRI_CLUSTER_SIZE  (1u << IGFXGL_TRI_CLUSTER_SHIFT) /* 32 tris/cluster */

typedef struct _IGFXGL_TRI_CLUSTER {
    float bmin[3];
    float bmax[3];
} IGFXGL_TRI_CLUSTER;

#define IGFXGL_XF_CLIPPED   0x80000000u
#define IGFXGL_XF_OOB       0x40000000u
#define IGFXGL_XF_FLAG_MASK 0xC0000000u

typedef struct _IGFXGL_XFORM_V {
    int32_t  x16, y16, z6; /* z6 high 2 bits = IGFXGL_XF_*; if CLIPPED, low 6 bits = outcode */
    uint32_t color;        /* pre-fogged 0xAARRGGBB */
} IGFXGL_XFORM_V;

/* 32-bit direct line-bin entry encoding (4 B/entry, 8x smaller than 32 B pair):
 *   bits 31..30 == 0 (0x00): packed vertex pair  i0 | (i1 << 15)  (i0, i1 <= 32767)
 *   bits 31..30 == 1 (0x40): packed 0-step dot   0x40000000u | i0 | (iCol << 15)
 *   bits 31..30 == 2 (0x80): unpacked fast line  0x80000000u | lineIdx
 *   bits 31..30 == 3 (0xC0): slow/clipped line   0xC0000000u | slowIdx */
#define IGFXGL_LBIN_DOT      0x40000000u
#define IGFXGL_LBIN_UNPACKED 0x80000000u
#define IGFXGL_LBIN_SLOW     0xC0000000u
#define IGFXGL_LBIN_TAG_MASK 0xC0000000u
#define IGFXGL_LBIN_IDX_MASK 0x3FFFFFFFu

typedef struct _IGFXGL_COMPACT_LINE {
    union {
        struct {
            int32_t x16, y16, dx16, dy16, z6, dz6;
        } i;
        struct {
            float x0, y0, z0, x1, y1, z1;
        } f;
    } u;
    uint32_t c0, c1; /* pre-fogged packed 0xAARRGGBB */
    uint16_t steps;  /* 1..8192 when !(flags & IGFXGL_CLF_FALLBACK) */
    uint16_t flags;  /* IGFXGL_CLF_* */
} IGFXGL_COMPACT_LINE;

typedef struct _IGFXGL_LINE_SLICE_BINS {
    uint32_t             *idx[IGFXGL_MAX_LINE_STRIPS];
    uint32_t              count[IGFXGL_MAX_LINE_STRIPS];
    uint32_t              cap[IGFXGL_MAX_LINE_STRIPS];
    IGFXGL_COMPACT_LINE  *slow;
    uint32_t             *slowBounds;
    uint32_t              slowCount;
    uint32_t              slowCap;
} IGFXGL_LINE_SLICE_BINS;

#define IGFXGL_MAX_DEFER_LINE_CMDS  128u
#define IGFXGL_MAX_DEFER_LINE_VERTS 524288u

typedef struct _IGFXGL_DEFER_LINE_CMD {
    uint32_t        vertBase;
    uint8_t         numSlices;
    uint8_t         padCmd[3];
    const uint32_t *dIdx;
    uint32_t        binStart[IGFXGL_MAX_LINE_SLICES][IGFXGL_MAX_LINE_STRIPS];
    uint32_t        binEnd[IGFXGL_MAX_LINE_SLICES][IGFXGL_MAX_LINE_STRIPS];
} IGFXGL_DEFER_LINE_CMD;

typedef struct _IGFXGL_PRIM {
    uint8_t         kind;
    uint8_t         pad[3];
    int16_t         minY;
    int16_t         maxY;
    float           size; /* point size or line width */
    IGFXGL_SCR_VERT v[3];
    uint32_t        stateIdx;
} IGFXGL_PRIM;

/* Framebuffer target owned by GL context (or host test harness) */
typedef struct _IGFXGL_FB {
    uint32_t *color;   /* top-down 32bpp BGRA (0xAARRGGBB) */
    uint32_t *depth;   /* 24-bit integer depth stored in uint32_t [0..0x00FFFFFF] */
    uint8_t  *stencil; /* 8-bit stencil */
    int32_t   width;
    int32_t   height;
    int32_t   clipL, clipT, clipR, clipB; /* active scissor/fb clip [L,R) x [T,B) */
    int       useMmx;
    int       useSse2;
    int       useSse41;
    int       useAvx2;
    uint8_t   ignoreDstAlpha;
    uint8_t   skipProf;
    uint64_t  statZTotal;
    uint64_t  statZReject;
    uint64_t  statGouraudPx;
    uint64_t  statLinearPx;
    uint64_t  statVfogPx;
    uint64_t  statMmxTsc;
    uint64_t  statFbTsc;
    uint64_t  statBinWorkTsc;
    uint64_t  statTriStrips;
    uint64_t  statTriCalls;
    uint64_t  statPreTris;
    uint64_t  statPreIdent;
    uint64_t  statSampZTot;
    uint64_t  statSampZRej;
    uint64_t  statSampLeafTsc;
    uint64_t  statSampStripTsc;
    uint64_t  statVfogProm;
    uint64_t  statVfogVrow;
    uint64_t  statVfogSlow;
    uint64_t  statZeroRgb;
    uint64_t  statZeroRgbRows;
    uint64_t  statMipPx[4];
    uint32_t  statMmxBlendMask;
    uint64_t  statPreUntexFlat;
    uint64_t  statPreUntexGour;
    uint64_t  statPreUntexPx;
    uint64_t  statUntexTsc;
    uint64_t  statTexSse2Cnt;
    uint64_t  statTexMmxCnt;
    uint64_t  statTexMortonCnt;
    uint64_t  statFbUntexCnt;
    uint64_t  statFbTexCnt;
    uint32_t  statSseMissMask;
    uint32_t  stripZTotal[IGFXGL_MAX_STRIPS];
    uint32_t  stripZReject[IGFXGL_MAX_STRIPS];
    uint32_t  stripGouraudPx[IGFXGL_MAX_STRIPS];
    uint32_t  stripLinearPx[IGFXGL_MAX_STRIPS];
    uint32_t  stripVfogPx[IGFXGL_MAX_STRIPS];
    uint32_t  stripMmxBlendMask[IGFXGL_MAX_STRIPS];
    uint64_t  stripMmxTsc[IGFXGL_MAX_STRIPS];
    uint64_t  stripFbTsc[IGFXGL_MAX_STRIPS];
    uint64_t  stripBinWorkTsc[IGFXGL_MAX_STRIPS];
    uint32_t  stripTriStrips[IGFXGL_MAX_STRIPS];
    uint32_t  stripTriCalls[IGFXGL_MAX_STRIPS];
    uint32_t  stripPreTris[IGFXGL_MAX_STRIPS];
    uint32_t  stripPreIdent[IGFXGL_MAX_STRIPS];
    uint32_t  stripSampZTot[IGFXGL_MAX_STRIPS];
    uint32_t  stripSampZRej[IGFXGL_MAX_STRIPS];
    uint64_t  stripSampLeafTsc[IGFXGL_MAX_STRIPS];
    uint64_t  stripSampStripTsc[IGFXGL_MAX_STRIPS];
    uint32_t  stripVfogProm[IGFXGL_MAX_STRIPS];
    uint32_t  stripVfogVrow[IGFXGL_MAX_STRIPS];
    uint32_t  stripVfogSlow[IGFXGL_MAX_STRIPS];
    uint32_t  stripZeroRgb[IGFXGL_MAX_STRIPS];
    uint32_t  stripZeroRgbRows[IGFXGL_MAX_STRIPS];
    uint32_t  stripMipPx[IGFXGL_MAX_STRIPS][4];
    uint32_t  stripPreUntexFlat[IGFXGL_MAX_STRIPS];
    uint32_t  stripPreUntexGour[IGFXGL_MAX_STRIPS];
    uint32_t  stripPreUntexPx[IGFXGL_MAX_STRIPS];
    uint64_t  stripUntexTsc[IGFXGL_MAX_STRIPS];
    uint32_t  stripTexSse2Cnt[IGFXGL_MAX_STRIPS];
    uint32_t  stripTexMmxCnt[IGFXGL_MAX_STRIPS];
    uint32_t  stripTexMortonCnt[IGFXGL_MAX_STRIPS];
    uint32_t  stripFbUntexCnt[IGFXGL_MAX_STRIPS];
    uint32_t  stripFbTexCnt[IGFXGL_MAX_STRIPS];
    uint32_t  stripSseMissMask[IGFXGL_MAX_STRIPS];
} IGFXGL_FB;

typedef struct _IGFXGL_PRE_DIAG {
    uint32_t sample;       /* input: 1 = sample Z-reject & leafFn TSC on this tri, 0 = skip */
    uint32_t vfogProm;     /* incremented when fogMode==2 promotes to ROW */
    uint32_t vfogVrow;     /* incremented when fogMode==2 stays in VROW */
    uint32_t vfogSlow;     /* incremented when a VROW row falls back to mmx_span_flat_vfog */
    uint32_t zeroRgb;      /* incremented when folded RGB mul==0 and add<=128 */
    uint32_t zeroRgbRows;  /* incremented when a VROW row/chunk routes to Z-only */
    uint32_t sampZTot;
    uint32_t sampZRej;
    uint64_t sampLeafTsc;
    uint64_t sampStripTsc;
    uint8_t  usedMmx;
    uint8_t  usedSse2;
    uint8_t  sseMissMask;
    uint8_t  usedMorton;
} IGFXGL_PRE_DIAG;

/* Pre-setup affine MMX triangle descriptor (unshifted 16.16 UV, platform-neutral) */
#define IGFXGL_PREK_TEX0          0u
#define IGFXGL_PREK_FLAT_UNTEX    1u
#define IGFXGL_PREK_GOURAUD_UNTEX 2u

#define IGFXGL_PREF_VALID      (1u << 0)
#define IGFXGL_PREF_TWO_LEFT   (1u << 1)
#define IGFXGL_PREF_MORTON     (1u << 2)
#define IGFXGL_PREF_IDENT_COMB (1u << 3)
#define IGFXGL_PREF_CULLED     (1u << 4)
#define IGFXGL_PREF_Z_NONNEG   (1u << 5)
#define IGFXGL_PREF_ZERO_RGB   (1u << 6)
#define IGFXGL_PREF_OPAQUE_A   (1u << 7)

typedef struct _IGFXGL_PRE_TRI {
    int32_t         lx0, ldx0, rx0, rdx0, ex1, edx1;
    int16_t         triMinX, triMaxX, triMinY, triMaxY;
    int32_t         z6Anchor, dz6Dx, dz6Dy;
    uint32_t        u16Anchor, du16Dx, du16Dy;
    uint32_t        v16Anchor, dv16Dx, dv16Dy;
    int32_t         fg16Anchor, dfg16Dx, dfg16Dy;
    const uint32_t *basePx;
    uint32_t        wMask, hMask, fogCol32;
    uint16_t        combMul[4], combAdd[4];
    uint8_t         wShift, blendMode, fogMode, flags;
    uint8_t         constAlpha, mipBucket, kind, isLess;
} IGFXGL_PRE_TRI;

/* Rasterizer & T&L state attached to a GL context */
typedef struct _IGFXGL_PIPELINE {
    /* Matrices (column-major) */
    uint32_t matrixMode;
    float    mvStack[IGFXGL_MAX_STACK_MV][16];
    int      mvTop;
    float    projStack[IGFXGL_MAX_STACK_PROJ][16];
    int      projTop;
    float    texStack[IGFXGL_MAX_TMU][IGFXGL_MAX_STACK_TEX][16];
    int      texTop[IGFXGL_MAX_TMU];
    float    mvp[16];
    float    normalMat[9];
    int      mvpDirty;
    int      normalDirty;
    int      texIdentity[IGFXGL_MAX_TMU];

    /* Viewport & depth range */
    int32_t  vpX, vpY, vpW, vpH;
    float    depthNear, depthFar;

    /* Scissor */
    int      scissorEnable;
    int32_t  scX, scY, scW, scH;

    /* Clear values */
    float    clearColor[4];
    float    clearDepth;
    uint8_t  clearStencil;

    /* Enable flags */
    int      depthTest, depthMask;
    uint32_t depthFunc;
    int      cullFace;
    uint32_t cullFaceMode, frontFace;
    uint32_t polyModeFront, polyModeBack;
    int      polyOffsetFill;
    float    polyOffsetFactor, polyOffsetUnits;
    uint32_t shadeModel;
    int      blendEnable;
    uint32_t blendSrc, blendDst;
    int      alphaTestEnable;
    uint32_t alphaFunc;
    float    alphaRef;
    int      stencilTestEnable;
    uint32_t stencilFunc, stencilRef, stencilMask, stencilWriteMask;
    uint32_t stencilFail, stencilZFail, stencilZPass;
    uint8_t  colorMask;
    int      fogEnable;
    uint32_t fogMode;
    float    fogDensity, fogStart, fogEnd;
    float    fogColor[4];
    float    pointSize, lineWidth;

    /* Lighting */
    int             lightingEnable;
    int             normalizeEnable;
    int             colorMaterialEnable;
    uint32_t        colorMaterialFace, colorMaterialMode;
    float           lightModelAmbient[4];
    int             lightModelTwoSide;
    int             lightModelLocalViewer;
    IGFXGL_LIGHT    lights[IGFXGL_MAX_LIGHTS];
    uint8_t         activeLightMask;
    int             useDirtyLights;
    int             lightsDirty;
    int             lightGeomDirty;
    int             needEyePos;
    int             needEyeZOnly;
    int             allLightsDirectional;
    int             allLightsUnitNoSpot;
    int             matHasSpec;
    int32_t         matShinInt;
    float           baseColor[4];
    IGFXGL_MATERIAL matFront, matBack;

    /* Precomputed per-submit viewport constants & unlit color cache */
    float           vpScaleX, vpBiasX;
    float           vpScaleY, vpBiasY;
    float           zScale, zBias;
    float           lastUnlitCol[4];
    uint32_t        lastUnlitPacked;
    int             lastUnlitValid;

    /* Texturing */
    uint32_t activeTmu;
    uint32_t clientActiveTmu;
    int      texEnable1D[IGFXGL_MAX_TMU];
    int      texEnable2D[IGFXGL_MAX_TMU];
    uint32_t boundTex[IGFXGL_MAX_TMU];
    uint32_t texEnvMode[IGFXGL_MAX_TMU];
    float    texEnvColor[IGFXGL_MAX_TMU][4];
    int      texGenS[IGFXGL_MAX_TMU], texGenT[IGFXGL_MAX_TMU];
    uint32_t texGenModeS[IGFXGL_MAX_TMU], texGenModeT[IGFXGL_MAX_TMU];
    float    texGenPlaneS[IGFXGL_MAX_TMU][4], texGenPlaneT[IGFXGL_MAX_TMU][4];

    /* Texture resolver callback (implemented by igfxgl_state.c or host test) */
    const IGFXGL_TEX_OBJ *(*resolve_tex)(void *user, uint32_t id);
    void *texUser;

    /* Optional auto-flush callback for cache-friendly large frames */
    void (*flush_cb)(void *user);
    void *flushUser;

    /* Optional parallel compact GL_LINES submission callback */
    void (*submit_lines_mt_cb)(void *user, const IGFXGL_VERT *verts, uint32_t lineCount);

    /* Compact pre-fogged line buffers (reused across frames) */
    IGFXGL_COMPACT_LINE *fastLines;
    uint32_t            *fastLineBounds; /* packed minY | (maxY << 16) */
    uint32_t             fastLineCap;
    uint32_t             fastLineSliceStart[4];
    uint32_t             fastLineSliceCount[4];
    int                  fastLineNumSlices;
    IGFXGL_PRIM_STATE    fastLineState;

    /* Transformed unique line vertices buffer (reused across frames) */
    IGFXGL_XFORM_V        *xformVerts;
    uint32_t               xformVertCap;

    /* Direct-index per-worker per-strip line bins (eliminates 36 B compact-line DRAM round-trip) */
    IGFXGL_LINE_SLICE_BINS lineSliceBins[IGFXGL_MAX_LINE_SLICES];
    int                    lineDirectNumSlices;
    int32_t                lineDirectNumStrips;
    int32_t                lineDirectYStart;
    int32_t                lineDirectStripH;
    const uint32_t        *lineDirectIdx;
    const uint32_t        *lineDirectPairs;

    /* Frame-wide deferred indexed-line tile batch (1 L2-resident pass/frame) */
    IGFXGL_DEFER_LINE_CMD *deferLineCmds;
    uint32_t               deferLineCmdCount;
    uint32_t               deferLineCmdCap;
    uint32_t               deferLineVertUsed;
    uint32_t               deferLineTotalPrims;
    int32_t                deferLineClipL;
    int32_t                deferLineClipT;
    int32_t                deferLineClipR;
    int32_t                deferLineClipB;
    int32_t                deferLineStripH;
    int32_t                deferLineNumStrips;
    IGFXGL_PRIM_STATE      deferLineState;

    /* Transformed unique triangle positions + split 8B screen-bbox SoA for DL_OP_STATE_TRIS */
    IGFXGL_XFORM_POS          *xformPos;
    IGFXGL_XFORM_BOX          *xformBox;
    uint32_t                   xformPosCap;
    const IGFXGL_TRI_CLUSTER  *stateTriClusters;
    uint32_t                   stateTriClusterCount;

    /* Scratch primitive output buffers for parallel DL_OP_MAT_QUADS */
    IGFXGL_PRIM         *quadScratchPrims;
    uint32_t            *quadScratchBounds;
    uint32_t             quadScratchCap;

    /* Optional direct immediate rasterization target (used on 1-core NT 4.0) */
    IGFXGL_FB        *directFb;
    IGFXGL_PRIM_STATE directState;
    int               directStateValid;

    /* Queued primitive batch */
    IGFXGL_PRIM       *prims;
    uint32_t          *primBounds; /* packed minY | (maxY << 16) */
    uint32_t           primCount;
    uint32_t           primCap;
    int16_t            batchMinY;
    int16_t            batchMaxY;
    IGFXGL_PRIM_STATE *states;
    uint32_t           stateCount;
    uint32_t           stateCap;
    int                stateDirty;
    uint32_t           curStateIdx;
    uint16_t           stateHash[128]; /* open-addressed: stateIdx + 1, 0 = empty */
    int                useMmx;
    int                useSse2;
    int                useSse41;
    int                useAvx2;

    /* Compact per-strip binning arrays */
    uint16_t          *binIdx;
    uint32_t           binCap;
    uint32_t           binOffset[IGFXGL_MAX_STRIPS + 1u];
    int32_t            binNumStrips;
    int32_t            binYStart;
    int32_t            binStripH;
    int                binValid;

    /* Pre-setup affine MMX triangles (built in parallel before strip raster) */
    IGFXGL_PRE_TRI    *preTris;
    uint32_t           preTriCap;
    int                preTrisValid;
    uint32_t           lastStatStateIdx;
    int                lastStatValid;
    uint32_t           lastStatIsFast;

    /* Statistics (useful for tests & debugging) */
    uint32_t           statTrisQueued;
    uint32_t           statTrisCulled;
    uint32_t           statTrisDrawn;
    uint32_t           statDirectPrims;
    uint32_t           statDirectStates;
    uint32_t           statKindTri;
    uint32_t           statKindWireTri;
    uint32_t           statKindLine;
    uint32_t           statKindPoint;
    uint32_t           statSubLit;
    uint32_t           statSubTex;
    uint32_t           statSubBlend;
    uint32_t           statSubFog;
    uint32_t           statMaxBatchVerts;
    uint32_t           statModeLine;
    uint32_t           statModeLineStrip;
    uint32_t           statModeLineLoop;
    uint32_t           statModeTri;
    uint32_t           statModeQuad;
    uint32_t           statLineFast;
    uint32_t           statLineSlow;
    uint32_t           statLineSlowFlags;
    uint32_t           statTriFast;
    uint32_t           statTriSlow;
    uint32_t           statTriSlowFlags;
    uint32_t           statTriMissMask;
    uint32_t           statLineFlat;
    uint32_t           statLineSmooth;
    uint32_t           statLineFallback;
    uint32_t           statTriBlendPair;
    uint32_t           statLineVertsTotal;
    uint32_t           statLineVertsUnique;
    uint64_t           statLinePixels;
    uint64_t           statTriAreaSum;
    uint64_t           statTriBlendArea;
    uint32_t           statTriBlendZMode;
    uint32_t           statTriTexInfo;
    uint32_t           statLightFlags;
    uint32_t           statLightPrepCnt;
    uint32_t           statTriBlendMask;
    uint32_t           statTriDepthFuncMask;
    uint32_t           statMaxTexDim;
    uint32_t           statTriSpecMiss;
    uint32_t           statTriFlatCnt;
    uint32_t           statTriConstFogCnt;
    uint32_t           statTriAffineCnt;
    uint32_t           statTriAutoLvlMask;
} IGFXGL_PIPELINE;

/* Shared span descriptor for scalar and MMX textured fast paths */
typedef struct _IGFXGL_TEX_SPAN {
    uint32_t       *cDst;
    uint32_t       *zDst;
    const uint32_t *texPx;
    const uint32_t *wrapPx;
    const uint32_t *mortonPx;
    uint32_t        wrapStride;
    int             len;
    int32_t         z6, dz6;
    int32_t         u16, v16, du16, dv16;
    int32_t         r16, g16, b16, a16;
    int32_t         dr16, dg16, db16, da16;
    int32_t         dbg[2];  /* { db16, dg16 } pre-paired for MMX movq */
    int32_t         dar[2];  /* { dr16, da16 } pre-paired for MMX movq */
    int32_t         fg16, dfg16;
    uint32_t        wMask, hMask;
    uint8_t         wShift;
    uint8_t         linear;
    uint8_t         zMode;   /* 0=!dTest&&!dWrite, 1=dTest&&!dWrite, 2=dTest&&dWrite */
    uint8_t         isLess;  /* 1=LESS, 0=LEQUAL */
    uint8_t         colMode; /* 0=replace, 1=flat modulate, 2=gouraud modulate */
    uint8_t         hasFog;
    uint8_t         cSafe;
    uint8_t         blendMode;
    uint8_t         fogMode; /* 0=none, 1=constFog, 2=varyingFog */
    uint8_t         constAlpha;
    uint8_t         padSpan[2];
    uint16_t        combMul[4]; /* {B,G,R,A} combined flat-modulate + const-fog multiplier (0..256) */
    uint16_t        combAdd[4]; /* {B,G,R,A} combined const-fog addend + 128 rounding */
    uint32_t        fR, fG, fB, fA;
    uint32_t        flatPx;   /* pre-packed 0xAARRGGBB */
    uint32_t        fogRB, fogG;
    uint32_t        fogCol32; /* pre-packed 0x00RRGGBB */
} IGFXGL_TEX_SPAN;

#define IGFXGL_MMX_TRI_MAX_ROWS 32

/* Whole-triangle affine descriptor for pure-integer + MMX rasterizer */
typedef struct _IGFXGL_MMX_TRI {
    uint32_t       *cBase;
    uint32_t       *zBase;
    int32_t         fbStride;
    int32_t         nRows;
    int32_t         xRef;
    int16_t         xL[IGFXGL_MMX_TRI_MAX_ROWS];
    int16_t         xR[IGFXGL_MMX_TRI_MAX_ROWS];
    const uint32_t *texPx;
    const uint32_t *wrapPx;
    const uint32_t *mortonPx;
    uint32_t        wrapStride;
    uint32_t        wMask, hMask;
    uint8_t         wShift;
    uint8_t         linear;
    uint8_t         isLess;    /* 1=LESS, 0=LEQUAL */
    uint8_t         colMode;   /* 0=replace, 1=flat, 2=gouraud */
    uint8_t         fogMode;   /* 0=none, 1=constFog, 2=varyingFog */
    uint8_t         blendMode; /* 0/6=opaque, 1=srcA/1-srcA, 7=1/srcA, 8=add(fA=255), 9=constA */
    uint8_t         constAlpha;
    uint8_t         padT[1];
    int32_t         z6Row, dz6Dx, dz6Dy;
    uint32_t        u16Row, du16Dx, du16Dy;
    uint32_t        v16Row, dv16Dx, dv16Dy;
    int32_t         r16Row, dr16Dx, dr16Dy;
    int32_t         g16Row, dg16Dx, dg16Dy;
    int32_t         b16Row, db16Dx, db16Dy;
    int32_t         a16Row, da16Dx, da16Dy;
    int32_t         fg16Row, dfg16Dx, dfg16Dy;
    uint16_t        combMul[4];
    uint16_t        combAdd[4];
    uint32_t        fogCol32; /* 0x00RRGGBB (alpha 0) */
    uint32_t        outZTotal;
    uint32_t        outZReject;
} IGFXGL_MMX_TRI;

/* Runtime CPUID MMX detector (supported natively on Windows NT 4.0) */
int  igfxgl_detect_mmx(void);

#define IGFXGL_MMX_TRI_BATCH_MAX 8
#define IGFXGL_MMX_SPAN_BATCH_MAX 32

typedef struct _IGFXGL_MMX_SPAN_ITEM {
    uint32_t *cDst;
    uint32_t *zDst;
    int32_t   len;
    int32_t   z6;
    uint32_t  u16;
    uint32_t  v16;
    uint32_t  du16;
    uint32_t  dv16;
    int32_t   fg16;
} IGFXGL_MMX_SPAN_ITEM;

/* Base Pentium MMX span & triangle kernels (igfxgl_mmx.c, only call when fb->useMmx != 0) */
void igfxgl_span_tex_opaque_mmx(const IGFXGL_TEX_SPAN *sp);
void igfxgl_span_tex_blend7_mmx(const IGFXGL_TEX_SPAN *sp);
void igfxgl_span_tex_blend1_mmx(const IGFXGL_TEX_SPAN *sp);
void igfxgl_span_tex_blend_other_mmx(const IGFXGL_TEX_SPAN *sp);
void igfxgl_tri_tex_affine_mmx(IGFXGL_MMX_TRI *tri);
void igfxgl_tri_tex_affine_batch_mmx(IGFXGL_MMX_TRI *tris, int count);
void igfxgl_spans_flat_z2_mmx(
    const IGFXGL_MMX_TRI       *cfg,
    const IGFXGL_MMX_SPAN_ITEM *items,
    int                         count);
void igfxgl_mmx_emms(void);
uint32_t igfxgl_mmx_raster_pre_tri_strip(
    const IGFXGL_PRE_TRI *pt,
    IGFXGL_FB            *fb,
    int32_t               clipL,
    int32_t               clipT,
    int32_t               clipR,
    int32_t               clipB,
    IGFXGL_PRE_DIAG      *diag);

/* Shared row/arg structs for MMX asm and SSE2 4-pixel leaf kernels */
typedef struct _IGFXGL_MMX_ASM_ROW {
    uint32_t *zDst; /* 0x00 */
    uint32_t *zEnd; /* 0x04 */
    int32_t   z6;   /* 0x08 */
    uint32_t  v16;  /* 0x0c (low 32 of movq -> mm2) */
    uint32_t  u16;  /* 0x10 (high 32 of movq -> mm2) */
} IGFXGL_MMX_ASM_ROW;

typedef struct _IGFXGL_MMX_ASM_VROW {
    uint32_t *zDst; /* 0x00 */
    uint32_t *zEnd; /* 0x04 */
    int32_t   z6;   /* 0x08 */
    uint32_t  v16;  /* 0x0c */
    uint32_t  u16;  /* 0x10 */
    uint32_t  padV; /* 0x14 */
    uint64_t  cmul; /* 0x18 */
    uint64_t  cadd; /* 0x20 */
} IGFXGL_MMX_ASM_VROW;

typedef struct _IGFXGL_MMX_ASM_ARGS {
    const uint32_t *texPx;     /* 0x00 */
    int32_t         dz6;       /* 0x04 */
    uint32_t        hMask;     /* 0x08 (low 32 of movq -> mm4) */
    uint32_t        wMask;     /* 0x0c (high 32 of movq -> mm4) */
    uint32_t        dv16;      /* 0x10 (low 32 of movq -> mm3) */
    uint32_t        du16;      /* 0x14 (high 32 of movq -> mm3) */
    uintptr_t       cMinusZ;   /* 0x18: (uintptr_t)cDst - (uintptr_t)zDst */
    uint32_t       *zEnd;      /* 0x1c (i386): updated per row by outer loop */
    int32_t         dz6_2;     /* 0x20 (i386): dz6 * 2 */
    uint32_t        wShift;    /* 0x24 (i386) */
    uint64_t        cmul;      /* 0x28 (i386) */
    uint64_t        cadd;      /* 0x30 (i386) */
    uint64_t        extra;     /* 0x38 (i386): constAlphaW or c255 */
    uint64_t        c255;      /* 0x40 (i386) */
    const uint8_t  *rowCur;    /* 0x48 (i386) */
    const uint8_t  *rowEnd;    /* 0x4c (i386) */
    uint32_t        rowStride; /* 0x50 (i386): 20 or 40 */
    uint32_t        dv16_2;    /* 0x54 (i386): dv16 << 1 */
    uint32_t        du16_2;    /* 0x58 (i386): du16 << 1 */
    uint32_t        padEnd2;   /* 0x5c (i386) */
} IGFXGL_MMX_ASM_ARGS;

#if defined(__i386__)
typedef char _chk_asm_row_sz[sizeof(IGFXGL_MMX_ASM_ROW) == 20 ? 1 : -1];
typedef char _chk_asm_row_0[offsetof(IGFXGL_MMX_ASM_ROW, zDst) == 0x00 ? 1 : -1];
typedef char _chk_asm_row_1[offsetof(IGFXGL_MMX_ASM_ROW, zEnd) == 0x04 ? 1 : -1];
typedef char _chk_asm_row_2[offsetof(IGFXGL_MMX_ASM_ROW, z6)   == 0x08 ? 1 : -1];
typedef char _chk_asm_row_3[offsetof(IGFXGL_MMX_ASM_ROW, v16)  == 0x0c ? 1 : -1];
typedef char _chk_asm_row_4[offsetof(IGFXGL_MMX_ASM_ROW, u16)  == 0x10 ? 1 : -1];
typedef char _chk_asm_vrow_sz[sizeof(IGFXGL_MMX_ASM_VROW) == 40 ? 1 : -1];
typedef char _chk_asm_vrow_0[offsetof(IGFXGL_MMX_ASM_VROW, zDst) == 0x00 ? 1 : -1];
typedef char _chk_asm_vrow_1[offsetof(IGFXGL_MMX_ASM_VROW, zEnd) == 0x04 ? 1 : -1];
typedef char _chk_asm_vrow_2[offsetof(IGFXGL_MMX_ASM_VROW, z6)   == 0x08 ? 1 : -1];
typedef char _chk_asm_vrow_3[offsetof(IGFXGL_MMX_ASM_VROW, v16)  == 0x0c ? 1 : -1];
typedef char _chk_asm_vrow_4[offsetof(IGFXGL_MMX_ASM_VROW, u16)  == 0x10 ? 1 : -1];
typedef char _chk_asm_vrow_5[offsetof(IGFXGL_MMX_ASM_VROW, cmul) == 0x18 ? 1 : -1];
typedef char _chk_asm_vrow_6[offsetof(IGFXGL_MMX_ASM_VROW, cadd) == 0x20 ? 1 : -1];
typedef char _chk_asm_args_sz[sizeof(IGFXGL_MMX_ASM_ARGS) == 96 ? 1 : -1];
typedef char _chk_asm_args_0[offsetof(IGFXGL_MMX_ASM_ARGS, texPx)     == 0x00 ? 1 : -1];
typedef char _chk_asm_args_1[offsetof(IGFXGL_MMX_ASM_ARGS, dz6)       == 0x04 ? 1 : -1];
typedef char _chk_asm_args_2[offsetof(IGFXGL_MMX_ASM_ARGS, hMask)     == 0x08 ? 1 : -1];
typedef char _chk_asm_args_3[offsetof(IGFXGL_MMX_ASM_ARGS, wMask)     == 0x0c ? 1 : -1];
typedef char _chk_asm_args_4[offsetof(IGFXGL_MMX_ASM_ARGS, dv16)      == 0x10 ? 1 : -1];
typedef char _chk_asm_args_5[offsetof(IGFXGL_MMX_ASM_ARGS, du16)      == 0x14 ? 1 : -1];
typedef char _chk_asm_args_6[offsetof(IGFXGL_MMX_ASM_ARGS, cMinusZ)   == 0x18 ? 1 : -1];
typedef char _chk_asm_args_7[offsetof(IGFXGL_MMX_ASM_ARGS, zEnd)      == 0x1c ? 1 : -1];
typedef char _chk_asm_args_8[offsetof(IGFXGL_MMX_ASM_ARGS, dz6_2)     == 0x20 ? 1 : -1];
typedef char _chk_asm_args_9[offsetof(IGFXGL_MMX_ASM_ARGS, wShift)    == 0x24 ? 1 : -1];
typedef char _chk_asm_args_a[offsetof(IGFXGL_MMX_ASM_ARGS, cmul)      == 0x28 ? 1 : -1];
typedef char _chk_asm_args_b[offsetof(IGFXGL_MMX_ASM_ARGS, cadd)      == 0x30 ? 1 : -1];
typedef char _chk_asm_args_c[offsetof(IGFXGL_MMX_ASM_ARGS, extra)     == 0x38 ? 1 : -1];
typedef char _chk_asm_args_d[offsetof(IGFXGL_MMX_ASM_ARGS, c255)      == 0x40 ? 1 : -1];
typedef char _chk_asm_args_e[offsetof(IGFXGL_MMX_ASM_ARGS, rowCur)    == 0x48 ? 1 : -1];
typedef char _chk_asm_args_f[offsetof(IGFXGL_MMX_ASM_ARGS, rowEnd)    == 0x4c ? 1 : -1];
typedef char _chk_asm_args_g[offsetof(IGFXGL_MMX_ASM_ARGS, rowStride) == 0x50 ? 1 : -1];
typedef char _chk_asm_args_h[offsetof(IGFXGL_MMX_ASM_ARGS, dv16_2)    == 0x54 ? 1 : -1];
typedef char _chk_asm_args_i[offsetof(IGFXGL_MMX_ASM_ARGS, du16_2)    == 0x58 ? 1 : -1];
typedef char _chk_asm_args_j[offsetof(IGFXGL_MMX_ASM_ARGS, padEnd2)   == 0x5c ? 1 : -1];
#endif

typedef void (*igfxgl_leaf_fn_t)(IGFXGL_MMX_ASM_ARGS *);

/* Runtime CPUID SSE2/SSE4.1/AVX2 detectors + legacy OS context-guard gates */
int  igfxgl_detect_sse2(void);
void igfxgl_set_nt4_sse2_enabled(int enabled);
void igfxgl_sse2_init_mxcsr(void);
int  igfxgl_detect_sse41(void);
int  igfxgl_cpuid_has_avx2_fma(void);
int  igfxgl_detect_avx2(void);
void igfxgl_set_os_avx2_enabled(int enabled);

/* Shared reciprocal step & 11-bit Morton tables */
extern const float    igfxgl_inv_steps[257];
extern const int32_t  igfxgl_inv_steps31[257];
extern const int32_t  igfxgl_inv16[257];
extern const uint32_t igfxgl_morton10[2048];

/* SSE2 fast kernels (igfxgl_sse2.c, only call inside igfxgl_sse2_enter/leave) */
void igfxgl_clear_u32_sse2(uint32_t *dst, uint32_t val, uint32_t count);
void igfxgl_xform_vec4_sse2(float out[4], const float m[16], const float v[4]);
void igfxgl_span_flat_z_sse2(
    uint32_t *cDst,
    uint32_t *zDst,
    int       count,
    uint32_t  packedColor,
    float     z,
    float     dz,
    uint32_t  depthFunc,
    int       depthTest,
    int       depthWrite);
void igfxgl_xform_line_verts_range_sse2(
    const IGFXGL_PIPELINE   *p,
    const IGFXGL_FB         *fb,
    const IGFXGL_PRIM_STATE *st,
    const IGFXGL_LINE_VERT  *verts,
    uint32_t                 start,
    uint32_t                 count,
    IGFXGL_XFORM_V          *outVerts);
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
    uint32_t                 outStats[3]);
void igfxgl_pre_setup_tris_range_sse2(
    IGFXGL_PIPELINE *p,
    const IGFXGL_FB *fb,
    uint32_t         start,
    uint32_t         count);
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
    uint8_t *outUvShift);
void igfxgl_sse2_leaf_zonly_less(IGFXGL_MMX_ASM_ARGS *a);
void igfxgl_spans_flat_z2_sse2(
    const IGFXGL_MMX_TRI       *cfg,
    const IGFXGL_MMX_SPAN_ITEM *items,
    int                         count);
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
    uint32_t                outStats[3]);
void igfxgl_raster_indexed_lines_bin_sse2(
    const IGFXGL_PIPELINE *p,
    IGFXGL_FB             *fb,
    int32_t                stripIdx,
    int32_t                clipT,
    int32_t                clipB);
void igfxgl_xform_tri_pos_range_sse2(
    const IGFXGL_PIPELINE *p,
    const IGFXGL_FB       *fb,
    const IGFXGL_TRI_POS  *pos,
    uint32_t               start,
    uint32_t               count,
    int                    allInside,
    IGFXGL_XFORM_POS      *outPos,
    IGFXGL_XFORM_BOX      *outBox);
uint32_t igfxgl_sse2_raster_pre_untex_strip(
    const IGFXGL_PRE_TRI *pt,
    IGFXGL_FB            *fb,
    int32_t               clipL,
    int32_t               clipT,
    int32_t               clipR,
    int32_t               clipB);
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
    uint32_t                outStats[3]);
void igfxgl_raster_deferred_lines_bin_sse2(
    const IGFXGL_PIPELINE *p,
    IGFXGL_FB             *fb,
    int32_t                stripIdx,
    int32_t                clipT,
    int32_t                clipB);
void igfxgl_copy_u32_sse2(uint32_t *dst, const uint32_t *src, uint32_t count);

/* SSE4.1 + SSSE3 fast kernels (igfxgl_sse41.c, Radxa X2L J4125 + LattePanda Iota N150) */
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
    uint8_t *outUvShift);
uint32_t igfxgl_sse41_raster_pre_untex_strip(
    const IGFXGL_PRE_TRI *pt,
    IGFXGL_FB            *fb,
    int32_t               clipL,
    int32_t               clipT,
    int32_t               clipR,
    int32_t               clipB);
void igfxgl_xform_tri_pos_range_sse41(
    const IGFXGL_PIPELINE *p,
    const IGFXGL_FB       *fb,
    const IGFXGL_TRI_POS  *pos,
    uint32_t               start,
    uint32_t               count,
    int                    allInside,
    IGFXGL_XFORM_POS      *outPos,
    IGFXGL_XFORM_BOX      *outBox);
void igfxgl_xform_line_verts_range_sse41(
    const IGFXGL_PIPELINE   *p,
    const IGFXGL_FB         *fb,
    const IGFXGL_PRIM_STATE *st,
    const IGFXGL_LINE_VERT  *verts,
    uint32_t                 start,
    uint32_t                 count,
    IGFXGL_XFORM_V          *outVerts);
void igfxgl_raster_indexed_lines_bin_sse41(
    const IGFXGL_PIPELINE *p,
    IGFXGL_FB             *fb,
    int32_t                stripIdx,
    int32_t                clipT,
    int32_t                clipB);
void igfxgl_raster_deferred_lines_bin_sse41(
    const IGFXGL_PIPELINE *p,
    IGFXGL_FB             *fb,
    int32_t                stripIdx,
    int32_t                clipT,
    int32_t                clipB);

/* AVX2 + FMA3 8-wide fast kernels (igfxgl_avx2.c, LattePanda Iota N150) */
void igfxgl_clear_u32_avx2(uint32_t *dst, uint32_t val, uint32_t count);
void igfxgl_copy_u32_avx2(uint32_t *dst, const uint32_t *src, uint32_t count);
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
    uint8_t *outUvShift);
uint32_t igfxgl_avx2_raster_pre_untex_strip(
    const IGFXGL_PRE_TRI *pt,
    IGFXGL_FB            *fb,
    int32_t               clipL,
    int32_t               clipT,
    int32_t               clipR,
    int32_t               clipB);
void igfxgl_xform_tri_pos_range_avx2(
    const IGFXGL_PIPELINE *p,
    const IGFXGL_FB       *fb,
    const IGFXGL_TRI_POS  *pos,
    uint32_t               start,
    uint32_t               count,
    int                    allInside,
    IGFXGL_XFORM_POS      *outPos,
    IGFXGL_XFORM_BOX      *outBox);
void igfxgl_xform_line_verts_range_avx2(
    const IGFXGL_PIPELINE   *p,
    const IGFXGL_FB         *fb,
    const IGFXGL_PRIM_STATE *st,
    const IGFXGL_LINE_VERT  *verts,
    uint32_t                 start,
    uint32_t                 count,
    IGFXGL_XFORM_V          *outVerts);

/* Core pipeline API (igfxgl_rast.c) */
void igfxgl_pipeline_init(IGFXGL_PIPELINE *p);
void igfxgl_pipeline_free(IGFXGL_PIPELINE *p);
void igfxgl_pipeline_update_matrices(IGFXGL_PIPELINE *p);
void igfxgl_pipeline_fill_state(const IGFXGL_PIPELINE *p, IGFXGL_PRIM_STATE *s);
int  igfxgl_pipeline_ensure_fast_lines(IGFXGL_PIPELINE *p, uint32_t cap);
int  igfxgl_pipeline_ensure_xform_verts(IGFXGL_PIPELINE *p, uint32_t cap);
int  igfxgl_pipeline_ensure_xform_pos(IGFXGL_PIPELINE *p, uint32_t vertCount);
int  igfxgl_test_aabb_frustum(const float mvp[16], const float bmin[3], const float bmax[3]);
int  igfxgl_test_aabb_frustum_screen(
    const IGFXGL_PIPELINE *p,
    const IGFXGL_FB       *fb,
    const float            bmin[3],
    const float            bmax[3],
    int                    allowSubpx);
void igfxgl_xform_tri_pos_range(
    const IGFXGL_PIPELINE *p,
    const IGFXGL_FB       *fb,
    const IGFXGL_TRI_POS  *pos,
    uint32_t               start,
    uint32_t               count,
    int                    allInside,
    IGFXGL_XFORM_POS      *outPos,
    IGFXGL_XFORM_BOX      *outBox);
uint32_t igfxgl_scalar_raster_pre_untex_strip(
    const IGFXGL_PRE_TRI *pt,
    IGFXGL_FB            *fb,
    int32_t               clipL,
    int32_t               clipT,
    int32_t               clipR,
    int32_t               clipB);
int  igfxgl_pipeline_ensure_pre_tris(IGFXGL_PIPELINE *p, uint32_t cap);
void igfxgl_pre_setup_tris_range(
    IGFXGL_PIPELINE *p,
    const IGFXGL_FB *fb,
    uint32_t         start,
    uint32_t         count);
void igfxgl_pipeline_prepare_submit(IGFXGL_PIPELINE *p, const IGFXGL_FB *fb);
void igfxgl_pipeline_clear_fb(IGFXGL_PIPELINE *p, IGFXGL_FB *fb, uint32_t mask);
void igfxgl_pipeline_submit_prim(
    IGFXGL_PIPELINE *p,
    const IGFXGL_FB *fb,
    uint32_t         glMode,
    const IGFXGL_VERT *verts,
    uint32_t         count);
void igfxgl_pipeline_reset_batch(IGFXGL_PIPELINE *p);
void igfxgl_xform_line_verts_range(
    const IGFXGL_PIPELINE   *p,
    const IGFXGL_FB         *fb,
    const IGFXGL_PRIM_STATE *st,
    const IGFXGL_LINE_VERT  *verts,
    uint32_t                 start,
    uint32_t                 count,
    IGFXGL_XFORM_V          *outVerts);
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
    uint32_t                *ioFbCnt);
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
    uint32_t                 outStats[3]);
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
    uint32_t                 outStats[3]);
void igfxgl_pipeline_build_line_bins(
    IGFXGL_PIPELINE *p,
    int32_t          yStart,
    int32_t          yEnd,
    int32_t          stripH);
void igfxgl_raster_fast_lines_bin(
    const IGFXGL_PIPELINE *p,
    IGFXGL_FB             *fb,
    int32_t                stripIdx,
    int32_t                clipT,
    int32_t                clipB);
int igfxgl_line_bin_grow(IGFXGL_LINE_SLICE_BINS *bins, int32_t s);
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
    uint32_t               *ioFbCnt);
void igfxgl_bin_indexed_lines_range(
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
    uint32_t                outStats[3]);
void igfxgl_raster_compact_line_one(
    const IGFXGL_COMPACT_LINE *ln,
    const IGFXGL_PRIM_STATE   *st,
    IGFXGL_FB                 *fb,
    int32_t clipL, int32_t clipT, int32_t clipR, int32_t clipB,
    int32_t w, uint32_t dTest, uint32_t dWrite);
void igfxgl_raster_indexed_lines_bin(
    const IGFXGL_PIPELINE *p,
    IGFXGL_FB             *fb,
    int32_t                stripIdx,
    int32_t                clipT,
    int32_t                clipB);
void igfxgl_raster_fast_lines_band(
    const IGFXGL_PIPELINE *p,
    IGFXGL_FB             *fb,
    int32_t                bandY0,
    int32_t                bandY1);
void igfxgl_pipeline_build_bins(
    IGFXGL_PIPELINE *p,
    int32_t          yStart,
    int32_t          yEnd,
    int32_t          stripH);
void igfxgl_raster_batch_bin(
    const IGFXGL_PIPELINE *p,
    IGFXGL_FB             *fb,
    int32_t                stripIdx,
    int32_t                clipT,
    int32_t                clipB);
void igfxgl_raster_batch_band(
    const IGFXGL_PIPELINE *p,
    IGFXGL_FB             *fb,
    int32_t                bandY0,
    int32_t                bandY1);
#define IGFXGL_MATM_AMBIENT   (1u << 0)
#define IGFXGL_MATM_DIFFUSE   (1u << 1)
#define IGFXGL_MATM_SPECULAR  (1u << 2)
#define IGFXGL_MATM_EMISSION  (1u << 3)
#define IGFXGL_MATM_SHININESS (1u << 4)

#define IGFXGL_MAT_QUAD_MAX_TEX 256u

typedef struct _IGFXGL_DL_MAT_ENTRY {
    IGFXGL_MATERIAL mat;
    uint8_t         mask; /* IGFXGL_MATM_* */
    uint8_t         pad[3];
} IGFXGL_DL_MAT_ENTRY;

typedef struct _IGFXGL_DL_QUAD_VERT {
    float    x, y, z;
    float    nx, ny, nz;
    float    s, t;
    uint32_t color; /* packed 0xAARRGGBB for fallback */
} IGFXGL_DL_QUAD_VERT;

typedef struct _IGFXGL_DL_MAT_QUAD {
    IGFXGL_DL_QUAD_VERT v[4];
    uint32_t            matIdx;
    uint32_t            texIdx;
    uint32_t            flags; /* bit 0: all 4 normals identical */
} IGFXGL_DL_MAT_QUAD;

typedef struct _IGFXGL_QUAD_SLICE_OUT {
    IGFXGL_PRIM *prims;
    uint32_t    *bounds;
    uint32_t     cap;
    uint32_t     count;
    uint32_t     culled;
    uint32_t     subpxCulled;
    uint64_t     areaSum;
    uint64_t     blendArea;
    int16_t      minY;
    int16_t      maxY;
    int          overflow;
} IGFXGL_QUAD_SLICE_OUT;

#define IGFXGL_STATE_TRI_MAX_STATES 256u

typedef struct _IGFXGL_DL_TRI_STATE {
    uint32_t texId;  /* 0xFFFFFFFFu = inherit current boundTex[0] */
    uint8_t  blend;  /* 0=inherit, 1=off, 2=on */
    uint8_t  cull;   /* 0=inherit, 1=off, 2=on */
    uint8_t  tex2D;  /* 0=inherit, 1=off, 2=on */
    uint8_t  shade;  /* 0=inherit, 1=FLAT, 2=SMOOTH */
} IGFXGL_DL_TRI_STATE;

typedef struct _IGFXGL_RESOLVED_TRI_STATE {
    uint32_t stIdx;
    uint8_t  isFlat;
    uint8_t  cullFace;
    uint8_t  doTex0;
    uint8_t  isBlend;
} IGFXGL_RESOLVED_TRI_STATE;

typedef struct _IGFXGL_STATE_TRI_IDX {
    uint32_t posIdx[3];
    uint16_t stSlot;
    uint16_t flags;
} IGFXGL_STATE_TRI_IDX;

typedef struct _IGFXGL_STATE_TRI_IDX8 {
    uint16_t posIdx[3];
    uint8_t  stSlot;
    uint8_t  flags;
} IGFXGL_STATE_TRI_IDX8;

typedef struct _IGFXGL_DL_STATE_TRI {
    IGFXGL_DL_QUAD_VERT v[3];
    uint32_t            posIdx[3];
    uint32_t            matIdx;
    uint16_t            stSlot;
    uint16_t            flags; /* bit 0: all 3 normals identical */
} IGFXGL_DL_STATE_TRI;

uint32_t igfxgl_pipeline_ensure_state(IGFXGL_PIPELINE *p);
int      igfxgl_pipeline_ensure_prims(IGFXGL_PIPELINE *p, uint32_t needCount);
int      igfxgl_pipeline_ensure_quad_scratch(IGFXGL_PIPELINE *p, uint32_t cap);
void     igfxgl_pipeline_stat_tri_batch(IGFXGL_PIPELINE *p, uint32_t stIdx, uint32_t triCount);
void     igfxgl_apply_mat_entry(IGFXGL_MATERIAL *dst, const IGFXGL_DL_MAT_ENTRY *e);
void     igfxgl_clip_emit_mat_quad_to_slice(
    const IGFXGL_PIPELINE   *p,
    const IGFXGL_FB         *fb,
    uint32_t                 stIdx,
    const IGFXGL_MATERIAL   *effMat,
    const IGFXGL_DL_MAT_QUAD *q,
    IGFXGL_QUAD_SLICE_OUT   *out);
void     igfxgl_submit_mat_quads_range(
    const IGFXGL_PIPELINE     *p,
    const IGFXGL_FB           *fb,
    const uint32_t            *stIdxMap,
    const IGFXGL_MATERIAL     *baseMat,
    const IGFXGL_DL_MAT_ENTRY *matTable,
    const IGFXGL_DL_MAT_QUAD  *quads,
    uint32_t                   start,
    uint32_t                   count,
    int                        allInside,
    IGFXGL_QUAD_SLICE_OUT     *out);
void     igfxgl_submit_mat_quads_range_sse2(
    const IGFXGL_PIPELINE     *p,
    const IGFXGL_FB           *fb,
    const uint32_t            *stIdxMap,
    const IGFXGL_MATERIAL     *baseMat,
    const IGFXGL_DL_MAT_ENTRY *matTable,
    const IGFXGL_DL_MAT_QUAD  *quads,
    uint32_t                   start,
    uint32_t                   count,
    int                        allInside,
    IGFXGL_QUAD_SLICE_OUT     *out);
void     igfxgl_clip_emit_state_tri_to_slice(
    const IGFXGL_PIPELINE           *p,
    const IGFXGL_FB                 *fb,
    const IGFXGL_RESOLVED_TRI_STATE *rs,
    const IGFXGL_MATERIAL           *effMat,
    const IGFXGL_DL_STATE_TRI       *tri,
    IGFXGL_QUAD_SLICE_OUT           *out);
void     igfxgl_submit_state_tris_range(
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
    IGFXGL_QUAD_SLICE_OUT           *out);
void     igfxgl_submit_state_tris_range_sse2(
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
    IGFXGL_QUAD_SLICE_OUT           *out);

void igfxgl_bin_indexed_lines_append(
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
    uint32_t                outStats[3]);
void igfxgl_raster_deferred_lines_bin(
    const IGFXGL_PIPELINE *p,
    IGFXGL_FB             *fb,
    int32_t                stripIdx,
    int32_t                clipT,
    int32_t                clipB);
int igfxgl_pipeline_ensure_defer_line_cmds(IGFXGL_PIPELINE *p, uint32_t cap);
int igfxgl_pipeline_ensure_bins(IGFXGL_PIPELINE *p, uint32_t cap);
void igfxgl_raster_batch(
    IGFXGL_PIPELINE *p,
    IGFXGL_FB       *fb,
    int              numBands);

#ifdef __cplusplus
}
#endif

#endif /* _IGFXGL_RAST_H_ */
