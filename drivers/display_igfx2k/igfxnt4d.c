/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * igfxnt4d.c - Windows NT 4.0 (x86) Shadow-Buffered GDI Display Driver
 *              (paired with igfxnt4.sys video miniport under ReBIOS)
 *
 * Key architecture:
 *   - Pure freestanding NT 4.0 DDI 2.0 (0x00020000) native kernel PE32 DLL:
 *     zero CRT, zero x87/SSE/MMX, imports strictly from NT 4.0 win32k.sys.
 *   - Honors ShadowMode registry toggle via IOCTL_IGFX_QUERY_NT4_CONFIG:
 *       ShadowMode=0: direct unhooked linear framebuffer (framebuf.dll control)
 *       ShadowMode=1: STYPE_DEVICE primary surface backed by a pure engine DIB
 *                     WB RAM shadow bitmap (NOT EngAssociateSurface'd so NT 4.0
 *                     win32k.sys Eng* punt paths never conflict with hdevEng).
 *   - Fast 32bpp solid-fill & copy (incl. overlapping vertical/horizontal scroll
 *     and DC_COMPLEX clip enumeration) in WB RAM with write-only rep movsl flush
 *     to WC VRAM (eliminates the ~11.9 MB/s VRAM read bottleneck).
 *   - Exports DrvEscape for OPENGL_GETINFO -> "igfxglnt4" OpenGL 1.1+ ICD.
 *     Intentionally omits DrvDescribePixelFormat/DrvSetPixelFormat/DrvSwapBuffers
 *     so NT 4.0 opengl32.dll routes WGL pixel formats & swaps to the ICD.
 */

#define WIN32_LEAN_AND_MEAN
#include <stddef.h>
#include <windows.h>
#include <winioctl.h>
#include <winddi.h>
#include <ntddvdeo.h>
#ifndef IGFXNT4_ENABLE_SHADOW_HOOKS
#define IGFXNT4_ENABLE_SHADOW_HOOKS 1
#endif

#if IGFXNT4_ENABLE_SHADOW_HOOKS
#include "igfx_blt32.h"
#endif

#ifndef DDI_DRIVER_VERSION_NT4
#define DDI_DRIVER_VERSION_NT4    0x00020000UL
#endif
#ifndef GDI_DRIVER_VERSION
#define GDI_DRIVER_VERSION        0x4000UL
#endif
#ifndef XO_TRIVIAL
#define XO_TRIVIAL                0x00000001UL
#endif
#ifndef VIDEO_MODE_GRAPHICS
#define VIDEO_MODE_GRAPHICS       0x0002UL
#endif
#ifndef VIDEO_MODE_COLOR
#define VIDEO_MODE_COLOR          0x0001UL
#endif
#ifndef LA_GEOMETRIC
#define LA_GEOMETRIC              0x00000001UL
#endif
#ifndef PO_BEZIERS
#define PO_BEZIERS                0x00000001UL
#endif
#ifndef PO_ELLIPSE
#define PO_ELLIPSE                0x00000002UL
#endif
#ifndef PD_BEZIERS
#define PD_BEZIERS                0x00000010UL
#endif
#ifndef PD_CLOSEFIGURE
#define PD_CLOSEFIGURE            0x00000002UL
#endif
#ifndef FO_GRAY16
#define FO_GRAY16                 0x00010000UL
#endif
#ifndef FL_ZERO_MEMORY
#define FL_ZERO_MEMORY            0x00000001UL
#endif
#define NT4_DM_SPECVERSION        0x0401u
#ifndef DCR_SOLID
#define DCR_SOLID                 0UL
#endif
#ifndef DCR_DRIVER
#define DCR_DRIVER                1UL
#endif
#ifndef DCR_HALFTONE
#define DCR_HALFTONE              2UL
#endif
#ifndef DM_MONOCHROME
#define DM_MONOCHROME             0x00000002UL
#endif
#ifndef GCAPS_OPAQUERECT
#define GCAPS_OPAQUERECT          0x00000100UL
#endif
#ifndef GCAPS_MONO_DITHER
#define GCAPS_MONO_DITHER         0x00000400UL
#endif
#ifndef SPS_DECLINE
#define SPS_DECLINE               0x00000001UL
#endif
#ifndef QUERYESCSUPPORT
#define QUERYESCSUPPORT           8UL
#endif
#ifndef OPENGL_GETINFO
#define OPENGL_GETINFO            4353UL
#endif
#ifndef OPENGL_GETINFO_DRVNAME
#define OPENGL_GETINFO_DRVNAME    0UL
#endif
#define IGFX_ESC_QUERY_SSE2       0x49474653UL /* 'IGFS' */
#define IGFX_SSE2_CAP_MAGIC       0x53534532UL /* 'SSE2' (legacy pinned/mutex mode) */
#define IGFX_SSE2_GUARDED_MAGIC   0x53534547UL /* 'SSEG' (OS-wide XMM context guard active) */
#define IGFX_ESC_QUERY_PROF       0x49474650UL /* 'IGFP' */
#define IGFX_PROF_CAP_MAGIC       0x50524F46UL /* 'PROF' */

#define IGFXNT4_TAG               0x34474649UL /* 'IFG4' */
#define IOCTL_IGFX_RECORD_SHADOW      0x00232004UL
#define IOCTL_IGFX_RECORD_NT4_DIAG    0x00232010UL
#define IOCTL_IGFX_QUERY_NT4_CONFIG   0x00232014UL

typedef struct _IGFX_NT4_DIAG {
    ULONG ModeWH;       /* (cx << 16) | cy */
    ULONG BppPitch;     /* (bpp << 16) | (pitch & 0xFFFF) */
    ULONG PdevSizes;    /* (cjCaps << 16) | (cjDevInfo & 0xFFFF) */
    ULONG ReqWHBpp;     /* (reqW << 16) | (reqH & 0xFFF) | ((reqBpp & 0xFF) << 12) */
    ULONG ShadowMode;   /* active ShadowMode (0 or 1) */
    ULONG HookMask;     /* bitmask of Drv* hooks invoked */
    ULONG EngFailMask;  /* bitmask of Eng* calls that returned FALSE */
    ULONG LastFailInfo; /* packed details of last Eng* failure */
    ULONG TextStats;    /* (fastHits << 16) | fallbacks (clamped 0xFFFF) */
    ULONG RectStats;    /* (fastHits << 16) | fallbacks (clamped 0xFFFF) */
    ULONG CopyStats;    /* (fastHits << 16) | fallbacks (clamped 0xFFFF) */
    ULONG MissMask;     /* bitmask of fast-path rejection reasons */
} IGFX_NT4_DIAG;

typedef struct _IGFX_NT4_CONFIG {
    ULONG ShadowMode;
    ULONG EnableOpenGLICD;
    ULONG EnableSse2;
    ULONG EnableProfile;
} IGFX_NT4_CONFIG;

typedef struct _IGFX_GLDRVNAMERET {
    ULONG ulVersion;
    ULONG ulDriverVersion;
    WCHAR awch[MAX_PATH + 1];
} IGFX_GLDRVNAMERET;

/* Hook diagnostic bitmasks */
#define NT4_HOOK_BIT_BITBLT         (1UL << 0)
#define NT4_HOOK_BIT_COPYBITS       (1UL << 1)
#define NT4_HOOK_BIT_STRETCHBLT     (1UL << 2)
#define NT4_HOOK_BIT_TEXTOUT        (1UL << 3)
#define NT4_HOOK_BIT_PAINT          (1UL << 4)
#define NT4_HOOK_BIT_STROKEPATH     (1UL << 5)
#define NT4_HOOK_BIT_FILLPATH       (1UL << 6)
#define NT4_HOOK_BIT_STROKEANDFILL  (1UL << 7)
#define NT4_HOOK_BIT_LINETO         (1UL << 8)
#define NT4_HOOK_BIT_ESCAPE         (1UL << 9)
#define NT4_HOOK_BIT_ESC_OTHER      (1UL << 10)
#define NT4_HOOK_BIT_ESC_QUERY      (1UL << 11)
#define NT4_HOOK_BIT_ESC_SHORT      (1UL << 12)
#define NT4_HOOK_BIT_PFD            (1UL << 13)
#define NT4_HOOK_BIT_SWAP           (1UL << 14)

#if IGFXNT4_ENABLE_SHADOW_HOOKS
#define IGFXNT4_HOOKS ( \
    HOOK_BITBLT | \
    HOOK_COPYBITS | \
    HOOK_STRETCHBLT | \
    HOOK_TEXTOUT | \
    HOOK_PAINT | \
    HOOK_STROKEPATH | \
    HOOK_FILLPATH | \
    HOOK_STROKEANDFILLPATH | \
    HOOK_LINETO )
#endif

/* Exact NT 4.0 GDIINFO (272 bytes) and DEVINFO (296 bytes) prefixes.
 * NT 4.0 win32k.sys passes cjCaps=272 and cjDevInfo=296; copying min() of
 * these exact sizes also keeps us compatible with SP3-SP6+. */
#define NT4_GDIINFO_MAX_SIZE      272UL
#define NT4_DEVINFO_MAX_SIZE      296UL

#if IGFXNT4_ENABLE_SHADOW_HOOKS
typedef struct _IGFX_NT4_ENUMRECTS {
    ULONG c;
    RECTL arcl[16];
} IGFX_NT4_ENUMRECTS;
#endif

typedef struct _IGFX_NT4_PDEV {
    HANDLE        hDriver;
    HDEV          hdevEng;
    HSURF         hsurfEng;
    HSURF         hsurfShadow;
    SURFOBJ      *psoShadow;
    HPALETTE      hpalDefault;

    ULONG         ulMode;
    ULONG         cxScreen;
    ULONG         cyScreen;
    ULONG         ulBitCount;
    ULONG         bytesPerPixel;
    LONG          lDeltaScreen;
    ULONG         iBitmapFormat;
    ULONG         flRed;
    ULONG         flGreen;
    ULONG         flBlue;
    ULONG         ulFrequency;

    PBYTE         pjVideoRamBase;
    PBYTE         pjScreen;
    ULONG         cjVideoRam;
    ULONG         cjFrameBuffer;

    PBYTE         pjShadow;
    ULONG         cjShadow;
    BOOLEAN       bShadowActive;
    BOOLEAN       bEnableOpenGLICD;
    ULONG         ulSse2Mode; /* 0=off, 1='SSE2', 2='SSEG' */
    BOOLEAN       bEnableProfile;

    ULONG         diagHookReports;
    ULONG         diagStatCalls;
    ULONG         textFastHits;
    ULONG         textFallbacks;
    ULONG         rectFastHits;
    ULONG         rectFallbacks;
    ULONG         copyFastHits;
    ULONG         copyFallbacks;
    ULONG         missMask;
    IGFX_NT4_DIAG diag;
} IGFX_NT4_PDEV;

/* ---- Freestanding helpers (zero CRT, zero x87/SSE) ---------------------- */

static __inline VOID nt4_zero(VOID *dst, ULONG len) {
    ULONG i;
    volatile UCHAR *p = (volatile UCHAR *)dst;
    for (i = 0; i < len; i++) {
        p[i] = 0;
    }
}

static __inline VOID nt4_copy(VOID *dst, const VOID *src, ULONG len) {
    ULONG i;
    UCHAR *d = (UCHAR *)dst;
    const UCHAR *s = (const UCHAR *)src;
    for (i = 0; i < len; i++) {
        d[i] = s[i];
    }
}

static __inline VOID nt4_copy_wstr(WCHAR *dst, ULONG maxChars, const WCHAR *src) {
    ULONG i = 0;
    while (src[i] != 0 && i + 1u < maxChars) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}

static ULONG nt4_count_bits(ULONG mask) {
    ULONG n = 0;
    while (mask != 0UL) {
        n += (mask & 1UL);
        mask >>= 1;
    }
    return n;
}

static ULONG nt4_bpp_to_bmf(ULONG bpp) {
    switch (bpp) {
    case 8u:  return BMF_8BPP;
    case 16u: return BMF_16BPP;
    case 24u: return BMF_24BPP;
    case 32u: return BMF_32BPP;
    default:  return 0UL;
    }
}

static ULONG nt4_bpp_to_htfmt(ULONG bpp) {
    switch (bpp) {
    case 8u:  return HT_FORMAT_8BPP;
    case 16u: return HT_FORMAT_16BPP;
    case 24u: return HT_FORMAT_24BPP;
    case 32u:
    default:  return HT_FORMAT_32BPP;
    }
}

#if IGFXNT4_ENABLE_SHADOW_HOOKS
/* Integer-only conservative ceil(fabsf(fl)) for IEEE-754 float32 width. */
static LONG nt4_float_width_ceil(FLOATL fl) {
    union {
        FLOATL f;
        ULONG  u;
    } conv;
    ULONG bits, exp_raw, mant, val;
    LONG exp_unbiased;

    conv.f = fl;
    bits = conv.u;
    exp_raw = (bits >> 23) & 0xFFUL;
    mant = bits & 0x007FFFFFUL;

    if (exp_raw == 0UL) {
        return 1;
    }
    if (exp_raw == 0xFFUL) {
        return -1;
    }
    exp_unbiased = (LONG)exp_raw - 127;
    if (exp_unbiased < 0) {
        return 1;
    }
    if (exp_unbiased >= 11) {
        return 2048;
    }
    val = (0x00800000UL | mant) >> (23 - exp_unbiased);
    return (LONG)val + 1;
}

static __inline IGFXNT4_RECT nt4_to_rect(const RECTL *r) {
    IGFXNT4_RECT out;
    out.left = r->left;
    out.top = r->top;
    out.right = r->right;
    out.bottom = r->bottom;
    return out;
}
#endif

/* ---- Throttled Miniport Diagnostic Telemetry ---------------------------- */

static __inline ULONG nt4_pack16(ULONG hi, ULONG lo) {
    if (hi > 0xFFFFUL) hi = 0xFFFFUL;
    if (lo > 0xFFFFUL) lo = 0xFFFFUL;
    return (hi << 16) | lo;
}

static VOID nt4_sync_stats(IGFX_NT4_PDEV *ppdev) {
    ppdev->diag.TextStats = nt4_pack16(ppdev->textFastHits, ppdev->textFallbacks);
    ppdev->diag.RectStats = nt4_pack16(ppdev->rectFastHits, ppdev->rectFallbacks);
    ppdev->diag.CopyStats = nt4_pack16(ppdev->copyFastHits, ppdev->copyFallbacks);
    ppdev->diag.MissMask  = ppdev->missMask;
}

static VOID nt4_push_diag(IGFX_NT4_PDEV *ppdev) {
    DWORD returned = 0;
    if (!ppdev || !ppdev->hDriver) {
        return;
    }
    nt4_sync_stats(ppdev);
    EngDeviceIoControl(ppdev->hDriver,
                       IOCTL_IGFX_RECORD_NT4_DIAG,
                       &ppdev->diag, sizeof(ppdev->diag),
                       NULL, 0,
                       &returned);
}

static __inline VOID nt4_maybe_push_stats(IGFX_NT4_PDEV *ppdev) {
    if ((++ppdev->diagStatCalls & 0x0FFFUL) == 0UL) {
        nt4_push_diag(ppdev);
    }
}

static __inline VOID nt4_note_hook(IGFX_NT4_PDEV *ppdev, ULONG bit) {
    if ((ppdev->diag.HookMask & bit) == 0UL) {
        ppdev->diag.HookMask |= bit;
        if (ppdev->diagHookReports < 16UL) {
            ppdev->diagHookReports++;
            nt4_push_diag(ppdev);
        }
    }
}

#if IGFXNT4_ENABLE_SHADOW_HOOKS
static __inline VOID nt4_note_unhooked(SURFOBJ *pso, ULONG bit) {
    if (pso && pso->dhpdev) {
        IGFX_NT4_PDEV *ppdev = (IGFX_NT4_PDEV *)pso->dhpdev;
        if (!ppdev->bShadowActive && pso->hsurf == ppdev->hsurfEng) {
            nt4_note_hook(ppdev, (bit << 16));
        }
    }
}

static __inline VOID nt4_note_eng_fail(IGFX_NT4_PDEV *ppdev, ULONG bit, ULONG info) {
    if ((ppdev->diag.EngFailMask & bit) == 0UL) {
        ppdev->diag.EngFailMask |= bit;
        ppdev->diag.LastFailInfo = info;
        nt4_push_diag(ppdev);
    }
}

/* ---- Shadow -> WC VRAM Flush Helpers ------------------------------------ */

static __inline VOID nt4_flush_single(IGFX_NT4_PDEV *ppdev, SURFOBJ *pso, const IGFXNT4_RECT *prcl) {
    if (!ppdev || !ppdev->bShadowActive || !ppdev->pjScreen ||
        !pso || !pso->pvScan0 || pso->lDelta <= 0) {
        return;
    }
    igfxnt4_flush_rect_mem(ppdev->pjScreen,
                           (ULONG)ppdev->lDeltaScreen,
                           (const uint8_t *)pso->pvScan0,
                           (ULONG)pso->lDelta,
                           (int32_t)ppdev->cxScreen,
                           (int32_t)ppdev->cyScreen,
                           ppdev->bytesPerPixel,
                           prcl);
}

static VOID nt4_flush_rect(IGFX_NT4_PDEV *ppdev, SURFOBJ *pso, CLIPOBJ *pco, const RECTL *prcl) {
    IGFXNT4_RECT base, clip, inter;

    if (!ppdev || !ppdev->bShadowActive || !pso || !pso->pvScan0 || pso->lDelta <= 0) {
        return;
    }
    if (prcl) {
        IGFXNT4_RECT tmp = nt4_to_rect(prcl);
        if (!igfxnt4_norm_clip_rect((int32_t)ppdev->cxScreen, (int32_t)ppdev->cyScreen, &tmp, &base)) {
            return;
        }
    } else {
        base.left = 0;
        base.top = 0;
        base.right = (int32_t)ppdev->cxScreen;
        base.bottom = (int32_t)ppdev->cyScreen;
    }

    if (!pco || pco->iDComplexity == DC_TRIVIAL) {
        nt4_flush_single(ppdev, pso, &base);
        return;
    }

    clip = nt4_to_rect(&pco->rclBounds);
    if (!igfxnt4_intersect_rect(&base, &clip, &inter)) {
        return;
    }

    if (pco->iDComplexity == DC_RECT) {
        nt4_flush_single(ppdev, pso, &inter);
        return;
    }

    /* DC_COMPLEX: flush exact enumerated clip rects (or bounding rect if empty) */
    {
        IGFX_NT4_ENUMRECTS er;
        BOOL more;
        ULONG i;
        BOOLEAN any = FALSE;
        CLIPOBJ_cEnumStart(pco, FALSE, CT_RECTANGLES, CD_ANY, 0);
        do {
            more = CLIPOBJ_bEnum(pco, sizeof(er), (ULONG *)&er);
            if (er.c > 16UL) er.c = 16UL;
            for (i = 0; i < er.c; i++) {
                IGFXNT4_RECT sub, erRect = nt4_to_rect(&er.arcl[i]);
                if (igfxnt4_intersect_rect(&inter, &erRect, &sub)) {
                    nt4_flush_single(ppdev, pso, &sub);
                    any = TRUE;
                }
            }
        } while (more);
        if (!any) {
            nt4_flush_single(ppdev, pso, &inter);
        }
    }
}

static VOID nt4_flush_full(IGFX_NT4_PDEV *ppdev, SURFOBJ *pso) {
    IGFXNT4_RECT full;
    full.left = 0;
    full.top = 0;
    full.right = (int32_t)ppdev->cxScreen;
    full.bottom = (int32_t)ppdev->cyScreen;
    nt4_flush_single(ppdev, pso, &full);
}

static __inline IGFX_NT4_PDEV *nt4_target_pdev(SURFOBJ *pso) {
    if (pso && pso->iType == STYPE_DEVICE && pso->dhsurf) {
        IGFX_NT4_PDEV *ppdev = (IGFX_NT4_PDEV *)pso->dhsurf;
        if (ppdev->bShadowActive && pso->hsurf == ppdev->hsurfEng && ppdev->psoShadow) {
            return ppdev;
        }
    }
    return NULL;
}

static __inline SURFOBJ *nt4_shadow_surf(SURFOBJ *pso) {
    IGFX_NT4_PDEV *ppdev = nt4_target_pdev(pso);
    return ppdev ? ppdev->psoShadow : pso;
}

static __inline const RECTL *nt4_clip_bounds_or_null(CLIPOBJ *pco) {
    return (pco && pco->iDComplexity != DC_TRIVIAL) ? &pco->rclBounds : NULL;
}

static VOID nt4_path_bounds(PATHOBJ *ppo, LONG pad, RECTL *out) {
    RECTFX fx;
    PATHOBJ_vGetBounds(ppo, &fx);
    out->left   = (fx.xLeft >> 4) - pad;
    out->top    = (fx.yTop >> 4) - pad;
    out->right  = ((fx.xRight + 15) >> 4) + pad;
    out->bottom = ((fx.yBottom + 15) >> 4) + pad;
}

static LONG nt4_line_pad(const LINEATTRS *pla, BOOLEAN *useBoundsFallback) {
    *useBoundsFallback = FALSE;
    if (!pla) {
        return 1;
    }
    if (pla->fl & LA_GEOMETRIC) {
        LONG w = nt4_float_width_ceil(pla->elWidth.e);
        if (w < 0 || w > 512) {
            *useBoundsFallback = TRUE;
            return 2;
        }
        return (w / 2) + 4;
    }
    return (pla->elWidth.l > 1) ? ((pla->elWidth.l / 2) + 1) : 1;
}
#endif

/* ---- Miniport Mode Query & Palette -------------------------------------- */

static ULONG nt4_query_modes(HANDLE hDriver, VIDEO_MODE_INFORMATION **ppModes, ULONG *pStride) {
    VIDEO_NUM_MODES nm;
    DWORD returned = 0;
    ULONG bufSize;
    VIDEO_MODE_INFORMATION *modes;

    *ppModes = NULL;
    *pStride = 0;

    nt4_zero(&nm, sizeof(nm));
    if (EngDeviceIoControl(hDriver,
                           IOCTL_VIDEO_QUERY_NUM_AVAIL_MODES,
                           NULL, 0,
                           &nm, sizeof(nm),
                           &returned) != 0) {
        return 0UL;
    }
    if (nm.NumModes == 0UL || nm.ModeInformationLength < 72UL) {
        return 0UL;
    }
    bufSize = nm.NumModes * nm.ModeInformationLength;
    modes = (VIDEO_MODE_INFORMATION *)EngAllocMem(FL_ZERO_MEMORY, bufSize, IGFXNT4_TAG);
    if (!modes) {
        return 0UL;
    }
    if (EngDeviceIoControl(hDriver,
                           IOCTL_VIDEO_QUERY_AVAIL_MODES,
                           NULL, 0,
                           modes, bufSize,
                           &returned) != 0) {
        EngFreeMem(modes);
        return 0UL;
    }
    *ppModes = modes;
    *pStride = nm.ModeInformationLength;
    return nm.NumModes;
}

static BOOLEAN nt4_mode_valid(const VIDEO_MODE_INFORMATION *m) {
    if (!m) return FALSE;
    if ((m->AttributeFlags & (VIDEO_MODE_GRAPHICS | VIDEO_MODE_COLOR)) !=
        (VIDEO_MODE_GRAPHICS | VIDEO_MODE_COLOR)) {
        return FALSE;
    }
    if (m->NumberOfPlanes != 1u) return FALSE;
    if (m->VisScreenWidth < 640u || m->VisScreenHeight < 480u) return FALSE;
    if (m->BitsPerPlane != 8u && m->BitsPerPlane != 16u &&
        m->BitsPerPlane != 24u && m->BitsPerPlane != 32u) {
        return FALSE;
    }
    if (m->ScreenStride < m->VisScreenWidth * (m->BitsPerPlane >> 3)) return FALSE;
    return TRUE;
}

static HPALETTE nt4_create_palette(const IGFX_NT4_PDEV *ppdev) {
    static const ULONG kSysPalLo[10] = {
        0x000000UL, 0x000080UL, 0x008000UL, 0x008080UL, 0x800000UL,
        0x800080UL, 0x808000UL, 0xC0C0C0UL, 0xC0DCC0UL, 0xF0CAA6UL
    };
    static const ULONG kSysPalHi[10] = {
        0xF0FBFFUL, 0xA4A0A0UL, 0x808080UL, 0x0000FFUL, 0x00FF00UL,
        0x00FFFFUL, 0xFF0000UL, 0xFF00FFUL, 0xFFFF00UL, 0xFFFFFFUL
    };

    if (ppdev->ulBitCount != 8u) {
        return EngCreatePalette(PAL_BITFIELDS, 0, NULL,
                                ppdev->flRed, ppdev->flGreen, ppdev->flBlue);
    }
    {
        ULONG *entries = (ULONG *)EngAllocMem(FL_ZERO_MEMORY, 256u * sizeof(ULONG), IGFXNT4_TAG);
        HPALETTE hpal;
        ULONG i;
        if (!entries) {
            return NULL;
        }
        for (i = 0; i < 10u; i++) {
            entries[i] = kSysPalLo[i];
            entries[246u + i] = kSysPalHi[i];
        }
        for (i = 10u; i < 246u; i++) {
            ULONG idx = i - 10u;
            ULONG r = ((idx / 36u) * 255u) / 5u;
            ULONG g = (((idx / 6u) % 6u) * 255u) / 5u;
            ULONG b = ((idx % 6u) * 255u) / 5u;
            entries[i] = r | (g << 8) | (b << 16);
        }
        hpal = EngCreatePalette(PAL_INDEXED, 256u, entries, 0, 0, 0);
        EngFreeMem(entries);
        return hpal;
    }
}

/* ---- Exact NT 4.0 framebuf.dll Default Fonts ---------------------------- */

static const LOGFONTW g_SystemFont = {
    16, 7, 0, 0, 700, 0, 0, 0,
    ANSI_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY,
    VARIABLE_PITCH | FF_DONTCARE, L"System"
};
static const LOGFONTW g_AnsiVarFont = {
    12, 9, 0, 0, 400, 0, 0, 0,
    ANSI_CHARSET, OUT_DEFAULT_PRECIS, CLIP_STROKE_PRECIS, PROOF_QUALITY,
    VARIABLE_PITCH | FF_DONTCARE, L"MS Sans Serif"
};
static const LOGFONTW g_AnsiFixFont = {
    12, 9, 0, 0, 400, 0, 0, 0,
    ANSI_CHARSET, OUT_DEFAULT_PRECIS, CLIP_STROKE_PRECIS, PROOF_QUALITY,
    FIXED_PITCH | FF_DONTCARE, L"Courier"
};

/* ---- Core NT 4.0 DDI Entry Points --------------------------------------- */

static ULONG APIENTRY IgfxNt4GetModes(HANDLE hDriver, ULONG cjSize, DEVMODEW *pdm) {
    VIDEO_MODE_INFORMATION *modes = NULL;
    ULONG stride = 0;
    ULONG count, validCount = 0, i;

    count = nt4_query_modes(hDriver, &modes, &stride);
    if (count == 0UL || !modes) {
        return 0UL;
    }
    for (i = 0; i < count; i++) {
        const VIDEO_MODE_INFORMATION *vm =
            (const VIDEO_MODE_INFORMATION *)((const BYTE *)modes + i * stride);
        if (nt4_mode_valid(vm)) {
            validCount++;
        }
    }
    if (!pdm) {
        EngFreeMem(modes);
        return validCount * (ULONG)sizeof(DEVMODEW);
    }
    {
        ULONG outMax = cjSize / (ULONG)sizeof(DEVMODEW);
        ULONG outIdx = 0;
        for (i = 0; i < count && outIdx < outMax; i++) {
            const VIDEO_MODE_INFORMATION *vm =
                (const VIDEO_MODE_INFORMATION *)((const BYTE *)modes + i * stride);
            DEVMODEW *dm;
            if (!nt4_mode_valid(vm)) {
                continue;
            }
            dm = &pdm[outIdx++];
            nt4_zero(dm, sizeof(*dm));
            nt4_copy_wstr(dm->dmDeviceName, CCHDEVICENAME, L"igfxnt4d");
            dm->dmSpecVersion = NT4_DM_SPECVERSION;
            dm->dmDriverVersion = NT4_DM_SPECVERSION;
            dm->dmSize = sizeof(DEVMODEW);
            dm->dmDriverExtra = 0;
            dm->dmBitsPerPel = vm->BitsPerPlane;
            dm->dmPelsWidth = vm->VisScreenWidth;
            dm->dmPelsHeight = vm->VisScreenHeight;
            dm->dmDisplayFrequency = vm->Frequency ? vm->Frequency : 60UL;
            dm->dmDisplayFlags = 0;
            dm->dmFields = DM_BITSPERPEL | DM_PELSWIDTH | DM_PELSHEIGHT |
                           DM_DISPLAYFREQUENCY | DM_DISPLAYFLAGS;
        }
        EngFreeMem(modes);
        return outIdx * (ULONG)sizeof(DEVMODEW);
    }
}

static DHPDEV APIENTRY IgfxNt4EnablePDEV(
    DEVMODEW *pdm,
    LPWSTR pwszLogAddress,
    ULONG cPat,
    HSURF *phsurfPatterns,
    ULONG cjCaps,
    ULONG *pdevcaps,
    ULONG cjDevInfo,
    DEVINFO *pdi,
    HDEV hdev,
    LPWSTR pwszDeviceName,
    HANDLE hDriver)
{
    VIDEO_MODE_INFORMATION *modes = NULL;
    const VIDEO_MODE_INFORMATION *chosen = NULL;
    ULONG stride = 0, count, i;
    IGFX_NT4_PDEV *ppdev;
    GDIINFO gdi;
    DEVINFO dev;

    (void)pwszLogAddress;
    (void)cPat;
    (void)phsurfPatterns;
    (void)hdev;
    (void)pwszDeviceName;

    ppdev = (IGFX_NT4_PDEV *)EngAllocMem(FL_ZERO_MEMORY, sizeof(IGFX_NT4_PDEV), IGFXNT4_TAG);
    if (!ppdev) {
        return NULL;
    }
    ppdev->hDriver = hDriver;
    ppdev->bEnableOpenGLICD = TRUE;

    count = nt4_query_modes(hDriver, &modes, &stride);
    if (count == 0UL || !modes) {
        EngFreeMem(ppdev);
        return NULL;
    }

    if (pdm && pdm->dmPelsWidth != 0UL && pdm->dmPelsHeight != 0UL && pdm->dmBitsPerPel != 0UL) {
        ppdev->diag.ReqWHBpp = ((pdm->dmPelsWidth & 0xFFFFUL) << 16) |
                               ((pdm->dmPelsHeight & 0xFFFUL)) |
                               ((pdm->dmBitsPerPel & 0xFFUL) << 12);
        for (i = 0; i < count; i++) {
            const VIDEO_MODE_INFORMATION *vm =
                (const VIDEO_MODE_INFORMATION *)((const BYTE *)modes + i * stride);
            if (!nt4_mode_valid(vm)) continue;
            if (vm->VisScreenWidth == pdm->dmPelsWidth &&
                vm->VisScreenHeight == pdm->dmPelsHeight &&
                vm->BitsPerPlane == pdm->dmBitsPerPel) {
                if (!chosen || (pdm->dmDisplayFrequency != 0UL &&
                                vm->Frequency == pdm->dmDisplayFrequency)) {
                    chosen = vm;
                    if (pdm->dmDisplayFrequency != 0UL &&
                        vm->Frequency == pdm->dmDisplayFrequency) {
                        break;
                    }
                }
            }
        }
    }
    if (!chosen) {
        ULONG bestArea = 0UL;
        for (i = 0; i < count; i++) {
            const VIDEO_MODE_INFORMATION *vm =
                (const VIDEO_MODE_INFORMATION *)((const BYTE *)modes + i * stride);
            if (nt4_mode_valid(vm) && vm->BitsPerPlane == 32u) {
                ULONG area = vm->VisScreenWidth * vm->VisScreenHeight;
                if (area > bestArea) {
                    bestArea = area;
                    chosen = vm;
                }
            }
        }
    }
    if (!chosen) {
        for (i = 0; i < count; i++) {
            const VIDEO_MODE_INFORMATION *vm =
                (const VIDEO_MODE_INFORMATION *)((const BYTE *)modes + i * stride);
            if (nt4_mode_valid(vm)) {
                chosen = vm;
                break;
            }
        }
    }
    if (!chosen) {
        EngFreeMem(modes);
        EngFreeMem(ppdev);
        return NULL;
    }

    ppdev->ulMode = chosen->ModeIndex;
    ppdev->cxScreen = chosen->VisScreenWidth;
    ppdev->cyScreen = chosen->VisScreenHeight;
    ppdev->ulBitCount = chosen->BitsPerPlane;
    ppdev->bytesPerPixel = chosen->BitsPerPlane >> 3;
    ppdev->lDeltaScreen = (LONG)chosen->ScreenStride;
    ppdev->iBitmapFormat = nt4_bpp_to_bmf(chosen->BitsPerPlane);
    ppdev->flRed = chosen->RedMask;
    ppdev->flGreen = chosen->GreenMask;
    ppdev->flBlue = chosen->BlueMask;
    ppdev->ulFrequency = chosen->Frequency ? chosen->Frequency : 60UL;
    ppdev->cjShadow = (ULONG)ppdev->lDeltaScreen * ppdev->cyScreen;

    ppdev->diag.ModeWH = ((ppdev->cxScreen & 0xFFFFUL) << 16) | (ppdev->cyScreen & 0xFFFFUL);
    ppdev->diag.BppPitch = ((ppdev->ulBitCount & 0xFFFFUL) << 16) | ((ULONG)ppdev->lDeltaScreen & 0xFFFFUL);
    ppdev->diag.PdevSizes = ((cjCaps & 0xFFFFUL) << 16) | (cjDevInfo & 0xFFFFUL);

    /* Fill GDIINFO matching NT 4.0 framebuf.dll exactly */
    nt4_zero(&gdi, sizeof(gdi));
    gdi.ulVersion = GDI_DRIVER_VERSION;
    gdi.ulTechnology = DT_RASDISPLAY;
    gdi.ulHorzSize = chosen->XMillimeter ? chosen->XMillimeter : 320UL;
    gdi.ulVertSize = chosen->YMillimeter ? chosen->YMillimeter : 240UL;
    gdi.ulHorzRes = ppdev->cxScreen;
    gdi.ulVertRes = ppdev->cyScreen;
    gdi.cBitsPixel = ppdev->ulBitCount;
    gdi.cPlanes = 1UL;
    gdi.ulNumColors = (ppdev->ulBitCount == 8u) ? 20UL : (ULONG)-1L;
    gdi.flRaster = 0UL;
    gdi.ulLogPixelsX = (pdm && pdm->dmLogPixels) ? (ULONG)pdm->dmLogPixels : 96UL;
    gdi.ulLogPixelsY = gdi.ulLogPixelsX;
    gdi.flTextCaps = TC_RA_ABLE;
    gdi.ulDACRed = (ppdev->ulBitCount == 8u) ? 6UL : nt4_count_bits(ppdev->flRed);
    gdi.ulDACGreen = (ppdev->ulBitCount == 8u) ? 6UL : nt4_count_bits(ppdev->flGreen);
    gdi.ulDACBlue = (ppdev->ulBitCount == 8u) ? 6UL : nt4_count_bits(ppdev->flBlue);
    if (gdi.ulDACRed == 0UL) gdi.ulDACRed = 8UL;
    if (gdi.ulDACGreen == 0UL) gdi.ulDACGreen = 8UL;
    if (gdi.ulDACBlue == 0UL) gdi.ulDACBlue = 8UL;
    gdi.ulAspectX = 36UL;
    gdi.ulAspectY = 36UL;
    gdi.ulAspectXY = 51UL;
    gdi.xStyleStep = 1L;
    gdi.yStyleStep = 1L;
    gdi.denStyleStep = 3L;
    gdi.ptlPhysOffset.x = 0L;
    gdi.ptlPhysOffset.y = 0L;
    gdi.szlPhysSize.cx = 0L;
    gdi.szlPhysSize.cy = 0L;
    gdi.ulNumPalReg = (ppdev->ulBitCount == 8u) ? 256UL : 0UL;
    gdi.ciDevice.Red.x = 6700;      gdi.ciDevice.Red.y = 3300;
    gdi.ciDevice.Green.x = 2100;    gdi.ciDevice.Green.y = 7100;
    gdi.ciDevice.Blue.x = 1400;     gdi.ciDevice.Blue.y = 800;
    gdi.ciDevice.AlignmentWhite.x = 3127;
    gdi.ciDevice.AlignmentWhite.y = 3290;
    gdi.ciDevice.RedGamma = 20000;
    gdi.ciDevice.GreenGamma = 20000;
    gdi.ciDevice.BlueGamma = 20000;
    gdi.ulDevicePelsDPI = 0UL;
    gdi.ulPrimaryOrder = PRIMARY_ORDER_CBA;
    gdi.ulHTPatternSize = HT_PATSIZE_4x4_M;
    gdi.ulHTOutputFormat = nt4_bpp_to_htfmt(ppdev->ulBitCount);
    gdi.flHTFlags = HT_FLAG_ADDITIVE_PRIMS;
    gdi.ulVRefresh = ppdev->ulFrequency;
    gdi.ulBltAlignment = 1UL;
    gdi.ulPanningHorzRes = ppdev->cxScreen;
    gdi.ulPanningVertRes = ppdev->cyScreen;
    gdi.xPanningAlignment = 0UL;
    gdi.yPanningAlignment = 0UL;

    /* Fill DEVINFO matching NT 4.0 framebuf.dll exactly */
    nt4_zero(&dev, sizeof(dev));
    dev.flGraphicsCaps = GCAPS_OPAQUERECT | GCAPS_MONO_DITHER |
                         ((ppdev->ulBitCount == 8u) ? GCAPS_PALMANAGED : 0UL);
    dev.lfDefaultFont = g_SystemFont;
    dev.lfAnsiVarFont = g_AnsiVarFont;
    dev.lfAnsiFixFont = g_AnsiFixFont;
    dev.cFonts = 0UL;
    dev.iDitherFormat = ppdev->iBitmapFormat;
    dev.cxDither = 8u;
    dev.cyDither = 8u;
    dev.hpalDefault = nt4_create_palette(ppdev);
    ppdev->hpalDefault = dev.hpalDefault;

    EngFreeMem(modes);

    if (!dev.hpalDefault) {
        EngFreeMem(ppdev);
        return NULL;
    }

    if (pdevcaps && cjCaps > 0UL) {
        ULONG capMax = (NT4_GDIINFO_MAX_SIZE < (ULONG)sizeof(gdi))
                       ? NT4_GDIINFO_MAX_SIZE : (ULONG)sizeof(gdi);
        ULONG n = (cjCaps < capMax) ? cjCaps : capMax;
        nt4_copy(pdevcaps, &gdi, n);
    }
    if (pdi && cjDevInfo > 0UL) {
        ULONG devMax = (NT4_DEVINFO_MAX_SIZE < (ULONG)sizeof(dev))
                       ? NT4_DEVINFO_MAX_SIZE : (ULONG)sizeof(dev);
        ULONG n = (cjDevInfo < devMax) ? cjDevInfo : devMax;
        nt4_copy(pdi, &dev, n);
    }

    nt4_push_diag(ppdev);
    return (DHPDEV)ppdev;
}

static VOID APIENTRY IgfxNt4CompletePDEV(DHPDEV dhpdev, HDEV hdev) {
    IGFX_NT4_PDEV *ppdev = (IGFX_NT4_PDEV *)dhpdev;
    if (ppdev) {
        ppdev->hdevEng = hdev;
    }
}

static VOID APIENTRY IgfxNt4DisablePDEV(DHPDEV dhpdev) {
    IGFX_NT4_PDEV *ppdev = (IGFX_NT4_PDEV *)dhpdev;
    if (!ppdev) {
        return;
    }
    if (ppdev->hpalDefault) {
        EngDeletePalette(ppdev->hpalDefault);
        ppdev->hpalDefault = NULL;
    }
    EngFreeMem(ppdev);
}

static HSURF APIENTRY IgfxNt4EnableSurface(DHPDEV dhpdev) {
    IGFX_NT4_PDEV *ppdev = (IGFX_NT4_PDEV *)dhpdev;
    VIDEO_MODE vmode;
    VIDEO_MEMORY vm;
    VIDEO_MEMORY_INFORMATION vmi;
    IGFX_NT4_CONFIG cfg;
    DWORD returned = 0;
    SIZEL sizl;
    ULONG shadowDiag = 0UL;

    if (!ppdev) {
        return NULL;
    }

    nt4_zero(&cfg, sizeof(cfg));
    cfg.ShadowMode = 0UL;
    cfg.EnableOpenGLICD = 1UL;
    cfg.EnableSse2 = 0UL;
    if (EngDeviceIoControl(ppdev->hDriver,
                           IOCTL_IGFX_QUERY_NT4_CONFIG,
                           NULL, 0,
                           &cfg, sizeof(cfg),
                           &returned) != 0) {
        cfg.ShadowMode = 0UL;
        cfg.EnableOpenGLICD = 1UL;
        cfg.EnableSse2 = 0UL;
        returned = 0;
    }
    ppdev->bEnableOpenGLICD = (cfg.EnableOpenGLICD != 0UL) ? TRUE : FALSE;
    ppdev->ulSse2Mode = (returned >= 3UL * sizeof(ULONG)) ? cfg.EnableSse2 : 0UL;
    ppdev->bEnableProfile = (returned >= sizeof(IGFX_NT4_CONFIG) && cfg.EnableProfile != 0UL) ? TRUE : FALSE;
#if IGFXNT4_ENABLE_SHADOW_HOOKS
    ppdev->diag.ShadowMode = cfg.ShadowMode;
#else
    ppdev->diag.ShadowMode = 0UL;
#endif

    nt4_zero(&vmode, sizeof(vmode));
    vmode.RequestedMode = ppdev->ulMode;
    if (EngDeviceIoControl(ppdev->hDriver,
                           IOCTL_VIDEO_SET_CURRENT_MODE,
                           &vmode, sizeof(vmode),
                           NULL, 0,
                           &returned) != 0) {
        return NULL;
    }

    nt4_zero(&vm, sizeof(vm));
    nt4_zero(&vmi, sizeof(vmi));
    if (EngDeviceIoControl(ppdev->hDriver,
                           IOCTL_VIDEO_MAP_VIDEO_MEMORY,
                           &vm, sizeof(vm),
                           &vmi, sizeof(vmi),
                           &returned) != 0) {
        return NULL;
    }

    ppdev->pjVideoRamBase = (PBYTE)vmi.VideoRamBase;
    ppdev->pjScreen = (PBYTE)vmi.FrameBufferBase;
    ppdev->cjVideoRam = vmi.VideoRamLength;
    ppdev->cjFrameBuffer = vmi.FrameBufferLength;
    if (!ppdev->pjScreen || vmi.FrameBufferLength < ppdev->cjShadow) {
        goto fail_unmap;
    }

    sizl.cx = (LONG)ppdev->cxScreen;
    sizl.cy = (LONG)ppdev->cyScreen;

#if IGFXNT4_ENABLE_SHADOW_HOOKS
    if (cfg.ShadowMode != 0UL) {
        /* Pure engine-managed WB RAM shadow DIB (NOT EngAssociateSurface'd so
         * NT 4.0 win32k.sys Eng* punt paths never conflict with hdevEng). */
        ppdev->hsurfShadow = (HSURF)EngCreateBitmap(sizl,
                                                    ppdev->lDeltaScreen,
                                                    ppdev->iBitmapFormat,
                                                    BMF_TOPDOWN,
                                                    NULL);
        if (ppdev->hsurfShadow) {
            shadowDiag = 1UL;
        } else {
            ppdev->pjShadow = (PBYTE)EngAllocMem(FL_ZERO_MEMORY, ppdev->cjShadow, IGFXNT4_TAG);
            if (ppdev->pjShadow) {
                ppdev->hsurfShadow = (HSURF)EngCreateBitmap(sizl,
                                                            ppdev->lDeltaScreen,
                                                            ppdev->iBitmapFormat,
                                                            BMF_TOPDOWN,
                                                            ppdev->pjShadow);
                if (ppdev->hsurfShadow) {
                    shadowDiag = 2UL;
                }
            }
        }

        if (ppdev->hsurfShadow) {
            ppdev->psoShadow = EngLockSurface(ppdev->hsurfShadow);
            if (ppdev->psoShadow && ppdev->psoShadow->pvScan0 && ppdev->psoShadow->lDelta > 0) {
                ppdev->hsurfEng = EngCreateDeviceSurface((DHSURF)ppdev, sizl, ppdev->iBitmapFormat);
                if (ppdev->hsurfEng) {
                    if (EngAssociateSurface(ppdev->hsurfEng, ppdev->hdevEng, IGFXNT4_HOOKS)) {
                        ppdev->bShadowActive = TRUE;
                        nt4_flush_full(ppdev, ppdev->psoShadow);
                        EngDeviceIoControl(ppdev->hDriver,
                                           IOCTL_IGFX_RECORD_SHADOW,
                                           &shadowDiag, sizeof(shadowDiag),
                                           NULL, 0,
                                           &returned);
                        nt4_push_diag(ppdev);
                        return ppdev->hsurfEng;
                    }
                    EngDeleteSurface(ppdev->hsurfEng);
                    ppdev->hsurfEng = NULL;
                }
            }
            if (ppdev->psoShadow) {
                EngUnlockSurface(ppdev->psoShadow);
                ppdev->psoShadow = NULL;
            }
            EngDeleteSurface(ppdev->hsurfShadow);
            ppdev->hsurfShadow = NULL;
        }
        if (ppdev->pjShadow) {
            EngFreeMem(ppdev->pjShadow);
            ppdev->pjShadow = NULL;
        }
    }
#endif

    /* ShadowMode=0 or graceful fallback: direct unhooked linear framebuffer */
    ppdev->bShadowActive = FALSE;
    ppdev->hsurfEng = (HSURF)EngCreateBitmap(sizl,
                                             ppdev->lDeltaScreen,
                                             ppdev->iBitmapFormat,
                                             BMF_TOPDOWN,
                                             ppdev->pjScreen);
    if (ppdev->hsurfEng) {
        if (EngAssociateSurface(ppdev->hsurfEng, ppdev->hdevEng, 0UL)) {
            shadowDiag = 3UL;
            EngDeviceIoControl(ppdev->hDriver,
                               IOCTL_IGFX_RECORD_SHADOW,
                               &shadowDiag, sizeof(shadowDiag),
                               NULL, 0,
                               &returned);
            nt4_push_diag(ppdev);
            return ppdev->hsurfEng;
        }
        EngDeleteSurface(ppdev->hsurfEng);
        ppdev->hsurfEng = NULL;
    }

fail_unmap:
    if (ppdev->pjVideoRamBase) {
        nt4_zero(&vm, sizeof(vm));
        vm.RequestedVirtualAddress = ppdev->pjVideoRamBase;
        EngDeviceIoControl(ppdev->hDriver,
                           IOCTL_VIDEO_UNMAP_VIDEO_MEMORY,
                           &vm, sizeof(vm),
                           NULL, 0,
                           &returned);
        ppdev->pjVideoRamBase = NULL;
        ppdev->pjScreen = NULL;
    }
    return NULL;
}

static VOID APIENTRY IgfxNt4DisableSurface(DHPDEV dhpdev) {
    IGFX_NT4_PDEV *ppdev = (IGFX_NT4_PDEV *)dhpdev;
    VIDEO_MEMORY vm;
    DWORD returned = 0;

    if (!ppdev) {
        return;
    }
    nt4_push_diag(ppdev);
    ppdev->bShadowActive = FALSE;

    if (ppdev->hsurfEng) {
        EngDeleteSurface(ppdev->hsurfEng);
        ppdev->hsurfEng = NULL;
    }
    if (ppdev->psoShadow) {
        EngUnlockSurface(ppdev->psoShadow);
        ppdev->psoShadow = NULL;
    }
    if (ppdev->hsurfShadow) {
        EngDeleteSurface(ppdev->hsurfShadow);
        ppdev->hsurfShadow = NULL;
    }
    if (ppdev->pjShadow) {
        EngFreeMem(ppdev->pjShadow);
        ppdev->pjShadow = NULL;
    }
    if (ppdev->pjVideoRamBase) {
        nt4_zero(&vm, sizeof(vm));
        vm.RequestedVirtualAddress = ppdev->pjVideoRamBase;
        EngDeviceIoControl(ppdev->hDriver,
                           IOCTL_VIDEO_UNMAP_VIDEO_MEMORY,
                           &vm, sizeof(vm),
                           NULL, 0,
                           &returned);
        ppdev->pjVideoRamBase = NULL;
        ppdev->pjScreen = NULL;
        ppdev->cjVideoRam = 0UL;
        ppdev->cjFrameBuffer = 0UL;
    }
}

static BOOL APIENTRY IgfxNt4AssertMode(DHPDEV dhpdev, BOOL bEnable) {
    IGFX_NT4_PDEV *ppdev = (IGFX_NT4_PDEV *)dhpdev;
    DWORD returned = 0;

    if (!ppdev) {
        return FALSE;
    }
    if (!bEnable) {
        nt4_push_diag(ppdev);
        EngDeviceIoControl(ppdev->hDriver,
                           IOCTL_VIDEO_RESET_DEVICE,
                           NULL, 0,
                           NULL, 0,
                           &returned);
        return TRUE;
    }
    {
        VIDEO_MODE vmode;
        nt4_zero(&vmode, sizeof(vmode));
        vmode.RequestedMode = ppdev->ulMode;
        if (EngDeviceIoControl(ppdev->hDriver,
                               IOCTL_VIDEO_SET_CURRENT_MODE,
                               &vmode, sizeof(vmode),
                               NULL, 0,
                               &returned) != 0) {
            return FALSE;
        }
#if IGFXNT4_ENABLE_SHADOW_HOOKS
        if (ppdev->bShadowActive && ppdev->psoShadow) {
            nt4_flush_full(ppdev, ppdev->psoShadow);
        }
#endif
        return TRUE;
    }
}

static ULONG APIENTRY IgfxNt4DitherColor(
    DHPDEV dhpdev,
    ULONG iMode,
    ULONG rgb,
    ULONG *pul)
{
    static const UCHAR kMonoDitherRow[64] = {
        0, 4, 0, 4, 2, 6, 2, 6, 0, 4, 0, 4, 2, 6, 2, 6,
        1, 5, 1, 5, 3, 7, 3, 7, 1, 5, 1, 5, 3, 7, 3, 7,
        0, 4, 0, 4, 2, 6, 2, 6, 0, 4, 0, 4, 2, 6, 2, 6,
        1, 5, 1, 5, 3, 7, 3, 7, 1, 5, 1, 5, 3, 7, 3, 7
    };
    static const UCHAR kMonoDitherBit[64] = {
        0x80, 0x08, 0x08, 0x80, 0x20, 0x02, 0x02, 0x20,
        0x20, 0x02, 0x02, 0x20, 0x80, 0x08, 0x08, 0x80,
        0x40, 0x04, 0x04, 0x40, 0x10, 0x01, 0x01, 0x10,
        0x10, 0x01, 0x01, 0x10, 0x40, 0x04, 0x04, 0x40,
        0x40, 0x04, 0x04, 0x40, 0x10, 0x01, 0x01, 0x10,
        0x10, 0x01, 0x01, 0x10, 0x40, 0x04, 0x04, 0x40,
        0x80, 0x08, 0x08, 0x80, 0x20, 0x02, 0x02, 0x20,
        0x20, 0x02, 0x02, 0x20, 0x80, 0x08, 0x08, 0x80
    };

    (void)dhpdev;
    if (!pul) {
        return DCR_HALFTONE;
    }
    if (iMode == DM_MONOCHROME) {
        ULONG r = rgb & 0xFFUL;
        ULONG g = (rgb >> 8) & 0xFFUL;
        ULONG b = (rgb >> 16) & 0xFFUL;
        ULONG gray = ((77UL * r + 151UL * g + 28UL * b) >> 8) & 0xFFUL;
        ULONG count = (gray + 1UL) >> 2;
        ULONG i;

        if (count > 64UL) {
            count = 64UL;
        }
        for (i = 0; i < 8UL; i++) {
            pul[i] = 0UL;
        }
        for (i = 0; i < count; i++) {
            pul[kMonoDitherRow[i]] |= (ULONG)kMonoDitherBit[i];
        }
        return DCR_DRIVER;
    }
    return DCR_HALFTONE;
}

static ULONG APIENTRY IgfxNt4SetPointerShape(
    SURFOBJ *pso, SURFOBJ *psoMask, SURFOBJ *psoColor, XLATEOBJ *pxlo,
    LONG xHot, LONG yHot, LONG x, LONG y, RECTL *prcl, FLONG fl)
{
    (void)pso; (void)psoMask; (void)psoColor; (void)pxlo;
    (void)xHot; (void)yHot; (void)x; (void)y; (void)prcl; (void)fl;
    return SPS_DECLINE;
}

static VOID APIENTRY IgfxNt4MovePointer(SURFOBJ *pso, LONG x, LONG y, RECTL *prcl) {
    (void)pso; (void)x; (void)y; (void)prcl;
}

static BOOL APIENTRY IgfxNt4SetPalette(
    DHPDEV dhpdev,
    PALOBJ *ppalo,
    FLONG fl,
    ULONG iStart,
    ULONG cColors)
{
    IGFX_NT4_PDEV *ppdev = (IGFX_NT4_PDEV *)dhpdev;
    ULONG bufSize;
    VIDEO_CLUT *clut;
    DWORD returned = 0;
    BOOL ok = FALSE;

    (void)fl;
    if (!ppdev || !ppalo || cColors == 0UL || cColors > 256UL || iStart + cColors > 256UL) {
        return FALSE;
    }
    if (ppdev->ulBitCount != 8u) {
        return TRUE;
    }
    bufSize = (ULONG)FIELD_OFFSET(VIDEO_CLUT, LookupTable) + cColors * (ULONG)sizeof(VIDEO_CLUTDATA);
    clut = (VIDEO_CLUT *)EngAllocMem(FL_ZERO_MEMORY, bufSize, IGFXNT4_TAG);
    if (!clut) {
        return FALSE;
    }
    clut->NumEntries = (USHORT)cColors;
    clut->FirstEntry = (USHORT)iStart;
    if (PALOBJ_cGetColors(ppalo, iStart, cColors, (ULONG *)clut->LookupTable) == cColors) {
        if (EngDeviceIoControl(ppdev->hDriver,
                               IOCTL_VIDEO_SET_COLOR_REGISTERS,
                               clut, bufSize,
                               NULL, 0,
                               &returned) == 0) {
            ok = TRUE;
        }
    }
    EngFreeMem(clut);
    return ok;
}

#if IGFXNT4_ENABLE_SHADOW_HOOKS
/* ---- Fast 32bpp In-Shadow Blitters (TRIVIAL / RECT / COMPLEX) ----------- */

static BOOLEAN nt4_fast_solid_fill32(
    IGFX_NT4_PDEV *ppdev,
    SURFOBJ *pso,
    CLIPOBJ *pco,
    const RECTL *prclTrg,
    ULONG color)
{
    IGFXNT4_RECT r, clip, inter;

    if (!ppdev || !pso || !pso->pvScan0 || pso->lDelta <= 0 || !prclTrg ||
        ppdev->ulBitCount != 32u || pso->iBitmapFormat != BMF_32BPP) {
        return FALSE;
    }
    {
        IGFXNT4_RECT tmp = nt4_to_rect(prclTrg);
        if (!igfxnt4_norm_clip_rect((int32_t)ppdev->cxScreen, (int32_t)ppdev->cyScreen, &tmp, &r)) {
            return TRUE;
        }
    }
    if (!pco || pco->iDComplexity == DC_TRIVIAL) {
        igfxnt4_solid_fill32_dual((uint8_t *)pso->pvScan0, (ULONG)pso->lDelta,
                                  (uint8_t *)ppdev->pjScreen, (ULONG)ppdev->lDeltaScreen,
                                  &r, color);
        return TRUE;
    }
    clip = nt4_to_rect(&pco->rclBounds);
    if (!igfxnt4_intersect_rect(&r, &clip, &inter)) {
        return TRUE;
    }
    if (pco->iDComplexity == DC_RECT) {
        igfxnt4_solid_fill32_dual((uint8_t *)pso->pvScan0, (ULONG)pso->lDelta,
                                  (uint8_t *)ppdev->pjScreen, (ULONG)ppdev->lDeltaScreen,
                                  &inter, color);
        return TRUE;
    }
    {
        IGFX_NT4_ENUMRECTS er;
        BOOL more;
        ULONG i;
        CLIPOBJ_cEnumStart(pco, FALSE, CT_RECTANGLES, CD_ANY, 0);
        do {
            more = CLIPOBJ_bEnum(pco, sizeof(er), (ULONG *)&er);
            if (er.c > 16UL) er.c = 16UL;
            for (i = 0; i < er.c; i++) {
                IGFXNT4_RECT sub, erRect = nt4_to_rect(&er.arcl[i]);
                if (igfxnt4_intersect_rect(&inter, &erRect, &sub)) {
                    igfxnt4_solid_fill32_dual((uint8_t *)pso->pvScan0, (ULONG)pso->lDelta,
                                              (uint8_t *)ppdev->pjScreen, (ULONG)ppdev->lDeltaScreen,
                                              &sub, color);
                }
            }
        } while (more);
    }
    return TRUE;
}

static BOOLEAN nt4_fast_copy32(
    IGFX_NT4_PDEV *ppdev,
    SURFOBJ *psoDest,
    SURFOBJ *psoSrc,
    CLIPOBJ *pco,
    XLATEOBJ *pxlo,
    const RECTL *prclDest,
    const POINTL *pptlSrc)
{
    IGFXNT4_RECT r, clip, inter;
    LONG w, h, srcX, srcY;

    if (!ppdev || !psoDest || !psoSrc || !psoDest->pvScan0 || !psoSrc->pvScan0 ||
        !prclDest || !pptlSrc || ppdev->ulBitCount != 32u ||
        psoDest->iBitmapFormat != BMF_32BPP || psoDest->lDelta <= 0) {
        if (ppdev) {
            ppdev->copyFallbacks++;
            ppdev->missMask |= (1UL << 18);
            nt4_maybe_push_stats(ppdev);
        }
        return FALSE;
    }
    if (psoSrc->iBitmapFormat != BMF_32BPP) {
        ppdev->copyFallbacks++;
        ppdev->missMask |= (1UL << 16);
        nt4_maybe_push_stats(ppdev);
        return FALSE;
    }
    if (psoSrc->lDelta == 0) {
        ppdev->copyFallbacks++;
        ppdev->missMask |= (1UL << 18);
        nt4_maybe_push_stats(ppdev);
        return FALSE;
    }
    if (pxlo && !(pxlo->flXlate & XO_TRIVIAL)) {
        ppdev->copyFallbacks++;
        ppdev->missMask |= (1UL << 17);
        nt4_maybe_push_stats(ppdev);
        return FALSE;
    }
    if (prclDest->left >= prclDest->right || prclDest->top >= prclDest->bottom) {
        ppdev->copyFallbacks++;
        ppdev->missMask |= (1UL << 18);
        nt4_maybe_push_stats(ppdev);
        return FALSE;
    }
    {
        IGFXNT4_RECT tmp = nt4_to_rect(prclDest);
        if (!igfxnt4_norm_clip_rect((int32_t)ppdev->cxScreen, (int32_t)ppdev->cyScreen, &tmp, &r)) {
            ppdev->copyFastHits++;
            nt4_maybe_push_stats(ppdev);
            return TRUE;
        }
    }
    if (pco && pco->iDComplexity != DC_TRIVIAL) {
        clip = nt4_to_rect(&pco->rclBounds);
        if (!igfxnt4_intersect_rect(&r, &clip, &inter)) {
            ppdev->copyFastHits++;
            nt4_maybe_push_stats(ppdev);
            return TRUE;
        }
        r = inter;
    }
    srcX = pptlSrc->x + (r.left - prclDest->left);
    srcY = pptlSrc->y + (r.top - prclDest->top);
    w = r.right - r.left;
    h = r.bottom - r.top;
    if (srcX < 0 || srcY < 0 ||
        (ULONG)srcX > (ULONG)psoSrc->sizlBitmap.cx ||
        (ULONG)w > (ULONG)(psoSrc->sizlBitmap.cx - srcX) ||
        (ULONG)srcY > (ULONG)psoSrc->sizlBitmap.cy ||
        (ULONG)h > (ULONG)(psoSrc->sizlBitmap.cy - srcY)) {
        ppdev->copyFallbacks++;
        ppdev->missMask |= (1UL << 18);
        nt4_maybe_push_stats(ppdev);
        return FALSE;
    }

    if (!pco || pco->iDComplexity != DC_COMPLEX) {
        igfxnt4_copy32_dual((uint8_t *)psoDest->pvScan0, (ULONG)psoDest->lDelta,
                            (uint8_t *)ppdev->pjScreen, (ULONG)ppdev->lDeltaScreen,
                            (const uint8_t *)psoSrc->pvScan0, (int32_t)psoSrc->lDelta,
                            &r, srcX, srcY);
        ppdev->copyFastHits++;
        nt4_maybe_push_stats(ppdev);
        return TRUE;
    }

    /* DC_COMPLEX: for same-surface overlapping blits, let EngCopyBits handle
     * clip ordering safely, or enumerate right-to-left/bottom-up properly. */
    if (psoSrc->pvScan0 == psoDest->pvScan0) {
        ppdev->copyFallbacks++;
        ppdev->missMask |= (1UL << 19);
        nt4_maybe_push_stats(ppdev);
        return FALSE;
    }

    {
        IGFX_NT4_ENUMRECTS er;
        BOOL more;
        ULONG i;
        CLIPOBJ_cEnumStart(pco, FALSE, CT_RECTANGLES, CD_ANY, 0);
        do {
            more = CLIPOBJ_bEnum(pco, sizeof(er), (ULONG *)&er);
            if (er.c > 16UL) er.c = 16UL;
            for (i = 0; i < er.c; i++) {
                IGFXNT4_RECT sub, erRect = nt4_to_rect(&er.arcl[i]);
                if (igfxnt4_intersect_rect(&r, &erRect, &sub)) {
                    LONG subSrcX = pptlSrc->x + (sub.left - prclDest->left);
                    LONG subSrcY = pptlSrc->y + (sub.top - prclDest->top);
                    igfxnt4_copy32_dual((uint8_t *)psoDest->pvScan0, (ULONG)psoDest->lDelta,
                                        (uint8_t *)ppdev->pjScreen, (ULONG)ppdev->lDeltaScreen,
                                        (const uint8_t *)psoSrc->pvScan0, (int32_t)psoSrc->lDelta,
                                        &sub, subSrcX, subSrcY);
                }
            }
        } while (more);
    }
    ppdev->copyFastHits++;
    nt4_maybe_push_stats(ppdev);
    return TRUE;
}

/* ---- 9 Core NT 4.0 GDI Drawing Hooks + DrvEscape ------------------------ */

static BOOL APIENTRY IgfxNt4BitBlt(
    SURFOBJ *psoTrg,
    SURFOBJ *psoSrc,
    SURFOBJ *psoMask,
    CLIPOBJ *pco,
    XLATEOBJ *pxlo,
    RECTL *prclTrg,
    POINTL *pptlSrc,
    POINTL *pptlMask,
    BRUSHOBJ *pbo,
    POINTL *pptlBrush,
    ROP4 rop4)
{
    IGFX_NT4_PDEV *ppdevTrg = nt4_target_pdev(psoTrg);
    if (!ppdevTrg) {
        nt4_note_unhooked(psoTrg, NT4_HOOK_BIT_BITBLT);
    }
    psoTrg = nt4_shadow_surf(psoTrg);
    psoSrc = nt4_shadow_surf(psoSrc);

    if (ppdevTrg) {
        nt4_note_hook(ppdevTrg, NT4_HOOK_BIT_BITBLT);
        if (!psoMask) {
            if (rop4 == 0xCCCCUL && psoSrc &&
                nt4_fast_copy32(ppdevTrg, psoTrg, psoSrc, pco, pxlo, prclTrg, pptlSrc)) {
                return TRUE;
            }
            if (rop4 == 0xF0F0UL && pbo && pbo->iSolidColor != 0xFFFFFFFFUL &&
                nt4_fast_solid_fill32(ppdevTrg, psoTrg, pco, prclTrg, pbo->iSolidColor)) {
                return TRUE;
            }
            if (rop4 == 0x0000UL &&
                nt4_fast_solid_fill32(ppdevTrg, psoTrg, pco, prclTrg, 0x00000000UL)) {
                return TRUE;
            }
            if (rop4 == 0xFFFFUL &&
                nt4_fast_solid_fill32(ppdevTrg, psoTrg, pco, prclTrg, 0xFFFFFFFFUL)) {
                return TRUE;
            }
        }
        ppdevTrg->missMask |= (1UL << 20);
    }
    {
        BOOL ok = EngBitBlt(psoTrg, psoSrc, psoMask, pco, pxlo, prclTrg,
                            pptlSrc, pptlMask, pbo, pptlBrush, rop4);
        if (ppdevTrg) {
            if (ok) {
                nt4_flush_rect(ppdevTrg, psoTrg, pco, prclTrg);
            } else {
                nt4_note_eng_fail(ppdevTrg, NT4_HOOK_BIT_BITBLT, rop4);
            }
        }
        return ok;
    }
}

static BOOL APIENTRY IgfxNt4CopyBits(
    SURFOBJ *psoDest,
    SURFOBJ *psoSrc,
    CLIPOBJ *pco,
    XLATEOBJ *pxlo,
    RECTL *prclDest,
    POINTL *pptlSrc)
{
    IGFX_NT4_PDEV *ppdevTrg = nt4_target_pdev(psoDest);
    if (!ppdevTrg) {
        nt4_note_unhooked(psoDest, NT4_HOOK_BIT_COPYBITS);
    }
    psoDest = nt4_shadow_surf(psoDest);
    psoSrc = nt4_shadow_surf(psoSrc);

    if (ppdevTrg) {
        nt4_note_hook(ppdevTrg, NT4_HOOK_BIT_COPYBITS);
        if (nt4_fast_copy32(ppdevTrg, psoDest, psoSrc, pco, pxlo, prclDest, pptlSrc)) {
            return TRUE;
        }
    }
    {
        BOOL ok = EngCopyBits(psoDest, psoSrc, pco, pxlo, prclDest, pptlSrc);
        if (ppdevTrg) {
            if (ok) {
                nt4_flush_rect(ppdevTrg, psoDest, pco, prclDest);
            } else {
                nt4_note_eng_fail(ppdevTrg, NT4_HOOK_BIT_COPYBITS,
                                  (psoSrc ? (ULONG)psoSrc->iBitmapFormat : 0UL));
            }
        }
        return ok;
    }
}

static BOOL APIENTRY IgfxNt4StretchBlt(
    SURFOBJ *psoDest,
    SURFOBJ *psoSrc,
    SURFOBJ *psoMask,
    CLIPOBJ *pco,
    XLATEOBJ *pxlo,
    COLORADJUSTMENT *pca,
    POINTL *pptlHTOrg,
    RECTL *prclDest,
    RECTL *prclSrc,
    POINTL *pptlMask,
    ULONG iMode)
{
    IGFX_NT4_PDEV *ppdevTrg = nt4_target_pdev(psoDest);
    BOOL ok;

    psoDest = nt4_shadow_surf(psoDest);
    psoSrc = nt4_shadow_surf(psoSrc);
    if (ppdevTrg) {
        nt4_note_hook(ppdevTrg, NT4_HOOK_BIT_STRETCHBLT);
        if (!psoMask && prclDest && prclSrc &&
            prclDest->right > prclDest->left && prclDest->bottom > prclDest->top &&
            (prclDest->right - prclDest->left) == (prclSrc->right - prclSrc->left) &&
            (prclDest->bottom - prclDest->top) == (prclSrc->bottom - prclSrc->top)) {
            POINTL ptSrc;
            ptSrc.x = prclSrc->left;
            ptSrc.y = prclSrc->top;
            if (nt4_fast_copy32(ppdevTrg, psoDest, psoSrc, pco, pxlo, prclDest, &ptSrc)) {
                return TRUE;
            }
        } else {
            ppdevTrg->missMask |= (1UL << 21);
        }
    }

    ok = EngStretchBlt(psoDest, psoSrc, psoMask, pco, pxlo, pca,
                       pptlHTOrg, prclDest, prclSrc, pptlMask, iMode);
    if (ppdevTrg) {
        if (ok) {
            nt4_flush_rect(ppdevTrg, psoDest, pco, prclDest);
        } else {
            nt4_note_eng_fail(ppdevTrg, NT4_HOOK_BIT_STRETCHBLT, iMode);
        }
    }
    return ok;
}

static BOOLEAN nt4_fast_textout32(
    IGFX_NT4_PDEV *ppdev,
    SURFOBJ *pso,
    STROBJ *pstro,
    FONTOBJ *pfo,
    CLIPOBJ *pco,
    RECTL *prclExtra,
    RECTL *prclOpaque,
    BRUSHOBJ *pboFore,
    BRUSHOBJ *pboOpaque,
    MIX mix)
{
    LONG cl = 0, ct = 0, cr, cb;
    ULONG fgColor, mixFg, mixBg;
    ULONG glyphIdx = 0UL;
    LONG baseX = 0L, baseY = 0L;
    ULONG c = 0UL;
    PGLYPHPOS pgp = NULL;
    IGFXNT4_RECT ink;
    int haveInk = 0;
    BOOL more;

    mixFg = mix & 0xFFUL;
    mixBg = (mix >> 8) & 0xFFUL;
    if (!ppdev || !pso || !pso->pvScan0 || pso->lDelta <= 0 ||
        ppdev->ulBitCount != 32u || pso->iBitmapFormat != BMF_32BPP ||
        !pstro || !pboFore || pboFore->iSolidColor == 0xFFFFFFFFUL) {
        if (ppdev) {
            ppdev->textFallbacks++;
            ppdev->missMask |= (1UL << 1);
            nt4_maybe_push_stats(ppdev);
        }
        return FALSE;
    }
    if (mixFg != 0x0DUL || (mixBg != 0x0DUL && mixBg != 0x0BUL)) {
        ppdev->textFallbacks++;
        ppdev->missMask |= (1UL << 0);
        nt4_maybe_push_stats(ppdev);
        return FALSE;
    }
    if (pco && pco->iDComplexity == DC_COMPLEX) {
        ppdev->textFallbacks++;
        ppdev->missMask |= (1UL << 2);
        nt4_maybe_push_stats(ppdev);
        return FALSE;
    }
    if (pfo && (pfo->flFontType & FO_GRAY16) != 0UL) {
        ppdev->textFallbacks++;
        ppdev->missMask |= (1UL << 3);
        nt4_maybe_push_stats(ppdev);
        return FALSE;
    }
    if (pstro->ulCharInc != 0UL && (pstro->flAccel & SO_HORIZONTAL) == 0UL) {
        ppdev->textFallbacks++;
        ppdev->missMask |= (1UL << 4);
        nt4_maybe_push_stats(ppdev);
        return FALSE;
    }
    if (prclOpaque && (!pboOpaque || pboOpaque->iSolidColor == 0xFFFFFFFFUL)) {
        ppdev->textFallbacks++;
        ppdev->missMask |= (1UL << 5);
        nt4_maybe_push_stats(ppdev);
        return FALSE;
    }

    /* Validate direct pgp array before drawing anything so fallback stays clean */
    if (pstro->pgp) {
        ULONG i;
        for (i = 0UL; i < pstro->cGlyphs; i++) {
            if (!pstro->pgp[i].pgdf || !pstro->pgp[i].pgdf->pgb) {
                ppdev->textFallbacks++;
                ppdev->missMask |= (1UL << 6);
                nt4_maybe_push_stats(ppdev);
                return FALSE;
            }
        }
    }

    cr = (LONG)ppdev->cxScreen;
    cb = (LONG)ppdev->cyScreen;
    if (pco && pco->iDComplexity == DC_RECT) {
        if (pco->rclBounds.left > cl) cl = pco->rclBounds.left;
        if (pco->rclBounds.top > ct) ct = pco->rclBounds.top;
        if (pco->rclBounds.right < cr) cr = pco->rclBounds.right;
        if (pco->rclBounds.bottom < cb) cb = pco->rclBounds.bottom;
        if (cl >= cr || ct >= cb) {
            ppdev->textFastHits++;
            nt4_maybe_push_stats(ppdev);
            return TRUE;
        }
    }

    fgColor = pboFore->iSolidColor;

    /* Transparent text (prclOpaque == NULL): dual-write only set foreground bits
     * to shadow + VRAM (avoids flushing unmodified background pixels to WC VRAM). */
    if (!prclOpaque) {
        if (pstro->pgp) {
            ULONG i;
            pgp = pstro->pgp;
            c = pstro->cGlyphs;
            for (i = 0UL; i < c; i++) {
                LONG px, py;
                const GLYPHBITS *pgb = pgp[i].pgdf->pgb;
                if (pstro->ulCharInc != 0UL) {
                    if (i == 0UL) {
                        baseX = pgp[0].ptl.x;
                        baseY = pgp[0].ptl.y;
                    }
                    px = baseX + (LONG)(i * pstro->ulCharInc);
                    py = baseY;
                } else {
                    px = pgp[i].ptl.x;
                    py = pgp[i].ptl.y;
                }
                igfxnt4_blit_glyph1bpp_dual32((uint8_t *)pso->pvScan0, (ULONG)pso->lDelta,
                                              (uint8_t *)ppdev->pjScreen, (ULONG)ppdev->lDeltaScreen,
                                              cl, ct, cr, cb,
                                              px + pgb->ptlOrigin.x, py + pgb->ptlOrigin.y,
                                              pgb->sizlBitmap.cx, pgb->sizlBitmap.cy,
                                              pgb->aj, fgColor);
            }
        } else {
            STROBJ_vEnumStart(pstro);
            do {
                ULONG i;
                more = STROBJ_bEnum(pstro, &c, &pgp);
                if (!pgp) {
                    ppdev->textFallbacks++;
                    ppdev->missMask |= (1UL << 6);
                    nt4_maybe_push_stats(ppdev);
                    return FALSE;
                }
                for (i = 0UL; i < c; i++) {
                    LONG px, py;
                    const GLYPHBITS *pgb;
                    if (!pgp[i].pgdf || !pgp[i].pgdf->pgb) {
                        ppdev->textFallbacks++;
                        ppdev->missMask |= (1UL << 6);
                        nt4_maybe_push_stats(ppdev);
                        return FALSE;
                    }
                    pgb = pgp[i].pgdf->pgb;
                    if (pstro->ulCharInc != 0UL) {
                        if (glyphIdx == 0UL) {
                            baseX = pgp[i].ptl.x;
                            baseY = pgp[i].ptl.y;
                        }
                        px = baseX + (LONG)(glyphIdx * pstro->ulCharInc);
                        py = baseY;
                    } else {
                        px = pgp[i].ptl.x;
                        py = pgp[i].ptl.y;
                    }
                    igfxnt4_blit_glyph1bpp_dual32((uint8_t *)pso->pvScan0, (ULONG)pso->lDelta,
                                                  (uint8_t *)ppdev->pjScreen, (ULONG)ppdev->lDeltaScreen,
                                                  cl, ct, cr, cb,
                                                  px + pgb->ptlOrigin.x, py + pgb->ptlOrigin.y,
                                                  pgb->sizlBitmap.cx, pgb->sizlBitmap.cy,
                                                  pgb->aj, fgColor);
                    glyphIdx++;
                }
            } while (more);
        }
        if (prclExtra) {
            const RECTL *re = prclExtra;
            ULONG guard = 0UL;
            while ((re->left | re->top | re->right | re->bottom) != 0 && guard < 256UL) {
                nt4_fast_solid_fill32(ppdev, pso, pco, re, fgColor);
                re++;
                guard++;
            }
        }
        ppdev->textFastHits++;
        nt4_maybe_push_stats(ppdev);
        return TRUE;
    }

    /* Opaque text: draw opaque rect + glyphs + extra into WB shadow RAM,
     * then perform ONE sequential WC VRAM burst flush. */
    {
        IGFXNT4_RECT clipR, opR, sub;
        clipR.left = cl; clipR.top = ct; clipR.right = cr; clipR.bottom = cb;
        opR = nt4_to_rect(prclOpaque);
        if (igfxnt4_intersect_rect(&opR, &clipR, &sub)) {
            igfxnt4_solid_fill32_rect((uint8_t *)pso->pvScan0, (ULONG)pso->lDelta,
                                      &sub, pboOpaque->iSolidColor);
            igfxnt4_rect_union(&ink, &haveInk, &sub);
        }
    }

    if (pstro->pgp) {
        ULONG i;
        pgp = pstro->pgp;
        c = pstro->cGlyphs;
        for (i = 0UL; i < c; i++) {
            LONG px, py;
            const GLYPHBITS *pgb = pgp[i].pgdf->pgb;
            if (pstro->ulCharInc != 0UL) {
                if (i == 0UL) {
                    baseX = pgp[0].ptl.x;
                    baseY = pgp[0].ptl.y;
                }
                px = baseX + (LONG)(i * pstro->ulCharInc);
                py = baseY;
            } else {
                px = pgp[i].ptl.x;
                py = pgp[i].ptl.y;
            }
            igfxnt4_blit_glyph1bpp_shadow32((uint8_t *)pso->pvScan0, (ULONG)pso->lDelta,
                                            cl, ct, cr, cb,
                                            px + pgb->ptlOrigin.x, py + pgb->ptlOrigin.y,
                                            pgb->sizlBitmap.cx, pgb->sizlBitmap.cy,
                                            pgb->aj, fgColor, &ink, &haveInk);
        }
    } else {
        STROBJ_vEnumStart(pstro);
        do {
            ULONG i;
            more = STROBJ_bEnum(pstro, &c, &pgp);
            if (!pgp) {
                if (haveInk) {
                    nt4_flush_single(ppdev, pso, &ink);
                }
                ppdev->textFallbacks++;
                ppdev->missMask |= (1UL << 6);
                nt4_maybe_push_stats(ppdev);
                return FALSE;
            }
            for (i = 0UL; i < c; i++) {
                LONG px, py;
                const GLYPHBITS *pgb;
                if (!pgp[i].pgdf || !pgp[i].pgdf->pgb) {
                    if (haveInk) {
                        nt4_flush_single(ppdev, pso, &ink);
                    }
                    ppdev->textFallbacks++;
                    ppdev->missMask |= (1UL << 6);
                    nt4_maybe_push_stats(ppdev);
                    return FALSE;
                }
                pgb = pgp[i].pgdf->pgb;
                if (pstro->ulCharInc != 0UL) {
                    if (glyphIdx == 0UL) {
                        baseX = pgp[i].ptl.x;
                        baseY = pgp[i].ptl.y;
                    }
                    px = baseX + (LONG)(glyphIdx * pstro->ulCharInc);
                    py = baseY;
                } else {
                    px = pgp[i].ptl.x;
                    py = pgp[i].ptl.y;
                }
                igfxnt4_blit_glyph1bpp_shadow32((uint8_t *)pso->pvScan0, (ULONG)pso->lDelta,
                                                cl, ct, cr, cb,
                                                px + pgb->ptlOrigin.x, py + pgb->ptlOrigin.y,
                                                pgb->sizlBitmap.cx, pgb->sizlBitmap.cy,
                                                pgb->aj, fgColor, &ink, &haveInk);
                glyphIdx++;
            }
        } while (more);
    }

    if (prclExtra) {
        const RECTL *re = prclExtra;
        IGFXNT4_RECT clipR;
        ULONG guard = 0UL;
        clipR.left = cl; clipR.top = ct; clipR.right = cr; clipR.bottom = cb;
        while ((re->left | re->top | re->right | re->bottom) != 0 && guard < 256UL) {
            IGFXNT4_RECT exR = nt4_to_rect(re), sub;
            if (igfxnt4_intersect_rect(&exR, &clipR, &sub)) {
                igfxnt4_solid_fill32_rect((uint8_t *)pso->pvScan0, (ULONG)pso->lDelta,
                                          &sub, fgColor);
                igfxnt4_rect_union(&ink, &haveInk, &sub);
            }
            re++;
            guard++;
        }
    }

    /* Single sequential WC VRAM burst flush for the tight ink bounding box */
    if (haveInk) {
        nt4_flush_single(ppdev, pso, &ink);
    }
    ppdev->textFastHits++;
    nt4_maybe_push_stats(ppdev);
    return TRUE;
}

static BOOL APIENTRY IgfxNt4TextOut(
    SURFOBJ *pso,
    STROBJ *pstro,
    FONTOBJ *pfo,
    CLIPOBJ *pco,
    RECTL *prclExtra,
    RECTL *prclOpaque,
    BRUSHOBJ *pboFore,
    BRUSHOBJ *pboOpaque,
    POINTL *pptlOrg,
    MIX mix)
{
    IGFX_NT4_PDEV *ppdevTrg = nt4_target_pdev(pso);
    BOOL ok;

    if (!ppdevTrg) {
        nt4_note_unhooked(pso, NT4_HOOK_BIT_TEXTOUT);
    }
    pso = nt4_shadow_surf(pso);
    if (ppdevTrg) {
        nt4_note_hook(ppdevTrg, NT4_HOOK_BIT_TEXTOUT);
        if (nt4_fast_textout32(ppdevTrg, pso, pstro, pfo, pco,
                               prclExtra, prclOpaque, pboFore, pboOpaque, mix)) {
            return TRUE;
        }
    }

    ok = EngTextOut(pso, pstro, pfo, pco, prclExtra, prclOpaque,
                    pboFore, pboOpaque, pptlOrg, mix);
    if (ppdevTrg) {
        if (ok) {
            IGFXNT4_RECT dirty;
            int have = 0;
            if (pstro) {
                IGFXNT4_RECT bg = nt4_to_rect(&pstro->rclBkGround);
                igfxnt4_rect_union(&dirty, &have, &bg);
            }
            if (prclOpaque) {
                IGFXNT4_RECT op = nt4_to_rect(prclOpaque);
                igfxnt4_rect_union(&dirty, &have, &op);
            }
            if (prclExtra) {
                const RECTL *re = prclExtra;
                ULONG guard = 0;
                while ((re->left | re->top | re->right | re->bottom) != 0 && guard < 256UL) {
                    IGFXNT4_RECT ex = nt4_to_rect(re);
                    igfxnt4_rect_union(&dirty, &have, &ex);
                    re++;
                    guard++;
                }
            }
            if (have) {
                RECTL d;
                d.left = dirty.left;
                d.top = dirty.top;
                d.right = dirty.right;
                d.bottom = dirty.bottom;
                nt4_flush_rect(ppdevTrg, pso, pco, &d);
            } else {
                nt4_flush_rect(ppdevTrg, pso, pco, nt4_clip_bounds_or_null(pco));
            }
        } else {
            nt4_note_eng_fail(ppdevTrg, NT4_HOOK_BIT_TEXTOUT, mix);
        }
    }
    return ok;
}

static BOOL APIENTRY IgfxNt4Paint(
    SURFOBJ *pso,
    CLIPOBJ *pco,
    BRUSHOBJ *pbo,
    POINTL *pptlBrushOrg,
    MIX mix)
{
    IGFX_NT4_PDEV *ppdevTrg = nt4_target_pdev(pso);
    BOOL ok;

    if (!ppdevTrg) {
        nt4_note_unhooked(pso, NT4_HOOK_BIT_PAINT);
    }
    pso = nt4_shadow_surf(pso);
    if (ppdevTrg) {
        nt4_note_hook(ppdevTrg, NT4_HOOK_BIT_PAINT);
        if (mix == 0x0D0DUL && pbo && pbo->iSolidColor != 0xFFFFFFFFUL) {
            RECTL full;
            const RECTL *trg = nt4_clip_bounds_or_null(pco);
            if (!trg) {
                full.left = 0L;
                full.top = 0L;
                full.right = (LONG)ppdevTrg->cxScreen;
                full.bottom = (LONG)ppdevTrg->cyScreen;
                trg = &full;
            }
            if (nt4_fast_solid_fill32(ppdevTrg, pso, pco, trg, pbo->iSolidColor)) {
                return TRUE;
            }
        }
    }

    ok = EngPaint(pso, pco, pbo, pptlBrushOrg, mix);
    if (ppdevTrg) {
        if (ok) {
            nt4_flush_rect(ppdevTrg, pso, pco, nt4_clip_bounds_or_null(pco));
        } else {
            nt4_note_eng_fail(ppdevTrg, NT4_HOOK_BIT_PAINT, mix);
        }
    }
    return ok;
}

static BOOL APIENTRY IgfxNt4StrokePath(
    SURFOBJ *pso,
    PATHOBJ *ppo,
    CLIPOBJ *pco,
    XFORMOBJ *pxo,
    BRUSHOBJ *pbo,
    POINTL *pptlBrushOrg,
    LINEATTRS *plineattrs,
    MIX mix)
{
    IGFX_NT4_PDEV *ppdevTrg = nt4_target_pdev(pso);
    RECTL dirty;
    BOOLEAN fallback = FALSE;
    BOOL ok;

    pso = nt4_shadow_surf(pso);
    if (ppdevTrg) {
        nt4_note_hook(ppdevTrg, NT4_HOOK_BIT_STROKEPATH);
        if (ppo) {
            LONG pad = nt4_line_pad(plineattrs, &fallback);
            if (!fallback) {
                nt4_path_bounds(ppo, pad, &dirty);
            }
        } else {
            fallback = TRUE;
        }
    }

    ok = EngStrokePath(pso, ppo, pco, pxo, pbo, pptlBrushOrg, plineattrs, mix);
    if (ppdevTrg) {
        if (ok) {
            nt4_flush_rect(ppdevTrg, pso, pco, fallback ? nt4_clip_bounds_or_null(pco) : &dirty);
        } else {
            nt4_note_eng_fail(ppdevTrg, NT4_HOOK_BIT_STROKEPATH, mix);
        }
    }
    return ok;
}

static BOOL APIENTRY IgfxNt4FillPath(
    SURFOBJ *pso,
    PATHOBJ *ppo,
    CLIPOBJ *pco,
    BRUSHOBJ *pbo,
    POINTL *pptlBrushOrg,
    MIX mix,
    FLONG flOptions)
{
    IGFX_NT4_PDEV *ppdevTrg = nt4_target_pdev(pso);
    RECTL dirty;
    BOOLEAN haveBounds = FALSE;
    BOOL ok;

    pso = nt4_shadow_surf(pso);
    if (ppdevTrg) {
        nt4_note_hook(ppdevTrg, NT4_HOOK_BIT_FILLPATH);
        if (ppo) {
            nt4_path_bounds(ppo, 1, &dirty);
            haveBounds = TRUE;
        }
    }

    ok = EngFillPath(pso, ppo, pco, pbo, pptlBrushOrg, mix, flOptions);
    if (ppdevTrg) {
        if (ok) {
            nt4_flush_rect(ppdevTrg, pso, pco, haveBounds ? &dirty : nt4_clip_bounds_or_null(pco));
        } else {
            nt4_note_eng_fail(ppdevTrg, NT4_HOOK_BIT_FILLPATH, mix);
        }
    }
    return ok;
}

static BOOLEAN nt4_fast_rect_stroke_and_fill32(
    IGFX_NT4_PDEV *ppdev,
    SURFOBJ *pso,
    PATHOBJ *ppo,
    CLIPOBJ *pco,
    XFORMOBJ *pxo,
    BRUSHOBJ *pboStroke,
    LINEATTRS *pla,
    BRUSHOBJ *pboFill,
    MIX mixFill)
{
    PATHDATA pd;
    BOOL more;
    int32_t pts[10];
    int32_t minX, minY, maxX, maxY;
    ULONG i, fillCol, strokeCol;

    if (!ppdev || !pso || !pso->pvScan0 || pso->lDelta <= 0 ||
        ppdev->ulBitCount != 32u || pso->iBitmapFormat != BMF_32BPP || !ppo) {
        if (ppdev) {
            ppdev->rectFallbacks++;
            ppdev->missMask |= (1UL << 10);
            nt4_maybe_push_stats(ppdev);
        }
        return FALSE;
    }
    if ((ppo->fl & PO_ELLIPSE) != 0UL) {
        ppdev->rectFallbacks++;
        ppdev->missMask |= (1UL << 8);
        nt4_maybe_push_stats(ppdev);
        return FALSE;
    }
    if ((ppo->fl & PO_BEZIERS) != 0UL || ppo->cCurves > 5UL) {
        ppdev->rectFallbacks++;
        ppdev->missMask |= (1UL << 9);
        nt4_maybe_push_stats(ppdev);
        return FALSE;
    }
    if (pxo != NULL ||
        !pboFill || pboFill->iSolidColor == 0xFFFFFFFFUL ||
        !pboStroke || pboStroke->iSolidColor == 0xFFFFFFFFUL ||
        mixFill != 0x0D0DUL) {
        ppdev->rectFallbacks++;
        ppdev->missMask |= (1UL << 10);
        nt4_maybe_push_stats(ppdev);
        return FALSE;
    }
    if (pla && ((pla->fl & LA_GEOMETRIC) != 0UL || pla->elWidth.l > 1L || pla->cstyle != 0UL)) {
        ppdev->rectFallbacks++;
        ppdev->missMask |= (1UL << 11);
        nt4_maybe_push_stats(ppdev);
        return FALSE;
    }

    PATHOBJ_vEnumStart(ppo);
    more = PATHOBJ_bEnum(ppo, &pd);
    if (more || (pd.flags & PD_BEZIERS) != 0UL || !pd.pptfx ||
        (pd.count != 4UL && pd.count != 5UL)) {
        ppdev->rectFallbacks++;
        ppdev->missMask |= (1UL << 12);
        nt4_maybe_push_stats(ppdev);
        return FALSE;
    }
    if (pd.count == 4UL && (pd.flags & PD_CLOSEFIGURE) == 0UL) {
        ppdev->rectFallbacks++;
        ppdev->missMask |= (1UL << 12);
        nt4_maybe_push_stats(ppdev);
        return FALSE;
    }
    for (i = 0UL; i < pd.count; i++) {
        pts[i * 2u]      = (int32_t)pd.pptfx[i].x;
        pts[i * 2u + 1u] = (int32_t)pd.pptfx[i].y;
    }
    if (!igfxnt4_detect_axis_rect(pts, pd.count, &minX, &minY, &maxX, &maxY)) {
        ppdev->rectFallbacks++;
        ppdev->missMask |= (1UL << 13);
        nt4_maybe_push_stats(ppdev);
        return FALSE;
    }

    fillCol = pboFill->iSolidColor;
    strokeCol = pboStroke->iSolidColor;
    ppdev->rectFastHits++;
    nt4_maybe_push_stats(ppdev);
    if (fillCol == strokeCol) {
        RECTL full;
        full.left = minX;
        full.top = minY;
        full.right = maxX + 1;
        full.bottom = maxY + 1;
        return nt4_fast_solid_fill32(ppdev, pso, pco, &full, fillCol);
    }
    {
        RECTL inner, edge;
        inner.left = minX + 1;
        inner.top = minY + 1;
        inner.right = maxX;
        inner.bottom = maxY;
        nt4_fast_solid_fill32(ppdev, pso, pco, &inner, fillCol);
        /* Top edge */
        edge.left = minX; edge.top = minY; edge.right = maxX + 1; edge.bottom = minY + 1;
        nt4_fast_solid_fill32(ppdev, pso, pco, &edge, strokeCol);
        /* Bottom edge */
        edge.left = minX; edge.top = maxY; edge.right = maxX + 1; edge.bottom = maxY + 1;
        nt4_fast_solid_fill32(ppdev, pso, pco, &edge, strokeCol);
        /* Left edge */
        edge.left = minX; edge.top = minY + 1; edge.right = minX + 1; edge.bottom = maxY;
        nt4_fast_solid_fill32(ppdev, pso, pco, &edge, strokeCol);
        /* Right edge */
        edge.left = maxX; edge.top = minY + 1; edge.right = maxX + 1; edge.bottom = maxY;
        nt4_fast_solid_fill32(ppdev, pso, pco, &edge, strokeCol);
    }
    return TRUE;
}

static BOOL APIENTRY IgfxNt4StrokeAndFillPath(
    SURFOBJ *pso,
    PATHOBJ *ppo,
    CLIPOBJ *pco,
    XFORMOBJ *pxo,
    BRUSHOBJ *pboStroke,
    LINEATTRS *plineattrs,
    BRUSHOBJ *pboFill,
    POINTL *pptlBrushOrg,
    MIX mixFill,
    FLONG flOptions)
{
    IGFX_NT4_PDEV *ppdevTrg = nt4_target_pdev(pso);
    RECTL dirty;
    BOOLEAN fallback = FALSE;
    BOOL ok;

    pso = nt4_shadow_surf(pso);
    if (ppdevTrg) {
        nt4_note_hook(ppdevTrg, NT4_HOOK_BIT_STROKEANDFILL);
        if (nt4_fast_rect_stroke_and_fill32(ppdevTrg, pso, ppo, pco, pxo,
                                            pboStroke, plineattrs, pboFill, mixFill)) {
            return TRUE;
        }
        if (ppo) {
            LONG pad = nt4_line_pad(plineattrs, &fallback);
            if (!fallback) {
                nt4_path_bounds(ppo, pad, &dirty);
            }
        } else {
            fallback = TRUE;
        }
    }

    ok = EngStrokeAndFillPath(pso, ppo, pco, pxo, pboStroke, plineattrs,
                              pboFill, pptlBrushOrg, mixFill, flOptions);
    if (ppdevTrg) {
        if (ok) {
            nt4_flush_rect(ppdevTrg, pso, pco, fallback ? nt4_clip_bounds_or_null(pco) : &dirty);
        } else {
            nt4_note_eng_fail(ppdevTrg, NT4_HOOK_BIT_STROKEANDFILL, mixFill);
        }
    }
    return ok;
}

static BOOL APIENTRY IgfxNt4LineTo(
    SURFOBJ *pso,
    CLIPOBJ *pco,
    BRUSHOBJ *pbo,
    LONG x1,
    LONG y1,
    LONG x2,
    LONG y2,
    RECTL *prclBounds,
    MIX mix)
{
    IGFX_NT4_PDEV *ppdevTrg = nt4_target_pdev(pso);
    BOOL ok;

    pso = nt4_shadow_surf(pso);
    if (ppdevTrg) {
        nt4_note_hook(ppdevTrg, NT4_HOOK_BIT_LINETO);
        if ((mix & 0xFFUL) == 0x0DUL && pbo && pbo->iSolidColor != 0xFFFFFFFFUL &&
            (x1 == x2 || y1 == y2)) {
            RECTL seg;
            if (x1 == x2) {
                if (y1 == y2) {
                    return TRUE;
                }
                seg.left = x1;
                seg.right = x1 + 1;
                if (y1 < y2) {
                    seg.top = y1;
                    seg.bottom = y2;
                } else {
                    seg.top = y2 + 1;
                    seg.bottom = y1 + 1;
                }
            } else {
                seg.top = y1;
                seg.bottom = y1 + 1;
                if (x1 < x2) {
                    seg.left = x1;
                    seg.right = x2;
                } else {
                    seg.left = x2 + 1;
                    seg.right = x1 + 1;
                }
            }
            if (nt4_fast_solid_fill32(ppdevTrg, pso, pco, &seg, pbo->iSolidColor)) {
                return TRUE;
            }
        }
    }

    ok = EngLineTo(pso, pco, pbo, x1, y1, x2, y2, prclBounds, mix);
    if (ppdevTrg) {
        if (ok) {
            RECTL dirty;
            if (prclBounds) {
                dirty = *prclBounds;
            } else {
                dirty.left   = (x1 < x2) ? x1 : x2;
                dirty.top    = (y1 < y2) ? y1 : y2;
                dirty.right  = ((x1 > x2) ? x1 : x2) + 1;
                dirty.bottom = ((y1 > y2) ? y1 : y2) + 1;
            }
            nt4_flush_rect(ppdevTrg, pso, pco, &dirty);
        } else {
            nt4_note_eng_fail(ppdevTrg, NT4_HOOK_BIT_LINETO, mix);
        }
    }
    return ok;
}
#endif

static ULONG APIENTRY IgfxNt4Escape(
    SURFOBJ *pso,
    ULONG iEsc,
    ULONG cjIn,
    PVOID pvIn,
    ULONG cjOut,
    PVOID pvOut)
{
    IGFX_NT4_PDEV *ppdev = NULL;
    if (pso) {
        if (pso->dhpdev) {
            ppdev = (IGFX_NT4_PDEV *)pso->dhpdev;
        } else if (pso->dhsurf) {
            ppdev = (IGFX_NT4_PDEV *)pso->dhsurf;
        }
    }
    if (!ppdev) {
        return 0UL;
    }

    if (iEsc == QUERYESCSUPPORT) {
        if (cjIn >= sizeof(ULONG) && pvIn) {
            ULONG query = *(const ULONG *)pvIn;
            if (query == OPENGL_GETINFO && ppdev->bEnableOpenGLICD) {
                nt4_note_hook(ppdev, NT4_HOOK_BIT_ESC_QUERY);
                return 1UL;
            }
            if (query == IGFX_ESC_QUERY_SSE2 && ppdev->ulSse2Mode != 0UL) {
                return 1UL;
            }
            if (query == IGFX_ESC_QUERY_PROF && ppdev->bEnableProfile) {
                return 1UL;
            }
        }
        return 0UL;
    }

    if (iEsc == IGFX_ESC_QUERY_SSE2) {
        if (ppdev->ulSse2Mode != 0UL && pvOut && cjOut >= sizeof(ULONG)) {
            *(ULONG *)pvOut = (ppdev->ulSse2Mode == 2UL)
                              ? IGFX_SSE2_GUARDED_MAGIC
                              : IGFX_SSE2_CAP_MAGIC;
            return 1UL;
        }
        return 0UL;
    }

    if (iEsc == IGFX_ESC_QUERY_PROF) {
        if (ppdev->bEnableProfile && pvOut && cjOut >= sizeof(ULONG)) {
            *(ULONG *)pvOut = IGFX_PROF_CAP_MAGIC;
            return 1UL;
        }
        return 0UL;
    }

    if (iEsc == OPENGL_GETINFO) {
        if (!ppdev->bEnableOpenGLICD) {
            return 0UL;
        }
        if (cjIn >= sizeof(ULONG) && pvIn &&
            *(const ULONG *)pvIn == OPENGL_GETINFO_DRVNAME &&
            pvOut && cjOut >= (2UL * sizeof(ULONG) + 10UL * sizeof(WCHAR))) {
            IGFX_GLDRVNAMERET *ret = (IGFX_GLDRVNAMERET *)pvOut;
            ULONG clearBytes = (cjOut < (ULONG)sizeof(IGFX_GLDRVNAMERET))
                               ? cjOut : (ULONG)sizeof(IGFX_GLDRVNAMERET);
            ULONG maxChars = (cjOut - 2UL * sizeof(ULONG)) / (ULONG)sizeof(WCHAR);
            if (maxChars > (ULONG)(MAX_PATH + 1)) {
                maxChars = (ULONG)(MAX_PATH + 1);
            }
            nt4_zero(ret, clearBytes);
            ret->ulVersion = 2UL;
            ret->ulDriverVersion = 1UL;
            nt4_copy_wstr(ret->awch, maxChars, L"igfxglnt4");
            if (ppdev->diag.EngFailMask == 0UL) {
                ppdev->diag.LastFailInfo = cjOut;
            }
            nt4_note_hook(ppdev, NT4_HOOK_BIT_ESCAPE);
            return 1UL;
        }
        ppdev->diag.LastFailInfo =
            (((cjIn >= sizeof(ULONG) && pvIn) ? (*(const ULONG *)pvIn) : 0xFFFFUL) << 16) |
            (cjOut & 0xFFFFUL);
        nt4_note_hook(ppdev, NT4_HOOK_BIT_ESC_SHORT);
        return 0UL;
    }

    ppdev->diag.LastFailInfo = iEsc;
    nt4_note_hook(ppdev, NT4_HOOK_BIT_ESC_OTHER);
    return 0UL;
}

static LONG APIENTRY IgfxNt4DescribePixelFormat(
    DHPDEV dhpdev,
    LONG iPixelFormat,
    ULONG cjpfd,
    PIXELFORMATDESCRIPTOR *ppfd)
{
    IGFX_NT4_PDEV *ppdev = (IGFX_NT4_PDEV *)dhpdev;
    if (!ppdev || !ppdev->bEnableOpenGLICD) {
        return 0L;
    }
    nt4_note_hook(ppdev, NT4_HOOK_BIT_PFD);
    if (!ppfd || cjpfd == 0UL) {
        return 2L;
    }
    if (cjpfd < (ULONG)sizeof(PIXELFORMATDESCRIPTOR) ||
        iPixelFormat < 1L || iPixelFormat > 2L) {
        return 0L;
    }
    nt4_zero(ppfd, sizeof(*ppfd));
    ppfd->nSize = (WORD)sizeof(PIXELFORMATDESCRIPTOR);
    ppfd->nVersion = 1u;
    ppfd->dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL |
                    ((iPixelFormat == 1L) ? PFD_DOUBLEBUFFER : 0UL);
    ppfd->iPixelType = PFD_TYPE_RGBA;
    ppfd->cColorBits = 32;
    ppfd->cRedBits = 8;   ppfd->cRedShift = 16;
    ppfd->cGreenBits = 8; ppfd->cGreenShift = 8;
    ppfd->cBlueBits = 8;  ppfd->cBlueShift = 0;
    ppfd->cAlphaBits = 8; ppfd->cAlphaShift = 24;
    ppfd->cDepthBits = 24;
    ppfd->cStencilBits = 8;
    ppfd->iLayerType = PFD_MAIN_PLANE;
    return 2L;
}

static BOOL APIENTRY IgfxNt4SetPixelFormat(
    SURFOBJ *pso,
    LONG iPixelFormat,
    HWND hwnd)
{
    IGFX_NT4_PDEV *ppdev = NULL;
    (void)hwnd;
    if (pso) {
        ppdev = pso->dhpdev ? (IGFX_NT4_PDEV *)pso->dhpdev : (IGFX_NT4_PDEV *)pso->dhsurf;
    }
    return (ppdev && ppdev->bEnableOpenGLICD && iPixelFormat >= 1L && iPixelFormat <= 2L)
           ? TRUE : FALSE;
}

static BOOL APIENTRY IgfxNt4SwapBuffers(
    SURFOBJ *pso,
    WNDOBJ *pwo)
{
    IGFX_NT4_PDEV *ppdev = NULL;
    (void)pwo;
    if (pso) {
        ppdev = pso->dhpdev ? (IGFX_NT4_PDEV *)pso->dhpdev : (IGFX_NT4_PDEV *)pso->dhsurf;
    }
    if (ppdev) {
        nt4_note_hook(ppdev, NT4_HOOK_BIT_SWAP);
    }
    return TRUE;
}

/* ---- NT 4.0 Dispatch Table & Driver Entry Point ------------------------- */

static DRVFN g_Nt4DrvFn[] = {
    { INDEX_DrvEnablePDEV,         (PFN)(ULONG_PTR)IgfxNt4EnablePDEV         },
    { INDEX_DrvCompletePDEV,       (PFN)(ULONG_PTR)IgfxNt4CompletePDEV       },
    { INDEX_DrvDisablePDEV,        (PFN)(ULONG_PTR)IgfxNt4DisablePDEV        },
    { INDEX_DrvEnableSurface,      (PFN)(ULONG_PTR)IgfxNt4EnableSurface      },
    { INDEX_DrvDisableSurface,     (PFN)(ULONG_PTR)IgfxNt4DisableSurface     },
    { INDEX_DrvAssertMode,         (PFN)(ULONG_PTR)IgfxNt4AssertMode         },
    { INDEX_DrvGetModes,           (PFN)(ULONG_PTR)IgfxNt4GetModes           },
    { INDEX_DrvSetPalette,         (PFN)(ULONG_PTR)IgfxNt4SetPalette         },
    { INDEX_DrvDitherColor,        (PFN)(ULONG_PTR)IgfxNt4DitherColor        },
    { INDEX_DrvSetPointerShape,    (PFN)(ULONG_PTR)IgfxNt4SetPointerShape    },
    { INDEX_DrvMovePointer,        (PFN)(ULONG_PTR)IgfxNt4MovePointer        },
#if IGFXNT4_ENABLE_SHADOW_HOOKS
    { INDEX_DrvBitBlt,             (PFN)(ULONG_PTR)IgfxNt4BitBlt             },
    { INDEX_DrvCopyBits,           (PFN)(ULONG_PTR)IgfxNt4CopyBits           },
    { INDEX_DrvStretchBlt,         (PFN)(ULONG_PTR)IgfxNt4StretchBlt         },
    { INDEX_DrvTextOut,            (PFN)(ULONG_PTR)IgfxNt4TextOut            },
    { INDEX_DrvPaint,              (PFN)(ULONG_PTR)IgfxNt4Paint              },
    { INDEX_DrvStrokePath,         (PFN)(ULONG_PTR)IgfxNt4StrokePath         },
    { INDEX_DrvFillPath,           (PFN)(ULONG_PTR)IgfxNt4FillPath           },
    { INDEX_DrvStrokeAndFillPath,  (PFN)(ULONG_PTR)IgfxNt4StrokeAndFillPath  },
    { INDEX_DrvLineTo,             (PFN)(ULONG_PTR)IgfxNt4LineTo             },
#endif
    { INDEX_DrvEscape,             (PFN)(ULONG_PTR)IgfxNt4Escape             },
    { INDEX_DrvDescribePixelFormat,(PFN)(ULONG_PTR)IgfxNt4DescribePixelFormat},
    { INDEX_DrvSetPixelFormat,     (PFN)(ULONG_PTR)IgfxNt4SetPixelFormat     },
    { INDEX_DrvSwapBuffers,        (PFN)(ULONG_PTR)IgfxNt4SwapBuffers        },
};

BOOL APIENTRY DrvEnableDriver(ULONG iEngineVersion, ULONG cj, DRVENABLEDATA *pded) {
    (void)iEngineVersion;
    if (!pded) {
        return FALSE;
    }
    if (cj >= (ULONG)FIELD_OFFSET(DRVENABLEDATA, iDriverVersion) + sizeof(ULONG)) {
        pded->iDriverVersion = DDI_DRIVER_VERSION_NT4;
    }
    if (cj >= (ULONG)FIELD_OFFSET(DRVENABLEDATA, c) + sizeof(ULONG)) {
        pded->c = (ULONG)(sizeof(g_Nt4DrvFn) / sizeof(g_Nt4DrvFn[0]));
    }
    if (cj >= (ULONG)FIELD_OFFSET(DRVENABLEDATA, pdrvfn) + sizeof(DRVFN *)) {
        pded->pdrvfn = g_Nt4DrvFn;
    }
    return TRUE;
}
