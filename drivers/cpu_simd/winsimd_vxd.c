/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * winsimd_vxd.c - Windows 9x Ring-0 VxD (WINSIMD.VXD) built as a single-object
 *                 LCOD LE VxD via MinGW + GAS + pe2le.py
 *
 * Copyright (C) 2025-2026 ages2001 (https://github.com/ages2001/WINSIMD)
 * Copyright (C) 2026 ReBIOS Retro Drivers contributors
 *
 * Improvements over upstream WINSIMD 1.2:
 *   - Supports both static boot loading (Device_Init via Services\VxD\WINSIMD
 *     StaticVxD) and dynamic protected-mode loading (Sys_Dynamic_Device_Init via
 *     VXDLDR \\.\WINSIMD.VXD), refusing dynamic unload once initialized so IDT
 *     vector 7 (#NM) can never dangle.
 *   - Queries Get_VMM_Version so Win95 (< 4.10) never trusts pre-set CR4.OSFXSR,
 *     while Win98 FE guards XMM0-7 (+ optional YMM0-7) with OSXMMEXCPT=0 and
 *     Win98 SE / ME uses native VMM FXSAVE for XMM and guards only YMM0-7_hi when
 *     AVX is present.
 *   - Reads optional AvxPolicy / ContextGuard DWORDs from
 *     HKLM\System\CurrentControlSet\Services\VxD\WINSIMD and rolls back CR4/XCR0
 *     if context-guard allocation or IDT validation fails.
 */

#include <stddef.h>

#include "ilf.h"
#include "lowlevel.h"
#include "ctxguard.h"

/* Freestanding memory helpers so GCC -O2 emits zero CRT imports */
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

/* Win9x VMM helpers in winsimd_x86.S (-DWINSIMD_VXD) */
ILF_U32 ILF_CDECL vxd_get_vmm_version(void);
void   *ILF_CDECL cg_heap_alloc(ILF_U32 bytes);
ILF_U32 ILF_CDECL vxd_reg_open(ILF_U32 root, const char *subkey, ILF_U32 *out_key);
ILF_U32 ILF_CDECL vxd_reg_query_dword(ILF_U32 key, const char *name, ILF_U32 *out_val);
ILF_U32 ILF_CDECL vxd_reg_close(ILF_U32 key);

typedef struct _DIOCPARAMS {
    ILF_U32  Internal1;
    ILF_U32  VMHandle;
    ILF_U32  Internal2;
    ILF_U32  dwIoControlCode;
    void    *lpvInBuffer;
    ILF_U32  cbInBuffer;
    void    *lpvOutBuffer;
    ILF_U32  cbOutBuffer;
    ILF_U32 *lpcbBytesReturned;
    void    *lpoOverlapped;
    ILF_U32  hDevice;
    ILF_U32  tagProcess;
} DIOCPARAMS;

#define DIOC_OPEN                  0u
#define DIOC_CLOSEHANDLE           0xFFFFFFFFu
#define ERROR_NOT_SUPPORTED        50u
#define ERROR_INSUFFICIENT_BUFFER  122u
#define VXD_HKEY_LOCAL_MACHINE     0x80000002u

static ILF_CPU_INFO g_ilf;
static int          g_init_done;
static int          g_selftest;

static void vxd_read_config(ILF_U32 *out_avx_policy, ILF_U32 *out_guard_en)
{
    ILF_U32 hk = 0u, v = 0u;
    *out_avx_policy = 0u;
    *out_guard_en = 1u;
    if (vxd_reg_open(VXD_HKEY_LOCAL_MACHINE,
                     "System\\CurrentControlSet\\Services\\VxD\\WINSIMD",
                     &hk) == 0u && hk != 0u) {
        if (vxd_reg_query_dword(hk, "AvxPolicy", &v) == 0u) {
            *out_avx_policy = v ? 1u : 0u;
        }
        if (vxd_reg_query_dword(hk, "ContextGuard", &v) == 0u) {
            *out_guard_en = v ? 1u : 0u;
        }
        (void)vxd_reg_close(hk);
    }
}

static void vxd_rollback(ILF_U32 reason)
{
    ilf_rollback_cpu(&g_ilf);
    g_ilf.cr4 = ilf_read_cr4();
    g_ilf.cr4_after = g_ilf.cr4;
    if (g_ilf.disp_avx == ILF_DISP_DRIVER_ENABLED) {
        g_ilf.disp_avx = ILF_DISP_BLOCKED;
        g_ilf.xcr0 = 0ull;
        g_ilf.xcr0_after = 0ull;
    }
    if (g_ilf.disp_sse == ILF_DISP_DRIVER_ENABLED) {
        g_ilf.disp_sse = ILF_DISP_BLOCKED;
    }
    cg_armed = 0u;
    g_cg.flags = 0u;
    g_cg.slots = 0u;
    g_cg.reason = reason;
}

/* Device_Init: detect CPU, apply policy, self-test, and arm #NM guard atomically. */
void ILF_CDECL vxd_device_init(void)
{
    ILF_U32 vmm_ver, major, minor;
    ILF_U32 avx_policy = 0u, guard_en = 1u;
    ILF_U32 per_slot = 0u, want_slots, alloc_bytes, handler = 0u, gate_type;
    int os_saves_xmm;
    void *mem;

    if (g_init_done) {
        return;
    }
    g_init_done = 1;

    cg_reset_state();
    ilf_detect(&g_ilf);
    vxd_read_config(&avx_policy, &guard_en);

    vmm_ver = vxd_get_vmm_version();
    major = (vmm_ver >> 8) & 0xFFu;
    minor = vmm_ver & 0xFFu;
    /* Win95 (4.00) never supports FXSAVE; Win98+ (4.10/4.90) sets CR4.OSFXSR on
       98 SE / ME when its VMM uses FXSAVE/FXRSTOR, whereas 98 FE leaves OSFXSR=0. */
    if (major < 4u || (major == 4u && minor < 10u)) {
        os_saves_xmm = 0;
    } else {
        os_saves_xmm = (g_ilf.cr4_before & ILF_CR4_OSFXSR) ? 1 : 0;
    }

    g_ilf.safe_mode = (avx_policy || !guard_en) ? 1u : 0u;
    if (!guard_en && !os_saves_xmm) {
        g_cg.size = (ILF_U32)sizeof(g_cg);
        g_cg.magic = CG_MAGIC;
        g_cg.version = CG_VERSION;
        g_cg.cpus = 1u;
        g_cg.reason = CG_DISABLED;
        g_ilf.disp_mmx = (g_ilf.features & ILF_FEAT_MMX) ? ILF_DISP_OS_MANAGED : ILF_DISP_ABSENT;
        g_ilf.disp_sse = (g_ilf.features & ILF_FEAT_SSE) ? ILF_DISP_BLOCKED : ILF_DISP_ABSENT;
        g_ilf.disp_avx = (g_ilf.features & ILF_FEAT_AVX) ? ILF_DISP_BLOCKED : ILF_DISP_ABSENT;
        return;
    }

    (void)ilf_apply_policy_ex(&g_ilf, os_saves_xmm, 0);
    g_ilf.nproc_applied = 1u;
    g_cg.cpus = 1u;

    g_selftest = ilf_selftest(&g_ilf);
    if (g_selftest & (int)ILF_ST_FAIL) {
        vxd_rollback(CG_BAD_IDT);
        return;
    }

    if (!cg_plan(&g_ilf, &per_slot)) {
        g_cg.reason = CG_NOT_NEEDED;
        return;
    }

    if (!guard_en) {
        vxd_rollback(CG_DISABLED);
        return;
    }

    /* Warm-bind VMM Get_Cur_Thread_Handle outside the #NM trap path */
    if (!cg_current_thread()) {
        vxd_rollback(CG_BAD_THREAD);
        return;
    }

    gate_type = cg_idt_gate(7u, &handler) & 0x9Fu;
    if ((gate_type != 0x8Eu && gate_type != 0x8Fu) || !handler) {
        vxd_rollback(CG_BAD_IDT);
        return;
    }

    want_slots = (per_slot <= 200u) ? 512u : 256u;
    alloc_bytes = want_slots * per_slot + 2u * per_slot + 128u;
    if (alloc_bytes > 393216u) {
        alloc_bytes = 393216u;
    }
    mem = cg_heap_alloc(alloc_bytes);
    if (!mem || !cg_setup(mem, alloc_bytes)) {
        vxd_rollback(CG_NO_MEMORY);
        return;
    }

    cg_orig_nm = (ILF_UPTR)handler;
    cg_set_cpus(1u);
    cg_idt_set(7u, (ILF_U32)(ILF_UPTR)cg_nm_hook);
    cg_mark_armed(1u);
    g_cg.reason = 0u;
}

/* Sys_Critical_Exit: unhook IDT vector 7 (#NM) and restore boot CR4/XCR0 before VMM exits to real mode. */
void ILF_CDECL vxd_sys_critical_exit(void)
{
    if (cg_armed) {
        cg_armed = 0u;
        if (cg_orig_nm) {
            cg_idt_set(7u, (ILF_U32)cg_orig_nm);
        }
    }
    if (g_init_done) {
        ilf_rollback_cpu(&g_ilf);
    }
}

/* W32_DEVICEIOCONTROL on \\.\WINSIMD (returns Win32 error code, 0 = success) */
ILF_U32 ILF_CDECL vxd_ioctl(DIOCPARAMS *p)
{
    if (!p) {
        return ERROR_NOT_SUPPORTED;
    }
    switch (p->dwIoControlCode) {
    case DIOC_OPEN:
    case DIOC_CLOSEHANDLE:
        return 0u;
    case ILF_IOCTL_GET_STATUS:
    case ILF_IOCTL_QUERY: {
        const ILF_U8 *s = (const ILF_U8 *)&g_ilf;
        ILF_U8 *d = (ILF_U8 *)p->lpvOutBuffer;
        ILF_U32 i, n = (ILF_U32)sizeof(g_ilf);
        if (!d || p->cbOutBuffer < n) {
            return ERROR_INSUFFICIENT_BUFFER;
        }
        for (i = 0u; i < n; i++) {
            d[i] = s[i];
        }
        if (p->lpcbBytesReturned) {
            *p->lpcbBytesReturned = n;
        }
        return 0u;
    }
    case ILF_IOCTL_GET_GUARD:
    case ILF_IOCTL_QUERY_GUARD: {
        const ILF_U8 *s = (const ILF_U8 *)&g_cg;
        ILF_U8 *d = (ILF_U8 *)p->lpvOutBuffer;
        ILF_U32 i, n = (ILF_U32)sizeof(g_cg);
        g_cg.size = n;
        g_cg.magic = CG_MAGIC;
        g_cg.version = CG_VERSION;
        if (!d || p->cbOutBuffer < n) {
            return ERROR_INSUFFICIENT_BUFFER;
        }
        for (i = 0u; i < n; i++) {
            d[i] = s[i];
        }
        if (p->lpcbBytesReturned) {
            *p->lpcbBytesReturned = n;
        }
        return 0u;
    }
    default:
        return ERROR_NOT_SUPPORTED;
    }
}
