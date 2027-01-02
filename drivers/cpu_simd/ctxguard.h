/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * ctxguard.h - WINSIMD generic lazy #NM + SMP APIC NMI SIMD context guard
 *
 * Copyright (C) 2025-2026 ages2001 (https://github.com/ages2001/WINSIMD)
 * Copyright (C) 2026 ReBIOS Retro Drivers contributors (O(1) hash, x2APIC, SMP NMI fixes)
 *
 * Strictly isolated GPL-3.0 standalone component.
 */

#ifndef WINSIMD_CTXGUARD_H
#define WINSIMD_CTXGUARD_H

#include "ilf.h"

#define CG_VERSION       0x0102u
#define CG_MAGIC         0x44475357u /* 'WSGD' */

#define CG_FLAG_ACTIVE   0x01u       /* hook installed, state is preserved */
#define CG_FLAG_XMM      0x02u       /* XMM0-7 + MXCSR preserved by WINSIMD */
#define CG_FLAG_YMM      0x04u       /* YMM upper halves preserved */
#define CG_FLAG_ZMM      0x08u       /* AVX-512 opmask + ZMM preserved */

/* Reasons the guard is not armed (CG_STATUS.reason; 0 = armed) */
#define CG_NOT_NEEDED    1u
#define CG_MULTIPROC     2u
#define CG_NO_MEMORY     3u
#define CG_BAD_IDT       4u
#define CG_BAD_THREAD    5u
#define CG_DISABLED      6u
#define CG_NO_SITE       7u
#define CG_PATCHGUARD    8u

#define CG_MAX_CPUS      32u
#define CG_HASH_BUCKETS  2048u

#pragma pack(push, 1)
typedef struct _CG_STATUS {
    ILF_U32 size;
    ILF_U32 magic;
    ILF_U32 version;
    ILF_U32 flags;
    ILF_U32 components_lo;
    ILF_U32 components_hi;
    ILF_U32 cpus;
    ILF_U32 slots;
    ILF_U32 reason;
    ILF_U32 swaps;
    ILF_U32 reused;
    ILF_U32 released;
    ILF_U32 lost;
    ILF_U32 migrations;
    ILF_U32 flushes;
} CG_STATUS;
#pragma pack(pop)

extern CG_STATUS         g_cg;
extern ILF_U32           cg_mask_lo;
extern ILF_U32           cg_mask_hi;
extern ILF_U32           cg_use_xsave;
extern ILF_U32           cg_armed;
extern ILF_UPTR          cg_orig_nm;
extern ILF_U8            cg_apic_index[256];
extern ILF_U32           cg_apic_id[CG_MAX_CPUS];
extern ILF_U32           cg_x2apic;
extern volatile ILF_U32 *cg_apic;

ILF_U32 ILF_CDECL cg_plan(const ILF_CPU_INFO *ci, ILF_U32 *bytes_per_slot);
int     ILF_CDECL cg_setup(void *memory, ILF_U32 bytes);
void    ILF_CDECL cg_reset_state(void);
void    ILF_CDECL cg_set_cpus(ILF_U32 n);
void    ILF_CDECL cg_mark_armed(ILF_U32 cpus);
void    ILF_CDECL cg_on_nm(ILF_UPTR thread);
ILF_U32 ILF_CDECL cg_on_nmi(void);
void    ILF_CDECL cg_thread_exit(ILF_UPTR thread);
ILF_U32 ILF_CDECL cg_active_slots(void);

#endif /* WINSIMD_CTXGUARD_H */
