/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * ilf.h - WINSIMD shared definitions and binary ABI
 *
 * Copyright (C) 2025-2026 ages2001 (https://github.com/ages2001/WINSIMD)
 * Copyright (C) 2026 ReBIOS Retro Drivers contributors (hardening & port)
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * Strictly isolated GPL-3.0 standalone component (zero shared headers or
 * object code with GPL-2.0-only drivers).
 */

#ifndef WINSIMD_ILF_H
#define WINSIMD_ILF_H

typedef unsigned char       ILF_U8;
typedef unsigned short      ILF_U16;
typedef unsigned int        ILF_U32;
typedef int                 ILF_S32;

#if defined(ILF_HOST_TEST)
#  include <stdint.h>
typedef uintptr_t           ILF_UPTR;
typedef uint64_t            ILF_U64;
#  ifndef ILF_X64
#    define ILF_X64 0
#  endif
#  define ILF_CDECL
#elif defined(_M_X64) || defined(__x86_64__) || defined(_WIN64)
typedef unsigned long long  ILF_UPTR;
typedef unsigned long long  ILF_U64;
#  define ILF_X64 1
#  define ILF_CDECL
#else
typedef unsigned long       ILF_UPTR;
typedef unsigned long long  ILF_U64;
#  define ILF_X64 0
#  if defined(__GNUC__)
#    define ILF_CDECL __attribute__((cdecl))
#  else
#    define ILF_CDECL __cdecl
#  endif
#endif

typedef long                ILF_NTSTATUS;

#ifndef NULL
#  define NULL ((void *)0)
#endif

#define ILF_STATUS_SUCCESS            ((ILF_NTSTATUS)0x00000000L)
#define ILF_STATUS_UNSUCCESSFUL       ((ILF_NTSTATUS)0xC0000001L)
#define ILF_STATUS_NOT_SUPPORTED      ((ILF_NTSTATUS)0xC00000BBL)
#define ILF_STATUS_BUFFER_TOO_SMALL   ((ILF_NTSTATUS)0xC0000023L)

/* CR0 / CR4 / XCR0 bits */
#define ILF_CR0_MP         (1u << 1)
#define ILF_CR0_EM         (1u << 2)
#define ILF_CR0_TS         (1u << 3)
#define ILF_CR0_NE         (1u << 5)

#define ILF_CR4_OSFXSR     (1u << 9)   /* FXSAVE/FXRSTOR + SSE enable */
#define ILF_CR4_OSXMMEXCPT (1u << 10)  /* Unmasked SIMD FP #XM (vector 19) */
#define ILF_CR4_OSXSAVE    (1u << 18)  /* XSAVE + XGETBV/XSETBV enable */

#define ILF_XCR0_X87       (1ull << 0)
#define ILF_XCR0_SSE       (1ull << 1)
#define ILF_XCR0_AVX       (1ull << 2)
#define ILF_XCR0_OPMASK    (1ull << 5)
#define ILF_XCR0_ZMM_HI    (1ull << 6)
#define ILF_XCR0_ZMM_HI16  (1ull << 7)

/* Normalized CPUID feature bitmask */
#define ILF_FEAT_FPU       (1u << 0)
#define ILF_FEAT_MMX       (1u << 1)
#define ILF_FEAT_FXSR      (1u << 2)
#define ILF_FEAT_SSE       (1u << 3)
#define ILF_FEAT_SSE2      (1u << 4)
#define ILF_FEAT_SSE3      (1u << 5)
#define ILF_FEAT_SSSE3     (1u << 6)
#define ILF_FEAT_SSE41     (1u << 7)
#define ILF_FEAT_SSE42     (1u << 8)
#define ILF_FEAT_XSAVE     (1u << 9)
#define ILF_FEAT_AVX       (1u << 10)
#define ILF_FEAT_FMA       (1u << 11)
#define ILF_FEAT_AVX2      (1u << 12)
#define ILF_FEAT_AVX512F   (1u << 13)
#define ILF_FEAT_MMXEXT    (1u << 14)
#define ILF_FEAT_3DNOW     (1u << 15)

/* Per-register-file policy disposition (binary compatible with WINSIMD 1.2) */
typedef enum _ILF_DISPOSITION {
    ILF_DISP_ABSENT = 0,
    ILF_DISP_OS_MANAGED = 1,
    ILF_DISP_DRIVER_ENABLED = 2,
    ILF_DISP_BLOCKED = 3
} ILF_DISPOSITION;

#pragma pack(push, 1)
typedef struct _ILF_CPU_INFO {
    char            vendor[16];
    ILF_U32         max_std_leaf;
    ILF_U32         max_ext_leaf;
    ILF_U32         family;
    ILF_U32         model;
    ILF_U32         stepping;
    ILF_U32         features;

    ILF_U32         cr0;
    ILF_U32         cr4;
    ILF_U64         xcr0;
    ILF_U32         xsave_area_size;

    ILF_DISPOSITION disp_mmx;
    ILF_DISPOSITION disp_sse;
    ILF_DISPOSITION disp_avx;
    ILF_DISPOSITION disp_avx512;

    ILF_U32         cr4_before;
    ILF_U32         cr4_after;
    ILF_U64         xcr0_before;
    ILF_U64         xcr0_after;
    ILF_U32         nproc_applied;
    char            brand[52];
    ILF_U32         has_brand;
    ILF_U32         safe_mode;
} ILF_CPU_INFO;
#pragma pack(pop)

/* NT \\.\WINSIMD DeviceIoControl codes (FILE_DEVICE_UNKNOWN=0x22, METHOD_BUFFERED=0) */
#define ILF_IOCTL_QUERY       ((0x22u << 16) | (0u << 14) | (0x800u << 2) | 0u)
#define ILF_IOCTL_QUERY_GUARD ((0x22u << 16) | (0u << 14) | (0x801u << 2) | 0u)

/* Win9x WINSIMD.VXD DeviceIoControl codes */
#define ILF_IOCTL_GET_STATUS  1u
#define ILF_IOCTL_GET_GUARD   2u

/* Self-test result bitmask */
#define ILF_ST_SSE1           0x01
#define ILF_ST_SSE2           0x02
#define ILF_ST_AVX            0x04
#define ILF_ST_FAIL           0x80000000u

void         ILF_CDECL ilf_detect(ILF_CPU_INFO *ci);
ILF_NTSTATUS ILF_CDECL ilf_apply_policy_ex(ILF_CPU_INFO *ci, int os_saves_xmm, int force_x64_safe);
ILF_NTSTATUS ILF_CDECL ilf_apply_policy(ILF_CPU_INFO *ci);
void         ILF_CDECL ilf_rollback_cpu(const ILF_CPU_INFO *ci);
int          ILF_CDECL ilf_selftest(ILF_CPU_INFO *ci);

#endif /* WINSIMD_ILF_H */
