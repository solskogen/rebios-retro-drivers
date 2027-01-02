/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * igfxgl_mt.c - Lazy 4-Core Win32 Worker Pool for Horizontal Band Rasterization
 *
 * Initialized lazily on first DrvCreateContext (NEVER in DllMain).
 * Runs up to 4 threads concurrently across disjoint horizontal screen bands.
 */
#include "igfxgl_icd.h"
#include "igfxgl_math.h"

#define IGFXGL_MAX_WORKERS 4
#define IGFXGL_STRIP_H     64
#define IGFXGL_TRI_STRIP_H 32

#define IGFXGL_JOB_RASTER_BATCH       0
#define IGFXGL_JOB_XFORM_LINES        1
#define IGFXGL_JOB_RASTER_FAST_LINES  2
#define IGFXGL_JOB_XFORM_LINE_VERTS   3
#define IGFXGL_JOB_SETUP_IDX_LINES    4
#define IGFXGL_JOB_SETUP_TRIS         5
#define IGFXGL_JOB_SUBMIT_MAT_QUADS   6
#define IGFXGL_JOB_SUBMIT_STATE_TRIS  7
#define IGFXGL_JOB_BIN_IDX_LINES      8
#define IGFXGL_JOB_RASTER_IDX_LINES   9
#define IGFXGL_JOB_XFORM_TRI_POS      10
#define IGFXGL_JOB_CLEAR_FB           11
#define IGFXGL_JOB_APPEND_IDX_LINES   14
#define IGFXGL_JOB_RASTER_DEFER_LINES 15

typedef struct _IGFXGL_MT_STATE {
    CRITICAL_SECTION cs;
    int              initialized;
    int              numWorkers; /* total threads including caller (1..4) */
    uint8_t          padHead[64];

    /* Dedicated 64B cache line for strip work-stealing counter */
    volatile LONG    nextStrip;
    uint8_t          padStrip[60];

    /* Dedicated 64B cache line for worker wake generation (read-only during job!) */
    volatile LONG    jobGen;
    volatile LONG    spinAllowed;
    volatile LONG    shutdown;
    int              activeSlices;
    int              jobKind;
    uint8_t          padWake[44];

    /* Dedicated 64B cache line for completion barrier polled by caller */
    volatile LONG    pending;
    volatile LONG    callerWaitingEvent;
    uint8_t          padDone[56];

    /* Dedicated 64B cache line for worker sleep flags */
    volatile LONG    workerSleeping[IGFXGL_MAX_WORKERS];
    uint8_t          padSleep[48];

    HANDLE           threads[IGFXGL_MAX_WORKERS - 1];
    HANDLE           startEvents[IGFXGL_MAX_WORKERS - 1];
    HANDLE           doneEvent;
    DWORD_PTR        cpuMasks[IGFXGL_MAX_WORKERS];
    HANDLE           sse2Mutex;
    int              sse2PinOk;
    int              osXmmGuarded;
    volatile DWORD   pinnedTid;

    IGFXGL_PIPELINE       *pipe;
    IGFXGL_FB             *fb;
    int32_t                yStart;
    int32_t                yEnd;
    int32_t                stripH;
    LONG                   numStrips;

    /* Phase 1 compact line T&L slice parameters */
    const IGFXGL_VERT     *lineVerts;
    uint32_t               sliceLineStart[IGFXGL_MAX_WORKERS];
    uint32_t               sliceLineCount[IGFXGL_MAX_WORKERS];
    uint32_t               sliceOutCount[IGFXGL_MAX_WORKERS];
    int16_t                sliceMinY[IGFXGL_MAX_WORKERS];
    int16_t                sliceMaxY[IGFXGL_MAX_WORKERS];
    uint32_t               sliceStats[IGFXGL_MAX_WORKERS][3];

    /* Phase 1A/1B indexed line slice parameters */
    const IGFXGL_LINE_VERT *idxObjVerts;
    const uint32_t         *idxLineIndices;
    IGFXGL_XFORM_V         *idxOutVerts;
    uint32_t                sliceVertStart[IGFXGL_MAX_WORKERS];
    uint32_t                sliceVertCount[IGFXGL_MAX_WORKERS];

    /* Phase 1 triangle pre-setup slice parameters */
    uint32_t                sliceTriStart[IGFXGL_MAX_WORKERS];
    uint32_t                sliceTriCount[IGFXGL_MAX_WORKERS];

    /* Coalesced DL_OP_MAT_QUADS parallel T&L slice parameters */
    const IGFXGL_DL_MAT_QUAD  *mqQuads;
    const IGFXGL_DL_MAT_ENTRY *mqMatTable;
    IGFXGL_MATERIAL            mqBaseMat;
    const uint32_t            *mqStIdxMap;
    int                        mqAllInside;
    uint32_t                   sliceQuadStart[IGFXGL_MAX_WORKERS];
    uint32_t                   sliceQuadCount[IGFXGL_MAX_WORKERS];
    IGFXGL_QUAD_SLICE_OUT      sliceQuadOut[IGFXGL_MAX_WORKERS];

    /* Coalesced DL_OP_STATE_TRIS parallel T&L slice parameters */
    const IGFXGL_DL_STATE_TRI       *stTris;
    const IGFXGL_STATE_TRI_IDX      *stTriIdx;
    const IGFXGL_STATE_TRI_IDX8     *stTriIdx8;
    const IGFXGL_DL_MAT_ENTRY       *stMatTable;
    IGFXGL_MATERIAL                  stBaseMat;
    const IGFXGL_RESOLVED_TRI_STATE *stResStates;
    const IGFXGL_TRI_POS            *stUniquePos;
    int                              stPosAllInside;
    int                              stAllInside;
    uint32_t                         slicePosStart[IGFXGL_MAX_WORKERS];
    uint32_t                         slicePosCount[IGFXGL_MAX_WORKERS];
    uint32_t                         sliceStTriStart[IGFXGL_MAX_WORKERS];
    uint32_t                         sliceStTriCount[IGFXGL_MAX_WORKERS];

    /* Direct-index line binning slice stats */
    uint32_t                         sliceLineFastCount[IGFXGL_MAX_WORKERS];

    /* Parallel clear parameters */
    int                              clearDoColor;
    int                              clearDoDepth;
    uint32_t                         clearColorVal;
    uint32_t                         clearDepthVal;
    uint32_t                         sliceClearStart[IGFXGL_MAX_WORKERS];
    uint32_t                         sliceClearCount[IGFXGL_MAX_WORKERS];
} IGFXGL_MT_STATE;

static IGFXGL_MT_STATE g_mt;
static int g_mtCsInit = 0;
static uint64_t g_mtTriBinQpc = 0u;
static uint64_t g_mtTriPreQpc = 0u;
static uint64_t g_mtLineXformQpc = 0u;
static uint64_t g_mtLineSetupQpc = 0u;
static uint64_t g_mtLineBinQpc = 0u;

uint64_t igfxgl_mt_get_tri_bin_qpc(void) {
    return g_mtTriBinQpc;
}

uint64_t igfxgl_mt_get_tri_pre_qpc(void) {
    return g_mtTriPreQpc;
}

uint64_t igfxgl_mt_get_line_xform_qpc(void) {
    return g_mtLineXformQpc;
}

uint64_t igfxgl_mt_get_line_setup_qpc(void) {
    return g_mtLineSetupQpc;
}

uint64_t igfxgl_mt_get_line_bin_qpc(void) {
    return g_mtLineBinQpc;
}

static void igfxgl_run_strips(void) {
    for (;;) {
        LONG s = InterlockedIncrement(&g_mt.nextStrip) - 1;
        int32_t y0, y1;
        if (s >= g_mt.numStrips) {
            break;
        }
        y0 = g_mt.yStart + (int32_t)s * g_mt.stripH;
        y1 = y0 + g_mt.stripH;
        if (y1 > g_mt.yEnd) y1 = g_mt.yEnd;
        if (y0 < y1) {
            if (g_mt.jobKind == IGFXGL_JOB_RASTER_DEFER_LINES) {
                if (g_mt.fb && g_mt.fb->useSse41) {
                    igfxgl_raster_deferred_lines_bin_sse41(g_mt.pipe, g_mt.fb, (int32_t)s, y0, y1);
                } else if (g_mt.fb && g_mt.fb->useSse2) {
                    igfxgl_raster_deferred_lines_bin_sse2(g_mt.pipe, g_mt.fb, (int32_t)s, y0, y1);
                } else {
                    igfxgl_raster_deferred_lines_bin(g_mt.pipe, g_mt.fb, (int32_t)s, y0, y1);
                }
            } else if (g_mt.jobKind == IGFXGL_JOB_RASTER_IDX_LINES) {
                if (g_mt.fb && g_mt.fb->useSse41) {
                    igfxgl_raster_indexed_lines_bin_sse41(g_mt.pipe, g_mt.fb, (int32_t)s, y0, y1);
                } else if (g_mt.fb && g_mt.fb->useSse2) {
                    igfxgl_raster_indexed_lines_bin_sse2(g_mt.pipe, g_mt.fb, (int32_t)s, y0, y1);
                } else {
                    igfxgl_raster_indexed_lines_bin(g_mt.pipe, g_mt.fb, (int32_t)s, y0, y1);
                }
            } else if (g_mt.jobKind == IGFXGL_JOB_RASTER_FAST_LINES) {
                if (g_mt.pipe->binValid) {
                    igfxgl_raster_fast_lines_bin(g_mt.pipe, g_mt.fb, (int32_t)s, y0, y1);
                } else {
                    igfxgl_raster_fast_lines_band(g_mt.pipe, g_mt.fb, y0, y1);
                }
            } else {
                if (g_mt.pipe->binValid) {
                    igfxgl_raster_batch_bin(g_mt.pipe, g_mt.fb, (int32_t)s, y0, y1);
                } else {
                    igfxgl_raster_batch_band(g_mt.pipe, g_mt.fb, y0, y1);
                }
            }
        }
    }
}

static void igfxgl_run_xform_slice(int id) {
    uint32_t start = g_mt.sliceLineStart[id];
    uint32_t cnt = g_mt.sliceLineCount[id];
    uint32_t outC = 0u;
    int16_t mnY = 32767, mxY = 0;
    g_mt.sliceStats[id][0] = 0u;
    g_mt.sliceStats[id][1] = 0u;
    g_mt.sliceStats[id][2] = 0u;
    if (cnt > 0u) {
        igfxgl_xform_lines_range(g_mt.pipe, g_mt.fb, &g_mt.pipe->fastLineState,
                                 g_mt.lineVerts, start, cnt,
                                 g_mt.pipe->fastLines + start,
                                 g_mt.pipe->fastLineBounds + start,
                                 &outC, &mnY, &mxY, g_mt.sliceStats[id]);
    }
    g_mt.sliceOutCount[id] = outC;
    g_mt.sliceMinY[id] = mnY;
    g_mt.sliceMaxY[id] = mxY;
}

static void igfxgl_run_xform_line_verts_slice(int id) {
    uint32_t start = g_mt.sliceVertStart[id];
    uint32_t cnt = g_mt.sliceVertCount[id];
    IGFXGL_XFORM_V *outV = g_mt.idxOutVerts ? g_mt.idxOutVerts : g_mt.pipe->xformVerts;
    if (cnt > 0u) {
        if (g_mt.fb && g_mt.fb->useAvx2) {
            igfxgl_xform_line_verts_range_avx2(g_mt.pipe, g_mt.fb, &g_mt.pipe->fastLineState,
                                               g_mt.idxObjVerts, start, cnt, outV);
        } else if (g_mt.fb && g_mt.fb->useSse41) {
            igfxgl_xform_line_verts_range_sse41(g_mt.pipe, g_mt.fb, &g_mt.pipe->fastLineState,
                                                g_mt.idxObjVerts, start, cnt, outV);
        } else if (g_mt.fb && g_mt.fb->useSse2) {
            igfxgl_xform_line_verts_range_sse2(g_mt.pipe, g_mt.fb, &g_mt.pipe->fastLineState,
                                               g_mt.idxObjVerts, start, cnt, outV);
        } else {
            igfxgl_xform_line_verts_range(g_mt.pipe, g_mt.fb, &g_mt.pipe->fastLineState,
                                          g_mt.idxObjVerts, start, cnt, outV);
        }
    }
}

static void igfxgl_run_setup_idx_lines_slice(int id) {
    uint32_t start = g_mt.sliceLineStart[id];
    uint32_t cnt = g_mt.sliceLineCount[id];
    uint32_t outC = 0u;
    int16_t mnY = 32767, mxY = 0;
    g_mt.sliceStats[id][0] = 0u;
    g_mt.sliceStats[id][1] = 0u;
    g_mt.sliceStats[id][2] = 0u;
    if (cnt > 0u) {
        igfxgl_setup_indexed_lines_range(g_mt.pipe, g_mt.fb, &g_mt.pipe->fastLineState,
                                         g_mt.idxObjVerts, g_mt.pipe->xformVerts,
                                         g_mt.idxLineIndices, start, cnt,
                                         g_mt.pipe->fastLines + start,
                                         g_mt.pipe->fastLineBounds + start,
                                         &outC, &mnY, &mxY, g_mt.sliceStats[id]);
    }
    g_mt.sliceOutCount[id] = outC;
    g_mt.sliceMinY[id] = mnY;
    g_mt.sliceMaxY[id] = mxY;
}

static void igfxgl_run_setup_tris_slice(int id) {
    uint32_t start = g_mt.sliceTriStart[id];
    uint32_t cnt = g_mt.sliceTriCount[id];
    if (cnt > 0u) {
        if (g_mt.fb && g_mt.fb->useSse2) {
            igfxgl_pre_setup_tris_range_sse2(g_mt.pipe, g_mt.fb, start, cnt);
        } else {
            igfxgl_pre_setup_tris_range(g_mt.pipe, g_mt.fb, start, cnt);
        }
    }
}

static void igfxgl_run_mat_quads_slice(int id) {
    uint32_t start = g_mt.sliceQuadStart[id];
    uint32_t cnt = g_mt.sliceQuadCount[id];
    if (cnt > 0u) {
        if (g_mt.fb && g_mt.fb->useSse2) {
            igfxgl_submit_mat_quads_range_sse2(g_mt.pipe, g_mt.fb, g_mt.mqStIdxMap,
                                               &g_mt.mqBaseMat, g_mt.mqMatTable,
                                               g_mt.mqQuads, start, cnt, g_mt.mqAllInside,
                                               &g_mt.sliceQuadOut[id]);
        } else {
            igfxgl_submit_mat_quads_range(g_mt.pipe, g_mt.fb, g_mt.mqStIdxMap,
                                          &g_mt.mqBaseMat, g_mt.mqMatTable,
                                          g_mt.mqQuads, start, cnt, g_mt.mqAllInside,
                                          &g_mt.sliceQuadOut[id]);
        }
    }
}

static void mt_copy_bytes(void *dst, const void *src, size_t nBytes) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
#if defined(__x86_64__)
    size_t qwords = nBytes >> 3;
    size_t tail = nBytes & 7u;
    if (qwords != 0u) {
        __asm__ __volatile__("rep movsq"
                             : "+D"(d), "+S"(s), "+c"(qwords)
                             :
                             : "memory");
    }
    while (tail-- != 0u) *d++ = *s++;
#elif defined(__i386__)
    size_t dwords = nBytes >> 2;
    size_t tail = nBytes & 3u;
    if (dwords != 0u) {
        __asm__ __volatile__("rep movsl"
                             : "+D"(d), "+S"(s), "+c"(dwords)
                             :
                             : "memory");
    }
    while (tail-- != 0u) *d++ = *s++;
#else
    size_t i;
    for (i = 0u; i < nBytes; i++) d[i] = s[i];
#endif
}

static void igfxgl_run_state_tris_slice(int id) {
    uint32_t start = g_mt.sliceStTriStart[id];
    uint32_t cnt = g_mt.sliceStTriCount[id];
    if (cnt > 0u) {
        const IGFXGL_XFORM_POS *xp = g_mt.stUniquePos ? g_mt.pipe->xformPos : NULL;
        const IGFXGL_XFORM_BOX *xb = g_mt.stUniquePos ? g_mt.pipe->xformBox : NULL;
        if (g_mt.fb && g_mt.fb->useSse2) {
            igfxgl_submit_state_tris_range_sse2(g_mt.pipe, g_mt.fb, g_mt.stResStates,
                                                &g_mt.stBaseMat, g_mt.stMatTable,
                                                g_mt.stTris, g_mt.stTriIdx, g_mt.stTriIdx8,
                                                xp, xb, start, cnt, g_mt.stAllInside,
                                                &g_mt.sliceQuadOut[id]);
        } else {
            igfxgl_submit_state_tris_range(g_mt.pipe, g_mt.fb, g_mt.stResStates,
                                           &g_mt.stBaseMat, g_mt.stMatTable,
                                           g_mt.stTris, g_mt.stTriIdx, g_mt.stTriIdx8,
                                           xp, xb, start, cnt, g_mt.stAllInside,
                                           &g_mt.sliceQuadOut[id]);
        }
    }
}

static void igfxgl_run_bin_idx_lines_slice(int id) {
    uint32_t start = g_mt.sliceLineStart[id];
    uint32_t cnt = g_mt.sliceLineCount[id];
    uint32_t fastC = 0u;
    g_mt.sliceStats[id][0] = 0u;
    g_mt.sliceStats[id][1] = 0u;
    g_mt.sliceStats[id][2] = 0u;
    if (cnt > 0u) {
        if (g_mt.fb && g_mt.fb->useSse2) {
            igfxgl_bin_indexed_lines_range_sse2(g_mt.pipe, g_mt.fb, &g_mt.pipe->fastLineState,
                                                g_mt.idxObjVerts, g_mt.pipe->xformVerts,
                                                g_mt.idxLineIndices, start, cnt,
                                                g_mt.yStart, g_mt.yEnd, g_mt.stripH, (int32_t)g_mt.numStrips,
                                                &g_mt.pipe->lineSliceBins[id],
                                                &fastC, g_mt.sliceStats[id]);
        } else {
            igfxgl_bin_indexed_lines_range(g_mt.pipe, g_mt.fb, &g_mt.pipe->fastLineState,
                                           g_mt.idxObjVerts, g_mt.pipe->xformVerts,
                                           g_mt.idxLineIndices, start, cnt,
                                           g_mt.yStart, g_mt.yEnd, g_mt.stripH, (int32_t)g_mt.numStrips,
                                           &g_mt.pipe->lineSliceBins[id],
                                           &fastC, g_mt.sliceStats[id]);
        }
    } else {
        int32_t s;
        for (s = 0; s < (int32_t)g_mt.numStrips; s++) {
            g_mt.pipe->lineSliceBins[id].count[s] = 0u;
        }
        g_mt.pipe->lineSliceBins[id].slowCount = 0u;
    }
    g_mt.sliceLineFastCount[id] = fastC;
}

static void igfxgl_run_append_idx_lines_slice(int id) {
    uint32_t start = g_mt.sliceLineStart[id];
    uint32_t cnt = g_mt.sliceLineCount[id];
    uint32_t fastC = 0u;
    IGFXGL_XFORM_V *xfV = g_mt.idxOutVerts ? g_mt.idxOutVerts : g_mt.pipe->xformVerts;
    g_mt.sliceStats[id][0] = 0u;
    g_mt.sliceStats[id][1] = 0u;
    g_mt.sliceStats[id][2] = 0u;
    if (cnt > 0u) {
        if (g_mt.fb && g_mt.fb->useSse2) {
            igfxgl_bin_indexed_lines_append_sse2(g_mt.pipe, g_mt.fb, &g_mt.pipe->fastLineState,
                                                 g_mt.idxObjVerts, xfV,
                                                 g_mt.idxLineIndices, start, cnt,
                                                 g_mt.yStart, g_mt.yEnd, g_mt.stripH, (int32_t)g_mt.numStrips,
                                                 &g_mt.pipe->lineSliceBins[id],
                                                 &fastC, g_mt.sliceStats[id]);
        } else {
            igfxgl_bin_indexed_lines_append(g_mt.pipe, g_mt.fb, &g_mt.pipe->fastLineState,
                                            g_mt.idxObjVerts, xfV,
                                            g_mt.idxLineIndices, start, cnt,
                                            g_mt.yStart, g_mt.yEnd, g_mt.stripH, (int32_t)g_mt.numStrips,
                                            &g_mt.pipe->lineSliceBins[id],
                                            &fastC, g_mt.sliceStats[id]);
        }
    }
    g_mt.sliceLineFastCount[id] = fastC;
}

static void igfxgl_run_xform_tri_pos_slice(int id) {
    uint32_t start = g_mt.slicePosStart[id];
    uint32_t cnt = g_mt.slicePosCount[id];
    if (cnt > 0u) {
        if (g_mt.fb && g_mt.fb->useAvx2) {
            igfxgl_xform_tri_pos_range_avx2(g_mt.pipe, g_mt.fb, g_mt.stUniquePos,
                                            start, cnt, g_mt.stPosAllInside,
                                            g_mt.pipe->xformPos, g_mt.pipe->xformBox);
        } else if (g_mt.fb && g_mt.fb->useSse41) {
            igfxgl_xform_tri_pos_range_sse41(g_mt.pipe, g_mt.fb, g_mt.stUniquePos,
                                             start, cnt, g_mt.stPosAllInside,
                                             g_mt.pipe->xformPos, g_mt.pipe->xformBox);
        } else if (g_mt.fb && g_mt.fb->useSse2) {
            igfxgl_xform_tri_pos_range_sse2(g_mt.pipe, g_mt.fb, g_mt.stUniquePos,
                                            start, cnt, g_mt.stPosAllInside,
                                            g_mt.pipe->xformPos, g_mt.pipe->xformBox);
        } else {
            igfxgl_xform_tri_pos_range(g_mt.pipe, g_mt.fb, g_mt.stUniquePos,
                                       start, cnt, g_mt.stPosAllInside,
                                       g_mt.pipe->xformPos, g_mt.pipe->xformBox);
        }
    }
}

static void igfxgl_run_clear_fb_slice(int id) {
    uint32_t start = g_mt.sliceClearStart[id];
    uint32_t cnt = g_mt.sliceClearCount[id];
    if (cnt == 0u) return;
    if (g_mt.clearDoColor && g_mt.fb->color) {
        uint32_t *dst = g_mt.fb->color + start;
        if (g_mt.pipe->useAvx2 && g_mt.fb->useAvx2) {
            igfxgl_clear_u32_avx2(dst, g_mt.clearColorVal, cnt);
        } else if (g_mt.pipe->useSse2 && g_mt.fb->useSse2) {
            igfxgl_clear_u32_sse2(dst, g_mt.clearColorVal, cnt);
        } else {
            uint32_t k;
            for (k = 0u; k < cnt; k++) dst[k] = g_mt.clearColorVal;
        }
    }
    if (g_mt.clearDoDepth && g_mt.fb->depth) {
        uint32_t *dst = g_mt.fb->depth + start;
        if (g_mt.pipe->useAvx2 && g_mt.fb->useAvx2) {
            igfxgl_clear_u32_avx2(dst, g_mt.clearDepthVal, cnt);
        } else if (g_mt.pipe->useSse2 && g_mt.fb->useSse2) {
            igfxgl_clear_u32_sse2(dst, g_mt.clearDepthVal, cnt);
        } else {
            uint32_t k;
            for (k = 0u; k < cnt; k++) dst[k] = g_mt.clearDepthVal;
        }
    }
}

static void igfxgl_mt_wake_workers(int activeSlices) {
    int n = g_mt.numWorkers;
    int i;
    g_mt.activeSlices = activeSlices;
    __atomic_store_n(&g_mt.spinAllowed, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&g_mt.callerWaitingEvent, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_mt.pending, n - 1, __ATOMIC_RELEASE);
    __atomic_add_fetch(&g_mt.jobGen, 1, __ATOMIC_SEQ_CST);
    for (i = 0; i < n - 1; i++) {
        if (__atomic_load_n(&g_mt.workerSleeping[i + 1], __ATOMIC_SEQ_CST)) {
            SetEvent(g_mt.startEvents[i]);
        }
    }
}

static void igfxgl_mt_wait_workers(void) {
    int spins = 0;
    while (__atomic_load_n(&g_mt.pending, __ATOMIC_ACQUIRE) > 0) {
        if (spins >= 8192) {
            __atomic_store_n(&g_mt.callerWaitingEvent, 1, __ATOMIC_SEQ_CST);
            if (__atomic_load_n(&g_mt.pending, __ATOMIC_SEQ_CST) > 0) {
                WaitForSingleObject(g_mt.doneEvent, INFINITE);
            }
            __atomic_store_n(&g_mt.callerWaitingEvent, 0, __ATOMIC_RELEASE);
        } else {
            __asm__ __volatile__("pause" ::: "memory");
            spins++;
        }
    }
}

void igfxgl_mt_park_workers(void) {
    __atomic_store_n(&g_mt.spinAllowed, 0, __ATOMIC_RELEASE);
}

static DWORD WINAPI igfxgl_worker_proc(LPVOID param) {
    int id = (int)(ULONG_PTR)param; /* 1..numWorkers-1 */
    int mxcsrInit = 0;
    LONG myGen = 0;
    for (;;) {
        LONG curGen;
        int spins = 0;
        while ((curGen = __atomic_load_n(&g_mt.jobGen, __ATOMIC_ACQUIRE)) == myGen) {
            if (__atomic_load_n(&g_mt.shutdown, __ATOMIC_ACQUIRE)) {
                return 0;
            }
            if (!__atomic_load_n(&g_mt.spinAllowed, __ATOMIC_RELAXED) || spins >= 4096) {
                __atomic_store_n(&g_mt.workerSleeping[id], 1, __ATOMIC_SEQ_CST);
                curGen = __atomic_load_n(&g_mt.jobGen, __ATOMIC_SEQ_CST);
                if (curGen != myGen || __atomic_load_n(&g_mt.shutdown, __ATOMIC_SEQ_CST)) {
                    __atomic_store_n(&g_mt.workerSleeping[id], 0, __ATOMIC_RELEASE);
                    break;
                }
                WaitForSingleObject(g_mt.startEvents[id - 1], INFINITE);
                __atomic_store_n(&g_mt.workerSleeping[id], 0, __ATOMIC_RELEASE);
                spins = 0;
            } else {
                __asm__ __volatile__("pause" ::: "memory");
                spins++;
            }
        }
        if (__atomic_load_n(&g_mt.shutdown, __ATOMIC_ACQUIRE)) {
            break;
        }
        myGen = curGen;
        if (g_mt.pipe && g_mt.fb && id < g_mt.activeSlices) {
            if (g_mt.fb->useSse2 && !mxcsrInit) {
                igfxgl_sse2_init_mxcsr();
                mxcsrInit = 1;
            }
            if (g_mt.jobKind == IGFXGL_JOB_XFORM_LINES) {
                igfxgl_run_xform_slice(id);
            } else if (g_mt.jobKind == IGFXGL_JOB_XFORM_LINE_VERTS) {
                igfxgl_run_xform_line_verts_slice(id);
            } else if (g_mt.jobKind == IGFXGL_JOB_SETUP_IDX_LINES) {
                igfxgl_run_setup_idx_lines_slice(id);
            } else if (g_mt.jobKind == IGFXGL_JOB_SETUP_TRIS) {
                igfxgl_run_setup_tris_slice(id);
            } else if (g_mt.jobKind == IGFXGL_JOB_SUBMIT_MAT_QUADS) {
                igfxgl_run_mat_quads_slice(id);
            } else if (g_mt.jobKind == IGFXGL_JOB_SUBMIT_STATE_TRIS) {
                igfxgl_run_state_tris_slice(id);
            } else if (g_mt.jobKind == IGFXGL_JOB_BIN_IDX_LINES) {
                igfxgl_run_bin_idx_lines_slice(id);
            } else if (g_mt.jobKind == IGFXGL_JOB_APPEND_IDX_LINES) {
                igfxgl_run_append_idx_lines_slice(id);
            } else if (g_mt.jobKind == IGFXGL_JOB_XFORM_TRI_POS) {
                igfxgl_run_xform_tri_pos_slice(id);
            } else if (g_mt.jobKind == IGFXGL_JOB_CLEAR_FB) {
                igfxgl_run_clear_fb_slice(id);
            } else {
                igfxgl_run_strips();
            }
        }
        if (__atomic_sub_fetch(&g_mt.pending, 1, __ATOMIC_SEQ_CST) == 0) {
            if (__atomic_load_n(&g_mt.callerWaitingEvent, __ATOMIC_SEQ_CST)) {
                SetEvent(g_mt.doneEvent);
            }
        }
    }
    return 0;
}

void igfxgl_mt_init(void) {
    SYSTEM_INFO si;
    DWORD_PTR procMask = 0, sysMask = 0;
    int n, i, numAff = 0;
#ifdef WINNT4
    int workersPinnedOk = 1;
#endif

    if (!g_mtCsInit) {
        InitializeCriticalSection(&g_mt.cs);
        g_mtCsInit = 1;
    }
    EnterCriticalSection(&g_mt.cs);
    if (g_mt.initialized) {
        LeaveCriticalSection(&g_mt.cs);
        return;
    }

#ifdef WIN98
    (void)si;
    (void)procMask;
    (void)sysMask;
    (void)numAff;
    n = 1;
#else
    GetSystemInfo(&si);
    n = (int)si.dwNumberOfProcessors;
    if (n < 1) n = 1;
    if (n > IGFXGL_MAX_WORKERS) n = IGFXGL_MAX_WORKERS;

    if (GetProcessAffinityMask(GetCurrentProcess(), &procMask, &sysMask)) {
        int b;
        int maxBits = (int)(sizeof(DWORD_PTR) * 8u);
        for (b = 0; b < maxBits && numAff < IGFXGL_MAX_WORKERS; b++) {
            DWORD_PTR bit = ((DWORD_PTR)1u << b);
            if ((procMask & bit) != 0) {
                g_mt.cpuMasks[numAff++] = bit;
            }
        }
    }
    if (numAff >= 1 && n > numAff) {
        n = numAff;
    }
#endif

#if defined(WINNT4) || defined(WIN98)
    g_mt.sse2Mutex = CreateMutexA(NULL, FALSE, "IgfxGlNt4Sse2Lock");
#else
    g_mt.sse2Mutex = NULL;
#endif
    g_mt.shutdown = 0;
    g_mt.jobGen = 0;
    g_mt.spinAllowed = 0;
    g_mt.callerWaitingEvent = 0;
    for (i = 0; i < IGFXGL_MAX_WORKERS; i++) {
        g_mt.workerSleeping[i] = 0;
    }
    g_mt.numWorkers = 1;
    if (n > 1) {
        g_mt.doneEvent = CreateEventA(NULL, FALSE, FALSE, NULL);
        if (g_mt.doneEvent) {
            for (i = 0; i < n - 1; i++) {
                g_mt.startEvents[i] = CreateEventA(NULL, FALSE, FALSE, NULL);
                if (!g_mt.startEvents[i]) {
                    break;
                }
                g_mt.threads[i] = CreateThread(NULL, 65536, igfxgl_worker_proc,
                                               (LPVOID)(ULONG_PTR)(i + 1), 0, NULL);
                if (!g_mt.threads[i]) {
                    CloseHandle(g_mt.startEvents[i]);
                    g_mt.startEvents[i] = NULL;
                    break;
                }
#ifdef WINNT4
                if (i + 1 < numAff) {
                    if (SetThreadAffinityMask(g_mt.threads[i], g_mt.cpuMasks[i + 1]) == 0) {
                        workersPinnedOk = 0;
                    }
                } else {
                    workersPinnedOk = 0;
                }
#endif
                g_mt.numWorkers++;
            }
        }
    }
#if defined(WINNT4)
    g_mt.sse2PinOk = (g_mt.sse2Mutex != NULL && numAff >= g_mt.numWorkers && workersPinnedOk) ? 1 : 0;
#elif defined(WIN98)
    g_mt.sse2PinOk = (g_mt.sse2Mutex != NULL) ? 1 : 0;
#else
    g_mt.sse2PinOk = 1;
#endif
    g_mt.initialized = 1;
    LeaveCriticalSection(&g_mt.cs);
}

void igfxgl_mt_shutdown(void) {
    int i;
    if (!g_mtCsInit) return;
    EnterCriticalSection(&g_mt.cs);
    if (!g_mt.initialized) {
        LeaveCriticalSection(&g_mt.cs);
        return;
    }
    __atomic_store_n(&g_mt.spinAllowed, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_mt.shutdown, 1, __ATOMIC_SEQ_CST);
    for (i = 0; i < g_mt.numWorkers - 1; i++) {
        if (g_mt.startEvents[i]) SetEvent(g_mt.startEvents[i]);
    }
    for (i = 0; i < g_mt.numWorkers - 1; i++) {
        if (g_mt.threads[i]) {
            WaitForSingleObject(g_mt.threads[i], 2000);
            CloseHandle(g_mt.threads[i]);
            g_mt.threads[i] = NULL;
        }
        if (g_mt.startEvents[i]) {
            CloseHandle(g_mt.startEvents[i]);
            g_mt.startEvents[i] = NULL;
        }
    }
    if (g_mt.doneEvent) {
        CloseHandle(g_mt.doneEvent);
        g_mt.doneEvent = NULL;
    }
    if (g_mt.sse2Mutex) {
        CloseHandle(g_mt.sse2Mutex);
        g_mt.sse2Mutex = NULL;
    }
    g_mt.sse2PinOk = 0;
    g_mt.osXmmGuarded = 0;
    g_mt.pinnedTid = 0u;
    g_mt.numWorkers = 1;
    g_mt.initialized = 0;
    LeaveCriticalSection(&g_mt.cs);
    DeleteCriticalSection(&g_mt.cs);
    g_mtCsInit = 0;
}

int igfxgl_mt_sse2_pin_ok(void) {
#if defined(WINNT4) || defined(WIN98)
    if (g_mt.osXmmGuarded) return 1;
    return g_mt.initialized ? g_mt.sse2PinOk : 0;
#else
    return 1;
#endif
}

void igfxgl_mt_set_os_xmm_guarded(int guarded) {
    g_mt.osXmmGuarded = guarded ? 1 : 0;
}

void igfxgl_mt_pin_caller(DWORD_PTR *ioSavedMask) {
#ifdef WINNT4
    DWORD_PTR oldMask;
    if (g_mt.osXmmGuarded) {
        (void)ioSavedMask;
        igfxgl_sse2_init_mxcsr();
        return;
    }
    if (!g_mt.initialized || !g_mt.sse2PinOk || !ioSavedMask || *ioSavedMask != 0) {
        return;
    }
    oldMask = SetThreadAffinityMask(GetCurrentThread(), g_mt.cpuMasks[0]);
    if (oldMask != 0) {
        *ioSavedMask = oldMask;
        g_mt.pinnedTid = GetCurrentThreadId();
        igfxgl_sse2_init_mxcsr();
    }
#else
    (void)ioSavedMask;
    igfxgl_sse2_init_mxcsr();
#endif
}

void igfxgl_mt_unpin_caller(DWORD_PTR *ioSavedMask) {
#ifdef WINNT4
    DWORD_PTR oldMask;
    if (!ioSavedMask || *ioSavedMask == 0) {
        return;
    }
    oldMask = *ioSavedMask;
    *ioSavedMask = 0;
    if (g_mt.pinnedTid == GetCurrentThreadId()) {
        g_mt.pinnedTid = 0u;
    }
    SetThreadAffinityMask(GetCurrentThread(), oldMask);
#else
    (void)ioSavedMask;
#endif
}

static void igfxgl_sse2_enter(
    IGFXGL_PIPELINE *p,
    IGFXGL_FB       *fb,
    DWORD_PTR       *outOldMask,
    int             *outSavedUse)
{
#ifdef WINNT4
    DWORD_PTR oldMask;
    DWORD curTid;
    *outOldMask = 0;
    *outSavedUse = 0;
    if (!p || !fb || !fb->useSse2) {
        return;
    }
    if (g_mt.osXmmGuarded) {
        /* OS-wide XMM context guard (WINSIMD) is active: zero mutex or CPU pinning needed! */
        return;
    }
    if (!g_mt.sse2PinOk || !g_mt.sse2Mutex) {
        p->useSse2 = 0; fb->useSse2 = 0;
        p->useSse41 = 0; fb->useSse41 = 0;
        p->useAvx2 = 0; fb->useAvx2 = 0;
        *outSavedUse = -1;
        return;
    }
    WaitForSingleObject(g_mt.sse2Mutex, INFINITE);
    curTid = GetCurrentThreadId();
    if (g_mt.pinnedTid == curTid) {
        *outOldMask = 0;
        *outSavedUse = 2;
        return;
    }
    oldMask = SetThreadAffinityMask(GetCurrentThread(), g_mt.cpuMasks[0]);
    if (oldMask == 0) {
        ReleaseMutex(g_mt.sse2Mutex);
        p->useSse2 = 0; fb->useSse2 = 0;
        p->useSse41 = 0; fb->useSse41 = 0;
        p->useAvx2 = 0; fb->useAvx2 = 0;
        *outSavedUse = -1;
        return;
    }
    igfxgl_sse2_init_mxcsr();
    *outOldMask = oldMask;
    *outSavedUse = 1;
#elif defined(WIN98)
    *outOldMask = 0;
    *outSavedUse = 0;
    if (!p || !fb || !fb->useSse2) {
        return;
    }
    if (g_mt.osXmmGuarded) {
        return;
    }
    if (!g_mt.sse2PinOk || !g_mt.sse2Mutex) {
        p->useSse2 = 0; fb->useSse2 = 0;
        p->useSse41 = 0; fb->useSse41 = 0;
        p->useAvx2 = 0; fb->useAvx2 = 0;
        *outSavedUse = -1;
        return;
    }
    WaitForSingleObject(g_mt.sse2Mutex, INFINITE);
    igfxgl_sse2_init_mxcsr();
    *outSavedUse = 2;
#else
    (void)p;
    (void)fb;
    *outOldMask = 0;
    *outSavedUse = 0;
#endif
}

static void igfxgl_sse2_leave(
    IGFXGL_PIPELINE *p,
    IGFXGL_FB       *fb,
    DWORD_PTR        oldMask,
    int              savedUse)
{
#ifdef WINNT4
    if (savedUse == 2) {
        ReleaseMutex(g_mt.sse2Mutex);
    } else if (savedUse == 1) {
        if (oldMask != 0) {
            SetThreadAffinityMask(GetCurrentThread(), oldMask);
        }
        ReleaseMutex(g_mt.sse2Mutex);
    } else if (savedUse == -1 && p && fb) {
        p->useSse2 = 1; fb->useSse2 = 1;
        p->useSse41 = igfxgl_detect_sse41(); fb->useSse41 = p->useSse41;
        p->useAvx2 = igfxgl_detect_avx2(); fb->useAvx2 = p->useAvx2;
    }
#elif defined(WIN98)
    (void)oldMask;
    if (savedUse == 2) {
        ReleaseMutex(g_mt.sse2Mutex);
    } else if (savedUse == -1 && p && fb) {
        p->useSse2 = 1; fb->useSse2 = 1;
        p->useSse41 = igfxgl_detect_sse41(); fb->useSse41 = p->useSse41;
        p->useAvx2 = igfxgl_detect_avx2(); fb->useAvx2 = p->useAvx2;
    }
#else
    (void)p;
    (void)fb;
    (void)oldMask;
    (void)savedUse;
#endif
}

static uint32_t mt_pack_clear_col(const float c[4]) {
    uint32_t r = (uint32_t)gl_clampi(gl_ftoi_round(gl_clampf(c[0], 0.0f, 1.0f) * 255.0f), 0, 255);
    uint32_t g = (uint32_t)gl_clampi(gl_ftoi_round(gl_clampf(c[1], 0.0f, 1.0f) * 255.0f), 0, 255);
    uint32_t b = (uint32_t)gl_clampi(gl_ftoi_round(gl_clampf(c[2], 0.0f, 1.0f) * 255.0f), 0, 255);
    uint32_t a = (uint32_t)gl_clampi(gl_ftoi_round(gl_clampf(c[3], 0.0f, 1.0f) * 255.0f), 0, 255);
    return (a << 24) | (r << 16) | (g << 8) | b;
}

void igfxgl_mt_clear_fb(IGFXGL_PIPELINE *p, IGFXGL_FB *fb, uint32_t mask) {
    DWORD_PTR oldMask = 0;
    int savedUse = 0;
    int doCol = ((mask & 0x00004000u) != 0u) && fb && fb->color && ((p->colorMask & 0x0Fu) == 0x0Fu);
    int doDepth = ((mask & 0x00000100u) != 0u) && fb && fb->depth && p->depthMask;
    int doColPartial = ((mask & 0x00004000u) != 0u) && fb && fb->color && p->colorMask != 0u && !doCol;
    if (g_mt.initialized && g_mt.numWorkers > 1 && p && fb && !p->scissorEnable &&
        !doColPartial && (doCol || doDepth) &&
        fb->width > 0 && fb->height > 0 &&
        ((uint64_t)fb->width * (uint64_t)fb->height) >= 262144u) {
        uint32_t totalPx = (uint32_t)fb->width * (uint32_t)fb->height;
        uint32_t colVal = doCol ? mt_pack_clear_col(p->clearColor) : 0u;
        uint32_t depthVal = doDepth
                            ? (uint32_t)gl_clampi(gl_ftoi_round(gl_clampf(p->clearDepth, 0.0f, 1.0f) * 16777215.0f),
                                                  0, 0x00FFFFFF)
                            : 0u;
        int n = g_mt.numWorkers, i;
        uint32_t base = totalPx / (uint32_t)n;
        uint32_t rem = totalPx % (uint32_t)n;
        uint32_t cur = 0u;
        igfxgl_sse2_enter(p, fb, &oldMask, &savedUse);
        EnterCriticalSection(&g_mt.cs);
        for (i = 0; i < n; i++) {
            uint32_t cnt = base + (((uint32_t)i < rem) ? 1u : 0u);
            g_mt.sliceClearStart[i] = cur;
            g_mt.sliceClearCount[i] = cnt;
            cur += cnt;
        }
        g_mt.jobKind = IGFXGL_JOB_CLEAR_FB;
        g_mt.pipe = p;
        g_mt.fb = fb;
        g_mt.clearDoColor = doCol;
        g_mt.clearDoDepth = doDepth;
        g_mt.clearColorVal = colVal;
        g_mt.clearDepthVal = depthVal;
        igfxgl_mt_wake_workers(n);
        igfxgl_run_clear_fb_slice(0);
        igfxgl_mt_wait_workers();
        g_mt.pipe = NULL;
        g_mt.fb = NULL;
        LeaveCriticalSection(&g_mt.cs);
        if (mask & 0x00000400u) {
            igfxgl_pipeline_clear_fb(p, fb, 0x00000400u);
        }
        igfxgl_sse2_leave(p, fb, oldMask, savedUse);
        return;
    }
    igfxgl_sse2_enter(p, fb, &oldMask, &savedUse);
    igfxgl_pipeline_clear_fb(p, fb, mask);
    igfxgl_sse2_leave(p, fb, oldMask, savedUse);
}

int igfxgl_mt_worker_count(void) {
    return g_mt.initialized ? g_mt.numWorkers : 1;
}

void igfxgl_mt_raster_batch(IGFXGL_PIPELINE *p, IGFXGL_FB *fb) {
    int32_t yStart, yEnd, stripH;
    LONG numStrips;
    DWORD_PTR oldSse2Mask = 0;
    int savedSse2Use = 0;
    if (!p || !fb || p->primCount == 0u) {
        return;
    }
    yStart = fb->clipT;
    yEnd = fb->clipB;
    if (p->batchMinY > yStart) yStart = p->batchMinY;
    if (p->batchMaxY < yEnd) yEnd = p->batchMaxY;
    if (yStart >= yEnd) {
        return;
    }
    igfxgl_sse2_enter(p, fb, &oldSse2Mask, &savedSse2Use);
    stripH = IGFXGL_TRI_STRIP_H;
    numStrips = (yEnd - yStart + stripH - 1) / stripH;
    if (numStrips > (LONG)IGFXGL_MAX_STRIPS) {
        stripH = (yEnd - yStart + (int32_t)IGFXGL_MAX_STRIPS - 1) / (int32_t)IGFXGL_MAX_STRIPS;
        numStrips = (yEnd - yStart + stripH - 1) / stripH;
    }
    p->preTrisValid = 0;

    if (fb->useMmx && p->primCount >= 64u && numStrips > 1 &&
        igfxgl_pipeline_ensure_pre_tris(p, p->primCount)) {
        const int doProf = !fb->skipProf;
        LARGE_INTEGER pt0, pt1;
        pt0.QuadPart = 0; pt1.QuadPart = 0;
        if (doProf) QueryPerformanceCounter(&pt0);
        if (g_mt.initialized && g_mt.numWorkers > 1) {
            EnterCriticalSection(&g_mt.cs);
            {
                int n = g_mt.numWorkers;
                int i;
                uint32_t per = (p->primCount + (uint32_t)n - 1u) / (uint32_t)n;
                g_mt.jobKind = IGFXGL_JOB_SETUP_TRIS;
                g_mt.pipe = p;
                g_mt.fb = fb;
                for (i = 0; i < n; i++) {
                    uint32_t s0 = (uint32_t)i * per;
                    uint32_t cnt = (s0 < p->primCount) ? (p->primCount - s0) : 0u;
                    if (cnt > per) cnt = per;
                    g_mt.sliceTriStart[i] = s0;
                    g_mt.sliceTriCount[i] = cnt;
                }
                igfxgl_mt_wake_workers(n);
                igfxgl_run_setup_tris_slice(0);
                igfxgl_mt_wait_workers();
                g_mt.pipe = NULL;
                g_mt.fb = NULL;
            }
            LeaveCriticalSection(&g_mt.cs);
        } else {
            if (fb->useSse2) {
                igfxgl_pre_setup_tris_range_sse2(p, fb, 0u, p->primCount);
            } else {
                igfxgl_pre_setup_tris_range(p, fb, 0u, p->primCount);
            }
        }
        if (doProf) {
            QueryPerformanceCounter(&pt1);
            g_mtTriPreQpc += (uint64_t)(pt1.QuadPart - pt0.QuadPart);
        }
        p->preTrisValid = 1;
    }

    if (p->primCount >= 64u && numStrips > 1) {
        const int doProf = !fb->skipProf;
        LARGE_INTEGER bt0, bt1;
        bt0.QuadPart = 0; bt1.QuadPart = 0;
        if (doProf) QueryPerformanceCounter(&bt0);
        igfxgl_pipeline_build_bins(p, yStart, yEnd, stripH);
        if (doProf) {
            QueryPerformanceCounter(&bt1);
            g_mtTriBinQpc += (uint64_t)(bt1.QuadPart - bt0.QuadPart);
        }
        if (p->binValid) {
            stripH = p->binStripH;
            numStrips = p->binNumStrips;
        }
    }

    if (!g_mt.initialized || g_mt.numWorkers <= 1 || p->primCount < 64u || numStrips <= 1) {
        if (p->binValid && numStrips > 1) {
            int32_t s;
            for (s = 0; s < numStrips; s++) {
                int32_t y0 = yStart + s * stripH;
                int32_t y1 = y0 + stripH;
                if (y1 > yEnd) y1 = yEnd;
                if (y0 < y1) {
                    igfxgl_raster_batch_bin(p, fb, s, y0, y1);
                }
            }
        } else {
            igfxgl_raster_batch_band(p, fb, yStart, yEnd);
        }
        {
            int32_t s;
            for (s = 0; s < numStrips && s < (int32_t)IGFXGL_MAX_STRIPS; s++) {
                fb->statZTotal += (uint64_t)fb->stripZTotal[s];
                fb->statZReject += (uint64_t)fb->stripZReject[s];
                fb->statGouraudPx += (uint64_t)fb->stripGouraudPx[s];
                fb->statLinearPx += (uint64_t)fb->stripLinearPx[s];
                fb->statVfogPx += (uint64_t)fb->stripVfogPx[s];
                fb->statMmxBlendMask |= fb->stripMmxBlendMask[s];
                fb->statMmxTsc += fb->stripMmxTsc[s];
                fb->statFbTsc += fb->stripFbTsc[s];
                fb->statBinWorkTsc += fb->stripBinWorkTsc[s];
                fb->statTriStrips += (uint64_t)fb->stripTriStrips[s];
                fb->statTriCalls += (uint64_t)fb->stripTriCalls[s];
                fb->statPreTris += (uint64_t)fb->stripPreTris[s];
                fb->statPreIdent += (uint64_t)fb->stripPreIdent[s];
                fb->statSampZTot += (uint64_t)fb->stripSampZTot[s];
                fb->statSampZRej += (uint64_t)fb->stripSampZRej[s];
                fb->statSampLeafTsc += fb->stripSampLeafTsc[s];
                fb->statSampStripTsc += fb->stripSampStripTsc[s];
                fb->statVfogProm += (uint64_t)fb->stripVfogProm[s];
                fb->statVfogVrow += (uint64_t)fb->stripVfogVrow[s];
                fb->statVfogSlow += (uint64_t)fb->stripVfogSlow[s];
                fb->statZeroRgb += (uint64_t)fb->stripZeroRgb[s];
                fb->statZeroRgbRows += (uint64_t)fb->stripZeroRgbRows[s];
                fb->statMipPx[0] += (uint64_t)fb->stripMipPx[s][0];
                fb->statMipPx[1] += (uint64_t)fb->stripMipPx[s][1];
                fb->statMipPx[2] += (uint64_t)fb->stripMipPx[s][2];
                fb->statMipPx[3] += (uint64_t)fb->stripMipPx[s][3];
                fb->statPreUntexFlat += (uint64_t)fb->stripPreUntexFlat[s];
                fb->statPreUntexGour += (uint64_t)fb->stripPreUntexGour[s];
                fb->statPreUntexPx += (uint64_t)fb->stripPreUntexPx[s];
                fb->statUntexTsc += fb->stripUntexTsc[s];
                fb->statTexSse2Cnt += (uint64_t)fb->stripTexSse2Cnt[s];
                fb->statTexMmxCnt += (uint64_t)fb->stripTexMmxCnt[s];
                fb->statTexMortonCnt += (uint64_t)fb->stripTexMortonCnt[s];
                fb->statFbUntexCnt += (uint64_t)fb->stripFbUntexCnt[s];
                fb->statFbTexCnt += (uint64_t)fb->stripFbTexCnt[s];
                fb->statSseMissMask |= fb->stripSseMissMask[s];
                fb->stripZTotal[s] = 0u;
                fb->stripZReject[s] = 0u;
                fb->stripGouraudPx[s] = 0u;
                fb->stripLinearPx[s] = 0u;
                fb->stripVfogPx[s] = 0u;
                fb->stripMmxBlendMask[s] = 0u;
                fb->stripMmxTsc[s] = 0u;
                fb->stripFbTsc[s] = 0u;
                fb->stripBinWorkTsc[s] = 0u;
                fb->stripTriStrips[s] = 0u;
                fb->stripTriCalls[s] = 0u;
                fb->stripPreTris[s] = 0u;
                fb->stripPreIdent[s] = 0u;
                fb->stripSampZTot[s] = 0u;
                fb->stripSampZRej[s] = 0u;
                fb->stripSampLeafTsc[s] = 0u;
                fb->stripSampStripTsc[s] = 0u;
                fb->stripVfogProm[s] = 0u;
                fb->stripVfogVrow[s] = 0u;
                fb->stripVfogSlow[s] = 0u;
                fb->stripZeroRgb[s] = 0u;
                fb->stripZeroRgbRows[s] = 0u;
                fb->stripMipPx[s][0] = 0u;
                fb->stripMipPx[s][1] = 0u;
                fb->stripMipPx[s][2] = 0u;
                fb->stripMipPx[s][3] = 0u;
                fb->stripPreUntexFlat[s] = 0u;
                fb->stripPreUntexGour[s] = 0u;
                fb->stripPreUntexPx[s] = 0u;
                fb->stripUntexTsc[s] = 0u;
                fb->stripTexSse2Cnt[s] = 0u;
                fb->stripTexMmxCnt[s] = 0u;
                fb->stripTexMortonCnt[s] = 0u;
                fb->stripFbUntexCnt[s] = 0u;
                fb->stripFbTexCnt[s] = 0u;
                fb->stripSseMissMask[s] = 0u;
            }
        }
        p->statTrisDrawn += p->primCount;
        igfxgl_sse2_leave(p, fb, oldSse2Mask, savedSse2Use);
        return;
    }

    EnterCriticalSection(&g_mt.cs);
    {
        int n = g_mt.numWorkers;

        g_mt.jobKind = IGFXGL_JOB_RASTER_BATCH;
        g_mt.pipe = p;
        g_mt.fb = fb;
        g_mt.yStart = yStart;
        g_mt.yEnd = yEnd;
        g_mt.stripH = stripH;
        g_mt.numStrips = numStrips;
        g_mt.nextStrip = 0;
        igfxgl_mt_wake_workers(n);

        /* Calling thread steals strips concurrently with workers */
        igfxgl_run_strips();

        igfxgl_mt_wait_workers();
        g_mt.pipe = NULL;
        g_mt.fb = NULL;
    }
    LeaveCriticalSection(&g_mt.cs);
    {
        int32_t s;
        for (s = 0; s < numStrips && s < (int32_t)IGFXGL_MAX_STRIPS; s++) {
            fb->statZTotal += (uint64_t)fb->stripZTotal[s];
            fb->statZReject += (uint64_t)fb->stripZReject[s];
            fb->statGouraudPx += (uint64_t)fb->stripGouraudPx[s];
            fb->statLinearPx += (uint64_t)fb->stripLinearPx[s];
            fb->statVfogPx += (uint64_t)fb->stripVfogPx[s];
            fb->statMmxBlendMask |= fb->stripMmxBlendMask[s];
            fb->statMmxTsc += fb->stripMmxTsc[s];
            fb->statFbTsc += fb->stripFbTsc[s];
            fb->statBinWorkTsc += fb->stripBinWorkTsc[s];
            fb->statTriStrips += (uint64_t)fb->stripTriStrips[s];
            fb->statTriCalls += (uint64_t)fb->stripTriCalls[s];
            fb->statPreTris += (uint64_t)fb->stripPreTris[s];
            fb->statPreIdent += (uint64_t)fb->stripPreIdent[s];
            fb->statSampZTot += (uint64_t)fb->stripSampZTot[s];
            fb->statSampZRej += (uint64_t)fb->stripSampZRej[s];
            fb->statSampLeafTsc += fb->stripSampLeafTsc[s];
            fb->statSampStripTsc += fb->stripSampStripTsc[s];
            fb->statVfogProm += (uint64_t)fb->stripVfogProm[s];
            fb->statVfogVrow += (uint64_t)fb->stripVfogVrow[s];
            fb->statVfogSlow += (uint64_t)fb->stripVfogSlow[s];
            fb->statZeroRgb += (uint64_t)fb->stripZeroRgb[s];
            fb->statZeroRgbRows += (uint64_t)fb->stripZeroRgbRows[s];
            fb->statMipPx[0] += (uint64_t)fb->stripMipPx[s][0];
            fb->statMipPx[1] += (uint64_t)fb->stripMipPx[s][1];
            fb->statMipPx[2] += (uint64_t)fb->stripMipPx[s][2];
            fb->statMipPx[3] += (uint64_t)fb->stripMipPx[s][3];
            fb->statPreUntexFlat += (uint64_t)fb->stripPreUntexFlat[s];
            fb->statPreUntexGour += (uint64_t)fb->stripPreUntexGour[s];
            fb->statPreUntexPx += (uint64_t)fb->stripPreUntexPx[s];
            fb->statUntexTsc += fb->stripUntexTsc[s];
            fb->statTexSse2Cnt += (uint64_t)fb->stripTexSse2Cnt[s];
            fb->statTexMmxCnt += (uint64_t)fb->stripTexMmxCnt[s];
            fb->statTexMortonCnt += (uint64_t)fb->stripTexMortonCnt[s];
            fb->statFbUntexCnt += (uint64_t)fb->stripFbUntexCnt[s];
            fb->statFbTexCnt += (uint64_t)fb->stripFbTexCnt[s];
            fb->statSseMissMask |= fb->stripSseMissMask[s];
            fb->stripZTotal[s] = 0u;
            fb->stripZReject[s] = 0u;
            fb->stripGouraudPx[s] = 0u;
            fb->stripLinearPx[s] = 0u;
            fb->stripVfogPx[s] = 0u;
            fb->stripMmxBlendMask[s] = 0u;
            fb->stripMmxTsc[s] = 0u;
            fb->stripFbTsc[s] = 0u;
            fb->stripBinWorkTsc[s] = 0u;
            fb->stripTriStrips[s] = 0u;
            fb->stripTriCalls[s] = 0u;
            fb->stripPreTris[s] = 0u;
            fb->stripPreIdent[s] = 0u;
            fb->stripSampZTot[s] = 0u;
            fb->stripSampZRej[s] = 0u;
            fb->stripSampLeafTsc[s] = 0u;
            fb->stripSampStripTsc[s] = 0u;
            fb->stripVfogProm[s] = 0u;
            fb->stripVfogVrow[s] = 0u;
            fb->stripVfogSlow[s] = 0u;
            fb->stripZeroRgb[s] = 0u;
            fb->stripZeroRgbRows[s] = 0u;
            fb->stripMipPx[s][0] = 0u;
            fb->stripMipPx[s][1] = 0u;
            fb->stripMipPx[s][2] = 0u;
            fb->stripMipPx[s][3] = 0u;
            fb->stripPreUntexFlat[s] = 0u;
            fb->stripPreUntexGour[s] = 0u;
            fb->stripPreUntexPx[s] = 0u;
            fb->stripUntexTsc[s] = 0u;
            fb->stripTexSse2Cnt[s] = 0u;
            fb->stripTexMmxCnt[s] = 0u;
            fb->stripTexMortonCnt[s] = 0u;
            fb->stripFbUntexCnt[s] = 0u;
            fb->stripFbTexCnt[s] = 0u;
            fb->stripSseMissMask[s] = 0u;
        }
    }
    p->statTrisDrawn += p->primCount;
    igfxgl_sse2_leave(p, fb, oldSse2Mask, savedSse2Use);
}

void igfxgl_mt_submit_lines(IGFXGL_CTX *ctx, const IGFXGL_VERT *verts, uint32_t lineCount) {
    IGFXGL_PIPELINE *p;
    IGFXGL_FB *fb;
    uint32_t offset = 0u;
    int lineIsFast;
    uint32_t fl;

    if (!ctx || !verts || lineCount == 0u) {
        return;
    }
    p = &ctx->pipeline;
    fb = &ctx->fb;
    if (fb->width <= 0 || fb->height <= 0 || fb->clipL >= fb->clipR || fb->clipT >= fb->clipB) {
        return;
    }

    if (p->deferLineCmdCount > 0u) {
        igfxgl_mt_flush_deferred_lines(ctx);
    }
    if (p->primCount > 0u) {
        igfxgl_ctx_flush(ctx);
    }

    igfxgl_pipeline_fill_state(p, &p->fastLineState);
    fl = p->fastLineState.flags;
    lineIsFast = !(fl & (IGFXGL_PF_BLEND | IGFXGL_PF_ALPHA_TEST | IGFXGL_PF_STENCIL_TEST)) &&
                 (fl & IGFXGL_PF_COLOR_MASK_ALL) &&
                 (!(fl & IGFXGL_PF_DEPTH_TEST) ||
                  p->fastLineState.depthFunc == IGFXGL_LESS ||
                  p->fastLineState.depthFunc == IGFXGL_LEQUAL);

    while (offset < lineCount) {
        uint32_t chunkLines = lineCount - offset;
        const IGFXGL_VERT *chunkVerts = verts + (size_t)offset * 2u;
        int numSlices = 1, sl;
        uint32_t totalOut = 0u;
        int16_t minY = 32767, maxY = 0;

        if (chunkLines > 65535u) {
            chunkLines = 65535u;
        }
        if (!igfxgl_pipeline_ensure_fast_lines(p, chunkLines)) {
            return;
        }

        if (g_mt.initialized && g_mt.numWorkers > 1 && chunkLines >= 256u) {
            numSlices = g_mt.numWorkers;
        }

        /* Phase 1: Parallel T&L + pre-fogging into 36-byte pre-setup compact lines */
        if (numSlices <= 1) {
            uint32_t st3[3] = { 0u, 0u, 0u };
            igfxgl_xform_lines_range(p, fb, &p->fastLineState, chunkVerts,
                                     0u, chunkLines,
                                     p->fastLines, p->fastLineBounds,
                                     &totalOut, &minY, &maxY, st3);
            p->statLineFlat += st3[0];
            p->statLineSmooth += st3[1];
            p->statLineFallback += st3[2];
            p->fastLineSliceStart[0] = 0u;
            p->fastLineSliceCount[0] = totalOut;
            p->fastLineNumSlices = 1;
        } else {
            uint32_t base = chunkLines / (uint32_t)numSlices;
            uint32_t rem = chunkLines % (uint32_t)numSlices;
            uint32_t cur = 0u;
            int i;

            EnterCriticalSection(&g_mt.cs);
            for (sl = 0; sl < numSlices; sl++) {
                uint32_t cnt = base + (((uint32_t)sl < rem) ? 1u : 0u);
                g_mt.sliceLineStart[sl] = cur;
                g_mt.sliceLineCount[sl] = cnt;
                g_mt.sliceOutCount[sl] = 0u;
                g_mt.sliceMinY[sl] = 32767;
                g_mt.sliceMaxY[sl] = 0;
                p->fastLineSliceStart[sl] = cur;
                cur += cnt;
            }
            g_mt.jobKind = IGFXGL_JOB_XFORM_LINES;
            g_mt.pipe = p;
            g_mt.fb = fb;
            g_mt.lineVerts = chunkVerts;
            (void)i;
            igfxgl_mt_wake_workers(numSlices);

            igfxgl_run_xform_slice(0);
            igfxgl_mt_wait_workers();

            for (sl = 0; sl < numSlices; sl++) {
                uint32_t oc = g_mt.sliceOutCount[sl];
                p->fastLineSliceCount[sl] = oc;
                totalOut += oc;
                p->statLineFlat += g_mt.sliceStats[sl][0];
                p->statLineSmooth += g_mt.sliceStats[sl][1];
                p->statLineFallback += g_mt.sliceStats[sl][2];
                if (oc > 0u) {
                    if (g_mt.sliceMinY[sl] < minY) minY = g_mt.sliceMinY[sl];
                    if (g_mt.sliceMaxY[sl] > maxY) maxY = g_mt.sliceMaxY[sl];
                }
            }
            p->fastLineNumSlices = numSlices;
            g_mt.lineVerts = NULL;
            g_mt.pipe = NULL;
            g_mt.fb = NULL;
            LeaveCriticalSection(&g_mt.cs);
        }

        p->statKindLine += totalOut;
        if (lineIsFast) {
            p->statLineFast += totalOut;
        } else {
            p->statLineSlow += totalOut;
            p->statLineSlowFlags |= fl;
        }

        /* Phase 2: Binning + parallel strip rasterization */
        if (totalOut > 0u && minY < maxY) {
            int32_t yStart = fb->clipT;
            int32_t yEnd = fb->clipB;
            int32_t stripH = IGFXGL_STRIP_H;
            LONG numStrips;
            LARGE_INTEGER t0, t1;
            uint64_t ft0;

            if (minY > yStart) yStart = minY;
            if (maxY < yEnd) yEnd = maxY;
            if (yStart < yEnd) {
                const int doProf = ctx->enableProfile;
                ft0 = doProf ? gl_rdtsc() : 0u;
                t0.QuadPart = 0; t1.QuadPart = 0;
                if (doProf) QueryPerformanceCounter(&t0);

                numStrips = (yEnd - yStart + stripH - 1) / stripH;
                if (totalOut >= 64u && numStrips > 1) {
                    LARGE_INTEGER lb0, lb1;
                    lb0.QuadPart = 0; lb1.QuadPart = 0;
                    if (doProf) QueryPerformanceCounter(&lb0);
                    igfxgl_pipeline_build_line_bins(p, yStart, yEnd, stripH);
                    if (doProf) {
                        QueryPerformanceCounter(&lb1);
                        g_mtLineBinQpc += (uint64_t)(lb1.QuadPart - lb0.QuadPart);
                    }
                    if (p->binValid) {
                        stripH = p->binStripH;
                        numStrips = p->binNumStrips;
                    }
                } else {
                    p->binValid = 0;
                }

                if (!g_mt.initialized || g_mt.numWorkers <= 1 || totalOut < 64u || numStrips <= 1) {
                    if (p->binValid && numStrips > 1) {
                        int32_t s;
                        for (s = 0; s < numStrips; s++) {
                            int32_t y0 = yStart + s * stripH;
                            int32_t y1 = y0 + stripH;
                            if (y1 > yEnd) y1 = yEnd;
                            if (y0 < y1) {
                                igfxgl_raster_fast_lines_bin(p, fb, s, y0, y1);
                            }
                        }
                    } else {
                        igfxgl_raster_fast_lines_band(p, fb, yStart, yEnd);
                    }
                } else {
                    EnterCriticalSection(&g_mt.cs);
                    {
                        int n = g_mt.numWorkers;
                        g_mt.jobKind = IGFXGL_JOB_RASTER_FAST_LINES;
                        g_mt.pipe = p;
                        g_mt.fb = fb;
                        g_mt.yStart = yStart;
                        g_mt.yEnd = yEnd;
                        g_mt.stripH = stripH;
                        g_mt.numStrips = numStrips;
                        g_mt.nextStrip = 0;
                        igfxgl_mt_wake_workers(n);
                        igfxgl_run_strips();
                        igfxgl_mt_wait_workers();
                        g_mt.pipe = NULL;
                        g_mt.fb = NULL;
                    }
                    LeaveCriticalSection(&g_mt.cs);
                }

                if (ctx->enableProfile) {
                    QueryPerformanceCounter(&t1);
                    ctx->profQpcRaster += (uint64_t)(t1.QuadPart - t0.QuadPart);
                    ctx->profTscFlush += (gl_rdtsc() - ft0);
                }
                p->binValid = 0;
                ctx->profFlushes++;
                ctx->profStates++;
                ctx->profPrims += totalOut;
                p->statTrisDrawn += totalOut;
                ctx->fbDirty = 1;
            }
        }

        offset += chunkLines;
    }
}

void igfxgl_mt_flush_deferred_lines(IGFXGL_CTX *ctx) {
    IGFXGL_PIPELINE *p;
    IGFXGL_FB *fb;
    DWORD_PTR oldSse2Mask = 0;
    int savedSse2Use = 0;

    if (!ctx) return;
    p = &ctx->pipeline;
    fb = &ctx->fb;
    if (p->deferLineCmdCount == 0u) {
        p->deferLineVertUsed = 0u;
        p->deferLineTotalPrims = 0u;
        return;
    }

    if (p->deferLineTotalPrims > 0u && fb->color && fb->width > 0 && fb->height > 0) {
        const int doProf = ctx->enableProfile;
        int32_t yStart = p->deferLineClipT;
        int32_t yEnd = p->deferLineClipB;
        int32_t stripH = p->deferLineStripH;
        LONG numStrips = (LONG)p->deferLineNumStrips;
        LARGE_INTEGER t0, t1;
        uint64_t ft0 = doProf ? gl_rdtsc() : 0u;

        t0.QuadPart = 0; t1.QuadPart = 0;
        if (doProf) QueryPerformanceCounter(&t0);

        igfxgl_sse2_enter(p, fb, &oldSse2Mask, &savedSse2Use);
        if (!g_mt.initialized || g_mt.numWorkers <= 1 || numStrips <= 1) {
            int32_t s;
            for (s = 0; s < (int32_t)numStrips; s++) {
                int32_t y0 = yStart + s * stripH;
                int32_t y1 = y0 + stripH;
                if (y1 > yEnd) y1 = yEnd;
                if (y0 < y1) {
                    if (fb->useSse41) {
                        igfxgl_raster_deferred_lines_bin_sse41(p, fb, s, y0, y1);
                    } else if (fb->useSse2) {
                        igfxgl_raster_deferred_lines_bin_sse2(p, fb, s, y0, y1);
                    } else {
                        igfxgl_raster_deferred_lines_bin(p, fb, s, y0, y1);
                    }
                }
            }
        } else {
            EnterCriticalSection(&g_mt.cs);
            {
                int n = g_mt.numWorkers;
                g_mt.jobKind = IGFXGL_JOB_RASTER_DEFER_LINES;
                g_mt.pipe = p;
                g_mt.fb = fb;
                g_mt.yStart = yStart;
                g_mt.yEnd = yEnd;
                g_mt.stripH = stripH;
                g_mt.numStrips = numStrips;
                g_mt.nextStrip = 0;
                igfxgl_mt_wake_workers(n);
                igfxgl_run_strips();
                igfxgl_mt_wait_workers();
                g_mt.pipe = NULL;
                g_mt.fb = NULL;
            }
            LeaveCriticalSection(&g_mt.cs);
        }
        igfxgl_sse2_leave(p, fb, oldSse2Mask, savedSse2Use);

        if (doProf) {
            QueryPerformanceCounter(&t1);
            ctx->profQpcRaster += (uint64_t)(t1.QuadPart - t0.QuadPart);
            ctx->profQpcLineRaster += (uint64_t)(t1.QuadPart - t0.QuadPart);
            ctx->profTscFlush += (gl_rdtsc() - ft0);
        }
        ctx->profFlushes++;
        ctx->profStates++;
        ctx->profPrims += p->deferLineTotalPrims;
        p->statTrisDrawn += p->deferLineTotalPrims;
        ctx->fbDirty = 1;
    }

    p->deferLineCmdCount = 0u;
    p->deferLineVertUsed = 0u;
    p->deferLineTotalPrims = 0u;
}

void igfxgl_mt_submit_indexed_lines(
    IGFXGL_CTX             *ctx,
    const IGFXGL_LINE_VERT *objVerts,
    uint32_t                vertCount,
    const uint32_t         *indices,
    const uint32_t         *linePairs,
    uint32_t                lineCount)
{
    IGFXGL_PIPELINE *p;
    IGFXGL_FB *fb;
    uint32_t offset = 0u, fl;
    int lineIsFast, vSlices = 1;
    DWORD_PTR oldSse2Mask = 0;
    int savedSse2Use = 0;

    if (!ctx || !objVerts || vertCount == 0u || !indices || lineCount == 0u) {
        return;
    }
    p = &ctx->pipeline;
    fb = &ctx->fb;
    if (fb->width <= 0 || fb->height <= 0 || fb->clipL >= fb->clipR || fb->clipT >= fb->clipB) {
        return;
    }

    if (p->primCount > 0u) {
        /* Flush queued triangles (and any earlier deferred lines) before these lines */
        igfxgl_ctx_flush(ctx);
    }

    igfxgl_pipeline_prepare_submit(p, fb);
    igfxgl_pipeline_fill_state(p, &p->fastLineState);

    fl = p->fastLineState.flags;
    lineIsFast = !(fl & (IGFXGL_PF_BLEND | IGFXGL_PF_ALPHA_TEST | IGFXGL_PF_STENCIL_TEST)) &&
                 (fl & IGFXGL_PF_COLOR_MASK_ALL) &&
                 (!(fl & IGFXGL_PF_DEPTH_TEST) ||
                  p->fastLineState.depthFunc == IGFXGL_LESS ||
                  p->fastLineState.depthFunc == IGFXGL_LEQUAL);

    /* Frame-wide deferred L2-tiled wireframe batching path:
     * Accumulates transformed unique vertices + per-strip direct bin entries across all
     * glCallLists of the frame and rasterizes all strips in ONE L2-resident pass at flush! */
    if (lineIsFast && lineCount >= 64u && vertCount <= IGFXGL_MAX_DEFER_LINE_VERTS) {
        uint32_t neededCmds = (lineCount + 32767u) / 32768u;
        if (neededCmds <= IGFXGL_MAX_DEFER_LINE_CMDS) {
            if (p->deferLineCmdCount > 0u) {
                const uint32_t rastFlagsMask = (IGFXGL_PF_DEPTH_TEST | IGFXGL_PF_DEPTH_WRITE | IGFXGL_PF_FLAT);
                if (fb->clipL != p->deferLineClipL ||
                    fb->clipT != p->deferLineClipT ||
                    fb->clipR != p->deferLineClipR ||
                    fb->clipB != p->deferLineClipB ||
                    ((fl ^ p->deferLineState.flags) & rastFlagsMask) != 0u ||
                    ((fl & IGFXGL_PF_DEPTH_TEST) != 0u &&
                     p->fastLineState.depthFunc != p->deferLineState.depthFunc) ||
                    p->deferLineVertUsed + vertCount > IGFXGL_MAX_DEFER_LINE_VERTS ||
                    p->deferLineCmdCount + neededCmds > IGFXGL_MAX_DEFER_LINE_CMDS) {
                    igfxgl_mt_flush_deferred_lines(ctx);
                }
            }
            if (igfxgl_pipeline_ensure_xform_verts(p, p->deferLineVertUsed + vertCount) &&
                igfxgl_pipeline_ensure_defer_line_cmds(p, p->deferLineCmdCount + neededCmds)) {
                uint32_t vertBase;
                IGFXGL_XFORM_V *xfOut;
                int32_t yStart, yEnd, stripH, numStrips;

                if (p->deferLineCmdCount == 0u) {
                    int32_t ySpan = fb->clipB - fb->clipT;
                    int sl, s;
                    if ((ySpan + 31) / 32 <= (int32_t)IGFXGL_MAX_LINE_STRIPS) {
                        stripH = 32;
                    } else if ((ySpan + 63) / 64 <= (int32_t)IGFXGL_MAX_LINE_STRIPS) {
                        stripH = 64;
                    } else {
                        stripH = (ySpan + (int32_t)IGFXGL_MAX_LINE_STRIPS - 1) / (int32_t)IGFXGL_MAX_LINE_STRIPS;
                    }
                    numStrips = (ySpan + stripH - 1) / stripH;
                    if (numStrips < 1) numStrips = 1;
                    p->deferLineClipL = fb->clipL;
                    p->deferLineClipT = fb->clipT;
                    p->deferLineClipR = fb->clipR;
                    p->deferLineClipB = fb->clipB;
                    p->deferLineStripH = stripH;
                    p->deferLineNumStrips = numStrips;
                    p->deferLineState = p->fastLineState;
                    p->deferLineVertUsed = 0u;
                    p->deferLineTotalPrims = 0u;
                    for (sl = 0; sl < (int)IGFXGL_MAX_LINE_SLICES; sl++) {
                        for (s = 0; s < numStrips; s++) {
                            p->lineSliceBins[sl].count[s] = 0u;
                        }
                        p->lineSliceBins[sl].slowCount = 0u;
                    }
                }

                yStart = p->deferLineClipT;
                yEnd = p->deferLineClipB;
                stripH = p->deferLineStripH;
                numStrips = p->deferLineNumStrips;
                vertBase = p->deferLineVertUsed;
                xfOut = p->xformVerts + vertBase;

                igfxgl_sse2_enter(p, fb, &oldSse2Mask, &savedSse2Use);

                /* Phase 1A: Parallel unique-vertex transform into p->xformVerts + vertBase */
                {
                    const int doProf = ctx->enableProfile;
                    LARGE_INTEGER lt0, lt1;
                    lt0.QuadPart = 0; lt1.QuadPart = 0;
                    if (doProf) QueryPerformanceCounter(&lt0);
                    if (g_mt.initialized && g_mt.numWorkers > 1 && vertCount >= 256u) {
                        vSlices = g_mt.numWorkers;
                    }
                    if (vSlices <= 1) {
                        if (fb->useAvx2) {
                            igfxgl_xform_line_verts_range_avx2(p, fb, &p->fastLineState, objVerts,
                                                               0u, vertCount, xfOut);
                        } else if (fb->useSse41) {
                            igfxgl_xform_line_verts_range_sse41(p, fb, &p->fastLineState, objVerts,
                                                                0u, vertCount, xfOut);
                        } else if (fb->useSse2) {
                            igfxgl_xform_line_verts_range_sse2(p, fb, &p->fastLineState, objVerts,
                                                               0u, vertCount, xfOut);
                        } else {
                            igfxgl_xform_line_verts_range(p, fb, &p->fastLineState, objVerts,
                                                          0u, vertCount, xfOut);
                        }
                    } else {
                        uint32_t base = vertCount / (uint32_t)vSlices;
                        uint32_t rem = vertCount % (uint32_t)vSlices;
                        uint32_t cur = 0u;
                        int sl;
                        EnterCriticalSection(&g_mt.cs);
                        for (sl = 0; sl < vSlices; sl++) {
                            uint32_t cnt = base + (((uint32_t)sl < rem) ? 1u : 0u);
                            g_mt.sliceVertStart[sl] = cur;
                            g_mt.sliceVertCount[sl] = cnt;
                            cur += cnt;
                        }
                        g_mt.jobKind = IGFXGL_JOB_XFORM_LINE_VERTS;
                        g_mt.pipe = p;
                        g_mt.fb = fb;
                        g_mt.idxObjVerts = objVerts;
                        g_mt.idxOutVerts = xfOut;
                        igfxgl_mt_wake_workers(vSlices);
                        igfxgl_run_xform_line_verts_slice(0);
                        igfxgl_mt_wait_workers();
                        g_mt.idxObjVerts = NULL;
                        g_mt.idxOutVerts = NULL;
                        g_mt.pipe = NULL;
                        g_mt.fb = NULL;
                        LeaveCriticalSection(&g_mt.cs);
                    }
                    if (doProf) {
                        QueryPerformanceCounter(&lt1);
                        g_mtLineXformQpc += (uint64_t)(lt1.QuadPart - lt0.QuadPart);
                    }
                }
                p->deferLineVertUsed = vertBase + vertCount;

                /* Phase 1B: Parallel direct-index line bin append (deferred until flush!) */
                while (offset < lineCount) {
                    uint32_t chunkLines = lineCount - offset;
                    const uint32_t *chunkIdx = indices + (size_t)offset * 2u;
                    int numSlices = 1, sl;
                    int32_t s;
                    uint32_t fastSum = 0u, slowSum = 0u, prevSlow[IGFXGL_MAX_LINE_SLICES];
                    IGFXGL_DEFER_LINE_CMD *cmd = &p->deferLineCmds[p->deferLineCmdCount];
                    LARGE_INTEGER ls0, ls1;

                    if (chunkLines > 32768u) chunkLines = 32768u;
                    if (g_mt.initialized && g_mt.numWorkers > 1 && chunkLines >= 256u) {
                        numSlices = g_mt.numWorkers;
                    }
                    if (numSlices > (int)IGFXGL_MAX_LINE_SLICES) {
                        numSlices = (int)IGFXGL_MAX_LINE_SLICES;
                    }

                    cmd->vertBase = vertBase;
                    cmd->numSlices = (uint8_t)numSlices;
                    cmd->padCmd[0] = cmd->padCmd[1] = cmd->padCmd[2] = 0u;
                    cmd->dIdx = chunkIdx;
                    for (sl = 0; sl < numSlices; sl++) {
                        prevSlow[sl] = p->lineSliceBins[sl].slowCount;
                        for (s = 0; s < numStrips; s++) {
                            cmd->binStart[sl][s] = p->lineSliceBins[sl].count[s];
                        }
                    }

                    p->lineDirectPairs = linePairs ? (linePairs + offset) : NULL;
                    ls0.QuadPart = 0; ls1.QuadPart = 0;
                    if (ctx->enableProfile) QueryPerformanceCounter(&ls0);

                    if (numSlices <= 1) {
                        uint32_t st3[3] = { 0u, 0u, 0u };
                        if (fb->useSse2) {
                            igfxgl_bin_indexed_lines_append_sse2(p, fb, &p->fastLineState,
                                                                 objVerts, xfOut, chunkIdx,
                                                                 0u, chunkLines,
                                                                 yStart, yEnd, stripH, numStrips,
                                                                 &p->lineSliceBins[0], &fastSum, st3);
                        } else {
                            igfxgl_bin_indexed_lines_append(p, fb, &p->fastLineState,
                                                            objVerts, xfOut, chunkIdx,
                                                            0u, chunkLines,
                                                            yStart, yEnd, stripH, numStrips,
                                                            &p->lineSliceBins[0], &fastSum, st3);
                        }
                        slowSum = p->lineSliceBins[0].slowCount - prevSlow[0];
                        p->statLineFlat += st3[0];
                        p->statLineSmooth += st3[1];
                        p->statLineFallback += st3[2];
                    } else {
                        uint32_t base = chunkLines / (uint32_t)numSlices;
                        uint32_t rem = chunkLines % (uint32_t)numSlices;
                        uint32_t cur = 0u;
                        EnterCriticalSection(&g_mt.cs);
                        for (sl = 0; sl < numSlices; sl++) {
                            uint32_t cnt = base + (((uint32_t)sl < rem) ? 1u : 0u);
                            g_mt.sliceLineStart[sl] = cur;
                            g_mt.sliceLineCount[sl] = cnt;
                            g_mt.sliceLineFastCount[sl] = 0u;
                            cur += cnt;
                        }
                        g_mt.jobKind = IGFXGL_JOB_APPEND_IDX_LINES;
                        g_mt.pipe = p;
                        g_mt.fb = fb;
                        g_mt.idxObjVerts = objVerts;
                        g_mt.idxOutVerts = xfOut;
                        g_mt.idxLineIndices = chunkIdx;
                        g_mt.yStart = yStart;
                        g_mt.yEnd = yEnd;
                        g_mt.stripH = stripH;
                        g_mt.numStrips = numStrips;
                        igfxgl_mt_wake_workers(numSlices);
                        igfxgl_run_append_idx_lines_slice(0);
                        igfxgl_mt_wait_workers();
                        for (sl = 0; sl < numSlices; sl++) {
                            fastSum += g_mt.sliceLineFastCount[sl];
                            slowSum += (p->lineSliceBins[sl].slowCount - prevSlow[sl]);
                            p->statLineFlat += g_mt.sliceStats[sl][0];
                            p->statLineSmooth += g_mt.sliceStats[sl][1];
                            p->statLineFallback += g_mt.sliceStats[sl][2];
                        }
                        g_mt.idxObjVerts = NULL;
                        g_mt.idxOutVerts = NULL;
                        g_mt.idxLineIndices = NULL;
                        g_mt.pipe = NULL;
                        g_mt.fb = NULL;
                        LeaveCriticalSection(&g_mt.cs);
                    }
                    if (ctx->enableProfile) {
                        QueryPerformanceCounter(&ls1);
                        g_mtLineSetupQpc += (uint64_t)(ls1.QuadPart - ls0.QuadPart);
                    }

                    p->lineDirectPairs = NULL;
                    for (sl = 0; sl < numSlices; sl++) {
                        for (s = 0; s < numStrips; s++) {
                            cmd->binEnd[sl][s] = p->lineSliceBins[sl].count[s];
                        }
                    }

                    {
                        uint32_t chunkOut = fastSum + slowSum;
                        ctx->profLineDirectFast += fastSum;
                        ctx->profLineDirectSlow += slowSum;
                        p->statKindLine += chunkOut;
                        p->statLineFast += chunkOut;
                        if (chunkOut > 0u) {
                            p->deferLineCmdCount++;
                            p->deferLineTotalPrims += chunkOut;
                        }
                    }
                    offset += chunkLines;
                }

                igfxgl_sse2_leave(p, fb, oldSse2Mask, savedSse2Use);
                return;
            }
        }
    }

    if (p->deferLineCmdCount > 0u) {
        igfxgl_mt_flush_deferred_lines(ctx);
    }
    if (!igfxgl_pipeline_ensure_xform_verts(p, vertCount)) {
        return;
    }

    igfxgl_sse2_enter(p, fb, &oldSse2Mask, &savedSse2Use);

    /* Phase 1A: Parallel unique-vertex transform + fog */
    {
        const int doProf = ctx->enableProfile;
        LARGE_INTEGER lt0, lt1;
        lt0.QuadPart = 0; lt1.QuadPart = 0;
        if (doProf) QueryPerformanceCounter(&lt0);
        if (g_mt.initialized && g_mt.numWorkers > 1 && vertCount >= 256u) {
            vSlices = g_mt.numWorkers;
        }
        if (vSlices <= 1) {
            if (fb->useAvx2) {
                igfxgl_xform_line_verts_range_avx2(p, fb, &p->fastLineState, objVerts,
                                                   0u, vertCount, p->xformVerts);
            } else if (fb->useSse41) {
                igfxgl_xform_line_verts_range_sse41(p, fb, &p->fastLineState, objVerts,
                                                    0u, vertCount, p->xformVerts);
            } else if (fb->useSse2) {
                igfxgl_xform_line_verts_range_sse2(p, fb, &p->fastLineState, objVerts,
                                                   0u, vertCount, p->xformVerts);
            } else {
                igfxgl_xform_line_verts_range(p, fb, &p->fastLineState, objVerts,
                                              0u, vertCount, p->xformVerts);
            }
        } else {
            uint32_t base = vertCount / (uint32_t)vSlices;
            uint32_t rem = vertCount % (uint32_t)vSlices;
            uint32_t cur = 0u;
            int sl;

            EnterCriticalSection(&g_mt.cs);
            for (sl = 0; sl < vSlices; sl++) {
                uint32_t cnt = base + (((uint32_t)sl < rem) ? 1u : 0u);
                g_mt.sliceVertStart[sl] = cur;
                g_mt.sliceVertCount[sl] = cnt;
                cur += cnt;
            }
            g_mt.jobKind = IGFXGL_JOB_XFORM_LINE_VERTS;
            g_mt.pipe = p;
            g_mt.fb = fb;
            g_mt.idxObjVerts = objVerts;
            g_mt.idxOutVerts = p->xformVerts;
            igfxgl_mt_wake_workers(vSlices);
            igfxgl_run_xform_line_verts_slice(0);
            igfxgl_mt_wait_workers();
            g_mt.idxObjVerts = NULL;
            g_mt.idxOutVerts = NULL;
            g_mt.pipe = NULL;
            g_mt.fb = NULL;
            LeaveCriticalSection(&g_mt.cs);
        }
        if (doProf) {
            QueryPerformanceCounter(&lt1);
            g_mtLineXformQpc += (uint64_t)(lt1.QuadPart - lt0.QuadPart);
        }
    }

    /* Phase 1B + Phase 2: Pure-integer indexed line setup + binning + parallel SSE2 strip raster */
    while (offset < lineCount) {
        uint32_t chunkLines = lineCount - offset;
        const uint32_t *chunkIdx = indices + (size_t)offset * 2u;
        int numSlices = 1, sl;
        uint32_t totalOut = 0u;
        int16_t minY = 32767, maxY = 0;
        LARGE_INTEGER ls0, ls1;

        if (chunkLines > 65535u) {
            chunkLines = 65535u;
        }
        if (g_mt.initialized && g_mt.numWorkers > 1 && chunkLines >= 256u) {
            numSlices = g_mt.numWorkers;
        }
        if (numSlices > (int)IGFXGL_MAX_LINE_SLICES) {
            numSlices = (int)IGFXGL_MAX_LINE_SLICES;
        }

        if (lineIsFast && chunkLines >= 64u) {
            int32_t yStart = fb->clipT;
            int32_t yEnd = fb->clipB;
            int32_t stripH = IGFXGL_STRIP_H;
            LONG numStrips;
            uint32_t fastSum = 0u, slowSum = 0u;
            /* Cap at 32768 so bit 15 encodes slice-local slow-line indices in exact draw order */
            if (chunkLines > 32768u) {
                chunkLines = 32768u;
            }
            numStrips = (yEnd - yStart + stripH - 1) / stripH;
            if (numStrips > (int32_t)IGFXGL_MAX_LINE_STRIPS) {
                stripH = (yEnd - yStart + (int32_t)IGFXGL_MAX_LINE_STRIPS - 1) / (int32_t)IGFXGL_MAX_LINE_STRIPS;
                numStrips = (yEnd - yStart + stripH - 1) / stripH;
            }
            if (numStrips < 1) numStrips = 1;

            p->lineDirectNumSlices = numSlices;
            p->lineDirectNumStrips = (int32_t)numStrips;
            p->lineDirectYStart = yStart;
            p->lineDirectStripH = stripH;
            p->lineDirectIdx = chunkIdx;
            p->lineDirectPairs = linePairs ? (linePairs + offset) : NULL;

            ls0.QuadPart = 0; ls1.QuadPart = 0;
            if (ctx->enableProfile) QueryPerformanceCounter(&ls0);
            if (numSlices <= 1) {
                uint32_t st3[3] = { 0u, 0u, 0u };
                if (fb->useSse2) {
                    igfxgl_bin_indexed_lines_range_sse2(p, fb, &p->fastLineState,
                                                        objVerts, p->xformVerts, chunkIdx,
                                                        0u, chunkLines,
                                                        yStart, yEnd, stripH, (int32_t)numStrips,
                                                        &p->lineSliceBins[0], &fastSum, st3);
                } else {
                    igfxgl_bin_indexed_lines_range(p, fb, &p->fastLineState,
                                                   objVerts, p->xformVerts, chunkIdx,
                                                   0u, chunkLines,
                                                   yStart, yEnd, stripH, (int32_t)numStrips,
                                                   &p->lineSliceBins[0], &fastSum, st3);
                }
                slowSum = p->lineSliceBins[0].slowCount;
                p->statLineFlat += st3[0];
                p->statLineSmooth += st3[1];
                p->statLineFallback += st3[2];
            } else {
                uint32_t base = chunkLines / (uint32_t)numSlices;
                uint32_t rem = chunkLines % (uint32_t)numSlices;
                uint32_t cur = 0u;
                int i;
                EnterCriticalSection(&g_mt.cs);
                for (sl = 0; sl < numSlices; sl++) {
                    uint32_t cnt = base + (((uint32_t)sl < rem) ? 1u : 0u);
                    g_mt.sliceLineStart[sl] = cur;
                    g_mt.sliceLineCount[sl] = cnt;
                    g_mt.sliceLineFastCount[sl] = 0u;
                    cur += cnt;
                }
                g_mt.jobKind = IGFXGL_JOB_BIN_IDX_LINES;
                g_mt.pipe = p;
                g_mt.fb = fb;
                g_mt.idxObjVerts = objVerts;
                g_mt.idxLineIndices = chunkIdx;
                g_mt.yStart = yStart;
                g_mt.yEnd = yEnd;
                g_mt.stripH = stripH;
                g_mt.numStrips = numStrips;
                (void)i;
                igfxgl_mt_wake_workers(numSlices);
                igfxgl_run_bin_idx_lines_slice(0);
                igfxgl_mt_wait_workers();
                for (sl = 0; sl < numSlices; sl++) {
                    fastSum += g_mt.sliceLineFastCount[sl];
                    slowSum += p->lineSliceBins[sl].slowCount;
                    p->statLineFlat += g_mt.sliceStats[sl][0];
                    p->statLineSmooth += g_mt.sliceStats[sl][1];
                    p->statLineFallback += g_mt.sliceStats[sl][2];
                }
                g_mt.idxObjVerts = NULL;
                g_mt.idxLineIndices = NULL;
                g_mt.pipe = NULL;
                g_mt.fb = NULL;
                LeaveCriticalSection(&g_mt.cs);
            }
            if (ctx->enableProfile) {
                QueryPerformanceCounter(&ls1);
                g_mtLineSetupQpc += (uint64_t)(ls1.QuadPart - ls0.QuadPart);
            }

            totalOut = fastSum + slowSum;
            ctx->profLineDirectFast += fastSum;
            ctx->profLineDirectSlow += slowSum;
            p->statKindLine += totalOut;
            p->statLineFast += totalOut;

            if (totalOut > 0u) {
                const int doProf = ctx->enableProfile;
                LARGE_INTEGER t0, t1;
                uint64_t ft0 = doProf ? gl_rdtsc() : 0u;
                t0.QuadPart = 0; t1.QuadPart = 0;
                if (doProf) QueryPerformanceCounter(&t0);
                if (!g_mt.initialized || g_mt.numWorkers <= 1 || numStrips <= 1) {
                    int32_t s;
                    for (s = 0; s < (int32_t)numStrips; s++) {
                        int32_t y0 = yStart + s * stripH;
                        int32_t y1 = y0 + stripH;
                        if (y1 > yEnd) y1 = yEnd;
                        if (y0 < y1) {
                            if (fb->useSse41) {
                                igfxgl_raster_indexed_lines_bin_sse41(p, fb, s, y0, y1);
                            } else if (fb->useSse2) {
                                igfxgl_raster_indexed_lines_bin_sse2(p, fb, s, y0, y1);
                            } else {
                                igfxgl_raster_indexed_lines_bin(p, fb, s, y0, y1);
                            }
                        }
                    }
                } else {
                    EnterCriticalSection(&g_mt.cs);
                    {
                        int n = g_mt.numWorkers;
                        g_mt.jobKind = IGFXGL_JOB_RASTER_IDX_LINES;
                        g_mt.pipe = p;
                        g_mt.fb = fb;
                        g_mt.yStart = yStart;
                        g_mt.yEnd = yEnd;
                        g_mt.stripH = stripH;
                        g_mt.numStrips = numStrips;
                        g_mt.nextStrip = 0;
                        igfxgl_mt_wake_workers(n);
                        igfxgl_run_strips();
                        igfxgl_mt_wait_workers();
                        g_mt.pipe = NULL;
                        g_mt.fb = NULL;
                    }
                    LeaveCriticalSection(&g_mt.cs);
                }
                if (doProf) {
                    QueryPerformanceCounter(&t1);
                    ctx->profQpcRaster += (uint64_t)(t1.QuadPart - t0.QuadPart);
                    ctx->profQpcLineRaster += (uint64_t)(t1.QuadPart - t0.QuadPart);
                    ctx->profTscFlush += (gl_rdtsc() - ft0);
                }
                ctx->profFlushes++;
                ctx->profStates++;
                ctx->profPrims += totalOut;
                p->statTrisDrawn += totalOut;
                ctx->fbDirty = 1;
            }
            p->lineDirectNumSlices = 0;
            p->lineDirectNumStrips = 0;
            p->lineDirectIdx = NULL;
            p->lineDirectPairs = NULL;
            offset += chunkLines;
            continue;
        }

        if (!igfxgl_pipeline_ensure_fast_lines(p, chunkLines)) {
            igfxgl_sse2_leave(p, fb, oldSse2Mask, savedSse2Use);
            return;
        }

        ls0.QuadPart = 0; ls1.QuadPart = 0;
        if (ctx->enableProfile) QueryPerformanceCounter(&ls0);
        if (numSlices <= 1) {
            uint32_t st3[3] = { 0u, 0u, 0u };
            igfxgl_setup_indexed_lines_range(p, fb, &p->fastLineState,
                                             objVerts, p->xformVerts, chunkIdx,
                                             0u, chunkLines,
                                             p->fastLines, p->fastLineBounds,
                                             &totalOut, &minY, &maxY, st3);
            p->statLineFlat += st3[0];
            p->statLineSmooth += st3[1];
            p->statLineFallback += st3[2];
            p->fastLineSliceStart[0] = 0u;
            p->fastLineSliceCount[0] = totalOut;
            p->fastLineNumSlices = 1;
        } else {
            uint32_t base = chunkLines / (uint32_t)numSlices;
            uint32_t rem = chunkLines % (uint32_t)numSlices;
            uint32_t cur = 0u;
            int i;

            EnterCriticalSection(&g_mt.cs);
            for (sl = 0; sl < numSlices; sl++) {
                uint32_t cnt = base + (((uint32_t)sl < rem) ? 1u : 0u);
                g_mt.sliceLineStart[sl] = cur;
                g_mt.sliceLineCount[sl] = cnt;
                g_mt.sliceOutCount[sl] = 0u;
                g_mt.sliceMinY[sl] = 32767;
                g_mt.sliceMaxY[sl] = 0;
                p->fastLineSliceStart[sl] = cur;
                cur += cnt;
            }
            g_mt.jobKind = IGFXGL_JOB_SETUP_IDX_LINES;
            g_mt.pipe = p;
            g_mt.fb = fb;
            g_mt.idxObjVerts = objVerts;
            g_mt.idxLineIndices = chunkIdx;
            (void)i;
            igfxgl_mt_wake_workers(numSlices);
            igfxgl_run_setup_idx_lines_slice(0);
            igfxgl_mt_wait_workers();

            for (sl = 0; sl < numSlices; sl++) {
                uint32_t oc = g_mt.sliceOutCount[sl];
                p->fastLineSliceCount[sl] = oc;
                totalOut += oc;
                p->statLineFlat += g_mt.sliceStats[sl][0];
                p->statLineSmooth += g_mt.sliceStats[sl][1];
                p->statLineFallback += g_mt.sliceStats[sl][2];
                if (oc > 0u) {
                    if (g_mt.sliceMinY[sl] < minY) minY = g_mt.sliceMinY[sl];
                    if (g_mt.sliceMaxY[sl] > maxY) maxY = g_mt.sliceMaxY[sl];
                }
            }
            p->fastLineNumSlices = numSlices;
            g_mt.idxObjVerts = NULL;
            g_mt.idxLineIndices = NULL;
            g_mt.pipe = NULL;
            g_mt.fb = NULL;
            LeaveCriticalSection(&g_mt.cs);
        }
        if (ctx->enableProfile) {
            QueryPerformanceCounter(&ls1);
            g_mtLineSetupQpc += (uint64_t)(ls1.QuadPart - ls0.QuadPart);
        }

        p->statKindLine += totalOut;
        if (lineIsFast) {
            p->statLineFast += totalOut;
        } else {
            p->statLineSlow += totalOut;
            p->statLineSlowFlags |= fl;
        }

        if (totalOut > 0u && minY < maxY) {
            int32_t yStart = fb->clipT;
            int32_t yEnd = fb->clipB;
            int32_t stripH = IGFXGL_STRIP_H;
            LONG numStrips;
            LARGE_INTEGER t0, t1;
            uint64_t ft0;

            if (minY > yStart) yStart = minY;
            if (maxY < yEnd) yEnd = maxY;
            if (yStart < yEnd) {
                const int doProf = ctx->enableProfile;
                ft0 = doProf ? gl_rdtsc() : 0u;
                t0.QuadPart = 0; t1.QuadPart = 0;
                if (doProf) QueryPerformanceCounter(&t0);

                numStrips = (yEnd - yStart + stripH - 1) / stripH;
                if (totalOut >= 64u && numStrips > 1) {
                    LARGE_INTEGER lb0, lb1;
                    lb0.QuadPart = 0; lb1.QuadPart = 0;
                    if (doProf) QueryPerformanceCounter(&lb0);
                    igfxgl_pipeline_build_line_bins(p, yStart, yEnd, stripH);
                    if (doProf) {
                        QueryPerformanceCounter(&lb1);
                        g_mtLineBinQpc += (uint64_t)(lb1.QuadPart - lb0.QuadPart);
                    }
                    if (p->binValid) {
                        stripH = p->binStripH;
                        numStrips = p->binNumStrips;
                    }
                } else {
                    p->binValid = 0;
                }

                if (!g_mt.initialized || g_mt.numWorkers <= 1 || totalOut < 64u || numStrips <= 1) {
                    if (p->binValid && numStrips > 1) {
                        int32_t s;
                        for (s = 0; s < numStrips; s++) {
                            int32_t y0 = yStart + s * stripH;
                            int32_t y1 = y0 + stripH;
                            if (y1 > yEnd) y1 = yEnd;
                            if (y0 < y1) {
                                igfxgl_raster_fast_lines_bin(p, fb, s, y0, y1);
                            }
                        }
                    } else {
                        igfxgl_raster_fast_lines_band(p, fb, yStart, yEnd);
                    }
                } else {
                    EnterCriticalSection(&g_mt.cs);
                    {
                        int n = g_mt.numWorkers;
                        g_mt.jobKind = IGFXGL_JOB_RASTER_FAST_LINES;
                        g_mt.pipe = p;
                        g_mt.fb = fb;
                        g_mt.yStart = yStart;
                        g_mt.yEnd = yEnd;
                        g_mt.stripH = stripH;
                        g_mt.numStrips = numStrips;
                        g_mt.nextStrip = 0;
                        igfxgl_mt_wake_workers(n);
                        igfxgl_run_strips();
                        igfxgl_mt_wait_workers();
                        g_mt.pipe = NULL;
                        g_mt.fb = NULL;
                    }
                    LeaveCriticalSection(&g_mt.cs);
                }

                if (doProf) {
                    QueryPerformanceCounter(&t1);
                    ctx->profQpcRaster += (uint64_t)(t1.QuadPart - t0.QuadPart);
                    ctx->profTscFlush += (gl_rdtsc() - ft0);
                }
                p->binValid = 0;
                ctx->profFlushes++;
                ctx->profStates++;
                ctx->profPrims += totalOut;
                p->statTrisDrawn += totalOut;
                ctx->fbDirty = 1;
            }
        }

        offset += chunkLines;
    }
    igfxgl_sse2_leave(p, fb, oldSse2Mask, savedSse2Use);
}

static void igfxgl_resolve_mat_quad_states(
    IGFXGL_CTX     *ctx,
    uint32_t        origTex0,
    const uint32_t *texTable,
    uint32_t        texCount,
    uint32_t       *stIdxMap)
{
    IGFXGL_PIPELINE *p = &ctx->pipeline;
    uint32_t ti;
    if (!texTable || texCount == 0u) {
        stIdxMap[0] = igfxgl_pipeline_ensure_state(p);
        return;
    }
    for (ti = 0u; ti < texCount; ti++) {
        uint32_t tid = texTable[ti];
        if (tid == 0xFFFFFFFFu) {
            tid = origTex0;
        } else if (tid > 0u && tid < IGFXGL_MAX_TEXTURES && ctx->shared &&
                   !ctx->shared->textures[tid].inUse) {
            ctx->shared->textures[tid].inUse = 1;
            ctx->shared->textures[tid].target = GL_TEXTURE_2D;
        }
        if (tid < IGFXGL_MAX_TEXTURES && p->boundTex[0] != tid) {
            p->boundTex[0] = tid;
            p->stateDirty = 1;
        }
        stIdxMap[ti] = igfxgl_pipeline_ensure_state(p);
    }
}

static void igfxgl_replay_mat_quads_fallback(
    IGFXGL_CTX                *ctx,
    IGFXGL_PIPELINE           *p,
    IGFXGL_FB                 *fb,
    const IGFXGL_DL_MAT_QUAD  *quads,
    uint32_t                   quadCount,
    const IGFXGL_DL_MAT_ENTRY *matTable,
    uint32_t                   matCount,
    const uint32_t            *texTable,
    uint32_t                   texCount,
    uint32_t                   lastTexId,
    int                        hasLastTexBind)
{
    IGFXGL_MATERIAL origFront = p->matFront;
    IGFXGL_MATERIAL origBack = p->matBack;
    uint32_t tmu = p->activeTmu;
    uint32_t origTex = p->boundTex[tmu];
    uint32_t lastMat = 0xFFFFFFFFu, lastTexIdx = 0xFFFFFFFFu, qi;
    const float inv255 = 1.0f / 255.0f;

    ctx->profMatQuadsFallback += quadCount;
    for (qi = 0u; qi < quadCount; qi++) {
        const IGFXGL_DL_MAT_QUAD *q = &quads[qi];
        IGFXGL_VERT v[4];
        int k;
        if (texTable && q->texIdx < texCount && q->texIdx != lastTexIdx) {
            uint32_t tid = texTable[q->texIdx];
            if (tid == 0xFFFFFFFFu) {
                tid = origTex;
            } else if (tid > 0u && tid < IGFXGL_MAX_TEXTURES && ctx->shared &&
                       !ctx->shared->textures[tid].inUse) {
                ctx->shared->textures[tid].inUse = 1;
                ctx->shared->textures[tid].target = GL_TEXTURE_2D;
            }
            if (tid < IGFXGL_MAX_TEXTURES && p->boundTex[tmu] != tid) {
                p->boundTex[tmu] = tid;
                p->stateDirty = 1;
            }
            lastTexIdx = q->texIdx;
        }
        if (q->matIdx != lastMat && matTable) {
            p->matFront = origFront;
            igfxgl_apply_mat_entry(&p->matFront, &matTable[q->matIdx]);
            p->lightsDirty = 1;
            lastMat = q->matIdx;
        }
        for (k = 0; k < 4; k++) {
            const IGFXGL_DL_QUAD_VERT *sv = &q->v[k];
            v[k].pos[0] = sv->x; v[k].pos[1] = sv->y; v[k].pos[2] = sv->z; v[k].pos[3] = 1.0f;
            v[k].normal[0] = sv->nx; v[k].normal[1] = sv->ny; v[k].normal[2] = sv->nz;
            v[k].color[0] = (float)((sv->color >> 16) & 0xFFu) * inv255;
            v[k].color[1] = (float)((sv->color >>  8) & 0xFFu) * inv255;
            v[k].color[2] = (float)( sv->color        & 0xFFu) * inv255;
            v[k].color[3] = (float)((sv->color >> 24) & 0xFFu) * inv255;
            v[k].tex[0][0] = sv->s; v[k].tex[0][1] = sv->t; v[k].tex[0][2] = 0.0f; v[k].tex[0][3] = 1.0f;
            v[k].tex[1][0] = 0.0f; v[k].tex[1][1] = 0.0f; v[k].tex[1][2] = 0.0f; v[k].tex[1][3] = 1.0f;
        }
        igfxgl_pipeline_submit_prim(p, fb, IGFXGL_QUADS, v, 4u);
    }
    p->matFront = origFront;
    p->matBack = origBack;
    if (matTable) {
        igfxgl_apply_mat_entry(&p->matFront, &matTable[matCount]);
        igfxgl_apply_mat_entry(&p->matBack, &matTable[matCount + 1u]);
    }
    p->lightsDirty = 1;
    {
        uint32_t finalTex = hasLastTexBind ? lastTexId : origTex;
        if (finalTex > 0u && finalTex < IGFXGL_MAX_TEXTURES && hasLastTexBind && ctx->shared &&
            !ctx->shared->textures[finalTex].inUse) {
            ctx->shared->textures[finalTex].inUse = 1;
            ctx->shared->textures[finalTex].target = GL_TEXTURE_2D;
        }
        if (finalTex < IGFXGL_MAX_TEXTURES && p->boundTex[tmu] != finalTex) {
            p->boundTex[tmu] = finalTex;
            p->stateDirty = 1;
        }
    }
}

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
    const float               *bboxMax)
{
    IGFXGL_PIPELINE *p;
    IGFXGL_FB *fb;
    IGFXGL_MATERIAL origFront, origBack;
    uint32_t origTex0, mapCount;
    uint32_t stIdxMap[IGFXGL_MAT_QUAD_MAX_TEX];
    uint32_t offset = 0u;
    int fastOk, allInside = 0;

    if (!ctx || !quads || quadCount == 0u) return;
    p = &ctx->pipeline;
    fb = &ctx->fb;
    if (fb->width <= 0 || fb->height <= 0) return;
    if (p->deferLineCmdCount > 0u) {
        igfxgl_mt_flush_deferred_lines(ctx);
    }

    igfxgl_pipeline_prepare_submit(p, fb);
    if (bboxMin && bboxMax) {
        int allowSubpx = (p->polyModeFront == IGFXGL_FILL && p->polyModeBack == IGFXGL_FILL);
        int aabbRes = igfxgl_test_aabb_frustum_screen(p, fb, bboxMin, bboxMax, allowSubpx);
        if (aabbRes < 0) {
            if (matTable) {
                igfxgl_apply_mat_entry(&p->matFront, &matTable[matCount]);
                igfxgl_apply_mat_entry(&p->matBack, &matTable[matCount + 1u]);
            }
            p->lightsDirty = 1;
            if (hasLastTexBind) {
                if (lastTexId > 0u && lastTexId < IGFXGL_MAX_TEXTURES && ctx->shared &&
                    !ctx->shared->textures[lastTexId].inUse) {
                    ctx->shared->textures[lastTexId].inUse = 1;
                    ctx->shared->textures[lastTexId].target = GL_TEXTURE_2D;
                }
                if (lastTexId < IGFXGL_MAX_TEXTURES && p->boundTex[0] != lastTexId) {
                    p->boundTex[0] = lastTexId;
                    p->stateDirty = 1;
                }
            }
            if (aabbRes == -1) {
                p->statTrisCulled += quadCount * 2u;
                ctx->profAabbCulledCalls++;
                ctx->profAabbCulledPrims += quadCount * 2u;
            } else {
                p->statModeQuad += quadCount;
                ctx->profMatQuadsFast += quadCount;
                ctx->profSubpxCulled += quadCount * 2u;
            }
            return;
        }
        if (aabbRes > 0) {
            allInside = 1;
            ctx->profAabbAllInside++;
        }
    }
    {
        uint32_t miss = 0u;
        if (!p->lightingEnable) miss |= (1u << 0);
        if (p->directFb) miss |= (1u << 1);
        if (p->colorMaterialEnable) miss |= (1u << 2);
        if (p->lightModelLocalViewer) miss |= (1u << 3);
        if (!p->allLightsUnitNoSpot) miss |= (1u << 4);
        if (p->texGenS[0] || p->texGenT[0] || p->texGenS[1] || p->texGenT[1]) miss |= (1u << 5);
        if (!p->texIdentity[0]) miss |= (1u << 6);
        if (p->texEnable2D[1] || p->texEnable1D[1]) miss |= (1u << 7);
        if (p->polyModeFront != IGFXGL_FILL || p->polyModeBack != IGFXGL_FILL) miss |= (1u << 8);
        if (p->activeTmu != 0u) miss |= (1u << 9);
        if (texCount > IGFXGL_MAT_QUAD_MAX_TEX) miss |= (1u << 10);
        fastOk = (miss == 0u);
        if (!fastOk) ctx->profMatQuadsMissMask |= miss;
    }
    if (!fastOk) {
        igfxgl_replay_mat_quads_fallback(ctx, p, fb, quads, quadCount, matTable, matCount,
                                         texTable, texCount, lastTexId, hasLastTexBind);
        return;
    }

    origFront = p->matFront;
    origBack = p->matBack;
    origTex0 = p->boundTex[0];
    mapCount = (texTable && texCount > 0u) ? texCount : 1u;
    igfxgl_resolve_mat_quad_states(ctx, origTex0, texTable, texCount, stIdxMap);
    ctx->profMatQuadsFast += quadCount;

    if (p->lightingEnable) p->statSubLit++;
    if (p->texEnable2D[0] || p->texEnable1D[0] || p->texEnable2D[1] || p->texEnable1D[1]) p->statSubTex++;
    if (p->blendEnable) p->statSubBlend++;
    if (p->fogEnable) p->statSubFog++;
    if (quadCount * 4u > p->statMaxBatchVerts) p->statMaxBatchVerts = quadCount * 4u;
    p->statModeQuad += quadCount;

    while (offset < quadCount) {
        uint32_t chunk = quadCount - offset;
        int numSlices = 1, sl, overflow = 0;
        uint32_t per, sliceCap, totalOut = 0u;
        DWORD_PTR oldSse2Mask = 0;
        int savedSse2Use = 0;

        if (chunk > 16384u) chunk = 16384u;
        if (p->primCount + chunk * 2u + 4096u > IGFXGL_AUTO_FLUSH_PRIMS && p->primCount > 0u) {
            igfxgl_ctx_flush(ctx);
            igfxgl_pipeline_prepare_submit(p, fb);
            igfxgl_resolve_mat_quad_states(ctx, origTex0, texTable, texCount, stIdxMap);
        }

        if (g_mt.initialized && g_mt.numWorkers > 1 && chunk >= 64u) {
            numSlices = g_mt.numWorkers;
        }
        per = (chunk + (uint32_t)numSlices - 1u) / (uint32_t)numSlices;
        sliceCap = per * 2u + 256u;
        if (!igfxgl_pipeline_ensure_quad_scratch(p, sliceCap * (uint32_t)numSlices)) {
            if (p->boundTex[0] != origTex0) { p->boundTex[0] = origTex0; p->stateDirty = 1; }
            igfxgl_replay_mat_quads_fallback(ctx, p, fb, quads + offset, quadCount - offset,
                                             matTable, matCount, texTable, texCount,
                                             lastTexId, hasLastTexBind);
            return;
        }

        {
            int slice0Direct = 0;
            uint32_t base0 = p->primCount;
            if (base0 + sliceCap * (uint32_t)numSlices <= IGFXGL_AUTO_FLUSH_PRIMS &&
                igfxgl_pipeline_ensure_prims(p, base0 + sliceCap)) {
                slice0Direct = 1;
            }
            for (sl = 0; sl < numSlices; sl++) {
                IGFXGL_QUAD_SLICE_OUT *so = &g_mt.sliceQuadOut[sl];
                if (sl == 0 && slice0Direct) {
                    so->prims = p->prims + base0;
                    so->bounds = p->primBounds + base0;
                } else {
                    so->prims = p->quadScratchPrims + (size_t)sl * (size_t)sliceCap;
                    so->bounds = p->quadScratchBounds + (size_t)sl * (size_t)sliceCap;
                }
                so->cap = sliceCap;
                so->count = 0u;
                so->culled = 0u;
                so->subpxCulled = 0u;
                so->areaSum = 0u;
                so->blendArea = 0u;
                so->minY = 32767;
                so->maxY = 0;
                so->overflow = 0;
            }

        igfxgl_sse2_enter(p, fb, &oldSse2Mask, &savedSse2Use);
        if (numSlices <= 1) {
            g_mt.sliceQuadStart[0] = offset;
            g_mt.sliceQuadCount[0] = chunk;
            if (fb->useSse2) {
                igfxgl_submit_mat_quads_range_sse2(p, fb, stIdxMap, &origFront, matTable,
                                                   quads, offset, chunk, allInside, &g_mt.sliceQuadOut[0]);
            } else {
                igfxgl_submit_mat_quads_range(p, fb, stIdxMap, &origFront, matTable,
                                              quads, offset, chunk, allInside, &g_mt.sliceQuadOut[0]);
            }
        } else {
            uint32_t cur = offset;
            int i;
            EnterCriticalSection(&g_mt.cs);
            for (sl = 0; sl < numSlices; sl++) {
                uint32_t rem = (offset + chunk > cur) ? (offset + chunk - cur) : 0u;
                uint32_t cnt = (rem > per) ? per : rem;
                g_mt.sliceQuadStart[sl] = cur;
                g_mt.sliceQuadCount[sl] = cnt;
                cur += cnt;
            }
            g_mt.jobKind = IGFXGL_JOB_SUBMIT_MAT_QUADS;
            g_mt.pipe = p;
            g_mt.fb = fb;
            g_mt.mqQuads = quads;
            g_mt.mqMatTable = matTable;
            g_mt.mqBaseMat = origFront;
            g_mt.mqStIdxMap = stIdxMap;
            g_mt.mqAllInside = allInside;
            (void)i;
            igfxgl_mt_wake_workers(numSlices);
            igfxgl_run_mat_quads_slice(0);
            igfxgl_mt_wait_workers();
            g_mt.mqQuads = NULL;
            g_mt.mqMatTable = NULL;
            g_mt.mqStIdxMap = NULL;
            g_mt.pipe = NULL;
            g_mt.fb = NULL;
            LeaveCriticalSection(&g_mt.cs);
        }
        igfxgl_sse2_leave(p, fb, oldSse2Mask, savedSse2Use);

        for (sl = 0; sl < numSlices; sl++) {
            const IGFXGL_QUAD_SLICE_OUT *so = &g_mt.sliceQuadOut[sl];
            if (so->overflow) { overflow = 1; break; }
            totalOut += so->count;
        }
        if (overflow) {
            if (p->boundTex[0] != origTex0) { p->boundTex[0] = origTex0; p->stateDirty = 1; }
            igfxgl_replay_mat_quads_fallback(ctx, p, fb, quads + offset, quadCount - offset,
                                             matTable, matCount, texTable, texCount,
                                             lastTexId, hasLastTexBind);
            return;
        }
        if (totalOut > 0u) {
            if (!slice0Direct && p->primCount + totalOut > IGFXGL_AUTO_FLUSH_PRIMS && p->primCount > 0u) {
                uint32_t oldMap[IGFXGL_MAT_QUAD_MAX_TEX];
                uint32_t s2, ti;
                for (ti = 0u; ti < mapCount; ti++) oldMap[ti] = stIdxMap[ti];
                igfxgl_ctx_flush(ctx);
                igfxgl_pipeline_prepare_submit(p, fb);
                igfxgl_resolve_mat_quad_states(ctx, origTex0, texTable, texCount, stIdxMap);
                for (sl = 0; sl < numSlices; sl++) {
                    IGFXGL_QUAD_SLICE_OUT *so = &g_mt.sliceQuadOut[sl];
                    for (s2 = 0u; s2 < so->count; s2++) {
                        uint32_t os = so->prims[s2].stateIdx;
                        for (ti = 0u; ti < mapCount; ti++) {
                            if (os == oldMap[ti]) {
                                so->prims[s2].stateIdx = stIdxMap[ti];
                                break;
                            }
                        }
                    }
                }
            }
            if (!igfxgl_pipeline_ensure_prims(p, p->primCount + totalOut)) {
                if (p->boundTex[0] != origTex0) { p->boundTex[0] = origTex0; p->stateDirty = 1; }
                igfxgl_replay_mat_quads_fallback(ctx, p, fb, quads + offset, quadCount - offset,
                                                 matTable, matCount, texTable, texCount,
                                                 lastTexId, hasLastTexBind);
                return;
            }
            for (sl = 0; sl < numSlices; sl++) {
                const IGFXGL_QUAD_SLICE_OUT *so = &g_mt.sliceQuadOut[sl];
                if (so->count > 0u) {
                    uint32_t base = p->primCount;
                    if (!(sl == 0 && slice0Direct)) {
                        mt_copy_bytes(p->prims + base, so->prims,
                                      (size_t)so->count * sizeof(IGFXGL_PRIM));
                        mt_copy_bytes(p->primBounds + base, so->bounds,
                                      (size_t)so->count * sizeof(uint32_t));
                    }
                    p->primCount = base + so->count;
                    if (so->minY < p->batchMinY) p->batchMinY = so->minY;
                    if (so->maxY > p->batchMaxY) p->batchMaxY = so->maxY;
                    p->statTriAreaSum += so->areaSum;
                    p->statTriBlendArea += so->blendArea;
                }
                p->statTrisCulled += so->culled;
                ctx->profSubpxCulled += so->subpxCulled;
            }
            p->statKindTri += totalOut;
            p->statTrisQueued += totalOut;
            igfxgl_pipeline_stat_tri_batch(p, stIdxMap[0], totalOut);
        } else {
            for (sl = 0; sl < numSlices; sl++) {
                p->statTrisCulled += g_mt.sliceQuadOut[sl].culled;
                ctx->profSubpxCulled += g_mt.sliceQuadOut[sl].subpxCulled;
            }
        }
        }
        offset += chunk;
    }
    p->stateTriClusters = NULL;
    p->stateTriClusterCount = 0u;

    p->matFront = origFront;
    p->matBack = origBack;
    if (matTable) {
        igfxgl_apply_mat_entry(&p->matFront, &matTable[matCount]);
        igfxgl_apply_mat_entry(&p->matBack, &matTable[matCount + 1u]);
    }
    p->lightsDirty = 1;
    {
        uint32_t finalTex = hasLastTexBind ? lastTexId : origTex0;
        if (finalTex > 0u && finalTex < IGFXGL_MAX_TEXTURES && hasLastTexBind && ctx->shared &&
            !ctx->shared->textures[finalTex].inUse) {
            ctx->shared->textures[finalTex].inUse = 1;
            ctx->shared->textures[finalTex].target = GL_TEXTURE_2D;
        }
        if (finalTex < IGFXGL_MAX_TEXTURES && p->boundTex[0] != finalTex) {
            p->boundTex[0] = finalTex;
            p->stateDirty = 1;
        }
    }
}

static void igfxgl_apply_tri_state_to_pipe(
    IGFXGL_CTX                *ctx,
    uint32_t                   origTex0,
    int                        origBlend,
    int                        origCull,
    int                        origTex2D,
    uint32_t                   origShade,
    const IGFXGL_DL_TRI_STATE *st)
{
    IGFXGL_PIPELINE *p = &ctx->pipeline;
    uint32_t tid = (st->texId == 0xFFFFFFFFu) ? origTex0 : st->texId;
    int nb = (st->blend == 2u) ? 1 : ((st->blend == 1u) ? 0 : origBlend);
    int nc = (st->cull  == 2u) ? 1 : ((st->cull  == 1u) ? 0 : origCull);
    int nt = (st->tex2D == 2u) ? 1 : ((st->tex2D == 1u) ? 0 : origTex2D);
    uint32_t ns = (st->shade == 1u) ? IGFXGL_FLAT : ((st->shade == 2u) ? IGFXGL_SMOOTH : origShade);
    if (st->texId != 0xFFFFFFFFu && tid > 0u && tid < IGFXGL_MAX_TEXTURES &&
        ctx->shared && !ctx->shared->textures[tid].inUse) {
        ctx->shared->textures[tid].inUse = 1;
        ctx->shared->textures[tid].target = GL_TEXTURE_2D;
    }
    if (tid < IGFXGL_MAX_TEXTURES && p->boundTex[0] != tid) {
        p->boundTex[0] = tid; p->stateDirty = 1;
    }
    if (p->blendEnable != nb) { p->blendEnable = nb; p->stateDirty = 1; }
    if (p->cullFace != nc) { p->cullFace = nc; }
    if (p->texEnable2D[0] != nt) { p->texEnable2D[0] = nt; p->stateDirty = 1; }
    if (p->shadeModel != ns) { p->shadeModel = ns; p->stateDirty = 1; }
}

static void igfxgl_resolve_state_tris(
    IGFXGL_CTX                *ctx,
    uint32_t                   origTex0,
    int                        origBlend,
    int                        origCull,
    int                        origTex2D,
    uint32_t                   origShade,
    const IGFXGL_DL_TRI_STATE *stateTable,
    uint32_t                   stateCount,
    IGFXGL_RESOLVED_TRI_STATE *outRes)
{
    IGFXGL_PIPELINE *p = &ctx->pipeline;
    uint32_t si;
    for (si = 0u; si < stateCount; si++) {
        igfxgl_apply_tri_state_to_pipe(ctx, origTex0, origBlend, origCull, origTex2D, origShade,
                                       &stateTable[si]);
        outRes[si].stIdx = igfxgl_pipeline_ensure_state(p);
        outRes[si].isFlat = (uint8_t)(p->shadeModel == IGFXGL_FLAT);
        outRes[si].cullFace = (uint8_t)(p->cullFace != 0);
        outRes[si].doTex0 = (uint8_t)(p->texEnable2D[0] || p->texEnable1D[0]);
        outRes[si].isBlend = (uint8_t)(p->blendEnable != 0);
    }
}

static __attribute__((noinline)) void igfxgl_flush_remap_state_tris(
    IGFXGL_CTX                *ctx,
    uint32_t                   origTex0,
    int                        origBlend,
    int                        origCull,
    int                        origTex2D,
    uint32_t                   origShade,
    const IGFXGL_DL_TRI_STATE *stateTable,
    uint32_t                   stateCount,
    IGFXGL_RESOLVED_TRI_STATE *resStates,
    int                        numSlices)
{
    uint32_t oldIdx[IGFXGL_STATE_TRI_MAX_STATES];
    uint32_t si, s2;
    int sl;
    for (si = 0u; si < stateCount; si++) oldIdx[si] = resStates[si].stIdx;
    igfxgl_ctx_flush(ctx);
    igfxgl_pipeline_prepare_submit(&ctx->pipeline, &ctx->fb);
    igfxgl_resolve_state_tris(ctx, origTex0, origBlend, origCull, origTex2D, origShade,
                              stateTable, stateCount, resStates);
    for (sl = 0; sl < numSlices; sl++) {
        IGFXGL_QUAD_SLICE_OUT *so = &g_mt.sliceQuadOut[sl];
        for (s2 = 0u; s2 < so->count; s2++) {
            uint32_t os = so->prims[s2].stateIdx;
            for (si = 0u; si < stateCount; si++) {
                if (os == oldIdx[si]) {
                    so->prims[s2].stateIdx = resStates[si].stIdx;
                    break;
                }
            }
        }
    }
}

static void igfxgl_restore_tri_pipe_state(
    IGFXGL_PIPELINE *p,
    uint32_t origTex0, int origBlend, int origCull, int origTex2D, uint32_t origShade)
{
    if (p->boundTex[0] != origTex0) { p->boundTex[0] = origTex0; p->stateDirty = 1; }
    if (p->blendEnable != origBlend) { p->blendEnable = origBlend; p->stateDirty = 1; }
    if (p->cullFace != origCull) { p->cullFace = origCull; }
    if (p->texEnable2D[0] != origTex2D) { p->texEnable2D[0] = origTex2D; p->stateDirty = 1; }
    if (p->shadeModel != origShade) { p->shadeModel = origShade; p->stateDirty = 1; }
}

static void igfxgl_replay_state_tris_fallback(
    IGFXGL_CTX                *ctx,
    IGFXGL_PIPELINE           *p,
    IGFXGL_FB                 *fb,
    const IGFXGL_DL_STATE_TRI *tris,
    uint32_t                   triCount,
    const IGFXGL_DL_MAT_ENTRY *matTable,
    uint32_t                   matCount,
    const IGFXGL_DL_TRI_STATE *stateTable,
    uint32_t                   stateCount)
{
    IGFXGL_MATERIAL origFront = p->matFront;
    IGFXGL_MATERIAL origBack = p->matBack;
    uint32_t origTex0 = p->boundTex[0];
    int origBlend = p->blendEnable;
    int origCull = p->cullFace;
    int origTex2D = p->texEnable2D[0];
    uint32_t origShade = p->shadeModel;
    uint32_t lastMat = 0xFFFFFFFFu, lastSlot = 0xFFFFFFFFu, ti;
    const float inv255 = 1.0f / 255.0f;

    ctx->profStateTrisFallback += triCount;
    for (ti = 0u; ti < triCount; ti++) {
        const IGFXGL_DL_STATE_TRI *t = &tris[ti];
        IGFXGL_VERT v[3];
        int k;
        if (stateTable && (uint32_t)t->stSlot < stateCount && (uint32_t)t->stSlot != lastSlot) {
            igfxgl_apply_tri_state_to_pipe(ctx, origTex0, origBlend, origCull, origTex2D, origShade,
                                           &stateTable[t->stSlot]);
            lastSlot = (uint32_t)t->stSlot;
        }
        if (t->matIdx != lastMat && matTable) {
            p->matFront = origFront;
            igfxgl_apply_mat_entry(&p->matFront, &matTable[t->matIdx]);
            p->lightsDirty = 1;
            lastMat = t->matIdx;
        }
        for (k = 0; k < 3; k++) {
            const IGFXGL_DL_QUAD_VERT *sv = &t->v[k];
            v[k].pos[0] = sv->x; v[k].pos[1] = sv->y; v[k].pos[2] = sv->z; v[k].pos[3] = 1.0f;
            v[k].normal[0] = sv->nx; v[k].normal[1] = sv->ny; v[k].normal[2] = sv->nz;
            v[k].color[0] = (float)((sv->color >> 16) & 0xFFu) * inv255;
            v[k].color[1] = (float)((sv->color >>  8) & 0xFFu) * inv255;
            v[k].color[2] = (float)( sv->color        & 0xFFu) * inv255;
            v[k].color[3] = (float)((sv->color >> 24) & 0xFFu) * inv255;
            v[k].tex[0][0] = sv->s; v[k].tex[0][1] = sv->t; v[k].tex[0][2] = 0.0f; v[k].tex[0][3] = 1.0f;
            v[k].tex[1][0] = 0.0f; v[k].tex[1][1] = 0.0f; v[k].tex[1][2] = 0.0f; v[k].tex[1][3] = 1.0f;
        }
        igfxgl_pipeline_submit_prim(p, fb, IGFXGL_TRIANGLES, v, 3u);
    }
    p->matFront = origFront;
    p->matBack = origBack;
    if (matTable) {
        igfxgl_apply_mat_entry(&p->matFront, &matTable[matCount]);
        igfxgl_apply_mat_entry(&p->matBack, &matTable[matCount + 1u]);
    }
    p->lightsDirty = 1;
    if (stateTable) {
        igfxgl_apply_tri_state_to_pipe(ctx, origTex0, origBlend, origCull, origTex2D, origShade,
                                       &stateTable[stateCount]);
    } else {
        igfxgl_restore_tri_pipe_state(p, origTex0, origBlend, origCull, origTex2D, origShade);
    }
}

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
    const float                *bboxMax)
{
    IGFXGL_PIPELINE *p;
    IGFXGL_FB *fb;
    IGFXGL_MATERIAL origFront, origBack;
    uint32_t origTex0, origShade;
    int origBlend, origCull, origTex2D;
    IGFXGL_RESOLVED_TRI_STATE resStates[IGFXGL_STATE_TRI_MAX_STATES];
    uint32_t offset = 0u, miss = 0u;
    int anyTex = 0, anyBlend = 0, allInside = 0, useUniquePos = 0;
    uint32_t si;

    if (!ctx || !tris || triCount == 0u) return;
    p = &ctx->pipeline;
    fb = &ctx->fb;
    if (fb->width <= 0 || fb->height <= 0) return;
    if (p->deferLineCmdCount > 0u) {
        igfxgl_mt_flush_deferred_lines(ctx);
    }

    igfxgl_pipeline_prepare_submit(p, fb);
    if (bboxMin && bboxMax && stateTable && stateCount <= IGFXGL_STATE_TRI_MAX_STATES) {
        int allowSubpx = (p->polyModeFront == IGFXGL_FILL && p->polyModeBack == IGFXGL_FILL);
        int aabbRes = igfxgl_test_aabb_frustum_screen(p, fb, bboxMin, bboxMax, allowSubpx);
        if (aabbRes < 0) {
            if (matTable) {
                igfxgl_apply_mat_entry(&p->matFront, &matTable[matCount]);
                igfxgl_apply_mat_entry(&p->matBack, &matTable[matCount + 1u]);
            }
            p->lightsDirty = 1;
            igfxgl_apply_tri_state_to_pipe(ctx, p->boundTex[0], p->blendEnable, p->cullFace,
                                           p->texEnable2D[0], p->shadeModel,
                                           &stateTable[stateCount]);
            if (aabbRes == -1) {
                p->statTrisCulled += triCount;
                ctx->profAabbCulledCalls++;
                ctx->profAabbCulledPrims += triCount;
            } else {
                p->statModeTri += triCount;
                ctx->profStateTrisFast += triCount;
                ctx->profSubpxCulled += triCount;
            }
            return;
        }
        if (aabbRes > 0) {
            allInside = 1;
            ctx->profAabbAllInside++;
        }
    }
    if (!p->lightingEnable) miss |= (1u << 0);
    if (p->directFb) miss |= (1u << 1);
    if (p->colorMaterialEnable) miss |= (1u << 2);
    if (p->lightModelLocalViewer) miss |= (1u << 3);
    if (!p->allLightsUnitNoSpot) miss |= (1u << 4);
    if (p->texGenS[0] || p->texGenT[0] || p->texGenS[1] || p->texGenT[1]) miss |= (1u << 5);
    if (!p->texIdentity[0]) miss |= (1u << 6);
    if (p->texEnable2D[1] || p->texEnable1D[1]) miss |= (1u << 7);
    if (p->polyModeFront != IGFXGL_FILL || p->polyModeBack != IGFXGL_FILL) miss |= (1u << 8);
    if (p->activeTmu != 0u) miss |= (1u << 9);
    if (p->texEnable1D[0]) miss |= (1u << 10);
    if (!stateTable || stateCount == 0u || stateCount > IGFXGL_STATE_TRI_MAX_STATES) miss |= (1u << 11);
    if (miss != 0u) {
        ctx->profStateTrisMissMask |= miss;
        igfxgl_replay_state_tris_fallback(ctx, p, fb, tris, triCount, matTable, matCount,
                                          stateTable, stateCount);
        return;
    }

    origFront = p->matFront;
    origBack = p->matBack;
    origTex0 = p->boundTex[0];
    origBlend = p->blendEnable;
    origCull = p->cullFace;
    origTex2D = p->texEnable2D[0];
    origShade = p->shadeModel;

    igfxgl_resolve_state_tris(ctx, origTex0, origBlend, origCull, origTex2D, origShade,
                              stateTable, stateCount, resStates);
    for (si = 0u; si < stateCount; si++) {
        if (resStates[si].doTex0) anyTex = 1;
        if (resStates[si].isBlend) anyBlend = 1;
    }
    ctx->profStateTrisFast += triCount;

    if (p->lightingEnable) p->statSubLit++;
    if (anyTex) p->statSubTex++;
    if (anyBlend) p->statSubBlend++;
    if (p->fogEnable) p->statSubFog++;
    if (triCount * 3u > p->statMaxBatchVerts) p->statMaxBatchVerts = triCount * 3u;
    p->statModeTri += triCount;

    if (uniquePos && uniquePosCount > 0u && igfxgl_pipeline_ensure_xform_pos(p, uniquePosCount)) {
        DWORD_PTR oldPosMask = 0;
        int savedPosUse = 0, pSlices = 1;
        uint64_t pt0 = ctx->enableProfile ? gl_rdtsc() : 0u;
        if (g_mt.initialized && g_mt.numWorkers > 1 && uniquePosCount >= 256u) {
            pSlices = g_mt.numWorkers;
        }
        igfxgl_sse2_enter(p, fb, &oldPosMask, &savedPosUse);
        if (pSlices <= 1) {
            if (fb->useAvx2) {
                igfxgl_xform_tri_pos_range_avx2(p, fb, uniquePos, 0u, uniquePosCount, allInside, p->xformPos, p->xformBox);
            } else if (fb->useSse41) {
                igfxgl_xform_tri_pos_range_sse41(p, fb, uniquePos, 0u, uniquePosCount, allInside, p->xformPos, p->xformBox);
            } else if (fb->useSse2) {
                igfxgl_xform_tri_pos_range_sse2(p, fb, uniquePos, 0u, uniquePosCount, allInside, p->xformPos, p->xformBox);
            } else {
                igfxgl_xform_tri_pos_range(p, fb, uniquePos, 0u, uniquePosCount, allInside, p->xformPos, p->xformBox);
            }
        } else {
            uint32_t base = uniquePosCount / (uint32_t)pSlices;
            uint32_t rem = uniquePosCount % (uint32_t)pSlices;
            uint32_t cur = 0u;
            int sl;
            EnterCriticalSection(&g_mt.cs);
            for (sl = 0; sl < pSlices; sl++) {
                uint32_t cnt = base + (((uint32_t)sl < rem) ? 1u : 0u);
                g_mt.slicePosStart[sl] = cur;
                g_mt.slicePosCount[sl] = cnt;
                cur += cnt;
            }
            g_mt.jobKind = IGFXGL_JOB_XFORM_TRI_POS;
            g_mt.pipe = p;
            g_mt.fb = fb;
            g_mt.stUniquePos = uniquePos;
            g_mt.stPosAllInside = allInside;
            igfxgl_mt_wake_workers(pSlices);
            igfxgl_run_xform_tri_pos_slice(0);
            igfxgl_mt_wait_workers();
            g_mt.stUniquePos = NULL;
            g_mt.pipe = NULL;
            g_mt.fb = NULL;
            LeaveCriticalSection(&g_mt.cs);
        }
        igfxgl_sse2_leave(p, fb, oldPosMask, savedPosUse);
        if (ctx->enableProfile) ctx->profTscStatePosXform += (gl_rdtsc() - pt0);
        ctx->profStatePosUnique += uniquePosCount;
        useUniquePos = 1;
    }

    while (offset < triCount) {
        uint32_t chunk = triCount - offset;
        int numSlices = 1, sl, overflow = 0;
        uint32_t per, sliceCap, totalOut = 0u;
        DWORD_PTR oldSse2Mask = 0;
        int savedSse2Use = 0;

        if (chunk > 16384u) chunk = 16384u;
        if (p->primCount + chunk + 4096u > IGFXGL_AUTO_FLUSH_PRIMS && p->primCount > 0u) {
            igfxgl_ctx_flush(ctx);
            igfxgl_pipeline_prepare_submit(p, fb);
            igfxgl_resolve_state_tris(ctx, origTex0, origBlend, origCull, origTex2D, origShade,
                                      stateTable, stateCount, resStates);
        }

        if (g_mt.initialized && g_mt.numWorkers > 1 && chunk >= 128u) {
            numSlices = g_mt.numWorkers;
        }
        per = (chunk + (uint32_t)numSlices - 1u) / (uint32_t)numSlices;
        if (numSlices > 1) {
            per = (per + (IGFXGL_TRI_CLUSTER_SIZE - 1u)) & ~(IGFXGL_TRI_CLUSTER_SIZE - 1u);
        }
        sliceCap = per + 2048u;
        if (!igfxgl_pipeline_ensure_quad_scratch(p, sliceCap * (uint32_t)numSlices)) {
            p->stateTriClusters = NULL;
            p->stateTriClusterCount = 0u;
            igfxgl_restore_tri_pipe_state(p, origTex0, origBlend, origCull, origTex2D, origShade);
            igfxgl_replay_state_tris_fallback(ctx, p, fb, tris + offset, triCount - offset,
                                              matTable, matCount, stateTable, stateCount);
            return;
        }
        p->stateTriClusters = clusters;
        p->stateTriClusterCount = clusters ? clusterCount : 0u;

        {
            int slice0Direct = 0;
            uint32_t base0 = p->primCount;
            if (base0 + sliceCap * (uint32_t)numSlices <= IGFXGL_AUTO_FLUSH_PRIMS &&
                igfxgl_pipeline_ensure_prims(p, base0 + sliceCap)) {
                slice0Direct = 1;
            }
            for (sl = 0; sl < numSlices; sl++) {
                IGFXGL_QUAD_SLICE_OUT *so = &g_mt.sliceQuadOut[sl];
                if (sl == 0 && slice0Direct) {
                    so->prims = p->prims + base0;
                    so->bounds = p->primBounds + base0;
                } else {
                    so->prims = p->quadScratchPrims + (size_t)sl * (size_t)sliceCap;
                    so->bounds = p->quadScratchBounds + (size_t)sl * (size_t)sliceCap;
                }
                so->cap = sliceCap;
                so->count = 0u;
                so->culled = 0u;
                so->subpxCulled = 0u;
                so->areaSum = 0u;
                so->blendArea = 0u;
                so->minY = 32767;
                so->maxY = 0;
                so->overflow = 0;
            }

        igfxgl_sse2_enter(p, fb, &oldSse2Mask, &savedSse2Use);
        if (numSlices <= 1) {
            const IGFXGL_XFORM_POS *xp = useUniquePos ? p->xformPos : NULL;
            const IGFXGL_XFORM_BOX *xb = useUniquePos ? p->xformBox : NULL;
            if (fb->useSse2) {
                igfxgl_submit_state_tris_range_sse2(p, fb, resStates, &origFront, matTable,
                                                    tris, triIdx, triIdx8, xp, xb, offset, chunk, allInside, &g_mt.sliceQuadOut[0]);
            } else {
                igfxgl_submit_state_tris_range(p, fb, resStates, &origFront, matTable,
                                               tris, triIdx, triIdx8, xp, xb, offset, chunk, allInside, &g_mt.sliceQuadOut[0]);
            }
        } else {
            uint32_t cur = offset;
            int i;
            EnterCriticalSection(&g_mt.cs);
            for (sl = 0; sl < numSlices; sl++) {
                uint32_t rem = (offset + chunk > cur) ? (offset + chunk - cur) : 0u;
                uint32_t cnt = (rem > per) ? per : rem;
                g_mt.sliceStTriStart[sl] = cur;
                g_mt.sliceStTriCount[sl] = cnt;
                cur += cnt;
            }
            g_mt.jobKind = IGFXGL_JOB_SUBMIT_STATE_TRIS;
            g_mt.pipe = p;
            g_mt.fb = fb;
            g_mt.stTris = tris;
            g_mt.stTriIdx = triIdx;
            g_mt.stTriIdx8 = triIdx8;
            g_mt.stMatTable = matTable;
            g_mt.stBaseMat = origFront;
            g_mt.stResStates = resStates;
            g_mt.stUniquePos = useUniquePos ? uniquePos : NULL;
            g_mt.stAllInside = allInside;
            (void)i;
            igfxgl_mt_wake_workers(numSlices);
            igfxgl_run_state_tris_slice(0);
            igfxgl_mt_wait_workers();
            g_mt.stTris = NULL;
            g_mt.stTriIdx = NULL;
            g_mt.stTriIdx8 = NULL;
            g_mt.stMatTable = NULL;
            g_mt.stResStates = NULL;
            g_mt.stUniquePos = NULL;
            g_mt.pipe = NULL;
            g_mt.fb = NULL;
            LeaveCriticalSection(&g_mt.cs);
        }
        igfxgl_sse2_leave(p, fb, oldSse2Mask, savedSse2Use);

        for (sl = 0; sl < numSlices; sl++) {
            const IGFXGL_QUAD_SLICE_OUT *so = &g_mt.sliceQuadOut[sl];
            if (so->overflow) { overflow = 1; break; }
            totalOut += so->count;
        }
        if (overflow) {
            p->stateTriClusters = NULL;
            p->stateTriClusterCount = 0u;
            igfxgl_restore_tri_pipe_state(p, origTex0, origBlend, origCull, origTex2D, origShade);
            igfxgl_replay_state_tris_fallback(ctx, p, fb, tris + offset, triCount - offset,
                                              matTable, matCount, stateTable, stateCount);
            return;
        }
        if (totalOut > 0u) {
            if (!slice0Direct && p->primCount + totalOut > IGFXGL_AUTO_FLUSH_PRIMS && p->primCount > 0u) {
                igfxgl_flush_remap_state_tris(ctx, origTex0, origBlend, origCull, origTex2D, origShade,
                                              stateTable, stateCount, resStates, numSlices);
            }
            if (!igfxgl_pipeline_ensure_prims(p, p->primCount + totalOut)) {
                p->stateTriClusters = NULL;
                p->stateTriClusterCount = 0u;
                igfxgl_restore_tri_pipe_state(p, origTex0, origBlend, origCull, origTex2D, origShade);
                igfxgl_replay_state_tris_fallback(ctx, p, fb, tris + offset, triCount - offset,
                                                  matTable, matCount, stateTable, stateCount);
                return;
            }
            for (sl = 0; sl < numSlices; sl++) {
                const IGFXGL_QUAD_SLICE_OUT *so = &g_mt.sliceQuadOut[sl];
                if (so->count > 0u) {
                    uint32_t base = p->primCount;
                    if (!(sl == 0 && slice0Direct)) {
                        mt_copy_bytes(p->prims + base, so->prims,
                                      (size_t)so->count * sizeof(IGFXGL_PRIM));
                        mt_copy_bytes(p->primBounds + base, so->bounds,
                                      (size_t)so->count * sizeof(uint32_t));
                    }
                    p->primCount = base + so->count;
                    if (so->minY < p->batchMinY) p->batchMinY = so->minY;
                    if (so->maxY > p->batchMaxY) p->batchMaxY = so->maxY;
                    p->statTriAreaSum += so->areaSum;
                    p->statTriBlendArea += so->blendArea;
                }
                p->statTrisCulled += so->culled;
                ctx->profSubpxCulled += so->subpxCulled;
            }
            p->statKindTri += totalOut;
            p->statTrisQueued += totalOut;
            igfxgl_pipeline_stat_tri_batch(p, resStates[0].stIdx, totalOut);
        } else {
            for (sl = 0; sl < numSlices; sl++) {
                p->statTrisCulled += g_mt.sliceQuadOut[sl].culled;
                ctx->profSubpxCulled += g_mt.sliceQuadOut[sl].subpxCulled;
            }
        }
        }
        offset += chunk;
    }
    p->stateTriClusters = NULL;
    p->stateTriClusterCount = 0u;

    p->matFront = origFront;
    p->matBack = origBack;
    if (matTable) {
        igfxgl_apply_mat_entry(&p->matFront, &matTable[matCount]);
        igfxgl_apply_mat_entry(&p->matBack, &matTable[matCount + 1u]);
    }
    p->lightsDirty = 1;
    igfxgl_apply_tri_state_to_pipe(ctx, origTex0, origBlend, origCull, origTex2D, origShade,
                                   &stateTable[stateCount]);
}
