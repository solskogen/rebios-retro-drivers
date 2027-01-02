/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * igfxgl_icd.c - Windows NT 4.0 OpenGL 1.1+ Installable Client Driver Entry Points
 *
 * Pure freestanding Win32 user-mode DLL (subsystem:windows:4.0, zero CRT).
 * Imports strictly kernel32.dll, gdi32.dll, user32.dll.
 * Exports all 18 NT 4.0 opengl32.dll ICD entry points.
 *
 * Presentation path: SetDIBitsToDevice(hdc, ..., BI_RGB, 32bpp top-down BGRA)
 * hits igfxnt4d.dll's nt4_fast_copy32() directly in WB RAM -> write-only WC VRAM
 * with full window clipping and zero format conversion.
 */
#include "igfxgl_icd.h"
#include "igfxgl_math.h"
#ifdef WIN98
#include "3d_accel.h"
#endif

#define IGFXGL_MAX_CTX 32

static CRITICAL_SECTION g_icdCs;
static DWORD            g_tlsIdx = TLS_OUT_OF_INDEXES;
static IGFXGL_CTX      *g_ctxs[IGFXGL_MAX_CTX];
static void (APIENTRY  *g_pfnSetCurrentValue)(PVOID) = NULL;
static PVOID (APIENTRY *g_pfnGetCurrentValue)(void) = NULL;
static int              g_tableInit = 0;
static volatile int     g_exitInProgress = 0;

static int icd_probe_os_avx2_safe(void);

#ifdef WIN98
static HANDLE   g_hVxd98     = INVALID_HANDLE_VALUE;
static FBHDA_t *g_hda98      = NULL;
static int      g_vxd98Tried = 0;

static FBHDA_t *icd_win98_get_hda(void) {
    FBHDA_t *hda;
    igfxgl_set_os_avx2_enabled(icd_probe_os_avx2_safe());

    EnterCriticalSection(&g_icdCs);
    if (!g_vxd98Tried) {
        HANDLE h = CreateFileA("\\\\.\\IGFX98", 0, 0, NULL, 0, 0, NULL);
        g_vxd98Tried = 1;
        if (h == INVALID_HANDLE_VALUE) {
            h = CreateFileA("\\\\.\\igfx98.vxd", 0, 0, NULL, OPEN_EXISTING, 0, NULL);
        }
        if (h != INVALID_HANDLE_VALUE) {
            DWORD hdaPtr = 0u, ret = 0u;
            if (DeviceIoControl(h, OP_FBHDA_SETUP, NULL, 0,
                                &hdaPtr, sizeof(hdaPtr), &ret, NULL) &&
                hdaPtr != 0u) {
                g_hVxd98 = h;
                g_hda98  = (FBHDA_t *)(ULONG_PTR)hdaPtr;
            } else {
                CloseHandle(h);
            }
        }
    }
    hda = g_hda98;
    LeaveCriticalSection(&g_icdCs);
    return hda;
}

static __inline void icd_win98_copy_dwords(uint32_t *dst, const uint32_t *src, uint32_t count) {
    if (count == 0u) return;
    __asm__ __volatile__(
        "cld\n\t"
        "rep movsl"
        : "+D"(dst), "+S"(src), "+c"(count)
        :
        : "memory", "cc");
}

static void icd_win98_flush_rect(int32_t sx0, int32_t sy0, int32_t sx1, int32_t sy1) {
    FBHDA_t *hda = g_hda98;
    HANDLE hVxd = g_hVxd98;
    DWORD rect5[5];
    DWORD ret = 0u;
    int32_t scrW, scrH;
    if (!hda || hVxd == INVALID_HANDLE_VALUE) return;
    scrW = (int32_t)hda->width;
    scrH = (int32_t)hda->height;
    if (sx0 < 0) sx0 = 0;
    if (sy0 < 0) sy0 = 0;
    if (sx1 > scrW) sx1 = scrW;
    if (sy1 > scrH) sy1 = scrH;
    if (sx0 >= sx1 || sy0 >= sy1) return;
    rect5[0] = (DWORD)sx0;
    rect5[1] = (DWORD)sy0;
    rect5[2] = (DWORD)sx1;
    rect5[3] = (DWORD)sy1;
    rect5[4] = 1u; /* immediate WRAM -> WC VRAM flush */
    DeviceIoControl(hVxd, OP_FBHDA_ACCESS_RECT, rect5, sizeof(rect5), NULL, 0, &ret, NULL);
}

/* Direct 32-bit flat WRAM -> WC VRAM presentation bypassing 16-bit GDI.EXE /
 * Win16Mutex / DIBENG 64 KiB selector tiling whenever the DC's visible clip
 * region is SIMPLEREGION on a 32bpp primary surface. */
static int icd_win98_present_direct(IGFXGL_CTX *ctx, HDC hdc) {
    FBHDA_t *hda = g_hda98;
    HWND hwnd;
    POINT ptCli, ptDc;
    RECT clipRc;
    int clipKind;
    int32_t scrW, scrH, cx0, cy0, cx1, cy1, sx0, sy0, rows, y;
    uint32_t dstPitch, surfOff, rowDwords;
    uint8_t *dstBase;
    const uint32_t *srcRow;

    if (!hda || g_hVxd98 == INVALID_HANDLE_VALUE || !hda->vram_pm32 ||
        hda->bpp != 32u || (hda->flags & FB_ACCEL_VMSVGA3D) != 0u) {
        return 0;
    }
    scrW = (int32_t)hda->width;
    scrH = (int32_t)hda->height;
    dstPitch = (uint32_t)hda->pitch;
    surfOff = (uint32_t)hda->surface;
    if (scrW <= 0 || scrH <= 0 || dstPitch < (uint32_t)scrW * 4u) {
        return 0;
    }
    if ((uint64_t)surfOff + (uint64_t)(uint32_t)scrH * (uint64_t)dstPitch >
        (uint64_t)hda->vram_size_virt) {
        return 0;
    }
    hwnd = WindowFromDC(hdc);
    if (!hwnd || !IsWindowVisible(hwnd) || IsIconic(hwnd)) {
        return 0;
    }
    if (GetMapMode(hdc) != MM_TEXT) {
        return 0;
    }
    ptCli.x = 0; ptCli.y = 0;
    ptDc.x = 0;  ptDc.y = 0;
    if (!ClientToScreen(hwnd, &ptCli) || !GetDCOrgEx(hdc, &ptDc) ||
        ptCli.x != ptDc.x || ptCli.y != ptDc.y) {
        return 0;
    }
    clipKind = GetClipBox(hdc, &clipRc);
    if (clipKind == NULLREGION) {
        return 1;
    }
    if (clipKind != SIMPLEREGION) {
        return 0;
    }

    cx0 = (clipRc.left > 0) ? (int32_t)clipRc.left : 0;
    cy0 = (clipRc.top > 0) ? (int32_t)clipRc.top : 0;
    cx1 = (clipRc.right < ctx->fb.width) ? (int32_t)clipRc.right : ctx->fb.width;
    cy1 = (clipRc.bottom < ctx->fb.height) ? (int32_t)clipRc.bottom : ctx->fb.height;
    if (ptCli.x + cx0 < 0) cx0 = -ptCli.x;
    if (ptCli.y + cy0 < 0) cy0 = -ptCli.y;
    if (ptCli.x + cx1 > scrW) cx1 = scrW - ptCli.x;
    if (ptCli.y + cy1 > scrH) cy1 = scrH - ptCli.y;
    if (cx0 >= cx1 || cy0 >= cy1) {
        return 1;
    }

    sx0 = ptCli.x + cx0;
    sy0 = ptCli.y + cy0;
    rows = cy1 - cy0;
    rowDwords = (uint32_t)(cx1 - cx0);
    srcRow = ctx->fb.color + (size_t)(uint32_t)cy0 * (size_t)(uint32_t)ctx->fb.width + (size_t)(uint32_t)cx0;
    dstBase = (uint8_t *)hda->vram_pm32 + surfOff +
              (size_t)(uint32_t)sy0 * (size_t)dstPitch + (size_t)(uint32_t)sx0 * 4u;

    if (rowDwords == (uint32_t)ctx->fb.width && rowDwords * 4u == dstPitch) {
        if (ctx->fb.useAvx2) {
            igfxgl_copy_u32_avx2((uint32_t *)dstBase, srcRow, rowDwords * (uint32_t)rows);
        } else if (ctx->fb.useSse2) {
            igfxgl_copy_u32_sse2((uint32_t *)dstBase, srcRow, rowDwords * (uint32_t)rows);
        } else {
            icd_win98_copy_dwords((uint32_t *)dstBase, srcRow, rowDwords * (uint32_t)rows);
        }
    } else {
        for (y = 0; y < rows; y++) {
            if (ctx->fb.useAvx2) {
                igfxgl_copy_u32_avx2((uint32_t *)dstBase, srcRow, rowDwords);
            } else if (ctx->fb.useSse2) {
                igfxgl_copy_u32_sse2((uint32_t *)dstBase, srcRow, rowDwords);
            } else {
                icd_win98_copy_dwords((uint32_t *)dstBase, srcRow, rowDwords);
            }
            srcRow += ctx->fb.width;
            dstBase += dstPitch;
        }
    }

    icd_win98_flush_rect(sx0, sy0, sx0 + (cx1 - cx0), sy0 + rows);
    return 1;
}
#endif

static void icd_zero(void *p, size_t n) {
    uint8_t *b = (uint8_t *)p;
    size_t i;
    for (i = 0; i < n; i++) b[i] = 0u;
}

static void icd_query_dc_size(HDC hdc, HWND *outHwnd, int32_t *outW, int32_t *outH) {
    HWND hwnd = WindowFromDC(hdc);
    RECT rc;
    int32_t w = 640, h = 480;
    if (outHwnd) *outHwnd = hwnd;
    if ((hwnd && GetClientRect(hwnd, &rc)) || GetClipBox(hdc, &rc) != ERROR) {
        w = rc.right - rc.left;
        h = rc.bottom - rc.top;
    }
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (outW) *outW = w;
    if (outH) *outH = h;
}

static IGFXGL_CTX *icd_lookup(DHGLRC dhglrc) {
    ULONG_PTR idx = (ULONG_PTR)dhglrc;
    if (idx == 0u || idx > IGFXGL_MAX_CTX) return NULL;
    return g_ctxs[idx - 1u];
}

static void prof_append_str(char *buf, DWORD *pos, DWORD cap, const char *s) {
    while (*s && *pos + 1u < cap) {
        buf[(*pos)++] = *s++;
    }
}

static void prof_append_u32(char *buf, DWORD *pos, DWORD cap, uint32_t v) {
    char tmp[16];
    int n = 0;
    if (v == 0u) {
        if (*pos + 1u < cap) buf[(*pos)++] = '0';
        return;
    }
    while (v > 0u && n < 16) {
        uint32_t q = v / 10u;
        tmp[n++] = (char)('0' + (v - q * 10u));
        v = q;
    }
    while (n > 0 && *pos + 1u < cap) {
        buf[(*pos)++] = tmp[--n];
    }
}

static void prof_append_hex(char *buf, DWORD *pos, DWORD cap, uint32_t v) {
    static const char hx[] = "0123456789abcdef";
    int shift, started = 0;
    prof_append_str(buf, pos, cap, "0x");
    if (v == 0u) {
        if (*pos + 1u < cap) buf[(*pos)++] = '0';
        return;
    }
    for (shift = 28; shift >= 0; shift -= 4) {
        uint32_t d = (v >> shift) & 0xFu;
        if (d != 0u || started) {
            started = 1;
            if (*pos + 1u < cap) buf[(*pos)++] = hx[d];
        }
    }
}

static uint64_t prof_udiv64_32(uint64_t num, uint32_t den) {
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

static uint32_t prof_ticks_to_ms(uint64_t ticks, uint64_t freq) {
    uint64_t num, den;
    if (freq == 0u || ticks == 0u) return 0u;
    num = ticks;
    den = freq;
    while (num > 0x003FFFFFu || den > 0xFFFFFFFFu) {
        num >>= 1;
        den >>= 1;
    }
    if (den == 0u) return 0u;
    return ((uint32_t)num * 1000u) / (uint32_t)den;
}

static uint32_t prof_tsc_to_ms(uint64_t tscTicks, uint32_t tscPerMs) {
    uint64_t ms;
    if (tscTicks == 0u || tscPerMs == 0u) return 0u;
    ms = prof_udiv64_32(tscTicks, tscPerMs);
    return (ms > 0xFFFFFFFFu) ? 0xFFFFFFFFu : (uint32_t)ms;
}

void igfxgl_prof_dump(IGFXGL_CTX *ctx) {
    LARGE_INTEGER freq, qpcNow;
    uint64_t f, qpcTotal, tscTotal, totalPrims;
    uint32_t totalMs, tscPerMs = 0u, totalStates;
    char buf[2048];
    DWORD pos = 0u, written = 0u;
    HANDLE hFile;

    if (!ctx || !ctx->enableProfile) {
        return;
    }
    totalPrims = ctx->profPrims + (uint64_t)ctx->pipeline.statDirectPrims;
    totalStates = ctx->profStates + ctx->pipeline.statDirectStates;
    if (ctx->profFrames == 0u && totalPrims == 0u) {
        return;
    }
    freq.QuadPart = 0; qpcNow.QuadPart = 0;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&qpcNow);
    f = (freq.QuadPart > 0) ? (uint64_t)freq.QuadPart : 1u;
    qpcTotal = (qpcNow.QuadPart > ctx->profQpcStart.QuadPart)
               ? (uint64_t)(qpcNow.QuadPart - ctx->profQpcStart.QuadPart) : 0u;
    tscTotal = gl_rdtsc() - ctx->profTscStart;
    totalMs = prof_ticks_to_ms(qpcTotal, f);
    if (totalMs > 0u && tscTotal > 0u) {
        uint64_t tpm = prof_udiv64_32(tscTotal, totalMs);
        tscPerMs = (tpm > 0xFFFFFFFFu) ? 0xFFFFFFFFu : (uint32_t)tpm;
    }

    prof_append_str(buf, &pos, sizeof(buf), "fb=");
    prof_append_u32(buf, &pos, sizeof(buf), (uint32_t)ctx->fb.width);
    prof_append_str(buf, &pos, sizeof(buf), "x");
    prof_append_u32(buf, &pos, sizeof(buf), (uint32_t)ctx->fb.height);
    prof_append_str(buf, &pos, sizeof(buf), " dib=");
    prof_append_u32(buf, &pos, sizeof(buf), (uint32_t)ctx->fbIsDibSection);
    prof_append_str(buf, &pos, sizeof(buf), " direct=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->pipeline.directFb ? 1u : 0u);
    prof_append_str(buf, &pos, sizeof(buf), " workers=");
    prof_append_u32(buf, &pos, sizeof(buf), (uint32_t)(ctx->profWorkers > 0 ? ctx->profWorkers : 1));
    prof_append_str(buf, &pos, sizeof(buf), " mmx=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->fb.useMmx ? 1u : 0u);
    prof_append_str(buf, &pos, sizeof(buf), " sse2=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->fb.useSse2 ? 1u : 0u);
    prof_append_str(buf, &pos, sizeof(buf), " sse41=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->fb.useSse41 ? 1u : 0u);
    prof_append_str(buf, &pos, sizeof(buf), " avx2=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->fb.useAvx2 ? 1u : 0u);
    prof_append_str(buf, &pos, sizeof(buf), " frames=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->profFrames);
    prof_append_str(buf, &pos, sizeof(buf), " prims=");
    prof_append_u32(buf, &pos, sizeof(buf), (totalPrims > 0xFFFFFFFFu) ? 0xFFFFFFFFu : (uint32_t)totalPrims);
    prof_append_str(buf, &pos, sizeof(buf), " culled=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->pipeline.statTrisCulled);
    prof_append_str(buf, &pos, sizeof(buf), " flushes=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->profFlushes);
    prof_append_str(buf, &pos, sizeof(buf), " states=");
    prof_append_u32(buf, &pos, sizeof(buf), totalStates);
    prof_append_str(buf, &pos, sizeof(buf), " clr_ms=");
    prof_append_u32(buf, &pos, sizeof(buf), prof_ticks_to_ms(ctx->profQpcClear, f));
    prof_append_str(buf, &pos, sizeof(buf), " sub_ms=");
    prof_append_u32(buf, &pos, sizeof(buf), prof_tsc_to_ms(ctx->profTscSubmit, tscPerMs));
    prof_append_str(buf, &pos, sizeof(buf), " rst_ms=");
    prof_append_u32(buf, &pos, sizeof(buf), prof_ticks_to_ms(ctx->profQpcRaster, f));
    prof_append_str(buf, &pos, sizeof(buf), " prs_ms=");
    prof_append_u32(buf, &pos, sizeof(buf), prof_ticks_to_ms(ctx->profQpcPresent, f));
    prof_append_str(buf, &pos, sizeof(buf), " bm_ms=");
    prof_append_u32(buf, &pos, sizeof(buf), prof_tsc_to_ms(ctx->profTscBitmap, tscPerMs));
    prof_append_str(buf, &pos, sizeof(buf), " beg=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->profBegin);
    prof_append_str(buf, &pos, sizeof(buf), " da=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->profDrawArr);
    prof_append_str(buf, &pos, sizeof(buf), " de=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->profDrawElem);
    prof_append_str(buf, &pos, sizeof(buf), " dl=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->profCallList);
    prof_append_str(buf, &pos, sizeof(buf), " bm=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->profBitmap);
    prof_append_str(buf, &pos, sizeof(buf), " fin=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->profFinish);
    prof_append_str(buf, &pos, sizeof(buf), " fls=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->profFlush);
    prof_append_str(buf, &pos, sizeof(buf), " swp=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->profSwap);
    prof_append_str(buf, &pos, sizeof(buf), " wall_ms=");
    prof_append_u32(buf, &pos, sizeof(buf), totalMs);
    prof_append_str(buf, &pos, sizeof(buf), " tri=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->pipeline.statKindTri);
    prof_append_str(buf, &pos, sizeof(buf), " wtri=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->pipeline.statKindWireTri);
    prof_append_str(buf, &pos, sizeof(buf), " line=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->pipeline.statKindLine);
    prof_append_str(buf, &pos, sizeof(buf), " pt=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->pipeline.statKindPoint);
    prof_append_str(buf, &pos, sizeof(buf), " lit=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->pipeline.statSubLit);
    prof_append_str(buf, &pos, sizeof(buf), " tex=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->pipeline.statSubTex);
    prof_append_str(buf, &pos, sizeof(buf), " bld=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->pipeline.statSubBlend);
    prof_append_str(buf, &pos, sizeof(buf), " fog=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->pipeline.statSubFog);
    prof_append_str(buf, &pos, sizeof(buf), " maxv=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->pipeline.statMaxBatchVerts);
    prof_append_str(buf, &pos, sizeof(buf), " mln=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->pipeline.statModeLine);
    prof_append_str(buf, &pos, sizeof(buf), " mls=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->pipeline.statModeLineStrip);
    prof_append_str(buf, &pos, sizeof(buf), " mll=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->pipeline.statModeLineLoop);
    prof_append_str(buf, &pos, sizeof(buf), " mtr=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->pipeline.statModeTri);
    prof_append_str(buf, &pos, sizeof(buf), " mqd=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->pipeline.statModeQuad);
    prof_append_str(buf, &pos, sizeof(buf), " lf=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->pipeline.statLineFast);
    prof_append_str(buf, &pos, sizeof(buf), " ls=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->pipeline.statLineSlow);
    prof_append_str(buf, &pos, sizeof(buf), " lflg=");
    prof_append_hex(buf, &pos, sizeof(buf), ctx->pipeline.statLineSlowFlags);
    prof_append_str(buf, &pos, sizeof(buf), " lpxk=");
    prof_append_u32(buf, &pos, sizeof(buf), (uint32_t)prof_udiv64_32(ctx->pipeline.statLinePixels, 1000u));
    prof_append_str(buf, &pos, sizeof(buf), " tf=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->pipeline.statTriFast);
    prof_append_str(buf, &pos, sizeof(buf), " ts=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->pipeline.statTriSlow);
    prof_append_str(buf, &pos, sizeof(buf), " tflg=");
    prof_append_hex(buf, &pos, sizeof(buf), ctx->pipeline.statTriSlowFlags);
    prof_append_str(buf, &pos, sizeof(buf), " tmiss=");
    prof_append_hex(buf, &pos, sizeof(buf), ctx->pipeline.statTriMissMask);
    prof_append_str(buf, &pos, sizeof(buf), " lflt=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->pipeline.statLineFlat);
    prof_append_str(buf, &pos, sizeof(buf), " lsmo=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->pipeline.statLineSmooth);
    prof_append_str(buf, &pos, sizeof(buf), " lfb=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->pipeline.statLineFallback);
    prof_append_str(buf, &pos, sizeof(buf), " tbl=");
    prof_append_hex(buf, &pos, sizeof(buf), ctx->pipeline.statTriBlendPair);
    prof_append_str(buf, &pos, sizeof(buf), " lv=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->pipeline.statLineVertsTotal);
    prof_append_str(buf, &pos, sizeof(buf), " lu=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->pipeline.statLineVertsUnique);
    prof_append_str(buf, &pos, sizeof(buf), " dlm=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->profDlCoalesced);
    prof_append_str(buf, &pos, sizeof(buf), " dlb=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->profDlBreakOp);
    prof_append_str(buf, &pos, sizeof(buf), " dlbc=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->profDlBreakCnt);
    prof_append_str(buf, &pos, sizeof(buf), " trst_ms=");
    prof_append_u32(buf, &pos, sizeof(buf), prof_ticks_to_ms(ctx->profQpcTriRaster, f));
    prof_append_str(buf, &pos, sizeof(buf), " tsub_ms=");
    prof_append_u32(buf, &pos, sizeof(buf), prof_tsc_to_ms(ctx->profTscTriSub, tscPerMs));
    prof_append_str(buf, &pos, sizeof(buf), " tpxm=");
    prof_append_u32(buf, &pos, sizeof(buf), (uint32_t)prof_udiv64_32(ctx->pipeline.statTriAreaSum, 1000000u));
    prof_append_str(buf, &pos, sizeof(buf), " bpxm=");
    prof_append_u32(buf, &pos, sizeof(buf), (uint32_t)prof_udiv64_32(ctx->pipeline.statTriBlendArea, 1000000u));
    prof_append_str(buf, &pos, sizeof(buf), " tbzm=");
    prof_append_hex(buf, &pos, sizeof(buf), ctx->pipeline.statTriBlendZMode);
    prof_append_str(buf, &pos, sizeof(buf), " ttex=");
    prof_append_hex(buf, &pos, sizeof(buf), ctx->pipeline.statTriTexInfo);
    prof_append_str(buf, &pos, sizeof(buf), " lcfg=");
    prof_append_hex(buf, &pos, sizeof(buf), ctx->pipeline.statLightFlags);
    prof_append_str(buf, &pos, sizeof(buf), " lprep=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->pipeline.statLightPrepCnt);
    prof_append_str(buf, &pos, sizeof(buf), " tbm=");
    prof_append_hex(buf, &pos, sizeof(buf), ctx->pipeline.statTriBlendMask);
    prof_append_str(buf, &pos, sizeof(buf), " tdf=");
    prof_append_hex(buf, &pos, sizeof(buf), ctx->pipeline.statTriDepthFuncMask);
    prof_append_str(buf, &pos, sizeof(buf), " texsz=");
    prof_append_hex(buf, &pos, sizeof(buf), ctx->pipeline.statMaxTexDim);
    prof_append_str(buf, &pos, sizeof(buf), " tfls=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->profTriFlushes);
    prof_append_str(buf, &pos, sizeof(buf), " tbin_ms=");
    prof_append_u32(buf, &pos, sizeof(buf), prof_ticks_to_ms(igfxgl_mt_get_tri_bin_qpc(), f));
    prof_append_str(buf, &pos, sizeof(buf), " tpre_ms=");
    prof_append_u32(buf, &pos, sizeof(buf), prof_ticks_to_ms(igfxgl_mt_get_tri_pre_qpc(), f));
    prof_append_str(buf, &pos, sizeof(buf), " tncan=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->pipeline.statTriSpecMiss);
    prof_append_str(buf, &pos, sizeof(buf), " affm=");
    prof_append_u32(buf, &pos, sizeof(buf), (uint32_t)prof_udiv64_32(ctx->fb.statZTotal, 1000000u));
    prof_append_str(buf, &pos, sizeof(buf), " spnm=");
    prof_append_u32(buf, &pos, sizeof(buf), (uint32_t)prof_udiv64_32(ctx->fb.statZReject, 1000000u));
    prof_append_str(buf, &pos, sizeof(buf), " tflat=");
    prof_append_u32(buf, &pos, sizeof(buf), ctx->pipeline.statTriFlatCnt);
    prof_append_str(buf, &pos, sizeof(buf), " gpxm=");
    prof_append_u32(buf, &pos, sizeof(buf), (uint32_t)prof_udiv64_32(ctx->fb.statGouraudPx, 1000000u));
    prof_append_str(buf, &pos, sizeof(buf), " lpxm=");
    prof_append_u32(buf, &pos, sizeof(buf), (uint32_t)prof_udiv64_32(ctx->fb.statLinearPx, 1000000u));
    prof_append_str(buf, &pos, sizeof(buf), " vfm=");
    prof_append_u32(buf, &pos, sizeof(buf), (uint32_t)prof_udiv64_32(ctx->fb.statVfogPx, 1000000u));
    prof_append_str(buf, &pos, sizeof(buf), " mbm=");
    prof_append_hex(buf, &pos, sizeof(buf), ctx->fb.statMmxBlendMask);
    prof_append_str(buf, &pos, sizeof(buf), " tmmx_ms=");
    {
        uint32_t nw = (uint32_t)(ctx->profWorkers > 0 ? ctx->profWorkers : 1);
        uint64_t tpmAll = (uint64_t)tscPerMs * (uint64_t)nw;
        uint32_t tpm32 = (tpmAll > 0xFFFFFFFFu) ? 0xFFFFFFFFu : (uint32_t)tpmAll;
        uint64_t nonSetup = ctx->fb.statMmxTsc + ctx->fb.statFbTsc + ctx->fb.statUntexTsc;
        uint64_t setupTsc = (ctx->fb.statBinWorkTsc > nonSetup)
                            ? (ctx->fb.statBinWorkTsc - nonSetup) : 0u;
        prof_append_u32(buf, &pos, sizeof(buf), prof_tsc_to_ms(ctx->fb.statMmxTsc, tpm32));
        prof_append_str(buf, &pos, sizeof(buf), " tfb_ms=");
        prof_append_u32(buf, &pos, sizeof(buf), prof_tsc_to_ms(ctx->fb.statFbTsc, tpm32));
        prof_append_str(buf, &pos, sizeof(buf), " tset_ms=");
        prof_append_u32(buf, &pos, sizeof(buf), prof_tsc_to_ms(setupTsc, tpm32));
    }
    prof_append_str(buf, &pos, sizeof(buf), " trist=");
    prof_append_u32(buf, &pos, sizeof(buf), (uint32_t)prof_udiv64_32(ctx->fb.statTriStrips, 1000u));
    prof_append_str(buf, &pos, sizeof(buf), " trical=");
    prof_append_u32(buf, &pos, sizeof(buf), (uint32_t)prof_udiv64_32(ctx->fb.statTriCalls, 1000u));
    prof_append_str(buf, &pos, sizeof(buf), " pretri=");
    prof_append_u32(buf, &pos, sizeof(buf), (uint32_t)prof_udiv64_32(ctx->fb.statPreTris, 1000u));
    prof_append_str(buf, &pos, sizeof(buf), " preid=");
    prof_append_u32(buf, &pos, sizeof(buf), (uint32_t)prof_udiv64_32(ctx->fb.statPreIdent, 1000u));
    prof_append_str(buf, &pos, sizeof(buf), " mip0m=");
    prof_append_u32(buf, &pos, sizeof(buf), (uint32_t)prof_udiv64_32(ctx->fb.statMipPx[0], 1000000u));
    prof_append_str(buf, &pos, sizeof(buf), " mip1m=");
    prof_append_u32(buf, &pos, sizeof(buf), (uint32_t)prof_udiv64_32(ctx->fb.statMipPx[1], 1000000u));
    prof_append_str(buf, &pos, sizeof(buf), " mip2m=");
    prof_append_u32(buf, &pos, sizeof(buf), (uint32_t)prof_udiv64_32(ctx->fb.statMipPx[2], 1000000u));
    prof_append_str(buf, &pos, sizeof(buf), " mip3m=");
    prof_append_u32(buf, &pos, sizeof(buf), (uint32_t)prof_udiv64_32(ctx->fb.statMipPx[3], 1000000u));
    {
        uint32_t zRejPct = 0u, lfPct = 0u;
        if (ctx->fb.statSampZTot > 0u) {
            uint64_t num = ctx->fb.statSampZRej * 100u;
            uint64_t den = ctx->fb.statSampZTot;
            while (den > 0xFFFFFFFFu) { num >>= 1; den >>= 1; }
            if (den > 0u) zRejPct = (uint32_t)prof_udiv64_32(num, (uint32_t)den);
        }
        if (ctx->fb.statSampStripTsc > 0u) {
            uint64_t num = ctx->fb.statSampLeafTsc * 100u;
            uint64_t den = ctx->fb.statSampStripTsc;
            while (den > 0xFFFFFFFFu) { num >>= 1; den >>= 1; }
            if (den > 0u) lfPct = (uint32_t)prof_udiv64_32(num, (uint32_t)den);
        }
        prof_append_str(buf, &pos, sizeof(buf), " zrejp=");
        prof_append_u32(buf, &pos, sizeof(buf), zRejPct);
        prof_append_str(buf, &pos, sizeof(buf), " lfpct=");
        prof_append_u32(buf, &pos, sizeof(buf), lfPct);
        prof_append_str(buf, &pos, sizeof(buf), " vfp=");
        prof_append_u32(buf, &pos, sizeof(buf), (uint32_t)prof_udiv64_32(ctx->fb.statVfogProm, 1000u));
        prof_append_str(buf, &pos, sizeof(buf), " vfr=");
        prof_append_u32(buf, &pos, sizeof(buf), (uint32_t)prof_udiv64_32(ctx->fb.statVfogVrow, 1000u));
        prof_append_str(buf, &pos, sizeof(buf), " vfslw=");
        prof_append_u32(buf, &pos, sizeof(buf), (uint32_t)prof_udiv64_32(ctx->fb.statVfogSlow, 1000u));
        prof_append_str(buf, &pos, sizeof(buf), " zrgb=");
        prof_append_u32(buf, &pos, sizeof(buf), (uint32_t)prof_udiv64_32(ctx->fb.statZeroRgb, 1000u));
        prof_append_str(buf, &pos, sizeof(buf), " zrow=");
        prof_append_u32(buf, &pos, sizeof(buf), (uint32_t)prof_udiv64_32(ctx->fb.statZeroRgbRows, 1000u));
        prof_append_str(buf, &pos, sizeof(buf), " lx_ms=");
        prof_append_u32(buf, &pos, sizeof(buf), prof_ticks_to_ms(igfxgl_mt_get_line_xform_qpc(), f));
        prof_append_str(buf, &pos, sizeof(buf), " ls_ms=");
        prof_append_u32(buf, &pos, sizeof(buf), prof_ticks_to_ms(igfxgl_mt_get_line_setup_qpc(), f));
        prof_append_str(buf, &pos, sizeof(buf), " dlq_ms=");
        prof_append_u32(buf, &pos, sizeof(buf), prof_tsc_to_ms(ctx->profTscDlPrim, tscPerMs));
        prof_append_str(buf, &pos, sizeof(buf), " dlm_ms=");
        prof_append_u32(buf, &pos, sizeof(buf), prof_tsc_to_ms(ctx->profTscDlOther, tscPerMs));
        prof_append_str(buf, &pos, sizeof(buf), " lbin_ms=");
        prof_append_u32(buf, &pos, sizeof(buf), prof_ticks_to_ms(igfxgl_mt_get_line_bin_qpc(), f));
        prof_append_str(buf, &pos, sizeof(buf), " dlt_ms=");
        prof_append_u32(buf, &pos, sizeof(buf), prof_tsc_to_ms(ctx->profTscDlTri, tscPerMs));
        prof_append_str(buf, &pos, sizeof(buf), " mqf=");
        prof_append_u32(buf, &pos, sizeof(buf), ctx->profMatQuadsFast);
        prof_append_str(buf, &pos, sizeof(buf), " mqfb=");
        prof_append_u32(buf, &pos, sizeof(buf), ctx->profMatQuadsFallback);
        prof_append_str(buf, &pos, sizeof(buf), " mqm=");
        prof_append_hex(buf, &pos, sizeof(buf), ctx->profMatQuadsMissMask);
        prof_append_str(buf, &pos, sizeof(buf), " stf=");
        prof_append_u32(buf, &pos, sizeof(buf), ctx->profStateTrisFast);
        prof_append_str(buf, &pos, sizeof(buf), " stfb=");
        prof_append_u32(buf, &pos, sizeof(buf), ctx->profStateTrisFallback);
        prof_append_str(buf, &pos, sizeof(buf), " stm=");
        prof_append_hex(buf, &pos, sizeof(buf), ctx->profStateTrisMissMask);
        prof_append_str(buf, &pos, sizeof(buf), " ldir=");
        prof_append_u32(buf, &pos, sizeof(buf), ctx->profLineDirectFast);
        prof_append_str(buf, &pos, sizeof(buf), " ldir_slw=");
        prof_append_u32(buf, &pos, sizeof(buf), ctx->profLineDirectSlow);
        prof_append_str(buf, &pos, sizeof(buf), " lrst_ms=");
        prof_append_u32(buf, &pos, sizeof(buf), prof_ticks_to_ms(ctx->profQpcLineRaster, f));
        prof_append_str(buf, &pos, sizeof(buf), " aabb_c=");
        prof_append_u32(buf, &pos, sizeof(buf), ctx->profAabbCulledCalls);
        prof_append_str(buf, &pos, sizeof(buf), " aabb_p=");
        prof_append_u32(buf, &pos, sizeof(buf), ctx->profAabbCulledPrims);
        prof_append_str(buf, &pos, sizeof(buf), " aabb_in=");
        prof_append_u32(buf, &pos, sizeof(buf), ctx->profAabbAllInside);
        prof_append_str(buf, &pos, sizeof(buf), " subpx_c=");
        prof_append_u32(buf, &pos, sizeof(buf), ctx->profSubpxCulled);
        prof_append_str(buf, &pos, sizeof(buf), " stpos_ms=");
        prof_append_u32(buf, &pos, sizeof(buf), prof_tsc_to_ms(ctx->profTscStatePosXform, tscPerMs));
        prof_append_str(buf, &pos, sizeof(buf), " stpos_u=");
        prof_append_u32(buf, &pos, sizeof(buf), ctx->profStatePosUnique);
        prof_append_str(buf, &pos, sizeof(buf), " preuf=");
        prof_append_u32(buf, &pos, sizeof(buf), (uint32_t)prof_udiv64_32(ctx->fb.statPreUntexFlat, 1000u));
        prof_append_str(buf, &pos, sizeof(buf), " preug=");
        prof_append_u32(buf, &pos, sizeof(buf), (uint32_t)prof_udiv64_32(ctx->fb.statPreUntexGour, 1000u));
        prof_append_str(buf, &pos, sizeof(buf), " preupx=");
        prof_append_u32(buf, &pos, sizeof(buf), (uint32_t)prof_udiv64_32(ctx->fb.statPreUntexPx, 1000000u));
        {
            uint32_t nw = (uint32_t)(ctx->profWorkers > 0 ? ctx->profWorkers : 1);
            uint64_t tpmAll = (uint64_t)tscPerMs * (uint64_t)nw;
            uint32_t tpm32 = (tpmAll > 0xFFFFFFFFu) ? 0xFFFFFFFFu : (uint32_t)tpmAll;
            prof_append_str(buf, &pos, sizeof(buf), " tuntex_ms=");
            prof_append_u32(buf, &pos, sizeof(buf), prof_tsc_to_ms(ctx->fb.statUntexTsc, tpm32));
        }
        prof_append_str(buf, &pos, sizeof(buf), " tsse_k=");
        prof_append_u32(buf, &pos, sizeof(buf), (uint32_t)prof_udiv64_32(ctx->fb.statTexSse2Cnt, 1000u));
        prof_append_str(buf, &pos, sizeof(buf), " tmort_k=");
        prof_append_u32(buf, &pos, sizeof(buf), (uint32_t)prof_udiv64_32(ctx->fb.statTexMortonCnt, 1000u));
        prof_append_str(buf, &pos, sizeof(buf), " tmmx_k=");
        prof_append_u32(buf, &pos, sizeof(buf), (uint32_t)prof_udiv64_32(ctx->fb.statTexMmxCnt, 1000u));
        prof_append_str(buf, &pos, sizeof(buf), " fbu_k=");
        prof_append_u32(buf, &pos, sizeof(buf), (uint32_t)prof_udiv64_32(ctx->fb.statFbUntexCnt, 1000u));
        prof_append_str(buf, &pos, sizeof(buf), " fbt_k=");
        prof_append_u32(buf, &pos, sizeof(buf), (uint32_t)prof_udiv64_32(ctx->fb.statFbTexCnt, 1000u));
        prof_append_str(buf, &pos, sizeof(buf), " smiss=");
        prof_append_hex(buf, &pos, sizeof(buf), ctx->fb.statSseMissMask);
    }
    prof_append_str(buf, &pos, sizeof(buf), "\r\n");

    hFile = CreateFileA("C:\\igfxgl_prof.txt",
                        GENERIC_WRITE,
                        FILE_SHARE_READ,
                        NULL,
                        OPEN_ALWAYS,
                        FILE_ATTRIBUTE_NORMAL,
                        NULL);
    if (hFile != INVALID_HANDLE_VALUE) {
        SetFilePointer(hFile, 0, NULL, FILE_END);
        WriteFile(hFile, buf, pos, &written, NULL);
        CloseHandle(hFile);
    }
}

static void icd_present(IGFXGL_CTX *ctx, HDC hdc) {
    LARGE_INTEGER t0, t1;
    if (!ctx || !ctx->fb.color || ctx->fb.width <= 0 || ctx->fb.height <= 0 || !hdc) {
        return;
    }
    igfxgl_ctx_flush(ctx);
    igfxgl_mt_park_workers();
    t0.QuadPart = 0; t1.QuadPart = 0;
    if (ctx->enableProfile) {
        QueryPerformanceCounter(&t0);
    }
#ifdef WIN98
    if (!icd_win98_present_direct(ctx, hdc))
#endif
    {
        if (ctx->fbIsDibSection && ctx->memDC) {
            BitBlt(hdc, 0, 0, ctx->fb.width, ctx->fb.height, ctx->memDC, 0, 0, SRCCOPY);
        } else {
            BITMAPINFO bmi;
            icd_zero(&bmi, sizeof(bmi));
            bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bmi.bmiHeader.biWidth = ctx->fb.width;
            bmi.bmiHeader.biHeight = -ctx->fb.height; /* top-down DIB */
            bmi.bmiHeader.biPlanes = 1;
            bmi.bmiHeader.biBitCount = 32;
            bmi.bmiHeader.biCompression = BI_RGB;
            SetDIBitsToDevice(hdc, 0, 0,
                              (DWORD)ctx->fb.width, (DWORD)ctx->fb.height,
                              0, 0, 0, (UINT)ctx->fb.height,
                              ctx->fb.color, &bmi, DIB_RGB_COLORS);
        }
#ifdef WIN98
        if (g_hda98 && g_hVxd98 != INVALID_HANDLE_VALUE) {
            HWND hw = WindowFromDC(hdc);
            POINT pt = { 0, 0 };
            if (hw && ClientToScreen(hw, &pt)) {
                icd_win98_flush_rect(pt.x, pt.y, pt.x + ctx->fb.width, pt.y + ctx->fb.height);
            }
        }
#endif
    }
    if (ctx->enableProfile) {
        QueryPerformanceCounter(&t1);
        ctx->profQpcPresent += (uint64_t)(t1.QuadPart - t0.QuadPart);
    }
    ctx->profFrames++;
    ctx->fbDirty = 0;
}

void igfxgl_icd_present(IGFXGL_CTX *ctx) {
    HWND hwnd = NULL;
    int32_t w, h;
    if (!ctx || !ctx->fbDirty || !ctx->hdc) {
        return;
    }
    icd_present(ctx, ctx->hdc);
    icd_query_dc_size(ctx->hdc, &hwnd, &w, &h);
    if (w != ctx->fb.width || h != ctx->fb.height) {
        igfxgl_ctx_resize_fb(ctx, w, h);
    }
}

/* ---- 18 NT 4.0 OpenGL ICD Exports --------------------------------------- */

BOOL APIENTRY DrvValidateVersion(ULONG ulVersion) {
    (void)ulVersion;
    if (!g_tableInit) {
        igfxgl_state_init_table();
        g_tableInit = 1;
    }
    return TRUE;
}

VOID APIENTRY DrvSetCallbackProcs(INT nProcs, PROC *pProcs) {
    if (!pProcs) return;
    if (nProcs >= 1) g_pfnSetCurrentValue = (void (APIENTRY *)(PVOID))(ULONG_PTR)pProcs[0];
    if (nProcs >= 2) g_pfnGetCurrentValue = (PVOID (APIENTRY *)(void))(ULONG_PTR)pProcs[1];
}

INT APIENTRY DrvDescribePixelFormat(
    HDC hdc,
    INT iPixelFormat,
    UINT nBytes,
    LPPIXELFORMATDESCRIPTOR ppfd)
{
    (void)hdc;
    if (!ppfd || nBytes == 0u) {
        return 2; /* format 1: double-buffered, format 2: single-buffered */
    }
    if (nBytes < sizeof(PIXELFORMATDESCRIPTOR) || iPixelFormat < 1 || iPixelFormat > 2) {
        return 0;
    }
    icd_zero(ppfd, sizeof(*ppfd));
    ppfd->nSize = sizeof(PIXELFORMATDESCRIPTOR);
    ppfd->nVersion = 1;
    ppfd->dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL |
                    ((iPixelFormat == 1) ? PFD_DOUBLEBUFFER : 0u);
    ppfd->iPixelType = PFD_TYPE_RGBA;
    ppfd->cColorBits = 32;
    ppfd->cRedBits = 8;   ppfd->cRedShift = 16;
    ppfd->cGreenBits = 8; ppfd->cGreenShift = 8;
    ppfd->cBlueBits = 8;  ppfd->cBlueShift = 0;
    ppfd->cAlphaBits = 8; ppfd->cAlphaShift = 24;
    ppfd->cDepthBits = 24;
    ppfd->cStencilBits = 8;
    ppfd->iLayerType = PFD_MAIN_PLANE;
    return 2;
}

BOOL APIENTRY DrvSetPixelFormat(HDC hdc, INT iPixelFormat) {
    (void)hdc;
    return (iPixelFormat >= 1 && iPixelFormat <= 2) ? TRUE : FALSE;
}

static int icd_probe_os_avx2_safe(void) {
    HANDLE hWs;
    DWORD cgBuf[16];
    DWORD got = 0u;
    if (!igfxgl_detect_sse41() || !igfxgl_cpuid_has_avx2_fma()) {
        return 0;
    }
#ifdef WIN98
    hWs = CreateFileA("\\\\.\\WINSIMD", 0u, 0u, NULL, 0u, 0u, NULL);
    if (hWs == INVALID_HANDLE_VALUE) {
        hWs = CreateFileA("\\\\.\\WINSIMD", 0u, 0u, NULL, OPEN_EXISTING, 0u, NULL);
    }
    if (hWs == INVALID_HANDLE_VALUE) {
        hWs = CreateFileA("\\\\.\\WINSIMD.VXD", 0u, 0u, NULL, OPEN_EXISTING, 0u, NULL);
    }
    if (hWs != INVALID_HANDLE_VALUE) {
        icd_zero(cgBuf, sizeof(cgBuf));
        if (DeviceIoControl(hWs, 2u, NULL, 0u, cgBuf, sizeof(cgBuf), &got, NULL) &&
            got >= 36u && cgBuf[1] == 0x44475357u && (cgBuf[3] & 0x5u) == 0x5u) {
            CloseHandle(hWs);
            return 1;
        }
        CloseHandle(hWs);
    }
    return 0;
#else
    {
        OSVERSIONINFOA osvi;
        icd_zero(&osvi, sizeof(osvi));
        osvi.dwOSVersionInfoSize = sizeof(osvi);
        if (GetVersionExA(&osvi) && osvi.dwPlatformId == VER_PLATFORM_WIN32_NT &&
            (osvi.dwMajorVersion > 6u ||
             (osvi.dwMajorVersion == 6u && osvi.dwMinorVersion >= 1u))) {
            /* Windows 7 SP1+ natively preserves XSAVE/YMM across context switches */
            return 1;
        }
    }
    hWs = CreateFileA("\\\\.\\WINSIMD", 0u, FILE_SHARE_READ | FILE_SHARE_WRITE,
                      NULL, OPEN_EXISTING, 0u, NULL);
    if (hWs != INVALID_HANDLE_VALUE) {
        icd_zero(cgBuf, sizeof(cgBuf));
        /* NT \\.\WINSIMD query guard IOCTL (0x00222004): magic=='WSGD' && (flags & 0x5)==0x5 */
        if (DeviceIoControl(hWs, 0x00222004u, NULL, 0u, cgBuf, sizeof(cgBuf), &got, NULL) &&
            got >= 36u && cgBuf[1] == 0x44475357u && (cgBuf[3] & 0x5u) == 0x5u) {
            CloseHandle(hWs);
            return 1;
        }
        CloseHandle(hWs);
    }
    return 0;
#endif
}

DHGLRC APIENTRY DrvCreateLayerContext(HDC hdc, INT iLayerPlane) {
    IGFXGL_CTX *ctx;
    IGFXGL_SHARED *sh;
    int slot = -1, i, enableProf = 0;
    int32_t w, h;
    HWND hwnd = NULL;
    DWORD profCap = 0u;

    if (iLayerPlane != 0) return 0;
    if (!g_tableInit) {
        igfxgl_state_init_table();
        g_tableInit = 1;
    }
    /* Lazy worker-pool creation (safe outside DllMain loader lock) */
    igfxgl_mt_init();
#if defined(WINNT4)
    {
        DWORD sse2Cap = 0u;
        int escRet = ExtEscape(hdc, 0x49474653, 0, NULL, (int)sizeof(DWORD), (LPSTR)&sse2Cap);
        if (escRet > 0 && sse2Cap == 0x53534547u) { /* 'SSEG': OS-wide XMM guard active */
            igfxgl_mt_set_os_xmm_guarded(1);
            igfxgl_set_nt4_sse2_enabled(1);
        } else if (escRet > 0 && sse2Cap == 0x53534532u && igfxgl_mt_sse2_pin_ok()) {
            igfxgl_mt_set_os_xmm_guarded(0);
            igfxgl_set_nt4_sse2_enabled(1);
        } else {
            igfxgl_set_nt4_sse2_enabled(0);
        }
    }
#elif defined(WIN98)
    {
        FBHDA_t *hda98 = icd_win98_get_hda();
        int osGuarded = 0;
        if (hda98 != NULL && (hda98->res0 & FBHDA_RES0_OSFXSR) != 0u) {
            /* Check if WINSIMD.VXD confirms OS-managed or active XMM guard */
            HANDLE hWs = CreateFileA("\\\\.\\WINSIMD", 0u, 0u, NULL, 0u, 0u, NULL);
            if (hWs == INVALID_HANDLE_VALUE) {
                hWs = CreateFileA("\\\\.\\WINSIMD", 0u, 0u, NULL, OPEN_EXISTING, 0u, NULL);
            }
            if (hWs == INVALID_HANDLE_VALUE) {
                hWs = CreateFileA("\\\\.\\WINSIMD.VXD", 0u, 0u, NULL, OPEN_EXISTING, 0u, NULL);
            }
            if (hWs != INVALID_HANDLE_VALUE) {
                DWORD cgBuf[16];
                DWORD got = 0u;
                icd_zero(cgBuf, sizeof(cgBuf));
                if (DeviceIoControl(hWs, 2u /* ILF_IOCTL_GET_GUARD */,
                                    NULL, 0u, cgBuf, sizeof(cgBuf), &got, NULL) &&
                    got >= 36u && cgBuf[1] == 0x44475357u) {
                    /* CG_NOT_NEEDED (1) = Win98 SE native FXSAVE; flags & 3 == 3 = Win98 FE XMM guard */
                    if (cgBuf[8] == 1u || (cgBuf[3] & 0x3u) == 0x3u) {
                        osGuarded = 1;
                    }
                }
                CloseHandle(hWs);
            }
            if (osGuarded) {
                igfxgl_mt_set_os_xmm_guarded(1);
                igfxgl_set_nt4_sse2_enabled(1);
            } else if (igfxgl_mt_sse2_pin_ok()) {
                igfxgl_mt_set_os_xmm_guarded(0);
                igfxgl_set_nt4_sse2_enabled(1);
            } else {
                igfxgl_set_nt4_sse2_enabled(0);
            }
        } else {
            igfxgl_set_nt4_sse2_enabled(0);
        }
    }
#endif
#ifndef WIN98
    if (ExtEscape(hdc, 0x49474650, 0, NULL, (int)sizeof(DWORD), (LPSTR)&profCap) > 0 &&
        profCap == 0x50524F46u) {
        enableProf = 1;
    }
#else
    (void)profCap;
    {
        HANDLE hOn = CreateFileA("C:\\igfxgl_prof.on", 0,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (hOn != INVALID_HANDLE_VALUE) {
            CloseHandle(hOn);
            enableProf = 1;
        }
    }
#endif

    igfxgl_set_os_avx2_enabled(icd_probe_os_avx2_safe());

    EnterCriticalSection(&g_icdCs);
    for (i = 0; i < IGFXGL_MAX_CTX; i++) {
        if (!g_ctxs[i]) { slot = i; break; }
    }
    if (slot < 0) {
        LeaveCriticalSection(&g_icdCs);
        return 0;
    }
    sh = igfxgl_shared_create();
    ctx = (IGFXGL_CTX *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(IGFXGL_CTX));
    if (!sh || !ctx) {
        if (sh) igfxgl_shared_release(sh);
        if (ctx) HeapFree(GetProcessHeap(), 0, ctx);
        LeaveCriticalSection(&g_icdCs);
        return 0;
    }
    igfxgl_ctx_init(ctx, sh);
    ctx->enableProfile = enableProf;
    ctx->fb.skipProf = (uint8_t)(!enableProf);
    if (enableProf) {
        ctx->profTscStart = gl_rdtsc();
        ctx->profQpcStart.QuadPart = 0;
        QueryPerformanceCounter(&ctx->profQpcStart);
    }
    ctx->hdc = hdc;
    ctx->pixelFormat = 1;
    ctx->doubleBuffer = 1;
    icd_query_dc_size(hdc, &hwnd, &w, &h);
    ctx->hwnd = hwnd;
    if (!igfxgl_ctx_resize_fb(ctx, w, h)) {
        igfxgl_ctx_destroy(ctx);
        HeapFree(GetProcessHeap(), 0, ctx);
        LeaveCriticalSection(&g_icdCs);
        return 0;
    }
    g_ctxs[slot] = ctx;
    LeaveCriticalSection(&g_icdCs);
    return (DHGLRC)(ULONG_PTR)(slot + 1);
}

DHGLRC APIENTRY DrvCreateContext(HDC hdc) {
    return DrvCreateLayerContext(hdc, 0);
}

BOOL APIENTRY DrvDeleteContext(DHGLRC dhglrc) {
    ULONG_PTR idx = (ULONG_PTR)dhglrc;
    IGFXGL_CTX *ctx;
    if (idx == 0u || idx > IGFXGL_MAX_CTX) return FALSE;
    if (g_exitInProgress) {
        ctx = g_ctxs[idx - 1u];
        g_ctxs[idx - 1u] = NULL;
        if (ctx && ctx->enableProfile) {
            igfxgl_prof_dump(ctx);
            ctx->enableProfile = 0;
        }
        return TRUE;
    }
    igfxgl_set_os_avx2_enabled(icd_probe_os_avx2_safe());

    EnterCriticalSection(&g_icdCs);
    ctx = g_ctxs[idx - 1u];
    g_ctxs[idx - 1u] = NULL;
    LeaveCriticalSection(&g_icdCs);
    if (!ctx) return FALSE;
    if (igfxgl_get_current_ctx() == ctx) {
        igfxgl_set_current_ctx(NULL);
        if (g_tlsIdx != TLS_OUT_OF_INDEXES) TlsSetValue(g_tlsIdx, NULL);
        if (g_pfnSetCurrentValue) g_pfnSetCurrentValue(NULL);
    }
    igfxgl_mt_unpin_caller(&ctx->savedAffMask);
    igfxgl_prof_dump(ctx);
    ctx->enableProfile = 0;
    igfxgl_ctx_destroy(ctx);
    HeapFree(GetProcessHeap(), 0, ctx);
    return TRUE;
}

PGLCLTPROCTABLE APIENTRY DrvSetContext(HDC hdc, DHGLRC dhglrc, PFN_SETPROCTABLE pfnSetProcTable) {
    IGFXGL_CTX *ctx = icd_lookup(dhglrc);
    HWND hwnd = NULL;
    int32_t w, h;

    if (!ctx) return NULL;
    if (!g_tableInit) {
        igfxgl_state_init_table();
        g_tableInit = 1;
    }
    ctx->hdc = hdc;
    icd_query_dc_size(hdc, &hwnd, &w, &h);
    ctx->hwnd = hwnd;
    if (w != ctx->fb.width || h != ctx->fb.height) {
        igfxgl_ctx_resize_fb(ctx, w, h);
    }
    if (ctx->fb.useSse2) {
        igfxgl_mt_pin_caller(&ctx->savedAffMask);
    }
    igfxgl_set_current_ctx(ctx);
    if (g_tlsIdx != TLS_OUT_OF_INDEXES) TlsSetValue(g_tlsIdx, ctx);
    if (g_pfnSetCurrentValue) g_pfnSetCurrentValue(ctx);
    if (pfnSetProcTable) pfnSetProcTable(&g_glProcTable);
    return &g_glProcTable;
}

BOOL APIENTRY DrvReleaseContext(DHGLRC dhglrc) {
    IGFXGL_CTX *ctx;
    if (g_exitInProgress) {
        igfxgl_set_current_ctx(NULL);
        return TRUE;
    }
    ctx = icd_lookup(dhglrc);
    if (ctx) {
        igfxgl_ctx_flush(ctx);
        igfxgl_mt_park_workers();
        igfxgl_mt_unpin_caller(&ctx->savedAffMask);
    }
    if (igfxgl_get_current_ctx() == ctx) {
        igfxgl_set_current_ctx(NULL);
        if (g_tlsIdx != TLS_OUT_OF_INDEXES) TlsSetValue(g_tlsIdx, NULL);
        if (g_pfnSetCurrentValue) g_pfnSetCurrentValue(NULL);
    }
    return TRUE;
}

BOOL APIENTRY DrvCopyContext(DHGLRC hSrc, DHGLRC hDst, UINT mask) {
    IGFXGL_CTX *s = icd_lookup(hSrc);
    IGFXGL_CTX *d = icd_lookup(hDst);
    (void)mask;
    if (!s || !d) return FALSE;
    return TRUE;
}

BOOL APIENTRY DrvShareLists(DHGLRC h1, DHGLRC h2) {
    IGFXGL_CTX *c1 = icd_lookup(h1);
    IGFXGL_CTX *c2 = icd_lookup(h2);
    IGFXGL_SHARED *old;
    if (!c1 || !c2 || !c1->shared) return FALSE;
    if (c1->shared == c2->shared) return TRUE;
    igfxgl_set_os_avx2_enabled(icd_probe_os_avx2_safe());

    EnterCriticalSection(&g_icdCs);
    InterlockedIncrement(&c1->shared->refCount);
    old = c2->shared;
    c2->shared = c1->shared;
    LeaveCriticalSection(&g_icdCs);
    if (old) igfxgl_shared_release(old);
    return TRUE;
}

BOOL APIENTRY DrvSwapBuffers(HDC hdc) {
    IGFXGL_CTX *ctx = igfxgl_get_current_ctx();
    HWND hwnd = NULL;
    int32_t w, h;
    if (!ctx && g_tlsIdx != TLS_OUT_OF_INDEXES) {
        ctx = (IGFXGL_CTX *)TlsGetValue(g_tlsIdx);
    }
    if (!ctx && hdc) {
        HWND dcWnd = WindowFromDC(hdc);
        int i;
        igfxgl_set_os_avx2_enabled(icd_probe_os_avx2_safe());

    EnterCriticalSection(&g_icdCs);
        for (i = 0; i < IGFXGL_MAX_CTX; i++) {
            if (g_ctxs[i] &&
                (g_ctxs[i]->hdc == hdc || (dcWnd && g_ctxs[i]->hwnd == dcWnd))) {
                ctx = g_ctxs[i];
                break;
            }
        }
        LeaveCriticalSection(&g_icdCs);
    }
    if (!ctx) return FALSE;
    ctx->profSwap++;
    igfxgl_ctx_flush(ctx);
    if (ctx->fbDirty) {
        icd_present(ctx, hdc);
    }
    icd_query_dc_size(hdc, &hwnd, &w, &h);
    if (w != ctx->fb.width || h != ctx->fb.height) {
        igfxgl_ctx_resize_fb(ctx, w, h);
    }
    return TRUE;
}

BOOL APIENTRY DrvDescribeLayerPlane(HDC hdc, INT pf, INT lp, UINT cj, LPLAYERPLANEDESCRIPTOR plpd) {
    (void)hdc; (void)pf; (void)lp; (void)cj; (void)plpd;
    return FALSE;
}
INT APIENTRY DrvSetLayerPaletteEntries(HDC hdc, INT lp, INT iStart, INT cEntries, const COLORREF *pcr) {
    (void)hdc; (void)lp; (void)iStart; (void)cEntries; (void)pcr;
    return 0;
}
INT APIENTRY DrvGetLayerPaletteEntries(HDC hdc, INT lp, INT iStart, INT cEntries, COLORREF *pcr) {
    (void)hdc; (void)lp; (void)iStart; (void)cEntries; (void)pcr;
    return 0;
}
BOOL APIENTRY DrvRealizeLayerPalette(HDC hdc, INT lp, BOOL bRealize) {
    (void)hdc; (void)lp; (void)bRealize;
    return FALSE;
}
BOOL APIENTRY DrvSwapLayerBuffers(HDC hdc, UINT fuPlanes) {
    if (fuPlanes & WGL_SWAP_MAIN_PLANE) {
        return DrvSwapBuffers(hdc);
    }
    return TRUE;
}

PROC APIENTRY DrvGetProcAddress(LPCSTR lpszProc) {
    return igfxgl_state_get_proc(lpszProc);
}

BOOL WINAPI DllMainCRTStartup(HINSTANCE hInst, DWORD reason, LPVOID reserved) {
    (void)hInst;
    if (reason == DLL_PROCESS_ATTACH) {
        InitializeCriticalSection(&g_icdCs);
        g_tlsIdx = TlsAlloc();
    } else if (reason == DLL_PROCESS_DETACH) {
        /* When reserved != NULL, the process is terminating via ExitProcess:
         * OPENGL32.DLL loaded us via LoadLibraryA so our DLL_PROCESS_DETACH
         * runs BEFORE OPENGL32.DLL's DLL_PROCESS_DETACH, which will still
         * call DrvReleaseContext()/DrvDeleteContext() on remaining HGLRCs.
         * Flush any pending profile log once now, mark g_exitInProgress = 1 so
         * subsequent DrvReleaseContext/DrvDeleteContext calls skip GDI/Heap/TLS
         * teardown during ExitProcess, and leave g_icdCs/g_tlsIdx intact. */
        if (reserved != NULL) {
            int i;
            g_exitInProgress = 1;
            for (i = 0; i < IGFXGL_MAX_CTX; i++) {
                if (g_ctxs[i] && g_ctxs[i]->enableProfile) {
                    igfxgl_prof_dump(g_ctxs[i]);
                    g_ctxs[i]->enableProfile = 0;
                }
            }
            return TRUE;
        }
        {
            int i;
            for (i = 0; i < IGFXGL_MAX_CTX; i++) {
                if (g_ctxs[i]) {
                    DrvDeleteContext((DHGLRC)(ULONG_PTR)(i + 1));
                }
            }
        }
#ifdef WIN98
        if (g_hVxd98 != INVALID_HANDLE_VALUE) {
            CloseHandle(g_hVxd98);
            g_hVxd98 = INVALID_HANDLE_VALUE;
        }
        g_hda98 = NULL;
        g_vxd98Tried = 0;
#endif
        igfxgl_mt_shutdown();
        if (g_tlsIdx != TLS_OUT_OF_INDEXES) {
            TlsFree(g_tlsIdx);
            g_tlsIdx = TLS_OUT_OF_INDEXES;
        }
        DeleteCriticalSection(&g_icdCs);
    }
    return TRUE;
}
