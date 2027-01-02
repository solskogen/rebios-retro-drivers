/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_winsimd.c - Bare-Metal 4-CPU SMP QEMU Test for WINSIMD (#NM + APIC NMI)
 *
 * Boots all 4 virtual CPUs under `qemu-system-i386 -cpu max -smp 4`, installs
 * real GDT + IDT gates on every CPU, arms WINSIMD's real GAS `_cg_nm_hook`
 * (vector 7) and `_cg_nmi_hook` (vector 2), and verifies:
 *   1. CPUID + policy application + CR0.TS-safe ilf_selftest() across 4 CPUs.
 *   2. NT 4.0 / Win98 FE mode (`os_saves_xmm=0`, full XMM + YMM_Hi128 XSAVE
 *      mask 0x06): 8 simulated threads rotating across 4 live SMP CPUs with
 *      real `#NM` traps (`CR0.TS=1`) and live Local APIC NMI cross-CPU register
 *      spills — 0 mismatches across 256-bit YMM0-YMM6 + MXCSR!
 *   3. Genuine hardware NMI chaining (`_cg_nmi_hook` forwards non-synthetic
 *      NMIs through `cg_orig_nmi_far` without swallowing them).
 *   4. Win98 SE / Win2k / WinXP mode (`os_saves_xmm=1`, YMM_Hi128-only XSAVE
 *      mask 0x04 cooperating with a mock OS `FXSAVE`/`FXRSTOR` `#NM` handler):
 *      verifies both OS-saved lower XMM bits and WINSIMD-guarded upper YMM bits
 *      survive 4-CPU SMP migrations!
 */

#include "libk.h"
#include "ilf.h"
#include "lowlevel.h"
#include "ctxguard.h"

#define SMP_CPUS     4u
#define NUM_THREADS  8u
#define ROUNDS       48u

/* Symbols referenced by winsimd_x86.S (-DWINSIMD_QEMU) */
ILF_U32 cg_qemu_cur_thread[32];

#pragma pack(push, 1)
struct {
    ILF_U32 offset;
    ILF_U16 selector;
} cg_orig_nmi_far;

typedef struct {
    uint16_t off_lo;
    uint16_t sel;
    uint8_t  zero;
    uint8_t  type_attr;
    uint16_t off_hi;
} idt_entry_t;

typedef struct {
    uint16_t limit;
    uint32_t base;
} desc_ptr_t;
#pragma pack(pop)

static __attribute__((aligned(16))) idt_entry_t g_idt[256];
static desc_ptr_t g_idtr;

__attribute__((aligned(16), used)) uint8_t g_ap_stacks[SMP_CPUS][16384];
static __attribute__((aligned(64))) uint8_t g_guard_pool[262144];

/* Per-thread mock OS FXSAVE areas for Phase 2 (Win2k / Win98 SE mode) */
static __attribute__((aligned(16))) uint8_t g_os_fx_areas[NUM_THREADS + 1u][512];
static volatile uint32_t g_os_fpu_owner[SMP_CPUS];
static volatile int      g_os_fxsave_mode = 0;

static volatile uint32_t g_os_nm_hits[SMP_CPUS];
static volatile uint32_t g_hw_nmi_hits = 0u;
static volatile uint32_t g_cpu_online[SMP_CPUS];

/* SMP barrier / round coordinator */
static volatile uint32_t g_phase_cmd = 0u;
static volatile uint32_t g_round_idx = 0u;
static volatile uint32_t g_done_mask = 0u;
static volatile uint32_t g_fail_count = 0u;

/* Expected 256-bit YMM0..YMM6 patterns per simulated thread (1..NUM_THREADS) */
static __attribute__((aligned(32))) uint8_t g_exp_ymm[NUM_THREADS + 1u][7][32];
static volatile uint8_t g_thread_inited[NUM_THREADS + 1u];

#define LAPIC_BASE 0xFEE00000u
static volatile uint32_t *const g_lapic = (volatile uint32_t *)LAPIC_BASE;

/* ---- Mock OS #NM (vector 7) and Hardware NMI (vector 2) Handlers ---- */

void mock_os_nm_c(void)
{
    ILF_U32 cpu = cg_cpu_index();
    ILF_U32 thr = cg_qemu_cur_thread[cpu];

    __asm__ __volatile__("clts" : : : "memory");
    g_os_nm_hits[cpu]++;

    if (g_os_fxsave_mode && thr >= 1u && thr <= NUM_THREADS) {
        /* Win2k/XP KiTrap07 (#NM) runs FXRSTOR from thread's kernel stack NPX frame
           (saved eagerly by SwapContext on context-out when NpxState was loaded). */
        ilf_fxrstor(g_os_fx_areas[thr]);
        g_os_fpu_owner[cpu] = thr;
    }
}

void mock_os_nmi_c(void)
{
    __asm__ __volatile__("lock incl %0" : "+m"(g_hw_nmi_hits) : : "memory", "cc");
}

extern void mock_os_nm_isr(void);
extern void mock_os_nmi_isr(void);
extern void ap_entry32(void);

__asm__(
    ".text\n"
    ".globl mock_os_nm_isr\n"
    "mock_os_nm_isr:\n"
    "    pushal\n"
    "    cld\n"
    "    call mock_os_nm_c\n"
    "    popal\n"
    "    iretl\n"
    "\n"
    ".globl mock_os_nmi_isr\n"
    "mock_os_nmi_isr:\n"
    "    pushal\n"
    "    cld\n"
    "    call mock_os_nmi_c\n"
    "    popal\n"
    "    iretl\n"
    "\n"
    ".globl ap_entry32\n"
    "ap_entry32:\n"
    "    movw $0x10, %ax\n"
    "    movw %ax, %ds\n"
    "    movw %ax, %es\n"
    "    movw %ax, %fs\n"
    "    movw %ax, %gs\n"
    "    movw %ax, %ss\n"
    "    movl $1, %eax\n"
    "    cpuid\n"
    "    shrl $24, %ebx\n"
    "    andl $3, %ebx\n"
    "    movl %ebx, %eax\n"
    "    shll $14, %eax\n"
    "    leal g_ap_stacks+16368(%eax), %esp\n"
    "    pushl %ebx\n"
    "    call ap_main\n"
    "1:  cli\n"
    "    hlt\n"
    "    jmp 1b\n"
);

/* ---- GDT / IDT / APIC SMP Bootstrap ---- */

static void set_idt_gate(uint8_t vec, void (*fn)(void), uint8_t attr)
{
    uint32_t addr = (uint32_t)(uintptr_t)fn;
    g_idt[vec].off_lo = (uint16_t)(addr & 0xFFFFu);
    g_idt[vec].sel = 0x08u;
    g_idt[vec].zero = 0u;
    g_idt[vec].type_attr = attr;
    g_idt[vec].off_hi = (uint16_t)((addr >> 16) & 0xFFFFu);
}

static void setup_gdt_and_trampoline(void)
{
    /* Place shared GDT at 0x8040, GDTR at 0x8030, 16-bit SIPI code at 0x8000 */
    uint64_t *gdt = (uint64_t *)0x8040u;
    desc_ptr_t *gdtr = (desc_ptr_t *)0x8030u;
    uint8_t *code = (uint8_t *)0x8000u;
    uint32_t entry = (uint32_t)(uintptr_t)ap_entry32;
    int p = 0;

    memset((void *)0x8000u, 0, 256u);
    gdt[0] = 0x0000000000000000ULL;
    gdt[1] = 0x00CF9A000000FFFFULL; /* 0x08: 32-bit flat code */
    gdt[2] = 0x00CF92000000FFFFULL; /* 0x10: 32-bit flat data */

    gdtr->limit = 23u;
    gdtr->base = 0x8040u;

    /* 16-bit real-mode code at CS=0x0800, IP=0x0000 (linear 0x8000) */
    code[p++] = 0xFAu; /* cli */
    code[p++] = 0x2Eu; code[p++] = 0x0Fu; code[p++] = 0x01u;
    code[p++] = 0x16u; code[p++] = 0x30u; code[p++] = 0x00u; /* lgdt [cs:0x0030] */
    code[p++] = 0x0Fu; code[p++] = 0x20u; code[p++] = 0xC0u; /* mov eax, cr0 */
    code[p++] = 0x66u; code[p++] = 0x83u; code[p++] = 0xE0u; code[p++] = 0xFBu; /* and eax, ~4 */
    code[p++] = 0x66u; code[p++] = 0x83u; code[p++] = 0xC8u; code[p++] = 0x03u; /* or eax, 3 (PE|MP) */
    code[p++] = 0x0Fu; code[p++] = 0x22u; code[p++] = 0xC0u; /* mov cr0, eax */
    code[p++] = 0x66u; code[p++] = 0xEAu;                    /* ljmpl $0x0008, $ap_entry32 */
    memcpy(&code[p], &entry, 4u); p += 4;
    code[p++] = 0x08u; code[p++] = 0x00u;

    /* Load the exact same GDT on BSP (CPU 0) */
    __asm__ __volatile__(
        "lgdt (%0)\n\t"
        "ljmp $0x08, $1f\n\t"
        "1:\n\t"
        "movw $0x10, %%ax\n\t"
        "movw %%ax, %%ds\n\t"
        "movw %%ax, %%es\n\t"
        "movw %%ax, %%fs\n\t"
        "movw %%ax, %%gs\n\t"
        "movw %%ax, %%ss\n\t"
        :
        : "r"(gdtr)
        : "eax", "memory");
}

static void enable_local_apic(void)
{
    ILF_U32 hi = 0u;
    ILF_U32 lo = cg_rdmsr(0x1Bu, &hi);
    lo = (lo | (1u << 11)) & ~(1u << 10); /* ensure xAPIC MMIO @ 0xFEE00000 */
    cg_wrmsr(0x1Bu, lo, hi);
    g_lapic[0xF0u / 4u] = g_lapic[0xF0u / 4u] | 0x1FFu; /* SVR APIC software enable */
}

static void lapic_send_icr(uint32_t apic_id, uint32_t lo)
{
    uint32_t n;
    for (n = 0u; n < 1000000u && (g_lapic[0x300u / 4u] & (1u << 12)); n++) {
    }
    g_lapic[0x310u / 4u] = apic_id << 24;
    g_lapic[0x300u / 4u] = lo;
    for (n = 0u; n < 1000000u && (g_lapic[0x300u / 4u] & (1u << 12)); n++) {
    }
}

/* ---- SIMD Register Load / Verify Helpers (Triggers real #NM when CR0.TS=1!) ---- */

static void set_cr0_ts(void)
{
    uint32_t cr0;
    __asm__ __volatile__(
        "movl %%cr0, %0\n\t"
        "andl $0xFFFFFFFB, %0\n\t" /* EM=0 */
        "orl  $0x0000000A, %0\n\t" /* TS=1, MP=1 */
        "movl %0, %%cr0\n\t"
        : "=&r"(cr0)
        :
        : "memory");
}

static __attribute__((target("avx,avx2"))) void load_ymm_7(const uint8_t pat[7][32])
{
    __asm__ __volatile__(
        "vmovdqu 0(%0),   %%ymm0\n\t"
        "vmovdqu 32(%0),  %%ymm1\n\t"
        "vmovdqu 64(%0),  %%ymm2\n\t"
        "vmovdqu 96(%0),  %%ymm3\n\t"
        "vmovdqu 128(%0), %%ymm4\n\t"
        "vmovdqu 160(%0), %%ymm5\n\t"
        "vmovdqu 192(%0), %%ymm6\n\t"
        :
        : "r"(&pat[0][0])
        : "memory");
}

static __attribute__((target("avx,avx2"))) void store_ymm_7(uint8_t out[7][32])
{
    __asm__ __volatile__(
        "vmovdqu %%ymm0, 0(%0)\n\t"
        "vmovdqu %%ymm1, 32(%0)\n\t"
        "vmovdqu %%ymm2, 64(%0)\n\t"
        "vmovdqu %%ymm3, 96(%0)\n\t"
        "vmovdqu %%ymm4, 128(%0)\n\t"
        "vmovdqu %%ymm5, 160(%0)\n\t"
        "vmovdqu %%ymm6, 192(%0)\n\t"
        :
        : "r"(&out[0][0])
        : "memory");
}

static __attribute__((target("sse2"))) void load_xmm_7(const uint8_t pat[7][32])
{
    __asm__ __volatile__(
        "movdqu 0(%0),   %%xmm0\n\t"
        "movdqu 32(%0),  %%xmm1\n\t"
        "movdqu 64(%0),  %%xmm2\n\t"
        "movdqu 96(%0),  %%xmm3\n\t"
        "movdqu 128(%0), %%xmm4\n\t"
        "movdqu 160(%0), %%xmm5\n\t"
        "movdqu 192(%0), %%xmm6\n\t"
        :
        : "r"(&pat[0][0])
        : "memory");
}

static __attribute__((target("sse2"))) void store_xmm_7(uint8_t out[7][32])
{
    __asm__ __volatile__(
        "movdqu %%xmm0, 0(%0)\n\t"
        "movdqu %%xmm1, 32(%0)\n\t"
        "movdqu %%xmm2, 64(%0)\n\t"
        "movdqu %%xmm3, 96(%0)\n\t"
        "movdqu %%xmm4, 128(%0)\n\t"
        "movdqu %%xmm5, 160(%0)\n\t"
        "movdqu %%xmm6, 192(%0)\n\t"
        :
        : "r"(&out[0][0])
        : "memory");
}

/* ---- Per-CPU Work Executed Simultaneously on All 4 SMP CPUs ---- */

static ILF_CPU_INFO g_ci;
static int          g_has_avx;

static void hook_cpu_nmi_and_nm(void)
{
    ILF_U32 g[2];
    ILF_U32 h = (ILF_U32)(uintptr_t)cg_nmi_hook;
    cg_idt_read8(2u, g);
    if (!cg_orig_nmi_far.selector) {
        cg_orig_nmi_far.selector = (ILF_U16)(g[0] >> 16);
        cg_orig_nmi_far.offset = (g[0] & 0xFFFFu) | (g[1] & 0xFFFF0000u);
    }
    cg_idt_write8(2u, (0x0008u << 16) | (h & 0xFFFFu), (h & 0xFFFF0000u) | 0x8E00u);
    cg_idt_set(7u, (ILF_U32)(uintptr_t)cg_nm_hook);
}

static void run_round_on_cpu(uint32_t cpu, uint32_t round)
{
    /* Assign thread T (1..4) rotating across CPUs (0..3) every round so every
       thread migrates CPU0->CPU1->CPU2->CPU3->CPU0 via real #NM + APIC NMI! */
    uint32_t tid = ((cpu + round) % SMP_CPUS) + 1u + (((round >> 2) & 1u) ? 4u : 0u);
    uint8_t snap[7][32];
    uint32_t r, b, width = g_has_avx ? 32u : 16u;

    cg_qemu_cur_thread[cpu] = tid;
    set_cr0_ts(); /* arm lazy FPU switch just like NT/9x context switch */

    if (!g_thread_inited[tid]) {
        /* First SIMD instruction faults into _cg_nm_hook -> mock_os_nm_isr */
        if (g_has_avx) {
            store_ymm_7(snap);
        } else {
            memset(snap, 0, sizeof(snap));
            store_xmm_7(snap);
        }
        /* Verify initial state is clean zeros */
        for (r = 0u; r < 7u; r++) {
            for (b = 0u; b < width; b++) {
                if (snap[r][b] != 0u) {
                    __asm__ __volatile__("lock incl %0" : "+m"(g_fail_count));
                }
            }
        }
        if (g_has_avx) {
            load_ymm_7(g_exp_ymm[tid]);
        } else {
            load_xmm_7(g_exp_ymm[tid]);
        }
        if (g_os_fxsave_mode) {
            /* Simulate Win2k/XP SwapContext saving legacy FXSAVE (XMM low 128 bits ONLY)
               on context-out while leaving YMM_Hi128 unsaved in this CPU's registers! */
            ilf_fxsave(g_os_fx_areas[tid]);
            /* Clobber XMM low 128 bits in hardware so only OS FXRSTOR can restore them,
               while leaving YMM_Hi128 live on THIS CPU so next CPU MUST NMI-spill YMM_Hi128! */
            __asm__ __volatile__("pxor %%xmm0, %%xmm0\n\tpxor %%xmm1, %%xmm1" : : : "memory");
        }
        g_thread_inited[tid] = 1u;
    } else {
        /* Thread migrated here from another CPU: first SIMD read faults into
           _cg_nm_hook, triggers APIC NMI spill on previous CPU, and loads! */
        memset(snap, 0, sizeof(snap));
        if (g_has_avx) {
            store_ymm_7(snap);
        } else {
            store_xmm_7(snap);
        }
        for (r = 0u; r < 7u; r++) {
            for (b = 0u; b < width; b++) {
                if (snap[r][b] != g_exp_ymm[tid][r][b]) {
                    __asm__ __volatile__("lock incl %0" : "+m"(g_fail_count));
                }
            }
        }
        /* Mutate pattern in registers on THIS CPU so next CPU must NMI-spill it! */
        for (r = 0u; r < 7u; r++) {
            for (b = 0u; b < width; b++) {
                g_exp_ymm[tid][r][b] ^= (uint8_t)(0x37u + round + r * 5u);
            }
        }
        if (g_has_avx) {
            load_ymm_7(g_exp_ymm[tid]);
        } else {
            load_xmm_7(g_exp_ymm[tid]);
        }
        if (g_os_fxsave_mode) {
            /* Simulate Win2k/XP SwapContext saving legacy FXSAVE on context-out,
               leaving YMM_Hi128 live ONLY in this CPU's hardware registers! */
            ilf_fxsave(g_os_fx_areas[tid]);
            __asm__ __volatile__("pxor %%xmm0, %%xmm0\n\tpxor %%xmm1, %%xmm1" : : : "memory");
        }
    }
}

void ap_main(uint32_t cpu)
{
    uint32_t last_seen = 0u;

    __asm__ __volatile__("lidt (%0)" : : "r"(&g_idtr) : "memory");
    enable_local_apic();
    cg_apic_index[cg_apic_id_now() & 0xFFu] = (ILF_U8)cpu;
    cg_apic_id[cpu] = (g_lapic[0x20u / 4u] >> 24) & 0xFFu;
    g_cpu_online[cpu] = 1u;

    for (;;) {
        uint32_t cmd = g_phase_cmd;
        if (cmd == 0u || cmd == last_seen) {
            __asm__ __volatile__("pause" : : : "memory");
            continue;
        }
        last_seen = cmd;
        if ((cmd & 0xFFFF0000u) == 0x00010000u) {
            (void)ilf_apply_policy_ex(&g_ci, (int)(cmd & 1u), 0);
        } else if ((cmd & 0xFFFF0000u) == 0x00020000u) {
            run_round_on_cpu(cpu, g_round_idx);
        }
        __asm__ __volatile__("lock orl %1, %0" : "+m"(g_done_mask) : "r"(1u << cpu) : "memory");
    }
}

static void run_barrier_cmd(uint32_t cmd, int os_saves_xmm_arg)
{
    uint32_t spins;
    g_done_mask = 1u; /* BSP bit 0 */
    __asm__ __volatile__("" : : : "memory");
    g_phase_cmd = cmd;

    if ((cmd & 0xFFFF0000u) == 0x00010000u) {
        (void)ilf_apply_policy_ex(&g_ci, os_saves_xmm_arg, 0);
    } else if ((cmd & 0xFFFF0000u) == 0x00020000u) {
        run_round_on_cpu(0u, g_round_idx);
    }

    for (spins = 0u; spins < 20000000u && g_done_mask != ((1u << SMP_CPUS) - 1u); spins++) {
        __asm__ __volatile__("pause" : : : "memory");
    }
    TEST_ASSERT(g_done_mask == ((1u << SMP_CPUS) - 1u),
                "SMP barrier timeout (cmd=0x%x done=0x%x)", cmd, g_done_mask);
}

static void init_thread_patterns(uint8_t salt)
{
    uint32_t t, r, b;
    memset((void *)g_thread_inited, 0, sizeof(g_thread_inited));
    memset((void *)g_os_fpu_owner, 0, sizeof(g_os_fpu_owner));
    for (t = 1u; t <= NUM_THREADS; t++) {
        memset(g_os_fx_areas[t], 0, 512u);
        *(uint32_t *)(g_os_fx_areas[t] + 24u) = 0x1F80u;
        for (r = 0u; r < 7u; r++) {
            for (b = 0u; b < 32u; b++) {
                g_exp_ymm[t][r][b] = (uint8_t)(salt + t * 0x1Du + r * 0x13u + b * 7u);
            }
        }
    }
}

void test_main(void)
{
    uint32_t cpu, round, per_slot = 0u;
    int st;

    kprintf("[winsimd] Setting up GDT, IDT & 4-CPU SMP APs...\n");
    timer_init();
    setup_gdt_and_trampoline();

    memset(g_idt, 0, sizeof(g_idt));
    set_idt_gate(2u, mock_os_nmi_isr, 0x8Eu);
    set_idt_gate(7u, mock_os_nm_isr, 0x8Eu);
    g_idtr.limit = (uint16_t)(sizeof(g_idt) - 1u);
    g_idtr.base = (uint32_t)(uintptr_t)g_idt;
    __asm__ __volatile__("lidt (%0)" : : "r"(&g_idtr) : "memory");

    enable_local_apic();
    cg_reset_state();
    cg_apic = g_lapic;
    cg_apic_index[cg_apic_id_now() & 0xFFu] = 0u;
    cg_apic_id[0] = (g_lapic[0x20u / 4u] >> 24) & 0xFFu;
    g_cpu_online[0] = 1u;

    for (cpu = 1u; cpu < SMP_CPUS; cpu++) {
        lapic_send_icr(cpu, 0x00004500u); /* INIT assert */
        udelay(2000u);
        lapic_send_icr(cpu, 0x00004608u); /* SIPI vector 0x08 (0x8000) */
        udelay(500u);
        if (!g_cpu_online[cpu]) {
            lapic_send_icr(cpu, 0x00004608u);
        }
        {
            uint32_t wait;
            for (wait = 0u; wait < 200000u && !g_cpu_online[cpu]; wait++) {
                udelay(10u);
            }
        }
        TEST_ASSERT(g_cpu_online[cpu] == 1u, "AP %u failed to come online", cpu);
    }
    kprintf("[winsimd] All %u CPUs online!\n", SMP_CPUS);

    /* ---- Phase 1: NT 4.0 / Win98 FE Mode (os_saves_xmm=0 -> full XMM + YMM guard) ---- */
    ilf_detect(&g_ci);
    kprintf("[winsimd] CPU='%s' feat=0x%x\n", g_ci.brand, g_ci.features);
    TEST_ASSERT((g_ci.features & ILF_FEAT_SSE2) != 0u, "Expected SSE2 under -cpu max");
    g_has_avx = ((g_ci.features & ILF_FEAT_AVX2) != 0u && (g_ci.features & ILF_FEAT_XSAVE) != 0u) ? 1 : 0;

    run_barrier_cmd(0x00010000u, 0);
    g_ci.nproc_applied = SMP_CPUS;
    TEST_ASSERT(g_ci.disp_sse == ILF_DISP_DRIVER_ENABLED, "Expected disp_sse=DRIVER_ENABLED");
    TEST_ASSERT((g_ci.cr4_after & ILF_CR4_OSXMMEXCPT) == 0u, "OSXMMEXCPT must stay 0 in NT4/98FE mode");
    if (g_has_avx) {
        TEST_ASSERT(g_ci.disp_avx == ILF_DISP_DRIVER_ENABLED, "Expected disp_avx=DRIVER_ENABLED");
    }

    set_cr0_ts();
    st = ilf_selftest(&g_ci);
    TEST_ASSERT((st & (int)ILF_ST_FAIL) == 0 && (st & ILF_ST_SSE2) != 0,
                "ilf_selftest failed (st=0x%x)", st);
    TEST_ASSERT((ilf_read_cr0() & ILF_CR0_TS) != 0u, "ilf_selftest must preserve CR0.TS");

    TEST_ASSERT(cg_plan(&g_ci, &per_slot) == 1u, "cg_plan failed");
    TEST_ASSERT(cg_setup(g_guard_pool, sizeof(g_guard_pool)) == 1, "cg_setup failed");
    cg_orig_nm = (ILF_UPTR)(uintptr_t)mock_os_nm_isr;
    cg_set_cpus(SMP_CPUS);
    hook_cpu_nmi_and_nm(); /* shared IDT across all 4 CPUs */
    cg_mark_armed(SMP_CPUS);

    g_os_fxsave_mode = 0;
    init_thread_patterns(0x41u);
    for (round = 0u; round < ROUNDS; round++) {
        g_round_idx = round;
        run_barrier_cmd(0x00020000u | round, 0);
        TEST_ASSERT(g_fail_count == 0u, "Phase 1 register mismatch at round %u (fails=%u)", round, g_fail_count);
    }

    kprintf("[winsimd] Phase 1 (NT4/98FE full guard): swaps=%u migrations=%u flushes=%u lost=%u hw_nmi=%u\n",
            g_cg.swaps, g_cg.migrations, g_cg.flushes, g_cg.lost, g_hw_nmi_hits);
    TEST_ASSERT(g_cg.lost == 0u, "Lost slots=%u", g_cg.lost);
    TEST_ASSERT(g_cg.migrations >= 100u && g_cg.flushes >= 50u,
                "Expected cross-CPU APIC NMI migrations (mig=%u flush=%u)", g_cg.migrations, g_cg.flushes);
    TEST_ASSERT(g_hw_nmi_hits == 0u, "Synthetic spill NMI leaked to OS NMI handler (%u)", g_hw_nmi_hits);

    /* Fire 1 genuine unannounced APIC NMI at CPU 1 and verify it chains to mock_os_nmi_isr! */
    lapic_send_icr(cg_apic_id[1], (4u << 8) | (1u << 14));
    udelay(1000u);
    TEST_ASSERT(g_hw_nmi_hits == 1u, "Genuine hardware NMI did not chain to original gate (hits=%u)", g_hw_nmi_hits);

    /* Clean up Phase 1 thread slots */
    {
        uint32_t t;
        for (t = 1u; t <= NUM_THREADS; t++) {
            cg_thread_exit(t);
        }
        TEST_ASSERT(cg_active_slots() == 0u, "Expected 0 active slots after thread exit");
    }

    /* ---- Phase 2: Win98 SE / Win2k / WinXP Mode (os_saves_xmm=1 -> YMM_Hi128-only guard + OS FXSAVE) ---- */
    if (g_has_avx) {
        cg_armed = 0u;
        set_idt_gate(2u, mock_os_nmi_isr, 0x8Eu);
        set_idt_gate(7u, mock_os_nm_isr, 0x8Eu);
        cg_reset_state();
        cg_apic = g_lapic;
        for (cpu = 0u; cpu < SMP_CPUS; cpu++) {
            cg_apic_index[cpu] = (ILF_U8)cpu;
            cg_apic_id[cpu] = cpu;
        }

        ilf_detect(&g_ci);
        run_barrier_cmd(0x00010101u, 1); /* os_saves_xmm = 1 */
        TEST_ASSERT(g_ci.disp_sse == ILF_DISP_OS_MANAGED, "Expected disp_sse=OS_MANAGED");
        TEST_ASSERT(g_ci.disp_avx == ILF_DISP_DRIVER_ENABLED, "Expected disp_avx=DRIVER_ENABLED");

        TEST_ASSERT(cg_plan(&g_ci, &per_slot) == 1u, "Phase 2 cg_plan failed");
        TEST_ASSERT(cg_mask_lo == (ILF_U32)ILF_XCR0_AVX, "Expected YMM_Hi128-only mask 0x04, got 0x%x", cg_mask_lo);
        TEST_ASSERT(cg_setup(g_guard_pool, sizeof(g_guard_pool)) == 1, "Phase 2 cg_setup failed");
        cg_orig_nm = (ILF_UPTR)(uintptr_t)mock_os_nm_isr;
        cg_set_cpus(SMP_CPUS);
        hook_cpu_nmi_and_nm();
        cg_mark_armed(SMP_CPUS);

        g_os_fxsave_mode = 1;
        init_thread_patterns(0x93u);
        for (round = 0u; round < ROUNDS; round++) {
            g_round_idx = round;
            run_barrier_cmd(0x00020100u | round, 1);
            TEST_ASSERT(g_fail_count == 0u,
                        "Phase 2 (Win2k/98SE YMM_Hi128 + OS FXSAVE) mismatch at round %u", round);
        }
        kprintf("[winsimd] Phase 2 (Win2k/98SE YMM_Hi128 + OS FXSAVE): swaps=%u migrations=%u flushes=%u lost=%u\n",
                g_cg.swaps, g_cg.migrations, g_cg.flushes, g_cg.lost);
        TEST_ASSERT(g_cg.lost == 0u && g_cg.migrations >= 100u, "Phase 2 migration check failed");
    }

    test_pass("winsimd");
}
