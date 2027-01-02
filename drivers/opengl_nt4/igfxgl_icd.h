/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * igfxgl_icd.h - Windows NT 4.0 OpenGL 1.1 Installable Client Driver Interface
 */
#ifndef _IGFXGL_ICD_H_
#define _IGFXGL_ICD_H_

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <GL/gl.h>
#include "igfxgl_rast.h"

#define OPENGL_VERSION_110_ENTRIES 336u

#ifndef GLAPIENTRY
#define GLAPIENTRY APIENTRY
#endif

typedef struct __GLdispatchTableRec {
#define GL_FUNC_X(off, name, ret, proto, stack) ret (GLAPIENTRY * name) proto;
#include "igfxgl_funcs.inc"
#undef GL_FUNC_X
} GLDISPATCHTABLE;

typedef struct _GLCLTPROCTABLE {
    int             cEntries;
    GLDISPATCHTABLE glDispatchTable;
} GLCLTPROCTABLE, *PGLCLTPROCTABLE;

typedef ULONG_PTR DHGLRC;
typedef VOID (APIENTRY *PFN_SETPROCTABLE)(PGLCLTPROCTABLE);

/* Ensure exact 336-slot dispatch table layout matching NT 4.0 opengl32.dll */
_Static_assert(sizeof(GLDISPATCHTABLE) == OPENGL_VERSION_110_ENTRIES * sizeof(void *),
               "GLDISPATCHTABLE must have exactly 336 entries");

/* Texture object store (shared or per-context) */
#define IGFXGL_MAX_TEXTURES 512u
#define IGFXGL_MAX_LISTS    1024u

/* Recorded display list command */
typedef enum _IGFXGL_DL_OP {
    DL_OP_PRIM = 1,
    DL_OP_MATRIX_MODE,
    DL_OP_PUSH_MATRIX,
    DL_OP_POP_MATRIX,
    DL_OP_LOAD_IDENTITY,
    DL_OP_LOAD_MATRIX,
    DL_OP_MULT_MATRIX,
    DL_OP_TRANSLATE,
    DL_OP_ROTATE,
    DL_OP_SCALE,
    DL_OP_BIND_TEXTURE,
    DL_OP_ENABLE,
    DL_OP_DISABLE,
    DL_OP_COLOR4,
    DL_OP_NORMAL3,
    DL_OP_TEXCOORD4,
    DL_OP_MATERIAL_FV,
    DL_OP_LIGHT_FV,
    DL_OP_BLEND_FUNC,
    DL_OP_DEPTH_FUNC,
    DL_OP_DEPTH_MASK,
    DL_OP_CULL_FACE,
    DL_OP_FRONT_FACE,
    DL_OP_SHADE_MODEL,
    DL_OP_POLYGON_MODE,
    DL_OP_CALL_LIST,
    DL_OP_BITMAP,
    DL_OP_MAT_QUADS,
    DL_OP_STATE_TRIS
} IGFXGL_DL_OP;

typedef struct _IGFXGL_DL_CMD {
    uint32_t op;
    uint32_t u0, u1;
    float    f[16];
    IGFXGL_VERT *verts;
    uint32_t vertCount;
    IGFXGL_LINE_VERT *lineVerts;
    uint32_t lineVertCount;
    uint32_t *lineIndices;
    uint32_t *linePairs;
    uint32_t lineIndexCount;
    IGFXGL_DL_MAT_QUAD  *matQuads;
    uint32_t             matQuadCount;
    IGFXGL_DL_MAT_ENTRY *matTable;
    uint32_t             matCount;
    uint32_t            *matTexIds;
    uint32_t             matTexCount;
    uint32_t             matLastTexId;
    uint8_t              matHasTexBind;
    IGFXGL_DL_STATE_TRI *stateTris;
    uint32_t             stateTriCount;
    IGFXGL_DL_TRI_STATE *triStates;
    uint32_t             triStateCount;
    IGFXGL_TRI_POS        *stateTriPos;
    uint32_t               stateTriPosCount;
    IGFXGL_STATE_TRI_IDX  *stateTriIdx;
    IGFXGL_STATE_TRI_IDX8 *stateTriIdx8;
    IGFXGL_TRI_CLUSTER    *stateTriClusters;
    uint32_t               stateTriClusterCount;
    float                 bboxMin[3];
    float                bboxMax[3];
    uint8_t              hasBbox;
    uint8_t *bitmapData;
    uint32_t bitmapRowBytes;
} IGFXGL_DL_CMD;

typedef struct _IGFXGL_DISPLAY_LIST {
    int            inUse;
    IGFXGL_DL_CMD *cmds;
    uint32_t       count;
    uint32_t       cap;
} IGFXGL_DISPLAY_LIST;

typedef struct _IGFXGL_SHARED {
    CRITICAL_SECTION    cs;
    LONG                refCount;
    IGFXGL_TEX_OBJ      textures[IGFXGL_MAX_TEXTURES];
    IGFXGL_DISPLAY_LIST lists[IGFXGL_MAX_LISTS];
} IGFXGL_SHARED;

/* Client vertex array pointer */
typedef struct _IGFXGL_ARRAY_PTR {
    int         enabled;
    int         size;
    GLenum      type;
    GLsizei     stride;
    const void *ptr;
} IGFXGL_ARRAY_PTR;

/* GL context */
typedef struct _IGFXGL_CTX {
    IGFXGL_PIPELINE pipeline;
    IGFXGL_FB       fb;
    IGFXGL_SHARED  *shared;
    HDC             hdc;
    HWND            hwnd;
    HDC             memDC;
    HBITMAP         memBmp;
    HBITMAP         oldBmp;
    void           *colorAlloc;
    void           *depthAlloc;
    int             fbIsDibSection;
    int             pixelFormat;
    int             doubleBuffer;
    int             fbDirty;
    GLenum          lastError;

    /* Current vertex attributes for glBegin/glEnd */
    float           curColor[4];
    float           curNormal[3];
    float           curTex[IGFXGL_MAX_TMU][4];
    uint8_t         vertAttrMask; /* bit0=normal, bit1=tex0, bit2=tex1 */
    int             inBegin;
    uint32_t        beginMode;
    IGFXGL_VERT    *beginVerts;
    uint32_t        beginCount;
    uint32_t        beginCap;

    /* Pixel store & raster pos */
    int             unpackAlignment;
    int             unpackRowLength;
    int             packAlignment;
    float           rasterPos[4];
    float           rasterColor[4];
    int             rasterValid;
    float           pixelZoomX, pixelZoomY;

    /* Lightweight QPC/RDTSC profiling telemetry (opt-in via EnableProfile=1) */
    int             enableProfile;
    int             profWorkers;
    uint64_t        profTscStart;
    LARGE_INTEGER   profQpcStart;
    uint32_t        profFrames, profFlushes, profStates;
    uint32_t        profBegin, profDrawArr, profDrawElem;
    uint32_t        profCallList, profBitmap, profFinish, profFlush, profSwap;
    uint64_t        profPrims, profQpcClear, profQpcRaster, profQpcPresent;
    uint64_t        profQpcTriRaster;
    uint32_t        profTriFlushes;
    uint64_t        profTscSubmit, profTscTriSub, profTscBitmap, profTscFlush;
    uint64_t        profTscDlPrim, profTscDlOther;
    uint64_t        profTscDlTri;
    uint32_t        profMatQuadsFast;
    uint32_t        profMatQuadsFallback;
    uint32_t        profMatQuadsMissMask;
    uint32_t        profStateTrisFast;
    uint32_t        profStateTrisFallback;
    uint32_t        profStateTrisMissMask;
    uint32_t        profAabbCulledCalls;
    uint32_t        profAabbCulledPrims;
    uint32_t        profAabbAllInside;
    uint32_t        profSubpxCulled;
    uint64_t        profTscStatePosXform;
    uint32_t        profStatePosUnique;
    uint32_t        profLineDirectFast;
    uint32_t        profLineDirectSlow;
    uint64_t        profQpcLineRaster;
    uint32_t        profDlCoalesced, profDlBreakOp, profDlBreakCnt;

    /* Display list recording */
    uint32_t        listBase;
    uint32_t        recordingList; /* 0 = not recording */
    int             recordingExecute;
    int             listDepth;

    /* Client vertex arrays */
    IGFXGL_ARRAY_PTR vaVertex;
    IGFXGL_ARRAY_PTR vaNormal;
    IGFXGL_ARRAY_PTR vaColor;
    IGFXGL_ARRAY_PTR vaTex[IGFXGL_MAX_TMU];
    int              cvaLocked;
    int              cvaFirst;
    int              cvaCount;

    /* Attribute stacks */
    IGFXGL_PIPELINE  attribStack[8];
    int              attribTop;

    /* Sticky caller-thread affinity mask for Tier-1 SSE2 */
    DWORD_PTR        savedAffMask;
} IGFXGL_CTX;

/* Multi-threaded worker pool (igfxgl_mt.c) */
void igfxgl_mt_init(void);
void igfxgl_mt_shutdown(void);
int  igfxgl_mt_sse2_pin_ok(void);
void igfxgl_mt_set_os_xmm_guarded(int guarded);
void igfxgl_mt_pin_caller(DWORD_PTR *ioSavedMask);
void igfxgl_mt_unpin_caller(DWORD_PTR *ioSavedMask);
void igfxgl_mt_clear_fb(IGFXGL_PIPELINE *p, IGFXGL_FB *fb, uint32_t mask);
void igfxgl_mt_raster_batch(IGFXGL_PIPELINE *p, IGFXGL_FB *fb);
void igfxgl_mt_flush_deferred_lines(IGFXGL_CTX *ctx);
void igfxgl_mt_park_workers(void);
void igfxgl_mt_submit_lines(IGFXGL_CTX *ctx, const IGFXGL_VERT *verts, uint32_t lineCount);
void igfxgl_mt_submit_indexed_lines(
    IGFXGL_CTX             *ctx,
    const IGFXGL_LINE_VERT *objVerts,
    uint32_t                vertCount,
    const uint32_t         *indices,
    const uint32_t         *linePairs,
    uint32_t                lineCount);
void igfxgl_mt_submit_mat_quads(
    IGFXGL_CTX                *ctx,
    const IGFXGL_DL_MAT_QUAD  *quads,
    uint32_t                   quadCount,
    const IGFXGL_DL_MAT_ENTRY *matTable,
    uint32_t                   matCount,
    const uint32_t            *texTable,
    uint32_t                   texCount,
    uint32_t                   lastTexId,
    int                        hasLastTexBind,
    const float               *bboxMin,
    const float               *bboxMax);
void igfxgl_mt_submit_state_tris(
    IGFXGL_CTX                  *ctx,
    const IGFXGL_DL_STATE_TRI   *tris,
    const IGFXGL_STATE_TRI_IDX  *triIdx,
    const IGFXGL_STATE_TRI_IDX8 *triIdx8,
    uint32_t                     triCount,
    const IGFXGL_DL_MAT_ENTRY  *matTable,
    uint32_t                    matCount,
    const IGFXGL_DL_TRI_STATE  *stateTable,
    uint32_t                    stateCount,
    const IGFXGL_TRI_POS       *uniquePos,
    uint32_t                    uniquePosCount,
    const IGFXGL_TRI_CLUSTER   *clusters,
    uint32_t                    clusterCount,
    const float                *bboxMin,
    const float                *bboxMax);
int  igfxgl_mt_worker_count(void);
uint64_t igfxgl_mt_get_tri_bin_qpc(void);
uint64_t igfxgl_mt_get_tri_pre_qpc(void);
uint64_t igfxgl_mt_get_line_xform_qpc(void);
uint64_t igfxgl_mt_get_line_setup_qpc(void);
uint64_t igfxgl_mt_get_line_bin_qpc(void);

/* Context & state entry points (igfxgl_state.c) */
extern GLCLTPROCTABLE g_glProcTable;
IGFXGL_CTX *igfxgl_get_current_ctx(void);
void        igfxgl_set_current_ctx(IGFXGL_CTX *ctx);
IGFXGL_SHARED *igfxgl_shared_create(void);
void        igfxgl_shared_release(IGFXGL_SHARED *sh);
void        igfxgl_ctx_init(IGFXGL_CTX *ctx, IGFXGL_SHARED *sh);
void        igfxgl_ctx_destroy(IGFXGL_CTX *ctx);
int         igfxgl_ctx_resize_fb(IGFXGL_CTX *ctx, int32_t w, int32_t h);
void        igfxgl_ctx_flush(IGFXGL_CTX *ctx);
void        igfxgl_icd_present(IGFXGL_CTX *ctx);
void        igfxgl_prof_dump(IGFXGL_CTX *ctx);
void        igfxgl_state_init_table(void);
PROC        igfxgl_state_get_proc(LPCSTR name);

#endif /* _IGFXGL_ICD_H_ */
