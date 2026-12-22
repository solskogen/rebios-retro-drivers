/* SPDX-License-Identifier: MIT */
/*
 * vmhal9x.c - Windows 98 / 98SE DirectDraw 2D + Direct3D 7/8/9 HAL (vmhal9x.dll)
 *
 * Pairs with 16-bit igfx98.drv (dddrv.c) and 32-bit igfx98.vxd (FBHDA interface)
 * to provide:
 *   - Hardware-reported DirectDraw 2D surfaces, Blt (color/depth fill, copy,
 *     stretch, mirror, color-key), Lock/Unlock, Flip, and VBlank sync.
 *   - Built-in DX7/DX8/DX9 fixed-function Direct3D HAL powered by the shared
 *     integer rasterizer (drivers/display_igfx2k/igfx_d3d_rast.c) rendering
 *     directly into WB-cached WRAM surfaces.
 *
 * Compiled as a freestanding Win32 DLL with i686-w64-mingw32-gcc (no CRT,
 * imports strictly from kernel32.dll).
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <ddraw.h>
#include <ddrawi.h>
#include <d3d.h>
#include <d3dhal.h>
#include <stddef.h>
#include <stdint.h>

#include "3d_accel.h"
#include "igfx_d3d_rast.h"

/* Win98 kernel32.dll has no CRT here; common/win98_crt.o supplies memcpy/memset/memmove. */
void *memcpy(void *dst, const void *src, size_t n);
void *memset(void *dst, int c, size_t n);
void *memmove(void *dst, const void *src, size_t n);

#ifndef DDHAL_PLEASEALLOC_BLOCKSIZE
#define DDHAL_PLEASEALLOC_BLOCKSIZE 0x00000002L
#endif
#ifndef DDWAITVB_I_TESTVB
#define DDWAITVB_I_TESTVB 0x80000000L
#endif
#ifndef DDBLT_ALPHA
#define DDBLT_ALPHA 0x00000001L
#endif
#ifndef DDLOCK_READONLY
#define DDLOCK_READONLY 0x00000010L
#endif
#ifndef DDMODEINFO_PALETTIZED
#define DDMODEINFO_PALETTIZED 0x0001
#endif
#ifndef DDHALINFO_ISPRIMARYDISPLAY
#define DDHALINFO_ISPRIMARYDISPLAY 0x00000001L
#endif
#ifndef DDHALINFO_MODEXILLEGAL
#define DDHALINFO_MODEXILLEGAL 0x00000002L
#endif
#ifndef DDBLT_DEPTHFILL
#define DDBLT_DEPTHFILL 0x02000000L
#endif
#ifndef DDBLT_KEYDEST
#define DDBLT_KEYDEST 0x00002000L
#endif
#ifndef DDBLT_KEYDESTOVERRIDE
#define DDBLT_KEYDESTOVERRIDE 0x00004000L
#endif
#ifndef DDBLT_KEYSRC
#define DDBLT_KEYSRC 0x00008000L
#endif
#ifndef DDBLT_KEYSRCOVERRIDE
#define DDBLT_KEYSRCOVERRIDE 0x00010000L
#endif
#ifndef DDCAPS2_CANRENDERWINDOWED
#define DDCAPS2_CANRENDERWINDOWED 0x00080000L
#endif
#ifndef DDCAPS2_WIDESURFACES
#define DDCAPS2_WIDESURFACES 0x00001000L
#endif
#ifndef DDCAPS2_NOPAGELOCKREQUIRED
#define DDCAPS2_NOPAGELOCKREQUIRED 0x00000800L
#endif
#ifndef DDSCAPS_LOCALVIDMEM
#define DDSCAPS_LOCALVIDMEM 0x10000000L
#endif
#ifndef DDHAL_MISC2CB32_CREATESURFACEEX
#define DDHAL_MISC2CB32_CREATESURFACEEX 0x00000002L
#endif
#ifndef DDHAL_MISC2CB32_GETDRIVERSTATE
#define DDHAL_MISC2CB32_GETDRIVERSTATE 0x00000004L
#endif
#ifndef DDHAL_MISC2CB32_DESTROYDDLOCAL
#define DDHAL_MISC2CB32_DESTROYDDLOCAL 0x00000008L
#endif
#ifndef D3DHAL3_CLEAR2
#define D3DHAL3_CLEAR2 0x00000001L
#endif
#ifndef D3DHAL3_VALIDATETEXTURESTAGESTATE
#define D3DHAL3_VALIDATETEXTURESTAGESTATE 0x00000004L
#endif
#ifndef D3DHAL3_DRAWPRIMITIVES2
#define D3DHAL3_DRAWPRIMITIVES2 0x00000008L
#endif
#ifndef D3DERR_COMMAND_UNPARSED
#define D3DERR_COMMAND_UNPARSED ((HRESULT)0x88760384L)
#endif
#ifndef D3DERR_INVALIDCALL
#define D3DERR_INVALIDCALL ((HRESULT)0x8876086CL)
#endif

#ifndef D3DPCMPCAPS_ALL
#define D3DPCMPCAPS_ALL 0x000000FFUL
#endif
#ifndef D3DPBLENDCAPS_ALL
#define D3DPBLENDCAPS_ALL 0x00001FFFUL
#endif

/* MinGW <ddrawi.h> / <d3dhal.h> forward-declare these HAL data structs without bodies */
struct _DDHAL_WAITFORVERTICALBLANKDATA {
    LPDDRAWI_DIRECTDRAW_GBL      lpDD;
    DWORD                        dwFlags;
    DWORD                        bIsInVB;
    ULONG_PTR                    hEvent;
    HRESULT                      ddRVal;
    LPDDHAL_WAITFORVERTICALBLANK WaitForVerticalBlank;
};

struct _DDHAL_GETBLTSTATUSDATA {
    LPDDRAWI_DIRECTDRAW_GBL      lpDD;
    LPDDRAWI_DDRAWSURFACE_LCL    lpDDSurface;
    DWORD                        dwFlags;
    HRESULT                      ddRVal;
    LPDDHALSURFCB_GETBLTSTATUS   GetBltStatus;
};

struct _DDHAL_GETFLIPSTATUSDATA {
    LPDDRAWI_DIRECTDRAW_GBL      lpDD;
    LPDDRAWI_DDRAWSURFACE_LCL    lpDDSurface;
    DWORD                        dwFlags;
    HRESULT                      ddRVal;
    LPDDHALSURFCB_GETFLIPSTATUS  GetFlipStatus;
};

struct _DDHAL_FLIPTOGDISURFACEDATA {
    LPDDRAWI_DIRECTDRAW_GBL      lpDD;
    DWORD                        dwToGDI;
    DWORD                        dwReserved;
    HRESULT                      ddRVal;
    LPDDHAL_FLIPTOGDISURFACE     FlipToGDISurface;
};

struct _DDHAL_SETCOLORKEYDATA {
    LPDDRAWI_DIRECTDRAW_GBL      lpDD;
    LPDDRAWI_DDRAWSURFACE_LCL    lpDDSurface;
    DWORD                        dwFlags;
    DDCOLORKEY                   ckNew;
    HRESULT                      ddRVal;
    LPDDHALSURFCB_SETCOLORKEY    SetColorKey;
};

struct _DDHAL_CREATESURFACEEXDATA {
    DWORD                        dwFlags;
    LPDDRAWI_DIRECTDRAW_LCL      lpDDLcl;
    LPDDRAWI_DDRAWSURFACE_LCL    lpDDSLcl;
    HRESULT                      ddRVal;
};

struct _DDHAL_DESTROYDDLOCALDATA {
    DWORD                        dwFlags;
    LPDDRAWI_DIRECTDRAW_LCL      pDDLcl;
    HRESULT                      ddRVal;
};

struct _DDHAL_GETDRIVERSTATEDATA {
    DWORD                        dwFlags;
    ULONG_PTR                    dwhContext;
    LPDWORD                      lpdwStates;
    DWORD                        dwLength;
    HRESULT                      ddRVal;
};

struct _D3DHAL_VALIDATETEXTURESTAGESTATEDATA {
    ULONG_PTR                    dwhContext;
    DWORD                        dwFlags;
    ULONG_PTR                    dwReserved;
    DWORD                        dwNumPasses;
    HRESULT                      ddrval;
};

typedef HRESULT (WINAPI *PFN_D3DPARSEUNKNOWNCOMMAND)(LPVOID lpCmd, LPVOID *lplpRetCmd);

#define DISP_MODES_MAX 512

#pragma pack(push, 1)
typedef struct _DDHALMODEINFO2 {
    DWORD dwWidth;
    DWORD dwHeight;
    LONG  lPitch;
    DWORD dwBPP;
    WORD  wFlags;
    WORD  wRefreshRate;
    DWORD dwRBitMask;
    DWORD dwGBitMask;
    DWORD dwBBitMask;
    DWORD dwAlphaBitMask;
} DDHALMODEINFO2_t;

typedef struct _VMDAHALCB32 {
    LPDDHAL_DESTROYDRIVER            DestroyDriver;
    LPDDHAL_CREATESURFACE            CreateSurface;
    LPDDHAL_CANCREATESURFACE         CanCreateSurface;
    LPDDHALSURFCB_DESTROYSURFACE     DestroySurface;
    LPDDHALSURFCB_FLIP               Flip;
    LPDDHALSURFCB_SETCLIPLIST        SetClipList;
    LPDDHALSURFCB_LOCK               Lock;
    LPDDHALSURFCB_UNLOCK             Unlock;
    LPDDHALSURFCB_BLT                Blt;
    LPDDHALSURFCB_SETCOLORKEY        SetColorKey;
    LPDDHALSURFCB_ADDATTACHEDSURFACE AddAttachedSurface;
    LPDDHALSURFCB_GETBLTSTATUS       GetBltStatus;
    LPDDHALSURFCB_GETFLIPSTATUS      GetFlipStatus;
    LPDDHALSURFCB_UPDATEOVERLAY      UpdateOverlay;
    LPDDHALSURFCB_SETOVERLAYPOSITION SetOverlayPosition;
    LPDDHAL_GETDRIVERINFO            GetDriverInfo;
    LPDDHAL_WAITFORVERTICALBLANK     WaitForVerticalBlank;
    LPDDHAL_SETMODE                  SetMode;
    LPDDHAL_SETEXCLUSIVEMODE         SetExclusiveMode;
    LPDDHAL_FLIPTOGDISURFACE         FlipToGDISurface;
    DWORD                            flags;
} VMDAHALCB32_t;

typedef struct _VMDAHAL_D3DCAPS {
    DWORD ddscaps;
    DWORD zcaps;
    DWORD caps2;
    DWORD alpha_const;
    DWORD alpha_pixel;
    DWORD alpha_surface;
} VMDAHAL_D3DCAPS_t;

typedef struct _VMDAHAL {
    DWORD                     dwSize;
    DWORD                     vramLinear;
    DWORD                     vramSize;
    DWORD                     dwWidth;
    DWORD                     dwHeight;
    DWORD                     dwBpp;
    DWORD                     dwPitch;
    DDPIXELFORMAT             ddpf;
    DDHALINFO                 ddHALInfo;
    VIDMEM                    vidMem[4];
    VMDAHALCB32_t             cb32;
    DWORD                     hInstance;
    DWORD                     pFBHDA32;
    DWORD                     pFBHDA16;
    DWORD                     FBHDA_version;
    DWORD                     hDC;
    DDHALMODEINFO2_t          modes[DISP_MODES_MAX];
    DWORD                     modes_count;
    DWORD                     custom_mode_id;
    DWORD                     d3dhal_global;
    DWORD                     d3dhal_callbacks;
    VMDAHAL_D3DCAPS_t         d3dhal_flags;
    DDHAL_DDEXEBUFCALLBACKS   d3dhal_exebuffcallbacks;
    WORD                      invalid; /* 16-bit BOOL in Open Watcom vmdahal.h */
    WORD                      pad_d3d;
    D3DHAL_GLOBALDRIVERDATA   d3d_global_data;
    D3DHAL_CALLBACKS          d3d_callbacks;
    DDSURFACEDESC             d3d_tex_formats[6];
} VMDAHAL_t;
#pragma pack(pop)

/* Exact byte-layout verification against 16-bit Open Watcom igfx98.drv & Win98 DX7/8/9 ABI */
_Static_assert(sizeof(FBHDA_t) == 0x0118, "FBHDA_t size mismatch with 16-bit driver");
_Static_assert(offsetof(FBHDA_t, vram_pm32) == 0x0028, "FBHDA_t.vram_pm32 offset mismatch");
_Static_assert(offsetof(FBHDA_t, vram_size_virt) == 0x003C, "FBHDA_t.vram_size_virt offset mismatch");
_Static_assert(offsetof(FBHDA_t, vxdname) == 0x0040, "FBHDA_t.vxdname offset mismatch");
_Static_assert(offsetof(FBHDA_t, dd_fifo) == 0x00F0, "FBHDA_t.dd_fifo offset mismatch");

_Static_assert(sizeof(VMDAHAL_t) == 0x4EEC, "VMDAHAL_t size mismatch with 16-bit driver");
_Static_assert(offsetof(VMDAHAL_t, ddpf) == 0x001C, "VMDAHAL_t.ddpf offset mismatch");
_Static_assert(offsetof(VMDAHAL_t, ddHALInfo) == 0x003C, "VMDAHAL_t.ddHALInfo offset mismatch");
_Static_assert(offsetof(VMDAHAL_t, vidMem) == 0x0208, "VMDAHAL_t.vidMem offset mismatch");
_Static_assert(offsetof(VMDAHAL_t, cb32) == 0x0268, "VMDAHAL_t.cb32 offset mismatch");
_Static_assert(offsetof(VMDAHAL_t, hInstance) == 0x02BC, "VMDAHAL_t.hInstance offset mismatch");
_Static_assert(offsetof(VMDAHAL_t, pFBHDA32) == 0x02C0, "VMDAHAL_t.pFBHDA32 offset mismatch");
_Static_assert(offsetof(VMDAHAL_t, FBHDA_version) == 0x02C8, "VMDAHAL_t.FBHDA_version offset mismatch");
_Static_assert(offsetof(VMDAHAL_t, modes) == 0x02D0, "VMDAHAL_t.modes offset mismatch");
_Static_assert(offsetof(VMDAHAL_t, modes_count) == 0x4AD0, "VMDAHAL_t.modes_count offset mismatch");
_Static_assert(offsetof(VMDAHAL_t, d3dhal_global) == 0x4AD8, "VMDAHAL_t.d3dhal_global offset mismatch");
_Static_assert(offsetof(VMDAHAL_t, d3dhal_exebuffcallbacks) == 0x4AF8, "VMDAHAL_t.d3dhal_exebuffcallbacks offset mismatch");
_Static_assert(offsetof(VMDAHAL_t, invalid) == 0x4B14, "VMDAHAL_t.invalid offset mismatch");
_Static_assert(offsetof(VMDAHAL_t, d3d_global_data) == 0x4B18, "VMDAHAL_t.d3d_global_data offset mismatch");
_Static_assert(offsetof(VMDAHAL_t, d3d_callbacks) == 0x4BD8, "VMDAHAL_t.d3d_callbacks offset mismatch");
_Static_assert(offsetof(VMDAHAL_t, d3d_tex_formats) == 0x4C64, "VMDAHAL_t.d3d_tex_formats offset mismatch");

_Static_assert(sizeof(D3DHAL_GLOBALDRIVERDATA) == 0xC0, "D3DHAL_GLOBALDRIVERDATA x86 size mismatch");
_Static_assert(sizeof(D3DHAL_CALLBACKS3) == 0x18, "D3DHAL_CALLBACKS3 x86 size mismatch");
_Static_assert(sizeof(D3DHAL_CONTEXTCREATEDATA) == 0x18, "D3DHAL_CONTEXTCREATEDATA x86 size mismatch");
_Static_assert(sizeof(D3DHAL_DRAWPRIMITIVES2DATA) == 0x38, "D3DHAL_DRAWPRIMITIVES2DATA x86 size mismatch");
_Static_assert(sizeof(struct _DDHAL_CREATESURFACEEXDATA) == 0x10, "DDHAL_CREATESURFACEEXDATA x86 size mismatch");
_Static_assert(sizeof(struct _DDHAL_DESTROYDDLOCALDATA) == 0x0C, "DDHAL_DESTROYDDLOCALDATA x86 size mismatch");
_Static_assert(sizeof(struct _DDHAL_GETDRIVERSTATEDATA) == 0x14, "DDHAL_GETDRIVERSTATEDATA x86 size mismatch");
_Static_assert(sizeof(struct _D3DHAL_VALIDATETEXTURESTAGESTATEDATA) == 0x14, "VALIDATETSS x86 size mismatch");

/* =========================================================================
 * Per-process Driver & Direct3D State
 * ========================================================================= */

#define IGFX9X_MAX_LOCKS 16u
#define IGFX9X_MAX_SURFS 512u
#define IGFX9X_MAX_CTXS  32u

typedef struct _IGFX9X_LOCK_REC {
    BOOL                      inUse;
    LPDDRAWI_DDRAWSURFACE_LCL lpSurf;
    BOOL                      readOnly;
    BOOL                      hasRect;
    RECTL                     rect;
} IGFX9X_LOCK_REC;

typedef struct _IGFX9X_SURF_ENTRY {
    BOOL                      inUse;
    LPDDRAWI_DIRECTDRAW_LCL   lpDDLcl;
    LPDDRAWI_DDRAWSURFACE_LCL lpDDSLcl;
    DWORD                     dwHandle;
    FLATPTR                   fpVidMem;
    LONG                      lPitch;
    DWORD                     wWidth;
    DWORD                     wHeight;
    DWORD                     bpp;
    DWORD                     pf;
    DWORD                     zBitMask;
    DWORD                     ddsCaps;
} IGFX9X_SURF_ENTRY;

typedef struct _IGFX9X_CTX {
    BOOL                      inUse;
    LPDDRAWI_DIRECTDRAW_LCL   lpDDLcl;
    LPDDRAWI_DDRAWSURFACE_LCL lpRtLcl;
    LPDDRAWI_DDRAWSURFACE_LCL lpZLcl;
    DWORD                     hRenderTarget;
    DWORD                     hZBuffer;
    FLATPTR                   rtFpVidMem;
    DWORD                     rtW;
    DWORD                     rtH;
    DWORD                     rtPitch;
    DWORD                     rtBpp;
    DWORD                     rtPf;
    FLATPTR                   zFpVidMem;
    DWORD                     zW;
    DWORD                     zH;
    DWORD                     zPitch;
    DWORD                     zBpp;
    DWORD                     zPf;
    DWORD                     zBitMask;
    IGFX_D3D_STATE            state;
} IGFX9X_CTX;

#define IGFX9X_MAX_PROCS 32u

typedef struct _IGFX9X_PROC_VXD {
    DWORD  pid;
    HANDLE hVxd;
} IGFX9X_PROC_VXD;

static HINSTANCE       g_hInst = NULL;
static IGFX9X_PROC_VXD g_procVxd[IGFX9X_MAX_PROCS];
static VMDAHAL_t      *g_hal   = NULL;
static FBHDA_t        *g_hda   = NULL;
static BOOL            g_exclusive = FALSE;

static IGFX9X_LOCK_REC           g_locks[IGFX9X_MAX_LOCKS];
static IGFX9X_SURF_ENTRY         g_d3dSurfs[IGFX9X_MAX_SURFS];
static IGFX9X_CTX                g_d3dCtxs[IGFX9X_MAX_CTXS];
static PFN_D3DPARSEUNKNOWNCOMMAND g_pfnParseUnknownCommand = NULL;

static D3DHAL_GLOBALDRIVERDATA        g_D3DGlobalData;
static D3DHAL_CALLBACKS               g_D3DCallbacks;
static D3DHAL_CALLBACKS3              g_D3DCallbacks3;
static D3DHAL_D3DEXTENDEDCAPS         g_D3DExtCaps;
static DDHAL_DDMISCELLANEOUS2CALLBACKS g_Misc2Callbacks;
static DDSURFACEDESC                  g_D3DTexFormats[6];
static BOOL                           g_D3DGlobalsInit = FALSE;

/* GUIDs for GetDriverInfo (explicit local constants; no uuid.lib dependency) */
static const GUID g_GuidD3DExtendedCaps = {
    0x7DE41F80UL, 0x9D93U, 0x11D0U,
    { 0x89U, 0xABU, 0x00U, 0xA0U, 0xC9U, 0x05U, 0x41U, 0x29U }
};
static const GUID g_GuidD3DCallbacks3 = {
    0xDDF41230UL, 0xEC0AU, 0x11D0U,
    { 0xA9U, 0xB6U, 0x00U, 0xAAU, 0x00U, 0xC0U, 0x99U, 0x3EU }
};
static const GUID g_GuidD3DParseUnknownCommandCallback = {
    0x2E04FFA0UL, 0x98E4U, 0x11D1U,
    { 0x8CU, 0xE1U, 0x00U, 0xA0U, 0xC9U, 0x06U, 0x29U, 0xA8U }
};
static const GUID g_GuidZPixelFormats = {
    0x93869880UL, 0x36CFU, 0x11D1U,
    { 0x9BU, 0x1BU, 0x00U, 0xAAU, 0x00U, 0xBBU, 0xB8U, 0xAEU }
};
static const GUID g_GuidMisc2Callbacks = {
    0x406B2F00UL, 0x3E5AU, 0x11D1U,
    { 0xB6U, 0x40U, 0x00U, 0xAAU, 0x00U, 0xA1U, 0xF9U, 0x6AU }
};

static BOOL guid_eq(const GUID *a, const GUID *b) {
    const BYTE *pa = (const BYTE *)a;
    const BYTE *pb = (const BYTE *)b;
    DWORD i;
    for (i = 0; i < sizeof(GUID); i++) {
        if (pa[i] != pb[i]) return FALSE;
    }
    return TRUE;
}

/* =========================================================================
 * VxD Control Channel Helpers (igfx98.vxd / MiniVDD DDB "IGFX98")
 * ========================================================================= */

static HANDLE vxd_open_raw(const char *vxdname) {
    char path[32];
    const char *p;
    int i;
    HANDLE h;

    /* Prefer the already-loaded static MiniVDD DDB ("IGFX98  ") so VWIN32
     * binds directly without invoking VXDLDR dynamic loading. */
    h = CreateFileA("\\\\.\\IGFX98", 0, 0, NULL, 0, 0, NULL);
    if (h != INVALID_HANDLE_VALUE)
        return h;

    path[0] = '\\';
    path[1] = '\\';
    path[2] = '.';
    path[3] = '\\';
    i = 4;
    p = (vxdname && vxdname[0]) ? vxdname : "igfx98.vxd";
    while (*p && i < (int)sizeof(path) - 1) {
        path[i++] = *p++;
    }
    path[i] = '\0';

    /* Open without FILE_FLAG_DELETE_ON_CLOSE so closing never unloads active MiniVDD */
    h = CreateFileA(path, 0, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        h = CreateFileA(path, 0, 0, NULL, 0, 0, NULL);
    }
    return h;
}

/* Because vmhal9x.dll's data/bss is IMAGE_SCN_MEM_SHARED across DDHELP.EXE and
 * client processes, each Win32 process must keep its own kernel VxD handle. */
static HANDLE vxd_get_handle(const char *vxdname) {
    DWORD pid = GetCurrentProcessId();
    DWORD i;
    DWORD freeIdx = IGFX9X_MAX_PROCS;
    HANDLE h;

    for (i = 0; i < IGFX9X_MAX_PROCS; i++) {
        if (g_procVxd[i].pid == pid && g_procVxd[i].hVxd != NULL && g_procVxd[i].hVxd != INVALID_HANDLE_VALUE) {
            return g_procVxd[i].hVxd;
        }
        if (freeIdx == IGFX9X_MAX_PROCS && g_procVxd[i].pid == 0u) {
            freeIdx = i;
        }
    }

    h = vxd_open_raw(vxdname);
    if (h != INVALID_HANDLE_VALUE && freeIdx < IGFX9X_MAX_PROCS) {
        g_procVxd[freeIdx].pid  = pid;
        g_procVxd[freeIdx].hVxd = h;
    }
    return h;
}

static void vxd_close(void) {
    DWORD pid = GetCurrentProcessId();
    DWORD i;
    for (i = 0; i < IGFX9X_MAX_PROCS; i++) {
        if (g_procVxd[i].pid == pid) {
            if (g_procVxd[i].hVxd != NULL && g_procVxd[i].hVxd != INVALID_HANDLE_VALUE) {
                CloseHandle(g_procVxd[i].hVxd);
            }
            g_procVxd[i].pid  = 0u;
            g_procVxd[i].hVxd = NULL;
        }
    }
}

static BOOL ensure_hda(void) {
    HANDLE hVxd = vxd_get_handle(g_hda ? g_hda->vxdname : "igfx98.vxd");
    if (!g_hda && hVxd != INVALID_HANDLE_VALUE) {
        DWORD hdaPtr = 0;
        DWORD ret = 0;
        if (DeviceIoControl(hVxd, OP_FBHDA_SETUP, NULL, 0, &hdaPtr, sizeof(hdaPtr), &ret, NULL) &&
            hdaPtr != 0) {
            g_hda = (FBHDA_t *)hdaPtr;
        }
    }
    return (g_hda != NULL && hVxd != INVALID_HANDLE_VALUE);
}

static void vxd_access_rect(DWORD left, DWORD top, DWORD right, DWORD bottom) {
    HANDLE hVxd = vxd_get_handle(g_hda ? g_hda->vxdname : "igfx98.vxd");
    DWORD rect[4];
    DWORD ret = 0;
    if (hVxd != INVALID_HANDLE_VALUE && right > left && bottom > top) {
        rect[0] = left;
        rect[1] = top;
        rect[2] = right;
        rect[3] = bottom;
        DeviceIoControl(hVxd, OP_FBHDA_ACCESS_RECT, rect, sizeof(rect), NULL, 0, &ret, NULL);
    }
}

static BOOL vxd_swap(DWORD offset, DWORD flags) {
    HANDLE hVxd = vxd_get_handle(g_hda ? g_hda->vxdname : "igfx98.vxd");
    DWORD in[2];
    DWORD out = 0;
    DWORD ret = 0;
    if (hVxd == INVALID_HANDLE_VALUE)
        return FALSE;
    in[0] = offset;
    in[1] = flags;
    if (DeviceIoControl(hVxd, OP_FBHDA_SWAP, in, sizeof(in), &out, sizeof(out), &ret, NULL)) {
        return out != 0;
    }
    return FALSE;
}

typedef struct _VXD_MODE_OUT {
    DWORD        ok;
    FBHDA_mode_t mode;
} VXD_MODE_OUT;

static BOOL vxd_mode_query(DWORD idx, FBHDA_mode_t *outMode) {
    HANDLE hVxd = vxd_get_handle(g_hda ? g_hda->vxdname : "igfx98.vxd");
    VXD_MODE_OUT out;
    DWORD ret = 0;
    if (hVxd == INVALID_HANDLE_VALUE)
        return FALSE;
    memset(&out, 0, sizeof(out));
    if (DeviceIoControl(hVxd, OP_FBHDA_MODE_QUERY, &idx, sizeof(idx), &out, sizeof(out), &ret, NULL)) {
        if (out.ok) {
            *outMode = out.mode;
            return TRUE;
        }
    }
    return FALSE;
}

static BOOL is_visible_surface(FLATPTR fpVidMem) {
    if (!g_hda || fpVidMem == 0)
        return FALSE;
    return (fpVidMem == (FLATPTR)((BYTE *)g_hda->vram_pm32 + g_hda->surface));
}

static DWORD get_surface_bytes_per_pixel(LPDDRAWI_DDRAWSURFACE_LCL lcl, DWORD *bitsOut) {
    DWORD bpp = 0;
    if (lcl && lcl->lpGbl &&
        ((lcl->dwFlags & DDRAWISURF_HASPIXELFORMAT) != 0u ||
         (lcl->ddsCaps.dwCaps & DDSCAPS_ZBUFFER) != 0u)) {
        const DDPIXELFORMAT *pf = &lcl->lpGbl->ddpfSurface;
        if ((pf->dwFlags & DDPF_ZBUFFER) != 0u || (lcl->ddsCaps.dwCaps & DDSCAPS_ZBUFFER) != 0u) {
            bpp = pf->dwZBufferBitDepth;
        } else if (pf->dwFlags & DDPF_RGB) {
            bpp = pf->dwRGBBitCount;
        }
    }
    if (bpp == 0u && g_hda) {
        bpp = g_hda->bpp;
    }
    if (bpp == 15u) bpp = 16u;
    if (bitsOut) *bitsOut = bpp;
    return (bpp + 7u) / 8u;
}

static void get_surface_pixel_format(
    LPDDRAWI_DDRAWSURFACE_LCL lcl,
    DWORD *flagsOut,
    DWORD *bitsOut,
    DWORD *rOut,
    DWORD *gOut,
    DWORD *bOut,
    DWORD *aOut)
{
    if (lcl && lcl->lpGbl &&
        ((lcl->dwFlags & DDRAWISURF_HASPIXELFORMAT) != 0u ||
         (lcl->ddsCaps.dwCaps & DDSCAPS_ZBUFFER) != 0u)) {
        const DDPIXELFORMAT *pf = &lcl->lpGbl->ddpfSurface;
        if ((pf->dwFlags & DDPF_ZBUFFER) != 0u || (lcl->ddsCaps.dwCaps & DDSCAPS_ZBUFFER) != 0u) {
            *flagsOut = DDPF_ZBUFFER;
            *bitsOut  = pf->dwZBufferBitDepth;
            *rOut     = pf->dwStencilBitDepth;
            *gOut     = pf->dwGBitMask;
            *bOut     = pf->dwBBitMask;
            *aOut     = 0u;
            return;
        }
        *flagsOut = pf->dwFlags & (DDPF_RGB | DDPF_PALETTEINDEXED8 | DDPF_ALPHAPIXELS);
        *bitsOut  = (pf->dwRGBBitCount == 15u) ? 16u : pf->dwRGBBitCount;
        *rOut     = pf->dwRBitMask;
        *gOut     = pf->dwGBitMask;
        *bOut     = pf->dwBBitMask;
        *aOut     = (pf->dwFlags & DDPF_ALPHAPIXELS) ? pf->dwRGBAlphaBitMask : 0u;
        return;
    }

    if (g_hda) {
        DWORD bpp = g_hda->bpp;
        *bitsOut = (bpp == 15u) ? 16u : bpp;
        *aOut    = 0u;
        if (bpp == 8u) {
            *flagsOut = DDPF_RGB | DDPF_PALETTEINDEXED8;
            *rOut = *gOut = *bOut = 0u;
        } else if (bpp == 15u) {
            *flagsOut = DDPF_RGB;
            *rOut = 0x7C00u; *gOut = 0x03E0u; *bOut = 0x001Fu;
        } else if (bpp == 16u) {
            *flagsOut = DDPF_RGB;
            *rOut = 0xF800u; *gOut = 0x07E0u; *bOut = 0x001Fu;
        } else {
            *flagsOut = DDPF_RGB;
            *rOut = 0x00FF0000u; *gOut = 0x0000FF00u; *bOut = 0x000000FFu;
        }
        return;
    }

    *flagsOut = *bitsOut = *rOut = *gOut = *bOut = *aOut = 0u;
}

static BOOL same_pixel_format(LPDDRAWI_DDRAWSURFACE_LCL a, LPDDRAWI_DDRAWSURFACE_LCL b) {
    DWORD f1, bpp1, r1, g1, b1, a1;
    DWORD f2, bpp2, r2, g2, b2, a2;
    get_surface_pixel_format(a, &f1, &bpp1, &r1, &g1, &b1, &a1);
    get_surface_pixel_format(b, &f2, &bpp2, &r2, &g2, &b2, &a2);
    return (f1 == f2 && bpp1 == bpp2 && r1 == r2 && g1 == g2 && b1 == b2 && a1 == a2);
}

static DWORD d3d_classify_pf(const DDPIXELFORMAT *pf, DWORD ddsCaps, DWORD *outZMask, DWORD *outBpp) {
    DWORD bpp = 0u;
    if (outZMask) *outZMask = 0u;
    if (!pf) return IGFX_PF_UNKNOWN;

    if ((ddsCaps & DDSCAPS_ZBUFFER) != 0u || (pf->dwFlags & DDPF_ZBUFFER) != 0u) {
        bpp = pf->dwZBufferBitDepth;
        if (outBpp) *outBpp = bpp;
        if (bpp == 16u) {
            if (outZMask) *outZMask = 0x0000FFFFu;
            return IGFX_PF_D16;
        }
        if (bpp == 32u) {
            DWORD zm = (pf->dwGBitMask != 0u) ? pf->dwGBitMask : 0x00FFFFFFu;
            if (outZMask) *outZMask = zm;
            return (zm == 0xFFFFFFFFu) ? IGFX_PF_D32 : IGFX_PF_D24X8;
        }
        return IGFX_PF_UNKNOWN;
    }

    bpp = pf->dwRGBBitCount;
    if (outBpp) *outBpp = bpp;
    if ((pf->dwFlags & DDPF_RGB) == 0u) {
        return IGFX_PF_UNKNOWN;
    }
    if (bpp == 32u) {
        return ((pf->dwFlags & DDPF_ALPHAPIXELS) != 0u && pf->dwRGBAlphaBitMask != 0u)
               ? IGFX_PF_A8R8G8B8 : IGFX_PF_X8R8G8B8;
    }
    if (bpp == 16u) {
        if (pf->dwRBitMask == 0xF800u && pf->dwGBitMask == 0x07E0u && pf->dwBBitMask == 0x001Fu) {
            return IGFX_PF_R5G6B5;
        }
        if (pf->dwRBitMask == 0x0F00u && pf->dwGBitMask == 0x00F0u && pf->dwBBitMask == 0x000Fu) {
            return IGFX_PF_A4R4G4B4;
        }
        if (pf->dwRBitMask == 0x7C00u && pf->dwGBitMask == 0x03E0u && pf->dwBBitMask == 0x001Fu) {
            return ((pf->dwFlags & DDPF_ALPHAPIXELS) != 0u && pf->dwRGBAlphaBitMask != 0u)
                   ? IGFX_PF_A1R5G5B5 : IGFX_PF_X1R5G5B5;
        }
    }
    return IGFX_PF_UNKNOWN;
}

static BOOL d3d_pf_supported(const DDPIXELFORMAT *pf, DWORD ddsCaps) {
    DWORD zMask = 0u, bpp = 0u;
    if (!pf) return FALSE;
    if ((ddsCaps & DDSCAPS_ZBUFFER) != 0u || (pf->dwFlags & DDPF_ZBUFFER) != 0u) {
        return (d3d_classify_pf(pf, ddsCaps, &zMask, &bpp) != IGFX_PF_UNKNOWN);
    }
    if ((ddsCaps & (DDSCAPS_TEXTURE | DDSCAPS_3DDEVICE)) != 0u) {
        return (d3d_classify_pf(pf, ddsCaps, &zMask, &bpp) != IGFX_PF_UNKNOWN);
    }
    return ((pf->dwFlags & DDPF_RGB) != 0u && pf->dwRGBBitCount >= 8u);
}

/* =========================================================================
 * Mode List Builder
 * ========================================================================= */

static void fill_mode_entry(DDHALMODEINFO2_t *m, DWORD w, DWORD h, DWORD bpp, LONG pitch, WORD refresh) {
    DWORD calcPitch = pitch > 0 ? (DWORD)pitch : (((w * ((bpp + 7u) / 8u)) + 3u) & ~3u);
    memset(m, 0, sizeof(*m));
    m->dwWidth      = w;
    m->dwHeight     = h;
    m->lPitch       = (LONG)calcPitch;
    m->dwBPP        = bpp;
    m->wRefreshRate = refresh;

    switch (bpp) {
    case 8:
        m->wFlags = DDMODEINFO_PALETTIZED;
        break;
    case 15:
        m->dwBPP  = 16;
        m->wFlags = 0; /* 555 vs 565 conveyed strictly via bitmasks; 0x0002 is DDMODEINFO_MODEX */
        m->dwRBitMask = 0x7C00u;
        m->dwGBitMask = 0x03E0u;
        m->dwBBitMask = 0x001Fu;
        break;
    case 16:
        m->dwRBitMask = 0xF800u;
        m->dwGBitMask = 0x07E0u;
        m->dwBBitMask = 0x001Fu;
        break;
    case 24:
    case 32:
        m->dwRBitMask = 0x00FF0000u;
        m->dwGBitMask = 0x0000FF00u;
        m->dwBBitMask = 0x000000FFu;
        break;
    default:
        break;
    }
}

static BOOL mode_in_list(const VMDAHAL_t *hal, DWORD w, DWORD h, DWORD bpp) {
    DWORD i;
    DWORD normBpp = (bpp == 15u) ? 16u : bpp;
    for (i = 0; i < hal->modes_count; i++) {
        if (hal->modes[i].dwWidth == w && hal->modes[i].dwHeight == h &&
            hal->modes[i].dwBPP == normBpp) {
            if (normBpp != 16u)
                return TRUE;
            if ((bpp == 15u && hal->modes[i].dwRBitMask == 0x7C00u) ||
                (bpp == 16u && hal->modes[i].dwRBitMask == 0xF800u)) {
                return TRUE;
            }
        }
    }
    return FALSE;
}

static void populate_modes(VMDAHAL_t *hal, FBHDA_t *hda) {
    static const WORD kStdRes[][2] = {
        { 640, 480 }, { 800, 600 }, { 1024, 768 }, { 1280, 720 },
        { 1280, 1024 }, { 1600, 900 }, { 1920, 1080 }
    };
    static const BYTE kStdBpps[] = { 8, 16, 32 };
    DWORD idx, ri, bi;
    BOOL curFound = FALSE;

    hal->modes_count = 0;
    for (idx = 0; idx < DISP_MODES_MAX && hal->modes_count < DISP_MODES_MAX; idx++) {
        FBHDA_mode_t m;
        WORD refresh = 60;
        if (!vxd_mode_query(idx, &m))
            break;
        if (m.bpp < 8)
            continue;
        if (m.refresh[0] > 0)
            refresh = (WORD)m.refresh[0];
        if (!mode_in_list(hal, m.width, m.height, m.bpp)) {
            fill_mode_entry(&hal->modes[hal->modes_count++], m.width, m.height, m.bpp, 0, refresh);
        }
        if (m.width == hda->width && m.height == hda->height && m.bpp == hda->bpp) {
            curFound = TRUE;
        }
    }

    /* Always include standard scaled modes that igfx98.vxd supports via WRAM scaling */
    for (ri = 0; ri < (sizeof(kStdRes) / sizeof(kStdRes[0])); ri++) {
        for (bi = 0; bi < (sizeof(kStdBpps) / sizeof(kStdBpps[0])); bi++) {
            DWORD w = kStdRes[ri][0], h = kStdRes[ri][1], b = kStdBpps[bi];
            DWORD pitch = (((w * ((b + 7u) / 8u)) + 3u) & ~3u);
            if (hal->modes_count >= DISP_MODES_MAX)
                break;
            if (hda->vram_size_virt > 0 && h > (hda->vram_size_virt / pitch))
                continue;
            if (!mode_in_list(hal, w, h, b)) {
                fill_mode_entry(&hal->modes[hal->modes_count++], w, h, b, 0, 60);
                if (w == hda->width && h == hda->height && b == hda->bpp)
                    curFound = TRUE;
            }
        }
    }

    /* Always guarantee the current UEFI GOP / VESA mode is present for DDCreateDriverObject */
    if (!curFound && hal->modes_count < DISP_MODES_MAX && hda->width > 0 && hda->height > 0 && hda->bpp >= 8) {
        fill_mode_entry(&hal->modes[hal->modes_count++],
                        hda->width, hda->height, hda->bpp, (LONG)hda->pitch, 60);
    }
}

/* =========================================================================
 * D3D Surface / Context Registry Helpers
 * ========================================================================= */

static IGFX9X_SURF_ENTRY *d3d_find_surf(LPDDRAWI_DIRECTDRAW_LCL lpDDLcl, DWORD dwHandle) {
    DWORD i;
    if (dwHandle == 0u) return NULL;
    for (i = 0; i < IGFX9X_MAX_SURFS; i++) {
        IGFX9X_SURF_ENTRY *e = &g_d3dSurfs[i];
        if (e->inUse && e->dwHandle == dwHandle &&
            (lpDDLcl == NULL || e->lpDDLcl == lpDDLcl || e->lpDDLcl == NULL)) {
            return e;
        }
    }
    return NULL;
}

static void d3d_register_surf_one(LPDDRAWI_DIRECTDRAW_LCL lpDDLcl, LPDDRAWI_DDRAWSURFACE_LCL lpDDSLcl) {
    LPDDRAWI_DDRAWSURFACE_GBL gbl;
    DWORD handle, zMask = 0u, bpp = 0u, pf = IGFX_PF_UNKNOWN;
    IGFX9X_SURF_ENTRY *slot;
    DWORD i;

    if (!lpDDSLcl || !lpDDSLcl->lpGbl || !lpDDSLcl->lpSurfMore)
        return;

    handle = lpDDSLcl->lpSurfMore->dwSurfaceHandle;
    if (handle == 0u)
        return;

    gbl = lpDDSLcl->lpGbl;
    slot = d3d_find_surf(lpDDLcl, handle);
    if ((lpDDSLcl->ddsCaps.dwCaps & DDSCAPS_SYSTEMMEMORY) == 0u &&
        gbl->fpVidMem == 0 &&
        (lpDDSLcl->ddsCaps.dwCaps & DDSCAPS_PRIMARYSURFACE) == 0u) {
        if (slot) memset(slot, 0, sizeof(*slot));
        return;
    }

    if (!slot) {
        for (i = 0; i < IGFX9X_MAX_SURFS; i++) {
            if (!g_d3dSurfs[i].inUse) {
                slot = &g_d3dSurfs[i];
                break;
            }
        }
    }
    if (!slot) return;

    if ((lpDDSLcl->dwFlags & DDRAWISURF_HASPIXELFORMAT) != 0u ||
        (lpDDSLcl->ddsCaps.dwCaps & DDSCAPS_ZBUFFER) != 0u ||
        gbl->ddpfSurface.dwSize == sizeof(DDPIXELFORMAT)) {
        pf = d3d_classify_pf(&gbl->ddpfSurface, lpDDSLcl->ddsCaps.dwCaps, &zMask, &bpp);
    }
    if (bpp == 0u || pf == IGFX_PF_UNKNOWN) {
        if (g_hda && (lpDDSLcl->ddsCaps.dwCaps & DDSCAPS_ZBUFFER) == 0u) {
            bpp = (g_hda->bpp == 15u) ? 16u : g_hda->bpp;
            pf  = (g_hda->bpp == 32u) ? IGFX_PF_X8R8G8B8 :
                  (g_hda->bpp == 16u) ? IGFX_PF_R5G6B5 :
                  (g_hda->bpp == 15u) ? IGFX_PF_X1R5G5B5 : IGFX_PF_UNKNOWN;
        }
    }

    slot->inUse    = TRUE;
    slot->lpDDLcl  = lpDDLcl;
    slot->lpDDSLcl = lpDDSLcl;
    slot->dwHandle = handle;
    slot->fpVidMem = gbl->fpVidMem;
    slot->lPitch   = gbl->lPitch;
    slot->wWidth   = (DWORD)gbl->wWidth;
    slot->wHeight  = (DWORD)gbl->wHeight;
    slot->bpp      = bpp;
    slot->pf       = pf;
    slot->zBitMask = zMask;
    slot->ddsCaps  = lpDDSLcl->ddsCaps.dwCaps;
}

static void d3d_register_surf_tree(
    LPDDRAWI_DIRECTDRAW_LCL lpDDLcl,
    LPDDRAWI_DDRAWSURFACE_LCL lpDDSLcl,
    DWORD depth)
{
    LPATTACHLIST al;
    DWORD guard = 0u;
    if (!lpDDSLcl || depth > 8u) return;

    d3d_register_surf_one(lpDDLcl, lpDDSLcl);
    al = lpDDSLcl->lpAttachList;
    while (al && guard < 32u) {
        if (al->lpAttached && al->lpAttached != lpDDSLcl) {
            d3d_register_surf_tree(lpDDLcl, al->lpAttached, depth + 1u);
        }
        al = al->lpLink;
        guard++;
    }
}

static void d3d_unregister_surf(LPDDRAWI_DDRAWSURFACE_LCL lpDDSLcl) {
    DWORD i;
    DWORD h = (lpDDSLcl && lpDDSLcl->lpSurfMore) ? lpDDSLcl->lpSurfMore->dwSurfaceHandle : 0u;

    for (i = 0; i < IGFX9X_MAX_SURFS; i++) {
        IGFX9X_SURF_ENTRY *e = &g_d3dSurfs[i];
        if (!e->inUse) continue;
        if (h != 0u) {
            if (e->dwHandle == h) {
                memset(e, 0, sizeof(*e));
            } else if (e->lpDDSLcl == lpDDSLcl) {
                e->lpDDSLcl = NULL;
            }
        } else if (e->lpDDSLcl == lpDDSLcl) {
            memset(e, 0, sizeof(*e));
        }
    }
    for (i = 0; i < IGFX9X_MAX_CTXS; i++) {
        IGFX9X_CTX *c = &g_d3dCtxs[i];
        if (!c->inUse) continue;
        if (h != 0u) {
            if (c->hRenderTarget == h) {
                c->lpRtLcl = NULL;
                c->rtFpVidMem = 0;
                c->hRenderTarget = 0u;
            } else if (c->lpRtLcl == lpDDSLcl) {
                c->lpRtLcl = NULL;
            }
            if (c->hZBuffer == h) {
                c->lpZLcl = NULL;
                c->zFpVidMem = 0;
                c->hZBuffer = 0u;
            } else if (c->lpZLcl == lpDDSLcl) {
                c->lpZLcl = NULL;
            }
        } else {
            if (c->lpRtLcl == lpDDSLcl) {
                c->lpRtLcl = NULL;
                c->rtFpVidMem = 0;
            }
            if (c->lpZLcl == lpDDSLcl) {
                c->lpZLcl = NULL;
                c->zFpVidMem = 0;
                c->hZBuffer = 0u;
            }
        }
    }
}

static void d3d_refresh_surf_live(IGFX9X_SURF_ENTRY *e) {
    if (!e || !e->inUse || !e->lpDDSLcl || !e->lpDDSLcl->lpGbl)
        return;
    /* In Win98 DDRAW, Flip() swaps both lpGbl->fpVidMem and lpSurfMore->dwSurfaceHandle
     * between primary and backbuffer. A D3D surface handle always tracks its physical
     * video memory buffer, so only refresh from lpDDSLcl if it still holds e->dwHandle. */
    if (e->dwHandle != 0u &&
        (!e->lpDDSLcl->lpSurfMore || e->lpDDSLcl->lpSurfMore->dwSurfaceHandle != e->dwHandle)) {
        return;
    }
    if (e->lpDDSLcl->lpGbl->fpVidMem != 0) {
        e->fpVidMem = e->lpDDSLcl->lpGbl->fpVidMem;
    }
    if (e->lpDDSLcl->lpGbl->lPitch > 0) {
        e->lPitch = e->lpDDSLcl->lpGbl->lPitch;
    }
}

static void d3d_refresh_ctx_live(IGFX9X_CTX *ctx) {
    if (!ctx || !ctx->inUse) return;
    if (ctx->lpRtLcl && ctx->lpRtLcl->lpGbl) {
        if (ctx->hRenderTarget == 0u ||
            (ctx->lpRtLcl->lpSurfMore &&
             ctx->lpRtLcl->lpSurfMore->dwSurfaceHandle == ctx->hRenderTarget)) {
            if (ctx->lpRtLcl->lpGbl->fpVidMem != 0) {
                ctx->rtFpVidMem = ctx->lpRtLcl->lpGbl->fpVidMem;
            }
            if (ctx->lpRtLcl->lpGbl->lPitch > 0) {
                ctx->rtPitch = (DWORD)ctx->lpRtLcl->lpGbl->lPitch;
            }
        }
    }
    if (ctx->lpZLcl && ctx->lpZLcl->lpGbl) {
        if (ctx->hZBuffer == 0u ||
            (ctx->lpZLcl->lpSurfMore &&
             ctx->lpZLcl->lpSurfMore->dwSurfaceHandle == ctx->hZBuffer)) {
            if (ctx->lpZLcl->lpGbl->fpVidMem != 0) {
                ctx->zFpVidMem = ctx->lpZLcl->lpGbl->fpVidMem;
            }
            if (ctx->lpZLcl->lpGbl->lPitch > 0) {
                ctx->zPitch = (DWORD)ctx->lpZLcl->lpGbl->lPitch;
            }
        }
    }
}

static void d3d_flush_ctx_dirty(IGFX9X_CTX *ctx) {
    LONG l, t, r, b;
    if (!ctx || !ctx->state.dirtyValid) return;

    l = ctx->state.dirtyL;
    t = ctx->state.dirtyT;
    r = ctx->state.dirtyR;
    b = ctx->state.dirtyB;
    igfx_d3d_dirty_reset(&ctx->state);

    if (!g_hda || !is_visible_surface(ctx->rtFpVidMem))
        return;

    if (l < 0) l = 0;
    if (t < 0) t = 0;
    if (r > (LONG)g_hda->width) r = (LONG)g_hda->width;
    if (b > (LONG)g_hda->height) b = (LONG)g_hda->height;
    if (r > l && b > t) {
        vxd_access_rect((DWORD)l, (DWORD)t, (DWORD)r, (DWORD)b);
    }
}

/* =========================================================================
 * DirectDraw 2D + ExecuteBuffer HAL Callbacks (__stdcall)
 * ========================================================================= */

static DWORD WINAPI HalCanCreateSurface(LPDDHAL_CANCREATESURFACEDATA pd) {
    LPDDSURFACEDESC desc = pd ? pd->lpDDSurfaceDesc : NULL;
    DWORD caps;

    if (!pd || !desc) {
        if (pd) pd->ddRVal = DDERR_INVALIDPARAMS;
        return DDHAL_DRIVER_HANDLED;
    }

    caps = desc->ddsCaps.dwCaps;
    /* Reject hardware overlays (not advertised) */
    if (caps & DDSCAPS_OVERLAY) {
        pd->ddRVal = DDERR_UNSUPPORTED;
        return DDHAL_DRIVER_HANDLED;
    }

    if (pd->bIsDifferentPixelFormat && (desc->dwFlags & DDSD_PIXELFORMAT)) {
        if (!d3d_pf_supported(&desc->ddpfPixelFormat, caps)) {
            pd->ddRVal = DDERR_UNSUPPORTED;
            return DDHAL_DRIVER_HANDLED;
        }
    } else if (caps & DDSCAPS_ZBUFFER) {
        DWORD zbits = (desc->dwFlags & DDSD_ZBUFFERBITDEPTH) ? desc->dwZBufferBitDepth : 0u;
        if (zbits != 0u && zbits != 16u && zbits != 32u) {
            pd->ddRVal = DDERR_UNSUPPORTED;
            return DDHAL_DRIVER_HANDLED;
        }
    }

    pd->ddRVal = DD_OK;
    return DDHAL_DRIVER_HANDLED;
}

static DWORD WINAPI HalCreateSurface(LPDDHAL_CREATESURFACEDATA pd) {
    DWORD i;
    BOOL needHeapAlloc = FALSE;

    if (!pd || !ensure_hda() || !pd->lplpSList || pd->dwSCnt == 0) {
        if (pd) pd->ddRVal = DDERR_GENERIC;
        return DDHAL_DRIVER_HANDLED;
    }

    for (i = 0; i < pd->dwSCnt; i++) {
        LPDDRAWI_DDRAWSURFACE_LCL lcl = pd->lplpSList[i];
        LPDDRAWI_DDRAWSURFACE_GBL gbl;
        DWORD caps, bpp = 0, bytesPerPx, pitch, size, height;

        if (!lcl || !lcl->lpGbl)
            continue;
        gbl  = lcl->lpGbl;
        caps = lcl->ddsCaps.dwCaps;

        if (caps & DDSCAPS_SYSTEMMEMORY) {
            needHeapAlloc = TRUE;
            continue;
        }

        if (caps & DDSCAPS_PRIMARYSURFACE) {
            if (g_hda->surface != g_hda->system_surface) {
                vxd_swap(g_hda->system_surface, 0);
            }
            gbl->fpVidMem = (FLATPTR)((BYTE *)g_hda->vram_pm32 + g_hda->system_surface);
            gbl->lPitch   = (LONG)g_hda->pitch;
            continue;
        }

        if (caps & DDSCAPS_EXECUTEBUFFER) {
            DWORD linSz = gbl->dwLinearSize;
            if (linSz == 0u) linSz = (DWORD)gbl->wWidth;
            if (linSz == 0u) linSz = 4096u;
            linSz = (linSz + 15u) & ~15u;
            gbl->lPitch       = (LONG)linSz;
            gbl->fpVidMem     = DDHAL_PLEASEALLOC_BLOCKSIZE;
            gbl->dwBlockSizeX = linSz;
            gbl->dwBlockSizeY = 1u;
            needHeapAlloc     = TRUE;
            continue;
        }

        bytesPerPx = get_surface_bytes_per_pixel(lcl, &bpp);
        if (bytesPerPx == 0)
            bytesPerPx = 4;
        height = (DWORD)gbl->wHeight;

        if ((caps & (DDSCAPS_FLIP | DDSCAPS_BACKBUFFER)) &&
            (DWORD)gbl->wWidth == g_hda->width &&
            height == g_hda->height &&
            bytesPerPx == ((g_hda->bpp + 7u) / 8u)) {
            pitch = g_hda->pitch;
            if (height > 0u && pitch > (0xFFFFFFFFu / height)) {
                pd->ddRVal = DDERR_OUTOFVIDEOMEMORY;
                return DDHAL_DRIVER_HANDLED;
            }
            size = pitch * height;
            if (g_hda->stride > size)
                size = g_hda->stride;
        } else {
            DWORD w = (DWORD)gbl->wWidth;
            if (w > (0xFFFFFFFFu - 3u) / bytesPerPx) {
                pd->ddRVal = DDERR_OUTOFVIDEOMEMORY;
                return DDHAL_DRIVER_HANDLED;
            }
            pitch = ((w * bytesPerPx) + 3u) & ~3u;
            if (height > 0u && pitch > (0xFFFFFFFFu / height)) {
                pd->ddRVal = DDERR_OUTOFVIDEOMEMORY;
                return DDHAL_DRIVER_HANDLED;
            }
            size = pitch * height;
        }

        if (size == 0)
            size = pitch ? pitch : 64u;

        gbl->lPitch       = (LONG)pitch;
        gbl->fpVidMem     = DDHAL_PLEASEALLOC_BLOCKSIZE;
        gbl->dwBlockSizeX = size;
        gbl->dwBlockSizeY = 1u;
        needHeapAlloc     = TRUE;
    }

    pd->ddRVal = DD_OK;
    return needHeapAlloc ? DDHAL_DRIVER_NOTHANDLED : DDHAL_DRIVER_HANDLED;
}

static DWORD WINAPI HalDestroySurface(LPDDHAL_DESTROYSURFACEDATA pd) {
    DWORD i;
    if (pd && pd->lpDDSurface) {
        d3d_unregister_surf(pd->lpDDSurface);
        for (i = 0; i < IGFX9X_MAX_LOCKS; i++) {
            if (g_locks[i].inUse && g_locks[i].lpSurf == pd->lpDDSurface) {
                g_locks[i].inUse = FALSE;
            }
        }
        if (ensure_hda() && pd->lpDDSurface->lpGbl) {
            if (is_visible_surface(pd->lpDDSurface->lpGbl->fpVidMem) &&
                g_hda->surface != g_hda->system_surface) {
                vxd_swap(g_hda->system_surface, 0);
            }
        }
    }
    /* Let DirectDraw free any heap-allocated VRAM block */
    return DDHAL_DRIVER_NOTHANDLED;
}

static DWORD WINAPI HalLock(LPDDHAL_LOCKDATA pd) {
    LPDDRAWI_DDRAWSURFACE_GBL gbl;
    BYTE *base;
    DWORD bpp = 0, bytesPerPx, i;

    if (!pd || !ensure_hda() || !pd->lpDDSurface || !pd->lpDDSurface->lpGbl) {
        if (pd) pd->ddRVal = DDERR_INVALIDPARAMS;
        return DDHAL_DRIVER_HANDLED;
    }

    gbl = pd->lpDDSurface->lpGbl;
    if (gbl->fpVidMem == 0) {
        pd->ddRVal = DDERR_SURFACELOST;
        return DDHAL_DRIVER_HANDLED;
    }

    bytesPerPx = get_surface_bytes_per_pixel(pd->lpDDSurface, &bpp);
    if (bytesPerPx == 0)
        bytesPerPx = 4;

    base = (BYTE *)gbl->fpVidMem;
    if (pd->bHasRect) {
        if (pd->rArea.left < 0 || pd->rArea.top < 0 ||
            pd->rArea.right <= pd->rArea.left || pd->rArea.bottom <= pd->rArea.top ||
            pd->rArea.right > (LONG)gbl->wWidth || pd->rArea.bottom > (LONG)gbl->wHeight ||
            gbl->lPitch <= 0) {
            pd->ddRVal = DDERR_INVALIDRECT;
            return DDHAL_DRIVER_HANDLED;
        }
        pd->lpSurfData = (LPVOID)(base +
                         (DWORD)pd->rArea.top * (DWORD)gbl->lPitch +
                         (DWORD)pd->rArea.left * bytesPerPx);
    } else {
        pd->lpSurfData = (LPVOID)base;
    }

    /* Record locked rect so HalUnlock flushes only the modified region without
     * ever touching fb_lock_cnt (prevents desktop freezes if an app exits mid-lock). */
    for (i = 0; i < IGFX9X_MAX_LOCKS; i++) {
        if (!g_locks[i].inUse || g_locks[i].lpSurf == pd->lpDDSurface) {
            g_locks[i].inUse    = TRUE;
            g_locks[i].lpSurf   = pd->lpDDSurface;
            g_locks[i].readOnly = ((pd->dwFlags & DDLOCK_READONLY) != 0u);
            g_locks[i].hasRect  = (pd->bHasRect != 0);
            if (pd->bHasRect) {
                g_locks[i].rect = pd->rArea;
            }
            break;
        }
    }

    pd->ddRVal = DD_OK;
    return DDHAL_DRIVER_HANDLED;
}

static DWORD WINAPI HalUnlock(LPDDHAL_UNLOCKDATA pd) {
    BOOL readOnly = FALSE;
    BOOL hasRect = FALSE;
    RECTL rc;
    DWORD i;

    memset(&rc, 0, sizeof(rc));
    if (pd && pd->lpDDSurface) {
        for (i = 0; i < IGFX9X_MAX_LOCKS; i++) {
            if (g_locks[i].inUse && g_locks[i].lpSurf == pd->lpDDSurface) {
                readOnly = g_locks[i].readOnly;
                hasRect  = g_locks[i].hasRect;
                rc       = g_locks[i].rect;
                g_locks[i].inUse = FALSE;
                break;
            }
        }
        if (!readOnly && ensure_hda() && pd->lpDDSurface->lpGbl &&
            is_visible_surface(pd->lpDDSurface->lpGbl->fpVidMem)) {
            if (hasRect) {
                DWORD l = (rc.left < 0) ? 0u : (DWORD)rc.left;
                DWORD t = (rc.top < 0) ? 0u : (DWORD)rc.top;
                DWORD r = (rc.right > (LONG)g_hda->width) ? g_hda->width : (DWORD)rc.right;
                DWORD b = (rc.bottom > (LONG)g_hda->height) ? g_hda->height : (DWORD)rc.bottom;
                vxd_access_rect(l, t, r, b);
            } else {
                vxd_access_rect(0u, 0u, g_hda->width, g_hda->height);
            }
        }
    }
    if (pd) pd->ddRVal = DD_OK;
    return DDHAL_DRIVER_HANDLED;
}

static void write_pixel(BYTE *p, DWORD bppBytes, DWORD val) {
    switch (bppBytes) {
    case 1:
        *p = (BYTE)val;
        break;
    case 2:
        *(WORD *)p = (WORD)val;
        break;
    case 3:
        p[0] = (BYTE)(val & 0xFFu);
        p[1] = (BYTE)((val >> 8) & 0xFFu);
        p[2] = (BYTE)((val >> 16) & 0xFFu);
        break;
    case 4:
        *(DWORD *)p = val;
        break;
    default:
        break;
    }
}

static DWORD read_pixel(const BYTE *p, DWORD bppBytes) {
    switch (bppBytes) {
    case 1:  return (DWORD)(*p);
    case 2:  return (DWORD)(*(const WORD *)p);
    case 3:  return (DWORD)p[0] | ((DWORD)p[1] << 8) | ((DWORD)p[2] << 16);
    case 4:  return *(const DWORD *)p;
    default: return 0;
    }
}

static DWORD WINAPI HalBlt(LPDDHAL_BLTDATA pd) {
    LPDDRAWI_DDRAWSURFACE_LCL dstLcl = pd ? pd->lpDDDestSurface : NULL;
    LPDDRAWI_DDRAWSURFACE_LCL srcLcl = pd ? pd->lpDDSrcSurface : NULL;
    LPDDRAWI_DDRAWSURFACE_GBL dstGbl, srcGbl;
    DWORD flags, fxFlags, dstW, dstH, dstBpp = 0, dstBytes;
    LONG dstX, dstY, dstRight, dstBottom;
    BYTE *dstBase;
    BOOL flushVis = FALSE;
    DWORD visL = 0, visT = 0, visR = 0, visB = 0;

    if (!pd || !ensure_hda() || !dstLcl || !dstLcl->lpGbl || !dstLcl->lpGbl->fpVidMem) {
        if (pd) pd->ddRVal = DDERR_INVALIDPARAMS;
        return DDHAL_DRIVER_HANDLED;
    }

    flags   = pd->dwFlags;
    fxFlags = (flags & DDBLT_DDFX) ? pd->bltFX.dwDDFX : 0;

    /* Defer alpha blts or non-SRCCOPY ROPs to HEL */
    if (flags & DDBLT_ALPHA) {
        return DDHAL_DRIVER_NOTHANDLED;
    }
    if (flags & DDBLT_ROP) {
        if (pd->bltFX.dwROP != SRCCOPY)
            return DDHAL_DRIVER_NOTHANDLED;
    }

    dstGbl = dstLcl->lpGbl;
    if (dstGbl->lPitch <= 0)
        return DDHAL_DRIVER_NOTHANDLED;

    dstBytes = get_surface_bytes_per_pixel(dstLcl, &dstBpp);
    if (dstBytes == 0 || dstBytes > 4)
        return DDHAL_DRIVER_NOTHANDLED;

    dstX      = pd->rDest.left;
    dstY      = pd->rDest.top;
    dstRight  = pd->rDest.right;
    dstBottom = pd->rDest.bottom;
    if (dstX < 0 || dstY < 0 || dstRight > (LONG)dstGbl->wWidth || dstBottom > (LONG)dstGbl->wHeight) {
        pd->ddRVal = DDERR_INVALIDRECT;
        return DDHAL_DRIVER_HANDLED;
    }
    if (dstRight <= dstX || dstBottom <= dstY) {
        pd->ddRVal = DD_OK;
        return DDHAL_DRIVER_HANDLED;
    }
    dstW = (DWORD)(dstRight - dstX);
    dstH = (DWORD)(dstBottom - dstY);
    dstBase = (BYTE *)dstGbl->fpVidMem;

    if (is_visible_surface(dstGbl->fpVidMem)) {
        visL = (DWORD)dstX;
        visT = (DWORD)dstY;
        visR = (dstRight > (LONG)g_hda->width) ? g_hda->width : (DWORD)dstRight;
        visB = (dstBottom > (LONG)g_hda->height) ? g_hda->height : (DWORD)dstBottom;
        flushVis = (visR > visL && visB > visT);
    }

    /* 1. Solid color / depth fill */
    if (flags & (DDBLT_COLORFILL | DDBLT_DEPTHFILL)) {
        DWORD color, y, x;
        if (flags & (DDBLT_KEYDEST | DDBLT_KEYDESTOVERRIDE)) {
            return DDHAL_DRIVER_NOTHANDLED;
        }
        color = (flags & DDBLT_DEPTHFILL) ? pd->bltFX.dwFillDepth : pd->bltFX.dwFillColor;
        for (y = 0; y < dstH; y++) {
            BYTE *row = dstBase + ((DWORD)dstY + y) * (DWORD)dstGbl->lPitch + (DWORD)dstX * dstBytes;
            if (dstBytes == 1) {
                memset(row, (int)(color & 0xFFu), dstW);
            } else if (dstBytes == 2) {
                WORD *wrow = (WORD *)row;
                WORD c16 = (WORD)color;
                for (x = 0; x < dstW; x++) wrow[x] = c16;
            } else if (dstBytes == 4) {
                DWORD *drow = (DWORD *)row;
                for (x = 0; x < dstW; x++) drow[x] = color;
            } else {
                BYTE *p = row;
                for (x = 0; x < dstW; x++, p += 3) write_pixel(p, 3, color);
            }
        }
        goto flush_and_done;
    }

    /* 2. Source-to-dest Blt (copy, overlap-safe, stretch, mirror, color key) */
    if (!srcLcl || !srcLcl->lpGbl || !srcLcl->lpGbl->fpVidMem || srcLcl->lpGbl->lPitch <= 0)
        return DDHAL_DRIVER_NOTHANDLED;

    {
        DWORD srcW, srcH, srcBpp = 0, srcBytes;
        LONG srcX, srcY, srcRight, srcBottom;
        const BYTE *srcBase;
        BOOL hasSrcCK = FALSE, hasDstCK = FALSE;
        DWORD srcLo = 0, srcHi = 0, dstLo = 0, dstHi = 0;
        BOOL mirrorX = (fxFlags & DDBLTFX_MIRRORLEFTRIGHT) != 0;
        BOOL mirrorY = (fxFlags & DDBLTFX_MIRRORUPDOWN) != 0;

        srcGbl = srcLcl->lpGbl;
        srcBytes = get_surface_bytes_per_pixel(srcLcl, &srcBpp);
        if (srcBytes != dstBytes || srcBpp != dstBpp || !same_pixel_format(srcLcl, dstLcl))
            return DDHAL_DRIVER_NOTHANDLED;

        srcX      = pd->rSrc.left;
        srcY      = pd->rSrc.top;
        srcRight  = pd->rSrc.right;
        srcBottom = pd->rSrc.bottom;
        if (srcX < 0 || srcY < 0 || srcRight > (LONG)srcGbl->wWidth || srcBottom > (LONG)srcGbl->wHeight) {
            pd->ddRVal = DDERR_INVALIDRECT;
            return DDHAL_DRIVER_HANDLED;
        }
        if (srcRight <= srcX || srcBottom <= srcY) {
            pd->ddRVal = DD_OK;
            return DDHAL_DRIVER_HANDLED;
        }
        srcW = (DWORD)(srcRight - srcX);
        srcH = (DWORD)(srcBottom - srcY);
        srcBase = (const BYTE *)srcGbl->fpVidMem;

        if (flags & DDBLT_KEYSRCOVERRIDE) {
            hasSrcCK = TRUE;
            srcLo = pd->bltFX.ddckSrcColorkey.dwColorSpaceLowValue;
            srcHi = pd->bltFX.ddckSrcColorkey.dwColorSpaceHighValue;
        } else if (flags & DDBLT_KEYSRC) {
            hasSrcCK = TRUE;
            srcLo = srcLcl->ddckCKSrcBlt.dwColorSpaceLowValue;
            srcHi = srcLcl->ddckCKSrcBlt.dwColorSpaceHighValue;
        }

        if (flags & DDBLT_KEYDESTOVERRIDE) {
            hasDstCK = TRUE;
            dstLo = pd->bltFX.ddckDestColorkey.dwColorSpaceLowValue;
            dstHi = pd->bltFX.ddckDestColorkey.dwColorSpaceHighValue;
        } else if (flags & DDBLT_KEYDEST) {
            hasDstCK = TRUE;
            dstLo = dstLcl->ddckCKDestBlt.dwColorSpaceLowValue;
            dstHi = dstLcl->ddckCKDestBlt.dwColorSpaceHighValue;
        }

        /* Fast 1:1 non-mirrored, non-colorkey copy (overlap-safe) */
        if (srcW == dstW && srcH == dstH && !mirrorX && !mirrorY && !hasSrcCK && !hasDstCK) {
            DWORD rowBytes = dstW * dstBytes;
            DWORD y;
            if (srcBase == dstBase && dstY > srcY) {
                for (y = dstH; y > 0; y--) {
                    DWORD yy = y - 1u;
                    BYTE *drow = dstBase + ((DWORD)dstY + yy) * (DWORD)dstGbl->lPitch + (DWORD)dstX * dstBytes;
                    const BYTE *srow = srcBase + ((DWORD)srcY + yy) * (DWORD)srcGbl->lPitch + (DWORD)srcX * srcBytes;
                    memmove(drow, srow, rowBytes);
                }
            } else {
                for (y = 0; y < dstH; y++) {
                    BYTE *drow = dstBase + ((DWORD)dstY + y) * (DWORD)dstGbl->lPitch + (DWORD)dstX * dstBytes;
                    const BYTE *srow = srcBase + ((DWORD)srcY + y) * (DWORD)srcGbl->lPitch + (DWORD)srcX * srcBytes;
                    memmove(drow, srow, rowBytes);
                }
            }
            goto flush_and_done;
        }

        /* Defer clipped stretched blits to HEL (rOrigSrc/rOrigDest sub-rect scaling) */
        if (pd->IsClipped && (srcW != dstW || srcH != dstH)) {
            return DDHAL_DRIVER_NOTHANDLED;
        }

        /* Any overlapping same-surface color-key, stretch, or mirror blit defers to HEL */
        if (srcBase == dstBase && !(srcRight <= dstX || dstRight <= srcX || srcBottom <= dstY || dstBottom <= srcY)) {
            return DDHAL_DRIVER_NOTHANDLED;
        }

        /* General nearest-neighbor DDA Blt (stretch/shrink + mirror + src/dst color key) */
        {
            DWORD dy, accY = 0, sy = 0;
            for (dy = 0; dy < dstH; dy++) {
                DWORD useSy = mirrorY ? (srcH - 1u - sy) : sy;
                const BYTE *srow = srcBase + ((DWORD)srcY + useSy) * (DWORD)srcGbl->lPitch + (DWORD)srcX * srcBytes;
                BYTE *drow = dstBase + ((DWORD)dstY + dy) * (DWORD)dstGbl->lPitch + (DWORD)dstX * dstBytes;
                DWORD dx, accX = 0, sx = 0;

                for (dx = 0; dx < dstW; dx++) {
                    DWORD useSx = mirrorX ? (srcW - 1u - sx) : sx;
                    DWORD px = read_pixel(srow + useSx * srcBytes, srcBytes);
                    BOOL draw = TRUE;

                    if (hasSrcCK && px >= srcLo && px <= srcHi)
                        draw = FALSE;
                    if (draw && hasDstCK) {
                        DWORD dpx = read_pixel(drow + dx * dstBytes, dstBytes);
                        if (dpx < dstLo || dpx > dstHi)
                            draw = FALSE;
                    }
                    if (draw) {
                        write_pixel(drow + dx * dstBytes, dstBytes, px);
                    }

                    accX += srcW;
                    while (accX >= dstW) {
                        accX -= dstW;
                        sx++;
                    }
                }

                accY += srcH;
                while (accY >= dstH) {
                    accY -= dstH;
                    sy++;
                }
            }
        }
    }

flush_and_done:
    if (flushVis) {
        vxd_access_rect(visL, visT, visR, visB);
    }

    pd->ddRVal = DD_OK;
    return DDHAL_DRIVER_HANDLED;
}

static DWORD WINAPI HalFlip(LPDDHAL_FLIPDATA pd) {
    FLATPTR targPtr;
    DWORD offset, flags;

    if (!pd || !ensure_hda() || !pd->lpSurfTarg || !pd->lpSurfTarg->lpGbl) {
        if (pd) pd->ddRVal = DDERR_INVALIDPARAMS;
        return DDHAL_DRIVER_HANDLED;
    }

    targPtr = pd->lpSurfTarg->lpGbl->fpVidMem;
    if (targPtr < (FLATPTR)g_hda->vram_pm32) {
        pd->ddRVal = DDERR_INVALIDPARAMS;
        return DDHAL_DRIVER_HANDLED;
    }

    offset = (DWORD)(targPtr - (FLATPTR)g_hda->vram_pm32);
    if (g_hda->stride > g_hda->vram_size_virt || offset > (g_hda->vram_size_virt - g_hda->stride)) {
        pd->ddRVal = DDERR_INVALIDPARAMS;
        return DDHAL_DRIVER_HANDLED;
    }

    /* Wait for the previous flipped frame to finish scanning out so the app cannot
     * clear/overwrite the visible buffer while async VESA_draw is reading it. */
    if (g_hda->onflip != 0) {
        if ((pd->dwFlags & DDFLIP_DONOTWAIT) != 0u) {
            pd->ddRVal = DDERR_WASSTILLDRAWING;
            return DDHAL_DRIVER_HANDLED;
        } else {
            DWORD t0 = GetTickCount();
            while (g_hda->onflip != 0 && (GetTickCount() - t0) < 40u) {
                Sleep(0);
            }
        }
    }

    flags = (pd->dwFlags & DDFLIP_DONOTWAIT) ? FBHDA_SWAP_NOWAIT : 0u;
    pd->ddRVal = vxd_swap(offset, flags) ? DD_OK : DDERR_GENERIC;
    return DDHAL_DRIVER_HANDLED;
}

static DWORD WINAPI HalFlipToGDISurface(LPDDHAL_FLIPTOGDISURFACEDATA pd) {
    if (pd && ensure_hda() && pd->dwToGDI && g_hda->surface != g_hda->system_surface) {
        vxd_swap(g_hda->system_surface, 0);
    }
    if (pd) pd->ddRVal = DD_OK;
    return DDHAL_DRIVER_HANDLED;
}

static DWORD WINAPI HalGetBltStatus(LPDDHAL_GETBLTSTATUSDATA pd) {
    if (pd) pd->ddRVal = DD_OK;
    return DDHAL_DRIVER_HANDLED;
}

static DWORD WINAPI HalGetFlipStatus(LPDDHAL_GETFLIPSTATUSDATA pd) {
    if (!pd) return DDHAL_DRIVER_NOTHANDLED;
    if (ensure_hda() && g_hda->onflip != 0) {
        pd->ddRVal = DDERR_WASSTILLDRAWING;
    } else {
        pd->ddRVal = DD_OK;
    }
    return DDHAL_DRIVER_HANDLED;
}

static DWORD WINAPI HalWaitForVerticalBlank(LPDDHAL_WAITFORVERTICALBLANKDATA pd) {
    DWORD now, mod;
    if (!pd) return DDHAL_DRIVER_NOTHANDLED;

    now = GetTickCount();
    mod = now % 16u;

    if (pd->dwFlags & DDWAITVB_BLOCKBEGINEVENT) {
        pd->ddRVal = DDERR_UNSUPPORTED;
        return DDHAL_DRIVER_HANDLED;
    } else if (pd->dwFlags & DDWAITVB_I_TESTVB) {
        pd->bIsInVB = (mod < 2u) ? TRUE : FALSE;
    } else if (pd->dwFlags & (DDWAITVB_BLOCKBEGIN | DDWAITVB_BLOCKEND)) {
        DWORD waitMs = 16u - mod;
        if (waitMs > 0 && waitMs <= 16u) {
            Sleep(waitMs);
        }
    }

    pd->ddRVal = DD_OK;
    return DDHAL_DRIVER_HANDLED;
}

static DWORD WINAPI HalSetExclusiveMode(LPDDHAL_SETEXCLUSIVEMODEDATA pd) {
    if (!pd) return DDHAL_DRIVER_NOTHANDLED;
    g_exclusive = (pd->dwEnterExcl != 0) ? TRUE : FALSE;
    if (ensure_hda() && !g_exclusive && g_hda->surface != g_hda->system_surface) {
        vxd_swap(g_hda->system_surface, 0);
    }
    pd->ddRVal = DD_OK;
    return DDHAL_DRIVER_HANDLED;
}

static DWORD WINAPI HalSetColorKey(LPDDHAL_SETCOLORKEYDATA pd) {
    if (pd) pd->ddRVal = DD_OK;
    return DDHAL_DRIVER_HANDLED;
}

/* =========================================================================
 * Direct3D 7/8/9 Software HAL (backed by igfx_d3d_rast.c on WB WRAM)
 * ========================================================================= */

static int d3d_host_resolve_surf(void *user, uint32_t handle, IGFX_D3D_SURF_DESC *out) {
    IGFX9X_CTX *ctx = (IGFX9X_CTX *)user;
    IGFX9X_SURF_ENTRY *e;

    if (!ctx || !out || handle == 0u) return 0;

    if (handle == ctx->hRenderTarget) {
        d3d_refresh_ctx_live(ctx);
        if (ctx->rtFpVidMem == 0 || ctx->rtPitch == 0u) return 0;
        out->pvBits   = (uint8_t *)ctx->rtFpVidMem;
        out->width    = ctx->rtW;
        out->height   = ctx->rtH;
        out->pitch    = ctx->rtPitch;
        out->bpp      = ctx->rtBpp;
        out->pf       = ctx->rtPf;
        out->zBitMask = 0u;
        return 1;
    }
    if (handle == ctx->hZBuffer) {
        d3d_refresh_ctx_live(ctx);
        if (ctx->zFpVidMem == 0 || ctx->zPitch == 0u) return 0;
        out->pvBits   = (uint8_t *)ctx->zFpVidMem;
        out->width    = ctx->zW;
        out->height   = ctx->zH;
        out->pitch    = ctx->zPitch;
        out->bpp      = ctx->zBpp;
        out->pf       = ctx->zPf;
        out->zBitMask = ctx->zBitMask;
        return 1;
    }

    e = d3d_find_surf(ctx->lpDDLcl, handle);
    if (!e) e = d3d_find_surf(NULL, handle);
    if (!e) return 0;
    d3d_refresh_surf_live(e);
    if (e->fpVidMem == 0 || e->wWidth == 0u || e->wHeight == 0u || e->lPitch <= 0 || e->pf == IGFX_PF_UNKNOWN)
        return 0;

    out->pvBits   = (uint8_t *)e->fpVidMem;
    out->width    = e->wWidth;
    out->height   = e->wHeight;
    out->pitch    = (uint32_t)e->lPitch;
    out->bpp      = e->bpp;
    out->pf       = e->pf;
    out->zBitMask = e->zBitMask;
    return 1;
}

static int d3d_host_set_rt(void *user, uint32_t hRT, uint32_t hZ) {
    IGFX9X_CTX *ctx = (IGFX9X_CTX *)user;
    IGFX9X_SURF_ENTRY *rtE, *zE;
    if (!ctx) return 0;

    d3d_flush_ctx_dirty(ctx);

    if (hRT != 0u) {
        rtE = d3d_find_surf(ctx->lpDDLcl, hRT);
        if (!rtE) rtE = d3d_find_surf(NULL, hRT);
        if (rtE && rtE->lPitch > 0) {
            d3d_refresh_surf_live(rtE);
            ctx->hRenderTarget = hRT;
            ctx->lpRtLcl       = rtE->lpDDSLcl;
            ctx->rtFpVidMem    = rtE->fpVidMem;
            ctx->rtW           = rtE->wWidth;
            ctx->rtH           = rtE->wHeight;
            ctx->rtPitch       = (DWORD)rtE->lPitch;
            ctx->rtBpp         = rtE->bpp;
            ctx->rtPf          = rtE->pf;
        }
    }
    if (hZ != 0u) {
        zE = d3d_find_surf(ctx->lpDDLcl, hZ);
        if (!zE) zE = d3d_find_surf(NULL, hZ);
        if (zE && zE->lPitch > 0) {
            d3d_refresh_surf_live(zE);
            ctx->hZBuffer  = hZ;
            ctx->lpZLcl    = zE->lpDDSLcl;
            ctx->zFpVidMem = zE->fpVidMem;
            ctx->zW        = zE->wWidth;
            ctx->zH        = zE->wHeight;
            ctx->zPitch    = (DWORD)zE->lPitch;
            ctx->zBpp      = zE->bpp;
            ctx->zPf       = zE->pf;
            ctx->zBitMask  = zE->zBitMask;
        }
    } else {
        ctx->hZBuffer  = 0u;
        ctx->lpZLcl    = NULL;
        ctx->zFpVidMem = 0;
    }
    return 1;
}

static int d3d_host_tex_blt(
    void *user,
    uint32_t hDst,
    uint32_t hSrc,
    int32_t dstX,
    int32_t dstY,
    int32_t srcL,
    int32_t srcT,
    int32_t srcR,
    int32_t srcB)
{
    IGFX9X_CTX *ctx = (IGFX9X_CTX *)user;
    IGFX9X_SURF_ENTRY *dstE, *srcE;
    DWORD w, h, bppBytes, rowBytes, y;
    const BYTE *sBase;
    BYTE *dBase;

    if (!ctx) return 0;
    dstE = d3d_find_surf(ctx->lpDDLcl, hDst);
    if (!dstE) dstE = d3d_find_surf(NULL, hDst);
    srcE = d3d_find_surf(ctx->lpDDLcl, hSrc);
    if (!srcE) srcE = d3d_find_surf(NULL, hSrc);
    if (!dstE || !srcE) return 0;

    d3d_refresh_surf_live(dstE);
    d3d_refresh_surf_live(srcE);

    if (dstE->fpVidMem == 0 || srcE->fpVidMem == 0 ||
        dstE->bpp != srcE->bpp || dstE->lPitch <= 0 || srcE->lPitch <= 0) {
        return 0;
    }
    /* Per DX7 DDK D3DHAL_DP2TEXBLT: empty rSrc ({0,0,0,0}) copies the full source texture */
    if (srcL == 0 && srcT == 0 && srcR == 0 && srcB == 0) {
        srcR = (int32_t)srcE->wWidth;
        srcB = (int32_t)srcE->wHeight;
    }
    if (srcL < 0 || srcT < 0 || srcR <= srcL || srcB <= srcT || dstX < 0 || dstY < 0)
        return 0;

    w = (DWORD)(srcR - srcL);
    h = (DWORD)(srcB - srcT);
    if ((DWORD)srcR > srcE->wWidth || (DWORD)srcB > srcE->wHeight ||
        (DWORD)dstX + w > dstE->wWidth || (DWORD)dstY + h > dstE->wHeight) {
        return 0;
    }

    bppBytes = (dstE->bpp + 7u) / 8u;
    if (bppBytes == 0u) return 0;
    rowBytes = w * bppBytes;

    sBase = (const BYTE *)srcE->fpVidMem + (DWORD)srcT * (DWORD)srcE->lPitch + (DWORD)srcL * bppBytes;
    dBase = (BYTE *)dstE->fpVidMem + (DWORD)dstY * (DWORD)dstE->lPitch + (DWORD)dstX * bppBytes;
    for (y = 0; y < h; y++) {
        memcpy(dBase, sBase, rowBytes);
        sBase += (DWORD)srcE->lPitch;
        dBase += (DWORD)dstE->lPitch;
    }

    if (is_visible_surface(dstE->fpVidMem)) {
        vxd_access_rect((DWORD)dstX, (DWORD)dstY, (DWORD)dstX + w, (DWORD)dstY + h);
    }
    return 1;
}

static int32_t d3d_host_parse_unknown(void *user, void *lpCmd, void **lplpRetCmd) {
    (void)user;
    if (!g_pfnParseUnknownCommand) {
        return (int32_t)D3DERR_COMMAND_UNPARSED;
    }
    return (int32_t)g_pfnParseUnknownCommand(lpCmd, lplpRetCmd);
}

static DWORD WINAPI HalCreateSurfaceEx(LPDDHAL_CREATESURFACEEXDATA pd) {
    if (!pd || !pd->lpDDSLcl) {
        if (pd) pd->ddRVal = DDERR_INVALIDPARAMS;
        return DDHAL_DRIVER_HANDLED;
    }
    ensure_hda();
    d3d_register_surf_tree(pd->lpDDLcl, pd->lpDDSLcl, 0u);
    pd->ddRVal = DD_OK;
    return DDHAL_DRIVER_HANDLED;
}

static DWORD WINAPI HalDestroyDDLocal(LPDDHAL_DESTROYDDLOCALDATA pd) {
    DWORD i;
    if (pd && pd->pDDLcl) {
        for (i = 0; i < IGFX9X_MAX_CTXS; i++) {
            if (g_d3dCtxs[i].inUse && g_d3dCtxs[i].lpDDLcl == pd->pDDLcl) {
                memset(&g_d3dCtxs[i], 0, sizeof(g_d3dCtxs[i]));
            }
        }
        for (i = 0; i < IGFX9X_MAX_SURFS; i++) {
            if (g_d3dSurfs[i].inUse && g_d3dSurfs[i].lpDDLcl == pd->pDDLcl) {
                memset(&g_d3dSurfs[i], 0, sizeof(g_d3dSurfs[i]));
            }
        }
        pd->ddRVal = DD_OK;
    }
    return DDHAL_DRIVER_HANDLED;
}

static DWORD WINAPI HalGetDriverState(LPDDHAL_GETDRIVERSTATEDATA pd) {
    if (pd) pd->ddRVal = DDERR_UNSUPPORTED;
    return DDHAL_DRIVER_NOTHANDLED;
}

static LPDDRAWI_DDRAWSURFACE_LCL resolve_context_surf_lcl(void *ptr) {
    LPDDRAWI_DDRAWSURFACE_LCL asLcl;
    LPDDRAWI_DDRAWSURFACE_INT asInt;
    if (!ptr) return NULL;
    asLcl = (LPDDRAWI_DDRAWSURFACE_LCL)ptr;
    /* DX7+: ptr is DDRAWI_DDRAWSURFACE_LCL; lpSurfMore->dwSize is ~0x50..0xA0 */
    if (asLcl->lpSurfMore && asLcl->lpSurfMore->dwSize >= 0x20u && asLcl->lpSurfMore->dwSize <= 0x200u) {
        return asLcl;
    }
    /* DX6: ptr is DDRAWI_DDRAWSURFACE_INT (COM wrapper); lpLcl points to the LCL */
    asInt = (LPDDRAWI_DDRAWSURFACE_INT)ptr;
    if (asInt->lpLcl && asInt->lpLcl->lpGbl) {
        return asInt->lpLcl;
    }
    return asLcl;
}

static DWORD WINAPI HalD3dContextCreate(LPD3DHAL_CONTEXTCREATEDATA pcc) {
    IGFX9X_CTX *ctx = NULL;
    LPDDRAWI_DDRAWSURFACE_LCL rtLcl, zLcl;
    DWORD i, zMask = 0u, zBpp = 0u;

    if (!pcc) return DDHAL_DRIVER_NOTHANDLED;
    if (!ensure_hda()) {
        pcc->ddrval = DDERR_GENERIC;
        return DDHAL_DRIVER_HANDLED;
    }

    for (i = 0; i < IGFX9X_MAX_CTXS; i++) {
        if (!g_d3dCtxs[i].inUse) {
            ctx = &g_d3dCtxs[i];
            break;
        }
    }
    if (!ctx) {
        pcc->ddrval = DDERR_OUTOFMEMORY;
        return DDHAL_DRIVER_HANDLED;
    }

    memset(ctx, 0, sizeof(*ctx));
    ctx->inUse   = TRUE;
    ctx->lpDDLcl = pcc->lpDDLcl;

    rtLcl = resolve_context_surf_lcl((void *)pcc->lpDDSLcl);
    if (rtLcl && rtLcl->lpGbl) {
        d3d_register_surf_tree(pcc->lpDDLcl, rtLcl, 0u);
        ctx->lpRtLcl       = rtLcl;
        ctx->hRenderTarget = rtLcl->lpSurfMore ? rtLcl->lpSurfMore->dwSurfaceHandle : 0u;
        ctx->rtFpVidMem    = rtLcl->lpGbl->fpVidMem;
        ctx->rtW           = (DWORD)rtLcl->lpGbl->wWidth;
        ctx->rtH           = (DWORD)rtLcl->lpGbl->wHeight;
        ctx->rtPitch       = (rtLcl->lpGbl->lPitch > 0) ? (DWORD)rtLcl->lpGbl->lPitch : 0u;
        if ((rtLcl->dwFlags & DDRAWISURF_HASPIXELFORMAT) != 0u ||
            rtLcl->lpGbl->ddpfSurface.dwSize == sizeof(DDPIXELFORMAT)) {
            ctx->rtPf = d3d_classify_pf(&rtLcl->lpGbl->ddpfSurface, rtLcl->ddsCaps.dwCaps, NULL, &ctx->rtBpp);
        } else {
            ctx->rtPf  = IGFX_PF_UNKNOWN;
            ctx->rtBpp = 0u;
        }
        if (ctx->rtBpp == 0u || ctx->rtPf == IGFX_PF_UNKNOWN) {
            ctx->rtBpp = (g_hda->bpp == 15u) ? 16u : g_hda->bpp;
            ctx->rtPf  = (g_hda->bpp == 32u) ? IGFX_PF_X8R8G8B8 :
                         (g_hda->bpp == 16u) ? IGFX_PF_R5G6B5 : IGFX_PF_X1R5G5B5;
        }
    }

    zLcl = resolve_context_surf_lcl((void *)pcc->lpDDSZLcl);
    if (zLcl && zLcl->lpGbl) {
        d3d_register_surf_one(pcc->lpDDLcl, zLcl);
        ctx->lpZLcl    = zLcl;
        ctx->hZBuffer  = zLcl->lpSurfMore ? zLcl->lpSurfMore->dwSurfaceHandle : 0u;
        ctx->zFpVidMem = zLcl->lpGbl->fpVidMem;
        ctx->zW        = (DWORD)zLcl->lpGbl->wWidth;
        ctx->zH        = (DWORD)zLcl->lpGbl->wHeight;
        ctx->zPitch    = (zLcl->lpGbl->lPitch > 0) ? (DWORD)zLcl->lpGbl->lPitch : 0u;
        ctx->zPf       = d3d_classify_pf(&zLcl->lpGbl->ddpfSurface, zLcl->ddsCaps.dwCaps | DDSCAPS_ZBUFFER, &zMask, &zBpp);
        ctx->zBpp      = zBpp;
        ctx->zBitMask  = zMask;
    }

    igfx_d3d_state_init(&ctx->state, ctx->rtW, ctx->rtH,
                        (ctx->zFpVidMem != 0 && ctx->zPf != IGFX_PF_UNKNOWN) ? 1 : 0);

    pcc->dwhContext = (ULONG_PTR)((DWORD)(ctx - g_d3dCtxs) + 1u);
    pcc->ddrval     = D3D_OK;
    return DDHAL_DRIVER_HANDLED;
}

static DWORD WINAPI HalD3dContextDestroy(LPD3DHAL_CONTEXTDESTROYDATA pcd) {
    DWORD idx;
    if (!pcd) return DDHAL_DRIVER_NOTHANDLED;
    idx = (DWORD)pcd->dwhContext;
    if (idx >= 1u && idx <= IGFX9X_MAX_CTXS) {
        memset(&g_d3dCtxs[idx - 1u], 0, sizeof(g_d3dCtxs[idx - 1u]));
    }
    pcd->ddrval = D3D_OK;
    return DDHAL_DRIVER_HANDLED;
}

static DWORD WINAPI HalD3dContextDestroyAll(LPD3DHAL_CONTEXTDESTROYALLDATA pcda) {
    if (!pcda) return DDHAL_DRIVER_NOTHANDLED;
    memset(g_d3dCtxs, 0, sizeof(g_d3dCtxs));
    pcda->ddrval = D3D_OK;
    return DDHAL_DRIVER_HANDLED;
}

static DWORD WINAPI HalD3dSceneCapture(LPD3DHAL_SCENECAPTUREDATA psc) {
    if (!psc) return DDHAL_DRIVER_NOTHANDLED;
    if (psc->dwFlag == D3DHAL_SCENE_CAPTURE_END) {
        DWORD idx = (DWORD)psc->dwhContext;
        if (idx >= 1u && idx <= IGFX9X_MAX_CTXS && g_d3dCtxs[idx - 1u].inUse) {
            d3d_flush_ctx_dirty(&g_d3dCtxs[idx - 1u]);
        }
    }
    psc->ddrval = D3D_OK;
    return DDHAL_DRIVER_HANDLED;
}

static DWORD WINAPI HalD3dValidateTextureStageState(LPD3DHAL_VALIDATETEXTURESTAGESTATEDATA pvts) {
    if (!pvts) return DDHAL_DRIVER_NOTHANDLED;
    pvts->dwNumPasses = 1u;
    pvts->ddrval = D3D_OK;
    return DDHAL_DRIVER_HANDLED;
}

static DWORD WINAPI HalD3dDrawPrimitives2(LPD3DHAL_DRAWPRIMITIVES2DATA pdp2) {
    IGFX9X_CTX *ctx;
    DWORD idx, vtxStride = 0u, vtxBufBytes = 0u;
    uint64_t vtxBytes64 = 0u;
    const uint8_t *cmdBuf = NULL;
    const uint8_t *vtxBuf = NULL;
    IGFX_D3D_SURF_DESC rtDesc, zDesc;
    IGFX_D3D_HOST_OPS ops;
    uint32_t errOff = 0u;
    int32_t hr;

    if (!pdp2 || !pdp2->lpDDCommands || !pdp2->lpDDCommands->lpGbl)
        return DDHAL_DRIVER_NOTHANDLED;

    if (!ensure_hda()) {
        pdp2->ddrval = DDERR_GENERIC;
        return DDHAL_DRIVER_HANDLED;
    }

    idx = (DWORD)pdp2->dwhContext;
    if (idx == 0u || idx > IGFX9X_MAX_CTXS || !g_d3dCtxs[idx - 1u].inUse) {
        pdp2->ddrval = D3DERR_INVALIDCALL;
        return DDHAL_DRIVER_HANDLED;
    }
    ctx = &g_d3dCtxs[idx - 1u];

    if (pdp2->dwCommandLength == 0u) {
        pdp2->dwErrorOffset = 0u;
        pdp2->ddrval = D3D_OK;
        return DDHAL_DRIVER_HANDLED;
    }

    if (pdp2->lpDDCommands->lpGbl->fpVidMem == 0) {
        pdp2->ddrval = D3DERR_INVALIDCALL;
        return DDHAL_DRIVER_HANDLED;
    }
    cmdBuf = (const uint8_t *)pdp2->lpDDCommands->lpGbl->fpVidMem + pdp2->dwCommandOffset;

    vtxStride  = igfx_d3d_fvf_stride(pdp2->dwVertexType);
    vtxBytes64 = (uint64_t)pdp2->dwVertexLength * (uint64_t)vtxStride;
    if (vtxStride > 0u && pdp2->dwVertexLength > 0u && vtxBytes64 <= 0x10000000ULL) {
        if ((pdp2->dwFlags & D3DHALDP2_USERMEMVERTICES) != 0u) {
            if (pdp2->lpVertices != NULL) {
                vtxBuf      = (const uint8_t *)pdp2->lpVertices + pdp2->dwVertexOffset;
                vtxBufBytes = (DWORD)vtxBytes64;
            }
        } else if (pdp2->lpDDVertex && pdp2->lpDDVertex->lpGbl &&
                   pdp2->lpDDVertex->lpGbl->fpVidMem != 0) {
            vtxBuf      = (const uint8_t *)pdp2->lpDDVertex->lpGbl->fpVidMem + pdp2->dwVertexOffset;
            vtxBufBytes = (DWORD)vtxBytes64;
        }
    }

    /* Refresh live fpVidMem/pitch from DDRAWI_DDRAWSURFACE_LCL (handles Flip swaps!) */
    d3d_refresh_ctx_live(ctx);

    memset(&rtDesc, 0, sizeof(rtDesc));
    if (ctx->rtFpVidMem != 0 && ctx->rtW > 0u && ctx->rtH > 0u && ctx->rtPitch > 0u) {
        rtDesc.pvBits = (uint8_t *)ctx->rtFpVidMem;
        rtDesc.width  = ctx->rtW;
        rtDesc.height = ctx->rtH;
        rtDesc.pitch  = ctx->rtPitch;
        rtDesc.bpp    = ctx->rtBpp;
        rtDesc.pf     = ctx->rtPf;
    }

    memset(&zDesc, 0, sizeof(zDesc));
    if (ctx->zFpVidMem != 0 && ctx->zW > 0u && ctx->zH > 0u && ctx->zPitch > 0u &&
        ctx->zPf != IGFX_PF_UNKNOWN) {
        zDesc.pvBits   = (uint8_t *)ctx->zFpVidMem;
        zDesc.width    = ctx->zW;
        zDesc.height   = ctx->zH;
        zDesc.pitch    = ctx->zPitch;
        zDesc.bpp      = ctx->zBpp;
        zDesc.pf       = ctx->zPf;
        zDesc.zBitMask = ctx->zBitMask;
    }

    ops.resolve_surface   = d3d_host_resolve_surf;
    ops.set_render_target = d3d_host_set_rt;
    ops.tex_blt           = d3d_host_tex_blt;
    ops.parse_unknown     = d3d_host_parse_unknown;

    hr = igfx_d3d_exec_dp2(&ctx->state,
                           rtDesc.pvBits ? &rtDesc : NULL,
                           zDesc.pvBits ? &zDesc : NULL,
                           pdp2->dwVertexType,
                           cmdBuf, pdp2->dwCommandLength,
                           vtxBuf, vtxBufBytes,
                           (uint32_t *)pdp2->lpdwRStates,
                           &ops, ctx,
                           &errOff);

    d3d_flush_ctx_dirty(ctx);

    pdp2->dwErrorOffset = errOff;
    pdp2->ddrval        = (HRESULT)hr;
    return DDHAL_DRIVER_HANDLED;
}

static void fill_tex_fmt(DDSURFACEDESC *d, DWORD flags, DWORD bpp, DWORD r, DWORD g, DWORD b, DWORD a) {
    memset(d, 0, sizeof(*d));
    d->dwSize  = sizeof(DDSURFACEDESC);
    d->dwFlags = DDSD_PIXELFORMAT;
    d->ddpfPixelFormat.dwSize            = sizeof(DDPIXELFORMAT);
    d->ddpfPixelFormat.dwFlags           = flags;
    d->ddpfPixelFormat.dwRGBBitCount     = bpp;
    d->ddpfPixelFormat.dwRBitMask        = r;
    d->ddpfPixelFormat.dwGBitMask        = g;
    d->ddpfPixelFormat.dwBBitMask        = b;
    d->ddpfPixelFormat.dwRGBAlphaBitMask = a;
}

static void d3d_init_globals(void) {
    D3DPRIMCAPS *pc;
    if (g_D3DGlobalsInit)
        return;

    fill_tex_fmt(&g_D3DTexFormats[0], DDPF_RGB,                    32u, 0x00FF0000u, 0x0000FF00u, 0x000000FFu, 0x00000000u);
    fill_tex_fmt(&g_D3DTexFormats[1], DDPF_RGB | DDPF_ALPHAPIXELS, 32u, 0x00FF0000u, 0x0000FF00u, 0x000000FFu, 0xFF000000u);
    fill_tex_fmt(&g_D3DTexFormats[2], DDPF_RGB,                    16u, 0x0000F800u, 0x000007E0u, 0x0000001Fu, 0x00000000u);
    fill_tex_fmt(&g_D3DTexFormats[3], DDPF_RGB,                    16u, 0x00007C00u, 0x000003E0u, 0x0000001Fu, 0x00000000u);
    fill_tex_fmt(&g_D3DTexFormats[4], DDPF_RGB | DDPF_ALPHAPIXELS, 16u, 0x00007C00u, 0x000003E0u, 0x0000001Fu, 0x00008000u);
    fill_tex_fmt(&g_D3DTexFormats[5], DDPF_RGB | DDPF_ALPHAPIXELS, 16u, 0x00000F00u, 0x000000F0u, 0x0000000Fu, 0x0000F000u);

    memset(&g_D3DGlobalData, 0, sizeof(g_D3DGlobalData));
    g_D3DGlobalData.dwSize = sizeof(D3DHAL_GLOBALDRIVERDATA);
    g_D3DGlobalData.hwCaps.dwSize = sizeof(D3DDEVICEDESC_V1);
    g_D3DGlobalData.hwCaps.dwFlags = D3DDD_COLORMODEL | D3DDD_DEVCAPS | D3DDD_TRANSFORMCAPS |
                                     D3DDD_BCLIPPING | D3DDD_LIGHTINGCAPS | D3DDD_LINECAPS |
                                     D3DDD_TRICAPS | D3DDD_DEVICERENDERBITDEPTH |
                                     D3DDD_DEVICEZBUFFERBITDEPTH | D3DDD_MAXBUFFERSIZE |
                                     D3DDD_MAXVERTEXCOUNT;
    g_D3DGlobalData.hwCaps.dcmColorModel = D3DCOLOR_RGB;
    g_D3DGlobalData.hwCaps.dwDevCaps = D3DDEVCAPS_FLOATTLVERTEX |
                                       D3DDEVCAPS_EXECUTESYSTEMMEMORY |
                                       D3DDEVCAPS_TLVERTEXSYSTEMMEMORY |
                                       D3DDEVCAPS_TEXTURESYSTEMMEMORY |
                                       D3DDEVCAPS_TEXTUREVIDEOMEMORY |
                                       D3DDEVCAPS_DRAWPRIMTLVERTEX |
                                       D3DDEVCAPS_CANRENDERAFTERFLIP |
                                       D3DDEVCAPS_DRAWPRIMITIVES2 |
                                       D3DDEVCAPS_DRAWPRIMITIVES2EX;
    g_D3DGlobalData.hwCaps.dtcTransformCaps.dwSize = sizeof(D3DTRANSFORMCAPS);
    g_D3DGlobalData.hwCaps.dlcLightingCaps.dwSize  = sizeof(D3DLIGHTINGCAPS);
    g_D3DGlobalData.hwCaps.bClipping = TRUE;

    pc = &g_D3DGlobalData.hwCaps.dpcTriCaps;
    pc->dwSize = sizeof(D3DPRIMCAPS);
    pc->dwMiscCaps = D3DPMISCCAPS_CULLNONE | D3DPMISCCAPS_CULLCW | D3DPMISCCAPS_CULLCCW;
    pc->dwRasterCaps = D3DPRASTERCAPS_ZTEST | D3DPRASTERCAPS_SUBPIXEL;
    pc->dwZCmpCaps = D3DPCMPCAPS_ALL;
    pc->dwSrcBlendCaps = D3DPBLENDCAPS_ALL;
    pc->dwDestBlendCaps = D3DPBLENDCAPS_ALL;
    pc->dwAlphaCmpCaps = D3DPCMPCAPS_ALL;
    pc->dwShadeCaps = D3DPSHADECAPS_COLORFLATRGB | D3DPSHADECAPS_COLORGOURAUDRGB |
                      D3DPSHADECAPS_SPECULARFLATRGB | D3DPSHADECAPS_SPECULARGOURAUDRGB |
                      D3DPSHADECAPS_ALPHAFLATBLEND | D3DPSHADECAPS_ALPHAGOURAUDBLEND;
    pc->dwTextureCaps = D3DPTEXTURECAPS_PERSPECTIVE | D3DPTEXTURECAPS_ALPHA |
                        D3DPTEXTURECAPS_TRANSPARENCY | D3DPTEXTURECAPS_BORDER;
    pc->dwTextureFilterCaps = D3DPTFILTERCAPS_NEAREST | D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MAGFPOINT;
    pc->dwTextureBlendCaps = D3DPTBLENDCAPS_DECAL | D3DPTBLENDCAPS_MODULATE |
                             D3DPTBLENDCAPS_MODULATEALPHA | D3DPTBLENDCAPS_COPY;
    pc->dwTextureAddressCaps = D3DPTADDRESSCAPS_WRAP | D3DPTADDRESSCAPS_MIRROR |
                               D3DPTADDRESSCAPS_CLAMP | D3DPTADDRESSCAPS_BORDER |
                               D3DPTADDRESSCAPS_INDEPENDENTUV;
    g_D3DGlobalData.hwCaps.dpcLineCaps = *pc;

    g_D3DGlobalData.hwCaps.dwDeviceRenderBitDepth  = DDBD_16 | DDBD_32;
    g_D3DGlobalData.hwCaps.dwDeviceZBufferBitDepth = DDBD_16 | DDBD_24 | DDBD_32;
    g_D3DGlobalData.hwCaps.dwMaxBufferSize         = 0u;
    g_D3DGlobalData.hwCaps.dwMaxVertexCount        = 65535u;
    g_D3DGlobalData.dwNumVertices                  = 65535u;
    g_D3DGlobalData.dwNumClipVertices              = 0u;
    g_D3DGlobalData.dwNumTextureFormats            = 6u;
    g_D3DGlobalData.lpTextureFormats               = g_D3DTexFormats;

    memset(&g_D3DCallbacks, 0, sizeof(g_D3DCallbacks));
    g_D3DCallbacks.dwSize            = sizeof(D3DHAL_CALLBACKS);
    g_D3DCallbacks.ContextCreate     = HalD3dContextCreate;
    g_D3DCallbacks.ContextDestroy    = HalD3dContextDestroy;
    g_D3DCallbacks.ContextDestroyAll = HalD3dContextDestroyAll;
    g_D3DCallbacks.SceneCapture      = HalD3dSceneCapture;

    memset(&g_D3DCallbacks3, 0, sizeof(g_D3DCallbacks3));
    g_D3DCallbacks3.dwSize                    = sizeof(D3DHAL_CALLBACKS3);
    g_D3DCallbacks3.dwFlags                   = D3DHAL3_VALIDATETEXTURESTAGESTATE | D3DHAL3_DRAWPRIMITIVES2;
    g_D3DCallbacks3.ValidateTextureStageState = HalD3dValidateTextureStageState;
    g_D3DCallbacks3.DrawPrimitives2           = HalD3dDrawPrimitives2;

    memset(&g_D3DExtCaps, 0, sizeof(g_D3DExtCaps));
    g_D3DExtCaps.dwSize                  = sizeof(D3DHAL_D3DEXTENDEDCAPS);
    g_D3DExtCaps.dwMinTextureWidth       = 1u;
    g_D3DExtCaps.dwMaxTextureWidth       = 2048u;
    g_D3DExtCaps.dwMinTextureHeight      = 1u;
    g_D3DExtCaps.dwMaxTextureHeight      = 2048u;
    g_D3DExtCaps.dwMaxTextureRepeat      = 256u;
    g_D3DExtCaps.dwMaxTextureAspectRatio = 0u;
    g_D3DExtCaps.dwMaxAnisotropy         = 1u;
    g_D3DExtCaps.dwFVFCaps               = 1u;
    g_D3DExtCaps.dwTextureOpCaps         = D3DTEXOPCAPS_DISABLE |
                                           D3DTEXOPCAPS_SELECTARG1 |
                                           D3DTEXOPCAPS_SELECTARG2 |
                                           D3DTEXOPCAPS_MODULATE |
                                           D3DTEXOPCAPS_MODULATE2X |
                                           D3DTEXOPCAPS_MODULATE4X |
                                           D3DTEXOPCAPS_ADD |
                                           D3DTEXOPCAPS_ADDSIGNED |
                                           D3DTEXOPCAPS_SUBTRACT |
                                           D3DTEXOPCAPS_BLENDDIFFUSEALPHA |
                                           D3DTEXOPCAPS_BLENDTEXTUREALPHA |
                                           D3DTEXOPCAPS_BLENDFACTORALPHA;
    g_D3DExtCaps.wMaxTextureBlendStages    = 1u;
    g_D3DExtCaps.wMaxSimultaneousTextures  = 1u;
    g_D3DExtCaps.dwMaxActiveLights         = 0u;
    g_D3DExtCaps.dvMaxVertexW              = 16384.0f;

    memset(&g_Misc2Callbacks, 0, sizeof(g_Misc2Callbacks));
    g_Misc2Callbacks.dwSize          = sizeof(DDHAL_DDMISCELLANEOUS2CALLBACKS);
    g_Misc2Callbacks.dwFlags         = DDHAL_MISC2CB32_CREATESURFACEEX |
                                       DDHAL_MISC2CB32_GETDRIVERSTATE |
                                       DDHAL_MISC2CB32_DESTROYDDLOCAL;
    g_Misc2Callbacks.CreateSurfaceEx = HalCreateSurfaceEx;
    g_Misc2Callbacks.GetDriverState  = HalGetDriverState;
    g_Misc2Callbacks.DestroyDDLocal  = HalDestroyDDLocal;

    g_D3DGlobalsInit = TRUE;
}

static DWORD WINAPI HalGetDriverInfo(LPDDHAL_GETDRIVERINFODATA pd) {
    if (!pd) return DDHAL_DRIVER_NOTHANDLED;
    d3d_init_globals();

    if (guid_eq(&pd->guidInfo, &g_GuidD3DCallbacks3)) {
        DWORD copyLen;
        if (!pd->lpvData || pd->dwExpectedSize < sizeof(DWORD))
            return DDHAL_DRIVER_NOTHANDLED;
        copyLen = (pd->dwExpectedSize < sizeof(g_D3DCallbacks3))
                  ? pd->dwExpectedSize : (DWORD)sizeof(g_D3DCallbacks3);
        memcpy(pd->lpvData, &g_D3DCallbacks3, copyLen);
        pd->dwActualSize = copyLen;
        pd->ddRVal = DD_OK;
        return DDHAL_DRIVER_HANDLED;
    }

    if (guid_eq(&pd->guidInfo, &g_GuidD3DParseUnknownCommandCallback)) {
        g_pfnParseUnknownCommand = (PFN_D3DPARSEUNKNOWNCOMMAND)pd->lpvData;
        pd->dwActualSize = 0u;
        pd->ddRVal = DD_OK;
        return DDHAL_DRIVER_HANDLED;
    }

    if (guid_eq(&pd->guidInfo, &g_GuidMisc2Callbacks)) {
        DWORD copyLen;
        if (!pd->lpvData || pd->dwExpectedSize < sizeof(DWORD))
            return DDHAL_DRIVER_NOTHANDLED;
        copyLen = (pd->dwExpectedSize < sizeof(g_Misc2Callbacks))
                  ? pd->dwExpectedSize : (DWORD)sizeof(g_Misc2Callbacks);
        memcpy(pd->lpvData, &g_Misc2Callbacks, copyLen);
        pd->dwActualSize = copyLen;
        pd->ddRVal = DD_OK;
        return DDHAL_DRIVER_HANDLED;
    }

    if (guid_eq(&pd->guidInfo, &g_GuidD3DExtendedCaps)) {
        DWORD copyLen;
        if (!pd->lpvData || pd->dwExpectedSize < sizeof(DWORD))
            return DDHAL_DRIVER_NOTHANDLED;
        copyLen = (pd->dwExpectedSize < sizeof(g_D3DExtCaps))
                  ? pd->dwExpectedSize : (DWORD)sizeof(g_D3DExtCaps);
        memcpy(pd->lpvData, &g_D3DExtCaps, copyLen);
        *(DWORD *)pd->lpvData = copyLen;
        pd->dwActualSize = copyLen;
        pd->ddRVal = DD_OK;
        return DDHAL_DRIVER_HANDLED;
    }

    if (guid_eq(&pd->guidInfo, &g_GuidZPixelFormats)) {
        struct {
            DWORD         dwNumFormats;
            DDPIXELFORMAT fmts[2];
        } zpf;
        DWORD copyLen;
        if (!pd->lpvData || pd->dwExpectedSize < sizeof(DWORD))
            return DDHAL_DRIVER_NOTHANDLED;
        memset(&zpf, 0, sizeof(zpf));
        zpf.dwNumFormats = 2u;
        zpf.fmts[0].dwSize            = sizeof(DDPIXELFORMAT);
        zpf.fmts[0].dwFlags           = DDPF_ZBUFFER;
        zpf.fmts[0].dwZBufferBitDepth = 16u;
        zpf.fmts[0].dwGBitMask        = 0x0000FFFFu;
        zpf.fmts[1].dwSize            = sizeof(DDPIXELFORMAT);
        zpf.fmts[1].dwFlags           = DDPF_ZBUFFER;
        zpf.fmts[1].dwZBufferBitDepth = 32u;
        zpf.fmts[1].dwGBitMask        = 0x00FFFFFFu;

        copyLen = (pd->dwExpectedSize < sizeof(zpf)) ? pd->dwExpectedSize : (DWORD)sizeof(zpf);
        memcpy(pd->lpvData, &zpf, copyLen);
        pd->dwActualSize = (DWORD)sizeof(zpf);
        pd->ddRVal = DD_OK;
        return DDHAL_DRIVER_HANDLED;
    }

    pd->ddRVal = DDERR_CURRENTLYNOTAVAIL;
    return DDHAL_DRIVER_NOTHANDLED;
}

/* =========================================================================
 * DLL Entrypoints (Called by ddraw.dll via DD32BITDRIVERDATA.szEntryPoint)
 * ========================================================================= */

BOOL WINAPI DriverInit(DWORD dwContext) {
    VMDAHAL_t *hal = (VMDAHAL_t *)dwContext;
    FBHDA_t *hda;

    if (!hal || hal->dwSize != sizeof(VMDAHAL_t) || hal->pFBHDA32 == 0)
        return FALSE;

    d3d_init_globals();

    hda = (FBHDA_t *)hal->pFBHDA32;
    g_hal = hal;
    g_hda = hda;

    hal->hInstance     = (DWORD)g_hInst;
    hal->FBHDA_version = hda->version;

    populate_modes(hal, hda);

    hal->cb32.DestroyDriver        = NULL; /* Let 16-bit HALDestroyDriver clear lpDDHAL_SetInfo */
    hal->cb32.CanCreateSurface     = HalCanCreateSurface;
    hal->cb32.CreateSurface        = HalCreateSurface;
    hal->cb32.DestroySurface       = HalDestroySurface;
    hal->cb32.Flip                 = HalFlip;
    hal->cb32.Lock                 = HalLock;
    hal->cb32.Unlock               = HalUnlock;
    hal->cb32.Blt                  = HalBlt;
    hal->cb32.SetColorKey          = HalSetColorKey;
    hal->cb32.GetBltStatus         = HalGetBltStatus;
    hal->cb32.GetFlipStatus        = HalGetFlipStatus;
    hal->cb32.GetDriverInfo        = HalGetDriverInfo;
    hal->cb32.WaitForVerticalBlank = HalWaitForVerticalBlank;
    hal->cb32.SetExclusiveMode     = HalSetExclusiveMode;
    hal->cb32.FlipToGDISurface     = HalFlipToGDISurface;
    hal->cb32.SetMode              = NULL; /* Display mode switches use igfx98.drv!ReEnable */
    /* Match igfx2kd.c: omit DDHALINFO_GETDRIVERINFO2 so DX8/DX9 synthesizes D3D8/D3D9 caps
     * cleanly from the DX7 D3D HAL (D3DHAL_GLOBALDRIVERDATA + Callbacks3 + ExtCaps). */
    hal->cb32.flags                = DDHALINFO_ISPRIMARYDISPLAY | DDHALINFO_MODEXILLEGAL;

    /* Store D3DHAL_GLOBALDRIVERDATA, D3DHAL_CALLBACKS, and texture formats inside
     * VMDAHAL_t (0x80xxxxxx global shared arena) so DDHAL32_SetInfo in any process
     * can read/modify lpD3DGlobalDriverData before vmhal9x.dll is mapped there. */
    memcpy(&hal->d3d_tex_formats[0], &g_D3DTexFormats[0], sizeof(g_D3DTexFormats));
    memcpy(&hal->d3d_global_data, &g_D3DGlobalData, sizeof(g_D3DGlobalData));
    hal->d3d_global_data.lpTextureFormats = &hal->d3d_tex_formats[0];
    memcpy(&hal->d3d_callbacks, &g_D3DCallbacks, sizeof(g_D3DCallbacks));

    hal->d3dhal_global    = (DWORD)&hal->d3d_global_data;
    hal->d3dhal_callbacks = (DWORD)&hal->d3d_callbacks;
    hal->d3dhal_flags.ddscaps = DDSCAPS_3DDEVICE | DDSCAPS_ZBUFFER | DDSCAPS_TEXTURE |
                                DDSCAPS_MIPMAP | DDSCAPS_LOCALVIDMEM | DDSCAPS_VIDEOMEMORY;
    hal->d3dhal_flags.zcaps   = DDBD_16 | DDBD_24 | DDBD_32;
    hal->d3dhal_flags.caps2   = DDCAPS2_CANRENDERWINDOWED | DDCAPS2_WIDESURFACES | DDCAPS2_NOPAGELOCKREQUIRED;
    hal->d3dhal_flags.alpha_const   = 0u;
    hal->d3dhal_flags.alpha_pixel   = 0u;
    hal->d3dhal_flags.alpha_surface = 0u;

    /* DX7/8/9 uses DrawPrimitives2 rather than legacy DX1-DX3 ExecuteBuffers */
    memset(&hal->d3dhal_exebuffcallbacks, 0, sizeof(hal->d3dhal_exebuffcallbacks));

    return TRUE;
}

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
    (void)lpvReserved;
    if (fdwReason == DLL_PROCESS_ATTACH) {
        g_hInst = hinstDLL;
        DisableThreadLibraryCalls(hinstDLL);
        /* Initialize static D3D tables in EVERY process (not just ddhelp.exe's DriverInit) */
        d3d_init_globals();
    } else if (fdwReason == DLL_PROCESS_DETACH) {
        vxd_close();
    }
    return TRUE;
}
