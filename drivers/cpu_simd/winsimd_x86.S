/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * winsimd_x86.S - 32-bit x86 Ring-0 primitives and IDT #NM / NMI hooks (GAS)
 *
 * Copyright (C) 2025-2026 ages2001 (https://github.com/ages2001/WINSIMD)
 * Copyright (C) 2026 ReBIOS Retro Drivers contributors (GAS port + x2APIC MSR + QEMU SMP hook)
 *
 * Assembles cleanly under both i686-w64-mingw32-gcc (COFF, leading '_') and
 * gcc -m32 (ELF32, no leading '_', with -DWINSIMD_QEMU for bare-metal SMP tests).
 */

#ifdef __ELF__
#  define SYM(x) x
#else
#  define SYM(x) _##x
#endif

    .text

#ifdef WINSIMD_VXD
/* Keep VxD code off LCOD object offset 0 and dispatch VMM control messages */
    .rept 16
    nop
    .endr

    .globl SYM(WinsimdControlProc)
SYM(WinsimdControlProc):
    cmpl    $0x23, %eax             /* W32_DEVICEIOCONTROL */
    je      .Lvxd_dioc
    cmpl    $0x21, %eax             /* Destroy_Thread */
    je      .Lvxd_destroy_thread
    cmpl    $0x01, %eax             /* Device_Init (static boot load) */
    je      .Lvxd_devinit
    cmpl    $0x1B, %eax             /* Sys_Dynamic_Device_Init (VXDLDR load) */
    je      .Lvxd_devinit
    cmpl    $0x1C, %eax             /* Sys_Dynamic_Device_Exit */
    je      .Lvxd_dynexit
    cmpl    $0x06, %eax             /* Sys_Critical_Exit (final real-mode teardown) */
    je      .Lvxd_critexit
    clc
    ret

.Lvxd_critexit:
    pushal
    cld
    call    SYM(vxd_sys_critical_exit)
    popal
    clc
    ret

.Lvxd_devinit:
    pushal
    cld
    call    SYM(vxd_device_init)
    popal
    clc
    ret

.Lvxd_dynexit:
    /* Never allow VXDLDR to unload WINSIMD once loaded (#NM hook safety) */
    stc
    ret

.Lvxd_destroy_thread:
    pushal
    cld
    pushl   %edi                    /* EDI = terminating VMM thread handle */
    call    SYM(cg_thread_exit)
    addl    $4, %esp
    popal
    clc
    ret

.Lvxd_dioc:
    pushl   %ebx
    pushl   %ecx
    pushl   %edx
    pushl   %esi
    pushl   %edi
    pushl   %ebp
    cld
    pushl   %esi                    /* ESI = DIOCPARAMS * */
    call    SYM(vxd_ioctl)
    addl    $4, %esp
    popl    %ebp
    popl    %edi
    popl    %esi
    popl    %edx
    popl    %ecx
    popl    %ebx
    clc
    ret

/* Win9x VMM int 20h service thunks */
    .globl SYM(vxd_get_vmm_version)
SYM(vxd_get_vmm_version):
    pushl   %ecx
    pushl   %edx
    xorl    %eax, %eax
    .byte   0xCD, 0x20
    .long   0x00010000              /* Get_VMM_Version -> AX = major:minor */
    movzwl  %ax, %eax
    popl    %edx
    popl    %ecx
    ret

    .globl SYM(cg_heap_alloc)
SYM(cg_heap_alloc):
    pushl   $0
    pushl   8(%esp)
    .byte   0xCD, 0x20
    .long   0x0001004F              /* _HeapAllocate(nBytes, 0) */
    addl    $8, %esp
    ret

    .globl SYM(vxd_reg_open)
SYM(vxd_reg_open):
    pushl   12(%esp)
    pushl   12(%esp)
    pushl   12(%esp)
    .byte   0xCD, 0x20
    .long   0x00010148              /* _RegOpenKey (service 328) */
    addl    $12, %esp
    ret

    .globl SYM(vxd_reg_close)
SYM(vxd_reg_close):
    pushl   4(%esp)
    .byte   0xCD, 0x20
    .long   0x00010149              /* _RegCloseKey (service 329) */
    addl    $4, %esp
    ret

    .globl SYM(vxd_reg_query_dword)
SYM(vxd_reg_query_dword):
    pushl   %ebp
    movl    %esp, %ebp
    subl    $8, %esp
    movl    $4, -4(%ebp)
    movl    $0, -8(%ebp)
    leal    -4(%ebp), %eax
    pushl   %eax                    /* lpcbData */
    pushl   16(%ebp)                /* lpData */
    leal    -8(%ebp), %eax
    pushl   %eax                    /* lpdwType */
    pushl   $0                      /* lpdwReserved */
    pushl   12(%ebp)                /* lpszValueName */
    pushl   8(%ebp)                 /* hKey */
    .byte   0xCD, 0x20
    .long   0x00010151              /* _RegQueryValueEx (service 337) */
    addl    $24, %esp
    testl   %eax, %eax
    jnz     1f
    cmpl    $4, -4(%ebp)
    je      1f
    movl    $1, %eax
1:
    movl    %ebp, %esp
    popl    %ebp
    ret
#endif /* WINSIMD_VXD */

/* ILF_U32 ilf_has_cpuid(void) */
    .globl SYM(ilf_has_cpuid)
SYM(ilf_has_cpuid):
    pushfl
    pushfl
    popl    %eax
    movl    %eax, %ecx
    xorl    $0x00200000, %eax
    pushl   %eax
    popfl
    pushfl
    popl    %eax
    popfl
    xorl    %ecx, %eax
    andl    $0x00200000, %eax
    shrl    $21, %eax
    ret

/* void ilf_cpuid(ILF_U32 leaf, ILF_U32 subleaf, ILF_U32 out[4]) */
    .globl SYM(ilf_cpuid)
SYM(ilf_cpuid):
    pushl   %ebp
    movl    %esp, %ebp
    pushl   %ebx
    pushl   %edi
    movl    8(%ebp), %eax
    movl    12(%ebp), %ecx
    cpuid
    movl    16(%ebp), %edi
    movl    %eax, 0(%edi)
    movl    %ebx, 4(%edi)
    movl    %ecx, 8(%edi)
    movl    %edx, 12(%edi)
    popl    %edi
    popl    %ebx
    popl    %ebp
    ret

/* ILF_U32 ilf_read_cr0(void) */
    .globl SYM(ilf_read_cr0)
SYM(ilf_read_cr0):
    movl    %cr0, %eax
    ret

/* ILF_U32 ilf_read_cr4(void) */
    .globl SYM(ilf_read_cr4)
SYM(ilf_read_cr4):
    movl    %cr4, %eax
    ret

/* void ilf_write_cr4(ILF_U32 v) */
    .globl SYM(ilf_write_cr4)
SYM(ilf_write_cr4):
    movl    4(%esp), %eax
    movl    %eax, %cr4
    ret

/* ILF_U64 ilf_xgetbv(ILF_U32 idx) */
    .globl SYM(ilf_xgetbv)
SYM(ilf_xgetbv):
    movl    4(%esp), %ecx
    xgetbv
    ret

/* void ilf_xsetbv(ILF_U32 idx, ILF_U64 val) */
    .globl SYM(ilf_xsetbv)
SYM(ilf_xsetbv):
    movl    4(%esp), %ecx
    movl    8(%esp), %eax
    movl    12(%esp), %edx
    xsetbv
    ret

/* void ilf_fxsave(void *area) */
    .globl SYM(ilf_fxsave)
SYM(ilf_fxsave):
    movl    4(%esp), %eax
    fxsave  (%eax)
    ret

/* void ilf_fxrstor(void *area) */
    .globl SYM(ilf_fxrstor)
SYM(ilf_fxrstor):
    movl    4(%esp), %eax
    fxrstor (%eax)
    ret

/* void ilf_xsave(void *area, ILF_U64 mask) */
    .globl SYM(ilf_xsave)
SYM(ilf_xsave):
    movl    4(%esp), %ecx
    movl    8(%esp), %eax
    movl    12(%esp), %edx
    xsave   (%ecx)
    ret

/* void ilf_xrstor(void *area, ILF_U64 mask) */
    .globl SYM(ilf_xrstor)
SYM(ilf_xrstor):
    movl    4(%esp), %ecx
    movl    8(%esp), %eax
    movl    12(%esp), %edx
    xrstor  (%ecx)
    ret

/* ILF_UPTR ilf_save_irq(void) */
    .globl SYM(ilf_save_irq)
SYM(ilf_save_irq):
    pushfl
    popl    %eax
    cli
    ret

/* void ilf_restore_irq(ILF_UPTR flags) */
    .globl SYM(ilf_restore_irq)
SYM(ilf_restore_irq):
    movl    4(%esp), %eax
    pushl   %eax
    popfl
    ret

/* void ilf_emms(void) */
    .globl SYM(ilf_emms)
SYM(ilf_emms):
    emms
    ret

/* ---- Self-test SIMD probes ---- */

    .globl SYM(ilf_test_sse1)
SYM(ilf_test_sse1):
    xorps    %xmm0, %xmm0
    cmpeqps  %xmm0, %xmm0
    movmskps %xmm0, %eax
    ret

    .globl SYM(ilf_test_sse2)
SYM(ilf_test_sse2):
    pcmpeqd  %xmm0, %xmm0
    movd     %xmm0, %eax
    ret

    .globl SYM(ilf_test_avx)
SYM(ilf_test_avx):
    vxorps    %ymm0, %ymm0, %ymm0
    vcmpeqps  %ymm0, %ymm0, %ymm0
    vmovmskps %ymm0, %eax
    vzeroupper
    ret

/* ---- Context-guard CPU / MSR / CR0 / IDT helpers ---- */

    .globl SYM(cg_cpu_index)
SYM(cg_cpu_index):
    pushl   %ebx
    movl    $1, %eax
    cpuid
    shrl    $24, %ebx
    movzbl  SYM(cg_apic_index)(%ebx), %eax
    popl    %ebx
    ret

    .globl SYM(cg_apic_id_now)
SYM(cg_apic_id_now):
    pushl   %ebx
    movl    $1, %eax
    cpuid
    movl    %ebx, %eax
    shrl    $24, %eax
    popl    %ebx
    ret

    .globl SYM(cg_rdmsr)
SYM(cg_rdmsr):
    movl    4(%esp), %ecx
    rdmsr
    movl    8(%esp), %ecx
    testl   %ecx, %ecx
    jz      1f
    movl    %edx, (%ecx)
1:
    ret

    .globl SYM(cg_wrmsr)
SYM(cg_wrmsr):
    movl    4(%esp), %ecx
    movl    8(%esp), %eax
    movl    12(%esp), %edx
    wrmsr
    ret

    .globl SYM(cg_clts)
SYM(cg_clts):
    movl    %cr0, %eax
    movl    %eax, %edx
    andl    $0xFFFFFFF3, %edx
    movl    %edx, %cr0
    ret

    .globl SYM(cg_set_cr0)
SYM(cg_set_cr0):
    movl    4(%esp), %eax
    movl    %eax, %cr0
    ret

    .globl SYM(cg_idt_read8)
SYM(cg_idt_read8):
    subl    $8, %esp
    sidt    2(%esp)
    movl    4(%esp), %ecx
    addl    $8, %esp
    movl    4(%esp), %eax
    leal    (%ecx,%eax,8), %ecx
    movl    8(%esp), %edx
    movl    0(%ecx), %eax
    movl    %eax, 0(%edx)
    movl    4(%ecx), %eax
    movl    %eax, 4(%edx)
    ret

    .globl SYM(cg_idt_write8)
SYM(cg_idt_write8):
    pushl   %ebx
    pushfl
    cli
    subl    $8, %esp
    sidt    2(%esp)
    movl    4(%esp), %ecx
    addl    $8, %esp
    movl    12(%esp), %eax
    leal    (%ecx,%eax,8), %ecx
    movl    %cr0, %ebx
    pushl   %ebx
    andl    $0xFFFEFFFF, %ebx
    movl    %ebx, %cr0
    movl    20(%esp), %eax
    movl    %eax, 0(%ecx)
    movl    24(%esp), %eax
    movl    %eax, 4(%ecx)
    popl    %ebx
    movl    %ebx, %cr0
    popfl
    popl    %ebx
    ret

    .globl SYM(cg_idt_gate)
SYM(cg_idt_gate):
    subl    $8, %esp
    sidt    2(%esp)
    movl    4(%esp), %ecx
    addl    $8, %esp
    movl    4(%esp), %eax
    leal    (%ecx,%eax,8), %ecx
    movzwl  0(%ecx), %eax
    movzwl  6(%ecx), %edx
    shll    $16, %edx
    orl     %edx, %eax
    movl    8(%esp), %edx
    movl    %eax, (%edx)
    movzbl  5(%ecx), %eax
    ret

    .globl SYM(cg_idt_set)
SYM(cg_idt_set):
    pushl   %ebx
    pushfl
    cli
    subl    $8, %esp
    sidt    2(%esp)
    movl    4(%esp), %ecx
    addl    $8, %esp
    movl    12(%esp), %eax
    leal    (%ecx,%eax,8), %ecx
    movl    16(%esp), %edx
    movl    %cr0, %ebx
    pushl   %ebx
    andl    $0xFFFEFFFF, %ebx
    movl    %ebx, %cr0
    movw    %dx, 0(%ecx)
    shrl    $16, %edx
    movw    %dx, 6(%ecx)
    popl    %ebx
    movl    %ebx, %cr0
    popfl
    popl    %ebx
    ret

/* ---- SIMD Register Save / Restore (64-byte aligned area) ---- */

    .globl SYM(cg_save)
SYM(cg_save):
    movl    4(%esp), %ecx
    cmpl    $0, SYM(cg_use_xsave)
    je      1f
    movl    SYM(cg_mask_lo), %eax
    movl    SYM(cg_mask_hi), %edx
    xsave   (%ecx)
    ret
1:
    movaps  %xmm0, 0(%ecx)
    movaps  %xmm1, 16(%ecx)
    movaps  %xmm2, 32(%ecx)
    movaps  %xmm3, 48(%ecx)
    movaps  %xmm4, 64(%ecx)
    movaps  %xmm5, 80(%ecx)
    movaps  %xmm6, 96(%ecx)
    movaps  %xmm7, 112(%ecx)
    stmxcsr 128(%ecx)
    ret

    .globl SYM(cg_restore)
SYM(cg_restore):
    movl    4(%esp), %ecx
    cmpl    $0, SYM(cg_use_xsave)
    je      1f
    movl    SYM(cg_mask_lo), %eax
    movl    SYM(cg_mask_hi), %edx
    xrstor  (%ecx)
    ret
1:
    movaps  0(%ecx), %xmm0
    movaps  16(%ecx), %xmm1
    movaps  32(%ecx), %xmm2
    movaps  48(%ecx), %xmm3
    movaps  64(%ecx), %xmm4
    movaps  80(%ecx), %xmm5
    movaps  96(%ecx), %xmm6
    movaps  112(%ecx), %xmm7
    ldmxcsr 128(%ecx)
    ret

/* ---- IDT Vector 7 (#NM) and Vector 2 (NMI) Hooks ---- */

    .globl SYM(cg_current_thread)
SYM(cg_current_thread):
#ifdef WINSIMD_QEMU
    call    SYM(cg_cpu_index)
    movl    SYM(cg_qemu_cur_thread)(,%eax,4), %eax
    ret
#elif defined(WINSIMD_VXD)
    pushl   %edi
    .byte   0xCD, 0x20
    .long   0x00010108              /* VMMCall Get_Cur_Thread_Handle -> EDI */
    movl    %edi, %eax
    popl    %edi
    ret
#else
    movl    %fs:0x20, %eax
    movl    4(%eax), %eax
    ret
#endif

    .globl SYM(cg_nm_hook)
SYM(cg_nm_hook):
    cmpl    $0, %cs:SYM(cg_armed)
    je      .Lnm_chain
    pushl   %ds
    pushl   %es
#ifndef WINSIMD_VXD
    pushl   %fs
#endif
    pushal
    pushfl
    cli
    movw    %ss, %ax
    movw    %ax, %ds
    movw    %ax, %es
#if !defined(WINSIMD_QEMU) && !defined(WINSIMD_VXD)
    movw    $0x30, %ax
    movw    %ax, %fs
#endif
    cld
    movl    %cr0, %ebx
    movl    %ebx, %eax
    andl    $0xFFFFFFF3, %eax
    movl    %eax, %cr0
    call    SYM(cg_current_thread)
    pushl   %eax
    call    SYM(cg_on_nm)
    addl    $4, %esp
    movl    %ebx, %cr0
    popfl
    popal
#ifndef WINSIMD_VXD
    popl    %fs
#endif
    popl    %es
    popl    %ds
.Lnm_chain:
    jmp     *%cs:SYM(cg_orig_nm)

#ifndef WINSIMD_VXD
    .globl SYM(cg_nmi_hook)
SYM(cg_nmi_hook):
    pushl   %ds
    pushl   %es
    pushl   %fs
    pushal
    movw    %ss, %ax
    movw    %ax, %ds
    movw    %ax, %es
#ifndef WINSIMD_QEMU
    movw    $0x30, %ax
    movw    %ax, %fs
#endif
    cld
    call    SYM(cg_on_nmi)
    testl   %eax, %eax
    popal
    popl    %fs
    popl    %es
    popl    %ds
    jz      .Lnmi_chain
    iretl
.Lnmi_chain:
    ljmp    *%cs:SYM(cg_orig_nmi_far)
#endif /* !WINSIMD_VXD */

#ifdef WINSIMD_VXD
    .data
    .balign 16
    .globl SYM(WINSIMD_DDB)
SYM(WINSIMD_DDB):
    .long   0                       /* DDB_Next */
    .word   0x0400                  /* DDB_SDK_Version */
    .word   0                       /* DDB_Req_Device_Number */
    .byte   1, 2                    /* DDB_Dev_Major/Minor_Version */
    .word   0                       /* DDB_Flags */
    .ascii  "WINSIMD "              /* DDB_Name (8 bytes) */
    .long   0x80000000              /* DDB_Init_Order */
    .long   SYM(WinsimdControlProc) /* DDB_Control_Proc */
    .long   0                       /* DDB_V86_API_Proc */
    .long   0                       /* DDB_PM_API_Proc */
    .long   0                       /* DDB_V86_API_CSIP */
    .long   0                       /* DDB_PM_API_CSIP */
    .long   0                       /* DDB_Reference_Data */
    .long   0                       /* DDB_Service_Table_Ptr */
    .long   0                       /* DDB_Service_Table_Size */
    .long   0                       /* DDB_Win32_Service_Table */
    .ascii  "verP"                  /* DDB_Prev ('Prev') */
    .long   0x50                    /* DDB_Size */
    .ascii  "1vsR"                  /* DDB_Reserved1 */
    .ascii  "2vsR"                  /* DDB_Reserved2 */
    .ascii  "3vsR"                  /* DDB_Reserved3 */
#endif
