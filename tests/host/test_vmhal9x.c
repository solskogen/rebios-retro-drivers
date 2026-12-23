/*
 * test_vmhal9x.c - Host ASan+UBSan state-machine & ABI test for Win98 vmhal9x.c
 *
 * Tests the REAL drivers/display_igfx/vmhal9x.c + igfx_d3d_rast.c on Linux (-m32)
 * with a minimal in-memory FBHDA_t + WRAM mock for the 6 kernel32 calls.
 *
 * Directly guards against real-hardware Win98 display regressions:
 *   1. DriverInit / VMDAHAL_t shared-arena ABI & GetDriverInfo GUID clamping
 *   2. DX7 Flip + d3d_refresh_ctx_live (the white-blink / missing-polygon bug)
 *   3. DX8/DX9 SETRENDERTARGET handle switching + DestroyDDLocal UAF safety
 *   4. 2D HalBlt (color fill, copy, src colorkey, depth fill) & visible flush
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

/* Avoid mixing glibc <stdio.h> with MinGW <windows.h> */
extern int puts(const char *s);
extern void abort(void);
extern void *memcpy(void *dst, const void *src, size_t n);
extern void *memset(void *dst, int c, size_t n);

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        puts("FAIL: " msg); \
        abort(); \
    } \
} while (0)

#ifndef DDHALINFO_ISPRIMARYDISPLAY
#define DDHALINFO_ISPRIMARYDISPLAY 0x00000001L
#endif
#ifndef DDHALINFO_MODEXILLEGAL
#define DDHALINFO_MODEXILLEGAL 0x00000002L
#endif
#ifndef DDHALINFO_GETDRIVERINFO2
#define DDHALINFO_GETDRIVERINFO2 0x00000008L
#endif
#ifndef DDBLT_DEPTHFILL
#define DDBLT_DEPTHFILL 0x02000000L
#endif
#ifndef DDBLT_KEYSRCOVERRIDE
#define DDBLT_KEYSRCOVERRIDE 0x00010000L
#endif
#ifndef D3DERR_INVALIDCALL
#define D3DERR_INVALIDCALL ((HRESULT)0x8876086CL)
#endif

/* Match MinGW forward-declared structs and shared 16/32-bit VMDAHAL_t layout from vmhal9x.c */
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
    WORD                      invalid;
    WORD                      pad_d3d;
    D3DHAL_GLOBALDRIVERDATA   d3d_global_data;
    D3DHAL_CALLBACKS          d3d_callbacks;
    DDSURFACEDESC             d3d_tex_formats[6];
} VMDAHAL_t;
#pragma pack(pop)

_Static_assert(sizeof(VMDAHAL_t) == 0x4EEC, "VMDAHAL_t ABI mismatch");
_Static_assert(sizeof(struct _DDHAL_CREATESURFACEEXDATA) == 0x10, "CREATESURFACEEXDATA ABI mismatch");
_Static_assert(sizeof(struct _DDHAL_DESTROYDDLOCALDATA) == 0x0C, "DESTROYDDLOCALDATA ABI mismatch");

/* ---- Mock FBHDA_t + kernel32 VxD I/O layer ------------------------------ */

#define TEST_W       64u
#define TEST_H       64u
#define TEST_BPP     32u
#define TEST_STRIDE  (TEST_W * 4u)
#define TEST_SURF_SZ (TEST_STRIDE * TEST_H)
#define TEST_VRAM_SZ (TEST_SURF_SZ * 8u)

static uint8_t   g_mockVram[TEST_VRAM_SZ];
static FBHDA_t   g_mockHda;
static VMDAHAL_t g_mockHal;
static DWORD     g_mockTicks = 100u;
static DWORD     g_mockSwapCalls = 0u;
static DWORD     g_mockLastSwapOff = 0xFFFFFFFFu;
static DWORD     g_mockFlushCalls = 0u;
static DWORD     g_mockClearOnFlipAfter = 0u;

BOOL WINAPI DriverInit(DWORD dwContext);
BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved);

HANDLE WINAPI mock_CreateFileA(LPCSTR lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode,
                               LPSECURITY_ATTRIBUTES lpSA, DWORD dwCreationDisp,
                               DWORD dwFlags, HANDLE hTemplate) {
    (void)lpFileName; (void)dwDesiredAccess; (void)dwShareMode;
    (void)lpSA; (void)dwCreationDisp; (void)dwFlags; (void)hTemplate;
    return (HANDLE)(uintptr_t)0x1234u;
}

BOOL WINAPI mock_CloseHandle(HANDLE hObj) {
    (void)hObj;
    return TRUE;
}

DWORD WINAPI mock_GetCurrentProcessId(void) {
    return 42u;
}

DWORD WINAPI mock_GetTickCount(void) {
    return g_mockTicks;
}

VOID WINAPI mock_Sleep(DWORD dwMs) {
    g_mockTicks += (dwMs == 0u) ? 1u : dwMs;
    if (g_mockClearOnFlipAfter > 0u) {
        g_mockClearOnFlipAfter--;
        if (g_mockClearOnFlipAfter == 0u) {
            g_mockHda.onflip = 0u;
        }
    }
}

BOOL WINAPI mock_DisableThreadLibraryCalls(HMODULE hLibModule) {
    (void)hLibModule;
    return TRUE;
}

BOOL WINAPI mock_DeviceIoControl(HANDLE hDevice, DWORD dwCode, LPVOID lpIn, DWORD nIn,
                                 LPVOID lpOut, DWORD nOut, LPDWORD lpBytesRet, LPOVERLAPPED lpOv) {
    (void)hDevice; (void)lpOv;
    if (lpBytesRet) *lpBytesRet = 0u;

    if (dwCode == OP_FBHDA_SETUP) {
        if (lpOut && nOut >= sizeof(DWORD)) {
            *(DWORD *)lpOut = (DWORD)(uintptr_t)&g_mockHda;
            if (lpBytesRet) *lpBytesRet = sizeof(DWORD);
            return TRUE;
        }
        return FALSE;
    }
    if (dwCode == OP_FBHDA_ACCESS_RECT) {
        g_mockFlushCalls++;
        return TRUE;
    }
    if (dwCode == OP_FBHDA_SWAP) {
        if (lpIn && nIn >= 8u && lpOut && nOut >= 4u) {
            DWORD off = ((const DWORD *)lpIn)[0];
            g_mockSwapCalls++;
            g_mockLastSwapOff = off;
            g_mockHda.surface = off;
            *(DWORD *)lpOut = 1u;
            if (lpBytesRet) *lpBytesRet = 4u;
            return TRUE;
        }
        return FALSE;
    }
    if (dwCode == OP_FBHDA_MODE_QUERY) {
        if (lpIn && nIn >= 4u && lpOut && nOut >= sizeof(FBHDA_mode_t)) {
            DWORD idx = *(const DWORD *)lpIn;
            if (idx == 0u) {
                FBHDA_mode_t *m = (FBHDA_mode_t *)lpOut;
                memset(m, 0, sizeof(*m));
                m->cb = sizeof(*m);
                m->width = TEST_W;
                m->height = TEST_H;
                m->bpp = TEST_BPP;
                if (lpBytesRet) *lpBytesRet = sizeof(*m);
                return TRUE;
            }
        }
        return FALSE;
    }
    return FALSE;
}

/* ---- Helpers ------------------------------------------------------------ */

typedef struct {
    float sx, sy, sz, rhw;
    uint32_t diffuse;
    float u, v;
} Tlvtx;

static const DWORD FVF_TLV = 0x004u | 0x040u | 0x100u;

static uint32_t fbits(float f) {
    uint32_t u = 0;
    memcpy(&u, &f, 4);
    return u;
}

static void emit_cmd(uint8_t *buf, uint32_t *pos, uint8_t op, uint16_t cnt) {
    buf[(*pos)++] = op;
    buf[(*pos)++] = 0;
    buf[(*pos)++] = (uint8_t)(cnt & 0xFFu);
    buf[(*pos)++] = (uint8_t)(cnt >> 8);
}

static void emit_u16(uint8_t *buf, uint32_t *pos, uint16_t v) {
    buf[(*pos)++] = (uint8_t)(v & 0xFFu);
    buf[(*pos)++] = (uint8_t)(v >> 8);
}

static void emit_u32(uint8_t *buf, uint32_t *pos, uint32_t v) {
    buf[(*pos)++] = (uint8_t)(v & 0xFFu);
    buf[(*pos)++] = (uint8_t)((v >> 8) & 0xFFu);
    buf[(*pos)++] = (uint8_t)((v >> 16) & 0xFFu);
    buf[(*pos)++] = (uint8_t)((v >> 24) & 0xFFu);
}

typedef struct {
    DDRAWI_DDRAWSURFACE_LCL  lcl;
    DDRAWI_DDRAWSURFACE_GBL  gbl;
    DDRAWI_DDRAWSURFACE_MORE more;
} MockSurf;

static void init_mock_surf(MockSurf *s, DWORD handle, uint8_t *mem,
                           DWORD w, DWORD h, DWORD pitch, DWORD bpp, DWORD caps,
                           BOOL isZ) {
    memset(s, 0, sizeof(*s));
    s->lcl.lpGbl = &s->gbl;
    s->lcl.lpSurfMore = &s->more;
    s->lcl.ddsCaps.dwCaps = caps;
    s->lcl.dwFlags = DDRAWISURF_HASPIXELFORMAT;
    s->more.dwSize = sizeof(DDRAWI_DDRAWSURFACE_MORE);
    s->more.dwSurfaceHandle = handle;
    s->gbl.fpVidMem = (FLATPTR)(uintptr_t)mem;
    s->gbl.wWidth = (WORD)w;
    s->gbl.wHeight = (WORD)h;
    s->gbl.lPitch = (LONG)pitch;
    s->gbl.ddpfSurface.dwSize = sizeof(DDPIXELFORMAT);
    if (isZ) {
        s->gbl.ddpfSurface.dwFlags = DDPF_ZBUFFER;
        s->gbl.ddpfSurface.dwZBufferBitDepth = bpp;
        s->gbl.ddpfSurface.dwGBitMask = (bpp == 16u) ? 0x0000FFFFu : 0x00FFFFFFu;
    } else {
        s->gbl.ddpfSurface.dwFlags = DDPF_RGB;
        s->gbl.ddpfSurface.dwRGBBitCount = bpp;
        s->gbl.ddpfSurface.dwRBitMask = 0x00FF0000u;
        s->gbl.ddpfSurface.dwGBitMask = 0x0000FF00u;
        s->gbl.ddpfSurface.dwBBitMask = 0x000000FFu;
    }
}

static void setup_hal_env(void) {
    memset(g_mockVram, 0, sizeof(g_mockVram));
    memset(&g_mockHda, 0, sizeof(g_mockHda));
    memset(&g_mockHal, 0, sizeof(g_mockHal));
    g_mockSwapCalls = 0u;
    g_mockLastSwapOff = 0xFFFFFFFFu;
    g_mockFlushCalls = 0u;
    g_mockClearOnFlipAfter = 0u;

    g_mockHda.cb = sizeof(FBHDA_t);
    g_mockHda.version = 2026u;
    g_mockHda.vram_pm32 = g_mockVram;
    g_mockHda.vram_size = TEST_VRAM_SZ;
    g_mockHda.vram_size_virt = TEST_VRAM_SZ;
    g_mockHda.width = TEST_W;
    g_mockHda.height = TEST_H;
    g_mockHda.bpp = TEST_BPP;
    g_mockHda.stride = TEST_STRIDE;
    g_mockHda.surface = 0u;
    g_mockHda.system_surface = 0u;

    g_mockHal.dwSize = sizeof(VMDAHAL_t);
    g_mockHal.pFBHDA32 = (DWORD)(uintptr_t)&g_mockHda;
}

/* ---- Tests -------------------------------------------------------------- */

static void test_driver_init_and_abi(void) {
    static const GUID kGuidD3DCallbacks3 = {
        0xDDF41230, 0xEC0A, 0x11D0, { 0xA9, 0xB6, 0x00, 0xAA, 0x00, 0xC0, 0x99, 0x3E }
    };
    static const GUID kGuidMisc2 = {
        0x406B2F00, 0x3E5A, 0x11D1, { 0xB6, 0x40, 0x00, 0xAA, 0x00, 0xA1, 0xF9, 0x6A }
    };
    static const GUID kGuidExtCaps = {
        0x7DE41F80, 0x9D93, 0x11D0, { 0x89, 0xAB, 0x00, 0xA0, 0xC9, 0x05, 0x41, 0x29 }
    };
    static const GUID kGuidZPF = {
        0x93869880, 0x36CF, 0x11D1, { 0x9B, 0x1B, 0x00, 0xAA, 0x00, 0xBB, 0xB8, 0xAE }
    };
    DDHAL_GETDRIVERINFODATA gdi;
    D3DHAL_CALLBACKS3 cb3;
    DDHAL_DDMISCELLANEOUS2CALLBACKS m2;
    D3DHAL_D3DEXTENDEDCAPS ext;
    uint8_t smallBuf[16];

    setup_hal_env();
    CHECK(DllMain((HINSTANCE)(uintptr_t)0xB1000000u, DLL_PROCESS_ATTACH, NULL) == TRUE, "DllMain attach");

    /* Invalid contexts rejected cleanly */
    CHECK(DriverInit(0u) == FALSE, "DriverInit(0) must fail");
    g_mockHal.dwSize = 12u;
    CHECK(DriverInit((DWORD)(uintptr_t)&g_mockHal) == FALSE, "DriverInit wrong dwSize must fail");
    g_mockHal.dwSize = sizeof(VMDAHAL_t);
    g_mockHal.pFBHDA32 = 0u;
    CHECK(DriverInit((DWORD)(uintptr_t)&g_mockHal) == FALSE, "DriverInit null FBHDA must fail");

    /* Valid DriverInit */
    g_mockHal.pFBHDA32 = (DWORD)(uintptr_t)&g_mockHda;
    CHECK(DriverInit((DWORD)(uintptr_t)&g_mockHal) == TRUE, "DriverInit valid");

    CHECK(g_mockHal.cb32.DestroyDriver == NULL, "DestroyDriver must stay NULL for 16-bit stub");
    CHECK(g_mockHal.cb32.SetMode == NULL, "SetMode must stay NULL for ReEnable");
    CHECK(g_mockHal.cb32.Flip != NULL && g_mockHal.cb32.Blt != NULL && g_mockHal.cb32.GetDriverInfo != NULL,
          "required 2D HAL callbacks populated");
    CHECK((g_mockHal.cb32.flags & DDHALINFO_GETDRIVERINFO2) == 0u,
          "must omit GETDRIVERINFO2 so DX8/DX9 synthesizes from DX7");
    CHECK(g_mockHal.d3dhal_global == (DWORD)(uintptr_t)&g_mockHal.d3d_global_data,
          "d3d_global_data must reside in shared VMDAHAL_t");
    CHECK(g_mockHal.d3dhal_callbacks == (DWORD)(uintptr_t)&g_mockHal.d3d_callbacks,
          "d3d_callbacks must reside in shared VMDAHAL_t");
    CHECK(g_mockHal.d3d_global_data.lpTextureFormats == &g_mockHal.d3d_tex_formats[0],
          "lpTextureFormats must point inside shared VMDAHAL_t");

    /* GetDriverInfo GUIDs + small-buffer clamping (ASan catches any overrun) */
    memset(&gdi, 0, sizeof(gdi));
    gdi.guidInfo = kGuidD3DCallbacks3;
    gdi.dwExpectedSize = sizeof(cb3);
    gdi.lpvData = &cb3;
    CHECK(g_mockHal.cb32.GetDriverInfo(&gdi) == DDHAL_DRIVER_HANDLED && gdi.ddRVal == DD_OK,
          "GetDriverInfo D3DCallbacks3");
    CHECK(cb3.DrawPrimitives2 != NULL, "DrawPrimitives2 callback present");

    memset(&gdi, 0, sizeof(gdi));
    gdi.guidInfo = kGuidMisc2;
    gdi.dwExpectedSize = sizeof(m2);
    gdi.lpvData = &m2;
    CHECK(g_mockHal.cb32.GetDriverInfo(&gdi) == DDHAL_DRIVER_HANDLED && gdi.ddRVal == DD_OK,
          "GetDriverInfo Misc2");
    CHECK(m2.CreateSurfaceEx != NULL && m2.DestroyDDLocal != NULL, "Misc2 callbacks present");

    memset(&gdi, 0, sizeof(gdi));
    gdi.guidInfo = kGuidExtCaps;
    gdi.dwExpectedSize = sizeof(ext);
    gdi.lpvData = &ext;
    CHECK(g_mockHal.cb32.GetDriverInfo(&gdi) == DDHAL_DRIVER_HANDLED && gdi.ddRVal == DD_OK,
          "GetDriverInfo ExtCaps");

    memset(&gdi, 0, sizeof(gdi));
    gdi.guidInfo = kGuidZPF;
    gdi.dwExpectedSize = sizeof(smallBuf);
    gdi.lpvData = smallBuf;
    CHECK(g_mockHal.cb32.GetDriverInfo(&gdi) == DDHAL_DRIVER_HANDLED && gdi.ddRVal == DD_OK,
          "GetDriverInfo ZPixelFormats clamped copy");

    puts("  [PASS] DriverInit shared-arena ABI & GetDriverInfo GUID clamping");
}

static void test_dx7_flip_and_setrt_state_machine(void) {
    static const GUID kGuidD3DCallbacks3 = {
        0xDDF41230, 0xEC0A, 0x11D0, { 0xA9, 0xB6, 0x00, 0xAA, 0x00, 0xC0, 0x99, 0x3E }
    };
    static const GUID kGuidMisc2 = {
        0x406B2F00, 0x3E5A, 0x11D1, { 0xB6, 0x40, 0x00, 0xAA, 0x00, 0xA1, 0xF9, 0x6A }
    };
    DDHAL_GETDRIVERINFODATA gdi;
    D3DHAL_CALLBACKS3 cb3;
    DDHAL_DDMISCELLANEOUS2CALLBACKS m2;
    DDRAWI_DIRECTDRAW_LCL ddLcl;
    DDRAWI_DIRECTDRAW_GBL ddGbl;
    MockSurf surfFront, surfBack, surfZ, surfRT2, surfCmd;
    struct _DDHAL_CREATESURFACEEXDATA cse;
    D3DHAL_CONTEXTCREATEDATA ccd;
    D3DHAL_DRAWPRIMITIVES2DATA dp2;
    DDHAL_FLIPDATA fl;
    struct _DDHAL_DESTROYDDLOCALDATA ddl;
    uint8_t cmdBuf[256];
    uint32_t cpos;
    uint32_t *bufA = (uint32_t *)(g_mockVram + 0u);
    uint32_t *bufB = (uint32_t *)(g_mockVram + TEST_SURF_SZ);
    uint8_t  *bufZ = g_mockVram + TEST_SURF_SZ * 2u;
    uint32_t *bufC = (uint32_t *)(g_mockVram + TEST_SURF_SZ * 3u);
    Tlvtx triRed[3] = {
        { 10.0f, 10.0f, 0.5f, 1.0f, 0xFFFF0000u, 0.0f, 0.0f },
        { 54.0f, 10.0f, 0.5f, 1.0f, 0xFFFF0000u, 1.0f, 0.0f },
        { 32.0f, 54.0f, 0.5f, 1.0f, 0xFFFF0000u, 0.5f, 1.0f },
    };
    Tlvtx triGreen[3] = {
        { 10.0f, 10.0f, 0.5f, 1.0f, 0xFF00FF00u, 0.0f, 0.0f },
        { 54.0f, 10.0f, 0.5f, 1.0f, 0xFF00FF00u, 1.0f, 0.0f },
        { 32.0f, 54.0f, 0.5f, 1.0f, 0xFF00FF00u, 0.5f, 1.0f },
    };
    Tlvtx triBlue[3] = {
        { 10.0f, 10.0f, 0.5f, 1.0f, 0xFF0000FFu, 0.0f, 0.0f },
        { 54.0f, 10.0f, 0.5f, 1.0f, 0xFF0000FFu, 1.0f, 0.0f },
        { 32.0f, 54.0f, 0.5f, 1.0f, 0xFF0000FFu, 0.5f, 1.0f },
    };
    FLATPTR tmpFp;

    setup_hal_env();
    CHECK(DriverInit((DWORD)(uintptr_t)&g_mockHal) == TRUE, "DriverInit");

    memset(&gdi, 0, sizeof(gdi));
    gdi.guidInfo = kGuidD3DCallbacks3;
    gdi.dwExpectedSize = sizeof(cb3);
    gdi.lpvData = &cb3;
    CHECK(g_mockHal.cb32.GetDriverInfo(&gdi) == DDHAL_DRIVER_HANDLED, "get cb3");

    memset(&gdi, 0, sizeof(gdi));
    gdi.guidInfo = kGuidMisc2;
    gdi.dwExpectedSize = sizeof(m2);
    gdi.lpvData = &m2;
    CHECK(g_mockHal.cb32.GetDriverInfo(&gdi) == DDHAL_DRIVER_HANDLED, "get misc2");

    memset(&ddLcl, 0, sizeof(ddLcl));
    memset(&ddGbl, 0, sizeof(ddGbl));
    ddLcl.lpGbl = &ddGbl;

    init_mock_surf(&surfFront, 1u, (uint8_t *)bufA, TEST_W, TEST_H, TEST_STRIDE, 32u,
                   DDSCAPS_PRIMARYSURFACE | DDSCAPS_VIDEOMEMORY | DDSCAPS_FLIP, FALSE);
    init_mock_surf(&surfBack, 2u, (uint8_t *)bufB, TEST_W, TEST_H, TEST_STRIDE, 32u,
                   DDSCAPS_BACKBUFFER | DDSCAPS_VIDEOMEMORY | DDSCAPS_3DDEVICE | DDSCAPS_FLIP, FALSE);
    init_mock_surf(&surfZ, 3u, bufZ, TEST_W, TEST_H, TEST_STRIDE, 32u,
                   DDSCAPS_ZBUFFER | DDSCAPS_VIDEOMEMORY, TRUE);
    init_mock_surf(&surfRT2, 10u, (uint8_t *)bufC, TEST_W, TEST_H, TEST_STRIDE, 32u,
                   DDSCAPS_OFFSCREENPLAIN | DDSCAPS_VIDEOMEMORY | DDSCAPS_3DDEVICE, FALSE);
    init_mock_surf(&surfCmd, 99u, cmdBuf, sizeof(cmdBuf), 1u, sizeof(cmdBuf), 8u, 0u, FALSE);

    /* Register surfaces with CreateSurfaceEx */
    memset(&cse, 0, sizeof(cse));
    cse.lpDDLcl = &ddLcl;
    cse.lpDDSLcl = &surfFront.lcl; CHECK(m2.CreateSurfaceEx(&cse) == DDHAL_DRIVER_HANDLED, "reg front");
    cse.lpDDSLcl = &surfBack.lcl;  CHECK(m2.CreateSurfaceEx(&cse) == DDHAL_DRIVER_HANDLED, "reg back");
    cse.lpDDSLcl = &surfZ.lcl;     CHECK(m2.CreateSurfaceEx(&cse) == DDHAL_DRIVER_HANDLED, "reg z");
    cse.lpDDSLcl = &surfRT2.lcl;   CHECK(m2.CreateSurfaceEx(&cse) == DDHAL_DRIVER_HANDLED, "reg rt2");

    /* Create D3D context targeting surfBack + surfZ */
    memset(&ccd, 0, sizeof(ccd));
    ccd.lpDDLcl = &ddLcl;
    ccd.lpDDSLcl = &surfBack.lcl;
    ccd.lpDDSZLcl = &surfZ.lcl;
    CHECK(g_mockHal.d3d_callbacks.ContextCreate(&ccd) == DDHAL_DRIVER_HANDLED && ccd.ddrval == D3D_OK,
          "ContextCreate");
    CHECK(ccd.dwhContext != 0u, "valid context handle");

    /* Frame 1: Clear + draw RED triangle into surfBack (currently bufB) */
    cpos = 0u;
    emit_cmd(cmdBuf, &cpos, 8 /* RENDERSTATE */, 1);
    emit_u32(cmdBuf, &cpos, 22 /* CULLMODE */); emit_u32(cmdBuf, &cpos, 1 /* NONE */);
    emit_cmd(cmdBuf, &cpos, 42 /* CLEAR */, 0);
    emit_u32(cmdBuf, &cpos, 3u); emit_u32(cmdBuf, &cpos, 0xFF102030u); emit_u32(cmdBuf, &cpos, fbits(1.0f)); emit_u32(cmdBuf, &cpos, 0u);
    emit_cmd(cmdBuf, &cpos, 18 /* TRIANGLELIST */, 1);
    emit_u16(cmdBuf, &cpos, 0u);

    memset(&dp2, 0, sizeof(dp2));
    dp2.dwhContext = ccd.dwhContext;
    dp2.dwFlags = D3DHALDP2_USERMEMVERTICES;
    dp2.dwVertexType = FVF_TLV;
    dp2.lpDDCommands = &surfCmd.lcl;
    dp2.dwCommandLength = cpos;
    dp2.lpVertices = triRed;
    dp2.dwVertexLength = 3u;
    CHECK(cb3.DrawPrimitives2(&dp2) == DDHAL_DRIVER_HANDLED && dp2.ddrval == D3D_OK, "DP2 Frame 1");
    CHECK(bufB[24u * TEST_W + 32u] == 0x00FF0000u, "Frame 1 red pixel in bufB");
    CHECK(bufA[24u * TEST_W + 32u] == 0x00000000u, "bufA untouched before Flip");

    /* Test HalFlip onflip contention: DONOTWAIT returns WASSTILLDRAWING, blocking waits */
    g_mockHda.onflip = 1u;
    memset(&fl, 0, sizeof(fl));
    fl.lpDD = &ddGbl;
    fl.lpSurfCurr = &surfFront.lcl;
    fl.lpSurfTarg = &surfBack.lcl;
    fl.dwFlags = DDFLIP_DONOTWAIT;
    CHECK(g_mockHal.cb32.Flip(&fl) == DDHAL_DRIVER_HANDLED && fl.ddRVal == DDERR_WASSTILLDRAWING,
          "Flip DONOTWAIT while onflip!=0 must return WASSTILLDRAWING");

    g_mockClearOnFlipAfter = 3u;
    fl.dwFlags = 0u;
    CHECK(g_mockHal.cb32.Flip(&fl) == DDHAL_DRIVER_HANDLED && fl.ddRVal == DD_OK,
          "Blocking Flip waits for onflip==0 and succeeds");
    CHECK(g_mockSwapCalls == 1u && g_mockLastSwapOff == TEST_SURF_SZ, "OP_FBHDA_SWAP received bufB offset");

    /* Simulate Win98 ddraw.dll Flip: swap fpVidMem pointers of surfFront & surfBack! */
    tmpFp = surfFront.gbl.fpVidMem;
    surfFront.gbl.fpVidMem = surfBack.gbl.fpVidMem;
    surfBack.gbl.fpVidMem = tmpFp;

    /* Frame 2: Draw GREEN triangle into surfBack (now pointing to bufA!) */
    dp2.lpVertices = triGreen;
    CHECK(cb3.DrawPrimitives2(&dp2) == DDHAL_DRIVER_HANDLED && dp2.ddrval == D3D_OK, "DP2 Frame 2 after Flip");
    CHECK(bufA[24u * TEST_W + 32u] == 0x0000FF00u, "Frame 2 green pixel followed swapped fpVidMem to bufA");
    CHECK(bufB[24u * TEST_W + 32u] == 0x00FF0000u, "Displayed bufB still intact (no white blink/overwrite!)");

    /* Frame 3: DX8/DX9 SETRENDERTARGET to surfRT2 (handle 10 -> bufC) and draw BLUE */
    cpos = 0u;
    emit_cmd(cmdBuf, &cpos, 41 /* SETRENDERTARGET */, 1);
    emit_u32(cmdBuf, &cpos, 10u);
    emit_u32(cmdBuf, &cpos, 3u);
    emit_cmd(cmdBuf, &cpos, 42 /* CLEAR */, 0);
    emit_u32(cmdBuf, &cpos, 3u); emit_u32(cmdBuf, &cpos, 0xFF000000u); emit_u32(cmdBuf, &cpos, fbits(1.0f)); emit_u32(cmdBuf, &cpos, 0u);
    emit_cmd(cmdBuf, &cpos, 18, 1);
    emit_u16(cmdBuf, &cpos, 0u);
    dp2.dwCommandLength = cpos;
    dp2.lpVertices = triBlue;
    CHECK(cb3.DrawPrimitives2(&dp2) == DDHAL_DRIVER_HANDLED && dp2.ddrval == D3D_OK, "DP2 SETRENDERTARGET");
    CHECK(bufC[24u * TEST_W + 32u] == 0x000000FFu, "Frame 3 blue pixel in surfRT2 (bufC)");
    CHECK(bufA[24u * TEST_W + 32u] == 0x0000FF00u, "surfBack (bufA) untouched after SETRENDERTARGET");

    /* DestroyDDLocal cleans up context & surfaces; subsequent DP2 fails safely */
    memset(&ddl, 0, sizeof(ddl));
    ddl.pDDLcl = &ddLcl;
    CHECK(m2.DestroyDDLocal(&ddl) == DDHAL_DRIVER_HANDLED && ddl.ddRVal == DD_OK, "DestroyDDLocal");
    CHECK(cb3.DrawPrimitives2(&dp2) == DDHAL_DRIVER_HANDLED && dp2.ddrval == D3DERR_INVALIDCALL,
          "DP2 after DestroyDDLocal rejected safely");

    puts("  [PASS] DX7 Flip fpVidMem tracking, SETRENDERTARGET, and DestroyDDLocal");
}

static void test_2d_blt_and_visible_flush(void) {
    DDRAWI_DIRECTDRAW_GBL ddGbl;
    MockSurf surfVis, surfOff, surfZ;
    DDHAL_BLTDATA blt;
    uint32_t *vis = (uint32_t *)(g_mockVram + 0u);
    uint32_t *off = (uint32_t *)(g_mockVram + TEST_SURF_SZ);
    uint32_t *zb  = (uint32_t *)(g_mockVram + TEST_SURF_SZ * 2u);
    DWORD flushesBefore;

    setup_hal_env();
    CHECK(DriverInit((DWORD)(uintptr_t)&g_mockHal) == TRUE, "DriverInit");
    memset(&ddGbl, 0, sizeof(ddGbl));

    init_mock_surf(&surfVis, 1u, (uint8_t *)vis, TEST_W, TEST_H, TEST_STRIDE, 32u,
                   DDSCAPS_PRIMARYSURFACE | DDSCAPS_VIDEOMEMORY, FALSE);
    init_mock_surf(&surfOff, 2u, (uint8_t *)off, TEST_W, TEST_H, TEST_STRIDE, 32u,
                   DDSCAPS_OFFSCREENPLAIN | DDSCAPS_VIDEOMEMORY, FALSE);
    init_mock_surf(&surfZ, 3u, (uint8_t *)zb, TEST_W, TEST_H, TEST_STRIDE, 32u,
                   DDSCAPS_ZBUFFER | DDSCAPS_VIDEOMEMORY, TRUE);

    /* Offscreen color fill should NOT trigger visible ACCESS_RECT flush */
    memset(&blt, 0, sizeof(blt));
    blt.lpDD = &ddGbl;
    blt.lpDDDestSurface = &surfOff.lcl;
    blt.rDest.left = 0; blt.rDest.top = 0; blt.rDest.right = 16; blt.rDest.bottom = 16;
    blt.dwFlags = DDBLT_COLORFILL;
    blt.bltFX.dwFillColor = 0x00AA5533u;
    flushesBefore = g_mockFlushCalls;
    CHECK(g_mockHal.cb32.Blt(&blt) == DDHAL_DRIVER_HANDLED && blt.ddRVal == DD_OK, "offscreen colorfill");
    CHECK(off[5u * TEST_W + 5u] == 0x00AA5533u, "offscreen colorfill pixel");
    CHECK(g_mockFlushCalls == flushesBefore, "offscreen blt should not flush visible surface");

    /* Put transparent colorkey pixel at (0,0) and opaque pixel at (1,0), copy with KEYSRC to visible */
    off[0] = 0x00FF00FFu;
    off[1] = 0x00112233u;
    vis[0] = 0x00ABCDEFu;
    vis[1] = 0x00ABCDEFu;

    memset(&blt, 0, sizeof(blt));
    blt.lpDD = &ddGbl;
    blt.lpDDDestSurface = &surfVis.lcl;
    blt.lpDDSrcSurface = &surfOff.lcl;
    blt.rSrc.left = 0; blt.rSrc.top = 0; blt.rSrc.right = 2; blt.rSrc.bottom = 1;
    blt.rDest.left = 0; blt.rDest.top = 0; blt.rDest.right = 2; blt.rDest.bottom = 1;
    blt.dwFlags = DDBLT_KEYSRCOVERRIDE;
    blt.bltFX.ddckSrcColorkey.dwColorSpaceLowValue = 0x00FF00FFu;
    blt.bltFX.ddckSrcColorkey.dwColorSpaceHighValue = 0x00FF00FFu;
    flushesBefore = g_mockFlushCalls;
    CHECK(g_mockHal.cb32.Blt(&blt) == DDHAL_DRIVER_HANDLED && blt.ddRVal == DD_OK, "colorkey copy to visible");
    CHECK(vis[0] == 0x00ABCDEFu, "colorkeyed pixel preserved");
    CHECK(vis[1] == 0x00112233u, "non-keyed pixel copied");
    CHECK(g_mockFlushCalls == flushesBefore + 1u, "visible blt triggered OP_FBHDA_ACCESS_RECT");

    /* Depth fill */
    memset(&blt, 0, sizeof(blt));
    blt.lpDD = &ddGbl;
    blt.lpDDDestSurface = &surfZ.lcl;
    blt.rDest.left = 0; blt.rDest.top = 0; blt.rDest.right = 8; blt.rDest.bottom = 8;
    blt.dwFlags = DDBLT_DEPTHFILL;
    blt.bltFX.dwFillDepth = 0x007FFFFFu;
    CHECK(g_mockHal.cb32.Blt(&blt) == DDHAL_DRIVER_HANDLED && blt.ddRVal == DD_OK, "depth fill");
    CHECK(zb[4u * TEST_W + 4u] == 0x007FFFFFu, "depth fill value");

    puts("  [PASS] 2D HalBlt (colorfill, KEYSRC copy, depthfill, visible flush)");
}

int main(void) {
    puts("=== vmhal9x Win98 DirectDraw/D3D HAL host state-machine tests ===");
    test_driver_init_and_abi();
    test_dx7_flip_and_setrt_state_machine();
    test_2d_blt_and_visible_flush();
    puts("ALL VMHAL9X TESTS PASSED");
    return 0;
}
