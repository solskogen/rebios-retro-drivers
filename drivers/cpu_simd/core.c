/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * core.c - CPU SIMD feature detection, policy engine, rollback, and self-test
 *
 * Copyright (C) 2025-2026 ages2001 (https://github.com/ages2001/WINSIMD)
 * Copyright (C) 2026 ReBIOS Retro Drivers contributors
 *
 * Hardening improvements over upstream WINSIMD 1.2:
 *   1. Never sets CR4.OSXMMEXCPT (bit 10) when the OS lacks an IDT vector 19
 *      (#XM) handler (NT 4.0 and Win98 First Edition), preventing unprivileged
 *      user-mode MXCSR unmasking from causing an unhandled kernel trap BSOD.
 *   2. Never enables CR4.OSXSAVE / XCR0.AVX on 64-bit Windows XP x64 (where
 *      PatchGuard forbids hooking SwapContext), preventing silent YMM0-15
 *      upper-half corruption across threads.
 *   3. Distinguishes native OS XMM preservation via explicit os_saves_xmm
 *      rather than trusting pre-existing CR4.OSFXSR alone (safe even if BIOS
 *      left CR4.OSFXSR=1 before NT 4.0 or Win95/98FE booted).
 *   4. Saves/clears/restores CR0.TS inside ilf_selftest() so FXSAVE/XSAVE
 *      cannot trigger a Ring-0 #NM fault with interrupts disabled.
 *   5. Provides ilf_rollback_cpu() if context-guard installation fails.
 */

#include "ilf.h"
#include "lowlevel.h"

static void ilf_memzero(void *d, ILF_U32 n)
{
    ILF_U8 *p = (ILF_U8 *)d;
    while (n--) {
        *p++ = 0;
    }
}

static void ilf_write_u32_le(char *dst, ILF_U32 v)
{
    dst[0] = (char)(v & 0xFFu);
    dst[1] = (char)((v >> 8) & 0xFFu);
    dst[2] = (char)((v >> 16) & 0xFFu);
    dst[3] = (char)((v >> 24) & 0xFFu);
}

static int ilf_scpy(char *d, int p, const char *s)
{
    while (*s) {
        d[p++] = *s++;
    }
    d[p] = 0;
    return p;
}

static int ilf_sudec(char *d, int p, ILF_U32 v)
{
    char t[12];
    int i = 0;
    if (!v) {
        d[p++] = '0';
        d[p] = 0;
        return p;
    }
    while (v) {
        t[i++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (i) {
        d[p++] = t[--i];
    }
    d[p] = 0;
    return p;
}

static void ilf_brand_fallback(ILF_CPU_INFO *ci)
{
    int p = 0;
    if (ci->vendor[0]) {
        p = ilf_scpy(ci->brand, p, ci->vendor);
    } else {
        p = ilf_scpy(ci->brand, p, "x86 CPU");
    }
    p = ilf_scpy(ci->brand, p, " family ");
    p = ilf_sudec(ci->brand, p, ci->family);
    p = ilf_scpy(ci->brand, p, " model ");
    p = ilf_sudec(ci->brand, p, ci->model);
    p = ilf_scpy(ci->brand, p, " stepping ");
    (void)ilf_sudec(ci->brand, p, ci->stepping);
    ci->has_brand = 0;
}

void ILF_CDECL ilf_detect(ILF_CPU_INFO *ci)
{
    ILF_U32 r[4];
    ILF_U32 feat = 0;

    ilf_memzero(ci, (ILF_U32)sizeof(*ci));
    ci->cr0 = ilf_read_cr0();
    ci->cr4 = ilf_read_cr4();
    ci->cr4_before = ci->cr4;

    if (!ilf_has_cpuid()) {
        (void)ilf_scpy(ci->brand, 0, "386-class CPU (no CPUID)");
        return;
    }

    ilf_cpuid(0, 0, r);
    ci->max_std_leaf = r[0];
    ilf_write_u32_le(&ci->vendor[0], r[1]);
    ilf_write_u32_le(&ci->vendor[4], r[3]);
    ilf_write_u32_le(&ci->vendor[8], r[2]);
    ci->vendor[12] = 0;

    if (ci->max_std_leaf >= 1u) {
        ILF_U32 a, c, d, bf, bm, ef, em;
        ilf_cpuid(1u, 0u, r);
        a = r[0];
        c = r[2];
        d = r[3];

        bf = (a >> 8) & 0xFu;
        bm = (a >> 4) & 0xFu;
        ef = (a >> 20) & 0xFFu;
        em = (a >> 16) & 0xFu;
        ci->family   = bf + ((bf == 0xFu) ? ef : 0u);
        ci->model    = bm + ((bf == 0xFu || bf == 0x6u) ? (em << 4) : 0u);
        ci->stepping = a & 0xFu;

        if (d & (1u << 0))  feat |= ILF_FEAT_FPU;
        if (d & (1u << 23)) feat |= ILF_FEAT_MMX;
        if (d & (1u << 24)) feat |= ILF_FEAT_FXSR;
        if (d & (1u << 25)) feat |= ILF_FEAT_SSE;
        if (d & (1u << 26)) feat |= ILF_FEAT_SSE2;
        if (c & (1u << 0))  feat |= ILF_FEAT_SSE3;
        if (c & (1u << 9))  feat |= ILF_FEAT_SSSE3;
        if (c & (1u << 19)) feat |= ILF_FEAT_SSE41;
        if (c & (1u << 20)) feat |= ILF_FEAT_SSE42;
        if (c & (1u << 12)) feat |= ILF_FEAT_FMA;
        if (c & (1u << 26)) feat |= ILF_FEAT_XSAVE;
        if (c & (1u << 28)) feat |= ILF_FEAT_AVX;
    }

    if (ci->max_std_leaf >= 7u) {
        ilf_cpuid(7u, 0u, r);
        if (r[1] & (1u << 5))  feat |= ILF_FEAT_AVX2;
        if (r[1] & (1u << 16)) feat |= ILF_FEAT_AVX512F;
    }

    if (feat & ILF_FEAT_XSAVE) {
        ilf_cpuid(0x0Du, 0u, r);
        ci->xsave_area_size = r[2];
    }

    ilf_cpuid(0x80000000u, 0u, r);
    ci->max_ext_leaf = r[0];
    if (ci->max_ext_leaf >= 0x80000001u) {
        ilf_cpuid(0x80000001u, 0u, r);
        if (r[3] & (1u << 22)) feat |= ILF_FEAT_MMXEXT;
        if (r[3] & (1u << 31)) feat |= ILF_FEAT_3DNOW;
    }

    if (ci->max_ext_leaf >= 0x80000004u) {
        int leaf, s, k;
        for (leaf = 0; leaf < 3; leaf++) {
            ilf_cpuid(0x80000002u + (ILF_U32)leaf, 0u, r);
            ilf_write_u32_le(&ci->brand[leaf * 16 + 0],  r[0]);
            ilf_write_u32_le(&ci->brand[leaf * 16 + 4],  r[1]);
            ilf_write_u32_le(&ci->brand[leaf * 16 + 8],  r[2]);
            ilf_write_u32_le(&ci->brand[leaf * 16 + 12], r[3]);
        }
        ci->brand[48] = 0;
        ci->has_brand = 1u;
        for (s = 0; ci->brand[s] == ' '; s++) {
        }
        if (s > 0) {
            for (k = 0; ci->brand[s]; k++, s++) {
                ci->brand[k] = ci->brand[s];
            }
            ci->brand[k] = 0;
        }
    } else {
        ilf_brand_fallback(ci);
    }

    ci->features = feat;
}

/*
 * Apply SIMD CR4 / XCR0 policy on the calling CPU.
 *   os_saves_xmm:
 *     -1 = auto-infer from boot CPU's initial CR4.OSFXSR (Win2k/XP/98SE = 1, NT4/98FE = 0)
 *      0 = OS scheduler does NOT save XMM (NT 4.0, Win95, Win98 First Edition)
 *      1 = OS scheduler natively saves XMM via FXSAVE (Win98 SE, Win2k, WinXP, XP x64)
 *   force_x64_safe:
 *      1 = running on 64-bit Windows (XP x64) where PatchGuard prevents YMM hooking;
 *          keep CR4.OSXSAVE off so AVX apps fall back safely to SSE4.2.
 */
ILF_NTSTATUS ILF_CDECL ilf_apply_policy_ex(ILF_CPU_INFO *ci, int os_saves_xmm, int force_x64_safe)
{
    ILF_U32 feat = ci->features;
    ILF_U32 cr4 = ilf_read_cr4();
    ILF_U32 cr4_here = cr4;
    int native_xmm;
    ILF_U32 safe_mode;

    if (ci->nproc_applied == 0u) {
        ci->cr4_before = cr4;
    }

    if (os_saves_xmm < 0) {
        native_xmm = (ci->cr4_before & ILF_CR4_OSFXSR) ? 1 : 0;
    } else {
        native_xmm = os_saves_xmm ? 1 : 0;
    }

    safe_mode = (ci->safe_mode || force_x64_safe) ? 1u : 0u;
    if (force_x64_safe) {
        ci->safe_mode = 1u;
    }

    /* Notice: on NT4/Win9x kernels CR0.EM may be 0 while CR0.TS is 1; only a
       true FPU-less software-emulation system without FPU/FXSR is blocked. */
    if ((ci->cr0 & ILF_CR0_EM) && !(feat & ILF_FEAT_FPU)) {
        ci->disp_mmx = ILF_DISP_BLOCKED;
        ci->disp_sse = ILF_DISP_BLOCKED;
        ci->disp_avx = ILF_DISP_BLOCKED;
        ci->disp_avx512 = ILF_DISP_BLOCKED;
        ci->cr4_after = cr4;
        return ILF_STATUS_SUCCESS;
    }

    ci->disp_mmx = (feat & ILF_FEAT_MMX) ? ILF_DISP_OS_MANAGED : ILF_DISP_ABSENT;

    /* ---- SSE / XMM ---- */
    if ((feat & ILF_FEAT_SSE) && (feat & ILF_FEAT_FXSR)) {
        if (native_xmm) {
            /* OS natively manages FXSAVE/FXRSTOR; ensure OSFXSR is set on APs too */
            cr4 |= ILF_CR4_OSFXSR;
            if (ci->cr4_before & ILF_CR4_OSXMMEXCPT) {
                cr4 |= ILF_CR4_OSXMMEXCPT;
            }
            ci->disp_sse = ILF_DISP_OS_MANAGED;
        } else {
            /* CRITICAL: Do NOT set ILF_CR4_OSXMMEXCPT on NT 4.0 / Win98 FE,
               because IDT vector 19 (#XM) has no handler in those kernels! */
            cr4 |= ILF_CR4_OSFXSR;
            cr4 &= ~ILF_CR4_OSXMMEXCPT;
            ci->disp_sse = ILF_DISP_DRIVER_ENABLED;
        }
    } else {
        ci->disp_sse = ILF_DISP_ABSENT;
    }

    /* ---- AVX / YMM ---- */
    if (safe_mode && (feat & ILF_FEAT_AVX)) {
        ci->disp_avx = ILF_DISP_BLOCKED;
        ci->disp_avx512 = (feat & ILF_FEAT_AVX512F) ? ILF_DISP_BLOCKED : ILF_DISP_ABSENT;
        if (cr4 != cr4_here) {
            ilf_write_cr4(cr4);
            ci->cr4 = cr4;
        }
        ci->cr4_after = cr4;
        return ILF_STATUS_SUCCESS;
    }

    if ((feat & ILF_FEAT_AVX) && (feat & ILF_FEAT_XSAVE)) {
        ILF_U64 x, want;
        ILF_U32 r[4];

        cr4 |= ILF_CR4_OSXSAVE | ILF_CR4_OSFXSR;
        if (!native_xmm) {
            cr4 &= ~ILF_CR4_OSXMMEXCPT;
        }
        if (cr4 != cr4_here) {
            ilf_write_cr4(cr4);
        }
        ci->cr4 = cr4;

        x = ilf_xgetbv(0u);
        if (ci->nproc_applied == 0u) {
            ci->xcr0_before = x;
        }
        /* Enable X87 + SSE + AVX (0x07 -> 832B XSAVE area). Gate AVX-512 to
           keep nonpaged slot footprint compact across 1024 threads. */
        want = (x | ILF_XCR0_X87 | ILF_XCR0_SSE | ILF_XCR0_AVX) &
               ~(ILF_XCR0_OPMASK | ILF_XCR0_ZMM_HI | ILF_XCR0_ZMM_HI16);
        if (want != x) {
            ilf_xsetbv(0u, want);
        }

        ci->xcr0 = ilf_xgetbv(0u);
        ci->xcr0_after = ci->xcr0;
        ci->disp_avx = ILF_DISP_DRIVER_ENABLED;
        ci->disp_avx512 = (feat & ILF_FEAT_AVX512F) ? ILF_DISP_BLOCKED : ILF_DISP_ABSENT;

        ilf_cpuid(0x0Du, 0u, r);
        ci->xsave_area_size = r[1];

        ci->cr4_after = cr4;
        return ILF_STATUS_SUCCESS;
    }

    ci->disp_avx = ILF_DISP_ABSENT;
    ci->disp_avx512 = ILF_DISP_ABSENT;

    if (cr4 != cr4_here) {
        ilf_write_cr4(cr4);
        ci->cr4 = cr4;
    }
    ci->cr4_after = cr4;
    return ILF_STATUS_SUCCESS;
}

ILF_NTSTATUS ILF_CDECL ilf_apply_policy(ILF_CPU_INFO *ci)
{
    return ilf_apply_policy_ex(ci, -1, ILF_X64);
}

/* Roll back CR4 / XCR0 on the current CPU if context-guard arming failed. */
void ILF_CDECL ilf_rollback_cpu(const ILF_CPU_INFO *ci)
{
    ILF_U32 cr4 = ilf_read_cr4();

    if ((cr4 & ILF_CR4_OSXSAVE) && !(ci->cr4_before & ILF_CR4_OSXSAVE)) {
        ILF_U64 orig_xcr0 = ci->xcr0_before ? ci->xcr0_before : (ILF_XCR0_X87 | ILF_XCR0_SSE);
        ilf_xsetbv(0u, orig_xcr0 & (ILF_XCR0_X87 | ILF_XCR0_SSE));
        cr4 &= ~ILF_CR4_OSXSAVE;
    }
    if (ci->disp_sse == ILF_DISP_DRIVER_ENABLED && !(ci->cr4_before & ILF_CR4_OSFXSR)) {
        cr4 &= ~(ILF_CR4_OSFXSR | ILF_CR4_OSXMMEXCPT);
    }
    ilf_write_cr4(cr4);
}

typedef struct _ILF_GUARD {
    ILF_UPTR flags;
    ILF_U32  cr0;
    void    *area;
    ILF_U64  mask;
    int      use_xsave;
} ILF_GUARD;

static void ilf_simd_begin(ILF_GUARD *g, void *area, ILF_U64 xcr0_mask, int use_xsave)
{
    g->area = area;
    g->mask = xcr0_mask;
    g->use_xsave = use_xsave;
    g->flags = ilf_save_irq();
    g->cr0 = cg_clts();
    if (use_xsave) {
        ilf_xsave(area, xcr0_mask);
    } else {
        ilf_fxsave(area);
    }
}

static void ilf_simd_end(ILF_GUARD *g)
{
    if (g->use_xsave) {
        ilf_xrstor(g->area, g->mask);
    } else {
        ilf_fxrstor(g->area);
    }
    cg_set_cr0(g->cr0);
    ilf_restore_irq(g->flags);
}

int ILF_CDECL ilf_selftest(ILF_CPU_INFO *ci)
{
    static ILF_U8 raw[4096 + 64];
    ILF_U8 *area = (ILF_U8 *)(((ILF_UPTR)raw + 63u) & ~(ILF_UPTR)63u);
    ILF_GUARD g;
    int mask = 0;

    ilf_memzero(area, 1024u);

    if (ci->disp_sse == ILF_DISP_DRIVER_ENABLED ||
        ci->disp_sse == ILF_DISP_OS_MANAGED) {
        ilf_simd_begin(&g, area, 0ull, 0);
        if (ci->features & ILF_FEAT_SSE2) {
            if (ilf_test_sse2() == 0xFFFFFFFFu) {
                mask |= ILF_ST_SSE2;
            } else {
                mask |= (int)ILF_ST_FAIL;
            }
        } else if (ci->features & ILF_FEAT_SSE) {
            if (ilf_test_sse1() == 0x0000000Fu) {
                mask |= ILF_ST_SSE1;
            } else {
                mask |= (int)ILF_ST_FAIL;
            }
        }
        ilf_simd_end(&g);
    }

#if !ILF_X64
    if (ci->disp_avx == ILF_DISP_DRIVER_ENABLED) {
        ilf_memzero(area, 1024u);
        ilf_simd_begin(&g, area, ci->xcr0, 1);
        if (ilf_test_avx() == 0x000000FFu) {
            mask |= ILF_ST_AVX;
        } else {
            mask |= (int)ILF_ST_FAIL;
        }
        ilf_simd_end(&g);
    }
#endif

    return mask;
}
