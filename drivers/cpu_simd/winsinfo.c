/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * winsinfo.c - WINSINFO.EXE: Freestanding Win32 SIMD Status Viewer & Multi-Thread
 *              XMM / YMM Context-Preservation Stress Utility
 *
 * Copyright (C) 2025-2026 ages2001 (https://github.com/ages2001/WINSIMD)
 * Copyright (C) 2026 ReBIOS Retro Drivers contributors
 *
 * Strictly isolated GPL-3.0 standalone utility (zero CRT, imports only
 * kernel32 / user32 / gdi32 / advapi32).
 *
 * CLI mode:
 *   winsinfo.exe /TEST [seconds]   Runs 8-thread XMM (+ YMM when active) stress
 *                                  test, writes WINSINFO_TEST.TXT, exits 0 on pass.
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "ilf.h"
#include "ctxguard.h"

/* Freestanding memory helpers so GCC -O2 requires zero msvcrt imports */
void * ILF_CDECL memcpy(void *dst, const void *src, size_t n);
void * ILF_CDECL memset(void *dst, int c, size_t n);

void * ILF_CDECL memcpy(void *dst, const void *src, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    while (n--) {
        *d++ = *s++;
    }
    return dst;
}

void * ILF_CDECL memset(void *dst, int c, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    unsigned char v = (unsigned char)c;
    while (n--) {
        *d++ = v;
    }
    return dst;
}

#define ID_BTN_STRESS   101
#define ID_BTN_REFRESH  102
#define ID_TIMER_POLL   1
#define WM_STRESS_DONE  (WM_USER + 10)
#define STRESS_THREADS  8

static ILF_CPU_INFO  g_ci;
static CG_STATUS     g_cg_snap;
static int           g_have_ci;
static int           g_have_cg;
static int           g_is_9x;
static DWORD         g_last_open_err;
static HWND          g_hwnd_main;
static HWND          g_btn_stress;
static volatile LONG g_stress_running;
static volatile LONG g_stress_stop;
static LONG          g_checks[STRESS_THREADS];
static LONG          g_fails[STRESS_THREADS];
static char          g_stress_msg[160];

static __attribute__((aligned(32))) BYTE g_pats[STRESS_THREADS][7][32];

/* ---- Minimal string formatting helpers (no wsprintf/msvcrt dependency) ---- */

static int s_len(const char *s)
{
    int n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

static int s_cat(char *dst, int pos, int cap, const char *src)
{
    while (*src && pos + 1 < cap) {
        dst[pos++] = *src++;
    }
    dst[pos] = '\0';
    return pos;
}

static int s_cat_u32(char *dst, int pos, int cap, ILF_U32 v)
{
    char tmp[16];
    int i = 0;
    if (v == 0u) {
        if (pos + 1 < cap) {
            dst[pos++] = '0';
            dst[pos] = '\0';
        }
        return pos;
    }
    while (v > 0u) {
        tmp[i++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (i > 0 && pos + 1 < cap) {
        dst[pos++] = tmp[--i];
    }
    dst[pos] = '\0';
    return pos;
}

static int s_cat_hex32(char *dst, int pos, int cap, ILF_U32 v)
{
    static const char hx[] = "0123456789ABCDEF";
    int i;
    pos = s_cat(dst, pos, cap, "0x");
    for (i = 28; i >= 0; i -= 4) {
        if (pos + 1 < cap) {
            dst[pos++] = hx[(v >> i) & 0xFu];
        }
    }
    dst[pos] = '\0';
    return pos;
}

static int s_icmp_word(const char *s, const char *kw)
{
    while (*kw) {
        char a = *s++;
        char b = *kw++;
        if (a >= 'a' && a <= 'z') a = (char)(a - 'a' + 'A');
        if (b >= 'a' && b <= 'z') b = (char)(b - 'a' + 'A');
        if (a != b) return 0;
    }
    return (*s == '\0' || *s == ' ' || *s == '\t' || *s == ':' || *s == '=' || *s == '/');
}

static const char *skip_winsinfo_argv0(const char *cmd)
{
    const char *p = cmd ? cmd : "";
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '"') {
        p++;
        while (*p && *p != '"') p++;
        if (*p == '"') p++;
    } else {
        const char *start = p;
        while (*p && *p != ' ' && *p != '\t') {
            if (*p == '/' && p > start && start[0] != '/' &&
                !(start[0] == '.' && p == start + 1)) {
                /* Unspaced DOS switch like winsinfo/test or C:\dir\winsinfo.exe/test */
                const char *q = p + 1;
                int has_sep = 0;
                while (*q && *q != ' ' && *q != '\t') {
                    if (*q == '\\' || *q == '.') { has_sep = 1; break; }
                    q++;
                }
                if (!has_sep) break;
            }
            p++;
        }
    }
    while (*p == ' ' || *p == '\t') p++;
    return p;
}

/* ---- Query \\.\WINSIMD (Win9x VxD / NT .sys) + Registry fallback ---- */

static HANDLE open_winsimd_device(int is_9x)
{
    HANDLE h;
    if (is_9x) {
        /* 1. Try already-loaded static VxD DDB ("WINSIMD ") with dwShareMode=0 */
        h = CreateFileA("\\\\.\\WINSIMD", 0u, 0u, NULL, 0u, 0u, NULL);
        if (h != INVALID_HANDLE_VALUE) return h;
        h = CreateFileA("\\\\.\\WINSIMD", 0u, 0u, NULL, OPEN_EXISTING, 0u, NULL);
        if (h != INVALID_HANDLE_VALUE) return h;
        /* 2. Fall back to VXDLDR dynamic load of SYSTEM\WINSIMD.VXD (without
              FILE_FLAG_DELETE_ON_CLOSE so closing never unloads the #NM hook) */
        h = CreateFileA("\\\\.\\WINSIMD.VXD", 0u, 0u, NULL, OPEN_EXISTING, 0u, NULL);
        if (h != INVALID_HANDLE_VALUE) return h;
        h = CreateFileA("\\\\.\\WINSIMD.VXD", 0u, 0u, NULL, 0u, 0u, NULL);
        return h;
    }
    return CreateFileA("\\\\.\\WINSIMD", 0u, FILE_SHARE_READ | FILE_SHARE_WRITE,
                       NULL, OPEN_EXISTING, 0u, NULL);
}

static void query_winsimd(void)
{
    HANDLE h;
    DWORD got = 0u;

    g_is_9x = (GetVersion() & 0x80000000u) ? 1 : 0;

    h = open_winsimd_device(g_is_9x);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD code_ci = g_is_9x ? ILF_IOCTL_GET_STATUS : ILF_IOCTL_QUERY;
        DWORD code_cg = g_is_9x ? ILF_IOCTL_GET_GUARD  : ILF_IOCTL_QUERY_GUARD;
        g_last_open_err = 0u;
        if (DeviceIoControl(h, code_ci, NULL, 0u, &g_ci, sizeof(g_ci), &got, NULL) &&
            got >= sizeof(g_ci)) {
            g_have_ci = 1;
        }
        got = 0u;
        if (DeviceIoControl(h, code_cg, NULL, 0u, &g_cg_snap, sizeof(g_cg_snap), &got, NULL) &&
            got >= sizeof(g_cg_snap) && g_cg_snap.magic == CG_MAGIC) {
            g_have_cg = 1;
        }
        CloseHandle(h);
    } else {
        g_last_open_err = GetLastError();
    }

    if (!g_is_9x && !g_have_ci) {
        HKEY hk = NULL;
        if (RegOpenKeyExA(HKEY_LOCAL_MACHINE,
                          "SYSTEM\\CurrentControlSet\\Services\\winsimd",
                          0u, KEY_READ, &hk) == ERROR_SUCCESS) {
            DWORD tp = 0u, cb = sizeof(g_ci);
            if (RegQueryValueExA(hk, "Status", NULL, &tp, (LPBYTE)&g_ci, &cb) == ERROR_SUCCESS &&
                cb == sizeof(g_ci)) {
                g_have_ci = 1;
            }
            RegCloseKey(hk);
        }
    }
    if (!g_is_9x && !g_have_cg) {
        HKEY hk = NULL;
        if (RegOpenKeyExA(HKEY_LOCAL_MACHINE,
                          "SYSTEM\\CurrentControlSet\\Services\\winsimd\\Runtime",
                          0u, KEY_READ, &hk) == ERROR_SUCCESS) {
            DWORD tp = 0u, cb = sizeof(g_cg_snap);
            if (RegQueryValueExA(hk, "Guard", NULL, &tp, (LPBYTE)&g_cg_snap, &cb) == ERROR_SUCCESS &&
                cb == sizeof(g_cg_snap) && g_cg_snap.magic == CG_MAGIC) {
                g_have_cg = 1;
            }
            RegCloseKey(hk);
        }
    }
}

/* ---- 8-Thread Unpinned XMM / YMM Context-Switch & Migration Stress Test ---- */

static __attribute__((target("sse2"))) int verify_xmm_block(const BYTE *pt)
{
    int bad = 0;
    __asm__ __volatile__(
        "movdqu 0(%1), %%xmm0\n\t"
        "movdqu 16(%1), %%xmm1\n\t"
        "movdqu 32(%1), %%xmm2\n\t"
        "movdqu 48(%1), %%xmm3\n\t"
        "movdqu 64(%1), %%xmm4\n\t"
        "movdqu 80(%1), %%xmm5\n\t"
        "movdqu 96(%1), %%xmm6\n\t"
        "xorl %0, %0\n\t"
        "movl $32, %%edx\n\t"
        "1:\n\t"
        "movl $15000, %%ecx\n\t"
        "2: decl %%ecx\n\t"
        "jnz 2b\n\t"
        "movdqa %%xmm0, %%xmm7\n\tpcmpeqb 0(%1), %%xmm7\n\tpmovmskb %%xmm7, %%eax\n\tcmpl $0xffff, %%eax\n\tjne 3f\n\t"
        "movdqa %%xmm1, %%xmm7\n\tpcmpeqb 16(%1), %%xmm7\n\tpmovmskb %%xmm7, %%eax\n\tcmpl $0xffff, %%eax\n\tjne 3f\n\t"
        "movdqa %%xmm2, %%xmm7\n\tpcmpeqb 32(%1), %%xmm7\n\tpmovmskb %%xmm7, %%eax\n\tcmpl $0xffff, %%eax\n\tjne 3f\n\t"
        "movdqa %%xmm3, %%xmm7\n\tpcmpeqb 48(%1), %%xmm7\n\tpmovmskb %%xmm7, %%eax\n\tcmpl $0xffff, %%eax\n\tjne 3f\n\t"
        "movdqa %%xmm4, %%xmm7\n\tpcmpeqb 64(%1), %%xmm7\n\tpmovmskb %%xmm7, %%eax\n\tcmpl $0xffff, %%eax\n\tjne 3f\n\t"
        "movdqa %%xmm5, %%xmm7\n\tpcmpeqb 80(%1), %%xmm7\n\tpmovmskb %%xmm7, %%eax\n\tcmpl $0xffff, %%eax\n\tjne 3f\n\t"
        "movdqa %%xmm6, %%xmm7\n\tpcmpeqb 96(%1), %%xmm7\n\tpmovmskb %%xmm7, %%eax\n\tcmpl $0xffff, %%eax\n\tjne 3f\n\t"
        "decl %%edx\n\t"
        "jnz 1b\n\t"
        "jmp 4f\n\t"
        "3: movl $1, %0\n\t"
        "4:\n\t"
        : "=&r"(bad)
        : "r"(pt)
        : "eax", "ecx", "edx", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "memory", "cc");
    return bad;
}

#if !ILF_X64
static __attribute__((target("avx,avx2"))) int verify_ymm_block(const BYTE *pt)
{
    int bad = 0;
    __asm__ __volatile__(
        "vmovdqu 0(%1), %%ymm0\n\t"
        "vmovdqu 32(%1), %%ymm1\n\t"
        "vmovdqu 64(%1), %%ymm2\n\t"
        "vmovdqu 96(%1), %%ymm3\n\t"
        "vmovdqu 128(%1), %%ymm4\n\t"
        "vmovdqu 160(%1), %%ymm5\n\t"
        "vmovdqu 192(%1), %%ymm6\n\t"
        "xorl %0, %0\n\t"
        "movl $32, %%edx\n\t"
        "1:\n\t"
        "movl $15000, %%ecx\n\t"
        "2: decl %%ecx\n\t"
        "jnz 2b\n\t"
#define WINSINFO_CHK_YMM(r, off) \
        "vextractf128 $1, %%ymm" #r ", %%xmm7\n\t" \
        "vpcmpeqb " #off "+16(%1), %%xmm7, %%xmm7\n\t" \
        "vpmovmskb %%xmm7, %%eax\n\tcmpl $0xffff, %%eax\n\tjne 3f\n\t" \
        "vpcmpeqb " #off "(%1), %%xmm" #r ", %%xmm7\n\t" \
        "vpmovmskb %%xmm7, %%eax\n\tcmpl $0xffff, %%eax\n\tjne 3f\n\t"
        WINSINFO_CHK_YMM(0, 0)
        WINSINFO_CHK_YMM(1, 32)
        WINSINFO_CHK_YMM(2, 64)
        WINSINFO_CHK_YMM(3, 96)
        WINSINFO_CHK_YMM(4, 128)
        WINSINFO_CHK_YMM(5, 160)
        WINSINFO_CHK_YMM(6, 192)
#undef WINSINFO_CHK_YMM
        "decl %%edx\n\t"
        "jnz 1b\n\t"
        "jmp 4f\n\t"
        "3: movl $1, %0\n\t"
        "4: vzeroupper\n\t"
        : "=&r"(bad)
        : "r"(pt)
        : "eax", "ecx", "edx", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "memory", "cc");
    return bad;
}
#endif

static int can_test_ymm(void)
{
#if ILF_X64
    return 0;
#else
    if (!g_have_ci) return 0;
    if (!(g_ci.features & ILF_FEAT_AVX2)) return 0;
    if (g_ci.disp_avx == ILF_DISP_OS_MANAGED) return 1;
    if (g_ci.disp_avx == ILF_DISP_DRIVER_ENABLED &&
        g_have_cg && ((g_cg_snap.flags & (CG_FLAG_ACTIVE | CG_FLAG_YMM)) == (CG_FLAG_ACTIVE | CG_FLAG_YMM))) {
        return 1;
    }
    return 0;
#endif
}

static int can_test_xmm(void)
{
    if (!g_have_ci) return 0;
    if (!(g_ci.features & ILF_FEAT_SSE2)) return 0;
    if (g_ci.disp_sse == ILF_DISP_OS_MANAGED) return 1;
    if (g_ci.disp_sse == ILF_DISP_DRIVER_ENABLED &&
        g_have_cg && ((g_cg_snap.flags & (CG_FLAG_ACTIVE | CG_FLAG_XMM)) == (CG_FLAG_ACTIVE | CG_FLAG_XMM))) {
        return 1;
    }
    return 0;
}

typedef struct _STRESS_RUN_ARGS {
    DWORD seconds;
    int   use_ymm;
    int   notify_gui;
} STRESS_RUN_ARGS;

static STRESS_RUN_ARGS g_stress_args;

static DWORD WINAPI stress_worker(LPVOID param)
{
    int idx = (int)(ULONG_PTR)param;
    const BYTE *pt = &g_pats[idx][0][0];
    int use_ymm = g_stress_args.use_ymm;

    while (!g_stress_stop) {
        int bad;
#if !ILF_X64
        if (use_ymm) {
            bad = verify_ymm_block(pt);
        } else
#endif
        {
            (void)use_ymm;
            bad = verify_xmm_block(pt);
        }
        InterlockedIncrement(&g_checks[idx]);
        if (bad) {
            InterlockedIncrement(&g_fails[idx]);
        }
        /* Yield slice periodically to maximize context switches & CPU migrations */
        Sleep(0);
    }
    return 0u;
}

static int execute_stress_run(DWORD seconds, int notify_gui)
{
    HANDLE workers[STRESS_THREADS];
    int k, r, b, use_ymm;
    ILF_U32 total_checks = 0u, total_fails = 0u;
    int pos = 0;

    query_winsimd();
    if (!can_test_xmm()) {
        pos = s_cat(g_stress_msg, 0, sizeof(g_stress_msg),
                    "Stress test skipped: SSE2 is not enabled/guarded on this system.");
        (void)pos;
        if (notify_gui && g_hwnd_main) {
            PostMessageA(g_hwnd_main, WM_STRESS_DONE, 0, 0);
        }
        return 1;
    }
    use_ymm = can_test_ymm();
    g_stress_args.seconds = seconds;
    g_stress_args.use_ymm = use_ymm;
    g_stress_args.notify_gui = notify_gui;
    g_stress_stop = 0;

    for (k = 0; k < STRESS_THREADS; k++) {
        g_checks[k] = 0;
        g_fails[k] = 0;
        for (r = 0; r < 7; r++) {
            for (b = 0; b < 32; b++) {
                g_pats[k][r][b] = (BYTE)(0x13u * (unsigned)(k + 1) + (unsigned)r * 29u + (unsigned)b * 7u + 0x5Au);
            }
        }
    }

    for (k = 0; k < STRESS_THREADS; k++) {
        DWORD tid = 0u;
        workers[k] = CreateThread(NULL, 32768u, stress_worker, (LPVOID)(ULONG_PTR)k, 0u, &tid);
    }

    Sleep(seconds * 1000u);
    g_stress_stop = 1;

    for (k = 0; k < STRESS_THREADS; k++) {
        if (workers[k]) {
            WaitForSingleObject(workers[k], 10000u);
            CloseHandle(workers[k]);
        }
        total_checks += (ILF_U32)g_checks[k];
        total_fails += (ILF_U32)g_fails[k];
    }

    query_winsimd();
    pos = s_cat(g_stress_msg, 0, sizeof(g_stress_msg),
                (total_fails == 0u) ? "PASS (" : "FAIL (");
    pos = s_cat(g_stress_msg, pos, sizeof(g_stress_msg), use_ymm ? "256-bit YMM+XMM, " : "128-bit XMM, ");
    pos = s_cat_u32(g_stress_msg, pos, sizeof(g_stress_msg), STRESS_THREADS);
    pos = s_cat(g_stress_msg, pos, sizeof(g_stress_msg), " threads, ");
    pos = s_cat_u32(g_stress_msg, pos, sizeof(g_stress_msg), seconds);
    pos = s_cat(g_stress_msg, pos, sizeof(g_stress_msg), "s): ");
    pos = s_cat_u32(g_stress_msg, pos, sizeof(g_stress_msg), total_checks);
    pos = s_cat(g_stress_msg, pos, sizeof(g_stress_msg), " checks, ");
    pos = s_cat_u32(g_stress_msg, pos, sizeof(g_stress_msg), total_fails);
    pos = s_cat(g_stress_msg, pos, sizeof(g_stress_msg), " mismatches");

    if (notify_gui && g_hwnd_main) {
        PostMessageA(g_hwnd_main, WM_STRESS_DONE, 0, 0);
    }
    return (total_fails == 0u && total_checks > 0u) ? 0 : 1;
}

static DWORD WINAPI stress_controller_thread(LPVOID param)
{
    DWORD secs = (DWORD)(ULONG_PTR)param;
    (void)execute_stress_run(secs, 1);
    InterlockedExchange(&g_stress_running, 0);
    return 0u;
}

/* ---- Win32 GDI Status Window ---- */

static const char *disp_label(ILF_DISPOSITION d, int guarded)
{
    switch (d) {
    case ILF_DISP_OS_MANAGED:     return "ENABLED (OS Managed)";
    case ILF_DISP_DRIVER_ENABLED: return guarded ? "ENABLED (WINSIMD Guarded)" : "ENABLED (Unguarded!)";
    case ILF_DISP_BLOCKED:        return "GATED (Safe Fallback)";
    default:                      return "Absent";
    }
}

static COLORREF disp_color(ILF_DISPOSITION d, int guarded)
{
    switch (d) {
    case ILF_DISP_OS_MANAGED:     return RGB(24, 148, 56);
    case ILF_DISP_DRIVER_ENABLED: return guarded ? RGB(20, 128, 196) : RGB(200, 120, 20);
    case ILF_DISP_BLOCKED:        return RGB(160, 120, 32);
    default:                      return RGB(140, 140, 140);
    }
}

static void draw_row(HDC hdc, int y, const char *isa, int present, ILF_DISPOSITION d, int guarded)
{
    ILF_DISPOSITION eff = present ? d : ILF_DISP_ABSENT;
    HBRUSH br = CreateSolidBrush(disp_color(eff, guarded));
    HGDIOBJ old_br = SelectObject(hdc, br);
    const char *st = disp_label(eff, guarded);

    Ellipse(hdc, 18, y + 3, 30, y + 15);
    SelectObject(hdc, old_br);
    DeleteObject(br);

    SetTextColor(hdc, RGB(20, 20, 24));
    TextOutA(hdc, 40, y, isa, s_len(isa));
    SetTextColor(hdc, disp_color(eff, guarded));
    TextOutA(hdc, 230, y, st, s_len(st));
}

static void paint_window(HWND hwnd, HDC hdc)
{
    RECT rc;
    HBRUSH bg;
    HFONT f_title, f_body, f_small;
    HGDIOBJ old_font;
    char line[192];
    int p, y = 14;
    int xmm_guarded = g_have_cg && ((g_cg_snap.flags & (CG_FLAG_ACTIVE | CG_FLAG_XMM)) == (CG_FLAG_ACTIVE | CG_FLAG_XMM));
    int ymm_guarded = g_have_cg && ((g_cg_snap.flags & (CG_FLAG_ACTIVE | CG_FLAG_YMM)) == (CG_FLAG_ACTIVE | CG_FLAG_YMM));

    GetClientRect(hwnd, &rc);
    bg = CreateSolidBrush(RGB(246, 247, 250));
    FillRect(hdc, &rc, bg);
    DeleteObject(bg);

    SetBkMode(hdc, TRANSPARENT);
    f_title = CreateFontA(-15, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, 0, 0, "MS Sans Serif");
    f_body  = CreateFontA(-13, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, 0, 0, "MS Sans Serif");
    f_small = CreateFontA(-11, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, 0, 0, "MS Sans Serif");

    old_font = SelectObject(hdc, f_title);
    SetTextColor(hdc, RGB(18, 24, 38));
    if (!g_have_ci) {
        p = s_cat(line, 0, sizeof(line), "WINSIMD driver is not loaded (err=");
        p = s_cat_u32(line, p, sizeof(line), (ILF_U32)g_last_open_err);
        p = s_cat(line, p, sizeof(line), "; run installer and reboot).");
        TextOutA(hdc, 18, y, line, s_len(line));
        SelectObject(hdc, old_font);
        DeleteObject(f_title);
        DeleteObject(f_body);
        DeleteObject(f_small);
        return;
    }

    TextOutA(hdc, 18, y, g_ci.brand[0] ? g_ci.brand : g_ci.vendor,
             s_len(g_ci.brand[0] ? g_ci.brand : g_ci.vendor));
    y += 22;

    SelectObject(hdc, f_small);
    SetTextColor(hdc, RGB(80, 86, 98));
    p = s_cat(line, 0, sizeof(line), "CPUs programmed: ");
    p = s_cat_u32(line, p, sizeof(line), g_ci.nproc_applied);
    p = s_cat(line, p, sizeof(line), "   |   CR4: ");
    p = s_cat_hex32(line, p, sizeof(line), g_ci.cr4_before);
    p = s_cat(line, p, sizeof(line), " -> ");
    p = s_cat_hex32(line, p, sizeof(line), g_ci.cr4_after);
    p = s_cat(line, p, sizeof(line), "   |   XCR0: ");
    p = s_cat_hex32(line, p, sizeof(line), (ILF_U32)g_ci.xcr0_after);
    TextOutA(hdc, 18, y, line, s_len(line));
    y += 24;

    SelectObject(hdc, f_body);
    draw_row(hdc, y, "MMX (x87 alias)",           (g_ci.features & ILF_FEAT_MMX) != 0u,   g_ci.disp_mmx, 1); y += 22;
    draw_row(hdc, y, "SSE / SSE2 (XMM)",          (g_ci.features & ILF_FEAT_SSE2) != 0u,  g_ci.disp_sse, xmm_guarded); y += 22;
    draw_row(hdc, y, "SSE3 / SSSE3",              (g_ci.features & ILF_FEAT_SSSE3) != 0u, g_ci.disp_sse, xmm_guarded); y += 22;
    draw_row(hdc, y, "SSE4.1 / SSE4.2",           (g_ci.features & ILF_FEAT_SSE42) != 0u, g_ci.disp_sse, xmm_guarded); y += 22;
    draw_row(hdc, y, "AVX / AVX2 / FMA (YMM)",    (g_ci.features & ILF_FEAT_AVX) != 0u,   g_ci.disp_avx, ymm_guarded); y += 28;

    SelectObject(hdc, f_title);
    SetTextColor(hdc, RGB(18, 24, 38));
    TextOutA(hdc, 18, y, "Context Guard Telemetry", 23);
    y += 20;

    SelectObject(hdc, f_body);
    if (g_have_cg) {
        p = s_cat(line, 0, sizeof(line), "State: ");
        if (g_cg_snap.flags & CG_FLAG_ACTIVE) {
            p = s_cat(line, p, sizeof(line), "ACTIVE (");
            if (g_cg_snap.flags & CG_FLAG_XMM) p = s_cat(line, p, sizeof(line), "XMM ");
            if (g_cg_snap.flags & CG_FLAG_YMM) p = s_cat(line, p, sizeof(line), "YMM_Hi128 ");
            p = s_cat(line, p, sizeof(line), "| Slots: ");
            p = s_cat_u32(line, p, sizeof(line), g_cg_snap.slots);
            p = s_cat(line, p, sizeof(line), ")");
        } else if (g_cg_snap.reason == CG_NOT_NEEDED) {
            p = s_cat(line, p, sizeof(line), "Not Needed (OS natively preserves all enabled SIMD registers)");
        } else if (g_cg_snap.reason == CG_PATCHGUARD) {
            p = s_cat(line, p, sizeof(line), "XP x64 Safe Mode (XMM0-15 OS-managed; AVX gated for PatchGuard)");
        } else {
            p = s_cat(line, p, sizeof(line), "Inactive (reason=");
            p = s_cat_u32(line, p, sizeof(line), g_cg_snap.reason);
            p = s_cat(line, p, sizeof(line), ")");
        }
        SetTextColor(hdc, RGB(28, 36, 48));
        TextOutA(hdc, 18, y, line, s_len(line));
        y += 20;

        p = s_cat(line, 0, sizeof(line), "#NM Swaps: ");
        p = s_cat_u32(line, p, sizeof(line), g_cg_snap.swaps);
        p = s_cat(line, p, sizeof(line), "   |   SMP Migrations: ");
        p = s_cat_u32(line, p, sizeof(line), g_cg_snap.migrations);
        p = s_cat(line, p, sizeof(line), "   |   NMI Flushes: ");
        p = s_cat_u32(line, p, sizeof(line), g_cg_snap.flushes);
        p = s_cat(line, p, sizeof(line), "   |   Lost: ");
        p = s_cat_u32(line, p, sizeof(line), g_cg_snap.lost);
        SetTextColor(hdc, RGB(64, 72, 84));
        TextOutA(hdc, 18, y, line, s_len(line));
        y += 24;
    } else {
        TextOutA(hdc, 18, y, "Context-guard runtime block unavailable.", 40);
        y += 24;
    }

    if (g_stress_msg[0]) {
        int failed = (g_stress_msg[0] == 'F' || g_stress_msg[0] == 'S');
        SetTextColor(hdc, failed ? RGB(190, 32, 32) : RGB(20, 132, 52));
        TextOutA(hdc, 18, y, g_stress_msg, s_len(g_stress_msg));
    }
    y += 62;

    SelectObject(hdc, f_small);
    SetTextColor(hdc, RGB(110, 115, 125));
    {
        const char *cred = "WINSIMD 1.2 (GPL-3.0) - Adapted from ages2001/WINSIMD | ReBIOS Retro Drivers";
        TextOutA(hdc, 18, rc.bottom - 18, cred, s_len(cred));
    }

    SelectObject(hdc, old_font);
    DeleteObject(f_title);
    DeleteObject(f_body);
    DeleteObject(f_small);
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE: {
        HFONT f = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
        HWND b_ref;
        g_btn_stress = CreateWindowExA(0u, "BUTTON", "Run 8-Thread SIMD Stress Test (3s)",
                                       WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                                       18, 286, 260, 28, hwnd, (HMENU)(UINT_PTR)ID_BTN_STRESS, NULL, NULL);
        b_ref = CreateWindowExA(0u, "BUTTON", "Refresh",
                                WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                                290, 286, 96, 28, hwnd, (HMENU)(UINT_PTR)ID_BTN_REFRESH, NULL, NULL);
        SendMessageA(g_btn_stress, WM_SETFONT, (WPARAM)f, FALSE);
        SendMessageA(b_ref, WM_SETFONT, (WPARAM)f, FALSE);
        SetTimer(hwnd, ID_TIMER_POLL, 500u, NULL);
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == ID_BTN_REFRESH) {
            query_winsimd();
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        }
        if (LOWORD(wp) == ID_BTN_STRESS) {
            if (InterlockedCompareExchange(&g_stress_running, 1, 0) == 0) {
                DWORD tid = 0u;
                HANDLE th;
                (void)s_cat(g_stress_msg, 0, sizeof(g_stress_msg),
                            "Running 8-thread unpinned SIMD register integrity test (3s)...");
                EnableWindow(g_btn_stress, FALSE);
                InvalidateRect(hwnd, NULL, FALSE);
                th = CreateThread(NULL, 32768u, stress_controller_thread, (LPVOID)(ULONG_PTR)3u, 0u, &tid);
                if (th) {
                    CloseHandle(th);
                } else {
                    InterlockedExchange(&g_stress_running, 0);
                    EnableWindow(g_btn_stress, TRUE);
                }
            }
            return 0;
        }
        break;
    case WM_STRESS_DONE:
        if (g_btn_stress) {
            EnableWindow(g_btn_stress, TRUE);
        }
        query_winsimd();
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    case WM_TIMER:
        if (wp == ID_TIMER_POLL) {
            query_winsimd();
            InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        paint_window(hwnd, hdc);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_DESTROY:
        KillTimer(hwnd, ID_TIMER_POLL);
        g_stress_stop = 1;
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

static void write_test_log(const char *msg_line)
{
    char path[MAX_PATH];
    char out[224];
    DWORD n, written = 0u;
    int p;
    HANDLE hf;

    n = GetModuleFileNameA(NULL, path, MAX_PATH);
    while (n > 0u && path[n - 1u] != '\\' && path[n - 1u] != '/') {
        n--;
    }
    path[n] = '\0';
    (void)s_cat(path, (int)n, MAX_PATH, "WINSINFO_TEST.TXT");

    p = s_cat(out, 0, sizeof(out), msg_line);
    p = s_cat(out, p, sizeof(out), "\r\n");

    hf = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                     CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf != INVALID_HANDLE_VALUE) {
        (void)WriteFile(hf, out, (DWORD)p, &written, NULL);
        CloseHandle(hf);
    }
}

void WINAPI WinMainCRTStartup(void)
{
    const char *cmd = skip_winsinfo_argv0(GetCommandLineA());
    const char *sw = NULL;
    WNDCLASSA wc;
    MSG msg;
    HWND hwnd;

    if (cmd[0] == '-' && cmd[1] == '-') {
        sw = cmd + 2;
    } else if (cmd[0] == '/' || cmd[0] == '-') {
        sw = cmd + 1;
    }

    if (sw && (s_icmp_word(sw, "?") || s_icmp_word(sw, "H") || s_icmp_word(sw, "HELP"))) {
        MessageBoxA(NULL,
                    "WINSINFO.EXE - WINSIMD CPU SIMD & Context Guard Utility\n\n"
                    "Usage (switches are case-insensitive):\n"
                    "  (no args)              Open interactive SIMD status & stress window\n"
                    "  /TEST [seconds]        Run 8-thread XMM/YMM stress test & write WINSINFO_TEST.TXT\n"
                    "  /?, /H, /HELP          Show this help message",
                    "WINSINFO.EXE",
                    MB_OK | MB_ICONINFORMATION);
        ExitProcess(0u);
    }

    if (sw && s_icmp_word(sw, "TEST")) {
        DWORD secs = 3u;
        int rc;
        cmd = sw + 4;
        if (*cmd == ':' || *cmd == '=') cmd++;
        while (*cmd == ' ' || *cmd == '\t') cmd++;
        if (*cmd >= '0' && *cmd <= '9') {
            secs = 0u;
            while (*cmd >= '0' && *cmd <= '9') {
                secs = secs * 10u + (DWORD)(*cmd - '0');
                cmd++;
            }
            if (secs < 1u) secs = 1u;
            if (secs > 300u) secs = 300u;
        }
        rc = execute_stress_run(secs, 0);
        write_test_log(g_stress_msg);
        ExitProcess((UINT)rc);
    }

    query_winsimd();
    (void)s_cat(g_stress_msg, 0, sizeof(g_stress_msg),
                "Ready - click 'Run 8-Thread SIMD Stress Test' to verify XMM/YMM preservation.");

    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hIcon = LoadIconA(NULL, IDI_APPLICATION);
    wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
    wc.lpszClassName = "RebiosWinsInfoWnd";
    RegisterClassA(&wc);

    hwnd = CreateWindowExA(0u, wc.lpszClassName, "WINSIMD - CPU SIMD & Context Guard Status",
                           WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_VISIBLE,
                           CW_USEDEFAULT, CW_USEDEFAULT, 520, 382,
                           NULL, NULL, wc.hInstance, NULL);
    g_hwnd_main = hwnd;
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    while (GetMessageA(&msg, NULL, 0u, 0u) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    ExitProcess(0u);
}
