/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * lowlevel.h - Ring-0 assembly primitive declarations for WINSIMD
 *
 * Copyright (C) 2025-2026 ages2001 (https://github.com/ages2001/WINSIMD)
 * Copyright (C) 2026 ReBIOS Retro Drivers contributors
 */

#ifndef WINSIMD_LOWLEVEL_H
#define WINSIMD_LOWLEVEL_H

#include "ilf.h"

ILF_U32  ILF_CDECL ilf_has_cpuid(void);
void     ILF_CDECL ilf_cpuid(ILF_U32 leaf, ILF_U32 sub, ILF_U32 out[4]);

ILF_U32  ILF_CDECL ilf_read_cr0(void);
ILF_U32  ILF_CDECL ilf_read_cr4(void);
void     ILF_CDECL ilf_write_cr4(ILF_U32 v);

ILF_U64  ILF_CDECL ilf_xgetbv(ILF_U32 idx);
void     ILF_CDECL ilf_xsetbv(ILF_U32 idx, ILF_U64 val);

void     ILF_CDECL ilf_fxsave(void *area);
void     ILF_CDECL ilf_fxrstor(void *area);
void     ILF_CDECL ilf_xsave(void *area, ILF_U64 mask);
void     ILF_CDECL ilf_xrstor(void *area, ILF_U64 mask);

ILF_UPTR ILF_CDECL ilf_save_irq(void);
void     ILF_CDECL ilf_restore_irq(ILF_UPTR flags);
void     ILF_CDECL ilf_emms(void);

ILF_U32  ILF_CDECL cg_clts(void);
void     ILF_CDECL cg_set_cr0(ILF_U32 v);
void     ILF_CDECL cg_save(void *area);
void     ILF_CDECL cg_restore(void *area);
ILF_U32  ILF_CDECL cg_cpu_index(void);
ILF_U32  ILF_CDECL cg_apic_id_now(void);
ILF_U32  ILF_CDECL cg_rdmsr(ILF_U32 msr, ILF_U32 *hi);
void     ILF_CDECL cg_wrmsr(ILF_U32 msr, ILF_U32 lo, ILF_U32 hi);

ILF_U32  ILF_CDECL ilf_test_sse1(void);
ILF_U32  ILF_CDECL ilf_test_sse2(void);
ILF_U32  ILF_CDECL ilf_test_avx(void);

#if !ILF_X64
ILF_U32  ILF_CDECL cg_idt_gate(ILF_U32 vector, ILF_U32 *handler);
void     ILF_CDECL cg_idt_set(ILF_U32 vector, ILF_U32 handler);
void     ILF_CDECL cg_idt_read8(ILF_U32 vector, ILF_U32 out[2]);
void     ILF_CDECL cg_idt_write8(ILF_U32 vector, ILF_U32 lo, ILF_U32 hi);
ILF_U32  ILF_CDECL cg_current_thread(void);
void               cg_nm_hook(void);
void               cg_nmi_hook(void);
#endif

#endif /* WINSIMD_LOWLEVEL_H */
