/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * winsimd_x64.S - 64-bit AMD64 Ring-0 primitives for XP x64 (Microsoft x64 ABI)
 *
 * Copyright (C) 2025-2026 ages2001 (https://github.com/ages2001/WINSIMD)
 * Copyright (C) 2026 ReBIOS Retro Drivers contributors
 *
 * On Windows XP x64, XMM0-15 + MXCSR are natively saved by SwapContext and
 * CR4.OSXSAVE is kept 0 (100% PatchGuard-safe, zero unguarded AVX corruption).
 */

    .text

/* ILF_U32 ilf_has_cpuid(void) - always 1 on AMD64 */
    .globl ilf_has_cpuid
ilf_has_cpuid:
    movl    $1, %eax
    ret

/* void ilf_cpuid(ILF_U32 leaf [ecx], ILF_U32 subleaf [edx], ILF_U32 out[4] [r8]) */
    .globl ilf_cpuid
ilf_cpuid:
    pushq   %rbx
    movl    %ecx, %eax
    movl    %edx, %ecx
    cpuid
    movl    %eax, 0(%r8)
    movl    %ebx, 4(%r8)
    movl    %ecx, 8(%r8)
    movl    %edx, 12(%r8)
    popq    %rbx
    ret

/* ILF_U32 ilf_read_cr0(void) */
    .globl ilf_read_cr0
ilf_read_cr0:
    movq    %cr0, %rax
    ret

/* ILF_U32 ilf_read_cr4(void) */
    .globl ilf_read_cr4
ilf_read_cr4:
    movq    %cr4, %rax
    ret

/* void ilf_write_cr4(ILF_U32 v [ecx]) */
    .globl ilf_write_cr4
ilf_write_cr4:
    movl    %ecx, %eax
    movq    %rax, %cr4
    ret

/* ILF_U64 ilf_xgetbv(ILF_U32 idx [ecx]) */
    .globl ilf_xgetbv
ilf_xgetbv:
    xgetbv
    shlq    $32, %rdx
    orq     %rdx, %rax
    ret

/* void ilf_xsetbv(ILF_U32 idx [ecx], ILF_U64 val [rdx]) */
    .globl ilf_xsetbv
ilf_xsetbv:
    movl    %edx, %eax
    shrq    $32, %rdx
    xsetbv
    ret

/* void ilf_fxsave(void *area [rcx]) */
    .globl ilf_fxsave
ilf_fxsave:
    fxsave  (%rcx)
    ret

/* void ilf_fxrstor(void *area [rcx]) */
    .globl ilf_fxrstor
ilf_fxrstor:
    fxrstor (%rcx)
    ret

/* void ilf_xsave(void *area [rcx], ILF_U64 mask [rdx]) */
    .globl ilf_xsave
ilf_xsave:
    movl    %edx, %eax
    shrq    $32, %rdx
    xsave   (%rcx)
    ret

/* void ilf_xrstor(void *area [rcx], ILF_U64 mask [rdx]) */
    .globl ilf_xrstor
ilf_xrstor:
    movl    %edx, %eax
    shrq    $32, %rdx
    xrstor  (%rcx)
    ret

/* ILF_UPTR ilf_save_irq(void) */
    .globl ilf_save_irq
ilf_save_irq:
    pushfq
    popq    %rax
    cli
    ret

/* void ilf_restore_irq(ILF_UPTR flags [rcx]) */
    .globl ilf_restore_irq
ilf_restore_irq:
    pushq   %rcx
    popfq
    ret

/* void ilf_emms(void) */
    .globl ilf_emms
ilf_emms:
    emms
    ret

/* ILF_U32 cg_clts(void) */
    .globl cg_clts
cg_clts:
    movq    %cr0, %rax
    movq    %rax, %rdx
    andq    $0xFFFFFFFFFFFFFFF3, %rdx
    movq    %rdx, %cr0
    ret

/* void cg_set_cr0(ILF_U32 v [ecx]) */
    .globl cg_set_cr0
cg_set_cr0:
    movq    %cr0, %rax
    shrq    $32, %rax
    shlq    $32, %rax
    movl    %ecx, %edx
    orq     %rdx, %rax
    movq    %rax, %cr0
    ret

/* Self-test SSE1 / SSE2 probes */
    .globl ilf_test_sse1
ilf_test_sse1:
    xorps    %xmm0, %xmm0
    cmpeqps  %xmm0, %xmm0
    movmskps %xmm0, %eax
    ret

    .globl ilf_test_sse2
ilf_test_sse2:
    pcmpeqd  %xmm0, %xmm0
    movd     %xmm0, %eax
    ret

    .globl ilf_test_avx
ilf_test_avx:
    xorl     %eax, %eax
    ret

/* Stubs for ctxguard.o references (unused at runtime on XP x64) */
    .globl cg_save
cg_save:
    ret

    .globl cg_restore
cg_restore:
    ret

    .globl cg_cpu_index
cg_cpu_index:
    xorl     %eax, %eax
    ret

    .globl cg_wrmsr
cg_wrmsr:
    ret
